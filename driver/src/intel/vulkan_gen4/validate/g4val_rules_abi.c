/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Rules K-* (kernel ABI and driver invariants), design
 * section 3.2, except K-03, K-05 and K-06, which P2 implements in
 * g4val_resolve.c.  Stubs from P0: each check is empty and its line in
 * g4val_rules.def is STUB.
 *
 * To implement: g4val_check_K_01/02/04/07/08/09/10/11/12(); flip the line
 * to ACTIVE and add the test under tests/rules/ in the same change.  K-07
 * needs per-draw content hashes that only the shim can take (open point
 * for P1/P3).
 * Callable: as in g4val_rules_order.c.
 */

#include "g4val_priv.h"

G4VAL_STUB_CHECK(K_01)
G4VAL_STUB_CHECK(K_02)
G4VAL_STUB_CHECK(K_04)
G4VAL_STUB_CHECK(K_07)
G4VAL_STUB_CHECK(K_08)
G4VAL_STUB_CHECK(K_09)
G4VAL_STUB_CHECK(K_10)
G4VAL_STUB_CHECK(K_11)
G4VAL_STUB_CHECK(K_12)
