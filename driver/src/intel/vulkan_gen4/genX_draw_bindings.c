/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_state.c; hasvk genX_state.c.
 *
 * The bindings of a draw: render-target SURFACE_STATEs, the VS and FS
 * binding tables with the SURFACE_STATEs of their descriptors (sampled
 * images, texel buffers, UBOs and storage buffers read as UBOs) and the
 * SAMPLER_STATE arrays with their border colours.
 *
 * SURFACE_STATEs of image and buffer views are copied from the templates
 * packed at view creation (struct g4vk_surface_template) where the view
 * has one; everything else is packed here.  Surfaces and binding tables
 * are packed in the pack scratch and committed in one write to the
 * write-combined state BO.  Application draws take what an earlier draw
 * of the same execbuf and state BO wrote from the binding cache (struct
 * g4vk_bind_cache, at the end of this file) when its inputs are equal.
 * A sampler array they write is shared by contents (emit_samplers): two
 * entries whose sets hold equal samplers point at one array, so the unit
 * states that point at it do not change when only the textures do. */

#include "genX_draw.h"

/* Sampler comparison: Vulkan returns 1 if ref <op> texel, the hardware 0
 * if texel <op> ref (crocus translate_shadow_func). */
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

/* The pack scratch for one SURFACE_STATE or binding table: nothing may be
 * pending there (viewports and units are committed or dropped before the
 * bindings, genX_draw.c pack_commit).
 */
static uint32_t *
bind_scratch(struct g4vk_cmd_buffer *cmd)
{
   if (cmd->pack.reloc_count != 0) {
      /* A driver bug: relocations of something never committed. */
      g4vk_cmd_invalid(cmd);
      g4vk_cmd_buffer_pack_reset(cmd);
   }
   return cmd->pack.scratch;
}

/* The SURFACE_STATE in @ss (the pack scratch), whose address dword holds
 * @delta as for a target at presumed offset 0 (g4vk_image_view_fill_surface,
 * the templates): relocated to @bo + @delta and committed at *@off, one
 * write into the write-combined map.
 */
static bool
commit_surface(struct g4vk_cmd_buffer *cmd, uint32_t *ss, struct g4vk_bo *bo,
               uint32_t delta, uint32_t *off)
{
   const struct isl_device *isl_dev =
      &g4vk_cmd_buffer_device(cmd)->physical->isl_dev;
   /* Gen4 Surface Base Address is the whole address dword. */
   uint32_t *addr = ss + isl_dev->ss.addr_offset / 4;
   *addr = g4vk_cmd_buffer_reloc(cmd, addr, bo, delta, false);
   return g4vk_cmd_buffer_state_commit(cmd, ss, isl_dev->ss.size,
                                       isl_dev->ss.align, off);
}

/* A null SURFACE_STATE (a NULL descriptor) at *@off. */
static bool
commit_null_surface(struct g4vk_cmd_buffer *cmd, uint32_t *ss, uint32_t *off)
{
   const struct isl_device *isl_dev =
      &g4vk_cmd_buffer_device(cmd)->physical->isl_dev;
   isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
   g4vk_stat_cmd(cmd, ss_packed, 1);
   return g4vk_cmd_buffer_state_commit(cmd, ss, isl_dev->ss.size,
                                       isl_dev->ss.align, off);
}

/* SURFACE_STATE at *@off for a sampled image view, or an input attachment
 * (@input_attachment: only the view's first level and its base layer plus
 * the multiview view being drawn).  NULL view: a null surface.  The view's
 * template (struct g4vk_surface_template) when it has one, else packed
 * now; both through g4vk_image_view_fill_surface, so the bytes are the
 * same.
 */
static bool
emit_texture_surface(struct g4vk_cmd_buffer *cmd,
                     const struct g4vk_image_view *view,
                     bool input_attachment, uint32_t *off)
{
   const struct isl_device *isl_dev =
      &g4vk_cmd_buffer_device(cmd)->physical->isl_dev;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   g4vk_stat_cmd(cmd, surface_states, 1);
   uint32_t *ss = bind_scratch(cmd);
   if (view == NULL)
      return commit_null_surface(cmd, ss, off);

   /* Under multiview an input attachment's layer is that of the view
    * being drawn: packed per draw.
    */
   const bool per_view = input_attachment && r->view_mask != 0;
   const struct g4vk_surface_template *t =
      input_attachment ? &view->ia_ss : &view->tex_ss;
   struct g4vk_bo *bo = NULL;
   uint32_t delta = 0;
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)) && !per_view &&
       t->state != G4VK_TEMPLATE_NONE) {
      if (t->state == G4VK_TEMPLATE_REFUSED) {
         refuse(cmd, t->refusal);
         return false;
      }
      memcpy(ss, t->dw, isl_dev->ss.size);
      bo = t->bo;
      delta = t->delta;
      g4vk_stat_cmd(cmd, ss_copied, 1);
   } else {
      const char *refusal =
         g4vk_image_view_fill_surface(isl_dev, ss, view, input_attachment,
                                      per_view ? r->layer_offset : 0,
                                      &bo, &delta);
      if (refusal != NULL) {
         refuse(cmd, refusal);
         return false;
      }
      g4vk_stat_cmd(cmd, ss_packed, 1);
   }
   return commit_surface(cmd, ss, bo, delta, off);
}

/* SURFACE_STATE at *@off for a uniform texel buffer view (NULL: a null
 * surface, whose ld returns zero); the view's template if it has one.
 */
static bool
emit_texel_buffer_surface(struct g4vk_cmd_buffer *cmd,
                          const struct g4vk_buffer_view *view, uint32_t *off)
{
   const struct isl_device *isl_dev =
      &g4vk_cmd_buffer_device(cmd)->physical->isl_dev;

   g4vk_stat_cmd(cmd, surface_states, 1);
   uint32_t *ss = bind_scratch(cmd);
   if (view == NULL)
      return commit_null_surface(cmd, ss, off);

   const struct g4vk_surface_template *t = &view->ss;
   struct g4vk_bo *bo = NULL;
   uint32_t delta = 0;
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)) &&
       t->state != G4VK_TEMPLATE_NONE) {
      if (t->state == G4VK_TEMPLATE_REFUSED) {
         refuse(cmd, t->refusal);
         return false;
      }
      memcpy(ss, t->dw, isl_dev->ss.size);
      bo = t->bo;
      delta = t->delta;
      g4vk_stat_cmd(cmd, ss_copied, 1);
   } else {
      const char *refusal =
         g4vk_buffer_view_fill_surface(isl_dev, ss, view, &bo, &delta);
      if (refusal != NULL) {
         refuse(cmd, refusal);
         return false;
      }
      g4vk_stat_cmd(cmd, ss_packed, 1);
   }
   return commit_surface(cmd, ss, bo, delta, off);
}

/* SURFACE_STATE at *@off for a UBO, or a storage buffer read as one: an
 * R32G32B32A32_FLOAT buffer of 16-byte entries, the range rounded up to
 * whole entries (the sampler ld of the FS and the data-port reads of the
 * VS and FS return the bits unchanged, see g4vk_nir_lower.c).  Every
 * message is bounded by the entry count: the data port's OWord block and
 * dual block reads check bounds with 16-byte elements whatever the pitch
 * (PRM G45 V4 5.10.2, 5.10.3), and the FS varying pull sends the entry
 * index (driver/patches/0003, gfx4_pull_offset_in_vec4s).  With crocus'
 * pitch of 1 and the range in bytes as the count, the data port's bound
 * was 16 times the range.  The rounded range stays inside the BO and the
 * memory bound to the buffer: the base is 64-byte aligned, the BO
 * page-sized, buffer sizes are rounded up to 16 (g4vk_memory.c).
 * *size: the bytes the shader may read (OpArrayLength).  Packed per draw:
 * range and dynamic offset are not properties of one object.
 */
static bool
emit_ubo_surface(struct g4vk_cmd_buffer *cmd,
                 const struct g4vk_descriptor *d,
                 const struct g4vk_descriptor_set_binding_layout *bl,
                 const struct g4vk_bind_entry *e,
                 const struct g4vk_descriptor_state *desc, uint32_t *size,
                 uint32_t *off)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_buffer *buffer = d->buffer.buffer;

   g4vk_stat_cmd(cmd, surface_states, 1);
   uint32_t *ss = bind_scratch(cmd);
   *size = 0;
   if (buffer == NULL || buffer->bo == NULL)
      return commit_null_surface(cmd, ss, off);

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
   if (range == 0)
      return commit_null_surface(cmd, ss, off);
   *size = (uint32_t)MIN2(range, UINT32_MAX);

   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, ss + isl_dev->ss.addr_offset / 4,
                            buffer->bo, buffer->offset + offset, false);
   isl_buffer_fill_state(isl_dev, ss,
                         .address = address,
                         .size_B = align64(range, 16),
                         .format = ISL_FORMAT_R32G32B32A32_FLOAT,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = 16,
                         .mocs = 0);
   g4vk_stat_cmd(cmd, ss_packed, 1);
   return g4vk_cmd_buffer_state_commit(cmd, ss, isl_dev->ss.size,
                                       isl_dev->ss.align, off);
}

/* The SURFACE_STATEs of @shader's surfaces (binding-table entries
 * surface_start onwards), by offset in @ss, with the buffer sizes by
 * surface slot in @sizes (zeroed by the caller).
 */
static bool
emit_stage_surfaces(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                    const struct g4vk_shader *shader, uint32_t *ss,
                    uint32_t *sizes)
{
   const struct g4vk_bind_map *map = &shader->bind;

   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (ds->internal_tex_ss != 0) {
         ss[i] = i == 1 && ds->internal_tex_ss2 ? ds->internal_tex_ss2 :
                                                  ds->internal_tex_ss;
         continue;
      }
      const struct g4vk_descriptor_set_binding_layout *bl;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, e, &bl);
      if (d == NULL)
         return false;

      bool ok;
      if (e->kind == G4VK_BIND_TEXTURE ||
          e->kind == G4VK_BIND_INPUT_ATTACHMENT) {
         ok = emit_texture_surface(cmd, d->image.image_view,
                                   e->kind == G4VK_BIND_INPUT_ATTACHMENT,
                                   &ss[i]);
      } else if (e->kind == G4VK_BIND_TEXEL_BUFFER) {
         ok = emit_texel_buffer_surface(cmd, d->buffer_view, &ss[i]);
         sizes[i] = d->buffer_view != NULL ? d->buffer_view->vk.elements : 0;
      } else {
         ok = emit_ubo_surface(cmd, d, bl, e, ds->desc, &sizes[i], &ss[i]);
      }
      if (!ok)
         return false;
   }
   return true;
}

/* Writes the binding table of one stage: [RT 0 .. surface_start - 1 (FS,
 * from @rt_ss)] + the shader's surfaces (@ss).  The VS passes @rt_ss NULL
 * and has no render-target slots.
 */
static bool
write_binding_table(struct g4vk_cmd_buffer *cmd,
                    const struct g4vk_shader *shader, const uint32_t *rt_ss,
                    const uint32_t *ss, uint32_t *bt_off, uint32_t *entries)
{
   const struct g4vk_bind_map *map = &shader->bind;
   const uint32_t count = map->surface_start + map->surface_count;

   *entries = count;
   *bt_off = 0;
   if (count == 0)
      return true;

   /* surface_start + surface_count <= G4VK_MAX_STAGE_SURFACES (checked at
    * shader creation): within the scratch.
    */
   STATIC_ASSERT(G4VK_MAX_STAGE_SURFACES <= G4VK_PACK_SCRATCH_DWORDS);
   uint32_t *bt = bind_scratch(cmd);
   for (uint32_t i = 0; i < map->surface_start; i++)
      bt[i] = rt_ss != NULL ? rt_ss[i] : 0;
   memcpy(bt + map->surface_start, ss, map->surface_count * 4);
   g4vk_stat_cmd(cmd, bt_emitted, 1);
   return g4vk_cmd_buffer_state_commit(cmd, bt, count * 4, 32, bt_off);
}

static void
pack_sampler(struct g4vk_cmd_buffer *cmd, uint32_t *dw,
             const struct g4vk_sampler *s, uint32_t used, bool cube_as_array,
             struct g4vk_address bc);

static inline bool
bind_entry_live(const struct g4vk_bind_cache *bc, uint64_t epoch)
{
   return epoch != 0 && epoch == bc->epoch;
}

/* G4VK_DEBUG=checkdirty (always in buildtype=debug), for a sampler array
 * shared by contents (emit_samplers): the array at e->off is in the current
 * state BO and holds @key, every dword but the Border Color Pointer bits
 * (dword 2, 31:5), and each border colour it was written with holds the
 * colour of @key.  Aborts otherwise.
 */
static void ATTRIBUTE_NOINLINE
check_shared_samplers(const struct g4vk_cmd_buffer *cmd,
                      const struct g4vk_samp_cache_entry *e,
                      const struct g4vk_samp_key *key)
{
   bool ok = e->state_bo == cmd->state_bo && e->state_bo != NULL;
   const char *map = ok ? (const char *)cmd->state_bo->bo->map : NULL;
   for (uint32_t i = 0; ok && i < key->count; i++) {
      uint32_t dw[G4VK_SAMPLER_STATE_DWORDS], bc[4];
      memcpy(dw, map + e->off + i * sizeof(dw), sizeof(dw));
      memcpy(bc, map + e->bc_off[i], sizeof(bc));
      const uint32_t *k = key->dw + i * G4VK_SAMPLER_STATE_DWORDS;
      ok = dw[0] == k[0] && dw[1] == k[1] && (dw[2] & 0x1f) == k[2] &&
           dw[3] == k[3] && memcmp(bc, key->border[i], sizeof(bc)) == 0;
   }
   if (!ok) {
      mesa_loge("g4vk: checkdirty: a shared sampler array (offset %u) does "
                "not hold the samplers in force (genX_draw_bindings.c "
                "emit_samplers)", e->off);
      abort();
   }
}

/* SAMPLER_STATE array of one stage, each with its border colour
 * (crocus_upload_sampler_state, GFX_VER < 6 branch).  @share (application
 * draws through the binding cache, not G4VK_DEBUG=nosamplershare): an
 * array with the same contents written earlier in this binding-cache
 * epoch is used again instead (struct g4vk_samp_cache_entry).
 */
static bool
emit_samplers(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              const struct g4vk_shader *shader, bool share, uint32_t *off)
{
   const struct g4vk_bind_map *map = &shader->bind;
   *off = 0;
   if (map->sampler_count == 0)
      return true;

   /* Cube views sampled as 2D arrays (cube_view_as_array) need CLAMP, the
    * native cube layout CUBE (seamless); a shader with one of the former
    * bound uses CLAMP for all its cube samplers (the sampler and texture of
    * a lookup are not paired here), and its native cubes then filter
    * without crossing face edges.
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
      float border[4];
   } samplers[G4VK_MAX_STAGE_SAMPLERS];
   STATIC_ASSERT(GENX(SAMPLER_STATE_length) == G4VK_SAMPLER_STATE_DWORDS);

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
      float *border = samplers[i].border;
      memset(border, 0, sizeof(samplers[i].border));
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
   }

   /* Sharing: the array of an earlier draw of this epoch with the same
    * contents.  Its offset is reused and nothing is written, so the unit
    * states that point at it (VS_STATE, WM_STATE) stay the same; an offset
    * is never given other contents within an epoch (state BOs only grow),
    * and the epoch ends with the state BO, so a new state BO gets its own
    * copy.
    */
   struct g4vk_samp_key key;
   key.count = 0;
   struct g4vk_samp_cache_entry *victim = NULL;
   if (share) {
      key.count = map->sampler_count;
      for (uint32_t i = 0; i < map->sampler_count; i++) {
         memcpy(key.border[i], samplers[i].border, sizeof(key.border[i]));
         pack_sampler(cmd, key.dw + i * GENX(SAMPLER_STATE_length),
                      samplers[i].s, map->samplers[i].flags, cube_as_array,
                      g4vk_abs(0));
      }
      const size_t dw_bytes =
         map->sampler_count * GENX(SAMPLER_STATE_length) * 4;
      const size_t bc_bytes = map->sampler_count * sizeof(key.border[0]);
      struct g4vk_bind_cache *bc = &cmd->state.bind_cache;
      for (uint32_t i = 0; i < G4VK_SAMP_CACHE_ENTRIES; i++) {
         struct g4vk_samp_cache_entry *e = &bc->samp[i];
         if (!bind_entry_live(bc, e->epoch)) {
            if (victim == NULL || bind_entry_live(bc, victim->epoch))
               victim = e;
            continue;
         }
         if (e->key.count == key.count &&
             memcmp(e->key.dw, key.dw, dw_bytes) == 0 &&
             memcmp(e->key.border, key.border, bc_bytes) == 0) {
            if (MESA_DEBUG || unlikely(g4vk_debug & G4VK_DEBUG_CHECKDIRTY))
               check_shared_samplers(cmd, e, &key);
            e->lru = ++bc->clock;
            *off = e->off;
            g4vk_stat_cmd(cmd, samp_shared, 1);
            return true;
         }
         if (victim == NULL ||
             (bind_entry_live(bc, victim->epoch) && e->lru < victim->lru))
            victim = e;
      }
   }

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const float *border = samplers[i].border;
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
   g4vk_stat_cmd(cmd, samp_emitted, 1);

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      pack_sampler(cmd, dw + i * GENX(SAMPLER_STATE_length), samplers[i].s,
                   map->samplers[i].flags, cube_as_array,
                   g4vk_state_addr(cmd, samplers[i].bc_off));
   }

   if (victim != NULL) {
      struct g4vk_bind_cache *bc = &cmd->state.bind_cache;
      victim->key.count = key.count;
      memcpy(victim->key.dw, key.dw,
             map->sampler_count * GENX(SAMPLER_STATE_length) * 4);
      memcpy(victim->key.border, key.border,
             map->sampler_count * sizeof(key.border[0]));
      victim->off = *off;
      victim->state_bo = cmd->state_bo;
      for (uint32_t i = 0; i < map->sampler_count; i++)
         victim->bc_off[i] = samplers[i].bc_off;
      victim->epoch = bc->epoch;
      victim->lru = ++bc->clock;
   }
   return true;
}

/* One SAMPLER_STATE at @dw for @s (NULL: disabled), used as @used
 * (G4VK_SAMPLER_USED_*), its border colour at @bc (an absolute 0 for the
 * contents key of sampler sharing: no relocation).
 */
static void
pack_sampler(struct g4vk_cmd_buffer *cmd, uint32_t *dw,
             const struct g4vk_sampler *s, uint32_t used, bool cube_as_array,
             struct g4vk_address bc)
{
   g4vk_pack(cmd, GENX(SAMPLER_STATE), dw, samp) {
      samp.BorderColorPointer = bc;
      if (s == NULL) {
         samp.SamplerDisable = true;
         continue;
      }
      /* Lookups the emulation reads with ld only (G4VK_SAMPLER_USED_FETCH):
       * the filters are not used, NEAREST keeps the state within what the
       * G45 can filter (24/32-bit depth formats).
       */
      const bool fetch = used & G4VK_SAMPLER_USED_FETCH;
      const bool min_linear = !fetch && s->min_filter == VK_FILTER_LINEAR;
      const bool mag_linear = !fetch && s->mag_filter == VK_FILTER_LINEAR;
      samp.MinModeFilter = min_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
      samp.MagModeFilter = mag_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
      samp.MaximumAnisotropy = RATIO21;
      if (!fetch && s->anisotropy_enable && s->max_anisotropy >= 2.0f) {
         /* crocus_upload_sampler_state(). */
         if (min_linear)
            samp.MinModeFilter = MAPFILTER_ANISOTROPIC;
         if (mag_linear)
            samp.MagModeFilter = MAPFILTER_ANISOTROPIC;
         samp.MaximumAnisotropy =
            MIN2(((uint32_t)s->max_anisotropy - 2) / 2, RATIO161);
      }
      samp.MipModeFilter =
         !fetch && s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? MIPFILTER_LINEAR
                                                         : MIPFILTER_NEAREST;
      samp.TCXAddressControlMode = translate_wrap(s->vk.address_mode_u);
      samp.TCYAddressControlMode = translate_wrap(s->vk.address_mode_v);
      samp.TCZAddressControlMode = translate_wrap(s->vk.address_mode_w);
      if (used & G4VK_SAMPLER_USED_CUBE) {
         /* Vulkan cube sampling is seamless and ignores the address modes;
          * before Haswell only CUBE and CLAMP are valid for cube maps, the
          * same on all three coordinates (crocus SAMP_CUBE_CUBE /
          * SAMP_CUBE_CLAMP).  Measured on G45: REPEAT on a cube hangs, and
          * so does CUBE with a shadow compare.  Native cube-layout views
          * use CUBE.  CLAMP: cube views sampled as 2D arrays (inside a
          * face; the edges are filtered in the shader, g4vk_nir_tex.c) and
          * the fetch class (texels read by direction on the native layout,
          * always inside the face the direction selects).
          */
         const uint32_t mode = fetch || cube_as_array ? TCM_CLAMP : TCM_CUBE;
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
      if (s->compare_enable && !fetch)
         samp.ShadowFunction = translate_shadow_func(s->compare_op);
      samp.LODPreClampEnable = true;
      /* The fetch class reads texels at the LOD the shader computed
       * (sample_l of the native cube layout, g4vk_nir_tex.c native_fetch;
       * ld ignores the sampler): no bias, no clamp.
       */
      samp.MinLOD = fetch ? 0.0f : CLAMP(s->min_lod, 0.0f, 13.0f);
      samp.MaxLOD = fetch ? 13.0f : CLAMP(s->max_lod, 0.0f, 13.0f);
      samp.TextureLODBias = fetch ? 0.0f : CLAMP(s->mip_lod_bias, -16.0f, 15.0f);
   }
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

/* The inputs of the render-target surfaces of FS binding-table slots 0 ..
 * @count-1: attachments, write masks and blending, and for the null surfaces
 * (slots nothing is rendered to) the depth buffer or the size.
 */
static void
rt_key(const struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
       uint32_t count, bool dual_src, struct g4vk_rt_key *key)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   memset(key, 0, sizeof(*key));
   key->count = count;
   key->dual_src = dual_src;
   key->logic_op = ds->logic_op_enable;
   for (uint32_t i = 0; i < MIN2(count, ds->rt_count); i++) {
      if (ds->rt_src[i] < 0)
         continue;
      const struct g4vk_attachment *rt = &r->color[ds->rt_src[i]];
      if (rt->image == NULL)
         continue;
      key->rt[i].image = rt->image;
      key->rt[i].format = rt->format;
      key->rt[i].level = rt->level;
      key->rt[i].layer = rt->layer + r->layer_offset;
      key->rt[i].write_mask = ds->write_mask[i];
      key->rt[i].blend_enable = ds->blend_enable[i];
   }
   if (r->ds.image != NULL) {
      key->ds_image = r->ds.image;
      key->ds_level = r->ds.level;
      key->ds_layer = r->ds.layer + r->layer_offset;
      /* A depth layer redirected to its layer-0 temporary
       * (ds_redirect_begin): the depth buffer is the temporary at level 0,
       * element 0 (emit_framebuffer), and so is the null surface.
       */
      for (uint32_t d = 0; d < r->ds_redirect_count; d++) {
         if (r->ds_redirect[d].layer == key->ds_layer) {
            key->ds_image = r->ds_redirect[d].temp;
            key->ds_level = 0;
            key->ds_layer = 0;
            break;
         }
      }
   }
   key->width = r->width;
   key->height = r->height;
   key->samples = r->samples;
}

/* The null SURFACE_STATE of @key in @ss.  With a depth buffer: its level-0
 * size, LOD and Minimum Array Element, as crocus emit_null_fb_surface().  A
 * null render target at array element 0 with depth at a later layer hangs
 * G45 in a depth-only draw (measured; artifacts/m5a/hangs).
 */
static void
pack_null_rt_surface(const struct isl_device *isl_dev,
                     const struct g4vk_rt_key *key, void *ss)
{
   const struct g4vk_image *dsi = key->ds_image;
   struct isl_surf face;
   uint64_t face_off;
   uint32_t fx, fy;
   if (dsi == NULL) {
      const uint32_t scale = key->samples == 4 ? 2 : 1;
      isl_null_fill_state(isl_dev, ss,
                          .size = isl_extent3d(MAX2(key->width, 1) * scale,
                                               MAX2(key->height, 1) * scale,
                                               1));
   } else if (face_image_surf(isl_dev, dsi, key->ds_level, key->ds_layer,
                              &face, &face_off, &fx, &fy)) {
      /* Depth on a cube face: a single-image 2D depth buffer at the tile of
       * the face, grown by the position of the face in that tile
       * (emit_framebuffer: reached through Depth Coordinate Offset or, when
       * that is not 8-pixel aligned, through the drawing rectangle origin).
       * The null surface takes the Width and Height 3DSTATE_DEPTH_BUFFER
       * has in both cases (PRM Vol. 4 SURFACE_STATE Surface Type: they
       * "must match the depth buffer's corresponding state for all render
       * target surfaces, including null").
       */
      isl_null_fill_state(isl_dev, ss,
                          .size = isl_extent3d(
                             face.logical_level0_px.width + fx,
                             face.logical_level0_px.height + fy, 1));
   } else {
      isl_null_fill_state(isl_dev, ss,
                          .size = isl_extent3d(
                             dsi->surf.logical_level0_px.width,
                             dsi->surf.logical_level0_px.height, 1),
                          .levels = key->ds_level,
                          .minimum_array_element = key->ds_layer);
   }
}

/* The SURFACE_STATE of render target @i of @key, which has an image, in
 * @ss, with the address dword holding *@delta; the caller adds the
 * relocation of *@bo + *@delta (as g4vk_image_view_fill_surface).  NULL, or
 * what is refused.  Takes neither the command buffer nor the draw state, so
 * that the surface depends on nothing but the key.
 */
static const char *
pack_rt_surface(const struct isl_device *isl_dev,
                const struct g4vk_rt_key *key, uint32_t i, void *ss,
                struct g4vk_bo **bo, uint32_t *delta)
{
   const struct g4vk_image *image = key->rt[i].image;
   const enum isl_format format = g4vk_get_surface_format(key->rt[i].format);
   struct isl_view view = {
      .format = format,
      .base_level = key->rt[i].level,
      .levels = 1,
      .base_array_layer = key->rt[i].layer,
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
      if ((x_sa != 0 || y_sa != 0) && face.tiling == ISL_TILING_LINEAR)
         return "rendering to a face of a linear cube image";
      view.base_level = 0;
      view.base_array_layer = 0;
   }
   /* Logic ops hang or misrender on anything but UNORM (G45 PRM Vol. 2
    * 9.1.11); the feature is not claimed, internal use only.
    */
   if (key->logic_op &&
       (isl_format_get_layout(format)->channels.r.type != ISL_UNORM ||
        isl_format_is_srgb(format)))
      return "logic ops on non-UNORM render targets";
   /* The colour write mask and blend enable live in SURFACE_STATE on Gen4.
    * Integer formats are never blended (Vulkan ignores blending for them);
    * a logic op replaces blending.  A dual-source FS always blends RT 0
    * (see dummy_blend).
    */
   const bool blend = (key->rt[i].blend_enable || (key->dual_src && i == 0)) &&
                      !key->logic_op && !isl_format_has_int_channel(format);
   *bo = image->bo;
   *delta = image->offset + offset_B;
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &view,
                       .address = *delta,
                       .mocs = 0,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .write_disables = write_disables(key->rt[i].write_mask),
                       .blend_enable = blend);
   return NULL;
}

/* The render-target SURFACE_STATEs of @key, by offset in @ss_off; the null
 * slots share one.  @cmd only receives them (state space, relocations,
 * errors): what they hold comes from @key.
 */
static bool
emit_rt_surfaces(struct g4vk_cmd_buffer *cmd, const struct g4vk_rt_key *key,
                 uint32_t *ss_off)
{
   const struct isl_device *isl_dev =
      &g4vk_cmd_buffer_device(cmd)->physical->isl_dev;

   uint32_t null_ss = 0;
   for (uint32_t i = 0; i < key->count; i++) {
      const bool null = key->rt[i].image == NULL;
      if (null && null_ss != 0) {
         ss_off[i] = null_ss;
         continue;
      }

      uint32_t *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                                 isl_dev->ss.align,
                                                 &ss_off[i]);
      if (ss == NULL)
         return false;
      g4vk_stat_cmd(cmd, surface_states, 1);
      g4vk_stat_cmd(cmd, ss_packed, 1);

      if (null) {
         pack_null_rt_surface(isl_dev, key, ss);
         null_ss = ss_off[i];
         continue;
      }
      struct g4vk_bo *bo;
      uint32_t delta;
      const char *refusal = pack_rt_surface(isl_dev, key, i, ss, &bo, &delta);
      if (refusal != NULL) {
         refuse(cmd, refusal);
         return false;
      }
      /* Gen4 Surface Base Address is the whole address dword. */
      uint32_t *addr = ss + isl_dev->ss.addr_offset / 4;
      *addr = g4vk_cmd_buffer_reloc(cmd, addr, bo, delta, true);
   }
   return true;
}

/* ------------------------------------------------------------------------
 * Binding cache (struct g4vk_bind_cache).  An application draw reuses the
 * binding table, resource SURFACE_STATEs and sampler array of an earlier
 * draw of the same stage whose key (struct g4vk_bind_key) is equal, and
 * the render-target SURFACE_STATEs of an earlier draw with an equal
 * struct g4vk_rt_key; when only the render targets differ, the FS gets a
 * new binding table pointing at the cached resource surfaces.  Reused
 * state is never rewritten, only pointed at again.
 *
 * Why the key covers the contents:
 * - The surfaces and samplers are made from the descriptors in the bound
 *   sets the bind map refers to, the dynamic offsets of those sets, and
 *   immutable objects: the shader's bind map, image views, buffer views,
 *   samplers, buffers and images with their memory binding (bound once,
 *   before a view is created or a descriptor is used).
 * - The descriptors are read here, at record time.  A set's contents
 *   change only through vkUpdateDescriptorSets (writes, copies),
 *   vkUpdateDescriptorSetWithTemplate and allocation, and each of those
 *   gives the set a new serial (g4vk_descriptor_set.c); a set freed and a
 *   new one allocated at the same address get different serials.  Vulkan
 *   makes a command buffer invalid when a set bound in it is updated or
 *   freed (no update-after-bind or push descriptors are exposed), so
 *   within a valid recording (set, serial) never changes anyway; the
 *   serial makes the invalid cases behave as without the cache too.
 * - Input attachments under multiview read the layer of the view being
 *   drawn: part of the key.
 * - The render-target surfaces are packed from struct g4vk_rt_key alone
 *   (the rendering's attachments and the draw's write masks, blend enables,
 *   logic op and dual-source blending).
 * Validity: the offsets point into the current state BO and execbuf, so
 * every entry belongs to an epoch that g4vk_cmd_buffer_invalidate_gfx()
 * ends.  Internal draws (their own descriptor state or internal textures)
 * take the uncached path and leave the entries alone; their state lands
 * at new offsets and does not touch what the entries point at.
 * ------------------------------------------------------------------------ */

/* The key of @shader's resources for this draw.  False: not cacheable
 * (a set the bind map refers to is not bound, and the uncached path then
 * refuses the draw as before; or more surfaces or dynamic offsets than an
 * entry holds).
 */
static bool
bind_key(const struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
         const struct g4vk_shader *shader, struct g4vk_bind_key *key)
{
   const struct g4vk_bind_map *map = &shader->bind;
   const struct g4vk_descriptor_state *desc = ds->desc;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   if (map->surface_count > G4VK_BIND_CACHE_SURFACES)
      return false;
   memset(key, 0, offsetof(struct g4vk_bind_key, dyn));
   key->shader = shader;

   uint32_t sets = 0;
   bool input_attachment = false;
   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (e->set >= G4VK_MAX_SETS)
         return false;
      sets |= 1u << e->set;
      input_attachment |= e->kind == G4VK_BIND_INPUT_ATTACHMENT;
   }
   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_bind_entry *e = &map->samplers[i];
      if (e->set == G4VK_BIND_SET_INTERNAL)
         continue;
      if (e->set >= G4VK_MAX_SETS)
         return false;
      sets |= 1u << e->set;
   }
   if (input_attachment && r->view_mask != 0)
      key->layer = r->layer_offset + 1;

   u_foreach_bit(s, sets) {
      const struct g4vk_descriptor_set *set = desc->sets[s];
      if (set == NULL)
         return false;
      key->sets[s].set = set;
      key->sets[s].serial = set->serial;
      /* (vkCmdBindDescriptorSets accepts at most G4VK_MAX_DYNAMIC_BUFFERS
       * per set.)
       */
      const uint32_t n = MIN2(set->layout->vk.dynamic_descriptor_count,
                              G4VK_MAX_DYNAMIC_BUFFERS);
      if (key->ndyn + n > G4VK_BIND_CACHE_DYN)
         return false;
      memcpy(&key->dyn[key->ndyn], desc->dynamic_offsets[s], n * 4);
      key->ndyn += n;
   }
   return true;
}

static bool
bind_key_equal(const struct g4vk_bind_key *a, const struct g4vk_bind_key *b)
{
   return memcmp(a, b, offsetof(struct g4vk_bind_key, dyn)) == 0 &&
          memcmp(a->dyn, b->dyn, a->ndyn * 4) == 0;
}

static struct g4vk_bind_cache_entry *
bind_cache_find(struct g4vk_bind_cache *bc, uint32_t stage,
                const struct g4vk_bind_key *key)
{
   for (uint32_t i = 0; i < G4VK_BIND_CACHE_ENTRIES; i++) {
      struct g4vk_bind_cache_entry *e = &bc->stage[stage][i];
      if (bind_entry_live(bc, e->epoch) && e->key.shader == key->shader &&
          bind_key_equal(&e->key, key)) {
         e->lru = ++bc->clock;
         return e;
      }
   }
   return NULL;
}

/* A dead entry, else the least recently used one. */
static struct g4vk_bind_cache_entry *
bind_cache_victim(struct g4vk_bind_cache *bc, uint32_t stage)
{
   struct g4vk_bind_cache_entry *victim = &bc->stage[stage][0];
   for (uint32_t i = 0; i < G4VK_BIND_CACHE_ENTRIES; i++) {
      struct g4vk_bind_cache_entry *e = &bc->stage[stage][i];
      if (!bind_entry_live(bc, e->epoch))
         return e;
      if (e->lru < victim->lru)
         victim = e;
   }
   return victim;
}

/* The render-target SURFACE_STATEs of the FS's slots, reused when an
 * earlier draw of this epoch had an equal struct g4vk_rt_key.  *@rt_id
 * identifies them (unique within the command buffer, never 0); *@reused:
 * nothing was written.
 */
static bool
emit_rt_surfaces_cached(struct g4vk_cmd_buffer *cmd,
                        const struct draw_state *ds, uint32_t count,
                        bool dual_src, uint32_t *rt_ss, uint64_t *rt_id,
                        bool *reused)
{
   struct g4vk_bind_cache *bc = &cmd->state.bind_cache;
   struct g4vk_rt_key key;
   rt_key(cmd, ds, count, dual_src, &key);

   /* Found, or replace a dead entry, else the least recently used. */
   struct g4vk_rt_cache_entry *victim = NULL;
   for (uint32_t i = 0; i < G4VK_RT_CACHE_ENTRIES; i++) {
      struct g4vk_rt_cache_entry *e = &bc->rt[i];
      if (!bind_entry_live(bc, e->epoch)) {
         if (victim == NULL || bind_entry_live(bc, victim->epoch))
            victim = e;
         continue;
      }
      if (memcmp(&e->key, &key, sizeof(key)) == 0) {
         memcpy(rt_ss, e->ss, count * 4);
         *rt_id = e->id;
         e->lru = ++bc->clock;
         g4vk_stat_cmd(cmd, ss_reused, count);
         *reused = true;
         return true;
      }
      if (victim == NULL ||
          (bind_entry_live(bc, victim->epoch) && e->lru < victim->lru))
         victim = e;
   }

   *reused = false;
   if (!emit_rt_surfaces(cmd, &key, rt_ss))
      return false;
   memcpy(&victim->key, &key, sizeof(key));
   memcpy(victim->ss, rt_ss, count * 4);
   victim->id = ++bc->rt_ids;
   victim->epoch = bc->epoch;
   victim->lru = ++bc->clock;
   *rt_id = victim->id;
   return true;
}

/* The binding table of a cached stage entry for render-target surfaces
 * @rt_id: one written before (*@reused), else a new one, remembered
 * first.
 */
static bool
cached_binding_table(struct g4vk_cmd_buffer *cmd,
                     struct g4vk_bind_cache_entry *e,
                     const struct g4vk_shader *shader, const uint32_t *rt_ss,
                     uint64_t rt_id, uint32_t *bt_off, uint32_t *entries,
                     bool *reused)
{
   const struct g4vk_bind_map *map = &shader->bind;
   const uint32_t count = map->surface_start + map->surface_count;
   *reused = true;
   if (count == 0) {
      /* No table (write_binding_table writes none either). */
      *bt_off = 0;
      *entries = 0;
      return true;
   }
   for (uint32_t t = 0; t < G4VK_BIND_CACHE_TABLES; t++) {
      if (e->tables[t].bt != 0 && e->tables[t].rt_id == rt_id) {
         *bt_off = e->tables[t].bt;
         *entries = count;
         g4vk_stat_cmd(cmd, bt_reused, 1);
         return true;
      }
   }
   *reused = false;
   if (!write_binding_table(cmd, shader, rt_ss, e->ss, bt_off, entries))
      return false;
   for (uint32_t t = G4VK_BIND_CACHE_TABLES - 1; t > 0; t--)
      e->tables[t] = e->tables[t - 1];
   e->tables[0].rt_id = rt_id;
   e->tables[0].bt = *bt_off;
   return true;
}

static bool
emit_bindings_cached(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                     const struct draw_programs *p, struct draw_bindings *out)
{
   struct g4vk_bind_cache *bc = &cmd->state.bind_cache;
   const struct g4vk_shader *shaders[2] = { ds->vs, ds->fs };
   uint32_t *sizes[2] = { out->vs_sizes, out->fs_sizes };
   uint32_t *bt[2] = { &out->vs_bt, &out->fs_bt };
   uint32_t *bt_count[2] = { &out->vs_bt_count, &out->fs_bt_count };
   uint32_t *samp[2] = { &out->vs_samp, &out->fs_samp };
   const bool share = !(g4vk_debug & G4VK_DEBUG_NOSAMPLERSHARE);

   /* Render targets first, as on the uncached path (the refusals come in
    * the same order).
    */
   uint32_t rt_ss[G4VK_MAX_RTS];
   uint64_t rt_id;
   bool rt_reused;
   const uint32_t rt_count = ds->fs->bind.surface_start;
   assert(rt_count <= G4VK_MAX_RTS);
   if (!emit_rt_surfaces_cached(cmd, ds, rt_count, p->fs_pd->dual_src_blend,
                                rt_ss, &rt_id, &rt_reused))
      return false;

   struct g4vk_bind_key key[2];
   struct g4vk_bind_cache_entry *hit[2];
   bool keyed[2];
   for (uint32_t s = 0; s < 2; s++) {
      keyed[s] = bind_key(cmd, ds, shaders[s], &key[s]);
      hit[s] = keyed[s] ? bind_cache_find(bc, s, &key[s]) : NULL;
   }

   /* The stages not found: surfaces of both, then samplers of both, the
    * order of the uncached path.  A stage found had none of these
    * refusals when it was built from the same inputs.
    */
   uint32_t ss[2][G4VK_MAX_STAGE_SURFACES];
   for (uint32_t s = 0; s < 2; s++) {
      if (hit[s] != NULL)
         continue;
      memset(sizes[s], 0, sizeof(out->vs_sizes));
      if (!emit_stage_surfaces(cmd, ds, shaders[s], ss[s], sizes[s]))
         return false;
   }
   for (uint32_t s = 0; s < 2; s++) {
      if (hit[s] == NULL &&
          !emit_samplers(cmd, ds, shaders[s], share, samp[s]))
         return false;
   }

   bool all_reused = rt_reused;
   for (uint32_t s = 0; s < 2; s++) {
      const struct g4vk_bind_map *map = &shaders[s]->bind;
      /* The FS table includes the render-target slots. */
      const uint32_t *table_rt = s == 1 ? rt_ss : NULL;
      const uint64_t table_rt_id = s == 1 && map->surface_start > 0 ? rt_id : 0;
      struct g4vk_bind_cache_entry *e = hit[s];
      if (e != NULL) {
         /* bind_key: surface_count <= G4VK_BIND_CACHE_SURFACES. */
         memset(sizes[s], 0, sizeof(out->vs_sizes));
         memcpy(sizes[s], e->sizes, map->surface_count * 4);
         *samp[s] = e->samp;
         g4vk_stat_cmd(cmd, ss_reused, map->surface_count);
         if (map->sampler_count > 0)
            g4vk_stat_cmd(cmd, samp_reused, 1);
         bool reused;
         if (!cached_binding_table(cmd, e, shaders[s], table_rt, table_rt_id,
                                   bt[s], bt_count[s], &reused))
            return false;
         all_reused &= reused;
         continue;
      }

      all_reused = false;
      if (!write_binding_table(cmd, shaders[s], table_rt, ss[s], bt[s],
                               bt_count[s]))
         return false;
      if (!keyed[s])
         continue;
      e = bind_cache_victim(bc, s);
      memcpy(&e->key, &key[s], offsetof(struct g4vk_bind_key, dyn) +
                               key[s].ndyn * 4);
      memcpy(e->ss, ss[s], map->surface_count * 4);
      memcpy(e->sizes, sizes[s], map->surface_count * 4);
      e->samp = *samp[s];
      memset(e->tables, 0, sizeof(e->tables));
      e->tables[0].rt_id = table_rt_id;
      e->tables[0].bt = *bt[s];
      e->epoch = bc->epoch;
      e->lru = ++bc->clock;
   }
   if (all_reused)
      g4vk_stat_cmd(cmd, skip_bindings, 1);
   return true;
}

/* As before the binding cache: everything packed for this draw.  Internal
 * draws, and every draw with G4VK_DEBUG=nobindcache.
 */
static bool
emit_bindings_uncached(struct g4vk_cmd_buffer *cmd,
                       const struct draw_state *ds,
                       const struct draw_programs *p,
                       struct draw_bindings *out)
{
   uint32_t rt_ss[G4VK_MAX_RTS];
   uint32_t ss[G4VK_MAX_STAGE_SURFACES];
   assert(ds->fs->bind.surface_start <= G4VK_MAX_RTS);
   struct g4vk_rt_key key;
   rt_key(cmd, ds, ds->fs->bind.surface_start, p->fs_pd->dual_src_blend, &key);
   if (!emit_rt_surfaces(cmd, &key, rt_ss))
      return false;
   memset(out->vs_sizes, 0, sizeof(out->vs_sizes));
   memset(out->fs_sizes, 0, sizeof(out->fs_sizes));
   return emit_stage_surfaces(cmd, ds, ds->vs, ss, out->vs_sizes) &&
          write_binding_table(cmd, ds->vs, NULL, ss, &out->vs_bt,
                              &out->vs_bt_count) &&
          emit_stage_surfaces(cmd, ds, ds->fs, ss, out->fs_sizes) &&
          write_binding_table(cmd, ds->fs, rt_ss, ss, &out->fs_bt,
                              &out->fs_bt_count) &&
          emit_samplers(cmd, ds, ds->vs, false, &out->vs_samp) &&
          emit_samplers(cmd, ds, ds->fs, false, &out->fs_samp);
}

bool
genX(draw_emit_bindings)(struct g4vk_cmd_buffer *cmd,
                         const struct draw_state *ds,
                         const struct draw_programs *p,
                         struct draw_bindings *out)
{
   /* Application draws: the bound descriptor sets, no internal texture. */
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOBINDCACHE)) &&
       ds->desc == &cmd->state.desc && ds->internal_tex_ss == 0)
      return emit_bindings_cached(cmd, ds, p, out);
   return emit_bindings_uncached(cmd, ds, p, out);
}
