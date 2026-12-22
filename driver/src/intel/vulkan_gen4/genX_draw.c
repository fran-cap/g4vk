/* Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * The application draws: what one goes through from vkCmdDraw* to its
 * emission.  genX_draw.h lists the parts of the draw path.
 */

#include "genX_draw_internal.h"

/* The groups an application draw runs, its draw state up to date; ~0u if
 * the draw is refused.
 */
static ALWAYS_INLINE uint32_t
prepare_app_draw(struct g4vk_cmd_buffer *cmd, struct app_draw *a,
                 uint64_t verts)
{
   /* Push or pull the UBO ranges ("Adaptive UBO push"). */
   ubo_adapt_draw(cmd, verts);
   /* UBO range push: a device-writable alias bound over memory of a
    * pushable UBO since the programs in force were chosen ("UBO range
    * push" (a)): choose the variants and the CURBE again.
    */
   if (unlikely(cmd->state.ubo_push_in_force) &&
       p_atomic_read(&g4vk_cmd_buffer_device(cmd)->ubo_alias_gen) !=
       cmd->state.ubo_alias_gen)
      cmd->state.dirty |= G4VK_DIRTY_DESC;
   const BITSET_WORD dyn_dirty = g4vk_cmd_dyn_fold(cmd);
   if (likely((cmd->state.dirty & ~G4VK_DIRTY_BATCH) == 0 && dyn_dirty == 0 &&
              cmd->state.fb_emitted && !(g4vk_debug & DIRTY_OFF_BITS)))
      return 0;
   return genX(prepare_app_draw_groups)(cmd, a);
}

/* After an application draw that ran @g. */
static inline void
finish_app_draw(struct g4vk_cmd_buffer *cmd, struct app_draw *a, uint32_t g,
                const struct g4vk_draw *draw)
{
   /* By what ran: the batch bit adds groups to a clean draw. */
   if ((a->c.ran & G_ALL) == 0)
      g4vk_stat_cmd(cmd, dirty_fast, 1);
   else if ((a->c.ran & G_ALL) != G_ALL)
      g4vk_stat_cmd(cmd, dirty_partial, 1);
   if (vk_command_buffer_has_error(&cmd->vk)) {
      cmd->state.dirty |= G4VK_DIRTY_ALL;
      return;
   }
   if (unlikely(checkdirty()) && cmd->state.rendering.view_mask == 0) {
      if ((a->c.ran & G_ALL) != G_ALL)
         genX(check_draw)(cmd, a, draw);
      else
         genX(save_binding_inputs)(cmd, a);
   }
}

void
genX(cmd_buffer_draw)(struct g4vk_cmd_buffer *cmd,
                      const struct g4vk_draw *draw)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   if (!cmd->state.rendering.active) {
      /* Invalid usage; never emit a draw without a render target. */
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (draw->vertex_count == 0 || draw->instance_count == 0)
      return;

   /* Nothing reaches the rasteriser and no stage has side effects (no
    * storage buffers, no transform feedback): the draw is a no-op.
    */
   if (cmd->vk.dynamic_graphics_state.rs.rasterizer_discard_enable)
      return;

   /* Computed depth into a depth layer or level other than 0: the layer
    * through a layer-0 temporary, copied in here (before the draw state).
    */
   if (!ds_redirect_draw(cmd))
      return;
   /* Views of several faces or levels of a native cube image: their
    * shadow copied in here (before the draw state).
    */
   if (!genX(shadow_sync_draw)(cmd))
      return;

   struct app_draw *a = app_draw(cmd);
   uint32_t g = prepare_app_draw(cmd, a, (uint64_t)draw->vertex_count *
                                               draw->instance_count);
   if (g == ~0u)
      return;

   /* Bindings of stride 2048: repacked by a CPU job (a batch split), every
    * group again.
    */
   struct draw_state repacked;
   const struct draw_state *ds = vb_repack(cmd, &a->ds, draw, &repacked);
   if (ds == NULL)
      return;
   if (ds != &a->ds)
      g = G_ALL;

   /* Multiview: one draw per view, gl_ViewIndex in CURBE, the
    * attachments at layer + view.
    */
   if (likely(cmd->state.rendering.view_mask == 0)) {
      emit_draw(cmd, ds, &a->c, g, draw, NULL);
      g4vk_stat_cmd(cmd, draws, 1);
   } else {
      u_foreach_bit(view, draw_views(cmd)) {
         set_layer_offset(cmd, view);
         emit_draw(cmd, ds, &a->c, g, draw, NULL);
         g4vk_stat_cmd(cmd, draws, 1);
      }
      set_layer_offset(cmd, 0);
   }
   finish_app_draw(cmd, a, g, draw);
}

void
genX(cmd_buffer_draw_indirect)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_bo *bo, uint64_t offset,
                               uint32_t count, uint32_t stride, bool indexed,
                               struct g4vk_bo *count_bo,
                               uint64_t count_offset)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   if (!cmd->state.rendering.active || bo == NULL ||
       (count_offset != UINT64_MAX && count_bo == NULL)) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (count == 0 ||
       cmd->vk.dynamic_graphics_state.rs.rasterizer_discard_enable)
      return;

   /* The host operation reads the commands through the CPU map. */
   VkResult result = g4vk_bo_map(g4vk_cmd_buffer_device(cmd), bo);
   if (result == VK_SUCCESS && count_bo != NULL)
      result = g4vk_bo_map(g4vk_cmd_buffer_device(cmd), count_bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   if (!ds_redirect_draw(cmd) || !genX(shadow_sync_draw)(cmd))
      return;

   struct app_draw *a = app_draw(cmd);
   /* Counts unknown at record time: big ("Adaptive UBO push"). */
   uint32_t g = prepare_app_draw(cmd, a, UINT64_MAX);
   if (g == ~0u)
      return;

   /* Bindings of stride 2048: every row of the bound range repacked (the
    * draw parameters are not known before submit), in the CPU jobs right
    * before this draw's segment.
    */
   struct draw_state repacked;
   const struct draw_state *ds = vb_repack(cmd, &a->ds, NULL, &repacked);
   if (ds == NULL)
      return;
   if (ds != &a->ds)
      g = G_ALL;

   /* A new segment: G4VK_DIRTY_BATCH, every emitted group again. */
   if (!g4vk_cmd_buffer_split(cmd))
      return;

   /* The counts are placeholders; draw id and is-indexed are final. */
   const struct g4vk_draw draw = {
      .vertex_count = 1,
      .instance_count = 1,
      .indexed = indexed,
   };
   const struct draw_indirect ind = {
      .bo = bo,
      .offset = offset,
      .count = count,
      .stride = stride,
      .count_bo = count_bo,
      .count_offset = count_offset,
   };
   u_foreach_bit(view, draw_views(cmd)) {
      set_layer_offset(cmd, cmd->state.rendering.view_mask ? view : 0);
      emit_draw(cmd, ds, &a->c, g, &draw, &ind);
      g4vk_stat_cmd(cmd, draws, count);
   }
   set_layer_offset(cmd, 0);
   g4vk_cmd_buffer_end_host_op(cmd);
   finish_app_draw(cmd, a, g, &draw);
}
