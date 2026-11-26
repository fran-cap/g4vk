/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Valid variants of the golden execbuf give no finding at all,
 * WARN included (g4val-rules only fails on findings above WARN):
 *
 *    golden             as built, annotated and unannotated
 *    hashed             every allocation with its record-time hash (K-07)
 *    relayout           the batch rebuilt by the mutation helper
 *    chain              the batch ends in MI_BATCH_BUFFER_START to a second
 *                       batch object (O-14, K-04 of the chain pointer)
 *    moved              the state object moved by the kernel model, every
 *                       relocation applied (K-01, K-02, K-04)
 *    repeat             the golden execbuf twice in one session (O-12)
 *    buffer             the sampled texture as a SURFTYPE_BUFFER of 1024
 *                       four-byte entries, the whole 4 KiB object (K-05:
 *                       Height holds bits [19:7] of the entry count)
 */

#include <string.h>

#include "util/ralloc.h"

#include "rules_p3.h"

static int
check(const char *name, const struct g4val_capture *const *caps, uint32_t count)
{
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.pci_id = caps[0]->pci_id;
   opts.flags = G4VAL_OPT_QUIET;
   char err[256];
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   if (v == NULL) {
      fprintf(stderr, "g4val_create: %s\n", err);
      return 1;
   }
   int ret = G4VAL_OK;
   for (uint32_t i = 0; i < count && ret == G4VAL_OK; i++) {
      struct g4val_exec_result res;
      ret = g4val_check_execbuf(v, caps[i], &res);
   }
   const uint32_t n = g4val_finding_count(v);
   const bool ok = ret == G4VAL_OK && n == 0;
   printf("%-24s %s\n", name, ok ? "pass" : "FAIL");
   if (ret != G4VAL_OK)
      fprintf(stderr, "%s: %s\n", name, g4val_status_string(ret));
   if (n != 0)
      g4val_report_text(v, stderr);
   g4val_destroy(v);
   return ok ? 0 : 1;
}

static void
init(struct g4t_mutation *m, void *ctx, const struct g4val_spec *spec,
     bool annotate)
{
   memset(m, 0, sizeof(*m));
   m->mem_ctx = ctx;
   m->spec = spec;
   g4t_golden_opts_default(&m->opts);
   m->opts.annotate = annotate;
   m->cap = g4t_build_golden(ctx, &m->opts, &m->info);
}

int
main(void)
{
   char err[256] = "";
   struct g4val_spec *spec = g4val_spec_load(0x2a42, err, sizeof(err));
   if (spec == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return 2;
   }
   void *ctx = ralloc_context(NULL);
   int failed = 0;
   struct g4t_mutation m;

   init(&m, ctx, spec, true);
   failed += check("golden", (const struct g4val_capture *const[]) { m.cap }, 1);
   init(&m, ctx, spec, false);
   failed += check("golden unannotated",
                   (const struct g4val_capture *const[]) { m.cap }, 1);

   init(&m, ctx, spec, true);
   g4t_p3_hash_allocs(&m);
   failed += check("hashed", (const struct g4val_capture *const[]) { m.cap }, 1);

   init(&m, ctx, spec, true);
   g4t_p3_relayout_golden(&m, false);
   failed += check("relayout", (const struct g4val_capture *const[]) { m.cap }, 1);

   init(&m, ctx, spec, true);
   failed += g4t_p3_chain(&m) == NULL;
   failed += check("chain", (const struct g4val_capture *const[]) { m.cap }, 1);

   init(&m, ctx, spec, true);
   g4t_move_obj(m.cap, m.info.obj[G4T_OBJ_STATE], 0x06000000, false);
   failed += check("moved", (const struct g4val_capture *const[]) { m.cap }, 1);

   init(&m, ctx, spec, true);
   g4t_p3_hash_allocs(&m);
   struct g4val_capture *again = g4val_capture_clone(ctx, m.cap);
   failed += check("repeat", (const struct g4val_capture *const[]) { m.cap, again }, 2);

   init(&m, ctx, spec, true);
   g4t_set(m.cap, &m.info, -1, G4T_ST_SS_TEX,
           G4VAL_F(spec, RENDER_SURFACE_STATE, SURFACE_TYPE), 4);
   g4t_set(m.cap, &m.info, -1, G4T_ST_SS_TEX,
           G4VAL_F(spec, RENDER_SURFACE_STATE, PITCH), 4 - 1);
   g4t_set(m.cap, &m.info, -1, G4T_ST_SS_TEX,
           G4VAL_F(spec, RENDER_SURFACE_STATE, WIDTH), 0x7f);
   g4t_set(m.cap, &m.info, -1, G4T_ST_SS_TEX,
           G4VAL_F(spec, RENDER_SURFACE_STATE, HEIGHT), 7);
   failed += check("buffer", (const struct g4val_capture *const[]) { m.cap }, 1);

   ralloc_free(ctx);
   g4val_spec_destroy(spec);
   printf("%d failed\n", failed);
   return failed != 0;
}
