/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Lowering-equivalence harness: g4vk's per-variant texture lowering
 * (g4vk_nir_tex.c, compiled unchanged into this build of lavapipe) applied
 * to lavapipe's vertex and fragment shaders at draw time, with the key the
 * g4vk driver would compute from the bound image views and samplers.  The
 * lowered shaders then run on llvmpipe, whose texel fetches, size queries
 * and explicit-LOD 2D-array lookups stand in for the Gen4 sampler
 * messages the lowering emits, and dEQP judges the result as it judges
 * lavapipe.  Not a test of elk or of the Gen4 sampler: a test of the
 * lowering's arithmetic (face selection, LOD, seamless edges, per-texel
 * compares, gathers) against the CTS reference.
 *
 * Enabled by G4VK_TEXEMU (unset or 0: plain lavapipe):
 *   1     the driver's lowering (hardware filter inside a cube face);
 *   soft  filtered cube lookups always through the software path
 *         (G4VK_DEBUG=cubesoft in the driver).
 * With it, cube views are created as 2D-array views of their faces (as
 * g4vk samples them), so a cube lookup the hook does not lower is wrong;
 * G4VK_TEXEMU_LOG=1 prints what was lowered and what was skipped.
 *
 * Built by toolchain/texemu.sh with lavapipe-texemu.patch (never part of
 * the driver or of the normal Mesa build).
 */

#include "lvp_private.h"

#include "gallivm/lp_bld_jit_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "util/hash_table.h"
#include "util/u_math.h"
#include "vk_format.h"
#include "util/format/u_format.h"
#include "util/os_misc.h"
#include "util/simple_mtx.h"
#include "util/u_debug.h"

#include "g4vk_nir_tex.h"

#define TEXEMU_MAX_SAMPLER_INDEX 65536

/* G4VK_TS_* bits by llvmpipe sampler index (lvp_sampler_init). */
static uint32_t sampler_bits[TEXEMU_MAX_SAMPLER_INDEX];

struct texemu_slot {
   nir_variable *tex_var, *samp_var;   /* in the captured shader */
   uint32_t tex_elem, samp_elem;
   bool cube;
};

struct texemu_shader {
   nir_shader *nir;                    /* deref form, slots assigned */
   struct texemu_slot slots[G4VK_TEX_KEY_SLOTS];
   uint32_t slot_count;
   struct vk_pipeline_robustness_state robustness;
   bool has_robustness;
   struct hash_table *variants;        /* struct texemu_key -> CSO */
   simple_mtx_t lock;
};

struct texemu_key {
   struct g4vk_tex_key gk;
   uint16_t swizzles[G4VK_TEX_KEY_SLOTS];
};

static uint32_t
key_hash(const void *k)
{
   return _mesa_hash_data(k, sizeof(struct texemu_key));
}

static bool
key_equal(const void *a, const void *b)
{
   return memcmp(a, b, sizeof(struct texemu_key)) == 0;
}

static uint32_t
texemu_mode(void)
{
   static int mode = -1;
   if (mode < 0) {
      const char *e = os_get_option("G4VK_TEXEMU");
      if (e == NULL || !strcmp(e, "0") || !*e)
         mode = 0;
      else if (!strcmp(e, "soft"))
         mode = 2;
      else
         mode = 1;
   }
   return mode;
}

static bool
texemu_log(void)
{
   static int log = -1;
   if (log < 0)
      log = debug_get_bool_option("G4VK_TEXEMU_LOG", false);
   return log;
}

bool
lvp_texemu_enabled(void)
{
   return texemu_mode() != 0;
}

/* g4vk's layout choice (g4vk_image.c g4vk_CreateImage): the native cube
 * layout for six layers of square power-of-two faces in a colour format
 * that is neither integer nor compressed; cube views of every other image
 * are 2D arrays of their faces.
 */
bool
lvp_texemu_native_cube(const struct vk_image *image)
{
   if (!(image->create_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ||
       image->array_layers != 6 || image->extent.width != image->extent.height ||
       !util_is_power_of_two_nonzero(image->extent.width))
      return false;
   const enum pipe_format pf = vk_format_to_pipe_format(image->format);
   return !util_format_is_depth_or_stencil(pf) &&
          !util_format_is_pure_integer(pf) && !util_format_is_compressed(pf) &&
          !getenv("G4VK_TEXEMU_NOCUBELAYOUT");
}

/* Views by llvmpipe texture functions (the descriptor's): G4VK_TX_CUBE_*
 * bits of cube views and G4VK_TX_NPOT, as g4vk_image_view_compute_key.
 * Bit 0 marks an entry; bit 1 a cube view.
 */
static struct hash_table *view_bits;
static simple_mtx_t view_lock = SIMPLE_MTX_INITIALIZER;

void
lvp_texemu_note_view(const void *functions, const struct vk_image_view *view)
{
   if (!lvp_texemu_enabled() || functions == NULL)
      return;
   const bool cube = view->view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
                     view->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
   uint32_t bits = 0;
   if (cube) {
      bits = G4VK_TX_CUBE_ARRAY | 2u;
      if (lvp_texemu_native_cube(view->image))
         bits = (view->base_mip_level > 0 ||
                 view->level_count < view->image->mip_levels ?
                 G4VK_TX_CUBE_BASE : 0) | 2u;
   }
   const VkExtent3D ext = view->extent;
   const bool is_1d = view->view_type == VK_IMAGE_VIEW_TYPE_1D ||
                      view->view_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
   const bool is_3d = view->view_type == VK_IMAGE_VIEW_TYPE_3D;
   if (!util_is_power_of_two_nonzero(ext.width) ||
       (!is_1d && !util_is_power_of_two_nonzero(ext.height)) ||
       (is_3d && !util_is_power_of_two_nonzero(ext.depth)))
      bits |= G4VK_TX_NPOT;
   simple_mtx_lock(&view_lock);
   if (view_bits == NULL)
      view_bits = _mesa_pointer_hash_table_create(NULL);
   _mesa_hash_table_insert(view_bits, functions, (void *)(uintptr_t)(bits | 1u));
   simple_mtx_unlock(&view_lock);
}

/* The G4VK_TX_* bits of the view behind @functions for a slot that @cube
 * looks up as a cube (an unknown cube view: the 2D-array layout).
 */
static uint32_t
view_tex_bits(const void *functions, bool cube)
{
   uint32_t bits = cube ? G4VK_TX_CUBE_ARRAY | 2u : 0;
   simple_mtx_lock(&view_lock);
   struct hash_entry *e = view_bits ? _mesa_hash_table_search(view_bits, functions) : NULL;
   if (e != NULL)
      bits = (uint32_t)(uintptr_t)e->data & ~1u;
   simple_mtx_unlock(&view_lock);
   if (!cube || !(bits & 2u))
      bits &= ~(G4VK_TX_CUBE_ARRAY | G4VK_TX_CUBE_BASE);
   return bits & ~2u;
}

void
lvp_texemu_note_sampler(uint32_t sampler_index,
                        const struct vk_sampler_state *s)
{
   if (!lvp_texemu_enabled() || sampler_index >= TEXEMU_MAX_SAMPLER_INDEX)
      return;
   /* As g4vk_sampler_compute_key (g4vk_objects.c). */
   sampler_bits[sampler_index] = G4VK_TS_VALID |
      (s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? G4VK_TS_MIP_LINEAR : 0) |
      (s->mag_filter == VK_FILTER_LINEAR ? G4VK_TS_MAG_LINEAR : 0) |
      (s->min_filter == VK_FILTER_LINEAR ? G4VK_TS_MIN_LINEAR : 0) |
      (s->compare_enable ? (uint32_t)s->compare_op : VK_COMPARE_OP_ALWAYS)
         << G4VK_TS_CMP_OP_SHIFT |
      (uint32_t)s->address_mode_u << G4VK_TS_WRAP_SHIFT |
      (uint32_t)s->address_mode_v << (G4VK_TS_WRAP_SHIFT + 3) |
      (uint32_t)s->address_mode_w << (G4VK_TS_WRAP_SHIFT + 6);
   uint32_t ib = 0;
   const uint32_t axes =
      (s->address_mode_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) |
      (s->address_mode_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 1 |
      (s->address_mode_w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 2;
   if (axes) {
      uint32_t kind = 0;
      switch (s->border_color) {
      case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
      case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
         kind = 1;
         break;
      case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
      case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
         kind = 2;
         break;
      default:
         break;
      }
      ib = G4VK_IB_SAMPLER_VALID | axes | kind << G4VK_IB_SAMPLER_KIND_SHIFT;
   }
   sampler_bits[sampler_index] |= ib;
}

/* What g4vk emulates (g4vk_nir_lower.c sets G4VK_SHADER_TEX_EMU). */
static bool
needs_emu(const nir_shader *nir, const nir_tex_instr *tex)
{
   const bool vs = nir->info.stage == MESA_SHADER_VERTEX;
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE || tex->op == nir_texop_tg4 ||
       tex->op == nir_texop_lod || (tex->is_shadow && tex->is_array))
      return true;
   if (g4vk_tex_is_npot_wrap_candidate(tex))
      return true;
   return vs && nir_alu_type_get_base_type(tex->dest_type) != nir_type_float &&
          (tex->op == nir_texop_txl || tex->op == nir_texop_txd);
}

static bool
deref_slot(nir_deref_instr *d, nir_variable **var, uint32_t *elem)
{
   *elem = 0;
   if (d->deref_type == nir_deref_type_array) {
      if (!nir_src_is_const(d->arr.index))
         return false;
      *elem = nir_src_as_uint(d->arr.index);
      d = nir_deref_instr_parent(d);
   }
   if (d == NULL || d->deref_type != nir_deref_type_var)
      return false;
   *var = d->var;
   return true;
}

void
lvp_texemu_capture(struct lvp_device *device, nir_shader *nir,
                   struct lvp_shader *shader,
                   const struct vk_pipeline_robustness_state *robustness)
{
   (void)device;
   shader->texemu = NULL;
   if (!lvp_texemu_enabled() || shader->heaps ||
       (nir->info.stage != MESA_SHADER_VERTEX &&
        nir->info.stage != MESA_SHADER_FRAGMENT))
      return;

   bool any = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex &&
                needs_emu(nir, nir_instr_as_tex(instr)))
               any = true;
         }
      }
   }
   if (!any)
      return;

   struct texemu_shader *te = calloc(1, sizeof(*te));
   te->nir = nir_shader_clone(NULL, nir);
   const char *skip = NULL;
   nir_foreach_function_impl(impl, te->nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            const int ti = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
            const int si = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
            struct texemu_slot s = { 0 };
            if (ti < 0 ||
                !deref_slot(nir_src_as_deref(tex->src[ti].src), &s.tex_var,
                            &s.tex_elem)) {
               skip = "a texture without a constant deref";
               break;
            }
            if (si >= 0) {
               if (!deref_slot(nir_src_as_deref(tex->src[si].src), &s.samp_var,
                               &s.samp_elem)) {
                  skip = "a sampler without a constant deref";
                  break;
               }
            }
            s.cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
            uint32_t k;
            for (k = 0; k < te->slot_count; k++) {
               const struct texemu_slot *o = &te->slots[k];
               if (o->tex_var == s.tex_var && o->tex_elem == s.tex_elem &&
                   o->samp_var == s.samp_var && o->samp_elem == s.samp_elem)
                  break;
            }
            if (k == te->slot_count) {
               if (k >= G4VK_TEX_KEY_LOD_SLOTS) {
                  skip = "more than 16 texture/sampler pairs";
                  break;
               }
               te->slots[te->slot_count++] = s;
            }
            te->slots[k].cube |= s.cube;
            tex->texture_index = k;
            tex->sampler_index = k;
            /* The fetch-class entry g4vk_nir_lower.c adds for filtered cube
             * lookups: here the same sampler (see texemu.sh, the harness
             * reads those texels through the application's sampler).
             */
            tex->backend_flags = s.cube && !tex->is_shadow &&
               nir_alu_type_get_base_type(tex->dest_type) == nir_type_float &&
               (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                tex->op == nir_texop_txl || tex->op == nir_texop_txd) ? k + 1 : 0;
         }
      }
   }
   if (skip != NULL) {
      if (texemu_log())
         fprintf(stderr, "g4vk-texemu: %s shader skipped: %s\n",
                 mesa_shader_stage_name(nir->info.stage), skip);
      ralloc_free(te->nir);
      free(te);
      return;
   }
   if (robustness != NULL) {
      te->robustness = *robustness;
      te->has_robustness = true;
   }
   te->variants = _mesa_hash_table_create(NULL, key_hash, key_equal);
   simple_mtx_init(&te->lock, mtx_plain);
   shader->texemu = te;
}


static const uint8_t *
descriptor(struct lvp_descriptor_set **sets, const nir_variable *var,
           uint32_t elem, VkDescriptorType *type)
{
   const uint32_t set = var->data.descriptor_set;
   if (set >= MAX_SETS || sets[set] == NULL || sets[set]->layout == NULL)
      return NULL;
   const struct lvp_descriptor_set_layout *layout = sets[set]->layout;
   if (var->data.binding >= layout->binding_count)
      return NULL;
   const struct lvp_descriptor_set_binding_layout *bl =
      &layout->binding[var->data.binding];
   *type = bl->type;
   return sets[set]->map + bl->offset + elem * bl->stride;
}

/* The g4vk key of the slot's view (G4VK_IB_TEX_* / G4VK_TX_*, as
 * g4vk_image_view_compute_key) and sampler, from the bound descriptors.
 */
static void
fill_key(struct lvp_device *device, const struct texemu_shader *te,
         struct lvp_descriptor_set **sets, struct texemu_key *key)
{
   memset(key, 0, sizeof(*key));
   for (uint32_t k = 0; k < te->slot_count; k++) {
      const struct texemu_slot *s = &te->slots[k];
      VkDescriptorType type;
      const uint8_t *d = descriptor(sets, s->tex_var, s->tex_elem, &type);
      if (d == NULL)
         continue;
      const struct lp_texture_functions *f = NULL;
      if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
         f = ((const struct lvp_image_sampler_descriptor *)d)->image.functions;
      else
         f = ((const struct lp_image_descriptor *)d)->functions;
      const uint8_t *sd = d;
      VkDescriptorType stype = type;
      if (s->samp_var != NULL)
         sd = descriptor(sets, s->samp_var, s->samp_elem, &stype);
      const struct lp_sampler_descriptor *samp = sd == NULL ? NULL :
         (const struct lp_sampler_descriptor *)
            (sd + lvp_get_sampler_descriptor_offset(stype));

      if (f != NULL && f != device->null_texture_handle->functions) {
         const struct lp_static_texture_state *ts = &f->state.static_state;
         const enum pipe_format pf = ts->format;
         const uint32_t channels =
            util_format_get_nr_components(pf) << G4VK_IB_TEX_CHANNELS_SHIFT;
         if (util_format_is_pure_integer(pf)) {
            key->gk.tex[k] = G4VK_IB_TEX_INT | channels;
         } else {
            key->gk.tex[k] = channels;
            if (util_format_is_depth_or_stencil(pf)) {
               key->gk.tex[k] |= G4VK_TX_DEPTH;
               if (!util_format_is_float(pf))
                  key->gk.tex[k] |= G4VK_TX_DEPTH_UNORM;
            }
         }
         key->gk.tex[k] |= view_tex_bits(f, s->cube);
         /* The view swizzle llvmpipe applies to every fetch, in the key
          * encoding (g4vk_image.c view_key_swizzle): the border colour of
          * the emulation is swizzled with it.
          */
         const unsigned sw[4] = { ts->swizzle_r, ts->swizzle_g, ts->swizzle_b,
                                  ts->swizzle_a };
         uint16_t enc = 0x8000;
         bool identity = true;
         for (uint32_t c = 0; c < 4; c++) {
            const unsigned v = sw[c] <= PIPE_SWIZZLE_W ? sw[c] :
                               sw[c] == PIPE_SWIZZLE_1 ? 5 : 4;
            identity &= v == c;
            enc |= v << (3 * c);
         }
         key->swizzles[k] = identity ? 0 : enc;
      }
      if (samp != NULL && samp->sampler_index < TEXEMU_MAX_SAMPLER_INDEX &&
          (sampler_bits[samp->sampler_index] & G4VK_TS_VALID)) {
         const uint32_t bits = sampler_bits[samp->sampler_index];
         key->gk.samp[k] = bits;
         key->gk.lod[k][0] = samp->jit.lod_bias;
         key->gk.lod[k][1] = CLAMP(samp->jit.min_lod, -1000.0f, 1000.0f);
         key->gk.lod[k][2] = CLAMP(samp->jit.max_lod, -1000.0f, 1000.0f);
      }
   }
}

/* The variable of @nir (a clone of the captured shader) with the binding
 * of @orig.
 */
static nir_variable *
find_var(nir_shader *nir, const nir_variable *orig)
{
   nir_foreach_variable_with_modes(v, nir, nir_var_uniform | nir_var_image) {
      if (v->data.descriptor_set == orig->data.descriptor_set &&
          v->data.binding == orig->data.binding)
         return v;
   }
   UNREACHABLE("texemu: the binding of a slot is not in the clone");
}

/* Gives each texture instruction the lowering created (or kept) without a
 * texture reference the deref of its slot again, built in front of it.
 */
static void
reattach_derefs(nir_shader *nir, const struct texemu_shader *te)
{
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->texture_index >= te->slot_count)
               continue;
            const struct texemu_slot *s = &te->slots[tex->texture_index];
            b.cursor = nir_before_instr(instr);
            if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) < 0) {
               nir_variable *tv = find_var(nir, s->tex_var);
               nir_deref_instr *d = nir_build_deref_var(&b, tv);
               if (glsl_type_is_array(tv->type))
                  d = nir_build_deref_array_imm(&b, d, s->tex_elem);
               nir_tex_instr_add_src(tex, nir_tex_src_texture_deref, &d->def);
            }
            if (s->samp_var != NULL &&
                nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) < 0) {
               nir_variable *sv = find_var(nir, s->samp_var);
               nir_deref_instr *d = nir_build_deref_var(&b, sv);
               if (glsl_type_is_array(sv->type))
                  d = nir_build_deref_array_imm(&b, d, s->samp_elem);
               nir_tex_instr_add_src(tex, nir_tex_src_sampler_deref, &d->def);
            }
         }
      }
      nir_progress(true, impl, nir_metadata_control_flow);
   }
}

static void *
compile_variant(struct lvp_device *device, struct lvp_shader *shader,
                struct texemu_shader *te, const struct texemu_key *key)
{
   nir_shader *nir = nir_shader_clone(NULL, te->nir);
   const uint32_t flags = texemu_mode() == 2 ? G4VK_TEX_EMU_CUBE_SOFT : 0;
   const char *err = g4vk_nir_lower_tex_emu(nir, key->swizzles, &key->gk, flags);
   if (err != NULL) {
      fprintf(stderr, "g4vk-texemu: %s shader: the lowering refused %s\n",
              mesa_shader_stage_name(nir->info.stage), err);
      ralloc_free(nir);
      return NULL;
   }
   reattach_derefs(nir, te);
   nir_validate_shader(nir, "g4vk-texemu after the lowering");
   if (texemu_log()) {
      fprintf(stderr, "g4vk-texemu: %s variant, %u slots\n",
              mesa_shader_stage_name(nir->info.stage), te->slot_count);
   }

   /* lavapipe's optimization loop ran on the captured shader (it lowers
    * flrp and the ops the algebraic pass expands for llvmpipe), so it runs
    * on the lowered code too, as g4vk's pipeline does after the lowering.
    * The captured shader is marked flrp_lowered, which would skip it.
    */
   nir->info.flrp_lowered = false;
   lvp_shader_optimize(nir);
   lvp_shader_lower_tail(device, nir, shader,
                         te->has_robustness ? &te->robustness : NULL, NULL);
   if (debug_get_bool_option("G4VK_TEXEMU_PRINT", false))
      nir_print_shader(nir, stderr);
   return lvp_shader_compile(device, shader, nir);
}

void *
lvp_texemu_variant(struct lvp_device *device, struct lvp_shader *shader,
                   struct lvp_descriptor_set **sets)
{
   struct texemu_shader *te = shader->texemu;
   if (te == NULL)
      return NULL;
   struct texemu_key key;
   fill_key(device, te, sets, &key);
   simple_mtx_lock(&te->lock);
   struct hash_entry *e =
      _mesa_hash_table_search_pre_hashed(te->variants, key_hash(&key), &key);
   void *cso = NULL;
   if (e != NULL) {
      cso = e->data;
   } else {
      cso = compile_variant(device, shader, te, &key);
      struct texemu_key *stored = malloc(sizeof(*stored));
      *stored = key;

      _mesa_hash_table_insert_pre_hashed(te->variants, key_hash(stored),
                                         stored, cso);
   }
   simple_mtx_unlock(&te->lock);
   return cso;
}
