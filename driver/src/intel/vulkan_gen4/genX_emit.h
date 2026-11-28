/* Copyright © 2026 g4vk contributors
 * Copyright © 2019 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_genx_macros.h.
 *
 * genxml packing glue shared by the genX_*.c files (compiled with
 * -DGFX_VERx10=45).  Include last: genX_pack.h defines short macros such as
 * "Vertex" and "State" that clash with ordinary identifiers.
 *
 * An address field is a struct g4vk_address.  Packing one records a
 * relocation for the dword being written, which must lie in the current
 * batch BO or the current state BO (g4vk_cmd_buffer_reloc), and writes the
 * target's presumed address plus the offset and the other bits of that
 * dword.  A NULL BO is an absolute value (General State Base Address is 0,
 * so absolute values are graphics addresses).
 */

#ifndef GENX_EMIT_H
#define GENX_EMIT_H

#include "g4vk_private.h"

#include "genxml/gen_macros.h"

#if GFX_VERx10 != 45
#error "only Gen4.5 is supported"
#endif

static inline uint64_t
__gen_combine_address(struct g4vk_cmd_buffer *cmd, void *location,
                      struct g4vk_address addr, uint32_t delta)
{
   if (addr.bo == NULL)
      return addr.offset + delta;

   return g4vk_cmd_buffer_reloc(cmd, location, addr.bo,
                                (uint32_t)addr.offset + delta, addr.write);
}

#define __gen_address_type struct g4vk_address
#define __gen_user_data struct g4vk_cmd_buffer

#include "genxml/genX_pack.h"

static inline struct g4vk_address
g4vk_ro(struct g4vk_bo *bo, uint64_t offset)
{
   return (struct g4vk_address) { .bo = bo, .offset = offset };
}

static inline struct g4vk_address
g4vk_rw(struct g4vk_bo *bo, uint64_t offset)
{
   return (struct g4vk_address) { .bo = bo, .offset = offset, .write = true };
}

static inline struct g4vk_address
g4vk_abs(uint64_t value)
{
   return (struct g4vk_address) { .offset = value };
}

/* An address in the current state BO. */
static inline struct g4vk_address
g4vk_state_addr(struct g4vk_cmd_buffer *cmd, uint32_t offset)
{
   return g4vk_ro(cmd->state_bo->bo, offset);
}

/* Two levels, so that GENX(x) is expanded before the token pasting. */
#define __genxml_cmd_length(cmd) cmd ## _length
#define __genxml_cmd_header(cmd) cmd ## _header
#define __genxml_cmd_pack(cmd) cmd ## _pack

/* Emits a command into the batch: g4vk_emit(cmd, GENX(X), x) { x.F = v; } */
#define g4vk_emit(cmd, struct_name, name)                                   \
   for (struct struct_name name = { __genxml_cmd_header(struct_name) },     \
        *_dst = (void *)g4vk_cmd_buffer_emit_dwords(                        \
           cmd, __genxml_cmd_length(struct_name));                          \
        _dst != NULL;                                                       \
        ({ __genxml_cmd_pack(struct_name)(cmd, (void *)_dst, &name);        \
           _dst = NULL; }))

/* Packs a structure in place (e.g. into a state BO allocation). */
#define g4vk_pack(cmd, struct_name, dst, name)                              \
   for (struct struct_name name = { 0 },                                    \
        *_dst = (void *)(dst);                                              \
        _dst != NULL;                                                       \
        ({ __genxml_cmd_pack(struct_name)(cmd, (void *)_dst, &name);        \
           _dst = NULL; }))

/* Allocates and packs a state structure in the current state BO, which
 * the caller has reserved space in; *(offset) receives its offset.
 */
#define g4vk_state(cmd, struct_name, alignment, offset, name)               \
   for (struct struct_name name = { 0 },                                    \
        *_dst = g4vk_cmd_buffer_state_alloc(                                \
           cmd, __genxml_cmd_length(struct_name) * 4, alignment, offset);   \
        _dst != NULL;                                                       \
        ({ __genxml_cmd_pack(struct_name)(cmd, (void *)_dst, &name);        \
           _dst = NULL; }))

/* perf-frame2: whether a flush that repeats the one just before it is left
 * out: by default, unless G4VK_DEBUG=noflushtrim; @experiment (an x* bit,
 * or 0) also leaves it out under noflushtrim, as before.
 */
static inline bool
g4vk_flush_trim(uint64_t experiment)
{
   return (g4vk_debug & experiment) ||
          likely(!(g4vk_debug & G4VK_DEBUG_NOFLUSHTRIM));
}

/* MI_FLUSH: flushes the render cache (not inhibited) and, with
 * @invalidate, the state and instruction caches.  On Gen4 this is also how
 * the BLT engine and the 3D pipeline are serialised (docs/research/07 D10).
 */
static inline void
g4vk_emit_mi_flush(struct g4vk_cmd_buffer *cmd, bool invalidate)
{
   /* G4VK_DEBUG=xflushdedup (experiment, off by default): an MI_FLUSH right
    * after one with at least its invalidation, nothing in between, is
    * left out.
    */
   const bool dedup = unlikely(g4vk_debug & G4VK_DEBUG_XFLUSHDEDUP);
   if (dedup && cmd->current != NULL &&
       cmd->state.flush_at.batch == cmd->current &&
       cmd->state.flush_at.used == cmd->current->used &&
       (cmd->state.flush_at.invalidate || !invalidate))
      return;
   g4vk_emit(cmd, GENX(MI_FLUSH), flush) {
      flush.StateInstructionCacheInvalidate = invalidate;
      flush.RenderCacheFlushInhibit = false;
   }
   g4vk_stat_cmd(cmd, mi_flushes, 1);
   if (dedup && cmd->current != NULL) {
      cmd->state.flush_at.batch = cmd->current;
      cmd->state.flush_at.used = cmd->current->used;
      cmd->state.flush_at.invalidate = invalidate;
   }
}

/* Invalidates the texture (sampler) cache.  On the G45 MI_FLUSH does not:
 * crocus uses PIPE_CONTROL's Texture Cache Flush Enable on G4X
 * (crocus_emit_raw_pipe_control), and the kernel's G4X flush between
 * batches (MI_FLUSH | MI_INVALIDATE_ISP) leaves it alone too.  Every read
 * through the sampler (sampled images, texel buffers, the FS's UBO and
 * storage-buffer pulls) could otherwise return lines another batch, or
 * another process, left for the same graphics address (measured,
 * dEQP-VK.memory.pipeline_barrier.graphics.host_write_uniform_buffer.* and
 * glsl.struct.uniform.struct_array_dynamic_index_fragment).  A 3D command:
 * only after PIPELINE_SELECT.
 */
static inline void
g4vk_emit_texture_cache_invalidate(struct g4vk_cmd_buffer *cmd)
{
   g4vk_emit(cmd, GENX(PIPE_CONTROL), pc) {
      pc.TextureCacheFlushEnable = true;
   }
}

#endif /* GENX_EMIT_H */
