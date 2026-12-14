#ifndef VIRTIO_BALLOON_H
#define VIRTIO_BALLOON_H

/* virtio-balloon driver for GNU/Hurd.

   The device model is the classic inflate/deflate pair: the host writes a
   target page count into the device config, and the guest posts arrays of
   little-endian PFNs (4 KiB units) on the inflate queue to hand pages to
   the host and on the deflate queue to take them back.  PFN buffers are
   device-readable output descriptors (no WRITE flag, no reply buffer),
   unlike the 9P request/response exchange.

   Two invariants fix the accounting: `actual` and the pool's held count
   advance only after the used ring has acknowledged the batch that moved
   the pages, and pages selected for deflation stay mapped until that ack,
   which is the MUST_TELL_HOST ordering the deflate queue exists for.  */

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <mach.h>

#include "virtio-pci.h"
#include "virtio-queue.h"

/* PCI device 0x1af4:0x1002 (virtio device ID 5, balloon).  */
#define VBALLOON_DEVICE_ID 0x1002

/* Feature bits.  The MVP implements the classic inflate/deflate protocol
   only: no stats vq, no free-page hint/reporting, no page poison, no
   deflate-on-OOM, so none of those bits is accepted and none of those
   queues is created or serviced.  MUST_TELL_HOST is accepted when offered
   because the deflate path always posts the PFNs and waits for the ack
   before the pages leave driver ownership, which is exactly the ordering
   the bit requires.  */
#define VBALLOON_F_MUST_TELL_HOST 0

/* Config region fields, little-endian, at VIRTIO_PCI_CONFIG + off.  Only
   num_pages and actual exist without the advanced features.  */
#define VBALLOON_CFG_NUM_PAGES 0
#define VBALLOON_CFG_ACTUAL    4

/* Queue roles.  QEMU realizes inflateq/deflateq at indices 0/1 with 128
   entries; the indices are bound by role here, not hard-coded deeper in
   the transport.  */
#define VBALLOON_VQ_INFLATE 0
#define VBALLOON_VQ_DEFLATE 1

/* Batching: one posting is one descriptor carrying an array of PFNs, so
   the batch is bounded by the DMA buffer, not the ring.  A chunk is one
   allocation attempt: contiguous when Mach can place the buddy block,
   otherwise the same number of scattered wired pages.  16 pages keeps a
   contiguous request below GNU Mach's 4 MiB placement limit; the
   scattered fallback exists for when that block cannot be placed.  */
#define VBALLOON_PFN_SHIFT   12
#define VBALLOON_BATCH_MAX   64
#define VBALLOON_CHUNK_PAGES 16

/* How one chunk's pages were obtained.  Contiguous chunks rely on
   vm_allocate_contiguous leaving the mapping wired; scattered chunks are
   explicitly wired with vm_wire(VM_PROT_READ|VM_PROT_WRITE) and unwired
   again before vm_deallocate.  The distinction matters only for teardown:
   explicit wiring is a refcounted hold that must be dropped exactly once,
   in reverse order, before the range is deallocated.  */
enum vballoon_chunk_kind
{
  VBALLOON_CHUNK_CONTIGUOUS,
  VBALLOON_CHUNK_SCATTERED
};

/* One driver-owned backing allocation.  pfns[i] is the PFN of virtual
   page i (the contiguous run base+i when kind is contiguous).  Pages
   [0, held) are in the balloon; [held, held+pending) have been posted on
   the deflate queue and stay mapped until the used-ring ack returns them
   to Mach, so the host is told before any page becomes reusable
   (MUST_TELL_HOST).  The whole chunk stays wired/mapped until its last
   held page is acked back, then it is unwired if needed and freed.  */
struct vballoon_chunk {
  vm_address_t vaddr;
  uint32_t *pfns;      /* one entry per page, in page order */
  enum vballoon_chunk_kind kind;
  uint32_t total;
  uint32_t held;
  uint32_t pending;
};

/* Convergence loop tick, and the per-batch completion bound (the fallback
   for a lost interrupt, not the normal completion path).  */
#define VBALLOON_TICK_SEC 1
#define VBALLOON_TIMEOUT  30

struct vballoon_pool {
  struct virtio_pci_dev *pci;
  struct vballoon_chunk *chunks;
  size_t nchunks, chunks_cap;
  uint32_t held;
  pthread_mutex_t lock;
};

struct vballoon {
  struct virtio_pci_dev pci;
  struct virtio_queue ivq, dvq;
  struct virtio_irq irq;

  uint32_t target;     /* num_pages from the device config */
  uint32_t actual;     /* pages reported in the config */

  /* PFN batch buffers, one per queue, in DMA memory.  */
  uint32_t *ivq_pfns;
  uint64_t ivq_pfns_phys;
  uint32_t *dvq_pfns;
  uint64_t dvq_pfns_phys;

  struct vballoon_pool pool;
};

extern int vballoon_verbose;
/* Take over a device another driver still owns (status != 0).  Set by
   --force; the bring-up claim check refuses without it.  */
extern int vballoon_force_takeover;

/* virtio-balloon.c */
error_t vballoon_start_device (const char *override);
void vballoon_stop_device (void);
error_t vballoon_selftest (void);
error_t vballoon_converge (void);

/* virtio-balloon-dev.c */
error_t vballoon_dev_init (struct vballoon *, const char *override);
error_t vballoon_dev_claim_check (struct vballoon *);
uint32_t vballoon_dev_read_target (struct vballoon *);
void vballoon_dev_set_actual (struct vballoon *, uint32_t);
error_t vballoon_dev_inflate (struct vballoon *, uint32_t want, uint32_t *got);
error_t vballoon_dev_deflate (struct vballoon *, uint32_t want,
                              uint32_t *gone);
void vballoon_dev_release_all (struct vballoon *);
void vballoon_dev_quiesce (struct vballoon *);

/* virtio-balloon-mem.c */
void vballoon_mem_init (struct vballoon_pool *, struct virtio_pci_dev *);
void vballoon_mem_fini (struct vballoon_pool *);
uint32_t vballoon_pool_held (struct vballoon_pool *);
error_t vballoon_mem_grab (struct vballoon_pool *, uint32_t want,
                           uint32_t *pfns, uint32_t *count);
error_t vballoon_mem_release_begin (struct vballoon_pool *, uint32_t want,
                                    uint32_t *pfns, uint32_t *count);
void vballoon_mem_release_commit (struct vballoon_pool *);
void vballoon_mem_release_rollback (struct vballoon_pool *, uint32_t count);
void vballoon_mem_grab_rollback (struct vballoon_pool *, uint32_t count);

#endif /* VIRTIO_BALLOON_H */
