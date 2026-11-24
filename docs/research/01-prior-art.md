# 01 - Prior art: Vulkan on old Intel GPUs and on similarly limited hardware

Research pass of 2026-11-22. Target: Lenovo ThinkPad X200/X200s, Intel GM45 / GMA 4500MHD
(Gen4.5, "G4X"/Cantiga, PCI 8086:2a42), Core 2 Duo Penryn, Lubuntu 22.04 primary, Windows 7 secondary.

Evidence conventions:

- `mesa:<path>:<line>` refers to the read-only upstream Mesa checkout at `third_party/mesa`
  (VERSION `27.0.0-devel`, HEAD `bb986060e010`, committed 2026-11-22).
- **[fetched]** = the page body was retrieved and read in this pass.
- **[snippet]** = only a search-engine result summary was seen; the page itself was not retrieved
  (freedesktop.org GitLab/pipermail and several other hosts returned HTTP 403 or a bot wall).
  Treat as medium/low confidence.
- **UNVERIFIED** = stated from background knowledge, not confirmed against any source in this pass.

---

## Bottom line

1. **Nobody has shipped, or publicly attempted, a hardware Vulkan driver for Intel Gen4/Gen4.5/Gen5/Gen6.**
   No fork, merge request or mailing-list patch series for it was found. Intel Vulkan in Mesa
   starts at Gen7 (Ivy Bridge), and even Gen7 has been permanently "incomplete"/non-conformant for
   ten years. The only on-record maintainer statement is Jason Ekstrand's 2016 reply about Gen6:
   "Probably not. Sandy Bridge lacks several hardware features that are required to properly
   implement Vulkan." Gen4.5 is two generations further down.
2. **The building blocks for a Gen4.5 driver are nevertheless all still in upstream Mesa main** as of
   2026-11-22: the `crocus` Gallium GL driver (Gen4-Gen8), the `elk` shader compiler (the legacy
   Intel backend, including the Gen4/5 fixed-function clip/SF/GS program generators), `hasvk`
   (Gen7/Gen8 Vulkan, the closest structural template), `isl`, `genxml` and `blorp`. They are
   maintained at a low rate (bug fixes in the 26.0/26.1 release notes). No removal plan was found,
   but a 2024 developer remark about a future "Vulkan-only main + GL legacy branch" split exists
   [snippet].
3. **Every project that put Vulkan on pre-Vulkan-class hardware ended in one of three places:**
   (a) abandoned by maintainers as not worth it (panvk on Midgard, Turnip on a5xx and older,
   PowerVR pre-Series6, NVK pre-Kepler, VC4 officially);
   (b) a deliberately non-conformant "Vulkan-shaped subset" (RPi-VK-Driver on VC4: assembly
   shaders only, cannot legally be called Vulkan);
   (c) conformance bought by a long list of optional features left off plus software emulation of
   the mandatory ones (v3dv on VideoCore VI: no BC textures, no multiDrawIndirect, no 32-bit
   indices on V3D 4.2, multiview through an injected geometry shader).
4. **A conformant Vulkan 1.1 on GM45 hardware alone is not realistic; a non-conformant Vulkan 1.1
   that runs real programs is plausible only as a hybrid.** The GL driver for this GPU tops out at
   GL 2.1 / GLES 2.0, with no MSAA, no geometry shaders, no transform feedback, no compute, one
   constant buffer per stage and 8192 px textures (all read directly from crocus). Vulkan 1.0 makes
   `robustBufferAccess` mandatory and 1.1 adds `multiview`; 4x MSAA, compute shaders and storage
   buffers are baseline too. Those have to come from CPU fallback or be advertised-but-emulated.
   **[Corrected in verification pass]** The list above is what *crocus/elk expose*, not what the
   *hardware* can do. The G45 PRM documents a programmable GS thread stage, render-target arrays
   with a per-vertex Render Target Array Index, 16 viewports, GS-driven stream output and
   bounds-checked data-port buffer read/write messages (see section 1.5, "Driver limit versus
   hardware limit"). Only MSAA and compute are confirmed absent at the hardware level. Mesa never
   implemented the others for Gen4/5, so they are new driver/compiler work rather than CPU
   fallback by necessity.
5. **Lavapipe is the correctness baseline and the fallback engine.** It is Vulkan 1.4 in this tree and
   needs only SSE2 (SSE4.1 gives its best code path; Penryn has SSE4.1, no AVX). It will be slow on
   a 2-core ULV, but it defines "working", and its code is the natural source for CPU fallback paths.
6. **Windows 7: no Vulkan ever existed for GMA 4500, and a hardware ICD there is not feasible** in any
   reasonable effort. Intel's Windows Vulkan support started at Skylake. The only practical
   Windows 7 option is a software ICD.

---

## 1. Intel in Mesa

### 1.1 Which generations have (or ever had) Vulkan

The split is encoded directly in the device-probe calls of the current tree:

| Driver | API | Generation range accepted | Evidence |
|---|---|---|---|
| `crocus` | OpenGL (Gallium) | Gen4 - Gen8 | `mesa:src/gallium/drivers/crocus/crocus_screen.c:561` (`intel_get_device_info_from_fd(fd, &screen->devinfo, 4, 8)`) |
| `iris` | OpenGL (Gallium) | Gen8+ | `mesa:src/gallium/drivers/iris/iris_bufmgr.c:2720` (`..., 8, -1`) |
| `hasvk` | Vulkan | Gen7 - Gen8 only | `mesa:src/intel/vulkan_hasvk/anv_device.c:1603` (`..., 7, 8`) |
| `anv` | Vulkan | Gen9+ | `mesa:src/intel/vulkan/anv_physical_device.c:3068` (`..., 9, -1`) |

So in upstream Mesa, **no Vulkan driver accepts a Gen4, Gen5 or Gen6 device**. GM45 (0x2a42) is
listed only in the crocus PCI table: `mesa:include/pci_ids/crocus_pci_ids.h:8`
(`CHIPSET(0x2a42, g4x, "CTG", "Mobile Intel GM45 Express Chipset")`).

Status of Gen7 inside hasvk (the oldest hardware that does have Vulkan):

- Haswell, Ivy Bridge and Bay Trail log "... Vulkan support is incomplete" at device creation and
  are flagged `is_alpha`; only Gen8 is "fully supported"
  (`mesa:src/intel/vulkan_hasvk/anv_device.c:1608-1622`).
- Alpha devices report `conformanceVersion` 0.0.0.0 (`anv_device.c:749-757`); a 2021 commit titled
  "anv: don't advertise vk conformance on GPUs that aren't conformant" introduced this [snippet:
  https://lists.freedesktop.org/archives/mesa-commit/2021-October/125112.html].
- Gen7 loses features relative to Gen8 even inside hasvk: no 8/16-bit storage, no `shaderInt64` /
  `shaderInt16` / `shaderFloat64`, no ETC2 on some parts, 8192 px image limit, no integer-format
  MSAA (`anv_device.c:174-175, 366, 385-388, 987, 1091-1092`).
- Gen7 still uses kernel relocations instead of softpin (`anv_device.c:1689`), which matters for a
  Gen4 design: Gen4 has no softpin/full-PPGTT either (hardware detail belongs in the hardware
  research document).
  **[Corrected in verification pass]** "No softpin" is imprecise. The kernel reports
  `I915_PARAM_HAS_EXEC_SOFTPIN` as true on every generation (Linux v6.8
  `drivers/gpu/drm/i915/i915_getparam.c:142`, in the "all of these are always true" group). What
  Gen4 lacks is any PPGTT: `GEN4_FEATURES` in v6.8 `drivers/gpu/drm/i915/i915_pci.c:200` sets no
  `ppgtt_type`, while Gen6/Gen7 set `INTEL_PPGTT_ALIASING` (lines 281, 329) and Gen8+
  `INTEL_PPGTT_FULL` (line 424). All clients therefore share the one global GTT, so a driver
  cannot own its address space and relocations are the practical model; crocus builds relocation
  lists (`mesa:src/gallium/drivers/crocus/crocus_batch.c:178-183`).

Take-away: **even the generation that Intel themselves supported never reached conformance.**
(Refers to Gen7. Inferred from the tree: `is_alpha` yields conformance version 0.0.0.0. Not
checked against the Khronos conformant-products list: UNVERIFIED as a historical "never".
Gen8 in hasvk reports 1.2.0.0 or 1.3.0.0, `anv_device.c:759-765`.)
The upstream response to "old hardware cannot do everything" was "ship it flagged incomplete",
not "refuse" - a precedent that fits this project.

### 1.2 History (short)

- anv was published by Intel at Vulkan 1.0 launch (February 2016) and shipped in Mesa 12.0
  "for Intel hardware from Ivy Bridge onward" [snippet: gamingonlinux Mesa 12 article]. Launch
  date itself: UNVERIFIED in this pass.
- 2016-02-23, mesa-dev, thread "[vulkan] No support for Intel Sandybridge (gen6) GPUs?":
  Sedat Dilek asked whether Sandy Bridge would be supported later; Jason Ekstrand (anv lead)
  answered: **"Probably not. Sandy Bridge lacks several hardware features that are required to
  properly implement Vulkan."** [fetched via mirror:
  https://www.mail-archive.com/mesa-dev@lists.freedesktop.org/msg107310.html; original:
  https://lists.freedesktop.org/archives/mesa-dev/2016-February/108393.html (403 from this
  machine)]. The reply does not enumerate the features. That is the only maintainer rationale
  found; no later thread revisits it.
- A Fedora devel-list message from the same month reportedly says Ironlake and earlier are "almost
  certainly never going to be supported" [snippet only; the page is behind a bot wall:
  https://lists.fedoraproject.org/archives/list/devel@lists.fedoraproject.org/message/IGJVPGYWRA4SEJKHIV3SLPOMI65HKBF2/].
- Classic `i965` (the previous GL driver for Gen4+) was removed from main after Mesa 21.3 and lives
  on the `amber` branch for critical fixes only; users were told to move to iris or crocus
  (`mesa:docs/amber.rst:4-24`).
- `crocus` (Dave Airlie and others) was merged for Mesa 21.2 covering Gen4 through Haswell
  [snippet: Phoronix "Intel Gallium3D Driver Merged Into Mesa 21.2 For Gen4 Through Haswell
  Graphics"]; it later also took Gen8 (range 4..8 in the tree today).
- The Gen7/Gen8 Vulkan code was split out of anv into `hasvk` in Mesa 22.3 so anv could drop
  legacy paths [snippet: Arch bug FS#76724 "[mesa] >= 22.3: add vulkan support for older Intel
  GPUs via new vulkan-drivers option"; Gentoo bug 888057]. The meson option is
  `intel_hasvk` (`mesa:meson.options:195`).
- The compiler was split the same way: `brw` (Gen9+) and `elk` (Gen8 and older). Both directories
  exist (`mesa:src/intel/compiler/`); iris builds elk only for its Gen8 variant
  (`mesa:src/gallium/drivers/iris/meson.build:59`). Release in which the split landed (24.1):
  UNVERIFIED.
  **[Verification pass]** Now confirmed from in-tree release notes: elk fork in 24.1
  (`mesa:docs/relnotes/24.1.0.rst:982`, "intel/elk: Fork Gfx8- compiler by copying existing
  code"); crocus in 21.2 (`mesa:docs/relnotes/21.2.0.rst:1733`, "crocus: initial gallium driver
  for Intel gfx 4-7"); hasvk split in 22.3 (`mesa:docs/relnotes/22.3.0.rst:3143, 3149`, "hasvk:
  remove entrypoints for gfx9+", "anv: remove support for gfx7/8"; no hasvk entry in
  `22.2.0.rst`).

### 1.3 Attempts at Vulkan on Gen4/Gen5/Gen6

Searches (web search, standard and extended modes) for an out-of-tree Sandy Bridge / Ironlake /
GM45 Vulkan fork, merge request or issue returned **nothing**: no repository, no MR, no patch
series. Distribution documentation uniformly says Gen6 and older have no Vulkan (Gentoo wiki
"Intel" table; Lutris driver docs) [snippet]. The Arch bug FS#79802 "[mesa-amber] vulkan driver for
pre broadwell gpus" is a packaging request about hasvk, not a new driver [snippet].

Absence of evidence is not proof; direct search of gitlab.freedesktop.org was not possible from
this machine (bot wall). Listed under open questions.

Why it was never done - reasons on record or directly inferable from source:

1. Maintainer statement: required hardware features missing (Ekstrand 2016, above).
2. No corporate demand: Intel never shipped Vulkan for anything older than Skylake on Windows
   (section 4), so there was no conformance target and no product reason.
3. Maintenance cost: Intel spent 2022-2024 *removing* old generations from the active drivers
   (hasvk split, elk split) rather than adding older ones.
4. The feature gap is large (section 1.5).

### 1.4 Status of crocus / i965 / elk / hasvk in late 2026

Verified from the checked-out tree (27.0.0-devel, 2026-11-22):

- `src/gallium/drivers/crocus`, `src/intel/vulkan_hasvk`, `src/intel/compiler/elk` are all present
  and are selectable build options (`mesa:meson.options:88, 195`).
- They are still receiving fixes and even small features:
  - 26.0: "VK_KHR_robustness2 on hasvk"; "meson: crocus and intel_hasvk now require clc";
    crocus scissor/null-surface fixes (`mesa:docs/relnotes/26.0.0.rst:59, 3348, 4316, 4319`).
  - 26.1: "hasvk: Advertise VK_KHR_maintenance6", "crocus: Support virtio-gpu native context",
    "crocus: clean up surface management", "intel/elk, hasvk: Drop indirect_ubos_use_sampler
    option and DP code" (`mesa:docs/relnotes/26.1.0.rst:1038, 2436, 3255, 4804`).
  - 26.0.6: "crocus: Fix shader precompilation on Gen6 and higher"
    (`mesa:docs/relnotes/26.0.6.rst:101`).
- i965 classic: gone from main; `amber` branch only (`mesa:docs/amber.rst`).
- Deprecation plans: none found in the tree's docs. One 2024 mesa-dev message is reported to say
  "the next major cut will be when we go Vulkan-only and leave Zink and a bunch of legacy drivers
  in a GL branch" [snippet; attachment URL
  https://lists.freedesktop.org/archives/mesa-dev/attachments/20240620/7442370a/attachment.htm,
  not retrievable]. That is an opinion, not a decision, but it is the realistic risk: crocus could
  move to a legacy branch at some point. A project that vendors a pinned Mesa is insulated.
- Downstream: FreeBSD ports removed the hasvk ("haswell") Vulkan driver from their build because
  "Haswell doesn't work" there [snippet: reviews.freebsd.org R11:8df779db3590]. Packaging only.

### 1.5 What crocus says the GM45 can do (the feature gap, from source)

All from `mesa:src/gallium/drivers/crocus/crocus_screen.c` unless noted; `ver < 6` covers
Gen4/4.5/5, `verx10 >= 45` distinguishes G4X from original 965.

| Capability on Gen4.5 | Value | Line |
|---|---|---|
| Shader stages | vertex + fragment only (no GS, tess, compute) | 147-150, 203-204 |
| GLSL feature level | 140 (GL exposed is lower, see 5.1) | 356-357 |
| Constant buffers per stage | 1 | 169 |
| SSBOs / shader images | 0 | 185-190 |
| Texture samplers per stage | 16 | 181-183 |
| MSAA | none (`sample_count > 1` rejected below Gen6) | `crocus_formats.c:432-443` |
| Max 2D texture | 8192 | 346 |
| Max array layers | 512 | 351 |
| Transform feedback buffers | 0 | 350 |
| Viewports | 1 | 368 |
| Varyings | 16 | 402 |
| Dual-source blending | yes on G4X (1 RT) | 344 |
| Framebuffer fetch | yes on G4X | 342 |
| Independent blend func, draw parameters, texture shadow LOD | no (Gen6+) | 336-340 |
| Integers in shaders | yes | 180 |
| User clip planes | G4X: cap value 1, which means "MAX_CLIP_PLANES" (8), not one plane (`mesa:docs/gallium/screen.rst:613-614`: "0 denotes none, 1 denotes MAX_CLIP_PLANES. > 1 overrides MAX"); original 965: 6 [corrected in verification pass] | 359 |
| Timer queries | Gen5+ only | 301 |
| Instancing (`vs_instanceid`, instance divisor) | yes, all generations [added in verification pass] | 255-256 |
| Render targets | 8 (`ELK_MAX_DRAW_BUFFERS`) [added in verification pass] | 345 |

**Driver limit versus hardware limit [added in verification pass].** The table lists what crocus
advertises. Several "no" rows are Mesa implementation gaps, not hardware gaps. Evidence from the
G45 PRM copies in `reference/intel-prm-g45/` (text extracted with `pdftotext`) and from genxml:

- **GS stage exists and is programmable.** G45 PRM Vol 2 (3D/Media), chapter 5 "Geometry Shader
  (GS) Stage": the GS unit "is used to convert objects within incoming primitives into new
  primitives through use of a spawned GENX thread". `GS_STATE` with a kernel start pointer is in
  `mesa:src/intel/genxml/gen45.xml:59`. Mesa uses this stage on Gen4/5 only for fixed-function
  primitive decomposition (`elk_compile_ff_gs.c`); `elk_compile_gs` has only a Gen7+ visitor
  and a Gen6 visitor (`mesa:src/intel/compiler/elk/elk_vec4_gs_visitor.cpp:913-918`), and crocus
  enables the GS stage only for `ver >= 6` (`crocus_screen.c:147-156`).
- **Render-target arrays (layered rendering) exist.** G45 PRM Vol 2 section 2.6.1 "Vertex URB
  Entry (VUE) Formats", Table 2-2 "VUE Vertex Header" (section starts at page 41 per the
  volume's table of contents): D1 bits 10:0
  "Render Target Array Index ... used to index into a specific element of an 'array' Render
  Target", read back by the GS unit "for all exiting vertices" (and, per chapter 5.1, also when
  the GS stage is disabled) and range-checked against `MinimumArrayElement`/`Depth` of
  `SURFACE_STATE`. Those fields are in `gen45.xml:142-143`. D2 is "Viewport Index ... one of a
  possible 16 sets of viewport (VP) state parameters". elk does not write either field below
  Gen6: the `ver < 6` branch of `vec4_visitor::emit_psiz_and_flags` writes only point size and
  clip flags (`mesa:src/intel/compiler/elk/elk_vec4_visitor.cpp:820-878`), the Layer/Viewport
  writes are in the Gen6+ branch (lines 890-903).
- **Stream output exists via the GS kernel.** G45 PRM Vol 2 section 5.5.2 "Stream Output":
  "Hardware support for the Stream Output is limited to a special 'Streamed Vertex Buffer Write'
  DataPort message"; Vol 4 section 5.10.7.
- **Buffer read/write from shader threads exists.** G45 PRM Vol 4 section 5.10.5 "DWord Scattered
  Read/Write": SURFTYPE_BUFFER only; "Reads to areas outside of the surface return 0. Writes to
  areas outside of the surface are dropped". That is the raw material for storage-buffer access
  and for `robustBufferAccess`. Whether it is usable from VS and PS threads at acceptable cost,
  and with what render-cache restrictions: UNVERIFIED, needs PRM study and hardware.
- **MSAA is absent in hardware.** G45 PRM Vol 4, `SURFACE_STATE`: "Number of Multisamples.
  Reserved : MBZ"; no multisample state in `gen45.xml`/`gen50.xml` (`3DSTATE_MULTISAMPLE` first
  appears in `gen60.xml:634`).
- **Compute**: crocus exposes compute only on Gen7+ (`crocus_screen.c:203-204`). The G45 PRM
  Vol 2 has a chapter 10 "Media and General Purpose Pipeline" (`MEDIA_OBJECT`, section 10.7.2;
  "generic mode root thread", Table 10-39), which is the only conceivable GPU path for compute.
  Not studied in this pass: UNVERIFIED as a design.

None of the PRM-documented features above has ever been exercised by Mesa on Gen4/5, so their
real-hardware behaviour is UNVERIFIED. They change the design space: multiview by
instancing + VS-written Render Target Array Index, and GPU-side storage buffers, are candidates
rather than impossibilities.

Against Vulkan (requirements read from the registry XML bundled in Mesa, and from the spec's
required-limits table where marked):

- Vulkan 1.0 mandatory feature: `robustBufferAccess`
  (`mesa:src/vulkan/registry/vk.xml:20389`, in the `VK_VERSION_1_0` "Feature requirements" block).
- Vulkan 1.1 mandatory feature: `multiview` (`vk.xml:20747`, `VK_VERSION_1_1` block).
- Vulkan 1.0 baseline also requires compute shaders/pipelines, storage buffers and storage
  images, 4x MSAA in `framebufferColorSampleCounts`, at least 4 color attachments, and at least
  one of BC / ETC2 / ASTC-LDR texture compression families (UNVERIFIED in this pass: quoted from
  knowledge of the Vulkan spec "Required Limits"/"Feature Requirements" sections; must be
  re-checked against the spec text in the feature-matrix document).
  **[Verification pass]** Checked against the Vulkan-Docs sources (KhronosGroup/Vulkan-Docs
  `main`, fetched 2026-11-22):
  - compute: `chapters/devsandqueues.adoc`, "If an implementation exposes any queue family that
    supports graphics operations, at least one queue family of at least one physical device
    exposed by the implementation must support both graphics and compute operations";
    required limit `maxComputeWorkGroupInvocations` >= 128. CONFIRMED.
  - `chapters/limits.adoc`, "Required Limits" table (core values): `framebufferColorSampleCounts`,
    `framebufferDepthSampleCounts`, `framebufferStencilSampleCounts` and
    `sampledImageColorSampleCounts` must include `VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT`;
    `maxColorAttachments` >= 4; `maxPerStageDescriptorStorageBuffers` >= 4;
    `maxPerStageDescriptorStorageImages` >= 4; `maxPerStageDescriptorSamplers` >= 16;
    `maxImageDimension2D` >= 4096; `maxImageArrayLayers` >= 256; `maxFramebufferLayers` >= 256;
    for 1.1 `maxMultiviewViewCount` >= 6 and `maxMultiviewInstanceIndex` >= 2^27-1. CONFIRMED.
  - **Additional gap not listed above:** `maxPerStageDescriptorUniformBuffers` >= 12, against
    crocus's 1 constant buffer per stage on Gen4/5 (`crocus_screen.c:169`; a crocus cap, not
    necessarily a hardware limit).
  - compressed-texture family: the sentence was NOT found in `features.adoc`, `formats.adoc`
    or `limits.adoc`, and the registry has no such `<require>`. It is enforced by the CTS:
    `external/vulkancts/modules/vulkan/api/vktApiFeatureInfo.cpp` (VK-GL-CTS `main`) fails with
    "No compressed format sets supported" when none of BC / ETC2 / ASTC-LDR (or ASTC 3D) is
    advertised. So: a conformance requirement, spec wording UNVERIFIED.
  - The 1.1 block of the registry also makes `storageBuffer16BitAccess` and
    `shaderDrawParameters` conditionally required (`vk.xml:20749-20754`); they stay optional
    when the related feature/extension is not exposed.
- The hardware has none of: compute, storage buffers, MSAA, BC6H/BC7 (the last per general
  knowledge of Gen4 sampler formats, UNVERIFIED), and it has no geometry shader or layered
  rendering to help with multiview.
  **[Corrected in verification pass]** This sentence conflates driver and hardware. Accurate
  version: *crocus/elk* expose none of these on Gen4.5. At the hardware level, MSAA is absent
  (PRM) and BC6H/BC7 are absent (`mesa:src/intel/isl/isl_format.c:300-303`, Gen7+; BC1-BC5 are
  supported on all generations, lines 273-294, so `textureCompressionBC` would need software
  BC6H/BC7 decode). But the hardware *does* have a GS stage and render-target arrays, and
  data-port buffer writes; see "Driver limit versus hardware limit" above.

That gap is what Ekstrand's one-liner compresses. It is larger than the gap any shipping
conformant driver has closed (compare v3dv in section 2.1).

---

## 2. Vulkan drivers for weak / pre-Vulkan-era GPUs

### 2.1 v3dv (Broadcom VideoCore VI/VII, Raspberry Pi 4/5) - "conformant by subtraction"

- Mesa's V3D stack has a conformant GLES 3.1 driver and the V3DV Vulkan driver
  (`mesa:docs/drivers/v3d.rst:4-9`). v3dv advertises API 1.3
  (`mesa:src/broadcom/vulkan/v3dv_device.c:86`) and reports conformance version 1.4.6.2
  (`v3dv_device.c:1237-1242`).
- The hardware is GLES 3.1-class, i.e. it already had compute, MSAA, UBOs/SSBOs, MRT - far above
  GM45. Even so the feature table is conservative (`v3dv_device.c:329-401`):
  - `fullDrawIndexUint32`, `depthClamp`: only on V3D 7.1 (Pi 5), false on V3D 4.2 (Pi 4);
  - `multiDrawIndirect = false`;
  - `textureCompressionBC = false` (comment at 352: enabling requires supporting *all* BC formats);
    ETC2 and ASTC-LDR carry the "one compressed family" requirement;
  - `shaderInt64 = false`, `robustBufferAccess2 = false`, `extendedDynamicState2LogicOp = false`.
- Mandatory multiview is implemented by **always injecting a custom geometry shader**
  (`mesa:src/broadcom/vulkan/v3dv_pipeline.c:2268`: "We always inject a custom GS if we have
  multiview") and by forbidding user GS together with multiview (`v3dv_pipeline.c:2366`).
- In `docs/features.txt`, v3dv is in the "Vulkan 1.0 -- all DONE" list but not the "Vulkan 1.1 --
  all DONE" list (`mesa:docs/features.txt:443-445`); e.g. it is absent from
  `VK_KHR_shader_draw_parameters` (`features.txt:467`). A driver can be 1.1+ conformant while
  leaving optional 1.1 features off.

Lesson: conformance is achieved by turning off everything optional, and by implementing the few
mandatory extras with whatever programmable stage exists. GM45 has no GS, so the v3dv multiview
trick does not transfer; hasvk's fallback does (section 2.10).
**[Corrected in verification pass]** GM45 has a GS *stage* (G45 PRM Vol 2 chapter 5); what is
missing is a Mesa compiler backend for user geometry shaders on Gen4/5 (elk's GS backend is
Gen6+). The v3dv trick is therefore "not available without new compiler work", not "impossible".
Also note v3dv keeps `geometryShader = true`, `robustBufferAccess2 = false`
(`v3dv_device.c:480`) and `extendedDynamicState2LogicOp = false` (line 520) are outside the
329-401 range cited above.

### 2.2 VC4 (VideoCore IV, Raspberry Pi 0-3): officially nothing

- Mesa's vc4 is "a nearly conformant GLES2 driver" exposing GL 2.1 with caveats; e.g. the
  hardware has no 32-bit index buffers, so the driver shadow-copies indices truncated to 16 bits,
  which is wrong above 65535 (`mesa:docs/drivers/vc4.rst`, "GLES2 support" / "OpenGL support").
  This is the same hardware class as GM45 in API terms (GL 2.1 / GLES 2.0).
- There is no Vulkan driver for VC4 in Mesa (`src/broadcom/vulkan` is V3D-only). The Raspberry Pi
  side stated there was no plan for an official VC4 Vulkan driver [snippet: Tom's Hardware /
  raspberrypi.com coverage]. No quotable Eric Anholt statement was found (UNVERIFIED that he
  called it incapable).

### 2.3 RPi-VK-Driver (Yours3lf / Martin Thomas) - "Vulkan-shaped, explicitly not Vulkan"

Source: project README [fetched: https://github.com/Yours3lf/rpi-vk-driver], plus CNX-Software and
Hackaday coverage [snippet / fetched: https://hackaday.com/2020/06/22/vulkan-for-the-pi-3].

- Self-description: implements "a subset of the Vulkan standard"; is not conformant and therefore
  "cannot be called a Vulkan driver, officially"; "tries to follow it as closely as the hardware
  allows".
- Supported: MSAA, performance counters, multithreaded command submission, and **shaders written
  in low-level QPU assembly**. GLSL shaders are not supported; the README does not mention a
  SPIR-V compiler. This is the decisive compromise: the driver sidesteps the entire shader
  compiler, so stock Vulkan applications (which ship SPIR-V) do not run; ported demos (a Quake 3
  port, reported >100 fps at 720p on a Pi 3B+ [snippet]) do.
- Built over about two years by one engineer in spare time [snippet]. 491 commits at fetch time;
  no evidence of activity after the initial 2020 release (activity date UNVERIFIED).
- Needed a patched Vulkan loader for its custom performance-counter extension and had to run
  from the console as DRM master [snippet: BUILD.md summary].

Lesson: a single developer can reach "renders Quake 3 through the Vulkan API" on GLES2-class
hardware, but the result was unusable by real Vulkan software because the shader path was
skipped. This project is in a much better position on exactly that point: Mesa's SPIR-V -> NIR ->
`elk` pipeline already emits Gen4 EU code (`elk` still carries Gen4/5-specific paths in about 20
files, e.g. `elk_compile_sf.c`, `elk_compile_ff_gs.c`, `elk_clip_*.c`, `elk_fs_generator.cpp`,
`elk_eu_emit.c`).

### 2.4 panvk on Mali Midgard - "started, then deliberately deleted"

- panvk was announced by Collabora in 2021 for Midgard and Bifrost [snippet: Collabora blog].
- On 2022-06-07 Alyssa Rosenzweig committed "panvk: Drop support for Midgard" (acked by Jason
  Ekstrand and Boris Brezillon) [fetched via mirror search:
  https://www.mail-archive.com/search?l=mesa-commit@lists.freedesktop.org&q=subject:%22panvk%3A+Drop+support+for+Midgard%22
  ; commit id c0d65398279db02f68b5acc23c3afbf1c34a5204 as given there]. Key phrases from the
  commit message: "Midgard + Vulkan is DOA"; Midgard is "only *barely* Vulkan 1.0 capable";
  "there are no known workloads"; "basic extensions like subgroup ops are architecturally
  impossible to implement"; for indirect draws "stalling and doing it on the CPU is a nonoption";
  the dead code was "getting in the way of forward progress for PanVK".
- Today panvk even gates Bifrost (v6, v7) and some newer architectures behind
  `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` (`mesa:src/panfrost/vulkan/panvk_physical_device.c:454-466`);
  only v10/v12/v13 load by default.

Lesson: Midgard is GLES 3.1-class with compute - considerably more capable than GM45 - and the
professional verdict was still "not worth it for an upstream, conformant, performant driver".
The rejected fallback (CPU stall for indirect draws) is precisely what a hobby GM45 driver would
have to embrace. The opt-in environment-variable gate is a pattern worth copying.

### 2.5 PowerVR (Imagination `pvr`)

- Supports Rogue (Series6) and newer only; conformant to Vulkan 1.2 on BXM-4-64 and BXS-4-64;
  everything else needs `PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1` (`mesa:docs/drivers/powervr.rst`).
- Explicit statement: "GPUs prior to Series6 do not have the hardware capabilities required to
  support Vulkan and therefore cannot be supported by this driver" (same file). SGX (Series5,
  GLES2-class, the GMA 500/"Poulsbo" family) is the direct analogue of GM45 in feature level, and
  nobody has attempted Vulkan on it.
- Structural note useful for this project: pvr compiles `pvr_arch_*.c` once per hardware
  architecture with macros (same doc, "Multi-Architecture support"), the same pattern as Intel's
  `genX` files.

### 2.6 Adreno (freedreno / Turnip)

- "Turnip is a Vulkan 1.3 driver for Adreno 6xx GPUs. ... There are no plans to port to a5xx or
  earlier GPUs." (`mesa:docs/drivers/freedreno.rst:14-19`).
- a2xx (GLES2-class, separate `ir2` compiler in `mesa:src/freedreno/ir2`) and a3xx/a4xx (GLES3)
  have GL drivers only. a5xx has GLES 3.1 with compute and still no Vulkan.

### 2.7 Nouveau / NVK and old NVIDIA

- NVK supports Kepler (GeForce 600/700) and later; conformant Vulkan 1.4 on supported GPUs
  (`mesa:docs/drivers/nvk.rst:9-17`). Nothing older (Tesla/NV50 = DX10-class, the GM45
  contemporary; Fermi = DX11) has any open Vulkan driver. NVIDIA's own proprietary Vulkan also
  starts at Kepler (UNVERIFIED in this pass).
- So the DX10-class NVIDIA parts, which are vastly more capable than GM45, never got Vulkan from
  either the vendor or the community.

### 2.8 lima (Mali Utgard) and etnaviv (Vivante)

- lima targets "OpenGL ES 2.0, as well as OpenGL 2.1 (desktop) to some extent"; full desktop GL
  is "not possible ... due to hardware limitations" (`mesa:docs/drivers/lima.rst`). No Vulkan
  driver exists (no vulkan directory under lima or panfrost for Utgard).
- etnaviv: no Vulkan directory in `mesa:src/etnaviv` (ci, common, drm, hw, hwdb, isa, layout).
  No community Vulkan effort found.

### 2.9 Vulkan layered on older APIs

- **GLOVE (Think Silicon) is the wrong direction**: it is OpenGL ES 2.0 *over* Vulkan (like Zink
  and ANGLE), not Vulkan over GL [snippet: Phoronix, Packt]. It gives nothing to this project.
- **No Vulkan-over-OpenGL or Vulkan-over-D3D9/D3D10/D3D11 implementation was found.** Searches for
  "Vulkan over OpenGL" / "reverse Zink" returned only the GL-over-Vulkan projects. The practical
  reason is that the older APIs cannot express Vulkan's memory model, explicit synchronisation,
  descriptor sets or SPIR-V without a full driver-like translation; all known Vulkan portability
  layers target *newer or equal* APIs (MoltenVK and Mesa's KosmicKrisp `kk` on Metal, Dozen on
  D3D12).
- **Dozen (`dzn`, Vulkan on D3D12)** is listed as Vulkan 1.0 "all DONE" but not 1.1
  (`mesa:docs/features.txt:443-445`). It refuses any adapter below D3D feature level 11_0, shader
  model 6.0 or root signature 1.1 (`mesa:src/microsoft/vulkan/dzn_device.c:405-449`). GM45 is a
  D3D10-class device under a WDDM 1.1 driver with no D3D12 at all, so Dozen is not applicable on
  either OS.
- A Vulkan-on-crocus layer inside Mesa ("Vulkan frontend over a Gallium driver") is essentially
  what lavapipe is (a Vulkan frontend over the llvmpipe Gallium driver:
  `mesa:src/gallium/frontends/lavapipe`). Whether that frontend can be pointed at a hardware
  Gallium driver such as crocus is an architectural question for the design document; it is the
  nearest thing to an existing "Vulkan over GL-class driver" path and deserves evaluation
  (UNVERIFIED that it is feasible - the frontend relies on llvmpipe-specific capabilities).

### 2.10 hasvk itself as prior art for "Vulkan on a relocation-era Intel GPU"

- hasvk on Gen7 is the closest existing code to what a Gen4.5 driver needs: batch-buffer
  building with relocations, `genX` multi-generation compilation (`gfx7_cmd_buffer.c`,
  `genX_*.c`), `blorp` for blits/clears, `isl` for surface layout, `elk` for shaders.
- Its multiview implementation without primitive replication uses **instanced rendering**:
  instance count is multiplied by the view count and the shader derives ViewIndex from
  `gl_InstanceId` (`mesa:src/intel/vulkan_hasvk/anv_nir_lower_multiview.c:28-38`). Routing each
  instance to a different layer still needs layered rendering, which Gen4 lacks, so the Gen4
  variant would be a per-view draw replay with rebinding of the render target (design item).
  **[Corrected in verification pass]** "Which Gen4 lacks" is not supported by the PRM: the
  G45 VUE vertex header carries a Render Target Array Index and `SURFACE_STATE` has
  `Minimum Array Element` / `Render Target View Extent` (section 1.5). hasvk's lowering writes
  `VARYING_SLOT_LAYER` from the vertex shader (`anv_nir_lower_multiview.c:234`); elk drops that
  write below Gen6 (`elk_vec4_visitor.cpp:820-878`). The hasvk scheme is thus a candidate for
  Gen4.5 if elk is extended to emit the header field; per-view draw replay remains the fallback.
  Behaviour on real GM45 hardware: UNVERIFIED.
- hasvk advertises Vulkan 1.2 or 1.3 depending on softpin
  (`mesa:src/intel/vulkan_hasvk/anv_device.c:975-976`), while flagging Gen7 as alpha. It
  demonstrates that Mesa's common Vulkan runtime (`src/vulkan/runtime`: emulated timeline
  semaphores, emulated secondary command buffers - `vk_device.h:64, 129, 254-269`) already
  provides much of the 1.1/1.2 API surface in software, independent of the GPU.

### 2.11 Summary table

| Project | Hardware class | Outcome | Main compromise |
|---|---|---|---|
| v3dv | GLES 3.1 (VC6/7) | Conformant 1.3+ | Optional features off; multiview via injected GS; no BC |
| RPi-VK-Driver | GLES 2.0 (VC4) | Non-conformant subset | No shader compiler (assembly only) |
| panvk / Midgard | GLES 3.1 | Deleted 2022 | "DOA": compiler gaps, CPU stalls unacceptable |
| panvk / Bifrost | GLES 3.2 | Opt-in "broken driver" env var | Not well tested |
| pvr | Rogue+ only | Conformant 1.2 on two cores | Pre-Series6 declared impossible |
| Turnip | a6xx+ only | Conformant | a5xx and older: "no plans" |
| NVK | Kepler+ only | Conformant 1.4 | Tesla/Fermi: nothing |
| hasvk Gen7 | DX11 (IVB/HSW) | Permanently "incomplete", conformance 0.0.0.0 | Missing features reported honestly |
| lima, etnaviv, VC4 (Mesa) | GLES 2.0 | No Vulkan | - |
| Intel Gen4-6 | DX10 / DX10.1 | No attempt found | - |

---

## 3. Software Vulkan as baseline and fallback

### 3.1 Lavapipe (Mesa)

- Vulkan 1.4 in this tree (`mesa:src/gallium/frontends/lavapipe/lvp_device.c:76`,
  `LVP_API_VERSION VK_MAKE_VERSION(1, 4, ...)`); in every "all DONE" list for Vulkan 1.0-1.1
  (`mesa:docs/features.txt:443-445`).
- CPU requirements (llvmpipe, which does the rasterisation): "Support for SSE2 is strongly
  encouraged. Support for SSE3 and SSE4.1 will yield the most efficient code"; 64-bit mode
  recommended; LLVM 3.9+ (`mesa:docs/drivers/llvmpipe.rst`, "Requirements"). No AVX is required;
  AVX only widens vectors from 128 to 256 bits. CPU capability overrides exist
  (`GALLIUM_OVERRIDE_CPU_CAPS`, `LP_FORCE_SSE2`: `mesa:src/util/u_cpu_detect.c:680-698`).
  [Verification pass: vector width confirmed, `u_cpu_detect.c:750-765` defaults to 128 bits and
  `gallivm/lp_bld_init_common.c:74` caps at 256; `LP_FORCE_SSE2` is compiled only in
  `MESA_DEBUG` builds; lavapipe is 1.4 only when built with LLVM >= 10, else 1.3,
  `lvp_device.c:75-79`.]
- Penryn (SSE4.1, no AVX) therefore sits on the best-supported non-AVX path with 128-bit
  vectors. A FreeBSD forum thread shows a ThinkPad X200 running "llvmpipe (LLVM 19.1.7, 128
  bits)" as its renderer [snippet:
  https://forums.freebsd.org/threads/kde-plasma-with-wayland-on-thinkpad-x200-graphics-processor-llvmpipe.101496/].
- Expected performance: no lavapipe benchmark on Core 2 hardware was found. The only numbers are
  old llvmpipe anecdotes (e.g. a 1.4 GHz Core 2 Duo ULV at about 24 fps in OpenArena vs about
  60 fps on its GPU, undated forum post [snippet: Phoronix forum "llvmpipe rocks"]). Expect
  single-digit to low-double-digit fps for anything beyond trivial scenes at 1280x800 on a
  2-core 1.86 GHz L9400. **Needs measurement on the laptop.**
- Lubuntu 22.04 ships Mesa 22.x/23.x with lavapipe packaged (`mesa-vulkan-drivers`), so a
  working `vulkaninfo`/`vkcube` baseline should be obtainable before any driver work
  (package content on the target: UNVERIFIED until the laptop is reachable).

### 3.2 SwiftShader (Google)

- "A high-performance CPU-based implementation of the Vulkan 1.3 graphics API"; uses the
  Reactor JIT with Subzero / an LLVM subset [fetched:
  https://swiftshader.googlesource.com/SwiftShader/+show/HEAD/README.md]. The README states no
  minimum instruction set and no Windows version.
- Commit titles indicate runtime SSE4.1 detection (optional, "Detect SSE4.1 support for Subzero")
  and that Chrome's baseline is SSE3 [snippet]. Whether a current build runs on Penryn and on
  Windows 7: UNVERIFIED; plausible for older builds (Chrome supported Windows 7 until early 2023,
  UNVERIFIED).
- Relevance: the realistic Windows 7 fallback (section 4), and an independent second software
  implementation for cross-checking rendering results.

### 3.3 Hybrid ideas (CPU + GPU)

No existing project was found that combines a hardware rasteriser with a software Vulkan
implementation in one ICD. Related precedents:

- Every weak-hardware driver above does *some* CPU work: vc4 rewrites index buffers on the CPU;
  Mesa's Vulkan runtime emulates timeline semaphores and secondary command buffers in software;
  texture-format emulation (decompress on upload) is a standard driver technique.
- panvk's maintainers explicitly rejected the "stall and do it on the CPU" approach for indirect
  draws as unacceptable for a production driver (section 2.4) - for a hobby driver on a machine
  that otherwise has no Vulkan at all, that trade is acceptable.
- Candidate split for GM45 (to be validated in the design document, all UNVERIFIED as designs):
  1. GPU: vertex + fragment pipelines, depth/stencil, blending, single-sample colour, sampling.
  2. CPU: compute pipelines (run through llvmpipe/lavapipe code or a NIR interpreter/JIT against
     buffers that are plain CPU memory - on a UMA chipset all GPU memory is system RAM, so there
     is no copy across a bus, only GTT mapping and cache-flush costs).
  3. CPU or multi-pass GPU: MSAA (e.g. supersample-and-resolve or a software resolve), storage
     buffer/image access from graphics stages, multiview by draw replay, wide lines/points.
  4. Whole-pipeline fallback to lavapipe when a pipeline uses something the GPU path cannot do.
- A two-device presentation is also possible without any new code: expose lavapipe and the new
  driver as separate physical devices and let the application choose. Useful as a debugging
  A/B harness.

---

## 4. Windows

### 4.1 Was there ever Vulkan for GMA 4500 on Windows?

No. Intel's first production Windows Vulkan driver (15.45.14.4590, early 2017) covered 6th-gen
Skylake on Windows 7/8.1/10 and 7th-gen Kaby Lake on Windows 10 only; Intel support staff stated
there were no plans for Haswell, i.e. "Skylake and beyond" [snippet: Intel community threads
https://community.intel.com/t5/Graphics/NEW-15-45-14-4590-Intel-Graphics-Driver-for-Windows-7-8-1-10/td-p/410765
and https://community.intel.com/t5/Graphics/Vulkan-support-for-HD4600-on-windows/m-p/398467;
PCWorld, PC Gamer coverage]. No search result mentions GMA 4500 and Vulkan together.

**[Verification pass]** The first URL was fetched and confirms: post dated 2017-02-10, "moving
from beta support to full official support for the Vulkan API on Windows"; 6th Gen on Windows
7/8.1/10 and 7th Gen on Windows 10, 64-bit. The second URL (m-p/398467) was fetched and contains
**no Intel staff statement**, only a user post of 2016-07-06 saying the driver exposes no Vulkan
on HD 4600. The "no plans for Haswell / Skylake and beyond" attribution to Intel staff is
therefore UNVERIFIED at that URL; a search summary attributes "Vulkan for Windows support is for
6th Generation and newer products" to staff in other threads (not fetched). The conclusion (no
Windows Vulkan below Skylake, none for GMA 4500) is unaffected.

The GM45 Windows 7 driver line is 15.17.x (WDDM 1.1), last production release 15.17.19.2869,
release notes dated 2012-10-18 [snippet: Intel release notes mirror on archive.org; Softpedia].
Its API level (Direct3D 10.0, OpenGL 2.1): UNVERIFIED in this pass, from general knowledge.

### 4.2 Feasibility of a Vulkan ICD on Windows 7 for this GPU

A Vulkan ICD on Windows is a user-mode DLL found by the Khronos loader through the registry; that
part is easy. The problem is reaching the hardware:

1. **Through Intel's closed kernel driver (igdkmd)**: a user-mode driver talks to the WDDM
   miniport through D3DKMT escape/render calls with a private, undocumented command-buffer and
   allocation protocol. Reusing it means reverse-engineering Intel's private UMD<->KMD interface
   for a 2012 driver. No documentation, no prior art found. Not feasible in reasonable effort.
2. **Layering on Direct3D 10 or OpenGL 2.1 from Intel's driver**: no Vulkan-on-D3D9/10/11 or
   Vulkan-on-GL layer exists to reuse (section 2.9); Dozen needs D3D12 feature level 11_0 +
   SM 6.0 (`mesa:src/microsoft/vulkan/dzn_device.c:447-449`), and Windows 7 has no general D3D12
   runtime (UNVERIFIED: Microsoft's D3D12-on-7 was a per-game redistributable). Writing such a
   layer is a bigger project than the Linux driver and inherits the Intel driver's GL 2.1 / D3D10
   limits and bugs, with no access to the features a native driver could emulate.
3. **Replacing the kernel driver** with a custom WDDM 1.1 miniport: requires a signed kernel
   driver on 64-bit Windows 7 (test-signing mode otherwise) and a complete display + memory
   manager implementation. Out of scope.
4. **Software ICD**: SwiftShader, or lavapipe built for Windows. Note that current Mesa builds
   with `-D_WIN32_WINNT=0x0A00` (Windows 10 API level) (`mesa:meson.build:1350`), so an unmodified
   current Mesa is unlikely to load on Windows 7; an older Mesa release or an older SwiftShader
   build would be needed (which versions still run on Windows 7: UNVERIFIED).

**Verdict:** hardware-accelerated Vulkan on Windows 7 for GMA 4500 should be declared a non-goal.
If Windows 7 must show a Vulkan device, ship a software ICD there. All hardware work should
target Linux, where i915 exposes a documented, open execbuffer interface and the entire
user-space stack is source-available.

---

## 5. Community efforts specific to GM45 / X200

### 5.1 GL version actually exposed

- A July 2021 mesa-dev report from a GM45 / GMA 4500MHD user running crocus shows a maximum
  compatibility profile of OpenGL 2.1, GLES 2.0 and GLSL 1.20 [snippet of
  https://lists.freedesktop.org/archives/mesa-dev/2021-July/225438.html; exact strings not
  retrievable].
- The source agrees in substance: crocus reports GLSL feature level 140 below Gen6
  (`crocus_screen.c:356-357`), but Mesa's feature table lists GL 3.0 as "crocus/gen6+"
  (`mesa:docs/features.txt:39`), because Gen4/5 lack MSAA (`crocus_formats.c:432-443`) and other
  GL 3.0 requirements. `GL_EXT_gpu_shader4` and `GL_ARB_blend_func_extended` were added for
  Gen4/Gen5 after the 2021 report ("GM45 in mesa master should now expose
  GL_EXT_gpu_shader4/GL_ARB_blend_func_extended" [snippet]; Phoronix "Older Intel Graphics With
  Crocus Enjoy EXT_gpu_shader4" [snippet]).
- GL 3.x overrides: `MESA_GL_VERSION_OVERRIDE` can make the driver *claim* 3.x, but nothing found
  documents it producing a working GL 3.x on GM45; the missing pieces (MSAA, transform feedback,
  more than one UBO binding point, etc.) remain missing. Behaviour on the real laptop: needs
  hardware.
- **[Verification pass]** The 2021 message (225438) could not be retrieved in this pass either
  (HTTP 403), so the quoted strings stay [snippet]. The versions are however derivable from
  source: desktop GL 3.0 requires `MaxSamples >= 4` (or fake MSAA) and `EXT_transform_feedback`
  (`mesa:src/mesa/main/version.c:273-293`), GLES 3.0 also requires `EXT_transform_feedback`
  (lines 490-506), and a GL 2.1 context clamps the reported GLSL version to 1.20 (lines
  622-623). crocus on Gen4.5 has no MSAA and 0 stream-output buffers, so GL 2.1 / GLSL 1.20 /
  GLES 2.0 follows. Actual strings on the target laptop: still needs hardware.

Implication: the hardware's shader core is somewhat better than "GL 2.1" suggests - native
integer support, GLSL 1.30-style features, dual-source blending, framebuffer fetch on G4X. What
caps the GL version is the fixed-function surroundings (no MSAA, no layered rendering, no
streamout). That is good news for SPIR-V vertex/fragment shader translation and bad news for
everything around it.

### 5.2 crocus on GM45: bug history

- Mesa issue #5093 "Crocus on GM45: texture corruption, bad memory reads and GPU Hangs" (2021,
  reported on FreeBSD 13 / Mesa 21.3-devel): every texture read corrupted. Cause was the special
  texture tiling/swizzling path of Gen4/Gen4.5; diagnosed and fixed by Dave Airlie
  [fetched thread summary via mirror:
  https://www.mail-archive.com/search?l=mesa-dev@lists.freedesktop.org&q=subject:%22Crocus+causes+image+corruption%22
  ; issue page itself blocked: https://gitlab.freedesktop.org/mesa/mesa/-/issues/5093].
  [Verification pass: the mirror thread (msg223969, msg223970, msg223979, July 2021) confirms
  the GM45 subject, issue numbers 5093 and 5134, and the wording "special texture swizzling done
  by Gen4/Gen4.5 Intel iGPUs ... diagnosed and solved by Dave Airlie". It does not mention
  tiling, and "FreeBSD 13 / Mesa 21.3-devel" is not stated there (only a freebsd-ports
  `mesa-devel` commit link): those two details are UNVERIFIED.]
- Mesa issue #5134 "Crocus on gen4.5: Non-stop GPU Hangs in multiple games" [snippet].
- Mesa issue #1886 "OpenGL performance regression with GMA4500MHD since mesa 19.2.0", filed from
  a ThinkPad X200 Tablet (i965 era) [snippet].
- Current tree: crocus still receives Gen4-relevant maintenance (section 1.4), so the GM45 path
  is alive, but its test coverage is whatever a handful of users report. A new driver will find
  hardware quirks that crocus only learned from bug reports; crocus's Gen4 code paths are the
  primary documentation of those quirks.

### 5.3 libreboot / coreboot community

- libreboot documents the X200/X200s/X200T as GM45 (Cantiga) + Penryn machines with native
  graphics initialisation; the X200s and Tablet have their own raminit caveats [snippet:
  https://www.libreboot.org/docs/hcl/x200.html]. Nothing in that community concerns 3D API
  support beyond "use Mesa"; no Vulkan discussion found.
- User-level consensus in forums is "older than Ivy Bridge means no Vulkan; use llvmpipe/lavapipe"
  [snippet: FreeBSD forum thread above].
- Firmware matters to this project in one way only: stolen-memory/GTT size and VBT handling
  differ between vendor BIOS and coreboot/libreboot, which affects available graphics memory.
  Which firmware the target X200s runs: unknown (needs hardware).

---

## Lessons for this project (ranked)

1. **Reuse Mesa's Intel legacy stack; do not start from zero.** `elk` already compiles NIR to
   Gen4 EU code, `isl`/`genxml`/`blorp` already describe Gen4 state, crocus already encodes the
   Gen4.5 quirks, hasvk already shows the Vulkan front half on a relocation-based Intel GPU, and
   `src/vulkan/runtime` supplies most of the 1.1 API surface. RPi-VK-Driver shows what happens
   without a compiler: a driver no real application can use.
2. **Pin and vendor a specific Mesa.** The legacy Intel pieces are in main today (verified), with
   no removal plan found, but upstream has been shedding old generations since 2021 and a
   "legacy branch" idea is on record. The project must not depend on main keeping them.
3. **Plan for non-conformance and say so in the driver.** Follow hasvk Gen7 (conformance version
   0.0.0.0, load-time warning) and panvk/pvr (refuse to load without an explicit
   `..._I_WANT_A_BROKEN_VULKAN_DRIVER=1`-style opt-in). Advertise API 1.1 only once the mandatory
   1.0/1.1 features (robustBufferAccess, multiview, compute, 4x MSAA, storage buffers) exist in
   some form, hardware or emulated.
4. **Adopt the v3dv approach to features: everything optional is off.** No geometry/tessellation
   shaders, no multiDrawIndirect, no shaderInt64/Float64, no BC unless all BC formats can be
   handled, no depthClamp unless the hardware does it, etc. The mandatory set is the entire
   budget.
5. **Design the CPU fallback first, not last.** The hardware cannot do compute, MSAA, storage
   buffers/images or layered rendering. [Corrected in verification pass: confirmed for MSAA and
   compute only. Layered rendering and data-port buffer read/write are documented in the G45 PRM
   but unimplemented in Mesa for Gen4/5; see section 1.5. Decide per feature between "new
   elk/driver work on the GPU" and "CPU fallback" instead of assuming fallback.]
   Professionals rejected CPU stalls (panvk/Midgard); this
   project has to accept them. Lavapipe/llvmpipe is the obvious source of fallback code, and UMA
   memory makes sharing buffers with the CPU cheap. Decide early between "hybrid ICD", "lavapipe
   frontend over a hardware backend" and "per-pipeline fallback to lavapipe".
6. **Get lavapipe running on the X200s before writing driver code**, and record `vulkaninfo`,
   `vkcube` and CTS-subset results and frame rates. It is the correctness oracle, the
   performance floor the hardware path must beat to be worth having, and the answer to "does the
   Vulkan loader/WSI stack work at all on this machine".
7. **Multiview needs a Gen4-specific answer.** v3dv's injected GS and hasvk's
   instancing-plus-layer both rely on hardware GM45 lacks; per-view draw replay is the remaining
   option. [Corrected in verification pass: both rely on features that *Mesa's Gen4 backend*
   lacks, not the hardware. The PRM documents a GS stage and a VS-writable Render Target Array
   Index on G45. Instancing-plus-layer is a candidate once elk writes the Gen4 VUE header field;
   draw replay is the fallback. Hardware behaviour UNVERIFIED.]
8. **Use crocus on the same machine as the hardware oracle.** Any state the Vulkan driver emits
   can be compared with what crocus emits for the equivalent GL draw (Mesa has batch decoding in
   `src/intel/decoder` and `INTEL_DEBUG` facilities). The 2021 GM45 crocus bugs (tiling/swizzle,
   hangs) show the kind of problem to expect.
9. **Drop hardware Vulkan on Windows 7 from scope.** No prior art, closed kernel driver, no
   layering target. Offer a software ICD at most.
10. **Calibrate expectations from precedent.** One engineer needed about two years of spare time
    for a compiler-less VC4 subset; Igalia needed a funded team for conformant v3dv on far more
    capable hardware. A realistic first milestone is "vkcube and a few simple SPIR-V
    vertex/fragment applications rendered by the GPU, everything else through fallback",
    not CTS conformance.

---

## Open questions / needs hardware

1. Exact `glxinfo`/`eglinfo` output of crocus on the target X200s with its installed Mesa (GL
   core/compat/GLES versions, extension list), and the behaviour of
   `MESA_GL_VERSION_OVERRIDE=3.0/3.3`.
2. Lavapipe on the L9400: does the Lubuntu 22.04 package load, what does `vulkaninfo` report,
   `vkcube` frame rate at 1280x800, CPU load, LLVM JIT compile times.
3. Which firmware the laptop runs (Lenovo BIOS vs coreboot/libreboot) and the resulting
   stolen-memory / GTT aperture size.
4. Whether any Gen4/5/6 Vulkan work exists on gitlab.freedesktop.org (MRs, issues, personal
   forks). GitLab and pipermail were unreachable from this machine (HTTP 403 / bot wall); a manual
   browser search for "gen6 vulkan", "snb vulkan", "ilk vulkan", "g4x vulkan" is needed.
5. Ekstrand's unstated list of missing Gen6 features - reconstruct it properly from the PRMs and
   the Vulkan spec's required features/limits/formats tables (feature-matrix document). The
   required-limits claims in section 1.5 marked UNVERIFIED must be checked against spec text.
6. Can the lavapipe frontend (`src/gallium/frontends/lavapipe`) drive a non-llvmpipe Gallium
   driver at all, or is it bound to llvmpipe internals? Determines whether "Vulkan over crocus"
   is a shortcut or a dead end.
7. Does `elk` in the pinned tree still produce correct Gen4.5 code for SPIR-V-derived NIR
   (as opposed to GLSL-derived NIR)? hasvk only ever exercised it for Gen7+. Needs compile tests
   offline, then hardware.
8. SwiftShader and lavapipe versions that still run on Windows 7 SP1 and on SSE4.1-only CPUs;
   minimum instruction-set requirement of current SwiftShader.
9. Mesa-level deprecation intent for crocus/hasvk/elk: ask on the Mesa issue tracker or IRC
   rather than infer.
10. Details of RPi-VK-Driver's internal compromises (which Vulkan entry points are stubs, how
    MSAA and descriptor sets were mapped) - requires reading its source, not done in this pass.
11. Windows 7 GM45 driver API levels (D3D10.0, OpenGL 2.1) and final driver version to be
    confirmed from Intel's release notes PDF.
12. [Added in verification pass] Do the PRM-documented but Mesa-unused Gen4.5 features work on
    the real GM45: VS-written Render Target Array Index with array render targets, the Viewport
    Index, a user-programmed GS kernel, Streamed Vertex Buffer Write, and DWord Scattered
    Read/Write to BUFFER surfaces from VS/PS threads? Each one removes a CPU fallback if it
    works. Needs PRM study (G45 Vol 2 ch. 2.6.1 and 5, Vol 4 ch. 5.10) and hardware tests.
13. [Added in verification pass] Exact Vulkan spec wording (if any) for the "at least one of
    BC / ETC2 / ASTC-LDR" rule; only the CTS check was located.
14. [Added in verification pass] Source for Intel's statement that Haswell would not get
    Windows Vulkan (the cited community thread does not contain it).

---

## Sources

### Mesa source tree (`third_party/mesa`, 27.0.0-devel, HEAD bb986060e010, 2026-11-22)

- `VERSION`
- `meson.options` (lines 88, 195), `meson.build` (line 1350)
- `include/pci_ids/crocus_pci_ids.h`
- `src/gallium/drivers/crocus/crocus_screen.c`, `crocus_formats.c`
- `src/gallium/drivers/iris/iris_bufmgr.c`, `iris/meson.build`
- `src/intel/vulkan_hasvk/anv_device.c`, `anv_nir_lower_multiview.c`, directory listing
- `src/intel/vulkan/anv_physical_device.c`
- `src/intel/compiler/` (directory listing: `brw`, `elk`, `jay`), `src/intel/compiler/elk/*`
- `src/broadcom/vulkan/v3dv_device.c`, `v3dv_pipeline.c`, `v3dv_cmd_buffer.c`
- `src/panfrost/vulkan/panvk_physical_device.c`
- `src/microsoft/vulkan/dzn_device.c`
- `src/gallium/frontends/lavapipe/lvp_device.c`
- `src/util/u_cpu_detect.c`
- `src/vulkan/registry/vk.xml`, `src/vulkan/runtime/vk_device.h`, `vk_command_buffer.h`
- `src/etnaviv/`, `src/freedreno/`, `src/gallium/drivers/lima/` (directory listings)
- `docs/features.txt`, `docs/amber.rst`
- `docs/drivers/llvmpipe.rst`, `powervr.rst`, `v3d.rst`, `vc4.rst`, `nvk.rst`, `freedreno.rst`,
  `lima.rst`
- `docs/relnotes/26.0.0.rst`, `26.0.6.rst`, `26.1.0.rst`

### Web pages fetched and read

- https://www.mail-archive.com/mesa-dev@lists.freedesktop.org/msg107310.html (Ekstrand, 2016-02-23)
- https://www.mail-archive.com/search?l=mesa-dev@lists.freedesktop.org&q=subject:%22No+support+for+Intel+Sandybridge%22
- https://www.mail-archive.com/search?l=mesa-commit@lists.freedesktop.org&q=subject:%22panvk%3A+Drop+support+for+Midgard%22
- https://www.mail-archive.com/search?l=mesa-dev@lists.freedesktop.org&q=subject:%22Crocus+causes+image+corruption%22
- https://github.com/Yours3lf/rpi-vk-driver (README)
- https://hackaday.com/2020/06/22/vulkan-for-the-pi-3
- https://swiftshader.googlesource.com/SwiftShader/+show/HEAD/README.md

### Web pages seen only as search-result summaries (not retrieved; medium/low confidence)

- https://lists.freedesktop.org/archives/mesa-dev/2016-February/108392.html , 108393.html, 108395.html (403)
- https://lists.fedoraproject.org/archives/list/devel@lists.fedoraproject.org/message/IGJVPGYWRA4SEJKHIV3SLPOMI65HKBF2/ (bot wall)
- https://lists.freedesktop.org/archives/mesa-commit/2021-October/125112.html
- https://lists.freedesktop.org/archives/mesa-commit/2022-June/135018.html , 135175.html
- https://lists.freedesktop.org/archives/mesa-dev/2021-July/225438.html (and 225443-225454)
- https://lists.freedesktop.org/archives/mesa-dev/attachments/20240620/7442370a/attachment.htm
- https://gitlab.freedesktop.org/mesa/mesa/-/issues/5093 (bot wall), /issues/5134, /issues/1886, /issues/8249, /issues/6008
- https://bugs.archlinux.org/task/76724 , https://bugs.archlinux.org/task/79802 , https://bugs.gentoo.org/888057
- https://reviews-dev.freebsd.org/R11:8df779db3590087452a722a2412eb3020f0f00fd
- https://Phoronix.com/news/Intel-Mesa-Splitting-Gen8 (403)
- https://www.phoronix.com/forums/forum/linux-graphics-x-org-drivers/intel-linux/1261936-intel-gallium3d-driver-merged-into-mesa-21-2-for-gen4-through-haswell-graphics
- https://www.phoronix.com/news/V3DV-Nears-Vulkan-1.1
- https://www.cnx-software.com/2020/06/23/raspberry-pi-videocore-iv-boards-get-an-unofficial-vulkan-driver-good-enough-to-play-quake-3/
- https://github.com/Yours3lf/rpi-vk-driver/blob/master/BUILD.md
- https://www.tomshardware.com/news/raspberry-pi-vulkan-graphics-driver-release
- https://www.collabora.com/news-and-blog/news-and-events/panvk-an-open-source-vulkan-driver-for-arm-mali-midgard-and-bifrost-gpus.html
- https://www.phoronix.com/news/Think-Silicon-GLOVE-0.4 , https://hub.packtpub.com/think-silicon-open-sources-glove-an-opengl-es-over-vulkan-middleware
- https://community.intel.com/t5/Graphics/NEW-15-45-14-4590-Intel-Graphics-Driver-for-Windows-7-8-1-10/td-p/410765
- https://community.intel.com/t5/Graphics/Vulkan-support-for-HD4600-on-windows/m-p/398467
- https://www.pcworld.com/article/420112/intel-adds-vulkan-10-support-to-windows-pc-chips-for-gaming.html
- https://archive.org/download/downloadcenter.intel.com/downloadmirror.intel.com_Sept20th2019.tar/downloadmirror.intel.com%2F22163%2Feng%2FReleaseNotes_GFX.pdf
- https://forums.freebsd.org/threads/kde-plasma-with-wayland-on-thinkpad-x200-graphics-processor-llvmpipe.101496/
- https://www.libreboot.org/docs/hcl/x200.html
- https://www.phoronix.com/forums/forum/linux-graphics-x-org-drivers/opengl-vulkan-mesa-gallium3d/21238-llvmpipe-rocks?p=269471
- https://wiki.gentoo.org/wiki/Intel , https://github.com/lutris/docs/blob/master/InstallingDrivers.md
- https://www.gamingonlinux.com/2016/07/mesa-12-released-vulkan-for-intel-opengl-43-and-more-for-open-source-graphics-users/page=1/

---

## Verification log (independent pass)

Adversarial re-check of 2026-11-22. Method: every `mesa:` citation was re-opened in
`third_party/mesa` (HEAD `bb986060e010`, VERSION `27.0.0-devel`, confirmed); cited URLs were
re-fetched where reachable; hardware claims were checked against the PRM PDFs in
`reference/intel-prm-g45/` (text extracted with `pdftotext -layout`); kernel claims against Linux
v6.8 sources from raw.githubusercontent.com; Vulkan claims against `vk.xml` in the Mesa tree and
the KhronosGroup/Vulkan-Docs and VK-GL-CTS `main` sources. In-place corrections in the body are
tagged "[verification pass]" / "[Corrected in verification pass]".

### Corrections made (load-bearing)

1. **Driver limits were presented as hardware limits.** The statements "the hardware has no
   geometry shader or layered rendering", "layered rendering, which Gen4 lacks", "the hardware
   cannot do ... storage buffers/images or layered rendering" and "rely on hardware GM45 lacks"
   are REFUTED as hardware claims. G45 PRM Vol 2 section 2.6.1 (VUE vertex header: Render Target
   Array Index, Viewport Index), chapter 5 (GS stage with spawned threads), section 5.5.2 (stream
   output), Vol 4 section 5.10.5 (DWord Scattered Read/Write on BUFFER surfaces with
   out-of-bounds semantics); `gen45.xml:59, 142-143`. They are true only of crocus/elk. Fixed in
   Bottom line 4, sections 1.5, 2.1, 2.10 and Lessons 5 and 7; open question 12 added.
   Confirmed absent in hardware: MSAA (Vol 4 `SURFACE_STATE` "Number of Multisamples. Reserved :
   MBZ"), BC6H/BC7 (`isl_format.c:300-303`).
2. **"Gen4 has no softpin"** is imprecise: the kernel reports softpin on all generations; the
   real constraint is no PPGTT on Gen4 (v6.8 `i915_getparam.c:142`, `i915_pci.c:200, 281, 329,
   424`). Fixed in section 1.1.
3. **Clip-plane row** misread the Gallium cap: value 1 means MAX_CLIP_PLANES (8)
   (`docs/gallium/screen.rst:613-614`). Fixed in the section 1.5 table.
4. **Intel staff statement on Haswell** is not at the cited URL (fetched: user post only).
   Downgraded to UNVERIFIED in section 4.1.
5. **Line number**: the hasvk probe call is at `anv_device.c:1603`, not 1602. Fixed.
6. **Section 5.2**: "tiling" and "FreeBSD 13 / Mesa 21.3-devel" are not in the fetched mirror
   thread; marked UNVERIFIED.

### Upgraded from UNVERIFIED to confirmed

- Vulkan baseline: compute queue requirement, 4x MSAA sample counts, 4 colour attachments,
  4 storage buffers and 4 storage images per stage (Vulkan-Docs `devsandqueues.adoc`,
  `limits.adoc` "Required Limits"). New gap recorded: 12 uniform buffers per stage required.
- "At least one of BC / ETC2 / ASTC-LDR": located only as a CTS check
  (`vktApiFeatureInfo.cpp`, "No compressed format sets supported"); spec wording still
  UNVERIFIED.
- Release history: elk fork 24.1, crocus 21.2, hasvk split 22.3 (in-tree release notes).
- GL 2.1 / GLSL 1.20 / GLES 2.0 on Gen4.5 follows from `src/mesa/main/version.c:273-293,
  490-506, 622-623` plus the crocus caps.

### Confirmed as written

- Probe ranges: crocus 4..8 (`crocus_screen.c:561`), iris 8+ (`iris_bufmgr.c:2720`), hasvk 7..8
  (`anv_device.c:1603`), anv 9+ (`anv_physical_device.c:3068`). No other
  `intel_get_device_info_from_fd` caller in a driver.
- 0x2a42 only in `crocus_pci_ids.h:8` (plus the override-name table
  `src/intel/dev/intel_device_info.c:53`).
- hasvk alpha flag, warnings and conformance 0.0.0.0 (`anv_device.c:1608-1622, 748-758`);
  Gen7 feature reductions (lines 174-175, 366-367, 385-388, 987, 1091-1092); API 1.2/1.3
  selection (975-976; a drirc option can also force 1.3).
- meson options (`meson.options:88, 195`), `_WIN32_WINNT=0x0A00` (`meson.build:1350`), all
  quoted 26.0.0 / 26.0.6 / 26.1.0 release-note lines, `docs/amber.rst:4-24`,
  `docs/features.txt:39, 443, 445, 467`. crocus/hasvk entries also exist in `26.3.0.rst`
  (lines 4786, 6065).
- Every row of the crocus capability table except the clip-plane row.
- `vk.xml:20389` (robustBufferAccess, VK_VERSION_1_0) and `:20747` (multiview, VK_VERSION_1_1).
- v3dv feature values, conformance 1.4.6.2, "We always inject a custom GS if we have multiview"
  (`v3dv_pipeline.c:2268`), no-GS-with-multiview comment (2366, 2387).
- panvk gate for arch 6, 7, 11, 14 (`panvk_physical_device.c:454-466`); dzn refusal
  (`dzn_device.c:405-449`); powervr.rst line 68; freedreno.rst 14-19; nvk.rst 9-17; vc4.rst;
  lima.rst; lavapipe 1.4 (`lvp_device.c:76`, LLVM >= 10); llvmpipe.rst requirements.
- Ekstrand quote: re-fetched from mail-archive msg107310, dated 2016-02-23, verbatim, no
  feature list.
- panvk Midgard commit c0d65398279d: re-fetched; all quoted phrases present ("DOA", "barely",
  "no known workloads", "subgroup ops", "stalling and doing it on the CPU is a nonoption",
  "forward progress"), Acked-by Ekstrand and Brezillon.
- RPi-VK-Driver README: re-fetched; subset / not conformant / assembly shaders / no GLSL /
  SPIR-V not mentioned / 491 commits. "Stock Vulkan applications cannot run" is an inference
  from that, not a README statement.
- Intel 15.45.14.4590 post: re-fetched; 2017-02-10, Skylake on Windows 7/8.1/10, Kaby Lake on
  Windows 10.

### Still unverifiable in this pass

- Absence of any Gen4/5/6 Vulkan fork or MR: two further web searches found nothing, but
  gitlab.freedesktop.org remains unsearchable (bot wall). One search summary mentions a 2016
  commit "Mesa (vulkan): genxml: Add GEN6 genxml" described as "Not used yet"
  (https://lists.freedesktop.org/archives/mesa-commit/2016-April/063175.html, not fetched), i.e.
  Gen6 was at most contemplated. Negative result stays medium confidence.
- The 2021 GM45 GL-version report (pipermail 225438, HTTP 403) and all other [snippet] items
  not listed above (Fedora message, Phoronix, FreeBSD ports, Arch/Gentoo bugs, GLOVE, Windows
  15.17 driver details, SwiftShader CPU baseline, RPi-VK-Driver effort/time figures).
- Real-hardware behaviour of every PRM-documented feature that Mesa does not use on Gen4/5.
