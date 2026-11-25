/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  "g4sim eu": runner of the instruction-level tests (tests/README.md, kind: eu).
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P1 (decode + interpreter) implements it.  The contract is
 * in g4sim_private.h section 6 and tests/README.md.
 */

#include "g4sim_private.h"

int
g4sim_cmd_eu(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim eu: not implemented (P1)\n");
   return 3;
}
