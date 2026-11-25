/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Checker table, g4_report(),
 * allow lists, the definedness/poison/taint shadows, MRF tracking and the
 * other checker hooks of g4sim_private.h section 2 (design
 * docs/design/eu-simulator.md section 5.2).
 *
 * Interpretations made here where the contract leaves room (listed in the
 * P2 report):
 *
 *   - MRF_CLOBBER: a predicated write is a merge (the idiom "mov m, a;
 *     (+f0) mov m, b"), not a clobber; a write by the same instruction as
 *     the pending one (a loop iteration, or a second call for the same
 *     register) is not a clobber either.
 *   - CMP_HIGH_BITS: besides the readers named in struct g4_thread (and
 *     with immediate 1, cmp/cmpn, raw move), the bitwise and/or/xor/not and
 *     sel are exempt: bit 0 of their result depends on bit 0 of the
 *     operands only, which is how elk combines unresolved booleans
 *     (elk_nir_analyze_boolean_resolves.c).
 *   - MRF_UNINIT: per message kind, the bytes "the message type reads":
 *     math operands per channel and source structure; render-target
 *     writes the two header registers in full and the data registers per
 *     enabled channel; other messages with a header (sampler, data port,
 *     URB) the header register in full, and a data register only when none
 *     of its bytes is defined (layouts tier 2 knows in detail).
 *   - MRF_STALE: "message kind" is the SFID.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "g4sim_p2.h"

/* ------------------------------------------------------------------------
 * Table and reports
 * ------------------------------------------------------------------------ */

static const struct g4_check_desc check_table[G4_CHECK_COUNT] = {
#define G4SIM_CHECK(id, sev, tier, by, desc) { #id, G4_SEV_##sev, tier, desc },
#include "g4sim_checks.def"
#undef G4SIM_CHECK
};

static const char *const check_raised_by[G4_CHECK_COUNT] = {
#define G4SIM_CHECK(id, sev, tier, by, desc) #by,
#include "g4sim_checks.def"
#undef G4SIM_CHECK
};

const struct g4_check_desc *
g4_check_info(enum g4_check id)
{
   return (unsigned)id < G4_CHECK_COUNT ? &check_table[id] : NULL;
}

enum g4_check
g4_check_from_name(const char *name)
{
   if (name == NULL)
      return G4_CHECK_COUNT;
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++) {
      if (strcmp(check_table[i].name, name) == 0)
         return (enum g4_check)i;
   }
   return G4_CHECK_COUNT;
}

bool
g4_report(struct g4_env *env, enum g4_check id, const struct g4_thread *t,
          const struct g4_kernel *k, uint32_t ip, int channel,
          const char *fmt, ...)
{
   if (env == NULL && t != NULL)
      env = t->env;
   const struct g4_check_desc *d = g4_check_info(id);
   if (env == NULL || d == NULL)
      return false;

   for (unsigned i = 0; i < env->num_allow && i < G4_MAX_ALLOW; i++) {
      if (env->allow[i].id == id &&
          (env->allow[i].ip == UINT32_MAX || env->allow[i].ip == ip)) {
         env->allowed[id]++;
         return false;
      }
   }

   env->count[id]++;
   if (env->report != NULL) {
      struct g4_report_event ev;
      memset(&ev, 0, sizeof(ev));
      ev.id = id;
      ev.severity = d->severity;
      ev.stage = t != NULL ? t->stage
                 : k != NULL ? k->stage
                 : G4_STAGE_COUNT;
      ev.ip = ip;
      ev.thread = t != NULL ? t->index : -1;
      ev.channel = channel;
      if (fmt != NULL) {
         va_list ap;
         va_start(ap, fmt);
         vsnprintf(ev.detail, sizeof(ev.detail), fmt, ap);
         va_end(ap);
      }
      env->report(env, &ev);
   }
   return d->severity == G4_SEV_FATAL ||
          (d->severity == G4_SEV_ERROR && env->stop_on_error);
}

enum g4_status
g4_allow_parse(struct g4_env *env, const char *spec)
{
   if (spec == NULL)
      return G4_ERR_INVALID;
   while (isspace((unsigned char)*spec))
      spec++;
   size_t len = strlen(spec);
   while (len > 0 && isspace((unsigned char)spec[len - 1]))
      len--;

   const char *at = memchr(spec, '@', len);
   const size_t name_len = at != NULL ? (size_t)(at - spec) : len;
   char name[64];
   if (name_len == 0 || name_len >= sizeof(name))
      return G4_ERR_INVALID;
   memcpy(name, spec, name_len);
   name[name_len] = '\0';
   const enum g4_check id = g4_check_from_name(name);
   if (id == G4_CHECK_COUNT)
      return G4_ERR_INVALID;

   uint32_t ip = UINT32_MAX;
   if (at != NULL) {
      const char *p = at + 1;
      const size_t rest = len - name_len - 1;
      if (rest < 4 || strncmp(p, "ip=", 3) != 0)
         return G4_ERR_INVALID;
      char num[32];
      if (rest - 3 >= sizeof(num))
         return G4_ERR_INVALID;
      memcpy(num, p + 3, rest - 3);
      num[rest - 3] = '\0';
      char *end;
      const unsigned long v = strtoul(num, &end, 0);
      if (*end != '\0' || end == num || v >= UINT32_MAX)
         return G4_ERR_INVALID;
      ip = (uint32_t)v;
   }

   if (env->num_allow >= G4_MAX_ALLOW)
      return G4_ERR_INVALID;
   env->allow[env->num_allow].id = id;
   env->allow[env->num_allow].ip = ip;
   env->num_allow++;
   return G4_OK;
}

void
g4_report_to_stderr(struct g4_env *env, const struct g4_report_event *ev)
{
   (void)env;
   const struct g4_check_desc *d = g4_check_info(ev->id);
   char where[96] = "";
   size_t n = 0;
   if (ev->ip != UINT32_MAX)
      n += snprintf(where + n, sizeof(where) - n, " ip=0x%x", ev->ip);
   if (ev->thread >= 0 && n < sizeof(where))
      n += snprintf(where + n, sizeof(where) - n, " thread=%d", ev->thread);
   if (ev->channel >= 0 && n < sizeof(where))
      snprintf(where + n, sizeof(where) - n, " ch=%d", ev->channel);
   fprintf(stderr, "g4sim: %s %s%s: %s\n", d != NULL ? d->name : "?",
           g4_stage_name(ev->stage), where, ev->detail);
}

static const char *
severity_name(enum g4_severity s)
{
   switch (s) {
   case G4_SEV_WARN: return "WARN";
   case G4_SEV_ERROR: return "ERROR";
   case G4_SEV_FATAL: return "FATAL";
   }
   return "?";
}

int
g4sim_cmd_checks(int argc, char **argv)
{
   (void)argv;
   if (argc > 1) {
      fprintf(stderr, "usage: g4sim checks\n");
      return 2;
   }
   printf("%-24s %-5s %-4s %-2s %s\n", "id", "sev", "tier", "by",
          "description");
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++) {
      printf("%-24s %-5s %-4u %-2s %s\n", check_table[i].name,
             severity_name(check_table[i].severity), check_table[i].tier,
             check_raised_by[i], check_table[i].description);
   }
   return 0;
}

/* ------------------------------------------------------------------------
 * Shared descriptor checks (also used by g4sim_lint.c)
 * ------------------------------------------------------------------------ */

unsigned
g4_math_needed_lanes(const struct g4_quirks *q, uint32_t desc,
                     unsigned exec_size, uint16_t emask, unsigned reg)
{
   const unsigned fn = G4_MATH_FN(desc);
   const unsigned nops = g4_math_num_operands(fn);
   if (nops == 0)
      return 0;
   const bool wide = g4_math_is_16ch(fn, exec_size);
   unsigned en;
   bool second_operand = false;
   if (wide) {
      if (reg > 1)
         return 0;
      en = (emask >> (8 * reg)) & 0xff;
   } else {
      if (reg >= nops)
         return 0;
      en = emask & 0xff;
      second_operand = reg == 1;
   }
   const bool scalar = G4_MATH_SCALAR(desc) && q->math_scalar_group;

   if (second_operand && fn == ELK_MATH_FUNCTION_POW &&
       q->math_pow_src1_scalar) {
      if (!scalar)
         return en ? 1u : 0u;
   }
   if (!scalar)
      return en;
   unsigned lanes = 0;
   if (en & 0x0f)
      lanes |= 0x01;
   if (en & 0xf0)
      lanes |= 0x10;
   return lanes;
}

bool
g4_send_desc_problem(unsigned sfid, uint32_t desc, unsigned mlen,
                     unsigned rlen, unsigned exec_size, char *buf,
                     size_t buf_size)
{
#define PROBLEM(...)                          \
   do {                                       \
      snprintf(buf, buf_size, __VA_ARGS__);   \
      return true;                            \
   } while (0)

   if (sfid > ELK_SFID_THREAD_SPAWNER)
      PROBLEM("SFID %u is reserved on G45", sfid);
   if (mlen == 0)
      PROBLEM("message length 0");

   switch (sfid) {
   case ELK_SFID_MATH: {
      const unsigned fn = G4_MATH_FN(desc);
      const unsigned nops = g4_math_num_operands(fn);
      if (nops == 0)
         PROBLEM("math function 0x%x is reserved", fn);
      if (G4_MATH_RESERVED(desc))
         PROBLEM("math descriptor bits 15:9 (MBZ) set: 0x%x", desc & 0xffff);
      if (g4_math_is_int(fn) && G4_MATH_SATURATE(desc))
         PROBLEM("saturate on an INT DIV function (floating point only, PRM V4 6.1.1.1)");
      if (exec_size == 16 && nops == 2)
         PROBLEM("16-channel message for POW/INT DIV (two operands: 8 channels only, PRM V4 6.1.1.3)");
      const unsigned nres = g4_math_num_results(fn);
      if (g4_math_is_16ch(fn, exec_size)) {
         if (nres != 1)
            PROBLEM("16-channel SINCOS is not modelled");
         if (mlen != 1 && mlen != 2)
            PROBLEM("16-channel math message with mlen %u (1 or 2 expected)", mlen);
         if (rlen != 1 && rlen != 2)
            PROBLEM("16-channel math message with rlen %u (1 or 2 expected)", rlen);
      } else {
         if (mlen != nops)
            PROBLEM("math function 0x%x takes %u operand register(s), mlen %u",
                    fn, nops, mlen);
         if (rlen != nres)
            PROBLEM("math function 0x%x returns %u register(s), rlen %u", fn,
                    nres, rlen);
      }
      break;
   }
   case ELK_SFID_SAMPLER:
      /* The (message type, mlen) table is tier 2 (P7). */
      if (rlen == 0)
         PROBLEM("sampler message without a response");
      break;
   case ELK_SFID_DATAPORT_READ:
      if (rlen == 0)
         PROBLEM("data port read without a response");
      break;
   case ELK_SFID_DATAPORT_WRITE: {
      /* G45: bit 15 Send Write Commit (design 10.2 C11) returns one
       * register.
       */
      const bool commit = (desc >> 15) & 1;
      if (rlen != (commit ? 1u : 0u))
         PROBLEM("data port write with rlen %u (write commit %s)", rlen,
                 commit ? "set: 1 expected" : "clear: 0 expected");
      break;
   }
   case ELK_SFID_URB: {
      const unsigned opcode = desc & 0xf;
      const bool allocate = (desc >> 13) & 1;
      if (opcode != 0)
         PROBLEM("URB opcode %u (only 0, URB_WRITE, exists on G45)", opcode);
      if (!allocate && rlen != 0)
         PROBLEM("URB write without allocate has rlen %u", rlen);
      if (allocate && rlen == 0)
         PROBLEM("URB write with allocate has no response for the handle");
      break;
   }
   default:
      break;
   }
   return false;
#undef PROBLEM
}

bool
g4_send_eot_problem(unsigned sfid, bool eot, bool dst_null, unsigned rlen,
                    char *buf, size_t buf_size)
{
   if (!eot)
      return false;
   if (sfid == ELK_SFID_MATH) {
      snprintf(buf, buf_size, "EOT on a message to the extended math function (PRM V4 6.1)");
      return true;
   }
   if (sfid == ELK_SFID_SAMPLER) {
      snprintf(buf, buf_size, "EOT on a sampler message");
      return true;
   }
   if (!dst_null || rlen != 0) {
      snprintf(buf, buf_size, "EOT with %s destination and rlen %u (null and 0 required, PRM V4 14.2.44)",
               dst_null ? "a null" : "a non-null", rlen);
      return true;
   }
   return false;
}

/* ------------------------------------------------------------------------
 * Checker hooks (g4sim_private.h section 2)
 * ------------------------------------------------------------------------ */

static unsigned
grf_limit(const struct g4_thread *t)
{
   if (t->kernel != NULL && t->kernel->grf_count != 0 &&
       t->kernel->grf_count < G4_NUM_GRF)
      return t->kernel->grf_count;
   return G4_NUM_GRF;
}

static uint32_t
insn_ip(const struct g4_thread *t, const struct g4_insn *in)
{
   return in != NULL ? in->ip : t->ip;
}

static bool
report(struct g4_thread *t, const struct g4_insn *in, enum g4_check id,
       int channel, const char *fmt, ...) PRINTFLIKE(5, 6);

static bool
report(struct g4_thread *t, const struct g4_insn *in, enum g4_check id,
       int channel, const char *fmt, ...)
{
   char detail[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(detail, sizeof(detail), fmt, ap);
   va_end(ap);
   return g4_report(t->env, id, t, t->kernel, insn_ip(t, in), channel, "%s",
                    detail);
}

static int
first_bit(uint32_t m)
{
   return m ? __builtin_ctz(m) : -1;
}

static bool
grf_range_check(struct g4_thread *t, const struct g4_insn *in, unsigned nr,
                const char *what)
{
   const unsigned limit = grf_limit(t);
   if (nr < limit)
      return false;
   return report(t, in, G4_CHECK_GRF_RANGE, -1,
                 "%s g%u, the unit state grants %u GRF registers", what, nr,
                 limit);
}

bool
g4_chk_write(struct g4_thread *t, const struct g4_insn *in,
             enum elk_reg_file file, unsigned nr, uint32_t bytes,
             uint32_t poison, uint32_t taint, unsigned flags)
{
   bool stop = false;

   if (file == ELK_GENERAL_REGISTER_FILE) {
      stop |= grf_range_check(t, in, nr, "write to");
      if (nr >= G4_NUM_GRF)
         return stop;
      t->grf_def[nr] |= bytes;
      t->grf_poison[nr] = (t->grf_poison[nr] & ~bytes) | (poison & bytes);
      uint32_t new_taint = 0;
      if (flags & G4_WR_CMP)
         new_taint = bytes;
      else if (flags & G4_WR_RAWMOVE)
         new_taint = taint & bytes;
      t->grf_cmp_taint[nr] = (t->grf_cmp_taint[nr] & ~bytes) | new_taint;
      return stop;
   }

   if (file != ELK_MESSAGE_REGISTER_FILE || nr >= G4_NUM_MRF)
      return false;

   t->mrf_def[nr] |= bytes;
   t->mrf_poison[nr] = (t->mrf_poison[nr] & ~bytes) | (poison & bytes);

   struct g4_mrf_track *tr = &t->mrf_track[nr];
   const uint32_t ip = in != NULL ? in->ip : G4_MRF_NO_WRITER;

   if (in != NULL && !(flags & (G4_WR_IMPLIED | G4_WR_RESPONSE)) &&
       in->pred_ctrl == ELK_PREDICATE_NONE) {
      uint32_t clobbered = 0;
      uint32_t earlier = G4_MRF_NO_WRITER;
      for (unsigned b = 0; b < 32; b++) {
         if (!(bytes & (1u << b)) || (tr->r0copy_bytes & (1u << b)))
            continue;
         if (tr->pending_ip[b] != G4_MRF_NO_WRITER && tr->pending_ip[b] != ip) {
            clobbered |= 1u << b;
            if (earlier == G4_MRF_NO_WRITER)
               earlier = tr->pending_ip[b];
         }
      }
      if (clobbered) {
         stop |= report(t, in, G4_CHECK_MRF_CLOBBER, -1,
                        "m%u bytes 0x%08x written at ip=0x%x are overwritten before a SEND consumed them",
                        nr, clobbered, earlier);
      }
   }

   for (unsigned b = 0; b < 32; b++) {
      if (bytes & (1u << b)) {
         tr->pending_ip[b] = ip;
         tr->last_writer_ip[b] = ip;
      }
   }
   if (flags & G4_WR_R0COPY)
      tr->r0copy_bytes |= bytes;
   else
      tr->r0copy_bytes &= ~bytes;
   return stop;
}

static bool
reader_keeps_bit0(const struct g4_insn *in, unsigned src)
{
   if (in == NULL)
      return false;
   switch (in->opcode) {
   case ELK_OPCODE_CMP:
   case ELK_OPCODE_CMPN:
   case ELK_OPCODE_OR:
   case ELK_OPCODE_XOR:
   case ELK_OPCODE_NOT:
   case ELK_OPCODE_AND:
   case ELK_OPCODE_SEL:
      return true;
   case ELK_OPCODE_MOV: {
      const struct g4_operand *s = &in->src[src < 2 ? src : 0];
      if (s->negate || s->abs || in->saturate)
         return false;
      if (s->type == in->dst.type)
         return true;
      const unsigned ssz = elk_reg_type_to_size(s->type);
      const bool s_int = s->type != ELK_REGISTER_TYPE_F &&
                         s->type != ELK_REGISTER_TYPE_VF;
      const bool d_int = in->dst.type != ELK_REGISTER_TYPE_F;
      return s_int && d_int && ssz == elk_reg_type_to_size(in->dst.type);
   }
   default:
      return false;
   }
}

bool
g4_chk_read(struct g4_thread *t, const struct g4_insn *in, unsigned src,
            unsigned nr, uint32_t bytes, uint32_t *poison_out,
            uint32_t *taint_out)
{
   bool stop = grf_range_check(t, in, nr, "read of");
   if (nr >= G4_NUM_GRF) {
      if (poison_out != NULL)
         *poison_out = 0;
      if (taint_out != NULL)
         *taint_out = 0;
      return stop;
   }

   const uint32_t undef = bytes & ~t->grf_def[nr];
   if (undef) {
      stop |= report(t, in, G4_CHECK_GRF_UNINIT, -1,
                     "src%u reads g%u bytes 0x%08x, not written since dispatch",
                     src, nr, undef);
   }

   const uint32_t taint = bytes & t->grf_cmp_taint[nr];
   if (taint && !reader_keeps_bit0(in, src)) {
      stop |= report(t, in, G4_CHECK_CMP_HIGH_BITS, -1,
                     "src%u reads g%u bytes 0x%08x of a cmp result (bits 31:1 undefined)",
                     src, nr, taint);
   }

   if (poison_out != NULL)
      *poison_out = bytes & t->grf_poison[nr];
   if (taint_out != NULL)
      *taint_out = taint;
   return stop;
}

bool
g4_chk_flag_read(struct g4_thread *t, const struct g4_insn *in, unsigned sub,
                 uint16_t chans)
{
   if (sub > 1)
      return false;
   const uint16_t undef = chans & ~t->f0_def[sub];
   if (!undef)
      return false;
   return report(t, in, G4_CHECK_FLAG_UNINIT, first_bit(undef),
                 "f0.%u channels 0x%04x read, never written since dispatch",
                 sub, undef);
}

void
g4_chk_flag_write(struct g4_thread *t, unsigned sub, uint16_t chans)
{
   if (sub <= 1)
      t->f0_def[sub] |= chans;
}

bool
g4_chk_acc_read(struct g4_thread *t, const struct g4_insn *in, unsigned half,
                uint16_t chans)
{
   if (half > 1)
      return false;
   bool stop = false;
   const uint16_t undef = chans & ~t->acc.def[half];
   if (undef) {
      stop |= report(t, in, G4_CHECK_ACC_UNINIT, first_bit(undef),
                     "acc%u channels 0x%04x read, never written since dispatch",
                     half, undef);
   }
   const uint16_t dis = chans & t->acc.def[half] & t->acc.written_disabled[half];
   if (dis) {
      stop |= report(t, in, G4_CHECK_ACC_DISABLED_CHANNEL, first_bit(dis),
                     "acc%u channels 0x%04x read, last written while disabled",
                     half, dis);
   }
   return stop;
}

void
g4_chk_acc_write(struct g4_thread *t, unsigned half, uint16_t chans,
                 uint16_t enabled)
{
   if (half > 1)
      return;
   t->acc.def[half] |= chans;
   t->acc.written_disabled[half] =
      (t->acc.written_disabled[half] & ~chans) | (chans & ~enabled);
}

/* How MRF_UNINIT treats one payload register. */
enum need_kind {
   NEED_NONE,
   NEED_EXACT,   /* every needed byte must be defined */
   NEED_ANY,     /* report only if no needed byte is defined */
};

/* The bytes of payload register i (0-based) that the message reads. */
static enum need_kind
payload_need(const struct g4_thread *t, const struct g4_msg *m, unsigned i,
             uint32_t *bytes)
{
   const uint16_t em = m->emask;
   const unsigned dp_type = (m->desc >> 12) & 7;
   const unsigned dp_ctrl = (m->desc >> 8) & 7;
   if (m->sfid == ELK_SFID_DATAPORT_WRITE && dp_type == 4 &&
       (dp_ctrl == 0 || dp_ctrl == 4)) {
      /* Render-target write: m(n) = r0, m(n+1) = r1 copies, then data per
       * pixel (SIMD16 single source / SIMD8 single source).  Ruling D: the
       * data port writes the pixels of the header's Pixel Enables
       * (m(n).0[15:0], the kill mask) and ignores the execution mask (PRM
       * V4 5.10.6.3, L10531-10533), so the data lanes read are those
       * enables, not EMask.  Layout after the header (elk
       * lower_fb_write_logical_send): an optional AA register (an odd
       * number of registers beyond the colour and depth pairs), the colour
       * (SIMD8: R, G, B, A of pixels 0-7; SIMD16: R, G, B, A of pixels 0-7,
       * then of pixels 8-15), then source/destination depth in pairs
       * (SIMD8: the second register of a pair carries no data).
       */
      if (i < 2) {
         *bytes = 0xffffffffu;
         return NEED_EXACT;
      }
      const bool simd16 = dp_ctrl == 0;
      const unsigned color_regs = simd16 ? 8 : 4;
      const uint16_t enables =
         m->payload != NULL && m->payload_def != NULL &&
            (m->payload_def[0] & 0x3u) == 0x3u
            ? m->payload[0].uw[0]
            : em;
      const unsigned extra = m->mlen > 2 + color_regs ? m->mlen - 2 - color_regs : 0;
      const unsigned aa = extra & 1;
      if (aa && i == 2) {
         *bytes = 0xffffffffu;
         return NEED_ANY;
      }
      const unsigned j = i - 2 - aa; /* data register index */
      unsigned lanes;
      if (j < color_regs)
         lanes = simd16 && j >= 4 ? enables >> 8 : enables & 0xff;
      else if (simd16)
         lanes = (j - color_regs) & 1 ? enables >> 8 : enables & 0xff;
      else if ((j - color_regs) & 1)
         lanes = 0; /* SIMD8: no data in the second register of a pair */
      else
         lanes = enables & 0xff;
      if (lanes == 0) {
         *bytes = 0;
         return NEED_NONE;
      }
      *bytes = g4_lanes_to_bytes(lanes & 0xff);
      return NEED_EXACT;
   }
   switch (m->sfid) {
   case ELK_SFID_MATH:
      *bytes = g4_lanes_to_bytes(
         g4_math_needed_lanes(&t->env->quirks, m->desc, m->exec_size, em, i));
      return NEED_EXACT;
   case ELK_SFID_DATAPORT_WRITE:
   case ELK_SFID_SAMPLER:
   case ELK_SFID_DATAPORT_READ:
   case ELK_SFID_URB:
      if (i == 0) {
         *bytes = 0xffffffffu;
         return NEED_EXACT;
      }
      *bytes = 0xffffffffu;
      return NEED_ANY;
   default:
      *bytes = 0xffffffffu;
      return NEED_ANY;
   }
}

static uint32_t
pending_mask(const struct g4_mrf_track *tr)
{
   uint32_t m = 0;
   for (unsigned b = 0; b < 32; b++) {
      if (tr->pending_ip[b] != G4_MRF_NO_WRITER)
         m |= 1u << b;
   }
   return m;
}

static uint32_t
written_mask(const struct g4_mrf_track *tr)
{
   uint32_t m = 0;
   for (unsigned b = 0; b < 32; b++) {
      if (tr->last_writer_ip[b] != G4_MRF_NO_WRITER)
         m |= 1u << b;
   }
   return m;
}

bool
g4_chk_send(struct g4_thread *t, const struct g4_insn *in,
            const struct g4_msg *m)
{
   bool stop = false;
   char buf[200];
   const unsigned base = m->base_mrf;

   if (base + m->mlen > G4_NUM_MRF) {
      stop |= report(t, in, G4_CHECK_MRF_WRAP, -1,
                     "payload m%u..m%u extends past m15", base,
                     base + m->mlen - 1);
   }
   if (g4_send_desc_problem(m->sfid, m->desc, m->mlen, m->rlen, m->exec_size,
                            buf, sizeof(buf)))
      stop |= report(t, in, G4_CHECK_SEND_DESC, -1, "%s", buf);
   const bool dst_null = in != NULL ? g4_operand_is_null(&in->dst)
                                    : m->rlen == 0;
   if (g4_send_eot_problem(m->sfid, m->eot, dst_null, m->rlen, buf,
                           sizeof(buf)))
      stop |= report(t, in, G4_CHECK_SEND_EOT_DST, -1, "%s", buf);

   /* Registers the message reads: mlen, or two for a 16-channel math
    * message sent with the 8-channel descriptor length (g4sim_p2.h).
    */
   unsigned nregs = m->mlen;
   if (m->sfid == ELK_SFID_MATH && g4_math_is_16ch(G4_MATH_FN(m->desc), m->exec_size) &&
       nregs < 2)
      nregs = 2;

   unsigned bad_reg = 0, bad_count = 0;
   uint32_t bad_bytes = 0;
   for (unsigned i = 0; i < nregs; i++) {
      const unsigned r = base + i;
      if (r >= G4_NUM_MRF)
         break;
      uint32_t need = 0;
      const enum need_kind kind = payload_need(t, m, i, &need);
      const uint32_t def = i < m->mlen && m->payload_def != NULL
                              ? m->payload_def[i]
                              : t->mrf_def[r];
      uint32_t undef = 0;
      if (kind == NEED_EXACT)
         undef = need & ~def;
      else if (kind == NEED_ANY && need && !(need & def))
         undef = need;
      if (undef) {
         if (bad_count++ == 0) {
            bad_reg = r;
            bad_bytes = undef;
         }
      }

      /* A leftover: bytes consumed before and not written since.  For a
       * register read as a whole (NEED_ANY) only when none of it was
       * rewritten, so that a partly updated register is not reported.
       */
      const struct g4_mrf_track *tr = &t->mrf_track[r];
      const uint32_t pend = pending_mask(tr);
      uint32_t stale = need & ~pend & written_mask(tr);
      if (kind == NEED_ANY && (need & pend))
         stale = 0;
      if (stale && tr->last_send_ip != G4_MRF_NO_WRITER &&
          tr->last_send_sfid != m->sfid) {
         stop |= report(t, in, G4_CHECK_MRF_STALE, -1,
                        "m%u bytes 0x%08x were consumed by the SFID %u message at ip=0x%x and not rewritten for this SFID %u message",
                        r, stale, tr->last_send_sfid, tr->last_send_ip,
                        m->sfid);
      }
   }
   if (bad_count) {
      stop |= report(t, in, G4_CHECK_MRF_UNINIT, -1,
                     "SFID %u message reads m%u bytes 0x%08x not written since dispatch (%u register(s) affected)",
                     m->sfid, bad_reg, bad_bytes, bad_count);
   }

   for (unsigned i = 0; i < nregs; i++) {
      const unsigned r = base + i;
      if (r >= G4_NUM_MRF)
         break;
      struct g4_mrf_track *tr = &t->mrf_track[r];
      for (unsigned b = 0; b < 32; b++)
         tr->pending_ip[b] = G4_MRF_NO_WRITER;
      tr->last_send_ip = m->ip;
      tr->last_send_sfid = (uint8_t)m->sfid;
   }
   return stop;
}

bool
g4_chk_eot(struct g4_thread *t)
{
   bool stop = false;
   unsigned icount = 0, lcount = 0;
   int ich = -1, lch = -1;
   for (unsigned c = 0; c < 16; c++) {
      if (t->istack[c] & 0xf) {
         if (icount++ == 0)
            ich = (int)c;
      }
      if (t->lstack[c] & 0xf) {
         if (lcount++ == 0)
            lch = (int)c;
      }
   }
   if (icount || lcount || (t->imsd & 0xf) || (t->lmsd & 0xf) ||
       t->imask != 0xffff || t->lmask != 0xffff || t->cmask != 0xffff) {
      stop |= report(t, NULL, G4_CHECK_MASKSTACK_AT_EOT,
                     ich >= 0 ? ich : lch,
                     "imsd %u lmsd %u, %u if / %u loop counters non-zero, imask 0x%04x lmask 0x%04x cmask 0x%04x",
                     t->imsd & 0xf, t->lmsd & 0xf, icount, lcount, t->imask,
                     t->lmask, t->cmask);
   }
   if (t->halted && t->amask != t->dmask) {
      stop |= report(t, NULL, G4_CHECK_AMASK_AT_EOT, -1,
                     "amask 0x%04x, dmask 0x%04x after a halt", t->amask,
                     t->dmask);
   }
   return stop;
}

void
g4_poison_grf(struct g4_thread *t, unsigned nr, uint32_t bytes)
{
   if (nr < G4_NUM_GRF)
      t->grf_poison[nr] |= bytes;
}

uint32_t
g4_poison_test(const struct g4_thread *t, enum elk_reg_file file, unsigned nr,
               uint32_t bytes)
{
   if (file == ELK_GENERAL_REGISTER_FILE && nr < G4_NUM_GRF)
      return t->grf_poison[nr] & bytes;
   if (file == ELK_MESSAGE_REGISTER_FILE && nr < G4_NUM_MRF)
      return t->mrf_poison[nr] & bytes;
   return 0;
}
