/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Mutations for the rules O-*, C-* and K-* (except K-03,
 * K-05, K-06): one g4t_mutate_<ident>() per P3 line of rule_tests.def.
 * Each changes the golden execbuf in one way that breaks exactly the
 * named rule (m->also[] lists a second rule where the construct
 * necessarily breaks two).  rules_main.c re-synchronises the relocation
 * entries with the mutated dwords unless m->raw_relocs.
 *
 * Helpers: relayout() rebuilds the batch from a list of packet slots
 * (golden packets moved, repeated or replaced, new packets), carrying the
 * relocations, the packet annotation and the draw annotation along;
 * state_append() copies a state allocation to the end of the state object.
 */

#include <string.h>

#include "drm-uapi/i915_drm.h"
#include "util/macros.h"
#include "util/ralloc.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

#include "rules_p3.h"

#define F(group, ident) G4VAL_F(m->spec, group, ident)
#define NONE G4VAL_NONE

static void
set_addr(uint32_t *dw, const struct g4val_field *f, uint64_t addr)
{
   g4val_set(dw, f, addr >> f->lo);
}

static uint32_t
obj(const struct g4t_mutation *m, enum g4t_obj o)
{
   return m->info.obj[o];
}

static uint64_t
obj_gtt(const struct g4t_mutation *m, enum g4t_obj o)
{
   return m->cap->bos[m->info.obj[o]].gtt;
}

/* Writable annotation (the capture's is const; its storage is the
 * capture's own).
 */
static struct g4val_cap_ann *
ann_rw(struct g4val_capture *cap)
{
   return (struct g4val_cap_ann *)cap->ann;
}

static void
add_reloc(struct g4val_capture *cap, uint32_t bo, uint32_t offset,
          uint32_t target, uint32_t delta)
{
   struct g4val_bo *b = &cap->bos[bo];
   struct g4val_reloc *r = ralloc_array(cap, struct g4val_reloc, b->reloc_count + 1);
   if (r == NULL)
      return;
   memcpy(r, b->relocs, sizeof(*r) * b->reloc_count);
   r[b->reloc_count] = (struct g4val_reloc) {
      .offset = offset, .delta = delta, .target_index = target,
      .presumed_in = cap->bos[target].offset_in,
   };
   b->relocs = r;
   b->reloc_count++;
}

/* Writable relocation entry of object @bo at byte @offset, or NULL. */
static struct g4val_reloc *
reloc_rw(struct g4val_capture *cap, uint32_t bo, uint32_t offset)
{
   struct g4val_bo *b = &cap->bos[bo];
   struct g4val_reloc *r = ralloc_array(cap, struct g4val_reloc, MAX2(b->reloc_count, 1));
   if (r == NULL)
      return NULL;
   memcpy(r, b->relocs, sizeof(*r) * b->reloc_count);
   b->relocs = r;
   for (uint32_t i = 0; i < b->reloc_count; i++) {
      if (r[i].offset == offset)
         return &r[i];
   }
   return NULL;
}

/* ------------------------------------------------------------------------
 * Batch relayout
 * ------------------------------------------------------------------------ */

struct slot {
   uint32_t src;           /* byte offset in the batch before the relayout,
                            * NONE for a new packet */
   uint32_t ndw;
   const uint32_t *dw;     /* contents; NULL: the source packet's */
   uint32_t reloc_dw;      /* an extra relocation at this dword, or NONE */
   uint32_t reloc_target;
};

static struct slot
pkt_slot(const struct g4t_mutation *m, enum g4t_pkt p)
{
   return (struct slot) {
      .src = m->info.pkt_offset[p], .ndw = m->info.pkt_dwords[p],
      .reloc_dw = NONE,
   };
}

/* The golden packets in stream order; returns their number. */
static uint32_t
golden_slots(const struct g4t_mutation *m, struct slot *slots)
{
   uint32_t n = 0;
   for (unsigned p = 0; p < G4T_PKT_COUNT; p++) {
      if (m->info.pkt_offset[p] != NONE)
         slots[n++] = pkt_slot(m, (enum g4t_pkt)p);
   }
   return n;
}

/* Inserts @s before slot @at. */
static void
insert_slot(struct slot *slots, uint32_t *n, uint32_t at, struct slot s)
{
   /* Every caller's array holds G4T_PKT_COUNT + 4 slots.  (A loop, not
    * memmove: GCC's -Warray-bounds cannot bound memmove's length here.)
    */
   if (at > *n || *n >= G4T_PKT_COUNT + 4)
      return;
   for (uint32_t i = *n; i > at; i--)
      slots[i] = slots[i - 1];
   slots[at] = s;
   (*n)++;
}

/* Removes slot @at and returns it (a loop, as in insert_slot). */
static struct slot
remove_slot(struct slot *slots, uint32_t *n, uint32_t at)
{
   const struct slot s = slots[at];
   for (uint32_t i = at; i + 1 < *n && i + 1 < G4T_PKT_COUNT + 4; i++)
      slots[i] = slots[i + 1];
   (*n)--;
   return s;
}

/* Index of the slot holding golden packet @p. */
static uint32_t
find_slot(const struct g4t_mutation *m, const struct slot *slots, uint32_t n,
          enum g4t_pkt p)
{
   for (uint32_t i = 0; i < n; i++) {
      if (slots[i].src == m->info.pkt_offset[p] && slots[i].dw == NULL)
         return i;
   }
   return n;
}

/* Rebuilds the batch object from @slots.  A URB_FENCE is kept inside one
 * 64-byte line (MI_NOOP padding before it), or placed across one when
 * @cross.  The batch ends padded to 8 bytes.  Relocations of a slot's
 * source move with it, the annotation follows (one packet per slot, the
 * draw at the new 3DPRIMITIVE), info.pkt_offset[] names the first copy of
 * each golden packet.  Returns the new byte offset of each slot.
 */
static uint32_t *
relayout(struct g4t_mutation *m, const struct slot *slots, uint32_t n, bool cross)
{
   struct g4val_capture *cap = m->cap;
   const uint32_t b = obj(m, G4T_OBJ_BATCH);
   struct g4val_bo *bo = &cap->bos[b];
   const uint32_t size = (uint32_t)bo->size;
   uint8_t *map = g4val_capture_map_rw(cap, b);
   uint8_t *old = ralloc_size(m->mem_ctx, size);
   uint32_t *outs = ralloc_array(m->mem_ctx, uint32_t, MAX2(n, 1));
   struct g4val_reloc *rel =
      ralloc_array(cap, struct g4val_reloc, 2 * bo->reloc_count + n + 1);
   struct g4val_cap_ann *ann = ann_rw(cap);
   struct g4val_cap_ann_packet *pk =
      ann ? ralloc_array(cap, struct g4val_cap_ann_packet, n + 1) : NULL;
   if (map == NULL || old == NULL || outs == NULL || rel == NULL || (ann && pk == NULL))
      return NULL;
   memcpy(old, map, size);
   memset(map, 0, size);

   uint32_t nrel = 0, npk = 0, at = 0;
   uint32_t first[G4T_PKT_COUNT];
   for (unsigned p = 0; p < G4T_PKT_COUNT; p++)
      first[p] = NONE;
   for (uint32_t i = 0; i < n; i++) {
      const struct slot *s = &slots[i];
      const uint32_t *src = s->dw ? s->dw : (const uint32_t *)(old + s->src);
      struct g4val_decoded d;
      g4val_spec_decode(m->spec, src, s->ndw, &d);
      if (d.cmd == G4VAL_CMD_URB_FENCE) {
         if (cross) {
            while (at % 64 != 56)
               at += 4;
         } else if (at % 64 + 4 * s->ndw > 64) {
            at = (at + 63) / 64 * 64;
         }
      }
      if (at + 4 * s->ndw + 8 > size)
         return NULL;
      memcpy(map + at, src, 4 * s->ndw);
      outs[i] = at;
      for (uint32_t r = 0; s->src != NONE && r < bo->reloc_count; r++) {
         const struct g4val_reloc *e = &bo->relocs[r];
         if (e->offset >= s->src && e->offset < s->src + 4 * s->ndw) {
            rel[nrel] = *e;
            rel[nrel].offset = at + (e->offset - s->src);
            nrel++;
         }
      }
      if (s->reloc_dw != NONE) {
         rel[nrel++] = (struct g4val_reloc) {
            .offset = at + 4 * s->reloc_dw,
            .delta = src[s->reloc_dw] - (uint32_t)cap->bos[s->reloc_target].gtt,
            .target_index = s->reloc_target,
            .presumed_in = cap->bos[s->reloc_target].offset_in,
         };
      }
      if (pk != NULL) {
         uint32_t site = NONE;
         for (uint32_t a = 0; s->src != NONE && a < ann->packet_count; a++) {
            if (ann->packets[a].bo_index == b && ann->packets[a].offset == s->src)
               site = ann->packets[a].site;
         }
         pk[npk++] = (struct g4val_cap_ann_packet) {
            .bo_index = b, .offset = at, .dwords = s->ndw, .site = site,
         };
      }
      for (unsigned p = 0; p < G4T_PKT_COUNT; p++) {
         if (first[p] == NONE && s->dw == NULL && s->src != NONE &&
             m->info.pkt_offset[p] == s->src)
            first[p] = at;
      }
      at += 4 * s->ndw;
   }
   if (at % 8)
      at += 4;

   if (ann != NULL) {
      struct g4val_cap_ann_draw *draws =
         ralloc_array(cap, struct g4val_cap_ann_draw, MAX2(ann->draw_count, 1));
      if (draws == NULL)
         return NULL;
      memcpy(draws, ann->draws, sizeof(*draws) * ann->draw_count);
      for (uint32_t i = 0; i < ann->draw_count; i++) {
         for (uint32_t s = 0; s < n; s++) {
            if (draws[i].bo_index == b && slots[s].src == draws[i].offset &&
                slots[s].dw == NULL) {
               draws[i].offset = outs[s];
               break;
            }
         }
      }
      ann->draws = draws;
      ann->packets = pk;
      ann->packet_count = npk;
   }
   bo->relocs = rel;
   bo->reloc_count = nrel;
   if (bo->flags & G4VAL_BO_USED_ANNOTATED)
      bo->used = at;
   cap->batch_len = at;
   for (unsigned p = 0; p < G4T_PKT_COUNT; p++)
      m->info.pkt_offset[p] = first[p];
   m->info.batch_used = at;
   return outs;
}

/* A copy of the dwords of golden packet @p (for an edited new slot). */
static uint32_t *
pkt_copy(struct g4t_mutation *m, enum g4t_pkt p)
{
   uint32_t *dw = ralloc_array(m->mem_ctx, uint32_t, MAX2(m->info.pkt_dwords[p], 1));
   if (dw != NULL)
      memcpy(dw, g4t_pkt(m->cap, &m->info, p), 4 * m->info.pkt_dwords[p]);
   return dw;
}

/* A slot with edited contents that keeps the relocations of packet @p. */
static struct slot
edited_slot(const struct g4t_mutation *m, enum g4t_pkt p, const uint32_t *dw)
{
   struct slot s = pkt_slot(m, p);
   s.dw = dw;
   return s;
}

/* relayout() places a slot with dw != NULL but src set like a new copy of
 * the source; find_slot() skips it.
 */

/* ------------------------------------------------------------------------
 * State object
 * ------------------------------------------------------------------------ */

/* Copies allocation @st to the end of the state object (64-byte aligned)
 * with its relocations and an annotation; returns the new byte offset.
 */
static uint32_t
state_append(struct g4t_mutation *m, enum g4t_st st)
{
   struct g4val_capture *cap = m->cap;
   const uint32_t s = obj(m, G4T_OBJ_STATE);
   uint32_t end = 0;
   for (unsigned i = 0; i < G4T_ST_COUNT; i++) {
      if (m->info.st_offset[i] != NONE)
         end = MAX2(end, m->info.st_offset[i] + m->info.st_size[i]);
   }
   const uint32_t off = (end + 63) / 64 * 64;
   const uint32_t from = m->info.st_offset[st], size = m->info.st_size[st];
   uint8_t *map = g4val_capture_map_rw(cap, s);
   memcpy(map + off, map + from, size);
   const uint32_t nrel = cap->bos[s].reloc_count;
   for (uint32_t r = 0; r < nrel; r++) {
      const struct g4val_reloc e = cap->bos[s].relocs[r];
      if (e.offset >= from && e.offset < from + size)
         add_reloc(cap, s, off + (e.offset - from), e.target_index, e.delta);
   }
   struct g4val_cap_ann *ann = ann_rw(cap);
   if (ann != NULL) {
      struct g4val_cap_ann_alloc *a =
         ralloc_array(cap, struct g4val_cap_ann_alloc, ann->alloc_count + 1);
      memcpy(a, ann->allocs, sizeof(*a) * ann->alloc_count);
      a[ann->alloc_count] = (struct g4val_cap_ann_alloc) {
         .bo_index = s, .offset = off, .size = size, .align = 64, .site = NONE,
      };
      ann->allocs = a;
      ann->alloc_count++;
   }
   if (cap->bos[s].flags & G4VAL_BO_USED_ANNOTATED)
      cap->bos[s].used = MAX2(cap->bos[s].used, off + size);
   return off;
}

/* ------------------------------------------------------------------------
 * Valid variants (rules_p3.h)
 * ------------------------------------------------------------------------ */

void
g4t_p3_hash_allocs(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   struct g4val_cap_ann *ann = ann_rw(cap);
   if (ann == NULL || ann->alloc_count == 0)
      return;
   struct g4val_cap_ann_alloc *a =
      ralloc_array(cap, struct g4val_cap_ann_alloc, ann->alloc_count);
   memcpy(a, ann->allocs, sizeof(*a) * ann->alloc_count);
   for (uint32_t i = 0; i < ann->alloc_count; i++) {
      const void *p = g4val_capture_ptr(cap, a[i].bo_index, a[i].offset, a[i].size);
      if (p != NULL && a[i].size != 0)
         a[i].hash = XXH64(p, a[i].size, 0);
   }
   ann->allocs = a;
}

uint32_t *
g4t_p3_chain(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   const uint32_t b1 = g4val_capture_add_bo(cap, 900, 4096, 0x05f00000);
   if (b1 == NONE)
      return NULL;
   if (cap->ann != NULL)
      cap->bos[b1].role = G4VAL_ROLE_BATCH;
   uint32_t *m1 = (uint32_t *)g4val_capture_map_rw(cap, b1);
   m1[0] = G4VAL_MI_BBE;
   uint32_t *bbs = ralloc_array(m->mem_ctx, uint32_t, 2);
   bbs[0] = G4VAL_MI_BBS;
   bbs[1] = (uint32_t)cap->bos[b1].gtt;

   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   const uint32_t i = find_slot(m, slots, n, G4T_PKT_BBE);
   slots[i] = (struct slot) {
      .src = NONE, .ndw = 2, .dw = bbs, .reloc_dw = 1, .reloc_target = b1,
   };
   const uint32_t *outs = relayout(m, slots, n, false);
   if (outs == NULL)
      return NULL;
   return (uint32_t *)(g4val_capture_map_rw(cap, obj(m, G4T_OBJ_BATCH)) + outs[i]);
}

void
g4t_p3_relayout_golden(struct g4t_mutation *m, bool cross)
{
   struct slot slots[G4T_PKT_COUNT + 4];
   const uint32_t n = golden_slots(m, slots);
   relayout(m, slots, n, cross);
}

/* ------------------------------------------------------------------------
 * O: ordering
 * ------------------------------------------------------------------------ */

/* O-01: no PIPELINE_SELECT, so every 3D command runs unselected. */
void
g4t_mutate_o01_3d_before_select(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_PIPELINE_SELECT);
}

/* O-02: no MI_FLUSH in front of PIPELINE_SELECT (it was the first
 * command); the missing invalidate is also O-11, a warning.
 */
void
g4t_mutate_o02_select_without_flush(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_FLUSH_INVALIDATE);
}

/* O-03: a second STATE_BASE_ADDRESS that moves the Indirect Object Base,
 * after the pointers and before the draw.
 */
void
g4t_mutate_o03_sba_change_without_pointers(struct g4t_mutation *m)
{
   uint32_t *sba = pkt_copy(m, G4T_PKT_SBA);
   set_addr(sba, F(STATE_BASE_ADDRESS, INDIRECT_BASE), 0x1000);
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_BTP) + 1,
               edited_slot(m, G4T_PKT_SBA, sba));
   relayout(m, slots, n, false);
}

/* O-04: a second URB_FENCE (CS reallocated) after CONSTANT_BUFFER. */
void
g4t_mutate_o04_fence_after_constant_buffer(struct g4t_mutation *m)
{
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_CONSTANT_BUFFER) + 1,
               edited_slot(m, G4T_PKT_URB_FENCE, pkt_copy(m, G4T_PKT_URB_FENCE)));
   relayout(m, slots, n, false);
}

/* O-05: after the URB_FENCE a second PIPELINED_POINTERS names a VS_STATE
 * copy with 32 URB entries instead of 64; the draw follows without a
 * fence.
 */
void
g4t_mutate_o05_urb_change_without_fence(struct g4t_mutation *m)
{
   const uint32_t vs = state_append(m, G4T_ST_VS);
   uint32_t *st = (uint32_t *)(g4val_capture_map_rw(m->cap, obj(m, G4T_OBJ_STATE)) + vs);
   g4val_set(st, F(VS_STATE, URB_ENTRIES), 32);
   uint32_t *pp = pkt_copy(m, G4T_PKT_PIPELINED_POINTERS);
   set_addr(pp, F(3DSTATE_PIPELINED_POINTERS, VS), obj_gtt(m, G4T_OBJ_STATE) + vs);
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_CONSTANT_BUFFER) + 1,
               edited_slot(m, G4T_PKT_PIPELINED_POINTERS, pp));
   relayout(m, slots, n, false);
}

/* O-06: CS_URB_STATE moved after CONSTANT_BUFFER. */
void
g4t_mutate_o06_constant_buffer_before_cs_urb(struct g4t_mutation *m)
{
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   const struct slot s = remove_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_CS_URB));
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_CONSTANT_BUFFER) + 1, s);
   relayout(m, slots, n, false);
}

/* O-07: no CONSTANT_BUFFER at all. */
void
g4t_mutate_o07_no_constant_buffer(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_CONSTANT_BUFFER);
}

/* O-08: no 3DSTATE_DRAWING_RECTANGLE. */
void
g4t_mutate_o08_no_drawing_rectangle(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_DRAWING_RECT);
}

/* O-09: no STATE_SIP. */
void
g4t_mutate_o09_no_state_sip(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_STATE_SIP);
}

/* O-10: URB_FENCE at +56 of a 64-byte line. */
void
g4t_mutate_o10_urb_fence_crosses_line(struct g4t_mutation *m)
{
   g4t_p3_relayout_golden(m, true);
}

/* O-11: a second (identical) STATE_BASE_ADDRESS after the draw, with no
 * invalidating MI_FLUSH since the first.
 */
void
g4t_mutate_o11_sba_after_draw(struct g4t_mutation *m)
{
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_FLUSH_DRAW) + 1,
               edited_slot(m, G4T_PKT_SBA, pkt_copy(m, G4T_PKT_SBA)));
   relayout(m, slots, n, false);
}

/* O-12: an earlier execbuf had other contents in the state object at the
 * same GTT range (a CC viewport value differs); this one does not
 * invalidate the state/instruction cache (also O-11, a warning).
 */
void
g4t_mutate_o12_state_reuse_without_invalidate(struct g4t_mutation *m)
{
   m->before = g4val_capture_clone(m->mem_ctx, m->cap);
   if (m->before == NULL)
      return;
   uint8_t *map = g4val_capture_map_rw(m->before, obj(m, G4T_OBJ_STATE));
   float *vp = (float *)(map + m->info.st_offset[G4T_ST_CC_VP]);
   vp[0] = 0.25f;
   g4t_set(m->cap, &m->info, G4T_PKT_FLUSH_INVALIDATE, -1,
           F(MI_FLUSH, STATE_ICACHE_INVALIDATE), 0);
}

/* O-13: 3DSTATE_DEPTH_BUFFER moved after the pointers. */
void
g4t_mutate_o13_depth_after_pointers(struct g4t_mutation *m)
{
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   const struct slot s = remove_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_DEPTH_BUFFER));
   insert_slot(slots, &n, find_slot(m, slots, n, G4T_PKT_BTP) + 1, s);
   relayout(m, slots, n, false);
}

/* O-14: the chain's MI_BATCH_BUFFER_START selects physical memory. */
void
g4t_mutate_o14_bbs_physical(struct g4t_mutation *m)
{
   uint32_t *bbs = g4t_p3_chain(m);
   if (bbs != NULL)
      bbs[0] &= ~G4VAL_MI_BBS_GTT;
}

/* O-14: MI_BATCH_BUFFER_END ends off a QWord and is followed by a
 * non-NOOP dword.
 */
void
g4t_mutate_o14_bbe_unpadded(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   uint32_t off = m->info.pkt_offset[G4T_PKT_BBE];
   uint32_t *dw = (uint32_t *)g4val_capture_map_rw(cap, obj(m, G4T_OBJ_BATCH));
   if ((off + 4) % 8 == 0) {
      dw[off / 4] = 0;
      off += 4;
      dw[off / 4] = G4VAL_MI_BBE;
   }
   dw[off / 4 + 1] = 0xffffffffu;
   const uint32_t end = (off + 8 + 7) / 8 * 8;
   cap->batch_len = end;
   if (cap->bos[0].flags & G4VAL_BO_USED_ANNOTATED)
      cap->bos[0].used = end;
}

/* O-15: no MI_FLUSH after the last BLT. */
void
g4t_mutate_o15_no_final_flush(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_FLUSH_BLT_1);
}

/* ------------------------------------------------------------------------
 * C: command contents
 * ------------------------------------------------------------------------ */

/* C-01: PIPE_CONTROL DW1 bit 0 (reserved, MBZ). */
void
g4t_mutate_c01_reserved_bit(struct g4t_mutation *m)
{
   g4t_pkt(m->cap, &m->info, G4T_PKT_TEX_INVALIDATE_0)[1] |= 1u;
}

/* C-02: GS Fence below VS Fence. */
void
g4t_mutate_c02_fence_order(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_URB_FENCE, -1, F(URB_FENCE, GS_FENCE), 100);
}

/* C-03: VS region of 100 rows for 64 entries of 2 rows. */
void
g4t_mutate_c03_vs_fence_too_small(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_URB_FENCE, -1, F(URB_FENCE, VS_FENCE), 100);
}

/* C-04: CS_URB_STATE with no entries under a valid CONSTANT_BUFFER. */
void
g4t_mutate_c04_curbe_without_cs_entries(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_CS_URB, -1, F(CS_URB_STATE, ENTRIES), 0);
}

/* C-05: General State Base Address 0x1000. */
void
g4t_mutate_c05_general_base_nonzero(struct g4t_mutation *m)
{
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_SBA),
            F(STATE_BASE_ADDRESS, GENERAL_BASE), 0x1000);
}

/* C-06: GS enabled (with a kernel) and CLIP disabled.  The GS itself is a
 * complete unit, so that only C-06 fires: one URB-reading thread with the
 * eight entries of two rows the golden URB_FENCE reserves for it (U-02,
 * U-04, C-03), and no annotation, because the golden annotation has no
 * kernel of stage GS (U-01).
 */
void
g4t_mutate_c06_gs_without_clip(struct g4t_mutation *m)
{
   m->opts.annotate = false;
   m->cap = g4t_build_golden(m->mem_ctx, &m->opts, &m->info);
   if (m->cap == NULL)
      return;
   struct g4val_capture *cap = m->cap;
   uint32_t *pp = g4t_pkt(cap, &m->info, G4T_PKT_PIPELINED_POINTERS);
   g4val_set(pp, F(3DSTATE_PIPELINED_POINTERS, GS_ENABLE), 1);
   g4val_set(pp, F(3DSTATE_PIPELINED_POINTERS, CLIP_ENABLE), 0);
   const struct g4val_field *ksp = F(GS_STATE, KSP);
   uint32_t *gs = g4t_st(cap, &m->info, G4T_ST_GS);
   g4val_set(gs, F(GS_STATE, VUE_READ_LENGTH), 1);
   g4val_set(gs, F(GS_STATE, URB_ENTRIES), 8);      /* NR_GS of the golden fence */
   g4val_set(gs, F(GS_STATE, URB_ALLOC_SIZE), 2 - 1);
   g4val_set(gs, F(GS_STATE, MAX_THREADS), 0);
   set_addr(gs, ksp, obj_gtt(m, G4T_OBJ_KERNEL_VS));
   add_reloc(cap, obj(m, G4T_OBJ_STATE), m->info.st_offset[G4T_ST_GS] + 4 * ksp->dword,
             obj(m, G4T_OBJ_KERNEL_VS), gs[ksp->dword] - (uint32_t)obj_gtt(m, G4T_OBJ_KERNEL_VS));
}

/* C-07: PS binding table pointer 0 (unannotated, so that the table at
 * offset 0 of the state object is no K-05 finding).
 */
void
g4t_mutate_c07_ps_binding_table_zero(struct g4t_mutation *m)
{
   m->opts.annotate = false;
   m->cap = g4t_build_golden(m->mem_ctx, &m->opts, &m->info);
   if (m->cap == NULL)
      return;
   g4t_set(m->cap, &m->info, G4T_PKT_BTP, -1, F(3DSTATE_BINDING_TABLE_POINTERS, PS), 0);
}

/* C-08: vertex buffer 0 given twice in one 3DSTATE_VERTEX_BUFFERS. */
void
g4t_mutate_c08_vb_index_twice(struct g4t_mutation *m)
{
   const uint32_t *src = g4t_pkt(m->cap, &m->info, G4T_PKT_VERTEX_BUFFERS);
   uint32_t *dw = ralloc_array(m->mem_ctx, uint32_t, 9);
   dw[0] = (src[0] & ~0xffu) | (9 - 2);
   memcpy(dw + 1, src + 1, 16);
   memcpy(dw + 5, src + 1, 16);
   struct slot slots[G4T_PKT_COUNT + 4];
   uint32_t n = golden_slots(m, slots);
   const uint32_t i = find_slot(m, slots, n, G4T_PKT_VERTEX_BUFFERS);
   slots[i].dw = dw;
   slots[i].ndw = 9;
   slots[i].reloc_dw = 6;   /* the second entry's start address */
   slots[i].reloc_target = obj(m, G4T_OBJ_VB);
   relayout(m, slots, n, false);
}

/* C-09: the only vertex element at Destination Element Offset 4. */
void
g4t_mutate_c09_ve_destination_offset(struct g4t_mutation *m)
{
   uint32_t *dw = g4t_pkt(m->cap, &m->info, G4T_PKT_VERTEX_ELEMENTS);
   g4val_set(dw + 1, F(VERTEX_ELEMENT_STATE, DST_OFFSET), 4);
}

/* C-10: 16-bit index buffer starting at an odd address. */
void
g4t_mutate_c10_ib_start_misaligned(struct g4t_mutation *m)
{
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_INDEX_BUFFER),
            F(3DSTATE_INDEX_BUFFER, START), obj_gtt(m, G4T_OBJ_IB) + 1);
}

/* C-11: Instance Count 0. */
void
g4t_mutate_c11_instance_count_zero(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_PRIMITIVE, -1, F(3DPRIMITIVE, INSTANCE_COUNT), 0);
}

/* C-12: drawing rectangle X min above X max. */
void
g4t_mutate_c12_rect_min_above_max(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_DRAWING_RECT, -1,
           F(3DSTATE_DRAWING_RECTANGLE, XMIN), 70);
}

/* C-13: PIPE_CONTROL with Depth Stall and Write Cache Flush. */
void
g4t_mutate_c13_depth_stall_with_flush(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_TEX_INVALIDATE_0, -1, F(PIPE_CONTROL, DEPTH_STALL), 1);
   g4t_set(m->cap, &m->info, G4T_PKT_TEX_INVALIDATE_0, -1,
           F(PIPE_CONTROL, WRITE_CACHE_FLUSH), 1);
}

/* C-14: MI_FLUSH with Global Snapshot Count Reset. */
void
g4t_mutate_c14_snapshot_reset(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_FLUSH_FB, -1,
           F(MI_FLUSH, GLOBAL_SNAPSHOT_COUNT_RESET), 1);
}

/* C-15: depth format D24_UNORM_X8_UINT. */
void
g4t_mutate_c15_depth_d24x8(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_DEPTH_BUFFER, -1, F(3DSTATE_DEPTH_BUFFER, FORMAT), 3);
}

/* C-16: the depth buffer at LOD 1, the render target at LOD 0. */
void
g4t_mutate_c16_depth_lod_differs(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, G4T_PKT_DEPTH_BUFFER, -1, F(3DSTATE_DEPTH_BUFFER, LOD), 1);
}

/* ------------------------------------------------------------------------
 * K: kernel ABI, driver invariants
 * ------------------------------------------------------------------------ */

/* The relocation of the index buffer's end address. */
static uint32_t
ib_end_offset(const struct g4t_mutation *m)
{
   return m->info.pkt_offset[G4T_PKT_INDEX_BUFFER] +
          4u * G4VAL_F(m->spec, 3DSTATE_INDEX_BUFFER, END)->dword;
}

/* K-01: a relocated dword (index buffer end) that does not hold
 * target + delta, while presumed_offset claims it does.
 */
void
g4t_mutate_k01_stale_dword(struct g4t_mutation *m)
{
   m->raw_relocs = true;
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_INDEX_BUFFER),
            F(3DSTATE_INDEX_BUFFER, END), obj_gtt(m, G4T_OBJ_IB) + 7);
}

/* K-02: under NO_RELOC a presumed_offset that differs from the target's
 * exec_object.offset (the dword is right).
 */
void
g4t_mutate_k02_presumed_differs(struct g4t_mutation *m)
{
   struct g4val_reloc *r = reloc_rw(m->cap, obj(m, G4T_OBJ_BATCH), ib_end_offset(m));
   if (r != NULL)
      r->presumed_in = obj_gtt(m, G4T_OBJ_IB) - 0x10000;
}

/* K-02 + K-01: the case the shim leaves stale: the driver still believes
 * the target is where it was (dword and presumed_offset from the old
 * placement), passes the current offset and NO_RELOC; nothing moved, so
 * the kernel model skipped the lists.  The stale end address then lies
 * below the (current) start address: C-10 as well.
 */
void
g4t_mutate_k02_stale_no_reloc(struct g4t_mutation *m)
{
   m->raw_relocs = true;
   m->also[0] = "K-01";
   m->also[1] = "C-10";
   const uint64_t old = obj_gtt(m, G4T_OBJ_IB) - 0x10000;
   struct g4val_reloc *r = reloc_rw(m->cap, obj(m, G4T_OBJ_BATCH), ib_end_offset(m));
   if (r == NULL)
      return;
   r->presumed_in = old;
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_INDEX_BUFFER),
            F(3DSTATE_INDEX_BUFFER, END), old + r->delta);
}

/* K-02: under NO_RELOC a target passed with offset 0 (presumed_offset 0
 * too); the kernel model then relocated, the dwords are right.
 */
void
g4t_mutate_k02_target_offset_zero(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   const uint32_t ib = obj(m, G4T_OBJ_IB);
   cap->bos[ib].offset_in = 0;
   cap->bos[ib].flags |= G4VAL_BO_MOVED;
   cap->moved = true;
   cap->relocs_skipped = false;
   for (uint32_t b = 0; b < cap->bo_count; b++) {
      for (uint32_t i = 0; i < cap->bos[b].reloc_count; i++) {
         if (cap->bos[b].relocs[i].target_index != ib)
            continue;
         struct g4val_reloc *r = reloc_rw(cap, b, cap->bos[b].relocs[i].offset);
         r->presumed_in = 0;
         r->applied = true;
      }
   }
}

/* K-04: the VS unit-state pointer loses its relocation. */
void
g4t_mutate_k04_pointer_without_reloc(struct g4t_mutation *m)
{
   g4t_drop_reloc(m->cap, obj(m, G4T_OBJ_BATCH),
                  m->info.pkt_offset[G4T_PKT_PIPELINED_POINTERS] +
                  4u * F(3DSTATE_PIPELINED_POINTERS, VS)->dword);
}

/* K-07: hashed allocations, then the CC viewport rewritten after commit. */
void
g4t_mutate_k07_rewritten_allocation(struct g4t_mutation *m)
{
   g4t_p3_hash_allocs(m);
   float *vp = (float *)g4t_st(m->cap, &m->info, G4T_ST_CC_VP);
   vp[0] = 0.25f;
}

/* K-07: an annotated allocation inside the CURBE allocation (starting
 * after it, so that the CURBE read still resolves to the CURBE
 * allocation: no K-05).
 */
void
g4t_mutate_k07_overlapping_allocations(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   struct g4val_cap_ann *ann = ann_rw(cap);
   struct g4val_cap_ann_alloc *a =
      ralloc_array(cap, struct g4val_cap_ann_alloc, ann->alloc_count + 1);
   memcpy(a, ann->allocs, sizeof(*a) * ann->alloc_count);
   a[ann->alloc_count] = (struct g4val_cap_ann_alloc) {
      .bo_index = obj(m, G4T_OBJ_STATE),
      .offset = m->info.st_offset[G4T_ST_CURBE] + 32, .size = 16, .align = 16,
      .site = NONE,
   };
   ann->allocs = a;
   ann->alloc_count++;
}

/* K-08: the BLT destination passed without EXEC_OBJECT_WRITE. */
void
g4t_mutate_k08_blt_dst_without_write(struct g4t_mutation *m)
{
   m->cap->bos[obj(m, G4T_OBJ_BLT_DST)].exec_flags &= ~(uint64_t)EXEC_OBJECT_WRITE;
}

/* K-09: two objects with one handle. */
void
g4t_mutate_k09_duplicate_handle(struct g4t_mutation *m)
{
   m->cap->bos[obj(m, G4T_OBJ_VB)].handle = m->cap->bos[obj(m, G4T_OBJ_IB)].handle;
}

/* K-10: a cliprects pointer without I915_EXEC_FENCE_ARRAY. */
void
g4t_mutate_k10_cliprects_without_fences(struct g4t_mutation *m)
{
   m->cap->cliprects_ptr = 0x1000;
}

/* K-11: STATE_SIP missing from the packet annotation. */
void
g4t_mutate_k11_packet_not_annotated(struct g4t_mutation *m)
{
   struct g4val_cap_ann *ann = ann_rw(m->cap);
   struct g4val_cap_ann_packet *p =
      ralloc_array(m->cap, struct g4val_cap_ann_packet, MAX2(ann->packet_count, 1));
   uint32_t n = 0;
   for (uint32_t i = 0; i < ann->packet_count; i++) {
      if (ann->packets[i].offset != m->info.pkt_offset[G4T_PKT_STATE_SIP])
         p[n++] = ann->packets[i];
   }
   ann->packets = p;
   ann->packet_count = n;
}

/* K-11: a 3DPRIMITIVE host-op range over 3DSTATE_VF_STATISTICS. */
void
g4t_mutate_k11_hostop_not_prim(struct g4t_mutation *m)
{
   struct g4val_cap_ann *ann = ann_rw(m->cap);
   struct g4val_cap_ann_hostop *op = rzalloc(m->cap, struct g4val_cap_ann_hostop);
   op->bo_index = obj(m, G4T_OBJ_BATCH);
   op->offset = m->info.pkt_offset[G4T_PKT_VF_STATISTICS];
   op->dwords = m->info.pkt_dwords[G4T_PKT_VF_STATISTICS];
   op->kind = G4VAL_HOSTOP_PRIM;
   ann->hostops = op;
   ann->hostop_count = 1;
}

/* K-12: a 300 MiB object (metadata only) in the execbuf. */
void
g4t_mutate_k12_aperture(struct g4t_mutation *m)
{
   g4val_capture_add_bo(m->cap, 901, 300ull << 20, 0x40000000);
}
