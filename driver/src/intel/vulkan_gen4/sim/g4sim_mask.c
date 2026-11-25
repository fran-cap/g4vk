/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Evaluate(), predication, flag
 * update, mask stacks, flow control (g4sim_private.h section 1).
 *
 * Sources: PRM V4 14.1.2-14.1.3 (Jump, Push/Pop/TopOfStack, Evaluate),
 * 13.2.2 (PredCtrl encodings), 11.3.4.6-11.3.4.9 (flag, mask, mask stack
 * and depth registers), 14.2.x (if, iff, else, endif, do, while, break,
 * cont, halt, jmpi); jump counts as elk emits them (elk_eu_emit.c,
 * elk_eu_compact.c: units of 16 bytes relative to the instruction).
 */

#include <string.h>

#include "g4sim_private.h"

static bool
spf(const struct g4_thread *t)
{
   return (t->cr0[0] & 4) != 0;
}

static uint32_t
exec_bits(unsigned exec_size)
{
   return exec_size >= 32 ? 0xffffffffu : (1u << exec_size) - 1;
}

/* Channels of the instruction in the 16-bit flag/mask domain that the
 * half covers (before the SecHalf shift).
 */
static uint16_t
domain(const struct g4_insn *in, unsigned half)
{
   if (in->compression == ELK_COMPRESSION_COMPRESSED)
      return (uint16_t)(half ? 0xff00 : 0x00ff) &
             (uint16_t)exec_bits(in->exec_size);
   if (in->compression == ELK_COMPRESSION_2NDHALF)
      return (uint16_t)(exec_bits(in->exec_size) << 8);
   return (uint16_t)exec_bits(in->exec_size);
}

/* From the 16-bit domain to the bits of the half (bit 0 = first channel
 * of the half).
 */
static uint16_t
to_half(const struct g4_insn *in, unsigned half, uint16_t m)
{
   uint16_t r;
   if (in->compression == ELK_COMPRESSION_COMPRESSED)
      r = half ? (uint16_t)(m >> 8) : (uint16_t)(m & 0xff);
   else if (in->compression == ELK_COMPRESSION_2NDHALF)
      r = (uint16_t)(m >> 8);
   else
      r = m;
   const unsigned n = in->compression == ELK_COMPRESSION_COMPRESSED
                         ? in->exec_size / 2 : in->exec_size;
   return (uint16_t)(r & exec_bits(n));
}

static uint16_t
group_any(uint16_t f, unsigned g)
{
   uint16_t r = 0;
   const uint16_t gm = (uint16_t)((1u << g) - 1);
   for (unsigned s = 0; s < 16; s += g) {
      if (f & (gm << s))
         r |= (uint16_t)(gm << s);
   }
   return r;
}

static uint16_t
group_all(uint16_t f, unsigned g)
{
   uint16_t r = 0;
   const uint16_t gm = (uint16_t)((1u << g) - 1);
   for (unsigned s = 0; s < 16; s += g) {
      if ((f & (gm << s)) == (gm << s))
         r |= (uint16_t)(gm << s);
   }
   return r;
}

/* Flag bits a group predicate reads for the channels `need`. */
static uint16_t
group_reads(uint16_t need, unsigned g)
{
   return group_any(need, g);
}

/* PMask in the 16-bit domain (PRM V4 13.2.2; PredInv applied after the
 * combination).  need: channels whose predicate matters (for the flag
 * read check).
 */
static uint16_t
pmask16(struct g4_thread *t, const struct g4_insn *in, uint16_t need,
        bool check)
{
   if (in->pred_ctrl == ELK_PREDICATE_NONE)
      return 0xffff;

   const unsigned sub = in->flag_subreg & 1;
   const uint16_t f = t->f0[sub];
   uint16_t p = 0, reads = need;
   bool both = false;

   if (in->access_mode == ELK_ALIGN_1) {
      switch (in->pred_ctrl) {
      case ELK_PREDICATE_NORMAL:
         p = f;
         break;
      case ELK_PREDICATE_ALIGN1_ANYV:
         p = t->f0[0] | t->f0[1];
         both = true;
         break;
      case ELK_PREDICATE_ALIGN1_ALLV:
         p = t->f0[0] & t->f0[1];
         both = true;
         break;
      case ELK_PREDICATE_ALIGN1_ANY2H:
         p = group_any(f, 2);
         reads = group_reads(need, 2);
         break;
      case ELK_PREDICATE_ALIGN1_ALL2H:
         p = group_all(f, 2);
         reads = group_reads(need, 2);
         break;
      case ELK_PREDICATE_ALIGN1_ANY4H:
         p = group_any(f, 4);
         reads = group_reads(need, 4);
         break;
      case ELK_PREDICATE_ALIGN1_ALL4H:
         p = group_all(f, 4);
         reads = group_reads(need, 4);
         break;
      case ELK_PREDICATE_ALIGN1_ANY8H:
         p = group_any(f, 8);
         reads = group_reads(need, 8);
         break;
      case ELK_PREDICATE_ALIGN1_ALL8H:
         p = group_all(f, 8);
         reads = group_reads(need, 8);
         break;
      case ELK_PREDICATE_ALIGN1_ANY16H:
         p = group_any(f, 16);
         reads = group_reads(need, 16);
         break;
      case ELK_PREDICATE_ALIGN1_ALL16H:
         p = group_all(f, 16);
         reads = group_reads(need, 16);
         break;
      default:
         p = 0;     /* reserved: rejected by the interpreter before */
         break;
      }
   } else {
      switch (in->pred_ctrl) {
      case ELK_PREDICATE_NORMAL:
         p = f;
         break;
      case ELK_PREDICATE_ALIGN16_REPLICATE_X:
      case ELK_PREDICATE_ALIGN16_REPLICATE_Y:
      case ELK_PREDICATE_ALIGN16_REPLICATE_Z:
      case ELK_PREDICATE_ALIGN16_REPLICATE_W: {
         const unsigned comp = in->pred_ctrl - ELK_PREDICATE_ALIGN16_REPLICATE_X;
         reads = 0;
         for (unsigned g = 0; g < 16; g += 4) {
            if ((f >> (g + comp)) & 1)
               p |= (uint16_t)(0xf << g);
            if (need & (0xf << g))
               reads |= (uint16_t)(1u << (g + comp));
         }
         break;
      }
      case ELK_PREDICATE_ALIGN16_ANY4H:
         p = group_any(f, 4);
         reads = group_reads(need, 4);
         break;
      case ELK_PREDICATE_ALIGN16_ALL4H:
         p = group_all(f, 4);
         reads = group_reads(need, 4);
         break;
      default:
         p = 0;
         break;
      }
   }
   if (in->pred_inv)
      p = (uint16_t)~p;

   if (check) {
      if (sub == 1 || both)
         (void)g4_report(t->env, G4_CHECK_F01_USED, t, t->kernel, in->ip, -1,
                         "predication reads f0.1");
      if (reads) {
         if (both) {
            g4_chk_flag_read(t, in, 0, reads);
            g4_chk_flag_read(t, in, 1, reads);
         } else {
            g4_chk_flag_read(t, in, sub, reads);
         }
      }
   }
   return p;
}

/* EMask before PMask in the 16-bit domain (PRM V4 14.1.3 Evaluate). */
static uint16_t
pre_mask(const struct g4_thread *t, const struct g4_insn *in, unsigned flags)
{
   uint16_t m = t->amask & t->imask & t->lmask;
   if (!(flags & G4_EVAL_NO_CMASK))
      m &= t->cmask;
   if (in->nomask)
      m = 0xffff;
   return m;
}

static bool
is_flow_opcode(enum elk_opcode op)
{
   switch (op) {
   case ELK_OPCODE_IF:
   case ELK_OPCODE_IFF:
   case ELK_OPCODE_ELSE:
   case ELK_OPCODE_ENDIF:
   case ELK_OPCODE_DO:
   case ELK_OPCODE_WHILE:
   case ELK_OPCODE_BREAK:
   case ELK_OPCODE_CONTINUE:
   case ELK_OPCODE_HALT:
   case ELK_OPCODE_JMPI:
   case ELK_OPCODE_MSAVE:
   case ELK_OPCODE_MREST:
   case ELK_OPCODE_PUSH:
   case ELK_OPCODE_POP:
      return true;
   default:
      return false;
   }
}

uint16_t
g4_evaluate(struct g4_thread *t, const struct g4_insn *in, unsigned half,
            unsigned flags)
{
   const bool check = !(flags & G4_EVAL_NO_CHECK);
   const uint16_t dom = domain(in, half);
   uint16_t m = pre_mask(t, in, flags);
   if (!(flags & G4_EVAL_NO_PMASK))
      m &= pmask16(t, in, (uint16_t)(m & dom), check);
   /* SecHalf: EMask[7:0] = EMask[15:8]; ExecMask; DestMask. */
   uint16_t r = to_half(in, half, m);
   if (in->access_mode == ELK_ALIGN_16 && !is_flow_opcode(in->opcode)) {
      const unsigned wm = in->dst.writemask & 0xf;
      uint16_t dm = 0;
      for (unsigned c = 0; c < 16; c++) {
         if ((wm >> (c % 4)) & 1)
            dm |= (uint16_t)(1u << c);
      }
      r &= dm;
   }
   return r;
}

uint16_t
g4_pmask(struct g4_thread *t, const struct g4_insn *in, unsigned half,
         bool check)
{
   const uint16_t dom = domain(in, half);
   const uint16_t need = pre_mask(t, in, 0) & dom;
   return to_half(in, half, pmask16(t, in, need, check));
}

void
g4_write_flag(struct g4_thread *t, const struct g4_insn *in, unsigned half,
              uint16_t cond, uint16_t emask)
{
   const unsigned n = in->compression == ELK_COMPRESSION_COMPRESSED
                         ? in->exec_size / 2 : in->exec_size;
   unsigned shift = 0;
   if (in->compression == ELK_COMPRESSION_COMPRESSED)
      shift = half ? 8 : 0;
   else if (in->compression == ELK_COMPRESSION_2NDHALF)
      shift = 8;
   const uint16_t sel = t->env->quirks.flag_write_all
                           ? (uint16_t)exec_bits(n) : emask;
   const unsigned sub = in->flag_subreg & 1;
   const uint16_t msk = (uint16_t)(sel << shift);
   const uint16_t val = (uint16_t)((cond & sel) << shift);
   t->f0[sub] = (uint16_t)((t->f0[sub] & ~msk) | val);
   if (msk)
      g4_chk_flag_write(t, sub, msk);
   if (sub == 1)
      g4_report(t->env, G4_CHECK_F01_USED, t, t->kernel, in->ip, -1,
                "conditional modifier writes f0.1");
}

bool
g4_is_flow(const struct g4_insn *in)
{
   if (is_flow_opcode(in->opcode))
      return true;
   return (in->opcode == ELK_OPCODE_ADD || in->opcode == ELK_OPCODE_MOV) &&
          in->dst.file == ELK_ARCHITECTURE_REGISTER_FILE &&
          (in->dst.nr & 0xf0) == ELK_ARF_IP;
}

/* ------------------------------------------------------------------------
 * Mask stacks (PRM V4 11.3.4.8-11.3.4.9, 14.1.3)
 * ------------------------------------------------------------------------ */

/* Nesting the hardware supports: the 4-bit per-channel counters hold 15,
 * so 16 if levels or 8 loop levels (do pushes two masks) work; one more
 * wraps a counter of a channel disabled since the outermost level.  The
 * depth registers are kept as plain counts (imsd/lmsd; msd0 reads their
 * low 4 bits); a depth beyond 16 is reported as well, so that a deep
 * nest of all-enabled channels is reported although no counter wraps.
 */
#define G4_STACK_LEVELS 16

struct stack_ops {
   bool wrapped;
   bool underflow;
   bool deep;
   int channel;
};

static void
push(struct g4_thread *t, bool loop, uint16_t mask, struct stack_ops *ops)
{
   if (spf(t))
      return;
   uint8_t *ctr = loop ? t->lstack : t->istack;
   uint8_t *depth = loop ? &t->lmsd : &t->imsd;
   if (*depth < 255)
      (*depth)++;
   if (*depth > G4_STACK_LEVELS)
      ops->deep = true;
   for (unsigned ch = 0; ch < 16; ch++) {
      if ((mask >> ch) & 1)
         continue;
      if (ctr[ch] >= 15) {
         ctr[ch] = 0;                  /* 4-bit counter wraps */
         if (!ops->wrapped)
            ops->channel = (int)ch;
         ops->wrapped = true;
      } else {
         ctr[ch]++;
      }
   }
}

static void
pop(struct g4_thread *t, bool loop, unsigned m, struct stack_ops *ops)
{
   if (spf(t) || m == 0)
      return;
   uint8_t *ctr = loop ? t->lstack : t->istack;
   uint8_t *depth = loop ? &t->lmsd : &t->imsd;
   if (m > *depth) {
      ops->underflow = true;
      *depth = (uint8_t)((*depth - m) & 0xf);
   } else {
      *depth = (uint8_t)(*depth - m);
   }
   for (unsigned ch = 0; ch < 16; ch++)
      ctr[ch] = ctr[ch] > m ? (uint8_t)(ctr[ch] - m) : 0;
}

static uint16_t
top(const struct g4_thread *t, bool loop)
{
   const uint8_t *ctr = loop ? t->lstack : t->istack;
   uint16_t m = 0;
   for (unsigned ch = 0; ch < 16; ch++) {
      if (ctr[ch] == 0)
         m |= (uint16_t)(1u << ch);
   }
   return m;
}

static enum g4_status
report_stack(struct g4_thread *t, const struct g4_insn *in,
             const struct stack_ops *ops)
{
   bool stop = false;
   if (ops->wrapped)
      stop |= g4_report(t->env, G4_CHECK_MASKSTACK_WRAP, t, t->kernel, in->ip,
                        ops->channel,
                        "mask stack counter of channel %d wraps (istack depth %u, lstack depth %u)",
                        ops->channel, t->imsd, t->lmsd);
   if (ops->deep)
      stop |= g4_report(t->env, G4_CHECK_MASKSTACK_WRAP, t, t->kernel, in->ip,
                        -1, "mask stack depth beyond %u (istack %u, lstack %u)",
                        G4_STACK_LEVELS, t->imsd, t->lmsd);
   if (ops->underflow)
      stop |= g4_report(t->env, G4_CHECK_MASKSTACK_WRAP, t, t->kernel, in->ip,
                        -1, "mask stack pop below zero");
   return stop ? G4_ERR_CHECK : G4_OK;
}

/* Jump(n): IP = IP + n * 16 from the current instruction (PRM V4 14.1.2;
 * on G45 the unit stays 16 bytes with compaction, elk_eu_compact.c).
 */
static uint32_t
jump_target(const struct g4_insn *in, int count)
{
   const int64_t target = (int64_t)in->ip + (int64_t)count * 16;
   return target < 0 ? UINT32_MAX : (uint32_t)target;
}

/* IStack part of break/cont when the loop is left: pop popcount - 1
 * levels, restore IMask from the next, pop it.
 */
static void
pop_if_levels(struct g4_thread *t, unsigned popcount, struct stack_ops *ops)
{
   if (popcount == 0)
      return;
   pop(t, false, popcount - 1, ops);
   t->imask = top(t, false);
   pop(t, false, 1, ops);
}

/* add/mov with an IP destination (single program flow branches, C2). */
static enum g4_status
exec_ip_alu(struct g4_thread *t, const struct g4_insn *in, uint32_t *next_ip)
{
   if (in->compression == ELK_COMPRESSION_COMPRESSED)
      return g4_unimplemented(t, in, "compressed IP write");
   const uint16_t emask = g4_evaluate(t, in, 0, 0);
   struct g4_vals a, b, r;
   memset(&b, 0, sizeof(b));
   enum g4_status st = g4_fetch_src(t, in, 0, 0, emask, &a);
   if (st == G4_OK && in->num_srcs > 1)
      st = g4_fetch_src(t, in, 1, 0, emask, &b);
   if (st == G4_OK)
      st = g4_exec_alu(t, in, 0, &a, &b, &r);
   if (st != G4_OK)
      return st;
   if (emask & 1) {
      bool is_f;
      double f;
      int64_t i;
      g4_dst_value(in, &r, 0, &is_f, &f, &i);
      *next_ip = is_f ? (uint32_t)f : (uint32_t)i;
   }
   return G4_OK;
}

enum g4_status
g4_exec_flow(struct g4_thread *t, const struct g4_insn *in, uint32_t *next_ip)
{
   struct stack_ops ops = { false, false, false, -1 };

   if (!is_flow_opcode(in->opcode))
      return exec_ip_alu(t, in, next_ip);

   if (in->compression == ELK_COMPRESSION_COMPRESSED &&
       g4_report(t->env, G4_CHECK_COMPR_RULE, t, t->kernel, in->ip, -1,
                 "compressed flow-control instruction"))
      return G4_ERR_CHECK;

   switch (in->opcode) {
   case ELK_OPCODE_IF: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      push(t, false, t->imask, &ops);
      t->imask = e;
      if (e == 0)
         *next_ip = jump_target(in, in->jump_count);
      break;
   }
   case ELK_OPCODE_IFF: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      if (e != 0) {
         push(t, false, t->imask, &ops);
         t->imask = e;
      } else {
         *next_ip = jump_target(in, in->jump_count);
      }
      break;
   }
   case ELK_OPCODE_ELSE: {
      t->imask = (uint16_t)(~t->imask & top(t, false));
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      if (e == 0) {
         t->imask = top(t, false);
         pop(t, false, in->pop_count, &ops);
         *next_ip = jump_target(in, in->jump_count);
      }
      break;
   }
   case ELK_OPCODE_ENDIF:
      t->imask = top(t, false);
      pop(t, false, in->pop_count, &ops);
      break;
   case ELK_OPCODE_DO: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      push(t, true, t->lmask, &ops);
      push(t, true, t->cmask, &ops);
      t->lmask = e;
      t->cmask = e;
      break;
   }
   case ELK_OPCODE_WHILE: {
      const uint16_t e = g4_evaluate(t, in, 0, G4_EVAL_NO_CMASK);
      if (e != 0) {
         t->cmask = e;
         t->lmask = e;
         *next_ip = jump_target(in, in->jump_count);
      } else {
         t->cmask = top(t, true);
         pop(t, true, 1, &ops);
         t->lmask = top(t, true);
         pop(t, true, 1, &ops);
      }
      break;
   }
   case ELK_OPCODE_BREAK: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      t->lmask &= (uint16_t)~e;
      t->cmask &= (uint16_t)~e;
      if ((t->lmask & t->amask) == 0) {
         t->cmask = top(t, true);
         pop(t, true, 1, &ops);
         t->lmask = top(t, true);
         pop(t, true, 1, &ops);
         pop_if_levels(t, in->pop_count, &ops);
         *next_ip = jump_target(in, in->jump_count);
      }
      break;
   }
   case ELK_OPCODE_CONTINUE: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      t->cmask &= (uint16_t)~e;
      if ((t->cmask & t->amask) == 0) {
         pop_if_levels(t, in->pop_count, &ops);
         *next_ip = jump_target(in, in->jump_count);
      }
      break;
   }
   case ELK_OPCODE_HALT: {
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      t->amask &= (uint16_t)~e;
      if (e)
         t->halted = true;
      if (t->amask == 0)
         *next_ip = jump_target(in, in->jump_count);
      break;
   }
   case ELK_OPCODE_JMPI: {
      /* Jump(index + 1) when the first channel of WrEn is set; index is
       * the low 16 bits of src1, signed (PRM V4 14.2.20).
       */
      const uint16_t e = g4_evaluate(t, in, 0, 0);
      if (e & 1) {
         struct g4_vals v;
         const enum g4_status st = g4_fetch_src(t, in, 1, 0, 1, &v);
         if (st != G4_OK)
            return st;
         const int index = (int16_t)(uint16_t)(v.is_float ? v.raw[0] : (uint32_t)v.i[0]);
         *next_ip = jump_target(in, index + 1);
      }
      break;
   }
   default:
      return g4_unimplemented(t, in, "msave/mrest/push/pop");
   }
   return report_stack(t, in, &ops);
}
