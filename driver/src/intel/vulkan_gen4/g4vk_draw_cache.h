/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * What a command buffer keeps between draws (struct g4vk_cmd_buffer::state):
 * the adaptive UBO push estimates, the emitted 3D state, the program and
 * binding caches, and the dirty tracking.  Only the draw path reads and
 * writes it; the rest of the driver resets it and sets the dirty bits.
 *
 * Included by g4vk_private.h only, after the limits and the descriptor,
 * vertex and index binding structs that it uses.
 */

#ifndef G4VK_DRAW_CACHE_H
#define G4VK_DRAW_CACHE_H

/* Adaptive UBO push (genX_draw_ubo.c "Adaptive UBO push"), per command buffer,
 * reset at every recording.  Costs in ns.
 */
struct g4vk_ubo_adapt {
   /* The shaders bound have UBO push candidates and the choice is on. */
   bool active;
   /* Mode for small draws: pull.  Big draws always push. */
   bool pull;
   /* The draw being prepared uses the pull variants by this choice (read by
    * ubo_push_mask; changing it sets G4VK_DIRTY_DESC).
    */
   bool cur_pull;
   /* The previous candidate draw was big (class changes cost a switch). */
   bool last_big;
   /* sig holds a source of this recording (the first one costs nothing:
    * a recording's first draw writes a CURBE in either variant).
    */
   bool have_sig;
   /* Source signature of the last small draw after a descriptor change,
    * and the last few distinct ones (a source seen again costs a CURBE
    * reload, not a new CURBE: emit_curbe's MRU).
    */
   uint64_t sig;
   uint64_t recent[4];
   uint32_t recent_next;
   uint32_t switches;          /* class changes since the last fold */
   uint64_t pend_verts;        /* small-draw vertices since the last fold */
   /* Small draws since the last fold whose push constants changed: each
    * needs a new CURBE, which under the push holds a new copy of the
    * pushed ranges.
    */
   uint32_t pend_rewrites;
   uint64_t push_ns, pull_ns, switch_ns;   /* decayed estimates */
};

/* The 3D state the last draw left in the batch, for the draw state cache
 * (genX_draw_emit.c): the offsets in the current state BO of the last emitted
 * copy of each group and, for the compare, the packed bytes and relocation
 * targets.  A group is known only while its G4VK_EMIT_* bit is set in
 * @valid; g4vk_cmd_buffer_invalidate_gfx() clears them all.
 */
#define G4VK_EMIT_PSP         (1u << 0)   /* pointers, URB_FENCE, CS_URB,
                                           * CONSTANT_BUFFER */
#define G4VK_EMIT_BTP         (1u << 1)
#define G4VK_EMIT_VP          (1u << 2)
#define G4VK_EMIT_UNITS       (1u << 3)
#define G4VK_EMIT_CURBE       (1u << 4)
/* Earlier CURBE contents kept for reuse (g4vk_gfx_emitted::curbe_mru). */
#define G4VK_CURBE_MRU        4
#define G4VK_EMIT_CC_COLOR    (1u << 5)
#define G4VK_EMIT_BIAS_CLAMP  (1u << 6)
#define G4VK_EMIT_VE          (1u << 7)
#define G4VK_EMIT_VB          (1u << 8)
#define G4VK_EMIT_IB          (1u << 9)

/* One packed state structure: its dwords and the relocations in it (dword
 * index with bit 7 the write flag, target, delta), in the order they were
 * recorded.  ndw 0: no copy to compare with.  Bytes alone are not enough:
 * two kernel BOs that were never submitted both have presumed offset 0.
 * presumed: the address each relocation's dword was packed with (low 32
 * bits; read by checkdirty only, which compares the dwords without it).
 */
#define G4VK_PACKED_MAX_DWORDS 12
#define G4VK_PACKED_MAX_RELOCS 4
struct g4vk_packed {
   uint32_t dw[G4VK_PACKED_MAX_DWORDS];
   struct g4vk_bo *target[G4VK_PACKED_MAX_RELOCS];
   uint32_t delta[G4VK_PACKED_MAX_RELOCS];
   uint32_t presumed[G4VK_PACKED_MAX_RELOCS];
   uint8_t reloc_dw[G4VK_PACKED_MAX_RELOCS];
   uint8_t nreloc, ndw;
};

struct g4vk_urb_key {
   uint32_t nr[5], vsize, sfsize, csize;
   /* PIPELINED_POINTERS Clip Enable off (a RECTLIST clear). */
   uint32_t no_clip;
};

/* One VERTEX_BUFFER_STATE as packed: everything the packet encodes. */
struct g4vk_vb_key {
   struct g4vk_bo *bo;
   uint64_t offset;
   uint32_t pitch;
   uint32_t max_index;
   bool inst;
};

struct g4vk_gfx_emitted {
   uint32_t valid;                  /* G4VK_EMIT_* */
   /* Offsets in cmd->state_bo of the last committed copy, and the copy:
    * the three viewports (SF, CLIP, CC, G4VK_EMIT_VP) and the six units
    * (VS, GS, CLIP, SF, WM, CC, G4VK_EMIT_UNITS).
    */
   uint32_t vp_off[3], unit_off[6];
   struct g4vk_packed vp[3], unit[6];
   uint32_t vs_bt, fs_bt;           /* last BINDING_TABLE_POINTERS */
   /* The pointed-at URB layout and CURBE size (G4VK_EMIT_PSP). */
   struct g4vk_urb_key urb;
   /* Last CURBE contents, curbe_len units of 16 dwords (G4VK_EMIT_CURBE). */
   uint32_t curbe, curbe_len;
   uint32_t curbe_data[32 * 16];
   /* Earlier CURBE contents of this epoch (genX_draw_emit.c emit_curbe): a
    * draw whose contents equal one of them points CONSTANT_BUFFER at it
    * instead of writing a new copy.  Valid while epoch equals
    * bind_cache.epoch (g4vk_cmd_buffer_invalidate_gfx: one state BO, one
    * execbuf); round-robin replacement.
    */
   struct {
      uint64_t epoch;                 /* 0: never filled */
      uint32_t offset, len;
      uint32_t data[32 * 16];
   } curbe_mru[G4VK_CURBE_MRU];
   uint32_t curbe_mru_next;
   float blend_constants[4];        /* G4VK_EMIT_CC_COLOR */
   float bias_clamp;                /* G4VK_EMIT_BIAS_CLAMP */
   /* Packed 3DSTATE_VERTEX_ELEMENTS: header + 2 dwords per element, up to
    * MESA_VK_MAX_VERTEX_ATTRIBUTES (32) plus the two system-value elements.
    */
   uint32_t ve_dw[1 + 2 * 34], ve_len;
   /* Application vertex buffers the batch holds (vb_mask, by binding up
    * to MESA_VK_MAX_VERTEX_BINDINGS, 32), with the values they were packed
    * with.  The draw-parameter buffer (VB 16) is not cached.
    */
   struct g4vk_vb_key vb[32];
   uint32_t vb_mask;
   struct g4vk_ib_binding ib;       /* G4VK_EMIT_IB */
   bool ib_restart;
};

/* ---- Program signature cache (genX_draw_programs.c) ---------------------
 *
 * Every input of the VS/FS variant and CLIP/SF kernel keys, except the
 * descriptor contents (the descriptor words of struct g4vk_prog_inputs,
 * g4vk_prog_key.h) and what is immutable for the life of a shader (its NIR
 * and bind map).  The keys are built from it (g4vk_prog_key.c), so a key
 * cannot depend on something the cache does not compare.  Filled after a
 * memset, so that a memcmp compares it; fields a draw's programs do not
 * depend on are left zero (genX_draw_programs.c gather_inputs).
 */
struct g4vk_prog_sig {
   const struct g4vk_shader *vs, *fs;
   /* Their serials: application entries outlive a recording (perf-frame),
    * and a destroyed shader's address may come back for a new one.
    */
   uint64_t vs_serial, fs_serial;
   uint32_t reduced;              /* enum mesa_prim */
   uint32_t polygon_mode;         /* VkPolygonMode */
   uint32_t cull_mode;            /* VkCullModeFlags */
   uint32_t rt_valid;             /* FS slots with a bound attachment */
   uint32_t internal_swizzle;     /* only with internal_tex */
   /* Only for unfilled triangles with depth bias and a depth aspect. */
   uint32_t ds_format;            /* VkFormat */
   float bias_constant, bias_slope, bias_clamp;
   float vp_width, vp_height, min_depth, max_depth;
   uint8_t internal_tex;          /* internal_tex_ss != 0 */
   uint8_t front_ccw, flip_y;     /* flip_y: viewport height < 0 */
   uint8_t depth_bias;
   uint8_t depth_test, depth_write, stencil_test, stencil_write;
   uint8_t has_depth, has_stencil;
   uint8_t samples, sample_mask, alpha_to_coverage, statistics;
   uint8_t ubo_push[2];           /* g4vk_vs_key/g4vk_fs_key::ubo_push */
};

/* Storage for one struct draw_programs (genX_draw.h; the size is checked
 * in genX_draw_programs.c).
 */
#define G4VK_PROG_CACHE_PROGRAMS_QWORDS 16

/* Application entries, and the most descriptor words one holds (the
 * textures and samplers of both stages, see below).
 */
#define G4VK_PROG_CACHE_APP_ENTRIES 8
#define G4VK_PROG_DESC_WORDS        32

struct g4vk_prog_cache_entry {
   bool valid;
   /* Application entries: the @ndesc descriptor words
    * (struct g4vk_prog_inputs), and the LRU stamp.
    */
   uint32_t ndesc;
   uint32_t lru;
   struct g4vk_prog_sig sig;
   uint64_t programs[G4VK_PROG_CACHE_PROGRAMS_QWORDS];
   uint64_t desc[G4VK_PROG_DESC_WORDS];
};

/* Entries for application draws (the last G4VK_PROG_CACHE_APP_ENTRIES
 * signatures, least recently used replaced), one for
 * internal draws (clears, resolves, blits, depth/stencil copies), so that
 * an internal draw between two application draws does not evict an
 * application entry.
 *
 * The entries stay valid across recordings.  An application entry hits only
 * for the same shaders (by serial; a destroyed shader's address may be
 * reused, its serial never is), equal samplers (by serial) and equal values
 * of everything else the variants depend on (signature and descriptor
 * words, g4vk_prog_key.h); the variants it names belong to those shaders,
 * which are alive while a draw binds them, and the CLIP/SF kernels to the
 * device.  An entry of a destroyed shader is never dereferenced, only
 * compared and replaced.  The internal entry names only device-owned
 * objects (the internal shaders, their variants and the device's CLIP/SF
 * kernels, all freed with the device) and state the signature holds.
 */
struct g4vk_prog_cache {
   uint32_t clock;
   struct g4vk_prog_cache_entry app[G4VK_PROG_CACHE_APP_ENTRIES];
   struct g4vk_prog_cache_entry internal;
};

/* ---- End of the program signature cache --------------------------------- */

/* ---- Binding cache (genX_draw_bindings.c, package D) ---------------------
 *
 * The binding tables, resource SURFACE_STATEs and sampler arrays of recent
 * application draws, per stage, and their render-target SURFACE_STATEs.
 * Everything they point at lives in the current state BO of the current
 * execbuf: an entry is valid only while its @epoch equals the cache's,
 * which g4vk_cmd_buffer_invalidate_gfx() bumps (reset, split, state-BO
 * switch, render context, STATE_BASE_ADDRESS, framebuffer emission).
 * Internal draws (clears, resolves, blits, depth/stencil copies) neither
 * look up nor store entries.
 */
#define G4VK_BIND_CACHE_ENTRIES 8     /* per stage */
#define G4VK_BIND_CACHE_TABLES  2     /* FS binding tables per entry */
#define G4VK_RT_CACHE_ENTRIES   4
/* Stages with more surfaces, or whose sets have more dynamic offsets, are
 * not cached (every command buffer carries the cache, also secondaries:
 * kept small).
 */
#define G4VK_BIND_CACHE_SURFACES 16
#define G4VK_BIND_CACHE_DYN      16

/* Everything a stage's resource SURFACE_STATEs and sampler array are made
 * from, besides immutable objects: the shader (its bind map), the bound
 * sets the bind map refers to with their serials (contents) and dynamic
 * offsets, and the layer of input attachments under multiview (layer
 * offset + 1, else 0).  Built after a memset of everything before @dyn;
 * @dyn holds @ndyn offsets, the used sets' in set order.
 */
struct g4vk_bind_key {
   const struct g4vk_shader *shader;
   uint32_t layer;
   uint32_t ndyn;
   struct {
      const struct g4vk_descriptor_set *set;
      uint64_t serial;
   } sets[G4VK_MAX_SETS];
   uint32_t dyn[G4VK_BIND_CACHE_DYN];
};

struct g4vk_bind_cache_entry {
   uint64_t epoch;                  /* 0: never filled */
   uint32_t lru;
   struct g4vk_bind_key key;
   /* Offsets in the state BO: SURFACE_STATE by surface slot, the sampler
    * array (0: none); buffer sizes by surface slot.
    */
   uint32_t ss[G4VK_BIND_CACHE_SURFACES];
   uint32_t sizes[G4VK_BIND_CACHE_SURFACES];
   uint32_t samp;
   /* Binding tables written with these surfaces, most recent first: for
    * the FS with the render-target surfaces of rt_id (0: no render-target
    * slots, and the VS).  bt 0: none.
    */
   struct {
      uint64_t rt_id;
      uint32_t bt;
   } tables[G4VK_BIND_CACHE_TABLES];
};

/* The inputs of the render-target SURFACE_STATEs: they are packed from it
 * alone (genX_draw_bindings.c rt_key, pack_rt_surface).  Filled after a
 * memset (memcmp).  Layers include the rendering's layer offset.
 */
struct g4vk_rt_key {
   struct {
      const struct g4vk_image *image;   /* NULL: a null surface */
      uint32_t format, level, layer;
      uint8_t write_mask, blend_enable;
      uint8_t pad[2];
   } rt[G4VK_MAX_RTS];
   /* Null surfaces: the depth buffer as emitted (a redirected layer's
    * temporary), and without one the size of the rendering.
    */
   const struct g4vk_image *ds_image;
   uint32_t ds_level, ds_layer;
   uint32_t width, height, samples;
   uint8_t count, dual_src, logic_op;
};

struct g4vk_rt_cache_entry {
   uint64_t epoch;
   uint64_t id;                     /* unique within the command buffer */
   uint32_t lru;
   struct g4vk_rt_key key;
   uint32_t ss[G4VK_MAX_RTS];
};

/* Sampler sharing (genX_draw_bindings.c emit_samplers): a SAMPLER_STATE
 * array written in this epoch, by its contents: the packed dwords with
 * Border Color Pointer 0, and the border colour of each entry.
 */
#define G4VK_SAMP_CACHE_ENTRIES 4
#define G4VK_SAMPLER_STATE_DWORDS 4   /* GENX(SAMPLER_STATE_length) */
struct g4vk_samp_key {
   uint32_t count;
   uint32_t dw[G4VK_MAX_STAGE_SAMPLERS * G4VK_SAMPLER_STATE_DWORDS];
   uint32_t border[G4VK_MAX_STAGE_SAMPLERS][4];   /* float bits */
};

struct g4vk_samp_cache_entry {
   uint64_t epoch;
   uint32_t lru;
   uint32_t off;                    /* the array in the state BO */
   struct g4vk_samp_key key;        /* count entries used */
   /* checkdirty: where the array and its border colours were written. */
   const struct g4vk_batch_bo *state_bo;
   uint32_t bc_off[G4VK_MAX_STAGE_SAMPLERS];
};

struct g4vk_bind_cache {
   uint64_t epoch;
   uint64_t rt_ids;                 /* the last id handed out */
   uint32_t clock;                  /* LRU stamps */
   struct g4vk_bind_cache_entry stage[2][G4VK_BIND_CACHE_ENTRIES];
   struct g4vk_rt_cache_entry rt[G4VK_RT_CACHE_ENTRIES];
   struct g4vk_samp_cache_entry samp[G4VK_SAMP_CACHE_ENTRIES];
};

/* ---- End of the binding cache ------------------------------------------- */

/* ---- Dirty tracking of the draw path (genX_draw_state.c) -----------------
 *
 * Inputs of an application draw that changed since the last one, set by
 * the recording entry points that change them (compare-and-set: setting the
 * value already in force sets nothing).  The dynamic graphics state has its
 * own dirty bits (vk_dynamic_graphics_state::dirty, compare-and-set in the
 * runtime); a rendering change shows as state.fb_emitted false.  The draw
 * path clears both after reading them.  G4VK_DIRTY_BATCH: the emitted 3D
 * state was forgotten (g4vk_cmd_buffer_invalidate_gfx) or overwritten by an
 * internal draw; G4VK_DIRTY_ALL: nothing derived yet (recording start).
 */
#define G4VK_DIRTY_SHADERS   (1u << 0)   /* state.vs, state.fs */
#define G4VK_DIRTY_DESC      (1u << 1)   /* state.desc: sets, serials, offsets */
#define G4VK_DIRTY_PUSH      (1u << 2)   /* state.push */
#define G4VK_DIRTY_VB        (1u << 3)   /* state.vb */
#define G4VK_DIRTY_IB        (1u << 4)   /* state.ib */
#define G4VK_DIRTY_STATS     (1u << 5)   /* state.occlusion_active != 0 */
#define G4VK_DIRTY_BATCH     (1u << 6)
#define G4VK_DIRTY_ALL       (1u << 7)
/* The adaptive UBO push choice changed (genX_draw_ubo.c). */
#define G4VK_DIRTY_UBO_CHOICE (1u << 8)

/* Storage of the application draw context (genX_draw_internal.h struct
 * app_draw; the size is checked there).
 */
#define G4VK_DRAW_CTX_QWORDS 640

/* The pipeline dynamic state in force (g4vk_shader.c
 * g4vk_cmd_set_dynamic_graphics_state).  A pipeline bind copies the
 * pipeline's static state into the command buffer's dynamic state; the
 * runtime's copy compares every field the pipeline sets.  Kept here:
 * - applied: the last two pipelines' states applied, each with the dirty
 *   bits seen since (touched).  While no bit of what it sets is touched,
 *   its values are in force and binding it again changes nothing.
 * - delta: for a bind of @to while @from is in force (and @to sets
 *   nothing @from does not), a copy of @to's state whose set mask holds
 *   only the bits that bind changed; applying it gives what the full copy
 *   gives.
 * - pending: dirty bits moved out of the runtime's dirty set at a bind, so
 *   that a change after it is seen even when its bit was already set; the
 *   draw path merges them back (g4vk_cmd_dyn_fold).
 * Pipelines are told apart by address: a pipeline bound in a recording
 * stays alive while the recording is valid.  Reset with the recording.
 */
#define G4VK_DYN_APPLIED 2
#define G4VK_DYN_DELTAS  4

struct g4vk_dyn_applied {
   const struct vk_dynamic_graphics_state *src;   /* NULL: none */
   BITSET_DECLARE(touched, MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX);
};

struct g4vk_dyn_delta {
   const struct vk_dynamic_graphics_state *from, *to;   /* NULL: free */
   uint32_t lru;
   struct vk_dynamic_graphics_state d;
};

struct g4vk_dyn_track {
   BITSET_DECLARE(pending, MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX);
   struct g4vk_dyn_applied applied[G4VK_DYN_APPLIED];
   struct g4vk_dyn_delta delta[G4VK_DYN_DELTAS];
   uint32_t clock;
};

/* ---- End of the dirty tracking ------------------------------------------ */

#endif /* G4VK_DRAW_CACHE_H */
