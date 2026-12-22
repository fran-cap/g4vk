/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Performance counters (G4VK_PERF) and debug switches (G4VK_DEBUG).
 *
 * G4VK_PERF=1 counts what recording, buffer objects, programs and
 * submission do; G4VK_PERF=2 also times every draw's emission (two
 * os_time_get_nano() calls per draw).  Recording counters are plain fields
 * of the command buffer, folded into the device totals at every
 * submission of the recording (a command buffer submitted twice counts
 * twice: the counters describe submitted work; cmd_resubmits says how
 * often that happened).  Device counters are updated atomically where
 * they happen.  About once per second the submitting thread prints the
 * non-zero deltas to stderr ("g4vk perf: +<seconds>s name=value ..."), and
 * the device prints its totals when it is destroyed ("g4vk perf total:").
 * Off, each hook is one predictable branch on a global.
 *
 * G4VK_DEBUG is a comma-separated list:
 *   nostatecache  forget the emitted 3D state before every draw (the draw
 *                 state cache then re-emits everything).
 *   noprogcache   no program signature cache: every draw builds its variant
 *                 keys and looks the variants up (signature_hits stays 0).
 *   forcereloc    never set I915_EXEC_NO_RELOC: the kernel walks every
 *                 relocation list on every execbuf (it still skips entries
 *                 whose presumed offset is current).
 *   linearscanout lay out native swapchain images linear, as before X-tiled
 *                 scanout (g4vk_image.c), for A/B runs.
 *   nobindcache   the bindings as before package D: every draw packs its
 *                 binding tables, SURFACE_STATEs (through isl, no view
 *                 templates) and sampler arrays, computes the variant key
 *                 bits of its views and samplers, and the program signature
 *                 cache keeps one application entry valid for one descriptor
 *                 bind (desc_serial).  nostatecache also empties the binding
 *                 cache before every draw (one invalidation for both).
 *   capture       write one .g4c draw capture per executed draw for the
 *                 g4sim simulator (g4vk_capture.c; the environment variables
 *                 G4VK_CAPTURE_* are listed in sim/g4sim_capture_format.h).
 *                 Every captured draw ends its batch (a CPU job reads the
 *                 vertex data at submit time), so the batch counters differ
 *                 from a run without it.
 *   noidivlower   experiment switch: skip nir_lower_idiv (g4vk_shader.c and
 *                 g4vk_nir_tex.c), so integer division and modulo reach
 *                 elk's Gen4 math-box path, which is wrong for a uniform
 *                 first operand (STATUS.md).  Not for real use.
 *   nofpowlower   experiment switch: leave the compiler option lower_fpow
 *                 false, so pow reaches elk's Gen4 POW message (same defect).
 *                 Not for real use.
 *   nodirty       no draw dirty tracking (genX_draw.c "Dirty tracking"):
 *                 every application draw fills its state from the dynamic
 *                 state and runs every group of the draw state cache, as
 *                 before the early-out.
 *   checkdirty    the self-check of the dirty tracking: every application
 *                 draw that skipped a group also rebuilds its whole state
 *                 and compares it with what is in force, and aborts with
 *                 the name of the first group that differs (a missing
 *                 dirty bit).  Always on in buildtype=debug (MESA_DEBUG).
 *   nosamplershare  no sharing of sampler arrays by contents: every binding
 *                 cache miss writes its own SAMPLER_STATE array and border
 *                 colours, as before (genX_draw_bindings.c emit_samplers).
 *   nodynskip     every graphics pipeline bind copies the pipeline's dynamic
 *                 state with the runtime's full compare, as before
 *                 (g4vk_shader.c g4vk_cmd_set_dynamic_graphics_state).
 *   nourbopt      the URB partition as before the geometry round (crocus's
 *                 table: VS/GS/CLIP/SF/CS 64/8/10/8/4 entries, recomputed
 *                 from the entry sizes of every draw, no hysteresis;
 *                 genX_draw.c compute_urb_layout).
 *   novarylink    no VS/FS varying linking: every VS variant writes every
 *                 output and the FS interpolates every input as declared
 *                 (g4vk_nir_lower.c "Varying linking").  Implies novaryflat.
 *   novaryflat    linking removes unread outputs only; draw-uniform outputs
 *                 stay interpolated (removing an unread output changes no
 *                 value: the images are expected to equal novarylink's).
 *   noubopush     no UBO range push: every UBO read of the VS and FS is a
 *                 pull through the buffer's SURFACE_STATE, as before
 *                 (genX_draw.c "UBO range push").
 *   noubopushadapt  no adaptive choice: every draw whose UBO is pushable
 *                 takes the push variant, as before (genX_draw.c "Adaptive
 *                 UBO push"), for A/B runs.
 *
 * Experiment switches for the per-frame fixed cost, off by default; each
 * leaves out one flush that the kernel's flushes around every batch
 * (v6.8 gen3_emit_breadcrumb: MI_FLUSH before the seqno write;
 * ring_request_alloc: MI_FLUSH | MI_INVALIDATE_ISP before the batch) or a
 * neighbouring flush already covers.  For measurement by exclusion on the
 * X200s only, until hardware shows each one safe:
 *   xflushdedup   an MI_FLUSH right after one with at least its
 *                 invalidation (a barrier, then the render context).
 *   xfbflush      the framebuffer's MI_FLUSH when the render context was
 *                 emitted in the same draw prologue.
 *   xsplitflush   the barrier at a segment split.
 *   xtailflush    a barrier that is the last command of the command
 *                 buffer (the end of a render pass).
 *   xsbatexinv    STATE_BASE_ADDRESS's texture cache invalidate right
 *                 after the render context's. *
 * noidivlower, nofpowlower, cubesoft, flattencf (with its G4VK_FLATTEN
 * level) and xbigkernel change the compiled code, so they are taken
 * from the first parse in the process (the first physical device, before
 * its compiler is set up) and never change afterwards; they are part of
 * the pipeline cache UUID (g4vk_device.c), so a VkPipelineCache saved
 * with other values is rejected instead of supplying stale shaders.
 */

#ifndef G4VK_STATS_H
#define G4VK_STATS_H

#include <stdbool.h>
#include <stdint.h>

#include "util/macros.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"

/* Per command buffer, counted while recording:
 *
 *   draws               application 3DPRIMITIVEs (one per view, one per
 *                       indirect command)
 *   internal_draws      clears, resolves, blits, depth/stencil copies
 *   state_bytes         indirect state allocated (alignment padding not
 *                       counted)
 *   batch_bytes         commands written through emit_dwords
 *   relocs              relocations recorded
 *   state_bos, batch_bos, segments (execbufs added by host operations),
 *   host_ops, mi_flushes, barriers (genX(cmd_buffer_emit_barrier))
 *   barriers_trimmed    barriers left out right after an equal one
 *   flushes_trimmed     MI_FLUSH and texture invalidates left out right after
 *                       the render context's (perf-frame2, noflushtrim)
 *
 *   emit_* / skip_*     per emit group of a draw: written, and reused
 *                       because unchanged (the draw state cache in
 *                       genX_draw.c; skip_bindings: draws whose binding
 *                       tables, surfaces and samplers all came from the
 *                       binding cache, genX_draw_bindings.c, nothing
 *                       written).  viewports = SF + CLIP + CC viewports;
 *                       psp = PIPELINED_POINTERS, URB_FENCE, CS_URB_STATE and
 *                       CONSTANT_BUFFER; btp = BINDING_TABLE_POINTERS;
 *                       curbe = CURBE contents; curbe_only = CONSTANT_BUFFER
 *                       without the PSP group; cc_color = CONSTANT_COLOR;
 *                       bias_clamp = GLOBAL_DEPTH_OFFSET_CLAMP; fb = depth
 *                       buffer + drawing rectangle; sba = STATE_BASE_ADDRESS;
 *                       bindings = binding tables and samplers
 *   surface_states, sampler_states   written by draws
 *   bt_emitted, bt_reused   binding tables (one per stage and draw) written,
 *                       and taken from an earlier draw (genX_draw_bindings.c)
 *   ss_packed, ss_copied, ss_reused   SURFACE_STATEs packed through isl,
 *                       copied from a view's template, and not written
 *                       because an earlier draw's copy is used again
 *   samp_emitted, samp_reused   sampler arrays (one per stage with
 *                       samplers) written, and taken from an earlier draw
 *   samp_shared         sampler arrays not written because an array with the
 *                       same contents is in the state BO already (sampler
 *                       sharing, genX_draw_bindings.c; counted in neither
 *                       of the two above)
 *   get_programs, signature_hits     program lookups per draw, and those
 *                       answered by the signature cache
 *   draw_ns             inside emit_draw (G4VK_PERF=2 only)
 *   dyn_full, dyn_delta, dyn_skip   graphics pipeline binds that copied
 *                       the pipeline's dynamic state in full (the runtime's
 *                       copy), only the bits that changed at the same bind
 *                       before, or nothing (already in force; g4vk_shader.c)
 *   dirty_fast, dirty_partial   application draws that took the all-clean
 *                       early-out, and those that re-derived only some
 *                       groups (genX_draw.c "Dirty tracking"); the others
 *                       ran every group
 *   ubo_pushes          UBO ranges recorded for a copy into CURBE at submit
 *                       time (genX_draw.c "UBO range push")
 *   vb_repacks          draws whose vertex bindings of stride 2048 were
 *                       repacked by a CPU job (genX_draw.c "Vertex strides
 *                       above the pitch field")
 *   ds_redirects        depth layers or levels redirected to a layer-0
 *                       temporary for a pixel shader computing depth
 *                       (genX_draw.c "Computed depth into a layer or level")
 *   blt_clears          load-op colour clears done with XY_COLOR_BLT
 *                       (G4VK_DEBUG=xbltclear, genX_blt.c)
 *   curbe_mru_hits      CURBEs not written because an earlier copy of the
 *                       same epoch has the same contents (emit_curbe; counted
 *                       in neither emit_curbe nor skip_curbe)
 *   ubo_adapt_push, ubo_adapt_pull   application draws with UBO push
 *                       candidates that the adaptive choice let push, and
 *                       that it made pull (genX_draw.c "Adaptive UBO push")
 *   ubo_adapt_switches  draws at which that choice changed (a variant
 *                       switch); ubo_adapt_flips: changes of the small-draw
 *                       mode
 */
#define G4VK_CMD_STATS(X)                                                   \
   X(draws) X(internal_draws) X(state_bytes) X(batch_bytes) X(relocs)       \
   X(dirty_fast) X(dirty_partial)                                           \
   X(state_bos) X(batch_bos) X(segments) X(host_ops) X(mi_flushes)          \
   X(barriers) X(barriers_trimmed) X(flushes_trimmed)                       \
   X(emit_viewports) X(emit_vs) X(emit_gs) X(emit_clip) X(emit_sf)          \
   X(emit_wm) X(emit_cc) X(emit_psp) X(emit_btp) X(emit_curbe)              \
   X(emit_curbe_only) X(emit_cc_color) X(emit_bias_clamp) X(emit_ve)        \
   X(emit_vb) X(emit_ib) X(emit_fb) X(emit_sba) X(emit_render_context)      \
   X(surface_states) X(sampler_states)                                      \
   X(skip_viewports) X(skip_vs) X(skip_gs) X(skip_clip) X(skip_sf)          \
   X(skip_wm) X(skip_cc) X(skip_psp) X(skip_btp) X(skip_curbe)              \
   X(skip_cc_color) X(skip_bias_clamp) X(skip_ve) X(skip_vb) X(skip_ib)     \
   X(skip_bindings)                                                         \
   X(bt_emitted) X(bt_reused) X(ss_packed) X(ss_copied) X(ss_reused)        \
   X(samp_emitted) X(samp_reused) X(samp_shared)                            \
   X(get_programs) X(signature_hits)                                        \
   X(dyn_full) X(dyn_delta) X(dyn_skip)                                     \
   X(ubo_pushes) X(curbe_mru_hits)                                          \
   X(ubo_adapt_push) X(ubo_adapt_pull) X(ubo_adapt_switches) X(ubo_adapt_flips) \
   X(vb_repacks) X(ds_redirects) X(blt_clears)                              \
   X(draw_ns)

/* Per device:
 *
 *   cmd_submits, cmd_resubmits   command buffers submitted, and those of
 *                       them submitted before since their recording
 *   variant_lookups     VS/FS/CLIP/SF variant hash lookups
 *   variant_compiles, compile_ns
 *   variant_waits       lookups that waited for another thread's compile of
 *                       the same key (g4vk_shader.c variant_get)
 *   variant_restores    VS/FS variants taken from pipeline cache data instead
 *                       of being compiled (g4vk_shader.c "Serialized
 *                       shaders")
 *   gem_creates, gem_create_bytes, mmaps
 *   bo_cache_hits, bo_cache_misses   g4vk_bo_cache_get calls served from
 *                       the device's BO cache, and those that created a BO
 *   bo_cached_bytes     bytes handed out from the cache (GEM_CREATE bytes
 *                       saved), not the bytes currently cached
 *   cmd_bo_kept_hits    batch and state BOs a recording took from those its
 *                       command buffer kept at its last reset (no BO-cache
 *                       get, no GEM_BUSY)
 *   execbufs
 *   exec_objects        validation-list entries, summed;
 *   exec_objects_max    the largest list (a maximum: the delta line shows
 *                       the interval's)
 *   exec_relocs         relocation entries passed
 *   exec_presumed_mismatch   entries whose presumed offset differs from the
 *                       target's last known placement (a proxy for the
 *                       relocations the kernel rewrites)
 *   exec_no_reloc, exec_no_reloc_refused   execbufs with I915_EXEC_NO_RELOC,
 *                       and those with relocations where it could not be
 *                       set (a stale presumed value or an unbound target;
 *                       G4VK_DEBUG=forcereloc counts neither)
 *   exec_moved          objects the kernel placed elsewhere than the
 *                       execbuf said (evicted or moved since the last one)
 *   exec_no_reloc_moved NO_RELOC execbufs in which an object moved: the
 *                       kernel had to relocate despite the flag
 *   execbuf_ns          inside the execbuf ioctl
 *   gem_waits, gem_wait_ns
 *   cpu_job_ns          host operations run at submit time
 *   ubo_push_bytes, ubo_push_waits, ubo_push_ns   UBO range copies into
 *                       CURBE at submit time: bytes copied, waits for the
 *                       memory to go idle (a device-writable alias bound
 *                       after the draw was recorded), time
 *   cf_flattened        VS/FS variants compiled again with flattened
 *                       control flow (the mask stacks, g4vk_nir_flatten.c)
 *   ubo_push_flushes    source ranges whose cache lines those copies flushed
 *                       (each distinct range once per segment; the copies of
 *                       the other ranges read lines already fetched)
 *   wait_spins          fence/semaphore waits that took the adaptive path
 *                       (predicted to end within G4VK_WAITSPIN's limit)
 *   wait_spin_hits      of them, waits that saw the signal while polling
 *   wait_sleeps         of them, waits that slept on a timer before polling
 *   wait_late           of them, waits that found the signal already there
 *                       after the timed sleep (overslept)
 *   wait_blocked        of them, waits that polled past the window and then
 *                       blocked in SYNCOBJ_WAIT
 *   wait_poll_ns        time spent polling
 *   wait_backoff        waits predicted to end soon that blocked at once
 *                       because recent adaptive waits mostly missed
 *   pipeline_compiles   of variant_compiles, those at pipeline creation
 *                       (g4vk_shader.c prebuild_programs)
 *   draw_compiles       of variant_compiles, those while a draw was recorded
 *                       (internal draws included): what the prediction at
 *                       creation missed.  Both are differences of the device
 *                       counter, so compiles of other threads at the same
 *                       time are counted too
 */
#define G4VK_DEV_STATS(X)                                                   \
   X(cmd_submits) X(cmd_resubmits)                                          \
   X(variant_lookups) X(variant_compiles) X(compile_ns) X(variant_waits)    \
   X(variant_restores) X(cf_flattened)                                      \
   X(gem_creates) X(gem_create_bytes) X(mmaps)                              \
   X(bo_cache_hits) X(bo_cache_misses) X(bo_cached_bytes)                   \
   X(cmd_bo_kept_hits)                                                      \
   X(execbufs) X(exec_objects) X(exec_objects_max) X(exec_relocs)           \
   X(exec_presumed_mismatch) X(exec_no_reloc) X(exec_no_reloc_refused)      \
   X(exec_moved) X(exec_no_reloc_moved)                                     \
   X(execbuf_ns) X(gem_waits) X(gem_wait_ns) X(cpu_job_ns)                 \
   X(ubo_push_bytes) X(ubo_push_waits) X(ubo_push_ns) X(ubo_push_flushes)  \
   X(wait_spins) X(wait_spin_hits) X(wait_sleeps) X(wait_late)              \
   X(wait_blocked) X(wait_poll_ns) X(wait_backoff)                          \
   X(pipeline_compiles) X(draw_compiles)

/* One index space: the command-buffer counters first, at the same index in
 * the device totals.
 */
enum g4vk_stat {
#define G4VK_STAT_ENUM(name) G4VK_STAT_##name,
   G4VK_CMD_STATS(G4VK_STAT_ENUM)
   G4VK_DEV_STATS(G4VK_STAT_ENUM)
#undef G4VK_STAT_ENUM
   G4VK_STAT_COUNT,
};

/* The number of command-buffer counters: the first device counter. */
#define G4VK_STAT_CMD_COUNT G4VK_STAT_cmd_submits

/* G4VK_PERF (0: off) and G4VK_DEBUG (G4VK_DEBUG_*), read at device
 * creation.  64 bits since bits 0-31 were all assigned or reserved; the
 * draw capture header (g4sim_capture_format.h) records bits 0-31 only.
 */
extern int g4vk_perf;
extern uint64_t g4vk_debug;

/* The flattening level G4VK_DEBUG=flattencf starts every VS/FS variant at
 * (G4VK_FLATTEN), 0 without it; fixed at the first parse too.
 */
extern unsigned g4vk_forced_flatten;

#define G4VK_DEBUG_NOSTATECACHE (1ull << 0)
#define G4VK_DEBUG_NOPROGCACHE  (1ull << 1)
#define G4VK_DEBUG_FORCERELOC   (1ull << 2)
#define G4VK_DEBUG_NOBINDCACHE  (1ull << 3)
#define G4VK_DEBUG_LINEARSCANOUT (1ull << 8)
#define G4VK_DEBUG_CAPTURE      (1ull << 9)
#define G4VK_DEBUG_NOIDIVLOWER  (1ull << 10)
#define G4VK_DEBUG_NOFPOWLOWER  (1ull << 11)
/* Filtered cube lookups always take the software (ld) path of
 * g4vk_nir_tex.c instead of the hardware filter inside a face.
 */
#define G4VK_DEBUG_CUBESOFT     (1ull << 12)
/* Every image gets the 2D-array layout, never the Gen4 cube layout
 * (g4vk_CreateImage): all cube views take the emulated path.
 */
#define G4VK_DEBUG_NOCUBELAYOUT (1ull << 13)
/* (14 to 18 are reserved.) */
#define G4VK_DEBUG_NODIRTY      (1ull << 19)
#define G4VK_DEBUG_CHECKDIRTY   (1ull << 20)
#define G4VK_DEBUG_NOSAMPLERSHARE (1ull << 21)
#define G4VK_DEBUG_NODYNSKIP    (1ull << 22)
/* Experiment switches (see above), off by default. */
#define G4VK_DEBUG_XFLUSHDEDUP  (1ull << 23)
#define G4VK_DEBUG_XFBFLUSH     (1ull << 24)
#define G4VK_DEBUG_XSPLITFLUSH  (1ull << 25)
#define G4VK_DEBUG_XTAILFLUSH   (1ull << 26)
#define G4VK_DEBUG_XSBATEXINV   (1ull << 27)
/* The geometry round's A/B switches (see above). */
#define G4VK_DEBUG_NOURBOPT     (1ull << 28)
#define G4VK_DEBUG_NOVARYLINK   (1ull << 29)
#define G4VK_DEBUG_NOVARYFLAT   (1ull << 30)
/* UBO range push A/B (see above). */
#define G4VK_DEBUG_NOUBOPUSH    (1ull << 31)
#define G4VK_DEBUG_NOUBOPUSHADAPT (1ull << 36)
/* perf-small: the adaptive UBO push does not price the CURBE rewrite of a
 * draw that changes only push constants (the model of perf-ubopush2).
 */
#define G4VK_DEBUG_NOPCREWRITE  (1ull << 37)
/* perf-small: load-op and vkCmdClearAttachments depth/stencil clears in a
 * draw of their own, not in the first colour clear's draw.
 */
#define G4VK_DEBUG_NOCLEARMERGE (1ull << 38)
/* perf-small experiment (off by default): load-op clears of whole colour
 * levels with XY_COLOR_BLT (genX_blt.c).
 */
#define G4VK_DEBUG_XBLTCLEAR    (1ull << 39)
/* perf-small: the internal program-cache entry is dropped at every reset
 * (as before), not kept across recordings.
 */
#define G4VK_DEBUG_NOPROGKEEP   (1ull << 40)
/* Bits from 32 on: g4vk_debug is 64 bits wide; a capture
 * header records the low 32 (g4sim_capture_format.h).
 */
/* Every VS/FS variant compiled with flattened control flow at level
 * G4VK_FLATTEN (1-3, default 3), whether it fits the mask stacks or not:
 * a test switch for g4vk_nir_flatten.c (simulator corpus, dEQP).
 */
#define G4VK_DEBUG_FLATTENCF    (1ull << 32)
/* Experiment switch (driver/tools/depthlayer): a pixel shader computing
 * depth into a depth layer or level other than 0 is drawn directly, with
 * neither the layer-0 temporary nor the refusal.  Reaches the measured
 * GPU hang; only for the hardware experiment under the watchdog.
 */
#define G4VK_DEBUG_XDEPTHLAYER  (1ull << 33)
/* Vertex bindings of stride 2048: the CPU job checks every repacked
 * attribute against the source buffer and logs the counts.
 */
#define G4VK_DEBUG_CHECKREPACK  (1ull << 34)
/* A VS/FS variant that did not fit the mask stacks: one warning-level line
 * with its nesting before and after and the flattening level that fitted
 * (g4vk_shader.c variant_build).
 */
#define G4VK_DEBUG_CFNOTE       (1ull << 35)
/* Experiment (can hang the X200s): accept VS/FS kernels whose jumps the
 * check in g4vk_shader.c (jump_mismatch) rejects, i.e. a jump that does
 * not reach its structural target through the 16-bit Jump Count.  Without
 * driver/patches/0009 the graphicsfuzz.spv-* shaders (a while 40712 units
 * back) never finished drawing on the GM45 (hw-int12).
 */
#define G4VK_DEBUG_XBIGKERNEL   (1ull << 41)
/* perf-frame: a device without the timelineSemaphore feature enabled
 * submits in the runtime's DEFERRED mode anyway (as every device did since
 * timeline semaphores were added), not in IMMEDIATE mode.
 */
#define G4VK_DEBUG_NOSUBMITIMM  (1ull << 42)
/* perf-frame: vkBeginCommandBuffer runs the full recording-state reset a
 * second time after the implicit reset, and clears the pipeline dynamic
 * state tracking and the counters with whole-structure memsets.
 */
#define G4VK_DEBUG_NOBEGINFAST  (1ull << 43)
/* perf-frame: a command buffer reset returns its first batch BO and its
 * first state BO to the device's BO cache (GEM_BUSY on the next get), as
 * before, instead of keeping them for the next recording.
 */
#define G4VK_DEBUG_NOCMDKEEP    (1ull << 44)
/* perf-frame: every kernel in a BO of its own (offset 0), as before the
 * kernel heap (g4vk_shader.c kernel_alloc).
 */
#define G4VK_DEBUG_NOKERNELHEAP (1ull << 45)
/* perf-frame: the application entries of the program signature cache
 * are dropped at every reset (as before), not kept across recordings.
 */
#define G4VK_DEBUG_NOAPPPROGKEEP (1ull << 46)
/* perf-frame2: clears draw two triangles per rectangle (TRILIST through
 * the CLIP unit and the SF viewport transform), as before, instead of one
 * RECTLIST rectangle in screen space (genX_draw.c emit_rect_draw).
 */
#define G4VK_DEBUG_NORECTCLEAR  (1ull << 47)
/* perf-frame2: every flush as before: a barrier right after an equal one,
 * the framebuffer's MI_FLUSH and STATE_BASE_ADDRESS's texture cache
 * invalidate right after the render context's (the last two are what the
 * xfbflush and xsbatexinv experiments left out; g4vk_flush_trim).
 */
#define G4VK_DEBUG_NOFLUSHTRIM  (1ull << 48)
/* perf-frame2: state allocations that the caller writes in full are zeroed
 * first anyway, as before (g4vk_cmd_buffer_state_alloc_raw).
 */
#define G4VK_DEBUG_NOSTATERAW   (1ull << 49)
/* perf-frame3: the WSI's present submission without command buffers is
 * an execbuf of the trivial batch through the queue (no copy_sync_payloads),
 * as before.
 */
#define G4VK_DEBUG_NOWSICOPY    (1ull << 50)
/* perf-frame3: the WSI emulates implicit sync with sync files (SYNC_FD in
 * its semaphore export types: a dma-buf semaphore per swapchain, sync-file
 * import at present and export at acquire), as before, instead of leaving
 * it to i915 (g4vk_wsi.c).  Read when the physical device is created.
 */
#define G4VK_DEBUG_NOWSIIMPLICIT (1ull << 51)
/* perf-frame3: a ONE_TIME_SUBMIT command buffer's recording state is reset
 * in its next reset (vkBeginCommandBuffer), as before, not right after its
 * submission (g4vk_cmd_buffer_submitted).
 */
#define G4VK_DEBUG_NOPRESUBMITRESET (1ull << 52)
/* perf-frame3: every binary syncobj reset (vkResetFences, the runtime's
 * reset of waited semaphores) is a SYNCOBJ_RESET ioctl at once, as before,
 * instead of being left to the next signal (g4vk_queue.c "Binary
 * syncobjs").
 */
#define G4VK_DEBUG_NOLAZYRESET  (1ull << 53)
/* perf-frame4: every fence and semaphore wait blocks in SYNCOBJ_WAIT at
 * once, as before, without the adaptive sleep-then-poll of a wait predicted
 * to end soon (g4vk_queue.c "Adaptive wait"; G4VK_WAITSPIN sets its
 * parameters).  Read at device creation.
 */
#define G4VK_DEBUG_NOWAITSPIN   (1ull << 54)
/* The bits fixed at the first parse (see above): every switch that changes
 * the code compiled for a variant key.  A switch that only changes the keys
 * (novarylink, noubopush, ...) does not belong here.
 */
#define G4VK_DEBUG_LOWERING_BITS (G4VK_DEBUG_NOIDIVLOWER | G4VK_DEBUG_NOFPOWLOWER | \
                                  G4VK_DEBUG_CUBESOFT | G4VK_DEBUG_FLATTENCF | \
                                  G4VK_DEBUG_XBIGKERNEL)

struct g4vk_cmd_stats {
   uint64_t v[G4VK_STAT_CMD_COUNT];
   /* Folded into the device totals since the recording began. */
   bool submitted;
};

struct g4vk_device_stats {
   uint64_t v[G4VK_STAT_COUNT];
   /* The totals at the last delta line. */
   uint64_t last[G4VK_STAT_COUNT];
   /* exec_objects_max since the last delta line. */
   uint64_t interval_objects_max;
   int64_t start_ns, last_ns;
   simple_mtx_t lock;
};

#define g4vk_stat_cmd(cmd, name, n)                                         \
   do {                                                                     \
      if (unlikely(g4vk_perf))                                              \
         (cmd)->stats.v[G4VK_STAT_##name] += (n);                           \
   } while (0)

#define g4vk_stat_dev(dev, name, n)                                         \
   do {                                                                     \
      if (unlikely(g4vk_perf))                                              \
         p_atomic_add(&(dev)->stats.v[G4VK_STAT_##name], (uint64_t)(n));    \
   } while (0)

/* The value of a device counter now (0 without G4VK_PERF). */
#define g4vk_stat_dev_read(dev, name)                                       \
   (unlikely(g4vk_perf) ? p_atomic_read(&(dev)->stats.v[G4VK_STAT_##name]) : \
                          0)

struct g4vk_device;
struct g4vk_cmd_buffer;

/* Reads G4VK_PERF and G4VK_DEBUG (physical device creation, before the
 * compiler, and g4vk_CreateDevice).
 */
void g4vk_stats_parse_env(void);
void g4vk_stats_device_init(struct g4vk_device *device);
/* Prints the totals (G4VK_PERF set). */
void g4vk_stats_device_finish(struct g4vk_device *device);
/* At each submission of @cmd: adds its recording counters to the device. */
void g4vk_stats_submit_cmd(struct g4vk_device *device,
                           struct g4vk_cmd_buffer *cmd);
/* One execbuf with @count validation-list entries. */
void g4vk_stats_exec_objects(struct g4vk_device *device, uint32_t count);
/* Prints the deltas if about a second has passed since the last line. */
void g4vk_stats_tick(struct g4vk_device *device);

#endif /* G4VK_STATS_H */
