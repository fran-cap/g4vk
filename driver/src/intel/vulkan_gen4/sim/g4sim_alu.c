/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Arithmetic, logic, compare, vector, line/pln, accumulator.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim_private.h section 1.
 */

#include "g4sim_private.h"

enum g4_status
g4_exec_alu(struct g4_thread *t, const struct g4_insn *in, unsigned half,
            const struct g4_vals *a, const struct g4_vals *b, struct g4_vals *r)
{
   (void)t;
   (void)in;
   (void)half;
   (void)a;
   (void)b;
   (void)r;
   return G4_ERR_STUB;
}

uint16_t
g4_compute_cond(const struct g4_insn *in, const struct g4_vals *a,
                const struct g4_vals *b, const struct g4_vals *r)
{
   (void)in;
   (void)a;
   (void)b;
   (void)r;
   return 0;
}
