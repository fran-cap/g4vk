/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Mutation-test contract between rules_main.c (P0) and the
 * mutation files rules_p3.c (P3) and rules_p4.c (P4).
 */

#ifndef G4T_RULES_H
#define G4T_RULES_H

#include "../g4t_builder.h"

struct g4t_mutation {
   void *mem_ctx;
   const struct g4val_spec *spec;       /* for G4VAL_F() handles */
   struct g4t_golden_opts opts;         /* may be changed before build */
   struct g4val_capture *cap;           /* the golden execbuf to mutate */
   struct g4t_golden_info info;
   /* Additional expected rule ids (NULL-terminated). */
   const char *also[4];
   /* Set to replace the capture entirely (builder-made execbufs). */
   struct g4val_capture *replace;
   /* Checked first, in the same session (rules with session state). */
   struct g4val_capture *before;
   /* Keep the relocation entries as the mutation left them; by default
    * rules_main.c runs g4t_sync_relocs() on the capture, so that a
    * mutation of a pointer dword does not also break K-01.
    */
   bool raw_relocs;
};

#define G4T_RULE_TEST(ident, id) \
   void g4t_mutate_##ident(struct g4t_mutation *m);
#include "rule_tests.def"
#undef G4T_RULE_TEST

/* Streams that must stay clean (rules_main.c). */
void g4t_mutate_u16_redirected_layer0(struct g4t_mutation *m);
void g4t_mutate_s10_mip_step(struct g4t_mutation *m);
void g4t_mutate_s10_layer_step(struct g4t_mutation *m);
void g4t_mutate_b06_mip_step(struct g4t_mutation *m);

#endif /* G4T_RULES_H */
