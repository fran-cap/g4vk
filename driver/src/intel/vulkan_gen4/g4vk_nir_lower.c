/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Descriptor and push-constant lowering at shader creation (shape after
 * hasvk's anv_nir_apply_pipeline_layout() and anv_nir_compute_push_layout(),
 * reduced to what Gen4 offers):
 *
 *  - UBOs: vulkan_resource_index / reindex / load_vulkan_descriptor become
 *    (binding-table index, 0) pairs, so nir_lower_explicit_io produces
 *    load_ubo with a binding-table index, which elk turns into pull-constant
 *    reads through a buffer SURFACE_STATE (sampler or data-port messages),
 *    except the constant-offset ranges a variant pushes into CURBE
 *    (g4vk_nir_ubo_push_candidates at the end of this file, genX_draw.c
 *    "UBO range push").
 *  - Sampled images and samplers: texture_index is the binding-table index
 *    of the image, sampler_index the index in the stage's SAMPLER_STATE
 *    array; the deref sources are removed.
 *  - Push constants: load_push_constant becomes load_uniform; the variant
 *    compile gives every uniform dword a G4VK_PARAM_PUSH parameter, and the
 *    draw fills CURBE from the variant's (possibly reordered) param array.
 *
 *  - Storage reads (docs/design/m5b-cpu-compute-storage-msaa.md section 2;
 *    vertexPipelineStoresAndAtomics and fragmentStoresAndAtomics are off,
 *    so VS/FS only read): load_ssbo becomes load_ubo on a buffer
 *    SURFACE_STATE of the storage buffer, get_ssbo_size a driver uniform;
 *    imageLoad a txf and imageSize a txs on a sampled-view surface of the
 *    storage image or a SURFTYPE_BUFFER of the storage texel buffer.  The
 *    FS reads (sampler ld on R32G32B32A32_FLOAT / R32_FLOAT surfaces) and
 *    the VS's data-port reads return every 32-bit pattern unchanged,
 *    NaN payloads, signed zeros and denormals included (measured:
 *    scratchpad hand test m5bhand, all 64 patterns on both paths).
 *  - VS and FS: a load_ubo at a dynamic offset reads 16-byte aligned vec4s
 *    and selects the components in the shader (align_ubo_load: the VS pull
 *    load ignores the low offset bits, the FS one would fetch past the
 *    bound range).
 *
 * Everything the shader refers to is recorded in struct g4vk_bind_map;
 * genX_draw.c builds the binding table and samplers from it per draw.
 * Refused: storage writes and atomics, storage cube images, multisampled
 * images, dynamically indexed image/sampler arrays (the matching features
 * are not claimed).  textureGather, textureQueryLod, cube lookups, shadow
 * compares on cube or array textures and integer textureLod/Grad in the VS
 * are emulated per variant (g4vk_nir_tex.c; see lower_tex).
 */

#include "g4vk_private.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/elk/elk_compiler.h"

struct lower_state {
   const struct vk_shader_compile_info *info;
   struct g4vk_bind_map *map;
   const char *error;
   uint32_t push_end;   /* bytes of push constants read */
   bool uses_view_index;
   /* Phase 0 lowers textures and images, phase 1 everything else, so that
    * texture surfaces come first in the binding table (elk's sampler key
    * covers indices below ELK_MAX_SAMPLERS).
    */
   unsigned phase;
};

/* Placeholder uniform bases, moved after the push constants once their
 * size is known (place_driver_uniforms).
 */
#define VIEW_INDEX_PLACEHOLDER  0x1000u
#define BUFFER_SIZE_PLACEHOLDER 0x2000u

static const struct g4vk_descriptor_set_binding_layout *
binding_layout(const struct lower_state *st, uint32_t set, uint32_t binding)
{
   if (set >= st->info->set_layout_count || st->info->set_layouts[set] == NULL)
      return NULL;

   const struct g4vk_descriptor_set_layout *layout =
      container_of(st->info->set_layouts[set],
                   struct g4vk_descriptor_set_layout, vk);
   if (binding >= layout->binding_count)
      return NULL;
   return &layout->bindings[binding];
}

/* Index in the surface (or sampler) list of the first of @count entries
 * (kind, set, binding, element .. element + count - 1), appended if not
 * present; -1 (and st->error) when the stage runs out of entries.
 */
static int
map_add(struct lower_state *st, enum g4vk_bind_kind kind, uint32_t set,
        uint32_t binding, uint32_t element, uint32_t count)
{
   struct g4vk_bind_map *map = st->map;
   struct g4vk_bind_entry *list;
   uint32_t *n, max;

   if (kind == G4VK_BIND_SAMPLER) {
      list = map->samplers;
      n = &map->sampler_count;
      max = G4VK_MAX_STAGE_SAMPLERS;
   } else {
      list = map->surfaces;
      n = &map->surface_count;
      max = G4VK_MAX_STAGE_SURFACES - map->surface_start;
   }

   for (uint32_t i = 0; i + count <= *n; i++) {
      bool match = true;
      for (uint32_t c = 0; c < count && match; c++) {
         const struct g4vk_bind_entry *e = &list[i + c];
         match = e->kind == kind && e->set == set && e->binding == binding &&
                 e->element == element + c;
      }
      if (match)
         return i;
   }

   if (*n + count > max) {
      st->error = kind == G4VK_BIND_SAMPLER ?
                  "more SAMPLER_STATE entries than one stage supports" :
                  "more binding-table entries than one stage supports";
      return -1;
   }
   if (kind != G4VK_BIND_SAMPLER && kind != G4VK_BIND_UBO &&
       kind != G4VK_BIND_SSBO &&
       map->surface_start + *n + count > ELK_MAX_SAMPLERS) {
      st->error = "more texture binding-table entries than elk's sampler key";
      return -1;
   }

   const int first = *n;
   for (uint32_t c = 0; c < count; c++) {
      list[(*n)++] = (struct g4vk_bind_entry) {
         .kind = kind,
         .set = set,
         .binding = binding,
         .element = element + c,
         /* (Only the internal sampler comes through here: no key slot.) */
         .flags = kind == G4VK_BIND_SAMPLER ?
                  G4VK_SAMPLER_SLOT_NONE << G4VK_SAMPLER_SLOT_SHIFT : 0,
      };
   }
   return first;
}

static bool
lower_resource_index(nir_builder *b, nir_intrinsic_instr *intr,
                     struct lower_state *st)
{
   const uint32_t set = nir_intrinsic_desc_set(intr);
   const uint32_t binding = nir_intrinsic_binding(intr);
   const struct g4vk_descriptor_set_binding_layout *bl =
      binding_layout(st, set, binding);
   if (bl == NULL) {
      st->error = "a descriptor that is not in the pipeline layout";
      return false;
   }
   enum g4vk_bind_kind kind;
   switch (bl->type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
      kind = G4VK_BIND_UBO;
      break;
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      kind = G4VK_BIND_SSBO;
      break;
   default:
      st->error = "a buffer descriptor of another type";
      return false;
   }

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *index;
   if (nir_src_is_const(intr->src[0])) {
      const int slot = map_add(st, kind, set, binding,
                               nir_src_as_uint(intr->src[0]), 1);
      if (slot < 0)
         return false;
      index = nir_imm_int(b, st->map->surface_start + slot);
   } else {
      /* Every element of the binding, so that any index lands on one. */
      const int slot = map_add(st, kind, set, binding, 0,
                               bl->descriptor_count);
      if (slot < 0)
         return false;
      index = nir_iadd_imm(b, intr->src[0].ssa,
                           st->map->surface_start + slot);
   }

   nir_def_replace(&intr->def, nir_vec2(b, index, nir_imm_int(b, 0)));
   return true;
}

static bool
lower_intrinsic(nir_builder *b, nir_intrinsic_instr *intr,
                struct lower_state *st)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index:
      return lower_resource_index(b, intr, st);

   case nir_intrinsic_vulkan_resource_reindex: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *res = intr->src[0].ssa;
      nir_def *index = nir_iadd(b, nir_channel(b, res, 0), intr->src[1].ssa);
      nir_def_replace(&intr->def,
                      nir_vec2(b, index, nir_channel(b, res, 1)));
      return true;
   }

   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&intr->def, intr->src[0].ssa);
      return true;

   case nir_intrinsic_load_push_constant: {
      b->cursor = nir_before_instr(&intr->instr);
      const uint32_t base = nir_intrinsic_base(intr);
      const uint32_t range = nir_intrinsic_range(intr);
      st->push_end = MAX2(st->push_end, MIN2(base + range, G4VK_MAX_PUSH_SIZE));
      if (st->info->stage == MESA_SHADER_VERTEX &&
          !nir_src_is_const(intr->src[0]) && intr->def.bit_size == 32) {
         /* elk's vec4 back end reads an indirectly addressed uniform with
          * MOV_INDIRECT, Gen6+ only (elk_vec4_generator.cpp
          * generate_mov_indirect asserts; measured with
          * dEQP-VK.pipeline.monolithic.push_constant.graphics_pipeline.
          * dynamic_index_vert).  Push constants are at most
          * G4VK_MAX_PUSH_SIZE bytes, so each component is selected from
          * the scalar loads at every dword offset the range allows.
          */
         nir_def *off = intr->src[0].ssa;
         const uint32_t lim = MIN2(range, base < G4VK_MAX_PUSH_SIZE ?
                                          G4VK_MAX_PUSH_SIZE - base : 0);
         nir_def *c[NIR_MAX_VEC_COMPONENTS];
         for (uint32_t i = 0; i < intr->def.num_components; i++) {
            c[i] = NULL;
            for (uint32_t k = 0; k + 4 * i + 4 <= lim; k += 4) {
               nir_def *l = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                             .base = base + k + 4 * i,
                                             .range = 4);
               c[i] = c[i] == NULL ? l :
                      nir_bcsel(b, nir_ieq_imm(b, off, k), l, c[i]);
            }
            if (c[i] == NULL)
               c[i] = nir_imm_int(b, 0);
         }
         nir_def_replace(&intr->def,
                         nir_vec(b, c, intr->def.num_components));
         return true;
      }
      nir_def *v = nir_load_uniform(b, intr->def.num_components,
                                    intr->def.bit_size, intr->src[0].ssa,
                                    .base = base, .range = range);
      nir_def_replace(&intr->def, v);
      return true;
   }

   case nir_intrinsic_load_layer_id:
      /* Only from nir_lower_input_attachments; dropped by lower_tex. */
      b->cursor = nir_before_instr(&intr->instr);
      nir_def_replace(&intr->def, nir_imm_int(b, 0));
      return true;

   case nir_intrinsic_load_view_index: {
      /* A driver uniform after the push constants; the placeholder base
       * is moved there once push_end is known (place_driver_uniforms).
       */
      b->cursor = nir_before_instr(&intr->instr);
      st->uses_view_index = true;
      nir_def *v = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                    .base = VIEW_INDEX_PLACEHOLDER, .range = 4);
      nir_def_replace(&intr->def, v);
      return true;
   }

   case nir_intrinsic_barrier:
      /* VS/FS have no storage writes and no workgroups: every barrier is
       * a no-op (elk's vec4 fence message is Gen7+).
       */
      nir_instr_remove(&intr->instr);
      return true;

   default:
      return true;
   }
}

static bool deref_binding(nir_deref_instr *deref, uint32_t *set,
                          uint32_t *binding, uint32_t *element);

/* The size uniform of surface slot @slot: bytes of a storage buffer,
 * elements of a texel buffer (resinfo on a Gen4 SURFTYPE_BUFFER does not
 * return the element count in the VS: measured 1 for 64 elements).
 */
static nir_def *
buffer_size_uniform(nir_builder *b, struct lower_state *st, uint32_t slot)
{
   st->map->buffer_size_count = MAX2(st->map->buffer_size_count, slot + 1);
   return nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                           .base = BUFFER_SIZE_PLACEHOLDER + 4 * slot,
                           .range = 4);
}

/* imageLoad / imageSize / imageSamples of a storage image or storage texel
 * buffer: a txf / txs on a sampled surface of it.  Stores and atomics are
 * refused (no storage writes in VS/FS).
 */
static bool
lower_image(nir_builder *b, nir_intrinsic_instr *intr, struct lower_state *st)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples:
      break;
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      st->error = "storage image writes or atomics in a vertex or fragment shader";
      return false;
   default:
      return false;
   }

   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   const struct glsl_type *type = glsl_without_array(deref->type);
   const enum glsl_sampler_dim dim = glsl_get_sampler_dim(type);
   const bool is_array = glsl_sampler_type_is_array(type);
   b->cursor = nir_before_instr(&intr->instr);

   if (intr->intrinsic == nir_intrinsic_image_deref_samples) {
      nir_def_replace(&intr->def, nir_imm_int(b, 1));
      return true;
   }
   if (dim == GLSL_SAMPLER_DIM_CUBE || dim == GLSL_SAMPLER_DIM_MS ||
       dim == GLSL_SAMPLER_DIM_SUBPASS || dim == GLSL_SAMPLER_DIM_SUBPASS_MS) {
      /* A Gen4 cube surface cannot be addressed by face as a 2D array. */
      st->error = "storage cube or multisampled images in a vertex or fragment shader";
      return false;
   }

   uint32_t set, binding, element;
   if (!deref_binding(deref, &set, &binding, &element)) {
      st->error = "dynamically indexed arrays of images";
      return false;
   }
   const struct g4vk_descriptor_set_binding_layout *bl =
      binding_layout(st, set, binding);
   if (bl == NULL) {
      st->error = "a descriptor that is not in the pipeline layout";
      return false;
   }
   enum g4vk_bind_kind kind;
   if (bl->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
       dim != GLSL_SAMPLER_DIM_BUF) {
      kind = G4VK_BIND_TEXTURE;
   } else if (bl->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&
              dim == GLSL_SAMPLER_DIM_BUF) {
      kind = G4VK_BIND_TEXEL_BUFFER;
   } else {
      st->error = "an image descriptor of another type";
      return false;
   }
   const int slot = map_add(st, kind, set, binding, element, 1);
   if (slot < 0)
      return false;
   if (intr->intrinsic == nir_intrinsic_image_deref_size &&
       dim == GLSL_SAMPLER_DIM_BUF) {
      nir_def_replace(&intr->def, buffer_size_uniform(b, st, slot));
      return true;
   }
   /* The sampler message takes a SAMPLER_STATE even for ld and resinfo. */
   const int s = map_add(st, G4VK_BIND_SAMPLER, G4VK_BIND_SET_INTERNAL,
                         0, 0, 1);
   if (s < 0)
      return false;

   const bool is_load = intr->intrinsic == nir_intrinsic_image_deref_load;
   const unsigned coord_components =
      glsl_get_sampler_dim_coordinate_components(dim) + (is_array ? 1 : 0);
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, is_load ? 2 : 1);
   tex->op = is_load ? nir_texop_txf : nir_texop_txs;
   tex->sampler_dim = dim;
   tex->is_array = is_array;
   tex->texture_index = st->map->surface_start + slot;
   tex->sampler_index = s;
   if (is_load) {
      tex->dest_type = nir_intrinsic_dest_type(intr);
      tex->coord_components = coord_components;
      tex->src[0] = nir_tex_src_for_ssa(
         nir_tex_src_coord, nir_trim_vector(b, intr->src[1].ssa,
                                            coord_components));
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
   } else {
      tex->dest_type = nir_type_int32;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
      nir_def_init(&tex->instr, &tex->def,
                   dim == GLSL_SAMPLER_DIM_BUF ? 1 : coord_components, 32);
   }
   nir_builder_instr_insert(b, &tex->instr);

   nir_def *v = &tex->def;
   if (is_load) {
      v = nir_trim_vector(b, v, intr->def.num_components);
   } else {
      if (dim == GLSL_SAMPLER_DIM_1D && is_array) {
         /* Same single-layer resinfo fix-up as lower_tex. */
         v = nir_vec2(b, nir_channel(b, v, 0),
                      nir_imax(b, nir_channel(b, v, 1), nir_imm_int(b, 1)));
      }
      nir_def *c[4];
      for (unsigned i = 0; i < intr->def.num_components; i++)
         c[i] = i < v->num_components ? nir_channel(b, v, i) : nir_imm_int(b, 1);
      v = nir_vec(b, c, intr->def.num_components);
   }
   nir_def_replace(&intr->def, v);
   return true;
}

/* (set, binding, element) of a texture/sampler deref; false if the array
 * index is not a constant.
 */
static bool
deref_binding(nir_deref_instr *deref, uint32_t *set, uint32_t *binding,
              uint32_t *element)
{
   *element = 0;
   if (deref->deref_type == nir_deref_type_array) {
      if (!nir_src_is_const(deref->arr.index))
         return false;
      *element = nir_src_as_uint(deref->arr.index);
   }
   nir_variable *var = nir_deref_instr_get_variable(deref);
   *set = var->data.descriptor_set;
   *binding = var->data.binding;
   return true;
}

/* A 4-sample image is a single-sample surface of twice the width and
 * height, sample s of pixel (x, y) at texel (2x + (s & 1), 2y + (s >> 1))
 * (g4vk_image.c): texelFetch(sampler2DMS*) and subpassLoad(subpassInputMS)
 * become 2D fetches there, textureSize halves, textureSamples is 4 (no
 * other multisampled count exists).  Also used by the CPU compute path,
 * whose shadows of such images are the 2W x 2H surface (g4vk_compute.c).
 * Returns NULL, or what is not supported; *removed is set if @tex was
 * replaced.  The caller turns sampler_dim MS into 2D (SUBPASS_MS into
 * SUBPASS).
 */
const char *
g4vk_nir_lower_ms_tex(nir_tex_instr *tex, bool *removed)
{
   nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));
   *removed = false;
   switch (tex->op) {
   case nir_texop_texture_samples:
      nir_def_replace(&tex->def, nir_imm_int(&b, 4));
      *removed = true;
      return NULL;
   case nir_texop_txs: {
      if (nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0)
         nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_int(&b, 0));
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      b.cursor = nir_after_instr(&tex->instr);
      nir_def *size = &tex->def;
      nir_def *c[3];
      for (uint32_t i = 0; i < size->num_components; i++) {
         c[i] = nir_channel(&b, size, i);
         if (i < 2)
            c[i] = nir_ushr_imm(&b, c[i], 1);
      }
      nir_def_rewrite_uses_after(size, nir_vec(&b, c, size->num_components));
      return NULL;
   }
   case nir_texop_txf_ms: {
      const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      const int si = nir_tex_instr_src_index(tex, nir_tex_src_ms_index);
      if (ci < 0 || si < 0)
         return "a multisampled fetch without a coordinate or sample";
      nir_def *coord = tex->src[ci].src.ssa;
      nir_def *s = tex->src[si].src.ssa;
      nir_def *xy = nir_iadd(&b, nir_ishl_imm(&b, nir_trim_vector(&b, coord, 2),
                                              1),
                             nir_vec2(&b, nir_iand_imm(&b, s, 1),
                                      nir_iand_imm(&b, nir_ushr_imm(&b, s, 1),
                                                   1)));
      nir_def *c[3] = { nir_channel(&b, xy, 0), nir_channel(&b, xy, 1) };
      if (coord->num_components > 2)
         c[2] = nir_channel(&b, coord, 2);
      nir_src_rewrite(&tex->src[ci].src, nir_vec(&b, c, coord->num_components));
      nir_tex_instr_remove_src(tex, si);
      if (nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0)
         nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_int(&b, 0));
      tex->op = nir_texop_txf;
      return NULL;
   }
   default:
      return "this operation on a multisampled image";
   }
}

/* The SAMPLER_STATE entry of the sampler at (@set, @binding, @element) for
 * the lookup class @used, added if new.  One SAMPLER_STATE per (sampler,
 * class): the cube and 1D address-mode overrides and the fetch class
 * (genX_draw_bindings.c pack_sampler) apply only to the lookups of that
 * class, so a sampler shared by a cube (or 1D) and a 2D lookup takes two
 * entries.  Not map_add, which matches (set, binding, element) only.
 * The entries of one sampler share its key slot (bits 15:8 of the flags,
 * first-use order, < G4VK_MAX_SAMPLER_SLOTS), by which the variant key
 * holds the sampler's state.  Up to G4VK_MAX_STAGE_SAMPLERS entries,
 * fetch-class ones included; entries from 16 on are selected through the
 * message header (driver/patches/0005), so the 16 samplers of
 * maxPerStageDescriptorSamplers fit with every class each.
 * -1 when the stage has no free entry (with st->error if @required).
 */
static int
sampler_entry(struct lower_state *st, uint32_t set, uint32_t binding,
              uint32_t element, uint32_t used, bool required)
{
   struct g4vk_bind_map *map = st->map;
   uint32_t slot = G4VK_SAMPLER_SLOT_NONE, slots = 0;
   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_bind_entry *e = &map->samplers[i];
      if (e->kind != G4VK_BIND_SAMPLER || e->set == G4VK_BIND_SET_INTERNAL)
         continue;
      const uint32_t es = (e->flags >> G4VK_SAMPLER_SLOT_SHIFT) & 0xffu;
      slots = MAX2(slots, es + 1);
      if (e->set == set && e->binding == binding && e->element == element) {
         slot = es;
         if ((e->flags & G4VK_SAMPLER_USED_MASK) == used)
            return i;
      }
   }
   if (slot == G4VK_SAMPLER_SLOT_NONE) {
      if (slots >= G4VK_MAX_SAMPLER_SLOTS) {
         if (required)
            st->error = "more than 16 samplers in one stage";
         return -1;
      }
      slot = slots;
   }
   if (map->sampler_count >= G4VK_MAX_STAGE_SAMPLERS) {
      if (required)
         st->error = "more (sampler, lookup class) pairs in one stage than "
                     "SAMPLER_STATE entries";
      return -1;
   }
   const int s = map->sampler_count++;
   map->samplers[s] = (struct g4vk_bind_entry) {
      .kind = G4VK_BIND_SAMPLER,
      .set = set,
      .binding = binding,
      .element = element,
      .flags = used | slot << G4VK_SAMPLER_SLOT_SHIFT,
   };
   return s;
}
static bool
lower_tex(nir_tex_instr *tex, struct lower_state *st)
{
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS_MS) {
      const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      if (ci >= 0) {
         /* nir_lower_input_attachments truncates the raw FragCoord, which
          * in a 4-sample variant under sample shading is the sample
          * position minus 0.5 (g4vk_nir_msaa.c): x - 0.25 at even samples.
          * The pixel is floor(raw + 0.5) in both conventions (the
          * coordinate of a subpassLoad is always the fragment's own pixel).
          * Single-sample input attachments too: a subpass may render 4
          * samples and read a single-sample attachment.
          */
         nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));
         nir_def *coord = tex->src[ci].src.ssa;
         nir_def *fc = nir_trim_vector(&b, nir_load_frag_coord(&b), 2);
         nir_def *xy = nir_f2i32(&b, nir_ffloor(&b, nir_fadd_imm(&b, fc, 0.5f)));
         nir_def *c[3] = { nir_channel(&b, xy, 0), nir_channel(&b, xy, 1) };
         if (coord->num_components > 2)
            c[2] = nir_channel(&b, coord, 2);
         nir_src_rewrite(&tex->src[ci].src,
                         nir_vec(&b, c, coord->num_components));
      }
   }
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_MS ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS_MS) {
      const enum glsl_sampler_dim dim =
         tex->sampler_dim == GLSL_SAMPLER_DIM_MS ? GLSL_SAMPLER_DIM_2D :
                                                   GLSL_SAMPLER_DIM_SUBPASS;
      bool removed;
      st->error = g4vk_nir_lower_ms_tex(tex, &removed);
      if (st->error != NULL)
         return false;
      if (removed)
         return true;
      tex->sampler_dim = dim;
   }
   const int tex_src = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   const int samp_src = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   if (tex_src < 0) {
      st->error = "texturing without a texture deref";
      return false;
   }
   if (tex->op == nir_texop_txs && tex->sampler_dim == GLSL_SAMPLER_DIM_1D &&
       tex->is_array) {
      /* resinfo returns 0 layers for a single-layer surface on Gfx4-6;
       * elk clamps the layer count to 1 only in .z (elk_fs_nir.cpp,
       * "return 0 instead of 1 for single layer surfaces"), but a 1D
       * array has it in .y (measured:
       * dEQP-VK.glsl.texture_functions.query.texturesize.*1darray*).
       */
      nir_builder b = nir_builder_at(nir_after_instr(&tex->instr));
      nir_def *size = &tex->def;
      nir_def *fixed = nir_vec2(&b, nir_channel(&b, size, 0),
                                nir_imax(&b, nir_channel(&b, size, 1),
                                         nir_imm_int(&b, 1)));
      nir_def_rewrite_uses_after(size, fixed);
   }
   /* Emulated per variant with the sampler state (g4vk_nir_tex.c):
    * - textureGather: Gen4 has no gather4 message (elk asserts);
    * - textureQueryLod: no Gen4 LOD message in elk (it asserts);
    * - depth compares on cube and array textures: sample_c "1D and 2D
    *   arrays are not supported on [Pre-DevGT]" (Ironlake PRM Vol 4 Part
    *   1, sample_c programming notes), and cube compares return wrong
    *   results and hang G45 (measured, with both TCM_CUBE and TCM_CLAMP:
    *   artifacts/m5a/hangs/shadow-cube-d24s8);
    * - integer textureLod/textureGrad in a vertex shader: the G45 PRM
    *   excludes UINT/SINT surfaces from sample_l and sample_g (V4 4.8.1.4,
    *   docs/research/02); measured, the VS's SIMD4x2 sample_l returns
    *   wrong texels for integer surfaces at a non-zero LOD
    *   (dEQP-VK.glsl.texture_functions.texturelod.[iu]sampler*_vertex),
    *   while LOD 0 and the FS's SIMD16 messages are correct.
    * - every cube lookup: cube-compatible images have the 2D-array layout
    *   (g4vk_image.c), the face is selected and edges are filtered in the
    *   shader (seamless).
    * - 2D textureLod (LOD not constant 0) and textureGrad of float
    *   textures: REPEAT/MIRRORED_REPEAT coordinates are wrapped in the
    *   shader when the sampler minifies LINEAR (g4vk_nir_tex.c
    *   lower_2d_wrap; non-power-of-two REPEAT textures through sample_l
    *   differed from the reference, STATUS Textures).
    */
   const bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   const int lod_src = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   const bool lod_zero = lod_src >= 0 && nir_src_is_const(tex->src[lod_src].src) &&
                         nir_src_as_float(tex->src[lod_src].src) == 0.0f;
   const bool wrap_2d = tex->sampler_dim == GLSL_SAMPLER_DIM_2D &&
      !tex->is_array && !tex->is_shadow &&
      nir_alu_type_get_base_type(tex->dest_type) == nir_type_float &&
      ((tex->op == nir_texop_txl && !lod_zero) || tex->op == nir_texop_txd);
   const bool vs_int_lod = st->info->stage == MESA_SHADER_VERTEX &&
      nir_alu_type_get_base_type(tex->dest_type) != nir_type_float &&
      (tex->op == nir_texop_txd ||
       (tex->op == nir_texop_txl &&
        !(lod_src >= 0 && nir_src_is_const(tex->src[lod_src].src) &&
          nir_src_as_float(tex->src[lod_src].src) == 0.0f)));
   if (tex->op == nir_texop_tg4 || tex->op == nir_texop_lod || vs_int_lod ||
       cube || wrap_2d || tex->sampler_dim == GLSL_SAMPLER_DIM_3D ||
       (tex->is_shadow && tex->is_array))
      st->map->flags |= G4VK_SHADER_TEX_EMU;
   /* Lookups the emulation reads only with ld (texel fetches): gathers and
    * depth compares of cube and array textures.  Their SAMPLER_STATE gets
    * NEAREST filters (genX_draw_bindings.c pack_sampler): ld ignores them,
    * and no LINEAR filter is programmed for the 24/32-bit depth formats
    * the G45 cannot filter (validator rule M-06).
    */
   const bool fetch_only = tex->op == nir_texop_tg4 ||
      (tex->is_shadow && (tex->is_array || cube) &&
       (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
        tex->op == nir_texop_txl || tex->op == nir_texop_txd));

   uint32_t set, binding, element;
   if (!deref_binding(nir_src_as_deref(tex->src[tex_src].src), &set,
                      &binding, &element)) {
      st->error = "dynamically indexed arrays of images";
      return false;
   }
   const struct g4vk_descriptor_set_binding_layout *bl =
      binding_layout(st, set, binding);
   if (bl == NULL) {
      st->error = "a descriptor that is not in the pipeline layout";
      return false;
   }
   enum g4vk_bind_kind kind = G4VK_BIND_TEXTURE;
   if (bl->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT &&
       tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS) {
      /* From nir_lower_input_attachments: txf at (frag coord, layer).  The
       * layer is selected by the surface instead (G4VK_BIND_INPUT_ATTACHMENT),
       * so the fetch is a plain 2D one: docs/research/07 D3(a), 'r' must be
       * zero for ld on array 2D surfaces.
       */
      kind = G4VK_BIND_INPUT_ATTACHMENT;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));
      nir_src_rewrite(&tex->src[c].src,
                      nir_trim_vector(&b, tex->src[c].src.ssa, 2));
      tex->coord_components = 2;
   } else if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER &&
              tex->sampler_dim == GLSL_SAMPLER_DIM_BUF) {
      if (tex->op != nir_texop_txf && tex->op != nir_texop_txs) {
         st->error = "texel buffer operations other than fetch and size";
         return false;
      }
      kind = G4VK_BIND_TEXEL_BUFFER;
   } else if (bl->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
              bl->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
      st->error = "storage texel buffers";
      return false;
   }
   if ((tex->sampler_dim == GLSL_SAMPLER_DIM_BUF &&
        kind != G4VK_BIND_TEXEL_BUFFER) ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS_MS ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_MS) {
      st->error = "texel buffers, input attachments or multisampled images";
      return false;
   }
   const int slot = map_add(st, kind, set, binding, element, 1);
   if (slot < 0)
      return false;
   tex->texture_index = st->map->surface_start + slot;
   if (kind == G4VK_BIND_TEXEL_BUFFER && tex->op == nir_texop_txs) {
      nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));
      nir_def_replace(&tex->def, buffer_size_uniform(&b, st, slot));
      return true;
   }

   tex->sampler_index = 0;
   if (samp_src < 0) {
      /* texelFetch / textureSize of a sampled image or input attachment:
       * the sampler message still takes a SAMPLER_STATE.
       */
      const int s = map_add(st, G4VK_BIND_SAMPLER, G4VK_BIND_SET_INTERNAL,
                            0, 0, 1);
      if (s < 0)
         return false;
      tex->sampler_index = s;
   } else {
      if (!deref_binding(nir_src_as_deref(tex->src[samp_src].src), &set,
                         &binding, &element)) {
         st->error = "dynamically indexed arrays of samplers";
         return false;
      }
      bl = binding_layout(st, set, binding);
      if (bl == NULL || (bl->type != VK_DESCRIPTOR_TYPE_SAMPLER &&
                         bl->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
         st->error = "a sampler that is not in the pipeline layout";
         return false;
      }
      /* One SAMPLER_STATE per (sampler, class): sampler_entry. */
      const uint32_t used =
         fetch_only ? G4VK_SAMPLER_USED_FETCH | (cube ? G4VK_SAMPLER_USED_CUBE : 0) :
         cube ? G4VK_SAMPLER_USED_CUBE :
         tex->sampler_dim == GLSL_SAMPLER_DIM_1D ? G4VK_SAMPLER_USED_1D :
                                                   G4VK_SAMPLER_USED_OTHER;
      const int s = sampler_entry(st, set, binding, element, used, true);
      if (s < 0)
         return false;
      tex->sampler_index = s;
      /* Filtered float lookups of a cube: also the fetch-class entry of the
       * sampler, which the emulation reads texels through when the view
       * has the native cube layout and a base level > 0 (g4vk_nir_tex.c
       * lower_cube_native), in backend_flags (+ 1).  Without a free entry
       * such a view keeps the hardware filter.
       */
      tex->backend_flags = 0;
      if (cube && !fetch_only && !tex->is_shadow &&
          nir_alu_type_get_base_type(tex->dest_type) == nir_type_float &&
          (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
           tex->op == nir_texop_txl || tex->op == nir_texop_txd)) {
         const int f = sampler_entry(st, set, binding, element,
                                     G4VK_SAMPLER_USED_FETCH |
                                        G4VK_SAMPLER_USED_CUBE, false);
         if (f >= 0)
            tex->backend_flags = f + 1;
      }
   }

   /* Remove the higher index first so the lower one stays valid. */
   if (samp_src >= 0) {
      nir_tex_instr_remove_src(tex, MAX2(tex_src, samp_src));
      nir_tex_instr_remove_src(tex, MIN2(tex_src, samp_src));
   } else {
      nir_tex_instr_remove_src(tex, tex_src);
   }
   return true;
}

static bool
lower_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct lower_state *st = data;
   if (st->error != NULL)
      return false;

   switch (instr->type) {
   case nir_instr_type_intrinsic:
      if (st->phase == 0)
         return lower_image(b, nir_instr_as_intrinsic(instr), st);
      lower_intrinsic(b, nir_instr_as_intrinsic(instr), st);
      return true;
   case nir_instr_type_tex:
      if (st->phase == 0)
         lower_tex(nir_instr_as_tex(instr), st);
      return st->phase == 0;
   default:
      return false;
   }
}

/* load_ssbo -> load_ubo; get_ssbo_size -> the size uniform of the buffer's
 * surface slot (a select over every storage buffer slot for a dynamic
 * index); stores and atomics refused.
 */
static bool
lower_ssbo(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct lower_state *st = data;
   struct g4vk_bind_map *map = st->map;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *v = nir_load_ubo(b, intr->def.num_components,
                                intr->def.bit_size, intr->src[0].ssa,
                                intr->src[1].ssa,
                                .align_mul = nir_intrinsic_align_mul(intr),
                                .align_offset = nir_intrinsic_align_offset(intr),
                                .range_base = 0, .range = ~0);
      nir_def_replace(&intr->def, v);
      return true;
   }
   case nir_intrinsic_get_ssbo_size: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *index = intr->src[0].ssa;
      nir_def *size = NULL;
      for (uint32_t s = 0; s < map->surface_count; s++) {
         if (map->surfaces[s].kind != G4VK_BIND_SSBO)
            continue;
         const uint32_t bt = map->surface_start + s;
         if (nir_src_is_const(intr->src[0]) &&
             nir_src_as_uint(intr->src[0]) != bt)
            continue;
         nir_def *v = buffer_size_uniform(b, st, s);
         size = size == NULL ? v :
                nir_bcsel(b, nir_ieq_imm(b, index, bt), v, size);
      }
      nir_def_replace(&intr->def, size != NULL ? size : nir_imm_int(b, 0));
      return true;
   }
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      st->error = "storage buffer writes or atomics in a vertex or fragment shader";
      return false;
   default:
      return false;
   }
}

/* load_ubo at a dynamic offset, VS and FS: read only 16-byte aligned vec4s
 * and select the components in the shader.
 *
 * VS: elk's vec4 pull load (OWord dual block read) reads the 16-byte
 * aligned vec4 and only selects components for a constant offset
 * (measured, every element of u.v[i >> 2][i & 3] read component 0 of its
 * vec4).
 * FS: elk's varying pull load is a sampler ld of one 16-byte entry at the
 * byte offset on the pitch-1 buffer surface (emit_ubo_surface).  The
 * sampler's bounds check is per entry (PRM G45 V4 4.8.1.5: an ld outside
 * [0, n-1] returns zero), so a fetch that starts within the last 12 bytes
 * of the range read up to 12 bytes past it, and past the BO when the range
 * ends there (the global GTT holds other objects behind it).  With
 * 16-byte aligned fetches every entry the hardware accepts ends inside the
 * range rounded up to 16 bytes, which the 64-byte aligned surface base and
 * the page-sized BO keep inside the BO and the memory bound to the buffer
 * (buffer sizes are rounded up to 16, g4vk_memory.c).
 *
 * The blocks loaded are the ones the alignment of the access can reach:
 * the start lies at one of the dword positions @first of the aligned block
 * that align_mul / align_offset allow, and the second block is loaded only
 * when one of those positions plus the vector reaches past it.  A start
 * that is not 4-byte aligned (invalid SPIR-V) reads the dword it falls in.
 */
static bool
align_ubo_load(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct lower_state *st = data;
   if (intr->intrinsic != nir_intrinsic_load_ubo ||
       nir_src_is_const(intr->src[1]))
      return false;
   const bool vs = b->shader->info.stage == MESA_SHADER_VERTEX;
   if (intr->def.bit_size != 32) {
      /* 8/16/64-bit storage and shaderInt64/Float64 are not claimed. */
      if (!vs)
         st->error = "uniform or storage buffer reads of other than 32-bit "
                     "values at a dynamic offset";
      return false;
   }
   const unsigned n = intr->def.num_components;
   const uint32_t mul = nir_intrinsic_align_mul(intr);
   const uint32_t aoff = nir_intrinsic_align_offset(intr);
   if (mul >= 16 && aoff % 16 == 0 && n <= 4)
      return false;   /* already an aligned vec4 (or part of one) */
   if (n > 4) {
      st->error = "uniform or storage buffer reads of more than four "
                  "components at a dynamic offset";
      return false;
   }

   /* Possible dword positions of the start inside its 16-byte block. */
   const uint32_t step = MAX2(MIN2(mul, 16), 4);
   unsigned pos[4], npos = 0, last = 0;
   for (uint32_t p = (aoff % step) & ~3u; p < 16; p += step) {
      pos[npos++] = p / 4;
      last = MAX2(last, p / 4 + n - 1);
   }
   const unsigned blocks = last / 4 + 1;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off = intr->src[1].ssa;
   nir_def *base = nir_iand_imm(b, off, ~15u);
   nir_def *all[8];
   for (unsigned k = 0; k < blocks; k++) {
      nir_def *v = nir_load_ubo(b, 4, 32, intr->src[0].ssa,
                                k ? nir_iadd_imm(b, base, 16 * k) : base,
                                .access = nir_intrinsic_access(intr),
                                .align_mul = 16, .align_offset = 0,
                                .range_base = 0, .range = ~0);
      for (unsigned i = 0; i < 4; i++)
         all[4 * k + i] = nir_channel(b, v, i);
   }
   nir_def *first = npos > 1 ?
      nir_ushr_imm(b, nir_iand_imm(b, off, 15), 2) : NULL;
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < n; i++) {
      nir_def *v = all[pos[npos - 1] + i];
      for (int k = (int)npos - 2; k >= 0; k--)
         v = nir_bcsel(b, nir_ieq_imm(b, first, pos[k]), all[pos[k] + i], v);
      c[i] = v;
   }
   nir_def_replace(&intr->def, nir_vec(b, c, n));
   return true;
}

static bool
place_driver_uniforms(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct g4vk_bind_map *map = data;
   if (intr->intrinsic != nir_intrinsic_load_uniform)
      return false;
   const uint32_t base = nir_intrinsic_base(intr);
   if (base == VIEW_INDEX_PLACEHOLDER) {
      nir_intrinsic_set_base(intr, map->view_index_offset);
      return true;
   }
   if (base >= BUFFER_SIZE_PLACEHOLDER) {
      nir_intrinsic_set_base(intr, map->buffer_size_offset +
                                   (base - BUFFER_SIZE_PLACEHOLDER));
      return true;
   }
   return false;
}

/* elk's pre-Gen6 VS takes the VUE-header clip outcodes from
 * output_reg[VARYING_SLOT_CLIP_DIST0][0] only (elk_vec4_visitor.cpp
 * emit_psiz_and_flags), the register of the component-0 store: with the
 * compact float[] gl_ClipDistance each element is a store_output of its
 * own component, so only distance 0 got an outcode (measured:
 * dEQP-VK.clipping.user_defined.clip_distance.vert.2 clipped one bar).
 * The array is therefore kept in a temporary and written out as whole
 * vec4s at the end of the shader.
 */
static void
lower_clip_distance_vec4(nir_shader *nir)
{
   nir_variable *cd = NULL;
   nir_foreach_shader_out_variable(var, nir) {
      if (var->data.location == VARYING_SLOT_CLIP_DIST0 && var->data.compact)
         cd = var;
   }
   if (cd == NULL || !glsl_type_is_array(cd->type))
      return;
   const uint32_t n = MIN2(glsl_get_length(cd->type), 8);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *tmp = nir_local_variable_create(
      impl, glsl_array_type(glsl_float_type(), n, 0), "clip_distance_tmp");
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         if (d->deref_type == nir_deref_type_var) {
            if (d->var == cd) {
               d->var = tmp;
               d->modes = nir_var_function_temp;
            }
         } else {
            nir_deref_instr *parent = nir_deref_instr_parent(d);
            if (parent != NULL && parent->modes == nir_var_function_temp)
               d->modes = nir_var_function_temp;
         }
      }
   }
   exec_node_remove(&cd->node);

   nir_builder b = nir_builder_at(nir_after_impl(impl));
   for (uint32_t slot = 0; slot < DIV_ROUND_UP(n, 4); slot++) {
      nir_variable *out = nir_variable_create(nir, nir_var_shader_out,
                                              glsl_vec4_type(),
                                              slot ? "clip_distance1" :
                                                     "clip_distance0");
      out->data.location = VARYING_SLOT_CLIP_DIST0 + slot;
      nir_def *c[4];
      for (uint32_t i = 0; i < 4; i++) {
         const uint32_t k = slot * 4 + i;
         c[i] = k < n ?
            nir_load_deref(&b, nir_build_deref_array_imm(
               &b, nir_build_deref_var(&b, tmp), k)) :
            nir_imm_float(&b, 0.0f);
      }
      nir_store_deref(&b, nir_build_deref_var(&b, out), nir_vec(&b, c, 4),
                      0xf);
   }
   nir->info.clip_distance_array_size = n;
   /* The temporary may be indexed dynamically. */
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_function_temp,
            UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
}

/* Returns NULL on success, else what the shader uses that is refused. */
const char *
g4vk_nir_lower_descriptors(nir_shader *nir,
                           const struct vk_shader_compile_info *info,
                           struct g4vk_bind_map *map)
{
   memset(map, 0, sizeof(*map));
   map->view_index_offset = UINT32_MAX;
   if (nir->info.stage == MESA_SHADER_VERTEX &&
       nir->info.clip_distance_array_size)
      lower_clip_distance_vec4(nir);
   /* FS binding-table entries 0 .. n-1 are the render targets (elk's RT
    * writes use binding-table index = render target index).
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* From the output variables: info.outputs_written is not gathered
       * yet at this point.
       */
      uint32_t n = 1;
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.location < FRAG_RESULT_DATA0)
            continue;
         const uint32_t slots = glsl_type_is_array(var->type) ?
                                glsl_get_length(var->type) : 1;
         n = MAX2(n, var->data.location - FRAG_RESULT_DATA0 + slots);
      }
      map->surface_start = MIN2(n, G4VK_MAX_RTS);
   }

   struct lower_state st = {
      .info = info,
      .map = map,
   };

   /* Input attachments: texel fetches at gl_FragCoord.  The layer is
    * load_layer_id (no gl_Layer output on this driver, so 0) and dropped
    * in lower_tex.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      const nir_input_attachment_options ia = { 0 };
      NIR_PASS(_, nir, nir_lower_input_attachments, &ia);
   }

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   for (st.phase = 0; st.phase < 2; st.phase++) {
      NIR_PASS(_, nir, nir_shader_instructions_pass, lower_instr,
               nir_metadata_control_flow, &st);
      if (st.error != NULL)
         return st.error;
   }

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_ssbo,
            nir_metadata_control_flow, &st);
   if (st.error != NULL)
      return st.error;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, align_ubo_load,
            nir_metadata_control_flow, &st);
   if (st.error != NULL)
      return st.error;

   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_uniform | nir_var_mem_ubo | nir_var_mem_ssbo |
            nir_var_mem_push_const | nir_var_image, NULL);

   /* elk reads push constants as uniforms; whole vec4s for the VS.  The
    * driver uniforms follow them.
    */
   uint32_t end = align(st.push_end, 4);
   if (st.uses_view_index) {
      map->view_index_offset = end;
      end += 4;
   }
   if (map->buffer_size_count) {
      map->buffer_size_offset = end;
      end += 4 * map->buffer_size_count;
   }
   if (st.uses_view_index || map->buffer_size_count) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, place_driver_uniforms,
               nir_metadata_control_flow, map);
   }
   nir->num_uniforms = end ? align(end, 16) : 0;
   return NULL;
}

/* ------------------------------------------------------------------------
 * Half-float conversions without 16-bit hardware support
 * ------------------------------------------------------------------------ */

/* Bits of the half nearest to the float @x (round to nearest even),
 * denormals, infinities and NaN included, in the low 16 bits.
 */
static nir_def *
f32_to_f16_bits(nir_builder *b, nir_def *x)
{
   nir_def *bits = x;
   nir_def *sign = nir_iand_imm(b, nir_ushr_imm(b, bits, 16), 0x8000);
   nir_def *a = nir_iand_imm(b, bits, 0x7fffffff);

   /* Normal halves: drop 13 mantissa bits with rounding, rebias. */
   nir_def *rnd = nir_iadd(b, nir_iadd_imm(b, a, 0xfff),
                           nir_iand_imm(b, nir_ushr_imm(b, a, 13), 1));
   nir_def *normal = nir_ushr_imm(b, nir_iadd_imm(b, rnd, -0x38000000), 13);

   /* Denormal halves: mant >> (126 - exp), rounded to nearest even. */
   nir_def *exp = nir_ushr_imm(b, a, 23);
   nir_def *mant = nir_ior_imm(b, nir_iand_imm(b, a, 0x7fffff), 0x800000);
   nir_def *shift = nir_umin(b, nir_isub(b, nir_imm_int(b, 126), exp),
                             nir_imm_int(b, 31));
   nir_def *half_ulp = nir_ishl(b, nir_imm_int(b, 1),
                                nir_iadd_imm(b, shift, -1));
   nir_def *odd = nir_iand_imm(b, nir_ushr(b, mant, shift), 1);
   nir_def *denorm =
      nir_ushr(b, nir_iadd(b, nir_iadd(b, mant, nir_iadd_imm(b, half_ulp, -1)),
                           odd),
               shift);

   nir_def *inf_nan =
      nir_bcsel(b, nir_ult(b, nir_imm_int(b, 0x7f800000), a),
                nir_imm_int(b, 0x7e00),
                nir_imm_int(b, 0x7c00));
   nir_def *h =
      nir_bcsel(b, nir_uge_imm(b, a, 0x477ff000), inf_nan,
                nir_bcsel(b, nir_uge_imm(b, a, 0x38800000), normal,
                          nir_bcsel(b, nir_ult_imm(b, a, 0x33000000),
                                    nir_imm_int(b, 0), denorm)));
   return nir_ior(b, sign, h);
}

/* The float of the half in the low 16 bits of @h. */
static nir_def *
f16_bits_to_f32(nir_builder *b, nir_def *h)
{
   nir_def *sign = nir_ishl_imm(b, nir_iand_imm(b, h, 0x8000), 16);
   nir_def *e = nir_iand_imm(b, nir_ushr_imm(b, h, 10), 0x1f);
   nir_def *m = nir_iand_imm(b, h, 0x3ff);
   nir_def *m13 = nir_ishl_imm(b, m, 13);
   nir_def *normal = nir_ior(b, nir_ishl_imm(b, nir_iadd_imm(b, e, 112), 23),
                             m13);
   nir_def *special = nir_ior_imm(b, m13, 0x7f800000);
   /* m * 2^-24 is exact in a float. */
   nir_def *denorm = nir_fmul_imm(b, nir_u2f32(b, m), 5.9604644775390625e-8);
   nir_def *mag = nir_bcsel(b, nir_ieq_imm(b, e, 0x1f), special,
                            nir_bcsel(b, nir_ieq_imm(b, e, 0), denorm,
                                      normal));
   return nir_ior(b, sign, mag);
}

static bool
lower_half_float_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->def.bit_size != 32 && alu->op != nir_op_pack_half_2x16 &&
       alu->op != nir_op_pack_half_2x16_split)
      return false;

   b->cursor = nir_before_instr(&alu->instr);
   nir_def *res;
   switch (alu->op) {
   case nir_op_fquantize2f16: {
      /* As nir_opt_algebraic's lower_fquantize2f16: values below the
       * smallest normal half become a signed zero.
       */
      nir_def *a = nir_ssa_for_alu_src(b, alu, 0);
      nir_def *q = f16_bits_to_f32(b, f32_to_f16_bits(b, a));
      nir_def *tiny = nir_ult_imm(b, nir_iand_imm(b, a, 0x7fffffff),
                                  0x38800000);
      res = nir_bcsel(b, tiny, nir_iand_imm(b, a, 0x80000000), q);
      break;
   }
   case nir_op_pack_half_2x16: {
      nir_def *v = nir_ssa_for_alu_src(b, alu, 0);
      res = nir_ior(b, f32_to_f16_bits(b, nir_channel(b, v, 0)),
                    nir_ishl_imm(b, f32_to_f16_bits(b, nir_channel(b, v, 1)),
                                 16));
      break;
   }
   case nir_op_pack_half_2x16_split:
      res = nir_ior(b, f32_to_f16_bits(b, nir_ssa_for_alu_src(b, alu, 0)),
                    nir_ishl_imm(b, f32_to_f16_bits(b,
                                    nir_ssa_for_alu_src(b, alu, 1)), 16));
      break;
   case nir_op_unpack_half_2x16: {
      nir_def *u = nir_ssa_for_alu_src(b, alu, 0);
      res = nir_vec2(b, f16_bits_to_f32(b, u),
                     f16_bits_to_f32(b, nir_ushr_imm(b, u, 16)));
      break;
   }
   default:
      return false;
   }
   nir_def_replace(&alu->def, res);
   return true;
}

/* fquantize2f16 and the half packing built-ins become 32-bit integer
 * code: elk emits F32TO16/F16TO32 for them, which exist from Gen7 only
 * (its builder asserts ver == 7; dEQP-VK.spirv_assembly.instruction.
 * graphics.opquantize.* aborted).  VS/FS only: compute runs on llvmpipe.
 */
bool
g4vk_nir_lower_half_floats(nir_shader *nir)
{
   return nir_shader_alu_pass(nir, lower_half_float_instr,
                              nir_metadata_control_flow, NULL);
}

/* ------------------------------------------------------------------------
 * Demotes inside loops
 *
 * elk follows every demote with a HALT that jumps to the end of the shader
 * once the whole subspan is demoted (any4h).  Taken inside a loop, it
 * leaves the loop's entries on the EU mask stack (the WHILE that pops them
 * never runs), and later fragment shaders run with wrong channel masks:
 * measured, after dEQP-VK.glsl.discard.dynamic_loop_{dynamic,uniform} a
 * few pixels of each control-flow shader of the next cases are wrong
 * (glsl.functions.control_flow.return_after_loop_sequence_fragment and
 * glsl.loops.*.{do_while,dowhile_trap}*: wrong in every sweep, right when
 * run alone).  A demote in an IF (static loops, unrolled) did not
 * disturb them.  Demotes inside loops are collected into a flag and
 * applied by one demote at the end of the shader, outside all control
 * flow; a demoted invocation runs on as a helper either way, and the FS
 * has no side effects (no storage writes in VS/FS).  Runs after
 * nir_lower_returns: the end of the entry point is the only exit.
 * ------------------------------------------------------------------------ */

static bool
block_in_loop(const nir_block *block)
{
   for (const nir_cf_node *n = block->cf_node.parent; n != NULL;
        n = n->parent) {
      if (n->type == nir_cf_node_loop)
         return true;
   }
   return false;
}

bool
g4vk_nir_defer_loop_demotes(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   nir_variable *demoted = NULL;

   nir_foreach_block(block, impl) {
      if (!block_in_loop(block))
         continue;
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_demote &&
             intr->intrinsic != nir_intrinsic_demote_if)
            continue;
         if (demoted == NULL) {
            demoted = nir_local_variable_create(impl, glsl_bool_type(),
                                                "g4vk_demoted");
            b.cursor = nir_before_impl(impl);
            nir_store_var(&b, demoted, nir_imm_false(&b), 1);
         }
         b.cursor = nir_before_instr(instr);
         nir_def *cond = intr->intrinsic == nir_intrinsic_demote_if ?
                         intr->src[0].ssa : nir_imm_true(&b);
         nir_store_var(&b, demoted,
                       nir_ior(&b, nir_load_var(&b, demoted), cond), 1);
         nir_instr_remove(instr);
      }
   }
   if (demoted == NULL)
      return nir_no_progress(impl);

   /* helperInvocationEXT still sees the deferred demotes. */
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic !=
                nir_intrinsic_is_helper_invocation)
            continue;
         nir_def *def = &nir_instr_as_intrinsic(instr)->def;
         b.cursor = nir_after_instr(instr);
         nir_def *h = nir_ior(&b, def, nir_load_var(&b, demoted));
         nir_def_rewrite_uses_after(def, h);
      }
   }

   b.cursor = nir_after_impl(impl);
   nir_demote_if(&b, nir_load_var(&b, demoted));
   return nir_progress(true, impl, nir_metadata_none);
}

/* ------------------------------------------------------------------------
 * FS inputs the VS does not write
 *
 * Vulkan leaves a fragment input undefined when the vertex shader has no
 * matching output (dEQP-VK.glsl.linkage.varying.rules.
 * vertex_declare_fragment_use).  elk's Gen4-5 URB setup has no slot for
 * such an input and asserts in interp_reg (GL never gets there: its
 * linker removes them).  Per FS variant, generic varyings with no slot in
 * @slots_valid (the VS VUE map) read 0 instead.
 * ------------------------------------------------------------------------ */

bool
g4vk_nir_zero_unwritten_inputs(nir_shader *nir, uint64_t slots_valid)
{
   bool progress = false;
   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.location < VARYING_SLOT_VAR0)
         continue;
      const unsigned slots = glsl_count_attribute_slots(var->type, false);
      bool written = false;
      for (unsigned i = 0; i < slots; i++) {
         const unsigned loc = var->data.location + i;
         if (loc < 64 && (slots_valid & BITFIELD64_BIT(loc)))
            written = true;
      }
      if (written)
         continue;
      /* A global temporary that is never written: its loads become
       * undefined values, then 0 (nir_lower_undef_to_zero).
       */
      var->data.mode = nir_var_shader_temp;
      progress = true;
   }
   if (!progress)
      return false;
   nir_fixup_deref_modes(nir);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_lower_undef_to_zero, NULL);
   return true;
}

/* ------------------------------------------------------------------------
 * Varying linking
 *
 * Vulkan compiles the VS and FS of a pipeline separately (and shader
 * objects, pipeline libraries and pipelines that share a VS with another
 * FS keep them so), but every g4vk draw compiles its VS and FS variants
 * for the pair it draws with (genX_draw_programs.c).  On Gen4 every
 * generic VS output costs a VUE slot written by the VS, attribute setup in
 * the SF kernel for each triangle (the SF is an EU thread), a URB read and
 * a payload register pair for the FS, and, interpolated, a PLN per
 * component and a multiply by 1/w per pixel (elk_nir_lower_fs_inputs on
 * Gen4).  GL's linker removes outputs the FS does not read and marks
 * draw-uniform ones flat: for a VS writing a uniform colour and a texture
 * coordinate the FS does not read, crocus draws with a VUE of four slots,
 * one SF setup register pair and an FS of 6 instructions with no 1/w;
 * g4vk drew with five slots, two pairs and an FS of 18 instructions
 * (INTEL_DEBUG=vs,fs,sf on the no-op shim).  The same is done per variant
 * here:
 *
 * - drop: generic VS outputs the FS does not read become temporaries and
 *   are removed with the code and vertex inputs that only fed them
 *   (VS variant key drop_outputs).  Position, point size, clip distances,
 *   the edge flag and the other built-ins are never touched.  The VUE map,
 *   the SF/CLIP keys (attrs) and the FS key (input_slots_valid) follow
 *   from the trimmed VUE.
 * - flat: an FS input whose VS output has one value for the whole draw
 *   (a function of constants, push constants, uniform buffers and other
 *   draw-uniform values: NIR divergence analysis of the VS, stored once
 *   per shader in g4vk_shader::vs_convergent) is read flat (FS variant key
 *   flat_inputs).  Interpolating a constant across a primitive gives the
 *   constant up to rounding; flat gives it exactly.
 * ------------------------------------------------------------------------ */

static uint64_t
var_slot_mask(const nir_variable *var)
{
   const unsigned slots = glsl_count_attribute_slots(var->type, false);
   uint64_t mask = 0;
   for (unsigned i = 0; i < slots; i++) {
      const unsigned loc = var->data.location + i;
      mask |= loc < 64 ? BITFIELD64_BIT(loc) : 0;
   }
   return mask;
}

/* The generic outputs (VARYING_SLOT_* bits) whose every store is in the
 * last block of the VS, to the whole variable or a constant element, of a
 * value that is uniform across the draw.  0 if the VS has an early return
 * (the last block might not run).
 */
uint64_t
g4vk_nir_vs_convergent_outputs(const nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_VERTEX)
      return 0;
   nir_shader *clone = nir_shader_clone(NULL, nir);
   nir_function_impl *impl = nir_shader_get_entrypoint(clone);
   nir_divergence_analysis(clone);
   const nir_block *last = nir_impl_last_block(impl);

   uint64_t written = 0, divergent = 0;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_jump) {
            const nir_jump_type t = nir_instr_as_jump(instr)->type;
            if (t == nir_jump_return || t == nir_jump_halt)
               divergent = ~0ull;
            continue;
         }
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         /* Divergence analysis takes a load of writable memory at a
          * uniform address as uniform, but another vertex or an FS of the
          * same draw may have changed the memory in between: no output is
          * flat in a VS that reads such memory.
          */
         const nir_intrinsic_info *info = &nir_intrinsic_infos[intr->intrinsic];
         if (intr->intrinsic == nir_intrinsic_load_deref) {
            const nir_variable_mode ro =
               nir_var_shader_in | nir_var_shader_out | nir_var_function_temp |
               nir_var_shader_temp | nir_var_mem_ubo | nir_var_mem_push_const |
               nir_var_uniform | nir_var_system_value | nir_var_mem_constant;
            if (nir_src_as_deref(intr->src[0])->modes & ~ro)
               divergent = ~0ull;
            continue;
         }
         if (info->has_dest && !(info->flags & NIR_INTRINSIC_CAN_REORDER)) {
            divergent = ~0ull;
            continue;
         }
         if (intr->intrinsic != nir_intrinsic_store_deref &&
             intr->intrinsic != nir_intrinsic_copy_deref)
            continue;
         nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
         if (!nir_deref_mode_may_be(deref, nir_var_shader_out))
            continue;
         nir_variable *var = nir_deref_instr_get_variable(deref);
         if (var == NULL) {
            divergent = ~0ull;
            continue;
         }
         if (var->data.location < VARYING_SLOT_VAR0)
            continue;
         const uint64_t mask = var_slot_mask(var);
         written |= mask;
         if (intr->intrinsic != nir_intrinsic_store_deref || block != last ||
             nir_deref_instr_has_indirect(deref) ||
             intr->src[1].ssa->divergent)
            divergent |= mask;
      }
   }
   ralloc_free(clone);
   return written & ~divergent;
}

/* Removes the generic outputs all of whose slots are in @drop. */
bool
g4vk_nir_drop_vs_outputs(nir_shader *nir, uint64_t drop)
{
   bool progress = false;
   nir_foreach_shader_out_variable(var, nir) {
      if (var->data.location < VARYING_SLOT_VAR0)
         continue;
      const uint64_t mask = var_slot_mask(var);
      if (mask == 0 || (mask & ~drop) != 0)
         continue;
      var->data.mode = nir_var_shader_temp;
      progress = true;
   }
   if (!progress)
      return false;
   nir_fixup_deref_modes(nir);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   bool more;
   do {
      more = false;
      NIR_PASS(more, nir, nir_opt_copy_prop);
      NIR_PASS(more, nir, nir_opt_dce);
      NIR_PASS(more, nir, nir_opt_dead_cf);
   } while (more);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_temp | nir_var_function_temp, NULL);
   return true;
}

/* Reads the generic inputs all of whose slots are in @flat with flat
 * interpolation.  Only on the deref form the stored FS has (elk lowers the
 * inputs with each variable's interpolation, elk_nir_lower_fs_inputs).
 */
bool
g4vk_nir_flat_fs_inputs(nir_shader *nir, uint64_t flat)
{
   if (flat == 0)
      return false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_load_input:
            case nir_intrinsic_load_interpolated_input:
            case nir_intrinsic_load_per_primitive_input:
               return false;
            default:
               break;
            }
         }
      }
   }
   bool progress = false;
   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.location < VARYING_SLOT_VAR0 ||
          var->data.interpolation == INTERP_MODE_FLAT)
         continue;
      const uint64_t mask = var_slot_mask(var);
      if (mask == 0 || (mask & ~flat) != 0)
         continue;
      var->data.interpolation = INTERP_MODE_FLAT;
      var->data.centroid = false;
      var->data.sample = false;
      progress = true;
   }
   return progress;
}

/* ------------------------------------------------------------------------
 * Clip distances by discard (genX_draw_programs.c, "CLIP kernel key")
 *
 * For a VUE too large for a CLIP kernel with the user planes the
 * gl_ClipDistance elements of @mask are not clipped by the CLIP stage: the
 * FS reads them as interpolated inputs (the VS writes them as the vec4
 * slots CLIP_DIST0/1, lower_clip_distance_vec4) and discards a fragment
 * where any of them is negative.  The distances are linear in clip space
 * and interpolated perspective-correctly, so the fragments kept are those
 * of the clipped primitive (Vulkan 1.1 s.23.4: the distances interpolated
 * at a fragment are non-negative inside the clip half-space).  A
 * gl_ClipDistance input the FS declares itself (compact float[]) is read
 * as it is, extended to the elements of @mask.  Returns false if the FS
 * no longer has input variables (nothing lowers them before this).
 * ------------------------------------------------------------------------ */

bool
g4vk_nir_lower_fs_clip_discard(nir_shader *nir, uint8_t mask)
{
   if (mask == 0)
      return true;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_load_input:
            case nir_intrinsic_load_interpolated_input:
               return false;
            default:
               break;
            }
         }
      }
   }

   const unsigned n = util_last_bit(mask);
   nir_variable *compact = NULL;
   nir_variable *slot[2] = { NULL, NULL };
   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.location == VARYING_SLOT_CLIP_DIST0 && var->data.compact)
         compact = var;
      else if (var->data.location == VARYING_SLOT_CLIP_DIST0 ||
               var->data.location == VARYING_SLOT_CLIP_DIST1)
         slot[var->data.location - VARYING_SLOT_CLIP_DIST0] = var;
   }
   if (compact != NULL) {
      if (glsl_get_length(compact->type) < n)
         compact->type = glsl_array_type(glsl_float_type(), n, sizeof(float));
   } else {
      for (unsigned s = 0; s < DIV_ROUND_UP(n, 4); s++) {
         if (slot[s] != NULL)
            continue;
         slot[s] = nir_variable_create(nir, nir_var_shader_in,
                                       glsl_vec4_type(),
                                       s ? "clip_distance1" : "clip_distance0");
         slot[s]->data.location = VARYING_SLOT_CLIP_DIST0 + s;
         slot[s]->data.interpolation = INTERP_MODE_SMOOTH;
      }
   }

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *vec[2] = { NULL, NULL };
   nir_def *cond = NULL;
   u_foreach_bit(i, mask) {
      nir_def *d;
      if (compact != NULL) {
         d = nir_load_deref(&b, nir_build_deref_array_imm(
                                   &b, nir_build_deref_var(&b, compact), i));
      } else {
         if (vec[i / 4] == NULL)
            vec[i / 4] = nir_load_var(&b, slot[i / 4]);
         d = nir_channel(&b, vec[i / 4], i % 4);
      }
      nir_def *out = nir_flt_imm(&b, d, 0.0);
      cond = cond != NULL ? nir_ior(&b, cond, out) : out;
   }
   /* A demote, not a terminate: a clipped fragment stays a helper for the
    * derivatives of its quad, as a pixel outside a geometrically clipped
    * primitive is.  At the top of the shader, outside all control flow:
    * before the multisample pass (the distance read is the sample's, the
    * physical pixel of the 4x surface) and the control-flow flattening
    * (which defers it to the end of the shader at level 3, the same
    * result for a demote).
    */
   nir_demote_if(&b, cond);
   nir->info.fs.uses_discard = true;
   nir_progress(true, impl, nir_metadata_control_flow);
   return true;
}

/* ------------------------------------------------------------------------
 * UBO range push candidates (genX_draw.c "UBO range push")
 *
 * elk pushes a load_ubo with a constant binding-table index and a constant
 * offset from CURBE when prog_data->ubo_ranges covers it, on Gen4 as on
 * later generations (vec4: elk_vec4_nir.cpp load_ubo and
 * setup_push_ranges, at most 32 registers with the uniforms; FS:
 * elk_fs_nir.cpp load_ubo and assign_constant_locations, at most 16), and
 * pulls everything else.  elk_nir_analyze_ubo_ranges picks the ranges for
 * 3DSTATE_CONSTANT_*'s buffer slots (three or four, one fewer with
 * uniforms); Gen4's CURBE is one buffer the driver fills, so this is the
 * same analysis without that slot rule: 32-byte chunks of each UBO read at
 * constant offsets, contiguous chunks are a range, ranked by elk's score
 * 2 * loads - length, the best four within @budget registers (the last one
 * shortened to fit; the loads past it stay pulls).  Only G4VK_BIND_UBO
 * surfaces (storage buffers read as UBOs can be written by the device) and
 * blocks read with 32-bit loads only (the push path is written for them;
 * nothing else is claimed).
 * ------------------------------------------------------------------------ */

struct ubo_cand_entry {
   struct elk_ubo_range range;
   int benefit;
};

static int
ubo_cand_score(const struct ubo_cand_entry *e)
{
   return 2 * e->benefit - e->range.length;
}

/* Descending score, then ascending block and start (deterministic). */
static int
ubo_cand_cmp(const void *va, const void *vb)
{
   const struct ubo_cand_entry *a = va, *b = vb;
   int d = ubo_cand_score(b) - ubo_cand_score(a);
   if (d == 0)
      d = (int)a->range.block - (int)b->range.block;
   if (d == 0)
      d = (int)a->range.start - (int)b->range.start;
   return d;
}

uint32_t
g4vk_nir_ubo_push_candidates(const nir_shader *nir,
                             const struct g4vk_bind_map *bind,
                             uint32_t budget, struct elk_ubo_range out[4])
{
   memset(out, 0, 4 * sizeof(out[0]));
   if (nir->info.stage != MESA_SHADER_VERTEX &&
       nir->info.stage != MESA_SHADER_FRAGMENT)
      return 0;

   struct ubo_block_use {
      uint64_t chunks;     /* 32-byte chunks read at constant offsets */
      uint8_t uses[64];
      bool refused;        /* read with other than 32-bit loads */
   } *blocks = calloc(G4VK_MAX_STAGE_SURFACES, sizeof(*blocks));
   if (blocks == NULL)
      return 0;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo ||
                !nir_src_is_const(intr->src[0]))
               continue;
            const uint32_t bt = nir_src_as_uint(intr->src[0]);
            if (bt < bind->surface_start ||
                bt - bind->surface_start >= bind->surface_count ||
                bt >= G4VK_MAX_STAGE_SURFACES ||
                bind->surfaces[bt - bind->surface_start].kind != G4VK_BIND_UBO)
               continue;
            struct ubo_block_use *u = &blocks[bt];
            if (intr->def.bit_size != 32) {
               u->refused = true;
               continue;
            }
            if (!nir_src_is_const(intr->src[1]))
               continue;
            const uint32_t offset = nir_src_as_uint(intr->src[1]);
            const uint32_t first = offset / 32;
            if (first >= 64)
               continue;
            const uint32_t end =
               MIN2(DIV_ROUND_UP(offset + 4 * intr->def.num_components, 32),
                    64);
            for (uint32_t c = first; c < end; c++)
               u->chunks |= BITFIELD64_BIT(c);
            if (u->uses[first] < UINT8_MAX)
               u->uses[first]++;
         }
      }
   }

   struct ubo_cand_entry entries[64];
   uint32_t n = 0;
   for (uint32_t bt = 0; bt < G4VK_MAX_STAGE_SURFACES; bt++) {
      const struct ubo_block_use *u = &blocks[bt];
      if (u->refused)
         continue;
      uint64_t chunks = u->chunks;
      while (chunks != 0 && n < ARRAY_SIZE(entries)) {
         const int first = ffsll(chunks) - 1;
         int hole = ffsll(~chunks & ~BITFIELD64_MASK(first)) - 1;
         if (hole < 0)
            hole = 64;
         chunks &= hole < 64 ? ~BITFIELD64_MASK(hole) : 0;
         struct ubo_cand_entry *e = &entries[n++];
         e->range.block = bt;
         e->range.start = first;
         e->range.length = hole - first;
         e->benefit = 0;
         for (int c = first; c < hole; c++)
            e->benefit += u->uses[c];
      }
   }
   free(blocks);

   if (n > 1)
      qsort(entries, n, sizeof(entries[0]), ubo_cand_cmp);
   uint32_t count = 0, regs = 0;
   for (uint32_t i = 0; i < n && count < 4 && regs < budget; i++) {
      if (entries[i].benefit == 0)
         continue;
      out[count] = entries[i].range;
      out[count].length = MIN2(out[count].length, budget - regs);
      regs += out[count].length;
      count++;
   }
   return count;
}
