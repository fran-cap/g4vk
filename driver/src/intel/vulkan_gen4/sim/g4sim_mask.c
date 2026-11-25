/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Evaluate(), predication, flags, mask stacks, flow control.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim_private.h section 1.
 */

#include "g4sim_private.h"

uint16_t
g4_evaluate(struct g4_thread *t, const struct g4_insn *in, unsigned half,
            unsigned flags)
{
   (void)t;
   (void)in;
   (void)half;
   (void)flags;
   return 0;
}

bool
g4_is_flow(const struct g4_insn *in)
{
   (void)in;
   return false;
}

enum g4_status
g4_exec_flow(struct g4_thread *t, const struct g4_insn *in, uint32_t *next_ip)
{
   (void)t;
   (void)in;
   (void)next_ip;
   return G4_ERR_STUB;
}

void
g4_write_flag(struct g4_thread *t, const struct g4_insn *in, unsigned half,
              uint16_t cond, uint16_t emask)
{
   (void)t;
   (void)in;
   (void)half;
   (void)cond;
   (void)emask;
}
