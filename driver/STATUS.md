# g4vk status (release 1.0.2 plus the refactor round)

Driver: `src/intel/vulkan_gen4` (prefix `g4vk_`, ICD `intel_gen4_icd.json`,
library `libvulkan_intel_gen4.so`). Accepts only devinfo ver 4 / platform g4x
(verx10 45, e.g. GM45 8086:2a42); every other device gets
`VK_ERROR_INCOMPATIBLE_DRIVER`. Reports Vulkan 1.1, driverID
`VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA`, conformanceVersion 0.0.0.0, and logs a
"not conformant" warning (silence: `MESA_VK_IGNORE_CONFORMANCE_WARNING=1`).

Legend:

* **implemented**: works as described, verified as listed under
  Verification.
* **claimed, not implemented**: advertised to applications, but no code
  behind it yet. *native* means the hardware does it and only the driver
  code is missing; *emulated* means the hardware cannot do it and a planned
  shader/CPU/multi-pass path has to provide it.
* **not claimed**: reported as unsupported (feature false, limit 0, format
  feature bit absent).
* **under-claim**: reported below the Vulkan 1.1 requirement, so the driver
  does not meet 1.1 until it is raised.

Since M5a the GPU side covers: indirect draws (including the Count
variants), multiview, up to 8 colour attachments with dual-source blending,
1D/2D/3D/cube/array textures with view swizzles and level/layer subsets,
uniform texel buffers, unnormalized samplers, input attachments,
`vkCmdBlitImage`, depth/stencil `vkCmdCopyImage` and stencil uploads,
compressed (BC1-BC5) copies, user clip distances, polygon modes LINE/POINT,
and robust vertex/uniform-buffer reads. M5b part 1 adds compute pipelines
run on the CPU by an embedded llvmpipe (see "Compute on the CPU"), with
storage buffers, storage images, storage texel buffers, shared memory,
atomics, barriers and the Vulkan memory model; read-only storage buffers
and storage images in vertex and fragment shaders; and occlusion queries.
M5b part 2 adds 4x multisampling as supersampling on surfaces of twice
the width and height (see "Multisampling"), with resolves, sample shading,
sample masks and alpha-to-coverage, and emulates in the shader what the
Gen4 sampler lacks: depth compares on cube and array textures,
`textureGather`, `textureQueryLod`, integer `textureLod`/`textureGrad` in
vertex shaders, cube views of images with the 2D-array layout, and 3D
border clamping on R alone (see Textures). Pipeline statistics and
M6 claims `textureCompressionBC` (BC1-BC5 sampled natively, BC6H/BC7
decoded on the CPU after every write; see Formats) and adds
`VK_KHR_create_renderpass2` and other extensions the common runtime and
the existing code provide (see Extensions), and implements the device-side
event commands as CPU jobs. Pipeline statistics queries are
still a refusal with a logged reason or a generated stub (timestamps are
implemented since the gap-rest round, verified on the X200s in hw-int9); it puts the command
buffer into the error state, so `vkEndCommandBuffer` returns
`VK_ERROR_FEATURE_NOT_PRESENT` and the work is never submitted. Nothing
reports success for work that was not done.

## Object and query entrypoints

| Item | Status | Notes |
|---|---|---|
| Instance create/destroy, enumeration, instance extensions | implemented | debug_report/utils, device_group_creation, external_*_capabilities, get_physical_device_properties2, surface, get_surface_capabilities2, xcb/xlib/headless surface |
| Device gate (g4x only) | implemented | hsw, ilk, brw (Gen4.0) refused under the shim |
| Properties / Properties2, Features / Features2 | implemented | table-driven (`vk_properties`, `vk_features`) |
| Device and pipeline-cache UUIDs | implemented | `intel_uuid_compute_*`, blake3 of build-id + PCI id |
| Format / image-format / sparse / external-buffer queries | implemented | from ISL predicates for this devinfo (see Formats) |
| Memory properties | implemented | 1 heap = min(3/4 GTT, 3/4 RAM); see Memory |
| Queue family properties | implemented | 1 family, 1 queue, GRAPHICS, COMPUTE and TRANSFER, timestampValidBits 44 (gap-rest round, verified on the X200s in hw-int9; see "Timestamps") |
| WSI surface queries | implemented | common WSI, syncobj-based |
| vkCreateDevice / DestroyDevice / GetDeviceQueue(2) | implemented | own render-node fd, one GEM context per device |
| vkCreateImage / DestroyImage / GetImageMemoryRequirements(2) | implemented | ISL layout; 1 or 4 samples (a 4-sample image is a single-sample surface of 2W x 2H, see "Multisampling"); colour linear or X-tiled, depth Y-tiled; 24-bit depth always laid out as D24_UNORM_S8_UINT (docs/research/07 D5); WSI scanout images (`wsi_legacy_scanout`) X-tiled when the physical-device probe finds `I915_GEM_SET_TILING(X)` honoured (returned mode and stride checked, then `GET_TILING`), linear otherwise or with `G4VK_DEBUG=linearscanout`, and they report `requiresDedicatedAllocation` (run on the X200s, see Swapchains); images bound to swapchain memory through `wsi_common_create_swapchain_image`. A cube-compatible image gets the Gen4 cube layout (isl `GFX4_3D`: faces are not reduced per mip, G45 PRM Vol 1a 6.17.4.1) only with exactly 6 layers (ISL asserts it); with more layers it is a 2D array. Since M7a an image larger than one allocation (1 GiB, `maxMemoryAllocationSize`; for emulated BC6H/BC7 including the decoded shadow) fails with `VK_ERROR_OUT_OF_DEVICE_MEMORY` (`maxResourceSize` stays 2^31, the spec minimum), and sparse and protected create flags are refused with `VK_ERROR_FEATURE_NOT_PRESENT` |
| Image binding, views, `vkGetImageSubresourceLayout` | implemented | ISL offsets/pitches; `VkBindImageMemorySwapchainInfoKHR`. A WSI scanout image is refused (`VK_ERROR_OUT_OF_DEVICE_MEMORY`) on memory whose kernel tiling or stride does not match its layout, i.e. on anything but its own dedicated allocation or the memory of a swapchain image (common WSI only ever does those). Views with level/layer subsets and component swizzles (see Textures) |
| Memory allocation, map/unmap, flush/invalidate, commitment | implemented | one GEM object per allocation, WC mmap through `MMAP_OFFSET` (see Memory); a dedicated allocation for an X-tiled WSI scanout image gets `I915_GEM_SET_TILING(X, ISL row pitch)` before export or binding, and fails with `VK_ERROR_OUT_OF_DEVICE_MEMORY` unless the kernel returns X with that stride; imports refused; 1 GiB per allocation; allocations are counted against the heap size (since M7a: GEM_CREATE is lazy and never fails for lack of memory, so past the heap `vkAllocateMemory` returns `VK_ERROR_OUT_OF_DEVICE_MEMORY` instead of a later SIGBUS, OOM kill or failed execbuf; internal BOs are not counted); the first map of a BO is published with a compare-and-swap; dma-buf export for WSI |
| `vkGetMemoryFdKHR` | implemented (WSI only) | `DRM_IOCTL_PRIME_HANDLE_TO_FD`; reached by the common WSI code through the unchecked dispatch, `VK_KHR_external_memory_fd` is not advertised |
| Buffers, buffer views, memory requirements, bind (1 and 2) | implemented | alignment 64; sparse/protected refused with `VK_ERROR_FEATURE_NOT_PRESENT` |
| Samplers | implemented | SAMPLER_STATE packed per draw from the create info (see Textures) |
| Shader modules, pipeline layouts, pipeline caches, render passes, framebuffers, descriptor update templates | implemented (objects) | common runtime |
| Descriptor set layouts, pools, sets, updates and copies | implemented | 1024 descriptors per layout; read at draw time (see Descriptors) |
| Events | implemented | state in host memory: `vkSetEvent`/`vkResetEvent`/`vkGetEventStatus` on the host; since M6 `vkCmdSetEvent`/`vkCmdResetEvent`/`vkCmdWaitEvents` (1 and 2) are CPU jobs (see "Compute on the CPU", Dispatch) on the same state: set and reset run once everything recorded before them has executed; a wait polls the state (20 us sleeps), then emits the full barrier. Gen4 has no command that waits on memory. Inside a render pass a wait is only the barrier (only events set by earlier device commands may be waited on there, and the jobs' order satisfies them). A wait on an event that is never set (for example one the submitting thread would set after `vkQueueSubmit` returns, which it cannot do while the submission blocks it) fails the submission with `VK_ERROR_DEVICE_LOST` after 10 s |
| Query pools | implemented (occlusion, timestamp) | at most 2^20 queries per pool (`VK_ERROR_OUT_OF_DEVICE_MEMORY` above; slot offsets in 64 bits); see "Occlusion queries" under Graphics and "Timestamps" (gap-rest round, verified on the X200s in hw-int9). Pipeline-statistics pools are objects only: `vkCmdBeginQuery`, resets and copies on them put the command buffer into the error state (`pipelineStatisticsQuery` false). `vkResetQueryPool` (`VK_EXT_host_query_reset`) clears the slots on the CPU |
| Graphics pipelines | implemented | see Graphics |
| Compute pipelines, `vkCmdDispatch`, `vkCmdDispatchBase`, `vkCmdDispatchIndirect` | implemented (CPU) | see "Compute on the CPU" |
| Command pools, command buffers (primary), begin/end/reset | implemented | batches emitted into WC-mapped GEM objects, chained with `MI_BATCH_BUFFER_START` (32 KiB first BO, doubling to 1 MiB; 8 KiB for each later segment); 256 KiB state BOs; split into segments around host operations (indirect draws, CPU jobs; see Indirect draws); temporaries of transfers live until reset. Batch, state and temporary BOs come from a device-level BO cache (size buckets, at most 16 MiB, entries idle for over 1 s freed, `GEM_BUSY` checked before reuse) and keep their WC map and presumed offset |
| Secondary command buffers / `vkCmdExecuteCommands` | implemented | own no batch BO; recorded into a common `vk_cmd_queue` and replayed into the primary by `vk_common_CmdExecuteCommands` (the inherited framebuffer may be `VK_NULL_HANDLE`, so they are emitted once the primary's attachments are known); 6050 CTS cases pass in the M6 sweep |
| `vkCmdPipelineBarrier(2)` | implemented | conservative `MI_FLUSH` (render-cache flush, state/instruction cache invalidate), then a `PIPE_CONTROL` with Texture Cache Flush Enable: on the G45 MI_FLUSH does not invalidate the sampler cache (crocus uses the PIPE_CONTROL bit on G4X; the kernel's G4X flush between batches leaves the cache alone too). Every segment's first draw also invalidates it after `PIPELINE_SELECT`. Before M6 only MI_FLUSH was emitted, on the assumption (docs/research/07 E4) that holds for the 965 |
| vkQueueSubmit / vkQueueSubmit2 | implemented | one `execbuffer2` per command buffer segment on the render ring and the device's GEM context (non-recoverable), passing only the segment's own batch and state BOs and their relocation targets: relocations with presumed offsets, `I915_EXEC_HANDLE_LUT`, and `I915_EXEC_NO_RELOC` when every relocation's presumed value is the target's last known placement and no target is unplaced (the kernel still relocates if it moved an object: shown on kernel 6.8 with `driver/tools/k1test`, which forces a target to a new placement under NO_RELOC and checks the rewritten address and the GPU's write; `exec_moved` counts such moves; `G4VK_DEBUG=forcereloc` never sets it); the execbuf arrays stay allocated in the queue between submissions; waits on the first execbuf, signals on the last, via `I915_EXEC_FENCE_ARRAY` (an execbuf without fences passes a zero `cliprects_ptr`: before M6 the next segment after a semaphore wait reused the cleared array's pointer, i915 rejected it with EINVAL and the device was lost, `synchronization.*.binary_semaphore.*` with compute readers); a submit with no command buffers but with semaphores or a fence runs an 8-byte trivial batch; a failed execbuf other than ENOMEM/ENOSPC marks the device lost; since M7a any failure after an execbuf of the same submit has reached the kernel also marks the device lost (the earlier segments have run and the signal semaphores and fence were never attached, so an out-of-memory code would leave waiters blocked), and a failed execbuf invalidates the presumed offsets of the command buffer's relocations |
| Fences, binary semaphores | implemented | common runtime on DRM syncobj, signalled by the kernel when the batch completes |
| Timeline semaphores | implemented (emulated; gap-rest2 round, verified on the X200s in hw-int12) | `VK_KHR_timeline_semaphore` (`timelineSemaphore` true, `maxTimelineSemaphoreValueDifference` UINT64_MAX) through the common runtime's `vk_sync_timeline` over the binary syncobj type: every device runs in the deferred submit mode (Mesa's `VK_DEVICE_TIMELINE_MODE_EMULATED`, no submit thread; also for applications that never create a timeline semaphore; a submission that waits on a timeline point not yet submitted is held until the point is submitted or signalled from the host), and the driver itself only ever sees binary syncobjs; the kernel's timeline syncobjs are not used (the syncobj type keeps the timeline feature masked). The crash that withdrew the gap-rest attempt (SIGSEGV in `vk_sync_signal_unwrap` from `vk_queue_flush` on a host-signal thread, `synchronization.timeline_semaphore.device_host.*`) came from the no-op shim: drm-shim gave every syncobj handle 1 and let every wait succeed at once, so `vkWaitForFences` returned before the deferred submission had reached the kernel, the test destroyed its fence, and the later flush signalled freed memory. With the shim's syncobj model (`driver/patches/0007`, `DRM_SHIM_SYNCOBJ=1`, set by the shim gate, validate and apps-shim) the case passes. Needed for mpv (secondary application). On the X200s (hw-int12): `synchronization.*timeline*` 1/4 69 Pass, `synchronization.*` 1/16 135 Pass, no failure or timeout (the `synchronization2.*` timeline cases are NotSupported: no `VK_KHR_synchronization2`); vkcube, vkmark (276), g4bench and Quake3e unchanged against the build before the round; mpv plays on it (Applications) |
| vkQueueWaitIdle / vkDeviceWaitIdle | implemented | common runtime (submits the trivial batch and waits on it) |
| Swapchains (`vkCreateSwapchainKHR`, acquire, present) | implemented | common WSI, X11 DRI3/Present (xcb and xlib): native images exported as dma-bufs without modifiers (legacy scanout, one dedicated allocation each), implicit fencing through the render-target relocations. Images linear until the performance work; since package S X-tiled with the kernel tiling set on the BO, which the X server's crocus reads back with `GET_TILING` on import (rendering to a linear target measured 3x slower). Run on the X200s (kernel 6.8, modesetting, openbox): `driver/tools/tiling_probe` passes (X with the requested stride for 128 to 1440 pixels wide, `GET_TILING` X after a PRIME import on a second fd, a stride that is not a multiple of 512 refused); screenshots of vkcube at 500x500, 1001x701 and 1280x800 and during moves, resizes (down to 1x1), partial occlusion, full screen on and off and minimise show no garbage or skew, and the 1001x701 window is pixel-identical to the linear layout; vkcube 1280x800 IMMEDIATE 101 to 139 fps, vkmark 800x600 IMMEDIATE score 197 to 261. Full-screen windows are flipped with MAILBOX and FIFO (the primary plane alternates between the swapchain images) and copied with IMMEDIATE, linear or tiled alike: i915 leaves G4X out of async flips (`artifacts/perf/kernel-asyncflip.md`), and the copy costs about 3.7 ms per frame at 1440x900, before and after package S. `G4VK_DEBUG=linearscanout` restores the linear images for A/B runs. Images of the buffer-blit paths (`MESA_VK_WSI_DEBUG=buffer`, X server on another GPU) are ordinary optimal images and were X-tiled before |
| `INTEL_DEBUG=bat` | implemented | prints every submitted batch BO with the Gen4.5 decoder, including the unit states, kernels, viewports, binding tables and surface states it points at. Under the shim every BO has address 0, so pointed-at state is decoded from the wrong BO; only hardware decodes are meaningful |
| `INTEL_DEBUG=vs,fs` | implemented | elk dumps the NIR and the generated kernels per application-shader variant (the internal shaders are not dumped) |
| `G4VK_PERF=1` / `=2` | implemented | performance counters (`g4vk_stats.h`): recording counters per command buffer (draws, state and batch bytes, relocations, BOs, segments, host operations, flushes, barriers, emit groups, surface and sampler states, program lookups), folded into the device totals at every submission; device counters for variant lookups and compiles, GEM creates and mmaps, execbufs (objects, relocation entries, presumed-offset mismatches, ioctl time), GEM waits and host-operation time. Non-zero deltas go to stderr about once per second (`g4vk perf: +1.000s name=value ...`), totals at device destroy (`g4vk perf total:`). `=2` adds the time inside each draw's emission (`draw_ns`). `bt_emitted`/`bt_reused`, `ss_packed`/`ss_copied`/`ss_reused`, `samp_emitted`/`samp_reused` and `skip_bindings` count the binding cache (package D); `exec_no_reloc`/`exec_no_reloc_refused` count the NO_RELOC decision; `bo_cache_hits`/`misses` count BO cache lookups and `bo_cached_bytes` the bytes handed out from the cache. Off: one branch on a global per hook. The hand benchmark that reports against them is `driver/tools/g4bench` |
| `G4VK_DEBUG=nostatecache` | implemented | every draw-time cache off: the emitted state is forgotten before every draw and emitted again, programs are looked up per draw, bindings are packed without the binding cache, the view templates or the stored key bits, sampler arrays are not shared and the pipeline dynamic state is copied in full at every bind. The reference side of `driver/tools/g4bench/run-toggle.sh`, `run-bindcache.sh` and the validator's mode B; since the refactor round it covers what `noprogcache`, `nobindcache`, `nosamplershare` and `nodynskip` switched off |
| Program signature cache | implemented | `genX(draw_get_programs)` compares a signature of every input of the variant keys and the CLIP/SF kernel keys (shaders, internal texture swizzle, primitive class, polygon and cull mode, front face, viewport flip, depth bias enable, depth/stencil test and write enables, depth/stencil aspects, the render targets the FS can write, samples, sample mask, alpha-to-coverage, statistics; bias values, viewport size, depth range and depth format only for unfilled triangles with depth bias) with those of the last 8 application draws (least recently used replaced) or of the last internal draw, and reuses the programs of an equal one. For application draws the signature includes what the keys read from descriptors, by value: per texture slot the view's precomputed key bits (views of one format and swizzle compare equal), per sampler slot the sampler; so alternating pipelines, rebinding sets and switching between textures hit. Internal draws whose keys would read descriptors are not cached. The keys are built from the compared inputs alone (`g4vk_prog_key.c`), so a missed input does not compile. Reset at command-buffer reset and begin. `G4VK_DEBUG=nostatecache` disables it; `G4VK_PERF` counts `signature_hits` |
| `G4VK_DEBUG=forcereloc` | implemented | never sets `I915_EXEC_NO_RELOC`, for A/B runs against the NO_RELOC submission |
| `G4VK_DEBUG=linearscanout` | implemented | native swapchain images laid out linear (the behaviour before X-tiled scanout), for A/B runs; also the fallback if X-tiled scanout misbehaves |
| `G4VK_DEBUG=capture` | implemented (shim) | (bit 9) one `.g4c` draw capture per executed draw for the g4sim simulator (`g4vk_capture.c`, format `sim/g4sim_capture_format.h`): the VS, FS, CLIP and SF kernels as uploaded with their variant keys, the prog_data fields of the payloads (register blocks, dispatch enables, CURBE/URB layouts, `urb_setup`, VUE map, params), the unit-state fields that shape the thread payloads, the CURBE as committed, vertex elements, vertex and index data of the draw's range (inside the bound ranges), the 3DPRIMITIVE parameters, viewport, scissor, drawing rectangle and render targets. The kernels and state are serialised when the draw is recorded; the vertex and index data (and indirect parameters, one file per command) are read by a CPU job after the segment holding the draw has executed, so every captured draw ends its batch and the batch counters differ from a run without it. `G4VK_CAPTURE_DIR`, `_FILTER` (app, internal, all), `_RANGE`, `_MAX`, `_MAX_BYTES`, `_NOTE`. Not captured: surfaces and samplers (tier 2), refused draws. Off: one predictable branch per draw. Under the shim `api.smoke.triangle` and g4bench `draws` give captures that `g4sim info` prints with disassembly, and with the variable unset g4bench `draws 64 all` gives the same counters as the build before. Not run on the X200s yet |
| `G4VK_DEBUG=noidivlower` | experiment switch | (bit 10) skips both `nir_lower_idiv` calls (`g4vk_preprocess_nir`, `g4vk_nir_lower_tex_emu`), so integer division and modulo reach elk's Gen4 math-box path, which is wrong for a uniform first operand (After M6 acceptance). For the simulator's regression tests and hardware A/B runs only; never a fix. Latched at the first physical device of the process and part of the pipeline cache UUID, so no cached shader of the other setting is reused. Built and run under the shim only; the hardware A/B run is pending |
| `G4VK_DEBUG=noubopush` | experiment switch | (bit 31) no UBO range is pushed into CURBE: every UBO read is pulled, as before the UBO range push (`ubo_push` key masks 0). For hardware A/B runs and the image compare of the g4bench UBO classes |
| Other `G4VK_DEBUG` switches | implemented | tests and diagnostics: `nodirty`, `checkdirty`, `flattencf`, `cubesoft`, `nocubelayout`, `checkrepack`, `cfnote`, `xdepthlayer` (can hang the GPU; only for `driver/tools/depthlayer --direct`); workaround: `nowaitspin`. The switches of settled rounds were removed ("Refactor round"); sections below that name one refer to the builds they measured |
| `G4VK_DEBUG=nofpowlower` | experiment switch | (bit 11) leaves the compiler option `lower_fpow` false, so `pow` reaches elk's Gen4 POW message (same defect as `noidivlower`). Same latching, cache UUID and verification state as `noidivlower` |
| Every other device entrypoint | fails | generated stub (`g4vk_stubs_gen.py`): logs "vkX is not implemented yet" once; VkResult commands return `VK_ERROR_FEATURE_NOT_PRESENT`, `vkCmd*` commands put the command buffer into that error state, others return 0 or do nothing |

## Indirect draws: mechanism and ordering guarantees

Gen4 cannot load draw parameters from memory (`3DPRIMITIVE` takes them as
immediates), and an indirect buffer's contents are final only when the GPU
work recorded before the draw has executed. The driver therefore splits the
command buffer at every indirect draw and finishes the draw on the CPU at
submit time (deferred patching of a pre-built batch, `struct g4vk_host_op`):

* Recording (`genX(cmd_buffer_draw_indirect)`): all state of the draw is
  emitted as for a direct draw, then the batch is split
  (`g4vk_cmd_buffer_split`: the current batch BO is terminated and a new
  segment begins). For each of the `drawCount` commands the batch gets a
  placeholder `3DPRIMITIVE` of MI_NOOPs, its own draw-parameter vertex
  buffer (draw id i), and a host operation that records where the
  placeholder is and where the command lives (`buffer`, `offset + i *
  stride`, and for the Count variants the count buffer). Multiview replays
  the whole sequence per view. The first segment never has host
  operations.
* Submit (`g4vk_queue.c`): one `execbuffer2` per segment. Before a segment
  that has host operations, the CPU waits (GEM_WAIT on the command buffer's
  first batch BO, which every segment's execbuf references) for the
  previous segment, then runs the operations: each reads its
  `VkDraw(Indexed)IndirectCommand` (and the count) through the
  write-combined map and writes the real `3DPRIMITIVE` (or leaves the
  MI_NOOPs for a zero count / index beyond the draw count) plus
  BaseVertex/BaseInstance into the parameter buffer, then the segment is
  submitted.
* Ordering: the wait covers, in this order, the submission's wait
  semaphores (attached to the first execbuf), every execbuf submitted
  earlier on this queue (the render ring executes one context's requests in
  order), and every command recorded before the indirect draw in the same
  command buffer. The ring flushes the caches between batches, so GPU
  writes made by any of them are visible to the CPU read; in particular an
  indirect buffer written by a `vkCmdCopyBuffer` (BLT) or a `vkCmdFillBuffer`
  earlier in the same command buffer is read after that write (hand test
  below). Nothing recorded after the draw is submitted before the
  parameters are written. Host writes to the indirect buffer are read as
  of submit time, which Vulkan's host-write ordering (writes before
  vkQueueSubmit) allows. `vkQueueSubmit` blocks for as long as the earlier
  GPU work takes.
* Every segment ends with `MI_FLUSH` before `MI_BATCH_BUFFER_END`, so
  render-cache writes are in memory when a host operation reads them.
* The same mechanism carries CPU jobs (`G4VK_HOST_OP_CPU_JOB`,
  `g4vk_cmd_buffer_add_cpu_job`: `{execute, destroy, data}` resolved at
  record time), which M5b's CPU compute dispatch uses
  (docs/design/m5b-cpu-compute-storage-msaa.md, "Ordering with the GPU").
  A job shares a segment only with the jobs directly before it, so it runs
  after every GPU command recorded before it, including an earlier indirect
  draw; `destroy` runs at command-buffer reset or destroy; a failing
  `execute` marks the device lost. The first segment never has host
  operations and a split always opens a new batch, so a leading or trailing
  job is bracketed by execbufs that carry the wait and signal fences. The
  jobs are compute dispatches and `vkCmdCopyQueryPoolResults`.
* A command buffer resubmitted while pending is safe: every segment's
  execbuf references the first batch BO, so the GEM_WAIT also waits for the
  earlier submission's segments before the placeholders are rewritten.
* Claims that follow: `multiDrawIndirect`, `drawIndirectFirstInstance`,
  `maxDrawIndirectCount` 65535, `VK_KHR_draw_indirect_count`.

## Compute on the CPU

Gen4 has no compute pipeline, so compute shaders run in an llvmpipe screen
and context embedded in the driver (`g4vk_compute.c`), driven through
`pipe_context` as GL state trackers drive it
(docs/design/m5b-cpu-compute-storage-msaa.md, section 1).

| Item | Status | Notes |
|---|---|---|
| Screen and context | implemented | `llvmpipe_create_screen` on a null software winsys, created on first use (the first compute shader, or the first query of the compute NIR options) per physical device; the context per device on first use; device creation does not pay for LLVM. One mutex per device serialises the context (pipeline creation and the submitting thread) |
| Shaders | implemented | SPIR-V with llvmpipe's compute NIR options; the parts of lavapipe's lowering that apply (shared variables to explicit offsets, GLSL globals to function temporaries with `nir_lower_global_vars_to_local` since M6 (left as derefs of a `shader_temp` variable, a global written under a divergent branch aborted llvmpipe: `glsl.constant_expressions.other.switch_case_compute`), scalarization in the optimisation loop, then llvmpipe's `finalize_nir`); serialized into the pipeline cache. Refused: variable workgroup sizes, multisampled images and input attachments |
| Buffers | implemented | UBOs and SSBOs are bounds-checked global memory (`nir_address_format_64bit_bounded_global`) at the CPU address of the BO's write-combined map; addresses and sizes come from a descriptor table in constant buffer 0 after the push constants, resolved when the dispatch is recorded (bound sets, dynamic offsets). llvmpipe has no `load_global_constant_bounded`, so UBO loads are lowered to an explicit bounds check. Constant buffer 0 is wrapped with `resource_from_user_memory` (llvmpipe asserts on `user_buffer` constant buffers) |
| Textures, samplers, storage images, texel buffers | implemented | flat llvmpipe slots per (set, binding, element) (128 textures, 32 samplers, 64 images); samplers from the Vulkan create info. Images are shadowed (below); texel buffers are llvmpipe buffers on the BO map |
| Image shadows | implemented | the CPU cannot read tiled images directly: on the GM45 the bit-6 swizzle depends on the physical page (L-shaped memory, docs/research/07 E10; measured, the second row of an X tile came back permuted through `isl_memcpy_tiled_to_linear`). Before each dispatch, every bound (image, aspect) is copied by the GPU (the `vkCmdCopyImageToBuffer` path) to a linear temporary of the command buffer, all levels and layers; the job fills an llvmpipe texture from it. Storage images the shader writes are copied back: shadow to temporary on the CPU, then a GPU copy temporary to image recorded after the job. Shadow formats: colour the view's format, depth D16/X8_D24/D32, stencil S8. No caching: every dispatch copies every bound image again |
| Dispatch | implemented | a CPU job (see "Indirect draws: mechanism"): it runs at submit time after every GPU command recorded before it has executed, and before anything recorded after it is submitted; `launch_grid` returns when the grid has run, then a memory barrier and an `sfence`. `vkCmdDispatchBase` sets the grid base; `vkCmdDispatchIndirect` reads the three dwords from the BO map when the job runs |
| Cost on the X200's Core 2 | measured | the first compute shader of a process pays about 0.26 s for LLVM and llvmpipe initialisation; a small shader (`compute.pipeline.basic.ssbo_local_barrier_single_invocation`) takes 28 ms from creation to result; `memory_model.message_passing` cases 0.29 to 0.62 s each (JIT plus the CPU grid). `memory_model.*` (711 cases run) took 259 s, `compute.*` (89 run) 203 s, under deqp-runner `-j 1` |
| GPU watchdog | not exposed | a job runs on the host between two execbufs, with no batch of the command buffer on the GPU, so hangcheck cannot fire on it; the thread calling `vkQueueSubmit` blocks for the job's duration. A very long grid only delays the fences |
| LLVM feature warning | cosmetic | LLVM prints "'-ppx' is not a recognized feature for this target" on stderr for each module on the Penryn; harmless |
| Fallback | not implemented | the design's softpipe fallback (`G4VK_CPU=softpipe`) was not built: llvmpipe passed every gate group |

## VK_KHR_vulkan_memory_model

Advertised: the extension, and the features `vulkanMemoryModel`,
`vulkanMemoryModelDeviceScope` and
`vulkanMemoryModelAvailabilityVisibilityChains`, all three true.

* Compute runs in llvmpipe, which implements the model's scopes and
  semantics for buffers, shared memory and images (lavapipe exposes the
  same bits). Every invocation of a dispatch runs on the CPU in one
  process, so device scope and queue-family scope are the same memory.
* `vulkanMemoryModelDeviceScope` must be true whenever `vulkanMemoryModel`
  is: `spirv_to_nir` (`vtn_translate_scope`) rejects any Device-scope
  instruction (GLSL atomics, `memoryBarrier()`) on a device without it.
* Between the CPU and the GPU, ordering and visibility come from the job
  boundaries: the GPU work before a dispatch has finished (GEM_WAIT,
  render cache flushed by `MI_FLUSH`) before the job reads, and the job's
  writes reach memory before the next execbuf: the `sfence` after the
  grid fences the stores of the submitting thread (the image write-back
  into the staging BOs, and the shader's stores when llvmpipe runs the
  grid on that thread); the shader's stores on llvmpipe's worker threads
  are ordered by each worker's locked instruction on the pool mutex after
  its last iteration, before the wait returns (write-combining buffers are
  per core, so the submitting thread's `sfence` does not cover them).
  Image shadows are copied in and out by the GPU around the job.
* VS/FS have no storage writes, so their memory barriers are removed.
* CTS on the X200: `memory_model.*` 711 pass, 0 fail, 17819 not supported
  (cases that need optional features that are not claimed).

## Graphics

| Item | Status | Notes |
|---|---|---|
| Pipelines | implemented | common `vk_pipeline` on `vk_device_shader_ops` (`g4vk_shader.c`). A `vk_shader` keeps the lowered NIR, its binding map and a variant cache; VS, FS, CLIP and SF kernels are compiled by elk per key (crocus-style) and cached per key: at pipeline creation for the inputs predicted from the pipeline state, at the draw for any other key. `vkGetPipelineCacheData` stores the VS and FS variants compiled so far ("Refactor round"). No GS kernel: no Vulkan topology needs the Gen4 fixed-function GS. A pipeline without a fragment shader draws with an internal empty one |
| Shader stages | VS + FS (+ compute on the CPU) | refused at creation (`VK_ERROR_FEATURE_NOT_PRESENT`): other stages, storage writes and atomics in VS/FS (`vertexPipelineStoresAndAtomics` and `fragmentStoresAndAtomics` are false), cube and multisampled storage images in VS/FS, dynamically indexed arrays of images or samplers, cull distances; texture operations listed under Textures. `bitCount` and `bitfieldReverse` are lowered to shifts and adds (`nir_lower_alu`): elk emits CBIT/BFREV, which Gen4 lacks (its generator asserts ver >= 7; GL never exposes them on Gen4-6), and does not run that pass itself; before M5b part 2 any VS/FS using them aborted. Elk never emits constant-data relocations here (`supports_shader_constants` is false on Gen4: constant arrays are lowered to scratch/uniform code), so non-constant indexing into constant arrays works. Since M6: `OpQuantizeToF16`, `packHalf2x16` and `unpackHalf2x16` are 32-bit integer code in VS/FS (`g4vk_nir_lower_half_floats`; elk emits F32TO16/F16TO32, Gen7+ only, and aborted); `EarlyFragmentTests` drops the `gl_FragDepth` write (the test uses the interpolated depth); a pixel shader computing depth into a depth array layer or mip level other than 0 renders into a layer-0 temporary that is copied in and back (the direct form hangs the G45, see open item 16); a fragment input the VS does not write reads 0 (elk's Gen4 URB setup has no slot for it and asserted in `interp_reg`; `glsl.linkage.varying.rules.vertex_declare_fragment_use`); the SF URB entry may take the 5-bit field's 32 units (i965's table said 12, which crocus does not enforce; 15 vec4 varyings need 16, `pipeline.monolithic.max_varyings.*`); integer division and modulo are ALU code (`nir_lower_idiv`), not elk's Gen4 math-box INT_QUOTIENT/INT_REMAINDER sends, which gave wrong results (`value % pushC.bufferSize` in a SIMD16 FS loop: the uniform divisor went in as the first operand, every odd-x pixel wrong; `memory.pipeline_barrier.graphics.host_write_{uniform_buffer,uniform_texel_buffer,storage_texel_buffer}.*`, `all.1024_*`); `OpKill`/`OpTerminateInvocation` in a FS become demote plus a return that `nir_lower_returns` turns into loop exits (elk's Gen4 discard leaves the channel running and its HALT jumps only for a fully dead subspan, so `while (true) { discard; }` next to a returned pixel looped forever: a GPU hang, `graphicsfuzz.while-inside-switch`); demotes inside loops are collected into a flag and applied by one demote at the end of the shader (elk follows each demote with a HALT that, taken inside a loop, skips the WHILE and leaves the loop's entries on the EU mask stack: measured, after `glsl.discard.dynamic_loop_*` a few pixels of later control-flow shaders were wrong, `glsl.functions.control_flow.return_after_loop_sequence_fragment` and three `glsl.loops.*` cases, in every sweep, while passing alone); a VS/FS whose generated code nests IF deeper than 16 or loops deeper than 8 (the EU's mask stacks hold 16 entries, deeper nesting needs an overflow system routine, PRM G45 Vol. 4; `do` pushes two entries. Measured: 36 nested loops hang the GPU, `graphicsfuzz.cov-dfdx-dfdy-after-nested-loops`) is compiled again with its control flow flattened until it fits (open item 17). The scan walks the generated code, 8 bytes for a compacted instruction and 16 otherwise; before the flattening it refused 7 of the 757 `graphicsfuzz` cases under the shim (loop depths 10 to 36, and one at if depth 17) and nothing in `glsl.*` |
| Shader built-ins | implemented | `gl_FragCoord` (pixel centre: elk's Gen4 payload is the pixel corner, so `nir_lower_wpos_center` runs after `elk_preprocess_nir`, which creates the `load_frag_coord` it rewrites; before M5a's fix it ran earlier, found nothing, and `gl_FragCoord.xy` read x.0, measured), `gl_FrontFacing`, `gl_PointCoord` (computed by the SF kernel: points are sprites with an upper-left origin and no texture-coordinate replacement; before M6 the SF key had no point sprite, the FS read an URB slot nobody set up, and `glsl.builtin_var.simple.pointcoord` failed), `gl_PointSize` (size 1 only: `largePoints` is not claimed), discard, derivatives, `gl_FragDepth`, flat/noperspective interpolation, `VertexIndex`/`InstanceIndex`/`BaseVertex`/`BaseInstance`/`DrawIndex`, `ViewIndex` (CURBE parameter `G4VK_PARAM_VIEW_INDEX`); `gl_SampleID`, `gl_SamplePosition`, `gl_SampleMaskIn`, `gl_SampleMask` and the interpolation functions (see "Multisampling") |
| Clip distances | implemented | `gl_ClipDistance[8]` from the VS (`shaderClipDistance`, `maxClipDistances` 8): the CLIP kernel gets one user plane per element (`nr_userclip`), reads the distances from the VUE (`elk_clip_tri.c` load_clip_distance) and `UserClipDistanceClipTestEnableBitmask` selects them. elk's pre-Gen6 VS takes the outcodes from the register of the component-0 store only, so the compact array is rewritten as two whole vec4 outputs (`lower_clip_distance_vec4`). FS reads of `gl_ClipDistance` work. Cull distances: not claimed |
| Push constants | implemented | 128 bytes; every uniform dword of a variant is a CURBE parameter `G4VK_PARAM_PUSH(offset)`. Dynamically indexed push constants in the VS are selected per component from all dword offsets (elk's vec4 `MOV_INDIRECT` is Gen6+) |
| Uniform buffers | implemented | constant-offset ranges read in the VS and FS are pushed into CURBE when no device command can write the buffer ("UBO range push" under the performance rounds; `G4VK_DEBUG=noubopush` pulls everything); everything else is pulled: `load_ubo` through an `R32G32B32A32_FLOAT` buffer SURFACE_STATE of 16-byte entries covering the descriptor range rounded up to 16 bytes, so reads past it return zero (robustBufferAccess; until open item 19 the pitch was 1, as crocus `emit_ubo_buffer`, and the data port's bound was 16 times the range). Dynamic offsets applied when the surface is built. 12 per stage. In the VS, elk's vec4 `load_ubo` at a non-constant offset reads the aligned vec4 and ignores the component within it (measured: a dword at offset 4k+1 read dword 4k); in the FS, elk's would fetch 16 bytes from the unaligned offset, past the range at its end (open item 18). In both stages the driver loads the aligned vec4s the access can reach and selects the components (`align_ubo_load`) |
| Storage buffers and storage images in VS/FS | implemented (read-only) | lowered in NIR before elk, which has no SSBO or image messages below Gen7: `load_ssbo` becomes `load_ubo` on an `R32G32B32A32_FLOAT` buffer surface of the descriptor range (`G4VK_BIND_SSBO`, bounds-checked like UBOs); `imageLoad` becomes `txf` and `imageSize` `txs` on a sampled-view surface with an internal sampler; storage texel buffers are `txf` on a buffer surface. `OpArrayLength` and texel-buffer sizes are CURBE parameters (`G4VK_PARAM_BUFFER_SIZE`): resinfo on a Gen4 `SURFTYPE_BUFFER` returns 1 in the VS (measured, 64 elements). Memory barriers are removed (nothing in VS/FS writes). Hand test: every 32-bit pattern (NaNs, denormals, infinities, sign bits) reads back bit-exact through the FLOAT surfaces, in the FS sampler path and the VS data-port path, so no UINT surface is needed. At most 4 per stage of each; with them a stage has up to 64 surfaces (`G4VK_MAX_STAGE_SURFACES`, was 31) |
| Occlusion queries | implemented | as crocus on Gen4/5 (`crocus_query.c`): `PIPE_CONTROL` with the PS_DEPTH_COUNT post-sync write and a depth stall at begin and at end, the result the difference; a `PIPE_CONTROL` immediate write marks availability. GGTT destinations (Gen4 PIPE_CONTROL). While a query is active the application's draws (not the driver's clear and copy draws) set `WM_STATE` and `CC_STATE` Statistics Enable and the FS key's `stats_wm` (docs/research/07 B3). Precise (`occlusionQueryPrecise`: the count is exact). Multiview: the views after the first are written as available with 0. `vkGetQueryPoolResults` reads the mapped pool on the CPU (WAIT: GEM_WAIT on the pool BO, then a poll; a query still unavailable 10 s after the GPU stopped using the pool returns `VK_ERROR_DEVICE_LOST`, which the spec allows for a wait that cannot end); `vkCmdCopyQueryPoolResults` is a CPU job |
| Input attachments | implemented | `nir_lower_input_attachments` (txf at the fragment coordinate) on a one-layer sampled view of the attachment (`G4VK_BIND_INPUT_ATTACHMENT`); `subpassInputMS` as a 2D fetch on the 2W x 2H surface |
| Draw-time state | implemented | `genX_draw_emit.c`: VS/GS(off)/CLIP/SF/WM/CC unit states and viewports in a per-command-buffer state BO, `3DSTATE_PIPELINED_POINTERS`, `URB_FENCE`, `CS_URB_STATE`, `CONSTANT_BUFFER` (CURBE: FS parameters, clip planes, VS parameters), per-stage binding tables and samplers, vertex elements/buffers, index buffer, `3DPRIMITIVE`. Draw state cache: viewports, unit states, CURBE contents and the pointer, constant, vertex-element, vertex-buffer and index-buffer commands are packed and compared with the copy the previous draw left in the same execbuf and state BO (bytes plus relocation targets), and reused when equal; a changed unit state always goes to a new offset. The cache is forgotten at state base address and render context emission, at every framebuffer emission (conservative), at segment splits, state-BO switches and command-buffer reset; barriers, BLTs and query `PIPE_CONTROL`s keep it. Binding tables, surfaces and sampler arrays come from the binding cache (see Descriptors and binding tables), so their offsets, and with them the VS/WM units and the pointer group, stay the same while the bindings do. `G4VK_DEBUG=nostatecache` disables it (and empties the binding cache before every draw). `3DSTATE_DEPTH_BUFFER` and `3DSTATE_DRAWING_RECTANGLE` once per render pass and view, after an `MI_FLUSH`. Each draw is one function call (`emit_draw`) with the state fully known, which is the per-draw hook where M5b's CPU pre/post steps (host operations) attach |
| Conventions | implemented | see "Depth convention"; 8 sub-pixel bits (SF_STATE Vertex Sub Pixel Precision Select 0; `subPixelPrecisionBits` 8, the CTS reference rasterizer snaps to it); upper-left origin, no Y flip (negative viewport height flips), first-vertex provoking vertex, point rasterization rule UPPER_LEFT, viewport 0 and scissor 0 only (`multiViewport` not claimed) |
| Topologies | point/line list/strip, triangle list/strip/fan, primitive restart | adjacency and patches refused |
| Polygon modes | FILL, LINE, POINT (`fillModeNonSolid`) | LINE/POINT through the CLIP kernel's unfilled path (crocus `do_unfilled`): the VS variant writes a constant edge flag (`copy_edgeflag` in the key, crocus_lower_default_edgeflags), the kernel culls by winding and emits lines or points, the SF kernel is built for `UNFILLED_TRIS`. elk's "ccw" is a non-negative NDC cross product, Vulkan clockwise for a positive viewport height; the mapping flips with a negative height (hand test below) |
| Rasterisation | cull mode, front face, line width 1 (`wideLines` not claimed), scissor, rasterizer discard (draw skipped), depth bias | depth bias on filled triangles: `WM_STATE` GlobalDepthOffsetConstant = the Vulkan constant factor unscaled (crocus doubles it for GL; measured below), GlobalDepthOffsetScale, `3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP`. On LINE/POINT faces the WM offset does not apply (measured), so the CLIP kernel adds it to NDC z (`offset_units` = constant x r / depth range, `offset_factor` = slope x 2 / min(viewport size)), with r = 2^-16 (D16) or 2^-24 (D24, and D32_SFLOAT for depths in [0.5, 1)) |
| Depth/stencil tests | implemented | `COLOR_CALC_STATE` depth test/write/compare, two-sided stencil (ops, compare, masks, reference); the WM key's `iz_lookup` set as crocus. Depth bounds test refused (`depthBounds` not claimed) |
| Colour attachments | implemented, up to 8 | FS binding-table entries 0..n-1 are the render targets (elk's RT write index), n taken from the FS output variables; null surfaces for unused slots |
| Blending | implemented | all core blend factors and ops including the dual-source factors (`dualSrcBlend`, one dual-source target: G45 has the dual-source RT write, crocus `verx10 >= 45`); colour write masks per attachment (SURFACE_STATE write disables, A = 8, R = 4, G = 2, B = 1). No per-attachment blend state on Gen4 (factors and functions are global in `COLOR_CALC_STATE`; only the enable and the write mask are per RT), so `independentBlend` is false. Advanced ops refused. Logic ops: `logicOp` not claimed, see Features |
| Vertex input | implemented | per-vertex and per-instance (divisor 1) bindings, any format with an ISL vertex-fetch format, up to 16 bindings and 16 attributes. Draw parameters through crocus's two extra elements (VID/IID plus a draw-parameter buffer in vertex buffer 16). `VERTEX_BUFFER_STATE.MaxIndex` is the last index whose every attribute of the binding lies inside the bound range, so out-of-range fetches return zero (robustBufferAccess; buffers of one element are unchecked, PRM V2). Stride 2048 (above the U11 pitch): repacked per draw on the CPU, see Limits and open item 12 |
| Index buffers | implemented | UINT16/UINT32, primitive restart via cut index |
| Indirect draws | implemented | `vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect` and the `KHR_draw_indirect_count` variants, see "Indirect draws" |
| Dynamic rendering, render passes | implemented | up to 8 colour attachments (1 or 4 samples) plus a packed depth/stencil attachment (depth and stencil the same image subresource: Gen4 has packed depth/stencil only), at any level and layer (G45's `3DSTATE_DEPTH_BUFFER` LOD and Minimum Array Element; docs/research/07 D4 is 965-only); faces of a cube image with the Gen4 cube layout (single-image surface plus tile X/Y offsets; for depth, Depth Coordinate Offset when 8-aligned, else the drawing-rectangle origin). Layered framebuffers: draws go to the base layer (no `gl_Layer` without a GS), clears to every layer. 2D/2D-array views of 3D images (maintenance1): the slice is the render target's Minimum Array Element of the 3D surface, as the blits to 3D images do. Colour resolve attachments (AVERAGE; SAMPLE_ZERO for integer formats) are draws at the end of the pass (not when it suspends); depth/stencil resolves need VK_KHR_depth_stencil_resolve (not exposed) and are refused |
| Multiview | implemented | `maxMultiviewViewCount` 6: every draw, clear and load op is replayed once per bit of the view mask with the attachments' layer offset by the view index and `gl_ViewIndex` as a CURBE parameter; store ops are no-ops on Gen4 |
| Clears (load op CLEAR, `vkCmdClearAttachments`, `vkCmdClearColorImage`, `vkCmdClearDepthStencilImage`) | implemented | driver draw: two triangles per rectangle with internal shaders, colour through push constants (raw dwords, so integer formats clear exactly; permuted for swizzled formats), depth as vertex z with an ALWAYS test, stencil by an ALWAYS/REPLACE pass (not RECTLIST, docs/research/07 F1). Layered `vkCmdClearAttachments`, every level/layer of image clears. `vkCmdClearColorImage` of a non-renderable format (E5B9G9R9) is an `XY_COLOR_BLT` fill of the packed value per level, layer and slice (`genX(cmd_buffer_clear_color_blt)`, 16/32-bit texels only) |
| `vkCmdCopyBuffer(2)`, `vkCmdFillBuffer`, `vkCmdUpdateBuffer` | implemented | `XY_SRC_COPY_BLT` / `XY_COLOR_BLT` on the render ring (crocus_blt.c), 8/16/32 bpp chosen by alignment |
| `vkCmdCopyBufferToImage(2)`, `vkCmdCopyImageToBuffer(2)`, `vkCmdCopyImage(2)` (colour) | implemented (BLT) | linear and X-tiled, every texel size class (8 to 128 bits: 24/48/64/96/128-bit as several 32/16/8-bit units), compressed formats in 4x4 blocks. Linear sides outside the BLT limits are copied in row strips; X-tiled images too wide for the BLT pitch go through a linear temporary and a 1:1 raw draw (`cmd_buffer_copy_image_draw`). Refused: multisampled images, 3D-block compressed formats |
| Depth/stencil copies (`vkCmdCopyBufferToImage(2)`, `vkCmdCopyImageToBuffer(2)`, `vkCmdCopyImage(2)`) | implemented (draw + BLT) | depth surfaces are Y-tiled, which the Gen4 BLT cannot address (D10): copies go through a linear integer temporary (in strips of 16384/cpp columns). Image to buffer: a draw fetches the raw texel and writes the depth bits or the D24S8 stencil byte. Buffer to depth: oDepth draw. Buffer to stencil: 9 draws (clear, then one per bit plane with stencil write mask = reference = 1 << bit and the FS discarding texels without that bit). Image to image: per aspect through the temporary; formats must match |
| `vkCmdBlitImage(2)` | implemented (draw) | scaled, mirrored, nearest/linear, 1D/2D/3D/array, float/sint/uint (raw-bit) sources: one rectangle per destination layer or slice with the source as a texture, sampled at the destination pixel centre; linear filtering across 3D slices samples two slices and interpolates (`blit_3d_fs`). Depth/stencil blits: no depth format has BLIT_DST, so none is valid. Refused: multisampled images |
| `vkCmdResolveImage(2)` | implemented (draw) | the resolve FS fetches the 4 texels of a pixel from the 2W x 2H surface and averages them (float/normalized formats) or takes sample 0 (integer formats); 3D destinations by slice |

## Multisampling

Gen4 has no multisampled render targets
(docs/design/m5b-cpu-compute-storage-msaa.md section 3). 4x is
supersampling:

| Item | Status | Notes |
|---|---|---|
| Storage | implemented | a 4-sample image is a single-sample surface of twice the width and height; sample s of pixel (x, y) is texel (2x + (s & 1), 2y + (s >> 1)). Valid usage keeps such images 2D, optimal, one level, not cube |
| Sample counts | 1 and 4 | framebuffer colour/depth/stencil/no-attachment and sampled colour/integer/depth/stencil; image formats: optimal 2D non-cube images of attachment formats without STORAGE usage; storage images single-sample (`storageImageSampleCounts` 1, `shaderStorageImageMultisample` false) |
| Sample positions | ordered grid | (0.25, 0.25), (0.75, 0.25), (0.25, 0.75), (0.75, 0.75): `standardSampleLocations` false |
| Draw state | implemented | a 4-sample pass is drawn at twice the size: drawing rectangle, viewport, scissor, guardband, line width, point size and depth-bias slope scaled (`genX_draw.c` emit_draw); rendering without attachments takes the pipeline's `rasterizationSamples` |
| Fragment shader | implemented (per variant, `g4vk_nir_msaa.c`) | every physical pixel is one sample, so the FS runs per sample. `gl_FragCoord.xy` = floor(P / 2) + 0.5, or the sample position under sample shading; `gl_SampleID` from the parity of the physical position; `gl_SampleMaskIn` = 1 << id; derivatives doubled and implicit-LOD lookups biased +1 (a physical pixel is half a logical one) where the operand is smooth (interpolated inputs through arithmetic); where it is not (values of `gl_FragCoord`, `gl_SampleID`, texture results, `floor` and other non-smooth arithmetic) the derivative is taken at the logical pixel by re-evaluating the operand's expression at the neighbouring logical pixel, and an implicit-LOD lookup with such a coordinate becomes `textureGrad` with those gradients (since the gap-rest round, verified on the X200s in hw-int9; see "Derivatives at the logical pixel"); sample/centroid qualifiers dropped, `interpolateAtSample/AtOffset` extrapolated with the derivatives |
| `sampleRateShading` | implemented | the FS already runs per sample; sample shading only moves `gl_FragCoord` to the sample position (`G4VK_SHADER_SAMPLE_SHADING` from the pipeline state). Interpolation offsets [-0.5, 0.4375], 4 bits |
| `gl_SampleMask`, `pSampleMask`, alpha-to-coverage | implemented (discard) | the sample (the invocation) is discarded when its bit is clear; alpha-to-coverage covers about alpha x N samples (sample of dither rank r covered when alpha x N > r + 0.5; at one sample, alpha > 0.5). `alphaToOne` is not claimed and refused at draw time |
| Multisampled textures | implemented | `texelFetch(sampler2DMS*)` and `subpassLoad(subpassInputMS, s)` are 2D fetches at the sample's texel (the input attachment's pixel is floor(raw FragCoord + 0.5), which holds for the pixel corner and for the sample position under sample shading); `textureSize` halves, `textureSamples` is 4; also in compute (the image shadow is the 2W x 2H surface) |
| Clears, copies | implemented | clears render the 2W x 2H surface; `vkCmdCopyImage` between 4-sample images copies the surfaces with the region scaled |
| Resolves | implemented | see `vkCmdResolveImage(2)` and "Dynamic rendering, render passes" |
| Multiview | implemented | resolves per view |
| Limit | | 4-sample images are at most 4096 x 4096 (the surface is 8192), so `maxImageDimension2D` is 4096: `vkGetPhysicalDeviceImageFormatProperties` has no sample count, so the maxExtent of a format that can have 4 samples must allow 4-sample images, and the CTS requires maxExtent >= maxImageDimension2D for those combinations (`api.info.image_format_properties`, `vktApiFeatureInfo.cpp`). Image formats that cannot be multisampled (linear, cube, 1D/3D, storage, non-attachment formats) keep 8192 |

## Textures and samplers

| Item | Status | Notes |
|---|---|---|
| Image types and views | implemented | 1D, 2D, 3D, cube, 1D/2D arrays; views with level and layer subsets (SURFACE_STATE Surface Min LOD/Minimum Array Element; see "Cube base level" below), and single faces of cube images (see Dynamic rendering). Cube layout per image (`g4vk_CreateImage`):

- **Native Gen4 cube layout.** Used for cube-compatible images with six layers of square power-of-two faces, in a colour format that is not integer or compressed. Full cube views with base level 0 are sampled by the hardware, one message per lookup, as before.
- **2D-array layout.** Used for every other cube-compatible image (NPOT faces, depth, integer, compressed, other layer counts). Cube views of it are sampled as 2D arrays of their faces, with the face, the face coordinates and the LOD computed in the shader (`lower_cube`): an explicit-LOD hardware lookup inside the face, and a seamless software bilinear filter where the footprint touches a face edge.
- **Read by direction.** On the native layout, gathers and LINEAR lookups of views with base level > 0 or fewer levels than the image read texels by direction (`lower_cube_native`: NEAREST `sample_l` at the texel centre's direction, through a fetch-class sampler entry).
- **Debug switches.** `G4VK_DEBUG=nocubelayout` gives every image the 2D-array layout, and `G4VK_DEBUG=cubesoft` sends every filtered 2D-array cube lookup through the software path.
- **Verified on the X200s (hw-int11).** The 2D-array path, the direction path and the per-image choice (see missing items 3, 7, 9-11 and 13, and "Cube maps as 2D arrays"). View component mappings in the shader (`nir_lower_tex` swizzles from the variant key; Gen4 SURFACE_STATE has no channel select), composed with the format swizzle (Formats); alpha of formats without alpha reads as 1 (docs/research/07 D3). Views of cube-compatible images with the 2D-array layout can cover any layer and level subset, cube or not (host-verified only). A non-cube view of a native cube-layout image of one face at one level is a single-image surface; one with several faces or levels samples a 2D-array shadow copy of the image, refreshed by the draws that read it (missing item 7, gap-tex2; verified on the X200s in hw-int14 with `perfvfy views`) |
| Samplers | implemented | SAMPLER_STATE + `SAMPLER_BORDER_COLOR_STATE` per sampler (crocus `crocus_upload_sampler_state`): nearest/linear/anisotropic (2:1 to 16:1), mipmap nearest/linear, LOD bias/min/max, all core address modes and border colours. Integer border colours: the G45 border path returns garbage on integer surfaces (measured), so for integer formats with a CLAMP_TO_BORDER axis the variant key carries the border and the shader selects it for coordinates outside [0, 1) (`apply_int_border`, after projection and offsets, swizzled like the texel; until M5b part 2 the key bits were stored in elk's one-byte `gfx6_gather_wa` enum, which dropped the texture bits, so this substitution never ran). 3D lookups with only R clamping to the border return wrong texels for 14 of 30 formats (measured): R clamps to the edge and the shader blends the border in by the filter footprint outside [0, 1); comparison (`PREFILTEROP` flipped as crocus). Cube samplers use TEXCOORDMODE_CUBE on all three coordinates for native cube views (REPEAT on a cube hangs the GPU, measured). They use CLAMP when a cube view with the 2D-array layout is bound to the shader (the face is a layer; the edges are filtered in the shader). A shader with both kinds bound at once therefore filters its native cubes without crossing faces. Samplers used only for the emulation's texel reads are programmed NEAREST, CLAMP, without anisotropy, compare function, LOD bias or LOD clamp (`G4VK_SAMPLER_USED_FETCH`). Those reads are gathers, array and cube compares, and direction reads on the native layout. 1D textures wrap T. Unnormalized coordinates: the shader divides by the level-0 size (`apply_unnormalized`, Gen4 has no non-normalized mode, docs/research/07 D11) |
| Texture functions | implemented | `texture`, `textureLod`, `textureGrad` (array gradients lowered to an explicit LOD: Gen4 `sample_d` has no form for an array coordinate, elk asserts on it), `textureOffset` variants, `textureProj`, `texelFetch`, `textureSize` (1D arrays: elk leaves the layer count in `.y` as 0 for one layer, clamped to 1 in NIR), `textureQueryLevels`; 2D shadow samplers. Emulated per variant with the sampler state in the key (`g4vk_nir_tex.c`): cube lookups of the 2D-array layout (face selection, LOD from the derivatives of the face coordinates, seamless edges; missing items 3 and 13) and gathers and base-level views of the native one; depth compares on cube and 1D/2D-array textures, per texel (four `ld` per level, compared, then blended with the bilinear weights; two levels for LINEAR mipmapping; missing item 9); `textureGather` (four `ld` at the bilinear footprint with the address modes, offsets and depth compares; on cube maps across the face edges; `shaderImageGatherExtended`); `textureQueryLod` (from the derivatives, with the sampler's bias, min/max LOD and mipmap mode); integer `textureLod`/`textureGrad` in vertex shaders (level and texel computed in the shader, read with `ld`; on cube maps with the face as the layer). The cube, PCF and cube-gather paths are verified on the X200s (hw-int11) and in the lowering-equivalence harness (`toolchain/texemu.sh`) |
| Uniform texel buffers | implemented | buffer SURFACE_STATE, `texelFetch` and `textureSize` only; not on sRGB formats (sampled wrong on hardware, not claimed) |
| Refused | | Rendering into a view of a block-compressed image; VS/FS sampling of an uncompressed (block-texel) view of several levels or layers (invalid usage in Vulkan 1.1: it needs maintenance6 `blockTexelViewCompatibleMultipleLayers`, not claimed), of a 3D image (unreachable: the format query refuses the flag for 3D compressed images), or as an input attachment (see Extensions). Why the others are emulated: no gather4 on Gen4 and no LOD message in elk (both assert); `sample_c` on 1D/2D arrays is not supported before GT (ILK PRM Vol 4 Part 1) and cube compares hang the GPU (measured); the PRM excludes UINT/SINT from `sample_l`/`sample_g` and the VS's SIMD4x2 `sample_l` returns wrong texels at LOD > 0 (measured) |
| Cube seams | emulated for NPOT faces (verified on the X200s, hw-int11: all 235 row-A cases pass; 64x64 passes natively and through the 2D-array path) | the hardware cube mode left visible errors at the face edges of non-power-of-two faces only (every failing `texture.filtering.cube` case uses 63x63 or 7x7 faces; 8, 64 and 128 pass, and so does a 63x63 interior: docs/release-1.0.md row A; the ILK PRM notes for TEXCOORDMODE_CUBE that "some artifacts at cube corners may still be present"). NPOT cube images have the 2D-array layout. On it, a LINEAR lookup whose footprint, at either level used, reaches past the face edge (s x size < 0.5 or > size - 0.5) takes the software path inside an IF: the four (eight with LINEAR mipmapping) texels are fetched with `ld`, those outside the face are reprojected onto the neighbouring face, and the corner texel is the average of the other three (as the CTS reference, `tcuTexture.cpp` `getCubeLinearSamples`). Missing item 13 |
| Cube base level and level count | emulated (verified on the X200s, hw-int11) | docs/research/07 D8 ("MinLOD ... don't work properly for cube maps"); measured on the cube layout: linear filtering across the face edges of a view with a base level > 0 blended over a band as wide as a much smaller level's texels (`texture.mipmap.cubemap.base_level.linear_*`, 6811 of 16384 pixels); a view with fewer levels than the image (base level 0) was wrong at 34 of 16384 pixels at face edges (`max_level.linear_nearest`, hw-int11; Pass with `nocubelayout`). Native cube layout: LINEAR lookups of a view with base level > 0 or fewer levels than the image are filtered in the shader from texels read by direction (NEAREST, which the measurement shows is unaffected). 2D-array layout: the 2D-array Surface Min LOD, with the edges filtered in the shader. Missing item 3 |
| NPOT + REPEAT + linear minification | emulated (gap-tex2, with the weight rounding of hw-int14; verified on the X200s in hw-int14: the 10 row G entries pass and are removed) | measured: about 0.8% of the pixels of non-power-of-two REPEAT textures minified with linear filtering through `sample_l` differ from the reference (10 cases of `texture.explicit_lod.2d.sizes`, e.g. 375 of 48951 samples for 31x55 `linear_mipmap_nearest`). The same filters with implicit LOD pass. The gap-tex round wraps REPEAT coordinates into [0, 1) and MIRRORED_REPEAT into [0, 2) in the shader for 2D `textureLod` (LOD not constant 0) and `textureGrad` of float textures with LINEAR minification (`lower_2d_wrap`). On the X200s (hw-int11) that changed nothing: the failing samples have coordinates inside [0, 1). In each, the bilinear footprint at a level > 0 crosses the REPEAT wrap edge of a non-power-of-two level. Example: 3x7, (0.5, 0.0714) at LOD 1; level 1 is 1x3, the footprint is rows 2 and 0; the result is 0.427/0.573 against an allowed 0.4275-0.447/0.553-0.5725. gap-tex2 (`lower_npot_wrap`, g4vk_nir_tex.c): explicit-LOD lookups (`textureLod` with a LOD that is not constant 0, `textureGrad`) of float 1D/2D/3D textures and arrays with LINEAR minification and a REPEAT or MIRRORED_REPEAT axis, on a view whose base level is NPOT on an addressed axis (`G4VK_TX_NPOT` in the view key), test per pixel whether the footprint at the selected level or the next one comes within half a texel of the wrap edge of an NPOT axis. Those pixels are filtered in the shader inside an IF: 2^dims `ld` per level read with the integer wrap of each axis (CLAMP_TO_EDGE and CLAMP_TO_BORDER axes clamp or take the border colour), blended bilinearly or trilinearly, and across two levels for LINEAR mipmapping. Every other pixel keeps the hardware lookup. The texel weights and the level weight are rounded to the 4 fraction bits of the reported subTexelPrecisionBits / mipmapPrecisionBits (`G4VK_TEX_EMU_QUANTIZE`, hw-int14): with exact weights 8 of the 10 cases still failed on the X200s, because the CTS explicit-LOD verifier accepts only weights on that grid. POT views and views without a wrapped axis compile no test. One sampler address unit serves TCX/TCY/TCZ (G45 PRM Vol 4 4.2.4.1), so 1D, 3D and arrays are treated as 2D is. `lower_2d_wrap` (the coordinate wrap of gap-tex, which changed nothing on hardware) is removed |

## Depth convention

Vulkan clip space has 0 <= z <= w. The hardware is left in D3D mode and the
viewport is the Vulkan transform, so no shader or depth-range rewriting is
needed:

* `CLIP_STATE.APIMode = APIMODE_D3D`: the fixed-function clip test flags
  z < 0 and z > w (PRM V2 VertexClipTest, docs/research/05).
* The elk CLIP kernel would clip such primitives against its built-in GL
  near plane z = -w. The CLIP key has `nr_userclip` >= 1, which makes the
  kernel read all of its plane equations from CURBE (`elk_clip_util.c`,
  `elk_clip_tri.c`); the driver writes the six view-volume planes there in
  elk's order with the Vulkan near plane (0, 0, 1, 0), plus the user-plane
  rows (14 planes in all). User planes are only selected for the VS's
  `gl_ClipDistance` elements (`UserClipDistanceClipTestEnableBitmask`),
  whose distances the kernel reads from the VUE.
* `SF_VIEWPORT`: m22 = maxDepth - minDepth, m32 = minDepth, so window
  depth = minDepth + z/w * (maxDepth - minDepth). `CC_VIEWPORT` holds the
  depth range for clamping.
* Depth clipping off (`VK_EXT_depth_clip_enable` is not exposed; the
  rasterization state can still carry it) clears `ViewportZClipTestEnable`.

## Descriptors and binding tables

Per stage, built per draw from the bound descriptor sets
(`g4vk_nir_lower.c` records which descriptors a shader uses):

| Binding-table index | VS | FS |
|---|---|---|
| 0 .. n-1 | the shader's surfaces | render targets 0 .. n-1 (null surfaces where the rendering has none), n = the highest FS output location + 1 |
| n .. | | the shader's surfaces |

A shader's surfaces are its sampled images, input attachments, uniform
texel buffers, UBOs, storage buffers, storage images and storage texel
buffers (read-only, see Graphics), each (set, binding, array element) once, in
first-use order (a UBO array indexed dynamically takes all of its
elements). Texture instructions carry the binding-table index of their
image and the index of their sampler in the stage's SAMPLER_STATE array
(one entry per (set, binding, element) and texture dimensionality class,
cube, 1D or other, since M7a: the cube and 1D address-mode overrides of
`emit_samplers` then apply only to the lookups of that class, so a sampler
shared by a cube and a 2D lookup takes two entries; at most 96 entries:
the descriptor's sampler index is 4 bits, and entries from 16 on are
selected through the sampling message header's Sampler State Pointer,
driver/patches/0005, gap-rest2 round, verified on the X200s in hw-int12:
`perfvfy samplers`, 57 lookups through entries up to and above 15, 0 of
64 pixels wrong in the FS and the VS, so the G45 sampler honours the
header pointer; the entries of one sampler share a
key slot, at most 16 samplers per stage as `maxPerStageDescriptorSamplers`). Push constants are not in the binding table (CURBE). The VS gets a
SAMPLER_STATE pointer but `SamplerCount` 0 (crocus leaves it 0 on Gen4);
the WM gets `SamplerCount` = ceil(min(n, 16)/4), a prefetch hint of at most
four groups.

Pre-packed state (performance package D): `vkCreateImageView` packs the
SURFACE_STATE of the view as a sampled image (views with `SAMPLED` usage)
and as an input attachment without multiview (`INPUT_ATTACHMENT` usage),
and `vkCreateBufferView` that of a uniform texel buffer, with the address
left for the draw to relocate (`struct g4vk_surface_template`, packed by
the same code that packs per draw, so the bytes are the same); a draw then
copies 24 bytes and adds one relocation. A view whose surface would be
refused stores the refusal, and every draw that reads it is refused as
before. Still packed per draw: input attachments under multiview (the layer
is the view being drawn), views whose memory was not bound or whose format
the 3D sampler cannot read (compute-only uses), UBOs and storage buffers
(range and dynamic offset), render targets (blend enable and write mask
are SURFACE_STATE fields on Gen4) and null surfaces. The variant key bits
of views (key swizzle, integer, channel, depth and cube-as-array bits) and
of samplers (filter, compare, address-mode, LOD and integer-border bits)
are computed at creation as well. `G4VK_DEBUG=nobindcache` packs and
computes everything per draw again.

Binding cache (package D, `genX_draw_bindings.c`): application draws reuse
the binding table, resource SURFACE_STATEs and sampler array of one of the
last 8 draws per stage with an equal key: the shader, the bound sets its
bind map refers to with each set's serial and dynamic offsets, and the
layer of input attachments under multiview (stages with more than 16
surfaces, or whose sets carry more than 16 dynamic offsets, are packed per
draw). A set gets a new process-wide
serial at allocation and at every write, copy or template update, so a
rebind of the same sets hits and a set freed and reallocated at the same
address does not; updating a set bound in a recording command buffer is
invalid usage (the command buffer becomes invalid), and the serial makes
it behave as without the cache anyway. Render-target SURFACE_STATEs are
reused from one of the last 4 equal render-target keys (attachments,
layer offset, write masks, blend enables, logic op, dual-source blending,
the depth buffer and size the null surfaces take); when only they differ,
the FS gets a new binding table that points at the cached resource
surfaces (two tables are kept per FS entry). Reused state is never
rewritten. Entries live within one epoch, ended by every event that ends
the draw state cache (reset, split, state-BO switch, render context,
state base address, framebuffer emission); internal draws neither look up
nor store entries. `G4VK_DEBUG=nobindcache` disables it; `G4VK_PERF`
counts `bt_emitted`/`bt_reused`, `ss_packed`/`ss_copied`/`ss_reused`,
`samp_emitted`/`samp_reused` and `skip_bindings` (draws that wrote no
binding state). Every STATE_BASE_ADDRESS is followed by a texture cache
invalidate (PIPE_CONTROL): the sampler keeps binding-table entries and
SURFACE_STATEs cached by offset across a new Surface State Base Address,
and after a state BO switch inside a segment the new BO reuses the low
offsets the cached surfaces sat at in the old one (measured on the X200s
with the binding cache: draws sampled the texture of the old BO's surface
at the same offset).

## Features

| Feature | Status | Hardware path |
|---|---|---|
| robustBufferAccess | implemented (for the descriptor types implemented) | vertex fetch bounded by `MaxIndex` per binding (last fully in-range element), UBO, storage-buffer and texel-buffer reads in VS/FS by the buffer surface size; out-of-range reads return zero (hand test below; for UBO/SSBO reads through the data port only since open item 19, `g4bench uboedge` on the X200s). Compute: UBO and SSBO accesses are bounds-checked global accesses (`nir_address_format_64bit_bounded_global`) against the descriptor range; loads outside return zero, stores and atomics outside are dropped |
| fullDrawIndexUint32 | implemented | INDEX_DWORD |
| samplerAnisotropy (16x) | implemented | SAMPLER_STATE |
| textureCompressionBC | implemented | BC1-BC5 native; BC6H/BC7 emulated: the image holds a decoded linear RGBA16F (BC6H) or RGBA8 / RGBA8 sRGB (BC7) surface that is sampled, plus the original blocks; every write of the blocks (buffer-to-image and image-to-image copies, compute-shader stores through block-texel views) is followed by a CPU job that decodes the written layers with `util_format_translate` (Mesa's BPTC decoder). Copies out of the image read the blocks (see Formats) |
| imagelessFramebuffer, separateDepthStencilLayouts, indexTypeUint8, shaderTerminateInvocation | implemented | see Extensions |
| depthBiasClamp | implemented | 3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP (the clamp itself is not covered by a hand test; the CTS bias cases need compute) |
| multiDrawIndirect, drawIndirectFirstInstance | implemented | CPU-patched `3DPRIMITIVE` (see Indirect draws) |
| dualSrcBlend | implemented | dual-source RT write |
| shaderClipDistance | implemented | CLIP kernel user planes from the VUE |
| fillModeNonSolid | implemented | CLIP kernel unfilled path |
| multiview (1.1 mandatory) | implemented | per-view replay |
| shaderDrawParameters (1.1) | implemented | crocus's extra vertex elements |
| vulkanMemoryModel, vulkanMemoryModelDeviceScope, vulkanMemoryModelAvailabilityVisibilityChains | implemented | see "VK_KHR_vulkan_memory_model" |
| occlusionQueryPrecise | implemented | PS_DEPTH_COUNT is exact |
| sampleRateShading | implemented (emulated) | the 4x FS runs per sample (see Multisampling) |
| shaderImageGatherExtended | implemented (emulated) | gathers are four `ld` with the offsets added in the shader |
| hostQueryReset (`VK_EXT_host_query_reset`) | implemented | CPU write to the mapped pool |
| vertexPipelineStoresAndAtomics, fragmentStoresAndAtomics, shaderStorageImageWriteWithoutFormat/ReadWithoutFormat, shaderStorageImageExtendedFormats, shaderStorageImageMultisample, pipelineStatisticsQuery, inheritedQueries | not claimed | storage in VS/FS is read-only (elk has no write messages below Gen7); no pipeline statistics counters wired; no secondary command buffers |
| independentBlend | not claimed | no per-RT blend state on Gen4 |
| logicOp | not claimed | the G45 PRM (Vol 2, 9.1.11) allows logic ops only on *_UNORM render targets; measured, R16/R32 UINT give wrong results and R32G32B32A32_UINT hangs the GPU. Refused at draw time on other formats |
| wideLines, largePoints, strictLines | not claimed | widths/sizes reported as 1.0 |
| multiviewGeometryShader / TessellationShader | not claimed | |
| All other 1.0 and 1.1 features | not claimed | false in vulkaninfo |

## Extensions

| Extension | Status |
|---|---|
| KHR_swapchain | implemented (X11 xcb/xlib through common WSI) |
| KHR_vulkan_memory_model | implemented (see "VK_KHR_vulkan_memory_model") |
| EXT_host_query_reset | implemented |
| KHR_draw_indirect_count | implemented (CPU-read count) |
| KHR_shader_draw_parameters, KHR_multiview | implemented |
| KHR_driver_properties, KHR_format_feature_flags2 | implemented |
| KHR_get_memory_requirements2, KHR_dedicated_allocation, KHR_bind_memory2, KHR_descriptor_update_template, KHR_maintenance3, KHR_relaxed_block_layout, KHR_external_fence/memory/semaphore (no handle types) | implemented (dedicated allocations are required and preferred only for WSI scanout images, for their kernel tiling) |
| KHR_device_group, KHR_maintenance1, KHR_maintenance2, KHR_storage_buffer_storage_class | implemented (1.1-promoted). Uncompressed views of block-compressed images (`BLOCK_TEXEL_VIEW_COMPATIBLE`, maintenance2) in compute shaders: the image shadow of such a view is the view's level only, one texel per block, in the view's format (`g4vk_compute.c`); views of several levels, or block-texel and compressed views of one image, in one dispatch are refused. In VS/FS (since M6) a block-texel view of one level and layer is sampled as a single-image surface in the view format at the level's tile plus SURFACE_STATE X/Y Offset (`isl_surf_get_uncompressed_surf`), over the stored blocks (the block store of BC6H/BC7). That surface needs the subresource to start on the 4x2 grid of the X/Y Offset fields inside its tile; a block-texel-compatible compressed image (not BC-emulated, not 3D) with a level or layer off that grid is given the linear layout instead, where the start is a byte address (gap-tex2, the faces of a compressed cube, row O; verified on the X200s in hw-int14: both entries pass). 3D compressed images cannot be created block-texel compatible (the format query refuses the flag for them, gap-rest2 round). Rendering to 2D/2D-array views of 3D images (maintenance1): see "Dynamic rendering, render passes" |
| KHR_create_renderpass2 | implemented: the common `vk_render_pass` code over the driver's dynamic rendering, as for the 1.0 render passes. No depth/stencil resolve (`VK_KHR_depth_stencil_resolve` not exposed) |
| KHR_image_format_list | implemented (informational) |
| KHR_imageless_framebuffer | implemented (common `vk_common_CmdBeginRenderPass2`) |
| KHR_separate_depth_stencil_layouts | implemented (layouts are not tracked: no compression, no HiZ) |
| KHR_copy_commands2 | implemented (the driver's own `*2` copy, blit and resolve entrypoints) |
| KHR_index_type_uint8, EXT_index_type_uint8 | implemented (`INDEX_BYTE`, cut index 0xff) |
| KHR_sampler_mirror_clamp_to_edge | implemented (`TCM_MIRROR_ONCE`; lowered in the shader paths) |
| KHR_shader_terminate_invocation, KHR_shader_non_semantic_info | implemented (SPIR-V only) |
| EXT_tooling_info | implemented (common entrypoint, no tools) |
| EXT_pipeline_creation_cache_control | implemented: `FAIL_ON_PIPELINE_COMPILE_REQUIRED`, `EARLY_RETURN_ON_FAILURE` and externally synchronized caches are handled by the common `vk_pipeline`/`vk_pipeline_cache` code, which builds every pipeline here. The CTS enables it unconditionally on the custom devices of `api.object_management.*` for API versions below 1.3; without it those 88 cases failed at `vkCreateDevice` |
| No `_fd` external handle types, no EXT_external_memory_dma_buf | not claimed (the dma-buf export exists for WSI only) |

## Limits that exceed what Gen4 does natively, and under-claims

Values are reported at the level the finished driver intends, except the
under-claims marked as such.

| Limit | Reported | Status | Hardware path |
|---|---|---|---|
| framebuffer/sampled sample counts | 1, 4 | implemented (emulated) | 2x2 supersampling (see Multisampling) |
| maxColorAttachments, maxFragmentOutputAttachments | 8 | implemented | native (8 render targets) |
| maxFragmentDualSrcAttachments | 1 | implemented | native |
| maxPerStageDescriptorUniformBuffers | 12 | implemented | pull constants through binding-table surfaces (crocus exposes 1 on Gen4) |
| maxPerStageDescriptorInputAttachments | 4 | implemented | native (texture fetch) |
| maxPerStageDescriptorStorageBuffers | 4 | implemented | compute: CPU; VS/FS: read-only through buffer surfaces |
| maxPerStageDescriptorStorageImages | 4 | implemented | compute: CPU (image shadows); VS/FS: read-only (`txf`) |
| Compute limits (16 KiB shared, 128 invocations, 65535 groups), subgroup size 4, BASIC, COMPUTE stage only | 1.1 minimums | implemented | CPU (llvmpipe; the subgroup size is its SIMD width in 32-bit lanes, 4 with SSE on the Core 2, as lavapipe reports) |
| maxMultiviewViewCount | 6 | implemented | per-view replay |
| maxClipDistances, maxCombinedClipAndCullDistances | 8 | implemented (with up to 16 generic VS outputs since the gap-rest2 round, verified on the X200s in hw-int12; open item 20, closed) | CLIP kernel; FS discard for a VUE of more than 12 slots |
| maxDrawIndirectCount | 65535 | implemented | CPU-patched draws |
| maxVertexInputBindingStride | 2048 | implemented (emulated, verified on the X200s in hw-int10) | `VERTEX_BUFFER_STATE.BufferPitch` is U11 (max 2047): strides up to 2047 native; a stride-2048 binding is repacked per draw on the CPU into a temporary of a legal stride (open item 12) |
| maxTexelBufferElements | 65536 | implemented (uniform texel buffers) | native (buffer surfaces) |
| maxViewportDimensions, maxFramebufferWidth/Height, attachment maxExtent | 4096 | implemented (reporting) | native; capped by the (-8192, 8191) viewport bounds range |
| Image extents: maxImageDimension2D 4096 (images that can be multisampled; see Multisampling), 8192 for 1D, cube and the 2D images that cannot; 2048 (3D), 512 layers | as listed | implemented | native |
| Gather offsets | -32 .. 31 | implemented (emulated) | added in the shader (`g4vk_nir_tex.c`) |
| Interpolation offsets | -0.5 .. 0.4375, 4 bits | implemented (emulated) | extrapolated in the shader (`g4vk_nir_msaa.c`) |
| Tessellation, geometry, cull distance, wide lines, large points, depth bounds, depth clamp | 0 / 1.0 | not claimed | |
| timestampValidBits, timestampPeriod, timestampComputeAndGraphics | 44, 0.25 ns, true | implemented (gap-rest round, verified on the X200s in hw-int9) | see "Timestamps" |

## Formats

Every claimed format feature comes from an ISL predicate for this devinfo:
`isl_format_supports_{sampling,filtering,rendering,alpha_blending,vertex_fetch}`.
BLIT_SRC follows SAMPLED_IMAGE and BLIT_DST follows COLOR_ATTACHMENT.

| Format class | Status |
|---|---|
| 8/16/32-bit UNORM/SNORM/UINT/SINT/SFLOAT colour (R, RG, RGBA, ABGR8, A2B10G10R10, B10G11R11, E5B9G9R9), B8G8R8A8 UNORM/SRGB, R5G6B5, A1R5G5B5: sample/render/blend/blit per ISL | implemented (native) |
| B4G4R4A4_UNORM_PACK16, BC1_RGB (UNORM/SRGB): sampled through a format swizzle composed with the view swizzle; not renderable, no texel buffers | implemented (shader swizzle) |
| 32-bit float linear filtering, and filtering of 24/32-bit depth | not claimed (ISL: no) |
| Integer formats sampled | implemented (no filtering; see the VS LOD refusal under Textures) |
| D16, X8_D24, D32_SFLOAT, D24_UNORM_S8_UINT depth/stencil attachment, sampling, BLIT_SRC | implemented (native, stencil packed with depth). X8_D24 is laid out and rendered as D24_UNORM_S8_UINT with stencil never enabled (docs/research/07 D5) |
| BC1_RGBA, BC2, BC3, BC4, BC5 (UNORM/SRGB/SNORM): sampled, optimal tiling, copies in blocks | implemented (native) |
| BC6H (UFLOAT/SFLOAT), BC7 (UNORM/SRGB): sampled (linear filtering), optimal tiling, transfer and blit source, transfer destination; no buffer features | implemented (emulated, CPU decode; see the textureCompressionBC row). Compressed images (native BC too) keep the 2D-array layout when cube-compatible and their cube views are emulated: faces of the Gen4 cube layout read the wrong rows past the first tile row through the SURFACE_STATE X/Y offsets (`image.sample_texture.64_bit_compressed_format_cubemap` failed until M6) |
| Vertex-only formats (USCALED/SSCALED, RGB8/16, R32G32B32) | implemented (native vertex fetch) |
| Uniform texel buffers | implemented on the vertex/sampled formats ISL allows, except sRGB |
| R4G4B4A4, B5G6R5, R8_SRGB and other swizzle-only formats | not claimed (optional in 1.1) |
| S8_UINT, D32_SFLOAT_S8_UINT | not claimed (no separate stencil on Gen4) |
| ETC2, ASTC | not claimed (`textureCompressionBC` is the one of the three Vulkan 1.0 requires) |
| STORAGE_IMAGE and STORAGE_TEXEL_BUFFER: R8G8B8A8 UNORM/SNORM/UINT/SINT, R16G16B16A16 UINT/SINT/SFLOAT, R32 UINT/SINT/SFLOAT, R32G32 UINT/SINT/SFLOAT, R32G32B32A32 UINT/SINT/SFLOAT (the Vulkan 1.1 mandatory set); STORAGE_IMAGE_ATOMIC and STORAGE_TEXEL_BUFFER_ATOMIC: R32_UINT, R32_SINT | implemented (compute: llvmpipe; VS/FS: loads only). Exactly the mandatory set (`shaderStorageImageExtendedFormats` off); storage usage honours `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` |

Known gaps against the Vulkan 1.1 mandatory format tables (under-claims):
none. The A8B8G8R8 `*_PACK32` UNORM/SNORM/UINT/SINT formats have storage
texel buffers (mandatory; same bytes and pipe format as R8G8B8A8) since M5b
part 2; before, `api.info.format_properties.a8b8g8r8_*_pack32` failed.
Image format properties of attachment usages are no longer capped at the
framebuffer limits (4096, 256 layers): a framebuffer covers part of an
image, and the CTS requires maxExtent >= maxImageDimension1D/2D and
maxArrayLayers >= maxImageArrayLayers for them
(`api.info.image_format_properties.{1d,2d}.optimal.*`, 104 cases that
failed until M5b part 2).

Vulkan 1.0 requires one of `textureCompressionBC`, `textureCompressionETC2`
and `textureCompressionASTC_LDR` (`api.info.format_properties.compressed_formats`):
BC is claimed since M6. `vk_texcompress_*` (ETC2/ASTC decode in GPU compute
shaders) does not apply here: compute runs on the CPU, so the decode uses
the `util/format` BPTC decoder directly. The M4 B4G4R4A4, the M5a
storage-format and the M5b sample-count under-claims are closed.

## Memory

| Item | Status |
|---|---|
| Heap 0 (DEVICE_LOCAL) | implemented (reporting): 1.5 GiB on the X200 (4 GiB RAM, 2 GiB GTT) |
| Type 0 DEVICE_LOCAL | implemented |
| Type 1 DEVICE_LOCAL, HOST_VISIBLE, HOST_COHERENT (no HOST_CACHED, because the part is non-LLC) | implemented: write-combined mmap via `DRM_IOCTL_I915_GEM_MMAP_OFFSET` (`I915_MMAP_OFFSET_WC`), probed when the physical device is created |

## Count

The "claimed, not implemented" rows above total **1** (M5b part 2: 1,
M5b part 1: 2, M5a: 7, M4: 15); M6's new claims (`textureCompressionBC`, the
features and extensions under Features and Extensions) are all implemented:

* features: 0
* extensions: 0
* limits: 1 (vertex stride 2048; clip distances with many generic VS
  outputs, open item 20, closed in the gap-rest2 round)
* format classes: 0
* memory types: 0

Under-claims against 1.1: none.

Recount when rows change, and treat the per-section rows as authoritative.

## Vulkan 1.1 mandatory items still missing

Not claimed or refused, and required by Vulkan 1.1 (core 1.0 + 1.1
requirements), with the planned route. Closed items keep their number.

1. (closed in M5b part 2: 4x multisampling, `vkCmdResolveImage`, resolve
   attachments, sample shading.)
2. (closed in M5b part 1: compute pipelines and dispatch, storage buffers,
   storage images, storage texel buffers and their mandatory formats and
   atomics, the memory model, occlusion queries.)
3. (closed, verified on the X200s in hw-int11: see "Cube maps as 2D
   arrays" below.) Cube views with a base level > 0, or with fewer levels
   than the image, and linear filtering. On the native cube layout, such
   lookups are filtered in the shader (one or two levels of four texels
   each, read by direction with NEAREST `sample_l` at the view-relative
   LOD). On the 2D-array layout they use the 2D-array Surface Min LOD, with
   the face edges filtered in the shader. The reduced level count was
   added in hw-int11: the hardware filter of a native cube view with fewer
   levels than the image was wrong at face edges
   (`texture.mipmap.cubemap.max_level.linear_nearest`, 34 of 16384 pixels).
4. (Pipeline statistics are optional and not claimed. Timestamps are
   implemented since the gap-rest round, verified on the X200s in hw-int9.)
5. (closed in M6: device-side events, as CPU jobs.)
6. (closed: secondary command buffers, replayed from a `vk_cmd_queue`;
   see the table above.)
7. Closed (gap-tex2 part verified on the X200s in hw-int14 with `perfvfy views`; verified in hw-int11 as far as the CTS
   reaches it: `pipeline.monolithic.image_view.*`, `api.copy_and_blit`,
   `image.*`; see "Cube maps as 2D arrays" below). Images with the 2D-array layout (every cube-compatible image
   but six layers of square power-of-two colour faces) take any view.
   On the native cube layout, kept for its one-message seamless lookups
   (performance), two cases were open:
   - a cube view of part of the image: not a gap, since a cube view of a
     six-layer image needs all six layers;
   - a non-cube view of several faces or several levels: closed in
     gap-tex2 (verified on the X200s, hw-int14). Such a view samples a 2D-array shadow
     of the image (`struct g4vk_image::shadow_bo`, created with the first
     such view, same format, levels and layers, X-tiled or linear as the
     image). Before an application draw whose VS or FS reads such a view,
     the image is copied into the shadow by the BLT, every level and face,
     between two full barriers, unless the same command buffer copied it
     since its last barrier or rendering begin/end (valid usage orders
     every write of the image before such a read with one of those).
     Cost when it triggers: the image's size in BLT copies plus two
     barriers, and every state group of that draw again; draws without
     such a view pay one atomic read. Single-face single-level views are
     single-image surfaces as before. Verified with `perfvfy views`
     (2D-array views of faces 0-5 and 2-4 of a native cube): on the host
     lavapipe 0 checks failed, g4vk under the shim without a refusal; on
     the X200s (hw-int14, g4vk-a09ea26d6586) both checks ok, 0 checks
     failed, no hang, the rest of the output identical to hw-int13. No
     CTS case is known to reach it. `G4VK_DEBUG=nocubelayout`
     still gives every image the 2D-array layout.
8. (closed in M5b part 2: rendering into 2D/2D-array views of 3D images.)
9. (closed, verified on the X200s in hw-int11: see "Cube maps as 2D
   arrays" below.)
   Shadow compares on cube and array textures are per texel (PCF): each
   level used is read with four `ld` at the bilinear footprint (one with
   NEAREST filters), each texel is compared with the reference, and the
   results are blended with the bilinear weights, then across the two
   levels for LINEAR mipmapping. The level comes from the derivatives,
   with the cube LOD from the face coordinates. 1D/2D arrays apply the
   address modes and the border depth to the footprint. On cube maps the
   footprint crosses the face edges like any cube lookup (item 13). Since
   the depth is no longer filtered by the sampler, there is no LINEAR
   filter on R32_FLOAT or R24_UNORM_X8 any more. Before this, the M6
   blend-of-filtered-depth route depended on the sampler's filtering of
   those formats, measured on the X200s with `perfvfy depthfilter`:
   R24_UNORM_X8 was filtered bilinearly, and R32_FLOAT returned one texel
   of the footprint. M-06 is no longer waived: the sampler of these
   lookups has the fetch class (NEAREST, no compare function). The 12
   `texture.shadow.cube.linear_mipmap_linear.*` baseline cases pass on the
   X200s (hw-int11).
10. (closed, verified on the X200s in hw-int11: see "Cube maps as 2D
    arrays" below.)
    `textureGather` on cube maps: four texel reads at the base-level
    footprint of the selected face (`ld` on the 2D-array layout, NEAREST
    `sample_l` by direction on the native one), the texels outside the
    face reprojected onto the neighbouring face, the corner texel the average of the other three
    (before the compare, for depth gathers; integer formats average with
    an integer divide), returned in gather order. The refusal in
    `g4vk_nir_lower.c` is gone. `textureQueryLod` on cube maps has been
    emulated since M6.
11. (closed, verified on the X200s in hw-int11: see "Cube maps as 2D
    arrays" below.)
    Integer `textureLod`/`textureGrad` of cube maps in vertex shaders: the
    face and face coordinates as for any cube lookup, the NEAREST level,
    then `ld` with the layer face + 6 x cube index. The refusal is gone.
12. (closed after the performance milestone, verified on the X200s in hw-int10:
    `maxVertexInputBindingStride` 2048, one byte above the U11
    `VERTEX_BUFFER_STATE.BufferPitch`.) A binding of stride 2048 that a
    draw reads is repacked per draw by a CPU job into a temporary buffer
    of a legal stride (`vb_repack`, genX_draw_workarounds.c): the binding's attributes
    packed at 4-byte aligned offsets, row r of the temporary = index r of
    the source, so indices, `gl_VertexIndex`, instancing and the draw
    parameters are unchanged; rows copied: the vertex range of a
    non-indexed draw, the instance range of a per-instance binding, the
    index range scanned from the index buffer at submit time (restart
    indices skipped) for an indexed draw, every row of the bound range for
    indirect draws. `MaxIndex` (robustBufferAccess) is computed from the
    temporary exactly as from the source. The draw after a repacked one
    runs every dirty group (the batch holds the temporary's state).
    `G4VK_DEBUG=checkrepack` compares every fetched attribute of the
    temporary with the source on the CPU and logs the counts. Cost: one
    batch split and one CPU copy per such draw; other draws pay one mask
    test (`big_strides`, set with the strides; hw-int10 measured the
    attribute walk per draw that it replaces at about 2.7 % of
    `draws 1000 same`). Verified on the X200s (hw-int10, `perfvfy
    vbstride`). No dEQP-VK case of the vk-main list reaches a stride above 2047 with the extensions exposed
    (the only one, `pipeline.*.extended_dynamic_state.*large_stride*`,
    needs VK_EXT_extended_dynamic_state); covered by `perfvfy vbstride`
    (non-indexed, indexed with first index and vertex offset, instanced
    with a per-instance stride-2048 binding and a first instance,
    indirect, indexed indirect, rebinding at an offset). Host evidence and
    hardware list: "Gap closure (gap-misc)" below.
13. (closed, verified on the X200s in hw-int11: see "Cube maps as 2D
    arrays" below.) Cube-map edge filtering artefacts of the hardware cube
    mode, on non-power-of-two faces (docs/release-1.0.md row A). Such
    images have the 2D-array layout, and LINEAR lookups whose footprint
    leaves the face are filtered in the shader across the edge (seamless;
    see "Cube seams" under Textures). Power-of-two faces keep the hardware
    seamless filter. The diagnosis holds on hardware: every 63x63 and 7x7
    case passes on the 2D-array path, and 64x64 passes both natively and
    with `G4VK_DEBUG=nocubelayout`. The edge filter reads sRGB views with
    `ld`; the Gen4 sampler decodes sRGB on `ld` as on `sample` (hw-int14:
    `texture.filtering.cube.formats.a8b8g8r8_srgb.*` the same 6 Pass / 18
    Skip by default and with `nocubelayout,cubesoft`, where every lookup
    takes the `ld` path).
14. Storage access from VS/FS is read-only; stores and atomics there are
    optional features (`vertexPipelineStoresAndAtomics`,
    `fragmentStoresAndAtomics`) and not claimed.
15. (closed in M6: `textureCompressionBC`, BC6H/BC7 decoded on the CPU.)
16. (closed after the performance milestone by the fallback below,
    verified on the X200s in hw-int10.) An application pixel shader computing depth into a
    depth array layer or mip level other than 0 renders into a layer-0
    temporary instead (`ds_redirect_begin`, genX_draw_workarounds.c): at the first such
    draw of a rendering, the attachment's level and layer (per view in
    multiview) is copied into a single-level, single-layer depth/stencil
    temporary of the level's size (render area; depth, and stencil when the
    rendering has it; 4-sample attachments as their 2W x 2H surface)
    through the depth/stencil copy path (ds_read + ds_write and the stencil
    bit-plane passes, which run in every hardware sweep without a hang),
    every later draw and clear of that layer in the rendering goes to the
    temporary, and the rendering's end or suspension copies it back (a
    resumed rendering redirects again). Load-op clears happen in the real
    layer before the copy; `vkCmdClearAttachments` after it clears the
    temporary; null render targets of such a draw take the temporary's
    size, LOD 0 and element 0 like the depth buffer (validator S-11; before
    the fix a draw without a colour target paired a null surface at element
    1 with the temporary). Input-attachment reads of the depth attachment read the real
    layer, which equals the temporary while depth writes are off (the only
    way a pass may read the depth attachment it renders to). Faces of a
    cube-layout image are reached through tile offsets, not Minimum Array
    Element, and stay direct. Cost: two depth copies (and with stencil 9
    passes each way) per rendering and redirected layer. The refusal in
    `emit_wm_unit` stays as the safety net for a draw that was not
    redirected; `G4VK_DEBUG=xdepthlayer` draws directly (the experiment of
    `driver/tools/depthlayer`, below). Validator: U-16 sees the fallback as
    computed depth at element 0 (clean) and the copies as internal depth
    writes (`draw:internal`); the direct form stays HANG-class
    (`g4val-rules`: "U-16 direct HANG, fallback clean").
    Since cube-compatible depth images have the 2D-array layout (items 3,
    7), faces 1-5 of such an image are layers other than 0 as well and
    take the same fallback.
    History. Measured to hang (M6, `renderpass2.suballocation.low_resolution_z.
    fuzz.4`, GPU HANG ecode 4:1:fdfffffd, the 3DPRIMITIVE never retires):
    an application FS writing `gl_FragDepth` and a colour output, into
    Minimum Array Element 1 of a 1024x1024, 3-layer D24S8 image. It still
    hung with early depth test off, depth function ALWAYS, depth writes
    off, or thread dispatch forced on; it did not hang at layer 0, nor at
    layer 1 with a shader that does not compute depth. Rendering the layer
    through Depth Coordinate Offset instead hung the internal depth upload
    (`api.image_clearing.dedicated_allocation.clear_depth_stencil_image.
    2d.multiple_layers.d24_unorm_s8_uint_separate_layouts_depth_64x11`).
    No hang at LOD != 0 was measured: the refusal of mip levels is by
    analogy. Known not to hang: the driver's internal depth write
    (`ds_write`: a depth-only FS without colour targets, depth test
    ALWAYS with writes) at Minimum Array Element 1-15
    (`api.image_clearing.*clear_depth_stencil_image.*multiple_layers*`, 70
    cases passed in the M7 sweep) and at LOD 1-6 (`texture.shadow.*mipmap*`
    uploads, 372 passed, 12 expected failures of the compare filter), which
    run in every hardware sweep without a GPU hang. Which difference
    between the two makes one hang was open until the depthlayer
    experiment below ran on the X200s (hw-int10, `run.sh --direct`, one
    case per process): the direct form hangs exactly when a colour
    attachment is bound together with the depth view at layer or level
    > 0 and the FS computes depth. 9 of 14 cases hang (hang-ref,
    color-nofsout, small, area, layer2, d32, d16, lod1, less; every one
    GPU HANG ecode 4:1:fdfffffd, IPEHR 0x02000002, INSTDONE 0xffffffff,
    context reset); the 5 without a colour attachment or at layer 0 pass
    with every texel right (layer0, nocolor, nocolor-fsout,
    small-nocolor, lod1-nocolor). An FS without colour output still hangs
    with a target bound; an FS colour output without a target does not.
    Image size, render area, depth format, compare op, layer 1, layer 2
    and level 1 make no difference. So the fallback could be limited to
    renderings with a colour attachment (depth-only passes at layer > 0
    worked directly); not done: the fallback is correct for both, and
    only computed-depth draws pay for it. Validator: rule U-16 reports both; the internal path is waived
    by test case in `driver/ci/g4val-waivers.txt` until the driver hooks
    (P6) annotate internal draws (`draw:internal`). The experiment (run on
    the X200s in hw-int10, result above): `driver/tools/depthlayer`
    (`run.sh --direct`, one case per process under the watchdog sysctls,
    about 10 minutes for both passes): the hang reference (D24S8 1024^2 x
    3, layer 1, colour target, FS colour + depth), layer 0, without a
    colour target, a colour target with an FS without colour output, an
    FS colour output without a target, 64x64, a 256x192 render area, layer
    2, D32_SFLOAT, D16_UNORM, LOD 1 with and without a colour target, and
    depth compare LESS.
17. (closed after the performance milestone, verified on the X200s in
    hw-int10.) VS/FS
    whose generated code nests IF deeper than 16 or loops deeper than 8
    (the EU mask stacks; deeper nesting needs an overflow system routine,
    PRM G45 Vol. 4, and hung the GPU) are compiled again with their control
    flow flattened in NIR (`g4vk_nir_flatten.c`), at increasing levels until
    the nesting measured on the generated EU code fits (`variant_get`):
    1. if-conversion: every IF without loops, jumps or stores becomes
       selects (`nir_opt_peephole_select` without a size limit; demotes
       become conditional, texture fetches and loads run on both sides);
    2. state machines: every loop at loop depth 8 that contains a loop, and
       every IF at IF depth 14 that nests deeper, becomes one dispatch loop
       (`loop { if (st == 0) { block 0; st = next } ... if (st >= exit)
       break; }`, breaks and continues of outer loops taken after it); in
       fragment shaders the block after a node containing a loop, and the
       first block of a loop containing a loop, wait until no invocation of
       the thread is still inside (`vote_any` over the state range), which
       keeps the SIMT order of the structured program for derivatives;
    3. last resort, correct for every structured shader and slow: the whole
       entry point as one dispatch loop (one loop and one IF level of its
       own).
    A shader still too deep at level 3 is refused (not reached by any case
    known). Cost: only shaders that did not fit pay; the dispatch loop
    tests each basic block's state once per iteration. `G4VK_DEBUG=flattencf`
    (`G4VK_FLATTEN` = 1..3, default 3) forces a level for every variant
    (test switch); counter `cf_flattened` (G4VK_PERF); `G4VK_DEBUG=cfnote`
    prints one line per flattened variant (stage, nesting before, level,
    nesting after). Host evidence and hardware list: "Gap closure
    (gap-misc)" below.
18. (closed after the performance milestone, verified on the X200s; see
    "Verification after the performance milestone".) UBO and
    storage-buffer reads of the FS at a dynamic offset fetched 16 bytes
    from any 4-byte aligned offset below the bound range (a sampler `ld` on
    an R32G32B32A32_FLOAT buffer surface of pitch 1, whose entry count is
    the range in bytes; elk selected the components afterwards), so a fetch
    starting in the last 12 bytes of the range read up to 12 bytes past it,
    and past the BO when the range ended there (an std430 `float` array
    read at its last element did; the extra bytes reached a result only
    with `Offset` decorations Vulkan does not allow). Now `align_ubo_load`
    (`g4vk_nir_lower.c`) turns every such load in the VS and FS into
    16-byte aligned vec4 loads of the blocks the access can reach (one, or
    two when the alignment lets the vector straddle a block) and selects
    the components in the shader; buffer memory requirements are whole
    16-byte blocks, so the last partial block of a range is memory bound to
    the buffer. Host evidence and hardware list: "Buffer reads at the end
    of a range" below.
19. (closed after the performance milestone, verified on the X200s; see
    "Verification after the performance milestone".) robustBufferAccess did not hold for UBO and storage-buffer reads
    through the data port: the VS pull load (OWord dual block read) and
    the FS constant-offset pull load (OWord block read) ignore the surface
    pitch and check bounds with 16-byte elements (PRM G45 Vol. 4, 5.10.2
    and 5.10.3), so with the pitch-1 surface whose entry count was the
    range in bytes their bound lay at 16 times the range. An out-of-range
    index (valid SPIR-V, defined by robustBufferAccess) read up to 15 times
    the range past it, into whatever followed the BO in the global GTT,
    and that data reached the shader; the VS lowering also fetched the
    16 bytes after the last block of a range on every unaligned access.
    Now the UBO/SSBO surfaces have a pitch of 16 and the range rounded up
    to 16-byte entries (`emit_ubo_surface`), and the FS sampler pull
    addresses entries (`driver/patches/0003`, `gfx4_pull_offset_in_vec4s`):
    every message stops at the range rounded up to 16 bytes, inside the
    BO and the memory bound to the buffer.
20. A VS that writes `gl_ClipDistance` together with many generic
    outputs (all within `maxVertexOutputComponents` 64 and
    `maxClipDistances` 8) is refused at draw time. elk's Gen4 CLIP kernel
    keeps every VUE slot of each vertex it clips in registers, and the
    3-bit GRF Register Count of CLIP_STATE (and VS_STATE, SF_STATE) takes
    at most 128 GRFs. Measured on the X200s (hw-int9, g4bench `geom
    vue5`): 15 vec4 outputs and 8 clip distances (a 20-slot VUE, 5 URB
    units) give a CLIP kernel of 190 GRFs. Before hw-int9 the field
    wrapped silently in builds without asserts (and aborted with them):
    `compute_layouts` now refuses such a draw ("a CLIP or SF kernel needs
    more than 128 registers"). Larger VUEs (16 outputs and clip
    distances: 21 or 22 slots, 6 units) are refused by the URB layout as
    before the gap-rest round: that round raised the VS/CLIP entry limit
    to the PRM field range (32), and on the X200s the 6-unit draw then
    reached the same GRF overflow (`geom vue6`/`vue6line`), so the limit
    is back at i965's 5 units (`genX_draw_emit.c` `urb_limits`). The exact
    number of outputs that still fits with 8 clip distances is not
    measured (the CTS `clipping.*` cases, with few outputs, pass). Route:
    a CLIP kernel that keeps fewer vertices or only the clipped
    attributes in registers (elk change).
    **Closed in the gap-rest2 round, verified on the X200s (hw-int12):**
    when the CLIP kernel with the user planes would exceed 128 GRFs, the
    FS clips the distances by discard and the kernel clips against the
    view volume only (patch 0008); the VS/CLIP URB entry limit is the
    field range (32) again. On the X200s g4bench `geom 1000 vue5`, `vue6`
    and `vue6line` draw without a hang (CLIP kernels of 107 to 118 GRFs,
    6-unit VUEs); the `vue5` and `vue6` pictures are bit-identical to
    lavapipe's; `clipping.*` 56 Pass, `max_varyings.*` 1 Pass.
    Measurements in the gap-rest2 section.
21. Performance, not correctness: under the adaptive UBO push (default)
    a stream of small draws that change only push constants and also
    read a pushable UBO range (g4bench `draws 1000 pc`) keeps pushing,
    and costs 0.25 ms per 1000 draws more than `noubopush` on the X200s
    (hw-int10: 1.525 against 1.279 ms; the first round's always-push was
    1.757). Each such draw needs a new CURBE anyway, and with it a new
    copy of the pushed range: 55000 copies per 55 frames, about 72 ns
    each at submit plus about 220 ns of recording per draw. The model
    ("Adaptive UBO push") prices a push only when the bound sources
    change, so these draws cost it nothing. Fixed on the host by
    perf-small (the model prices 300 ns per small draw with changed push
    constants; on the shim `pc` pulls and records as fast as `noubopush`,
    "Small frames and clears"). Closed on the X200s (hw-int13): `pc`
    1.295 ms against 1.274 under `noubopush` and 1.528 under
    `nopcrewrite` (the old model), median of 5 interleaved runs; no other
    case moved.
22. VS and FS kernels longer than 32767 units of 8 bytes (262136 bytes)
    are refused at pipeline creation ("... exceeds the 262136 bytes the
    Gen4 16-bit jump counts reach", `g4vk_shader.c`
    `G4VK_MAX_KERNEL_BYTES`). The Gen4 jump counts of `if`, `else`,
    `while`, `break` and `cont` are 16-bit fields counted in instructions
    (`elk_inst.h` `gfx4_jump_count`); a longer kernel can hold a jump that
    does not fit. Found in hw-int12: the six `graphicsfuzz.spv-*` shaders
    (fully unrolled, 43096 and 45350 instructions, 689536 and 725600
    bytes, about 2000 spills) compile with the gap-rest2 spilling in about
    15 s on the X200s, and `spv-copy-object` then hung the GPU (ecode
    4:1:828ff17d, IPEHR 0x02000002, INSTDONE 0x808ff17f); with the rcs0
    heartbeat at 60 s the draw still did not finish (request timeout
    after about 20 s, device lost). Spilling is not the cause: a small FS
    with every register spilled (`INTEL_DEBUG=spill_fs`) draws the same
    image, and `cov-global-loop-counter-accumulate-integer-condition-large-array-elements`
    (3902 instructions, spills) passes. The jump overflow is the likely
    cause, not proven (no kernel of 32768 to 43095 instructions has run).
    Effect: the six cases fail instead of timing out (baseline row N,
    6 Fail). `G4VK_DEBUG=xbigkernel` let such kernels through (hangs; removed since).
    Routes (not designed): an elk change that splits blocks beyond the
    range or reaches the target through an intermediate jump; the bound could be
    16-byte units if G4X code is never compacted (these kernels are 16
    bytes per instruction).
    **Fixed on the host in gap-bigkernel (section
    "Long jumps (gap-bigkernel)"):** cause proven from the generated code:
    in each of the six kernels the outer loop's `while` jumps 40712 units
    back (42840 in the two `maze-O` ones, which also have an `else` 34302
    forward), and elk stored it truncated to 16 bits (no assert: the setter
    takes an `int16_t`). The unit is one 16-byte instruction on G4X with or
    without compaction, signed 16 bits (+-32767). The kernels are not
    unrolled: they are a loop around if-else trees of an indexed
    256-element array. Patch 0009 routes such jumps through two `add(1) ip
    ip imm` after the instruction; the size bound is gone, replaced by a
    check of every jump of every VS/FS kernel against its structural
    target. In g4sim against lavapipe the 13 fragment shaders of the six
    cases fail before (NO_EOT) and pass after.
    **Closed: verified on the X200s (hw-int15, g4vk-696e564aaff0):** the
    six pass, one case per process under the lockup watchdog with the
    rcs0 heartbeat at its default (2500 ms): 30.8 to 31.0 s per case
    (`spv-stable-maze-flatten-copy-composite`, three shaders, 45.4 s), no
    GPU hang, error state clear. The add to IP is taken from inside an FS
    loop and on an `else` as on the SPF kernels. Removed from the
    baseline (row N closed).

## Verification at M1

* Shim (`libintel_noop_drm_shim.so`, `INTEL_STUB_GPU_PLATFORM=g4x`):
  * `vulkaninfo --summary`, plain `vulkaninfo` and
    `vulkaninfo --show-formats --show-promoted-structs` all exit 0.
  * hsw, ilk and brw are refused.
  * Under valgrind memcheck: 0 errors and 0 bytes definitely lost.
* dEQP-VK under the shim:
  * `info.*`: 20 pass, 0 fail, 3 not supported.
  * `api.version_check.*`: 2 pass, 0 fail, 1 not supported.
  * `api.device_init.*`: 239 pass, 0 fail, 13 not supported.
* X200 hardware: vulkaninfo summary and full output with only the gen4 ICD,
  and with all ICDs (lavapipe still enumerates). No new i915 messages in dmesg.

## Verification at M2

* Shim (`libintel_noop_drm_shim.so`, `INTEL_STUB_GPU_PLATFORM=g4x`). The shim
  accepts `execbuffer2` and syncobj waits as successful no-ops: nothing is
  executed, relocations are not applied, and fences are not really signalled.
  Shim results therefore cover object lifetimes, memory and the CPU-side
  batch building only.
  * `vulkaninfo` (summary, plain, `--show-formats --show-promoted-structs`)
    exits 0; hsw, ilk and brw are refused.
  * Under valgrind memcheck (vulkaninfo, `api.smoke.create_s*`,
    `api.object_management.single.*`, `memory.allocation.basic.*`,
    `memory.mapping.suballocation.full.*`): 0 errors, 0 bytes definitely lost.
* dEQP-VK, identical on the shim and on the X200 (pass/fail/not supported):
  * `info.*` 20/0/3, `api.version_check.*` 2/0/1, `api.device_init.*`
    239/0/13.
  * `api.smoke.create_sampler`, `create_shader`: pass.
  * `memory.allocation.*`: 202/0/0.
  * `memory.mapping.*`: 2233/0/2233 (the not-supported half needs
    VK_KHR_map_memory2, which is not exposed).
  * `api.object_management.single.*`: 39/3/5. Fails: `compute_pipeline`,
    `graphics_pipeline` (pipelines are M3); `device` (the test enables
    VK_EXT_pipeline_creation_cache_control unconditionally on 1.1 devices).
* X200 hardware only:
  * `synchronization.basic.fence.*` 6/0/0, `binary_semaphore.*` 3/0/2
    (fence tests cannot pass on the shim).
  * Hand-run batches: an empty command buffer (8 bytes), the trivial batch
    from vkQueueWaitIdle, and a 6000-barrier command buffer chained across
    two batch BOs, submitted twice. All fences signalled; no GPU error state
    and no i915 messages in dmesg after each run.

## Verification at M3

* Build: container build with `--tests`, 63/63 unit tests pass, no
  warnings from `src/intel/vulkan_gen4`.
* Shim, whole groups (no crashes, no aborts other than the known
  ResourceError restarts):
  * `api.*`: 7567 pass, 27653 fail, 232263 not supported, 29 ResourceError
    (multisampled `vkCreateImage`, see Limits). Per case against the M2
    build: 70 Fail -> Pass, no other change.
  * `memory.*`: 2451/155/3752, 6 ResourceError; `synchronization.*`:
    263/1059/63550. Identical per case to the M2 build.
  * Valgrind memcheck on `api.smoke.triangle`: no invalid accesses, 0 bytes
    definitely lost (the 2 "possibly lost" blocks are allocated by
    `drm_shim_device_init`, not by the driver).
* X200 hardware:
  * First `api.smoke.triangle`, hand-run with `INTEL_DEBUG=bat`: pass;
    readback 256x256, 57344 pixels (32, 64, 191, 255) = the clear colour
    (0.125, 0.25, 0.75), 8192 pixels (255, 0, 255, 255) = the triangle.
    No error state, no i915 messages in dmesg.
  * `api.smoke.*`: 7 pass, 1 fail (`compute`: compute pipelines are
    refused).
  * 1000 x `api.smoke.triangle`: 1000 pass, 306 s, no error state.
  * M2 groups unchanged: `info.*` 20/0/3, `api.version_check.*` 2/0/1,
    `api.device_init.*` 239/0/13, `memory.allocation.*` 202/0/0,
    `memory.mapping.*` 2233/0/2233, `synchronization.basic.fence.*` 6/0/0,
    `binary_semaphore.*` 3/0/2. `api.object_management.single.*` 40/2/5
    (`graphics_pipeline` now passes; still failing: `compute_pipeline`,
    `device`).
  * Exploratory `draw.renderpass.simple_draw.*`: 0/4. Two cases use
    `vkCmdClearColorImage` (stub); the two instanced cases have a vertex
    shader that elk compiles with scratch space, which is refused.

## Verification at M4

Build `g4vk-e4ff78457682`. The hardware groups, the 1000x triangle loop, the
10-minute vkcube run and the IMMEDIATE measurement ran on `g4vk-a1a7c6d29d63`,
which differs from it by one source comment (the VS `SamplerCount` note in
`genX_draw.c`); `e4ff78457682` was then deployed and re-checked with
`api.smoke.*`, `simple_draw.*`, the depth-clip program and 300 vkcube frames.

* Build: container build with `--tests`, 63/63 unit tests pass, no
  warnings from `src/intel/vulkan_gen4`.
* Shim (`libintel_noop_drm_shim.so`, g4x), whole groups, no crashes, no
  aborts, no ResourceError:
  * `api.*`: 7576 pass, 27644 fail, 232292 not supported. Per case against
    M3: 29 ResourceError -> NotSupported (multisampled images are no longer
    reported), 9 Fail -> Pass, nothing else changed; no Pass -> non-Pass.
  * `memory.*`: 2457/155/3752. Per case against M3: 6 ResourceError -> Pass,
    nothing else changed.
  * `synchronization.*`: 263/1059/63550, identical per case to M3.
  * `draw.renderpass.*`: 0/491/11975 and `pipeline.monolithic.depth.*`:
    3/1800/6718 (no M3 baseline; the shim executes nothing, so every
    image comparison fails there).
* X200 hardware (error state checked after every group: never set; no i915
  messages in dmesg during the runs). Pass/fail/not supported:

  | Group | Pass | Fail | Not supported |
  |---|---|---|---|
  | `api.smoke.*` | 7 | 1 | 0 |
  | `draw.renderpass.simple_draw.*` | 4 | 0 | 0 |
  | `draw.renderpass.basic_draw.*` | 58 | 96 | 177 |
  | `draw.renderpass.indexed_draw.*` | 50 | 0 | 153 |
  | `draw.renderpass.instanced.*` | 12 | 36 | 968 |
  | `draw.renderpass.depth_bias.*` | 0 | 1 | 5 |
  | `pipeline.monolithic.depth.*` | 1799 | 4 | 6718 |
  | `pipeline.monolithic.stencil.format.d24_unorm_s8_uint.*` | 4177 | 0 | 0 |
  | `clipping.clip_volume.*` | 12 | 0 | 31 |
  | `texture.filtering.2d.*` | 276 | 1 | 1421 |
  | `texture.mipmap.2d.*` | 80 | 0 | 112 |
  | `texture.filtering_anisotropy.*` | 64 | 0 | 64 |
  | `binding_model.descriptor_update.*` | 14 | 25 | 84 |
  | `wsi.xlib.swapchain.{create,render}.*` | 7 | 0 | 14 |
  | `wsi.xcb.swapchain.{create,render}.*` | 7 | 0 | 14 |

  Every failure needs something not implemented:
  * `api.smoke.compute`, `descriptor_update` (13), `depth_bias` (1, an
    amber test with a compute step): compute pipelines.
  * `basic_draw` (96), `instanced` (12): `vkCmdDrawIndirect` /
    `vkCmdDrawIndexedIndirect` (stubs).
  * `instanced` (24, 12 of them also indirect), `depth.depth_only.*_add_view_index`
    (4): multiview.
  * `descriptor_update` (12): storage buffers/images in the fragment shader.
  * `texture.filtering.2d.formats.d24_unorm_s8_uint_stencil.nearest`: upload
    of the stencil aspect (a Gen4 FS cannot write stencil).
* `firstInstance`: the 12 passing `instanced.*` cases draw with first
  instance 0, 1, 3, 4 and 20 and instance counts 0 to 20, reading
  `InstanceIndex` and instance-rate attributes, so on G45
  `3DPRIMITIVE.StartInstanceLocation` offsets instance-rate fetches and the
  VF's IID excludes it (docs/research/05 open question 4).
  `draw.renderpass.shader_draw_parameters.*` (BaseVertex/BaseInstance/
  DrawIndex read directly) is all not supported: `shaderDrawParameters` is
  not claimed.
* Scratch space: the two `simple_draw` instanced cases whose VS elk compiles
  with scratch (refused in M3) pass.
* 1000 x `api.smoke.triangle`: 1000 pass, 308 s, no error state.
* Depth clipping, checked with a small program (`artifacts/m4/depthclip/`,
  not in the tree): a quad with z = x crossing the near plane and one with
  z = x + 1 crossing the far plane, w = 1, D16, depth test ALWAYS. Coverage
  matches Vulkan at every pixel (near quad kept for x >= 0, far quad for
  x <= 0; 0 mismatches in 4096 pixels) and the stored depth equals z/w
  within 0.000007 (half a D16 step). The CTS `clipping.clip_volume.depth_clip.*`
  cases need `VK_EXT_depth_clip_enable` and were not supported.
* vkcube (vktools 1.4.363, xcb, X server on the laptop's own display,
  1440x900 at 50 Hz):
  * Textured cube correct (screenshots `artifacts/m4/`).
  * 10 minutes FIFO: 36000 frames in 724.5 s = 49.7 fps (the panel's
    refresh rate), exit 0, no error state, no i915/drm lines in dmesg.
  * IMMEDIATE: 6000 frames in 16.6 s = 362 fps. FIFO short run: 500
    frames in 10.1 s.
* Not run: xlib/xcb `wsi.*` groups other than `swapchain.create`/`render`,
  `pipeline.monolithic.stencil.*` formats other than D24S8 and the
  `nocolor` subgroup, `texture.*` beyond 2D filtering/mipmaps/anisotropy
  (3D, cube, arrays, shadow, swizzle), `api.*` on the hardware. Valgrind
  ran only on an early M4 build (before the depth/stencil copy path) under
  the shim, on `api.smoke.triangle`, `simple_draw_instanced_triangle_list`
  and `texture.filtering.2d.formats.r8g8b8a8_unorm.nearest`: no invalid
  accesses, 0 bytes definitely lost.

## Verification at M5a

Final build `g4vk-920d58ed009c`. The hardware groups and vkcube ran on
`g4vk-33be87d2233e`. The only difference is that the internal blit shader
in 33be87 added a second half-pixel offset, which broke 5664
`api.copy_and_blit.core.blit_image.*` cases. 920d58 removes it, and
`api.copy_and_blit.core.*` (1/2) was re-run on 920d58.

* Build: container build with `--tests`, 63/63 unit tests pass. All driver
  objects were recompiled with no warnings from `src/intel/vulkan_gen4`.
* Shim (`libintel_noop_drm_shim.so`, g4x), whole groups through deqp-runner
  with 16 jobs: no crash, no abort, no timeout, no ResourceError.
  Pass/fail/not supported:
  * `api.*`: 8218 / 28840 / 230451
  * `memory.*`: 2475 / 137 / 3752
  * `synchronization.*`: 263 / 1059 / 63550
  * `draw.*`: 0 / 895 / 28580
  * `pipeline.monolithic.*`: 289 / 46118 / 419148
  * `texture.*`: 52 / 3909 / 21708
  * `renderpasses.*`: 2071 / 8545 / 71071
  * `binding_model.*`: 1 / 13914 / 136379

  Per case against the M4 sweeps, `memory`, `synchronization`, `draw` and
  `pipeline.monolithic.depth` have no Pass -> non-Pass. `api` has 11:
  * 6 sRGB uniform texel-buffer views went Pass -> Not supported (the claim
    was withdrawn after hardware failures).
  * 5 3D `clear_color_image ... clamp_input` cases went Pass -> Fail under
    the shim only; all 5 pass on the X200.

  The shim executes nothing, so its image comparisons fail.
* X200 hardware. The error state was checked after every group and was
  never set; there were no i915 lines in dmesg during the gate.
  deqp-runner ran with `-j 1`, a 120 s per-test timeout and 250 tests per
  group:

  | Group | Pass | Fail | Not supported | Failures |
  |---|---|---|---|---|
  | `draw.renderpass.*` | 708 | 187 | 11571 | 184 compute pipelines, 3 amber tests with a compute step |
  | `pipeline.monolithic.depth.*` | 1803 | 0 | 6718 | |
  | `pipeline.monolithic.stencil.*` | 8357 | 0 | 50139 | |
  | `pipeline.monolithic.blend.*` | 5331 | 0 | 6875 | |
  | `pipeline.monolithic.color_write_enable.*` | 0 | 0 | 576 | |
  | `pipeline.monolithic.input_assembly.*` | 32 | 3 | 163 | amber tests with a compute step |
  | `pipeline.monolithic.vertex_input.*` | 3237 | 0 | 10059 | |
  | `pipeline.monolithic.sampler.*` (1/4) | 1853 | 1925 | 41701 | 1916 `textureGather` (refused), 9 3D CLAMP_TO_BORDER |
  | `pipeline.monolithic.image.*` (1/4) | 1781 | 0 | 28750 | |
  | `pipeline.monolithic.image_view.*` | 3300 | 660 | 23748 | cube views of more than 6 layers (refused) |
  | `pipeline.monolithic.push_constant.*` | 21 | 5 | 39 | 4 compute, 1 storage buffer |
  | `pipeline.monolithic.framebuffer_attachment.*` | 34 | 14 | 2 | multisampled images (`vkCreateImage` returns OUT_OF_DEVICE_MEMORY; sample count 1 only) |
  | `pipeline.monolithic.render_to_image.*` | 453 | 71 | 801 | rendering to 3D images (refused) |
  | `pipeline.monolithic.logic_op.*` | 0 | 0 | 224 | `logicOp` not claimed |
  | `multiview.*` | 107 | 48 | 683 | 32 queries, 16 multisampled |
  | `texture.*` | 3329 | 632 | 21708 | 384 shadow compares on cube/array textures (refused), 235 cube seams, 10 NPOT REPEAT quirk, 3 `mipmap.cubemap.base_level/max_level` with linear filtering (not root-caused) |
  | `renderpasses.renderpass1.suballocation.*` | 5334 | 69 | 5885 | 57 compute, 8 multisampled images, 4 storage |
  | `api.copy_and_blit.core.*` (1/2, on 920d58) | 10968 | 0 | 56255 | |
  | `api.image_clearing.core.*` | 727 | 0 | 22091 | |
  | `clipping.*` | 56 | 0 | 252 | |
  | `rasterization.*` | 93 | 15 | 14911 | amber tests with a compute step |
  | `glsl.builtin.*` | 0 | 753 | 2440 | compute |
  | `glsl.operator.*` | 3630 | 0 | 0 | |
  | `glsl.texture_functions.*` | 1899 | 424 | 5590 | 155 `textureQueryLod`, 239 integer LOD/gradient/offset lookups in the VS, 29 shadow arrays/cube, 1 compute (refused); plus 12 Crash, a CTS crash in `query.texturesamples.*` (`std::operator+` in deqp-vk; no multisampling claimed) |
  | `wsi.xcb.*` | 49 | 0 | 3980 | |

  The expected non-Pass results are in `driver/ci/g4vk-gm45-fails.txt`, a
  deqp-runner `--baseline` file of 4818 entries. The result CSVs are in
  `artifacts/m5a/` (git-ignored).
* Driver bugs fixed during the gate, measured on hardware:
  * `gl_FragCoord.xy` read the pixel corner. `nir_lower_wpos_center` ran
    before `nir_lower_system_values` had produced `load_frag_coord`. This
    caused 12 `subpass_dependencies.external_subpass/implicit_dependencies`
    failures.
  * `subPixelPrecisionBits` was reported as 4, while SF_STATE is left at 8
    bits. This caused 9 `late_fragment_tests` failures at triangle edges
    against the CTS reference rasterizer.
* `wsi.xcb.*`: in the first gate run, 11 FIFO cases timed out. Reproduced
  with the screen blanked by xscreensaver (DPMS off): 2 Timeout and 1 Flake
  before the screen was unblanked. gdb backtraces of the stuck deqp-vk are
  in `artifacts/m5a/wsi-blanked/`:
  * the main thread waits in `x11_acquire_next_image` (`wsi_queue_pull`);
  * the event thread waits in `xcb_wait_for_special_event`;
  * the present queue thread is idle.

  The X server sends no Present events for a CRTC that is switched off, so
  this is an environment condition of the common X11 WSI and not a g4vk
  bug. `hw-group.sh` keeps the screen unblanked. The deqp-runner wrapper
  now runs deqp-vk with a parent-death SIGKILL, so a timed-out deqp-vk no
  longer outlives the killed wrapper (no leftover processes after the
  repro).
* GPU hangs met during M5a. Each error state, dmesg, caselist and qpa is in
  `artifacts/m5a/hangs/`. Every cause is now refused or avoided:

  | Last test | Cause | Now |
  |---|---|---|
  | `pipeline.monolithic.logic_op.r32g32b32a32_uint.and` | logic op on a non-UNORM target | `logicOp` not claimed, refused at draw time; not supported |
  | `texture.shadow.2d_array.linear_mipmap_linear.always_x8_d24_unorm_pack32` | `sample_c` on an array surface | refused at pipeline creation; Fail (FEATURE_NOT_PRESENT) |
  | `texture.mipmap.cubemap.projected.linear_nearest_nearest_repeat` | REPEAT on a cube sampler | cube samplers use TEXCOORDMODE_CUBE; Pass |
  | `texture.shadow.cube.linear_mipmap_linear.always_d24_unorm_s8_uint` (uptime 30639 s) | `sample_c` on a cube | refused at pipeline creation; Fail (FEATURE_NOT_PRESENT) |
  | `texture.shadow.cube.nearest.less_d16_unorm` (uptime 30749 s) | `sample_c` on a cube | refused at pipeline creation; Fail (FEATURE_NOT_PRESENT) |

* Hand tests (`m5ahand`, not in the tree, 64x64 RGBA8 + D16), all pass on
  920d58:
  * an indirect draw whose parameters are written by `vkCmdCopyBuffer` in
    the same command buffer;
  * depth bias with constant ±100 and slope 2, within 0.5 D16 steps;
  * vertex fetch beyond the bound range reads 0;
  * UBO reads beyond the range read 0;
  * LINE polygon mode with bias;
  * back-face culling with positive and negative viewport heights (fill
    and line);
  * varyings and `gl_FragCoord` at the pixel centre for all 4096 pixels.
* vkcube (vktools 1.4.363, xcb, 1440x900 at 50 Hz), 10 minutes FIFO on
  33be87: 36000 frames in 724.5 s = 49.7 fps, exit 0, no error state, no
  i915 lines.
* Not run on hardware: `api.*` apart from copy_and_blit (1/2) and
  image_clearing; `binding_model.*`; `synchronization.*`; `memory.*`;
  `renderpasses.*` apart from renderpass1.suballocation; the 3/4 of
  `sampler`/`image` and the 1/2 of copy_and_blit not selected; `wsi.xlib.*`.
  The CPU-job path (`G4VK_HOST_OP_CPU_JOB`) has no caller in M5a and is
  untested.

## Verification at M5b part 1

Final build `g4vk-190b29d2e570`. Gate C ran in full on `g4vk-122ff28b583e`;
the groups that contain compute shaders were re-run on 190b29, which adds
two compute lowering fixes (below) and the 10 s bound on query waits. The
other groups (graphics only) are reported from 122ff28b: the changes since
touch only the compute path and query waits.

* Build (gate A): clean container build (`--clean`) of 190b29, 1870
  targets; no warnings from `src/intel/vulkan_gen4` (6 warnings elsewhere
  in the Mesa tree: `mda.c`, `vk_synchronization.c`,
  `vk_acceleration_structure.c`, `brw_analysis_performance.cpp`,
  `aubinator_error_decode.c`, `error2hangdump.c`). The wiring patch adds
  `subdir('src/intel/vulkan_gen4')` to the top-level `meson.build` after
  `subdir('src')`, so that llvmpipe and the gallium winsys libraries exist
  when the driver is configured.
* Shim (gate B, `libintel_noop_drm_shim.so`, g4x, deqp-runner 16 jobs, on
  190b29). Pass / fail / not supported; the shim executes no GPU work, so
  every case that checks GPU output fails, and passes come from the API
  layer and from compute run on the CPU:
  * `api.*`: 8337 / 28762 / 230410
  * `memory.*`: 2476 / 136 / 3752
  * `synchronization.*`: 441 / 1491 / 62940
  * `draw.*`: 0 / 895 / 28580
  * `pipeline.monolithic.*`: 539 / 45868 / 419148
  * `texture.*`: 52 / 3909 / 21708
  * `renderpasses.*`: 2071 / 8545 / 71071
  * `binding_model.*`: 618 / 13591 / 136085
  * `compute.*`: 80 / 9 / 67464
  * `ssbo.*`: 3242 / 0 / 8983
  * `ubo.*`: 0 / 2141 / 11099
  * `image.*`: 1993 / 2475 / 101178
  * `memory_model.*`: 231 / 478 / 17819, 2 Flake
  * `glsl.atomic_operations.*`: 32 / 0 / 1008
  * `subgroups.basic.*`: 6 / 0 / 64
  * `spirv_assembly.instruction.compute.*`: 892 / 86 / 18923
  * `glsl.builtin.*`: 753 / 0 / 2440

  No crash, abort, timeout or ResourceError in these groups. Per case
  against the M5a sweeps (same groups): one Pass -> Fail,
  `api.image_clearing.core.clear_color_image.3d.optimal.single_layer.r5g6b5_unorm_pack16_55x21x11_clamp_input`,
  the shim-only 3D `clamp_input` class noted at M5a (it passes on the
  X200); Fail/Not supported -> Pass: `api` 120, `synchronization` 178,
  `pipeline` 250, `binding_model` 617, `memory` 1. The compute failures
  under the shim all involve images or `vkCmdCopyBuffer`, i.e. GPU copies
  the shim does not execute (image shadows are GPU copies); all pass on
  the X200. `query_pool.occlusion_query.*` cannot work under the shim (no
  PIPE_CONTROL write ever lands): its 48 WAIT cases end in
  `VK_ERROR_DEVICE_LOST` after the 10 s bound, and deqp-vk reports them as
  Crash (before the bound: 49 Timeout at 300 s).
* X200 hardware (gate C), deqp-runner `-j 1`, 120 s per-test timeout, 250
  tests per group, against the M5a baseline. The error state was checked
  after every group and was never set; no i915 GPU-hang lines in dmesg.
  The screen was kept unblanked.

  | Group | Pass | Fail | Not supported | Newly passing vs M5a | Failures |
  |---|---|---|---|---|---|
  | `api.smoke.*` | 8 | 0 | 0 | new | |
  | `query_pool.occlusion_query.*` | 384 | 0 | 57 | new | |
  | `compute.*` | 89 | 0 | 67464 | new | |
  | `memory_model.*` | 711 | 0 | 17819 | new | |
  | `glsl.atomic_operations.*` | 32 | 0 | 1008 | new | |
  | `subgroups.basic.*` | 6 | 0 | 64 | new | |
  | `ssbo.layout.*` (1/4) | 553 | 0 | 748 | new | |
  | `ubo.*` | 2141 | 0 | 11099 | new | |
  | `image.*` (1/4) | 1117 | 3 | 25195 | new | 2 `sample_texture` (block-texel views of BC images in compute, refused), 1 `general_layout.msaa` (4 samples, part 2) |
  | `binding_model.*` (1/4) | 3194 | 275 | 34248 | new | 243 `shader_access` cube views other than the whole 6-layer image (refused); 32 `descriptorset_random.*.frag` `imageStore` in the FS (refused; the CTS checks `vertexPipelineStoresAndAtomics` for vertex stages but not `fragmentStoresAndAtomics`) |
  | `spirv_assembly.instruction.compute.*` (1/2) | 484 | 0 | 9523 | new | |
  | `draw.renderpass.*` | 895 | 0 | 11571 | 187 | |
  | `pipeline.monolithic.depth.*` | 1803 | 0 | 6718 | 0 | |
  | `pipeline.monolithic.stencil.*` | 8357 | 0 | 50139 | 0 | |
  | `pipeline.monolithic.blend.*` | 5331 | 0 | 6875 | 0 | |
  | `pipeline.monolithic.color_write_enable.*` | 0 | 0 | 576 | 0 | |
  | `pipeline.monolithic.input_assembly.*` | 35 | 0 | 163 | 3 | |
  | `pipeline.monolithic.vertex_input.*` | 3237 | 0 | 10059 | 0 | |
  | `pipeline.monolithic.sampler.*` (1/4) | 1853 | 1925 | 41701 | 0 | as M5a |
  | `pipeline.monolithic.image.*` (1/4) | 1781 | 0 | 28750 | 0 | |
  | `pipeline.monolithic.image_view.*` | 3300 | 660 | 23748 | 0 | as M5a |
  | `pipeline.monolithic.push_constant.*` | 25 | 1 | 39 | 4 | `graphics_pipeline.overwrite`: `imageStore` in the FS (refused) |
  | `multiview.*` | 107 | 64 | 667 | 0 | 16 multisampled; 48 `queries`/`non_precise_queries*`: the cases call `vkCmdWriteTimestamp` even in the variants without timestamps, and only those check `timestampValidBits` (VUID-vkCmdWriteTimestamp-timestampValidBits-00829), so the timestamp write is refused. 16 of the 48 (`queries.*`) were Not supported at M5a and run now that `occlusionQueryPrecise` is true |
  | `pipeline.monolithic.framebuffer_attachment.*` | 34 | 14 | 2 | 0 | as M5a |
  | `pipeline.monolithic.render_to_image.*` | 453 | 71 | 801 | 0 | as M5a |
  | `texture.*` | 3329 | 632 | 21708 | 0 | as M5a; the 3 `mipmap.cubemap` cases are now root-caused: `base_level.linear_*` is docs/research/07 D8 (Textures, "Cube base level"), `max_level.linear_nearest` is 34 pixels on one face edge (cube seams) |
  | `renderpasses.renderpass1.suballocation.*` | 5389 | 14 | 5885 | 55 | 8 multisampled resolves; 3 FS storage writes/atomics (refused); 3 `low_resolution_z` cases with alpha-to-coverage (`edge.alpha_to_coverage`, `fuzz.12`, `fuzz.15`): `alphaToCoverageEnable` is not implemented and not refused (MSAA, part 2) |
  | `api.copy_and_blit.core.*` (1/2) | 10968 | 0 | 56255 | 0 | |
  | `api.image_clearing.core.*` | 727 | 0 | 22091 | 0 | |
  | `clipping.*` | 56 | 0 | 252 | 0 | |
  | `rasterization.*` | 108 | 0 | 14911 | 15 | |
  | `glsl.builtin.*` | 753 | 0 | 2440 | 753 | |
  | `glsl.operator.*` | 3630 | 0 | 0 | 0 | |
  | `glsl.texture_functions.*` | 1900 | 435 | 5590 | 1 | as M5a (423 Fail, 12 CTS Crash in `query.texturesamples.*`) |
  | `wsi.xcb.*` | 49 | 0 | 3980 | 0 | |

  Regressions against the M5a baseline: 0 (no baseline Pass case fails;
  the 16 new `multiview.queries` failures were Not supported before). The
  regenerated baseline `driver/ci/g4vk-gm45-fails.txt` has 4094 entries
  (M5a: 4818). Result CSVs: `artifacts/m5b/gate-c-122ff28b/`,
  `artifacts/m5b/gate-c-190b29/`, shim CSVs `artifacts/m5b/gate-b-190b29/`
  (git-ignored).
* Driver bugs found by the gate and fixed in 190b29:
  * `glsl.builtin.function.pack_unpack.{pack,unpack}half2x16_compute`
    aborted in llvmpipe (`lp_bld_nir_soa.c` `do_alu_action`, unhandled
    `pack_half_2x16_split`): llvmpipe scalarizes after its last algebraic
    pass, so the split op that scalarizing creates was never lowered. The
    driver now scalarizes inside its optimisation loop and runs llvmpipe's
    `finalize_nir`, as lavapipe does.
  * `query_pool.occlusion_query.get_reset_*` crashed with a NULL call:
    `OcclusionQueryTestInstance` calls `vkResetQueryPool` with no support
    check (only `BasicOcclusionQueryTestInstance` checks
    `hostQueryReset`). `VK_EXT_host_query_reset` is now exposed (a CPU
    write).
  * Occlusion counts included the driver's clear draws (`blit`,
    `clear_attachments_*` cases): statistics are now enabled only for
    application draws.
* Hand tests (`m5bhand`, not in the tree), all pass on the X200: the 32-bit
  patterns through a UBO, uniform texel buffers (R32_SFLOAT and R32_UINT),
  SSBO, storage image and storage texel buffer, in the FS (sampler) and the
  VS (data port), with `OpArrayLength` and `imageSize`.
* Compute cost: see "Compute on the CPU".
* vkcube (vktools 1.4.363, xcb, FIFO), 10 minutes on 122ff28b: 36000 frames
  in 724.6 s = 49.7 fps, exit 0, no error state, no i915 lines.
* One whole-machine freeze during the 190b29 re-run: the X200 hard-froze
  (no ping, power-cycled by hand) about 90 s into `draw.renderpass.*`.
  Unflushed files place it in deqp-runner chunk c32 (or right after c31):
  c30 and c31 had completed, c32's caselist file was created and then
  nothing else was written. The journal of that boot has no kernel lines
  after 15:52 and no error state was left. Not reproduced, with the safety
  net below on the same build:
  * code review of the indirect path (parameters written by a CPU job in
    the same command buffer, the Count variants): no value read from
    application memory sizes a loop, an allocation or a batch on the CPU.
    The host operation reads one count (compared with the draw index) and
    one command, and writes one `3DPRIMITIVE` and two dwords. `drawCount`
    and `maxDrawCount` are API values (`maxDrawIndirectCount` 65535),
    used at record time. A huge vertex or instance count only makes a long
    draw: the GEM context is non-recoverable (`I915_CONTEXT_PARAM_RECOVERABLE`
    false, which bans it after a reset), nothing disables the heartbeat,
    and Gen4 resets after a stopped heartbeat were seen working in M5a;
  * the 183 `draw.renderpass.indirect_draw.*data_from_compute*` cases, one
    per process, 3 times: 549 Pass;
  * chunks c30, c31 and c32 replayed as deqp-runner ran them, twice: all
    pass;
  * the 16 cases c32 executes (the other 234 are not supported), one per
    process, 20 times: 320 Pass;
  * the whole group three more times (once with a memory watchdog: lowest
    MemAvailable 2365 MiB; twice with 20 tests per chunk): 895 pass each.

  Cause unknown. The same boot had logged iwlwifi firmware errors
  (`NMI_INTERRUPT_WDG`, "Hardware restart was requested"), which recur
  after the reboot.
* Hardware test procedure from M5b on (laptop scripts, not in the tree):
  * `hw-group.sh` sets, at runtime only, `kernel.softlockup_panic=1`,
    `kernel.hardlockup_panic=1`, `kernel.hung_task_panic=0`,
    `kernel.panic=15`, `vm.panic_on_oom=0` and `kernel.nmi_watchdog=1`
    (and refuses to run if the NMI watchdog stays off), so a CPU lockup
    reboots the machine after 15 s instead of freezing it. After an
    unexpected reboot, `/sys/fs/pstore` and `journalctl -k -b -1` are
    checked.
  * The deqp-vk wrapper runs deqp-vk under `ulimit -v 2621440` (2.5 GiB;
    a compute case peaks at about 0.7 GiB of address space), so a runaway
    allocation fails instead of exhausting the swapless 3.8 GiB machine,
    and `sync`s the chunk's caselist before starting deqp-vk, so the chunk
    that was running is known after a crash. `TPG` sets deqp-runner's
    tests per group (default 250, 20 for groups under suspicion).
  * Unchanged: error state checked after every deqp-vk run and every
    group, stop flag on a GPU hang, screen kept unblanked.
* Where docs/design/m5b-cpu-compute-storage-msaa.md (sections 1-2) was
  wrong or incomplete, measured or read at the pinned commit:
  * Image shadows cannot use `isl_memcpy_tiled_to_linear` on the GM45: the
    bit-6 swizzle depends on the physical page (docs/research/07 E10), so
    the CPU detile permuted rows; the shadows are GPU copies instead.
  * UBOs cannot use `pipe_constant_buffer.user_buffer` (llvmpipe asserts);
    `resource_from_user_memory` is used. llvmpipe also has no
    `load_global_constant_bounded`.
  * The subdir goes into the top-level `meson.build` after `subdir('src')`,
    not into `src/meson.build`.
  * The memory-model item: the feature bits do reach a 1.1 device through
    the extension, and `vulkanMemoryModelDeviceScope` is required in
    practice (spirv_to_nir rejects Device scope without it).
  * Screen and context are created lazily, not at device init.
  * llvmpipe's `finalize_nir` and a scalarizing optimisation loop are
    needed (pack/unpackHalf2x16 abort otherwise).
  * The softpipe fallback and the cached (dirty-serial) shadows were not
    built: every dispatch copies its images.
  * The gate `binding_model.shader_access.*storage*` for VS/FS never runs:
    the CTS requires `vertexPipelineStoresAndAtomics` /
    `fragmentStoresAndAtomics` for storage descriptors in those stages, so
    the cases are Not supported.
  * Texel-buffer `txs` in the VS returns 1 (measured); sizes are CURBE
    parameters. elk's VS `load_ubo` ignores the component of a
    non-constant offset (measured); fixed by `align_vs_ubo_load` (now
    `align_ubo_load`, VS and FS).
* Not run on hardware: `api.*` apart from smoke, copy_and_blit (1/2) and
  image_clearing; `synchronization.*`; `memory.*`; `renderpasses.*` apart
  from renderpass1.suballocation; the unselected fractions of
  `sampler`/`image`/`ssbo.layout`/`binding_model` (3/4) and
  copy_and_blit/`spirv_assembly.instruction.compute` (1/2);
  `spirv_assembly` graphics groups; `subgroups.*` apart from basic;
  `wsi.xlib.*`. MSAA (part 2) is not started.

## Verification at M5b part 2

Final build `g4vk-4621cc92f176`. Gate C ran in full on `g4vk-abdcb44b06a2`.
Four fixes found by gates B and C came after it (below), and the groups
they can touch were re-run on 4621cc92: compute, `image.*`,
`binding_model.*`, `draw.renderpass.*`, `pipeline.monolithic.image.*`,
`image_view`, `multiview`, `framebuffer_attachment`, `render_to_image`,
`renderpass1.suballocation`, `copy_and_blit`, `image_clearing`, the
multisample groups, `api.info` and `api.device_init`. The other groups are
reported from abdcb44: the fixes touch only shaders that used `bitCount` or
`bitfieldReverse` (which aborted before), compute dispatches with
block-texel views (refused before), multisampled input attachments and
image format queries.

* Build (gate A): clean container build (`--clean`) of 4621cc92, 1872
  targets; no warnings from `src/intel/vulkan_gen4` (the same 6 warnings
  elsewhere in the Mesa tree as at part 1).
* Shim (gate B, `libintel_noop_drm_shim.so`, g4x, deqp-runner 16 jobs).
  abdcb44: all part 1 groups plus `rasterization.*`,
  `glsl.texture_functions.*` and `glsl.texture_gather.*`; 4621cc92 again
  for `api`, `pipeline.monolithic`, `renderpasses`, `image`, `compute`,
  `binding_model`, `draw` and `texture`. Per case against the part 1 sweep:
  * Pass -> non-Pass: 8, the same 8 on both builds, none a driver
    regression. 2 `api.image_clearing...3d...clamp_input` (the shim-only 3D
    class of M5a). 4 `sampler.border_swizzle.*.transparent_black.no_gather`,
    `sampler.exact_sampling.r16_sfloat...centered` and
    `renderpass1...d24_unorm_s8_uint.input.dont_care.store.self_dep_clear`
    pass when run alone under the shim and on the X200: under the shim the
    read-back holds whatever an earlier case of the same process left in
    reused memory, and the cases that now run (multisampling) changed that.
  * Crashes: 4 `multisample_shader_builtin.sample_mask.bit_count*` on
    abdcb44 were an elk abort (`bitCount`, below), fixed in 4621cc92.
    `renderpass2...mixed_sample_count_subpasses` calls a NULL
    `vkCreateRenderPass2` (the CTS checks only the 4x sample count, not
    `VK_KHR_create_renderpass2`, which is not exposed).
    `pipeline.monolithic.image...combined...r16g16b16a16_sfloat.count_1.size.13x13`
    is `VK_ERROR_DEVICE_LOST` left by an earlier case's occlusion query
    that never becomes available under the shim (the known shim class); it
    passes on the X200. The 48 `query_pool.occlusion_query` WAIT cases are
    as at part 1.
  * Fail/Not supported -> Pass: `api` 122, `pipeline` 178, `renderpasses`
    1728, `image` 168, `draw` 5.
* X200 hardware (gate C), deqp-runner `-j 1`, 120 s per-test timeout, 250
  tests per group, against the part 1 baseline. The error state was
  checked after every group and was never set; no i915 GPU-hang lines in
  dmesg (`dmesg -w` logs with the CSVs). Regressions against the part 1
  baseline: 0. Pass -> Not supported: 67, all from the
  `maxImageDimension2D` ruling or from 4x being claimed: 59
  `copy_and_blit.core.image_to_image.dimensions.src4x8192*`, and 8
  `texture_functions.query.imagesizems.*` (the CTS now asks for
  `shaderStorageImageMultisample`).

  | Group | Pass | Fail | Not supported | Newly passing vs part 1 | Failures |
  |---|---|---|---|---|---|
  | `api.smoke.*` | 8 | 0 | 0 | 0 | |
  | `api.info.*` (new) | 5935 | 1 | 4551 | new | `format_properties.compressed_formats`: no compression feature (missing item 15) |
  | `api.device_init.*` (new) | 239 | 0 | 13 | new | |
  | `query_pool.occlusion_query.*` | 386 | 0 | 55 | 2 | |
  | `compute.*` | 89 | 0 | 67464 | 0 | |
  | `memory_model.*` | 711 | 0 | 17819 | 0 | |
  | `glsl.atomic_operations.*` | 32 | 0 | 1008 | 0 | |
  | `subgroups.basic.*` | 6 | 0 | 64 | 0 | |
  | `ssbo.layout.*` (1/4) | 553 | 0 | 748 | 0 | |
  | `ubo.*` | 2141 | 0 | 11099 | 0 | |
  | `image.*` (1/4) | 2291 | 1 | 24023 | 1174 | `sample_texture.64_bit_compressed_format_cubemap`: the block-texel compute path passes on 2D images; on the 6-layer cube image the sampled result keeps the first pass's texels below row 32 of 80 (root cause not isolated) |
  | `binding_model.*` (1/4) | 3437 | 32 | 34248 | 243 | 32 `descriptorset_random.*.frag`: `imageStore` in the FS (refused; the CTS checks `vertexPipelineStoresAndAtomics` but not `fragmentStoresAndAtomics`) |
  | `spirv_assembly.instruction.compute.*` (1/2) | 484 | 0 | 9523 | 0 | |
  | `draw.renderpass.*` | 907 | 0 | 11559 | 12 | |
  | `pipeline.monolithic.depth.*` | 1803 | 0 | 6718 | 0 | |
  | `pipeline.monolithic.stencil.*` | 8357 | 0 | 50139 | 0 | |
  | `pipeline.monolithic.blend.*` | 5331 | 0 | 6875 | 0 | |
  | `pipeline.monolithic.color_write_enable.*` | 0 | 0 | 576 | 0 | |
  | `pipeline.monolithic.input_assembly.*` | 35 | 0 | 163 | 0 | |
  | `pipeline.monolithic.vertex_input.*` | 3237 | 0 | 10059 | 0 | |
  | `pipeline.monolithic.sampler.*` (1/4) | 3778 | 0 | 41701 | 1925 | (all 1925 part 1 failures pass: integer and 3D borders, cube views, gathers, shadow arrays) |
  | `pipeline.monolithic.image.*` (1/4) | 1781 | 0 | 28750 | 0 | |
  | `pipeline.monolithic.image_view.*` | 3960 | 0 | 23748 | 660 | |
  | `pipeline.monolithic.push_constant.*` | 25 | 1 | 39 | 0 | `graphics_pipeline.overwrite`: `imageStore` in the FS (refused) |
  | `pipeline.monolithic.multisample.*` (new) | 73 | 4 | 10559 | new | 4 `mixed_count.*`: storage writes in the FS (refused; the CTS does not check `fragmentStoresAndAtomics`) |
  | `pipeline.monolithic.multisample_*` (new: `shader_builtin`, `interpolation`, ...) | 65 | 2 | 3947 | new | 2 `multisample_shader_builtin.write_sample_mask.*`: storage writes in the FS (refused; the CTS checks only `sampleRateShading`) |
  | `multiview.*` | 107 | 64 | 667 | 0 | 16 `multisample*`: the cases assume the standard sample locations (coverage 0.5 on the diagonal) without checking `standardSampleLocations`, which is false (ordered grid: 0.25/0.75); 48 `queries`/`non_precise_queries*`: `vkCmdWriteTimestamp` refused (as part 1) |
  | `pipeline.monolithic.framebuffer_attachment.*` | 48 | 0 | 2 | 14 | |
  | `pipeline.monolithic.render_to_image.*` | 524 | 0 | 801 | 71 | |
  | `texture.*` | 3697 | 264 | 21708 | 368 | 235 `filtering.cube.*` (cube seams, as part 1); 16 `shadow.*.linear_mipmap_linear` cube and 2D-array: the emulated compare compares the filtered depth (missing item 9); 10 `explicit_lod.2d.sizes.*_repeat` (NPOT + REPEAT quirk); 3 `mipmap.cubemap` (as part 1) |
  | `texture.multisample.*` (new) | 0 | 0 | 10 | new | (all need `shaderStorageImageMultisample`) |
  | `renderpasses.renderpass1.suballocation.*` | 7521 | 4 | 3763 | 2132 | 4 storage writes or atomics in the FS (refused): `low_resolution_z.fragment_shader.{atomics,image_store}`, `low_resolution_z.fuzz.15` (part 1 put it under alpha-to-coverage; measured: an FS storage-buffer write), `attachment_sparse_filling.input_attachment_1` |
  | `api.copy_and_blit.core.*` (1/2) | 10918 | 0 | 56305 | 9 | (59 Pass -> Not supported, see above) |
  | `api.copy_and_blit.core.resolve_image.*` (new) | 18 | 0 | 222 | new | |
  | `api.image_clearing.core.*` | 727 | 0 | 22091 | 0 | |
  | `clipping.*` | 56 | 0 | 252 | 0 | |
  | `rasterization.*` | 124 | 0 | 14895 | 16 | |
  | `glsl.builtin.*` | 753 | 0 | 2440 | 0 | |
  | `glsl.operator.*` | 3630 | 0 | 0 | 0 | |
  | `glsl.texture_functions.*` | 2310 | 29 | 5586 | 418 | 25 `query.texturequerylod` on cube maps and 4 integer `textureLod`/`textureGrad` of cube maps in the VS (refused, missing items 10 and 11) |
  | `glsl.texture_gather.*` (new) | 800 | 98 | 2276 | new | 98 cube-map gathers (refused, missing item 10) |
  | `wsi.xcb.*` | 49 | 0 | 3980 | 0 | |

  The regenerated baseline `driver/ci/g4vk-gm45-fails.txt` has 500 entries
  (part 1: 4094). New entries against part 1: the 98 cube gathers, 4
  `mixed_count`, 2 `write_sample_mask` and `compressed_formats`, all in
  groups that were not run or were Not supported before. Result CSVs:
  `artifacts/m5b2/gate-c-abdcb44/`, `artifacts/m5b2/gate-c-4621cc92/`
  (git-ignored).
* vkcube for 10 minutes (36000 frames, FIFO, on abdcb44): 49.5 fps, no
  error state, no hang.
* 4x cost, measured with a hand test (`artifacts/m5b2/hand/`): a
  full-window 1280x800 quad per frame, one submit and wait per frame, takes
  3.15 ms at 1 sample and 18.1 ms at 4 samples (a 2560x1600 clear and fill
  plus the resolve draw), 5.8x. The same test renders a slanted triangle
  at 1 and 4 samples (`artifacts/m5b2/hand/msaa-1x-vs-4x.png`): 0 partial
  pixels at 1 sample, 228 edge pixels at 4, all at multiples of 1/4.
* Driver bugs found by the gates and fixed in 4621cc92:
  * `bitCount` and `bitfieldReverse` in a VS or FS aborted in elk (CBIT and
    BFREV assert ver >= 7); found by
    `multisample_shader_builtin.sample_mask.bit_count*` under the shim.
  * `subpassLoad(subpassInputMS, gl_SampleID)` read the neighbouring
    sample at even sample positions under sample shading: the input
    attachment's coordinate truncated the raw FragCoord, which is the
    sample position minus 0.5 there (576
    `renderpass1...self_dep_*_ms` cases).
  * `api.info.format_properties.a8b8g8r8_*_pack32` (mandatory storage
    texel buffers) and `api.info.image_format_properties.{1d,2d}.*` (104
    cases: attachment usages were capped at the framebuffer limits). These
    failed since M5a; `api.info` was not a hardware gate group before.
  * The block-texel compute views (the missing part of maintenance2) came
    in the same build.
* Findings recorded for the next milestones:
  * elk's `gfx6_gather_wa` key array is a one-byte PACKED enum: the
    integer-border substitution of M5a never ran (its texture bits were
    dropped). The driver's texture state now has its own key
    (`struct g4vk_tex_key`).
  * `sampleRateShading` is claimed: the 4x FS runs per sample anyway.
    Without the claim the `min_sample_shading` cases are Not supported;
    with it they pass.
  * `maxImageDimension2D` is 4096 (ruling: only if required). The CTS
    requires maxExtent >= maxImageDimension2D for every optimal 2D
    attachment format, whose maxExtent must allow 4-sample images
    (`vkGetPhysicalDeviceImageFormatProperties` has no sample count), and
    a 4-sample 8192 image would need a 16384 surface.
  * `maxVertexInputBindingStride` 2048 stays a refusal (missing item 12);
    logic ops and timestamps stay unclaimed (reasons under Features and
    "Object and query entrypoints").
  * Persistent kernel logs (pstore) are not available on the X200: it
    boots through the legacy BIOS, without UEFI variables or a ramoops
    region, and no netconsole target is configured. Hang evidence remains
    the synced `dmesg -w` log.
  * Image shadows for compute are still copied per dispatch (shadow
    caching deferred as a performance item).
* Not run on hardware: as part 1, plus the 3/4 of `image.*` not selected
  (other `sample_texture` cases included).

## Verification at M6

Final build `g4vk-d5176330502a`. The full-coverage sweep ran on
`g4vk-972f42fe9e4b`; three fixes found by it came after (mask-stack scan,
cube shadow LOD, demotes inside loops; below), and the groups they reach
were re-run on d5176330: `texture`, `glsl`, `graphicsfuzz` and
`spirv_assembly` in full, plus every `pipeline.*.sampler.*` case. The
reach was measured under the shim with a temporary log in the new pass:
demotes inside loops occur only in `glsl` (30 shaders), `spirv_assembly`
(2) and `graphicsfuzz` (112); the old scan refused shaders only in `glsl`
and `graphicsfuzz`; the shadow change touches only cube depth compares.

* Build (gate A): clean container build (`--clean`) of d5176330, 1947
  targets; no warnings from `src/intel/vulkan_gen4` (the same 6 warnings
  elsewhere in the Mesa tree as at M5b).
* Shim (gate B, `libintel_noop_drm_shim.so`, g4x, deqp-runner 16 jobs) on
  d5176330: `api`, `pipeline.monolithic`, `renderpasses`, `image`,
  `compute`, `binding_model`, `draw` and `texture` against the part 2
  run, plus `glsl`, `spirv_assembly` and `graphicsfuzz`.
  * Pass -> non-Pass against part 2: 123 (89 `api.image_clearing`, 30
    `pipeline`, 4 `draw`), the same 123 on 972f42fe and d5176330. 120
    pass when run alone under the shim; 3 `image_clearing` cases also
    fail alone under the shim (the read-back holds what the no-op shim
    left in reused memory). Of the 123, the 109 inside the X200 sweep's
    subsets pass on the X200; the other 14 are in the half of `pipeline`
    the sweep did not select.
  * Crashes: `pipeline.monolithic.image...r16g16b16a16_sfloat.count_1.
    size.13x13`, as at part 2 (an occlusion query that never becomes
    available under the shim; it passes on the X200).
  * `glsl` and `graphicsfuzz` against the same groups on the build before
    the demote fix: no Pass -> non-Pass apart from one shim Flake
    (`texturequerylod.sampler2darray_floatnon_zero_base_level_fragment`,
    Pass in every X200 run).
* X200 hardware (gates C and D), deqp-runner `-j 1`, 120 s per-test
  timeout, `vk-main` mustpass, one deqp-runner run per top-level group
  (55 groups): `pipeline.*` at 1/2, every other group at 1/1. Every run
  had the sysctl safety net, the `ulimit -v` cap and a synced `dmesg -w`;
  the error state was read after every group.
  * Sweep 1, start of M6 (`g4vk-d71f03d8bfb9`): 21160 s. One GPU hang
    (`graphicsfuzz.cov-dfdx-dfdy-after-nested-loops`, artifacts kept), 257
    `graphicsfuzz` cases not run after it; 195 crashes and 373 fails in
    `synchronization`, 28 fails in `api`, 25 in `memory`.
  * Final sweep on 972f42fe: 22753 s (6 h 19 min), every group complete,
    no GPU hang, error state never set, no i915 hang lines in dmesg.
    Re-runs on d5176330: `texture` 979 s, `glsl` 1192 s, `graphicsfuzz`
    1748 s (complete, no hang), `spirv_assembly` 905 s,
    `pipeline.*.sampler.*` 3515 s.
  * Combined result (the re-runs replacing their groups): 170784 Pass,
    915 Fail, 7 Timeout, 1 Flake, 4 QualityWarning, 0 Crash. Against
    sweep 1: 1108 newly passing, 1 Pass -> Fail
    (`graphicsfuzz.cov-value-tracking-selection-dag-negation-clamp-loop`,
    refused by the mask-stack scan at if depth 17; it rendered correctly
    before). Ruling: the refusal stays at the documented 16 IF / 8 loop
    entries and this case stays in the baseline with that reason. Against the M5b part 2 baseline: no
    listed test regressed; every non-Pass not in it is in a group or
    subset that part 2 did not run, classified below.

  | Group | Fraction | Pass | Fail | Other | Classification |
  |---|---|---|---|---|---|
  | `pipeline` | 1/2 | 28669 | 21 | | 18 `monolithic.bind_point.*write_write` and 3 (`multisample.mixed_count.4_1_unused`, `multisample_shader_builtin.write_sample_mask.1_samples`, `push_constant.graphics_pipeline.overwrite`): VS/FS storage writes, refused; the CTS checks neither `vertexPipelineStoresAndAtomics` nor `fragmentStoresAndAtomics` |
  | `pipeline.*.sampler.*` (re-run) | 1/1 | 17017 | 0 | | every pipeline variant; includes the cube depth compares the shadow change touches |
  | `api` | 1/1 | 55591 | 2 | 4 QualityWarning | `driver_properties.conformance_version` (not conformant, expected); `get_device_proc_addr.non_enabled` (the system loader 1.3.204 returns debug-utils entrypoints; lavapipe fails identically); 4 `object_management.alloc_callback_fail.{descriptor_set_layout,pipeline_layout}_*` QualityWarnings (created without calling the allocation callbacks) |
  | `binding_model` | 1/1 | 14084 | 124 | 1 Flake | 124 `descriptorset_random.*`: VS/FS storage writes, refused (CTS omission as above). Flake: `shader_access...combined_image_sampler_mutable.compute.single_descriptor.cube_base_slice` (in both sweeps; passes 10 of 10 alone) |
  | `image` | 1/1 | 13175 | 194 | | 176 `texel_view_compatible.graphic.*` and 16 `depth_stencil_descriptor.*`: FS storage writes, refused (CTS omission); 2 `sample_texture.*two_samplers_cubemap`: block-texel view of a compressed cube, refused (compressed cubes use the 2D-array layout) |
  | `renderpasses` | 1/1 | 23301 | 8 | | 7 `renderpass{1,2}.suballocation.*` FS storage writes/atomics, refused (CTS omission); `renderpass2.suballocation.low_resolution_z.fuzz.4`: computed depth into layer 1, refused (missing item 16) |
  | `spirv_assembly` | 1/1 | 1776 | 0 | | |
  | `synchronization` | 1/1 | 1932 | 0 | | (sweep 1: 1364 Pass, 373 Fail, 195 Crash) |
  | `glsl` | 1/1 | 15774 | 171 | | 98 cube `texture_gather.*` (missing item 10) and 4 integer `textureLod`/`textureGrad` of a cube in the VS (missing item 11), refused; 66 `derivate.*.texture.msaa4.*`: the 4x emulation renders a 2W x 2H surface, so derivatives span the samples of one pixel and a NEAREST texture gives dFdx 0; `crash_test.divbyzero_vert` and `logical_copy.initialized_struct`: amber VS storage writes without a feature requirement (CTS omission); `struct.uniform.struct_array_dynamic_index_fragment`: intermittent, an elk message-register hazard on m14 (below; fixed after acceptance by an elk patch) |
  | `texture` | 1/1 | 4769 | 260 | | all in the M5b baseline: 235 `filtering.cube.*` (cube seams), 12 `shadow.cube.linear_mipmap_linear.*` (missing item 9), 10 `explicit_lod.2d.sizes.*_repeat` (NPOT + REPEAT), 3 `mipmap.cubemap.*` |
  | `multiview` | 1/1 | 214 | 128 | | renderpass1 and renderpass2 variants: 32 `multisample*` (standard sample locations assumed; `standardSampleLocations` is false), 96 `queries`/`non_precise_queries*` (`vkCmdWriteTimestamp` refused) |
  | `graphicsfuzz` | 1/1 | 735 | 7 | 7 Timeout | 7 refused by the mask-stack scan (missing item 17); the 7 Timeouts are compile time (also over 300 s under the no-op shim, without GPU work: elk register allocation on fully unrolled fragment shaders, `spv-copy-object` about 21k instructions) |
  | `memory` | 1/1 | 2612 | 0 | | (sweep 1: 25 Fail, fixed by `nir_lower_idiv`) |
  | `ubo`, `ssbo`, `memory_model`, `query_pool`, `draw`, `wsi`, `rasterization`, `compute`, `robustness`, `clipping`, `fragment_operations`, `dynamic_state`, `info`, `subgroups`, `device_group`, `imageless_framebuffer`, `ycbcr` | 1/1 | 2141, 3242, 711, 400, 948, 100, 124, 89, 169, 56, 66, 64, 20, 10, 6, 4, 2 | 0 | | |
  | 38 other groups (`shader_object`, `transform_feedback`, `video`, `mesh_shader`, `ray_*`, `sparse_resources`, `tessellation`, `geometry`, ...) | 1/1 | 0 | 0 | | Not supported throughout |

  Per-group counts with wall times, and every non-Pass result with its
  classification: `artifacts/m6/sweep/m6-sweep-groups.csv` and
  `artifacts/m6/sweep/m6-sweep-failures.csv`, with each group's
  results.csv beside them (git-ignored). The regenerated baseline
  `driver/ci/g4vk-gm45-fails.txt` has 926 entries (925 after acceptance) (part 2: 500): 31 part 2 entries now pass and are gone, 4 in the unselected half of `pipeline.*` are kept, and the new ones come from groups or subsets part 2 did not run entries (part 2: 500).
* `textureCompressionBC` (mandatory item 15, closed in M6) on the X200,
  from the sweep above: BC1-BC5 are sampled natively; BC6H and BC7 are
  stored as the application wrote them and decoded on the CPU (the
  `util/format` BPTC decoder) into a shadow the sampler reads, after
  every write; see Formats. Results of every case
  with a BC format in its name: `api.info.format_properties.
  compressed_formats` Pass; `api.info` 480 Pass; `api.format_features` 16
  Pass; `api.copy_and_blit` 5878 Pass; `texture.compressed` 96 Pass and
  `texture.compressed_3D` 96 Pass (all BC1-BC7 cases; the ETC2/ASTC cases
  are Not supported); `image.extended_usage_bit_compatibility` 128 Pass;
  `pipeline.monolithic` 52 Pass; `image.texel_view_compatible` 704 Pass
  and 176 Fail. The 176 are `graphic.basic.{2d,3d}_image.texture_read`
  through integer views (`r16g16b16a16_{u,s}int`, `r32g32_{u,s}int`,
  `r32g32b32a32_{u,s}int`) and fail with `VK_ERROR_FEATURE_NOT_PRESENT`
  from `vkCreateGraphicsPipelines`: the test writes its result to a
  storage image from the FS, which g4vk refuses (the CTS does not check
  `fragmentStoresAndAtomics`). Checked against the driver log after
  acceptance: 20 of the 176 (every source and view format) each log
  "MESA_SHADER_FRAGMENT shader uses storage image writes or atomics in a
  vertex or fragment shader, not implemented yet".
* `glsl.struct.uniform.struct_array_dynamic_index_fragment` (FS, SIMD16):
  an elk bug, fixed after M6 acceptance by
  `driver/patches/0002-elk-compute-to-mrf-stop-at-uniform-pull.patch`
  (applied by `toolchain/build-mesa.sh` after `mesa-wiring.patch`;
  third_party stays pristine). On Gen4-6 a varying-offset pull (sampler
  `ld`, `send(16) 13`, mlen 3) sends its offsets in m14-m15, and a
  uniform-offset pull (OWord Block Read) builds its header in m14
  (`mov(8) m14, g0`, `mov(1) m14.2, 0`); the uniform pull gets that MRF
  only in `lower_uniform_pull_constant_loads()`, after the
  `compute_to_mrf()` passes, so until then it shows no MRF use.
  `compute_to_mrf()` therefore moved a varying pull's offset computation
  (`shl(16) m14<1>D g4<0,1,0>D 0x4`) above a uniform pull whose header
  then overwrote it: the varying pull was sent with m14 holding a copy of
  g0, the thread payload header, which changes from run to run, hence
  the intermittent result. The patch stops the scan at a not yet lowered
  uniform pull on ver < 7. INTEL_DEBUG=fs dumps before and after:
  `artifacts/m6/m14/`. Measured on the X200: before (d5176330), 9 of 20
  runs alone pass (3 of 6 and 1 of 6 earlier; Fail in 3 of 4 sweep runs);
  with the patch (4beeb562), 50 of 50 pass, `glsl.struct.*` 80/80 and
  `ubo.*` 2141/2141 (11099 Not supported), error state clear. Under the
  shim `spirv_assembly`, `texture` and `graphicsfuzz` show no Pass ->
  non-Pass. It is not the "Register spilling not supported with m14 used"
  compile failure (a FS that spills and pulls uniforms fails to compile;
  not seen in the M6 sweeps).
* Driver bugs found by the sweeps and fixed in M6:
  * `vkQueueSubmit` without fences passed a stale `cliprects_ptr`, which
    i915 rejects (EINVAL) without `I915_EXEC_FENCE_ARRAY`:
    VK_ERROR_DEVICE_LOST in 195 `synchronization` cases.
  * `vkCmdSetEvent`/`vkCmdResetEvent`/`vkCmdWaitEvents` were refused;
    now CPU jobs (397 cases).
  * Block-texel views of compressed images sampled in a VS/FS (2
    `api.copy_and_blit...reinterpret` cases).
  * Integer division and modulo through elk's Gen4 math box gave wrong
    results (25 `memory.pipeline_barrier.graphics.*`; 796 div/mod cases
    re-checked). The cause, found after acceptance: `elk_gfx4_math`
    selects SCALAR data mode when the first operand is uniform, and the
    per-channel second operand then gives one channel's result to every
    channel; pow has the same defect and is now lowered too (below).
  * A fragment input the VS does not write asserted in elk
    (`glsl.linkage...vertex_declare_fragment_use`); `gl_PointCoord` needs
    the SF kernel's point-sprite path (`glsl.builtin_var.pointcoord`; 149
    point cases re-checked).
  * GPU hangs: `discard` in a loop next to a returned pixel looped
    forever (`graphicsfuzz.while-inside-switch`); 36 nested loops
    overflowed the EU mask stack (`graphicsfuzz.
    cov-dfdx-dfdy-after-nested-loops`, now refused); a pixel shader
    computing depth into depth layer 1 (`renderpass2.suballocation.
    low_resolution_z.fuzz.4`, GPU HANG ecode 4:1:fdfffffd, the
    3DPRIMITIVE never retires; the same draw at layer 0, or without the
    computed depth, does not hang; now refused).
  * The texture cache is invalidated (PIPE_CONTROL) after barriers and at
    the start of every segment: MI_FLUSH does not invalidate it on the
    G45. Both cases cited for it turned out to be compiler bugs (idiv and
    the elk m14 hazard); the A/B after acceptance (below) found no test
    that distinguishes the flush on and off. It stays as a precaution.
  * Found by the final sweep and fixed in d5176330: the mask-stack scan
    stepped 16 bytes over compacted (8-byte) G4X instructions and counted
    every new maximum twice (`MAX2` with `++`), so it refused
    `glsl.crash_test.divbyzero_frag` (real if depth 2) and
    `glsl.indexing.tmp_array.float_const_write_dynamic_read_fragment`;
    the shadow mip blend on cube maps failed 36
    `texture.shadow.cube.{nearest,linear}_mipmap_linear.*` cases that the
    hardware LOD passes (now 2D arrays only); demotes inside loops left
    the EU mask stack unbalanced for later shaders (4 `glsl` FS cases
    wrong in every sweep and right alone; found by running the failing
    case after each predecessor in its deqp-runner group, culprits
    `glsl.discard.dynamic_loop_{dynamic,uniform}`).
* Applications on the X200 (`artifacts/m6/apps/`: screenshots and logs;
  the error state read "No error state collected" after each run), on
  d5176330:
  * vkcube and vkcubepp, IMMEDIATE: 7000 frames in 20.14 s and 20.16 s,
    347 fps (2.88 ms per frame); FIFO runs at the panel's 50 Hz (600
    frames in 12.15 s). vkcube FIFO for 10 minutes: stopped by the timeout
    at 600.01 s, no error.
  * vkmark (xcb): score 272 (vertex 282/281, texture 318/314, shading
    211/202/163/157, effect2d 268/98, desktop 307, cube 436, clear 503).
  * Sascha Willems examples (10 s benchmark runs), fps: triangle 182.4,
    texture 123.2, texturearray 157.6, pipelines 39.3, offscreen 19.2,
    multisampling 40.1, computeparticles 12.8.
  * zink: does not load (it requires `robustness2.nullDescriptor`,
    VK_EXT_robustness2, which g4vk does not expose).
  * The same set on 972f42fe (`artifacts/m6/apps/build-972f42fe9e4b/`):
    within 5% of these figures (vkmark 271, computeparticles 13.4 fps).
* Performance notes (`artifacts/m6/apps/perf/`, a hand benchmark):
  * A full-window 1280x800 triangle: 3.16 ms per frame at 1 sample, 18.1
    ms at 4 samples.
  * Draws: about 7 us of CPU per `vkCmdDraw` to record and 7.8 us per
    draw to submit and wait; a one-draw command buffer records in 0.23 ms
    and submits in 0.11 ms.
  * Compute (CPU path): the first dispatch 0.25 ms, each further dispatch
    in the same command buffer 16-18 us.
  * `perf` (draw loop, user time): `emit_draw` 15.8%,
    `g4vk_queue_submit` 11.1%, `_mesa_hash_data` 9.0% (variant lookups),
    `g4vk_cmd_buffer_reloc` 7.8%, `variant_get` 5.1%. Caching the variant
    per pipeline state and the relocation list per segment are the first
    candidates.
* Laptop availability: two network outages during the sweeps, both the
  Wi-Fi adapter's RF kill toggling (journal); no reboot (uptime
  continuous); not driver-related.
* Not run on hardware: the half of `pipeline.*` outside the 1/2 subset,
  apart from `sampler.*`, which ran in full. Every other group ran in
  full.

## After M6 acceptance

Review items run on the X200 after acceptance, each on a staged build
(never deployed until the end), with the sysctl safety net and the
`ulimit -v` cap; the error state read "No error state collected" after
every group, and no GPU hang was logged. Outputs: `~/g4vk-test/review/`
on the laptop.

* elk m14 hazard (`glsl.struct.uniform.struct_array_dynamic_index_fragment`):
  fixed by `driver/patches/0002-elk-compute-to-mrf-stop-at-uniform-pull.patch`,
  details in the M6 section. 50/50 alone with the patch, 9/20 without;
  `glsl.struct.*` 80/80, `ubo.*` 2141 Pass / 11099 Not supported.
* pow and the math box: a hand test (SIMD16 FS writing
  `pow(push constant, per-pixel exponent)`, `a % push constant` and
  `a / push constant` per pixel) on d5176330 gives 192 and 184 of 256
  odd-x pow pixels wrong (two parameter sets), even-x pixels right; with
  the idiv lowering switched off (experiment build) imod and idiv go
  wrong the same way. pow is now `exp2(log2(a) * b)` (`lower_fpow` in the
  compiler options): 0 wrong pixels for pow, imod and idiv;
  `glsl.builtin.*`, `glsl.operator.*` and `graphicsfuzz.*` 7574 results
  without a non-pass outside the baseline (the classified graphicsfuzz
  compile timeouts skipped).
* Texture-cache flush / idiv A/B on the experiment build (elk patch in,
  both changes switchable), the 12
  `memory.pipeline_barrier.graphics.host_write_{uniform_buffer,uniform_texel_buffer,storage_texel_buffer}.*`
  cases: both on 12 Pass; flush off 12 Pass; idiv lowering off 12 Fail;
  both off 12 Fail. With the flush off the struct case passes 20/20, and
  `texture.filtering.2d`, `texture.mipmap.2d`, `texture.swizzle` and
  `api.copy_and_blit.core.image_to_image.simple_tests` give 1487 Pass,
  10298 Not supported, no other result. No test found distinguishes the
  flush on and off; it is kept as a precaution (crocus emits the same
  PIPE_CONTROL bit on G4X).
* CPU compute use-after-free: `cs_job_run` deleted its llvmpipe sampler
  states without unbinding them, and the next job's
  `lp_csctx_set_sampler_state` read the freed states. It segfaulted once
  per M6 sweep, both times as a Flake of
  `binding_model.shader_access.primary_cmd_buf.bind.with_template.combined_image_sampler_mutable.compute.single_descriptor.cube_base_slice`
  (dmesg at uptime 36612 s and 62002 s, same code bytes; resolved to
  `lp_state_cs.c:1517`). The sampler states are now unbound first. A gdb
  check over the 46-case batch around that case: 2046 reads of freed
  sampler states on d5176330, 0 on the fix; `binding_model.shader_access.*.compute.*`
  1770 Pass / 3610 Not supported, `compute.*` and
  `memory_model.message_passing.*` 377 Pass, nothing outside the
  baseline. The crash itself did not reproduce in 60 runs on d5176330.
* M5a segfault group: the 40 segfault lines of M5a (uptime
  29158-29183 s) are a NULL `linear_ctx` in `linear_alloc_child`
  (canary check on address 0), most likely the 12
  `glsl.texture_functions.query.texturesamples.sampler2dms*` cases, which
  crashed in all four M5a `glsl_texfn` runs (12 cases in 3-4 runs, about
  40 processes). They do not crash in any M6 run; on d5176330 the group
  gives 16 Pass and 8 Not supported (the `*_compute` variants), 0 new
  segfault lines. The fixing change was not identified.
* `i915_swizzle_info`: bit6 swizzle none for X and Y tiling ("L-shaped
  memory detected"), so the CPU tiling paths need no bit-6 swizzle.
* Open items:
  * driverID is `VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA` (ruling), with
    driverName "g4vk": applications and layers that key anv workarounds
    on the driver ID apply them to g4vk too; not audited.
  * Perf: the CPU reads and writes of tiled images go through a fenced
    GTT map; small UBO ranges could be pushed as constants instead of
    pulled.
* Deployed as current: g4vk-d02cf0c311c1 (d5176330 plus the elk patch,
  the pow lowering and the sampler unbind). On it: the hand test 0 wrong
  pixels; `api.smoke.*`, `glsl.struct.*` and
  `wsi.xcb.swapchain.render.*` 95 Pass, 1 Not supported; vkcube 300
  frames, exit 0; error state clear. The sweep figures in the M6 section
  are from d5176330 and 972f42fe.

## Verification at M7a (review fixes)

Three read-only reviews of the driver (core objects; GPU command
generation; shaders, NIR lowering and CPU compute; reports in
`artifacts/review/`, git-ignored) produced fixes on three branches, one
commit per finding, written without building or running. They were merged
into main in that order (`Merge review fixes: core objects`, `... GPU
state`, `... shaders and compute`), each built and run on the X200 against
`driver/ci/g4vk-gm45-fails.txt` with deqp-runner (-j 1, 120 s per test),
the sysctl safety net, the `ulimit -v` cap and a synced `dmesg -w`. Every
build was warning-free in `vulkan_gen4`; no commit needed a build fix, no
group had an unexpected result, and no commit was reverted. After every
group the error state read "No error state collected"; no GPU hang and no
segfault was logged during M7a (dmesg counts unchanged from before:
2 segfaults, 20 hang lines, all from M6). Outputs:
`artifacts/m7a/` (git-ignored). One network outage (the Wi-Fi adapter's RF
kill toggling at 00:27, journal) interrupted nothing.

* Core objects (build 1fbf08626351): `memory.*` 2612 Pass; `api.device_init.*`
  and `api.info.*` 6175 Pass; `api.object_management.*` (1/2) 213 Pass,
  1 QualityWarning; `info.*` 20 Pass; `image.*` (1/3) 4498 Pass, 63
  expected; `texture.compressed*` 192 Pass; `synchronization.*` (1/2) 967
  Pass; `query_pool.*` 400 Pass; `wsi.xcb.swapchain.*` 26 Pass;
  `draw.*indirect*` 556 Pass; `compute.*` 89 Pass.
* GPU state (build 3ff435dba13d): `api.image_clearing.*` 13404 Pass;
  `draw.*` 948 Pass; `query_pool.*` 400 Pass;
  `pipeline.monolithic.multisample.*` 73 Pass, 4 expected;
  `renderpasses.*` 23301 Pass, 8 expected; `glsl.texture_functions.*`
  2335 Pass, 4 expected; `api.copy_and_blit.*` 33629 Pass; `texture.*`
  4769 Pass, 260 expected (shadow cube included, no hang);
  `binding_model.*` (1/2) 6951 Pass, 61 expected; `pipeline.*.sampler.*`
  17017 Pass. No pipeline was refused for more than 16 (sampler, class)
  pairs, and no "invalid usage or driver bug" result appeared.
* Shaders and compute (build 731d514262c5, the final build):
  `compute.*` 89 Pass; `image.*` 13175 Pass, 194 expected;
  `spirv_assembly.instruction.compute.*` 986 Pass; `memory_model.*` 711
  Pass; `pipeline.monolithic.multisample.*` 73 Pass, 4 expected;
  `renderpasses.*input_att*` 2 Pass, 2 expected; `graphicsfuzz.*` 735
  Pass, 14 expected (the extra `nir_lower_idiv` in the texture emulation
  refuses nothing new at the mask-stack limit); `pipeline.*.sampler.*`
  17017 Pass. `glsl.texture_functions`, `glsl.texture_gather`,
  `texture.shadow` and binding-model compute access ran in the final
  groups below on the same build.
* Final groups on 731d514262c5: `glsl.*` 15775 Pass, 170 expected;
  `texture.*` 4769 Pass, 260 expected; `binding_model.*` 14085 Pass, 124
  expected; `api.*` 55591 Pass, 2 expected, 4 QualityWarning;
  `pipeline.*` (1/2) 28669 Pass, 21 expected. Identical to the M6 figures
  (`binding_model`: the M6 Flake passes). Baseline unchanged (925 entries).
* Hand tests (`artifacts/m7a/m7-hand/`):
  * Compute staging (one command buffer, 300 dispatches over a 768 x 768
    R32_UINT storage image, each adding 1): before the fix (1fbf08626351)
    +680 MiB of shmem, 15.3 ms per dispatch; with it +7 MiB, 9.4 ms per
    dispatch; every texel 300 in both.
  * The empty zero-grid job that makes llvmpipe drop a job's bindings:
    one-invocation dispatches cost 19.9-20.2 us each against 18.2-19.2 us
    without it (three runs each), about 1.5 us per dispatch.
  * Core limits: 4096 x 4096 RGBA32F arrays of 3 and 5 layers (1027 and
    1797 MiB with the Gen4 array spacing, sizes d5176330 accepted and no
    allocation could hold) now fail with `VK_ERROR_OUT_OF_DEVICE_MEMORY`;
    256 MiB allocations stop after 6 (the 1536 MiB heap; d5176330 took 64,
    16 GiB) and fit again after frees; a query pool of 2^20 + 1 queries
    fails, 2^20 succeeds; sparse and protected image flags are refused.
* Hardware questions of the shader review:
  * Item 3: the G45 applies the sampler's `mipLodBias` to an explicit LOD
    (`textureLod` at LOD 0 and 1 through samplers with bias 0 and 1 reads
    levels 0, 1, 1, 2). So plain `textureLod` is right, and the emulated
    LINEAR-mipmap shadow lookup on 2D arrays (`shadow_lambda` adds the
    bias in the shader, then samples the two levels with `txl`) applies a
    non-zero bias twice. Open; the fix route is to sample the two levels
    at `l - bias` or through an internal SAMPLER_STATE copy without bias
    and LOD clamps. Whether any CTS case combines the two was not checked;
    the `texture.shadow.*` cases all pass.
  * Item 11: `log2(0)` on the Gen4 math box returns NaN, not -inf; the
    `max(lambda, minLod)` clamp then returns the non-NaN operand, so the
    blend factor is 0 and the result is the level-0 compare (measured:
    0.25 blended to 64 of 255 as expected, with lambda NaN). No fix needed.
    Correction (g4sim hardware probe hw-math-a): log2(+-0) is -inf, as the
    PRM says; the NaN was an inference that -inf explains equally
    (`max(-inf, minLod)` is minLod too). The conclusion stands.
* Not exercised on hardware: the failure paths of the core fixes
  (device lost after a partial submission, presumed-offset invalidation
  after a failed execbuf, the compare-and-swap race of the first map,
  the relocation error instead of UNREACHABLE), the per-class sampler
  split with a sampler actually shared by a cube and a 2D lookup (whether
  a CTS case does this was not checked), integer-border `txl` offsets at a level above 0,
  `copy_deref` reaching llvmpipe, alpha-to-coverage with an output array,
  and single-sample input attachments in a 4-sample per-sample subpass.
  Shader review item 12 (unwritten non-generic FS inputs) was not tested.
* Not run in M7a: the rest of vk-main (no full sweep); `pipeline.*`
  outside the 1/2 subset apart from `pipeline.*.sampler.*`.
* Deployed as current: g4vk-731d514262c5 (main at
  `Merge review fixes: shaders and compute`): hand tests above, `api.smoke`
  triangles and `wsi.xcb.swapchain.render.basic` pass, vkcube 300 frames,
  error state clear.

## Performance milestone (packages R0, A, E1, C, B, S, D)

The CPU cost per draw and per submission was the bottleneck (baseline
report and design in `artifacts/perf/`, git-ignored). The work landed as
R0 (counters behind `G4VK_PERF`, the hand benchmark `driver/tools/g4bench`,
the split of `genX_draw.c` and unused scaffolding) and four packages
merged in this order, each built warning-free and run on the X200 before
the next: A (device-level BO cache, `Merge perf package A`), E1 (program
signature cache), C (draw state cache), B (submission: per-segment
object lists, `I915_EXEC_NO_RELOC`). No package needed a revert or a
build fix. A/B switches: `G4VK_DEBUG=nostatecache`, `noprogcache`,
`forcereloc`; with each, every g4bench image is identical to the run
without it and to R0 (`run-perf.sh`, `run-toggle.sh` 14 classes).
Two more packages followed, merged and run in the same way: S (X-tiled
swapchain images, `Merge perf package S`) and D (binding reuse:
pre-packed SURFACE_STATE per view, binding cache, program signature cache
with 8 entries, `Merge perf package D`). Neither needed a build fix; D
needed one correctness fix on hardware (texture cache invalidate after
STATE_BASE_ADDRESS, see Descriptors). Their switches,
`G4VK_DEBUG=linearscanout` and `nobindcache`, give the same images as
the builds before them.

g4bench, counters off, 100 frames, median of three runs, ms per frame
(record / submit / wait); vkmark 800x600 and vkcube IMMEDIATE:

| Step | build | draws 1000 same | draws 10 same | draws 1000 all | GEM creates per frame | vkmark | vkcube 500x500 / 1280x800 |
|---|---|---|---|---|---|---|---|
| baseline | 731d514262c5 | 14.4 (8.7 / 1.6 / 4.1) | 0.60 | 19.3 | 18 | 197 | 335 / 100 fps |
| R0 | 216d734278df | 14.40 (8.69 / 1.64 / 4.07) | 0.600 | 19.14 | 18 | 196 | 335 / 101 |
| + A | 21f6dd8083c5 | 11.19 (5.99 / 1.13 / 4.07) | 0.305 | 15.24 | 0 (setup only) | 196 | 336 / 101 |
| + E1 | 396d33e43eb4 | 9.22 (4.02 / 1.16 / 4.07) | 0.286 | 15.48 | 0 | 196 | 335 / 101 |
| + C | 9567c31250aa | 3.65 (2.92 / 0.12 / 0.61) | 0.246 | 14.54 (10.87 / 1.02 / 2.64) | 0 | 196 | 336 / 101 |
| + B | a729f43b76da | 3.85 (3.17 / 0.07 / 0.61) | 0.241 | 13.33 (10.37 / 0.31 / 2.65) | 0 | 197 | 335 / 101 |
| + S | 77671316af99 | 3.76 (3.08 / 0.07 / 0.61) | - | 13.49 (10.51 / 0.33 / 2.65) | 0 | 261 | 430 / 138 |
| + D, final | 10953065dd2c | 2.47 (2.18 / 0.03 / 0.26) | 0.231 | 9.70 (7.05 / 0.25 / 2.40) | 0 | 260 | 429 / 137 |
| + dirty tracking | 6fd3c4d69776 | 0.444 (0.161 / 0.029 / 0.255) | 0.214 | 9.40 (6.75 / 0.25 / 2.40) | 0 | 260 | - / 138 |
| + second round | 8fbc90a9face | 0.445 (0.160 / 0.029 / 0.256) | 0.215 | 8.75 (6.09 / 0.25 / 2.40) | 0 | 261 | - / 139 |

vkcube from S on: wall fps of 2300 frames (3000 before). The S row is
the before-D run of the D session, on the S build. The dirty-tracking
row: median of five runs interleaved with 158a1d148871 (the D row's
code), vkmark IMMEDIATE median of three; see "Dirty tracking of
application draws". The second-round row: median of five runs
interleaved with 8c37136a0d81 (the dirty-tracking code) and
d0cf8009b408; see "Second perf round".

* 1000 identical draws: 14.4 to 3.85 ms per frame (3.7x). The GPU time
  falls with the CPU time (wait 4.07 to 0.61 ms) because the GPU no longer
  re-reads unchanged state. 10 draws: 0.60 to 0.24 ms.
* `draws 1000 all` (texture, uniform and pipeline changes on every draw)
  gains less (19.3 to 13.3 ms): binding tables and samplers are still
  written per draw, and the program signature never hits there (E1 costs
  about 1.5 % on this case).
* vkmark and vkcube do not move up to B: vkcube is GPU-bound on its
  linear swapchain images and draws once per render pass, after which
  the draw state cache re-emits everything.
* S (X-tiled swapchain images): vkcube IMMEDIATE 640x480 308 to 406 fps,
  1280x800 101 to 139, 1440x900 window 90 to 127 (start-up removed, same
  session); vkmark IMMEDIATE score 197 to 261 (clear 299 to 470 fps),
  MAILBOX 272 to 508 (clear 503 to 1554). Sascha Willems triangle 183
  (baseline report) to 426, texture 123 to 188 fps. `linearscanout` on the S build gives the
  numbers before S. Common WSI's blit path (`MESA_VK_WSI_DEBUG=buffer`,
  render to a tiled image and copy) measured on the build before S gains
  far less (1280x800 109 fps, vkmark 206). Full screen at 1440x900:
  MAILBOX and FIFO flip, IMMEDIATE copies, before and after S; IMMEDIATE
  costs 3.7 to 3.8 ms more per frame than MAILBOX in both (vkcube 9.43
  against 5.70 ms after S).
* D (binding reuse), ms per frame against the S build in the same session
  (median of three, G4B_SETS 2), with crocus (baseline report) where it
  has the case: `same` 3.76 to 2.47 (crocus 0.45 to 0.50); `pc` 4.24 to
  3.90 (uniform per draw 1.7 to 1.9); `ubo` 3.92 to 3.34; `vb` 4.11 to
  3.18; `pipe` 11.28 to 7.92; `tex` 10.93 to 6.40 (texture per draw 2.3
  to 2.8); `texsame` 7.93 to 2.58; `all` 13.49 to 9.70; `rebind` 10.99 to
  2.80. With 4 sets `tex` 6.41 and `all` 9.78; with 16 sets, more than the
  cache holds, `ubo` 4.21 (0.26 slower than before D), `tex` 8.56, `all`
  11.90. The textured cases keep a GPU wait of 2.3 to 2.4 ms against
  0.26 for `same`. Counters as designed: two binding tables reused per
  draw in `same`, `texsame` and `rebind`; misses only in the first draws
  of a state BO with 2 or 4 sets and on every draw with 16;
  `signature_hits` = draws - 2 per frame in `pipe` and `all`.
* B makes `draws 1000 same` 0.2 ms slower in record time although it does
  not touch recording: perf stat shows the same instruction count with
  8 % more cycles and 37 % more L1 instruction-cache misses, a code layout
  effect of the larger `g4vk_queue.c` on the Core 2.
* Counters: the BO cache serves every batch, state and temporary BO after
  warm-up and stays under 6 MB of GEM objects system-wide in 600-frame
  runs (cap 16 MiB); `signature_hits` is N-1 per frame for unchanged
  programs; the `skip_*` counters show each group re-emitted only on
  change; `exec_no_reloc` covers every execbuf with relocations after the
  first four, with no presumed-offset mismatch; a command buffer with 768
  segments passes 15 objects per execbuf at most instead of 143.
* NO_RELOC fallback (K1): `i915_gem_drop_caches` does not unbind objects
  on this machine, so eviction could not be provoked; `driver/tools/k1test`
  forces a target to a new placement under NO_RELOC instead (8 of 8 rounds
  relocated, kernel 6.8). Resubmission and SIMULTANEOUS_USE resubmission
  (`G4B_RESUBMIT=1/2`) give the image of the re-recording run.
* CTS against `driver/ci/g4vk-gm45-fails.txt` on the final build, no
  unexpected result: `api.smoke` 8 Pass; `wsi.xcb.swapchain.*` 26 Pass
  (`render.*` 7); `draw.*` 948; `dynamic_state.*` 64;
  `fragment_operations.*` 66; `api.command_buffers.*` 51;
  `api.object_management.*` 404, 4 Warn (as in M6); `query_pool.*` 400;
  `multiview.*` (1/3) 79, 53 expected; `rasterization.*` (1/2) 56;
  `compute.*` (1/3) 31; `memory.*` 3323; `synchronization.*` (1/2) 967;
  `api.copy_and_blit.*` (1/4) 8499; `api.image_clearing.*` 13404;
  `renderpasses.*` (1/4) 5775, 1 expected; `binding_model.*` (1/2) 6951,
  61 expected; `texture.*` 4769, 260 expected;
  `pipeline.monolithic.{depth,stencil,multisample,sampler}.*` (1/2)
  17918, 1 expected; `glsl.{loops,discard,functions}.*` (1/2) 509;
  `graphicsfuzz.*` (1/5) 152, 2 expected. Per package, the groups closest
  to its change ran on its own build (draw.* also with `forcereloc`,
  identical results). Error state clear after every group and run; no GPU
  hang or segfault logged (dmesg counts 10 and 26 unchanged, all older).
  Baseline unchanged.
* CTS for S on its build, no unexpected result: `api.smoke` 8;
  `wsi.xcb.*` 49 Pass, 3980 Skip; `wsi.xlib.swapchain.*` 26;
  `api.image_clearing.*` (1/4) 3303; `api.copy_and_blit.*` (1/8) 4207.
  For D on the final build: `api.smoke` 8; `wsi.xcb.swapchain.render.*`
  7; `binding_model.*` (1/2) 6951, 61 expected;
  `binding_model.descriptor_{update,copy}.*` 189; `api.descriptor*` 11;
  `texture.*` 4769, 260 expected; `pipeline.monolithic.sampler.*` (1/2)
  8552; `pipeline.monolithic.multisample.*` 73, 4 expected;
  `glsl.texture_functions.*` 2335, 4 expected; `renderpasses.*` (1/4)
  5775, 1 expected; `image.*` (1/3) 4499, 63 expected;
  `api.copy_and_blit.*` (1/4) 8499; `dynamic_state.*` 64; `draw.*` 948;
  `graphicsfuzz.*` (1/5) 152, 2 expected; `multiview.*` (1/3) 79, 53
  expected. Error state clear after every group; dmesg GPU HANG count 10
  throughout (all older). g4bench: `run-bindcache.sh` all 16 cases same,
  `run-toggle.sh` 16 classes same (also on llvmpipe), `run-perf.sh`
  images identical to the S build and to `nobindcache`.
* S on screen: screenshots of vkcube at odd sizes and during moves,
  resizes, occlusion and full-screen changes show no tiling or pitch
  error; `tiling_probe` passes.
* Not run: a full sweep; the two-thread record-and-free and the
  heap-near-full hand tests of the BO cache; `INTEL_DEBUG=bat` on a split
  command buffer; a VT switch with a tiled swapchain.
* Deployed as current: g4vk-10953065dd2c (main at `g4vk: invalidate the
  texture cache after STATE_BASE_ADDRESS`), vkcube 300 frames, error
  state clear.

### Dirty tracking of application draws

Verified on the X200s (build g4vk-6fd3c4d69776, then 8c37136a0d81 with
the checkdirty fix below); results at the end of this section. The
recording entry points compare and set
(`vkCmdBindVertexBuffers`, `vkCmdBindIndexBuffer`, graphics
`vkCmdBindDescriptorSets` by set, set serial and dynamic offsets,
`vkCmdPushConstants`, the shader bind of pipelines and shader objects,
occlusion queries crossing 0/1, rendering begin/end), and the runtime's
dynamic state dirty bitset is consumed per draw. A draw with nothing dirty
emits the draw parameters, their vertex buffer and 3DPRIMITIVE only;
otherwise only the groups the changed inputs reach run, and a group that
comes out different adds its readers. The draw state cache stays
underneath every group that runs. The input-to-group map is the tables
`dirty_rules` and `dyn_rules` in `genX_draw_state.c`, which the code runs. Switches: `G4VK_DEBUG=nodirty`
(every group of every draw, as before); `G4VK_DEBUG=checkdirty` (always
in buildtype=debug) rebuilds the whole state after every draw that
skipped a group and aborts with the name of the first group that differs.
Counters `dirty_fast`, `dirty_partial`.

* Host record time, noop drm-shim, g4bench `draws 1000`, 300 frames,
  median of five, ms per 1000 draws (before / after / `nodirty`): `same`
  0.303 / 0.020 / 0.361; `pc` 0.337 / 0.049 / 0.395; `ubo` 0.338 / 0.200 /
  0.393; `vb` 0.321 / 0.039 / 0.395; `pipe` 0.548 / 0.515 / 0.603; `tex`
  0.433 / 0.296 / 0.458; `all` 0.613 / 0.585 / 0.657; `rebind` 0.338 /
  0.027 / 0.393; `texsame` 0.319 / 0.019 / 0.375. `nodirty` costs about
  55 ns per draw more than the build before (the persistent draw context
  and the group bookkeeping); it is a debug switch.
* callgrind, instructions per draw: `same` about 410 in `vkCmdDraw`
  (emit_draw_body 174 self, 3DPRIMITIVE packing 46); `pc` about 1250
  (CURBE upload, CONSTANT_BUFFER with its relocation, 60 in
  `g4vk_cmd_buffer_reloc`).
* g4val quick tier (285 workloads, 101648 draws) with the new mode N
  (`nodirty`): CLEAN, A/B EQUAL 279 DATA 6, A/N EQUAL 280 DATA 5 (DATA:
  object contents the shim never wrote, the command streams agree). The
  same tier with `checkdirty` in mode A: CLEAN, no abort. simtest PASS.
  checkdirty over every g4bench draws variant (2 and 16 sets) and toggle
  class: no abort. New toggle classes `redund`, `stencilmask`, `pcpart`;
  `run-toggle.sh` also compares with `nodirty`.
* Left conservative: `emit_framebuffer` still invalidates the draw state
  cache. Every application draw after a rendering change already runs every
  group (rendering begin/end mark everything dirty), so narrowing it would
  only save compares in a draw that runs every group anyway, and it would
  touch the ordering that b56a248 and b973a8d rely on. Hot/cold code
  layout (the B regression of 0.2 ms per 1000 draws on the Core 2), per-draw
  3DPRIMITIVE and vertex-buffer work, and relocation bookkeeping under
  NO_RELOC were not changed: no host measurement isolates a gain, and the
  layout effect can only be measured on the X200s.
* A missed dirty bit shows as a draw that uses the state of an earlier
  draw: a cell of a toggle image that equals its neighbour, an image that
  differs from the `nodirty` run, a dEQP failure that passes with
  `G4VK_DEBUG=nodirty`, or a checkdirty abort naming the group.
* checkdirty fix (found on hardware): perfvfy `threads 4 150` with
  checkdirty aborted with "VS_STATE differs" while the same run without
  it passed. The check compared the address dwords of a kept unit state
  with those packed again, and another thread's submission had given a
  shared kernel BO its first placement in between, so the presumed offset
  in the dword differed. The kept copy is right: its relocation records
  the address the dword holds, so that execbuf is submitted without
  NO_RELOC and the kernel rewrites it. checkdirty now compares address
  dwords relative to the presumed offset each was packed with
  (`packed_equal_placed`; the draw state cache's own compare is
  unchanged). g4bench toggle class `placed` reproduces it on the host in
  one thread: a separate command buffer with the same pipeline is
  submitted between two draws that change nothing (g4val quick tier with
  `--debug-a checkdirty`: abort before, CLEAN after).
* X200s, against `driver/ci/g4vk-gm45-fails.txt` (fraction 1 unless
  given), no unexpected result, build 6fd3c4d69776: `draw.*` 948 Pass;
  `dynamic_state.*` 64; `api.command_buffers.*` 51; `query_pool.*` 400;
  `multiview.*` 214, 128 expected; `wsi.xcb.*` 49, 3980 Skip;
  `renderpasses.*` 23301, 8 expected; `binding_model.*` 14085, 124
  expected; `texture.*` (1/4) 1252, 48 expected; `image.*` (1/4) 3281, 37
  expected; `glsl.*` (1/4) 3950, 44 expected; `synchronization.*` (1/4)
  489; `pipeline.*` (1/4) 14367, 13 expected. With
  `G4VK_DEBUG=checkdirty` (checked to reach deqp-vk through
  hw-group.sh) on 8c37136a0d81, every group above at 1/8: no abort, no
  unexpected result (`draw.*` 125, `dynamic_state.*` 4,
  `api.command_buffers.*` 7, `query_pool.*` 53, `multiview.*` 23 and 16
  expected, `wsi.xcb.*` 6, `renderpasses.*` 2919 and 1, `binding_model.*`
  1663 and 11, `texture.*` 623 and 21, `image.*` 1635 and 19, `glsl.*`
  1981 and 18, `synchronization.*` 234, `pipeline.*` 7223 and 7;
  multiview draws are not checked). Error state clear after every
  group; dmesg GPU HANG count 10 throughout (all older). Baseline
  unchanged.
* g4bench on the X200s: `run-toggle.sh` 37 classes same (with caches,
  `nodirty`, caches off), `run-bindcache.sh` 16 cases same; every `draws`
  variant of `run-perf.sh` with `G4B_SETS` 2 and 16, `draws 4096` all/pc
  with 4 and 16 sets, `draws 10`, `fill` flat/tex/tex4: 28 images
  identical with the defaults, `nodirty`, `nodirty` with every cache off,
  and `checkdirty`; `uboedge 8` PASS in each. checkdirty over every
  toggle class and bindcache case: no abort. perfvfy ksweep 400, threads
  4 x 150, multidev, heapfull, pingpong, wsi 512 frames with X GetImage,
  views: 0 failed, also with checkdirty after the fix (before it: the
  threads abort above). All of this again on 8c37136a0d81 with the new
  class `placed`: 38 toggle classes, 16 bindcache cases, the same 28
  images in each mode, perfvfy every mode with and without checkdirty: no
  difference, no abort, 0 failed. vkcube (IMMEDIATE, MAILBOX) and vkmark
  (cube, texture, phong; IMMEDIATE, MAILBOX) screenshots correct.
* Deployed as current: g4vk-8c37136a0d81 (the driver of `g4vk:
  checkdirty compares addresses relative to their presumed offset`);
  158a1d148871 and 10953065dd2c kept on the laptop for A/B.
* Performance against 158a1d148871 (the code of the D row) in the same
  session, five runs interleaved, counters off, median ms per frame (new /
  old): `draws 1000` same 0.444 / 2.495, pc 1.324 / 3.673, ubo 2.071 /
  3.404, vb 0.843 / 3.024, pipe 7.654 / 8.067, tex 5.080 / 6.197, texsame
  0.465 / 2.618, all 9.404 / 9.729, rebind 0.530 / 2.840, one 0.341 /
  0.339; `draws 10 same` 0.214 / 0.235; `draws 4096` same 1.166 / 9.739,
  pc 4.953 / 13.826, all 37.51 / 38.15, all with 16 sets 46.07 / 46.94.
  vkcube IMMEDIATE 1280x800 138.4 / 138.5 fps (median of three); vkmark
  IMMEDIATE 260 / 261, MAILBOX 507 / 507 (median of three). Counters
  (`G4VK_PERF=2`): `same` 104895 of 105000 draws `dirty_fast`, 24.5 batch
  bytes per draw (3DPRIMITIVE only); `pc` one CURBE and CONSTANT_BUFFER
  per draw; `ubo` one BINDING_TABLE_POINTERS per draw, every unit state
  skipped; `tex` WM_STATE and PIPELINED_POINTERS per draw.
* crocus on the same machine the same day (gldraws, median of three, ms;
  distro 23.2.1 / the deployed build's crocus): same 0.456 / 0.498,
  uniform per draw 1.859 / 1.728, texture per draw 2.278 / 2.801, one draw
  of 1000 triangles 0.276 / 0.295, 10 draws 0.183 / 0.184. g4vk is now
  equal or ahead on `same` and ahead on push constants per draw; crocus
  is ahead on texture per draw (by 2.3 to 2.8 ms), on 10 draws (0.03 ms)
  and on `one` (0.05 to 0.07 ms).
* Where the time goes now (perf record and perf stat on the X200s): `same`
  is GPU-bound (wait 0.255 ms, as for `one` 0.254: the geometry, not the
  3DPRIMITIVE count); record 0.16 us per draw, about 55 % draw path, 20 %
  3DPRIMITIVE. `ubo` spends about two thirds of 1.5 us per draw packing
  and comparing unit states that are all skipped: a moved binding table
  adds G_UNITS, but only BINDING_TABLE_POINTERS reads its offset. `tex`
  moves WM_STATE's sampler pointer every draw (one sampler table per
  binding-cache entry, although both sets hold the same sampler), so
  WM_STATE and PIPELINED_POINTERS follow every draw and the GPU reloads
  the units (wait 2.34 ms against 0.49 for `ubo`, about 1.8 us per draw),
  with 9 relocations per draw. `pipe` and `all`: 12 % of the CPU in the
  runtime's `vk_dynamic_graphics_state_copy` at the pipeline bind, 195
  and 290 L1 instruction-cache misses per draw (`same` 5, `ubo` 7), about
  1.0 instructions per cycle. Not changed here; the ranked list of next
  items is in the hw-int5 report (`artifacts/SESSION-STATE.md`).

### Second perf round: textured draws and pipeline binds

Verified on the X200s (build g4vk-d0cf8009b408, then 8fbc90a9face with
the fast-path fix below); results at the end of this section. Aimed at
the cases where crocus was still ahead after the dirty tracking (hw-int5:
`ubo`, `tex`).

* Binding changes no longer rerun the unit states when only binding-table
  offsets move: the unit-state group (VS/GS/CLIP/SF/WM/CC state) is added
  to a draw whose binding group ran only when a binding-table entry count
  or a sampler array offset moved. Binding-table offsets are read only by
  3DSTATE_BINDING_TABLE_POINTERS, in the pointer group, which runs with
  every binding change. The command stream is the same as before (those
  unit states were packed equal and not emitted).
* Sampler arrays are shared by contents: before an application draw
  writes a SAMPLER_STATE array and its border colours (a binding-cache
  miss), it looks for an array written earlier in the same binding-cache
  epoch (ended by a state BO switch, a segment split, the render context,
  STATE_BASE_ADDRESS and framebuffer emission) whose
  packed dwords, Border Color Pointer aside, and border colours are equal,
  and uses its offset instead (4 entries, LRU). Two descriptor sets that
  differ only in their textures then give WM_STATE and VS_STATE the same
  Sampler State Pointer, so a texture change no longer reloads the unit
  states and PIPELINED_POINTERS (hw-int5: `tex` GPU wait 2.34 ms against
  0.49 for `ubo`). An array is never rewritten at an offset (state BOs only
  grow), and a new state BO starts a new epoch with its own copies.
  Internal draws and `G4VK_DEBUG=nobindcache` do not share.
  `G4VK_DEBUG=nosamplershare` turns it off (counter `samp_shared`); with
  checkdirty, every shared array is read back from the state BO and
  compared with the samplers in force (abort on a difference). g4bench
  toggle classes `sampswap`, `sampborder` (border colour alone differing),
  `sampcount`, `sampimm`, `sampsep` and the group `samplers`;
  `run-toggle.sh` also compares with `nosamplershare`.
* Graphics pipeline binds copy less dynamic state. The runtime's copy of
  a pipeline's static state compares every field the pipeline sets
  (`vk_dynamic_graphics_state_copy`, about 12 % of the CPU time of `pipe`
  and `all` on the X200s). The driver keeps the last two pipeline states
  applied with the dirty bits seen since each: a bind of a pipeline whose
  state is in force (no bit of what it sets changed) does nothing, and a
  bind seen before from the same pipeline in force applies a copy of the
  new pipeline's state whose set mask holds only the bits that changed
  then (4 transitions, LRU), which gives what the full copy gives. To see
  a change after a bind whose bit was already set, a bind moves the dirty
  bits aside and the draw path merges them back before reading them
  (`g4vk_cmd_dyn_fold`). Unknown bits keep their meaning: the draw path
  still sees every bit the full copy would have set. `G4VK_DEBUG=nodynskip`
  turns it off (counters `dyn_full`, `dyn_delta`, `dyn_skip`); with
  checkdirty every skipped or narrowed bind is compared with the runtime's
  full copy into a shadow of the state before it (abort on a difference).
  g4bench toggle class `pipedyn` (a static compare mask restored by a bind
  after a dynamic one changed it, without a draw in between);
  `run-toggle.sh` compares with `nosamplershare,nodynskip`.
* Per-frame fixed cost (`draws 10` 0.214 against crocus 0.183 ms, `one`
  0.341 against 0.276): experiment switches only, defaults unchanged.
  A frame of g4bench records four flushes before its first triangle and
  after its last: the render pass's barrier (MI_FLUSH), the render
  context's MI_FLUSH, the framebuffer's MI_FLUSH, and the barrier at the
  end of the pass; the kernel (v6.8 `gen3_emit_breadcrumb`,
  `ring_request_alloc`) flushes after and invalidates before every batch.
  `G4VK_DEBUG=xflushdedup` (an MI_FLUSH right after one with at least its
  invalidation), `xfbflush` (the framebuffer's MI_FLUSH right after the
  render context), `xsplitflush` (the barrier at a segment split),
  `xtailflush` (a barrier that ends the command buffer), `xsbatexinv`
  (STATE_BASE_ADDRESS's texture cache invalidate right after the render
  context's). Each is to be measured by exclusion on the X200s and
  checked with the groups listed below before any becomes the default;
  the render context and STATE_BASE_ADDRESS stay once per execbuf (no
  hardware contexts on Gen4).
* Host record time, noop drm-shim, g4bench `draws 1000`, 300 frames,
  median of five, ns per draw (main d81b24c / this round /
  `nosamplershare,nodynskip`): `same` 20 / 20 / 20; `pc` 50 / 50 / 50;
  `ubo` 215 / 108 / 108; `vb` 39 / 40 / 40; `pipe` 550 / 470 / 530; `tex`
  300 / 134 / 326; `texsame` 20 / 20 / 20; `all` 630 / 569 / 620;
  `rebind` 28 / 29 / 29. A build with the first two changes only gave
  `ubo` 130 and `tex` 159 (the unit-state narrowing alone was not built;
  `ubo` has no sampler, so its gain is that change's). Sampler sharing
  alone is worth 326 to 134 on `tex` (WM_STATE emitted 4 times in 30
  frames instead of 30030, relocations 106 instead of 270990: on the
  X200s the unit reloads behind the GPU wait go away); the pipeline-bind
  change `pipe` 530 to 470 and `all` 620 to 569 (594 of 600 binds
  narrowed, the rest full or skipped).
* Host checks on the final tree (g4vk-479f31a44138): zero warnings;
  simtest PASS; g4val quick tier CLEAN (A/B EQUAL 280 DATA 6, A/N EQUAL
  281 DATA 5, as before: mode B has no binding cache and so no sampler
  sharing, and the differential compares what each draw's state resolves
  to, so a shared array at another offset compares equal); the quick tier
  with checkdirty in mode A CLEAN (no abort; every shared sampler array
  read back, every skipped or narrowed pipeline bind compared with the
  full copy); checkdirty over every g4bench draws variant (2 and 16 sets)
  and toggle class, the new ones included: no abort, no refusal. The quick
  tier with all five `x*` switches in mode A: no rule finding above WARN,
  A/N EQUAL 277 DATA 9 (contents of objects the shim never wrote), O-15
  (an execbuf without its own MI_FLUSH after its last draw, ruled not
  required on Gen4) 12616 against 10854 without them: `xtailflush` takes
  effect. On the host the switches show as one MI_FLUSH less per frame
  with `xfbflush` and 1.6 KB less batch per 100 frames with `xsbatexinv`.
  One earlier quick-tier run (before the pipeline-bind change) lost
  `image.sample_cubemap.write_face_0` to SIGKILL in all four modes,
  including B; it passed in every later run (host memory, not reproduced).
* Hardware to run (integrator): g4bench `run-perf.sh`, `run-toggle.sh`
  (now with the `noshare` mode and the sampler classes and `pipedyn`) and
  `run-bindcache.sh` with image compare; perfvfy all modes including
  ksweep; `draws 1000` same/pc/ubo/vb/pipe/tex/texsame/all/rebind/one and
  `draws 10` against crocus; each `x*` switch alone on `draws 10 same`,
  `one`, vkcube and vkmark (by exclusion), then with checkdirty; dEQP
  `texture.*`, `binding_model.*`, `pipeline.*sampler*`, a `pipeline.*`
  fraction, `dynamic_state.*`, `draw.*`, a `glsl.*` fraction, also with
  `G4VK_DEBUG=checkdirty`; vkcube and vkmark. A regression from sampler
  sharing shows as a cell of a sampler toggle image or a textured dEQP
  case that takes another draw's filter, LOD range or border colour and
  passes with `nosamplershare`, or a checkdirty abort "a shared sampler
  array"; from the pipeline-bind change as a draw with an earlier
  pipeline's static state (blend, cull, stencil masks, viewport count)
  that passes with `nodynskip`, or the checkdirty abort "pipeline bind
  leaves other dynamic state"; from the unit-state narrowing as a stale
  binding-table entry count (a texture or UBO read as null) that passes
  with `nodirty`; from an `x*` switch as stale render-cache or texture
  data at a frame or segment boundary, or a GPU hang.
* Fast-path fix (found on the X200s): the pipeline-bind change made the
  draws that change nothing slower in record time, `draws 1000 same`
  0.443 to 0.466 ms per frame and 483 to 533 user instructions per draw
  (perf stat; IPC unchanged), likewise `texsame`, `rebind` and `draws
  4096 same` (1.164 to 1.247): `g4vk_cmd_dyn_fold` wrote the touched,
  dirty and pending words on every draw, and `prepare_app_draw` was no
  longer inlined into the draw entry points. The fold now returns the
  union of the dirty words and writes nothing when no dirty and no
  pending bit is set; `prepare_app_draw` is an always-inlined early-out
  with the rest in a function of its own. After it: 481 instructions per
  draw, `same` 0.447, `draws 4096 same` 1.171 (8c37136a0d81: 0.441,
  1.171).
* X200s, against `driver/ci/g4vk-gm45-fails.txt` (fraction 1 unless
  given), no unexpected result, build 8fbc90a9face: `dynamic_state.*`
  64 Pass; `api.command_buffers.*` 51; `draw.*` 948; `wsi.xcb.*` 49, 3980
  Skip; `texture.*` 4769, 260 expected; `binding_model.*` 14085, 124
  expected; `pipeline.*sampler*` 17045; `renderpasses.*` (1/2) 11422, 6
  expected; `glsl.*` (1/4) 3950, 44 expected; `image.*` (1/4) 3281, 37
  expected; `pipeline.*` (1/4) 14367, 13 expected. With
  `G4VK_DEBUG=checkdirty`, every group at 1/8: no abort, no unexpected
  result (`dynamic_state.*` 4, `api.command_buffers.*` 7, `draw.*` 125,
  `wsi.xcb.*` 6, `texture.*` 623 and 21 expected, `binding_model.*` 1663
  and 11, `renderpasses.*` 2919 and 1, `glsl.*` 1981 and 18, `image.*`
  1635 and 19, `pipeline.*` 7223 and 7). Error state
  clear after every group; dmesg GPU HANG count 10 throughout (all
  older). Baseline unchanged.
* g4bench on the X200s, on d0cf8009b408 and again on 8fbc90a9face:
  `run-toggle.sh` 45 classes same in all four modes (caches, `nodirty`,
  `nostatecache,noprogcache`, `nosamplershare,nodynskip`), the sampler
  classes and `pipedyn` included; `run-bindcache.sh` 16 cases same;
  every `draws` variant of `run-perf.sh` with `G4B_SETS` 2 and 16,
  `draws 4096` all/pc/tex with 4 and 16 sets, `draws 10` same/tex, `fill`
  flat/tex/tex4: 31 images identical with the defaults, `nodirty`,
  `nosamplershare,nodynskip`, every cache and both new switches off, and
  `checkdirty`, and identical between the two builds; `uboedge 8` PASS in
  each. checkdirty over every draws variant, toggle class and bindcache
  case: no abort (`samp_shared` and `dyn_delta` nonzero, so the
  read-backs and shadow compares ran). perfvfy ksweep 400 (two seeds),
  threads 4 x 150, multidev, heapfull, pingpong, wsi 64 frames with X
  GetImage, views: 0 failed, with and without checkdirty. vkcube
  (IMMEDIATE, MAILBOX) and vkmark cube, texture and phong (IMMEDIATE,
  MAILBOX) screenshots correct.
* Deployed as current: g4vk-8fbc90a9face (the driver of `g4vk: unchanged
  draws skip the dynamic-state fold and its call`); 8c37136a0d81 and
  d0cf8009b408 kept on the laptop for A/B.
* Performance in the same session, counters off, median of five runs
  interleaved, ms per frame (8fbc90a9face / 8c37136a0d81, after the CTS):
  `draws 1000` same 0.445 / 0.447, pc 1.302 / 1.290, ubo 1.222 / 2.064,
  vb 0.841 / 0.830, pipe 6.845 / 7.779, tex 1.464 / 4.999, texsame 0.464
  / 0.465, all 8.746 / 9.465, rebind 0.530 / 0.528, one 0.347 / 0.344;
  `draws 10 same` 0.215 / 0.213; `draws 4096` same 1.169 / 1.177, pc
  4.749 / 4.706, tex 5.296 / 22.951, all 35.08 / 37.49, all with 16 sets
  45.06 / 46.29. `tex` GPU wait 0.49 ms (was 2.33): WM_STATE 70 times in
  35 frames instead of per draw, `samp_shared` once per frame. vkcube
  IMMEDIATE 1280x800 138.6 / 138.6 fps; vkmark IMMEDIATE 261 / 261,
  MAILBOX 507 / 507 (d0cf8009b408, five each; the fix does not reach
  them).
* crocus on the same machine the same day (gldraws, median of five, ms;
  distro 23.2.1 / the deployed build's crocus): same 0.456 / 0.498,
  uniform per draw 1.906 / 1.772, texture per draw 2.286 / 2.786, one
  draw of 1000 triangles 0.276 / 0.296, 10 draws 0.177 / 0.192. g4vk is
  ahead on `same` (0.445), push constants per draw (1.302), uniform
  buffers per draw (1.222) and textures per draw (1.464, before this
  round 5.00); crocus is ahead on `one` (by 0.05 to 0.07 ms) and on 10
  draws (by 0.02 to 0.04 ms). One draw of N small triangles: g4vk 1.34 ms
  (N = 10000) and 10.74 (100000), crocus 1.02 / 8.22 and 1.13 / 9.11:
  the GPU takes about 29 % longer per triangle (the geometry, not the
  command stream).
* Per-frame experiment switches, each alone and all five together, five
  runs interleaved, ms per frame (base / xflushdedup / xfbflush /
  xsplitflush / xtailflush / xsbatexinv / all): `draws 10 same` 0.217 /
  0.216 / 0.215 / 0.215 / 0.215 / 0.216 / 0.214 (GPU wait 0.144 in each,
  0.142 with all); `one` 0.346 / 0.341 / 0.342 / 0.342 / 0.342 / 0.348 /
  0.341; `draws 1000 same` 0.466 / 0.464 / 0.464 / 0.459 / 0.462 / 0.463
  / 0.461; vkcube 1280x800 138.2 to 138.9 fps and vkmark IMMEDIATE 260 to
  261 in every mode. `xfbflush` removes one of four MI_FLUSH per frame;
  no switch gains beyond the run-to-run spread, so none became the
  default and the correctness runs under them were not owed. The
  per-frame GPU time of a small frame is not in the flush count.
* Where the time goes now (perf record and stat on d0cf8009b408; the
  L1i counts on a build with the fold early-out only): `tex`
  and `ubo` spend 22 to 25 % of the CPU in `emit_bindings_cached` and
  7 to 10 % in memcmp (the binding-cache key compare); `pipe` and `all`
  have a GPU wait of 2.25 and 2.40 ms (unit-state reload after each
  pipeline switch), and on the CPU relocations 5 to 9 %, `emit_units` 8 to
  9 %, `pack_commit` 5 to 6 % and the runtime's dynamic-state copy still
  about 6 % (the narrowed copy); L1 instruction-cache misses per draw
  151 / 249 (`pipe` / `all`, 211 / 295 before this round), `same` 5.5.
  `draws 10` and `one`: half of the CPU in the kernel's execbuf path,
  the rest per-frame setup. The ranked list of next items is in the
  hw-int6 report (`artifacts/SESSION-STATE.md`).

### Geometry round: URB partition and varying linking

Verified on the X200s (hw-int7, build g4vk-e4ad3d0fc82d; results at the
end of this section). Aimed at the per-triangle gap to crocus on the
hardware (`draws 10000 one` 1.338 against 1.02-1.13 ms, `draws 100000
one` 10.74 against 8.22-9.11 ms). Same simple draw on the no-op shim
(g4vk `draws one`, crocus `gldraws draws one`, INTEL_DEBUG dumps):

| setting | g4vk before | crocus | g4vk now | source |
|---|---|---|---|---|
| URB VS/GS/CLIP/SF/CS entries | 64/8/10/8/4 | 64/8/10/8/4 | 64/0/10/64/4 | PRM G45 Vol 2 s.2.7.6-2.7.7, GS_STATE p.132, SF_STATE p.228 |
| SF threads | 8 | 8 | 24 | SF_STATE p.228, MIN2(24, entries) as crocus |
| URB re-layout | every draw | grows or constrained | as crocus | crocus_calculate_urb_fence; PRM s.2.7.6 |
| VUE slots | 5 (unread `vuv`) | 4 | 4 | GL linker; varying linking |
| vertex fetch | pos + uv | pos | pos | follows the VS inputs left |
| SF setup | 2 pairs, 1/w | 1 pair, flat | 1 pair, flat | elk_compile_sf.c flat path |
| FS | 18 instr, smooth + POS.w | 6 instr, flat | 6 instr, flat | elk_nir_lower_fs_inputs |
| VS | 16 instr, 2 UBO pulls | 16 instr, CURBE | 15 instr, 2 UBO pulls | left: UBO push (below) |
| VS/CLIP/WM threads, clip mode, guardband, vertex cache | as crocus | | unchanged | genX_draw.c unit states |

* URB (`compute_urb_layout`): GS 0 entries (the GS unit is always
  disabled; the PRM sets the fence of a stage without allocation to the
  preceding one and ignores GS entries when it is off), VS 64 (else 32),
  CLIP 10, CS 4, and the SF gets every row left up to 64 entries, at least
  8, else VS 32, else the minimum layout (VS 16, CLIP 5, SF 1, CS 1). A
  layout with fewer than 64 VS or 24 SF entries is constrained. A layout
  that is not constrained is kept while the next draw's entry sizes fit
  (crocus's hysteresis); the previous layout is the application draw
  context's and checkdirty passes the one in force. Partitions for a CURBE
  of 2 rows (generic varyings: VUE rows, SF rows; crocus / now):
  1: 1, 2; 64/8/10/8/4 / 64/0/10/64/4. 2-3: 2, 4; 64/8/10/8/4 /
  64/0/10/57/4. 4-5: 2, 6; same / 64/0/10/38/4. 6: 3, 8; same /
  64/0/10/19/4 (constrained). 8: 3, 10; same / 64/0/10/15/4
  (constrained). 10: 4, 12; 32/8/10/8/4 / 32/0/10/17/4. 12: 4, 14;
  32/8/10/8/4 / 32/0/10/14/4. 14: 5, 16; 16/4/5/1/1 / 32/0/10/10/4.
  `G4VK_DEBUG=nourbopt` gives the previous table. The validator's U-04
  and C-02/C-03 accept the new partitions unchanged.
* Varying linking (`g4vk_nir_lower.c` "Varying linking"): the VS variant
  of a draw leaves out generic outputs the draw's FS does not read (key
  `drop_outputs`; built-ins never), and the FS reads flat the inputs
  whose VS output is uniform across the draw (key `flat_inputs`; NIR
  divergence analysis per VS, none if the VS returns early or reads
  writable memory). A pipeline with both stages compiles the linked VS
  variant at creation. Both keys follow from `state.vs` and `state.fs`
  (G4VK_DIRTY_SHADERS, in the program signature). `G4VK_DEBUG=novarylink`
  turns both off, `novaryflat` the flat reads only.
* Shim results (VUE slots, VS / FS instructions; default against
  novarylink): `geom ubo` 4, 15 / 6 against 5, 16 / 18; `geom pc` 4,
  10 / 6 against 4, 10 / 18; `geom var8x1` 4, 12 / 17 against 11, 20 /
  17; `geom var8x8` 11, 20 / 60 both. GPU time is not measurable on the
  host.
* g4bench: `geom N ubo|pc|var8x1|var8x8|list|indexed|offscreen` and the
  toggle program class `fslink` (one VS, FSs reading different
  varyings), in `run-toggle.sh`. simtest corpus case
  `shaders/varying-link`.
* Host checks (g4vk-787930ac7efb, g4vk-11773c8aa68b with a comment
  change only): zero warnings in vulkan_gen4; simtest PASS (910 results,
  the two new ones of `varying-link` included); g4val quick tier CLEAN in
  modes A/B/E/N (A/B EQUAL 280 DATA 6, A/N EQUAL 281 DATA 5, the same
  workloads and counts as before the round: object contents only); the
  quick tier with checkdirty in mode A CLEAN (no abort: the hysteresis is
  reproduced by the rebuild); the quick tier in mode A with
  `nourbopt,novarylink,checkdirty` CLEAN; every `geom` case under
  default, `nourbopt`, `novarylink` and `novaryflat` and toggle `fslink`
  and `progs` (with checkdirty) on the no-op shim without a refusal or
  abort.
* Left: the UBO push. g4vk's `draws one` VS still reads its UBO with two
  OWord block reads per vertex pair (about 1590 estimated cycles against
  152 for crocus's CURBE uniforms; `geom pc` without the UBO: 92), the
  largest remaining difference in that VS. Pushing small UBO ranges into
  CURBE (crocus's ubo_ranges) is the next item (done host-side: "UBO range push" below).
* Hardware to run (integrator): g4bench `geom 10000` and `geom 100000`
  every case, default against `nourbopt`, `novarylink`, `novaryflat` and
  `nourbopt,novarylink`, and `draws 10000 one` / `draws 100000 one`
  against crocus; `run-toggle.sh` with image compare (fslink, progs) and
  each image again with `novarylink`; perfvfy all modes; dEQP `draw.*`, a
  `glsl.*` fraction including all of `glsl.linkage*`, a `pipeline.*`
  fraction, `clipping.*`, `rasterization.*`, a `texture.*` fraction, a
  `renderpass.*` fraction, `multiview.*`, also with checkdirty; vkcube
  and vkmark; `/sys/class/drm/card0/error` and dmesg after each.
  Regression signatures: a varying that reads 0 or another varying's
  value (dropped or misplaced slot) that passes with `novarylink`; a
  per-vertex value read as one colour per triangle (wrong flat) that
  passes with `novaryflat`; a hang or stall in geometry-heavy draws that
  passes with `nourbopt`. Within PRM limits: GS 0 with the GS disabled,
  SF entries 1..64 and threads 1..24, VS entries in {16, 32, 64}, CLIP
  10 with 2 threads, fence order. Resting only on crocus precedent: the
  hysteresis (keeping a larger layout), SF threads = MIN2(24, SF entries)
  (the PRM does not tie threads to entries explicitly), and a CS fence at
  the end of the URB. The list above ran on the X200s (below); SF 64
  entries with 24 threads ran without a hang.

#### Verification on the X200s (hw-int7, 2026-11-26)

Build g4vk-e4ad3d0fc82d (main 97c783b), zero warnings in vulkan_gen4,
simtest PASS, g4val quick tier CLEAN (A/B EQUAL 280 DATA 6, A/N EQUAL 281
DATA 5). Deployed as current; 8fbc90a9face kept for A/B. dmesg GPU HANG
count 10 (all older) and the error state clear after every step.

* First contact, one process per step: vkcube; `geom 1000`, `10000` and
  `100000` with every case (pc, ubo, var8x1, var8x8, list, indexed,
  offscreen): all rc 0, no hang. No bisection or fallback setting was
  needed; the defaults stay as committed.
* g4bench: `run-toggle.sh` 46 classes (fslink included) same in all four
  modes, and again with `novarylink` (46 images identical to the
  default); against 8fbc90a9face's images only `toggle progs` differs,
  because that class now contains fslink (the new g4bench's `progs` on
  both builds: identical). `run-bindcache.sh` 16 same. The 31 draws
  images of the second perf round plus 14 `geom` images (1000 and 100000
  triangles, every case): identical with the defaults, with
  `nourbopt,novarylink` and with `novaryflat`, and the 31 identical to
  8fbc90a9face; `uboedge 8` PASS in each. checkdirty over the 45 images,
  every toggle class and every bindcache case: identical images, no
  message, no abort. perfvfy ksweep 400 (two seeds), threads 4 x 150,
  multidev, heapfull, pingpong, wsi 64 with X GetImage, views,
  depthfilter: 0 failed, with and without checkdirty. vkcube (IMMEDIATE,
  MAILBOX) and vkmark cube, texture and phong (IMMEDIATE, MAILBOX)
  screenshots correct.
* dEQP-VK against the baseline, 0 unexpected: `draw.*` 948 Pass;
  `glsl.linkage.*` 69; `clipping.*` 56; `rasterization.*` 124;
  `multiview.*` 214 and 128 expected; `glsl.*` (1/8) 1981 and 18;
  `texture.*` (1/8) 623 and 21; `renderpasses.*` (1/8) 2919 and 1;
  `pipeline.*` (1/16) 3625 and 4. Baseline unchanged.
* `geom 100000`, ms per frame, median of five interleaved (default /
  `nourbopt` / `novarylink` / `novaryflat` / 8fbc90a9face): pc 7.12 /
  10.07 / 7.12 / 7.12 / 8.42; ubo 7.13 / 10.14 / 8.61 / 7.13 / 10.74;
  var8x1 7.12 / 8.37 / 11.98 / 7.12 / 13.12; var8x8 13.12 / 21.17 /
  13.13 / 13.12 / 21.17; list 7.13 / 10.39 / 8.61 / 7.13 / 10.73;
  indexed 5.30 / 10.12 / 6.78 / 5.30 / 10.44; offscreen 4.91 / 4.91 /
  5.14 / 4.91 / 5.13. The URB partition gives 3.0 ms (pc) to 8.0 ms
  (var8x8) per 100000 triangles; removing unread outputs 1.5 ms for one
  unread vec2 (ubo, list) and 4.9 ms for seven unread vec4 (var8x1); the
  flat reads give nothing measurable (small triangles: the FS is not the
  limit). `nourbopt` alone is slower than 8fbc90a9face on pc (10.07
  against 8.42): with the old partition the shorter VUE does not help and
  the 24-thread SF is what pays; offscreen (no setup) is unchanged by the
  URB.
* Against 8fbc90a9face and crocus the same day (g4vk new / old, median
  of five interleaved; crocus gldraws distro 23.2.1 / the deployed
  build's crocus, median of five):

  | benchmark, ms per frame | g4vk new | g4vk old | crocus sys | crocus x200 | ahead |
  |---|---|---|---|---|---|
  | `draws 1000 same` | 0.423 | 0.445 | 0.456 | 0.498 | g4vk |
  | `draws 1000 one` | 0.306 | 0.342 | 0.279 | 0.296 | crocus (0.01-0.03) |
  | `draws 10 same` | 0.213 | 0.215 | 0.176 | 0.183 | crocus (0.03-0.04) |
  | `draws 10000 one` | 0.982 | 1.342 | 1.022 | 1.122 | g4vk |
  | `draws 100000 one` | 7.124 | 10.740 | 8.217 | 9.113 | g4vk (13-22 %) |
  | `draws 1000 ubo` (GL: uniform per draw, hw-int6) | 1.271 | 1.225 | 1.906 | 1.772 | g4vk |
  | `draws 1000 tex` | 1.504 | 1.474 | 2.274 | 2.785 | g4vk |

  `ubo` and `tex` record 0.06 / 0.03 ms more per 1000 draws than on
  8fbc90a9face with the same instruction count (perf stat: instructions
  +0.5 %, cycles +9 % on `ubo`, L1i misses +4 %): code or data layout,
  not added work; g4vk
  stays ahead of crocus there. vkcube IMMEDIATE 1280x800 138.8 / 138.7
  fps.
* Small frame by exclusion (existing switches only): `draws 0` (the
  load-op clear only) 0.213 ms with a GPU wait of 0.142, the same as
  `draws 10` (0.215 / 0.142); recording once (`G4B_RESUBMIT=1`) removes
  the CPU record time only. A clear-only frame (`fill W H 0 flat`) waits
  0.037 ms at 16x16, 0.044 at 64x64, 0.140 at 256x256 and 0.385 at
  512x512: about 1.6 ns per pixel, so of the 0.142 ms about 0.10 is the
  256x256 clear and at most 0.04 the render-context prologue, submission
  and completion. The small-frame gap to crocus is the clear (BLT or fast
  clears), not the prologue.
* vkmark against glmark2-es2 on crocus (distro), on-screen 800x600, fps
  (vkmark IMMEDIATE on e4ad3d0fc82d / 8fbc90a9face, but the second
  column also ran e4ad3d0fc82d: the script reset LD_LIBRARY_PATH inside
  the vkmark call, found in hw-int8; glmark2-es2 with
  `vblank_mode=0`; the scene pairs of `artifacts/perf/baseline/REPORT.md`;
  first-milestone g4vk value in brackets):

  | vkmark scene | g4vk new | g4vk old | glmark2-es2 scene | crocus | ahead |
  |---|---|---|---|---|---|
  | vertex | 285 | 285 | build | 321 | crocus 13 % (209) |
  | texture | 314 | 317 | texture linear | 323 | crocus 3 % (226) |
  | shading gouraud | 220 | 220 | same | 265 | crocus 20 % (170) |
  | shading blinn-phong | 206 | 207 | same | 233 | crocus 13 % (163) |
  | shading phong | 169 | 168 | same | 196 | crocus 16 % (138) |
  | shading cel | 163 | 163 | same | 189 | crocus 16 % (135) |
  | effect2d edge | 200 | 200 | same | 171 | g4vk 17 % (202) |
  | effect2d blur | 91 | 91 | same | 95 | crocus 4 % (91) |
  | score | 261 | 261 | | | (197) |

  MAILBOX (render rate, frames dropped): score 508 / 508, vertex 466,
  texture 570, gouraud 308, blinn-phong 280, phong 211, cel 201, edge
  267, blur 98, desktop 354, cube 1283, clear 1553. The geometry round
  does not move vkmark: its meshes are small next to `geom 100000`, and
  the scenes are bound by present and fragment work. In frame time the
  gaps are 0.4 ms (vertex), 0.8 ms (gouraud) and 0.6 to 0.8 ms (other
  shading scenes) per frame.
* Build settings (experiment, not deployed): the same sources
  (e4ad3d0fc82d) as `release` (`-O3 -DNDEBUG`, assertions off) and
  `release` with LTO (`-flto`, `allow-broken-lto`; the driver library's
  LTO link fits the 4 GiB container cap with 2 LTO jobs), driver library
  only (`build-mesa.sh --driver-only`), against the deployed
  `debugoptimized` (`-O2 -g`, assertions on). 70 images (run-perf, geom,
  every toggle class) identical across the three. Median of five
  interleaved, ms per frame (debugoptimized / release / release+LTO):
  `draws 1000` same 0.427 / 0.391 / 0.384, pc 1.276 / 1.235 / 1.222, ubo
  1.263 / 1.209 / 1.213, tex 1.510 / 1.453 / 1.459, pipe 7.705 / 7.208 /
  6.795, all 8.997 / 8.579 / 8.434, one 0.307 / 0.301 / 0.299; `draws 10
  same` 0.214 / 0.210 / 0.208; `draws 4096 all` 36.29 / 34.45 / 34.35.
  GPU wait identical; the gain is user-space recording only (same: record
  0.166 / 0.131 / 0.125). perf stat per draw (user instructions, user
  cycles, kernel cycles, L1i misses): same 795 / 667 / 647, 527 / 440 /
  424, 267 / 272 / 272, 2.8 / 2.3 / 2.2; ubo 2268 / 2052 / 2036, 1483 /
  1357 / 1337, 294 / 293 / 294, 3.2 / 2.4 / 2.4; pipe 9006 / 7893 / 7722,
  8649 / 7903 / 7194, 390 / 397 / 372, 193 / 174 / 149. vkmark IMMEDIATE
  261 in all three (no scene differs by more than 2 fps). The release
  build has two `-Wmaybe-uninitialized` warnings in vulkan_gen4 at -O3
  (`g4vk_cmd_buffer.c` cmd_buffer_add_batch_bo `batch`,
  g4vk_cmd_buffer_state_reserve `state`, through batch_bo_create).

### UBO range push (perf-ubopush; verified on the X200s, hw-int8)

What changed: the VS and FS variants of application draws read the
constant-offset UBO ranges they load from CURBE instead of pulling them
(elk `ubo_ranges`, the Gen4 paths crocus uses), when the buffer bound
there is pushable; every other UBO read stays a pull.
`G4VK_DEBUG=noubopush` (bit 31) restores the pull-only driver.

* Ranges: `g4vk_nir_ubo_push_candidates` (g4vk_nir_lower.c), elk's
  analysis without its slot rule: 32-byte chunks of each `G4VK_BIND_UBO`
  surface read by 32-bit loads at constant offsets (a block also read
  otherwise is left out; storage buffers never), contiguous chunks ranked
  by 2 x loads - length, at most four, within 16 registers for the VS and
  8 for the FS (each FS thread receives them in its payload). The CURBE
  budget (FS + clip planes + VS, 32 units) is unchanged and so is the
  refusal above it in `compute_layouts`: 16 + 8 registers are 12 units,
  and elk shrinks ranges to its own limits (VS 32 registers with the
  uniforms, FS 16 before Gen6).
* Variant key: `ubo_push` mask in `g4vk_vs_key` / `g4vk_fs_key`, one bit
  per candidate whose bound buffer is pushable; the descriptor words of the
  program signature carry both masks, and a shader with candidates counts
  as reading descriptors (G4VK_DIRTY_DESC runs G_PROG). The full-mask VS
  variant is precompiled with the pipeline.
* Pushable (`g4vk_buffer_ubo_pushable`, g4vk_memory.c): the buffer has
  UNIFORM_BUFFER usage and none of TRANSFER_DST, STORAGE_BUFFER,
  STORAGE_TEXEL_BUFFER; its memory is not exportable; no image and no
  buffer with such a usage is bound over its bytes (each memory keeps the
  device-writable ranges bound to it, sticky; an image bind marks its
  offset to the end of the memory). A writable bind that overlaps a
  pushed buffer moves the memory's and the device's alias generation.
* Copy: at record time the CURBE allocation holds a tag of the source
  (magic, BO, offset, sizes) in each pushed range, so that the draw state
  cache shares an allocation only between draws pushing the same bytes,
  and one `struct g4vk_ubo_push` per new allocation. At submit, the copies
  of a segment run in `g4vk_queue_submit` after that segment's host
  operations and right before its execbuf; a split forgets the CURBE
  cache, so a segment's allocations are its own.
* Bounds: the copy takes [start, min(start + length, `align(R, 16)`)) of
  the bound range (dynamic offset applied) and zeroes the rest: the reach
  of the pull paths in "Buffer reads at the end of a range".

Why the copy holds what the draw would read (Vulkan 1.1):

1. No device command writes the pushed bytes unless the copy waited for
   it. Device writes to buffer memory are vkCmdUpdateBuffer, FillBuffer,
   CopyBuffer, CopyImageToBuffer, CopyQueryPoolResults (all require
   TRANSFER_DST on the destination buffer), shader stores (storage buffer
   or storage texel buffer usage; the VS and FS cannot store:
   vertexPipelineStoresAndAtomics and fragmentStoresAndAtomics are not
   claimed), and image writes (clears, copies, attachments), which reach
   buffer bytes only through an image bound over the same memory. A
   pushable buffer has none of those usages and no such alias. An alias
   bound after a draw was recorded either (a) precedes later recording:
   every draw checks the device generation while programs in force push
   and then chooses again with G4VK_DIRTY_DESC (the buffer is pulled from
   there on), or (b) is seen by the copy: a moved memory generation with an
   overlap makes it GEM_WAIT the memory's BO first, which waits for every
   earlier execbuf that references it (the render ring runs in order; the
   CPU compute jobs of earlier segments and submissions ran on the
   submitting thread before). Commands recorded before the alias existed
   cannot write through it.
2. Every host write ordered before the draw is visible at the copy, and
   none ordered after it can be. Host writes are ordered before device
   reads only by vkQueueSubmit (writes before the call) and by vkSetEvent
   waited for with vkCmdWaitEvents and HOST in the source stage mask
   (Vulkan 1.1 has no host-signalled semaphores; g4vk has binary syncobjs
   only). The copy runs inside vkQueueSubmit; a vkCmdWaitEvents outside a
   render pass is a CPU job at a segment split, and the copies of the
   segment after it run after that job; inside a render pass HOST is not
   allowed in the source mask. A host write to the bytes while the command
   buffer is pending and not so ordered is a data race with the draw's read
   (undefined).
3. Resubmission. A command buffer without SIMULTANEOUS_USE is not pending
   when submitted again (valid usage); with it, the copies first wait for
   its previous execution (GEM_WAIT on the first batch BO of its last
   segment). Secondary command buffers are replayed through the primary's
   entry points and record their copies into the primary.

Dirty tracking (table in genX_draw.c): descriptor binds, buffer rebinds
and dynamic offsets are G4VK_DIRTY_DESC, which now also runs G_CURBE when
the programs in force push; the alias generation is a new input checked
by every draw while a push is in force. checkdirty compares the CURBE
tags, so a skipped G_CURBE whose source moved aborts.

Fallback and costs: a buffer that is not pushable gets the pull variant.
The copy reads the source through its write-combined map, once per CURBE
allocation and submission: many draws with a different UBO each cost CPU
time per submit that the pulls did not (counters `ubo_pushes`,
`ubo_push_bytes`, `ubo_push_waits`, `ubo_push_ns` with G4VK_PERF).

Host evidence (2026-11-27, private build dir, every test in the same
container invocation as its build, the staged driver hash checked against
the worktree):

* Build: zero warnings in vulkan_gen4 (g4vk-702b175ba75f).
* Shader counts (`INTEL_DEBUG=vs,fs`, no-op shim, `g4bench geom 64 phong`:
  the vkmark phong pair reconstructed from the capture's NIR; without the
  push it compiles to exactly the vkmark VS, 51 / 15):

  | | noubopush (as before) | UBO push | crocus (vkmark capture) |
  |---|---|---|---|
  | VS | 51 instructions, 15 sends, estimate 9312 cycles | 33 instructions, 3 sends, 392 cycles | 33, 3 sends, 388 |
  | FS SIMD16 | 100 instructions, 9 sends, 1520 cycles | 97 instructions, 8 sends, 1520 cycles | 88, 8 sends, 1516 |

  `geom ubo` (b.vert) VS: 16 instructions / 4 sends to 12-13 / 2.
* simtest: PASS, 910 results (872 tests, the VS cases among them); the
  corpus reads push constants, not UBOs, so the push path itself is not
  exercised by it.
* g4bench UBO classes (no-op shim): uboupd, ubocopy, ubomap, ubodyn,
  ubocomp, ubolate, ubosec and ubos, default / noubopush / checkdirty,
  two frames: no refusal, no abort; `ubos` with G4B_RESUBMIT=1 and 2
  (SIMULTANEOUS_USE) likewise; `geom phong` with checkdirty clean.
  Counters: ubomap, ubodyn and ubosec push every draw (1792 copies of 32
  bytes, about 5 us in all), uboupd, ubocopy and ubocomp none (the pull
  variant), ubolate pushes the first half of each row and every one of
  those copies waits once (the alias bound after them).
* Images: lavapipe runs the classes as the reference (every cell drawn in
  its expected colour). The shim executes nothing, so the g4vk draw
  captures were replayed in g4sim: the 56 pushed draws of `toggle ubos`
  and the `geom phong` draw give the lavapipe colour at each draw's
  centroid (57 of 57); g4sim does not model the UBO pulls (data port and
  sampler messages), so the pulled draws and every noubopush draw are not
  replayable and are not compared on the host.
* Host CPU per draw (no-op shim, `draws 1000`, 50 frames, three runs,
  noubopush / push): same 0.02 / 0.02 us, pc 0.06-0.07 / 0.08, ubo 0.12 /
  0.18, one and `geom 1000 ubo|phong` 0.01 / 0.01 per triangle. `ubo`
  (two sets alternating) now allocates a CURBE per draw and copies it at
  submit; `pc` adds one copy record per draw.
* g4val quick tier (with the new `toggle-ubos`, `toggle-ubolate`,
  `toggle-ubosec` workloads): modes A, B, E, N CLEAN (0 findings above
  WARN, A/B and A/N: DATA 5 / 4, EQUAL 283 / 284, 0 DIFF, no crash). One
  workload, glsl-2, is UNSTABLE (A against a second A run, not counted):
  its UBO bytes differ between runs (uninitialised bytes holding host
  pointers; the pull surfaces differ the same way, DATA, under
  noubopush), and pushed, those bytes are now part of the CURBE the
  differential compares. checkdirty in modes A and E: CLEAN.
* Differential against noubopush (A with `G4VK_DEBUG=noubopush`, B the
  default driver with the caches off): EQUAL 210, DIFF 73, 0 STRUCTURE, no
  crash; every DIFF is in a workload whose shaders read UBOs at constant
  offsets, and the differing components are exactly the kernels, the
  CURBE, VS_STATE / WM_STATE / CLIP_STATE (CURBE read lengths) and
  URB_FENCE / CS_URB_STATE (the CURBE size): the same draws, events and
  packets otherwise.
* dEQP-VK under the no-op shim (deqp-runner, stderr of every process
  kept): `ubo.*` 13240 cases (2141 Fail, 11099 Skip: the shim executes
  nothing, the hardware baseline is 2141 Pass); `binding_model.*dynamic*`,
  `robustness.*`, `api.buffer*`, `api.copy_and_blit.*buffer*`,
  `memory.*mapping*` 128233 cases (3899 Pass, 2215 Fail, 122119 Skip);
  `glsl.*` every 20th, 1352 cases. No crash, no timeout, no draw refusal,
  no assertion.

Left open by the host evidence, and settled on hardware below: that the
GPU reads the copied CURBE as the simulator does (the FS payload with pushed
registers, the VS CURBE read length with ranges), the timing gain, the CPU
cost of the copies on the Core 2 (many draws with a UBO each), and the
pulled draws of the ordering classes (not replayable in g4sim).

#### Verification on the X200s (hw-int8, 2026-11-27)

Build g4vk-3e4586bfe77d (main af67a30), zero warnings in vulkan_gen4,
simtest PASS, g4val quick tier CLEAN (A/B DATA 5 EQUAL 283, A/N DATA 4
EQUAL 284; glsl-2 UNSTABLE as above). Deployed as current; e4ad3d0fc82d
(the build before the push) kept for A/B. dmesg GPU HANG count 0 (new boot)
and the error state clear after every step; about 65 minutes of laptop time.

* First contact, one process per step: vkcube; `geom 1000 ubo|phong`,
  `draws 1000 ubo|one` and the eight UBO toggle classes, each with and
  without `noubopush`: all rc 0, every image identical between the two.
  The counters show the push in use (`geom phong` 16 ubo_pushes;
  `ubolate` 768 pushes, each with one wait).
* Ordering classes: `run-toggle.sh`, 54 classes, same in all five modes
  (cache, nodirty, nocache, noshare, noubopush), uboupd, ubocopy, ubomap,
  ubodyn, ubocomp, ubolate, ubosec and ubos among them; the 46 older
  classes identical to e4ad3d0fc82d's images. The eight UBO classes
  rendered by lavapipe on the laptop: largest difference 1 (the 0.1 clear
  rounded the other way), no pixel off by more than 3. No image differs
  from `noubopush`: no defect of the push found.
* `run-bindcache.sh` 16 same, default and `noubopush` (32 images
  identical). Draws: 49 images (run-perf G4B_SETS 2 and 16, extra cases,
  `draws 4096 ubo`, every `geom` case incl. phong at 1000 and 100000)
  identical default / `noubopush`, the 45 older ones identical to
  e4ad3d0fc82d. `G4B_CHECK=1 g4bench uboedge 8` PASS (0 values read past
  the buffer object) with and without the push. checkdirty over the 49
  images, the 54 toggle classes and bindcache: identical images, no
  message. perfvfy (ksweep x2, threads, multidev, heapfull, pingpong, wsi
  64, views, depthfilter) default, checkdirty and `noubopush`: 0 failed.
  vkcube and vkmark cube / texture / phong (IMMEDIATE, MAILBOX)
  screenshots correct.
* dEQP-VK against a fresh copy of the baseline, 0 unexpected: `ubo.*`
  2141 Pass (11099 NotSupported); `robustness.*` 169; `binding_model.*`
  (1/4) 3437 and 32 expected; `api.buffer*` 1256;
  `api.copy_and_blit.*buffer*` 978; `memory.*mapping*` 2233; `draw.*`
  948; `multiview.*` 214 and 128 expected; `glsl.*` (1/4) 3950 and 44
  expected; `pipeline.*` (1/16) 3625 and 4 expected; `renderpasses.*`
  (1/16) 1448 (`renderpass.*` has no case in CTS 1.4.7.1). Baseline
  unchanged.
* Quake3e: timedemo bench1 interleaved push / `noubopush` / crocus: 640x480
  250.9 / 251.0 / 201.2 fps, 1440x900 windowed 69.6 / 69.8 / 55.9. Its
  shaders read no pushable UBO range (no ubo_pushes in the counters), so
  the push neither helps nor costs there; g4vk stays 25 % ahead. The
  fullscreen demo screenshot at 20 s matches hw-app1's in content.

Performance, median of five interleaved, ms per frame (push = the new
default, `noubopush`, e4ad3d0fc82d; crocus same day: distro 23.2.1 / the
deployed build's crocus, `gldraws`, `uni` = one uniform per draw):

| benchmark | push | noubopush | e4ad | crocus sys / x200 | ahead |
|---|---|---|---|---|---|
| `draws 1000 same` | 0.427 | 0.422 | 0.425 | 0.455 / 0.496 | g4vk |
| `draws 1000 one` | 0.305 | 0.307 | 0.306 | 0.276 / 0.297 | crocus (0.01-0.03) |
| `draws 10 same` | 0.216 | 0.216 | 0.215 | 0.178 / 0.183 | crocus (0.03-0.04) |
| `draws 1000 pc` | **1.747** | 1.280 | 1.276 | | push 37 % slower |
| `draws 1000 ubo` | **2.369** | 1.249 | 1.266 | `uni` 1.871 / 1.725 | crocus with push, g4vk without |
| `geom 10000 ubo` | 0.989 | 0.987 | 0.991 | | equal |
| `geom 10000 phong` | 2.256 | 2.368 | 2.367 | | push 5 % faster (GPU wait 2.098 / 2.215) |
| `geom 100000 ubo` | 7.125 | 7.127 | 7.122 | | equal (VS not the limit) |

`one` stays 0.01-0.03 behind crocus: its VS is not where that frame's
time goes (GPU wait 0.217 either way).

vkmark IMMEDIATE 800x600 against glmark2-es2 on crocus (distro, the same
hour, `vblank_mode=0`), fps:

| vkmark scene | push | noubopush | glmark2-es2 crocus | ahead now | hw-int7 g4vk / crocus |
|---|---|---|---|---|---|
| vertex | 322 | 284 | 319 (build) | g4vk 1 % | 285 / 321 |
| texture | 317 | 317 | 321 (texture linear) | crocus 1 % | 314 / 323 |
| shading gouraud | 268 | 220 | 264 | g4vk 2 % | 220 / 265 |
| shading blinn-phong | 231 | 207 | 233 | crocus 1 % | 206 / 233 |
| shading phong | 191 | 169 | 196 | crocus 3 % | 169 / 196 |
| shading cel | 184 | 163 | 188 | crocus 2 % | 163 / 189 |
| effect2d edge | 201 | 200 | 172 | g4vk 17 % | 200 / 171 |
| effect2d blur | 91 | 91 | 95 | crocus 4 % | 91 / 95 |
| score | 276 | 261 | | | 261 |

The push closes the vertex and shading gaps of hw-int7 (13-20 %) to
within 3 % either way; texture and blur are unchanged (no VS UBO). In
frame time the remaining gaps are 0.04 ms (texture), 0.04-0.14 ms
(shading) and 0.46 ms (blur). The `noubopush` column reproduces hw-int7's
e4ad3d0fc82d values exactly (hw-int7's "g4vk old" vkmark column and this
session's first e4ad3d0fc82d vkmark run both measured the deployed build:
the scripts reset LD_LIBRARY_PATH inside the vkmark call; vkcube and
g4bench A/B were not affected). Clear-only frames (`fill W H 0 flat`,
GPU wait) unchanged: 256x256 0.141, 512x512 0.383, 800x600 0.639 ms.

Regression for a ruling: draws that each get their own pushed CURBE.
Counters (`G4VK_PERF=1`, 55 frames of 1000 draws):

* `draws 1000 ubo` (two descriptor sets alternating, 6 vertices per
  draw): pulled, the CURBE does not change between draws (110 CURBE
  emits in 55000 draws); pushed, every draw allocates a new CURBE (55055
  emits, 10.6 MB of state instead of 57 KB) and records a copy. Per 1000
  draws: record +0.75 ms, submit +0.26 ms (55000 copies of 32 bytes take
  12.6 ms: 0.23 us each, a read through the write-combined map), GPU wait
  +0.11 ms (a CURBE reload per draw).
* `draws 1000 pc` (push constants change every draw, one UBO): the CURBE
  changes every draw in both modes; the push adds one copy per draw:
  record +0.16 ms, submit +0.41 ms (0.41 us per copy), GPU wait -0.05 ms.

Candidate rules, not implemented: (1) at submit, read each distinct source
range once per submission and copy it from there (removes most of the
submit cost of `pc` and `ubo`); (2) keep a few recent CURBE contents per
segment and reuse an equal one (removes the per-draw allocation and copy
of `ubo`'s alternating sets; the per-draw CURBE reload on the GPU stays);
(3) stop choosing push variants in a command buffer once its pushed CURBE
allocations exceed a share of its draws. (1) and (2) keep the vkmark and
`geom phong` gains; only (3) bounds the GPU-side reload as well. The push
stays the default: it gains in vkmark (+6 % score, vertex and shading
scenes +12-22 %) and costs only in these synthetic
per-draw-UBO cases; Quake3e is unaffected.

### UBO range push, second round (perf-ubopush2; verified on the X200s, hw-int10, with one correction)

The three candidate rules above, implemented, plus the push-constant case.
Goal: keep the vkmark gains and bring `draws 1000 ubo` and `pc` back to
the `noubopush` cost. `G4VK_DEBUG=noubopushadapt` (bit 36) restores the
always-push choice of the first round for A/B runs; `noubopush` stays.

1. Source reads (g4vk_queue.c `run_ubo_pushes`). The copies read the
   source through a second, read-only write-back mapping of the memory's BO
   (`I915_MMAP_OFFSET_WB`, `g4vk_bo_map_wb`) instead of the write-combined
   one. Coherency, from the kernel source (v6.8, `third_party/linux`):
   the WB fault path (`i915_gem_mman.c` `vm_fault_cpu`) maps the shmem
   pages without a domain change and without a wait; the application
   writes through its WC map, which bypasses the CPU caches, so a line of
   the WB map cached earlier (an earlier read, a speculative fill) can hold
   older bytes. The copies of a segment therefore first flush and invalidate
   the lines of each distinct (BO, offset, size) once (CLFLUSH, unprivileged;
   a range read after an alias wait is flushed after the wait), then one
   MFENCE (CLFLUSH is ordered only by MFENCE, which also drains this thread's
   WC buffers), then all copies, which read memory as it is at that point.
   The WB map is never written, so it holds no dirty line. `I915_GEM_PREAD`
   was not chosen: `i915_gem_pread_ioctl` waits for the object's write
   fences (`i915_gem_object_prepare_read`, `i915_gem_object_wait` without
   `I915_WAIT_ALL`), so a memory BO that also holds a render target or a
   storage buffer would stall the submit until the GPU is done with it. If
   the kernel refuses the WB map, the WC map is used as before. Counter
   `ubo_push_flushes`.
2. CURBE reuse (genX_draw.c `emit_curbe`). Besides the CURBE in force, the
   last four CURBEs written in the same epoch (one state BO and one segment:
   `g4vk_cmd_buffer_invalidate_gfx` bumps the epoch at every split, state
   BO switch and render context) are compared, and CONSTANT_BUFFER points
   at an equal one. Counter `curbe_mru_hits`. Only CURBEs with pushed
   ranges are kept and compared (hw-int10 correction: for CURBEs of plain
   parameters the four compares and the extra copy per new CURBE cost
   `draws 1000 pc` 0.17 ms per frame under `noubopush` on the X200s and
   saved nothing but state space).
3. Adaptive choice (genX_draw.c "Adaptive UBO push"). A draw of at least
   277 vertices x instances always pushes; indirect draws (counts unknown
   at record time) count as big, since each starts a segment of its own
   and writes its CURBE anyway. Small draws follow one mode per command
   buffer (kept across recordings) from three decayed estimates
   (x - x/8 + new), updated at every small draw with a descriptor change
   and after every 64 small-draw vertices without one: the push cost (when
   the bound sources' signature changed: 110 ns for a source among the last
   four, 1110 ns for a new one; the first source of a recording costs
   nothing, its CURBE is written in either variant), the pull cost (4 ns
   per small-draw vertex since the last update) and the switch cost (2200 ns per change between
   a big and a small draw, where pulling the small draws would switch
   variants); pull when push > 2 (pull + switch), push again when 2 push <
   pull + switch. Derivation of the constants: CURBE reload 0.11 ms GPU
   per 1000 draws (hw-int8, `draws 1000 ubo`); new CURBE and copy
   0.75 + 0.26 ms per 1000 draws before rules 1 and 2 (an upper bound,
   1000 ns); pull cost per vertex 4 ns from `geom 10000 phong` (30000
   vertices, 0.112 ms slower pulled), the lower of the two measurements
   (vkmark's phong model draw, 43044 vertices, gained 0.68 ms: 16 ns), so
   that a draw counts as big only where the push wins even at the cheapest
   pull; (1000 + 110) / 4 = 277. A variant switch reloads the unit states
   (hw-int6 `draws 1000 pipe`, about 2.2 us per switch). vkmark's model
   draws and every `geom` case are big; g4bench `draws` (3 vertices) and
   toggle cells (6) are small. Counters `ubo_adapt_push`, `ubo_adapt_pull`,
   `ubo_adapt_switches`, `ubo_adapt_flips`.
4. Push constants (`pc`). A draw that changes only push constants needs a
   new CURBE in both variants; the push added a copy per draw (removed by
   rule 1's dedup: one flush per segment, then cached reads) and a walk of
   the descriptors per draw in `fill_ubo_push`: the application draw
   context now keeps the sources it found, valid until G_PROG or G_BIND
   runs again (descriptor binds, dynamic offsets and a moved alias
   generation all reach G_BIND through G4VK_DIRTY_DESC). Copying the UBO
   part from the previous CURBE instead was not done: that would read the
   state BO through its WC map.

Ordering argument (the three items of "UBO range push" above) after these
changes:

* The copies still run in `g4vk_queue_submit` after the segment's host
  operations and right before its execbuf, in segment order; the source is
  read from memory after the flush and MFENCE inside that window, so item
  2 (host writes) holds as before.
* Reuse within a segment is by content: an equal CURBE has equal tags
  (BO, source offset, copy and range sizes), i.e. the same source bytes,
  copied once at this segment's submit; the flush dedup is per segment
  likewise. "Same tag implies same bytes at that point in queue order"
  needs that no write can be ordered between two draws of one segment:
  device writes cannot reach a pushable range (item 1; an alias bound
  later either makes the next draw choose again or makes the copy wait,
  and a waited copy is flushed after its wait, never served by the dedup);
  host writes are ordered before a device read only by vkQueueSubmit and by
  vkCmdWaitEvents with HOST in the source mask. vkCmdWaitEvents outside a
  render pass is always a CPU job at a segment split, whatever its stage
  mask (g4vk_cmd_buffer.c, `g4vk_CmdWaitEvents2` adds one job per event;
  `g4vk_cmd_buffer_add_cpu_job` splits, and the split bumps the epoch), so
  draws on either side of it are in different segments and share neither a
  CURBE nor a flushed range; inside a render pass HOST is not a valid
  source stage. Consecutive CPU jobs share a segment only when nothing was
  recorded between them, so no draw lies between them either.
* The adaptive choice only selects between the two variants that existed
  before (the `ubo_push` key mask), so the pull path and its bounds are
  those of `noubopush`.

Dirty tracking: the choice (`ubo_adapt.cur_pull`, read by `ubo_push_mask`
and so by the program signature's descriptor words) changes only in
`prepare_app_draw`, which then sets G4VK_DIRTY_UBO_CHOICE (G_PROG,
G_CURBE); a row in the table in genX_draw.c. While a draw pulls by this
choice its variant keys read no UBO descriptors, so a descriptor bind runs
G_PROG only when the texture keys read descriptors, as under `noubopush`. checkdirty rebuilds the
programs with the choice in force and the CURBE without the source cache,
and still compares the CURBE with the one in force before the MRU lookup.

Host evidence (no-op shim, container on the build host, 2026-11-27; build
g4vk-ce559c80d1c8; zero warnings in vulkan_gen4; simtest PASS). g4bench
record + submit ms per frame of 1000 draws, median over 5 runs of each
run's minimum (300 frames per run; other build containers were running,
so the per-run medians were bimodal and are not used):

| case | before (first round) | default | noubopushadapt | noubopush |
|---|---|---|---|---|
| draws same | 0.021 | 0.022 | 0.021 | 0.021 |
| draws pc | 0.071 | 0.076 | 0.075 | 0.068 |
| draws ubo | 0.174 | 0.111 | 0.169 | 0.105 |
| draws tex | 0.177 | 0.136 | 0.172 | 0.128 |
| draws all | 0.641 | 0.630 | 0.662 | 0.614 |
| mix 1000 | - | 0.151 | 0.256 | 0.144 |

("before": 38babba, whose `noubopush` column read 0.057 / 0.107 / 0.129
for pc / ubo / tex in the same run; `geom` cases are below the timer's
resolution on the shim.) Counters, `draws 1000 ubo` (55 frames): before
55055 CURBEs and 55000 copies; now 111 CURBEs, 1 copy, 54999 draws pulled,
1 variant switch; under `noubopushadapt` 165 CURBEs, 110 copies, 54890
MRU hits. `draws 1000 pc`: CURBE per draw in every mode (push constants),
one 32-byte copy per draw while pushing, no G_PROG per draw. `mix 1000`:
the big draws push, the small ones pull. Remaining gap: `pc` keeps about
8 ns per draw of copy bookkeeping (pushing stays right by the model: the
pull of a 3-vertex draw is estimated at 12 ns of GPU time, invisible on
the shim). Toggle runs (14 classes x default, noubopushadapt, noubopush,
checkdirty, noubopushadapt+checkdirty) and the bench cases under
checkdirty: no checkdirty finding, no abort (the shim renders nothing, so
the image compare is a hardware item). g4val `validate quick`: default and checkdirty
CLEAN (A/B DATA 5 EQUAL 283, A/N DATA 4 EQUAL 284, glsl-2 unstable as
before); `noubopushadapt` and `noubopush`: 0 rule findings above WARN, 0
crashes, 0 STRUCTURE; their A/B and A/N DIFFs are only the variant
components (CURBE, kernels, VS/WM/CLIP_STATE read lengths), since the
debug mode applies to run A only. Run on the X200s in hw-int10 (below).

#### Verification on the X200s (hw-int10, 2026-11-27)

Builds: g4vk-eaab11965050 (main 429763e: gap-misc + this round), then
g4vk-637f1328c18b (the correction of rule 2 above and the vb_repack mask
test, item 12); both 0 warnings in `vulkan_gen4`. g4bench ms per frame,
median of 5 interleaved runs of 100 frames (1000 for `draws 10`),
counters off, on g4vk-637f1328c18b:

| case | default | noubopushadapt | noubopush | hw-int8 first round push / noubopush | crocus (hw-int8 gldraws, sys / x200 build) |
|---|---|---|---|---|---|
| draws 1000 same | 0.438 | 0.438 | 0.431 | 0.427 / 0.422 | 0.455 / 0.496 |
| draws 1000 pc | 1.525 | 1.515 | 1.279 | 1.747 / 1.280 | - |
| draws 1000 ubo | 1.324 | 1.997 | 1.265 | 2.369 / 1.249 | 1.871 / 1.725 (uni) |
| draws 1000 one | 0.308 | 0.307 | 0.308 | 0.305 / 0.307 | 0.276 / 0.297 |
| draws 1000 tex | 1.622 | 2.155 | 1.539 | - | - |
| draws 10 same | 0.216 | 0.216 | 0.216 | 0.216 / 0.216 | 0.178 / 0.183 |
| geom 1000 phong | 0.451 | 0.452 | 0.477 | - | - |
| geom 10000 ubo | 0.988 | 0.987 | 0.990 | 0.989 / 0.987 | - |
| geom 10000 phong | 2.256 | 2.257 | 2.369 | 2.256 / 2.368 | - |
| mix 1000 | 1.806 | 2.461 | 1.730 | - | - |

Against crocus: `ubo` is now ahead of crocus (1.32 against 1.73-1.87;
the first round was behind at 2.37); `same` is level (0.438 against
0.455-0.496); `one` (0.308 against 0.276-0.297) and `draws 10 same`
(0.216 against 0.178-0.183) stay behind, unchanged by this round. Rule 3
brings `ubo` to within 0.06 ms of `noubopush` (from +1.12) and `tex`,
`mix` within 0.08; the big draws keep the push gain (`geom 10000 phong`
-0.11 ms, `geom 1000 phong` -0.03). `pc` stays 0.25 ms behind
`noubopush`: open item 21. Counters (`G4VK_PERF`, 55 frames): `draws
1000 ubo` default 111 CURBEs, 1 push, 54999 draws pulled, 1 switch, 1
flip; `noubopushadapt` 165 CURBEs, 110 copies, 54890 MRU hits; `pc`
55055 CURBEs and 55000 copies (default and noubopushadapt); `mix 1000`
default 2255 draws pushed, 52855 pulled, 219 switches, 2090 MRU hits.
The images of all ten cases are equal in the three modes.

The correction (rule 2): on g4vk-eaab11965050 the same runs gave `draws
1000 pc` 1.542 / 1.533 / 1.461 and `same` 0.462 / 0.449 / 0.448, against
1.286 (noubopush) and 0.425 on the hw-int9 build with the same g4bench
binary; perf record located it in the MRU compares and copies for CURBEs
without pushed ranges and in the vb_repack attribute walk (commit message
of the fix). After the fix `pc` noubopush 1.274 and `same` 0.431 (hw-int9
build in the same session 1.282 and 0.428).

vkmark (IMMEDIATE, one run each, fps) default / noubopush: vertex 320 /
283, texture 318 / 315, gouraud 266 / 220, blinn-phong 231 / 207, phong
192 / 169, cel 184 / 163, edge 202 / 201, blur 92 / 91; score 276 / 261.
The gains of the first round are kept (hw-int8: 322, 317, 268, 231, 191,
184, 201, 91; score 276).

Correctness (both builds; the write-back source map was checked first):
`run-toggle.sh` (54 classes, each with its nodirty, nocache, noshare and
noubopush modes) with the caller in default, `noubopushadapt` and
`checkdirty`: 54/54 same in each, the cache images of the three runs
equal to each other, to the run's `noubopush` images and to hw-int9's (54
images, 0 differ), 0 checkdirty messages. No image differs between default
and `noubopush` anywhere, so the WB map read the bytes the application
wrote through its WC map right before submit in every case measured
(`ubomap`, `ubolate`, `uboupd` classes included). `run-bindcache.sh`
16/16 in default, `noubopushadapt` and `noubopush`, 32 images equal across
the modes. `uboedge` PASS in default, `noubopushadapt`, `noubopush` and
`checkdirty`. perfvfy (ksweep x2, threads, multidev, heapfull, pingpong,
wsi, views, depthfilter, vbstride) x (default, checkdirty,
noubopushadapt, noubopush): 40/40 exit 0, 0 failed (g4vk-eaab11965050;
ksweep and vbstride again on g4vk-637f1328c18b). GPU HANG count unchanged
and error state clear after every step.

Quake3e timedemo (g4vk-637f1328c18b, fps) default / noubopush: 640x480
windowed 250.2, 250.8, 250.4 / 251.3, 250.5, 250.7; 1440x900 windowed
69.9, 69.8 / 69.9, 69.7 (hw-int8: 250.9 / 251.0 and 69.6 / 69.8); no
driver message.

CTS (g4vk-637f1328c18b, fresh baseline copy, deqp-runner exit 0 for each
group, 0 unexpected results): `ubo.*` 1/2 1059 Pass / 5501 Skip;
`robustness.*` 1/2 80 Pass / 49222 Skip; `binding_model.*` 1/8 1663
Pass + 11 ExpectedFail (`descriptorset_random.sets4.*frag*`, baseline) /
17086 Skip; `pipeline.monolithic.push_constant.*` 25 Pass + 1
ExpectedFail (`graphics_pipeline.overwrite`, baseline) / 39 Skip. GPU HANG
count unchanged, error state clear.
### gap-rest round: release 1.0 gaps (verified on the X200s, hw-int9, with one correction)

Verified on the X200s on 2026-11-27 (hw-int9; merged tree
g4vk-7a2785a5ba71, final build g4vk-bb9d7ca5a13c with the correction
below), CTS 1.4.7.1 against a fresh copy of the baseline, one process at
a time under the lockup watchdog, error state and GPU HANG count after
every step: no GPU hang, no error state, no unexpected failure.

* Expected fixes: `multiview.*` 310 Pass + 96 UnexpectedImprovement (all
  96 `queries` / `non_precise_queries*` baseline entries) + 32
  ExpectedFail (`multisample*.no_queries`, W-J), 400 Skip;
  `pipeline.monolithic.timestamp.*` 222 Pass, 56 Skip (none ran
  before); `query_pool.*` 402 Pass, 18874 Skip; `glsl.derivate.*` 1086
  Pass + 66 UnexpectedImprovement (all 66 `msaa4` baseline entries), 522
  Skip; `renderpasses.*input_attachment*` 2 Pass + 2 ExpectedFail (W-H),
  93 Skip; `pipeline.monolithic.multisample.*` at 1/4 21 Pass + 1
  ExpectedFail (W-H), 2608 Skip. The 162 entries are removed from the
  baseline (763 remain). Every waiver entry that the groups reached
  failed as expected (35, all ExpectedFail) and none passed.
* Timestamps by hand (`artifacts/hw-int9/ts.c`): timestamps of separate
  submissions 10, 100 and 500 ms apart differ by 0.980, 0.998 and 0.998
  times the CPU interval (`timestampPeriod` 0.25), and 32 writes in one
  command buffer (TOP/BOTTOM alternating) are monotonic over 18.9 us.
* URB limit: `clipping.*` 56 Pass / 252 Skip and
  `pipeline.monolithic.max_varyings.*` 1 Pass / 5 Skip as in hw-int7, but
  no CTS case reaches a VUE above 5 units. g4bench `geom vue6` (16 vec4
  outputs, 8 clip distances, 21 slots) and `vue6line` (22 slots) aborted
  on the GRF Register Count assertion (12 and 13 for a 3-bit field): the
  limit is back at 5 units, and a draw whose CLIP/SF kernel exceeds 128
  GRFs is refused, which `geom vue5` (15 outputs, 8 clip distances, 5
  units, CLIP 190 GRFs) showed to be needed also before this round. See
  open item 20.
* Regression guard (g4vk-7a2785a5ba71): run-toggle.sh 54/54 and
  run-bindcache.sh 16/16 identical across the modes, the toggle cache
  images equal to hw-int8's; perfvfy 9 modes x (default, checkdirty,
  noubopush) 0 failed; g4bench geom 1000 images equal to hw-int8's;
  `draw.*` 948 Pass; `glsl.*` 1/8 1981 Pass + 9 ExpectedFail (+ 9 msaa4
  derivate improvements); `pipeline.*` 1/16 3640 Pass + 4 ExpectedFail;
  `texture.*` 1/8 623 Pass + 21 ExpectedFail. vkcube and vkmark pictures
  correct, vkmark fps as hw-int8 (phong IMMEDIATE 192, was 193).
* Quake3e heavy configuration with 4x (`r_fbo 1`, bloom, HDR, 16x
  anisotropy, 640x480): timedemo 30.8 / 30.8 fps, the build before the
  round (g4vk-3e4586bfe77d) 30.8 / 30.9, crocus 76.0 / 76.1 (1x). The
  oa_dm1 view looks the same before and after (edge energy of floor and
  walls within the view-to-view noise): Quake3e's texture coordinates are
  smooth operands, so the doubling path, unchanged, applies, and the LOD
  is chosen at the logical pixel as crocus chooses it per pixel. g4vk's
  picture is softer than crocus's (edge energy about 25 % lower) because
  of the 2x2 box resolve of the supersampled image, not the LOD.
* `api.get_device_proc_addr.non_enabled` passes with
  `X200_BUNDLED_LOADER=1` and fails with the distribution loader: W-Q
  confirmed.
* Host checks of the final tree: zero warnings in vulkan_gen4; simtest
  PASS (g4vk-7a2785a5ba71, and g4vk-f43809f463a5 with the limit back at
  5); g4val quick CLEAN (g4vk-8d769d81231c; glsl-2 UNSTABLE as before).

Before hw-int9 every item below was host-verified only; the text is kept
as written then, with (b) corrected.

* Derivatives at the logical pixel (`g4vk_nir_msaa.c`). Vulkan 1.1
  s.15.5 and s.15.6.2 define dFdx/dFdy over the 2x2 neighbourhood of
  fragments, i.e. logical pixels, also under sample shading (s.24.4: each
  invocation still belongs to a pixel's quad), and s.15.6.2 lets coarse
  derivatives be the fine ones. Under the 4x emulation the physical 2x2
  subspan is the four samples of one logical pixel, so a physical
  derivative times two is right only for values linear across the pixel.
  The pass classifies every derivative operand: smooth (non-flat inputs
  through `fadd`/`fmul`/`ffma`/`fdiv`/transcendentals and the like) keeps
  the doubling; constant gives 0; rough (`gl_FragCoord` without sample
  shading, `gl_SampleID`/`SamplePosition`/`SampleMaskIn`, texture results,
  `floor`/comparisons/integer arithmetic and other non-whitelisted ALU)
  is re-evaluated at the neighbouring logical pixel: the operand's
  expression is cloned with inputs replaced by `v + dir * dPdx_physical *
  2`, `gl_FragCoord.xy` by `+ dir`, sample values unchanged, and the
  derivative is `(shifted - v) * dir`, where `dir` is +1 for the left
  (top) logical pixel of a quad and -1 for the right (bottom) one (from
  the payload's pixel corner). Implicit-LOD lookups with a rough
  coordinate become `textureGrad` with those gradients (bias as a gradient
  scale of 2^bias); elk's Gen4 `sample_d` is SIMD8-only and cannot take
  shadow/array/cube/min-LOD forms, which `nir_lower_tex` lowers to an
  explicit LOD. Phis, memory loads and nested derivatives are not
  classified (the doubling stays); the clone budget is 8192 instructions
  per shader. simtest cases `shaders/deriv-msaa4-{pixel-const,mixed,
  smooth,sample-shading}` (SIMD16 and SIMD8, against lavapipe at 4
  samples; the replay averages the 2x2 samples of the physical surface),
  and `g4sim_vkrun` takes `samples: 4`. Expected on hardware: the 66
  `glsl.derivate.*.msaa4.*` baseline entries pass.
* Timestamps (`g4vk_query.c`, `genX_cmd_buffer.c`). PIPE_CONTROL with
  post-sync Write Timestamp (G45 PRM Vol 2 s.2.8.3.1: written when the
  preceding primitives are completely rendered; preceded by MI_FLUSH
  unless the stage is TOP_OF_PIPE) into the query slot, then the
  availability word. The G4X TIMESTAMP register counts in bits 63:20 at
  4 GHz (one count per 0.25 ns; PRM Vol 1a 8.16.11; i915
  `g4x_read_clock_frequency`): results are `raw >> 20`,
  `timestampValidBits` 44, `timestampPeriod` 0.25,
  `timestampComputeAndGraphics` true (compute jobs run on the CPU between
  GPU segments, which are ordered with the timestamp writes). Multiview:
  the first view's query gets the timestamp, the others 0, available
  (s.17.5). Expected on hardware: the 96 `multiview.*queries*` entries
  pass; `pipeline.monolithic.timestamp.*` (278 cases) runs instead of
  being skipped. Hang risk: low (PIPE_CONTROL timestamp is crocus's
  path on Gen4).
* Multiview 4x standard sample locations (32 entries) and the VS/FS store
  tests (350 entries): waivers W-J and W-H1..W-H7 in
  `driver/ci/g4vk-gm45-waivers.txt`. The rotated grid is impossible: the
  standard 4-sample positions are on a 4x4 sub-grid of the pixel, which
  needs 4x4 supersampling (16 physical pixels per logical pixel, 2048
  for 4-sample images, below the required `maxImageDimension2D` 4096),
  and `standardSampleLocations` is a limit, not a requirement. Storage
  writes from the VS/FS through the CPU are infeasible: the FS runs on
  the EU, and per-fragment stores would need the whole draw rasterised
  and shaded on the CPU in primitive order, merged with the
  GPU-rendered pixels of the same pass (depth, blending, attachments);
  elk has no Gen4 write message for typed surfaces, and the read-only
  sampler path cannot write. `vertexPipelineStoresAndAtomics` and
  `fragmentStoresAndAtomics` stay false (optional in Vulkan 1.1).
* Compile-time timeouts (7 `graphicsfuzz` entries): profiled, not fixed.
  Under the no-op shim on the host each of the seven runs longer than
  100 s, so on the X200s, about eight times slower, it would take 15 min
  or more. gdb stack samples at 15, 40 and 75 s of `spv-copy-object` and
  `cov-global-loop-counter-accumulate-integer-condition-large-array-elements`
  all fall in elk's FS register allocator, rebuilding the interference
  graph for spilling (`elk_fs_reg_alloc::build_interference_graph` ->
  `setup_live_interference`, an all-pairs scan over the VGRFs). The
  shaders are very large after unrolling (about 21k instructions for
  `spv-copy-object`, measured at M6). The likely cause, inferred from
  elk's Gen4 path and not measured, is that elk turns dynamically
  indexed local arrays into if-else trees and force-unrolls the loops
  that index them. Batched spilling (elk `spilling_rate` 11, anv's
  default) was tried and did not bring either case under 100 s, so it is
  not kept. Routes, all elk changes: scratch for indirect temporaries in
  the FS instead of if-else trees (elk only does that for small arrays),
  an interval-based interference build, or a size cap that compiles SIMD8
  only. Baseline entries unchanged.
* Timeline semaphores: tried and withdrawn (crash under the shim with
  compute work in deferred submit mode); see the "Object" table.
  Enabled in the gap-rest2 round (a shim artifact).
* Hidden gaps:
  * (a) More than 16 (sampler, class) pairs in one stage: still refused
    (lifted in the gap-rest2 round).
    Lookups without a sampler (`texelFetch`, `textureSize`) take one
    internal SAMPLER_STATE, which the PRM does not need (Vol 4 s.4.8.1.1:
    Sampler Index is ignored for `ld` and `resinfo`); reusing entry 0
    instead would free that slot, but the key-driven texture passes look
    up sampler state by `sampler_index` and would apply an application
    sampler's state to the fetch, so it is not done without hardware
    runs. More than 16 distinct states would need the message header's
    Sampler State Pointer (an elk patch for the FS and vec4 generators).
    Valid usage reaches it only with 16 samplers plus a fetch, or one
    sampler used for cube, 1D and other lookups beyond 16 pairs.
  * (b) URB and CURBE bound: the CURBE part is unreachable within the
    claimed limits. Per stage at most 32 push-constant dwords
    (`maxPushConstantsSize` 128), 4 for the view index and one buffer
    size per surface slot (64 slots): 100 dwords, 13 registers, 7 units
    for the FS and the VS; the CLIP kernel reads 6 + 8 user planes
    (`maxClipDistances` 8) + 1 halved: 5 units. 19 of 32. The VUE limit
    was reachable: 16 generic outputs plus `gl_ClipDistance` (2 slots)
    plus the edge flag of polygon modes LINE/POINT and the 3-slot Gen4
    header are 22 slots, 6 URB units, and the VS/CLIP maximum was 5
    (i965's table); the VS_STATE/CLIP_STATE field allows [1,32]
    (PRM Vol 2 p.119, p.168), so the maximum was raised to 32.
    Corrected in hw-int9: the field range holds, but elk's CLIP kernel
    for such a VUE needs more than the 128 GRFs that the CLIP_STATE GRF
    Register Count can give, so the maximum is 5 again and such draws are
    refused (open item 20). Lifted in the gap-rest2 round (32 again, FS
    discard for such VUEs).
  * (c) Block-texel views: Vulkan 1.1 restricts them to one level and one
    layer, so only the input-attachment use (accepted now) and 3D views
    remained. 3D sampled block-texel views in the VS/FS stay refused:
    every CTS case that creates them (`texel_view_compatible.graphic.
    *3d_image*`) also stores from the FS and is waived (W-H1); the compute
    variants pass on the CPU path. Superseded by the gap-rest2 round: the
    image format query no longer offers the combination.
  * (d) `dualSrcBlend` with several attachments: `maxFragmentDualSrcAttachments`
    is 1 (the minimum), so more is invalid usage. HOST_CACHED: no type
    offers it; it is optional (at least one HOST_VISIBLE | HOST_COHERENT
    type is required) and stays a performance item (artifacts design 2
    s.2, option A).
  * (e) The linear cube/3D refusals (`genX_draw.c` "reading a face of a
    linear cube image", "blitting from a slice of a linear 3D image",
    `genX_draw_bindings.c` "rendering to a face of a linear cube image")
    are unreachable in valid usage: `vkGetPhysicalDeviceImageFormatProperties`
    reports linear images as 2D, one level, one layer only. "Too many
    dynamic buffers in one set" (16) is unreachable:
    `maxDescriptorSetUniformBuffersDynamic` 8 plus
    `maxDescriptorSetStorageBuffersDynamic` 4 is 12, and the pipeline
    layout VUs bound the dynamic descriptors of all its sets by them.
* Waivers W-P (`api.driver_properties.conformance_version`) and W-Q
  (`api.get_device_proc_addr.non_enabled`, a loader issue).
* Host checks: zero warnings in vulkan_gen4 (g4vk-eba184cf55d9 and every
  later build of the round); simtest PASS, 876 tests, 918 of 918 results
  (g4vk-eba184cf55d9, including the four `deriv-msaa4-*` cases); g4val
  quick tier CLEAN in modes A/B/E/N (g4vk-181b19dbab71: A/B EQUAL 283
  DATA 6, A/N EQUAL 284 DATA 5, object contents only; new workloads
  `tstamp`, `mvquery`, `deriv4x`). No-op shim, dEQP (g4vk-eba184cf55d9;
  without GPU execution only crashes and refusals mean something):
  `glsl.derivate.*` 1674 cases, none crash (the 160 `msaa4` cases: 144
  Fail for lack of pixels, 16 Skip); `pipeline.monolithic.timestamp.*`
  278 cases now run instead of being skipped: 11 Pass, 56 Skip, and
  211 "Crash", each the 10 s query wait ending in device lost because
  the shim executes nothing (`vkGetQueryPoolResults`, as for occlusion
  queries); `multiview.*queries*` 796 cases, 17 Pass and 55 of the same
  waits, the rest Fail or Skip; `api.{info,feature_info,device_init}.*`
  6175 Pass, 4564 Skip, no Fail (g4vk-181b19dbab71, so the new limits and
  properties are consistent).

### gap-rest2 round (verified on the X200s, hw-int12, with one correction)

Verified on the X200s in hw-int12 (results at the end of this section).
The items below are the host record of the round; the correction: the six
`graphicsfuzz.spv-*` shaders that compile with spilling hang the GPU when
drawn and are now refused by a kernel size bound (open item 22); spilling
itself works on the hardware.

* Compile-time timeouts (the 7 `graphicsfuzz` Timeout entries): fixed.
  Cause: elk's FS register allocator never finished. On Gen4 `spill_reg()`
  refused to spill because the spill MRFs (m14-m15 in SIMD8, m13-m15 in
  SIMD16) counted as in use, `spilled_any_registers` stayed false and
  `assign_regs()` rebuilt the graph and picked the same register forever
  (the stack samples of the gap-rest round, all in
  `build_interference_graph`). The MRFs counted as used because
  `get_used_mrfs()` included the implied writes of message instructions
  and because the Gen4 varying pull-constant load put its SIMD16 payload
  in m13-m15. Patch 0004 counts only explicit MRF writes, moves the pull
  payload below the spill MRFs and fails the compile if a spill is
  refused. The shaders are fully unrolled FS of about 43000 instructions
  with about 2000 spills, two or three variants per test; patch 0006
  skips the no-spill allocation attempts a register-pressure bound rules
  out, and `spilling_rate` 8 spills several registers per coloring round
  after 16 spills. Host seconds per test (no-op shim, deqp-runner),
  before 0004 (killed at 60 s), with 0004 alone, and final
  (g4vk-c6d0c3f87947): `spv-access-chains` >57 / 9.3 / 5.4,
  `spv-copy-object` >57 / 9.5 / 5.7, `spv-dead-break-and-unroll` >57 /
  9.8 / 5.2, `spv-stable-maze-flatten-copy-composite` >57 / 15.3 / 8.0
  (three variants), `spv-stable-maze-O-dead-code` >57 / 10.2 / 5.5,
  `spv-stable-maze-O-memory-accesses` >57 / 9.0 / 5.8,
  `cov-global-loop-counter-accumulate-integer-condition-large-array-elements`
  >57 / 0.3 / 0.1. Code: g4sim corpus 3364 kernels, every one of the same
  size before and after (none spills); the `spv-stable-maze-O-*` FS grow
  from 43225 to 45350 instructions (2030 to 2268 spills), `cov-global`
  from 3726 to 3902, the other four are unchanged (43096). Expected on
  hardware: the 7 entries no longer time out (about 8x the host time,
  some 45 to 65 s per test against the 120 s limit); the six `spv-*`
  passed under the shim, `cov-global` compiles and is expected to pass.
* Block-texel views of 3D compressed images: the format query
  (`g4vk_formats.c` `get_image_format_properties`) reports a 3D image of
  a compressed format with `VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT`
  as unsupported, so `vkCreateImage` cannot make one in valid usage and
  the VS/FS refusal in `g4vk_image_view_fill_surface` is unreachable.
  Spec basis (Vulkan 1.1, chapter 33 "Image Format Properties"):
  the combination of format, type, tiling, usage and flags is the
  implementation's to support, a superset of flags may be more
  restricted, and the mandatory BC support for 3D images
  (`textureCompressionBC`) is a format-feature requirement that holds
  without the flag (`api.info.image_format_properties*` and
  `api.info.format_properties*` 2597 Pass under the no-op shim). Why not
  implemented: a view of one level would be a 3D surface of that level's
  blocks, but the Gen4 3D layout (`ISL_DIM_LAYOUT_GFX4_3D`) places the
  slices of every level after level 0 side by side in rows that depend on
  the whole chain, which no single-level SURFACE_STATE describes. Under
  the shim `image.texel_view_compatible.*`, `image.sample_texture.*` and
  `image.compression_translation*`: 11245 cases, no crash; every
  `3d_image` case (2160, graphics and compute) is NotSupported now, 88 of
  them were Fail before (the baseline entries, waiver W-H1). Expected on
  hardware: those 88 baseline entries become NotSupported; the compute
  `3d_image` cases that passed on the CPU path are NotSupported as well.
* More than 16 (sampler, class) pairs per stage: implemented. Up to 96
  SAMPLER_STATE entries per stage (16 samplers, each with the cube, 1D,
  other, fetch and cube-fetch classes, the fetch classes from "Cube maps
  as 2D arrays", plus the internal entry of `texelFetch` /
  `textureSize`: 81 in the worst case). The descriptor's Sampler Index is
  4 bits; elk patch `driver/patches/0005` writes the message header
  explicitly for a sample message with an index above 15 and adds
  16 * (index / 16) entries to its Sampler State Pointer (M0.3 31:5,
  copied from g0.3, which holds the unit's pointer: G45 PRM Vol 4
  4.8.1.2, Vol 2 R0.3), as elk already did for Haswell; `ld` and
  `resinfo` ignore the sampler state. The per-sampler parts of the
  variant key (integer border colours, emulated texture state, LOD
  range, unnormalized coordinates) are indexed by a key slot, one per
  (set, binding, element), shared by the entries of its classes and
  kept in bits 15:8 of the entry's flags. `SamplerCount` is clamped to 4
  groups (a prefetch hint). `perfvfy samplers`: 16 samplers (filters,
  LOD ranges, edge/border address modes and border colours differing
  per sampler) with a 2D, a 1D and a cube image each, plus a texel fetch,
  in one FS and in one VS: lavapipe 0 of 64 pixels wrong in both; under
  the shim both pipelines build and submit (FS SIMD16, 470 instructions,
  `add(1) m2.3 g0.3 0x100` before the lookups of entries 16..31 in the
  disassembly). dEQP under the shim (`binding_model.*` 1/40,
  `pipeline.monolithic.{sampler,image}.*` 1/16, `texture.*` 1/16, 24420
  cases): no crash, no timeout, no sampler refusal. Unproven without
  hardware: that the G45 sampler honours the header pointer (a wrong
  pointer reads the wrong SAMPLER_STATE; no hang expected). g4val sees
  only the first 16 entries of such a stage.
* `VK_KHR_timeline_semaphore`: enabled (STATUS "Timeline semaphores").
  Cause of the gap-rest crash, from gdb under the shim: the pending
  submission in `vk_queue_flush` was a fence signal with a dangling
  `sync` pointer; the test had already returned from `vkWaitForFences`
  and destroyed the fence, because drm-shim's `SYNCOBJ_WAIT` returned
  success at once for a syncobj nothing had signalled (the kernel blocks
  with `WAIT_FOR_SUBMIT`). Patch 0007 models binary syncobjs in drm-shim
  when `DRM_SHIM_SYNCOBJ=1` (unique handles, signalled state, waits with
  `WAIT_FOR_SUBMIT`/`WAIT_ALL`/timeout, reset, signal, sync-file export
  and import) and signals the `I915_EXEC_FENCE_ARRAY` entries in the
  i915 no-op shim's execbuffer2 (EINVAL for a wait on a syncobj without
  a fence, as i915); the modelling shim (g4val) calls the same handler.
  Without the variable the shim behaves as before. Host results (no-op
  shim with the model, g4vk-7229a1217551): the crashing case
  (`timeline_semaphore.device_host.write_ssbo_compute_read_ssbo_compute_indirect.buffer_262144`)
  Pass, also under gdb; every 4th `synchronization.*timeline*` case and
  every 40th other `synchronization.*` case (16030 cases): 56 Pass, 66
  Fail (data compares, nothing executes), 15908 NotSupported, no crash,
  no timeout; of the timeline cases, 74 run (the external-semaphore,
  multi-queue, tessellation/geometry and vertex-store variants are
  NotSupported): 43 Pass, 31 Fail (data). mpv
  (apps-shim, jammy mpv 0.34.1 / libplacebo 4.192.1, 120 frames of a
  test picture) creates its device with `VK_KHR_timeline_semaphore` and
  exits 0 with no driver message. Unproven without hardware: the
  deferred-mode paths with real kernel waits (expected as on every
  other Mesa driver using `vk_sync_timeline` over binary syncobjs).
* Clip distances with many outputs (open item 20): closed. Why the CLIP
  kernel is large: elk's Gen4 triangle clipper keeps each of the
  3 + 6 + k vertices a triangle clipped against 6 view-volume and k user
  planes can have as a full VUE copy in registers. Measured GRFs (no-op
  shim, every draw's programs logged; the compiler output is the same
  on the X200s, and hw-int9 saw 190 for `geom vue5` there):
  1 + (6 + k + 1) / 2 + (9 + k) * ceil(slots / 2) + 12, 2 more with
  polygon mode LINE/POINT; exact for every measured point (slots 5 and 6
  with k 1..8 from `clipping.user_defined.*`: 47 to 71; 20 slots k 8:
  190; 21: 207; 22 with the edge flag: 209). So before this round, with
  8 clip distances, a VUE of at most 12 slots fitted: 7 generic vec4
  outputs, 6 with polygon mode LINE/POINT (the old "13 outputs" in the
  Limits table was not measured). Now, when the kernel with the user
  planes exceeds 128 GRFs (`get_programs`): the FS variant reads the
  interpolated CLIP_DIST slots and discards where any distance is
  negative (`g4vk_nir_lower_fs_clip_discard`; the distances are linear in
  clip space and interpolated perspective-correctly, so the kept
  fragments are those of the clipped primitive), CLIP_STATE's
  UserClipDistanceClipTestEnableBitmask is 0, and the CLIP kernel has
  nr_userclip 1 (CURBE planes with the Vulkan near plane) and the new elk
  key bit `view_volume_only` (patch 0008: ignores user clip outcodes and
  allocates 3 + 6 vertices). Kernel sizes then (VS / CLIP / SF): `geom
  vue5` 18 / 107 / 34, `vue6` 19 / 116 / 37, `vue6line` 20 / 118 / 37,
  so 16 vec4 outputs, 8 clip distances and the edge flag together fit
  (maxVertexOutputComponents 64, maxClipDistances 8 and
  maxCombinedClipAndCullDistances 8 at once; no limit lowered). The
  VS/CLIP URB entry limit is back at the field range, 32 units: g4vk's
  largest VUE is 22 slots (6 units), and the GRF check in
  `compute_layouts` stays. Draws that fit keep the CLIP-stage clipping
  unchanged. Host results (g4vk-163746d39432): `geom 20 vue5|vue6|vue6line`
  rc 0 (before: rc 2, refused by the GRF check or the URB layout),
  var8x8/ubo unchanged; new g4sim test `clipdist-discard-vue6` (16
  outputs, 8 clip distances, two clipping; the replay has no CLIP stage,
  so only the discard can match lavapipe's geometric clipping): Pass in
  SIMD16 and SIMD8, with checker allowances for the VS clip-flag code
  elk has always emitted (documented in the test); `clipping.*`,
  `pipeline.monolithic.max_varyings.*` and every 8th `draw.*` case
  (3998): no crash, no timeout, no refusal (4 Pass, 162 Fail for lack of
  pixels, 3832 NotSupported). Unproven without hardware: the
  CLIP kernel with `view_volume_only`, the GRF Register Count field at
  7 (113 to 128 GRFs) and the 6-unit VUEs on the X200s, and the pictures
  of the discard path.
* Host checks of the final tree (g4vk-163746d39432, patches 0002-0008):
  zero warnings in vulkan_gen4; simtest PASS, 877 tests, 920 of 920
  results (918 plus the two of `clipdist-discard-vue6`); g4val quick tier
  CLEAN in modes A/B/E/N (292 workloads, 32524 dEQP cases, no crash or
  timeout, `glsl-2` reported A/A2 unstable, which the tool does not count); the timeline
  sample above repeated with the same counts. Baseline entries unchanged:
  the expected changes on hardware are in `docs/release-1.0.md` section 5
  item 7.
* Merge with gap-misc, perf-ubopush2 and gap-tex (host-verified only).
  Sampler entries: gap-tex's fetch class (`G4VK_SAMPLER_USED_FETCH`, now
  part of `G4VK_SAMPLER_USED_MASK`) is a class like the others in
  `sampler_entry()`: a fetch or cube-fetch entry shares the key slot of
  its sampler and counts against the stage's entries, now 96 (16 samplers
  in 5 classes plus the internal entry: 81). The texture lowering reads
  the per-sampler key (`samp[]`, `lod[]`) by key slot through
  `g4vk_tex_key.entry_slot`, which the driver fills from the bind map in
  its copy of the key before `g4vk_nir_lower_tex_emu()` (the hashed
  variant key keeps it zero); zero means "index = slot", which the
  texemu harness relies on. A lowered lookup through an entry of 16 or
  more is an ordinary sample message and takes patch 0005's header
  pointer (`ld` and `resinfo` ignore the sampler). Pass order in the FS
  variant: texture lowering, unnormalized/border/swizzle, flat inputs,
  clip-distance discard, multisample lowering, zeroed inputs, control-flow
  flattening. The clip discard is now a demote at the top of the shader
  (a clipped fragment stays a helper for its quad's derivatives, which
  the multisample pass doubles at 4x); it reads the inputs before the
  multisample pass rewrites them, so at 4x the distance is the sample's
  (the physical pixel). Flattening levels 1 and 2 leave a top-level
  demote where it is; level 3 (the whole entry point one dispatch loop)
  defers it to the end of the shader like every demote in a loop, with
  the same result, since a demoted invocation runs on as a helper either
  way.
  No debug bit added. Spilling (patches 0004/0006) with the new shaders:
  the gap-tex cube lookups do not spill (63x63 `linear_mipmap_linear`
  1195 SIMD16 instructions, 0 spills; VS integer cube lookups 136 vec4
  instructions; at most 0.12 s per case under the no-op shim, 64 cases
  of the filtering/shadow/gather/VS cube groups, no crash or timeout); the
  7 W4 graphicsfuzz cases 4.6 to 6.8 s per test, `cov-global` 3902
  instructions as before; the flattened gf-/cf- corpus tests pass in
  g4sim. `perfvfy samplers` extended: 14 filtering samplers with 2D, 1D
  and native cube images, 6 of them with a 7x7 (2D-array, lowered) cube,
  and two compare samplers (LESS, GREATER) with a depth 2D array and a
  depth cube (per-texel compares through fetch-class entries), 57
  lookups: lavapipe 0 of 64 pixels wrong in the FS and the VS; under the
  shim both pipelines build and submit (FS SIMD16 3891 instructions, 0
  spills, 151 sends; `add(1) m2.3 g0.3 0x100` before the lookups of the
  high entries). Gate on the merged tree (g4vk-4868f467c466): zero
  warnings in vulkan_gen4; simtest PASS, 943 results; shim-gate PASS
  (smoke set; and gap-tex's texture groups at 1/8); texemu `--baseline`
  (4 slices) plain 362 Pass, `emu` 362, `soft` 362, lost 0; dEQP sampler
  groups under the shim as before the merge (24420 cases, no crash, no
  timeout, no sampler refusal); g4val quick tier CLEAN in modes A/B/E/N
  (309 workloads, 32871 dEQP cases, 0 findings above WARN outside the
  waivers, 0 crashes or timeouts, A/B DATA 6 EQUAL 302, A/N DATA 5 EQUAL
  303, `glsl-2` A/A2 unstable as before). The committed tree differs from
  the gated one by one code comment (`g4vk_nir_lower_fs_clip_discard`),
  rebuilt with zero warnings (g4vk-a5476dcff187).

#### Verification on the X200s (hw-int12, 2026-11-27)

Builds: g4vk-a0d990e158b5 (integrate 5333e70, the merged round), then
g4vk-28f76f6dfd92 (the kernel size bound of open item 22), each with zero
warnings in vulkan_gen4 and `simtest` PASS (943); A/B against
g4vk-c1ae3efc46b5 (hw-int11). CTS with `BASELINE=` a fresh copy of the
403-entry fails file. The GPU HANG count was 9 at the start (all from
hw-int10's deliberate experiment); it rose once, to 10, on
`spv-copy-object` (below), and stayed at 10 for the rest of the session.

| Step | Result |
|---|---|
| vkcube, g4bench `draws 1000 same/ubo/pc/tex` (new / c1ae, min of 3, ms) | rc 0; same 0.438 / 0.437, ubo 1.348 / 1.335, pc 1.526 / 1.508, tex 1.612 / 1.608; images identical |
| g4bench `geom 1000` pc, ubo, var8x1, var8x8, list, indexed, offscreen, phong | rc 0, images identical to hw-int10's |
| vkmark | 276 (= hw-int10 and hw-int11) |
| g4bench `geom 1000 vue5`, `vue6`, `vue6line`, each alone | rc 0 (refused before), no hang, error state clear; 0.54, 0.59 and 3.56 ms per frame. `vue5` and `vue6` (3000 pixels each: the part of every triangle with u >= 0.25) bit-identical to lavapipe. `vue6line`: the edges with u < 0.25 removed as expected, 5808 pixels against lavapipe's 8808 (line rasterization differs; no bit compare) |
| The 7 compile-timeout cases (a0d990e158b5) | `spv-copy-object` compiled in about 15 s and hung the GPU when drawn (GPU HANG, ecode 4:1:828ff17d); rerun alone with a 60 s rcs0 heartbeat: request timeout after about 20 s, device lost. Correction: open item 22 |
| Spilling as such (28f76f6dfd92) | g4bench `geom 1000 phong` with `INTEL_DEBUG=spill_fs`: image identical to the default, 7.13 against 0.40 ms per frame |
| The 7 cases one by one (28f76f6dfd92) | `cov-global-loop-counter-accumulate-integer-condition-large-array-elements` Pass (0.64 s, spills); the six `spv-*` Fail after 15 s each (kernel of 689536 / 725600 bytes refused); no hang. `cov-dfdx-dfdy-after-nested-loops` and `cov-nested-loops-set-struct-data-verify-in-function` (need spills on this tree) Pass, 4.5 s each (17-19 s in hw-int10) |
| `graphicsfuzz.*` full | 742 Pass + cov-global, 6 Fail (the six `spv-*`), 8 Skip; wall 279 s (1332 s in hw-int10); no other change |
| `perfvfy samplers` | FS 0 of 64, VS 0 of 64 pixels wrong: the header Sampler State Pointer works for entries above 15 |
| `binding_model.*` 1/8 | 1663 Pass, 11 ExpectedFail (as hw-int10) |
| `pipeline.monolithic.sampler.*` 1/4 | 4281 Pass |
| `texture.*` 1/8 | 644 Pass |
| `image.texel_view_compatible.*3d_image.*` | the 88 baseline entries NotSupported, 2072 more NotSupported |
| `synchronization.*timeline*` 1/4 | 69 Pass, 6683 NotSupported |
| `synchronization2.*timeline*` 1/4 | 6934 NotSupported (no `VK_KHR_synchronization2`) |
| `synchronization.*` 1/16 | 135 Pass (deferred submit mode on every device) |
| `clipping.*`, `pipeline.monolithic.max_varyings.*` | 56 Pass, 1 Pass (as hw-int9) |
| `pipeline.monolithic.multisample.*` 1/8, `draw.*` 1/4 | 9 Pass, 239 Pass |

The list groups from the middle of `binding_model` to `draw` ran on
g4vk-f67d9500b981, an intermediate build that only turned FS spilling off
(no case of these groups spills, and none failed); it was replaced
because three graphicsfuzz shaders that pass need spills. The
graphicsfuzz rows ran on 28f76f6dfd92.

Regression guard for the spilling change, on 28f76f6dfd92:

| Check | Result |
|---|---|
| `glsl.*` 1/8 | 1999 Pass, no failure (hw-int10: 1990 + 9 cube gathers, passing since gap-tex) |
| `renderpasses.*` 1/16 | 1448 Pass (= hw-int11) |
| g4bench `run-toggle.sh` | 54 of 54 classes the same; cache images identical to hw-int11 (54) |
| g4bench `run-bindcache.sh` | 16 of 16; 32 images identical to hw-int11 |
| perfvfy ksweep (x2), vbstride, threads, multidev, heapfull, pingpong, wsi, views, samplers, depthfilter | all rc 0, 0 failures; depthfilter after a perfvfy fix (the merge set 7 bindings on a 4-entry array), output identical to hw-int11 |
| Quake3e timedemo 640x480 (new / c1ae) | 251.2, 250.9 / 250.8, 250.9 fps |
| Quake3e 1440x900 windowed | 69.8, 69.8 fps (hw-int10: 69.9 / 69.8) |
| Quake3e heavy 4x (`r_fbo 1`, 4x, bloom, HDR, 16x aniso) | 30.8 / 30.9 fps; heavy view screenshots show the same view (PSNR 32 dB, weapon bob); 0 driver messages |
| Error state, GPU HANG count | clear; 10 throughout (the one hang above) |

The deferred submit mode (every device since timeline semaphores) moved
no number: vkcube, vkmark 276, g4bench and Quake3e are within 1 % of the
build before the round.

## Long jumps (gap-bigkernel; verified on the X200s, hw-int15): open item 22 (closed)

The six `dEQP-VK.graphicsfuzz.spv-*` cases that hung the GM45 in hw-int12
(`spv-access-chains`, `spv-copy-object`, `spv-dead-break-and-unroll`,
`spv-stable-maze-flatten-copy-composite`, `spv-stable-maze-O-dead-code`,
`spv-stable-maze-O-memory-accesses`).

Cause (proven from the generated code; draw captures of the six FS
kernels under the no-op shim, `g4sim info`, every flow instruction's
target recomputed from the structure and compared with its field):

* The Jump Count of `if`, `iff`, `else`, `while`, `break` and `cont` is
  bits 111:96, signed 16 bits, in units of one 16-byte instruction on G4X,
  compacted code included (`elk_eu_compact.c` `update_gfx4_jump_count`:
  "uncompacted instructions on G45"); `halt` and `jmpi` use the low 16 bits
  of their immediate (G45 PRM Vol 4, 14.2.20: "hardware only uses lower 16
  bits", range [-32768, 32767]). So the reach is +-32767 instructions, not
  a kernel size; the old bound (32767 x 8 bytes) was the wrong unit and
  the wrong quantity.
* Each of the six kernels is one outer loop around most of the code:
  `while` at 0xa8500 jumps -40712 units back to its `do` (43096
  instructions, 689536 bytes; four of the six), or -42840 at 0xb11e0 plus
  an `else` +34302 at 0x26b40 (45350 instructions; the two `maze-O`). Every
  other of the 2926 jumps fits. Encoded were 24690, -3800, 5224 or 22696
  and -31294: elk's `elk_inst_set_gfx4_jump_count()` takes an `int16_t`
  (implicit conversion, no assert; the deployed build has assertions on
  but none sits on this path), and the compaction pass then read
  `compacted_counts[]` at the truncated target, outside the array, so the
  stored value is not even the 16-bit wrap (24824). The GPU continued
  somewhere inside the kernel with the loop's mask stack entries pushed:
  the draw never finished (hw-int12: GPU HANG, or a request timeout with a
  60 s heartbeat).
* Other size-dependent limits, checked and not the cause: the kernel is
  one BO of its own (`variant_get`), KSP is a GTT address (26 bits,
  64-byte aligned) with General State Base 0 and Upper Bound 0xfffff000;
  scratch is 8 KiB per thread (`total_scratch` of the capture; the
  spills reuse slots), PerThreadScratchSpace 3 (1 KiB to 2 MiB in the
  field), 50 threads, 400 KiB; spilling itself works on the X200s
  (hw-int12, `INTEL_DEBUG=spill_fs`). The IP register and `add ip` are
  32-bit.
* Why the kernels are this large: not loop unrolling. Each shader has a
  private `int map[256]` indexed with computed indices in a walk loop
  of unknown trip count. Gen4-7 scalar stages have no indirect access to
  temporaries (`elk_nir_no_indirect_mask()` includes
  `nir_var_function_temp`), so `nir_lower_indirect_derefs_to_if_else_trees`
  (limit `UINT32_MAX`) turns every access into a tree of 256 leaves:
  1458 `if`/`else` pairs, about 2000 spills (256 array elements do not fit
  in 128 GRFs). The only unrollable loop (`map[i] = 0`, 256 iterations) is
  above the limit of 32 and stays a loop. crocus and i965 run the same
  elk code and would produce the same kernel and the same truncated jump
  (`docs/research/08-upstream-bug-candidates.md` item 13). An unroll
  budget therefore changes nothing here; no unroll setting was changed.

Fix:

* `driver/patches/0009-elk-gfx4-long-jumps-through-ip.patch`
  (`elk_eu_compact.c`, at the start of `elk_compact_instructions`, so it
  also runs without compaction): for a program of more than 32767 units
  it recomputes every jump target from the structure (if -> else, iff and
  else -> endif + 1, while -> do + 1, break -> while + 1, cont -> while of
  the innermost loop, halt/jmpi from their 32-bit immediates), checks each
  encoded field against it (low 16 bits), and gives every jump that does
  not fit a block of two instructions right after it:
  `X: <flow> Jump: 2`, `X+1: add(1) ip ip 32` (skips the block on the
  path that falls through), `X+2: add(1) ip ip <bytes to the target>`.
  `add` with an IP destination is the branch elk already emits for single
  program flow (CLIP and SF kernels run it on the GM45): a 32-bit byte
  offset from the add, no mask stack effect, never compacted on Gen < 6
  (immediate), and compaction already rebases it. Insertion repeats until
  every jump fits; disassembly groups and relocations are moved. A program
  whose structure is not the expected one is left unchanged. Programs of
  at most 32767 units are not touched: no other kernel changes.
* Driver fence (`g4vk_shader.c` `jump_mismatch`, replacing
  `G4VK_MAX_KERNEL_BYTES`): every VS/FS kernel's jumps are checked against
  the structure on the final code (compacted G4X code walked by CmptCtrl),
  directly or through a patch 0009 block (field 2, `add ip ip 32`, `add ip
  ip` to the target; a `break` of a loop whose `while` has a block lands
  after it). A mismatch refuses the variant ("a jump at 0x... of N units
  encoded as M (16-bit Jump Count)"); `G4VK_DEBUG=xbigkernel` lets it
  through (experiment).

Host evidence (no-op shim and g4sim; build g4vk-8a343770a1e5, the
committed tree, 0 warnings in vulkan_gen4, unless named):

* Jumps (captures, `G4VK_DEBUG=capture`): before (g4vk-155a4a3a6f5d with
  `xbigkernel`) 1 or 2 jumps per kernel beyond int16 with wrong fields;
  after, the same jumps go through blocks (1 block, 689568 bytes = +32; 2
  blocks, 725664 bytes = +64), 0 of 2926 jumps wrong per kernel.
  `cov-global-loop-counter-accumulate-integer-condition-large-array-elements`
  (58464 bytes, largest jump 2728) is unchanged byte for byte (fnv
  444f2a6de227976d before and after).
* g4sim against lavapipe, 14 new corpus tests (`sim/gen-gf-spv-tests.py`:
  every fragment shader of the six amber files, 13, as SPIR-V assembly
  with the resolution UBO as a push constant of the same layout, 16x16
  target at the case's resolution, SIMD8 as the driver dispatches them;
  plus `cov-global` with its std140 int array as push constants and its
  all-red probes): before the fix (`xbigkernel`) 13 Check (NO_EOT: a
  thread ran off its kernel), 1 Pass; after, 14
  Pass (256 of 256 pixels equal, replay 7.4 s). `allow: GRF_UNINIT` in
  the 13 tests: the selects of the if-else trees that clear the
  uninitialized `map[256]` read each element before its first write (the
  value is not kept; the tests say so).
* Instruction counts, spills, compile time (dEQP case under the shim,
  seconds per case with capture, two or three shaders each): before
  (g4vk-155a4a3a6f5d, `xbigkernel`) 43096 / 45350 instructions, 2016 to
  2268 spills, 3.3 to 5.8 s; after 43098 / 45354 instructions (the
  blocks), spills unchanged (the patch runs after register allocation),
  4.8 to 7.2 s. Under the shim the six compile and draw without a refusal
  (the shim computes no image).
* Other kernels: the patch returns before looking at a program of at
  most 32766 instructions, so no other kernel can change. Checked on the
  corpus with every work directory kept (bugs, shaders, hw): 208 kernels
  of 52 captures identical in size and fnv1a64 code hash before
  (g4vk-155a4a3a6f5d) and after; the 13 new captures are the spv tests.
  g4bench and vkmark were not measured separately: their kernels are far
  smaller than 32767 instructions and take the same early return.
* Gate on g4vk-8a343770a1e5: simtest PASS 957 (943 + the 14 new); shim-gate
  smoke PASS; shim-gate `graphicsfuzz` (757 cases) and `glsl` 1/8 (3473)
  PASS, no Crash or Timeout (the six take 6.5 s each: compiled); validate
  quick CLEAN in all modes (0 crashes or timeouts outside the baseline);
  0 warnings in vulkan_gen4.

Not done, and why: no unroll budget (not the cause, see above); no
smaller lowering of the 256-element accesses (correctness does not need
it; on Gen4 the only per-channel alternatives are scattered data-port
messages elk does not have, or select chains of the same order of size).
Expected on the X200s: the six draw and pass (baseline row N, 6 entries
expected to leave; they stay until the hardware confirms); no other
kernel changes. Unproven without hardware at the time (settled in hw-int15, below): that the GM45 takes `add ip`
from inside an FS loop and an `else` the same way as the SPF kernels do,
and the draw time of these kernels (2000 spills, many loop iterations).

Hardware list: `docs/release-1.0.md` section 5, gap-bigkernel item (six cases one per
process under the watchdog, `spv-copy-object` first; then
`graphicsfuzz.*` and `glsl.*@1/8`).

### Verification on the X200s (hw-int15, 2026-11-27)

Build g4vk-696e564aaff0 (integrate 688f440: main plus every finished
round), debugoptimized, deployed as `current` (loaded library checked in
every `deqp-vk` process); 0 warnings in vulkan_gen4; simtest PASS 957.
GPU HANG count 10 before and after the session (no new hang), error state
clear after every step.

| Step | Result |
|---|---|
| First contact | vkcube rc 0; g4bench `draws 1000 same` 0.436 / 0.439 / 0.441 ms, image identical to hw-int14; vkmark 294 (every scene within 1 fps of hw-int14); Quake3e 640x480 timedemo 264.7 fps, 0 driver messages |
| The six, one case per process (`hw-group.sh` watchdog, rcs0 heartbeat 2500 ms), in the list's order | all Pass: `spv-copy-object` 30.97 s, `spv-access-chains` 30.82, `spv-dead-break-and-unroll` 30.76, `spv-stable-maze-flatten-copy-composite` 45.44 (three shaders), `spv-stable-maze-O-dead-code` 31.01, `spv-stable-maze-O-memory-accesses` 31.01 (case time, compile and draw; hw-int12 hung on the first) |
| `graphicsfuzz.*` full | 743 Pass + the six (UnexpectedImprovement(Pass)) + 8 Skip, 493 s; no other change against hw-int12 (742 + `cov-global`) |
| `glsl.*@1/8` | 1999 Pass / 1474 Skip, 0 unexpected (= hw-int12, hw-int14) |
| Release-type library of the same tree (experiment build, `X200_PREFIX` tree, library checked in every process: sha256 5df1c246d37a) | the six, one per process: all Pass, 26.24 to 26.49 s, `spv-stable-maze-flatten-copy-composite` 38.51 s (15 % less than debugoptimized); vkmark 294 (every scene equal within 1 fps); Quake3e 640x480 267.4 fps (debugoptimized 264.7); `graphicsfuzz.*@1/4` 202 Pass (one of them a `spv-*`) + 1 Skip, 0 unexpected; no hang |

The `while` and `else` jumps through the add-to-IP blocks are taken from
inside FS loops on the GM45 as on the SPF kernels; no diagnostic variant
was needed. Baseline 302 -> 296: the six are removed; every remaining
entry is in `g4vk-gm45-waivers.txt` (the two files list the same 296
cases with the same status).

## Cube maps as 2D arrays (verified on the X200s, hw-int11, with one correction)

This closes missing items 3, 7 (partly), 9, 10, 11 and 13. The baseline
rows it targets are docs/release-1.0.md rows A-G: 351 W1 entries, plus 10
(G) and 1 (F).

The host evidence is the lowering-equivalence harness (`toolchain/texemu.sh`,
docs/toolchain.md section 10), the build, simtest, the validator and
shim-gate. The hardware result is at the end of this section ("Verification
on the X200s"): rows A-E and F pass, row G does not (the "NPOT + REPEAT"
quirk stays open).

### Routes

- **Cube layout per image.** The native Gen4 cube layout is kept for six
  layers of square power-of-two faces in a colour format that is not
  integer or compressed. Full cube views with base level 0 of such an
  image keep the one-message seamless hardware lookup. The shader is
  unchanged, only keyed (see "Cost" below).

  Every other cube-compatible image has the 2D-array layout: NPOT faces,
  depth, integer, compressed, other layer counts. Its cube views are
  sampled as 2D arrays (`lower_cube`):
  - the face, face coordinates and LOD are computed in the shader, with
    the analytic derivative of the projection
    (`ds = 0.5 (dsc ma - sc dma) / ma^2`);
  - inside the face, `sample_l` on the face layer with CLAMP is used;
  - a LINEAR lookup whose footprint (at the coarser level read, `d0 + 1`)
    comes within half a texel of an edge takes the software path instead,
    inside an IF: 4 `ld` (8 with LINEAR mipmapping), out-of-face texels
    reprojected onto the neighbouring face, and the corner texel averaged
    from the other three (`tcuTexture.cpp` `getCubeLinearSamples`).

  Why the edge band is tested at `d0 + 1`: a sampler that rounds a
  NEAREST mip level of k + 0.5 up reads level k + 1, which Vulkan does
  not. Measured in the harness (`texture.mipmap.cubemap.min_lod.
  linear_nearest`).

  `G4VK_DEBUG=cubesoft` sends every filtered lookup through the software
  path. `G4VK_DEBUG=nocubelayout` gives every image the 2D-array layout.
- **Native layout, emulated lookups.** On the native layout, gathers and
  LINEAR lookups of a view with base level > 0 read texels by direction
  (`lower_cube_native`). Each read is NEAREST `sample_l` at the direction
  of the texel's centre, at the view-relative level, through the
  lookup's fetch-class sampler entry (NEAREST, CLAMP, no bias or LOD
  clamp, no compare). The hardware then selects the texel's face. The
  footprint and corner are as on the 2D-array path.

  Filtered cube lookups take a second, fetch-class sampler entry for this
  (`tex->backend_flags`). Fetch-class entries count against the 96
  SAMPLER_STATE entries of a stage like the others; from entry 16 on they
  are reached through the message header's Sampler State Pointer (patch
  0005, gap-rest2 round). With no free entry such a view would keep the
  hardware filter; 16 samplers in 5 classes plus the internal entry are
  81, so the case is not reached.
- **PCF.** Depth compares of cube and 1D/2D-array textures are per texel:
  four `ld` per level, compared, then bilinearly weighted, with two levels
  for LINEAR mipmapping. NEAREST filters weight the nearest texel; a
  NEAREST-only sampler reads one texel. Arrays apply the address modes
  and the border depth.
- **Cube gather.** Four texels at the base-level footprint, across the
  face edges, with the corner averaged before the compare (integer
  formats average with an integer divide). Returned in gather order.
- **VS integer cube lookups.** The NEAREST level, then `ld` at layer
  face + 6 x cube.
- **NPOT 2D REPEAT.** `textureLod` (LOD not constant 0) and `textureGrad`
  on 2D float textures, with LINEAR minification, wrap REPEAT and
  MIRRORED_REPEAT coordinates in the shader (`lower_2d_wrap`). Replaced in
  gap-tex2 by the wrap-edge filter `lower_npot_wrap` (Textures table,
  "NPOT + REPEAT").
- **Sampler classes.** `G4VK_SAMPLER_USED_FETCH` covers gathers,
  array/cube compares and direction reads. It has NEAREST filters, no
  anisotropy, no ShadowFunction and no LOD bias or clamp, so validator
  rule M-06 no longer fires and its waivers are gone. Cube samplers use
  CUBE mode for native views and CLAMP when a 2D-array cube view is bound
  to the shader.

### NPOT and POT cubes under one shader

The view key carries `G4VK_TX_CUBE_ARRAY` (2D-array layout) or nothing, or
`G4VK_TX_CUBE_BASE` (native layout with a base level > 0). So the FS has
one variant per kind, each compiled once and found in the program
signature cache afterwards. Alternating draws switch the program and
repack the sampler array (CUBE against CLAMP). After the first draw of
each kind there is no recompile.

A shader with a native and a 2D-array cube bound in the same draw gets
CLAMP for all its cube samplers. Its native cube then filters without
crossing face edges. That is a known limit; no CTS case does it.

### Cost (elk, SIMD16 FS, from `INTEL_DEBUG=fs` under the shim; whole CTS shaders)

Native POT cube: not lowered, so the code is the same as before. The only
difference is that the shader is keyed (`G4VK_SHADER_TEX_EMU`).

Measured on g4vk-764ed370a2c1 (`INTEL_DEBUG=vs,fs` under the no-op shim).

| Lookup | FS instructions | sends |
|---|---|---|
| native POT cube, `filtering.cube.formats.r8g8b8a8_unorm.linear.seamless` (one hardware `sample`) | 36 | 5 |
| native POT cube, `filtering.cube.sizes.64x64.linear.seamless` | 36 | 5 |
| NPOT cube (2D array), `sizes.63x63.linear.seamless`: whole shader, interior and edge paths | 698 | 20 |
| NPOT cube (2D array), `sizes.63x63.linear_mipmap_linear.seamless` | 1198 | 29 |
| shadow cube, `linear_mipmap_linear`, D24 (PCF, 2 x 4 `ld`) | 1038 | 29 |
| shadow 2D array, `linear_mipmap_linear`, D24 (PCF) | 435 | 20 |
| gather, cube rgba8 (native, 4 `sample_l` by direction) | 596 | 15 |
| gather, cube depth32f (2D array, 4 `ld`) | 485 | 14 |
| `textureQueryLod`, cube | 155 | 9 |
| VS: `textureLod` isamplerCube (NEAREST level, `ld`) | 104 (VS) | 9 |

The NPOT shader runs one of two paths per pixel. Interior pixels run one
`sample_l` on the face layer plus the face, coordinate and LOD arithmetic.
Pixels whose footprint touches an edge skip that `sample_l` and run the IF
branch instead: 4 `ld` per level and the remap. The static counts above
include both paths. The sends of the FS program, counted per branch in the
disassembly:

| Case | every pixel | interior branch | edge branch (with its nested IF) |
|---|---|---|---|
| `63x63.linear` | 10 | 1 | 9 (4 + 5) |
| `63x63.linear_mipmap_linear` | 10 | 1 | 18 (8 + 10) |

"Every pixel" includes the size and level queries and the framebuffer
write. Static counts do not give per-path cycles; those need the X200s.

The PCF, gather and NPOT shaders compile without spills. The deepest IF nesting
the lowering adds is 2: the edge branch, plus the out-of-face remap inside
the footprint.

### Host evidence

Baseline entries (`texemu.sh --baseline`: the 364 entries of rows A-G and
O), `/out/texemu/base-3`, harness sources 97619ace5e47, in four slices:

| Mode | Pass | Other |
|---|---|---|
| plain lavapipe | 362 | 2 NotSupported (row O) |
| `emu` | 362 | 2 NotSupported; lost 0 |
| `soft` | 362 | 2 NotSupported; lost 0 |

Every targeted entry that lavapipe passes also passes lowered. An earlier
run with one large slice had 3-4 crashes or flakes per lowered mode. Those
cases passed when rerun alone: they were resource limits of two harness
jobs under the 4 GiB cap.

Expected to turn into Pass on the X200s (the baseline entries stay until
then):

| Row | Entries |
|---|---|
| A: `texture.filtering.cube` (NPOT) | 235 |
| B: `glsl.texture_gather.graphics.basic.cube` | 98 |
| C: `glsl.texture_functions.texture{lod,grad}.{i,u}samplercube_vertex` | 4 |
| D: `texture.shadow.cube.linear_mipmap_linear` | 12 |
| E: `texture.mipmap.cubemap.base_level` | 2 |
| F: `texture.mipmap.cubemap.max_level.linear_nearest` | 1 |
| G: `texture.explicit_lod.2d.sizes.*_repeat` | 10 |
| Total | 362 |

Row O (`image.sample_texture.*two_samplers_cubemap`, 2) is not closed. A
block-texel cube view of a compressed image has 6 layers, and the
block-texel surface path takes one. Route: one surface per face, or the
CPU-decoded copy that BC6H/BC7 use. (gap-tex2: the views are one face
each; the cause was the faces' tile offsets, closed by the linear layout,
see "Gap closure (gap-tex2)"; both entries pass on the X200s, hw-int14.)

Default sets of the harness (`/out/texemu/full-3`, harness sources
97619ace5e47, sampled as in `texemu.sh`), cases that lavapipe passes and
what the lowered modes did with them:

| Set | plain Pass | emu | soft |
|---|---|---|---|
| `shadow` (cube, 2D/1D array) | 134 | 134, lost 0 | 134, lost 0 |
| `gather` | 189 | 189, lost 0 | not run |
| `functions` (cube, shadow) | 187 | 187, lost 0 | not run |
| `filtering_cube` | 179 | 179, lost 0 | 179, lost 0 |
| `mipmap_cube` | 97 | 97, lost 0 | 97, lost 0 |
| `image_view` (cube views) | 38 | 38, lost 0 | not run |
| `query_lod` | 190 | 190, lost 0 | not run |
| `explicit_lod` (NPOT REPEAT) | 103 | 103, lost 0 | not run |

The "emu" and "soft" cells count the passing cases, plus the ones that fail
only because they are `not g4vk` (listed, not counted): 55 non-seamless
cube cases, 20 non-seamless shadow cube cases, 74 sparse gathers, 15
sparse or `*Clamp` texture functions and 1 `image_view_min_lod` case.
g4vk reports all of those NotSupported. `soft` runs only on the sets with
a filtered cube path.

The first full run found one real error. `textureGatherOffsets` with
explicit offsets added the footprint corner on top of the offset. In the
driver that code is not reached: elk splits explicit offsets first. It is
fixed anyway, and every `graphics.offsets` case now passes.

The same gates found a second error, in the driver. The texture lowering
emitted flrp after flrp had been lowered, and the Gen4 vec4 backend
asserts on LRP. This hit vertex shaders with a filtered cube lookup:
binding_model `*.vertex*.cube*`, 16 cases, which crashed in the validate
tier. It is fixed by lowering flrp after the pass.

Gates on g4vk-764ed370a2c1, each built in the same container run, with
the driver hash checked:
- zero warnings in `vulkan_gen4`;
- validate quick tier, in three chunks: CLEAN, no crashes, differential
  DATA only;
- simtest: PASS;
- shim-gate (`texture.shadow`, `texture.filtering.cube`,
  `texture.mipmap.cubemap`, `texture.explicit_lod`,
  `glsl.texture_gather`, `glsl.texture_functions`,
  `pipeline.monolithic.image_view`, `binding_model.shader_access`,
  fraction 8): PASS.

### Settled on hardware (hw-int11)

Before hw-int11 these points were open; the CTS groups below settle them
as far as the CTS reaches:

- `sample_l` LOD semantics on the 2D-array and native cube surfaces (bias,
  min/max clamp, round-half direction): every `texture.filtering.cube`,
  `texture.mipmap.cubemap` and `texture.shadow` case that ran passes, apart
  from the one corrected below.
- `ld` of sRGB formats: still unproven. The sRGB cases of
  `filtering.cube.formats` (64x64) take the native hardware path, and no
  gather or NPOT cube case uses an sRGB format.
- TCM_CLAMP on SURFTYPE_CUBE for the fetch class: gathers and direction
  reads pass, no hang.
- The 63x63 diagnosis holds: the hardware 2D-array LINEAR filter inside an
  NPOT face is right (all 63x63 and 7x7 cases pass), and 64x64 passes
  natively and with `nocubelayout`.
- The NPOT REPEAT cause (row G) is not a coordinate outside [0, 1) (see
  the Textures table); row G stays open.
- elk code generation of these shaders: no compile failure, no spill
  reported, no hang. Run time: see "Verification on the X200s".

### Hardware list

Under an hour; `hw-group.sh` groups with `BASELINE=` the current baseline:

| Group | Regex | Expected |
|---|---|---|
| `cubefilt` | `dEQP-VK\.texture\.filtering\.cube\..*` | the 235 row-A entries Pass, no new failure |
| `cubeprobe` | `dEQP-VK\.texture\.filtering\.cube\.sizes\.(63x63\|64x64)\..*` | all Pass. Rerun with `G4VK_DEBUG=cubesoft`: all Pass, no new failure. Rerun with `G4VK_DEBUG=nocubelayout`: 64x64 then takes the 2D-array path, all Pass |
| `gather` | `dEQP-VK\.glsl\.texture_gather\.graphics\.basic\.cube\..*` | 98 baseline entries Pass |
| `shadowcube` | `dEQP-VK\.texture\.shadow\.(cube\|2d_array\|1d_array)\..*` | 12 Pass, no new failure |
| `mipcube` | `dEQP-VK\.texture\.mipmap\.cubemap\..*` | 3 Pass |
| `vsint` | `dEQP-VK\.glsl\.texture_functions\.texture(lod\|grad)\..*samplercube.*` | 4 Pass |
| `npot2d` | `dEQP-VK\.texture\.explicit_lod\.2d\..*` | 10 Pass |
| `querylod` | `dEQP-VK\.glsl\.texture_functions\.query\.texturequerylod\..*` | no new failure |
| `cubeviews` | `dEQP-VK\.pipeline\.monolithic\.image_view\.view_type\.cube.*@10` | no new failure |
| `bindvscube` | `dEQP-VK\.binding_model\.shader_access\.primary_cmd_buf\..*vertex.*\.cube.*` | no new failure (VS cube lookups after the flrp lowering) |

Hang risks and fences:

- **Cube compares hang.** Fence: no sample_c on cubes; the fetch class has
  no ShadowFunction.
- **REPEAT on a cube hangs.** Fence: cube and fetch-class samplers on
  cubes are CUBE or CLAMP only.
- **Depth through LINEAR.** Fence: depth is read with `ld`, sampler
  NEAREST.
- **Mask stack.** The lowering adds at most 2 IF levels, so a shader
  near the 16-level limit can be refused by the existing check, never
  hung.

After each group, check `/sys/class/drm/card0/error` and dmesg for
`GPU HANG`.

### Verification on the X200s (hw-int11, 2026-11-27)

Build g4vk-f682315a0949 (main 4a5aba4, zero warnings), then
g4vk-c1ae3efc46b5 with the one correction below. Baseline: a fresh copy of
`g4vk-gm45-fails.txt` with 755 entries. `deqp-runner -j 1`, 120 s timeout,
the watchdog settings of `hw-group.sh`. No GPU hang in the whole session
(the dmesg count stayed at the 9 of hw-int10's deliberate experiment), the
error state stayed clear after every group, and there was no CTS timeout.

First contact against g4vk-637f1328c18b (hw-int10's build, through a
private `X200_PREFIX`):

| Check | New | 637f |
|---|---|---|
| vkcube | rc 0 | |
| g4bench `draws 1000 tex`, ms/frame, min / median of 5 | 1.616 / 1.624 | 1.614 / 1.623 |
| g4bench `draws 1000 same` | 0.437 / 0.440 | 0.433 / 0.439 |
| g4bench images | identical | |
| vkmark | 276 | 276 (hw-int10) |
| Quake3e timedemo 640x480, three runs, fps | 250.1 / 251.4 / 251.6 | 250.8 / 251.6 / 250.7 |

Native power-of-two cubes and plain 2D lookups did not slow down. Quake3e
printed no driver message.

The hardware list (g4vk-f682315a0949):

| Group | Result |
|---|---|
| `cubeprobe` (63x63, 64x64): default, `cubesoft`, `nocubelayout` | each 7 Pass + 5 baseline entries pass, 36 Skip (wall 28 / 28 / 48 s) |
| `cubefilt` (`texture.filtering.cube.*`, full) | 146 Pass + 235 baseline entries pass (row A), 1267 Skip |
| `gather` (`basic.cube`) | 98 baseline entries pass (row B), 122 Skip |
| `shadowcube` (cube, 2d_array, 1d_array) | 372 Pass + 12 baseline entries (row D), 2304 Skip |
| `mipcube` | 86 Pass + 2 baseline entries (row E); `max_level.linear_nearest` (row F) still failing, see below |
| `vsint` | 14 Pass + 4 baseline entries (row C) |
| `npot2d` (`texture.explicit_lod.2d`) | 177 Pass; the 10 row-G entries still fail |
| `querylod` | 155 Pass |
| `cubeviews` (1/10) | 64 Pass |
| `bindvscube` | 336 Pass |

The cubeprobe settles the diagnosis: on the 2D-array path every 63x63
case passes, both with the hardware filter inside the face and with
`cubesoft`. 64x64 passes natively and with `nocubelayout`.

**Correction (row F).** `texture.mipmap.cubemap.max_level.linear_nearest`
failed on the native layout with 34 of 16384 pixels wrong at face edges
(the same with `cubesoft`, which does not reach native views). It passed
with `nocubelayout`. In the CTS, "max level" is the view's level count
(`updateTextureViewMipLevels`). So a native cube view with fewer levels
than the image filters wrongly at face edges, as one with a base level > 0
does. Such views now set `G4VK_TX_CUBE_BASE` as well and are filtered in the
shader from texels read by direction (`g4vk_image_view_compute_key`; the
texemu mirror does the same). texemu `mipmap_cube` plain/emu: PASS, lost 0.
On g4vk-c1ae3efc46b5 the case passes (1.58 s).

**Row G** is unchanged (see the Textures table, "NPOT + REPEAT"): the
failing samples have coordinates inside [0, 1). The shader wrap of
`lower_2d_wrap` therefore cannot reach them. 10 entries stay. (gap-tex2:
filtered at the wrap edge in the shader, `lower_npot_wrap`; with the
weights rounded to 4 bits all 10 pass on the X200s, hw-int14.)

Regression guard (g4vk-f682315a0949). The fractions of the bigger groups
were lowered to fit the session; groups already run full in the list are
left out:

| Group | Fraction | Result |
|---|---|---|
| `texture.shadow.{1d,2d,cube_array,texel_replacement}` | 1/1 | 193 Pass |
| `texture.mipmap.{2d,3d,min_lod_gather}` | 1/1 | 136 Pass |
| `texture.*` rest (compressed, conversion, explicit_lod, filtering 2d/2d_array/3d/unnormal, anisotropy, swizzle, ...) | 1/4 | 990 Pass + 2 EF (row G) |
| `glsl.texture_functions.*` | 1/2 | 1137 Pass + 2 baseline entries (row C) |
| `glsl.texture_gather.*` (compute, offsets, 2d, 2d_array) | 1/1 | 800 Pass |
| `pipeline.monolithic.image_view.*` | 1/8 | 480 Pass |
| `pipeline.monolithic.sampler.*` | 1/64 | 282 Pass |
| `binding_model.shader_access.*` | 1/8 | 1638 Pass |
| `api.copy_and_blit.*` | 1/64 | 531 Pass |
| `image.*` | 1/32 | 407 Pass + 2 EF (W-H1) |
| `renderpasses.*` | 1/16 | 1448 Pass |
| `pipeline.monolithic.render_to_image.*` | 1/2 | 261 Pass |
| `pipeline.monolithic.depth*` | 1/2 | 1117 Pass |
| `draw.*` | 1/8 | 125 Pass |

On g4vk-c1ae3efc46b5 (with the correction), against the same baseline
copy:

| Group | Fraction | Result |
|---|---|---|
| `texture.mipmap.cubemap.*` | 1/1 | 86 Pass + 3 baseline entries (rows E, F) |
| `texture.filtering.cube.*` | 1/4 | 45 Pass + 42 baseline entries |
| `glsl.texture_gather.graphics.basic.cube.*` | 1/1 | 98 baseline entries |
| `pipeline.monolithic.image_view.*` | 1/2 | 2002 Pass |
| `pipeline.monolithic.sampler.*` | 1/16 | 1094 Pass |
| `api.copy_and_blit.*` | 1/8 | 4207 Pass |
| `image.*` | 1/8 | 1635 Pass + 19 EF (all in the waiver file) |

Cube-compatible images that are now copied, blitted, cleared and rendered
through the 2D-array layout show no new failure. That includes cube depth
faces through the layer-0 depth temporary (`render_to_image`, `depth*`,
`renderpasses`).

Image compares and perfvfy (g4vk-f682315a0949): `run-toggle` 54/54
classes the same; cache images identical to hw-int10's (54, 0 differ).
`run-bindcache` 16/16; images identical to hw-int10's (32, 0 differ).
perfvfy ksweep x2, vbstride, threads, multidev, heapfull, pingpong, wsi,
views and depthfilter: all rc 0, 0 failed. `depthfilter` now shows the
per-texel compare: LINEAR shadow lookups at the texel boundary give 0.50
for every reference on 2D arrays and cubes, for D32_SFLOAT and D24. vkcube
and vkmark screenshots are correct. Their frame rates equal hw-int9's
(cube 442, texture 311, phong 192 IMMEDIATE).

Cost on the X200s, as per-case wall time of the CTS case. That includes
the shader compiles and the reference check, and is a relative measure
only:

| Case | Lowered | Native / unlowered |
|---|---|---|
| `filtering.cube.sizes.*.linear_mipmap_linear.seamless` | 63x63: 2.70 s, 7x7: 2.69 s | 64x64: 0.12 s, 8x8: 0.11 s |
| `sizes.*.linear.seamless` | 63x63: 1.82 s, 7x7: 1.52 s | 64x64: 0.11 s |
| `sizes.*.nearest.seamless` | 63x63: 0.36 s | 64x64: 0.11 s |
| `shadow.cube.linear_mipmap_linear.less_d24_unorm_s8_uint` | 3.42 s | `always_d24_unorm_s8_uint`: 0.25 s |
| `shadow.cube.linear.less_d24_unorm_s8_uint` / `nearest` | 1.95 s / 0.66 s | |
| `shadow.2d_array.linear_mipmap_linear.less_d24_unorm_s8_uint` | 0.29 s | |
| `mipmap.cubemap.base_level.linear_linear` / `max_level.linear_nearest` | 2.38 s / 1.58 s | `nearest_nearest` 0.07 s |
| `texture_gather.graphics.basic.cube.rgba8.base_level.level_1` | 0.52 s | |

Whole groups: `texture.filtering.cube.*` 990 s and the cube/array shadow
group 630 s, each including one confirming rerun of every group with
newly passing entries.

Baseline: the 352 entries of rows A-F are removed, and 403 remain. Of
those, 384 are waived (rows H, J, P, Q). The 19 others are 7 compile
timeouts (row N; gap-rest2 has a fix that is not yet verified), 10 NPOT
REPEAT entries (row G, open) and 2 block-texel cube faces (row O, open).

## Gap closure (gap-tex2; verified on the X200s, hw-int14, with one correction)

The last texture gaps of docs/release-1.0.md: row G (NPOT REPEAT explicit
LOD), row O (block-texel cube faces), missing item 7 (non-cube views of
native cube images), hidden gaps 2 and 6, and the sRGB `ld` path of the
cube edge filter. Written host-only; the hardware result is in "Hardware
result (hw-int14)" at the end of this section. One correction: the
wrap-edge filter rounds its weights to the reported precision (row G).

### Row G: wrap-edge filter of NPOT levels

`lower_npot_wrap` (g4vk_nir_tex.c; Textures table, "NPOT + REPEAT"). Only
explicit-LOD lookups are lowered: hw-int11 showed the implicit-LOD forms
passing. Keyed on `G4VK_TX_NPOT` (base level NPOT on an axis the view type
addresses), so POT views and CLAMP-only samplers compile the plain lookup;
inside the shader the edge test also checks the level size at run time.
1D, 3D and arrays are lowered as 2D is (one address unit for TCX/TCY/TCZ,
G45 PRM Vol 4 4.2.4.1); 3D views that need the R border blend keep it on
the hardware branch. `lower_2d_wrap` is removed.

Cost (elk SIMD16 FS of the CTS case, no-op shim, whole shader):

| Lookup | Instructions | Sends |
|---|---|---|
| `explicit_lod.2d.sizes.31x55_linear_linear_mipmap_linear_clamp` (not lowered) | 17 | 3 |
| same, `_repeat`, trilinear: 2 levels x 4 `ld` in the IF | 497 | 21 |
| same, `linear_mipmap_nearest_repeat`: 4 `ld` | 291 | 15 |
| `texture_functions.texturelod.sampler2d_float_fragment`, plain / `cubesoft` | 26 / 231 | 3 / 10 |
| `texture_functions.texturelod.sampler3d_float_fragment`, plain / `cubesoft` (8 `ld`) | 27 / 370 | 3 / 15 |

The IF branch runs only for the SIMD16 groups with a pixel in the edge
band; the others pay the edge test (a few ALU instructions per wrapped
axis and level) and the hardware lookup.

Host evidence (texemu, harness sources 350eff1e33e0):
`explicit_lod_all` (every `texture.explicit_lod.*` case) plain/emu/soft 190
Pass each, lost 0; `wrap_lod` (1D/2D/3D and array `textureLod`/`textureGrad`
/`textureProj*` cases, 348) Pass 348 in all three modes, lost 0. `soft`
forces the `ld` filter on every pixel and on POT views, so the 1D, 3D and
array forms (no NPOT CTS case exists for them) run through it there.

### Row O: block-texel views of compressed cube faces

Not a 6-layer view: each sampler of `two_samplers_cubemap` gets a 2D view of
one face. The faces of the X-tiled compressed cube start off the 4x2 grid
of SURFACE_STATE X/Y Offset inside their tile, so the single-image surface
path refused them. A BLOCK_TEXEL_VIEW_COMPATIBLE compressed image (not
BC-emulated, not 3D) with any level or layer off that grid now gets the
linear layout (`block_texel_needs_linear`, g4vk_image.c), where the start
is a byte address. Cost: linear instead of X tiling for those images only.
Host: both cases run without a refusal under the shim (`Fail` there is the
no-op shim's empty image, as for every rendering case).

### Missing item 7 and hidden gaps 2 and 6

Non-cube views of several faces or levels of a native cube image sample a
2D-array shadow copy, refreshed by the draws that read them (item 7 text;
`genX_draw.c` "Shadow copies"). Hidden gap 6's remaining part (block-texel
views of several levels or layers) is invalid usage in Vulkan 1.1; the 3D
part is unreachable since gap-rest2. Nothing Vulkan 1.1 requires stays
refused on these paths.

### sRGB `ld`

No CTS case samples an NPOT sRGB cube. The cube edge filter reads sRGB
views with `ld`; `texture.filtering.cube.formats.a8b8g8r8_srgb.*` (64x64)
takes that path with `G4VK_DEBUG=nocubelayout,cubesoft` on the driver and
in texemu `soft` (set `srgb_cube`). Whether the Gen4 sampler decodes sRGB
on `ld` as on `sample` is a hardware question: hardware list item 3.
Answered in hw-int14: it does (same Pass set both ways).

### Gates (driver g4vk-b7d85e04d6a3; the committed tree g4vk-08a30075aafe differs by one comment)

- Build: 0 warnings in vulkan_gen4 (both trees).
- simtest: PASS, 943 Pass.
- shim-gate against integrate (g4vk-a0d990e158b5, same groups, same
  fractions): `image.sample_texture` 8, `texture.explicit_lod` 380,
  `api.image_clearing` 45636, `pipeline.monolithic.image_view` 1/40 662,
  `image.texel_view_compatible` 1/40 227: 0 Pass -> non-Pass, 0 new
  crash/timeout; default set PASS.
- `perfvfy views`: lavapipe 0 checks failed; g4vk under the shim no
  refusal (the shim renders nothing).
- validate quick tier: CLEAN (modes A, B, E, N; 34846 execbufs in mode E).
- texemu (`/out/texemu/g2-full`, every default set, three modes):
  verdict PASS, lost 0 in every set; `explicit_lod` 103 Pass,
  `wrap_lod` 348, `srgb_cube` 12, `image_view` 38, `query_lod` 190,
  `mipmap_cube` 96, `filtering_cube` 124, `functions` 172, `gather`
  115, `shadow` 114 Pass in emu and soft. `--baseline`: 10 Pass, 2 Skip
  in all modes, lost 0.

### Hardware list (gap-tex2)

1. `name=dEQP-VK\.texture\.explicit_lod\..*` (380, 190 run): the 10 row G
   entries expected to pass, nothing else changes. Then
   `name=dEQP-VK\.glsl\.texture_functions\.texture(lod|grad|projlod|projgrad)[a-z]*\..*sampler(1d|2d|3d)(array)?_.*`
   with `G4VK_DEBUG=cubesoft`: same Pass count as without it. Hang risk:
   low (`ld` and IF depth 1 inside the existing nesting).
2. `name=dEQP-VK\.image\.sample_texture\..*` (8): the 2 row O entries
   expected to pass; `name=dEQP-VK\.image\.texel_view_compatible\..*@1/8`
   and `name=dEQP-VK\.pipeline\.monolithic\.image_view\..*@1/4`: no new
   failure. `perfvfy views`: 0 checks failed (new: the two 2D-array
   views). Hang risk: low (BLT copies as in vkCmdCopyImage).
3. `name=dEQP-VK\.texture\.filtering\.cube\.formats\.a8b8g8r8_srgb\..*`
   (24) with `G4VK_DEBUG=nocubelayout,cubesoft`: the same Pass count as by
   default (sRGB decode on `ld`). Hang risk: low.

### Hardware result (hw-int14)

Build g4vk-a09ea26d6586 (main e8988b2, the round as merged), then
g4vk-a1e787fb043e (the correction, commit 813f4d0), on the X200s, with
`BASELINE=` a fresh copy of the 314-entry baseline. No GPU hang in the
session (count 10 since boot throughout), error state clear after every
step.

| Step | Build | Result |
|---|---|---|
| `texture.explicit_lod.*` | a09e | 177 Pass + 2 UnexpectedImprovement(Pass) + 8 ExpectedFail / 193 Skip: only the two 3x7 entries of row G pass |
| same | a1e7 | 177 Pass + 10 UnexpectedImprovement(Pass) / 193 Skip: row G closed; the same with `cubesoft` |
| `wrap_lod` regex (texture_functions textureLod/Grad/ProjLod/ProjGrad of 1D/2D/3D(-array)) | a09e, a1e7 | 955 Pass / 1104 Skip, by default and with `cubesoft` (same case set) |
| `image.sample_texture.*` | a09e | 6 Pass + 2 UnexpectedImprovement(Pass): row O closed |
| `perfvfy views` | a09e | 0 checks failed; the two 2D-array views of native cube faces 0-5 and 2-4 ok |
| `texture.filtering.cube.formats.a8b8g8r8_srgb.*` | a09e | 6 Pass / 18 Skip by default and with `nocubelayout,cubesoft` (same 6 cases; 7 s against 16 s, so the `ld` path ran): sRGB is decoded alike on `ld` and `sample` |

The correction. With exact weights, 31x55 and 57x35 (8 entries) failed
with 256 of 48951 samples wrong (375 before gap-tex2) and an identical
result under `cubesoft`, so the `ld` filter ran on every failing sample.
Example, 31x55 `linear_mipmap_nearest`, coordinate (0, 0.0364), LOD 2:
GPU 0.281248 / 0.718752; the verifier allows texel weight 15/16 (G
0.690-0.714) or 16/16 (G 0.722-0.741), the exact weight 0.973 falls
between. The CTS explicit-LOD verifier (vktSampleVerifier) accepts a
weight only at the floor or ceiling of the coordinate on the
subTexelPrecisionBits grid, and the level weight on the
mipmapPrecisionBits grid; g4vk reports 4 for both. The filter now rounds
both to 4 fraction bits (`G4VK_TEX_EMU_QUANTIZE`, set by the driver; the
limits use the same constant). texemu did not see it: lavapipe reports 8
bits and the harness keeps exact weights (`explicit_lod`, `wrap_lod`
emu/soft PASS, lost 0, after the change).

Regression guard (a09e; the correction reaches only `lower_npot_wrap`,
rerun above): `texture.*` 1/4 1298 Pass + 2 ExpectedFail (row G),
`glsl.texture_functions.*` 1/4 574, `pipeline.monolithic.image_view.*` 1/4
960, `image.*` 1/8 1595 + 9 ExpectedFail, `api.copy_and_blit.*` 1/16 2133,
`image.texel_view_compatible.*` 1/8 47 + 6 ExpectedFail; 0 unexpected
results. run-toggle.sh 54/54 and run-bindcache.sh 16/16, images
identical to hw-int13's (54 and 32); perfvfy ksweep x2, vbstride, threads,
multidev, heapfull, pingpong, wsi, views, depthfilter, samplers: rc 0,
0 failed, depthfilter and samplers output identical to hw-int13's.
First contact: vkcube rc 0, vkmark 294 (= hw-int13), Quake3e 640x480
263.3 fps, g4bench `draws 1000 same` 0.438-0.445 ms and `tex` 1.618-1.630,
images identical to hw-int13's.

Baseline 314 -> 302: the 10 row G and 2 row O entries are removed.
## g4sim (host EU simulator), tier 1

`g4sim` (`src/intel/vulkan_gen4/sim/`, design `docs/design/eu-simulator.md`)
replays a draw captured with `G4VK_DEBUG=capture` on the host: VS threads,
setup and rasterisation in C, FS threads, render-target writes, with the
checkers of design section 5. It is not part of the driver library and
changes no driver behaviour. Run by `toolchain\run.ps1 -Action simtest`.

* Tier 1 replays triangle lists, strips and fans without clipping into
  colour attachments without blending, depth/stencil tests, logic ops or
  multisampling; anything else is reported as unsupported with a reason.
  Data port reads other than scratch, samplers, the SF/CLIP kernels and
  the fixed-function clipper are later tiers.
* First acceptance (design 7.5), on the host, build g4vk-380af3dd7d79:
  1. `math-scalar-{pow,idiv,imod}` (`tests/bugs/`): with
     `G4VK_DEBUG=nofpowlower` / `noidivlower` elk emits the math message
     with the scalar Source Structure, the replay reports
     `MATH_SCALAR_NONUNIFORM`, and with the checker allowed the image
     differs from lavapipe on 512 of 1024 pixels for pow (all at odd x),
     597 for idiv and 768 for imod (every non-upper-left pixel of a
     subspan whose value differs from the upper-left one). Both switches
     change the emitted code (checked in the captures' disassembly). With
     the lowerings on, pow, idiv and imod pass.
  2. `m14-mixed-pulls` (`.g4c` from `build-mesa.sh --skip-patches`):
     `g4sim lint` reports `MRF_CLOBBER` at ip 0x80, the `mov(8) m14, g0`
     after `shl(16) m14`; `m14-mixed-pulls-patched` (normal build, patch
     0002 applied again by the following normal build): no report.
  3. Stored captures from an experiment build with the FS terminate and
     demote lowering and the mask-stack refusal disabled:
     `discard-in-loop-hang` HANG, `demote-in-loop-maskstack`
     `MASKSTACK_AT_EOT`, `nested-loops-36` `MASKSTACK_WRAP` (lint). The
     shader forms `discard-in-loop` and `demote-in-loop` on the normal
     build render as lavapipe.
  4. Corpus (825 generated cases plus `tests/bugs` and `tests/shaders`):
     846 results in 26 s with 12 jobs, all Pass; `driver/ci/g4sim-fails.txt`
     is empty (build g4vk-7e92c4b4182f, after the four checker fixes below).
  5. Hardware check (after the performance milestone, build
     g4vk-95c4d504bcd4): `varying-interp` and `math-scalar-{pow,idiv,imod}`
     run on the X200s by `g4sim_vkrun` with `G4VK_DEBUG=capture`, the
     captures replayed on the host: in all seven (the four with the
     lowerings, three with `nofpowlower` / `noidivlower`) the replay is
     bit-identical to the hardware image. With the lowerings the hardware
     matches lavapipe; without them it is wrong on 512 (pow), 597 (idiv)
     and 768 (imod) of 1024 pixels at the subspan positions of item 1, and
     the replay predicts every one of them and reports
     `MATH_SCALAR_NONUNIFORM`.
* The first corpus run (build g4vk-380af3dd7d79) had 122 Check results,
  all checker reports of the interpreter and checker packages, none an
  image mismatch. Fixed, each with a `tests/eu` case that fails before:
  an AND whose other operand keeps only bit 0 now clears the cmp taint
  (`CMP_HIGH_BITS` stays for readers of bits 31:1, PRM V4 14.2.6;
  `check-cmp-and-resolve`); the implied move of a SEND is checked only in
  the SEND's execution mask (`send-implied-move-emask`); the implied move
  copies one whole register (`send-implied-move-whole`, below);
  render-target data definedness follows the header's pixel enables
  (`check-rt-write-enables`). With the whole-register move the SIMD8
  render-target headers of elk read no undefined byte: m1 dwords 4-7 come
  from g0, which the thread payload defines.
* Implied move of a SEND, a PRM conflict: V4 2.6.7 says one whole
  register regardless of the execution size, V4 14.2.44 that only the
  region of `move_dest` is valid. The model copies the whole register
  (quirk `implied_move_region` selects the region-only reading). elk's
  SIMD8 render-target write (`send(8) ... g0<8,8,1>UW`, 8 words) relies
  on the whole register for the FFTID in dword 5 of the header. Hardware
  probe, not run yet: a SIMD8 FS that overwrites m1 dwords 4-7 with
  `mov(4) m1.4<1>UD` before an EOT render-target write with the implied
  move; whole register: the draw completes; region only: the thread
  frees a wrong FFTID (run under the `hw-group.sh` hang watchdog).
  Run since (hand kernel `hw-k-rtw-imov`, table below): the draw
  completes, so the whole-register model stands.
* Model choices of the replay that the PRM does not settle (no hardware
  measurement yet): pixel (x, y) is sampled at the integer point after
  the destination origin bias of 0.5; 8 subpixel bits, round to nearest;
  V0 of the setup is the top-most, then left-most vertex, V1 the next
  clockwise; the third dword of each setup coefficient group is 0; the
  RT write with write-commit returns no data; unwritten scratch reads
  back undefined; the r1.6 depth/stencil/AA presence bits are 0;
  back-facing follows the pipeline's front face; integer targets clamp
  and UNORM rounds to nearest even on conversion.
* Hardware probes (sim-probe session, build g4vk-158a1d148871, X200s):
  fragment-shader probes from `sim/tests/hw/probes.py` (32x32
  `r32g32b32a32_uint`, inputs from tables or a hash of the pixel position,
  results as bit patterns), each run with `G4VK_DEBUG=capture` in the
  default SIMD16 dispatch and SIMD8 only (`INTEL_SIMD_DEBUG=fs8`); the
  captures replayed on the host and compared pixel by pixel. SIMD16 and
  SIMD8 gave the same image in every probe. GPU HANG count 10 before and
  after, no error state. The captures and hardware images are the
  `tests/hw` fixtures that `simtest` replays. Results:

  | Behaviour | Assumed | Measured | Probe | Consequence |
  |---|---|---|---|---|
  | float ADD/MUL rounding | round to nearest even (quirk `fp_round_toward_zero` off) | round toward zero; ADD aligns the smaller operand with a two's-complement floor shift keeping 23 guard bits, then truncates; overflow gives +-FLT_MAX, x + (-x) = +0 | hw-alu-round, hw-add-guard | quirk on, MEASURED; `hw_fadd()` |
  | int/uint to float | round to nearest even | truncation | hw-conv | modelled under the same quirk |
  | float to int/uint | toward zero, saturating, NaN to 0 | same | hw-conv | measured |
  | NaN results | operand payload kept | every arithmetic and math NaN result is 0xffc00000; mov with neg/abs flips only the sign bit; raw mov and sel keep the bits | hw-alu-round, hw-math-a | new quirk `nan_canonical` |
  | `cmp.z`/`.nz` on equal infinities | IEEE equal | not equal (`.ge`/`.l` treat them as equal) | hw-alu-minmax | new quirk `cmp_inf_eq`; GLSL `isinf(inf)` false, `isnan(inf)` true (open item below) |
  | `cmpn` with NaN in src0 | true when src1 is NaN | false whenever src0 is NaN, so min/max of two NaNs returns src1 | hw-alu-minmax | new quirk `cmpn_src0_nan` |
  | `mov.sat`, `add.sat`, `mul.sat` | denormals flushed | positive denormals kept; -0 and negative denormals to +0; NaN to 0 | hw-alu-rnd2, hw-sat | new quirk `sat_keeps_denorm` |
  | rndd/rndz/rnde/frc | as modelled | same once ADD truncates | hw-alu-rnd | measured |
  | LOG of +-0 and denormals | NaN (`math_log2_zero_nan`, from item 11 of the shader review) | -inf, as the PRM says | hw-math-a, hw-pow-lowered | quirk refuted, off; item 11 corrected |
  | EXP/LOG/SQRT/RSQ/INV accuracy | PRM bounds | within 1 ulp of the correctly rounded result | hw-math-a, hw-math-b | `fbits ulp 1` tolerance |
  | SIN/COS | range poison | cos(+-0) = 1, sin(+-0) = +-0; absolute error <= 3.1e-4 for abs(x) < 2^20, 8e-4 at 2^24, 0.11 at 2^31, garbage from 2^33 | hw-math-trig, hw-math-trig-range | `math_cos_zero_is_zero` refuted; `fbits abs 4e-4` tolerance below 2^20 |
  | POW specials | poisoned | exp2(b * log2 abs(a)) with 0 * inf = NaN, except base +-1 gives 1 for any non-NaN exponent; the vector form uses per-channel exponents | hw-math-pow, hw-pow-lowered | `math_pow_special_poison`, `math_pow_src1_scalar` off |
  | INT DIV/MOD by zero, INT_MIN / -1 | poisoned | quotient 0x7fffffff / 0x80000000 by numerator sign (unsigned 0xffffffff); INT_MIN / -1 = 0x7fffffff, remainder 0 | hw-math-idiv | idiv poison quirks off; the driver's idiv lowering is exact (hw-idiv-lowered) |
  | shifts by >= 32, lzd, findMSB/LSB, bitCount | count masked to 5 bits | same | hw-int-bits | measured |
  | mul/mach high word, umul/imulExtended | as modelled | same | hw-int-mul | measured |
  | float MUL/ADD into acc0, then MAC | product rounded to float in acc0 | acc0 keeps the full product and an extended range ((1 + 2^-12)^2 - 1 = 2^-11 + 2^-24, FLT_MAX * 2 - FLT_MAX = FLT_MAX, FLT_MIN / 2 kept); MAC truncates the sum | hw-k-mac | modelled (exact double in acc0) |
  | AVG on D/UD | (a + b + 1) >> 1, 33-bit | same | hw-k-avg | measured |
  | implied move, integer src0 into a float post_dest | src0 read as post_dest-typed elements | converted like a typed mov | hw-k-imov | new quirk `implied_move_convert` |
  | implied move size (RT-write header) | whole register (`implied_move_region` off) | an EOT write after m1 was cleared completes on every thread | hw-k-rtw-imov | refutation of the region-only reading; MEASURED |
  | flag bits of disabled channels on cmp (IFF mask, predication) | not written (`flag_write_all` off) | not written | hw-k-flag | MEASURED |
  | SIMD8 subspan pairing | consecutive lit subspans of a row | the two subspans of an aligned 4x2 block, left one in channels 0-3, the other slot empty if unlit | hw-k-loop7/8, hw-k-iff12..16 | modelled; edge subspans of a triangle still placed differently (64 of 1024 pixels in channel-dependent kernels) |
  | IFF depth 12..16, DO/WHILE depth 7..8 | correct | correct | hw-k-iff12..16, hw-k-loop7/8 | measured |
  | IFF depth 17 (refusal bypassed, experiment build) | MASKSTACK_WRAP | wrong result exactly as the replay predicts (disabled channels run the outer levels), no hang | hw-k-iff17 | the driver's refusal above 16 stays; with it on the kernel is refused |
  | DO/WHILE depth 9 (refusal bypassed), all channels enabled | correct registers, MASKSTACK_WRAP | correct, no hang | hw-k-loop9 | refusal above 8 stays (divergent depth-9 loops not probed) |

  The hand kernels (`sim/tests/hw/kernels.py`) replaced the SIMD8 program
  of the template probe `hw-kern-template` through an experiment build
  (`G4VK_EXP_FS8`, ICD passed by path; `current` stayed
  g4vk-158a1d148871), one kernel per process under the watchdog
  sysctls. GPU HANG count 10 before and after, no error state, vkcube
  renders afterwards. Their measured register values are the eu tests
  `hw-k-{flag,avg,mac,imov}`.
* Not probed: SIMD16 subspan grouping (the hand kernels are SIMD8 only),
  the implied move for other type pairs (float into integer, the SIMD16
  sampler header form), MAC after an implicit accumulator update,
  divergent loops at depth 9, and the sin/cos argument reduction above
  2^20 (no model fits; replays below 2^20 only).

* Accepted behaviour (owner's ruling 2026-11-26: same behaviour as
  crocus): elk's `isinf`/`isnan`/`==` lowering gives `isinf(+-inf) ==
  false`, `isnan(+-inf) == true` and `inf == inf` false on hardware (`cmp.z`
  of equal infinities is false on GM45, measured by the probes). crocus
  uses the same compiler and behaves the same on G4x; Vulkan 1.1 without
  `shaderSignedZeroInfNanPreserve` (not claimed) does not require
  infinities to be preserved. No driver change. Upstream candidate 12 in
  `docs/research/08-upstream-bug-candidates.md` stays for the owner to
  report or not.

## Buffer reads at the end of a range (open items 18 and 19)

What each path of a UBO or storage-buffer read in the VS and FS can reach,
and whether a read outside the bound range was possible before and is
possible after the fixes (open items 18 and 19; R = range in bytes, base
64-byte aligned in a page-sized BO):

| Path | Message | Before | After |
|---|---|---|---|
| FS, dynamic offset | sampler `ld`, 16 bytes | from any 4-byte offset below R: up to 12 bytes past R, past the BO at its end | aligned 16-byte entries below `align(R, 16)` (`align_ubo_load`, entry index by patch 0003); none past the BO |
| FS, constant offset | OWord block read, 64 bytes at 64-byte aligned offsets | bound at 16 R: an out-of-range constant index read up to 15 R past the range, into the next GTT objects, and the data reached the shader | bound at `align(R, 16)`, OWords beyond return zero |
| VS, any offset | OWord dual block read, 16 bytes | bound at 16 R (as above); every unaligned dynamic load also fetched the block after the value, past the BO when the range ended there | bound at `align(R, 16)`; the second block only when the alignment lets the vector straddle |
| Push/pull split | constant-offset ranges of pushable UBOs are pushed into CURBE ("UBO range push"); the rest is pulled | as the pull paths above (nothing pushed) | pushed registers copied at submit from [start, min(start + length, `align(R, 16)`)) of the bound range, the rest of the registers zero: the pull bound, so an out-of-range constant read gives zero |
| Storage buffers in VS/FS | the UBO paths (`load_ssbo` becomes `load_ubo`); stores and atomics are refused (`lower_ssbo`) | as UBOs | as UBOs |
| Texel buffers | sampler `ld` of one element, pitch = element size, entries = elements | inside the view | unchanged |
| Range not a multiple of 16 | last partial entry | read up to the end of the 16-byte block (FS dynamic) or past it | the block's tail is read: memory bound to the buffer (memory requirements are rounded to 16 bytes) and no other resource starts there (64-byte buffer, 4 KiB image alignment); out-of-range lanes are selected only by accesses outside the range |

Host evidence (2026-11-26):

* Validator: rule K-05 now takes the reach of a buffer surface from the
  messages the stage's kernel sends to it (sampler: (entries - 1) x pitch
  + element size; OWord block / dual block read: entries x 16). On main
  (3408aa4) with that model the quick tier gives 72 K-05 findings
  (`ubo.2_level_array.std140.*`: VS and WM surfaces of [+0, +0x2400) in a
  4 KiB object) and `g4bench uboedge 8` 960 (VS and WM surfaces of
  [+0, +0x10000) in 4 KiB objects); on the fixed driver none. Quick tier
  on main with the old model: clean; on the fixed driver: clean, the
  differential unchanged (DATA 6, EQUAL 273 + uboedge), no crash.
* Simulator corpus: 846 Pass before and after.
* Code: the FS varying pulls of the measured dEQP cases send
  `shr(16) m14, offset, 4` (the entry index). Over 154 FS and 154 VS
  programs of 234 dynamic-index cases (`glsl.indexing.uniform_array`,
  `glsl.indexing.tmp_array`, `glsl.struct.uniform`, `ubo` arrays) under the
  no-op shim: SIMD16 FS 9172 -> 9210 instructions (+0.4%), elk's cycle
  estimate +1.1%, 11 programs changed (+1 to +12: one SHR per varying
  pull, which compute-to-MRF no longer folds); VS unchanged.

Hardware tests (run on the X200s; results under "Verification after the
performance milestone"):

* `G4B_CHECK=1 ./g4bench uboedge 8` (driver/tools/g4bench): eight
  page-sized buffers whose ranges end at their BO, each created next to
  three allocations of 0xa5a5a5a5 that the same command buffer fills, read
  in the VS and FS at dynamic, unaligned (scalar layout, not claimed) and
  out-of-range offsets. Exit 0: every in-range value right and every
  out-of-range value zero or this buffer's; 1: a 0xa5a5a5a5 value, a read
  past the BO (GTT placement decides whether the pattern sits behind the
  buffer, so a pass on the old driver proves nothing); 3: other wrong
  values (a broken entry index of patch 0003 shows as wrong in-range
  values).
* `ubo.*`, `ssbo.*` (VS/FS reads), `binding_model.*` with dynamic offsets
  (`*uniform_buffer_dynamic*`, `*storage_buffer_dynamic*`),
  `glsl.indexing.uniform_array.*`, `glsl.struct.uniform.*`,
  `robustness.*`, a fraction of `memory_model.*`, against the baseline.
  A regression: Fail on in-range values (entry index or component
  selection wrong), a non-zero out-of-range value in `robustness.*`, or a
  refusal ("uniform or storage buffer reads of other than 32-bit values at
  a dynamic offset").

## Verification after the performance milestone

Hardware round for the changes made after the performance milestone:
9408e77 (input-attachment template of cube views, the regression found by
the independent verification), the clamp of the 3D view `array_len`,
97e504a (null render target of a cube-face depth buffer), b973a8d
(MI_FLUSH with ISC invalidate before a mid-segment STATE_BASE_ADDRESS),
777aef0, d7a780b and patch 0003 (open items 18 and 19), the capture hook
and the `noidivlower` / `nofpowlower` switches, and the new g4bench toggle
classes. Run on build g4vk-95c4d504bcd4; deployed as current:
g4vk-158a1d148871 (main with this round's commits), whose
`libvulkan_intel_gen4.so` has the code and data of 95c4d504bcd4's
(identical once the debug information and the build-id note are
removed; the tree hashes differ only in `driver/tools/perfvfy` and the
waiver text). Reference: build
g4vk-10953065dd2c and its full sweep of the independent verification.

* CTS against `driver/ci/g4vk-gm45-fails.txt` (fraction 1 unless given),
  no unexpected result, and every case with the outcome of the reference
  sweep except `image.sample_cubemap.write_face_0` (Crash to Pass):
  `image.*` 13175 Pass, 194 expected; `renderpasses.*input_attachment*`
  (1/2) 2, 2 expected; `renderpasses.*suballocation.attachment*` (1/2)
  803, 2 expected; `binding_model.*input_attachment*` (1/2) 3;
  `texture.*cube*` (1/2) 222, 118 expected;
  `glsl.texture_gather.*cube*depth*` 31 expected;
  `pipeline.monolithic.render_to_image.*` 524 (`*cube*` 99);
  `api.image_clearing.*cube*` 284; `texture.shadow.*` 565, 12 expected;
  `ubo.*` 2141; `ssbo.*` 3242; `binding_model.*uniform_buffer_dynamic*`
  1094; `*storage_buffer_dynamic*` 370; `glsl.indexing.uniform_array.*`
  32; `glsl.struct.uniform.*` 28; `robustness.*` 169; `memory_model.*`
  711; `glsl.*` (1/4) 3950, 44 expected; `spirv_assembly.*` (1/8) 216;
  `pipeline.*` (1/8) 7223, 7 expected; `draw.*` (1/4) 239; `api.smoke` 8
  (on 158a1d148871). Error state clear after every group; dmesg GPU HANG
  count 10 throughout (all older). Baseline unchanged.
* Open items 18 and 19: `G4B_CHECK=1 g4bench uboedge 8` exits 0 (8 edge
  buffers, no value read past the BO, no other wrong value). The build
  before the fixes (10953065dd2c) exits 3 with 1378 wrong values: the FS
  constant-offset read `u.v[300]` of a 4096-byte range returns non-zero
  data of other objects (the 16-times bound of item 19) and the FS
  unaligned dynamic read at offset 4096 returns 0x00600140 (item 18).
* perfvfy (`driver/tools/perfvfy`): ksweep 400, threads 4 x 150, multidev,
  heapfull, pingpong 22 x 20, wsi 512 frames with X GetImage, views
  (including the cube view of an image with INPUT_ATTACHMENT usage and 3D
  images 1024 and 2048 deep): 0 failed. `views` aborts on 10953065dd2c.
  `depthfilter`: see missing item 9.
* b973a8d: g4bench `draws 4096 all` and `pc` with `G4B_SETS=4` and 16:
  images identical to `nostatecache,noprogcache,nobindcache`. Whether the
  MI_FLUSH alone would have cured the bug that b56a248 fixed (texture
  cache invalidate after STATE_BASE_ADDRESS): an experiment build with
  b56a248's invalidate removed and b973a8d's MI_FLUSH kept passed perfvfy
  ksweep 400 (seed 1201) and 800 (seed 4242) with 0 failures and gave the
  `nobindcache` image for `draws 1000 all` with 4 and 6 sets; the build
  with neither (7147723d6c4d) failed 30 and 71 configurations of the same
  seeds and both images differ. So the MI_FLUSH with ISC invalidate alone
  also removes the symptom in these tests; both flushes are kept.
* Capture hook: with the variable unset, g4bench `draws 64 all` and every
  `run-perf.sh` image identical to 10953065dd2c and the counters equal
  except the timings; `G4VK_DEBUG=capture` on hardware writes the
  captures (8 draws). Simulator hardware check: see g4sim item 5.
* g4bench `run-toggle.sh` 34 classes and `run-bindcache.sh` 16 cases:
  same images; `run-perf.sh` exit 0. vkcube 640x480 and vkmark (cube,
  texture, phong) screenshots correct.
* Performance against 10953065dd2c in the same session, counters off,
  median of three, ms per frame: `draws 1000` same 2.54 / 2.52, pc 3.69 /
  3.88, ubo 3.37 / 3.34, vb 3.03 / 3.16, pipe 8.05 / 7.99, tex 6.24 /
  6.45, texsame 2.60 / 2.56, all 9.72 / 9.73, rebind 2.84 / 2.85;
  `draws 10 same` 0.232 / 0.234. `draws 4096`, five runs interleaved:
  all with 4 sets 38.91 / 38.87, with 16 sets 46.46 / 46.27; pc with 4
  sets 13.89 / 14.56, with 16 sets 13.87 / 14.53. vkcube IMMEDIATE
  1280x800 138.8 / 138.5 fps; vkmark IMMEDIATE 261 / 260, MAILBOX 507 /
  506. No slowdown above noise. b973a8d adds one MI_FLUSH per state-BO
  switch (all with 16 sets: 453 against 318 per run of 10 frames at 150
  switches) with an unchanged GPU wait (10.88 ms).

## Applications

### Quake3e with OpenArena 0.8.8 (first run on the X200s, 2026-11-26)

Build g4vk-e4ad3d0fc82d (the deployed `current`, debugoptimized, asserts
on; not changed for this run). Application: Quake3e dec793d with the
Vulkan renderer (`x200-apps-20261126-core2`, `docs/release-apps.md`),
OpenArena 0.8.8 from the upstream archive (SHA-256 of
`toolchain/versions.env`). Comparison: the same Quake3e commit built with
the OpenGL renderer and the same flags (`scripts/apps/q3-build-gl.sh`) on
the distribution's crocus (Mesa 23.2.1, OpenGL 2.1). Runs on `:0` with
`scripts/apps/q3-run.sh` (console driven from a plan file, watchdog sysctls
of `hw-group.sh`, screen kept unblanked), timedemos with
`q3-timedemo.sh`, picture pairs with `q3-maps.sh`.

The log names the device: `VK_RENDERER: Integrated Mobile Intel GM45
Express Chipset (CTG), 0x2a42`, API 1.1, IMMEDIATE present mode with 3
images, B8G8R8A8_UNORM presentation, D24_UNORM_S8_UINT depth (with
`r_hdr 1`: R16G16B16A16_UNORM colour). In about 55 Vulkan runs: exit
status 0 every time, no g4vk message, assert, refusal or validation
message, error state clear and the GPU HANG count unchanged (10, all
older) after every run.

| What ran | Settings | Picture (in-game and X screenshots, against crocus) |
|---|---|---|
| Menu | 640x480 windowed | correct: logo, menu text, background |
| `oa_dm1`, 3 bots, 96 s, spectator following a bot (demo recorded) | 640x480 windowed, defaults | correct: textures, lightmaps, HUD digits and icons, chat text, weapon models, lava |
| same | 1440x900 (panel resolution, `r_mode -2`) windowed and fullscreen | correct; fullscreen (X-tiled scanout) identical in content to crocus at the same demo time |
| `oa_ctf2`, `hydronex`, `oa_rpg3dm2`, `oa_shine`, `oa_dm2`, `oa_bases7`, 20 s each; same view on crocus by `setviewpos` | 640x480 windowed | equivalent to crocus: sky (star field), dark areas, metal, stone and floor textures, light panels; the remaining differences are a small camera offset (HUD pixel-identical, floor pattern shifted), PSNR 27-35 dB |
| `oa_dm1`, `oa_ctf2` | `r_fbo 1`, `r_ext_multisample 4`, `r_bloom 1`, `r_hdr 1`, 16x anisotropy | matches crocus including bloom on the lights; edges antialiased on g4vk (4x ordered-grid supersampling), aliased on crocus, which prints "using 4x MSAA" but renders one sample (Gen4 has no MSAA) |

Frame rate: `timedemo` of the recorded demo (1053 frames, spectator view
of a bot on `oa_dm1`), runs interleaved g4vk / crocus, mean (spread below
0.6 %):

| Configuration | g4vk fps | crocus fps | g4vk against crocus |
|---|---|---|---|
| 640x480 windowed, defaults (3 runs each) | 251.0 | 201.3 | +25 % |
| 1440x900 windowed (3) | 69.6 | 55.9 | +25 % |
| 1440x900 fullscreen (3) | 67.9 | 54.8 | +24 % |
| 640x480, `r_fbo 1`, bloom, HDR, 16x anisotropy, no multisampling (2) | 101.2 | 75.9 | +33 % |
| 640x480, the same with `r_ext_multisample 4` (2) | 30.8 | 76.1 | not the same work: g4vk renders 4 samples, crocus 1 |

At the same view in game (`cg_drawFPS`, 640x480): `oa_ctf2` 160 / 121,
`oa_shine` 148 / 117, `oa_bases7` 181 / 148. CPU time of the game process over the timedemo
(demo load included): 640x480 g4vk 3.1 s for 4.2 s of demo, crocus 3.3 s
for 5.2 s, so the small window is close to CPU-bound on g4vk; 1440x900
fullscreen g4vk 3.8 s for 15.5 s, crocus 4.0 s for 19.2 s, both GPU-bound.

Problems found: none in the driver. Outside it: crocus silently renders
one sample when Quake3e asks for 4x; ImageMagick turns Quake3e's TGA
screenshots upside down on both renderers (converted with `-flip`);
fullscreen needs `in_nograb 0`.

### mpv (first run on the X200s, hw-int12, 2026-11-27)

Build g4vk-28f76f6dfd92. Application: mpv 0.34.1 with libplacebo 4.192.1,
the jammy packages (`apt install mpv ffmpeg`, 14 packages, no initramfs
rebuild). `--vo=gpu-next` does not exist in this version (0.35 added it),
so only `--vo=gpu`. Clip: ffmpeg `testsrc` 1280x720, 30 fps, 15 s, H.264
(libx264, yuv420p), software decoding. Windowed 1280x720 on `:0` (panel
50 Hz). Comparison: `--gpu-api=opengl --gpu-context=x11egl` on the
distribution's crocus. Command line: `mpv --no-config --no-audio
--vo=gpu --gpu-api=vulkan --gpu-context=x11vk <clip>`, under
`X200_VK=gen4 source ~/x200-mesa/x200-env.sh`.

| Run | g4vk (Vulkan) | crocus (OpenGL) |
|---|---|---|
| Device creation | with `VK_KHR_timeline_semaphore`; exit status 0 every run | exit 0 |
| Timed playback, 15 s | 434 frames counted at t = 14.47 s, 0 dropped, 0 VO drops, 0 delayed | 441 at t = 14.70 s, 0 dropped |
| `--untimed`, H.264 (decode-bound on the Core 2) | 425 frames in 9.76 s | 434 frames in 9.55 s |
| `--untimed`, raw-video clip of 240 frames (no decode cost), no vsync (`--vulkan-swap-mode=immediate` / `--opengl-swapinterval=0`), wall time including start-up, 2 runs | 2.85 / 2.94 s (about 84 fps) | 2.66 / 2.68 s (about 90 fps) |
| `--video-sync=display-resample --interpolation`, 300 frames | plays, 0 dropped, 5 delayed; the interpolation textures are not created ("texture dimensions exceed maximum texel buffer size", libplacebo's emulated format path), so no interpolation | not run |
| Screenshot `video` (rendered through the VO) | correct picture (colour bars, frame counter) | correct |
| Screenshot `window` (read back from the swapchain) | fails: libplacebo finds no memory type HOST_VISIBLE + HOST_CACHED for its download buffers ("No slab to serve request"), and direct rendering of decoded frames into mapped memory is disabled for the same reason | works |
| X screenshot of the window during playback (`import -window root`) | correct: colour bars, zone plate circle, gradient, frame counter, the same as crocus | correct |
| Error state, GPU HANG count | clear, unchanged after every run | clear, unchanged |

What works: playback, scaling to the window, colour conversion, the OSD
and presentation, at the clip's frame rate with no dropped frame.
Missing, both optional in Vulkan 1.1: a host-cached memory type (window
screenshots, zero-copy upload; mpv falls back to copies) and the texel
buffer size libplacebo wants for `--interpolation`. Neither shows in
normal playback.

### Profile of the vkmark shading gap (same session)

vkmark `shading` on g4vk against glmark2-es2 `shading` on the distribution
crocus, 800x600, IMMEDIATE / `vblank_mode=0`, frame time in ms:

| Scene | g4vk | crocus | difference |
|---|---|---|---|
| clear only | 2.132 | 2.500 | g4vk 0.37 faster |
| shading=gouraud | 4.525 | 3.788 | +0.74 |
| shading=phong | 5.88-5.95 | 5.08-5.18 | +0.80 |
| gouraud minus clear | 2.39 | 1.29 | +1.10 |
| phong minus clear | 3.75 | 2.58 | +1.17 |

Split of a phong frame: one application draw and two internal draws (the
load-op clears), two execbufs; the execbuf ioctl takes 0.07 ms per frame.
A system-wide `perf record` shows the CPUs 87 % idle for vkmark (vkmark
5.6 %, Xorg 2.4 % of the samples) and 88 % idle for glmark2 (glmark2 6.6
%, Xorg 3.4 %): both are GPU-bound, and neither recording, submission nor
the present path is where the time goes.

Shaders (`INTEL_DEBUG=vs,fs` on both, crocus with the shader cache off;
draw captures of the phong draw in `artifacts/hw-app1/prof/cap/`,
git-ignored):

| | g4vk | crocus |
|---|---|---|
| VS (vec4) | 51 instructions, 15 sends: 12 OWord Dual Block Read UBO pulls, rsq, inv, URB write; scheduler estimate 9312 cycles | 33 instructions, 3 sends (rsq, inv, URB write), uniforms pushed in CURBE; estimate 388 cycles |
| FS phong (SIMD16) | 99 instructions, 9 sends: one OWord Block Read of the UBO per thread, pow lowered to log + exp; estimate 1522 cycles | 88 instructions, 8 sends (two SIMD8 pow); estimate 1516 cycles |

What the data says: the gap is GPU time inside the model draw, about
1.1 ms per frame, the same in gouraud (trivial FS) and phong, so it sits in
the vertex stage: the VS reads its matrices with 12 dependent UBO pull
loads per thread where crocus has them in push constants. The FS costs
the same on both to within one send; g4vk's clear and present are already
faster than crocus's. Next item: push the VS UBO range into the CURBE (the
same work as the one-draw gap of the geometry round; done as "UBO range push": VS 33 instructions / 3 sends; on the X200s (hw-int8) shading
gouraud 220 to 268 fps, phong 169 to 191, crocus 264 / 196).

Counter caveat found on the way: with `G4VK_PERF=2` and command buffers
recorded once and submitted many times (vkmark), `draw_ns` is folded in at
every submission and includes the first-draw variant compiles (vkmark
phong: 3.8 ms "per draw", the 11 ms of compiles over three command
buffers), so it does not measure per-frame work there.
## Gap closure (gap-misc): open items 12, 16, 17 (verified on the X200s, hw-int10)

Verified on the X200s in hw-int10 (results at the end of this section). Commits: 7062bef (item 17), 9567162 (item 12),
c7dce90 (item 16), d8cac1f (validator tiers), 85adbe6 (`cfnote`), and
5881f7b (the simulator tests below), the fix of the null render target of
a redirected draw (S-11, below). The two intermediate commits 7062bef and
9567162 were each built on their own (exit 0, 0 warnings in
`vulkan_gen4`); they were not squashed. Every result below was taken in
one lock hold with a build of this tree and the driver hash checked
against the worktree (g4vk-00b9e4df5eaf for the final runs).

Host evidence:

* Build: 0 warnings in `vulkan_gen4`. `simtest`: PASS, 933 results
  (default, with the 7 gf- tests; 926 before them), and 926 with `G4VK_DEBUG=flattencf` at each of
  `G4VK_FLATTEN` = 3, 2, 1 (every variant of the corpus flattened at
  that level, compared with lavapipe in g4sim).
* Item 17, refused cases: the 139 dEQP-VK cases refused under the no-op
  shim before (graphicsfuzz, the low_resolution_z groups) ran again: the
  7 graphicsfuzz cases and `renderpass2.suballocation.low_resolution_z.
  fuzz.4` compile and draw; 5 stay refused for fragment storage writes
  (open item 14: `renderpass1...fuzz.15`, `renderpass{1,2}...
  fragment_shader.{atomics,image_store}`). `G4VK_DEBUG=cfnote` on the 7
  (IF / loop depth of the EU code; level; depth after):

  | case | before | level | after |
  |---|---|---|---|
  | cov-dfdx-dfdy-after-nested-loops | 10 / 36 | 2 | 2 / 8 |
  | cov-nested-loops-global-loop-counter-do-while-accumulate-float | 0 / 16 | 2 | 1 / 8 |
  | cov-nested-loops-set-struct-data-verify-in-function | 12 / 35 | 2 | 1 / 8 |
  | cov-optimize-phis-for | 1 / 11 | 2 | 0 / 8 |
  | cov-scaled-number-nested-loops-array-access | 0 / 10 | 2 | 1 / 8 |
  | cov-scaled-number-nested-loops | 1 / 10 | 2 | 1 / 8 |
  | cov-value-tracking-selection-dag-negation-clamp-loop | 17 / 1 | 1 | 15 / 1 |

* Item 17, simulator execution (g4sim against lavapipe, not only
  compiled): the dEQP captures of `cov-dfdx-dfdy-after-nested-loops` and
  `cov-nested-loops-set-struct-data-verify-in-function` replayed, 256 of
  256 pixels the expected red, 0 errors; the other 5 read their constants
  from a UBO, which tier 1 does not replay, so each of the 7 is also a
  corpus test with the same GLSL and its buffers as push constants
  (`sim/tests/shaders/gf-*.g4t`, written by `sim/gen-gf-tests.py`;
  `cov-scaled-number-nested-loops-array-access` runs 6912 innermost
  iterations per pixel and gets `step-limit: 50000000`, a key added to
  `g4sim replay` and `run-corpus.py`). The new corpus cases nest IF 17, 20
  and 32 deep (`cf-if17`, `cf-if20`, `cf-if32`, each also at forced
  levels 1 and 2), loops 9, 12 and 36 deep (`cf-loop9`, `cf-loop12`,
  `cf-loop36`), loops 9 with IF 17 (`cf-loop9-if17`) and a VS at IF 17
  (`cf-vs-if17`). `simtest --filter '^(cf-|gf-)'` with cfnote: 23 results, all Pass (16 cf-, 7 gf-).
* Item 12: `perfvfy vbstride` with `G4VK_DEBUG=checkrepack` (no-op shim):
  87 repacks checked (stride 2048 -> 12; 16 or 640 rows; non-indexed,
  indexed, instanced, indirect, offsets), 0 attribute mismatches, 0
  nonzero tail bytes, exit 0; with `checkrepack,checkdirty` no message.
  Under the validator shim: 65 captures, 58 draws, 0 findings.
* Item 16: `depthlayer` all 14 cases run with 0 refusals under the no-op
  shim (pixel values meaningless there). Validator (capture +
  `g4vk-batchcheck print`): in the fallback the application draw renders
  into the temporary at element 0 (hang-ref: draws 4-15 copy in, draw 16
  is the application draw, draw 18 the ds_write back into element 1;
  d32: draw 6 application, draw 8 copy-back); the one U-16 occurrence of
  each fallback case (hang-ref, lod1, nocolor, d32) is that copy-back
  ds_write, the internal path of the other U-16 waivers. Without
  annotations from the driver (P6) the stream does not tell it from an
  application FS, so `driver/ci/g4val-waivers.txt` waives U-16 by case
  for `depthlayer-*` and `renderpass2.suballocation.low_resolution_z.*`
  (host-verified only). With `xdepthlayer` (direct) U-16 HANG at the
  application draw (draw 3 or 4). `g4val-rules`: 92 passed, including
  "U-16 direct HANG, fallback clean".
* `validate.sh --tier quick` (modes A, B, E, N) with the new
  `driver/ci/validate/quick.txt` entries (the 7 graphicsfuzz cases, the
  low_resolution_z group of renderpass2, `perfvfy vbstride`, 7
  `depthlayer` cases): CLEAN (296 workloads, 32349 dEQP cases, 102662 draws per mode; 0 findings above WARN outside the waivers, 19360 waived of which 36 the two new U-16 lines; A/B DATA 6 EQUAL 290, A/N DATA 5 EQUAL 291, every new workload EQUAL; 0 crashes). The first run found S-11 HANG in `depthlayer-nocolor`: the null render target of a redirected draw kept element 1 of the real attachment; fixed (genX_draw_bindings.c), then CLEAN. Mode A with `checkdirty`: CLEAN (0 findings above WARN, 0 crashes).

Expected to pass on the X200s (confirmed in hw-int10 and removed from
`driver/ci/g4vk-gm45-fails.txt`): `dEQP-VK.graphicsfuzz.` +
`cov-dfdx-dfdy-after-nested-loops`,
`cov-nested-loops-global-loop-counter-do-while-accumulate-float`,
`cov-nested-loops-set-struct-data-verify-in-function`,
`cov-optimize-phis-for`, `cov-scaled-number-nested-loops-array-access`,
`cov-scaled-number-nested-loops`,
`cov-value-tracking-selection-dag-negation-clamp-loop`, and
`dEQP-VK.renderpasses.renderpass2.suballocation.low_resolution_z.fuzz.4`.

Before hw-int10 nothing of this had run on the GPU; the cf corpus is
still simulator-only.

Hardware list (about 30 minutes; `BASELINE=` a copy of the baseline):

1. `hw-group.sh <out> "cfdeep=dEQP-VK\.graphicsfuzz\.cov-(dfdx-dfdy-after-nested-loops|nested-loops-global-loop-counter-do-while-accumulate-float|nested-loops-set-struct-data-verify-in-function|optimize-phis-for|scaled-number-nested-loops-array-access|scaled-number-nested-loops|value-tracking-selection-dag-negation-clamp-loop)"`:
   7 Pass (7 "Fail" entries of the baseline become unexpected passes).
   Hang risk: the flattened loops; fence: the watchdog of hw-group.sh,
   and the GPU error state after the group.
2. `hw-group.sh <out> "lowresz=dEQP-VK\.renderpasses\.renderpass2\.suballocation\.low_resolution_z\..*"`:
   `fuzz.4` Pass (the measured hang of M6, now through the temporary),
   the others as the baseline (`fragment_shader.atomics`, `image_store`
   NotSupported/Fail as before). Hang risk: the redirect missing a draw;
   fence: the refusal in `emit_wm_unit` stays behind it.
3. `driver/tools/depthlayer`: `build.sh`, then `run.sh` (fallback, 14
   cases, every one rc=0 and hangs unchanged), then `run.sh --direct`
   (the experiment: hangs expected for some cases, one case per process,
   under the watchdog sysctls; record which cases hang). About 10 minutes.
4. `perfvfy vbstride` with `G4VK_DEBUG=checkrepack`: exit 0, every
   checkrepack line with 0 mismatches. Hang risk: none known (native
   stride of the temporary).

After every step: `/sys/class/drm/card0/error` and `dmesg | grep 'GPU
HANG'` (none expected except in step 3 `--direct`).

### Verification on the X200s (hw-int10, 2026-11-27)

Steps 1-4 on g4vk-eaab11965050 (main 429763e), one process per step under
the watchdog sysctls, fresh baseline copies; first contact before them
(vkcube, g4bench `draws 1000 same|ubo|pc|one`, `geom 1000` all eleven
cases, `mix 1000`): every run exit 0 except `geom vue5|vue6|vue6line`,
refused as on the hw-int9 build (exit 2); the eight drawable `geom` images
identical to hw-int9's; no hang, error state clear.

1. cfdeep: the 7 cases UnexpectedImprovement(Pass) (and
   `cov-optimize-phis-for-for-do-while-if-if`, matched by the regex,
   Pass); `cov-dfdx-dfdy-after-nested-loops` 16.9 s and
   `cov-nested-loops-set-struct-data-verify-in-function` 18.9 s per case,
   the others under 0.5 s. With `cfnote`, one process per case: 7 Pass,
   one flattening line each, the same as the host table above (fragment
   shaders; `dfdx` if 10 / loops 36 -> level 2, 2 / 8; ... ;
   `value-tracking` 17 / 1 -> level 1, 15 / 1). No hang.
2. lowresz: 60 Pass, `fuzz.4` UnexpectedImprovement(Pass), 2
   ExpectedFail (`fragment_shader.atomics`, `image_store`), 3 Skip. No
   hang.
3. depthlayer fallback: 14/14 exit 0, every drawn texel right (1048576,
   4096, 49152 or 262144 per case), no hang. Direct
   (`xdepthlayer`): 9 of 14 hang, the finding recorded under item 16
   (colour attachment bound + depth view at layer or level > 0 + FS
   computing depth); every hang GPU HANG ecode 4:1:fdfffffd, IPEHR
   0x02000002 (MI_FLUSH after the draw), INSTDONE 0xffffffff, INSTPS
   0x8011e025, the context reset by the kernel. After the pass vkcube
   and the fallback cases ran clean (the GPU recovered).
4. `perfvfy vbstride` with `checkrepack`: exit 0, 86 checkrepack lines,
   every one 0 attribute mismatches and 0 nonzero tail bytes; 0 of 4096
   pixels wrong; with `checkrepack,checkdirty` exit 0 and no message.

Guard for the flattening and the depth redirect in every compile and draw
path (g4vk-637f1328c18b, which differs only by the CURBE-reuse correction
and the vb_repack mask test; fresh copy of the old baseline, so the 8
entries show as UnexpectedImprovement; no other unexpected result):
`graphicsfuzz.*` 735 Pass + the 7 UnexpectedImprovement(Pass) + 7
ExpectedFail (the 7 compile Timeout entries, open item W4) / 8 Skip;
`draw.*` 1/4 239 Pass; `pipeline.monolithic.vertex_input.*` 1/4 779
Pass; `pipeline.monolithic.*depth*` 1/2 1117 Pass; `renderpasses.*` 1/8
2919 Pass + `low_resolution_z.fuzz.4` UnexpectedImprovement(Pass);
`glsl.*` 1/8 1990 Pass + 9 ExpectedFail (cube `texture_gather` entries
of the baseline). GPU HANG count unchanged after the direct pass (9, all
from it), error state clear after every group.

Baseline: the 7 graphicsfuzz entries and `low_resolution_z.fuzz.4`
removed (755 entries remain).

## Small frames and clears (perf-small; verified on the X200s, hw-int13, with one correction)

Round against the remaining cases where g4vk is behind crocus on the
X200s (hw-int10, ms per frame g4vk / crocus): `draws 1000 one` 0.308 /
0.276-0.297, `draws 10 same` 0.216 / 0.178-0.183, `draws 1000 pc` 1.525
against 1.279 under `noubopush` (open item 21), vkmark shading scenes
1-4 % (texture 318 / 321, blinn-phong 231 / 233, phong 192 / 196, cel
184 / 188, blur 92 / 95 fps). Verified on the X200s in hw-int13 (end of
this section); the correction is to the analysis of the small-frame gap,
which the hardware places in userspace CPU time, not on the GPU.

### Analysis

* Per-frame command stream, `INTEL_DEBUG=bat` under the no-op shim
  (g4bench, last batch of the run): `draws 1000 one` 480 bytes, 33
  commands (prologue, 4 MI_FLUSH, 4 PIPE_CONTROL, the clear draw and the
  application draw each with PIPELINED_POINTERS, BINDING_TABLE_POINTERS,
  URB_FENCE, CS_URB_STATE, CONSTANT_BUFFER, VERTEX_ELEMENTS,
  VERTEX_BUFFERS, 3DPRIMITIVE); crocus `gldraws` on the same shim 472
  bytes, 25 commands (no PIPELINE_SELECT prologue, no MI_FLUSH). `draws
  10 same` 696 bytes, 42 commands. The difference to crocus is 8 small
  commands, a few hundred GPU cycles at most: it does not explain the
  0.03 ms of the X200s, where the frame is mostly wait (draws 10, hw-int10:
  record 0.044, submit 0.030, wait 0.142 ms). The remaining small-frame
  gap is GPU-side or kernel-side (execbuffer with relocations, the
  render-area clear) and needs a hardware measurement to split; the
  switches below are the A/B levers for it. Correction (hw-int13, ftrace
  on the X200s): the gap is mostly userspace CPU between the wait's
  return and the next execbuffer (+0.025 ms), the rest kernel submit,
  GPU and wakeup (about 0.005 each); see "Split of the small-frame gap".
* Clears: every load-op clear is a driver draw (TRILIST, 6 vertices per
  rect, clear VS/FS, colour through CURBE). A rendering with a colour and
  a depth/stencil load-op clear drew two full-area rects, so the GPU
  filled the render area twice per frame: one draw with its state is 120
  bytes of batch, 444 bytes of state and 10 relocations per frame (`G4B_DEPTH=1
  fill 800 600 0 flat`: 464 / 1076 against 344 / 632 bytes merged). crocus
  clears colour with blorp (one RECTLIST) and depth with util_blitter.
* Program lookup: each recording dropped the whole program signature
  cache, so the per-frame clear did a full lookup (4 variant lookups,
  0 signature hits in `draws 10 same`).
* Open item 21: see "Adaptive UBO push"; the model did not count the CURBE
  rewrite that each push-constant change costs under the push.
* vkmark shading: the profile ("Profile of the vkmark shading gap")
  shows two internal draws per frame, the colour and the depth load-op
  clears of the 800x600 pass, beside the one model draw. With the VS
  matrices pushed (hw-int8) what is left is GPU time in the FS (99
  against 88 instructions for phong, `pow` lowered to log + exp, which
  stays) and in the clears; the clear merge is the change of this round
  that reaches those scenes.

### Changes (each with a G4VK_DEBUG switch for A/B)

| change | switch (undo) | effect on the host |
|---|---|---|
| The adaptive UBO push adds `UBO_ADAPT_REWRITE_NS` (300 ns, from the hw-int10 record+submit difference of `pc`) per small draw with changed push constants since the last step | `nopcrewrite` (37) | `draws 1000 pc` pulls (55000 / 55000, 1 switch): 0.061 ms, equal to `noubopush` 0.061, against 0.079 |
| Depth/stencil load-op clears go into the first colour clear's draw (one fill of the area); in `vkCmdClearAttachments` too when one entry has depth/stencil aspects | `noclearmerge` (38) | `G4B_DEPTH=1` frames: 1 internal draw instead of 2, batch 344 instead of 464 bytes, state 632 instead of 1076, relocations 18.5 instead of 28.5 per frame |
| The internal program-cache entry survives the reset of a recording (it names only device-owned objects) | `noprogkeep` (40) | `draws 10 same`: 54 signature hits per 55 frames, 4.3 instead of 8.2 variant lookups per frame |
| Experiment, off by default: load-op clears of whole single-sampled linear or X-tiled 16/32-bit colour levels (not sRGB, same texel size as the view, up to 8 layers, no depth/stencil clear in the rendering) as `XY_COLOR_BLT`, MI_FLUSH before the first fill and after each one | `xbltclear` (39) enables | `draws 1000 one`: 376 bytes / 28 commands instead of 480 / 33, no internal draw, 516 bytes of state less; `fill 256 256 0 flat` a 48-byte batch (5 commands) |
| Release build: `-Wmaybe-uninitialized` in `g4vk_cmd_buffer.c` fixed (pointers initialised; no behaviour change) | - | `--buildtype release --driver-only` builds with zero warnings in `vulkan_gen4` (2 before) |

g4bench `G4B_DEPTH=1` (D24S8) / `2` (X8_D24) adds a load-op-cleared,
untested depth attachment to the draws, fill and geom passes, the frame
shape of vkmark.

### Host numbers (no-op shim, record+submit, ms per frame, median of 5-7 runs of the per-run minimum)

| case | default | noclearmerge,nopcrewrite(,noprogkeep) | noubopush | xbltclear |
|---|---|---|---|---|
| draws 10 same | 0.006 | 0.006 | 0.006 | 0.005 |
| draws 1000 one | 0.006 | 0.006 | 0.006 | 0.005 |
| draws 1000 same | 0.024 | 0.024 | 0.022 | 0.023 |
| draws 1000 pc | 0.060 | 0.077-0.079 | 0.061 | 0.060 |
| draws 1000 ubo | 0.117 | 0.115 | 0.109 | 0.116 |
| fill 256 256 0 flat | 0.004-0.005 | 0.005 | 0.008 | 0.003 |
| G4B_DEPTH=1 fill 800 600 0 flat | 0.005-0.009 | 0.006 | 0.008 | 0.005 |
| G4B_DEPTH=1 draws 10 same | 0.006 | 0.007 | 0.006 | 0.006-0.010 |
| mix 1000 | 0.161 | 0.161 | 0.151 | 0.161 |

The host CPU is 7-10x faster than the Core 2 and the shim does no GPU
work, so only the `pc` row is beyond noise; the clear merge and
`xbltclear` act on GPU fill, which the shim does not measure.

Release build type (`build-mesa.sh --buildtype release --driver-only`,
-O3, NDEBUG; the deployed builds are debugoptimized, -O2 with asserts),
same tree, interleaved, ms per frame debugopt / release: draws 10 same
0.006 / 0.005, draws 1000 one 0.006 / 0.006, same 0.023 / 0.018, pc
0.060 / 0.053, ubo 0.113 / 0.096, tex 0.144 / 0.124, mix 1000 0.156 /
0.137, geom 1000 phong 0.006 / 0.006: 12-22 % less CPU time in the
1000-draw cases, nothing measurable in the small frames. The library is
an experiment build (`...-EXPERIMENT-release-core2.so`), not deployed.

### Verification on the host

Driver tree g4vk-b425a038f212 (the commits of this round; the same hash
was built, gated and measured):

* Zero warnings in `vulkan_gen4` (debugoptimized). Release build type: zero warnings in `vulkan_gen4` (first attempt stopped at a meson clock-skew error in a fresh build directory, the retry built).
* simtest PASS (expected by baseline 0, outside 0).
* shim-gate PASS.
* g4val quick tier (A, B, E, N): default CLEAN, `--debug-a checkdirty`
  CLEAN (0 findings above WARN outside the waivers each).
  `--debug-a xbltclear`: 0 findings above WARN, no B-01, B-02, B-05 or
  B-06 finding anywhere (the BLT clears pass the BLT/3D mixing rules); the
  verdict is DIFF only because `--debug-a` switches modes A and E alone,
  so the A/B and A/N stream comparisons see BLT fills against clear draws
  (95 and 96 workloads, those with whole-level load-op colour clears:
  `clear`, `blend`, `pimage`, `rp`, `vi`, `sampler`, `depthlayer` and others); the extra WARN counts (O-15, S-10) are
  the A2 reruns those differences trigger, same rules and sites. No
  separate validator workload: the mode runs every quick-tier workload
  with a load-op clear through the BLT path.
* g4bench toggle classes (every class, `draws 10 same`, `draws 1000
  one`, `draws 1000 pc`, `fill 256 256 0 flat`, `G4B_DEPTH=1 fill
  800 600 0 flat`, `G4B_DEPTH=1` and `2` `draws 10 same`) in
  default, checkdirty, xbltclear, xbltclear+checkdirty, noclearmerge and
  noprogkeep+checkdirty: all runs clean, no checkdirty message.
* Counters (`G4VK_PERF`, 55 frames) as in the tables above; `mix
  1000` and `draws 1000 ubo`/`same` unchanged by the clear merge
  (no depth attachment there).
* Not done on the host: a callgrind profile of the small frames (valgrind
  would not install in the slot container) and crocus batch dumps beyond
  the one of the analysis.

### Expected effect on the X200s

* `draws 1000 pc`: from 1.525 to the `noubopush` level (about 1.28 ms),
  closing open item 21. `draws 10 same` now pulls (one push-constant
  change per frame); hw-int10 measured both variants equal there.
* vkmark (every frame clears an 800x600 colour and depth attachment): one
  full-area clear pass less per frame. Not measured on Gen4.5; from a flat
  blended 1280x800 layer at 1.66 ms (perf baseline), an unblended 800x600
  depth/stencil pass is estimated at 0.3-0.6 ms per frame, more than the 0.03-0.1 ms of the vkmark gaps (3 fps at 318 fps is
  0.03 ms, 4 fps at 192 is 0.11 ms). `noclearmerge` gives the A/B.
* `draws 10 same`, `draws 1000 one`: the CPU part shrinks by the program
  lookup of the clear (a few microseconds on the Core 2); the GPU part
  is unchanged by default. `xbltclear` tests whether a BLT fill of the
  colour target is cheaper on the GPU than the clear draw (the 2D engine
  writes the X-tiled target without the 3D pipeline); the expected
  outcome is open in both directions.
* Hang risk: only `xbltclear` adds a new command mix (BLT between 3D
  draws in one batch). It is off by default; every check runs before the
  first command (linear or X tiling, 16/32 bpp, pitch and coordinate
  limits of `blt_surf_ok`, the same as the `vkCmdClearColorImage` BLT
  fill already verified on the X200s), and an MI_FLUSH stands before the
  first fill and after each one (validator B-05). A hang under
  `xbltclear` is reported as a refusal of the switch, not left reachable.

### Hardware list (perf-small)

(Run in hw-int13, all five steps; results below the list.)

Build g4vk-b425a038f212 as current (debugoptimized), plus the release
experiment library through `LD_LIBRARY_PATH`. Environment as in hw-int10
(`source ~/g4vk-test/perf/g4bench/env.sh gen4`, `DISPLAY=:0`, screen
unblanked); g4bench rebuilt from this tree (`VK_INC=~/g4vk-test/verify-hand/inc
./build.sh`, it has `G4B_DEPTH`). After each step `/sys/class/drm/card0/error`
and `dmesg | grep -c "GPU HANG"`.

1. g4bench, 5 interleaved runs per mode, 300 frames, min and median:
   `draws 1000 pc`, `draws 10 same`, `draws 1000 one`, `draws 1000 same`,
   `draws 1000 ubo`, `fill 800 600 0 flat`, `G4B_DEPTH=1 fill 800 600 0
   flat`, `G4B_DEPTH=1 draws 10 same`, modes default, `nopcrewrite`,
   `noubopush`, `noclearmerge`, `noprogkeep`. Expected: `pc` default
   about 1.28 (= `noubopush`) against 1.525 under `nopcrewrite`; `G4B_DEPTH=1`
   cases faster than under `noclearmerge` by one 800x600 depth/stencil
   pass (estimate 0.3-0.6 ms); the other rows unchanged within noise
   (`draws 10 same` 0.216, `draws 1000 one` 0.308).
2. Same cases with `G4VK_DEBUG=xbltclear` (after step 1, alone, error
   state checked after every case): images equal to default (g4bench
   image dump), frame time against default. Only experiment with a new
   command mix (XY_COLOR_BLT between 3D draws in one batch, fenced by
   MI_FLUSH before and after, linear or X-tiled 16/32-bit targets only,
   the same checks as the `vkCmdClearColorImage` BLT fill). If it hangs:
   record the error state, leave the switch off; nothing else uses it.
   Then the CTS groups that reach it, with the switch, against the
   baseline: `renderpasses.*` 1/8, `draw.renderpass.*`, `api.image_clearing.*`.
3. vkmark (IMMEDIATE, default scene list) default / `noclearmerge`, one
   run each, then 3 runs of `shading` and `texture`: expected default
   ahead of `noclearmerge` by the clear pass; target crocus (texture 321,
   blinn-phong 233, phong 196, cel 188, blur 95 fps).
4. Release experiment library (`/out/libvulkan_intel_gen4-...-EXPERIMENT-release-core2.so`
   copied to a private directory, prepended to `LD_LIBRARY_PATH`): step 1
   default only, interleaved with the debugoptimized library. Expected:
   record time of the 1000-draw cases 12-22 % lower, small frames and
   vkmark unchanged (GPU-bound).
5. Regression guard: `api.image_clearing.*`, `renderpasses.*` 1/8,
   `draw.*` 1/4, `pipeline.monolithic.*depth*` 1/2 against a fresh copy of
   the baseline (clear merge and the kept program entry); 0 unexpected
   results, HANG count unchanged.

Baseline: unchanged (no conformance result is expected to move; host
gates show none).

### Verification on the X200s (hw-int13, 2026-11-27)

Build g4vk-155a4a3a6f5d (integrate 979c1e3: main plus every finished
round, this one included), zero warnings in `vulkan_gen4`, `simtest`
PASS (943); deployed as `current`. Release experiment library of the same
tree (`--buildtype release --driver-only`, zero warnings in
`vulkan_gen4`) through a private `X200_PREFIX` whose `lib/` holds it;
A/B against g4vk-28f76f6dfd92 (hw-int12) the same way. The library each
run loaded was checked: `LD_DEBUG=libs` for g4bench and vkmark (per
mode, sha256 of the loaded file), `/proc/<pid>/maps` for every Quake3e
run. GPU HANG count 10 at the start (9 from hw-int10's deliberate
experiment, 1 from hw-int12), unchanged to the end; error state clear
after every step.

First contact: vkcube rc 0; g4bench `draws 1000 same` 0.438-0.444 ms,
image identical to hw-int12; vkmark 294 (hw-int12: 276); Quake3e
640x480 timedemo 264.6 fps (hw-int12: 251), no driver message.

g4bench, ms per frame, median of 5 interleaved runs (100 frames, 1000 for
`draws 10`, 300 for `fill`), counters off, `G4B_SETS=2` as in hw-int10:

| case | default | nopcrewrite | noubopush | noclearmerge | noprogkeep | release | 28f76f6dfd92 |
|---|---|---|---|---|---|---|---|
| draws 1000 pc | 1.295 | 1.528 | 1.274 | 1.283 | 1.291 | 1.276 | 1.524 |
| draws 1000 same | 0.441 | 0.436 | 0.427 | 0.435 | 0.442 | 0.405 | 0.439 |
| draws 1000 ubo | 1.332 | 1.331 | 1.272 | 1.325 | 1.325 | 1.305 | 1.347 |
| draws 1000 one | 0.305 | 0.305 | 0.305 | 0.306 | 0.305 | 0.300 | 0.306 |
| draws 1000 tex | 1.703 | 1.695 | 1.542 | 1.700 | 1.697 | 1.584 | 1.729 |
| draws 10 same | 0.213 | 0.213 | 0.212 | 0.213 | 0.216 | 0.207 | 0.216 |
| fill 800 600 0 flat | 0.736 | 0.736 | 0.738 | 0.736 | 0.746 | 0.734 | 0.745 |
| `G4B_DEPTH=1` fill 800 600 0 flat | 0.745 | 0.745 | 0.744 | 1.126 | 0.750 | 0.738 | 1.120 |
| `G4B_DEPTH=2` fill 800 600 0 flat | 0.747 | 0.744 | 0.745 | 1.121 | 0.749 | 0.740 | 1.121 |
| `G4B_DEPTH=1` draws 10 same | 0.219 | 0.219 | 0.217 | 0.294 | 0.221 | 0.215 | 0.295 |
| `G4B_DEPTH=2` draws 10 same | 0.218 | 0.221 | 0.218 | 0.307 | 0.220 | 0.214 | 0.297 |
| `G4B_DEPTH=1` draws 1000 one | 0.312 | 0.308 | 0.309 | 0.381 | 0.314 | 0.306 | 0.373 |
| geom 10000 phong | 2.250 | 2.248 | 2.364 | 2.250 | 2.257 | 2.246 | 2.255 |
| mix 1000 | 1.823 | 1.827 | 1.724 | 1.823 | 1.826 | 1.786 | 1.841 |

* Open item 21 closed: `pc` 1.295 against 1.274 under `noubopush`
  (0.25 ms before; `nopcrewrite` 1.528 = the hw-int12 build's 1.524).
  Record time 0.620 against 0.835 ms, submit 0.052 against 0.125.
* Clear merge: a frame with a load-op-cleared depth attachment costs
  0.38 ms less at 800x600 (1.126 -> 0.745, inside the 0.3-0.6 ms
  estimate), 0.075-0.09 ms less in `draws 10 same` and 0.07 in `draws
  1000 one`; with a D24S8 or an X8_D24 attachment a frame now costs what
  the colour-only frame costs plus about 0.01 ms. One internal draw per
  frame instead of two (counters), 33 instead of 45 relocations in the
  `draws 10` frame.
* Kept program entry: 0.003-0.010 ms less record time in every small
  frame (`draws 10 same` 0.213 against 0.216, fill 0.736 against 0.746);
  4 instead of 8 variant lookups per frame.
* No switch costs in any case: the largest difference against default in
  the wrong direction is 0.005 ms (`same`, `nopcrewrite` 0.436), inside
  the run-to-run spread of that case (0.434-0.444).
* `noubopush` is still ahead of default for `same`, `ubo`, `tex` and `mix`
  (0.014-0.16 ms) and behind for the large draws (`geom 10000 phong`
  +0.11): as in hw-int10, not part of this round. `tex` reads 1.70 in
  both of today's builds against 1.62 in hw-int10 (g4vk-637f1328c18b,
  same `G4B_SETS=2`); the g4bench binary is not the cause (hw-int12's
  binary 1.708, this tree's 1.698 on the same build). It came in between
  hw-int10 and hw-int12, not with this round. Explained in hw-int14 (see
  "draws 1000 tex: code placement" below): instruction-cache misses of
  that link layout, not more work.

Counters and images (`G4VK_PERF=1`, one run per case and mode, 14 cases):
the 84 images of the six other modes are identical to default.

vkmark (IMMEDIATE, 800x600, default scene list, 3 runs interleaved,
median fps), against glmark2-es2 on the distribution's crocus (23.2.1)
run in the same session:

| scene | default | noclearmerge | release | crocus (glmark2-es2 scene) | ahead |
|---|---|---|---|---|---|
| vertex (device-local / not) | 363 / 363 | 320 / 322 | 363 / 363 | 317-320 (build) | g4vk +13 % |
| texture (aniso 0 / 16) | 358 / 351 | 316 / 311 | 356 / 350 | 320-324 (nearest, linear, mipmap) | g4vk +11 % |
| shading gouraud | 295 | 266 | 295 | 264 | g4vk +12 % |
| shading blinn-phong-inf | 252 | 231 | 252 | 234 | g4vk +8 % |
| shading phong | 206 | 192 | 205 | 196 | g4vk +5 % |
| shading cel | 197 | 183 | 197 | 189 | g4vk +4 % |
| effect2d edge | 202 | 201 | 201 | 172 | g4vk +17 % |
| effect2d blur | 92 | 91 | 92 | 95 | crocus +3 % |
| desktop | 241 | 241 | 241 | - (different scene) | - |
| cube / clear | 443 / 469 | 443 / 469 | 443 / 469 | - | - |
| score | 294 | 275 | 294 | - | - |

The clear merge is the gain of every scene that renders a 3D model with
a depth attachment (+10 to +14 % on vertex, texture and the shading
scenes; the 2D effect, desktop, cube and clear scenes are unchanged).
Before this round g4vk was behind crocus in texture, blinn-phong, phong,
cel and blur; now only in blur.

Quake3e timedemo (fps; library checked per run), default / release,
against crocus from hw-app1 (same demo, not rerun in this session):

| configuration | default | release | crocus | ahead |
|---|---|---|---|---|
| 640x480 windowed (3 runs) | 266.2, 266.2, 265.7 | 267.2, 266.6, 266.6 | 201.3 | g4vk +32 % (release +0.3 %) |
| 1440x900 windowed (2 runs) | 74.6, 74.6 | 74.6, 74.6 | 55.9 | g4vk +33 % |

(hw-int12: 251 and 69.8; the clear merge also reaches Quake3e, whose
passes clear colour and depth.)

#### Split of the small-frame gap

Same-day crocus (`gldraws`, off-screen pbuffer and FBO, `glFinish` per
frame; median of 5): `draws 10 same` 0.177 (distribution) / 0.182 (the
deployed build's crocus) against g4vk 0.213; `draws 1000 one` 0.280 /
0.297 against 0.305. Neither side presents: both benchmarks render
off-screen and wait for the frame, so the present path (DRI3 flip or
copy) plays no part in these numbers.

Per frame, ftrace of 300-frame runs (`sys_enter/exit_ioctl`,
`i915_request_add`, `dma_fence_signaled`, `irq_handler_entry`), median of
the last 250 frames, ms; crocus is the distribution's:

| segment | g4vk draws 10 | crocus draws 10 | g4vk draws 1000 one | crocus draws 1000 one |
|---|---|---|---|---|
| frame period | 0.217 | 0.178 | 0.301 | 0.285 |
| user CPU: wait return to execbuffer entry (record, submit, fence reset) | 0.052 | 0.0275 | 0.053 | 0.026 |
| execbuffer entry to `i915_request_add` (kernel submit, relocations) | 0.021 | 0.016 | 0.022 | 0.017 |
| `i915_request_add` to fence signalled (GPU, ring start, interrupt) | 0.131 | 0.126 | 0.198 | 0.205 |
| fence signalled to wait return (wakeup) | 0.017 | 0.010 | 0.023 | 0.027 |
| work after the execbuffer, before the wait (overlaps the GPU) | 0.003 | 0.015 | 0.003 | 0.016 |

ioctls per frame (strace, difference of a 100- and a 300-frame run):
g4vk 1 EXECBUFFER2, 1 SYNCOBJ_WAIT, 1 SYNCOBJ_RESET, 2 GEM_BUSY; crocus 1
EXECBUFFER2, 1 SYNCOBJ_WAIT, 1 SYNCOBJ_CREATE and DESTROY, 4 SET_DOMAIN
(strace names them MADVISE), 2 GEM_BUSY. One execbuffer and one request
per frame on each side; the g4vk batch has 4 MI_FLUSH per frame
(`mi_flushes`), the crocus batch none.

Where the 0.039 ms of `draws 10 same` are: 0.025 user CPU before the
submit (g4bench: record 0.042, the user part of vkQueueSubmit about
0.006, vkResetFences and the BO-cache busy checks about 0.004; crocus
builds and submits the same frame in 0.0275 in all), 0.005 kernel submit
(12 objects and 33 relocations per execbuffer), 0.005 GPU (the extra
MI_FLUSHes and state of the batch) and 0.007 wakeup. In `draws 1000 one`
the GPU part is 0.007 shorter on g4vk and the gap is the same user CPU
(+0.027) and kernel submit (+0.005). The GPU is not where the
small-frame gap is; the lever is the CPU path that records and submits a
frame (about 0.05 ms on the Core 2 against 0.027 for crocus), which the
release build shortens by about 0.004 (`draws 10 same` 0.207).

#### Correctness (g4vk-155a4a3a6f5d)

| Check | Result |
|---|---|
| g4bench `run-toggle.sh` (54 classes, each with its nodirty, nocache, noshare and noubopush modes), caller in default, `noclearmerge`, `noprogkeep`, `nopcrewrite`, `checkdirty` | 54 of 54 the same in each; the cache images of the five runs identical to each other and to hw-int12's (54, 0 differ); 0 checkdirty messages |
| g4bench `run-bindcache.sh`, the same five modes | 16 of 16 in each; 32 images identical across the modes and to hw-int12's |
| g4bench perf cases (14, `G4B_DEPTH` ones included) | images of the six other modes identical to default (84) |
| perfvfy ksweep (x2), vbstride, threads, multidev, heapfull, pingpong, wsi, views, depthfilter, samplers; ksweep and vbstride under `checkdirty` | all rc 0, 0 failures, 0 checkdirty messages; depthfilter output identical to hw-int11's and to hw-int12's rerun, samplers and views identical to hw-int12's |
| CTS, fresh copy of the 314-entry baseline: `api.image_clearing.*` full | 13404 Pass / 32232 Skip (475 s) |
| `renderpasses.*` 1/8 | 2920 Pass (hw-int10: 2919 + `fuzz.4`, passing since gap-misc) |
| `draw.*` 1/4 | 239 Pass |
| `pipeline.monolithic.*depth*` 1/2 | 1124 Pass (hw-int10: 1117) |
| `pipeline.monolithic.push_constant.*` | 25 Pass + 1 ExpectedFail (`graphics_pipeline.overwrite`, baseline) |
| `ubo.*` 1/4 | 551 Pass |
| Error state, GPU HANG count | clear after every step; 10 throughout |

#### `xbltclear` (experiment, hardware list step 2)

One process per case under the watchdog sysctls, error state after each:
no hang, error state clear throughout; the images of fill 256x256 and
800x600, `draws 10 same`, `draws 1000 one`, `draws 1000 same` and the
`G4B_DEPTH=1` fill and `draws 10` cases are identical to default
(`blt_clears` 55 or 105 per run where the BLT path applies, none with a
depth attachment, as designed). Frame time, ms, median of 5 interleaved
runs, default / `xbltclear`: `draws 10 same` 0.213 / 0.249, fill 800 600
0 flat 0.737 / 0.808, `draws 1000 one` 0.304 / 0.309, fill 256 256 0 flat
0.200 / 0.195. CTS with the switch (environment of `deqp-vk`), fresh
baseline copy: `api.image_clearing.*` 1/2 6675 Pass,
`draw.renderpass.*` 1/4 239, `renderpasses.*` 1/16 1448; 0 unexpected, no
hang. Result: the BLT fill is correct and safe on the X200s but slower
than the clear draw at 800x600 and in the 256x256 frames with draws
(equal within the spread for the bare 256x256 clear); the cost was not
split further (the BLT fill itself against the MI_FLUSH before and after
it). The switch stays off; it is not the answer to the crocus lead on the bare clear.

#### Release build type

The release-type library of the same tree (`-O3`, `NDEBUG`, assertions
off) against the deployed debugoptimized one (`-O2 -g`, assertions on),
interleaved in every run above: g4bench faster in every case, by 1-3 %
in the small frames (`draws 10 same` 0.207 / 0.213, `one` 0.300 /
0.305), 2-8 % in the 1000-draw cases (`same` 0.405 / 0.441, `tex` 1.584
/ 1.703, `ubo` 1.305 / 1.332, `mix` 1.786 / 1.823, `pc` 1.276 / 1.295;
the host estimate was 12-22 % of the CPU part, which is about half of
these frames); vkmark equal (score 294 / 294, every scene within 2 fps,
0.6 %, inside the run spread); Quake3e equal (640x480 266.6 / 266.2,
1440x900 74.6 / 74.6). CTS guard with the release library (loaded file
checked in the `deqp-vk` process), fresh baseline copy, fractions reduced
to fit the session: `api.image_clearing.*` 1/4 3303 Pass,
`renderpasses.*` 1/16 1448, `draw.*` 1/4 239,
`pipeline.monolithic.*depth*` 1/4 567, `push_constant.*` 25 + 1
ExpectedFail, `ubo.*` 1/8 268, `glsl.*` 1/16 987 Pass; 0 unexpected
results, no hang. Verdict: the release build type is faster or equal
everywhere measured and correct in the guard; the shipped build type is
the lead's change (not made here).

#### Who is ahead (every benchmark of this session)

| benchmark | g4vk default | g4vk release | crocus (same day; distribution / deployed build) | ahead |
|---|---|---|---|---|
| draws 1000 same (ms) | 0.441 | 0.405 | 0.457 / 0.497 | g4vk release, then g4vk default |
| draws 1000 pc (ms; crocus `uni`, one uniform per draw) | 1.295 | 1.276 | 1.872 / 1.745 | g4vk (both) |
| draws 1000 ubo (ms; crocus `uni`) | 1.332 | 1.305 | 1.872 / 1.745 | g4vk (both) |
| draws 1000 one (ms) | 0.305 | 0.300 | 0.280 / 0.297 | crocus (distribution); the deployed build's crocus level with g4vk release |
| draws 1000 tex (ms) | 1.703 | 1.584 | 2.312 / 2.556 | g4vk release, then g4vk default |
| draws 10 same (ms) | 0.213 | 0.207 | 0.177 / 0.182 | crocus |
| fill 800 600 0 flat (ms; a bare load-op clear) | 0.736 | 0.734 | 0.682 / 0.690 | crocus |
| `G4B_DEPTH` cases, geom 10000 phong, mix 1000 | table above | 0.004-0.04 ms ahead of default | no `gldraws` equivalent | - |
| vkmark vertex, texture, shading (4), edge | vkmark table | equal to default | glmark2-es2 | g4vk (default = release) |
| vkmark blur | 92 | 92 | 95 | crocus |
| Quake3e 640x480 / 1440x900 (fps) | 266 / 74.6 | 267 / 74.6 | 201.3 / 55.9 (hw-app1) | g4vk (release = default) |

g4vk is behind crocus in four places: `draws 10 same` (0.036 ms, the CPU
path of the frame), `draws 1000 one` (0.025 against the distribution's
crocus), the bare 800x600 clear (0.05 ms: a clear draw against the blorp
RECTLIST of crocus; `xbltclear`, meant for this case, is slower still)
and vkmark blur (3 %).

Defaults after the measurements: `nopcrewrite`, `noclearmerge` and
`noprogkeep` stay off (each change gains on the X200s and costs nowhere),
`xbltclear` stays off (slower). Baseline unchanged (314 entries; no
conformance result moved). Laptop time about 65 minutes.

#### draws 1000 tex: code placement (hw-int14)

Bisect over the builds still installed on the X200s, one private prefix
per build (loaded library checked), the hw-int13 g4bench binary,
`G4B_SETS=2`, 5 interleaved runs, median ms/frame:

| build | round | tex | record | same |
|---|---|---|---|---|
| 637f1328c18b | hw-int10 (gap-misc, ubopush2) | 1.619 | 1.097 | 0.439 |
| f682315a0949 | gap-tex | 1.616 | 1.094 | 0.439 |
| c1ae3efc46b5 | gap-tex + row F | 1.608 | 1.087 | 0.445 |
| a0d990e158b5 | gap-rest2 (96 sampler entries, header pointer, deferred submit) | 1.635 | 1.114 | 0.441 |
| f67d9500b981 | a0d9 + FS spilling off (compiler only) | 1.705 | 1.180 | 0.439 |
| 28f76f6dfd92 | a0d9 + kernel size bound | 1.707 | 1.183 | 0.443 |
| 155a4a3a6f5d | perf-small | 1.704 | 1.181 | 0.440 |
| a09ea26d6586 | gap-tex2 | 1.618-1.630 (first contact) | 1.10 | 0.438-0.445 |

The step is between a0d9 and f67d, which differ only in the compiler
configuration (no draw-path code), and it goes away again with gap-tex2.
The `G4VK_PERF` counters of a0d9 and f67d are identical (samplers emitted
105 / reused 104790 / shared 105, state 122860 bytes, batch 5086032
bytes per 105 frames, the same binding, surface and program counts); 155a
differs only by the item-21 change. The whole difference is in
`record` (CPU). `perf stat` (user space, 300 frames, 3 runs each):
instructions 1.016-1.048 G in every build, cycles 612-632 M on a0d9, a09e
and a1e7 against 645-662 M on f67d and 155a, L1 instruction-cache misses
1.07-1.23 M against 3.30-3.49 M; iTLB, branch and data-cache misses equal.
So the gap-rest2 candidates (sampler classes, 96-entry accounting, header
pointer, deferred submit) do not cost here: the same work ran from a link
layout whose hot record functions conflict in the 32 KiB L1 instruction
cache of the Core 2. No driver change. The release-type library is not
affected (1.589 ms, 0.87-0.96 M misses). Open performance note: the record
path is sensitive to code placement by about 5 % of `draws 1000 tex`;
grouping the hot record functions (section attributes or a linker
ordering) would make it stable; not done.

#### Release build type: broader CTS pass (hw-int14)

The release-type library of g4vk-a09ea26d6586 (driver-only experiment
build, `-O3 -DNDEBUG`, sha256 641c7c4e25b3) through a private prefix whose
`lib/` holds it; the loaded file was checked in the `deqp-vk` process of
every group. Fresh copy of the 314-entry baseline:

| group | fraction | result | debugoptimized, same fraction |
|---|---|---|---|
| `api.*` | 1/8 | 6998 Pass + 1 Warn / 26560 Skip | (not run at 1/8) |
| `pipeline.*` | 1/32 | 1823 Pass + 2 ExpectedFail | (not run at 1/32) |
| `glsl.*` | 1/8 | 1999 Pass | 1999 (hw-int12) |
| `texture.*` | 1/8 | 644 Pass | 644 (hw-int12) |
| `renderpasses.*` | 1/16 | 1448 Pass | 1448 (hw-int12, hw-int13) |
| `binding_model.*` | 1/8 | 1663 Pass + 11 ExpectedFail | the same (hw-int12) |
| `draw.*` | 1/4 | 239 Pass | 239 (hw-int12, hw-int13) |
| `spirv_assembly.*` | 1/16 | 109 Pass | (not run at 1/16) |
| `synchronization.*` | 1/16 | 135 Pass | 135 (hw-int12) |
| `ubo.*` | 1/4 | 551 Pass | 551 (hw-int13) |
| `image.*` | 1/16 | 787 Pass + 2 ExpectedFail | (not run at 1/16) |

No unexpected result, no hang, error state clear. The one Warn,
`api.object_management.alloc_callback_fail.pipeline_layout_empty`, is the
same on the debugoptimized build (rerun three times on each, interleaved:
Warn every time),
so not a build-type difference. With the perf-small numbers (release
faster or equal everywhere) the release build type stays recommended for
shipping (the lead's change).

Assertions off. The asserts of the driver (about 40 in vulkan_gen4,
outside the simulator and validator) check internal invariants; none of
them is the only guard against a GPU hang. The case of hw-int9 was not a
driver assert but genxml's field-range assert (`genX_helpers.h`,
`#ifndef NDEBUG`): with NDEBUG a value too large for a state field wraps
silently. The fields that a shader or the application can drive out of
range have explicit runtime checks that hold in both build types:
VS/CLIP/SF GRF Register Count above 128 GRFs (`compute_layouts`,
"a CLIP or SF kernel needs more than 128 registers"), CURBE above 32
units and VUE/URB entries beyond the `urb_limits` table ("the VUE or the
constants do not fit in the URB"; the asserts in the CLIP and CURBE
emission behind it are backed by these refusals and by `MIN2` clamps),
scratch above 2 MiB per thread (`variant_get`, "cannot allocate ...
scratch"), kernels beyond the 16-bit jump counts (open item 22: long jumps
rerouted by elk patch 0009, and any jump that still misses its structural
target refused at creation by `jump_mismatch`), mask-stack depth (refused or flattened, item 17), binding table
entries and sampler counts (`MIN2` clamps in VS_STATE/WM_STATE), and the
UBO range push (`continue` after the assert). The hang fences of the
hardware facts (cube/array shadow compare, logic ops on non-UNORM targets,
computed depth into layers, spilled kernels) are all runtime lowerings or
refusals. elk's own asserts (for example the jump-target checks in
`elk_eu_emit.c`) are also gone in release. The one known hang behind them
(a backward jump beyond the signed 16-bit Jump Count, stored truncated) was
fenced by a kernel size bound until the gap-bigkernel round; since then
the fence is the driver's `jump_mismatch` check (`g4vk_shader.c`): every VS
and FS jump of the generated code is compared with its structural target
after elk patch 0009 has rerouted the long ones, and a kernel with a
mismatch is refused (no override since the refactor round).
It is ordinary code, not an assert, so it is in the release build.

Re-checked on the release build of g4vk-b7fcfef7dea3 (hw-release, the
shipped build type since then): every refusal or lowering of the list
above is a runtime check, and its message string is present in the
release `libvulkan_intel_gen4.so` (sha256 b81aaf87da7e): "a CLIP or SF
kernel needs more than 128 registers" and "the VUE or the constants do
not fit in the URB" (`compute_layouts`), "cannot allocate ... of scratch
per thread" (`variant_get`), the `jump_mismatch` refusal ("... shader of
... bytes: ..."), the mask-stack refusal after flattening ("... after
flattening its control flow"), "logic ops on non-UNORM render targets"
(`genX_draw_bindings.c`). The cube/array shadow-compare lowering
(`g4vk_nir_lower.c`) and the layer-0 depth temporary (`genX_draw.c`) are
unconditional code paths. The asserts that remain behind them are each
backed by a runtime value: `urb_layout_fits` returns its result after the
assert, the CLIP thread-count asserts by the constant entry counts of the
URB `tries` table (10, 10, 5), the CURBE assert by the 32-unit refusal and
a `MIN2`, the UBO-range assert by the `continue` after it.

## Frame floor (perf-frame; verified on the X200s, hw-int16)

Round against the fixed per-frame cost that keeps g4vk behind crocus in
the small frames on the X200s (hw-int13): `draws 10 same` 0.213 against
0.177 ms, `draws 1000 one` 0.305 against 0.280, the bare 800x600 clear
0.736 against 0.682, and vkmark blur 92 against 95 fps. The hw-int13
ftrace split puts the gap in userspace CPU between the fence wait's
return and the next execbuffer (0.052 against 0.0275 ms), then kernel
submit (0.021 against 0.016) and wakeup.

### Profile (host, no-op shim, callgrind)

Instructions per frame from two runs of 20 and 70 frames, (I(70) -
I(20)) / 50, record + submit + wait; the no-op shim resolves every ioctl
with `dlsym` (about 17.2k instructions per ioctl, measured), which is
subtracted for the driver-only figure. crocus is `gldraws` on the same
shim.

| case | g4vk before | g4vk after | crocus |
|---|---|---|---|
| draws 1 same | 141.3k (5 ioctls) | 84.1k (3 ioctls) | 205.6k (10 ioctls) |
| draws 10 same | 145.8k | 88.5k | 215.6k |
| fill 800 600 0 flat (bare clear) | 124.0k | 71.9k | 193.7k |
| driver only, draws 10 same | about 60k | about 37k | about 44k |

Where the 60k of `draws 10 same` went before this round:

* `vkBeginCommandBuffer` about 14k: the recording state was reset twice
  (implicit reset, then again in Begin), each time clearing the pipeline
  dynamic-state tracking (four whole `vk_dynamic_graphics_state` deltas)
  and the `G4VK_PERF` counters with memsets (5.9k per reset), plus the
  BO-cache round trip of the batch and state BOs (two `GEM_BUSY` ioctls).
* The load-op clear draw about 15k and the first application draw 13-16k
  (unit state, program lookup with four variant hash lookups, binding
  tables, relocations); the other draws about 0.5k each.
* Relocation arrays of fresh batch BOs grown by `realloc` each frame:
  3.9k.
* `vkQueueSubmit` about 5k, 1.3k of it the DEFERRED submit mode of the
  emulated timeline (`vk_sync_timeline` bookkeeping, queue thread
  machinery) that a binary-only application never uses.

Per execbuf (ioctl wrapper in front of the shim): g4vk 13 objects and 33
relocations (batch 32K, state 256K, vertex buffer, render target, a UBO
and one 4K BO per kernel: VS, FS, CLIP and SF of the clear and of the
application draw); crocus 8 objects and 29 relocations. ioctls per
frame: g4vk `EXECBUFFER2`, `SYNCOBJ_WAIT`, `SYNCOBJ_RESET` and 2
`GEM_BUSY`; crocus `EXECBUFFER2`, `SYNCOBJ_WAIT`, `SYNCOBJ_CREATE`,
`SYNCOBJ_DESTROY`, 2 `GEM_BUSY` and 4 `SET_DOMAIN`.

### Changes (each with a G4VK_DEBUG switch for A/B)

| change | switch (undo) | effect on the host |
|---|---|---|
| IMMEDIATE submit mode when the application does not enable `timelineSemaphore` (the runtime then needs no emulated timeline; binary semaphores and fences are plain syncobjs) | `nosubmitimm` (42) | about 1.3k instructions less per submit |
| One recording-state reset per `vkBeginCommandBuffer`; the dynamic-state tracking clears only its in-use fields; the counters are cleared only with `G4VK_PERF` | `nobeginfast` (43) | about 11.9k instructions less per frame |
| The first batch BO (32 KiB) and the first state BO (256 KiB) stay with the command buffer across a reset without `RELEASE_RESOURCES` (device-wide budget 16 MiB; `RELEASE_RESOURCES`, destruction and device loss release them); counter `cmd_bo_kept_hits` | `nocmdkeep` (44) | 2 `GEM_BUSY` ioctls less per frame (0 left), no relocation-array regrowth |
| Kernels suballocated from 64 KiB heap BOs (64-byte aligned, 256-byte prefetch padding kept, space not reused; heap and variants hold references); kernels above 32 KiB keep their own BO | `nokernelheap` (45) | 6 instead of 13 objects per execbuf in the draws cases (crocus 8); relocations unchanged |
| Application entries of the program signature cache survive the reset of a recording; shaders and samplers carry a device-unique serial, which the signature and the descriptor words compare instead of the reusable address | `noappprogkeep` (46) | about 4k instructions less per frame (no variant lookups in steady state) |

`g4bench fill W H layers blur` (new) draws vkmark's effect2d blur
shader (`shaders/blur.frag`).

### Bare clear and vkmark blur

* Bare clear (`fill 800 600 0 flat`): per frame g4vk sends 344 bytes / 25
  commands, crocus 256 bytes / 12. The difference is the render context
  that g4vk emits at the start of every batch (PIPELINE_SELECT,
  STATE_SIP, AA line, stipple offset, VF statistics; correct without
  hardware contexts, which Gen4 does not have, so it stays), 4 MI_FLUSH
  and 4 PIPE_CONTROL against none (the hw-int10 exclusion runs of the
  five flush experiments measured 0.001-0.002 ms each: not the gap), and
  a 6-vertex TRILIST clear draw against blorp's RECTLIST, whose
  pixel work is the same (one SIMD16 FS writing a CURBE colour). The 0.054
  ms are the same per-frame CPU floor as `draws 10 same` (this round's
  target), not the clear's GPU cost; no clear-specific change.
* vkmark blur: elk compiles the blur FS (`INTEL_DEBUG=fs`, g4bench
  `fill 800 600 1 blur` under the shim) SIMD16 only, 115 instructions, no
  spills, 18 sends: 15 plain `sample` messages (msg_type 0; no texture
  emulation: implicit-LOD `texture()` is not a wrap-edge candidate), the
  1/w math message and the render target write; the steps are pushed
  into CURBE (no pull loads). crocus compiles the same GLSL through the
  same elk; nothing in the FS explains 3 %. The remaining candidates are
  the per-frame floor (two passes per frame in that scene) and texture
  layout; `fill 800 600 1 blur` against `nocmdkeep,...` and vkmark give
  the A/B on hardware.

### Host numbers

No-op shim, record+submit, ms per frame, median of 5 interleaved runs of
the per-run minimum, 300 frames (`mins.py`); "before" is this tree with
all five switches (`nosubmitimm,nobeginfast,nocmdkeep,nokernelheap,noappprogkeep`),
which restores the behaviour of main e8988b2.

| case | before | after | after, release build type |
|---|---|---|---|
| draws 1 same | 0.006 | 0.004 | 0.004 |
| draws 10 same | 0.006 | 0.004 | 0.004 |
| draws 1000 one | 0.006 | 0.004 | 0.004 |
| draws 1000 same | 0.024 | 0.022 | 0.018 |
| draws 1000 ubo | 0.116 | 0.115 | 0.100 |
| draws 1000 pc | 0.062 | 0.059 | 0.053 |
| draws 1000 tex | 0.144 | 0.142 | 0.129 |
| fill 800 600 0 flat | 0.005 | 0.003 | 0.003 |
| fill 256 256 0 flat | 0.005 | 0.003 | 0.003 |
| fill 800 600 1 blur | 0.006 | 0.004 | 0.004 |
| `G4B_DEPTH=1` draws 10 same | 0.006 | 0.004 | 0.004 |
| `G4B_DEPTH=1` fill 800 600 0 flat | 0.005 | 0.003 | 0.003 |

Every small frame loses about 0.002 ms on the host (a third), and the
1000-draw cases 0.001-0.003 ms (the fixed part only; nothing per draw
changed). ioctls and execbuf contents per frame (difference of a 100-
and a 300-frame run, ioctl wrapper in front of the shim):

| case | before | after | crocus |
|---|---|---|---|
| draws 1 / 10 same, draws 1000 one | 5 ioctls (2 `GEM_BUSY`); 13 objects, 33 relocations | 3 ioctls; 6 objects, 33 relocations | 10 ioctls; 8 objects, 29 relocations |
| fill 800 600 0 flat | 5; 7 objects, 17 relocations | 3; 4 objects, 17 relocations | 10; 5 objects, 11 relocations |
| `G4B_DEPTH=1` draws 10 same | 5; 14 objects, 35 relocations | 3; 7 objects, 35 relocations | - |

The relocation counts are unchanged; on the X200s almost all
execbuffers go with `NO_RELOC` (116 of 120 in hw-int13's counters), so
the kernel only validates them. Under the shim the presumed offsets are
0 and `NO_RELOC` is not used.

### Verification on the host

Driver tree g4vk-b1fc150a7d50 (the commits of this round; the gates and
the measurements above ran on it):

* Zero warnings in `vulkan_gen4`, debugoptimized and release build
  types.
* simtest PASS (943 results, none expected by the baseline, none
  outside it).
* shim-gate PASS.
* g4val quick tier: default CLEAN, `--debug-a checkdirty` CLEAN. With
  `--debug-a` set to all five switches: 0 findings above WARN; verdict DIFF
  from one A/N group in `clear-17` only. The diff is in the contents and identity of a
  256 KiB linear scratch object used as a sampled surface and a BLT
  source/destination: object n84 in A, n92 in N, with different
  contents. `--debug-a` changes modes A and E only, so N ran with the
  kept command-buffer BOs and A without, and the BO cache gave the
  temporary a different BO. In default mode the same workload shows
  DATA for that object (contents only, not counted): it reads bytes that
  it never wrote. The single-switch runs place it:
  `--debug-a nocmdkeep` gives the same DIFF (`clear-17` only, 4 groups),
  and `--debug-a nokernelheap` is CLEAN. The read of unwritten scratch
  bytes in `clear-17` is older than this round (DATA on main as well);
  it is recorded here, not investigated.
* g4bench toggle classes (12 classes) in default, `checkdirty` and all
  five switches plus `checkdirty`: 36 of 36 runs rc 0, no refusal,
  assertion or checkdirty message.
* Not done on the host: a crocus compile of the blur shader (`gldraws`
  has no GLSL blur; the comparison is by compiler, see above).

### Expected effect on the X200s

* `draws 10 same`, `draws 1000 one`, the bare clear and every small
  frame: the userspace part (0.052 ms) shrinks with the driver
  instructions (about 60k to 37k per frame on the host, -38 %) and by two
  syscalls (`GEM_BUSY`, each a KPTI round trip on the Core 2): expected
  0.030-0.036 ms, against 0.0275 for crocus. Kernel submit shrinks with
  7 objects less per execbuf (validation, locking and fencing per
  object): expected 0.002-0.004 ms. Together `draws 10 same` from 0.213
  to about 0.19 ms, the bare clear from 0.736 to about 0.71; crocus 0.177
  / 0.682. On the host the driver-only count is now below crocus's
  (about 37k against 44k); whether the Core 2 shows the same order
  (cache misses, the WC-mapped batch writes and syscalls weigh more there)
  is for the hardware to show.
* 1000-draw cases: unchanged to slightly faster (the per-frame part is
  small there; host medians equal).
* vkmark: every scene gains the per-frame floor (a few microseconds per
  frame, about 1 fps at 300 fps); blur is not expected to reach crocus
  from this alone.

### Hardware list (perf-frame)

Build of this branch as current (debugoptimized), environment as in
hw-int13 (`source ~/g4vk-test/perf/g4bench/env.sh gen4`, `DISPLAY=:0`,
screen unblanked), g4bench rebuilt from this tree (`VK_INC=~/g4vk-test/verify-hand/inc
./build.sh`, it has `fill ... blur`). `OLD=nosubmitimm,nobeginfast,nocmdkeep,nokernelheap,noappprogkeep`.
After each step `/sys/class/drm/card0/error` and `dmesg | grep -c "GPU HANG"`.

1. g4bench, 5 interleaved runs, 300 frames (1000 for `draws 10`), median:
   `draws 10 same`, `draws 1 same`, `draws 1000 one`, `same`, `pc`, `ubo`,
   `tex`, `fill 800 600 0 flat`, `fill 800 600 1 blur`, `G4B_DEPTH=1
   draws 10 same`, `G4B_DEPTH=1 fill 800 600 0 flat`; modes default,
   `$OLD` and each of the five switches alone. Expected: `draws 10 same`
   about 0.19 (0.213 under `$OLD`), the bare clear about 0.71 (0.736),
   1000-draw cases equal or better; crocus same day with `gldraws` (0.177,
   0.280, 0.682). Images identical across the modes.
2. ftrace split of hw-int13 (`draws 10 same`, 300 frames) default and
   `$OLD`: user CPU from wait return to execbuffer expected 0.030-0.036
   ms (0.052), execbuffer to `i915_request_add` 0.002-0.004 less; ioctls
   per frame 3 (`EXECBUFFER2`, `SYNCOBJ_WAIT`, `SYNCOBJ_RESET`).
3. vkmark default / `$OLD`, then 3 runs of `effect2d:kernel=blur`
   (target crocus 95 fps) and `shading`.
4. Guard against a fresh baseline copy: `api.command_buffers.*`,
   `synchronization.basic.*`, `api.object_management.*` 1/4,
   `pipeline.monolithic.*` 1/16, `binding_model.*` 1/8, `draw.*` 1/4,
   `renderpasses.*` 1/16, `wsi.xlib.*` 1/2, g4bench `run-toggle.sh` and
   `run-bindcache.sh` in default and `checkdirty`; 0 unexpected, HANG count
   unchanged.

Risks: the kernel heap puts a new kernel into a BO that the GPU may be
executing other kernels from (disjoint bytes, CPU writes drained before
the execbuf that first uses them, instruction cache invalidated at every
batch start): a wrong kernel or a hang there would show in step 1 or 4;
`nokernelheap` is the undo. IMMEDIATE submit changes when the execbuf
happens for an application that waits on a semaphore before its signal
is submitted (invalid for binary semaphores; timeline users keep
DEFERRED). Kept BOs: a pool reset with `RELEASE_RESOURCES` and command
buffer destruction return them; the budget caps the idle memory at 16 MiB.
Baseline: unchanged (no conformance result is expected to move).

### Verification on the X200s (hw-int16, 2026-11-28)

Build g4vk-b7fcfef7dea3 (integrate 0e50f19), zero warnings in
`vulkan_gen4`, `simtest` PASS (957); deployed as `current` (library
sha256 d7de2323f294). Release-type library of the same tree
(`--buildtype release --driver-only`, zero warnings, sha256 b81aaf87da7e)
through a private `X200_PREFIX`; the hw-int15 build g4vk-696e564aaff0 the
same way for image A/B. The library each run loaded was checked
(`LD_DEBUG=libs` per mode, `/proc/<pid>/maps` of every vkmark, Quake3e and
`deqp-vk` process). GPU HANG count 10 at the start and at the end, error
state clear after every step. Laptop time about 61 minutes.

First contact (one process per step, watchdog sysctls of `hw-group.sh`,
error state and HANG count after each; the kernel-heap risk first):
vkcube rc 0; g4bench `draws 1000 same|ubo|pc|tex` and `geom 1000` with all
eleven cases (`vue5`, `vue6`, `vue6line` included) give images identical
to g4vk-696e564aaff0 (`same` also to hw-int15's); `toggle all` (every
class, pipelines created while drawing) rc 0, no error line; vkmark 294 (every
scene within 1 fps of hw-int13); Quake3e 640x480 266.9 fps, no driver
message; the six `graphicsfuzz.spv-*` cases (kernels above the 32 KiB
heap limit, so in a BO of their own) Pass in 30.4-30.9 s and 45.2 s as
in hw-int15; `graphicsfuzz.*` 1/4 202 Pass + 1 Skip. No hang, no wrong
image: the kernel heap holds on the hardware.

g4bench, ms per frame, mean of the run, median of 5 interleaved runs (100
frames for the 1000-draw cases, 1000 for `draws 1`/`draws 10`, 300 for
`fill`), `G4B_SETS=2`, counters off; `old` = all five switches:

| case | default | old | nosubmitimm | nobeginfast | nocmdkeep | nokernelheap | noappprogkeep | release |
|---|---|---|---|---|---|---|---|---|
| draws 1 same | 0.214 | 0.209 | 0.215 | 0.215 | 0.207 | 0.219 | 0.219 | 0.212 |
| draws 10 same | 0.218 | 0.211 | 0.217 | 0.219 | 0.204 | 0.212 | 0.220 | 0.215 |
| `G4B_DEPTH=1` draws 10 same | 0.224 | 0.218 | 0.223 | 0.226 | 0.203 | 0.204 | 0.220 | 0.220 |
| draws 1000 one | 0.279 | 0.304 | 0.281 | 0.280 | 0.288 | 0.288 | 0.285 | 0.276 |
| draws 1000 same | 0.422 | 0.444 | 0.423 | 0.422 | 0.430 | 0.429 | 0.425 | 0.394 |
| draws 1000 pc | 1.278 | 1.311 | 1.265 | 1.279 | 1.294 | 1.285 | 1.282 | 1.226 |
| draws 1000 ubo | 1.313 | 1.342 | 1.316 | 1.311 | 1.315 | 1.325 | 1.324 | 1.274 |
| draws 1000 tex | 1.594 | 1.626 | 1.618 | 1.620 | 1.620 | 1.632 | 1.624 | 1.549 |
| fill 800 600 0 flat | 0.711 | 0.736 | 0.714 | 0.713 | 0.725 | 0.718 | 0.712 | 0.711 |
| `G4B_DEPTH=1` fill 800 600 0 flat | 0.720 | 0.743 | 0.722 | 0.722 | 0.733 | 0.725 | 0.718 | 0.717 |
| fill 800 600 1 blur | 12.635 | 12.678 | 12.638 | 12.646 | 12.655 | 12.662 | 12.646 | 12.633 |

The 77 images of the seven other modes (11 cases) are identical to
default. Counters per `draws 10` frame: 6 objects per execbuf (`old` 13),
20 variant lookups per run (`old` 4036), `cmd_bo_kept_hits` 2 per frame,
0 `GEM_BUSY`.

* Every case with a load-op clear, 1000 draws or more than one recording
  gains 0.022-0.033 ms against `old` (`one` 0.304 -> 0.279, the bare
  clear 0.736 -> 0.711, `tex` 1.626 -> 1.594); the expected 0.71 for the
  bare clear is met. The share of each change, from the single switches
  (outside `tex`, whose run spread is 0.03): kept BOs 0.002-0.016, kernel
  heap 0.005-0.012, kept program entries 0.001-0.011, single Begin reset
  and IMMEDIATE submit 0.001-0.003 each.
  The last two are at the noise floor in 5 runs; 15 interleaved runs of
  `draws 1000 one`, `draws 1 same` and the bare clear (medians, default /
  switch): `nobeginfast` 0.279 / 0.280, 0.214 / 0.216, 0.714 / 0.717,
  `nosubmitimm` 0.279 / 0.281, 0.214 / 0.216, 0.714 / 0.714; the switch is
  slower than default with probability 0.64-0.86 per case (pairwise).
* The exception is the loop of 1 or 10 draws over 1000 frames: default
  0.214-0.218 against 0.209-0.211 under `old` and 0.204 under `nocmdkeep`
  alone. It is not driver work. The default frame's best case is faster
  (minimum 0.162 against 0.182 ms), its mean is slower, and the per-run
  value of `nocmdkeep` and `nokernelheap` alone scatters between 0.195 and
  0.214. With the CPU kept out of its deep idle state (`/dev/cpu_dma_latency`
  held at 0 for the run; the Core 2 has C3 with 57 us exit latency and
  171 us target residency, and the 0.13-0.15 ms frame wait is right at that
  boundary) the same loop gives default 0.166-0.169, `old` 0.187,
  `nocmdkeep` 0.173, `nokernelheap` 0.173-0.175, crocus 0.154; `draws 1000
  one` 0.256 / 0.280 / 0.264 / crocus 0.260; bare clear 0.685 / 0.712 /
  0.697 / crocus 0.659. So under a fixed idle state the default is the
  fastest mode in every case, and the 1-/10-draw regression under the
  default idle policy is the governor's choice of C3 for the shorter
  CPU part of the frame. Frames at 5000 per second are the only place it
  shows; vkmark and Quake3e are equal (below).
* `draws 1000 tex` is back at 1.59 (1.70 in hw-int13, code placement).
* Release library: faster in the 1000-draw cases (`same` 0.394 against
  0.422, `pc` 1.226 / 1.278, `ubo` 1.274 / 1.313, `tex` 1.549 / 1.594),
  0.001-0.004 in the small frames.

ftrace split (hw-int13 method: `sys_enter/exit_ioctl`, `i915_request_add`,
`dma_fence_signaled`; 300 frames, median of the last 250, ms):

| segment | default 10 same | old 10 same | release 10 same | crocus 10 same | default 1000 one | old 1000 one | crocus 1000 one |
|---|---|---|---|---|---|---|---|
| frame period | 0.195 | 0.226 | 0.209 | 0.178 | 0.287 | 0.302 | 0.297 |
| user CPU: wait return to execbuffer (hw-int13: 0.052) | 0.038 | 0.052 | 0.036 | 0.027 | 0.038 | 0.054 | 0.046 |
| execbuffer entry to `i915_request_add` (hw-int13: 0.021) | 0.015 | 0.021 | 0.016 | 0.016 | 0.016 | 0.022 | 0.031 |
| `i915_request_add` to fence signalled (GPU) | 0.131 | 0.131 | 0.131 | 0.126 | 0.198 | 0.198 | 0.206 |
| fence signalled to wait return (wakeup) | 0.017 | 0.028 | 0.018 | 0.010 | 0.026 | 0.024 | 0.027 |
| work after the execbuffer, before the wait | 0.002 | 0.003 | 0.003 | 0.015 | 0.003 | 0.003 | 0.030 |

ioctls per frame: default 3 (`EXECBUFFER2`, `SYNCOBJ_WAIT`,
`SYNCOBJ_RESET`), `old` 5 (+2 `GEM_BUSY`); crocus 10. User CPU 0.052 ->
0.038 ms (expected 0.030-0.036), kernel submit 0.021 -> 0.015 (expected
0.002-0.004 less; now level with crocus). A 1000-frame trace of default
split per 100 frames: user CPU 0.036-0.041, kernel submit 0.014-0.016,
GPU 0.118-0.130 in every window, wakeup 0.009 in some windows and 0.018-0.027
in others (the idle state above).

What is left in `draws 10 same` against crocus (traced run, 0.017 ms):
user CPU +0.011, GPU +0.005 (hw-int13: the extra MI_FLUSHes and state
of the batch), wakeup +0.007, kernel submit -0.001; crocus does 0.015 ms
of its work after the execbuffer, overlapped with the GPU, g4vk 0.002.
Untraced, at the default idle policy, the gap is 0.042 ms (0.218 / 0.176);
with the idle state fixed 0.012 (0.166 / 0.154). In `draws 1000 one` g4vk
is ahead on every segment but the wakeup when traced and with the idle
state fixed, and 0.004 behind the distribution's crocus untraced. The
bare clear (0.711 / 0.683, fixed idle 0.685 / 0.659) keeps a 0.026 ms gap
that the idle state does not explain; it was not traced in this session.

Profile of the user part (`perf record -e cycles:u`, `draws 10 same`,
15000 frames, the first second skipped; per frame by `getrusage`: g4vk
user 0.047 / system 0.033 ms, crocus 0.036 / 0.045; crocus is the
deployed build's, which has symbols), top 15 by self time, percent of the
user samples:

| g4vk | % | crocus | % |
|---|---|---|---|
| libc `memset` | 4.59 | `crocus_upload_dirty_render_state` | 6.88 |
| `vk_dynamic_graphics_state_copy` | 4.41 | `crocus_update_compiled_shaders` | 3.51 |
| `emit_draw_body` | 4.38 | libc `memcpy` | 3.46 |
| libc `memcpy` | 3.30 | `crocus_use_bo` | 2.46 |
| `emit_units` | 3.18 | `emit_reloc` | 2.36 |
| `emit_bindings_cached` | 2.93 | `crocus_blorp_exec` | 2.10 |
| `pack_commit` | 2.87 | `_crocus_batch_flush` | 1.87 |
| `g4vk_queue_submit` | 2.83 | `st_Clear` | 1.79 |
| `g4vk_cmd_buffer_reloc` | 2.36 | `crocus_draw_vbo` | 1.79 |
| `begin_subpass` | 2.23 | `crocus_populate_binding_table` | 1.46 |
| `g4vk_cmd_buffer_state_commit` | 1.87 | `hash_table_search` | 1.35 |
| `gfx45_draw_get_programs` | 1.86 | libc `memset` | 1.30 |
| `fill_app_state` | 1.57 | `__vdso_clock_gettime` | 1.29 |
| `gfx45_cmd_buffer_draw` | 1.44 | `st_prepare_draw` | 1.28 |
| `emit_viewports` | 1.38 | libc `_int_free` | 1.25 |

By object: g4vk 80.3 % in the driver library, 12.3 % libc, 2.6 %
g4bench; crocus 79.5 % in libgallium, 16.4 % libc. With kernel samples
(`kptr_restrict` 0 for the run): `i915_gem_do_execbuffer` 3.06 % (g4vk)
and 3.10 % (crocus) of all samples. Input for the next round: the libc
`memset` (callers not recorded), the dynamic-state copy, and the per-draw
emit (`emit_draw_body`, `emit_units`, `pack_commit`).

vkmark (IMMEDIATE, 800x600, 3 runs interleaved, median fps) default /
`old`: score 294 / 294; vertex 362, 364 / 362, 364; texture 356, 351 /
356, 352; gouraud 296 / 295; blinn-phong 252 / 252; phong 206 / 206; cel
196 / 197; edge 202 / 202; blur 91 / 91; desktop 241 / 241; cube 443 /
443; clear 469 / 468. glmark2-es2 blur on the distribution's crocus the
same day: 95 (3 runs). The frame floor does not move vkmark (GPU-bound).

Quake3e timedemo (fps, library and `G4VK_DEBUG` checked per run in
`/proc`): 640x480 default 266.5, 266.1, 266.3; `old` 265.3, 265.6, 266.2;
release 267.5; 1440x900 default 74.8, 74.7; `old` 74.7, 74.7; release
74.8; no driver message.

Correctness and guard (fresh copy of the 296-entry baseline; the submit
mode per group from uprobes on the runtime's `vk_queue_submit`,
`vk_queue_flush` (DEFERRED only) and `vk_queue_submit_thread_func`,
counted system-wide while the group ran; checked first on g4bench: 0
flushes by default, 272 for 120 submits under `nosubmitimm`):

| check | result | submit mode |
|---|---|---|
| `api.command_buffers.*` | 52 Pass / 79 Skip | DEFERRED (1432 flushes / 713 submits) |
| `synchronization.basic.*` | 21 Pass / 8 Skip | DEFERRED |
| `synchronization.*` 1/16 | 135 Pass | DEFERRED |
| `synchronization.*timeline*` 1/4 | 69 Pass / 6683 Skip | DEFERRED |
| `api.object_management.*` 1/4 | 111 Pass + 1 Warn (`alloc_callback_fail.pipeline_layout_empty`, Warn since hw-int14 on both build types) | no submits |
| `pipeline.monolithic.*` 1/16 | 3640 Pass + 4 ExpectedFail | DEFERRED (15992 / 9162) |
| `binding_model.*` 1/8 | 1663 Pass + 11 ExpectedFail | DEFERRED |
| `draw.*` 1/4 | 239 Pass | DEFERRED |
| `renderpasses.*` 1/16 | 1448 Pass | DEFERRED |
| `glsl.*` 1/16 | 987 Pass | DEFERRED |
| `wsi.xlib.*` 1/2 | 24 Pass / 2014 Skip | IMMEDIATE (0 flushes, 13920 submits) |
| g4bench `run-toggle.sh` (54 classes) default, `old`, `checkdirty` | 54 of 54 each; cache images identical across the three and to hw-int13's and hw-int14's; 0 checkdirty messages | IMMEDIATE |
| g4bench `run-bindcache.sh`, the same three modes | 16 of 16 each; 32 images identical across and to hw-int13/14 | IMMEDIATE |
| perfvfy ksweep (x2), vbstride, threads, multidev, heapfull, pingpong, wsi, views, depthfilter, samplers; ksweep, vbstride under `checkdirty`; threads, pingpong under `old` | rc 0, 0 failed, 0 checkdirty messages; depthfilter, samplers, views output identical to hw-int14's | IMMEDIATE (threads: 1058 submits from 4 threads; pingpong, multidev, wsi too) |
| vkcube, vkmark, Quake3e | as above | IMMEDIATE |
| mpv 0.34.1, 720p H.264 clip of hw-int12, timed | 435 frames at t = 14.5 s, 0 dropped (hw-int12: 434); raw clip `--untimed` rc 0; X screenshot correct; the same libplacebo host-cached-memory messages as hw-int12 | DEFERRED (3604 flushes / 1802 submits), no submit thread |

CTS creates its default device with every supported feature, so it
enables `timelineSemaphore` and runs DEFERRED; IMMEDIATE is reached by
the CTS groups that create their own device without the feature
(`wsi.xlib` here) and by every application measured above. 0 unexpected
results, no hang, error state clear after every group.

#### Who is ahead (this session; crocus same day unless noted)

| benchmark | g4vk default | g4vk release | crocus (distribution / deployed build) | ahead |
|---|---|---|---|---|
| draws 10 same (ms) | 0.218 | 0.215 | 0.176 / 0.183 | crocus (0.042; 0.012 with the idle state fixed) |
| draws 1 same (ms) | 0.214 | 0.212 | not measured | - |
| draws 1000 one (ms) | 0.279 | 0.276 | 0.275 / 0.287 | level: distribution's crocus 0.001-0.004 ahead, g4vk ahead of the deployed build's; g4vk ahead with the idle state fixed (0.256 / 0.260) |
| draws 1000 same (ms) | 0.422 | 0.394 | 0.457 / 0.497 (hw-int13) | g4vk |
| draws 1000 pc, ubo (ms; crocus `uni`) | 1.278, 1.313 | 1.226, 1.274 | 1.872 / 1.745 (hw-int13) | g4vk |
| draws 1000 tex (ms) | 1.594 | 1.549 | 2.312 / 2.556 (hw-int13) | g4vk |
| fill 800 600 0 flat (ms; bare clear) | 0.711 | 0.711 | 0.683 / 0.690 | crocus (0.028) |
| vkmark vertex, texture, shading, edge | 362-364, 351-356, 196-296, 202 | equal to default (hw-int13, hw-int15) | glmark2-es2 (hw-int13) | g4vk |
| vkmark blur | 91 | equal (hw-int15) | 95 | crocus (4 %) |
| Quake3e 640x480 / 1440x900 (fps) | 266.3 / 74.8 | 267.5 / 74.8 | 201.3 / 55.9 (hw-app1) | g4vk |

g4vk is still behind in the 10-draw frame, the bare clear and vkmark
blur, and level in `draws 1000 one`.

#### Defaults

All five changes stay on. Each gains on the X200s where the frame is not
dominated by the idle-state effect (0.001-0.014 ms per change, together
0.022-0.033 ms per frame), and with the idle state fixed the default is
the fastest mode in every case measured, `draws 10 same` included
(0.166 against 0.187 under `old`). No change costs in vkmark, Quake3e or
the CTS guard. Exception recorded: at the default idle policy, the loop of
1 or 10 draws over 1000 frames is 0.005-0.007 ms slower than under `old`
(and 0.014 slower than `nocmdkeep` alone), from the CPU idle state, not from
more work; reverting the kept BOs or the kernel heap would trade a gain of
real work in every other case for that loop. Flag it for a ruling if the
idle policy of the target machine is to count. Baseline unchanged (296
entries).

## Release candidate: full sweep on the release build (hw-release)

Session of 2026-11-28 on the X200s. Tree: main 2cb3249 plus the change
that makes the release build type the shipped one (`run.ps1 -Action
mesa-release`; `docs/toolchain.md` "Build types"). Driver tree
g4vk-b7fcfef7dea3, the tree of hw-int16; both build types built in slot
`hw` with zero warnings in `vulkan_gen4`.

| build | artifact | library sha256 | role on the X200s |
|---|---|---|---|
| release (`-O3`, `NDEBUG`) | `x200-mesa-27.0.0-devel-bb986060e010-g4vk-b7fcfef7dea3-release-core2.tar.zst` | b81aaf87da7e (the same file as hw-int16's release experiment library) | `current`; `x200_status`: build `...-g4vk-b7fcfef7dea3-release-core2`, `buildtype=release` |
| debugoptimized (`-O2 -g`, assertions on) | `x200-mesa-27.0.0-devel-bb986060e010-g4vk-b7fcfef7dea3-core2.tar.zst` | d7de2323f294 | kept installed, A/B through a private `X200_PREFIX` |

Host gates: `simtest --release` PASS (957), `simtest` PASS (957);
`shim-gate --release` PASS, every case with the status of the
debugoptimized run (`--against`); `validate --release --tier quick`
CLEAN (309 workloads, 32871 dEQP cases, modes A, B, E, N; the DATA and
UNSTABLE workloads are the known ones).

### First contact (release build)

Watchdog sysctls of `hw-group.sh`, screen kept unblanked, one process per
step, error state and `GPU HANG` count after each (10 at the start, the
count since boot; all older): vkcube rc 0; vkmark 294 (every scene within
1 fps of hw-int16, blur 92); g4bench `draws 1000 same` 0.395 / 0.398 /
0.398 ms per frame (hw-int16 release 0.394), image identical to
hw-int16's; Quake3e timedemo 640x480 267.5 / 267.5 fps (hw-int16 release
267.5), no driver message; mpv 0.34.1, the hw-int12 720p clip: 435 frames
at t = 14.5 s, 0 dropped (as hw-int16), the 15 known libplacebo
host-cached messages. Every process mapped the release library
(b81aaf87da7e, `/proc/<pid>/maps`). No hang, error state clear.

### Full sweep (release build)

As the perf-verify and M6 final sweeps: `sweep.sh` over `sweep-plan.txt`
(all 55 top-level groups of the CTS 1.4.7.1 vk-main mustpass, checked
against the case list: `multiview`, `graphicsfuzz`, the timestamp cases
under `pipeline.monolithic.timestamp` and `multiview.*_and_timestamps` and
the timeline cases under `synchronization*` and `api` are all in it),
`dEQP-VK.pipeline.*` at 1/2 (the same half as before), every other group
at 1/1, one group per `hw-group.sh` run (deqp-runner 1 job, 120 s per
case, watchdog sysctls, screen kept unblanked, error state after every
group, a `DONE` marker per group), `BASELINE=` a fresh copy of
`driver/ci/g4vk-gm45-fails.txt` (296 entries, all waived). Started
detached on the X200s at 00:43, finished 06:18: 20082 s, every group in
one pass (no restart).

Totals against the reference (the perf-verify sweep on g4vk-10953065dd2c,
the last full sweep; 925 baseline entries then):

| | release sweep (hw-release) | reference |
|---|---|---|
| cases | 2628386 | 2628386 |
| Pass | 171497 | 170785 |
| ExpectedFail | 292 | 921 |
| Fail, Crash, Timeout | 0 | 1 (Crash, perf-verify defect 1) |
| Warn | 4 | 4 |
| Skip | 2456593 | 2456675 |
| unexpected against the baseline | 0 | 1 |
| Flake, Missing | 0 | 0 |
| error state after a group | clear after all 55 | clear |
| `GPU HANG` in dmesg | 10 before and after (all older), 0 segfault lines | 10 |

ExpectedFail 292 = the 296 baseline entries minus the four kept from M5b
part 2 that lie in the half of `pipeline.*` the sweep does not run
(`multisample.mixed_count.{1_4,1_4_unused,4_1}`,
`multisample_shader_builtin.write_sample_mask.4_samples`). The four Warn
are the reference's (`api.object_management.alloc_callback_fail.
{descriptor_set_layout,pipeline_layout}_{empty,single}`).

Per group (Pass / ExpectedFail / Skip; Fail, Crash and Timeout are 0 in
every group now). Every group has the reference's case count.

| group | cases | release sweep | reference | difference |
|---|---|---|---|---|
| api | 267509 | 55597 / 2 / 211906, Warn 4 | 55591 / 2 / 211912, Warn 4 | +6 Skip -> Pass: timeline semaphores (`external.semaphore.*.info_timeline` 4, `info.vulkan1p2_limits_validation.timeline_semaphore`, `command_buffers.secondary_execute_twice`, which requires timelineSemaphore) |
| binding_model | 150294 | 14085 / 124 / 136085 | same | none (124 = W-H2) |
| glsl | 28399 | 15943 / 2 / 12454 | 15775 / 170 / 12454 | +168 Fail -> Pass: `texture_gather` cube 98, `derivate.*` msaa4 66, `texture_functions.texture{lod,grad}` cube in the VS 4 (baseline entries removed in hw-int9 and hw-int11); 2 = W-H7 |
| graphicsfuzz | 757 | 749 / 0 / 8 | 735 / 14 / 8 | +14 Fail -> Pass: the 7 mask-stack cases (hw-int10), `cov-global-...` (hw-int12), the six `spv-*` (hw-int15); wall 240 s against 900 |
| image | 105646 | 12825 / 104 / 92717 | 13174 / 194 + 1 Crash / 92277 | `sample_cubemap.write_face_0` Crash -> Pass (perf-verify defect 1, fixed in 9408e77); `sample_texture.*two_samplers_cubemap` 2 Fail -> Pass (row O); `texel_view_compatible.graphic.*.3d_image` 88 Fail -> Skip (W-H1, NotSupported since gap-rest2); `texel_view_compatible.compute.{basic,extended}.3d_image` 352 Pass -> Skip (see below); 104 = W-H1 88 + W-H4 16 |
| multiview | 838 | 406 / 32 / 400 | 214 / 128 / 496 | +96 Fail -> Pass (`*queries*` without timestamps, W2, hw-int9); +96 Skip -> Pass (`*_and_timestamps`, run since timestamps exist); 32 = W-J |
| pipeline (1/2) | 585494 | 28778 / 21 / 556695 | 28669 / 21 / 556804 | +109 Skip -> Pass: `monolithic.timestamp.*` (W2); 21 = W-H3 18 + W-H6 3 (the other 4 W-H6 entries are in the second half) |
| query_pool | 19276 | 402 / 0 / 18874 | 400 / 0 / 18876 | +2 Skip -> Pass: `concurrent_queries.{primary,secondary}_command_buffer` (timestamps) |
| renderpasses | 81687 | 23302 / 7 / 58378 | 23301 / 8 / 58378 | +1 Fail -> Pass: `renderpass2.suballocation.low_resolution_z.fuzz.4` (row L, hw-int10); 7 = W-H5 |
| synchronization | 64872 | 2237 / 0 / 62635 | 1932 / 0 / 62940 | +305 Skip -> Pass: timeline semaphores (`timeline_semaphore.*` 217, `implicit.timeline_semaphore` 64, `op.single_queue.timeline_semaphore` 17, `basic.timeline_semaphore` 7) |
| synchronization2 | 81617 | 2 / 0 / 81615 | 0 / 0 / 81617 | +2 Skip -> Pass: `timeline_semaphore.wait.*` |
| texture | 25669 | 5029 / 0 / 20640 | 4769 / 260 / 20640 | +260 Fail -> Pass: cube filtering 235, cube shadow 12, cube mipmap 3 (hw-int11), `explicit_lod` NPOT repeat 10 (hw-int14); wall 990 s against 511 (shader-filtered cube edges) |
| wsi | 36876 | 102 / 0 / 36774 | 100 / 0 / 36776 | +2 Skip -> Pass: `{xcb,xlib}.present_timing.basic.surface_capabilities`: Mesa's WSI reports the QUEUE_OPERATIONS_END present stage only for a queue with timestamps (`wsi_surface_capabilities_add_present_stages`) |
| clipping, compute, device_group, draw, dynamic_state, fragment_operations, imageless_framebuffer, info, memory, memory_model, rasterization, robustness, spirv_assembly, ssbo, subgroups, ubo, ycbcr | | 56, 89, 6, 948, 64, 66, 4, 20, 2612, 711, 124, 169, 1776, 3242, 10, 2141, 2 Pass | same | none |
| the 25 other groups (shader_object, transform_feedback, fragment_shading_rate, video, mesh_shader, ray tracing and ray query, sparse_resources, tessellation, geometry, ...) | 975316 | all Skip | all Skip | none |

The only Pass -> non-Pass change: the 352
`image.texel_view_compatible.compute.{basic,extended}.3d_image.*` cases
(compute shaders on the CPU reading or writing an uncompressed view of a
3D block-compressed image) passed in the reference and are NotSupported
now, on the debugoptimized build as well (checked:
`compute.basic.3d_image.image_load.bc1*`, 32 Skip). Cause: the gap-rest2
format query reports a 3D compressed image with
`VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT` as unsupported for every
usage, which made the VS/FS refusal of W-H1 unreachable (88 entries) and
also removes the compute cases that worked. The combination is optional
(Vulkan 1.1, 33.1 "Image Format Properties"; the mandatory BC support of
3D images holds without the flag), so nothing required is lost; it was not
recorded when gap-rest2 was verified (hw-int12 ran
`texel_view_compatible.*@1/8`, whose sample held no compute 3D case that
had passed). Possible refinement after 1.0: keep the flag for images
without SAMPLED and INPUT_ATTACHMENT usage, which only compute (storage)
can access. Not changed in this session.

Speed: per-group wall times equal the reference within a few percent except
`texture` (990 against 511 s, the cube edge filtering in the shader),
`binding_model` (930 against 691 s), `renderpasses` (601 against 750 s) and
`graphicsfuzz` (240 against 900 s, the compile-time fix).

### The other half of `pipeline.*` (release build)

After the soak, 06:45-08:37: `dEQP-VK.pipeline.*` with
`--fraction 2 --fraction-start 2`, the half that no sweep had selected
(docs/release-1.0.md section 2 gap 3, section 5 item 4), one
`hw-group.sh` run on the release build, `BASELINE=` the 296-entry copy.
6727 s, error state clear, `GPU HANG` 10 before and after.

| | cases | Pass | ExpectedFail | Fail | Crash, Timeout | Skip |
|---|---|---|---|---|---|---|
| second half (new) | 586738 | 28966 | 4 | 30 | 0 | 557738 |
| first half (the sweep above) | 585494 | 28778 | 21 | 0 | 0 | 556695 |

- ExpectedFail 4: the four entries kept from M5b part 2
  (`multisample.mixed_count.{1_4,1_4_unused,4_1}`,
  `multisample_shader_builtin.write_sample_mask.4_samples`) still fail
  as listed; they stay in the baseline (W-H6).
- Fail 30: `pipeline.monolithic.bind_point.graphics_compute.write_write.*`,
  the cases of this half of the family whose other 18 are W-H3 (the FS
  writes an SSBO, `vktPipelineBindPointTests.cpp` checks no
  `fragmentStoresAndAtomics`; g4vk refuses the pipeline,
  `VK_ERROR_FEATURE_NOT_PRESENT` at `vkPipelineConstructionUtil.cpp:176`).
  Rerun 3x on the release and 3x on the debugoptimized build, all 30
  interleaved per pass: Fail in all six passes, same message, no hang.
  Added to W-H3 (18 -> 48) and to the fails file.
- No other non-Pass result in this half (Warn, Flake and Missing 0).

Baseline: `driver/ci/g4vk-gm45-fails.txt` 296 -> 326, every entry also in
`driver/ci/g4vk-gm45-waivers.txt` (the two files list the same 326). With
both halves run, the baseline now covers all of `pipeline.*`; the sweep
plan keeps running the first half (a full `pipeline.*` adds about 1.9 h).

### Soak (release build, after the sweep)

06:21-06:45, 24 minutes, `soak.sh`: two rounds of one Quake3e process
(OpenArena 0.8.8, 640x480 windowed, `timedemo 1; demo bench1` 30 times in
the same process) followed by one vkmark process (`--run-forever`, every
scene in a loop, 420 s), all with `G4VK_PERF=1` (the driver's per-second
counter deltas and totals in the application log); every minute `free
-m`, the i915 GEM object total (`i915_gem_objects`) and the RSS of the
running application. Watchdog sysctls, screen unblanked, error state and
`GPU HANG` count after each process.

| | round 1 | round 2 |
|---|---|---|
| Quake3e timedemo fps, first / last of 30 (range) | 267.6 / 269.1 (267.6-270.3) | 268.3 / 269.5 (268.3-270.3) |
| vkmark loops (13 scenes each) | 42 scene results; first / last loop: cube 444 / 443, blur 92 / 91, clear 470 / 469, phong 206 / 206 | 42; cube 445 / 444, blur 91 / 91, clear 470 / 470, phong 206 / 206 |
| i915 GEM objects during Quake3e | 159.8-159.83 MB, 40-41 objects | 159.9 MB, 45 objects (126 MB in the first sample, during the map load) |
| i915 GEM objects during vkmark | 5.3-8.3 MB, 32-37 objects | 7.4-9.3 MB, 34-38 objects |
| RSS Quake3e / vkmark | 121.5-122.9 / 78.4-79.5 MB (71.4 in the first minute) | 121.5-123.0 / 79.3-80.2 MB (72.6 in the first minute) |
| `free -m` used | 411-485 MB over the whole soak | |
| Quake3e process (282 s) | `bo_cache_hits` 10090, `bo_cache_misses` 5, `cmd_bo_kept_hits` 109848, 137 `gem_creates` | identical counts |
| vkmark process (420 s) | hits 389, misses 6, 302 `gem_creates` | identical counts |

Memory is flat after the warm-up in every process: the GEM total of a
Quake3e process stays at 159.8-159.9 MB over 30 demo loads, and its 137
GEM creations happen only in the 61 seconds with a demo load (the
renderer's large image allocations, above the BO cache's largest 4 MiB
bucket, freed with the map); the kept batch and state BOs (16 MiB device
budget) and the BO cache (16 MiB) do not grow the total. The last fps of
each process equals the first within 1-2 fps (noise; Quake3e's first
demo of a process is the slowest by 1-2 fps). Error state clear and
`GPU HANG` 10 at the end.

## Final tree check (hw-final)

Session of 2026-11-28 on the X200s, main 9465e1e (hw-release and rel-eng
merged). The final tree differs from the swept g4vk-b7fcfef7dea3 by
licence-header comments in driver files, the `Generated-by` trailer of
`mesa-wiring.patch` and docs/scripts; driver hash g4vk-9b82019f6a01.

Same code: the two release tarballs (b7fcfef7dea3 as deployed in
hw-release, 9b82019f6a01 from the integrate gate) hold 56 files each, and
55 are byte-identical, `lib/libvulkan_intel_gen4.so` included (sha256
b81aaf87da7e, ELF build id f0ad6c35f351, `.text` 0x742202, `.rodata`
0x2f8ce4 bytes). The release library embeds neither the driver hash nor
any `__LINE__`/`__FILE__` value that the header lines shifted, so no
disassembly diff was needed. The only differing file is
`X200-BUILD-INFO.txt`: `g4vk_driver_tree_sha256`,
`g4vk_wiring_patch_sha256` (5f14694adee4 -> f488722f7767, the trailer)
and `built_at`. The debugoptimized libraries differ as files (d7de2323f294
-> 8c77132311c1, debug line information) but have byte-identical `.text`,
`.rodata` and `.data.rel.ro`.

Deployed with `deploy-to-x200.ps1 -Keep 10` (debugoptimized 9b82019f6a01
installed, then release 9b82019f6a01 as `current`; b7fcfef7dea3 release
and debugoptimized kept). `X200_BUILD_ID`
`27.0.0-devel-bb986060e010-g4vk-9b82019f6a01-release-core2`,
`X200_BUILDTYPE=release`; every process below mapped b81aaf87da7e.

| step (one process each, watchdog sysctls, screen unblanked) | result | hw-release / hw-int16 |
|---|---|---|
| vkcube | rc 0 | rc 0 |
| vkmark (default scenes, immediate) | 294, every scene within 2 fps, blur 91 | 294, blur 92 |
| g4bench `draws 1000 same`, 3 runs | 0.394 / 0.397 / 0.392 ms, image identical to hw-release's | 0.395 / 0.398 / 0.398 |
| g4bench `draws 10 same` (1000 frames), 3 runs | 0.216 / 0.215 / 0.213 ms, image identical to hw-int16's release image | |
| Quake3e timedemo 640x480, 3 runs | 267.3 / 267.9 / 267.8 fps, 0 driver messages | 267.5 / 267.5 |
| Quake3e timedemo 1440x900 | 74.8 fps | 74.8 (hw-int16 release) |
| mpv, hw-int12 720p clip | 433 frames at t = 14.4 s, drop 0 and vo-drop 0 at every tick | 0 dropped |

`GPU HANG` 10 (the count since boot, all older) after every step, error
state clear.

CTS guard, `hw-group.sh` with a fresh copy of the 326-entry
`driver/ci/g4vk-gm45-fails.txt`: 0 unexpected in every group, no hang.

| group | Pass | ExpectedFail | Skip |
|---|---|---|---|
| `api.smoke.*` | 8 | 0 | 0 |
| `api.info.*` | 5937 | 0 | 4550 |
| `pipeline.monolithic.bind_point.*` (complete) | 0 | 48 (all W-H3 entries) | 1248 |
| `draw.*` @1/8 | 125 | 0 | 3537 |
| `glsl.*` @1/32 | 466 | 0 | 350 |
| `texture.*` @1/16 | 324 | 0 | 1249 |
| `renderpasses.*` @1/32 | 739 | 0 | 1747 |
| `wsi.xlib.*` @1/4 | 18 | 0 | 967 |
| `image.texel_view_compatible.*` @1/16 | 25 | 2 | 515 |

The CTS runner (`hw-group.sh`, `deqp-hw-wrap.sh`), the sweep runner and
plan, and `gldraws` are now tracked under `driver/tools/cts/` and
`driver/tools/gldraws/`; run from those copies on the laptop they gave
the same results (`api.smoke` 8 Pass, `bind_point` 48 ExpectedFail,
`sweep.sh` on `synchronization2` Pass 2 as in hw-release). Adding them
under `driver/` changes the `g4vk-<hash>` of a build from the tagged tree
again; the library is not affected (the tools are not compiled into it).

`docs/install.md` followed as written into a scratch prefix: install,
`vulkaninfo --summary` (GM45, 1.1.368, conformanceVersion 0.0.0.0) and
`vkcube` work; the document was corrected where it was wrong or silent.

## Small frames, round 2 (perf-frame2; verified on the X200s, hw-int17)

Round against the three places where crocus stays ahead after perf-frame
(hw-int16, g4vk / crocus): `draws 10 same` 0.218 / 0.176 ms, the bare
800x600 clear 0.711 / 0.683 ms, vkmark effect2d blur 91 / 95 fps. Not part
of the 1.0 release candidate. Every change is on by default and has a
`G4VK_DEBUG` switch that restores the old behaviour. Verified on the
X200s in hw-int17 (below, "Verification on the X200s"): no hang, no
changed image, 0.002-0.005 ms per frame gained, all three stay on; the
blur comparison of hw-int16 was not like for like (vkmark's IMMEDIATE
against glmark2's swap interval 0; vkmark's default MAILBOX gives 98 fps).

### Analysis (host, no-op shim)

Instructions per frame are callgrind's (I(70) - I(20)) / 50 (record,
submit, wait); batch contents from `INTEL_DEBUG=bat`, ioctls from a
wrapper in front of the shim, memset/memcpy callers from a preload that
counts bytes per call site.

* `draws 10 same`, user CPU: on the host the driver-only count was
  already below crocus's (about 37k against 44k, perf-frame), so the
  hardware gap is not instruction count. What the Core 2 pays more for
  than the host: writes through the write-combined batch and state maps
  (crocus records into a cached shadow copy on non-LLC parts,
  `crocus_batch.c` `use_shadow_copy`) and cache misses. Per frame g4vk
  zeroed 592 bytes of state BO through the WC map, 544 of them right
  before the caller wrote all of them (CURBE, draw parameters, clear
  vertices): change 3 below. The other memsets per frame (about 9.9 KB)
  go to cached memory: the runtime's `vk_dynamic_graphics_state_clear`
  (2 KB, once per recording), `vk_common_CmdBeginRenderPass2`, the
  rendering state at begin/end (600 B each) and the internal draw's stack
  state; the latter are kept (the checkdirty comparison and partly
  initialised arrays depend on them).
* Full dynamic-state copy: the first pipeline bind of every recording is
  the runtime's `vk_dynamic_graphics_state_copy` (1.34k instructions per
  frame of `draws 10 same`). A memo of that copy (the pipeline state
  compared byte-wise, the result applied by one copy) was built and
  measured: 88.175k -> 88.171k instructions per frame, because the
  compare of the 1.3 KB state costs what the copy's per-field compares
  cost. Dropped, not committed.
* Begin/end render pass and present: begin/end rendering are 600-byte
  memsets and copies of the rendering state in cached memory, no ioctl.
  The X11 present path is the common WSI's: with `SYNC_FD` semaphore
  export and kernel dma-buf sync-file import/export, `vkQueuePresentKHR`
  submits a signal-only batch for the swapchain's `dma_buf_semaphore`
  (no command buffers: g4vk's trivial batch, one more execbuffer and ring
  request per frame), exports it as a sync file and imports it into the
  image's dma-buf, where crocus's DRI3 path relies on the implicit fence
  of its one execbuffer. g4bench does not present, so the host has no
  number for it; an execbuffer-free signal-only submission (merging the
  wait semaphores and the queue's last fence into the signalled syncobjs)
  touches every semaphore and fence path and is left for a round with
  hardware numbers (see the hardware list, step 3).
* Wait strategy: both drivers sleep in one `SYNCOBJ_WAIT` per frame;
  g4vk's (through the runtime) carries `WAIT_FOR_SUBMIT`, crocus's
  `WAIT_ALL`, the same wait once the execbuffer is in. Not changeable
  without a runtime patch and not expected to matter; the C3 idle-state
  effect of hw-int16 stays the likely part of the wakeup difference.
* GPU side of `draws 10 same` (+0.005 ms): per frame g4vk sent 696 bytes,
  42 commands, with 4 MI_FLUSH and 4 PIPE_CONTROL; crocus 688 bytes
  (8 objects against g4vk's 6). Two pairs repeated the pair just
  before them: change 2. The load-op clear was a 6-vertex TRILIST through
  the CLIP unit against blorp's 3-vertex RECTLIST: change 1.
* Bare clear: the same two findings (344 bytes, 25 commands against
  crocus's 256 / 12); the remaining difference is the render context
  that g4vk emits every batch (Gen4 has no hardware contexts) and the
  VS/SF/WM unit state of the clear draw, which blorp also emits.
* vkmark blur: `fill 800 600 1 blur` is a clear plus one draw (448 bytes
  after this round, 488 before); load op CLEAR, store op STORE, no
  resolve, one sampler, no flush between passes beyond the end-of-pass
  barrier (trimmed to one by change 2). The FS is the same elk program
  as crocus's (perf-frame). What is left on the g4vk side is the present
  path above and the per-frame floor.

### Changes (each with a G4VK_DEBUG switch for A/B)

| # | change | switch (undo) | commit |
|---|---|---|---|
| 1 | Clears draw one RECTLIST rectangle in screen space (3 vertices, CLIP off, SF viewport transform off, as blorp on Gen4); copy, resolve and blit draws keep two triangles | `norectclear` (47) | g4vk: clears draw one RECTLIST rectangle, as blorp does |
| 2 | A barrier right after an equal one in the same batch BO is left out (unless the texture invalidate it lacked is due); STATE_BASE_ADDRESS's texture invalidate and the framebuffer's MI_FLUSH right after the render context are left out (the hw-int6 `xsbatexinv` / `xfbflush` experiments, now default); counters `barriers_trimmed`, `flushes_trimmed` | `noflushtrim` (48) | g4vk: leave out flushes that repeat the one just before |
| 3 | CURBE, draw parameters and clear vertices are allocated without zeroing (written in full through the WC map) | `nostateraw` (49) | g4vk: state allocations written in full are not zeroed first |

### Host numbers

Instructions per frame (callgrind; each switch alone against default,
which has all three changes; "all three" = `norectclear,noflushtrim,nostateraw`,
the behaviour of 335540e):

| case | all three (before) | `norectclear` | `noflushtrim` | `nostateraw` | default (after) |
|---|---|---|---|---|---|
| draws 10 same | 88671 | 88177 | 88506 | 88238 | 88143 |
| fill 800 600 0 flat | 71997 | 71561 | 71877 | 71578 | 71507 |
| fill 800 600 1 blur | 86885 | 86380 | 86688 | 86460 | 86332 |
| draws 1000 one | 84784 | 84300 | 84631 | 84372 | 84273 |

Batch per frame (last batch of the run, `INTEL_DEBUG=bat`) and other
per-frame figures:

| case | before | after | crocus |
|---|---|---|---|
| draws 10 same | 696 B, 42 commands, 4 MI_FLUSH, 4 PIPE_CONTROL | 656 B, 38, 2, 2 | 688 B |
| fill 800 600 0 flat | 344 B, 25, 4, 4 | 304 B, 21, 2, 2 | 256 B, 12 |
| fill 800 600 1 blur | 488 B, 33, 4, 4 | 448 B, 29, 2, 2 | - |
| clear vertices per rectangle | 6 | 3 | 3 |
| state bytes per frame (`draws 10 same`) | 1016 | 968 | - |
| memset bytes per frame, `draws 10 same` (WC part) | 10416 (592) | 9872 (48) | - |
| ioctls per frame | 3 (`EXECBUFFER2`, `SYNCOBJ_WAIT`, `SYNCOBJ_RESET`) | 3 | 10 |

g4bench record+submit time under the shim (median of 5 interleaved runs
of the per-run minimum, 300 frames) is equal in every mode to the
microsecond (0.004 ms `draws 10 same`, 0.003 bare clear, 0.004 blur,
0.021 `draws 1000 same`, 0.139 `draws 1000 tex`): the host is not where
these changes show. The expected saving is on the GPU (two flush pairs
and three vertices and a CLIP pass less per frame, no split tiles in the
clear) and in WC write traffic, so the effect is for the X200s to show.

### Verification on the host

Driver tree g4vk-55b955b023ac (the three commits, before this STATUS
section):

* Zero warnings in `vulkan_gen4` (`-Action mesa -Slot ubopush2`).
* simtest PASS 957 (none expected by the baseline, none outside it).
* shim-gate PASS.
* g4val quick tier: default CLEAN (0 findings above WARN, so no C-11
  finding for the RECTLIST clears: CLIP not in NORMAL mode, viewport
  transform off). `--debug-a checkdirty` CLEAN. `--debug-a
  norectclear,noflushtrim,nostateraw` (mode A with the old behaviour, B
  and N with the new): 0 findings above WARN, verdict DIFF, 0 STRUCTURE
  in every workload; the 213 DIFF groups with clears are exactly the
  seven components of the RECTLIST clear (3DPRIMITIVE topology and vertex
  count, CLIP_STATE and the CLIP kernel and viewport not used, SF_STATE
  Viewport Transform Enable, the clear's vertex buffer state and
  contents), and the "flushes before the event" summaries of A and B are
  equal at every event, so the trimmed flushes changed no flush state in
  force. The other groups are contents of objects that the GPU writes
  (no-op under the shim) in `clear-17`, `copy-21`, `tex-3`-`5`,
  `shadowcube-0` (DATA in the default run as well), `glsl-2` (UNSTABLE)
  and `sync-0` (a 256 KiB and a 32 KiB object, the sizes of the state and
  batch BOs, recycled through the BO cache: their stale bytes differ with
  the old batch and state contents).
* Batch contents: in `noflushtrim` against default the packet sequences
  differ only by the left-out MI_FLUSH / PIPE_CONTROL pairs (after
  STATE_BASE_ADDRESS and at the end of the batch); `nostateraw` changes
  no batch or state byte that is read (the zeroed bytes were
  overwritten). `norectclear` is the one change of GPU state: the clear's
  PIPELINED_POINTERS (Clip Enable), SF unit (Viewport Transform Enable)
  and 3DPRIMITIVE (topology, vertex count) differ, by intent.
* g4bench toggle classes (12 classes and 10 cases) in default,
  `checkdirty` and all three switches plus `checkdirty`: 66 of 66 runs
  rc 0, no assertion or checkdirty message.
* The commits were split from one gated tree; the two intermediate
  commits were not built on their own.

### Risks

* RECTLIST: the SNA hazard of docs/research/07 F1 was seen with RECTLIST
  and SNA's own SF kernel; blorp has cleared with RECTLIST on the GM45
  under crocus for years with the elk triangle SF kernel, which g4vk
  uses as well. A wrong pixel at a clear edge (4x scaled, offset render
  areas, layered clears) or a hang would show in steps 1 and 4.
  `norectclear` is the undo.
* Flush trim: a barrier is only left out when nothing was emitted
  between it and an equal or stronger one in the same batch BO; a
  missing flush would show as stale texture reads in
  `synchronization.*`, `renderpasses.*` or `api.copy_and_blit.*`.
  `noflushtrim` is the undo.
* State raw: a caller that leaves a byte unwritten would read garbage;
  the three callers write every byte (CURBE: `ndw * 4` bytes copied,
  parameters: 4 dwords, vertices: every component).
* Baseline: unchanged (no conformance result is expected to move).

None of the risks showed on the X200s (hw-int17, below).

### Hardware list (perf-frame2)

Build of this branch as current (debugoptimized; hw-int17 measured the
release build, the shipped type, and ran the CTS guard on the
debugoptimized one), environment as in
hw-int16 (`source ~/g4vk-test/perf/g4bench/env.sh gen4`, `DISPLAY=:0`,
screen unblanked), g4bench rebuilt from this tree.
`OLD=norectclear,noflushtrim,nostateraw`. After each step
`/sys/class/drm/card0/error` and `dmesg | grep -c "GPU HANG"`.

1. g4bench, 5 interleaved runs, 300 frames (1000 for `draws 10`), median
   of the per-run minimum: `draws 10 same`, `draws 1 same`,
   `draws 1000 one`, `draws 1000 same`, `draws 1000 tex`,
   `fill 800 600 0 flat`, `fill 256 256 0 flat`, `fill 800 600 1 blur`,
   `G4B_DEPTH=1 draws 10 same`, `G4B_DEPTH=1 fill 800 600 0 flat`, and
   `G4B_SAMPLES=4 fill 800 600 0 flat` if the build has it; modes
   default, `$OLD` and each switch alone; crocus `gldraws` the same day.
   Images identical across the modes (`cmp` of the dumped frames). Targets:
   `draws 10 same` below 0.218, the bare clear below 0.711.
2. ftrace split of hw-int13 for `draws 10 same` and the bare clear,
   default and `$OLD`: GPU time per batch (request add to retire) is
   where changes 1 and 2 show; user CPU from wait return to execbuffer
   for change 3.
3. vkmark default and `$OLD`: 3 runs of `effect2d:kernel=blur` (target
   crocus 95 fps), `clear`, `shading`. Same session, `effect2d:kernel=blur`
   with an ftrace of `i915_request_add` and the ioctls per frame
   (`strace -c -f` over 10 s): confirms whether present adds the second
   execbuffer per frame described above, the input for an
   execbuffer-free signal-only submission.
4. CTS guard against a fresh baseline copy: `api.image_clearing.*`,
   `renderpass.*` 1/4 (load op clear and `vkCmdClearAttachments`,
   multisample variants), `renderpass2.*` 1/8, `dynamic_rendering.*` 1/8,
   `draw.*` 1/4, `synchronization.basic.*`, `synchronization.op.*` 1/8,
   `memory.pipeline_barrier.*`, `api.copy_and_blit.*` 1/8,
   `pipeline.monolithic.multisample.*` 1/4, `wsi.xlib.*` 1/2, g4bench
   `run-toggle.sh` and `run-bindcache.sh` in default and `checkdirty`;
   0 unexpected, HANG count unchanged. Per change: 1 reaches
   `api.image_clearing.*`, the `renderpass*`/`dynamic_rendering*`
   clears and the multisample clears; 2 reaches `synchronization.*`,
   `memory.pipeline_barrier.*`, `renderpass*` and `api.copy_and_blit.*`;
   3 reaches every draw (`draw.*`, `pipeline.*`) and every clear.

### Verification on the X200s (hw-int17, 2026-11-28)

Session after the RAM upgrade (8 GiB, cold boot; kernel 6.8.12-x200s-slim
as before, `GPU HANG` count 0 at the start). Tree: this branch with main
merged (docs, tools and licence headers), driver hash g4vk-0e2a01fb2c68.
Both build types built in slot `hw` with zero warnings in `vulkan_gen4`
(66 objects each), `simtest -Slot hw` PASS (957). Deployed with
`deploy-to-x200.ps1 -Keep 10`: release (library sha256 df255d555770) as
`current` for the session, debugoptimized (ae0f94a7bbc8) through a private
`X200_PREFIX` for the CTS guard and the assertion runs. Reference `ref` =
the 1.0 candidate g4vk-9b82019f6a01 release (b81aaf87da7e, the swept
library) through a private prefix, measured the same day; every timing
below is from today, after the RAM upgrade, and is compared only with
numbers of today. The library of each mode was checked (`LD_DEBUG=libs`,
`/proc/<pid>/maps` of vkmark and Quake3e). `GPU HANG` 0 and error state
clear after every step; laptop time about 64 minutes.

#### First contact and clear images

One process per step, watchdog sysctls, screen kept unblanked:

* `cleartest` (a session tool, offscreen): load-op clears with partial
  render areas, `vkCmdClearAttachments` with several rectangles, edge rows
  and columns, 1x1 and 3x1 targets, a dynamic scissor set before the clear
  (which a clear ignores), a 4-layer framebuffer with per-layer rectangles
  and a single-layer view of layer 2, two colour attachments (one
  load-cleared, one loaded, rectangles on one and on both), R8G8B8A8,
  B8G8R8A8 257x129, R32G32B32A32_SFLOAT, R32_UINT, D24_UNORM_S8_UINT and
  D16_UNORM (depth-only, stencil-only and combined rectangles, load-op
  clear of depth with stencil loaded, colour + depth/stencil load-op
  clears), and a 4x colour target with a 4x D24S8 beside it resolved into
  1x (partial-area resolve, then a full resolve after edge rectangles).
  Every texel is checked against a CPU model and dumped. In default, `old`,
  each switch alone, the debugoptimized build and the debugoptimized build
  under `old`: 14 cases ok, 0 texels off the model, and the dumps are
  byte-identical to `ref`'s (D32_SFLOAT_S8_UINT is not supported and was
  skipped in every mode).
* vkcube rc 0; g4bench `fill` 800x600, 256x256 and 257x131 (bare clears),
  `fill ... 1 blur`, `fill ... 3 tex`, `draws 10 same`, `draws 1000
  same|tex|one`, `geom 1000 phong`, `toggle all` (every class, the 4x
  `msmask` and `clear` classes included) and `G4B_DEPTH=1` fill and
  `draws 10`: 46 of 46 images of default, debugoptimized and `old`
  identical to `ref`'s; `toggle all` on the debugoptimized build without an
  assertion or error line.
* vkmark (IMMEDIATE, all scenes) 294, blur 91, clear 469; Quake3e timedemo
  640x480 267.4 fps, no driver message.

No hang and no wrong image: the RECTLIST clear holds on the GM45.

#### g4bench A/B (hardware list step 1)

ms per frame, mean of the run, median of 5 interleaved runs (1000 frames
for `draws 1`/`draws 10`, 100 for the 1000-draw cases, 300 for `fill`),
`G4B_SETS=2`, counters off, release build. `old` =
`norectclear,noflushtrim,nostateraw` (the behaviour of the 1.0 candidate,
same library); `ref` = the 1.0 candidate's own library. "Normal" is the
default idle policy, "no C3" holds `/dev/cpu_dma_latency` at 0 for the run
(hw-int16 method). crocus = the distribution's crocus, `gldraws`, same day.

| case | default | `old` | `norectclear` | `noflushtrim` | `nostateraw` | `ref` | crocus |
|---|---|---|---|---|---|---|---|
| draws 10 same, normal | 0.212 | 0.214 | 0.213 | 0.214 | 0.213 | 0.215 | 0.176 |
| draws 10 same, no C3 | 0.163 | 0.165 | 0.165 | 0.164 | 0.165 | 0.165 | 0.155 |
| draws 1 same, normal | 0.210 | 0.213 | 0.211 | 0.212 | 0.211 | 0.213 | 0.175 |
| draws 1 same, no C3 | 0.161 | 0.163 | 0.163 | 0.162 | 0.161 | 0.169 | 0.151 |
| `G4B_DEPTH=1` draws 10 same, normal / no C3 | 0.217 / 0.167 | 0.220 / 0.169 | 0.218 / 0.168 | 0.219 / 0.168 | 0.217 / 0.169 | 0.220 / 0.169 | - |
| draws 1000 one, normal | 0.274 | 0.279 | 0.276 | 0.278 | 0.275 | 0.278 | 0.276 |
| draws 1000 one, no C3 | 0.247 | 0.252 | 0.247 | 0.247 | 0.252 | 0.250 | 0.241 |
| draws 1000 same, normal / no C3 | 0.399 / 0.368 | 0.395 / 0.366 | 0.396 / 0.365 | 0.397 / 0.365 | 0.394 / 0.367 | 0.394 / 0.363 | - |
| draws 1000 tex, normal / no C3 | 1.569 / 1.541 | 1.575 / 1.536 | 1.579 / 1.530 | 1.572 / 1.533 | 1.578 / 1.545 | 1.558 / 1.510 | - |
| fill 800 600 0 flat (bare clear), normal | 0.706 | 0.711 | 0.707 | 0.708 | 0.707 | 0.710 | 0.682 |
| fill 800 600 0 flat, no C3 | 0.681 | 0.685 | 0.683 | 0.682 | 0.681 | 0.685 | 0.661 |
| fill 256 256 0 flat, normal / no C3 | 0.183 / 0.161 | 0.187 / 0.165 | 0.183 / 0.161 | 0.184 / 0.163 | 0.183 / 0.161 | 0.186 / 0.164 | 0.167 / 0.144 |
| `G4B_DEPTH=1` fill 800 600 0 flat, normal / no C3 | 0.714 / 0.688 | 0.716 / 0.692 | 0.716 / 0.689 | 0.714 / 0.689 | 0.714 / 0.688 | 0.718 / 0.692 | - |
| fill 800 600 1 blur, normal / no C3 | 12.641 / 12.594 | 12.651 / 12.597 | 12.645 / 12.593 | 12.651 / 12.602 | 12.651 / 12.607 | 12.650 / 12.601 | - |

* Every case with a clear and few draws gains 0.002-0.005 ms per frame
  under both idle policies (bare clear 0.711 -> 0.706 and 0.685 -> 0.681,
  the 256x256 clear 0.187 -> 0.183, `draws 10 same` 0.214 -> 0.212 and
  0.165 -> 0.163, `draws 1000 one` 0.279 -> 0.274); the per-run values
  do not overlap in the bare clear (default 0.705-0.708, `old`
  0.709-0.712). The changes share it: each switch alone gives back
  0.001-0.002 (the flush trim the most in the normal-policy clear, the
  RECTLIST in the no-C3 clear and the small loops, `nostateraw` 0.005 in
  `draws 1000 one` without C3).
* The 1000-draw cases with state (`same`, `tex`) do not move beyond their
  run spread (0.390-0.404 and 1.55-1.60 per run): the three changes add
  nothing per draw that is not per frame, and the sign of the difference
  changes between the policies and the switches.
* The hardware list's targets are met (`draws 10 same` below 0.218: 0.212;
  bare clear below 0.711: 0.706), but `ref` today gives 0.215 and 0.710,
  so the round's own gain is the 0.002-0.005 above, not the distance to
  yesterday's numbers.
* The 1-/10-draw loops are no longer slower than `old` at the normal
  idle policy (the hw-int16 exception): default is the fastest mode in
  both policies here.

#### ftrace split (step 2)

`sys_enter/exit_ioctl`, `i915_request_add`, `dma_fence_signaled`; 300
frames, median of the last 250, ms:

| segment | default 10 same | `old` 10 same | `ref` 10 same | crocus 10 same | default clear | `old` clear | `ref` clear | crocus clear |
|---|---|---|---|---|---|---|---|---|
| frame period, normal | 0.205 | 0.210 | 0.211 | 0.177 | 0.711 | 0.712 | 0.720 | 0.680 |
| user CPU: wait return to execbuffer | 0.036 | 0.036 | 0.043 | 0.027 | 0.051 | 0.051 | 0.051 | 0.030 |
| execbuffer entry to `i915_request_add` | 0.015 | 0.016 | 0.016 | 0.016 | 0.026 | 0.026 | 0.026 | 0.027 |
| `i915_request_add` to fence signalled (GPU) | 0.128 | 0.130 | 0.130 | 0.125 | 0.604 | 0.607 | 0.608 | 0.600 |
| fence signalled to wait return | 0.018 | 0.023 | 0.018 | 0.015 | 0.023 | 0.023 | 0.024 | 0.022 |
| work after the execbuffer, before the wait | 0.003 | 0.003 | 0.003 | 0.015 | 0.004 | 0.004 | 0.004 | 0.030 |
| frame period, no C3 | 0.167 | 0.169 | 0.169 | 0.159 | 0.691 | 0.694 | 0.694 | 0.669 |
| GPU, no C3 | 0.110 | 0.112 | 0.112 | 0.107 | 0.601 | 0.605 | 0.604 | 0.598 |
| user CPU, no C3 | 0.034 | 0.034 | 0.034 | 0.026 | 0.047 | 0.047 | 0.047 | 0.027 |

* Changes 1 and 2 show where expected, on the GPU: 0.002 ms per frame in
  `draws 10 same`, 0.003-0.004 in the bare clear. Change 3 does not show
  in the user CPU (0.036 both; the zeroed 544 bytes are below the
  resolution).
* What is left in `draws 10 same` against crocus (normal policy, traced,
  0.028 ms): user CPU +0.009, GPU +0.003, wakeup +0.003, and crocus
  overlaps 0.015 ms of its own work with the GPU (between execbuffer and
  wait) where g4vk does 0.003. Without C3: 0.008 ms (0.167 / 0.159), user
  CPU +0.008, GPU +0.003.
* Bare clear (0.024 ms behind untraced, 0.031 traced): the GPU is level
  (0.604 / 0.600) and so is the kernel submit. The gap is the CPU part
  before the execbuffer, 0.051 against 0.030 ms: crocus does about the
  same CPU work per frame (0.030 before and 0.030 after its execbuffer,
  0.060 in all against g4vk's 0.055) but half of it after the execbuffer,
  while the GPU clears. g4bench's loop records the next frame only after
  the wait returns, so all of g4vk's CPU time is serial with the GPU. The
  work crocus does after its execbuffer is the end of `_crocus_batch_flush`
  (BO references dropped, `crocus_batch_reset`: new command and state BOs
  from the cache, a new signal syncobj, dirty state reset; its GEM_BUSY and
  SET_DOMAIN ioctls); g4vk's counterpart (kept batch and state BOs, the
  per-recording reset) runs in the next `vkBeginCommandBuffer`, after the
  wait. Moving it behind the execbuffer (resetting a submitted command
  buffer's recording state at submit time) is a candidate for part of the
  0.02 ms, not measured; the clear itself costs both drivers the same on the GPU.

#### vkmark and Quake3e (step 3)

vkmark (IMMEDIATE as in hw-int16, `effect2d:kernel=blur`, `clear`,
`shading` gouraud and phong, 3 runs interleaved, median fps) default /
`old` / `ref`: blur 91 / 91 / 91, clear 470 / 469 / 468, gouraud 294 /
294 / 294, phong 206 / 205 / 205; without C3 (2 runs) blur 91, clear 469
in all three. Quake3e timedemo (library and `G4VK_DEBUG` checked per run
in `/proc`): 640x480 default 266.2, 266.8, 266.7; `old` 267.1, 266.4,
266.4; `ref` 266.3, 266.6, 266.6; 1440x900 74.5 / 74.7 / 74.8; without C3
640x480 267.5 / 267.1 / 266.2; no driver message. GPU-bound: the round
does not move them.

#### The present path (step 4)

Per presented frame, from ftrace of the ioctls (`present.py`: an
execbuffer followed by `SYNCOBJ_HANDLE_TO_FD` or `IMPORT_SYNC_FILE` before
the next wait or execbuffer is the WSI's signal-only submission) and
`strace -c -f` over 5 s scenes and vkcube's 600 frames; current build,
default switches:

| per frame | g4vk vkmark blur (IMMEDIATE) | g4vk vkmark clear (IMMEDIATE) | g4vk vkcube | crocus glmark2-es2 blur | crocus glmark2-es2 build |
|---|---|---|---|---|---|
| `EXECBUFFER2` | 2 (work + signal-only) | 2 | 2 | 1 | 1 |
| sync-file and syncobj handling | `SYNCOBJ_HANDLE_TO_FD` 1, `IMPORT_SYNC_FILE` 1, `EXPORT_SYNC_FILE` 2, `SYNCOBJ_FD_TO_HANDLE` 2, `SYNCOBJ_CREATE`/`DESTROY` 2 each | the same | `EXPORT_SYNC_FILE` 1, `FD_TO_HANDLE` 1, `CREATE`/`DESTROY` 1 each, `HANDLE_TO_FD` 1, `IMPORT` 1 | `SYNCOBJ_CREATE`/`DESTROY` 1 each | the same |
| waits | `SYNCOBJ_WAIT` 2, `GEM_WAIT` 1, `SYNCOBJ_RESET` 3 | `SYNCOBJ_WAIT` 3, `SYNCOBJ_RESET` 4 | `SYNCOBJ_WAIT` 2, `GEM_WAIT` 1, `RESET` 3 | `SYNCOBJ_WAIT` 1 | 1 |
| other | - | - | - | `SET_DOMAIN` 4, `GEM_BUSY` 2 | the same |
| ioctls in all | about 18 | about 20 | about 14 | about 10 | about 10 |
| X11 `writev` / successful `recvmsg` | 1.1 / 1.1 | - | 1.1 / 1.1 | 1.05 / 1.05 (6.3 `recvmsg` calls, the rest `EAGAIN`) | 1.0 / 1.0 |
| `futex` | 7.8 | - | 12 | 0.2 | 0.05 |

One X request with one reply per frame in both drivers: the X round
trips are equal. The difference is the WSI's implicit-sync emulation
(`wsi_drm_init_swapchain_implicit_sync`: `dma_buf_semaphore` with
SYNC_FD export): at present a signal-only submission (g4vk's trivial
batch, one more execbuffer and ring request), its syncobj exported as a
sync file and imported into the image's dma-buf; at acquire the dma-buf's
fences exported as a sync file and imported into a syncobj. crocus relies
on the kernel's implicit fence of its one execbuffer.

Cost per frame (ftrace timestamps):

| | vkmark blur | vkmark clear | vkcube |
|---|---|---|---|
| ioctl time of the extra path (signal execbuffer, `HANDLE_TO_FD`, `IMPORT`, `EXPORT` x2, `FD_TO_HANDLE` x2, the extra syncobj create/destroy/reset) | 0.039 ms | 0.076 ms | 0.063 ms |
| of it the signal-only execbuffer ioctl (median) | 0.008 | 0.020 | 0.020 |
| CPU span signal execbuffer entry to `IMPORT_SYNC_FILE` exit (median) | 0.018 | 0.045 | 0.043 |
| GPU: signal fence after the work fence (median; an upper bound, X's blits run on the same ring) | 0.042 | 0.104 | 0.30 |
| share of the frame (CPU + GPU) | about 0.7 % of 10.99 ms | about 8 % of 2.13 ms | - |

So the signal-only submission and the sync-file round trip cost
0.04-0.08 ms of CPU and up to 0.04-0.1 ms of ring time per frame: below
1 % in the blur frame, several percent in frames of 2-4 ms (vkmark clear,
Quake3e at 267 fps would be 1.5-3 %).

Present modes, the blur comparison like for like: vkmark's default is
MAILBOX (`vkmark --help`), hw-int16 and the tables above use `-p
immediate`; glmark2-es2 sets swap interval 0 itself (the same 94-95 fps
with `vblank_mode=0` and without it), which on DRI3 is an asynchronous
present, the IMMEDIATE counterpart. Blur, two runs each: vkmark default
98 / 98, MAILBOX 98 / 98, IMMEDIATE 91 / 92, FIFO 50 / 50 (the 50 Hz
panel); glmark2-es2 94 / 95. In IMMEDIATE the vkmark thread blocks once
per frame in a `GEM_WAIT` for 10.75 ms of the 10.99 ms frame (MAILBOX:
0.006 ms per frame), so CPU and GPU run in turn.
Whether the next host round removes the signal-only submission: yes for
frames of a few milliseconds, where it is 2-8 % (CPU and ring time
together); it is not the blur gap. The IMMEDIATE serialisation is not the
driver's either: `G4VK_PERF` shows the `GEM_WAIT` is g4vk's wait before
the UBO-push copies of a SIMULTANEOUS_USE command buffer (`gem_waits` one
per frame, about 5 s of the 5 s scene in IMMEDIATE, 0.5 ms in MAILBOX),
but with `noubopush` (no copy, no wait) IMMEDIATE stays at 91 and MAILBOX
at 98: the frame then waits elsewhere, for the X11 IMMEDIATE path to give
an image back. Like for like (IMMEDIATE against glmark2's swap interval
0) the blur gap stays 91-92 against 94-95 fps; with vkmark's own default
(MAILBOX) g4vk is ahead, 98 against 95. Not measured: where exactly the
IMMEDIATE frame waits without the UBO push (image acquire or the X
idle notification), and the effect of an execbuffer-free signal on
Quake3e.

#### CTS guard (step 5)

Debugoptimized build (assertions on) through its prefix, `hw-group.sh`
with a fresh copy of the 326-entry `driver/ci/g4vk-gm45-fails.txt`:

| group | Pass | ExpectedFail | Skip | reached by change |
|---|---|---|---|---|
| `api.image_clearing.*` (complete) | 13404 | 0 | 32232 | 1, 3 |
| `renderpasses.*clear.*` (complete: load-op clears, `vkCmdClearAttachments`, multisample and layered variants of renderpass1/2) | 14786 | 0 | 8641 | 1, 3 |
| `pipeline.monolithic.multisample.*` @1/4 | 21 | 1 | 2608 | 1, 3 |
| `synchronization.*` @1/8 | 263 | 0 | 7846 | 2 |
| `memory.pipeline_barrier.*` (complete) | 104 | 0 | 80 | 2 |
| `api.copy_and_blit.*` @1/8 | 4207 | 0 | 21080 | 2 |
| `renderpasses.*` @1/8 | 2920 | 0 | 7264 | 1, 2, 3 |
| `draw.*` @1/4 | 239 | 0 | 7088 | 3 |
| `wsi.xlib.*` @1/2 | 24 | 0 | 2014 | present path |
| g4bench `run-toggle.sh`, default and `checkdirty` | 54 of 54 images same in each | | | 1-3 |
| g4bench `run-bindcache.sh`, default and `checkdirty` | 16 of 16 same in each | | | 1-3 |

0 unexpected results, rc 0 in every group, no `checkdirty` message, no
hang, error state clear. The vk-main list of this CTS has no
`dynamic_rendering` group outside `renderpasses` (g4vk does not expose
VK_KHR_dynamic_rendering; its cases are NotSupported). Baseline
unchanged (326 entries).

#### Who is ahead (hw-int17, release builds, crocus the same day)

| benchmark | g4vk default | `ref` (1.0 candidate) | crocus (distribution) | ahead |
|---|---|---|---|---|
| draws 10 same (ms), normal / no C3 | 0.212 / 0.163 | 0.215 / 0.165 | 0.176 / 0.155 | crocus (0.036 / 0.008) |
| draws 1 same (ms), normal / no C3 | 0.210 / 0.161 | 0.213 / 0.169 | 0.175 / 0.151 | crocus (0.035 / 0.010) |
| draws 1000 one (ms), normal / no C3 | 0.274 / 0.247 | 0.278 / 0.250 | 0.276 / 0.241 | level (g4vk 0.002 ahead normal, crocus 0.006 ahead without C3) |
| bare clear 800x600 (ms), normal / no C3 | 0.706 / 0.681 | 0.710 / 0.685 | 0.682 / 0.661 | crocus (0.024 / 0.020) |
| bare clear 256x256 (ms), normal / no C3 | 0.183 / 0.161 | 0.186 / 0.164 | 0.167 / 0.144 | crocus (0.016 / 0.017) |
| draws 1000 same / pc / ubo / tex | 0.399 / - / - / 1.569 | 0.394 / - / - / 1.558 | 0.457 / 1.872 / - / 2.312 (hw-int13) | g4vk |
| vkmark blur (fps), IMMEDIATE / MAILBOX (vkmark default) | 91 / 98 | 91 / - | glmark2-es2 94-95 (swap interval 0) | crocus like for like (4 %); g4vk with vkmark's default |
| vkmark clear, gouraud, phong (fps, IMMEDIATE) | 470, 294, 206 | 468, 294, 205 | - | - |
| Quake3e 640x480 / 1440x900 (fps) | 266.2-266.8 / 74.5 | 266.3-266.6 / 74.8 | 201.3 / 55.9 (hw-app1) | g4vk |

Where g4vk is behind, and the measured reason:

* Small frames (1 or 10 draws): with the CPU kept out of C3, 0.008-0.010
  ms per frame, of which user CPU +0.008 and GPU +0.003 (traced); at the
  normal idle policy the gap grows to 0.035 because the frame's wait
  crosses the C3 residency boundary (hw-int16), and g4vk's longer CPU
  part puts it there more often.
* Bare clear: the GPU part is level (0.604 / 0.600 ms); 0.021 ms of CPU
  work happens before the execbuffer in g4vk that crocus does after its
  execbuffer, overlapped with the GPU (above).
* Blur in IMMEDIATE: the X11 IMMEDIATE present path (above), not the
  fragment shader (same program as crocus's, perf-frame) and not the
  per-frame floor (the signal-only path is 0.7 % of that frame).

#### Defaults

All three changes stay on: together they gain 0.002-0.005 ms per frame in
every case with a clear and few draws, under both idle policies, and the
GPU split shows the expected 0.002-0.004 ms; none costs beyond the run
spread in the 1000-draw cases, vkmark or Quake3e, none changes an image or
a CTS result, and no hang. Each switch alone gives back 0.001-0.005 ms in
at least one case. No default changed, no driver change in this session.

## Small frames, round 3 (perf-frame3; verified on the X200s, hw-int18, with two corrections)

Round for 1.0.1, whose criterion is: ahead of crocus on every measured
benchmark on the X200s. Input is hw-int17 (above): `draws 10 same` 0.212 /
0.176 ms (0.163 / 0.155 with C3 blocked), the bare 800x600 clear 0.706 /
0.682 ms with the gap in the CPU work before the execbuffer (0.051 against
0.030 ms), vkmark blur in IMMEDIATE 91 against glmark2's 94-95 fps, and a
present path of 2 execbuffers and about 14-18 ioctls per frame against
crocus's 1 and 10. Every change is on by default and has a `G4VK_DEBUG`
switch that restores the old behaviour. The hardware list is at the
end, followed by the review that preceded the hardware run (two
corrections: d63c775 and 10f35b9) and the results of hw-int18.

### Present path (work item A)

Why the common WSI asks for the extra work (`third_party/mesa`, read only):

* `wsi_swapchain_init` calls `wsi_drm_init_swapchain_implicit_sync`. If
  the driver can export SYNC_FD semaphores (`wsi_device::
  semaphore_export_handle_types`, filled by `wsi_device_init` from
  `vkGetPhysicalDeviceExternalSemaphoreProperties`) and the kernel has
  dma-buf sync-file import/export (`wsi_drm_check_dma_buf_sync_file_import_export`,
  a probe on a 4 KiB exported allocation), the swapchain gets a
  `dma_buf_semaphore` and the WSI emulates implicit sync itself: at every
  present `wsi_signal_dma_buf_from_semaphore` exports that semaphore as a
  sync file and imports it into the image's dma-buf
  (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`); at every acquire
  `wsi_create_sync_for_dma_buf_wait` exports the dma-buf's fences
  (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`) into a new syncobj for the acquire
  semaphore and fence. Without it the images are allocated with
  `wsi_memory_allocate_info::implicit_sync` and the driver is asked to
  sync them implicitly; acquire semaphores and fences then get the
  runtime's dummy (signalled) payload. This Mesa has no
  `WSI_MEMORY_SIGNAL_SUBMIT_INFO_MESA` / `signal_semaphore_with_memory`
  any more; `implicit_sync` is what replaced them. hasvk and anv take the
  emulation on kernels with sync-file import/export and the
  `implicit_sync` path (`ANV_BO_ALLOC_IMPLICIT_SYNC | IMPLICIT_WRITE`:
  no `EXEC_OBJECT_ASYNC`, `EXEC_OBJECT_WRITE` on the image) on older ones.
* Independently of that, `wsi_common_queue_present` always submits one
  `wsi_queue_submit2_unordered` per present: it waits on the present's
  wait semaphores and signals the image's throttle fence (and the
  `dma_buf_semaphore`). It has no command buffers; with
  `vk_device::copy_sync_payloads` set the runtime copies the wait
  semaphores' payloads into the signals (`vk_device_copy_semaphore_payloads`)
  instead of submitting. hasvk, anv, radv, v3dv, nvk and panvk set it
  (`vk_drm_syncobj_copy_payloads`); g4vk did not, so every present was an
  execbuffer of the trivial batch (one more ring request, flush and
  interrupt).
* Before the copy the runtime waits for the wait semaphores to have a
  fence (`VK_SYNC_WAIT_PENDING`); for binary syncobjs that is a sync-file
  export and close per call (`spin_wait_for_sync_file`: the kernel never
  implemented `WAIT_AVAILABLE` for binary syncobjs), and it resets the
  waited semaphores (one `SYNCOBJ_RESET`). The throttle fence is waited
  for and reset (`SYNCOBJ_WAIT`, `SYNCOBJ_RESET`) at every present.

Changes:

| # | change | switch (undo) |
|---|---|---|
| A1 | Implicit sync by the kernel: SYNC_FD is removed from the WSI's copy of the semaphore export types (the application still sees it), so the swapchain has no `dma_buf_semaphore`; no sync-file export or import at present or acquire (`g4vk_wsi.c`) | `nowsiimplicit` (51) |
| A2 | `copy_sync_payloads` = `g4vk_copy_sync_payloads`: one `SYNCOBJ_TRANSFER` per signal (binary to binary, point 0; the ioctl exists with `DRM_CAP_SYNCOBJ_TIMELINE`, which the provider reports when it has `timeline_wait`); the runtime's sync-file copy for several waits or without the cap; waits on dummy syncs (acquire semaphores under A1) left out. `VK_SYNC_WAIT_PENDING` on binary syncobjs returns at once in IMMEDIATE submit mode (`g4vk_syncobj_wait_many`), where every signal operation has its fence when its call returns | `nowsicopy` (50) |
| A3 | Deferred binary syncobj reset: `vkResetFences` and the runtime's reset of waited semaphores only mark the handle (per-device bitset, 4096 handles); an execbuffer signal, a transfer, a CPU signal or an import replaces the fence and drops the mark; any other use (CPU wait or status query, export, move, execbuffer wait) carries the reset out first; a lock orders carrying a reset out against a submission that replaces the fence; shareable and shared syncs are reset at once (`g4vk_queue.c` "Binary syncobjs") | `nolazyreset` (53) |

What guarantees that the X server or compositor never reads a frame before
it is rendered (A1): every execbuffer that writes a swapchain image passes
its BO with `EXEC_OBJECT_WRITE` (render target, copy and blit relocations:
the invariant `I915_EXEC_NO_RELOC` already relies on, `g4vk_queue.c`
execbuf_submit; storage writes reach an image through a GPU copy from the
CPU job's linear copy, `g4vk_compute.c`), and g4vk never passes
`EXEC_OBJECT_ASYNC`, so i915 installs the request's fence as the
exclusive (write) fence of the BO's reservation object. The X server's
execbuffer that reads the pixmap (glamor/crocus or SNA: implicitly synced
on an imported BO) and a page flip of it wait for that fence. The CPU
never writes a swapchain image. What guarantees that acquire never hands
back an image still being read or scanned out (for GPU work): the X server
returns an image (IdleNotify, then the image's xshmfence, which
`x11_acquire_next_image` awaits) only once it has queued its last read of
it or flipped away from it, and the next g4vk execbuffer that writes the
image waits in the kernel for every fence in the reservation object,
the X server's read among them (implicit sync of a written BO). The acquire
semaphore and fence carry nothing (dummy payload), as with hasvk/anv on
kernels without sync-file import/export: CPU-side, an application cannot
reach a swapchain image's memory. A2: the image's throttle fence and the
`dma_buf_semaphore` (under `nowsiimplicit`) get the fence of the
present's wait semaphore, as the trivial batch gave them; the trivial
batch also ordered them after every earlier execbuffer of the queue,
which the WSI does not rely on (its helper is unordered by design).

### X11 IMMEDIATE (work item B)

What `wsi_common_x11.c` does in IMMEDIATE on Xorg (not Xwayland): the
present thread (`x11_manage_present_queue`) sends `PresentPixmap` with
`XCB_PRESENT_OPTION_ASYNC` (and `ASYNC_MAY_TEAR` if the server has the
capability) and does not wait for the image's fence (it does so only for
MAILBOX on Xorg, `need_fence_wait`, so that a queued image is complete);
FIFO alone waits for COMPLETE events. The event thread hands images back
through the acquire queue as IDLE events arrive; acquire awaits the
image's xshmfence. The image count is the application's request
(`x11_surface_create_swapchain`; `minImageCount` 3 from
`x11_get_min_image_count`, vkmark asks for max(minImageCount, 3)); g4vk
passes no driconf options (`dri_options` NULL), so no
`vk_x11_override_min_image_count`, `strict_image_count` or
`ensure_min_image_count` applies; `wsi_device::sw` is false; same-GPU
legacy scanout images need no blit. Nothing in the driver's
configuration makes an IMMEDIATE frame wait for the previous one. The
driver-visible difference against crocus in that path was A1/A2:
with the dma-buf semaphore the acquire fence vkmark waits for at the
start of a frame (`next_vulkan_image`: `waitForFences` on the frame
slot's acquire fence) carried the dma-buf's fences at acquire time,
which include the X server's copy of the image's previous use; with A1
it is the dummy payload, as crocus's DRI3 back buffers have no such wait
on the client side (`loader_dri3_helper.c` waits for the buffer's
xshmfence only). The remaining measured wait (hw-int17) was g4vk's own
`GEM_WAIT` before the UBO-push copies of vkmark's SIMULTANEOUS_USE
command buffers, which did not change fps when removed (`noubopush`),
so the IMMEDIATE frame is GPU-bound there: the X server's copy of each
async present runs on the same ring. Whether A1 changes the blur
number is for the hardware list (step 3); no IMMEDIATE-specific change
was made.

### Work behind the execbuffer (work item C)

Instructions between the return of the frame's `SYNCOBJ_WAIT` and the
entry of its `EXECBUFFER2` ("pre", the CPU work the GPU waits for in a
record-submit-wait loop) and from the return of the execbuffer to the
next wait ("post", overlapped with the GPU), from callgrind with
collection switched at the ioctls (`cgtoggle.so`, collection off inside
every ioctl; (I(70) - I(20)) / 50):

| case | pre / post, `nopresubmitreset,nolazyreset` (before) | `nopresubmitreset` | `nolazyreset` | default |
|---|---|---|---|---|
| draws 10 same | 35854 / 1038 | 35785 / 1068 | 35257 / 1654 | 35159 / 1684 |
| fill 800 600 0 flat (bare clear) | 19327 / 910 | 19258 / 940 | 18724 / 1526 | 18663 / 1556 |
| draws 1 same | 31351 / 1038 | 31300 / 1068 | 30764 / 1654 | 30684 / 1684 |
| draws 1000 one | 31948 / 1038 | 31882 / 1068 | 31353 / 1654 | 31279 / 1684 |

| # | change | switch (undo) |
|---|---|---|
| C1 | A ONE_TIME_SUBMIT primary (not SIMULTANEOUS_USE) gets the GPU-independent part of its next reset right after its submission's last execbuffer, while the GPU runs it (`g4vk_cmd_buffer_submitted`): the runtime's dynamic graphics state clear (about 2 KB of memset) and render-pass state reset, the driver's recording state (`cmd_buffer_reset_state`). The BOs stay until the reset (the kept first batch and state BOs are reused without a busy check, which needs the command buffer idle). A per-command-buffer lock is held from before the first execbuffer to the end of that work; every reset and the destruction take it (another thread may reset the command buffer once the GPU has finished, before vkQueueSubmit has returned) | `nopresubmitreset` (52) |

C1 moves about 600 instructions per frame from before the execbuffer to
after it (A3 another 60-100 plus one ioctl, below). What the "pre" part is
made of after the round (bare clear, 18.7k): the recording 15.3k (the
load-op clear draw 9.1k: unit state, bindings, viewport, CURBE, render
context 0.4k; the runtime's render-pass begin/end 1.4k), `vkQueueSubmit`
up to the ioctl 2.5k (the runtime's submit allocation and the driver's
execbuffer building), `vkBeginCommandBuffer` 0.3k (was 0.9k). None of
that depends on anything but the application's next calls: it cannot
move behind the previous frame's execbuffer. Preparing the next batch
(the render context) behind the execbuffer would need a second batch BO
(the kept one is in flight until the wait) and its `GEM_BUSY`; the
render context is 0.4k instructions: not done.

### Remaining user CPU (work item D)

* `vk_dynamic_graphics_state_copy` at the first pipeline bind (1.27k
  instructions per frame) stays: the runtime copies field by field and
  marks only changed fields; a whole-structure copy for a freshly reset
  state would also copy the fields the pipeline does not set (the
  pipeline's leftovers instead of the defaults), and the memo of
  perf-frame2 measured no gain. Not changed.
* Memsets: the dynamic-state clear (2 KB) now runs after the execbuffer
  (C1). The render-pass state of `vk_common_CmdBeginRenderPass2` /
  `CmdEndRenderPass2` (about 600 bytes each) is the runtime's; avoiding it
  needs a runtime change or the driver's own render-pass layer: not done.

### Wait and C3 (work item E)

* Both drivers sleep in one `SYNCOBJ_WAIT` per frame. g4bench waits
  with `vkWaitForFences` and then `vkResetFences` (one `SYNCOBJ_RESET` in
  the serial part of the frame); `gldraws` calls `glFinish`, whose wait
  is crocus's batch syncobj and needs no reset (crocus creates a new
  syncobj after its execbuffer, overlapped). A3 removes that ioctl:
  g4bench frames now have 2 ioctls (`EXECBUFFER2`, `SYNCOBJ_WAIT`).
* hw-int17's split: the C3 effect is in the "request add to fence
  signalled" segment (+0.018 ms for both drivers against no C3; the CPU
  leaves C3 before the interrupt handler signals the fence); "fence
  signalled to wait return" is 0.018 against 0.015. g4vk's frame does
  not sleep longer than crocus's in a way the driver controls: the wait
  begins 0.003 ms after the execbuffer (crocus: 0.015, its batch reset),
  so the sleep is 0.012 ms longer, C1 and A3 shorten that.
* A bounded spin before the blocking wait: the GPU part of these frames
  is 0.11-0.13 ms (`draws 10`) and 0.6 ms (clear); a spin of tens of
  microseconds ends before the GPU does and still sleeps, one of 0.13-0.6
  ms busy-waits a core for most of the frame. The fence wait timeout of
  `SYNCOBJ_WAIT` is jiffies-based (no short timed sleep to keep the CPU
  out of C3). Not implemented: neither conservative nor effective for
  the measured frames.

### Host numbers

No-op drm-shim (`INTEL_STUB_GPU_PLATFORM=g4x`), release-like
debugoptimized build of the final tree (g4vk-146e19d45257), valgrind
3.18 callgrind, slot ubopush2. Tools (git-ignored,
`artifacts/perf-frame3/`): `cgtoggle.so` (collection between the return
of `SYNCOBJ_WAIT` and the entry of `EXECBUFFER2`, or the reverse, off
inside every ioctl), `ioctlcount.so` (ioctls by number, DRM and dma-buf),
`hlpresent` (VK_EXT_headless_surface present loop: 2 frames in flight,
ONE_TIME_SUBMIT clear of the acquired image, 800x600, fence wait and
reset per frame), `fakeprime.so` (the shim has no PRIME export: memfd
dma-bufs, dma-buf sync-file export/import and `SYNCOBJ_TRANSFER`
emulated with the shim's own syncobj ioctls), `DRM_SHIM_SYNCOBJ=1`.
Shim time is not a measure; instruction counts include the shim's ioctl
emulation (about 17k instructions per ioctl) where marked.

g4bench frames (per frame; "pre" and "post" as in work item C, ioctls
excluded; `ioctls` from `ioctlcount.so`, (count(N2) - count(N1)) /
(N2 - N1)):

| case | `$OLD` pre / post | default pre / post | ioctls `$OLD` -> default |
|---|---|---|---|
| draws 10 same | 35854 / 1038 | 35159 / 1684 | 3 -> 2 |
| draws 1 same | 31351 / 1038 | 30684 / 1684 | 3 -> 2 |
| draws 1000 one | 31948 / 1038 | 31279 / 1684 | 3 -> 2 |
| fill 800 600 0 flat | 19327 / 910 | 18663 / 1556 | 3 -> 2 |

`$OLD` = `nowsicopy,nowsiimplicit,nopresubmitreset,nolazyreset` (the
`$OLD` columns were measured as `nopresubmitreset,nolazyreset`: g4bench
does not present, the WSI switches do not reach it). The
default frame is `EXECBUFFER2` and `SYNCOBJ_WAIT`; `$OLD` adds
`SYNCOBJ_RESET` (crocus under the same shim: `EXECBUFFER2`, `GEM_BUSY`
2, `SET_DOMAIN` 4, `SYNCOBJ_CREATE`, `DESTROY`, `WAIT`; all but the wait
after its execbuffer). Per change (each switch alone against default):
C1 -626 / +616 instructions (draws 10 same; -595 / +616 for the clear),
A3 -98 / +30 and one ioctl. Execbuffer contents are unchanged (same
objects, relocations and batch length in every mode).

Present loop (FIFO; IMMEDIATE gives the same counts on the headless
surface), per presented frame:

| mode (state) | ioctls | of which | instructions incl. shim |
|---|---|---|---|
| `nowsicopy,nowsiimplicit,nolazyreset` (before the round) | 13 | EXECBUFFER2 2, SYNCOBJ_CREATE 1, DESTROY 1, HANDLE_TO_FD 1, FD_TO_HANDLE 1, WAIT 2, RESET 3, DMABUF_EXPORT_SYNC_FILE 1, DMABUF_IMPORT_SYNC_FILE 1 | 216.3k |
| `nowsicopy,nolazyreset` (A1) | 6 | EXECBUFFER2 2, WAIT 2, RESET 2 | 125.8k |
| `nolazyreset` (A1, A2) | 7 | EXECBUFFER2 1, WAIT 2, RESET 3, TRANSFER 1 | 160.3k |
| default (A1, A2, A3) | 4 | EXECBUFFER2 1, WAIT 2, TRANSFER 1 | 107.5k |
| `nowsicopy` (A1, A3) | 4 | EXECBUFFER2 2, WAIT 2 | 90.7k |
| `nowsiimplicit` (A2, A3) | 12 | EXECBUFFER2 1, CREATE, DESTROY, HANDLE_TO_FD, FD_TO_HANDLE, RESET, EXPORT, IMPORT 1 each, WAIT 2, TRANSFER 2 | 233.0k |
| `nowsiimplicit,nolazyreset` (A2) | 15 | as above with RESET 4 | 285.7k |

On the hardware the vkmark/vkcube frames of hw-int17 had about 18 ioctls
(two acquire-side exports with vkmark's acquire fence, a `GEM_WAIT` of
the UBO push); the same reductions apply there, the `GEM_WAIT` stays.
A2 on the host: the trivial batch's execbuffer is a no-op in the shim
while its replacement, `SYNCOBJ_TRANSFER`, is emulated by `fakeprime.so`
with a wait and a signal, so the instruction count rises (125.8k ->
160.3k, `nowsicopy` 90.7k against 107.5k with A3). What A2 removes is
kernel and GPU work the shim does not model: the relocation of the
trivial batch, a ring request with flush and interrupt, and a signal
fence 0.04-0.10 ms behind the frame's (hw-int17 step 4). It stays the
default on that measurement; whether it gains on the X200s is step 3 of
the hardware list.

Gates on g4vk-146e19d45257 (the four driver commits; each commit of the
round built on its own, zero warnings in `vulkan_gen4` each:
8129cca6339d, 46dfab547edf, 60253259e8d9, c5efab71ed0e, 146e19d45257):

* `-Action mesa -Slot ubopush2 -Memory 4g -Jobs 2`: zero warnings in
  `vulkan_gen4`.
* simtest PASS 957 (none expected by the baseline, none outside it).
* shim-gate PASS (same results per group as perf-frame2:
  `api.smoke` Fail 6 and `draw.renderpass.simple_draw` Fail 4 are the
  shim's no-op rendering, not compared).
* g4val quick tier: CLEAN, 0 findings above WARN; A/B DATA 6 and A/N
  DATA 5 in the same workloads as perf-frame2 (`copy-21`, `clear-17`,
  `tex-3`-`5`, `shadowcube-0`: contents of GPU-written objects), glsl-2
  UNSTABLE as before. `--debug-a $OLD` (mode A with the old behaviour):
  CLEAN with the same DATA/UNSTABLE set, every command stream EQUAL: the
  round changes no batch, state or relocation.

### RAM

`g4vk_bo.h`: the comment said the machine had 3.8 GiB; the X200s has
8 GiB since 2026-11-28 (results before that date were measured with
3.8 GiB). No heuristic or limit in the driver is derived from the RAM
size at build time: the BO cache cap (16 MiB) and the kept-BO budget
(16 MiB) are fixed constants sized by the 2 GiB GTT, and the memory heap
is sized at run time (min of 3/4 of the GTT and 3/4 of the RAM from
`intel_device_info` or `os_get_total_physical_memory`,
`g4vk_physical_device_init_memory`; 1.5 GiB on the X200s with either RAM
size).

### Switches

| switch (bit) | undoes | read |
|---|---|---|
| `nowsicopy` (50) | A2: the WSI's present submission is an execbuffer of the trivial batch; `VK_SYNC_WAIT_PENDING` through the runtime's sync-file spin | at device creation (copy_sync_payloads) and per wait |
| `nowsiimplicit` (51) | A1: SYNC_FD stays in the WSI's semaphore export types (dma-buf semaphore, sync-file import at present and export at acquire) | at physical device creation |
| `nopresubmitreset` (52) | C1: the whole reset at the next `vkBeginCommandBuffer` | at `vkBeginCommandBuffer` |
| `nolazyreset` (53) | A3: every binary syncobj reset is a `SYNCOBJ_RESET` at once | per reset |

`G4VK_DEBUG=nowsicopy,nowsiimplicit,nopresubmitreset,nolazyreset` is the
driver before the round in every path the round touches (the command
streams are equal anyway, g4val above).

### Risks

* A1 rests on i915's implicit sync of every written BO. A write that
  reaches a swapchain image without `EXEC_OBJECT_WRITE` would let the X
  server read it early (a torn or partly rendered frame). The invariant
  is the one `I915_EXEC_NO_RELOC` already depends on; a CPU write of a
  swapchain image would break it (none exists: no host-visible
  swapchain memory, storage writes go through a GPU copy). Hardware
  list step 4.
* A1 (found in hw-int18's review, corrected by d63c775): implicit sync
  covers only work that is in the kernel when the X server queues its
  read. In DEFERRED submit mode a submission held back by a timeline
  wait would let a present behind it reach the X server first;
  `g4vk_QueuePresentKHR` now waits for the queue's deferred submissions
  in that mode.
* A1: an application that imports the image's dma-buf elsewhere is not
  possible (WSI images are not exportable to the application), so the
  missing acquire-side dma-buf fence only concerns the X server, which
  implicit sync covers.
* A2: the throttle fence of a present is signalled when the present's
  wait semaphore signals, not after every earlier execbuffer of the
  queue. A present without wait semaphores (invalid with work pending on
  the image, but done by some applications that rely on queue order)
  gets the throttle fence signalled at once; the X server still waits
  for the image's write fence (A1), so the image is not shown early,
  only the throttle is looser. Under `nowsiimplicit` the dma-buf
  semaphore gets the same fence. Hardware list steps 4 and 5
  (`wsi.xlib.*`).
* A2: `VK_SYNC_WAIT_PENDING` returns at once only in IMMEDIATE submit
  mode; a device with `timelineSemaphore` enabled is DEFERRED and keeps
  the runtime's wait.
* A3: a syncobj whose reset is deferred still holds its old (signalled)
  fence in the kernel. Everything that reads it through this device
  carries the reset out first; nothing outside can read it (shareable
  and shared syncs are excluded; the X server never sees a syncobj
  without explicit sync, which g4vk does not offer). A status query or
  wait of a fence with a deferred reset can block while another thread
  submits the last execbuffer of a submission that signals a deferred
  sync (the lock). Until 10f35b9 (hw-int18's review) the lock was held
  from the first execbuffer on, across the CPU jobs between segments,
  including a `vkCmdWaitEvents` wait of up to 10 s for a host
  `vkSetEvent`. Handles of 4096 and above are reset at once.
* C1: a ONE_TIME_SUBMIT command buffer submitted again without a reset
  (invalid usage) still executes its batches, which stay until the
  reset; only its recording state (not used by a submission) is already
  reset. A reset from another thread while the submission runs is
  ordered by the command buffer's lock; a secondary or SIMULTANEOUS_USE
  command buffer is not affected. `api.command_buffers.*` in the
  hardware list.

### Not improved, and why

* The 15-19k instructions of recording before the execbuffer (bare
  clear): the application's own calls; nothing of it can be done earlier.
* `vk_dynamic_graphics_state_copy` at the first bind and the runtime's
  render-pass memsets: runtime code (work item D).
* The X11 IMMEDIATE frame (work item B): no driver configuration makes
  it wait; A1 removes the acquire-fence wait on the X server's copy,
  whether that moves blur from 91 is for the hardware.
* The C3 wake-up (work item E): not addressable by a spin of defensible
  length.

### Hardware list (perf-frame3)

Build: this branch's tree (release and debugoptimized), `X200_VK=gen4
source ~/x200-mesa/x200-env.sh`, `DISPLAY=:0`, screen unblanked
(xscreensaver off), crocus the same day. `OLD=nowsicopy,nowsiimplicit,nopresubmitreset,nolazyreset`.
After every step: `/sys/class/drm/card0/error` clear and no `GPU HANG`
in `dmesg`.

1. **g4bench A/B**, normal idle policy and C3 blocked, 5 runs each,
   default, `$OLD`, and each switch alone, against crocus `gldraws`:
   `draws 10 same`, `draws 1 same`, `draws 1000 one`, `draws 1000 same`,
   `fill 800 600 0 flat`, `fill 256 256 0 flat`. Expected direction:
   `nopresubmitreset` and `nolazyreset` each give back a few µs in the
   small cases (one `SYNCOBJ_RESET` and about 600 instructions before
   the execbuffer); `strace -c -f -e trace=ioctl` of a 2000-frame run:
   2 ioctls per frame in default against 3 with `nolazyreset`.
2. **ftrace split** (as hw-int17 step 2) of `draws 10 same` and the bare
   clear, default and `$OLD`: the "wait return to execbuffer" segment
   should shrink; "fence signalled to wait return" and the C3 segment
   are the reference for whether a spin is worth reconsidering.
3. **Present path**: vkmark (blur, clear, gouraud) in IMMEDIATE, MAILBOX
   and FIFO, default, `nowsiimplicit`, `nowsicopy` and `$OLD`, and
   glmark2-es2 blur with swap interval 0 the same day; `strace -c -f`
   or `G4VK_PERF` of 300 frames of `vkcube --present_mode 0` and of
   vkmark blur IMMEDIATE: ioctls per presented frame (expected default
   EXECBUFFER2 1, SYNCOBJ_WAIT 2, SYNCOBJ_TRANSFER 1 and no
   `DMA_BUF_IOCTL_*`; `$OLD` 2 execbuffers and about 13-18). Quake3e
   640x480 and 1440x900 timedemo, default and `$OLD`.
4. **Tearing and black frames** (A1 changes what orders the X server's
   read after the render; A2 what signals the throttle fence):
   * vkcube in FIFO, MAILBOX and IMMEDIATE for 60 s each, default and
     `nowsiimplicit`: watched, and screenshots every second
     (`import -window root` of the vkcube window, or `xwd`); no black,
     partly cleared or torn frame in FIFO/MAILBOX (IMMEDIATE may tear
     by definition: `PRESENT_OPTION_ASYNC`).
   * No frame shown before it is rendered. The check needs a frame whose
     early read is visible: vkmark `-b blur` fullscreen at 1440x900 in
     FIFO, MAILBOX and IMMEDIATE (about 11 ms of GPU time per frame,
     load-op clear to the background colour first, so an image read
     before its render finishes shows the plain clear colour or a
     partly blurred image). Watch for flicker to the clear colour, and
     take 200 root-window screenshots during each run (`xwd -root -silent
     | convert xwd:- -format '%[fx:mean]\n' info:` per shot, or `import
     -window root`): with A1 the per-shot mean must stay in the band of
     the `nowsiimplicit` reference run (no shot at the clear colour's
     mean, no black shot). Repeat with vkcube (FIFO and IMMEDIATE) and
     with `G4VK_DEBUG=nowsicopy` (A1 alone), since A2 changes when the
     throttle fence signals, not what the X server waits for.
   * `glxgears` or a crocus client running next to vkcube (the X server's
     own reads of both): no corruption in either.
5. **CTS guard** (debugoptimized, `hw-group.sh`, fresh copy of the
   baseline):
   * `wsi.xlib.*` complete (A1, A2): every swapchain, present and acquire
     case, including `wsi.xlib.swapchain.simulate_oom.*`,
     `wsi.xlib.present_fence.*`, `wsi.xlib.maintenance1.*` where
     supported;
   * `synchronization.basic.*`, `synchronization.op.single_queue.*` @1/4,
     `synchronization.signal_order.*`, `synchronization.cross_instance.*`,
     `synchronization.internally_synchronized_objects.*` (A3: fences and
     binary semaphores reset, waited, signalled, exported and imported);
   * `api.external.fence.*` and `api.external.semaphore.*` complete (A3:
     shareable syncs are reset at once; opaque-fd and sync-fd export of a
     reset fence; A1: the application still sees SYNC_FD export);
   * `api.fence*` and `api.object_management.*fence*`, `*semaphore*`;
   * `api.command_buffers.*` complete (C1: ONE_TIME_SUBMIT reset after
     submission, resets from other threads, pool resets, secondaries
     untouched);
   * `memory.pipeline_barrier.*` complete and `draw.*` @1/4 as a general
     regression guard.

### Review before the hardware run (hw-int18)

An independent reading of the three changes against the code and the
runtime (`third_party/mesa`, read only), before any measurement:

* A1 (`nowsiimplicit`). Every GPU write of a swapchain image is a
  relocation with the write flag, so its BO carries `EXEC_OBJECT_WRITE`
  in the execbuffer that writes it (`execbuf_add_bo` ORs the flag in when
  a BO is listed twice): render targets (`genX_draw_bindings.c`, the RT
  SURFACE_STATE relocation), depth, the BLT destinations (`g4vk_rw`,
  `genX_blt.c`: copies, clears and blits) and PIPE_CONTROL writes; resolves
  and the load-op/RECTLIST clears go through the same RT and BLT paths.
  g4val's rule K-08 checks the flag on every written object of every
  captured stream. No code path passes `EXEC_OBJECT_ASYNC`. The CPU
  writes through a map only into temporary BOs (vertex repack), query BOs,
  BC-emulated images and the CPU compute job's staging BOs; a storage
  image a compute shader writes is copied back by the GPU
  (`g4vk_compute.c`, "Image shadows"), and swapchain memory is not
  host-visible. The WSI blit path (prime / linear scanout copy) is not
  taken on the same GPU. One hole: implicit sync covers only work that is
  in the kernel when the X server queues its read. In IMMEDIATE submit
  mode (no `timelineSemaphore`) every `vkQueueSubmit` has made its
  execbuffers when it returns. A device with `timelineSemaphore` enabled
  (the CTS default device, mpv/libplacebo) is DEFERRED: a submission
  that waits for a timeline value not yet signalled stays in the
  runtime's queue, and a present behind it reached the X server before
  the image's writer had attached its fence, without wait semaphores in
  the default, with or without them under `nowsicopy` (the WSI's own
  submission is then deferred as well). The dma-buf semaphore path
  blocked there, in the sync-file export of the semaphore signalled
  behind the queue's earlier work. Fixed (d63c775): `g4vk_QueuePresentKHR`
  waits until the queue has handed every earlier submission to the
  kernel (the loop of `vk_queue_drain`; `vk_queue_flush` broadcasts the
  condition), in DEFERRED mode and only without `nowsiimplicit`.
* A2 (`nowsicopy`). With wait semaphores the present's signals get the
  waited semaphore's fence (`SYNCOBJ_TRANSFER`), which is what the X11
  WSI's MAILBOX fence wait and the throttle need. A present without wait
  semaphores after rendering on the same queue: the specification orders
  the presentation engine's read after the rendering only through a
  semaphore (submission order alone is no execution dependency), so the
  application relies on the driver. The throttle fence is then signalled
  on the CPU at once (the trivial batch signalled it behind the queue's
  earlier work); it gates only the WSI's reuse of the image and the
  MAILBOX fence wait, and every later write of the image is ordered behind
  the X server's read by implicit sync. The X server's read itself waits
  for the image's write fence, which is attached in IMMEDIATE mode before
  `vkQueueSubmit` returns and in DEFERRED mode before the present returns
  from d63c775 on. So implicit sync covers it; kept on. The
  `VK_SYNC_WAIT_PENDING` short cut applies to IMMEDIATE mode only, where
  every signal operation has its fence when its call returns; DEFERRED
  keeps the runtime's wait.
* A3 (`nolazyreset`). `vkResetFences` followed by `vkGetFenceStatus` or
  `vkWaitForFences`: both reach `wait_many`, which carries the reset out
  first, so the fence reads unsignalled at once. Export and import:
  shareable and shared syncs (every fence created with export info, every
  imported payload) are reset at once; `export_*` carries a deferred reset
  out, `import_*` and `init` drop the bit (a reused handle number cannot
  inherit one). A reset fence racing a `vkQueueSubmit` that signals it
  from another thread is invalid usage (the fence is externally
  synchronised in the submit). One liveness hole: the submission took the
  lock before its first execbuffer and held it across every earlier
  segment's CPU jobs and GEM waits; a CPU job can run for long (a compute
  dispatch) or wait up to 10 s for a `vkSetEvent` from another thread, and
  that thread blocked on the lock in a status query or wait of any other
  fence whose reset was deferred: a legal program (host-set event after
  submission, outside a render pass) stalled for 10 s and lost the
  device. Fixed (10f35b9): the claim is made for the last execbuffer
  only, after its segment's CPU jobs and UBO pushes.

### Verification on the X200s (hw-int18, 2026-11-28)

Same boot as hw-int17 (up since 10:41, 8 GiB, kernel 6.8.12-x200s-slim,
`GPU HANG` count 0 at the start and after every step, error state
clear). Tree: this branch with the two review fixes (d63c775, 10f35b9),
driver hash g4vk-8990566de823. Both build types built in slot `hw`, zero
warnings in `vulkan_gen4` (66 objects each), `simtest -Slot hw` PASS
(957). Release (library sha256 1694864ad26c) as `current` for the
session; debugoptimized (20862526d26f) through a private prefix for the
CTS guard; `ref` = the 1.0 build g4vk-9b82019f6a01 release (b81aaf87da7e)
and the round as delivered (g4vk-146e19d45257 release, a4f0cf0269d2,
`unfix` below) and hw-int17's g4vk-0e2a01fb2c68 release (df255d555770)
through private prefixes. The library of every mode was checked
(`LD_DEBUG=libs`, `/proc/<pid>/maps`). X: Xorg modesetting with glamor
(crocus), openbox, no compositor. `OLD` =
`nowsicopy,nowsiimplicit,nopresubmitreset,nolazyreset`. Laptop time
about 75 minutes; `current` is the 1.0 build again afterwards.

#### First contact

One process per step, watchdog sysctls, screen kept unblanked:
`cleartest` (the 14 cases of hw-int17) in default, debugoptimized and
`OLD`: 0 texels off the model, dumps byte-identical to `ref`'s; vkcube
600 frames in FIFO, MAILBOX and IMMEDIATE rc 0; vkmark every scene in its
default mode (MAILBOX) score 617; g4bench `fill` 800x600 and 256x256,
blur, 3-layer tex, `draws 1|10 same`, `draws 1000 same|pc|ubo|tex|one`,
`toggle all` and `G4B_DEPTH=1` fill and `draws 10`: 42 of 42 images of
default, debugoptimized and `OLD` identical to `ref`'s, `toggle all` on
the debugoptimized build without an assertion or error line; Quake3e
timedemo 640x480 267.4 fps and 60 s of normal demo playback rc 0, no
driver message; mpv (the hw-int12 720p clip; a DEFERRED-mode device,
hw-int16) 434 frames, 0 dropped.

#### Wrong frames (hardware list step 4)

`driver/tools/presentcheck` (new): frame N is a load-op clear to a poison
colour followed by one full-window triangle whose pixel shader loops
over math-unit work and writes a colour encoding N; a second X client
reads the window back with `GetImage` as fast as it can and checks that
every grab shows one valid frame on every row (IMMEDIATE: two frames
one apart split at one row allowed) and never one older than a frame
seen before. 640x480 windowed (copy path, 13 ms of GPU per frame) and
1440x900 fullscreen (override-redirect, flip-capable), 12 s per run, 9 s
of grabs (220-3270 grabs per run, 292-697 frames advanced):

| runs | modes | result |
|---|---|---|
| IMMEDIATE, MAILBOX, FIFO x windowed, fullscreen | default, `nowsiimplicit`, `nowsicopy` (18 runs) | 0 bad, 0 older, 0 torn grabs |
| the same without wait semaphores (`-n`) | default, `nowsicopy` (12 runs) | 0 / 0 / 0 |
| DEFERRED mode (`timelineSemaphore` enabled), every render waits for a timeline value another thread signals 2 ms or 30 ms later, with and without wait semaphores, FIFO and IMMEDIATE | default, `nowsicopy`, `unfix` (24 runs) | 0 / 0 / 0 |
| next to glxgears (crocus, 46-47 fps), FIFO, IMMEDIATE, MAILBOX | default | 0 / 0 / 0; glxgears window mean 0.0809-0.0811 in 5 shots |

The `xwd`-brightness method of the list (root window, 100 shots per
run): vkmark blur fullscreen in FIFO, MAILBOX and IMMEDIATE under
default, `nowsiimplicit` and `nowsicopy`, every one of the 900 shots at
mean 0.927991 (the blurred image; no shot at the clear colour, no black
shot); vkcube 60 shots per run, FIFO and IMMEDIATE: default 0.2366-0.2377,
`nowsiimplicit` FIFO the same, `nowsiimplicit` IMMEDIATE one shot at
0.1919 (shot 12, mid-run; the pre-round path, not seen in presentcheck's
`nowsiimplicit` runs). No hang. The DEFERRED-mode hole of the review was
not reproduced by the delivered build either (`unfix`, 30 ms signal
delay): the fix rests on the code reading and restores what the dma-buf
semaphore path did; it costs nothing measured (the `-t -w` runs give the
same rate in every build, 32.5-33.2 fps, set by the signalling thread).

#### g4bench A/B (hardware list step 1)

ms per frame, mean of the run, median of 5 interleaved runs (1000 frames
for `draws 1`/`draws 10`, 100 for the 1000-draw cases, blur and 3-layer
tex, 300 for the clears), `G4B_SETS=2`, counters off, release build.
"Normal" is the default idle policy, "no C3" holds `/dev/cpu_dma_latency`
at 0. The WSI switches do not reach g4bench (no present). crocus =
`gldraws`, the distribution's crocus, same day (`pc` and `ubo` against
`uni`: a `glUniform4f` per draw).

| case | default | `OLD` | `nopresubmitreset` | `nolazyreset` | `ref` (1.0) | crocus |
|---|---|---|---|---|---|---|
| draws 10 same, normal | 0.210 | 0.214 | 0.211 | 0.212 | 0.215 | 0.175 |
| draws 10 same, no C3 | 0.160 | 0.164 | 0.161 | 0.162 | 0.165 | 0.154 |
| draws 1 same, normal | 0.206 | 0.211 | 0.208 | 0.210 | 0.213 | 0.179 |
| draws 1 same, no C3 | 0.158 | 0.161 | 0.165 | 0.161 | 0.163 | 0.151 |
| draws 1000 one, normal / no C3 | 0.273 / 0.245 | 0.278 / 0.250 | 0.273 / 0.247 | 0.274 / 0.250 | 0.278 / 0.251 | 0.274 / 0.248 |
| draws 1000 same, normal / no C3 | 0.394 / 0.363 | 0.394 / 0.367 | 0.393 / 0.361 | 0.395 / 0.361 | 0.395 / 0.362 | 0.454 / 0.433 |
| draws 1000 pc, normal / no C3 | 1.282 / 1.238 | 1.279 / 1.243 | 1.271 / 1.226 | 1.280 / 1.250 | 1.242 / 1.197 | 1.884 / 1.845 (`uni`) |
| draws 1000 ubo, normal / no C3 | 1.309 / 1.262 | 1.308 / 1.263 | 1.306 / 1.263 | 1.301 / 1.264 | 1.278 / 1.238 | 1.884 / 1.845 (`uni`) |
| draws 1000 tex, normal / no C3 | 1.583 / 1.558 | 1.611 / 1.557 | 1.598 / 1.561 | 1.607 / 1.560 | 1.553 / 1.520 | 2.328 / 2.243 |
| fill 800 600 0 flat (bare clear), normal | 0.701 | 0.707 | 0.703 | 0.705 | 0.711 | 0.683 |
| fill 800 600 0 flat, no C3 | 0.674 | 0.682 | 0.676 | 0.679 | 0.685 | 0.660 |
| fill 256 256 0 flat, normal / no C3 | 0.177 / 0.159 | 0.183 / 0.161 | 0.180 / 0.160 | 0.183 / 0.159 | 0.186 / 0.164 | 0.161 / 0.144 |
| fill 800 600 3 tex, normal / no C3 | 5.304 / 5.248 | 5.319 / 5.274 | 5.320 / 5.268 | 5.317 / 5.269 | 5.330 / 5.275 | 5.530 / 5.475 |
| fill 800 600 1 blur, normal / no C3 | 12.644 / 12.588 | 12.650 / 12.593 | 12.644 / 12.596 | 12.646 / 12.595 | 12.653 / 12.607 | - |
| `G4B_DEPTH=1` draws 10 same, normal / no C3 | 0.214 / 0.166 | 0.219 / 0.167 | 0.215 / 0.166 | 0.217 / 0.166 | 0.220 / 0.169 | - |
| `G4B_DEPTH=1` fill 800 600 0 flat, normal / no C3 | 0.707 / 0.681 | 0.715 / 0.689 | 0.708 / 0.684 | 0.713 / 0.686 | 0.717 / 0.692 | - |

Run spreads (normal policy, the five runs): draws 10 same default
0.207-0.212, `OLD` 0.213-0.214, `ref` 0.213-0.216, crocus 0.175-0.176;
draws 1 same default 0.206-0.208, `OLD` 0.210-0.213, crocus 0.171-0.185;
bare clear default 0.701-0.703, `OLD` 0.704-0.708, `ref` 0.709-0.712,
crocus 0.681-0.685; 256x256 clear default 0.176-0.178, `OLD`
0.181-0.184, crocus 0.159-0.167; draws 1000 one default 0.270-0.274,
crocus 0.273-0.275.

* The round gains 0.004-0.008 ms per frame in every case with few draws
  under both policies (draws 10 same 0.214 -> 0.210 and 0.164 -> 0.160,
  bare clear 0.707 -> 0.701 and 0.682 -> 0.674, 256x256 clear 0.183 ->
  0.177, `draws 1000 one` 0.278 -> 0.273); default's and `OLD`'s run
  values do not overlap in those cases. Each switch alone gives back
  part of it: `nolazyreset` 0.002-0.006 (the `SYNCOBJ_RESET`, ftrace
  below), `nopresubmitreset` 0.001-0.003; the two add up.
* Against the 1.0 build (`ref`), today: draws 10 same -0.005, bare clear
  -0.010, 256x256 clear -0.009 ms (rounds 2 and 3).
* `draws 1000 pc|ubo|tex` are 2-3 % slower than `ref` in default and in
  `OLD` alike (the recording part: pc 0.621 against 0.572 ms): not this
  round; see the perf-frame2 switches below.

#### ftrace split (step 2)

`sys_enter/exit_ioctl`, `i915_request_add`, `dma_fence_signaled`; 300
frames, median of the last 250, ms:

| segment | default 10 same | `OLD` 10 same | `ref` 10 same | crocus 10 same | default clear | `OLD` clear | `ref` clear | crocus clear |
|---|---|---|---|---|---|---|---|---|
| frame period, normal | 0.202 | 0.206 | 0.207 | 0.178 | 0.707 | 0.709 | 0.716 | 0.689 |
| user CPU: wait return to execbuffer | 0.033 | 0.036 | 0.036 | 0.028 | 0.043 | 0.051 | 0.052 | 0.030 |
| execbuffer entry to `i915_request_add` | 0.015 | 0.015 | 0.015 | 0.016 | 0.026 | 0.026 | 0.026 | 0.027 |
| `i915_request_add` to fence signalled (GPU) | 0.128 | 0.129 | 0.130 | 0.125 | 0.604 | 0.604 | 0.607 | 0.601 |
| fence signalled to wait return | 0.018 | 0.018 | 0.018 | 0.010 | 0.023 | 0.023 | 0.023 | 0.023 |
| work after the execbuffer, before the wait | 0.004 | 0.003 | 0.003 | 0.015 | 0.007 | 0.005 | 0.004 | 0.031 |
| frame period, no C3 | 0.164 | 0.167 | 0.170 | 0.159 | 0.683 | 0.691 | 0.694 | 0.669 |
| user CPU, no C3 | 0.031 | 0.035 | 0.034 | 0.026 | 0.039 | 0.047 | 0.047 | 0.027 |
| GPU, no C3 | 0.110 | 0.110 | 0.113 | 0.108 | 0.601 | 0.601 | 0.604 | 0.597 |
| fence signalled to wait return, no C3 | 0.008 | 0.008 | 0.009 | 0.008 | 0.016 | 0.016 | 0.016 | 0.017 |

ioctls per frame (same traces): default `EXECBUFFER2` 1 and
`SYNCOBJ_WAIT` 1; `OLD` and `ref` add `SYNCOBJ_RESET` 0.99 (0.003-0.004
ms); crocus `EXECBUFFER2` 1, `SYNCOBJ_WAIT` 1, `SYNCOBJ_CREATE` and
`DESTROY` 1 each, `GEM_BUSY` 2, `SET_DOMAIN` 4.

* The round shows where expected: the CPU part before the execbuffer
  shrinks by 0.003 ms in `draws 10 same` and by 0.008 ms in the bare clear
  (0.051 -> 0.043; the deferred reset and the reset after submission),
  and 0.001-0.003 ms moves behind the execbuffer. GPU and kernel submit
  are unchanged.
* What is left against crocus, `draws 10 same`, normal policy (traced
  0.024 ms): user CPU +0.005, GPU +0.003, wake-up after the fence +0.008
  (0.018 against 0.010), and crocus overlaps 0.015 ms of its work with the
  GPU where g4vk does 0.004. Without C3 the wake-up is equal (0.008) and
  the gap is 0.005 ms: user CPU +0.005, GPU +0.002, overlap -0.011.
* Bare clear (traced 0.018 ms behind): GPU level (0.604 / 0.601) and
  kernel submit level; user CPU before the execbuffer 0.043 against
  0.030, and crocus does another 0.031 ms after its execbuffer while the
  GPU clears (g4vk 0.007). The total CPU per frame is about equal (g4vk
  0.050, crocus 0.061); g4bench records the next frame only after the
  wait, so g4vk's recording (about 0.035 ms of the 0.043) is serial with
  the GPU. A spin before the wait is still not indicated: the wake-up
  segment is level in the clear and 0.008 ms in `draws 10` only at the
  normal policy, where a spin of that length would have to busy-wait the
  whole 0.13 ms GPU part.

#### vkmark against glmark2-es2 (step 3)

800x600 window both (vkmark's and glmark2's default size), 3 s per scene,
5 runs, median fps (run spread in brackets where it is more than 1).
glmark2-es2 on the distribution's crocus sets swap interval 0 itself: on
DRI3 that is an asynchronous present of every frame, X copies each one,
the counterpart of IMMEDIATE (hw-int17: the same fps with and without
`vblank_mode=0`). vkmark's default is MAILBOX: the WSI replaces queued
images and the X server copies at most one per refresh (50 Hz), so its
fps is not like for like with glmark2 and is information only.

| vkmark scene | MAILBOX (vkmark default) | IMMEDIATE | glmark2-es2 scene | crocus | ahead (IMMEDIATE against crocus) |
|---|---|---|---|---|---|
| vertex device-local=true / false | 763 / 765 | 364 / 364 | build use-vbo=false / true | 318 / 319 | g4vk +14 % |
| texture anisotropy=0 / 16 | 727 (726-731) / 698 | 356 / 348 | texture nearest / linear | 322 / 320 | g4vk +9-11 % |
| shading gouraud | 501 | 296 | shading gouraud | 262 (260-263) | g4vk +13 % |
| shading blinn-phong-inf | 386 | 255 | shading blinn-phong-inf | 233 | g4vk +9 % |
| shading phong | 283 | 208 | shading phong | 195 | g4vk +7 % |
| shading cel | 265 | 199 | shading cel | 187 | g4vk +6 % |
| effect2d edge | 271 | 202 | effect2d 3x3 laplace | 171 | g4vk +18 % |
| effect2d blur | 99 | 92 | effect2d 5x3 box | 95 | crocus +3 % |
| desktop | 355 | 241 | desktop (blur / shadow, 4 windows) | 82 / 157 | - (different scenes) |
| cube | 1310 | 446 | - | - | - |
| clear | 1588 | 472 | - | - | - |
| score | 616 | 295 | - | - | - |

Present path A/B, blur and clear (4 s each), 3 runs interleaved, median
fps (all runs within 1 fps unless shown):

| mode | blur IMMEDIATE | clear IMMEDIATE | blur MAILBOX | clear MAILBOX |
|---|---|---|---|---|
| default | 92 | 473 (472-473) | 99 | 1588 (1586-1588) |
| `OLD` | 92 | 470 (469-470) | 99 | 1560 (1559-1561) |
| `nowsicopy` | 92 | 469 (469-471) | 99 | 1560 (1560-1561) |
| `nowsiimplicit` | 92 | 472 | 99 | 1588 |
| `nolazyreset` | 92 | 472 | 99 | 1588 |
| `nopresubmitreset` | 92 | 473 | 99 | 1588 (1587-1588) |
| default, no C3 / `OLD`, no C3 | 92 / 92 | 472 / 470 | 99 / 98 | 1588 / 1560 |
| FIFO default / `OLD` (1 run) | 50 / 50 | 49 / 49 | - | - |
| glmark2-es2 blur (5 runs) | 94-95 | - | - | - |

* `nowsicopy` (A2) is the whole gain of the round in vkmark: clear 1560
  -> 1588 fps in MAILBOX (+1.8 %, 0.641 -> 0.630 ms per frame) and 469-470
  -> 472-473 in IMMEDIATE (+0.6 %); the run values do not overlap. It
  removes the trivial batch's ring request behind every frame.
* `nowsiimplicit` (A1), `nolazyreset` (A3) and `nopresubmitreset` (C1)
  do not move vkmark beyond 1 fps in any scene or mode.
* Blur stays 92 in IMMEDIATE in every mode (crocus 94-95): the X11
  IMMEDIATE path, as hw-int17 found; MAILBOX gives 99. Not changed by
  any switch of this round.

#### Quake3e

Timedemo `bench1` (OpenArena 0.8.8, the hw-app1/hw-int13 method:
`q3-run.sh`, windowed, `com_maxfps 1000`, `r_swapInterval 0`; library
and `G4VK_DEBUG` checked per run in `/proc`), against the same engine's
OpenGL renderer (`quake3e-gl`) on the distribution's crocus, same day:

| configuration | default | `OLD` | crocus | ahead |
|---|---|---|---|---|
| 640x480 (3 runs) | 267.3, 267.9, 267.4 | 266.8, 266.6, 267.2 | 201.0, 201.0, 200.6 | g4vk +33 % |
| 1440x900 (2 runs) | 74.6, 74.7 | - | 55.7, 55.6 | g4vk +34 % |

The round gives 0.3 % at 640x480 (no run of default below one of
`OLD`); no driver message.

#### The present path (step 3)

ioctls per frame, `strace -f` (vkmark: frames = fps x 5 s; vkcube 300
frames; g4bench (2000 - 200 frames) / 1800):

| per frame | default | `OLD` | `nowsicopy` | `nowsiimplicit` | `nolazyreset` | crocus |
|---|---|---|---|---|---|---|
| g4bench / gldraws `draws 10 same` | 2.0 (`EXECBUFFER2`, `SYNCOBJ_WAIT`) | 3.0 | - | - | 3.0 | 10.0 |
| vkmark blur IMMEDIATE / glmark2-es2 blur | 4.1: `EXECBUFFER2` 1.02, `SYNCOBJ_WAIT` 1.02, `GEM_WAIT` 1.00, `SYNCOBJ_TRANSFER` 1.00 | 18.3 | 4.2 (`EXECBUFFER2` 2.04, no transfer) | 17.1 | 7.1 (`SYNCOBJ_RESET` 3) | 10.2: `EXECBUFFER2` 1, `SYNCOBJ_CREATE`, `DESTROY`, `WAIT` 1 each, `GEM_BUSY` 2, 4 domain/madvise |
| vkcube IMMEDIATE | 5.1 (`SYNCOBJ_WAIT` 2) | 14.1 | 5.1 | 13.1 | 8.1 | - |

The hardware list's expectation holds: one execbuffer, one transfer, no
`DMA_BUF_IOCTL_*` per presented frame in default; X requests are one
`writev` per frame (1.09-1.14) in every mode. A1 removes 9-13 ioctls per
frame (sync-file export and import, two syncobjs created and destroyed,
the dma-buf semaphore's transfer and reset), A2 the second execbuffer,
A3 three resets.

#### CTS guard (step 5)

Debugoptimized build (assertions on) through its prefix, `hw-group.sh`
with a fresh copy of the 326-entry `driver/ci/g4vk-gm45-fails.txt`; the
submit mode per group from uprobes on the runtime (hw-int16 method:
`vk_queue_flush` is reached only in DEFERRED mode) and on
`g4vk_QueuePresentKHR`:

| group | Pass | Skip | submit mode (flushes / submits) | reached by |
|---|---|---|---|---|
| `wsi.xlib.*` (complete) | 50 | 3979 | IMMEDIATE (0 / 10921; 7321 presents) | A1, A2, A3, d63c775 |
| `api.external.fence.*` (complete) | 4 | 87 | no submissions | A3 |
| `api.external.semaphore.*` (complete) | 8 | 100 | no submissions | A3 |
| `api.object_management.*(fence\|semaphore\|event)*` | 36 | 4 | no submissions | A3 |
| `api.command_buffers.*` (complete) | 52 | 79 | DEFERRED (1432 / 713) | C1, A3, 10f35b9 |
| `synchronization.*` @1/4 | 558 | 15713 | DEFERRED (4131 / 1840) | A3, 10f35b9 |
| `synchronization.*timeline*` @1/2 | 157 | 13395 | DEFERRED (6109 / 2770) | A3 (timeline points are binary syncobjs) |
| `memory.pipeline_barrier.*` (complete) | 104 | 80 | DEFERRED (14466 / 4059) | C1, A3 |
| `draw.*` @1/4 | 239 | 7088 | DEFERRED (3404 / 1631) | general |
| g4bench `run-toggle.sh`, default and `checkdirty` | 54 of 54 images same in each | | IMMEDIATE | C1 |
| g4bench `run-bindcache.sh`, default and `checkdirty` | 16 of 16 same in each | | IMMEDIATE | C1 |

0 unexpected results (no `failures.csv` line), rc 0 in every group, no
hang, error state clear; baseline unchanged (326 entries). The CTS
default device enables `timelineSemaphore` (DEFERRED), the WSI group
creates its own device without it (IMMEDIATE). So the fence and
semaphore changes are exercised in DEFERRED mode by the CTS and in
IMMEDIATE mode by `wsi.xlib` and every application above (g4bench resets
and waits a fence per frame; vkmark, vkcube, Quake3e, presentcheck); the
WSI changes in IMMEDIATE mode by `wsi.xlib` and the applications, and in
DEFERRED mode by presentcheck `-t` (24 runs above) and mpv (first
contact; libplacebo's device is DEFERRED, hw-int16's uprobes). The external fence and semaphore groups are mostly
NotSupported on g4vk (few handle types): their coverage of A3's
export/import paths is thin.

#### Present cost per frame and vkcube

vkcube, 2000 frames, wall-clock fps including start-up, median of 5
interleaved runs (spread in brackets), and the CPU time (user + system
of the process, start-up included) per presented frame, 3 runs:

| mode | vkcube IMMEDIATE | vkcube MAILBOX | CPU per frame: vkmark clear MAILBOX | vkmark clear IMMEDIATE | vkcube IMMEDIATE |
|---|---|---|---|---|---|
| default | 447.8 (446.1-452.1) | 682.4 (680.1-684.7) | 0.182-0.183 ms | 0.261 ms | 0.300-0.310 ms |
| `OLD` | 446.7 (444.7-448.8) | 675.1 (671.7-678.1) | 0.248-0.249 | 0.380-0.385 | 0.385-0.390 |
| `nowsicopy` | 447.8 (444.5-448.1) | 675.9 (674.0-679.5) | 0.199 | 0.283-0.294 | 0.330 |
| `nowsiimplicit` | 448.4 (446.8-450.0) | 682.3 (679.2-684.7) | 0.220-0.224 | 0.345-0.346 | 0.360-0.365 |
| `nolazyreset` | 448.7 (446.5-449.8) | 683.5 (680.5-686.2) | - | - | - |
| `nopresubmitreset` | 449.4 (445.7-451.7) | 681.5 (677.9-686.0) | - | - | - |
| `ref` (1.0) | 447.5 (445.1-448.8) | 675.9 (672.6-681.5) | - | - | - |

vkcube in IMMEDIATE is bound by the X server's copy of every frame
(level in every mode). A2 gives MAILBOX vkcube 1 % (as vkmark clear
1.8 %). A1 does not move a frame rate here or in vkmark, but it removes
17-25 % of the CPU time per presented frame (vkmark clear MAILBOX 0.220
-> 0.182 ms, IMMEDIATE 0.346 -> 0.261, vkcube 0.36 -> 0.30): CPU the
application gets back and that a CPU-bound frame would gain. The
round as a whole takes 27-32 % less CPU per presented frame (`OLD`
0.248 -> 0.182 ms in MAILBOX, 0.383 -> 0.261 ms in IMMEDIATE).

#### A cost found on the side: `draws 1000 pc|ubo|tex`

These cases are 2-4 % slower than the 1.0 build in default and in `OLD`
alike. The perf-frame2 switches do not explain it (`norectclear`,
`noflushtrim`, `nostateraw`: pc 1.288-1.318, ubo 1.298-1.307, tex
1.595-1.603 against default 1.292 / 1.298 / 1.596 and `ref` 1.239 /
1.281 / 1.560). The installed builds side by side, `draws 1000 pc`, 5
runs: this tree 1.267-1.277 (one run 1.409), perf-frame3 as delivered
(`unfix`) 1.248-1.278, hw-int17's perf-frame2 build 1.204-1.223, the 1.0
build 1.239-1.251; the difference is in the recording (0.533-0.555 ms
for perf-frame2, 0.586-0.614 for perf-frame3). So round 3 costs about
0.04-0.05 ms per 1000 push-constant draws, and none of its switches
removes it: code that is not behind a switch, or code placement in the
release library (the record path is sensitive to it by about 5 %, hw-int14
"draws 1000 tex: code placement"; the instruction count and the L1
instruction-cache misses under `perf stat` would tell the two apart,
not measured). Open; it needs a build per commit of the round. g4vk
stays 31-32 % ahead of crocus in these cases.

#### Defaults

All four changes stay on, and the two corrections are kept:

* A2 (`nowsicopy`): +1.8 % vkmark clear MAILBOX, +0.6 % IMMEDIATE, +1 %
  vkcube MAILBOX (runs do not overlap), 8-11 % less CPU per presented
  frame; no wrong frame in 30 presentcheck runs of it alone; the review
  found no ordering hole beyond d63c775's.
* A1 (`nowsiimplicit`): 17-25 % less CPU per presented frame, 9-13 fewer
  ioctls; no frame rate moves; no wrong frame in any presentcheck run;
  correct with d63c775 (reviewed above; `wsi.xlib.*` complete clean).
* A3 (`nolazyreset`): 0.002-0.006 ms per small frame, one ioctl per
  frame; CTS clean in DEFERRED and the applications in IMMEDIATE mode;
  correct with 10f35b9.
* C1 (`nopresubmitreset`): 0.001-0.003 ms per small frame (the median
  is lower in 11 of 12 small-frame cells, at the edge of the run
  spread); `api.command_buffers.*` and the image compares clean.

No hang and no wrong image in the session. Baseline unchanged.

#### Who is ahead (hw-int18, release builds, crocus the same day)

g4vk = this tree's release build with its defaults; crocus = the
distribution's crocus (Mesa 23.2.1; GL_RENDERER Mobile Intel GM45 in
Quake3e's log). The deciding column
is the normal idle policy (what users have); "no C3" (deep idle states
blocked through `/dev/cpu_dma_latency`) is information. "Level" means
the medians are within the run spread of each other.

| benchmark | like for like | g4vk, normal (spread) | crocus, normal (spread) | g4vk / crocus, no C3 | ahead |
|---|---|---|---|---|---|
| draws 10 same (ms) | offscreen 256x256, one wait per frame (fence / `glFinish`) | 0.210 (0.207-0.212) | 0.175 (0.175-0.176) | 0.160 / 0.154 | crocus (0.035; no C3 0.006) |
| draws 1 same (ms) | as above | 0.206 (0.206-0.208) | 0.179 (0.171-0.185) | 0.158 / 0.151 | crocus (0.027; no C3 0.007) |
| draws 1000 one (ms) | one draw of 1000 triangles | 0.273 (0.270-0.274) | 0.274 (0.273-0.275) | 0.245 / 0.248 | level |
| draws 1000 same (ms) | 1000 draws, no state change | 0.394 (0.388-0.397) | 0.454 (0.453-0.458) | 0.363 / 0.433 | g4vk (13 %) |
| draws 1000 pc (ms) | push constant per draw against `glUniform4f` per draw | 1.282 (1.269-1.303) | 1.884 (1.881-1.894) | 1.238 / 1.845 | g4vk (32 %) |
| draws 1000 ubo (ms) | dynamic UBO offset per draw against `glUniform4f` | 1.309 (1.300-1.318) | 1.884 | 1.262 / 1.845 | g4vk (31 %) |
| draws 1000 tex (ms) | two textures alternated | 1.583 (1.575-1.614) | 2.328 (2.316-2.359) | 1.558 / 2.243 | g4vk (32 %) |
| bare clear 800x600 (ms) | load-op clear / `glClear`, one wait per frame | 0.701 (0.701-0.703) | 0.683 (0.681-0.685) | 0.674 / 0.660 | crocus (0.018; no C3 0.014) |
| bare clear 256x256 (ms) | as above | 0.177 (0.176-0.178) | 0.161 (0.159-0.167) | 0.159 / 0.144 | crocus (0.016; no C3 0.015) |
| fill 800x600, 3 textured layers (ms) | 3 full-screen textured quads | 5.304 | 5.530 (5.516-5.536) | 5.248 / 5.475 | g4vk (4 %) |
| vkmark vertex / glmark2 build (fps) | IMMEDIATE against swap interval 0, 800x600 | 364 | 318-319 | - | g4vk (14 %) |
| vkmark texture / glmark2 texture | as above | 348-356 | 320-322 | - | g4vk (9-11 %, aniso 16 against linear 9 %) |
| vkmark shading gouraud, blinn-phong-inf, phong, cel / glmark2 shading | as above | 296, 255, 208, 199 | 262, 233, 195, 187 | - | g4vk (6-13 %) |
| vkmark effect2d edge / glmark2 3x3 laplace | as above | 202 | 171 | - | g4vk (18 %) |
| vkmark effect2d blur / glmark2 5x3 box | as above | 92 (92-92) | 95 (94-95) | 92 / - | crocus (3 %) |
| vkmark blur, vkmark's default MAILBOX / glmark2 | not like for like (MAILBOX: X copies at most one frame per refresh) | 99 | 95 | - | (g4vk, information) |
| vkmark blur FIFO / - | both sides capped by the 50 Hz panel | 50 | - | - | not measured for crocus (glmark2-es2 2021.02 always sets swap interval 0) |
| Quake3e timedemo 640x480 (fps) | same engine, Vulkan against OpenGL renderer, windowed | 267.3-267.9 | 200.6-201.0 | - | g4vk (33 %) |
| Quake3e timedemo 1440x900 (fps) | as above | 74.6-74.7 | 55.6-55.7 | - | g4vk (34 %) |

Not ahead everywhere: the 1.0.1 criterion is not met. The rows not won,
with the measured reason:

* `draws 1|10 same`: traced, normal policy (`draws 10`, 0.024 ms behind
  traced): user CPU before the execbuffer +0.005 ms (g4vk 0.033: the
  application's recording, `vkQueueSubmit` and the execbuffer build),
  GPU +0.003 (0.128 against 0.125: the batch's state packets), wake-up
  after the fence +0.008 (0.018 against 0.010), and crocus overlaps 0.011
  ms more of its own CPU work with the GPU (after the execbuffer: its
  batch reset). Without C3 the wake-up is level and 0.005-0.007 ms remain
  (CPU +0.005, GPU +0.002). The driver's to fix: the recording cost and
  the GPU packets (a few µs each); the larger wake-up at the normal
  policy follows from g4vk entering its wait 0.004 ms after the
  execbuffer (crocus 0.015) and sleeping deeper, which only a busy wait
  would avoid (rejected in work item E).
* Bare clears 800x600 and 256x256: the GPU part is level (0.604 /
  0.601 ms); g4vk's CPU work before the execbuffer is 0.043 ms against
  crocus's 0.030, and crocus does another 0.031 ms after its execbuffer
  while the GPU clears. g4bench records the next frame only after the
  fence wait, so g4vk's recording of the load-op clear (about 15k
  instructions, of it the clear draw's unit state and bindings 9k and
  the runtime's render-pass begin/end 1.4k) is serial with the GPU. The
  driver's to fix (cheaper clear state; the runtime's render pass is not
  the driver's); the application could hide it by recording ahead.
* vkmark blur in IMMEDIATE: every mode of this round gives 92; the
  frame waits for the X11 IMMEDIATE path to return an image (hw-int17:
  not the driver's wait); the same program in MAILBOX gives 99. Not the
  driver's to fix in the driver as measured so far.

## Small frames, round 4 (perf-frame4; measured on the X200s)

Round for 1.0.1 (criterion: ahead of crocus on every measured benchmark
on the X200s at the normal power management). Input is hw-int18
(above): behind on `draws 10 same` 0.210 / 0.175 ms, `draws 1 same`
0.206 / 0.179, the bare clears 800x600 0.701 / 0.683 and 256x256 0.177
/ 0.161, vkmark blur IMMEDIATE 92 / 95 fps; `draws 1000 one` level.
Host development and laptop measurement in one round. Every number
below is from the X200s (same boot as hw-int17 and hw-int18, kernel
6.8.12-x200s-slim, 8 GiB, Xorg modesetting with glamor, openbox, no
compositor), release builds, crocus (the distribution's Mesa 23.2.1)
the same day. Scripts and logs: `~/g4vk-test/perf-frame4` on the laptop,
`artifacts/pf4/lap` on the host (git-ignored).

### What the small-frame gap is made of

The laptop's power management is the cpuidle `menu` governor over
POLL, C1, C2 (exit latency 1 us, target residency 3 us) and C3 (57 us /
171 us), and the `ondemand` cpufreq governor (sampling period 10 ms,
up_threshold 95; acpi-cpufreq with 1867, 1866, 1600 and 800 MHz). Three
measurements on hw-int18's build g4vk-8990566de823 against crocus:

1. Frequency residency of the cores during the run (`cpufreq/stats/
   time_in_state` deltas, `c2.sh`, 2 runs each, the core the benchmark
   ran on):

   | case, governor | g4vk ms/frame | core at 1600 / 800 MHz | crocus ms/frame | core at 1600 / 800 MHz |
   |---|---|---|---|---|
   | draws 10 same, ondemand | 0.209-0.210 | 49-50 % / 49-50 % | 0.177 | 91-93 % / 5-7 % |
   | bare clear 800x600, ondemand | 0.700 | 1-2 % / 95-96 % | 0.683-0.684 | 1 % / 98-99 % |
   | draws 10 same, performance (1867 MHz) | 0.178 | - | 0.171 | - |
   | bare clear 800x600, performance | 0.651 | - | 0.642-0.643 | - |

   `ondemand` sets the next frequency from the share of the last 10 ms
   the core was busy; g4bench's core is busy 42-43 % of the time (CPU
   time u+s / wall), gldraws's 39 %, but at the boundary where the
   governor flips between 800 and 1600 MHz g4vk's loop runs half of the
   time at 800 MHz and crocus's almost always at 1600. Under the
   `performance` governor the `draws 10 same` gap is 0.007 ms instead of
   0.033: four fifths of the gap at the normal policy is the frequency
   the governor picks. The bare clear runs at 800 MHz on both drivers
   (busy 17-18 %).

2. Idle states during the fence wait (ftrace `power:cpu_idle`,
   `sched:*`, `irq:*`, ioctls, `i915_request_add`, `dma_fence_signaled`;
   `idletrace.py`, the last 1500 frames): the waiting core is in C2 at
   the signal in 52-62 % of the frames and in C3 in 35-46 %, for g4vk and
   crocus alike (crocus slightly more often in C3: 46 % against 41 %);
   both cores are in C3 at once for 0.023 ms per frame in both. The
   hypothesis of the brief (g4vk's longer sleep makes `menu` pick a deeper
   state) does not hold: the states are the same. The wake-up from the
   signal to the return of `SYNCOBJ_WAIT` has three modes in both
   drivers, about 10 us (waiter in C2), 20 us and 30 us (C3); g4vk has
   its 20 us mode in 170 of 600 frames, crocus in 11. The raw events of
   those frames show every step of the wake-up path (irq handler, the
   waking, the IPI, the switch) taking about twice as long: the cores
   at 800 MHz, the same frequency effect.

3. Ring occupancy in vkmark blur IMMEDIATE against glmark2-es2's 5x3 box
   (`gpuidle.py`: every `i915_request_add` and fence signal on the one
   ring, both processes; 4 s each): the ring is never idle in either
   (0.000 ms idle per frame), so the frame is GPU-bound, not waiting
   for the X11 IMMEDIATE path (the reading of hw-int17 and hw-int18).
   GPU time per frame: g4vk's draw 9.353 ms, crocus's 9.055 ms (+0.30);
   the X server's copy of the presented image 1.585 ms for g4vk's image,
   1.554 ms for crocus's (+0.03). MAILBOX: the X server copies 0.51
   times per frame (167 copies, 1.518 ms each), hence 98-99 fps.

4. The same blur on both drivers (`blur.sh`: g4bench `fill 800 600 1
   blur` against gldraws's new `fill ... blur`, the same GLSL, 15
   lookups, 800x600, clear first, 150 frames, 3 runs; ms per frame):

   | texture, sampler | g4vk | crocus |
   |---|---|---|
   | UNORM, nearest, one level, 1:1 (vkmark's sampler) | 9.016-9.026 | 9.045-9.047 |
   | sRGB, nearest, one level, 1:1 | 10.921-10.925 | 10.888-10.898 |
   | UNORM, trilinear, uvscale 4 (g4bench's default) | 12.641-12.653 | 12.579-12.588 |
   | sRGB, trilinear, uvscale 4 | 26.485-26.492 | 26.638-26.649 |

   Like for like the drivers are within 0.5 % of each other in either
   direction (elk compiles the same shader for both). What the two
   applications do differently: vkmark's effect2d samples an
   `R8G8B8A8_SRGB` texture (vkutil `texture_builder`: the format is fixed;
   `desktop-background-800x600.png`, nearest, `maxLod` 0.25) and
   renders to the sRGB swapchain format it prefers; glmark2-es2 (GLES 2)
   samples an RGB UNORM texture (`effect-2d.png`, 800x600) into a UNORM
   back buffer. The sRGB decode of the 15 lookups costs both drivers 21 %
   at 1:1 (+1.9 ms here); the render-target format does not matter
   (vkmark `--pixel-format B8G8R8A8_UNORM`: 92 fps, the same as with
   B8G8R8A8_SRGB). So vkmark blur against glmark2's 5x3 box is not a
   like-for-like pair: the vkmark scene does the sRGB decode on top.
   crocus, which glmark2 does not drive through sRGB, would pay the same
   (row 2 of the table). The row is replaced in the table below by the
   like-for-like pair (row 1, vkmark's sampler) and kept as information.

### Change: adaptive fence wait (`nowaitspin`, bit 54)

`g4vk_queue.c` "Adaptive wait". Every binary syncobj that an execbuf
signals gets the time the execbuf returned (`sig_submit_ns`, per handle
below 4096; cleared by reset, CPU signal and import, carried over by
move and by the WSI's `SYNCOBJ_TRANSFER`); the device keeps a running
estimate of the time from that return to the fence's signal. A fence or
semaphore wait (`vk_sync_type::wait_many`, so `vkWaitForFences`,
`vkWaitSemaphores` on emulated timelines, the WSI's waits) whose
predicted signal is at most `max` (1 ms) away sleeps on a
`clock_nanosleep` timer (the thread's timer slack lowered to 1 us for
it, and put back) until `margin` (30 us) plus the recently measured
wake-up lateness before the predicted signal, then polls with
`SYNCOBJ_WAIT` timeout 0 until `margin` after it, then blocks as
before. A signal seen while polling is a sample for the estimate (1/4
weight), a fence found signalled after the sleep shortens it by a
margin, a blocking wait gives an upper bound (1/2 weight; also for the
waits predicted to be long, so that the estimate follows frames that
become short again). Waits on fences of unknown submission time (CPU
signalled, imported), status queries (timeout 0) and `WAIT_PENDING`
go to the runtime's wait unchanged. `G4VK_WAITSPIN=<margin_us>[,<max_us>]`
sets the parameters (`0` turns it off); `G4VK_DEBUG=nowaitspin` turns it
off. `G4VK_PERF` counts `wait_spins`, `wait_spin_hits`, `wait_sleeps`,
`wait_late`, `wait_blocked`, `wait_poll_ns`, `wait_backoff`.

Why polling helps beyond the wake-up latency: i915's fence `signaled()`
reads the seqno the GPU wrote to the status page, so a poll sees the
completion before the interrupt is handled; the polling core is not in
C3 when the GPU finishes; and the core's busy share rises above the
`ondemand` threshold (52-56 % with the default margin in `draws 10
same`), so the frame's CPU work runs at 1600 MHz.

Kernel side (item 1 of the brief, from the 6.8 source, not measured):
`DRM_IOCTL_I915_GEM_WAIT` on the batch BO ends in `i915_request_wait`,
which busy-waits up to `CONFIG_DRM_I915_MAX_REQUEST_BUSYWAIT` (8 us) and
only for a request already running, then sleeps on a dma-fence callback
that wakes the thread directly, as `SYNCOBJ_WAIT`'s callback does. For a
wait that starts 0.1-0.6 ms before the signal the 8 us spin ends first,
so `GEM_WAIT` would return no sooner than `SYNCOBJ_WAIT`.

The wait is the one hw-int18 left to "a busy wait" and work item E of
round 3 rejected as a spin before `SYNCOBJ_WAIT` (a spin of tens of
microseconds ends before the GPU does, one of the whole frame keeps a
core busy, `SYNCOBJ_WAIT`'s timeout is jiffies-based). The difference:
the CPU sleeps on a high-resolution timer for the predictable part of
the GPU time and polls only for about 30 us on either side of the
predicted signal, so the polling is about 0.03 ms per frame however long
the GPU part is (up to 1 ms; longer waits block as before).

Back-off: in vkmark `clear` MAILBOX (1584 fps) the waits are predicted
short but end unpredictably (the present thread's queue depth varies).
Without a back-off (test build g4vk-4625f0645057, `f5.sh`, 3 runs) 22 %
of the adaptive waits saw the signal while polling and the CPU per
presented frame was 0.203-0.220 ms against 0.177-0.183 with
`nowaitspin`, at the same frame rate. The final build keeps a score
(`wait_scored`: +2 per miss, -1 per hit, at most 64); at 32 or above only
every 16th predicted-short wait takes the adaptive path, the others
block at once (`wait_backoff`). vkmark `clear` MAILBOX on the final
build: `wait_backoff` 1341 of 1455 predicted-short waits in 3 s, CPU per
frame 0.179-0.184 against 0.176-0.181 (`nowaitspin`), 1584 fps both. The
g4bench loops are not affected (3015 of 3021 waits hit in `draws 10
same`).

#### Choice of the parameters (hardware, normal policy)

`ws.sh` (`cstate.sh`: ms per frame from g4bench, CPU time u+s over wall
time of the process, residency of the cores in C2/C3 and at each
frequency; 10000 frames of `draws`, 3000 of the clear), test builds of
this change before the back-off (identical in these loops):

| setting | draws 10 same | draws 1000 one | bare clear 800x600 | clear 256x256 |
|---|---|---|---|---|
| off (`nowaitspin`) | 0.209-0.210 ms, CPU 42-43 % | 0.274-0.278, 33-34 % | 0.701, 17 % | 0.183-0.185, 38-39 % |
| polling only (first build: timer slack 50 us, no sleep in short waits) | 0.143, 100 % | 0.213-0.218, 42-99 % | 0.656-0.664, 22-30 % | 0.125, 99 % |
| margin 20 us | 0.147-0.148, 52 % | 0.230-0.231, 44-45 % | 0.664-0.665, 21-22 % | 0.130, 47-48 % |
| margin 30 us (default) | 0.148-0.150, 56 % | 0.214, 40-41 % | 0.662-0.664, 22-23 % | 0.130, 53-54 % |
| margin 40 us | 0.148-0.149, 62 % | 0.214-0.216, 45-46 % | 0.660-0.661, 24 % | 0.132, 60 % |
| crocus | 0.175-0.179, 39-40 % | 0.281-0.282, 35 % | 0.683-0.684, 17-18 % | 0.169, 41-42 % |

In those runs, with margin 30, the core of `draws 10 same` sat at 1600
MHz 92 % of the time (off: 49 %), its C3 residency fell from 20-22 % to
1-6 %, and the CPU time per frame was lower than without the change
(0.086 against 0.092 ms: the same work at a higher clock). The final
build's own figures (cost table below) are less favourable: there the
CPU time per frame is higher. Polling only, the first variant, keeps
the core at 100 % for 0.003-0.005 ms more gain; 20 us misses the GPU end
in `draws 1000 one` (0.230). `G4VK_PERF` at margin 30, once the wake-up
lateness is learnt: `draws 10 same` 3015 of 3021 waits saw the signal
while polling, 4 late, 2 blocked, 0.028 ms of polling per frame; bare
clear 800x600 942 of 1021 hits, 57 late, 22 blocked, 0.030 ms per frame.

#### ftrace split (hw-int18 method, final build, normal policy)

300 frames, median of the last 250, ms (`trace.py`); "off" is the final
build with `nowaitspin`, "1.0" the 1.0 release, crocus is `gldraws`:

| segment | default 10 same | off 10 same | 1.0 10 same | crocus 10 same | default clear | off clear | 1.0 clear | crocus clear |
|---|---|---|---|---|---|---|---|---|
| frame period | 0.157 | 0.203 | 0.193 | 0.179 | 0.662 | 0.706 | 0.712 | 0.684 |
| user CPU: wait return to execbuffer | 0.031 | 0.033 | 0.036 | 0.028 | 0.042 | 0.043 | 0.051 | 0.030 |
| execbuffer ioctl | 0.017 | 0.020 | 0.020 | 0.021 | 0.034 | 0.035 | 0.034 | 0.036 |
| `i915_request_add` to fence signalled (GPU and interrupt) | 0.102 | 0.128 | 0.131 | 0.125 | 0.590 | 0.604 | 0.607 | 0.601 |
| fence signalled to wait return | 0.011 | 0.018 | 0.017 | 0.0175 | 0.004 | 0.023 | 0.023 | 0.023 |
| `SYNCOBJ_WAIT` calls per frame (polls included) | 8.9 | 1.0 | 1.0 | 1.0 | 7.5 | 1.0 | 1.0 | 1.0 |

The GPU segment shortens too (0.102 against 0.128 ms for `draws 10
same`): the CPU is out of C3 and at 1600 MHz when the GPU finishes, so
the interrupt and the signal are not delayed by the wake-up (the
segment includes the interrupt handling, hw-int17).

The pieces of the brief not done, with the reason:

* Cached load-op clear and a leaner submit (item 3): with the wait the
  bare clears are ahead (0.659 / 0.683 and 0.129 / 0.167 ms). The trace
  above shows g4vk's CPU work before the execbuffer at 0.042 ms against
  crocus's 0.030 for the 800x600 clear: still there, 0.012 ms, and still
  the driver's to take.
* `DRM_IOCTL_I915_GEM_WAIT` instead of `SYNCOBJ_WAIT` (item 1): from the
  kernel source only (above); not built.
* The `draws 1000 pc|ubo|tex` regression against hw-int17 (item 5): not
  examined. The rows are ahead of crocus by 34-38 %; the wait gives them
  0.014-0.055 ms. Still open.
* Power: the X200s has no RAPL and runs on AC; no energy figure. The
  cost is given as CPU time, busy share, frequency residency and C-state
  residency.

#### Who is ahead (perf-frame4, release g4vk-765c0b944a30, crocus the same day)

g4vk = this tree's release build with its defaults; crocus = the
distribution's crocus (Mesa 23.2.1). The normal idle policy decides;
"no C3" (`/dev/cpu_dma_latency` held at 0) is information. Spread = the
five runs of `perf.sh` (`f3.sh`, 15:34-15:55).

| benchmark | like for like | g4vk, normal (spread) | crocus, normal (spread) | g4vk / crocus, no C3 | ahead |
|---|---|---|---|---|---|
| draws 10 same (ms) | offscreen 256x256, one wait per frame (fence / `glFinish`) | 0.147 (0.146-0.152) | 0.175 (0.174-0.179) | 0.150 / 0.155 | g4vk (16 %) |
| draws 1 same (ms) | as above | 0.145 (0.145-0.151) | 0.180 (0.177-0.184) | 0.146 / 0.151 | g4vk (19 %) |
| draws 1000 one (ms) | one draw of 1000 triangles | 0.214 (0.212-0.228) | 0.272 (0.270-0.279) | 0.217 / 0.247 | g4vk (21 %) |
| draws 1000 same (ms) | 1000 draws, no state change | 0.352 (0.348-0.366) | 0.456 (0.453-0.458) | 0.350 / 0.434 | g4vk (23 %) |
| draws 1000 pc (ms) | push constant per draw against `glUniform4f` per draw | 1.174 (1.149-1.212) | 1.891 (1.881-1.896) | 1.151 / 1.850 | g4vk (38 %) |
| draws 1000 ubo (ms) | dynamic UBO offset per draw against `glUniform4f` | 1.241 (1.231-1.243) | 1.891 | 1.233 / 1.850 | g4vk (34 %) |
| draws 1000 tex (ms) | two textures alternated | 1.520 (1.496-1.564) | 2.320 (2.271-2.334) | 1.513 / 2.254 | g4vk (34 %) |
| bare clear 800x600 (ms) | load-op clear / `glClear`, one wait per frame | 0.659 (0.656-0.663) | 0.683 (0.681-0.684) | 0.651 / 0.660 | g4vk (4 %) |
| bare clear 256x256 (ms) | as above | 0.129 (0.128-0.137) | 0.167 (0.167-0.168) | 0.128 / 0.148 | g4vk (23 %) |
| fill 800x600, 3 textured layers (ms) | 3 full-screen textured quads | 5.298 (5.292-5.329) | 5.521 (5.510-5.527) | 5.252 / 5.484 | g4vk (4 %) |
| blur 5x3, 800x600, UNORM texture, nearest, 1:1 (ms) | g4bench / gldraws `fill ... blur`, same GLSL; vkmark's sampler without the sRGB decode | 9.016 (9.013-9.025) | 9.052 (9.046-9.052) | - | g4vk (0.4 %) |
| blur 5x3, sRGB texture, nearest, 1:1 (ms) | as above, `R8G8B8A8_SRGB` / `GL_SRGB8_ALPHA8` (vkmark's texture) | 10.922 (10.920-10.925) | 10.891 (10.885-10.894) | - | crocus (0.3 %) |
| blur 5x3, UNORM, trilinear, uvscale 4 (ms) | as above, g4bench's default sampler | 12.654 (12.646-12.659) | 12.590 (12.580-12.591) | - | crocus (0.5 %) |
| blur 5x3, sRGB, trilinear, uvscale 4 (ms) | as above | 26.501 (26.497-26.503) | 26.650 (26.650-26.652) | - | g4vk (0.6 %) |
| vkmark vertex / glmark2 build (fps) | IMMEDIATE against swap interval 0, 800x600 | 364 | 318 | - | g4vk (14 %) |
| vkmark texture / glmark2 texture | as above | 349-357 | 319-321 | - | g4vk (9-11 %) |
| vkmark shading gouraud, blinn-phong-inf, phong, cel / glmark2 shading | as above | 296, 255, 208, 199 | 262, 233, 195, 187 | - | g4vk (6-13 %) |
| vkmark effect2d edge / glmark2 3x3 laplace | as above | 202 | 171 | - | g4vk (18 %) |
| vkmark effect2d blur / glmark2 5x3 box | not like for like: vkmark samples an sRGB texture (item 4 above) | 92 (92-92) | 95 (94-95) | - | (crocus 3 %, information) |
| vkmark blur, vkmark's default MAILBOX / glmark2 | not like for like (MAILBOX: X copies at most one frame per refresh) | 99 | 95 | - | (g4vk, information) |
| Quake3e timedemo 640x480 (fps) | same engine, Vulkan against OpenGL renderer, windowed | 266.9-267.3 | 200.6-201.0 | - | g4vk (33 %) |
| Quake3e timedemo 1440x900 (fps) | as above, one run | 74.6 | 55.7 | - | g4vk (34 %) |

The 1.0 build (g4vk-9b82019f6a01, `ref` in `perf.sh`, the same minutes):
draws 10 same 0.214, draws 1 same 0.214, draws 1000 one 0.278, clear
800x600 0.710, clear 256x256 0.186 ms. This tree with `nowaitspin`:
0.209, 0.206, 0.273, 0.701, 0.179.

Every row the brief listed as behind is ahead, at the normal policy and
without C3. The rows where crocus is ahead are two of the like-for-like
blur variants, by 0.3-0.5 % (the same elk shader on the same sampler,
GPU-bound; the wait does not touch them: `nowaitspin` gives the same to
0.01 ms; the other two variants are ahead for g4vk by 0.4-0.6 %), and
vkmark blur IMMEDIATE against glmark2, which measures the sRGB decode
that vkmark's scene does and glmark2's does not. The 1.0.1 criterion is
met on every like-for-like pair except those blur variants, where the
drivers are level within 0.6 % in both directions; whether that counts
as met is the owner's ruling.

vkmark scenes (`f3.sh` vkfull, 5 runs, fps medians): MAILBOX vertex
763/765, texture 727/699, shading 501/386/283/265, effect2d edge 270,
blur 99, desktop 354, cube 1310, clear 1588, score 616; IMMEDIATE vertex
364/364, texture 357/349, shading 296/255/208/199, edge 202, blur 92,
desktop 241, cube 446, clear 472, score 295 (hw-int18: 615 / 295).
`nowaitspin` (3 runs): blur 92 / 99, clear 472-473 / 1588, the same.

#### Cost on the final build (`ws.sh`, release g4vk-765c0b944a30, normal policy)

16:08-16:09, 2 runs each; CPU = u+s of the process over its wall time
(one core is 100 %), CPU per frame = u+s over frames; frames: 10000 for
`draws 10|1 same`, 5000 for `draws 1000 one`, 3000 for the 800x600
clear, 10000 for the 256x256 clear.

| case | default: ms/frame, CPU, CPU per frame | `nowaitspin` | crocus |
|---|---|---|---|
| draws 10 same | 0.149-0.151, 64-69 %, 0.100-0.108 ms | 0.210, 42-43 %, 0.091-0.093 | 0.176-0.177, 39 %, 0.073 |
| draws 1 same | 0.148-0.150, 62-63 %, 0.097-0.098 | 0.204-0.205, 41 %, 0.087 | 0.182-0.187, 42-44 %, 0.081-0.087 |
| draws 1000 one | 0.213-0.218, 47-50 %, 0.108-0.112 | 0.278-0.279, 34 %, 0.100 | 0.281-0.282, 35 %, 0.104-0.106 |
| bare clear 800x600 | 0.659-0.661, 25 %, 0.170 | 0.699-0.701, 16-17 %, 0.120-0.123 | 0.684, 18 %, 0.127-0.130 |
| bare clear 256x256 | 0.126-0.133, 62-88 %, 0.086-0.117 | 0.183-0.184, 38-39 %, 0.072-0.074 | 0.167-0.169, 40-41 %, 0.071-0.074 |

The price of the gain: 0.008-0.05 ms more CPU per frame (the polling,
`wait_poll_ns` 0.028-0.030 ms per frame) and one core busy 47-88 %
instead of 34-43 % in loops that do nothing but wait for tiny GPU
frames. The C3 residency of the cores falls (`draws 10 same`: the busier
core 11-23 % in C3 against 20-22 %; the thread moves between the cores,
so the per-core split varies between runs). The spread of the 256x256
clear (62-88 %) is the second run, in which `ondemand` held the polling
core at 1867 MHz 63 % of the time. Applications with work between
frames or with a frame queue do not pay it (`f5.sh`, 3 runs each, CPU
per presented frame, default against `nowaitspin`): vkcube FIFO
0.440-0.460 ms both, IMMEDIATE 0.310-0.315 against 0.305-0.315; vkmark
`clear` IMMEDIATE 0.260-0.264 against 0.255; vkmark `clear` MAILBOX
0.179-0.184 against 0.176-0.181 (the back-off, above). Frame rates the
same in all of them.

Default: on (margin 30 us, max 1 ms), because the criterion is decided
at the normal policy and this change is what wins the small-frame rows;
`G4VK_DEBUG=nowaitspin` gives the 1.0 behaviour back. Whether the CPU
cost is worth it as the shipped default is the owner's decision; nothing
else in this round depends on it.

### Verification (perf-frame4)

* Host: release and debugoptimized builds g4vk-765c0b944a30, 0 warnings
  in `vulkan_gen4` (66 objects each); simtest PASS (957); shim-gate PASS
  (the shim's no-op `api.smoke` 6 and `simple_draw` 4 failures, as
  before); `validate --tier quick` CLEAN (rules: 0 findings above WARN
  outside the waivers; differential A/B DATA 6, EQUAL 302, UNSTABLE 1;
  A/N DATA 5, EQUAL 303, UNSTABLE 1).
* X200s, release (`f1.sh`): 42 g4bench images identical to the 1.0 build
  (debug build and `nowaitspin` included); `toggle all` on the debug
  build 0 error-like lines; vkcube FIFO, MAILBOX and IMMEDIATE, vkmark
  (score 616, MAILBOX), Quake3e 640x480 (267.5 fps, 0 messages), mpv
  (435 frames, 0 dropped) without error.
* X200s, presentcheck (`f2.sh`, release, default and `nowaitspin`):
  IMMEDIATE, MAILBOX, FIFO windowed and fullscreen, without wait
  semaphores (`-n`), with timeline signal delay (`-t -w 2`, with and
  without `-n`): 19 runs, 0 bad, 0 older, 0 torn, 0 X errors.
* X200s, CTS guard on debugoptimized g4vk-765c0b944a30 (`guard.sh`,
  fresh copy of `driver/ci/g4vk-gm45-fails.txt`): `wsi.xlib.*`,
  `api.command_buffers.*`, `api.object_management.*`,
  `api.external.fence.*`, `api.external.semaphore.*`,
  `synchronization.*@1/4`, `synchronization.*timeline.*@1/2`,
  `draw.*@1/4`: 0 lines in failures.csv in every group (the four `Warn`
  results of `object_management.alloc_callback_fail` are in the
  baseline's accepted set, as before). The test build before the
  back-off (g4vk-4625f0645057) passed the same groups.
* No GPU hang in any run (`/sys/class/drm/card0/error` without an error
  state, `dmesg` `GPU HANG` count 0 since boot).
* Baseline unchanged.

### Laptop bookkeeping

The deploy of this round's first test builds went through
`deploy-to-x200.ps1`, whose installer keeps 3 builds per slot: it pruned
the laptop's older builds, the 1.0 release among them
(g4vk-9b82019f6a01-release-core2, `current`). Reinstalled from host
tarballs (library hashes checked): 8990566de823 release and debug,
146e19d45257 release, 0e2a01fb2c68 release and debug, 9b82019f6a01 debug,
b7fcfef7dea3 release. The 1.0 release tree was recreated from the
b7fcfef7dea3 release tree, whose files hw-final found byte-identical to
it except `X200-BUILD-INFO.txt` (tree and wiring-patch hashes restored
in that file, `built_at` marked as reconstructed); library sha256
b81aaf87da7e, as at hw-final. Not restored (no host tarball):
696e564aaff0-core2, a1e787fb043e-core2, b7fcfef7dea3-core2. Later
installs used `x200-install.sh --keep 30`. `current` is the 1.0 release
build again.

## Release candidate 1.0.1: full sweep (hw-release101)

Session of 2026-11-28/29 on the X200s (8 GiB RAM since the upgrade; the
earlier sweeps ran with 3.8 GiB). Tree: main c007cbf (1.0.0 plus small
frames rounds 2 to 4, adaptive fence wait on by default), driver hash
g4vk-765c0b944a30. Not rebuilt: the gated tarballs of the integrate
worktree were used; the builds already installed from perf-frame4 matched
them file for file in the library (release `libvulkan_intel_gen4.so`
sha256 c22f115716e1..., debugoptimized c6050f3f13a3...), so nothing was
reinstalled. `current` was pointed at the release build for the session.

**Result: not clean.** The sweep found one intermittent segmentation
fault in the driver, a use-after-free introduced by round 4 (below).
deqp-runner reported it as a `Flake` (the case passed on its retry), so
`failures.csv` is empty in every group. The crash is still a driver
defect that the 1.0 build does not have, and the candidate is not shipped
with it. `current` is back on the 1.0 release build
(g4vk-9b82019f6a01-release-core2, library b81aaf87da7e).

### First contact (release build)

`f1.sh` of perf-frame4 with `cur` = the deployed prefix: 42 of 42 g4bench
images identical to the 1.0 build (release, debugoptimized and
`nowaitspin`; 14 cases, `G4B_DEPTH=1` included); `toggle all` on the
debugoptimized build 0 error-like lines; vkcube FIFO, MAILBOX, IMMEDIATE
rc 0; vkmark (MAILBOX) 617 (perf-frame4 616); Quake3e 640x480 267.5 fps,
0 driver messages; mpv 720p 436 frames, 0 dropped. Loaded libraries
checked: 1.0 b81aaf87da7e, release c22f115716e1, debugoptimized
c6050f3f13a3. Error state clear, `GPU HANG` 0 after each step.

### Full sweep (release build)

The plan of hw-release: the tracked `driver/tools/cts/` copies (`sweep.sh`
over `sweep-plan.txt`, 55 groups, `pipeline.*` at 1/2, `hw-group.sh`,
`deqp-hw-wrap.sh`), run from a session directory. They differ from the
laptop's `~/g4vk-test` copies only in licence headers, comments and the
`G4VK_TEST`/`X200_PREFIX` defaults. `BASELINE=` a fresh copy of
`driver/ci/g4vk-gm45-fails.txt` (326 entries). Started detached at 17:41,
finished 23:17: 20172 s (hw-release 20082 s), every group in one pass,
`DONE` in all 55.

| | hw-release101 (1.0.1 candidate) | hw-release (1.0.0) |
|---|---|---|
| cases | 2628386 | 2628386 |
| Pass | 171496 | 171497 |
| ExpectedFail | 292 | 292 |
| Fail, Crash, Timeout | 0 | 0 |
| Warn | 4 | 4 |
| Flake | 1 | 0 |
| Skip | 2456593 | 2456593 |
| lines in `failures.csv` | 0 in every group | 0 |
| error state after a group | clear after all 55 | clear |
| `GPU HANG` in dmesg | 0 before and after | 10 (all older) |
| segfault lines in dmesg | 1 (the Flake) | 0 |

Per group, every result is identical case for case to hw-release (a join
of the two `results.csv` per group) except one:
`dEQP-VK.synchronization.timeline_semaphore.device_host.write_ssbo_compute_indirect_read_ubo_compute.buffer_16384`
Pass -> Flake. Group totals (Pass / ExpectedFail / Skip, all equal to
hw-release apart from `synchronization`): api 55597 / 2 / 211906 (Warn 4),
binding_model 14085 / 124 / 136085, glsl 15943 / 2 / 12454, graphicsfuzz
749 / 0 / 8, image 12825 / 104 / 92717, multiview 406 / 32 / 400, pipeline
(1/2) 28778 / 21 / 556695, query_pool 402 / 0 / 18874, renderpasses
23302 / 7 / 58378, synchronization 2236 / 0 / 62635 + 1 Flake,
synchronization2 2 / 0 / 81615, texture 5029 / 0 / 20640, wsi 102 / 0 /
36774; clipping, compute, device_group, draw, dynamic_state,
fragment_operations, imageless_framebuffer, info, memory, memory_model,
rasterization, robustness, spirv_assembly, ssbo, subgroups, ubo, ycbcr
56, 89, 6, 948, 64, 66, 4, 20, 2612, 711, 124, 169, 1776, 3242, 10, 2141,
2 Pass, no other result; the 25 other groups all Skip.

### The Flake: use-after-free in the adaptive wait's submit stamp

At 21:20 (group `synchronization`) dmesg recorded `deqp-vk: segfault ...
in libvulkan_intel_gen4.so`; the first run of the case above died with
SIGSEGV and the retry passed. The faulting instruction is at offset
0xa494f of the release library: `g4vk_queue_submit`, the loop after the
last `execbuf_submit` that stamps each signal sync for the adaptive wait
(`sig_set(device, submit->signals[i].sync, t)`, `g4vk_queue.c`, round 4).
It loads `sync->type` to test for a DRM syncobj, and that pointer is
garbage (an unaligned value): the `vk_sync` has been freed. The stack
pointer is on a thread stack, not the main one.

Cause: once the execbuf that attaches the signal fences is in the
kernel, nothing keeps the application from destroying the signalled
objects. With `timelineSemaphore` enabled the runtime submits in DEFERRED
mode, and after a wait-before-signal it uses its submit thread. The
application thread sees the fence signal (a `VK_SYNC_WAIT_PENDING` wait
returns as soon as the fence is attached, and the GPU work of this case
is short) and destroys the fence or semaphore while the submitting thread
is still in the stamp loop. The runtime itself touches only the timeline
points it holds references to (`_signal_points`) after `driver_submit`.
Timeline points are not the freed object: they are refcounted and held
by the submission until `vk_sync_timeline_point_install`. The other
users of the signal syncs after the execbuf are safe: `lazy_reset_release`
dereferences them only when the submission failed, and then no fence was
attached. `g4vk_copy_sync_payloads` stamps each signal before its
transfer.

Attribution (`rerun.sh`: one `deqp-vk` process per run of the single
case, release build, about 0.3 s per run; every crash at 0xa494f; no
`GPU HANG`, error state clear):

| build, switches | runs | segfaults |
|---|---|---|
| 1.0.1 release, default | 1500 | 14 |
| 1.0.1 release, `G4VK_DEBUG=nowaitspin` | 1000 | 4 |
| 1.0.1 release, `G4VK_DEBUG=nowsiimplicit,nowsicopy,nolazyreset,nopresubmitreset` | 1000 | 9 |
| 1.0 release (g4vk-9b82019f6a01, b81aaf87da7e) | 1500 | 0 |

`nowaitspin` does not avoid it, because the stamp is written whether or
not the adaptive wait is enabled (only `wait_margin_ns` is zeroed). The
round-3 switches do not avoid it either. Earlier tries that did not
reproduce it: 100 runs of the case, 3 runs of all 957
`timeline_semaphore.device_host.*` cases, 1 run of the 250-case chunk of
the sweep's failing invocation.

Fix (not made in this session; a driver change invalidates the sweep):
take the syncobj handles (`sig_handle`) of the signal syncs before
`execbuf_submit`, where the submission still owns them, and stamp
`sig_submit_ns[h]` by handle after it. A handle reused after a destroy
then only receives a wrong prediction, which costs at most one bounded
poll before the blocking wait. The fixed build needs the case rerun
(more than 1500 runs, 0 crashes), the `synchronization` groups, and a
new full sweep for the release candidate. The baseline is unchanged:
this is a crash to fix, not an expected failure. (Fixed and verified in
hw-fix101, below.)

### Soak (release build, after the sweep)

04:10-04:33, `soak.sh` of hw-release unchanged (two rounds of one
Quake3e process with 30 timedemos and one vkmark `--run-forever`
process of 420 s, `G4VK_PERF=1`, samples per minute), plus fd counts
every 10 s in a separate run (04:49-04:54: one Quake3e process with 15
timedemos, one vkmark process of 180 s): 23 minutes of soak plus 5 of
the fd run.

| | round 1 | round 2 |
|---|---|---|
| Quake3e fps, first / last of 30 (range) | 267.4 / 269.8 (267.4-269.8) | 267.3 / 269.4 (267.3-270.1) |
| vkmark, first / last loop | cube 445 / 444, blur 91 / 91, clear 471 / 470, phong 206 / 206 (42 scene results) | cube 446 / 445, blur 91 / 91, clear 472 / 470, phong 206 / 206 (42) |
| i915 GEM during Quake3e | 159.8 MB, 40 objects | 159.9 MB, 45 objects (126 MB in the first sample, map load) |
| i915 GEM during vkmark | 5.3-8.3 MB, 32-37 objects | 7.4-9.3 MB, 34-38 objects |
| RSS Quake3e / vkmark | 122.1-123.6 / 79.2-80.2 MB (71.5 in the first minute) | 121.9-123.3 / 79.2-81.0 MB (72.5 in the first minute) |
| `free -m` used | 410-451 MB over the whole soak | |
| Quake3e process (282 s) | `bo_cache_hits` 10090, misses 5, `cmd_bo_kept_hits` 109774, 136 `gem_creates` | 10090, 5, 109856, 136 |
| vkmark process (420 s) | hits 389, misses 6, 301 `gem_creates` | identical |
| open fds | Quake3e 27-28 over 15 demo loads (14 samples, no trend); vkmark 9 in all 17 samples | |

Memory, GEM and fd counts are flat after warm-up, and the counters equal
hw-release's within one GEM creation per process. Error state clear and
`GPU HANG` 0 after every process.

### Quake3e timedemo 640x480 (release build)

`q3fd.sh`, three processes: 267.2 / 267.3 / 268.1 fps, rc 0, no driver
message, the process mapped c22f115716e1 (1.0.0: 267.3-267.9 at hw-final).

No GPU hang in the whole session (`GPU HANG` 0 since boot, error state
clear at the end). Logs and scripts: `artifacts/hw-release101/`; on the
laptop `~/g4vk-test/hw-release101`.

## Release candidate 1.0.1, second build: the use-after-free fixed (hw-fix101)

Session of 2026-11-29 on the X200s. Tree: main e94cd1d plus three
changes, build g4vk-86a48a034fbd (release `libvulkan_intel_gen4.so`
sha256 22fe0c7d1499cf7a..., debugoptimized 97d40298ffbdee46...). Host
logs and scripts: `artifacts/hw-fix101/` (git-ignored); on the laptop
`~/g4vk-test/hw-fix101`.

### The changes

1. 5909170: the adaptive wait's stamp (`g4vk_queue_submit`, after the
   last execbuf) is written by handle: the syncobj handles of the signal
   syncs are taken before the first execbuf, while the submission owns
   them, and the loop after the execbuf no longer touches
   `submit->signals[]`. A
   handle that a destroyed syncobj gave up and a new one took in between
   receives a stale stamp, which costs a wrong prediction only: every
   wait still gets its answer from `SYNCOBJ_WAIT`, and a predicted-short
   wait sleeps and polls for at most `wait_max_ns` plus the margin before
   it blocks.
2. 98ae177: the deferred-reset claim records handles; the release after
   a failed signal puts the bits back by handle, without reading the
   syncs.
3. 376d74c: every command buffer of a submission is locked
   (`submit_lock`) from before its first execbuf to the end of the
   submission, not only the one-time ones, and a device lock
   (`exec_lock`) spans the last
   execbuf's ioctl and the presumed-offset bookkeeping after it; the final
   `g4vk_bo_unref` of a BO waits for that lock.

### Audit: accesses after the execbuf that lets the submission complete

Scope: `git diff v1.0.0..main -- driver/src/intel/vulkan_gen4`, plus the
code those paths run after the ioctl. The rule throughout: an object used
by a submission may be destroyed, reset or recycled once the application
can observe the submission's completion (Vulkan: `vkDestroyFence`,
`vkDestroySemaphore`, `vkFreeCommandBuffers`, `vkResetCommandBuffer`,
`vkFreeMemory` and the other destroy commands require only that the queue
submissions referring to the object have completed execution). In
IMMEDIATE submit mode (no timeline semaphores, the usual case) that cannot
happen inside `g4vk_queue_submit`: the only host-observable signal is the
fence, and host access to it is externally synchronised with
`vkQueueSubmit`. In DEFERRED mode (`timelineSemaphore` enabled) the
submission runs after `vkQueueSubmit` has returned, on the runtime's
submit thread or in another thread's `vk_queue_flush`, and the window is
real. The earlier execbufs of a submission are not such a point: the
pending state of its command buffers ends with the whole batch, and every
signal is on the last execbuf.

| Site | Verdict | Reason |
|---|---|---|
| Adaptive-wait stamp after the last execbuf (`sig_set(device, submit->signals[i].sync, t)`, round 4) | **fixed** (change 1) | Read `sync->type` of a sync that the application may have destroyed; the hw-release101 Flake |
| `lazy_reset_claim` before the last execbuf | safe | Runs before the signal is in the kernel: a sync with a pending signal operation cannot be destroyed |
| `lazy_reset_release` after the execbuf (`g4vk_queue_submit`; CPU signal, `signal_many`, sync-file import, `g4vk_copy_sync_payloads`) | **fixed** (change 2) | The success path only unlocks. The failure path read `sync->flags` and `sync->type` (`lazy_handle`); a failed execbuf marks the device lost first, and on a lost device the application may destroy the syncs. Now by handle; a bit put back on a handle a new syncobj has taken is never seen, because the runtime answers every fence and semaphore wait and status query on a lost device with `VK_ERROR_DEVICE_LOST` before it reaches the sync |
| `g4vk_cmd_buffer_submitted` of ONE_TIME_SUBMIT command buffers (round 3) | safe | `submit_lock` is taken before the first execbuf and released after it; `g4vk_cmd_buffer_reset` and `g4vk_cmd_buffer_destroy` take it, and the runtime's free, recycle (`vk_command_buffer_recycle` calls the reset) and pool reset reach the driver only through those two |
| The unlock loop after the submission read `cmd->one_time` of every command buffer, locked or not (round 3) | **fixed** (change 3) | A command buffer without ONE_TIME_SUBMIT was not locked, so this read could be of a freed command buffer; every command buffer is locked now (one queue, the runtime serialises `driver_submit`: no lock-order inversion) |
| `execbuf_submit` after the last ioctl: `presumed_offset` of every BO in the execbuf, `cmd_buffer_update_presumed` (the batch BOs' relocation lists, the targets' offsets), `INTEL_DEBUG=bat` decode (before 1.0.0) | **fixed** (change 3) | Writes into BOs (memory, images, pipelines, query pools) and relocation lists the application may have freed; never seen to fail (a write into a freed heap block does not fault). The command buffers are held by `submit_lock`, the BOs by `exec_lock` |
| `g4vk_copy_sync_payloads` (WSI present, round 3) | safe (source stamp read hoisted in change 2) | Runs inside `vkQueuePresentKHR` on the presenting thread; host access to the queue and the swapchains is externally synchronised for the call. Each signal sync (the image's fence) is stamped before its own transfer, and the next one has not been signalled yet; the source (the wait semaphore) cannot be seen complete by the application before the present returns (binary semaphores have no host wait, and the queue is externally synchronised) |
| d63c775's queue wait before a present (`g4vk_queue_wait_submitted`) | safe | Touches only the `vk_queue`'s submit list under its mutex, and the queue lives as long as the device. `vk_queue_flush` and the submit thread take a submission off the list only after `driver_submit` has returned (vk_queue.c), so an empty list means every earlier execbuf is in the kernel |
| Adaptive wait: per-handle table `sig_submit_ns`, `wait_est_ns`, `wait_wake_ns`, `wait_miss`, `wait_probe` (round 4) | safe | Device-owned, atomic; a table entry is cleared when a syncobj is created or imported under that handle, and a stale entry only mispredicts (change 1). The waits read `waits[i].sync`, which the caller owns for the duration of the wait (an object must not be destroyed while a command uses it) |
| The other syncobj wrappers (reset, move, export, wait, signal success path) | safe | Operate on syncs the caller owns for the call, and touch none after a successful signal |
| Host operations, UBO pushes and `GEM_WAIT`s between the execbufs of one submission | safe | Before the last execbuf; nothing of the submission can be seen to complete |

### Host

* Release and debugoptimized g4vk-86a48a034fbd in slot `hw`: 0 warnings
  in `vulkan_gen4` (66 objects each); simtest PASS (957 results);
  shim-gate PASS (the shim's no-op `api.smoke` 6 and `simple_draw` 4
  failures, as before); `validate --tier quick` CLEAN (rules: 0 findings
  above WARN outside the waivers; differential A/B DATA 6, EQUAL 302,
  UNSTABLE 1; A/N DATA 5, EQUAL 303, UNSTABLE 1; as perf-frame4).
* Valgrind memcheck (3.18, installed into the throw-away toolchain
  container; the image has none) under the no-op drm-shim with
  `DRM_SHIM_SYNCOBJ=1`, debugoptimized builds, one suppression (glibc's
  `strncmp` in `is_dst` of the dynamic loader): the Flake case 25 times
  on the fixed build and 25 times on the unfixed g4vk-765c0b944a30 (the
  integrate worktree's tarball): 0 errors in all 50 processes. memcheck
  serialises the threads, and the race did not occur under it even on the
  unfixed build, so this run cannot attest to the fix; it shows that the
  new paths make no invalid access in these cases. Groups (deqp-runner,
  2 jobs, every case under memcheck): `synchronization.timeline_semaphore.device_host.*`
  at 1/8 (Pass 17, Fail 3, Skip 99: the shim writes no results),
  `synchronization.basic.*` (Pass 21, Skip 8), the timeline `one_to_n`,
  `n_to_one`, `wait`, `device_host.misc` cases (Pass 17, Skip 947),
  `api.object_management.{single,multithreaded_*}` at 1/4 (Pass 41),
  `api.command_buffers.*` at 1/6 (Pass 4, Skip 16): 0 errors in all 17
  processes. ASan was not tried (a separate sanitizer build of Mesa in the
  container).

### X200s: the case, the groups, the timing

`rerun.sh` of hw-release101 (one `deqp-vk` process per run of the single
case):

| build | runs | segfaults | non-Pass |
|---|---|---|---|
| fixed release | 3000 | 0 | 0 |
| fixed release, both cores loaded (nice 19 busy loops) | 1500 | 0 | 0 |
| fixed debugoptimized | 1000 | 0 | 0 |
| fixed release, all 957 `timeline_semaphore.device_host.*`, both cores loaded | 20 processes | 0 | 0 (193 Pass, 764 not supported each) |
| hw-release101 for comparison: 765c0b944a30 release | 1500 | 14 | |

On the debugoptimized build through `hw-group.sh` with a fresh copy of the
baseline (326 entries): `synchronization.*` complete Pass 2237, Skip 62635
(hw-release101: 2236 + the Flake); `wsi.xlib.*` Pass 50, Skip 3979;
`api.command_buffers.*` Pass 52, Skip 79; `api.object_management.*` Pass
404, Skip 49, Warn 4 (the accepted `alloc_callback_fail` set): 0 lines in
`failures.csv`, 0 Flake in every group, error state clear, `GPU HANG` 0.

Timing (`perf.sh draws` of perf-frame4, 5 runs, median ms per frame, the
same minutes; "pf4" = g4vk-765c0b944a30 release, "1.0" = g4vk-9b82019f6a01):

| case | fixed | pf4 | 1.0 | perf-frame4's figure |
|---|---|---|---|---|
| draws 10 same | 0.147 | 0.152 | 0.215 | 0.147 |
| draws 1000 one | 0.214 | 0.214 | 0.279 | 0.214 |
| bare clear 800x600 | 0.661 | 0.656 | 0.712 | 0.659 |
| bare clear 256x256 | 0.129 | 0.133 | 0.186 | 0.129 |

The differences are inside the five-run spreads (800x600: fixed
0.655-0.663, pf4 0.654-0.659); the fix costs nothing measurable.

### Full sweep (release build)

Exactly as hw-release101: the tracked `driver/tools/cts/` copies
(`sweep.sh` over `sweep-plan.txt`, 55 groups, `pipeline.*` at 1/2,
`hw-group.sh`, `deqp-hw-wrap.sh`; identical to hw-release101's files),
`runsweep.sh` of hw-release101 with its paths changed, `BASELINE=` a fresh
copy of `driver/ci/g4vk-gm45-fails.txt` (326 entries), `current` = the
fixed release build. Started detached at 05:49:57, finished 11:24:39:
20082 s, every group in one pass, rc 0 and `DONE` in all 55.

| | hw-fix101 (fixed) | hw-release101 (765c0b944a30) | hw-release (1.0.0) |
|---|---|---|---|
| cases | 2628386 | 2628386 | 2628386 |
| Pass | 171497 | 171496 | 171497 |
| ExpectedFail | 292 | 292 | 292 |
| Fail, Crash, Timeout | 0 | 0 | 0 |
| Warn | 4 | 4 | 4 |
| Flake | 0 | 1 | 0 |
| Skip | 2456593 | 2456593 | 2456593 |
| lines in `failures.csv` | 0 in every group | 0 | 0 |
| error state after a group | clear after all 55 | clear | clear |
| `GPU HANG` in dmesg | 0 before and after | 0 | 10 (all older) |
| new segfault lines in dmesg | 0 | 1 (the Flake) | 0 |

Case by case (a join of the `results.csv` of every group): identical to
hw-release in every case of all 55 groups; against hw-release101 the one
difference is the Flake,
`dEQP-VK.synchronization.timeline_semaphore.device_host.write_ssbo_compute_indirect_read_ubo_compute.buffer_16384`
Flake -> Pass. No case is in one run and not the other. The group wall
times are within a few percent of hw-release101's (`pipeline` 6671 s
against 6705, `api` 1229 against 1218, `synchronization` 283 against
286).

### After the sweep (release build)

* `f1.sh` of hw-release101 (`dbg` = the fixed debugoptimized build):
  42 of 42 g4bench images identical to the 1.0 build (release,
  debugoptimized and `nowaitspin`; 14 cases, `G4B_DEPTH=1` included);
  `toggle all` on debugoptimized 0 error-like lines; vkcube FIFO,
  MAILBOX, IMMEDIATE rc 0; vkmark (MAILBOX) 617; Quake3e 640x480 267.3
  fps, 0 driver messages; mpv 720p 435 frames, 0 dropped. Loaded
  libraries checked: 1.0 b81aaf87da7e, release 22fe0c7d1499,
  debugoptimized 97d40298ffbd.
* Quake3e timedemo 640x480 (`q3fd.sh`, three processes): 267.1 / 266.7 / 267.6 fps, rc 0, no driver message, the process mapped 22fe0c7d1499 (hw-release101: 267.2-268.1);
  then the fd run of hw-release101 (one Quake3e process with 15
  timedemos: 267.4-270.1 fps, 27-28 open fds in 14 samples; one vkmark
  `--run-forever` process of 180 s: 9 fds in 17 samples), as there.
* Error state clear and `GPU HANG` 0 after every step; no segfault line
  in dmesg in the whole session (the 28 since boot are all
  hw-release101's, before 04:02).

**Result: clean.** The fixed build passes the case 5500 times without a
crash, the reached groups and the full sweep with no Flake, no
unexpected result and no hang, and costs nothing measurable in the
small-frame loops. `current` is the fixed release build
(g4vk-86a48a034fbd-release-core2). The baseline is unchanged.

## Release 1.0.2 (1.0.1 plus one fix; verified on the X200s, 2026-12-22)

`emit_draw_body` always copies the programs just looked up into the draw
context. Before, it kept the old ones when the variant addresses were equal;
the context outlives a recording, so after a shader was destroyed a variant
that got a freed one's address was drawn with the freed prog_data. The code
dates from the dirty tracking (76d4cdb). 1.0.1 was not seen failing (0 of 25
runs of the case list that failed 25 of 25 on the later development tree).

Build g4vk-f8fee99fa5ff (release library sha256 e7e95a6ba109, debugoptimized
4259c3d71a7b). No warnings in `vulkan_gen4`; simtest and shim-gate pass.

| Check on the X200s | Result |
|---|---|
| The 250-case list, cold shader cache, 25 runs per build type | 0 of 50 failed |
| g4bench `run-toggle.sh`, `run-bindcache.sh` | 54 of 54, 16 of 16 same |
| CTS, debugoptimized: rasterization, draw, dynamic_state, clipping, fragment_operations, api.object_management, api.command_buffers, wsi.xlib complete; renderpasses 1/2, graphicsfuzz 1/3, glsl 1/5, pipeline.monolithic 1/9 | 23010 Pass, 10 ExpectedFail, 4 Warn (as 1.0.1), no unexpected result, no hang |
| g4bench medians of 5, ms per frame, 1.0.1 and 1.0.2 | `1000 same` 0.349, 0.349; `10 same` 0.147, 0.149; `1000 all` 9.190, 9.274 (+0.9 %) |
| Quake3e 640x480, 3 runs each | 266.6-267.1 fps with 1.0.1, 267.2-267.4 with 1.0.2 |

No full sweep on this build. The baseline is unchanged.

## Refactor round (after 1.0.1; verified on the X200s, 2026-12-22)

Six structural changes, no new feature. Final build g4vk-97aebcc8dbf8.
Sections above that name `genX_draw.c` for something listed under item 4,
or a switch listed under item 5, describe the builds they measured.

1. **Compile at pipeline creation, variants in the pipeline cache.**
   * `vkCreateGraphicsPipelines` predicts the inputs of the first draw from
     the pipeline state (`g4vk_prog_key.c` "Prediction") and compiles the
     VS, FS, CLIP and SF programs for them. A wrong guess costs a compile at
     the first draw, never a wrong result. A VS or FS that elk cannot
     compile, also without the guessed descriptor state, fails the creation.
   * `vkGetPipelineCacheData` stores the VS and FS variants compiled so far.
     The data is hashed, restored kernels pass the mask-stack and jump
     checks again, damaged data is rejected; the cache UUID covers the
     driver build and every compile switch. CLIP/SF kernels are not stored.
   * Compiles run outside the variant cache lock; a thread that needs a key
     being compiled waits for that compile.
   * `G4VK_PERF`: `pipeline_compiles`, `draw_compiles`, `variant_waits`,
     `variant_restores`.
   * Known limits: a small draw that sets push constants and reads a UBO
     uses the FS that pulls its UBOs, which is not predicted; a pipeline
     that hits the pipeline cache is not predicted; views without four plain
     channels and an active occlusion query miss; compute shader blobs
     (`g4vk_compute.c`) have no hash.
2. **Keys from the gathered inputs only.** The VS, FS, CLIP and SF keys are
   built from `struct g4vk_prog_inputs` (`g4vk_prog_key.c`), which
   `genX_draw_programs.c gather_inputs` fills and the program cache
   compares; the key builders get no command buffer, draw state or
   descriptor. Render-target SURFACE_STATEs are packed from
   `struct g4vk_rt_key` alone, which now holds the redirected depth layer.
3. **Internal draws keep the pass's rendering.** Resolves, blits, lowered
   copies and depth/stencil copies are bracketed by `meta_begin` and
   `meta_end` (`genX_meta.c`); callers save nothing. The draw fallback of
   `shadow_copy` is covered too, but no image reaches it.
4. **`genX_draw.c` split:** entry points `genX_draw.c`, draw state and dirty
   tracking `genX_draw_state.c`, units, CURBE, vertex input and primitives
   `genX_draw_emit.c`, UBO push `genX_draw_ubo.c`, depth redirects, shadow
   copies and vertex repacking `genX_draw_workarounds.c`, the driver's own
   draws `genX_meta.c`; shared parts `genX_draw_internal.h`, the per-command-
   buffer caches `g4vk_draw_cache.h`.
5. **32 of 48 `G4VK_DEBUG` switches removed;** their bits stay reserved.
   `nostatecache` now switches off every draw-time cache. Command streams at
   default switches are those of the build before (309 workloads of the
   validator's quick tier); a deliberate fault in each absorbed cache is
   detected.
6. **Dirty rules as tables** (`dirty_rules`, `dyn_rules` in
   `genX_draw_state.c`) that the code runs. A state without a row does
   everything; a row that names too little aborts under `checkdirty`.

### Fixed: draws with the prog_data of a destroyed shader (in 1.0.1, fixed in 1.0.2)

`emit_draw_body` kept the programs of the last draw context when the variant
addresses were equal. The context outlives a recording, so a variant that got
the address of a freed one was drawn with the freed prog_data. Seen in
`dEQP-VK.rasterization.fill_rules.clipped_partly` after 137 other cases
("draw refused: the VUE or the constants do not fit in the URB", garbage
CURBE length). The code dates from the dirty tracking (76d4cdb). With a cold
shader cache, debugoptimized: 25 of 25 runs of the case list failed before
the fix, 0 of 25 after; the items 1-3 build 11 of 25 before, 0 of 25 after;
1.0.1 0 of 25 without the fix. The differential validator did not find it:
its workloads did not reuse a variant address.

### Results on the X200s

Final build unless noted; no hang, error state clear, no segfault.

| Check | Result |
|---|---|
| 16 CTS groups (draw, dynamic_state, multiview, clipping, rasterization, query_pool, ubo, fragment_operations, wsi.xlib, conditional_rendering complete; renderpasses 1/2, graphicsfuzz 1/3, copy/clear 1/4, texture 1/4, glsl 1/5, pipeline.monolithic 1/9) | 38605 Pass, 42 ExpectedFail, no unexpected result; conditional_rendering all Skip |
| g4bench `run-toggle.sh`, `run-bindcache.sh`, default and `checkdirty` | 54 of 54 and 16 of 16 same in each |
| depthlayer | 14 of 14 |
| 24 pipelines drawn cold and from a stored cache | same image, also as 1.0.1 (earlier builds: 4 threads, damaged and foreign cache data) |
| Host: simtest, shim-gate, validate quick | PASS, PASS, CLEAN |

Full sweep (`driver/tools/cts/sweep.sh`, `sweep-plan.txt`) on the final
release build, 2026-12-22: 55 groups, 20861 s, 171497 Pass, 292 ExpectedFail,
4 Warn, 0 lines in `failures.csv`, no hang, no segfault; every case has the
result it had with 1.0.1. The `pipeline` group ran at 1/2, as in every sweep.
The baseline is unchanged.

g4bench, release builds, median ms per frame of 9 interleaved runs:

| case | 1.0.1 | items 1, 2, 3, 5 | final |
|---|---|---|---|
| `draws 1000 pipe` | 7.889 | 7.716 | 7.556 |
| `draws 1000 tex` | 1.519 | 1.506 | 1.512 |
| `draws 1000 pc` | 1.183 | 1.165 | 1.169 |
| `draws 1000 ubo` | 1.241 | 1.218 | 1.243 |
| `draws 1000 same` | 0.351 | 0.352 | 0.352 |
| `draws 1000 all` | 9.118 | 9.115 | 9.250 (+1.4 %) |
| `draws 10 same` | 0.148 | 0.147 | 0.148 |

The `all` case lost its time with the split; the cause is not known (the
emitters are still inlined and of equal size). Quake3e 640x480: 267.1-268.2
fps with 1.0.1, 267.7-268.7 final.

First use, 24 pipelines, release, median of 5 (items 1-3 build):

| | 1.0.1 | with item 1 |
|---|---|---|
| creation, cold | 175 ms | 440 ms |
| first draws, cold | 335 ms | 297 ms |
| creation, warm | 6.6 ms | 8.9 ms |
| first draws, warm | 332 ms | 9.0 ms |

The cold case is the known limit above (small draws, push constants and a
UBO). Quake3e from a cold start: 53 of 68 compiles at pipeline creation, 64
compiles in 1.0.1, total compile time 89-90 ms against 85-91 ms.

### Validator: views of one image by level and layer (S-10, B-06)

Validator only; the release library is byte-identical to the one of dbd4a04
(the build name differs, since `validate/` is part of the driver hash).

B-06 (sampled after a write without a texture-cache invalidate) and S-10
(sampled while rendered to, WARN) compared surfaces that select their level
and layer through LOD and Minimum Array Element by byte range from the common
base, so every layered mip generation was reported: each draw samples one
level and renders to the next, and the barrier of the blit comes before its
first layer. Views of one layout (same base, element size, LOD-0 size, pitch
and tiling) are now compared by levels and layers (`p4_coverage`); everything
else as before. The tile-row comparison also took a texture view with Surface
Min LOD above 0 for level 0, which could have hidden a finding; it no longer
applies to such views.

Findings in mode A, dbd4a04 against this change, same streams:

| Case list | B-06 | S-10 |
|---|---|---|
| quick tier without the new line | 0, 0 | 239, 197 |
| new line `mipgen` (`generate_mipmaps.from_previous_level`, 1/8) | 300, 0 | 372, 0 |
| denser copy, blit, resolve and view cases | 180, 0 | 265, 7 |

Every finding that went away is of a `generate_mipmaps` case and none is
new. The S-10 left are all in render-pass cases, presumably passes that read
an attachment they write; they were not decoded.
Real violations stay findings: rule tests with a common level, a common layer
and another layout; and in a captured mip generation, clearing the
texture-cache flush of one level change gives B-06 for the six draws of that
level, of all six level changes for all 30. The driver was right in every case
looked at. Not covered: a depth buffer is still compared by byte range.
