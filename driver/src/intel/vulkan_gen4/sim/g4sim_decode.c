/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Pre-decode of a program buffer through the elk_inst_* accessors, uncompaction, the IP table.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim.h (g4_kernel_decode).
 */

#include "g4sim_private.h"

enum g4_status
g4_kernel_decode(struct g4_kernel *k, const struct intel_device_info *devinfo,
                 const struct elk_isa_info *isa, enum g4_stage stage,
                 const void *code, uint32_t size)
{
   (void)k;
   (void)devinfo;
   (void)isa;
   (void)stage;
   (void)code;
   (void)size;
   return G4_ERR_STUB;
}

void
g4_kernel_finish(struct g4_kernel *k)
{
   (void)k;
}

const struct g4_insn *
g4_kernel_insn_at(const struct g4_kernel *k, uint32_t ip)
{
   (void)k;
   (void)ip;
   return NULL;
}
