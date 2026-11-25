/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2.  Walker, state tracker and resolver on the golden execbuf and
 * on mutations of its command stream:
 *
 *    golden       walks to MI_BATCH_BUFFER_END with the commands in order,
 *                 the tracked state as packed and the resolved draw and
 *                 BLTs pointing at the objects and allocations the builder
 *                 made (annotated, unannotated, minimal, relocated)
 *    chain        MI_BATCH_BUFFER_START into a second batch object walks
 *                 on; back into walked bytes is O-14 (loop); a target in
 *                 no object is K-03
 *    truncation   no MI_BATCH_BUFFER_END, or a command running off the
 *                 object: O-14
 *    malformed    an undecodable header (C-01, walk stops), a genxml
 *                 command outside the whitelist and a short DWord Length
 *                 (C-01, walk continues)
 *    state BOs    STATE_BASE_ADDRESS switching to a second state object
 *                 mid-batch: clean when every pointer follows, K-06 when
 *                 the unit pointers stay in the old object
 *    placeholder  an annotated 3DPRIMITIVE placeholder left as MI_NOOP
 *                 gives a skipped draw
 *
 * Each case lists the rule ids it expects; any other finding above WARN
 * fails it.
 */

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#include "drm-uapi/i915_drm.h"
#include "util/ralloc.h"

#include "g4t_builder.h"
#include "../g4val_priv.h"

static int failures;
static const struct g4val_spec *spec;

#define CHECK(cond, ...)                                                     \
   do {                                                                      \
      if (!(cond)) {                                                         \
         failures++;                                                         \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
         fprintf(stderr, __VA_ARGS__);                                       \
         fputc('\n', stderr);                                                \
      }                                                                      \
   } while (0)

#define F(group, ident) G4VAL_F(spec, group, ident)

#define NOWHERE 0x7f000000ull

/* ------------------------------------------------------------------------
 * Observer: what the walker reported
 * ------------------------------------------------------------------------ */

#define MAX_CMDS 128
#define MAX_DRAWS 4

struct seen_draw {
   struct g4val_draw d;                 /* pointer members not valid */
   struct g4val_surface_use surf[G4VAL_BT_COUNT][4];
   struct g4val_sampler_use samp[G4VAL_BT_COUNT][4];
};

struct obs {
   unsigned events[G4VAL_HOOK_COUNT];
   enum g4val_cmd cmds[MAX_CMDS];
   uint32_t ncmds;
   uint32_t max_chain;
   uint32_t ndraws;
   struct seen_draw draws[MAX_DRAWS];
   uint32_t prim_seq[MAX_DRAWS];        /* draw->prim->seq */
   uint32_t nblts;
   struct g4val_blt blts[MAX_DRAWS];
   uint32_t derefs_bad;                 /* DEREF with !ref.ok */
   bool next_missing;                   /* PACKET without ctx->next */
   bool pp_before_after;                /* PP: before invalid, after valid */
   struct g4val_state final;
   enum g4val_walk_end end;
   bool complete;
};

static void
observe(struct g4val_ctx *ctx, const struct g4val_event *ev, void *data)
{
   struct obs *o = data;
   o->events[ev->type]++;
   switch (ev->type) {
   case G4VAL_HOOK_PACKET:
      if (o->ncmds < MAX_CMDS)
         o->cmds[o->ncmds++] = ev->pkt->cmd;
      o->max_chain = MAX2(o->max_chain, ev->pkt->chain);
      if (ctx->next == NULL)
         o->next_missing = true;
      else if (ev->pkt->cmd == G4VAL_CMD_3DSTATE_PIPELINED_POINTERS &&
               !ctx->state.pp.valid && ctx->next->pp.valid)
         o->pp_before_after = true;
      break;
   case G4VAL_HOOK_DRAW:
      if (o->ndraws < MAX_DRAWS) {
         struct seen_draw *s = &o->draws[o->ndraws];
         o->prim_seq[o->ndraws] = ev->draw->prim->seq;
         s->d = *ev->draw;
         for (unsigned bt = 0; bt < G4VAL_BT_COUNT; bt++) {
            for (uint32_t i = 0; i < MIN2(ev->draw->surface_count[bt], 4); i++)
               s->surf[bt][i] = ev->draw->surfaces[bt][i];
            for (uint32_t i = 0; i < MIN2(ev->draw->sampler_count[bt], 4); i++)
               s->samp[bt][i] = ev->draw->samplers[bt][i];
         }
      }
      o->ndraws++;
      break;
   case G4VAL_HOOK_BLT:
      if (o->nblts < MAX_DRAWS)
         o->blts[o->nblts] = *ev->blt;
      o->nblts++;
      break;
   case G4VAL_HOOK_DEREF:
      if (!ev->deref->ref.ok)
         o->derefs_bad++;
      break;
   case G4VAL_HOOK_EXEC_END:
      o->final = ctx->state;
      o->end = ctx->walk_end;
      o->complete = ctx->walk_complete;
      break;
   default:
      break;
   }
}

/* Walks @cap in a fresh session; passes when every id of the
 * NULL-terminated list has a finding and no other rule has one above WARN.
 */
static void
expect(const char *name, const struct g4val_capture *cap, struct obs *o, ...)
{
   const char *ids[8];
   unsigned n = 0;
   va_list args;
   va_start(args, o);
   for (const char *id; n < ARRAY_SIZE(ids) && (id = va_arg(args, const char *)) != NULL;)
      ids[n++] = id;
   va_end(args);

   memset(o, 0, sizeof(*o));
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.pci_id = cap->pci_id;
   opts.flags = G4VAL_OPT_QUIET;
   char err[256];
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   if (v == NULL) {
      CHECK(false, "%s: g4val_create: %s", name, err);
      return;
   }
   v->observer = observe;
   v->observer_data = o;
   struct g4val_exec_result res;
   const int ret = g4val_check_execbuf(v, cap, &res);
   CHECK(ret == G4VAL_OK, "%s: g4val_check_execbuf: %s", name,
         g4val_status_string(ret));

   bool fail = false;
   for (unsigned i = 0; i < n; i++) {
      const struct g4val_rule_info *r = g4val_rule_find(ids[i]);
      bool found = false;
      for (uint32_t f = 0; r != NULL && f < g4val_finding_count(v); f++)
         found |= g4val_finding_get(v, f)->rule == r->rule;
      if (!found) {
         fprintf(stderr, "%s: expected %s, not reported\n", name, ids[i]);
         fail = true;
      }
   }
   for (uint32_t f = 0; f < g4val_finding_count(v); f++) {
      const struct g4val_finding *fd = g4val_finding_get(v, f);
      bool expected = false;
      for (unsigned i = 0; i < n; i++) {
         const struct g4val_rule_info *r = g4val_rule_find(ids[i]);
         expected |= r != NULL && r->rule == fd->rule;
      }
      if (!expected && fd->sev != G4VAL_SEV_WARN) {
         fprintf(stderr, "%s: unexpected %s: %s\n", name,
                 g4val_rule_info(fd->rule)->id, fd->message);
         fail = true;
      }
   }
   if (fail)
      g4val_report_text(v, stderr);
   CHECK(!fail, "%s: findings differ", name);
   CHECK(!o->next_missing, "%s: PACKET without ctx->next", name);
   CHECK(res.walk_complete == o->complete, "%s: walk_complete", name);
   g4val_destroy(v);
}

/* ------------------------------------------------------------------------
 * Stream editing
 * ------------------------------------------------------------------------ */

static void
set_addr(uint32_t *dw, const struct g4val_field *f, uint64_t addr)
{
   g4val_set(dw, f, addr >> f->lo);
}

static uint32_t *
batch_at(struct g4val_capture *cap, uint32_t bo, uint32_t offset)
{
   return (uint32_t *)(g4val_capture_map_rw(cap, bo) + offset);
}

static void
add_reloc(struct g4val_capture *cap, uint32_t bo, uint32_t offset,
          uint32_t target, uint32_t delta)
{
   struct g4val_bo *b = &cap->bos[bo];
   struct g4val_reloc *r = ralloc_array(cap, struct g4val_reloc, b->reloc_count + 1);
   memcpy(r, b->relocs, sizeof(*r) * b->reloc_count);
   r[b->reloc_count] = (struct g4val_reloc) {
      .offset = offset, .delta = delta, .target_index = target,
      .presumed_in = cap->bos[target].gtt,
   };
   b->relocs = r;
   b->reloc_count++;
}

static void
write_bbs(struct g4val_capture *cap, uint32_t bo, uint32_t offset,
          uint32_t target_bo, uint64_t target)
{
   uint32_t *dw = batch_at(cap, bo, offset);
   dw[0] = G4VAL_MI_BBS;
   dw[1] = (uint32_t)target;
   /* The jump is written: keep it inside `used` (else K-05). */
   if (cap->bos[bo].used != 0 && cap->bos[bo].used < offset + 8)
      cap->bos[bo].used = offset + 8;
   if (target_bo != G4VAL_NONE)
      add_reloc(cap, bo, offset + 4, target_bo,
                (uint32_t)(target - cap->bos[target_bo].gtt));
}

static uint32_t
bbe_offset(const struct g4t_golden_info *info)
{
   return info->pkt_offset[G4T_PKT_BBE];
}

static struct g4val_capture *
golden(void *mem, struct g4t_golden_info *info, const struct g4t_golden_opts *opts)
{
   struct g4val_capture *cap = g4t_build_golden(mem, opts, info);
   CHECK(cap != NULL, "golden execbuf not built");
   return cap;
}

/* Moves everything from @from in the batch into a new batch object and
 * jumps there with MI_BATCH_BUFFER_START.  The annotation is dropped (its
 * packet offsets no longer hold).  Returns the new object's index.
 */
static uint32_t
split_batch(struct g4val_capture *cap, const struct g4t_golden_info *info,
            uint32_t from)
{
   const uint32_t b0 = info->obj[G4T_OBJ_BATCH];
   const uint64_t size = cap->bos[b0].size;
   const uint32_t b1 = g4val_capture_add_bo(cap, 2000, size, 0x06000000);
   cap->bos[b1].role = G4VAL_ROLE_BATCH;
   uint8_t *src = g4val_capture_map_rw(cap, b0);
   uint8_t *dst = g4val_capture_map_rw(cap, b1);
   memcpy(dst, src + from, size - from);
   memset(src + from, 0, size - from);

   /* Relocations of the moved commands move with them. */
   struct g4val_bo *bo0 = &cap->bos[b0];
   struct g4val_reloc *keep = ralloc_array(cap, struct g4val_reloc, bo0->reloc_count + 1);
   struct g4val_reloc *moved = ralloc_array(cap, struct g4val_reloc, bo0->reloc_count + 1);
   uint32_t nk = 0, nm = 0;
   for (uint32_t i = 0; i < bo0->reloc_count; i++) {
      struct g4val_reloc r = bo0->relocs[i];
      if (r.offset >= from) {
         r.offset -= from;
         moved[nm++] = r;
      } else {
         keep[nk++] = r;
      }
   }
   bo0->relocs = keep;
   bo0->reloc_count = nk;
   cap->bos[b1].relocs = moved;
   cap->bos[b1].reloc_count = nm;
   cap->bos[b0].used = from + 8;
   cap->ann = NULL;

   write_bbs(cap, b0, from, b1, cap->bos[b1].gtt);
   return b1;
}

/* ------------------------------------------------------------------------
 * Cases
 * ------------------------------------------------------------------------ */

static const enum g4val_cmd pkt_cmd[G4T_PKT_COUNT] = {
   [G4T_PKT_FLUSH_INVALIDATE] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_PIPELINE_SELECT] = G4VAL_CMD_PIPELINE_SELECT,
   [G4T_PKT_TEX_INVALIDATE_0] = G4VAL_CMD_PIPE_CONTROL,
   [G4T_PKT_STATE_SIP] = G4VAL_CMD_STATE_SIP,
   [G4T_PKT_AA_LINE] = G4VAL_CMD_3DSTATE_AA_LINE_PARAMETERS,
   [G4T_PKT_POLY_STIPPLE_OFFSET] = G4VAL_CMD_3DSTATE_POLY_STIPPLE_OFFSET,
   [G4T_PKT_VF_STATISTICS] = G4VAL_CMD_3DSTATE_VF_STATISTICS,
   [G4T_PKT_SBA] = G4VAL_CMD_STATE_BASE_ADDRESS,
   [G4T_PKT_TEX_INVALIDATE_1] = G4VAL_CMD_PIPE_CONTROL,
   [G4T_PKT_FLUSH_FB] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_DEPTH_BUFFER] = G4VAL_CMD_3DSTATE_DEPTH_BUFFER,
   [G4T_PKT_DRAWING_RECT] = G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE,
   [G4T_PKT_PIPELINED_POINTERS] = G4VAL_CMD_3DSTATE_PIPELINED_POINTERS,
   [G4T_PKT_BTP] = G4VAL_CMD_3DSTATE_BINDING_TABLE_POINTERS,
   [G4T_PKT_URB_FENCE] = G4VAL_CMD_URB_FENCE,
   [G4T_PKT_CS_URB] = G4VAL_CMD_CS_URB_STATE,
   [G4T_PKT_CONSTANT_BUFFER] = G4VAL_CMD_CONSTANT_BUFFER,
   [G4T_PKT_VERTEX_ELEMENTS] = G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS,
   [G4T_PKT_VERTEX_BUFFERS] = G4VAL_CMD_3DSTATE_VERTEX_BUFFERS,
   [G4T_PKT_INDEX_BUFFER] = G4VAL_CMD_3DSTATE_INDEX_BUFFER,
   [G4T_PKT_PRIMITIVE] = G4VAL_CMD_3DPRIMITIVE,
   [G4T_PKT_FLUSH_DRAW] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_SRC_COPY_BLT] = G4VAL_CMD_XY_SRC_COPY_BLT,
   [G4T_PKT_FLUSH_BLT_0] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_COLOR_BLT] = G4VAL_CMD_XY_COLOR_BLT,
   [G4T_PKT_FLUSH_BLT_1] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_BBE] = G4VAL_CMD_MI_BATCH_BUFFER_END,
};

#define REF_AT(ref, objidx, off)                                             \
   CHECK((ref).ok && (ref).bo == info.obj[objidx] && (ref).offset == (off),   \
         #ref ": object %u + 0x%" PRIx64 " ok %d, expected %u + 0x%x",        \
         (ref).bo, (uint64_t)(ref).offset, (ref).ok, info.obj[objidx],       \
         (unsigned)(off))
#define ST_AT(ref, st) REF_AT(ref, G4T_OBJ_STATE, info.st_offset[st])

static void
case_golden(void *mem)
{
   struct g4t_golden_info info;
   struct g4val_capture *cap = golden(mem, &info, NULL);
   if (cap == NULL)
      return;
   struct obs o;
   expect("golden", cap, &o, NULL);

   CHECK(o.complete && o.end == G4VAL_WALK_BBE, "golden: walk end %d", o.end);
   CHECK(o.pp_before_after, "golden: PACKET of PIPELINED_POINTERS did not see "
         "the state before and after it");
   uint32_t n = 0;
   for (unsigned p = 0; p < G4T_PKT_COUNT; p++) {
      if (info.pkt_offset[p] == G4VAL_NONE)
         continue;
      CHECK(n < o.ncmds && o.cmds[n] == pkt_cmd[p], "golden: command %u is %s, "
            "expected %s", n, n < o.ncmds ? g4val_cmd_name(o.cmds[n]) : "-",
            g4val_cmd_name(pkt_cmd[p]));
      n++;
   }
   CHECK(o.ncmds == n, "golden: %u commands, expected %u", o.ncmds, n);
   CHECK(o.events[G4VAL_HOOK_EXEC_BEGIN] == 1 && o.events[G4VAL_HOOK_EXEC_END] == 1,
         "golden: exec events");
   CHECK(o.ndraws == 1 && o.nblts == 2, "golden: %u draws, %u BLTs", o.ndraws, o.nblts);
   CHECK(o.events[G4VAL_HOOK_SURFACE] == 2 && o.events[G4VAL_HOOK_SAMPLER] == 1,
         "golden: %u surfaces, %u samplers", o.events[G4VAL_HOOK_SURFACE],
         o.events[G4VAL_HOOK_SAMPLER]);
   CHECK(o.derefs_bad == 0, "golden: %u failed dereferences", o.derefs_bad);
   CHECK(o.max_chain == 0, "golden: chain %u", o.max_chain);

   /* Tracked state at the end. */
   const struct g4val_state *s = &o.final;
   CHECK(s->sba.valid && s->surface_bo == info.obj[G4T_OBJ_STATE] &&
         s->surface_base == cap->bos[info.obj[G4T_OBJ_STATE]].gtt &&
         s->general_base == 0 && s->general_bound == 0xfffff000u,
         "golden: bases");
   CHECK(s->select.valid && s->select_value == 0, "golden: PIPELINE_SELECT");
   CHECK(s->last_isc_invalidate_seq == 0, "golden: invalidate seq %u",
         s->last_isc_invalidate_seq);
   CHECK(s->pp.valid && s->clip_enable && !s->gs_enable &&
         s->unit_addr[G4VAL_UNIT_WM] == g4t_st_gtt(cap, &info, G4T_ST_WM),
         "golden: pointers");
   CHECK(s->btp.valid && s->bt_offset[4] == info.st_offset[G4T_ST_BT_PS] &&
         s->bt_offset[0] == 0, "golden: binding table pointers");
   CHECK(s->urb_fence.valid && s->fence[0] == 128 && s->fence[5] == 384 &&
         s->realloc_mask == 0x3f && !s->urb_stale && s->urb_snapshot_valid &&
         s->urb_snapshot[G4VAL_UNIT_VS][0] == 64, "golden: URB");
   CHECK(s->cs_urb.valid && s->cs_entries == 4 && s->cs_alloc_size == 1,
         "golden: CS_URB_STATE");
   CHECK(s->curbe.valid && s->curbe_valid && s->curbe_length == 1 &&
         s->curbe_addr == g4t_st_gtt(cap, &info, G4T_ST_CURBE) &&
         s->curbe_since_fence == s->curbe.seq, "golden: CONSTANT_BUFFER");
   CHECK(s->depth.valid && s->rect.valid && s->ve.valid && s->ve_count == 1 &&
         s->vb_defined == 1 && s->ib.valid, "golden: framebuffer and vertex state");
   CHECK(s->sip.valid && s->aa_line.valid && s->poly_stipple_offset.valid &&
         s->vf_statistics.valid && !s->constant_color.valid, "golden: odds and ends");
   CHECK(s->draws == 1 && s->blts == 2 && s->postsyncs == 0 && !s->render_dirty &&
         s->last_engine == G4VAL_ENGINE_BLT && s->flush_since_engine_switch,
         "golden: counters and caches");
   CHECK(s->packets == n, "golden: %u packets", s->packets);

   /* The resolved draw. */
   const struct g4val_draw *d = &o.draws[0].d;
   CHECK(d->ordinal == 0 && !d->skipped && d->rt_count == 1 && d->ann_draw == 0,
         "golden: draw header");
   CHECK(d->unit_enabled[G4VAL_UNIT_VS] && !d->unit_enabled[G4VAL_UNIT_GS] &&
         d->unit_enabled[G4VAL_UNIT_CLIP], "golden: unit enables");
   ST_AT(d->unit[G4VAL_UNIT_VS], G4T_ST_VS);
   ST_AT(d->unit[G4VAL_UNIT_CLIP], G4T_ST_CLIP);
   ST_AT(d->unit[G4VAL_UNIT_SF], G4T_ST_SF);
   ST_AT(d->unit[G4VAL_UNIT_WM], G4T_ST_WM);
   ST_AT(d->unit[G4VAL_UNIT_CC], G4T_ST_CC);
   CHECK(d->unit[G4VAL_UNIT_GS].bo == G4VAL_NONE, "golden: GS resolved while disabled");
   CHECK(d->unit[G4VAL_UNIT_VS].size == 28 && d->unit[G4VAL_UNIT_CLIP].size == 44,
         "golden: unit sizes");
   REF_AT(d->kernel[G4VAL_UNIT_VS], G4T_OBJ_KERNEL_VS, 0);
   REF_AT(d->kernel[G4VAL_UNIT_CLIP], G4T_OBJ_KERNEL_CLIP, 0);
   REF_AT(d->kernel[G4VAL_UNIT_SF], G4T_OBJ_KERNEL_SF, 0);
   REF_AT(d->kernel[G4VAL_UNIT_WM], G4T_OBJ_KERNEL_WM, 0);
   CHECK(d->kernel[G4VAL_UNIT_WM].size == 256, "golden: annotated kernel size %u",
         d->kernel[G4VAL_UNIT_WM].size);
   CHECK(d->scratch[G4VAL_UNIT_VS].bo == G4VAL_NONE, "golden: scratch");
   ST_AT(d->sf_vp, G4T_ST_SF_VP);
   ST_AT(d->clip_vp, G4T_ST_CLIP_VP);
   ST_AT(d->cc_vp, G4T_ST_CC_VP);
   CHECK(d->sf_vp.size == 32 && d->cc_vp.size == 8, "golden: viewport sizes");
   ST_AT(d->bt[G4VAL_BT_PS], G4T_ST_BT_PS);
   CHECK(d->bt[G4VAL_BT_VS].bo == G4VAL_NONE && d->surface_count[G4VAL_BT_VS] == 0,
         "golden: VS binding table");
   CHECK(d->surface_count[G4VAL_BT_PS] == 2, "golden: %u PS surfaces",
         d->surface_count[G4VAL_BT_PS]);
   const struct g4val_surface_use *su = o.draws[0].surf[G4VAL_BT_PS];
   ST_AT(su[0].ss, G4T_ST_SS_RT);
   REF_AT(su[0].base, G4T_OBJ_RT, 0);
   CHECK(su[0].is_rt && su[0].rt_known && !su[0].null && su[0].base.size == 512 * 64,
         "golden: RT surface (size 0x%x)", su[0].base.size);
   ST_AT(su[1].ss, G4T_ST_SS_TEX);
   REF_AT(su[1].base, G4T_OBJ_TEXTURE, 0);
   CHECK(!su[1].is_rt && su[1].base.size == 64 * 15 + 16, "golden: texture surface "
         "(size 0x%x)", su[1].base.size);
   CHECK(d->sampler_count[G4VAL_BT_PS] == 1 && d->sampler_count[G4VAL_BT_VS] == 0,
         "golden: sampler counts");
   ST_AT(d->sampler_table[G4VAL_BT_PS], G4T_ST_SAMPLER);
   const struct g4val_sampler_use *sa = &o.draws[0].samp[G4VAL_BT_PS][0];
   ST_AT(sa->state, G4T_ST_SAMPLER);
   ST_AT(sa->border, G4T_ST_BORDER);
   CHECK(sa->surface == 1 && sa->border.size == 48, "golden: sampler pairing");
   ST_AT(d->curbe, G4T_ST_CURBE);
   CHECK(d->curbe_units == 2 && d->curbe.size == 128, "golden: CURBE");
   REF_AT(d->depth, G4T_OBJ_DEPTH, 0);
   CHECK(d->ve_count == 1 && d->vb_used == 1, "golden: vertex elements");
   REF_AT(d->vb[0], G4T_OBJ_VB, 0);
   REF_AT(d->ib, G4T_OBJ_IB, 0);
   CHECK(d->ib.size == 6, "golden: index buffer size %u", d->ib.size);

   /* The BLTs. */
   const struct g4val_blt *b = &o.blts[0];
   CHECK(b->cmd == G4VAL_CMD_XY_SRC_COPY_BLT && b->cpp == 4 && b->dst_pitch == 64 &&
         b->x2 == 16 && b->y2 == 16 && !b->dst_tiled, "golden: copy BLT");
   REF_AT(b->dst, G4T_OBJ_BLT_DST, 0);
   REF_AT(b->src, G4T_OBJ_TEXTURE, 0);
   CHECK(b->dst.size == 64 * 15 + 64, "golden: BLT extent %u", b->dst.size);
   b = &o.blts[1];
   CHECK(b->cmd == G4VAL_CMD_XY_COLOR_BLT && b->src.bo == G4VAL_NONE, "golden: colour BLT");
   REF_AT(b->dst, G4T_OBJ_BLT_DST, 0);
}

static void
case_variants(void *mem)
{
   struct g4t_golden_opts opts;
   struct g4t_golden_info info;
   struct obs o;

   g4t_golden_opts_default(&opts);
   opts.annotate = false;
   struct g4val_capture *cap = golden(mem, &info, &opts);
   if (cap != NULL) {
      expect("unannotated", cap, &o, NULL);
      CHECK(o.complete && o.ndraws == 1 && o.derefs_bad == 0, "unannotated: walk");
      CHECK(o.draws[0].d.rt_count == G4VAL_NONE &&
            !o.draws[0].surf[G4VAL_BT_PS][0].rt_known, "unannotated: rt_count");
      CHECK(o.draws[0].d.sampler_count[G4VAL_BT_PS] == 1,
            "unannotated: sampler lower bound");
   }

   g4t_golden_opts_default(&opts);
   opts.depth = opts.texture = opts.indexed = opts.blt = false;
   cap = golden(mem, &info, &opts);
   if (cap != NULL) {
      expect("minimal", cap, &o, NULL);
      CHECK(o.complete && o.ndraws == 1 && o.nblts == 0, "minimal: walk");
      CHECK(o.draws[0].d.depth.bo == G4VAL_NONE && o.draws[0].d.ib.bo == G4VAL_NONE &&
            o.draws[0].d.sampler_count[G4VAL_BT_PS] == 0 &&
            o.draws[0].d.surface_count[G4VAL_BT_PS] == 1, "minimal: draw");
   }

   g4t_golden_opts_default(&opts);
   opts.gtt_base = 0x20000000;
   opts.gtt_stride = 0x00230000;
   opts.state_bias = 4096 + 64;
   cap = golden(mem, &info, &opts);
   if (cap != NULL) {
      expect("relocated", cap, &o, NULL);
      CHECK(o.complete && o.derefs_bad == 0, "relocated: walk");
      ST_AT(o.draws[0].d.unit[G4VAL_UNIT_WM], G4T_ST_WM);
   }
}

static void
case_chain(void *mem)
{
   struct g4t_golden_info info;
   struct obs o;

   /* Into a second batch object at the draw. */
   struct g4val_capture *cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      const uint32_t b1 = split_batch(cap, &info, info.pkt_offset[G4T_PKT_PRIMITIVE]);
      expect("chain", cap, &o, NULL);
      CHECK(o.complete && o.ndraws == 1 && o.nblts == 2 && o.max_chain == 1,
            "chain: walk (draws %u, chain %u, end %d)", o.ndraws, o.max_chain, o.end);
      REF_AT(o.blts[0].dst, G4T_OBJ_BLT_DST, 0);
      (void)b1;
   }

   /* Back from the second object into the first: loop. */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      const uint32_t from = info.pkt_offset[G4T_PKT_PRIMITIVE];
      const uint32_t b1 = split_batch(cap, &info, from);
      write_bbs(cap, b1, bbe_offset(&info) - from, 0, cap->bos[0].gtt);
      expect("chain loop", cap, &o, "O-14", NULL);
      CHECK(!o.complete && o.end == G4VAL_WALK_LOOP, "chain loop: end %d", o.end);
   }

   /* Onto itself. */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      write_bbs(cap, 0, bbe_offset(&info), 0, cap->bos[0].gtt);
      expect("self loop", cap, &o, "O-14", NULL);
      CHECK(o.end == G4VAL_WALK_LOOP, "self loop: end %d", o.end);
   }

   /* To no object. */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      write_bbs(cap, 0, bbe_offset(&info), G4VAL_NONE, NOWHERE);
      expect("chain nowhere", cap, &o, "K-03", NULL);
      CHECK(o.end == G4VAL_WALK_BBS_UNRESOLVED, "chain nowhere: end %d", o.end);
   }
}

static void
case_truncated(void *mem)
{
   struct g4t_golden_info info;
   struct obs o;

   /* No MI_BATCH_BUFFER_END: MI_NOOPs to the end of the object. */
   struct g4val_capture *cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      g4t_nop_pkt(cap, &info, G4T_PKT_BBE);
      expect("truncated", cap, &o, "O-14", NULL);
      CHECK(!o.complete && o.end == G4VAL_WALK_TRUNCATED, "truncated: end %d", o.end);
      CHECK(o.ndraws == 1 && o.nblts == 2, "truncated: work before the end");
   }

   /* A command that runs off the object. */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      const uint32_t size = (uint32_t)cap->bos[0].size;
      const uint32_t prim = g4t_pkt(cap, &info, G4T_PKT_PRIMITIVE)[0];
      g4t_nop_pkt(cap, &info, G4T_PKT_BBE);
      batch_at(cap, 0, size - 8)[0] = prim;
      expect("truncated command", cap, &o, "O-14", NULL);
      CHECK(o.end == G4VAL_WALK_TRUNCATED && o.ndraws == 1,
            "truncated command: end %d, draws %u", o.end, o.ndraws);
   }
}

static void
case_malformed(void *mem)
{
   struct g4t_golden_info info;
   struct obs o;

   /* Command type 7: nothing decodes it. */
   struct g4val_capture *cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      g4t_pkt(cap, &info, G4T_PKT_FLUSH_DRAW)[0] = 0xe0000000u;
      expect("undecodable", cap, &o, "C-01", NULL);
      CHECK(!o.complete && o.end == G4VAL_WALK_UNKNOWN_CMD && o.nblts == 0,
            "undecodable: end %d", o.end);
      CHECK(o.ncmds > 0 && o.cmds[o.ncmds - 1] == G4VAL_CMD_UNKNOWN,
            "undecodable: PACKET with cmd UNKNOWN");
   }

   /* 3DSTATE_LINE_STIPPLE (genxml, not emitted by g4vk) in place of the
    * PIPE_CONTROL after STATE_BASE_ADDRESS: reported, walked over.
    */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      uint32_t *dw = g4t_pkt(cap, &info, G4T_PKT_TEX_INVALIDATE_1);
      dw[0] = (3u << 29) | (3u << 27) | (1u << 24) | (8u << 16) | 1u;
      dw[1] = 0xffff;
      dw[2] = 0;
      dw[3] = 0;
      expect("not whitelisted", cap, &o, "C-01", NULL);
      CHECK(o.complete && o.ndraws == 1 && o.final.line_stipple.valid,
            "not whitelisted: walk on (end %d)", o.end);
   }

   /* DRAWING_RECTANGLE with a DWord Length for 3 dwords: the fourth is
    * walked as MI_NOOP.
    */
   cap = golden(mem, &info, NULL);
   if (cap != NULL) {
      uint32_t *dw = g4t_pkt(cap, &info, G4T_PKT_DRAWING_RECT);
      dw[0] = (dw[0] & ~0xffu) | 1u;
      dw[3] = 0;
      expect("short length", cap, &o, "C-01", NULL);
      CHECK(o.complete && o.ndraws == 1 && o.final.rect.valid,
            "short length: walk on (end %d)", o.end);
   }
}

/* Appends the dwords of golden packet @p at *@at in the batch, with the
 * relocations of its pointer dwords (K-04; build_switch re-targets them
 * with g4t_sync_relocs once the addresses are edited).
 */
static uint32_t *
append(struct g4val_capture *cap, const struct g4t_golden_info *info,
       enum g4t_pkt p, uint32_t *at)
{
   uint32_t *src = g4t_pkt(cap, info, p);
   uint32_t *dst = batch_at(cap, 0, *at);
   memcpy(dst, src, 4 * info->pkt_dwords[p]);
   const uint32_t from = info->pkt_offset[p], to = *at;
   const uint32_t n = cap->bos[0].reloc_count;
   for (uint32_t r = 0; r < n; r++) {
      const struct g4val_reloc e = cap->bos[0].relocs[r];
      if (e.offset >= from && e.offset < from + 4 * info->pkt_dwords[p])
         add_reloc(cap, 0, to + (e.offset - from), e.target_index, e.delta);
   }
   *at += 4 * info->pkt_dwords[p];
   return dst;
}

/* A second state object with the same contents as the first, its internal
 * pointers relocated to itself, and a second draw after a
 * STATE_BASE_ADDRESS that switches to it.  With @follow the pointers
 * (PIPELINED_POINTERS, CONSTANT_BUFFER) are re-sent into the new object,
 * as the driver does after a switch; without, they stay in the old one.
 */
static struct g4val_capture *
build_switch(void *mem, struct g4t_golden_info *info, bool follow, uint32_t *s2_out)
{
   struct g4t_golden_opts opts;
   g4t_golden_opts_default(&opts);
   opts.blt = false;
   struct g4val_capture *cap = golden(mem, info, &opts);
   if (cap == NULL)
      return NULL;
   const uint32_t s1 = info->obj[G4T_OBJ_STATE];
   const uint64_t size = cap->bos[s1].size;
   const uint64_t gtt2 = 0x07000000;
   const uint32_t s2 = g4val_capture_add_bo(cap, 3000, size, gtt2);
   *s2_out = s2;
   cap->bos[s2].role = G4VAL_ROLE_STATE;
   const uint64_t delta = gtt2 - cap->bos[s1].gtt;
   g4val_capture_set_contents(cap, s2, cap->bos[s1].map, size);
   uint8_t *m2 = g4val_capture_map_rw(cap, s2);
   for (uint32_t r = 0; r < cap->bos[s1].reloc_count; r++) {
      const struct g4val_reloc *e = &cap->bos[s1].relocs[r];
      uint32_t v;
      memcpy(&v, m2 + e->offset, 4);
      if (e->target_index == s1) {
         v += (uint32_t)delta;
         memcpy(m2 + e->offset, &v, 4);
         add_reloc(cap, s2, e->offset, s2, e->delta);
      } else {
         add_reloc(cap, s2, e->offset, e->target_index, e->delta);
      }
   }

   uint32_t at = bbe_offset(info);
   uint32_t *sba = append(cap, info, G4T_PKT_SBA, &at);
   set_addr(sba, F(STATE_BASE_ADDRESS, SURFACE_BASE), gtt2);
   if (follow) {
      uint32_t *pp = append(cap, info, G4T_PKT_PIPELINED_POINTERS, &at);
      static const uint16_t fields[] = {
         G4VAL_F_3DSTATE_PIPELINED_POINTERS_VS, G4VAL_F_3DSTATE_PIPELINED_POINTERS_GS,
         G4VAL_F_3DSTATE_PIPELINED_POINTERS_CLIP, G4VAL_F_3DSTATE_PIPELINED_POINTERS_SF,
         G4VAL_F_3DSTATE_PIPELINED_POINTERS_WM, G4VAL_F_3DSTATE_PIPELINED_POINTERS_CC,
      };
      for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
         const struct g4val_field *f = &spec->field[fields[i]];
         set_addr(pp, f, g4val_get_addr(pp, f) + delta);
      }
   }
   append(cap, info, G4T_PKT_BTP, &at);
   if (follow) {
      uint32_t *cb = append(cap, info, G4T_PKT_CONSTANT_BUFFER, &at);
      set_addr(cb, F(CONSTANT_BUFFER, ADDRESS),
               g4val_get_addr(cb, F(CONSTANT_BUFFER, ADDRESS)) + delta);
   }
   append(cap, info, G4T_PKT_PRIMITIVE, &at);
   append(cap, info, G4T_PKT_FLUSH_DRAW, &at);
   batch_at(cap, 0, at)[0] = G4VAL_MI_BBE;
   at += 4;
   if (at % 8)
      at += 4;
   cap->bos[0].used = at;
   cap->batch_len = at;
   g4t_sync_relocs(cap);
   return cap;
}

static void
case_state_switch(void *mem)
{
   struct g4t_golden_info info;
   struct obs o;
   uint32_t s2;

   struct g4val_capture *cap = build_switch(mem, &info, true, &s2);
   if (cap != NULL) {
      expect("state switch", cap, &o, NULL);
      CHECK(o.complete && o.ndraws == 2, "state switch: walk (%u draws)", o.ndraws);
      CHECK(o.draws[1].d.unit[G4VAL_UNIT_WM].bo == s2 &&
            o.draws[1].d.bt[G4VAL_BT_PS].bo == s2 &&
            o.draws[1].d.curbe.bo == s2 && o.final.surface_bo == s2,
            "state switch: second draw resolves in the new state object");
      ST_AT(o.draws[0].d.unit[G4VAL_UNIT_WM], G4T_ST_WM);
   }

   cap = build_switch(mem, &info, false, &s2);
   if (cap != NULL) {
      /* The pointers that stay in the old object were also not re-sent
       * after the base changed (O-03).
       */
      expect("stale pointers after switch", cap, &o, "K-06", "O-03", NULL);
      CHECK(o.complete && o.ndraws == 2, "stale pointers: walk");
   }
}

static void
case_placeholder(void *mem)
{
   struct g4t_golden_info info;
   struct obs o;
   struct g4val_capture *cap = golden(mem, &info, NULL);
   if (cap == NULL)
      return;
   g4t_nop_pkt(cap, &info, G4T_PKT_PRIMITIVE);
   struct g4val_cap_ann *ann = (struct g4val_cap_ann *)cap->ann;
   struct g4val_cap_ann_hostop *op = rzalloc(cap, struct g4val_cap_ann_hostop);
   op->bo_index = 0;
   op->offset = info.pkt_offset[G4T_PKT_PRIMITIVE];
   op->dwords = info.pkt_dwords[G4T_PKT_PRIMITIVE];
   op->kind = G4VAL_HOSTOP_PRIM;
   ann->hostops = op;
   ann->hostop_count = 1;
   expect("placeholder", cap, &o, NULL);
   CHECK(o.complete && o.ndraws == 1 && o.draws[0].d.skipped &&
         o.prim_seq[0] == G4VAL_NONE, "placeholder: skipped draw");
   REF_AT(o.draws[0].d.ib, G4T_OBJ_IB, 0);
   CHECK(o.final.draws == 1 && o.final.last_draw_seq == G4VAL_NONE,
         "placeholder: counters");
}

int
main(void)
{
   char err[256] = "";
   struct g4val_spec *sp = g4val_spec_load(0x2a42, err, sizeof(err));
   if (sp == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return 1;
   }
   spec = sp;
   void *mem = ralloc_context(NULL);

   case_golden(mem);
   case_variants(mem);
   case_chain(mem);
   case_truncated(mem);
   case_malformed(mem);
   case_state_switch(mem);
   case_placeholder(mem);

   ralloc_free(mem);
   g4val_spec_destroy(sp);
   if (failures == 0)
      printf("g4val walk: all checks passed\n");
   return failures != 0;
}
