/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (walker and state tracker).  Stub from P0: the tree builds,
 * g4val_walk() reports "not implemented".
 *
 * To implement (contract in g4val_priv.h, design sections 2.3 and 2.4):
 *    g4val_walk()         the walk, event dispatch and state updates
 *    g4val_state_reset()  (implemented: keep it in step with any field P2
 *                         adds to struct g4val_state)
 * Callable: g4val_spec_decode(), g4val_capture_*(), g4val_dispatch(),
 *    g4val_resolve_draw(), g4val_deref(), g4val_finding(),
 *    g4val_record_draw/blt/postsync().
 */

#include "g4val_priv.h"

void
g4val_state_reset(struct g4val_state *s)
{
   memset(s, 0, sizeof(*s));

   struct g4val_tracked *tracked[] = {
      &s->select, &s->sba, &s->pp, &s->btp, &s->urb_fence, &s->cs_urb,
      &s->curbe, &s->depth, &s->rect, &s->ve, &s->ib, &s->sip, &s->aa_line,
      &s->poly_stipple_offset, &s->vf_statistics, &s->constant_color,
      &s->depth_offset_clamp, &s->line_stipple, &s->poly_stipple_pattern,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(tracked); i++) {
      tracked[i]->seq = G4VAL_NONE;
      tracked[i]->site = G4VAL_NONE;
   }
   for (unsigned i = 0; i < G4VAL_MAX_VB; i++) {
      s->vb[i].seq = G4VAL_NONE;
      s->vb[i].site = G4VAL_NONE;
   }

   s->last_flush_seq = G4VAL_NONE;
   s->last_isc_invalidate_seq = G4VAL_NONE;
   s->last_tex_invalidate_seq = G4VAL_NONE;
   s->last_3d_seq = G4VAL_NONE;
   s->prev_cmd = G4VAL_CMD_UNKNOWN;
   s->surface_bo = G4VAL_NONE;
   s->curbe_since_fence = G4VAL_NONE;
   s->render_flush_seq = G4VAL_NONE;
   s->last_engine = G4VAL_ENGINE_NONE;
   s->last_draw_seq = G4VAL_NONE;
   s->last_blt_seq = G4VAL_NONE;
}

int
g4val_walk(struct g4val_ctx *ctx)
{
   (void)ctx;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}
