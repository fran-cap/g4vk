# Changelog

## Unreleased

- **Less first-use stutter.** Fragment shaders and the clip and setup
  kernels compile at pipeline creation for the predicted state, and
  `VkPipelineCache` data holds compiled code. Creating a pipeline without a
  warm cache takes longer in exchange.
- **A shader the compiler cannot handle fails pipeline creation** instead
  of the recording of the first draw.
- **Debug switches.** 32 `G4VK_DEBUG` switches of finished measurements are
  gone; `nowaitspin` and the diagnostic ones stay.
- **Structure.** `genX_draw.c` is split into six files; variant keys,
  render-target surfaces and dirty rules each have one source.
  `driver/STATUS.md` "Refactor round".

## 1.0.2 (2026-12-22)

Bug fix release: 1.0.1 plus one fix.

- **Draws with a destroyed shader's data.** A command buffer recorded again
  after a shader was destroyed could draw with that shader's freed data if a
  new shader got the same address: a refused draw, possibly wrong rendering.
  Found in the development tree; not seen failing with 1.0.1, which has the
  same code.

## 1.0.1 (2026-11-29)

Performance release: g4vk is ahead of crocus on the X200s in every
measured benchmark that has a like-for-like OpenGL counterpart, at the
normal power management. `driver/STATUS.md` "Small frames, round 2" to
"round 4" hold the analysis and the measurements.

- **Small frames, round 2.** Load-op clears as rectangles, a trimmed
  flush, no zeroing of state that is fully written.
- **Small frames, round 3.** Presents rely on the kernel's implicit
  synchronisation and signal through one sync-object transfer (13 to 4
  system calls per presented frame, 27 to 32 % less CPU per presented
  frame); fence and semaphore resets are deferred to the next signal;
  one-time-submit command buffers are reset behind their submission. A
  present on a device with deferred submission waits for the queue; a
  submission no longer holds a device-wide lock across its CPU jobs.
- **Small frames, round 4.** Adaptive fence wait: a wait predicted to end
  within 1 ms sleeps on a timer until shortly before the predicted signal,
  polls for about 60 us around it and then blocks as before; waits that
  keep missing the prediction back off to the blocking wait. On by
  default; `G4VK_DEBUG=nowaitspin` restores the 1.0.0 wait and
  `G4VK_WAITSPIN=<margin_us>[,<max_us>]` tunes it. Cost: in a loop that
  only waits for very short GPU frames one core is busy 47 to 88 % of the
  time instead of 34 to 43 %.
- **Tools.** `driver/tools/presentcheck`, a wrong-frame test of the
  present path; sRGB and nearest texture options for the blur fill of
  g4bench and gldraws.
- **Fixes.** With deferred submission (timeline semaphores enabled) the
  driver touched objects after the execbuffer that lets another thread
  destroy them: the signal syncs (new in round 4, found by the release
  sweep as a rare crash), and the buffer objects and relocation lists of
  the submitted command buffers (present since before 1.0.0). Both are
  closed; `driver/STATUS.md` "hw-fix101" has the audit.

Measured (release build, ms per frame, g4vk / crocus): draws 10 same
0.147 / 0.175, draws 1 same 0.145 / 0.180, draws 1000 one 0.214 / 0.272,
bare clear 800x600 0.661 / 0.683, 256x256 0.129 / 0.167; Quake3e 640x480
267 / 201 fps. vkmark's blur scene (92 fps) against glmark2's 5x3 box
(95 fps) is not a like-for-like pair: vkmark samples an sRGB texture; on
the same shader and texture the two drivers are within 0.6 %.

The CTS baseline is unchanged (326 expected failures, all waived).

## 1.0.0 (2026-11-28)

First release: a Vulkan 1.1 driver for the Intel GM45 (Gen4.5), with
`VK_KHR_swapchain` and `VK_KHR_vulkan_memory_model`, developed and
verified on one ThinkPad X200s. Not a conformant implementation. The
entries below follow the milestones and rounds of `driver/STATUS.md`,
oldest first; the section named in each entry holds the details and the
verification. The repository history starts at M6 (2026-11-24); the
earlier milestones are in the first commit.

### Foundation

**Research and toolchain (M0).** Prior art, the gap between Gen4.5 and
Vulkan 1.1, Mesa and i915 notes and the catalogue of Gen4 workarounds
(`docs/research/`). A container build of Mesa, the Vulkan CTS and the
Vulkan tools for Ubuntu 22.04 and `-march=core2`, with deployment into a
private prefix on the laptop (`docs/toolchain.md`).

**M1, the ICD enumerates.** Instance, physical device, properties,
features, formats and memory heaps from tables and ISL predicates; only
G4X devices are accepted. `vulkaninfo` and the `info`, `version_check` and
`device_init` CTS groups pass under the no-op DRM shim and on the X200s.

**M2, objects without rendering.** Device, queue, memory allocation and
write-combined mapping, buffers, images, command buffer recording, fences
and semaphores on DRM sync objects. Shim and hardware results are
identical; valgrind reports no error on the object and memory groups.

**M3, first pixels.** Graphics pipelines through Mesa's common pipeline
code with VS, FS, CLIP and SF kernels compiled by `elk` at draw time,
draw-state emission, batch submission with relocations, clears and the
BLT transfer commands. `api.smoke.triangle` renders on the hardware.

**M4, presentation.** X11 swapchains through the common WSI code, depth
and stencil, textures and samplers, descriptor sets, uniform buffers and
push constants. `vkcube` runs for ten minutes on the X200s.

### Vulkan 1.1 breadth

**M5a, the GPU side.** Indirect draws including the Count variants,
multiview, eight colour attachments with dual-source blending, 1D, 2D,
3D, cube and array textures with view swizzles and subsets, texel
buffers, unnormalized samplers, input attachments, blits, depth/stencil
copies, BC1 to BC5, clip distances, polygon modes LINE and POINT, robust
buffer access.

**M5b part 1, compute on the CPU.** Compute pipelines run in an embedded
llvmpipe as CPU jobs between batches, with storage buffers, storage
images, texel buffers, shared memory, atomics, barriers and
`VK_KHR_vulkan_memory_model`; read-only storage buffers and images in
vertex and fragment shaders; occlusion queries.

**M5b part 2, multisampling and sampler emulation.** 4x multisampling as
ordered-grid supersampling with resolves, sample shading, sample masks
and alpha-to-coverage. Emulated in the shader: depth compare on cube and
array textures, `textureGather`, `textureQueryLod`, integer LOD lookups
in vertex shaders, cube views of 2D-array images, 3D border clamping.

**M6, texture compression and the full sweep.** `textureCompressionBC`
(BC6H and BC7 decoded on the CPU), `VK_KHR_create_renderpass2` and the
other extensions the common runtime provides, device-side events as CPU
jobs. The first sweep of every CTS group on the X200s (`pipeline.*` at one
half) produced the expected-failures baseline (925 entries) and three
fixes (the mask-stack depth scan, cube shadow LOD, demotes inside loops).

**After M6.** Hardware review items: the `elk` compute-to-MRF hazard fixed
by patch 0002, integer division and `pow` lowered away from the Gen4 math
unit, which gave wrong results for a uniform first operand.

**M7a, review fixes.** Three read-only reviews (core objects, GPU command
generation, shaders and compute) led to one commit per finding, each
merged and run on the X200s against the baseline: allocation accounting
against the heap, device-lost handling after partial submits, image size
limits, sparse and protected flags refused.

### Performance

**Performance milestone (packages R0, A, E1, C, B, S, D).** Counters
(`G4VK_PERF`) and the benchmark `g4bench`, a device-level BO cache, the
program signature cache, the draw-state cache, per-segment submission
with `I915_EXEC_NO_RELOC`, X-tiled swapchain images and binding reuse.
1000 identical draws went from 14.4 to 2.47 ms per frame, vkmark from
197 to 260.

**Dirty tracking, second round, geometry round.** Per-draw dirty tracking
of application state (1000 identical draws 0.44 ms), sampler sharing and
narrower unit-state updates for textured draws and pipeline binds, URB
partition and varying linking between VS and FS for geometry-heavy
frames.

**UBO range push, two rounds.** Constant-offset uniform-buffer ranges
read from CURBE instead of pulled per access, then cached source reads, CURBE reuse and an adaptive choice between push and
pull.

**Small frames and clears (perf-small).** Depth/stencil clears merged
into the first draw, the cost of push-constant rewrites priced into the
adaptive push, a kept internal program entry. vkmark 276 to 294; ahead of
crocus in every comparable scene but blur.

**Frame floor (perf-frame).** Immediate submission for devices created
without the timeline-semaphore feature, one reset per command-buffer begin, batch and state
buffers kept across frames, a kernel heap for shader kernels, kept
application program entries. User CPU per small frame 0.052 to 0.038 ms.
Crocus stays ahead in the 10-draw frame, the bare clear and vkmark blur.

### Host tools

**g4sim.** A simulator of the Gen4.5 execution unit that replays captured
draws on the host, with checkers for constructs the hardware treats as
undefined and hardware probes that settled its quirk table
(`docs/design/eu-simulator.md`).

**g4val.** A command-stream validator: a DRM shim that models the i915
execbuffer contract and rules for ordering, unit state, surfaces,
samplers and BLT commands (`docs/design/batch-validator.md`).

**perfvfy and texemu.** Self-checking stress tests for the caches of the
performance work, and a harness that runs the driver's texture lowering
inside lavapipe and judges it with the CTS.

### Closing the gaps for 1.0

**Baseline audit (app-audit).** Every one of the 925 expected failures
assigned to a cause and checked against the CTS source; the gaps hidden
behind NotSupported results searched for (`docs/release-1.0.md`).

**gap-rest.** Timestamp queries, derivatives at the logical pixel under
4x supersampling, the waiver list for the cases that are test-suite
issues.

**gap-misc.** Control-flow flattening for shaders that nest deeper than
the EU mask stacks, CPU repacking for vertex stride 2048, a layer-0
temporary for fragment shaders that compute depth into another layer or
level (the direct form hangs the GPU).

**gap-tex.** Cube maps with non-power-of-two faces, depth, integer or
compressed formats sampled as 2D arrays with seamless edges in the
shader; per-texel shadow compare; gather on cube maps; cube views with a
base level or a reduced level count. Baseline 403.

**gap-rest2.** Spilling in `elk`'s Gen4 fragment-shader register
allocator (patches 0004 and 0006), up to 96 sampler entries per stage
(patch 0005), timeline semaphores (emulated; the DRM shim learned to model
sync objects, patch 0007), clip distances with large vertex outputs
(patch 0008). Baseline 314.

**gap-tex2.** Linear filtering at the wrap edge of non-power-of-two
REPEAT textures in the shader, uncompressed views of compressed cube
faces, a shadow copy for multi-face views of native cubes. Baseline 302.

**gap-bigkernel.** Kernels whose jumps exceed the 16-bit Gen4 jump count
branch through an add to the instruction pointer (patch 0009); every jump
is checked. Baseline 296, all of it waived.

**Release candidate.** The release build type is the shipped build. A
full sweep on it, including the half of `pipeline.*` no earlier sweep
selected, has no failure outside the baseline; that half added 30 cases
of an already waived test family. Baseline 326, all of it waived.

**Applications.** Quake3e with OpenArena 0.8.8 runs on the X200s in the
default and the offscreen 4x/bloom/HDR configuration, 24 to 33 % faster
than the same engine on crocus at the first run and 266 fps at 640x480
after the performance rounds; mpv 0.34.1 plays video through Vulkan.

### Known at release

- 326 CTS cases are expected failures, each waived with its reason
  (`driver/ci/g4vk-gm45-waivers.txt`).
- Crocus is ahead in three measured cases (10-draw frame, bare clear,
  vkmark blur).
- Not conformant, not submitted; one test machine.
