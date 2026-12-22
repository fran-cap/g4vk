/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_program.c.
 *
 * The VS and FS variant keys (texture swizzles and emulation bits,
 * depth/stencil, render targets, multisampling) and the CLIP and SF kernel
 * keys, built from struct g4vk_prog_inputs alone (g4vk_prog_key.h); the
 * programs they select; and the inputs predicted at pipeline creation.
 */

#include "g4vk_prog_key.h"

#include <math.h>

#include "compiler/nir/nir.h"
#include "util/u_math.h"
#include "vk_graphics_state.h"
#include "vk_util.h"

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
   key->elk.copy_edgeflag = g4vk_prog_sig_unfilled(sig);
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
   } else if (g4vk_prog_sig_unfilled(sig)) {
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
      key->primitive = g4vk_prog_sig_unfilled(sig) ? ELK_SF_PRIM_UNFILLED_TRIS :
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

enum g4vk_prog_result
g4vk_prog_build(struct g4vk_device *device, struct g4vk_shader *vs,
                struct g4vk_shader *fs, const struct g4vk_prog_inputs *in,
                struct draw_programs *p)
{
   assert(vs == in->sig.vs && fs == in->sig.fs);

   struct g4vk_vs_key vs_key;
   g4vk_prog_vs_key(in, &vs_key);
   p->vs = g4vk_shader_get_vs(device, vs, &vs_key);
   if (p->vs == NULL)
      return G4VK_PROG_NO_VS;
   p->vs_pd = p->vs->prog_data;
   const struct intel_vue_map *vue_map = &p->vs_pd->base.vue_map;

   struct g4vk_fs_key fs_key;
   g4vk_prog_fs_key(in, vue_map, &fs_key);
   /* Render targets and depth/stencil as the FS variant has them. */
   const uint32_t iz = fs_key.elk.iz_lookup;
   p->color_outputs = fs_key.elk.color_outputs_valid;
   p->depth_test = iz & ELK_WM_IZ_DEPTH_TEST_ENABLE_BIT;
   p->depth_write = iz & ELK_WM_IZ_DEPTH_WRITE_ENABLE_BIT;
   p->stencil_test = iz & ELK_WM_IZ_STENCIL_TEST_ENABLE_BIT;
   p->stencil_write = iz & ELK_WM_IZ_STENCIL_WRITE_ENABLE_BIT;
   p->fs = g4vk_shader_get_fs(device, fs, &fs_key, vue_map);
   if (p->fs == NULL)
      return G4VK_PROG_NO_FS;
   p->fs_pd = p->fs->prog_data;

   struct elk_clip_prog_key clip_key;
   g4vk_prog_clip_key(in, p->vs_pd, p->fs_pd, false, &clip_key);
   p->clip = g4vk_get_clip_kernel(device, &clip_key, vue_map);
   if (p->clip == NULL)
      return G4VK_PROG_NO_CLIP;
   p->clip_pd = p->clip->prog_data;
   p->clip_test_mask = p->vs_pd->base.clip_distance_mask & 0xff;

   /* Clip distances by FS discard.  elk's kernel keeps every VUE slot of
    * the 3 + 6 + nr_userclip vertices a clipped triangle can have in
    * registers, and CLIP_STATE's GRF Register Count gives at most 128.
    * Measured (g4vk-measure, gap-rest2): 1 + (6 + k + 1) / 2 + (9 + k) *
    * ceil(slots / 2) + 12 GRFs for k user planes, 2 more with polygon mode
    * LINE/POINT; with 8 clip distances a VUE of at most 12 slots fits (7
    * generic outputs, 6 with the edge flag).  For a larger one the kernel
    * clips against the view volume only (nr_userclip 1 for the CURBE
    * planes with Vulkan's near plane, view_volume_only: 3 + 6 vertices,
    * driver/patches/0008), the hardware clip test leaves the distances
    * out, and the FS discards the fragments where an interpolated
    * distance is negative (g4vk_nir_lower_fs_clip_discard).  That kernel
    * fits every VUE g4vk can produce: 22 slots (16 generic outputs,
    * gl_ClipDistance, the edge flag, the header) take 118 GRFs.
    */
   if (p->clip_pd->total_grf > 128 && p->clip_test_mask != 0) {
      g4vk_prog_fs_key_clip_discard(&fs_key, p->clip_test_mask);
      p->fs = g4vk_shader_get_fs(device, fs, &fs_key, vue_map);
      if (p->fs == NULL)
         return G4VK_PROG_NO_FS;
      p->fs_pd = p->fs->prog_data;
      g4vk_prog_clip_key(in, p->vs_pd, p->fs_pd, true, &clip_key);
      p->clip = g4vk_get_clip_kernel(device, &clip_key, vue_map);
      if (p->clip == NULL)
         return G4VK_PROG_NO_CLIP;
      p->clip_pd = p->clip->prog_data;
      p->clip_test_mask = 0;
   }

   struct elk_sf_prog_key sf_key;
   g4vk_prog_sf_key(in, p->vs_pd, p->fs_pd, &sf_key);
   p->sf = g4vk_get_sf_kernel(device, &sf_key, vue_map);
   if (p->sf == NULL)
      return G4VK_PROG_NO_SF;
   p->sf_pd = p->sf->prog_data;
   return G4VK_PROG_OK;
}

/* ------------------------------------------------------------------------
 * Prediction (vkCreateGraphicsPipelines, g4vk_shader.c prebuild_programs)
 *
 * The inputs the first draw will most likely gather, so that its variants
 * are compiled when the pipeline is created.  A wrong guess costs a compile
 * nobody uses; the draw then compiles its own variant.  Known: the shaders,
 * the static pipeline state, the attachments (render pass state) and
 * immutable samplers.  Assumed:
 *
 *  - dynamic viewport: positive height (negative only matters for unfilled
 *    triangles); a dynamic stencil write mask: writes; dynamic depth-bias
 *    factors (unfilled triangles only): those of the state;
 *  - no occlusion query active;
 *  - every UBO push candidate pushed (its buffer has no device-writable
 *    alias, and the adaptive choice starts with pushing);
 *  - textures: views of the whole image with identity swizzle and a power-
 *    of-two size, four 8-bit channels, integer or float as the shader
 *    declares them, X8_D24 where it compares depth.  Of this, shaders
 *    without G4VK_SHADER_TEX_EMU depend only on the swizzle, on integer
 *    formats and on formats without alpha;
 *  - samplers (for shaders with G4VK_SHADER_TEX_EMU, and for integer
 *    borders): trilinear, REPEAT, no LOD limits; for depth compares
 *    LESS_OR_EQUAL and CLAMP_TO_EDGE.
 *
 * The guesses about views and samplers are typical objects run through the
 * functions that compute the key bits of real ones.
 * ------------------------------------------------------------------------ */

/* How a shader uses its textures, by surface and sampler key slot. */
struct tex_usage {
   uint64_t integer, shadow, cube, array;
   uint32_t shadow_samplers;
};

static void
gather_tex_usage(const struct g4vk_shader *shader, struct tex_usage *u)
{
   const struct g4vk_bind_map *map = &shader->bind;
   memset(u, 0, sizeof(*u));
   nir_foreach_function_impl(impl, shader->nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            const nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->texture_index < map->surface_start ||
                tex->texture_index - map->surface_start >= map->surface_count)
               continue;
            const uint64_t bit =
               BITFIELD64_BIT(tex->texture_index - map->surface_start);
            /* (Size and level queries return integers of any texture.) */
            if (!nir_tex_instr_is_query(tex) &&
                nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
               u->integer |= bit;
            if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
               u->cube |= bit;
            if (tex->is_array)
               u->array |= bit;
            if (tex->is_shadow) {
               u->shadow |= bit;
               const int slot = g4vk_sampler_key_slot(map, tex->sampler_index);
               if (slot >= 0)
                  u->shadow_samplers |= 1u << slot;
            }
         }
      }
   }
}

static uint64_t
typical_texture_word(const struct tex_usage *u, uint32_t surface, bool emu)
{
   const uint64_t bit = BITFIELD64_BIT(surface);
   const bool shadow = u->shadow & bit;
   const bool cube = u->cube & bit, array = u->array & bit;
   /* Colour cubes have the native layout (g4vk_image_native_cube). */
   const struct g4vk_image image = {
      .vk.mip_levels = 1,
      .surf.usage = cube && !array && !shadow && !(u->integer & bit) ?
                    ISL_SURF_USAGE_CUBE_BIT : 0,
   };
   const struct g4vk_image_view view = {
      .vk = {
         .image = (struct vk_image *)&image.vk,
         .view_type = cube ? (array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY :
                                      VK_IMAGE_VIEW_TYPE_CUBE) :
                             VK_IMAGE_VIEW_TYPE_2D,
         .view_format = shadow ? VK_FORMAT_X8_D24_UNORM_PACK32 :
                        u->integer & bit ? VK_FORMAT_R8G8B8A8_UINT :
                                           VK_FORMAT_R8G8B8A8_UNORM,
         .aspects = shadow ? VK_IMAGE_ASPECT_DEPTH_BIT :
                             VK_IMAGE_ASPECT_COLOR_BIT,
         .level_count = 1,
         .layer_count = 1,
         .extent = { 256, 256, 1 },
      },
   };
   struct g4vk_view_key key;
   g4vk_image_view_compute_key(&view, &key);
   return g4vk_prog_texture_word(&key, emu);
}

static void
typical_sampler_keys(struct g4vk_prog_typical_samplers *typical)
{
   struct g4vk_sampler s = {
      .vk = {
         .address_mode_u = VK_SAMPLER_ADDRESS_MODE_REPEAT,
         .address_mode_v = VK_SAMPLER_ADDRESS_MODE_REPEAT,
         .address_mode_w = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      },
      .mag_filter = VK_FILTER_LINEAR,
      .min_filter = VK_FILTER_LINEAR,
      .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
      .max_lod = VK_LOD_CLAMP_NONE,
   };
   g4vk_sampler_compute_key(&s, &typical->plain);
   s.compare_enable = true;
   s.compare_op = VK_COMPARE_OP_LESS_OR_EQUAL;
   s.vk.address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   s.vk.address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   s.vk.address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   g4vk_sampler_compute_key(&s, &typical->shadow);
}

/* The immutable sampler of @e, or NULL. */
static const struct g4vk_sampler *
immutable_sampler(uint32_t set_layout_count,
                  struct vk_descriptor_set_layout *const *set_layouts,
                  const struct g4vk_bind_entry *e)
{
   if (e->set >= set_layout_count || set_layouts[e->set] == NULL)
      return NULL;
   const struct g4vk_descriptor_set_layout *layout =
      container_of(set_layouts[e->set], struct g4vk_descriptor_set_layout, vk);
   if (e->binding >= layout->binding_count)
      return NULL;
   const struct g4vk_descriptor_set_binding_layout *bl =
      &layout->bindings[e->binding];
   return bl->immutable_samplers != NULL && e->element < bl->descriptor_count ?
          bl->immutable_samplers[e->element] : NULL;
}

bool
g4vk_prog_predict_inputs(const struct g4vk_shader *vs,
                         const struct g4vk_shader *fs,
                         const struct vk_graphics_pipeline_state *state,
                         uint32_t set_layout_count,
                         struct vk_descriptor_set_layout *const *set_layouts,
                         struct g4vk_prog_inputs *in,
                         struct g4vk_prog_typical_samplers *typical)
{
   /* A pipeline library, a pipeline that never rasterizes, or attachments
    * known only when the rendering begins: nothing is predicted.
    */
   if (state == NULL || state->ia == NULL || state->rs == NULL ||
       state->ms == NULL || state->rp == NULL ||
       !vk_render_pass_state_has_attachment_info(state->rp) ||
       (state->pipeline_flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) ||
       state->rs->rasterizer_discard_enable)
      return false;
   const enum mesa_prim prim =
      vk_topology_to_mesa(state->ia->primitive_topology);
   if (prim == MESA_PRIM_PATCHES || mesa_prim_has_adjacency(prim))
      return false;    /* the draws are refused */

   const struct vk_rasterization_state *rs = state->rs;
   const struct vk_multisample_state *ms = state->ms;
   const struct vk_depth_stencil_state *zs = state->ds;
   const struct vk_render_pass_state *rp = state->rp;
   struct g4vk_prog_sig *sig = &in->sig;

   memset(sig, 0, sizeof(*sig));
   sig->vs = vs;
   sig->fs = fs;
   sig->vs_serial = vs->serial;
   sig->fs_serial = fs->serial;

   const bool ms4 = ms->rasterization_samples == VK_SAMPLE_COUNT_4_BIT;
   const float scale = ms4 ? 2.0f : 1.0f;
   VkViewport vp = { .width = 1.0f, .height = 1.0f, .maxDepth = 1.0f };
   if (state->vp != NULL && state->vp->viewport_count > 0 &&
       !BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_VP_VIEWPORTS))
      vp = state->vp->viewports[0];
   vp.width *= scale;
   vp.height *= scale;

   sig->reduced = u_reduced_prim(prim);
   sig->polygon_mode = rs->polygon_mode;
   sig->cull_mode = rs->cull_mode;
   sig->front_ccw = rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
   sig->flip_y = vp.height < 0.0f;
   sig->depth_bias = rs->depth_bias.enable;

   sig->has_depth = !!(rp->attachments & MESA_VK_RP_ATTACHMENT_DEPTH_BIT);
   sig->has_stencil = !!(rp->attachments & MESA_VK_RP_ATTACHMENT_STENCIL_BIT);
   if (zs != NULL) {
      sig->depth_test = zs->depth.test_enable;
      sig->depth_write = zs->depth.write_enable;
      sig->stencil_test = zs->stencil.test_enable;
      sig->stencil_write =
         zs->stencil.front.write_mask || zs->stencil.back.write_mask ||
         BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_DS_STENCIL_WRITE_MASK);
   }
   sig->rt_valid = rp->attachments & MESA_VK_RP_ATTACHMENT_ANY_COLOR_BITS &
                   BITFIELD_MASK(MIN2(rp->color_attachment_count,
                                      fs->bind.surface_start));

   sig->samples = ms4 ? 4 : 1;
   sig->sample_mask = ms->sample_mask;
   sig->alpha_to_coverage = ms->alpha_to_coverage_enable;
   g4vk_prog_sig_set_bias(sig, rp->depth_attachment_format,
                          rs->depth_bias.constant_factor,
                          rs->depth_bias.slope_factor * scale,
                          rs->depth_bias.clamp, &vp);

   const struct g4vk_shader *stages[G4VK_PROG_STAGES] = {
      [G4VK_PROG_VS] = vs,
      [G4VK_PROG_FS] = fs,
   };
   typical_sampler_keys(typical);
   uint32_t n = 0;
   for (uint32_t s = 0; s < G4VK_PROG_STAGES; s++) {
      const struct g4vk_bind_map *map = &stages[s]->bind;
      const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
      if (!(g4vk_debug & G4VK_DEBUG_NOUBOPUSH))
         sig->ubo_push[s] = BITFIELD_MASK(stages[s]->ubo_cand_count);

      struct tex_usage usage;
      gather_tex_usage(stages[s], &usage);
      in->desc_start[s] = n;
      for (uint32_t i = g4vk_next_key_texture(map, 0); i < map->surface_count;
           i = g4vk_next_key_texture(map, i + 1)) {
         in->desc[n++] = map->surface_start + i < ELK_MAX_SAMPLERS ?
                         typical_texture_word(&usage, i, emu) : 0;
      }
      int slot;
      for (uint32_t i = 0, done = 0;
           (slot = g4vk_next_key_sampler(map, &i, &done)) >= 0; i++) {
         const struct g4vk_sampler *sampler =
            immutable_sampler(set_layout_count, set_layouts,
                              &map->samplers[i]);
         in->desc[n++] = sampler != NULL ? sampler->serial : 0;
         in->samp[s][slot] =
            sampler != NULL ? &sampler->key :
            usage.shadow_samplers & (1u << slot) ? &typical->shadow :
                                                   &typical->plain;
      }
   }
   in->ndesc = n;
   return true;
}

void
g4vk_prog_inputs_drop_descriptors(struct g4vk_prog_inputs *in)
{
   memset(in->sig.ubo_push, 0, sizeof(in->sig.ubo_push));
   memset(in->desc, 0, in->ndesc * sizeof(in->desc[0]));
   memset(in->samp, 0, sizeof(in->samp));
}
