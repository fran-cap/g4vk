/* Copyright © 2026 g4vk contributors
 * Copyright © 2019 Red Hat.
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: lavapipe lvp_pipeline.c, lvp_image.c.
 *
 * Compute on the CPU (docs/design/m5b-cpu-compute-storage-msaa.md, section
 * 1): Gen4 has no compute pipeline, so compute shaders run in an llvmpipe
 * screen and context embedded in the driver and driven through
 * pipe_context, as GL state trackers drive it.
 *
 * - The screen is created on first use (the first compute shader, or the
 *   first query of the compute NIR options), the context with it per
 *   device, so device creation does not pay for LLVM.  One mutex per
 *   device serialises every use of the context (pipeline creation threads
 *   and the submitting thread).
 * - Buffers are not pipe resources: UBOs and SSBOs are lowered to
 *   bounds-checked global memory (nir_address_format_64bit_bounded_global)
 *   at the CPU address of the BO's write-combined map.  The addresses and
 *   sizes come from a descriptor table in constant buffer 0, after the push
 *   constants:
 *
 *     [0, G4VK_MAX_PUSH_SIZE)       push constants
 *     [G4VK_CS_TABLE_OFFSET, ...)   per descriptor: u64 address, u32 size,
 *                                   u32 0 (the bounded-global vec4)
 *
 *   The table is resolved when vkCmdDispatch* is recorded (bound sets,
 *   dynamic offsets) and copied into the CPU job.
 * - A dispatch is a CPU job (G4VK_HOST_OP_CPU_JOB, g4vk_cmd_buffer.c): it
 *   runs at submit time after every GPU command recorded before it has
 *   executed, and before anything recorded after it is submitted.
 *   llvmpipe's launch_grid returns when the grid has run. */

#include "g4vk_private.h"

#include "compiler/nir/nir_serialize.h"
#include "nir_builder.h"
#include "util/format/u_format.h"
#include "util/streaming-load-memcpy.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "vk_format.h"
#include "vk_descriptor_set_layout.h"
#include "vk_shader.h"

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/sw_winsys.h"
#include "gallivm/lp_bld_init.h"
#include "gallivm/lp_bld_type.h"
#include "llvmpipe/lp_public.h"
#include "sw/null/null_sw_winsys.h"

#define G4VK_CS_TABLE_OFFSET G4VK_MAX_PUSH_SIZE
#define G4VK_CS_ENTRY_SIZE   16

static void
cmd_refuse_cs(struct g4vk_cmd_buffer *cmd, const char *what)
{
   mesa_loge("g4vk: %s is not implemented yet", what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* ------------------------------------------------------------------------
 * Screen and context
 * ------------------------------------------------------------------------ */

static struct pipe_screen *
cpu_screen(struct g4vk_physical_device *pdevice)
{
   simple_mtx_lock(&pdevice->cpu_mtx);
   if (pdevice->cpu_screen == NULL) {
      struct sw_winsys *ws = null_sw_create();
      if (ws != NULL) {
         pdevice->cpu_screen = llvmpipe_create_screen(ws);
         if (pdevice->cpu_screen == NULL)
            ws->destroy(ws);
      }
      if (pdevice->cpu_screen == NULL)
         mesa_loge("g4vk: llvmpipe screen creation failed");
   }
   simple_mtx_unlock(&pdevice->cpu_mtx);
   return pdevice->cpu_screen;
}

void
g4vk_cpu_physical_device_init(struct g4vk_physical_device *pdevice)
{
   simple_mtx_init(&pdevice->cpu_mtx, mtx_plain);
}

void
g4vk_cpu_physical_device_finish(struct g4vk_physical_device *pdevice)
{
   if (pdevice->cpu_screen != NULL)
      pdevice->cpu_screen->destroy(pdevice->cpu_screen);
   simple_mtx_destroy(&pdevice->cpu_mtx);
}

uint32_t
g4vk_cpu_subgroup_size(void)
{
   /* llvmpipe's SIMD width in 32-bit lanes (lavapipe reports the same):
    * 4 with SSE on the Core 2.
    */
   lp_build_init();
   return lp_native_vector_width / 32;
}

/* The context, created on first use; the caller holds device->cpu_mtx. */
static struct pipe_context *
cpu_context_locked(struct g4vk_device *device)
{
   if (device->cpu_ctx == NULL) {
      struct pipe_screen *screen = cpu_screen(device->physical);
      if (screen != NULL)
         device->cpu_ctx = screen->context_create(screen, NULL, 0);
      if (device->cpu_ctx == NULL)
         mesa_loge("g4vk: llvmpipe context creation failed");
   }
   return device->cpu_ctx;
}

void
g4vk_cpu_device_init(struct g4vk_device *device)
{
   simple_mtx_init(&device->cpu_mtx, mtx_plain);
}

void
g4vk_cpu_device_finish(struct g4vk_device *device)
{
   if (device->cpu_ctx != NULL) {
      if (device->cpu_release_cs != NULL) {
         device->cpu_ctx->delete_compute_state(device->cpu_ctx,
                                               device->cpu_release_cs);
      }
      device->cpu_ctx->destroy(device->cpu_ctx);
   }
   simple_mtx_destroy(&device->cpu_mtx);
}

const struct nir_shader_compiler_options *
g4vk_cs_nir_options(struct g4vk_physical_device *pdevice)
{
   struct pipe_screen *screen = cpu_screen(pdevice);
   return screen != NULL ? screen->nir_options[MESA_SHADER_COMPUTE] : NULL;
}

struct spirv_to_nir_options
g4vk_cs_spirv_options(void)
{
   return (struct spirv_to_nir_options) {
      .ubo_addr_format = nir_address_format_64bit_bounded_global,
      .ssbo_addr_format = nir_address_format_64bit_bounded_global,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_logical,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 16,
      .min_ssbo_alignment = 4,
   };
}

/* ------------------------------------------------------------------------
 * NIR
 * ------------------------------------------------------------------------ */

static void
shared_var_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   assert(glsl_type_is_vector_or_scalar(type));
   const uint32_t comp_size =
      glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   *size = comp_size * glsl_get_vector_elements(type);
   *align = comp_size;
}

static void
cs_optimize(nir_shader *nir)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_split_array_vars, nir_var_function_temp);
      NIR_PASS(progress, nir, nir_shrink_vec_array_vars, nir_var_function_temp);
      NIR_PASS(progress, nir, nir_opt_deref);
      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_opt_copy_prop_vars);
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_remove_phis);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);
      NIR_PASS(progress, nir, nir_opt_undef);
      /* As lavapipe: scalarized here, so that what scalarizing produces
       * (pack_half_2x16_split from pack_half_2x16) still meets
       * nir_opt_algebraic's lowering; llvmpipe scalarizes again after its
       * last algebraic pass and has no code for those ops.
       */
      NIR_PASS(progress, nir, nir_lower_alu_to_scalar, NULL, NULL);
      NIR_PASS(progress, nir, nir_opt_loop_unroll);
   } while (progress);
}

/* State-independent lowering (vk_device_shader_ops::preprocess_nir), the
 * parts of lavapipe's lvp_shader_lower() that apply.
 */
void
g4vk_cs_preprocess_nir(nir_shader *nir)
{
   const struct nir_lower_subgroups_options subgroup_opts = {
      .lower_quad = true,
      .lower_quad_vote = true,
      .ballot_components = 1,
      .ballot_bit_size = 32,
      .lower_inverse_ballot = true,
      .lower_rotate_to_shuffle = true,
   };
   NIR_PASS(_, nir, nir_lower_subgroups, &subgroup_opts);
   NIR_PASS(_, nir, nir_lower_system_values);
   const struct nir_lower_compute_system_values_options csv = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &csv);
   /* As lavapipe: shader_temp variables (GLSL globals) become function
    * temporaries, which nir_lower_vars_to_ssa handles.  Left as derefs,
    * a global written under a divergent branch reached llvmpipe as a
    * uniform source (lp_bld_nir_soa.c get_instr_src_vec assert,
    * dEQP-VK.glsl.constant_expressions.other.switch_case_compute).
    */
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   cs_optimize(nir);
}

/* Descriptors of a compute shader: every (set, binding) it uses gets
 * consecutive table slots, one per array element.
 */
struct cs_lower_state {
   const struct vk_shader_compile_info *info;
   struct g4vk_cs_shader *shader;
   const char *unsupported;
};

static int
cs_binding_slot(struct cs_lower_state *st, uint32_t set, uint32_t binding)
{
   struct g4vk_cs_shader *s = st->shader;
   for (uint32_t i = 0; i < s->binding_count; i++) {
      if (s->bindings[i].set == set && s->bindings[i].binding == binding)
         return i;
   }
   if (set >= st->info->set_layout_count ||
       st->info->set_layouts[set] == NULL) {
      st->unsupported = "a descriptor set the pipeline layout lacks";
      return -1;
   }
   const struct g4vk_descriptor_set_layout *layout =
      container_of(st->info->set_layouts[set],
                   struct g4vk_descriptor_set_layout, vk);
   if (binding >= layout->binding_count ||
       layout->bindings[binding].descriptor_count == 0) {
      st->unsupported = "a binding the set layout lacks";
      return -1;
   }
   if (s->binding_count == G4VK_CS_MAX_BINDINGS) {
      st->unsupported = "more descriptors than the CPU path supports";
      return -1;
   }
   s->bindings[s->binding_count] = (struct g4vk_cs_binding) {
      .set = set,
      .binding = binding,
      .count = layout->bindings[binding].descriptor_count,
      .slot = G4VK_CS_NO_SLOT,
      .tex = G4VK_CS_NO_SLOT,
      .samp = G4VK_CS_NO_SLOT,
      .img = G4VK_CS_NO_SLOT,
   };
   return s->binding_count++;
}

enum cs_space { CS_BUF, CS_TEX, CS_SAMP, CS_IMG };

/* First slot of binding @i in slot space @space, allocated on first use;
 * G4VK_CS_NO_SLOT (and st->unsupported) when the space is full.
 */
static uint32_t
cs_space_base(struct cs_lower_state *st, int i, enum cs_space space)
{
   struct g4vk_cs_shader *s = st->shader;
   struct g4vk_cs_binding *bnd = &s->bindings[i];
   uint32_t *base, *count, max;
   switch (space) {
   case CS_BUF:
      base = &bnd->slot, count = &s->slot_count, max = G4VK_CS_MAX_SLOTS;
      break;
   case CS_TEX:
      base = &bnd->tex, count = &s->tex_count, max = G4VK_CS_MAX_TEXTURES;
      break;
   case CS_SAMP:
      base = &bnd->samp, count = &s->samp_count, max = G4VK_CS_MAX_SAMPLERS;
      break;
   default:
      base = &bnd->img, count = &s->img_count, max = G4VK_CS_MAX_IMAGES;
      break;
   }
   if (*base == G4VK_CS_NO_SLOT) {
      if (*count + bnd->count > max) {
         st->unsupported = "more descriptors than the CPU path supports";
         return G4VK_CS_NO_SLOT;
      }
      *base = *count;
      *count += bnd->count;
   }
   return *base;
}

static bool
cs_lower_descriptors_instr(nir_builder *b, nir_intrinsic_instr *intr,
                           void *data)
{
   struct cs_lower_state *st = data;

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      b->cursor = nir_before_instr(&intr->instr);
      const int i = cs_binding_slot(st, nir_intrinsic_desc_set(intr),
                                    nir_intrinsic_binding(intr));
      if (i < 0)
         return false;
      const uint32_t base = cs_space_base(st, i, CS_BUF);
      if (base == G4VK_CS_NO_SLOT)
         return false;
      const struct g4vk_cs_binding *bnd = &st->shader->bindings[i];
      /* Out-of-range array indices are undefined; stay inside the table. */
      nir_def *slot =
         nir_iadd_imm(b, nir_umin(b, intr->src[0].ssa,
                                  nir_imm_int(b, bnd->count - 1)),
                      base);
      nir_def *comps[NIR_MAX_VEC_COMPONENTS] = { slot };
      for (uint32_t c = 1; c < intr->def.num_components; c++)
         comps[c] = nir_imm_int(b, 0);
      nir_def_replace(&intr->def,
                      nir_vec(b, comps, intr->def.num_components));
      return true;
   }
   case nir_intrinsic_vulkan_resource_reindex: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *idx = intr->src[0].ssa;
      nir_def *slot = nir_iadd(b, nir_channel(b, idx, 0), intr->src[1].ssa);
      nir_def_replace(&intr->def,
                      nir_vector_insert_imm(b, idx, slot, 0));
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *slot = nir_channel(b, intr->src[0].ssa, 0);
      nir_def *off = nir_iadd_imm(b, nir_imul_imm(b, slot, G4VK_CS_ENTRY_SIZE),
                                  G4VK_CS_TABLE_OFFSET);
      /* {address low, address high, size, 0}: the bounded-global form. */
      assert(intr->def.num_components == 4 && intr->def.bit_size == 32);
      nir_def *desc = nir_load_ubo(b, 4, 32, nir_imm_int(b, 0), off,
                                   .align_mul = 16, .align_offset = 0,
                                   .range_base = 0, .range = ~0);
      nir_def_replace(&intr->def, desc);
      return true;
   }
   case nir_intrinsic_load_push_constant: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *off = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
      nir_def *v = nir_load_ubo(b, intr->def.num_components,
                                intr->def.bit_size, nir_imm_int(b, 0), off,
                                .align_mul = 4, .align_offset = 0,
                                .range_base = 0, .range = G4VK_MAX_PUSH_SIZE);
      nir_def_replace(&intr->def, v);
      return true;
   }
   default:
      return false;
   }
}

/* Slot of the descriptor a texture or image deref names, in @space: the
 * binding's base plus a constant array index in *base, a dynamic index
 * (clamped to the array) in *offset, else NULL.  False if not supported.
 */
static bool
cs_deref_slot(nir_builder *b, struct cs_lower_state *st,
              nir_deref_instr *deref, enum cs_space space,
              uint32_t *base, nir_def **offset)
{
   nir_def *index = NULL;
   *offset = NULL;
   if (deref->deref_type == nir_deref_type_array) {
      index = deref->arr.index.ssa;
      deref = nir_deref_instr_parent(deref);
   }
   if (deref->deref_type != nir_deref_type_var) {
      st->unsupported = "arrays of arrays of descriptors";
      return false;
   }
   const nir_variable *var = deref->var;
   const int i = cs_binding_slot(st, var->data.descriptor_set,
                                 var->data.binding);
   if (i < 0)
      return false;
   *base = cs_space_base(st, i, space);
   if (*base == G4VK_CS_NO_SLOT)
      return false;
   const uint32_t count = st->shader->bindings[i].count;
   if (index != NULL) {
      if (nir_src_is_const(nir_src_for_ssa(index))) {
         *base += MIN2(nir_src_as_uint(nir_src_for_ssa(index)), count - 1);
      } else {
         /* Out-of-range indices are undefined; stay inside the binding. */
         *offset = nir_umin(b, index, nir_imm_int(b, count - 1));
      }
   }
   return true;
}

static bool
cs_lower_tex(nir_builder *b, struct cs_lower_state *st, nir_tex_instr *tex)
{
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_MS) {
      /* The shadow of a 4-sample image is its 2W x 2H surface. */
      bool removed;
      st->unsupported = g4vk_nir_lower_ms_tex(tex, &removed);
      if (st->unsupported != NULL || removed)
         return st->unsupported == NULL;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   }
   b->cursor = nir_before_instr(&tex->instr);
   int idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (idx >= 0) {
      uint32_t base;
      nir_def *offset;
      if (!cs_deref_slot(b, st, nir_src_as_deref(tex->src[idx].src), CS_TEX,
                         &base, &offset))
         return false;
      nir_tex_instr_remove_src(tex, idx);
      tex->texture_index = base;
      if (offset != NULL)
         nir_tex_instr_add_src(tex, nir_tex_src_texture_offset, offset);
   }
   idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   if (idx >= 0) {
      uint32_t base;
      nir_def *offset;
      if (!cs_deref_slot(b, st, nir_src_as_deref(tex->src[idx].src), CS_SAMP,
                         &base, &offset))
         return false;
      nir_tex_instr_remove_src(tex, idx);
      tex->sampler_index = base;
      if (offset != NULL)
         nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset, offset);
   }
   return true;
}

static bool
cs_lower_image(nir_builder *b, struct cs_lower_state *st,
               nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples:
      break;
   default:
      return false;
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   const enum glsl_sampler_dim dim =
      glsl_get_sampler_dim(glsl_without_array(deref->type));
   if (dim == GLSL_SAMPLER_DIM_MS || dim == GLSL_SAMPLER_DIM_SUBPASS ||
       dim == GLSL_SAMPLER_DIM_SUBPASS_MS) {
      st->unsupported = "multisampled images or input attachments";
      return false;
   }
   uint32_t base;
   nir_def *offset;
   if (!cs_deref_slot(b, st, deref, CS_IMG, &base, &offset))
      return false;
   if (intr->intrinsic == nir_intrinsic_image_deref_store ||
       intr->intrinsic == nir_intrinsic_image_deref_atomic ||
       intr->intrinsic == nir_intrinsic_image_deref_atomic_swap) {
      /* A dynamic index may reach any element of the binding. */
      uint32_t first = base, n = 1;
      if (offset != NULL) {
         for (uint32_t i = 0; i < st->shader->binding_count; i++) {
            const struct g4vk_cs_binding *x = &st->shader->bindings[i];
            if (x->img == base)
               first = x->img, n = x->count;
         }
      }
      st->shader->img_written |= BITFIELD64_RANGE(first, n);
   }
   nir_def *index = offset != NULL ? nir_iadd_imm(b, offset, base)
                                   : nir_imm_int(b, base);
   nir_rewrite_image_intrinsic(intr, index, false);
   return true;
}

static bool
cs_lower_tex_image_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct cs_lower_state *st = data;
   if (st->unsupported != NULL)
      return false;
   if (instr->type == nir_instr_type_tex)
      return cs_lower_tex(b, st, nir_instr_as_tex(instr));
   if (instr->type == nir_instr_type_intrinsic)
      return cs_lower_image(b, st, nir_instr_as_intrinsic(instr));
   return false;
}

/* UBO loads in the bounded-global format become load_global_constant_bounded,
 * which llvmpipe does not implement: a load guarded by the bound, zero
 * outside it (robustBufferAccess).
 */
static bool
cs_lower_bounded_load(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_global_constant_bounded)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *base = intr->src[0].ssa;
   nir_def *offset = intr->src[1].ssa;
   nir_def *bound = intr->src[2].ssa;
   const uint32_t bytes = intr->def.num_components * intr->def.bit_size / 8;

   /* offset + bytes <= bound, without overflow. */
   nir_def *in_bounds =
      nir_iand(b, nir_uge_imm(b, bound, bytes),
               nir_uge(b, nir_iadd_imm(b, bound, -(int64_t)bytes), offset));
   nir_def *zero = nir_imm_zero(b, intr->def.num_components,
                                intr->def.bit_size);
   nir_push_if(b, in_bounds);
   nir_def *val =
      nir_load_global_constant(b, intr->def.num_components,
                               intr->def.bit_size,
                               nir_iadd(b, base, nir_u2u64(b, offset)),
                               .access = nir_intrinsic_access(intr),
                               .align_mul = nir_intrinsic_align_mul(intr),
                               .align_offset = nir_intrinsic_align_offset(intr));
   nir_pop_if(b, NULL);
   nir_def_replace(&intr->def, nir_if_phi(b, val, zero));
   return true;
}

static const char *
cs_unsupported(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex) {
               nir_tex_instr *tex = nir_instr_as_tex(instr);
               if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
                   nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0)
                  return "texture derefs the CPU path does not lower";
               if (tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS ||
                   tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS_MS)
                  return "multisampled images or input attachments";
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_vulkan_resource_index:
            case nir_intrinsic_load_vulkan_descriptor:
            case nir_intrinsic_image_deref_load:
            case nir_intrinsic_image_deref_store:
            case nir_intrinsic_image_deref_atomic:
            case nir_intrinsic_image_deref_atomic_swap:
            case nir_intrinsic_image_deref_size:
            case nir_intrinsic_image_deref_samples:
               return "descriptors the CPU path does not lower";
            default:
               break;
            }
         }
      }
   }
   return NULL;
}

/* Lowers @nir for llvmpipe and fills @shader's binding map.  NULL, or what
 * is not supported.
 */
static const char *
cs_lower(struct pipe_screen *screen, nir_shader *nir,
         const struct vk_shader_compile_info *info,
         struct g4vk_cs_shader *shader)
{
   NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
            shared_var_info);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_64bit_bounded_global);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, cs_lower_bounded_load,
            nir_metadata_none, NULL);

   struct cs_lower_state st = { .info = info, .shader = shader };
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, cs_lower_descriptors_instr,
            nir_metadata_control_flow, &st);
   if (st.unsupported != NULL)
      return st.unsupported;

   const nir_lower_tex_options tex_options = {
      .lower_tg4_offsets = true,
   };
   NIR_PASS(_, nir, nir_lower_tex, &tex_options);
   NIR_PASS(_, nir, nir_shader_instructions_pass, cs_lower_tex_image_instr,
            nir_metadata_control_flow, &st);
   if (st.unsupported != NULL)
      return st.unsupported;

   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_temp | nir_var_function_temp | nir_var_mem_ubo |
            nir_var_mem_ssbo | nir_var_mem_push_const | nir_var_uniform |
            nir_var_image, NULL);
   NIR_PASS(_, nir, nir_lower_int64);
   cs_optimize(nir);
   NIR_PASS(_, nir, nir_opt_algebraic_late);
   NIR_PASS(_, nir, nir_opt_dce);
   /* As lavapipe (lvp_shader_optimize): copy_deref left on variables that
    * nir_lower_vars_to_ssa could not remove (dynamically indexed function
    * temporaries, OpCopyMemory) becomes loads and stores; llvmpipe has no
    * code for copy_deref and drops it.
    */
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
   NIR_PASS(_, nir, nir_opt_dce);
   /* llvmpipe's own lowering (lp_build_opt_nir: nir_lower_pack, fp16
    * casts, subgroups...), as lavapipe runs it before creating the state:
    * without it pack/unpackHalf2x16 reach the backend unlowered.
    */
   screen->finalize_nir(screen, nir, true);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   return cs_unsupported(nir);
}

/* ------------------------------------------------------------------------
 * vk_shader
 * ------------------------------------------------------------------------ */

static void
g4vk_cs_shader_destroy(struct vk_device *vk_device,
                       struct vk_shader *vk_shader,
                       const VkAllocationCallbacks *pAllocator)
{
   struct g4vk_device *device =
      container_of(vk_device, struct g4vk_device, vk);
   struct g4vk_cs_shader *shader =
      container_of(vk_shader, struct g4vk_cs_shader, vk);

   if (shader->cso != NULL) {
      simple_mtx_lock(&device->cpu_mtx);
      device->cpu_ctx->delete_compute_state(device->cpu_ctx, shader->cso);
      simple_mtx_unlock(&device->cpu_mtx);
   }
   ralloc_free(shader->nir);
   vk_shader_free(vk_device, pAllocator, vk_shader);
}

static bool
g4vk_cs_shader_serialize(struct vk_device *vk_device,
                         const struct vk_shader *vk_shader, struct blob *blob)
{
   const struct g4vk_cs_shader *shader =
      container_of(vk_shader, struct g4vk_cs_shader, vk);

   blob_write_uint32(blob, MESA_SHADER_COMPUTE);
   blob_write_uint32(blob, shader->binding_count);
   blob_write_uint32(blob, shader->slot_count);
   blob_write_uint32(blob, shader->tex_count);
   blob_write_uint32(blob, shader->samp_count);
   blob_write_uint32(blob, shader->img_count);
   blob_write_uint64(blob, shader->img_written);
   blob_write_bytes(blob, shader->bindings,
                    shader->binding_count * sizeof(shader->bindings[0]));
   nir_serialize(blob, shader->nir, true);
   return !blob->out_of_memory;
}

static VkResult
g4vk_cs_shader_get_executable_properties(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t *executable_count, VkPipelineExecutablePropertiesKHR *properties)
{
   *executable_count = 0;
   return VK_SUCCESS;
}

static VkResult
g4vk_cs_shader_get_executable_statistics(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t executable_index, uint32_t *statistic_count,
   VkPipelineExecutableStatisticKHR *statistics)
{
   *statistic_count = 0;
   return VK_SUCCESS;
}

static VkResult
g4vk_cs_shader_get_executable_internal_representations(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t executable_index, uint32_t *internal_representation_count,
   VkPipelineExecutableInternalRepresentationKHR *internal_representations)
{
   *internal_representation_count = 0;
   return VK_SUCCESS;
}

static const struct vk_shader_ops g4vk_cs_shader_ops = {
   .destroy = g4vk_cs_shader_destroy,
   .serialize = g4vk_cs_shader_serialize,
   .get_executable_properties = g4vk_cs_shader_get_executable_properties,
   .get_executable_statistics = g4vk_cs_shader_get_executable_statistics,
   .get_executable_internal_representations =
      g4vk_cs_shader_get_executable_internal_representations,
};

/* Creates the llvmpipe state from a clone of @shader->nir (llvmpipe takes
 * ownership of the NIR it is given).
 */
static VkResult
cs_create_cso(struct g4vk_device *device, struct g4vk_cs_shader *shader)
{
   for (uint32_t i = 0; i < 3; i++)
      shader->block[i] = shader->nir->info.workgroup_size[i];

   /* llvmpipe keys its variants on these (GL linking sets them). */
   shader_info *si = &shader->nir->info;
   BITSET_ZERO(si->textures_used);
   BITSET_ZERO(si->samplers_used);
   BITSET_ZERO(si->images_used);
   if (shader->tex_count)
      BITSET_SET_RANGE(si->textures_used, 0, shader->tex_count - 1);
   if (shader->samp_count)
      BITSET_SET_RANGE(si->samplers_used, 0, shader->samp_count - 1);
   if (shader->img_count)
      BITSET_SET_RANGE(si->images_used, 0, shader->img_count - 1);

   simple_mtx_lock(&device->cpu_mtx);
   struct pipe_context *ctx = cpu_context_locked(device);
   if (ctx != NULL) {
      nir_shader *clone = nir_shader_clone(NULL, shader->nir);
      const struct pipe_compute_state state = {
         .ir_type = PIPE_SHADER_IR_NIR,
         .prog = clone,
         .static_shared_mem = clone->info.shared_size,
      };
      shader->cso = ctx->create_compute_state(ctx, &state);
   }
   simple_mtx_unlock(&device->cpu_mtx);
   if (shader->cso == NULL)
      return g4vk_loud_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                              "llvmpipe compute state creation failed");
   return VK_SUCCESS;
}

VkResult
g4vk_cs_compile(struct g4vk_device *device,
                struct vk_shader_compile_info *info,
                const VkAllocationCallbacks *pAllocator,
                struct vk_shader **out)
{
   nir_shader *nir = info->nir;

   /* Without a screen the NIR was built with the fallback options of
    * g4vk_get_nir_options and cannot be lowered for llvmpipe.
    */
   struct pipe_screen *screen = cpu_screen(device->physical);
   if (screen == NULL) {
      ralloc_free(nir);
      return g4vk_loud_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                              "llvmpipe screen creation failed");
   }

   struct g4vk_cs_shader *shader =
      vk_shader_zalloc(&device->vk, &g4vk_cs_shader_ops, MESA_SHADER_COMPUTE,
                       pAllocator, sizeof(*shader));
   if (shader == NULL) {
      ralloc_free(nir);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (nir->info.workgroup_size_variable) {
      ralloc_free(nir);
      vk_shader_free(&device->vk, pAllocator, &shader->vk);
      return g4vk_loud_errorf(device, VK_ERROR_FEATURE_NOT_PRESENT,
                              "variable workgroup sizes are not supported");
   }

   const char *unsupported =
      cs_lower(screen, nir, info, shader);
   if (unsupported != NULL) {
      ralloc_free(nir);
      vk_shader_free(&device->vk, pAllocator, &shader->vk);
      return g4vk_loud_errorf(device, VK_ERROR_FEATURE_NOT_PRESENT,
                              "compute shader uses %s, not implemented yet",
                              unsupported);
   }
   shader->nir = nir;

   VkResult result = cs_create_cso(device, shader);
   if (result != VK_SUCCESS) {
      vk_shader_destroy(&device->vk, &shader->vk, pAllocator);
      return result;
   }
   *out = &shader->vk;
   return VK_SUCCESS;
}

VkResult
g4vk_cs_deserialize(struct g4vk_device *device, struct blob_reader *blob,
                    const VkAllocationCallbacks *pAllocator,
                    struct vk_shader **out)
{
   const struct nir_shader_compiler_options *options =
      g4vk_cs_nir_options(device->physical);
   if (options == NULL)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   struct g4vk_cs_shader *shader =
      vk_shader_zalloc(&device->vk, &g4vk_cs_shader_ops, MESA_SHADER_COMPUTE,
                       pAllocator, sizeof(*shader));
   if (shader == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   shader->binding_count = blob_read_uint32(blob);
   shader->slot_count = blob_read_uint32(blob);
   shader->tex_count = blob_read_uint32(blob);
   shader->samp_count = blob_read_uint32(blob);
   shader->img_count = blob_read_uint32(blob);
   shader->img_written = blob_read_uint64(blob);
   if (blob->overrun || shader->binding_count > G4VK_CS_MAX_BINDINGS ||
       shader->slot_count > G4VK_CS_MAX_SLOTS ||
       shader->tex_count > G4VK_CS_MAX_TEXTURES ||
       shader->samp_count > G4VK_CS_MAX_SAMPLERS ||
       shader->img_count > G4VK_CS_MAX_IMAGES) {
      vk_shader_free(&device->vk, pAllocator, &shader->vk);
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }
   blob_copy_bytes(blob, shader->bindings,
                   shader->binding_count * sizeof(shader->bindings[0]));
   shader->nir = nir_deserialize(NULL, options, blob);
   if (shader->nir == NULL || blob->overrun) {
      ralloc_free(shader->nir);
      vk_shader_free(&device->vk, pAllocator, &shader->vk);
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }

   VkResult result = cs_create_cso(device, shader);
   if (result != VK_SUCCESS) {
      vk_shader_destroy(&device->vk, &shader->vk, pAllocator);
      return result;
   }
   *out = &shader->vk;
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Dispatch: a CPU job
 * ------------------------------------------------------------------------ */

/* What a texture or image slot of a job reads: an image view (shadowed) or
 * a buffer view (wrapped in place).  Both NULL: nothing bound.
 */
struct cs_view {
   struct g4vk_image_view *iview;
   struct g4vk_buffer_view *bview;
   uint32_t shadow;     /* iview: index in cs_job::shadows */
};

/* ------------------------------------------------------------------------
 * Image shadows.  The CPU cannot detile: GM45 here has "L-shaped" dual
 * channel memory (i915_swizzle_info), where bit-6 swizzling of tiled
 * surfaces depends on the physical page (docs/research/07 E10; measured:
 * the second row of an X tile read back permuted).  So each (image,
 * aspect) a dispatch uses is copied by the GPU, with the vkCmdCopyImage-
 * ToBuffer path, into a linear staging BO before the job; the job fills an
 * llvmpipe texture from it.  Storage views the shader may write are copied
 * from the texture to the staging BO after the grid, and from there to the
 * image by the GPU (vkCmdCopyBufferToImage path) in the next segment.
 * Every dispatch copies again: correct whatever wrote the image since.
 * ------------------------------------------------------------------------ */

#define CS_MAX_LEVELS 15

struct cs_shadow {
   struct g4vk_image *image;
   VkImageAspectFlags aspect;
   enum pipe_format format;   /* of the llvmpipe resource */
   uint32_t cpp, bw, bh;      /* blocks of the image's format */
   /* An uncompressed view of a block-compressed image
    * (VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT, one level by valid
    * usage): the resource is that level only, one texel per block, in the
    * view's format.  The staging layout is the same either way.
    */
   bool block;
   uint32_t block_level;
   struct g4vk_bo *bo;        /* staging: the command buffer's temp BO */
   /* Level l: layers (3D: slices) tightly packed from level_offset[l]. */
   uint64_t level_offset[CS_MAX_LEVELS];
};

struct cs_job {
   struct g4vk_cs_shader *shader;
   uint32_t grid[3];
   uint32_t base[3];
   /* vkCmdDispatchIndirect: the VkDispatchIndirectCommand, read at execute
    * time; NULL otherwise.
    */
   struct g4vk_bo *indirect_bo;
   uint64_t indirect_offset;
   /* shader->tex_count, samp_count, img_count entries. */
   struct cs_view *texs;
   struct g4vk_sampler **samps;
   struct cs_view *imgs;
   /* At most tex_count + img_count. */
   struct cs_shadow *shadows;
   uint32_t shadow_count;
   uint32_t cbuf_size;
   uint8_t cbuf[];
};

static uint32_t
cs_level_layers(const struct g4vk_image *image, uint32_t level)
{
   return image->vk.image_type == VK_IMAGE_TYPE_3D ?
          u_minify(image->vk.extent.depth, level) : image->vk.array_layers;
}

/* Width and height of the surface of @vk: a 4-sample image's shadow is
 * its 2W x 2H surface (g4vk_image.c).
 */
static uint32_t
cs_width(const struct vk_image *vk, uint32_t level)
{
   return u_minify(vk->extent.width * g4vk_image_ms_scale(vk), level);
}

static uint32_t
cs_height(const struct vk_image *vk, uint32_t level)
{
   return u_minify(vk->extent.height * g4vk_image_ms_scale(vk), level);
}

/* The llvmpipe resource level and its size for image level @level. */
static uint32_t
cs_res_level(const struct cs_shadow *sh, uint32_t level)
{
   return sh->block ? 0 : level;
}

static uint32_t
cs_res_width(const struct cs_shadow *sh, uint32_t level)
{
   const uint32_t w = cs_width(&sh->image->vk, level);
   return sh->block ? DIV_ROUND_UP(w, sh->bw) : w;
}

static uint32_t
cs_res_height(const struct cs_shadow *sh, uint32_t level)
{
   const uint32_t h = cs_height(&sh->image->vk, level);
   return sh->block ? DIV_ROUND_UP(h, sh->bh) : h;
}

static uint64_t
cs_shadow_slice_size(const struct cs_shadow *sh, uint32_t level)
{
   const struct vk_image *vk = &sh->image->vk;
   return (uint64_t)DIV_ROUND_UP(cs_width(vk, level), sh->bw) *
          DIV_ROUND_UP(cs_height(vk, level), sh->bh) * sh->cpp;
}

/* Rows of @level, layers [@layer, @layer + @count), between the staging
 * BO and a texture_map of the shadow.
 */
static void
cs_shadow_copy(const struct cs_shadow *sh, uint32_t level, uint32_t layer,
               uint32_t count, uint8_t *map, const struct pipe_transfer *xfer,
               bool to_texture)
{
   const struct vk_image *vk = &sh->image->vk;
   const uint32_t row = DIV_ROUND_UP(cs_width(vk, level),
                                     sh->bw) * sh->cpp;
   const uint32_t rows = DIV_ROUND_UP(cs_height(vk, level),
                                      sh->bh);
   uint8_t *staging = (uint8_t *)sh->bo->map + sh->level_offset[level] +
                      layer * cs_shadow_slice_size(sh, level);
   for (uint32_t s = 0; s < count; s++) {
      for (uint32_t r = 0; r < rows; r++) {
         uint8_t *t = map + s * xfer->layer_stride + r * xfer->stride;
         uint8_t *b = staging + ((uint64_t)s * rows + r) * row;
         if (to_texture)
            util_streaming_load_memcpy(t, b, row);
         else
            memcpy(b, t, row);
      }
   }
}

static struct pipe_resource *
cs_shadow_create(struct pipe_context *ctx, const struct cs_shadow *sh)
{
   const struct vk_image *vk = &sh->image->vk;
   const uint32_t first = sh->block ? sh->block_level : 0;
   const uint32_t last = sh->block ? sh->block_level : vk->mip_levels - 1;
   struct pipe_resource templ = {
      .format = sh->format,
      .width0 = cs_res_width(sh, first),
      .height0 = cs_res_height(sh, first),
      .depth0 = 1,
      .array_size = 1,
      .last_level = last - first,
      .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHADER_IMAGE,
   };
   switch (vk->image_type) {
   case VK_IMAGE_TYPE_1D:
      templ.target = PIPE_TEXTURE_1D_ARRAY;
      templ.array_size = vk->array_layers;
      break;
   case VK_IMAGE_TYPE_2D:
      templ.target = PIPE_TEXTURE_2D_ARRAY;
      templ.array_size = vk->array_layers;
      break;
   default:
      templ.target = PIPE_TEXTURE_3D;
      templ.depth0 = u_minify(vk->extent.depth, first);
      break;
   }
   struct pipe_resource *res =
      ctx->screen->resource_create(ctx->screen, &templ);
   if (res == NULL)
      return NULL;

   for (uint32_t level = first; level <= last; level++) {
      const uint32_t layers = cs_level_layers(sh->image, level);
      const struct pipe_box box = {
         .width = cs_res_width(sh, level),
         .height = cs_res_height(sh, level),
         .depth = layers,
      };
      struct pipe_transfer *xfer;
      uint8_t *map = ctx->texture_map(ctx, res, cs_res_level(sh, level),
                                      PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE,
                                      &box, &xfer);
      if (map == NULL) {
         pipe_resource_reference(&res, NULL);
         return NULL;
      }
      cs_shadow_copy(sh, level, 0, layers, map, xfer, true);
      ctx->texture_unmap(ctx, xfer);
   }
   return res;
}

/* The level and layers (3D: every slice of the level) of a storage view. */
static void
cs_storage_range(const struct g4vk_image_view *iview, uint32_t *level,
                 uint32_t *layer, uint32_t *count)
{
   const struct g4vk_image *image =
      container_of(iview->vk.image, struct g4vk_image, vk);
   *level = iview->vk.base_mip_level;
   *layer = iview->vk.base_array_layer;
   *count = iview->vk.layer_count;
   if (image->vk.image_type == VK_IMAGE_TYPE_3D)
      *layer = 0, *count = cs_level_layers(image, *level);
}

/* Copies a storage view's level and layers to the staging BO. */
static bool
cs_shadow_write_back(struct pipe_context *ctx, struct pipe_resource *res,
                     const struct cs_shadow *sh,
                     const struct g4vk_image_view *iview)
{
   uint32_t level, layer, count;
   cs_storage_range(iview, &level, &layer, &count);
   const struct pipe_box box = {
      .z = layer,
      .width = cs_res_width(sh, level),
      .height = cs_res_height(sh, level),
      .depth = count,
   };
   struct pipe_transfer *xfer;
   uint8_t *map = ctx->texture_map(ctx, res, cs_res_level(sh, level),
                                   PIPE_MAP_READ, &box, &xfer);
   if (map == NULL)
      return false;
   cs_shadow_copy(sh, level, layer, count, map, xfer, false);
   ctx->texture_unmap(ctx, xfer);
   return true;
}

/* GPU copies between @sh's image and its staging BO: every level and
 * layer (to_image false), or one storage view's (to_image true).
 */
static void
cs_record_shadow_copy(struct g4vk_cmd_buffer *cmd, const struct cs_shadow *sh,
                      const struct g4vk_image_view *iview, bool to_image)
{
   /* A 4-sample image: its 2W x 2H surface, as a single-sample one. */
   struct g4vk_image phys;
   g4vk_image_physical_alias(sh->image, &phys);
   struct g4vk_image *image = &phys;
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   uint32_t first_level = 0, level_count = image->vk.mip_levels;
   uint32_t layer = 0, count = 0;
   if (iview != NULL) {
      cs_storage_range(iview, &first_level, &layer, &count);
      level_count = 1;
   }
   for (uint32_t level = first_level; level < first_level + level_count;
        level++) {
      if (iview == NULL)
         count = cs_level_layers(image, level);
      const VkBufferImageCopy2 region = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
         .imageSubresource = {
            .aspectMask = sh->aspect,
            .mipLevel = level,
            .baseArrayLayer = is_3d ? 0 : layer,
            .layerCount = is_3d ? 1 : count,
         },
         .imageOffset = { 0, 0, is_3d ? (int32_t)layer : 0 },
         .imageExtent = {
            u_minify(image->vk.extent.width, level),
            u_minify(image->vk.extent.height, level),
            is_3d ? count : 1,
         },
      };
      gfx45_cmd_buffer_copy_buffer_image(
         cmd, sh->bo,
         sh->level_offset[level] + layer * cs_shadow_slice_size(sh, level),
         image, &region, to_image);
   }
}

static enum pipe_swizzle
cs_swizzle(VkComponentSwizzle swiz, enum pipe_swizzle identity)
{
   switch (swiz) {
   case VK_COMPONENT_SWIZZLE_ZERO: return PIPE_SWIZZLE_0;
   case VK_COMPONENT_SWIZZLE_ONE:  return PIPE_SWIZZLE_1;
   case VK_COMPONENT_SWIZZLE_R:    return PIPE_SWIZZLE_X;
   case VK_COMPONENT_SWIZZLE_G:    return PIPE_SWIZZLE_Y;
   case VK_COMPONENT_SWIZZLE_B:    return PIPE_SWIZZLE_Z;
   case VK_COMPONENT_SWIZZLE_A:    return PIPE_SWIZZLE_W;
   default:                        return identity;
   }
}

/* Depth and stencil read as (d, 0, 0, 1) (lavapipe's conv_depth_swiz). */
static enum pipe_swizzle
cs_depth_swizzle(enum pipe_swizzle swiz)
{
   switch (swiz) {
   case PIPE_SWIZZLE_Y:
   case PIPE_SWIZZLE_Z: return PIPE_SWIZZLE_0;
   case PIPE_SWIZZLE_W: return PIPE_SWIZZLE_1;
   default:             return swiz;
   }
}

/* The aspect of an image a view reads, and the pipe format of its bits as
 * vkCmdCopyImageToBuffer writes them (depth: D16, X8_D24, D32; stencil:
 * S8).
 */
static VkImageAspectFlags
cs_view_aspect(const struct g4vk_image_view *iview)
{
   if (iview->vk.aspects & VK_IMAGE_ASPECT_COLOR_BIT)
      return VK_IMAGE_ASPECT_COLOR_BIT;
   return (iview->vk.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) ?
          VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
}

static enum pipe_format
cs_aspect_pipe_format(const struct vk_image *image, VkImageAspectFlags aspect)
{
   if (aspect == VK_IMAGE_ASPECT_COLOR_BIT)
      return vk_format_to_pipe_format(image->format);
   return vk_format_to_pipe_format(
      vk_format_get_aspect_format(image->format, aspect));
}

/* The pipe format a view reads its shadow as. */
static enum pipe_format
cs_view_pipe_format(const struct g4vk_image_view *iview)
{
   const VkImageAspectFlags aspect = cs_view_aspect(iview);
   if (aspect != VK_IMAGE_ASPECT_COLOR_BIT)
      return cs_aspect_pipe_format(iview->vk.image, aspect);
   return vk_format_to_pipe_format(iview->vk.format);
}

static enum pipe_texture_target
cs_view_target(VkImageViewType type)
{
   switch (type) {
   case VK_IMAGE_VIEW_TYPE_1D:         return PIPE_TEXTURE_1D;
   case VK_IMAGE_VIEW_TYPE_1D_ARRAY:   return PIPE_TEXTURE_1D_ARRAY;
   case VK_IMAGE_VIEW_TYPE_2D:         return PIPE_TEXTURE_2D;
   case VK_IMAGE_VIEW_TYPE_2D_ARRAY:   return PIPE_TEXTURE_2D_ARRAY;
   case VK_IMAGE_VIEW_TYPE_CUBE:       return PIPE_TEXTURE_CUBE;
   case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return PIPE_TEXTURE_CUBE_ARRAY;
   default:                            return PIPE_TEXTURE_3D;
   }
}

/* A PIPE_BUFFER over a buffer view's range of the BO map (no copy). */
static struct pipe_resource *
cs_buffer_view_resource(struct pipe_context *ctx,
                        const struct g4vk_buffer_view *bview)
{
   const struct g4vk_buffer *buf =
      container_of(bview->vk.buffer, struct g4vk_buffer, vk);
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER,
      .format = PIPE_FORMAT_R8_UNORM,
      .width0 = bview->vk.range,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHADER_IMAGE,
   };
   return ctx->screen->resource_from_user_memory(
      ctx->screen, &templ,
      (uint8_t *)buf->bo->map + buf->offset + bview->vk.offset);
}

static void *
cs_sampler_state(struct pipe_context *ctx, const struct g4vk_sampler *s)
{
   static const unsigned wrap[] = {
      [VK_SAMPLER_ADDRESS_MODE_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE] =
         PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
   };
   struct pipe_sampler_state state = {
      .wrap_s = wrap[s->vk.address_mode_u],
      .wrap_t = wrap[s->vk.address_mode_v],
      .wrap_r = wrap[s->vk.address_mode_w],
      .min_img_filter = s->min_filter == VK_FILTER_LINEAR ?
                        PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = s->mag_filter == VK_FILTER_LINEAR ?
                        PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ?
                        PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
      .min_lod = s->min_lod,
      .max_lod = s->max_lod,
      .lod_bias = s->mip_lod_bias,
      .max_anisotropy = s->anisotropy_enable ? s->max_anisotropy : 1,
      .unnormalized_coords = s->unnormalized_coordinates,
      .compare_mode = s->compare_enable ? PIPE_TEX_COMPARE_R_TO_TEXTURE :
                                          PIPE_TEX_COMPARE_NONE,
      /* VkCompareOp and pipe_compare_func have the same values. */
      .compare_func = (enum pipe_compare_func)s->compare_op,
      .seamless_cube_map = true,
      .reduction_mode = (enum pipe_tex_reduction_mode)s->vk.reduction_mode,
   };
   memcpy(&state.border_color, &s->vk.border_color_value,
          sizeof(state.border_color));
   return ctx->create_sampler_state(ctx, &state);
}

/* Binds the job's textures, samplers and images (creating the shadows),
 * runs the grid and copies written images back.  Called with cpu_mtx held.
 */
static VkResult
cs_job_run(struct pipe_context *ctx, struct cs_job *job,
           const struct pipe_grid_info *info)
{
   const struct g4vk_cs_shader *shader = job->shader;
   struct pipe_sampler_view *views[G4VK_CS_MAX_TEXTURES] = { NULL };
   void *samplers[G4VK_CS_MAX_SAMPLERS] = { NULL };
   struct pipe_image_view images[G4VK_CS_MAX_IMAGES];
   struct pipe_resource *buffers[G4VK_CS_MAX_TEXTURES + G4VK_CS_MAX_IMAGES];
   struct pipe_resource *shadows[G4VK_CS_MAX_TEXTURES + G4VK_CS_MAX_IMAGES];
   uint32_t buffer_count = 0, shadow_count = 0;
   VkResult result = VK_SUCCESS;

   memset(images, 0, shader->img_count * sizeof(images[0]));
   for (; shadow_count < job->shadow_count; shadow_count++) {
      shadows[shadow_count] =
         cs_shadow_create(ctx, &job->shadows[shadow_count]);
      if (shadows[shadow_count] == NULL)
         goto oom;
   }

   for (uint32_t i = 0; i < shader->tex_count; i++) {
      const struct cs_view *v = &job->texs[i];
      struct pipe_sampler_view templ = { 0 };
      struct pipe_resource *res;
      if (v->bview != NULL) {
         res = buffers[buffer_count] = cs_buffer_view_resource(ctx, v->bview);
         if (res == NULL)
            goto oom;
         buffer_count++;
         templ.target = PIPE_BUFFER;
         templ.format = vk_format_to_pipe_format(v->bview->vk.format);
         templ.u.buf.offset = 0;
         templ.u.buf.size = v->bview->vk.range;
         templ.swizzle_r = PIPE_SWIZZLE_X;
         templ.swizzle_g = PIPE_SWIZZLE_Y;
         templ.swizzle_b = PIPE_SWIZZLE_Z;
         templ.swizzle_a = PIPE_SWIZZLE_W;
      } else if (v->iview != NULL) {
         const struct g4vk_image_view *iv = v->iview;
         res = shadows[v->shadow];
         templ.target = cs_view_target(iv->vk.view_type);
         templ.format = cs_view_pipe_format(iv);
         templ.u.tex.first_layer = iv->vk.base_array_layer;
         templ.u.tex.last_layer =
            iv->vk.base_array_layer + iv->vk.layer_count - 1;
         if (job->shadows[v->shadow].block) {
            templ.u.tex.first_level = templ.u.tex.last_level = 0;
         } else {
            templ.u.tex.first_level = iv->vk.base_mip_level;
            templ.u.tex.last_level =
               iv->vk.base_mip_level + iv->vk.level_count - 1;
         }
         templ.swizzle_r = cs_swizzle(iv->vk.swizzle.r, PIPE_SWIZZLE_X);
         templ.swizzle_g = cs_swizzle(iv->vk.swizzle.g, PIPE_SWIZZLE_Y);
         templ.swizzle_b = cs_swizzle(iv->vk.swizzle.b, PIPE_SWIZZLE_Z);
         templ.swizzle_a = cs_swizzle(iv->vk.swizzle.a, PIPE_SWIZZLE_W);
         if (iv->vk.aspects == VK_IMAGE_ASPECT_DEPTH_BIT ||
             iv->vk.aspects == VK_IMAGE_ASPECT_STENCIL_BIT) {
            templ.swizzle_r = cs_depth_swizzle(templ.swizzle_r);
            templ.swizzle_g = cs_depth_swizzle(templ.swizzle_g);
            templ.swizzle_b = cs_depth_swizzle(templ.swizzle_b);
            templ.swizzle_a = cs_depth_swizzle(templ.swizzle_a);
         }
      } else {
         continue;
      }
      views[i] = ctx->create_sampler_view(ctx, res, &templ);
      if (views[i] == NULL)
         goto oom;
   }

   for (uint32_t i = 0; i < shader->samp_count; i++) {
      if (job->samps[i] == NULL)
         continue;
      samplers[i] = cs_sampler_state(ctx, job->samps[i]);
      if (samplers[i] == NULL)
         goto oom;
   }

   for (uint32_t i = 0; i < shader->img_count; i++) {
      const struct cs_view *v = &job->imgs[i];
      struct pipe_image_view *img = &images[i];
      const bool written = shader->img_written & BITFIELD64_BIT(i);
      img->access = img->shader_access =
         PIPE_IMAGE_ACCESS_READ | (written ? PIPE_IMAGE_ACCESS_WRITE : 0);
      if (v->bview != NULL) {
         img->resource = buffers[buffer_count] =
            cs_buffer_view_resource(ctx, v->bview);
         if (img->resource == NULL)
            goto oom;
         buffer_count++;
         img->format = vk_format_to_pipe_format(v->bview->vk.format);
         img->u.buf.offset = 0;
         img->u.buf.size = v->bview->vk.range;
      } else if (v->iview != NULL) {
         const struct g4vk_image_view *iv = v->iview;
         img->resource = shadows[v->shadow];
         img->format = cs_view_pipe_format(iv);
         img->u.tex.level = job->shadows[v->shadow].block ?
                            0 : iv->vk.base_mip_level;
         if (iv->vk.view_type == VK_IMAGE_VIEW_TYPE_3D) {
            img->u.tex.first_layer = iv->vk.storage.z_slice_offset;
            img->u.tex.last_layer = iv->vk.storage.z_slice_offset +
                                    iv->vk.storage.z_slice_count - 1;
         } else {
            img->u.tex.first_layer = iv->vk.base_array_layer;
            img->u.tex.last_layer =
               iv->vk.base_array_layer + iv->vk.layer_count - 1;
            if (iv->vk.view_type == VK_IMAGE_VIEW_TYPE_1D ||
                iv->vk.view_type == VK_IMAGE_VIEW_TYPE_2D)
               img->u.tex.single_layer_view = true;
         }
      }
   }

   if (shader->tex_count) {
      ctx->set_sampler_views(ctx, MESA_SHADER_COMPUTE, 0, shader->tex_count,
                             0, views);
   }
   if (shader->samp_count) {
      ctx->bind_sampler_states(ctx, MESA_SHADER_COMPUTE, 0,
                               shader->samp_count, samplers);
   }
   if (shader->img_count) {
      ctx->set_shader_images(ctx, MESA_SHADER_COMPUTE, 0, shader->img_count,
                             0, images);
   }

   ctx->launch_grid(ctx, info);
   ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);

   for (uint32_t i = 0; i < shader->img_count; i++) {
      if (!(shader->img_written & BITFIELD64_BIT(i)) ||
          job->imgs[i].iview == NULL)
         continue;
      if (!cs_shadow_write_back(ctx, images[i].resource,
                                &job->shadows[job->imgs[i].shadow],
                                job->imgs[i].iview))
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
   }
#if defined(__i386__) || defined(__x86_64__)
   /* The BO maps are write-combined, and write-combining buffers are per
    * core.  This sfence covers the stores made on this thread: the
    * write-back memcpy into the staging BOs above, and the shader's own
    * stores when llvmpipe runs the grid on the calling thread
    * (LP_NUM_THREADS=0).  The shader's stores to SSBOs and storage texel
    * buffers made on llvmpipe's compute pool threads are not fenced here:
    * each worker takes the pool mutex (a LOCK-prefixed instruction, which
    * evicts that core's WC buffers) after its last iteration and before
    * lp_cs_tpool_wait_for_task can return, which orders them before the
    * next execbuf.
    */
   __builtin_ia32_sfence();
#endif

   if (shader->tex_count) {
      ctx->set_sampler_views(ctx, MESA_SHADER_COMPUTE, 0, 0,
                             shader->tex_count, NULL);
   }
   if (shader->img_count) {
      ctx->set_shader_images(ctx, MESA_SHADER_COMPUTE, 0, 0,
                             shader->img_count, NULL);
   }
   goto out;

oom:
   result = VK_ERROR_OUT_OF_HOST_MEMORY;
out:
   for (uint32_t i = 0; i < shader->tex_count; i++)
      pipe_sampler_view_reference(&views[i], NULL);
   /* Unbind before deleting: llvmpipe keeps the bound pointers and reads
    * every slot below its sampler count at the next launch, so a later job
    * with fewer samplers read freed sampler states (a segfault in
    * lp_csctx_set_sampler_state when the memory had been unmapped).
    */
   if (shader->samp_count) {
      ctx->bind_sampler_states(ctx, MESA_SHADER_COMPUTE, 0,
                               shader->samp_count, NULL);
   }
   for (uint32_t i = 0; i < shader->samp_count; i++) {
      if (samplers[i] != NULL)
         ctx->delete_sampler_state(ctx, samplers[i]);
   }
   for (uint32_t i = 0; i < buffer_count; i++)
      pipe_resource_reference(&buffers[i], NULL);
   for (uint32_t i = 0; i < shadow_count; i++)
      pipe_resource_reference(&shadows[i], NULL);
   return result;
}

/* llvmpipe copies the bound views, images and constant buffers into its
 * compute context (with references: csctx current_tex[], images[].current,
 * constants[]) only in launch_grid, so unbinding them after a job does not
 * release them: the job's shadow textures stayed allocated until the next
 * dispatch on the device.  A launch of an empty grid with an empty shader
 * (which binds nothing, so its one llvmpipe variant is compiled once)
 * makes llvmpipe re-derive the bindings and drop the references; nothing
 * runs, llvmpipe_launch_grid skips the thread pool for zero tasks.  Called
 * with cpu_mtx held, after everything is unbound.
 */
static void
cs_release_bindings(struct g4vk_device *device, struct pipe_context *ctx)
{
   if (device->cpu_release_cs == NULL) {
      struct pipe_screen *screen = ctx->screen;
      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_COMPUTE, screen->nir_options[MESA_SHADER_COMPUTE],
         "g4vk release bindings");
      b.shader->info.workgroup_size[0] = 1;
      b.shader->info.workgroup_size[1] = 1;
      b.shader->info.workgroup_size[2] = 1;
      screen->finalize_nir(screen, b.shader, true);
      const struct pipe_compute_state state = {
         .ir_type = PIPE_SHADER_IR_NIR,
         .prog = b.shader,
      };
      device->cpu_release_cs = ctx->create_compute_state(ctx, &state);
      if (device->cpu_release_cs == NULL) {
         ralloc_free(b.shader);
         return;
      }
   }
   ctx->bind_compute_state(ctx, device->cpu_release_cs);
   const struct pipe_grid_info info = {
      .work_dim = 3,
      .block = { 1, 1, 1 },
   };
   ctx->launch_grid(ctx, &info);
}

static VkResult
cs_job_execute(struct g4vk_device *device, void *data)
{
   struct cs_job *job = data;

   uint32_t grid[3] = { job->grid[0], job->grid[1], job->grid[2] };
   if (job->indirect_bo != NULL) {
      /* The GPU is idle and its caches flushed (the segment before ended
       * with MI_FLUSH); the BO is read through its WC map.
       */
      memcpy(grid, (const uint8_t *)job->indirect_bo->map +
                   job->indirect_offset, sizeof(grid));
   }
   if (grid[0] == 0 || grid[1] == 0 || grid[2] == 0)
      return VK_SUCCESS;

   simple_mtx_lock(&device->cpu_mtx);
   struct pipe_context *ctx = device->cpu_ctx;
   /* llvmpipe takes no user constant buffers: wrap the job's copy. */
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER,
      .format = PIPE_FORMAT_R8_UNORM,
      .width0 = job->cbuf_size,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_CONSTANT_BUFFER,
   };
   struct pipe_resource *cbuf =
      ctx->screen->resource_from_user_memory(ctx->screen, &templ, job->cbuf);
   if (cbuf == NULL) {
      simple_mtx_unlock(&device->cpu_mtx);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   const struct pipe_constant_buffer cb = {
      .buffer = cbuf,
      .buffer_size = job->cbuf_size,
   };
   ctx->set_constant_buffer(ctx, MESA_SHADER_COMPUTE, 0, &cb);
   ctx->bind_compute_state(ctx, job->shader->cso);
   struct pipe_grid_info info = {
      .work_dim = 3,
   };
   for (uint32_t i = 0; i < 3; i++) {
      info.block[i] = job->shader->block[i];
      info.last_block[i] = 0;
      info.grid[i] = grid[i];
      info.grid_base[i] = job->base[i];
   }
   const VkResult result = cs_job_run(ctx, job, &info);
   ctx->set_constant_buffer(ctx, MESA_SHADER_COMPUTE, 0, NULL);
   cs_release_bindings(device, ctx);
   pipe_resource_reference(&cbuf, NULL);
   simple_mtx_unlock(&device->cpu_mtx);
   return result;
}

static void
cs_job_destroy(struct g4vk_device *device, void *data)
{
   struct cs_job *job = data;
   if (job->indirect_bo != NULL)
      g4vk_bo_unref(device, job->indirect_bo);
   free(job);
}

/* The staging BO an earlier dispatch of @cmd used for (@image, @aspect), or
 * NULL.  Reusing it is safe because its content is dead once that
 * dispatch's job and copy-back have run, and they run before this
 * dispatch's copy-in: every dispatch records its copy-in before its job and
 * its copy-back right after it, jobs and segments execute strictly in
 * recording order, and in genX(cmd_buffer_copy_buffer_image) every BLT
 * that writes the BO follows an MI_FLUSH, so the copy-in's writes to it
 * cannot overtake the BLT reads of an earlier copy-back in the same
 * segment.  The BO is only accessed by the BLT and the CPU.  Without this every dispatch held a new
 * full-image BO until the command buffer was reset.  The size check only
 * guards against an image destroyed during recording and another one
 * created at the same address (such a command buffer is invalid anyway).
 */
static struct g4vk_bo *
cs_find_staging(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                VkImageAspectFlags aspect, uint64_t size)
{
   util_dynarray_foreach_reverse(&cmd->host_ops, struct g4vk_host_op, op) {
      if (op->kind != G4VK_HOST_OP_CPU_JOB ||
          op->job.execute != cs_job_execute)
         continue;
      const struct cs_job *job = op->job.data;
      for (uint32_t i = 0; i < job->shadow_count; i++) {
         const struct cs_shadow *o = &job->shadows[i];
         if (o->image == image && o->aspect == aspect && o->bo->size >= size)
            return o->bo;
      }
   }
   return NULL;
}

/* Checks that @v's image view can be shadowed (its aspect's bits are a
 * pipe format llvmpipe reads; the view's format has the same blocks) and
 * gives it a shadow, recording the copy into the staging BO the first time
 * the job meets the (image, aspect).
 */
static bool
cs_add_image_view(struct g4vk_cmd_buffer *cmd, struct cs_job *job,
                  struct cs_view *v, bool storage)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_image_view *iview = v->iview;
   struct g4vk_image *image =
      container_of(iview->vk.image, struct g4vk_image, vk);
   if (image->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return false;
   }
   const VkImageAspectFlags aspect = cs_view_aspect(iview);
   const enum pipe_format pf = cs_aspect_pipe_format(&image->vk, aspect);
   const enum pipe_format vf = cs_view_pipe_format(iview);
   /* An uncompressed view of a compressed image: texels are blocks. */
   const bool block = pf != PIPE_FORMAT_NONE && vf != PIPE_FORMAT_NONE &&
                      util_format_is_compressed(pf) &&
                      !util_format_is_compressed(vf) &&
                      util_format_get_blocksize(vf) ==
                         util_format_get_blocksize(pf);

   /* Per view: also for the second and later views of a shadowed (image,
    * aspect).
    */
   struct pipe_screen *screen = device->physical->cpu_screen;
   const unsigned bind = storage ? PIPE_BIND_SHADER_IMAGE
                                 : PIPE_BIND_SAMPLER_VIEW;
   if (pf == PIPE_FORMAT_NONE || vf == PIPE_FORMAT_NONE ||
       image->vk.mip_levels > CS_MAX_LEVELS ||
       util_format_get_blocksize(vf) != util_format_get_blocksize(pf) ||
       (!block &&
        (util_format_get_blockwidth(vf) != util_format_get_blockwidth(pf) ||
         util_format_get_blockheight(vf) != util_format_get_blockheight(pf))) ||
       (block && iview->vk.level_count != 1) ||
       (image->vk.image_type == VK_IMAGE_TYPE_3D &&
        iview->vk.view_type != VK_IMAGE_VIEW_TYPE_3D) ||
       !screen->is_format_supported(screen, vf,
                                    cs_view_target(iview->vk.view_type),
                                    0, 0, bind)) {
      cmd_refuse_cs(cmd, "this image view format in a compute shader");
      return false;
   }

   for (uint32_t i = 0; i < job->shadow_count; i++) {
      const struct cs_shadow *o = &job->shadows[i];
      if (o->image != image || o->aspect != aspect)
         continue;
      if (o->block != block ||
          (block && (o->block_level != iview->vk.base_mip_level ||
                     o->format != vf))) {
         /* One shadow per image: block-texel views of several levels, or
          * mixed with compressed views, in one dispatch.
          */
         cmd_refuse_cs(cmd, "views of several levels or formats of a "
                            "compressed image in one dispatch");
         return false;
      }
      v->shadow = i;
      return true;
   }

   /* The shadow resource itself (cs_shadow_create) is in @bf, which is not
    * the view format for a mutable-format image: refuse it at record time
    * instead of reaching llvmpipe with a format it does not handle at
    * submit time.  llvmpipe's resource_create checks neither the format
    * nor the bind flags; sampler-view support is what it needs to store
    * and fetch texels of the resource format.
    */
   const enum pipe_format bf = block ? vf : pf;
   const enum pipe_texture_target res_target =
      image->vk.image_type == VK_IMAGE_TYPE_1D ? PIPE_TEXTURE_1D_ARRAY :
      image->vk.image_type == VK_IMAGE_TYPE_2D ? PIPE_TEXTURE_2D_ARRAY :
                                                 PIPE_TEXTURE_3D;
   if (!screen->is_format_supported(screen, bf, res_target, 0, 0,
                                    PIPE_BIND_SAMPLER_VIEW)) {
      cmd_refuse_cs(cmd, "this image format in a compute shader");
      return false;
   }

   struct cs_shadow *sh = &job->shadows[job->shadow_count];
   *sh = (struct cs_shadow) {
      .image = image,
      .aspect = aspect,
      .format = bf,
      .cpp = util_format_get_blocksize(pf),
      .bw = util_format_get_blockwidth(pf),
      .bh = util_format_get_blockheight(pf),
      .block = block,
      .block_level = block ? iview->vk.base_mip_level : 0,
   };
   uint64_t size = 0;
   for (uint32_t l = 0; l < image->vk.mip_levels; l++) {
      sh->level_offset[l] = size;
      size = align64(size + cs_shadow_slice_size(sh, l) *
                            cs_level_layers(image, l), 64);
   }
   sh->bo = cs_find_staging(cmd, image, aspect, size);
   if (sh->bo == NULL)
      sh->bo = g4vk_cmd_buffer_temp_bo(cmd, size);
   if (sh->bo == NULL)
      return false;
   VkResult result = g4vk_bo_map(device, sh->bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }
   cs_record_shadow_copy(cmd, sh, NULL, false);
   v->shadow = job->shadow_count++;
   return !vk_command_buffer_has_error(&cmd->vk);
}

static bool
cs_check_buffer_view(struct g4vk_cmd_buffer *cmd,
                     const struct g4vk_buffer_view *bview)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_buffer *buf =
      container_of(bview->vk.buffer, struct g4vk_buffer, vk);
   if (buf->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return false;
   }
   if (vk_format_to_pipe_format(bview->vk.format) == PIPE_FORMAT_NONE) {
      cmd_refuse_cs(cmd, "this texel buffer format in a compute shader");
      return false;
   }
   VkResult result = g4vk_bo_map(device, buf->bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }
   return true;
}

/* Resolves @shader's descriptors from the compute bind point: the buffer
 * table into @table, views and samplers into the job.
 */
static bool
cs_fill_table(struct g4vk_cmd_buffer *cmd, const struct g4vk_cs_shader *shader,
              uint8_t *table, struct cs_job *job)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_descriptor_state *desc = &cmd->state.cs_desc;

   for (uint32_t i = 0; i < shader->binding_count; i++) {
      const struct g4vk_cs_binding *bnd = &shader->bindings[i];
      const struct g4vk_descriptor_set *set = desc->sets[bnd->set];
      if (set == NULL) {
         g4vk_cmd_invalid(cmd);
         return false;
      }
      const struct g4vk_descriptor_set_binding_layout *bl =
         &set->layout->bindings[bnd->binding];
      for (uint32_t e = 0; e < bnd->count; e++) {
         const struct g4vk_descriptor *d = e < bl->descriptor_count ?
            &set->descriptors[bl->descriptor_index + e] : NULL;

         if (bnd->tex != G4VK_CS_NO_SLOT && d != NULL) {
            struct cs_view *v = &job->texs[bnd->tex + e];
            switch (d->type) {
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
               v->iview = d->image.image_view;
               if (v->iview != NULL && !cs_add_image_view(cmd, job, v, false))
                  return false;
               break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
               v->bview = d->buffer_view;
               if (v->bview != NULL && !cs_check_buffer_view(cmd, v->bview))
                  return false;
               break;
            default:
               cmd_refuse_cs(cmd, "this descriptor type as a texture");
               return false;
            }
         }
         if (bnd->samp != G4VK_CS_NO_SLOT && d != NULL)
            job->samps[bnd->samp + e] = d->image.sampler;
         if (bnd->img != G4VK_CS_NO_SLOT && d != NULL) {
            struct cs_view *v = &job->imgs[bnd->img + e];
            switch (d->type) {
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
               v->iview = d->image.image_view;
               if (v->iview != NULL && !cs_add_image_view(cmd, job, v, true))
                  return false;
               break;
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
               v->bview = d->buffer_view;
               if (v->bview != NULL && !cs_check_buffer_view(cmd, v->bview))
                  return false;
               break;
            default:
               cmd_refuse_cs(cmd, "this descriptor type as an image");
               return false;
            }
         }
         if (bnd->slot == G4VK_CS_NO_SLOT)
            continue;

         uint8_t *entry = table + (bnd->slot + e) * G4VK_CS_ENTRY_SIZE;
         memset(entry, 0, G4VK_CS_ENTRY_SIZE);
         if (d == NULL)
            continue;
         uint64_t addr = 0;
         uint32_t size = 0;
         switch (d->type) {
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
            struct g4vk_buffer *buf = d->buffer.buffer;
            if (buf == NULL || buf->bo == NULL)
               break;
            uint64_t offset = d->buffer.offset;
            if (d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                d->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
               offset += desc->dynamic_offsets[bnd->set][bl->dynamic_index + e];
            const uint64_t buf_size = buf->vk.size;
            if (offset > buf_size)
               break;
            uint64_t range = d->buffer.range == VK_WHOLE_SIZE ?
                             buf_size - d->buffer.offset : d->buffer.range;
            range = MIN2(range, buf_size - offset);
            VkResult result = g4vk_bo_map(device, buf->bo);
            if (result != VK_SUCCESS) {
               vk_command_buffer_set_error(&cmd->vk, result);
               return false;
            }
            addr = (uintptr_t)buf->bo->map + buf->offset + offset;
            size = (uint32_t)MIN2(range, UINT32_MAX);
            break;
         }
         default:
            cmd_refuse_cs(cmd, "this descriptor type in a compute shader");
            return false;
         }
         memcpy(entry, &addr, sizeof(addr));
         memcpy(entry + 8, &size, sizeof(size));
      }
   }
   return true;
}

static void
cs_dispatch(struct g4vk_cmd_buffer *cmd, const uint32_t base[3],
            const uint32_t grid[3], struct g4vk_bo *indirect_bo,
            uint64_t indirect_offset)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   const struct g4vk_cs_shader *shader = cmd->state.cs;
   if (shader == NULL) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (indirect_bo == NULL && (grid[0] == 0 || grid[1] == 0 || grid[2] == 0))
      return;

   const uint32_t cbuf_size =
      G4VK_CS_TABLE_OFFSET + shader->slot_count * G4VK_CS_ENTRY_SIZE;
   const size_t views_offset =
      align(sizeof(struct cs_job) + cbuf_size, sizeof(void *));
   const uint32_t view_count = shader->tex_count + shader->img_count;
   const size_t size = views_offset +
      view_count * (sizeof(struct cs_view) + sizeof(struct cs_shadow)) +
      shader->samp_count * sizeof(struct g4vk_sampler *);
   struct cs_job *job = calloc(1, size);
   if (job == NULL) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   job->shader = (struct g4vk_cs_shader *)shader;
   job->texs = (struct cs_view *)((uint8_t *)job + views_offset);
   job->imgs = job->texs + shader->tex_count;
   job->shadows = (struct cs_shadow *)(job->imgs + shader->img_count);
   job->samps = (struct g4vk_sampler **)(job->shadows + view_count);
   for (uint32_t i = 0; i < 3; i++) {
      job->base[i] = base[i];
      job->grid[i] = grid[i];
   }
   job->cbuf_size = cbuf_size;
   memcpy(job->cbuf, cmd->state.push, G4VK_MAX_PUSH_SIZE);
   if (!cs_fill_table(cmd, shader, job->cbuf + G4VK_CS_TABLE_OFFSET, job)) {
      free(job);
      return;
   }
   if (indirect_bo != NULL) {
      VkResult result = g4vk_bo_map(g4vk_cmd_buffer_device(cmd), indirect_bo);
      if (result != VK_SUCCESS) {
         free(job);
         vk_command_buffer_set_error(&cmd->vk, result);
         return;
      }
      job->indirect_bo = g4vk_bo_ref(indirect_bo);
      job->indirect_offset = indirect_offset;
   }

   /* What the GPU copies back after the job (the job may be gone). */
   struct {
      struct cs_shadow shadow;
      const struct g4vk_image_view *iview;
   } back[G4VK_CS_MAX_IMAGES];
   uint32_t back_count = 0;
   for (uint32_t i = 0; i < shader->img_count; i++) {
      if ((shader->img_written & BITFIELD64_BIT(i)) &&
          job->imgs[i].iview != NULL) {
         back[back_count].shadow = job->shadows[job->imgs[i].shadow];
         back[back_count++].iview = job->imgs[i].iview;
      }
   }

   const struct g4vk_cpu_job cpu_job = {
      .execute = cs_job_execute,
      .destroy = cs_job_destroy,
      .data = job,
   };
   if (!g4vk_cmd_buffer_add_cpu_job(cmd, &cpu_job))
      return;
   for (uint32_t i = 0; i < back_count; i++) {
      cs_record_shadow_copy(cmd, &back[i].shadow, back[i].iview, true);
      /* Stores through a block-texel view of a BC6H/BC7 image wrote its
       * blocks: decode them.
       */
      struct g4vk_image *image = back[i].shadow.image;
      if (image->bc_emulated) {
         uint32_t level, layer, count;
         cs_storage_range(back[i].iview, &level, &layer, &count);
         g4vk_cmd_buffer_decode_bc(cmd, image, level, layer, count);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDispatchBase(VkCommandBuffer commandBuffer,
                     uint32_t baseGroupX, uint32_t baseGroupY,
                     uint32_t baseGroupZ, uint32_t groupCountX,
                     uint32_t groupCountY, uint32_t groupCountZ)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   const uint32_t base[3] = { baseGroupX, baseGroupY, baseGroupZ };
   const uint32_t grid[3] = { groupCountX, groupCountY, groupCountZ };
   cs_dispatch(cmd, base, grid, NULL, 0);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                         VkDeviceSize offset)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);
   const uint32_t zero[3] = { 0, 0, 0 };
   if (buffer == NULL || buffer->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   cs_dispatch(cmd, zero, zero, buffer->bo, buffer->offset + offset);
}
