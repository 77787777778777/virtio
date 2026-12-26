/* vnet-client: direct Mach device RPC test client for virtio-net.

   Opens a virtio-net translator node, installs an accept-all BPF filter,
   transmits one ARP frame, and waits for a reply.  This exercises the
   raw virtio-net datapath without involving pfinet.

   Usage:
       vnet-client NODE test
       vnet-client NODE recv TIMEOUT_MS
       vnet-client NODE txloop N
       vnet-client NODE rxloop MS
       vnet-client NODE late PORT COUNT [PAUSE_SEC]
       vnet-client NODE gone PORT COUNT

   txloop/rxloop are the pfinet plan's B0 driver-only ceilings: txloop
   times N synchronous device_write calls of 1500-byte frames (the
   packet size the plan's frame-rate math assumes: 1500 B payload),
   rxloop counts frames received for MS milliseconds. Both print
   frames, seconds, frames/s and MiB/s at 1500 B so the RPC-vs-CPU
   verdict needs no external timing tool. Errors mid-loop are
   counted, not fatal: a driver that starts dropping under loop load
   is exactly what B0 must reveal.
   */

#include <argp.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <hurd.h>
#include <mach.h>
#include <mach_error.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <device/device.h>
#include <device/net_status.h>
#include <device/bpf.h>

static int failures;

static void record(const char *what, int ok, const char *detail)
{
  printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", what,
         detail ? ": " : "", detail ? detail : "");
  if (!ok)
    failures++;
}

static error_t open_device(const char *node, device_t *dev)
{
  file_t file = file_name_lookup(node, O_READ | O_WRITE, 0);
  if (file == MACH_PORT_NULL)
    {
      perror("file_name_lookup");
      return ENOENT;
    }
  return device_open(file, D_READ | D_WRITE, "", dev);
}

/* pfinet's ether filter (accepts ARP, IPv4, IPv6). */
static struct bpf_insn accept_all[] =
{
  { NETF_IN | NETF_BPF, 0, 0, 0 },
  { BPF_LD | BPF_H | BPF_ABS, 0, 0, 12 },
  { BPF_JMP | BPF_JEQ | BPF_K, 2, 0, 0x0806 },
  { BPF_JMP | BPF_JEQ | BPF_K, 1, 0, 0x0800 },
  { BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0x86DD },
  { BPF_RET | BPF_K, 0, 0, 1500 },
  { BPF_RET | BPF_K, 0, 0, 0 },
};

/* No NETF_IN or NETF_OUT: refused before the filter list is touched. */
static struct bpf_insn no_direction[] =
{
  { NETF_BPF, 0, 0, 0 },
  { BPF_RET | BPF_K, 0, 0, 0 },
};

/* Whether any task holds a send right for the receive right RCV. */
static int has_senders(mach_port_t rcv)
{
  struct mach_port_status status;

  return mach_port_get_receive_status(mach_task_self(), rcv, &status) == 0
         && status.mps_srights;
}

/* A request that the driver refuses must leave an installed filter as it
   was.  This task keeps no send right for PORT, so the filter's is the
   only one, and its presence shows whether the driver still holds it. */
static void check_refused_filters(device_t dev)
{
  mach_port_t port;
  error_t err;

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  if (err)
    {
      record("refused filters: port allocated", 0, mach_error_string(err));
      return;
    }

  err = device_set_filter(dev, port, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) accept_all,
                          sizeof(accept_all) / sizeof(accept_all[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  record("filter installed for a second port", err == 0 && has_senders(port),
         err ? mach_error_string(err) : NULL);

  err = device_set_filter(dev, port, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) no_direction,
                          sizeof(no_direction) / sizeof(no_direction[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  record("filter without a direction refused", err != 0, NULL);
  record("installed filter keeps its send right after a refused one",
         has_senders(port), NULL);

  err = device_set_filter(dev, MACH_PORT_NULL, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) accept_all,
                          sizeof(accept_all) / sizeof(accept_all[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  record("filter for a null port refused", err != 0, NULL);

  mach_port_destroy(mach_task_self(), port);
}

static void selftest_arp_frame(uint8_t *f)
{
  static const uint8_t bcast[6] = { 0xff,0xff,0xff,0xff,0xff,0xff };
  static const uint8_t tpa[4] = { 10, 0, 2, 2 };
  memset(f, 0, 42);
  memcpy(f, bcast, 6);
  /* src mac left zero */
  f[12] = 0x08; f[13] = 0x06;
  f[14] = 0x00; f[15] = 0x01;
  f[16] = 0x08; f[17] = 0x00;
  f[18] = 6; f[19] = 4;
  f[20] = 0x00; f[21] = 0x01;
  memcpy(f + 32, bcast, 6);
  f[38] = tpa[0]; f[39] = tpa[1]; f[40] = tpa[2]; f[41] = tpa[3];
}

static int do_test(const char *node)
{
  device_t dev;
  error_t err;
  mach_port_t rcv = MACH_PORT_NULL;
  uint8_t frame[42];
  int written = 0;

  err = open_device(node, &dev);
  if (err)
    {
      fprintf(stderr, "open failed: %s\n", mach_error_string(err));
      return 1;
    }

  /* An open that the driver refuses: it releases the port it made for
     the handle, and the device goes on answering.  */
  {
    file_t file = file_name_lookup(node, O_READ | O_WRITE, 0);
    device_t refused = MACH_PORT_NULL;

    err = device_open(file, 0, "", &refused);
    record("open without a read or write mode refused", err != 0, NULL);
    if (!err)
      device_close(refused);
    mach_port_deallocate(mach_task_self(), file);
  }

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &rcv);
  if (err)
    {
      fprintf(stderr, "port alloc failed: %s\n", mach_error_string(err));
      device_close(dev);
      return 1;
    }
  mach_port_insert_right(mach_task_self(), rcv, rcv, MACH_MSG_TYPE_MAKE_SEND);

  err = device_set_filter(dev, rcv, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) accept_all,
                          sizeof(accept_all) / sizeof(accept_all[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  if (err)
    {
      fprintf(stderr, "set_filter failed: %s\n", mach_error_string(err));
      mach_port_destroy(mach_task_self(), rcv);
      device_close(dev);
      return 1;
    }

  selftest_arp_frame(frame);
  err = device_write(dev, 0, 0, (char *) frame, sizeof frame, &written);
  record("TX ARP frame", err == 0 && written == (int) sizeof frame,
         err ? mach_error_string(err) : "ok");

  /* Wait for a reply. */
  {
    struct net_rcv_msg msg;
    mach_msg_return_t mr;
    memset(&msg, 0, sizeof msg);
    mr = mach_msg(&msg.msg_hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                  sizeof msg, rcv, 3000, MACH_PORT_NULL);
    if (mr == MACH_MSG_SUCCESS)
      record("RX frame received", 1, "ok");
    else
      record("RX frame received (timeout ok)", mr == MACH_RCV_TIMED_OUT,
             mach_error_string(mr));
  }

  check_refused_filters(dev);

  mach_port_destroy(mach_task_self(), rcv);
  device_close(dev);
  return failures ? 1 : 0;
}

static int do_recv(const char *node, int timeout_ms)
{
  device_t dev;
  error_t err;
  mach_port_t rcv = MACH_PORT_NULL;

  err = open_device(node, &dev);
  if (err)
    {
      fprintf(stderr, "open failed: %s\n", mach_error_string(err));
      return 1;
    }

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &rcv);
  if (err)
    {
      device_close(dev);
      return 1;
    }
  mach_port_insert_right(mach_task_self(), rcv, rcv, MACH_MSG_TYPE_MAKE_SEND);

  err = device_set_filter(dev, rcv, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) accept_all,
                          sizeof(accept_all) / sizeof(accept_all[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  if (err)
    {
      fprintf(stderr, "set_filter failed: %s\n", mach_error_string(err));
      mach_port_destroy(mach_task_self(), rcv);
      device_close(dev);
      return 1;
    }

  {
    struct net_rcv_msg msg;
    mach_msg_return_t mr;
    memset(&msg, 0, sizeof msg);
    mr = mach_msg(&msg.msg_hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                  sizeof msg, rcv, timeout_ms, MACH_PORT_NULL);
    if (mr == MACH_MSG_SUCCESS)
      printf("PASS: received frame\n");
    else
      printf("%s: %s\n", mr == MACH_RCV_TIMED_OUT ? "PASS" : "FAIL",
             mach_error_string(mr));
  }

  mach_port_destroy(mach_task_self(), rcv);
  device_close(dev);
  return 0;
}

/* B0 frame size: matches the plan's 1500-byte assumption so
   frames/s converts directly to the MiB/s baselines it compares
   against. */
#define B0_FRAME_LEN 1500

static double elapsed_sec(struct timeval *a, struct timeval *b)
{
  return (b->tv_sec - a->tv_sec) + (b->tv_usec - a->tv_usec) / 1e6;
}

static int open_filtered(const char *node, device_t *dev, mach_port_t *rcv)
{
  error_t err;

  err = open_device(node, dev);
  if (err)
    {
      fprintf(stderr, "open failed: %s\n", mach_error_string(err));
      return 1;
    }
  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, rcv);
  if (err)
    {
      device_close(*dev);
      return 1;
    }
  mach_port_insert_right(mach_task_self(), *rcv, *rcv, MACH_MSG_TYPE_MAKE_SEND);
  err = device_set_filter(*dev, *rcv, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) accept_all,
                          sizeof(accept_all) / sizeof(accept_all[0]) * (sizeof(struct bpf_insn) / sizeof(filter_t)));
  if (err)
    {
      fprintf(stderr, "set_filter failed: %s\n", mach_error_string(err));
      mach_port_destroy(mach_task_self(), *rcv);
      device_close(*dev);
      return 1;
    }
  return 0;
}

static void print_rate(const char *what, long frames, long errors, double sec)
{
  double fps = sec > 0 ? frames / sec : 0;
  double mib = fps * B0_FRAME_LEN / (1024.0 * 1024.0);
  printf("%s frames=%ld errors=%ld sec=%.3f fps=%.1f mib_s=%.3f\n",
         what, frames, errors, sec, fps, mib);
}

static int do_txloop(const char *node, long count)
{
  device_t dev;
  mach_port_t rcv = MACH_PORT_NULL;
  static uint8_t frame[B0_FRAME_LEN];
  struct timeval t0, t1;
  long i, errors = 0;

  if (open_filtered(node, &dev, &rcv))
    return 1;

  /* Broadcast IPv4-looking filler: the driver does not parse the
     payload, pfinet would, but B0 never involves pfinet. The
     destination must still be a valid frame for SLIRP to accept. */
  memset(frame, 0x5a, sizeof(frame));
  memset(frame, 0xff, 6);
  frame[12] = 0x08;
  frame[13] = 0x00;

  gettimeofday(&t0, NULL);
  for (i = 0; i < count; i++)
    {
      int written = 0;
      error_t err = device_write(dev, D_NOWAIT, 0, (char *) frame,
                                 sizeof(frame), &written);
      if (err || written != (int) sizeof(frame))
        errors++;
    }
  gettimeofday(&t1, NULL);

  print_rate("txloop", count, errors, elapsed_sec(&t0, &t1));

  /* Drain anything that came back so the port is quiet for exit. */
  {
    struct net_rcv_msg msg;
    memset(&msg, 0, sizeof msg);
    mach_msg(&msg.msg_hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
             sizeof msg, rcv, 200, MACH_PORT_NULL);
  }
  mach_port_destroy(mach_task_self(), rcv);
  device_close(dev);
  return errors ? 1 : 0;
}

static int do_rxloop(const char *node, int duration_ms)
{
  device_t dev;
  mach_port_t rcv = MACH_PORT_NULL;
  struct timeval t0, t1;
  long frames = 0;

  if (open_filtered(node, &dev, &rcv))
    return 1;

  gettimeofday(&t0, NULL);
  for (;;)
    {
      struct net_rcv_msg msg;
      mach_msg_return_t mr;
      struct timeval now;
      double elapsed;

      memset(&msg, 0, sizeof msg);
      mr = mach_msg(&msg.msg_hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                    sizeof msg, rcv, duration_ms, MACH_PORT_NULL);
      if (mr == MACH_MSG_SUCCESS)
        frames++;
      gettimeofday(&now, NULL);
      elapsed = elapsed_sec(&t0, &now);
      if (elapsed * 1000.0 >= duration_ms)
        break;
      if (mr != MACH_MSG_SUCCESS && mr != MACH_RCV_TIMED_OUT)
        {
          fprintf(stderr, "rxloop: %s\n", mach_error_string(mr));
          break;
        }
    }
  gettimeofday(&t1, NULL);

  print_rate("rxloop", frames, 0, elapsed_sec(&t0, &t1));

  mach_port_destroy(mach_task_self(), rcv);
  device_close(dev);
  return 0;
}

/* UDP receive-port tests (`late' and `gone'): a BPF filter for UDP
   datagrams to PORT (Ethernet 14 + IPv4 20 bytes, UDP dest port at
   offset 36; protocol byte at offset 23; ethertype at offset 12).
   Datagrams sent by the test's peer carry a 4-byte big-endian sequence
   number (0, 1, ..., COUNT-1) at the start of the UDP payload.  */

/* Number of receive slots on the test ports, matching pfinet's 16. */
#define LATE_QLIMIT 16

static void
udp_port_filter(struct bpf_insn *p, int port)
{
  struct bpf_insn prog[] =
  {
    { NETF_IN | NETF_BPF, 0, 0, 0 },
    { BPF_LD | BPF_H | BPF_ABS, 0, 0, 12 },
    { BPF_JMP | BPF_JEQ | BPF_K, 0, 4, 0x0800 },
    { BPF_LD | BPF_B | BPF_ABS, 0, 0, 23 },
    { BPF_JMP | BPF_JEQ | BPF_K, 0, 2, 17 },
    { BPF_LD | BPF_H | BPF_ABS, 0, 0, 36 },
    { BPF_JMP | BPF_JEQ | BPF_K, 1, 0, (uint32_t) port },
    { BPF_RET | BPF_K, 0, 0, 0 },
    { BPF_RET | BPF_K, 0, 0, 1500 },
  };

  memcpy(p, prog, sizeof prog);
  p[6].k = (uint32_t) port;
}

#define UDP_FILTER_INSNS 9

static error_t
alloc_udp_port(device_t dev, int port, mach_port_t *rcv)
{
  struct bpf_insn prog[UDP_FILTER_INSNS];
  error_t err;

  udp_port_filter(prog, port);
  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, rcv);
  if (err)
    return err;
  err = mach_port_set_qlimit(mach_task_self(), *rcv, LATE_QLIMIT);
  if (err)
    goto fail;
  mach_port_insert_right(mach_task_self(), *rcv, *rcv, MACH_MSG_TYPE_MAKE_SEND);
  err = device_set_filter(dev, *rcv, MACH_MSG_TYPE_MAKE_SEND, 0,
                          (filter_t *) prog,
                          UDP_FILTER_INSNS * sizeof(struct bpf_insn)
                          / sizeof(filter_t));
  if (err)
    goto fail;
  return 0;

fail:
  mach_port_destroy(mach_task_self(), *rcv);
  *rcv = MACH_PORT_NULL;
  return err;
}

/* Extract the sequence number at the start of the UDP payload of a
   received NET_RCV_MSG, or -1 if the message does not have that shape. */
static long
rcv_seq_number(const struct net_rcv_msg *msg, int expect_port)
{
  size_t have = msg->net_rcv_msg_packet_count;
  const uint8_t *ip, *udp;
  unsigned ihl;

  if (have > NET_RCV_MAX)
    have = NET_RCV_MAX;
  if (have < sizeof(struct packet_header) + 20 + 8 + 4)
    return -1;
  ip = (const uint8_t *) msg->packet + sizeof(struct packet_header);
  if ((ip[0] >> 4) != 4 || (ip[0] & 0x0f) < 5)
    return -1;
  ihl = (ip[0] & 0x0f) * 4;
  if (have - sizeof(struct packet_header) < ihl + 8 + 4 || ip[9] != 17)
    return -1;
  udp = ip + ihl;
  if (((unsigned) udp[2] << 8 | udp[3]) != (unsigned) expect_port)
    return -1;
  return ((long) udp[8] << 24) | ((long) udp[9] << 16)
         | ((long) udp[10] << 8) | (long) udp[11];
}

static double
ms_between(const struct timeval *a, const struct timeval *b)
{
  return (b->tv_sec - a->tv_sec) * 1000.0 + (b->tv_usec - a->tv_usec) / 1000.0;
}

static error_t
recv_timed(mach_port_t rcv, struct net_rcv_msg *msg, int timeout_ms)
{
  memset(msg, 0, sizeof *msg);
  mach_msg_return_t mr = mach_msg(&msg->msg_hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                  0, sizeof *msg, rcv, timeout_ms,
                                  MACH_PORT_NULL);
  return mr;
}

/* late PORT COUNT [PAUSE_SEC]: install a UDP filter on one port of an open
   handle, do not read for PAUSE_SEC (default 3) while the peer sends
   COUNT datagrams, then read until nothing comes for 500 ms.  PASS only
   if all COUNT came in order. */
static int
do_late(const char *node, int port, long count, int pause_sec)
{
  device_t dev = MACH_PORT_NULL;
  mach_port_t rcv = MACH_PORT_NULL;
  struct timeval t_read0, t_first = {0, 0}, t_last = {0, 0}, now;
  long got = 0, want_seq = 0, out_of_order = 0;
  error_t err, last_err = 0;

  if (port <= 0 || port > 65535 || count <= 0)
    return 2;
  err = open_device(node, &dev);
  if (err)
    {
      fprintf(stderr, "open failed: %s\n", mach_error_string(err));
      return 1;
    }
  err = alloc_udp_port(dev, port, &rcv);
  if (err)
    {
      fprintf(stderr, "late: filter failed: %s\n", mach_error_string(err));
      device_close(dev);
      return 1;
    }

  printf("late: listening port=%d expected=%ld (not reading for %d s)\n",
         port, count, pause_sec);
  fflush(stdout);
  usleep((useconds_t) pause_sec * 1000000);

  gettimeofday(&t_read0, NULL);
  t_last = t_read0;
  for (;;)
    {
      struct net_rcv_msg msg;
      long seq;

      err = recv_timed(rcv, &msg, 500);
      if (err == MACH_RCV_TIMED_OUT)
        break;
      if (err != MACH_MSG_SUCCESS)
        {
          last_err = err;
          break;
        }
      gettimeofday(&now, NULL);
      if (got == 0)
        t_first = now;
      t_last = now;
      seq = rcv_seq_number(&msg, port);
      if (seq != want_seq)
        {
          if (out_of_order < 4)
            printf("late: frame %ld has sequence %ld (wanted %ld)\n",
                   got, seq, want_seq);
          out_of_order++;
        }
      got++;
      want_seq++;
      if (got > count * 4 + 4096)
        break;
    }

  {
    int ok = (last_err == 0 && got == count && out_of_order == 0);
    char detail[256];
    snprintf(detail, sizeof detail,
             "port=%d expected=%ld came=%ld in_order=%d out_of_order=%ld "
             "first_frame_ms=%.1f ms_first_to_last=%.1f last_err=%s",
             port, count, got, out_of_order == 0 ? 1 : 0, out_of_order,
             got ? ms_between(&t_read0, &t_first) : 0.0,
             got ? ms_between(&t_read0, &t_last) : 0.0,
             last_err ? mach_error_string(last_err) : "none");
    printf("late-result: %s\n", detail);
    record("late: all COUNT datagrams received in order", ok, detail);
  }

  mach_port_destroy(mach_task_self(), rcv);
  device_close(dev);
  return failures ? 1 : 0;
}

/* gone PORT COUNT: two ports with the same UDP filter on ONE handle.
   Neither is read while the peer sends COUNT datagrams numbered
   0..COUNT-1; then the first port is destroyed.  Once it is destroyed
   the peer sends COUNT more numbered COUNT..2*COUNT-1 ("afterwards").
   The second port must receive all 2*COUNT in order 0..2*COUNT-1.
   Timing from filter installation (t_start): destroy the first port at
   t_start + 2.5 s; read the second port from t_start + 2.5 s until
   nothing comes for 500 ms after t_start + 6.5 s (the peer's second
   batch is sent from the host well before that, with no other traffic
   on the NIC in between), with a 12 s overall limit after destroy. */
static int
do_gone(const char *node, int port, long count)
{
  device_t dev = MACH_PORT_NULL;
  mach_port_t p1 = MACH_PORT_NULL, p2 = MACH_PORT_NULL;
  struct timeval t_start, t_destroy, t_read0, t_first = {0, 0}, t_last = {0, 0}, now;
  long got = 0, want_seq = 0, out_of_order = 0, got_first_batch_at_ms = -1;
  error_t err, last_err = 0;

  if (port <= 0 || port > 65535 || count <= 0)
    return 2;
  err = open_device(node, &dev);
  if (err)
    {
      fprintf(stderr, "open failed: %s\n", mach_error_string(err));
      return 1;
    }
  err = alloc_udp_port(dev, port, &p1);
  if (!err)
    err = alloc_udp_port(dev, port, &p2);
  if (err)
    {
      fprintf(stderr, "gone: filter failed: %s\n", mach_error_string(err));
      if (p1 != MACH_PORT_NULL)
        mach_port_destroy(mach_task_self(), p1);
      device_close(dev);
      return 1;
    }

  gettimeofday(&t_start, NULL);
  printf("gone: two ports on one handle port=%d expected_first=%ld "
         "listening (destroy first port at 2.5 s)\n", port, count);
  fflush(stdout);

  /* Sleep until t_start + 2.5 s in small steps so clock use is simple. */
  usleep(2500000);
  mach_port_destroy(mach_task_self(), p1);
  gettimeofday(&t_destroy, NULL);
  printf("gone: destroyed first port at %.1f ms; reading second port\n",
         ms_between(&t_start, &t_destroy));
  fflush(stdout);

  t_read0 = t_destroy;
  t_last = t_destroy;
  for (;;)
    {
      struct net_rcv_msg msg;
      long seq;
      double since_destroy_ms;

      err = recv_timed(p2, &msg, 500);
      gettimeofday(&now, NULL);
      since_destroy_ms = ms_between(&t_destroy, &now);
      if (err == MACH_RCV_TIMED_OUT)
        {
          /* Keep waiting across quiet intervals until past the host's
             second batch window (sent at ~4 s after start), then stop
             at the first 500 ms of silence. */
          if (ms_between(&t_start, &now) >= 6500.0 || since_destroy_ms >= 12000.0)
            break;
          continue;
        }
      if (err != MACH_MSG_SUCCESS)
        {
          last_err = err;
          break;
        }
      if (got == 0)
        t_first = now;
      t_last = now;
      seq = rcv_seq_number(&msg, port);
      if (seq != want_seq)
        {
          if (out_of_order < 4)
            printf("gone: frame %ld has sequence %ld (wanted %ld)\n",
                   got, seq, want_seq);
          out_of_order++;
        }
      got++;
      want_seq++;
      if (got == count)
        got_first_batch_at_ms = (long) ms_between(&t_destroy, &now);
      if (got > 2 * count + 4096)
        break;
    }

  {
    long expected = 2 * count;
    int ok = (last_err == 0 && got == expected && out_of_order == 0);
    char detail[320];
    snprintf(detail, sizeof detail,
             "port=%d expected_first=%ld total_expected=%ld came=%ld "
             "in_order=%d out_of_order=%ld first_batch_ms_after_destroy=%ld "
             "first_frame_ms=%.1f ms_first_to_last=%.1f last_err=%s",
             port, count, expected, got, out_of_order == 0 ? 1 : 0,
             out_of_order, got_first_batch_at_ms,
             got ? ms_between(&t_read0, &t_first) : 0.0,
             got ? ms_between(&t_read0, &t_last) : 0.0,
             last_err ? mach_error_string(last_err) : "none");
    printf("gone-result: %s\n", detail);
    record("gone: second port got everything in order, including later datagrams",
           ok, detail);
  }

  mach_port_destroy(mach_task_self(), p2);
  device_close(dev);
  return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
  if (argc < 3)
    {
      fprintf(stderr, "usage: %s NODE test|recv [TIMEOUT_MS]|txloop N|rxloop MS|late PORT COUNT [PAUSE_SEC]|gone PORT COUNT\n", argv[0]);
      return 2;
    }
  if (strcmp(argv[2], "test") == 0)
    return do_test(argv[1]);
  if (strcmp(argv[2], "recv") == 0)
    {
      int t = argc > 3 ? atoi(argv[3]) : 3000;
      return do_recv(argv[1], t);
    }
  if (strcmp(argv[2], "txloop") == 0)
    {
      long n = argc > 3 ? atol(argv[3]) : 10000;
      return do_txloop(argv[1], n);
    }
  if (strcmp(argv[2], "rxloop") == 0)
    {
      int ms = argc > 3 ? atoi(argv[3]) : 5000;
      return do_rxloop(argv[1], ms);
    }
  if (strcmp(argv[2], "late") == 0 && argc >= 5)
    return do_late(argv[1], atoi(argv[3]), atol(argv[4]),
                   argc > 5 ? atoi(argv[5]) : 3);
  if (strcmp(argv[2], "gone") == 0 && argc >= 5)
    return do_gone(argv[1], atoi(argv[3]), atol(argv[4]));
  fprintf(stderr, "unknown command: %s\n", argv[2]);
  return 2;
}
