/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Tier-0 static checks over a
 * decoded kernel, the independent mask-stack depth scan and "g4sim lint"
 * (design docs/design/eu-simulator.md sections 4 and 5.2).
 *
 * Works on struct g4_kernel alone (no execution): the instruction fields
 * of struct g4_insn, plus the raw program bytes for ELK_VALIDATE and the
 * re-implementation of the driver's scan.
 *
 * Control flow as elk emits it on G45 (elk_eu_emit.c, jump counts in
 * 16-byte units relative to the instruction, design 3.5):
 *
 *   if     push I; both successors one if level deeper (the jump lands on
 *          the else, which runs in the pushed state)
 *   iff    (an if without else on Gen4) fall through pushed, jump (past the
 *          endif) not pushed
 *   else   fall through; jump past the endif popping pop_count
 *   endif  pop pop_count
 *   do     push L twice (one loop level = two stack entries)
 *   while  jump back (to the instruction after the do) at the same depth,
 *          fall through one loop level up
 *   break  jump past the while: one loop level up, pop_count if levels
 *   cont   jump to the while, pop_count if levels
 *   halt   jump, no stack change
 *   jmpi   relative to the next instruction; register targets end the path
 *   add/mov ip (single program flow, design 10.2 C2): add ip, ip, imm is a
 *          byte offset from the add itself
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "compiler/elk/elk_disasm_info.h"
#include "compiler/elk/elk_eu.h"
#include "util/ralloc.h"
#include "g4sim_p2.h"

#define MAX_IF_LEVELS 16    /* 16 if stack entries */
#define MAX_LOOP_LEVELS 8   /* 16 loop stack entries, two per do */
#define DEPTH_CAP 64        /* the scan stops growing a depth here */

/* ------------------------------------------------------------------------
 * Instruction helpers
 * ------------------------------------------------------------------------ */

static const struct g4_insn *
insn_at(const struct g4_kernel *k, uint32_t ip)
{
   if (ip >= k->size || (ip & 7))
      return NULL;
   if (k->ip_to_index != NULL) {
      const int32_t i = k->ip_to_index[ip / 8];
      return i >= 0 && (unsigned)i < k->num_insns ? &k->insns[i] : NULL;
   }
   for (unsigned i = 0; i < k->num_insns; i++) {
      if (k->insns[i].ip == ip)
         return &k->insns[i];
   }
   return NULL;
}

static unsigned
insn_index(const struct g4_kernel *k, const struct g4_insn *in)
{
   return (unsigned)(in - k->insns);
}

static bool
dst_is_ip(const struct g4_insn *in)
{
   return in->dst.file == ELK_ARCHITECTURE_REGISTER_FILE &&
          (in->dst.nr & 0xf0) == ELK_ARF_IP;
}

static bool
is_eot_send(const struct g4_insn *in)
{
   return (in->opcode == ELK_OPCODE_SEND || in->opcode == ELK_OPCODE_SENDC) &&
          in->eot;
}

static bool
is_send(const struct g4_insn *in)
{
   return in->opcode == ELK_OPCODE_SEND || in->opcode == ELK_OPCODE_SENDC;
}

static bool
is_flow(const struct g4_insn *in)
{
   switch (in->opcode) {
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
      return true;
   case ELK_OPCODE_ADD:
   case ELK_OPCODE_MOV:
      return dst_is_ip(in);
   default:
      return false;
   }
}

static bool
predicated(const struct g4_insn *in)
{
   return in->pred_ctrl != ELK_PREDICATE_NONE;
}

/* Jump target of a flow instruction, or false if it has none or it cannot
 * be computed statically.
 */
static bool
jump_target(const struct g4_insn *in, uint32_t *target)
{
   int64_t t;
   switch (in->opcode) {
   case ELK_OPCODE_IF:
   case ELK_OPCODE_IFF:
   case ELK_OPCODE_ELSE:
   case ELK_OPCODE_WHILE:
   case ELK_OPCODE_BREAK:
   case ELK_OPCODE_CONTINUE:
   case ELK_OPCODE_HALT:
      t = (int64_t)in->ip + (int64_t)in->jump_count * 16;
      break;
   case ELK_OPCODE_JMPI:
      if (in->src[1].file != ELK_IMMEDIATE_VALUE)
         return false;
      t = (int64_t)in->ip + 16 + (int64_t)in->jump_count * 16;
      break;
   case ELK_OPCODE_ADD:
      if (!dst_is_ip(in) || in->src[1].file != ELK_IMMEDIATE_VALUE)
         return false;
      t = (int64_t)in->ip + (int32_t)in->src[1].imm;
      break;
   default:
      return false;
   }
   if (t < 0 || t > UINT32_MAX)
      t = UINT32_MAX;
   *target = (uint32_t)t;
   return true;
}

static bool
is_scalar_region(const struct g4_operand *o)
{
   return o->vstride == 0 && o->width == 1 && o->hstride == 0;
}

/* A whole-register copy of r0 into an MRF: "mov(8) mN<1>UD g0<8,8,1>UD"
 * (the header idiom of design 5.2).
 */
static bool
is_r0copy_mov(const struct g4_insn *in)
{
   const struct g4_operand *s = &in->src[0];
   return in->opcode == ELK_OPCODE_MOV && in->access_mode == ELK_ALIGN_1 &&
          in->dst.file == ELK_MESSAGE_REGISTER_FILE && in->dst.subnr == 0 &&
          !in->dst.indirect && in->exec_size == 8 &&
          in->compression != ELK_COMPRESSION_COMPRESSED &&
          !predicated(in) && !in->saturate &&
          elk_reg_type_to_size(in->dst.type) == 4 &&
          s->file == ELK_GENERAL_REGISTER_FILE && s->nr == 0 &&
          s->subnr == 0 && !s->indirect && !s->negate && !s->abs &&
          elk_reg_type_to_size(s->type) == 4 && s->vstride == 8 &&
          s->width == 8 && s->hstride == 1;
}

/* MRF bytes the destination of in writes (all its channels): up to four
 * (register, byte mask) pairs.  Returns the number of pairs.
 */
static unsigned
mrf_dst_bytes(const struct g4_insn *in, unsigned nr[4], uint32_t bytes[4])
{
   unsigned n = 0;
   if (in->dst.file != ELK_MESSAGE_REGISTER_FILE || in->dst.indirect)
      return 0;
   const unsigned size = elk_reg_type_to_size(in->dst.type);
   if (size == 0)
      return 0;

#define ADD_BYTES(reg, mask)                                     \
   do {                                                          \
      unsigned _r = (reg);                                       \
      unsigned _i;                                               \
      for (_i = 0; _i < n && nr[_i] != _r; _i++)                 \
         ;                                                       \
      if (_i == n && n < 4) {                                    \
         nr[n] = _r;                                             \
         bytes[n++] = 0;                                         \
      }                                                          \
      if (_i < 4)                                                \
         bytes[_i] |= (mask);                                    \
   } while (0)

   if (in->access_mode == ELK_ALIGN_16) {
      for (unsigned c = 0; c < in->exec_size; c++) {
         if (!(in->dst.writemask & (1u << (c & 3))))
            continue;
         const unsigned off = in->dst.subnr + c * size;
         const uint32_t m = (size >= 4 ? 0xfu : (1u << size) - 1) << (off & 31);
         ADD_BYTES(in->dst.nr + off / 32, m);
      }
      return n;
   }

   const bool compressed = in->compression == ELK_COMPRESSION_COMPRESSED &&
                           in->exec_size > 8;
   const unsigned halves = compressed ? 2 : 1;
   const unsigned per_half = in->exec_size / halves;
   const unsigned hs = in->dst.hstride ? in->dst.hstride : 1;
   for (unsigned h = 0; h < halves; h++) {
      const unsigned base = h == 0 ? in->dst.nr
                            : in->dst.nr + (in->dst.compr4 ? 4 : 1);
      for (unsigned c = 0; c < per_half; c++) {
         const unsigned off = in->dst.subnr + c * hs * size;
         const uint32_t m = (size >= 4 ? 0xfu : (1u << size) - 1) << (off & 31);
         ADD_BYTES(base + off / 32, m);
      }
   }
   return n;
#undef ADD_BYTES
}

/* Payload registers a SEND reads: mlen, or two for a 16-channel math
 * message with the 8-channel descriptor length (g4sim_p2.h).
 */
static unsigned
send_regs(const struct g4_insn *in)
{
   unsigned n = in->mlen;
   if (in->sfid == ELK_SFID_MATH &&
       g4_math_is_16ch(G4_MATH_FN(in->send_desc), in->exec_size) && n < 2)
      n = 2;
   return n;
}

/* MRF registers the implied move of a send writes: m(n) and, for a
 * compressed send (elk's SIMD16 single-operand math on G45, executed as in
 * g4sim_exec.c), m(n+1) by the compression rule.  Before this, the lint
 * reported MRF_UNINIT for m(n+1) of every such math send (hardware probes
 * hw-idiv-lowered, hw-pow-lowered, SIMD16).
 */
static unsigned
implied_move_regs(const struct g4_insn *in)
{
   return in->compression == ELK_COMPRESSION_COMPRESSED ? 2 : 1;
}

/* ------------------------------------------------------------------------
 * Mask-stack depth scan
 * ------------------------------------------------------------------------ */

struct depth_state {
   int ifd, loopd;
};

struct depth_scan {
   const struct g4_kernel *k;
   struct g4_env *env;          /* NULL: no reports */
   struct depth_state *seen;    /* per insn, ifd -1 = not visited */
   unsigned *work;
   unsigned nwork, cap;
   unsigned max_if, max_loop;
   bool wrap_if_reported, wrap_loop_reported, pop_reported;
   bool leave_reported, eot_reached;
};

static void
depth_visit(struct depth_scan *s, uint32_t ip, struct depth_state st,
            uint32_t from_ip)
{
   const struct g4_insn *in = insn_at(s->k, ip);
   if (in == NULL) {
      if (s->env != NULL && !s->leave_reported) {
         s->leave_reported = true;
         g4_report(s->env, G4_CHECK_NO_EOT, NULL, s->k, from_ip, -1,
                   "control reaches ip=0x%x, %s", ip,
                   ip >= s->k->size ? "past the end of the kernel"
                                    : "not an instruction boundary");
      }
      return;
   }
   if (st.ifd < 0) {
      if (s->env != NULL && !s->pop_reported) {
         s->pop_reported = true;
         g4_report(s->env, G4_CHECK_MASKSTACK_WRAP, NULL, s->k, from_ip, -1,
                   "if stack popped below zero");
      }
      st.ifd = 0;
   }
   if (st.loopd < 0) {
      if (s->env != NULL && !s->pop_reported) {
         s->pop_reported = true;
         g4_report(s->env, G4_CHECK_MASKSTACK_WRAP, NULL, s->k, from_ip, -1,
                   "loop stack popped below zero");
      }
      st.loopd = 0;
   }
   if (st.ifd > DEPTH_CAP)
      st.ifd = DEPTH_CAP;
   if (st.loopd > DEPTH_CAP)
      st.loopd = DEPTH_CAP;

   const unsigned i = insn_index(s->k, in);
   struct depth_state *old = &s->seen[i];
   if (old->ifd >= 0 && st.ifd <= old->ifd && st.loopd <= old->loopd)
      return;
   if (old->ifd >= 0) {
      st.ifd = MAX2(st.ifd, old->ifd);
      st.loopd = MAX2(st.loopd, old->loopd);
   }
   *old = st;
   if (s->nwork < s->cap)
      s->work[s->nwork++] = i;
}

static void
depth_step(struct depth_scan *s, unsigned i)
{
   const struct g4_insn *in = &s->k->insns[i];
   const struct depth_state st = s->seen[i];
   const uint32_t next = in->ip + in->length;
   uint32_t target = 0;
   const bool has_target = jump_target(in, &target);
   struct depth_state fall = st, jump = st;
   bool do_fall = true, do_jump = has_target;

   switch (in->opcode) {
   case ELK_OPCODE_IF:
      fall.ifd++;
      jump.ifd++;
      break;
   case ELK_OPCODE_IFF:
      fall.ifd++;
      break;
   case ELK_OPCODE_ELSE:
      jump.ifd -= in->pop_count;
      break;
   case ELK_OPCODE_ENDIF:
      fall.ifd -= in->pop_count;
      break;
   case ELK_OPCODE_DO:
      fall.loopd++;
      break;
   case ELK_OPCODE_WHILE:
      fall.loopd--;
      break;
   case ELK_OPCODE_BREAK:
      jump.loopd--;
      jump.ifd -= in->pop_count;
      break;
   case ELK_OPCODE_CONTINUE:
      jump.ifd -= in->pop_count;
      break;
   case ELK_OPCODE_HALT:
      break;
   case ELK_OPCODE_JMPI:
      do_fall = predicated(in);
      break;
   case ELK_OPCODE_ADD:
   case ELK_OPCODE_MOV:
      if (dst_is_ip(in))
         do_fall = predicated(in);
      break;
   case ELK_OPCODE_ILLEGAL:
      do_fall = false;
      if (s->env != NULL && !s->leave_reported) {
         s->leave_reported = true;
         g4_report(s->env, G4_CHECK_NO_EOT, NULL, s->k, in->ip, -1,
                   "illegal instruction reachable");
      }
      break;
   default:
      if (is_eot_send(in)) {
         s->eot_reached = true;
         do_fall = false;
      }
      break;
   }

   /* New maxima and the static MASKSTACK_WRAP. */
   const struct depth_state *cand[2] = { do_fall ? &fall : NULL,
                                         do_jump ? &jump : NULL };
   for (unsigned c = 0; c < 2; c++) {
      if (cand[c] == NULL)
         continue;
      if (cand[c]->ifd > (int)s->max_if)
         s->max_if = (unsigned)cand[c]->ifd;
      if (cand[c]->loopd > (int)s->max_loop)
         s->max_loop = (unsigned)cand[c]->loopd;
      if (s->env != NULL && cand[c]->ifd > MAX_IF_LEVELS &&
          !s->wrap_if_reported) {
         s->wrap_if_reported = true;
         g4_report(s->env, G4_CHECK_MASKSTACK_WRAP, NULL, s->k, in->ip, -1,
                   "if nesting reaches %d levels (the if stack holds %d)",
                   cand[c]->ifd, MAX_IF_LEVELS);
      }
      if (s->env != NULL && cand[c]->loopd > MAX_LOOP_LEVELS &&
          !s->wrap_loop_reported) {
         s->wrap_loop_reported = true;
         g4_report(s->env, G4_CHECK_MASKSTACK_WRAP, NULL, s->k, in->ip, -1,
                   "loop nesting reaches %d levels (%d entries; the loop stack holds %d)",
                   cand[c]->loopd, 2 * cand[c]->loopd, 2 * MAX_LOOP_LEVELS);
      }
   }

   if (do_jump)
      depth_visit(s, target, jump, in->ip);
   if (do_fall)
      depth_visit(s, next, fall, in->ip);
}

static enum g4_status
depth_scan_run(const struct g4_kernel *k, struct g4_env *env,
               const uint32_t *entries, unsigned nentries, unsigned *max_if,
               unsigned *max_loop, bool *eot_reached)
{
   struct depth_scan s;
   memset(&s, 0, sizeof(s));
   s.k = k;
   s.env = env;
   if (k->num_insns == 0) {
      *max_if = *max_loop = 0;
      if (eot_reached != NULL)
         *eot_reached = false;
      return G4_OK;
   }
   s.seen = malloc(sizeof(*s.seen) * k->num_insns);
   /* Each instruction enters the work list at most once per increase of a
    * depth, and depths are capped.
    */
   const size_t cap = (size_t)k->num_insns * (2 * DEPTH_CAP + 2) + 4;
   s.cap = (unsigned)cap;
   s.work = malloc(sizeof(*s.work) * cap);
   if (s.seen == NULL || s.work == NULL) {
      free(s.seen);
      free(s.work);
      return G4_ERR_NOMEM;
   }
   for (unsigned i = 0; i < k->num_insns; i++)
      s.seen[i] = (struct depth_state){ -1, -1 };

   for (unsigned e = 0; e < nentries; e++)
      depth_visit(&s, entries[e], (struct depth_state){ 0, 0 }, entries[e]);
   while (s.nwork > 0)
      depth_step(&s, s.work[--s.nwork]);

   *max_if = s.max_if;
   *max_loop = s.max_loop;
   if (eot_reached != NULL)
      *eot_reached = s.eot_reached;
   free(s.seen);
   free(s.work);
   return G4_OK;
}

enum g4_status
g4_lint_depth_scan(const struct g4_kernel *k, uint32_t entry,
                   unsigned *max_if_depth, unsigned *max_loop_depth)
{
   return depth_scan_run(k, NULL, &entry, 1, max_if_depth, max_loop_depth,
                         NULL);
}

/* The driver's scan (g4vk_shader.c mask_stack_overflow), re-implemented on
 * the raw bytes: a linear walk, 8 bytes for CmptCtrl (bit 29) and 16
 * otherwise, counting if/iff against endif and do against while.
 */
static void
driver_scan(const struct g4_kernel *k, int *max_ifs, int *max_loops)
{
   int ifs = 0, loops = 0;
   *max_ifs = *max_loops = 0;
   for (uint32_t off = 0; off + 8 <= k->size;) {
      uint32_t w;
      memcpy(&w, k->code + off, sizeof(w));
      switch (w & 0x7f) {
      case 34: /* if */
      case 35: /* iff */
         ifs++;
         *max_ifs = MAX2(*max_ifs, ifs);
         break;
      case 37: /* endif */
         ifs--;
         break;
      case 38: /* do */
         loops++;
         *max_loops = MAX2(*max_loops, loops);
         break;
      case 39: /* while */
         loops--;
         break;
      default:
         break;
      }
      off += (w & (1u << 29)) ? 8 : 16;
   }
}

/* ------------------------------------------------------------------------
 * Per-instruction checks
 * ------------------------------------------------------------------------ */

static bool
type_is_dword_int(enum elk_reg_type t)
{
   return t == ELK_REGISTER_TYPE_D || t == ELK_REGISTER_TYPE_UD;
}

static bool
uses_f01(const struct g4_insn *in)
{
   if (in->flag_subreg == 1 &&
       (predicated(in) || (!is_send(in) && in->cmod != ELK_CONDITIONAL_NONE)))
      return true;
   const struct g4_operand *ops[3] = { &in->dst, &in->src[0], &in->src[1] };
   for (unsigned i = 0; i < 3; i++) {
      if (i > 0 && i > in->num_srcs)
         break;
      const struct g4_operand *o = ops[i];
      if (o->file == ELK_ARCHITECTURE_REGISTER_FILE &&
          (o->nr & 0xf0) == ELK_ARF_FLAG && ((o->nr & 0xf) != 0 || o->subnr >= 2))
         return true;
   }
   return false;
}

static void
lint_insn(const struct g4_kernel *k, struct g4_env *env,
          const struct g4_insn *in)
{
   char buf[200];

   /* GRF_RANGE */
   if (k->grf_count != 0) {
      const bool compr = in->compression == ELK_COMPRESSION_COMPRESSED &&
                         in->exec_size > 8;
      unsigned worst = 0;
      bool any = false;
      if (in->dst.file == ELK_GENERAL_REGISTER_FILE && !in->dst.indirect) {
         worst = MAX2(worst, in->dst.nr + (compr ? 1u : 0u));
         any = true;
      }
      for (unsigned s = 0; s < in->num_srcs && s < 2; s++) {
         const struct g4_operand *o = &in->src[s];
         if (o->file == ELK_GENERAL_REGISTER_FILE && !o->indirect) {
            worst = MAX2(worst, o->nr + (compr && !is_scalar_region(o) ? 1u : 0u));
            any = true;
         }
      }
      if (is_send(in) && in->rlen > 0 &&
          in->dst.file == ELK_GENERAL_REGISTER_FILE) {
         worst = MAX2(worst, in->dst.nr + in->rlen - 1);
         any = true;
      }
      if (any && worst >= k->grf_count)
         g4_report(env, G4_CHECK_GRF_RANGE, NULL, k, in->ip, -1,
                   "g%u used, the unit state grants %u GRF registers", worst,
                   k->grf_count);
   }

   /* COMPR_RULE (PRM V4 11.5.3). */
   if (in->compression == ELK_COMPRESSION_COMPRESSED) {
      const char *why = NULL;
      if (in->access_mode == ELK_ALIGN_16)
         why = "align16";
      else if (in->opcode == ELK_OPCODE_JMPI || in->opcode == ELK_OPCODE_DO ||
               in->opcode == ELK_OPCODE_WHILE || is_flow(in))
         why = "flow-control instruction";
      else if (is_send(in) &&
               !(in->sfid == ELK_SFID_MATH &&
                 g4_math_is_16ch(G4_MATH_FN(in->send_desc), in->exec_size)))
         why = "send (other than a 16-channel math message)";
      else if (in->dst.file == ELK_GENERAL_REGISTER_FILE && !in->dst.indirect &&
               (in->dst.nr & 1))
         why = "odd destination register";
      else {
         for (unsigned s = 0; s < in->num_srcs && s < 2; s++) {
            const struct g4_operand *o = &in->src[s];
            if (o->file == ELK_GENERAL_REGISTER_FILE && !o->indirect &&
                !is_scalar_region(o) && (o->nr & 1)) {
               why = "odd source register";
               break;
            }
         }
      }
      if (why != NULL)
         g4_report(env, G4_CHECK_COMPR_RULE, NULL, k, in->ip, -1,
                   "compressed instruction: %s", why);
   }

   if (uses_f01(in))
      g4_report(env, G4_CHECK_F01_USED, NULL, k, in->ip, -1,
                "f0.1 used (FlagSubRegNum = 1)");

   if (in->opcode == ELK_OPCODE_MUL && in->num_srcs >= 2 &&
       type_is_dword_int(in->src[0].type) && type_is_dword_int(in->src[1].type) &&
       !(in->dst.file == ELK_ARCHITECTURE_REGISTER_FILE &&
         (in->dst.nr & 0xf0) == ELK_ARF_ACCUMULATOR))
      g4_report(env, G4_CHECK_MUL_DD_DST, NULL, k, in->ip, -1,
                "mul of two dword integers into %s",
                g4_operand_is_null(&in->dst) ? "null" : "a register");

   if (is_send(in)) {
      if ((unsigned)in->send_mrf + in->mlen > G4_NUM_MRF)
         g4_report(env, G4_CHECK_MRF_WRAP, NULL, k, in->ip, -1,
                   "payload m%u..m%u extends past m15", in->send_mrf,
                   in->send_mrf + in->mlen - 1);
      if (g4_send_desc_problem(in->sfid, in->send_desc, in->mlen, in->rlen,
                               in->exec_size, buf, sizeof(buf)))
         g4_report(env, G4_CHECK_SEND_DESC, NULL, k, in->ip, -1, "%s", buf);
      if (g4_send_eot_problem(in->sfid, in->eot, g4_operand_is_null(&in->dst),
                              in->rlen, buf, sizeof(buf)))
         g4_report(env, G4_CHECK_SEND_EOT_DST, NULL, k, in->ip, -1, "%s", buf);
   }
}

/* ELK_VALIDATE: elk_validate_instruction() per instruction (on the
 * uncompacted form), with elk's message in the report.
 */
static void
lint_elk_validate(const struct g4_kernel *k, struct g4_env *env)
{
   for (unsigned i = 0; i < k->num_insns; i++) {
      const struct g4_insn *in = &k->insns[i];
      if (elk_validate_instruction(k->isa, &in->raw, 0, 16, NULL))
         continue;
      /* Again with a disassembly context, to obtain the message. */
      char msg[240] = "";
      struct elk_disasm_info *d = elk_disasm_initialize(k->isa, NULL);
      if (d != NULL) {
         elk_disasm_new_inst_group(d, 0);
         elk_disasm_new_inst_group(d, 16);
         elk_validate_instruction(k->isa, &in->raw, 0, 16, d);
         brw_foreach_list_typed(struct inst_group, g, link, &d->group_list) {
            if (g->error != NULL) {
               size_t o = 0;
               for (const char *p = g->error; *p && o + 1 < sizeof(msg); p++) {
                  if (*p == '\t' || *p == '\n') {
                     if (o > 0 && msg[o - 1] != ' ')
                        msg[o++] = ' ';
                     continue;
                  }
                  msg[o++] = *p;
               }
               msg[o] = '\0';
               break;
            }
         }
         ralloc_free(d);
      }
      g4_report(env, G4_CHECK_ELK_VALIDATE, NULL, k, in->ip, -1, "%s",
                msg[0] ? msg : "elk_validate_instruction() failed");
   }
}

/* ------------------------------------------------------------------------
 * Straight-line MRF scan within basic blocks (MRF_CLOBBER, MRF_UNINIT)
 * ------------------------------------------------------------------------ */

struct mrf_scan {
   uint32_t pending_ip[G4_NUM_MRF][32];
   uint32_t r0copy[G4_NUM_MRF];
   uint32_t written_in_block[G4_NUM_MRF];
   bool entry_block;
};

static void
mrf_scan_reset(struct mrf_scan *s, bool entry_block)
{
   for (unsigned r = 0; r < G4_NUM_MRF; r++) {
      for (unsigned b = 0; b < 32; b++)
         s->pending_ip[r][b] = G4_MRF_NO_WRITER;
      s->r0copy[r] = 0;
      s->written_in_block[r] = 0;
   }
   s->entry_block = entry_block;
}

static void
mrf_scan_write(const struct g4_kernel *k, struct g4_env *env,
               struct mrf_scan *s, const struct g4_insn *in, unsigned nr,
               uint32_t bytes, bool r0copy, bool exempt)
{
   if (nr >= G4_NUM_MRF)
      return;
   if (!exempt && !predicated(in)) {
      uint32_t clobbered = 0, earlier = G4_MRF_NO_WRITER;
      for (unsigned b = 0; b < 32; b++) {
         if (!(bytes & (1u << b)) || (s->r0copy[nr] & (1u << b)))
            continue;
         const uint32_t p = s->pending_ip[nr][b];
         if (p != G4_MRF_NO_WRITER && p != in->ip) {
            clobbered |= 1u << b;
            if (earlier == G4_MRF_NO_WRITER)
               earlier = p;
         }
      }
      if (clobbered)
         g4_report(env, G4_CHECK_MRF_CLOBBER, NULL, k, in->ip, -1,
                   "m%u bytes 0x%08x written at ip=0x%x are overwritten before a SEND consumed them",
                   nr, clobbered, earlier);
   }
   for (unsigned b = 0; b < 32; b++) {
      if (bytes & (1u << b))
         s->pending_ip[nr][b] = in->ip;
   }
   if (r0copy)
      s->r0copy[nr] |= bytes;
   else
      s->r0copy[nr] &= ~bytes;
   s->written_in_block[nr] |= bytes;
}

static void
lint_mrf(const struct g4_kernel *k, struct g4_env *env,
         const uint32_t *entries, unsigned nentries)
{
   bool *leader = calloc(k->num_insns ? k->num_insns : 1, sizeof(bool));
   bool *entry = calloc(k->num_insns ? k->num_insns : 1, sizeof(bool));
   struct mrf_scan *s = malloc(sizeof(*s));
   if (leader == NULL || entry == NULL || s == NULL)
      goto out;

   /* MRF registers written anywhere (by an instruction or an implied
    * move): outside an entry block, MRF_UNINIT is reported only for
    * registers no instruction of the kernel writes.
    */
   uint32_t written_anywhere[G4_NUM_MRF] = { 0 };
   for (unsigned i = 0; i < k->num_insns; i++) {
      const struct g4_insn *in = &k->insns[i];
      unsigned nr[4];
      uint32_t bytes[4];
      const unsigned n = mrf_dst_bytes(in, nr, bytes);
      for (unsigned j = 0; j < n; j++) {
         if (nr[j] < G4_NUM_MRF)
            written_anywhere[nr[j]] |= bytes[j];
      }
      if (is_send(in) && !g4_operand_is_null(&in->src[0])) {
         for (unsigned j = 0; j < implied_move_regs(in); j++) {
            if (in->send_mrf + j < G4_NUM_MRF)
               written_anywhere[in->send_mrf + j] = 0xffffffffu;
         }
      }

      if (is_flow(in) || is_eot_send(in)) {
         if (i + 1 < k->num_insns)
            leader[i + 1] = true;
         uint32_t target;
         if (jump_target(in, &target)) {
            const struct g4_insn *t = insn_at(k, target);
            if (t != NULL)
               leader[insn_index(k, t)] = true;
         }
      }
   }
   for (unsigned e = 0; e < nentries; e++) {
      const struct g4_insn *t = insn_at(k, entries[e]);
      if (t != NULL) {
         leader[insn_index(k, t)] = true;
         entry[insn_index(k, t)] = true;
      }
   }

   mrf_scan_reset(s, true);
   for (unsigned i = 0; i < k->num_insns; i++) {
      const struct g4_insn *in = &k->insns[i];
      if (leader[i])
         mrf_scan_reset(s, entry[i]);

      if (is_send(in)) {
         /* The implied move: exempt from MRF_CLOBBER (design 5.2). */
         if (!g4_operand_is_null(&in->src[0])) {
            for (unsigned j = 0; j < implied_move_regs(in); j++) {
               if (in->send_mrf + j < G4_NUM_MRF)
                  mrf_scan_write(k, env, s, in, in->send_mrf + j, 0xffffffffu,
                                 j == 0 &&
                                    in->src[0].file == ELK_GENERAL_REGISTER_FILE &&
                                    in->src[0].nr == 0 && in->src[0].subnr == 0 &&
                                    !is_scalar_region(&in->src[0]),
                                 true);
            }
         }
         const unsigned nregs = send_regs(in);
         unsigned bad = 0, first_bad = 0;
         for (unsigned j = 0; j < nregs; j++) {
            const unsigned r = in->send_mrf + j;
            if (r >= G4_NUM_MRF)
               break;
            const bool unwritten = s->entry_block ? s->written_in_block[r] == 0
                                                  : written_anywhere[r] == 0;
            if (unwritten && bad++ == 0)
               first_bad = r;
            for (unsigned b = 0; b < 32; b++)
               s->pending_ip[r][b] = G4_MRF_NO_WRITER;
         }
         if (bad)
            g4_report(env, G4_CHECK_MRF_UNINIT, NULL, k, in->ip, -1,
                      "SFID %u message reads m%u, which nothing writes before it%s (%u register(s))",
                      in->sfid, first_bad,
                      s->entry_block ? " since dispatch" : " in the kernel",
                      bad);
         continue;
      }

      unsigned nr[4];
      uint32_t bytes[4];
      const unsigned n = mrf_dst_bytes(in, nr, bytes);
      for (unsigned j = 0; j < n; j++)
         mrf_scan_write(k, env, s, in, nr[j], bytes[j], is_r0copy_mov(in),
                        false);
   }

out:
   free(leader);
   free(entry);
   free(s);
}

/* ------------------------------------------------------------------------
 * g4_lint_kernel
 * ------------------------------------------------------------------------ */

enum g4_status
g4_lint_kernel(const struct g4_kernel *k, struct g4_env *env,
               const struct g4_lint_options *opt)
{
   uint32_t entries[2] = { 0, 0 };
   unsigned nentries = 1;
   if (opt != NULL && opt->num_entries > 0) {
      nentries = MIN2(opt->num_entries, 2u);
      memcpy(entries, opt->entry, nentries * sizeof(entries[0]));
   }

   if (opt != NULL && opt->elk_validate && k->isa != NULL)
      lint_elk_validate(k, env);

   for (unsigned i = 0; i < k->num_insns; i++)
      lint_insn(k, env, &k->insns[i]);

   unsigned max_if = 0, max_loop = 0;
   bool eot = false;
   const enum g4_status st =
      depth_scan_run(k, env, entries, nentries, &max_if, &max_loop, &eot);
   if (st != G4_OK)
      return st;
   if (!eot && k->num_insns > 0)
      g4_report(env, G4_CHECK_NO_EOT, NULL, k, UINT32_MAX, -1,
                "no EOT send is reachable from the entry point(s)");

   if (opt != NULL && opt->driver_scan && k->code != NULL) {
      int d_if, d_loop;
      driver_scan(k, &d_if, &d_loop);
      const bool d_refuse = d_if > MAX_IF_LEVELS || d_loop > MAX_LOOP_LEVELS;
      const bool s_refuse = max_if > MAX_IF_LEVELS || max_loop > MAX_LOOP_LEVELS;
      if ((unsigned)d_if != max_if || (unsigned)d_loop != max_loop ||
          d_refuse != s_refuse)
         g4_report(env, G4_CHECK_DRIVER_SCAN_MISMATCH, NULL, k, UINT32_MAX, -1,
                   "driver scan: if depth %d, loop depth %d (%s); independent scan: if depth %u, loop depth %u (%s)",
                   d_if, d_loop, d_refuse ? "refused" : "accepted", max_if,
                   max_loop, s_refuse ? "refused" : "accepted");
   }

   lint_mrf(k, env, entries, nentries);
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * g4sim lint
 * ------------------------------------------------------------------------ */

#define LINT_MAX_EVENTS 256

struct lint_args {
   struct g4_env env;
   bool validate, driver_scan;
   const char *elk_asm;
   int errors, warnings;
   /* Events of the current file, for the expectations of a .g4t. */
   struct { enum g4_check id; uint32_t ip; } ev[LINT_MAX_EVENTS];
   unsigned nev;
};

static void
lint_sink(struct g4_env *env, const struct g4_report_event *ev)
{
   struct lint_args *a = env->user;
   if (a->nev < LINT_MAX_EVENTS) {
      a->ev[a->nev].id = ev->id;
      a->ev[a->nev].ip = ev->ip;
      a->nev++;
   }
   g4_report_to_stderr(env, ev);
}

static void
count_events(struct lint_args *a)
{
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++) {
      const struct g4_check_desc *d = g4_check_info((enum g4_check)i);
      if (d->severity == G4_SEV_WARN)
         a->warnings += (int)a->env.count[i];
      else
         a->errors += (int)a->env.count[i];
   }
}

/* 0 ok, 2 input error, 3 not implemented. */
static int
lint_one_kernel(struct lint_args *a, const struct g4_kernel *k,
                const uint32_t *entries, unsigned nentries, const char *what)
{
   struct g4_lint_options opt = {
      .elk_validate = a->validate,
      .driver_scan = a->driver_scan &&
                     (k->stage == G4_STAGE_VS || k->stage == G4_STAGE_FS),
      .num_entries = nentries,
   };
   for (unsigned e = 0; e < nentries && e < 2; e++)
      opt.entry[e] = entries[e];
   const enum g4_status s = g4_lint_kernel(k, &a->env, &opt);
   if (s != G4_OK) {
      fprintf(stderr, "g4sim lint: %s: %s\n", what, g4_status_name(s));
      return s == G4_ERR_STUB ? 3 : 2;
   }
   return 0;
}

static int
lint_capture(struct lint_args *a, const char *path)
{
   struct g4c_file f;
   char err[512] = "";
   enum g4_status s = g4c_open(&f, path, err, sizeof(err));
   if (s != G4_OK) {
      fprintf(stderr, "g4sim lint: %s: %s %s\n", path, g4_status_name(s), err);
      return s == G4_ERR_STUB ? 3 : 2;
   }
   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      g4c_close(&f);
      return 2;
   }
   int rc = 0;
   for (unsigned st = 0; st < G4_STAGE_COUNT && rc == 0; st++) {
      if (f.kern[st] == NULL)
         continue;
      struct g4_kernel k;
      s = g4c_decode_kernel(&f, (enum g4_stage)st, &devinfo, &isa, &k);
      if (s != G4_OK) {
         fprintf(stderr, "g4sim lint: %s: %s kernel: %s\n", path,
                 g4_stage_name((enum g4_stage)st), g4_status_name(s));
         rc = s == G4_ERR_STUB ? 3 : 2;
         break;
      }
      uint32_t entries[2] = { 0, 0 };
      unsigned n = 1;
      if (st == G4_STAGE_FS && f.kern[st]->prog_offset_16 != 0)
         entries[n++] = f.kern[st]->prog_offset_16;
      char what[600];
      snprintf(what, sizeof(what), "%s (%s)", path,
               g4_stage_name((enum g4_stage)st));
      rc = lint_one_kernel(a, &k, entries, n, what);
      g4_kernel_finish(&k);
   }
   g4c_close(&f);
   return rc;
}

/* Assembles text with elk_asm (-g g4x -t bin [--compact]); the bytes are
 * returned in *code (malloc'd).  0 on success.
 */
static int
assemble(const struct lint_args *a, const char *text, bool compact,
         uint8_t **code, uint32_t *size)
{
   const char *tmpdir = getenv("TMPDIR");
   if (tmpdir == NULL || tmpdir[0] == '\0')
      tmpdir = "/tmp";
   char in_path[512], out_path[512];
   snprintf(in_path, sizeof(in_path), "%s/g4sim-lint-XXXXXX", tmpdir);
   const int fd = mkstemp(in_path);
   if (fd < 0)
      return 2;
   const size_t len = strlen(text);
   const bool wrote = write(fd, text, len) == (ssize_t)len;
   close(fd);
   snprintf(out_path, sizeof(out_path), "%s.bin", in_path);
   if (!wrote) {
      unlink(in_path);
      return 2;
   }

   int rc = 2;
   const pid_t pid = fork();
   if (pid == 0) {
      if (compact)
         execl(a->elk_asm, a->elk_asm, "-g", "g4x", "-t", "bin", "--compact",
               "-o", out_path, in_path, (char *)NULL);
      else
         execl(a->elk_asm, a->elk_asm, "-g", "g4x", "-t", "bin", "-o",
               out_path, in_path, (char *)NULL);
      _exit(127);
   }
   int status = 0;
   if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
       WEXITSTATUS(status) == 0) {
      FILE *f = fopen(out_path, "rb");
      if (f != NULL) {
         struct stat stt;
         if (fstat(fileno(f), &stt) == 0 && stt.st_size > 0 &&
             stt.st_size < (1 << 24)) {
            *code = malloc((size_t)stt.st_size);
            if (*code != NULL &&
                fread(*code, 1, (size_t)stt.st_size, f) == (size_t)stt.st_size) {
               *size = (uint32_t)stt.st_size;
               rc = 0;
            } else {
               free(*code);
               *code = NULL;
            }
         }
         fclose(f);
      }
   } else {
      fprintf(stderr, "g4sim lint: %s failed (exit status %d)\n", a->elk_asm,
              WIFEXITED(status) ? WEXITSTATUS(status) : -1);
   }
   unlink(in_path);
   unlink(out_path);
   return rc;
}

/* A .g4t file of kind capture with fs8-asm / fs16-asm / vs-asm blocks
 * (tests/README.md section 5): each block is assembled and linted as its
 * own kernel; "expect: check ID[@ip=..] [count=N]" and "expect: no-check"
 * are compared with the events.  Returns 0 pass, 1 fail, 2, 3.
 */
static int
lint_testfile(struct lint_args *a, const char *path)
{
   struct g4t_file tf;
   char err[512];
   if (g4t_parse_file(&tf, path, err, sizeof(err)) != G4_OK) {
      fprintf(stderr, "g4sim lint: %s\n", err);
      return 2;
   }
   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      g4t_free(&tf);
      return 2;
   }
   const struct g4t_entry *ce = g4t_get(&tf, "compact", 0);
   const bool compact = ce == NULL || strcmp(ce->value, "no") != 0;
   for (unsigned i = 0; i < tf.num_entries; i++) {
      if (strcmp(tf.entry[i].key, "allow") == 0 &&
          g4_allow_parse(&a->env, tf.entry[i].value) != G4_OK) {
         fprintf(stderr, "g4sim lint: %s:%u: bad allow '%s'\n", path,
                 tf.entry[i].line, tf.entry[i].value);
         g4t_free(&tf);
         return 2;
      }
   }

   static const struct { const char *key; enum g4_stage stage; } blocks[] = {
      { "vs-asm", G4_STAGE_VS },
      { "fs8-asm", G4_STAGE_FS },
      { "fs16-asm", G4_STAGE_FS },
   };
   int rc = 0;
   unsigned nkernels = 0;
   for (unsigned b = 0; b < ARRAY_SIZE(blocks) && rc == 0; b++) {
      const struct g4t_entry *e = g4t_get(&tf, blocks[b].key, 0);
      if (e == NULL)
         continue;
      uint8_t *code = NULL;
      uint32_t size = 0;
      if (assemble(a, e->value, compact, &code, &size) != 0) {
         fprintf(stderr, "g4sim lint: %s: %s does not assemble\n", path,
                 blocks[b].key);
         rc = 2;
         break;
      }
      struct g4_kernel k;
      const enum g4_status s =
         g4_kernel_decode(&k, &devinfo, &isa, blocks[b].stage, code, size);
      if (s != G4_OK) {
         fprintf(stderr, "g4sim lint: %s: %s: decode: %s\n", path,
                 blocks[b].key, g4_status_name(s));
         rc = s == G4_ERR_STUB ? 3 : 2;
         free(code);
         break;
      }
      const uint32_t entry = 0;
      rc = lint_one_kernel(a, &k, &entry, 1, path);
      g4_kernel_finish(&k);
      free(code);
      nkernels++;
   }
   if (rc == 0 && nkernels == 0) {
      fprintf(stderr, "g4sim lint: %s: no vs-asm/fs8-asm/fs16-asm block\n",
              path);
      rc = 2;
   }

   /* Expectations. */
   bool has_expect = false, ok = true;
   for (unsigned i = 0; rc == 0 && i < tf.num_entries; i++) {
      const struct g4t_entry *e = &tf.entry[i];
      if (strcmp(e->key, "expect") != 0 || e->qualifier != NULL)
         continue;
      if (strcmp(e->value, "no-check") == 0) {
         has_expect = true;
         for (unsigned c = 0; c < G4_CHECK_COUNT; c++) {
            if (a->env.count[c] &&
                g4_check_info((enum g4_check)c)->severity != G4_SEV_WARN)
               ok = false;
         }
      } else if (strncmp(e->value, "check ", 6) == 0) {
         has_expect = true;
         char id[64];
         unsigned count = 0;
         const char *cnt = strstr(e->value, "count=");
         if (cnt != NULL)
            count = (unsigned)strtoul(cnt + 6, NULL, 10);
         const char *p = e->value + 6;
         size_t n = strcspn(p, "@ ");
         if (n >= sizeof(id))
            n = sizeof(id) - 1;
         memcpy(id, p, n);
         id[n] = '\0';
         const enum g4_check c = g4_check_from_name(id);
         if (c == G4_CHECK_COUNT) {
            fprintf(stderr, "g4sim lint: %s:%u: unknown checker %s\n", path,
                    e->line, id);
            rc = 2;
            break;
         }
         uint32_t want_ip = UINT32_MAX;
         const char *at = strstr(e->value, "@ip=");
         if (at != NULL)
            want_ip = (uint32_t)strtoul(at + 4, NULL, 0);
         unsigned seen = 0;
         for (unsigned v = 0; v < a->nev; v++) {
            if (a->ev[v].id == c &&
                (want_ip == UINT32_MAX || a->ev[v].ip == want_ip))
               seen++;
         }
         if (count ? seen != count : seen == 0) {
            fprintf(stderr, "%s:%u: expected %s, %u matching event(s)\n",
                    path, e->line, e->value, seen);
            ok = false;
         }
      }
   }
   g4t_free(&tf);
   if (rc != 0)
      return rc;
   if (has_expect) {
      printf("%s: %s\n", path, ok ? "Pass" : "Fail");
      return ok ? 0 : 1;
   }
   return 0;
}

static bool
ends_with(const char *s, const char *suffix)
{
   const size_t n = strlen(s), m = strlen(suffix);
   return n >= m && strcmp(s + n - m, suffix) == 0;
}

static const char *
default_elk_asm(void)
{
   const char *env = getenv("G4SIM_ELK_ASM");
   if (env != NULL && env[0] != '\0')
      return env;
   /* <build>/src/intel/vulkan_gen4/sim/g4sim ->
    * <build>/src/intel/compiler/elk/elk_asm
    */
   static char path[1024];
   const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 64);
   if (n > 0) {
      path[n] = '\0';
      char *slash = strrchr(path, '/');
      if (slash != NULL) {
         strcpy(slash, "/../../compiler/elk/elk_asm");
         return path;
      }
   }
   return "elk_asm";
}

int
g4sim_cmd_lint(int argc, char **argv)
{
   struct lint_args *a = calloc(1, sizeof(*a));
   if (a == NULL)
      return 2;
   g4_env_init(&a->env);
   g4_quirks_set_defaults(&a->env.quirks);
   a->env.report = lint_sink;
   a->env.user = a;
   a->validate = true;
   a->driver_scan = true;
   a->elk_asm = default_elk_asm();

   int nfiles = 0, rc = 0;
   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--allow") == 0 && i + 1 < argc) {
         if (g4_allow_parse(&a->env, argv[++i]) != G4_OK) {
            fprintf(stderr, "g4sim lint: bad --allow '%s'\n", argv[i]);
            free(a);
            return 2;
         }
      } else if (strcmp(argv[i], "--elk-asm") == 0 && i + 1 < argc) {
         a->elk_asm = argv[++i];
      } else if (strcmp(argv[i], "--no-validate") == 0) {
         a->validate = false;
      } else if (strcmp(argv[i], "--no-driver-scan") == 0) {
         a->driver_scan = false;
      } else if (argv[i][0] == '-') {
         fprintf(stderr,
                 "usage: g4sim lint [--allow SPEC]... [--elk-asm PATH] [--no-validate]\n"
                 "                  [--no-driver-scan] file.g4c|file.g4t...\n");
         free(a);
         return 2;
      } else {
         nfiles++;
         /* Per-file counters; the allow list is kept across files. */
         memset(a->env.count, 0, sizeof(a->env.count));
         memset(a->env.allowed, 0, sizeof(a->env.allowed));
         a->nev = 0;
         const unsigned keep_allow = a->env.num_allow;
         const int errors_before = a->errors;
         const bool testfile = ends_with(argv[i], ".g4t");
         int r = testfile ? lint_testfile(a, argv[i]) : lint_capture(a, argv[i]);
         if (r <= 1)
            count_events(a);
         /* A capture fails on any ERROR event; a .g4t decides by its
          * expectations.
          */
         if (r == 0 && !testfile && a->errors > errors_before)
            r = 1;
         a->env.num_allow = keep_allow;
         if (r > rc)
            rc = r;
      }
   }
   if (nfiles == 0) {
      fprintf(stderr, "usage: g4sim lint [--allow SPEC]... file.g4c|file.g4t...\n");
      free(a);
      return 2;
   }
   if (rc <= 1)
      printf("g4sim lint: %d error(s), %d warning(s)\n", a->errors,
             a->warnings);
   free(a);
   return rc;
}
