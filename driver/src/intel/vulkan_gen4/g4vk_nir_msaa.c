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
   return true;
}
