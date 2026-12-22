/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Recording entry points for rendering, draws and transfers.  The common
 * runtime turns render passes into vkCmdBeginRendering/EndRendering2 and
 * the Vulkan 1.0 bind/copy commands into their *2 forms; those land here.
 * Hardware emission is in genX_draw.c and genX_blt.c.
 *
 * Scope: up to 8 single-sampled colour attachments plus a packed
 * depth/stencil attachment, at any level and layer; multiview by replaying
 * every draw and clear per view; layered framebuffers (layerCount > 1)
 * with draws going to the base layer (no gl_Layer output) and clears to
 * any layer.  No resolves.  Anything else puts the command buffer in the
 * error state (VK_ERROR_FEATURE_NOT_PRESENT).
 */

#include "g4vk_private.h"

#include "isl/isl.h"
#include "vk_format.h"
#include "vk_render_pass.h"
#include "vk_util.h"

static void
cmd_refuse(struct g4vk_cmd_buffer *cmd, const char *what)
{
   mesa_loge("g4vk: %s is not implemented yet", what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* ------------------------------------------------------------------------
 * Vertex and index buffers
 * ------------------------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer,
                           uint32_t firstBinding, uint32_t bindingCount,
                           const VkBuffer *pBuffers,
                           const VkDeviceSize *pOffsets,
                           const VkDeviceSize *pSizes,
                           const VkDeviceSize *pStrides)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   assert(firstBinding + bindingCount <= MESA_VK_MAX_VERTEX_BINDINGS);
   for (uint32_t i = 0; i < bindingCount; i++) {
      VK_FROM_HANDLE(g4vk_buffer, buffer, pBuffers[i]);
      struct g4vk_vb_binding *vb = &cmd->state.vb[firstBinding + i];

      struct g4vk_vb_binding nb = { 0 };
      if (buffer != NULL && buffer->bo != NULL) {
         nb.bo = buffer->bo;
         nb.offset = buffer->offset + pOffsets[i];
         nb.size = vk_buffer_range(&buffer->vk, pOffsets[i],
                                   pSizes ? pSizes[i] : VK_WHOLE_SIZE);
      }
      /* Compare-and-set (genX_draw.c "Dirty tracking"). */
      if (vb->bo != nb.bo || vb->offset != nb.offset || vb->size != nb.size) {
         *vb = nb;
         cmd->state.dirty |= G4VK_DIRTY_VB;
      }
   }

   if (pStrides != NULL)
      vk_cmd_set_vertex_binding_strides(&cmd->vk, firstBinding, bindingCount,
                                        pStrides);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBindIndexBuffer2(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                         VkDeviceSize offset, VkDeviceSize size,
                         VkIndexType indexType)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);

   struct g4vk_ib_binding nb = { .type = indexType };
   if (buffer != NULL && buffer->bo != NULL) {
      nb.bo = buffer->bo;
      nb.offset = buffer->offset + offset;
      nb.size = vk_buffer_range(&buffer->vk, offset, size);
   }
   /* Compare-and-set (genX_draw.c "Dirty tracking"). */
   struct g4vk_ib_binding *ib = &cmd->state.ib;
   if (ib->bo != nb.bo || ib->offset != nb.offset || ib->size != nb.size ||
       ib->type != nb.type) {
      *ib = nb;
      cmd->state.dirty |= G4VK_DIRTY_IB;
   }
}

/* ------------------------------------------------------------------------
 * Draws
 * ------------------------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount,
             uint32_t instanceCount, uint32_t firstVertex,
             uint32_t firstInstance)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   const struct g4vk_draw draw = {
      .vertex_count = vertexCount,
      .instance_count = instanceCount,
      .first = firstVertex,
      .first_instance = firstInstance,
   };
   gfx45_cmd_buffer_draw(cmd, &draw);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                    uint32_t instanceCount, uint32_t firstIndex,
                    int32_t vertexOffset, uint32_t firstInstance)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   const struct g4vk_draw draw = {
      .vertex_count = indexCount,
      .instance_count = instanceCount,
      .first = firstIndex,
      .first_instance = firstInstance,
      .vertex_offset = vertexOffset,
      .indexed = true,
   };
   gfx45_cmd_buffer_draw(cmd, &draw);
}

/* Indirect draws.  Gen4's 3DPRIMITIVE cannot take its parameters from
 * memory, so the command buffer is split before the draw and the
 * parameters are read on the CPU at submit time (g4vk_queue.c).
 */
VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                     VkDeviceSize offset, uint32_t drawCount,
                     uint32_t stride)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);

   gfx45_cmd_buffer_draw_indirect(cmd, buffer->bo, buffer->offset + offset,
                                  drawCount, stride, false, NULL,
                                  UINT64_MAX);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                            VkDeviceSize offset, uint32_t drawCount,
                            uint32_t stride)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);

   gfx45_cmd_buffer_draw_indirect(cmd, buffer->bo, buffer->offset + offset,
                                  drawCount, stride, true, NULL,
                                  UINT64_MAX);
}

/* VK_KHR_draw_indirect_count: the count is read at submit time too. */
VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                          VkDeviceSize offset, VkBuffer _countBuffer,
                          VkDeviceSize countBufferOffset,
                          uint32_t maxDrawCount, uint32_t stride)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(g4vk_buffer, count, _countBuffer);

   gfx45_cmd_buffer_draw_indirect(cmd, buffer->bo, buffer->offset + offset,
                                  maxDrawCount, stride, false, count->bo,
                                  count->offset + countBufferOffset);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer,
                                 VkBuffer _buffer, VkDeviceSize offset,
                                 VkBuffer _countBuffer,
                                 VkDeviceSize countBufferOffset,
                                 uint32_t maxDrawCount, uint32_t stride)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(g4vk_buffer, count, _countBuffer);

   gfx45_cmd_buffer_draw_indirect(cmd, buffer->bo, buffer->offset + offset,
                                  maxDrawCount, stride, true, count->bo,
                                  count->offset + countBufferOffset);
}

/* ------------------------------------------------------------------------
 * Descriptors and push constants
 * ------------------------------------------------------------------------ */

static void bind_descriptor_sets(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_descriptor_state *desc,
                                 const VkBindDescriptorSetsInfoKHR *pInfo);

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBindDescriptorSets2KHR(VkCommandBuffer commandBuffer,
                               const VkBindDescriptorSetsInfoKHR *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   struct g4vk_descriptor_state *desc = &cmd->state.desc;

   /* Graphics and compute have separate bind points; one call may update
    * both.
    */
   if (pInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      if (!(pInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS))
         desc = &cmd->state.cs_desc;
      else
         bind_descriptor_sets(cmd, &cmd->state.cs_desc, pInfo);
   } else if (!(pInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)) {
      return;
   }
   bind_descriptor_sets(cmd, desc, pInfo);
}

static void
bind_descriptor_sets(struct g4vk_cmd_buffer *cmd,
                     struct g4vk_descriptor_state *desc,
                     const VkBindDescriptorSetsInfoKHR *pInfo)
{
   /* Descriptor contents cannot change while bound (no push descriptors;
    * updating a bound set invalidates the command buffer), so a new value
    * marks every change of what the draws read (the program signature
    * cache with G4VK_DEBUG=nobindcache).  The binding cache identifies
    * the contents by the bound sets and their serials instead
    * (g4vk_descriptor_set::serial), which survive a rebind of the same
    * sets.
    */
   cmd->state.desc_serial++;

   /* Dirty tracking (genX_draw.c) of the graphics bind point only: a set,
    * its serial (contents, g4vk_descriptor_set::serial) or a dynamic
    * offset that differs from what is bound.
    */
   const bool gfx = desc == &cmd->state.desc;
   bool changed = false;
   uint32_t dyn = 0;
   for (uint32_t i = 0; i < pInfo->descriptorSetCount; i++) {
      const uint32_t s = pInfo->firstSet + i;
      VK_FROM_HANDLE(g4vk_descriptor_set, set, pInfo->pDescriptorSets[i]);
      if (s >= G4VK_MAX_SETS) {
         g4vk_cmd_invalid(cmd);
         return;
      }
      if (gfx) {
         const uint64_t serial = set != NULL ? set->serial : 0;
         changed |= desc->sets[s] != set ||
                    cmd->state.desc_set_serial[s] != serial;
         cmd->state.desc_set_serial[s] = serial;
      }
      desc->sets[s] = set;
      if (set == NULL)
         continue;

      const uint32_t n = set->layout->vk.dynamic_descriptor_count;
      if (n > G4VK_MAX_DYNAMIC_BUFFERS || dyn + n > pInfo->dynamicOffsetCount) {
         g4vk_cmd_invalid(cmd);
         return;
      }
      for (uint32_t d = 0; d < n; d++) {
         changed |= desc->dynamic_offsets[s][d] != pInfo->pDynamicOffsets[dyn + d];
         desc->dynamic_offsets[s][d] = pInfo->pDynamicOffsets[dyn + d];
      }
      dyn += n;
   }
   if (gfx && changed)
      cmd->state.dirty |= G4VK_DIRTY_DESC;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdPushConstants2KHR(VkCommandBuffer commandBuffer,
                          const VkPushConstantsInfoKHR *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);

   if (pInfo->offset + pInfo->size > G4VK_MAX_PUSH_SIZE) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   /* Compare-and-set (genX_draw.c "Dirty tracking"); one array for both
    * bind points, so a compute push marks the draws too.
    */
   if (memcmp(cmd->state.push + pInfo->offset, pInfo->pValues,
              pInfo->size) != 0) {
      memcpy(cmd->state.push + pInfo->offset, pInfo->pValues, pInfo->size);
      cmd->state.dirty |= G4VK_DIRTY_PUSH;
   }
}

/* ------------------------------------------------------------------------
 * Dynamic rendering
 * ------------------------------------------------------------------------ */

static bool
attachment_used(const VkRenderingAttachmentInfo *att)
{
   return att != NULL && att->imageView != VK_NULL_HANDLE;
}

/* Starts a rendering the caller set up in cmd->state.rendering: the next
 * draw emits the depth buffer and drawing rectangle again.
 */
static void
rendering_begin(struct g4vk_cmd_buffer *cmd)
{
   cmd->state.rendering.active = true;
   cmd->state.fb_emitted = false;
   /* Render targets change (genX_draw.c "Shadow copies"). */
   cmd->state.shadow_epoch++;
   /* Every group of the next draw (genX_draw.c "Dirty tracking"): clears
    * at the start may emit the framebuffer first.
    */
   cmd->state.dirty |= G4VK_DIRTY_ALL;
}

static void
rendering_end(struct g4vk_cmd_buffer *cmd)
{
   cmd->state.rendering = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
   cmd->state.dirty |= G4VK_DIRTY_ALL;
   cmd->state.shadow_epoch++;
}

/* Checks of an attachment view; false (and the command buffer in the error
 * state) if it is refused.
 */
static bool
check_attachment_view(struct g4vk_cmd_buffer *cmd,
                      const VkRenderingAttachmentInfo *att,
                      const struct g4vk_image_view *view, bool color)
{
   struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   /* Colour resolves (average, or sample 0 for integer formats) are
    * draws at the end of the pass; depth/stencil resolves need
    * VK_KHR_depth_stencil_resolve, which is not exposed.
    */
   if (att->resolveMode != VK_RESOLVE_MODE_NONE &&
       (!color || (att->resolveMode != VK_RESOLVE_MODE_AVERAGE_BIT &&
                   att->resolveMode != VK_RESOLVE_MODE_SAMPLE_ZERO_BIT))) {
      cmd_refuse(cmd, "depth/stencil resolves or this resolve mode");
      return false;
   }
   if (image->vk.samples != VK_SAMPLE_COUNT_1_BIT &&
       image->vk.samples != VK_SAMPLE_COUNT_4_BIT) {
      /* Invalid usage: no other count is advertised. */
      g4vk_cmd_invalid(cmd);
      return false;
   }
   /* 2D/2D-array views of 3D images (maintenance1): the slice is the
    * render target's Minimum Array Element of the 3D surface, as the
    * blits to 3D images do (genX_draw.c).  Valid usage keeps depth/stencil
    * images out of 3D.
    */
   if (image->bo == NULL) {
      /* Invalid usage. */
      g4vk_cmd_invalid(cmd);
      return false;
   }
   /* Rendering into an uncompressed view of a block-compressed image
    * (BLOCK_TEXEL_VIEW_COMPATIBLE with EXTENDED_USAGE): not implemented.
    */
   if (vk_format_is_block_compressed(image->vk.format)) {
      cmd_refuse(cmd, "rendering into a view of a block-compressed image");
      return false;
   }
   return true;
}

static void
fit_extent(struct g4vk_rendering *r, bool *have,
           const struct g4vk_image *image, uint32_t level)
{
   const VkExtent3D extent = vk_image_mip_level_extent(&image->vk, level);
   if (!*have) {
      r->width = extent.width;
      r->height = extent.height;
      *have = true;
   } else {
      r->width = MIN2(r->width, extent.width);
      r->height = MIN2(r->height, extent.height);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBeginRendering(VkCommandBuffer commandBuffer,
                       const VkRenderingInfo *pRenderingInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   struct g4vk_rendering *r = &cmd->state.rendering;

   *r = (struct g4vk_rendering) { 0 };

   if (pRenderingInfo->colorAttachmentCount > G4VK_MAX_RTS) {
      /* Invalid usage (maxColorAttachments). */
      g4vk_cmd_invalid(cmd);
      return;
   }
   r->view_mask = pRenderingInfo->viewMask;
   r->layer_count = pRenderingInfo->viewMask ? 1 :
                    MAX2(pRenderingInfo->layerCount, 1);

   r->area = pRenderingInfo->renderArea;
   r->width = r->area.offset.x + r->area.extent.width;
   r->height = r->area.offset.y + r->area.extent.height;
   r->color_count = pRenderingInfo->colorAttachmentCount;

   bool have_attachment = false;
   for (uint32_t i = 0; i < r->color_count; i++) {
      const VkRenderingAttachmentInfo *att =
         &pRenderingInfo->pColorAttachments[i];
      VK_FROM_HANDLE(g4vk_image_view, view, att->imageView);
      if (view == NULL)
         continue;
      if (!check_attachment_view(cmd, att, view, true))
         return;

      struct g4vk_image *image =
         container_of(view->vk.image, struct g4vk_image, vk);
      fit_extent(r, &have_attachment, image, view->vk.base_mip_level);
      r->samples = image->vk.samples;
      r->color[i] = (struct g4vk_attachment) {
         .image = image,
         .format = view->vk.view_format,
         .level = view->vk.base_mip_level,
         .layer = view->vk.base_array_layer,
      };
      VK_FROM_HANDLE(g4vk_image_view, rview, att->resolveImageView);
      if (att->resolveMode != VK_RESOLVE_MODE_NONE && rview != NULL) {
         r->color[i].resolve_image =
            container_of(rview->vk.image, struct g4vk_image, vk);
         r->color[i].resolve_format = rview->vk.view_format;
         r->color[i].resolve_level = rview->vk.base_mip_level;
         r->color[i].resolve_layer = rview->vk.base_array_layer;
         r->color[i].resolve_mode = att->resolveMode;
      }
   }

   /* Depth and stencil: one packed surface on Gen4, so both attachments
    * must be the same image subresource.
    */
   const VkRenderingAttachmentInfo *d_att =
      attachment_used(pRenderingInfo->pDepthAttachment) ?
      pRenderingInfo->pDepthAttachment : NULL;
   const VkRenderingAttachmentInfo *s_att =
      attachment_used(pRenderingInfo->pStencilAttachment) ?
      pRenderingInfo->pStencilAttachment : NULL;
   if (d_att != NULL || s_att != NULL) {
      VK_FROM_HANDLE(g4vk_image_view, view,
                     (d_att != NULL ? d_att : s_att)->imageView);
      if (d_att != NULL && s_att != NULL) {
         VK_FROM_HANDLE(g4vk_image_view, sview, s_att->imageView);
         if (sview->vk.image != view->vk.image ||
             sview->vk.base_mip_level != view->vk.base_mip_level ||
             sview->vk.base_array_layer != view->vk.base_array_layer) {
            cmd_refuse(cmd, "separate depth and stencil images");
            return;
         }
      }
      if ((d_att != NULL && !check_attachment_view(cmd, d_att, view, false)) ||
          (s_att != NULL && !check_attachment_view(cmd, s_att, view, false)))
         return;

      struct g4vk_image *image =
         container_of(view->vk.image, struct g4vk_image, vk);
      r->samples = image->vk.samples;
      /* Any level and layer: G45's 3DSTATE_DEPTH_BUFFER has LOD and
       * Minimum Array Element, which crocus uses on G45 (it rebases to a
       * tile-aligned temporary only on the original 965, verx10 == 40:
       * crocus_state.c, align_res).  docs/research/07 D4 is 965-only.
       */
      fit_extent(r, &have_attachment, image, view->vk.base_mip_level);
      r->ds = (struct g4vk_attachment) {
         .image = image,
         .format = image->vk.format,
         .level = view->vk.base_mip_level,
         .layer = view->vk.base_array_layer,
      };
      r->has_depth = d_att != NULL && vk_format_has_depth(image->vk.format);
      r->has_stencil = s_att != NULL &&
                       vk_format_has_stencil(image->vk.format);
   }

   /* Without attachments the pipeline's rasterizationSamples applies:
    * set at each draw (genX_draw.c fill_app_state).
    */
   if (r->samples == 0) {
      r->samples = 1;
      r->no_attachments = true;
   }
   r->suspending = pRenderingInfo->flags & VK_RENDERING_SUSPENDING_BIT;

   rendering_begin(cmd);

   if (pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT)
      return;

   /* Load-op clears of every layer (or every view) rendered to: one clear
    * draw per colour attachment (each has its own value, and the clear FS
    * writes one target), depth/stencil in the first one's draw, so that
    * the GPU fills the render area once instead of twice
    * (G4VK_DEBUG=noclearmerge: a draw of its own after the colour ones).
    */
   struct g4vk_clear_params clear = { .layer_count = r->layer_count };
   if (r->has_depth && d_att->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      clear.ds_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
      clear.depth = d_att->clearValue.depthStencil.depth;
   }
   if (r->has_stencil && s_att->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      clear.ds_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
      clear.stencil = s_att->clearValue.depthStencil.stencil;
   }
   bool ds_todo = clear.ds_aspects != 0;
   const bool merge = !(g4vk_debug & G4VK_DEBUG_NOCLEARMERGE);
   /* G4VK_DEBUG=xbltclear (experiment): whole-level colour clears of a
    * rendering without a depth/stencil clear (that one keeps its draw,
    * with a colour clear merged into it) as BLT fills, the others drawn.
    */
   const bool blt = (g4vk_debug & G4VK_DEBUG_XBLTCLEAR) && !ds_todo &&
                    r->view_mask == 0 && r->area.offset.x == 0 &&
                    r->area.offset.y == 0;
   for (uint32_t i = 0; i < r->color_count; i++) {
      const VkRenderingAttachmentInfo *att =
         &pRenderingInfo->pColorAttachments[i];
      if (r->color[i].image == NULL ||
          att->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
         continue;
      if (blt) {
         const struct g4vk_attachment *a = &r->color[i];
         const VkExtent3D ext = vk_image_mip_level_extent(&a->image->vk,
                                                          a->level);
         if (r->area.extent.width == ext.width &&
             r->area.extent.height == ext.height &&
             gfx45_cmd_buffer_clear_attachment_blt(cmd, a->image, a->format,
                                                   a->level, a->layer,
                                                   r->layer_count,
                                                   &att->clearValue.color))
            continue;
      }
      struct g4vk_clear_params c = {
         .color_rts = 1u << i,
         .color = att->clearValue.color,
         .layer_count = r->layer_count,
      };
      if (ds_todo && merge) {
         c.ds_aspects = clear.ds_aspects;
         c.depth = clear.depth;
         c.stencil = clear.stencil;
         ds_todo = false;
      }
      gfx45_cmd_buffer_clear(cmd, &c, 1, &r->area);
   }
   if (ds_todo)
      gfx45_cmd_buffer_clear(cmd, &clear, 1, &r->area);
}

/* The colour resolves at the end of the current rendering: draws that leave
 * it as it is (genX_draw.c meta_begin).  No aux surfaces; later reads are
 * ordered by barriers (MI_FLUSH).
 */
static void
resolve_attachments(struct g4vk_cmd_buffer *cmd)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   /* Every view of the view mask, or every layer (up to 256: a 32-bit
    * layer mask would wrap).
    */
   const uint32_t layer_end = r->view_mask ? util_last_bit(r->view_mask) :
                              MAX2(r->layer_count, 1);
   for (uint32_t i = 0; i < r->color_count; i++) {
      const struct g4vk_attachment *a = &r->color[i];
      if (a->image == NULL || a->resolve_image == NULL)
         continue;
      if (a->image->vk.samples == VK_SAMPLE_COUNT_1_BIT) {
         /* Invalid usage: resolving a single-sample attachment. */
         g4vk_cmd_invalid(cmd);
         return;
      }
      for (uint32_t l = 0; l < layer_end; l++) {
         if (r->view_mask && !(r->view_mask & BITFIELD_BIT(l)))
            continue;
         gfx45_cmd_buffer_resolve(cmd, a->image, a->format, a->layer + l,
                                  r->area.offset, a->resolve_image,
                                  a->resolve_format, a->resolve_level,
                                  a->resolve_layer + l, r->area,
                                  a->resolve_mode ==
                                  VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
         if (vk_command_buffer_has_error(&cmd->vk))
            return;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdEndRendering2KHR(VkCommandBuffer commandBuffer,
                         const VkRenderingEndInfoKHR *pRenderingEndInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   const struct g4vk_rendering *r = &cmd->state.rendering;

   if (r->active) {
      /* Depth layers that computed-depth draws rendered through a layer-0
       * temporary: copied back, also when the pass suspends (a resumed part
       * redirects again at its first such draw).
       */
      if (r->ds_redirect_count)
         gfx45_cmd_buffer_ds_redirect_end(cmd);
      if (!r->suspending)
         resolve_attachments(cmd);
   }
   rendering_end(cmd);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdResolveImage2(VkCommandBuffer commandBuffer,
                      const VkResolveImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(g4vk_image, dst, pInfo->dstImage);

   if (cmd->state.rendering.active || src->bo == NULL || dst->bo == NULL ||
       src->vk.samples != VK_SAMPLE_COUNT_4_BIT) {
      /* Invalid usage: inside a pass, unbound, or not multisampled. */
      g4vk_cmd_invalid(cmd);
      return;
   }
   /* Integer formats: one sample's value (sample 0); others average. */
   const bool int_fmt = vk_format_is_int(src->vk.format);
   for (uint32_t i = 0; i < pInfo->regionCount; i++) {
      const VkImageResolve2 *reg = &pInfo->pRegions[i];
      const uint32_t layers =
         vk_image_subresource_layer_count(&src->vk, &reg->srcSubresource);
      const VkRect2D rect = {
         { reg->dstOffset.x, reg->dstOffset.y },
         { reg->extent.width, reg->extent.height },
      };
      for (uint32_t l = 0; l < layers; l++) {
         gfx45_cmd_buffer_resolve(cmd, src, src->vk.format,
                                  reg->srcSubresource.baseArrayLayer + l,
                                  (VkOffset2D) { reg->srcOffset.x,
                                                 reg->srcOffset.y },
                                  dst, dst->vk.format,
                                  reg->dstSubresource.mipLevel,
                                  dst->vk.image_type == VK_IMAGE_TYPE_3D ?
                                  reg->dstOffset.z + l :
                                  reg->dstSubresource.baseArrayLayer + l,
                                  rect, int_fmt);
         if (vk_command_buffer_has_error(&cmd->vk))
            return;
      }
   }
}

static void clear_attachments(struct g4vk_cmd_buffer *cmd,
                              uint32_t attachmentCount,
                              const VkClearAttachment *pAttachments,
                              uint32_t rectCount, const VkRect2D *rects,
                              uint32_t base_layer, uint32_t layer_count);

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdClearAttachments(VkCommandBuffer commandBuffer,
                         uint32_t attachmentCount,
                         const VkClearAttachment *pAttachments,
                         uint32_t rectCount, const VkClearRect *pRects)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   struct g4vk_rendering *r = &cmd->state.rendering;

   if (!r->active) {
      g4vk_cmd_invalid(cmd);
      return;
   }

   /* Rects that share a layer range are cleared together (in multiview,
    * the range is always 0/1 and the views of the view mask are cleared).
    */
   STACK_ARRAY(VkRect2D, rects, rectCount);
   for (uint32_t first = 0; first < rectCount;) {
      uint32_t n = 1;
      while (first + n < rectCount &&
             pRects[first + n].baseArrayLayer == pRects[first].baseArrayLayer &&
             pRects[first + n].layerCount == pRects[first].layerCount)
         n++;
      for (uint32_t i = 0; i < n; i++)
         rects[i] = pRects[first + i].rect;
      clear_attachments(cmd, attachmentCount, pAttachments, n, rects,
                        pRects[first].baseArrayLayer,
                        pRects[first].layerCount);
      first += n;
   }
   STACK_ARRAY_FINISH(rects);
}

static void
clear_attachments(struct g4vk_cmd_buffer *cmd, uint32_t attachmentCount,
                  const VkClearAttachment *pAttachments, uint32_t rectCount,
                  const VkRect2D *rects, uint32_t base_layer,
                  uint32_t layer_count)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* A depth/stencil clear goes into the draw of the first colour clear
    * of the call (same rects and layers; the clear FS writes one target,
    * so each colour attachment keeps a draw of its own), as in
    * vkCmdBeginRendering.  Only when one entry has depth or stencil
    * aspects; with several, every entry is drawn in order as before.
    */
   struct g4vk_clear_params ds_clear = {
      .base_layer = base_layer,
      .layer_count = layer_count,
   };
   bool merge = !(g4vk_debug & G4VK_DEBUG_NOCLEARMERGE);
   uint32_t ds_count = 0;
   for (uint32_t a = 0; a < attachmentCount; a++) {
      const VkImageAspectFlags ds = pAttachments[a].aspectMask &
         (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
      if (ds == 0)
         continue;
      ds_count++;
      if (ds & VK_IMAGE_ASPECT_DEPTH_BIT)
         ds_clear.depth = pAttachments[a].clearValue.depthStencil.depth;
      if (ds & VK_IMAGE_ASPECT_STENCIL_BIT)
         ds_clear.stencil = pAttachments[a].clearValue.depthStencil.stencil;
      ds_clear.ds_aspects |= ds;
   }
   if (ds_count > 1)
      merge = false;
   bool ds_todo = merge && ds_clear.ds_aspects != 0;

   for (uint32_t a = 0; a < attachmentCount; a++) {
      const VkClearAttachment *att = &pAttachments[a];
      struct g4vk_clear_params clear = {
         .base_layer = base_layer,
         .layer_count = layer_count,
      };
      const VkImageAspectFlags ds = att->aspectMask &
         (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
      if (ds != 0) {
         if (merge)
            continue;
         clear.ds_aspects = ds;
         clear.depth = att->clearValue.depthStencil.depth;
         clear.stencil = att->clearValue.depthStencil.stencil;
      } else {
         if (att->colorAttachment == VK_ATTACHMENT_UNUSED ||
             att->colorAttachment >= r->color_count ||
             r->color[att->colorAttachment].image == NULL)
            continue;
         clear.color_rts = 1u << att->colorAttachment;
         clear.color = att->clearValue.color;
         if (ds_todo) {
            clear.ds_aspects = ds_clear.ds_aspects;
            clear.depth = ds_clear.depth;
            clear.stencil = ds_clear.stencil;
            ds_todo = false;
         }
      }
      gfx45_cmd_buffer_clear(cmd, &clear, rectCount, rects);
   }
   if (ds_todo)
      gfx45_cmd_buffer_clear(cmd, &ds_clear, rectCount, rects);
}

/* ------------------------------------------------------------------------
 * Image clears: a rendering of each subresource with one clear draw.
 * ------------------------------------------------------------------------ */

static void
clear_image(struct g4vk_cmd_buffer *cmd, struct g4vk_image *image,
            const struct g4vk_clear_params *proto,
            const VkImageSubresourceRange *range)
{
   if (cmd->state.rendering.active) {
      /* Invalid usage: image clears are outside render passes. */
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (image->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return;
   }

   const bool is_ds = proto->ds_aspects != 0;
   const uint32_t levels = vk_image_subresource_level_count(&image->vk, range);
   for (uint32_t l = 0; l < levels; l++) {
      const uint32_t level = range->baseMipLevel + l;
      const VkExtent3D extent = vk_image_mip_level_extent(&image->vk, level);
      const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
      const uint32_t layers = is_3d ? extent.depth :
         vk_image_subresource_layer_count(&image->vk, range);
      const uint32_t base_layer = is_3d ? 0 : range->baseArrayLayer;

      for (uint32_t z = 0; z < layers; z++) {
         const uint32_t layer = base_layer + z;
         struct g4vk_rendering *r = &cmd->state.rendering;
         *r = (struct g4vk_rendering) {
            .area = { { 0, 0 }, { extent.width, extent.height } },
            .width = extent.width,
            .height = extent.height,
            .samples = image->vk.samples,
         };
         const struct g4vk_attachment att = {
            .image = image,
            .format = image->vk.format,
            .level = level,
            .layer = layer,
         };
         if (is_ds) {
            r->ds = att;
            r->has_depth = vk_format_has_depth(image->vk.format);
            r->has_stencil = vk_format_has_stencil(image->vk.format);
         } else {
            r->color_count = 1;
            r->color[0] = att;
         }
         rendering_begin(cmd);
         gfx45_cmd_buffer_clear(cmd, proto, 1, &r->area);
         rendering_end(cmd);
         if (vk_command_buffer_has_error(&cmd->vk))
            return;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdClearColorImage(VkCommandBuffer commandBuffer, VkImage _image,
                        VkImageLayout imageLayout,
                        const VkClearColorValue *pColor, uint32_t rangeCount,
                        const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, image, _image);
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   const enum isl_format format = g4vk_get_surface_format(image->vk.format);
   if (format == ISL_FORMAT_UNSUPPORTED) {
      cmd_refuse(cmd, "vkCmdClearColorImage of this format");
      return;
   }
   if (!isl_format_supports_rendering(&device->physical->info, format)) {
      /* Not renderable (E5B9G9R9): BLT fill. */
      for (uint32_t i = 0; i < rangeCount; i++) {
         gfx45_cmd_buffer_clear_color_blt(cmd, image, pColor, &pRanges[i]);
         if (vk_command_buffer_has_error(&cmd->vk))
            return;
      }
      return;
   }

   const struct g4vk_clear_params clear = {
      .color_rts = 1,
      .color = *pColor,
   };
   for (uint32_t i = 0; i < rangeCount; i++)
      clear_image(cmd, image, &clear, &pRanges[i]);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage _image,
                               VkImageLayout imageLayout,
                               const VkClearDepthStencilValue *pDepthStencil,
                               uint32_t rangeCount,
                               const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, image, _image);

   for (uint32_t i = 0; i < rangeCount; i++) {
      const struct g4vk_clear_params clear = {
         .ds_aspects = pRanges[i].aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT |
                                                VK_IMAGE_ASPECT_STENCIL_BIT),
         .depth = pDepthStencil->depth,
         .stencil = pDepthStencil->stencil,
      };
      if (clear.ds_aspects != 0)
         clear_image(cmd, image, &clear, &pRanges[i]);
   }
}

/* ------------------------------------------------------------------------
 * Transfers (BLT, genX_blt.c)
 * ------------------------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdCopyBuffer2(VkCommandBuffer commandBuffer,
                    const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, src, pCopyBufferInfo->srcBuffer);
   VK_FROM_HANDLE(g4vk_buffer, dst, pCopyBufferInfo->dstBuffer);

   for (uint32_t i = 0; i < pCopyBufferInfo->regionCount; i++) {
      const VkBufferCopy2 *r = &pCopyBufferInfo->pRegions[i];
      gfx45_cmd_buffer_copy_buffer(cmd, src->bo, src->offset + r->srcOffset,
                                   dst->bo, dst->offset + r->dstOffset,
                                   r->size);
   }
}

/* After a copy into a BC-emulated image: decode what it wrote. */
static void
decode_bc_region(struct g4vk_cmd_buffer *cmd, struct g4vk_image *image,
                 const VkImageSubresourceLayers *sub, int32_t z,
                 uint32_t depth)
{
   if (!image->bc_emulated || vk_command_buffer_has_error(&cmd->vk))
      return;
   if (image->vk.image_type == VK_IMAGE_TYPE_3D) {
      g4vk_cmd_buffer_decode_bc(cmd, image, sub->mipLevel, z, depth);
   } else {
      g4vk_cmd_buffer_decode_bc(cmd, image, sub->mipLevel,
                                sub->baseArrayLayer,
                                vk_image_subresource_layer_count(&image->vk,
                                                                 sub));
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                           const VkCopyBufferToImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, src, pInfo->srcBuffer);
   VK_FROM_HANDLE(g4vk_image, dst, pInfo->dstImage);

   for (uint32_t i = 0; i < pInfo->regionCount; i++) {
      const VkBufferImageCopy2 *r = &pInfo->pRegions[i];
      gfx45_cmd_buffer_copy_buffer_image(cmd, src->bo,
                                         src->offset + r->bufferOffset,
                                         dst, r, true);
      decode_bc_region(cmd, dst, &r->imageSubresource, r->imageOffset.z,
                       r->imageExtent.depth);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                           const VkCopyImageToBufferInfo2 *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(g4vk_buffer, dst, pInfo->dstBuffer);

   for (uint32_t i = 0; i < pInfo->regionCount; i++) {
      const VkBufferImageCopy2 *r = &pInfo->pRegions[i];
      gfx45_cmd_buffer_copy_buffer_image(cmd, dst->bo,
                                         dst->offset + r->bufferOffset,
                                         src, r, false);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdCopyImage2(VkCommandBuffer commandBuffer,
                   const VkCopyImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(g4vk_image, dst, pInfo->dstImage);

   for (uint32_t i = 0; i < pInfo->regionCount; i++) {
      const VkImageCopy2 *r = &pInfo->pRegions[i];
      gfx45_cmd_buffer_copy_image(cmd, src, dst, r);
      decode_bc_region(cmd, dst, &r->dstSubresource, r->dstOffset.z,
                       r->extent.depth);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBlitImage2(VkCommandBuffer commandBuffer,
                   const VkBlitImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(g4vk_image, dst, pInfo->dstImage);

   for (uint32_t i = 0; i < pInfo->regionCount; i++)
      gfx45_cmd_buffer_blit_image(cmd, src, dst, &pInfo->pRegions[i],
                                  pInfo->filter);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                   VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, dst, dstBuffer);

   /* VK_WHOLE_SIZE rounds down to a multiple of 4. */
   size = vk_buffer_range(&dst->vk, dstOffset, size) & ~3ull;
   gfx45_cmd_buffer_fill_buffer(cmd, dst->bo, dst->offset + dstOffset, size,
                                data);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                     VkDeviceSize dstOffset, VkDeviceSize dataSize,
                     const void *pData)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, dst, dstBuffer);

   gfx45_cmd_buffer_update_buffer(cmd, dst->bo, dst->offset + dstOffset,
                                  dataSize, pData);
}
