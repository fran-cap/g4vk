/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Rules O-* (ordering and re-emission, per execbuf), design
 * section 3.2 as corrected in section 8.7.
 *
 * Packet ordinals: G4VAL_NONE means "never".  At PACKET ctx->state is the
 * state before the command and ctx->next the state after it; at DRAW the
 * state is the one the draw runs with (the 3DPRIMITIVE is not counted yet).
 *
 * Per-rule scratch (ctx->rule_scratch[rule], zeroed per execbuf) holds
 * packet ordinals + 1 (0 = none) where a rule needs to remember a command
 * the tracker does not keep.  O-12 keeps a table of GTT ranges per session
 * (ctx->v->rule_session[O_12]).
 */

#include "g4val_priv.h"

#include <inttypes.h>

#include "decoder/intel_decoder.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)
#define SCRATCH(rule) (ctx->rule_scratch[G4VAL_RULE_##rule])

static const char *const unit_names[G4VAL_UNIT_COUNT] = {
   "VS", "GS", "CLIP", "SF", "WM", "CC",
};

/* Name of a packet for messages. */
static const char *
pkt_name(const struct g4val_packet *p)
{
   if (p == NULL)
      return "?";
   if (p->cmd != G4VAL_CMD_UNKNOWN)
      return g4val_cmd_name(p->cmd);
   if (p->group != NULL && p->group->name != NULL)
      return p->group->name;
   return "unknown command";
}

/* @a happened and came after @b (b NONE: never). */
static inline bool
after(uint32_t a, uint32_t b)
{
   return a != G4VAL_NONE && (b == G4VAL_NONE || a > b);
}

/* --- unit-state reads -------------------------------------------------- */

static const enum g4val_struct unit_struct[G4VAL_UNIT_COUNT] = {
   G4VAL_STRUCT_VS_STATE, G4VAL_STRUCT_GS_STATE, G4VAL_STRUCT_CLIP_STATE,
   G4VAL_STRUCT_SF_STATE, G4VAL_STRUCT_WM_STATE, G4VAL_STRUCT_COLOR_CALC_STATE,
};

/* Dwords of the unit state @u that @s points at, read silently (the
 * resolver reports bad pointers at the draw), or NULL.
 */
static const uint32_t *
unit_dw(const struct g4val_ctx *ctx, const struct g4val_state *s, unsigned u)
{
   if (!s->pp.valid)
      return NULL;
   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(ctx->cap, s->unit_addr[u], &off);
   if (bo == G4VAL_NONE)
      return NULL;
   return g4val_capture_ptr(ctx->cap, bo, off,
                            4ull * ctx->spec->struct_length[unit_struct[u]]);
}

/* URB fields (entries, allocation size, threads) of VS, GS, CLIP, SF as
 * @s points at them; zeros for a disabled or unreadable unit (the same
 * convention as the tracker's snapshot).
 */
static void
read_urb(const struct g4val_ctx *ctx, const struct g4val_state *s,
         uint32_t out[4][3])
{
   static const struct { uint16_t entries, size, threads; } fields[4] = {
      { G4VAL_F_VS_STATE_URB_ENTRIES, G4VAL_F_VS_STATE_URB_ALLOC_SIZE,
        G4VAL_F_VS_STATE_MAX_THREADS },
      { G4VAL_F_GS_STATE_URB_ENTRIES, G4VAL_F_GS_STATE_URB_ALLOC_SIZE,
        G4VAL_F_GS_STATE_MAX_THREADS },
      { G4VAL_F_CLIP_STATE_URB_ENTRIES, G4VAL_F_CLIP_STATE_URB_ALLOC_SIZE,
        G4VAL_F_CLIP_STATE_MAX_THREADS },
      { G4VAL_F_SF_STATE_URB_ENTRIES, G4VAL_F_SF_STATE_URB_ALLOC_SIZE,
        G4VAL_F_SF_STATE_MAX_THREADS },
   };
   memset(out, 0, sizeof(uint32_t) * 4 * 3);
   for (unsigned u = 0; u < 4; u++) {
      if ((u == G4VAL_UNIT_GS && !s->gs_enable) ||
          (u == G4VAL_UNIT_CLIP && !s->clip_enable))
         continue;
      const uint32_t *dw = unit_dw(ctx, s, u);
      if (dw == NULL)
         continue;
      out[u][0] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].entries]);
      out[u][1] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].size]);
      out[u][2] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].threads]);
   }
}

/* Units of @draw that read the CURBE (Constant URB Entry Read Length > 0
 * in a unit that runs), as a mask of enum g4val_unit.
 */
static uint32_t
curbe_readers(const struct g4val_ctx *ctx, const struct g4val_draw *draw)
{
   uint32_t mask = 0;
   const uint32_t *dw;
   if ((dw = draw->unit[G4VAL_UNIT_VS].dw) != NULL &&
       g4val_get_bool(dw, F(VS_STATE, ENABLE)) &&
       g4val_get(dw, F(VS_STATE, CURBE_READ_LENGTH)) != 0)
      mask |= 1u << G4VAL_UNIT_VS;
   if (draw->unit_enabled[G4VAL_UNIT_GS] && (dw = draw->unit[G4VAL_UNIT_GS].dw) != NULL &&
       g4val_get(dw, F(GS_STATE, CURBE_READ_LENGTH)) != 0)
      mask |= 1u << G4VAL_UNIT_GS;
   if (draw->unit_enabled[G4VAL_UNIT_CLIP] && (dw = draw->unit[G4VAL_UNIT_CLIP].dw) != NULL &&
       g4val_get(dw, F(CLIP_STATE, CURBE_READ_LENGTH)) != 0)
      mask |= 1u << G4VAL_UNIT_CLIP;
   if ((dw = draw->unit[G4VAL_UNIT_SF].dw) != NULL &&
       g4val_get(dw, F(SF_STATE, CURBE_READ_LENGTH)) != 0)
      mask |= 1u << G4VAL_UNIT_SF;
   if ((dw = draw->unit[G4VAL_UNIT_WM].dw) != NULL &&
       g4val_get_bool(dw, F(WM_STATE, THREAD_DISPATCH)) &&
       g4val_get(dw, F(WM_STATE, CURBE_READ_LENGTH)) != 0)
      mask |= 1u << G4VAL_UNIT_WM;
   return mask;
}

static void
unit_list(uint32_t mask, char *buf, size_t size)
{
   buf[0] = '\0';
   size_t n = 0;
   for (unsigned u = 0; u < G4VAL_UNIT_COUNT && n < size; u++) {
      if (mask & (1u << u))
         n += snprintf(buf + n, size - n, "%s%s", n ? ", " : "", unit_names[u]);
   }
}

/* Vertex buffers that a STORE_SRC component of a valid element reads. */
static uint32_t
vb_read_mask(const struct g4val_ctx *ctx, const struct g4val_state *s)
{
   static const uint16_t comp[4] = {
      G4VAL_F_VERTEX_ELEMENT_STATE_COMP0, G4VAL_F_VERTEX_ELEMENT_STATE_COMP1,
      G4VAL_F_VERTEX_ELEMENT_STATE_COMP2, G4VAL_F_VERTEX_ELEMENT_STATE_COMP3,
   };
   uint32_t mask = 0;
   if (!s->ve.valid)
      return 0;
   for (uint32_t e = 0; e < s->ve_count; e++) {
      const uint32_t *ve = s->ve_dw + 2 * e;
      if (!g4val_get_bool(ve, F(VERTEX_ELEMENT_STATE, VALID)))
         continue;
      bool src = false;
      for (unsigned c = 0; c < 4; c++)
         src |= g4val_get(ve, &ctx->spec->field[comp[c]]) == 1 /* STORE_SRC */;
      const uint32_t index = (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, VB_INDEX));
      if (src && index < G4VAL_MAX_VB)
         mask |= 1u << index;
   }
   return mask;
}

/* ------------------------------------------------------------------------
 * O-01: 3D-pipeline commands only after PIPELINE_SELECT(3D)
 * ------------------------------------------------------------------------ */

void
g4val_check_O_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p == NULL || (p->cmd == G4VAL_CMD_UNKNOWN && p->group == NULL))
      return;
   const uint32_t h = p->dw[0];
   /* GFXPIPE (31:29 = 3), subtype GFXPIPE_3D (28:27 = 3); PIPE_CONTROL is
    * legal with either pipeline selected (V2 s.2.8.4 L4163).
    */
   if (G4VAL_CMD_TYPE(h) != 3 || ((h >> 27) & 3) != 3 ||
       p->cmd == G4VAL_CMD_PIPE_CONTROL)
      return;
   const struct g4val_state *s = &ctx->state;
   if (s->select.valid && s->select_value == 0)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_01, NULL, s->select.valid ? s->select.seq : G4VAL_NONE,
                 "%s %s", pkt_name(p),
                 s->select.valid ? "while PIPELINE_SELECT selects the media pipeline"
                                 : "before any PIPELINE_SELECT(3D) in this execbuf");
}

/* ------------------------------------------------------------------------
 * O-02: PIPELINE_SELECT immediately preceded by MI_FLUSH
 * ------------------------------------------------------------------------ */

void
g4val_check_O_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->pkt->cmd != G4VAL_CMD_PIPELINE_SELECT)
      return;
   const enum g4val_cmd prev = ctx->state.prev_cmd;
   if (prev == G4VAL_CMD_MI_FLUSH)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_02, NULL, G4VAL_NONE,
                 "PIPELINE_SELECT not immediately preceded by MI_FLUSH (previous "
                 "command: %s)",
                 ctx->state.packets == 0 ? "none" : g4val_cmd_name(prev));
}

/* ------------------------------------------------------------------------
 * O-03: after a STATE_BASE_ADDRESS that changes a base, PIPELINED_POINTERS
 * and BINDING_TABLE_POINTERS before the next draw.
 * scratch[0]: seq + 1 of the last such STATE_BASE_ADDRESS.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   if (ev->type == G4VAL_HOOK_PACKET) {
      if (ev->pkt->cmd != G4VAL_CMD_STATE_BASE_ADDRESS)
         return;
      const struct g4val_state *n = ctx->next;
      if (!s->sba.valid || n->general_base != s->general_base ||
          n->surface_base != s->surface_base || n->indirect_base != s->indirect_base)
         SCRATCH(O_03)[0] = (uint64_t)ev->pkt->seq + 1;
      return;
   }
   if (SCRATCH(O_03)[0] == 0)
      return;
   const uint32_t sba = (uint32_t)(SCRATCH(O_03)[0] - 1);
   if (s->pp.valid && s->pp.seq < sba) {
      g4val_finding(ctx, G4VAL_RULE_O_03, NULL, sba,
                    "3DSTATE_PIPELINED_POINTERS (packet %u) not re-sent after the "
                    "STATE_BASE_ADDRESS (packet %u) that changed the base addresses",
                    s->pp.seq, sba);
   }
   if (s->btp.valid && s->btp.seq < sba) {
      g4val_finding(ctx, G4VAL_RULE_O_03, NULL, sba,
                    "3DSTATE_BINDING_TABLE_POINTERS (packet %u) not re-sent after the "
                    "STATE_BASE_ADDRESS (packet %u) that changed the base addresses",
                    s->btp.seq, sba);
   }
}

/* ------------------------------------------------------------------------
 * O-04: after a URB_FENCE that modifies the CS allocation, CONSTANT_BUFFER
 * before the next draw that reads the CURBE.
 * scratch[0]: seq + 1 of the last such URB_FENCE.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   if (ev->type == G4VAL_HOOK_PACKET) {
      if (ev->pkt->cmd != G4VAL_CMD_URB_FENCE)
         return;
      const struct g4val_state *n = ctx->next;
      if (!s->urb_fence.valid || (n->realloc_mask & (1u << 5)) ||
          n->fence[3] != s->fence[3] || n->fence[5] != s->fence[5])
         SCRATCH(O_04)[0] = (uint64_t)ev->pkt->seq + 1;
      return;
   }
   if (SCRATCH(O_04)[0] == 0 || !s->curbe.valid)
      return;
   const uint32_t fence = (uint32_t)(SCRATCH(O_04)[0] - 1);
   if (s->curbe.seq > fence)
      return;
   const uint32_t readers = curbe_readers(ctx, ev->draw);
   if (readers == 0)
      return;
   char units[64];
   unit_list(readers, units, sizeof(units));
   g4val_finding(ctx, G4VAL_RULE_O_04, NULL, fence,
                 "draw reads the CURBE (%s) but CONSTANT_BUFFER (packet %u) was not "
                 "re-sent after the URB_FENCE (packet %u) that set the CS allocation",
                 units, s->curbe.seq, fence);
}

/* ------------------------------------------------------------------------
 * O-05: a PIPELINED_POINTERS that changes URB entries / sizes (all four
 * units) or GS/CLIP threads is followed by URB_FENCE before the next
 * 3DPRIMITIVE or CONSTANT_BUFFER.
 * scratch[0]: seq + 1 of the first such PIPELINED_POINTERS since the fence.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   if (ev->type == G4VAL_HOOK_PACKET) {
      switch (ev->pkt->cmd) {
      case G4VAL_CMD_URB_FENCE:
         SCRATCH(O_05)[0] = 0;
         return;
      case G4VAL_CMD_3DSTATE_PIPELINED_POINTERS: {
         if (!s->urb_fence.valid || !s->urb_snapshot_valid || SCRATCH(O_05)[0] != 0)
            return;
         uint32_t now[4][3];
         read_urb(ctx, ctx->next, now);
         bool changed = false;
         for (unsigned u = 0; u < 4; u++) {
            changed |= now[u][0] != s->urb_snapshot[u][0] ||
                       now[u][1] != s->urb_snapshot[u][1];
            if (u == G4VAL_UNIT_GS || u == G4VAL_UNIT_CLIP)
               changed |= now[u][2] != s->urb_snapshot[u][2];
         }
         if (changed)
            SCRATCH(O_05)[0] = (uint64_t)ev->pkt->seq + 1;
         return;
      }
      case G4VAL_CMD_CONSTANT_BUFFER:
         break;
      default:
         return;
      }
   }
   if (SCRATCH(O_05)[0] == 0)
      return;
   const uint32_t pp = (uint32_t)(SCRATCH(O_05)[0] - 1);
   g4val_finding(ctx, G4VAL_RULE_O_05, NULL, pp,
                 "%s after the 3DSTATE_PIPELINED_POINTERS (packet %u) that changed "
                 "URB entries, sizes or GS/CLIP threads, without a URB_FENCE between",
                 ev->type == G4VAL_HOOK_DRAW ? "3DPRIMITIVE" : "CONSTANT_BUFFER", pp);
}

/* ------------------------------------------------------------------------
 * O-06: CONSTANT_BUFFER only after CS_URB_STATE and URB_FENCE
 * ------------------------------------------------------------------------ */

void
g4val_check_O_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->pkt->cmd != G4VAL_CMD_CONSTANT_BUFFER)
      return;
   const struct g4val_state *s = &ctx->state;
   if (s->cs_urb.valid && s->urb_fence.valid)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_06, NULL, G4VAL_NONE,
                 "CONSTANT_BUFFER before %s%s%s in this execbuf",
                 s->urb_fence.valid ? "" : "URB_FENCE",
                 !s->urb_fence.valid && !s->cs_urb.valid ? " and " : "",
                 s->cs_urb.valid ? "" : "CS_URB_STATE");
}

/* ------------------------------------------------------------------------
 * O-07: a CONSTANT_BUFFER before the first draw of every execbuf
 * ------------------------------------------------------------------------ */

void
g4val_check_O_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_state *s = &ctx->state;
   if (s->draws != 0 || s->curbe.valid)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_07, NULL, G4VAL_NONE,
                 "first draw of the execbuf without a CONSTANT_BUFFER before it "
                 "(the kernel does not save or restore it between batches)");
}

/* ------------------------------------------------------------------------
 * O-08: state every draw needs, sent in this execbuf
 * ------------------------------------------------------------------------ */

void
g4val_check_O_08(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   char missing[384];
   size_t n = 0;
   missing[0] = '\0';
#define NEED(cond, name)                                                       \
   do {                                                                        \
      if (!(cond) && n < sizeof(missing))                                      \
         n += snprintf(missing + n, sizeof(missing) - n, "%s%s", n ? ", " : "", name); \
   } while (0)
   NEED(s->sba.valid, "STATE_BASE_ADDRESS");
   NEED(s->pp.valid, "3DSTATE_PIPELINED_POINTERS");
   NEED(s->btp.valid, "3DSTATE_BINDING_TABLE_POINTERS");
   NEED(s->urb_fence.valid, "URB_FENCE");
   NEED(s->cs_urb.valid, "CS_URB_STATE");
   NEED(s->rect.valid, "3DSTATE_DRAWING_RECTANGLE");
   NEED(s->depth.valid, "3DSTATE_DEPTH_BUFFER");
   NEED(s->ve.valid, "3DSTATE_VERTEX_ELEMENTS");
   const uint32_t vbs = vb_read_mask(ctx, s);
   for (unsigned i = 0; i < G4VAL_MAX_VB; i++) {
      if ((vbs & (1u << i)) && !s->vb[i].valid && n < sizeof(missing))
         n += snprintf(missing + n, sizeof(missing) - n, "%svertex buffer %u",
                       n ? ", " : "", i);
   }
   if (!d->skipped && g4val_get(d->prim->dw, F(3DPRIMITIVE, ACCESS_TYPE)) == 1)
      NEED(s->ib.valid, "3DSTATE_INDEX_BUFFER (RANDOM access)");
#undef NEED
   if (n == 0)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_08, NULL, G4VAL_NONE,
                 "%s without %s sent in this execbuf",
                 d->skipped ? "indirect draw placeholder" : "3DPRIMITIVE", missing);
}

/* ------------------------------------------------------------------------
 * O-09: non-pipelined state crocus sends with the render context, and the
 * constant colour / depth offset clamp when the units use them
 * ------------------------------------------------------------------------ */

static bool
const_factor(uint32_t f)
{
   /* BLENDFACTOR_CONST_COLOR, CONST_ALPHA, INV_CONST_COLOR, INV_CONST_ALPHA
    * (gen40.xml 3D_Color_Buffer_Blend_Factor).
    */
   return f == 0x07 || f == 0x08 || f == 0x17 || f == 0x18;
}

void
g4val_check_O_09(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   char missing[256];
   size_t n = 0;
   missing[0] = '\0';
#define NEED(cond, name)                                                       \
   do {                                                                        \
      if (!(cond) && n < sizeof(missing))                                      \
         n += snprintf(missing + n, sizeof(missing) - n, "%s%s", n ? ", " : "", name); \
   } while (0)
   NEED(s->sip.valid, "STATE_SIP");
   NEED(s->aa_line.valid, "3DSTATE_AA_LINE_PARAMETERS");
   NEED(s->poly_stipple_offset.valid, "3DSTATE_POLY_STIPPLE_OFFSET");
   NEED(s->vf_statistics.valid, "3DSTATE_VF_STATISTICS");
   const uint32_t *cc = d->unit[G4VAL_UNIT_CC].dw;
   if (cc != NULL && g4val_get_bool(cc, F(COLOR_CALC_STATE, BLEND_ENABLE))) {
      bool uses = const_factor((uint32_t)g4val_get(cc, F(COLOR_CALC_STATE, SRC_BLEND_FACTOR))) ||
                  const_factor((uint32_t)g4val_get(cc, F(COLOR_CALC_STATE, DST_BLEND_FACTOR)));
      if (g4val_get_bool(cc, F(COLOR_CALC_STATE, INDEPENDENT_ALPHA_BLEND))) {
         uses |= const_factor((uint32_t)g4val_get(cc, F(COLOR_CALC_STATE, SRC_ALPHA_FACTOR))) ||
                 const_factor((uint32_t)g4val_get(cc, F(COLOR_CALC_STATE, DST_ALPHA_FACTOR)));
      }
      if (uses)
         NEED(s->constant_color.valid, "3DSTATE_CONSTANT_COLOR (a blend factor uses it)");
   }
   const uint32_t *wm = d->unit[G4VAL_UNIT_WM].dw;
   if (wm != NULL && g4val_get_bool(wm, F(WM_STATE, GLOBAL_DEPTH_OFFSET)))
      NEED(s->depth_offset_clamp.valid,
           "3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP (WM Global Depth Offset Enable)");
#undef NEED
   if (n == 0)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_09, NULL, G4VAL_NONE,
                 "draw without %s sent in this execbuf", missing);
}

/* ------------------------------------------------------------------------
 * O-10: URB_FENCE inside one 64-byte line of its GTT address
 * ------------------------------------------------------------------------ */

void
g4val_check_O_10(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_URB_FENCE)
      return;
   const uint64_t in_line = p->gtt % 64;
   if (in_line + 4ull * p->ndw <= 64)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_10, NULL, G4VAL_NONE,
                 "URB_FENCE at 0x%08" PRIx64 " (+%" PRIu64 " in its 64-byte line) "
                 "crosses a 64-byte boundary", p->gtt, in_line);
}

/* ------------------------------------------------------------------------
 * O-11: MI_FLUSH with State/Instruction Cache Invalidate before each
 * STATE_BASE_ADDRESS, with no draw and no other STATE_BASE_ADDRESS between.
 * scratch[0]: seq + 1 of the last such MI_FLUSH; [1]: draws before it;
 * [2]: STATE_BASE_ADDRESS commands before it; [3]: STATE_BASE_ADDRESS
 * commands so far.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_11(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   uint64_t *sc = SCRATCH(O_11);
   const struct g4val_state *s = &ctx->state;
   if (p->cmd == G4VAL_CMD_MI_FLUSH) {
      if (g4val_get_bool(p->dw, F(MI_FLUSH, STATE_ICACHE_INVALIDATE))) {
         sc[0] = (uint64_t)p->seq + 1;
         sc[1] = s->draws;
         sc[2] = sc[3];
      }
      return;
   }
   if (p->cmd != G4VAL_CMD_STATE_BASE_ADDRESS)
      return;
   const bool ok = sc[0] != 0 && sc[1] == s->draws && sc[2] == sc[3];
   sc[3]++;
   if (ok)
      return;
   if (sc[0] == 0) {
      g4val_finding(ctx, G4VAL_RULE_O_11, NULL, G4VAL_NONE,
                    "STATE_BASE_ADDRESS without an MI_FLUSH with State/Instruction "
                    "Cache Invalidate before it in this execbuf");
   } else {
      const uint32_t flush = (uint32_t)(sc[0] - 1);
      g4val_finding(ctx, G4VAL_RULE_O_11, NULL, flush,
                    "STATE_BASE_ADDRESS: the last MI_FLUSH with State/Instruction "
                    "Cache Invalidate (packet %u) is followed by %s before it",
                    flush, sc[1] != s->draws ? "a draw" : "another STATE_BASE_ADDRESS");
   }
}

/* ------------------------------------------------------------------------
 * O-12: a draw that reads state or kernels from a GTT range that held
 * other contents in an earlier execbuf of the session needs a State/
 * Instruction Cache Invalidate earlier in its execbuf.
 * ------------------------------------------------------------------------ */

struct o12_range {
   uint64_t gtt, size;
   uint32_t handle;
   uint64_t hash;
   uint64_t stream, seq;
};

struct o12_session {
   struct util_dynarray ranges;   /* struct o12_range */
};

struct o12_exec {
   uint8_t *state;                /* per object: 0 unread, 1 read */
   bool *hashed;
   uint64_t *hash;
};

static bool
o12_kind(enum g4val_deref_kind kind)
{
   switch (kind) {
   case G4VAL_DEREF_UNIT_STATE:
   case G4VAL_DEREF_KERNEL:
   case G4VAL_DEREF_SAMPLER_TABLE:
   case G4VAL_DEREF_BORDER_COLOR:
   case G4VAL_DEREF_VIEWPORT:
   case G4VAL_DEREF_BINDING_TABLE:
   case G4VAL_DEREF_SURFACE_STATE:
      return true;
   default:
      return false;
   }
}

static uint64_t
o12_hash(const struct g4val_ctx *ctx, struct o12_exec *x, uint32_t bo)
{
   if (!x->hashed[bo]) {
      const struct g4val_bo *b = &ctx->cap->bos[bo];
      x->hash[bo] = XXH64(b->map, b->size, 0);
      x->hashed[bo] = true;
   }
   return x->hash[bo];
}

void
g4val_check_O_12(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_capture *cap = ctx->cap;
   struct o12_session *ses = ctx->v->rule_session[G4VAL_RULE_O_12];
   if (ses == NULL) {
      ses = rzalloc(ctx->v->mem_ctx, struct o12_session);
      if (ses == NULL)
         return;
      util_dynarray_init(&ses->ranges, ses);
      ctx->v->rule_session[G4VAL_RULE_O_12] = ses;
   }
   struct o12_exec *x = (struct o12_exec *)(uintptr_t)SCRATCH(O_12)[0];

   if (ev->type == G4VAL_HOOK_EXEC_BEGIN) {
      x = rzalloc(ctx, struct o12_exec);
      if (x == NULL)
         return;
      const uint32_t n = MAX2(cap->bo_count, 1);
      x->state = rzalloc_array(x, uint8_t, n);
      x->hashed = rzalloc_array(x, bool, n);
      x->hash = rzalloc_array(x, uint64_t, n);
      if (x->state == NULL || x->hashed == NULL || x->hash == NULL)
         return;
      SCRATCH(O_12)[0] = (uintptr_t)x;
      return;
   }
   if (x == NULL || x->state == NULL)
      return;

   if (ev->type == G4VAL_HOOK_DEREF) {
      const struct g4val_deref *d = ev->deref;
      const uint32_t bo = d->ref.bo;
      if (ctx->draw == NULL || !o12_kind(d->kind) || bo == G4VAL_NONE ||
          cap->bos[bo].map == NULL || x->state[bo] != 0)
         return;
      x->state[bo] = 1;
      const struct g4val_bo *b = &cap->bos[bo];
      const uint64_t h = o12_hash(ctx, x, bo);
      const struct o12_range *hit = NULL;
      util_dynarray_foreach(&ses->ranges, struct o12_range, r) {
         if (r->gtt < b->gtt + b->size && b->gtt < r->gtt + r->size &&
             (r->handle != b->handle || r->hash != h)) {
            hit = r;
            break;
         }
      }
      if (hit == NULL || ctx->state.last_isc_invalidate_seq != G4VAL_NONE)
         return;
      g4val_finding(ctx, G4VAL_RULE_O_12, NULL, G4VAL_NONE,
                    "draw reads %s from object %u [0x%08" PRIx64 ", 0x%08" PRIx64 "), "
                    "which held %s (handle %u) in execbuf %" PRIu64 ":%" PRIu64
                    ", with no State/Instruction Cache Invalidate earlier in this "
                    "execbuf", g4val_deref_kind_name(d->kind), bo, b->gtt,
                    b->gtt + b->size,
                    hit->handle != b->handle ? "another object" : "other contents",
                    hit->handle, hit->stream, hit->seq);
      return;
   }

   /* EXEC_END: the ranges read as state replace what overlapped them. */
   for (uint32_t bo = 0; bo < cap->bo_count; bo++) {
      if (x->state[bo] == 0)
         continue;
      const struct g4val_bo *b = &cap->bos[bo];
      const struct o12_range nr = {
         .gtt = b->gtt, .size = b->size, .handle = b->handle,
         .hash = o12_hash(ctx, x, bo), .stream = cap->stream, .seq = cap->seq,
      };
      struct o12_range *out = ses->ranges.data;
      uint32_t kept = 0;
      util_dynarray_foreach(&ses->ranges, struct o12_range, r) {
         if (!(r->gtt < nr.gtt + nr.size && nr.gtt < r->gtt + r->size))
            out[kept++] = *r;
      }
      ses->ranges.size = kept * sizeof(struct o12_range);
      util_dynarray_append(&ses->ranges, nr);
   }
}

/* ------------------------------------------------------------------------
 * O-13: pointers re-sent after DEPTH_BUFFER / DRAWING_RECTANGLE (tripwire)
 * ------------------------------------------------------------------------ */

void
g4val_check_O_13(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_state *s = &ctx->state;
   uint32_t fb = G4VAL_NONE;
   if (s->depth.valid)
      fb = s->depth.seq;
   if (s->rect.valid && after(s->rect.seq, fb))
      fb = s->rect.seq;
   if (fb == G4VAL_NONE)
      return;
   const char *stale = NULL;
   if (s->pp.valid && s->pp.seq < fb)
      stale = "3DSTATE_PIPELINED_POINTERS";
   else if (s->btp.valid && s->btp.seq < fb)
      stale = "3DSTATE_BINDING_TABLE_POINTERS";
   if (stale == NULL)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_13, NULL, fb,
                 "draw after %s (packet %u) without %s re-sent after it",
                 g4val_packet_info_get(ctx, fb) &&
                 g4val_packet_info_get(ctx, fb)->cmd == G4VAL_CMD_3DSTATE_DEPTH_BUFFER ?
                    "3DSTATE_DEPTH_BUFFER" : "3DSTATE_DRAWING_RECTANGLE",
                 fb, stale);
}

/* ------------------------------------------------------------------------
 * O-14 (P3 part): MI_BATCH_BUFFER_START bits and alignment, segment ends
 * on a QWord or followed by MI_NOOP.  The walker reports loops,
 * truncation, missing contents and runaway chains itself.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_14(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_MI_BATCH_BUFFER_START &&
       p->cmd != G4VAL_CMD_MI_BATCH_BUFFER_END)
      return;
   if (p->cmd == G4VAL_CMD_MI_BATCH_BUFFER_START) {
      const uint32_t h = p->dw[0];
      if (h & 0x007ff800u)
         g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                       "MI_BATCH_BUFFER_START: reserved bits 22:11 set (0x%08x)", h);
      if (h & (1u << 6))
         g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                       "MI_BATCH_BUFFER_START: reserved bit 6 set (0x%08x)", h);
      if (((h >> 9) & 3) == 2)
         g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                       "MI_BATCH_BUFFER_START: Command Arbitration Control 2 is reserved");
      if (!(h & G4VAL_MI_BBS_GTT))
         g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                       "MI_BATCH_BUFFER_START: Memory Space Select is physical, not GTT");
      if (p->ndw >= 2 && (p->dw[1] & 0x3fu))
         g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                       "MI_BATCH_BUFFER_START: start address 0x%08x not 64-byte "
                       "aligned (bits 5:0 must be zero for a GTT batch)", p->dw[1]);
   }
   const uint64_t end = (uint64_t)p->offset + 4ull * MAX2(p->ndw, 1);
   if (end % 8 == 0)
      return;
   const uint32_t *next = g4val_capture_ptr(ctx->cap, p->bo_index, end, 4);
   if (next != NULL && G4VAL_CMD_TYPE(*next) == 0 &&
       G4VAL_MI_OPCODE(*next) == G4VAL_MI_OPCODE_NOOP)
      return;
   g4val_finding(ctx, G4VAL_RULE_O_14, NULL, G4VAL_NONE,
                 "%s ends at +0x%" PRIx64 " of object %u, not on a QWord, and %s",
                 pkt_name(p), end, p->bo_index,
                 next == NULL ? "the object ends there" : "the next dword is no MI_NOOP");
}

/* ------------------------------------------------------------------------
 * O-15: a render-cache flush after the last draw / BLT
 *
 * Informational (WARN).  On Gen4 the kernel ends every request with an
 * MI_FLUSH of its own: Linux 6.8 gt/intel_ring_submission.c setup_common()
 * sets emit_fini_breadcrumb = gen3_emit_breadcrumb (replaced only for
 * GRAPHICS_VER 5 there and 6+ in setup_rcs()), and gt/gen2_engine_cs.c
 * __gen2_emit_breadcrumb() emits MI_FLUSH (render cache flush not
 * inhibited) before the seqno writes.  So an execbuf without a final
 * flush of its own is flushed before its fence signals; the finding only
 * records that g4vk's last batch of a command buffer relies on that.
 * ------------------------------------------------------------------------ */

void
g4val_check_O_15(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_state *s = &ctx->state;
   if (!ctx->walk_complete || (s->draws == 0 && s->blts == 0) || !s->render_dirty)
      return;
   const uint32_t last = after(s->last_blt_seq, s->last_draw_seq) ? s->last_blt_seq
                                                                  : s->last_draw_seq;
   g4val_finding(ctx, G4VAL_RULE_O_15, NULL, last,
                 "execbuf ends without an MI_FLUSH (render cache not inhibited) after "
                 "its last %s (packet %u)",
                 last == s->last_blt_seq ? "BLT" : "draw", last);
}
