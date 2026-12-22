/* Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * The driver's own draws: clears, resolves, blits, lowered copies and
 * depth/stencil copies.
 */

#include "genX_draw_internal.h"

/* ------------------------------------------------------------------------
 * Clears: a driver draw of one RECTLIST rectangle (perf-frame2) per
 * rectangle with the internal clear shaders.  The colour goes through push constants (raw dwords, so
 * integer formats clear exactly); depth is the vertex z with the identity
 * depth range and an ALWAYS test, stencil an ALWAYS/REPLACE pass.  The
 * copy, resolve and blit draws below keep two triangles.  The SNA hazard of
 * docs/research/07 F1 was seen with RECTLIST and SNA's own SF kernel;
 * emit_rect_draw has why the clears take the risk.
 * ------------------------------------------------------------------------ */

/* Draws @rect_count rectangles (framebuffer pixels of the current
 * rendering) at depth @z with the state of @proto, which supplies
 * everything but the topology, the vertex input and the draw.
 *
 * With @ds->rectlist (clears, perf-frame2): one RECTLIST rectangle of three
 * vertices in screen space (physical pixels, so scaled for 4x) instead of
 * two triangles in NDC, as blorp clears on Gen4 (crocus gen4_blorp_exec.h:
 * CLIP off, SF viewport transform off, the elk SF kernel of triangles).
 * The pixels written are the same: the edges lie on pixel boundaries and
 * every pixel centre is half a pixel inside, so no fill rule decides; the
 * scissor stays the framebuffer.  Two triangles cost a VS, CLIP and SF
 * thread more per rectangle and split every tile on the diagonal between
 * two primitives (the render cache writes those tiles twice).  The F1
 * hazard above was seen with SNA's own SF kernel; blorp's RECTLIST clears
 * have run on the GM45 under crocus since Gen4 blorp exists.
 */
static void
emit_rect_draw(struct g4vk_cmd_buffer *cmd, struct draw_state *ds,
               uint32_t rect_count, const VkRect2D *rects, float z)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* Vertex data: pos.xyzw, 6 vertices a rect (3 for a RECTLIST). */
   const uint32_t stride = 16;
   const uint32_t per_rect = ds->rectlist ? 3 : 6;
   const uint32_t vb_size = rect_count * per_rect * stride;
   if (!g4vk_cmd_buffer_state_reserve(cmd, vb_size + DRAW_STATE_BYTES))
      return;
   uint32_t vb_off;
   float *v = g4vk_cmd_buffer_state_alloc_raw(cmd, vb_size, 64, &vb_off);
   if (v == NULL)
      return;

   const float w = r->width, h = r->height;
   if (ds->rectlist) {
      const float sc = g4vk_rendering_scale(r);
      for (uint32_t i = 0; i < rect_count; i++) {
         const float x0 = (float)rects[i].offset.x * sc;
         const float y0 = (float)rects[i].offset.y * sc;
         const float x1 = ((float)rects[i].offset.x + rects[i].extent.width) *
                          sc;
         const float y1 = ((float)rects[i].offset.y + rects[i].extent.height) *
                          sc;
         /* blorp_emit_vertex_data's order: (x1,y1), (x0,y1), (x0,y0). */
         const float corners[3][2] = { { x1, y1 }, { x0, y1 }, { x0, y0 } };
         for (uint32_t k = 0; k < 3; k++) {
            float *vtx = v + (i * 3 + k) * 4;
            vtx[0] = corners[k][0];
            vtx[1] = corners[k][1];
            vtx[2] = z;
            vtx[3] = 1.0f;
         }
      }
   }
   for (uint32_t i = 0; !ds->rectlist && i < rect_count; i++) {
      const float x0 = 2.0f * rects[i].offset.x / w - 1.0f;
      const float y0 = 2.0f * rects[i].offset.y / h - 1.0f;
      const float x1 = 2.0f * (rects[i].offset.x + rects[i].extent.width) /
                       w - 1.0f;
      const float y1 = 2.0f * (rects[i].offset.y + rects[i].extent.height) /
                       h - 1.0f;
      const float corners[6][2] = {
         { x0, y0 }, { x1, y0 }, { x0, y1 },
         { x0, y1 }, { x1, y0 }, { x1, y1 },
      };
      for (uint32_t k = 0; k < 6; k++) {
         float *vtx = v + (i * 6 + k) * 4;
         vtx[0] = corners[k][0];
         vtx[1] = corners[k][1];
         vtx[2] = z;
         vtx[3] = 1.0f;
      }
   }

   ds->vs = g4vk_cmd_buffer_device(cmd)->clear.vs;
   ds->topology = ds->rectlist ? _3DPRIM_RECTLIST : _3DPRIM_TRILIST;
   /* The SF kernel of triangles either way (blorp: ELK_SF_PRIM_TRIANGLES). */
   ds->reduced = MESA_PRIM_TRIANGLES;
   ds->viewport = (VkViewport) { 0, 0, w, h, 0.0f, 1.0f };
   ds->scissor = (VkRect2D) { { 0, 0 }, { r->width, r->height } };
   ds->cull_mode = VK_CULL_MODE_NONE;
   ds->depth_clip = false;
   ds->line_width = 1.0f;
   ds->attribs_valid = 0x1;
   ds->bindings_used = 0x1;
   ds->ve[0] = (struct draw_ve) {
      .binding = 0,
      .format = ISL_FORMAT_R32G32B32A32_FLOAT,
      .offset = 0,
   };
   ds->vb[0] = (struct draw_vb) {
      .bo = cmd->state_bo->bo,
      .offset = vb_off,
      .size = vb_size,
      .stride = stride,
   };
   const struct g4vk_draw draw = {
      .vertex_count = rect_count * per_rect,
      .instance_count = 1,
   };
   genX(emit_internal_draw)(cmd, ds, &draw);
   g4vk_stat_cmd(cmd, internal_draws, 1);
}

void
genX(cmd_buffer_clear)(struct g4vk_cmd_buffer *cmd,
                       const struct g4vk_clear_params *c,
                       uint32_t rect_count, const VkRect2D *rects)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_rendering *r = &cmd->state.rendering;

   if (vk_command_buffer_has_error(&cmd->vk) || rect_count == 0)
      return;

   uint32_t color_rts = 0;
   for (uint32_t i = 0; i < r->color_count; i++) {
      if ((c->color_rts & (1u << i)) && r->color[i].image != NULL)
         color_rts |= 1u << i;
   }
   const bool depth = (c->ds_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                      r->has_depth;
   const bool stencil = (c->ds_aspects & VK_IMAGE_ASPECT_STENCIL_BIT) &&
                        r->has_stencil;
   if (!color_rts && !depth && !stencil)
      return;

   uint8_t push[G4VK_MAX_PUSH_SIZE] = { 0 };
   memcpy(push, c->color.uint32, sizeof(c->color.uint32));

   const struct draw_stencil st = {
      .fail = VK_STENCIL_OP_REPLACE,
      .pass = VK_STENCIL_OP_REPLACE,
      .depth_fail = VK_STENCIL_OP_REPLACE,
      .compare = VK_COMPARE_OP_ALWAYS,
      .compare_mask = 0xff,
      .write_mask = 0xff,
      .reference = c->stencil & 0xff,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };

   /* The clear FS writes FS output 0, i.e. binding-table slot 0: one draw
    * per colour attachment, the first one also clearing depth/stencil.
    */
   /* Every view of the view mask, or every layer: a plain count, since
    * layer counts go up to maxFramebufferLayers (256) and a 32-bit layer
    * mask would wrap.
    */
   const uint32_t layer_end = r->view_mask ? util_last_bit(r->view_mask) :
                              MAX2(c->layer_count, 1);
   for (uint32_t l = 0; l < layer_end; l++) {
      if (r->view_mask && !(r->view_mask & BITFIELD_BIT(l)))
         continue;
      set_layer_offset(cmd, r->view_mask ? l : c->base_layer + l);
      uint32_t todo = color_rts;
      bool ds_todo = depth || stencil;
      do {
         const int rt = todo ? (int)u_bit_scan(&todo) : -1;
         /* A swizzled format: ISL channel swz[c] holds Vulkan channel c. */
         uint8_t rt_push[G4VK_MAX_PUSH_SIZE];
         memcpy(rt_push, push, sizeof(rt_push));
         const uint8_t *fswz = rt >= 0 ?
            g4vk_format_swizzle(r->color[rt].format) : NULL;
         if (fswz != NULL) {
            uint32_t v[4] = { 0, 0, 0, 0 };
            for (uint32_t ch = 0; ch < 4; ch++) {
               if (fswz[ch] < 4)
                  v[fswz[ch]] = c->color.uint32[ch];
            }
            memcpy(rt_push, v, sizeof(v));
         }
         struct draw_state ds = {
            .fs = device->clear.fs,
            .depth_test = ds_todo && depth,
            .depth_write = ds_todo && depth,
            .depth_compare = VK_COMPARE_OP_ALWAYS,
            .stencil_test = ds_todo && stencil,
            .front = st,
            .back = st,
            .rt_count = rt >= 0 ? 1 : 0,
            .rt_src = { rt },
            .write_mask = { rt >= 0 ? 0xf : 0 },
            .push = rt_push,
            .desc = &no_desc,
            .rectlist = true,
         };
         emit_rect_draw(cmd, &ds, rect_count, rects,
                        depth ? CLAMP(c->depth, 0.0f, 1.0f) : 0.0f);
         ds_todo = false;
      } while (todo);
   }
   set_layer_offset(cmd, 0);
}

/* ------------------------------------------------------------------------
 * Internal draws with a rendering of their own (resolves, blits, lowered
 * copies, depth/stencil copies): between meta_begin and meta_end the
 * attachments, size and samples of cmd->state.rendering are the draw's; the
 * application's are put back after it.  So these draws can be recorded in
 * the middle of a pass (the depth redirects, the shadow copies, the
 * resolves at its end) without their caller saving anything.  Early returns
 * belong before meta_begin; whatever leaves in between goes through
 * meta_end.
 *
 * What else an internal draw disturbs:
 * - state.fb_emitted: false after both.  The batch holds another depth
 *   buffer and drawing rectangle than the rendering in force.
 * - layer_offset, ds_redirect, ds_native_select: fields of the rendering,
 *   so the internal draw starts without them (it means the layer it names,
 *   never its redirected temporary) and the pass gets them back
 *   (ds_native_select is stale until the framebuffer is emitted again,
 *   which fb_emitted forces before anything reads it).
 * - state.dirty: G4VK_DIRTY_BATCH from emit_internal_draw, for the emitted
 *   copies.  Inside a pass also G4VK_DIRTY_ALL: a clear may emit the
 *   framebuffer before the next application draw looks at fb_emitted, as in
 *   rendering_begin (g4vk_cmd_draw.c).  It adds no work: with fb_emitted
 *   false that draw runs every group anyway.
 * - the application draw context (state.draw_ctx), the bound state (vs, fs,
 *   desc, push, vb, ib) and the dynamic state: not touched, internal draws
 *   have their own draw_state and draw_ctx.
 * - state.shadow_epoch: left alone here.  The barriers of a copy advance it,
 *   which costs a shadow copy at worst; shadow_copy, whose barriers must
 *   not, puts it back itself.
 *
 * Outside a pass nothing is copied and the rendering is left zeroed
 * (inactive), which is what the code testing rendering.active expects.
 * Clears (genX(cmd_buffer_clear)) do not use this: they draw into the
 * rendering in force, redirected depth layers included, and only move
 * layer_offset, back to 0 at their end.
 * ------------------------------------------------------------------------ */

struct meta_save {
   bool in_pass;
   struct g4vk_rendering rendering;   /* set if in_pass */
};

static void
meta_begin(struct g4vk_cmd_buffer *cmd, struct meta_save *save,
           const struct g4vk_rendering *r)
{
   save->in_pass = cmd->state.rendering.active;
   if (save->in_pass)
      save->rendering = cmd->state.rendering;
   cmd->state.rendering = *r;
   cmd->state.fb_emitted = false;
}

static void
meta_end(struct g4vk_cmd_buffer *cmd, const struct meta_save *save)
{
   if (save->in_pass) {
      cmd->state.rendering = save->rendering;
      cmd->state.dirty |= G4VK_DIRTY_ALL;
   } else {
      cmd->state.rendering = (struct g4vk_rendering) { 0 };
   }
   cmd->state.fb_emitted = false;
}

/* ------------------------------------------------------------------------
 * Depth/stencil copies.  Depth surfaces are Y-tiled, which the BLT engine
 * cannot address on Gen4 (docs/research/07 D10), so genX_blt.c copies
 * through a linear integer temporary that these draws fill from, or write
 * into, the depth/stencil image with the sampler's txf (any tiling):
 * - read: temporary RT0 = (raw texel >> shift) & mask, which extracts the
 *   depth bits or the stencil byte of a packed D24S8 texel exactly;
 * - write: depth = (texel & mask) * scale, or the raw bits for D32_SFLOAT,
 *   through oDepth.  Stencil cannot be written from a Gen4 FS, so stencil
 *   uploads are refused by the caller.
 * ------------------------------------------------------------------------ */

/* SURFACE_STATE of one level/layer of @image seen as @format (same bpp). */
static uint32_t
copy_source_surface(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                    enum isl_format format, uint32_t level, uint32_t layer)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   uint32_t ss_off;
   void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                          isl_dev->ss.align, &ss_off);
   if (ss == NULL)
      return 0;
   struct isl_view view = {
      .format = format,
      .base_level = level,
      .levels = 1,
      .base_array_layer = layer,
      .array_len = 1,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = ISL_SURF_USAGE_TEXTURE_BIT,
   };
   /* A face of a cube-layout image: see fill_texture_surface. */
   struct isl_surf face;
   uint64_t offset_B = 0;
   uint32_t x_sa = 0, y_sa = 0;
   const bool is_face = face_image_surf(isl_dev, image, level, layer, &face,
                                        &offset_B, &x_sa, &y_sa);
   if (is_face) {
      if ((x_sa != 0 || y_sa != 0) && face.tiling == ISL_TILING_LINEAR) {
         refuse(cmd, "reading a face of a linear cube image");
         return 0;
      }
      view.base_level = 0;
      view.base_array_layer = 0;
   }
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &view,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return ss_off;
}

void
genX(cmd_buffer_resolve)(struct g4vk_cmd_buffer *cmd,
                         struct g4vk_image *src, VkFormat src_format,
                         uint32_t src_layer, VkOffset2D src_offset,
                         struct g4vk_image *dst, VkFormat dst_format,
                         uint32_t dst_level, uint32_t dst_layer,
                         VkRect2D dst_rect, bool sample_zero)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const enum isl_format fmt = g4vk_get_surface_format(src_format);
   if (fmt == ISL_FORMAT_UNSUPPORTED ||
       g4vk_get_surface_format(dst_format) == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "resolves of this format");
      return;
   }
   if (dst_rect.extent.width == 0 || dst_rect.extent.height == 0)
      return;

   /* The rendering to the source reaches memory, the sampler sees it:
    * MI_FLUSH does not invalidate the texture cache on the G45, so the
    * barrier sequence (genX_cmd_buffer.c) is used.
    */
   genX(cmd_buffer_emit_barrier)(cmd);
   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   struct g4vk_image phys;
   g4vk_image_physical_alias(src, &phys);
   const uint32_t ss = copy_source_surface(cmd, &phys, fmt, 0, src_layer);
   if (ss == 0)
      return;

   const VkExtent3D dext = vk_image_mip_level_extent(&dst->vk, dst_level);
   const struct g4vk_rendering r = {
      .active = true,
      .area = { { 0, 0 }, { dext.width, dext.height } },
      .width = dext.width,
      .height = dext.height,
      .color_count = 1,
      .color = { {
         .image = dst, .format = dst_format,
         .level = dst_level, .layer = dst_layer,
      } },
   };
   struct meta_save save;
   meta_begin(cmd, &save, &r);

   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)(src_offset.x - dst_rect.offset.x),
      (uint32_t)(src_offset.y - dst_rect.offset.y),
      sample_zero,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.resolve_fs,
      .rt_count = 1,
      .rt_src = { 0 },
      .write_mask = { 0xf },
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &dst_rect, 0.0f);

   meta_end(cmd, &save);
   g4vk_emit_mi_flush(cmd, false);
}

void
genX(cmd_buffer_ds_read)(struct g4vk_cmd_buffer *cmd,
                         const struct g4vk_image *src, enum isl_format raw,
                         uint32_t level, uint32_t layer, VkOffset2D offset,
                         uint32_t mask, uint32_t shift,
                         struct g4vk_image *temp, VkFormat temp_format)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const uint32_t w = temp->surf.logical_level0_px.width;
   const uint32_t h = temp->surf.logical_level0_px.height;

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, src, raw, level, layer);
   if (ss == 0)
      return;

   const struct g4vk_rendering r = {
      .active = true,
      .area = { { 0, 0 }, { w, h } },
      .width = w,
      .height = h,
      .color_count = 1,
      .color = { { .image = temp, .format = temp_format } },
   };
   struct meta_save save;
   meta_begin(cmd, &save, &r);

   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)offset.x, (uint32_t)offset.y, mask, shift,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.read_fs,
      .rt_count = 1,
      .rt_src = { 0 },
      .write_mask = { 0xf },
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &r.area, 0.0f);

   meta_end(cmd, &save);
}

/* The Drawing Rectangle Origin an internal depth/stencil write to @level /
 * @layer of @image needs (see emit_framebuffer): the face's intra-tile
 * position when it is not 8-pixel aligned, else 0.
 */
static void
ds_write_origin(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                uint32_t level, uint32_t layer, uint32_t *ox, uint32_t *oy)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct isl_surf face;
   uint64_t offset_B;
   uint32_t x_sa, y_sa;
   *ox = *oy = 0;
   if (face_image_surf(&device->physical->isl_dev, image, level, layer,
                       &face, &offset_B, &x_sa, &y_sa) &&
       (x_sa % 8 != 0 || y_sa % 8 != 0)) {
      *ox = x_sa;
      *oy = y_sa;
   }
}

void
genX(cmd_buffer_ds_write)(struct g4vk_cmd_buffer *cmd,
                          struct g4vk_image *dst, uint32_t level,
                          uint32_t layer, VkRect2D rect,
                          const struct g4vk_image *temp, enum isl_format raw,
                          uint32_t mask, float scale, bool bitcast)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, temp, raw, 0, 0);
   if (ss == 0)
      return;

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   const struct g4vk_rendering r = {
      .active = true,
      .area = { { 0, 0 }, { ext.width, ext.height } },
      .width = ext.width,
      .height = ext.height,
      .ds = {
         .image = dst, .format = dst->vk.format,
         .level = level, .layer = layer,
      },
      .has_depth = true,
      .origin_x = ox,
      .origin_y = oy,
   };
   struct meta_save save;
   meta_begin(cmd, &save, &r);

   /* The FS fetches temp at gl_FragCoord + push[0..1]; gl_FragCoord
    * includes the drawing rectangle origin.
    */
   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)-(rect.offset.x + (int32_t)ox),
      (uint32_t)-(rect.offset.y + (int32_t)oy), mask,
      fui(scale), bitcast,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.depth_fs,
      .depth_test = true,
      .depth_write = true,
      .depth_compare = VK_COMPARE_OP_ALWAYS,
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);

   meta_end(cmd, &save);
}

void
genX(cmd_buffer_stencil_write)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_image *dst, uint32_t level,
                               uint32_t layer, VkRect2D rect,
                               const struct g4vk_image *temp)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   const struct g4vk_rendering r = {
      .active = true,
      .area = { { 0, 0 }, { ext.width, ext.height } },
      .width = ext.width,
      .height = ext.height,
      .ds = {
         .image = dst, .format = dst->vk.format,
         .level = level, .layer = layer,
      },
      .has_stencil = true,
      .origin_x = ox,
      .origin_y = oy,
   };
   struct meta_save save;
   meta_begin(cmd, &save, &r);

   const struct g4vk_descriptor_state no_desc = { 0 };
   for (int bit = -1; bit < 8 && !vk_command_buffer_has_error(&cmd->vk);
        bit++) {
      if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
         break;
      const uint32_t ss = copy_source_surface(cmd, temp, ISL_FORMAT_R8_UINT,
                                              0, 0);
      if (ss == 0)
         break;
      /* Pass -1 clears the rect's stencil (no discard); pass b sets bit b
       * where the texel has it.
       */
      const struct draw_stencil st = {
         .fail = VK_STENCIL_OP_REPLACE,
         .pass = VK_STENCIL_OP_REPLACE,
         .depth_fail = VK_STENCIL_OP_REPLACE,
         .compare = VK_COMPARE_OP_ALWAYS,
         .compare_mask = 0xff,
         .write_mask = bit < 0 ? 0xff : 1u << bit,
         .reference = bit < 0 ? 0 : 0xff,
      };
      uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
         (uint32_t)-(rect.offset.x + (int32_t)ox),
         (uint32_t)-(rect.offset.y + (int32_t)oy),
         bit < 0 ? 0 : 1u << bit,
      };
      struct draw_state ds = {
         .fs = bit < 0 ? device->empty_fs : device->copy.stencil_fs,
         .stencil_test = true,
         .front = st,
         .back = st,
         .push = (const uint8_t *)push32,
         .desc = &no_desc,
         .internal_tex_ss = bit < 0 ? 0 : ss,
      };
      emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);
   }

   meta_end(cmd, &save);
}

/* SURFACE_STATE of one level and layer (or 3D slice @z) of @image for the
 * blit FS: a 3D slice is a single-image 2D surface at its tile with X/Y
 * Offset (as face_image_surf; isl GFX4_3D layout).
 */
static uint32_t
blit_source_surface(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                    enum isl_format format, uint32_t level, uint32_t layer,
                    uint32_t z)
{
   if (image->vk.image_type != VK_IMAGE_TYPE_3D)
      return copy_source_surface(cmd, image, format, level, layer);

   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   struct isl_surf slice;
   uint64_t offset_B;
   uint32_t x_sa, y_sa;
   isl_surf_get_image_surf(isl_dev, &image->surf, level, 0, z, &slice,
                           &offset_B, &x_sa, &y_sa, NULL);
   if ((x_sa != 0 || y_sa != 0) && slice.tiling == ISL_TILING_LINEAR) {
      refuse(cmd, "blitting from a slice of a linear 3D image");
      return 0;
   }
   uint32_t ss_off;
   void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                          isl_dev->ss.align, &ss_off);
   if (ss == NULL)
      return 0;
   const struct isl_view view = {
      .format = format,
      .base_level = 0,
      .levels = 1,
      .base_array_layer = 0,
      .array_len = 1,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = ISL_SURF_USAGE_TEXTURE_BIT,
   };
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = &slice,
                       .view = &view,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return ss_off;
}

/* @src_vk / @dst_vk: the formats the images are sampled and rendered as
 * (raw same-size UINT formats for copies).
 */
static void
blit_image(struct g4vk_cmd_buffer *cmd, struct g4vk_image *src,
           VkFormat src_vk, struct g4vk_image *dst, VkFormat dst_vk,
           const VkImageBlit2 *region, VkFilter filter)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const VkImageSubresourceLayers *ssub = &region->srcSubresource;
   const VkImageSubresourceLayers *dsub = &region->dstSubresource;

   if (ssub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       dsub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT) {
      /* No depth/stencil format has BLIT_DST (g4vk_formats.c). */
      refuse(cmd, "a depth/stencil blit");
      return;
   }
   if (src->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT) {
      refuse(cmd, "a multisampled blit");
      return;
   }
   const enum isl_format src_fmt = g4vk_get_surface_format(src_vk);
   const enum isl_format dst_fmt = g4vk_get_surface_format(dst_vk);
   if (src_fmt == ISL_FORMAT_UNSUPPORTED || dst_fmt == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "blits of this format");
      return;
   }
   const enum g4vk_blit_kind kind =
      vk_format_is_sint(dst_vk) ? G4VK_BLIT_SINT :
      vk_format_is_uint(dst_vk) ? G4VK_BLIT_UINT : G4VK_BLIT_FLOAT;

   const VkOffset3D *so = region->srcOffsets, *dof = region->dstOffsets;
   const VkExtent3D sext = vk_image_mip_level_extent(&src->vk, ssub->mipLevel);
   const VkExtent3D dext = vk_image_mip_level_extent(&dst->vk, dsub->mipLevel);

   /* The destination box, in pixels; the source coordinate of a pixel
    * centre is a linear function of it, which can mirror.
    */
   const int32_t dx0 = MIN2(dof[0].x, dof[1].x), dx1 = MAX2(dof[0].x, dof[1].x);
   const int32_t dy0 = MIN2(dof[0].y, dof[1].y), dy1 = MAX2(dof[0].y, dof[1].y);
   const int32_t dz0 = MIN2(dof[0].z, dof[1].z), dz1 = MAX2(dof[0].z, dof[1].z);
   if (dx1 <= dx0 || dy1 <= dy0)
      return;
   const float sx = (float)(so[1].x - so[0].x) / (float)(dof[1].x - dof[0].x);
   const float sy = (float)(so[1].y - so[0].y) / (float)(dof[1].y - dof[0].y);
   const float push_f[4] = {
      sx / sext.width, sy / sext.height,
      (so[0].x - dof[0].x * sx) / sext.width,
      (so[0].y - dof[0].y * sy) / sext.height,
   };

   const bool src_3d = src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_3d = dst->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t count = dst_3d ? (uint32_t)(dz1 - dz0) :
      vk_image_subresource_layer_count(&dst->vk, dsub);
   const float sz = dst_3d && dof[1].z != dof[0].z ?
      (float)(so[1].z - so[0].z) / (float)(dof[1].z - dof[0].z) : 0.0f;

   /* Earlier transfers and rendering reach memory first, and the texture
    * cache is invalidated (barrier sequence, genX_cmd_buffer.c).
    */
   genX(cmd_buffer_emit_barrier)(cmd);

   for (uint32_t i = 0; i < count && !vk_command_buffer_has_error(&cmd->vk);
        i++) {
      uint32_t src_layer = 0, src_z = 0, src_z2 = 0, dst_layer = 0;
      float weight = 0.0f;
      bool two = false;
      if (dst_3d) {
         const int32_t z = dz0 + (int32_t)i;
         dst_layer = z;
         const float szf = so[0].z + (z + 0.5f - dof[0].z) * sz;
         if (src_3d && filter == VK_FILTER_LINEAR && kind == G4VK_BLIT_FLOAT) {
            /* Linear in Z: the two slices around the centre. */
            const float t = szf - 0.5f;
            const int32_t z0 = (int32_t)floorf(t);
            weight = t - z0;
            src_z = CLAMP(z0, 0, (int32_t)sext.depth - 1);
            src_z2 = CLAMP(z0 + 1, 0, (int32_t)sext.depth - 1);
            two = true;
         } else {
            /* Nearest source slice of this slice's centre. */
            src_z = CLAMP((int32_t)floorf(szf), 0, (int32_t)sext.depth - 1);
         }
      } else {
         dst_layer = dsub->baseArrayLayer + i;
      }
      if (!dst_3d && src_3d) {
         src_z = CLAMP(so[0].z + (int32_t)i, 0, (int32_t)sext.depth - 1);
      } else if (!src_3d) {
         src_layer = ssub->baseArrayLayer + (dst_3d ? 0 : i);
      }

      if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
         return;
      const uint32_t ss = blit_source_surface(cmd, src, src_fmt,
                                              ssub->mipLevel, src_layer,
                                              src_z);
      if (ss == 0)
         return;
      const uint32_t ss2 = two ?
         blit_source_surface(cmd, src, src_fmt, ssub->mipLevel, 0, src_z2) :
         0;
      if (two && ss2 == 0)
         return;

      const struct g4vk_rendering r = {
         .active = true,
         .area = { { 0, 0 }, { dext.width, dext.height } },
         .width = dext.width,
         .height = dext.height,
         .color_count = 1,
         .color = { {
            .image = dst, .format = dst_vk,
            .level = dsub->mipLevel, .layer = dst_layer,
         } },
      };
      struct meta_save save;
      meta_begin(cmd, &save, &r);

      uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = { 0 };
      memcpy(push32, push_f, sizeof(push_f));
      push32[4] = fui(weight);
      const struct g4vk_descriptor_state no_desc = { 0 };
      const uint8_t *fswz = g4vk_format_swizzle(src_vk);
      const uint16_t key_swz = fswz == NULL ? 0 :
         0x8000 | fswz[0] | fswz[1] << 3 | fswz[2] << 6 | fswz[3] << 9;
      struct draw_state ds = {
         .internal_swizzle = key_swz,
         .fs = two ? device->copy.blit_3d_fs : device->copy.blit_fs[kind],
         .internal_tex_ss2 = ss2,
         .rt_count = 1,
         .rt_src = { 0 },
         .write_mask = { 0xf },
         .push = (const uint8_t *)push32,
         .desc = &no_desc,
         .internal_tex_ss = ss,
         .internal_linear = filter == VK_FILTER_LINEAR,
      };
      const VkRect2D rect = {
         { dx0, dy0 }, { (uint32_t)(dx1 - dx0), (uint32_t)(dy1 - dy0) },
      };
      emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);
      meta_end(cmd, &save);
   }

   /* Render cache to memory for what reads the destination next. */
   g4vk_emit_mi_flush(cmd, false);
}

void
genX(cmd_buffer_blit_image)(struct g4vk_cmd_buffer *cmd,
                            struct g4vk_image *src, struct g4vk_image *dst,
                            const VkImageBlit2 *region, VkFilter filter)
{
   blit_image(cmd, src, src->vk.format, dst, dst->vk.format, region, filter);
}

/* A same-size UINT format of @bpb bits for draw-based raw copies. */
static VkFormat
raw_copy_format(uint32_t bpb)
{
   switch (bpb) {
   case 8:   return VK_FORMAT_R8_UINT;
   case 16:  return VK_FORMAT_R16_UINT;
   case 32:  return VK_FORMAT_R32_UINT;
   case 64:  return VK_FORMAT_R32G32_UINT;
   case 128: return VK_FORMAT_R32G32B32A32_UINT;
   default:  return VK_FORMAT_UNDEFINED;
   }
}

bool
genX(cmd_buffer_copy_image_draw)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_image *src,
                                 struct g4vk_image *dst,
                                 const VkImageCopy2 *region)
{
   const struct isl_format_layout *sl = isl_format_get_layout(src->surf.format);
   const struct isl_format_layout *dl = isl_format_get_layout(dst->surf.format);
   const VkFormat raw = raw_copy_format(sl->bpb);
   if (sl->bw != 1 || sl->bh != 1 || dl->bw != 1 || dl->bh != 1 ||
       sl->bpb != dl->bpb || raw == VK_FORMAT_UNDEFINED)
      return false;

   const VkExtent3D e = region->extent;
   const bool src_3d = src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_3d = dst->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t slices = src_3d || dst_3d ? e.depth :
      vk_image_subresource_layer_count(&src->vk, &region->srcSubresource);
   /* One 1:1 nearest blit per slice (copies may pair 2D layers with 3D
    * slices, which a single blit region cannot).
    */
   for (uint32_t i = 0; i < slices; i++) {
      VkImageBlit2 b = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
         .srcSubresource = region->srcSubresource,
         .dstSubresource = region->dstSubresource,
      };
      b.srcSubresource.layerCount = 1;
      b.dstSubresource.layerCount = 1;
      const int32_t sz = src_3d ? region->srcOffset.z + i : 0;
      const int32_t dz = dst_3d ? region->dstOffset.z + i : 0;
      if (!src_3d)
         b.srcSubresource.baseArrayLayer += i;
      if (!dst_3d)
         b.dstSubresource.baseArrayLayer += i;
      b.srcOffsets[0] = (VkOffset3D) { region->srcOffset.x,
                                       region->srcOffset.y, sz };
      b.srcOffsets[1] = (VkOffset3D) { region->srcOffset.x + e.width,
                                       region->srcOffset.y + e.height,
                                       sz + 1 };
      b.dstOffsets[0] = (VkOffset3D) { region->dstOffset.x,
                                       region->dstOffset.y, dz };
      b.dstOffsets[1] = (VkOffset3D) { region->dstOffset.x + e.width,
                                       region->dstOffset.y + e.height,
                                       dz + 1 };
      blit_image(cmd, src, raw, dst, raw, &b, VK_FILTER_NEAREST);
      if (vk_command_buffer_has_error(&cmd->vk))
         break;
   }
   return true;
}
