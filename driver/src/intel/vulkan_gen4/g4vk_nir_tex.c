/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Texture operations Gen4 has no message for, lowered per variant with the
 * sampler state of the draw (G4VK_TS_* / G4VK_TX_* in the key, filled by
 * genX_draw.c texture_key() for shaders with G4VK_SHADER_TEX_EMU):
 *
 * - Depth compares on cube and 1D/2D array textures: "1D and 2D arrays are
 *   not supported on [Pre-DevGT]" for sample_c, and cube compares hang G45
 *   (g4vk_nir_lower.c).  The depth is sampled without the compare (filtered
 *   like the compare would be) and compared in the shader: for a LINEAR
 *   sampler that compares the filtered depth instead of filtering the four
 *   results (Vulkan allows either for the depth-compare filtering, "the
 *   implementation may compute the result ... using a weighted average").
 * - textureGather (all components, depth compares too, offsets): four ld
 *   messages at the bilinear footprint of the base level, with the
 *   sampler's address modes applied in the shader (Gen4 has no gather4).
 * - Integer textureLod/textureGrad in vertex shaders: the SIMD4x2 sample_l
 *   returns wrong texels for integer surfaces (g4vk_nir_lower.c); the level
 *   (NEAREST mipmapping, as integer formats are not linearly filterable)
 *   and the texel are computed in the shader and read with ld.
 * - textureQueryLod (no LOD message in elk for Gen4): from the derivatives.
 *
 * The sampler's mipLodBias, minLod and maxLod are in the key too.  Cube
 * maps are only handled for the compares (the hardware selects the
 * face); gathers and LOD queries of cube maps are refused when the shader
 * is created.
 */

#include "g4vk_private.h"

#include "nir_builder.h"

struct tex_emu {
   const struct elk_sampler_prog_key_data *key;
   const struct g4vk_tex_key *gk;
   const struct g4vk_bind_map *map;   /* sampler_index -> key slot */
   bool vs;
   uint32_t default_samp;   /* sampler bits when the key has none */
   const char *error;
};

static uint32_t sampler_bits(const struct tex_emu *st,
                             const nir_tex_instr *tex);

/* Number of coordinate components without the array index. */
static uint32_t
tex_dims(const nir_tex_instr *tex)
{
   return glsl_get_sampler_dim_coordinate_components(tex->sampler_dim);
}

static nir_tex_instr *
tex_like(const nir_tex_instr *src, nir_shader *shader, nir_texop op,
         uint32_t num_srcs)
{
   nir_tex_instr *t = nir_tex_instr_create(shader, num_srcs);
   t->op = op;
   t->sampler_dim = src->sampler_dim;
   t->is_array = src->is_array;
   t->dest_type = src->dest_type;
   t->texture_index = src->texture_index;
   t->sampler_index = src->sampler_index;
   return t;
}

/* Size of level @lod (with the layer count of arrays).  Every size query
 * of this file goes through here.
 */
static nir_def *
emit_txs(nir_builder *b, const nir_tex_instr *src, nir_def *lod)
{
   nir_tex_instr *t = tex_like(src, b->shader, nir_texop_txs, 1);
   t->dest_type = nir_type_int32;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&t->instr, &t->def, tex_dims(src) + src->is_array, 32);
   nir_builder_instr_insert(b, &t->instr);
   if (src->sampler_dim == GLSL_SAMPLER_DIM_1D && src->is_array) {
      /* resinfo returns 0 layers for a single-layer 1D array (in .y, which
       * elk does not clamp): as lower_tex in g4vk_nir_lower.c does for the
       * shader's own queries.
       */
      return nir_vec2(b, nir_channel(b, &t->def, 0),
                      nir_imax(b, nir_channel(b, &t->def, 1),
                               nir_imm_int(b, 1)));
   }
   return &t->def;
}

static nir_def *
emit_levels(nir_builder *b, const nir_tex_instr *src)
{
   nir_tex_instr *t = tex_like(src, b->shader, nir_texop_query_levels, 0);
   t->dest_type = nir_type_int32;
   nir_def_init(&t->instr, &t->def, 1, 32);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

static nir_def *
emit_txf(nir_builder *b, const nir_tex_instr *src, nir_def *coord,
         nir_def *lod)
{
   nir_tex_instr *t = tex_like(src, b->shader, nir_texop_txf, 2);
   t->coord_components = coord->num_components;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* Texel index @i on an axis of @size texels, with VkSamplerAddressMode
 * @mode; *oob is or-ed with "outside the image" for CLAMP_TO_BORDER.
 */
static nir_def *
wrap(nir_builder *b, nir_def *i, nir_def *size, uint32_t mode, nir_def **oob)
{
   nir_def *last = nir_iadd_imm(b, size, -1);
   switch (mode) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:
      return nir_imod(b, i, size);
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: {
      nir_def *two = nir_iadd(b, size, size);
      nir_def *t = nir_imod(b, i, two);
      return nir_bcsel(b, nir_ilt(b, t, size), t,
                       nir_isub(b, nir_iadd_imm(b, two, -1), t));
   }
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
      *oob = nir_ior(b, *oob, nir_ior(b, nir_ilt_imm(b, i, 0),
                                      nir_ige(b, i, size)));
      return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), last);
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: {
      nir_def *m = nir_bcsel(b, nir_ilt_imm(b, i, 0),
                             nir_isub(b, nir_imm_int(b, -1), i), i);
      return nir_imin(b, nir_imax(b, m, nir_imm_int(b, 0)), last);
   }
   default: /* CLAMP_TO_EDGE */
      return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), last);
   }
}

/* The border colour of the sampler as the texel would read after the key
 * swizzle (apply_view_swizzles swizzles the ld results afterwards, not
 * this): missing G/B channels 0, A as the swizzle forces it.
 */
static nir_def *
border_value(nir_builder *b, const struct tex_emu *st, const nir_tex_instr *tex,
             bool is_int)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t texk = st->gk->tex[tex->texture_index];
   const uint32_t kind = (samp >> G4VK_IB_SAMPLER_KIND_SHIFT) & 3;
   const uint32_t nch = (texk >> G4VK_IB_TEX_CHANNELS_SHIFT) & 7;
   const uint32_t one = kind == 2;
   /* Depth: the border replaces D, read as (D, 0, 0, 1). */
   const bool depth = texk & G4VK_TX_DEPTH;
   const uint32_t border[4] = {
      one, nch >= 2 && !depth ? one : 0, nch >= 3 && !depth ? one : 0,
      kind != 0 || depth,
   };
   const uint16_t sw = st->key->swizzles[tex->texture_index];
   nir_def *c[4];
   for (uint32_t ch = 0; ch < 4; ch++) {
      const uint32_t sel = sw ? (sw >> (3 * ch)) & 7 : ch;
      const uint32_t v = sel < 4 ? border[sel] : sel == 5 ? 1 : 0;
      c[ch] = is_int ? nir_imm_int(b, v) : nir_imm_float(b, (float)v);
   }
   return nir_vec(b, c, 4);
}

static nir_def *
compare(nir_builder *b, uint32_t op, nir_def *ref, nir_def *depth)
{
   nir_def *r;
   switch (op) {
   case VK_COMPARE_OP_NEVER:            r = nir_imm_false(b); break;
   case VK_COMPARE_OP_LESS:             r = nir_flt(b, ref, depth); break;
   case VK_COMPARE_OP_EQUAL:            r = nir_feq(b, ref, depth); break;
   case VK_COMPARE_OP_LESS_OR_EQUAL:    r = nir_fge(b, depth, ref); break;
   case VK_COMPARE_OP_GREATER:          r = nir_flt(b, depth, ref); break;
   case VK_COMPARE_OP_NOT_EQUAL:        r = nir_fneu(b, ref, depth); break;
   case VK_COMPARE_OP_GREATER_OR_EQUAL: r = nir_fge(b, ref, depth); break;
   default:                             r = nir_imm_true(b); break;
   }
   return nir_b2f32(b, r);
}

/* Dref, clamped to [0, 1] for UNORM depth formats. */
static nir_def *
shadow_ref(nir_builder *b, const struct tex_emu *st, const nir_tex_instr *tex,
           nir_def *ref)
{
   const uint32_t texk = st->gk->tex[tex->texture_index];
   return (texk & G4VK_TX_DEPTH_UNORM) ? nir_fsat(b, ref) : ref;
}

static uint32_t
sampler_bits(const struct tex_emu *st, const nir_tex_instr *tex)
{
   const int slot = g4vk_sampler_key_slot(st->map, tex->sampler_index);
   const uint32_t samp = slot >= 0 ? st->gk->samp[slot] : 0;
   return (samp & G4VK_TS_VALID) ? samp : st->default_samp;
}

/* mipLodBias, minLod, maxLod of the sampler (defaults without a key). */
static const float *
sampler_lod(const struct tex_emu *st, const nir_tex_instr *tex)
{
   static const float defaults[3] = { 0.0f, -1000.0f, 1000.0f };
   const int slot = g4vk_sampler_key_slot(st->map, tex->sampler_index);
   if (slot < 0 || !(st->gk->samp[slot] & G4VK_TS_VALID))
      return defaults;
   return st->gk->lod[slot];
}

static nir_def *
src_or_null(nir_tex_instr *tex, nir_tex_src_type type)
{
   const int i = nir_tex_instr_src_index(tex, type);
   return i >= 0 ? tex->src[i].src.ssa : NULL;
}

static void cube_face_coords(nir_builder *b, nir_def *r, nir_def **s_out,
                             nir_def **t_out, nir_def **face_out,
                             nir_def **ma_out);

/* The depth of @tex (without its comparator, bias, LOD and gradients) at
 * explicit LOD @lod, filtered by the sampler within that level.
 */
static nir_def *
shadow_depth_at_lod(nir_builder *b, nir_tex_instr *tex, nir_def *lod)
{
   uint32_t n_srcs = 1;
   for (uint32_t i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_comparator: case nir_tex_src_bias:
      case nir_tex_src_lod: case nir_tex_src_ddx: case nir_tex_src_ddy:
         break;
      default:
         n_srcs++;
      }
   }
   nir_tex_instr *n = tex_like(tex, b->shader, nir_texop_txl, n_srcs);
   n->coord_components = tex->coord_components;
   n->dest_type = nir_type_float32;
   uint32_t j = 0;
   for (uint32_t i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_comparator: case nir_tex_src_bias:
      case nir_tex_src_lod: case nir_tex_src_ddx: case nir_tex_src_ddy:
         break;
      default:
         n->src[j++] = nir_tex_src_for_ssa(tex->src[i].src_type,
                                           tex->src[i].src.ssa);
      }
   }
   n->src[j] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&n->instr, &n->def, 4, 32);
   nir_builder_instr_insert(b, &n->instr);
   return nir_channel(b, &n->def, 0);
}

/* Unclamped LOD (lambda, sampler bias included) of a 2D-array lookup,
 * Vulkan "Scale Factor Operation" with rho the larger of the two
 * derivative lengths in texels.  Returns NULL for gradients (txd), which
 * keep the hardware path.
 */
static nir_def *
shadow_lambda(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const float *sl = sampler_lod(st, tex);
   if (tex->op == nir_texop_txl)
      return nir_fadd_imm(b, src_or_null(tex, nir_tex_src_lod), sl[0]);
   if (tex->op != nir_texop_tex && tex->op != nir_texop_txb)
      return NULL;
   nir_def *bias = tex->op == nir_texop_txb ?
      src_or_null(tex, nir_tex_src_bias) : nir_imm_float(b, 0.0f);
   if (b->shader->info.stage != MESA_SHADER_FRAGMENT)
      return nir_fadd_imm(b, bias, sl[0]);

   /* 1D or 2D (cube maps keep the hardware LOD, lower_shadow). */
   const uint32_t dims = tex_dims(tex);
   nir_def *coord = src_or_null(tex, nir_tex_src_coord);
   nir_def *s0 = nir_i2f32(b, nir_trim_vector(b, emit_txs(b, tex,
                                                         nir_imm_int(b, 0)),
                                              dims));
   nir_def *uv = nir_trim_vector(b, coord, dims);
   nir_def *rx = nir_fmul(b, nir_ddx(b, uv), s0);
   nir_def *ry = nir_fmul(b, nir_ddy(b, uv), s0);
   nir_def *rho = nir_fmax(b, nir_fsqrt(b, nir_fdot(b, rx, rx)),
                           nir_fsqrt(b, nir_fdot(b, ry, ry)));
   return nir_fadd(b, nir_fadd_imm(b, nir_flog2(b, rho), sl[0]), bias);
}

/* Depth compare of a cube or array texture. */
static bool
lower_shadow(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
   if (ci < 0) {
      st->error = "a depth compare without a reference";
      return false;
   }
   nir_def *ref = tex->src[ci].src.ssa;
   const uint32_t op = (samp >> G4VK_TS_CMP_OP_SHIFT) & 7;

   /* LINEAR mipmapping: the compare results of the two levels are
    * blended (Vulkan "Texel Filtering": the depth compare happens before
    * filtering), not the compare of the blended depths, which the hardware
    * filter would give (dEQP-VK.texture.shadow.{cube,2d_array}.
    * linear_mipmap_linear.*).  Within a level the hardware filter still
    * blends the depths.  2D arrays only: on cube maps the emulated lambda
    * (face coordinates) failed 36 dEQP-VK.texture.shadow.cube.
    * {nearest,linear}_mipmap_linear cases that the hardware LOD passes,
    * and did not fix the 12 it was meant for (measured on the X200).
    */
   nir_def *lambda =
      (samp & G4VK_TS_MIP_LINEAR) && tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE ?
      shadow_lambda(b, st, tex) : NULL;
   if (lambda != NULL) {
      const float *sl = sampler_lod(st, tex);
      nir_def *levels = nir_i2f32(b, emit_levels(b, tex));
      nir_def *dl = nir_fmin(b, nir_fmax(b, lambda, nir_imm_float(b, sl[1])),
                             nir_imm_float(b, sl[2]));
      dl = nir_fmin(b, nir_fmax(b, dl, nir_imm_float(b, 0.0f)),
                    nir_fadd_imm(b, levels, -1.0f));
      nir_def *l0 = nir_ffloor(b, dl);
      nir_def *f = nir_fsub(b, dl, l0);
      nir_def *l1 = nir_fmin(b, nir_fadd_imm(b, l0, 1.0f),
                             nir_fadd_imm(b, levels, -1.0f));
      nir_def *r0 = shadow_ref(b, st, tex, ref);
      nir_def *c0 = compare(b, op, r0, shadow_depth_at_lod(b, tex, l0));
      nir_def *c1 = compare(b, op, r0, shadow_depth_at_lod(b, tex, l1));
      nir_def *r = nir_flrp(b, c0, c1, f);
      nir_def *res = tex->def.num_components == 1 ? r :
         nir_vec4(b, r, nir_imm_float(b, 0.0f), nir_imm_float(b, 0.0f),
                  nir_imm_float(b, 1.0f));
      nir_def_replace(&tex->def, res);
      return true;
   }

   nir_tex_instr *n = tex_like(tex, b->shader, tex->op, tex->num_srcs - 1);
   n->coord_components = tex->coord_components;
   n->dest_type = nir_type_float32;
   for (uint32_t i = 0, j = 0; i < tex->num_srcs; i++) {
      if ((int)i == ci)
         continue;
      n->src[j++] = nir_tex_src_for_ssa(tex->src[i].src_type,
                                        tex->src[i].src.ssa);
   }
   nir_def_init(&n->instr, &n->def, 4, 32);
   nir_builder_instr_insert(b, &n->instr);

   nir_def *r = compare(b, op, shadow_ref(b, st, tex, ref),
                        nir_channel(b, &n->def, 0));
   nir_def *res = tex->def.num_components == 1 ? r :
      nir_vec4(b, r, nir_imm_float(b, 0.0f), nir_imm_float(b, 0.0f),
               nir_imm_float(b, 1.0f));
   nir_def_replace(&tex->def, res);
   return true;
}

/* Layer index of an array lookup: round, clamp to the layers. */
static nir_def *
array_layer(nir_builder *b, nir_def *l, nir_def *layers)
{
   nir_def *i = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, l, 0.5f)));
   return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)),
                   nir_iadd_imm(b, layers, -1));
}

static bool
lower_gather(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t dims = tex_dims(tex);
   nir_def *coord = src_or_null(tex, nir_tex_src_coord);
   nir_def *offset = src_or_null(tex, nir_tex_src_offset);
   nir_def *ref = src_or_null(tex, nir_tex_src_comparator);
   const bool is_int = nir_alu_type_get_base_type(tex->dest_type) != nir_type_float;

   nir_def *lod0 = nir_imm_int(b, 0);
   nir_def *size = emit_txs(b, tex, lod0);
   nir_def *fsize = nir_i2f32(b, size);
   nir_def *base[2];
   for (uint32_t a = 0; a < 2; a++) {
      nir_def *t = nir_fadd_imm(b, nir_fmul(b, nir_channel(b, coord, a),
                                            nir_channel(b, fsize, a)), -0.5f);
      base[a] = nir_f2i32(b, nir_ffloor(b, t));
      if (offset != NULL)
         base[a] = nir_iadd(b, base[a], nir_channel(b, offset, a));
   }
   nir_def *layer = tex->is_array ?
      array_layer(b, nir_channel(b, coord, dims), nir_channel(b, size, dims)) :
      NULL;
   nir_def *border = border_value(b, st, tex, is_int);
   if (ref != NULL)
      ref = shadow_ref(b, st, tex, ref);

   /* Gather order: (i0, j1), (i1, j1), (i1, j0), (i0, j0). */
   static const int d[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
   nir_def *out[4];
   for (uint32_t k = 0; k < 4; k++) {
      nir_def *oob = nir_imm_false(b);
      nir_def *ic[3];
      for (uint32_t a = 0; a < 2; a++) {
         nir_def *i = nir_iadd_imm(b, base[a], d[k][a]);
         if (nir_tex_instr_has_explicit_tg4_offsets(tex))
            i = nir_iadd_imm(b, i, tex->tg4_offsets[k][a]);
         const uint32_t mode = (samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7;
         ic[a] = wrap(b, i, nir_channel(b, size, a), mode, &oob);
      }
      if (layer != NULL)
         ic[2] = layer;
      nir_def *texel = emit_txf(b, tex, nir_vec(b, ic, 2 + (layer != NULL)),
                                lod0);
      nir_def *v;
      if (ref != NULL) {
         nir_def *depth = nir_bcsel(b, oob, nir_channel(b, border, 0),
                                    nir_channel(b, texel, 0));
         v = compare(b, (samp >> G4VK_TS_CMP_OP_SHIFT) & 7, ref, depth);
      } else {
         v = nir_bcsel(b, oob, nir_channel(b, border, tex->component),
                       nir_channel(b, texel, tex->component));
      }
      out[k] = v;
   }
   nir_def_replace(&tex->def, nir_vec(b, out, 4));
   return true;
}

/* Integer textureLod/textureGrad in a vertex shader. */
static bool
lower_vs_int_lod(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t dims = tex_dims(tex);
   nir_def *coord = src_or_null(tex, nir_tex_src_coord);
   nir_def *offset = src_or_null(tex, nir_tex_src_offset);

   nir_def *lod;
   if (tex->op == nir_texop_txl) {
      lod = src_or_null(tex, nir_tex_src_lod);
   } else {
      nir_def *dx = src_or_null(tex, nir_tex_src_ddx);
      nir_def *dy = src_or_null(tex, nir_tex_src_ddy);
      nir_def *s0 = nir_i2f32(b, nir_trim_vector(b, emit_txs(b, tex,
                                                            nir_imm_int(b, 0)),
                                                 dims));
      nir_def *rx = nir_fmul(b, nir_trim_vector(b, dx, dims), s0);
      nir_def *ry = nir_fmul(b, nir_trim_vector(b, dy, dims), s0);
      nir_def *rho = nir_fmax(b, nir_fsqrt(b, nir_fdot(b, rx, rx)),
                              nir_fsqrt(b, nir_fdot(b, ry, ry)));
      lod = nir_flog2(b, rho);
   }
   /* Sampler bias and clamps (Vulkan "LOD Operation"). */
   const float *sl = sampler_lod(st, tex);
   lod = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, lod, sl[0]),
                              nir_imm_float(b, sl[1])),
                  nir_imm_float(b, sl[2]));
   /* NEAREST mipmapping: d' = ceil(d + 0.5) - 1, clamped to the levels. */
   nir_def *levels = emit_levels(b, tex);
   nir_def *lvl = nir_f2i32(b, nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, lod,
                                                                         0.5f)),
                                            -1.0f));
   lvl = nir_imin(b, nir_imax(b, lvl, nir_imm_int(b, 0)),
                  nir_iadd_imm(b, levels, -1));

   nir_def *size = emit_txs(b, tex, lvl);
   nir_def *oob = nir_imm_false(b);
   nir_def *ic[4];
   for (uint32_t a = 0; a < dims; a++) {
      nir_def *i = nir_f2i32(b, nir_ffloor(b, nir_fmul(b, nir_channel(b, coord, a),
                                                      nir_i2f32(b, nir_channel(b, size, a)))));
      if (offset != NULL)
         i = nir_iadd(b, i, nir_channel(b, offset, a));
      const uint32_t mode = (samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7;
      ic[a] = wrap(b, i, nir_channel(b, size, a), mode, &oob);
   }
   if (tex->is_array)
      ic[dims] = array_layer(b, nir_channel(b, coord, dims),
                             nir_channel(b, size, dims));
   nir_def *texel = emit_txf(b, tex, nir_vec(b, ic, dims + tex->is_array), lvl);
   nir_def *res = nir_bcsel(b, oob, border_value(b, st, tex, true), texel);
   nir_def_replace(&tex->def, nir_trim_vector(b, res, tex->def.num_components));
   return true;
}

/* textureQueryLod (FS): x the clamped LOD, y the computed one.  Cube
 * maps: rho from the face coordinates (Vulkan "Cube Map Face Selection
 * and Transformations"), so the LOD is that of the face the lookup
 * selects; at a face edge the derivatives jump.
 */
static bool
lower_query_lod(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   const uint32_t dims = cube ? 2 : tex_dims(tex);
   nir_def *coord;
   nir_def *s0;
   if (cube) {
      nir_def *s, *t, *face, *ma;
      cube_face_coords(b, nir_trim_vector(b, src_or_null(tex,
                                                        nir_tex_src_coord), 3),
                       &s, &t, &face, &ma);
      coord = nir_vec2(b, s, t);
      nir_tex_instr *q = tex_like(tex, b->shader, nir_texop_txs, 1);
      q->dest_type = nir_type_int32;
      q->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
      nir_def_init(&q->instr, &q->def, 2 + tex->is_array, 32);
      nir_builder_instr_insert(b, &q->instr);
      s0 = nir_i2f32(b, nir_trim_vector(b, &q->def, 2));
   } else {
      coord = nir_trim_vector(b, src_or_null(tex, nir_tex_src_coord), dims);
      s0 = nir_i2f32(b, nir_trim_vector(b, emit_txs(b, tex,
                                                   nir_imm_int(b, 0)),
                                        dims));
   }
   nir_def *rx = nir_fmul(b, nir_ddx(b, coord), s0);
   nir_def *ry = nir_fmul(b, nir_ddy(b, coord), s0);
   nir_def *rho = nir_fmax(b, nir_fsqrt(b, nir_fdot(b, rx, rx)),
                           nir_fsqrt(b, nir_fdot(b, ry, ry)));
   const float *sl = sampler_lod(st, tex);
   nir_def *lambda = nir_fadd_imm(b, nir_flog2(b, rho), sl[0]);
   nir_def *levels = nir_i2f32(b, emit_levels(b, tex));
   /* The level accessed: clamped by minLod/maxLod, then to the levels. */
   nir_def *dl = nir_fmin(b, nir_fmax(b, lambda, nir_imm_float(b, sl[1])),
                          nir_imm_float(b, sl[2]));
   /* NEAREST mipmapping accesses level ceil(d + 0.5) - 1. */
   if (!(sampler_bits(st, tex) & G4VK_TS_MIP_LINEAR))
      dl = nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, dl, 0.5f)), -1.0f);
   nir_def *x = nir_fmin(b, nir_fmax(b, dl, nir_imm_float(b, 0.0f)),
                         nir_fadd_imm(b, levels, -1.0f));
   nir_def_replace(&tex->def, nir_vec2(b, x, lambda));
   return true;
}

/* A cube view of an image laid out as a 2D array (G4VK_TX_CUBE_ARRAY: more
 * or fewer than 6 layers, or a part of them; Gen4 cube surfaces are a
 * 6-deep 3D-like layout that cannot start at another layer, docs/research/07
 * D8): the face is selected in the shader (Vulkan "Cube Map Face
 * Selection") and the surface is sampled as a 2D array with CLAMP address
 * modes, layer face + 6 * cube.  Filtering does not cross the faces (not
 * seamless) and implicit derivatives jump at the face edges.
 */
static void
cube_face_coords(nir_builder *b, nir_def *r, nir_def **s_out, nir_def **t_out,
                 nir_def **face_out, nir_def **ma_out)
{
   nir_def *rx = nir_channel(b, r, 0), *ry = nir_channel(b, r, 1),
           *rz = nir_channel(b, r, 2);
   nir_def *ax = nir_fabs(b, rx), *ay = nir_fabs(b, ry), *az = nir_fabs(b, rz);
   nir_def *is_x = nir_iand(b, nir_fge(b, ax, ay), nir_fge(b, ax, az));
   nir_def *is_y = nir_iand(b, nir_inot(b, is_x), nir_fge(b, ay, az));
   nir_def *neg_x = nir_flt_imm(b, rx, 0.0f);
   nir_def *neg_y = nir_flt_imm(b, ry, 0.0f);
   nir_def *neg_z = nir_flt_imm(b, rz, 0.0f);
   /* +X: (-rz, -ry), -X: (rz, -ry), +Y: (rx, rz), -Y: (rx, -rz),
    * +Z: (rx, -ry), -Z: (-rx, -ry).
    */
   nir_def *sc_x = nir_bcsel(b, neg_x, rz, nir_fneg(b, rz));
   nir_def *sc_z = nir_bcsel(b, neg_z, nir_fneg(b, rx), rx);
   nir_def *sc = nir_bcsel(b, is_x, sc_x, nir_bcsel(b, is_y, rx, sc_z));
   nir_def *tc_y = nir_bcsel(b, neg_y, nir_fneg(b, rz), rz);
   nir_def *tc = nir_bcsel(b, is_y, tc_y, nir_fneg(b, ry));
   nir_def *ma = nir_bcsel(b, is_x, ax, nir_bcsel(b, is_y, ay, az));
   nir_def *face = nir_bcsel(b, is_x, nir_bcsel(b, neg_x, nir_imm_float(b, 1.0f),
                                                 nir_imm_float(b, 0.0f)),
                             nir_bcsel(b, is_y,
                                       nir_bcsel(b, neg_y, nir_imm_float(b, 3.0f),
                                                 nir_imm_float(b, 2.0f)),
                                       nir_bcsel(b, neg_z, nir_imm_float(b, 5.0f),
                                                 nir_imm_float(b, 4.0f))));
   nir_def *inv = nir_frcp(b, ma);
   *s_out = nir_fadd_imm(b, nir_fmul_imm(b, nir_fmul(b, sc, inv), 0.5f), 0.5f);
   *t_out = nir_fadd_imm(b, nir_fmul_imm(b, nir_fmul(b, tc, inv), 0.5f), 0.5f);
   *face_out = face;
   *ma_out = ma;
}

static bool
lower_cube_as_array(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   b->cursor = nir_before_instr(&tex->instr);
   const bool cube_array = tex->is_array;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->is_array = true;

   if (tex->op == nir_texop_txs) {
      /* The 2D array size (w, h, layers): cube size (w, h), and for a
       * cube array the cube count.
       */
      b->cursor = nir_after_instr(&tex->instr);
      nir_def *size = &tex->def;
      size->num_components = 3;
      nir_def *res = cube_array ?
         nir_vec3(b, nir_channel(b, size, 0), nir_channel(b, size, 1),
                  nir_udiv_imm(b, nir_channel(b, size, 2), 6)) :
         nir_trim_vector(b, size, 2);
      nir_def_rewrite_uses_after(size, res);
      return true;
   }
   if (tex->op == nir_texop_query_levels)
      return true;

   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0) {
      st->error = "a cube lookup without coordinates";
      return false;
   }
   nir_def *coord = tex->src[ci].src.ssa;
   nir_def *s, *t, *face, *ma;
   cube_face_coords(b, nir_trim_vector(b, coord, 3), &s, &t, &face, &ma);
   nir_def *layer = face;
   if (cube_array) {
      nir_def *ci_f = nir_ffloor(b, nir_fadd_imm(b, nir_channel(b, coord, 3),
                                                 0.5f));
      layer = nir_fadd(b, face, nir_fmul_imm(b, ci_f, 6.0f));
   }
   nir_src_rewrite(&tex->src[ci].src, nir_vec3(b, s, t, layer));
   tex->coord_components = 3;

   if (tex->op == nir_texop_txd) {
      /* Array gradients: an explicit LOD (elk asserts on sample_d with
       * an array index, g4vk_preprocess_nir).  The projected gradient of
       * a direction is about |dP| / (2 |ma|) of the face, in texels times
       * the face size.
       */
      const int dxi = nir_tex_instr_src_index(tex, nir_tex_src_ddx);
      const int dyi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);
      nir_def *dx = nir_trim_vector(b, tex->src[dxi].src.ssa, 3);
      nir_def *dy = nir_trim_vector(b, tex->src[dyi].src.ssa, 3);
      nir_def *size = nir_i2f32(b, nir_channel(b, emit_txs(b, tex,
                                                          nir_imm_int(b, 0)),
                                               0));
      nir_def *rho = nir_fmax(b, nir_fsqrt(b, nir_fdot(b, dx, dx)),
                              nir_fsqrt(b, nir_fdot(b, dy, dy)));
      nir_def *lod = nir_flog2(b, nir_fdiv(b, nir_fmul(b, rho, size),
                                           nir_fmul_imm(b, ma, 2.0f)));
      nir_tex_instr_remove_src(tex, MAX2(dxi, dyi));
      nir_tex_instr_remove_src(tex, MIN2(dxi, dyi));
      nir_tex_instr_add_src(tex, nir_tex_src_lod, lod);
      tex->op = nir_texop_txl;
   }
   return true;
}

/* A float 3D lookup whose sampler clamps only R to the border (the
 * hardware samples R clamped to the edge, emit_samplers): the border
 * colour blended in by the part of the filter footprint outside [0, 1]
 * along R (level 0 depth; NEAREST: all or nothing).
 */
static bool
lower_3d_r_border(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   nir_def *coord = src_or_null(tex, nir_tex_src_coord);
   nir_def *proj = src_or_null(tex, nir_tex_src_projector);
   nir_def *offset = src_or_null(tex, nir_tex_src_offset);
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *r = nir_channel(b, coord, 2);
   if (proj != NULL)
      r = nir_fdiv(b, r, proj);
   nir_def *d = nir_i2f32(b, nir_channel(b, emit_txs(b, tex, nir_imm_int(b, 0)),
                                         2));
   if (offset != NULL)
      r = nir_fadd(b, r, nir_fdiv(b, nir_i2f32(b, nir_channel(b, offset, 2)), d));
   nir_def *inside;
   if (samp & G4VK_TS_MAG_LINEAR) {
      nir_def *rd = nir_fmul(b, r, d);
      nir_def *edge = nir_fmin(b, rd, nir_fsub(b, d, rd));
      inside = nir_fsat(b, nir_fadd_imm(b, edge, 0.5f));
   } else {
      inside = nir_b2f32(b, nir_iand(b, nir_fge_imm(b, r, 0.0f),
                                     nir_flt_imm(b, r, 1.0f)));
   }
   b->cursor = nir_after_instr(&tex->instr);
   nir_def *texel = &tex->def;
   nir_def *border = nir_trim_vector(b, border_value(b, st, tex, false),
                                     texel->num_components);
   /* The texel operand is swizzled by apply_view_swizzles afterwards; the
    * border already is (as in apply_int_border).
    */
   nir_def *res = nir_flrp(b, border, texel, inside);
   nir_def_rewrite_uses_after(texel, res);
   return true;
}

static bool
lower_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct tex_emu *st = data;
   if (instr->type != nir_instr_type_tex || st->error != NULL)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   bool progress = false;
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE &&
       tex->texture_index < ELK_MAX_SAMPLERS &&
       (st->gk->tex[tex->texture_index] & G4VK_TX_CUBE_ARRAY)) {
      if (!lower_cube_as_array(b, st, tex))
         return false;
      progress = true;
   }
   const bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_3D && !tex->is_shadow &&
       nir_alu_type_get_base_type(tex->dest_type) == nir_type_float &&
       (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
        tex->op == nir_texop_txl || tex->op == nir_texop_txd)) {
      const uint32_t samp = sampler_bits(st, tex);
      const uint32_t w = (samp >> G4VK_TS_WRAP_SHIFT) & 0x1ff;
      const uint32_t border = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      if ((samp & G4VK_TS_VALID) && (w >> 6) == border &&
          (w & 7) != border && ((w >> 3) & 7) != border)
         return lower_3d_r_border(b, st, tex);
      return progress;
   }
   const bool gather = tex->op == nir_texop_tg4;
   /* (txs and query_levels of a shadow sampler keep is_shadow.) */
   const bool shadow = tex->is_shadow && (tex->is_array || cube) &&
                       (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                        tex->op == nir_texop_txl || tex->op == nir_texop_txd);
   const bool vs_int = st->vs && !cube &&
      nir_alu_type_get_base_type(tex->dest_type) != nir_type_float &&
      (tex->op == nir_texop_txd ||
       (tex->op == nir_texop_txl &&
        !(nir_tex_instr_src_index(tex, nir_tex_src_lod) >= 0 &&
          nir_src_is_const(tex->src[nir_tex_instr_src_index(
             tex, nir_tex_src_lod)].src) &&
          nir_src_as_float(tex->src[nir_tex_instr_src_index(
             tex, nir_tex_src_lod)].src) == 0.0f)));
   const bool lod = tex->op == nir_texop_lod;
   if (!shadow && !gather && !vs_int && !lod)
      return progress;

   uint32_t samp = sampler_bits(st, tex);
   if (!(samp & G4VK_TS_VALID)) {
      /* The default key of the compile check at shader creation
       * (compile_one): REPEAT, LOD defaults; draws always have the state.
       */
      st->default_samp = G4VK_TS_VALID |
                         VK_COMPARE_OP_LESS_OR_EQUAL << G4VK_TS_CMP_OP_SHIFT;
      samp = st->default_samp;
   }
   b->cursor = nir_before_instr(&tex->instr);
   if (shadow)
      return lower_shadow(b, st, tex);
   if (gather)
      return lower_gather(b, st, tex);
   if (vs_int)
      return lower_vs_int_lod(b, st, tex);
   return lower_query_lod(b, st, tex);
}

const char *
g4vk_nir_lower_tex_emu(nir_shader *nir,
                       const struct elk_sampler_prog_key_data *key,
                       const struct g4vk_tex_key *gk,
                       const struct g4vk_bind_map *map)
{
   struct tex_emu st = {
      .key = key,
      .gk = gk,
      .map = map,
      .vs = nir->info.stage == MESA_SHADER_VERTEX,
   };
   bool progress = false;
   NIR_PASS(progress, nir, nir_shader_instructions_pass, lower_instr,
            nir_metadata_none, &st);
   /* wrap() (REPEAT, MIRRORED_REPEAT) and the cube-array layer count
    * create imod and udiv after g4vk_preprocess_nir ran nir_lower_idiv,
    * which keeps them off elk's Gen4 math-box path (wrong for a uniform
    * first operand); lower them the same way (and skip it the same way
    * with G4VK_DEBUG=noidivlower).
    */
   if (progress && st.error == NULL &&
       likely(!(g4vk_debug & G4VK_DEBUG_NOIDIVLOWER))) {
      const nir_lower_idiv_options idiv_opts = { 0 };
      NIR_PASS(_, nir, nir_lower_idiv, &idiv_opts);
   }
   return st.error;
}
