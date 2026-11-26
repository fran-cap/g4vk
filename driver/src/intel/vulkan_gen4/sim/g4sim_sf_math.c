/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  The extended math shared
 * function (SFID 1), G45 PRM Vol. 4 chapter 6 (design
 * docs/design/eu-simulator.md section 3.8).
 *
 * Model, per PRM V4:
 *
 *   - Descriptor (6.1.1.1, cross-checked with elk_inst.h math_msg_*):
 *     function 3:0, integer type 4 (1 = signed, INT DIV only), precision 5
 *     (partial; a hint, only in ALT mode, ignored in IEEE mode and for
 *     INT DIV), saturate 6 (float functions only), source structure 7.
 *   - Payload (6.1.1.3): operand 0 in m(n), operand 1 in m(n+1).  For INT
 *     DIV operand 0 is the denominator and operand 1 the numerator (the
 *     payload table; 6.3.10 says the opposite, elk and the hardware follow
 *     the table, docs/research/08).  8-channel messages use the low 8
 *     channel enables.  [DevCTG+] 16-channel messages (one-operand
 *     functions): channels 8-15 in m(n+1), all 16 enables, two result
 *     registers (see g4sim_p2.h for the descriptor lengths elk uses).
 *   - Source structure (6.1.1.2, pseudocode of 6.3.x): scalar = for each
 *     group of 4 channels with any channel enabled, channel 0 of the group
 *     supplies every operand; the result goes to the enabled channels of
 *     the group (quirk math_scalar_group, default on).  The elk bug of
 *     docs/research/08 #1 follows from this without a further quirk.
 *   - Special values (6.3.x tables, IEEE and ALT rows), denormal inputs
 *     and results flushed to signed zero, ALT mode: LOG/SQRT/RSQ of
 *     abs(src0), infinite results replaced by +-FLT_MAX.
 *   - INT DIV (6.3.10): quotient truncates toward zero, the remainder has
 *     the sign of the numerator; division by zero per the reconstructed
 *     table (quirk math_idiv_zero_poison poisons it).
 *   - Precision (6.3.x): the host computes in double and rounds to float;
 *     quirk math_fuzz perturbs results inside the documented bounds.
 *
 * Values the PRM leaves open are quirks of g4sim_quirks.def (math_*).
 */

#include <float.h>
#include <math.h>
#include <string.h>

#include "g4sim_p2.h"

static float
u2f(uint32_t u)
{
   float f;
   memcpy(&f, &u, sizeof(f));
   return f;
}

static uint32_t
f2u(float f)
{
   uint32_t u;
   memcpy(&u, &f, sizeof(u));
   return u;
}

/* Denormal to signed zero (PRM V4 10.3.1: flushed except in raw moves). */
static float
flush(float x)
{
   if (fpclassify(x) == FP_SUBNORMAL)
      return copysignf(0.0f, x);
   return x;
}

struct math_ctx {
   const struct g4_quirks *q;
   bool alt;
   bool partial;
   bool fuzz;
   uint64_t seed;
   uint32_t ip;
};

/* Deterministic value in [-1, 1] from the seed, the SEND's IP, the channel
 * and the result index (quirk math_fuzz).
 */
static double
fuzz_unit(const struct math_ctx *c, unsigned ch, unsigned k)
{
   uint64_t z = c->seed ^ ((uint64_t)c->ip << 20) ^ ((uint64_t)ch << 8) ^ k;
   z += 0x9e3779b97f4a7c15ull;
   z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
   z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
   z ^= z >> 31;
   return (double)(z >> 11) / (double)(1ull << 52) - 1.0;
}

enum fuzz_class { FUZZ_ULP, FUZZ_REL_LOGEXP, FUZZ_REL_POW, FUZZ_ABS_TRIG };

static float
apply_fuzz(const struct math_ctx *c, float r, enum fuzz_class cls,
           unsigned ch, unsigned k)
{
   if (!c->fuzz || !isfinite(r) || r == 0.0f)
      return r;
   const double e = fuzz_unit(c, ch, k);
   switch (cls) {
   case FUZZ_ULP:
      if (e > 1.0 / 3.0)
         return nextafterf(r, INFINITY);
      if (e < -1.0 / 3.0)
         return nextafterf(r, -INFINITY);
      return r;
   case FUZZ_REL_LOGEXP: {
      /* 2^-21 full precision, 2^-10 partial (ALT mode only). */
      const double bound = c->partial && c->alt ? ldexp(1.0, -10) : ldexp(1.0, -21);
      return (float)((double)r * (1.0 + e * bound));
   }
   case FUZZ_REL_POW:
      return (float)((double)r * (1.0 + e * ldexp(1.0, -15)));
   case FUZZ_ABS_TRIG: {
      double v = (double)r + e * 0.0008;
      if (v > 1.0)
         v = 1.0;
      if (v < -1.0)
         v = -1.0;
      return (float)v;
   }
   }
   return r;
}

/* LOG (6.3.2), shared with POW. */
static float
math_log2(const struct math_ctx *c, float x)
{
   x = flush(x);
   if (c->alt) {
      x = fabsf(x);
      if (x == 0.0f)
         return -FLT_MAX;
   }
   if (isnan(x))
      return x;
   if (x == 0.0f)
      return c->q->math_log2_zero_nan ? NAN : -INFINITY;
   if (x < 0.0f)
      return NAN;
   return (float)log2((double)x);
}

/* EXP (6.3.3), shared with POW. */
static float
math_exp2(float x)
{
   x = flush(x);
   if (isnan(x))
      return x;
   if (x == 0.0f)
      return 1.0f;
   return (float)exp2((double)x);
}

/* One float function of one channel.  out[1] for SINCOS.  *poison set by
 * POISON-mode quirks.
 */
static void
float_fn(const struct math_ctx *c, unsigned fn, float a, float b, unsigned ch,
         float out[2], bool *poison)
{
   const struct g4_quirks *q = c->q;
   a = flush(a);
   b = flush(b);
   float r = 0.0f, r1 = 0.0f;
   enum fuzz_class cls = FUZZ_ULP;

   switch (fn) {
   case ELK_MATH_FUNCTION_INV:
      if (a == 0.0f)
         r = c->alt ? copysignf(FLT_MAX, a) : copysignf(INFINITY, a);
      else
         r = (float)(1.0 / (double)a);
      break;
   case ELK_MATH_FUNCTION_LOG:
      r = math_log2(c, a);
      cls = FUZZ_REL_LOGEXP;
      break;
   case ELK_MATH_FUNCTION_EXP:
      r = math_exp2(a);
      cls = FUZZ_REL_LOGEXP;
      break;
   case ELK_MATH_FUNCTION_SQRT:
      if (c->alt)
         a = fabsf(a);
      if (a == 0.0f)
         r = c->alt ? 0.0f : a; /* IEEE: sqrt(-0) = -0 */
      else if (a < 0.0f)
         r = NAN;
      else
         r = (float)sqrt((double)a);
      break;
   case ELK_MATH_FUNCTION_RSQ:
      if (c->alt)
         a = fabsf(a);
      if (a == 0.0f)
         r = c->alt ? FLT_MAX : copysignf(INFINITY, a);
      else if (a < 0.0f)
         r = NAN;
      else
         r = (float)(1.0 / sqrt((double)a));
      break;
   case ELK_MATH_FUNCTION_SIN:
   case ELK_MATH_FUNCTION_COS:
   case ELK_MATH_FUNCTION_SINCOS: {
      cls = FUZZ_ABS_TRIG;
      float s, co;
      if (isinf(a) || isnan(a)) {
         s = co = NAN;
      } else if (a == 0.0f) {
         s = a;
         co = (q->math_cos_zero_is_zero && !c->alt) ? a : 1.0f;
      } else {
         s = (float)sin((double)a);
         co = (float)cos((double)a);
      }
      if (q->math_trig_range_poison && isfinite(a) &&
          fabs((double)a) > 100.0 * 3.14159265358979323846)
         *poison = true;
      if (fn == ELK_MATH_FUNCTION_COS) {
         r = co;
      } else {
         r = s;
         r1 = co;
      }
      break;
   }
   case ELK_MATH_FUNCTION_POW: {
      /* 6.3.6: dst = 2^(src1 * log2(abs(src0))).  Measured (probe
       * hw-math-pow, every special base and exponent): the formula with the
       * LOG and EXP special values and an IEEE product (0 * inf = NaN),
       * except that a zero logarithm (base +-1) gives 1 for any non-NaN
       * exponent, +-inf included.
       */
      cls = FUZZ_REL_POW;
      const float base = fabsf(a);
      const float l = math_log2(c, base);
      if (l == 0.0f && !isnan(b))
         r = 1.0f;
      else
         r = math_exp2((float)((double)b * (double)l));
      if (q->math_pow_special_poison &&
          (base == 0.0f || !isfinite(base) || b == 0.0f || !isfinite(b)))
         *poison = true;
      break;
   }
   default:
      break;
   }

   r = apply_fuzz(c, r, cls, ch, 0);
   r1 = apply_fuzz(c, r1, cls, ch, 1);
   if (q->nan_canonical) {
      /* Every NaN result is 0xffc00000, NaN inputs included (probes
       * hw-math-a, hw-math-b, hw-math-trig, hw-math-pow).
       */
      if (isnan(r))
         r = u2f(G4_NAN_CANONICAL);
      if (isnan(r1))
         r1 = u2f(G4_NAN_CANONICAL);
   }
   if (c->alt) {
      if (isinf(r))
         r = copysignf(FLT_MAX, r);
      if (isinf(r1))
         r1 = copysignf(FLT_MAX, r1);
   }
   out[0] = flush(r);
   out[1] = flush(r1);
}

/* INT DIV (6.3.10) of one channel: den = operand 0, num = operand 1. */
static void
int_div(const struct g4_quirks *q, bool is_signed, uint32_t den, uint32_t num,
        uint32_t *quo, uint32_t *rem, bool *poison)
{
   if (is_signed) {
      const int32_t n = (int32_t)num, d = (int32_t)den;
      if (d == 0) {
         *quo = *rem = n >= 0 ? 0x7fffffffu : 0x80000000u;
         if (q->math_idiv_zero_poison)
            *poison = true;
      } else if (n == INT32_MIN && d == -1) {
         /* Measured (probe hw-math-idiv): the quotient saturates. */
         *quo = 0x7fffffffu;
         *rem = 0;
         if (q->math_idiv_overflow_poison)
            *poison = true;
      } else {
         *quo = (uint32_t)(n / d);
         *rem = (uint32_t)(n % d);
      }
   } else {
      if (den == 0) {
         *quo = *rem = 0xffffffffu;
         if (q->math_idiv_zero_poison)
            *poison = true;
      } else {
         *quo = num / den;
         *rem = num % den;
      }
   }
}

static float
saturate(float x)
{
   if (isnan(x) || x < 0.0f)
      return 0.0f;
   if (x > 1.0f)
      return 1.0f;
   return x;
}

/* Operand o (0, 1) of channel ch (0-15): value, poison of its dword. */
struct operands {
   uint32_t v[2][16];
   bool poison[2][16];
};

static void
load_reg(struct operands *ops, unsigned o, unsigned ch0, const g4_reg *r,
         uint32_t poison)
{
   for (unsigned l = 0; l < 8; l++) {
      ops->v[o][ch0 + l] = r->ud[l];
      ops->poison[o][ch0 + l] = (poison >> (4 * l)) & 0xf;
   }
}

enum g4_status
g4_sf_math(struct g4_thread *t, struct g4_msg *m)
{
   struct g4_env *env = t->env;
   const struct g4_quirks *q = &env->quirks;
   const unsigned fn = G4_MATH_FN(m->desc);
   const unsigned nops = g4_math_num_operands(fn);
   const unsigned nres = g4_math_num_results(fn);
   const bool wide = g4_math_is_16ch(fn, m->exec_size);

   /* Outside the model; g4_chk_send() has reported SEND_DESC. */
   if (nops == 0 || (m->exec_size == 16 && nops == 2) || m->mlen < nops ||
       (wide && nres != 1) || m->payload == NULL)
      return G4_ERR_UNIMPLEMENTED;

   struct operands ops;
   memset(&ops, 0, sizeof(ops));
   load_reg(&ops, 0, 0, &m->payload[0],
            m->payload_poison ? m->payload_poison[0] : 0);
   if (nops == 2) {
      load_reg(&ops, 1, 0, &m->payload[1],
               m->payload_poison ? m->payload_poison[1] : 0);
   } else if (wide) {
      if (m->mlen >= 2) {
         load_reg(&ops, 0, 8, &m->payload[1],
                  m->payload_poison ? m->payload_poison[1] : 0);
      } else if (m->base_mrf + 1 < G4_NUM_MRF) {
         /* Descriptor mlen 1 (as elk emits it): m(n+1) as it is now (the
          * MRF is unaltered by the send, PRM V4 14.2.44).
          */
         load_reg(&ops, 0, 8, &t->mrf[m->base_mrf + 1],
                  t->mrf_poison[m->base_mrf + 1]);
      } else {
         return G4_ERR_UNIMPLEMENTED;
      }
   }

   const unsigned nch = wide ? 16 : 8;
   const uint16_t emask = wide ? m->emask : (m->emask & 0xff);
   const bool scalar_desc = G4_MATH_SCALAR(m->desc);
   const bool scalar = scalar_desc && q->math_scalar_group;

   /* MATH_SCALAR_NONUNIFORM: looks at the operands, not at the model, so
    * it fires with math_scalar_group off too.
    */
   if (scalar_desc) {
      bool reported = false;
      for (unsigned g = 0; g < nch / 4 && !reported; g++) {
         const unsigned en = (emask >> (4 * g)) & 0xf;
         if (!en)
            continue;
         const unsigned first = 4 * g + (unsigned)__builtin_ctz(en);
         for (unsigned o = 0; o < nops && !reported; o++) {
            for (unsigned c = first + 1; c < 4 * g + 4; c++) {
               if ((emask & (1u << c)) && ops.v[o][c] != ops.v[o][first]) {
                  if (g4_report(env, G4_CHECK_MATH_SCALAR_NONUNIFORM, t,
                                t->kernel, m->ip, (int)c,
                                "scalar source structure, operand %u differs between channels %u (0x%08x) and %u (0x%08x) of group %u",
                                o, first, ops.v[o][first], c, ops.v[o][c], g))
                     return G4_ERR_CHECK;
                  reported = true;
                  break;
               }
            }
         }
      }
   }

   struct math_ctx ctx = {
      .q = q,
      .alt = m->fp_alt,
      .partial = G4_MATH_PARTIAL(m->desc),
      .fuzz = q->math_fuzz,
      .seed = env->seed,
      .ip = m->ip,
   };

   uint32_t res[2][16];
   bool res_poison[16];
   memset(res, 0, sizeof(res));
   memset(res_poison, 0, sizeof(res_poison));

   for (unsigned n = 0; n < nch; n++) {
      if (!(emask & (1u << n)))
         continue;
      const unsigned src = scalar ? (n & ~3u) : n;
      unsigned src1 = src;
      if (fn == ELK_MATH_FUNCTION_POW && q->math_pow_src1_scalar)
         src1 = scalar ? (n & ~3u) : 0;
      bool poison = ops.poison[0][src] ||
                    (nops == 2 && ops.poison[1][src1]);

      if (g4_math_is_int(fn)) {
         uint32_t quo, rem;
         int_div(q, G4_MATH_SIGNED(m->desc), ops.v[0][src], ops.v[1][src1],
                 &quo, &rem, &poison);
         if (fn == ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER) {
            res[0][n] = quo;
            res[1][n] = rem;
         } else {
            res[0][n] = fn == ELK_MATH_FUNCTION_INT_DIV_QUOTIENT ? quo : rem;
         }
      } else {
         float out[2];
         float_fn(&ctx, fn, u2f(ops.v[0][src]),
                  nops == 2 ? u2f(ops.v[1][src1]) : 0.0f, n, out, &poison);
         if (G4_MATH_SATURATE(m->desc)) {
            out[0] = saturate(out[0]);
            out[1] = saturate(out[1]);
         }
         res[0][n] = f2u(out[0]);
         res[1][n] = f2u(out[1]);
      }
      res_poison[n] = poison;
   }

   /* Response registers: 8-channel: nres registers, each channels 0-7;
    * 16-channel: two registers, channels 0-7 then 8-15.  A 16-channel
    * message sent with descriptor rlen 1 (as elk emits it) still writes
    * two registers: m->rlen is raised to 2 so that the write-back covers
    * the second one.
    */
   unsigned nout;
   if (wide) {
      nout = 2;
      if (m->rlen < 2)
         m->rlen = 2;
   } else {
      nout = nres < m->rlen ? nres : m->rlen;
   }
   for (unsigned r = 0; r < m->rlen && r < 16; r++) {
      memset(&m->response[r], 0, sizeof(m->response[r]));
      m->response_def[r] = 0;
      m->response_poison[r] = 0;
   }
   for (unsigned r = 0; r < nout; r++) {
      for (unsigned l = 0; l < 8; l++) {
         const unsigned n = wide ? 8 * r + l : l;
         if (!(emask & (1u << n)))
            continue;
         m->response[r].ud[l] = wide ? res[0][n] : res[r][n];
         m->response_def[r] |= 0xfu << (4 * l);
         if (res_poison[n])
            m->response_poison[r] |= 0xfu << (4 * l);
      }
   }
   return G4_OK;
}
