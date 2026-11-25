/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (canonical records, .g4rec).  Stub from P0: every entry point
 * reports "not implemented"; g4val_create() refuses G4VAL_RECORD until P5.
 *
 * To implement (g4val_record.h for the format, g4val_priv.h for the calls,
 * design sections 4.2-4.5):
 *    g4val_record_open/close()        session writer (struct
 *                                     g4val_record_writer is P5's)
 *    g4val_record_exec_begin/end()    called by P0 around the walk
 *    g4val_record_draw/blt/postsync() called by the walker (P2)
 * Callable: ctx->state, struct g4val_draw, spec pointer lists
 *    (spec->struct_ptrs / cmd_ptrs) for masking, util/xxhash.h.
 */

#include "g4val_priv.h"
#include "g4val_record.h"

int
g4val_record_open(struct g4val *v, const char *path,
                  struct g4val_record_writer **out)
{
   (void)v;
   (void)path;
   *out = NULL;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

void
g4val_record_close(struct g4val_record_writer *w)
{
   (void)w;
}

int
g4val_record_exec_begin(struct g4val_ctx *ctx)
{
   (void)ctx;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

int
g4val_record_draw(struct g4val_ctx *ctx, const struct g4val_draw *draw)
{
   (void)ctx;
   (void)draw;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

int
g4val_record_blt(struct g4val_ctx *ctx, const struct g4val_blt *blt)
{
   (void)ctx;
   (void)blt;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

int
g4val_record_postsync(struct g4val_ctx *ctx, const struct g4val_packet *pc)
{
   (void)ctx;
   (void)pc;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

int
g4val_record_exec_end(struct g4val_ctx *ctx)
{
   (void)ctx;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}
