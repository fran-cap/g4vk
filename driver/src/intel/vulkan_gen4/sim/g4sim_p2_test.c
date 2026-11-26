/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Unit tests of package P2
 * (design docs/design/eu-simulator.md 7.5: every checker fires once and
 * stays quiet once; scalar-structure math gives channel 0's result per
 * group; MRF_CLOBBER on the hand-assembled m14 sequence and not on the
 * header fix-up idiom).
 *
 * Independent of the interpreter (P1): decoded instructions are built by
 * hand through struct g4_insn, threads through struct g4_thread, and the
 * checker hooks and g4_sf_math() are called directly.  Raw instruction
 * words are built only where elk itself reads them (ELK_VALIDATE, the
 * driver-scan re-implementation).
 *
 * Usage: g4sim_p2_test [-v]   (exit 0 pass, 1 fail)
 */

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "g4sim_p2.h"

static int passes, failures;
static bool verbose;

#define T(cond, ...)                                                   \
   do {                                                                \
      if (cond) {                                                      \
         passes++;                                                     \
      } else {                                                         \
         failures++;                                                   \
         printf("FAIL %s:%d: ", __FILE__, __LINE__);                   \
         printf(__VA_ARGS__);                                          \
         printf("\n");                                                 \
      }                                                                \
   } while (0)

static struct intel_device_info devinfo;
static struct elk_isa_info isa;

/* ------------------------------------------------------------------------
 * Environment, events
 * ------------------------------------------------------------------------ */

static struct { enum g4_check id; uint32_t ip; } evs[1024];
static unsigned nev;

static void
sink(struct g4_env *env, const struct g4_report_event *ev)
{
   if (nev < ARRAY_SIZE(evs)) {
      evs[nev].id = ev->id;
      evs[nev].ip = ev->ip;
      nev++;
   }
   if (verbose)
      g4_report_to_stderr(env, ev);
}

static void
env_reset(struct g4_env *env)
{
   memset(env, 0, sizeof(*env));
   g4_quirks_set_defaults(&env->quirks);
   env->report = sink;
   env->step_limit = G4_DEFAULT_STEP_LIMIT;
   nev = 0;
}

static void
counts_clear(struct g4_env *env)
{
   memset(env->count, 0, sizeof(env->count));
   memset(env->allowed, 0, sizeof(env->allowed));
   nev = 0;
}

static unsigned
fired_at(enum g4_check id, uint32_t ip)
{
   unsigned n = 0;
   for (unsigned i = 0; i < nev; i++)
      n += evs[i].id == id && evs[i].ip == ip;
   return n;
}

/* A thread in the state g4_thread_init() documents (the P1 function is
 * not used here).
 */
static struct g4_thread *
thread_new(struct g4_env *env, const struct g4_kernel *k)
{
   struct g4_thread *t = calloc(1, sizeof(*t));
   for (unsigned r = 0; r < G4_NUM_MRF; r++) {
      for (unsigned b = 0; b < 32; b++) {
         t->mrf_track[r].pending_ip[b] = G4_MRF_NO_WRITER;
         t->mrf_track[r].last_writer_ip[b] = G4_MRF_NO_WRITER;
      }
      t->mrf_track[r].last_send_ip = G4_MRF_NO_WRITER;
   }
   t->imask = t->lmask = t->cmask = 0xffff;
   t->dmask = t->amask = 0x00ff;
   t->env = env;
   t->kernel = k;
   t->stage = G4_STAGE_FS;
   t->dispatch_width = 8;
   t->step_limit = env->step_limit;
   return t;
}

/* ------------------------------------------------------------------------
 * Instruction builders
 * ------------------------------------------------------------------------ */

static struct g4_operand
op_null(void)
{
   struct g4_operand o;
   memset(&o, 0, sizeof(o));
   o.file = ELK_ARCHITECTURE_REGISTER_FILE;
   o.nr = ELK_ARF_NULL;
   o.type = ELK_REGISTER_TYPE_F;
   o.hstride = 1;
   return o;
}

static struct g4_operand
op_grf(unsigned nr, unsigned subnr, enum elk_reg_type type, unsigned v,
       unsigned w, unsigned h)
{
   struct g4_operand o = op_null();
   o.file = ELK_GENERAL_REGISTER_FILE;
   o.nr = nr;
   o.subnr = subnr;
   o.type = type;
   o.vstride = v;
   o.width = w;
   o.hstride = h;
   return o;
}

static struct g4_operand
op_mrf(unsigned nr, unsigned subnr, enum elk_reg_type type)
{
   struct g4_operand o = op_null();
   o.file = ELK_MESSAGE_REGISTER_FILE;
   o.nr = nr;
   o.subnr = subnr;
   o.type = type;
   o.hstride = 1;
   return o;
}

static struct g4_operand
op_imm(enum elk_reg_type type, uint32_t v)
{
   struct g4_operand o = op_null();
   o.file = ELK_IMMEDIATE_VALUE;
   o.type = type;
   o.imm = v;
   return o;
}

static struct g4_operand
op_arf(unsigned nr, enum elk_reg_type type)
{
   struct g4_operand o = op_null();
   o.nr = nr;
   o.type = type;
   return o;
}

static uint8_t
hw_opcode_of(enum elk_opcode op)
{
   const struct elk_opcode_desc *d = elk_opcode_desc(&isa, op);
   return d != NULL ? (uint8_t)d->hw : 0;
}

static struct g4_insn
mk(enum elk_opcode op, unsigned exec, struct g4_operand dst,
   struct g4_operand s0, struct g4_operand s1)
{
   struct g4_insn in;
   memset(&in, 0, sizeof(in));
   in.opcode = op;
   in.hw_opcode = hw_opcode_of(op);
   in.exec_size = exec;
   in.access_mode = ELK_ALIGN_1;
   in.compression = ELK_COMPRESSION_NONE;
   in.pred_ctrl = ELK_PREDICATE_NONE;
   in.num_srcs = 2;
   in.dst = dst;
   in.src[0] = s0;
   in.src[1] = s1;
   in.length = 16;
   return in;
}

static struct g4_insn
mk_send(unsigned exec, unsigned mrf, unsigned sfid, uint32_t fc,
        unsigned mlen, unsigned rlen, bool eot, struct g4_operand dst,
        struct g4_operand src0)
{
   struct g4_insn in = mk(ELK_OPCODE_SEND, exec, dst, src0, op_imm(ELK_REGISTER_TYPE_UD, 0));
   in.sfid = sfid;
   in.send_mrf = mrf;
   in.cmod = mrf;
   in.mlen = mlen;
   in.rlen = rlen;
   in.eot = eot;
   in.send_desc = (fc & 0xffff) | (rlen << 16) | (mlen << 20);
   return in;
}

static struct g4_insn
mk_flow(enum elk_opcode op, int jump, unsigned pop)
{
   struct g4_insn in = mk(op, 8, op_arf(ELK_ARF_IP, ELK_REGISTER_TYPE_D),
                          op_arf(ELK_ARF_IP, ELK_REGISTER_TYPE_D),
                          op_imm(ELK_REGISTER_TYPE_D, 0));
   in.jump_count = (int16_t)jump;
   in.pop_count = (uint8_t)pop;
   if (op == ELK_OPCODE_IF || op == ELK_OPCODE_IFF || op == ELK_OPCODE_WHILE ||
       op == ELK_OPCODE_BREAK)
      in.pred_ctrl = ELK_PREDICATE_NORMAL;
   return in;
}

/* The RT write that ends most test kernels: send(8) 1 null g0, mlen 1. */
static struct g4_insn
mk_eot(void)
{
   return mk_send(8, 1, ELK_SFID_DATAPORT_WRITE, 0x4c00, 1, 0, true,
                  op_null(), op_grf(0, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1));
}

/* A kernel under construction. */
struct kb {
   struct g4_insn insns[128];
   unsigned n;
   uint32_t ip;
   uint8_t code[128 * 16];
   int32_t ip_to_index[128 * 2];
   struct g4_kernel k;
};

static void
kb_init(struct kb *b)
{
   memset(b, 0, sizeof(*b));
}

/* Appends in with length 16 or 8 (compacted); returns its IP. */
static uint32_t
kb_add(struct kb *b, struct g4_insn in, unsigned len)
{
   in.ip = b->ip;
   in.length = (uint8_t)len;
   b->insns[b->n++] = in;
   b->ip += len;
   return in.ip;
}

static struct g4_kernel *
kb_finish(struct kb *b, enum g4_stage stage)
{
   for (unsigned i = 0; i < ARRAY_SIZE(b->ip_to_index); i++)
      b->ip_to_index[i] = -1;
   memset(b->code, 0, sizeof(b->code));
   for (unsigned i = 0; i < b->n; i++) {
      const struct g4_insn *in = &b->insns[i];
      b->ip_to_index[in->ip / 8] = (int32_t)i;
      /* Raw words: what the driver-scan re-implementation reads (opcode
       * bits 6:0, CmptCtrl bit 29).  Full raw instructions only where a
       * test sets in->raw (ELK_VALIDATE).
       */
      uint32_t w0 = in->hw_opcode | (in->length == 8 ? 1u << 29 : 0);
      memcpy(b->code + in->ip, &w0, 4);
   }
   memset(&b->k, 0, sizeof(b->k));
   b->k.devinfo = &devinfo;
   b->k.isa = &isa;
   b->k.stage = stage;
   b->k.code = b->code;
   b->k.size = b->ip;
   b->k.ip_to_index = b->ip_to_index;
   b->k.insns = b->insns;
   b->k.num_insns = b->n;
   return &b->k;
}

static void
lint(struct g4_env *env, const struct g4_kernel *k, bool driver_scan)
{
   struct g4_lint_options opt = { .driver_scan = driver_scan };
   counts_clear(env);
   const enum g4_status s = g4_lint_kernel(k, env, &opt);
   T(s == G4_OK, "g4_lint_kernel: %s", g4_status_name(s));
}

/* ------------------------------------------------------------------------
 * Tables, reports, allow lists, quirks
 * ------------------------------------------------------------------------ */

static void
test_tables(void)
{
   struct g4_env env;
   env_reset(&env);

   T(g4_check_from_name("MRF_CLOBBER") == G4_CHECK_MRF_CLOBBER, "from_name");
   T(g4_check_from_name("NOPE") == G4_CHECK_COUNT, "from_name unknown");
   T(g4_check_info(G4_CHECK_HANG)->severity == G4_SEV_FATAL, "HANG is FATAL");
   T(g4_check_info(G4_CHECK_COUNT) == NULL, "info out of range");
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++)
      T(g4_check_from_name(g4_check_info((enum g4_check)i)->name) == (enum g4_check)i,
        "round trip %u", i);

   /* g4_report: counting, allow list, stop rules. */
   T(!g4_report(&env, G4_CHECK_MRF_CLOBBER, NULL, NULL, 0x80, -1, "x"),
     "ERROR does not stop without stop_on_error");
   T(env.count[G4_CHECK_MRF_CLOBBER] == 1 && nev == 1, "counted and passed on");
   T(g4_report(&env, G4_CHECK_HANG, NULL, NULL, 0, -1, "x"), "FATAL stops");
   env.stop_on_error = true;
   T(g4_report(&env, G4_CHECK_MRF_CLOBBER, NULL, NULL, 0x90, -1, "x"),
     "ERROR stops with stop_on_error");
   T(!g4_report(&env, G4_CHECK_F01_USED, NULL, NULL, 0x90, -1, "x"),
     "WARN never stops");
   env.stop_on_error = false;

   counts_clear(&env);
   T(g4_allow_parse(&env, "MRF_CLOBBER@ip=0x80") == G4_OK, "allow with ip");
   T(g4_allow_parse(&env, " GRF_UNINIT ") == G4_OK, "allow without ip");
   T(g4_allow_parse(&env, "NOT_A_CHECK") == G4_ERR_INVALID, "allow bad name");
   T(g4_allow_parse(&env, "MRF_CLOBBER@0x80") == G4_ERR_INVALID, "allow bad ip syntax");
   T(env.num_allow == 2, "two allow entries");
   g4_report(&env, G4_CHECK_MRF_CLOBBER, NULL, NULL, 0x80, -1, "x");
   g4_report(&env, G4_CHECK_MRF_CLOBBER, NULL, NULL, 0x90, -1, "x");
   g4_report(&env, G4_CHECK_GRF_UNINIT, NULL, NULL, 0x10, -1, "x");
   T(env.allowed[G4_CHECK_MRF_CLOBBER] == 1 && env.count[G4_CHECK_MRF_CLOBBER] == 1,
     "ip-specific allow");
   T(env.allowed[G4_CHECK_GRF_UNINIT] == 1 && env.count[G4_CHECK_GRF_UNINIT] == 0,
     "any-ip allow");
   T(nev == 1, "allowed events are not passed to the sink");
   env.num_allow = 0;
   g4_allow_parse(&env, "HANG");
   T(!g4_report(&env, G4_CHECK_HANG, NULL, NULL, 0, -1, "x"),
     "an allowed event never stops");
   for (unsigned i = 0; i < G4_MAX_ALLOW; i++)
      g4_allow_parse(&env, "HANG");
   T(g4_allow_parse(&env, "HANG") == G4_ERR_INVALID, "full allow list");
}

static void
test_quirks(void)
{
   struct g4_quirks q;
   char err[128] = "";
   g4_quirks_set_defaults(&q);
   T(q.math_scalar_group && !q.flag_write_all && !q.math_log2_zero_nan &&
     !q.math_cos_zero_is_zero && !q.math_idiv_zero_poison && q.fp_round_toward_zero &&
     q.nan_canonical, "defaults");
   for (unsigned i = 0; i < G4_QUIRK_COUNT; i++) {
      const struct g4_quirk_desc *d = g4_quirk_info((enum g4_quirk)i);
      T(d != NULL && g4_quirk_get(&q, (enum g4_quirk)i) == d->default_on,
        "default of %s", d ? d->name : "?");
      T(!(d->evidence == G4_EV_GUESS && d->default_on), "no GUESS default on");
   }
   T(g4_quirks_parse(&q, " +flag_write_all , -math_scalar_group,math_fuzz", err,
                     sizeof(err)) == G4_OK, "parse");
   T(q.flag_write_all && !q.math_scalar_group && q.math_fuzz, "parse applied");
   const struct g4_quirks before = q;
   T(g4_quirks_parse(&q, "-flag_write_all,+no_such", err, sizeof(err)) ==
        G4_ERR_INVALID && strstr(err, "no_such") != NULL, "unknown quirk");
   T(memcmp(&q, &before, sizeof(q)) == 0, "unchanged on error");
   T(g4_quirks_parse(&q, NULL, err, sizeof(err)) == G4_OK &&
     g4_quirks_parse(&q, "", err, sizeof(err)) == G4_OK, "empty spec");
   g4_quirk_set(&q, G4_QUIRK_math_fuzz, false);
   T(!q.math_fuzz && !g4_quirk_get(&q, G4_QUIRK_math_fuzz), "set/get");
   T(g4_quirk_info(G4_QUIRK_COUNT) == NULL, "info out of range");
}

/* ------------------------------------------------------------------------
 * Checker hooks
 * ------------------------------------------------------------------------ */

static void
test_grf_flag_acc(void)
{
   struct g4_env env;
   env_reset(&env);
   struct kb *b = calloc(1, sizeof(*b));
   kb_init(b);
   struct g4_kernel *k = kb_finish(b, G4_STAGE_FS);
   k->grf_count = 32;
   struct g4_thread *t = thread_new(&env, k);
   struct g4_insn add = mk(ELK_OPCODE_ADD, 8,
                           op_grf(4, 0, ELK_REGISTER_TYPE_F, 0, 0, 1),
                           op_grf(2, 0, ELK_REGISTER_TYPE_F, 8, 8, 1),
                           op_grf(3, 0, ELK_REGISTER_TYPE_F, 8, 8, 1));
   add.ip = 0x40;

   /* GRF_UNINIT */
   g4_chk_read(t, &add, 0, 2, 0xffffffff, NULL, NULL);
   T(env.count[G4_CHECK_GRF_UNINIT] == 1 && fired_at(G4_CHECK_GRF_UNINIT, 0x40) == 1,
     "GRF_UNINIT fires");
   counts_clear(&env);
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 2, 0xffffffff, 0, 0, 0);
   g4_chk_read(t, &add, 0, 2, 0xffffffff, NULL, NULL);
   g4_chk_read(t, &add, 0, 3, 0x0000000f, NULL, NULL);
   T(env.count[G4_CHECK_GRF_UNINIT] == 1, "GRF_UNINIT quiet on written bytes, fires on g3");
   counts_clear(&env);
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 3, 0x0000000f, 0, 0, 0);
   g4_chk_read(t, &add, 1, 3, 0x0000000f, NULL, NULL);
   T(env.count[G4_CHECK_GRF_UNINIT] == 0, "GRF_UNINIT quiet");

   /* GRF_RANGE */
   counts_clear(&env);
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 40, 0xf, 0, 0, 0);
   T(env.count[G4_CHECK_GRF_RANGE] == 1, "GRF_RANGE fires (g40 of 32)");
   counts_clear(&env);
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 31, 0xf, 0, 0, 0);
   T(env.count[G4_CHECK_GRF_RANGE] == 0, "GRF_RANGE quiet (g31 of 32)");

   /* poison */
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 5, 0xff, 0x0f, 0, 0);
   uint32_t poison = 0;
   g4_chk_read(t, &add, 0, 5, 0xff, &poison, NULL);
   T(poison == 0x0f && g4_poison_test(t, ELK_GENERAL_REGISTER_FILE, 5, 0xff) == 0x0f,
     "poison stored and returned");
   g4_poison_grf(t, 5, 0xf0);
   T(g4_poison_test(t, ELK_GENERAL_REGISTER_FILE, 5, 0xff) == 0xff, "g4_poison_grf");
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 5, 0xff, 0, 0, 0);
   T(g4_poison_test(t, ELK_GENERAL_REGISTER_FILE, 5, 0xff) == 0, "overwrite clears poison");

   /* FLAG_UNINIT */
   counts_clear(&env);
   g4_chk_flag_read(t, &add, 0, 0x00ff);
   T(env.count[G4_CHECK_FLAG_UNINIT] == 1, "FLAG_UNINIT fires");
   counts_clear(&env);
   g4_chk_flag_write(t, 0, 0x00ff);
   g4_chk_flag_read(t, &add, 0, 0x00ff);
   T(env.count[G4_CHECK_FLAG_UNINIT] == 0, "FLAG_UNINIT quiet after a write");
   g4_chk_flag_read(t, &add, 1, 0x0001);
   T(env.count[G4_CHECK_FLAG_UNINIT] == 1, "f0.1 tracked separately");

   /* ACC_UNINIT, ACC_DISABLED_CHANNEL */
   counts_clear(&env);
   g4_chk_acc_read(t, &add, 0, 0x00ff);
   T(env.count[G4_CHECK_ACC_UNINIT] == 1, "ACC_UNINIT fires");
   counts_clear(&env);
   g4_chk_acc_write(t, 0, 0x00ff, 0x000f);
   g4_chk_acc_read(t, &add, 0, 0x000f);
   T(env.count[G4_CHECK_ACC_UNINIT] == 0 &&
     env.count[G4_CHECK_ACC_DISABLED_CHANNEL] == 0, "acc quiet on enabled channels");
   g4_chk_acc_read(t, &add, 0, 0x00f0);
   T(env.count[G4_CHECK_ACC_DISABLED_CHANNEL] == 1, "ACC_DISABLED_CHANNEL fires");
   counts_clear(&env);
   g4_chk_acc_write(t, 0, 0x00f0, 0x00f0);
   g4_chk_acc_read(t, &add, 0, 0x00ff);
   T(env.count[G4_CHECK_ACC_DISABLED_CHANNEL] == 0, "rewrite enabled: quiet");

   /* CMP_HIGH_BITS */
   struct g4_insn cmp = mk(ELK_OPCODE_CMP, 8, op_grf(6, 0, ELK_REGISTER_TYPE_D, 0, 0, 1),
                           op_grf(2, 0, ELK_REGISTER_TYPE_F, 8, 8, 1),
                           op_grf(3, 0, ELK_REGISTER_TYPE_F, 8, 8, 1));
   g4_chk_write(t, &cmp, ELK_GENERAL_REGISTER_FILE, 6, 0xffffffff, 0, 0, G4_WR_CMP);
   struct g4_insn iadd = mk(ELK_OPCODE_ADD, 8, op_grf(7, 0, ELK_REGISTER_TYPE_D, 0, 0, 1),
                            op_grf(6, 0, ELK_REGISTER_TYPE_D, 8, 8, 1),
                            op_imm(ELK_REGISTER_TYPE_D, 1));
   struct g4_insn and1 = mk(ELK_OPCODE_AND, 8, op_grf(7, 0, ELK_REGISTER_TYPE_D, 0, 0, 1),
                            op_grf(6, 0, ELK_REGISTER_TYPE_D, 8, 8, 1),
                            op_imm(ELK_REGISTER_TYPE_D, 1));
   struct g4_insn rawmov = mk(ELK_OPCODE_MOV, 8, op_grf(8, 0, ELK_REGISTER_TYPE_UD, 0, 0, 1),
                              op_grf(6, 0, ELK_REGISTER_TYPE_D, 8, 8, 1), op_null());
   struct g4_insn cvt = mk(ELK_OPCODE_MOV, 8, op_grf(9, 0, ELK_REGISTER_TYPE_F, 0, 0, 1),
                           op_grf(8, 0, ELK_REGISTER_TYPE_D, 8, 8, 1), op_null());
   counts_clear(&env);
   g4_chk_read(t, &iadd, 0, 6, 0xffffffff, NULL, NULL);
   T(env.count[G4_CHECK_CMP_HIGH_BITS] == 1, "CMP_HIGH_BITS fires on add");
   counts_clear(&env);
   g4_chk_read(t, &and1, 0, 6, 0xffffffff, NULL, NULL);
   uint32_t taint = 0;
   g4_chk_read(t, &rawmov, 0, 6, 0xffffffff, NULL, &taint);
   T(env.count[G4_CHECK_CMP_HIGH_BITS] == 0 && taint == 0xffffffff,
     "CMP_HIGH_BITS quiet on and-1 and raw move");
   g4_chk_write(t, &rawmov, ELK_GENERAL_REGISTER_FILE, 8, 0xffffffff, 0, taint,
                G4_WR_RAWMOVE);
   g4_chk_read(t, &cvt, 0, 8, 0xffffffff, NULL, NULL);
   T(env.count[G4_CHECK_CMP_HIGH_BITS] == 1, "taint carried by the raw move");
   counts_clear(&env);
   g4_chk_write(t, &add, ELK_GENERAL_REGISTER_FILE, 8, 0xffffffff, 0, 0, 0);
   g4_chk_read(t, &cvt, 0, 8, 0xffffffff, NULL, NULL);
   T(env.count[G4_CHECK_CMP_HIGH_BITS] == 0, "other writes clear the taint");

   free(t);
   free(b);
}

static struct g4_msg
msg_of(const struct g4_insn *in, uint16_t emask, const g4_reg *payload,
       const uint32_t *def, const uint32_t *poison)
{
   struct g4_msg m;
   memset(&m, 0, sizeof(m));
   m.sfid = in->sfid;
   m.mlen = in->mlen;
   m.rlen = in->rlen;
   m.desc = in->send_desc;
   m.eot = in->eot;
   m.ip = in->ip;
   m.base_mrf = in->send_mrf;
   m.dst_nr = in->dst.nr;
   m.exec_size = in->exec_size;
   m.emask = emask;
   m.payload = payload;
   m.payload_def = def;
   m.payload_poison = poison;
   return m;
}

/* The runtime form of the MRF checks: writes and sends as P1 reports
 * them, on the instruction sequences of artifacts/m6/m14/fs-before-*.txt.
 */
static void
test_mrf_runtime(void)
{
   struct g4_env env;
   env_reset(&env);
   struct kb *b = calloc(1, sizeof(*b));
   kb_init(b);
   struct g4_kernel *k = kb_finish(b, G4_STAGE_FS);
   struct g4_thread *t = thread_new(&env, k);
   t->dmask = t->amask = 0xffff;

   struct g4_insn hdr = mk(ELK_OPCODE_MOV, 8, op_mrf(14, 0, ELK_REGISTER_TYPE_UD),
                           op_grf(0, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1), op_null());
   struct g4_insn fix = mk(ELK_OPCODE_MOV, 1, op_mrf(14, 8, ELK_REGISTER_TYPE_UD),
                           op_imm(ELK_REGISTER_TYPE_UD, 0), op_null());
   struct g4_insn shl = mk(ELK_OPCODE_SHL, 16, op_mrf(14, 0, ELK_REGISTER_TYPE_D),
                           op_grf(4, 0, ELK_REGISTER_TYPE_D, 0, 1, 0),
                           op_imm(ELK_REGISTER_TYPE_UD, 4));
   shl.compression = ELK_COMPRESSION_COMPRESSED;
   struct g4_insn rd = mk_send(16, 14, ELK_SFID_DATAPORT_READ, 0x0304, 1, 2, false,
                               op_grf(4, 0, ELK_REGISTER_TYPE_UW, 0, 0, 1), op_null());
   struct g4_insn ld = mk_send(16, 13, ELK_SFID_SAMPLER, 0x3002, 3, 8, false,
                               op_grf(8, 0, ELK_REGISTER_TYPE_UW, 0, 0, 1),
                               op_grf(0, 0, ELK_REGISTER_TYPE_F, 8, 8, 1));
   hdr.ip = 0x80;
   fix.ip = 0x90;
   shl.ip = 0x70;
   rd.ip = 0xa0;
   ld.ip = 0xc0;

   /* Header fix-up idiom alone: quiet. */
   g4_chk_write(t, &hdr, ELK_MESSAGE_REGISTER_FILE, 14, 0xffffffff, 0, 0, G4_WR_R0COPY);
   g4_chk_write(t, &fix, ELK_MESSAGE_REGISTER_FILE, 14, 0x00000f00, 0, 0, 0);
   T(env.count[G4_CHECK_MRF_CLOBBER] == 0, "MRF_CLOBBER quiet on mov m14,g0; mov m14.2,0");
   g4_reg pl[16];
   uint32_t def[16], poi[16];
   memset(pl, 0, sizeof(pl));
   memset(poi, 0, sizeof(poi));
   for (unsigned i = 0; i < 16; i++)
      def[i] = 0xffffffff;
   struct g4_msg m = msg_of(&rd, 0xffff, pl, def, poi);
   g4_chk_send(t, &rd, &m);
   T(env.count[G4_CHECK_MRF_UNINIT] == 0 && env.count[G4_CHECK_SEND_DESC] == 0,
     "uniform pull send quiet");

   /* The hazard: shl(16) m14 (pending), then the header overwrites it. */
   counts_clear(&env);
   g4_chk_write(t, &shl, ELK_MESSAGE_REGISTER_FILE, 14, 0xffffffff, 0, 0, 0);
   g4_chk_write(t, &shl, ELK_MESSAGE_REGISTER_FILE, 15, 0xffffffff, 0, 0, 0);
   g4_chk_write(t, &hdr, ELK_MESSAGE_REGISTER_FILE, 14, 0xffffffff, 0, 0, G4_WR_R0COPY);
   g4_chk_write(t, &fix, ELK_MESSAGE_REGISTER_FILE, 14, 0x00000f00, 0, 0, 0);
   T(env.count[G4_CHECK_MRF_CLOBBER] == 1 && fired_at(G4_CHECK_MRF_CLOBBER, 0x80) == 1,
     "MRF_CLOBBER fires once, at the mov(8) m14, g0");
   m = msg_of(&rd, 0xffff, pl, def, poi);
   g4_chk_send(t, &rd, &m);

   /* MRF_STALE: the sampler ld then reads m14, last consumed by the data
    * port read and not rewritten.
    */
   counts_clear(&env);
   g4_chk_write(t, &ld, ELK_MESSAGE_REGISTER_FILE, 13, 0xffffffff, 0, 0,
                G4_WR_IMPLIED | G4_WR_R0COPY);
   m = msg_of(&ld, 0xffff, pl, def, poi);
   g4_chk_send(t, &ld, &m);
   T(env.count[G4_CHECK_MRF_STALE] == 1 && fired_at(G4_CHECK_MRF_STALE, 0xc0) == 1,
     "MRF_STALE fires");
   T(env.count[G4_CHECK_MRF_CLOBBER] == 0, "implied move is exempt");

   /* The fixed order: offsets written right before the ld. */
   counts_clear(&env);
   struct g4_insn mov16 = mk(ELK_OPCODE_MOV, 16, op_mrf(14, 0, ELK_REGISTER_TYPE_UD),
                             op_grf(6, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1), op_null());
   mov16.ip = 0xb0;
   g4_chk_write(t, &mov16, ELK_MESSAGE_REGISTER_FILE, 14, 0xffffffff, 0, 0, 0);
   g4_chk_write(t, &mov16, ELK_MESSAGE_REGISTER_FILE, 15, 0xffffffff, 0, 0, 0);
   g4_chk_write(t, &ld, ELK_MESSAGE_REGISTER_FILE, 13, 0xffffffff, 0, 0,
                G4_WR_IMPLIED | G4_WR_R0COPY);
   m = msg_of(&ld, 0xffff, pl, def, poi);
   g4_chk_send(t, &ld, &m);
   T(env.count[G4_CHECK_MRF_STALE] == 0 && env.count[G4_CHECK_MRF_CLOBBER] == 0,
     "MRF_STALE and MRF_CLOBBER quiet on the patched order");

   /* A predicated overwrite is a merge, the same instruction again is not
    * a clobber.
    */
   counts_clear(&env);
   struct g4_insn a1 = mk(ELK_OPCODE_MOV, 8, op_mrf(2, 0, ELK_REGISTER_TYPE_F),
                          op_grf(10, 0, ELK_REGISTER_TYPE_F, 8, 8, 1), op_null());
   struct g4_insn a2 = a1;
   a1.ip = 0x100;
   a2.ip = 0x110;
   a2.pred_ctrl = ELK_PREDICATE_NORMAL;
   g4_chk_write(t, &a1, ELK_MESSAGE_REGISTER_FILE, 2, 0xffffffff, 0, 0, 0);
   g4_chk_write(t, &a2, ELK_MESSAGE_REGISTER_FILE, 2, 0x000000ff, 0, 0, 0);
   g4_chk_write(t, &a2, ELK_MESSAGE_REGISTER_FILE, 2, 0x000000ff, 0, 0, 0);
   T(env.count[G4_CHECK_MRF_CLOBBER] == 0, "predicated merge quiet");

   /* MRF_UNINIT: a math send whose operand has an undefined channel. */
   counts_clear(&env);
   struct g4_insn inv = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_INV, 1, 1, false,
                                op_grf(20, 0, ELK_REGISTER_TYPE_F, 0, 0, 1), op_null());
   inv.ip = 0x120;
   uint32_t d1[1] = { 0x0fffffff };
   m = msg_of(&inv, 0x00ff, pl, d1, poi);
   g4_chk_send(t, &inv, &m);
   T(env.count[G4_CHECK_MRF_UNINIT] == 1, "MRF_UNINIT fires (channel 7 undefined)");
   counts_clear(&env);
   m = msg_of(&inv, 0x007f, pl, d1, poi);
   g4_chk_send(t, &inv, &m);
   T(env.count[G4_CHECK_MRF_UNINIT] == 0, "MRF_UNINIT quiet (channel 7 disabled)");
   /* Scalar structure reads channel 0 of each group only. */
   struct g4_insn invs = inv;
   invs.send_desc |= 0x80;
   uint32_t d2[1] = { 0x000f000f };
   m = msg_of(&invs, 0x00ff, pl, d2, poi);
   g4_chk_send(t, &invs, &m);
   T(env.count[G4_CHECK_MRF_UNINIT] == 0, "MRF_UNINIT scalar: channels 0 and 4 only");

   /* MRF_WRAP, SEND_DESC, SEND_EOT_DST at run time. */
   counts_clear(&env);
   struct g4_insn wrap = mk_send(8, 15, ELK_SFID_URB, 0xc000, 2, 0, false, op_null(),
                                 op_grf(0, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1));
   m = msg_of(&wrap, 0x00ff, pl, def, poi);
   g4_chk_send(t, &wrap, &m);
   T(env.count[G4_CHECK_MRF_WRAP] == 1, "MRF_WRAP fires (m15 + 2)");
   counts_clear(&env);
   wrap.send_mrf = 14;
   m = msg_of(&wrap, 0x00ff, pl, def, poi);
   g4_chk_send(t, &wrap, &m);
   T(env.count[G4_CHECK_MRF_WRAP] == 0, "MRF_WRAP quiet (m14 + 2)");

   counts_clear(&env);
   struct g4_insn pow1 = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_POW, 1, 1, false,
                                 op_grf(20, 0, ELK_REGISTER_TYPE_F, 0, 0, 1), op_null());
   m = msg_of(&pow1, 0x00ff, pl, def, poi);
   g4_chk_send(t, &pow1, &m);
   T(env.count[G4_CHECK_SEND_DESC] == 1, "SEND_DESC fires (pow with mlen 1)");
   counts_clear(&env);
   struct g4_insn pow2 = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_POW, 2, 1, false,
                                 op_grf(20, 0, ELK_REGISTER_TYPE_F, 0, 0, 1), op_null());
   m = msg_of(&pow2, 0x00ff, pl, def, poi);
   g4_chk_send(t, &pow2, &m);
   T(env.count[G4_CHECK_SEND_DESC] == 0, "SEND_DESC quiet (pow mlen 2 rlen 1)");

   counts_clear(&env);
   struct g4_insn eotbad = mk_send(8, 1, ELK_SFID_DATAPORT_WRITE, 0x4c00, 1, 0, true,
                                   op_grf(30, 0, ELK_REGISTER_TYPE_UW, 0, 0, 1),
                                   op_grf(0, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1));
   m = msg_of(&eotbad, 0x00ff, pl, def, poi);
   g4_chk_send(t, &eotbad, &m);
   T(env.count[G4_CHECK_SEND_EOT_DST] == 1, "SEND_EOT_DST fires (non-null dst)");
   counts_clear(&env);
   struct g4_insn eotok = mk_eot();
   m = msg_of(&eotok, 0x00ff, pl, def, poi);
   g4_chk_send(t, &eotok, &m);
   T(env.count[G4_CHECK_SEND_EOT_DST] == 0, "SEND_EOT_DST quiet (null dst)");

   free(t);
   free(b);
}

static void
test_eot(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   g4_chk_eot(t);
   T(env.count[G4_CHECK_MASKSTACK_AT_EOT] == 0 && env.count[G4_CHECK_AMASK_AT_EOT] == 0,
     "clean EOT quiet");
   t->lstack[3] = 2;
   t->lmsd = 2;
   t->lmask = 0xfff7;
   g4_chk_eot(t);
   T(env.count[G4_CHECK_MASKSTACK_AT_EOT] == 1, "MASKSTACK_AT_EOT fires (loop entries left)");
   counts_clear(&env);
   t->lstack[3] = 0;
   t->lmsd = 0;
   t->lmask = 0xffff;
   t->halted = true;
   t->amask = 0x000f;
   g4_chk_eot(t);
   T(env.count[G4_CHECK_AMASK_AT_EOT] == 1 && env.count[G4_CHECK_MASKSTACK_AT_EOT] == 0,
     "AMASK_AT_EOT fires (not restored after halt)");
   counts_clear(&env);
   t->amask = t->dmask;
   g4_chk_eot(t);
   T(env.count[G4_CHECK_AMASK_AT_EOT] == 0, "AMASK_AT_EOT quiet (mov amask, sr0.1)");
   free(t);
}

/* ------------------------------------------------------------------------
 * Extended math
 * ------------------------------------------------------------------------ */

static uint32_t
fu(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   return u;
}

static float
uf(uint32_t u)
{
   float f;
   memcpy(&f, &u, 4);
   return f;
}

struct math_run {
   struct g4_msg m;
   g4_reg pl[2];
   uint32_t def[2], poi[2];
   enum g4_status status;
};

static void
math(struct g4_thread *t, struct math_run *r, uint32_t fc, unsigned exec,
     uint16_t emask, unsigned mlen, unsigned rlen, const uint32_t *op0,
     const uint32_t *op1, bool alt)
{
   memset(r, 0, sizeof(*r));
   for (unsigned l = 0; l < 8; l++) {
      r->pl[0].ud[l] = op0[l];
      if (op1 != NULL)
         r->pl[1].ud[l] = op1[l];
   }
   r->def[0] = r->def[1] = 0xffffffff;
   r->m.sfid = ELK_SFID_MATH;
   r->m.mlen = mlen;
   r->m.rlen = rlen;
   r->m.desc = fc | (rlen << 16) | (mlen << 20);
   r->m.ip = 0x40;
   r->m.base_mrf = 2;
   r->m.dst_nr = 20;
   r->m.exec_size = exec;
   r->m.emask = emask;
   r->m.fp_alt = alt;
   r->m.payload = r->pl;
   r->m.payload_def = r->def;
   r->m.payload_poison = r->poi;
   r->status = g4_sf_math(t, &r->m);
}

static bool
same_bits(float got, float want)
{
   if (isnan(want))
      return isnan(got);
   return fu(got) == fu(want);
}

static void
expect_f(const struct math_run *r, unsigned reg, const float *want, unsigned n,
         const char *what)
{
   T(r->status == G4_OK, "%s: status %s", what, g4_status_name(r->status));
   for (unsigned l = 0; l < n; l++) {
      const float got = uf(r->m.response[reg].ud[l]);
      T(same_bits(got, want[l]), "%s: ch %u = %a (%g), expected %a (%g)", what,
        l, (double)got, (double)got, (double)want[l], (double)want[l]);
   }
}

static void
expect_u(const struct math_run *r, unsigned reg, const uint32_t *want,
         unsigned n, const char *what)
{
   T(r->status == G4_OK, "%s: status %s", what, g4_status_name(r->status));
   for (unsigned l = 0; l < n; l++)
      T(r->m.response[reg].ud[l] == want[l], "%s: ch %u = 0x%08x, expected 0x%08x",
        what, l, r->m.response[reg].ud[l], want[l]);
}

static void
test_math_functions(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   struct math_run r;
   const float inf = INFINITY, nan = NAN;
   const uint32_t denorm = 0x00000400; /* positive denormal */

   {  /* INV (6.3.1) */
      const uint32_t a[8] = { fu(2), fu(4), fu(-0.5f), fu(0.0f), fu(-0.0f), fu(inf),
                              fu(-inf), fu(nan) };
      const float w[8] = { 0.5f, 0.25f, -2.0f, inf, -inf, 0.0f, -0.0f, nan };
      math(t, &r, ELK_MATH_FUNCTION_INV, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, w, 8, "inv ieee");
      T(r.m.response_def[0] == 0xffffffff && r.m.response_poison[0] == 0, "inv def");
      const float wa[8] = { 0.5f, 0.25f, -2.0f, FLT_MAX, -FLT_MAX, 0.0f, -0.0f, nan };
      math(t, &r, ELK_MATH_FUNCTION_INV, 8, 0xff, 1, 1, a, NULL, true);
      expect_f(&r, 0, wa, 8, "inv alt");
      /* Partial precision is ignored in IEEE mode. */
      math(t, &r, ELK_MATH_FUNCTION_INV | 0x20, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, w, 8, "inv partial ieee");
   }
   {  /* LOG (6.3.2): -inf for +-0 and denormals (PRM, measured: probe
       * hw-math-a), NaN with the refuted quirk math_log2_zero_nan */
      const uint32_t a[8] = { fu(8), fu(1), fu(0.5f), fu(0.0f), fu(-1), fu(inf),
                              fu(-inf), denorm };
      const float wp[8] = { 3, 0, -1, -inf, nan, inf, nan, -inf };
      math(t, &r, ELK_MATH_FUNCTION_LOG, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, wp, 8, "log2 ieee, PRM and hardware (-inf)");
      T(r.m.response[0].ud[4] == 0xffc00000u, "log2(-1) is the canonical NaN");
      env.quirks.math_log2_zero_nan = true;
      const float w[8] = { 3, 0, -1, nan, nan, inf, nan, nan };
      math(t, &r, ELK_MATH_FUNCTION_LOG, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, w, 8, "log2 ieee, math_log2_zero_nan");
      env.quirks.math_log2_zero_nan = false;
      const uint32_t b[8] = { fu(-8), fu(0.0f), fu(-0.0f), fu(2), fu(4), fu(1), fu(1), fu(1) };
      const float wa[8] = { 3, -FLT_MAX, -FLT_MAX, 1, 2, 0, 0, 0 };
      math(t, &r, ELK_MATH_FUNCTION_LOG, 8, 0xff, 1, 1, b, NULL, true);
      expect_f(&r, 0, wa, 8, "log2 alt (abs)");
   }
   {  /* EXP (6.3.3) */
      const uint32_t a[8] = { fu(3), fu(0.0f), fu(-1), fu(-inf), fu(inf), fu(-0.0f),
                              fu(nan), fu(-130) };
      const float w[8] = { 8, 1, 0.5f, 0, inf, 1, nan, 0 };
      math(t, &r, ELK_MATH_FUNCTION_EXP, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, w, 8, "exp2 ieee (denormal result flushed)");
   }
   {  /* SQRT (6.3.4), RSQ (6.3.5) */
      const uint32_t a[8] = { fu(4), fu(0.0f), fu(-0.0f), fu(-4), fu(inf), fu(nan),
                              fu(0.25f), fu(-inf) };
      const float ws[8] = { 2, 0.0f, -0.0f, nan, inf, nan, 0.5f, nan };
      math(t, &r, ELK_MATH_FUNCTION_SQRT, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, ws, 8, "sqrt ieee");
      const float wsa[8] = { 2, 0.0f, 0.0f, 2, FLT_MAX, nan, 0.5f, FLT_MAX };
      math(t, &r, ELK_MATH_FUNCTION_SQRT, 8, 0xff, 1, 1, a, NULL, true);
      expect_f(&r, 0, wsa, 8, "sqrt alt");
      const float wr[8] = { 0.5f, inf, -inf, nan, 0.0f, nan, 2, nan };
      math(t, &r, ELK_MATH_FUNCTION_RSQ, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, wr, 8, "rsq ieee");
      const float wra[8] = { 0.5f, FLT_MAX, FLT_MAX, 0.5f, 0.0f, nan, 2, 0.0f };
      math(t, &r, ELK_MATH_FUNCTION_RSQ, 8, 0xff, 1, 1, a, NULL, true);
      expect_f(&r, 0, wra, 8, "rsq alt");
   }
   {  /* SIN, COS, SINCOS (6.3.7-6.3.9) */
      const uint32_t a[8] = { fu(0.0f), fu(-0.0f), fu(inf), fu(nan), fu(1.5f), fu(-2),
                              fu(3), fu(0.5f) };
      float ws[8], wc[8];
      for (unsigned l = 0; l < 8; l++) {
         ws[l] = (float)sin((double)uf(a[l]));
         wc[l] = (float)cos((double)uf(a[l]));
      }
      ws[0] = 0.0f; ws[1] = -0.0f; ws[2] = nan; ws[3] = nan;
      wc[0] = 1.0f; wc[1] = 1.0f; wc[2] = nan; wc[3] = nan;
      math(t, &r, ELK_MATH_FUNCTION_SIN, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, ws, 8, "sin");
      math(t, &r, ELK_MATH_FUNCTION_COS, 8, 0xff, 1, 1, a, NULL, false);
      expect_f(&r, 0, wc, 8, "cos");
      math(t, &r, ELK_MATH_FUNCTION_SINCOS, 8, 0xff, 1, 2, a, NULL, false);
      expect_f(&r, 0, ws, 8, "sincos sin");
      expect_f(&r, 1, wc, 8, "sincos cos");
      T(r.m.response_def[1] == 0xffffffff, "sincos second register defined");
      env.quirks.math_cos_zero_is_zero = true;
      math(t, &r, ELK_MATH_FUNCTION_COS, 8, 0x03, 1, 1, a, NULL, false);
      const float wz[2] = { 0.0f, -0.0f };
      expect_f(&r, 0, wz, 2, "cos(+-0) = +-0 with math_cos_zero_is_zero");
      math(t, &r, ELK_MATH_FUNCTION_COS, 8, 0x03, 1, 1, a, NULL, true);
      const float wo[2] = { 1, 1 };
      expect_f(&r, 0, wo, 2, "cos(+-0) = 1 in ALT mode");
      env.quirks.math_cos_zero_is_zero = false;
      env.quirks.math_trig_range_poison = true;
      const uint32_t big[8] = { fu(1000), fu(1), fu(1), fu(1), fu(1), fu(1), fu(1), fu(1) };
      math(t, &r, ELK_MATH_FUNCTION_SIN, 8, 0xff, 1, 1, big, NULL, false);
      T(r.m.response_poison[0] == 0x0000000f, "sin(1000) poisoned with math_trig_range_poison");
      env.quirks.math_trig_range_poison = false;
   }
   {  /* POW (6.3.6) */
      const uint32_t a[8] = { fu(2), fu(-2), fu(4), fu(0.0f), fu(2), fu(inf), fu(1), fu(8) };
      const uint32_t e[8] = { fu(3), fu(2), fu(0.5f), fu(0.0f), fu(-1), fu(1), fu(inf), fu(1.0f / 3) };
      math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, a, e, false);
      const float w[7] = { 8, 4, 2, nan, 0.5f, inf, 1 };
      expect_f(&r, 0, w, 7, "pow = exp2(e * log2|a|), pow(1, inf) = 1 (measured)");
      T(r.m.response_poison[0] == 0, "pow: specials modelled, not poisoned (0x%08x)",
        r.m.response_poison[0]);
      env.quirks.math_pow_special_poison = true;
      math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, a, e, false);
      T(r.m.response_poison[0] == 0x0ff0f000u,
        "pow: special operands poisoned, channels 3, 5, 6 (0x%08x)", r.m.response_poison[0]);
      env.quirks.math_pow_special_poison = false;
   }
   free(t);
}

static void
test_math_pow_poison(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   struct math_run r;
   const uint32_t a[8] = { fu(2), fu(0.0f), fu(INFINITY), fu(NAN), fu(2), fu(2), fu(2), fu(2) };
   const uint32_t e[8] = { fu(3), fu(1), fu(1), fu(1), fu(0.0f), fu(INFINITY), fu(NAN), fu(0.5f) };
   env.quirks.math_pow_special_poison = true;
   math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, a, e, false);
   T(r.status == G4_OK, "pow status");
   T(r.m.response_poison[0] == 0x0ffffff0u,
     "pow poison: channels 1-6 special, 0 and 7 not (got 0x%08x)", r.m.response_poison[0]);
   env.quirks.math_pow_special_poison = false;
   math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, a, e, false);
   T(r.m.response_poison[0] == 0, "pow not poisoned with the quirk off");

   /* math_pow_src1_scalar: the exponent of channel 0 for every channel. */
   env.quirks.math_pow_src1_scalar = true;
   const uint32_t b[8] = { fu(2), fu(2), fu(2), fu(2), fu(4), fu(4), fu(4), fu(4) };
   const uint32_t x[8] = { fu(1), fu(2), fu(3), fu(4), fu(1), fu(2), fu(3), fu(4) };
   math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, b, x, false);
   const float w[8] = { 2, 2, 2, 2, 4, 4, 4, 4 };
   expect_f(&r, 0, w, 8, "pow with math_pow_src1_scalar");
   env.quirks.math_pow_src1_scalar = false;
   math(t, &r, ELK_MATH_FUNCTION_POW, 8, 0xff, 2, 1, b, x, false);
   const float w2[8] = { 2, 4, 8, 16, 4, 16, 64, 256 };
   expect_f(&r, 0, w2, 8, "pow vector");
   free(t);
}

static void
test_math_int(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   struct math_run r;

   /* Operand 0 = denominator, operand 1 = numerator (payload table). */
   env.quirks.math_idiv_zero_poison = true;
   env.quirks.math_idiv_overflow_poison = true;
   const uint32_t den[8] = { 2, 2, (uint32_t)-2, (uint32_t)-2, 0, 0, (uint32_t)-1, 3 };
   const uint32_t num[8] = { 7, (uint32_t)-7, 7, (uint32_t)-7, 5, (uint32_t)-5,
                             0x80000000u, 0 };
   math(t, &r, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER | 0x10, 8, 0xff, 2, 2,
        den, num, false);
   /* 0x80000000 / -1 saturates (measured, probe hw-math-idiv). */
   const uint32_t q[8] = { 3, (uint32_t)-3, (uint32_t)-3, 3, 0x7fffffff, 0x80000000u,
                           0x7fffffffu, 0 };
   const uint32_t rm[8] = { 1, (uint32_t)-1, 1, (uint32_t)-1, 0x7fffffff, 0x80000000u, 0, 0 };
   expect_u(&r, 0, q, 8, "idiv signed quotient");
   expect_u(&r, 1, rm, 8, "idiv signed remainder");
   T(r.m.response_poison[0] == 0x0fff0000u && r.m.response_poison[1] == 0x0fff0000u,
     "idiv: by-zero and overflow channels poisoned (0x%08x)", r.m.response_poison[0]);

   math(t, &r, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT, 8, 0xff, 2, 1, den, num, false);
   T(r.m.response[0].ud[0] == 3 && r.m.response[0].ud[1] == 0x7ffffffcu &&
     r.m.response[0].ud[4] == 0xffffffffu && r.m.response[0].ud[5] == 0xffffffffu &&
     r.m.response[0].ud[6] == 0 && r.m.response[0].ud[2] == 0,
     "udiv quotient (unsigned; /0 = 0xffffffff)");
   T(r.m.response_poison[0] == 0x00ff0000u, "udiv /0 poisoned only");
   math(t, &r, ELK_MATH_FUNCTION_INT_DIV_REMAINDER, 8, 0xff, 2, 1, den, num, false);
   T(r.m.response[0].ud[0] == 1 && r.m.response[0].ud[1] == 0xfffffff9u % 2 &&
     r.m.response[0].ud[2] == 7 && r.m.response[0].ud[4] == 0xffffffffu,
     "udiv remainder");
   env.quirks.math_idiv_zero_poison = false;
   env.quirks.math_idiv_overflow_poison = false;
   math(t, &r, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT | 0x10, 8, 0xff, 2, 1, den, num, false);
   T(r.m.response_poison[0] == 0, "no poison with the quirks off");
   free(t);
}

static void
test_math_saturate_misc(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   struct math_run r;
   const uint32_t a[8] = { fu(0.5f), fu(-2), fu(4), fu(0.0f), fu(1), fu(-0.0f), fu(NAN), fu(0.25f) };
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x40, 8, 0xff, 1, 1, a, NULL, false);
   const float w[8] = { 1, 0, 0.25f, 1, 1, 0, 0, 1 };
   expect_f(&r, 0, w, 8, "inv saturate");
   math(t, &r, ELK_MATH_FUNCTION_LOG | 0x40, 8, 0x08, 1, 1, a, NULL, false);
   T(r.m.response[0].ud[3] == 0 && r.m.response_def[0] == 0x0000f000u,
     "saturate NaN -> 0; only channel 3 written");

   /* Disabled channels are not written; high 8 enables ignored (8-ch). */
   math(t, &r, ELK_MATH_FUNCTION_INV, 8, 0xff05, 1, 1, a, NULL, false);
   T(r.m.response_def[0] == 0x00000f0fu, "8-channel: low enables only");

   /* Poison propagates from the operand. */
   memset(&r, 0, sizeof(r));
   math(t, &r, ELK_MATH_FUNCTION_INV, 8, 0xff, 1, 1, a, NULL, false);
   struct g4_msg m = r.m;
   uint32_t poi[2] = { 0x00000f00u, 0 };
   m.payload_poison = poi;
   T(g4_sf_math(t, &m) == G4_OK && m.response_poison[0] == 0x00000f00u,
     "operand poison propagates");

   /* Reserved function: outside the model. */
   math(t, &r, 9, 8, 0xff, 1, 1, a, NULL, false);
   T(r.status == G4_ERR_UNIMPLEMENTED, "reserved function 9");
   /* Two-operand function as a 16-channel message: outside the model. */
   math(t, &r, ELK_MATH_FUNCTION_POW, 16, 0xffff, 2, 1, a, a, false);
   T(r.status == G4_ERR_UNIMPLEMENTED, "16-channel pow");

   /* math_fuzz: within 1 ULP for INV, deterministic. */
   env.quirks.math_fuzz = true;
   env.seed = 1234;
   const uint32_t three[8] = { fu(3), fu(3), fu(3), fu(3), fu(3), fu(3), fu(3), fu(3) };
   math(t, &r, ELK_MATH_FUNCTION_INV, 8, 0xff, 1, 1, three, NULL, false);
   bool within = true, moved = false;
   const float exact = 1.0f / 3.0f;
   for (unsigned l = 0; l < 8; l++) {
      const float g = uf(r.m.response[0].ud[l]);
      within &= g == exact || g == nextafterf(exact, 1) || g == nextafterf(exact, 0);
      moved |= g != exact;
   }
   T(within && moved, "math_fuzz: inv within 1 ULP and perturbed");
   struct math_run r2;
   math(t, &r2, ELK_MATH_FUNCTION_INV, 8, 0xff, 1, 1, three, NULL, false);
   T(memcmp(r.m.response[0].ud, r2.m.response[0].ud, 32) == 0, "math_fuzz deterministic");
   env.quirks.math_fuzz = false;
   free(t);
}

/* Acceptance: scalar source structure gives channel 0's result per group
 * of four (PRM V4 6.1.1.1), and MATH_SCALAR_NONUNIFORM fires.
 */
static void
test_math_scalar(void)
{
   struct g4_env env;
   env_reset(&env);
   struct g4_thread *t = thread_new(&env, NULL);
   struct math_run r;
   const uint32_t a[8] = { fu(1), fu(2), fu(4), fu(8), fu(0.5f), fu(0.25f), fu(0.125f),
                           fu(16) };

   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 8, 0xff, 1, 1, a, NULL, false);
   const float w[8] = { 1, 1, 1, 1, 2, 2, 2, 2 };
   expect_f(&r, 0, w, 8, "scalar inv: channel 0 of each group");
   T(env.count[G4_CHECK_MATH_SCALAR_NONUNIFORM] == 1 &&
     fired_at(G4_CHECK_MATH_SCALAR_NONUNIFORM, 0x40) == 1,
     "MATH_SCALAR_NONUNIFORM fires once per message");

   /* Channel 0 of a group disabled: its data is still the input. */
   counts_clear(&env);
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 8, 0x000e, 1, 1, a, NULL, false);
   T(r.status == G4_OK && uf(r.m.response[0].ud[1]) == 1.0f &&
     uf(r.m.response[0].ud[3]) == 1.0f && r.m.response_def[0] == 0x0000fff0u,
     "scalar: disabled channel 0 still supplies the group; group 1 not written");

   /* Uniform operand: quiet. */
   counts_clear(&env);
   const uint32_t u[8] = { fu(4), fu(4), fu(4), fu(4), fu(8), fu(8), fu(8), fu(8) };
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 8, 0xff, 1, 1, u, NULL, false);
   T(env.count[G4_CHECK_MATH_SCALAR_NONUNIFORM] == 0, "MATH_SCALAR_NONUNIFORM quiet (uniform per group)");
   /* Only one enabled channel per group: quiet. */
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 8, 0x0021, 1, 1, a, NULL, false);
   T(env.count[G4_CHECK_MATH_SCALAR_NONUNIFORM] == 0, "MATH_SCALAR_NONUNIFORM quiet (one channel per group)");

   /* Quirk off: per channel, the checker still fires. */
   counts_clear(&env);
   env.quirks.math_scalar_group = false;
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 8, 0xff, 1, 1, a, NULL, false);
   const float wv[8] = { 1, 0.5f, 0.25f, 0.125f, 2, 4, 8, 0.0625f };
   expect_f(&r, 0, wv, 8, "scalar inv with math_scalar_group off");
   T(env.count[G4_CHECK_MATH_SCALAR_NONUNIFORM] == 1, "checker independent of the quirk");
   env.quirks.math_scalar_group = true;

   /* The elk idiv bug (docs/research/08 #1): uniform divisor as operand 0
    * selects scalar mode, the per-pixel numerator in operand 1.
    */
   counts_clear(&env);
   const uint32_t den[8] = { 3, 3, 3, 3, 3, 3, 3, 3 };
   const uint32_t num[8] = { 0, 3, 6, 9, 12, 15, 18, 21 };
   math(t, &r, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT | 0x90, 8, 0xff, 2, 1, den, num, false);
   const uint32_t q[8] = { 0, 0, 0, 0, 4, 4, 4, 4 };
   expect_u(&r, 0, q, 8, "scalar idiv: odd pixels get channel 0's quotient");
   T(env.count[G4_CHECK_MATH_SCALAR_NONUNIFORM] == 1, "MATH_SCALAR_NONUNIFORM fires on operand 1");

   /* 16-channel message as elk emits it (exec 16, mlen 1, rlen 1): groups
    * of 4 over 16 channels, m(n+1) read from the thread, two result
    * registers.
    */
   counts_clear(&env);
   for (unsigned l = 0; l < 8; l++)
      t->mrf[3].ud[l] = fu((float)(l + 10));
   t->mrf_def[3] = 0xffffffff;
   math(t, &r, ELK_MATH_FUNCTION_INV | 0x80, 16, 0xffff, 1, 1, a, NULL, false);
   T(r.status == G4_OK && r.m.rlen == 2, "16-channel: two result registers");
   expect_f(&r, 0, w, 8, "16-channel scalar, channels 0-7");
   const float whi[8] = { 1.0f / 10, 1.0f / 10, 1.0f / 10, 1.0f / 10, 1.0f / 14,
                          1.0f / 14, 1.0f / 14, 1.0f / 14 };
   expect_f(&r, 1, whi, 8, "16-channel scalar, channels 8-15");
   T(r.m.response_def[1] == 0xffffffff, "16-channel second register defined");
   math(t, &r, ELK_MATH_FUNCTION_SQRT, 16, 0xff00, 1, 1, a, NULL, false);
   T(r.m.response_def[0] == 0 && r.m.response_def[1] == 0xffffffff &&
     uf(r.m.response[1].ud[6]) == 4.0f, "16-channel vector, high enables");
   free(t);
}

/* ------------------------------------------------------------------------
 * Lint
 * ------------------------------------------------------------------------ */

/* The SIMD16 program of artifacts/m6/m14/fs-before-8b1886f1efd5.txt
 * (patched = false) or fs-after-4beeb562a034.txt (patched = true),
 * instruction for instruction, compacted ones 8 bytes.
 */
static struct g4_kernel *
build_m14(struct kb *b, bool patched, uint32_t *clobber_ip)
{
   const enum elk_reg_type UD = ELK_REGISTER_TYPE_UD, D = ELK_REGISTER_TYPE_D,
                           F = ELK_REGISTER_TYPE_F, UW = ELK_REGISTER_TYPE_UW;
   kb_init(b);
   struct g4_insn hdr = mk(ELK_OPCODE_MOV, 8, op_mrf(14, 0, UD), op_grf(0, 0, UD, 8, 8, 1),
                           op_null());
   hdr.nomask = true;
   struct g4_insn fix = mk(ELK_OPCODE_MOV, 1, op_mrf(14, 8, UD), op_imm(UD, 0), op_null());
   fix.nomask = true;
   const uint32_t pulls[3] = { 0x0301, 0x0303, 0x0304 };
   const unsigned pull_dst[3] = { 126, 4, 4 };

   for (unsigned p = 0; p < 3; p++) {
      kb_add(b, hdr, 16);
      kb_add(b, fix, 16);
      struct g4_insn rd = mk_send(16, 14, ELK_SFID_DATAPORT_READ, pulls[p], 1, 2, false,
                                  op_grf(pull_dst[p], 0, UW, 0, 0, 1), op_null());
      rd.nomask = true;
      kb_add(b, rd, 16);
      /* shl(16) <dst>, g126/g4<0,1,0>D, 4 */
      struct g4_operand sdst;
      if (p == 0)
         sdst = op_grf(2, 0, D, 0, 0, 1);
      else if (p == 1)
         sdst = patched ? op_grf(6, 0, D, 0, 0, 1) : op_mrf(14, 0, D);
      else
         sdst = op_grf(patched ? 8 : 6, 0, D, 0, 0, 1);
      struct g4_insn shl = mk(ELK_OPCODE_SHL, 16, sdst,
                              op_grf(pull_dst[p], 0, D, 0, 1, 0), op_imm(UD, 4));
      shl.compression = ELK_COMPRESSION_COMPRESSED;
      kb_add(b, shl, 16);
   }
   /* Per pull: mov(8) m14, g0; mov(1) m14.2, 0; send; shl, as in the
    * listing.  Unpatched, the second shl writes m14 and the third pull's
    * header (index 8, ip 0x80) overwrites it.
    */
   *clobber_ip = patched ? UINT32_MAX : 0x80;

   struct g4_insn ld = mk_send(16, 13, ELK_SFID_SAMPLER, 0x3002, 3, 8, false,
                               op_grf(8, 0, UW, 0, 0, 1), op_grf(0, 0, F, 8, 8, 1));
   struct g4_insn nenop = mk(ELK_OPCODE_NENOP, 8, op_null(), op_null(), op_null());
   nenop.num_srcs = 0;
   struct g4_insn m4 = mk(ELK_OPCODE_MOV, 16, op_mrf(4, 0, F), op_grf(8, 0, F, 8, 8, 1),
                          op_null());
   m4.compression = ELK_COMPRESSION_COMPRESSED;
   m4.dst.compr4 = true;
   struct g4_insn off = mk(ELK_OPCODE_MOV, 16, op_mrf(14, 0, UD), op_grf(2, 0, UD, 8, 8, 1),
                           op_null());
   off.compression = ELK_COMPRESSION_COMPRESSED;

   if (!patched) {
      kb_add(b, ld, 16);                     /* send(16) 13 g8 */
      kb_add(b, m4, 16);                     /* mov(16) m4 compr4 */
      off.src[0].nr = 2;
      kb_add(b, off, 8);                     /* mov(16) m14 g2 compacted */
      kb_add(b, nenop, 8);
      ld.dst.nr = 16;
      kb_add(b, ld, 16);                     /* send(16) 13 g16 */
   } else {
      off.src[0].nr = 6;
      kb_add(b, off, 8);                     /* mov(16) m14 g6 compacted */
      kb_add(b, nenop, 8);
      ld.dst.nr = 10;
      kb_add(b, ld, 16);                     /* send(16) 13 g10 */
      m4.src[0].nr = 10;
      kb_add(b, m4, 16);
      off.src[0].nr = 2;
      kb_add(b, off, 8);                     /* mov(16) m14 g2 compacted */
      kb_add(b, nenop, 8);
      ld.dst.nr = 18;
      kb_add(b, ld, 16);                     /* send(16) 13 g18 */
   }
   struct g4_insn add = mk(ELK_OPCODE_ADD, 16, op_grf(2, 0, D, 0, 0, 1),
                           op_grf(patched ? 20 : 18, 0, D, 8, 8, 1),
                           op_grf(patched ? 12 : 10, 0, D, 8, 8, 1));
   add.src[1].negate = true;
   add.compression = ELK_COMPRESSION_COMPRESSED;
   kb_add(b, add, 16);
   struct g4_insn m3 = m4;
   m3.dst.nr = 3;
   m3.src[0].nr = patched ? 18 : 16;
   kb_add(b, m3, 16);
   off.src[0].nr = patched ? 8 : 6;
   kb_add(b, off, 8);                        /* mov(16) m14 g6/g8 compacted */
   kb_add(b, nenop, 8);
   ld.dst.nr = 4;
   kb_add(b, ld, 16);
   struct g4_insn add2 = mk(ELK_OPCODE_ADD, 16, op_grf(12, 0, D, 0, 0, 1),
                            op_grf(2, 0, D, 8, 8, 1), op_grf(6, 0, D, 8, 8, 1));
   add2.compression = ELK_COMPRESSION_COMPRESSED;
   kb_add(b, add2, 16);
   struct g4_insn m5 = m4;
   m5.dst.nr = 5;
   m5.src[0].nr = 4;
   kb_add(b, m5, 16);
   struct g4_insn m6 = m4;
   m6.dst.nr = 6;
   m6.src[0] = op_grf(12, 0, D, 8, 8, 1);
   kb_add(b, m6, 16);
   struct g4_insn m2 = mk(ELK_OPCODE_MOV, 8, op_mrf(2, 0, UD), op_grf(1, 0, UD, 8, 8, 1),
                          op_null());
   m2.nomask = true;
   kb_add(b, m2, 16);
   struct g4_insn rt = mk_send(16, 1, ELK_SFID_DATAPORT_WRITE, 0x4800, 10, 0, true,
                               op_null(), op_grf(0, 0, UW, 8, 8, 1));
   rt.dst.type = UW;
   kb_add(b, rt, 16);
   return kb_finish(b, G4_STAGE_FS);
}

static void
test_lint_m14(void)
{
   struct g4_env env;
   env_reset(&env);
   struct kb *b = calloc(1, sizeof(*b));
   uint32_t clobber_ip;

   struct g4_kernel *k = build_m14(b, false, &clobber_ip);
   T(k->num_insns == 27 && k->insns[8].ip == 0x80 && k->insns[7].opcode == ELK_OPCODE_SHL &&
     k->insns[8].dst.nr == 14, "m14 kernel layout (27 insns, the clobbering mov at 0x80)");
   lint(&env, k, true);
   T(env.count[G4_CHECK_MRF_CLOBBER] == 1 && fired_at(G4_CHECK_MRF_CLOBBER, 0x80) == 1,
     "lint: MRF_CLOBBER once, at the mov(8) m14, g0 after shl(16) m14 (%u)",
     env.count[G4_CHECK_MRF_CLOBBER]);
   unsigned other = 0;
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++)
      if (i != G4_CHECK_MRF_CLOBBER)
         other += env.count[i];
   T(other == 0, "lint: nothing else on the unpatched kernel (%u events)", other);

   k = build_m14(b, true, &clobber_ip);
   T(k->num_insns == 29, "patched m14 kernel: 29 insns (%u)", k->num_insns);
   lint(&env, k, true);
   unsigned all = 0;
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++)
      all += env.count[i];
   T(all == 0, "lint: the patched kernel is clean (%u events)", all);
   free(b);
}

static void
build_nested_iff(struct kb *b, unsigned depth)
{
   kb_init(b);
   for (unsigned i = 0; i < depth; i++)
      kb_add(b, mk_flow(ELK_OPCODE_IFF, (int)(2 * depth - 2 * i), 0), 16);
   for (unsigned i = 0; i < depth; i++)
      kb_add(b, mk_flow(ELK_OPCODE_ENDIF, 0, 1), 16);
   kb_add(b, mk_eot(), 16);
}

static void
build_nested_loops(struct kb *b, unsigned depth)
{
   kb_init(b);
   for (unsigned i = 0; i < depth; i++)
      kb_add(b, mk_flow(ELK_OPCODE_DO, 0, 0), 16);
   for (unsigned j = 0; j < depth; j++) {
      const unsigned do_idx = depth - 1 - j, while_idx = depth + j;
      kb_add(b, mk_flow(ELK_OPCODE_WHILE, (int)do_idx - (int)while_idx + 1, 0), 16);
   }
   kb_add(b, mk_eot(), 16);
}

static void
test_lint_depth(void)
{
   struct g4_env env;
   env_reset(&env);
   struct kb *b = calloc(1, sizeof(*b));
   unsigned mi, ml;

   build_nested_iff(b, 16);
   struct g4_kernel *k = kb_finish(b, G4_STAGE_FS);
   T(g4_lint_depth_scan(k, 0, &mi, &ml) == G4_OK && mi == 16 && ml == 0,
     "depth scan: 16 ifs (%u, %u)", mi, ml);
   lint(&env, k, true);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 0 && env.count[G4_CHECK_NO_EOT] == 0 &&
     env.count[G4_CHECK_DRIVER_SCAN_MISMATCH] == 0,
     "16 nested ifs: no MASKSTACK_WRAP, EOT reachable, driver scan agrees");

   build_nested_iff(b, 17);
   k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, true);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 1, "17 nested ifs: MASKSTACK_WRAP");
   T(env.count[G4_CHECK_DRIVER_SCAN_MISMATCH] == 0, "17 ifs: both scans refuse");

   build_nested_loops(b, 8);
   k = kb_finish(b, G4_STAGE_FS);
   T(g4_lint_depth_scan(k, 0, &mi, &ml) == G4_OK && mi == 0 && ml == 8,
     "depth scan: 8 loops (%u, %u)", mi, ml);
   lint(&env, k, true);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 0 && env.count[G4_CHECK_NO_EOT] == 0,
     "8 nested loops: no MASKSTACK_WRAP");
   build_nested_loops(b, 9);
   k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, true);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 1, "9 nested loops: MASKSTACK_WRAP");

   /* if/else/endif with break and cont inside a loop. */
   kb_init(b);
   kb_add(b, mk_flow(ELK_OPCODE_DO, 0, 0), 16);            /* 0 */
   kb_add(b, mk_flow(ELK_OPCODE_IF, 3, 0), 16);            /* 1 -> 4 (else) */
   kb_add(b, mk_flow(ELK_OPCODE_BREAK, 6, 1), 16);         /* 2 -> 8 */
   kb_add(b, mk_flow(ELK_OPCODE_CONTINUE, 4, 1), 16);      /* 3 -> 7 (while) */
   kb_add(b, mk_flow(ELK_OPCODE_ELSE, 3, 1), 16);          /* 4 -> 7 (past endif) */
   kb_add(b, mk(ELK_OPCODE_NOP, 1, op_null(), op_null(), op_null()), 16); /* 5 */
   kb_add(b, mk_flow(ELK_OPCODE_ENDIF, 0, 1), 16);         /* 6 */
   kb_add(b, mk_flow(ELK_OPCODE_WHILE, -6, 0), 16);        /* 7 -> 1 */
   kb_add(b, mk_eot(), 16);                                /* 8 */
   k = kb_finish(b, G4_STAGE_FS);
   T(g4_lint_depth_scan(k, 0, &mi, &ml) == G4_OK && mi == 1 && ml == 1,
     "depth scan: loop with if/else, break, cont (%u, %u)", mi, ml);
   lint(&env, k, true);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 0 && env.count[G4_CHECK_NO_EOT] == 0 &&
     env.count[G4_CHECK_DRIVER_SCAN_MISMATCH] == 0, "structured loop: clean");

   /* Pop below zero: an endif without if. */
   kb_init(b);
   kb_add(b, mk_flow(ELK_OPCODE_ENDIF, 0, 1), 16);
   kb_add(b, mk_eot(), 16);
   k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, false);
   T(env.count[G4_CHECK_MASKSTACK_WRAP] == 1, "endif without if: pop below zero");

   /* DRIVER_SCAN_MISMATCH: unreachable nested ifs after the EOT (the
    * driver's linear scan counts them).  Compacted instructions are
    * stepped by 8 bytes.
    */
   kb_init(b);
   kb_add(b, mk(ELK_OPCODE_MOV, 8, op_grf(2, 0, ELK_REGISTER_TYPE_F, 0, 0, 1),
                op_imm(ELK_REGISTER_TYPE_F, 0), op_null()), 8);
   kb_add(b, mk(ELK_OPCODE_NENOP, 8, op_null(), op_null(), op_null()), 8);
   kb_add(b, mk_eot(), 16);
   kb_add(b, mk_flow(ELK_OPCODE_IF, 3, 0), 16);
   kb_add(b, mk_flow(ELK_OPCODE_IF, 1, 0), 16);
   kb_add(b, mk_flow(ELK_OPCODE_ENDIF, 0, 1), 16);
   kb_add(b, mk_flow(ELK_OPCODE_ENDIF, 0, 1), 16);
   k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, true);
   T(env.count[G4_CHECK_DRIVER_SCAN_MISMATCH] == 1,
     "DRIVER_SCAN_MISMATCH fires (driver if depth 2, reachable 0)");

   /* NO_EOT */
   kb_init(b);
   kb_add(b, mk(ELK_OPCODE_MOV, 8, op_grf(2, 0, ELK_REGISTER_TYPE_F, 0, 0, 1),
                op_imm(ELK_REGISTER_TYPE_F, 0), op_null()), 16);
   k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, false);
   T(env.count[G4_CHECK_NO_EOT] >= 1, "NO_EOT fires (falls off the end)");
   free(b);
}

static void
test_lint_insn(void)
{
   struct g4_env env;
   env_reset(&env);
   struct kb *b = calloc(1, sizeof(*b));
   const enum elk_reg_type F = ELK_REGISTER_TYPE_F, D = ELK_REGISTER_TYPE_D;

   /* Each pair: firing instruction at 0x00, quiet one at 0x10. */
   struct {
      enum g4_check id;
      struct g4_insn bad, good;
   } cases[8];
   unsigned n = 0;

   /* COMPR_RULE */
   cases[n].id = G4_CHECK_COMPR_RULE;
   cases[n].bad = mk(ELK_OPCODE_ADD, 16, op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1),
                     op_grf(7, 0, F, 8, 8, 1));
   cases[n].bad.compression = ELK_COMPRESSION_COMPRESSED;
   cases[n].good = cases[n].bad;
   cases[n].good.src[1].nr = 6;
   n++;
   /* COMPR_RULE: compressed send other than 16-channel math */
   cases[n].id = G4_CHECK_COMPR_RULE;
   cases[n].bad = mk_send(16, 2, ELK_SFID_DATAPORT_READ, 0x0301, 1, 2, false,
                          op_grf(4, 0, F, 0, 0, 1), op_null());
   cases[n].bad.compression = ELK_COMPRESSION_COMPRESSED;
   cases[n].good = mk_send(16, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_INV, 1, 1, false,
                           op_grf(12, 0, F, 0, 0, 1), op_grf(10, 0, F, 8, 8, 1));
   cases[n].good.compression = ELK_COMPRESSION_COMPRESSED;
   n++;
   /* F01_USED */
   cases[n].id = G4_CHECK_F01_USED;
   cases[n].bad = mk(ELK_OPCODE_MOV, 8, op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1),
                     op_null());
   cases[n].bad.pred_ctrl = ELK_PREDICATE_NORMAL;
   cases[n].bad.flag_subreg = 1;
   cases[n].good = cases[n].bad;
   cases[n].good.flag_subreg = 0;
   n++;
   /* MUL_DD_DST */
   cases[n].id = G4_CHECK_MUL_DD_DST;
   cases[n].bad = mk(ELK_OPCODE_MUL, 8, op_grf(4, 0, D, 0, 0, 1), op_grf(2, 0, D, 8, 8, 1),
                     op_grf(3, 0, D, 8, 8, 1));
   cases[n].good = cases[n].bad;
   cases[n].good.dst = op_arf(ELK_ARF_ACCUMULATOR, D);
   n++;
   /* MRF_WRAP */
   cases[n].id = G4_CHECK_MRF_WRAP;
   cases[n].bad = mk_send(8, 15, ELK_SFID_MATH, ELK_MATH_FUNCTION_POW, 2, 1, false,
                          op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1));
   cases[n].good = cases[n].bad;
   cases[n].good.send_mrf = 14;
   n++;
   /* SEND_DESC */
   cases[n].id = G4_CHECK_SEND_DESC;
   cases[n].bad = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER,
                          2, 1, false, op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1));
   cases[n].good = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER,
                           2, 2, false, op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1));
   n++;
   /* SEND_EOT_DST */
   cases[n].id = G4_CHECK_SEND_EOT_DST;
   cases[n].bad = mk_send(8, 2, ELK_SFID_MATH, ELK_MATH_FUNCTION_INV, 1, 1, true,
                          op_grf(4, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1));
   cases[n].good = mk_eot();
   n++;
   /* GRF_RANGE (grf_count 16) */
   cases[n].id = G4_CHECK_GRF_RANGE;
   cases[n].bad = mk(ELK_OPCODE_MOV, 8, op_grf(20, 0, F, 0, 0, 1), op_grf(2, 0, F, 8, 8, 1),
                     op_null());
   cases[n].good = cases[n].bad;
   cases[n].good.dst.nr = 15;
   n++;

   for (unsigned c = 0; c < n; c++) {
      const char *name = g4_check_info(cases[c].id)->name;
      kb_init(b);
      kb_add(b, cases[c].bad, 16);
      kb_add(b, cases[c].good, 16);
      kb_add(b, mk_eot(), 16);
      struct g4_kernel *k = kb_finish(b, G4_STAGE_FS);
      k->grf_count = 16;
      lint(&env, k, false);
      T(fired_at(cases[c].id, 0x00) == 1, "%s fires", name);
      T(fired_at(cases[c].id, 0x10) == 0, "%s quiet", name);
   }

   /* MRF_UNINIT, static: m5 is never written; m4 is. */
   kb_init(b);
   struct g4_insn w4 = mk(ELK_OPCODE_MOV, 8, op_mrf(4, 0, F), op_grf(2, 0, F, 8, 8, 1),
                          op_null());
   kb_add(b, w4, 16);
   kb_add(b, mk_send(8, 5, ELK_SFID_MATH, ELK_MATH_FUNCTION_INV, 1, 1, false,
                     op_grf(10, 0, F, 0, 0, 1), op_null()), 16);
   kb_add(b, mk_send(8, 4, ELK_SFID_MATH, ELK_MATH_FUNCTION_INV, 1, 1, false,
                     op_grf(10, 0, F, 0, 0, 1), op_null()), 16);
   kb_add(b, mk_eot(), 16);
   struct g4_kernel *k = kb_finish(b, G4_STAGE_FS);
   lint(&env, k, false);
   T(fired_at(G4_CHECK_MRF_UNINIT, 0x10) == 1, "static MRF_UNINIT fires (m5)");
   T(fired_at(G4_CHECK_MRF_UNINIT, 0x20) == 0, "static MRF_UNINIT quiet (m4)");

   /* ELK_VALIDATE: elk's own encoding of tests/gen4.5/mov.asm line 1,
    * and the same with destination HorzStride 0 (invalid in align1).
    */
   static const uint8_t mov_bytes[16] = {
      0x01, 0x02, 0x60, 0x00, 0x22, 0x00, 0x40, 0x20,
      0x20, 0x00, 0x8d, 0x00, 0x00, 0x00, 0x00, 0x00,
   };
   kb_init(b);
   struct g4_insn good = mk(ELK_OPCODE_MOV, 8, op_mrf(2, 0, ELK_REGISTER_TYPE_UD),
                            op_grf(1, 0, ELK_REGISTER_TYPE_UD, 8, 8, 1), op_null());
   memcpy(&good.raw, mov_bytes, 16);
   struct g4_insn bad = good;
   elk_inst_set_dst_hstride(&devinfo, &bad.raw, 0);
   kb_add(b, bad, 16);
   kb_add(b, good, 16);
   k = kb_finish(b, G4_STAGE_FS);
   struct g4_lint_options opt = { .elk_validate = true };
   counts_clear(&env);
   g4_lint_kernel(k, &env, &opt);
   T(fired_at(G4_CHECK_ELK_VALIDATE, 0x00) == 1, "ELK_VALIDATE fires (dst hstride 0)");
   T(fired_at(G4_CHECK_ELK_VALIDATE, 0x10) == 0, "ELK_VALIDATE quiet (elk's mov)");
   free(b);
}

int
main(int argc, char **argv)
{
   verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      printf("FAIL: no g4x devinfo\n");
      return 1;
   }
   test_tables();
   test_quirks();
   test_grf_flag_acc();
   test_mrf_runtime();
   test_eot();
   test_math_functions();
   test_math_pow_poison();
   test_math_int();
   test_math_saturate_misc();
   test_math_scalar();
   test_lint_m14();
   test_lint_depth();
   test_lint_insn();
   printf("%s: %d passed, %d failed\n", failures ? "FAIL" : "PASS", passes, failures);
   return failures ? 1 : 0;
}
