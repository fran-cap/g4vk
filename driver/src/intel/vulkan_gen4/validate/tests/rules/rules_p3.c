/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Mutations for rules O, C and K: one g4t_mutate_<ident>()
 * per P3 line of rule_tests.def.  Example:
 *
 *    void
 *    g4t_mutate_c11_prim_zero(struct g4t_mutation *m)
 *    {
 *       g4t_set(m->cap, &m->info, G4T_PKT_PRIMITIVE, -1,
 *               G4VAL_F(m->spec, 3DPRIMITIVE, TOPOLOGY), 0);
 *    }
 *
 * Not implemented yet: no P3 tests.
 */

#include "g4t_rules.h"
