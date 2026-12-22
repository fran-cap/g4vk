/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Rules B-* (blitter), design section 3.2 and the P4
 * corrections (section 11).  B-01..B-04 run on each XY_*_BLT with its
 * operands resolved (struct g4val_blt); B-05 on BLT and DRAW from the
 * engine tracking of the state; B-06 keeps the byte ranges written by
 * BLTs and draws in the execbuf and checks every surface a later draw
 * samples against them.
 */

#include "g4val_rules_p4.h"

#include <inttypes.h>

#include "drm-uapi/i915_drm.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

static const char *
blt_name(const struct g4val_blt *b)
{
   return b->cmd == G4VAL_CMD_XY_SRC_COPY_BLT ? "XY_SRC_COPY_BLT" : "XY_COLOR_BLT";
}

/* B-01: the blitter reads and writes linear and X-major surfaces only (PRM
 * V1b s.4.5.5, PDF p.87: "Blt: Linear and X-Major only, No Y-Major
 * support"); an operand whose object the kernel fences as Y is refused,
 * and an object the kernel fences as X is walked as X (the tiling enable
 * set), since fence walk and surface walk must agree (V1b s.4.5.4, p.86).
 * Objects without kernel tiling are not checked: g4vk X-tiles images
 * without SET_TILING (g4vk_image.c).
 */
void
g4val_check_B_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_blt *b = ev->blt;
   const struct { const struct g4val_ref *r; bool tiled; const char *what; } op[2] = {
      { &b->dst, b->dst_tiled, "destination" },
      { &b->src, b->src_tiled, "source" },
   };
   for (unsigned i = 0; i < 2; i++) {
      if (op[i].r->bo == G4VAL_NONE)
         continue;
      const struct g4val_bo *bo = &ctx->cap->bos[op[i].r->bo];
      if (bo->tiling == I915_TILING_Y)
         g4val_finding(ctx, G4VAL_RULE_B_01, ev->pkt, G4VAL_NONE,
                       "%s %s is object %u, which the kernel tiles Y-major",
                       blt_name(b), op[i].what, op[i].r->bo);
      else if (bo->tiling == I915_TILING_X && !op[i].tiled)
         g4val_finding(ctx, G4VAL_RULE_B_01, ev->pkt, G4VAL_NONE,
                       "%s %s: object %u is X-tiled by the kernel but the "
                       "tiling enable is clear", blt_name(b), op[i].what,
                       op[i].r->bo);
   }
}

/* B-02: pitch fields are 16-bit two's complement (bytes linear, dwords
 * tiled) and taken positive here; a linear pitch is dword aligned, a tiled
 * pitch has 512-byte granularity, a tiled base address is 4 KiB aligned
 * (PRM V1b s.8.9.15 XY_SRC_COPY_BLT, s.8.9.13 XY_COLOR_BLT, PDF pp.196-198).
 * That the rectangle lies inside the object is K-05.
 */
static void
check_side(struct g4val_ctx *ctx, const struct g4val_event *ev,
           const char *what, const struct g4val_ref *r, uint32_t pitch_B,
           bool tiled)
{
   const struct g4val_blt *b = ev->blt;
   const uint32_t field = tiled ? pitch_B / 4 : pitch_B;
   if (field == 0 || field >= 32768)
      g4val_finding(ctx, G4VAL_RULE_B_02, ev->pkt, G4VAL_NONE,
                    "%s %s pitch field %u (1..32767)", blt_name(b), what, field);
   else if (!tiled && pitch_B % 4)
      g4val_finding(ctx, G4VAL_RULE_B_02, ev->pkt, G4VAL_NONE,
                    "%s %s: linear pitch %u is not a multiple of 4", blt_name(b),
                    what, pitch_B);
   else if (tiled && pitch_B % 512)
      g4val_finding(ctx, G4VAL_RULE_B_02, ev->pkt, G4VAL_NONE,
                    "%s %s: X-tiled pitch %u is not a multiple of 512",
                    blt_name(b), what, pitch_B);
   if (tiled && r->addr % 4096)
      g4val_finding(ctx, G4VAL_RULE_B_02, ev->pkt, G4VAL_NONE,
                    "%s %s: tiled base 0x%08" PRIx64 " is not 4 KiB aligned",
                    blt_name(b), what, r->addr);
}

void
g4val_check_B_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_blt *b = ev->blt;
   check_side(ctx, ev, "destination", &b->dst, b->dst_pitch, b->dst_tiled);
   if (b->cmd == G4VAL_CMD_XY_SRC_COPY_BLT)
      check_side(ctx, ev, "source", &b->src, b->src_pitch, b->src_tiled);
}

/* B-03 is subsumed: destination and source resolve (K-03), their base
 * dwords are relocated (K-04), the destination object has
 * EXEC_OBJECT_WRITE (K-08; g4vk sets no relocation write domain).  It
 * stays a STUB (correction 11.3).
 */
G4VAL_STUB_CHECK(B_03)

/* B-04: overlapping linear source and destination of one XY_SRC_COPY_BLT
 * are UNDEFINED unless both base addresses are equal and both pitches are
 * multiples of 64 bytes (PRM V1b s.8.7.1, PDF p.170).
 */
void
g4val_check_B_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_blt *b = ev->blt;
   if (b->cmd != G4VAL_CMD_XY_SRC_COPY_BLT || b->src.bo == G4VAL_NONE ||
       b->src.bo != b->dst.bo || b->src_tiled || b->dst_tiled)
      return;
   const bool overlap = b->src.offset < b->dst.offset + b->dst.size &&
                        b->dst.offset < b->src.offset + b->src.size;
   if (!overlap)
      return;
   if (b->src.addr != b->dst.addr || b->src_pitch % 64 || b->dst_pitch % 64)
      g4val_finding(ctx, G4VAL_RULE_B_04, ev->pkt, G4VAL_NONE,
                    "XY_SRC_COPY_BLT: overlapping linear source 0x%08" PRIx64
                    " (pitch %u) and destination 0x%08" PRIx64 " (pitch %u)",
                    b->src.addr, b->src_pitch, b->dst.addr, b->dst_pitch);
}

/* B-05 (WARN): an MI_FLUSH between a 3DPRIMITIVE and a following BLT and
 * between a BLT and a following 3DPRIMITIVE.  The PRM flushes the render
 * cache itself on a change of rendering engine (V1b s.5.3.10.1, PDF
 * p.107); the explicit flush is crocus (crocus_blt.c) and g4vk practice
 * (genX_blt.c, genX_emit.h), so the rule is a WARN (correction 11.3).
 */
void
g4val_check_B_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   if (s->flush_since_engine_switch)
      return;
   if (ev->type == G4VAL_HOOK_BLT && s->last_engine == G4VAL_ENGINE_3D)
      g4val_finding(ctx, G4VAL_RULE_B_05, ev->pkt, s->last_draw_seq,
                    "%s after a 3DPRIMITIVE without an MI_FLUSH between",
                    blt_name(ev->blt));
   else if (ev->type == G4VAL_HOOK_DRAW && s->last_engine == G4VAL_ENGINE_BLT &&
            !ev->draw->skipped)
      g4val_finding(ctx, G4VAL_RULE_B_05, ev->pkt, s->last_blt_seq,
                    "3DPRIMITIVE after a BLT without an MI_FLUSH between");
}

/* B-06: a surface written by a BLT or a draw is sampled only after a
 * render-cache flush (MI_FLUSH) and a texture-cache invalidate
 * (PIPE_CONTROL Texture Cache Flush Enable) that both come after the
 * write: V1b s.5.3.8 (PDF p.106, "rendered texture: requires explicit
 * render cache flush") and s.8.6 (p.169: "both the render and texture
 * caches must be flushed before a BLT destination surface can be reused
 * as a texture source").  "The surface" is its memory: a render target
 * and a texture of the same object that share no texel (p4_coverage_apart:
 * the levels, layers and faces a mipmap generation or a cube upload walks
 * through, each selected by LOD and Minimum Array Element or a single-image
 * surface at its tile plus X/Y Offset) are not the same surface, and the
 * earlier flush and invalidate of the texels of the texture still hold.
 *
 * Written ranges of the execbuf live in a session array (rule_session),
 * emptied at the first event of each execbuf (scratch word 0).
 */
struct written {
   uint32_t bo;
   uint64_t offset, size;
   uint32_t seq;            /* writing command */
   bool blt;
   struct p4_coverage cover;    /* of a render target (else not valid) */
};

static struct util_dynarray *
b06_list(struct g4val_ctx *ctx)
{
   struct util_dynarray *list = ctx->v->rule_session[G4VAL_RULE_B_06];
   if (list == NULL) {
      list = rzalloc(ctx->v->mem_ctx, struct util_dynarray);
      if (list == NULL)
         return NULL;
      util_dynarray_init(list, list);
      ctx->v->rule_session[G4VAL_RULE_B_06] = list;
   }
   uint64_t *s = ctx->rule_scratch[G4VAL_RULE_B_06];
   if (s[0] == 0) {
      util_dynarray_clear(list);
      s[0] = 1;
   }
   return list;
}

static void
b06_add(struct util_dynarray *list, const struct g4val_ref *r, uint32_t seq,
        bool blt, const struct p4_coverage *cover)
{
   if (r->bo == G4VAL_NONE || r->size == 0)
      return;
   struct written w = {
      .bo = r->bo, .offset = r->offset, .size = r->size, .seq = seq, .blt = blt,
   };
   if (cover != NULL)
      w.cover = *cover;
   util_dynarray_append(list, w);
}

void
g4val_check_B_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   struct util_dynarray *list = b06_list(ctx);
   if (list == NULL)
      return;
   if (ev->type == G4VAL_HOOK_BLT) {
      b06_add(list, &ev->blt->dst, ev->pkt->seq, true, NULL);
      return;
   }
   if (ev->type != G4VAL_HOOK_SURFACE || ev->draw->skipped)
      return;

   const struct g4val_draw *d = ev->draw;
   const struct p4_facts *f = p4_facts(ctx, d);
   const struct g4val_surface_use *su = ev->surf;
   const uint32_t seq = ev->pkt->seq;
   uint64_t *s = ctx->rule_scratch[G4VAL_RULE_B_06];

   /* The draw's own writes (render targets as they are seen, the depth
    * buffer at its first SURFACE event: scratch word 1 = ordinal + 1) are
    * tagged with its seq; ranges of the same seq are not checked against
    * it (a draw sampling its own target is S-10).
    */
   if (s[1] != d->ordinal + 1ull) {
      s[1] = d->ordinal + 1ull;
      const uint32_t *cc = d->unit[G4VAL_UNIT_CC].dw;
      if (cc != NULL && g4val_get_bool(cc, F(COLOR_CALC_STATE, DEPTH_WRITE)))
         b06_add(list, &d->depth, seq, false, NULL);
   }
   if (su->bt == G4VAL_BT_PS && p4_is_rt(f, su->index)) {
      if (!su->null) {
         struct p4_coverage cover;
         p4_coverage(ctx, su, true, &cover);
         b06_add(list, &su->base, seq, false, &cover);
      }
      return;
   }
   if (su->null || su->base.bo == G4VAL_NONE)
      return;

   /* Only entries the draw samples (when the pairing is known). */
   if (f->pairs_known) {
      bool sampled = false;
      for (uint32_t i = 0; i < f->pair_count && !sampled; i++)
         sampled = f->pairs[i].bt == su->bt && f->pairs[i].surface == su->index;
      if (!sampled)
         return;
   } else if (su->bt == G4VAL_BT_PS && !f->rt_known) {
      return;   /* cannot tell render targets from textures */
   }

   const struct g4val_state *st = &ctx->state;
   struct p4_coverage cover;
   p4_coverage(ctx, su, false, &cover);
   util_dynarray_foreach(list, struct written, w) {
      if (w->seq == seq || w->bo != su->base.bo ||
          w->offset >= su->base.offset + su->base.size ||
          su->base.offset >= w->offset + w->size)
         continue;
      if (p4_coverage_apart(&w->cover, &cover))
         continue;
      const bool flushed = st->render_flush_seq != G4VAL_NONE &&
                           st->render_flush_seq > w->seq;
      const bool invalidated = st->last_tex_invalidate_seq != G4VAL_NONE &&
                               st->last_tex_invalidate_seq > w->seq;
      if (!flushed || !invalidated) {
         g4val_finding(ctx, G4VAL_RULE_B_06, ev->pkt, w->seq,
                       "%s surface %u (object %u) is sampled after %s wrote it "
                       "without %s%s%s", su->bt == G4VAL_BT_VS ? "VS" : "PS",
                       su->index, su->base.bo, w->blt ? "a BLT" : "a draw",
                       flushed ? "" : "a render-cache flush",
                       !flushed && !invalidated ? " and " : "",
                       invalidated ? "" : "a texture-cache invalidate");
         break;
      }
   }
}
