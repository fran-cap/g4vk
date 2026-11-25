/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (resolver and dereference checks).  Stub from P0: the tree
 * builds, every entry point reports "not implemented".
 *
 * To implement (contract in g4val_priv.h, design section 2.5):
 *    g4val_resolve_draw()   struct g4val_draw from ctx->state
 *    g4val_deref()          resolution against the capture, DEREF dispatch
 *    g4val_check_K_03()     K-PTR-RESOLVES
 *    g4val_check_K_05()     K-PTR-EXTENT / K-STATE-WRITTEN
 *    g4val_check_K_06()     K-ONE-STATE-BO
 * Callable: g4val_capture_find_addr(), g4val_capture_ptr(), the spec
 *    handles (G4VAL_F), g4val_dispatch(), g4val_finding().
 */

#include "g4val_priv.h"

int
g4val_resolve_draw(struct g4val_ctx *ctx, struct g4val_draw *draw)
{
   (void)ctx;
   (void)draw;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

bool
g4val_deref(struct g4val_ctx *ctx, struct g4val_deref *d)
{
   (void)ctx;
   d->ref = (struct g4val_ref) { .addr = d->addr, .bo = G4VAL_NONE,
                                 .alloc = G4VAL_NONE };
   d->reloc = G4VAL_NONE;
   return false;
}

G4VAL_STUB_CHECK(K_03)
G4VAL_STUB_CHECK(K_05)
G4VAL_STUB_CHECK(K_06)
