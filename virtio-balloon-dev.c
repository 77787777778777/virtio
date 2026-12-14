/* Balloon protocol engine: device config, feature policy, and the
   inflate/deflate queue handling.

   Both classic queues carry driver-written, device-readable PFN arrays:
   one output descriptor per batch, no WRITE flag, no reply buffer, and the
   used length is logged rather than assumed (QEMU pushes 0 for these
   input buffers, but the protocol does not guarantee it).  Config fields
   are little-endian, PFNs are 4 KiB units, and `actual` is written after
   the used ring acknowledges each batch.  */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "virtio-balloon.h"
#include "virtio-pci-modern.h"

/* The legacy balloon config region and the PFN arrays are little-endian
   on the wire (the balloon device is the documented exception among virtio
   devices), independent of guest native endianness; the encoding helpers
   live with the shared transport.  */
static void
put_pfns (uint32_t *dst, const uint32_t *pfns, uint32_t count)
{
  uint32_t i;
  for (i = 0; i < count; i++)
    virtio_put_le32 (dst + i, pfns[i]);
}

error_t
vballoon_dev_claim_check (struct vballoon *b)
{
  uint8_t status = virtio_pci_read_status (&b->pci);

  if (status == 0)
    return 0;
  if (!vballoon_force_takeover)
    {
      fprintf (stderr, "virtio-balloon: %04x:%02x:%02x.%x is already in "
               "use (device status 0x%x); only one driver may own a "
               "virtio device\n  (a driver that died leaves the device "
               "in this state; take it over with --force)\n",
               b->pci.dev->domain, b->pci.dev->bus, b->pci.dev->dev,
               b->pci.dev->func, status);
      return EBUSY;
    }
  fprintf (stderr, "virtio-balloon: taking over %04x:%02x:%02x.%x "
           "(device status 0x%x)\n",
           b->pci.dev->domain, b->pci.dev->bus, b->pci.dev->dev,
           b->pci.dev->func, status);
  return 0;
}


/* Reset/feature handshake: ACK+DRIVER, negotiate MUST_TELL_HOST,
   verify VERSION_1 in modern mode, set FEATURES_OK, ack stale
   interrupts.  */
static error_t
vballoon_dev_handshake (struct vballoon *b)
{
  uint32_t offered, accepted;
  error_t err;

  virtio_pci_reset (&b->pci);
  virtio_pci_set_driver (&b->pci);

  offered = virtio_pci_read_host_features (&b->pci);
  accepted = offered & (1u << VBALLOON_F_MUST_TELL_HOST);
  virtio_pci_set_guest_features (&b->pci, accepted);
  fprintf (stderr, "virtio-balloon: offered features 0x%x, accepted 0x%x\n",
           offered, accepted);

  /* In modern mode the 32-bit setter above injects VIRTIO_F_VERSION_1
     (bit 32) itself; verify it was offered so a device that did not
     offer virtio-1.0 is refused here rather than failing obscurely at
     FEATURES_OK.  The selftest's low-word comparison relies on this
     injection, so keep the two in step.  */
  if (b->pci.transport == VIRTIO_TRANSPORT_KIND_MODERN)
    {
      uint64_t offered64 = virtio_pci_read_host_features64 (&b->pci);
      if (!(offered64 & VIRTIO_F_VERSION_1))
        {
          fprintf (stderr, "virtio-balloon: VIRTIO_F_VERSION_1 not "
                   "offered (host features 0x%llx)\n",
                   (unsigned long long) offered64);
          return ENODEV;
        }
    }

  /* Virtio 1.x requires FEATURES_OK (read back) after the guest
     features are written and before queues or device config are
     touched; without it a conforming device may ignore queue setup
     and config accesses.  Legacy transports skip this (features_ok
     is a no-op there) but the call is harmless, and QEMU's
     transitional devices accept it in legacy mode as well.  */
  err = virtio_pci_features_ok (&b->pci);
  if (err)
    return err;

  /* Ack any interrupt the handshake itself raised.  */
  virtio_pci_read_isr (&b->pci);
  return 0;
}

/* Program both PFN queues and allocate their DMA batch buffers.  */
static error_t
vballoon_dev_setup_queues (struct vballoon *b)
{
  error_t err;

  err = virtio_queue_setup (&b->pci, &b->ivq, VBALLOON_VQ_INFLATE);
  if (err)
    return err;
  err = virtio_queue_setup (&b->pci, &b->dvq, VBALLOON_VQ_DEFLATE);
  if (err)
    {
      /* inflateq is already programmed device-side (legacy QUEUE_PFN
         or modern queue_enable); a bare return would leave it armed
         with no consumer.  Reset here (the init wrapper resets again
         on any failure, which is harmless) so no half-setup queue
         outlives a failed bring-up.  Mirrors virtio-input's
         evtq/stsq discipline.  */
      virtio_pci_reset (&b->pci);
      return err;
    }

  err = virtio_dma_alloc (&b->pci, VBALLOON_BATCH_MAX * 4,
                          (void **) &b->ivq_pfns, &b->ivq_pfns_phys);
  if (err)
    return err;
  err = virtio_dma_alloc (&b->pci, VBALLOON_BATCH_MAX * 4,
                          (void **) &b->dvq_pfns, &b->dvq_pfns_phys);
  if (err)
    return err;
  return 0;
}

/* DRIVER_OK, zero actual, snapshot target.  Config is touched only
   here, after FEATURES_OK/DRIVER_OK, per the driver-state gate.  */
static error_t
vballoon_dev_driver_ok (struct vballoon *b)
{
  error_t err;

  err = virtio_pci_driver_ok (&b->pci);
  if (err)
    return err;

  /* Fresh start: nothing is ballooned, and the device must see
     actual == 0 before later updates can be trusted.  */
  vballoon_dev_set_actual (b, 0);
  if (virtio_pci_read_config (&b->pci, VBALLOON_CFG_ACTUAL) != 0)
    {
      fprintf (stderr, "virtio-balloon: actual readback is not 0\n");
      return EIO;
    }
  b->actual = 0;
  b->target = virtio_pci_read_config (&b->pci, VBALLOON_CFG_NUM_PAGES);
  fprintf (stderr, "virtio-balloon: initial target %u pages, actual %u\n",
           b->target, b->actual);
  return 0;
}

static error_t
vballoon_dev_bring_up (struct vballoon *b, const char *override)
{
  struct virtio_queue *queues[2];
  error_t err;

  b->pci.name = "virtio-balloon";
  b->pci.device_id = VBALLOON_DEVICE_ID;
  b->pci.virtio_id = 5;
  b->pci.transport_mode = virtio_transport_mode_resolve (NULL);

  err = virtio_pci_probe_transport (&b->pci, override, b->pci.transport_mode);
  if (err)
    return err;

  /* Single-owner claim (same discipline as gpu/input/serial): a
     non-zero device status means another balloon daemon owns the
     function or one died holding it.  Resetting would yank the rings
     from under the live owner, so refuse unless --force was given.
     Checked after probe and before reset, so the owned device is left
     completely untouched on refusal.  */
  err = vballoon_dev_claim_check (b);
  if (err)
    return err;

  /* Modern devices expose their queue count in common config; the two
     classic balloon queues must exist before queue setup is attempted,
     otherwise setup would program a nonexistent queue and fail
     obscurely.  */
  if (b->pci.transport == VIRTIO_TRANSPORT_KIND_MODERN
      && b->pci.modern_num_queues < 2)
    {
      fprintf (stderr, "virtio-balloon: modern device has %u queues, "
               "need at least 2 (inflateq/deflateq)\n",
               b->pci.modern_num_queues);
      return ENODEV;
    }

  err = vballoon_dev_handshake (b);
  if (err)
    return err;

  err = vballoon_dev_setup_queues (b);
  if (err)
    return err;

  err = vballoon_dev_driver_ok (b);
  if (err)
    return err;

  queues[0] = &b->ivq;
  queues[1] = &b->dvq;
  return virtio_irq_install (&b->irq, &b->pci, queues, 2);
}

error_t
vballoon_dev_init (struct vballoon *b, const char *override)
{
  error_t err = vballoon_dev_bring_up (b, override);

  if (err && err != EBUSY)
    /* Same rule as blk/net: a failed bring-up must not leave the device
       configured; the reset disarms the queues before the PFN arrays
       (driver DMA memory) go away with the dying task.  EBUSY is the
       claim refusal: the device belongs to a live owner and must be
       left completely untouched, reset included.  */
    virtio_pci_reset (&b->pci);
  return err;
}

uint32_t
vballoon_dev_read_target (struct vballoon *b)
{
  return virtio_pci_read_config (&b->pci, VBALLOON_CFG_NUM_PAGES);
}

void
vballoon_dev_set_actual (struct vballoon *b, uint32_t actual)
{
  virtio_pci_write_config (&b->pci, VBALLOON_CFG_ACTUAL, actual);
}

/* Post one batch of PFNs on the inflate queue and account for it only
   after the used ring acknowledges it.  *GOT is the number of pages the
   pool could claim, which may be less than WANT.  */
error_t
vballoon_dev_inflate (struct vballoon *b, uint32_t want, uint32_t *got)
{
  struct virtio_buf buf;
  struct virtio_used_elem used;
  uint32_t count;
  error_t err;

  if (want > VBALLOON_BATCH_MAX)
    want = VBALLOON_BATCH_MAX;

  err = vballoon_mem_grab (&b->pool, want, b->ivq_pfns, &count);
  if (err)
    return err;
  *got = count;
  if (count == 0)
    {
      fprintf (stderr, "virtio-balloon: out of puff: cannot claim %u pages\n",
               want);
      return 0;
    }

  put_pfns (b->ivq_pfns, b->ivq_pfns, count);

  buf.addr = b->ivq_pfns_phys;
  buf.len = count * 4;
  buf.flags = 0;
  err = virtio_queue_post (&b->ivq, &buf, 1);
  if (err)
    {
      /* Nothing reached the device, so the claim is undone here; the
         pages stay in the pool for the next convergence attempt.  */
      vballoon_mem_grab_rollback (&b->pool, count);
      return err;
    }
  err = virtio_queue_wait_used (&b->ivq, VBALLOON_TIMEOUT, &used);
  if (err)
    {
      /* The batch may still be consumed by the device after a timeout,
         so do not free or reuse the pages: the daemon exits on this
         error (see main), and process teardown returns them.  Queue
         wait failures other than a timeout violate the ring contract
         and are treated the same way.  */
      fprintf (stderr, "virtio-balloon: inflate wait failed: %s\n",
               strerror (err));
      return err;
    }

  b->actual += count;
  vballoon_dev_set_actual (b, b->actual);
  if (vballoon_verbose)
    fprintf (stderr,
             "virtio-balloon: inflated %u pages (actual %u, used len %u)\n",
             count, b->actual, used.len);
  return 0;
}

/* Post one batch of held PFNs on the deflate queue.  The pages stay mapped
   until the ack, then and only then go back to Mach: the host is always
   told before the pages are reusable, which is what MUST_TELL_HOST
   demands.  *GONE is the number of pages actually selected, which may be
   less than WANT.  */
error_t
vballoon_dev_deflate (struct vballoon *b, uint32_t want, uint32_t *gone)
{
  struct virtio_buf buf;
  struct virtio_used_elem used;
  uint32_t count;
  error_t err;

  if (want > VBALLOON_BATCH_MAX)
    want = VBALLOON_BATCH_MAX;

  err = vballoon_mem_release_begin (&b->pool, want, b->dvq_pfns, &count);
  if (err)
    return err;
  *gone = count;
  if (count == 0)
    return 0;

  put_pfns (b->dvq_pfns, b->dvq_pfns, count);

  buf.addr = b->dvq_pfns_phys;
  buf.len = count * 4;
  buf.flags = 0;
  err = virtio_queue_post (&b->dvq, &buf, 1);
  if (err)
    {
      /* Nothing reached the device, so the pages were never told to
         the host; restore them to held (still wired and mapped, as
         they were before release_begin).  */
      vballoon_mem_release_rollback (&b->pool, count);
      return err;
    }
  err = virtio_queue_wait_used (&b->dvq, VBALLOON_TIMEOUT, &used);
  if (err)
    {
      /* The ack may still arrive after a timeout, so the pages stay
         pending and mapped; the daemon exits on this error and
         process teardown handles the rest.  */
      fprintf (stderr, "virtio-balloon: deflate wait failed: %s\n",
               strerror (err));
      return err;
    }

  vballoon_mem_release_commit (&b->pool);
  b->actual -= count;
  vballoon_dev_set_actual (b, b->actual);
  if (vballoon_verbose)
    fprintf (stderr,
             "virtio-balloon: deflated %u pages (actual %u, used len %u)\n",
             count, b->actual, used.len);
  return 0;
}

/* Best-effort shutdown deflation: tell the host about every held page and
   wait for each ack before the pages go back to Mach.  Errors are logged
   and ignored; teardown resets the device regardless.  */
void
vballoon_dev_release_all (struct vballoon *b)
{
  while (vballoon_pool_held (&b->pool) > 0)
    {
      uint32_t gone;
      error_t err = vballoon_dev_deflate (b, ~0u, &gone);
      if (err || gone == 0)
        {
          fprintf (stderr, "virtio-balloon: shutdown release incomplete "
                   "(held %u)\n", vballoon_pool_held (&b->pool));
          break;
        }
    }
}

void
vballoon_dev_quiesce (struct vballoon *b)
{
  virtio_irq_uninstall (&b->irq);
}
