/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Per-generation command emission.  Compiled once per entry of the
 * generation list in meson.build with -DGFX_VERx10=<n>; only 45 is built.
 *
 * gen40.xml (imported by gen45.xml) has no MI_NOOP, MI_BATCH_BUFFER_START
 * or MI_BATCH_BUFFER_END, so those three are encoded by hand from the G45
 * PRM, Volume 1b, sections 1.4/1.5 (MI_BATCH_BUFFER_END: opcode 0Ah, one
 * dword; MI_BATCH_BUFFER_START: opcode 31h, two dwords, bit 7 selects the
 * GTT, bit 8 is the buffer security indicator, DW1 bits 31:6 are the
 * 64-byte aligned address).  crocus writes MI_BATCH_BUFFER_END the same way
 * (crocus_batch.c, "map[0] = (0xA << 23)").
 */

#include "genX_emit.h"

#define G4VK_MI_NOOP                   0
#define G4VK_MI_BATCH_BUFFER_END       (0x0Au << 23)
/* Memory Space Select = GTT (bit 7); Buffer Security Indicator = non-secure
 * (bit 8), matching what i915 writes for the first-level batch
 * (MI_BATCH_GTT | MI_BATCH_NON_SECURE_I965, gt/gen2_engine_cs.c).
 */
#define G4VK_MI_BATCH_BUFFER_START     ((0x31u << 23) | (1u << 8) | (1u << 7))

/* Pads @bo with MI_NOOP to a QWord boundary (G45 PRM V1a s.6.10: "The batch
 * buffer must be QWord aligned and a multiple of QWords in length").
 */
static void
batch_bo_pad_qword(struct g4vk_batch_bo *batch)
{
   uint32_t *map = batch->bo->map;
   while (batch->used % 8) {
      map[batch->used / 4] = G4VK_MI_NOOP;
      batch->used += 4;
   }
}

void
genX(cmd_buffer_begin_batch)(struct g4vk_cmd_buffer *cmd)
{
   /* Nothing: a batch without draws needs none of the start-of-batch rules
    * of docs/research/07 (A5 MI_FLUSH before PIPELINE_SELECT, A2 pointers
    * after STATE_BASE_ADDRESS, E3 CONSTANT_BUFFER reload, A1 URB_FENCE
    * cacheline rule).  The first draw of the command buffer emits them
    * (genX_draw.c); BLT copies need no 3D state.
    */
}

void
genX(cmd_buffer_end_batch)(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_batch_bo *batch = cmd->current;

   /* G4VK_BATCH_RESERVED guarantees room even when the batch is full. */
   uint32_t *map = batch->bo->map;
   map[batch->used / 4] = G4VK_MI_BATCH_BUFFER_END;
   batch->used += 4;
   batch_bo_pad_qword(batch);
}

void
genX(batch_bo_chain)(struct g4vk_cmd_buffer *cmd,
                     struct g4vk_batch_bo *from,
                     struct g4vk_batch_bo *to)
{
   uint32_t *dw = (uint32_t *)from->bo->map + from->used / 4;

   from->chain_offset = from->used;
   dw[0] = G4VK_MI_BATCH_BUFFER_START;     /* DWord Length = 0 (2 - bias 2) */
   from->used += 4;

   /* The target is offset 0 of a fresh BO, so 64-byte aligned. */
   struct g4vk_reloc reloc = {
      .offset = from->used,
      .delta = 0,
      .target = to->bo,
      .presumed = to->bo->presumed_offset,
      .write = false,
   };
   /* Without the relocation the jump would go to a stale address: make the
    * command buffer unsubmittable instead.
    */
   if (!g4vk_dynarray_push(&from->relocs, struct g4vk_reloc, reloc))
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
   g4vk_stat_cmd(cmd, relocs, 1);
   dw[1] = (uint32_t)to->bo->presumed_offset;
   from->used += 4;

   batch_bo_pad_qword(from);
}

uint32_t
genX(emit_trivial_batch)(uint32_t *map)
{
   map[0] = G4VK_MI_BATCH_BUFFER_END;
   map[1] = G4VK_MI_NOOP;
   return 8;
}

void
genX(cmd_buffer_emit_barrier)(struct g4vk_cmd_buffer *cmd)
{
   /* Conservative: flush the render cache and invalidate the state and
    * instruction caches, then the texture cache, which MI_FLUSH leaves
    * alone on the G45 (g4vk_emit_texture_cache_invalidate; before M6 this
    * relied on docs/research/07 E4, which holds for the 965 only).  Before
    * the command buffer's first PIPELINE_SELECT the invalidation is left
    * to emit_render_context (genX_draw.c), which every segment's first
    * draw runs.
    */
   const struct g4vk_batch_bo *batch = cmd->current;
   const uint32_t start = batch != NULL ? batch->used : 0;
   /* Writes ordered before a later read: shadows copied so far may be
    * stale (genX_draw.c "Shadow copies").
    */
   cmd->state.shadow_epoch++;
   /* perf-frame2: a barrier right after another one, nothing emitted in
    * between in the same batch BO, is the same flush and invalidate again
    * (the end of a render pass, then the runtime's barrier for its final
    * layouts and external dependency): left out, unless the texture cache
    * invalidate the earlier one lacked is due now.  G4VK_DEBUG=noflushtrim
    * emits it.
    */
   if (g4vk_flush_trim(0) && batch != NULL &&
       cmd->state.barrier_at.batch == batch &&
       cmd->state.barrier_at.end == batch->used &&
       (cmd->state.barrier_at.tex || !cmd->state.render_ready)) {
      g4vk_stat_cmd(cmd, barriers_trimmed, 1);
      return;
   }
   g4vk_emit_mi_flush(cmd, true);
   if (cmd->state.render_ready)
      g4vk_emit_texture_cache_invalidate(cmd);
   g4vk_stat_cmd(cmd, barriers, 1);
   /* Where it ends: the trim above and G4VK_DEBUG=xtailflush
    * (g4vk_EndCommandBuffer).
    */
   const bool same = batch != NULL && cmd->current == batch;
   cmd->state.barrier_at.batch = same ? batch : NULL;
   cmd->state.barrier_at.start = start;
   cmd->state.barrier_at.end = same ? batch->used : 0;
   cmd->state.barrier_at.tex = cmd->state.render_ready;
}

void
genX(cmd_buffer_query_write)(struct g4vk_cmd_buffer *cmd, struct g4vk_bo *bo,
                             uint32_t offset, bool depth_count, uint64_t imm)
{
   /* PIPE_CONTROL is a 3D command: only after PIPELINE_SELECT (see
    * g4vk_emit_texture_cache_invalidate).  A query may be the first
    * command of the command buffer or of a segment, and without hardware
    * contexts the pipeline is whatever the previous client left.
    */
   genX(cmd_buffer_ensure_render_context)(cmd);

   /* crocus_emit_raw_pipe_control, GFX_VER < 6: GGTT destination. */
   g4vk_emit(cmd, GENX(PIPE_CONTROL), pc) {
      pc.PostSyncOperation = depth_count ? WritePSDepthCount :
                                           WriteImmediateData;
      pc.DepthStallEnable = depth_count;
      pc.DestinationAddressType = DAT_GGTT;
      pc.Address = g4vk_rw(bo, offset);
      pc.ImmediateData = imm;
   }
}

void
genX(cmd_buffer_query_timestamp)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_bo *bo, uint32_t offset,
                                 bool flush)
{
   genX(cmd_buffer_ensure_render_context)(cmd);
   /* The post-sync value is captured "at the moment all primitives parsed
    * prior to the synchronization commands have been completely rendered"
    * (PRM G45 Vol. 2, 2.8.3.1); MI_FLUSH also waits for the BLT commands
    * of the ring (docs/research/07 D10), which are not primitives.
    */
   if (flush)
      g4vk_emit_mi_flush(cmd, false);
   /* Write Cache Flush and Depth Stall off for TIMESTAMP (PIPE_CONTROL
    * programming notes); GGTT destination as crocus on Gen4/5.
    */
   g4vk_emit(cmd, GENX(PIPE_CONTROL), pc) {
      pc.PostSyncOperation = WriteTimestamp;
      pc.DestinationAddressType = DAT_GGTT;
      pc.Address = g4vk_rw(bo, offset);
   }
}
