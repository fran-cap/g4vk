/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * The programs of a draw: the state-dependent parts of the VS and FS
 * variant keys (texture swizzles and emulation bits, depth/stencil, render
 * targets, multisampling) and the CLIP and SF kernel keys, looked up or
 * compiled through g4vk_shader.c, unless the draw's signature equals the
 * previous draw's (struct g4vk_prog_sig).
 */

#include "genX_draw.h"

static uint16_t
swizzle_channel(VkComponentSwizzle s, uint32_t identity)
{
   switch (s) {
   case VK_COMPONENT_SWIZZLE_R:    return 0;
   case VK_COMPONENT_SWIZZLE_G:    return 1;
   case VK_COMPONENT_SWIZZLE_B:    return 2;
   case VK_COMPONENT_SWIZZLE_A:    return 3;
   case VK_COMPONENT_SWIZZLE_ZERO: return 4;
   case VK_COMPONENT_SWIZZLE_ONE:  return 5;
   default:                        return identity;
   }
}

/* Key swizzle of a sampled view (encoding: g4vk_shader.c
 * apply_view_swizzles).  Gen4 SURFACE_STATE has no channel select, so the
 * view's component mapping is applied in the shader.  docs/research/07
 * D3(c): `ld` returns alpha 0 for 8-bit formats without alpha, so alpha
 * reads of formats without an alpha channel are forced to one.
 */
static uint16_t
view_key_swizzle(const struct g4vk_image_view *view, enum isl_format format)
{
   uint16_t ch[4] = {
      swizzle_channel(view->vk.swizzle.r, 0),
      swizzle_channel(view->vk.swizzle.g, 1),
      swizzle_channel(view->vk.swizzle.b, 2),
      swizzle_channel(view->vk.swizzle.a, 3),
   };
   if (format == ISL_FORMAT_X24_TYPELESS_G8_UINT) {
      /* The stencil byte is the G channel of this format; Vulkan returns
       * it in R (with G = B = 0, A = 1).
       */
      static const uint16_t stencil[6] = { 1, 4, 4, 5, 4, 5 };
      for (uint32_t c = 0; c < 4; c++)
         ch[c] = stencil[ch[c]];
      return 0x8000 | ch[0] | ch[1] << 3 | ch[2] << 6 | ch[3] << 9;
   }
   const uint8_t *fswz = g4vk_format_swizzle(view->vk.view_format);
   if (fswz != NULL) {
      for (uint32_t c = 0; c < 4; c++) {
         if (ch[c] < 4)
            ch[c] = fswz[ch[c]];
      }
   }
   const struct isl_format_layout *fmtl = isl_format_get_layout(format);
   if (fmtl->channels.a.bits == 0 && !vk_format_is_depth_or_stencil(view->vk.view_format)) {
      for (uint32_t c = 0; c < 4; c++) {
         if (ch[c] == 3)
            ch[c] = 5;
      }
   }
   if (ch[0] == 0 && ch[1] == 1 && ch[2] == 2 && ch[3] == 3)
      return 0;
   return 0x8000 | ch[0] | ch[1] << 3 | ch[2] << 6 | ch[3] << 9;
}

/* Fills the swizzles of @key_tex for the textures @shader samples. */
static bool
texture_key(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
            const struct g4vk_shader *shader,
            struct elk_sampler_prog_key_data *key_tex,
            struct g4vk_tex_key *gk)
{
   const struct g4vk_bind_map *map = &shader->bind;
   /* Sampler state for the emulated texture operations (g4vk_nir_tex.c). */
   const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
   if (ds->internal_tex_ss != 0) {
      if (ds->internal_swizzle != 0 && map->surface_count > 0) {
         for (uint32_t i = 0; i < map->surface_count; i++)
            key_tex->swizzles[map->surface_start + i] = ds->internal_swizzle;
      }
      return true;
   }
   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (e->kind != G4VK_BIND_TEXTURE &&
          e->kind != G4VK_BIND_INPUT_ATTACHMENT)
         continue;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, e, NULL);
      if (d == NULL)
         return false;
      const struct g4vk_image_view *view = d->image.image_view;
      const uint32_t index = map->surface_start + i;
      const enum isl_format format = view == NULL ? ISL_FORMAT_UNSUPPORTED :
         g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
      /* (An unsupported format is refused by fill_texture_surface.) */
      if (format != ISL_FORMAT_UNSUPPORTED && index < ELK_MAX_SAMPLERS) {
         key_tex->swizzles[index] = view_key_swizzle(view, format);
         if (emu && cube_view_as_array(view))
            gk->tex[index] |= G4VK_TX_CUBE_ARRAY;
         if (isl_format_has_int_channel(format)) {
            gk->tex[index] |=
               G4VK_IB_TEX_INT | isl_format_get_num_channels(format)
                                    << G4VK_IB_TEX_CHANNELS_SHIFT;
         } else if (emu) {
            gk->tex[index] |=
               isl_format_get_num_channels(format) << G4VK_IB_TEX_CHANNELS_SHIFT;
            if (vk_format_is_depth_or_stencil(view->vk.view_format))
               gk->tex[index] |= G4VK_TX_DEPTH;
            if (vk_format_is_depth_or_stencil(view->vk.view_format) &&
                view->vk.view_format != VK_FORMAT_D32_SFLOAT &&
                view->vk.view_format != VK_FORMAT_D32_SFLOAT_S8_UINT)
               gk->tex[index] |= G4VK_TX_DEPTH_UNORM;
         }
      }
   }
   /* Samplers with unnormalized coordinates (see g4vk_shader.c). */
   for (uint32_t i = 0; i < map->sampler_count && i < 32; i++) {
      if (map->samplers[i].set == G4VK_BIND_SET_INTERNAL)
         continue;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
      if (d == NULL)
         return false;
      const struct g4vk_sampler *s = d->image.sampler;
      if (s != NULL && s->unnormalized_coordinates)
         key_tex->gather_channel_quirk_mask |= 1u << i;
      if (emu && s != NULL && i < ELK_MAX_SAMPLERS) {
         uint32_t ts = G4VK_TS_VALID |
            (s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ?
             G4VK_TS_MIP_LINEAR : 0) |
            (s->mag_filter == VK_FILTER_LINEAR ? G4VK_TS_MAG_LINEAR : 0) |
            (s->compare_enable ? (uint32_t)s->compare_op :
                                 VK_COMPARE_OP_ALWAYS) << G4VK_TS_CMP_OP_SHIFT |
            (uint32_t)s->vk.address_mode_u << G4VK_TS_WRAP_SHIFT |
            (uint32_t)s->vk.address_mode_v << (G4VK_TS_WRAP_SHIFT + 3) |
            (uint32_t)s->vk.address_mode_w << (G4VK_TS_WRAP_SHIFT + 6);
         gk->samp[i] |= ts;
         if (i < G4VK_MAX_STAGE_SAMPLERS) {
            gk->lod[i][0] = s->mip_lod_bias;
            /* Finite (measured: a min() with an infinite maxLod returned
             * the infinity in the Gen4 shader).
             */
            gk->lod[i][1] = CLAMP(s->min_lod, -1000.0f, 1000.0f);
            gk->lod[i][2] = CLAMP(s->max_lod, -1000.0f, 1000.0f);
         }
      }
      /* Border colours of integer textures are substituted in the shader:
       * the sampler's border path is undefined for UINT/SINT surfaces (the
       * G45 PRM allows only ld on them; measured, 8/16-bit and one- or
       * two-channel 32-bit integer formats return zero or other dwords of
       * the border state).
       */
      uint32_t axes = 0;
      if (s != NULL) {
         axes = (s->vk.address_mode_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) |
                (s->vk.address_mode_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 1 |
                (s->vk.address_mode_w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 2;
      }
      if (axes != 0 && i < ELK_MAX_SAMPLERS) {
         uint32_t kind;
         switch (s->vk.border_color) {
         case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
         case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
            kind = 1;
            break;
         case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
         case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
            kind = 2;
            break;
         default:   /* transparent black (custom colours are not exposed) */
            kind = 0;
            break;
         }
         gk->samp[i] |=
            G4VK_IB_SAMPLER_VALID | axes | kind << G4VK_IB_SAMPLER_KIND_SHIFT;
      }
   }
   return true;
}

static bool
get_programs(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             struct draw_programs *p)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* VS key: only the texture swizzles depend on state (no user clip
    * planes, no point-size clamp, no attribute workaround formats).
    */
   struct g4vk_vs_key vs_key;
   memset(&vs_key, 0, sizeof(vs_key));
   if (!texture_key(cmd, ds, ds->vs, &vs_key.elk.base.tex, &vs_key.tex))
      return false;
   /* Polygon mode LINE/POINT: the CLIP kernel draws the polygon edges or
    * vertices and needs an edge flag in the VUE (elk_clip_unfilled.c
    * asserts VARYING_SLOT_EDGE); the VS variant writes 1.0, every edge
    * drawn (crocus_lower_default_edgeflags, g4vk_shader.c).
    */
   const bool unfilled = ds->reduced == MESA_PRIM_TRIANGLES &&
                         ds->polygon_mode != VK_POLYGON_MODE_FILL;
   vs_key.elk.copy_edgeflag = unfilled;
   p->vs = g4vk_shader_get_vs(device, ds->vs, &vs_key);
   if (p->vs == NULL) {
      refuse(cmd, "the vertex shader does not compile");
      return false;
   }
   p->vs_pd = p->vs->prog_data;
   const struct intel_vue_map *vue_map = &p->vs_pd->base.vue_map;

   /* Depth/stencil as the hardware will do it (no test without the
    * aspect).
    */
   p->depth_test = ds->depth_test && r->has_depth;
   p->depth_write = p->depth_test && ds->depth_write;
   p->stencil_test = ds->stencil_test && r->has_stencil;
   p->stencil_write = p->stencil_test &&
                      (ds->front.write_mask || ds->back.write_mask);

   /* WM key with the state-dependent fields of crocus_populate_fs_key()
    * for Gen4.
    */
   const nir_shader *fs_nir = ds->fs->nir;
   struct g4vk_fs_key g4_key;
   memset(&g4_key, 0, sizeof(g4_key));
   struct elk_fs_prog_key fs_key;
   memset(&fs_key, 0, sizeof(fs_key));
   if (!texture_key(cmd, ds, ds->fs, &fs_key.base.tex, &g4_key.tex))
      return false;
   fs_key.input_slots_valid = vue_map->slots_valid;
   /* Render targets the FS writes and the rendering has. */
   for (uint32_t i = 0; i < MIN2(ds->rt_count, ds->fs->bind.surface_start);
        i++) {
      if (ds->rt_src[i] >= 0 && r->color[ds->rt_src[i]].image != NULL &&
          (fs_nir->info.outputs_written &
           BITFIELD64_BIT(FRAG_RESULT_DATA0 + i)))
         fs_key.color_outputs_valid |= 1u << i;
   }
   fs_key.nr_color_regions = util_last_bit(fs_key.color_outputs_valid);
   p->color_outputs = fs_key.color_outputs_valid;
   if (fs_nir->info.fs.uses_discard)
      fs_key.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   /* docs/research/07 B3: the windower workaround while depth statistics
    * are on.
    */
   fs_key.stats_wm = ds->statistics;
   if (fs_nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH))
      fs_key.iz_lookup |= ELK_WM_IZ_PS_COMPUTES_DEPTH_BIT;
   if (p->depth_test) {
      fs_key.iz_lookup |= ELK_WM_IZ_DEPTH_TEST_ENABLE_BIT;
      if (p->depth_write)
         fs_key.iz_lookup |= ELK_WM_IZ_DEPTH_WRITE_ENABLE_BIT;
   }
   if (p->stencil_test) {
      fs_key.iz_lookup |= ELK_WM_IZ_STENCIL_TEST_ENABLE_BIT;
      if (p->stencil_write)
         fs_key.iz_lookup |= ELK_WM_IZ_STENCIL_WRITE_ENABLE_BIT;
   }

   /* Multisampling, sample masks and alpha-to-coverage (g4vk_nir_msaa.c);
    * the last two discard, as gl_SampleMask does.
    */
   g4_key.samples = ds->samples == 4 ? 4 : 1;
   g4_key.sample_mask = ds->samples ? ds->sample_mask & 0xf : 0xf;
   g4_key.alpha_to_coverage = ds->alpha_to_coverage;
   g4_key.per_sample = (ds->fs->bind.flags & G4VK_SHADER_SAMPLE_SHADING) ||
                       fs_nir->info.fs.uses_sample_shading;
   const uint32_t all = (1u << g4_key.samples) - 1;
   if (g4_key.alpha_to_coverage || (g4_key.sample_mask & all) != all ||
       (fs_nir->info.outputs_written &
        BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)))
      fs_key.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   g4_key.elk = fs_key;
   p->fs = g4vk_shader_get_fs(device, ds->fs, &g4_key, vue_map);
   if (p->fs == NULL) {
      refuse(cmd, "the fragment shader does not compile");
      return false;
   }
   p->fs_pd = p->fs->prog_data;

   /* CLIP kernel key (crocus_update_compiled_clip, Gen4 branch), with one
    * user plane so that the plane equations come from CURBE (see the
    * header comment: Vulkan's z >= 0 near plane).
    */
   struct elk_clip_prog_key clip_key;
   memset(&clip_key, 0, sizeof(clip_key));
   clip_key.contains_flat_varying = p->fs_pd->contains_flat_varying;
   clip_key.contains_noperspective_varying =
      p->fs_pd->contains_noperspective_varying;
   memcpy(clip_key.interp_mode, p->fs_pd->interp_mode,
          sizeof(clip_key.interp_mode));
   clip_key.primitive = ds->reduced;
   clip_key.attrs = vue_map->slots_valid;
   clip_key.pv_first = true;
   /* At least one user plane (see the header: the near plane), one per
    * gl_ClipDistance element otherwise.
    */
   clip_key.nr_userclip =
      MAX2(util_last_bit(p->vs_pd->base.clip_distance_mask), 1);
   clip_key.clip_mode = ELK_CLIP_MODE_NORMAL;
   if (ds->reduced == MESA_PRIM_TRIANGLES &&
       (ds->cull_mode & VK_CULL_MODE_FRONT_AND_BACK) ==
       VK_CULL_MODE_FRONT_AND_BACK) {
      clip_key.clip_mode = ELK_CLIP_MODE_REJECT_ALL;
   } else if (unfilled) {
      /* crocus_update_compiled_clip: every triangle goes through the
       * kernel, which culls by winding and emits lines or points.  elk's
       * "ccw" is a non-negative NDC cross product (dir.z >= 0,
       * elk_clip_unfilled.c compute_tri_direction), which is Vulkan's
       * clockwise when the viewport keeps the NDC y direction (positive
       * height) and counter-clockwise when a negative height flips it.
       */
      const enum elk_clip_fill_mode fill =
         ds->polygon_mode == VK_POLYGON_MODE_LINE ? ELK_CLIP_FILL_MODE_LINE :
                                                    ELK_CLIP_FILL_MODE_POINT;
      const enum elk_clip_fill_mode front =
         (ds->cull_mode & VK_CULL_MODE_FRONT_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                    fill;
      const enum elk_clip_fill_mode back =
         (ds->cull_mode & VK_CULL_MODE_BACK_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                   fill;
      const bool front_is_elk_ccw =
         ds->front_ccw == (ds->viewport.height < 0.0f);
      clip_key.do_unfilled = true;
      clip_key.clip_mode = ELK_CLIP_MODE_CLIP_NON_REJECTED;
      clip_key.fill_ccw = front_is_elk_ccw ? front : back;
      clip_key.fill_cw = front_is_elk_ccw ? back : front;
      /* Depth bias of the edges/vertices: the WM global depth offset does
       * not reach the lines and points the kernel emits (measured, m5ahand
       * "line mode"), so the kernel adds it to NDC z (elk_clip_unfilled.c
       * compute_offset/apply_one_offset):
       *    off = max(|dz/dx|, |dz/dy|) (NDC) * factor + units, clamped.
       * Window z = z_ndc (maxDepth - minDepth) + minDepth and window x/y =
       * NDC * size / 2, so units = constant * r / (maxDepth - minDepth) and
       * factor = slope * 2 / size; with a non-square viewport the smaller
       * side is used (the kernel takes the maximum of both slopes before
       * scaling), which overestimates m along the longer side.  r is
       * 2^-16 for D16 and 2^-24 otherwise: exact for D24, and for
       * D32_SFLOAT the value for depths in [0.5, 1) (smaller depths would
       * need a smaller r; the kernel cannot take the exponent of each
       * primitive's depth).
       */
      const float range = ds->viewport.maxDepth - ds->viewport.minDepth;
      if (ds->depth_bias && r->has_depth && range != 0.0f) {
         const VkFormat zf = r->ds.format;
         const float mrd = zf == VK_FORMAT_D16_UNORM ? 1.0f / 65536.0f :
                                                       1.0f / 16777216.0f;
         const float size = MIN2(fabsf(ds->viewport.width),
                                 fabsf(ds->viewport.height));
         clip_key.offset_ccw = clip_key.fill_ccw != ELK_CLIP_FILL_MODE_CULL;
         clip_key.offset_cw = clip_key.fill_cw != ELK_CLIP_FILL_MODE_CULL;
         clip_key.offset_units = ds->bias_constant * mrd / range;
         clip_key.offset_factor = size > 0.0f ?
                                  ds->bias_slope * 2.0f / size : 0.0f;
         clip_key.offset_clamp = ds->bias_clamp / range;
      }
   }

   p->clip = g4vk_get_clip_kernel(device, &clip_key, vue_map);
   if (p->clip == NULL) {
      refuse(cmd, "the CLIP kernel does not compile");
      return false;
   }
   p->clip_pd = p->clip->prog_data;

   /* SF kernel key (crocus_update_compiled_sf): unfilled triangles when
    * the VUE has the edge flag (polygon mode LINE/POINT), no two-sided
    * colour.  Points are sprites with an upper-left origin and no texture
    * coordinate replacement; the kernel computes gl_PointCoord (PNTC) when
    * the FS reads it (since M6: without it the FS read an URB slot nobody
    * set up, dEQP-VK.glsl.builtin_var.simple.pointcoord).
    */
   struct elk_sf_prog_key sf_key;
   memset(&sf_key, 0, sizeof(sf_key));
   sf_key.attrs = vue_map->slots_valid;
   switch (ds->reduced) {
   case MESA_PRIM_POINTS: sf_key.primitive = ELK_SF_PRIM_POINTS; break;
   case MESA_PRIM_LINES:  sf_key.primitive = ELK_SF_PRIM_LINES; break;
   default:
      sf_key.primitive = unfilled ? ELK_SF_PRIM_UNFILLED_TRIS :
                                    ELK_SF_PRIM_TRIANGLES;
      break;
   }
   if (sf_key.primitive == ELK_SF_PRIM_POINTS) {
      sf_key.do_point_sprite = true;
      sf_key.do_point_coord = p->fs_pd->urb_setup[VARYING_SLOT_PNTC] != -1;
   }
   sf_key.contains_flat_varying = p->fs_pd->contains_flat_varying;
   memcpy(sf_key.interp_mode, p->fs_pd->interp_mode,
          sizeof(sf_key.interp_mode));

   p->sf = g4vk_get_sf_kernel(device, &sf_key, vue_map);
   if (p->sf == NULL) {
      refuse(cmd, "the SF kernel does not compile");
      return false;
   }
   p->sf_pd = p->sf->prog_data;
   return true;
}

/* ------------------------------------------------------------------------
 * Signature cache: most draws of a recording need the programs of the draw
 * before, so get_programs() runs only when one of its inputs changed.
 * ------------------------------------------------------------------------ */

static_assert(sizeof(struct draw_programs) <=
              G4VK_PROG_CACHE_PROGRAMS_QWORDS * sizeof(uint64_t),
              "G4VK_PROG_CACHE_PROGRAMS_QWORDS too small");

/* Everything get_programs() and texture_key() read, descriptors aside
 * (struct g4vk_prog_sig).  Each field mirrors one read there; a field is
 * left zero where get_programs() does not read the input, so that state a
 * draw's programs do not depend on causes no miss.
 */
static void
program_signature(const struct g4vk_cmd_buffer *cmd,
                  const struct draw_state *ds, struct g4vk_prog_sig *sig)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   memset(sig, 0, sizeof(*sig));
   sig->vs = ds->vs;
   sig->fs = ds->fs;

   /* texture_key(): with an internal texture, only its swizzle. */
   sig->internal_tex = ds->internal_tex_ss != 0;
   if (sig->internal_tex)
      sig->internal_swizzle = ds->internal_swizzle;

   /* The edge-flag VS variant and the CLIP/SF kernels. */
   sig->reduced = ds->reduced;
   sig->polygon_mode = ds->polygon_mode;
   sig->cull_mode = ds->cull_mode;
   sig->front_ccw = ds->front_ccw;
   sig->flip_y = ds->viewport.height < 0.0f;
   sig->depth_bias = ds->depth_bias;

   /* Depth/stencil as the hardware does it (iz_lookup). */
   sig->depth_test = ds->depth_test;
   sig->depth_write = ds->depth_write;
   sig->stencil_test = ds->stencil_test;
   sig->stencil_write = ds->front.write_mask || ds->back.write_mask;
   sig->has_depth = r->has_depth;
   sig->has_stencil = r->has_stencil;

   /* The render targets of color_outputs_valid, before the mask with the
    * outputs the FS writes (a property of ds->fs).
    */
   for (uint32_t i = 0; i < MIN2(ds->rt_count, ds->fs->bind.surface_start);
        i++) {
      if (ds->rt_src[i] >= 0 && r->color[ds->rt_src[i]].image != NULL)
         sig->rt_valid |= 1u << i;
   }

   sig->samples = ds->samples;
   sig->sample_mask = ds->sample_mask;
   sig->alpha_to_coverage = ds->alpha_to_coverage;
   sig->statistics = ds->statistics;

   /* The CLIP kernel's depth offset of unfilled triangles. */
   const bool unfilled = ds->reduced == MESA_PRIM_TRIANGLES &&
                         ds->polygon_mode != VK_POLYGON_MODE_FILL;
   if (unfilled && ds->depth_bias && r->has_depth) {
      sig->ds_format = r->ds.format;
      sig->bias_constant = ds->bias_constant;
      sig->bias_slope = ds->bias_slope;
      sig->bias_clamp = ds->bias_clamp;
      sig->vp_width = ds->viewport.width;
      sig->vp_height = ds->viewport.height;
      sig->min_depth = ds->viewport.minDepth;
      sig->max_depth = ds->viewport.maxDepth;
   }
}

/* texture_key() reads descriptors of @shader (when the draw has no
 * internal texture).
 */
static bool
shader_reads_descriptors(const struct g4vk_shader *shader)
{
   const struct g4vk_bind_map *map = &shader->bind;
   for (uint32_t i = 0; i < map->surface_count; i++) {
      if (map->surfaces[i].kind == G4VK_BIND_TEXTURE ||
          map->surfaces[i].kind == G4VK_BIND_INPUT_ATTACHMENT)
         return true;
   }
   for (uint32_t i = 0; i < map->sampler_count && i < 32; i++) {
      if (map->samplers[i].set != G4VK_BIND_SET_INTERNAL)
         return true;
   }
   return false;
}

/* The programs of the last draw with an equal signature, if they are
 * still the right ones, else get_programs().
 *
 * Descriptor contents: they cannot change while a set is bound (no push
 * descriptors, no update-after-bind; updating a bound set invalidates the
 * command buffer), so the application's descriptor state is identified by
 * cmd->state.desc_serial, bumped at every bind.  Internal draws pass their
 * own descriptor state, whose contents are not tracked: an entry whose
 * keys read descriptors is not kept for them.  The views and samplers a
 * bound set refers to, the shaders and their variants live at least as long
 * as the recording uses them, so pointers identify them.
 */
bool
genX(draw_get_programs)(struct g4vk_cmd_buffer *cmd,
                        const struct draw_state *ds, struct draw_programs *p)
{
   /* G4VK_DEBUG=noprogcache: every draw builds its keys. */
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOPROGCACHE))
      return get_programs(cmd, ds, p);

   const bool app_desc = ds->desc == &cmd->state.desc;
   struct g4vk_prog_cache_entry *e = app_desc ? &cmd->state.prog_cache.app :
                                                &cmd->state.prog_cache.internal;
   struct g4vk_prog_sig sig;
   program_signature(cmd, ds, &sig);

   if (e->valid && memcmp(&e->sig, &sig, sizeof(sig)) == 0 &&
       (!e->reads_desc ||
        (app_desc && e->desc_serial == cmd->state.desc_serial))) {
      memcpy(p, e->programs, sizeof(*p));
      g4vk_stat_cmd(cmd, signature_hits, 1);
      return true;
   }

   e->valid = false;
   if (!get_programs(cmd, ds, p))
      return false;

   const bool reads_desc = !sig.internal_tex &&
                           (shader_reads_descriptors(ds->vs) ||
                            shader_reads_descriptors(ds->fs));
   if (reads_desc && !app_desc)
      return true;
   /* memcpy, not an assignment: the padding is compared too. */
   memcpy(&e->sig, &sig, sizeof(sig));
   e->reads_desc = reads_desc;
   e->desc_serial = cmd->state.desc_serial;
   memcpy(e->programs, p, sizeof(*p));
   e->valid = true;
   return true;
}
