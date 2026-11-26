/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  The interpreter loop of design 7.2,
 * compression, SEND dispatch, trace, environment and thread setup
 * (g4sim.h: g4_env_init, g4_thread_init, g4_thread_run, g4_disasm_insn).
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/elk/elk_disasm.h"
#include "g4sim_private.h"

void
g4_env_init(struct g4_env *env)
{
   memset(env, 0, sizeof(*env));
   g4_quirks_set_defaults(&env->quirks);
   env->step_limit = G4_DEFAULT_STEP_LIMIT;
   env->sfid.math = g4_sf_math;
   env->sfid.sampler = NULL;
   env->sfid.dp_read = g4_sf_dp_read;
   env->sfid.dp_write = g4_sf_dp_write;
   env->sfid.urb = g4_sf_urb;
   env->report = NULL;
}

void
g4_thread_init(struct g4_thread *t, const struct g4_kernel *k,
               struct g4_env *env, uint32_t entry_ip, uint16_t dmask,
               bool fp_alt, bool spf)
{
   memset(t, 0, sizeof(*t));
   for (unsigned r = 0; r < G4_NUM_MRF; r++) {
      for (unsigned b = 0; b < 32; b++) {
         t->mrf_track[r].pending_ip[b] = G4_MRF_NO_WRITER;
         t->mrf_track[r].last_writer_ip[b] = G4_MRF_NO_WRITER;
      }
      t->mrf_track[r].last_send_ip = G4_MRF_NO_WRITER;
      t->mrf_track[r].last_send_sfid = 0;
   }
   t->imask = t->lmask = t->cmask = 0xffff;
   t->dmask = t->amask = dmask;
   t->sr0[1] = dmask;
   t->cr0[0] = (fp_alt ? 1u : 0u) | (spf ? 4u : 0u);
   t->ip = entry_ip;
   t->step_limit = env->step_limit;
   t->index = 0;
   t->dispatch_width = (dmask & 0xff00) ? 16 : 8;
   t->stage = k->stage;
   t->kernel = k;
   t->env = env;
}

/* Index of insn in its kernel. */
static unsigned
insn_index(const struct g4_kernel *k, const struct g4_insn *in)
{
   return (unsigned)(in - k->insns);
}

int
g4_disasm_insn(FILE *out, const struct g4_kernel *k, unsigned i)
{
   if (k == NULL || i >= k->num_insns)
      return -1;
   const struct g4_insn *in = &k->insns[i];
   char *buf = NULL;
   size_t len = 0;
   FILE *mem = open_memstream(&buf, &len);
   if (mem == NULL)
      return -1;
   elk_disassemble_inst(mem, k->isa, &in->raw, in->length == 8, (int)in->ip,
                        NULL);
   fclose(mem);
   while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == ' '))
      buf[--len] = '\0';
   const int n = fputs(buf, out) < 0 ? -1 : (int)len;
   free(buf);
   return n;
}

enum g4_status
g4_unimplemented(struct g4_thread *t, const struct g4_insn *in,
                 const char *fmt, ...)
{
   va_list ap;
   fprintf(stderr, "g4sim: UNIMPLEMENTED %s ip=0x%x: ",
           g4_stage_name(t->stage), in->ip);
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fprintf(stderr, ": ");
   g4_disasm_insn(stderr, t->kernel, insn_index(t->kernel, in));
   fprintf(stderr, "\n");
   return G4_ERR_UNIMPLEMENTED;
}

/* ------------------------------------------------------------------------
 * Trace
 * ------------------------------------------------------------------------ */

struct snapshot {
   g4_reg grf[G4_NUM_GRF], mrf[G4_NUM_MRF];
   uint16_t f0[2], amask, imask, lmask, cmask, a0[8];
   uint8_t imsd, lmsd;
};

static void
take_snapshot(const struct g4_thread *t, struct snapshot *s)
{
   memcpy(s->grf, t->grf, sizeof(s->grf));
   memcpy(s->mrf, t->mrf, sizeof(s->mrf));
   memcpy(s->f0, t->f0, sizeof(s->f0));
   memcpy(s->a0, t->a0, sizeof(s->a0));
   s->amask = t->amask;
   s->imask = t->imask;
   s->lmask = t->lmask;
   s->cmask = t->cmask;
   s->imsd = t->imsd;
   s->lmsd = t->lmsd;
}

static void
print_reg_diff(FILE *f, const char *name, unsigned nr, const g4_reg *o,
               const g4_reg *n)
{
   if (memcmp(o, n, sizeof(*o)) == 0)
      return;
   fprintf(f, "      %s%u:", name, nr);
   for (unsigned d = 0; d < 8; d++)
      fprintf(f, " %08x", n->ud[d]);
   fprintf(f, "\n");
}

static void
trace_insn(const struct g4_thread *t, const struct g4_insn *in,
           const struct snapshot *before)
{
   FILE *f = t->env->trace;
   fprintf(f, "  %04x: ", in->ip);
   g4_disasm_insn(f, t->kernel, insn_index(t->kernel, in));
   fprintf(f, "\n");
   if (before == NULL)
      return;
   for (unsigned r = 0; r < G4_NUM_GRF; r++)
      print_reg_diff(f, "g", r, &before->grf[r], &t->grf[r]);
   for (unsigned r = 0; r < G4_NUM_MRF; r++)
      print_reg_diff(f, "m", r, &before->mrf[r], &t->mrf[r]);
   if (memcmp(before->f0, t->f0, sizeof(t->f0)))
      fprintf(f, "      f0.0=%04x f0.1=%04x\n", t->f0[0], t->f0[1]);
   if (before->amask != t->amask || before->imask != t->imask ||
       before->lmask != t->lmask || before->cmask != t->cmask ||
       before->imsd != t->imsd || before->lmsd != t->lmsd)
      fprintf(f, "      amask=%04x imask=%04x lmask=%04x cmask=%04x imsd=%u lmsd=%u\n",
              t->amask, t->imask, t->lmask, t->cmask, t->imsd, t->lmsd);
   if (memcmp(before->a0, t->a0, sizeof(t->a0))) {
      fprintf(f, "      a0:");
      for (unsigned i = 0; i < 8; i++)
         fprintf(f, " %04x", t->a0[i]);
      fprintf(f, "\n");
   }
}

/* ------------------------------------------------------------------------
 * ALU instructions with compression
 * ------------------------------------------------------------------------ */

static bool
is_scalar_src(const struct g4_operand *op)
{
   return op->file == ELK_IMMEDIATE_VALUE ||
          (!op->vstride_1d && op->vstride == 0 && op->hstride == 0);
}

static unsigned
op_type_size(enum elk_reg_type t)
{
   if (t == ELK_REGISTER_TYPE_V || t == ELK_REGISTER_TYPE_UV)
      return 2;
   if (t == ELK_REGISTER_TYPE_VF)
      return 4;
   return elk_reg_type_to_size(t);
}

/* Compressed-instruction rules (PRM V4 11.5.3; design 3.7).  Reports
 * COMPR_RULE once; returns true if the thread must stop.
 */
static bool
check_compression(struct g4_thread *t, const struct g4_insn *in)
{
   const char *why = NULL;
   const struct g4_operand *d = &in->dst;
   const bool dword_dst = op_type_size(d->type) == 4 && d->hstride == 1;

   if (in->access_mode == ELK_ALIGN_16)
      why = "align16 instruction compressed";
   else if (in->exec_size < 16)
      why = "compressed instruction with execution size below 16";
   else if (d->file == ELK_GENERAL_REGISTER_FILE && !d->indirect &&
            (d->nr & 1))
      why = "compressed instruction with an odd destination register";
   else if (d->file == ELK_GENERAL_REGISTER_FILE && !d->indirect &&
            dword_dst && d->subnr != 0)
      why = "compressed dword destination not register aligned";
   else if (d->file == ELK_ARCHITECTURE_REGISTER_FILE &&
            (d->nr & 0xf0) != ELK_ARF_ACCUMULATOR &&
            (d->nr & 0xf0) != ELK_ARF_NULL)
      why = "compressed instruction writes an architecture register";

   for (unsigned s = 0; s < in->num_srcs && !why; s++) {
      const struct g4_operand *o = &in->src[s];
      if (is_scalar_src(o) || o->indirect)
         continue;
      if (o->file == ELK_ARCHITECTURE_REGISTER_FILE) {
         if ((o->nr & 0xf0) != ELK_ARF_ACCUMULATOR &&
             (o->nr & 0xf0) != ELK_ARF_NULL)
            why = "compressed instruction reads an architecture register";
         continue;
      }
      if (o->file != ELK_GENERAL_REGISTER_FILE)
         continue;
      if (o->nr & 1)
         why = "compressed instruction with an odd source register";
      else if (dword_dst && op_type_size(o->type) == 2 && o->hstride == 1 &&
               o->subnr != 0)
         why = "packed word source of a dword compressed instruction not register aligned";
      else if (dword_dst && op_type_size(o->type) == 4 && o->subnr != 0)
         why = "compressed dword source not register aligned";
   }
   if (!why)
      return false;
   return g4_report(t->env, G4_CHECK_COMPR_RULE, t, t->kernel, in->ip, -1,
                    "%s", why);
}

static enum g4_status
exec_alu_insn(struct g4_thread *t, const struct g4_insn *in)
{
   const bool compr = in->compression == ELK_COMPRESSION_COMPRESSED;
   const unsigned halves = compr ? 2 : 1;
   if (compr && check_compression(t, in))
      return G4_ERR_CHECK;

   for (unsigned h = 0; h < halves; h++) {
      const unsigned flags = in->opcode == ELK_OPCODE_SEL ? G4_EVAL_NO_PMASK : 0;
      const uint16_t emask = g4_evaluate(t, in, h, flags);
      struct g4_vals a, b, r;
      memset(&b, 0, sizeof(b));
      enum g4_status st = G4_OK;
      if (in->num_srcs >= 1)
         st = g4_fetch_src(t, in, 0, h, emask, &a);
      else
         memset(&a, 0, sizeof(a));
      if (st == G4_OK && in->num_srcs >= 2)
         st = g4_fetch_src(t, in, 1, h, emask, &b);
      if (st == G4_OK) {
         a.n = compr ? in->exec_size / 2 : in->exec_size;
         b.n = a.n;
         st = g4_exec_alu(t, in, h, &a, &b, &r);
      }
      if (st == G4_OK)
         st = g4_store_dst(t, in, h, &r, emask);
      if (st != G4_OK)
         return st;
      if (in->cmod != ELK_CONDITIONAL_NONE) {
         const uint16_t cond = g4_compute_cond(&t->env->quirks, in, &a, &b, &r);
         g4_write_flag(t, in, h, cond, emask);
      }
   }
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * SEND (PRM V4 14.2.44; design 3.8)
 * ------------------------------------------------------------------------ */

static g4_sfid_fn
sfid_fn(const struct g4_env *env, unsigned sfid)
{
   switch (sfid) {
   case ELK_SFID_MATH:
      return env->sfid.math;
   case ELK_SFID_SAMPLER:
      return env->sfid.sampler;
   case ELK_SFID_DATAPORT_READ:
      return env->sfid.dp_read;
   case ELK_SFID_DATAPORT_WRITE:
      return env->sfid.dp_write;
   case ELK_SFID_URB:
      return env->sfid.urb;
   default:
      return NULL;
   }
}

/* True if the implied move of in, read with its region, is a plain copy of
 * the bytes of src0's register in order: align1, direct, subregister 0, a
 * contiguous region (hstride 1, vstride = width) or the whole register,
 * and a destination with hstride 1 at subregister 0.  Swizzled or strided
 * moves (the math sends' operand selection) are not.
 */
static bool
implied_move_is_copy(const struct g4_insn *in)
{
   const struct g4_operand *s = &in->src[0], *d = &in->dst;
   return in->access_mode == ELK_ALIGN_1 && !s->indirect && s->subnr == 0 &&
          !s->negate && !s->abs && s->hstride == 1 && s->vstride == s->width &&
          d->subnr == 0 && d->hstride == 1;
}

/* The implied move of one whole register (PRM V4 2.6.7 L1976-1978: "the
 * execution size has no impact on the size of the send instruction's
 * implicit move (it is always 1 register regardless of specified execution
 * size)"): the 32 bytes of src0's register with their definedness, poison
 * and cmp taint.  Bytes undefined in the GRF stay undefined in the MRF, so
 * a message that reads them is reported there (MRF_UNINIT).
 */
static enum g4_status
implied_move_whole(struct g4_thread *t, const struct g4_insn *in)
{
   const unsigned nr = in->src[0].nr, m = in->send_mrf;
   if (nr >= G4_NUM_GRF || m >= G4_NUM_MRF)
      return g4_unimplemented(t, in, "implied move outside the register files");
   const uint32_t def = t->grf_def[nr];
   unsigned flags = G4_WR_IMPLIED | G4_WR_RAWMOVE;
   if (nr == 0)
      flags |= G4_WR_R0COPY;
   if (g4_chk_write(t, in, ELK_MESSAGE_REGISTER_FILE, m, 0xffffffffu,
                    t->grf_poison[nr] & def, t->grf_cmp_taint[nr] & def, flags))
      return G4_ERR_CHECK;
   t->mrf[m] = t->grf[nr];
   /* g4_chk_write marked all 32 bytes defined; the copy carries the GRF's
    * definedness instead.
    */
   t->mrf_def[m] = def;
   return G4_OK;
}

/* The implied move: "mov (exec_size) m(n)<post_dest region>:<post_dest
 * type> src0", every write enable on (PRM V4 14.2.44 L25828-25835).
 *
 * Definedness (ruling B): the move is not subject to EMask, but the shared
 * function uses the enabled channels only (PRM V4 2.6.7 L1980-1983), so the
 * read check covers the channels of check_mask (the SEND's EMask for this
 * half) and not the disabled ones.
 *
 * Size (ruling C): a plain copy moves one whole register (PRM V4 2.6.7)
 * unless quirk implied_move_region selects the 14.2.44 reading, where only
 * the region of move_dest is valid.  elk's SIMD8 render-target write,
 * "send(8) ... g0<8,8,1>UW", relies on the whole register: its header's
 * FFTID (PRM V4 5.10.6.3) lies beyond the 8 words of the region.
 */
static enum g4_status
implied_move(struct g4_thread *t, const struct g4_insn *in, unsigned half,
             uint16_t check_mask)
{
   const struct g4_operand *s = &in->src[0];
   if (s->file == ELK_ARCHITECTURE_REGISTER_FILE && (s->nr & 0xf0) == ELK_ARF_NULL)
      return G4_OK;
   if (s->file != ELK_GENERAL_REGISTER_FILE || s->indirect)
      return g4_unimplemented(t, in, "send src0 neither null nor a direct GRF");

   struct g4_insn mv = *in;
   mv.opcode = ELK_OPCODE_MOV;
   mv.num_srcs = 1;
   mv.cmod = ELK_CONDITIONAL_NONE;
   mv.saturate = false;
   mv.pred_ctrl = ELK_PREDICATE_NONE;
   mv.nomask = true;
   mv.dst.file = ELK_MESSAGE_REGISTER_FILE;
   mv.dst.nr = in->send_mrf;
   mv.dst.indirect = false;
   mv.dst.compr4 = false;
   mv.dst.writemask = 0xf;
   if (in->access_mode == ELK_ALIGN_16)
      mv.dst.hstride = 1;
   /* A raw copy in the post_dest type: elk emits SIMD16 sampler sends with
    * "g8<1>UW g0<8,8,1>F" (the r0 header, one register), which work on
    * hardware; reading 16 floats would take g1 as well and overwrite
    * m(n+1).  So src0 is read as post_dest-typed elements with its region
    * (behaviour choice; the PRM text names the post_dest type only for
    * the destination).
    */
   mv.src[0].type = in->dst.type;
   /* Measured (quirk implied_move_convert, hand kernel hw-k-imov): with
    * src0 and post_dest of different types the move converts, as a mov
    * would: `send(8) g23<1>F g22<8,8,1>UW` (math INV) received the eight
    * words of g22 converted to float in m(n).  So src0 keeps its own type
    * and the move is a copy only for equal types.  Only the measured
    * direction, an integer src0 into a float post_dest, is modelled so;
    * elk's SIMD16 sampler sends (`g8<1>UW g0<8,8,1>F`) keep the reading
    * above.
    */
   const bool convert = t->env->quirks.implied_move_convert && s->type != in->dst.type &&
                        (in->dst.type == ELK_REGISTER_TYPE_F) &&
                        (s->type == ELK_REGISTER_TYPE_UW || s->type == ELK_REGISTER_TYPE_W ||
                         s->type == ELK_REGISTER_TYPE_UD || s->type == ELK_REGISTER_TYPE_D ||
                         s->type == ELK_REGISTER_TYPE_UB || s->type == ELK_REGISTER_TYPE_B);
   if (convert)
      mv.src[0].type = s->type;

   const unsigned n = in->compression == ELK_COMPRESSION_COMPRESSED
                         ? in->exec_size / 2 : in->exec_size;
   const uint16_t all = (uint16_t)((1u << n) - 1);
   struct g4_vals a, b, r;
   memset(&b, 0, sizeof(b));
   enum g4_status st = g4_fetch_src(t, &mv, 0, half, check_mask & all, &a);
   if (st == G4_OK && in->compression != ELK_COMPRESSION_COMPRESSED && !convert &&
       !t->env->quirks.implied_move_region && implied_move_is_copy(in))
      return implied_move_whole(t, in);
   if (st == G4_OK)
      st = g4_exec_alu(t, &mv, half, &a, &b, &r);
   if (st == G4_OK)
      st = g4_store_dst_flags(t, &mv, half, &r, all, G4_WR_IMPLIED);
   return st;
}

static enum g4_status
exec_send(struct g4_thread *t, const struct g4_insn *in)
{
   const bool compr = in->compression == ELK_COMPRESSION_COMPRESSED;
   const unsigned halves = compr ? 2 : 1;
   const struct g4_operand *d = &in->dst;
   const bool dst_null = d->file == ELK_ARCHITECTURE_REGISTER_FILE &&
                         (d->nr & 0xf0) == ELK_ARF_NULL;

   /* PRM V4 14.2.44: "Instruction compression is not allowed for this
    * instruction".  elk compresses SIMD16 single-operand math sends on
    * G45 (elk_fs_generator.cpp, elk_gfx4_math with mlen 1 rlen 1).  Such a
    * send is modelled as one SIMD16 message: the implied move writes
    * m(n) and m(n+1) by the compression rule, the math function gets
    * exec_size 16 and the 16-bit EMask and returns two registers
    * (agreed with P2: g4_sf_math raises rlen to 2).  Any other
    * compressed send is reported and run as two SIMD8 messages.
    */
   const bool math16 = compr && in->sfid == ELK_SFID_MATH;
   if (compr && !math16 &&
       g4_report(t->env, G4_CHECK_COMPR_RULE, t, t->kernel, in->ip, -1,
                 "compressed send to SFID %u", in->sfid))
      return G4_ERR_CHECK;
   if (!dst_null && (d->file != ELK_GENERAL_REGISTER_FILE || d->indirect))
      return g4_unimplemented(t, in, "send destination neither null nor a direct GRF");

   const unsigned messages = math16 ? 1 : halves;
   for (unsigned h = 0; h < messages; h++) {
      uint16_t emask;
      enum g4_status st;
      if (math16) {
         emask = (uint16_t)(g4_evaluate(t, in, 0, 0) |
                            (g4_evaluate(t, in, 1, 0) << 8));
         st = implied_move(t, in, 0, emask & 0xff);
         if (st == G4_OK)
            st = implied_move(t, in, 1, emask >> 8);
      } else {
         emask = g4_evaluate(t, in, h, 0);
         /* A dword post_dest forwards the low 8 enables only. */
         if (op_type_size(d->type) == 4)
            emask &= 0xff;
         st = implied_move(t, in, h, emask);
      }
      if (st != G4_OK)
         return st;

      const unsigned base = in->send_mrf + h;
      g4_reg payload[16];
      uint32_t payload_def[16], payload_poison[16];
      for (unsigned i = 0; i < in->mlen && i < 16; i++) {
         const unsigned m = base + i;
         if (m < G4_NUM_MRF) {
            payload[i] = t->mrf[m];
            payload_def[i] = t->mrf_def[m];
            payload_poison[i] = t->mrf_poison[m];
         } else {
            memset(&payload[i], 0, sizeof(payload[i]));
            payload_def[i] = 0;
            payload_poison[i] = 0;
         }
      }

      struct g4_msg msg;
      memset(&msg, 0, sizeof(msg));
      msg.sfid = in->sfid;
      msg.mlen = in->mlen;
      msg.rlen = in->rlen;
      msg.desc = in->send_desc;
      msg.eot = in->eot;
      msg.ip = in->ip;
      msg.base_mrf = base;
      msg.dst_nr = dst_null ? 0 : (h ? (d->nr | 1u) : d->nr);
      msg.exec_size = compr && !math16 ? in->exec_size / 2 : in->exec_size;
      msg.emask = emask;
      msg.fp_alt = (t->cr0[0] & 1) != 0;
      msg.payload = payload;
      msg.payload_def = payload_def;
      msg.payload_poison = payload_poison;

      if (g4_chk_send(t, in, &msg))
         return G4_ERR_CHECK;

      const g4_sfid_fn fn = sfid_fn(t->env, in->sfid);
      if (fn == NULL)
         return g4_unimplemented(t, in, "no shared function for SFID %u", in->sfid);
      st = fn(t, &msg);
      if (st != G4_OK)
         return st;

      if (!dst_null) {
         for (unsigned i = 0; i < msg.rlen && i < 16; i++) {
            const unsigned nr = msg.dst_nr + i;
            const uint32_t bytes = msg.response_def[i];
            if (bytes == 0)
               continue;
            if (nr >= G4_NUM_GRF) {
               if (g4_report(t->env, G4_CHECK_REGION_BOUNDS, t, t->kernel,
                             in->ip, -1, "send response beyond g127"))
                  return G4_ERR_CHECK;
               break;
            }
            if (g4_chk_write(t, in, ELK_GENERAL_REGISTER_FILE, nr, bytes,
                             msg.response_poison[i] & bytes, 0,
                             G4_WR_RESPONSE))
               return G4_ERR_CHECK;
            for (unsigned b = 0; b < 32; b++) {
               if (bytes & (1u << b))
                  t->grf[nr].ub[b] = msg.response[i].ub[b];
            }
         }
      }
   }
   if (in->eot)
      t->ended = true;
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * The loop
 * ------------------------------------------------------------------------ */

static bool
pred_ctrl_valid(const struct g4_insn *in)
{
   if (in->access_mode == ELK_ALIGN_1)
      return in->pred_ctrl <= ELK_PREDICATE_ALIGN1_ALL16H;
   return in->pred_ctrl <= ELK_PREDICATE_ALIGN16_ALL4H;
}

static enum g4_status
step(struct g4_thread *t, const struct g4_insn *in, uint32_t *next_ip)
{
   if (in->mask_ctrl_ex)
      return g4_unimplemented(t, in, "MaskCtrlEx set (reserved, C1)");
   if (in->debug_ctrl)
      return g4_unimplemented(t, in, "breakpoint (DebugCtrl) without a system routine");
   if (!pred_ctrl_valid(in))
      return g4_unimplemented(t, in, "reserved predicate control %u", in->pred_ctrl);

   switch (in->opcode) {
   case ELK_OPCODE_NOP:
   case ELK_OPCODE_NENOP:
      return G4_OK;
   case ELK_OPCODE_ILLEGAL:
      g4_report(t->env, G4_CHECK_NO_EOT, t, t->kernel, in->ip, -1,
                "illegal instruction (hardware opcode 0x%02x)", in->hw_opcode);
      return G4_ERR_NO_EOT;
   case ELK_OPCODE_SEND:
      return exec_send(t, in);
   case ELK_OPCODE_MOVI:
   case ELK_OPCODE_SAD2:
   case ELK_OPCODE_SADA2:
   case ELK_OPCODE_WAIT:
   case ELK_OPCODE_SENDC:
      return g4_unimplemented(t, in, "opcode outside the model");
   default:
      break;
   }
   if (g4_is_flow(in))
      return g4_exec_flow(t, in, next_ip);
   return exec_alu_insn(t, in);
}

enum g4_status
g4_thread_run(struct g4_thread *t)
{
   const struct g4_kernel *k = t->kernel;
   struct snapshot *snap = NULL;
   if (t->env->trace)
      snap = malloc(sizeof(*snap));

   enum g4_status result;
   for (;;) {
      if (++t->steps > t->step_limit) {
         g4_report(t->env, G4_CHECK_HANG, t, k, t->ip, -1,
                   "step budget of %llu instructions exceeded",
                   (unsigned long long)t->step_limit);
         result = G4_ERR_HANG;
         break;
      }
      const struct g4_insn *in = g4_kernel_insn_at(k, t->ip);
      if (in == NULL) {
         g4_report(t->env, G4_CHECK_NO_EOT, t, k, t->ip, -1,
                   t->ip >= k->size ? "IP 0x%x left the kernel (size 0x%x)"
                                    : "IP 0x%x is not an instruction boundary (size 0x%x)",
                   t->ip, k->size);
         result = G4_ERR_NO_EOT;
         break;
      }
      if (snap)
         take_snapshot(t, snap);
      uint32_t next_ip = in->ip + in->length;
      const enum g4_status st = step(t, in, &next_ip);
      if (t->env->trace)
         trace_insn(t, in, st == G4_OK ? snap : NULL);
      if (st != G4_OK) {
         result = st;
         break;
      }
      if (t->ended) {
         result = g4_chk_eot(t) ? G4_ERR_CHECK : G4_OK;
         break;
      }
      t->ip = next_ip;
   }
   free(snap);
   return result;
}
