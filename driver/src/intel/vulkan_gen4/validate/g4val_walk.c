/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2.  The batch walker and the Gen4 pipeline state tracker
 * (docs/design/batch-validator.md sections 2.3 and 2.4; the order of
 * events is specified at the top of g4val_priv.h).
 *
 * The walk starts at batch_start of object 0, decodes every header through
 * g4val_spec (genxml lengths, the hand-coded MI_NOOP / MI_BATCH_BUFFER_END
 * / MI_BATCH_BUFFER_START), follows MI_BATCH_BUFFER_START into other exec
 * objects and ends at MI_BATCH_BUFFER_END.  It never reads outside an
 * object: whatever does not decode, runs off an object or jumps back into
 * walked bytes becomes a finding and ends the walk.
 *
 * Every command is applied to a copy of the tracked state first, so that
 * rules see the state before (ctx->state) and after (ctx->next) it.
 */

#include "g4val_priv.h"

#include <inttypes.h>
#include <stdlib.h>

#include "decoder/intel_decoder.h"
#include "util/ralloc.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

/* Far above any g4vk execbuf (a 1 MiB batch BO holds 256 Ki dwords). */
#define G4VAL_WALK_MAX_PACKETS (1u << 22)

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
   s->urb_snapshot_valid = false;
}

/* ------------------------------------------------------------------------
 * Annotation index: sorted (object, offset) keys per annotation table.
 * ------------------------------------------------------------------------ */

struct ann_key {
   uint32_t bo;
   uint32_t index;
   uint64_t offset;
};

struct ann_table {
   uint32_t count;
   struct ann_key *keys;
};

struct g4val_ann_index {
   void *mem;
   struct ann_table allocs, kernels, draws, hostops, packets;
   /* Relocation lists by dword offset, per object, built on first use. */
   uint32_t bo_count;
   struct ann_table *relocs;
   bool *relocs_built;
};

static int
cmp_key(const void *pa, const void *pb)
{
   const struct ann_key *a = pa, *b = pb;
   if (a->bo != b->bo)
      return a->bo < b->bo ? -1 : 1;
   if (a->offset != b->offset)
      return a->offset < b->offset ? -1 : 1;
   if (a->index != b->index)
      return a->index < b->index ? -1 : 1;
   return 0;
}

static bool
table_init(void *mem, struct ann_table *t, uint32_t count)
{
   t->count = 0;
   t->keys = NULL;
   if (count == 0)
      return true;
   t->keys = ralloc_array(mem, struct ann_key, count);
   return t->keys != NULL;
}

static void
table_add(struct ann_table *t, uint32_t bo, uint64_t offset, uint32_t index)
{
   if (bo == G4VAL_NONE)
      return;    /* handle not in this execbuf: nothing can point there */
   t->keys[t->count++] = (struct ann_key) { bo, index, offset };
}

static void
table_sort(struct ann_table *t)
{
   if (t->count > 1)
      qsort(t->keys, t->count, sizeof(*t->keys), cmp_key);
}

/* First key >= (bo, offset). */
static uint32_t
lower_bound(const struct ann_table *t, uint32_t bo, uint64_t offset)
{
   uint32_t lo = 0, hi = t->count;
   while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      const struct ann_key *k = &t->keys[mid];
      if (k->bo < bo || (k->bo == bo && k->offset < offset))
         lo = mid + 1;
      else
         hi = mid;
   }
   return lo;
}

static uint32_t
exact(const struct ann_table *t, uint32_t bo, uint64_t offset)
{
   const uint32_t i = lower_bound(t, bo, offset);
   if (i < t->count && t->keys[i].bo == bo && t->keys[i].offset == offset)
      return t->keys[i].index;
   return G4VAL_NONE;
}

static struct g4val_ann_index *
build_index(void *mem, const struct g4val_capture *cap)
{
   struct g4val_ann_index *x = rzalloc(mem, struct g4val_ann_index);
   if (x == NULL)
      return NULL;
   x->mem = mem;
   x->bo_count = cap->bo_count;
   x->relocs = rzalloc_array(mem, struct ann_table, MAX2(cap->bo_count, 1));
   x->relocs_built = rzalloc_array(mem, bool, MAX2(cap->bo_count, 1));
   if (x->relocs == NULL || x->relocs_built == NULL)
      return NULL;
   const struct g4val_cap_ann *a = cap->ann;
   if (a == NULL)
      return x;
   if (!table_init(mem, &x->allocs, a->alloc_count) ||
       !table_init(mem, &x->kernels, a->kernel_count) ||
       !table_init(mem, &x->draws, a->draw_count) ||
       !table_init(mem, &x->hostops, a->hostop_count) ||
       !table_init(mem, &x->packets, a->packet_count))
      return NULL;
   for (uint32_t i = 0; i < a->alloc_count; i++)
      table_add(&x->allocs, a->allocs[i].bo_index, a->allocs[i].offset, i);
   for (uint32_t i = 0; i < a->kernel_count; i++)
      table_add(&x->kernels, a->kernels[i].bo_index, a->kernels[i].offset, i);
   for (uint32_t i = 0; i < a->draw_count; i++)
      table_add(&x->draws, a->draws[i].bo_index, a->draws[i].offset, i);
   for (uint32_t i = 0; i < a->hostop_count; i++)
      table_add(&x->hostops, a->hostops[i].bo_index, a->hostops[i].offset, i);
   for (uint32_t i = 0; i < a->packet_count; i++)
      table_add(&x->packets, a->packets[i].bo_index, a->packets[i].offset, i);
   table_sort(&x->allocs);
   table_sort(&x->kernels);
   table_sort(&x->draws);
   table_sort(&x->hostops);
   table_sort(&x->packets);
   return x;
}

uint32_t
g4val_ann_alloc_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   if (ctx->ann_index == NULL)
      return G4VAL_NONE;
   const struct ann_table *t = &ctx->ann_index->allocs;
   /* The last allocation that starts at or before @offset. */
   const uint32_t i = lower_bound(t, bo, offset + 1);
   if (i == 0)
      return G4VAL_NONE;
   const struct ann_key *k = &t->keys[i - 1];
   if (k->bo != bo)
      return G4VAL_NONE;
   const struct g4val_cap_ann_alloc *al = &ctx->cap->ann->allocs[k->index];
   if (offset < k->offset + MAX2(al->size, 1))
      return k->index;
   return G4VAL_NONE;
}

bool
g4val_ann_has_allocs(const struct g4val_ctx *ctx, uint32_t bo)
{
   if (ctx->ann_index == NULL)
      return false;
   const struct ann_table *t = &ctx->ann_index->allocs;
   const uint32_t i = lower_bound(t, bo, 0);
   return i < t->count && t->keys[i].bo == bo;
}

uint32_t
g4val_reloc_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   struct g4val_ann_index *x = ctx->ann_index;
   if (x == NULL || bo >= x->bo_count || bo >= ctx->cap->bo_count)
      return G4VAL_NONE;
   const struct g4val_bo *b = &ctx->cap->bos[bo];
   struct ann_table *t = &x->relocs[bo];
   if (!x->relocs_built[bo]) {
      x->relocs_built[bo] = true;
      if (!table_init(x->mem, t, b->reloc_count))
         return G4VAL_NONE;
      for (uint32_t i = 0; i < b->reloc_count; i++)
         table_add(t, bo, b->relocs[i].offset, i);
      table_sort(t);
   }
   /* With several entries for one dword the first in list order is
    * returned; duplicates are K-09's concern.
    */
   return exact(t, bo, offset);
}

uint32_t
g4val_ann_kernel_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   return ctx->ann_index ? exact(&ctx->ann_index->kernels, bo, offset)
                         : G4VAL_NONE;
}

uint32_t
g4val_ann_draw_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   return ctx->ann_index ? exact(&ctx->ann_index->draws, bo, offset)
                         : G4VAL_NONE;
}

uint32_t
g4val_ann_hostop_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   return ctx->ann_index ? exact(&ctx->ann_index->hostops, bo, offset)
                         : G4VAL_NONE;
}

uint32_t
g4val_ann_packet_at(const struct g4val_ctx *ctx, uint32_t bo, uint64_t offset)
{
   return ctx->ann_index ? exact(&ctx->ann_index->packets, bo, offset)
                         : G4VAL_NONE;
}

const struct g4val_packet_info *
g4val_packet_info_get(const struct g4val_ctx *ctx, uint32_t seq)
{
   const uint32_t n = util_dynarray_num_elements(&ctx->packets,
                                                 struct g4val_packet_info);
   if (seq >= n)
      return NULL;
   return util_dynarray_element(&ctx->packets, struct g4val_packet_info, seq);
}

/* ------------------------------------------------------------------------
 * Events and walker findings
 * ------------------------------------------------------------------------ */

void
g4val_emit_event(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (!(ctx->v->opts.flags & G4VAL_OPT_NO_RULES))
      g4val_dispatch(ctx, ev);
   if (ctx->v->observer != NULL)
      ctx->v->observer(ctx, ev, ctx->v->observer_data);
}

static void
emit_simple(struct g4val_ctx *ctx, enum g4val_hook type)
{
   const struct g4val_event ev = { .type = type, .pkt = ctx->pkt };
   g4val_emit_event(ctx, &ev);
}

static void PRINTFLIKE(5, 6)
walk_finding(struct g4val_ctx *ctx, enum g4val_rule_id rule,
             const struct g4val_packet *at, uint32_t conflict_seq,
             const char *fmt, ...)
{
   if ((ctx->v->opts.flags & G4VAL_OPT_NO_RULES) || !ctx->v->rule_enabled[rule])
      return;
   char msg[512];
   va_list args;
   va_start(args, fmt);
   vsnprintf(msg, sizeof(msg), fmt, args);
   va_end(args);
   g4val_finding(ctx, rule, at, conflict_seq, "%s", msg);
}

/* ------------------------------------------------------------------------
 * State tracker
 * ------------------------------------------------------------------------ */

static void
track(struct g4val_tracked *t, const struct g4val_packet *p)
{
   t->valid = true;
   t->seq = p->seq;
   t->site = p->site;
}

static const enum g4val_struct unit_struct[G4VAL_UNIT_COUNT] = {
   [G4VAL_UNIT_VS] = G4VAL_STRUCT_VS_STATE,
   [G4VAL_UNIT_GS] = G4VAL_STRUCT_GS_STATE,
   [G4VAL_UNIT_CLIP] = G4VAL_STRUCT_CLIP_STATE,
   [G4VAL_UNIT_SF] = G4VAL_STRUCT_SF_STATE,
   [G4VAL_UNIT_WM] = G4VAL_STRUCT_WM_STATE,
   [G4VAL_UNIT_CC] = G4VAL_STRUCT_COLOR_CALC_STATE,
};

/* URB fields of VS, GS, CLIP, SF through the unit pointers of @s, read
 * silently (no DEREF: the resolver checks the pointers at each draw).  A
 * unit that is disabled or cannot be read gives zeros.
 */
static void
read_unit_urb(const struct g4val_ctx *ctx, const struct g4val_state *s,
              uint32_t out[4][3])
{
   static const struct {
      uint16_t entries, size, threads;
   } fields[4] = {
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
      uint64_t off;
      const uint32_t bo = g4val_capture_find_addr(ctx->cap, s->unit_addr[u], &off);
      const uint32_t len = ctx->spec->struct_length[unit_struct[u]];
      const uint32_t *dw = bo == G4VAL_NONE ? NULL :
         g4val_capture_ptr(ctx->cap, bo, off, 4ull * len);
      if (dw == NULL)
         continue;
      out[u][0] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].entries]);
      out[u][1] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].size]);
      out[u][2] = (uint32_t)g4val_get(dw, &ctx->spec->field[fields[u].threads]);
   }
}

static bool
is_genxml_group(const struct g4val_packet *p, const char *name)
{
   return p->group != NULL && p->group->name != NULL &&
          strcmp(p->group->name, name) == 0;
}

/* Applies command @p to @s (a copy of ctx->state). */
static void
apply(const struct g4val_ctx *ctx, const struct g4val_packet *p,
      struct g4val_state *s)
{
   const uint32_t *dw = p->dw;

   switch (p->cmd) {
   case G4VAL_CMD_MI_FLUSH:
      s->last_flush_seq = p->seq;
      if (g4val_get_bool(dw, F(MI_FLUSH, STATE_ICACHE_INVALIDATE)))
         s->last_isc_invalidate_seq = p->seq;
      if (!g4val_get_bool(dw, F(MI_FLUSH, RENDER_CACHE_FLUSH_INHIBIT))) {
         s->render_dirty = false;
         s->render_flush_seq = p->seq;
      }
      s->flush_since_engine_switch = true;
      break;

   case G4VAL_CMD_PIPELINE_SELECT:
      track(&s->select, p);
      s->select_value = (uint32_t)g4val_get(dw, F(PIPELINE_SELECT, SELECTION));
      break;

   case G4VAL_CMD_PIPE_CONTROL:
      if (g4val_get_bool(dw, F(PIPE_CONTROL, TEXTURE_CACHE_FLUSH)))
         s->last_tex_invalidate_seq = p->seq;
      if (g4val_get(dw, F(PIPE_CONTROL, POST_SYNC_OP)) != 0)
         s->postsyncs++;
      break;

   case G4VAL_CMD_STATE_SIP:
      track(&s->sip, p);
      break;

   case G4VAL_CMD_STATE_BASE_ADDRESS:
      track(&s->sba, p);
      if (g4val_get_bool(dw, F(STATE_BASE_ADDRESS, GENERAL_MODIFY)))
         s->general_base = g4val_get_addr(dw, F(STATE_BASE_ADDRESS, GENERAL_BASE));
      if (g4val_get_bool(dw, F(STATE_BASE_ADDRESS, SURFACE_MODIFY))) {
         s->surface_base = g4val_get_addr(dw, F(STATE_BASE_ADDRESS, SURFACE_BASE));
         s->surface_bo = g4val_capture_find_addr(ctx->cap, s->surface_base, NULL);
      }
      if (g4val_get_bool(dw, F(STATE_BASE_ADDRESS, INDIRECT_MODIFY)))
         s->indirect_base = g4val_get_addr(dw, F(STATE_BASE_ADDRESS, INDIRECT_BASE));
      if (g4val_get_bool(dw, F(STATE_BASE_ADDRESS, GENERAL_BOUND_MODIFY)))
         s->general_bound = g4val_get_addr(dw, F(STATE_BASE_ADDRESS, GENERAL_BOUND));
      if (g4val_get_bool(dw, F(STATE_BASE_ADDRESS, INDIRECT_BOUND_MODIFY)))
         s->indirect_bound = g4val_get_addr(dw, F(STATE_BASE_ADDRESS, INDIRECT_BOUND));
      break;

   case G4VAL_CMD_URB_FENCE: {
      track(&s->urb_fence, p);
      static const uint16_t fence[6] = {
         G4VAL_F_URB_FENCE_VS_FENCE, G4VAL_F_URB_FENCE_GS_FENCE,
         G4VAL_F_URB_FENCE_CLIP_FENCE, G4VAL_F_URB_FENCE_SF_FENCE,
         G4VAL_F_URB_FENCE_VFE_FENCE, G4VAL_F_URB_FENCE_CS_FENCE,
      };
      static const uint16_t realloc_bit[6] = {
         G4VAL_F_URB_FENCE_VS_REALLOC, G4VAL_F_URB_FENCE_GS_REALLOC,
         G4VAL_F_URB_FENCE_CLIP_REALLOC, G4VAL_F_URB_FENCE_SF_REALLOC,
         G4VAL_F_URB_FENCE_VFE_REALLOC, G4VAL_F_URB_FENCE_CS_REALLOC,
      };
      s->realloc_mask = 0;
      for (unsigned i = 0; i < 6; i++) {
         s->fence[i] = (uint32_t)g4val_get(dw, &ctx->spec->field[fence[i]]);
         if (g4val_get_bool(dw, &ctx->spec->field[realloc_bit[i]]))
            s->realloc_mask |= 1u << i;
      }
      s->urb_stale = false;
      s->curbe_since_fence = G4VAL_NONE;
      s->urb_snapshot_valid = s->pp.valid;
      if (s->pp.valid)
         read_unit_urb(ctx, s, s->urb_snapshot);
      break;
   }

   case G4VAL_CMD_CS_URB_STATE:
      track(&s->cs_urb, p);
      s->cs_entries = (uint32_t)g4val_get(dw, F(CS_URB_STATE, ENTRIES));
      s->cs_alloc_size = (uint32_t)g4val_get(dw, F(CS_URB_STATE, ALLOC_SIZE));
      break;

   case G4VAL_CMD_CONSTANT_BUFFER:
      track(&s->curbe, p);
      s->curbe_valid = g4val_get_bool(dw, F(CONSTANT_BUFFER, VALID));
      s->curbe_addr = g4val_get_addr(dw, F(CONSTANT_BUFFER, ADDRESS));
      s->curbe_length = (uint32_t)g4val_get(dw, F(CONSTANT_BUFFER, LENGTH));
      if (s->urb_fence.valid && s->curbe_since_fence == G4VAL_NONE)
         s->curbe_since_fence = p->seq;
      break;

   case G4VAL_CMD_3DSTATE_AA_LINE_PARAMETERS:
      track(&s->aa_line, p);
      break;
   case G4VAL_CMD_3DSTATE_POLY_STIPPLE_OFFSET:
      track(&s->poly_stipple_offset, p);
      break;
   case G4VAL_CMD_3DSTATE_VF_STATISTICS:
      track(&s->vf_statistics, p);
      break;

   case G4VAL_CMD_3DSTATE_PIPELINED_POINTERS: {
      track(&s->pp, p);
      memcpy(s->pp_dw, dw, sizeof(uint32_t) * MIN2(p->ndw, ARRAY_SIZE(s->pp_dw)));
      s->unit_addr[G4VAL_UNIT_VS] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, VS));
      s->unit_addr[G4VAL_UNIT_GS] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, GS));
      s->unit_addr[G4VAL_UNIT_CLIP] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, CLIP));
      s->unit_addr[G4VAL_UNIT_SF] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, SF));
      s->unit_addr[G4VAL_UNIT_WM] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, WM));
      s->unit_addr[G4VAL_UNIT_CC] = g4val_get_addr(dw, F(3DSTATE_PIPELINED_POINTERS, CC));
      s->gs_enable = g4val_get_bool(dw, F(3DSTATE_PIPELINED_POINTERS, GS_ENABLE));
      s->clip_enable = g4val_get_bool(dw, F(3DSTATE_PIPELINED_POINTERS, CLIP_ENABLE));
      if (s->urb_fence.valid) {
         uint32_t now[4][3];
         read_unit_urb(ctx, s, now);
         if (!s->urb_snapshot_valid) {
            memcpy(s->urb_snapshot, now, sizeof(now));
            s->urb_snapshot_valid = true;
         } else if (memcmp(s->urb_snapshot, now, sizeof(now)) != 0) {
            s->urb_stale = true;
         }
      }
      break;
   }

   case G4VAL_CMD_3DSTATE_BINDING_TABLE_POINTERS:
      track(&s->btp, p);
      s->bt_offset[0] = (uint32_t)g4val_get_addr(dw, F(3DSTATE_BINDING_TABLE_POINTERS, VS));
      s->bt_offset[1] = (uint32_t)g4val_get_addr(dw, F(3DSTATE_BINDING_TABLE_POINTERS, GS));
      s->bt_offset[2] = (uint32_t)g4val_get_addr(dw, F(3DSTATE_BINDING_TABLE_POINTERS, CLIP));
      s->bt_offset[3] = (uint32_t)g4val_get_addr(dw, F(3DSTATE_BINDING_TABLE_POINTERS, SF));
      s->bt_offset[4] = (uint32_t)g4val_get_addr(dw, F(3DSTATE_BINDING_TABLE_POINTERS, PS));
      break;

   case G4VAL_CMD_3DSTATE_CONSTANT_COLOR:
      track(&s->constant_color, p);
      memset(s->constant_color_dw, 0, sizeof(s->constant_color_dw));
      for (uint32_t i = 1; i < p->ndw && i <= 4; i++)
         s->constant_color_dw[i - 1] = dw[i];
      break;

   case G4VAL_CMD_3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP:
      track(&s->depth_offset_clamp, p);
      s->depth_offset_clamp_dw = p->ndw > 1 ? dw[1] : 0;
      break;

   case G4VAL_CMD_3DSTATE_DEPTH_BUFFER:
      track(&s->depth, p);
      memset(s->depth_dw, 0, sizeof(s->depth_dw));
      memcpy(s->depth_dw, dw, sizeof(uint32_t) * MIN2(p->ndw, ARRAY_SIZE(s->depth_dw)));
      break;

   case G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE:
      track(&s->rect, p);
      memset(s->rect_dw, 0, sizeof(s->rect_dw));
      memcpy(s->rect_dw, dw, sizeof(uint32_t) * MIN2(p->ndw, ARRAY_SIZE(s->rect_dw)));
      break;

   case G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS: {
      track(&s->ve, p);
      const uint32_t n = MIN2((p->ndw - 1) / 2, G4VAL_MAX_VE);
      s->ve_count = n;
      memset(s->ve_dw, 0, sizeof(s->ve_dw));
      memcpy(s->ve_dw, dw + 1, sizeof(uint32_t) * 2 * n);
      break;
   }

   case G4VAL_CMD_3DSTATE_VERTEX_BUFFERS: {
      const uint32_t n = (p->ndw - 1) / 4;
      for (uint32_t i = 0; i < n; i++) {
         const uint32_t *e = dw + 1 + 4 * i;
         const uint32_t index = (uint32_t)g4val_get(e, F(VERTEX_BUFFER_STATE, INDEX));
         if (index >= G4VAL_MAX_VB)
            continue;   /* C-08 */
         track(&s->vb[index], p);
         memcpy(s->vb_dw[index], e, sizeof(s->vb_dw[index]));
         s->vb_defined |= 1u << index;
      }
      break;
   }

   case G4VAL_CMD_3DSTATE_INDEX_BUFFER:
      track(&s->ib, p);
      memset(s->ib_dw, 0, sizeof(s->ib_dw));
      memcpy(s->ib_dw, dw, sizeof(uint32_t) * MIN2(p->ndw, ARRAY_SIZE(s->ib_dw)));
      break;

   case G4VAL_CMD_3DPRIMITIVE:
      s->draws++;
      s->last_draw_seq = p->seq;
      s->last_engine = G4VAL_ENGINE_3D;
      s->flush_since_engine_switch = false;
      s->render_dirty = true;
      break;

   case G4VAL_CMD_XY_SRC_COPY_BLT:
   case G4VAL_CMD_XY_COLOR_BLT:
      s->blts++;
      s->last_blt_seq = p->seq;
      s->last_engine = G4VAL_ENGINE_BLT;
      s->flush_since_engine_switch = false;
      s->render_dirty = true;
      break;

   case G4VAL_CMD_UNKNOWN:
      /* Not whitelisted, but state the tracker knows (g4vk does not emit
       * them today).
       */
      if (is_genxml_group(p, "3DSTATE_LINE_STIPPLE"))
         track(&s->line_stipple, p);
      else if (is_genxml_group(p, "3DSTATE_POLY_STIPPLE_PATTERN"))
         track(&s->poly_stipple_pattern, p);
      break;

   default:
      break;
   }

   s->packets++;
   s->prev_cmd = p->cmd;
   if (G4VAL_CMD_TYPE(dw[0]) == 3 && p->cmd != G4VAL_CMD_PIPELINE_SELECT)
      s->last_3d_seq = p->seq;
}

/* ------------------------------------------------------------------------
 * Draws and BLTs
 * ------------------------------------------------------------------------ */

/* Resolves and dispatches a draw; leaves ctx->draw set and a per-draw
 * ralloc context in ctx->draw_mem (end_draw releases both).
 */
static void *
begin_draw(struct g4val_ctx *ctx, const struct g4val_packet *prim, bool skipped)
{
   void *exec_mem = ctx->draw_mem;
   void *mem = ralloc_context(exec_mem);
   if (mem != NULL)
      ctx->draw_mem = mem;
   struct g4val_draw *draw = rzalloc(ctx->draw_mem, struct g4val_draw);
   if (draw == NULL) {
      ctx->draw_mem = exec_mem;
      ralloc_free(mem);
      return NULL;
   }
   draw->ordinal = ctx->state.draws;
   draw->prim = prim;
   draw->skipped = skipped;
   ctx->draw = draw;
   g4val_resolve_draw(ctx, draw);

   struct g4val_event ev = { .type = G4VAL_HOOK_DRAW, .pkt = prim, .draw = draw };
   g4val_emit_event(ctx, &ev);
   for (unsigned bt = 0; bt < G4VAL_BT_COUNT; bt++) {
      for (uint32_t i = 0; i < draw->surface_count[bt]; i++) {
         ev = (struct g4val_event) { .type = G4VAL_HOOK_SURFACE, .pkt = prim,
                                     .draw = draw, .surf = &draw->surfaces[bt][i] };
         g4val_emit_event(ctx, &ev);
      }
   }
   for (unsigned bt = 0; bt < G4VAL_BT_COUNT; bt++) {
      for (uint32_t i = 0; i < draw->sampler_count[bt]; i++) {
         ev = (struct g4val_event) { .type = G4VAL_HOOK_SAMPLER, .pkt = prim,
                                     .draw = draw, .samp = &draw->samplers[bt][i] };
         g4val_emit_event(ctx, &ev);
      }
   }
   return exec_mem;
}

static void
end_draw(struct g4val_ctx *ctx, void *exec_mem)
{
   if (ctx->draw != NULL && ctx->v->record != NULL)
      g4val_record_draw(ctx, ctx->draw);
   ctx->draw = NULL;
   if (exec_mem != NULL && ctx->draw_mem != exec_mem) {
      ralloc_free(ctx->draw_mem);
      ctx->draw_mem = exec_mem;
   }
}

/* ------------------------------------------------------------------------
 * The walk
 * ------------------------------------------------------------------------ */

struct walked {
   uint32_t bo;
   uint64_t start, end;
};

struct walker {
   struct g4val_ctx *ctx;
   struct util_dynarray walked;     /* struct walked */
   uint32_t bo;
   uint64_t off;
   uint64_t seg_start;
   uint32_t chain;
   uint32_t noops;
};

/* A location-only packet for findings where no command could be read. */
static struct g4val_packet
location(const struct walker *w)
{
   const struct g4val_bo *bo = &w->ctx->cap->bos[w->bo];
   return (struct g4val_packet) {
      .seq = G4VAL_NONE,
      .cmd = G4VAL_CMD_UNKNOWN,
      .bo_index = w->bo,
      .offset = (uint32_t)w->off,
      .gtt = bo->gtt + w->off,
      .chain = w->chain,
      .site = G4VAL_NONE,
   };
}

/* Records the walked range of the current object and checks it against
 * the object (K-05: inside `used`).
 */
static void
close_segment(struct walker *w, uint64_t end, uint32_t seq)
{
   struct g4val_ctx *ctx = w->ctx;
   const struct walked r = { w->bo, w->seg_start, end };
   util_dynarray_append(&w->walked, r);
   if (end <= w->seg_start)
      return;
   struct g4val_deref d = {
      .kind = G4VAL_DEREF_BATCH,
      .addr = ctx->cap->bos[w->bo].gtt + w->seg_start,
      .size = (uint32_t)MIN2(end - w->seg_start, UINT32_MAX),
      .align = 8,
      .ptr_bo = G4VAL_NONE,
      .from_seq = seq,
      .unit = G4VAL_NONE,
   };
   g4val_deref(ctx, &d);
}

static bool
already_walked(const struct walker *w, uint32_t bo, uint64_t off)
{
   util_dynarray_foreach(&w->walked, struct walked, r) {
      if (r->bo == bo && off >= r->start && off < r->end)
         return true;
   }
   return false;
}

static bool
all_noops(const uint32_t *dw, uint32_t n)
{
   for (uint32_t i = 0; i < n; i++) {
      if (G4VAL_CMD_TYPE(dw[i]) != 0 || G4VAL_MI_OPCODE(dw[i]) != G4VAL_MI_OPCODE_NOOP)
         return false;
   }
   return true;
}

/* An annotated 3DPRIMITIVE placeholder that is still MI_NOOP at @w->off:
 * resolves a skipped draw over it and returns its length in dwords, or 0.
 */
static uint32_t
placeholder(struct walker *w)
{
   struct g4val_ctx *ctx = w->ctx;
   const uint32_t h = g4val_ann_hostop_at(ctx, w->bo, w->off);
   if (h == G4VAL_NONE)
      return 0;
   const struct g4val_cap_ann_hostop *op = &ctx->cap->ann->hostops[h];
   if (op->kind != G4VAL_HOSTOP_PRIM || op->dwords == 0)
      return 0;
   const uint32_t *dw = g4val_capture_ptr(ctx->cap, w->bo, w->off, 4ull * op->dwords);
   if (dw == NULL || !all_noops(dw, op->dwords))
      return 0;

   const struct g4val_bo *bo = &ctx->cap->bos[w->bo];
   const struct g4val_packet pkt = {
      .seq = G4VAL_NONE,
      .cmd = G4VAL_CMD_MI_NOOP,
      .bo_index = w->bo,
      .offset = (uint32_t)w->off,
      .gtt = bo->gtt + w->off,
      .chain = w->chain,
      .ndw = op->dwords,
      .dw = dw,
      .noops_before = w->noops,
      .site = G4VAL_NONE,
   };
   ctx->pkt = &pkt;
   ctx->next = &ctx->state;
   void *exec_mem = begin_draw(ctx, &pkt, true);
   ctx->next = NULL;
   ctx->state.draws++;
   ctx->state.noops += op->dwords;
   end_draw(ctx, exec_mem);
   ctx->pkt = NULL;
   return op->dwords;
}

/* Ends the walk. */
static void
stop(struct walker *w, enum g4val_walk_end why, uint32_t seq)
{
   w->ctx->walk_end = why;
   if (why != G4VAL_WALK_BBE)
      w->ctx->walk_abort_seq = seq;
}

/* One step at w->off.  Returns false when the walk ended. */
static bool
step(struct walker *w, struct g4val_state *next)
{
   struct g4val_ctx *ctx = w->ctx;
   const struct g4val_capture *cap = ctx->cap;
   const struct g4val_bo *bo = &cap->bos[w->bo];

   if (ctx->state.packets >= G4VAL_WALK_MAX_PACKETS) {
      const struct g4val_packet at = location(w);
      walk_finding(ctx, G4VAL_RULE_O_14, &at, G4VAL_NONE,
                   "more than %u commands: walk stopped (runaway chain)",
                   G4VAL_WALK_MAX_PACKETS);
      stop(w, G4VAL_WALK_RUNAWAY, G4VAL_NONE);
      return false;
   }
   if (w->off + 4 > bo->size) {
      const struct g4val_packet at = location(w);
      walk_finding(ctx, G4VAL_RULE_O_14, &at, G4VAL_NONE,
                   "batch runs off the end of object %u (size 0x%" PRIx64
                   ") without MI_BATCH_BUFFER_END: truncated", w->bo, bo->size);
      stop(w, G4VAL_WALK_TRUNCATED, G4VAL_NONE);
      return false;
   }

   const uint32_t *dw = g4val_capture_ptr(cap, w->bo, w->off, 4);
   const uint32_t avail = (uint32_t)MIN2((bo->size - w->off) / 4, UINT32_MAX);
   struct g4val_decoded d;
   g4val_spec_decode(ctx->spec, dw, avail, &d);

   if (d.cmd == G4VAL_CMD_MI_NOOP) {
      const uint32_t n = cap->ann ? placeholder(w) : 0;
      if (n > 0) {
         w->off += 4ull * n;
         w->noops = 0;
      } else {
         ctx->state.noops++;
         w->noops++;
         w->off += 4;
      }
      return true;
   }

   const bool undecodable = (d.cmd == G4VAL_CMD_UNKNOWN && d.group == NULL) ||
                            d.length == 0;
   if (!undecodable && d.length > avail) {
      const struct g4val_packet at = location(w);
      walk_finding(ctx, G4VAL_RULE_O_14, &at, G4VAL_NONE,
                   "%s of %u dwords at +0x%" PRIx64 " runs past the end of "
                   "object %u (size 0x%" PRIx64 "): truncated",
                   d.name ? d.name : "command", d.length, w->off, w->bo,
                   bo->size);
      stop(w, G4VAL_WALK_TRUNCATED, G4VAL_NONE);
      return false;
   }

   /* A header shorter than its genxml length: the rules and the tracker
    * read the missing dwords as zeros instead of past the command (C-01 is
    * reported below).
    */
   uint32_t padded[32];
   if (!undecodable && d.expected_length > d.length &&
       d.expected_length <= ARRAY_SIZE(padded)) {
      memset(padded, 0, sizeof(padded));
      memcpy(padded, dw, 4ull * d.length);
      dw = padded;
   }

   const uint32_t ann_pkt = g4val_ann_packet_at(ctx, w->bo, w->off);
   const struct g4val_packet pkt = {
      .seq = ctx->state.packets,
      .cmd = undecodable ? G4VAL_CMD_UNKNOWN : d.cmd,
      .group = d.group,
      .bo_index = w->bo,
      .offset = (uint32_t)w->off,
      .gtt = bo->gtt + w->off,
      .chain = w->chain,
      .ndw = undecodable ? 0 : d.length,
      .dw = dw,
      .noops_before = w->noops,
      .site = ann_pkt != G4VAL_NONE ? cap->ann->packets[ann_pkt].site : G4VAL_NONE,
   };
   w->noops = 0;
   const struct g4val_packet_info info = {
      .cmd = pkt.cmd, .bo_index = pkt.bo_index, .offset = pkt.offset,
      .site = pkt.site,
   };
   util_dynarray_append(&ctx->packets, info);
   ctx->pkt = &pkt;

   if (undecodable) {
      *next = ctx->state;
      next->packets++;
      next->prev_cmd = G4VAL_CMD_UNKNOWN;
      ctx->next = next;
      emit_simple(ctx, G4VAL_HOOK_PACKET);
      walk_finding(ctx, G4VAL_RULE_C_01, &pkt, G4VAL_NONE,
                   "header 0x%08x does not decode%s%s: walk stopped", dw[0],
                   d.name ? " as " : "", d.name ? d.name : "");
      ctx->state = *next;
      ctx->next = NULL;
      stop(w, G4VAL_WALK_UNKNOWN_CMD, pkt.seq);
      return false;
   }

   *next = ctx->state;
   apply(ctx, &pkt, next);
   ctx->next = next;
   emit_simple(ctx, G4VAL_HOOK_PACKET);

   if (pkt.cmd == G4VAL_CMD_UNKNOWN) {
      walk_finding(ctx, G4VAL_RULE_C_01, &pkt, G4VAL_NONE,
                   "%s (%u dwords) is not in the g4vk command whitelist",
                   d.name, d.length);
   } else if (d.expected_length != 0 && d.length != d.expected_length) {
      walk_finding(ctx, G4VAL_RULE_C_01, &pkt, G4VAL_NONE,
                   "%s with DWord Length for %u dwords, genxml length %u",
                   d.name, d.length, d.expected_length);
   }

   void *draw_mem = NULL;
   struct g4val_blt blt;
   memset(&blt, 0, sizeof(blt));
   bool is_blt = false;
   switch (pkt.cmd) {
   case G4VAL_CMD_3DPRIMITIVE:
      draw_mem = begin_draw(ctx, &pkt, false);
      break;
   case G4VAL_CMD_XY_SRC_COPY_BLT:
   case G4VAL_CMD_XY_COLOR_BLT: {
      g4val_resolve_blt(ctx, &pkt, &blt);
      const struct g4val_event ev = { .type = G4VAL_HOOK_BLT, .pkt = &pkt, .blt = &blt };
      g4val_emit_event(ctx, &ev);
      is_blt = true;
      break;
   }
   case G4VAL_CMD_PIPE_CONTROL:
      if (g4val_get(dw, F(PIPE_CONTROL, POST_SYNC_OP)) != 0) {
         const struct g4val_field *a = F(PIPE_CONTROL, ADDRESS);
         struct g4val_deref dr = {
            .kind = G4VAL_DEREF_POSTSYNC,
            .flags = G4VAL_DEREF_F_WRITE,
            .addr = g4val_get_addr(dw, a),
            .size = 8,
            .align = 8,
            .ptr_bo = pkt.bo_index,
            .ptr_offset = pkt.offset + 4u * a->dword,
            .from_seq = pkt.seq,
            .unit = G4VAL_NONE,
         };
         g4val_deref(ctx, &dr);
      }
      break;
   default:
      break;
   }

   ctx->state = *next;
   ctx->next = NULL;

   if (pkt.cmd == G4VAL_CMD_3DPRIMITIVE)
      end_draw(ctx, draw_mem);
   if (is_blt && ctx->v->record != NULL)
      g4val_record_blt(ctx, &blt);
   if (pkt.cmd == G4VAL_CMD_PIPE_CONTROL && ctx->v->record != NULL &&
       g4val_get(dw, F(PIPE_CONTROL, POST_SYNC_OP)) != 0)
      g4val_record_postsync(ctx, &pkt);

   const uint64_t end = w->off + 4ull * pkt.ndw;

   if (pkt.cmd == G4VAL_CMD_MI_BATCH_BUFFER_END) {
      close_segment(w, end, pkt.seq);
      ctx->pkt = NULL;
      stop(w, G4VAL_WALK_BBE, pkt.seq);
      return false;
   }

   if (pkt.cmd == G4VAL_CMD_MI_BATCH_BUFFER_START) {
      if (pkt.ndw != 2) {
         walk_finding(ctx, G4VAL_RULE_C_01, &pkt, G4VAL_NONE,
                      "MI_BATCH_BUFFER_START with DWord Length for %u dwords, "
                      "expected 2 (bits 5:0 = 0)", pkt.ndw);
      }
      close_segment(w, end, pkt.seq);
      const uint64_t target = dw[1] & G4VAL_MI_BBS_ADDR_MASK;
      struct g4val_deref dr = {
         .kind = G4VAL_DEREF_BBS_TARGET,
         .addr = target,
         .size = 8,
         .align = 64,
         .ptr_bo = pkt.bo_index,
         .ptr_offset = pkt.offset + 4,
         .from_seq = pkt.seq,
         .unit = G4VAL_NONE,
      };
      g4val_deref(ctx, &dr);
      ctx->pkt = NULL;
      if (dr.ref.bo == G4VAL_NONE) {
         stop(w, G4VAL_WALK_BBS_UNRESOLVED, pkt.seq);
         return false;
      }
      if (already_walked(w, dr.ref.bo, dr.ref.offset)) {
         walk_finding(ctx, G4VAL_RULE_O_14, &pkt, G4VAL_NONE,
                      "MI_BATCH_BUFFER_START to 0x%08" PRIx64 " (object %u + 0x%"
                      PRIx64 ") jumps into commands already walked: chain loop",
                      target, dr.ref.bo, dr.ref.offset);
         stop(w, G4VAL_WALK_LOOP, pkt.seq);
         return false;
      }
      if (cap->bos[dr.ref.bo].map == NULL) {
         walk_finding(ctx, G4VAL_RULE_O_14, &pkt, G4VAL_NONE,
                      "MI_BATCH_BUFFER_START into object %u, whose contents "
                      "the capture does not hold: walk stopped", dr.ref.bo);
         stop(w, G4VAL_WALK_NO_CONTENTS, pkt.seq);
         return false;
      }
      w->bo = dr.ref.bo;
      w->off = dr.ref.offset;
      w->seg_start = w->off;
      w->chain++;
      return true;
   }

   ctx->pkt = NULL;
   w->off = end;
   return true;
}

int
g4val_walk(struct g4val_ctx *ctx)
{
   const struct g4val_capture *cap = ctx->cap;
   if (cap->bo_count == 0 || cap->bos[0].map == NULL ||
       cap->batch_start >= cap->bos[0].size)
      return G4VAL_ERR_FORMAT;

   ctx->walk_complete = false;
   ctx->walk_end = G4VAL_WALK_RUNNING;
   ctx->walk_abort_seq = G4VAL_NONE;
   ctx->next = NULL;
   ctx->pkt = NULL;
   ctx->draw = NULL;
   ctx->ann_index = build_index(ctx->draw_mem, cap);
   if (ctx->ann_index == NULL)
      return G4VAL_ERR_NOMEM;

   struct walker w = {
      .ctx = ctx,
      .bo = 0,
      .off = cap->batch_start,
      .seg_start = cap->batch_start,
   };
   util_dynarray_init(&w.walked, ctx->draw_mem);

   emit_simple(ctx, G4VAL_HOOK_EXEC_BEGIN);

   /* The state after the current command; a heap copy keeps the stack
    * small for the shim's threads.
    */
   struct g4val_state *next = ralloc(ctx->draw_mem, struct g4val_state);
   if (next == NULL)
      return G4VAL_ERR_NOMEM;
   while (step(&w, next))
      ;

   ctx->pkt = NULL;
   ctx->next = NULL;
   ctx->walk_complete = ctx->walk_end == G4VAL_WALK_BBE;
   emit_simple(ctx, G4VAL_HOOK_EXEC_END);
   util_dynarray_fini(&w.walked);
   return G4VAL_OK;
}
