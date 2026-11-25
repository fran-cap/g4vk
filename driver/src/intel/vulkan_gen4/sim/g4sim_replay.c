/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Replay of one capture; "g4sim replay" and "g4sim cmp".
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P5 (shared functions, payload, replay) implements it.  The contract is
 * in g4sim_private.h sections 4, 6 and 7.
 */

#include "g4sim_private.h"

enum g4_status
g4_replay(const struct g4c_file *f, struct g4_env *env,
          const struct g4_replay_options *opt)
{
   (void)f;
   (void)env;
   (void)opt;
   return G4_ERR_STUB;
}

int
g4sim_cmd_replay(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim replay: not implemented (P5)\n");
   return 3;
}

int
g4sim_cmd_cmp(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim cmp: not implemented (P5)\n");
   return 3;
}
