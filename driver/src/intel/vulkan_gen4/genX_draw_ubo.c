/* Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * UBO reads from CURBE: the ranges a draw pushes ("UBO range push") and the
 * choice between pushing and pulling them ("Adaptive UBO push").  The copies
 * themselves are made at submit time, in g4vk_queue.c.
 */

#include "genX_draw_internal.h"

/* ------------------------------------------------------------------------
 * UBO range push
 *
 * The VS and FS variants of an application draw read the constant-offset
 * UBO ranges g4vk_nir_ubo_push_candidates() chose from CURBE instead of
 * pulling them through the data port or sampler (elk's ubo_ranges, Gen4
 * paths as crocus uses them), when the buffer bound there is pushable;
 * every other UBO read is a pull as before.  A stage's CURBE area is its
 * parameters (push constants, driver uniforms), padded to 8 dwords, then
 * the ranges in prog_data order.  CURBE is plain memory in the state BO,
 * read by the CS unit when CONSTANT_BUFFER executes (G45 PRM Vol 1a
 * 3.5.4), so the ranges have to be in it with the contents the draw would
 * have read from the buffer at that point of execution.
 *
 * Contents are copied by the CPU from the buffer's memory into the CURBE
 * allocation (struct g4vk_ubo_push) at submit time, in g4vk_queue.c right
 * before the execbuf of the segment the draw is in, after that segment's
 * host operations; at record time the allocation holds a tag of the
 * source (magic, BO, offset, sizes), so that the draw state cache shares an
 * allocation only between draws in one segment that push the same bytes
 * (a split forgets the cache).  The copy is what the draw reads when no
 * write to those bytes can be ordered between the copy and the draw's
 * execution, and every write ordered before the draw has completed and is
 * visible at the copy.  By the Vulkan 1.1 rules:
 *
 *  - Device writes.  A pushable buffer (g4vk_buffer_ubo_pushable,
 *    g4vk_memory.c) has no usage through which a command can write it (all
 *    of vkCmdCopyBuffer, vkCmdCopyImageToBuffer, vkCmdUpdateBuffer,
 *    vkCmdFillBuffer and vkCmdCopyQueryPoolResults require TRANSFER_DST;
 *    storage buffers and storage texel buffers, the CPU compute path's
 *    writes, need their usage bits; the VS and FS write nothing:
 *    vertexPipelineStoresAndAtomics and fragmentStoresAndAtomics are off;
 *    no transform feedback), and no image or device-writable buffer is
 *    bound over its bytes in an allocation that is not exported (WSI
 *    images and every exportable allocation are never pushed).  An alias
 *    bound later is caught three ways: (a) a draw that records after it
 *    sees device->ubo_alias_gen moved (prepare_app_draw: G4VK_DIRTY_DESC,
 *    the variants and the CURBE are chosen again and the buffer is now
 *    pulled), so no command recorded after the alias exists precedes a
 *    pushed draw in the same command buffer; (b) the copy compares the
 *    allocation's alias generation with the one the draw recorded and, if
 *    it moved and an alias overlaps the copied bytes, waits for the BO to
 *    be idle first (GEM_WAIT: every execbuf submitted earlier on the
 *    queue, which the render ring runs in order; CPU jobs of earlier
 *    segments and submissions ran in the submitting thread before); (c)
 *    recording that started before the alias existed cannot write through
 *    it.  So no device command, earlier or later in submission order, can
 *    write the pushed bytes unless the copy has waited for it.
 *  - Host writes.  A host write is ordered before a device read only by
 *    vkQueueSubmit (writes before the call are in its first
 *    synchronization scope) or by vkSetEvent with a vkCmdWaitEvents whose
 *    source stage mask has HOST (Vulkan 1.1 has no host-signalled
 *    semaphores; g4vk exposes no timeline semaphores).  The copy runs
 *    inside vkQueueSubmit, so writes before the call are seen; a
 *    vkCmdWaitEvents outside a render pass is a CPU job at a segment split
 *    that polls the event (g4vk_cmd_buffer.c), and the copies of the
 *    segment after it run after that job returns, so writes before
 *    vkSetEvent are seen; inside a render pass HOST is not allowed in the
 *    source stage mask.  Any other host write to the bytes while the
 *    command is pending races with the draw's read, which Vulkan leaves
 *    undefined.  A host write after the copy can therefore not be ordered
 *    before the draw.
 *  - Resubmission.  The copy rewrites the CURBE allocation of a recorded
 *    command buffer.  One without SIMULTANEOUS_USE is not pending when it
 *    is submitted again (valid usage); with SIMULTANEOUS_USE the copies
 *    first wait for its previous execution (GEM_WAIT on the first batch BO
 *    of its last segment).
 *
 * The fallback is the pull path: a candidate whose bound buffer is not
 * pushable gets a variant that pulls it (the key's ubo_push bit is clear).
 * Bounds: the copy reads [start, start + length) of the range clamped to
 * the bound range rounded up to 16 bytes, the reach of the pull paths
 * ("Buffer reads at the end of a range" in STATUS.md), and the rest of the
 * pushed registers is zero, which is what an OWord read past the surface
 * returns.
 * ------------------------------------------------------------------------ */

/* The pushed ranges of @pd (stage area at CURBE dword @stage_dw): the tag
 * of each copied range in @curbe_map, its source in @src[*@n].  The
 * descriptor is the one the variant was chosen for (G4VK_DIRTY_DESC runs
 * G_PROG with G_CURBE; ubo_push_mask).
 */
void
genX(fill_ubo_push)(const struct draw_state *ds,
                    const struct g4vk_shader *shader,
                    const struct elk_stage_prog_data *pd, uint32_t *curbe_map,
                    uint32_t stage_dw, uint32_t end_dw,
                    struct ubo_push_src *src, uint32_t *n)
{
   const struct g4vk_bind_map *map = &shader->bind;
   uint32_t reg = DIV_ROUND_UP(pd->nr_params, 8);
   for (uint32_t i = 0; i < 4; i++) {
      const struct elk_ubo_range *r = &pd->ubo_ranges[i];
      if (r->length == 0)
         continue;
      const uint32_t dw = stage_dw + 8 * reg;
      const uint32_t len = 32 * r->length;
      reg += r->length;
      if (dw + len / 4 > end_dw) {
         assert(!"UBO range outside the stage's CURBE area");
         continue;
      }
      const uint32_t slot = r->block - map->surface_start;
      if (slot >= map->surface_count)
         continue;
      const struct g4vk_bind_entry *e = &map->surfaces[slot];
      const struct g4vk_descriptor_set *set =
         e->set < G4VK_MAX_SETS ? ds->desc->sets[e->set] : NULL;
      if (set == NULL || e->binding >= set->layout->binding_count)
         continue;
      const struct g4vk_descriptor_set_binding_layout *bl =
         &set->layout->bindings[e->binding];
      if (e->element >= bl->descriptor_count)
         continue;
      const struct g4vk_descriptor *d =
         &set->descriptors[bl->descriptor_index + e->element];
      struct g4vk_buffer *buffer = d->buffer.buffer;
      if (buffer == NULL || buffer->bo == NULL || buffer->mem == NULL)
         continue;   /* zeros, as the null surface reads */

      /* The bound range as emit_ubo_surface() computes it. */
      uint64_t offset = d->buffer.offset;
      if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
         const uint32_t dyn = bl->dynamic_index + e->element;
         if (dyn < G4VK_MAX_DYNAMIC_BUFFERS)
            offset += ds->desc->dynamic_offsets[e->set][dyn];
      }
      uint64_t range = vk_buffer_range(&buffer->vk, d->buffer.offset,
                                       d->buffer.range);
      range = MIN2(range, buffer->vk.size > offset ? buffer->vk.size - offset
                                                   : 0);
      const uint64_t bound = align64(range, 16);
      const uint64_t start = 32 * (uint64_t)r->start;
      uint64_t copy = start < bound ? MIN2(len, bound - start) : 0;
      const uint64_t src_off = buffer->offset + offset + start;
      copy = src_off < buffer->bo->size ?
             MIN2(copy, buffer->bo->size - src_off) : 0;
      if (copy == 0)
         continue;

      uint32_t gen;
      if (!g4vk_buffer_ubo_pushable(buffer, &gen))
         gen = ~gen;   /* an alias since the variant was chosen: re-check */
      src[*n] = (struct ubo_push_src) {
         .dw = dw,
         .len = len,
         .copy = (uint32_t)copy,
         .bo = buffer->bo,
         .offset = src_off,
         .mem = buffer->mem,
         .gen = gen,
      };
      write_ubo_tag(curbe_map, &src[(*n)++]);
   }
}

/* The copies of the CURBE just committed at @curbe_off. */
bool
genX(record_ubo_push)(struct g4vk_cmd_buffer *cmd, uint32_t curbe_off,
                      const struct ubo_push_src *src, uint32_t n)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   for (uint32_t i = 0; i < n; i++) {
      /* Read at submit time through the CPU-cached map (g4vk_queue.c). */
      VkResult result = g4vk_bo_map_wb(device, src[i].bo);
      const struct g4vk_ubo_push op = {
         .state = cmd->state_bo,
         .dst_offset = curbe_off + 4 * src[i].dw,
         .copy = src[i].copy,
         .zero = src[i].len - src[i].copy,
         .src = src[i].bo,
         .src_offset = src[i].offset,
         .mem = src[i].mem,
         .alias_gen = src[i].gen,
      };
      if (result != VK_SUCCESS ||
          !g4vk_dynarray_push(&cmd->ubo_pushes, struct g4vk_ubo_push, op)) {
         vk_command_buffer_set_error(&cmd->vk, result != VK_SUCCESS ? result :
                                     VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
      g4vk_stat_cmd(cmd, ubo_pushes, 1);
   }
   return true;
}

/* ------------------------------------------------------------------------
 * Adaptive UBO push
 *
 * A pushed UBO range costs per CURBE, a pulled one per vertex.  When a
 * draw's UBO source differs from the last draw's, the push needs another
 * CURBE: a CONSTANT_BUFFER reload on the GPU, and, unless an equal CURBE
 * of the segment is reused (emit_curbe's MRU), a new allocation and a copy
 * at submit.  Pulling instead costs the VS's (and FS's) data-port reads of
 * every vertex (pixel).  So for many small draws that each change the
 * source the pull is cheaper, and for big draws the push.
 *
 * Costs (X200s, hw-int8 and hw-app1 measurements):
 *   UBO_ADAPT_RELOAD_NS 110  GPU CURBE reload per draw (draws 1000 ubo,
 *                            push vs pull: +0.11 ms wait per 1000 draws)
 *   UBO_ADAPT_NEW_NS   1000  a new CURBE and its copy (+0.75 ms record,
 *                            +0.26 ms submit per 1000 draws before the
 *                            copy dedup and the CURBE MRU; an upper bound)
 *   UBO_ADAPT_VERT_NS     4  the pulls per vertex: geom 10000 phong (30000
 *                            vertices, the vkmark phong VS with 12 pulls)
 *                            0.112 ms slower pulled; vkmark's phong model
 *                            draw (43044 vertices) gained 0.68 ms pushed,
 *                            16 ns per vertex.  The lower value is taken, so
 *                            that a draw is called big only when the push
 *                            wins even at the cheapest measured pull.
 *   UBO_ADAPT_SWITCH_NS 2200 switching between the push and pull variants
 *                            reloads the unit states (pipeline-switch cost,
 *                            hw-int6 draws 1000 pipe: about 2.2 us per draw)
 *   UBO_ADAPT_REWRITE_NS 300 a draw that changes only push constants needs a
 *                            new CURBE in either variant, and under the push
 *                            one more copy of the pushed ranges with it
 *                            (hw-int10 draws 1000 pc, push against pull:
 *                            +0.22 ms record and +0.074 ms submit per 1000
 *                            draws; the GPU wait was 0.05 ms lower, which
 *                            the per-vertex pull cost already counts)
 * A draw of at least UBO_ADAPT_BIG_VERTS = (NEW + RELOAD) / VERT = 277
 * vertices x instances always pushes: its pulls cost more than a new CURBE
 * even when every such draw needs one.  Indirect draws (counts unknown at
 * record time) count as big: each starts a segment of its own and writes
 * its CURBE anyway.  vkmark's model draws (43044) and geom 1000 (3000) are
 * big; g4bench draws (3 vertices) and toggle cells (6) are small.
 *
 * Small draws follow one mode per command buffer, kept across recordings,
 * from three decayed estimates (each step: x = x - x/8 + new), updated at
 * every small draw with a descriptor change (G4VK_DIRTY_DESC, the only way
 * a source can change) and after every 64 small-draw vertices without one:
 * push_ns adds RELOAD (a source seen among the last four) or NEW + RELOAD
 * (a new one) when the bound sources' signature changed
 * (genX(draw_ubo_push_sources); the first source of a recording costs
 * nothing, its CURBE is written in either variant);
 * push_ns also adds REWRITE per small draw since the last step whose push
 * constants changed (open item 21);
 * pull_ns adds VERT per small-draw vertex since the last step (draws
 * without a change included); switch_ns adds SWITCH per change between a
 * big and a small draw since the last step (pulling small draws would
 * switch variants there).  Hysteresis: the mode becomes pull when push_ns >
 * 2 (pull_ns + switch_ns) and push again when 2 push_ns < pull_ns +
 * switch_ns, so alternating patterns settle on one variant.
 *
 * The choice of a draw (cur_pull = small and mode pull) is read by
 * ubo_push_mask (genX_draw_programs.c), whose result the program signature
 * includes; a change sets G4VK_DIRTY_UBO_CHOICE, so G_PROG chooses the
 * variants again, with G_CURBE ("Dirty tracking").  While a
 * draw pulls by this choice its variant keys read no UBO descriptors, so a
 * descriptor bind then runs G_PROG only for texture key bits (as with
 * noubopush).  G4VK_DEBUG=noubopush never pushes.
 * ------------------------------------------------------------------------ */

void ATTRIBUTE_NOINLINE
genX(ubo_adapt_step)(struct g4vk_cmd_buffer *cmd, bool desc)
{
   struct g4vk_ubo_adapt *a = &cmd->state.ubo_adapt;
   const uint64_t sig = desc ? genX(draw_ubo_push_sources)(cmd) : a->sig;
   uint64_t push = 0;
   if (!a->have_sig) {
      /* The recording's first source: a CURBE in either variant. */
      a->have_sig = true;
      a->sig = sig;
      a->recent[a->recent_next++ % ARRAY_SIZE(a->recent)] = sig;
   } else if (sig != a->sig) {
      bool seen = false;
      for (uint32_t i = 0; i < ARRAY_SIZE(a->recent); i++)
         seen |= a->recent[i] == sig;
      if (!seen)
         a->recent[a->recent_next++ % ARRAY_SIZE(a->recent)] = sig;
      push = seen ? UBO_ADAPT_RELOAD_NS :
                    UBO_ADAPT_NEW_NS + UBO_ADAPT_RELOAD_NS;
      a->sig = sig;
   }
   push += (uint64_t)a->pend_rewrites * UBO_ADAPT_REWRITE_NS;
   a->push_ns = a->push_ns - (a->push_ns >> 3) + push;
   a->pull_ns = a->pull_ns - (a->pull_ns >> 3) +
                a->pend_verts * UBO_ADAPT_VERT_NS;
   a->switch_ns = a->switch_ns - (a->switch_ns >> 3) +
                  (uint64_t)a->switches * UBO_ADAPT_SWITCH_NS;
   a->pend_verts = 0;
   a->pend_rewrites = 0;
   a->switches = 0;
   const uint64_t keep = a->pull_ns + a->switch_ns;
   if (!a->pull && a->push_ns > 2 * keep) {
      a->pull = true;
      g4vk_stat_cmd(cmd, ubo_adapt_flips, 1);
   } else if (a->pull && 2 * a->push_ns < keep) {
      a->pull = false;
      g4vk_stat_cmd(cmd, ubo_adapt_flips, 1);
   }
}
