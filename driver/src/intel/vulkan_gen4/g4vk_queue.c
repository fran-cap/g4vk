/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_batch_chain.c; crocus crocus_batch.c.
 *
 * Queue submission: DRM_IOCTL_I915_GEM_EXECBUFFER2 on the render ring with
 * the device's GEM context, relocations (no softpin: one global GTT shared
 * with every other client, docs/research/04 section 1.3) and binary DRM
 * syncobjs through I915_EXEC_FENCE_ARRAY.
 *
 * One execbuf per command buffer, in submission order.  Chaining command
 * buffers into one execbuf would mean patching the MI_BATCH_BUFFER_END of
 * each into an MI_BATCH_BUFFER_START, which breaks for command buffers
 * submitted more than once or still pending; the ring executes execbufs in
 * order anyway (no scheduler on Gen4), so the only cost is ioctl overhead.
 * The waits go on the first execbuf, the signals on the last.  A submission
 * with waits or signals but no command buffers uses the device's trivial
 * batch.
 *
 * Split command buffers (host operations: indirect draws and CPU jobs,
 * struct g4vk_host_op) are one execbuf per segment.  Before a segment that has
 * host operations is submitted, the previous segment's execbuf is waited
 * for on the CPU (GEM_WAIT on that segment's first batch BO, which no later
 * execbuf references), then the operations run.  Each segment's execbuf
 * lists only its own batch BOs and the state BOs current while it was
 * recorded (segment_range), plus their relocation targets.  The
 * first segment never has host operations (g4vk_cmd_buffer_split), so the
 * wait covers, in this order: the submission's wait semaphores (attached
 * to the first execbuf), every execbuf submitted earlier on this queue (the
 * render ring executes one context's requests in order), and every command
 * recorded before the operation in the same command buffer.  A split segment
 * ends with MI_FLUSH, the last batch of a command buffer does not; on Gen4 the
 * kernel ends every request with MI_FLUSH (i915 gen3_emit_breadcrumb), so GPU
 * writes of earlier execbufs (a copy into the indirect buffer) reach the CPU
 * read; CPU writes are drained (sfence) before the next execbuf.  A
 * CPU job that fails loses the device.  The submit call blocks for as long
 * as that takes.
 *
 * Each relocation carries the address its dword holds
 * (g4vk_reloc::presumed): the kernel skips the rewrite when that matches
 * the target's placement, so it must describe the memory, not the target's
 * latest known offset.  It is refreshed after every successful execbuf that
 * passes its BO and invalidated after a failed one.  When every relocation
 * of an execbuf already holds its target's last reported placement, the
 * execbuf carries I915_EXEC_NO_RELOC (execbuf_submit); the relocation lists
 * are passed complete either way. */

#include "g4vk_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>

#include "common/i915/intel_gem.h"
#include "common/intel_gem.h"
#include "compiler/elk/elk_isa_info.h"
#include "decoder/intel_decoder.h"
#include "dev/intel_debug.h"
#include "drm-uapi/i915_drm.h"
#include "util/cache_ops.h"
#include "util/os_misc.h"
#include "util/os_time.h"
#include "util/stack_array.h"
#include "util/u_math.h"
#include "vk_drm_syncobj.h"
#include "vk_sync_dummy.h"

/* struct g4vk_execbuf lives in the queue (g4vk_private.h): its arrays keep
 * their storage from one execbuf and one submission to the next, so a
 * steady state allocates nothing here. */
static void
execbuf_reset(struct g4vk_execbuf *eb, struct g4vk_device *device)
{
   eb->device = device;
   util_dynarray_clear(&eb->objects);
   util_dynarray_clear(&eb->bos);
   util_dynarray_clear(&eb->relocs);
   util_dynarray_clear(&eb->fences);
   eb->serial = ++device->exec_serial;
}

void
g4vk_queue_finish_exec(struct g4vk_queue *queue)
{
   struct g4vk_execbuf *eb = &queue->exec;
   util_dynarray_fini(&eb->objects);
   util_dynarray_fini(&eb->bos);
   util_dynarray_fini(&eb->relocs);
   util_dynarray_fini(&eb->fences);
   util_dynarray_fini(&queue->units);
}

static uint32_t
execbuf_bo_count(const struct g4vk_execbuf *eb)
{
   return util_dynarray_num_elements(&eb->bos, struct g4vk_bo *);
}

static struct drm_i915_gem_exec_object2 *
execbuf_object(struct g4vk_execbuf *eb, uint32_t index)
{
   return util_dynarray_element(&eb->objects,
                                struct drm_i915_gem_exec_object2, index);
}

/* Adds @bo to the validation list once; returns false on OOM. */
static bool
execbuf_add_bo(struct g4vk_execbuf *eb, struct g4vk_bo *bo, bool write)
{
   if (bo->exec_serial == eb->serial) {
      if (write)
         execbuf_object(eb, bo->exec_index)->flags |= EXEC_OBJECT_WRITE;
      return true;
   }

   struct drm_i915_gem_exec_object2 obj = {
      .handle = bo->gem_handle,
      .offset = bo->presumed_offset,
      /* No EXEC_OBJECT_SUPPORTS_48B_ADDRESS (32-bit GTT), no PINNED. */
      .flags = write ? EXEC_OBJECT_WRITE : 0,
   };
   if (!g4vk_dynarray_push(&eb->objects, struct drm_i915_gem_exec_object2,
                             obj) ||
       !g4vk_dynarray_push(&eb->bos, struct g4vk_bo *, bo))
      return false;

   bo->exec_index = execbuf_bo_count(eb) - 1;
   bo->exec_serial = eb->serial;
   return true;
}

static bool
execbuf_add_fence(struct g4vk_execbuf *eb, struct vk_sync *sync,
                  uint32_t flags)
{
   struct vk_drm_syncobj *syncobj = vk_sync_as_drm_syncobj(sync);
   assert(syncobj != NULL);

   struct drm_i915_gem_exec_fence fence = {
      .handle = syncobj->syncobj,
      .flags = flags,
   };
   return g4vk_dynarray_push(&eb->fences, struct drm_i915_gem_exec_fence,
                               fence);
}

/* The BOs carrying relocations that one execbuf passes: batch_bos[batch_begin,
 * batch_end) and state_bos[state_begin, state_end).
 */
struct reloc_range {
   uint32_t batch_begin, batch_end;
   uint32_t state_begin, state_end;
};

/* Every BO of @cmd. */
static struct reloc_range
cmd_buffer_range(const struct g4vk_cmd_buffer *cmd)
{
   return (struct reloc_range) {
      .batch_end =
         util_dynarray_num_elements(&cmd->batch_bos, struct g4vk_batch_bo *),
      .state_end =
         util_dynarray_num_elements(&cmd->state_bos, struct g4vk_batch_bo *),
   };
}

/* The BOs of segment @s (every BO if @cmd was never split).  The batch BOs
 * are the segment's own: it starts in batch_bos[first_batch] and chains
 * only to BOs recorded before the next split.  The state BOs are those that
 * were current while the segment was recorded, state_bos[first_state] up to
 * and including the next segment's first_state: the state BO that is
 * current at a split continues in the next segment, so that boundary BO is
 * passed by both, with its whole relocation list (the relocations recorded
 * by the other segment are valid too, and their targets are added, which is
 * only a superset).  No command of a segment points at a state BO outside
 * this range: the draw state is invalidated at every split and at every
 * state-BO switch (g4vk_cmd_buffer_split, g4vk_cmd_buffer_state_reserve),
 * and Surface State Base Address is the current state BO.  first_state is 0
 * for a split recorded before any state BO existed; the range is then a
 * superset by one BO at most.
 */
static struct reloc_range
segment_range(const struct g4vk_cmd_buffer *cmd, uint32_t s)
{
   struct reloc_range r = cmd_buffer_range(cmd);
   const uint32_t seg_count =
      util_dynarray_num_elements(&cmd->segments, struct g4vk_segment);
   if (seg_count == 0)
      return r;

   const struct g4vk_segment *seg =
      util_dynarray_element(&cmd->segments, struct g4vk_segment, s);
   const uint32_t batch_count = r.batch_end, state_count = r.state_end;
   r.batch_begin = seg->first_batch;
   if (s + 1 < seg_count) {
      r.batch_end = seg[1].first_batch;
      r.state_end = MIN2(seg[1].first_state + 1, state_count);
   }
   r.state_begin = MIN2(seg->first_state, r.state_end);
   assert(r.batch_begin < r.batch_end && r.batch_end <= batch_count);
   (void)batch_count;
   return r;
}

/* Iterates @b (struct g4vk_batch_bo **) over the BOs of @cmd in @range: the
 * batch BOs in execution order, then the state BOs.
 */
#define range_foreach_reloc_bo(cmd, range, b)                               \
   for (uint32_t _l = 0; _l < 2; _l++)                                      \
      for (struct g4vk_batch_bo **b =                                       \
              util_dynarray_element(_l ? &(cmd)->state_bos                  \
                                       : &(cmd)->batch_bos,                 \
                                    struct g4vk_batch_bo *,                 \
                                    _l ? (range)->state_begin               \
                                       : (range)->batch_begin),             \
              **_end = util_dynarray_element(_l ? &(cmd)->state_bos         \
                                                : &(cmd)->batch_bos,        \
                                             struct g4vk_batch_bo *,        \
                                             _l ? (range)->state_end        \
                                                : (range)->batch_end);      \
           b < _end; b++)

/* Validation list for one segment of a command buffer: the segment's first
 * batch BO at index 0 (I915_EXEC_BATCH_FIRST), then the segment's batch and
 * state BOs (@range) and every BO a relocation in them points at.  Every BO
 * listed with relocations has its complete list, and every target of those
 * relocations is listed: the kernel can process all of them whatever
 * moved, and the targets stay busy for as long as the BO holding their
 * addresses executes.  Relocation entries are written with validation list
 * indices (I915_EXEC_HANDLE_LUT), one contiguous array per BO.
 *
 * *@relocs_current is set if I915_EXEC_NO_RELOC may be used: every passed
 * relocation's presumed value (the address its dword holds) equals its
 * target's presumed_offset, which is also the execobject.offset passed for
 * the target (execbuf_add_bo; presumed_offset does not change while the
 * list is built), and no target is unbound (presumed_offset 0, the value of
 * a BO no execbuf has placed yet; as in hasvk, NO_RELOC is only used to
 * echo placements the kernel reported).  The lists are complete and valid
 * whatever is decided here.
 */
static bool
execbuf_add_cmd_buffer(struct g4vk_execbuf *eb, struct g4vk_cmd_buffer *cmd,
                       const struct reloc_range *range,
                       struct g4vk_batch_bo *first, bool *relocs_current)
{
   *relocs_current = false;
   if (!execbuf_add_bo(eb, first->bo, false))
      return false;
   uint32_t total = 0;
   range_foreach_reloc_bo(cmd, range, b) {
      if (!execbuf_add_bo(eb, (*b)->bo, false))
         return false;
      total += util_dynarray_num_elements(&(*b)->relocs, struct g4vk_reloc);
   }

   /* The entries are reserved up front so that relocs_ptr stays valid; the
    * objects array may still grow while the targets are added, so the
    * owning object is looked up by index after each list.
    * (util_dynarray_resize() returns NULL when growing by zero.)
    */
   if (total > 0 &&
       !util_dynarray_resize(&eb->relocs, struct drm_i915_gem_relocation_entry,
                             total))
      return false;

   /* One walk over the relocations: add each target to the validation list
    * (its index is then known) and write the kernel's entry.
    */
   struct drm_i915_gem_relocation_entry *out = eb->relocs.data;
   uint64_t mismatch = 0;
   bool unbound = false;
   range_foreach_reloc_bo(cmd, range, b) {
      struct drm_i915_gem_relocation_entry *list = out;
      util_dynarray_foreach(&(*b)->relocs, struct g4vk_reloc, r) {
         if (!execbuf_add_bo(eb, r->target, r->write))
            return false;
         *out++ = (struct drm_i915_gem_relocation_entry) {
            .target_handle = r->target->exec_index,
            .delta = r->delta,
            .offset = r->offset,
            .presumed_offset = r->presumed,
         };
         mismatch += r->presumed != r->target->presumed_offset;
         unbound |= r->target->presumed_offset == 0;
      }
      struct drm_i915_gem_exec_object2 *obj =
         execbuf_object(eb, (*b)->bo->exec_index);
      obj->relocation_count = out - list;
      obj->relocs_ptr = (uintptr_t)list;
   }
   *relocs_current = total > 0 && mismatch == 0 && !unbound;
   g4vk_stat_dev(eb->device, exec_relocs, total);
   g4vk_stat_dev(eb->device, exec_presumed_mismatch, mismatch);
   return true;
}

/* After a successful execbuf every relocated dword in the BOs it passed
 * (@range) holds its target's new address; every target was in the same
 * execbuf, so its presumed_offset is that address.  Relocations in other
 * BOs of @cmd (other segments) were not processed and keep describing
 * their dwords: their targets may have moved, which the next execbuf that
 * passes them finds out (presumed != presumed_offset).
 */
static void
cmd_buffer_update_presumed(struct g4vk_cmd_buffer *cmd,
                           const struct reloc_range *range)
{
   range_foreach_reloc_bo(cmd, range, b) {
      util_dynarray_foreach(&(*b)->relocs, struct g4vk_reloc, r)
         r->presumed = r->target->presumed_offset;
   }
}

/* After a failed execbuf the kernel may already have rewritten some of the
 * relocated dwords, so no presumed value is known to match memory.
 * UINT64_MAX is no 32-bit GTT address: the next execbuf that passes them
 * rewrites every entry.  All of @cmd, not only the failed execbuf's BOs: a
 * superset, which costs only kernel rewrites.
 */
static void
cmd_buffer_invalidate_presumed(struct g4vk_cmd_buffer *cmd)
{
   const struct reloc_range all = cmd_buffer_range(cmd);
   range_foreach_reloc_bo(cmd, &all, b) {
      util_dynarray_foreach(&(*b)->relocs, struct g4vk_reloc, r)
         r->presumed = UINT64_MAX;
   }
}

/* ------------------------------------------------------------------------
 * INTEL_DEBUG=bat
 * ------------------------------------------------------------------------ */

static struct intel_batch_decode_bo
decode_get_bo(void *user_data, bool ppgtt, uint64_t address)
{
   struct g4vk_execbuf *eb = user_data;

   util_dynarray_foreach(&eb->bos, struct g4vk_bo *, p) {
      struct g4vk_bo *bo = *p;
      if (bo->map != NULL && address >= bo->presumed_offset &&
          address < bo->presumed_offset + bo->size) {
         return (struct intel_batch_decode_bo) {
            .addr = address,
            .size = bo->size - (address - bo->presumed_offset),
            .map = (char *)bo->map + (address - bo->presumed_offset),
         };
      }
   }
   return (struct intel_batch_decode_bo) { 0 };
}

struct g4vk_decoder {
   struct intel_batch_decode_ctx ctx;
   struct elk_isa_info isa;
};

VkResult
g4vk_device_init_batch_decoder(struct g4vk_device *device)
{
   process_intel_debug_variable();
   if (!INTEL_DEBUG(DEBUG_BATCH))
      return VK_SUCCESS;

   struct g4vk_decoder *dec =
      vk_zalloc(&device->vk.alloc, sizeof(*dec), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (dec == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   elk_init_isa_info(&dec->isa, &device->physical->info);
   intel_batch_decode_ctx_init_elk(&dec->ctx, &dec->isa,
                                   &device->physical->info, stderr,
                                   INTEL_BATCH_DECODE_DEFAULT_FLAGS, NULL,
                                   decode_get_bo, NULL, NULL);
   device->decoder = &dec->ctx;
   return VK_SUCCESS;
}

void
g4vk_device_finish_batch_decoder(struct g4vk_device *device)
{
   if (device->decoder == NULL)
      return;

   struct g4vk_decoder *dec =
      container_of(device->decoder, struct g4vk_decoder, ctx);
   intel_batch_decode_ctx_finish(&dec->ctx);
   vk_free(&device->vk.alloc, dec);
   device->decoder = NULL;
}

/* After the execbuf, so that presumed offsets and the relocated addresses
 * in the batches are the real ones.  Each batch BO is printed on its own,
 * up to its MI_BATCH_BUFFER_START: gen4 genxml (gen40.xml) describes
 * neither MI_BATCH_BUFFER_START nor MI_BATCH_BUFFER_END, so the decoder
 * neither follows the chain nor knows the command's length (it guesses
 * one from the header and would read past the end of the BO).
 */
static void
decode_execbuf(struct g4vk_execbuf *eb, struct g4vk_cmd_buffer *cmd,
               const struct reloc_range *range)
{
   struct intel_batch_decode_ctx *ctx = eb->device->decoder;
   ctx->user_data = eb;

   if (cmd == NULL) {
      struct g4vk_bo *bo = eb->device->trivial_batch_bo;
      fprintf(stderr, "g4vk: trivial batch @ 0x%08" PRIx64 "\n",
              bo->presumed_offset);
      intel_print_batch(ctx, bo->map, 8, bo->presumed_offset, false);
      return;
   }

   /* Only the BOs this execbuf passed: the others' addresses are not
    * necessarily current.
    */
   for (uint32_t i = range->state_begin; i < range->state_end; i++) {
      struct g4vk_batch_bo *const *b =
         util_dynarray_element(&cmd->state_bos, struct g4vk_batch_bo *, i);
      fprintf(stderr, "g4vk: command buffer %p state BO %u @ 0x%08" PRIx64
              ", %u bytes, %u relocations\n", (void *)cmd, i,
              (*b)->bo->presumed_offset, (*b)->used,
              (unsigned)util_dynarray_num_elements(&(*b)->relocs,
                                                        struct g4vk_reloc));
   }

   for (uint32_t i = range->batch_begin; i < range->batch_end; i++) {
      struct g4vk_batch_bo *const *b =
         util_dynarray_element(&cmd->batch_bos, struct g4vk_batch_bo *, i);
      fprintf(stderr, "g4vk: command buffer %p batch BO %u @ 0x%08" PRIx64
              ", %u bytes, %u relocations\n", (void *)cmd, i,
              (*b)->bo->presumed_offset, (*b)->used,
              (unsigned)util_dynarray_num_elements(&(*b)->relocs,
                                                        struct g4vk_reloc));
      const uint32_t size = (*b)->chain_offset ? (*b)->chain_offset
                                               : (*b)->used;
      intel_print_batch(ctx, (*b)->bo->map, size,
                        (*b)->bo->presumed_offset, false);
      if ((*b)->chain_offset) {
         const uint32_t *dw =
            (const uint32_t *)(*b)->bo->map + (*b)->chain_offset / 4;
         fprintf(stderr, "0x%08" PRIx64 ":  0x%08x 0x%08x: "
                 "MI_BATCH_BUFFER_START -> 0x%08x\n",
                 (*b)->bo->presumed_offset + (*b)->chain_offset,
                 dw[0], dw[1], dw[1]);
      }
   }
}

/* ------------------------------------------------------------------------
 * Submission
 * ------------------------------------------------------------------------ */

static VkResult
execbuf_submit(struct g4vk_queue *queue, struct g4vk_execbuf *eb,
               struct g4vk_cmd_buffer *cmd, const struct reloc_range *range,
               struct g4vk_batch_bo *first, bool relocs_current)
{
   struct g4vk_device *device =
      container_of(queue->vk.base.device, struct g4vk_device, vk);

   /* I915_EXEC_NO_RELOC (i915_drm.h: "the command stream and auxiliary
    * state buffers already holds the correct presumed addresses and so the
    * relocation process may be skipped if no buffers need to be moved"),
    * on the contract crocus and hasvk state: the address in each relocated
    * dword equals the relocation's presumed_offset, which equals its
    * target's execobject.offset (execbuf_add_cmd_buffer checks both), and
    * every object the batch writes carries EXEC_OBJECT_WRITE (r->write).
    * If an object has to be moved anyway (evicted from the shared GTT by
    * another client since, or a placement the kernel does not keep), the
    * kernel is expected to fall back to processing the relocation lists,
    * which are complete; crocus relies on the same fallback for every new
    * BO.  Batches are never patched in userspace: under SIMULTANEOUS_USE a
    * batch may be executing.  G4VK_DEBUG=forcereloc never sets the flag.
    */
   const bool has_relocs =
      util_dynarray_num_elements(&eb->relocs,
                                 struct drm_i915_gem_relocation_entry) > 0;
   const bool no_reloc = relocs_current && has_relocs &&
                         !(g4vk_debug & G4VK_DEBUG_FORCERELOC);

   uint32_t batch_len;
   if (cmd != NULL) {
      assert(first->bo->exec_index == 0);
      batch_len = align(first->used, 8);
   } else {
      batch_len = 8;
   }

   const uint32_t fence_count =
      util_dynarray_num_elements(&eb->fences, struct drm_i915_gem_exec_fence);

   struct drm_i915_gem_execbuffer2 execbuf = {
      .buffers_ptr = (uintptr_t)eb->objects.data,
      .buffer_count = execbuf_bo_count(eb),
      .batch_start_offset = 0,
      .batch_len = batch_len,
      .flags = I915_EXEC_RENDER | I915_EXEC_HANDLE_LUT |
               I915_EXEC_BATCH_FIRST |
               (no_reloc ? I915_EXEC_NO_RELOC : 0) |
               (fence_count ? I915_EXEC_FENCE_ARRAY : 0),
      .rsvd1 = device->context_id,
      /* Without I915_EXEC_FENCE_ARRAY i915 rejects a non-zero cliprects_ptr
       * (EINVAL); a cleared dynarray keeps its storage, so the execbuf
       * after one with fences (the next segment of a command buffer that
       * waits on a semaphore) must not pass it.
       */
      .num_cliprects = fence_count,
      .cliprects_ptr = fence_count ? (uintptr_t)eb->fences.data : 0,
   };

   /* Drain the CPU's write-combining buffers (HOST_COHERENT memory and the
    * batches themselves are written through WC maps).
    */
#if defined(__i386__) || defined(__x86_64__)
   __builtin_ia32_sfence();
#endif

   const int64_t start = unlikely(g4vk_perf) ? os_time_get_nano() : 0;
   int ret = i915_gem_execbuf_ioctl(device->fd, &device->physical->info,
                                    &execbuf);
   const int err = errno;
   g4vk_stat_dev(device, execbuf_ns, os_time_get_nano() - start);
   if (ret != 0) {
      if (cmd != NULL)
         cmd_buffer_invalidate_presumed(cmd);
      if (err == ENOMEM || err == ENOSPC) {
         return g4vk_loud_errorf(queue, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                                 "execbuf failed: %s", strerror(err));
      }
      /* EIO: the context was banned after a GPU hang (it is created
       * non-recoverable).  Anything else is a driver bug.  Either way no
       * signal operation will ever complete.
       */
      mesa_loge("g4vk: execbuf failed: %s; device lost", strerror(err));
      return vk_queue_set_lost(&queue->vk, "execbuf failed: %s",
                               strerror(err));
   }

   g4vk_stat_dev(device, execbufs, 1);
   if (unlikely(g4vk_perf))
      g4vk_stats_exec_objects(device, execbuf_bo_count(eb));
   if (no_reloc)
      g4vk_stat_dev(device, exec_no_reloc, 1);
   else if (has_relocs && !(g4vk_debug & G4VK_DEBUG_FORCERELOC))
      g4vk_stat_dev(device, exec_no_reloc_refused, 1);

   /* Kernel placement for the next submission's presumed offsets.  An
    * object placed before that the kernel put elsewhere counts as moved
    * (with NO_RELOC set, the kernel then had to process the relocation
    * lists after all).
    */
   uint64_t moved = 0;
   for (uint32_t i = 0; i < execbuf_bo_count(eb); i++) {
      struct g4vk_bo *bo = *util_dynarray_element(&eb->bos, struct g4vk_bo *, i);
      const uint64_t offset = execbuf_object(eb, i)->offset;
      moved += bo->presumed_offset != 0 && bo->presumed_offset != offset;
      bo->presumed_offset = offset;
   }
   g4vk_stat_dev(device, exec_moved, moved);
   if (no_reloc && moved > 0)
      g4vk_stat_dev(device, exec_no_reloc_moved, 1);
   if (cmd != NULL)
      cmd_buffer_update_presumed(cmd, range);

   if (device->decoder)
      decode_execbuf(eb, cmd, range);

   return VK_SUCCESS;
}

/* Waits until every execbuf that references @bo has completed. */
static VkResult
wait_bo_idle(struct g4vk_queue *queue, struct g4vk_bo *bo)
{
   struct g4vk_device *device =
      container_of(queue->vk.base.device, struct g4vk_device, vk);

   /* No timeout: a hung batch is reset by the kernel's hangcheck, which
    * completes the request (the context is then banned and the next
    * execbuf reports the loss).
    */
   struct drm_i915_gem_wait wait = {
      .bo_handle = bo->gem_handle,
      .timeout_ns = -1,
   };
   const int64_t start = unlikely(g4vk_perf) ? os_time_get_nano() : 0;
   const int ret = intel_ioctl(device->fd, DRM_IOCTL_I915_GEM_WAIT, &wait);
   const int err = errno;
   g4vk_stat_dev(device, gem_waits, 1);
   g4vk_stat_dev(device, gem_wait_ns, os_time_get_nano() - start);
   if (ret != 0) {
      mesa_loge("g4vk: GEM_WAIT failed: %s; device lost", strerror(err));
      return vk_queue_set_lost(&queue->vk, "GEM_WAIT failed: %s",
                               strerror(err));
   }
   return VK_SUCCESS;
}

static VkResult
run_host_ops(struct g4vk_queue *queue, struct g4vk_cmd_buffer *cmd,
             uint32_t first, uint32_t end)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   for (uint32_t i = first; i < end; i++) {
      const struct g4vk_host_op *op =
         util_dynarray_element(&cmd->host_ops, struct g4vk_host_op, i);
      switch (op->kind) {
      case G4VK_HOST_OP_INDIRECT_DRAW:
         gfx45_host_op_indirect_draw(op);
         break;
      case G4VK_HOST_OP_CPU_JOB: {
         const VkResult result = op->job.execute(device, op->job.data);
         if (result != VK_SUCCESS) {
            mesa_loge("g4vk: CPU job failed: %d; device lost", result);
            return vk_queue_set_lost(&queue->vk, "CPU job failed: %d", result);
         }
         break;
      }
      }
   }
   return VK_SUCCESS;
}

/* UBO range push (genX_draw.c "UBO range push"): the copies of segment
 * @s of @cmd into its CURBE allocations, right before its execbuf and
 * after its host operations.  A copy whose allocation has had a
 * device-writable alias bound over the copied bytes since the draw was
 * recorded first waits for the memory to be idle (every earlier execbuf
 * on this queue that references it, in ring order).
 *
 * Reads go through the CPU-cached map of the memory (g4vk_bo_map_wb), not
 * the write-combined one (an uncached read per access, about 0.23-0.41 us
 * per 32-byte range on the X200s): first every source range's cache lines
 * are flushed and invalidated, each distinct (BO, offset, size) once per
 * segment (struct g4vk_queue::ubo_flushed; a range read after a wait is
 * flushed after that wait), then one MFENCE (CLFLUSH is ordered only by
 * MFENCE, which also drains this thread's WC buffers), then all copies,
 * which read memory as it is at that point: every host write ordered
 * before the segment's draws is in memory (WC writes of other threads are
 * drained by the synchronisation that orders them before vkQueueSubmit or
 * vkSetEvent), and the lines refetched are those bytes.  The writes reach
 * the state BO through its WC map like the record-time writes (drained
 * before the execbuf).
 */
static VkResult
run_ubo_pushes(struct g4vk_queue *queue, struct g4vk_cmd_buffer *cmd,
               uint32_t s)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const uint32_t total =
      util_dynarray_num_elements(&cmd->ubo_pushes, struct g4vk_ubo_push);
   const uint32_t seg_count =
      util_dynarray_num_elements(&cmd->segments, struct g4vk_segment);
   const struct g4vk_segment *seg = seg_count > 0 ?
      util_dynarray_element(&cmd->segments, struct g4vk_segment, s) : NULL;
   const uint32_t first = seg != NULL ? seg->first_push : 0;
   const uint32_t end = seg != NULL && s + 1 < seg_count ? seg[1].first_push
                                                         : total;
   if (first >= end)
      return VK_SUCCESS;

   const int64_t start = unlikely(g4vk_perf) ? os_time_get_nano() : 0;
   if (++queue->ubo_flush_stamp == 0) {
      memset(queue->ubo_flushed, 0, sizeof(queue->ubo_flushed));
      queue->ubo_flush_stamp = 1;
   }
   const uint32_t stamp = queue->ubo_flush_stamp;
   const struct g4vk_ubo_push *ops =
      util_dynarray_element(&cmd->ubo_pushes, struct g4vk_ubo_push, 0);

   /* Pass 1: waits, then the cache lines of each distinct source range. */
   uint64_t flushed = 0;
   bool cached = false;
   for (uint32_t i = first; i < end; i++) {
      const struct g4vk_ubo_push *op = &ops[i];
      bool waited = false;
      if (p_atomic_read(&op->mem->alias.gen) != op->alias_gen &&
          g4vk_mem_range_device_writable(op->mem, op->src_offset,
                                         op->src_offset + op->copy)) {
         const VkResult result = wait_bo_idle(queue, op->src);
         if (result != VK_SUCCESS)
            return result;
         g4vk_stat_dev(device, ubo_push_waits, 1);
         waited = true;
      }
      if (op->src->map_wb == op->src->map)
         continue;   /* WC fallback: uncached reads, nothing to flush */
      const uint32_t h =
         (uint32_t)(((uintptr_t)op->src >> 6) ^ (op->src_offset >> 4) ^
                    op->copy) % ARRAY_SIZE(queue->ubo_flushed);
      if (!waited && queue->ubo_flushed[h].stamp == stamp &&
          queue->ubo_flushed[h].bo == op->src &&
          queue->ubo_flushed[h].offset == op->src_offset &&
          queue->ubo_flushed[h].copy == op->copy)
         continue;
      util_flush_inval_range_no_fence((char *)op->src->map_wb +
                                      op->src_offset, op->copy);
      queue->ubo_flushed[h].bo = op->src;
      queue->ubo_flushed[h].offset = op->src_offset;
      queue->ubo_flushed[h].copy = op->copy;
      queue->ubo_flushed[h].stamp = stamp;
      flushed++;
      cached = true;
   }
   if (cached)
      util_post_flush_inval_fence();

   /* Pass 2: the copies. */
   uint64_t bytes = 0;
   for (uint32_t i = first; i < end; i++) {
      const struct g4vk_ubo_push *op = &ops[i];
      char *dst = (char *)op->state->bo->map + op->dst_offset;
      memcpy(dst, (const char *)op->src->map_wb + op->src_offset, op->copy);
      memset(dst + op->copy, 0, op->zero);
      bytes += op->copy;
   }
   g4vk_stat_dev(device, ubo_push_bytes, bytes);
   g4vk_stat_dev(device, ubo_push_flushes, flushed);
   g4vk_stat_dev(device, ubo_push_ns, os_time_get_nano() - start);
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Binary syncobjs (perf-frame3)
 *
 * g4vk's syncobj type is the runtime's (vk_drm_syncobj_get_type) with some
 * operations wrapped; the originals are in pdevice->syncobj_base.  The
 * type is still recognised as a DRM syncobj (vk_sync_type_is_drm_syncobj
 * compares finish, which is not wrapped).
 *
 * Deferred reset (G4VK_DEBUG=nolazyreset: off).  vkResetFences and the
 * runtime's reset of waited binary semaphores cost one SYNCOBJ_RESET ioctl
 * each, and an application's frame resets its fence between the wait and
 * the next submission, the part of the frame the GPU waits for.  A reset
 * syncobj that is next signalled by an execbuf (I915_EXEC_FENCE_SIGNAL) or
 * a SYNCOBJ_TRANSFER does not need the kernel reset: both replace the
 * syncobj's fence.  So the reset of a sync that nothing outside this
 * VkDevice can see (neither VK_SYNC_IS_SHAREABLE nor VK_SYNC_IS_SHARED;
 * every handle of it is this device's own, from its own fd) and whose
 * handle is below G4VK_LAZY_RESET_HANDLES only sets the handle's bit in
 * device->lazy_reset.  Every other use of the syncobj first carries the
 * reset out (lazy_reset_materialize: a CPU wait or status query, an
 * export, a move away, an execbuf wait); a signal of it (execbuf signal,
 * transfer, CPU signal, import) clears the bit instead.  The lock orders
 * the two: a reset carried out on one thread (a vkWaitForFences on the
 * fence, which Vulkan allows concurrently) cannot land after another
 * thread's execbuf has attached the new fence, because the submission
 * clears the bits under the lock and keeps it until its execbufs are in
 * (lazy_reset_claim / lazy_reset_release; a failed submission sets the
 * bits again).  A new handle (init, opaque import) starts without the bit,
 * so a destroyed handle's stale bit never reaches the syncobj that reuses
 * the number.
 * ------------------------------------------------------------------------ */

static inline struct g4vk_device *
to_g4vk_device(struct vk_device *vk)
{
   return container_of(vk, struct g4vk_device, vk);
}

static inline struct g4vk_physical_device *
sync_pdevice(struct vk_device *vk)
{
   return container_of(vk->physical, struct g4vk_physical_device, vk);
}

/* The handle whose reset may be deferred, or 0. */
static inline uint32_t
lazy_handle(struct vk_sync *sync)
{
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOLAZYRESET) ||
       (sync->flags & (VK_SYNC_IS_SHAREABLE | VK_SYNC_IS_SHARED)) ||
       !vk_sync_type_is_drm_syncobj(sync->type))
      return 0;
   const uint32_t h =
      container_of(sync, struct vk_drm_syncobj, base)->syncobj;
   return h < G4VK_LAZY_RESET_HANDLES ? h : 0;
}

static inline bool
lazy_test(struct g4vk_device *device, uint32_t h)
{
   return h != 0 &&
          (p_atomic_read(&device->lazy_reset[h / 64]) >> (h % 64)) & 1;
}

static inline void
lazy_set(struct g4vk_device *device, uint32_t h)
{
   __atomic_fetch_or(&device->lazy_reset[h / 64], 1ull << (h % 64),
                     __ATOMIC_SEQ_CST);
}

/* Clears the bit; returns whether it was set. */
static inline bool
lazy_clear(struct g4vk_device *device, uint32_t h)
{
   if (h == 0)
      return false;
   const uint64_t m = 1ull << (h % 64);
   return (__atomic_fetch_and(&device->lazy_reset[h / 64], ~m,
                              __ATOMIC_SEQ_CST) & m) != 0;
}

/* Carries out a deferred reset of @sync, if there is one. */
static VkResult
lazy_reset_materialize(struct vk_device *vk, struct vk_sync *sync)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   const uint32_t h = lazy_handle(sync);
   if (!lazy_test(device, h))
      return VK_SUCCESS;
   VkResult result = VK_SUCCESS;
   simple_mtx_lock(&device->lazy_reset_lock);
   if (lazy_clear(device, h)) {
      result = sync_pdevice(vk)->syncobj_base.reset(vk, sync);
      if (result != VK_SUCCESS)
         lazy_set(device, h);
   }
   simple_mtx_unlock(&device->lazy_reset_lock);
   return result;
}

/* Before a submission or transfer that signals @syncs (it replaces their
 * fences): takes the lock if any of them has a deferred reset, clears
 * those bits and notes their handles in @claimed[] (0: none).  Returns
 * whether the lock is held.
 */
static bool
lazy_reset_claim(struct g4vk_device *device, uint32_t count,
                 struct vk_sync *const *syncs, uint32_t *claimed)
{
   bool locked = false;
   for (uint32_t i = 0; i < count; i++) {
      claimed[i] = 0;
      const uint32_t h = lazy_handle(syncs[i]);
      if (!lazy_test(device, h))
         continue;
      if (!locked) {
         simple_mtx_lock(&device->lazy_reset_lock);
         locked = true;
      }
      if (lazy_clear(device, h))
         claimed[i] = h;
   }
   return locked;
}

/* After the signal operations of lazy_reset_claim are in the kernel (or
 * failed: then the deferred resets are put back).  By handle: the syncs
 * are not touched, because once a signal is in the kernel another thread
 * may see it and destroy the sync.  The bits are put back only after a
 * failure, when no fence was attached, so the syncs cannot signal and the
 * application cannot destroy them, unless the device is lost (the
 * execbuf's failure path marks it so before this runs).  A bit put back on
 * a handle that a new syncobj has taken meanwhile is then never seen: on
 * a lost device the runtime answers every fence and semaphore wait and
 * status query with VK_ERROR_DEVICE_LOST before it reaches the sync.
 */
static void
lazy_reset_release(struct g4vk_device *device, uint32_t count,
                   const uint32_t *claimed, bool locked, bool failed)
{
   if (failed) {
      for (uint32_t i = 0; i < count; i++) {
         if (claimed[i] != 0)
            lazy_set(device, claimed[i]);
      }
   }
   if (locked)
      simple_mtx_unlock(&device->lazy_reset_lock);
}

/* ------------------------------------------------------------------------
 * Adaptive wait (perf-frame4)
 *
 * A wait in SYNCOBJ_WAIT sleeps until the fence's interrupt.  On the
 * X200s, a frame that waits for its own submission each time (a benchmark
 * loop, an application that renders one frame at a time) pays for that
 * sleep three times: the interrupt finds the waiting core in C2 or C3
 * (exit latency up to 57 us declared, 10-30 us measured from the fence's
 * signal to the return of the ioctl); the sleeping core's deep C-state
 * also delays the GPU's completion interrupt; and the ondemand cpufreq
 * governor sees a core that is busy less than 40 % of the time and runs it
 * at 800 MHz, so the CPU work of every frame (recording, submission) takes
 * up to twice as long.  STATUS.md "Small frames, round 4" has the traces.
 *
 * A wait that is predicted to end soon is therefore done in two steps: a
 * timed sleep (clock_nanosleep on CLOCK_MONOTONIC with the thread's timer
 * slack lowered to 1 us for it; it ends before the fence is expected, by
 * the margin and by how late recent sleeps woke up), then polling
 * (SYNCOBJ_WAIT with timeout 0: i915's fence signalled() callback reads the
 * seqno the GPU wrote, so polling sees the completion before the interrupt
 * is handled) from wait_margin_ns before to wait_margin_ns after the
 * predicted signal; if the fence has not signalled by then, the blocking
 * wait as before.  The prediction is the time the execbuf that attached the
 * fence returned (sig_submit_ns, per handle) plus a running estimate of how
 * long such fences take to signal (wait_est_ns), learnt from the waits
 * themselves: a signal seen while polling is a sample, a fence that had
 * signalled before the timed sleep ended means the estimate is at least a
 * margin too long, a wait that had to block gives an upper bound.  A wait
 * predicted to last longer than wait_max_ns blocks at once (no polling at
 * display rates or for long frames); so does a wait on a fence whose
 * submission time is unknown (signalled on the CPU, imported, a handle
 * beyond the table).  The polling is bounded by twice the margin per wait
 * plus the prediction's error (on the X200s about 0.03 ms per frame at the
 * default margin of 30 us), and each poll is one ioctl.  When most recent
 * adaptive waits missed (the estimate does not predict when the fences
 * signal), the waits block as before apart from a probe now and then
 * (wait_scored, wait_try).
 *
 * G4VK_WAITSPIN=<margin_us>[,<max_us>] sets the two parameters, margin 0
 * turns it off; G4VK_DEBUG=nowaitspin turns it off.
 * ------------------------------------------------------------------------ */

#define G4VK_WAIT_MARGIN_US 30
#define G4VK_WAIT_MAX_US    1000
/* A timed sleep shorter than this is not worth its system calls. */
#define G4VK_WAIT_MIN_SLEEP_NS 20000
/* The timer slack during the timed sleep. */
#define G4VK_WAIT_SLACK_NS 1000

void
g4vk_wait_init(struct g4vk_device *device)
{
   int64_t margin_us = G4VK_WAIT_MARGIN_US, max_us = G4VK_WAIT_MAX_US;
   const char *s = os_get_option("G4VK_WAITSPIN");
   if (s != NULL && *s != '\0') {
      char *end;
      margin_us = strtoll(s, &end, 10);
      if (*end == ',')
         max_us = strtoll(end + 1, NULL, 10);
   }
   device->wait_margin_ns = MAX2(margin_us, 0) * 1000;
   device->wait_max_ns = MAX2(max_us, 0) * 1000;
   if (g4vk_debug & G4VK_DEBUG_NOWAITSPIN)
      device->wait_margin_ns = 0;
}

/* The table index of a syncobj of this device, or 0. */
static inline uint32_t
sig_handle(struct vk_sync *sync)
{
   if (!vk_sync_type_is_drm_syncobj(sync->type))
      return 0;
   const uint32_t h =
      container_of(sync, struct vk_drm_syncobj, base)->syncobj;
   return h < G4VK_LAZY_RESET_HANDLES ? h : 0;
}

static inline void
sig_set(struct g4vk_device *device, struct vk_sync *sync, int64_t t)
{
   const uint32_t h = sig_handle(sync);
   if (h != 0)
      p_atomic_set(&device->sig_submit_ns[h], t);
}

static inline int64_t
sig_get(struct g4vk_device *device, struct vk_sync *sync)
{
   const uint32_t h = sig_handle(sync);
   return h != 0 ? p_atomic_read(&device->sig_submit_ns[h]) : 0;
}

static inline void
wait_est_set(struct g4vk_device *device, int64_t est)
{
   p_atomic_set(&device->wait_est_ns, MAX2(est, 0));
}

/* Back-off: wait_miss rises by 2 for every adaptive wait that missed (the
 * fence had signalled before the timed sleep ended, or had not signalled
 * by the end of the polling) and falls by 1 for every hit.  At or above
 * G4VK_WAIT_MISS_OFF (recent hit rate below about two thirds: waits whose
 * end the estimate does not predict, e.g. a present loop whose queue depth
 * varies) only every G4VK_WAIT_PROBE-th wait takes the adaptive path; the
 * others block as before.
 */
#define G4VK_WAIT_MISS_MAX 64
#define G4VK_WAIT_MISS_OFF 32
#define G4VK_WAIT_PROBE    16

static inline void
wait_scored(struct g4vk_device *device, bool hit)
{
   const int32_t m = p_atomic_read(&device->wait_miss);
   p_atomic_set(&device->wait_miss,
                hit ? MAX2(m - 1, 0) : MIN2(m + 2, G4VK_WAIT_MISS_MAX));
}

static inline bool
wait_try(struct g4vk_device *device)
{
   if (p_atomic_read(&device->wait_miss) < G4VK_WAIT_MISS_OFF)
      return true;
   return p_atomic_inc_return(&device->wait_probe) % G4VK_WAIT_PROBE == 0;
}

static inline VkResult
wait_poll(struct vk_device *vk, uint32_t wait_count,
          const struct vk_sync_wait *waits, enum vk_sync_wait_flags flags)
{
   return sync_pdevice(vk)->syncobj_base.wait_many(vk, wait_count, waits,
                                                   flags, 0);
}

/* The timed sleep and the polling of a wait predicted to end at @due (the
 * fence's execbuf returned at @sub).  Returns VK_NOT_READY if the window
 * closed without a signal.
 */
static VkResult
sleep_and_poll(struct g4vk_device *device, uint32_t wait_count,
               const struct vk_sync_wait *waits,
               enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns,
               int64_t sub, int64_t est, int64_t now)
{
   struct vk_device *vk = &device->vk;
   const int64_t margin = device->wait_margin_ns;
   const int64_t due = sub + est;
   VkResult result;

   /* The timer fires up to the thread's timer slack after the requested
    * time (50 us by default for SCHED_OTHER threads), so the slack is set
    * to G4VK_WAIT_SLACK_NS for the sleep and put back after it (a
    * per-thread setting; the application never sees the change).
    * wait_wake_ns is how late the timed sleeps woke up recently: the exit
    * latency of the idle state the core went to (about 60 us from C3).
    */
   const int64_t wake_lat = p_atomic_read(&device->wait_wake_ns);
   const int64_t wake_ns = due - margin - G4VK_WAIT_SLACK_NS - wake_lat;
   if (wake_ns - now >= G4VK_WAIT_MIN_SLEEP_NS &&
       (uint64_t)wake_ns < abs_timeout_ns) {
      const int slack = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
      const bool set = slack > G4VK_WAIT_SLACK_NS &&
                       prctl(PR_SET_TIMERSLACK, G4VK_WAIT_SLACK_NS, 0, 0,
                             0) == 0;
      /* Without the setting, wake earlier by the slack. */
      const int64_t t = set ? wake_ns :
                        wake_ns - MAX2(slack, 0) + G4VK_WAIT_SLACK_NS;
      const struct timespec ts = {
         .tv_sec = t / 1000000000,
         .tv_nsec = t % 1000000000,
      };
      while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) ==
             EINTR)
         ;
      if (set)
         prctl(PR_SET_TIMERSLACK, slack, 0, 0, 0);
      const int64_t late = os_time_get_nano() - (t + wake_lat);
      p_atomic_set(&device->wait_wake_ns,
                   CLAMP(wake_lat + late / 4, 0, margin * 4));
      g4vk_stat_dev(device, wait_sleeps, 1);
      result = wait_poll(vk, wait_count, waits, wait_flags);
      if (result != VK_TIMEOUT) {
         /* Signalled before the sleep ended: the estimate is at least a
          * margin too long.
          */
         if (result == VK_SUCCESS) {
            g4vk_stat_dev(device, wait_late, 1);
            wait_scored(device, false);
            wait_est_set(device,
                         MIN2(est, os_time_get_nano() - sub) - margin);
         }
         return result;
      }
   }

   const int64_t poll_start = os_time_get_nano();
   const int64_t end = MAX2(due, poll_start) + margin;
   for (;;) {
      result = wait_poll(vk, wait_count, waits, wait_flags);
      now = os_time_get_nano();
      if (result != VK_TIMEOUT) {
         g4vk_stat_dev(device, wait_poll_ns, now - poll_start);
         if (result == VK_SUCCESS) {
            g4vk_stat_dev(device, wait_spin_hits, 1);
            wait_scored(device, true);
            const int64_t e = p_atomic_read(&device->wait_est_ns);
            wait_est_set(device, e + (now - sub - e) / 4);
         }
         return result;
      }
      if (now >= end || (uint64_t)now >= abs_timeout_ns)
         break;
#if defined(__i386__) || defined(__x86_64__)
      for (unsigned i = 0; i < 16; i++)
         __builtin_ia32_pause();
#endif
   }
   g4vk_stat_dev(device, wait_poll_ns, now - poll_start);
   g4vk_stat_dev(device, wait_blocked, 1);
   wait_scored(device, false);
   return VK_NOT_READY;
}

/* Returns VK_NOT_READY when the caller is to block as before. */
static VkResult
adaptive_wait(struct vk_device *vk, uint32_t wait_count,
              const struct vk_sync_wait *waits,
              enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   if (device->wait_margin_ns == 0 || wait_count == 0 ||
       (wait_flags & VK_SYNC_WAIT_PENDING))
      return VK_NOT_READY;

   /* The submission the wait is for: the last one of the waited syncs, or
    * the first for a wait on any of them.
    */
   int64_t sub = 0;
   for (uint32_t i = 0; i < wait_count; i++) {
      const int64_t t = sig_get(device, waits[i].sync);
      if (t == 0)
         return VK_NOT_READY;
      if (i == 0 || ((wait_flags & VK_SYNC_WAIT_ANY) ? t < sub : t > sub))
         sub = t;
   }
   const int64_t est = p_atomic_read(&device->wait_est_ns);
   const int64_t now = os_time_get_nano();
   if ((uint64_t)now >= abs_timeout_ns)
      return VK_NOT_READY;

   VkResult result = wait_poll(vk, wait_count, waits, wait_flags);
   if (result != VK_TIMEOUT)
      return result;
   if (sub + est - now <= device->wait_max_ns) {
      if (!wait_try(device)) {
         g4vk_stat_dev(device, wait_backoff, 1);
         goto block;
      }
      g4vk_stat_dev(device, wait_spins, 1);
      result = sleep_and_poll(device, wait_count, waits, wait_flags,
                              abs_timeout_ns, sub, est, now);
      if (result != VK_NOT_READY)
         return result;
   }

block:
   /* Also the waits predicted to be long, so that the estimate follows
    * frames that become short again.
    */
   result = sync_pdevice(vk)->syncobj_base.wait_many(vk, wait_count, waits,
                                                     wait_flags,
                                                     abs_timeout_ns);
   if (result == VK_SUCCESS) {
      /* An upper bound (it includes the wake-up): half weight. */
      const int64_t e = p_atomic_read(&device->wait_est_ns);
      wait_est_set(device, e + (os_time_get_nano() - sub - e) / 2);
   }
   return result;
}

static VkResult
g4vk_syncobj_init(struct vk_device *vk, struct vk_sync *sync,
                  uint64_t initial_value)
{
   VkResult result = sync_pdevice(vk)->syncobj_base.init(vk, sync,
                                                         initial_value);
   if (result == VK_SUCCESS) {
      /* A handle number freed by an earlier syncobj may come back. */
      const uint32_t h =
         container_of(sync, struct vk_drm_syncobj, base)->syncobj;
      if (h < G4VK_LAZY_RESET_HANDLES) {
         lazy_clear(to_g4vk_device(vk), h);
         p_atomic_set(&to_g4vk_device(vk)->sig_submit_ns[h], 0);
      }
   }
   return result;
}

static VkResult
g4vk_syncobj_reset(struct vk_device *vk, struct vk_sync *sync)
{
   sig_set(to_g4vk_device(vk), sync, 0);
   const uint32_t h = lazy_handle(sync);
   if (h != 0) {
      lazy_set(to_g4vk_device(vk), h);
      return VK_SUCCESS;
   }
   return sync_pdevice(vk)->syncobj_base.reset(vk, sync);
}

static VkResult
g4vk_syncobj_reset_many(struct vk_device *vk, uint32_t count,
                        struct vk_sync *const *syncs)
{
   STACK_ARRAY(struct vk_sync *, eager, count);
   uint32_t n = 0;
   for (uint32_t i = 0; i < count; i++) {
      sig_set(to_g4vk_device(vk), syncs[i], 0);
      const uint32_t h = lazy_handle(syncs[i]);
      if (h != 0)
         lazy_set(to_g4vk_device(vk), h);
      else
         eager[n++] = syncs[i];
   }
   VkResult result = n == 0 ? VK_SUCCESS :
      sync_pdevice(vk)->syncobj_base.reset_many(vk, n, eager);
   STACK_ARRAY_FINISH(eager);
   return result;
}

static VkResult
g4vk_syncobj_signal(struct vk_device *vk, struct vk_sync *sync,
                    uint64_t value)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   uint32_t claimed;
   sig_set(device, sync, 0);
   const bool locked = lazy_reset_claim(device, 1, &sync, &claimed);
   VkResult result = sync_pdevice(vk)->syncobj_base.signal(vk, sync, value);
   lazy_reset_release(device, 1, &claimed, locked,
                      result != VK_SUCCESS);
   return result;
}

static VkResult
g4vk_syncobj_signal_many(struct vk_device *vk, uint32_t count,
                         const struct vk_sync_signal *signals)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   if (count == 0)
      return VK_SUCCESS;
   STACK_ARRAY(struct vk_sync *, syncs, count);
   STACK_ARRAY(uint32_t, claimed, count);
   for (uint32_t i = 0; i < count; i++) {
      syncs[i] = signals[i].sync;
      sig_set(device, syncs[i], 0);
   }
   const bool locked = lazy_reset_claim(device, count, syncs, claimed);
   VkResult result =
      sync_pdevice(vk)->syncobj_base.signal_many(vk, count, signals);
   lazy_reset_release(device, count, claimed, locked,
                      result != VK_SUCCESS);
   STACK_ARRAY_FINISH(claimed);
   STACK_ARRAY_FINISH(syncs);
   return result;
}

static VkResult
g4vk_syncobj_move(struct vk_device *vk, struct vk_sync *dst,
                  struct vk_sync *src)
{
   /* The move resets @dst (and moves @src's fence into it). */
   VkResult result = lazy_reset_materialize(vk, src);
   if (result != VK_SUCCESS)
      return result;
   lazy_clear(to_g4vk_device(vk), lazy_handle(dst));
   sig_set(to_g4vk_device(vk), dst, sig_get(to_g4vk_device(vk), src));
   sig_set(to_g4vk_device(vk), src, 0);
   return sync_pdevice(vk)->syncobj_base.move(vk, dst, src);
}

static VkResult
g4vk_syncobj_wait_many(struct vk_device *vk, uint32_t wait_count,
                       const struct vk_sync_wait *waits,
                       enum vk_sync_wait_flags wait_flags,
                       uint64_t abs_timeout_ns)
{
   /* VK_SYNC_WAIT_PENDING (until the sync has a fence, not until it
    * signals) on binary syncobjs: the runtime spins on a sync-file export
    * (SYNCOBJ_HANDLE_TO_FD and a close per call; the kernel never
    * implemented WAIT_AVAILABLE for binary syncobjs).  A device in
    * IMMEDIATE submit mode (g4vk_CreateDevice: no timeline semaphores)
    * attaches the fence of every signal operation inside the vkQueueSubmit
    * that requests it, and the other signal operations (CPU signal,
    * sync-file import, transfer) are immediate as well, so whatever may
    * legally be waited on has its fence already.  The WSI's present asks
    * for it once per frame (vk_device_copy_semaphore_payloads).
    * G4VK_DEBUG=nowsicopy goes to the runtime's function, as does DEFERRED
    * mode.
    */
   if ((wait_flags & VK_SYNC_WAIT_PENDING) &&
       vk->submit_mode == VK_QUEUE_SUBMIT_MODE_IMMEDIATE &&
       !(g4vk_debug & G4VK_DEBUG_NOWSICOPY))
      return VK_SUCCESS;
   for (uint32_t i = 0; i < wait_count; i++) {
      VkResult result = lazy_reset_materialize(vk, waits[i].sync);
      if (result != VK_SUCCESS)
         return result;
   }
   VkResult result = adaptive_wait(vk, wait_count, waits, wait_flags,
                                   abs_timeout_ns);
   if (result != VK_NOT_READY)
      return result;
   return sync_pdevice(vk)->syncobj_base.wait_many(vk, wait_count, waits,
                                                   wait_flags,
                                                   abs_timeout_ns);
}

static VkResult
g4vk_syncobj_import_opaque_fd(struct vk_device *vk, struct vk_sync *sync,
                              int fd)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   lazy_clear(device, lazy_handle(sync));
   sig_set(device, sync, 0);
   VkResult result =
      sync_pdevice(vk)->syncobj_base.import_opaque_fd(vk, sync, fd);
   if (result == VK_SUCCESS) {
      const uint32_t h =
         container_of(sync, struct vk_drm_syncobj, base)->syncobj;
      if (h < G4VK_LAZY_RESET_HANDLES) {
         lazy_clear(device, h);
         p_atomic_set(&device->sig_submit_ns[h], 0);
      }
   }
   return result;
}

static VkResult
g4vk_syncobj_export_opaque_fd(struct vk_device *vk, struct vk_sync *sync,
                              int *fd)
{
   VkResult result = lazy_reset_materialize(vk, sync);
   if (result != VK_SUCCESS)
      return result;
   return sync_pdevice(vk)->syncobj_base.export_opaque_fd(vk, sync, fd);
}

static VkResult
g4vk_syncobj_import_sync_file(struct vk_device *vk, struct vk_sync *sync,
                              int sync_file)
{
   struct g4vk_device *device = to_g4vk_device(vk);
   uint32_t claimed;
   sig_set(device, sync, 0);
   const bool locked = lazy_reset_claim(device, 1, &sync, &claimed);
   VkResult result =
      sync_pdevice(vk)->syncobj_base.import_sync_file(vk, sync, sync_file);
   lazy_reset_release(device, 1, &claimed, locked,
                      result != VK_SUCCESS);
   return result;
}

static VkResult
g4vk_syncobj_export_sync_file(struct vk_device *vk, struct vk_sync *sync,
                              int *sync_file)
{
   VkResult result = lazy_reset_materialize(vk, sync);
   if (result != VK_SUCCESS)
      return result;
   return sync_pdevice(vk)->syncobj_base.export_sync_file(vk, sync,
                                                          sync_file);
}

void
g4vk_syncobj_type_init(struct g4vk_physical_device *pdevice)
{
   struct vk_sync_type *t = &pdevice->sync_syncobj_type;
   pdevice->syncobj_base = *t;
   t->init = g4vk_syncobj_init;
   t->reset = g4vk_syncobj_reset;
   t->reset_many = g4vk_syncobj_reset_many;
   t->signal = g4vk_syncobj_signal;
   t->signal_many = g4vk_syncobj_signal_many;
   t->move = g4vk_syncobj_move;
   t->wait_many = g4vk_syncobj_wait_many;
   t->import_opaque_fd = g4vk_syncobj_import_opaque_fd;
   t->export_opaque_fd = g4vk_syncobj_export_opaque_fd;
   t->import_sync_file = g4vk_syncobj_import_sync_file;
   t->export_sync_file = g4vk_syncobj_export_sync_file;
}

/* vk_device::copy_sync_payloads (perf-frame3, g4vk_CreateDevice).  The
 * runtime calls it for the WSI's present submission, which has no command
 * buffers, after waiting for the wait syncs to have a fence
 * (vk_device_copy_semaphore_payloads: VK_SYNC_WAIT_PENDING); it resets the
 * waited binary syncs itself.  Binary syncobjs only (the sync type has no
 * TIMELINE feature; emulated timeline points are binary syncobjs too).
 *
 * One wait, the usual present (the application's render-done
 * semaphore): DRM_IOCTL_SYNCOBJ_TRANSFER of its fence into each signal
 * syncobj, one ioctl each, point 0 to point 0 (binary to binary).  The
 * ioctl exists with timeline syncobj support (DRM_CAP_SYNCOBJ_TIMELINE,
 * which the sync provider has when it offers timeline_wait; i915 on the
 * kernels g4vk runs on has it), independently of whether g4vk uses
 * timeline points.  Otherwise, and for several waits, the runtime's
 * vk_drm_syncobj_copy_payloads (sync-file export, merge and import).
 * Both replace the signal syncobjs' fences: their deferred resets are
 * dropped (lazy_reset_claim).
 *
 * A wait on a dummy sync (an acquire semaphore whose temporary payload the
 * WSI made already signalled, g4vk_wsi.c) is left out: it has no fence
 * and nothing to copy.
 */
VkResult
g4vk_copy_sync_payloads(struct vk_device *vk_device, uint32_t wait_count,
                        const struct vk_sync_wait *waits,
                        uint32_t signal_count,
                        const struct vk_sync_signal *signals)
{
   if (signal_count == 0)
      return VK_SUCCESS;

   struct g4vk_device *device = to_g4vk_device(vk_device);
   STACK_ARRAY(struct vk_sync_wait, real, wait_count);
   STACK_ARRAY(struct vk_sync *, dsts, signal_count);
   STACK_ARRAY(uint32_t, claimed, signal_count);
   VkResult result = VK_SUCCESS;
   uint32_t n = 0;
   for (uint32_t i = 0; i < wait_count && result == VK_SUCCESS; i++) {
      if (vk_sync_type_is_dummy(waits[i].sync->type))
         continue;
      result = lazy_reset_materialize(vk_device, waits[i].sync);
      real[n++] = waits[i];
   }
   for (uint32_t i = 0; i < signal_count; i++)
      dsts[i] = signals[i].sync;

   bool locked = false;
   for (uint32_t i = 0; i < signal_count; i++)
      claimed[i] = 0;
   if (result == VK_SUCCESS)
      locked = lazy_reset_claim(device, signal_count, dsts, claimed);

   if (result != VK_SUCCESS) {
      /* nothing */
   } else if (n == 1 && vk_device->sync->timeline_wait != NULL) {
      struct vk_drm_syncobj *src = vk_sync_as_drm_syncobj(real[0].sync);
      assert(src != NULL && real[0].wait_value == 0);
      const int64_t src_t = sig_get(device, real[0].sync);
      for (uint32_t i = 0; i < signal_count; i++) {
         struct vk_drm_syncobj *dst = vk_sync_as_drm_syncobj(signals[i].sync);
         assert(dst != NULL && signals[i].signal_value == 0);
         if (dst == src)
            continue;
         /* Before the transfer: once it is made, dst may signal. */
         sig_set(device, signals[i].sync, src_t);
         if (vk_device->sync->transfer(vk_device->sync, dst->syncobj, 0,
                                       src->syncobj, 0, 0)) {
            result = vk_errorf(vk_device, VK_ERROR_UNKNOWN,
                               "DRM_IOCTL_SYNCOBJ_TRANSFER failed: %m");
            break;
         }
      }
   } else {
      for (uint32_t i = 0; i < signal_count; i++)
         sig_set(device, signals[i].sync, 0);
      result = vk_drm_syncobj_copy_payloads(vk_device, n, real,
                                            signal_count, signals);
   }
   lazy_reset_release(device, signal_count, claimed, locked,
                      result != VK_SUCCESS);
   STACK_ARRAY_FINISH(claimed);
   STACK_ARRAY_FINISH(dsts);
   STACK_ARRAY_FINISH(real);
   return result;
}

static bool
cmd_seen_before(const struct vk_queue_submit *submit, uint32_t c)
{
   for (uint32_t i = 0; i < c; i++) {
      if (submit->command_buffers[i] == submit->command_buffers[c])
         return true;
   }
   return false;
}

/* One execbuf: a segment of a command buffer, or the trivial batch. */
struct exec_unit {
   struct g4vk_cmd_buffer *cmd;   /* NULL: trivial batch */
   uint32_t segment;
};

VkResult
g4vk_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit)
{
   struct g4vk_queue *queue = container_of(vk_queue, struct g4vk_queue, vk);
   struct g4vk_device *device =
      container_of(vk_queue->base.device, struct g4vk_device, vk);
   VkResult result = VK_SUCCESS;

   /* Sparse binding is not advertised (no queue family has
    * SPARSE_BINDING), so the runtime never hands us binds.
    */
   assert(!vk_queue_submit_has_bind(submit));

   if (submit->command_buffer_count == 0 && submit->wait_count == 0 &&
       submit->signal_count == 0)
      return VK_SUCCESS;

   struct util_dynarray *units = &queue->units;
   util_dynarray_clear(units);
   bool ok = true;
   for (uint32_t c = 0; ok && c < submit->command_buffer_count; c++) {
      struct g4vk_cmd_buffer *cmd =
         container_of(submit->command_buffers[c], struct g4vk_cmd_buffer, vk);
      /* The runtime only submits EXECUTABLE command buffers, i.e. ones
       * whose recording succeeded.
       */
      assert(vk_command_buffer_get_record_result(&cmd->vk) == VK_SUCCESS);
      if (unlikely(g4vk_perf))
         g4vk_stats_submit_cmd(device, cmd);
      const uint32_t n = MAX2(util_dynarray_num_elements(&cmd->segments,
                                                         struct g4vk_segment),
                              1);
      for (uint32_t s = 0; ok && s < n; s++) {
         const struct exec_unit u = { cmd, s };
         ok = g4vk_dynarray_push(units, struct exec_unit, u);
      }
   }
   if (ok && submit->command_buffer_count == 0) {
      const struct exec_unit u = { NULL, 0 };
      ok = g4vk_dynarray_push(units, struct exec_unit, u);
   }
   if (!ok)
      return vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
   const uint32_t exec_count =
      util_dynarray_num_elements(units, struct exec_unit);

   struct g4vk_execbuf *eb = &queue->exec;

   /* Every command buffer's submit_lock is taken before the first execbuf
    * and released at the end.  Once the last execbuf is in the kernel the
    * submission may complete at any time, and another thread that has seen
    * its fence or semaphore signal may legally reset, free or recycle the
    * command buffers (with DEFERRED submission vkQueueSubmit has returned
    * long before; the submission runs on the submit thread or in another
    * thread's vk_queue_flush).  The work after that execbuf still uses
    * them: execbuf_submit updates the relocations' presumed values
    * (cmd_buffer_update_presumed, the batch BOs' reloc lists), and
    * perf-frame3's ONE_TIME_SUBMIT command buffers get the GPU-independent
    * part of their next reset (g4vk_cmd_buffer_submitted), while the GPU
    * executes them.  Reset and destruction take the lock
    * (g4vk_cmd_buffer.c), so they wait for this submission to be done with
    * the command buffer.  A command buffer named twice is locked once.
    * Only one queue exists, and the runtime serialises driver_submit on it,
    * so two submissions never take these locks in different orders.
    */
   for (uint32_t c = 0; c < submit->command_buffer_count; c++) {
      struct g4vk_cmd_buffer *cmd =
         container_of(submit->command_buffers[c], struct g4vk_cmd_buffer, vk);
      if (!cmd_seen_before(submit, c))
         simple_mtx_lock(&cmd->submit_lock);
   }

   /* Deferred syncobj resets ("Binary syncobjs" above): a wait carries its
    * reset out first (waiting on a reset binary sync is invalid usage, so
    * this is not expected to happen); the signals replace the fence, so
    * their deferred resets are dropped, under the lock until the execbuf
    * that carries the signals is in.  The claim is made only for that last
    * execbuf, after the CPU jobs and waits of the earlier segments: a CPU
    * job may run for long or wait for a vkSetEvent from another thread,
    * and that thread must not block meanwhile on the lock in a status
    * query or wait of an unrelated fence whose reset is deferred.
    */
   for (uint32_t i = 0; i < submit->wait_count && result == VK_SUCCESS; i++)
      result = lazy_reset_materialize(&device->vk, submit->waits[i].sync);
   STACK_ARRAY(struct vk_sync *, signal_syncs, submit->signal_count);
   STACK_ARRAY(uint32_t, signal_claimed, submit->signal_count);
   /* The adaptive wait's table indices of the signal syncs, taken while
    * the submission still owns them: see the stamp after the last execbuf.
    */
   STACK_ARRAY(uint32_t, signal_handles, submit->signal_count);
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      signal_syncs[i] = submit->signals[i].sync;
      signal_claimed[i] = 0;
      signal_handles[i] = sig_handle(submit->signals[i].sync);
   }
   bool lazy_locked = false;

   /* Set once an execbuf of this submission has reached the kernel: from
    * then on the wait semaphores are consumed and part of the work has run,
    * so a failure cannot be reported as an out-of-memory error that leaves
    * everything unaffected.
    */
   bool submitted_any = false;

   for (uint32_t e = 0; e < exec_count && result == VK_SUCCESS; e++) {
      const struct exec_unit *u =
         util_dynarray_element(units, struct exec_unit, e);
      struct g4vk_cmd_buffer *cmd = u->cmd;
      struct g4vk_batch_bo *first = NULL;
      struct reloc_range range = { 0 };

      if (cmd != NULL) {
         const uint32_t seg_count =
            util_dynarray_num_elements(&cmd->segments, struct g4vk_segment);
         range = segment_range(cmd, u->segment);
         if (seg_count > 0) {
            const struct g4vk_segment *seg =
               util_dynarray_element(&cmd->segments, struct g4vk_segment,
                                     u->segment);
            const uint32_t op_end =
               u->segment + 1 < seg_count ? seg[1].first_op :
               util_dynarray_num_elements(&cmd->host_ops,
                                          struct g4vk_host_op);
            if (seg->first_op < op_end) {
               /* Never the first segment: the previous execbuf is this
                * command buffer's previous segment, submitted by the
                * previous iteration.  Its first batch BO is in that
                * execbuf (at index 0) and in none submitted since, so
                * waiting for it waits for that execbuf and, in ring
                * order, for everything before it.  (batch_bos[0] is not
                * in every segment's execbuf.)
                */
               assert(u->segment > 0 && e > 0);
               struct g4vk_batch_bo *prev_first =
                  *util_dynarray_element(&cmd->batch_bos,
                                         struct g4vk_batch_bo *,
                                         seg[-1].first_batch);
               result = wait_bo_idle(queue, prev_first->bo);
               if (result != VK_SUCCESS)
                  break;
               const int64_t start =
                  unlikely(g4vk_perf) ? os_time_get_nano() : 0;
               result = run_host_ops(queue, cmd, seg->first_op, op_end);
               g4vk_stat_dev(device, cpu_job_ns, os_time_get_nano() - start);
               if (result != VK_SUCCESS)
                  break;
            }
         }
         if (util_dynarray_num_elements(&cmd->ubo_pushes,
                                        struct g4vk_ubo_push) > 0) {
            /* SIMULTANEOUS_USE: the copies rewrite CURBE allocations an
             * earlier submission of this command buffer may still read;
             * its last segment's first batch BO is in its last execbuf.
             */
            if (u->segment == 0 && cmd->simultaneous_use) {
               const uint32_t last_batch = seg_count > 0 ?
                  util_dynarray_element(&cmd->segments, struct g4vk_segment,
                                        seg_count - 1)->first_batch : 0;
               result = wait_bo_idle(queue,
                                     (*util_dynarray_element(&cmd->batch_bos,
                                                             struct g4vk_batch_bo *,
                                                             last_batch))->bo);
               if (result != VK_SUCCESS)
                  break;
            }
            result = run_ubo_pushes(queue, cmd, u->segment);
            if (result != VK_SUCCESS)
               break;
         }
         first = *util_dynarray_element(&cmd->batch_bos,
                                        struct g4vk_batch_bo *,
                                        range.batch_begin);
      }

      execbuf_reset(eb, device);
      bool relocs_current = false;
      if (cmd != NULL)
         ok = execbuf_add_cmd_buffer(eb, cmd, &range, first, &relocs_current);
      else
         ok = execbuf_add_bo(eb, device->trivial_batch_bo, false);

      /* Binary syncobjs only (the sync type has no TIMELINE feature): the
       * wait/signal values are always 0.
       */
      if (e == 0) {
         for (uint32_t i = 0; ok && i < submit->wait_count; i++) {
            assert(submit->waits[i].wait_value == 0);
            ok = execbuf_add_fence(eb, submit->waits[i].sync,
                                   I915_EXEC_FENCE_WAIT);
         }
      }
      if (e == exec_count - 1) {
         lazy_locked = lazy_reset_claim(device, submit->signal_count,
                                        signal_syncs, signal_claimed);
         for (uint32_t i = 0; ok && i < submit->signal_count; i++) {
            assert(submit->signals[i].signal_value == 0);
            ok = execbuf_add_fence(eb, submit->signals[i].sync,
                                   I915_EXEC_FENCE_SIGNAL);
         }
      }

      if (!ok) {
         result = vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
         break;
      }

      /* After the last execbuf the submission may complete and the
       * application free what it used (above), BOs included: memory,
       * images' and pipelines' BOs are relocation targets whose
       * presumed_offset execbuf_submit writes after the ioctl.  exec_lock
       * spans the ioctl and that update, and the last reference to a BO
       * waits for it (g4vk_bo_unref).  The earlier execbufs need no lock:
       * nothing of the submission can be seen to complete before the last
       * one, which carries every signal.
       */
      const bool last = e == exec_count - 1;
      if (last)
         simple_mtx_lock(&device->exec_lock);
      result = execbuf_submit(queue, eb, cmd, &range, first, relocs_current);
      if (last)
         simple_mtx_unlock(&device->exec_lock);
      if (result != VK_SUCCESS)
         break;
      submitted_any = true;
      if (e == exec_count - 1 && submit->signal_count > 0) {
         /* For the adaptive wait: when the fences were attached.  By
          * handle, not through submit->signals[]: once this execbuf is in
          * the kernel the fences may already have signalled, and another
          * thread may have seen that and destroyed the fence or semaphore
          * (DEFERRED submission runs on the submit thread or in another
          * thread's vk_queue_flush, after vkQueueSubmit has returned), so
          * the vk_syncs are not to be touched again.  A handle number
          * freed meanwhile may already belong to a new syncobj
          * (g4vk_syncobj_init clears its entry, which this store can then
          * overwrite).  That costs only a wrong prediction, never a wrong
          * result: every wait still gets its answer from SYNCOBJ_WAIT (a
          * poll first, then the blocking wait), and a predicted-short wait
          * sleeps and polls for at most wait_max_ns plus the margin
          * before it blocks.
          */
         const int64_t t = os_time_get_nano();
         for (uint32_t i = 0; i < submit->signal_count; i++) {
            if (signal_handles[i] != 0)
               p_atomic_set(&device->sig_submit_ns[signal_handles[i]], t);
         }
      }
   }

   /* A partial submission cannot be undone, and its signal semaphores and
    * fence were never attached to an execbuf, so they would never signal.
    * (A failure before the first execbuf leaves everything unaffected and
    * keeps its error code.)
    */
   if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST &&
       submitted_any) {
      mesa_loge("g4vk: submission failed after partial execution (%d); "
                "device lost", result);
      result = vk_queue_set_lost(&queue->vk, "submission failed after "
                                 "partial execution: %d", result);
   }

   lazy_reset_release(device, submit->signal_count, signal_claimed,
                      lazy_locked, result != VK_SUCCESS);
   STACK_ARRAY_FINISH(signal_handles);
   STACK_ARRAY_FINISH(signal_claimed);
   STACK_ARRAY_FINISH(signal_syncs);

   for (uint32_t c = 0; c < submit->command_buffer_count; c++) {
      struct g4vk_cmd_buffer *cmd =
         container_of(submit->command_buffers[c], struct g4vk_cmd_buffer, vk);
      if (cmd_seen_before(submit, c))
         continue;
      if (result == VK_SUCCESS && cmd->one_time && !cmd->presubmit_reset)
         g4vk_cmd_buffer_submitted(cmd);
      /* The command buffer may be gone once this returns. */
      simple_mtx_unlock(&cmd->submit_lock);
   }

   if (unlikely(g4vk_perf))
      g4vk_stats_tick(device);
   return result;
}
