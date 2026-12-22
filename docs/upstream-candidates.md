# Upstream candidates: final list for the owner

State 2026-11-28 (rel-fin), `main` after the 1.0.0 release build
(g4vk-9b82019f6a01, named g4vk-451024ca9ee2 since the build-name change
of `docs/toolchain.md`, "Build name"). Nothing listed here has been posted, filed or sent
anywhere. This is the list the owner asked for: every defect found in an
upstream project while building g4vk, every patch carried here that could
go upstream in substance, and every test-suite defect behind a waiver.
The analysis behind most Mesa and kernel entries is in
`docs/research/08-upstream-bug-candidates.md` (cited as "08 #n"); this
file is the decision list, that file the evidence.

## Rules that apply to every entry

| Project | Route | AI-disclosure and authorship requirement |
|---|---|---|
| Mesa (elk, crocus, common code, drm-shim, intel/dev), piglit | issue or merge request on gitlab.freedesktop.org | `third_party/mesa/AGENTS.md`, `docs/submittingpatches.rst`: agents do not open issues or merge requests or comment; a human submits and takes responsibility; AI-generated code carries `Generated-by: LLM` (or `Assisted-by: LLM`); the commit message and code comments sent upstream are written by the human. The patch headers in `driver/patches/` are AI-written and cannot be sent as they are. |
| Linux kernel (i915) | mail to intel-gfx / dri-devel (`scripts/get_maintainer.pl`) | disclosure of tool assistance in the submission plus a human `Signed-off-by` from the person who tested it |
| VK-GL-CTS | GitHub issue on KhronosGroup/VK-GL-CTS (public route); a fix through the project's contribution route (Gerrit for Khronos members; check `CONTRIBUTING` for external pull requests) | no AI policy known to this repository; check at submission time and state tool assistance in any case |
| Vulkan-Loader | GitHub issue on KhronosGroup/Vulkan-Loader | as VK-GL-CTS |

Every Mesa entry needs a reproducer that uses only upstream components
(crocus with piglit or dEQP-GLES, or code inspection for dead code):
"a private Vulkan driver hits it" is not a report. Line numbers in
Mesa's `src/intel/compiler/elk`, `src/gallium/drivers/crocus` and
`src/intel/isl` are valid for the pinned commit `bb986060e010` and for
Mesa main as of 2026-11-24 (`bb59ce45785e`): those directories were
byte-identical then (08, "What was compared"). Hence a patch in
`driver/patches/` that touches only elk is expected to apply to that main
commit; none was re-applied to a later main here.

"Tested on hardware" below means: run on the X200s (GM45) inside the
g4vk build. No patch here has been tested with crocus or on any other
GPU generation.

Readiness levels used: **ready in substance** (a patch exists, applies
to the pinned commit, verified on the GM45 through g4vk; needs a human
rewrite of the text, a crocus reproducer and a rebase check),
**sketch** (fix described, no patch), **report only** (no fix proposed),
**no action** (recorded so that nobody files it).

## Count

| Project | Entries | Of which with a patch here |
|---|---|---|
| Mesa elk compiler | 12 | 7 (0002, 0003, 0004, 0005, 0006, 0008, 0009) |
| Mesa crocus | 4 | 0 |
| Mesa common code (intel/dev, drm-shim; Vulkan runtime, ISL, WSI: none found) | 2 | 1 (0007) |
| Linux kernel i915 | 1 | 0 |
| VK-GL-CTS test defects | 8 | 0 |
| Vulkan loader and tools | 1 (no action) | 0 |
| Others | 0 | 0 |
| **Total** | **28** | **8** |

Not upstream material: `driver/mesa-wiring.patch` (every hunk is g4vk
wiring: the `intel_gen4` choice in `meson.options`, `with_intel_gen4_vk`
and its `subdir()` in `meson.build`; no upstream fix in it) and
`driver/src/intel/vulkan_gen4/sim/texemu/lavapipe-texemu.patch` (a
simulator test harness for this repository).

## 1. Mesa: elk compiler

Ordered by value to upstream (reach in GL on crocus first, then
severity).

### E1. Two-operand math (POW, INT DIV/REM) sent in scalar mode when the first operand is a uniform

- Wrong: `elk_gfx4_math()` infers the message's Source Structure from the
  SEND source region; a uniform base (POW) or denominator (INT DIV/REM)
  is a scalar region, so the math box computes channel 0 of each
  4-channel group and broadcasts it: one result per 2x2 subspan.
- Evidence: 08 #1 (elk `elk_eu_emit.c:1799-1830`, `:1809-1813`;
  G45 PRM Vol 4, Extended Math, "Source Structure", and 6.1.1.2);
  g4vk works around it with `lower_fpow` and `nir_lower_idiv`
  (`driver/src/intel/vulkan_gen4/g4vk_shader.c:102-111`,
  `G4VK_DEBUG=noidivlower` / `nofpowlower` reproduce it,
  `driver/STATUS.md` lines 94 and 99).
- Patch here: none (sketch in 08 #1: an explicit data-type argument).
- Tested on hardware: the defect yes (g4vk, odd-x pixels wrong); a fix
  no.
- Affected: Gen4, G4X, Ironlake (every `ver < 6` FS); GL-visible with
  `pow(uniform, varying)` from GLSL 1.10.
- Form: piglit shader_test (08 #1 has one) run on crocus GM45 first, then
  a Mesa issue or merge request with the piglit test.

### E2. Jumps beyond the 16-bit Jump Count truncated silently (GPU hang)

- Wrong: `elk_inst_set_gfx4_jump_count()` takes an `int16_t`; distances
  beyond 32767 units are truncated without a diagnostic, and compaction
  then indexes `compacted_counts[]` outside the program.
- Evidence: 08 #13; `driver/STATUS.md` "Long jumps" (line 3552);
  `dEQP-VK.graphicsfuzz.spv-copy-object` and five more
  (`driver/src/intel/vulkan_gen4/sim/tests/shaders/gf-spv-*.g4t`); G45
  PRM Vol 4 14.2.20.
- Patch here: `driver/patches/0009-elk-gfx4-long-jumps-through-ip.patch`
  (reroutes through `add(1) ip ip imm32`). Ready in substance; a minimal
  upstream alternative is to fail the compile.
- Tested on hardware: yes (hw-int15, release sweep).
- Affected: Gen4/G4X/Ironlake, all stages; crocus and i965 equally.
- Form: Mesa issue with a piglit shader_test (GraphicsFuzz "stable maze"
  GLSL), then merge request.

### E3. Gen4/5 FS register spilling fails, and loops forever, next to varying pull loads

- Wrong: the varying pull's payload occupies the spill MRFs (m13-m15);
  `get_used_mrfs()` counts a message's own header; `assign_regs()` does
  not stop when `spill_reg()` fails, so the compile never ends.
- Evidence: patch header of 0004; old reports "Register spilling not
  supported with m14 used" (fdo #86469, #90631, #91259, 08 #9 "Existing
  reports"); `driver/STATUS.md` lines 3301-3308 (compiles killed at 60 s
  before 0004).
- Patch here: `driver/patches/0004-elk-gfx4-spill-next-to-varying-pulls.patch`.
  Ready in substance.
- Tested on hardware: yes.
- Affected: Gen4/5 FS (the endless loop on every spilling FS with a
  varying pull); Gen6 unchanged by the patch.
- Form: merge request referencing the old reports; reproducer a piglit
  shader_test with register pressure and a dynamically indexed uniform
  array on crocus.

### E4. compute-to-MRF moves a varying-pull offset into m14 across a uniform pull

- Wrong: a uniform pull gets its MRF (m14 on Gen4/5) only after
  `compute_to_mrf()` has run; the pass moves a varying-pull offset into
  m14 above it, and the uniform pull's header overwrites it. The comment
  "nothing else does" in `lower_uniform_pull_constant_loads()` is wrong
  on Gen4-6.
- Evidence: 08 #9 (`elk_fs.cpp:2742-2751`,
  `elk_lower_logical_sends.cpp:1940-1947`); capture
  `driver/src/intel/vulkan_gen4/sim/tests/bugs/m14-mixed-pulls.g4c`
  (MRF_CLOBBER in g4sim) and its patched counterpart;
  `dEQP-VK.glsl.struct.uniform.struct_array_dynamic_index_fragment`.
- Patch here: `driver/patches/0002-elk-compute-to-mrf-stop-at-uniform-pull.patch`.
  Ready in substance. Open from 08: the intermittency of the CTS case
  before the fix is not explained.
- Tested on hardware: yes.
- Affected: Gen4-6 FS with both pull kinds.
- Form: merge request after a crocus shader_test shows it (08 #9).

### E5. `isinf()` false and `isnan()` true for an infinity on Gen4

- Wrong: on GM45 `cmp.z` of two equal infinities is false; elk lowers
  `isinf` to `cmp.z` and `isnan` to `cmp.nz x, x`.
- Evidence: 08 #12; `driver/src/intel/vulkan_gen4/sim/tests/eu/hw-cmp-inf.g4t`
  (hardware probe); `driver/STATUS.md` line 4395. Owner's ruling: accepted
  as crocus behaves the same.
- Patch here: none (sketch: `cmp.ge` forms).
- Tested on hardware: the measurement yes.
- Affected: Gen4/G4X; Ironlake unverified. crocus too.
- Form: Mesa issue (report only), with the probe result.

### E6. Shadow compare on array surfaces emitted unguarded on Gen4 (GPU hang)

- Wrong: elk's Gen4 sampler lowering emits `sample_c` on array
  surfaces, which the hardware does not support before GT and which hangs
  the GM45.
- Evidence: 08 #7; g4vk lowers it in the driver
  (`driver/src/intel/vulkan_gen4/g4vk_nir_tex.c:1177`, `:1677`).
- Patch here: none (g4vk's lowering is driver NIR, not an elk patch).
- Tested on hardware: the hang yes (g4vk); crocus reachability no.
- Affected: Gen4 (crocus if it exposes `EXT_texture_array` shadow
  samplers on GM45, unverified).
- Form: Mesa issue only after a crocus piglit `ext_texture_array` shadow
  test hangs.

### E7. vec4 `load_ubo` at a non-constant offset ignores the component inside the vec4

- Wrong: for a dynamic offset the swizzle is not advanced by the offset
  within the 16 bytes (`elk_vec4_nir.cpp:639-705`).
- Evidence: 08 #5; g4vk's `align_ubo_load`
  (`driver/src/intel/vulkan_gen4/g4vk_nir_lower.c:856-881`).
- Patch here: none.
- Tested on hardware: the g4vk measurement yes; GL reachability no.
- Affected: vec4 stages, Gen4-7.
- Form: drop if the crocus shader_test of 08 #5 passes; otherwise an
  issue.

### E8. `textureSize` of a single-layer 1D array reports 0 layers

- Wrong: the Gen4-6 single-layer fix-up clamps component 2 only; a 1D
  array keeps its layer count in `.y`.
- Evidence: 08 #8 (`elk_fs_nir.cpp:6585-6591`, `elk_vec4_nir.cpp:2070-2074`);
  `driver/src/intel/vulkan_gen4/g4vk_nir_tex.c:107`.
- Patch here: none (one-line sketch).
- Tested on hardware: the measurement yes (GM45).
- Affected: Gen4-6; GL-visible on Sandybridge only.
- Form: small merge request if a Sandybridge test is available;
  otherwise report only.

### E9. FS register allocation attempts that a pressure bound rules out

- Wrong (performance, not correctness): every pre-RA scheduling mode
  tries a non-spilling allocation even when the live set alone exceeds
  the register file; on 43000-instruction shaders that is most of the
  compile time.
- Evidence: patch header of 0006 (4 to 5 s on a desktop CPU, several
  times that on the Core 2 Duo); generated code unchanged;
  `driver/STATUS.md` lines 3304-3305.
- Patch here: `driver/patches/0006-elk-skip-allocation-attempts-ruled-out-by-pressure.patch`.
  Ready in substance.
- Tested on hardware: yes (release sweep).
- Affected: every elk FS (Gen4-8: crocus, hasvk).
- Form: merge request with compile-time figures from shader-db on
  crocus.

### E10. Gen4/5 sampler indices above 15

- Wrong (limitation): the descriptor's 4-bit Sampler Index limits
  Gen4/5 to 16 samplers; the header's Sampler State Pointer is already
  used for Haswell and works on Gen4/5 too.
- Evidence: patch header of 0005 (G45 PRM Vol 4 4.8.1.2, Vol 2 R0.3);
  `driver/STATUS.md` lines 326, 3349.
- Patch here: `driver/patches/0005-elk-gfx4-sampler-index-above-15.patch`.
  Ready in substance.
- Tested on hardware: yes.
- Affected: Gen4/5; crocus exposes 16 samplers there, so GL does not
  reach it. Value for a Vulkan driver only.
- Form: merge request only together with an in-tree user; otherwise
  no action.

### E11. Gen4 CLIP kernel register budget with a large VUE (`view_volume_only`)

- Wrong (limitation): the Gen4 CLIP kernel keeps 3 + 6 + nr_userclip
  vertices in registers; a 22-slot VUE then exceeds the 128 GRFs CLIP_STATE
  can describe.
- Evidence: patch header of 0008;
  `driver/src/intel/vulkan_gen4/genX_draw_programs.c:410-432`;
  `driver/STATUS.md` lines 3417, 3436.
- Patch here: `driver/patches/0008-elk-gfx4-clip-view-volume-only.patch`
  (new key field, crocus unchanged).
- Tested on hardware: yes.
- Affected: Gen4/5. Whether crocus can reach the overflow (many varyings
  plus user clip planes) is unverified.
- Form: no action unless a crocus case overflows; then an issue.

### E12. Gen4-6 varying pull loads addressed in 16-byte entries (option)

- Wrong (robustness, unverified for crocus): the sampler `ld` of a varying
  pull on a pitch-1 buffer surface can read up to 12 bytes past the
  surface; the data-port reads check bounds in 16-byte units.
- Evidence: patch header of 0003 (G45 PRM Vol 4 5.10.2, 5.10.3);
  `driver/STATUS.md` line 794.
- Patch here: `driver/patches/0003-elk-gfx4-pull-offset-in-vec4s.patch`
  (an option, off for crocus).
- Tested on hardware: yes (g4vk, option on).
- Affected: Gen4-6 drivers with pitch-1 buffer surfaces; a crocus
  out-of-bounds read is not demonstrated.
- Form: no action unless crocus shows an out-of-bounds read.

## 2. Mesa: crocus

### C1. `clip_halfz`: CLIP kernel still clips at z = -w

- Wrong: crocus selects D3D API mode for ZERO_TO_ONE clip control, but the
  Gen4/5 CLIP kernel's near plane stays z + w >= 0 (elk
  `elk_clip_util.c:35-48`, crocus `crocus_state.c:954-961`).
- Evidence: 08 #3; crocus's own CI list has
  `dEQP-GLES2.functional.clip_control.depth_mode_zero_to_one,Fail`;
  g4vk's corrected plane works on the GM45 (`genX_draw_emit.c`, comment
  at the top).
- Patch here: none (sketch in 08 #3: a `clip_halfz` key bit in elk and a
  second plane table in crocus).
- Tested on hardware: the corrected plane yes (g4vk); crocus no.
- Affected: Gen4/5 (elk and crocus).
- Form: merge request that also removes the CI expectation line.

### C2. URB_FENCE cacheline padding never runs

- Wrong: the byte count is tested with a dword-count mask (`& 15 > 12`
  is never true), and the pad amount would be wrong if it ran.
- Evidence: 08 #2 (`crocus_state.c:813-822`); g4vk's correct version
  `driver/src/intel/vulkan_gen4/genX_draw_emit.c`,
  emit_urb_fence.
- Patch here: none (sketch in 08 #2).
- Tested on hardware: no (no failing observation on GM45).
- Affected: Gen4/5 crocus; the erratum is documented for Broadwater.
- Form: small merge request by inspection, stated as untested on
  affected silicon.

### C3. No sampler-cache invalidation after render-to-texture on G4X/ILK

- Wrong (plausible): below Gen6 crocus flushes with render-target flush
  only; g4vk needed Texture Cache Flush Enable on the GM45.
- Evidence: 08 #6; `driver/src/intel/vulkan_gen4/genX_emit.h:132-146`;
  confounded by E1 and E4 (08 Part A 2).
- Patch here: none.
- Tested on hardware: the g4vk measurement yes; a GL failure no.
- Affected: G4X, Ironlake.
- Form: issue only with a GL reproducer showing stale texels.

### C4. crocus G41 CI expectations that g4vk measurements corroborate

- Data only (08 #11): cube LOD and filtering, NPOT REPEAT precision.
- Patch here: none. Form: no action; information for whoever works on
  those entries.

## 3. Mesa: common code

Vulkan runtime, ISL and WSI: nothing found that is an upstream defect.
The ISL tiled-memcpy, llvmpipe `finalize_nir`, `load_sample_pos`,
`gfx6_gather_wa`, logic-op, cube REPEAT and Gen7-only opcode leads were
all g4vk-side misuse (08, "Not a bug / ours"). `VK_DRIVER_ID` for an
out-of-tree driver (08 Part A 5) is a registration question, not a
defect.

### M1. `has_bit6_swizzle()` asserts X tiling where i915 returns `TILING_NONE`

- Wrong: on a Gen4 machine with "L-shaped" memory i915 silently turns
  X tiling into none; Mesa's probe asserts (`intel_device_info.c:368`).
- Evidence: 08 #4 (both sides in source).
- Patch here: none.
- Tested on hardware: no (needs mismatched DIMMs).
- Affected: Gen4 (crocus, i965, hasvk's probe code shared).
- Form: issue by inspection, or merge request after a reproduction.

### M2. drm-shim: model binary syncobjs

- Wrong (test infrastructure): drm-shim gives every syncobj handle 1 and
  lets every wait succeed, so drivers that defer submissions (the Vulkan
  runtime's emulated timelines) crash under it.
- Evidence: patch header of 0007; `driver/STATUS.md` line 82 (the
  `synchronization.timeline_semaphore.device_host.*` crash).
- Patch here: `driver/patches/0007-drm-shim-model-binary-syncobjs.patch`
  (opt-in, `DRM_SHIM_SYNCOBJ=1`). Ready in substance.
- Tested on hardware: not applicable (host test tool); verified in the
  shim gate.
- Affected: every driver tested with drm-shim in Mesa CI.
- Form: merge request (drm-shim maintainers).

## 4. Linux kernel: i915

### K1. "failed to set rcs0 head to zero" at error level on every GM45 hang reset

- Wrong (cosmetic): the message is logged although the following chip
  reset recovers.
- Evidence: 08 #10 (v6.8 `gt/intel_ring_submission.c:330-349`); the
  code changed in mainline since.
- Patch here: none.
- Tested on hardware: the message yes (6.8.12); a current kernel no.
- Affected: G45/GM45.
- Form: only if it persists on a current mainline kernel: mail to
  intel-gfx asking to demote it, with the disclosure and a human
  sign-off on any patch.

No other kernel candidate: whole-GPU reset is by design, the
`cliprects_ptr` EINVAL was a g4vk uAPI misuse, and the one hard machine
freeze has no lead (08, "Not a bug / ours").

## 5. VK-GL-CTS: test defects behind waivers

Source: `driver/ci/g4vk-gm45-waivers.txt` (CTS 1.4.7.1 source lines in
each family's header). The W-H families share one defect: the shader
writes storage memory from the VS or FS, but the case does not require
`vertexPipelineStoresAndAtomics` / `fragmentStoresAndAtomics` (optional
in Vulkan 1.1; without them such variables must be NonWritable, vkspec
1.1 chapter 30). Every driver without those features is affected (the
features are false on several mobile and older implementations). One
issue listing all seven families, or one issue per test file, is the
owner's choice; one per file is easier to fix. Ordered by entries and
reach.

| # | Family (waiver file line) | Entries | Test file and lines (CTS 1.4.7.1) | Suggested form |
|---|---|---|---|---|
| T1 | W-H2 (116) | 124 | `binding_model/vktBindingDescriptorSetRandomTests.cpp:373-376`: checkSupport tests only the vertex-pipeline feature; unchanged on CTS main 2026-11-26 | GitHub issue; one-line fix |
| T2 | W-H1 (19) | 88 | `image/vktImageCompressionTranscodingSupport.cpp:3427-3436` (shader), `:3523` (no feature check) | GitHub issue |
| T3 | W-H3 (246) | 48 | `pipeline/vktPipelineBindPointTests.cpp:189-240`; unchanged on CTS main | GitHub issue |
| T4 | W-J (353) | 32 | `multiview/vktMultiViewRenderTests.cpp:1461-1477`, `:2808-2831`, `:2754`, `:1322-1323`: the reference assumes the standard 4x sample locations and never checks `standardSampleLocations` (`:4632-4680`); vkspec 1.1 chapter 31 allows other locations when it is false | GitHub issue; affects every implementation with non-standard locations |
| T5 | W-H4 (300) | 16 | `image/vktImageDepthStencilDescriptorTests.cpp:457`, `:575`; unchanged on CTS main | GitHub issue |
| T6 | W-H6 (333) | 7 | `pipeline/vktPipelineMultisampleTests.cpp:5688`; `vktPipelineMultisampleShaderBuiltInTests.cpp:1687,1762`; `vktPipelinePushConstantTests.cpp:3007,3030` | GitHub issue |
| T7 | W-H5 (321) | 7 | `renderpass/vktRenderPassUnusedAttachmentSparseFillingTests.cpp:340,351`; `vktRenderPassLowResolutionZTests.cpp:1615,1785-1805` | GitHub issue |
| T8 | W-H7 (346) | 2 | amber `crash_test/divbyzero_vert.amber`, `logical_copy/initialized_struct.amber`: no `DEVICE_FEATURE` line | GitHub issue (or amber file fix) |

For each: patch here none; tested on hardware yes (the failures are the
release sweep's, `driver/ci/g4vk-gm45-fails.txt`); readiness: report with
source lines ready, reproducer is any implementation that reports the
feature false. Before filing, check CTS main again (W-H1, W-H5, W-H6,
W-H7 and W-J were not re-checked against main).

Not CTS defects: W-P (`conformanceVersion` 0.0.0.0, correct for a driver
without a conformance submission; permanent, no report) and W-Q (loader,
section 6).

## 6. Vulkan loader and tools

### L1. W-Q: jammy loader returns trampolines for extension commands of a device created without them

- The jammy Vulkan loader (1.3.204) returns its trampolines from
  `vkGetDeviceProcAddr` where the case requires NULL; with the 1.4.363
  loader the case passes (waiver file line 403).
- Fixed upstream already; a report to Vulkan-Loader would duplicate it.
  An Ubuntu stable update for one CTS case is not worth requesting.
- Form: **no action**.

No Vulkan-Tools, glslang, SPIRV-Tools or deqp-runner defect was found.

## 7. Others

None. piglit tests are part of the Mesa entries above (the reproducers
E1-E4, E6, E7, C1, C3), under Mesa's policy.

## Suggested order for the owner

1. E1 and C1 (GL-visible, reproducers exist, small fixes).
2. E2, E3, E4 (patches exist; each needs a crocus reproducer and a
   human-written commit).
3. T1-T8 (CTS issues; source lines are ready, no hardware needed).
4. C2, M2, E9 (inspection or infrastructure patches).
5. The rest only after the reproduction step named in each entry.
