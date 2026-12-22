/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * Copyright © 2024 Intel Corporation
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_pipeline.c; anv anv_shader_compile.c; crocus crocus_program.c.
 *
 * Shaders through the common runtime.  vk_device_shader_ops lets
 * src/vulkan/runtime provide vkCreateGraphicsPipelines, the pipeline cache
 * and vk_graphics_state tracking; the driver supplies SPIR-V/NIR options,
 * state-independent NIR lowering and a vk_shader that holds that NIR.
 *
 * Machine code is compiled per variant, crocus-style: at draw time the
 * command buffer derives an elk key from the bound state (genX_draw.c) and
 * asks for the variant; a variant cache per vk_shader (VS, FS) or per
 * device (driver CLIP and SF kernels, keyed on the VUE map and rasteriser
 * state) makes sure an identical key is never compiled twice.  Every kernel
 * lives in its own BO; KSP is a relocated address (docs/research/07 A12).
 *
 * A serialized shader (VkPipelineCache) holds the lowered NIR and the
 * variants compiled so far, and a deserialized one starts with them: see
 * "Serialized shaders" below.
 *
 * vk_shader::compile lowers descriptors and push constants
 * (g4vk_nir_lower.c), validates, and compiles the VS once with the default
 * key so that a shader elk cannot compile fails at pipeline creation.
 * Stages other than VS/FS, storage buffers/images and cull distances are
 * refused with VK_ERROR_FEATURE_NOT_PRESENT, and so are the texture
 * operations listed in g4vk_nir_lower.c (see STATUS.md).
 *
 * Variant keys: elk keys, with elk_sampler_prog_key_data::swizzles (unused
 * by the elk back end, see elk_compiler.h) carrying the image-view swizzle
 * of each texture, applied here with nir_lower_tex because Gen4 surface
 * state has no channel select; and ::gather_channel_quirk_mask (read by elk
 * only for gather4, which is refused) carrying the samplers with
 * unnormalizedCoordinates (by sampler key slot, g4vk_sampler_key_slot),
 * whose coordinates are divided by the texture
 * size here: Gen4 SAMPLER_STATE has no non-normalized mode
 * (docs/research/07 D11). */

#include "g4vk_private.h"
#include "g4vk_prog_key.h"
#include <stdarg.h>
#include "compiler/elk/elk_compiler.h"
#include "compiler/elk/elk_nir.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"
#include "compiler/nir/nir_serialize.h"
#include "util/u_math.h"
#include "dev/intel_debug.h"
#include "util/blob.h"
#include "util/mesa-blake3.h"
#include "util/u_debug.h"
#include "util/hash_table.h"
#include "util/os_time.h"
#include "util/ralloc.h"
#include "util/u_queue.h"
#include "vk_nir.h"
#include "vk_pipeline.h"
#include "vk_util.h"

/* ------------------------------------------------------------------------
 * Compiler
 * ------------------------------------------------------------------------ */

static void
g4vk_compiler_log(void *data, unsigned *id, const char *fmt, ...)
{
   va_list args;
   va_start(args, fmt);
   if (INTEL_DEBUG(DEBUG_PERF))
      mesa_logd_v(fmt, args);
   va_end(args);
}

VkResult
g4vk_physical_device_init_compiler(struct g4vk_physical_device *pdevice)
{
   process_intel_debug_variable();

   pdevice->compiler = elk_compiler_create(NULL, &pdevice->info);
   if (pdevice->compiler == NULL)
      return vk_error(pdevice, VK_ERROR_OUT_OF_HOST_MEMORY);

   pdevice->compiler->shader_debug_log = g4vk_compiler_log;
   pdevice->compiler->shader_perf_log = g4vk_compiler_log;
   /* As crocus: no NIR constant data (there is no buffer to put it in). */
   pdevice->compiler->supports_shader_constants = false;
   /* Batched spilling (anv's default is 11): after n spills the
    * allocator spills n / 8 registers per round instead of one, each round
    * a full graph coloring.  The fully unrolled graphicsfuzz shaders
    * (43000 instructions, 2000 spills) compiled in about 4.5 s per
    * variant on the host with one spill per round and 2.5 s with 8; the
    * cost is a few more spills in shaders that spill thousands of times.
    * Up to 16 spills the allocator still spills one register per round,
    * so shaders that spill little are not affected.
    */
   pdevice->compiler->spilling_rate = 8;
   pdevice->compiler->constant_buffer_0_is_relative = true;
   /* driver/patches/0003: the FS varying pull (sampler ld) addresses the
    * UBO/SSBO surface in 16-byte entries, as the data port does whatever
    * the pitch; the surfaces have a pitch of 16 (emit_ubo_surface) and
    * every such load is 16-byte aligned (align_ubo_load).
    */
   pdevice->compiler->gfx4_pull_offset_in_vec4s = true;
   /* No CBIT on Gen4: bit_count is lowered (g4vk_preprocess_nir).  pow is
    * exp2(log2(a) * b): elk's Gen4 two-operand POW is wrong with a uniform
    * first operand (see the nir_lower_idiv comment in g4vk_preprocess_nir),
    * and lower_fpow also keeps nir_opt_algebraic from forming fpow again.
    * G4VK_DEBUG=nofpowlower (an experiment switch, latched before this
    * runs: g4vk_stats.h) leaves it off.
    */
   const bool lower_fpow = !(g4vk_debug & G4VK_DEBUG_NOFPOWLOWER);
   for (unsigned i = 0; i < MESA_ALL_SHADER_STAGES; i++) {
      if (pdevice->compiler->nir_options[i] != NULL) {
         pdevice->compiler->nir_options[i]->lower_bit_count = true;
         pdevice->compiler->nir_options[i]->lower_fpow = lower_fpow;
      }
   }
   return VK_SUCCESS;
}

void
g4vk_physical_device_finish_compiler(struct g4vk_physical_device *pdevice)
{
   ralloc_free(pdevice->compiler);
   pdevice->compiler = NULL;
}

/* ------------------------------------------------------------------------
 * Variant caches
 * ------------------------------------------------------------------------ */

enum variant_kind {
   VARIANT_VS = 1,
   VARIANT_FS,
   VARIANT_CLIP,
   VARIANT_SF,
};

/* Keys are [uint32_t size][uint32_t kind][size - 4 bytes of elk key]. */
static uint32_t
variant_key_hash(const void *key)
{
   const uint32_t *k = key;
   return _mesa_hash_data(k, sizeof(uint32_t) + k[0]);
}

static bool
variant_key_equal(const void *a, const void *b)
{
   const uint32_t *x = a, *y = b;
   return x[0] == y[0] && memcmp(x + 1, y + 1, x[0]) == 0;
}

static bool
variant_cache_init(struct g4vk_variant_cache *cache)
{
   simple_mtx_init(&cache->lock, mtx_plain);
   list_inithead(&cache->pending);
   cache->mem_ctx = ralloc_context(NULL);
   cache->table = cache->mem_ctx == NULL ? NULL :
      _mesa_hash_table_create(cache->mem_ctx, variant_key_hash,
                              variant_key_equal);
   if (cache->table == NULL) {
      ralloc_free(cache->mem_ctx);
      cache->mem_ctx = NULL;
      simple_mtx_destroy(&cache->lock);
      return false;
   }
   return true;
}

/* Kernel heap (perf-frame).  Every kernel used to live in a BO of its own,
 * so a frame's execbuf listed one object per kernel in use: 8 of the 13
 * objects of a g4bench frame with a load-op clear and one pipeline (VS,
 * FS, CLIP and SF kernels of the clear and of the application draw), and
 * the kernel validates, locks and fences every object of every execbuf.
 * Kernels are now suballocated from G4VK_KERNEL_HEAP_SIZE BOs, 64-byte
 * aligned (KSP holds bits 31:6), each with its 256-byte prefetch padding:
 * a frame's kernels are then usually in one object.  Space is never
 * reused: the heap holds a reference to the BO it fills and every variant
 * one to the BO holding its kernel, so a heap BO goes back to the kernel
 * when the heap has moved on and its last variant is freed.  Writing a new
 * kernel while the GPU executes others of the same BO is safe: the bytes
 * are disjoint, the CPU writes are drained (sfence) before the execbuf
 * that first uses them, and every segment starts with the instruction
 * cache invalidation of emit_render_context.  A kernel larger than a heap
 * BO, and every kernel with G4VK_DEBUG=nokernelheap, gets a BO of its own
 * (offset 0, as before).
 */
#define G4VK_KERNEL_HEAP_SIZE (64 * 1024)

static VkResult
kernel_alloc(struct g4vk_device *device, uint32_t size,
             struct g4vk_bo **bo_out, uint32_t *offset_out)
{
   VkResult result;
   if (size > G4VK_KERNEL_HEAP_SIZE / 2 ||
       unlikely(g4vk_debug & G4VK_DEBUG_NOKERNELHEAP)) {
      struct g4vk_bo *bo;
      result = g4vk_bo_create(device, align(size, 4096), &bo);
      if (result != VK_SUCCESS)
         return result;
      result = g4vk_bo_map(device, bo);
      if (result != VK_SUCCESS) {
         g4vk_bo_unref(device, bo);
         return result;
      }
      *bo_out = bo;
      *offset_out = 0;
      return VK_SUCCESS;
   }

   simple_mtx_lock(&device->kernel_heap.lock);
   uint32_t offset = align(device->kernel_heap.used, 64);
   if (device->kernel_heap.bo == NULL ||
       offset + size > device->kernel_heap.bo->size) {
      struct g4vk_bo *bo;
      result = g4vk_bo_create(device, G4VK_KERNEL_HEAP_SIZE, &bo);
      if (result == VK_SUCCESS) {
         result = g4vk_bo_map(device, bo);
         if (result != VK_SUCCESS)
            g4vk_bo_unref(device, bo);
      }
      if (result != VK_SUCCESS) {
         simple_mtx_unlock(&device->kernel_heap.lock);
         return result;
      }
      /* The variants of the old BO keep it alive. */
      g4vk_bo_unref(device, device->kernel_heap.bo);
      device->kernel_heap.bo = bo;
      offset = 0;
   }
   device->kernel_heap.used = offset + size;
   *bo_out = g4vk_bo_ref(device->kernel_heap.bo);
   *offset_out = offset;
   simple_mtx_unlock(&device->kernel_heap.lock);
   return VK_SUCCESS;
}

/* The heap's own reference; the variants hold theirs until they are
 * freed (application shaders before the device, the device's own in
 * g4vk_device_finish_shaders before this).
 */
static void
kernel_heap_finish(struct g4vk_device *device)
{
   g4vk_bo_unref(device, device->kernel_heap.bo);
   device->kernel_heap.bo = NULL;
   simple_mtx_destroy(&device->kernel_heap.lock);
}

/* Releases @v and its references; not one that is in a cache's table. */
static void
variant_free(struct g4vk_device *device, struct g4vk_variant *v)
{
   if (v->scratch_bo != NULL)
      g4vk_bo_unref(device, v->scratch_bo);
   if (v->bo != NULL)
      g4vk_bo_unref(device, v->bo);
   ralloc_free(v);
}

static void
variant_cache_finish(struct g4vk_device *device,
                     struct g4vk_variant_cache *cache)
{
   if (cache->mem_ctx == NULL)
      return;
   assert(list_is_empty(&cache->pending));

   hash_table_foreach(cache->table, entry) {
      struct g4vk_variant *v = entry->data;
      g4vk_bo_unref(device, v->bo);
      if (v->scratch_bo != NULL)
         g4vk_bo_unref(device, v->scratch_bo);
   }
   ralloc_free(cache->mem_ctx);
   cache->mem_ctx = NULL;
   simple_mtx_destroy(&cache->lock);
}

struct variant_job {
   enum variant_kind kind;
   const void *key;
   uint32_t key_size;
   struct g4vk_shader *shader;         /* VS, FS */
   const struct intel_vue_map *vue_map; /* FS, CLIP, SF */
};

/* Compiles @job into @mem_ctx.  Returns the program and fills the prog_data
 * pointer and size; NULL on failure (logged).
 */
/* One CURBE parameter per uniform dword: push constants (num_uniforms is
 * set by g4vk_nir_lower_descriptors()).  elk grows param with reralloc() on
 * its parent context, so it must be a ralloc array even when empty.
 */
static void
setup_params(void *mem_ctx, const nir_shader *nir,
             const struct g4vk_bind_map *bind,
             struct elk_stage_prog_data *pd)
{
   const uint32_t n = nir->num_uniforms / 4;
   pd->param = rzalloc_array(mem_ctx, uint32_t, MAX2(n, 1));
   for (uint32_t i = 0; i < n; i++) {
      if (i * 4 == bind->view_index_offset)
         pd->param[i] = G4VK_PARAM_VIEW_INDEX;
      else if (bind->buffer_size_count && i * 4 >= bind->buffer_size_offset &&
               i * 4 < bind->buffer_size_offset + 4 * bind->buffer_size_count)
         pd->param[i] = G4VK_PARAM_BUFFER_SIZE((i * 4 - bind->buffer_size_offset) / 4);
      else
         pd->param[i] = G4VK_PARAM_PUSH(i * 4);
   }
   pd->nr_params = n;
}

/* Encoding of g4vk_key_swizzle(): 0 is the identity, else bit 15 set and
 * 3 bits per channel (nir_lower_tex: 0-3 component, 4 zero, 5 one).
 */
static void
apply_view_swizzles(nir_shader *nir, const struct elk_sampler_prog_key_data *tex)
{
   nir_lower_tex_options opts = { 0 };
   for (uint32_t i = 0; i < ARRAY_SIZE(opts.swizzles); i++) {
      const uint16_t sw = i < ELK_MAX_SAMPLERS ? tex->swizzles[i] : 0;
      for (uint32_t c = 0; c < 4; c++)
         opts.swizzles[i][c] = sw ? (sw >> (3 * c)) & 7 : c;
      if (sw)
         opts.swizzle_result |= 1u << i;
   }
   if (opts.swizzle_result)
      NIR_PASS(_, nir, nir_lower_tex, &opts);
}

/* Border colours of integer textures (see G4VK_IB_* in g4vk_private.h):
 * where a CLAMP_TO_BORDER axis of the sampler puts the coordinate outside
 * [0, 1) (integer textures are sampled NEAREST, so that is exactly when the
 * texel is the border), the result is the border colour after the format's
 * missing channels are filled (G and B 0; alpha is forced by the view
 * swizzle), swizzled with the texture's key swizzle.  Runs before
 * apply_view_swizzles, which then swizzles the texel operand of the select,
 * so the result is the swizzle of the substituted texel (Vulkan: texel
 * replacement, conversion to RGBA, then the component swizzle).
 */
struct int_border_keys {
   const struct elk_sampler_prog_key_data *key;
   const struct g4vk_tex_key *gk;
   const struct g4vk_bind_map *map;
};

/* The size of the level @tex reads, to turn its texel offsets into
 * normalized units.  txl: the NEAREST level of the explicit LOD (integer
 * formats are not linearly filterable, so their mipmapping is NEAREST),
 * d' = ceil(d + 0.5) - 1 clamped to the view's levels; the sampler's
 * mipLodBias, minLod and maxLod are not in this key and are not applied.
 * tex, txb, txd: the level is not known in the shader, level 0 is used (an
 * approximation for minified integer lookups with offsets).
 */
static nir_def *
int_border_level_size(nir_builder *b, nir_tex_instr *tex)
{
   const int l = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   if (tex->op != nir_texop_txl || l < 0)
      return nir_get_texture_size(b, tex);

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *lod = tex->src[l].src.ssa;
   nir_def *levels =
      nir_build_texture_query(b, tex, nir_texop_query_levels, 1,
                              nir_type_int32, false, false);
   nir_def *level = nir_f2i32(b, nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(
                                                 b, lod, 0.5f)), -1.0f));
   level = nir_imin(b, nir_imax(b, level, nir_imm_int(b, 0)),
                    nir_iadd_imm(b, levels, -1));
   /* A txs with LOD 0, then pointed at the level. */
   nir_def *size = nir_build_texture_query(b, tex, nir_texop_txs,
                                           nir_tex_instr_dest_size(tex),
                                           nir_type_int32, false, true);
   nir_tex_instr *query = nir_def_as_tex(size);
   const int ql = nir_tex_instr_src_index(query, nir_tex_src_lod);
   nir_src_rewrite(&query->src[ql].src, level);
   return size;
}

static bool
lower_int_border_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const struct int_border_keys *keys = data;
   const struct elk_sampler_prog_key_data *key = keys->key;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if ((tex->op != nir_texop_tex && tex->op != nir_texop_txl &&
        tex->op != nir_texop_txb && tex->op != nir_texop_txd) ||
       nir_alu_type_get_base_type(tex->dest_type) == nir_type_float ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ||
       tex->texture_index >= ELK_MAX_SAMPLERS)
      return false;
   const int slot = g4vk_sampler_key_slot(keys->map, tex->sampler_index);
   if (slot < 0)
      return false;
   const uint32_t samp = keys->gk->samp[slot];
   const uint32_t texk = keys->gk->tex[tex->texture_index];
   if (!(samp & G4VK_IB_SAMPLER_VALID) || !(texk & G4VK_IB_TEX_INT))
      return false;
   const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (c < 0)
      return false;

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *coord = tex->src[c].src.ssa;
   const int proj = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   if (proj >= 0)
      coord = nir_fdiv(b, coord, tex->src[proj].src.ssa);
   const int offs = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   const uint32_t dims = glsl_get_sampler_dim_coordinate_components(
      tex->sampler_dim);
   nir_def *size = offs >= 0 ? nir_i2f32(b, int_border_level_size(b, tex))
                             : NULL;
   nir_def *oob = nir_imm_false(b);
   for (uint32_t a = 0; a < dims && a < 3; a++) {
      if (!(samp & (1u << a)))
         continue;
      nir_def *u = nir_channel(b, coord, a);
      if (size != NULL) {
         u = nir_fadd(b, u, nir_fdiv(b, nir_i2f32(b, nir_channel(
                         b, tex->src[offs].src.ssa, a)),
                                     nir_channel(b, size, a)));
      }
      oob = nir_ior(b, oob, nir_ior(b, nir_flt_imm(b, u, 0.0f),
                                    nir_fge_imm(b, u, 1.0f)));
   }

   const uint32_t kind = (samp >> G4VK_IB_SAMPLER_KIND_SHIFT) & 3;
   const uint32_t nch = (texk >> G4VK_IB_TEX_CHANNELS_SHIFT) & 7;
   const uint32_t one = kind == 2 ? 1 : 0;
   uint32_t border[4] = { one, nch >= 2 ? one : 0, nch >= 3 ? one : 0,
                          kind != 0 ? 1 : 0 };
   /* The key swizzle (apply_view_swizzles) of the texture, applied here to
    * the border so that the select below commutes with it.
    */
   const uint16_t sw = key->swizzles[tex->texture_index];
   nir_def *bc[4];
   for (uint32_t ch = 0; ch < 4; ch++) {
      const uint32_t sel = sw ? (sw >> (3 * ch)) & 7 : ch;
      bc[ch] = nir_imm_int(b, sel < 4 ? border[sel] : sel == 5 ? 1 : 0);
   }

   b->cursor = nir_after_instr(&tex->instr);
   nir_def *texel = &tex->def;
   nir_def *bvec = nir_vec(b, bc, texel->num_components);
   /* bvec is already swizzled; the texel operand is swizzled by
    * apply_view_swizzles, after which the select yields the swizzle of
    * the replaced texel.
    */
   nir_def *res = nir_bcsel(b, oob, bvec, texel);
   nir_def_rewrite_uses_after(texel, res);
   return true;
}

static void
apply_int_border(nir_shader *nir, const struct elk_sampler_prog_key_data *tex,
                 const struct g4vk_tex_key *gk, const struct g4vk_bind_map *map)
{
   bool any = false;
   for (uint32_t i = 0; i < G4VK_MAX_SAMPLER_SLOTS; i++)
      any |= (gk->samp[i] & G4VK_IB_SAMPLER_VALID) != 0;
   if (any) {
      struct int_border_keys keys = { tex, gk, map };
      NIR_PASS(_, nir, nir_shader_instructions_pass, lower_int_border_instr,
               nir_metadata_control_flow, &keys);
   }
}

struct unnormalized_keys {
   uint32_t mask;                        /* by sampler key slot */
   const struct g4vk_bind_map *map;
};

static bool
lower_unnormalized_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const struct unnormalized_keys *keys = data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels ||
       tex->op == nir_texop_txf)
      return false;
   const int slot = g4vk_sampler_key_slot(keys->map, tex->sampler_index);
   if (slot < 0 || !(keys->mask & (1u << slot)))
      return false;
   const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (c < 0)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   /* Unnormalized samplers: 1D or 2D, one level, no arrays (Vulkan
    * VUIDs), so the level-0 size scales every coordinate component.
    */
   nir_def *size = nir_i2f32(b, nir_get_texture_size(b, tex));
   nir_def *coord = tex->src[c].src.ssa;
   const uint32_t n = MIN2(coord->num_components, size->num_components);
   nir_def *scaled = nir_fdiv(b, nir_trim_vector(b, coord, n),
                              nir_trim_vector(b, size, n));
   if (coord->num_components > n) {
      nir_def *comps[4];
      for (uint32_t i = 0; i < coord->num_components; i++)
         comps[i] = i < n ? nir_channel(b, scaled, i) : nir_channel(b, coord, i);
      scaled = nir_vec(b, comps, coord->num_components);
   }
   nir_src_rewrite(&tex->src[c].src, scaled);
   return true;
}

static void
apply_unnormalized(nir_shader *nir, const struct elk_sampler_prog_key_data *tex,
                   const struct g4vk_bind_map *map)
{
   struct unnormalized_keys keys = { tex->gather_channel_quirk_mask, map };
   if (keys.mask != 0) {
      NIR_PASS(_, nir, nir_shader_instructions_pass, lower_unnormalized_instr,
               nir_metadata_control_flow, &keys);
   }
}

/* UBO range push: the candidates @mask selects, in candidate order, as
 * elk's push ranges (elk shortens them to its register limits; the draw
 * reads the final ranges from the prog_data).
 */
static void
set_ubo_ranges(struct elk_stage_prog_data *pd, const struct g4vk_shader *shader,
               uint8_t mask)
{
   uint32_t n = 0;
   for (uint32_t i = 0; i < shader->ubo_cand_count; i++) {
      if (mask & (1u << i))
         pd->ubo_ranges[n++] = shader->ubo_cand[i];
   }
}

/* @flatten: the control-flow flattening level for VS/FS (0: none;
 * g4vk_nir_flatten.c), raised by variant_build while the generated code does
 * not fit the mask stacks.
 */
/* g4vk_nir_lower_tex_emu() flags from G4VK_DEBUG (wrap() and the cube-array
 * layer count create imod and udiv after g4vk_preprocess_nir ran
 * nir_lower_idiv, so they are lowered the same way, and skipped the same
 * way with G4VK_DEBUG=noidivlower).
 */
static uint32_t
tex_emu_flags(void)
{
   return G4VK_TEX_EMU_QUANTIZE |
          (likely(!(g4vk_debug & G4VK_DEBUG_NOIDIVLOWER)) ?
           G4VK_TEX_EMU_LOWER_IDIV : 0) |
          (unlikely(g4vk_debug & G4VK_DEBUG_CUBESOFT) ?
           G4VK_TEX_EMU_CUBE_SOFT : 0);
}

/* g4vk_nir_lower_tex_emu() on a copy of the variant's texture key with the
 * key slot of every SAMPLER_STATE entry of @map (g4vk_tex_key::entry_slot).
 */
static const char *
lower_tex_emu(nir_shader *nir, const uint16_t *swizzles,
              const struct g4vk_tex_key *key, const struct g4vk_bind_map *map)
{
   struct g4vk_tex_key gk = *key;
   memset(gk.entry_slot, 0xff, sizeof(gk.entry_slot));
   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const int slot = g4vk_sampler_key_slot(map, i);
      if (slot >= 0)
         gk.entry_slot[i] = slot + 1;
   }
   return g4vk_nir_lower_tex_emu(nir, swizzles, &gk, tex_emu_flags());
}

static const unsigned *
variant_compile(struct g4vk_device *device, const struct variant_job *job,
                void *mem_ctx, void **prog_data_out, size_t *prog_data_size,
                uint32_t *program_size, unsigned flatten)
{
   const struct elk_compiler *compiler = device->physical->compiler;
   const struct intel_device_info *devinfo = &device->physical->info;
   const unsigned *program = NULL;
   const char *what = "?";
   char *error = NULL;

   switch (job->kind) {
   case VARIANT_VS: {
      what = "vertex shader";
      nir_shader *nir = nir_shader_clone(mem_ctx, job->shader->nir);
      const struct g4vk_vs_key *g4_vs_key = job->key;
      const struct elk_vs_prog_key *vs_key = &g4_vs_key->elk;
      if (job->shader->bind.flags & G4VK_SHADER_TEX_EMU) {
         const char *emu = lower_tex_emu(nir, vs_key->base.tex.swizzles,
                                         &g4_vs_key->tex, &job->shader->bind);
         if (emu != NULL) {
            mesa_loge("g4vk: vertex shader variant uses %s", emu);
            break;
         }
      }
      /* Varying linking: the outputs the FS of the draw does not read. */
      g4vk_nir_drop_vs_outputs(nir, g4_vs_key->drop_outputs);
      apply_unnormalized(nir, &vs_key->base.tex, &job->shader->bind);
      apply_int_border(nir, &vs_key->base.tex, &g4_vs_key->tex,
                       &job->shader->bind);
      apply_view_swizzles(nir, &vs_key->base.tex);
      if (vs_key->copy_edgeflag) {
         /* Polygon mode LINE/POINT (genX_draw.c): a constant edge flag of
          * 1.0 for the CLIP kernel (crocus_lower_default_edgeflags); elk
          * itself does not read copy_edgeflag.
          */
         nir_builder b =
            nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));
         nir_variable *var = nir_variable_create(nir, nir_var_shader_out,
                                                 glsl_float_type(),
                                                 "edgeflag");
         var->data.location = VARYING_SLOT_EDGE;
         nir_store_var(&b, var, nir_imm_float(&b, 1.0f), 0x1);
      }
      g4vk_nir_flatten_cf(nir, flatten);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      struct elk_vs_prog_data *pd = rzalloc(mem_ctx, struct elk_vs_prog_data);
      setup_params(mem_ctx, nir, &job->shader->bind, &pd->base.base);
      set_ubo_ranges(&pd->base.base, job->shader, g4_vs_key->ubo_push);
      elk_compute_vue_map(devinfo, &pd->base.vue_map,
                          nir->info.outputs_written,
                          INTEL_VUE_LAYOUT_SEPARATE, 1);

      struct elk_compile_vs_params params = {
         .base = {
            .mem_ctx = mem_ctx,
            .nir = nir,
            .log_data = device,
         },
         .key = job->key,
         .prog_data = pd,
         /* Pre-gen6: the edge flag is the last VUE input (crocus). */
         .edgeflag_is_last = true,
      };
      program = elk_compile_vs(compiler, &params);
      error = params.base.error_str;
      *prog_data_out = pd;
      *prog_data_size = sizeof(*pd);
      *program_size = pd->base.base.program_size;
      break;
   }
   case VARIANT_FS: {
      what = "fragment shader";
      nir_shader *nir = nir_shader_clone(mem_ctx, job->shader->nir);
      const struct g4vk_fs_key *g4_key = job->key;
      const struct elk_fs_prog_key *fs_key = &g4_key->elk;
      if (job->shader->bind.flags & G4VK_SHADER_TEX_EMU) {
         const char *emu = lower_tex_emu(nir, fs_key->base.tex.swizzles,
                                         &g4_key->tex, &job->shader->bind);
         if (emu != NULL) {
            mesa_loge("g4vk: fragment shader variant uses %s", emu);
            break;
         }
      }
      apply_unnormalized(nir, &fs_key->base.tex, &job->shader->bind);
      apply_int_border(nir, &fs_key->base.tex, &g4_key->tex, &job->shader->bind);
      apply_view_swizzles(nir, &fs_key->base.tex);
      /* Varying linking: inputs with one value for the whole draw. */
      g4vk_nir_flat_fs_inputs(nir, (uint64_t)g4_key->flat_inputs <<
                                   VARYING_SLOT_VAR0);
      if (!g4vk_nir_lower_fs_clip_discard(nir, g4_key->clip_discard)) {
         mesa_loge("g4vk: fragment shader variant: clip distances by "
                   "discard on lowered inputs");
         break;
      }
      g4vk_nir_lower_fs_msaa(nir, g4_key);
      g4vk_nir_zero_unwritten_inputs(nir, fs_key->input_slots_valid);
      g4vk_nir_flatten_cf(nir, flatten);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      struct elk_fs_prog_data *pd = rzalloc(mem_ctx, struct elk_fs_prog_data);
      setup_params(mem_ctx, nir, &job->shader->bind, &pd->base);
      set_ubo_ranges(&pd->base, job->shader, g4_key->ubo_push);

      struct elk_compile_fs_params params = {
         .base = {
            .mem_ctx = mem_ctx,
            .nir = nir,
            .log_data = device,
         },
         .key = job->key,
         .prog_data = pd,
         .vue_map = job->vue_map,
         .allow_spilling = true,
         .max_polygons = 1,
      };
      program = elk_compile_fs(compiler, &params);
      error = params.base.error_str;
      *prog_data_out = pd;
      *prog_data_size = sizeof(*pd);
      *program_size = pd->base.program_size;
      break;
   }
   case VARIANT_CLIP: {
      what = "CLIP kernel";
      struct elk_clip_prog_data *pd =
         rzalloc(mem_ctx, struct elk_clip_prog_data);
      struct intel_vue_map vue_map = *job->vue_map;
      unsigned size = 0;
      program = elk_compile_clip(compiler, mem_ctx, job->key, pd, &vue_map,
                                 &size);
      *prog_data_out = pd;
      *prog_data_size = sizeof(*pd);
      *program_size = size;
      break;
   }
   case VARIANT_SF: {
      what = "SF kernel";
      struct elk_sf_prog_data *pd = rzalloc(mem_ctx, struct elk_sf_prog_data);
      struct intel_vue_map vue_map = *job->vue_map;
      unsigned size = 0;
      program = elk_compile_sf(compiler, mem_ctx, job->key, pd, &vue_map,
                               &size);
      *prog_data_out = pd;
      *prog_data_size = sizeof(*pd);
      *program_size = size;
      break;
   }
   }

   if (program == NULL) {
      mesa_loge("g4vk: elk failed to compile the %s: %s", what,
                error ? error : "(no message)");
   }
   return program;
}

/* The EU's mask stacks keep 16 entries in hardware; deeper nesting spills
 * through a mask-stack overflow exception into a system routine (PRM G45
 * Vol. 4 part 1, "Scratch Space"; part 2, 6 "Exceptions"), and g4vk has
 * none (STATE_SIP 0).  `do` pushes LMask and CMask onto the loop stack,
 * `if`/`iff` push onto the if stack.  Measured: 36 nested loops in a
 * fragment shader hang the GPU (dEQP-VK.graphicsfuzz.
 * cov-dfdx-dfdy-after-nested-loops, three times); IF depth 17 gives wrong
 * results without a hang (hand kernel hw-k-iff17).  Scans the generated
 * Gen4 code for the deepest nesting; NULL if it fits, else a description.
 * A variant that does not fit is compiled again with flattened control
 * flow (variant_build, g4vk_nir_flatten.c).
 * elk compacts G4X code: an instruction with CmptCtrl (bit 29) set is 8
 * bytes, else 16; the hardware opcode is bits 6:0 in both forms.
 */
#define G4VK_MASK_STACK_ENTRIES 16

static const char *
mask_stack_overflow(const uint32_t *code, uint32_t size, int *depths)
{
   int ifs = 0, loops = 0, max_ifs = 0, max_loops = 0;
   for (uint32_t off = 0; off + 8 <= size;
        off += (code[off / 4] & (1u << 29)) ? 8 : 16) {
      switch (code[off / 4] & 0x7f) {
      case 34: /* if */
      case 35: /* iff */
         ifs++;
         max_ifs = MAX2(max_ifs, ifs);
         break;
      case 37: /* endif */
         ifs--;
         break;
      case 38: /* do */
         loops++;
         max_loops = MAX2(max_loops, loops);
         break;
      case 39: /* while */
         loops--;
         break;
      default:
         break;
      }
   }
   depths[0] = max_ifs;
   depths[1] = max_loops;
   if (max_ifs > G4VK_MASK_STACK_ENTRIES)
      return "if statements nested deeper than the hardware mask stack (16)";
   if (2 * max_loops > G4VK_MASK_STACK_ENTRIES)
      return "loops nested deeper than the hardware mask stack (8)";
   return NULL;
}

/* An uncompacted, unpredicated add with destination ARF IP (register file
 * ARF, dword 1 bits 28:21 = ELK_ARF_IP 0xa0) and an immediate src1: the
 * branch of driver/patches/0009 (and of single-program-flow code), IP +=
 * imm bytes.
 */
static bool
is_ip_add(const uint32_t *code, uint32_t size, uint32_t at)
{
   if (at % 16 != 0 || at + 16 > size)
      return false;
   const uint32_t dw0 = code[at / 4], dw1 = code[at / 4 + 1];
   return (dw0 & 0x7f) == 64 && !(dw0 & (1u << 29)) &&
          ((dw0 >> 16) & 0xf) == 0 && (dw1 & 0x3) == 0 &&
          ((dw1 >> 21) & 0xff) == 0xa0 && ((dw1 >> 10) & 0x3) == 3;
}

/* jump_mismatch(): the flow instruction at @at must reach @target, either
 * directly or through the two adds to IP of patch 0009 right after it.
 */
static const char *
check_jump(const uint32_t *code, uint32_t size, uint32_t at, uint32_t target,
           char *buf, size_t buf_size)
{
   if (code[at / 4] & (1u << 29))
      return NULL;   /* compacted: not a flow instruction elk emits */
   const int64_t dist = ((int64_t)target - (int64_t)at) / 16;
   const int16_t field = (int16_t)(code[at / 4 + 3] & 0xffff);
   if (target % 16 == 0 && dist == field)
      return NULL;
   /* Patch 0009's block: at + 16 skips the block on the fall-through
    * path, at + 32 is where the field lands and branches to the target.
    */
   if (field == 2 && is_ip_add(code, size, at + 16) &&
       code[(at + 16) / 4 + 3] == 32 && is_ip_add(code, size, at + 32) &&
       (int64_t)at + 32 + (int32_t)code[(at + 32) / 4 + 3] == (int64_t)target)
      return NULL;
   snprintf(buf, buf_size, "a jump at 0x%x of %lld units encoded as %d "
            "(16-bit Jump Count)", at, (long long)dist, field);
   return buf;
}

/* The jumps of the generated code (open item 22).  The Jump Count of if,
 * iff, else, while, break and cont is a signed 16-bit field (bits 111:96)
 * counted in 16-byte units on G4X, compacted or not (elk_eu_compact.c
 * update_gfx4_jump_count); halt and jmpi use the low 16 bits of their
 * immediate (G45 PRM Vol 4, 14.2.20).  elk used to truncate a longer jump
 * silently: a 43096-instruction FS whose while jumped 40712 units back
 * hung the GM45 (hw-int12).  driver/patches/0009 routes such jumps through
 * an add to IP; this check is the fence behind it.  The targets follow
 * from the structure (if -> else, iff and else -> endif + 1, while ->
 * do + 1, break -> while + 1, cont -> while of the innermost loop), and
 * every encoded field must give exactly that target, or be the 2 of a
 * patch 0009 block whose add to IP does.  Flow instructions are never
 * compacted (they carry an immediate; 16 bytes, 16-byte aligned).
 * Returns NULL if every jump is right, else a description in @buf.
 */
static const char *
jump_mismatch(const uint32_t *code, uint32_t size, char *buf, size_t buf_size)
{
   const uint32_t max = size / 8 + 1;
   uint32_t *off = malloc(max * sizeof(uint32_t));
   uint32_t *stack = malloc(max * sizeof(uint32_t));
   uint32_t *bc = malloc(max * sizeof(uint32_t));
   const char *bad = NULL;
   uint32_t n = 0, sp = 0, bcp = 0;
   if (off == NULL || stack == NULL || bc == NULL) {
      bad = "no memory for the jump check";
      goto out;
   }

   for (uint32_t o = 0; o + 8 <= size;
        o += (code[o / 4] & (1u << 29)) ? 8 : 16)
      off[n++] = o;

#define OPC(i) (code[off[i] / 4] & 0x7f)
#define CHECK(i, t)                                                    \
   do {                                                                \
      if (bad == NULL)                                                 \
         bad = check_jump(code, size, off[i], (t), buf, buf_size);     \
   } while (0)
#define OFF(i) ((i) < n ? off[i] : size)

   for (uint32_t i = 0; i < n && bad == NULL; i++) {
      switch (OPC(i)) {
      case 34: /* if */
      case 35: /* iff */
      case 38: /* do */
         stack[sp++] = i;
         break;
      case 36: /* else */
         if (sp == 0 || OPC(stack[sp - 1]) != 34) {
            bad = "an else without its if";
            break;
         }
         CHECK(stack[sp - 1], off[i]);
         stack[sp - 1] = i;
         break;
      case 37: /* endif */
         if (sp == 0 || (OPC(stack[sp - 1]) != 35 &&
                         OPC(stack[sp - 1]) != 36)) {
            bad = "an endif without its if";
            break;
         }
         sp--;
         CHECK(stack[sp], OFF(i + 1));
         break;
      case 40: /* break */
      case 41: /* cont */
         bc[bcp++] = i;
         break;
      case 39: { /* while */
         if (sp == 0 || OPC(stack[sp - 1]) != 38) {
            bad = "a while without its do";
            break;
         }
         const uint32_t d = stack[--sp];
         CHECK(i, OFF(d + 1));
         /* break leaves to the instruction after the while, after its
          * patch 0009 block if it has one.
          */
         const bool block = (code[off[i] / 4 + 3] & 0xffff) == 2 &&
                            is_ip_add(code, size, off[i] + 16) &&
                            code[(off[i] + 16) / 4 + 3] == 32 &&
                            is_ip_add(code, size, off[i] + 32);
         const uint32_t after = OFF(i + (block ? 3 : 1));
         while (bcp > 0 && bc[bcp - 1] > d) {
            const uint32_t b = bc[--bcp];
            CHECK(b, OPC(b) == 40 ? after : off[i]);
         }
         break;
      }
      case 32: /* jmpi */
      case 42: { /* halt */
         const int32_t imm = (int32_t)code[off[i] / 4 + 3];
         if (imm < INT16_MIN || imm > INT16_MAX) {
            snprintf(buf, buf_size, "a %s at 0x%x of %d units (16-bit field)",
                     OPC(i) == 32 ? "jmpi" : "halt", off[i], imm);
            bad = buf;
         }
         break;
      }
      default:
         break;
      }
   }
   if (bad == NULL && (sp != 0 || bcp != 0))
      bad = "unbalanced control flow";
#undef OPC
#undef CHECK
#undef OFF
out:
   free(off);
   free(stack);
   free(bc);
   return bad;
}

/* A variant for @key (@key_bytes, variant_key_hash()) with a copy of
 * @program in the kernel heap, @prog_data and its params; for VS and FS that
 * spill a scratch BO.  It has no ralloc parent and is in no cache yet
 * (variant_publish).  Needs no lock.  NULL on failure, nothing left behind.
 */
static struct g4vk_variant *
variant_new(struct g4vk_device *device, enum variant_kind kind,
            const uint32_t *key, uint32_t key_bytes,
            const void *program, uint32_t program_size,
            const void *prog_data, size_t prog_data_size)
{
   struct g4vk_variant *v = rzalloc(NULL, struct g4vk_variant);
   if (v == NULL)
      return NULL;
   v->program_size = program_size;
   v->prog_data = ralloc_memdup(v, prog_data, prog_data_size);
   v->key = ralloc_memdup(v, key, key_bytes);
   if (v->prog_data == NULL || v->key == NULL)
      goto fail;

   if (kind == VARIANT_VS || kind == VARIANT_FS) {
      /* Keep the final parameter list (genX_draw.c fills CURBE from it);
       * no pointer into the caller's memory survives.
       */
      struct elk_stage_prog_data *spd = v->prog_data;
      v->param = ralloc_array(v, uint32_t, MAX2(spd->nr_params, 1));
      if (v->param == NULL)
         goto fail;
      if (spd->nr_params > 0)
         memcpy(v->param, spd->param, spd->nr_params * sizeof(uint32_t));
      spd->param = v->param;
      spd->relocs = NULL;
      for (uint32_t i = 0; i < 4; i++)
         v->ubo_push_count += spd->ubo_ranges[i].length > 0;

      if (spd->total_scratch > 0) {
         /* PerThreadScratchSpace is log2(bytes) - 10 (1 KiB .. 2 MiB); the
          * buffer covers every thread the unit may run (crocus).
          */
         const struct intel_device_info *devinfo = &device->physical->info;
         const uint32_t per_thread =
            MAX2(util_next_power_of_two(spd->total_scratch), 1024);
         const uint32_t threads = kind == VARIANT_VS ?
            devinfo->max_vs_threads : devinfo->max_wm_threads;
         if (per_thread > 2u << 20 ||
             g4vk_bo_create(device, align((uint64_t)per_thread * threads,
                                          4096),
                            &v->scratch_bo) != VK_SUCCESS) {
            mesa_loge("g4vk: cannot allocate %u bytes of scratch per thread",
                      per_thread);
            v->scratch_bo = NULL;
            goto fail;
         }
         v->scratch_per_thread = per_thread;
      }
   }

   /* Last: heap space is never given back.  Some padding after the kernel:
    * the EU prefetches instructions.
    */
   if (kernel_alloc(device, program_size + 256, &v->bo, &v->offset) !=
       VK_SUCCESS) {
      v->bo = NULL;
      goto fail;
   }
   memcpy((char *)v->bo->map + v->offset, program, program_size);
   memset((char *)v->bo->map + v->offset + program_size, 0, 256);
   return v;

fail:
   variant_free(device, v);
   return NULL;
}

/* Puts @v into @cache, whose lock is held and which has no variant for the
 * key.  The locked instruction that took or releases the lock also drains
 * this thread's write-combining buffers, so another thread that finds the
 * variant can submit it.
 *
 * A VS or FS variant grows the serialized form of its @shader (NULL for CLIP
 * and SF): the size the runtime remembers for vkGetPipelineCacheData's size
 * query is forgotten.
 */
static bool
variant_publish(struct g4vk_variant_cache *cache, struct g4vk_shader *shader,
                struct g4vk_variant *v)
{
   simple_mtx_assert_locked(&cache->lock);
   if (_mesa_hash_table_insert(cache->table, v->key, v) == NULL)
      return false;
   ralloc_steal(cache->mem_ctx, v);
   if (shader != NULL)
      p_atomic_set(&shader->vk.pipeline.cache_obj.data_size, 0);
   return true;
}

/* Compiles @job, with the checks of the generated code and the flattening
 * retries, into a variant outside any cache; NULL on failure (logged).
 * Runs without a lock, possibly next to other compiles of the same shader:
 * the shader's NIR is only cloned, everything else is in a ralloc context
 * of this call, elk_compiler is constant after its creation, and the kernel
 * heap has a lock of its own.
 */
static struct g4vk_variant *
variant_build(struct g4vk_device *device, const struct variant_job *job,
              const uint32_t *key, uint32_t key_bytes)
{
   struct g4vk_variant *v = NULL;
   void *mem_ctx = ralloc_context(NULL);
   void *prog_data = NULL;
   size_t prog_data_size = 0;
   uint32_t program_size = 0;
   const unsigned *program = NULL;
   const bool shader = job->kind == VARIANT_VS || job->kind == VARIANT_FS;
   /* G4VK_DEBUG=flattencf: every variant flattened (a test switch). */
   unsigned flatten = shader ? g4vk_forced_flatten : 0;
   int first_depths[2] = { -1, -1 };
   for (;;) {
      void *attempt_ctx = ralloc_context(mem_ctx);
      const int64_t compile_start =
         unlikely(g4vk_perf) ? os_time_get_nano() : 0;
      program = variant_compile(device, job, attempt_ctx, &prog_data,
                                &prog_data_size, &program_size, flatten);
      g4vk_stat_dev(device, variant_compiles, 1);
      g4vk_stat_dev(device, compile_ns, os_time_get_nano() - compile_start);
      if (program == NULL)
         goto out;
      if (!shader)
         break;

      /* Jumps beyond the 16-bit Jump Count (open item 22, jump_mismatch):
       * patch 0009 reroutes them; a kernel whose jumps still do not
       * match its structure is refused.  G4VK_DEBUG=xbigkernel lets it
       * through (experiment).
       */
      char jump_msg[128];
      const char *jump_bad = jump_mismatch(program, program_size, jump_msg,
                                           sizeof(jump_msg));
      if (jump_bad != NULL && !(g4vk_debug & G4VK_DEBUG_XBIGKERNEL)) {
         mesa_loge("g4vk: %s shader of %u bytes: %s",
                   job->kind == VARIANT_VS ? "vertex" : "fragment",
                   program_size, jump_bad);
         goto out;
      }
      const struct elk_stage_prog_data *spd = prog_data;
      if (spd->num_relocs != 0) {
         mesa_loge("g4vk: shader needs constant data relocations, "
                   "not implemented");
         goto out;
      }
      /* The EU mask stacks (open item 17): measured on the generated code,
       * because elk adds and removes levels (unrolled loops, if-else trees
       * of indexed temporaries, predicated breaks).  Compiled again with
       * the next flattening level until it fits; level 3 is the whole
       * entry point as one state machine (a correct, slow last resort).
       */
      int depths[2];
      const char *deep = mask_stack_overflow(program, program_size, depths);
      if (first_depths[0] < 0) {
         first_depths[0] = depths[0];
         first_depths[1] = depths[1];
      }
      if (deep == NULL) {
         if (flatten > 0) {
            g4vk_stat_dev(device, cf_flattened, 1);
            if (first_depths[0] > G4VK_MASK_STACK_ENTRIES ||
                2 * first_depths[1] > G4VK_MASK_STACK_ENTRIES) {
               /* G4VK_DEBUG=cfnote: one warning-level line per such
                * variant (observable without debug logging).
                */
               mesa_log(unlikely(g4vk_debug & G4VK_DEBUG_CFNOTE) ?
                           MESA_LOG_WARN : MESA_LOG_DEBUG, MESA_LOG_TAG,
                        "g4vk: cfnote: %s shader nests if %d, loops %d: "
                        "control flow flattened (level %u: if %d, loops %d)",
                        job->kind == VARIANT_VS ? "vertex" : "fragment",
                        first_depths[0], first_depths[1], flatten,
                        depths[0], depths[1]);
            }
         }
         break;
      }
      if (flatten >= G4VK_FLATTEN_LEVELS) {
         mesa_loge("g4vk: %s shader has %s (if depth %d, loop depth %d) "
                   "after flattening its control flow",
                   job->kind == VARIANT_VS ? "vertex" : "fragment", deep,
                   depths[0], depths[1]);
         goto out;
      }
      flatten++;
      ralloc_free(attempt_ctx);
   }

   v = variant_new(device, job->kind, key, key_bytes, program, program_size,
                   prog_data, prog_data_size);

out:
   ralloc_free(mem_ctx);
   return v;
}

/* A compile in progress, in g4vk_variant_cache::pending from the miss until
 * the variant is in the table (or the compile failed).  Held by the
 * compiling thread and by every thread waiting for it.
 */
struct variant_pending {
   struct list_head link;           /* cache lock */
   uint32_t refs;                   /* atomic; raised under the cache lock */
   struct util_queue_fence done;
   struct g4vk_variant *result;     /* written before @done is signalled */
   uint32_t key[];
};

static void
variant_pending_unref(struct variant_pending *p)
{
   if (p_atomic_dec_zero(&p->refs)) {
      util_queue_fence_destroy(&p->done);
      free(p);
   }
}

/* The variant of @job from @cache, compiled if it is not there.  The cache
 * lock is not held during the compile: ff_kernels is shared by the whole
 * device, and a compile takes milliseconds.  A thread that wants a key
 * another thread is compiling waits for that compile instead of repeating it:
 * on the two cores of the target a second compile would finish later than the
 * first, and kernel heap space is never given back.  Lookups and compiles
 * of other keys go on meanwhile.  A compile that fails returns NULL to every
 * waiter and leaves no entry (the next lookup tries again).
 */
static struct g4vk_variant *
variant_get(struct g4vk_device *device, struct g4vk_variant_cache *cache,
            const struct variant_job *job)
{
   const uint32_t key_bytes = 2 * sizeof(uint32_t) + job->key_size;
   uint32_t *key = alloca(key_bytes);
   key[0] = sizeof(uint32_t) + job->key_size;
   key[1] = job->kind;
   memcpy(key + 2, job->key, job->key_size);

   g4vk_stat_dev(device, variant_lookups, 1);
   simple_mtx_lock(&cache->lock);
   struct hash_entry *entry = _mesa_hash_table_search(cache->table, key);
   if (entry != NULL) {
      struct g4vk_variant *hit = entry->data;
      simple_mtx_unlock(&cache->lock);
      return hit;
   }

   list_for_each_entry(struct variant_pending, p, &cache->pending, link) {
      if (!variant_key_equal(p->key, key))
         continue;
      p_atomic_inc(&p->refs);
      simple_mtx_unlock(&cache->lock);
      g4vk_stat_dev(device, variant_waits, 1);
      util_queue_fence_wait(&p->done);
      struct g4vk_variant *result = p->result;
      variant_pending_unref(p);
      return result;
   }

   struct variant_pending *pending = calloc(1, sizeof(*pending) + key_bytes);
   if (pending == NULL) {
      simple_mtx_unlock(&cache->lock);
      mesa_loge("g4vk: out of memory for a shader variant");
      return NULL;
   }
   pending->refs = 1;
   util_queue_fence_init(&pending->done);
   util_queue_fence_reset(&pending->done);
   memcpy(pending->key, key, key_bytes);
   list_addtail(&pending->link, &cache->pending);
   simple_mtx_unlock(&cache->lock);

   struct g4vk_variant *v = variant_build(device, job, key, key_bytes);

   simple_mtx_lock(&cache->lock);
   const bool published = v != NULL && variant_publish(cache, job->shader, v);
   /* From here on a lookup finds the table entry, or starts over. */
   list_del(&pending->link);
   simple_mtx_unlock(&cache->lock);
   if (v != NULL && !published) {
      variant_free(device, v);
      v = NULL;
   }

   pending->result = v;
   util_queue_fence_signal(&pending->done);
   variant_pending_unref(pending);
   return v;
}

struct g4vk_variant *
g4vk_shader_get_vs(struct g4vk_device *device, struct g4vk_shader *shader,
                   const struct g4vk_vs_key *key)
{
   const struct variant_job job = {
      .kind = VARIANT_VS,
      .key = key,
      .key_size = sizeof(struct g4vk_vs_key),
      .shader = shader,
   };
   return variant_get(device, &shader->variants, &job);
}

struct g4vk_variant *
g4vk_shader_get_fs(struct g4vk_device *device, struct g4vk_shader *shader,
                   const struct g4vk_fs_key *key,
                   const struct intel_vue_map *vue_map)
{
   /* The VUE map is a function of input_slots_valid in the key (always the
    * separate-shader layout), so the key alone identifies the variant.
    */
   const struct variant_job job = {
      .kind = VARIANT_FS,
      .key = key,
      .key_size = sizeof(struct g4vk_fs_key),
      .shader = shader,
      .vue_map = vue_map,
   };
   return variant_get(device, &shader->variants, &job);
}

struct g4vk_variant *
g4vk_get_clip_kernel(struct g4vk_device *device, const void *key,
                     const struct intel_vue_map *vue_map)
{
   const struct variant_job job = {
      .kind = VARIANT_CLIP,
      .key = key,
      .key_size = sizeof(struct elk_clip_prog_key),
      .vue_map = vue_map,
   };
   return variant_get(device, &device->ff_kernels, &job);
}

struct g4vk_variant *
g4vk_get_sf_kernel(struct g4vk_device *device, const void *key,
                   const struct intel_vue_map *vue_map)
{
   const struct variant_job job = {
      .kind = VARIANT_SF,
      .key = key,
      .key_size = sizeof(struct elk_sf_prog_key),
      .vue_map = vue_map,
   };
   return variant_get(device, &device->ff_kernels, &job);
}

/* ------------------------------------------------------------------------
 * vk_shader
 * ------------------------------------------------------------------------ */

static const struct vk_shader_ops g4vk_shader_ops;

static void
g4vk_shader_destroy(struct vk_device *vk_device, struct vk_shader *vk_shader,
                    const VkAllocationCallbacks *pAllocator)
{
   struct g4vk_device *device =
      container_of(vk_device, struct g4vk_device, vk);
   struct g4vk_shader *shader =
      container_of(vk_shader, struct g4vk_shader, vk);

   variant_cache_finish(device, &shader->variants);
   ralloc_free(shader->nir);
   vk_shader_free(vk_device, pAllocator, vk_shader);
}

/* ------------------------------------------------------------------------
 * Serialized shaders
 *
 * What vkGetPipelineCacheData stores for a VS or FS:
 *
 *   uint32_t stage
 *   struct shader_blob_header    size and BLAKE3 of everything after it
 *   struct g4vk_bind_map
 *   the lowered NIR              nir_serialize()
 *   uint32_t variant count       the VS/FS variants compiled so far, in key
 *   per variant:                 order
 *      uint32_t program_size
 *      struct g4vk_{vs,fs}_key
 *      struct elk_{vs,fs}_prog_data   pointers cleared
 *      uint32_t param[nr_params]
 *      the kernel, program_size bytes
 *
 * (Compute shaders: g4vk_compute.c, the stage word is common.)
 *
 * The kernels are position-independent: their jumps are relative, they have
 * no relocations (variant_build refuses them), and KSP and the scratch base
 * are relocated in the unit state at draw time.  The scratch BO is created
 * again from total_scratch.  CLIP and SF kernels belong to the device and
 * are not stored.
 *
 * Structure layouts and generated code are those of one driver build with one
 * set of compile switches; the pipeline cache UUID covers both
 * (g4vk_physical_device_init_uuids), and the runtime drops cache data
 * with another UUID.  The hash catches damaged data before the NIR reader,
 * which trusts its input, sees it.  A restored kernel passes the mask-stack
 * and jump checks again, as no hang may be reachable through the cache,
 * and the prog_data fields that index memory are checked.  Anything wrong
 * rejects the binary as a whole, and the runtime compiles the shader anew.
 *
 * The runtime serializes a pipeline's shaders at any time after their
 * creation, next to threads that add variants while recording: the walk
 * collects them under the cache lock, and a published variant is constant
 * and lives as long as the shader.
 * ------------------------------------------------------------------------ */

struct shader_blob_header {
   uint32_t size;
   uint8_t blake3[BLAKE3_KEY_LEN];
};
static_assert(sizeof(struct shader_blob_header) == 4 + BLAKE3_KEY_LEN,
              "no padding");

static uint32_t
stage_key_size(mesa_shader_stage stage)
{
   return stage == MESA_SHADER_VERTEX ? sizeof(struct g4vk_vs_key) :
                                        sizeof(struct g4vk_fs_key);
}

static uint32_t
stage_prog_data_size(mesa_shader_stage stage)
{
   return stage == MESA_SHADER_VERTEX ? sizeof(struct elk_vs_prog_data) :
                                        sizeof(struct elk_fs_prog_data);
}

union stage_prog_data {
   struct elk_stage_prog_data base;
   struct elk_vs_prog_data vs;
   struct elk_fs_prog_data fs;
};

static int
variant_key_cmp(const void *a, const void *b)
{
   const struct g4vk_variant *x = *(const struct g4vk_variant *const *)a;
   const struct g4vk_variant *y = *(const struct g4vk_variant *const *)b;
   const uint32_t *kx = x->key, *ky = y->key;
   assert(kx[0] == ky[0]);   /* one stage */
   return memcmp(kx + 1, ky + 1, kx[0]);
}

static bool
serialize_variants(struct g4vk_shader *shader, struct blob *blob)
{
   const mesa_shader_stage stage = shader->nir->info.stage;
   struct g4vk_variant_cache *cache = &shader->variants;

   simple_mtx_lock(&cache->lock);
   const uint32_t max = _mesa_hash_table_num_entries(cache->table);
   struct g4vk_variant **list = malloc(MAX2(max, 1) * sizeof(*list));
   uint32_t count = 0;
   if (list != NULL) {
      hash_table_foreach(cache->table, entry)
         list[count++] = entry->data;
   }
   simple_mtx_unlock(&cache->lock);
   if (list == NULL)
      return false;

   /* The table's order depends on its history. */
   qsort(list, count, sizeof(*list), variant_key_cmp);

   blob_write_uint32(blob, count);
   for (uint32_t i = 0; i < count; i++) {
      const struct g4vk_variant *v = list[i];
      union stage_prog_data pd;
      memcpy(&pd, v->prog_data, stage_prog_data_size(stage));
      pd.base.param = NULL;
      pd.base.relocs = NULL;

      blob_write_uint32(blob, v->program_size);
      blob_write_bytes(blob, (const uint32_t *)v->key + 2,
                       stage_key_size(stage));
      blob_write_bytes(blob, &pd, stage_prog_data_size(stage));
      blob_write_bytes(blob, v->param, pd.base.nr_params * sizeof(uint32_t));
      /* A read of write-combined memory: slow, but a kernel is a few KiB
       * and this is not a draw path; no second copy is kept for it.
       */
      blob_write_bytes(blob, (const char *)v->bo->map + v->offset,
                       v->program_size);
   }
   free(list);
   return true;
}

static bool
g4vk_shader_serialize(struct vk_device *vk_device,
                      const struct vk_shader *vk_shader, struct blob *blob)
{
   /* Not const: the variant cache's lock and the remembered size. */
   struct g4vk_shader *shader =
      container_of((struct vk_shader *)vk_shader, struct g4vk_shader, vk);

   blob_write_uint32(blob, shader->nir->info.stage);
   const intptr_t header_offset =
      blob_reserve_bytes(blob, sizeof(struct shader_blob_header));
   const size_t start = blob->size;

   blob_write_bytes(blob, &shader->bind, sizeof(shader->bind));
   nir_serialize(blob, shader->nir, false);
   const bool ok = serialize_variants(shader, blob);

   if (!ok || blob->out_of_memory || blob->size - start > UINT32_MAX) {
      /* A variant added while the runtime was storing an older size leaves
       * that size behind; the next size query measures again.
       */
      p_atomic_set(&shader->vk.pipeline.cache_obj.data_size, 0);
      return false;
   }

   if (blob->data != NULL) {   /* NULL: only the size is wanted */
      struct shader_blob_header header = {
         .size = blob->size - start,
      };
      _mesa_blake3_compute(blob->data + start, header.size, header.blake3);
      blob_overwrite_bytes(blob, header_offset, &header, sizeof(header));
   }
   return true;
}

/* The fields of a stored prog_data that the draw code sizes or indexes memory
 * with agree with the kernel, the key's UBO push mask and the shader.
 */
static bool
stored_prog_data_valid(const struct g4vk_shader *shader,
                       const union stage_prog_data *pd, uint8_t ubo_push,
                       uint32_t program_size)
{
   const struct elk_stage_prog_data *base = &pd->base;
   const mesa_shader_stage stage = shader->nir->info.stage;

   if (base->program_size != program_size || base->num_relocs != 0 ||
       base->total_scratch > 2u << 20)
      return false;

   /* CURBE: the parameters, then the ranges (elk's limit is 32 registers). */
   if (base->curb_read_length > 32 ||
       base->nr_params > 8 * base->curb_read_length)
      return false;
   struct elk_stage_prog_data want = { 0 };
   set_ubo_ranges(&want, shader, ubo_push);
   uint32_t regs = DIV_ROUND_UP(base->nr_params, 8);
   for (uint32_t i = 0; i < ARRAY_SIZE(base->ubo_ranges); i++) {
      const struct elk_ubo_range *r = &base->ubo_ranges[i];
      if (r->length == 0)
         continue;
      /* elk only shortens them. */
      if (r->block != want.ubo_ranges[i].block ||
          r->start != want.ubo_ranges[i].start ||
          r->length > want.ubo_ranges[i].length)
         return false;
      regs += r->length;
   }
   if (regs > base->curb_read_length)
      return false;

   if (stage == MESA_SHADER_VERTEX) {
      const struct intel_vue_map *map = &pd->vs.base.vue_map;
      return map->num_slots >= 0 &&
             map->num_slots <= (int)ARRAY_SIZE(map->slot_to_varying);
   }
   return pd->fs.prog_offset_16 < program_size &&
          pd->fs.prog_offset_32 < program_size &&
          pd->fs.urb_setup_attribs_count <=
             ARRAY_SIZE(pd->fs.urb_setup_attribs);
}

/* The checks variant_build() made before the kernel was stored, and that the
 * kernel ends with an instruction (they read whole ones).
 */
static bool
stored_kernel_valid(const uint32_t *code, uint32_t size)
{
   uint32_t end = 0;
   while (end + 8 <= size)
      end += (code[end / 4] & (1u << 29)) ? 8 : 16;
   if (size == 0 || end != size)
      return false;

   int depths[2];
   char msg[128];
   return mask_stack_overflow(code, size, depths) == NULL &&
          ((g4vk_debug & G4VK_DEBUG_XBIGKERNEL) ||
           jump_mismatch(code, size, msg, sizeof(msg)) == NULL);
}

/* Reads one stored variant into @shader's cache.  False: the data is wrong.
 * A variant that cannot be allocated is left out, to be compiled when it is
 * needed.
 */
static bool
restore_variant(struct g4vk_device *device, struct g4vk_shader *shader,
                struct blob_reader *blob)
{
   const mesa_shader_stage stage = shader->nir->info.stage;
   const enum variant_kind kind =
      stage == MESA_SHADER_VERTEX ? VARIANT_VS : VARIANT_FS;
   const uint32_t key_size = stage_key_size(stage);
   const uint32_t program_size = blob_read_uint32(blob);

   union {
      struct g4vk_vs_key vs;
      struct g4vk_fs_key fs;
      uint8_t bytes[1];
   } stored_key;
   union stage_prog_data pd;
   blob_copy_bytes(blob, &stored_key, key_size);
   blob_copy_bytes(blob, &pd, stage_prog_data_size(stage));
   if (blob->overrun)
      return false;

   const uint8_t ubo_push = kind == VARIANT_VS ? stored_key.vs.ubo_push :
                                                 stored_key.fs.ubo_push;
   if (!stored_prog_data_valid(shader, &pd, ubo_push, program_size))
      return false;
   const void *param =
      blob_read_bytes(blob, pd.base.nr_params * sizeof(uint32_t));
   const void *program = blob_read_bytes(blob, program_size);
   if (blob->overrun || !stored_kernel_valid(program, program_size))
      return false;
   pd.base.param = (uint32_t *)param;   /* copied by variant_new() */
   pd.base.relocs = NULL;

   const uint32_t key_bytes = 2 * sizeof(uint32_t) + key_size;
   uint32_t *key = alloca(key_bytes);
   key[0] = sizeof(uint32_t) + key_size;
   key[1] = kind;
   memcpy(key + 2, &stored_key, key_size);

   struct g4vk_variant_cache *cache = &shader->variants;
   simple_mtx_lock(&cache->lock);
   const bool duplicate = _mesa_hash_table_search(cache->table, key) != NULL;
   simple_mtx_unlock(&cache->lock);
   if (duplicate)
      return false;

   struct g4vk_variant *v =
      variant_new(device, kind, key, key_bytes, program, program_size, &pd,
                  stage_prog_data_size(stage));
   if (v == NULL)
      return true;
   simple_mtx_lock(&cache->lock);
   const bool published = variant_publish(cache, shader, v);
   simple_mtx_unlock(&cache->lock);
   if (published)
      g4vk_stat_dev(device, variant_restores, 1);
   else
      variant_free(device, v);
   return true;
}

static VkResult
g4vk_shader_get_executable_properties(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t *executable_count, VkPipelineExecutablePropertiesKHR *properties)
{
   /* VK_KHR_pipeline_executable_properties is not exposed. */
   *executable_count = 0;
   return VK_SUCCESS;
}

static VkResult
g4vk_shader_get_executable_statistics(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t executable_index, uint32_t *statistic_count,
   VkPipelineExecutableStatisticKHR *statistics)
{
   *statistic_count = 0;
   return VK_SUCCESS;
}

static VkResult
g4vk_shader_get_executable_internal_representations(
   struct vk_device *device, const struct vk_shader *shader,
   uint32_t executable_index, uint32_t *internal_representation_count,
   VkPipelineExecutableInternalRepresentationKHR *internal_representations)
{
   *internal_representation_count = 0;
   return VK_SUCCESS;
}

static const struct vk_shader_ops g4vk_shader_ops = {
   .destroy = g4vk_shader_destroy,
   .serialize = g4vk_shader_serialize,
   .get_executable_properties = g4vk_shader_get_executable_properties,
   .get_executable_statistics = g4vk_shader_get_executable_statistics,
   .get_executable_internal_representations =
      g4vk_shader_get_executable_internal_representations,
};

/* Takes ownership of @nir (freed on failure too). */
static VkResult
shader_create(struct g4vk_device *device, nir_shader *nir,
              const struct g4vk_bind_map *bind,
              const VkAllocationCallbacks *pAllocator,
              struct g4vk_shader **out)
{
   struct g4vk_shader *shader =
      vk_shader_zalloc(&device->vk, &g4vk_shader_ops, nir->info.stage,
                       pAllocator, sizeof(*shader));
   if (shader == NULL) {
      ralloc_free(nir);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (!variant_cache_init(&shader->variants)) {
      ralloc_free(nir);
      vk_shader_free(&device->vk, pAllocator, &shader->vk);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   shader->serial = p_atomic_inc_return(&device->object_serial);

   /* Draw-time keys read nir->info (outputs_written, uses_discard); the
    * lowering in preprocess and nir_builder shaders leave it stale or empty.
    */
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   ralloc_steal(NULL, nir);
   shader->nir = nir;
   shader->bind = *bind;
   /* Varying linking (g4vk_nir_lower.c): the outputs an FS may read flat. */
   shader->vs_convergent = g4vk_nir_vs_convergent_outputs(nir);
   /* UBO range push (genX_draw.c "UBO range push"): the VS may push 16
    * registers of UBO data (elk's limit is 32 with the uniforms), the FS 8
    * (elk's is 16; every FS thread receives them in its payload).
    */
   shader->ubo_cand_count =
      g4vk_nir_ubo_push_candidates(nir, bind,
                                   nir->info.stage == MESA_SHADER_VERTEX ?
                                   G4VK_UBO_PUSH_VS_REGS : G4VK_UBO_PUSH_FS_REGS,
                                   shader->ubo_cand);
   *out = shader;
   return VK_SUCCESS;
}

/* What the driver implements, checked on the lowered NIR.  Returns NULL if
 * @nir only uses that, else a description of the first thing it does not.
 */
static const char *
shader_unsupported(const nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_VERTEX &&
       nir->info.stage != MESA_SHADER_FRAGMENT)
      return "shader stages other than vertex and fragment";

   nir_foreach_variable_with_modes(var, nir,
                                   nir_var_image | nir_var_mem_ssbo |
                                   nir_var_mem_global | nir_var_mem_shared)
      return "storage buffers/images the driver does not lower, or memory access";

   /* gl_ClipDistance from the VS: the VS writes the outcodes into the VUE
    * header and the CLIP kernel reads the distances from the VUE
    * (elk_vec4_visitor emit_psiz_and_flags, elk_clip_tri load_clip_distance).
    * No cull distances.
    */
   if (nir->info.cull_distance_array_size)
      return "cull distances";
   /* (FS gl_ClipDistance inputs: the VUE slots, interpolated by SF.) */

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_vulkan_resource_index:
            case nir_intrinsic_load_vulkan_descriptor:
            case nir_intrinsic_load_push_constant:
            case nir_intrinsic_load_ssbo:
            case nir_intrinsic_store_ssbo:
            case nir_intrinsic_get_ssbo_size:
            case nir_intrinsic_load_global:
            case nir_intrinsic_store_global:
               return "descriptors the driver does not lower";
            default:
               break;
            }
         }
      }
   }

   return NULL;
}

static VkResult
compile_one(struct g4vk_device *device, struct vk_shader_compile_info *info,
            const struct vk_graphics_pipeline_state *state,
            const VkAllocationCallbacks *pAllocator, struct vk_shader **out)
{
   nir_shader *nir = info->nir;

   if (info->stage == MESA_SHADER_COMPUTE)
      return g4vk_cs_compile(device, info, pAllocator, out);

   struct g4vk_bind_map bind;
   const char *unsupported = NULL;
   if (nir->info.stage == MESA_SHADER_VERTEX ||
       nir->info.stage == MESA_SHADER_FRAGMENT)
      unsupported = g4vk_nir_lower_descriptors(nir, info, &bind);
   /* Sample shading only moves gl_FragCoord to the sample position: every
    * sample is shaded anyway (g4vk_nir_msaa.c).
    */
   if (unsupported == NULL && nir->info.stage == MESA_SHADER_FRAGMENT &&
       state != NULL && state->ms != NULL &&
       state->ms->sample_shading_enable)
      bind.flags |= G4VK_SHADER_SAMPLE_SHADING;
   if (unsupported == NULL)
      unsupported = shader_unsupported(nir);
   if (unsupported != NULL) {
      ralloc_free(nir);
      return g4vk_loud_errorf(device, VK_ERROR_FEATURE_NOT_PRESENT,
                              "%s shader uses %s, not implemented yet",
                              mesa_shader_stage_name(info->stage),
                              unsupported);
   }

   struct g4vk_shader *shader;
   VkResult result = shader_create(device, nir, &bind, pAllocator, &shader);
   if (result != VK_SUCCESS)
      return result;

   *out = &shader->vk;
   return VK_SUCCESS;
}

static VkResult
prebuild_failed(struct g4vk_device *device, const char *stage)
{
   return g4vk_loud_errorf(device, VK_ERROR_FEATURE_NOT_PRESENT,
                           "the %s shader does not compile for Gen4.5 (see "
                           "the elk message above)", stage);
}

/* Compiles the programs the draws of a new pipeline of @vs and @fs (NULL:
 * none) will need, so that the first draw does not, and so that a shader
 * elk cannot compile fails the pipeline creation: one FS variant, one VS
 * variant (two if it has UBO ranges to push) and the CLIP and SF kernels,
 * for the inputs predicted from @state (g4vk_prog_key.c "Prediction").
 *
 * A failure rejects the pipeline only if it does not come from a guess: a
 * VS or FS that fails is compiled again for the same pipeline state without
 * the assumed descriptor state, and only if that fails too no draw can be
 * expected to work.  A CLIP or SF kernel that does not compile is left to
 * the draw, which refuses it, as before.
 */
static VkResult
prebuild_programs(struct g4vk_device *device, struct g4vk_shader *vs,
                  struct g4vk_shader *fs,
                  const struct vk_graphics_pipeline_state *state,
                  const struct vk_shader_compile_info *info)
{
   /* Without a fragment shader the draws use the empty one.  (@fs is also
    * NULL when the FS is compiled apart from the VS.)
    */
   struct g4vk_shader *draw_fs = fs;
   if (fs == NULL && state != NULL &&
       !(state->shader_stages & VK_SHADER_STAGE_FRAGMENT_BIT))
      draw_fs = device->empty_fs;

   struct g4vk_prog_inputs in;
   struct g4vk_prog_typical_samplers typical;
   if (draw_fs != NULL &&
       g4vk_prog_predict_inputs(vs, draw_fs, state, info->set_layout_count,
                                info->set_layouts, &in, &typical)) {
      struct draw_programs p;
      enum g4vk_prog_result result =
         g4vk_prog_build(device, vs, draw_fs, &in, &p);
      if (result == G4VK_PROG_NO_VS || result == G4VK_PROG_NO_FS) {
         g4vk_prog_inputs_drop_descriptors(&in);
         result = g4vk_prog_build(device, vs, draw_fs, &in, &p);
      }
      if (result == G4VK_PROG_NO_VS)
         return prebuild_failed(device, "vertex");
      if (result == G4VK_PROG_NO_FS)
         return prebuild_failed(device, "fragment");
      /* Small draws may pull (genX_draw.c "Adaptive UBO push"), the first
       * one already if it also sets push constants: that VS too.  (Not the
       * FS, whose variants take most of the compile time.)
       */
      if (in.sig.ubo_push[G4VK_PROG_VS] != 0) {
         in.sig.ubo_push[G4VK_PROG_VS] = 0;
         struct g4vk_vs_key key;
         g4vk_prog_vs_key(&in, &key);
         (void)g4vk_shader_get_vs(device, vs, &key);
      }
      return VK_SUCCESS;
   }

   /* Nothing to predict from: the VS alone, with the default key and, if
    * the FS is known, the outputs it does not read left out (varying
    * linking) and every UBO range pushed.
    */
   struct g4vk_vs_key key;
   memset(&key, 0, sizeof(key));
   if (g4vk_shader_get_vs(device, vs, &key) == NULL)
      return prebuild_failed(device, "vertex");
   if (fs != NULL && !(g4vk_debug & G4VK_DEBUG_NOVARYLINK)) {
      const uint64_t generic = ~BITFIELD64_MASK(VARYING_SLOT_VAR0);
      key.drop_outputs = vs->nir->info.outputs_written & generic &
                         ~fs->nir->info.inputs_read;
      if (!(g4vk_debug & G4VK_DEBUG_NOUBOPUSH))
         key.ubo_push = BITFIELD_MASK(vs->ubo_cand_count);
      if (key.drop_outputs != 0 || key.ubo_push != 0)
         (void)g4vk_shader_get_vs(device, vs, &key);
   }
   return VK_SUCCESS;
}

static VkResult
g4vk_compile_shaders(struct vk_device *vk_device, uint32_t shader_count,
                     struct vk_shader_compile_info *infos,
                     const struct vk_graphics_pipeline_state *state,
                     const struct vk_features *enabled_features,
                     const VkAllocationCallbacks *pAllocator,
                     struct vk_shader **shaders_out)
{
   struct g4vk_device *device =
      container_of(vk_device, struct g4vk_device, vk);
   VkResult result = VK_SUCCESS;
   uint32_t i;

   for (i = 0; i < shader_count; i++) {
      result = compile_one(device, &infos[i], state, pAllocator,
                           &shaders_out[i]);
      if (result != VK_SUCCESS) {
         /* (compile_one consumed the NIR of @i.) */
         for (uint32_t j = i + 1; j < shader_count; j++)
            ralloc_free(infos[j].nir);
         break;
      }
   }

   if (result == VK_SUCCESS) {
      struct g4vk_shader *vs = NULL, *fs = NULL;
      const struct vk_shader_compile_info *vs_info = NULL;
      for (uint32_t j = 0; j < shader_count; j++) {
         if (infos[j].stage == MESA_SHADER_VERTEX) {
            vs = container_of(shaders_out[j], struct g4vk_shader, vk);
            vs_info = &infos[j];
         } else if (infos[j].stage == MESA_SHADER_FRAGMENT) {
            fs = container_of(shaders_out[j], struct g4vk_shader, vk);
         }
      }
      if (vs != NULL) {
         const uint64_t compiles = g4vk_stat_dev_read(device, variant_compiles);
         result = prebuild_programs(device, vs, fs, state, vs_info);
         g4vk_stat_dev(device, pipeline_compiles,
                       g4vk_stat_dev_read(device, variant_compiles) - compiles);
      }
   }

   if (result != VK_SUCCESS) {
      for (uint32_t j = 0; j < i; j++)
         vk_shader_destroy(vk_device, shaders_out[j], pAllocator);
      for (uint32_t j = 0; j < shader_count; j++)
         shaders_out[j] = NULL;
   }
   return result;
}

static VkResult
g4vk_deserialize_shader(struct vk_device *vk_device, struct blob_reader *blob,
                        uint32_t binary_version,
                        const VkAllocationCallbacks *pAllocator,
                        struct vk_shader **shader_out)
{
   struct g4vk_device *device =
      container_of(vk_device, struct g4vk_device, vk);
   const mesa_shader_stage stage = blob_read_uint32(blob);
   if (!blob->overrun && stage == MESA_SHADER_COMPUTE)
      return g4vk_cs_deserialize(device, blob, pAllocator, shader_out);
   if (blob->overrun ||
       (stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT))
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   struct shader_blob_header header;
   blob_copy_bytes(blob, &header, sizeof(header));
   if (blob->overrun || header.size != blob->end - blob->current)
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blake3_hash hash;
   _mesa_blake3_compute(blob->current, header.size, hash);
   if (memcmp(hash, header.blake3, sizeof(hash)) != 0)
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   struct g4vk_bind_map bind;
   blob_copy_bytes(blob, &bind, sizeof(bind));
   if (blob->overrun ||
       bind.surface_start > G4VK_MAX_STAGE_SURFACES ||
       bind.surface_count > G4VK_MAX_STAGE_SURFACES - bind.surface_start ||
       bind.sampler_count > G4VK_MAX_STAGE_SAMPLERS)
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   nir_shader *nir =
      nir_deserialize(NULL, device->physical->compiler->nir_options[stage],
                      blob);
   if (nir == NULL || blob->overrun || nir->info.stage != stage) {
      ralloc_free(nir);
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }

   struct g4vk_shader *shader;
   VkResult result = shader_create(device, nir, &bind, pAllocator, &shader);
   if (result != VK_SUCCESS)
      return result;

   const uint32_t variant_count = blob_read_uint32(blob);
   bool valid = !blob->overrun;
   for (uint32_t i = 0; valid && i < variant_count; i++)
      valid = restore_variant(device, shader, blob);
   if (!valid || blob->overrun || blob->current != blob->end) {
      vk_shader_destroy(&device->vk, &shader->vk, pAllocator);
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }

   *shader_out = &shader->vk;
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * vk_device_shader_ops
 * ------------------------------------------------------------------------ */

static const struct nir_shader_compiler_options *
g4vk_get_nir_options(struct vk_physical_device *vk_pdevice,
                     mesa_shader_stage stage,
                     const struct vk_pipeline_robustness_state *rs)
{
   struct g4vk_physical_device *pdevice =
      container_of(vk_pdevice, struct g4vk_physical_device, vk);
   if (stage == MESA_SHADER_COMPUTE) {
      /* If the llvmpipe screen cannot be created, spirv_to_nir still needs
       * options (it dereferences them); elk's are used and
       * g4vk_cs_compile refuses the shader.
       */
      const struct nir_shader_compiler_options *cs_options =
         g4vk_cs_nir_options(pdevice);
      return cs_options != NULL ? cs_options
                                : pdevice->compiler->nir_options[stage];
   }
   return pdevice->compiler->nir_options[stage];
}

static struct spirv_to_nir_options
g4vk_get_spirv_options(struct vk_physical_device *vk_pdevice,
                       mesa_shader_stage stage,
                       const struct vk_pipeline_robustness_state *rs)
{
   if (stage == MESA_SHADER_COMPUTE)
      return g4vk_cs_spirv_options();
   /* As hasvk; descriptors are lowered in g4vk_nir_lower.c. */
   return (struct spirv_to_nir_options) {
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_logical,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 16,
      .min_ssbo_alignment = 4,
   };
}

/* nir_lower_wpos_center() adds load_sample_pos_or_center, which elk only
 * implements for Gen6+ (emit_samplepos_setup).  Only single-sampled
 * rendering exists (no sample shading), so it is the pixel centre.
 */
static bool
lower_sample_pos_or_center(nir_builder *b, nir_intrinsic_instr *intr,
                           void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_sample_pos_or_center)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_vec2(b, 0.5f, 0.5f));
   return true;
}

/* State-independent lowering, as hasvk's anv_shader_stage_to_nir() and
 * anv_pipeline_lower_nir() do for the parts that apply.
 */
static void
g4vk_preprocess_nir(struct vk_physical_device *vk_pdevice, nir_shader *nir,
                    const struct vk_pipeline_robustness_state *rs)
{
   struct g4vk_physical_device *pdevice =
      container_of(vk_pdevice, struct g4vk_physical_device, vk);

   if (nir->info.stage == MESA_SHADER_COMPUTE) {
      g4vk_cs_preprocess_nir(nir);
      return;
   }

   /* The advertised subgroupSize describes the CPU compute path
    * (g4vk_compute.c); subgroup operations are not supported in VS/FS
    * (subgroupSupportedStages), and elk only accepts API subgroup sizes of
    * 8 to 32.  Leave the size to the compiler.
    */
   if (nir->info.stage == MESA_SHADER_VERTEX ||
       nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir->info.api_subgroup_size = 0;
      nir->info.api_subgroup_size_draw_uniform = false;
   }

   /* OpKill / OpTerminateInvocation end the invocation.  elk's Gen4
    * discard only clears the pixel's bit in the dispatch mask and leaves
    * the channel executing; its HALT jumps only when a whole subspan is
    * dead (any4h).  So `while (true) { discard; }` in a subspan that also
    * holds a live or returned pixel loops forever: measured, a GPU hang
    * (dEQP-VK.graphicsfuzz.while-inside-switch, twice).  terminate becomes
    * demote plus a return, which nir_lower_returns turns into structured
    * exits (loop breaks) that disable the channel.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool terminates = false;
      NIR_PASS(terminates, nir, nir_lower_terminate_to_demote);
      if (terminates) {
         NIR_PASS(_, nir, nir_lower_halt_to_return);
         NIR_PASS(_, nir, nir_lower_returns);
      }
      bool deferred = false;
      NIR_PASS(deferred, nir, g4vk_nir_defer_loop_demotes);
      if (deferred)
         NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   }

   /* EarlyFragmentTests: the depth test uses the interpolated depth and
    * gl_FragDepth writes have no effect (SPIR-V, Vulkan "Early Fragment
    * Test Mode"); as a computed depth the hardware would test with it
    * (dEQP-VK.spirv_assembly.instruction.graphics.early_fragment.*).
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT &&
       nir->info.fs.early_fragment_tests) {
      bool dropped = false;
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.location == FRAG_RESULT_DEPTH) {
            var->data.mode = nir_var_shader_temp;
            dropped = true;
         }
      }
      if (dropped) {
         nir_fixup_deref_modes(nir);
         nir->info.outputs_written &= ~BITFIELD64_BIT(FRAG_RESULT_DEPTH);
         NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      }
   }

   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
            nir_shader_get_entrypoint(nir), nir_var_shader_out);

   const struct nir_lower_sysvals_to_varyings_options sysvals_to_varyings = {
      .point_coord = true,
      .primitive_id = nir->info.stage == MESA_SHADER_FRAGMENT,
   };
   NIR_PASS(_, nir, nir_lower_sysvals_to_varyings, &sysvals_to_varyings);

   const nir_opt_access_options opt_access_options = {
      .is_vulkan = true,
   };
   NIR_PASS(_, nir, nir_opt_access, &opt_access_options);

   /* Gen4 sample_d takes u, v and two gradients (mlen 7) or u, v, r and
    * three (mlen 10); the array index of a 1D/2D array is a coordinate
    * without a gradient, which elk sends as mlen 8 and asserts on
    * (elk_fs_generator.cpp generate_tex, measured with
    * dEQP-VK.glsl.texture_functions.texturegradoffset.*sampler2darray*).
    * Array gradients become an explicit LOD.
    */
   const nir_lower_tex_options txd_opts = {
      .lower_txd_array = true,
   };
   NIR_PASS(_, nir, nir_lower_tex, &txd_opts);

   /* OpBitCount: elk emits CBIT, which Gen4 lacks (the generator asserts
    * ver >= 7; GL never exposes bitCount on Gen4-6).  The options ask for
    * the shift-and-add lowering (g4vk_physical_device_init_compiler), and
    * elk itself never runs nir_lower_alu.
    */
   NIR_PASS(_, nir, nir_lower_alu);
   NIR_PASS(_, nir, g4vk_nir_lower_half_floats);
   /* Integer division and modulo become ALU code (nir_lower_idiv), and
    * pow becomes exp2/log2 (lower_fpow, set with the compiler options),
    * instead of elk's Gen4
    * two-operand math-box sends (INT_QUOTIENT/INT_REMAINDER, POW):
    * elk_gfx4_math selects SCALAR data mode when the first operand is
    * uniform, and the per-channel second operand then yields one channel's
    * result for every channel.  Measured on the GM45: every odd-x pixel
    * holds its even-x neighbour's result (hand test with a push-constant
    * first operand; `value % pushC.bufferSize` in
    * dEQP-VK.memory.pipeline_barrier.graphics.host_write_*.*).
    * G4VK_DEBUG=noidivlower skips it (experiment switch, g4vk_stats.h).
    */
   if (likely(!(g4vk_debug & G4VK_DEBUG_NOIDIVLOWER))) {
      const nir_lower_idiv_options idiv_opts = { 0 };
      NIR_PASS(_, nir, nir_lower_idiv, &idiv_opts);
   }

   /* Vulkan uses the separate-shader linking model. */
   nir->info.separate_shader = true;

   const struct elk_nir_compiler_opts opts = { 0 };
   elk_preprocess_nir(pdevice->compiler, nir, &opts);

   /* Vulkan: FragCoord is the pixel centre; elk's Gen4 payload gives the
    * pixel's integer corner (elk_nir_lower_frag_coord).  After
    * elk_preprocess_nir, whose nir_lower_system_values turns the FragCoord
    * variable into the load_frag_coord this pass looks for (before it, the
    * pass found nothing: measured, gl_FragCoord.xy read x.0).
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, nir, nir_lower_wpos_center);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_sample_pos_or_center,
               nir_metadata_control_flow, NULL);
   }
}

static void
g4vk_hash_state(struct vk_physical_device *device,
                const struct vk_graphics_pipeline_state *state,
                const struct vk_features *enabled_features,
                VkShaderStageFlags stages, blake3_hash blake3_out)
{
   /* The shaders compile() makes depend only on the FS's sample shading
    * enable (a bind-map flag); everything else state-dependent is in the
    * variant keys.  The state also picks the variants compiled ahead
    * (prebuild_programs), but not hashed: pipelines that differ only there
    * share their shaders, and the variants the later ones need are compiled
    * at their first draw.
    */
   const bool sample_shading = (stages & VK_SHADER_STAGE_FRAGMENT_BIT) &&
                               state != NULL && state->ms != NULL &&
                               state->ms->sample_shading_enable;
   memset(blake3_out, 0, sizeof(blake3_hash));
   blake3_out[0] = sample_shading;
}

static void
g4vk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd, uint32_t stage_count,
                      const mesa_shader_stage *stages,
                      struct vk_shader **const shaders)
{
   struct g4vk_cmd_buffer *cmd =
      container_of(vk_cmd, struct g4vk_cmd_buffer, vk);

   for (uint32_t i = 0; i < stage_count; i++) {
      struct g4vk_shader *shader = shaders[i] == NULL ? NULL :
         container_of(shaders[i], struct g4vk_shader, vk);

      /* Binding the shaders in force again (the same pipeline, or one with
       * the same shader objects) changes nothing for the draws.
       */
      switch (stages[i]) {
      case MESA_SHADER_VERTEX:
         if (cmd->state.vs != shader) {
            cmd->state.vs = shader;
            cmd->state.dirty |= G4VK_DIRTY_SHADERS;
         }
         break;
      case MESA_SHADER_FRAGMENT:
         if (cmd->state.fs != shader) {
            cmd->state.fs = shader;
            cmd->state.dirty |= G4VK_DIRTY_SHADERS;
         }
         break;
      case MESA_SHADER_COMPUTE:
         cmd->state.cs = shaders[i] == NULL ? NULL :
            container_of(shaders[i], struct g4vk_cs_shader, vk);
         break;
      default:
         /* compile() never creates other stages. */
         assert(shader == NULL);
         break;
      }
   }
}

/* ------------------------------------------------------------------------
 * Pipeline binds: the pipeline's static state into the command buffer's
 * dynamic state (struct g4vk_dyn_track in g4vk_private.h).
 *
 * vk_dynamic_graphics_state_copy() compares every field the pipeline sets
 * and copies those that differ, setting their dirty bits; the draw path
 * consumes the bits.  Here the same result is reached with less work in
 * two cases, both judged by the dirty bits the runtime sets for every
 * change (the draw path relies on the same):
 * - the pipeline's state is in force: it was applied, and no dirty bit of
 *   what it sets was seen since (applied[].touched): nothing to do;
 * - a pipeline @from is in force and the bind of this pipeline after it was
 *   seen before (delta): the copy of a state that sets only the bits that
 *   changed then, with this pipeline's values.  Valid because the result
 *   of the full copy depends only on the values in force for what this
 *   pipeline sets (a subset of what @from sets), which are @from's.
 * Every other bind is the runtime's copy.  To see a change made after a
 * bind even when its bit was already set, a bind moves the dirty bits out
 * of the runtime's set into state.dyn.pending; g4vk_cmd_dyn_fold() merges
 * them back before the draw path reads them.  G4VK_DEBUG=nodynskip: the
 * runtime's copy at every bind; checkdirty: the runtime's copy into a
 * shadow of the state before every skipped or narrowed bind, compared with
 * the result (abort on a difference).
 * ------------------------------------------------------------------------ */

#define DYN_WORDS BITSET_WORDS(MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX)

static bool
dyn_bits_meet(const BITSET_WORD *a, const BITSET_WORD *b)
{
   for (uint32_t w = 0; w < DYN_WORDS; w++) {
      if (a[w] & b[w])
         return true;
   }
   return false;
}

/* @a is a subset of @b. */
static bool
dyn_bits_within(const BITSET_WORD *a, const BITSET_WORD *b)
{
   for (uint32_t w = 0; w < DYN_WORDS; w++) {
      if (a[w] & ~b[w])
         return false;
   }
   return true;
}

/* checkdirty: a copy of a dynamic state with the storage it points at. */
struct dyn_shadow {
   struct vk_dynamic_graphics_state s;
   struct vk_vertex_input_state vi;
   struct vk_sample_locations_state sl;
};

static void
dyn_shadow_take(struct dyn_shadow *o, const struct vk_dynamic_graphics_state *d)
{
   memcpy(&o->s, d, sizeof(o->s));
   memcpy(&o->vi, d->vi, sizeof(o->vi));
   memcpy(&o->sl, d->ms.sample_locations, sizeof(o->sl));
   o->s.vi = &o->vi;
   o->s.ms.sample_locations = &o->sl;
}

static bool
dyn_shadow_equal(const struct dyn_shadow *a, const struct dyn_shadow *b)
{
   return memcmp(&a->s, &b->s, sizeof(a->s)) == 0 &&
          memcmp(&a->vi, &b->vi, sizeof(a->vi)) == 0 &&
          memcmp(&a->sl, &b->sl, sizeof(a->sl)) == 0;
}

/* checkdirty, after a skipped or narrowed bind of @src: the runtime's copy
 * of @src over @before (the state before the bind, no dirty bits) gives
 * the state in force now, dirty bits included.
 */
static void ATTRIBUTE_NOINLINE
dyn_check(struct g4vk_cmd_buffer *cmd, const struct dyn_shadow *before,
          const struct vk_dynamic_graphics_state *src, const char *what)
{
   struct dyn_shadow *full = malloc(2 * sizeof(*full));
   if (full == NULL)
      return;
   struct dyn_shadow *now = full + 1;
   memcpy(full, before, sizeof(*full));
   full->s.vi = &full->vi;
   full->s.ms.sample_locations = &full->sl;
   vk_dynamic_graphics_state_copy(&full->s, src);
   dyn_shadow_take(now, &cmd->vk.dynamic_graphics_state);
   /* Compare with the storage pointers of one side. */
   now->s.vi = full->s.vi;
   now->s.ms.sample_locations = full->s.ms.sample_locations;
   const bool ok = dyn_shadow_equal(full, now);
   free(full);
   if (!ok) {
      mesa_loge("g4vk: checkdirty: a %s pipeline bind leaves other dynamic "
                "state than the runtime's copy (g4vk_shader.c)", what);
      abort();
   }
}

static void
g4vk_cmd_set_dynamic_graphics_state(struct vk_command_buffer *vk_cmd,
                                    const struct vk_dynamic_graphics_state *src)
{
   struct g4vk_cmd_buffer *cmd =
      container_of(vk_cmd, struct g4vk_cmd_buffer, vk);
   struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   struct g4vk_dyn_track *t = &cmd->state.dyn;
   STATIC_ASSERT(ARRAY_SIZE(dyn->dirty) == DYN_WORDS);

   if (unlikely(g4vk_debug & G4VK_DEBUG_NODYNSKIP)) {
      vk_cmd_set_dynamic_graphics_state(vk_cmd, src);
      g4vk_stat_cmd(cmd, dyn_full, 1);
      return;
   }

   /* The changes since the last bind or draw touch the states in force;
    * then dyn->dirty is empty, and after the copy it holds what this bind
    * changed.
    */
   for (uint32_t w = 0; w < DYN_WORDS; w++) {
      const BITSET_WORD d = dyn->dirty[w];
      for (uint32_t a = 0; a < G4VK_DYN_APPLIED; a++)
         t->applied[a].touched[w] |= d;
      t->pending[w] |= d;
      dyn->dirty[w] = 0;
   }

   const bool check = MESA_DEBUG ||
                      unlikely(g4vk_debug & G4VK_DEBUG_CHECKDIRTY);
   const struct vk_dynamic_graphics_state *from = NULL;
   for (uint32_t a = 0; a < G4VK_DYN_APPLIED; a++) {
      const struct g4vk_dyn_applied *e = &t->applied[a];
      if (e->src == NULL || dyn_bits_meet(e->touched, e->src->set))
         continue;
      if (e->src == src) {
         if (unlikely(check)) {
            struct dyn_shadow *before = malloc(sizeof(*before));
            if (before != NULL) {
               dyn_shadow_take(before, dyn);
               dyn_check(cmd, before, src, "skipped");
               free(before);
            }
         }
         g4vk_stat_cmd(cmd, dyn_skip, 1);
         return;
      }
      if (from == NULL)
         from = e->src;
   }

   struct g4vk_dyn_delta *delta = NULL, *victim = &t->delta[0];
   if (from != NULL) {
      for (uint32_t i = 0; i < G4VK_DYN_DELTAS; i++) {
         struct g4vk_dyn_delta *d = &t->delta[i];
         if (d->from == from && d->to == src) {
            delta = d;
            break;
         }
         if (victim->from != NULL && (d->from == NULL || d->lru < victim->lru))
            victim = d;
      }
   }

   if (delta != NULL) {
      struct dyn_shadow *before = NULL;
      if (unlikely(check)) {
         before = malloc(sizeof(*before));
         if (before != NULL)
            dyn_shadow_take(before, dyn);
      }
      vk_dynamic_graphics_state_copy(dyn, &delta->d);
      delta->lru = ++t->clock;
      g4vk_stat_cmd(cmd, dyn_delta, 1);
      if (before != NULL) {
         dyn_check(cmd, before, src, "narrowed");
         free(before);
      }
   } else {
      vk_dynamic_graphics_state_copy(dyn, src);
      g4vk_stat_cmd(cmd, dyn_full, 1);
      /* Remember the change from @from to @src. */
      if (from != NULL && dyn_bits_within(src->set, from->set)) {
         victim->from = from;
         victim->to = src;
         victim->lru = ++t->clock;
         memcpy(&victim->d, src, sizeof(victim->d));
         memcpy(victim->d.set, dyn->dirty, sizeof(victim->d.set));
         BITSET_ZERO(victim->d.dirty);
         /* The copy reads these with their counts (it asserts that they
          * come together); a count copied again is unchanged.
          */
         static const struct {
            uint16_t bit, needs;
         } deps[] = {
            { MESA_VK_DYNAMIC_VI_BINDING_STRIDES,
              MESA_VK_DYNAMIC_VI_BINDINGS_VALID },
            { MESA_VK_DYNAMIC_VP_VIEWPORTS, MESA_VK_DYNAMIC_VP_VIEWPORT_COUNT },
            { MESA_VK_DYNAMIC_VP_SCISSORS, MESA_VK_DYNAMIC_VP_SCISSOR_COUNT },
         };
         for (uint32_t i = 0; i < ARRAY_SIZE(deps); i++) {
            if (BITSET_TEST(victim->d.set, deps[i].bit))
               BITSET_SET(victim->d.set, deps[i].needs);
         }
      }
   }

   /* What this bind changed touches the other state in force; @src is in
    * force, the most recent.
    */
   if (t->applied[0].src != src)
      t->applied[1] = t->applied[0];
   t->applied[0].src = src;
   BITSET_ZERO(t->applied[0].touched);
   for (uint32_t w = 0; w < DYN_WORDS; w++) {
      t->applied[1].touched[w] |= dyn->dirty[w];
      t->pending[w] |= dyn->dirty[w];
      dyn->dirty[w] = 0;
   }
}

const struct vk_device_shader_ops g4vk_device_shader_ops = {
   .get_nir_options = g4vk_get_nir_options,
   .get_spirv_options = g4vk_get_spirv_options,
   .preprocess_nir = g4vk_preprocess_nir,
   .hash_state = g4vk_hash_state,
   .compile = g4vk_compile_shaders,
   .deserialize = g4vk_deserialize_shader,
   .cmd_bind_shaders = g4vk_cmd_bind_shaders,
   .cmd_set_dynamic_graphics_state = g4vk_cmd_set_dynamic_graphics_state,
};

/* ------------------------------------------------------------------------
 * Internal shaders for clears: the VS passes the position through, the FS
 * writes push-constant dwords 0-3 to render target 0 (CURBE MOVs, no
 * conversion: the same shader clears float and integer formats).
 * ------------------------------------------------------------------------ */

static VkResult
create_internal_shader(struct g4vk_device *device, nir_shader *nir,
                       uint32_t push_size, struct g4vk_shader **out)
{
   g4vk_preprocess_nir(&device->physical->vk, nir, &vk_robustness_disabled);
   nir->num_uniforms = push_size;
   struct g4vk_bind_map bind = {
      .surface_start = nir->info.stage == MESA_SHADER_FRAGMENT ? 1 : 0,
      .view_index_offset = UINT32_MAX,
   };
   return shader_create(device, nir, &bind, NULL, out);
}

/* The depth/stencil copy fragment shaders (see g4vk_device::copy). */
enum copy_fs_kind {
   COPY_FS_READ,
   COPY_FS_DEPTH,
   COPY_FS_STENCIL,
};

/* device->copy.resolve_fs. */
static VkResult
create_resolve_shader(struct g4vk_device *device, struct g4vk_shader **out)
{
   const struct elk_compiler *compiler = device->physical->compiler;
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, compiler->nir_options[MESA_SHADER_FRAGMENT],
      "g4vk-resolve-fs");

   nir_def *pos = nir_load_frag_coord(&b);
   nir_def *push = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0),
                                    .base = 0, .range = 16);
   nir_def *base = nir_ishl_imm(&b,
                                nir_iadd(&b,
                                         nir_f2i32(&b,
                                                   nir_trim_vector(&b, pos, 2)),
                                         nir_trim_vector(&b, push, 2)), 1);
   nir_def *s[4];
   for (uint32_t i = 0; i < 4; i++) {
      nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
      tex->op = nir_texop_txf;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->dest_type = nir_type_uint32;
      tex->coord_components = 2;
      tex->texture_index = 1;
      tex->sampler_index = 0;
      nir_def *coord = nir_iadd(&b, base, nir_imm_ivec2(&b, i & 1, i >> 1));
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      s[i] = &tex->def;
   }
   /* Float/normalized formats: the sampler returns floats. */
   nir_def *avg = nir_fmul_imm(&b, nir_fadd(&b, nir_fadd(&b, s[0], s[1]),
                                            nir_fadd(&b, s[2], s[3])), 0.25f);
   nir_def *v = nir_bcsel(&b, nir_ine_imm(&b, nir_channel(&b, push, 2), 0),
                          s[0], avg);
   nir_variable *color = nir_variable_create(b.shader, nir_var_shader_out,
                                             glsl_uvec4_type(), "out");
   color->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, color, v, 0xf);

   g4vk_preprocess_nir(&device->physical->vk, b.shader,
                       &vk_robustness_disabled);
   b.shader->num_uniforms = 32;
   struct g4vk_bind_map bind = {
      .surface_start = 1,
      .view_index_offset = UINT32_MAX,
      .surface_count = 1,
      .surfaces = { { .kind = G4VK_BIND_TEXTURE } },
      .sampler_count = 1,
      .samplers = { { .kind = G4VK_BIND_SAMPLER } },
   };
   return shader_create(device, b.shader, &bind, NULL, out);
}

static VkResult
create_copy_shader(struct g4vk_device *device, enum copy_fs_kind kind,
                   struct g4vk_shader **out)
{
   static const char *const names[] = {
      [COPY_FS_READ] = "g4vk-copy-read-fs",
      [COPY_FS_DEPTH] = "g4vk-copy-depth-fs",
      [COPY_FS_STENCIL] = "g4vk-copy-stencil-fs",
   };
   const struct elk_compiler *compiler = device->physical->compiler;
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, compiler->nir_options[MESA_SHADER_FRAGMENT],
      "%s", names[kind]);

   nir_def *pos = nir_load_frag_coord(&b);
   nir_def *push = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0),
                                    .base = 0, .range = 16);
   nir_def *coord = nir_iadd(&b, nir_f2i32(&b, nir_trim_vector(&b, pos, 2)),
                             nir_trim_vector(&b, push, 2));

   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
   tex->op = nir_texop_txf;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_uint32;
   tex->coord_components = 2;
   tex->texture_index = 1;
   tex->sampler_index = 0;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_def *texel = nir_channel(&b, &tex->def, 0);
   nir_def *mask = nir_channel(&b, push, 2);

   if (kind == COPY_FS_STENCIL) {
      /* One bit plane of a stencil upload: keep the fragments whose texel
       * has bit push[2] set (the stencil op writes that bit).
       */
      nir_discard_if(&b, nir_ieq_imm(&b, nir_iand(&b, texel, mask), 0));
   } else if (kind == COPY_FS_DEPTH) {
      nir_def *extra = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0),
                                        .base = 16, .range = 4);
      nir_def *unorm = nir_fmul(&b, nir_u2f32(&b, nir_iand(&b, texel, mask)),
                                nir_channel(&b, push, 3));
      nir_def *depth = nir_bcsel(&b, nir_ine_imm(&b, extra, 0), texel, unorm);
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                              glsl_float_type(), "depth");
      out->data.location = FRAG_RESULT_DEPTH;
      nir_store_var(&b, out, depth, 0x1);
   } else {
      nir_def *v = nir_iand(&b, nir_ushr(&b, texel, nir_channel(&b, push, 3)),
                            mask);
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                              glsl_uvec4_type(), "out");
      out->data.location = FRAG_RESULT_DATA0;
      nir_def *zero = nir_imm_int(&b, 0);
      nir_store_var(&b, out, nir_vec4(&b, v, zero, zero, zero), 0xf);
   }

   g4vk_preprocess_nir(&device->physical->vk, b.shader,
                       &vk_robustness_disabled);
   b.shader->num_uniforms = 32;
   struct g4vk_bind_map bind = {
      .surface_start = 1,
      .view_index_offset = UINT32_MAX,
      .surface_count = 1,
      .surfaces = { { .kind = G4VK_BIND_TEXTURE } },
      .sampler_count = 1,
      .samplers = { { .kind = G4VK_BIND_SAMPLER } },
   };
   return shader_create(device, b.shader, &bind, NULL, out);
}

/* The vkCmdBlitImage fragment shaders (see g4vk_device::copy). */
static VkResult
create_blit_shader(struct g4vk_device *device, enum g4vk_blit_kind kind,
                   bool two_slices, struct g4vk_shader **out)
{
   static const char *const names[] = {
      [G4VK_BLIT_FLOAT] = "g4vk-blit-float-fs",
      [G4VK_BLIT_SINT] = "g4vk-blit-sint-fs",
      [G4VK_BLIT_UINT] = "g4vk-blit-uint-fs",
   };
   static const nir_alu_type types[] = {
      [G4VK_BLIT_FLOAT] = nir_type_float32,
      [G4VK_BLIT_SINT] = nir_type_int32,
      [G4VK_BLIT_UINT] = nir_type_uint32,
   };
   const struct elk_compiler *compiler = device->physical->compiler;
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, compiler->nir_options[MESA_SHADER_FRAGMENT],
      "%s", two_slices ? "g4vk-blit-3d-fs" : names[kind]);

   /* The pixel centre: g4vk_preprocess_nir() below applies
    * nir_lower_wpos_center.
    */
   nir_def *pos = nir_trim_vector(&b, nir_load_frag_coord(&b), 2);
   nir_def *push = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0),
                                    .base = 0, .range = 16);
   /* No ffma: Gen4 has no MAD. */
   nir_def *coord = nir_fadd(&b, nir_fmul(&b, pos, nir_trim_vector(&b, push, 2)),
                             nir_channels(&b, push, 0xc));

   /* Implicit LOD: the source surface has one level (elk's Gen4 SIMD8
    * sample_l path aborts in its performance analysis).
    */
   nir_def *texel[2];
   for (uint32_t t = 0; t < (two_slices ? 2 : 1); t++) {
      nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
      tex->op = nir_texop_tex;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->dest_type = types[kind];
      tex->coord_components = 2;
      tex->texture_index = 1 + t;
      tex->sampler_index = 0;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      texel[t] = &tex->def;
   }
   nir_def *color = texel[0];
   if (two_slices) {
      nir_def *w = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0),
                                    .base = 16, .range = 4);
      color = nir_flrp(&b, texel[0], texel[1], w);
   }

   const struct glsl_type *type =
      kind == G4VK_BLIT_FLOAT ? glsl_vec4_type() :
      kind == G4VK_BLIT_SINT ? glsl_ivec4_type() : glsl_uvec4_type();
   nir_variable *outv = nir_variable_create(b.shader, nir_var_shader_out,
                                            type, "out");
   outv->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, outv, color, 0xf);

   g4vk_preprocess_nir(&device->physical->vk, b.shader,
                       &vk_robustness_disabled);
   b.shader->num_uniforms = 32;
   struct g4vk_bind_map bind = {
      .surface_start = 1,
      .view_index_offset = UINT32_MAX,
      .surface_count = two_slices ? 2 : 1,
      .surfaces = {
         { .kind = G4VK_BIND_TEXTURE },
         { .kind = G4VK_BIND_TEXTURE, .element = 1 },
      },
      .sampler_count = 1,
      .samplers = { { .kind = G4VK_BIND_SAMPLER } },
   };
   return shader_create(device, b.shader, &bind, NULL, out);
}

VkResult
g4vk_device_init_shaders(struct g4vk_device *device)
{
   const struct elk_compiler *compiler = device->physical->compiler;
   VkResult result;

   simple_mtx_init(&device->kernel_heap.lock, mtx_plain);
   device->kernel_heap.bo = NULL;
   device->kernel_heap.used = 0;
   if (!variant_cache_init(&device->ff_kernels)) {
      simple_mtx_destroy(&device->kernel_heap.lock);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX, compiler->nir_options[MESA_SHADER_VERTEX],
      "g4vk-clear-vs");
   nir_variable *in_pos = nir_variable_create(b.shader, nir_var_shader_in,
                                              glsl_vec4_type(), "pos");
   in_pos->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out,
                                               glsl_vec4_type(), "gl_Position");
   out_pos->data.location = VARYING_SLOT_POS;
   nir_store_var(&b, out_pos, nir_load_var(&b, in_pos), 0xf);

   result = create_internal_shader(device, b.shader, 0, &device->clear.vs);
   if (result != VK_SUCCESS)
      goto fail_ff;

   b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, compiler->nir_options[MESA_SHADER_FRAGMENT],
      "g4vk-clear-fs");
   nir_variable *out_c = nir_variable_create(b.shader, nir_var_shader_out,
                                             glsl_vec4_type(), "out");
   out_c->data.location = FRAG_RESULT_DATA0;
   nir_def *value = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0),
                                     .base = 0, .range = 16);
   nir_store_var(&b, out_c, value, 0xf);

   result = create_internal_shader(device, b.shader, 16, &device->clear.fs);
   if (result != VK_SUCCESS)
      goto fail_vs;

   result = create_resolve_shader(device, &device->copy.resolve_fs);
   if (result != VK_SUCCESS)
      goto fail_fs;
   result = create_copy_shader(device, COPY_FS_READ, &device->copy.read_fs);
   if (result != VK_SUCCESS)
      goto fail_resolve;
   result = create_copy_shader(device, COPY_FS_DEPTH, &device->copy.depth_fs);
   if (result != VK_SUCCESS)
      goto fail_read;
   result = create_copy_shader(device, COPY_FS_STENCIL,
                               &device->copy.stencil_fs);
   if (result != VK_SUCCESS)
      goto fail_depth;

   b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, compiler->nir_options[MESA_SHADER_FRAGMENT],
      "g4vk-empty-fs");
   result = create_internal_shader(device, b.shader, 0, &device->empty_fs);
   if (result != VK_SUCCESS)
      goto fail_stencil;

   for (uint32_t k = 0; k < ARRAY_SIZE(device->copy.blit_fs); k++) {
      result = create_blit_shader(device, k, false, &device->copy.blit_fs[k]);
      if (result != VK_SUCCESS)
         goto fail_blit;
   }
   result = create_blit_shader(device, G4VK_BLIT_FLOAT, true,
                               &device->copy.blit_3d_fs);
   if (result != VK_SUCCESS)
      goto fail_blit;

   return VK_SUCCESS;

fail_blit:
   for (uint32_t k = 0; k < ARRAY_SIZE(device->copy.blit_fs); k++) {
      if (device->copy.blit_fs[k] != NULL)
         vk_shader_destroy(&device->vk, &device->copy.blit_fs[k]->vk, NULL);
      device->copy.blit_fs[k] = NULL;
   }
   vk_shader_destroy(&device->vk, &device->empty_fs->vk, NULL);
   device->empty_fs = NULL;
fail_stencil:
   vk_shader_destroy(&device->vk, &device->copy.stencil_fs->vk, NULL);
   device->copy.stencil_fs = NULL;
fail_depth:
   vk_shader_destroy(&device->vk, &device->copy.depth_fs->vk, NULL);
   device->copy.depth_fs = NULL;
fail_read:
   vk_shader_destroy(&device->vk, &device->copy.read_fs->vk, NULL);
   device->copy.read_fs = NULL;
fail_resolve:
   vk_shader_destroy(&device->vk, &device->copy.resolve_fs->vk, NULL);
   device->copy.resolve_fs = NULL;
fail_fs:
   vk_shader_destroy(&device->vk, &device->clear.fs->vk, NULL);
   device->clear.fs = NULL;
fail_vs:
   vk_shader_destroy(&device->vk, &device->clear.vs->vk, NULL);
   device->clear.vs = NULL;
fail_ff:
   variant_cache_finish(device, &device->ff_kernels);
   kernel_heap_finish(device);
   return result;
}

void
g4vk_device_finish_shaders(struct g4vk_device *device)
{
   if (device->copy.blit_3d_fs != NULL)
      vk_shader_destroy(&device->vk, &device->copy.blit_3d_fs->vk, NULL);
   device->copy.blit_3d_fs = NULL;
   for (uint32_t k = 0; k < ARRAY_SIZE(device->copy.blit_fs); k++) {
      if (device->copy.blit_fs[k] != NULL)
         vk_shader_destroy(&device->vk, &device->copy.blit_fs[k]->vk, NULL);
      device->copy.blit_fs[k] = NULL;
   }
   if (device->empty_fs != NULL)
      vk_shader_destroy(&device->vk, &device->empty_fs->vk, NULL);
   device->empty_fs = NULL;
   if (device->copy.stencil_fs != NULL)
      vk_shader_destroy(&device->vk, &device->copy.stencil_fs->vk, NULL);
   device->copy.stencil_fs = NULL;
   if (device->copy.depth_fs != NULL)
      vk_shader_destroy(&device->vk, &device->copy.depth_fs->vk, NULL);
   if (device->copy.read_fs != NULL)
      vk_shader_destroy(&device->vk, &device->copy.read_fs->vk, NULL);
   device->copy.depth_fs = device->copy.read_fs = NULL;
   if (device->copy.resolve_fs != NULL)
      vk_shader_destroy(&device->vk, &device->copy.resolve_fs->vk, NULL);
   device->copy.resolve_fs = NULL;
   if (device->clear.fs != NULL)
      vk_shader_destroy(&device->vk, &device->clear.fs->vk, NULL);
   if (device->clear.vs != NULL)
      vk_shader_destroy(&device->vk, &device->clear.vs->vk, NULL);
   device->clear.fs = device->clear.vs = NULL;
   variant_cache_finish(device, &device->ff_kernels);
   kernel_heap_finish(device);
}
