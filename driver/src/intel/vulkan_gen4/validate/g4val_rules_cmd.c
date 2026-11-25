/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Rules C-* (command contents), design section 3.2 as
 * corrected in section 8.7.
 *
 * C-01 (P3 part): every bit of a whitelisted genxml command that no genxml
 * field defines is reserved and must be zero (the PRM field tables mark
 * those bits "Format: MBZ").  The masks are built once per session from the
 * intel_group field lists (ctx->v->rule_session[C_01]).  Undecodable
 * headers, commands outside the whitelist and wrong DWord Lengths are the
 * walker's C-01 findings.  Alignment of pointer fields (unit states,
 * binding tables, STATE_BASE_ADDRESS bases, PIPE_CONTROL destination) is
 * the same check: the low bits below an address field are reserved.
 */

#include "g4val_priv.h"

#include <inttypes.h>

#include "decoder/intel_decoder.h"
#include "util/ralloc.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

#define SURFTYPE_1D     0
#define SURFTYPE_2D     1
#define SURFTYPE_3D     2
#define SURFTYPE_CUBE   3
#define SURFTYPE_NULL   7

static const char *const unit_names[G4VAL_UNIT_COUNT] = {
   "VS", "GS", "CLIP", "SF", "WM", "CC",
};

/* ------------------------------------------------------------------------
 * C-01: reserved bits
 * ------------------------------------------------------------------------ */

#define C01_MAX_DW 16

struct c01_mask {
   bool built;
   bool variable;               /* a variable-length array follows */
   uint32_t ndw;                /* dwords the mask covers */
   uint32_t dw[C01_MAX_DW];
};

struct c01_session {
   struct c01_mask cmd[G4VAL_CMD_COUNT];
   struct c01_mask ve, vb;      /* VERTEX_ELEMENT_STATE, VERTEX_BUFFER_STATE */
};

static void
c01_mark(struct c01_mask *m, int lo, int hi)
{
   for (int b = MAX2(lo, 0); b <= hi; b++) {
      if (b / 32 < C01_MAX_DW)
         m->dw[b / 32] |= 1u << (b % 32);
   }
}

static void
c01_add(struct c01_mask *m, const struct intel_group *g, int base, unsigned depth)
{
   for (const struct intel_field *f = g->fields; f != NULL; f = f->next) {
      if (f->array != NULL) {
         const struct intel_group *a = f->array;
         if (a->array_count == 0 || a->variable || depth > 4) {
            m->variable = true;
            continue;
         }
         for (uint32_t i = 0; i < a->array_count; i++)
            c01_add(m, a, base + (int)a->array_offset + (int)(i * a->array_item_size),
                    depth + 1);
         continue;
      }
      if (f->type.kind == INTEL_TYPE_MBZ)
         continue;
      c01_mark(m, base + f->start, base + f->end);
   }
}

static void
c01_build(struct c01_mask *m, const struct intel_group *g, uint32_t ndw)
{
   memset(m, 0, sizeof(*m));
   m->built = true;
   if (g == NULL)
      return;
   m->ndw = MIN2(ndw, C01_MAX_DW);
   c01_add(m, g, 0, 0);
}

static struct c01_session *
c01_session(struct g4val_ctx *ctx)
{
   struct c01_session *s = ctx->v->rule_session[G4VAL_RULE_C_01];
   if (s == NULL) {
      s = rzalloc(ctx->v->mem_ctx, struct c01_session);
      if (s == NULL)
         return NULL;
      const struct g4val_spec *sp = ctx->spec;
      c01_build(&s->ve, sp->struct_group[G4VAL_STRUCT_VERTEX_ELEMENT_STATE],
                sp->struct_length[G4VAL_STRUCT_VERTEX_ELEMENT_STATE]);
      c01_build(&s->vb, sp->struct_group[G4VAL_STRUCT_VERTEX_BUFFER_STATE],
                sp->struct_length[G4VAL_STRUCT_VERTEX_BUFFER_STATE]);
      ctx->v->rule_session[G4VAL_RULE_C_01] = s;
   }
   return s;
}

/* Reports the first dword of @dw[0..n) with bits outside @m. */
static bool
c01_check(struct g4val_ctx *ctx, const struct c01_mask *m, const uint32_t *dw,
          uint32_t n, uint32_t first_dw, const char *what)
{
   for (uint32_t i = 0; i < n && i < m->ndw; i++) {
      const uint32_t bad = dw[i] & ~m->dw[i];
      if (bad == 0)
         continue;
      g4val_finding(ctx, G4VAL_RULE_C_01, NULL, G4VAL_NONE,
                    "%s dword %u: reserved bits 0x%08x set (dword 0x%08x; no genxml "
                    "field defines them)", what, first_dw + i, bad, dw[i]);
      return true;
   }
   return false;
}

void
g4val_check_C_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (!G4VAL_CMD_IS_GENXML(p->cmd) || p->group == NULL || p->ndw == 0)
      return;
   struct c01_session *s = c01_session(ctx);
   if (s == NULL)
      return;
   struct c01_mask *m = &s->cmd[p->cmd];
   if (!m->built) {
      const uint32_t len = p->group->dw_length ? p->group->dw_length : 1;
      c01_build(m, p->group, len);
   }
   const char *name = g4val_cmd_name(p->cmd);

   if (p->cmd == G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS ||
       p->cmd == G4VAL_CMD_3DSTATE_VERTEX_BUFFERS) {
      if (c01_check(ctx, m, p->dw, 1, 0, name))
         return;
      const bool ve = p->cmd == G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS;
      const struct c01_mask *e = ve ? &s->ve : &s->vb;
      const uint32_t size = ve ? 2 : 4;
      for (uint32_t i = 1; i + size <= p->ndw; i += size) {
         char what[96];
         snprintf(what, sizeof(what), "%s entry %u", name, (i - 1) / size);
         if (c01_check(ctx, e, p->dw + i, size, i, what))
            return;
      }
      return;
   }
   uint32_t n = p->ndw;
   if (m->variable || p->group->dw_length == 0)
      n = 1;
   c01_check(ctx, m, p->dw, MIN2(n, p->group->dw_length ? p->group->dw_length : 1), 0,
             name);
}

/* ------------------------------------------------------------------------
 * Shared: URB fields, CURBE readers
 * ------------------------------------------------------------------------ */

static const struct {
   uint16_t entries, size, threads;
} urb_fields[4] = {
   { G4VAL_F_VS_STATE_URB_ENTRIES, G4VAL_F_VS_STATE_URB_ALLOC_SIZE,
     G4VAL_F_VS_STATE_MAX_THREADS },
   { G4VAL_F_GS_STATE_URB_ENTRIES, G4VAL_F_GS_STATE_URB_ALLOC_SIZE,
     G4VAL_F_GS_STATE_MAX_THREADS },
   { G4VAL_F_CLIP_STATE_URB_ENTRIES, G4VAL_F_CLIP_STATE_URB_ALLOC_SIZE,
     G4VAL_F_CLIP_STATE_MAX_THREADS },
   { G4VAL_F_SF_STATE_URB_ENTRIES, G4VAL_F_SF_STATE_URB_ALLOC_SIZE,
     G4VAL_F_SF_STATE_MAX_THREADS },
};

static const enum g4val_struct unit_struct[G4VAL_UNIT_COUNT] = {
   G4VAL_STRUCT_VS_STATE, G4VAL_STRUCT_GS_STATE, G4VAL_STRUCT_CLIP_STATE,
   G4VAL_STRUCT_SF_STATE, G4VAL_STRUCT_WM_STATE, G4VAL_STRUCT_COLOR_CALC_STATE,
};

static void
read_urb(const struct g4val_ctx *ctx, const struct g4val_state *s,
         uint32_t out[4][3])
{
   memset(out, 0, sizeof(uint32_t) * 4 * 3);
   if (!s->pp.valid)
      return;
   for (unsigned u = 0; u < 4; u++) {
      if ((u == G4VAL_UNIT_GS && !s->gs_enable) ||
          (u == G4VAL_UNIT_CLIP && !s->clip_enable))
         continue;
      uint64_t off;
      const uint32_t bo = g4val_capture_find_addr(ctx->cap, s->unit_addr[u], &off);
      const uint32_t *dw = bo == G4VAL_NONE ? NULL :
         g4val_capture_ptr(ctx->cap, bo, off,
                           4ull * ctx->spec->struct_length[unit_struct[u]]);
      if (dw == NULL)
         continue;
      out[u][0] = (uint32_t)g4val_get(dw, &ctx->spec->field[urb_fields[u].entries]);
      out[u][1] = (uint32_t)g4val_get(dw, &ctx->spec->field[urb_fields[u].size]);
      out[u][2] = (uint32_t)g4val_get(dw, &ctx->spec->field[urb_fields[u].threads]);
   }
}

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

/* ------------------------------------------------------------------------
 * C-02: URB_FENCE ordering and reallocation bits
 * ------------------------------------------------------------------------ */

#define URB_ROWS 384   /* G4X URB size in rows (intel_device_info urb.size) */

void
g4val_check_C_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->pkt->cmd != G4VAL_CMD_URB_FENCE)
      return;
   static const char *const fence_names[6] = { "VS", "GS", "CLIP", "SF", "VFE", "CS" };
   const struct g4val_state *s = &ctx->state, *n = ctx->next;
   const uint32_t *f = n->fence;

   /* VS <= GS <= CLIP <= SF <= CS <= URB size (VFE is not used by the 3D
    * pipeline); VS > 0.
    */
   static const unsigned order[5] = { 0, 1, 2, 3, 5 };
   for (unsigned i = 0; i + 1 < ARRAY_SIZE(order); i++) {
      if (f[order[i]] > f[order[i + 1]]) {
         g4val_finding(ctx, G4VAL_RULE_C_02, NULL, G4VAL_NONE,
                       "URB_FENCE: %s Fence %u above %s Fence %u",
                       fence_names[order[i]], f[order[i]], fence_names[order[i + 1]],
                       f[order[i + 1]]);
         return;
      }
   }
   if (f[5] > URB_ROWS)
      g4val_finding(ctx, G4VAL_RULE_C_02, NULL, G4VAL_NONE,
                    "URB_FENCE: CS Fence %u beyond the %u URB rows", f[5], URB_ROWS);
   if (f[0] == 0)
      g4val_finding(ctx, G4VAL_RULE_C_02, NULL, G4VAL_NONE, "URB_FENCE: VS Fence 0");

   /* Reallocation requests: every 3D unit and CS at the first fence of the
    * execbuf (no hardware context carries the old allocation); afterwards
    * every unit whose region or entries/size changed.
    */
   static const unsigned units[5] = { 0, 1, 2, 3, 5 };
   uint32_t need = 0;
   const char *why = NULL;
   if (!s->urb_fence.valid) {
      need = 0x2f;
      why = "first URB_FENCE of the execbuf";
   } else {
      for (unsigned i = 0; i < ARRAY_SIZE(units); i++) {
         const unsigned u = units[i];
         const uint32_t start_now = u == 0 ? 0 : u == 5 ? f[3] : f[u - 1];
         const uint32_t start_old = u == 0 ? 0 : u == 5 ? s->fence[3] : s->fence[u - 1];
         if (start_now != start_old || f[u] != s->fence[u])
            need |= 1u << u;
      }
      if (s->urb_snapshot_valid && s->pp.valid) {
         uint32_t now[4][3];
         read_urb(ctx, s, now);
         for (unsigned u = 0; u < 4; u++) {
            if (now[u][0] != s->urb_snapshot[u][0] || now[u][1] != s->urb_snapshot[u][1])
               need |= 1u << u;
         }
      }
      why = "region or entries/size changed since the previous URB_FENCE";
   }
   const uint32_t missing = need & ~n->realloc_mask;
   if (missing == 0)
      return;
   char list[64];
   size_t len = 0;
   list[0] = '\0';
   for (unsigned u = 0; u < 6; u++) {
      if (missing & (1u << u))
         len += snprintf(list + len, sizeof(list) - len, "%s%s", len ? ", " : "",
                         fence_names[u]);
   }
   g4val_finding(ctx, G4VAL_RULE_C_02, NULL,
                 s->urb_fence.valid ? s->urb_fence.seq : G4VAL_NONE,
                 "URB_FENCE without the Reallocation Request of %s (%s)", list, why);
}

/* ------------------------------------------------------------------------
 * C-03: each fence span holds the unit's entries x (allocation size + 1)
 * ------------------------------------------------------------------------ */

void
g4val_check_C_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   if (!s->urb_fence.valid)
      return;
   const uint32_t *f = s->fence;
   for (unsigned u = 0; u < 4; u++) {
      if (!d->unit_enabled[u] || d->unit[u].dw == NULL)
         continue;
      const uint32_t start = u == 0 ? 0 : f[u - 1];
      if (f[u] < start)
         continue;   /* C-02 */
      const uint64_t entries = g4val_get(d->unit[u].dw, &ctx->spec->field[urb_fields[u].entries]);
      const uint64_t size = g4val_get(d->unit[u].dw, &ctx->spec->field[urb_fields[u].size]) + 1;
      if (entries * size <= f[u] - start)
         continue;
      g4val_finding(ctx, G4VAL_RULE_C_03, NULL, s->urb_fence.seq,
                    "%s: %" PRIu64 " URB entries x %" PRIu64 " rows exceed its URB_FENCE "
                    "region of %u rows (packet %u)", unit_names[u], entries, size,
                    f[u] - start, s->urb_fence.seq);
   }
   if (s->cs_urb.valid && f[5] >= f[3]) {
      const uint64_t need = (uint64_t)s->cs_entries * (s->cs_alloc_size + 1);
      if (need > f[5] - f[3])
         g4val_finding(ctx, G4VAL_RULE_C_03, NULL, s->cs_urb.seq,
                       "CS: CS_URB_STATE %u entries x %u rows exceed the CS region of "
                       "%u rows", s->cs_entries, s->cs_alloc_size + 1, f[5] - f[3]);
   }
}

/* ------------------------------------------------------------------------
 * C-04: CS_URB_STATE and CONSTANT_BUFFER
 * ------------------------------------------------------------------------ */

void
g4val_check_C_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   if (ev->type == G4VAL_HOOK_DRAW) {
      if (!s->curbe.valid || s->curbe_valid)
         return;
      const uint32_t readers = curbe_readers(ctx, ev->draw);
      for (unsigned u = 0; u < G4VAL_UNIT_COUNT; u++) {
         if (readers & (1u << u)) {
            g4val_finding(ctx, G4VAL_RULE_C_04, NULL, s->curbe.seq,
                          "%s reads the CURBE while the CONSTANT_BUFFER in force "
                          "(packet %u) is not valid", unit_names[u], s->curbe.seq);
            return;
         }
      }
      return;
   }
   const struct g4val_packet *p = ev->pkt;
   const struct g4val_state *n = ctx->next;
   if (p->cmd == G4VAL_CMD_CS_URB_STATE) {
      if (n->cs_entries > 4)
         g4val_finding(ctx, G4VAL_RULE_C_04, NULL, G4VAL_NONE,
                       "CS_URB_STATE: %u URB entries, at most 4", n->cs_entries);
      return;
   }
   if (p->cmd != G4VAL_CMD_CONSTANT_BUFFER || !n->curbe_valid || !s->cs_urb.valid)
      return;   /* no CS_URB_STATE yet: O-06 */
   if (s->cs_entries == 0)
      g4val_finding(ctx, G4VAL_RULE_C_04, NULL, s->cs_urb.seq,
                    "CONSTANT_BUFFER valid while CS_URB_STATE (packet %u) allocates no "
                    "CURBE entries", s->cs_urb.seq);
   else if (n->curbe_length > s->cs_alloc_size)
      g4val_finding(ctx, G4VAL_RULE_C_04, NULL, s->cs_urb.seq,
                    "CONSTANT_BUFFER Buffer Length %u (%u units) exceeds the CS URB "
                    "Entry Allocation Size %u (%u units)", n->curbe_length,
                    n->curbe_length + 1, s->cs_alloc_size, s->cs_alloc_size + 1);
}

/* ------------------------------------------------------------------------
 * C-05: STATE_BASE_ADDRESS bounds, General State Base 0
 * ------------------------------------------------------------------------ */

void
g4val_check_C_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->pkt->cmd != G4VAL_CMD_STATE_BASE_ADDRESS)
      return;
   const struct g4val_state *n = ctx->next;
   if (n->general_base != 0)
      g4val_finding(ctx, G4VAL_RULE_C_05, NULL, G4VAL_NONE,
                    "General State Base Address 0x%08" PRIx64 ", g4vk addresses "
                    "unit states and kernels absolutely (base 0)", n->general_base);
   if (n->general_bound != 0 && n->general_bound <= n->general_base)
      g4val_finding(ctx, G4VAL_RULE_C_05, NULL, G4VAL_NONE,
                    "General State Access Upper Bound 0x%08" PRIx64 " not above its "
                    "base 0x%08" PRIx64, n->general_bound, n->general_base);
   if (n->indirect_bound != 0 && n->indirect_bound != 0xfffff000u &&
       n->indirect_bound <= n->indirect_base)
      g4val_finding(ctx, G4VAL_RULE_C_05, NULL, G4VAL_NONE,
                    "Indirect Object Access Upper Bound 0x%08" PRIx64 " not above its "
                    "base 0x%08" PRIx64, n->indirect_bound, n->indirect_base);
}

/* ------------------------------------------------------------------------
 * C-06: PIPELINED_POINTERS: GS enabled implies CLIP enabled
 * ------------------------------------------------------------------------ */

void
g4val_check_C_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->pkt->cmd != G4VAL_CMD_3DSTATE_PIPELINED_POINTERS)
      return;
   const struct g4val_state *n = ctx->next;
   if (n->gs_enable && !n->clip_enable)
      g4val_finding(ctx, G4VAL_RULE_C_06, NULL, G4VAL_NONE,
                    "3DSTATE_PIPELINED_POINTERS enables the GS with the CLIP unit "
                    "disabled (incomplete GS objects are not filtered)");
}

/* ------------------------------------------------------------------------
 * C-07: binding-table pointers non-zero for VS/PS with entries
 * ------------------------------------------------------------------------ */

void
g4val_check_C_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   if (!s->btp.valid)
      return;
   const uint32_t *vs = d->unit[G4VAL_UNIT_VS].dw, *wm = d->unit[G4VAL_UNIT_WM].dw;
   if (vs != NULL && g4val_get(vs, F(VS_STATE, BT_ENTRY_COUNT)) != 0 && s->bt_offset[0] == 0)
      g4val_finding(ctx, G4VAL_RULE_C_07, NULL, s->btp.seq,
                    "VS binding table pointer 0 with %u entries (offset 0 of a state "
                    "object is never a binding table)",
                    (uint32_t)g4val_get(vs, F(VS_STATE, BT_ENTRY_COUNT)));
   if (wm != NULL && g4val_get(wm, F(WM_STATE, BT_ENTRY_COUNT)) != 0 && s->bt_offset[4] == 0)
      g4val_finding(ctx, G4VAL_RULE_C_07, NULL, s->btp.seq,
                    "PS binding table pointer 0 with %u entries (offset 0 of a state "
                    "object is never a binding table)",
                    (uint32_t)g4val_get(wm, F(WM_STATE, BT_ENTRY_COUNT)));
}

/* ------------------------------------------------------------------------
 * C-08: 3DSTATE_VERTEX_BUFFERS
 * ------------------------------------------------------------------------ */

void
g4val_check_C_08(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_3DSTATE_VERTEX_BUFFERS || p->ndw == 0)
      return;
   if ((p->ndw - 1) % 4 != 0)
      g4val_finding(ctx, G4VAL_RULE_C_08, NULL, G4VAL_NONE,
                    "3DSTATE_VERTEX_BUFFERS of %u dwords: not whole 4-dword entries",
                    p->ndw);
   const uint32_t n = (p->ndw - 1) / 4;
   if (n == 0 || n > G4VAL_MAX_VB) {
      g4val_finding(ctx, G4VAL_RULE_C_08, NULL, G4VAL_NONE,
                    "3DSTATE_VERTEX_BUFFERS with %u entries (1..%u)", n, G4VAL_MAX_VB);
      return;
   }
   uint32_t seen = 0;
   for (uint32_t i = 0; i < n; i++) {
      const uint32_t index =
         (uint32_t)g4val_get(p->dw + 1 + 4 * i, F(VERTEX_BUFFER_STATE, INDEX));
      if (index >= G4VAL_MAX_VB) {
         g4val_finding(ctx, G4VAL_RULE_C_08, NULL, G4VAL_NONE,
                       "3DSTATE_VERTEX_BUFFERS entry %u: Vertex Buffer Index %u (0..16)",
                       i, index);
      } else if (seen & (1u << index)) {
         g4val_finding(ctx, G4VAL_RULE_C_08, NULL, G4VAL_NONE,
                       "3DSTATE_VERTEX_BUFFERS: Vertex Buffer Index %u given twice", index);
      } else {
         seen |= 1u << index;
      }
   }
}

/* ------------------------------------------------------------------------
 * C-09: 3DSTATE_VERTEX_ELEMENTS
 * ------------------------------------------------------------------------ */

#define VFCOMP_NOSTORE   0
#define VFCOMP_STORE_SRC 1

static const uint16_t ve_comp[4] = {
   G4VAL_F_VERTEX_ELEMENT_STATE_COMP0, G4VAL_F_VERTEX_ELEMENT_STATE_COMP1,
   G4VAL_F_VERTEX_ELEMENT_STATE_COMP2, G4VAL_F_VERTEX_ELEMENT_STATE_COMP3,
};

void
g4val_check_C_09(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->type == G4VAL_HOOK_DRAW) {
      const struct g4val_state *s = &ctx->state;
      if (!s->ve.valid)
         return;
      for (uint32_t e = 0; e < s->ve_count; e++) {
         const uint32_t *ve = s->ve_dw + 2 * e;
         if (!g4val_get_bool(ve, F(VERTEX_ELEMENT_STATE, VALID)))
            continue;
         bool src = false;
         for (unsigned c = 0; c < 4; c++)
            src |= g4val_get(ve, &ctx->spec->field[ve_comp[c]]) == VFCOMP_STORE_SRC;
         if (!src)
            continue;
         const uint32_t index = (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, VB_INDEX));
         if (index >= G4VAL_MAX_VB || !s->vb[index].valid)
            g4val_finding(ctx, G4VAL_RULE_C_09, NULL, s->ve.seq,
                          "vertex element %u reads vertex buffer %u, which is %s", e,
                          index, index >= G4VAL_MAX_VB ? "out of range" : "not defined");
      }
      return;
   }

   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS || p->ndw == 0)
      return;
   if ((p->ndw - 1) % 2 != 0)
      g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                    "3DSTATE_VERTEX_ELEMENTS of %u dwords: not whole 2-dword elements",
                    p->ndw);
   const uint32_t n = (p->ndw - 1) / 2;
   if (n == 0 || n > G4VAL_MAX_VE) {
      g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                    "3DSTATE_VERTEX_ELEMENTS with %u elements (1..%u)", n, G4VAL_MAX_VE);
      return;
   }
   for (uint32_t i = 0; i < n; i++) {
      const uint32_t *ve = p->dw + 1 + 2 * i;
      const uint32_t dst = (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, DST_OFFSET));
      if (dst != 4 * i) {
         g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                       "vertex element %u: Destination Element Offset %u, expected %u",
                       i, dst, 4 * i);
      }
      uint32_t comps[4];
      for (unsigned c = 0; c < 4; c++)
         comps[c] = (uint32_t)g4val_get(ve, &ctx->spec->field[ve_comp[c]]);
      if (comps[0] == VFCOMP_NOSTORE)
         g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                       "vertex element %u: Component 0 Control is NOSTORE", i);
      bool nostore = false, after = false, any = false;
      for (unsigned c = 0; c < 4; c++) {
         if (comps[c] == VFCOMP_NOSTORE)
            nostore = any = true;
         else if (nostore)
            after = true;
      }
      if (after)
         g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                       "vertex element %u: a stored component after a NOSTORE one", i);
      if (any && i + 1 < n)
         g4val_finding(ctx, G4VAL_RULE_C_09, NULL, G4VAL_NONE,
                       "vertex element %u of %u: NOSTORE components only in the last "
                       "element", i, n);
   }
}

/* ------------------------------------------------------------------------
 * C-10: vertex and index buffers
 * ------------------------------------------------------------------------ */

void
g4val_check_C_10(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->type == G4VAL_HOOK_DRAW) {
      const struct g4val_draw *d = ev->draw;
      const struct g4val_capture *cap = ctx->cap;
      for (unsigned i = 0; i < G4VAL_MAX_VB; i++) {
         const uint32_t bo = d->vb[i].bo;
         if (bo != G4VAL_NONE && cap->bos[bo].tiling != 0)
            g4val_finding(ctx, G4VAL_RULE_C_10, NULL, ctx->state.vb[i].seq,
                          "vertex buffer %u in object %u, which is tiled (%u)", i, bo,
                          cap->bos[bo].tiling);
      }
      const uint32_t ib = d->ib.bo;
      if (ib != G4VAL_NONE && cap->bos[ib].tiling != 0)
         g4val_finding(ctx, G4VAL_RULE_C_10, NULL, ctx->state.ib.seq,
                       "index buffer in object %u, which is tiled (%u)", ib,
                       cap->bos[ib].tiling);
      return;
   }
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_3DSTATE_INDEX_BUFFER)
      return;
   const uint32_t fmt = (uint32_t)g4val_get(p->dw, F(3DSTATE_INDEX_BUFFER, FORMAT));
   if (fmt > 2) {
      g4val_finding(ctx, G4VAL_RULE_C_10, NULL, G4VAL_NONE,
                    "3DSTATE_INDEX_BUFFER: Index Format %u is reserved", fmt);
      return;
   }
   const uint32_t isz = 1u << fmt;
   const uint64_t start = g4val_get_addr(p->dw, F(3DSTATE_INDEX_BUFFER, START));
   const uint64_t end = g4val_get_addr(p->dw, F(3DSTATE_INDEX_BUFFER, END));
   if (start % isz)
      g4val_finding(ctx, G4VAL_RULE_C_10, NULL, G4VAL_NONE,
                    "3DSTATE_INDEX_BUFFER: start 0x%08" PRIx64 " not aligned to the "
                    "%u-byte index size", start, isz);
   if (end != 0 && end < start)
      g4val_finding(ctx, G4VAL_RULE_C_10, NULL, G4VAL_NONE,
                    "3DSTATE_INDEX_BUFFER: end 0x%08" PRIx64 " below start 0x%08" PRIx64,
                    end, start);
   else if (end != 0 && (end + 1 - start) % isz)
      g4val_finding(ctx, G4VAL_RULE_C_10, NULL, G4VAL_NONE,
                    "3DSTATE_INDEX_BUFFER: [0x%08" PRIx64 ", 0x%08" PRIx64 "] is not a "
                    "whole number of %u-byte indices", start, end, isz);
}

/* ------------------------------------------------------------------------
 * C-11: 3DPRIMITIVE
 * ------------------------------------------------------------------------ */

#define PRIM_LINELIST_ADJ   0x09
#define PRIM_TRISTRIP_ADJ   0x0c
#define PRIM_QUADLIST       0x07
#define PRIM_QUADSTRIP      0x08
#define PRIM_RECTLIST       0x0f
#define PRIM_LINELOOP       0x10

void
g4val_check_C_11(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *d = ev->draw;
   const struct g4val_state *s = &ctx->state;
   if (d->skipped)
      return;
   const uint32_t *dw = d->prim->dw;
   const uint32_t topo = (uint32_t)g4val_get(dw, F(3DPRIMITIVE, TOPOLOGY));
   if (g4val_get(dw, F(3DPRIMITIVE, INSTANCE_COUNT)) == 0)
      g4val_finding(ctx, G4VAL_RULE_C_11, NULL, G4VAL_NONE,
                    "3DPRIMITIVE with Instance Count 0");
   if (topo == 0 || topo == 0x15 || topo >= 0x17) {
      g4val_finding(ctx, G4VAL_RULE_C_11, NULL, G4VAL_NONE,
                    "3DPRIMITIVE topology 0x%02x is reserved", topo);
      return;
   }
   if (topo >= PRIM_LINELIST_ADJ && topo <= PRIM_TRISTRIP_ADJ && !s->gs_enable &&
       !s->clip_enable)
      g4val_finding(ctx, G4VAL_RULE_C_11, NULL, s->pp.seq,
                    "3DPRIMITIVE topology 0x%02x (adjacency) with GS and CLIP disabled",
                    topo);
   if ((topo == PRIM_LINELOOP || topo == PRIM_QUADLIST || topo == PRIM_QUADSTRIP) &&
       !s->gs_enable)
      g4val_finding(ctx, G4VAL_RULE_C_11, NULL, s->pp.seq,
                    "3DPRIMITIVE topology 0x%02x is not valid after the GS stage and "
                    "the GS is disabled", topo);
   if (topo == PRIM_RECTLIST) {
      const uint32_t *clip = d->unit[G4VAL_UNIT_CLIP].dw;
      const uint32_t *sf = d->unit[G4VAL_UNIT_SF].dw;
      if (s->clip_enable && clip != NULL && g4val_get(clip, F(CLIP_STATE, CLIP_MODE)) == 0)
         g4val_finding(ctx, G4VAL_RULE_C_11, NULL, s->pp.seq,
                       "RECTLIST with the CLIP unit enabled in Clip Mode NORMAL");
      if (sf != NULL && g4val_get_bool(sf, F(SF_STATE, VIEWPORT_TRANSFORM)))
         g4val_finding(ctx, G4VAL_RULE_C_11, NULL, s->pp.seq,
                       "RECTLIST with the SF Viewport Transform enabled");
   }
   if (g4val_get(dw, F(3DPRIMITIVE, ACCESS_TYPE)) == 1 && !s->ib.valid)
      g4val_finding(ctx, G4VAL_RULE_C_11, NULL, G4VAL_NONE,
                    "3DPRIMITIVE with RANDOM access and no 3DSTATE_INDEX_BUFFER");
}

/* ------------------------------------------------------------------------
 * C-12: 3DSTATE_DRAWING_RECTANGLE
 * ------------------------------------------------------------------------ */

void
g4val_check_C_12(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->type == G4VAL_HOOK_PACKET) {
      const struct g4val_packet *p = ev->pkt;
      if (p->cmd != G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE)
         return;
      const uint32_t x0 = (uint32_t)g4val_get(p->dw, F(3DSTATE_DRAWING_RECTANGLE, XMIN));
      const uint32_t y0 = (uint32_t)g4val_get(p->dw, F(3DSTATE_DRAWING_RECTANGLE, YMIN));
      const uint32_t x1 = (uint32_t)g4val_get(p->dw, F(3DSTATE_DRAWING_RECTANGLE, XMAX));
      const uint32_t y1 = (uint32_t)g4val_get(p->dw, F(3DSTATE_DRAWING_RECTANGLE, YMAX));
      if (x0 > x1 || y0 > y1)
         g4val_finding(ctx, G4VAL_RULE_C_12, NULL, G4VAL_NONE,
                       "3DSTATE_DRAWING_RECTANGLE: min (%u, %u) above max (%u, %u)",
                       x0, y0, x1, y1);
      if (x1 > 8191 || y1 > 8191 || x0 > 8191 || y0 > 8191)
         g4val_finding(ctx, G4VAL_RULE_C_12, NULL, G4VAL_NONE,
                       "3DSTATE_DRAWING_RECTANGLE: (%u, %u)-(%u, %u) outside [0, 8191]",
                       x0, y0, x1, y1);
      return;
   }

   /* Inside every bound render target (annotated draws only). */
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   if (!s->rect.valid)
      return;
   const uint32_t x1 = (uint32_t)g4val_get(s->rect_dw, F(3DSTATE_DRAWING_RECTANGLE, XMAX));
   const uint32_t y1 = (uint32_t)g4val_get(s->rect_dw, F(3DSTATE_DRAWING_RECTANGLE, YMAX));
   for (uint32_t i = 0; i < d->surface_count[G4VAL_BT_PS]; i++) {
      const struct g4val_surface_use *su = &d->surfaces[G4VAL_BT_PS][i];
      if (!su->is_rt || su->null || su->ss.dw == NULL)
         continue;
      const uint32_t *ss = su->ss.dw;
      const uint32_t lod = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD));
      const uint32_t w = MAX2((uint32_t)(g4val_get(ss, F(RENDER_SURFACE_STATE, WIDTH)) + 1)
                                 >> MIN2(lod, 31), 1);
      const uint32_t h = MAX2((uint32_t)(g4val_get(ss, F(RENDER_SURFACE_STATE, HEIGHT)) + 1)
                                 >> MIN2(lod, 31), 1);
      if (x1 >= w || y1 >= h)
         g4val_finding(ctx, G4VAL_RULE_C_12, NULL, s->rect.seq,
                       "drawing rectangle max (%u, %u) outside render target %u "
                       "(%ux%u at LOD %u)", x1, y1, i, w, h, lod);
   }
}

/* ------------------------------------------------------------------------
 * C-13: PIPE_CONTROL
 * ------------------------------------------------------------------------ */

void
g4val_check_C_13(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_PIPE_CONTROL)
      return;
   const uint32_t op = (uint32_t)g4val_get(p->dw, F(PIPE_CONTROL, POST_SYNC_OP));
   if (op != 0 && !g4val_get_bool(p->dw, F(PIPE_CONTROL, DEST_ADDRESS_TYPE)))
      g4val_finding(ctx, G4VAL_RULE_C_13, NULL, G4VAL_NONE,
                    "PIPE_CONTROL post-sync write %u with Destination Address Type "
                    "PGTT (G45 under i915 has no per-process GTT; crocus uses GGTT)", op);
   if (g4val_get_bool(p->dw, F(PIPE_CONTROL, DEPTH_STALL)) &&
       g4val_get_bool(p->dw, F(PIPE_CONTROL, WRITE_CACHE_FLUSH)))
      g4val_finding(ctx, G4VAL_RULE_C_13, NULL, G4VAL_NONE,
                    "PIPE_CONTROL with Depth Stall Enable and Write Cache Flush Enable: "
                    "the render cache is not flushed while Depth Stall is set");
}

/* ------------------------------------------------------------------------
 * C-14: MI_FLUSH Global Snapshot Count Reset
 * ------------------------------------------------------------------------ */

void
g4val_check_C_14(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_MI_FLUSH ||
       !g4val_get_bool(p->dw, F(MI_FLUSH, GLOBAL_SNAPSHOT_COUNT_RESET)))
      return;
   g4val_finding(ctx, G4VAL_RULE_C_14, NULL, G4VAL_NONE,
                 "MI_FLUSH with Global Snapshot Count Reset (resets the statistics "
                 "counters)");
}

/* ------------------------------------------------------------------------
 * C-15: 3DSTATE_DEPTH_BUFFER
 * ------------------------------------------------------------------------ */

void
g4val_check_C_15(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_packet *p = ev->pkt;
   if (p->cmd != G4VAL_CMD_3DSTATE_DEPTH_BUFFER)
      return;
   const uint32_t *db = p->dw;
   const uint32_t type = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE));
   if (type == SURFTYPE_NULL)
      return;
   if (type > SURFTYPE_CUBE) {
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: Surface Type %u is reserved", type);
      return;
   }
   if (!g4val_get_bool(db, F(3DSTATE_DEPTH_BUFFER, TILED)))
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: linear depth buffer (g4vk and crocus "
                    "require Y tiling on Gen4)");
   else if (g4val_get(db, F(3DSTATE_DEPTH_BUFFER, TILE_WALK)) != 1)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: tiled, but not Y-major");
   static const uint8_t cpp_of[8] = { 8, 4, 4, 0, 0, 2, 0, 0 };
   const uint32_t fmt = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, FORMAT));
   if (cpp_of[fmt & 7] == 0)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: Surface Format %u is %s", fmt,
                    fmt == 3 ? "D24_UNORM_X8_UINT (not usable before Ironlake: hangs)"
                             : "reserved");
   const uint64_t pitch = g4val_get(db, F(3DSTATE_DEPTH_BUFFER, PITCH)) + 1;
   const uint64_t width = g4val_get(db, F(3DSTATE_DEPTH_BUFFER, WIDTH)) + 1;
   if (pitch % 128 != 0)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: pitch %" PRIu64 " not a multiple of the "
                    "128-byte Y tile", pitch);
   if (cpp_of[fmt & 7] != 0 && pitch < width * cpp_of[fmt & 7])
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: pitch %" PRIu64 " below width %" PRIu64
                    " x %u bytes", pitch, width, cpp_of[fmt & 7]);
   const uint64_t base = g4val_get_addr(db, F(3DSTATE_DEPTH_BUFFER, BASE));
   if (base % 4096 != 0)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: tiled base 0x%08" PRIx64 " not 4 KiB aligned",
                    base);
   const uint32_t ox = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, COORD_OFFSET_X));
   const uint32_t oy = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, COORD_OFFSET_Y));
   const bool simple = (type == SURFTYPE_1D || type == SURFTYPE_2D) &&
                       g4val_get(db, F(3DSTATE_DEPTH_BUFFER, DEPTH)) == 0 &&
                       g4val_get(db, F(3DSTATE_DEPTH_BUFFER, LOD)) == 0;
   if ((ox & 7) || (oy & 7))
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: Depth Coordinate Offset (0x%x, 0x%x) with "
                    "the 3 LSBs set", ox, oy);
   if ((ox || oy) && !simple)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: Depth Coordinate Offset on a surface that is "
                    "not 1D/2D with Depth 0 and LOD 0");
   if (g4val_get_bool(db, F(3DSTATE_DEPTH_BUFFER, COORD_OFFSET_DISABLE)) && !simple)
      g4val_finding(ctx, G4VAL_RULE_C_15, NULL, G4VAL_NONE,
                    "3DSTATE_DEPTH_BUFFER: Depth Buffer Coordinate Offset Disable on a "
                    "surface that is not 1D/2D with Depth 0 and LOD 0");
}

/* ------------------------------------------------------------------------
 * C-16: depth buffer against the render targets
 * ------------------------------------------------------------------------ */

void
g4val_check_C_16(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_state *s = &ctx->state;
   const struct g4val_draw *d = ev->draw;
   if (!s->depth.valid)
      return;
   const uint32_t *db = s->depth_dw;
   const uint32_t dtype = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE));
   if (dtype == SURFTYPE_NULL)
      return;
   const uint32_t dw = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, WIDTH));
   const uint32_t dh = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, HEIGHT));
   const uint32_t dlod = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, LOD));
   const uint32_t ddepth = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, DEPTH));
   const uint32_t dext = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, RT_VIEW_EXTENT));
   if ((dtype == SURFTYPE_1D || dtype == SURFTYPE_2D) && dext != ddepth)
      g4val_finding(ctx, G4VAL_RULE_C_16, NULL, s->depth.seq,
                    "3DSTATE_DEPTH_BUFFER: Render Target View Extent %u differs from "
                    "Depth %u on a 1D/2D surface", dext, ddepth);
   const bool size_free = (dtype == SURFTYPE_1D || dtype == SURFTYPE_2D) &&
                          ddepth == 0 && dlod == 0;
   for (uint32_t i = 0; i < d->surface_count[G4VAL_BT_PS]; i++) {
      const struct g4val_surface_use *su = &d->surfaces[G4VAL_BT_PS][i];
      if (!su->is_rt || su->null || su->ss.dw == NULL)
         continue;
      const uint32_t *ss = su->ss.dw;
      const uint32_t type = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, SURFACE_TYPE));
      const uint32_t w = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, WIDTH));
      const uint32_t h = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, HEIGHT));
      const uint32_t lod = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD));
      const uint32_t depth = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, DEPTH));
      char diff[160];
      size_t n = 0;
      diff[0] = '\0';
#define DIFF(cond, ...)                                                        \
      do {                                                                     \
         if ((cond) && n < sizeof(diff)) {                                     \
            n += snprintf(diff + n, sizeof(diff) - n, "%s", n ? ", " : "");    \
            if (n < sizeof(diff))                                              \
               n += snprintf(diff + n, sizeof(diff) - n, __VA_ARGS__);         \
         }                                                                     \
      } while (0)
      DIFF(type != dtype, "type %u vs %u", dtype, type);
      DIFF(lod != dlod, "LOD %u vs %u", dlod, lod);
      DIFF(depth != ddepth, "Depth %u vs %u", ddepth, depth);
      DIFF(!size_free && (w != dw || h != dh), "size %ux%u vs %ux%u", dw + 1, dh + 1,
           w + 1, h + 1);
#undef DIFF
      if (n != 0)
         g4val_finding(ctx, G4VAL_RULE_C_16, NULL, s->depth.seq,
                       "depth buffer and render target %u differ: %s", i, diff);
   }
}
