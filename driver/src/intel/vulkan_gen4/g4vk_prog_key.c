/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_program.c.
 *
 * The VS and FS variant keys (texture swizzles and emulation bits,
 * depth/stencil, render targets, multisampling) and the CLIP and SF kernel
 * keys, built from struct g4vk_prog_inputs alone (g4vk_prog_key.h).
 */

#include "g4vk_prog_key.h"

#include <math.h>

#include "compiler/nir/nir.h"
#include "util/u_math.h"

/* Polygon mode LINE/POINT: the CLIP kernel draws the polygon edges or
 * vertices.
 */
static bool
sig_unfilled(const struct g4vk_prog_sig *sig)
{
   return sig->reduced == MESA_PRIM_TRIANGLES &&
          sig->polygon_mode != VK_POLYGON_MODE_FILL;
}

/* Varying linking (g4vk_nir_lower.c): generic VS outputs this FS does not
 * read are left out of the VS variant, and the FS reads the ones the VS
 * writes with one value for the whole draw flat.  Both are functions of the
 * (vs, fs) pair, which the program signature holds.
 */
#define GENERIC_VARYINGS (~BITFIELD64_MASK(VARYING_SLOT_VAR0))

static uint64_t
fs_generic_reads(const struct g4vk_prog_sig *sig)
{
   return sig->fs->nir->info.inputs_read & GENERIC_VARYINGS;
}

/* Fills the swizzles of @key_tex and the driver texture key @gk for the
 * textures and samplers the shader of @stage uses (the bits:
 * g4vk_image_view_compute_key, g4vk_sampler_compute_key).
 */
static void
texture_key(const struct g4vk_prog_inputs *in, enum g4vk_prog_stage stage,
            struct elk_sampler_prog_key_data *key_tex,
            struct g4vk_tex_key *gk)
{
   const struct g4vk_prog_sig *sig = &in->sig;
   const struct g4vk_bind_map *map =
      &(stage == G4VK_PROG_VS ? sig->vs : sig->fs)->bind;
   if (sig->internal_tex) {
      if (sig->internal_swizzle != 0) {
         for (uint32_t i = 0; i < map->surface_count; i++)
            key_tex->swizzles[map->surface_start + i] = sig->internal_swizzle;
      }
      return;
   }
   const uint64_t *word = &in->desc[in->desc_start[stage]];
   for (uint32_t i = g4vk_next_key_texture(map, 0); i < map->surface_count;
        i = g4vk_next_key_texture(map, i + 1), word++) {
      const uint32_t index = map->surface_start + i;
      if (!(*word & G4VK_PROG_TEXTURE_WORD_VALID) || index >= ELK_MAX_SAMPLERS)
         continue;
      key_tex->swizzles[index] = (uint16_t)(*word >> 32);
      gk->tex[index] = (uint32_t)*word;
   }
   /* Per sampler, by key slot: unnormalized coordinates (see
    * g4vk_shader.c), the state for the emulated texture operations
    * (g4vk_nir_tex.c) and integer border colours.
    */
   const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
   int slot;
   for (uint32_t i = 0, done = 0;
        (slot = g4vk_next_key_sampler(map, &i, &done)) >= 0; i++) {
      const struct g4vk_sampler_key *sk = in->samp[stage][slot];
      if (sk == NULL)
         continue;
      if (sk->unnormalized)
         key_tex->gather_channel_quirk_mask |= 1u << slot;
      if (emu) {
         gk->samp[slot] |= sk->ts;
         memcpy(gk->lod[slot], sk->lod, sizeof(gk->lod[slot]));
      }
      /* Integer border colours, substituted in the shader. */
      gk->samp[slot] |= sk->ib;
   }
}

/* Only the texture bits, the edge flag, the varying linking and the UBO
 * push depend on state (no user clip planes, no point-size clamp, no
 * attribute workaround formats).
 */
void
g4vk_prog_vs_key(const struct g4vk_prog_inputs *in, struct g4vk_vs_key *key)
{
   const struct g4vk_prog_sig *sig = &in->sig;

   memset(key, 0, sizeof(*key));
   texture_key(in, G4VK_PROG_VS, &key->elk.base.tex, &key->tex);
   /* Unfilled triangles: the CLIP kernel needs an edge flag in the VUE
    * (elk_clip_unfilled.c asserts VARYING_SLOT_EDGE); the VS variant writes
    * 1.0, every edge drawn (crocus_lower_default_edgeflags, g4vk_shader.c).
    */
   key->elk.copy_edgeflag = sig_unfilled(sig);
   if (!(g4vk_debug & G4VK_DEBUG_NOVARYLINK)) {
      key->drop_outputs = sig->vs->nir->info.outputs_written &
                          GENERIC_VARYINGS & ~fs_generic_reads(sig);
   }
   key->ubo_push = sig->ubo_push[G4VK_PROG_VS];
}

/* The state-dependent fields of crocus_populate_fs_key() for Gen4, and the
 * driver's own.
 */
void
g4vk_prog_fs_key(const struct g4vk_prog_inputs *in,
                 const struct intel_vue_map *vue_map, struct g4vk_fs_key *key)
{
   const struct g4vk_prog_sig *sig = &in->sig;
   const struct shader_info *info = &sig->fs->nir->info;

   memset(key, 0, sizeof(*key));
   texture_key(in, G4VK_PROG_FS, &key->elk.base.tex, &key->tex);
   key->elk.input_slots_valid = vue_map->slots_valid;
   /* Render targets the FS writes and the rendering has. */
   key->elk.color_outputs_valid =
      sig->rt_valid & (uint32_t)(info->outputs_written >> FRAG_RESULT_DATA0);
   key->elk.nr_color_regions = util_last_bit(key->elk.color_outputs_valid);
   /* docs/research/07 B3: the windower workaround while depth statistics
    * are on.
    */
   key->elk.stats_wm = sig->statistics;

   /* Depth/stencil as the hardware will do it (no test without the
    * aspect).
    */
   uint32_t iz = 0;
   if (info->fs.uses_discard)
      iz |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   if (info->outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH))
      iz |= ELK_WM_IZ_PS_COMPUTES_DEPTH_BIT;
   if (sig->depth_test && sig->has_depth) {
      iz |= ELK_WM_IZ_DEPTH_TEST_ENABLE_BIT;
      if (sig->depth_write)
         iz |= ELK_WM_IZ_DEPTH_WRITE_ENABLE_BIT;
   }
   if (sig->stencil_test && sig->has_stencil) {
      iz |= ELK_WM_IZ_STENCIL_TEST_ENABLE_BIT;
      if (sig->stencil_write)
         iz |= ELK_WM_IZ_STENCIL_WRITE_ENABLE_BIT;
   }

   /* Multisampling, sample masks and alpha-to-coverage (g4vk_nir_msaa.c);
    * the last two discard, as gl_SampleMask does.
    */
   key->samples = sig->samples == 4 ? 4 : 1;
   key->sample_mask = sig->samples ? sig->sample_mask & 0xf : 0xf;
   key->alpha_to_coverage = sig->alpha_to_coverage;
   key->per_sample = (sig->fs->bind.flags & G4VK_SHADER_SAMPLE_SHADING) ||
                     info->fs.uses_sample_shading;
   const uint32_t all = (1u << key->samples) - 1;
   if (key->alpha_to_coverage || (key->sample_mask & all) != all ||
       (info->outputs_written & BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)))
      iz |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   key->elk.iz_lookup = iz;

   if (!(g4vk_debug & (G4VK_DEBUG_NOVARYLINK | G4VK_DEBUG_NOVARYFLAT))) {
      key->flat_inputs = (uint32_t)((fs_generic_reads(sig) &
                                     sig->vs->vs_convergent &
                                     vue_map->slots_valid) >>
                                    VARYING_SLOT_VAR0);
   }
   key->ubo_push = sig->ubo_push[G4VK_PROG_FS];
}

void
g4vk_prog_fs_key_clip_discard(struct g4vk_fs_key *key,
                              uint8_t clip_distance_mask)
{
   key->clip_discard = clip_distance_mask;
   key->elk.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
}

/* crocus_update_compiled_clip, Gen4 branch, with one user plane so that the
 * plane equations come from CURBE (genX_draw.c: Vulkan's z >= 0 near
 * plane).
 */
void
g4vk_prog_clip_key(const struct g4vk_prog_inputs *in,
                   const struct elk_vs_prog_data *vs_pd,
                   const struct elk_fs_prog_data *fs_pd,
                   bool view_volume_only, struct elk_clip_prog_key *key)
{
   const struct g4vk_prog_sig *sig = &in->sig;

   memset(key, 0, sizeof(*key));
   key->contains_flat_varying = fs_pd->contains_flat_varying;
   key->contains_noperspective_varying = fs_pd->contains_noperspective_varying;
   memcpy(key->interp_mode, fs_pd->interp_mode, sizeof(key->interp_mode));
   key->primitive = sig->reduced;
   key->attrs = vs_pd->base.vue_map.slots_valid;
   key->pv_first = true;
   /* At least one user plane (the near plane), one per gl_ClipDistance
    * element otherwise.
    */
   key->nr_userclip = view_volume_only ? 1 :
                      MAX2(util_last_bit(vs_pd->base.clip_distance_mask), 1);
   key->view_volume_only = view_volume_only;
   key->clip_mode = ELK_CLIP_MODE_NORMAL;
   if (sig->reduced == MESA_PRIM_TRIANGLES &&
       (sig->cull_mode & VK_CULL_MODE_FRONT_AND_BACK) ==
       VK_CULL_MODE_FRONT_AND_BACK) {
      key->clip_mode = ELK_CLIP_MODE_REJECT_ALL;
   } else if (sig_unfilled(sig)) {
      /* crocus_update_compiled_clip: every triangle goes through the
       * kernel, which culls by winding and emits lines or points.  elk's
       * "ccw" is a non-negative NDC cross product (dir.z >= 0,
       * elk_clip_unfilled.c compute_tri_direction), which is Vulkan's
       * clockwise when the viewport keeps the NDC y direction (positive
       * height) and counter-clockwise when a negative height flips it.
       */
      const enum elk_clip_fill_mode fill =
         sig->polygon_mode == VK_POLYGON_MODE_LINE ? ELK_CLIP_FILL_MODE_LINE :
                                                     ELK_CLIP_FILL_MODE_POINT;
      const enum elk_clip_fill_mode front =
         (sig->cull_mode & VK_CULL_MODE_FRONT_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                     fill;
      const enum elk_clip_fill_mode back =
         (sig->cull_mode & VK_CULL_MODE_BACK_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                    fill;
      const bool front_is_elk_ccw = sig->front_ccw == sig->flip_y;
      key->do_unfilled = true;
      key->clip_mode = ELK_CLIP_MODE_CLIP_NON_REJECTED;
      key->fill_ccw = front_is_elk_ccw ? front : back;
      key->fill_cw = front_is_elk_ccw ? back : front;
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
      const float range = sig->max_depth - sig->min_depth;
      if (sig->depth_bias && sig->has_depth && range != 0.0f) {
         const float mrd = sig->ds_format == VK_FORMAT_D16_UNORM ?
                           1.0f / 65536.0f : 1.0f / 16777216.0f;
         const float size = MIN2(fabsf(sig->vp_width), fabsf(sig->vp_height));
         key->offset_ccw = key->fill_ccw != ELK_CLIP_FILL_MODE_CULL;
         key->offset_cw = key->fill_cw != ELK_CLIP_FILL_MODE_CULL;
         key->offset_units = sig->bias_constant * mrd / range;
         key->offset_factor = size > 0.0f ?
                              sig->bias_slope * 2.0f / size : 0.0f;
         key->offset_clamp = sig->bias_clamp / range;
      }
   }
}

/* crocus_update_compiled_sf: unfilled triangles when the VUE has the edge
 * flag (polygon mode LINE/POINT), no two-sided colour.  Points are sprites
 * with an upper-left origin and no texture coordinate replacement; the
 * kernel computes gl_PointCoord (PNTC) when the FS reads it (since M6:
 * without it the FS read an URB slot nobody set up,
 * dEQP-VK.glsl.builtin_var.simple.pointcoord).
 */
void
g4vk_prog_sf_key(const struct g4vk_prog_inputs *in,
                 const struct elk_vs_prog_data *vs_pd,
                 const struct elk_fs_prog_data *fs_pd,
                 struct elk_sf_prog_key *key)
{
   const struct g4vk_prog_sig *sig = &in->sig;

   memset(key, 0, sizeof(*key));
   key->attrs = vs_pd->base.vue_map.slots_valid;
   switch (sig->reduced) {
   case MESA_PRIM_POINTS: key->primitive = ELK_SF_PRIM_POINTS; break;
   case MESA_PRIM_LINES:  key->primitive = ELK_SF_PRIM_LINES; break;
   default:
      key->primitive = sig_unfilled(sig) ? ELK_SF_PRIM_UNFILLED_TRIS :
                                           ELK_SF_PRIM_TRIANGLES;
      break;
   }
   if (key->primitive == ELK_SF_PRIM_POINTS) {
      key->do_point_sprite = true;
      key->do_point_coord = fs_pd->urb_setup[VARYING_SLOT_PNTC] != -1;
   }
   key->contains_flat_varying = fs_pd->contains_flat_varying;
   memcpy(key->interp_mode, fs_pd->interp_mode, sizeof(key->interp_mode));
}
