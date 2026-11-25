/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Human-readable dump of a capture (`g4vk-batchcheck print`,
 * and the decoded context of findings).  A printer, not the walker: it
 * follows the chain and decodes headers through g4val_spec, prints fields
 * with intel_print_group, and checks nothing.
 */

#include "g4val_priv.h"

#include <inttypes.h>
#include <stdlib.h>

#include "decoder/intel_decoder.h"
#include "drm-uapi/i915_drm.h"

static const char *const role_names[G4VAL_ROLE_COUNT] = {
   [G4VAL_ROLE_UNKNOWN] = "-",
   [G4VAL_ROLE_BATCH] = "batch",
   [G4VAL_ROLE_STATE] = "state",
   [G4VAL_ROLE_TEMP] = "temp",
   [G4VAL_ROLE_KERNEL] = "kernel",
   [G4VAL_ROLE_SCRATCH] = "scratch",
   [G4VAL_ROLE_APP] = "app",
};

static void
print_exec_flags(FILE *out, uint64_t flags)
{
   static const struct { uint64_t bit; const char *name; } names[] = {
      { I915_EXEC_HANDLE_LUT, "HANDLE_LUT" },
      { I915_EXEC_NO_RELOC, "NO_RELOC" },
      { I915_EXEC_BATCH_FIRST, "BATCH_FIRST" },
      { I915_EXEC_FENCE_ARRAY, "FENCE_ARRAY" },
   };
   const uint64_t ring = flags & I915_EXEC_RING_MASK;
   fprintf(out, "%s", ring == I915_EXEC_RENDER ? "RENDER" :
                      ring == I915_EXEC_BLT ? "BLT" : "RING?");
   uint64_t rest = flags & ~(uint64_t)I915_EXEC_RING_MASK;
   for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
      if (rest & names[i].bit) {
         fprintf(out, "|%s", names[i].name);
         rest &= ~names[i].bit;
      }
   }
   if (rest)
      fprintf(out, "|0x%" PRIx64, rest);
}

static void
print_objects(FILE *out, const struct g4val_capture *cap)
{
   static const char *const tiling[] = { "linear", "X", "Y" };
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      const struct g4val_bo *bo = &cap->bos[i];
      fprintf(out, "  [%2u] handle %-5u gtt 0x%08" PRIx64 " size 0x%-7" PRIx64
              " %s%s %-7s %-6s stride %-5u used 0x%" PRIx64 "%s relocs %u%s\n",
              i, bo->handle, bo->gtt, bo->size,
              (bo->exec_flags & EXEC_OBJECT_WRITE) ? "W" : "-",
              bo->gtt != bo->offset_in ? "M" : "-",
              bo->role < G4VAL_ROLE_COUNT ? role_names[bo->role] : "?",
              bo->tiling < ARRAY_SIZE(tiling) ? tiling[bo->tiling] : "?",
              bo->stride, bo->used,
              (bo->flags & G4VAL_BO_USED_ANNOTATED) ? " (annotated)" : "",
              bo->reloc_count, bo->map ? "" : " (no contents)");
      for (uint32_t r = 0; r < bo->reloc_count; r++) {
         const struct g4val_reloc *e = &bo->relocs[r];
         fprintf(out, "         +0x%05x -> [%u] + 0x%x  presumed 0x%08" PRIx64
                 "%s\n", e->offset, e->target_index, e->delta, e->presumed_in,
                 e->applied ? "  (rewritten)" : "");
      }
   }
}

static void
print_noops(FILE *out, uint32_t *run, uint64_t gtt)
{
   if (*run == 0)
      return;
   fprintf(out, "0x%08" PRIx64 "  MI_NOOP x %u\n", gtt, *run);
   *run = 0;
}

int
g4val_print_capture(const struct g4val_spec *spec,
                    const struct g4val_capture *cap, FILE *out,
                    unsigned flags)
{
   fprintf(out, "execbuf %" PRIu64 ":%" PRIu64 "  pci 0x%04x  flags ",
           cap->stream, cap->seq, cap->pci_id);
   print_exec_flags(out, cap->exec_flags);
   fprintf(out, "  batch_start 0x%x batch_len 0x%x  objects %u%s%s%s\n",
           cap->batch_start, cap->batch_len, cap->bo_count,
           cap->moved ? "  moved" : "",
           cap->relocs_skipped ? "  relocs-skipped" : "",
           cap->ann ? "  annotated" : "");
   if (cap->label)
      fprintf(out, "label %s\n", cap->label);
   if (flags & G4VAL_PRINT_OBJECTS)
      print_objects(out, cap);
   if (cap->bo_count == 0)
      return G4VAL_ERR_FORMAT;

   bool *visited = calloc(cap->bo_count, sizeof(bool));
   if (visited == NULL)
      return G4VAL_ERR_NOMEM;

   uint32_t bo_index = 0;
   uint64_t offset = cap->batch_start;
   uint32_t noop_run = 0;
   uint64_t noop_start = 0;
   uint32_t packets = 0;
   int ret = G4VAL_ERR_FORMAT;
   visited[0] = true;

   for (;;) {
      const struct g4val_bo *bo = &cap->bos[bo_index];
      const uint64_t gtt = bo->gtt + offset;
      const uint32_t *dw = g4val_capture_ptr(cap, bo_index, offset, 4);
      if (dw == NULL) {
         print_noops(out, &noop_run, noop_start);
         fprintf(out, "0x%08" PRIx64 "  (end of object %u or no contents)\n",
                 gtt, bo_index);
         break;
      }
      const uint32_t avail = (uint32_t)MIN2((bo->size - offset) / 4, UINT32_MAX);
      struct g4val_decoded d;
      g4val_spec_decode(spec, dw, avail, &d);

      if (d.cmd == G4VAL_CMD_MI_NOOP && !(flags & G4VAL_PRINT_NOOPS)) {
         if (noop_run++ == 0)
            noop_start = gtt;
         offset += 4;
         continue;
      }
      print_noops(out, &noop_run, noop_start);

      if (++packets > (1u << 20)) {
         fprintf(out, "(more than 2^20 packets: stopped)\n");
         break;
      }
      if (d.length == 0 || d.length > avail) {
         fprintf(out, "0x%08" PRIx64 "  [%u+0x%05" PRIx64 "] 0x%08x %s%s\n",
                 gtt, bo_index, offset, dw[0], d.name ? d.name : "unknown header",
                 d.length > avail ? " (runs past the object)" : "");
         break;
      }

      fprintf(out, "0x%08" PRIx64 "  [%u+0x%05" PRIx64 "] %-34s %2u dw%s",
              gtt, bo_index, offset, d.name ? d.name : "UNKNOWN", d.length,
              d.whitelisted ? "" : "  (not whitelisted)");
      if (d.cmd == G4VAL_CMD_MI_BATCH_BUFFER_START)
         fprintf(out, "  -> 0x%08x", dw[1] & G4VAL_MI_BBS_ADDR_MASK);
      fputc('\n', out);
      if ((flags & G4VAL_PRINT_FIELDS) && d.group != NULL)
         intel_print_group(out, d.group, gtt, dw, 0, false);

      if (d.cmd == G4VAL_CMD_MI_BATCH_BUFFER_END) {
         ret = G4VAL_OK;
         break;
      }
      if (d.cmd == G4VAL_CMD_MI_BATCH_BUFFER_START) {
         uint64_t target_off;
         const uint32_t target =
            g4val_capture_find_addr(cap, dw[1] & G4VAL_MI_BBS_ADDR_MASK,
                                    &target_off);
         if (target == G4VAL_NONE) {
            fprintf(out, "   (target not in this execbuf)\n");
            break;
         }
         if (visited[target]) {
            fprintf(out, "   (target object %u already walked: loop)\n", target);
            break;
         }
         visited[target] = true;
         bo_index = target;
         offset = target_off;
         continue;
      }
      offset += 4ull * d.length;
   }
   free(visited);
   return ret;
}
