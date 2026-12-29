/* vvsock control packet when the TX pool was dry and the connection went
   away during the wait.

   virtio-vsock-dev.c is built here for the host (no Hurd, no device): the
   transport and the queue are stubs, the packet that a post makes is
   recorded.  The pool is emptied, a control send sleeps on tx_cv (it drops
   d->lock there), the connection is closed and its slot is given to a new
   connection with another peer, and a TX slot becomes free.

   With the fault the send goes on with the stale connection pointer: the
   packet carries the new connection's addresses, so it goes to the wrong
   peer.  With the change the send gives up.

   Exit status 1 if a packet went out for the new connection.  */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "virtio-vsock-dev.c"

int vvsock_verbose;
int vvsock_force_takeover;

/* ---- stubs: what the engine asks of the transport and the queue ---- */

static int posted;
static uint32_t posted_src_port, posted_dst_port;
static uint64_t posted_dst_cid;
static __thread int in_hook;

error_t
virtio_queue_post_head_deferred (struct virtio_queue *q,
                                 const struct virtio_buf *bufs,
                                 uint16_t nbufs, uint16_t *head_out)
{
  struct vvsock *d = (struct vvsock *) q;
  uint8_t *base = d->tx_pool + (bufs[0].addr - d->tx_pool_phys);

  posted++;
  posted_src_port = vvsock_get32 (base + VS_HDR_SRC_PORT);
  posted_dst_port = vvsock_get32 (base + VS_HDR_DST_PORT);
  posted_dst_cid = vvsock_get64 (base + VS_HDR_DST_CID);
  if (head_out)
    *head_out = 1;
  return 0;
}

error_t
virtio_queue_post_head (struct virtio_queue *q, const struct virtio_buf *b,
                        uint16_t n, uint16_t *head_out)
{
  if (head_out)
    *head_out = 2;
  return 0;
}

void virtio_queue_notify (struct virtio_queue *q) { (void) q; }
void virtio_queue_disable_used_cb (struct virtio_queue *q) { (void) q; }
void virtio_queue_set_event_idx (struct virtio_queue *q, int on) { (void) q; (void) on; }
int virtio_queue_arm_and_poll (struct virtio_queue *q, uint16_t *t) { (void) q; (void) t; return 0; }
error_t virtio_queue_try_pop_used (struct virtio_queue *q, struct virtio_used_elem *u) { (void) q; (void) u; return EAGAIN; }
error_t virtio_queue_wait_progress_ms (struct virtio_queue *q, uint16_t t, int ms) { (void) q; (void) t; (void) ms; return ETIMEDOUT; }
error_t virtio_queue_setup (struct virtio_pci_dev *v, struct virtio_queue *q, uint16_t i) { (void) v; (void) q; (void) i; return 0; }
error_t virtio_dma_alloc (struct virtio_pci_dev *v, size_t s, void **va, uint64_t *pa) { (void) v; (void) s; (void) va; (void) pa; return ENODEV; }
error_t virtio_irq_install (struct virtio_irq *i, struct virtio_pci_dev *v, struct virtio_queue **q, size_t n) { (void) i; (void) v; (void) q; (void) n; return 0; }
void virtio_irq_uninstall (struct virtio_irq *i) { (void) i; }
void virtio_pci_reset (struct virtio_pci_dev *v) { (void) v; }
void virtio_pci_set_driver (struct virtio_pci_dev *v) { (void) v; }
error_t virtio_pci_driver_ok (struct virtio_pci_dev *v) { (void) v; return 0; }
error_t virtio_pci_claim_check (struct virtio_pci_dev *v, int f) { (void) v; (void) f; return 0; }
error_t virtio_pci_wrap_init (struct virtio_pci_dev *v, error_t e) { (void) v; return e; }
error_t virtio_pci_probe_transport_ex (struct virtio_pci_dev *v, const char *o,
                                       const char *const *ex, int n,
                                       enum virtio_transport_mode m)
{ (void) v; (void) o; (void) ex; (void) n; (void) m; return ENODEV; }
error_t virtio_pci_features_ok (struct virtio_pci_dev *v) { (void) v; return 0; }
uint8_t virtio_pci_read_isr (struct virtio_pci_dev *v) { (void) v; return 0; }
uint32_t virtio_pci_read_config (struct virtio_pci_dev *v, int o) { (void) v; (void) o; return 0; }
enum virtio_transport_mode virtio_transport_mode_resolve (const char *f) { (void) f; return VIRTIO_TRANSPORT_MODERN; }

/* The wait hook: the first wait of the control send runs "in_window" (the
   other thread closes the connection and frees a slot), every later wait
   is a real timed wait.  */
static pthread_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hook_cv = PTHREAD_COND_INITIALIZER;
static int hook_armed = 1, hook_waiting, hook_done;

error_t
virtio_cond_wait_deadline (pthread_cond_t *cv, pthread_mutex_t *lock,
                           const struct timespec *deadline)
{
  struct timespec until;

  if (hook_armed && !in_hook)
    {
      in_hook = 1;
      hook_armed = 0;
      /* As a cond wait does: the mutex is not held while sleeping. */
      pthread_mutex_unlock (lock);
      /* Say we are in the window and give the other thread time to close
         and reallocate the connection (it can, d->lock is not held). */
      pthread_mutex_lock (&hook_lock);
      hook_waiting = 1;
      pthread_cond_broadcast (&hook_cv);
      clock_gettime (CLOCK_REALTIME, &until);
      until.tv_sec += 1;
      while (!hook_done)
        if (pthread_cond_timedwait (&hook_cv, &hook_lock, &until) == ETIMEDOUT)
          break;
      pthread_mutex_unlock (&hook_lock);
      pthread_mutex_lock (lock);
      return ETIMEDOUT;
    }
  /* Like the transport's own: treat EINTR as spurious.  */
  for (;;)
    {
      int werr = pthread_cond_timedwait (cv, lock, deadline);
      if (werr == EINTR)
        continue;
      if (werr == ETIMEDOUT)
        return ETIMEDOUT;
      return werr;
    }
}

/* ---- the test ---- */

struct vvsock d;

static void
init_dev (void)
{
  int i;

  memset (&d, 0, sizeof d);
  pthread_mutex_init (&d.lock, NULL);
  pthread_mutex_init (&d.tx_lock, NULL);
  pthread_cond_init (&d.tx_cv, NULL);
  for (i = 0; i < VVSOCK_MAX_CONNS; i++)
    {
      pthread_cond_init (&d.conns[i].cv, NULL);
      pthread_cond_init (&d.listeners[i].cv, NULL);
    }
  d.lock_init = 1;
  d.guest_cid = 3;
  d.tx_pool = aligned_alloc (16, VVSOCK_TX_POOL * VVSOCK_TX_BUF_SIZE);
  d.tx_pool_phys = (uint64_t) (uintptr_t) d.tx_pool;
  d.rx_pool = calloc (1, VVSOCK_RX_POOL * VVSOCK_RX_BUF_SIZE);
  d.rx_pool_phys = (uint64_t) (uintptr_t) d.rx_pool;
}

static struct vvsock_conn *conn;

static void
empty_pool (void)
{
  int i;
  for (i = 0; i < VVSOCK_TX_POOL; i++)
    d.tx_used[i] = 2;		/* posted: no slot free */
}

static error_t send_err;

static void *
sender (void *arg)
{
  pthread_mutex_lock (&d.lock);
  send_err = vvsock_send_control_locked (&d, conn, VVSOCK_OP_RST, 0);
  pthread_mutex_unlock (&d.lock);
  return NULL;
}

static void *
closer (void *arg)
{
  struct vvsock_conn *nc;
  int i;

  pthread_mutex_lock (&hook_lock);
  while (!hook_waiting)
    pthread_cond_wait (&hook_cv, &hook_lock);
  pthread_mutex_unlock (&hook_lock);

  /* The connection goes away ... */
  vvsock_conn_close (&d, conn, 1);

  /* ... and its slot belongs to a new connection with another peer. */
  pthread_mutex_lock (&d.lock);
  nc = vvsock_conn_alloc_locked (&d);
  if (nc)
    {
      nc->state = VVSOCK_ST_CONNECTED;
      nc->remote_cid = 4;
      nc->remote_port = 9999;
      nc->local_port = 5555;
      nc->buf_alloc = VVSOCK_BUF_ALLOC;
      nc->peer_buf_alloc = VVSOCK_BUF_ALLOC;
    }
  /* A TX slot becomes free. */
  for (i = 0; i < VVSOCK_TX_POOL; i++)
    if (d.tx_used[i])
      {
        pthread_mutex_lock (&d.tx_lock);
        d.tx_used[i] = 0;
        pthread_cond_broadcast (&d.tx_cv);
        pthread_mutex_unlock (&d.tx_lock);
        break;
      }
  pthread_mutex_unlock (&d.lock);

  pthread_mutex_lock (&hook_lock);
  hook_done = 1;
  pthread_cond_broadcast (&hook_cv);
  pthread_mutex_unlock (&hook_lock);
  return NULL;
}

int
main (void)
{
  pthread_t a, b;

  init_dev ();
  pthread_mutex_lock (&d.lock);
  conn = vvsock_conn_alloc_locked (&d);
  if (!conn)
    return 2;
  conn->state = VVSOCK_ST_CONNECTING;
  conn->remote_cid = 3;
  conn->remote_port = 2000;
  conn->local_port = 1000;
  conn->buf_alloc = VVSOCK_BUF_ALLOC;
  conn->peer_buf_alloc = VVSOCK_BUF_ALLOC;
  pthread_mutex_unlock (&d.lock);
  empty_pool ();

  pthread_create (&a, NULL, sender, NULL);
  pthread_create (&b, NULL, closer, NULL);
  pthread_join (a, NULL);
  pthread_join (b, NULL);

  printf ("control send returned %d (%s); packets posted: %d",
          send_err, strerror (send_err), posted);
  if (posted)
    printf (" (src port %u, dst port %u, cid %llu -- the new connection's: %s)",
            posted_src_port, posted_dst_port,
            (unsigned long long) posted_dst_cid,
            (posted_dst_port == 9999 && posted_dst_cid == 4)
              ? "WRONG PEER" : "the old one");
  printf ("\n");
  return posted ? 1 : 0;
}
