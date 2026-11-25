/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Thread payload builders (FS, VS; SF and CLIP at tier 3a).
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P5 (shared functions, payload, replay) implements it.  The contract is
 * in g4sim_private.h section 4.
 */

#include "g4sim_private.h"

void
g4_build_fs_payload(struct g4_thread *t, const struct g4_fs_dispatch *d)
{
   (void)t;
   (void)d;
}

void
g4_build_vs_payload(struct g4_thread *t, const struct g4_vs_dispatch *d)
{
   (void)t;
   (void)d;
}
