/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Rules S-* (surfaces) and M-* (samplers), design section 3.2.
 * Stubs from P0: each check is empty and its line in g4val_rules.def is
 * STUB.
 *
 * To implement: g4val_check_S_01() .. S_11() on ev->surf / ev->draw and
 * g4val_check_M_01() .. M_07() on ev->samp; flip the line to ACTIVE and
 * add the test under tests/rules/ in the same change.  S-08 and M-06 need
 * isl's format tables (link libisl in validate/meson.build).
 * Callable: as in g4val_rules_order.c.
 */

#include "g4val_priv.h"

G4VAL_STUB_CHECK(S_01)
G4VAL_STUB_CHECK(S_02)
G4VAL_STUB_CHECK(S_03)
G4VAL_STUB_CHECK(S_04)
G4VAL_STUB_CHECK(S_05)
G4VAL_STUB_CHECK(S_06)
G4VAL_STUB_CHECK(S_07)
G4VAL_STUB_CHECK(S_08)
G4VAL_STUB_CHECK(S_09)
G4VAL_STUB_CHECK(S_10)
G4VAL_STUB_CHECK(S_11)

G4VAL_STUB_CHECK(M_01)
G4VAL_STUB_CHECK(M_02)
G4VAL_STUB_CHECK(M_03)
G4VAL_STUB_CHECK(M_04)
G4VAL_STUB_CHECK(M_05)
G4VAL_STUB_CHECK(M_06)
G4VAL_STUB_CHECK(M_07)
