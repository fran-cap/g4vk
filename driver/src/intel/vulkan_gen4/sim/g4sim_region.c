/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Operand fetch and store: regions, types, immediates, conversions, saturate.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim_private.h section 1.
 */

#include "g4sim_private.h"

enum g4_status
g4_fetch_src(struct g4_thread *t, const struct g4_insn *in, unsigned src,
             unsigned half, uint16_t emask, struct g4_vals *v)
{
   (void)t;
   (void)in;
   (void)src;
   (void)half;
   (void)emask;
   (void)v;
   return G4_ERR_STUB;
}

enum g4_status
g4_store_dst(struct g4_thread *t, const struct g4_insn *in, unsigned half,
             const struct g4_vals *r, uint16_t emask)
{
   (void)t;
   (void)in;
   (void)half;
   (void)r;
   (void)emask;
   return G4_ERR_STUB;
}
