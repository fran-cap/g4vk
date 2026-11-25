/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  URB write: none, interleave, transpose; allocate (tier 3a).
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P5 (shared functions, payload, replay) implements it.  The contract is
 * in g4sim.h (g4_sf_urb).
 */

#include "g4sim_private.h"

enum g4_status
g4_sf_urb(struct g4_thread *t, struct g4_msg *m)
{
   (void)t;
   (void)m;
   return G4_ERR_STUB;
}
