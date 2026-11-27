/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Fragment-shader lowering per variant for multisampling
 * (docs/design/m5b-cpu-compute-storage-msaa.md, section 3) and for the
 * sample masks and alpha-to-coverage at one sample.
 *
 * Gen4 has no multisampled render targets.  A 4-sample image is a
 * single-sample surface of twice the width and height: sample s of pixel
 * (x, y) is texel (2x + (s & 1), 2y + (s >> 1)) (g4vk_image.c), and a
 * 4-sample pass renders at twice the size (genX_draw.c).  Every physical
 * pixel is one sample, so the FS always runs per sample, at the sample's
 * position: an ordered grid at (0.25, 0.25), (0.75, 0.25), (0.25, 0.75),
 * (0.75, 0.75) (standardSampleLocations is false).  This pass maps the
 * physical pixel back to the logical one:
 *
 * - gl_FragCoord.xy: the pixel centre floor(P / 2) + 0.5, or the sample
 *   position P / 2 + 0.25 when the shader runs at sample rate (it reads
 *   gl_SampleID, gl_SamplePosition or sample-qualified inputs, or the
 *   pipeline enables sample shading).  P is elk's pixel corner.
 * - gl_SampleID = (Px & 1) | (Py & 1) << 1; gl_SamplePosition;
 *   gl_SampleMaskIn = 1 << gl_SampleID.
 * - Derivatives are per physical pixel, half a logical pixel: dFdx/dFdy
 *   are doubled and implicit-LOD texture lookups get a LOD bias of +1.
 * - Inputs: sample/centroid qualifiers are dropped (the pixel is the
 *   sample); interpolateAtCentroid is a plain read, interpolateAtSample
 *   and interpolateAtOffset are extrapolated with the derivatives.
 * - gl_SampleMask, the pipeline's pSampleMask and alpha-to-coverage
 *   discard the sample (the invocation) when its bit is clear.
 *   Alpha-to-coverage covers about alpha * N samples: the sample of
 *   dither rank r is covered when alpha * N > r + 0.5 (at one sample:
 *   alpha > 0.5).
 */

#include "g4vk_private.h"

#include "nir_builder.h"

struct msaa_state {
   const struct g4vk_fs_key *key;
   nir_def *corner;      /* elk's pixel corner, xy */
   nir_def *sid;         /* gl_SampleID */
   nir_def *sample_pos;  /* gl_SamplePosition, in the logical pixel */
};

static bool
is_derivative(nir_intrinsic_op op)
{
   switch (op) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      return true;
   default:
      return false;
   }
}

/* The logical position of the current sample relative to the pixel
 * corner, minus the target position @target (both in logical pixels),
 * scaled to physical pixels: the step for an extrapolation with physical
 * derivatives.
 */
static nir_def *
physical_delta(nir_builder *b, struct msaa_state *st, nir_def *target)
{
   const float scale = st->key->samples == 4 ? 2.0f : 1.0f;
   return nir_fmul_imm(b, nir_fsub(b, target, st->sample_pos), scale);
}

static bool
lower_interp(nir_builder *b, nir_intrinsic_instr *intr, struct msaa_state *st)
{
   b->cursor = nir_before_instr(&intr->instr);
   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   nir_def *v = nir_load_deref(b, deref);
   if (intr->intrinsic == nir_intrinsic_interp_deref_at_centroid) {
      nir_def_replace(&intr->def, v);
      return true;
   }

   nir_def *target;
   if (intr->intrinsic == nir_intrinsic_interp_deref_at_offset) {
      /* Offset from the pixel centre. */
      target = nir_fadd_imm(b, intr->src[1].ssa, 0.5f);
   } else {
      assert(intr->intrinsic == nir_intrinsic_interp_deref_at_sample);
      nir_def *s = intr->src[1].ssa;
      if (st->key->samples == 4) {
         nir_def *sx = nir_i2f32(b, nir_iand_imm(b, s, 1));
         nir_def *sy = nir_i2f32(b, nir_iand_imm(b, nir_ishr_imm(b, s, 1), 1));
         target = nir_fadd_imm(b, nir_fmul_imm(b, nir_vec2(b, sx, sy), 0.5f),
                               0.25f);
      } else {
         target = nir_imm_vec2(b, 0.5f, 0.5f);
      }
   }
   nir_def *d = physical_delta(b, st, target);
   nir_def *dx = nir_ddx_fine(b, v);
   nir_def *dy = nir_ddy_fine(b, v);
   nir_def *res = nir_fadd(b, v,
                           nir_fadd(b, nir_fmul(b, dx, nir_channel(b, d, 0)),
                                    nir_fmul(b, dy, nir_channel(b, d, 1))));
   nir_def_replace(&intr->def, res);
   return true;
}

/* Discards the invocation unless bit gl_SampleID of @mask is set. */
static void
discard_unless_bit(nir_builder *b, struct msaa_state *st, nir_def *mask)
{
   nir_def *bit = nir_iand_imm(b, nir_ushr(b, mask, st->sid), 1);
   nir_terminate_if(b, nir_ieq_imm(b, bit, 0));
}

static void
alpha_to_coverage(nir_builder *b, struct msaa_state *st, nir_def *color,
                  nir_component_mask_t write_mask)
{
   nir_def *alpha = color->num_components == 4 && (write_mask & 0x8) ?
                    nir_channel(b, color, 3) : nir_imm_float(b, 1.0f);
   const uint32_t n = st->key->samples;
   /* Rank of samples 0..3 in a 2x2 dither: 0, 2, 3, 1, as 2-bit fields
    * of 0x78.
    */
   nir_def *rank = n == 4 ?
      nir_u2f32(b, nir_iand_imm(b, nir_ushr(b, nir_imm_int(b, 0x78),
                                            nir_imul_imm(b, st->sid, 2)), 3)) :
      nir_imm_float(b, 0.0f);
   nir_def *covered = nir_flt(b, nir_fadd_imm(b, rank, 0.5f),
                              nir_fmul_imm(b, alpha, (float)n));
   nir_terminate_if(b, nir_inot(b, covered));
}

/* Whether @intr, a store to the output @var at location 0, writes colour
 * output 0: for an output array (layout(location = 0) out vec4 c[2]) only
 * element 0 is, c[1] is output 1 and must not feed alpha-to-coverage.
 */
static bool
stores_color0(nir_intrinsic_instr *intr, const nir_variable *var)
{
   if (!glsl_type_is_array(var->type))
      return true;
   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   if (deref->deref_type != nir_deref_type_array)
      return false;
   nir_deref_instr *parent = nir_deref_instr_parent(deref);
   return parent != NULL && parent->deref_type == nir_deref_type_var &&
          nir_src_is_const(deref->arr.index) &&
          nir_src_as_uint(deref->arr.index) == 0;
}

/* ------------------------------------------------------------------------
 * Derivatives at the logical pixel (4 samples)
 *
 * Vulkan computes derivatives between the fragments of a 2x2 neighbourhood
 * (vkspec 1.1 15.5 "Derivative Operations", 15.6.2 for implicit LODs),
 * i.e. between logical pixels, with or without sample shading (a sample
 * invocation still belongs to its fragment).  The EU differences the
 * physical pixels of a subspan, which here are the four samples of one
 * logical pixel, half a logical pixel apart.  For a function that is
 * smooth at that scale (built from interpolated inputs by continuous
 * arithmetic) twice the physical difference is the logical derivative,
 * which the main pass applies.  A function that is constant over a logical
 * pixel but not across pixels (a NEAREST texel, floor(gl_FragCoord), an
 * integer hash of the pixel, the sample index) has a physical difference
 * of 0 or a sample-spaced one.  For those, the operand is evaluated a
 * second time at the neighbouring fragment, the same sample of the pixel
 * one to the right (left on odd logical x) or below (above on odd y):
 * interpolated inputs advance by their logical gradient (twice the
 * physical one), gl_FragCoord.xy by one, everything else is recomputed
 * from those, and the derivative is the signed difference.  That is the
 * fine derivative of the spec's quad formulas, which OpDPdx/OpDPdxCoarse
 * may return as well.  Implicit-LOD lookups whose coordinate is such a
 * function become textureGrad with the gradients computed the same way.
 * Operands this cannot rebuild (phis, memory loads, nested derivatives,
 * more than SHIFT_BUDGET instructions) keep the doubled derivative.
 * ------------------------------------------------------------------------ */

enum dclass { DC_CONST, DC_SMOOTH, DC_ROUGH, DC_UNKNOWN };

#define CLASSIFY_BUDGET 65536
#define CLASSIFY_DEPTH 256
#define SHIFT_BUDGET 256
#define SHADER_SHIFT_BUDGET 8192

struct deriv_state {
   struct msaa_state *st;
   struct hash_table *cls;   /* nir_def -> enum dclass + 1 */
   unsigned visits, depth;
   nir_def *dir[2];          /* +1.0 or -1.0 per axis */
   unsigned clones;          /* in the whole shader */
};

static bool
smooth_alu(nir_op op)
{
   switch (op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_fadd:
   case nir_op_fsub:
   case nir_op_fmul:
   case nir_op_ffma:
   case nir_op_fneg:
   case nir_op_fabs:
   case nir_op_fsat:
   case nir_op_fmin:
   case nir_op_fmax:
   case nir_op_flrp:
   case nir_op_fdiv:
   case nir_op_frcp:
   case nir_op_frsq:
   case nir_op_fsqrt:
   case nir_op_fexp2:
   case nir_op_flog2:
   case nir_op_fpow:
   case nir_op_fsin:
   case nir_op_fcos:
   case nir_op_fdot2:
   case nir_op_fdot3:
   case nir_op_fdot4:
      return true;
   default:
      return false;
   }
}

static bool
input_is_flat(nir_intrinsic_instr *intr)
{
   nir_variable *var = nir_intrinsic_get_var(intr, 0);
   return var != NULL && var->data.interpolation == INTERP_MODE_FLAT;
}

static bool
loads_input(nir_intrinsic_instr *intr)
{
   if (intr->intrinsic != nir_intrinsic_load_deref)
      return false;
   nir_variable *var = nir_intrinsic_get_var(intr, 0);
   return var != NULL && var->data.mode == nir_var_shader_in;
}

static enum dclass
classify(struct deriv_state *ds, nir_def *def);

static enum dclass
classify_srcs(struct deriv_state *ds, nir_instr *instr)
{
   enum dclass c = DC_CONST;
   switch (instr->type) {
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
         c = MAX2(c, classify(ds, alu->src[i].src.ssa));
      break;
   }
   case nir_instr_type_tex: {
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      for (unsigned i = 0; i < tex->num_srcs; i++)
         c = MAX2(c, classify(ds, tex->src[i].src.ssa));
      break;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      const unsigned n = nir_intrinsic_infos[intr->intrinsic].num_srcs;
      for (unsigned i = 0; i < n; i++)
         c = MAX2(c, classify(ds, intr->src[i].ssa));
      break;
   }
   default:
      c = DC_UNKNOWN;
      break;
   }
   return c;
}

static enum dclass
classify_instr(struct deriv_state *ds, nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_load_const:
   case nir_instr_type_undef:
      return DC_CONST;
   case nir_instr_type_alu: {
      const enum dclass c = classify_srcs(ds, instr);
      if (c == DC_CONST || c == DC_UNKNOWN)
         return c;
      return smooth_alu(nir_instr_as_alu(instr)->op) ? c : DC_ROUGH;
   }
   case nir_instr_type_tex: {
      const enum dclass c = classify_srcs(ds, instr);
      return c == DC_CONST || c == DC_UNKNOWN ? c : DC_ROUGH;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      switch (intr->intrinsic) {
      case nir_intrinsic_load_deref:
         if (!loads_input(intr))
            return DC_UNKNOWN;
         return input_is_flat(intr) ? DC_CONST : DC_SMOOTH;
      case nir_intrinsic_interp_deref_at_centroid:
      case nir_intrinsic_interp_deref_at_sample:
      case nir_intrinsic_interp_deref_at_offset:
         return DC_SMOOTH;
      case nir_intrinsic_load_frag_coord:
         /* floor(P / 2) + 0.5, unless at the sample position. */
         return ds->st->key->per_sample ? DC_SMOOTH : DC_ROUGH;
      case nir_intrinsic_load_sample_id:
      case nir_intrinsic_load_sample_pos:
      case nir_intrinsic_load_sample_mask_in:
         return DC_ROUGH;
      case nir_intrinsic_load_front_face:
         return DC_CONST;
      default:
         if (!nir_intrinsic_can_reorder(intr) ||
             !nir_intrinsic_infos[intr->intrinsic].has_dest)
            return DC_UNKNOWN;
         {
            const enum dclass c = classify_srcs(ds, instr);
            return c == DC_CONST || c == DC_UNKNOWN ? c : DC_ROUGH;
         }
      }
   }
   default:
      return DC_UNKNOWN;
   }
}

static enum dclass
classify(struct deriv_state *ds, nir_def *def)
{
   struct hash_entry *he = _mesa_hash_table_search(ds->cls, def);
   if (he != NULL)
      return (enum dclass)((uintptr_t)he->data - 1);
   /* Bounded recursion: a deeper operand is UNKNOWN (conservative, so it
    * may be memoised).  Phis are UNKNOWN, so there are no cycles.
    */
   if (ds->visits >= CLASSIFY_BUDGET || ds->depth >= CLASSIFY_DEPTH)
      return DC_UNKNOWN;
   ds->visits++;
   ds->depth++;
   const enum dclass c = classify_instr(ds, nir_def_instr(def));
   ds->depth--;
   _mesa_hash_table_insert(ds->cls, def, (void *)(uintptr_t)(c + 1));
   return c;
}

struct shift_job {
   struct deriv_state *ds;
   nir_builder *b;
   unsigned axis;
   struct hash_table *remap;   /* nir_def -> value at the neighbour */
   unsigned count;
   bool failed;
};

/* The intrinsics classify_instr gives a class of their own. */
static bool
is_leaf(nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_load_deref:
   case nir_intrinsic_interp_deref_at_centroid:
   case nir_intrinsic_interp_deref_at_sample:
   case nir_intrinsic_interp_deref_at_offset:
   case nir_intrinsic_load_frag_coord:
   case nir_intrinsic_load_sample_id:
   case nir_intrinsic_load_sample_pos:
   case nir_intrinsic_load_sample_mask_in:
   case nir_intrinsic_load_front_face:
      return true;
   default:
      return false;
   }
}

static nir_def *
physical_ddx(nir_builder *b, unsigned axis, nir_def *v)
{
   /* Doubled by the main pass into the logical gradient. */
   return axis == 0 ? nir_ddx_fine(b, v) : nir_ddy_fine(b, v);
}

static nir_def *
shift(struct shift_job *j, nir_def *def)
{
   if (j->failed)
      return def;
   struct hash_entry *he = _mesa_hash_table_search(j->remap, def);
   if (he != NULL)
      return he->data;

   nir_builder *b = j->b;
   nir_def *res = NULL;
   const enum dclass c = classify(j->ds, def);
   nir_instr *instr = nir_def_instr(def);
   if (c == DC_CONST) {
      res = def;
   } else if (c == DC_UNKNOWN || def->bit_size != 32 ||
              ++j->count > SHIFT_BUDGET ||
              j->ds->clones + j->count > SHADER_SHIFT_BUDGET) {
      j->failed = true;
      return def;
   } else if (instr->type == nir_instr_type_intrinsic &&
              is_leaf(nir_instr_as_intrinsic(instr))) {
      /* Leaves: inputs, gl_FragCoord, sample values. */
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      nir_def *dir = j->ds->dir[j->axis];
      if (intr->intrinsic == nir_intrinsic_load_frag_coord) {
         nir_def *d = physical_ddx(b, j->axis, def);
         nir_def *comp[4];
         for (unsigned i = 0; i < 4; i++) {
            comp[i] = nir_channel(b, def, i);
            if (i == j->axis)
               comp[i] = nir_fadd(b, comp[i], dir);
            else if (i >= 2)
               comp[i] = nir_fadd(b, nir_fmul(b, nir_channel(b, d, i), dir),
                                  comp[i]);
         }
         res = nir_vec(b, comp, 4);
      } else if (intr->intrinsic == nir_intrinsic_load_sample_id ||
                 intr->intrinsic == nir_intrinsic_load_sample_pos ||
                 intr->intrinsic == nir_intrinsic_load_sample_mask_in) {
         /* The same sample of the neighbouring fragment. */
         res = def;
      } else {
         /* Interpolated inputs (classify accepts no other leaf).  No ffma
          * here or above: this runs after g4vk_preprocess_nir lowered it,
          * and elk would emit a Gen6+ MAD for it.
          */
         res = nir_fadd(b, nir_fmul(b, physical_ddx(b, j->axis, def), dir),
                        def);
      }
   } else {
      /* ALU, texture and reorderable intrinsics: clone with the sources
       * at the neighbour.
       */
      switch (instr->type) {
      case nir_instr_type_alu: {
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
            shift(j, alu->src[i].src.ssa);
         break;
      }
      case nir_instr_type_tex: {
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         for (unsigned i = 0; i < tex->num_srcs; i++)
            shift(j, tex->src[i].src.ssa);
         break;
      }
      case nir_instr_type_intrinsic: {
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         const unsigned n = nir_intrinsic_infos[intr->intrinsic].num_srcs;
         for (unsigned i = 0; i < n; i++)
            shift(j, intr->src[i].ssa);
         break;
      }
      default:
         j->failed = true;
         return def;
      }
      if (j->failed)
         return def;
      nir_instr *clone = nir_instr_clone_deep(b->shader, instr, j->remap);
      nir_builder_instr_insert(b, clone);
      res = nir_instr_def(clone);
   }
   _mesa_hash_table_insert(j->remap, def, res);
   return res;
}

/* The derivative of @v along @axis between logical pixels, or NULL. */
static nir_def *
logical_derivative(struct deriv_state *ds, nir_builder *b, nir_def *v,
                   unsigned axis)
{
   struct shift_job j = {
      .ds = ds,
      .b = b,
      .axis = axis,
      .remap = _mesa_pointer_hash_table_create(NULL),
   };
   nir_def *n = shift(&j, v);
   _mesa_hash_table_destroy(j.remap, NULL);
   if (j.failed)
      return NULL;
   ds->clones += j.count;
   return nir_fmul(b, nir_fsub(b, n, v), ds->dir[axis]);
}

static unsigned
derivative_axis(nir_intrinsic_op op)
{
   return op == nir_intrinsic_ddx || op == nir_intrinsic_ddx_fine ||
          op == nir_intrinsic_ddx_coarse ? 0 : 1;
}

/* Implicit-LOD lookup with a coordinate that is rough at the sample
 * scale: textureGrad with logical gradients.  Returns whether it changed.
 */
static bool
lower_rough_implicit_lod(struct deriv_state *ds, nir_builder *b,
                         nir_tex_instr *tex)
{
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0 || tex->src[ci].src.ssa->bit_size != 32 ||
       classify(ds, tex->src[ci].src.ssa) != DC_ROUGH)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *coord = tex->src[ci].src.ssa;
   const unsigned n = coord->num_components - (tex->is_array ? 1 : 0);
   nir_def *grad[2];
   for (unsigned a = 0; a < 2; a++) {
      grad[a] = logical_derivative(ds, b, coord, a);
      if (grad[a] == NULL)
         return false;
      grad[a] = nir_trim_vector(b, grad[a], n);
   }
   const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
   if (bi >= 0) {
      /* A bias of k scales the footprint by 2^k. */
      nir_def *s = nir_fexp2(b, tex->src[bi].src.ssa);
      grad[0] = nir_fmul(b, grad[0], s);
      grad[1] = nir_fmul(b, grad[1], s);
      nir_tex_instr_remove_src(tex, bi);
   }
   nir_tex_instr_add_src(tex, nir_tex_src_ddx, grad[0]);
   nir_tex_instr_add_src(tex, nir_tex_src_ddy, grad[1]);
   tex->op = nir_texop_txd;
   return true;
}

/* Runs before the main pass, which then doubles the physical derivatives
 * this inserts, rewrites gl_FragCoord (also under the shifts added here)
 * and biases the implicit-LOD lookups left.  Returns whether a lookup
 * became textureGrad.
 */
static bool
lower_logical_derivatives(nir_function_impl *impl, struct msaa_state *st)
{
   struct deriv_state ds = {
      .st = st,
      .cls = _mesa_pointer_hash_table_create(NULL),
   };
   nir_builder b = nir_builder_at(nir_after_instr(nir_def_instr(st->corner)));
   nir_def *pi = nir_f2i32(&b, st->corner);
   for (unsigned a = 0; a < 2; a++) {
      /* Logical x (y) = P / 2; odd: the neighbour is the one before. */
      nir_def *odd = nir_iand_imm(&b, nir_ishr_imm(&b, nir_channel(&b, pi, a),
                                                    1), 1);
      ds.dir[a] = nir_fsub_imm(&b, 1.0f, nir_fmul_imm(&b, nir_i2f32(&b, odd),
                                                     2.0f));
   }

   bool txd = false;
   nir_foreach_block_safe(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type == nir_instr_type_tex) {
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->op == nir_texop_tex || tex->op == nir_texop_txb)
               txd |= lower_rough_implicit_lod(&ds, &b, tex);
            continue;
         }
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (!is_derivative(intr->intrinsic) ||
             classify(&ds, intr->src[0].ssa) != DC_ROUGH)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *d = logical_derivative(&ds, &b, intr->src[0].ssa,
                                         derivative_axis(intr->intrinsic));
         if (d != NULL)
            nir_def_replace(&intr->def, d);
      }
   }
   _mesa_hash_table_destroy(ds.cls, NULL);
   return txd;
}

static bool
lower_txd_gen4(const nir_tex_instr *tex, const void *data)
{
   return tex->is_shadow || tex->is_array ||
          tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ||
          nir_tex_instr_src_index(tex, nir_tex_src_min_lod) >= 0;
}

bool
g4vk_nir_lower_fs_msaa(nir_shader *nir, const struct g4vk_fs_key *key)
{
   assert(nir->info.stage == MESA_SHADER_FRAGMENT);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const bool ms = key->samples == 4;

   NIR_PASS(_, nir, nir_lower_var_copies);

   /* The pixel is the sample: no sample or centroid interpolation. */
   nir_foreach_shader_in_variable(var, nir) {
      var->data.sample = false;
      var->data.centroid = false;
   }

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   struct msaa_state st = { .key = key };
   nir_def *fc = nir_load_frag_coord(&b);
   st.corner = nir_trim_vector(&b, fc, 2);
   if (ms) {
      nir_def *pi = nir_f2i32(&b, st.corner);
      nir_def *px = nir_iand_imm(&b, nir_channel(&b, pi, 0), 1);
      nir_def *py = nir_iand_imm(&b, nir_channel(&b, pi, 1), 1);
      st.sid = nir_ior(&b, px, nir_ishl_imm(&b, py, 1));
      st.sample_pos =
         nir_fadd_imm(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_vec2(&b, px, py)),
                                       0.5f), 0.25f);
   } else {
      st.sid = nir_imm_int(&b, 0);
      st.sample_pos = nir_imm_vec2(&b, 0.5f, 0.5f);
   }
   if ((key->sample_mask & ((1u << key->samples) - 1)) !=
       (1u << key->samples) - 1)
      discard_unless_bit(&b, &st, nir_imm_int(&b, key->sample_mask));

   const bool txd = ms && lower_logical_derivatives(impl, &st);

   nir_variable *mask_out =
      nir_find_variable_with_location(nir, nir_var_shader_out,
                                      FRAG_RESULT_SAMPLE_MASK);

   nir_foreach_block_safe(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type == nir_instr_type_tex) {
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (!ms || (tex->op != nir_texop_tex && tex->op != nir_texop_txb))
               continue;
            b.cursor = nir_before_instr(instr);
            const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
            if (bi >= 0) {
               nir_src_rewrite(&tex->src[bi].src,
                               nir_fadd_imm(&b, tex->src[bi].src.ssa, 1.0f));
            } else {
               nir_tex_instr_add_src(tex, nir_tex_src_bias,
                                     nir_imm_float(&b, 1.0f));
               tex->op = nir_texop_txb;
            }
            continue;
         }
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         b.cursor = nir_before_instr(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_frag_coord:
            if (&intr->def == fc || !ms)
               break;
            {
               /* g4vk_preprocess_nir added 0.5 (nir_lower_wpos_center) to
                * what this returns: floor(P / 2) + 0.5, or P / 2 + 0.25.
                */
               nir_def *half = nir_fmul_imm(&b, st.corner, 0.5f);
               nir_def *xy = key->per_sample ? nir_fadd_imm(&b, half, -0.25f) :
                                               nir_ffloor(&b, half);
               nir_def_replace(&intr->def,
                               nir_vec4(&b, nir_channel(&b, xy, 0),
                                        nir_channel(&b, xy, 1),
                                        nir_channel(&b, fc, 2),
                                        nir_channel(&b, fc, 3)));
            }
            break;
         case nir_intrinsic_load_sample_id:
            nir_def_replace(&intr->def, st.sid);
            break;
         case nir_intrinsic_load_sample_pos:
            nir_def_replace(&intr->def, st.sample_pos);
            break;
         case nir_intrinsic_load_sample_mask_in:
            nir_def_replace(&intr->def, nir_ishl(&b, nir_imm_int(&b, 1),
                                                 st.sid));
            break;
         case nir_intrinsic_interp_deref_at_centroid:
         case nir_intrinsic_interp_deref_at_sample:
         case nir_intrinsic_interp_deref_at_offset:
            lower_interp(&b, intr, &st);
            break;
         case nir_intrinsic_store_deref: {
            nir_variable *var = nir_intrinsic_get_var(intr, 0);
            if (var == NULL || var->data.mode != nir_var_shader_out)
               break;
            if (var == mask_out) {
               discard_unless_bit(&b, &st, intr->src[1].ssa);
               nir_instr_remove(instr);
            } else if (key->alpha_to_coverage &&
                       var->data.location == FRAG_RESULT_DATA0 &&
                       var->data.index == 0 &&
                       stores_color0(intr, var)) {
               b.cursor = nir_after_instr(instr);
               alpha_to_coverage(&b, &st, intr->src[1].ssa,
                                 nir_intrinsic_write_mask(intr));
            }
            break;
         }
         default:
            if (ms && is_derivative(intr->intrinsic)) {
               b.cursor = nir_after_instr(instr);
               nir_def *scaled = nir_fmul_imm(&b, &intr->def, 2.0f);
               nir_def_rewrite_uses_after(&intr->def, scaled);
            }
            break;
         }
      }
   }
   if (mask_out != NULL)
      mask_out->data.mode = nir_var_shader_temp;

   nir_progress(true, impl, nir_metadata_none);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_temp, NULL);
   if (txd) {
      /* The gradients Gen4 sample_d cannot take (elk_nir.c lower_txd_cb
       * for verx10 45; arrays as in g4vk_preprocess_nir) become an
       * explicit LOD computed from them.
       */
      const nir_lower_tex_options opts = {
         .lower_txd_cb = lower_txd_gen4,
      };
      NIR_PASS(_, nir, nir_lower_tex, &opts);
   }
   return true;
}
