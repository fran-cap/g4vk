/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Rules O-* (ordering and re-emission, per execbuf), design
 * section 3.2.  Stubs from P0: each check is empty and its line in
 * g4val_rules.def is STUB, so it is never dispatched.
 *
 * To implement: g4val_check_O_01() .. g4val_check_O_15(), reading
 * ctx->state (g4val_priv.h) and the event; flip the line to ACTIVE and add
 * the test under tests/rules/ in the same change.
 * Callable: G4VAL_F() field handles, g4val_get*(), g4val_finding(),
 *    g4val_packet_site(), ctx->rule_scratch[rule], ctx->v->rule_session[rule].
 */

#include "g4val_priv.h"

G4VAL_STUB_CHECK(O_01)
G4VAL_STUB_CHECK(O_02)
G4VAL_STUB_CHECK(O_03)
G4VAL_STUB_CHECK(O_04)
G4VAL_STUB_CHECK(O_05)
G4VAL_STUB_CHECK(O_06)
G4VAL_STUB_CHECK(O_07)
G4VAL_STUB_CHECK(O_08)
G4VAL_STUB_CHECK(O_09)
G4VAL_STUB_CHECK(O_10)
G4VAL_STUB_CHECK(O_11)
G4VAL_STUB_CHECK(O_12)
G4VAL_STUB_CHECK(O_13)
G4VAL_STUB_CHECK(O_14)
G4VAL_STUB_CHECK(O_15)
