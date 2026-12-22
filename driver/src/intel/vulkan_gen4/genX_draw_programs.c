/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_program.c.
 *
 * The programs of a draw: gathers everything the VS and FS variant keys and
 * the CLIP and SF kernel keys depend on (struct g4vk_prog_inputs), and looks
 * the programs up by it (struct g4vk_prog_cache) or builds the keys from it
 * (g4vk_prog_key.c) and finds or compiles them through g4vk_shader.c.
 */

#include "genX_draw.h"

/* The descriptor a bind-map entry refers to, or NULL, without refusing
 * (lookup_descriptor() refuses).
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

/* ------------------------------------------------------------------------
 * Gathering the inputs (struct g4vk_prog_inputs)
 * ------------------------------------------------------------------------ */

/* The key bits of a view: computed when it was created, or here again with
 * G4VK_DEBUG=nobindcache (the same function, so the switch compares the
 * stored bits with fresh ones).
 */
static inline const struct g4vk_view_key *
view_key(const struct g4vk_image_view *view, struct g4vk_view_key *tmp)
{
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)))
      return &view->key;
   g4vk_image_view_compute_key(view, tmp);
   return tmp;
}

/* The samplers' keys computed again, with G4VK_DEBUG=nobindcache only. */
struct fresh_samplers {
   struct g4vk_sampler_key key[G4VK_PROG_STAGES][G4VK_MAX_SAMPLER_SLOTS];
};

/* What the keys read from descriptors, for both stages (the words and the
 * samplers of struct g4vk_prog_inputs).  False, and the draw refused, if a
 * descriptor is missing.
 */
static bool
gather_descriptors(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                   struct g4vk_prog_inputs *in, struct fresh_samplers *fresh)
{
   const struct g4vk_shader *stages[G4VK_PROG_STAGES] = {
      [G4VK_PROG_VS] = ds->vs,
      [G4VK_PROG_FS] = ds->fs,
   };
   uint32_t n = 0;
   for (uint32_t s = 0; s < G4VK_PROG_STAGES; s++) {
      const struct g4vk_bind_map *map = &stages[s]->bind;
      const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
      assert(map->surface_count <= G4VK_MAX_STAGE_SURFACES);
      in->desc_start[s] = n;
      for (uint32_t i = g4vk_next_key_texture(map, 0); i < map->surface_count;
           i = g4vk_next_key_texture(map, i + 1)) {
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->surfaces[i], NULL);
         if (d == NULL)
            return false;
         const struct g4vk_image_view *view = d->image.image_view;
         struct g4vk_view_key tmp;
         /* (elk's key covers the first ELK_MAX_SAMPLERS slots.) */
         in->desc[n++] =
            view != NULL && map->surface_start + i < ELK_MAX_SAMPLERS ?
            g4vk_prog_texture_word(view_key(view, &tmp), emu) : 0;
      }
      int slot;
      for (uint32_t i = 0, done = 0;
           (slot = g4vk_next_key_sampler(map, &i, &done)) >= 0; i++) {
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
         if (d == NULL)
            return false;
         const struct g4vk_sampler *sampler = d->image.sampler;
         if (sampler == NULL) {
            in->desc[n++] = 0;
            in->samp[s][slot] = NULL;
            continue;
         }
         /* Compared by serial, not address: application entries outlive the
          * recording, and a destroyed sampler's address may be reused.
          */
         in->desc[n++] = sampler->serial;
         in->samp[s][slot] = &sampler->key;
         if (unlikely(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)) {
            g4vk_sampler_compute_key(sampler, &fresh->key[s][slot]);
            in->samp[s][slot] = &fresh->key[s][slot];
         }
      }
   }
   in->ndesc = n;
   return true;
}

/* The inputs of the programs of @ds.  A field of the signature is left zero
 * where the keys do not read it, so that state a draw's programs do not
 * depend on causes no miss.  False, and the draw refused, if a descriptor
 * is missing.
 */
static bool
gather_inputs(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              struct g4vk_prog_inputs *in, struct fresh_samplers *fresh)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   struct g4vk_prog_sig *sig = &in->sig;

   memset(sig, 0, sizeof(*sig));
   sig->vs = ds->vs;
   sig->fs = ds->fs;
   sig->vs_serial = ds->vs->serial;
   sig->fs_serial = ds->fs->serial;

   /* With an internal texture, only its swizzle. */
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
   g4vk_prog_sig_set_bias(sig, r->ds.format, ds->bias_constant,
                          ds->bias_slope, ds->bias_clamp, &ds->viewport);

   sig->ubo_push[G4VK_PROG_VS] = ubo_push_mask(cmd, ds, ds->vs);
   sig->ubo_push[G4VK_PROG_FS] = ubo_push_mask(cmd, ds, ds->fs);

   /* With an internal texture no descriptors are read. */
   in->ndesc = 0;
   return sig->internal_tex || gather_descriptors(cmd, ds, in, fresh);
}

/* gather_descriptors() or, with @push, ubo_push_mask() reads descriptors of
 * @shader (when the draw has no internal texture).
 */
static bool
shader_reads_descriptors(const struct g4vk_shader *shader, bool push)
{
   const struct g4vk_bind_map *map = &shader->bind;
   uint32_t i = 0, done = 0;
   return (push && shader->ubo_cand_count > 0 &&
           !(g4vk_debug & G4VK_DEBUG_NOUBOPUSH)) ||
          g4vk_next_key_texture(map, 0) < map->surface_count ||
          g4vk_next_key_sampler(map, &i, &done) >= 0;
}

bool
genX(draw_programs_read_descriptors)(const struct draw_state *ds, bool push)
{
   return ds->internal_tex_ss == 0 &&
          (shader_reads_descriptors(ds->vs, push) ||
           shader_reads_descriptors(ds->fs, push));
}

/* ------------------------------------------------------------------------
 * The programs for gathered inputs
 * ------------------------------------------------------------------------ */

static const char *const prog_refusal[] = {
   [G4VK_PROG_NO_VS] = "the vertex shader does not compile",
   [G4VK_PROG_NO_FS] = "the fragment shader does not compile",
   [G4VK_PROG_NO_CLIP] = "the CLIP kernel does not compile",
   [G4VK_PROG_NO_SF] = "the SF kernel does not compile",
};

static bool
get_programs(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct g4vk_prog_inputs *in, struct draw_programs *p)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const uint64_t compiles = g4vk_stat_dev_read(device, variant_compiles);
   const enum g4vk_prog_result result =
      g4vk_prog_build(device, ds->vs, ds->fs, in, p);
   g4vk_stat_dev(device, draw_compiles,
                 g4vk_stat_dev_read(device, variant_compiles) - compiles);
   if (result != G4VK_PROG_OK) {
      refuse(cmd, prog_refusal[result]);
      return false;
   }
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

static inline bool
sig_equal(const struct g4vk_prog_sig *a, const struct g4vk_prog_sig *b)
{
   return memcmp(a, b, sizeof(*a)) == 0;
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
 * keys read descriptors is not kept for them.  (A UBO push decision can
 * change without a descriptor bind; the signature holds the masks.)
 */
static bool
get_programs_serial(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                    const struct g4vk_prog_inputs *in, struct draw_programs *p)
{
   const bool app_desc = ds->desc == &cmd->state.desc;
   struct g4vk_prog_cache_entry *e = app_desc ? &cmd->state.prog_cache.app[0] :
                                                &cmd->state.prog_cache.internal;

   if (e->valid && sig_equal(&e->sig, &in->sig) &&
       (!e->reads_desc ||
        (app_desc && e->desc_serial == cmd->state.desc_serial))) {
      memcpy(p, e->programs, sizeof(*p));
      g4vk_stat_cmd(cmd, signature_hits, 1);
      return true;
   }

   e->valid = false;
   if (!get_programs(cmd, ds, in, p))
      return false;

   const bool reads_desc = in->ndesc > 0;
   if (reads_desc && !app_desc)
      return true;
   /* memcpy, not an assignment: the padding is compared too. */
   memcpy(&e->sig, &in->sig, sizeof(e->sig));
   e->reads_desc = reads_desc;
   e->desc_serial = cmd->state.desc_serial;
   e->ndesc = 0;
   memcpy(e->programs, p, sizeof(*p));
   e->valid = true;
   return true;
}

/* The programs of a recent draw with equal inputs, else get_programs().
 *
 * Application draws: the last G4VK_PROG_CACHE_APP_ENTRIES signatures (struct
 * g4vk_prog_sig plus the descriptor words, struct g4vk_prog_inputs), the
 * least recently used replaced, so that alternating pipelines, rebinding
 * sets and switching between textures of one format all hit.  The words are
 * read at every draw: a set's descriptors can only change between binds
 * through invalid usage, but a rebind or a different set is compared by what
 * it holds, not by when it was bound.  The views and samplers a bound set
 * refers to, the shaders and their variants live at least as long as the
 * recording uses them, so their key bits and pointers identify them.
 * Internal draws keep their one entry (get_programs_serial).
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

   struct g4vk_prog_inputs in;
   struct fresh_samplers fresh;
   if (!gather_inputs(cmd, ds, &in, &fresh))
      return false;

   /* G4VK_DEBUG=noprogcache: every draw builds its keys. */
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOPROGCACHE))
      return get_programs(cmd, ds, &in, p);

   if (ds->desc != &cmd->state.desc ||
       unlikely(g4vk_debug & G4VK_DEBUG_NOBINDCACHE))
      return get_programs_serial(cmd, ds, &in, p);

   /* More words than an entry holds: not cached. */
   struct g4vk_prog_cache *pc = &cmd->state.prog_cache;
   const uint32_t n = in.ndesc;
   const bool keyed = n <= G4VK_PROG_DESC_WORDS;

   /* Found, or replace an empty entry, else the least recently used. */
   struct g4vk_prog_cache_entry *victim = NULL;
   for (uint32_t i = 0; i < G4VK_PROG_CACHE_APP_ENTRIES; i++) {
      struct g4vk_prog_cache_entry *e = &pc->app[i];
      if (!e->valid) {
         if (victim == NULL || victim->valid)
            victim = e;
         continue;
      }
      if (keyed && e->ndesc == n && sig_equal(&e->sig, &in.sig) &&
          memcmp(e->desc, in.desc, n * sizeof(in.desc[0])) == 0) {
         memcpy(p, e->programs, sizeof(*p));
         e->lru = ++pc->clock;
         g4vk_stat_cmd(cmd, signature_hits, 1);
         return true;
      }
      if (victim == NULL || (victim->valid && e->lru < victim->lru))
         victim = e;
   }

   if (!get_programs(cmd, ds, &in, p))
      return false;
   if (!keyed)
      return true;
   /* memcpy, not an assignment: the padding is compared too. */
   memcpy(&victim->sig, &in.sig, sizeof(in.sig));
   victim->ndesc = n;
   memcpy(victim->desc, in.desc, n * sizeof(in.desc[0]));
   victim->reads_desc = false;
   victim->desc_serial = 0;
   memcpy(victim->programs, p, sizeof(*p));
   victim->lru = ++pc->clock;
   victim->valid = true;
   return true;
}
