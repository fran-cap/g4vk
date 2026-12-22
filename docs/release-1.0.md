# Release 1.0.0 checklist

State on 2026-11-26 (app-audit; host work only, nothing here ran on the
X200s). Sources: `driver/STATUS.md`, `driver/ci/g4vk-gm45-fails.txt` (925
entries), the M6 sweep results (`artifacts/m6/sweep/`, git-ignored), the
CTS 1.4.7.1 sources, and two host runs described below. Application choice
and recipe: `docs/release-apps.md`.

Criteria: (1) every gap closed, (2) a real application runs on the driver.

## 1. Baseline audit: what the 925 expected failures are

Every entry was matched by name to one cause (`classified 925 of 925`);
the cause was then checked against the CTS source of the test, not only
against the classification recorded at M6.

| # | Cause | Entries | STATUS item | Checked how | What closes it |
|---|---|---|---|---|---|
| A | Linear filtering on cube maps with non-power-of-two faces, at face edges: `texture.filtering.cube.combinations.*` (225, all on 63x63) and `.sizes.{7x7,63x63}.*` (10) | 235 | 13 (worded wider than the evidence, see 1.1) | CTS source: `combinations` uses size 63, `formats` size 64; sweep results | W1: closed, verified on the X200s (hw-int11): 235 Pass, removed |
| B | `textureGather` on cube maps, refused | 98 | 10 | STATUS, result text `VK_ERROR_FEATURE_NOT_PRESENT` | W1: closed (hw-int11), removed |
| C | Integer `textureLod`/`textureGrad` of a cube in the VS, refused | 4 | 11 | same | W1: closed (hw-int11), removed |
| D | Cube shadow compare, linear mipmap linear, no per-texel compare | 12 | 9 | STATUS | W1: closed (hw-int11), removed |
| E | Cube view with base level > 0, linear filter | 2 | 3 | STATUS | W1: closed (hw-int11, filtered in the shader from texels read by direction), removed |
| F | `texture.mipmap.cubemap.max_level.linear_nearest` | 1 | 13 (recorded as "a cube seam") | hw-int11: 34 of 16384 pixels wrong at face edges on the native layout, Pass with `nocubelayout`; the view has fewer levels than the image (CTS `updateTextureViewMipLevels`) | closed in hw-int11: such views are filtered in the shader like base-level views (STATUS 3), removed |
| G | NPOT 2D texture, REPEAT, linear minification with mipmaps: `texture.explicit_lod.2d.sizes.{3x7,31x55,57x35}.*_repeat` | 10 | none (Textures table "NPOT + REPEAT") | hw-int11: the failing samples have coordinates inside [0, 1); the hardware bilinear filter across the REPEAT wrap edge of an NPOT level > 0 is off | gap-tex2 (`lower_npot_wrap`: the footprint near the wrap edge of an NPOT axis filtered in the shader with `ld` and the integer wrap, 1D/2D/3D and arrays), with the weights rounded to the reported 4-bit sub-texel and mipmap precision (hw-int14 correction): closed, verified on the X200s (hw-int14): the 10 pass, removed |
| H | FS or VS writes to storage buffers/images in tests that do not require `fragmentStoresAndAtomics` / `vertexPipelineStoresAndAtomics`; refused at pipeline creation | 350 | none (item 14 says the features are optional) | CTS source of all eight test families (1.2) | test-suite issue: waiver plus a CTS report by the owner. A driver route exists only for buffers (OWord block writes), not for images |
| I | `vkCmdWriteTimestamp` in the multiview occlusion-query tests that are not the timestamp variants | 96 | none (item 4: timestamps optional) | CTS source `vktMultiViewRenderTests.cpp:3217-3317` against `:4711-4715` | driver work W2 (timestamps), or test-suite issue |
| J | Multiview 4x multisample tests expect half coverage on a pixel diagonal | 32 | none | CTS source `vktMultiViewRenderTests.cpp:1461-1477` | test-suite issue (1.3); not closable with a 2x2 ordered grid |
| K | `glsl.derivate.*.texture.msaa4.*`: derivatives of a NEAREST texture lookup under the 4x emulation are 0 | 66 | none | CTS source `vktShaderRenderDerivateTests.cpp:1340-1486`; the 6 passing cases of the group are the ones whose reference is 0 | driver work W3, or a ruling that the result is within the spec's latitude |
| L | FS computing depth into depth layer or level > 0, refused (hangs the GPU) | 1 | 16 | STATUS | driver work (isolate, else temporary single-layer depth surface) |
| M | IF/loop nesting deeper than the EU mask stacks, refused | 7 | 17 | STATUS | driver work (system routine or NIR flattening) |
| N | Shader compile time over the 120 s limit (6 `graphicsfuzz.spv-*`, 1 `cov-global-loop-counter-...-large-array-elements`) | 7 Timeout | none | STATUS only; a host profile was not obtained | W4: compile time fixed (15 s on the X200s); hw-int12: `cov-global` passes, removed; the six `spv-*` kernels (about 43000 instructions) hung the GPU when drawn and are refused by a kernel size bound (STATUS 22): 6 Fail. gap-bigkernel: cause proven, a `while` 40712 units back stored truncated to the 16-bit Jump Count; elk patch 0009 routes long jumps through an add to IP, the bound is replaced by a check of every jump; closed, verified on the X200s (hw-int15): the 6 pass (31-45 s each, no hang), removed |
| O | Per-face uncompressed views of a block-compressed cube sampled in the FS, refused (`image.sample_texture.*two_samplers_cubemap`) | 2 | none (nearest: 7) | CTS source `vktImageSampleCompressedTextureTests.cpp:313-398`; host (gap-tex2): the views are one face each, refused because the faces of the X-tiled compressed cube start off the 4x2 X/Y Offset grid of their tile | gap-tex2: closed (such images take the linear layout), verified on the X200s (hw-int14): both pass, removed |
| P | `api.driver_properties.conformance_version` | 1 | none | | permanent until a conformance submission; waiver |
| Q | `api.get_device_proc_addr.non_enabled` | 1 | none | host run: Pass on g4vk (shim) and on lavapipe with the 1.4.363 loader built by `-Action vulkan-tools` | environment: run the CTS with `X200_BUNDLED_LOADER=1` (hardware check), then drop the entry |

Totals: closed by one driver work item W1: 351 (A-E); test-suite issues
with source evidence: 382 (H, J); either: 96 (I); other driver work: 83
(K, L, M, N, O); needs investigation: 11 (F, G); environment or permanent:
2.

Items 7 and 12 of the STATUS list have no baseline entry at all: see
section 2.

### 1.1 Groups the listed gaps do not explain

**A: the "cube seam" failures are a non-power-of-two failure.** Every
failing `texture.filtering.cube` case uses 63x63 or 7x7 faces with a LINEAR
min or mag filter; the same filters on 8, 64 and 128 texel faces pass
(`sizes.{8x8,64x64,128x128}.*`; the group has 146 passing cases), `formats.*`
(64x64, linear across edges) passes for every format, and
`no_edges_visible.linear` (63x63, interior only) passes. So inter-face
filtering with `TEXCOORDMODE_CUBE` works on power-of-two faces and fails on
others; it is not a general seam artefact. The PRM (G45 Vol. 4, 4.2.4.6
and the SURFACE_STATE notes) states no power-of-two rule for cubes.
Probably the sampler derives the adjoining face's texel address with a
power-of-two assumption. Route (W1): sample cubes whose faces are not a
power of two through the existing cube-as-2D-array path with the texels at
face edges fetched in the shader. A probe on hardware (one face pattern, 63
against 64) confirms it in minutes.

**G: NPOT + REPEAT + linear mipmapped minification (2D).** Same flavour
(non-power-of-two sizes, wrap at the texture edge, about 0.8 % of the
pixels), no PRM reference. Not reproducible on the host (the simulator
does not model the sampler). To investigate with the same probe; a shader
`fract()` on the coordinate for such textures is the candidate lowering.

**K: derivatives under the 4x emulation.** The test draws a full-screen
quad with a NEAREST texture of the framebuffer's size and checks
`dFdx(texture(...))` against the texel gradient. In the emulation the two
physical pixels the EU differences are samples of one logical pixel, read
the same texel, and give 0; doubling does not help. Smooth functions are
right, pixel-constant ones are not. Route (W3): for a multisampled FS that
does not run under sample shading, evaluate derivative operands at the
logical pixel and its neighbour (re-evaluation with shifted inputs), or
rule that it stays.

**N: compile time.** STATUS records elk register allocation on fully
unrolled fragment shaders (about 21k instructions). No STATUS item, no
owner. Route (W4): bound loop unrolling for these shaders in the driver's
NIR options. The host profile (gdb stack samples of
`spv-stable-maze-O-dead-code`) failed on a mistake in the run script and
was not repeated.

**I, J, H** are explained by the CTS sources (1.2, 1.3) but had no STATUS
item number.

### 1.2 H: the store tests, by source

| Family | Entries | Store without a feature check |
|---|---|---|
| `image.texel_view_compatible.graphic.*.texture_read` (integer views; other formats skip on "Storage view format not supported") | 176 | FS `imageStore`, `vktImageCompressionTranscodingSupport.cpp:3427-3436`; `checkSupport` `:3523` |
| `binding_model.descriptorset_random.*frag*` | 124 | checks `vertexPipelineStoresAndAtomics` only, `vktBindingDescriptorSetRandomTests.cpp:373` |
| `pipeline.monolithic.bind_point.*write_write` | 18 | FS SSBO store, `vktPipelineBindPointTests.cpp:189-240` |
| `image.depth_stencil_descriptor.*` | 16 | FS `imageStore`, `vktImageDepthStencilDescriptorTests.cpp:457,575` |
| `renderpasses.*.suballocation.{attachment_sparse_filling.input_attachment_1, low_resolution_z.fragment_shader.{atomics,image_store}, low_resolution_z.fuzz.15}` | 7 | `vktRenderPassUnusedAttachmentSparseFillingTests.cpp:340,351`; `vktRenderPassLowResolutionZTests.cpp:1615,1785-1805` |
| `pipeline.monolithic.multisample.mixed_count.*` (4), `multisample_shader_builtin.write_sample_mask.*` (2), `push_constant.graphics_pipeline.overwrite` (1) | 7 | `vktPipelineMultisampleTests.cpp:5688`; `vktPipelineMultisampleShaderBuiltInTests.cpp:1687,1762`; `vktPipelinePushConstantTests.cpp:3007,3030` |
| `glsl.crash_test.divbyzero_vert`, `glsl.logical_copy.initialized_struct` (amber) | 2 | SSBO written and checked with `EXPECT`, no `DEVICE_FEATURE` line |

Without the feature a shader's storage variables must be `NonWritable`, so
these tests are invalid on a device that reports the feature as false.
Three `mixed_count` entries and `write_sample_mask.4_samples` are in the
half of `pipeline.*` that has not run since M5b part 2.

### 1.3 I and J

I: the query tests create two TIMESTAMP pools and call `vkCmdWriteTimestamp`
around every draw whatever the test type; only the `*_and_timestamps`
types check `timestampValidBits` (and are skipped here). g4vk refuses the
command, the command buffer fails. G4X has the PIPE_CONTROL post-sync
timestamp write and the kernel exposes the render ring's TIMESTAMP register
from Gen4, so W2 (timestamp queries, `timestampValidBits` non-zero) closes
all 96 without a waiver and brings the skipped `*_and_timestamps` cases
into the run.

J: the reference gives the pixels on a triangle's diagonal exactly half of
the colour (`multisampledColor = color * 0.5`, threshold 0.01). With the
standard 4x pattern two samples lie on each side of a pixel diagonal. On
the ordered 2x2 grid two samples lie on the diagonal itself and the fill
rule puts both on the same side: coverage 1/4 or 3/4. `standardSampleLocations`
is reported false, which the test does not consult.

## 2. Gaps hidden behind NotSupported or behind missing tests

Method: 517120 of the 3215124 vk-main cases (every eighth case that did
not execute in the M6 sweep, plus the first case of every group five levels
deep) ran on g4vk under the no-op shim; 514517 were NotSupported with 660
distinct reasons (`toolchain/audit/notsupported.py`; results in
`artifacts/app-audit/ns/`, git-ignored). Each reason was read against the
Vulkan 1.1 required features, formats and limits. A skip happens before
anything is drawn, so the shim gives the reasons the GM45 gives.

Result: no skip reason traces back to a feature, format or limit that
Vulkan 1.1 requires. The reasons are extensions and optional features
(1.2+ functionality, geometry and tessellation, stores in VS/FS, sparse,
YCbCr, subgroup operations beyond BASIC, 8/16/64-bit types), optional
formats, sample counts other than 1 and 4, and limits above the required
minimum (`maxPerStageResources` 48 is the required
min(128, sum of the per-stage limits)). `api.info.format_properties.*`
(225 cases, the CTS's mandatory-format table) passes in the sweep.

What the CTS does not show:

| # | Gap | Why no test reports it |
|---|---|---|
| 1 | Vertex binding stride 2048 is claimed and refused at draw time (STATUS item 12) | no vk-main case draws with the maximum stride (`vktPipelineBindVertexBuffers2Tests.cpp:1008` passes it as an ignored value) |
| 2 | Cube views of part of a cube-layout image, and multi-layer or multi-level non-cube views of one (item 7) | no baseline entry; whether a case in the unexecuted half of `pipeline.*` reaches it is unknown. gap-tex2: closed (2D-array shadow copy refreshed at draw time; a partial cube view of a six-layer image is invalid usage), verified with `perfvfy views` on the host and on the X200s (hw-int14: 0 checks failed) |
| 3 | Half of `pipeline.*` (about 585000 cases, 1/2 fraction) has never run on the X200s, apart from `pipeline.*.sampler.*` | sweep time; of the 2602 such cases this sample executed, the shim cannot judge the result. hw-release: closed, the half ran on the X200s (586738 cases; only W-H3 cases and the four M5b part 2 entries fail) |
| 4 | More than 16 (sampler, texture class) pairs in a stage are refused at pipeline creation, while 16 samplers per stage are claimed and each may be used with cube, 1D and other lookups | no CTS case shares a sampler across classes at the limit |
| 5 | A draw whose VS, FS and clip constants exceed 32 CURBE units, or whose VUE does not fit the URB, is refused (`genX_draw_emit.c` `compute_layouts`) | never reached by the CTS; the bound against the claimed limits (128 bytes of push constants per stage, 64 output components, 8 clip distances) is not written down |
| 6 | Uncompressed views of block-compressed images with several levels or layers, of 3D images, or as input attachments are refused in VS/FS (`KHR_maintenance2`, core in 1.1) | only the two cases of row O reach it; the multi-layer cases skip on `blockTexelViewCompatibleMultipleLayers`. gap-tex2: row O was a single-face view (closed, see row O); several levels or layers are invalid usage in Vulkan 1.1 (a non-compressed view of a BLOCK_TEXEL_VIEW_COMPATIBLE image must have levelCount and layerCount 1; maintenance6 relaxes the layer count), so nothing Vulkan 1.1 requires stays refused |
| 7 | `dualSrcBlend` with several attachments is claimed and untested: `pipeline.*.blend.dual_source.multi_attachments.*` skips because it asks for HOST_CACHED memory | CTS assumption; not a requirement |
| 8 | 4x multisampling is claimed with `standardSampleLocations` false; the cases that would measure coverage and positions skip on that property | emulation property; row J is the visible part |

Not audited: the refusals for linear-tiling cube and 3D images against what
the format queries report for linear tiling, and "too many dynamic buffers
in one set" against the claimed dynamic-descriptor limits.

gap-rest round (host-verified only; STATUS "gap-rest round"):

- 4: unchanged, route documented (internal sampler of `texelFetch` /
  `textureSize` not needed by the PRM; more than 16 states need the header
  Sampler State Pointer, an elk patch). Lifted in gap-rest2 (host-verified
  only): up to 96 entries per stage (with the fetch classes of the cube
  work: 81 at most), entries from 16 on through the header pointer (elk
  patch 0005).
- 5: the CURBE bound is at most 19 of 32 units within the claimed limits
  (unreachable). The VUE bound was reachable (16 varyings, clip distances
  and the edge flag: 6 URB units against a maximum of 5). Raising the
  maximum to the PRM's 32 showed on the X200s (hw-int9) that elk's CLIP
  kernel for such VUEs needs more than 128 GRFs, already at 5 units with
  15 outputs and 8 clip distances; the maximum is 5 again and those draws
  are refused (STATUS open item 20). Closed in gap-rest2 (host-verified
  only): FS discard of the clip distances and a view-volume-only CLIP
  kernel (patch 0008) when the kernel would exceed 128 GRFs; the limit is
  32 again; 16 outputs, 8 clip distances and the edge flag take 118 GRFs.
- 6: Vulkan 1.1 allows block-texel views of one level and layer only;
  input attachments of such views are accepted now; 3D views stay refused
  (every graphics CTS case that makes one is in waiver W-H1). gap-rest2:
  the format query no longer offers a 3D compressed image with the
  block-texel-view flag, so the refusal is unreachable (the 88 W-H1
  baseline entries become NotSupported).
- 7: `maxFragmentDualSrcAttachments` is 1, so several attachments with
  dual-source blending are invalid usage. HOST_CACHED is optional.
- Not audited items: both unreachable in valid usage (linear images are
  2D, one level, one layer in the format queries; 8 + 4 dynamic buffers
  per pipeline layout against 16 per set).

## 3. Gaps and owners

| Item | Closes | Kind | Owner |
|---|---|---|---|
| W1: cube lookups with texel fetches across face edges in the shader (NPOT faces, gather, integer LOD in the VS, per-texel shadow compare; then base level) | rows A-E, 351 entries; STATUS 3, 9, 10, 11, 13 | driver | gap-tex: done, verified on the X200s (hw-int11): the 351 entries pass and are removed, together with row F |
| W2: timestamp queries | row I, 96 entries | driver (optional feature) | gap-rest: done, verified on the X200s (hw-int9): the 96 entries pass and are removed; `pipeline.monolithic.timestamp.*` 222 Pass |
| W3: derivatives under the 4x emulation, or a ruling | row K, 66 | driver / ruling | gap-rest: done (logical-pixel derivatives), verified on the X200s (hw-int9): the 66 entries pass and are removed; Quake3e 4x unchanged |
| W4: compile-time bound | row N, 7 | driver | gap-rest2: compile time fixed. Cause: elk's Gen4 FS spill refused (spill MRFs counted as used), so register allocation never ended; patch 0004 (spilling next to varying pull loads), patch 0006 and `spilling_rate` 8 (batched spilling, no allocation attempts the register pressure rules out). On the X200s (hw-int12): about 15 s per test; spilling works (`cov-global` passes, removed); the six `spv-*` kernels of about 43000 instructions hung the GPU when drawn (Gen4 16-bit jump counts, likely) and are refused: 6 Fail, STATUS 22 open. gap-bigkernel: the jump overflow proven from the code (a `while` of -40712 units truncated), fixed by elk patch 0009 (long jumps through an add to IP) with a driver check of every jump; g4sim: the 13 fragment shaders of the six cases match lavapipe; verified on the X200s (hw-int15): the six pass, removed, STATUS 22 closed |
| STATUS 16 (computed depth into layer/level > 0) | row L | driver | gap-misc: done (layer-0 temporary), verified on the X200s (hw-int10): `low_resolution_z.fuzz.4` passes and is removed; `depthlayer` fallback 14/14 without a hang; the direct form hangs exactly with a colour attachment bound (9 of 14 cases) |
| STATUS 17 (mask-stack depth) | row M, 7 | driver | gap-misc: done (control-flow flattening), verified on the X200s (hw-int10): the 7 entries pass and are removed |
| STATUS 7 and row O (cube-layout views, block-texel cube faces) | 2 entries plus hidden gap 2, 6 | driver | gap-tex2: done (2D-array shadow copy of native cubes; linear layout for block-texel-compatible compressed images off the offset grid), verified on the X200s (hw-int14): row O's 2 entries pass and are removed, `perfvfy views` 0 failed |
| STATUS 12 (stride 2048) | hidden gap 1 | driver, or a ruling | gap-misc: done (CPU repack), verified on the X200s (hw-int10, `perfvfy vbstride` with `checkrepack`: 0 mismatches, 0 wrong pixels) |
| Hidden gaps 4 and 5 | none visible | driver: lift, or document the bound and prove it unreachable | gap-rest: 4 documented, 5 CURBE part proved unreachable; the VUE part: open item 20 (hw-int9), closed in gap-rest2 (FS discard plus elk patch 0008), verified on the X200s (hw-int12: `geom vue5/vue6/vue6line` draw, no hang, pictures as lavapipe). gap-rest2: 4 lifted (up to 96 SAMPLER_STATE entries per stage, elk patch 0005), verified on the X200s (hw-int12: `perfvfy samplers` 0 of 64 wrong in FS and VS) |
| Rows H, J | 382 | waiver with the source evidence above; CTS reports are the owner's to file | gap-rest: `driver/ci/g4vk-gm45-waivers.txt` (W-H1..W-H7, W-J); CTS reports owner |
| Rows P, Q | 2 | waiver | gap-rest: W-P, W-Q (Q confirmed on the X200s with the bundled loader, hw-int9) |
| Row Q | 1 | CTS run with the bundled loader | done (hw-int9): passes with `X200_BUNDLED_LOADER=1` |
| Rows F, G | 11 | probe on hardware | hw-int11: F closed (max-level views filtered in the shader), removed; G open. gap-tex2: G closed in the driver (wrap-edge `ld` filter, `lower_npot_wrap`); hw-int14: 8 of 10 still failed until the filter weights were rounded to the reported 4-bit precision (813f4d0), then all 10 pass, removed |
| `VK_KHR_timeline_semaphore` | mpv (secondary application) | driver: emulated timeline over the binary syncobj type | gap-rest2: enabled; the gap-rest crash was the no-op shim (waits that succeeded at once), fixed in the shim (patch 0007 syncobj model). Verified on the X200s (hw-int12): `synchronization.*timeline*` 1/4 69 Pass, `synchronization.*` 1/16 135 Pass, mpv plays (STATUS "Applications") |

## 4. Application plan

Primary Quake3e with OpenArena 0.8.8; secondary mpv (jammy packages) once
timeline semaphores exist; fallback vkQuake 1.13.1 with LibreQuake;
emulator option PPSSPP. On the host Quake3e loads a map, runs the game
code, renders 600 frames in the default and in the offscreen 4x/bloom/HDR
configuration and exits cleanly, with no driver message and no validator
finding over 3668 execbufs. Details and the candidate table:
`docs/release-apps.md`.

Criterion (2) met on 2026-11-26 (hw-app1, build g4vk-e4ad3d0fc82d):
Quake3e with OpenArena 0.8.8 ran on the X200s in the menu, on seven maps,
windowed and fullscreen up to 1440x900, and with `r_fbo 1`, 4x, bloom,
HDR and 16x anisotropy; pictures equivalent to crocus, no driver message,
no GPU hang. Timedemo against the same engine on crocus: +25 % at
640x480, +24 % at 1440x900 fullscreen, +33 % with FBO, bloom and HDR
(STATUS "Applications"). Second application, 2026-11-27 (hw-int12, build
g4vk-28f76f6dfd92): mpv 0.34.1 (jammy) with `--vo=gpu --gpu-api=vulkan`
plays a 720p H.264 clip on the X200s at its frame rate, 0 dropped frames,
picture as on crocus, no hang; window screenshots and `--interpolation`
do not work (no host-cached memory type, texel buffer size; both optional
features). The vkQuake fallback and PPSSPP are not built.

## 5. Remaining hardware sessions

1. Applications: Quake3e/OpenArena done 2026-11-26 (hw-app1: picture,
   error state, `dmesg`, timedemo against crocus, `r_fbo 1` with 4x,
   bloom, HDR). mpv done 2026-11-27 (hw-int12). Left: the
   Quake3e timedemo once more on the release build
   (`scripts/apps/q3-timedemo.sh`). Ran on g4vk-155a4a3a6f5d (hw-int13,
   main plus every round to the perf-small round), with the
   debugoptimized and the release-type library: 640x480 266 / 267 fps,
   1440x900 74.6 / 74.6 (crocus 201.3 / 55.9); to repeat only on the
   tagged build.
2. (done in hw-int11, 2026-11-27) NPOT probe for rows A and G and row F
   alone: A holds (63x63 passes on the 2D-array path, 64x64 natively and
   with `nocubelayout`); F closed; G open (STATUS Textures table).
3. (done in hw-int9) `api.get_device_proc_addr.non_enabled` with
   `X200_BUNDLED_LOADER=1`: Pass.
4. (done in hw-release, 2026-11-28; STATUS "The other half of
   `pipeline.*` (release build)") The other half of `pipeline.*`: 586738
   cases in 6727 s, Pass 28966, no hang; the four M5b part 2 entries still
   fail (kept, waived), 30 more `bind_point.graphics_compute.write_write.*`
   cases fail as W-H3 (added, baseline 296 -> 326), nothing else.
5. After each of W1-W4: the groups it reaches, then the full sweep that
   regenerates the baseline for the release.
6. (done in hw-int9, 2026-11-27; results in STATUS "gap-rest round")
   gap-rest round (W2, W3, URB, block-texel), well under an hour, with
   `BASELINE=` the current fails file; error state and `dmesg` after each:
   - `name=dEQP-VK\.multiview\..*queries.*`: the 96 `queries` /
     `non_precise_queries*` baseline entries expected to pass, the 32
     `multisample*.no_queries` (W-J) still failing. Hang risk: low
     (PIPE_CONTROL timestamp as crocus).
   - `name=dEQP-VK\.pipeline\.monolithic\.timestamp\..*`: 278 cases, none
     ran before; expected Pass apart from NotSupported. A failure here is
     new, not a regression.
   - `name=dEQP-VK\.glsl\.derivate\..*msaa4.*`: the 66 baseline entries
     expected to pass, the other msaa4 cases unchanged. Hang risk:
     low (txd lowered to explicit LOD where sample_d cannot take it).
   - `name=dEQP-VK\.glsl\.derivate\..*@1/4` and
     `name=dEQP-VK\.pipeline\.monolithic\.multisample\..*@1/8`: no new
     failures (the derivative lowering also runs for every 4x FS).
   - `name=dEQP-VK\.clipping\..*` and
     `name=dEQP-VK\.pipeline\.monolithic\.max_varyings\..*`: the VS/CLIP
     URB entry limit was raised from 5 to 32 units. Hang risk: medium if
     the PRM range is wrong for VUEs larger than 5 units; no known case
     produces one.
7. (done in hw-int10, 2026-11-27; results in STATUS "Gap closure
   (gap-misc)" and "UBO range push, second round") gap-misc (items 12,
   16, 17) and the second UBO push round: the 8 expected baseline entries
   pass and are removed; the direct form of item 16 hangs exactly with a
   colour attachment bound; one performance correction (CURBE reuse) and
   one open performance item (STATUS 21).
8. (done in hw-int11, 2026-11-27; results in STATUS "Cube maps as 2D
   arrays") gap-tex round: 351 of the 362 expected entries pass (rows A-E),
   row F closed by a fix in the same session (one more), row G (10) still
   failing; no GPU hang; the guard groups have no new failure.
9. (done in hw-int12, 2026-11-27; results in STATUS "gap-rest2 round",
   "Applications") gap-rest2 round: sampler entries above 15, block-texel
   3D (88 entries NotSupported, removed), timeline semaphores, open item
   20 and `cov-global` verified; mpv plays on g4vk. One correction: the
   six `graphicsfuzz.spv-*` kernels hung the GPU once and are refused by
   a kernel size bound (STATUS 22). Baseline 403 -> 314. The list as
   run:
   gap-rest2 round (W4, sampler pairs, block-texel 3D, timeline
   semaphores, open item 20; STATUS "gap-rest2 round"), with `BASELINE=`
   the current fails file; error state and `dmesg` after each:
   - `name=dEQP-VK\.graphicsfuzz\.(spv-access-chains|spv-copy-object|spv-dead-break-and-unroll|spv-stable-maze-O-dead-code|spv-stable-maze-O-memory-accesses|spv-stable-maze-flatten-copy-composite|cov-global-loop-counter-accumulate-integer-condition-large-array-elements)`:
     the 7 Timeout entries expected to finish (about 45 to 65 s each)
     and pass; then `name=dEQP-VK\.graphicsfuzz\..*` for regressions.
     Hang risk: low (spill and fill code, scratch as before).
   - `driver/tools/perfvfy samplers` (expected: 0 pixels wrong in the FS
     and the VS; 57 lookups, among them a native and an NPOT cube and
     depth 2D-array and cube compares through fetch-class entries above
     15), `name=dEQP-VK\.binding_model\..*@1/8`,
     `name=dEQP-VK\.pipeline\.monolithic\.sampler\..*@1/4`,
     `name=dEQP-VK\.texture\..*@1/8`: no new failures. Risk: a wrong
     SAMPLER_STATE for entries 16 and above (wrong pixels), no hang
     expected.
   - `name=dEQP-VK\.image\.texel_view_compatible\..*3d_image.*`: the 88
     baseline Fail entries (W-H1) become NotSupported.
   - `name=dEQP-VK\.synchronization2?\..*timeline.*@1/4` (about 13700
     cases; the external-semaphore, multi-queue and tessellation/geometry
     variants stay NotSupported, 74 run under the shim at this
     fraction, none ran before): expected Pass.
     Then mpv as in `toolchain/apps-shim.sh` (`--vo=gpu --gpu-api=vulkan`,
     a test picture, 120 frames) on the X200s. Hang risk: low; a failed
     wait would show as device lost or a timeout.
   - g4bench `geom 1000 vue5`, `vue6`, `vue6line` (rc 2 before, now
     expected rc 0, with the clipped left quarter visible as in the
     other geom pictures), then `name=dEQP-VK\.clipping\..*` and
     `name=dEQP-VK\.pipeline\.monolithic\.max_varyings\..*` (56 Pass and
     1 Pass as in hw-int9). Hang risk: medium: the view-volume-only CLIP
     kernel (patch 0008), a CLIP GRF Register Count of 7 (113 to 128
     GRFs) and 6-unit VUE entries have not run on hardware.
10. (done in hw-int13, 2026-11-27; results in STATUS "Small frames and
    clears") perf-small round on g4vk-155a4a3a6f5d: open item 21 closed
    (`draws 1000 pc` 1.295 ms against 1.274 under `noubopush`), the clear
    merge saves 0.38 ms per 800x600 frame with a depth attachment and
    lifts vkmark from 276 to 294 (ahead of crocus in every comparable
    scene but blur), Quake3e 266 / 74.6 fps; `xbltclear` correct and
    hang-free but slower, left off; the release build type is faster or
    equal everywhere and clean in the CTS guard (the shipped build type
    is the lead's decision). Small-frame gap to crocus split: mostly
    userspace CPU of the frame, not the GPU. Baseline unchanged (314).
11. (done in hw-int14, 2026-11-27; results in STATUS "Gap closure
    (gap-tex2)", "Hardware result (hw-int14)") gap-tex2 round: rows G
    and O closed, item 7 verified (`perfvfy views` 0 failed), sRGB decoded
    alike on `ld` and `sample`; one correction (row G: the filter weights
    rounded to the reported 4-bit precision, else 8 of 10 failed). No GPU
    hang. Baseline 314 -> 302 (296 waived + the 6 kernels of STATUS 22).
    The list as run:
    gap-tex2 round (rows G and O, item 7, sRGB `ld`; STATUS "Gap
    closure (gap-tex2)", "Hardware list (gap-tex2)"), with `BASELINE=`
    the current fails file; error state and `dmesg` after each:
    - `name=dEQP-VK\.texture\.explicit_lod\..*`: the 10 row G entries
      expected to pass, no new failure; then the `wrap_lod` regex of
      `toolchain/texemu.sh` with `G4VK_DEBUG=cubesoft`: the same Pass
      count as without it.
    - `name=dEQP-VK\.image\.sample_texture\..*`: the 2 row O entries
      expected to pass; `perfvfy views`: 0 checks failed;
      `name=dEQP-VK\.image\.texel_view_compatible\..*@1/8`,
      `name=dEQP-VK\.pipeline\.monolithic\.image_view\..*@1/4`: no new
      failure.
    - `name=dEQP-VK\.texture\.filtering\.cube\.formats\.a8b8g8r8_srgb\..*`
      with `G4VK_DEBUG=nocubelayout,cubesoft`: the same Pass count as by
      default.
    Hang risk: low throughout (`ld`, BLT copies, linear surfaces).
12. (done in hw-int14, 2026-11-27; STATUS "Release build type: broader
    CTS pass") the release-type library through `api` 1/8, `pipeline`
    1/32, `glsl` 1/8, `texture` 1/8, `renderpasses` 1/16,
    `binding_model` 1/8, `draw` 1/4, `spirv_assembly` 1/16,
    `synchronization` 1/16, `ubo` 1/4, `image` 1/16: no unexpected
    result, no hang; the one Warn is the same on the debugoptimized
    build. No hang fence depends on an assert. Switching the shipped
    build type remains the lead's change.
13. (done in hw-int15, 2026-11-27; results in STATUS "Long jumps
    (gap-bigkernel)", "Verification on the X200s (hw-int15)") the six
    `spv-*` cases pass (30.8 to 45.4 s each), no GPU hang;
    `graphicsfuzz.*` and `glsl.*@1/8` unchanged otherwise. Baseline
    302 -> 296, all of it waived. The release-type library of the same
    tree: the six pass in 26.2 to 38.5 s, vkmark 294, Quake3e 267.4 fps,
    `graphicsfuzz.*@1/4` clean. The list as run:
    gap-bigkernel (STATUS open item 22, "Long jumps (gap-bigkernel)"),
    about 15 minutes, `BASELINE=` a copy of the current fails file (the six
    `spv-*` entries are still in it, so a pass shows as
    UnexpectedImprovement). Hang risk: medium: the first kernels on the GPU
    that branch through an add to IP from inside an FS loop (the same add
    the CLIP and SF kernels run in single-program-flow mode). Fence: one
    case per process under the watchdog of `hw-group.sh`, the rcs0
    heartbeat at its default, error state and `dmesg | grep 'GPU HANG'`
    after each:
    - `name=dEQP-VK\.graphicsfuzz\.spv-copy-object` first (the case that
      hung in hw-int12), then `spv-access-chains`,
      `spv-dead-break-and-unroll`, `spv-stable-maze-flatten-copy-composite`
      (one `while` through the block each), then
      `spv-stable-maze-O-dead-code` and `spv-stable-maze-O-memory-accesses`
      (an `else` and a `while` through it): expected Pass, about 15 s of
      compile per shader, two or three shaders per case. A hang or a
      timeout on the first: stop and save the error state (what to check
      first: ACTHD and IPEHR against the hw-int12 hang; ACTHD inside the FS
      kernel BO means the shader still runs; a GPU HANG means the add to IP
      from inside the loop is not taken as on the SPF kernels).
    - Then `name=dEQP-VK\.graphicsfuzz\..*` and `name=dEQP-VK\.glsl\..*@1/8`:
      no change against hw-int12 expected beyond the six (no other kernel
      changes).
14. (done in hw-int16, 2026-11-28; results in STATUS "Frame floor
    (perf-frame)", "Verification on the X200s (hw-int16)") perf-frame
    round on g4vk-b7fcfef7dea3: the kernel heap holds (first contact,
    `toggle all`, the six `spv-*` kernels, `graphicsfuzz.*@1/4`: no hang, no
    wrong image); user CPU per small frame 0.052 -> 0.038 ms, kernel submit
    0.021 -> 0.015, 3 ioctls per frame; 0.022-0.033 ms less per frame in
    every case but the 1-/10-draw loop, which loses 0.005-0.007 ms at the
    default CPU idle policy (C3 exit latency; with the idle state fixed the
    default is fastest there too). vkmark and Quake3e unchanged. CTS guard
    clean in both submit modes (CTS runs DEFERRED, `wsi.xlib` and the
    applications IMMEDIATE), mpv plays (DEFERRED). All five changes stay
    default-on; baseline unchanged (296). Still behind crocus: `draws 10
    same` (0.042 ms, 0.012 with the idle state fixed), the bare clear
    (0.028), vkmark blur (91 / 95).

## 6. Release candidate checklist (hw-release, 2026-11-28)

State after the hw-release session: build g4vk-b7fcfef7dea3 (main 2cb3249
plus the release-build-type change), release build type shipped as
`current` on the X200s; STATUS "Release candidate: full sweep on the
release build (hw-release)". "Verified" means run on the X200s. Anything
not listed as verified is not verified.

Update hw-final (2026-11-28): the final tree (main 9465e1e, driver hash
g4vk-9b82019f6a01) was deployed as the release build and checked on the
X200s (items 3, 14 and 16; STATUS "Final tree check (hw-final)").

Update rel-fin (2026-11-28, host only): the build name now hashes only
the Mesa build input and is reproducible on any host
(`docs/toolchain.md`, "Build name"). The same tree is
g4vk-451024ca9ee2 under the new rule (9b82019f6a01 under the old); its
release build from the current branch is byte-identical to the deployed
library (sha256 b81aaf87da7e7d59...). Tool, documentation and baseline
commits no longer rename the build. Licence decisions: 7.2.

| # | Item | State | Evidence, and what is open |
|---|---|---|---|
| 1 | Criterion 1: every gap closed | done | Every row of section 1 closed in the driver and verified on the X200s, or waived with CTS source lines (rows H, J, P, Q: the 326 entries of `driver/ci/g4vk-gm45-waivers.txt`); hidden gaps 1-8 of section 2 closed or shown to be invalid usage; of STATUS "Vulkan 1.1 mandatory items still missing" only item 14 is open, an optional feature that is not claimed |
| 2 | Criterion 2: a real application | done, verified | Quake3e/OpenArena (hw-app1) and mpv (hw-int12); on the release build of this tree: Quake3e 640x480 267.5 fps, 60 timedemos in the soak, mpv 720p with 0 dropped frames, no driver message, no hang |
| 3 | Shipped build type = release | done (merged into main) | `run.ps1 -Action mesa-release`, artifact `...-g4vk-<hash>-release-core2.tar.zst`, `deploy-to-x200.ps1 -Release`; `current` on the X200s is the release build of the final tree, g4vk-9b82019f6a01 (`X200_BUILDTYPE=release`, hw-final); debugoptimized stays the development build and is kept installed (b7fcfef7dea3 and 9b82019f6a01) |
| 4 | Zero warnings in `vulkan_gen4`, both build types | done | release 68 objects, debugoptimized 66 objects, 0 warnings |
| 5 | Host gates on the release build | done (host) | `simtest --release` PASS 957, `shim-gate --release` PASS and per case equal to debugoptimized, `validate --release --tier quick` CLEAN |
| 6 | Hang fences in the release build | done | every refusal that replaces an assert-only protection is a runtime check whose message is in the release library (STATUS "Release build type: broader CTS pass (hw-int14)", re-checked in hw-release) |
| 7 | Full sweep on the release build | done, verified | 55 groups, `pipeline.*` at 1/2, 20082 s: Pass 171497, ExpectedFail 292 (of the 296), 0 Fail/Crash/Timeout, Warn 4, 0 unexpected, no flake, no hang, error state clear after every group |
| 8 | The other half of `pipeline.*` (section 5 item 4) | done, verified | 586738 cases, 6727 s: Pass 28966, ExpectedFail 4 (the M5b part 2 entries, still failing, waived), Fail 30 (`bind_point.graphics_compute.write_write.*`, W-H3, Fail 6/6 on both builds), no hang |
| 9 | Soak | done, verified | 24 minutes, Quake3e and vkmark alternating: memory flat after warm-up, fps of the last iteration equal to the first, no hang |
| 10 | Baseline regenerated for the release | done | `driver/ci/g4vk-gm45-fails.txt` = the release sweep's non-Pass results of both `pipeline.*` halves and every other group: 326 entries, every one waived in `driver/ci/g4vk-gm45-waivers.txt` (W-H1 to W-H7, W-J, W-P, W-Q; the four M5b part 2 entries are W-H6); no unwaived expected failure left |
| 11 | Capability change found by the sweep | recorded, not changed | 352 `image.texel_view_compatible.compute.*.3d_image` cases that passed before are NotSupported since gap-rest2 (optional format combination; STATUS hw-release section); refinement possible after 1.0 |
| 12 | Waived CTS issues reported upstream (rows H, J) | open (owner) | source evidence in sections 1.2 and 1.3 |
| 13 | Upstream candidates (`docs/research/08-upstream-bug-candidates.md`) | open (owner) | not required for the tag |
| 14 | User documentation and packaging (install and environment for users, known limitations, release notes) | prepared (rel-eng); install guide verified (hw-final) | `README.md`, `docs/install.md`, `CHANGELOG.md`; `docs/install.md` followed as written on the X200s into a scratch prefix and corrected (hw-final); open: packaging form and the gaps listed in `docs/install.md` (section 7.2) |
| 15 | Licence and privacy scan of the repository | done (rel-eng), owner decisions open | `docs/release-privacy-scan.md`, `LICENSE` (MIT, adopted 2026-11-28), `NOTICE.md`; section 7.2 |
| 16 | Quake3e timedemo on the tagged build (section 5 item 1) | done, verified (hw-final) | final tree g4vk-9b82019f6a01 release: library byte-identical to the swept b7fcfef7dea3 release library (only `X200-BUILD-INFO.txt` differs in the tarball); 640x480 267.3 / 267.9 / 267.8 fps, 1440x900 74.8 fps; first contact (vkcube, vkmark 294, g4bench, mpv 0 dropped) and CTS guard (9 groups, 0 unexpected, all 48 W-H3 bind_point entries ExpectedFail) clean, no hang; STATUS "Final tree check (hw-final)". Commits after 9465e1e change only tools and docs; the `g4vk-<hash>` changes with the tools under `driver/tools/`, the library does not |
| 17 | Conformance submission | not planned | W-P stays waived (`conformanceVersion` 0.0.0.0) |
| 18 | Tag `v1.0.0` | done | 2026-11-28, on the tree whose build is g4vk-b48363507486 (release library sha256 b81aaf87da7e…, byte-identical to the swept build) |
## 7. Release engineering (rel-eng)

Round of 2026-11-28, host only, on `main` at `2cb3249`. Nothing was built,
run on the X200s, tagged, pushed, published or posted. The release sweep
and the release build are a separate, concurrent piece of work and are not
covered here.

### 7.1 Prepared

| Item | Where | State |
|---|---|---|
| Privacy and secrets scan of the tree and of all 336 commits | `docs/release-privacy-scan.md` | no credential, key, e-mail address, user name, home path, MAC, serial or machine UUID anywhere; one host alias and one placeholder address removed from the tree, both still in the history |
| Licence headers | 60 files under `driver/` | the header the other driver files carry; comments only, but the `g4vk-<hash>` build name changes (it hashes the whole `driver/` directory) |
| `LICENSE` (MIT) and `NOTICE.md` | top level | adopted by the owner (2026-11-28); `NOTICE.md` lists origin and licence per path |
| `README.md` | top level | new; every figure from `driver/STATUS.md` |
| `docs/install.md` | | from `scripts/x200-install.sh`, `x200-env.sh`, `deploy-to-x200.ps1`; gaps listed there under "Open" |
| `CHANGELOG.md` | top level | 1.0.0, marked "not tagged yet" |
| `.gitattributes`, `.gitignore` | top level | three attribute entries, six ignore patterns; no renormalisation |
| `docs/toolchain.md` | | two mangled commands repaired, the dated parts marked |

### 7.2 For the owner to decide or do

Owner's decisions of 2026-11-28, carried out in the rel-fin round (host
only): items 1, 2 and 9 below are decided, 11 is answered with a list;
5 and 6 were settled before.
Still open: 3 (being done separately by the lead), 7 and 8 (not
requested yet) and 12. The Intel copyright question in 2 is decided and
carried out (rel-copyright).

1. **Licence: decided.** MIT, `LICENSE` as it stands, copyright line
   "g4vk contributors" as in the source headers. The
   licence texts are in `LICENSES/` (REUSE layout: `MIT.txt`,
   `Apache-2.0.txt`, `LGPL-2.1-or-later.txt`).
2. **Third-party material: decided.** The vkmark-derived g4bench shaders
   stay under LGPL-2.1-or-later (licence verified against vkmark's
   repository; SPDX header and "Copyright © 2017 Collabora Ltd." in the
   six files). The GraphicsFuzz-derived simulator tests stay, with the
   copyright line of their amber file in each `.g4t` and a
   `.g4c.license` sidecar for the two `m14` captures. `NOTICE.md` maps
   every file to its source. Upstream copyright lines: decided (owner,
   2026-11-28): driver files that closely follow Mesa code carry the
   upstream copyright line as well, as Mesa does for derived code. Done
   in rel-copyright: 19 files compared function by function with the
   pinned Mesa tree carry the copyright line(s) of their Mesa source(s)
   (Intel Corporation for crocus, hasvk, anv and elk; Red Hat for
   lavapipe; all MIT) and a line naming those files; 100 files were
   examined and left unchanged (independent text). Mapping and method:
   `NOTICE.md` "Files derived from Mesa sources" and open point 4. The
   headers keep every `__LINE__` user at its line, so the release
   library stays byte-identical (rebuilt with `-Action mesa-release
   -Slot gap-misc`: sha256 b81aaf87da7e7d59...; both build types 0
   warnings in `vulkan_gen4`, `simtest` PASS 957); the build name
   changes from g4vk-e75f22a91fe4 (`main` at c00501b) to
   g4vk-b48363507486 because source
   comments are build input.
3. **History: open, in hand.** The rewrite that removes the host alias and
   the placeholder address (`docs/release-privacy-scan.md`) is being done
   by the lead separately; this round did not touch the history. Every
   commit hash in this document and in STATUS refers to the history
   before that rewrite.
4. **Commit identity.** All commits carry one author name and one e-mail
   address; stated as acceptable by the owner, listed here because it
   becomes public with the first push.
5. **Merge order.** The licence-header commit changes the driver hash
   without changing the library. Merge it before the release build, or
   after the sweep and record that the tagged tree differs from the swept
   build by comments (STATUS has precedents for "differs by one comment").
   Settled: merged in 78cf7a1; the release library of the merged tree is
   byte-identical to the swept one (hw-final), and since rel-fin comment
   changes outside the driver sources no longer rename the build.
6. **Build type.** `debugoptimized` with assertions (every sweep so far)
   or `release` (faster or equal everywhere, CTS guard clean in hw-int14
   and hw-int15). Settled in hw-release: `release` is shipped (section 6,
   item 3).
7. **The tag: not requested yet.** `v1.0.0` on the merged tree, after the release sweep; then
   replace "not tagged yet" in `CHANGELOG.md` with the date, and set the
   CTS paragraph of `README.md` to the release sweep's result (it
   describes the M6 sweep plus the per-round reruns now).
8. **Pushing: not requested yet.** A remote is configured and nothing has been pushed. A push
   publishes all 336 commits plus this round's, and the 42 other local
   branches if they are pushed too (push `main` and the tag only).
9. **Binaries: decided, none for now.** No tarball is published; the
   driver is built from source (`README.md`, `docs/install.md`). If that
   changes, the questions stay as they were: which build type; a
   driver-only tarball or the whole Mesa build; the two scripts beside it;
   a checksum; Mesa's licence notices with it; a check of the tarball for
   build paths (`docs/install.md`, "Open").
10. **CTS reports.** The waivers W-H1 to W-H7 and W-J are test-suite
    issues with source references
    (`driver/ci/g4vk-gm45-waivers.txt`); they are entries T1 to T8 of
    `docs/upstream-candidates.md`. Filing them is the owner's to do.
11. **Upstream: answered with a final list.** `docs/upstream-candidates.md`
    (7.3). Nothing is posted.
12. **Cleanup** of merged branches and worktrees: open, 7.5. Not done in
    rel-fin (worktrees of running agents exist).

### 7.3 Upstream bug candidates

**Superseded (rel-fin, 2026-11-28): the final list for the owner is
`docs/upstream-candidates.md`**: 28 entries grouped by project (Mesa elk
12, crocus 4, common code 2, kernel 1, VK-GL-CTS 8, loader 1), each with
evidence, patch and readiness, affected hardware, the suggested form and
the project's AI-disclosure rule. The table below is the earlier summary
and keeps its numbering of `docs/research/08-upstream-bug-candidates.md`.

From `docs/research/08-upstream-bug-candidates.md`, in its ranking. Agents
do not post; Mesa requires a human submitter who writes the report and
any patch personally, the kernel a disclosure and a sign-off. Each needs a
reproducer without g4vk before it is reported.

| # | Component | One line | Evidence |
|---|---|---|---|
| 1 | elk, Gen4/5 FS | `pow` and integer divide/remainder sent in scalar mode when the first operand is a uniform: wrong for 3 of 4 pixels of a subspan | source and PRM; hardware symptom matches; reproducible with a piglit shader test on crocus |
| 2 | crocus, Gen4/5 | the URB_FENCE cacheline padding never runs (byte count tested against a dword mask) and would pad wrongly if it did | source; visible effect unverified |
| 3 | crocus + elk CLIP kernel | `clip_halfz`: the CLIP kernel still clips at z = -w | source; a case in crocus's own CI failure list; g4vk's handling of the same kernel works on hardware |
| 4 | Mesa intel/dev, i915 | `has_bit6_swizzle()` asserts X tiling where i915 returns `TILING_NONE` for an unknown swizzle | source on both sides; needs a machine with mismatched DIMMs |
| 5 | elk vec4 (VS) | `load_ubo` at a non-constant offset ignores the component inside the vec4 | source and a g4vk measurement; reachability from GL unverified |
| 6 | crocus, G4X/ILK | no sampler-cache invalidation after render-to-texture | plausible; needs a GL reproducer |
| 7 | elk / crocus, Gen4 | shadow compare on array surfaces is emitted unguarded and hangs the GM45 | source and a g4vk hang; GL reachability unverified |
| 8 | elk, Gen4-6 | `textureSize` of a one-layer 1D array reports 0 layers | source and a measurement; GL-visible only on Gen6 |
| 9 | elk, Gen4-6 FS | compute-to-MRF moves a varying-pull offset across a uniform pull that reuses m14 | source and a hardware dump; carried here as patch 0002 |
| 10 | i915 | "failed to set rcs0 head to zero" on every hang reset on a GM45 | one log on 6.8.12; re-test on a current kernel first |
| 12 | elk, Gen4 | `isinf()` false and `isnan()` true for an infinity | measured; accepted here as crocus behaves the same |
| 13 | elk, Gen4/5 | jumps beyond the 16-bit jump count are truncated silently; GPU hang | source, generated code and a hang; carried here as patch 0009 |
| 11 | crocus G41 CI | known cube failures that g4vk measurements corroborate | supporting data only, no report |

The elk patches carried in `driver/patches/` (0002 to 0006, 0008, 0009)
and the drm-shim patch 0007 are candidates for upstreaming in substance;
as AI-generated text they cannot be submitted as they are.

### 7.4 Repository hygiene

- **Large files:** no tracked file exceeds 1 MiB. The largest are
  `driver/STATUS.md` (424 KiB) and `genX_draw.c` (215 KiB). The 53
  simulator captures and images (`*.g4c`, `*.g4i`) total 0.66 MiB. No
  build output, archive, object file or SPIR-V binary is tracked.
- **Generated files that are tracked:** the SPIR-V arrays of the tools
  (`driver/tools/*/*.h`, 45 files). Regenerated with `regen-spv.sh` in
  `depthlayer` and `perfvfy`; `g4bench` has no such script, only the
  `glslangValidator` command in the comment of `build.sh`. The
  `gf-*.g4t` and `cf-*.g4t` simulator tests are regenerated with the
  `gen-*.py` scripts next to them (the GraphicsFuzz ones need a CTS
  checkout).
- **Referenced but not in the repository:** `hw-group.sh`, the CTS group
  runner named in `CLAUDE.md`, in section 5 above and in STATUS, existed
  only under `~/g4vk-test` on the laptop; `gldraws`, the OpenGL
  counterpart of g4bench behind every crocus figure of the draw loops, was
  not tracked either. Added in hw-final: `driver/tools/cts/`
  (`hw-group.sh`, its deqp-vk wrapper `deqp-hw-wrap.sh`, `sweep.sh`,
  `sweep-plan.txt`) and `driver/tools/gldraws/` (`gldraws.c`, `build.sh`,
  `run-gl.sh`, `env.sh`), each equal to the laptop copy except for the
  licence header, the home-relative paths turned into `G4VK_TEST` /
  `X200_PREFIX` variables with the same defaults, and the sibling scripts
  looked up next to the calling script.
- **Stale or inconsistent text, not changed here** (`driver/STATUS.md` is
  being edited by the release sweep):
  - STATUS title "milestone M6"; the introduction has a broken sentence
    ("Pipeline statistics and M6 claims ...");
  - STATUS Features, the "not claimed" row for stores and atomics, ends
    with "no secondary command buffers", which are implemented;
  - STATUS "Count" still counts the stride-2048 limit as claimed and not
    implemented;
  - `driver/ci/g4vk-gm45-waivers.txt`: the header says every entry is
    also in the fails file "until the release sweep", and W-Q says "to be
    confirmed on the X200s", which hw-int9 did;
  - `driver/ci/g4vk-gm45-fails.txt`: the header describes the M6 sweep;
  - `CLAUDE.md` says to run one build container at a time; slots allow
    several (`docs/toolchain.md`, "Slots"). `docs/design/batch-validator.md`
    section on constraints repeats the old rule as a record of its time;
  - `docs/research/06-testing-conformance-devloop.md` plans a deployment
    to `/opt/x200vk`; the scripts use `~/x200-mesa` or `/opt/x200-mesa`;
  - `.gitignore` suggests `git add -f` for probe reports, which
    `CLAUDE.md` forbids;
  - session names (`hw-int5` to `hw-int16`, `hw-app1`) and paths under
    `artifacts/` are cited throughout STATUS as evidence; that material is
    git-ignored and not published.
- **Line endings:** `.gitattributes` pins LF for `driver/**`, shell,
  Python, patches and the Dockerfile and CRLF for PowerShell; all tracked
  text is stored with LF. `docs/toolchain.md` was treated as binary
  because of a stray carriage return (repaired).

### 7.5 Branches and worktrees merged into `main`

`git branch --merged main` on 2026-11-28 lists every local branch but the
one of this round; `git branch --no-merged main` is empty. Nothing was
deleted. Worktrees marked "locked" belonged to agents running at the time:
check again before removing them (`git worktree list`,
`git branch --merged main`).

Named branches: `integrate` (worktree `.claude/worktrees/integrate`),
`sim-p5-rulings` (worktree `agent-a8197a63ffec999b4`), `val-p5-progcache`
(worktree `agent-a8c3e74a8229d5225`), `triage-val` (worktree outside the
repository directory, `../x200-triage-val`). A second outside worktree,
`../x200-exp-noinval`, is on a detached commit that is an ancestor of
`main`.

Agent branches `worktree-agent-<id>`, each with the worktree
`.claude/worktrees/agent-<id>` unless noted:

| | | | |
|---|---|---|---|
| a0092cfc4e6e8ae1b (locked) | a093920b46f49ba16 | a0a688de1bc987a1a (locked) | a0ce6b89e61039d05 (locked) |
| a0d7dfb480ac4c9a4 | a0dfec5856afc892f | a133a796db44a62ab | a242e0fcb726091f8 (locked) |
| a2a7b4e0027d885cd | a32715398ce48f7fb (locked) | a3be60bc822b31780 | a42a8fdfb5bc120f2 |
| a447ab8e4bd1bb417 | a4a3f895080649646 | a50596cf9b7675ecd | a60bcefaac46c1c84 |
| a67b5d5e55cac0f9e | a758ba389eff3b166 | a7f2ae6cdedf29833 | a8197a63ffec999b4 (branch only) |
| a881d7200bc3ff0e8 | a8c3e74a8229d5225 (branch only) | a8cb10586dc504a65 | a94f24a145f889069 |
| a95b7c26a212dfe5e | aa372e7c71e5bd090 | aa3a37b6ccf960dee | ad81a2e6fbb0efafa |
| adf4cb2da5431f034 | adfbcb8f7997b7bc2 | ae4b93112b9ed7889 | ae87bafc10631c62a |
| aed657aa7282efbd0 (locked) | af09b92a3e670f7b2 | af8624132334b282e | af9ddfe1ae035360e |
| afe4fb84c7157660b | | | |

Not merged: `worktree-agent-a197801d0774eff34` (this round, locked).

Removal, once the owner agrees: `git worktree remove <path>` per worktree,
then `git branch -d <branch>` (`-d` refuses an unmerged branch).

## 8. 1.0.1 release candidate (hw-release101, hw-fix101, 2026-11-29)

First candidate: main c007cbf, build g4vk-765c0b944a30 (release library
sha256 c22f115716e1), run on the X200s with the method of section 6
(STATUS "Release candidate 1.0.1: full sweep (hw-release101)"). Second
candidate: the first plus the fix of its Flake and two fixes of the same
class found by the audit (5909170, 98ae177, 376d74c), build
g4vk-86a48a034fbd (release library sha256 22fe0c7d1499, debugoptimized
97d40298ffbd), the same method (STATUS "Release candidate 1.0.1, second
build: the use-after-free fixed (hw-fix101)").

| # | Item | State | Evidence, and what is open |
|---|---|---|---|
| 1 | First contact | done, verified (both builds) | 42 of 42 g4bench images = 1.0; vkcube (3 present modes), vkmark 617, Quake3e 267.3-267.5 fps, mpv 0 dropped; no hang |
| 2 | Full sweep, first build | not clean | 55 groups, 20172 s: Pass 171496, ExpectedFail 292, Warn 4, Flake 1, 0 lines in `failures.csv`, no hang; every case = hw-release except the Flake |
| 3 | The Flake | fixed, verified | `synchronization.timeline_semaphore.device_host.write_ssbo_compute_indirect_read_ubo_compute.buffer_16384`: SIGSEGV in `g4vk_queue_submit` (round 4's adaptive-wait stamp read the signal `vk_sync` after the execbuf, when the application may already have destroyed it; about 1 % of runs on the first build). Second build: 3000 runs release, 1500 with both cores loaded, 1000 debugoptimized, 0 crashes; `synchronization.*` complete, `wsi.xlib.*`, `api.command_buffers.*`, `api.object_management.*` on debugoptimized: 0 unexpected, 0 Flake |
| 4 | Audit of the same class | done | Every access after the last execbuf since 1.0.0 (table in STATUS): two more fixed (the deferred-reset release after a failure; the command buffers and BOs used by the bookkeeping after the last execbuf, a gap older than 1.0.0), the rest shown safe |
| 5 | Full sweep, second build | **clean** | 55 groups, 20082 s: Pass 171497, ExpectedFail 292, Warn 4, Flake 0, 0 lines in `failures.csv`, no hang, no segfault; identical to hw-release (1.0.0) case for case; against the first build only the Flake -> Pass |
| 6 | Small-frame timings, second build | done, verified | draws 10 same 0.147, draws 1000 one 0.214, bare clear 800x600 0.661, 256x256 0.129 ms (round 4: 0.147 / 0.214 / 0.659 / 0.129) |
| 7 | Soak | done on the first build | 23 min, memory, GEM and fd counts flat, fps last = first; no hang. Second build: the fd run only (one Quake3e process with 15 timedemos, 267.4-270.1 fps, 27-28 fds; vkmark 180 s, 9 fds), as on the first |
| 8 | Quake3e 640x480 | done, verified (both builds) | second build 267.1 / 266.7 / 267.6 fps |
| 9 | Shipped build on the X200s | 1.0.1 candidate | `current` = g4vk-86a48a034fbd-release-core2 (22fe0c7d1499); the 1.0 and first-candidate builds stay installed |
| 10 | Tag `v1.0.1` | done | 2026-11-29, on the tree whose build is g4vk-86a48a034fbd (release library sha256 22fe0c7d1499…, the swept build) |