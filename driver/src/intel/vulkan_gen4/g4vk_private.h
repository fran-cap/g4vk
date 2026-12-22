/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_private.h.
 *
 * Unofficial Vulkan driver for Intel Gen4.5 (G4X / GM45) graphics.
 * Milestone M4: graphics pipelines through the common runtime (vk_shader),
 * VS/FS compiled per state-derived elk key at draw time, Gen4 unit state,
 * one colour attachment plus packed depth/stencil, descriptors (UBOs,
 * sampled images, samplers) through per-stage binding tables, push
 * constants through CURBE, BLT copies, X11 swapchains through the common
 * WSI code.  See STATUS.md for what is refused.
 */

#ifndef G4VK_PRIVATE_H
#define G4VK_PRIVATE_H

#include <stdbool.h>
#include <stdint.h>

#include "dev/intel_device_info.h"
#include "isl/isl.h"
#include "util/hash_table.h"
#include "util/list.h"
#include "util/log.h"
#include "util/simple_mtx.h"
#include "util/u_dynarray.h"

#include "vk_buffer.h"
#include "vk_buffer_view.h"
#include "vk_command_buffer.h"
#include "vk_descriptor_set_layout.h"
#include "vk_device.h"
#include "vk_device_memory.h"
#include "vk_graphics_state.h"
#include "vk_image.h"
#include "vk_instance.h"
#include "vk_log.h"
#include "vk_sync_timeline.h"
#include "vk_physical_device.h"
#include "vk_query_pool.h"
#include "vk_queue.h"
#include "vk_sampler.h"
#include "vk_shader.h"
#include "vk_sync.h"
#include "wsi_common.h"

#include "compiler/spirv/nir_spirv.h"
#include "compiler/elk/elk_compiler.h"

#include "g4vk_bo.h"
#include "g4vk_nir_tex.h"
#include "g4vk_stats.h"

struct pipe_context;
struct pipe_screen;
#include "g4vk_entrypoints.h"

/* util_dynarray_append() cannot report allocation failure; this can. */
#define g4vk_dynarray_push(buf, type, v) ({                     type *__p = util_dynarray_grow(buf, type, 1);                if (__p != NULL)                                                *__p = (v);                                               __p != NULL;                                              })

/* vk_errorf() is silent in release builds unless debug logging is enabled
 * on the instance; failures the user must see also go to mesa_loge().
 */
#define g4vk_loud_errorf(obj, error, fmt, ...)                          (mesa_loge("g4vk: " fmt, ##__VA_ARGS__),                            vk_errorf(obj, error, fmt, ##__VA_ARGS__))

#define G4VK_API_VERSION VK_MAKE_API_VERSION(0, 1, 1, VK_HEADER_VERSION)

#define G4VK_MAX_MEMORY_TYPES 2
#define G4VK_MAX_MEMORY_HEAPS 1

/* Must match get_properties() (maxPerSetDescriptors). */
#define G4VK_MAX_PER_SET_DESCRIPTORS 1024

struct intel_batch_decode_ctx;
struct intel_vue_map;
struct elk_compiler;
struct nir_shader;

struct g4vk_instance {
   struct vk_instance vk;
};

VK_DEFINE_HANDLE_CASTS(g4vk_instance, vk.base, VkInstance,
                       VK_OBJECT_TYPE_INSTANCE)

struct g4vk_memory_type {
   VkMemoryPropertyFlags property_flags;
   uint32_t heap_index;
};

struct g4vk_physical_device {
   struct vk_physical_device vk;

   struct g4vk_instance *instance;
   struct intel_device_info info;
   struct isl_device isl_dev;
   struct elk_compiler *compiler;

   /* Render node used for queries; owned by the physical device. */
   int local_fd;
   char path[64];

   bool has_master;
   int64_t master_major, master_minor;
   bool has_local;
   int64_t local_major, local_minor;

   uint64_t gtt_size;

   /* The kernel honours I915_GEM_SET_TILING(X) (g4vk_probe_set_tiling):
    * native swapchain images may be X-tiled (g4vk_image.c), unless
    * G4VK_DEBUG=linearscanout.
    */
   bool scanout_x_tiled;

   struct {
      uint32_t type_count;
      struct g4vk_memory_type types[G4VK_MAX_MEMORY_TYPES];
      uint32_t heap_count;
      VkMemoryHeap heaps[G4VK_MAX_MEMORY_HEAPS];
      /* Bytes of BO memory allocated from each heap by every VkDevice of
       * this physical device (g4vk_AllocateMemory); atomic.
       */
      uint64_t heap_used[G4VK_MAX_MEMORY_HEAPS];
   } memory;

   uint8_t pipeline_cache_uuid[VK_UUID_SIZE];
   uint8_t driver_uuid[VK_UUID_SIZE];
   uint8_t device_uuid[VK_UUID_SIZE];

   struct vk_sync_type sync_syncobj_type;
   /* The runtime's syncobj type as vk_drm_syncobj_get_type made it, whose
    * operations the overrides in sync_syncobj_type wrap (perf-frame3,
    * g4vk_queue.c "Binary syncobjs").
    */
   struct vk_sync_type syncobj_base;
   struct vk_sync_timeline_type sync_timeline_type;
   const struct vk_sync_type *sync_types[3];

   struct wsi_device wsi_device;

   /* llvmpipe screen for compute on the CPU (g4vk_compute.c), created on
    * first use under cpu_mtx.
    */
   simple_mtx_t cpu_mtx;
   struct pipe_screen *cpu_screen;
};

VK_DEFINE_HANDLE_CASTS(g4vk_physical_device, vk.base, VkPhysicalDevice,
                       VK_OBJECT_TYPE_PHYSICAL_DEVICE)

/* One execbuf being built (g4vk_queue.c).  Zero-initialised is empty. */
struct g4vk_execbuf {
   struct g4vk_device *device;
   uint64_t serial;

   struct util_dynarray objects;   /* struct drm_i915_gem_exec_object2 */
   struct util_dynarray bos;       /* struct g4vk_bo * */
   struct util_dynarray relocs;    /* struct drm_i915_gem_relocation_entry */
   struct util_dynarray fences;    /* struct drm_i915_gem_exec_fence */
};

struct g4vk_queue {
   struct vk_queue vk;

   /* Submission storage, reused by every submission (the queue is
    * externally synchronised) and freed by g4vk_queue_finish_exec().
    */
   struct g4vk_execbuf exec;
   struct util_dynarray units;     /* one per execbuf, g4vk_queue.c */

   /* UBO range push (g4vk_queue.c run_ubo_pushes): the source ranges whose
    * cache lines the copies of the current segment have flushed already,
    * by a hash of (BO, offset, size); an entry counts only while its stamp
    * is ubo_flush_stamp, which every segment's copies advance.
    */
   struct {
      const struct g4vk_bo *bo;
      uint64_t offset;
      uint32_t copy;
      uint32_t stamp;
   } ubo_flushed[64];
   uint32_t ubo_flush_stamp;
};

/* ------------------------------------------------------------------------
 * Compiled kernels.  A variant is one elk compilation for one key; the
 * kernels are suballocated from the device's kernel heap BOs (KSP is a
 * relocated graphics address on Gen4, docs/research/07 A12, with General
 * State Base Address = 0; g4vk_shader.c kernel_alloc).
 * ------------------------------------------------------------------------ */

struct g4vk_variant {
   struct g4vk_bo *bo;          /* holds the kernel at @offset; mapped; a
                                 * reference of this variant's own */
   uint32_t offset;             /* 64-byte aligned */
   uint32_t program_size;
   void *prog_data;             /* elk_{vs,fs,sf,clip}_prog_data, ralloc */
   void *key;                   /* [uint32_t size][size bytes], ralloc */

   /* VS/FS: prog_data->param, kept (elk may reorder VS uniforms). */
   uint32_t *param;

   /* VS/FS that spill: scratch for every thread of the stage. */
   struct g4vk_bo *scratch_bo;
   uint32_t scratch_per_thread;   /* bytes, power of two >= 1 KiB */

   /* VS/FS: UBO ranges pushed into CURBE (prog_data ubo_ranges with a
    * length after elk's budget; genX_draw.c "UBO range push").
    */
   uint32_t ubo_push_count;
};

/* CURBE parameter of a VS/FS: a push-constant dword at byte offset x.
 * Values below 2^16 are elk builtins (elk_param_builtin).
 */
#define G4VK_PARAM_PUSH(x)       (0x10000u | (x))
#define G4VK_PARAM_IS_PUSH(p)    (((p) & 0xffff0000u) == 0x10000u)
#define G4VK_PARAM_PUSH_OFFSET(p) ((p) & 0xffffu)
/* gl_ViewIndex of the view being drawn (multiview replay). */
#define G4VK_PARAM_VIEW_INDEX    0x20000u
/* Bytes of the storage buffer (OpArrayLength) or elements of the texel
 * buffer at stage surface slot x.
 */
#define G4VK_PARAM_BUFFER_SIZE(x)       (0x30000u | (x))
#define G4VK_PARAM_IS_BUFFER_SIZE(p)    (((p) & 0xffff0000u) == 0x30000u)
#define G4VK_PARAM_BUFFER_SIZE_SLOT(p)  ((p) & 0xffffu)

#define G4VK_MAX_SETS            4
#define G4VK_MAX_PUSH_SIZE       128
#define G4VK_MAX_DYNAMIC_BUFFERS 16

/* Per-stage binding-table layout (STATUS.md "Binding tables"):
 *
 *   FS:  [0 .. surface_start - 1] render targets 0 .. n-1, n the highest
 *        colour output location written plus one, at least 1 (null
 *        surfaces where the rendering has no attachment);
 *        [surface_start ..] the shader's surfaces in bind-map order;
 *   VS:  [0 ..] the shader's surfaces.
 *
 * A shader's surfaces are its sampled images first, then its UBOs, each
 * (set, binding, array element) once, in first-use order.  Texture
 * instructions carry the binding-table index of their image and the index
 * of their sampler in the stage's SAMPLER_STATE array; load_ubo carries the
 * binding-table index of its buffer.
 */
/* 8 RTs + 16 sampled images + 4 storage images + 12 UBOs + 4 SSBOs = 44
 * at the per-stage limits; the binding-table index is 8 bits.  Entries
 * that elk's sampler key covers (textures, ELK_MAX_SAMPLERS) are allocated
 * first and must stay below 32.
 */
#define G4VK_MAX_STAGE_SURFACES  64
/* SAMPLER_STATE entries of a stage: one per (sampler, lookup class) plus
 * the internal one.  The classes are cube, 1D, other, and the fetch
 * classes of the texture emulation (fetch, fetch cube; g4vk_nir_lower.c
 * lower_tex): at most 16 * 5 + 1 = 81 within the claimed
 * maxPerStageDescriptorSamplers of 16.  The message's Sampler Index has 4
 * bits; entries from 16 on are reached through the header's Sampler State
 * Pointer (driver/patches/0005).
 */
#define G4VK_MAX_STAGE_SAMPLERS  96
/* Samplers of the application in one stage (maxPerStageDescriptorSamplers):
 * the slots of the per-sampler variant key (g4vk_tex_key samp/lod and the
 * unnormalized mask), shared by the entries of one sampler.
 */
#define G4VK_MAX_SAMPLER_SLOTS   16

enum g4vk_bind_kind {
   G4VK_BIND_TEXTURE,
   G4VK_BIND_UBO,
   G4VK_BIND_SAMPLER,
   /* A sampled view of an input attachment: one layer, the view's base
    * layer plus the multiview view being replayed (texelFetch at
    * gl_FragCoord, nir_lower_input_attachments).
    */
   G4VK_BIND_INPUT_ATTACHMENT,
   /* A uniform texel buffer: SURFTYPE_BUFFER of the view's format, read
    * with ld (texelFetch); out-of-range ld returns zero.
    */
   G4VK_BIND_TEXEL_BUFFER,
   /* A storage buffer read as a UBO: the same buffer SURFACE_STATE. */
   G4VK_BIND_SSBO,
};

/* g4vk_bind_entry::set of the driver's own nearest sampler, used by texel
 * fetches and size queries that have no sampler descriptor.
 */
#define G4VK_BIND_SET_INTERNAL 0xff

/* g4vk_bind_entry::flags of samplers: the texture dimensionality class of
 * the lookups that use the entry, for the Gen4 address-mode rules
 * (genX_draw.c emit_samplers).  Exactly one per entry: a sampler used with
 * several classes has one entry per class (g4vk_nir_lower.c lower_tex).
 * The driver's internal sampler (G4VK_BIND_SET_INTERNAL) has none.
 */
#define G4VK_SAMPLER_USED_CUBE   (1u << 0)
#define G4VK_SAMPLER_USED_1D     (1u << 1)
#define G4VK_SAMPLER_USED_OTHER  (1u << 2)
/* Read with ld only by the emulation (gathers, depth compares of cube and
 * array textures): NEAREST filters (pack_sampler).
 */
#define G4VK_SAMPLER_USED_FETCH  (1u << 3)
#define G4VK_SAMPLER_USED_MASK   0xfu
/* Bits 15:8 of a sampler entry's flags: its key slot (first-use order of
 * the application's samplers, < G4VK_MAX_SAMPLER_SLOTS), or
 * G4VK_SAMPLER_SLOT_NONE for the internal sampler.  The fetch-class entry
 * of a sampler shares its slot.
 */
#define G4VK_SAMPLER_SLOT_SHIFT  8
#define G4VK_SAMPLER_SLOT_NONE   0xffu

struct g4vk_bind_entry {
   uint8_t kind;        /* enum g4vk_bind_kind */
   uint8_t set;
   uint16_t binding;
   uint32_t element;    /* array element */
   uint32_t flags;
};

struct g4vk_bind_map {
   uint32_t surface_start;     /* binding-table index of surfaces[0] */
   uint32_t surface_count;
   struct g4vk_bind_entry surfaces[G4VK_MAX_STAGE_SURFACES];
   uint32_t sampler_count;
   struct g4vk_bind_entry samplers[G4VK_MAX_STAGE_SAMPLERS];
   /* Byte offset of the gl_ViewIndex uniform, UINT32_MAX if unused. */
   uint32_t view_index_offset;
   /* Buffer sizes (get_ssbo_size, texel buffer txs): the uniform dword at
    * buffer_size_offset + 4 * s is the size of surface slot s, for
    * s < buffer_size_count (G4VK_PARAM_BUFFER_SIZE).
    */
   uint32_t buffer_size_offset;
   uint32_t buffer_size_count;
   /* G4VK_SHADER_* */
   uint32_t flags;
};

/* Key slot of SAMPLER_STATE entry @entry (a texture instruction's
 * sampler_index), -1 for the internal sampler or an index out of range.
 */
static inline int
g4vk_sampler_key_slot(const struct g4vk_bind_map *map, uint32_t entry)
{
   if (entry >= map->sampler_count)
      return -1;
   const uint32_t s = (map->samplers[entry].flags >> G4VK_SAMPLER_SLOT_SHIFT) &
                      0xffu;
   return s < G4VK_MAX_SAMPLER_SLOTS ? (int)s : -1;
}

/* g4vk_bind_map::flags: the pipeline enables sample shading (FS). */
#define G4VK_SHADER_SAMPLE_SHADING (1u << 0)
/* The shader has texture operations emulated per variant with the sampler
 * state (g4vk_nir_tex.c).
 */
#define G4VK_SHADER_TEX_EMU        (1u << 1)

/* struct g4vk_tex_key and its G4VK_IB_* / G4VK_TS_* / G4VK_TX_* bits are in
 * g4vk_nir_tex.h (shared with the lowering-equivalence harness).
 */
static_assert(G4VK_TEX_KEY_SLOTS == ELK_MAX_SAMPLERS, "texture key slots");
static_assert(G4VK_TEX_KEY_LOD_SLOTS == G4VK_MAX_SAMPLER_SLOTS,
              "texture key sampler slots");
static_assert(G4VK_TEX_KEY_ENTRIES == G4VK_MAX_STAGE_SAMPLERS,
              "texture key sampler entries");

/* The draw-time VS variant key.  Hashed as bytes: memset it. */
struct g4vk_vs_key {
   struct elk_vs_prog_key elk;
   struct g4vk_tex_key tex;
   /* Varying linking: generic outputs (VARYING_SLOT_* bits) the FS of the
    * draw does not read, removed from this variant (0: none).
    */
   uint64_t drop_outputs;
   /* UBO range push: bit i set pushes g4vk_shader::ubo_cand[i] into CURBE
    * (genX_draw.c "UBO range push"); 0 pulls every UBO read.
    */
   uint8_t ubo_push;
};

/* The draw-time FS variant key: elk's key plus the state of the
 * per-variant lowering of g4vk_nir_msaa.c.  Hashed as bytes: memset it.
 */
struct g4vk_fs_key {
   struct elk_fs_prog_key elk;
   struct g4vk_tex_key tex;
   uint8_t samples;            /* of the rendering: 1 or 4 */
   uint8_t sample_mask;        /* pipeline pSampleMask, low 4 bits */
   bool per_sample;            /* gl_FragCoord at the sample position */
   bool alpha_to_coverage;
   /* Varying linking: generic inputs (bit i = VARYING_SLOT_VAR0 + i) the
    * VS writes with the same value for every vertex of a draw, read flat.
    */
   uint32_t flat_inputs;
   /* UBO range push, as g4vk_vs_key::ubo_push. */
   uint8_t ubo_push;
   /* gl_ClipDistance elements the FS clips by discard instead of the CLIP
    * kernel (g4vk_prog_fs_key_clip_discard, a VUE too large for the kernel).
    */
   uint8_t clip_discard;
};

/* g4vk_nir_lower.c: texelFetch/textureSize/textureSamples of a 4-sample
 * image on its 2W x 2H surface.
 */
const char *g4vk_nir_lower_ms_tex(nir_tex_instr *tex, bool *removed);

/* g4vk_nir_msaa.c */
bool g4vk_nir_lower_fs_msaa(nir_shader *nir, const struct g4vk_fs_key *key);

struct g4vk_variant_cache {
   simple_mtx_t lock;           /* not held during a compile */
   void *mem_ctx;
   struct hash_table *table;    /* key -> struct g4vk_variant */
   struct list_head pending;    /* compiles in progress (variant_get) */
};

struct g4vk_shader {
   struct vk_shader vk;
   /* Lowered NIR; variants are compiled from clones of it. */
   struct nir_shader *nir;
   /* Descriptors the NIR refers to, by binding-table / sampler index. */
   struct g4vk_bind_map bind;
   struct g4vk_variant_cache variants;
   /* VS: generic outputs written with one value for the whole draw
    * (g4vk_nir_vs_convergent_outputs), read flat by the FS of a draw.
    */
   uint64_t vs_convergent;
   /* UBO range push candidates (g4vk_nir_ubo_push_candidates): constant-
    * offset UBO ranges, block = binding-table index of a G4VK_BIND_UBO
    * surface, in 32-byte registers, best first.  A variant pushes the ones
    * its key selects (g4vk_vs_key::ubo_push).
    */
   struct elk_ubo_range ubo_cand[4];
   uint32_t ubo_cand_count;
   /* Unique for the device's life (g4vk_device::object_serial): the
    * program signature cache tells shaders apart by it across recordings,
    * where an address may be reused (struct g4vk_prog_sig).
    */
   uint64_t serial;
};

/* g4vk_nir_lower.c: the UBO ranges worth pushing into CURBE for @nir, at
 * most @budget 32-byte registers in all; returns their count.  The
 * budgets per stage, in 32-byte registers.
 */
#define G4VK_UBO_PUSH_VS_REGS 16
#define G4VK_UBO_PUSH_FS_REGS 8
uint32_t g4vk_nir_ubo_push_candidates(const struct nir_shader *nir,
                                      const struct g4vk_bind_map *bind,
                                      uint32_t budget,
                                      struct elk_ubo_range out[4]);

/* A compute shader (g4vk_compute.c): llvmpipe state plus the descriptor
 * table layout of its constant buffer 0.
 */
#define G4VK_CS_MAX_BINDINGS 64
#define G4VK_CS_MAX_SLOTS    256
/* llvmpipe's flat slots (PIPE_MAX_SHADER_SAMPLER_VIEWS, PIPE_MAX_SAMPLERS,
 * PIPE_MAX_SHADER_IMAGES).
 */
#define G4VK_CS_MAX_TEXTURES 128
#define G4VK_CS_MAX_SAMPLERS 32
#define G4VK_CS_MAX_IMAGES   64
#define G4VK_CS_NO_SLOT      UINT32_MAX

/* One (set, binding) a compute shader uses: its first slot in each slot
 * space it is accessed through (G4VK_CS_NO_SLOT if not), one slot per array
 * element.  A combined image/sampler has a texture and a sampler slot.
 */
struct g4vk_cs_binding {
   uint32_t set;
   uint32_t binding;
   uint32_t count;
   uint32_t slot;      /* descriptor table (UBO, SSBO) */
   uint32_t tex;       /* sampler views (sampled images, uniform texel buffers) */
   uint32_t samp;      /* sampler states */
   uint32_t img;       /* shader images (storage images, storage texel buffers) */
};

struct g4vk_cs_shader {
   struct vk_shader vk;
   /* Lowered NIR (serialised form; llvmpipe owns a clone). */
   struct nir_shader *nir;
   void *cso;
   uint32_t block[3];
   uint32_t binding_count;
   uint32_t slot_count, tex_count, samp_count, img_count;
   /* Image slots the shader may write (stores, atomics): copied back. */
   uint64_t img_written;
   struct g4vk_cs_binding bindings[G4VK_CS_MAX_BINDINGS];
};

#define G4VK_LAZY_RESET_HANDLES 4096

struct g4vk_device {
   struct vk_device vk;
   struct g4vk_physical_device *physical;

   /* llvmpipe context (g4vk_compute.c), created on first use; every use
    * holds cpu_mtx.
    */
   simple_mtx_t cpu_mtx;
   struct pipe_context *cpu_ctx;
   /* Live image views with struct g4vk_image_view::shadowed (atomic): the
    * draws look for them only while there are any.
    */
   uint32_t shadow_views;
   /* An empty compute state of cpu_ctx, launched with an empty grid after
    * each job so that llvmpipe drops the job's bindings.
    */
   void *cpu_release_cs;

   int fd;
   uint32_t context_id;

   /* MI_BATCH_BUFFER_END + MI_NOOP: the batch for submissions that carry
    * only waits and signals.
    */
   struct g4vk_bo *trivial_batch_bo;

   /* Batch, state and temporary BOs of command buffers (g4vk_bo.h). */
   struct g4vk_bo_cache bo_cache;
   /* Bytes of the idle BOs command buffers keep across a reset
    * (g4vk_cmd_buffer.c cmd_buffer_keep), atomic.
    */
   int64_t cmd_kept_bytes;
   /* perf-frame3: binary syncobjs whose reset is deferred, one bit per
    * handle below G4VK_LAZY_RESET_HANDLES (atomic), and the lock that
    * orders carrying out a deferred reset against a submission that
    * replaces the fence instead (g4vk_queue.c "Binary syncobjs").
    */
   uint64_t lazy_reset[G4VK_LAZY_RESET_HANDLES / 64];
   simple_mtx_t lazy_reset_lock;
   /* Held by g4vk_queue_submit across a submission's last execbuf and the
    * presumed-offset update after it; the destruction of a BO waits for it
    * (g4vk_bo_unref).
    */
   simple_mtx_t exec_lock;

   /* perf-frame4: adaptive fence wait (g4vk_queue.c "Adaptive wait").  Per
    * syncobj handle below G4VK_LAZY_RESET_HANDLES the CLOCK_MONOTONIC time
    * (ns) at which the execbuf that attached its current fence returned (0:
    * unknown, e.g. signalled on the CPU or imported); the running estimate
    * of the time from that return to the fence's signal; that of how late
    * the wait's timed sleeps wake up (idle-state exit); the margin around
    * the predicted signal that is polled (0: the adaptive wait is off) and
    * the longest predicted wait that takes the adaptive path.  Times and
    * the estimate are atomic (relaxed); the parameters are set at device
    * creation (G4VK_WAITSPIN, G4VK_DEBUG=nowaitspin).
    */
   int64_t sig_submit_ns[G4VK_LAZY_RESET_HANDLES];
   int64_t wait_est_ns;
   int64_t wait_wake_ns;
   /* The back-off score and the probe counter (atomic). */
   int32_t wait_miss;
   uint32_t wait_probe;
   int64_t wait_margin_ns;
   int64_t wait_max_ns;

   /* The last serial given to a shader or sampler (g4vk_shader::serial),
    * atomic; never reused.
    */
   uint64_t object_serial;

   /* The kernel heap BO new kernels are suballocated from (g4vk_shader.c
    * kernel_alloc), with its fill level; the heap holds one reference,
    * each variant one more.
    */
   struct {
      simple_mtx_t lock;
      struct g4vk_bo *bo;
      uint32_t used;
   } kernel_heap;

   /* Bumped for every execbuf; see g4vk_bo::exec_serial. */
   uint64_t exec_serial;

   /* Bumped (atomically) whenever a device-writable binding overlaps
    * memory bound to a pushable UBO (struct g4vk_mem_alias): application
    * draws that push UBO ranges choose their variants again.
    */
   uint32_t ubo_alias_gen;

   /* The driver's own command entrypoints, for primaries and for replaying
    * secondaries (vk_device::command_dispatch_table).
    */
   struct vk_device_dispatch_table cmd_dispatch;

   /* INTEL_DEBUG=bat */
   struct intel_batch_decode_ctx *decoder;

   /* Driver-supplied CLIP and SF kernels, keyed on elk_clip/sf_prog_key. */
   struct g4vk_variant_cache ff_kernels;

   /* Internal shaders for clears (g4vk_shader.c): the VS passes the
    * position through, the FS writes push-constant dwords 0-3 to RT 0
    * unconverted (so the same shader clears float and integer formats).
    */
   struct {
      struct g4vk_shader *vs;
      struct g4vk_shader *fs;
   } clear;

   /* Internal fragment shaders for depth/stencil copies (Y-tiled, so not
    * on the BLT engine): both fetch one texel of binding-table entry 1 at
    * frag_coord + push.xy.  read_fs writes (texel >> push[3]) & push[2]
    * to an integer RT 0; depth_fs writes it as depth (push[4] != 0: the
    * raw bits as a float, else (texel & push[2]) * push[3] as a float).
    */
   struct {
      /* Colour resolve of a 4-sample image's 2W x 2H surface: RT0 = the
       * average of texels 2 * (frag_coord.xy + push.xy) + {0,1}^2, or the
       * first (sample 0) if push[2] != 0.
       */
      struct g4vk_shader *resolve_fs;
      struct g4vk_shader *read_fs;
      struct g4vk_shader *depth_fs;
      /* Discards unless (texel & push[2]) != 0: one stencil bit plane. */
      struct g4vk_shader *stencil_fs;
      /* vkCmdBlitImage: RT0 = texture(t, frag_coord.xy * push.xy +
       * push.zw) of a one-level surface, returning float, int or uint
       * (enum g4vk_blit_kind).
       */
      struct g4vk_shader *blit_fs[3];
      /* Linear blits of 3D images: the float blit FS sampling two source
       * slices (textures 1 and 2) and mixing them with weight push[4].
       */
      struct g4vk_shader *blit_3d_fs;
   } copy;

   /* Fragment shader without outputs, for pipelines that have none. */
   struct g4vk_shader *empty_fs;

   struct g4vk_queue queue;

   /* G4VK_PERF counters (g4vk_stats.h). */
   struct g4vk_device_stats stats;
};

VK_DEFINE_HANDLE_CASTS(g4vk_device, vk.base, VkDevice,
                       VK_OBJECT_TYPE_DEVICE)

/* Device-writable ranges of an allocation for the UBO range push
 * (genX_draw.c "UBO range push", g4vk_memory.c): byte ranges bound to an
 * image or to a buffer the device can write (TRANSFER_DST, STORAGE_BUFFER,
 * STORAGE_TEXEL_BUFFER usage), never removed.  More ranges than the array
 * holds merge into their hull.  @gen is bumped when a new device-writable
 * binding overlaps the hull of the ranges bound to pushable buffers
 * (push_lo, push_hi), and the device's ubo_alias_gen with it.
 */
#define G4VK_MEM_DW_RANGES 8
struct g4vk_mem_alias {
   simple_mtx_t lock;
   uint32_t gen;                    /* atomic reads */
   uint32_t count;
   uint64_t start[G4VK_MEM_DW_RANGES], end[G4VK_MEM_DW_RANGES];
   uint64_t push_lo, push_hi;       /* push_lo >= push_hi: none */
   bool all;                        /* exported: every byte */
};

struct g4vk_device_memory {
   struct vk_device_memory vk;
   struct g4vk_bo *bo;
   struct g4vk_mem_alias alias;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_device_memory, vk.base, VkDeviceMemory,
                               VK_OBJECT_TYPE_DEVICE_MEMORY)

struct g4vk_buffer {
   struct vk_buffer vk;

   /* Set by vkBindBufferMemory2; not owned. */
   struct g4vk_bo *bo;
   uint64_t offset;
   struct g4vk_device_memory *mem;
   /* UBO range push (g4vk_buffer_ubo_pushable): no usage lets the device
    * write the buffer and, as of @alias_gen of mem->alias, no
    * device-writable binding overlaps it.  Only ever cleared once set.
    */
   bool ubo_push_ok;
   uint32_t alias_gen;
};

/* g4vk_memory.c: whether @buffer may be pushed (struct g4vk_mem_alias);
 * *@gen receives the alias generation the answer holds for.
 */
bool g4vk_buffer_ubo_pushable(struct g4vk_buffer *buffer, uint32_t *gen);
/* Whether a device-writable binding overlaps [@start, @end) of @mem. */
bool g4vk_mem_range_device_writable(struct g4vk_device_memory *mem,
                                    uint64_t start, uint64_t end);
/* Records [@start, @end) of @mem as bound to something the device can
 * write (an image, a writable buffer).
 */
void g4vk_mem_mark_device_writable(struct g4vk_device *device,
                                   struct g4vk_device_memory *mem,
                                   uint64_t start, uint64_t end);

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_buffer, vk.base, VkBuffer,
                               VK_OBJECT_TYPE_BUFFER)

/* ---- Pre-packed SURFACE_STATE (package D) --------------------------------
 *
 * The SURFACE_STATE a view always gets when a draw reads it, packed when
 * the view is created (the image or buffer is bound by then: valid usage
 * of vkCreateImageView / vkCreateBufferView for non-sparse resources), with
 * the address dword holding @delta alone.  A draw copies it and adds the
 * relocation of @bo + @delta (genX_draw_bindings.c).  NONE: packed at draw
 * time as before (the view has no usage that reaches the 3D sampler, its
 * memory is not bound, or isl would not take the format); REFUSED: every
 * draw reading the view is refused with @refusal, as the draw-time packing
 * would.
 */
enum g4vk_template_state {
   G4VK_TEMPLATE_NONE = 0,
   G4VK_TEMPLATE_PACKED,
   G4VK_TEMPLATE_REFUSED,
};

#define G4VK_TEMPLATE_DWORDS 8      /* isl ss.size is 24 bytes on Gen4 */

struct g4vk_surface_template {
   uint32_t dw[G4VK_TEMPLATE_DWORDS];
   struct g4vk_bo *bo;
   uint32_t delta;
   uint8_t state;                   /* enum g4vk_template_state */
   const char *refusal;
};

/* ---- End of pre-packed SURFACE_STATE ------------------------------------ */

struct g4vk_buffer_view {
   struct vk_buffer_view vk;
   /* As a uniform texel buffer (G4VK_BIND_TEXEL_BUFFER). */
   struct g4vk_surface_template ss;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_buffer_view, vk.base, VkBufferView,
                               VK_OBJECT_TYPE_BUFFER_VIEW)

struct g4vk_image {
   struct vk_image vk;

   /* One surface: Gen4 stores stencil packed with depth. */
   struct isl_surf surf;

   /* Set by vkBindImageMemory2; not owned. */
   struct g4vk_bo *bo;
   uint64_t offset;

   /* BC6H/BC7 (no Gen4 sampler support): @surf holds the decoded texels
    * (linear, RGBA16F or RGBA8), and the application's blocks live in
    * @block_surf (linear, the compressed format) at @block_offset in the
    * same memory.  Copies and compute read and write the blocks
    * (g4vk_image_physical_alias); every write of them is followed by a CPU
    * decode into @surf (g4vk_cmd_buffer_decode_bc).
    */
   bool bc_emulated;
   struct isl_surf block_surf;
   uint64_t block_offset;

   /* Native cube layout (g4vk_image_native_cube) only: a copy of the image
    * in the 2D-array layout, for the non-cube views of several faces or
    * levels that layout cannot address (struct g4vk_image_view::shadowed).
    * Created with the first such view, owned, freed with the image; its
    * contents are copied from the image by the draws that sample such a
    * view (genX_draw.c "Shadow copies").
    */
   simple_mtx_t shadow_lock;
   struct isl_surf shadow_surf;
   struct g4vk_bo *shadow_bo;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_image, vk.base, VkImage,
                               VK_OBJECT_TYPE_IMAGE)

struct g4vk_shadow_sync {
   const struct g4vk_image *image;
   uint32_t epoch;
};

/* @in as its 2D-array shadow (struct g4vk_image::shadow_bo), for copies
 * into it and for the surfaces of shadowed views.
 */
static inline void
g4vk_image_shadow_alias(const struct g4vk_image *in, struct g4vk_image *out)
{
   *out = *in;
   out->surf = in->shadow_surf;
   out->bo = in->shadow_bo;
   out->offset = 0;
}

/* A shallow alias of @in as copies and compute see it, @out: a 4-sample
 * image as its single-sample 2W x 2H surface (g4vk_image.c), every sample
 * alike; a BC-emulated image as its block surface.  Any other image is
 * copied unchanged.
 */
static inline void
g4vk_image_physical_alias(const struct g4vk_image *in, struct g4vk_image *out)
{
   *out = *in;
   if (in->bc_emulated) {
      out->surf = in->block_surf;
      out->offset = in->offset + in->block_offset;
      out->bc_emulated = false;
   }
   if (in->vk.samples == VK_SAMPLE_COUNT_4_BIT) {
      out->vk.extent.width *= 2;
      out->vk.extent.height *= 2;
      out->vk.samples = VK_SAMPLE_COUNT_1_BIT;
   }
}

/* What a sampled view contributes to a VS/FS variant key
 * (g4vk_prog_key.c texture_key), computed when the view is created
 * (g4vk_image_view_compute_key): the key swizzle and the G4VK_IB_TEX_* /
 * G4VK_TX_* bits, @tex for shaders without and @tex_emu for shaders with
 * G4VK_SHADER_TEX_EMU.  !valid: the view's format has no ISL format, and
 * the view adds nothing to the key.
 */
struct g4vk_view_key {
   uint32_t tex, tex_emu;
   uint16_t swizzle;
   bool valid;
};

struct g4vk_image_view {
   struct vk_image_view vk;
   /* Sampled (G4VK_BIND_TEXTURE) and as an input attachment without
    * multiview (G4VK_BIND_INPUT_ATTACHMENT; under multiview the layer
    * depends on the view being drawn and the surface is packed per draw).
    */
   struct g4vk_surface_template tex_ss, ia_ss;
   struct g4vk_view_key key;
   /* A 2D or 2D-array view of several faces or levels of a native cube
    * image: sampled from the image's 2D-array shadow (struct g4vk_image),
    * which the draws sampling it copy first.
    */
   bool shadowed;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_image_view, vk.base, VkImageView,
                               VK_OBJECT_TYPE_IMAGE_VIEW)

/* The Gen4 cube layout (isl GFX4_3D for a 2D image with
 * ISL_SURF_USAGE_CUBE_BIT; G45 PRM Vol. 1a 6.17.4.1: "stored in the same
 * way as 3D surfaces ... the depth is ... not reduced for each MIP") cannot
 * be addressed by Minimum Array Element: a face is rendered through a
 * single-image surface at its tile plus intra-tile X/Y offsets, as crocus
 * does for Gen4 cube render targets (crocus_state.c emit_surface_state,
 * adjust_surf).  Only images that g4vk_image_native_cube() names have
 * that layout.
 */
static inline bool
face_image_surf(const struct isl_device *isl_dev,
                const struct g4vk_image *image, uint32_t level,
                uint32_t layer, struct isl_surf *surf, uint64_t *offset_B,
                uint32_t *x_sa, uint32_t *y_sa)
{
   if (image->surf.dim_layout != ISL_DIM_LAYOUT_GFX4_3D ||
       image->vk.image_type == VK_IMAGE_TYPE_3D)
      return false;
   isl_surf_get_image_surf(isl_dev, &image->surf, level, layer, 0, surf,
                           offset_B, x_sa, y_sa, NULL);
   return true;
}

/* Whether @image has the native Gen4 cube layout: cube-compatible, six
 * layers of square power-of-two faces, a colour format neither integer
 * nor compressed (g4vk_CreateImage).
 */
static inline bool
g4vk_image_native_cube(const struct g4vk_image *image)
{
   return image->surf.usage & ISL_SURF_USAGE_CUBE_BIT;
}

/* A cube view of an image with the 2D-array layout (every cube-compatible
 * image but the native ones): sampled as a 2D array with the face selected
 * in the shader (g4vk_nir_tex.c, G4VK_TX_CUBE_ARRAY).
 */
static inline bool
cube_view_as_array(const struct g4vk_image_view *view)
{
   const struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   return (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
           view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
          !g4vk_image_native_cube(image);
}

/* g4vk_image.c: the SURFACE_STATE of @view sampled or, @input_attachment,
 * read as an input attachment (its first level, its base layer plus
 * @layer), packed into @ss with the address dword holding *@delta; the
 * caller adds the relocation of *@bo + *@delta.  NULL, or what is refused
 * (nothing packed then).  The same code packs the templates at view
 * creation and the surfaces packed per draw.
 */
const char *g4vk_image_view_fill_surface(const struct isl_device *isl_dev,
                                         void *ss,
                                         const struct g4vk_image_view *view,
                                         bool input_attachment, uint32_t layer,
                                         struct g4vk_bo **bo, uint32_t *delta);
void g4vk_image_view_compute_key(const struct g4vk_image_view *view,
                                 struct g4vk_view_key *key);

/* g4vk_memory.c: as g4vk_image_view_fill_surface, for a uniform texel
 * buffer view.
 */
const char *g4vk_buffer_view_fill_surface(const struct isl_device *isl_dev,
                                          void *ss,
                                          const struct g4vk_buffer_view *view,
                                          struct g4vk_bo **bo,
                                          uint32_t *delta);

/* What a sampler contributes to a VS/FS variant key (texture_key),
 * computed when the sampler is created (g4vk_sampler_compute_key):
 * @ts the G4VK_TS_* bits and @lod the mipLodBias, minLod, maxLod of shaders
 * with G4VK_SHADER_TEX_EMU, @ib the G4VK_IB_SAMPLER_* bits (0 without a
 * CLAMP_TO_BORDER axis).
 */
struct g4vk_sampler_key {
   uint32_t ts, ib;
   float lod[3];
   bool unnormalized;
};

struct g4vk_sampler {
   struct vk_sampler vk;
   /* What SAMPLER_STATE needs beyond vk_sampler (packed per draw). */
   VkFilter mag_filter, min_filter;
   VkSamplerMipmapMode mipmap_mode;
   float mip_lod_bias, min_lod, max_lod;
   bool anisotropy_enable;
   float max_anisotropy;
   bool compare_enable;
   VkCompareOp compare_op;
   bool unnormalized_coordinates;
   struct g4vk_sampler_key key;
   /* As g4vk_shader::serial (the program signature cache's descriptor
    * words name a sampler by it).
    */
   uint64_t serial;
};

/* g4vk_objects.c */
void g4vk_sampler_compute_key(const struct g4vk_sampler *sampler,
                              struct g4vk_sampler_key *key);

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_sampler, vk.base, VkSampler,
                               VK_OBJECT_TYPE_SAMPLER)

/* Host-side state only; device-side event commands are not implemented. */
struct g4vk_event {
   struct vk_object_base base;
   uint32_t state; /* VK_EVENT_SET or VK_EVENT_RESET */
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_event, base, VkEvent,
                               VK_OBJECT_TYPE_EVENT)

struct g4vk_query_pool {
   struct vk_query_pool vk;
   /* Occlusion pools: 32 bytes per query (g4vk_query.c), mapped. */
   struct g4vk_bo *bo;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_query_pool, vk.base, VkQueryPool,
                               VK_OBJECT_TYPE_QUERY_POOL)

/* ------------------------------------------------------------------------
 * Descriptors: CPU-side only in M2.  A set is an array of typed slots; the
 * mapping to Gen4 binding tables / sampler state is M3+ work.
 * ------------------------------------------------------------------------ */

struct g4vk_descriptor_set_binding_layout {
   VkDescriptorType type;
   uint32_t descriptor_count;
   /* Index of the first slot of this binding in g4vk_descriptor_set. */
   uint32_t descriptor_index;
   /* Dynamic buffers: index of the first one in the set's dynamic offsets
    * (binding-number order, as vkCmdBindDescriptorSets consumes them).
    */
   uint32_t dynamic_index;
   /* descriptor_count entries, or NULL. */
   struct g4vk_sampler **immutable_samplers;
};

struct g4vk_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;

   uint32_t binding_count; /* highest binding number + 1 */
   uint32_t descriptor_count;
   struct g4vk_descriptor_set_binding_layout *bindings;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_descriptor_set_layout, vk.base,
                               VkDescriptorSetLayout,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)

struct g4vk_descriptor {
   VkDescriptorType type;
   union {
      struct {
         struct g4vk_image_view *image_view;
         struct g4vk_sampler *sampler;
         VkImageLayout layout;
      } image;
      struct {
         struct g4vk_buffer *buffer;
         VkDeviceSize offset;
         VkDeviceSize range;
      } buffer;
      struct g4vk_buffer_view *buffer_view;
   };
};

struct g4vk_descriptor_pool;

struct g4vk_descriptor_set {
   struct vk_object_base base;
   struct g4vk_descriptor_set_layout *layout;
   struct g4vk_descriptor_pool *pool;
   struct list_head pool_link;
   uint32_t descriptor_count;
   /* A new process-wide unique value at allocation and at every write or
    * copy into the set (g4vk_descriptor_set.c): equal (set, serial) means
    * equal contents, also across a free and an allocation at the same
    * address (the binding cache, genX_draw_bindings.c).
    */
   uint64_t serial;
   struct g4vk_descriptor descriptors[];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_descriptor_set, base, VkDescriptorSet,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET)

struct g4vk_descriptor_pool {
   struct vk_object_base base;
   VkDescriptorPoolCreateFlags flags;
   uint32_t max_sets;
   uint32_t max_descriptors;
   uint32_t set_count;
   uint32_t descriptor_count;
   struct list_head sets;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(g4vk_descriptor_pool, base, VkDescriptorPool,
                               VK_OBJECT_TYPE_DESCRIPTOR_POOL)

/* ------------------------------------------------------------------------
 * Command buffers: commands go straight into batch BOs (no software command
 * list).  When a batch BO fills up, it is chained to a new, larger one with
 * MI_BATCH_BUFFER_START.  Every address written into a batch is recorded as
 * a relocation; the kernel processes them unless the execbuf can carry
 * I915_EXEC_NO_RELOC (g4vk_queue.c).
 * ------------------------------------------------------------------------ */

struct g4vk_reloc {
   uint32_t offset;     /* byte offset of the address dword in its BO */
   uint32_t delta;
   struct g4vk_bo *target;
   /* Target address the dword holds now: written at record time, updated
    * after every execbuf that passes the BO holding it.  The kernel skips
    * a relocation whose presumed offset matches the target's position, so
    * this must be the value in memory, not the target's latest known
    * offset.
    */
   uint64_t presumed;
   bool write;
};

/* An address in a packed command or state: @bo + @offset, or the absolute
 * value @offset if @bo is NULL (General State Base Address is 0).
 */
struct g4vk_address {
   struct g4vk_bo *bo;
   uint64_t offset;
   bool write;
};

struct g4vk_batch_bo {
   struct g4vk_bo *bo;
   uint32_t used;                 /* bytes */
   /* Offset of the MI_BATCH_BUFFER_START to the next batch BO, 0 if this
    * is the last one (a chained BO is never empty).
    */
   uint32_t chain_offset;
   struct util_dynarray relocs;   /* struct g4vk_reloc */
};

struct g4vk_vb_binding {
   struct g4vk_bo *bo;     /* NULL: unbound */
   uint64_t offset;        /* in @bo */
   uint64_t size;
};

struct g4vk_ib_binding {
   struct g4vk_bo *bo;
   uint64_t offset;
   uint64_t size;
   VkIndexType type;
};

/* Colour attachments supported per render pass: one render-target write
 * per attachment from the FS, binding-table entries 0-7 (elk's
 * nr_color_regions; crocus exposes 8 render targets on Gen4).
 */
#define G4VK_MAX_RTS 8

/* One subresource rendered to: an image view's, or one an image clear
 * renders to directly.
 */
struct g4vk_attachment {
   struct g4vk_image *image;   /* NULL: none */
   VkFormat format;            /* view format */
   uint32_t level, layer;
   /* Colour resolve at the end of the pass (resolve_image NULL: none). */
   struct g4vk_image *resolve_image;
   VkFormat resolve_format;
   uint32_t resolve_level, resolve_layer;
   VkResolveModeFlagBits resolve_mode;
};

/* maxMultiviewViewCount: a redirected depth layer per view. */
#define G4VK_MAX_DS_REDIRECTS 6

struct g4vk_rendering {
   bool active;
   VkRect2D area;
   /* Framebuffer size: the smallest attachment, else the render area. */
   uint32_t width, height;
   uint32_t color_count;
   struct g4vk_attachment color[G4VK_MAX_RTS];   /* image may be NULL */
   /* Packed depth/stencil (Gen4 has no separate stencil). */
   struct g4vk_attachment ds;
   bool has_depth, has_stencil;
   /* Multiview: every draw and clear is replayed once per view in
    * view_mask, rendering to array layer (attachment layer + view).
    */
   uint32_t view_mask;
   uint32_t layer_count;      /* VkRenderingInfo::layerCount */
   /* Added to every attachment layer while emitting: the view being
    * replayed, or the layer a layered clear is writing.  Changing it
    * re-emits the depth buffer (state.fb_emitted).
    */
   uint32_t layer_offset;
   /* Drawing Rectangle Origin: set only by the internal depth/stencil
    * writes (no colour attachment, shaders that subtract it from
    * gl_FragCoord), for a cube face whose intra-tile position is not
    * 8-pixel aligned (genX_draw.c face_image_surf).
    */
   uint32_t origin_x, origin_y;
   /* The emitted depth buffer selects a level/layer other than 0 through
    * LOD / Minimum Array Element (computed depth refused: genX_draw.c).
    */
   bool ds_native_select;
   /* Depth layers (ds.layer + layer offset) that application draws with a
    * pixel shader computing depth render through a single-level,
    * single-layer temporary instead (STATUS open item 16; genX_draw.c
    * ds_redirect_begin): copied in before the first such draw, copied back
    * when the rendering ends or suspends.  One per view at most.
    */
   uint32_t ds_redirect_count;
   struct {
      uint32_t layer;
      struct g4vk_image *temp;
   } ds_redirect[G4VK_MAX_DS_REDIRECTS];
   /* Sample count of the attachments (1 or 4).  A 4-sample rendering is
    * done at twice the width and height on the 2W x 2H surfaces of its
    * images (g4vk_image.c); width, height, area and every rectangle stay
    * logical and are scaled when emitted (g4vk_rendering_scale).
    */
   uint32_t samples;
   /* VK_RENDERING_SUSPENDING_BIT: no resolves at this end. */
   bool suspending;
   /* No attachment: samples follows the pipeline's rasterizationSamples
    * (genX_draw.c fill_app_state).
    */
   bool no_attachments;
};

/* 2 for a 4-sample image (stored at twice the width and height), else 1. */
static inline uint32_t
g4vk_image_ms_scale(const struct vk_image *image)
{
   return image->samples == VK_SAMPLE_COUNT_4_BIT ? 2 : 1;
}

static inline uint32_t
g4vk_rendering_scale(const struct g4vk_rendering *r)
{
   return r->samples == 4 ? 2 : 1;
}

enum g4vk_blit_kind {
   G4VK_BLIT_FLOAT,
   G4VK_BLIT_SINT,
   G4VK_BLIT_UINT,
};

struct g4vk_descriptor_state {
   struct g4vk_descriptor_set *sets[G4VK_MAX_SETS];
   uint32_t dynamic_offsets[G4VK_MAX_SETS][G4VK_MAX_DYNAMIC_BUFFERS];
};

/* Host operations: CPU work done at submit time between two segments of a
 * command buffer (g4vk_queue.c).  A command buffer that records one is
 * split there: the batch is terminated and a new one begins, so that the
 * operation runs after everything recorded before it has executed and
 * before anything recorded after it is submitted.  Indirect draws use it
 * to read their parameters; it is also where CPU pre/post steps of later
 * work (compute, storage buffers) can go.
 */
enum g4vk_host_op_kind {
   /* Read a VkDraw(Indexed)IndirectCommand and write it into a
    * placeholder 3DPRIMITIVE (MI_NOOPs at record time).
    */
   G4VK_HOST_OP_INDIRECT_DRAW,
   /* A CPU job (g4vk_cmd_buffer_add_cpu_job): @execute runs at every
    * submission of the command buffer, @destroy once at reset or destroy.
    * Everything the job uses is resolved at record time and owned by
    * @data.  A failing @execute loses the device.
    */
   G4VK_HOST_OP_CPU_JOB,
};

struct g4vk_device;

struct g4vk_cpu_job {
   VkResult (*execute)(struct g4vk_device *device, void *data);
   void (*destroy)(struct g4vk_device *device, void *data);
   void *data;
};

struct g4vk_host_op {
   enum g4vk_host_op_kind kind;
   union {
      struct g4vk_cpu_job job;
      struct {
         struct g4vk_batch_bo *batch;   /* holds the placeholder */
         uint32_t prim_offset;          /* bytes, in @batch */
         /* Draw-parameter VB data (first vertex, base instance) to patch:
          * @params_state + @params_offset, or NULL.
          */
         struct g4vk_batch_bo *params_state;
         uint32_t params_offset;
         struct g4vk_bo *bo;            /* the indirect buffer, mapped */
         uint64_t offset;               /* of this draw's command in @bo */
         /* vkCmdDraw*IndirectCount: the draw is skipped unless @index is
          * below the count at @count_offset in @count_bo (mapped).
          */
         struct g4vk_bo *count_bo;
         uint64_t count_offset;
         uint32_t index;
         uint32_t topology;             /* _3DPRIM_* */
         bool indexed;
      } draw;
   };
};

/* One execbuf of a split command buffer: batch_bos[first_batch] onwards up
 * to the next segment, preceded by host_ops[first_op] up to the next
 * segment's first_op.  first_state: the index in state_bos of the state BO
 * that was current when the segment began (0 if there was none yet); the
 * segment's indirect state lies in state_bos[first_state] up to and
 * including the next segment's first_state (a state BO continues across a
 * split).  The segment's execbuf passes exactly those batch and state BOs
 * (g4vk_queue.c, segment_range).
 */
struct g4vk_segment {
   uint32_t first_batch;
   uint32_t first_op;
   uint32_t first_state;
   uint32_t first_push;   /* ubo_pushes[first_push] onwards */
};

/* UBO range push (genX_draw.c "UBO range push"): @copy bytes at
 * @src_offset of @src (the memory of the UBO, mapped) copied to
 * @dst_offset of the state BO @state, then @zero zero bytes, on the CPU
 * right before the execbuf of the segment the draw was recorded in, after
 * that segment's host operations (g4vk_queue.c).  @mem and @alias_gen:
 * the allocation and the alias generation under which the range was found
 * pushable (re-checked there).
 */
struct g4vk_ubo_push {
   struct g4vk_batch_bo *state;
   uint32_t dst_offset;
   uint32_t copy, zero;
   struct g4vk_bo *src;
   uint64_t src_offset;
   struct g4vk_device_memory *mem;
   uint32_t alias_gen;
};

/* Adaptive UBO push (genX_draw.c "Adaptive UBO push"), per command buffer,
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
 * (genX_draw.c): the offsets in the current state BO of the last emitted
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
   /* Earlier CURBE contents of this epoch (genX_draw.c emit_curbe): a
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
   /* The keys read descriptors (there are descriptor words).  Internal entry,
    * and the application entry with G4VK_DEBUG=nobindcache: valid only for
    * the application's descriptor state at @desc_serial.
    */
   bool reads_desc;
   uint64_t desc_serial;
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
 * signatures, least recently used replaced; one with nobindcache), one for
 * internal draws (clears, resolves, blits, depth/stencil copies), so that
 * an internal draw between two application draws does not evict an
 * application entry.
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

/* ---- Dirty tracking of the draw path (genX_draw.c "Dirty tracking") ------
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
/* The adaptive UBO push choice changed (genX_draw.c \"Adaptive UBO push\"). */
#define G4VK_DIRTY_UBO_CHOICE (1u << 8)

/* Storage of the application draw context (genX_draw.c struct app_draw;
 * the size is checked there).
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

/* Pack scratch (g4vk_cmd_buffer_state_commit): state is packed here first,
 * with the relocations of its address dwords pending in cmd->pack.relocs
 * (offsets from the start of the scratch), then committed to the state BO
 * in one copy.
 */
#define G4VK_PACK_SCRATCH_DWORDS 256
#define G4VK_PACK_MAX_RELOCS     16

struct g4vk_cmd_buffer {
   struct vk_command_buffer vk;

   /* struct g4vk_batch_bo *, in execution order. */
   struct util_dynarray batch_bos;
   struct g4vk_batch_bo *current;

   /* Indirect state (unit state, viewports, binding tables, surface state,
    * constants, small uploads).  The current one is the Surface State Base
    * Address.  struct g4vk_batch_bo * (a BO plus its relocations).
    */
   struct util_dynarray state_bos;
   struct g4vk_batch_bo *state_bo;

   /* The first batch BO and the first state BO of the last recording,
    * kept idle at its reset for the next one (g4vk_cmd_buffer.c
    * cmd_buffer_keep); NULL: none.
    */
   struct g4vk_batch_bo *kept_batch, *kept_state;

   /* Scratch BOs of this recording (temporaries of depth/stencil
    * copies), struct g4vk_bo *, released at reset.
    */
   struct util_dynarray temp_bos;
   /* Internal images on temporaries (the layer-0 depth temporaries of
    * genX_draw.c ds_redirect_begin), struct g4vk_image *, freed at reset.
    */
   struct util_dynarray temp_images;

   /* struct g4vk_segment: empty when the command buffer was never split
    * (one execbuf), else every segment including the first.
    */
   struct util_dynarray segments;
   /* struct g4vk_host_op, in recording order. */
   struct util_dynarray host_ops;
   /* struct g4vk_ubo_push, in recording order (struct g4vk_segment). */
   struct util_dynarray ubo_pushes;
   /* struct g4vk_shadow_sync: images whose 2D-array shadow was copied in
    * this recording, with state.shadow_epoch at the copy.
    */
   struct util_dynarray shadow_synced;
   /* Begun with VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT: may still be
    * pending when submitted again (the UBO copies wait for it).
    */
   bool simultaneous_use;
   /* Begun with VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT (and without
    * SIMULTANEOUS_USE): its recording state is reset right after its
    * submission (g4vk_cmd_buffer_submitted).
    */
   bool one_time;
   /* g4vk_cmd_buffer_submitted ran: the next reset leaves out what it did
    * (the runtime's dynamic and render-pass state, cmd_buffer_reset_state).
    */
   bool presubmit_reset;
   /* Held by g4vk_queue_submit from before the first execbuf of a
    * submission of this command buffer to the end of its work on it (the
    * presumed-offset update after the last execbuf, and for a one_time one
    * g4vk_cmd_buffer_submitted), and by every reset and the destruction:
    * once the GPU has finished, another thread may reset or free the
    * command buffer while the submission is still running on the CPU.
    */
   simple_mtx_t submit_lock;
   /* The recording state is as cmd_buffer_reset_state() left it: set by a
    * reset, cleared by vkBeginCommandBuffer (which then skips running it a
    * second time).
    */
   bool state_fresh;
   /* Batch position right after the last host operation's commands: a
    * host operation recorded when nothing has been recorded since needs no
    * new split.
    */
   struct g4vk_batch_bo *split_batch;
   uint32_t split_used;

   struct {
      /* Emitted in this command buffer: PIPELINE_SELECT and the invariant
       * 3D state; STATE_BASE_ADDRESS for the current state_bo.
       */
      bool render_ready;
      bool sba_valid;
      /* 3DSTATE_DEPTH_BUFFER and DRAWING_RECTANGLE (non-pipelined) for
       * the current rendering are in the batch.
       */
      bool fb_emitted;
      /* Advanced by every barrier and rendering begin/end: a shadow copied
       * at the same value is still current (genX_draw.c "Shadow copies").
       */
      uint32_t shadow_epoch;

      struct g4vk_shader *vs, *fs;
      struct g4vk_cs_shader *cs;
      struct g4vk_vb_binding vb[MESA_VK_MAX_VERTEX_BINDINGS];
      struct g4vk_ib_binding ib;
      struct g4vk_rendering rendering;
      struct g4vk_descriptor_state desc;
      /* The compute bind point. */
      struct g4vk_descriptor_state cs_desc;
      /* Occlusion queries begun and not ended (statistics enabled). */
      uint32_t occlusion_active;
      uint8_t push[G4VK_MAX_PUSH_SIZE];

      struct vk_vertex_input_state _dynamic_vi;
      struct vk_sample_locations_state _dynamic_sl;

      /* What the last draw left in the batch (draw state cache). */
      struct g4vk_gfx_emitted emitted;
      /* Bumped at every descriptor-set bind (either bind point); never
       * reset, so a value is not reused within the command buffer's life.
       */
      uint64_t desc_serial;

      /* The last draws' programs by signature (genX_draw_programs.c);
       * valid for this recording only.
       */
      struct g4vk_prog_cache prog_cache;

      /* Binding tables, surfaces and samplers of recent draws
       * (genX_draw_bindings.c); valid within one epoch.
       */
      struct g4vk_bind_cache bind_cache;

      /* G4VK_DIRTY_* since the last application draw. */
      uint32_t dirty;
      /* UBO range push: the programs of the last application draw push
       * UBO ranges, chosen under device->ubo_alias_gen == ubo_alias_gen
       * (a change makes the next draw choose again: G4VK_DIRTY_DESC).
       */
      bool ubo_push_in_force;
      uint32_t ubo_alias_gen;
      /* The adaptive choice between the push and the pull variants of
       * application draws (genX_draw.c "Adaptive UBO push").
       */
      struct g4vk_ubo_adapt ubo_adapt;
      /* G4VK_DEBUG=checkdirty: the draw-state groups compare against what
       * is in force instead of emitting (genX_draw.c check_draw).
       */
      bool dirty_check;
      /* Serials of the sets in desc.sets when they were bound (a bound
       * set rewritten and bound again is a change).
       */
      uint64_t desc_set_serial[G4VK_MAX_SETS];
      /* What the last application draw derived (genX_draw.c). */
      uint64_t draw_ctx[G4VK_DRAW_CTX_QWORDS];
      /* Pipeline dynamic state in force (struct g4vk_dyn_track). */
      struct g4vk_dyn_track dyn;
      /* Experiment switches xflushdedup and xtailflush (g4vk_stats.h):
       * where the last MI_FLUSH and the last barrier end in the batch.
       */
      struct {
         const struct g4vk_batch_bo *batch;
         uint32_t used;
         bool invalidate;
      } flush_at;
      struct {
         const struct g4vk_batch_bo *batch;
         uint32_t start, end;
         bool tex;      /* with the texture cache invalidate */
      } barrier_at;
   } state;

   struct {
      uint32_t scratch[G4VK_PACK_SCRATCH_DWORDS];
      struct g4vk_reloc relocs[G4VK_PACK_MAX_RELOCS];
      uint32_t reloc_count;
   } pack;

   /* G4VK_PERF counters of this recording (g4vk_stats.h). */
   struct g4vk_cmd_stats stats;
};

VK_DEFINE_HANDLE_CASTS(g4vk_cmd_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops g4vk_cmd_buffer_ops;

/* Space for MI_BATCH_BUFFER_START (2 dwords) or MI_BATCH_BUFFER_END
 * (1 dword) plus QWord padding, kept free at the end of every batch BO.
 */
#define G4VK_BATCH_RESERVED 16

/* Returns space for @dwords dwords in the current batch BO, chaining to a
 * new batch BO when needed.  NULL on allocation failure; the error is then
 * recorded on the command buffer.
 */
uint32_t *g4vk_cmd_buffer_emit_dwords(struct g4vk_cmd_buffer *cmd,
                                      uint32_t dwords);

/* Makes sure @dwords dwords fit in the current batch BO without chaining
 * (chains first if they do not).  False on allocation failure.
 */
bool g4vk_cmd_buffer_reserve(struct g4vk_cmd_buffer *cmd, uint32_t dwords);

/* Records a relocation for the address dword at @location, which must be
 * inside the current batch BO, the current state BO or the pack scratch
 * (cmd->pack.scratch, where it stays pending until
 * g4vk_cmd_buffer_state_commit()), and returns the value to write there
 * now: the target's presumed address plus @delta.
 */
uint32_t g4vk_cmd_buffer_reloc(struct g4vk_cmd_buffer *cmd, void *location,
                               struct g4vk_bo *target, uint32_t delta,
                               bool write);

/* Indirect state.  g4vk_cmd_buffer_state_reserve() makes sure @size bytes
 * fit in the current state BO, switching to a new one (and invalidating
 * STATE_BASE_ADDRESS) if needed; callers reserve an upper bound for
 * everything one operation allocates, so that all of it lands in one
 * state BO.  g4vk_cmd_buffer_state_alloc() returns the CPU pointer and the
 * offset from Surface State Base Address, NULL on failure (the error is
 * recorded on @cmd).
 */
bool g4vk_cmd_buffer_state_reserve(struct g4vk_cmd_buffer *cmd,
                                   uint32_t size);
void *g4vk_cmd_buffer_state_alloc(struct g4vk_cmd_buffer *cmd, uint32_t size,
                                  uint32_t align, uint32_t *offset);
/* The same, without zeroing: for a caller that writes all @size bytes. */
void *g4vk_cmd_buffer_state_alloc_raw(struct g4vk_cmd_buffer *cmd,
                                      uint32_t size, uint32_t align,
                                      uint32_t *offset);

/* Copies @size bytes packed at @scratch (inside cmd->pack.scratch) into
 * the current state BO at @align, which the caller has reserved space in,
 * and records the pending relocations of those bytes at their place there;
 * *offset receives the offset.  The pending list is empty afterwards,
 * also on failure (false, the error recorded on @cmd).  One write into the
 * write-combined map, no memset.
 */
bool g4vk_cmd_buffer_state_commit(struct g4vk_cmd_buffer *cmd,
                                  const void *scratch, uint32_t size,
                                  uint32_t align, uint32_t *offset);

/* Drops the pending relocations of the pack scratch (packed state that
 * is not committed, because an equal copy is already in the state BO).
 */
static inline void
g4vk_cmd_buffer_pack_reset(struct g4vk_cmd_buffer *cmd)
{
   cmd->pack.reloc_count = 0;
}

/* Forgets the 3D state the batch holds (struct g4vk_gfx_emitted): the
 * next draw emits every group.  Called at reset, at a split (a new
 * execbuf), at a state BO switch and from emit_render_context.
 */
static inline void
g4vk_cmd_buffer_invalidate_gfx(struct g4vk_cmd_buffer *cmd)
{
   cmd->state.emitted.valid = 0;
   /* The binding cache's offsets point into the same state BO and execbuf
    * (struct g4vk_bind_cache).
    */
   cmd->state.bind_cache.epoch++;
   /* The next draw re-derives every emitted group. */
   cmd->state.dirty |= G4VK_DIRTY_BATCH;
}

/* Before the draw path reads the runtime's dynamic dirty bits: the changes
 * since the last pipeline bind or draw touch the pipelines in force, and
 * the bits moved aside at pipeline binds come back (struct g4vk_dyn_track).
 * Returns the union of the dirty words after the merge (0: nothing dirty).
 * A draw with no dirty and no pending bit has nothing to merge and writes
 * nothing (the draw path of unchanged draws).
 */
static inline BITSET_WORD
g4vk_cmd_dyn_fold(struct g4vk_cmd_buffer *cmd)
{
   struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   struct g4vk_dyn_track *t = &cmd->state.dyn;
   BITSET_WORD any = 0;
   for (uint32_t w = 0; w < ARRAY_SIZE(dyn->dirty); w++)
      any |= dyn->dirty[w] | t->pending[w];
   if (likely(any == 0))
      return 0;
   for (uint32_t w = 0; w < ARRAY_SIZE(dyn->dirty); w++) {
      const BITSET_WORD d = dyn->dirty[w];
      for (uint32_t a = 0; a < G4VK_DYN_APPLIED; a++)
         t->applied[a].touched[w] |= d;
      dyn->dirty[w] = d | t->pending[w];
      t->pending[w] = 0;
   }
   return any;
}

/* Forgets the programs of earlier draws (struct g4vk_prog_cache).  Called
 * at reset only: variants outlive the recording, and nothing a batch
 * event does changes which variant a draw needs.
 */
static inline void
g4vk_cmd_buffer_invalidate_programs(struct g4vk_cmd_buffer *cmd)
{
   /* The application entries stay valid across recordings too
    * (perf-frame): an entry hits only for the same shaders (by serial; a
    * destroyed shader's address may be reused, its serial never is), equal
    * samplers (by serial) and equal values of everything else the variants
    * depend on (signature and descriptor words, g4vk_prog_key.h);
    * the variants it names belong to those shaders, which are alive while
    * a draw binds them, and the CLIP/SF kernels to the device.  An entry
    * of a destroyed shader is never dereferenced, only compared and
    * replaced.  The serial entry of G4VK_DEBUG=nobindcache also checks
    * state.desc_serial, which is never reset.  G4VK_DEBUG=noappprogkeep
    * drops the application entries at every reset (as before).
    */
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOAPPPROGKEEP)) {
      for (uint32_t i = 0; i < G4VK_PROG_CACHE_APP_ENTRIES; i++)
         cmd->state.prog_cache.app[i].valid = false;
   }
   /* The internal entry names only device-owned objects (the internal
    * shaders, their variants and the device's CLIP/SF kernels, all freed
    * with the device) and state the signature holds, so it stays valid
    * across recordings: a frame's load-op clear finds the programs of the
    * previous recording's (perf-small).  G4VK_DEBUG=noprogkeep drops it
    * too.
    */
   if (g4vk_debug & G4VK_DEBUG_NOPROGKEEP)
      cmd->state.prog_cache.internal.valid = false;
}

/* Invalid usage (or a driver bug) detected while recording: logged with
 * its location, and the command buffer is never submittable.
 */
#define g4vk_cmd_invalid(cmd)                                                do {                                                                         mesa_loge("g4vk: invalid usage or driver bug at %s:%d", __FILE__,                   __LINE__);                                                      vk_command_buffer_set_error(&(cmd)->vk, VK_ERROR_UNKNOWN);             } while (0)

static inline struct g4vk_device *
g4vk_cmd_buffer_device(struct g4vk_cmd_buffer *cmd)
{
   return container_of(cmd->vk.base.device, struct g4vk_device, vk);
}

/* Host operations (struct g4vk_host_op).  g4vk_cmd_buffer_split() ends
 * the current segment, unless nothing was recorded since the last host
 * operation, and starts a new one (the 3D state is re-emitted in the new
 * batch).  The caller then records the commands the operation patches,
 * adds the operation(s) with g4vk_cmd_buffer_add_host_op() and closes with
 * g4vk_cmd_buffer_end_host_op().  False on failure, with the error
 * recorded on @cmd.
 */
bool g4vk_cmd_buffer_split(struct g4vk_cmd_buffer *cmd);
bool g4vk_cmd_buffer_add_host_op(struct g4vk_cmd_buffer *cmd,
                                 const struct g4vk_host_op *op);
void g4vk_cmd_buffer_end_host_op(struct g4vk_cmd_buffer *cmd);
/* Appends a CPU job (G4VK_HOST_OP_CPU_JOB): it runs at submit time after
 * everything recorded before it has executed and before anything recorded
 * after it.  @job is copied; on failure @job->destroy has been called.
 */
bool g4vk_cmd_buffer_add_cpu_job(struct g4vk_cmd_buffer *cmd,
                                 const struct g4vk_cpu_job *job);

/* g4vk_compute.c */
void g4vk_cpu_physical_device_init(struct g4vk_physical_device *pdevice);
void g4vk_cpu_physical_device_finish(struct g4vk_physical_device *pdevice);
void g4vk_cpu_device_init(struct g4vk_device *device);
void g4vk_cpu_device_finish(struct g4vk_device *device);
uint32_t g4vk_cpu_subgroup_size(void);
const struct nir_shader_compiler_options *
g4vk_cs_nir_options(struct g4vk_physical_device *pdevice);
struct spirv_to_nir_options g4vk_cs_spirv_options(void);
void g4vk_cs_preprocess_nir(struct nir_shader *nir);
struct vk_shader_compile_info;
VkResult g4vk_cs_compile(struct g4vk_device *device,
                         struct vk_shader_compile_info *info,
                         const VkAllocationCallbacks *pAllocator,
                         struct vk_shader **out);
struct blob_reader;
VkResult g4vk_cs_deserialize(struct g4vk_device *device,
                             struct blob_reader *blob,
                             const VkAllocationCallbacks *pAllocator,
                             struct vk_shader **out);

/* g4vk_shader.c */
extern const struct vk_device_shader_ops g4vk_device_shader_ops;

VkResult g4vk_physical_device_init_compiler(struct g4vk_physical_device *pdevice);
void g4vk_physical_device_finish_compiler(struct g4vk_physical_device *pdevice);

VkResult g4vk_device_init_shaders(struct g4vk_device *device);
void g4vk_device_finish_shaders(struct g4vk_device *device);

/* Find or compile a variant.  NULL on failure (logged). */
struct g4vk_variant *g4vk_shader_get_vs(struct g4vk_device *device,
                                        struct g4vk_shader *shader,
                                        const struct g4vk_vs_key *key);
struct g4vk_variant *g4vk_shader_get_fs(struct g4vk_device *device,
                                        struct g4vk_shader *shader,
                                        const struct g4vk_fs_key *key,
                                        const struct intel_vue_map *vue_map);
struct g4vk_variant *g4vk_get_clip_kernel(struct g4vk_device *device,
                                          const void *key /* elk_clip */,
                                          const struct intel_vue_map *vue_map);
struct g4vk_variant *g4vk_get_sf_kernel(struct g4vk_device *device,
                                        const void *key /* elk_sf */,
                                        const struct intel_vue_map *vue_map);

/* Per-gen code (genX_*.c, compiled with GFX_VERx10=45).  Only Gen4.5 is
 * built; the genX pattern is in place so that other Gen4/5 variants could
 * be added without restructuring.
 */
#define genX(x) gfx45_##x
#include "g4vk_genX.h"
#undef genX

/* g4vk_device.c */
VkResult g4vk_device_init_batch_decoder(struct g4vk_device *device);
void g4vk_device_finish_batch_decoder(struct g4vk_device *device);

/* A BO that lives until the command buffer is reset or destroyed; NULL
 * (and the command buffer in the error state) on failure.
 */
struct g4vk_bo *g4vk_cmd_buffer_temp_bo(struct g4vk_cmd_buffer *cmd,
                                        uint64_t size);

/* g4vk_nir_lower.c: fquantize2f16 and half packing as 32-bit code. */
bool g4vk_nir_lower_half_floats(struct nir_shader *nir);
bool g4vk_nir_zero_unwritten_inputs(struct nir_shader *nir,
                                    uint64_t slots_valid);
/* VS/FS varying linking (g4vk_nir_lower.c, "Varying linking"). */
uint64_t g4vk_nir_vs_convergent_outputs(const struct nir_shader *nir);
bool g4vk_nir_drop_vs_outputs(struct nir_shader *nir, uint64_t drop);
bool g4vk_nir_flat_fs_inputs(struct nir_shader *nir, uint64_t flat);
/* gl_ClipDistance elements clipped by FS discard (g4vk_nir_lower.c). */
bool g4vk_nir_lower_fs_clip_discard(struct nir_shader *nir, uint8_t mask);
bool g4vk_nir_defer_loop_demotes(struct nir_shader *nir);

/* g4vk_nir_flatten.c: control flow that fits the EU mask stacks (open item
 * 17).  @level 1: if-conversion; 2: also state machines for the nodes that
 * are too deep; 3: the whole entry point as one state machine.  Returns the
 * number of state machines built.
 */
#define G4VK_FLATTEN_LEVELS 3
unsigned g4vk_nir_flatten_cf(struct nir_shader *nir, unsigned level);
void g4vk_nir_cf_depth(struct nir_shader *nir, unsigned *if_depth,
                       unsigned *loop_depth);

/* g4vk_nir_lower.c: returns NULL, or what the shader uses that is refused. */
const char *g4vk_nir_lower_descriptors(struct nir_shader *nir,
                                       const struct vk_shader_compile_info *info,
                                       struct g4vk_bind_map *map);

/* g4vk_formats.c */
enum isl_format g4vk_get_surface_format(VkFormat format);
/* The compressed format of a BC6H/BC7 image's blocks, or
 * ISL_FORMAT_UNSUPPORTED if @format is sampled natively.
 */
enum isl_format g4vk_get_bc_emulated_format(VkFormat format);
/* Records a CPU job decoding @level, layers (3D: slices) [@layer,
 * @layer + @count) of a BC-emulated @image's blocks into its surface.
 */
void g4vk_cmd_buffer_decode_bc(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_image *image, uint32_t level,
                               uint32_t layer, uint32_t count);
/* The sampling swizzle of a format (see g4vk_formats.c), NULL if none. */
const uint8_t *g4vk_format_swizzle(VkFormat vk_format);
/* The format sampling/rendering uses for one aspect of @format. */
enum isl_format g4vk_get_aspect_format(VkFormat format,
                                       VkImageAspectFlags aspect);

/* g4vk_queue.c */
VkResult g4vk_queue_submit(struct vk_queue *queue,
                           struct vk_queue_submit *submit);
/* Frees the submission storage (g4vk_DestroyDevice). */
void g4vk_queue_finish_exec(struct g4vk_queue *queue);
/* g4vk_cmd_buffer.c: after the last execbuf of a successful submission of
 * a one_time command buffer, submit_lock held (perf-frame3). */
void g4vk_cmd_buffer_submitted(struct g4vk_cmd_buffer *cmd);
/* Installs g4vk's overrides of the syncobj type's operations into
 * pdevice->sync_syncobj_type, the original in pdevice->syncobj_base. */
void g4vk_syncobj_type_init(struct g4vk_physical_device *pdevice);
/* vk_device::copy_sync_payloads (the WSI's submissions without command
 * buffers). */
VkResult g4vk_copy_sync_payloads(struct vk_device *device,
                                 uint32_t wait_count,
                                 const struct vk_sync_wait *waits,
                                 uint32_t signal_count,
                                 const struct vk_sync_signal *signals);
/* The adaptive wait's parameters (g4vk_queue.c "Adaptive wait"). */
void g4vk_wait_init(struct g4vk_device *device);

/* g4vk_stubs.c (generated by g4vk_stubs_gen.py) */
extern const struct vk_device_entrypoint_table g4vk_stub_device_entrypoints;
extern const struct vk_device_entrypoint_table g4vk_denied_common_entrypoints;

/* g4vk_wsi.c */
VkResult g4vk_init_wsi(struct g4vk_physical_device *pdevice);
void g4vk_finish_wsi(struct g4vk_physical_device *pdevice);

#endif /* G4VK_PRIVATE_H */
