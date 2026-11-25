/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay); reads of tier 2: P7.  Data port: render-target write, OWord block/dual block write and read, scratch.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P5 (shared functions, payload, replay); reads of tier 2: P7 implements it.  The contract is
 * in g4sim.h (g4_sf_dp_*).
 */

#include "g4sim_private.h"

enum g4_status
g4_sf_dp_write(struct g4_thread *t, struct g4_msg *m)
{
   (void)t;
   (void)m;
   return G4_ERR_STUB;
}

enum g4_status
g4_sf_dp_read(struct g4_thread *t, struct g4_msg *m)
{
   (void)t;
   (void)m;
   return G4_ERR_STUB;
}
