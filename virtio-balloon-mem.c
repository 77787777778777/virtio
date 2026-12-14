/* Balloon page pool: the PFNs exchanged with the host must be pages the
   driver owns and can withhold from guest use, so the backing is Mach VM
   memory taken through the same privileged-host-port path as the vring DMA
   buffers.  vm_allocate_contiguous returns the machine physical address of
   a power-of-two block, which is exactly the PFN the balloon protocol
   wants; inflating claims pages from chunks, deflating selects them, and a
   chunk is unmapped only once its last page has been acknowledged back.

   A contiguous buddy block cannot always be placed as the guest
   fragments, and GNU Mach refuses blocks at or above its largest buddy
   order altogether, so a failed contiguous allocation falls back to the
   same number of ordinary pages made resident with vm_wire() and
   enumerated with vm_pages_phys().  Both strategies yield wired,
   immovable pages and per-page PFNs; the chunk records which one it
   used only so teardown drops the explicit wire hold exactly once
   (scattered) before deallocating, while contiguous chunks rely on
   vm_allocate_contiguous leaving the mapping wired.

   The pool is touched only by the single convergence thread, but the lock
   is kept because the accounting is shared state and the discipline costs
   nothing.  */

#include <errno.h>
#include <mach.h>
#include <mach/gnumach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "virtio-balloon.h"

#define VBALLOON_CHUNK_BYTES \
  ((vm_size_t) VBALLOON_CHUNK_PAGES << VBALLOON_PFN_SHIFT)

/* Reserve a slot in the chunk table.  The slot is published only after
   the backing allocation succeeds, so a failed grab consumes nothing.  */
static error_t
vballoon_chunk_reserve (struct vballoon_pool *p,
                        struct vballoon_chunk **out)
{
  if (p->nchunks == p->chunks_cap)
    {
      size_t cap = p->chunks_cap ? p->chunks_cap * 2 : 8;
      struct vballoon_chunk *chunks =
        realloc (p->chunks, cap * sizeof *chunks);
      if (!chunks)
        return ENOMEM;
      p->chunks = chunks;
      p->chunks_cap = cap;
    }

  *out = &p->chunks[p->nchunks++];
  memset (*out, 0, sizeof **out);
  return 0;
}

/* Convert a page-aligned machine address to a balloon PFN, rejecting
   frames the 32-bit wire format cannot represent (above 16 TiB would
   wrap to a wrong frame) and, for scattered enumeration, frame 0
   (which vm_pages_phys returns for a page with no backing, and which
   must never be handed to the host).  Shared by the contiguous fill
   and the scattered enumeration so the bound lives in exactly one
   place; allow_zero distinguishes the two callers.  */
static error_t
vballoon_pfn_from_phys (uint64_t paddr, int allow_zero, uint32_t *out)
{
  uint64_t pfn;

  if (!allow_zero && paddr == 0)
    return EINVAL;
  if ((paddr & ((1ULL << VBALLOON_PFN_SHIFT) - 1)) != 0)
    return EINVAL;
  pfn = paddr >> VBALLOON_PFN_SHIFT;
  if (pfn > 0xffffffffULL)
    return EOVERFLOW;
  *out = (uint32_t) pfn;
  return 0;
}

/* Fill C->pfns from a contiguous base physical address.  The PFN array
   itself is ordinary malloc memory: unlike the pages it describes, it
   is never handed to the device, so it needs no wiring.  */
static error_t
vballoon_chunk_fill_contiguous (struct vballoon_chunk *c, uint64_t paddr)
{
  uint32_t i;

  c->pfns = malloc (c->total * sizeof *c->pfns);
  if (!c->pfns)
    return ENOMEM;
  for (i = 0; i < c->total; i++)
    {
      error_t err = vballoon_pfn_from_phys (paddr + ((uint64_t) i << 12),
                                            1, &c->pfns[i]);
      if (err)
        {
          free (c->pfns);
          c->pfns = NULL;
          return err;
        }
    }
  return 0;
}

/* Allocate C->total scattered pages, wire them resident, and record
   every PFN.  vm_wire(VM_PROT_READ|VM_PROT_WRITE) fault-wires the whole
   anonymous range, after which vm_pages_phys can enumerate the frames;
   a zero entry would name frame 0, so it is treated as a hard failure
   and the range is unwired and freed before returning.  On success the
   caller owns one explicit wire hold, dropped in
   vballoon_chunk_release().  */
static error_t
vballoon_chunk_alloc_scattered (struct vballoon_chunk *c)
{
  mach_port_t master_host, device_master;
  vm_address_t addr = 0;
  vm_address_t phys_addr = 0;
  rpc_phys_addr_t *phys = NULL;
  mach_msg_type_number_t count;
  kern_return_t kr;
  uint32_t i;
  error_t err;

  kr = get_privileged_ports (&master_host, &device_master);
  if (kr != KERN_SUCCESS)
    return EIO;
  mach_port_deallocate (mach_task_self (), device_master);

  kr = vm_allocate (mach_task_self (), &addr, VBALLOON_CHUNK_BYTES, TRUE);
  if (kr != KERN_SUCCESS)
    {
      mach_port_deallocate (mach_task_self (), master_host);
      return ENOMEM;
    }
  c->vaddr = addr;

  kr = vm_wire (master_host, mach_task_self (), addr, VBALLOON_CHUNK_BYTES,
                VM_PROT_READ | VM_PROT_WRITE);
  if (kr != KERN_SUCCESS)
    {
      fprintf (stderr, "virtio-balloon: vm_wire (%zu) = %d\n",
               (size_t) VBALLOON_CHUNK_BYTES, kr);
      mach_port_deallocate (mach_task_self (), master_host);
      err = ENOMEM;
      goto fail_dealloc;
    }

  c->pfns = malloc (c->total * sizeof *c->pfns);
  if (!c->pfns)
    {
      err = ENOMEM;
      goto fail_unwire;
    }

  count = c->total;
  /* The vm_pages_phys stub fills a caller-supplied buffer when one is
     large enough, otherwise it replaces it with a Mach allocation the
     caller must vm_deallocate; a Mach buffer satisfies both cases and
     keeps the failure path a single vm_deallocate.  */
  kr = vm_allocate (mach_task_self (), &phys_addr,
                    count * sizeof *phys, TRUE);
  if (kr != KERN_SUCCESS)
    {
      err = ENOMEM;
      goto fail_unwire;
    }
  phys = (rpc_phys_addr_t *) phys_addr;

  kr = vm_pages_phys (master_host, mach_task_self (), addr,
                      VBALLOON_CHUNK_BYTES, &phys, &count);
  if (kr != KERN_SUCCESS || count != c->total)
    {
      fprintf (stderr, "virtio-balloon: vm_pages_phys (%zu) = %d, count %u\n",
               (size_t) VBALLOON_CHUNK_BYTES, kr, count);
      if (phys)
        vm_deallocate (mach_task_self (), (vm_address_t) phys,
                       count * sizeof *phys);
      err = EIO;
      goto fail_unwire;
    }
  for (i = 0; i < c->total; i++)
    {
      error_t perr = vballoon_pfn_from_phys (phys[i], 0, &c->pfns[i]);
      if (perr)
        {
          fprintf (stderr, "virtio-balloon: vm_pages_phys page %u is "
                   "not a usable frame (%#llx): %s\n", i,
                   (unsigned long long) phys[i], strerror (perr));
          vm_deallocate (mach_task_self (), (vm_address_t) phys,
                         count * sizeof *phys);
          err = perr == EOVERFLOW ? EOVERFLOW : EIO;
          goto fail_unwire;
        }
    }
  vm_deallocate (mach_task_self (), (vm_address_t) phys,
                 count * sizeof *phys);
  mach_port_deallocate (mach_task_self (), master_host);
  return 0;

fail_unwire:
  vm_wire (master_host, mach_task_self (), addr, VBALLOON_CHUNK_BYTES,
           VM_PROT_NONE);
  mach_port_deallocate (mach_task_self (), master_host);
fail_dealloc:
  vm_deallocate (mach_task_self (), addr, VBALLOON_CHUNK_BYTES);
  free (c->pfns);
  c->pfns = NULL;
  c->vaddr = 0;
  return err;
}

/* Try one contiguous chunk first (cheapest PFN derivation and one
   kernel allocation), and fall back to scattered wired pages when the
   buddy block cannot be placed.  Only a genuine allocation failure of
   both strategies reports an error to the caller.  */
static error_t
vballoon_chunk_alloc (struct vballoon_pool *p)
{
  struct vballoon_chunk *c;
  void *vaddr;
  uint64_t paddr;
  error_t err;

  err = vballoon_chunk_reserve (p, &c);
  if (err)
    return err;
  c->total = VBALLOON_CHUNK_PAGES;

  err = virtio_dma_alloc (p->pci, VBALLOON_CHUNK_BYTES, &vaddr, &paddr);
  if (!err)
    {
      c->vaddr = (vm_address_t) vaddr;
      c->kind = VBALLOON_CHUNK_CONTIGUOUS;
      err = vballoon_chunk_fill_contiguous (c, paddr);
      if (!err)
        return 0;
      vm_deallocate (mach_task_self (), c->vaddr, VBALLOON_CHUNK_BYTES);
      c->vaddr = 0;
      /* PFN-array allocation failed (or overflow): fall through to the
         scattered attempt rather than failing the whole grab, since
         the array failure does not imply the guest is out of frames.  */
    }

  /* The contiguous block could not be placed (fragmentation or the
     buddy order limit); scattered wired pages have no placement
     constraint beyond total free frames.  */
  err = vballoon_chunk_alloc_scattered (c);
  if (err)
    {
      p->nchunks--;
      return err;
    }
  c->kind = VBALLOON_CHUNK_SCATTERED;
  return 0;
}

/* Return one fully-deflated chunk to Mach: drop the explicit wire hold
   first for scattered chunks, then deallocate and free the PFN array.
   Contiguous chunks carry no explicit hold to drop.  */
static void
vballoon_chunk_release (struct vballoon_chunk *c)
{
  if (c->kind == VBALLOON_CHUNK_SCATTERED)
    {
      mach_port_t master_host, device_master;
      kern_return_t kr =
        get_privileged_ports (&master_host, &device_master);
      if (kr == KERN_SUCCESS)
        {
          vm_wire (master_host, mach_task_self (), c->vaddr,
                   VBALLOON_CHUNK_BYTES, VM_PROT_NONE);
          mach_port_deallocate (mach_task_self (), master_host);
          mach_port_deallocate (mach_task_self (), device_master);
        }
      else
        fprintf (stderr, "virtio-balloon: cannot unwire scattered chunk "
                 "at %#lx (%d); deallocating anyway\n",
                 (unsigned long) c->vaddr, kr);
    }
  vm_deallocate (mach_task_self (), c->vaddr, VBALLOON_CHUNK_BYTES);
  free (c->pfns);
}

void
vballoon_mem_init (struct vballoon_pool *p, struct virtio_pci_dev *pci)
{
  memset (p, 0, sizeof *p);
  pthread_mutex_init (&p->lock, NULL);
  p->pci = pci;
}

/* Free every remaining chunk, unwiring scattered ones first.  Called at
   process teardown after the device has been reset/quiesced, so no
   PFN can still be in flight to the host.  */
void
vballoon_mem_fini (struct vballoon_pool *p)
{
  size_t k;

  pthread_mutex_lock (&p->lock);
  for (k = 0; k < p->nchunks; k++)
    vballoon_chunk_release (&p->chunks[k]);
  free (p->chunks);
  p->chunks = NULL;
  p->nchunks = p->chunks_cap = 0;
  p->held = 0;
  pthread_mutex_unlock (&p->lock);
  pthread_mutex_destroy (&p->lock);
}

uint32_t
vballoon_pool_held (struct vballoon_pool *p)
{
  uint32_t held;

  pthread_mutex_lock (&p->lock);
  held = p->held;
  pthread_mutex_unlock (&p->lock);
  return held;
}

/* Claim up to WANT pages for the balloon and return their PFNs.  Pages are
   claimed [held, held+k) within each chunk so inflate and deflate meet in
   the middle and a chunk is unmapped only when both counters reach zero.
   Claiming here cannot overstate `actual`: the caller reports pages only
   after the used ring acknowledges the batch carrying them.  */
error_t
vballoon_mem_grab (struct vballoon_pool *p, uint32_t want, uint32_t *pfns,
                   uint32_t *count)
{
  *count = 0;
  if (want == 0)
    return 0;
  /* The caller's PFN buffer holds VBALLOON_BATCH_MAX entries; clamp
     here as well as in the dev layer so no caller can overrun it.  */
  if (want > VBALLOON_BATCH_MAX)
    want = VBALLOON_BATCH_MAX;

  pthread_mutex_lock (&p->lock);
  while (*count < want)
    {
      struct vballoon_chunk *c = NULL;
      uint32_t room, take, i;
      size_t k;

      for (k = 0; k < p->nchunks; k++)
        if (p->chunks[k].held < p->chunks[k].total)
          {
            c = &p->chunks[k];
            break;
          }
      if (!c)
        {
          error_t err = vballoon_chunk_alloc (p);
          if (err)
            /* Partial batches are legal: the caller posts what it got.  */
            break;
          c = &p->chunks[p->nchunks - 1];
        }

      room = c->total - c->held;
      take = (want - *count < room) ? want - *count : room;
      for (i = 0; i < take; i++)
        pfns[(*count)++] = c->pfns[c->held + i];
      c->held += take;
      p->held += take;
    }
  pthread_mutex_unlock (&p->lock);
  return 0;
}

/* Select up to WANT held pages for return and mark them pending: they stay
   mapped until the deflate queue acknowledges the posting, which is the
   MUST_TELL_HOST ordering (the host is told before the pages are usable
   again).  */
error_t
vballoon_mem_release_begin (struct vballoon_pool *p, uint32_t want,
                            uint32_t *pfns, uint32_t *count)
{
  *count = 0;
  if (want == 0)
    return 0;
  if (want > VBALLOON_BATCH_MAX)
    want = VBALLOON_BATCH_MAX;

  pthread_mutex_lock (&p->lock);
  {
    size_t k = p->nchunks;
    while (k > 0 && *count < want)
      {
        struct vballoon_chunk *c = &p->chunks[k - 1];
        uint32_t take, i;

        k--;
        if (c->held == 0)
          continue;
        take = (want - *count < c->held) ? want - *count : c->held;
        for (i = 0; i < take; i++)
          pfns[(*count)++] = c->pfns[c->held - 1 - i];
        c->held -= take;
        c->pending += take;
        p->held -= take;
      }
  }
  pthread_mutex_unlock (&p->lock);
  return 0;
}

/* Undo the last vballoon_mem_release_begin batch without an ack: move
   its pages from pending back to held so they stay owned by the pool
   and can be re-posted.  release_begin walks chunks newest-first and
   pages held-1 downwards; rollback restores in the exact reverse order
   (oldest chunk first within the batch, pages ascending), which is the
   order that reconstructs each chunk's [held, held+pending) layout.  */
void
vballoon_mem_release_rollback (struct vballoon_pool *p, uint32_t count)
{
  size_t k;
  uint32_t left = count;

  if (count == 0)
    return;

  pthread_mutex_lock (&p->lock);
  /* Pages were taken from the tail: restore by scanning chunks in
     allocation order, taking from each chunk's pending tail first.
     Because claim order is append-only per chunk, the batch being
     undone is exactly the last `count` pending pages in that order.  */
  for (k = 0; k < p->nchunks && left; k++)
    {
      struct vballoon_chunk *c = &p->chunks[k];
      uint32_t take;
      if (c->pending == 0)
        continue;
      take = c->pending < left ? c->pending : left;
      c->pending -= take;
      c->held += take;
      p->held += take;
      left -= take;
    }
  pthread_mutex_unlock (&p->lock);
}

/* Undo the last vballoon_mem_grab batch: return its pages from held to
   free within their chunks.  grab claims chunks in allocation order;
   rollback releases in reverse order, last-first, for `count` pages.  */
void
vballoon_mem_grab_rollback (struct vballoon_pool *p, uint32_t count)
{
  size_t k = p->nchunks;
  uint32_t left = count;

  if (count == 0)
    return;

  pthread_mutex_lock (&p->lock);
  while (k > 0 && left)
    {
      struct vballoon_chunk *c;
      uint32_t take;
      k--;
      c = &p->chunks[k];
      if (c->held == 0)
        continue;
      take = c->held < left ? c->held : left;
      c->held -= take;
      p->held -= take;
      left -= take;
    }
  pthread_mutex_unlock (&p->lock);
}

/* Called only after the deflate posting has been acknowledged: the pages
   are back in guest use, so their chunks can go.  The single-outstanding
   batch per queue means pending always describes exactly the acked set.  */
void
vballoon_mem_release_commit (struct vballoon_pool *p)
{
  pthread_mutex_lock (&p->lock);
  {
    size_t k = 0;
    while (k < p->nchunks)
      {
        struct vballoon_chunk *c = &p->chunks[k];
        c->pending = 0;
        if (c->held == 0)
          {
            vballoon_chunk_release (c);
            p->chunks[k] = p->chunks[--p->nchunks];
            continue;
          }
        k++;
      }
  }
  pthread_mutex_unlock (&p->lock);
}
