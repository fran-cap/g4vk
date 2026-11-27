/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Rules U-* (unit states, per draw on the resolved state),
 * design section 3.2 and the P4 corrections (section 11).  Every rule runs
 * on DRAW with ev->draw resolved and ctx->state the state at the draw; a
 * unit whose state did not resolve is skipped (K-03/K-05 report it).
 */

#include "g4val_rules_p4.h"

#include <inttypes.h>

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

static const char *const unit_names[G4VAL_UNIT_COUNT] = {
   "VS", "GS", "CLIP", "SF", "WM", "CC",
};

static const uint32_t *
unit_dw(const struct g4val_draw *d, enum g4val_unit u)
{
   return d->unit[u].dw;
}

/* Whether unit @u runs threads in this draw: VS with VS Enable, GS/CLIP
 * with their PIPELINED_POINTERS enables, SF always, WM with Thread
 * Dispatch Enable.
 */
static bool
unit_runs(const struct g4val_ctx *ctx, const struct g4val_draw *d,
          enum g4val_unit u)
{
   const uint32_t *dw = unit_dw(d, u);
   if (dw == NULL)
      return false;
   switch (u) {
   case G4VAL_UNIT_VS:   return g4val_get_bool(dw, F(VS_STATE, ENABLE));
   case G4VAL_UNIT_GS:   return d->unit_enabled[G4VAL_UNIT_GS];
   case G4VAL_UNIT_CLIP: return d->unit_enabled[G4VAL_UNIT_CLIP];
   case G4VAL_UNIT_SF:   return true;
   case G4VAL_UNIT_WM:   return g4val_get_bool(dw, F(WM_STATE, THREAD_DISPATCH));
   default:              return false;
   }
}

static bool
depth_is_null(const struct g4val_ctx *ctx)
{
   return !ctx->state.depth.valid ||
          g4val_get(ctx->state.depth_dw, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE)) ==
          SURFTYPE_NULL;
}

/* U-01: the kernel a unit runs is the kernel of that stage.  Alignment is
 * the field encoding (KernelStartPointer[31:6]); resolution, relocation
 * and extent are K-03, K-04 and K-05 (correction 11.3).  With an
 * annotation, the kernel at the pointer must be annotated with the unit's
 * stage.
 */
void
g4val_check_U_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   if (ctx->cap->ann == NULL)
      return;
   static const uint8_t stage[G4VAL_STAGE_COUNT] = {
      G4VAL_ANN_STAGE_VS, G4VAL_ANN_STAGE_GS, G4VAL_ANN_STAGE_CLIP,
      G4VAL_ANN_STAGE_SF, G4VAL_ANN_STAGE_WM,
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      const struct g4val_ref *k = &d->kernel[u];
      if (!unit_runs(ctx, d, u) || k->bo == G4VAL_NONE)
         continue;
      const uint32_t ki = g4val_ann_kernel_at(ctx, k->bo, k->offset);
      if (ki == G4VAL_NONE)
         continue;
      const uint8_t got = ctx->cap->ann->kernels[ki].stage;
      if (got != stage[u])
         g4val_finding(ctx, G4VAL_RULE_U_01, ev->pkt, ctx->state.pp.seq,
                       "%s kernel pointer 0x%08" PRIx64 " names a kernel "
                       "annotated as stage %u", unit_names[u], k->addr, got);
   }
}

/* U-02: Vertex URB Entry Read Length 0 is UNDEFINED for VS, GS, CLIP and
 * SF (PRM V2 pp.119, 130, 168, 227); Setup URB Entry Read Length 0 for the
 * WM (V2 p.248).
 */
void
g4val_check_U_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const struct g4val_field *len[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, VUE_READ_LENGTH), F(GS_STATE, VUE_READ_LENGTH),
      F(CLIP_STATE, VUE_READ_LENGTH), F(SF_STATE, VUE_READ_LENGTH),
      F(WM_STATE, SETUP_READ_LENGTH),
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      if (!unit_runs(ctx, d, u))
         continue;
      if (g4val_get(unit_dw(d, u), len[u]) == 0)
         g4val_finding(ctx, G4VAL_RULE_U_02, ev->pkt, ctx->state.pp.seq,
                       "%s: %s URB Entry Read Length is 0", unit_names[u],
                       u == G4VAL_UNIT_WM ? "Setup" : "Vertex");
   }
}

/* U-03: Maximum Number of Threads within range: VS [0,31] (CTG-B+), GS and
 * CLIP [0,1], SF [0,23], WM [0, EUs x threads - 1] = [0,49] (PRM V2
 * pp.119, 131, 167, 228, 246); GS/CLIP with two threads need an even
 * Number of URB Entries.
 */
void
g4val_check_U_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   static const uint32_t max[G4VAL_STAGE_COUNT] = { 31, 1, 1, 23, 49 };
   const struct g4val_field *thr[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, MAX_THREADS), F(GS_STATE, MAX_THREADS),
      F(CLIP_STATE, MAX_THREADS), F(SF_STATE, MAX_THREADS),
      F(WM_STATE, MAX_THREADS),
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      if (!unit_runs(ctx, d, u))
         continue;
      const uint32_t t = (uint32_t)g4val_get(unit_dw(d, u), thr[u]);
      if (t > max[u])
         g4val_finding(ctx, G4VAL_RULE_U_03, ev->pkt, ctx->state.pp.seq,
                       "%s: Maximum Number of Threads field %u (max %u)",
                       unit_names[u], t, max[u]);
      if ((u == G4VAL_UNIT_GS || u == G4VAL_UNIT_CLIP) && t == 1) {
         const uint32_t n = (uint32_t)g4val_get(unit_dw(d, u),
            u == G4VAL_UNIT_GS ? F(GS_STATE, URB_ENTRIES) : F(CLIP_STATE, URB_ENTRIES));
         if (n % 2)
            g4val_finding(ctx, G4VAL_RULE_U_03, ev->pkt, ctx->state.pp.seq,
                          "%s: two threads with an odd Number of URB Entries "
                          "(%u)", unit_names[u], n);
      }
   }
}

/* Handles the GS/CLIP must hold for the worst object of a topology (PRM
 * V2 s.2.7.7.2, PDF p.56): 0 when not stated (adjacency, unknown).
 */
static uint32_t
handles_for(uint32_t topology)
{
   switch (topology) {
   case 0x01: case 0x11:                  return 1;   /* POINTLIST(_BF) */
   case 0x02:                             return 2;   /* LINELIST */
   case 0x03: case 0x10: case 0x12:
   case 0x13: case 0x14:                  return 3;   /* LINESTRIP*, LINELOOP */
   case 0x04: case 0x0F:                  return 3;   /* TRILIST, RECTLIST */
   case 0x06: case 0x0E: case 0x16:       return 4;   /* TRIFAN, POLYGON */
   case 0x07: case 0x08:                  return 4;   /* QUADLIST, QUADSTRIP */
   case 0x05: case 0x0D:                  return 5;   /* TRISTRIP(_REV) */
   default:                               return 0;
   }
}

/* U-04: Number of URB Entries: VS 8/12/16/32/64 (CTG-B+, V2 p.120; always
 * used), GS and CLIP 1..32 when enabled (pp.131, 168), SF 1..64 (p.228);
 * GS/CLIP hold threads x the handles of the draw's topology (s.2.7.7.2).
 * The design's "allocation sizes within crocus limits" is dropped: the
 * fields' whole range is valid in the PRM (correction 11.3).
 */
void
g4val_check_U_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const uint32_t *vs = unit_dw(d, G4VAL_UNIT_VS);
   if (vs != NULL) {
      const uint32_t n = (uint32_t)g4val_get(vs, F(VS_STATE, URB_ENTRIES));
      if (n != 8 && n != 12 && n != 16 && n != 32 && n != 64)
         g4val_finding(ctx, G4VAL_RULE_U_04, ev->pkt, ctx->state.pp.seq,
                       "VS: Number of URB Entries %u (8, 12, 16, 32 or 64)", n);
   }
   const uint32_t topology = d->skipped ? 0 :
      (uint32_t)g4val_get(d->prim->dw, F(3DPRIMITIVE, TOPOLOGY));
   for (unsigned u = G4VAL_UNIT_GS; u <= G4VAL_UNIT_CLIP; u++) {
      if (!unit_runs(ctx, d, u))
         continue;
      const bool gs = u == G4VAL_UNIT_GS;
      const uint32_t n = (uint32_t)g4val_get(unit_dw(d, u),
         gs ? F(GS_STATE, URB_ENTRIES) : F(CLIP_STATE, URB_ENTRIES));
      const uint32_t t = 1 + (uint32_t)g4val_get(unit_dw(d, u),
         gs ? F(GS_STATE, MAX_THREADS) : F(CLIP_STATE, MAX_THREADS));
      const uint32_t p = handles_for(topology);
      if (n < 1 || n > 32)
         g4val_finding(ctx, G4VAL_RULE_U_04, ev->pkt, ctx->state.pp.seq,
                       "%s: Number of URB Entries %u (1..32)", unit_names[u], n);
      else if (p != 0 && n < t * p)
         g4val_finding(ctx, G4VAL_RULE_U_04, ev->pkt, ctx->state.pp.seq,
                       "%s: %u URB entries for %u thread(s) of topology "
                       "0x%02x, which needs %u each", unit_names[u], n, t,
                       topology, p);
   }
   const uint32_t *sf = unit_dw(d, G4VAL_UNIT_SF);
   if (sf != NULL) {
      const uint32_t n = (uint32_t)g4val_get(sf, F(SF_STATE, URB_ENTRIES));
      if (n < 1 || n > 64)
         g4val_finding(ctx, G4VAL_RULE_U_04, ev->pkt, ctx->state.pp.seq,
                       "SF: Number of URB Entries %u (1..64)", n);
   }
}

/* U-05: the constant reads of VS, GS, CLIP and WM (256-bit rows) lie
 * inside the CURBE of CONSTANT_BUFFER ((Buffer Length + 1) x 512 bits);
 * an enabled VS reads at least one row (elk_vec4.cpp, crocus
 * calculate_curbe_offsets: "or the GPU would hang").
 */
void
g4val_check_U_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const uint32_t rows = d->curbe_units * 2;
   const struct g4val_field *off[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, CURBE_READ_OFFSET), F(GS_STATE, CURBE_READ_OFFSET),
      F(CLIP_STATE, CURBE_READ_OFFSET), NULL, F(WM_STATE, CURBE_READ_OFFSET),
   };
   const struct g4val_field *len[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, CURBE_READ_LENGTH), F(GS_STATE, CURBE_READ_LENGTH),
      F(CLIP_STATE, CURBE_READ_LENGTH), NULL, F(WM_STATE, CURBE_READ_LENGTH),
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      if (off[u] == NULL || !unit_runs(ctx, d, u))
         continue;
      const uint32_t o = (uint32_t)g4val_get(unit_dw(d, u), off[u]);
      const uint32_t l = (uint32_t)g4val_get(unit_dw(d, u), len[u]);
      if (u == G4VAL_UNIT_VS && l == 0)
         g4val_finding(ctx, G4VAL_RULE_U_05, ev->pkt, ctx->state.pp.seq,
                       "VS: Constant URB Entry Read Length 0");
      if (l != 0 && o + l > rows)
         g4val_finding(ctx, G4VAL_RULE_U_05, ev->pkt, ctx->state.curbe.seq,
                       "%s: constants rows %u..%u, the CURBE has %u rows%s",
                       unit_names[u], o, o + l - 1, rows,
                       d->curbe_units == 0 ? " (no valid CONSTANT_BUFFER)" : "");
   }
}

/* U-06: Thread Priority must be 0 (normal) (PRM V2 VS/CLIP/SF/WM_STATE
 * DWord 1).  Dispatch GRF Start (4 bits) and GRF Register Count (3 bits)
 * cannot leave their ranges.
 */
void
g4val_check_U_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const struct g4val_field *prio[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, THREAD_PRIORITY), NULL, F(CLIP_STATE, THREAD_PRIORITY),
      F(SF_STATE, THREAD_PRIORITY), F(WM_STATE, THREAD_PRIORITY),
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      if (prio[u] == NULL || !unit_runs(ctx, d, u))
         continue;
      if (g4val_get(unit_dw(d, u), prio[u]) != 0)
         g4val_finding(ctx, G4VAL_RULE_U_06, ev->pkt, ctx->state.pp.seq,
                       "%s: Thread Priority is not 0", unit_names[u]);
   }
}

/* U-07: Per-Thread Scratch Space in range 0..11 (PRM V2 VS_STATE DWord 2,
 * p.118).  That the base resolves, is relocated, holds per-thread size x
 * Maximum Number of Threads and carries EXEC_OBJECT_WRITE is K-03, K-04,
 * K-05 (the resolver's scratch extent) and K-08 (correction 11.3).
 */
void
g4val_check_U_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const struct g4val_field *sp[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, SCRATCH_SPACE), F(GS_STATE, SCRATCH_SPACE),
      F(CLIP_STATE, SCRATCH_SPACE), F(SF_STATE, SCRATCH_SPACE),
      F(WM_STATE, SCRATCH_SPACE),
   };
   const struct g4val_field *base[G4VAL_STAGE_COUNT] = {
      F(VS_STATE, SCRATCH_BASE), F(GS_STATE, SCRATCH_BASE),
      F(CLIP_STATE, SCRATCH_BASE), F(SF_STATE, SCRATCH_BASE),
      F(WM_STATE, SCRATCH_BASE),
   };
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      if (!unit_runs(ctx, d, u))
         continue;
      const uint32_t *dw = unit_dw(d, u);
      const uint32_t space = (uint32_t)g4val_get(dw, sp[u]);
      if (space == 0)
         continue;
      if (space > 11)
         g4val_finding(ctx, G4VAL_RULE_U_07, ev->pkt, ctx->state.pp.seq,
                       "%s: Per-Thread Scratch Space %u (max 11, 2 MiB), base "
                       "0x%08" PRIx64, unit_names[u], space,
                       g4val_get_addr(dw, base[u]));
   }
}

/* U-08: Thread Dispatch Enable needs a dispatch enable, and the enables
 * form a row of PRM V2 Table 8-1 (s.8.5.1, PDF p.283): bits C64 C32 32 16
 * 8 = 00001, 00010, 00011, 00110, 00111 ("A", all products) or 00100,
 * 01000, 01100, 01110, 10000, 10100, 10110, 11000, 11100, 11110 ("B", a
 * product letter the PDF does not define; accepted).  With more than one
 * mode the kernel starts with a jump table (p.284): its first instruction
 * is a JMPI.
 */
void
g4val_check_U_08(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const uint32_t *wm = unit_dw(d, G4VAL_UNIT_WM);
   if (wm == NULL || !g4val_get_bool(wm, F(WM_STATE, THREAD_DISPATCH)))
      return;
   const uint32_t mask =
      (uint32_t)(g4val_get(wm, F(WM_STATE, DISPATCH_8)) |
                 g4val_get(wm, F(WM_STATE, DISPATCH_16)) << 1 |
                 g4val_get(wm, F(WM_STATE, DISPATCH_32)) << 2 |
                 g4val_get(wm, F(WM_STATE, DISPATCH_CONTIG_32)) << 3 |
                 g4val_get(wm, F(WM_STATE, DISPATCH_CONTIG_64)) << 4);
   static const uint32_t valid =
      1u << 0x01 | 1u << 0x02 | 1u << 0x03 | 1u << 0x06 | 1u << 0x07 |
      1u << 0x04 | 1u << 0x08 | 1u << 0x0C | 1u << 0x0E | 1u << 0x10 |
      1u << 0x14 | 1u << 0x16 | 1u << 0x18 | 1u << 0x1C | 1u << 0x1E;
   if (!((valid >> mask) & 1)) {
      g4val_finding(ctx, G4VAL_RULE_U_08, ev->pkt, ctx->state.pp.seq,
                    "WM: dispatch enables C64/C32/32/16/8 = %u%u%u%u%u are not "
                    "a valid combination", mask >> 4 & 1, mask >> 3 & 1,
                    mask >> 2 & 1, mask >> 1 & 1, mask & 1);
      return;
   }
   const struct g4val_ref *k = &d->kernel[G4VAL_UNIT_WM];
   if (util_bitcount(mask) > 1 && k->dw != NULL && k->size >= 16 &&
       (k->dw[0] & 0x7f) != 0x20) {
      g4val_finding(ctx, G4VAL_RULE_U_08, ev->pkt, ctx->state.pp.seq,
                    "WM: %u dispatch modes enabled but the kernel does not "
                    "start with a jump table (opcode 0x%02x)",
                    util_bitcount(mask), k->dw[0] & 0x7f);
   }
}

/* U-09: alpha test needs Pixel Shader Kills Pixel (PRM V2 s.8.4.3.1);
 * Pixel Shader Computed Depth is off with a NULL depth buffer and needs
 * Thread Dispatch Enable (V2 WM_STATE DWord 5).
 */
void
g4val_check_U_09(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const uint32_t *wm = unit_dw(d, G4VAL_UNIT_WM);
   const uint32_t *cc = unit_dw(d, G4VAL_UNIT_CC);
   if (wm == NULL)
      return;
   const bool tde = g4val_get_bool(wm, F(WM_STATE, THREAD_DISPATCH));
   const bool computed = g4val_get_bool(wm, F(WM_STATE, COMPUTED_DEPTH));
   if (cc != NULL && g4val_get_bool(cc, F(COLOR_CALC_STATE, ALPHA_TEST)) &&
       !g4val_get_bool(wm, F(WM_STATE, KILLS_PIXEL)))
      g4val_finding(ctx, G4VAL_RULE_U_09, ev->pkt, ctx->state.pp.seq,
                    "alpha test without WM Pixel Shader Kills Pixel");
   if (computed && depth_is_null(ctx))
      g4val_finding(ctx, G4VAL_RULE_U_09, ev->pkt, ctx->state.depth.seq,
                    "WM Pixel Shader Computed Depth with a NULL depth buffer");
   if (computed && !tde)
      g4val_finding(ctx, G4VAL_RULE_U_09, ev->pkt, ctx->state.pp.seq,
                    "WM Pixel Shader Computed Depth without Thread Dispatch "
                    "Enable");
}

/* U-10: WM and CC Statistics Enable agree, or PS_DEPTH_COUNT is
 * UNPREDICTABLE (PRM V2 WM_STATE, COLOR_CALC_STATE).
 */
void
g4val_check_U_10(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t *wm = unit_dw(ev->draw, G4VAL_UNIT_WM);
   const uint32_t *cc = unit_dw(ev->draw, G4VAL_UNIT_CC);
   if (wm == NULL || cc == NULL)
      return;
   const bool a = g4val_get_bool(wm, F(WM_STATE, STATISTICS));
   const bool b = g4val_get_bool(cc, F(COLOR_CALC_STATE, STATISTICS));
   if (a != b)
      g4val_finding(ctx, G4VAL_RULE_U_10, ev->pkt, ctx->state.pp.seq,
                    "WM Statistics Enable %d, CC Statistics Enable %d", a, b);
}

/* Render-target formats of the draw, for U-11..U-13: calls @fn for every
 * non-null render target the facts know.
 */
static void
for_each_rt(struct g4val_ctx *ctx, const struct g4val_draw *d,
            void (*fn)(struct g4val_ctx *, const struct g4val_event *,
                       uint32_t index, const struct p4_format *, bool blend),
            const struct g4val_event *ev)
{
   const struct p4_facts *f = p4_facts(ctx, d);
   if (!f->rt_known)
      return;
   for (uint32_t i = 0; i < d->surface_count[G4VAL_BT_PS]; i++) {
      const struct g4val_surface_use *su = p4_surface(d, G4VAL_BT_PS, i);
      if (su == NULL || !p4_is_rt(f, i) || su->null || su->ss.dw == NULL)
         continue;
      struct p4_format fmt;
      p4_format((uint32_t)g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, FORMAT)), &fmt);
      if (fmt.known)
         fn(ctx, ev, i, &fmt,
            g4val_get_bool(su->ss.dw, F(RENDER_SURFACE_STATE, BLEND_ENABLE)));
   }
}

static void
u11_rt(struct g4val_ctx *ctx, const struct g4val_event *ev, uint32_t i,
       const struct p4_format *fmt, bool blend)
{
   (void)blend;
   if (!fmt->unorm)
      g4val_finding(ctx, G4VAL_RULE_U_11, ev->pkt, ctx->state.pp.seq,
                    "logic op on render target %u of format %s (only non-sRGB "
                    "UNORM)", i, fmt->name);
}

/* U-11: the CC logic op only on *_UNORM render targets other than sRGB,
 * never together with blending (PRM V2 p.312; STATUS M5a hang table:
 * logic op on R32G32B32A32_UINT hangs).
 */
void
g4val_check_U_11(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t *cc = unit_dw(ev->draw, G4VAL_UNIT_CC);
   if (cc == NULL || !g4val_get_bool(cc, F(COLOR_CALC_STATE, LOGIC_OP_ENABLE)))
      return;
   if (g4val_get_bool(cc, F(COLOR_CALC_STATE, BLEND_ENABLE)))
      g4val_finding(ctx, G4VAL_RULE_U_11, ev->pkt, ctx->state.pp.seq,
                    "Logic Op Enable together with Color Buffer Blend Enable");
   for_each_rt(ctx, ev->draw, u11_rt, ev);
}

static void
u12_rt(struct g4val_ctx *ctx, const struct g4val_event *ev, uint32_t i,
       const struct p4_format *fmt, bool blend)
{
   (void)blend;
   if (!fmt->unorm_or_float)
      g4val_finding(ctx, G4VAL_RULE_U_12, ev->pkt, ctx->state.pp.seq,
                    "alpha test with render target %u of format %s (UNORM or "
                    "FLOAT only)", i, fmt->name);
}

/* U-12: depth writes need a depth buffer (PRM V2 L17145); stencil test or
 * write needs a format with stencil (D32_FLOAT_S8X24_UINT,
 * D24_UNORM_S8_UINT) (L16968, L17019); alpha test only when every render
 * target is UNORM or FLOAT (L17217).  crocus' "at most one colour buffer"
 * for alpha test is not a PRM rule and is not checked (correction 11.3).
 */
void
g4val_check_U_12(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t *cc = unit_dw(ev->draw, G4VAL_UNIT_CC);
   if (cc == NULL)
      return;
   const bool null_depth = depth_is_null(ctx);
   const uint32_t dfmt = null_depth ? G4VAL_NONE :
      (uint32_t)g4val_get(ctx->state.depth_dw, F(3DSTATE_DEPTH_BUFFER, FORMAT));
   if (g4val_get_bool(cc, F(COLOR_CALC_STATE, DEPTH_WRITE)) && null_depth)
      g4val_finding(ctx, G4VAL_RULE_U_12, ev->pkt, ctx->state.depth.seq,
                    "depth writes enabled with a NULL depth buffer");
   const bool stencil = g4val_get_bool(cc, F(COLOR_CALC_STATE, STENCIL_TEST)) ||
                        g4val_get_bool(cc, F(COLOR_CALC_STATE, STENCIL_WRITE));
   if (stencil && dfmt != 0 && dfmt != 2)
      g4val_finding(ctx, G4VAL_RULE_U_12, ev->pkt, ctx->state.depth.seq,
                    "stencil test/write with %s",
                    null_depth ? "a NULL depth buffer" : "a depth format without stencil");
   if (g4val_get_bool(cc, F(COLOR_CALC_STATE, ALPHA_TEST)))
      for_each_rt(ctx, ev->draw, u12_rt, ev);
}

static void
u13_rt(struct g4val_ctx *ctx, const struct g4val_event *ev, uint32_t i,
       const struct p4_format *fmt, bool blend)
{
   (void)blend;
   if (fmt->integer)
      g4val_finding(ctx, G4VAL_RULE_U_13, ev->pkt, ctx->state.pp.seq,
                    "SF Antialiasing Enable with integer render target %u (%s)",
                    i, fmt->name);
}

/* U-13: scissor X/Y Max <= 8191 when the scissor is enabled (PRM V2
 * SCISSOR_RECT); SF antialiasing off with integer render targets; AA Line
 * Distance Mode TRUE on G4X (V2 SF_STATE DWord 6: Manhattan is "for debug
 * only").  Viewport-pointer alignment is the field encoding and
 * resolution is K-03 (correction 11.3).
 */
void
g4val_check_U_13(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const uint32_t *sf = unit_dw(d, G4VAL_UNIT_SF);
   if (sf == NULL)
      return;
   /* The scissor is read only from a viewport that starts its annotated
    * allocation: a pointer into the middle of another allocation is K-05,
    * and its "scissor" is whatever lies there.
    */
   const struct g4val_ref *vp = &d->sf_vp;
   const bool vp_whole = vp->alloc == G4VAL_NONE || ctx->cap->ann == NULL ||
                         ctx->cap->ann->allocs[vp->alloc].offset == vp->offset;
   if (g4val_get_bool(sf, F(SF_STATE, SCISSOR_ENABLE)) && vp->dw != NULL &&
       vp->size >= 32 && vp_whole) {
      const uint32_t *sr = d->sf_vp.dw + F(SF_VIEWPORT, SCISSOR)->dword;
      const uint32_t xmax = (uint32_t)g4val_get(sr, F(SCISSOR_RECT, XMAX));
      const uint32_t ymax = (uint32_t)g4val_get(sr, F(SCISSOR_RECT, YMAX));
      if (xmax > 8191 || ymax > 8191)
         g4val_finding(ctx, G4VAL_RULE_U_13, ev->pkt, ctx->state.pp.seq,
                       "scissor maximum (%u, %u) beyond 8191", xmax, ymax);
   }
   if (!g4val_get_bool(sf, F(SF_STATE, AA_LINE_DISTANCE_MODE)))
      g4val_finding(ctx, G4VAL_RULE_U_13, ev->pkt, ctx->state.pp.seq,
                    "SF AA Line Distance Mode is Manhattan (debug only on G4X)");
   if (g4val_get_bool(sf, F(SF_STATE, AA_ENABLE)))
      for_each_rt(ctx, d, u13_rt, ev);
}

/* U-14 (WARN): CLIP as crocus programs it on G4X: Negative W ClipTest,
 * guard-band and viewport XY tests on (crocus_state.c:6665-6723).
 */
void
g4val_check_U_14(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   if (!unit_runs(ctx, d, G4VAL_UNIT_CLIP))
      return;
   const uint32_t *c = unit_dw(d, G4VAL_UNIT_CLIP);
   const bool negw = g4val_get_bool(c, F(CLIP_STATE, NEGATIVE_W_CLIPTEST));
   const bool gb = g4val_get_bool(c, F(CLIP_STATE, GUARDBAND_CLIPTEST));
   const bool xy = g4val_get_bool(c, F(CLIP_STATE, VIEWPORT_XY_CLIPTEST));
   if (!negw || !gb || !xy)
      g4val_finding(ctx, G4VAL_RULE_U_14, ev->pkt, ctx->state.pp.seq,
                    "CLIP: Negative W %d, guard band %d, viewport XY %d (crocus "
                    "sets all three)", negw, gb, xy);
}

/* U-15: a dual-source render-target write (message control 2 or 3) needs
 * Color Buffer Blend Enable in CC (crocus_state.c:1564-1580; g4vk's dummy
 * blend).  From the WM kernel; nothing when it was not decoded.
 */
void
g4val_check_U_15(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t *cc = unit_dw(ev->draw, G4VAL_UNIT_CC);
   if (cc == NULL)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   if (f->dual_src_known && f->dual_src &&
       !g4val_get_bool(cc, F(COLOR_CALC_STATE, BLEND_ENABLE)))
      g4val_finding(ctx, G4VAL_RULE_U_15, ev->pkt, ctx->state.pp.seq,
                    "dual-source render target write without Color Buffer "
                    "Blend Enable");
}

/* U-16 (STATUS open item 16, measured): no WM with Pixel Shader Computed
 * Depth while the depth buffer is at Minimum Array Element != 0 or LOD
 * != 0 (the depth surface selected natively, not through a face/offset).
 * The driver's fallback renders such application draws into a layer-0
 * temporary (genX_draw.c ds_redirect_begin), which this rule sees as
 * computed depth at element 0: clean; the copies in and out are internal
 * depth writes (waiver draw:internal).  A finding is the direct form: only
 * G4VK_DEBUG=xdepthlayer (the hardware experiment) emits it; otherwise the
 * driver refuses a draw it could not redirect (emit_wm_unit).
 */
void
g4val_check_U_16(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t *wm = unit_dw(ev->draw, G4VAL_UNIT_WM);
   if (wm == NULL || depth_is_null(ctx) ||
       !g4val_get_bool(wm, F(WM_STATE, THREAD_DISPATCH)) ||
       !g4val_get_bool(wm, F(WM_STATE, COMPUTED_DEPTH)))
      return;
   const uint32_t *db = ctx->state.depth_dw;
   const uint32_t lod = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, LOD));
   const uint32_t el = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, MIN_ARRAY_ELEMENT));
   if (lod != 0 || el != 0)
      g4val_finding(ctx, G4VAL_RULE_U_16, ev->pkt, ctx->state.depth.seq,
                    "WM computes depth into depth LOD %u, Minimum Array "
                    "Element %u", lod, el);
}
