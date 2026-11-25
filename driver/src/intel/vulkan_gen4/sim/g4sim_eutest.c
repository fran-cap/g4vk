/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  "g4sim eu": runner of the
 * instruction-level tests (tests/README.md section 3, kind: eu) and the
 * decode cross-check against the .asm files of elk's tests/gen4.5
 * ("--decode").
 *
 *   g4sim eu [--elk-asm PATH] [--quirk SPEC] [--trace] [-v] test.g4t...
 *   g4sim eu [--elk-asm PATH] --decode file.asm...
 *
 * Assembly: elk_asm -g g4x -t bin without --compact, then the program is
 * compacted in-process with elk_compact_instructions(), as the driver's
 * generators do.  elk_asm's own --compact prints only as many entries as
 * the program had uncompacted instructions, which drops the tail when a
 * nenop pad is inserted.  The runner appends one nop to every test
 * program: elk's compactor reads the compaction count of a jump target,
 * and a target just past the last instruction would lie outside its
 * table.
 *
 * Checker expectations ("check", "no-check", "defined", "undefined") and
 * quirk-qualified runs depend on P2 (g4sim_check.c, g4sim_quirks.c).
 * While those are P0 stubs the runner says so and counts such
 * expectations as unverified instead of failing them; a quirk spec is
 * then applied through the struct g4_quirks fields directly.
 */

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#include "compiler/elk/elk_eu.h"
#include "g4sim_private.h"
#include "util/ralloc.h"

static bool verbose;
static FILE *trace_out;

/* ------------------------------------------------------------------------
 * Assembling
 * ------------------------------------------------------------------------ */

static char *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (f == NULL)
      return NULL;
   size_t cap = 4096, len = 0;
   char *buf = malloc(cap + 1);
   for (;;) {
      if (len == cap) {
         cap *= 2;
         buf = realloc(buf, cap + 1);
      }
      const size_t n = fread(buf + len, 1, cap - len, f);
      if (n == 0)
         break;
      len += n;
   }
   fclose(f);
   buf[len] = '\0';
   *size = len;
   return buf;
}

static const char *
default_elk_asm(void)
{
   static char path[PATH_MAX];
   char exe[PATH_MAX];
   const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
   if (n <= 0)
      return "elk_asm";
   exe[n] = '\0';
   char *slash = strrchr(exe, '/');
   if (slash)
      *slash = '\0';
   snprintf(path, sizeof(path), "%s/../../compiler/elk/elk_asm", exe);
   return path;
}

/* Runs elk_asm on source text; returns malloc'd uncompacted bytes. */
static uint8_t *
assemble(const char *elk_asm, const char *source, size_t *size, char *err,
         size_t err_size)
{
   const char *tmp = getenv("TMPDIR");
   if (tmp == NULL || *tmp == '\0')
      tmp = "/tmp";
   char in_path[PATH_MAX], out_path[PATH_MAX];
   snprintf(in_path, sizeof(in_path), "%s/g4sim-eu-XXXXXX", tmp);
   const int in_fd = mkstemp(in_path);
   if (in_fd < 0) {
      snprintf(err, err_size, "mkstemp: %s", strerror(errno));
      return NULL;
   }
   snprintf(out_path, sizeof(out_path), "%s.bin", in_path);
   const size_t len = strlen(source);
   if (write(in_fd, source, len) != (ssize_t)len) {
      close(in_fd);
      unlink(in_path);
      snprintf(err, err_size, "cannot write %s", in_path);
      return NULL;
   }
   close(in_fd);

   const pid_t pid = fork();
   if (pid == 0) {
      execl(elk_asm, elk_asm, "-g", "g4x", "-t", "bin", "-o", out_path,
            in_path, (char *)NULL);
      fprintf(stderr, "g4sim eu: cannot run %s: %s\n", elk_asm, strerror(errno));
      _exit(127);
   }
   int status = 0;
   if (pid < 0 || waitpid(pid, &status, 0) < 0) {
      unlink(in_path);
      snprintf(err, err_size, "cannot start %s", elk_asm);
      return NULL;
   }
   unlink(in_path);
   uint8_t *bytes = NULL;
   if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
      bytes = (uint8_t *)read_file(out_path, size);
   unlink(out_path);
   if (bytes == NULL)
      snprintf(err, err_size, "%s failed (status %d)", elk_asm,
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
   return bytes;
}

/* elk_compact_instructions() over an uncompacted program (G45 rules:
 * nenop padding, jump counts adjusted).  Returns malloc'd bytes.
 */
static uint8_t *
compact(const struct elk_isa_info *isa, const uint8_t *code, size_t size,
        size_t *out_size)
{
   void *mem = ralloc_context(NULL);
   struct elk_codegen *p = rzalloc(mem, struct elk_codegen);
   elk_init_codegen(isa, p, mem);
   const unsigned n = (unsigned)(size / 16);
   if ((int)n > p->store_size) {
      p->store = reralloc(mem, p->store, elk_inst, n);
      p->store_size = (int)n;
   }
   memcpy(p->store, code, n * 16);
   p->nr_insn = n;
   p->next_insn_offset = n * 16;
   elk_compact_instructions(p, 0, NULL);
   *out_size = p->next_insn_offset;
   uint8_t *out = malloc(*out_size ? *out_size : 1);
   memcpy(out, p->store, *out_size);
   ralloc_free(mem);
   return out;
}

/* ------------------------------------------------------------------------
 * Recording shared functions and report sink
 * ------------------------------------------------------------------------ */

#define MAX_SENDS 64
#define MAX_EVENTS 256

struct send_rec {
   struct g4_msg msg;           /* pointers not valid after the call */
   g4_reg payload[16];
};

struct run_ctx {
   struct send_rec sends[MAX_SENDS];
   unsigned num_sends;
   struct g4_report_event events[MAX_EVENTS];
   unsigned num_events;
   uint32_t fallthrough_ip;     /* NO_EOT at this ip is the normal end */
};

static void
record(struct g4_thread *t, const struct g4_msg *m)
{
   struct run_ctx *ctx = t->env->user;
   if (ctx->num_sends >= MAX_SENDS)
      return;
   struct send_rec *r = &ctx->sends[ctx->num_sends++];
   r->msg = *m;
   for (unsigned i = 0; i < m->mlen && i < 16; i++)
      r->payload[i] = m->payload[i];
}

static enum g4_status
rec_math(struct g4_thread *t, struct g4_msg *m)
{
   record(t, m);
   return g4_sf_math(t, m);
}

/* Every other SFID: recorded, not executed; the response registers get
 * zeros, marked defined (tests/README.md section 3).
 */
static enum g4_status
rec_other(struct g4_thread *t, struct g4_msg *m)
{
   record(t, m);
   for (unsigned i = 0; i < m->rlen && i < 16; i++) {
      memset(&m->response[i], 0, sizeof(m->response[i]));
      m->response_def[i] = 0xffffffffu;
      m->response_poison[i] = 0;
   }
   return G4_OK;
}

static void
sink(struct g4_env *env, const struct g4_report_event *ev)
{
   struct run_ctx *ctx = env->user;
   if (ev->id == G4_CHECK_NO_EOT && ev->ip == ctx->fallthrough_ip)
      return;
   if (ctx->num_events < MAX_EVENTS)
      ctx->events[ctx->num_events++] = *ev;
   if (verbose)
      g4_report_to_stderr(env, ev);
}

static bool
p2_present(void)
{
   return g4_check_info(G4_CHECK_HANG) != NULL;
}

/* g4_quirks_parse, or (P2 stub) the struct fields by name. */
static bool
apply_quirks(struct g4_quirks *q, const char *spec, bool *fallback)
{
   if (spec == NULL || *spec == '\0')
      return true;
   char err[256] = "";
   const enum g4_status s = g4_quirks_parse(q, spec, err, sizeof(err));
   if (s == G4_OK)
      return true;
   if (s != G4_ERR_STUB) {
      fprintf(stderr, "g4sim eu: %s\n", err);
      return false;
   }
   *fallback = true;
   char buf[512];
   snprintf(buf, sizeof(buf), "%s", spec);
   for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
      while (*tok == ' ' || *tok == '\t')
         tok++;
      char *e = tok + strlen(tok);
      while (e > tok && (e[-1] == ' ' || e[-1] == '\t'))
         *--e = '\0';
      bool on = true;
      if (*tok == '+' || *tok == '-') {
         on = *tok == '+';
         tok++;
      }
      bool found = false;
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) \
      if (strcmp(tok, #name) == 0) { q->name = on; found = true; }
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
      if (!found) {
         fprintf(stderr, "g4sim eu: unknown quirk '%s'\n", tok);
         return false;
      }
   }
   return true;
}

/* ------------------------------------------------------------------------
 * Register references and values (tests/README.md section 3)
 * ------------------------------------------------------------------------ */

enum ref_kind {
   REF_GRF, REF_MRF, REF_F0, REF_A0, REF_ACC, REF_AMASK, REF_IMASK,
   REF_LMASK, REF_CMASK, REF_DMASK, REF_ISTACK, REF_LSTACK, REF_IMSD,
   REF_LMSD, REF_CR0, REF_SR0, REF_IP,
};

struct reg_ref {
   enum ref_kind kind;
   unsigned nr, sub;
   enum elk_reg_type type;
};

static const char *
skip_ws(const char *s)
{
   while (*s == ' ' || *s == '\t')
      s++;
   return s;
}

static bool
parse_type(const char **s, enum elk_reg_type *t)
{
   static const struct { const char *n; enum elk_reg_type t; } types[] = {
      { "ub", ELK_REGISTER_TYPE_UB }, { "uw", ELK_REGISTER_TYPE_UW },
      { "ud", ELK_REGISTER_TYPE_UD }, { "b", ELK_REGISTER_TYPE_B },
      { "w", ELK_REGISTER_TYPE_W }, { "d", ELK_REGISTER_TYPE_D },
      { "f", ELK_REGISTER_TYPE_F },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(types); i++) {
      const size_t l = strlen(types[i].n);
      if (strncasecmp(*s, types[i].n, l) == 0 &&
          !((*s)[l] >= 'a' && (*s)[l] <= 'z') &&
          !((*s)[l] >= 'A' && (*s)[l] <= 'Z')) {
         *t = types[i].t;
         *s += l;
         return true;
      }
   }
   return false;
}

static bool
parse_uint(const char **s, unsigned *v)
{
   char *end;
   const unsigned long x = strtoul(*s, &end, 10);
   if (end == *s)
      return false;
   *v = (unsigned)x;
   *s = end;
   return true;
}

static bool
parse_ref(const char **sp, struct reg_ref *r)
{
   const char *s = skip_ws(*sp);
   memset(r, 0, sizeof(*r));
   r->type = ELK_REGISTER_TYPE_UW;
   static const struct { const char *n; enum ref_kind k; } named[] = {
      { "amask", REF_AMASK }, { "imask", REF_IMASK }, { "lmask", REF_LMASK },
      { "cmask", REF_CMASK }, { "dmask", REF_DMASK }, { "istack", REF_ISTACK },
      { "lstack", REF_LSTACK }, { "imsd", REF_IMSD }, { "lmsd", REF_LMSD },
      { "ip", REF_IP },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(named); i++) {
      const size_t l = strlen(named[i].n);
      if (strncmp(s, named[i].n, l) == 0 &&
          !(s[l] >= 'a' && s[l] <= 'z') && !(s[l] >= '0' && s[l] <= '9')) {
         r->kind = named[i].k;
         *sp = s + l;
         return true;
      }
   }
   if (strncmp(s, "f0.", 3) == 0) {
      s += 3;
      r->kind = REF_F0;
      if (!parse_uint(&s, &r->sub) || r->sub > 1)
         return false;
      *sp = s;
      return true;
   }
   if (strncmp(s, "a0.", 3) == 0) {
      s += 3;
      r->kind = REF_A0;
      if (!parse_uint(&s, &r->sub) || r->sub > 7)
         return false;
      *sp = s;
      return true;
   }
   if (strncmp(s, "cr0.", 4) == 0 || strncmp(s, "sr0.", 4) == 0) {
      r->kind = s[0] == 'c' ? REF_CR0 : REF_SR0;
      s += 4;
      r->type = ELK_REGISTER_TYPE_UD;
      if (!parse_uint(&s, &r->sub) || r->sub > 3)
         return false;
      *sp = s;
      return true;
   }
   if (strncmp(s, "acc", 3) == 0) {
      s += 3;
      r->kind = REF_ACC;
      if (!parse_uint(&s, &r->nr) || r->nr > 1 || *s != ':')
         return false;
      s++;
      if (!parse_type(&s, &r->type))
         return false;
      *sp = s;
      return true;
   }
   if (s[0] == 'g' || s[0] == 'r' || s[0] == 'm') {
      r->kind = s[0] == 'm' ? REF_MRF : REF_GRF;
      s++;
      if (!parse_uint(&s, &r->nr))
         return false;
      if (*s == '.') {
         s++;
         if (!parse_uint(&s, &r->sub))
            return false;
      }
      if (*s != ':')
         return false;
      s++;
      if (!parse_type(&s, &r->type))
         return false;
      if (r->nr >= (r->kind == REF_MRF ? G4_NUM_MRF : G4_NUM_GRF))
         return false;
      *sp = s;
      return true;
   }
   return false;
}

struct value {
   bool undef;
   bool is_nan;
   uint32_t bits;               /* in the type's size */
   double f;                    /* for tolerance comparisons */
};

#define MAX_VALUES 512

static unsigned
type_bytes(enum elk_reg_type t)
{
   return elk_reg_type_to_size(t);
}

/* values := value { "," value }; value := int | float | undef | value*N.
 * Stops at the end or at "tol=".
 */
static int
parse_values(const char **sp, enum elk_reg_type type, struct value *out,
             unsigned max)
{
   const char *s = *sp;
   unsigned n = 0;
   const bool is_f = type == ELK_REGISTER_TYPE_F;
   const unsigned size = type_bytes(type);
   const uint32_t mask = size >= 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
   for (;;) {
      s = skip_ws(s);
      struct value v;
      memset(&v, 0, sizeof(v));
      if (strncmp(s, "undef", 5) == 0) {
         v.undef = true;
         s += 5;
      } else if (is_f) {
         char *end;
         if (strncmp(s, "nan", 3) == 0) {
            v.is_nan = true;
            v.f = NAN;
            s += 3;
         } else if (strncmp(s, "-inf", 4) == 0) {
            v.f = -INFINITY;
            s += 4;
         } else if (strncmp(s, "inf", 3) == 0) {
            v.f = INFINITY;
            s += 3;
         } else if (strncmp(s, "0x", 2) == 0) {
            const unsigned long x = strtoul(s, &end, 16);
            if (end == s)
               return -1;
            v.bits = (uint32_t)x;
            float f;
            memcpy(&f, &v.bits, 4);
            v.f = f;
            v.is_nan = isnan(f);
            s = end;
            goto have;
         } else {
            v.f = strtod(s, &end);
            if (end == s)
               return -1;
            s = end;
         }
         const float f = (float)v.f;
         memcpy(&v.bits, &f, 4);
         if (v.is_nan)
            v.bits = 0x7fc00000u;
      } else {
         char *end;
         long long x;
         if (s[0] == '-' || s[0] == '+')
            x = strtoll(s, &end, 0);
         else
            x = (long long)strtoull(s, &end, 0);
         if (end == s)
            return -1;
         v.bits = (uint32_t)x & mask;
         v.f = (double)x;
         s = end;
      }
   have:
      s = skip_ws(s);
      unsigned rep = 1;
      if (*s == '*') {
         s++;
         s = skip_ws(s);
         if (!parse_uint(&s, &rep))
            return -1;
         s = skip_ws(s);
      }
      for (unsigned i = 0; i < rep; i++) {
         if (n >= max)
            return -1;
         out[n++] = v;
      }
      if (*s != ',')
         break;
      s++;
   }
   *sp = s;
   return (int)n;
}

/* ------------------------------------------------------------------------
 * Thread state access for set/expect
 * ------------------------------------------------------------------------ */

static bool
set_ref(struct g4_thread *t, const struct reg_ref *r, const struct value *v,
        unsigned n)
{
   switch (r->kind) {
   case REF_GRF:
   case REF_MRF: {
      const unsigned size = type_bytes(r->type);
      const unsigned limit = (r->kind == REF_MRF ? G4_NUM_MRF : G4_NUM_GRF) * 32;
      uint8_t *file = r->kind == REF_MRF ? &t->mrf[0].ub[0] : &t->grf[0].ub[0];
      uint32_t *def = r->kind == REF_MRF ? t->mrf_def : t->grf_def;
      const unsigned base = r->nr * 32 + r->sub * size;
      for (unsigned i = 0; i < n; i++) {
         const unsigned a = base + i * size;
         if (a + size > limit)
            return false;
         if (v[i].undef)
            continue;
         memcpy(file + a, &v[i].bits, size);
         for (unsigned b = 0; b < size; b++)
            def[(a + b) / 32] |= 1u << ((a + b) % 32);
      }
      return true;
   }
   case REF_F0:
      if (n != 1)
         return false;
      t->f0[r->sub] = (uint16_t)v[0].bits;
      t->f0_def[r->sub] = 0xffff;
      return true;
   case REF_A0:
      for (unsigned i = 0; i < n; i++) {
         if (r->sub + i >= 8)
            return false;
         if (v[i].undef)
            continue;
         t->a0[r->sub + i] = (uint16_t)v[i].bits;
         t->a0_def |= (uint16_t)(1u << (r->sub + i));
      }
      return true;
   case REF_ACC:
      for (unsigned i = 0; i < n; i++) {
         if (i >= 16)
            return false;
         if (v[i].undef)
            continue;
         if (r->type == ELK_REGISTER_TYPE_F) {
            float f;
            memcpy(&f, &v[i].bits, 4);
            t->acc.f[r->nr][i] = f;
            t->acc.is_float[r->nr] |= (uint16_t)(1u << i);
         } else {
            struct g4_vals tmp;
            memset(&tmp, 0, sizeof(tmp));
            const unsigned size = type_bytes(r->type);
            int64_t x = v[i].bits;
            if (r->type == ELK_REGISTER_TYPE_D)
               x = (int32_t)v[i].bits;
            else if (r->type == ELK_REGISTER_TYPE_W)
               x = (int16_t)v[i].bits;
            else if (r->type == ELK_REGISTER_TYPE_B)
               x = (int8_t)v[i].bits;
            (void)size;
            t->acc.i[r->nr][i] = x;
            t->acc.is_float[r->nr] &= (uint16_t)~(1u << i);
         }
         t->acc.def[r->nr] |= (uint16_t)(1u << i);
      }
      return true;
   case REF_AMASK:
      t->amask = (uint16_t)v[0].bits;
      return n == 1;
   case REF_IMASK:
      t->imask = (uint16_t)v[0].bits;
      return n == 1;
   case REF_LMASK:
      t->lmask = (uint16_t)v[0].bits;
      return n == 1;
   case REF_CMASK:
      t->cmask = (uint16_t)v[0].bits;
      return n == 1;
   case REF_DMASK:
      t->dmask = (uint16_t)v[0].bits;
      t->sr0[1] = (t->sr0[1] & 0xffff0000u) | t->dmask;
      return n == 1;
   case REF_ISTACK:
   case REF_LSTACK: {
      if (n != 16)
         return false;
      uint8_t *st = r->kind == REF_ISTACK ? t->istack : t->lstack;
      for (unsigned i = 0; i < 16; i++)
         st[i] = v[i].bits & 0xf;
      return true;
   }
   case REF_IMSD:
      t->imsd = (uint8_t)v[0].bits;
      return n == 1;
   case REF_LMSD:
      t->lmsd = (uint8_t)v[0].bits;
      return n == 1;
   case REF_CR0:
   case REF_SR0:
      for (unsigned i = 0; i < n; i++) {
         if (r->sub + i >= 4)
            return false;
         if (!v[i].undef)
            (r->kind == REF_CR0 ? t->cr0 : t->sr0)[r->sub + i] = v[i].bits;
      }
      return true;
   case REF_IP:
      t->ip = v[0].bits;
      return n == 1;
   }
   return false;
}

/* Actual value of element i of the reference: bits and, for floats, the
 * value; false if the element does not exist.
 */
static bool
get_ref(const struct g4_thread *t, const struct reg_ref *r, unsigned i,
        uint32_t *bits, double *f)
{
   *f = 0;
   switch (r->kind) {
   case REF_GRF:
   case REF_MRF: {
      const unsigned size = type_bytes(r->type);
      const unsigned limit = (r->kind == REF_MRF ? G4_NUM_MRF : G4_NUM_GRF) * 32;
      const uint8_t *file = r->kind == REF_MRF ? &t->mrf[0].ub[0] : &t->grf[0].ub[0];
      const unsigned a = r->nr * 32 + r->sub * size + i * size;
      if (a + size > limit)
         return false;
      *bits = 0;
      memcpy(bits, file + a, size);
      if (r->type == ELK_REGISTER_TYPE_F) {
         float ff;
         memcpy(&ff, bits, 4);
         *f = ff;
      } else {
         *f = (double)*bits;
      }
      return true;
   }
   case REF_F0:
      *bits = t->f0[r->sub];
      return i == 0;
   case REF_A0:
      *bits = r->sub + i < 8 ? t->a0[r->sub + i] : 0;
      return r->sub + i < 8;
   case REF_ACC: {
      if (i >= 16)
         return false;
      const bool af = (t->acc.is_float[r->nr] >> i) & 1;
      if (r->type == ELK_REGISTER_TYPE_F) {
         const float ff = af ? (float)t->acc.f[r->nr][i] : (float)t->acc.i[r->nr][i];
         memcpy(bits, &ff, 4);
         *f = ff;
      } else {
         const int64_t x = af ? (int64_t)t->acc.f[r->nr][i] : t->acc.i[r->nr][i];
         const unsigned size = type_bytes(r->type);
         *bits = (uint32_t)x & (size >= 4 ? 0xffffffffu : (1u << (8 * size)) - 1);
         *f = (double)x;
      }
      return true;
   }
   case REF_AMASK:
      *bits = t->amask;
      return i == 0;
   case REF_IMASK:
      *bits = t->imask;
      return i == 0;
   case REF_LMASK:
      *bits = t->lmask;
      return i == 0;
   case REF_CMASK:
      *bits = t->cmask;
      return i == 0;
   case REF_DMASK:
      *bits = t->dmask;
      return i == 0;
   case REF_ISTACK:
      *bits = t->istack[i & 15];
      return i < 16;
   case REF_LSTACK:
      *bits = t->lstack[i & 15];
      return i < 16;
   case REF_IMSD:
      *bits = t->imsd;
      return i == 0;
   case REF_LMSD:
      *bits = t->lmsd;
      return i == 0;
   case REF_CR0:
      *bits = r->sub + i < 4 ? t->cr0[r->sub + i] : 0;
      return r->sub + i < 4;
   case REF_SR0:
      *bits = r->sub + i < 4 ? t->sr0[r->sub + i] : 0;
      return r->sub + i < 4;
   case REF_IP:
      *bits = t->ip;
      return i == 0;
   }
   return false;
}

/* ------------------------------------------------------------------------
 * One test
 * ------------------------------------------------------------------------ */

struct test_result {
   unsigned failures;
   unsigned unverified;
   bool stub;
   bool input_error;
};

static void PRINTFLIKE(4, 5)
fail(struct test_result *res, const char *name, const struct g4t_entry *e,
     const char *fmt, ...)
{
   va_list ap;
   printf("  FAIL %s:%u: ", name, e ? e->line : 0);
   va_start(ap, fmt);
   vprintf(fmt, ap);
   va_end(ap);
   printf("\n");
   res->failures++;
}

static bool
same_qualifier(const char *a, const char *b)
{
   if (a == NULL || b == NULL)
      return a == b;
   return strcmp(a, b) == 0;
}

static bool
parse_tol(const char *s, double *rel, double *abs_tol, unsigned *ulp)
{
   s = skip_ws(s);
   if (strncmp(s, "tol=", 4) != 0)
      return false;
   s += 4;
   *rel = *abs_tol = 0;
   *ulp = 0;
   if (strncmp(s, "rel", 3) == 0) {
      *rel = strtod(s + 3, NULL);
      return true;
   }
   if (strncmp(s, "abs", 3) == 0) {
      *abs_tol = strtod(s + 3, NULL);
      return true;
   }
   if (strncmp(s, "ulp", 3) == 0) {
      *ulp = (unsigned)strtoul(s + 3, NULL, 10);
      return true;
   }
   return false;
}

static bool
float_close(uint32_t abits, double a, const struct value *e, double rel,
            double abs_tol, unsigned ulp)
{
   if (e->is_nan)
      return isnan(a);
   if (isnan(a))
      return false;
   if (ulp) {
      int64_t x = (int32_t)abits, y = (int32_t)e->bits;
      if (x < 0)
         x = INT32_MIN - x;
      if (y < 0)
         y = INT32_MIN - y;
      return llabs(x - y) <= (long long)ulp;
   }
   const double d = fabs(a - e->f);
   if (abs_tol > 0)
      return d <= abs_tol;
   return d <= rel * fabs(e->f) || a == e->f;
}

static void
check_reg_expect(const char *name, const struct g4t_entry *e,
                 const struct g4_thread *t, struct test_result *res)
{
   const char *s = e->value;
   struct reg_ref r;
   if (!parse_ref(&s, &r)) {
      fail(res, name, e, "bad register in '%s'", e->value);
      res->input_error = true;
      return;
   }
   s = skip_ws(s);
   const bool approx = *s == '~';
   if (*s != '=' && *s != '~') {
      fail(res, name, e, "expected '=' or '~' in '%s'", e->value);
      res->input_error = true;
      return;
   }
   s++;
   static struct value vals[MAX_VALUES];
   const enum elk_reg_type vt = r.kind == REF_GRF || r.kind == REF_MRF ||
                                r.kind == REF_ACC ? r.type : ELK_REGISTER_TYPE_UD;
   const int n = parse_values(&s, vt, vals, MAX_VALUES);
   if (n <= 0) {
      fail(res, name, e, "bad values in '%s'", e->value);
      res->input_error = true;
      return;
   }
   double rel = 0, abs_tol = 0;
   unsigned ulp = 0;
   if (approx && !parse_tol(s, &rel, &abs_tol, &ulp)) {
      fail(res, name, e, "'~' needs tol=rel X|abs X|ulp N");
      res->input_error = true;
      return;
   }
   for (int i = 0; i < n; i++) {
      if (vals[i].undef)
         continue;
      uint32_t bits;
      double f;
      if (!get_ref(t, &r, (unsigned)i, &bits, &f)) {
         fail(res, name, e, "element %d does not exist", i);
         return;
      }
      bool ok;
      if (vt == ELK_REGISTER_TYPE_F)
         ok = approx ? float_close(bits, f, &vals[i], rel, abs_tol, ulp)
                     : (vals[i].is_nan ? isnan(f) : bits == vals[i].bits);
      else
         ok = bits == vals[i].bits;
      if (!ok) {
         if (vt == ELK_REGISTER_TYPE_F)
            fail(res, name, e, "%s: element %d is %.9g (0x%08x), expected %.9g (0x%08x)",
                 e->value, i, f, bits, vals[i].f, vals[i].bits);
         else
            fail(res, name, e, "%s: element %d is 0x%x, expected 0x%x",
                 e->value, i, bits, vals[i].bits);
         return;
      }
   }
}

static void
check_send_expect(const char *name, const struct g4t_entry *e,
                  const struct run_ctx *ctx, struct test_result *res)
{
   const char *s = e->value + 5;   /* after "send[" */
   unsigned idx;
   if (!parse_uint(&s, &idx) || *s != ']') {
      fail(res, name, e, "bad send index");
      res->input_error = true;
      return;
   }
   s++;
   if (idx >= ctx->num_sends) {
      fail(res, name, e, "send[%u] not executed (%u sends)", idx, ctx->num_sends);
      return;
   }
   const struct send_rec *sr = &ctx->sends[idx];
   if (*s == '.') {
      s++;
      if (*s != 'm') {
         fail(res, name, e, "bad payload reference");
         res->input_error = true;
         return;
      }
      s++;
      unsigned k;
      enum elk_reg_type type;
      if (!parse_uint(&s, &k) || *s != ':' || (s++, !parse_type(&s, &type))) {
         fail(res, name, e, "bad payload reference");
         res->input_error = true;
         return;
      }
      s = skip_ws(s);
      if (*s != '=') {
         fail(res, name, e, "expected '='");
         res->input_error = true;
         return;
      }
      s++;
      static struct value vals[MAX_VALUES];
      const int n = parse_values(&s, type, vals, MAX_VALUES);
      const unsigned size = type_bytes(type);
      for (int i = 0; i < n; i++) {
         if (vals[i].undef)
            continue;
         const unsigned a = k * 32 + (unsigned)i * size;
         if (a + size > sr->msg.mlen * 32) {
            fail(res, name, e, "payload element %d beyond mlen %u", i, sr->msg.mlen);
            return;
         }
         uint32_t bits = 0;
         memcpy(&bits, &sr->payload[0].ub[0] + a, size);
         if (type == ELK_REGISTER_TYPE_F && vals[i].is_nan) {
            float f;
            memcpy(&f, &bits, 4);
            if (isnan(f))
               continue;
         }
         if (bits != vals[i].bits) {
            fail(res, name, e, "payload m%u element %d is 0x%x, expected 0x%x",
                 k, i, bits, vals[i].bits);
            return;
         }
      }
      return;
   }
   for (;;) {
      s = skip_ws(s);
      if (*s == '\0')
         break;
      char key[16];
      unsigned kl = 0;
      while (*s && *s != '=' && *s != ' ' && kl + 1 < sizeof(key))
         key[kl++] = *s++;
      key[kl] = '\0';
      if (strcmp(key, "eot") == 0) {
         if (!sr->msg.eot)
            fail(res, name, e, "send[%u] has no EOT", idx);
         continue;
      }
      if (*s != '=') {
         fail(res, name, e, "bad send field '%s'", key);
         res->input_error = true;
         return;
      }
      s++;
      char *end;
      const unsigned long v = strtoul(s, &end, 0);
      s = end;
      unsigned long actual;
      if (strcmp(key, "sfid") == 0)
         actual = sr->msg.sfid;
      else if (strcmp(key, "mlen") == 0)
         actual = sr->msg.mlen;
      else if (strcmp(key, "rlen") == 0)
         actual = sr->msg.rlen;
      else if (strcmp(key, "desc") == 0)
         actual = sr->msg.desc;
      else if (strcmp(key, "emask") == 0)
         actual = sr->msg.emask;
      else if (strcmp(key, "exec") == 0)
         actual = sr->msg.exec_size;
      else if (strcmp(key, "mrf") == 0)
         actual = sr->msg.base_mrf;
      else {
         fail(res, name, e, "unknown send field '%s'", key);
         res->input_error = true;
         return;
      }
      if (actual != v)
         fail(res, name, e, "send[%u] %s=0x%lx, expected 0x%lx", idx, key, actual, v);
   }
}

static void
check_check_expect(const char *name, const struct g4t_entry *e,
                   const struct run_ctx *ctx, struct test_result *res)
{
   const char *s = skip_ws(e->value + 5);
   char id[64];
   unsigned l = 0;
   while (*s && *s != '@' && *s != ' ' && l + 1 < sizeof(id))
      id[l++] = *s++;
   id[l] = '\0';
   uint32_t ip = UINT32_MAX;
   int count = -1;
   if (strncmp(s, "@ip=", 4) == 0) {
      ip = (uint32_t)strtoul(s + 4, (char **)&s, 0);
   }
   s = skip_ws(s);
   if (strncmp(s, "count=", 6) == 0)
      count = atoi(s + 6);
   const enum g4_check cid = g4_check_from_name(id);
   if (cid == G4_CHECK_COUNT) {
      fail(res, name, e, "unknown checker '%s'", id);
      res->input_error = true;
      return;
   }
   int seen = 0;
   for (unsigned i = 0; i < ctx->num_events; i++) {
      if (ctx->events[i].id == cid && (ip == UINT32_MAX || ctx->events[i].ip == ip))
         seen++;
   }
   if (count >= 0 ? seen != count : seen == 0)
      fail(res, name, e, "checker %s%s fired %d time(s)", id,
           ip == UINT32_MAX ? "" : " at that ip", seen);
}

static bool
starts(const char *s, const char *p)
{
   return strncmp(s, p, strlen(p)) == 0;
}

/* The expectation values of one run. */
static void
check_run(const char *name, const struct g4t_file *tf, const char *qual,
          const struct g4_thread *t, enum g4_status st,
          const struct run_ctx *ctx, struct test_result *res)
{
   bool status_given = false;
   const bool p2 = p2_present();
   if (st == G4_ERR_STUB) {
      /* A shared function or hook of another package is not written yet:
       * nothing of this run can be compared.
       */
      res->stub = true;
      return;
   }
   for (unsigned n = 0;; n++) {
      const struct g4t_entry *e = g4t_get(tf, "expect", n);
      if (e == NULL)
         break;
      if (!same_qualifier(e->qualifier, qual))
         continue;
      const char *v = e->value;
      if (starts(v, "status ")) {
         status_given = true;
         const char *want = skip_ws(v + 7);
         const char *have = g4_status_name(st);
         if (st == G4_ERR_CHECK)
            have = "CHECK";
         if (strcmp(want, have) != 0)
            fail(res, name, e, "status %s, expected %s", have, want);
      } else if (starts(v, "check ")) {
         if (!p2) {
            res->unverified++;
            continue;
         }
         check_check_expect(name, e, ctx, res);
      } else if (strcmp(v, "no-check") == 0) {
         if (!p2) {
            res->unverified++;
            continue;
         }
         for (unsigned i = 0; i < ctx->num_events; i++) {
            const struct g4_check_desc *d = g4_check_info(ctx->events[i].id);
            fail(res, name, e, "checker %s fired at ip 0x%x: %s",
                 d ? d->name : "?", ctx->events[i].ip, ctx->events[i].detail);
         }
      } else if (starts(v, "defined ") || starts(v, "undefined ")) {
         if (!p2) {
            res->unverified++;
            continue;
         }
         const bool want = v[0] == 'd';
         const char *s = v + (want ? 8 : 10);
         struct reg_ref r;
         if (!parse_ref(&s, &r) || (r.kind != REF_GRF && r.kind != REF_MRF)) {
            fail(res, name, e, "bad register");
            res->input_error = true;
            continue;
         }
         const uint32_t *def = r.kind == REF_MRF ? t->mrf_def : t->grf_def;
         const unsigned size = type_bytes(r.type);
         const unsigned a = r.nr * 32 + r.sub * size;
         bool all = true, none = true;
         for (unsigned b = 0; b < size; b++) {
            const bool d = (def[(a + b) / 32] >> ((a + b) % 32)) & 1;
            all &= d;
            none &= !d;
         }
         if (want ? !all : !none)
            fail(res, name, e, "%s is not %s", s, want ? "defined" : "undefined");
      } else if (starts(v, "send[")) {
         check_send_expect(name, e, ctx, res);
      } else {
         check_reg_expect(name, e, t, res);
      }
   }
   if (!status_given && st != G4_OK) {
      if (st == G4_ERR_STUB)
         res->stub = true;
      else
         fail(res, name, NULL, "run ended with status %s", g4_status_name(st));
   }
}

static const char *
get_value(const struct g4t_file *tf, const char *key, const char *def)
{
   const struct g4t_entry *e = g4t_get(tf, key, 0);
   return e ? e->value : def;
}

static int
run_test(const char *path, const char *elk_asm, const char *cli_quirks)
{
   struct g4t_file tf;
   char err[512] = "";
   if (g4t_parse_file(&tf, path, err, sizeof(err)) != G4_OK) {
      printf("ERROR %s\n", err);
      return 2;
   }
   const char *name = get_value(&tf, "name", path);
   struct test_result res = { 0, 0, false, false };
   int rc = 0;
   uint8_t *bin = NULL, *code = NULL;
   struct g4_thread *t = NULL;
   struct g4_kernel k;
   memset(&k, 0, sizeof(k));

   if (strcmp(get_value(&tf, "kind", ""), "eu") != 0) {
      printf("ERROR %s: kind is not eu\n", name);
      rc = 2;
      goto out;
   }
   if (g4t_get(&tf, "skip", 0)) {
      printf("SKIP %s: %s\n", name, get_value(&tf, "skip", ""));
      goto out;
   }

   /* Program text. */
   char *source = NULL;
   const struct g4t_entry *asm_e = g4t_get(&tf, "asm", 0);
   const struct g4t_entry *file_e = g4t_get(&tf, "asm-file", 0);
   if (asm_e) {
      source = strdup(asm_e->value);
   } else if (file_e) {
      char p[PATH_MAX];
      const char *slash = strrchr(path, '/');
      snprintf(p, sizeof(p), "%.*s%s", slash ? (int)(slash - path + 1) : 0,
               path, file_e->value);
      size_t sz;
      source = read_file(p, &sz);
   }
   if (source == NULL) {
      printf("ERROR %s: no asm\n", name);
      rc = 2;
      goto out;
   }
   /* The end-of-program sentinel (see the top of the file). */
   const size_t sl = strlen(source);
   source = realloc(source, sl + 64);
   strcpy(source + sl, "\nnop;\n");

   size_t bin_size = 0;
   bin = assemble(elk_asm, source, &bin_size, err, sizeof(err));
   free(source);
   if (bin == NULL) {
      printf("ERROR %s: %s\n", name, err);
      rc = 2;
      goto out;
   }

   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      printf("ERROR %s: no g4x devinfo\n", name);
      rc = 2;
      goto out;
   }
   size_t code_size = bin_size;
   const bool do_compact = strcmp(get_value(&tf, "compact", "yes"), "no") != 0;
   if (do_compact) {
      code = compact(&isa, bin, bin_size, &code_size);
   } else {
      code = malloc(bin_size);
      memcpy(code, bin, bin_size);
   }

   static const char *const stages[] = { "vs", "fs", "clip", "sf" };
   enum g4_stage stage = G4_STAGE_FS;
   const char *stage_s = get_value(&tf, "stage", "fs");
   for (unsigned i = 0; i < ARRAY_SIZE(stages); i++) {
      if (strcmp(stage_s, stages[i]) == 0)
         stage = (enum g4_stage)i;
   }
   if (g4_kernel_decode(&k, &devinfo, &isa, stage, code, (uint32_t)code_size) != G4_OK) {
      printf("ERROR %s: decode failed\n", name);
      rc = 2;
      goto out;
   }
   k.grf_count = (unsigned)strtoul(get_value(&tf, "grf-count", "128"), NULL, 0);

   const unsigned simd = (unsigned)strtoul(get_value(&tf, "simd", "8"), NULL, 0);
   const uint16_t dmask = (uint16_t)strtoul(
      get_value(&tf, "dmask", simd == 16 ? "0xffff" : "0x00ff"), NULL, 0);
   const bool alt = strcmp(get_value(&tf, "fp", "ieee"), "alt") == 0;
   const bool spf = strtoul(get_value(&tf, "spf", "0"), NULL, 0) != 0;
   const uint64_t step_limit = strtoull(get_value(&tf, "step-limit", "10000"), NULL, 0);
   const bool fallthrough = strcmp(get_value(&tf, "end", "fallthrough"), "eot") != 0;
   const struct g4t_entry *fill_e = g4t_get(&tf, "fill", 0);

   /* Runs: the base run and one per distinct expect qualifier. */
   const char *quals[16];
   unsigned nq = 0;
   quals[nq++] = NULL;
   for (unsigned n = 0;; n++) {
      const struct g4t_entry *e = g4t_get(&tf, "expect", n);
      if (e == NULL)
         break;
      bool seen = false;
      for (unsigned q = 0; q < nq; q++)
         seen |= same_qualifier(quals[q], e->qualifier);
      if (!seen && nq < ARRAY_SIZE(quals))
         quals[nq++] = e->qualifier;
   }

   t = malloc(sizeof(*t));
   struct run_ctx *ctx = malloc(sizeof(*ctx));
   bool quirk_fallback = false, allow_stub = false;
   for (unsigned q = 0; q < nq; q++) {
      struct g4_env env;
      g4_env_init(&env);
      env.sfid.math = rec_math;
      env.sfid.sampler = rec_other;
      env.sfid.dp_read = rec_other;
      env.sfid.dp_write = rec_other;
      env.sfid.urb = rec_other;
      env.report = sink;
      env.user = ctx;
      env.step_limit = step_limit;
      env.trace = trace_out;
      memset(ctx, 0, sizeof(*ctx));
      ctx->fallthrough_ip = fallthrough ? k.size : UINT32_MAX;

      if (!apply_quirks(&env.quirks, get_value(&tf, "quirks", NULL), &quirk_fallback) ||
          !apply_quirks(&env.quirks, cli_quirks, &quirk_fallback) ||
          !apply_quirks(&env.quirks, quals[q], &quirk_fallback)) {
         res.input_error = true;
         break;
      }
      for (unsigned n = 0;; n++) {
         const struct g4t_entry *e = g4t_get(&tf, "allow", n);
         if (e == NULL)
            break;
         const enum g4_status as = g4_allow_parse(&env, e->value);
         if (as == G4_ERR_STUB)
            allow_stub = true;
         else if (as != G4_OK) {
            printf("ERROR %s:%u: bad allow '%s'\n", name, e->line, e->value);
            res.input_error = true;
         }
      }
      if (fallthrough && env.num_allow < G4_MAX_ALLOW) {
         env.allow[env.num_allow].id = G4_CHECK_NO_EOT;
         env.allow[env.num_allow].ip = k.size;
         env.num_allow++;
      }

      g4_thread_init(t, &k, &env, 0, dmask, alt, spf);
      t->dispatch_width = simd;
      if (fill_e) {
         const uint32_t pat = (uint32_t)strtoul(fill_e->value, NULL, 0);
         for (unsigned r = 0; r < G4_NUM_GRF; r++)
            for (unsigned d = 0; d < 8; d++)
               t->grf[r].ud[d] = pat;
      }
      for (unsigned n = 0;; n++) {
         const struct g4t_entry *e = g4t_get(&tf, "set", n);
         if (e == NULL)
            break;
         const char *s = e->value;
         struct reg_ref r;
         static struct value vals[MAX_VALUES];
         bool ok = parse_ref(&s, &r);
         if (ok) {
            s = skip_ws(s);
            ok = *s == '=';
            s++;
         }
         int nv = -1;
         if (ok) {
            const enum elk_reg_type vt = r.kind == REF_GRF || r.kind == REF_MRF ||
                                         r.kind == REF_ACC ? r.type : ELK_REGISTER_TYPE_UD;
            nv = parse_values(&s, vt, vals, MAX_VALUES);
            ok = nv > 0 && *skip_ws(s) == '\0' && set_ref(t, &r, vals, (unsigned)nv);
         }
         if (!ok) {
            printf("ERROR %s:%u: bad set '%s'\n", name, e->line, e->value);
            res.input_error = true;
         }
      }
      if (res.input_error)
         break;

      if (trace_out)
         fprintf(trace_out, "%s run %s\n", name, quals[q] ? quals[q] : "(base)");
      enum g4_status st = g4_thread_run(t);
      if (fallthrough && st == G4_ERR_NO_EOT && t->ip == k.size)
         st = G4_OK;
      if (verbose)
         printf("  run %s: status %s, %u send(s), %u event(s)\n",
                quals[q] ? quals[q] : "(base)", g4_status_name(st),
                ctx->num_sends, ctx->num_events);
      check_run(name, &tf, quals[q], t, st, ctx, &res);
   }
   free(ctx);

   if (res.input_error)
      rc = 2;
   else if (res.failures)
      rc = 1;
   else if (res.stub)
      rc = 3;
   printf("%s %s", rc == 0 ? "PASS" : rc == 1 ? "FAIL" : rc == 3 ? "STUB" : "ERROR", name);
   if (res.unverified)
      printf(" (%u checker expectation(s) unverified: P2 stubs)", res.unverified);
   if (quirk_fallback)
      printf(" (quirk spec applied by the runner: g4_quirks_parse is a stub)");
   if (allow_stub)
      printf(" (allow: ignored, g4_allow_parse is a stub)");
   printf("\n");

out:
   g4_kernel_finish(&k);
   free(t);
   free(code);
   free(bin);
   g4t_free(&tf);
   return rc;
}

/* ------------------------------------------------------------------------
 * Decode cross-check (elk tests/gen4.5)
 * ------------------------------------------------------------------------ */

static unsigned
stride_enc(unsigned s)
{
   unsigned e = 0;
   while (s) {
      e++;
      s >>= 1;
   }
   return e;
}

static unsigned
log2u(unsigned v)
{
   unsigned e = 0;
   while (v > 1) {
      e++;
      v >>= 1;
   }
   return e;
}

/* Rebuilds the instruction word from struct g4_insn alone, with the elk
 * setters.  Equality with the decoded word shows that the decode keeps
 * every field.
 */
#define ENCODE_SRC(n)                                                        \
static void                                                                  \
encode_src##n(const struct intel_device_info *devinfo, elk_inst *w,          \
              unsigned am, const struct g4_operand *op)                      \
{                                                                            \
   elk_inst_set_src##n##_file_type(devinfo, w, op->file, op->type);          \
   if (op->file == ELK_IMMEDIATE_VALUE) {                                    \
      elk_inst_set_imm_ud(devinfo, w, op->imm);                              \
      return;                                                                \
   }                                                                         \
   elk_inst_set_src##n##_negate(devinfo, w, op->negate);                     \
   elk_inst_set_src##n##_abs(devinfo, w, op->abs);                           \
   elk_inst_set_src##n##_vstride(devinfo, w, op->vstride_1d                  \
                                 ? ELK_VERTICAL_STRIDE_ONE_DIMENSIONAL       \
                                 : stride_enc(op->vstride));                 \
   if (am == ELK_ALIGN_1) {                                                  \
      elk_inst_set_src##n##_width(devinfo, w, log2u(op->width));             \
      elk_inst_set_src##n##_hstride(devinfo, w, stride_enc(op->hstride));    \
   } else {                                                                  \
      elk_inst_set_src##n##_da16_swiz_x(devinfo, w, op->swizzle[0]);         \
      elk_inst_set_src##n##_da16_swiz_y(devinfo, w, op->swizzle[1]);         \
      elk_inst_set_src##n##_da16_swiz_z(devinfo, w, op->swizzle[2]);         \
      elk_inst_set_src##n##_da16_swiz_w(devinfo, w, op->swizzle[3]);         \
   }                                                                         \
   if (!op->indirect) {                                                      \
      elk_inst_set_src##n##_address_mode(devinfo, w, ELK_ADDRESS_DIRECT);    \
      elk_inst_set_src##n##_da_reg_nr(devinfo, w, op->nr);                   \
      if (am == ELK_ALIGN_1)                                                 \
         elk_inst_set_src##n##_da1_subreg_nr(devinfo, w, op->subnr);         \
      else                                                                   \
         elk_inst_set_src##n##_da16_subreg_nr(devinfo, w, op->subnr / 16);   \
   } else {                                                                  \
      elk_inst_set_src##n##_address_mode(devinfo, w,                         \
                                         ELK_ADDRESS_REGISTER_INDIRECT_REGISTER); \
      elk_inst_set_src##n##_ia_subreg_nr(devinfo, w, op->ia_subnr);          \
      if (am == ELK_ALIGN_1)                                                 \
         elk_inst_set_src##n##_ia1_addr_imm(devinfo, w,                      \
                                            (unsigned)op->ia_imm & 0x3ff);   \
      else                                                                   \
         elk_inst_set_src##n##_ia16_addr_imm(devinfo, w,                     \
                                             (unsigned)op->ia_imm & 0x3ff);  \
   }                                                                         \
}

ENCODE_SRC(0)
ENCODE_SRC(1)

static void
encode(const struct intel_device_info *devinfo, const struct g4_insn *in,
       elk_inst *w)
{
   memset(w, 0, sizeof(*w));
   elk_inst_set_hw_opcode(devinfo, w, in->hw_opcode);
   elk_inst_set_access_mode(devinfo, w, in->access_mode);
   elk_inst_set_mask_control(devinfo, w, in->nomask);
   elk_inst_set_no_dd_check(devinfo, w, (in->dep_ctrl >> 1) & 1);
   elk_inst_set_no_dd_clear(devinfo, w, in->dep_ctrl & 1);
   elk_inst_set_qtr_control(devinfo, w, in->compression);
   elk_inst_set_thread_control(devinfo, w, in->thread_ctrl);
   elk_inst_set_pred_control(devinfo, w, in->pred_ctrl);
   elk_inst_set_pred_inv(devinfo, w, in->pred_inv);
   elk_inst_set_exec_size(devinfo, w, log2u(in->exec_size));
   elk_inst_set_cond_modifier(devinfo, w, in->cmod);
   elk_inst_set_mask_control_ex(devinfo, w, in->mask_ctrl_ex);
   elk_inst_set_debug_control(devinfo, w, in->debug_ctrl);
   elk_inst_set_saturate(devinfo, w, in->saturate);
   elk_inst_set_flag_subreg_nr(devinfo, w, in->flag_subreg);

   const struct g4_operand *d = &in->dst;
   elk_inst_set_dst_file_type(devinfo, w, d->file, d->type);
   elk_inst_set_dst_hstride(devinfo, w, stride_enc(d->hstride));
   if (!d->indirect) {
      elk_inst_set_dst_address_mode(devinfo, w, ELK_ADDRESS_DIRECT);
      elk_inst_set_dst_da_reg_nr(devinfo, w, d->nr | (d->compr4 ? ELK_MRF_COMPR4 : 0));
      if (in->access_mode == ELK_ALIGN_1) {
         elk_inst_set_dst_da1_subreg_nr(devinfo, w, d->subnr);
      } else {
         elk_inst_set_dst_da16_subreg_nr(devinfo, w, d->subnr / 16);
         elk_inst_set_da16_writemask(devinfo, w, d->writemask);
      }
   } else {
      elk_inst_set_dst_address_mode(devinfo, w, ELK_ADDRESS_REGISTER_INDIRECT_REGISTER);
      elk_inst_set_dst_ia_subreg_nr(devinfo, w, d->ia_subnr);
      if (in->access_mode == ELK_ALIGN_1)
         elk_inst_set_dst_ia1_addr_imm(devinfo, w, (unsigned)d->ia_imm & 0x3ff);
      else
         elk_inst_set_dst_ia16_addr_imm(devinfo, w, (unsigned)d->ia_imm & 0x3f);
   }
   encode_src0(devinfo, w, in->access_mode, &in->src[0]);
   if (in->src[0].file == ELK_IMMEDIATE_VALUE)
      /* DW3 is src0's immediate: src1 has its file and type fields only. */
      elk_inst_set_src1_file_type(devinfo, w, in->src[1].file, in->src[1].type);
   else
      encode_src1(devinfo, w, in->access_mode, &in->src[1]);
   if (in->opcode == ELK_OPCODE_IF || in->opcode == ELK_OPCODE_IFF ||
       in->opcode == ELK_OPCODE_ELSE || in->opcode == ELK_OPCODE_ENDIF ||
       in->opcode == ELK_OPCODE_DO || in->opcode == ELK_OPCODE_WHILE ||
       in->opcode == ELK_OPCODE_BREAK || in->opcode == ELK_OPCODE_CONTINUE ||
       in->opcode == ELK_OPCODE_HALT) {
      elk_inst_set_gfx4_jump_count(devinfo, w, in->jump_count);
      elk_inst_set_gfx4_pop_count(devinfo, w, in->pop_count);
   }
   if (in->opcode == ELK_OPCODE_SEND) {
      elk_inst_set_send_desc(devinfo, w, in->send_desc);
      elk_inst_set_sfid(devinfo, w, in->sfid);
      elk_inst_set_eot(devinfo, w, in->eot);
   }
}

static int
parse_hex_bytes(const char *text, uint8_t **out, size_t *size)
{
   size_t cap = 256, n = 0;
   uint8_t *b = malloc(cap);
   const char *s = text;
   for (;;) {
      while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
         s++;
      if (*s == '\0')
         break;
      char *end;
      const unsigned long v = strtoul(s, &end, 16);
      if (end == s) {
         free(b);
         return -1;
      }
      if (n == cap)
         b = realloc(b, cap *= 2);
      b[n++] = (uint8_t)v;
      s = end;
   }
   *out = b;
   *size = n;
   return 0;
}

static int
decode_check(const char *asm_path, const char *elk_asm)
{
   char exp_path[PATH_MAX];
   snprintf(exp_path, sizeof(exp_path), "%s", asm_path);
   char *dot = strrchr(exp_path, '.');
   if (dot)
      *dot = '\0';
   strncat(exp_path, ".expected", sizeof(exp_path) - strlen(exp_path) - 1);

   size_t sz;
   char *src = read_file(asm_path, &sz);
   char *exp_text = read_file(exp_path, &sz);
   if (src == NULL || exp_text == NULL) {
      printf("ERROR %s: cannot read the .asm or .expected file\n", asm_path);
      free(src);
      free(exp_text);
      return 2;
   }
   uint8_t *expected = NULL;
   size_t exp_size = 0;
   if (parse_hex_bytes(exp_text, &expected, &exp_size) != 0 || exp_size % 16) {
      printf("ERROR %s: bad .expected\n", exp_path);
      free(src);
      free(exp_text);
      free(expected);
      return 2;
   }

   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   g4_devinfo_init_g4x(&devinfo, &isa);
   unsigned bad = 0;

   /* 1. The assembler reproduces the expected encoding. */
   char err[256];
   size_t bin_size = 0;
   uint8_t *bin = assemble(elk_asm, src, &bin_size, err, sizeof(err));
   if (bin == NULL) {
      printf("  FAIL %s: %s\n", asm_path, err);
      bad++;
   } else if (bin_size != exp_size || memcmp(bin, expected, exp_size) != 0) {
      printf("  FAIL %s: elk_asm output differs from %s\n", asm_path, exp_path);
      bad++;
   }

   /* 2. Decode the expected words; rebuild each from struct g4_insn. */
   struct g4_kernel k;
   if (g4_kernel_decode(&k, &devinfo, &isa, G4_STAGE_FS, expected,
                        (uint32_t)exp_size) != G4_OK ||
       k.num_insns != exp_size / 16) {
      printf("  FAIL %s: decode\n", asm_path);
      bad++;
   } else {
      for (unsigned i = 0; i < k.num_insns; i++) {
         const struct g4_insn *in = &k.insns[i];
         elk_inst w;
         encode(&devinfo, in, &w);
         if (in->opcode == ELK_OPCODE_ILLEGAL ||
             memcmp(&w, &in->raw, sizeof(w)) != 0) {
            printf("  FAIL %s insn %u: rebuilt word %016llx%016llx, decoded %016llx%016llx: ",
                   asm_path, i, (unsigned long long)w.data[1],
                   (unsigned long long)w.data[0],
                   (unsigned long long)in->raw.data[1],
                   (unsigned long long)in->raw.data[0]);
            g4_disasm_insn(stdout, &k, i);
            printf("\n");
            bad++;
         } else if (verbose) {
            printf("    ok ");
            g4_disasm_insn(stdout, &k, i);
            printf("\n");
         }
      }

      /* 3. The compacted program decodes to the same words (flow
       * control: jump counts are rewritten by compaction and compared
       * through the target instead; here each test instruction stands
       * alone, so only the other fields are compared).
       */
      size_t csize;
      uint8_t *cmp = compact(&isa, expected, exp_size, &csize);
      struct g4_kernel kc;
      if (g4_kernel_decode(&kc, &devinfo, &isa, G4_STAGE_FS, cmp,
                           (uint32_t)csize) != G4_OK) {
         printf("  FAIL %s: decode of the compacted program\n", asm_path);
         bad++;
      } else {
         unsigned j = 0, compacted = 0;
         for (unsigned i = 0; i < kc.num_insns; i++) {
            const struct g4_insn *c = &kc.insns[i];
            if (c->length == 8)
               compacted++;
            if (c->opcode == ELK_OPCODE_NENOP ||
                (c->opcode == ELK_OPCODE_NOP && i + 1 == kc.num_insns &&
                 j == k.num_insns))
               continue;
            if (j >= k.num_insns) {
               printf("  FAIL %s: compacted program has extra instructions\n", asm_path);
               bad++;
               break;
            }
            elk_inst a = c->raw, b = k.insns[j].raw;
            if (g4_is_flow(c)) {
               elk_inst_set_gfx4_jump_count(&devinfo, &a, 0);
               elk_inst_set_gfx4_jump_count(&devinfo, &b, 0);
            }
            if (memcmp(&a, &b, sizeof(a)) != 0) {
               printf("  FAIL %s insn %u: compacted form decodes differently\n",
                      asm_path, j);
               bad++;
            }
            j++;
         }
         if (j != k.num_insns) {
            printf("  FAIL %s: compacted program has %u of %u instructions\n",
                   asm_path, j, k.num_insns);
            bad++;
         }
         if (verbose)
            printf("    %u of %u instructions compacted\n", compacted, k.num_insns);
         g4_kernel_finish(&kc);
      }
      free(cmp);
   }
   printf("%s %s (%u instructions)\n", bad ? "FAIL" : "PASS", asm_path, k.num_insns);
   g4_kernel_finish(&k);
   free(bin);
   free(src);
   free(exp_text);
   free(expected);
   return bad ? 1 : 0;
}

int
g4sim_cmd_eu(int argc, char **argv)
{
   const char *elk_asm = NULL;
   const char *quirks = NULL;
   bool decode = false;
   int first = 1;
   while (first < argc && argv[first][0] == '-') {
      const char *o = argv[first];
      if (strcmp(o, "--elk-asm") == 0 && first + 1 < argc) {
         elk_asm = argv[++first];
      } else if (strcmp(o, "--quirk") == 0 && first + 1 < argc) {
         quirks = argv[++first];
      } else if (strcmp(o, "--decode") == 0) {
         decode = true;
      } else if (strcmp(o, "--trace") == 0) {
         trace_out = stdout;
      } else if (strcmp(o, "-v") == 0) {
         verbose = true;
      } else {
         fprintf(stderr, "usage: g4sim eu [--elk-asm PATH] [--quirk SPEC] [--trace] [-v] test.g4t...\n"
                         "       g4sim eu [--elk-asm PATH] --decode file.asm...\n");
         return 2;
      }
      first++;
   }
   if (first >= argc) {
      fprintf(stderr, "g4sim eu: no test files\n");
      return 2;
   }
   if (elk_asm == NULL)
      elk_asm = default_elk_asm();

   unsigned pass = 0, failed = 0, errors = 0, stubs = 0;
   for (int i = first; i < argc; i++) {
      const int rc = decode ? decode_check(argv[i], elk_asm)
                            : run_test(argv[i], elk_asm, quirks);
      if (rc == 0)
         pass++;
      else if (rc == 1)
         failed++;
      else if (rc == 3)
         stubs++;
      else
         errors++;
   }
   printf("g4sim eu: %u passed, %u failed, %u stub, %u error\n", pass, failed,
          stubs, errors);
   if (failed)
      return 1;
   if (errors)
      return 2;
   return stubs ? 3 : 0;
}
