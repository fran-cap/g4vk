/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Runs the golden execbuf (no findings expected) and every
 * mutation of rule_tests.def (exactly the named rule expected).
 *
 *    g4val-rules [NAME-or-RULE-ID...]     default: all
 *
 * Exit 77 (skip) while the walker is not implemented (P2).  A mutation
 * whose expected rule is still a STUB prints "stub" and does not fail.
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/ralloc.h"

#include "g4t_rules.h"

struct rule_test {
   const char *name;
   const char *id;
   void (*mutate)(struct g4t_mutation *m);
   const char *also;    /* space-separated further expected ids, or NULL */
};

static const struct rule_test tests[] = {
#define G4T_RULE_TEST(ident, rule_id) { #ident, rule_id, g4t_mutate_##ident, NULL },
#define G4T_RULE_TEST_ALSO(ident, rule_id, also, reason) \
   { #ident, rule_id, g4t_mutate_##ident, also },
#include "rule_tests.def"
#undef G4T_RULE_TEST_ALSO
#undef G4T_RULE_TEST
   { NULL, NULL, NULL, NULL },
};

static bool
selected(const struct rule_test *t, int argc, char **argv)
{
   if (argc < 2)
      return true;
   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], t->name) == 0 ||
          (t->id != NULL && strcmp(argv[i], t->id) == 0))
         return true;
   }
   return false;
}

static int
run(const struct g4val_spec *spec, const struct rule_test *t)
{
   void *ctx = ralloc_context(NULL);
   struct g4t_mutation m;
   memset(&m, 0, sizeof(m));
   m.mem_ctx = ctx;
   m.spec = spec;
   g4t_golden_opts_default(&m.opts);
   m.cap = g4t_build_golden(ctx, &m.opts, &m.info);
   if (m.cap == NULL) {
      fprintf(stderr, "%s: golden execbuf not built\n", t->name);
      ralloc_free(ctx);
      return 2;
   }
   if (t->mutate != NULL)
      t->mutate(&m);
   struct g4val_capture *cap = m.replace ? m.replace : m.cap;
   if (cap == NULL) {
      fprintf(stderr, "%s: mutation left no capture\n", t->name);
      ralloc_free(ctx);
      return 2;
   }
   /* A mutated pointer dword keeps its relocation consistent (K-01) unless
    * the test is about the relocation itself.
    */
   if (!m.raw_relocs)
      g4t_sync_relocs(cap);
   const char *ids[10] = { NULL };
   unsigned n = 0;
   if (t->id != NULL)
      ids[n++] = t->id;
   for (unsigned i = 0; i < 4 && m.also[i] != NULL; i++)
      ids[n++] = m.also[i];
   /* Ids declared in rule_tests.def (G4T_RULE_TEST_ALSO). */
   char also[64] = "";
   if (t->also != NULL)
      snprintf(also, sizeof(also), "%s", t->also);
   char *save = NULL;
   for (char *id = strtok_r(also, " ", &save); id != NULL && n < 9;
        id = strtok_r(NULL, " ", &save))
      ids[n++] = id;
   const struct g4val_capture *caps[2] = { m.before, cap };
   const int r = m.before ? g4t_expect_rules_seq(caps, 2, ids, stderr)
                          : g4t_expect_rules(cap, ids, stderr);
   ralloc_free(ctx);
   return r;
}

/* Waiver selectors (g4val_waivers_load): the U-16 mutation checked with a
 * waiver line, the draw annotated internal or not, a workload name or not.
 * Returns the number of failed expectations.
 */
static unsigned
waiver_case(const struct g4val_spec *spec, const char *line, bool internal,
            const char *workload, bool expect_waived)
{
   void *ctx = ralloc_context(NULL);
   struct g4t_mutation m;
   memset(&m, 0, sizeof(m));
   m.mem_ctx = ctx;
   m.spec = spec;
   g4t_golden_opts_default(&m.opts);
   m.cap = g4t_build_golden(ctx, &m.opts, &m.info);
   unsigned fail = 0;
   char path[] = "/tmp/g4val-waivers-XXXXXX";
   const int fd = mkstemp(path);
   FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
   if (m.cap == NULL || m.cap->ann == NULL || m.cap->ann->draw_count == 0 || f == NULL) {
      fprintf(stderr, "waivers: setup failed\n");
      if (f != NULL)
         fclose(f);
      ralloc_free(ctx);
      return 1;
   }
   fprintf(f, "# test\n%s\n", line);
   fclose(f);
   g4t_mutate_u16_computed_depth_layer1(&m);
   g4t_sync_relocs(m.cap);
   if (internal)
      ((struct g4val_cap_ann_draw *)m.cap->ann->draws)[0].flags |= G4VAL_ANN_DRAW_INTERNAL;

   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.pci_id = m.cap->pci_id;
   opts.flags = G4VAL_OPT_QUIET;
   opts.waivers_path = path;
   opts.workload = workload;
   char err[256] = "";
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   unlink(path);
   if (v == NULL) {
      fprintf(stderr, "waivers: %s\n", err);
      ralloc_free(ctx);
      return 1;
   }
   g4val_check_execbuf(v, m.cap, NULL);
   bool seen = false, waived = false;
   for (uint32_t i = 0; i < g4val_finding_count(v); i++) {
      const struct g4val_finding *x = g4val_finding_get(v, i);
      if (x->rule == G4VAL_RULE_U_16) {
         seen = true;
         waived |= x->waived;
      }
   }
   if (!seen || waived != expect_waived || g4val_gate_failed(v) == expect_waived) {
      fprintf(stderr, "waivers: \"%s\" internal=%d workload=%s: U-16 %s, %s, gate %s\n",
              line, internal, workload ? workload : "-", seen ? "reported" : "missing",
              waived ? "waived" : "not waived", g4val_gate_failed(v) ? "fails" : "passes");
      fail = 1;
   }
   g4val_destroy(v);
   ralloc_free(ctx);
   return fail;
}

static unsigned
waiver_tests(const struct g4val_spec *spec)
{
   unsigned fail = 0;
   const char *internal = "U-16 draw:internal internal depth write (test)";
   const char *by_case = "U-16 case:dEQP-VK.api.image_clearing.* clears (test)";
   fail += waiver_case(spec, internal, true, NULL, true);
   fail += waiver_case(spec, internal, false, NULL, false);
   fail += waiver_case(spec, by_case, false, "dEQP-VK.api.image_clearing.core.x", true);
   fail += waiver_case(spec, by_case, false, "dEQP-VK.draw.x", false);
   fail += waiver_case(spec, by_case, false, NULL, false);
   fail += waiver_case(spec, "U-16 g4t_builder.c:* site glob (test)", false, NULL, true);
   fail += waiver_case(spec, "U-16 nowhere.c:* site glob (test)", false, NULL, false);
   return fail;
}

/* STATUS item 16: the direct form (computed depth into a layer or level
 * other than 0) stays a HANG-class finding, the driver's fallback form (a
 * layer-0 temporary) is clean.  Returns the number of failed expectations.
 */
static unsigned
u16_fallback_tests(const struct g4val_spec *spec)
{
   unsigned fail = 0;
   const struct g4val_rule_info *ri = g4val_rule_info(G4VAL_RULE_U_16);
   if (ri == NULL || ri->sev != G4VAL_SEV_HANG || ri->status != G4VAL_STATUS_ACTIVE) {
      fprintf(stderr, "U-16: not an active HANG rule\n");
      fail++;
   }
   const struct rule_test clean = { "u16_redirected_layer0", NULL,
                                    g4t_mutate_u16_redirected_layer0, NULL };
   if (run(spec, &clean) != 0)
      fail++;
   return fail;
}

/* S-10 and B-06: views of one image that share no level or no layer are
 * clean.  WARN counts too (S-10 is one), which run() lets pass.  Returns the
 * number of failed expectations.
 */
static unsigned
subresource_tests(const struct g4val_spec *spec)
{
   static const struct rule_test clean[] = {
      { "s10_mip_step", NULL, g4t_mutate_s10_mip_step, NULL },
      { "s10_layer_step", NULL, g4t_mutate_s10_layer_step, NULL },
      { "b06_mip_step", NULL, g4t_mutate_b06_mip_step, NULL },
   };
   unsigned fail = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(clean); i++) {
      if (run(spec, &clean[i]) != 0) {
         fail++;
         continue;
      }
      void *ctx = ralloc_context(NULL);
      struct g4t_mutation m;
      memset(&m, 0, sizeof(m));
      m.mem_ctx = ctx;
      m.spec = spec;
      g4t_golden_opts_default(&m.opts);
      m.cap = g4t_build_golden(ctx, &m.opts, &m.info);
      clean[i].mutate(&m);
      g4t_sync_relocs(m.cap);
      struct g4val_options opts;
      g4val_options_init(&opts);
      opts.pci_id = m.cap->pci_id;
      opts.flags = G4VAL_OPT_QUIET;
      char err[256] = "";
      struct g4val *v = g4val_create(&opts, err, sizeof(err));
      struct g4val_exec_result res;
      if (v == NULL || g4val_check_execbuf(v, m.cap, &res) != G4VAL_OK) {
         fprintf(stderr, "%s: not checked\n", clean[i].name);
         fail++;
      } else if (g4val_finding_count(v) != 0) {
         fprintf(stderr, "%s: findings\n", clean[i].name);
         g4val_report_text(v, stderr);
         fail++;
      }
      if (v != NULL)
         g4val_destroy(v);
      ralloc_free(ctx);
   }
   return fail;
}

int
main(int argc, char **argv)
{
   char err[256] = "";
   struct g4val_spec *spec = g4val_spec_load(0x2a42, err, sizeof(err));
   if (spec == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return 2;
   }

   /* The golden execbuf itself: no finding above WARN. */
   const struct rule_test golden = { "golden", NULL, NULL };
   int status = run(spec, &golden);
   if (status == 77) {
      g4val_spec_destroy(spec);
      return 77;
   }
   printf("%-40s %s\n", "golden", status == 0 ? "pass" : "FAIL");

   unsigned passed = 0, failed = 0, stubs = 0;
   for (const struct rule_test *t = tests; t->name != NULL; t++) {
      if (!selected(t, argc, argv))
         continue;
      const int r = run(spec, t);
      printf("%-32s %-7s %s\n", t->name, t->id,
             r == 0 ? "pass" : r == G4T_EXPECT_STUB ? "stub" : "FAIL");
      if (r == 0)
         passed++;
      else if (r == G4T_EXPECT_STUB)
         stubs++;
      else
         failed++;
   }
   if (argc < 2) {
      const unsigned wf = waiver_tests(spec);
      printf("%-40s %s\n", "waiver selectors", wf == 0 ? "pass" : "FAIL");
      failed += wf;
      const unsigned uf = u16_fallback_tests(spec);
      printf("%-40s %s\n", "U-16 direct HANG, fallback clean", uf == 0 ? "pass" : "FAIL");
      failed += uf;
      const unsigned sf = subresource_tests(spec);
      printf("%-40s %s\n", "S-10, B-06 other level or layer clean", sf == 0 ? "pass" : "FAIL");
      failed += sf;
   }
   printf("%u passed, %u stub, %u failed\n", passed, stubs, failed);
   g4val_spec_destroy(spec);
   return status != 0 || failed != 0;
}
