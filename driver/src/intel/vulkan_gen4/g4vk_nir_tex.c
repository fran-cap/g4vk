/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Texture operations Gen4 has no message for, lowered per variant with the
 * sampler state of the draw (G4VK_TS_* / G4VK_TX_* in the key, filled by
 * genX_draw_programs.c texture_key() for shaders with G4VK_SHADER_TEX_EMU):
 *
 * - Cube maps.  Every cube-compatible image has the 2D-array layout
 *   (g4vk_image.c), so every cube lookup is lowered here: the face is
 *   selected in the shader (Vulkan "Cube Map Face Selection"), the LOD is
 *   computed from the derivatives of the direction projected onto that
 *   face, and the face is sampled as a layer of a 2D array (CLAMP address
 *   modes, explicit LOD).  Filtering across a face edge (Vulkan "Cube Map
 *   Edge Handling", seamless) is done in the shader: where the bilinear
 *   footprint of a LINEAR lookup leaves the face, the four texels are
 *   fetched with ld, those outside the face from the adjacent face, a
 *   corner texel as the average of the other three (as the CTS reference,
 *   tcuTexture.cpp getCubeLinearSamples), and blended in the shader.
 *   Inside the face the hardware filters.  Gathers, depth compares and
 *   integer textureLod/textureGrad in vertex shaders of cube maps use the
 *   same texel addressing.
 * - Depth compares on cube and 1D/2D array textures: "1D and 2D arrays are
 *   not supported on [Pre-DevGT]" for sample_c, and cube compares hang G45
 *   (g4vk_nir_lower.c).  Done per texel (Vulkan "Depth Compare Operation"
 *   before "Texel Filtering"): the texels of the filter footprint of one or
 *   two levels are fetched with ld, compared with the reference, and the
 *   results blended with the bilinear and level weights.  No hardware
 *   filtering of R32_FLOAT / R24_UNORM_X8 is involved (the G45 filters
 *   neither; measured, R32_FLOAT with LINEAR returns one texel of the
 *   footprint).
 * - textureGather (all components, depth compares too, offsets): four ld
 *   messages at the bilinear footprint of the base level, with the
 *   sampler's address modes applied in the shader (Gen4 has no gather4).
 * - Integer textureLod/textureGrad in vertex shaders: the SIMD4x2 sample_l
 *   returns wrong texels for integer surfaces (g4vk_nir_lower.c); the level
 *   (NEAREST mipmapping, as integer formats are not linearly filterable)
 *   and the texel are computed in the shader and read with ld.
 * - textureQueryLod (no LOD message in elk for Gen4): from the derivatives.
 *
 * The sampler's mipLodBias, minLod and maxLod are in the key too.
 *
 * This file depends on NIR and the Vulkan headers only (g4vk_nir_tex.h):
 * the lowering-equivalence harness (driver/harness/texemu) compiles it
 * into lavapipe and runs the lowered shaders there.
 */

#include <vulkan/vulkan_core.h>

#include "g4vk_nir_tex.h"

#include "nir_builder.h"
#include "util/u_dynarray.h"

struct tex_emu {
   const uint16_t *swizzles;
   const struct g4vk_tex_key *gk;
   bool vs;
   uint32_t flags;          /* G4VK_TEX_EMU_* */
   uint32_t default_samp;   /* sampler bits when the key has none */
   const char *error;
};

static uint32_t sampler_bits(const struct tex_emu *st,
                             const nir_tex_instr *tex);

static uint32_t
texture_bits(const struct tex_emu *st, const nir_tex_instr *tex)
{
   return tex->texture_index < G4VK_TEX_KEY_SLOTS ?
          st->gk->tex[tex->texture_index] : 0;
}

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
   nir_def_init(&t->instr, &t->def, nir_tex_instr_dest_size(t), 32);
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
   const uint32_t texk = texture_bits(st, tex);
   const uint32_t kind = (samp >> G4VK_IB_SAMPLER_KIND_SHIFT) & 3;
   const uint32_t nch = (texk >> G4VK_IB_TEX_CHANNELS_SHIFT) & 7;
   const uint32_t one = kind == 2;
   /* Depth: the border replaces D, read as (D, 0, 0, 1). */
   const bool depth = texk & G4VK_TX_DEPTH;
   const uint32_t border[4] = {
      one, nch >= 2 && !depth ? one : 0, nch >= 3 && !depth ? one : 0,
      kind != 0 || depth,
   };
   const uint16_t sw = st->swizzles != NULL &&
                       tex->texture_index < G4VK_TEX_KEY_SLOTS ?
                       st->swizzles[tex->texture_index] : 0;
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
   return (texture_bits(st, tex) & G4VK_TX_DEPTH_UNORM) ? nir_fsat(b, ref)
                                                        : ref;
}

static uint32_t
sampler_bits(const struct tex_emu *st, const nir_tex_instr *tex)
{
   const int slot = g4vk_tex_key_slot(st->gk, tex->sampler_index);
   const uint32_t samp = slot >= 0 ? st->gk->samp[slot] : 0;
   return (samp & G4VK_TS_VALID) ? samp : st->default_samp;
}

/* mipLodBias, minLod, maxLod of the sampler (defaults without a key). */
static const float *
sampler_lod(const struct tex_emu *st, const nir_tex_instr *tex)
{
   static const float defaults[3] = { 0.0f, -1000.0f, 1000.0f };
   const int slot = g4vk_tex_key_slot(st->gk, tex->sampler_index);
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

static bool
is_sample_op(nir_texop op)
{
   return op == nir_texop_tex || op == nir_texop_txb ||
          op == nir_texop_txl || op == nir_texop_txd;
}

/* A copy of @tex as @op at explicit LOD @lod with coordinate @coord: every
 * source but the coordinate, comparator, bias, LOD and gradients is kept
 * (texture and sampler references, offsets).  @components of the result.
 */
static nir_def *
emit_sample_l(nir_builder *b, nir_tex_instr *tex, nir_def *coord,
              nir_def *lod, nir_alu_type dest_type, uint32_t components)
{
   uint32_t n_srcs = 2;
   for (uint32_t i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_coord: case nir_tex_src_comparator:
      case nir_tex_src_bias: case nir_tex_src_lod: case nir_tex_src_ddx:
      case nir_tex_src_ddy:
         break;
      default:
         n_srcs++;
      }
   }
   nir_tex_instr *n = tex_like(tex, b->shader, nir_texop_txl, n_srcs);
   n->coord_components = coord->num_components;
   n->dest_type = dest_type;
   uint32_t j = 0;
   for (uint32_t i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_coord: case nir_tex_src_comparator:
      case nir_tex_src_bias: case nir_tex_src_lod: case nir_tex_src_ddx:
      case nir_tex_src_ddy:
         break;
      default:
         n->src[j++] = nir_tex_src_for_ssa(tex->src[i].src_type,
                                           tex->src[i].src.ssa);
      }
   }
   n->src[j++] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   n->src[j] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&n->instr, &n->def, components, 32);
   nir_builder_instr_insert(b, &n->instr);
   return &n->def;
}

static nir_def *
shadow_result(nir_builder *b, const nir_tex_instr *tex, nir_def *r)
{
   return tex->def.num_components == 1 ? r :
      nir_vec4(b, r, nir_imm_float(b, 0.0f), nir_imm_float(b, 0.0f),
               nir_imm_float(b, 1.0f));
}

/* ---------------------------------------------------------------------
 * Level selection (Vulkan "LOD Operation", "Level-of-Detail Selection")
 * --------------------------------------------------------------------- */

struct lod_sel {
   nir_def *d0, *d1;   /* levels read (int); d1 == d0 without LINEAR mips */
   nir_def *f;         /* weight of d1 (float), NULL without LINEAR mips */
   nir_def *mag;       /* bool: lambda' <= 0, the magnification filter */
};

/* The levels a lookup with the shader's @lambda_s (shader bias included,
 * the sampler's not) reads: lambda' = clamp(lambda_s + mipLodBias, minLod,
 * maxLod); NEAREST mipmapping d = ceil(lambda' + 0.5) - 1, LINEAR floor
 * and floor + 1 with the fraction, clamped to the view's @levels.
 */
static void
select_levels(nir_builder *b, const struct tex_emu *st,
              const nir_tex_instr *tex, nir_def *lambda_s, nir_def *levels,
              bool force_nearest_mip, struct lod_sel *ls)
{
   const uint32_t samp = sampler_bits(st, tex);
   const float *sl = sampler_lod(st, tex);
   nir_def *l = nir_fadd_imm(b, lambda_s, sl[0]);
   l = nir_fmin(b, nir_fmax(b, l, nir_imm_float(b, sl[1])),
                nir_imm_float(b, sl[2]));
   ls->mag = nir_fle_imm(b, l, 0.0f);
   nir_def *q = nir_fadd_imm(b, nir_i2f32(b, levels), -1.0f);
   if ((samp & G4VK_TS_MIP_LINEAR) && !force_nearest_mip) {
      nir_def *dl = nir_fmin(b, nir_fmax(b, l, nir_imm_float(b, 0.0f)), q);
      nir_def *d0 = nir_ffloor(b, dl);
      ls->f = nir_fsub(b, dl, d0);
      ls->d0 = nir_f2i32(b, d0);
      ls->d1 = nir_f2i32(b, nir_fmin(b, nir_fadd_imm(b, d0, 1.0f), q));
   } else {
      nir_def *d = nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, l, 0.5f)),
                                -1.0f);
      d = nir_fmin(b, nir_fmax(b, d, nir_imm_float(b, 0.0f)), q);
      ls->d0 = ls->d1 = nir_f2i32(b, d);
      ls->f = NULL;
   }
}

/* Whether the filter of the lookup is LINEAR: the magnification or the
 * minification filter by ls->mag (a constant when both are the same).
 */
static nir_def *
filter_linear(nir_builder *b, uint32_t samp, const struct lod_sel *ls)
{
   const bool mag = samp & G4VK_TS_MAG_LINEAR;
   const bool min = samp & G4VK_TS_MIN_LINEAR;
   if (mag == min)
      return nir_imm_bool(b, mag);
   return mag ? ls->mag : nir_inot(b, ls->mag);
}

/* Size of level @d from the level-0 size: max(size >> d, 1). */
static nir_def *
level_size(nir_builder *b, nir_def *size0, nir_def *d)
{
   return nir_imax(b, nir_ishr(b, size0, d), nir_imm_int(b, 1));
}

/* lambda of a 1D/2D(-array) lookup from gradients @dx, @dy (texels of
 * level 0 after the scaling by @s0): Vulkan "Scale Factor Operation" with
 * rho the larger of the two lengths.
 */
static nir_def *
lambda_from_gradients(nir_builder *b, nir_def *dx, nir_def *dy, nir_def *s0)
{
   nir_def *rx = nir_fmul(b, dx, s0);
   nir_def *ry = nir_fmul(b, dy, s0);
   nir_def *rho = nir_fmax(b, nir_fsqrt(b, nir_fdot(b, rx, rx)),
                           nir_fsqrt(b, nir_fdot(b, ry, ry)));
   return nir_flog2(b, rho);
}

/* ---------------------------------------------------------------------
 * Cube maps on the 2D-array layout
 * --------------------------------------------------------------------- */

/* The major axis of a direction (Vulkan "Cube Map Face Selection"). */
struct cube_sel {
   nir_def *is_x, *is_y, *neg_x, *neg_y, *neg_z;
};

struct cube_coords {
   struct cube_sel sel;
   nir_def *p;              /* the direction (vec3) */
   nir_def *sc, *tc, *ma;   /* ma > 0 */
   nir_def *inv;            /* 1 / ma */
   nir_def *s, *t;          /* face coordinates in [0, 1] */
   nir_def *face;           /* 0 .. 5 (int) */
};

static struct cube_sel
cube_select(nir_builder *b, nir_def *r)
{
   nir_def *rx = nir_channel(b, r, 0), *ry = nir_channel(b, r, 1),
           *rz = nir_channel(b, r, 2);
   nir_def *ax = nir_fabs(b, rx), *ay = nir_fabs(b, ry), *az = nir_fabs(b, rz);
   struct cube_sel sel;
   sel.is_x = nir_iand(b, nir_fge(b, ax, ay), nir_fge(b, ax, az));
   sel.is_y = nir_iand(b, nir_inot(b, sel.is_x), nir_fge(b, ay, az));
   sel.neg_x = nir_flt_imm(b, rx, 0.0f);
   sel.neg_y = nir_flt_imm(b, ry, 0.0f);
   sel.neg_z = nir_flt_imm(b, rz, 0.0f);
   return sel;
}

/* sc, tc and the major axis of @v (a direction or its derivative) for the
 * face @sel selects: +X (-rz, -ry, rx), -X (rz, -ry, -rx), +Y (rx, rz, ry),
 * -Y (rx, -rz, -ry), +Z (rx, -ry, rz), -Z (-rx, -ry, -rz).
 */
static void
cube_project(nir_builder *b, const struct cube_sel *sel, nir_def *v,
             nir_def **sc, nir_def **tc, nir_def **ma)
{
   nir_def *vx = nir_channel(b, v, 0), *vy = nir_channel(b, v, 1),
           *vz = nir_channel(b, v, 2);
   nir_def *sc_x = nir_bcsel(b, sel->neg_x, vz, nir_fneg(b, vz));
   nir_def *sc_z = nir_bcsel(b, sel->neg_z, nir_fneg(b, vx), vx);
   *sc = nir_bcsel(b, sel->is_x, sc_x, nir_bcsel(b, sel->is_y, vx, sc_z));
   nir_def *tc_y = nir_bcsel(b, sel->neg_y, nir_fneg(b, vz), vz);
   *tc = nir_bcsel(b, sel->is_y, tc_y, nir_fneg(b, vy));
   nir_def *ma_x = nir_bcsel(b, sel->neg_x, nir_fneg(b, vx), vx);
   nir_def *ma_y = nir_bcsel(b, sel->neg_y, nir_fneg(b, vy), vy);
   nir_def *ma_z = nir_bcsel(b, sel->neg_z, nir_fneg(b, vz), vz);
   *ma = nir_bcsel(b, sel->is_x, ma_x, nir_bcsel(b, sel->is_y, ma_y, ma_z));
}

static nir_def *
cube_face_index(nir_builder *b, const struct cube_sel *sel)
{
   return nir_bcsel(b, sel->is_x,
                    nir_bcsel(b, sel->neg_x, nir_imm_int(b, 1), nir_imm_int(b, 0)),
                    nir_bcsel(b, sel->is_y,
                              nir_bcsel(b, sel->neg_y, nir_imm_int(b, 3),
                                        nir_imm_int(b, 2)),
                              nir_bcsel(b, sel->neg_z, nir_imm_int(b, 5),
                                        nir_imm_int(b, 4))));
}

/* Face coordinates of the direction @p: s = (sc / ma + 1) / 2, t likewise,
 * clamped to [0, 1 - 2^-20] (inside the face, whatever the address mode
 * of the surface: NEAREST then never leaves it).
 */
static void
cube_coords(nir_builder *b, nir_def *p, struct cube_coords *cc)
{
   cc->p = p;
   cc->sel = cube_select(b, p);
   cube_project(b, &cc->sel, p, &cc->sc, &cc->tc, &cc->ma);
   cc->inv = nir_frcp(b, cc->ma);
   const float top = 1.0f - 1.0f / (1 << 20);
   nir_def *s = nir_fadd_imm(b, nir_fmul_imm(b, nir_fmul(b, cc->sc, cc->inv),
                                             0.5f), 0.5f);
   nir_def *t = nir_fadd_imm(b, nir_fmul_imm(b, nir_fmul(b, cc->tc, cc->inv),
                                             0.5f), 0.5f);
   cc->s = nir_fmin(b, nir_fsat(b, s), nir_imm_float(b, top));
   cc->t = nir_fmin(b, nir_fsat(b, t), nir_imm_float(b, top));
   cc->face = cube_face_index(b, &cc->sel);
}

/* Length in level-0 texels (face size @fsize) of the derivative @dv of the
 * direction, projected onto the face of @cc: d(sc/ma)/2 = (dsc ma - sc
 * dma) / (2 ma^2).
 */
static nir_def *
cube_deriv_texels(nir_builder *b, const struct cube_coords *cc, nir_def *dv,
                  nir_def *fsize)
{
   nir_def *dsc, *dtc, *dma;
   cube_project(b, &cc->sel, dv, &dsc, &dtc, &dma);
   nir_def *k = nir_fmul(b, nir_fmul(b, cc->inv, cc->inv),
                         nir_fmul_imm(b, fsize, 0.5f));
   nir_def *ds = nir_fmul(b, nir_fsub(b, nir_fmul(b, dsc, cc->ma),
                                      nir_fmul(b, cc->sc, dma)), k);
   nir_def *dt = nir_fmul(b, nir_fsub(b, nir_fmul(b, dtc, cc->ma),
                                      nir_fmul(b, cc->tc, dma)), k);
   return nir_fsqrt(b, nir_fadd(b, nir_fmul(b, ds, ds), nir_fmul(b, dt, dt)));
}

/* The shader's lambda of a cube lookup (Vulkan "Scale Factor Operation" on
 * the face coordinates; shader bias included): rho from the derivatives of
 * the direction projected onto the face this invocation selects.  The
 * derivatives of the direction are continuous across face edges, those of
 * the face coordinates are not, so a quad whose pixels select different
 * faces still gets the LOD of each pixel's face.  Vertex shaders: the LOD
 * of an implicit lookup is 0.
 */
static nir_def *
cube_lambda(nir_builder *b, const struct tex_emu *st, nir_tex_instr *tex,
            const struct cube_coords *cc, nir_def *fsize)
{
   if (tex->op == nir_texop_txl)
      return src_or_null(tex, nir_tex_src_lod);
   nir_def *dx, *dy;
   if (tex->op == nir_texop_txd) {
      dx = nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddx), 3);
      dy = nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddy), 3);
   } else if (st->vs) {
      return nir_imm_float(b, 0.0f);
   } else {
      dx = nir_ddx(b, cc->p);
      dy = nir_ddy(b, cc->p);
   }
   nir_def *rho = nir_fmax(b, cube_deriv_texels(b, cc, dx, fsize),
                           cube_deriv_texels(b, cc, dy, fsize));
   nir_def *lambda = nir_flog2(b, rho);
   if (tex->op == nir_texop_txb)
      lambda = nir_fadd(b, lambda, src_or_null(tex, nir_tex_src_bias));
   return lambda;
}

/* Texel (@i, @j) of face @face, one texel outside it on one axis, on the
 * adjacent face (Vulkan "Cube Map Edge Handling"): the direction of the
 * texel's centre on the plane of @face, projected again.  The centre lies
 * half a texel beyond the edge, so the new major axis is that of the
 * adjacent face and the projection lands in its edge row, at the texel
 * the CTS reference picks (tcuTexture.cpp remapCubeEdgeCoords): along the
 * edge the projection scales the position by size / (size + 1), which
 * moves a texel centre by less than half a texel.
 */
/* The direction of face coordinates (@sc, @tc) in [-1, 1] of face @face
 * (the inverse of cube_project with ma = 1).
 */
static nir_def *
face_dir(nir_builder *b, nir_def *face, nir_def *sc, nir_def *tc)
{
   nir_def *one = nir_imm_float(b, 1.0f), *m_one = nir_imm_float(b, -1.0f);
   nir_def *f0 = nir_ieq_imm(b, face, 0), *f1 = nir_ieq_imm(b, face, 1),
           *f2 = nir_ieq_imm(b, face, 2), *f3 = nir_ieq_imm(b, face, 3),
           *f4 = nir_ieq_imm(b, face, 4);
   nir_def *f5 = nir_ieq_imm(b, face, 5);
   nir_def *px = nir_bcsel(b, f0, one, nir_bcsel(b, f1, m_one,
                           nir_bcsel(b, f5, nir_fneg(b, sc), sc)));
   nir_def *py = nir_bcsel(b, f2, one, nir_bcsel(b, f3, m_one, nir_fneg(b, tc)));
   nir_def *pz = nir_bcsel(b, f0, nir_fneg(b, sc),
                 nir_bcsel(b, f1, sc,
                 nir_bcsel(b, f2, tc,
                 nir_bcsel(b, f3, nir_fneg(b, tc),
                 nir_bcsel(b, f4, one, m_one)))));
   return nir_vec3(b, px, py, pz);
}

/* Face coordinate in [-1, 1] of the centre of texel @i: (2i + 1) / size - 1. */
static nir_def *
texel_centre(nir_builder *b, nir_def *i, nir_def *inv_fs)
{
   return nir_fadd_imm(b, nir_fmul(b, nir_fadd_imm(b, nir_fmul_imm(
                          b, nir_i2f32(b, i), 2.0f), 1.0f), inv_fs), -1.0f);
}

static void
cube_remap(nir_builder *b, nir_def *face, nir_def *i, nir_def *j,
           nir_def *size, nir_def *inv_fs, nir_def **rf, nir_def **ri,
           nir_def **rj)
{
   nir_def *sc = texel_centre(b, i, inv_fs);
   nir_def *tc = texel_centre(b, j, inv_fs);
   struct cube_coords cc;
   cube_coords(b, face_dir(b, face, sc, tc), &cc);
   nir_def *last = nir_iadd_imm(b, size, -1);
   nir_def *fs = nir_i2f32(b, size);
   *ri = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc.s, fs))),
                              nir_imm_int(b, 0)), last);
   *rj = nir_imin(b, nir_imax(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc.t, fs))),
                              nir_imm_int(b, 0)), last);
   *rf = cc.face;
}

/* The bilinear footprint of the face coordinates of @cc on a level of
 * @size texels (Vulkan "Texel Selection", (i0, j0), (i1, j0), (i0, j1),
 * (i1, j1)): the texels remapped to the adjacent faces where the
 * footprint leaves the face (only computed when it does), which of them
 * lie outside on both axes (corner), and the weights.  With @lin false
 * (a NEAREST filter of this lookup) the weights select the nearest texel,
 * which is one of the four and inside the face.
 */
struct cube_texels {
   nir_def *face[4], *i[4], *j[4];
   nir_def *corner[4];
   nir_def *wa, *wb;
};

static void
cube_footprint(nir_builder *b, const struct cube_coords *cc, nir_def *size,
               nir_def *lin, struct cube_texels *ct)
{
   nir_def *fs = nir_i2f32(b, size);
   nir_def *u = nir_fadd_imm(b, nir_fmul(b, cc->s, fs), -0.5f);
   nir_def *v = nir_fadd_imm(b, nir_fmul(b, cc->t, fs), -0.5f);
   nir_def *fu = nir_ffloor(b, u), *fv = nir_ffloor(b, v);
   nir_def *i0 = nir_f2i32(b, fu), *j0 = nir_f2i32(b, fv);
   nir_def *i1 = nir_iadd_imm(b, i0, 1), *j1 = nir_iadd_imm(b, j0, 1);
   ct->wa = nir_fsub(b, u, fu);
   ct->wb = nir_fsub(b, v, fv);
   if (!(nir_src_is_const(nir_src_for_ssa(lin)) &&
         nir_src_as_bool(nir_src_for_ssa(lin)))) {
      nir_def *last = nir_iadd_imm(b, size, -1);
      nir_def *ni = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc->s, fs))),
                             last);
      nir_def *nj = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc->t, fs))),
                             last);
      ct->wa = nir_bcsel(b, lin, ct->wa, nir_b2f32(b, nir_ieq(b, ni, i1)));
      ct->wb = nir_bcsel(b, lin, ct->wb, nir_b2f32(b, nir_ieq(b, nj, j1)));
   }

   nir_def *oi0 = nir_ilt_imm(b, i0, 0), *oi1 = nir_ige(b, i1, size);
   nir_def *oj0 = nir_ilt_imm(b, j0, 0), *oj1 = nir_ige(b, j1, size);
   nir_def *ii[4] = { i0, i1, i0, i1 }, *jj[4] = { j0, j0, j1, j1 };
   nir_def *oi[4] = { oi0, oi1, oi0, oi1 }, *oj[4] = { oj0, oj0, oj1, oj1 };
   for (uint32_t k = 0; k < 4; k++)
      ct->corner[k] = nir_iand(b, oi[k], oj[k]);

   nir_def *any = nir_ior(b, nir_ior(b, oi0, oi1), nir_ior(b, oj0, oj1));
   nir_def *rf[4], *ri[4], *rj[4];
   nir_if *nif = nir_push_if(b, any);
   {
      nir_def *inv_fs = nir_frcp(b, fs);
      for (uint32_t k = 0; k < 4; k++) {
         nir_def *f, *i, *j;
         cube_remap(b, cc->face, ii[k], jj[k], size, inv_fs, &f, &i, &j);
         nir_def *out = nir_ior(b, oi[k], oj[k]);
         rf[k] = nir_bcsel(b, out, f, cc->face);
         ri[k] = nir_bcsel(b, out, i, ii[k]);
         rj[k] = nir_bcsel(b, out, j, jj[k]);
      }
   }
   nir_pop_if(b, nif);
   for (uint32_t k = 0; k < 4; k++) {
      ct->face[k] = nir_if_phi(b, rf[k], cc->face);
      ct->i[k] = nir_if_phi(b, ri[k], ii[k]);
      ct->j[k] = nir_if_phi(b, rj[k], jj[k]);
   }
}

/* The four texels of @ct at level @d, layer face + @layer_base. */
static void
cube_fetch4(nir_builder *b, const nir_tex_instr *tex,
            const struct cube_texels *ct, nir_def *layer_base, nir_def *d,
            nir_def *v[4])
{
   for (uint32_t k = 0; k < 4; k++) {
      nir_def *layer = nir_iadd(b, ct->face[k], layer_base);
      v[k] = emit_txf(b, tex, nir_vec3(b, ct->i[k], ct->j[k], layer), d);
   }
}

/* A corner texel (outside the face on both axes) is the average of the
 * other three (tcuTexture.cpp getCubeLinearSamples; at most one is).
 */
static void
cube_fix_corner(nir_builder *b, const struct cube_texels *ct, nir_def *v[4])
{
   nir_def *sum = nir_fadd(b, nir_fadd(b, v[0], v[1]), nir_fadd(b, v[2], v[3]));
   for (uint32_t k = 0; k < 4; k++) {
      nir_def *avg = nir_fmul_imm(b, nir_fsub(b, sum, v[k]), 1.0f / 3.0f);
      v[k] = nir_bcsel(b, ct->corner[k], avg, v[k]);
   }
}

static nir_def *
bilinear(nir_builder *b, nir_def *v[4], nir_def *wa, nir_def *wb)
{
   return nir_flrp(b, nir_flrp(b, v[0], v[1], wa), nir_flrp(b, v[2], v[3], wa),
                   wb);
}

/* Seamless bilinear filtering of level @d of a cube face (float formats). */
static nir_def *
cube_bilinear(nir_builder *b, const nir_tex_instr *tex,
              const struct cube_coords *cc, nir_def *size0,
              nir_def *layer_base, nir_def *d)
{
   struct cube_texels ct;
   cube_footprint(b, cc, level_size(b, size0, d), nir_imm_true(b), &ct);
   nir_def *v[4];
   cube_fetch4(b, tex, &ct, layer_base, d, v);
   cube_fix_corner(b, &ct, v);
   return bilinear(b, v, ct.wa, ct.wb);
}

/* Per-texel depth compare of level @d of a cube face. */
static nir_def *
cube_compare_level(nir_builder *b, const nir_tex_instr *tex, uint32_t samp,
                   const struct cube_coords *cc, nir_def *size0,
                   nir_def *layer_base, nir_def *d, nir_def *lin,
                   nir_def *ref)
{
   const uint32_t op = (samp >> G4VK_TS_CMP_OP_SHIFT) & 7;
   nir_def *size = level_size(b, size0, d);
   if (!(samp & (G4VK_TS_MAG_LINEAR | G4VK_TS_MIN_LINEAR))) {
      /* NEAREST: one texel, always inside the face. */
      nir_def *fs = nir_i2f32(b, size);
      nir_def *last = nir_iadd_imm(b, size, -1);
      nir_def *i = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc->s, fs))),
                            last);
      nir_def *j = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc->t, fs))),
                            last);
      nir_def *texel = emit_txf(b, tex, nir_vec3(b, i, j,
                                                 nir_iadd(b, cc->face, layer_base)),
                                d);
      return compare(b, op, ref, nir_channel(b, texel, 0));
   }
   struct cube_texels ct;
   cube_footprint(b, cc, size, lin, &ct);
   nir_def *v[4];
   cube_fetch4(b, tex, &ct, layer_base, d, v);
   for (uint32_t k = 0; k < 4; k++)
      v[k] = compare(b, op, ref, nir_channel(b, v[k], 0));
   cube_fix_corner(b, &ct, v);
   return bilinear(b, v, ct.wa, ct.wb);
}

/* textureQueryLod of a cube (FS): x the level accessed, y lambda with the
 * sampler bias (as lower_query_lod), from the derivatives of the selected
 * face's coordinates.
 */
static nir_def *
cube_query_lod(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex,
               const struct cube_coords *cc, nir_def *fsize0)
{
   const uint32_t samp = sampler_bits(st, tex);
   nir_def *dx = nir_ddx(b, cc->p), *dy = nir_ddy(b, cc->p);
   nir_def *rho = nir_fmax(b, cube_deriv_texels(b, cc, dx, fsize0),
                           cube_deriv_texels(b, cc, dy, fsize0));
   const float *sl = sampler_lod(st, tex);
   nir_def *lambda = nir_fadd_imm(b, nir_flog2(b, rho), sl[0]);
   nir_def *levels = nir_i2f32(b, emit_levels(b, tex));
   nir_def *dl = nir_fmin(b, nir_fmax(b, lambda, nir_imm_float(b, sl[1])),
                          nir_imm_float(b, sl[2]));
   if (!(samp & G4VK_TS_MIP_LINEAR))
      dl = nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, dl, 0.5f)), -1.0f);
   nir_def *x = nir_fmin(b, nir_fmax(b, dl, nir_imm_float(b, 0.0f)),
                         nir_fadd_imm(b, levels, -1.0f));
   return nir_vec2(b, x, lambda);
}

/* ---------------------------------------------------------------------
 * Cube views of the native cube layout
 *
 * Cube-compatible images with six layers of square power-of-two faces in
 * a colour format that is neither integer nor compressed keep the Gen4
 * cube layout (g4vk_image.c g4vk_image_native_cube), and full cube views
 * of them are sampled by the hardware, seamless, one message per lookup.
 * Two lookups on them are emulated: gathers (no gather4 on Gen4) and
 * filtered lookups of a view with a base level > 0 or fewer levels than
 * the image (G4VK_TX_CUBE_BASE: Surface Min LOD and a reduced MIP count
 * give wrong linear filtering across the face edges, docs/research/07 D8,
 * measured on the X200s).  Both read texels by direction: sample_l at the
 * direction of the texel's centre, through a fetch-class SAMPLER_STATE
 * (NEAREST, no LOD bias or clamp, genX_draw_bindings.c pack_sampler), so
 * the hardware selects the texel's face; the footprint and its corner are
 * those of the 2D-array path (cube_footprint, cube_fix_corner).
 * --------------------------------------------------------------------- */

/* Texel at the direction @dir, level @lod, through sampler @sampler. */
static nir_def *
native_fetch(nir_builder *b, const nir_tex_instr *tex, uint32_t sampler,
             nir_def *dir, nir_def *lod)
{
   nir_tex_instr *t = tex_like(tex, b->shader, nir_texop_txl, 2);
   t->sampler_dim = GLSL_SAMPLER_DIM_CUBE;
   t->is_array = false;
   t->is_shadow = false;
   t->sampler_index = sampler;
   t->coord_components = 3;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, dir);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* The four texels of @ct (on a level of @size texels) at level @d. */
static void
native_fetch4(nir_builder *b, const nir_tex_instr *tex, uint32_t sampler,
              const struct cube_texels *ct, nir_def *size, nir_def *d,
              nir_def *v[4])
{
   nir_def *inv_fs = nir_frcp(b, nir_i2f32(b, size));
   nir_def *lod = nir_i2f32(b, d);
   for (uint32_t k = 0; k < 4; k++) {
      nir_def *dir = face_dir(b, ct->face[k], texel_centre(b, ct->i[k], inv_fs),
                              texel_centre(b, ct->j[k], inv_fs));
      v[k] = native_fetch(b, tex, sampler, dir, lod);
   }
}

static bool
lower_cube_native(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const bool is_float =
      nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
   const bool gather = tex->op == nir_texop_tg4;
   const bool base = texture_bits(st, tex) & G4VK_TX_CUBE_BASE;
   const bool lin = samp & (G4VK_TS_MAG_LINEAR | G4VK_TS_MIN_LINEAR);
   if (tex->op != nir_texop_lod && !gather &&
       !(base && lin && is_float && !tex->is_shadow &&
         is_sample_op(tex->op) && tex->backend_flags != 0))
      return false;   /* the hardware lookup, unchanged */

   b->cursor = nir_before_instr(&tex->instr);
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0) {
      st->error = "a cube lookup without coordinates";
      return false;
   }
   struct cube_coords cc;
   cube_coords(b, nir_trim_vector(b, tex->src[ci].src.ssa, 3), &cc);
   nir_def *size0 = nir_channel(b, emit_txs(b, tex, nir_imm_int(b, 0)), 0);
   nir_def *fsize0 = nir_i2f32(b, size0);

   if (tex->op == nir_texop_lod) {
      nir_def_replace(&tex->def, cube_query_lod(b, st, tex, &cc, fsize0));
      return true;
   }
   struct cube_texels ct;
   nir_def *v[4];
   if (gather) {
      /* (Depth formats have the 2D-array layout: no compare here.) */
      cube_footprint(b, &cc, size0, nir_imm_true(b), &ct);
      native_fetch4(b, tex, tex->sampler_index, &ct, size0, nir_imm_int(b, 0), v);
      for (uint32_t k = 0; k < 4; k++)
         v[k] = nir_channel(b, v[k], tex->component);
      cube_fix_corner(b, &ct, v);
      nir_def_replace(&tex->def, nir_vec4(b, v[2], v[3], v[1], v[0]));
      return true;
   }

   /* A view with a base level > 0, LINEAR: one or two levels filtered in
    * the shader from texels read by direction (the fetch-class entry of
    * this lookup's sampler, g4vk_nir_lower.c).
    */
   const uint32_t fetch = tex->backend_flags - 1;
   nir_def *levels = emit_levels(b, tex);
   nir_def *lambda = cube_lambda(b, st, tex, &cc, fsize0);
   struct lod_sel ls;
   select_levels(b, st, tex, lambda, levels, false, &ls);
   nir_def *flin = filter_linear(b, samp, &ls);
   nir_def *r[2];
   nir_def *d[2] = { ls.d0, ls.d1 };
   for (uint32_t n = 0; n < (ls.f != NULL ? 2u : 1u); n++) {
      nir_def *size = level_size(b, size0, d[n]);
      cube_footprint(b, &cc, size, flin, &ct);
      native_fetch4(b, tex, fetch, &ct, size, d[n], v);
      cube_fix_corner(b, &ct, v);
      r[n] = bilinear(b, v, ct.wa, ct.wb);
   }
   nir_def *res = ls.f != NULL ? nir_flrp(b, r[0], r[1], ls.f) : r[0];
   nir_def_replace(&tex->def, nir_trim_vector(b, res, tex->def.num_components));
   return true;
}

/* Cube-map lookups (see the top of the file).  @tex is turned into a 2D
 * array lookup or replaced.
 */
static bool
lower_cube(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   if (!(texture_bits(st, tex) & G4VK_TX_CUBE_ARRAY))
      return lower_cube_native(b, st, tex);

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
   if (!is_sample_op(tex->op) && tex->op != nir_texop_tg4 &&
       tex->op != nir_texop_lod) {
      st->error = "this texture operation on a cube map";
      return false;
   }

   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0) {
      st->error = "a cube lookup without coordinates";
      return false;
   }
   nir_def *coord = tex->src[ci].src.ssa;
   const uint32_t samp = sampler_bits(st, tex);
   const bool is_float =
      nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;

   struct cube_coords cc;
   cube_coords(b, nir_trim_vector(b, coord, 3), &cc);
   nir_def *size = emit_txs(b, tex, nir_imm_int(b, 0));
   nir_def *size0 = nir_channel(b, size, 0);
   nir_def *fsize0 = nir_i2f32(b, size0);
   nir_def *layer_base = nir_imm_int(b, 0);
   if (cube_array && tex->op != nir_texop_lod) {
      /* Vulkan: the cube index is round(q) clamped to the cubes
       * (textureQueryLod has no array coordinate).
       */
      nir_def *cubes = nir_udiv_imm(b, nir_channel(b, size, 2), 6);
      nir_def *q = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(
                                 b, nir_channel(b, coord, 3), 0.5f)));
      q = nir_imin(b, nir_imax(b, q, nir_imm_int(b, 0)),
                   nir_iadd_imm(b, cubes, -1));
      layer_base = nir_imul_imm(b, q, 6);
   }

   if (tex->op == nir_texop_lod) {
      nir_def_replace(&tex->def, cube_query_lod(b, st, tex, &cc, fsize0));
      return true;
   }

   if (tex->op == nir_texop_tg4) {
      /* textureGather: the four texels of the bilinear footprint of the
       * base level, across the face edges, in gather order (i0, j1),
       * (i1, j1), (i1, j0), (i0, j0) (tcuTexture.cpp
       * TextureCubeView::gather; a depth compare compares the gathered
       * depths, a corner one averaged first).
       */
      struct cube_texels ct;
      cube_footprint(b, &cc, size0, nir_imm_true(b), &ct);
      nir_def *v[4];
      cube_fetch4(b, tex, &ct, layer_base, nir_imm_int(b, 0), v);
      nir_def *ref = src_or_null(tex, nir_tex_src_comparator);
      const uint32_t comp = ref != NULL ? 0 : tex->component;
      for (uint32_t k = 0; k < 4; k++)
         v[k] = nir_channel(b, v[k], comp);
      if (is_float)
         cube_fix_corner(b, &ct, v);
      else {
         /* Integer formats: the average in integers (rounded down). */
         nir_def *sum = nir_iadd(b, nir_iadd(b, v[0], v[1]),
                                 nir_iadd(b, v[2], v[3]));
         for (uint32_t k = 0; k < 4; k++)
            v[k] = nir_bcsel(b, ct.corner[k],
                             nir_idiv(b, nir_isub(b, sum, v[k]),
                                      nir_imm_int(b, 3)), v[k]);
      }
      if (ref != NULL) {
         ref = shadow_ref(b, st, tex, ref);
         for (uint32_t k = 0; k < 4; k++)
            v[k] = compare(b, (samp >> G4VK_TS_CMP_OP_SHIFT) & 7, ref, v[k]);
      }
      nir_def_replace(&tex->def, nir_vec4(b, v[2], v[3], v[1], v[0]));
      return true;
   }

   nir_def *levels = emit_levels(b, tex);
   nir_def *lambda = cube_lambda(b, st, tex, &cc, fsize0);

   if (tex->is_shadow) {
      /* Per-texel compares (Vulkan "Depth Compare Operation" before
       * filtering), one or two levels, across the face edges.
       */
      const int ri = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
      if (ri < 0) {
         st->error = "a depth compare without a reference";
         return false;
      }
      nir_def *ref = shadow_ref(b, st, tex, tex->src[ri].src.ssa);
      struct lod_sel ls;
      select_levels(b, st, tex, lambda, levels, false, &ls);
      nir_def *lin = filter_linear(b, samp, &ls);
      nir_def *r = cube_compare_level(b, tex, samp, &cc, size0, layer_base,
                                      ls.d0, lin, ref);
      if (ls.f != NULL) {
         nir_def *r1 = cube_compare_level(b, tex, samp, &cc, size0,
                                          layer_base, ls.d1, lin, ref);
         r = nir_flrp(b, r, r1, ls.f);
      }
      nir_def_replace(&tex->def, shadow_result(b, tex, r));
      return true;
   }

   if (!is_float && st->vs) {
      /* Integer lookups in a vertex shader: NEAREST level and texel read
       * with ld (the VS's sample_l is wrong for integer surfaces at a
       * non-zero LOD, g4vk_nir_lower.c).
       */
      struct lod_sel ls;
      select_levels(b, st, tex, lambda, levels, true, &ls);
      nir_def *sz = level_size(b, size0, ls.d0);
      nir_def *fs = nir_i2f32(b, sz);
      nir_def *last = nir_iadd_imm(b, sz, -1);
      nir_def *i = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc.s, fs))),
                            last);
      nir_def *j = nir_imin(b, nir_f2i32(b, nir_ffloor(b, nir_fmul(b, cc.t, fs))),
                            last);
      nir_def *texel = emit_txf(b, tex, nir_vec3(b, i, j,
                                                 nir_iadd(b, cc.face, layer_base)),
                                ls.d0);
      nir_def_replace(&tex->def,
                      nir_trim_vector(b, texel, tex->def.num_components));
      return true;
   }

   /* The hardware lookup inside the face: an explicit LOD (the sampler
    * adds its bias and clamps, as for any sample_l), CLAMP address modes
    * (genX_draw_bindings.c pack_sampler).
    */
   nir_def *hw_coord = nir_vec3(b, cc.s, cc.t,
                                nir_i2f32(b, nir_iadd(b, cc.face, layer_base)));
   const uint32_t ncomp = tex->def.num_components;
   if (!is_float || !(samp & (G4VK_TS_MAG_LINEAR | G4VK_TS_MIN_LINEAR))) {
      /* NEAREST (and integer formats): the texel is inside the face. */
      nir_def_replace(&tex->def, emit_sample_l(b, tex, hw_coord, lambda,
                                               tex->dest_type, ncomp));
      return true;
   }

   /* LINEAR: the footprint leaves the face within half a texel of an edge
    * at the coarser level read; there the lookup is filtered in the
    * shader (seamless), elsewhere by the hardware.  The edge band is that
    * of level d0 + 1 also with NEAREST mipmapping: at a lambda' of k + 0.5
    * Vulkan reads level k and a sampler that rounds half up reads k + 1
    * (llvmpipe does; measured in the harness, min_lod.linear_nearest).
    */
   struct lod_sel ls;
   select_levels(b, st, tex, lambda, levels, false, &ls);
   nir_def *lin = filter_linear(b, samp, &ls);
   nir_def *near;
   if (st->flags & G4VK_TEX_EMU_CUBE_SOFT) {
      near = lin;
   } else {
      nir_def *dc = nir_imin(b, nir_iadd_imm(b, ls.d0, 1),
                             nir_iadd_imm(b, levels, -1));
      nir_def *fc = nir_i2f32(b, level_size(b, size0, dc));
      nir_def *us = nir_fmul(b, cc.s, fc), *vt = nir_fmul(b, cc.t, fc);
      nir_def *hi = nir_fadd_imm(b, fc, -0.5f);
      nir_def *edge = nir_ior(b, nir_ior(b, nir_flt_imm(b, us, 0.5f),
                                         nir_flt(b, hi, us)),
                              nir_ior(b, nir_flt_imm(b, vt, 0.5f),
                                      nir_flt(b, hi, vt)));
      near = nir_iand(b, lin, edge);
   }
   nir_def *soft, *hard;
   nir_if *nif = nir_push_if(b, near);
   {
      soft = cube_bilinear(b, tex, &cc, size0, layer_base, ls.d0);
      if (ls.f != NULL) {
         nir_def *soft1 = cube_bilinear(b, tex, &cc, size0, layer_base, ls.d1);
         soft = nir_flrp(b, soft, soft1, ls.f);
      }
      soft = nir_trim_vector(b, soft, ncomp);
   }
   nir_push_else(b, nif);
   {
      hard = emit_sample_l(b, tex, hw_coord, lambda, tex->dest_type, ncomp);
   }
   nir_pop_if(b, nif);
   nir_def_replace(&tex->def, nir_if_phi(b, soft, hard));
   return true;
}

/* ---------------------------------------------------------------------
 * Depth compares of 1D/2D arrays
 * --------------------------------------------------------------------- */

/* Unclamped lambda (shader bias included, the sampler's not) of a 1D/2D
 * array lookup.
 */
static nir_def *
array_lambda(nir_builder *b, const struct tex_emu *st, nir_tex_instr *tex,
             nir_def *s0)
{
   const uint32_t dims = tex_dims(tex);
   if (tex->op == nir_texop_txl)
      return src_or_null(tex, nir_tex_src_lod);
   if (tex->op == nir_texop_txd) {
      return lambda_from_gradients(
         b, nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddx), dims),
         nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddy), dims), s0);
   }
   nir_def *bias = tex->op == nir_texop_txb ?
      src_or_null(tex, nir_tex_src_bias) : nir_imm_float(b, 0.0f);
   if (st->vs)
      return bias;
   nir_def *uv = nir_trim_vector(b, src_or_null(tex, nir_tex_src_coord), dims);
   return nir_fadd(b, lambda_from_gradients(b, nir_ddx(b, uv), nir_ddy(b, uv),
                                            s0), bias);
}

/* Layer index of an array lookup: round, clamp to the layers. */
static nir_def *
array_layer(nir_builder *b, nir_def *l, nir_def *layers)
{
   nir_def *i = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, l, 0.5f)));
   return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)),
                   nir_iadd_imm(b, layers, -1));
}

/* Per-texel compare of level @d of a 1D/2D array: the bilinear footprint
 * (two texels in 1D) with the sampler's address modes and offsets, each
 * texel compared (the border depth outside a CLAMP_TO_BORDER axis), the
 * results blended; NEAREST weights select the nearest texel.
 */
static nir_def *
array_compare_level(nir_builder *b, const struct tex_emu *st,
                    nir_tex_instr *tex, nir_def *coord, nir_def *offset,
                    nir_def *size0, nir_def *layer, nir_def *d,
                    nir_def *lin, nir_def *ref)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t op = (samp >> G4VK_TS_CMP_OP_SHIFT) & 7;
   const uint32_t dims = tex_dims(tex);
   const bool any_linear = samp & (G4VK_TS_MAG_LINEAR | G4VK_TS_MIN_LINEAR);
   nir_def *border = nir_channel(b, border_value(b, st, tex, false), 0);

   nir_def *base[2] = { NULL, NULL }, *w[2] = { NULL, NULL },
           *size[2] = { NULL, NULL };
   for (uint32_t a = 0; a < dims; a++) {
      size[a] = level_size(b, nir_channel(b, size0, a), d);
      nir_def *fs = nir_i2f32(b, size[a]);
      nir_def *x = nir_fmul(b, nir_channel(b, coord, a), fs);
      nir_def *off = offset != NULL ? nir_channel(b, offset, a) : NULL;
      nir_def *n = nir_f2i32(b, nir_ffloor(b, x));
      if (off != NULL)
         n = nir_iadd(b, n, off);
      if (!any_linear) {
         base[a] = n;
         w[a] = NULL;
         continue;
      }
      nir_def *u = nir_fadd_imm(b, x, -0.5f);
      nir_def *fu = nir_ffloor(b, u);
      base[a] = nir_f2i32(b, fu);
      if (off != NULL)
         base[a] = nir_iadd(b, base[a], off);
      w[a] = nir_bcsel(b, lin, nir_fsub(b, u, fu),
                       nir_b2f32(b, nir_ieq(b, n, nir_iadd_imm(b, base[a], 1))));
   }

   const uint32_t count = any_linear ? 1u << dims : 1;
   nir_def *v[4] = { NULL, NULL, NULL, NULL };
   for (uint32_t k = 0; k < count; k++) {
      nir_def *oob = nir_imm_false(b);
      nir_def *ic[3];
      for (uint32_t a = 0; a < dims; a++) {
         nir_def *i = nir_iadd_imm(b, base[a], (k >> a) & 1);
         const uint32_t mode = (samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7;
         ic[a] = wrap(b, i, size[a], mode, &oob);
      }
      ic[dims] = layer;
      nir_def *texel = emit_txf(b, tex, nir_vec(b, ic, dims + 1), d);
      nir_def *depth = nir_bcsel(b, oob, border, nir_channel(b, texel, 0));
      v[k] = compare(b, op, ref, depth);
   }
   if (!any_linear)
      return v[0];
   if (dims == 1)
      return nir_flrp(b, v[0], v[1], w[0]);
   return bilinear(b, v, w[0], w[1]);
}

/* Depth compare of a 1D/2D array texture (lookups through Gen4's sample_c
 * are not possible on arrays): per texel, one or two levels.
 */
static bool
lower_array_shadow(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
   if (ci < 0) {
      st->error = "a depth compare without a reference";
      return false;
   }
   const uint32_t dims = tex_dims(tex);
   nir_def *coord = src_or_null(tex, nir_tex_src_coord);
   nir_def *offset = src_or_null(tex, nir_tex_src_offset);
   nir_def *ref = shadow_ref(b, st, tex, tex->src[ci].src.ssa);

   nir_def *size0 = emit_txs(b, tex, nir_imm_int(b, 0));
   nir_def *s0 = nir_i2f32(b, nir_trim_vector(b, size0, dims));
   nir_def *layer = array_layer(b, nir_channel(b, coord, dims),
                                nir_channel(b, size0, dims));
   nir_def *lambda = array_lambda(b, st, tex, s0);
   struct lod_sel ls;
   select_levels(b, st, tex, lambda, emit_levels(b, tex), false, &ls);
   nir_def *lin = filter_linear(b, samp, &ls);
   nir_def *r = array_compare_level(b, st, tex, coord, offset, size0, layer,
                                    ls.d0, lin, ref);
   if (ls.f != NULL) {
      nir_def *r1 = array_compare_level(b, st, tex, coord, offset, size0,
                                        layer, ls.d1, lin, ref);
      r = nir_flrp(b, r, r1, ls.f);
   }
   nir_def_replace(&tex->def, shadow_result(b, tex, r));
   return true;
}

/* ---------------------------------------------------------------------
 * Gathers, VS integer LODs and LOD queries of the other types
 * --------------------------------------------------------------------- */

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
         /* textureGatherOffsets: component k is the (i0, j0) texel of the
          * footprint moved by offset k (nir_lower_tex lower_tg4_offsets).
          * elk lowers explicit offsets before this pass, so in the driver
          * only the harness reaches this.
          */
         nir_def *i = nir_tex_instr_has_explicit_tg4_offsets(tex) ?
            nir_iadd_imm(b, base[a], tex->tg4_offsets[k][a]) :
            nir_iadd_imm(b, base[a], d[k][a]);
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
      lod = lambda_from_gradients(b, nir_trim_vector(b, dx, dims),
                                  nir_trim_vector(b, dy, dims), s0);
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

/* textureQueryLod (FS) of 1D/2D/3D textures and arrays: x the clamped LOD,
 * y the computed one (cube maps: lower_cube).
 */
static bool
lower_query_lod(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t dims = tex_dims(tex);
   nir_def *coord = nir_trim_vector(b, src_or_null(tex, nir_tex_src_coord),
                                    dims);
   nir_def *s0 = nir_i2f32(b, nir_trim_vector(b, emit_txs(b, tex,
                                                         nir_imm_int(b, 0)),
                                              dims));
   const float *sl = sampler_lod(st, tex);
   nir_def *lambda = nir_fadd_imm(b, lambda_from_gradients(b, nir_ddx(b, coord),
                                                           nir_ddy(b, coord), s0),
                                  sl[0]);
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

/* A float 3D lookup whose sampler clamps only R to the border (the
 * hardware samples R clamped to the edge, emit_samplers): the border
 * colour blended in by the part of the filter footprint outside [0, 1]
 * along R (level 0 depth; NEAREST: all or nothing).
 */
static nir_def *
r_border_blend(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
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
   return nir_flrp(b, border, texel, inside);
}

static bool
lower_3d_r_border(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   nir_def *res = r_border_blend(b, st, tex);
   nir_def_rewrite_uses_after(&tex->def, res);
   return true;
}

/* ---------------------------------------------------------------------
 * Wrapped explicit-LOD lookups of non-power-of-two textures
 *
 * On the X200s (hw-int11), textureLod of non-power-of-two REPEAT textures
 * with LINEAR minification differed from the reference where the bilinear
 * footprint at a level above 0 crosses the wrap edge, with coordinates
 * inside [0, 1) (texture.explicit_lod.2d.sizes.{3x7,31x55,57x35}.*_repeat;
 * 3x7 at LOD 1: level 1 is 1x3, rows 2 and 0 blended 0.427/0.573 against
 * an allowed 0.4275-0.447 / 0.553-0.5725).  The sampler discards the
 * integer part of the coordinate and steps to the texel on the other side
 * of the edge (G45 PRM Vol. 4, 4.2.4.1 TEXCOORDMODE_WRAP) with a precision
 * that is short for a size that is not a power of two.  The PRM describes
 * one address unit for TCX/TCY/TCZ of every surface type, so 1D, 2D, 3D
 * and 1D/2D arrays are treated alike.
 *
 * Lowered: textureLod (LOD not constant 0) and textureGrad of float
 * textures whose view is not a power of two (G4VK_TX_NPOT), with LINEAR
 * minification and REPEAT or MIRRORED_REPEAT on an axis.  Where the
 * footprint of a level read (d0, and d0 + 1 for a sampler that rounds a
 * NEAREST level up, as on the cube path) comes within half a texel of a
 * wrap edge of a non-power-of-two axis, the lookup is filtered in the
 * shader: 2, 4 or 8 texels per level read with ld, the address modes
 * applied with integer arithmetic per level (wrap()), the border colour for
 * CLAMP_TO_BORDER axes, LINEAR mipmapping across two levels.  Elsewhere,
 * and for magnified or NEAREST-filtered pixels, the original hardware
 * lookup runs unchanged.  Implicit-LOD lookups are not lowered: the same
 * sizes, filters and wrap modes pass texture.filtering.2d on the X200s.
 * --------------------------------------------------------------------- */

/* Whether @mode wraps (REPEAT, MIRRORED_REPEAT). */
static bool
mode_wraps(uint32_t mode)
{
   return mode == VK_SAMPLER_ADDRESS_MODE_REPEAT ||
          mode == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
}

/* Whether the footprint at @x (texels of a level of @fs texels, offsets
 * included) crosses a wrap edge of @mode: within half a texel of a
 * multiple of the size (REPEAT) or of the mirror points (MIRRORED_REPEAT).
 */
static nir_def *
wrap_edge(nir_builder *b, nir_def *x, nir_def *fs, uint32_t mode)
{
   const bool mirror = mode == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
   nir_def *p = mirror ? nir_fmul_imm(b, fs, 2.0f) : fs;
   nir_def *xr = nir_fsub(b, x, nir_fmul(b, p, nir_ffloor(b, nir_fdiv(b, x, p))));
   if (mirror)
      xr = nir_fsub(b, fs, nir_fabs(b, nir_fsub(b, xr, fs)));
   return nir_ior(b, nir_flt_imm(b, xr, 0.5f),
                  nir_flt(b, nir_fadd_imm(b, fs, -0.5f), xr));
}

/* @w rounded to G4VK_TEX_EMU_WEIGHT_BITS fraction bits with
 * G4VK_TEX_EMU_QUANTIZE, else @w.  The explicit-LOD verifier of the CTS
 * accepts a texel weight only at the floor or ceiling of the unnormalized
 * coordinate on the subTexelPrecisionBits grid (and the level weight on the
 * mipmapPrecisionBits grid); an exact weight between two steps fails
 * (hw-int14, explicit_lod.2d.sizes.31x55/57x35 *_repeat).
 */
static nir_def *
quantize_weight(nir_builder *b, const struct tex_emu *st, nir_def *w)
{
   if (!(st->flags & G4VK_TEX_EMU_QUANTIZE))
      return w;
   const float s = (float)(1u << G4VK_TEX_EMU_WEIGHT_BITS);
   return nir_fmul_imm(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, w, s), 0.5f)),
                       1.0f / s);
}

/* LINEAR filtering of level @d of a 1D/2D/3D(-array) float texture with
 * texel reads: the 2^dims texels of the footprint, the sampler's address
 * modes per axis, the border colour outside CLAMP_TO_BORDER axes.
 */
static nir_def *
wrap_filter_level(nir_builder *b, const struct tex_emu *st,
                  const nir_tex_instr *tex, nir_def *coord, nir_def *offset,
                  nir_def *size0, nir_def *layer, nir_def *d)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t dims = tex_dims(tex);
   const bool depth = texture_bits(st, tex) & G4VK_TX_DEPTH;
   nir_def *border = border_value(b, st, tex, false);
   nir_def *base[3], *w[3], *size[3];
   for (uint32_t a = 0; a < dims; a++) {
      size[a] = level_size(b, nir_channel(b, size0, a), d);
      nir_def *u = nir_fadd_imm(b, nir_fmul(b, nir_channel(b, coord, a),
                                            nir_i2f32(b, size[a])), -0.5f);
      nir_def *fu = nir_ffloor(b, u);
      w[a] = quantize_weight(b, st, nir_fsub(b, u, fu));
      base[a] = nir_f2i32(b, fu);
      if (offset != NULL)
         base[a] = nir_iadd(b, base[a], nir_channel(b, offset, a));
   }
   nir_def *v[8];
   const uint32_t count = 1u << dims;
   for (uint32_t k = 0; k < count; k++) {
      nir_def *oob = nir_imm_false(b);
      nir_def *ic[4];
      for (uint32_t a = 0; a < dims; a++) {
         const uint32_t mode = (samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7;
         ic[a] = wrap(b, nir_iadd_imm(b, base[a], (k >> a) & 1), size[a], mode,
                      &oob);
      }
      uint32_t n = dims;
      if (layer != NULL)
         ic[n++] = layer;
      nir_def *t = emit_txf(b, tex, nir_vec(b, ic, n), d);
      if (depth) {
         /* Depth views read as (D, 0, 0, 1). */
         t = nir_vec4(b, nir_channel(b, t, 0), nir_imm_float(b, 0.0f),
                      nir_imm_float(b, 0.0f), nir_imm_float(b, 1.0f));
      }
      v[k] = nir_bcsel(b, oob, border, t);
   }
   /* Axis 0 first, then 1, then 2. */
   for (uint32_t a = 0; a < dims; a++) {
      const uint32_t step = 1u << a;
      for (uint32_t k = 0; k < count; k += 2 * step)
         v[k] = nir_flrp(b, v[k], v[k + step], w[a]);
   }
   return v[0];
}

/* Whether a float 3D lookup's sampler clamps only R to the border
 * (lower_3d_r_border).
 */
static bool
needs_3d_r_border(const struct tex_emu *st, const nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t w = (samp >> G4VK_TS_WRAP_SHIFT) & 0x1ff;
   const uint32_t border = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
   return tex->sampler_dim == GLSL_SAMPLER_DIM_3D &&
          (samp & G4VK_TS_VALID) && (w >> 6) == border &&
          (w & 7) != border && ((w >> 3) & 7) != border;
}

/* See the top of this section.  false: @tex is not changed. */
static bool
lower_npot_wrap(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   const uint32_t samp = sampler_bits(st, tex);
   const uint32_t dims = tex_dims(tex);
   const bool soft = st->flags & G4VK_TEX_EMU_CUBE_SOFT;
   /* No state (the compile check at shader creation): the longest code. */
   const int slot = g4vk_tex_key_slot(st->gk, tex->sampler_index);
   const bool stateless = slot < 0 || !(st->gk->samp[slot] & G4VK_TS_VALID);
   uint32_t wrapped = 0;
   for (uint32_t a = 0; a < dims; a++) {
      if (mode_wraps((samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7))
         wrapped |= 1u << a;
   }
   if (!(samp & G4VK_TS_MIN_LINEAR) || wrapped == 0 ||
       (!(texture_bits(st, tex) & G4VK_TX_NPOT) && !stateless && !soft) ||
       nir_tex_instr_src_index(tex, nir_tex_src_min_lod) >= 0)
      return false;
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0)
      return false;

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *coord = tex->src[ci].src.ssa;
   nir_def *proj = src_or_null(tex, nir_tex_src_projector);
   nir_def *offset = src_or_null(tex, nir_tex_src_offset);
   nir_def *uv = nir_trim_vector(b, coord, dims);
   if (proj != NULL)
      uv = nir_fdiv(b, uv, proj);

   nir_def *size0 = emit_txs(b, tex, nir_imm_int(b, 0));
   nir_def *levels = emit_levels(b, tex);
   nir_def *layer = tex->is_array ?
      array_layer(b, nir_channel(b, coord, dims), nir_channel(b, size0, dims)) :
      NULL;
   nir_def *lambda;
   if (tex->op == nir_texop_txl) {
      lambda = src_or_null(tex, nir_tex_src_lod);
   } else {
      lambda = lambda_from_gradients(
         b, nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddx), dims),
         nir_trim_vector(b, src_or_null(tex, nir_tex_src_ddy), dims),
         nir_i2f32(b, nir_trim_vector(b, size0, dims)));
   }
   struct lod_sel ls;
   select_levels(b, st, tex, lambda, levels, false, &ls);
   nir_def *lin = filter_linear(b, samp, &ls);

   nir_def *near;
   if (soft) {
      near = lin;
   } else {
      nir_def *dc = nir_imin(b, nir_iadd_imm(b, ls.d0, 1),
                             nir_iadd_imm(b, levels, -1));
      nir_def *edge = nir_imm_false(b);
      u_foreach_bit(a, wrapped) {
         const uint32_t mode = (samp >> (G4VK_TS_WRAP_SHIFT + 3 * a)) & 7;
         nir_def *s0 = nir_channel(b, size0, a);
         /* A power-of-two axis of the view has power-of-two levels. */
         nir_def *npot = nir_ine_imm(b, nir_iand(b, s0, nir_iadd_imm(b, s0, -1)), 0);
         nir_def *off = offset != NULL ?
            nir_i2f32(b, nir_channel(b, offset, a)) : NULL;
         nir_def *lv[2] = { ls.d0, dc };
         nir_def *e = nir_imm_false(b);
         for (uint32_t n = 0; n < 2; n++) {
            nir_def *fs = nir_i2f32(b, level_size(b, s0, lv[n]));
            nir_def *x = nir_fmul(b, nir_channel(b, uv, a), fs);
            if (off != NULL)
               x = nir_fadd(b, x, off);
            e = nir_ior(b, e, wrap_edge(b, x, fs, mode));
         }
         edge = nir_ior(b, edge, nir_iand(b, npot, e));
      }
      near = nir_iand(b, lin, edge);
   }

   const uint32_t ncomp = tex->def.num_components;
   nir_def *sw, *hw;
   nir_if *nif = nir_push_if(b, near);
   {
      sw = wrap_filter_level(b, st, tex, uv, offset, size0, layer, ls.d0);
      if (ls.f != NULL) {
         nir_def *sw1 = wrap_filter_level(b, st, tex, uv, offset, size0,
                                          layer, ls.d1);
         sw = nir_flrp(b, sw, sw1, quantize_weight(b, st, ls.f));
      }
      sw = nir_trim_vector(b, sw, ncomp);
   }
   nir_push_else(b, nif);
   nir_tex_instr *clone = nir_instr_as_tex(nir_instr_clone(b->shader,
                                                           &tex->instr));
   {
      nir_builder_instr_insert(b, &clone->instr);
      hw = &clone->def;
      /* The hardware lookup keeps the R border blend of lower_3d_r_border
       * (the texel path applies the border itself).
       */
      if (needs_3d_r_border(st, clone)) {
         hw = r_border_blend(b, st, clone);
         b->cursor = nir_after_cf_list(&nif->else_list);
      }
   }
   nir_pop_if(b, nif);
   nir_def *res = nir_if_phi(b, sw, hw);
   nir_def_replace(&tex->def, res);
   return true;
}

static bool
lower_one(nir_builder *b, struct tex_emu *st, nir_tex_instr *tex)
{
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
      return lower_cube(b, st, tex);

   if (g4vk_tex_is_npot_wrap_candidate(tex) && lower_npot_wrap(b, st, tex))
      return true;

   if (tex->sampler_dim == GLSL_SAMPLER_DIM_3D && !tex->is_shadow &&
       nir_alu_type_get_base_type(tex->dest_type) == nir_type_float &&
       is_sample_op(tex->op)) {
      if (needs_3d_r_border(st, tex))
         return lower_3d_r_border(b, st, tex);
      return false;
   }
   b->cursor = nir_before_instr(&tex->instr);
   /* (txs and query_levels of a shadow sampler keep is_shadow.) */
   if (tex->is_shadow && tex->is_array && is_sample_op(tex->op))
      return lower_array_shadow(b, st, tex);
   if (tex->op == nir_texop_tg4)
      return lower_gather(b, st, tex);
   if (st->vs && nir_alu_type_get_base_type(tex->dest_type) != nir_type_float &&
       (tex->op == nir_texop_txd ||
        (tex->op == nir_texop_txl &&
         !(nir_tex_instr_src_index(tex, nir_tex_src_lod) >= 0 &&
           nir_src_is_const(tex->src[nir_tex_instr_src_index(
              tex, nir_tex_src_lod)].src) &&
           nir_src_as_float(tex->src[nir_tex_instr_src_index(
              tex, nir_tex_src_lod)].src) == 0.0f))))
      return lower_vs_int_lod(b, st, tex);
   if (tex->op == nir_texop_lod)
      return lower_query_lod(b, st, tex);
   return false;
}

const char *
g4vk_nir_lower_tex_emu(nir_shader *nir, const uint16_t *swizzles,
                       const struct g4vk_tex_key *gk, uint32_t flags)
{
   struct tex_emu st = {
      .swizzles = swizzles,
      .gk = gk,
      .vs = nir->info.stage == MESA_SHADER_VERTEX,
      .flags = flags,
      /* The default key of the compile check at shader creation
       * (compile_one): REPEAT, LINEAR filters, LOD defaults (the longest
       * code); draws always have the state.
       */
      .default_samp = G4VK_TS_VALID | G4VK_TS_MAG_LINEAR | G4VK_TS_MIN_LINEAR |
                      G4VK_TS_MIP_LINEAR |
                      VK_COMPARE_OP_LESS_OR_EQUAL << G4VK_TS_CMP_OP_SHIFT,
   };
   /* The texture instructions first: the cube lowering adds control flow,
    * which an instruction walk would have to step over.
    */
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      struct util_dynarray texs;
      util_dynarray_init(&texs, NULL);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex)
               util_dynarray_append_typed(&texs, nir_tex_instr *,
                                          nir_instr_as_tex(instr));
         }
      }
      bool impl_progress = false;
      nir_builder b = nir_builder_create(impl);
      util_dynarray_foreach(&texs, nir_tex_instr *, t) {
         if (st.error != NULL)
            break;
         impl_progress |= lower_one(&b, &st, *t);
      }
      util_dynarray_fini(&texs);
      nir_progress(impl_progress, impl, nir_metadata_none);
      progress |= impl_progress;
   }
   /* wrap() (REPEAT, MIRRORED_REPEAT), the cube-array layer count and the
    * corner average of integer cube gathers create imod, idiv and udiv
    * after g4vk_preprocess_nir ran nir_lower_idiv, which keeps them off
    * elk's Gen4 math-box path (wrong for a uniform first operand); lower
    * them the same way (the driver passes G4VK_TEX_EMU_LOWER_IDIV unless
    * G4VK_DEBUG=noidivlower).
    */
   if (progress && st.error == NULL && (flags & G4VK_TEX_EMU_LOWER_IDIV)) {
      const nir_lower_idiv_options idiv_opts = { 0 };
      NIR_PASS(_, nir, nir_lower_idiv, &idiv_opts);
   }
   /* The filters and the border blend emit flrp after flrp was lowered
    * (info.flrp_lowered: neither elk nor nir_lower_flrp lowers it again),
    * and elk's Gen4 vec4 backend has no LRP (vec4_visitor::LRP asserts
    * ver >= 6; the vertex stage of binding_model cube cases).
    */
   if (progress && st.error == NULL) {
      nir->info.flrp_lowered = false;
      NIR_PASS(_, nir, nir_lower_flrp, 16 | 32 | 64, false);
   }
   return st.error;
}
