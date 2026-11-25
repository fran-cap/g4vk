/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  The interpreter loop of design 7.2, compression, SEND dispatch, trace, environment and thread setup.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim.h (g4_env_init, g4_thread_init, g4_thread_run, g4_disasm_insn).
 */

#include <string.h>

#include "g4sim_private.h"

void
g4_env_init(struct g4_env *env)
{
   memset(env, 0, sizeof(*env));
   env->step_limit = G4_DEFAULT_STEP_LIMIT;
}

void
g4_thread_init(struct g4_thread *t, const struct g4_kernel *k,
               struct g4_env *env, uint32_t entry_ip, uint16_t dmask,
               bool fp_alt, bool spf)
{
   (void)entry_ip;
   (void)dmask;
   (void)fp_alt;
   (void)spf;
   memset(t, 0, sizeof(*t));
   t->kernel = k;
   t->env = env;
}

enum g4_status
g4_thread_run(struct g4_thread *t)
{
   (void)t;
   return G4_ERR_STUB;
}

int
g4_disasm_insn(FILE *out, const struct g4_kernel *k, unsigned i)
{
   (void)out;
   (void)k;
   (void)i;
   return -1;
}
