/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Rules K-* (kernel ABI and driver invariants), design
 * section 3.2 as corrected in section 8.7, except K-03, K-05 and K-06
 * (P2, g4val_resolve.c).
 *
 * The capture holds the execbuf after the kernel model ran (design 10.2):
 * final addresses, dwords as relocated, the relocation entries with the
 * presumed offsets the driver passed.  K-01 re-checks every relocated
 * dword against the final placement, whatever the model did; K-02 checks
 * the driver's NO_RELOC claim; K-04 that every pointer the walk follows is
 * covered by a relocation.  K-07 compares the record-time hash of each
 * annotated state allocation (AHSH chunk, design 10.3) with the bytes in
 * the capture.
 */

#include "g4val_priv.h"

#include <inttypes.h>
#include <string.h>

#include "drm-uapi/i915_drm.h"
#include "util/ralloc.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

#define SCRATCH(rule) (ctx->rule_scratch[G4VAL_RULE_##rule])

static bool
reloc_target_ok(const struct g4val_capture *cap, const struct g4val_reloc *r)
{
   return r->target_index != G4VAL_NONE && r->target_index < cap->bo_count;
}

/* ------------------------------------------------------------------------
 * K-01: every relocated dword equals target.gtt + delta
 * ------------------------------------------------------------------------ */

void
g4val_check_K_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_capture *cap = ctx->cap;
   for (uint32_t b = 0; b < cap->bo_count; b++) {
      const struct g4val_bo *bo = &cap->bos[b];
      if (bo->map == NULL || bo->reloc_count == 0)
         continue;
      uint32_t bad = 0;
      const struct g4val_reloc *first = NULL;
      uint32_t first_value = 0;
      for (uint32_t i = 0; i < bo->reloc_count; i++) {
         const struct g4val_reloc *r = &bo->relocs[i];
         if (!reloc_target_ok(cap, r) || r->offset % 4 || (uint64_t)r->offset + 4 > bo->size)
            continue;   /* K-09 */
         uint32_t v;
         memcpy(&v, bo->map + r->offset, 4);
         const uint32_t expect = (uint32_t)(cap->bos[r->target_index].gtt + r->delta);
         if (v == expect)
            continue;
         if (bad++ == 0) {
            first = r;
            first_value = v;
         }
      }
      if (bad == 0)
         continue;
      const struct g4val_bo *t = &cap->bos[first->target_index];
      const char *why =
         cap->relocs_skipped ? "relocation lists skipped (NO_RELOC, nothing moved)" :
         first->presumed_in == t->gtt ? "entry skipped (presumed_offset equals the placement)" :
         first->applied ? "entry applied" : "entry not applied";
      g4val_finding(ctx, G4VAL_RULE_K_01, NULL, G4VAL_NONE,
                    "object %u: %u relocated dword(s) differ from target + delta; first "
                    "at +0x%x holds 0x%08x, expected 0x%08x (object %u at 0x%08" PRIx64
                    " + 0x%x), presumed_offset 0x%" PRIx64 ": %s",
                    b, bad, first->offset, first_value,
                    (uint32_t)(t->gtt + first->delta), first->target_index, t->gtt,
                    first->delta, first->presumed_in, why);
   }
}

/* ------------------------------------------------------------------------
 * K-02: NO_RELOC consistency
 * ------------------------------------------------------------------------ */

void
g4val_check_K_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_capture *cap = ctx->cap;
   if (!(cap->exec_flags & I915_EXEC_NO_RELOC))
      return;
   uint32_t mismatch = 0, unbound = 0;
   uint32_t mb = 0, mo = 0, mt = 0, ut = G4VAL_NONE;
   uint64_t mp = 0;
   for (uint32_t b = 0; b < cap->bo_count; b++) {
      const struct g4val_bo *bo = &cap->bos[b];
      for (uint32_t i = 0; i < bo->reloc_count; i++) {
         const struct g4val_reloc *r = &bo->relocs[i];
         if (!reloc_target_ok(cap, r))
            continue;
         const struct g4val_bo *t = &cap->bos[r->target_index];
         if (t->offset_in == 0) {
            if (unbound++ == 0)
               ut = r->target_index;
         }
         if (r->presumed_in != t->offset_in && mismatch++ == 0) {
            mb = b;
            mo = r->offset;
            mt = r->target_index;
            mp = r->presumed_in;
         }
      }
   }
   if (mismatch != 0)
      g4val_finding(ctx, G4VAL_RULE_K_02, NULL, G4VAL_NONE,
                    "NO_RELOC with %u relocation(s) whose presumed_offset differs from "
                    "the target's exec_object.offset; first: object %u +0x%x, presumed "
                    "0x%" PRIx64 ", object %u passed at 0x%" PRIx64, mismatch, mb, mo,
                    mp, mt, cap->bos[mt].offset_in);
   if (unbound != 0)
      g4val_finding(ctx, G4VAL_RULE_K_02, NULL, G4VAL_NONE,
                    "NO_RELOC with relocation targets passed at offset 0 (never placed); "
                    "first: object %u (%u entries)", ut, unbound);
}

/* ------------------------------------------------------------------------
 * K-04: every followed pointer dword is covered by a relocation to the
 * object it resolves into
 * ------------------------------------------------------------------------ */

void
g4val_check_K_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_deref *d = ev->deref;
   const struct g4val_capture *cap = ctx->cap;
   if (d->ptr_bo == G4VAL_NONE || d->ref.bo == G4VAL_NONE ||
       (d->flags & (G4VAL_DEREF_F_SURFACE_RELATIVE | G4VAL_DEREF_F_ABSOLUTE)))
      return;
   if (d->reloc == G4VAL_NONE) {
      g4val_finding(ctx, G4VAL_RULE_K_04, NULL, d->from_seq,
                    "%s pointer 0x%08" PRIx64 " at object %u +0x%x has no relocation "
                    "entry (it resolves into object %u)", g4val_deref_kind_name(d->kind),
                    d->addr, d->ptr_bo, d->ptr_offset, d->ref.bo);
      return;
   }
   const struct g4val_reloc *r = &cap->bos[d->ptr_bo].relocs[d->reloc];
   if (!reloc_target_ok(cap, r) || r->target_index == d->ref.bo)
      return;
   g4val_finding(ctx, G4VAL_RULE_K_04, NULL, d->from_seq,
                 "%s pointer 0x%08" PRIx64 " at object %u +0x%x resolves into object "
                 "%u, its relocation targets object %u", g4val_deref_kind_name(d->kind),
                 d->addr, d->ptr_bo, d->ptr_offset, d->ref.bo, r->target_index);
}

/* ------------------------------------------------------------------------
 * K-07: no state allocation rewritten after commit (record-time hash
 * against the capture; overlapping allocations)
 * scratch[0]: per-allocation "checked" flags (uint8_t array).
 * ------------------------------------------------------------------------ */

/* An allocation that a PARAMS host operation patches at submit. */
static bool
patched(const struct g4val_cap_ann *ann, const struct g4val_cap_ann_alloc *a)
{
   for (uint32_t h = 0; h < ann->hostop_count; h++) {
      const struct g4val_cap_ann_hostop *op = &ann->hostops[h];
      if (op->kind != G4VAL_HOSTOP_PARAMS || op->bo_index != a->bo_index)
         continue;
      const uint64_t end = (uint64_t)op->offset + 4ull * op->dwords;
      if (op->offset < (uint64_t)a->offset + a->size && a->offset < end)
         return true;
   }
   return false;
}

static int
alloc_cmp(const void *pa, const void *pb, const void *data)
{
   const struct g4val_cap_ann_alloc *allocs = data;
   const struct g4val_cap_ann_alloc *a = &allocs[*(const uint32_t *)pa];
   const struct g4val_cap_ann_alloc *b = &allocs[*(const uint32_t *)pb];
   if (a->bo_index != b->bo_index)
      return a->bo_index < b->bo_index ? -1 : 1;
   if (a->offset != b->offset)
      return a->offset < b->offset ? -1 : 1;
   return 0;
}

void
g4val_check_K_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_capture *cap = ctx->cap;
   const struct g4val_cap_ann *ann = cap->ann;
   if (ann == NULL || ann->alloc_count == 0)
      return;

   if (ev->type == G4VAL_HOOK_EXEC_BEGIN) {
      uint8_t *checked = rzalloc_array(ctx, uint8_t, ann->alloc_count);
      SCRATCH(K_07)[0] = (uintptr_t)checked;
      uint32_t *order = ralloc_array(ctx, uint32_t, ann->alloc_count);
      if (order == NULL)
         return;
      for (uint32_t i = 0; i < ann->alloc_count; i++)
         order[i] = i;
      /* Insertion sort: allocation lists are recorded in order, so this is
       * linear in practice and needs no qsort_r.
       */
      for (uint32_t i = 1; i < ann->alloc_count; i++) {
         const uint32_t x = order[i];
         uint32_t j = i;
         while (j > 0 && alloc_cmp(&order[j - 1], &x, ann->allocs) > 0) {
            order[j] = order[j - 1];
            j--;
         }
         order[j] = x;
      }
      for (uint32_t i = 1; i < ann->alloc_count; i++) {
         const struct g4val_cap_ann_alloc *a = &ann->allocs[order[i - 1]];
         const struct g4val_cap_ann_alloc *b = &ann->allocs[order[i]];
         if (a->bo_index != b->bo_index || a->bo_index == G4VAL_NONE ||
             (uint64_t)a->offset + a->size <= b->offset)
            continue;
         char sa[256], sb[256];
         g4val_capture_site_string(cap, a->site, sa, sizeof(sa));
         g4val_capture_site_string(cap, b->site, sb, sizeof(sb));
         g4val_finding(ctx, G4VAL_RULE_K_07, NULL, G4VAL_NONE,
                       "annotated state allocations overlap in object %u: [+0x%x, +0x%x) "
                       "from %s and [+0x%x, +0x%x) from %s (state written in place)",
                       a->bo_index, a->offset, a->offset + a->size, sa, b->offset,
                       b->offset + b->size, sb);
      }
      ralloc_free(order);
      return;
   }

   /* DEREF: the allocation a draw reads still holds its record-time bytes. */
   uint8_t *checked = (uint8_t *)(uintptr_t)SCRATCH(K_07)[0];
   const struct g4val_deref *d = ev->deref;
   const uint32_t a = d->ref.alloc;
   if (checked == NULL || a == G4VAL_NONE || a >= ann->alloc_count || checked[a])
      return;
   checked[a] = 1;
   const struct g4val_cap_ann_alloc *al = &ann->allocs[a];
   if (al->hash == 0 || al->bo_index == G4VAL_NONE || patched(ann, al))
      return;
   const void *bytes = g4val_capture_ptr(cap, al->bo_index, al->offset, al->size);
   if (bytes == NULL)
      return;
   const uint64_t h = XXH64(bytes, al->size, 0);
   if (h == al->hash)
      return;
   char site[256];
   g4val_capture_site_string(cap, al->site, site, sizeof(site));
   g4val_finding(ctx, G4VAL_RULE_K_07, NULL, d->from_seq,
                 "%s allocation [+0x%x, +0x%x) of object %u from %s changed after it "
                 "was committed (hash 0x%016" PRIx64 " at record time, 0x%016" PRIx64
                 " at submit)", g4val_deref_kind_name(d->kind), al->offset,
                 al->offset + al->size, al->bo_index, site, al->hash, h);
}

/* ------------------------------------------------------------------------
 * K-08: objects the stream writes carry EXEC_OBJECT_WRITE
 * ------------------------------------------------------------------------ */

void
g4val_check_K_08(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_deref *d = ev->deref;
   if (!(d->flags & G4VAL_DEREF_F_WRITE) || d->ref.bo == G4VAL_NONE)
      return;
   const struct g4val_bo *bo = &ctx->cap->bos[d->ref.bo];
   if (bo->exec_flags & EXEC_OBJECT_WRITE)
      return;
   g4val_finding(ctx, G4VAL_RULE_K_08, NULL, d->from_seq,
                 "the %s written at 0x%08" PRIx64 " is in object %u (handle %u), passed "
                 "without EXEC_OBJECT_WRITE", g4val_deref_kind_name(d->kind), d->addr,
                 d->ref.bo, bo->handle);
}

/* ------------------------------------------------------------------------
 * K-09: the object list
 * ------------------------------------------------------------------------ */

void
g4val_check_K_09(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_capture *cap = ctx->cap;
   if (!(cap->exec_flags & I915_EXEC_BATCH_FIRST) && cap->bo_count > 1)
      g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                    "execbuf without I915_EXEC_BATCH_FIRST: the kernel takes the last "
                    "of %u objects as the batch", cap->bo_count);
   if (cap->bo_count > 0 && cap->bos[0].role != G4VAL_ROLE_UNKNOWN &&
       cap->bos[0].role != G4VAL_ROLE_BATCH)
      g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                    "object 0 is annotated with role %u, not BATCH", cap->bos[0].role);

   for (uint32_t i = 0; i < cap->bo_count; i++) {
      for (uint32_t j = i + 1; j < cap->bo_count; j++) {
         if (cap->bos[i].handle == cap->bos[j].handle) {
            g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                          "handle %u listed twice (objects %u and %u)",
                          cap->bos[i].handle, i, j);
            break;
         }
      }
   }

   for (uint32_t b = 0; b < cap->bo_count; b++) {
      const struct g4val_bo *bo = &cap->bos[b];
      for (uint32_t i = 0; i < bo->reloc_count; i++) {
         const struct g4val_reloc *r = &bo->relocs[i];
         if (!reloc_target_ok(cap, r)) {
            g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                          "object %u: relocation at +0x%x targets no listed object",
                          b, r->offset);
            break;
         }
         if (r->offset % 4 || (uint64_t)r->offset + 4 > bo->size) {
            g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                          "object %u: relocation at +0x%x is %s", b, r->offset,
                          r->offset % 4 ? "not dword aligned" : "outside the object");
            break;
         }
      }
   }

   /* Annotated: every object the driver describes is in the list. */
   const struct g4val_cap_ann *ann = cap->ann;
   for (uint32_t i = 0; ann != NULL && i < ann->bo_count; i++) {
      if (ann->bos[i].bo_index == G4VAL_NONE) {
         g4val_finding(ctx, G4VAL_RULE_K_09, NULL, G4VAL_NONE,
                       "annotated object handle %u is not in the execbuf",
                       ann->bos[i].handle);
      }
   }
}

/* ------------------------------------------------------------------------
 * K-10: execbuf flags and batch range
 * ------------------------------------------------------------------------ */

void
g4val_check_K_10(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_capture *cap = ctx->cap;
   const uint64_t allowed = I915_EXEC_RENDER | I915_EXEC_HANDLE_LUT |
                            I915_EXEC_BATCH_FIRST | I915_EXEC_NO_RELOC |
                            I915_EXEC_FENCE_ARRAY;
   if (cap->exec_flags & ~allowed)
      g4val_finding(ctx, G4VAL_RULE_K_10, NULL, G4VAL_NONE,
                    "execbuf flags 0x%" PRIx64 " outside RENDER | HANDLE_LUT | "
                    "BATCH_FIRST | NO_RELOC | FENCE_ARRAY (0x%" PRIx64 ")",
                    cap->exec_flags, cap->exec_flags & ~allowed);
   if (!(cap->exec_flags & I915_EXEC_FENCE_ARRAY) && cap->cliprects_ptr != 0)
      g4val_finding(ctx, G4VAL_RULE_K_10, NULL, G4VAL_NONE,
                    "cliprects_ptr 0x%" PRIx64 " without I915_EXEC_FENCE_ARRAY (EINVAL)",
                    cap->cliprects_ptr);
   if (cap->batch_start % 8 || cap->batch_len % 8)
      g4val_finding(ctx, G4VAL_RULE_K_10, NULL, G4VAL_NONE,
                    "batch_start_offset 0x%x / batch_len 0x%x not multiples of 8",
                    cap->batch_start, cap->batch_len);
   if (cap->bo_count > 0 &&
       (uint64_t)cap->batch_start + cap->batch_len > cap->bos[0].size)
      g4val_finding(ctx, G4VAL_RULE_K_10, NULL, G4VAL_NONE,
                    "batch [0x%x, +0x%x) outside the batch object (size 0x%" PRIx64 ")",
                    cap->batch_start, cap->batch_len, cap->bos[0].size);
}

/* ------------------------------------------------------------------------
 * K-11: annotated packets tile the walked batch; PRIM host-op ranges hold
 * MI_NOOPs or one 3DPRIMITIVE.
 * scratch[0]: struct k11_exec *, or 0 when the execbuf has no packet
 * annotation.
 * ------------------------------------------------------------------------ */

struct k11_exec {
   uint8_t *matched;            /* per annotated packet */
   bool *has_packets;           /* per object */
   uint64_t *lo, *hi;           /* walked command offsets per object */
};

static bool
all_noops(const uint32_t *dw, uint32_t n)
{
   for (uint32_t i = 0; i < n; i++) {
      if (G4VAL_CMD_TYPE(dw[i]) != 0 || G4VAL_MI_OPCODE(dw[i]) != G4VAL_MI_OPCODE_NOOP)
         return false;
   }
   return true;
}

void
g4val_check_K_11(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_capture *cap = ctx->cap;
   const struct g4val_cap_ann *ann = cap->ann;
   if (ann == NULL)
      return;

   if (ev->type == G4VAL_HOOK_EXEC_BEGIN) {
      for (uint32_t h = 0; h < ann->hostop_count; h++) {
         const struct g4val_cap_ann_hostop *op = &ann->hostops[h];
         if (op->kind != G4VAL_HOSTOP_PRIM || op->bo_index == G4VAL_NONE)
            continue;
         const uint32_t *dw = g4val_capture_ptr(cap, op->bo_index, op->offset,
                                                4ull * op->dwords);
         if (dw == NULL || op->dwords == 0 || all_noops(dw, op->dwords))
            continue;
         struct g4val_decoded dec;
         g4val_spec_decode(ctx->spec, dw, op->dwords, &dec);
         if (dec.cmd == G4VAL_CMD_3DPRIMITIVE && dec.length == op->dwords)
            continue;
         g4val_finding(ctx, G4VAL_RULE_K_11, NULL, G4VAL_NONE,
                       "3DPRIMITIVE host-op range [+0x%x, %u dwords) of object %u holds "
                       "neither MI_NOOPs nor one 3DPRIMITIVE (header 0x%08x)",
                       op->offset, op->dwords, op->bo_index, dw[0]);
      }
      if (ann->packet_count == 0)
         return;
      struct k11_exec *x = rzalloc(ctx, struct k11_exec);
      const uint32_t n = MAX2(cap->bo_count, 1);
      if (x == NULL)
         return;
      x->matched = rzalloc_array(x, uint8_t, ann->packet_count);
      x->has_packets = rzalloc_array(x, bool, n);
      x->lo = ralloc_array(x, uint64_t, n);
      x->hi = rzalloc_array(x, uint64_t, n);
      if (x->matched == NULL || x->has_packets == NULL || x->lo == NULL || x->hi == NULL)
         return;
      for (uint32_t i = 0; i < n; i++)
         x->lo[i] = UINT64_MAX;
      for (uint32_t i = 0; i < ann->packet_count; i++) {
         if (ann->packets[i].bo_index < cap->bo_count)
            x->has_packets[ann->packets[i].bo_index] = true;
      }
      SCRATCH(K_11)[0] = (uintptr_t)x;
      return;
   }

   struct k11_exec *x = (struct k11_exec *)(uintptr_t)SCRATCH(K_11)[0];
   if (x == NULL)
      return;

   if (ev->type == G4VAL_HOOK_PACKET) {
      const struct g4val_packet *p = ev->pkt;
      if (p->ndw == 0 || p->bo_index >= cap->bo_count || !x->has_packets[p->bo_index])
         return;
      x->lo[p->bo_index] = MIN2(x->lo[p->bo_index], p->offset);
      x->hi[p->bo_index] = MAX2(x->hi[p->bo_index], p->offset);
      const uint32_t a = g4val_ann_packet_at(ctx, p->bo_index, p->offset);
      if (a == G4VAL_NONE) {
         g4val_finding(ctx, G4VAL_RULE_K_11, NULL, G4VAL_NONE,
                       "%s at +0x%x of object %u starts at no annotated packet",
                       g4val_cmd_name(p->cmd), p->offset, p->bo_index);
         return;
      }
      x->matched[a] = 1;
      const struct g4val_cap_ann_packet *ap = &ann->packets[a];
      if (ap->dwords < p->ndw) {
         g4val_finding(ctx, G4VAL_RULE_K_11, NULL, G4VAL_NONE,
                       "%s of %u dwords at +0x%x: the annotated packet there has %u",
                       g4val_cmd_name(p->cmd), p->ndw, p->offset, ap->dwords);
      } else if (ap->dwords > p->ndw) {
         const uint32_t *rest = g4val_capture_ptr(cap, p->bo_index,
                                                  p->offset + 4ull * p->ndw,
                                                  4ull * (ap->dwords - p->ndw));
         if (rest != NULL && !all_noops(rest, ap->dwords - p->ndw))
            g4val_finding(ctx, G4VAL_RULE_K_11, NULL, G4VAL_NONE,
                          "annotated packet of %u dwords at +0x%x holds more than the "
                          "%s of %u dwords", ap->dwords, p->offset,
                          g4val_cmd_name(p->cmd), p->ndw);
      }
      return;
   }

   /* EXEC_END: annotated packets inside the walked range that the walk did
    * not meet as a command (other than MI_NOOP padding).
    */
   for (uint32_t i = 0; i < ann->packet_count; i++) {
      const struct g4val_cap_ann_packet *ap = &ann->packets[i];
      if (x->matched[i] || ap->bo_index >= cap->bo_count ||
          ap->offset < x->lo[ap->bo_index] || ap->offset > x->hi[ap->bo_index])
         continue;
      const uint32_t *dw = g4val_capture_ptr(cap, ap->bo_index, ap->offset,
                                             4ull * ap->dwords);
      if (dw == NULL || all_noops(dw, ap->dwords))
         continue;
      g4val_finding(ctx, G4VAL_RULE_K_11, NULL, G4VAL_NONE,
                    "annotated packet [+0x%x, %u dwords) of object %u was not walked as "
                    "a command (header 0x%08x)", ap->offset, ap->dwords, ap->bo_index,
                    dw[0]);
   }
}

/* ------------------------------------------------------------------------
 * K-12: aperture threshold
 * ------------------------------------------------------------------------ */

void
g4val_check_K_12(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   (void)ev;
   const struct g4val_capture *cap = ctx->cap;
   uint64_t sum = 0;
   for (uint32_t i = 0; i < cap->bo_count; i++)
      sum += cap->bos[i].size;
   const uint64_t limit = ctx->v->opts.aperture_limit ? ctx->v->opts.aperture_limit
                                                      : 256ull << 20;
   if (sum <= limit)
      return;
   g4val_finding(ctx, G4VAL_RULE_K_12, NULL, G4VAL_NONE,
                 "execbuf names %u objects of %" PRIu64 " MiB in total, above the "
                 "%" PRIu64 " MiB threshold", cap->bo_count, sum >> 20, limit >> 20);
}
