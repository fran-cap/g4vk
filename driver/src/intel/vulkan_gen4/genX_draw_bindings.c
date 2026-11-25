/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * The bindings of a draw: render-target SURFACE_STATEs, the VS and FS
 * binding tables with the SURFACE_STATEs of their descriptors (sampled
 * images, texel buffers, UBOs and storage buffers read as UBOs) and the
 * SAMPLER_STATE arrays with their border colours.
 */

#include "genX_draw.h"

/* Sampler comparison: Vulkan returns 1 if ref <op> texel, the hardware 0
 * if texel <op> ref (crocus translate_shadow_func).
 */
static uint32_t
translate_shadow_func(VkCompareOp op)
{
   static const uint32_t map[] = {
      [VK_COMPARE_OP_NEVER]            = PREFILTEROP_ALWAYS,
      [VK_COMPARE_OP_LESS]             = PREFILTEROP_LEQUAL,
      [VK_COMPARE_OP_EQUAL]            = PREFILTEROP_NOTEQUAL,
      [VK_COMPARE_OP_LESS_OR_EQUAL]    = PREFILTEROP_LESS,
      [VK_COMPARE_OP_GREATER]          = PREFILTEROP_GEQUAL,
      [VK_COMPARE_OP_NOT_EQUAL]        = PREFILTEROP_EQUAL,
      [VK_COMPARE_OP_GREATER_OR_EQUAL] = PREFILTEROP_GREATER,
      [VK_COMPARE_OP_ALWAYS]           = PREFILTEROP_NEVER,
   };
   return op < ARRAY_SIZE(map) ? map[op] : PREFILTEROP_NEVER;
}

static uint32_t
translate_wrap(VkSamplerAddressMode mode)
{
   switch (mode) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:               return TCM_WRAP;
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:      return TCM_MIRROR;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:        return TCM_CLAMP;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:      return TCM_CLAMP_BORDER;
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return TCM_MIRROR_ONCE;
   default:                                           return TCM_WRAP;
   }
}

/* SURFACE_STATE for a sampled image view.  NULL view: a null surface.
 * @input_attachment: only the view's first level and its base layer plus
 * the multiview view being drawn.
 */
static bool
fill_texture_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                     const struct g4vk_image_view *view,
                     bool input_attachment)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   if (view == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }

   struct g4vk_image *image = container_of(view->vk.image, struct g4vk_image, vk);
   const enum isl_format format =
      g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
   if (format == ISL_FORMAT_UNSUPPORTED || image->bo == NULL) {
      refuse(cmd, "sampling this image view");
      return false;
   }

   /* An uncompressed (block-texel) view of a block-compressed image: one
    * texel per block of the stored blocks (the block store of BC6H/BC7),
    * as a single-image surface in the view format at the level's tile and
    * X/Y Offset (isl_surf_get_uncompressed_surf; dEQP-VK.api.
    * copy_and_blit.reinterpret.2d.copy_bc*_sample_*).  One level and layer
    * per view; SURFACE_STATE X/Y offsets need a tiled surface and 4/2-texel
    * alignment.
    */
   if (vk_format_is_block_compressed(image->vk.format) &&
       !vk_format_is_block_compressed(view->vk.view_format)) {
      struct g4vk_image phys;
      g4vk_image_physical_alias(image, &phys);
      const bool is_3d_view = image->vk.image_type == VK_IMAGE_TYPE_3D;
      struct isl_view bview = {
         .format = format,
         .base_level = view->vk.base_mip_level,
         .levels = 1,
         .base_array_layer = is_3d_view ? 0 : view->vk.base_array_layer,
         .array_len = 1,
         .swizzle = ISL_SWIZZLE_IDENTITY,
         .usage = ISL_SURF_USAGE_TEXTURE_BIT,
      };
      struct isl_surf usurf;
      struct isl_view uview;
      uint64_t uoff = 0;
      uint32_t ux = 0, uy = 0;
      if (view->vk.level_count != 1 || view->vk.layer_count != 1 ||
          is_3d_view || input_attachment ||
          isl_format_get_layout(format)->bpb !=
             isl_format_get_layout(phys.surf.format)->bpb ||
          !isl_surf_get_uncompressed_surf(isl_dev, &phys.surf, &bview, &usurf,
                                          &uview, &uoff, &ux, &uy) ||
          ((ux != 0 || uy != 0) &&
           (usurf.tiling == ISL_TILING_LINEAR || ux % 4 != 0 || uy % 2 != 0))) {
         refuse(cmd, "this uncompressed view of a block-compressed image in "
                     "a vertex or fragment shader");
         return false;
      }
      const uint64_t address =
         g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                               phys.bo, phys.offset + uoff, false);
      isl_surf_fill_state(isl_dev, ss, .surf = &usurf, .view = &uview,
                          .address = address, .x_offset_sa = ux,
                          .y_offset_sa = uy, .mocs = 0);
      return true;
   }

   isl_surf_usage_flags_t usage = ISL_SURF_USAGE_TEXTURE_BIT;
   if (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
       view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
      /* docs/research/07 D8: Gen4 cube maps are a 6-deep 3D-like layout
       * and MinimumArrayElement does not work for them.  Surface Min LOD
       * (a base mip level) selects the right level, but linear filtering
       * across the cube edges then uses a much smaller level's texel grid
       * (dEQP-VK.texture.mipmap.cubemap.base_level.linear_*).  Moving the
       * base level to SAMPLER_STATE (Base Mip Level, Min/Max LOD + base,
       * surface from level 0) is no substitute: measured, magnified pixels
       * then sample level 0.
       */
      if (cube_view_as_array(view)) {
         /* A 2D array: see cube_view_as_array. */
      } else if (view->vk.base_array_layer != 0 || view->vk.layer_count != 6) {
         refuse(cmd, "a cube view of part of a 6-layer cube-compatible image");
         return false;
      } else {
         usage |= ISL_SURF_USAGE_CUBE_BIT;
      }
   }

   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   struct isl_view iview = {
      .format = format,
      .base_level = view->vk.base_mip_level,
      .levels = view->vk.level_count,
      .base_array_layer = is_3d ? 0 : view->vk.base_array_layer,
      .array_len = is_3d ? image->vk.extent.depth : view->vk.layer_count,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = usage,
   };
   if (input_attachment) {
      const struct g4vk_rendering *r = &cmd->state.rendering;
      iview.levels = 1;
      iview.base_array_layer += r->view_mask ? r->layer_offset : 0;
      iview.array_len = 1;
   }
   /* A non-cube view of a cube-layout image (face_image_surf): one face at
    * one level is a single-image surface with X/Y Offset ([DevCTG+], tiled
    * surfaces only).
    */
   struct isl_surf face;
   uint64_t offset_B = 0;
   uint32_t x_sa = 0, y_sa = 0;
   bool is_face = false;
   if (!(usage & ISL_SURF_USAGE_CUBE_BIT)) {
      is_face = face_image_surf(isl_dev, image, iview.base_level,
                                iview.base_array_layer, &face, &offset_B,
                                &x_sa, &y_sa);
      if (is_face && (iview.levels != 1 || iview.array_len != 1 ||
                      ((x_sa != 0 || y_sa != 0) &&
                       face.tiling == ISL_TILING_LINEAR))) {
         refuse(cmd, "this non-cube view of a cube-compatible image");
         return false;
      }
      if (is_face) {
         iview.base_level = 0;
         iview.base_array_layer = 0;
      }
   }
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &iview,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return true;
}

/* SURFACE_STATE for a uniform texel buffer view (NULL: a null surface,
 * whose ld returns zero).
 */
static bool
fill_texel_buffer_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                          const struct g4vk_buffer_view *view)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   if (view == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }
   const struct g4vk_buffer *buffer =
      container_of(view->vk.buffer, struct g4vk_buffer, vk);
   const enum isl_format format = g4vk_get_surface_format(view->vk.format);
   if (buffer->bo == NULL || format == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "this texel buffer view");
      return false;
   }
   const uint32_t stride = isl_format_get_layout(format)->bpb / 8;
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            buffer->bo, buffer->offset + view->vk.offset,
                            false);
   isl_buffer_fill_state(isl_dev, ss,
                         .address = address,
                         .size_B = (uint64_t)view->vk.elements * stride,
                         .format = format,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = stride,
                         .mocs = 0);
   return true;
}

/* SURFACE_STATE for a UBO, or a storage buffer read as one: an
 * R32G32B32A32_FLOAT buffer with stride 1, as crocus emit_ubo_buffer() (elk
 * pull-constant loads address it in bytes; the sampler ld of the FS and the
 * data-port read of the VS return the bits unchanged, see g4vk_nir_lower.c).
 * *size: the bytes the shader may read (OpArrayLength).
 */
static bool
fill_ubo_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                 const struct g4vk_descriptor *d,
                 const struct g4vk_descriptor_set_binding_layout *bl,
                 const struct g4vk_bind_entry *e,
                 const struct g4vk_descriptor_state *desc, uint32_t *size)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_buffer *buffer = d->buffer.buffer;

   *size = 0;
   if (buffer == NULL || buffer->bo == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }

   uint64_t offset = d->buffer.offset;
   if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
       bl->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
      const uint32_t dyn = bl->dynamic_index + e->element;
      if (dyn >= G4VK_MAX_DYNAMIC_BUFFERS) {
         refuse(cmd, "too many dynamic buffers in one set");
         return false;
      }
      offset += desc->dynamic_offsets[e->set][dyn];
   }
   uint64_t range = vk_buffer_range(&buffer->vk, d->buffer.offset,
                                    d->buffer.range);
   range = MIN2(range, buffer->vk.size > offset ? buffer->vk.size - offset : 0);
   if (range == 0) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }
   *size = (uint32_t)MIN2(range, UINT32_MAX);

   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            buffer->bo, buffer->offset + offset, false);
   isl_buffer_fill_state(isl_dev, ss,
                         .address = address,
                         .size_B = range,
                         .format = ISL_FORMAT_R32G32B32A32_FLOAT,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = 1,
                         .mocs = 0);
   return true;
}

/* Builds the binding table of one stage: [RT 0 (FS only)] + the shader's
 * surfaces.  @rt_ss is the render-target surface state offset (FS).
 */
static bool
emit_binding_table(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                   const struct g4vk_shader *shader, const uint32_t *rt_ss,
                   uint32_t *bt_off, uint32_t *entries, uint32_t *sizes)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_bind_map *map = &shader->bind;
   const uint32_t count = map->surface_start + map->surface_count;

   *entries = count;
   *bt_off = 0;
   if (count == 0)
      return true;

   uint32_t *bt = g4vk_cmd_buffer_state_alloc(cmd, count * 4, 32, bt_off);
   if (bt == NULL)
      return false;
   /* FS: the render-target slots (surface_start of them). */
   for (uint32_t i = 0; rt_ss != NULL && i < map->surface_start; i++)
      bt[i] = rt_ss[i];

   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (ds->internal_tex_ss != 0) {
         bt[map->surface_start + i] = i == 1 && ds->internal_tex_ss2 ?
                                      ds->internal_tex_ss2 :
                                      ds->internal_tex_ss;
         continue;
      }
      const struct g4vk_descriptor_set_binding_layout *bl;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, e, &bl);
      if (d == NULL)
         return false;

      uint32_t ss_off;
      void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                             isl_dev->ss.align, &ss_off);
      if (ss == NULL)
         return false;
      g4vk_stat_cmd(cmd, surface_states, 1);

      bool ok;
      if (e->kind == G4VK_BIND_TEXTURE ||
          e->kind == G4VK_BIND_INPUT_ATTACHMENT)
         ok = fill_texture_surface(cmd, ss, d->image.image_view,
                                   e->kind == G4VK_BIND_INPUT_ATTACHMENT);
      else if (e->kind == G4VK_BIND_TEXEL_BUFFER) {
         ok = fill_texel_buffer_surface(cmd, ss, d->buffer_view);
         sizes[i] = d->buffer_view != NULL ? d->buffer_view->vk.elements : 0;
      }
      else
         ok = fill_ubo_surface(cmd, ss, d, bl, e, ds->desc, &sizes[i]);
      if (!ok)
         return false;
      bt[map->surface_start + i] = ss_off;
   }
   return true;
}

/* SAMPLER_STATE array of one stage, each with its border colour
 * (crocus_upload_sampler_state, GFX_VER < 6 branch).
 */
static bool
emit_samplers(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              const struct g4vk_shader *shader, uint32_t *off)
{
   const struct g4vk_bind_map *map = &shader->bind;
   *off = 0;
   if (map->sampler_count == 0)
      return true;

   /* Cube views sampled as 2D arrays (cube_view_as_array) need CLAMP, not
    * the CUBE address mode; a shader with one uses CLAMP for all its cube
    * samplers (the sampler and texture of a lookup are not paired here).
    */
   bool cube_as_array = false;
   if ((map->flags & G4VK_SHADER_TEX_EMU) && ds->internal_tex_ss == 0) {
      for (uint32_t i = 0; i < map->surface_count; i++) {
         if (map->surfaces[i].kind != G4VK_BIND_TEXTURE)
            continue;
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->surfaces[i], NULL);
         if (d != NULL && d->image.image_view != NULL &&
             cube_view_as_array(d->image.image_view))
            cube_as_array = true;
      }
   }

   struct {
      uint32_t bc_off;
      const struct g4vk_sampler *s;
   } samplers[G4VK_MAX_STAGE_SAMPLERS];

   /* Internal copies only fetch texels (txf); any valid sampler does. */
   static const struct g4vk_sampler internal_sampler = {
      .vk = {
         .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      },
      .mag_filter = VK_FILTER_NEAREST,
      .min_filter = VK_FILTER_NEAREST,
   };

   /* Blits with VK_FILTER_LINEAR. */
   static const struct g4vk_sampler internal_linear_sampler = {
      .vk = {
         .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      },
      .mag_filter = VK_FILTER_LINEAR,
      .min_filter = VK_FILTER_LINEAR,
   };

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_sampler *sampler = ds->internal_linear ?
         &internal_linear_sampler : &internal_sampler;
      if (ds->internal_tex_ss == 0 &&
          map->samplers[i].set != G4VK_BIND_SET_INTERNAL) {
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
         if (d == NULL)
            return false;
         sampler = d->image.sampler;
      }
      samplers[i].s = sampler;
      /* Unnormalized coordinates are divided by the size in the shader
       * (texture_key, g4vk_shader.c apply_unnormalized).
       */

      /* G45 border colour: four floats; integer surfaces return the bits
       * as they are (measured: INT_OPAQUE_WHITE as 1.0f read back
       * 0x3f800000), so integer border colours are stored as raw bits.
       */
      float border[4] = { 0, 0, 0, 0 };
      if (sampler != NULL) {
         const VkClearColorValue *bc = &sampler->vk.border_color_value;
         const bool is_int =
            sampler->vk.border_color == VK_BORDER_COLOR_INT_TRANSPARENT_BLACK ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_OPAQUE_BLACK ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_OPAQUE_WHITE ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_CUSTOM_EXT;
         for (uint32_t c = 0; c < 4; c++)
            border[c] = is_int ? uif(bc->uint32[c]) : bc->float32[c];
      }
      g4vk_state(cmd, GENX(SAMPLER_BORDER_COLOR_STATE), 32,
                 &samplers[i].bc_off, bcs) {
         bcs.BorderColorRed = border[0];
         bcs.BorderColorGreen = border[1];
         bcs.BorderColorBlue = border[2];
         bcs.BorderColorAlpha = border[3];
      }
   }

   uint32_t *dw = g4vk_cmd_buffer_state_alloc(
      cmd, map->sampler_count * GENX(SAMPLER_STATE_length) * 4, 32, off);
   if (dw == NULL)
      return false;
   g4vk_stat_cmd(cmd, sampler_states, map->sampler_count);

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_sampler *s = samplers[i].s;
      g4vk_pack(cmd, GENX(SAMPLER_STATE),
                dw + i * GENX(SAMPLER_STATE_length), samp) {
         samp.BorderColorPointer = g4vk_state_addr(cmd, samplers[i].bc_off);
         if (s == NULL) {
            samp.SamplerDisable = true;
            continue;
         }
         const bool min_linear = s->min_filter == VK_FILTER_LINEAR;
         const bool mag_linear = s->mag_filter == VK_FILTER_LINEAR;
         samp.MinModeFilter = min_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
         samp.MagModeFilter = mag_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
         samp.MaximumAnisotropy = RATIO21;
         if (s->anisotropy_enable && s->max_anisotropy >= 2.0f) {
            /* crocus_upload_sampler_state(). */
            if (min_linear)
               samp.MinModeFilter = MAPFILTER_ANISOTROPIC;
            if (mag_linear)
               samp.MagModeFilter = MAPFILTER_ANISOTROPIC;
            samp.MaximumAnisotropy =
               MIN2(((uint32_t)s->max_anisotropy - 2) / 2, RATIO161);
         }
         samp.MipModeFilter =
            s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? MIPFILTER_LINEAR
                                                            : MIPFILTER_NEAREST;
         samp.TCXAddressControlMode = translate_wrap(s->vk.address_mode_u);
         samp.TCYAddressControlMode = translate_wrap(s->vk.address_mode_v);
         samp.TCZAddressControlMode = translate_wrap(s->vk.address_mode_w);
         const uint32_t used = map->samplers[i].flags;
         if (used & G4VK_SAMPLER_USED_CUBE) {
            /* Vulkan cube sampling is seamless and ignores the address
             * modes; before Haswell only CUBE and CLAMP are valid for cube
             * maps, the same on all three coordinates (crocus
             * SAMP_CUBE_CUBE / SAMP_CUBE_CLAMP).  Measured on G45: REPEAT
             * on a cube hangs, and so does CUBE with a shadow compare
             * (artifacts/m5a/hangs/shadow-cube-d24s8), so compare samplers
             * use CLAMP: no filtering across faces for those.
             */
            const uint32_t mode = s->compare_enable || cube_as_array ?
                                  TCM_CLAMP : TCM_CUBE;
            samp.TCXAddressControlMode = mode;
            samp.TCYAddressControlMode = mode;
            samp.TCZAddressControlMode = mode;
         } else if (s->vk.address_mode_w ==
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER &&
                    s->vk.address_mode_u !=
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER &&
                    s->vk.address_mode_v !=
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
            /* Measured on G45: a 3D lookup with only R clamping to the
             * border returns wrong texels for 14 of 30 formats
             * (dEQP-VK.pipeline.monolithic.sampler.view_type.3d.*
             * clamp_to_border with U/V not border).  R clamps to the edge
             * and the shader blends the border in (g4vk_nir_tex.c); 2D
             * lookups ignore R.
             */
            samp.TCZAddressControlMode = TCM_CLAMP;
         } else if (used & G4VK_SAMPLER_USED_1D) {
            /* crocus SAMP_T_WRAP: T of a 1D texture wraps, so that no
             * border texels float in.
             */
            samp.TCYAddressControlMode = TCM_WRAP;
         }
         if (min_linear) {
            samp.UAddressMinFilterRoundingEnable = true;
            samp.VAddressMinFilterRoundingEnable = true;
            samp.RAddressMinFilterRoundingEnable = true;
         }
         if (mag_linear) {
            samp.UAddressMagFilterRoundingEnable = true;
            samp.VAddressMagFilterRoundingEnable = true;
            samp.RAddressMagFilterRoundingEnable = true;
         }
         if (s->compare_enable)
            samp.ShadowFunction = translate_shadow_func(s->compare_op);
         samp.LODPreClampEnable = true;
         samp.MinLOD = CLAMP(s->min_lod, 0.0f, 13.0f);
         samp.MaxLOD = CLAMP(s->max_lod, 0.0f, 13.0f);
         samp.TextureLODBias = CLAMP(s->mip_lod_bias, -16.0f, 15.0f);
      }
   }
   return true;
}

/* SURFACE_STATE Color Buffer Component Write Disables: A = 8, R = 4,
 * G = 2, B = 1 (gen45.xml WRITEDISABLE_*, crocus_state.c), not the
 * VkColorComponentFlags order.
 */
static uint32_t
write_disables(VkColorComponentFlags mask)
{
   return (mask & VK_COLOR_COMPONENT_R_BIT ? 0 : 0x4) |
          (mask & VK_COLOR_COMPONENT_G_BIT ? 0 : 0x2) |
          (mask & VK_COLOR_COMPONENT_B_BIT ? 0 : 0x1) |
          (mask & VK_COLOR_COMPONENT_A_BIT ? 0 : 0x8);
}

/* Render-target SURFACE_STATEs of FS binding-table slots 0 .. @count-1
 * (null surfaces where nothing is rendered to).
 */
static bool
emit_rt_surfaces(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                 uint32_t count, bool dual_src, uint32_t *ss_off)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   uint32_t null_ss = 0;
   for (uint32_t i = 0; i < count; i++) {
      const struct g4vk_attachment *rt =
         i < ds->rt_count && ds->rt_src[i] >= 0 &&
         r->color[ds->rt_src[i]].image != NULL ? &r->color[ds->rt_src[i]]
                                               : NULL;
      if (rt == NULL && null_ss != 0) {
         ss_off[i] = null_ss;
         continue;
      }

      void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                             isl_dev->ss.align, &ss_off[i]);
      if (ss == NULL)
         return false;
      g4vk_stat_cmd(cmd, surface_states, 1);

      if (rt == NULL) {
         /* With a depth buffer: its level-0 size, LOD and Minimum Array
          * Element, as crocus emit_null_fb_surface().  A null render
          * target at array element 0 with depth at a later layer hangs
          * G45 in a depth-only draw (measured; artifacts/m5a/hangs).
          */
         const struct g4vk_image *dsi = r->ds.image;
         struct isl_surf face;
         uint64_t face_off;
         uint32_t fx, fy;
         if (dsi != NULL &&
             face_image_surf(isl_dev, dsi, r->ds.level,
                             r->ds.layer + r->layer_offset, &face,
                             &face_off, &fx, &fy)) {
            /* Depth on a cube face: a single-image 2D depth buffer (grown
             * by the drawing rectangle origin, if any).
             */
            isl_null_fill_state(isl_dev, ss,
                                .size = isl_extent3d(
                                   face.logical_level0_px.width + r->origin_x,
                                   face.logical_level0_px.height + r->origin_y,
                                   1));
         } else {
            isl_null_fill_state(isl_dev, ss,
                                .size = dsi ?
                                   isl_extent3d(
                                      dsi->surf.logical_level0_px.width,
                                      dsi->surf.logical_level0_px.height, 1) :
                                   isl_extent3d(MAX2(r->width, 1) *
                                                g4vk_rendering_scale(r),
                                                MAX2(r->height, 1) *
                                                g4vk_rendering_scale(r), 1),
                                .levels = dsi ? r->ds.level : 0,
                                .minimum_array_element = dsi ?
                                   r->ds.layer + r->layer_offset : 0);
         }
         null_ss = ss_off[i];
         continue;
      }

      struct g4vk_image *image = rt->image;
      const enum isl_format format = g4vk_get_surface_format(rt->format);
      struct isl_view view = {
         .format = format,
         .base_level = rt->level,
         .levels = 1,
         .base_array_layer = rt->layer + r->layer_offset,
         .array_len = 1,
         .swizzle = ISL_SWIZZLE_IDENTITY,
         .usage = ISL_SURF_USAGE_RENDER_TARGET_BIT,
      };
      struct isl_surf face;
      uint64_t offset_B = 0;
      uint32_t x_sa = 0, y_sa = 0;
      const bool is_face = face_image_surf(isl_dev, image, view.base_level,
                                           view.base_array_layer, &face,
                                           &offset_B, &x_sa, &y_sa);
      if (is_face) {
         /* SURFACE_STATE X/Y Offset: tiled surfaces only (isl). */
         if ((x_sa != 0 || y_sa != 0) && face.tiling == ISL_TILING_LINEAR) {
            refuse(cmd, "rendering to a face of a linear cube image");
            return false;
         }
         view.base_level = 0;
         view.base_array_layer = 0;
      }
      const uint64_t address =
         g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                               image->bo, image->offset + offset_B, true);
      /* The colour write mask and blend enable live in SURFACE_STATE on
       * Gen4.  Integer formats are never blended (Vulkan ignores blending
       * for them); a logic op replaces blending.
       */
      /* A dual-source FS always blends RT 0 (see dummy_blend). */
      const bool blend = (ds->blend_enable[i] || (dual_src && i == 0)) &&
                         !ds->logic_op_enable &&
                         !isl_format_has_int_channel(format);
      /* Logic ops hang or misrender on anything but UNORM (G45 PRM Vol. 2
       * 9.1.11); the feature is not claimed, internal use only.
       */
      if (ds->logic_op_enable &&
          (isl_format_get_layout(format)->channels.r.type != ISL_UNORM ||
           isl_format_is_srgb(format))) {
         refuse(cmd, "logic ops on non-UNORM render targets");
         return false;
      }
      isl_surf_fill_state(isl_dev, ss,
                          .surf = is_face ? &face : &image->surf,
                          .view = &view,
                          .address = address,
                          .mocs = 0,
                          .x_offset_sa = x_sa,
                          .y_offset_sa = y_sa,
                          .write_disables = write_disables(ds->write_mask[i]),
                          .blend_enable = blend);
   }
   return true;
}

bool
genX(draw_emit_bindings)(struct g4vk_cmd_buffer *cmd,
                         const struct draw_state *ds,
                         const struct draw_programs *p,
                         struct draw_bindings *out)
{
   uint32_t rt_ss[G4VK_MAX_RTS];
   assert(ds->fs->bind.surface_start <= G4VK_MAX_RTS);
   if (!emit_rt_surfaces(cmd, ds, ds->fs->bind.surface_start,
                         p->fs_pd->dual_src_blend, rt_ss))
      return false;
   memset(out->vs_sizes, 0, sizeof(out->vs_sizes));
   memset(out->fs_sizes, 0, sizeof(out->fs_sizes));
   return emit_binding_table(cmd, ds, ds->vs, NULL, &out->vs_bt,
                             &out->vs_bt_count, out->vs_sizes) &&
          emit_binding_table(cmd, ds, ds->fs, rt_ss, &out->fs_bt,
                             &out->fs_bt_count, out->fs_sizes) &&
          emit_samplers(cmd, ds, ds->vs, &out->vs_samp) &&
          emit_samplers(cmd, ds, ds->fs, &out->fs_samp);
}
