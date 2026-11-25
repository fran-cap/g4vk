/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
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

#include <string.h>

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
   printf("%u passed, %u stub, %u failed\n", passed, stubs, failed);
   g4val_spec_destroy(spec);
   return status != 0 || failed != 0;
}
