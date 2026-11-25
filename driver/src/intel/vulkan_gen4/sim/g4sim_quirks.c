/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Quirk registry access and the G4SIM_QUIRKS / --quirk parser.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P2 (checkers, quirks, math, lint) implements it.  The contract is
 * in g4sim.h (quirks).
 */

#include <string.h>

#include "g4sim_private.h"

const struct g4_quirk_desc *
g4_quirk_info(enum g4_quirk q)
{
   (void)q;
   return NULL;
}

void
g4_quirks_set_defaults(struct g4_quirks *q)
{
   memset(q, 0, sizeof(*q));
}

enum g4_status
g4_quirks_parse(struct g4_quirks *q, const char *spec, char *err,
                size_t err_size)
{
   (void)q;
   (void)spec;
   (void)err;
   (void)err_size;
   return G4_ERR_STUB;
}

enum g4_status
g4_quirks_from_env(struct g4_quirks *q, char *err, size_t err_size)
{
   (void)q;
   (void)err;
   (void)err_size;
   return G4_ERR_STUB;
}

bool
g4_quirk_get(const struct g4_quirks *q, enum g4_quirk id)
{
   (void)q;
   (void)id;
   return false;
}

void
g4_quirk_set(struct g4_quirks *q, enum g4_quirk id, bool on)
{
   (void)q;
   (void)id;
   (void)on;
}

int
g4sim_cmd_quirks(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim quirks: not implemented (P2)\n");
   return 3;
}
