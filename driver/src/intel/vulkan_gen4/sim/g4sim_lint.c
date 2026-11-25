/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Tier-0 static checks and the independent mask-stack depth scan; "g4sim lint".
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P2 (checkers, quirks, math, lint) implements it.  The contract is
 * in g4sim.h (g4_lint_*) and g4sim_private.h section 6.
 */

#include "g4sim_private.h"

enum g4_status
g4_lint_kernel(const struct g4_kernel *k, struct g4_env *env,
               const struct g4_lint_options *opt)
{
   (void)k;
   (void)env;
   (void)opt;
   return G4_ERR_STUB;
}

enum g4_status
g4_lint_depth_scan(const struct g4_kernel *k, uint32_t entry,
                   unsigned *max_if_depth, unsigned *max_loop_depth)
{
   (void)k;
   (void)entry;
   (void)max_if_depth;
   (void)max_loop_depth;
   return G4_ERR_STUB;
}

int
g4sim_cmd_lint(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim lint: not implemented (P2)\n");
   return 3;
}
