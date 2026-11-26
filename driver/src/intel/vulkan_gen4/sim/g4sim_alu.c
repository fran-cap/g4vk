/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  ALU opcodes: arithmetic, logic,
 * compare, vector, line/pln, the accumulator (g4sim_private.h section 1).
 *
 * Sources: PRM V4 14.2.x (per-opcode pseudocode), 11.3.9 (execution
 * type), 10.3 (IEEE and ALT float modes), 11.8 / 10.3.1.1 (conditional
 * modifiers and NaN), 11.3.4.5 (accumulator).  Float arithmetic is done in
 * single precision on the host (round to nearest, or toward zero with the
 * quirk fp_round_toward_zero), denormals flushed to signed zero on input
 * and output, +-inf results flushed to +-FLT_MAX in ALT mode.
 */

#include <fenv.h>
#include <float.h>
#include <math.h>
#include <string.h>

#include "g4sim_private.h"

static bool
fp_alt(const struct g4_thread *t)
{
   return (t->cr0[0] & 1) != 0;
}

/* Denormal input flush (PRM V4 10.3.1.2). */
static float
fin(double x)
{
   float f = (float)x;
   if (fpclassify(f) == FP_SUBNORMAL)
      f = copysignf(0.0f, f);
   return f;
}

/* Output: denormal flush; ALT mode replaces +-inf by +-FLT_MAX
 * (PRM V4 10.3.2).
 */
static double
fout(const struct g4_thread *t, float f)
{
   if (fpclassify(f) == FP_SUBNORMAL)
      f = copysignf(0.0f, f);
   if (fp_alt(t) && isinf(f))
      f = copysignf(FLT_MAX, f);
   return f;
}

/* Channel c of v as a float operand of a float-executed instruction. */
static float
src_f(const struct g4_vals *v, unsigned c)
{
   return v->is_float ? fin(v->f[c]) : (float)v->i[c];
}

/* Channel c of v as an integer operand (a float source of an integer
 * opcode is undefined; its bit pattern is used).
 */
static int64_t
ival(const struct g4_vals *v, unsigned c)
{
   return v->is_float ? (int64_t)(int32_t)v->raw[c] : v->i[c];
}

static unsigned
reg_type_bytes(enum elk_reg_type t)
{
   switch (t) {
   case ELK_REGISTER_TYPE_V:
   case ELK_REGISTER_TYPE_UV:
      return 2;
   case ELK_REGISTER_TYPE_VF:
      return 4;
   default:
      return elk_reg_type_to_size(t);
   }
}

static bool
is_dword_int(enum elk_reg_type t)
{
   return t == ELK_REGISTER_TYPE_D || t == ELK_REGISTER_TYPE_UD;
}

static bool
dst_is_acc(const struct g4_insn *in)
{
   return in->dst.file == ELK_ARCHITECTURE_REGISTER_FILE &&
          (in->dst.nr & 0xf0) == ELK_ARF_ACCUMULATOR;
}

static unsigned
acc_of_half(const struct g4_insn *in, unsigned half)
{
   if (in->compression == ELK_COMPRESSION_2NDHALF)
      return 1;
   return half ? 1 : 0;
}

/* Opcodes with an implicit accumulator update (the "Imp'd Accu" column of
 * the PRM V4 14.2.x tables and their text).  For dp*, lzd and rnd* the
 * values are "undefined"; the simulator writes the result.
 */
static bool
has_implicit_acc(enum elk_opcode op)
{
   switch (op) {
   case ELK_OPCODE_ADD:
   case ELK_OPCODE_MUL:
   case ELK_OPCODE_AVG:
   case ELK_OPCODE_FRC:
   case ELK_OPCODE_RNDU:
   case ELK_OPCODE_RNDD:
   case ELK_OPCODE_RNDE:
   case ELK_OPCODE_RNDZ:
   case ELK_OPCODE_MAC:
   case ELK_OPCODE_MACH:
   case ELK_OPCODE_LZD:
   case ELK_OPCODE_DP4:
   case ELK_OPCODE_DPH:
   case ELK_OPCODE_DP3:
   case ELK_OPCODE_DP2:
   case ELK_OPCODE_LINE:
   case ELK_OPCODE_PLN:
      return true;
   default:
      return false;
   }
}

static void
set_f(struct g4_vals *r, unsigned c, double f)
{
   const float ff = (float)f;
   r->f[c] = ff;
   memcpy(&r->raw[c], &ff, 4);
}

static uint32_t
f2bits(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   return u;
}

static float
bits2f(uint32_t u)
{
   float f;
   memcpy(&f, &u, 4);
   return f;
}

/* Float ADD as measured on the X200s (quirk fp_round_toward_zero; probe
 * hw-alu-round, driver/STATUS.md "g4sim"): the operand of smaller
 * magnitude is aligned to the larger one in two's complement with an
 * arithmetic right shift, keeping G4_ADD_GUARD bits below the larger
 * operand's LSB (bits shifted out beyond them are dropped, which rounds a
 * negative operand toward -inf and a positive one toward zero); the sum is
 * exact from there and its magnitude is truncated to 24 bits.  An
 * overflow gives +-FLT_MAX, a result below FLT_MIN a signed zero.  Inputs
 * are flushed (fin()) by the caller; infinities and NaN are handled here.
 * Probe hw-alu-round bounds the guard bit count to 7..78; probe hw-add-guard
 * pins it: +-(1..2) + 2^-k changes the truncated sum for k <= 46 and not for
 * k >= 47 (a positive operand shifted out entirely counts 0), so 23 guard
 * bits below the 24-bit significand of the larger operand.
 */
#define G4_ADD_GUARD 23

static float
hw_fadd(float x, float y)
{
   if (isnan(x) || isnan(y))
      return NAN;
   if (isinf(x) || isinf(y)) {
      if (isinf(x) && isinf(y) && signbit(x) != signbit(y))
         return NAN;
      return isinf(x) ? x : y;
   }
   if (x == 0.0f && y == 0.0f)
      return (signbit(x) && signbit(y)) ? -0.0f : 0.0f;
   if (x == 0.0f)
      return y;
   if (y == 0.0f)
      return x;

   uint32_t a = f2bits(x), b = f2bits(y);
   /* The operand with the larger magnitude first. */
   if ((b & 0x7fffffffu) > (a & 0x7fffffffu)) {
      const uint32_t s = a;
      a = b;
      b = s;
   }
   const int ea = (int)((a >> 23) & 0xff), eb = (int)((b >> 23) & 0xff);
   int64_t A = (int64_t)((a & 0x7fffffu) | 0x800000u) << G4_ADD_GUARD;
   int64_t B = (int64_t)((b & 0x7fffffu) | 0x800000u) << G4_ADD_GUARD;
   if (a >> 31)
      A = -A;
   if (b >> 31)
      B = -B;
   const int d = ea - eb;
   if (d >= 62)
      B = B < 0 ? -1 : 0;
   else
      B >>= d;                          /* arithmetic: floor */
   const int64_t S = A + B;
   if (S == 0)
      return 0.0f;
   const uint32_t sign = S < 0 ? 0x80000000u : 0;
   uint64_t mag = S < 0 ? (uint64_t)(-S) : (uint64_t)S;
   /* value = mag * 2^(ea - 127 - 23 - G4_ADD_GUARD) */
   const int n = 64 - __builtin_clzll(mag);
   const int e = ea - 127 - 23 - G4_ADD_GUARD + (n - 1);   /* unbiased exponent */
   const uint64_t mant = n > 24 ? mag >> (n - 24) : mag << (24 - n);
   if (e > 127)
      return bits2f(sign | 0x7f7fffffu);
   if (e < -126)
      return bits2f(sign);
   return bits2f(sign | ((uint32_t)(e + 127) << 23) | ((uint32_t)mant & 0x7fffffu));
}

static void
set_i(struct g4_vals *r, unsigned c, int64_t i)
{
   r->i[c] = i;
   r->f[c] = (double)i;
   r->raw[c] = (uint32_t)i;
}

/* A float of the register of operand op (direct GRF), dword index dw:
 * the implied scalars of line and pln (PRM V4 14.2.21, 14.2.34).
 */
static enum g4_status
implied_scalar(struct g4_thread *t, const struct g4_insn *in,
               const struct g4_operand *op, unsigned dw, float *out)
{
   if (op->file != ELK_GENERAL_REGISTER_FILE || op->indirect)
      return g4_unimplemented(t, in, "line/pln src0 not a direct GRF");
   if (g4_chk_read(t, in, 0, op->nr, 0xfu << (4 * dw), NULL, NULL))
      return G4_ERR_CHECK;
   *out = fin(t->grf[op->nr].f[dw]);
   return G4_OK;
}

static enum g4_status
exec_alu(struct g4_thread *t, const struct g4_insn *in, unsigned half,
         const struct g4_vals *a, const struct g4_vals *b,
         struct g4_vals *r)
{
   const unsigned n = a->n;
   const bool two = in->num_srcs > 1;
   const bool fl = a->is_float || (two && b->is_float);
   const unsigned ai = acc_of_half(in, half);
   const uint16_t chans = (uint16_t)((1u << n) - 1);
   const uint16_t emask =
      g4_evaluate(t, in, half,
                  G4_EVAL_NO_CHECK |
                  (in->opcode == ELK_OPCODE_SEL ? G4_EVAL_NO_PMASK : 0));

   r->n = n;
   r->is_float = fl;
   r->poison = a->poison | (two ? b->poison : 0);
   r->undef = a->undef | (two ? b->undef : 0);
   r->taint = 0;

   switch (in->opcode) {
   case ELK_OPCODE_MOV: {
      const bool raw = in->src[0].type == in->dst.type && !in->src[0].negate &&
                       !in->src[0].abs && !in->saturate;
      /* A saturating float-to-float move without abs/negate keeps a
       * positive denormal (quirk sat_keeps_denorm, probe hw-alu-rnd2); the
       * clamp itself is the destination conversion's.
       */
      const bool sat_raw = in->saturate && a->is_float && !in->src[0].negate &&
                           !in->src[0].abs && in->dst.type == ELK_REGISTER_TYPE_F &&
                           t->env->quirks.sat_keeps_denorm;
      r->is_float = a->is_float;
      r->taint = a->taint;
      for (unsigned c = 0; c < n; c++) {
         r->raw[c] = a->raw[c];
         r->i[c] = a->i[c];
         r->f[c] = a->f[c];
         if (a->is_float && !raw && !sat_raw) {
            const double f = fout(t, fin(a->f[c]));
            r->f[c] = f;
         }
      }
      break;
   }

   case ELK_OPCODE_SEL: {
      if (in->cmod != ELK_CONDITIONAL_NONE)
         return g4_unimplemented(t, in, "sel with a conditional modifier (not on Gen4)");
      const uint16_t pm = g4_pmask(t, in, half, true);
      r->poison = 0;
      for (unsigned c = 0; c < n; c++) {
         const struct g4_vals *s = (pm >> c) & 1 ? a : b;
         r->raw[c] = s->raw[c];
         if (fl) {
            r->f[c] = s->is_float ? s->f[c] : (double)(float)s->i[c];
         } else {
            r->i[c] = s->i[c];
            r->f[c] = (double)s->i[c];
         }
         if (s->poison & (1u << c))
            r->poison |= (uint16_t)(1u << c);
         if (s->taint & (1u << c))
            r->taint |= (uint16_t)(1u << c);
      }
      break;
   }

   case ELK_OPCODE_NOT:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, ~ival(a, c));
      break;
   case ELK_OPCODE_AND:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, ival(a, c) & ival(b, c));
      break;
   case ELK_OPCODE_OR:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, ival(a, c) | ival(b, c));
      break;
   case ELK_OPCODE_XOR:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, ival(a, c) ^ ival(b, c));
      break;

   /* Shifts: the count is the 5 LSBs of src1 (PRM V4 14.2.3, 14.2.45,
    * 14.2.46).  shr shifts the src0 bit pattern of its type with zeros
    * in, asr repeats the MSB of the src0 type.
    */
   case ELK_OPCODE_SHL:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, (int64_t)((uint64_t)ival(a, c) << (ival(b, c) & 31)));
      break;
   case ELK_OPCODE_SHR: {
      r->is_float = false;
      const unsigned bits = 8 * reg_type_bytes(in->src[0].type);
      const uint64_t mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, (int64_t)(((uint64_t)ival(a, c) & mask) >> (ival(b, c) & 31)));
      break;
   }
   case ELK_OPCODE_ASR: {
      r->is_float = false;
      const unsigned bits = 8 * reg_type_bytes(in->src[0].type);
      for (unsigned c = 0; c < n; c++) {
         const unsigned sh = 64 - bits;
         const int64_t x = (int64_t)((uint64_t)ival(a, c) << sh) >> sh;
         set_i(r, c, x >> (ival(b, c) & 31));
      }
      break;
   }

   case ELK_OPCODE_CMP:
   case ELK_OPCODE_CMPN: {
      const uint16_t cond = g4_compute_cond(&t->env->quirks, in, a, b, r);
      r->is_float = false;
      r->poison = a->poison | b->poison;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, (cond >> c) & 1);
      break;
   }

   case ELK_OPCODE_ADD:
      for (unsigned c = 0; c < n; c++) {
         if (fl && t->env->quirks.fp_round_toward_zero && !fp_alt(t))
            set_f(r, c, fout(t, hw_fadd(src_f(a, c), src_f(b, c))));
         else if (fl)
            set_f(r, c, fout(t, src_f(a, c) + src_f(b, c)));
         else
            set_i(r, c, a->i[c] + b->i[c]);
      }
      break;

   case ELK_OPCODE_MUL: {
      const bool dd = !fl && is_dword_int(in->src[0].type) &&
                      is_dword_int(in->src[1].type);
      if (dd && !dst_is_acc(in) &&
          g4_report(t->env, G4_CHECK_MUL_DD_DST, t, t->kernel, in->ip, -1,
                    "D x D mul to a non-accumulator destination: low 32 bits of the 32x16 product written"))
         return G4_ERR_CHECK;
      /* A float product written to the accumulator keeps its full
       * precision and range (measured, hand kernel hw-k-mac: (1 + 2^-12)^2
       * - 1 by mul acc0 + mac is 2^-11 + 2^-24, FLT_MAX * 2 - FLT_MAX is
       * FLT_MAX, FLT_MIN * 0.5 + FLT_MIN is 1.5 FLT_MIN).  Modelled as the
       * exact double product; g4_store_dst keeps r->f for acc.
       */
      const bool exact_acc = fl && dst_is_acc(in) && t->env->quirks.fp_round_toward_zero;
      for (unsigned c = 0; c < n; c++) {
         if (exact_acc) {
            set_f(r, c, (double)src_f(a, c) * (double)src_f(b, c));
            r->f[c] = (double)src_f(a, c) * (double)src_f(b, c);
         } else if (fl)
            set_f(r, c, fout(t, src_f(a, c) * src_f(b, c)));
         else if (dd)
            /* Only the low 16 bits of src0 (PRM V4 14.2.29). */
            set_i(r, c, (int64_t)(uint16_t)a->i[c] * b->i[c]);
         else
            set_i(r, c, a->i[c] * b->i[c]);
      }
      break;
   }

   case ELK_OPCODE_AVG:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++)
         set_i(r, c, (ival(a, c) + ival(b, c) + 1) >> 1);
      break;

   case ELK_OPCODE_FRC:
      r->is_float = true;
      for (unsigned c = 0; c < n; c++) {
         const float x = src_f(a, c);
         set_f(r, c, fout(t, x - floorf(x)));
      }
      break;

   /* rnd*: the destination gets floor(); the increment goes to the flag
    * with .r (g4_compute_cond), PRM V4 14.2.37-14.2.40.
    */
   case ELK_OPCODE_RNDD:
   case ELK_OPCODE_RNDU:
   case ELK_OPCODE_RNDE:
   case ELK_OPCODE_RNDZ:
      r->is_float = true;
      for (unsigned c = 0; c < n; c++)
         set_f(r, c, fout(t, floorf(src_f(a, c))));
      break;

   case ELK_OPCODE_MAC: {
      if (g4_chk_acc_read(t, in, ai, emask))
         return G4_ERR_CHECK;
      for (unsigned c = 0; c < n; c++) {
         const bool af = (t->acc.is_float[ai] >> c) & 1;
         if (fl) {
            if (t->env->quirks.fp_round_toward_zero) {
               /* Extended accumulator (see MUL): the sum in double, then
                * truncated to float (fesetround toward zero is in effect).
                */
               const double acc = af ? t->acc.f[ai][c] : (double)t->acc.i[ai][c];
               const double sum = (double)src_f(a, c) * (double)src_f(b, c) + acc;
               set_f(r, c, fout(t, (float)sum));
            } else {
               const float acc = af ? fin(t->acc.f[ai][c]) : (float)t->acc.i[ai][c];
               set_f(r, c, fout(t, src_f(a, c) * src_f(b, c) + acc));
            }
         } else {
            const int64_t acc = af ? (int64_t)t->acc.f[ai][c] : t->acc.i[ai][c];
            set_i(r, c, a->i[c] * b->i[c] + acc);
         }
      }
      break;
   }

   case ELK_OPCODE_MACH: {
      /* acc += (src0[31:16] * src1) << 16; dst = acc[63:32]
       * (PRM V4 14.2.24).
       */
      if (fl)
         return g4_unimplemented(t, in, "mach on float operands");
      if (g4_chk_acc_read(t, in, ai, emask))
         return G4_ERR_CHECK;
      const bool sgn = in->src[0].type == ELK_REGISTER_TYPE_D;
      r->is_float = false;
      for (unsigned c = 0; c < n; c++) {
         const int64_t hi = sgn ? (int64_t)((int32_t)a->i[c] >> 16)
                                : (int64_t)((uint32_t)a->i[c] >> 16);
         const uint64_t acc = (uint64_t)t->acc.i[ai][c] +
                              ((uint64_t)(hi * b->i[c]) << 16);
         t->acc.i[ai][c] = (int64_t)acc;
         t->acc.is_float[ai] &= (uint16_t)~(1u << c);
         set_i(r, c, (int64_t)acc >> 32);
      }
      g4_chk_acc_write(t, ai, chans, emask);
      break;
   }

   case ELK_OPCODE_LZD:
      r->is_float = false;
      for (unsigned c = 0; c < n; c++) {
         const uint32_t x = (uint32_t)ival(a, c);
         set_i(r, c, x ? __builtin_clz(x) : 32);
      }
      break;

   case ELK_OPCODE_DP4:
   case ELK_OPCODE_DPH:
   case ELK_OPCODE_DP3:
   case ELK_OPCODE_DP2: {
      const unsigned terms = in->opcode == ELK_OPCODE_DP2 ? 2 :
                             in->opcode == ELK_OPCODE_DP4 ? 4 : 3;
      r->is_float = true;
      for (unsigned c = 0; c < n; c++) {
         const unsigned g = c & ~3u;
         float sum = 0.0f;
         for (unsigned j = 0; j < terms && g + j < n; j++)
            sum += src_f(a, g + j) * src_f(b, g + j);
         if (in->opcode == ELK_OPCODE_DPH && g + 3 < n)
            sum += src_f(b, g + 3);
         set_f(r, c, fout(t, sum));
      }
      break;
   }

   case ELK_OPCODE_LINE:
   case ELK_OPCODE_PLN: {
      /* p at the region of src0; q (line: 4th component; pln: 2nd) and r
       * (pln: 4th) of the same 4-tuple (PRM V4 14.2.21, 14.2.34).
       */
      const struct g4_operand *s0 = &in->src[0];
      const unsigned p = (s0->subnr / 4) & 7;
      float q, rr = 0.0f;
      enum g4_status st;
      if (in->opcode == ELK_OPCODE_LINE) {
         st = implied_scalar(t, in, s0, (p & 4) | 3, &q);
      } else {
         st = implied_scalar(t, in, s0, (p & 4) | 1, &q);
         if (st == G4_OK)
            st = implied_scalar(t, in, s0, (p & 4) | 3, &rr);
      }
      if (st != G4_OK)
         return st;
      struct g4_vals v2;
      if (in->opcode == ELK_OPCODE_PLN) {
         struct g4_insn in2 = *in;
         in2.src[1].nr++;               /* src2 = the register after src1 */
         st = g4_fetch_src(t, &in2, 1, half, emask, &v2);
         if (st != G4_OK)
            return st;
         r->poison |= v2.poison;
      }
      r->is_float = true;
      for (unsigned c = 0; c < n; c++) {
         float x = src_f(a, c) * src_f(b, c);
         if (in->opcode == ELK_OPCODE_PLN)
            x += q * src_f(&v2, c) + rr;
         else
            x += q;
         set_f(r, c, fout(t, x));
      }
      break;
   }

   default:
      return g4_unimplemented(t, in, "opcode outside the model");
   }

   /* A NaN produced by float arithmetic is 0xffc00000 whatever the input
    * NaNs were (quirk nan_canonical, probes hw-alu-round, hw-alu-rnd,
    * hw-math-a).  mov and sel pass the source bits (with abs/negate applied
    * to the sign bit only, g4_fetch_src).
    */
   if (r->is_float && in->opcode != ELK_OPCODE_MOV && in->opcode != ELK_OPCODE_SEL &&
       t->env->quirks.nan_canonical) {
      for (unsigned c = 0; c < n; c++) {
         if (isnan(r->f[c]))
            r->raw[c] = G4_NAN_CANONICAL;
      }
   }

   if (in->opcode == ELK_OPCODE_AND || in->opcode == ELK_OPCODE_OR ||
       in->opcode == ELK_OPCODE_XOR || in->opcode == ELK_OPCODE_NOT)
      r->taint = a->taint | (two ? b->taint : 0);
   /* The taint stands for bits 31:1 of a cmp result, undefined by PRM V4
    * 14.2.6 ("the LSB ... contains the flag value ... The other bits are
    * undefined"; software must mask them out).  An AND whose other operand
    * is untainted and has bits 31:1 clear in that channel clears exactly
    * those bits: the result is defined (elk's Gen4/5 boolean resolve,
    * "and dst, cmp, 1D").  A channel stays tainted when both operands are
    * tainted or the mask keeps any of bits 31:1, so a consumer that still
    * sees the undefined bits is reported.
    */
   if (in->opcode == ELK_OPCODE_AND && two) {
      for (unsigned c = 0; c < n; c++) {
         const uint16_t bit = (uint16_t)(1u << c);
         const bool ta = (a->taint & bit) != 0, tb = (b->taint & bit) != 0;
         if (ta != tb && ((ta ? ival(b, c) : ival(a, c)) & ~(int64_t)1) == 0)
            r->taint &= (uint16_t)~bit;
      }
   }

   /* Implicit accumulator update (not for an explicit accumulator
    * destination, which g4_store_dst writes; mach above).  cr0.0 bit 1
    * disables it.
    */
   if (has_implicit_acc(in->opcode) && in->opcode != ELK_OPCODE_MACH &&
       !dst_is_acc(in) && !(t->cr0[0] & 2)) {
      for (unsigned c = 0; c < n && c < 16; c++) {
         if (r->is_float) {
            t->acc.f[ai][c] = r->f[c];
            t->acc.is_float[ai] |= (uint16_t)(1u << c);
         } else {
            t->acc.i[ai][c] = r->i[c];
            t->acc.is_float[ai] &= (uint16_t)~(1u << c);
         }
      }
      g4_chk_acc_write(t, ai, chans, emask);
   }
   return G4_OK;
}

enum g4_status
g4_exec_alu(struct g4_thread *t, const struct g4_insn *in, unsigned half,
            const struct g4_vals *a, const struct g4_vals *b,
            struct g4_vals *r)
{
   memset(r, 0, sizeof(*r));
   const bool rtz = t->env->quirks.fp_round_toward_zero;
   const int saved = rtz ? fegetround() : 0;
   if (rtz)
      fesetround(FE_TOWARDZERO);
   const enum g4_status st = exec_alu(t, in, half, a, b, r);
   if (rtz)
      fesetround(saved);
   return st;
}

/* ------------------------------------------------------------------------
 * Conditional modifier (design 3.4; PRM V4 11.8, 10.3.1.1)
 * ------------------------------------------------------------------------ */

static bool
cond_float(unsigned cmod, double v)
{
   switch (cmod) {
   case ELK_CONDITIONAL_Z:
      return v == 0.0;
   case ELK_CONDITIONAL_NZ:
      return !(v == 0.0);               /* NaN: true */
   case ELK_CONDITIONAL_G:
      return v > 0.0;
   case ELK_CONDITIONAL_GE:
      return v >= 0.0;
   case ELK_CONDITIONAL_L:
      return v < 0.0;
   case ELK_CONDITIONAL_LE:
      return v <= 0.0;
   case ELK_CONDITIONAL_O:
      return isinf(v);
   case ELK_CONDITIONAL_U:
      return isnan(v);
   default:
      return false;
   }
}

static bool
cond_int(unsigned cmod, int64_t v, bool overflow)
{
   switch (cmod) {
   case ELK_CONDITIONAL_Z:
      return v == 0;
   case ELK_CONDITIONAL_NZ:
      return v != 0;
   case ELK_CONDITIONAL_G:
      return v > 0;
   case ELK_CONDITIONAL_GE:
      return v >= 0;
   case ELK_CONDITIONAL_L:
      return v < 0;
   case ELK_CONDITIONAL_LE:
      return v <= 0;
   case ELK_CONDITIONAL_O:
      return overflow;
   default:
      return false;
   }
}

/* cmp / cmpn: src0 against src1 in the execution type, before any
 * conversion.  cmpn: a NaN in src1 makes z/g/ge/l/le true and nz false;
 * otherwise a NaN in src0 makes them false and nz true (PRM V4
 * 10.3.1.1).  cmp: any NaN makes every condition false except nz.
 * Measured on the X200s (probe hw-alu-minmax): with quirk
 * cmpn_src0_nan a NaN in src0 decides first (cmpn of two NaNs is false,
 * so min/max of two NaNs returns src1); with quirk cmp_inf_eq two
 * infinities of the same sign are not equal for .z/.nz (z false, nz
 * true), while the ordered conditions treat them as equal.
 */
static bool
cond_compare(const struct g4_quirks *q, const struct g4_insn *in, unsigned cmod,
             const struct g4_vals *a, const struct g4_vals *b, unsigned c)
{
   if (a->is_float || b->is_float) {
      const float x = src_f(a, c), y = src_f(b, c);
      const bool xn = isnan(x), yn = isnan(y);
      if (cmod == ELK_CONDITIONAL_U)
         return xn || yn;
      if (cmod == ELK_CONDITIONAL_O || cmod == ELK_CONDITIONAL_R)
         return false;
      if (in->opcode == ELK_OPCODE_CMPN && yn && !(xn && q->cmpn_src0_nan))
         return cmod != ELK_CONDITIONAL_NZ;
      if (xn || yn)
         return cmod == ELK_CONDITIONAL_NZ;
      if (q->cmp_inf_eq && isinf(x) && x == y &&
          (cmod == ELK_CONDITIONAL_Z || cmod == ELK_CONDITIONAL_NZ))
         return cmod == ELK_CONDITIONAL_NZ;
      switch (cmod) {
      case ELK_CONDITIONAL_Z:
         return x == y;
      case ELK_CONDITIONAL_NZ:
         return x != y;
      case ELK_CONDITIONAL_G:
         return x > y;
      case ELK_CONDITIONAL_GE:
         return x >= y;
      case ELK_CONDITIONAL_L:
         return x < y;
      case ELK_CONDITIONAL_LE:
         return x <= y;
      default:
         return false;
      }
   }
   const int64_t x = a->i[c], y = b->i[c];
   switch (cmod) {
   case ELK_CONDITIONAL_Z:
      return x == y;
   case ELK_CONDITIONAL_NZ:
      return x != y;
   case ELK_CONDITIONAL_G:
      return x > y;
   case ELK_CONDITIONAL_GE:
      return x >= y;
   case ELK_CONDITIONAL_L:
      return x < y;
   case ELK_CONDITIONAL_LE:
      return x <= y;
   default:
      return false;
   }
}

/* Rounding increment of rndu/rnde/rndz for .r (PRM V4 14.2.38-14.2.40);
 * rndd and every other opcode: 0.
 */
static bool
round_increment(const struct g4_insn *in, const struct g4_vals *a,
                unsigned c)
{
   const float x = src_f(a, c);
   if (!isfinite(x))
      return false;
   const float fl = floorf(x);
   const float frac = x - fl;
   switch (in->opcode) {
   case ELK_OPCODE_RNDU:
      return frac > 0.0f;
   case ELK_OPCODE_RNDE:
      if (frac > 0.5f)
         return true;
      if (frac < 0.5f)
         return false;
      return fmodf(fl, 2.0f) != 0.0f;
   case ELK_OPCODE_RNDZ:
      return fabsf(x) < fabsf(fl);
   default:
      return false;
   }
}

uint16_t
g4_compute_cond(const struct g4_quirks *q, const struct g4_insn *in,
                const struct g4_vals *a, const struct g4_vals *b,
                const struct g4_vals *r)
{
   const unsigned cmod = in->cmod;
   uint16_t cond = 0;
   if (cmod == ELK_CONDITIONAL_NONE)
      return 0;
   const unsigned n = in->opcode == ELK_OPCODE_CMP || in->opcode == ELK_OPCODE_CMPN
                         ? a->n : r->n;
   for (unsigned c = 0; c < n; c++) {
      bool v;
      if (in->opcode == ELK_OPCODE_CMP || in->opcode == ELK_OPCODE_CMPN) {
         v = cond_compare(q, in, cmod, a, b, c);
      } else if (cmod == ELK_CONDITIONAL_R) {
         v = round_increment(in, a, c);
      } else {
         bool is_f;
         double f;
         int64_t i;
         g4_dst_value(in, r, c, &is_f, &f, &i);
         if (is_f)
            v = cond_float(cmod, f);
         else
            v = cond_int(cmod, i, !r->is_float && i != r->i[c]);
      }
      if (v)
         cond |= (uint16_t)(1u << c);
   }
   return cond;
}
