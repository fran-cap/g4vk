/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Operand fetch and store: region
 * addressing, immediates (V, VF), type extension, source modifiers,
 * destination conversion and saturation, compression register selection,
 * architecture-register operands (g4sim_private.h section 1).
 *
 * Sources: PRM V4 11.3.6-11.3.10 (regions, restrictions), 11.5.2
 * (compressed operand selection), 10.4 (conversions), 13.2 Table 13-4
 * (saturation), 14.2.44 (the implied move of send is done by the caller
 * with these functions).
 */

#include <math.h>
#include <string.h>

#include "compiler/elk/elk_reg.h"
#include "g4sim_private.h"

#define GRF_BYTES (G4_NUM_GRF * 32)

/* ------------------------------------------------------------------------
 * Types
 * ------------------------------------------------------------------------ */

static unsigned
type_size(enum elk_reg_type t)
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
type_is_float(enum elk_reg_type t)
{
   return t == ELK_REGISTER_TYPE_F || t == ELK_REGISTER_TYPE_VF;
}

/* Types of the Gen4 register files (PRM V4 13.2.3). */
static bool
type_supported(enum elk_reg_type t, bool imm)
{
   switch (t) {
   case ELK_REGISTER_TYPE_F:
   case ELK_REGISTER_TYPE_D:
   case ELK_REGISTER_TYPE_UD:
   case ELK_REGISTER_TYPE_W:
   case ELK_REGISTER_TYPE_UW:
      return true;
   case ELK_REGISTER_TYPE_B:
   case ELK_REGISTER_TYPE_UB:
      return !imm;
   case ELK_REGISTER_TYPE_V:
   case ELK_REGISTER_TYPE_VF:
      return imm;
   default:
      return false;
   }
}

static void
set_from_bits(struct g4_vals *v, unsigned c, enum elk_reg_type t,
              uint32_t bits)
{
   v->raw[c] = bits;
   switch (t) {
   case ELK_REGISTER_TYPE_F: {
      float f;
      memcpy(&f, &bits, 4);
      v->f[c] = f;
      v->i[c] = 0;
      break;
   }
   case ELK_REGISTER_TYPE_D:
      v->i[c] = (int32_t)bits;
      break;
   case ELK_REGISTER_TYPE_UD:
      v->i[c] = (uint32_t)bits;
      break;
   case ELK_REGISTER_TYPE_W:
      v->i[c] = (int16_t)(uint16_t)bits;
      break;
   case ELK_REGISTER_TYPE_UW:
      v->i[c] = (uint16_t)bits;
      break;
   case ELK_REGISTER_TYPE_B:
      v->i[c] = (int8_t)(uint8_t)bits;
      break;
   case ELK_REGISTER_TYPE_UB:
      v->i[c] = (uint8_t)bits;
      break;
   default:
      v->i[c] = bits;
      break;
   }
   if (!type_is_float(t))
      v->f[c] = (double)v->i[c];
}

static uint32_t
load_bits(const uint8_t *p, unsigned size)
{
   uint32_t v = 0;
   memcpy(&v, p, size);
   return v;
}

/* Channels of one half (design 3.7). */
static unsigned
half_channels(const struct g4_insn *in)
{
   return in->compression == ELK_COMPRESSION_COMPRESSED ? in->exec_size / 2
                                                        : in->exec_size;
}

/* Accumulator of the half: acc1 for the second half of a compressed
 * instruction and for SecHalf (PRM V4 11.5.2, implicit and explicit).
 */
static unsigned
acc_index(const struct g4_insn *in, unsigned half, unsigned nr)
{
   if (in->compression == ELK_COMPRESSION_2NDHALF)
      return 1;
   return (nr & 1) | (half ? 1u : 0u);
}

/* Whether the source is a scalar for the compression rule (HStride =
 * VStride = 0; immediates always), PRM V4 11.5.2.
 */
static bool
src_is_scalar(const struct g4_operand *op)
{
   return op->file == ELK_IMMEDIATE_VALUE ||
          (!op->vstride_1d && op->vstride == 0 && op->hstride == 0);
}

/* ------------------------------------------------------------------------
 * Architecture registers as byte arrays
 * ------------------------------------------------------------------------ */

static bool
arf_view_read(const struct g4_thread *t, unsigned nr, g4_reg *r)
{
   memset(r, 0, sizeof(*r));
   switch (nr & 0xf0) {
   case ELK_ARF_NULL:
      return true;
   case ELK_ARF_ADDRESS:
      memcpy(r->uw, t->a0, sizeof(t->a0));
      return true;
   case ELK_ARF_FLAG:
      r->uw[0] = t->f0[0];
      r->uw[1] = t->f0[1];
      return true;
   case ELK_ARF_MASK:
      r->uw[0] = t->amask;
      r->uw[1] = t->imask;
      r->uw[2] = t->lmask;
      r->uw[3] = t->cmask;
      return true;
   case ELK_ARF_MASK_STACK:
      for (unsigned i = 0; i < 16; i++) {
         r->ub[i] = t->istack[i] & 0xf;
         r->ub[16 + i] = t->lstack[i] & 0xf;
      }
      return true;
   case ELK_ARF_MASK_STACK_DEPTH:
      r->uw[0] = t->imsd & 0xf;
      r->uw[1] = t->lmsd & 0xf;
      return true;
   case ELK_ARF_STATE:
      memcpy(r->ud, t->sr0, sizeof(t->sr0));
      return true;
   case ELK_ARF_CONTROL:
      memcpy(r->ud, t->cr0, sizeof(t->cr0));
      return true;
   case ELK_ARF_IP:
      for (unsigned i = 0; i < 8; i++)
         r->ud[i] = t->ip;
      return true;
   default:
      return false;
   }
}

/* Writes back the bytes `bytes` of r into the architecture register. */
static void
arf_view_write(struct g4_thread *t, unsigned nr, const g4_reg *r,
               uint32_t bytes)
{
   const bool spf = (t->cr0[0] & 4) != 0;
   switch (nr & 0xf0) {
   case ELK_ARF_ADDRESS:
      for (unsigned i = 0; i < 8; i++) {
         const uint32_t m = 3u << (2 * i);
         if (bytes & m) {
            uint16_t v = t->a0[i];
            if (bytes & (1u << (2 * i)))
               v = (uint16_t)((v & 0xff00) | r->ub[2 * i]);
            if (bytes & (2u << (2 * i)))
               v = (uint16_t)((v & 0x00ff) | (r->ub[2 * i + 1] << 8));
            t->a0[i] = v;
            t->a0_def |= (uint16_t)(1u << i);
         }
      }
      break;
   case ELK_ARF_FLAG:
      for (unsigned s = 0; s < 2; s++) {
         if (bytes & (3u << (2 * s))) {
            uint16_t v = t->f0[s];
            if (bytes & (1u << (2 * s)))
               v = (uint16_t)((v & 0xff00) | r->ub[2 * s]);
            if (bytes & (2u << (2 * s)))
               v = (uint16_t)((v & 0x00ff) | (r->ub[2 * s + 1] << 8));
            t->f0[s] = v;
            g4_chk_flag_write(t, s, 0xffff);
         }
      }
      break;
   case ELK_ARF_MASK: {
      uint16_t *m[4] = { &t->amask, &t->imask, &t->lmask, &t->cmask };
      for (unsigned i = 0; i < 4; i++) {
         if (bytes & (1u << (2 * i)))
            *m[i] = (uint16_t)((*m[i] & 0xff00) | r->ub[2 * i]);
         if (bytes & (2u << (2 * i)))
            *m[i] = (uint16_t)((*m[i] & 0x00ff) | (r->ub[2 * i + 1] << 8));
      }
      break;
   }
   case ELK_ARF_MASK_STACK:
      if (spf)
         break;   /* read-only with SPF (PRM V4 11.3.4.8) */
      for (unsigned i = 0; i < 16; i++) {
         if (bytes & (1u << i))
            t->istack[i] = r->ub[i] & 0xf;
         if (bytes & (1u << (16 + i)))
            t->lstack[i] = r->ub[16 + i] & 0xf;
      }
      break;
   case ELK_ARF_MASK_STACK_DEPTH:
      if (spf)
         break;
      if (bytes & 0x3)
         t->imsd = r->ub[0] & 0xf;
      if (bytes & 0xc)
         t->lmsd = r->ub[2] & 0xf;
      break;
   case ELK_ARF_CONTROL:
      for (unsigned i = 0; i < 4; i++) {
         for (unsigned b = 0; b < 4; b++) {
            if (bytes & (1u << (4 * i + b))) {
               t->cr0[i] &= ~(0xffu << (8 * b));
               t->cr0[i] |= (uint32_t)r->ub[4 * i + b] << (8 * b);
            }
         }
      }
      break;
   default:
      /* null: discarded; sr0: read-only; ip: handled by the caller. */
      break;
   }
}

/* ------------------------------------------------------------------------
 * Source fetch
 * ------------------------------------------------------------------------ */

/* Byte offset of element c relative to the region origin (align1). */
static int
a1_offset(const struct g4_operand *op, unsigned c, unsigned size)
{
   const unsigned w = op->width ? op->width : 1;
   return (int)(((c / w) * op->vstride + (c % w) * op->hstride) * size);
}

/* Byte offset of element c relative to the region origin (align16). */
static int
a16_offset(const struct g4_operand *op, unsigned c, unsigned size)
{
   const unsigned group = c / 4, comp = c % 4;
   return (int)((group * op->vstride + op->swizzle[comp]) * size);
}

static enum g4_status
fetch_imm(const struct g4_insn *in, const struct g4_operand *op,
          struct g4_vals *v)
{
   const uint32_t imm = op->imm;
   for (unsigned c = 0; c < v->n; c++) {
      switch (op->type) {
      case ELK_REGISTER_TYPE_V: {
         /* 8 signed 4-bit integers, element c % 8 (PRM V4 10.2.4). */
         const unsigned e = c % 8;
         const int nib = (int)((imm >> (4 * e)) & 0xf);
         v->i[c] = nib >= 8 ? nib - 16 : nib;
         v->f[c] = (double)v->i[c];
         v->raw[c] = (uint16_t)(int16_t)v->i[c];
         break;
      }
      case ELK_REGISTER_TYPE_VF: {
         /* 4 restricted floats, element c % 4 (PRM V4 10.2.5). */
         const unsigned e = c % 4;
         const float f = elk_vf_to_float((unsigned char)(imm >> (8 * e)));
         uint32_t bits;
         memcpy(&bits, &f, 4);
         v->f[c] = f;
         v->raw[c] = bits;
         break;
      }
      case ELK_REGISTER_TYPE_W:
      case ELK_REGISTER_TYPE_UW:
         set_from_bits(v, c, op->type, imm & 0xffff);
         break;
      default:
         set_from_bits(v, c, op->type, imm);
         break;
      }
   }
   (void)in;
   return G4_OK;
}

static enum g4_status
report_bounds(struct g4_thread *t, const struct g4_insn *in, int channel,
              const char *what)
{
   const bool stop = g4_report(t->env, G4_CHECK_REGION_BOUNDS, t, t->kernel,
                               in->ip, channel, "%s", what);
   return stop ? G4_ERR_CHECK : G4_OK;
}

enum g4_status
g4_fetch_src(struct g4_thread *t, const struct g4_insn *in, unsigned src,
             unsigned half, uint16_t emask, struct g4_vals *v)
{
   struct g4_operand op = in->src[src];
   const unsigned n = half_channels(in);

   memset(v, 0, sizeof(*v));
   v->n = n;
   v->is_float = type_is_float(op.type);

   if (!type_supported(op.type, op.file == ELK_IMMEDIATE_VALUE))
      return g4_unimplemented(t, in, "source %u type %s", src,
                              elk_reg_type_to_letters(op.type));

   if (op.file == ELK_IMMEDIATE_VALUE)
      return fetch_imm(in, &op, v);

   const unsigned size = type_size(op.type);
   const bool compr = in->compression == ELK_COMPRESSION_COMPRESSED;
   const bool a16 = in->access_mode == ELK_ALIGN_16;

   if (op.indirect && a16)
      return g4_unimplemented(t, in, "align16 indirect source");
   if (op.indirect && op.vstride_1d && op.width > 1)
      return g4_unimplemented(t, in, "Vx1 indirect source region");

   if (op.file == ELK_MESSAGE_REGISTER_FILE)
      return g4_unimplemented(t, in, "MRF as a source (write-only file)");

   /* Second half of a compressed instruction (PRM V4 11.5.2). */
   bool word_exception = false;
   if (compr && half == 1 && !src_is_scalar(&op)) {
      const unsigned dsz = type_size(in->dst.type);
      if (in->exec_size == 16 && dsz == 4 && in->dst.hstride == 1 &&
          size == 2 && op.hstride == 1 && !op.indirect) {
         op.subnr |= 16;              /* word source, dword destination */
         word_exception = true;
      } else if (op.indirect) {
         op.ia_subnr |= 1;
      } else if (in->opcode == ELK_OPCODE_PLN && src == 1) {
         op.nr += 2;                  /* PRM V4 11.5.3, DevCTG-B+ */
      } else {
         op.nr |= 1;
      }
   }
   (void)word_exception;

   if (op.file == ELK_ARCHITECTURE_REGISTER_FILE) {
      const unsigned kind = op.nr & 0xf0;
      if (kind == ELK_ARF_ACCUMULATOR) {
         const unsigned ai = acc_index(in, half, op.nr);
         uint16_t chans = 0;
         for (unsigned c = 0; c < n; c++) {
            const int off = op.subnr + (a16 ? a16_offset(&op, c, size)
                                             : a1_offset(&op, c, size));
            const unsigned e = (unsigned)off / size;
            if (e >= 16) {
               if (report_bounds(t, in, (int)c, "accumulator element beyond channel 15"))
                  return G4_ERR_CHECK;
               continue;
            }
            if (emask & (1u << c))
               chans |= (uint16_t)(1u << e);
            const bool acc_f = (t->acc.is_float[ai] >> e) & 1;
            if (v->is_float) {
               v->f[c] = acc_f ? t->acc.f[ai][e] : (double)t->acc.i[ai][e];
               const float f = (float)v->f[c];
               memcpy(&v->raw[c], &f, 4);
            } else {
               v->i[c] = acc_f ? (int64_t)t->acc.f[ai][e] : t->acc.i[ai][e];
               v->f[c] = (double)v->i[c];
               v->raw[c] = (uint32_t)v->i[c];
            }
         }
         if (chans && g4_chk_acc_read(t, in, ai, chans))
            return G4_ERR_CHECK;
      } else {
         g4_reg r;
         if (!arf_view_read(t, op.nr, &r))
            return g4_unimplemented(t, in, "architecture register 0x%02x as a source", op.nr);
         if (kind == ELK_ARF_FLAG) {
            uint32_t touched = 0;
            for (unsigned c = 0; c < n; c++) {
               if (!(emask & (1u << c)))
                  continue;
               const int off = op.subnr + (a16 ? a16_offset(&op, c, size)
                                                : a1_offset(&op, c, size));
               for (unsigned b = 0; b < size; b++)
                  touched |= 1u << ((off + b) & 31);
            }
            for (unsigned s = 0; s < 2; s++) {
               if ((touched & (3u << (2 * s))) &&
                   g4_chk_flag_read(t, in, s, 0xffff))
                  return G4_ERR_CHECK;
            }
         }
         for (unsigned c = 0; c < n; c++) {
            const int off = op.subnr + (a16 ? a16_offset(&op, c, size)
                                             : a1_offset(&op, c, size));
            uint32_t bits = 0;
            if (off >= 0 && off + (int)size <= 32)
               bits = load_bits(&r.ub[off], size);
            set_from_bits(v, c, op.type, bits);
         }
      }
   } else {
      /* GRF: absolute byte addresses in the register file. */
      int addr[16];
      for (unsigned c = 0; c < n; c++) {
         int base;
         if (!op.indirect) {
            base = op.nr * 32 + op.subnr;
         } else if (op.vstride_1d) {
            /* VxH: one address register per channel (PRM V4 11.3.7). */
            const unsigned sub = op.ia_subnr + (half ? n : 0) + c;
            base = sub < 8 ? t->a0[sub] + op.ia_imm : -1;
         } else {
            base = (op.ia_subnr < 8 ? t->a0[op.ia_subnr] : 0) + op.ia_imm;
         }
         const int off = (op.indirect && op.vstride_1d)
                            ? 0 : (a16 ? a16_offset(&op, c, size)
                                       : a1_offset(&op, c, size));
         addr[c] = base < 0 ? -1 : base + off;
      }

      /* Region rules at run time (PRM V4 11.3.10 rules 11-13). */
      const int first_reg = addr[0] >= 0 ? addr[0] / 32 : 0;
      for (unsigned c = 0; c < n; c++) {
         const bool enabled = emask & (1u << c);
         const int a = addr[c];
         if (a < 0 || a + (int)size > GRF_BYTES) {
            if (enabled && report_bounds(t, in, (int)c, "source element outside the GRF"))
               return G4_ERR_CHECK;
            continue;
         }
         if (!enabled)
            continue;
         if (a / 32 != (a + (int)size - 1) / 32) {
            if (report_bounds(t, in, (int)c, "source element crosses a register boundary"))
               return G4_ERR_CHECK;
         } else if (!op.indirect) {
            const int reg = a / 32;
            if (a16 ? reg != first_reg : (reg != first_reg && reg != first_reg + 1)) {
               if (report_bounds(t, in, (int)c, a16 ? "align16 source beyond one register"
                                                    : "align1 source beyond two adjacent registers"))
                  return G4_ERR_CHECK;
            } else if (!a16) {
               const unsigned w = op.width ? op.width : 1;
               const unsigned row0 = c - c % w;
               if (addr[row0] >= 0 && addr[row0] / 32 != reg &&
                   report_bounds(t, in, (int)c, "source row crosses a register boundary"))
                  return G4_ERR_CHECK;
            }
         }
      }

      /* Gather bytes per register for the checker hooks. */
      uint32_t bytes_of[G4_NUM_GRF];
      uint8_t regs[32];
      unsigned nregs = 0;
      for (unsigned c = 0; c < n; c++) {
         const int a = addr[c];
         if (!(emask & (1u << c)) || a < 0 || a + (int)size > GRF_BYTES)
            continue;
         for (unsigned b = 0; b < size; b++) {
            const unsigned reg = (unsigned)(a + (int)b) / 32;
            bool seen = false;
            for (unsigned i = 0; i < nregs; i++)
               seen |= regs[i] == reg;
            if (!seen) {
               if (nregs == ARRAY_SIZE(regs))
                  break;
               regs[nregs++] = (uint8_t)reg;
               bytes_of[reg] = 0;
            }
            bytes_of[reg] |= 1u << ((a + (int)b) & 31);
         }
      }
      uint32_t poison_of[G4_NUM_GRF], taint_of[G4_NUM_GRF];
      for (unsigned i = 0; i < nregs; i++) {
         const unsigned reg = regs[i];
         poison_of[reg] = 0;
         taint_of[reg] = 0;
         if (g4_chk_read(t, in, src, reg, bytes_of[reg], &poison_of[reg],
                         &taint_of[reg]))
            return G4_ERR_CHECK;
      }

      for (unsigned c = 0; c < n; c++) {
         const int a = addr[c];
         uint32_t bits = 0;
         if (a >= 0 && a + (int)size <= GRF_BYTES) {
            const uint8_t *file = &t->grf[0].ub[0];
            bits = load_bits(file + a, size);
            if (emask & (1u << c)) {
               for (unsigned b = 0; b < size; b++) {
                  const unsigned reg = (unsigned)(a + (int)b) / 32;
                  const uint32_t bit = 1u << ((a + (int)b) & 31);
                  if (!(t->grf_def[reg] & bit))
                     v->undef |= (uint16_t)(1u << c);
                  for (unsigned i = 0; i < nregs; i++) {
                     if (regs[i] != reg)
                        continue;
                     if (poison_of[reg] & bit)
                        v->poison |= (uint16_t)(1u << c);
                     if (taint_of[reg] & bit)
                        v->taint |= (uint16_t)(1u << c);
                  }
               }
            }
         }
         set_from_bits(v, c, op.type, bits);
      }
   }

   /* Source modifiers: abs, then negate.  On Gen4 a negate on a logic
    * opcode's source is the arithmetic negation as well (design 3.6).
    */
   if (op.abs || op.negate) {
      for (unsigned c = 0; c < n; c++) {
         if (v->is_float) {
            double f = v->f[c];
            if (op.abs)
               f = fabs(f);
            if (op.negate)
               f = -f;
            v->f[c] = f;
            if (isnan(f) && t->env->quirks.nan_canonical) {
               /* Sign bit only; an sNaN stays signalling (probe
                * hw-math-b).
                */
               uint32_t bits = v->raw[c];
               if (op.abs)
                  bits &= 0x7fffffffu;
               if (op.negate)
                  bits ^= 0x80000000u;
               v->raw[c] = bits;
            } else {
               const float ff = (float)f;
               memcpy(&v->raw[c], &ff, 4);
            }
         } else {
            int64_t i = v->i[c];
            if (op.abs && i < 0)
               i = -i;
            if (op.negate)
               i = -i;
            v->i[c] = i;
            v->f[c] = (double)i;
            v->raw[c] = (uint32_t)i;
         }
      }
   }
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * Destination conversion
 * ------------------------------------------------------------------------ */

static bool
is_raw_move(const struct g4_insn *in)
{
   if (in->saturate)
      return false;
   if (in->opcode == ELK_OPCODE_MOV) {
      const struct g4_operand *s = &in->src[0];
      return s->type == in->dst.type && !s->negate && !s->abs;
   }
   if (in->opcode == ELK_OPCODE_SEL) {
      for (unsigned i = 0; i < 2; i++) {
         const struct g4_operand *s = &in->src[i];
         if (s->type != in->dst.type || s->negate || s->abs)
            return false;
      }
      return true;
   }
   return false;
}

static void
int_range(enum elk_reg_type t, int64_t *lo, int64_t *hi)
{
   switch (t) {
   case ELK_REGISTER_TYPE_D:
      *lo = INT32_MIN;
      *hi = INT32_MAX;
      break;
   case ELK_REGISTER_TYPE_UD:
      *lo = 0;
      *hi = UINT32_MAX;
      break;
   case ELK_REGISTER_TYPE_W:
      *lo = INT16_MIN;
      *hi = INT16_MAX;
      break;
   case ELK_REGISTER_TYPE_UW:
      *lo = 0;
      *hi = UINT16_MAX;
      break;
   case ELK_REGISTER_TYPE_B:
      *lo = INT8_MIN;
      *hi = INT8_MAX;
      break;
   default:
      *lo = 0;
      *hi = UINT8_MAX;
      break;
   }
}

static int64_t
int_from_bits(enum elk_reg_type t, uint32_t bits)
{
   switch (t) {
   case ELK_REGISTER_TYPE_D:
      return (int32_t)bits;
   case ELK_REGISTER_TYPE_W:
      return (int16_t)(uint16_t)bits;
   case ELK_REGISTER_TYPE_UW:
      return (uint16_t)bits;
   case ELK_REGISTER_TYPE_B:
      return (int8_t)(uint8_t)bits;
   case ELK_REGISTER_TYPE_UB:
      return (uint8_t)bits;
   default:
      return (uint32_t)bits;
   }
}

/* Conversion of channel c of r to type dt (design 3.3, PRM V4 10.4):
 * float to int toward zero, NaN -> 0, out of range clamped; integer
 * narrowing truncates, or clamps with saturate; int to float rounds to
 * nearest even (INFERRED, INT_TO_FLOAT_ROUNDING); float saturate to
 * [0, 1] with NaN -> 0.  *inexact is set for an int-to-float conversion
 * that loses bits.
 */
/* int64 to float, rounded toward zero (quirk fp_round_toward_zero, probe
 * hw-conv: int and uint sources alike).
 */
static float
int_to_float_rtz(int64_t v)
{
   const uint64_t m = v < 0 ? (uint64_t)(-v) : (uint64_t)v;
   if (m == 0)
      return 0.0f;
   const int n = 64 - __builtin_clzll(m);
   const uint64_t t = n > 24 ? (m >> (n - 24)) << (n - 24) : m;
   const float f = (float)t;            /* exact: at most 24 significant bits */
   return v < 0 ? -f : f;
}

static void
convert(const struct g4_quirks *q, const struct g4_insn *in,
        const struct g4_vals *r, unsigned c, enum elk_reg_type dt,
        uint32_t *bits, bool *is_f, double *fv, int64_t *iv, bool *inexact)
{
   const unsigned size = type_size(dt);
   const uint32_t mask = size >= 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
   *inexact = false;

   if (in->opcode == ELK_OPCODE_CMP || in->opcode == ELK_OPCODE_CMPN) {
      /* All ones or zero (design 3.4; only the LSB is defined). */
      *bits = r->i[c] ? mask : 0;
      *is_f = type_is_float(dt);
      if (*is_f) {
         float f;
         memcpy(&f, bits, 4);
         *fv = f;
      }
      *iv = int_from_bits(dt, *bits);
      return;
   }

   if (is_raw_move(in)) {
      *bits = r->raw[c] & mask;
      *is_f = type_is_float(dt);
      if (*is_f) {
         float f;
         memcpy(&f, bits, 4);
         *fv = f;
      }
      *iv = int_from_bits(dt, *bits);
      return;
   }

   if (type_is_float(dt)) {
      float f;
      bool nan_bits = false;
      if (r->is_float) {
         f = (float)r->f[c];
         /* NaN bits as produced (canonical, or a source NaN with its sign
          * changed by abs/negate): the double does not carry them.
          */
         nan_bits = isnan(f) && q != NULL && q->nan_canonical;
      } else if (q != NULL && q->fp_round_toward_zero) {
         f = int_to_float_rtz(r->i[c]);
         *inexact = (int64_t)(double)f != r->i[c];
      } else {
         f = (float)r->i[c];             /* host conversion: round to nearest even */
         *inexact = (int64_t)(double)f != r->i[c];
      }
      if (in->saturate) {
         /* -0 and negative denormals give +0 too (probe hw-alu-rnd2). */
         if (isnan(f))
            f = 0.0f;
         else if (f < 0.0f || (signbit(f) && q != NULL && q->sat_keeps_denorm))
            f = 0.0f;
         else if (f > 1.0f)
            f = 1.0f;
         nan_bits = false;
      }
      if (nan_bits)
         memcpy(&f, &r->raw[c], 4);
      memcpy(bits, &f, 4);
      *is_f = true;
      *fv = f;
      *iv = 0;
      return;
   }

   int64_t lo, hi, x;
   int_range(dt, &lo, &hi);
   if (r->is_float) {
      const double f = r->f[c];
      if (isnan(f))
         x = 0;
      else if (f <= (double)lo)
         x = lo;
      else if (f >= (double)hi)
         x = hi;
      else
         x = (int64_t)f;                 /* toward zero */
   } else {
      x = r->i[c];
      if (in->saturate)
         x = x < lo ? lo : x > hi ? hi : x;
   }
   *bits = (uint32_t)x & mask;
   *is_f = false;
   *iv = int_from_bits(dt, *bits);
}

void
g4_dst_value(const struct g4_insn *in, const struct g4_vals *r, unsigned c,
             bool *is_float, double *f, int64_t *i)
{
   const bool acc_dst = in->dst.file == ELK_ARCHITECTURE_REGISTER_FILE &&
                        (in->dst.nr & 0xf0) == ELK_ARF_ACCUMULATOR;
   *f = 0;
   *i = 0;
   if (acc_dst) {
      /* No destination conversion for the accumulator (PRM V4 11.3.9). */
      *is_float = r->is_float;
      *f = r->f[c];
      *i = r->i[c];
      return;
   }
   uint32_t bits;
   bool inexact;
   convert(NULL, in, r, c, in->dst.type, &bits, is_float, f, i, &inexact);
}

/* ------------------------------------------------------------------------
 * Destination store
 * ------------------------------------------------------------------------ */

/* "mov(8) mN, g0" in any spelling that copies all 32 bytes of r0 into
 * the MRF register unchanged (G4_WR_R0COPY, design 5.2).
 */
static bool
is_r0_copy(const struct g4_insn *in, unsigned n)
{
   const struct g4_operand *s = &in->src[0];
   if (in->opcode != ELK_OPCODE_MOV || !is_raw_move(in) ||
       in->pred_ctrl != ELK_PREDICATE_NONE ||
       s->file != ELK_GENERAL_REGISTER_FILE || s->nr != 0 || s->subnr != 0 ||
       s->indirect || in->dst.subnr != 0 || in->dst.indirect)
      return false;
   const unsigned size = type_size(s->type);
   const bool a16 = in->access_mode == ELK_ALIGN_16;
   if (n * size != 32 || (!a16 && in->dst.hstride != 1))
      return false;
   for (unsigned c = 0; c < n; c++) {
      const int off = a16 ? a16_offset(s, c, size) : a1_offset(s, c, size);
      if (off != (int)(c * size))
         return false;
   }
   return true;
}

enum g4_status
g4_store_dst(struct g4_thread *t, const struct g4_insn *in, unsigned half,
             const struct g4_vals *r, uint16_t emask)
{
   return g4_store_dst_flags(t, in, half, r, emask, 0);
}

enum g4_status
g4_store_dst_flags(struct g4_thread *t, const struct g4_insn *in,
                   unsigned half, const struct g4_vals *r, uint16_t emask,
                   unsigned wr_flags)
{
   struct g4_operand op = in->dst;
   const unsigned n = r->n;
   const bool compr = in->compression == ELK_COMPRESSION_COMPRESSED;
   const bool a16 = in->access_mode == ELK_ALIGN_16;
   const bool is_cmp = in->opcode == ELK_OPCODE_CMP || in->opcode == ELK_OPCODE_CMPN;

   if (op.file == ELK_IMMEDIATE_VALUE)
      return g4_unimplemented(t, in, "immediate destination");
   if (!type_supported(op.type, false))
      return g4_unimplemented(t, in, "destination type %s",
                              elk_reg_type_to_letters(op.type));

   const unsigned size = type_size(op.type);
   const unsigned hs = n == 1 ? 1 : op.hstride;

   /* Accumulator: no conversion, every channel written (design 3.1). */
   if (op.file == ELK_ARCHITECTURE_REGISTER_FILE &&
       (op.nr & 0xf0) == ELK_ARF_ACCUMULATOR) {
      const unsigned ai = acc_index(in, half, op.nr);
      uint16_t chans = 0, enabled = 0;
      for (unsigned c = 0; c < n; c++) {
         const unsigned e = (op.subnr / size) + c * hs;
         if (e >= 16)
            continue;
         chans |= (uint16_t)(1u << e);
         if (emask & (1u << c))
            enabled |= (uint16_t)(1u << e);
         if (r->is_float) {
            t->acc.f[ai][e] = r->f[c];
            t->acc.is_float[ai] |= (uint16_t)(1u << e);
         } else {
            t->acc.i[ai][e] = r->i[c];
            t->acc.is_float[ai] &= (uint16_t)~(1u << e);
         }
      }
      g4_chk_acc_write(t, ai, chans, enabled);
      return G4_OK;
   }

   if (op.file == ELK_ARCHITECTURE_REGISTER_FILE) {
      const unsigned kind = op.nr & 0xf0;
      if (kind == ELK_ARF_IP)
         return G4_OK;      /* next IP: g4_exec_flow / the interpreter loop */
      g4_reg view;
      if (!arf_view_read(t, op.nr, &view))
         return g4_unimplemented(t, in, "architecture register 0x%02x as a destination", op.nr);
      if (kind == ELK_ARF_NULL)
         return G4_OK;
      uint32_t bytes = 0;
      for (unsigned c = 0; c < n; c++) {
         if (!(emask & (1u << c)))
            continue;
         const unsigned off = op.subnr + (a16 ? c : c * hs) * size;
         if (off + size > 32)
            continue;
         uint32_t bits;
         bool is_f, inexact;
         double fv;
         int64_t iv;
         convert(&t->env->quirks, in, r, c, op.type, &bits, &is_f, &fv, &iv, &inexact);
         memcpy(&view.ub[off], &bits, size);
         bytes |= ((size >= 4 ? 0xfu : (1u << size) - 1)) << off;
      }
      arf_view_write(t, op.nr, &view, bytes);
      return G4_OK;
   }

   /* GRF or MRF. */
   int base;
   if (op.file == ELK_MESSAGE_REGISTER_FILE) {
      unsigned nr = op.nr;
      if (compr && half == 1)
         nr += op.compr4 ? 4 : 1;
      if (op.indirect)
         return g4_unimplemented(t, in, "indirect MRF destination");
      if (nr >= G4_NUM_MRF) {
         report_bounds(t, in, -1, "MRF destination beyond m15");
         return G4_OK;
      }
      base = (int)nr * 32 + op.subnr;
   } else if (op.file == ELK_GENERAL_REGISTER_FILE) {
      if (op.indirect) {
         if (a16)
            return g4_unimplemented(t, in, "align16 indirect destination");
         unsigned sub = op.ia_subnr;
         if (compr && half == 1)
            sub |= 1;
         base = (sub < 8 ? t->a0[sub] : 0) + op.ia_imm;
      } else {
         unsigned nr = op.nr;
         if (compr && half == 1)
            nr |= 1;
         base = (int)nr * 32 + op.subnr;
      }
   } else {
      return g4_unimplemented(t, in, "destination file %u", op.file);
   }

   const int limit = op.file == ELK_MESSAGE_REGISTER_FILE ? G4_NUM_MRF * 32 : GRF_BYTES;
   uint8_t *file = op.file == ELK_MESSAGE_REGISTER_FILE ? &t->mrf[0].ub[0]
                                                        : &t->grf[0].ub[0];

   uint32_t bits_of[16];
   int addr_of[16];
   int first_reg = -1;
   bool crossed = false;
   for (unsigned c = 0; c < n; c++) {
      addr_of[c] = base + (int)((a16 ? c : c * hs) * size);
      bits_of[c] = 0;
      if (!(emask & (1u << c)))
         continue;
      const int a = addr_of[c];
      if (a < 0 || a + (int)size > limit) {
         if (report_bounds(t, in, (int)c, "destination element outside the register file"))
            return G4_ERR_CHECK;
         addr_of[c] = -1;
         continue;
      }
      if (first_reg < 0)
         first_reg = a / 32;
      if (a / 32 != first_reg || (a + (int)size - 1) / 32 != first_reg)
         crossed = true;
      bool is_f, inexact;
      double fv;
      int64_t iv;
      convert(&t->env->quirks, in, r, c, op.type, &bits_of[c], &is_f, &fv, &iv, &inexact);
      if (inexact &&
          g4_report(t->env, G4_CHECK_INT_TO_FLOAT_ROUNDING, t, t->kernel,
                    in->ip, (int)c,
                    "int %lld to float is not exact (rounded %s)",
                    (long long)r->i[c],
                    t->env->quirks.fp_round_toward_zero ? "toward zero" : "to nearest even"))
         return G4_ERR_CHECK;
   }
   if (crossed &&
       report_bounds(t, in, -1, "destination region crosses a register boundary"))
      return G4_ERR_CHECK;

   /* Per register: bytes, poison and taint, the checker hook, the write. */
   /* The CMP_HIGH_BITS taint travels through raw moves and the logic
    * opcodes (whose readers P2 exempts), and is cleared by anything else.
    */
   const bool raw = is_raw_move(in) || in->opcode == ELK_OPCODE_AND ||
                    in->opcode == ELK_OPCODE_OR || in->opcode == ELK_OPCODE_XOR ||
                    in->opcode == ELK_OPCODE_NOT;
   unsigned flags = wr_flags;
   if (is_cmp)
      flags |= G4_WR_CMP;
   else if (raw)
      flags |= G4_WR_RAWMOVE;
   if (op.file == ELK_MESSAGE_REGISTER_FILE &&
       ((wr_flags & G4_WR_IMPLIED) || in->opcode == ELK_OPCODE_MOV) &&
       is_r0_copy(in, n) && emask == (uint16_t)((1u << n) - 1))
      flags |= G4_WR_R0COPY;

   for (unsigned c = 0; c < n; c++) {
      const int a = addr_of[c];
      if (!(emask & (1u << c)) || a < 0)
         continue;
      /* Group the channels of one register into one hook call. */
      const int reg = a / 32;
      bool done = false;
      for (unsigned p = 0; p < c; p++)
         done |= (emask & (1u << p)) && addr_of[p] >= 0 && addr_of[p] / 32 == reg;
      if (done)
         continue;
      uint32_t bytes = 0, poison = 0, taint = 0;
      for (unsigned q = c; q < n; q++) {
         const int aq = addr_of[q];
         if (!(emask & (1u << q)) || aq < 0)
            continue;
         for (unsigned b = 0; b < size; b++) {
            const int ab = aq + (int)b;
            if (ab / 32 != reg)
               continue;
            const uint32_t bit = 1u << (ab & 31);
            bytes |= bit;
            if (r->poison & (1u << q))
               poison |= bit;
            if (raw && (r->taint & (1u << q)))
               taint |= bit;
         }
      }
      if (g4_chk_write(t, in, op.file, (unsigned)reg, bytes, poison, taint, flags))
         return G4_ERR_CHECK;
   }
   for (unsigned c = 0; c < n; c++) {
      const int a = addr_of[c];
      if (!(emask & (1u << c)) || a < 0)
         continue;
      memcpy(file + a, &bits_of[c], size);
   }
   return G4_OK;
}
