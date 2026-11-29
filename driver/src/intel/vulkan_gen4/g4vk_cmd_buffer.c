/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_batch_chain.c.
 *
 * Command buffers on top of the common vk_command_pool/vk_command_buffer.
 * Commands are written directly into write-combined batch BOs.  A command
 * buffer starts with one 32 KiB batch BO (each later segment of a split
 * one with an 8 KiB one) and chains to batch BOs twice as large (up to
 * 1 MiB each) with MI_BATCH_BUFFER_START when it runs out of space, as
 * hasvk does on its relocation path (anv_batch_chain.c), instead of
 * crocus's grow-and-copy.  Relocations are recorded per batch BO with a
 * pointer to the target BO; the validation-list indices are only known at
 * submit time (g4vk_queue.c).
 *
 * Indirect state (unit state, viewports, binding tables, surface state,
 * CURBE, vertex data of internal draws, vkCmdUpdateBuffer data) goes into a
 * second stream of 256 KiB state BOs with their own relocation lists.  The
 * current state BO is the Surface State Base Address; moving to a new one
 * invalidates STATE_BASE_ADDRESS and every emitted state pointer
 * (re-emitted by the next draw).
 *
 * Batch, state and temporary BOs come from the device's BO cache
 * (g4vk_bo_cache_get) and go back to it at reset and free, so the sizes
 * cost memory only once per concurrently recorded command buffer, not per
 * recording. */

#include "g4vk_private.h"

#include "util/os_time.h"
#include "util/u_atomic.h"
#include "vk_cmd_queue.h"
#include "vk_command_pool.h"
#include "vk_meta_object_list.h"
#include "vk_util.h"

#define G4VK_BATCH_BO_FIRST_SIZE   (32 * 1024)
/* A segment after a split usually holds the commands of one host
 * operation (an indirect draw); a command buffer with hundreds of indirect
 * draws would otherwise hold hundreds of 32 KiB BOs.
 */
#define G4VK_BATCH_BO_SEGMENT_SIZE (8 * 1024)
#define G4VK_BATCH_BO_MAX_SIZE     (1024 * 1024)
/* Larger than the ~11 KiB DRAW_STATE_BOUND of one draw by far, so that
 * the switch to a new state BO (STATE_BASE_ADDRESS and a full re-emit of
 * the pointers) is rare and the space left unused at a switch is small.
 */
#define G4VK_STATE_BO_SIZE         (256 * 1024)

static struct g4vk_device *
cmd_device(struct g4vk_cmd_buffer *cmd)
{
   return g4vk_cmd_buffer_device(cmd);
}

static VkResult
batch_bo_create(struct g4vk_cmd_buffer *cmd, uint32_t size,
                struct g4vk_batch_bo **out)
{
   struct g4vk_device *device = cmd_device(cmd);

   /* Set on every path: at -O3 GCC does not see that the error returns
    * below are never VK_SUCCESS (-Wmaybe-uninitialized in the callers).
    */
   *out = NULL;

   /* A BO this command buffer kept at its last reset (cmd_buffer_keep). */
   struct g4vk_batch_bo **kept = cmd->kept_batch != NULL &&
                                 cmd->kept_batch->bo->size == size ?
                                    &cmd->kept_batch :
                                 cmd->kept_state != NULL &&
                                 cmd->kept_state->bo->size == size ?
                                    &cmd->kept_state : NULL;
   if (kept != NULL) {
      struct g4vk_batch_bo *batch = *kept;
      *kept = NULL;
      p_atomic_add(&device->cmd_kept_bytes, -(int64_t)batch->bo->size);
      g4vk_stat_dev(device, cmd_bo_kept_hits, 1);
      *out = batch;
      return VK_SUCCESS;
   }

   struct g4vk_batch_bo *batch =
      vk_zalloc(&cmd->vk.pool->alloc, sizeof(*batch), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (batch == NULL)
      return vk_error(cmd, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* From the device's BO cache: stale contents do not matter, a batch is
    * executed up to @used and state is only reached through pointers
    * written in this recording.
    */
   VkResult result = g4vk_bo_cache_get(device, size, true, &batch->bo);
   if (result != VK_SUCCESS) {
      vk_free(&cmd->vk.pool->alloc, batch);
      return result;
   }

   util_dynarray_init(&batch->relocs, NULL);
   *out = batch;
   return VK_SUCCESS;
}

/* The BO goes back to the device's BO cache: the command buffer is not
 * pending when it is reset or freed (see g4vk_bo_cache_put).
 */
static void
batch_bo_destroy(struct g4vk_cmd_buffer *cmd, struct g4vk_batch_bo *batch)
{
   util_dynarray_fini(&batch->relocs);
   g4vk_bo_cache_put(cmd_device(cmd), batch->bo);
   vk_free(&cmd->vk.pool->alloc, batch);
}

/* Idle BOs that command buffers keep across a reset, device-wide: beyond
 * this they go back to the BO cache (which has its own cap and idle trim),
 * so that a pool of many reset command buffers does not pin GTT and RAM.
 */
#define G4VK_CMD_KEEP_MAX_BYTES (16ull * 1024 * 1024)

/* Keeps @batch (the first batch BO or the first state BO of the recording
 * being reset) in *@slot for the next recording, if the slot is free and
 * the device-wide budget allows; returns false if the caller has to destroy
 * it.  Why a kept BO is idle when it is used again: a command buffer is
 * reset only when it is not pending (Vulkan; vk_command_buffer_begin's
 * implicit reset included), the CPU jobs of its submissions ran inside
 * vkQueueSubmit, and the caller does not keep anything once the device is
 * lost (a failed submission may leave earlier execbufs running).  So the
 * GEM_BUSY of g4vk_bo_cache_get is not needed for it; the BO keeps its map
 * and presumed offset, and its relocation array keeps its storage.  GPU
 * caches: as for a cached BO (g4vk_bo.c).
 */
static bool
cmd_buffer_keep(struct g4vk_cmd_buffer *cmd, struct g4vk_batch_bo **slot,
                struct g4vk_batch_bo *batch)
{
   struct g4vk_device *device = cmd_device(cmd);
   if (*slot != NULL ||
       p_atomic_add_return(&device->cmd_kept_bytes, (int64_t)batch->bo->size) >
          (int64_t)G4VK_CMD_KEEP_MAX_BYTES) {
      if (*slot == NULL)
         p_atomic_add(&device->cmd_kept_bytes, -(int64_t)batch->bo->size);
      return false;
   }
   util_dynarray_clear(&batch->relocs);
   batch->used = 0;
   batch->chain_offset = 0;
   *slot = batch;
   return true;
}

/* Releases what cmd_buffer_keep kept. */
static void
cmd_buffer_drop_kept(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_device *device = cmd_device(cmd);
   struct g4vk_batch_bo **slots[2] = { &cmd->kept_batch, &cmd->kept_state };
   for (uint32_t i = 0; i < 2; i++) {
      if (*slots[i] == NULL)
         continue;
      p_atomic_add(&device->cmd_kept_bytes, -(int64_t)(*slots[i])->bo->size);
      batch_bo_destroy(cmd, *slots[i]);
      *slots[i] = NULL;
   }
}

/* @keep: the first batch BO and the first state BO of the default sizes
 * are kept for the next recording (cmd_buffer_keep) instead of going back
 * to the BO cache.
 */
static void
cmd_buffer_free_batches(struct g4vk_cmd_buffer *cmd, bool keep)
{
   util_dynarray_foreach(&cmd->batch_bos, struct g4vk_batch_bo *, b) {
      if (keep && b == cmd->batch_bos.data &&
          (*b)->bo->size == G4VK_BATCH_BO_FIRST_SIZE &&
          cmd_buffer_keep(cmd, &cmd->kept_batch, *b))
         continue;
      batch_bo_destroy(cmd, *b);
   }
   util_dynarray_clear(&cmd->batch_bos);
   cmd->current = NULL;

   util_dynarray_foreach(&cmd->state_bos, struct g4vk_batch_bo *, b) {
      if (keep && b == cmd->state_bos.data &&
          (*b)->bo->size == G4VK_STATE_BO_SIZE &&
          cmd_buffer_keep(cmd, &cmd->kept_state, *b))
         continue;
      batch_bo_destroy(cmd, *b);
   }
   util_dynarray_clear(&cmd->state_bos);
   cmd->state_bo = NULL;
   if (!keep)
      cmd_buffer_drop_kept(cmd);

   /* Compute staging BOs among them: their CPU jobs ran inside the
    * vkQueueSubmit that executed them.
    */
   util_dynarray_foreach(&cmd->temp_bos, struct g4vk_bo *, b)
      g4vk_bo_cache_put(cmd_device(cmd), *b);
   util_dynarray_clear(&cmd->temp_bos);
   util_dynarray_foreach(&cmd->temp_images, struct g4vk_image *, img)
      vk_free(&cmd->vk.pool->alloc, *img);
   util_dynarray_clear(&cmd->temp_images);

   util_dynarray_clear(&cmd->segments);
   util_dynarray_foreach(&cmd->host_ops, struct g4vk_host_op, op) {
      if (op->kind == G4VK_HOST_OP_CPU_JOB)
         op->job.destroy(cmd_device(cmd), op->job.data);
   }
   util_dynarray_clear(&cmd->host_ops);
   util_dynarray_clear(&cmd->ubo_pushes);
   util_dynarray_clear(&cmd->shadow_synced);
   cmd->split_batch = NULL;
   cmd->split_used = 0;
}

struct g4vk_bo *
g4vk_cmd_buffer_temp_bo(struct g4vk_cmd_buffer *cmd, uint64_t size)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return NULL;

   /* Unmapped unless a cached one still has its map (g4vk_bo_map then
    * returns it).  Contents are stale, not zero: every user writes the
    * temporary (BLT or copy-in) before reading it.
    */
   struct g4vk_bo *bo;
   VkResult result = g4vk_bo_cache_get(cmd_device(cmd), size, false, &bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return NULL;
   }
   if (!g4vk_dynarray_push(&cmd->temp_bos, struct g4vk_bo *, bo)) {
      g4vk_bo_cache_put(cmd_device(cmd), bo);
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   return bo;
}

/* Recording state that does not survive a reset.  The storage that the
 * runtime's dynamic vertex-input and sample-location pointers refer to is
 * left alone (the runtime clears it).
 */
static void
cmd_buffer_reset_state(struct g4vk_cmd_buffer *cmd)
{
   cmd->state.render_ready = false;
   cmd->state.sba_valid = false;
   cmd->state.vs = NULL;
   cmd->state.fs = NULL;
   memset(cmd->state.vb, 0, sizeof(cmd->state.vb));
   memset(&cmd->state.ib, 0, sizeof(cmd->state.ib));
   memset(&cmd->state.rendering, 0, sizeof(cmd->state.rendering));
   cmd->state.fb_emitted = false;
   memset(&cmd->state.desc, 0, sizeof(cmd->state.desc));
   cmd->state.cs = NULL;
   memset(&cmd->state.cs_desc, 0, sizeof(cmd->state.cs_desc));
   cmd->state.occlusion_active = 0;
   memset(cmd->state.push, 0, sizeof(cmd->state.push));
   memset(cmd->state.desc_set_serial, 0, sizeof(cmd->state.desc_set_serial));
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOBEGINFAST)) {
      memset(&cmd->stats, 0, sizeof(cmd->stats));
      /* The runtime resets the dynamic state with the recording. */
      memset(&cmd->state.dyn, 0, sizeof(cmd->state.dyn));
   } else {
      /* The counters are only written with G4VK_PERF (g4vk_stat_cmd),
       * which is fixed for the process.
       */
      if (unlikely(g4vk_perf))
         memset(&cmd->stats, 0, sizeof(cmd->stats));
      /* The runtime resets the dynamic state with the recording.  Of the
       * tracking, only what says which entries are in use: a delta's state
       * (four whole vk_dynamic_graphics_state copies, most of what the
       * memset cleared) is read only while its from/to pair matches a bind
       * (g4vk_cmd_set_dynamic_graphics_state), and every use of a free
       * entry overwrites it first.
       */
      struct g4vk_dyn_track *t = &cmd->state.dyn;
      BITSET_ZERO(t->pending);
      memset(t->applied, 0, sizeof(t->applied));
      for (uint32_t i = 0; i < G4VK_DYN_DELTAS; i++) {
         t->delta[i].from = NULL;
         t->delta[i].to = NULL;
         t->delta[i].lru = 0;
      }
      t->clock = 0;
   }
   memset(&cmd->state.flush_at, 0, sizeof(cmd->state.flush_at));
   memset(&cmd->state.barrier_at, 0, sizeof(cmd->state.barrier_at));
   /* Nothing derived: the first draw runs every group (genX_draw.c). */
   cmd->state.dirty = G4VK_DIRTY_ALL;
   cmd->state.dirty_check = false;
   cmd->state.ubo_push_in_force = false;
   /* Adaptive UBO push: the mode and its estimates carry over to the next
    * recording (an application records similar frames into one command
    * buffer); the rest describes this recording.
    */
   cmd->state.ubo_adapt.active = false;
   cmd->state.ubo_adapt.cur_pull = cmd->state.ubo_adapt.pull;
   cmd->state.ubo_adapt.last_big = false;
   cmd->state.ubo_adapt.have_sig = false;
   cmd->state.ubo_adapt.sig = 0;
   memset(cmd->state.ubo_adapt.recent, 0, sizeof(cmd->state.ubo_adapt.recent));
   cmd->state.ubo_adapt.switches = 0;
   cmd->state.ubo_adapt.pend_verts = 0;
   cmd->state.ubo_adapt.pend_rewrites = 0;
   g4vk_cmd_buffer_invalidate_gfx(cmd);
   g4vk_cmd_buffer_invalidate_programs(cmd);
   g4vk_cmd_buffer_pack_reset(cmd);
}

static VkResult
cmd_buffer_add_batch_bo(struct g4vk_cmd_buffer *cmd, uint32_t size)
{
   struct g4vk_batch_bo *batch = NULL;
   VkResult result = batch_bo_create(cmd, size, &batch);
   if (result != VK_SUCCESS)
      return result;

   if (!g4vk_dynarray_push(&cmd->batch_bos, struct g4vk_batch_bo *, batch)) {
      batch_bo_destroy(cmd, batch);
      return vk_error(cmd, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (cmd->current != NULL)
      gfx45_batch_bo_chain(cmd, cmd->current, batch);
   cmd->current = batch;
   g4vk_stat_cmd(cmd, batch_bos, 1);
   return VK_SUCCESS;
}

bool
g4vk_cmd_buffer_reserve(struct g4vk_cmd_buffer *cmd, uint32_t dwords)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return false;

   const uint32_t bytes = dwords * 4;
   struct g4vk_batch_bo *batch = cmd->current;
   assert(batch != NULL);

   if (batch->used + bytes + G4VK_BATCH_RESERVED <= batch->bo->size)
      return true;

   uint32_t size = MIN2(batch->bo->size * 2, G4VK_BATCH_BO_MAX_SIZE);
   while (size < bytes + G4VK_BATCH_RESERVED)
      size *= 2;

   VkResult result = cmd_buffer_add_batch_bo(cmd, size);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }
   return true;
}

uint32_t *
g4vk_cmd_buffer_emit_dwords(struct g4vk_cmd_buffer *cmd, uint32_t dwords)
{
   if (!g4vk_cmd_buffer_reserve(cmd, dwords))
      return NULL;

   struct g4vk_batch_bo *batch = cmd->current;
   uint32_t *p = (uint32_t *)batch->bo->map + batch->used / 4;
   batch->used += dwords * 4;
   g4vk_stat_cmd(cmd, batch_bytes, dwords * 4);
   return p;
}

static bool
bo_contains(const struct g4vk_batch_bo *b, const void *location)
{
   return b != NULL && (const char *)location >= (const char *)b->bo->map &&
          (const char *)location + 4 <= (const char *)b->bo->map + b->used;
}

uint32_t
g4vk_cmd_buffer_reloc(struct g4vk_cmd_buffer *cmd, void *location,
                      struct g4vk_bo *target, uint32_t delta, bool write)
{
   struct g4vk_batch_bo *b;
   if (bo_contains(cmd->current, location))
      b = cmd->current;
   else if (bo_contains(cmd->state_bo, location))
      b = cmd->state_bo;
   else if ((const char *)location >= (const char *)cmd->pack.scratch &&
            (const char *)location + 4 <=
               (const char *)cmd->pack.scratch + sizeof(cmd->pack.scratch)) {
      /* Pending until the packed state is committed (or dropped). */
      if (cmd->pack.reloc_count >= G4VK_PACK_MAX_RELOCS) {
         g4vk_cmd_invalid(cmd);
         return (uint32_t)target->presumed_offset + delta;
      }
      struct g4vk_reloc *r = &cmd->pack.relocs[cmd->pack.reloc_count++];
      *r = (struct g4vk_reloc) {
         .offset = (char *)location - (char *)cmd->pack.scratch,
         .delta = delta,
         .target = target,
         .presumed = target->presumed_offset,
         .write = write,
      };
      return (uint32_t)r->presumed + delta;
   } else {
      /* A driver bug (e.g. state packed after a later state_reserve
       * switched BOs): without the relocation the address would be stale,
       * so the command buffer is made unsubmittable instead (logged by
       * g4vk_cmd_invalid; no assert, so a debugoptimized build does not
       * abort the process).
       */
      g4vk_cmd_invalid(cmd);
      return (uint32_t)target->presumed_offset + delta;
   }

   struct g4vk_reloc reloc = {
      .offset = (char *)location - (char *)b->bo->map,
      .delta = delta,
      .target = target,
      .presumed = target->presumed_offset,
      .write = write,
   };
   if (!g4vk_dynarray_push(&b->relocs, struct g4vk_reloc, reloc))
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
   g4vk_stat_cmd(cmd, relocs, 1);

   return (uint32_t)reloc.presumed + delta;
}

bool
g4vk_cmd_buffer_state_reserve(struct g4vk_cmd_buffer *cmd, uint32_t size)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return false;

   /* Room for the alignment padding of the allocations that follow. */
   size += 256;

   struct g4vk_batch_bo *s = cmd->state_bo;
   if (s != NULL && s->used + size <= s->bo->size)
      return true;

   struct g4vk_batch_bo *state = NULL;
   VkResult result =
      batch_bo_create(cmd, MAX2(G4VK_STATE_BO_SIZE, align(size + 64, 4096)),
                      &state);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }
   if (!g4vk_dynarray_push(&cmd->state_bos, struct g4vk_batch_bo *, state)) {
      batch_bo_destroy(cmd, state);
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return false;
   }

   /* Offset 0 is never handed out, so that a zero binding-table or
    * surface-state pointer stands out in a decoded batch.
    */
   state->used = 64;
   cmd->state_bo = state;
   cmd->state.sba_valid = false;
   /* The emitted offsets belong to the old BO, and the pointers have to
    * follow the new STATE_BASE_ADDRESS (docs/research/07 A2).
    */
   g4vk_cmd_buffer_invalidate_gfx(cmd);
   g4vk_stat_cmd(cmd, state_bos, 1);
   return true;
}

static void *
state_alloc(struct g4vk_cmd_buffer *cmd, uint32_t size, uint32_t alignment,
            uint32_t *offset);

void *
g4vk_cmd_buffer_state_alloc(struct g4vk_cmd_buffer *cmd, uint32_t size,
                            uint32_t alignment, uint32_t *offset)
{
   void *p = state_alloc(cmd, size, alignment, offset);
   if (p != NULL)
      memset(p, 0, size);
   return p;
}

/* perf-frame2: for callers that write every byte (CURBE, draw parameters,
 * clear vertices): the state BO is written through its write-combined map,
 * where the zeroing was a second write of the same bytes.
 * G4VK_DEBUG=nostateraw zeroes them as before.
 */
void *
g4vk_cmd_buffer_state_alloc_raw(struct g4vk_cmd_buffer *cmd, uint32_t size,
                                uint32_t alignment, uint32_t *offset)
{
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOSTATERAW))
      return g4vk_cmd_buffer_state_alloc(cmd, size, alignment, offset);
   return state_alloc(cmd, size, alignment, offset);
}

static void *
state_alloc(struct g4vk_cmd_buffer *cmd, uint32_t size, uint32_t alignment,
            uint32_t *offset)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return NULL;

   struct g4vk_batch_bo *s = cmd->state_bo;
   const uint32_t start = s != NULL ? align(s->used, alignment) : 0;
   if (s == NULL || start + size > s->bo->size) {
      /* The caller did not reserve enough: a driver bug, but never write
       * out of bounds.  Recorded as a command buffer error (logged by
       * g4vk_cmd_invalid), not an assert, so that a debugoptimized build
       * fails the command buffer instead of aborting the process.
       */
      g4vk_cmd_invalid(cmd);
      return NULL;
   }

   s->used = start + size;
   *offset = start;
   g4vk_stat_cmd(cmd, state_bytes, size);
   return (char *)s->bo->map + start;
}

bool
g4vk_cmd_buffer_state_commit(struct g4vk_cmd_buffer *cmd, const void *scratch,
                             uint32_t size, uint32_t alignment,
                             uint32_t *offset)
{
   const uint32_t reloc_count = cmd->pack.reloc_count;
   g4vk_cmd_buffer_pack_reset(cmd);
   if (vk_command_buffer_has_error(&cmd->vk))
      return false;

   const char *base = (const char *)cmd->pack.scratch;
   const uint32_t from = (const char *)scratch - base;
   struct g4vk_batch_bo *s = cmd->state_bo;
   const uint32_t start = s != NULL ? align(s->used, alignment) : 0;
   if ((const char *)scratch < base ||
       from + (uint64_t)size > sizeof(cmd->pack.scratch) ||
       s == NULL || start + size > s->bo->size) {
      /* Not packed in the scratch, or not reserved: a driver bug (see
       * g4vk_cmd_buffer_state_alloc).
       */
      g4vk_cmd_invalid(cmd);
      return false;
   }

   memcpy((char *)s->bo->map + start, scratch, size);
   s->used = start + size;
   *offset = start;
   g4vk_stat_cmd(cmd, state_bytes, size);

   for (uint32_t i = 0; i < reloc_count; i++) {
      struct g4vk_reloc reloc = cmd->pack.relocs[i];
      if (reloc.offset < from || reloc.offset + 4 > from + size) {
         /* Packed outside what is committed: the address would be lost. */
         g4vk_cmd_invalid(cmd);
         return false;
      }
      reloc.offset = start + (reloc.offset - from);
      if (!g4vk_dynarray_push(&s->relocs, struct g4vk_reloc, reloc)) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
      g4vk_stat_cmd(cmd, relocs, 1);
   }
   return true;
}

/* ------------------------------------------------------------------------
 * Segments and host operations
 * ------------------------------------------------------------------------ */

bool
g4vk_cmd_buffer_split(struct g4vk_cmd_buffer *cmd)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return false;

   /* Only the commands of earlier host operations since the last split:
    * those never write memory a later host operation reads (no storage
    * writes on the GPU; colour and depth attachments aliasing an indirect
    * buffer are not considered).
    */
   if (cmd->split_batch == cmd->current && cmd->split_used == cmd->current->used)
      return true;

   const uint32_t op_count =
      util_dynarray_num_elements(&cmd->host_ops, struct g4vk_host_op);
   if (util_dynarray_num_elements(&cmd->segments, struct g4vk_segment) == 0) {
      const struct g4vk_segment first = { 0, 0, 0, 0 };
      if (!g4vk_dynarray_push(&cmd->segments, struct g4vk_segment, first)) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
   }

   /* Terminate the batch instead of chaining: the next segment is its own
    * execbuf.  Nothing of the 3D state survives an execbuf on Gen4 (no
    * hardware contexts; other clients' batches run in between).  The
    * MI_FLUSH makes the segment's render-cache writes visible to a host
    * operation, which reads them through a WC map once the batch is idle.
    */
   /* G4VK_DEBUG=xsplitflush (experiment, off by default): no barrier; the
    * kernel's flush after every batch (gen3_emit_breadcrumb) and the next
    * segment's render context stand in for it.
    */
   if (likely(!(g4vk_debug & G4VK_DEBUG_XSPLITFLUSH)))
      gfx45_cmd_buffer_emit_barrier(cmd);
   gfx45_cmd_buffer_end_batch(cmd);
   cmd->current = NULL;
   VkResult result = cmd_buffer_add_batch_bo(cmd, G4VK_BATCH_BO_SEGMENT_SIZE);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }
   const uint32_t state_count =
      util_dynarray_num_elements(&cmd->state_bos, struct g4vk_batch_bo *);
   const struct g4vk_segment seg = {
      .first_batch =
         util_dynarray_num_elements(&cmd->batch_bos, struct g4vk_batch_bo *) - 1,
      .first_op = op_count,
      /* cmd->state_bo, the last of state_bos, continues in this segment. */
      .first_state = state_count > 0 ? state_count - 1 : 0,
      /* UBO range copies of draws recorded from here on. */
      .first_push = util_dynarray_num_elements(&cmd->ubo_pushes,
                                               struct g4vk_ubo_push),
   };
   if (!g4vk_dynarray_push(&cmd->segments, struct g4vk_segment, seg)) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return false;
   }
   g4vk_stat_cmd(cmd, segments, 1);

   cmd->state.render_ready = false;
   cmd->state.sba_valid = false;
   cmd->state.fb_emitted = false;
   g4vk_cmd_buffer_invalidate_gfx(cmd);
   gfx45_cmd_buffer_begin_batch(cmd);
   return true;
}

bool
g4vk_cmd_buffer_add_host_op(struct g4vk_cmd_buffer *cmd,
                            const struct g4vk_host_op *op)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return false;
   /* g4vk_cmd_buffer_split() comes first, so the op lands in a segment
    * that is not the first.
    */
   assert(util_dynarray_num_elements(&cmd->segments, struct g4vk_segment) > 1);
   if (!g4vk_dynarray_push(&cmd->host_ops, struct g4vk_host_op, *op)) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return false;
   }
   g4vk_stat_cmd(cmd, host_ops, 1);
   return true;
}

void
g4vk_cmd_buffer_end_host_op(struct g4vk_cmd_buffer *cmd)
{
   cmd->split_batch = cmd->current;
   cmd->split_used = cmd->current != NULL ? cmd->current->used : 0;
}

bool
g4vk_cmd_buffer_add_cpu_job(struct g4vk_cmd_buffer *cmd,
                            const struct g4vk_cpu_job *job)
{
   /* Unlike an indirect draw, a job may read what the commands of an
    * earlier host operation (an indirect draw's 3DPRIMITIVE) write, so it
    * shares a segment only with the jobs directly before it.
    */
   const uint32_t op_count =
      util_dynarray_num_elements(&cmd->host_ops, struct g4vk_host_op);
   if (op_count == 0 ||
       util_dynarray_element(&cmd->host_ops, struct g4vk_host_op,
                             op_count - 1)->kind != G4VK_HOST_OP_CPU_JOB)
      cmd->split_batch = NULL;

   const struct g4vk_host_op op = {
      .kind = G4VK_HOST_OP_CPU_JOB,
      .job = *job,
   };
   if (!g4vk_cmd_buffer_split(cmd) || !g4vk_cmd_buffer_add_host_op(cmd, &op)) {
      job->destroy(cmd_device(cmd), job->data);
      return false;
   }
   g4vk_cmd_buffer_end_host_op(cmd);
   return true;
}

/* ------------------------------------------------------------------------
 * vk_command_buffer_ops
 * ------------------------------------------------------------------------ */

static VkResult
g4vk_cmd_buffer_create(struct vk_command_pool *pool,
                       VkCommandBufferLevel level,
                       struct vk_command_buffer **cmd_out)
{
   struct g4vk_cmd_buffer *cmd =
      vk_zalloc(&pool->alloc, sizeof(*cmd), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (cmd == NULL)
      return vk_error(pool->base.device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* Secondaries record into a vk_cmd_queue (replayed at
    * vkCmdExecuteCommands).
    */
   VkResult result = vk_command_buffer_init_with_params(
      &cmd->vk, &(struct vk_command_buffer_init_params) {
         .pool = pool,
         .ops = &g4vk_cmd_buffer_ops,
         .level = level,
         .needs_cmd_queue = level == VK_COMMAND_BUFFER_LEVEL_SECONDARY,
      });
   if (result != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd);
      return result;
   }

   util_dynarray_init(&cmd->batch_bos, NULL);
   util_dynarray_init(&cmd->state_bos, NULL);
   util_dynarray_init(&cmd->temp_bos, NULL);
   util_dynarray_init(&cmd->temp_images, NULL);
   util_dynarray_init(&cmd->segments, NULL);
   util_dynarray_init(&cmd->host_ops, NULL);
   util_dynarray_init(&cmd->ubo_pushes, NULL);
   util_dynarray_init(&cmd->shadow_synced, NULL);
   simple_mtx_init(&cmd->submit_lock, mtx_plain);

   /* Storage for the dynamic state the runtime keeps by pointer;
    * vk_dynamic_graphics_state_clear() preserves these pointers.
    */
   cmd->vk.dynamic_graphics_state.vi = &cmd->state._dynamic_vi;
   cmd->vk.dynamic_graphics_state.ms.sample_locations = &cmd->state._dynamic_sl;

   *cmd_out = &cmd->vk;
   return VK_SUCCESS;
}

/* vk_command_buffer_reset (vk_command_buffer.c of the pinned Mesa) without
 * vk_dynamic_graphics_state_clear and vk_command_buffer_reset_render_pass,
 * which g4vk_cmd_buffer_submitted already ran.  Keep in step with it.
 */
static void
cmd_buffer_reset_runtime_rest(struct g4vk_cmd_buffer *cmd)
{
   struct vk_command_buffer *vk = &cmd->vk;
   vk->state = MESA_VK_COMMAND_BUFFER_STATE_INITIAL;
   vk->record_result = VK_SUCCESS;
   if (vk->cmd_queue.ctx)
      vk_cmd_queue_reset(&vk->cmd_queue);
   vk_meta_object_list_reset(vk->base.device, &vk->meta_objects);
   util_dynarray_foreach(&vk->labels, VkDebugUtilsLabelEXT, label)
      vk_free(&vk->base.device->alloc, (void *)label->pLabelName);
   util_dynarray_clear(&vk->labels);
   vk->region_begin = true;
}

static void
g4vk_cmd_buffer_reset(struct vk_command_buffer *vk_cmd,
                      VkCommandBufferResetFlags flags)
{
   struct g4vk_cmd_buffer *cmd =
      container_of(vk_cmd, struct g4vk_cmd_buffer, vk);

   simple_mtx_lock(&cmd->submit_lock);
   const bool presubmit = cmd->presubmit_reset;
   cmd->presubmit_reset = false;
   if (presubmit)
      cmd_buffer_reset_runtime_rest(cmd);
   else
      vk_command_buffer_reset(&cmd->vk);
   /* The BOs go back to the device's BO cache, which stands in for the
    * pool, except the first batch BO and the first state BO of a reset
    * without RELEASE_RESOURCES (perf-frame): those stay with the command
    * buffer for its next recording (cmd_buffer_keep), which saves the two
    * BO-cache round trips and their GEM_BUSY ioctls of every frame of an
    * application that re-records one command buffer.  RELEASE_RESOURCES is
    * what the runtime passes when it recycles a freed command buffer
    * (vk_command_buffer_recycle) and what vkResetCommandPool's flag
    * becomes; it releases the kept BOs to the cache, as does
    * G4VK_DEBUG=nocmdkeep (then no BO is kept across a reset, as before).
    */
   const bool keep = !(flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) &&
                     !(g4vk_debug & G4VK_DEBUG_NOCMDKEEP) &&
                     !vk_device_is_lost_no_report(cmd->vk.base.device);
   cmd_buffer_free_batches(cmd, keep);
   if (!presubmit)
      cmd_buffer_reset_state(cmd);
   cmd->state_fresh = true;
   simple_mtx_unlock(&cmd->submit_lock);
}

/* perf-frame3: what a reset of a one_time command buffer does that does
 * not depend on the GPU having finished with it, done right after its
 * submission (g4vk_queue_submit, after the last execbuf; submit_lock
 * held), while the GPU executes it, instead of in the next
 * vkBeginCommandBuffer, after the application's wait.  Such a command
 * buffer cannot be submitted again before a reset (Vulkan: ONE_TIME_SUBMIT
 * makes it invalid after the submission), and nothing of what is cleared
 * here is read by the submission or by the GPU: the runtime's dynamic
 * graphics state and render-pass state and the driver's recording state
 * (cmd_buffer_reset_state) describe the recording, the batch is complete.
 * The BOs stay until the reset (cmd_buffer_free_batches: the kept first
 * batch and state BOs are reused without a busy check, which needs the
 * command buffer to be idle).  The reset itself then does the rest
 * (cmd_buffer_reset_runtime_rest, the BOs).  G4VK_DEBUG=nopresubmitreset
 * resets everything in the reset, as before.
 */
void
g4vk_cmd_buffer_submitted(struct g4vk_cmd_buffer *cmd)
{
   assert(cmd->one_time && !cmd->presubmit_reset);
   vk_dynamic_graphics_state_clear(&cmd->vk.dynamic_graphics_state);
   vk_command_buffer_reset_render_pass(&cmd->vk);
   cmd_buffer_reset_state(cmd);
   cmd->presubmit_reset = true;
}

static void
g4vk_cmd_buffer_destroy(struct vk_command_buffer *vk_cmd)
{
   struct g4vk_cmd_buffer *cmd =
      container_of(vk_cmd, struct g4vk_cmd_buffer, vk);

   /* Waits for a submission that may still be finishing with it
    * (g4vk_queue_submit).
    */
   simple_mtx_lock(&cmd->submit_lock);
   simple_mtx_unlock(&cmd->submit_lock);
   simple_mtx_destroy(&cmd->submit_lock);
   cmd_buffer_free_batches(cmd, false);
   util_dynarray_fini(&cmd->batch_bos);
   util_dynarray_fini(&cmd->state_bos);
   util_dynarray_fini(&cmd->temp_bos);
   util_dynarray_fini(&cmd->temp_images);
   util_dynarray_fini(&cmd->segments);
   util_dynarray_fini(&cmd->host_ops);
   util_dynarray_fini(&cmd->ubo_pushes);
   util_dynarray_fini(&cmd->shadow_synced);
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&cmd->vk.pool->alloc, cmd);
}

const struct vk_command_buffer_ops g4vk_cmd_buffer_ops = {
   .create = g4vk_cmd_buffer_create,
   .reset = g4vk_cmd_buffer_reset,
   .destroy = g4vk_cmd_buffer_destroy,
};

/* ------------------------------------------------------------------------
 * Recording
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_BeginCommandBuffer(VkCommandBuffer commandBuffer,
                        const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   /* Resets the command buffer (and its batch BOs) if it was used before. */
   vk_command_buffer_begin(&cmd->vk, pBeginInfo);
   /* After a reset (the implicit one above, vkResetCommandBuffer or a pool
    * reset) the recording state is what cmd_buffer_reset_state leaves, and
    * nothing can record in between; a new command buffer has not been
    * through it.  G4VK_DEBUG=nobeginfast runs it again regardless.
    */
   if (!cmd->state_fresh || unlikely(g4vk_debug & G4VK_DEBUG_NOBEGINFAST))
      cmd_buffer_reset_state(cmd);
   cmd->state_fresh = false;
   cmd->simultaneous_use =
      (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0;
   cmd->one_time =
      cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
      (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) &&
      !cmd->simultaneous_use &&
      !(g4vk_debug & G4VK_DEBUG_NOPRESUBMITRESET);

   /* Secondaries record into the runtime's vk_cmd_queue instead (see
    * g4vk_CreateDevice): every vkCmd* entrypoint enqueues for them, so no
    * driver command function runs on one, and they get no batch BO
    * (current stays NULL, which g4vk_EndCommandBuffer handles).  They are
    * never submitted themselves, only replayed into a primary.
    */
   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY)
      return vk_command_buffer_get_record_result(&cmd->vk);

   VkResult result = cmd_buffer_add_batch_bo(cmd, G4VK_BATCH_BO_FIRST_SIZE);
   if (result != VK_SUCCESS)
      return vk_command_buffer_set_error(&cmd->vk, result);

   gfx45_cmd_buffer_begin_batch(cmd);
   return vk_command_buffer_get_record_result(&cmd->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   /* Ending inside a render pass is invalid usage; never hand out such a
    * batch.
    */
   if (cmd->state.rendering.active)
      g4vk_cmd_invalid(cmd);

   /* G4VK_DEBUG=xtailflush (experiment, off by default): a barrier that is
    * the last command of the batch is dropped; the kernel flushes after
    * every batch (gen3_emit_breadcrumb) and invalidates before the next
    * (MI_FLUSH | MI_INVALIDATE_ISP), whose render context invalidates the
    * texture cache.  The barrier has no relocations.
    */
   if (unlikely(g4vk_debug & G4VK_DEBUG_XTAILFLUSH) && cmd->current != NULL &&
       cmd->state.barrier_at.batch == cmd->current &&
       cmd->state.barrier_at.end == cmd->current->used)
      cmd->current->used = cmd->state.barrier_at.start;
   if (cmd->current != NULL && !vk_command_buffer_has_error(&cmd->vk))
      gfx45_cmd_buffer_end_batch(cmd);

   return vk_command_buffer_end(&cmd->vk);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                         const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   /* Image layouts carry no meaning on Gen4 (no aux surfaces), so every
    * barrier is the same full flush.
    */
   gfx45_cmd_buffer_emit_barrier(cmd);
}

/* ------------------------------------------------------------------------
 * Events
 *
 * An event's state lives in host memory (struct g4vk_event), where
 * vkSetEvent, vkResetEvent and vkGetEventStatus work on it.  Gen4 has no
 * command that waits on memory (no MI_SEMAPHORE_WAIT), so the device-side
 * commands are CPU jobs (g4vk_cmd_buffer_add_cpu_job): a job runs at submit
 * time once everything recorded before it has executed, and before
 * anything recorded after it.
 *
 *  - vkCmdSetEvent2 / vkCmdResetEvent2 store the state from the job, so
 *    every stage of the source scope has completed (and its writes left
 *    the GPU caches at the end of the batch) when the event is set.
 *  - vkCmdWaitEvents2 polls the state from the job, then emits the full
 *    barrier for the destination scope.  An event set by the host after
 *    the submission is seen when vkSetEvent runs on another thread; the
 *    submitting thread is blocked meanwhile (as for any CPU job), so a
 *    wait that is never satisfied fails the submission with
 *    VK_ERROR_DEVICE_LOST after G4VK_EVENT_WAIT_TIMEOUT_NS instead of
 *    blocking forever.  Inside a render pass only events set by earlier
 *    device commands may be waited on (no host-set ones), which the
 *    ordering of the jobs already satisfies: there the wait is only the
 *    barrier, and no job splits the render pass.
 * ------------------------------------------------------------------------ */

#define G4VK_EVENT_WAIT_TIMEOUT_NS (10ull * 1000 * 1000 * 1000)

struct event_job {
   struct g4vk_event *event;
   uint32_t state;   /* VK_EVENT_SET or VK_EVENT_RESET to store; 0 waits */
};

static VkResult
event_job_execute(struct g4vk_device *device, void *data)
{
   struct event_job *job = data;
   if (job->state != 0) {
      p_atomic_set(&job->event->state, job->state);
      return VK_SUCCESS;
   }
   const int64_t deadline = os_time_get_nano() + G4VK_EVENT_WAIT_TIMEOUT_NS;
   while (p_atomic_read(&job->event->state) != VK_EVENT_SET) {
      if (os_time_get_nano() > deadline) {
         mesa_loge("g4vk: vkCmdWaitEvents: the event was not set within "
                   "%u s", (unsigned)(G4VK_EVENT_WAIT_TIMEOUT_NS / 1000000000ull));
         return VK_ERROR_DEVICE_LOST;
      }
      os_time_sleep(20);
   }
   return VK_SUCCESS;
}

static void
event_job_destroy(struct g4vk_device *device, void *data)
{
   free(data);
}

static void
cmd_event_job(struct g4vk_cmd_buffer *cmd, VkEvent _event, uint32_t state)
{
   VK_FROM_HANDLE(g4vk_event, event, _event);

   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   struct event_job *job = malloc(sizeof(*job));
   if (job == NULL) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   *job = (struct event_job) { .event = event, .state = state };
   const struct g4vk_cpu_job cpu_job = {
      .execute = event_job_execute,
      .destroy = event_job_destroy,
      .data = job,
   };
   if (!g4vk_cmd_buffer_add_cpu_job(cmd, &cpu_job) &&
       !vk_command_buffer_has_error(&cmd->vk))
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event,
                  const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   cmd_event_job(cmd, event, VK_EVENT_SET);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event,
                    VkPipelineStageFlags2 stageMask)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   cmd_event_job(cmd, event, VK_EVENT_RESET);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount,
                    const VkEvent *pEvents,
                    const VkDependencyInfo *pDependencyInfos)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   if (!cmd->state.rendering.active) {
      for (uint32_t i = 0; i < eventCount; i++)
         cmd_event_job(cmd, pEvents[i], 0);
   }
   if (!vk_command_buffer_has_error(&cmd->vk))
      gfx45_cmd_buffer_emit_barrier(cmd);
}
