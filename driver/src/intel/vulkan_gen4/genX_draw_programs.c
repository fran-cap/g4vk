/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_program.c.
 *
 * The programs of a draw: the state-dependent parts of the VS and FS
 * variant keys (texture swizzles and emulation bits, depth/stencil, render
 * targets, multisampling) and the CLIP and SF kernel keys, looked up or
 * compiled through g4vk_shader.c, unless the draw's signature equals that
 * of a recent draw (struct g4vk_prog_sig, struct g4vk_prog_cache).
 */

#include "genX_draw.h"

/* The key bits of a view and a sampler: computed when the object was
 * created, or here again with G4VK_DEBUG=nobindcache (the same functions,
 * so the switch compares the stored bits with fresh ones).
 */
static inline const struct g4vk_view_key *
view_key(const struct g4vk_image_view *view, struct g4vk_view_key *tmp)
{
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)))
      return &view->key;
   g4vk_image_view_compute_key(view, tmp);
   return tmp;
}

static inline const struct g4vk_sampler_key *
sampler_key(const struct g4vk_sampler *s, struct g4vk_sampler_key *tmp)
{
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)))
      return &s->key;
   g4vk_sampler_compute_key(s, tmp);
   return tmp;
}

/* Fills the swizzles of @key_tex and the driver texture key @gk for the
 * textures and samplers @shader uses (the bits: g4vk_image_view_compute_key,
 * g4vk_sampler_compute_key).
 */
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
      if (view == NULL || index >= ELK_MAX_SAMPLERS)
         continue;
      struct g4vk_view_key tmp;
      const struct g4vk_view_key *vkey = view_key(view, &tmp);
      /* (An unsupported format is refused by the surface packing.) */
      if (!vkey->valid)
         continue;
      key_tex->swizzles[index] = vkey->swizzle;
      gk->tex[index] |= emu ? vkey->tex_emu : vkey->tex;
   }
   /* Per sampler, by key slot (the entries of one sampler for several
    * dimensionality classes share it): unnormalized coordinates (see
    * g4vk_shader.c), the emulation state and integer border colours.
    */
   uint32_t done = 0;
   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const int slot = g4vk_sampler_key_slot(map, i);
      if (map->samplers[i].set == G4VK_BIND_SET_INTERNAL || slot < 0 ||
          (done & (1u << slot)))
         continue;
      done |= 1u << slot;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
      if (d == NULL)
         return false;
      const struct g4vk_sampler *s = d->image.sampler;
      if (s == NULL)
         continue;
      struct g4vk_sampler_key tmp;
      const struct g4vk_sampler_key *sk = sampler_key(s, &tmp);
      if (sk->unnormalized)
         key_tex->gather_channel_quirk_mask |= 1u << slot;
      if (emu) {
         gk->samp[slot] |= sk->ts;
         memcpy(gk->lod[slot], sk->lod, sizeof(gk->lod[slot]));
      }
      /* Integer border colours, substituted in the shader. */
      gk->samp[slot] |= sk->ib;
   }
   return true;
}

/* The descriptor a bind-map entry refers to, or NULL, without refusing
 * (lookup_descriptor() refuses; get_programs() then does).
 */
static inline const struct g4vk_descriptor *
peek_descriptor(const struct g4vk_descriptor_state *desc,
                const struct g4vk_bind_entry *e)
{
   const struct g4vk_descriptor_set *set =
      e->set < G4VK_MAX_SETS ? desc->sets[e->set] : NULL;
   if (set == NULL || e->binding >= set->layout->binding_count)
      return NULL;
   const struct g4vk_descriptor_set_binding_layout *bl =
      &set->layout->bindings[e->binding];
   if (e->element >= bl->descriptor_count)
      return NULL;
   return &set->descriptors[bl->descriptor_index + e->element];
}

/* UBO range push (genX_draw.c "UBO range push"): the candidates of
 * @shader whose bound buffer no device command can write
 * (g4vk_buffer_ubo_pushable), as g4vk_vs_key::ubo_push.  Application
 * draws only; 0 with G4VK_DEBUG=noubopush and for a draw the adaptive
 * choice pulls (genX_draw.c "Adaptive UBO push").
 */
static uint8_t
ubo_push_mask(const struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              const struct g4vk_shader *shader)
{
   if (shader->ubo_cand_count == 0 || ds->desc != &cmd->state.desc ||
       (g4vk_debug & G4VK_DEBUG_NOUBOPUSH) || cmd->state.ubo_adapt.cur_pull)
      return 0;
   const struct g4vk_bind_map *map = &shader->bind;
   uint8_t mask = 0;
   for (uint32_t i = 0; i < shader->ubo_cand_count; i++) {
      const uint32_t slot = shader->ubo_cand[i].block - map->surface_start;
      assert(slot < map->surface_count &&
             map->surfaces[slot].kind == G4VK_BIND_UBO);
      const struct g4vk_descriptor *d =
         peek_descriptor(ds->desc, &map->surfaces[slot]);
      if (d == NULL || d->buffer.buffer == NULL ||
          d->buffer.buffer->bo == NULL)
         continue;
      uint32_t gen;
      if (g4vk_buffer_ubo_pushable(d->buffer.buffer, &gen))
         mask |= 1u << i;
   }
   return mask;
}

/* Adaptive UBO push: a signature of the buffers and offsets the UBO push
 * candidates of the bound shaders read (0 for none), from the bound
 * descriptors.  Equal signatures push the same source ranges.
 */
uint64_t
genX(draw_ubo_push_sources)(const struct g4vk_cmd_buffer *cmd)
{
   const struct g4vk_shader *stages[2] = { cmd->state.vs, cmd->state.fs };
   const struct g4vk_descriptor_state *desc = &cmd->state.desc;
   uint64_t sig = 0;
   for (uint32_t s = 0; s < 2; s++) {
      const struct g4vk_shader *shader = stages[s];
      if (shader == NULL)
         continue;
      const struct g4vk_bind_map *map = &shader->bind;
      for (uint32_t i = 0; i < shader->ubo_cand_count; i++) {
         const uint32_t slot = shader->ubo_cand[i].block - map->surface_start;
         if (slot >= map->surface_count)
            continue;
         const struct g4vk_bind_entry *e = &map->surfaces[slot];
         const struct g4vk_descriptor *d = peek_descriptor(desc, e);
         if (d == NULL || d->buffer.buffer == NULL)
            continue;
         uint64_t offset = d->buffer.offset;
         const struct g4vk_descriptor_set_binding_layout *bl =
            &desc->sets[e->set]->layout->bindings[e->binding];
         if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            const uint32_t dyn = bl->dynamic_index + e->element;
            if (dyn < G4VK_MAX_DYNAMIC_BUFFERS)
               offset += desc->dynamic_offsets[e->set][dyn];
         }
         sig = (sig ^ (uint64_t)(uintptr_t)d->buffer.buffer) *
               0x100000001b3ull;
         sig = (sig ^ offset) * 0x100000001b3ull;
      }
   }
   return sig;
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
   /* Varying linking (g4vk_nir_lower.c): generic VS outputs this FS does
    * not read are left out of the VS variant, and the FS reads the ones the
    * VS writes with one value for the whole draw flat.  Both are functions
    * of the (vs, fs) pair, which the program signature holds.
    */
   const uint64_t generic = ~BITFIELD64_MASK(VARYING_SLOT_VAR0);
   const uint64_t fs_reads = ds->fs->nir->info.inputs_read & generic;
   const bool link = !(g4vk_debug & G4VK_DEBUG_NOVARYLINK);
   if (link) {
      vs_key.drop_outputs = ds->vs->nir->info.outputs_written & generic &
                            ~fs_reads;
   }
   vs_key.ubo_push = ubo_push_mask(cmd, ds, ds->vs);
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
   if (link && !(g4vk_debug & G4VK_DEBUG_NOVARYFLAT)) {
      g4_key.flat_inputs = (uint32_t)((fs_reads & ds->vs->vs_convergent &
                                       vue_map->slots_valid) >>
                                      VARYING_SLOT_VAR0);
   }
   g4_key.elk = fs_key;
   g4_key.ubo_push = ubo_push_mask(cmd, ds, ds->fs);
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
      g4_key.clip_discard = p->clip_test_mask;
      g4_key.elk.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
      p->fs = g4vk_shader_get_fs(device, ds->fs, &g4_key, vue_map);
      if (p->fs == NULL) {
         refuse(cmd, "the fragment shader does not compile");
         return false;
      }
      p->fs_pd = p->fs->prog_data;
      clip_key.contains_flat_varying = p->fs_pd->contains_flat_varying;
      clip_key.contains_noperspective_varying =
         p->fs_pd->contains_noperspective_varying;
      memcpy(clip_key.interp_mode, p->fs_pd->interp_mode,
             sizeof(clip_key.interp_mode));
      clip_key.nr_userclip = 1;
      clip_key.view_volume_only = true;
      p->clip = g4vk_get_clip_kernel(device, &clip_key, vue_map);
      if (p->clip == NULL) {
         refuse(cmd, "the CLIP kernel does not compile");
         return false;
      }
      p->clip_pd = p->clip->prog_data;
      p->clip_test_mask = 0;
   }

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
 * Signature cache: most draws of a recording need the programs of one of
 * the last few draws, so get_programs() runs only for a signature not
 * seen recently.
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
   sig->vs_serial = ds->vs->serial;
   sig->fs_serial = ds->fs->serial;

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

/* UBO range push: ubo_push_mask() reads descriptors of @shader. */
static inline bool
shader_push_reads_descriptors(const struct g4vk_shader *shader)
{
   return shader->ubo_cand_count > 0 && !(g4vk_debug & G4VK_DEBUG_NOUBOPUSH);
}

/* texture_key() or, with @push, ubo_push_mask() reads descriptors of
 * @shader (when the draw has no internal texture).
 */
static bool
shader_reads_descriptors(const struct g4vk_shader *shader, bool push)
{
   if (push && shader_push_reads_descriptors(shader))
      return true;
   const struct g4vk_bind_map *map = &shader->bind;
   for (uint32_t i = 0; i < map->surface_count; i++) {
      if (map->surfaces[i].kind == G4VK_BIND_TEXTURE ||
          map->surfaces[i].kind == G4VK_BIND_INPUT_ATTACHMENT)
         return true;
   }
   for (uint32_t i = 0; i < map->sampler_count; i++) {
      if (map->samplers[i].set != G4VK_BIND_SET_INTERNAL)
         return true;
   }
   return false;
}

bool
genX(draw_programs_read_descriptors)(const struct draw_state *ds, bool push)
{
   return ds->internal_tex_ss == 0 &&
          (shader_reads_descriptors(ds->vs, push) ||
           shader_reads_descriptors(ds->fs, push));
}

/* What texture_key() reads from descriptors for both stages, as @n words
 * in @w, in the order texture_key() reads them: per texture or input
 * attachment slot the view's contribution by value (struct g4vk_view_key
 * as texture_key() uses it, 0 if it adds nothing), so that views of the
 * same format and swizzle compare equal; per sampler slot the sampler
 * object (immutable, and its key bits with it); last, if a stage has UBO
 * push candidates, one word with both stages' ubo_push_mask().  Equal
 * words and equal shaders give equal variant keys.  False: not cacheable
 * (a descriptor is missing, which get_programs() refuses, or there are
 * more than G4VK_PROG_DESC_WORDS).
 */
static bool
desc_words(const struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
           uint64_t *w, uint32_t *n)
{
   const struct g4vk_shader *stages[2] = { ds->vs, ds->fs };
   *n = 0;
   for (uint32_t s = 0; s < 2; s++) {
      const struct g4vk_bind_map *map = &stages[s]->bind;
      const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
      for (uint32_t i = 0; i < map->surface_count; i++) {
         const struct g4vk_bind_entry *e = &map->surfaces[i];
         if (e->kind != G4VK_BIND_TEXTURE &&
             e->kind != G4VK_BIND_INPUT_ATTACHMENT)
            continue;
         const struct g4vk_descriptor *d = peek_descriptor(ds->desc, e);
         if (d == NULL || *n >= G4VK_PROG_DESC_WORDS)
            return false;
         const struct g4vk_image_view *view = d->image.image_view;
         const uint32_t index = map->surface_start + i;
         uint64_t word = 0;
         if (view != NULL && index < ELK_MAX_SAMPLERS && view->key.valid) {
            word = 1ull << 63 | (uint64_t)view->key.swizzle << 32 |
                   (emu ? view->key.tex_emu : view->key.tex);
         }
         w[(*n)++] = word;
      }
      /* One word per sampler (its entries share the key slot). */
      uint32_t done = 0;
      for (uint32_t i = 0; i < map->sampler_count; i++) {
         const int slot = g4vk_sampler_key_slot(map, i);
         if (map->samplers[i].set == G4VK_BIND_SET_INTERNAL || slot < 0 ||
             (done & (1u << slot)))
            continue;
         done |= 1u << slot;
         const struct g4vk_descriptor *d =
            peek_descriptor(ds->desc, &map->samplers[i]);
         if (d == NULL || *n >= G4VK_PROG_DESC_WORDS)
            return false;
         /* By serial, not address: application entries outlive the
          * recording, and a destroyed sampler's address may be reused.
          */
         w[(*n)++] = d->image.sampler != NULL ? d->image.sampler->serial : 0;
      }
   }
   if (shader_push_reads_descriptors(ds->vs) ||
       shader_push_reads_descriptors(ds->fs)) {
      if (*n >= G4VK_PROG_DESC_WORDS)
         return false;
      w[(*n)++] = 1ull << 62 | ubo_push_mask(cmd, ds, ds->vs) |
                  (uint64_t)ubo_push_mask(cmd, ds, ds->fs) << 8;
   }
   return true;
}

/* The signature cache as before package D: one entry for application
 * draws (G4VK_DEBUG=nobindcache), valid for one descriptor bind when the
 * keys read descriptors, and the internal entry.
 *
 * Descriptor contents: they cannot change while a set is bound (no push
 * descriptors, no update-after-bind; updating a bound set invalidates the
 * command buffer), so the application's descriptor state is identified by
 * cmd->state.desc_serial, bumped at every bind.  Internal draws pass their
 * own descriptor state, whose contents are not tracked: an entry whose
 * keys read descriptors is not kept for them.
 */
static bool
get_programs_serial(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                    const struct g4vk_prog_sig *sig, struct draw_programs *p)
{
   const bool app_desc = ds->desc == &cmd->state.desc;
   struct g4vk_prog_cache_entry *e = app_desc ? &cmd->state.prog_cache.app[0] :
                                                &cmd->state.prog_cache.internal;

   /* (A UBO push decision can change without a descriptor bind: a
    * device-writable alias bound since, g4vk_buffer_ubo_pushable.  Such
    * entries are not reused here.)
    */
   const bool push = !sig->internal_tex &&
                     (shader_push_reads_descriptors(ds->vs) ||
                      shader_push_reads_descriptors(ds->fs));
   if (e->valid && !push && memcmp(&e->sig, sig, sizeof(*sig)) == 0 &&
       (!e->reads_desc ||
        (app_desc && e->desc_serial == cmd->state.desc_serial))) {
      memcpy(p, e->programs, sizeof(*p));
      g4vk_stat_cmd(cmd, signature_hits, 1);
      return true;
   }

   e->valid = false;
   if (!get_programs(cmd, ds, p))
      return false;

   const bool reads_desc = !sig->internal_tex &&
                           (shader_reads_descriptors(ds->vs, true) ||
                            shader_reads_descriptors(ds->fs, true));
   if (reads_desc && !app_desc)
      return true;
   /* memcpy, not an assignment: the padding is compared too. */
   memcpy(&e->sig, sig, sizeof(*sig));
   e->reads_desc = reads_desc;
   e->desc_serial = cmd->state.desc_serial;
   e->ndesc = 0;
   memcpy(e->programs, p, sizeof(*p));
   e->valid = true;
   return true;
}

/* The programs of a recent draw with an equal signature, else
 * get_programs().
 *
 * Application draws: the last G4VK_PROG_CACHE_APP_ENTRIES signatures
 * (struct g4vk_prog_sig plus the descriptor words, desc_words()), the
 * least recently used replaced, so that alternating pipelines, rebinding
 * sets and switching between textures of one format all hit.  The words
 * are read at every draw: a set's descriptors can only change between
 * binds through invalid usage, but a rebind or a different set is
 * compared by what it holds, not by when it was bound.  The views and
 * samplers a bound set refers to, the shaders and their variants live at
 * least as long as the recording uses them, so their key bits and
 * pointers identify them.  Internal draws keep their one entry
 * (get_programs_serial).
 */
bool
genX(draw_get_programs)(struct g4vk_cmd_buffer *cmd,
                        const struct draw_state *ds, struct draw_programs *p)
{
   /* UBO range push: the alias generation the push decisions below hold
    * for, read before them (genX_draw.c "UBO range push").
    */
   if (ds->desc == &cmd->state.desc) {
      cmd->state.ubo_alias_gen =
         p_atomic_read(&g4vk_cmd_buffer_device(cmd)->ubo_alias_gen);
   }

   /* G4VK_DEBUG=noprogcache: every draw builds its keys. */
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOPROGCACHE))
      return get_programs(cmd, ds, p);

   struct g4vk_prog_cache *pc = &cmd->state.prog_cache;
   struct g4vk_prog_sig sig;
   program_signature(cmd, ds, &sig);

   if (ds->desc != &cmd->state.desc ||
       unlikely(g4vk_debug & G4VK_DEBUG_NOBINDCACHE))
      return get_programs_serial(cmd, ds, &sig, p);

   /* texture_key() reads no descriptors with an internal texture. */
   uint64_t words[G4VK_PROG_DESC_WORDS];
   uint32_t n = 0;
   const bool keyed = sig.internal_tex || desc_words(cmd, ds, words, &n);

   /* Found, or replace an empty entry, else the least recently used. */
   struct g4vk_prog_cache_entry *victim = NULL;
   for (uint32_t i = 0; i < G4VK_PROG_CACHE_APP_ENTRIES; i++) {
      struct g4vk_prog_cache_entry *e = &pc->app[i];
      if (!e->valid) {
         if (victim == NULL || victim->valid)
            victim = e;
         continue;
      }
      if (keyed && e->ndesc == n &&
          memcmp(&e->sig, &sig, sizeof(sig)) == 0 &&
          memcmp(e->desc, words, n * sizeof(words[0])) == 0) {
         memcpy(p, e->programs, sizeof(*p));
         e->lru = ++pc->clock;
         g4vk_stat_cmd(cmd, signature_hits, 1);
         return true;
      }
      if (victim == NULL || (victim->valid && e->lru < victim->lru))
         victim = e;
   }

   if (!get_programs(cmd, ds, p))
      return false;
   if (!keyed)
      return true;
   /* memcpy, not an assignment: the padding is compared too. */
   memcpy(&victim->sig, &sig, sizeof(sig));
   victim->ndesc = n;
   memcpy(victim->desc, words, n * sizeof(words[0]));
   victim->reads_desc = false;
   victim->desc_serial = 0;
   memcpy(victim->programs, p, sizeof(*p));
   victim->lru = ++pc->clock;
   victim->valid = true;
   return true;
}
