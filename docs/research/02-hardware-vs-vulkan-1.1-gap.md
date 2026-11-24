# 02 - Gap analysis: Intel Gen4.5 (GM45 / GMA 4500MHD) hardware vs. what Vulkan 1.0 / 1.1 mandate

Status: research pass 1 (2026-11-22). No hardware was available; every hardware statement below comes
from Mesa source (`third_party/mesa`, 27.0.0-devel), the Intel G45 PRM (rev 2.0a, downloaded from
intel.com and text-extracted), or the Vulkan specification sources (KhronosGroup/Vulkan-Docs `main`,
spec 1.4.369). Anything not confirmed from one of those is marked **UNVERIFIED**.

Conventions used in citations: `mesa:` paths are relative to `third_party/mesa/`. "PRM V4 s.X" means
*G45: Volume 4: Subsystem and Cores, Revision 2.0a*; "PRM V2" is *G45: Volume 2: 3D/Media, Revision 2.0a*.
PRM page numbers are deliberately not given (text extraction does not preserve them reliably); section
numbers are given where they were visible in the extracted text.

---

## 1. Bottom line

1. **Vulkan's list of *mandatory features* is tiny.** Per the generated "Feature Requirements" list,
   Vulkan 1.0 requires only `robustBufferAccess`, and Vulkan 1.1 adds only `multiview` (plus two
   conditional items). Every member of `VkPhysicalDeviceFeatures` other than `robustBufferAccess` is
   optional: geometry/tessellation shaders, `independentBlend`, `sampleRateShading`, `dualSrcBlend`,
   `multiDrawIndirect`, `depthClamp`, `fragmentStoresAndAtomics`, `shaderImageGatherExtended`,
   `occlusionQueryPrecise`, `pipelineStatisticsQuery`, 64-bit types, sparse, etc.
2. **The real obstacles are things that are mandatory without being "features":**
   - **Compute shaders** (the spec requires a queue family supporting both graphics and compute; the
     Required Limits table has non-zero minimums for every compute limit). Gen4.5 has no GPGPU
     pipeline, Mesa's `elk` compiler has no pre-Gen7 compute backend, and crocus exposes compute only
     on Gen7+.
   - **4x multisampling** (`framebufferColorSampleCounts`, `framebufferDepthSampleCounts`,
     `framebufferStencilSampleCounts`, `sampledImage{Color,Depth,Stencil}SampleCounts` and
     `framebufferNoAttachmentsSampleCounts` must all include `VK_SAMPLE_COUNT_4_BIT`). Gen4/Gen5 have
     no MSAA at all.
   - **One complete compressed-texture family** (all of BC, or all of ETC2/EAC, or all of ASTC LDR).
     Gen4.5 samples BC1-BC5 natively but not BC6H/BC7, and no ETC2/ASTC.
   - **Storage buffers and storage images** (read-only in vertex/fragment stages is enough;
     read/write is only unavoidable in the compute stage).
   - **`vkCmdDrawIndirect` / `vkCmdDrawIndexedIndirect`** (core commands; the hardware cannot load
     the full set of draw parameters from memory. *Corrected in the verification pass:* on
     DevCTG the vertex count alone can be indirect - `3DPRIMITIVE` "Indirect Vertex Count", PRM V2
     s.3.6.1, `mesa:src/intel/genxml/gen45.xml:357` - but instance count, first vertex/index, base
     vertex and first instance cannot, so the conclusion stands).
   - **Multiview with `maxMultiviewViewCount >= 6`** (1.1).
   - **Added in the verification pass (see 3.4, 3.7 and the verification log):** sampling
     **integer-format textures through `texture()`** (the G45 `sample*` messages are documented as
     not usable with UINT/SINT surface formats, PRM V4 s.4.8.1.4; only `ld` is), **shadow comparison
     on array textures** (`sample_c` documented as non-array only, same section), **primitive
     restart with triangle fans** (cut index not supported for `3DPRIM_TRIFAN`, PRM V2 s.3.3.1;
     `mesa:src/gallium/drivers/crocus/crocus_draw.c:77-106`) and **`maxVertexInputBindingStride =
     2048`** (hardware Buffer Pitch range is [0,2047], PRM V2 s.3.4.2). All four look emulatable,
     none was listed as a gap by the first pass.
3. **Everything else that is mandatory maps onto the hardware natively or with shader/driver-side
   lowering** (subject to the four additions at the end of item 2): all mandatory uncompressed
   formats (including integer render targets and 32-bit float render targets; integer formats are
   sampleable only through `ld` per the PRM), 4+ colour attachments, 8192^2 2D/cube textures, 2048^3 3D, 512 array layers,
   instancing, base vertex, primitive restart, occlusion queries, D16/D24/D32F/D24S8 depth, depth bias
   clamp, upper-left origin / [0,1] depth conventions, texel fetch, textureSize, LOD/grad/shadow
   sampling, anisotropy 16x.
4. **Verdict.** A driver that *reports* 1.1 and runs real applications (a "mostly works" hybrid) is
   feasible. A *formally conformant* 1.1 implementation is not excluded by the specification - where a
   shader executes is not specified, and lavapipe is a CPU implementation carrying a conformance
   version - but it is only reachable as a **hybrid GPU + CPU driver** in which compute dispatch,
   BC6H/BC7 decode and indirect-draw parameter readback run on the Core 2 CPU and MSAA is emulated by
   supersampling. Nothing was found that is strictly **IMPOSSIBLE**; several items are impossible
   *on the GPU alone*. The realistic target is "reports 1.1, passes a large CTS subset, usable for
   simple applications", with formal conformance treated as a stretch goal whose main risks are MSAA
   rule exactness, CPU<->GPU synchronisation correctness and CTS wall-clock time on an L9400.
5. **Smallest CPU-emulated set**: (a) compute pipelines (CPU JIT, llvmpipe/lavapipe style),
   (b) BC6H/BC7 decode at upload, (c) indirect draw parameter readback, (d) query-result and
   depth/stencil buffer copies that the BLT/3D engine cannot do, (e) fallbacks for anything a storage
   write touches. MSAA, multiview, gather, texel buffers, unnormalised coordinates and read-only
   SSBOs can stay on the GPU via lowering.

---

## 2. What Vulkan 1.0 / 1.1 actually require

### 2.1 Required features

Source: rendered spec section "Feature Requirements" (`features-requirements`), extracted from
`https://registry.khronos.org/vulkan/specs/1.1/html/vkspec.html` (which currently serves the 1.4.369
unified spec):

> All Vulkan graphics implementations must support the following features:
> - If Vulkan 1.0 is supported, robustBufferAccess must be supported if VK_KHR_portability_subset is not advertised
> - If Vulkan 1.1 is supported, the following features must be supported:
>   - multiview
>   - storageBuffer16BitAccess if uniformAndStorageBuffer16BitAccess is supported
>   - shaderDrawParameters if VK_KHR_shader_draw_parameters is supported
>
> ... All other features defined in the Specification are optional.

Consequences for the 1.1 promotions named in the task:

| 1.1 item | Mandatory? | Notes |
|---|---|---|
| `multiview` | **Yes** | `multiviewGeometryShader` / `multiviewTessellationShader` optional (Vulkan-Docs `chapters/features.adoc`, features-multiview). Required limits `maxMultiviewViewCount >= 6`, `maxMultiviewInstanceIndex >= 2^27-1`. |
| `samplerYcbcrConversion` | No (optional feature) | API entry points must exist; feature may be FALSE. |
| `protectedMemory` | No | |
| `variablePointers`, `variablePointersStorageBuffer` | No in 1.1 | Become required only in later versions (the list places them under a later version block). |
| `shaderDrawParameters` | No | Only required if the *extension* is also advertised. |
| `storageBuffer16BitAccess` etc. | No | |
| maintenance1/2/3, bind_memory2, descriptor update templates, device groups, GPDP2, get_memory_requirements2, dedicated allocation, external memory/fence/semaphore *capabilities* queries | **Yes, as API** | Pure driver/runtime software; no hardware dependency. External handle types may all be reported unsupported. Device groups can be a single-device group. |
| storage_buffer_storage_class, relaxed block layout | **Yes, as SPIR-V acceptance** | Compiler front-end (spirv_to_nir) work, no hardware dependency. |
| Subgroups | **Yes, minimal** | `subgroupSize >= 1`, `subgroupSupportedStages` must include COMPUTE, `subgroupSupportedOperations` must include BASIC. |

### 2.2 Queue / compute requirement

Vulkan-Docs `chapters/devsandqueues.adoc` (line ~1510 at fetch time):

> If an implementation exposes any queue family that supports graphics operations, at least one queue
> family of at least one physical device exposed by the implementation must support both graphics and
> compute operations.

Combined with the non-zero compute minimums below, compute pipelines are mandatory.

### 2.3 Required Limits (core 1.0/1.1 column)

Source: Vulkan-Docs `chapters/limits.adoc`, table `limits-required`. Only limits relevant to the
hardware gap are listed; "min" means the implementation must report at least this value.

| Limit | Required | Gen4.5 native capability | Evidence for the hardware value |
|---|---|---|---|
| maxImageDimension1D / 2D | 4096 | 8192 | `mesa:src/intel/genxml/gen45.xml:133-134` (13-bit Width/Height; line numbers corrected in verification); `mesa:src/gallium/drivers/crocus/crocus_screen.c:346`; PRM V4 "up to 14 mipmap levels ... 8192 x 8192" |
| maxImageDimension3D | 256 | 2048 | `crocus_screen.c:349`; PRM V4 SURFACE_STATE: SURFTYPE_3D ranges [0,2047] |
| maxImageDimensionCube | 4096 | 8192 | `crocus_screen.c:347-348` |
| maxImageArrayLayers | 256 | 512 | PRM V4 SURFACE_STATE Depth: "SURFTYPE_2D: number of array elements - 1 [0,511]"; `crocus_screen.c:351` |
| maxTexelBufferElements | 65536 | see 3.6 | 2^27-entry buffer surfaces exist (PRM V4 SURFACE_STATE: for SURFTYPE_BUFFER, Width holds bits [6:0], Height bits [19:7] and Depth bits [26:20] of entries-1; "the number of entries in the buffer ranges from 1 to 2^27" - bit split corrected in verification); crocus disables TBO below Gen6 (`crocus_screen.c:335`) |
| maxUniformBufferRange | 16384 | OK | buffer surfaces up to 2^27 (`mesa:src/intel/isl/isl.c:418-419`) |
| maxStorageBufferRange | 2^27 | exactly 2^27 | `isl.c:418-419` (`max_buffer_size = 1ull << 27` below Gen7) |
| maxPushConstantsSize | 128 | OK | CURBE / `CONSTANT_BUFFER` (`mesa:src/intel/genxml/gen40.xml:781`) |
| maxMemoryAllocationCount | 4096 | software (GEM handles) | - |
| maxSamplerAllocationCount | 4000 | software | - |
| maxBoundDescriptorSets | 4 | software | - |
| maxPerStageDescriptorSamplers / SampledImages | 16 / 16 | 16 | `crocus_screen.c:181-183`; sampler message carries a 4-bit sampler index (PRM V4, sampler message descriptor "Sampler Index ... Format = U4") |
| maxPerStageDescriptorUniformBuffers | 12 | binding-table surfaces (crocus exposes 1) | `crocus_screen.c:169` (`max_const_buffers = ver >= 6 ? 16 : 1`) - driver choice, see 3.5 |
| maxPerStageDescriptorStorageBuffers | 4 | read path exists, see 3.5 | PRM V4 s.5.10.5 |
| maxPerStageDescriptorStorageImages | 4 | read via `ld`; no typed write | `mesa:src/intel/isl/isl_format.c` TW column is 70 at best |
| maxPerStageDescriptorInputAttachments | 4 | texel fetch from the attachment | see 3.9 |
| maxVertexInputAttributes / Bindings | 16 / 16 | OK | 5-bit Vertex Buffer Index, `gen40.xml:473-493` |
| maxVertexInputAttributeOffset / BindingStride | 2047 / 2048 | 11-bit fields | `gen40.xml:474` (Buffer Pitch bits 10:0), `:485` (Source Element Offset bits 10:0). **Pitch field max is 2047, not 2048** - confirmed in verification: PRM V2 s.3.4.2 VERTEX_BUFFER_STATE "Buffer Pitch ... Format: U11 count of Bytes, Range: [0,2047] Bytes". A stride of exactly 2048 needs a driver fallback (see open question 13). |
| maxVertexOutputComponents / maxFragmentInputComponents | 64 / 64 | 64 (16 vec4 varyings) | `crocus_screen.c:401-402` (`max_varyings = ver >= 6 ? 32 : 16`) |
| maxFragmentOutputAttachments, maxColorAttachments | 4 / 4 | 8 | `mesa:src/intel/compiler/elk/elk_compiler.h:544`; `crocus_screen.c:345` |
| maxFragmentDualSrcAttachments | 0 allowed (1 if `dualSrcBlend`) | 1 on G4X | `crocus_screen.c:344` |
| maxComputeSharedMemorySize | 16384 | none on GPU | 3.1 |
| maxComputeWorkGroupCount | (65535,65535,65535) | none on GPU | 3.1 |
| maxComputeWorkGroupInvocations / Size | 128 / (128,128,64) | none on GPU | 3.1 |
| subgroupSize / Stages / Operations | 1 / COMPUTE / BASIC | n/a (CPU) | 3.1 |
| subPixelPrecisionBits, subTexelPrecisionBits, mipmapPrecisionBits | 4 / 4 / 4 | subPixelPrecisionBits: 4 or 8 (PRM V2 s.7.3.8 "The device supports rasterization with either 4 or 8 fractional (subpixel) position bits, as specified by the Vertex SubPixel Precision Select bit of SF_STATE" - added in verification). subTexel / mipmap bits remain **UNVERIFIED** | needs hardware/PRM follow-up for the two sampler values |
| maxDrawIndexedIndexValue | 2^24-1 (2^32-1 with `fullDrawIndexUint32`) | 32-bit indices | `gen40.xml:694-698` (INDEX_DWORD) |
| maxDrawIndirectCount | 1 | emulated | 3.7 |
| maxSamplerLodBias | 2 | ~16 | s4.6 field `gen45.xml:159`; `crocus_screen.c:447` |
| maxSamplerAnisotropy | 1 (16 with feature) | 16 | `gen45.xml:191-200` (line numbers corrected in verification) |
| maxViewports | 1 | 1 | `crocus_screen.c:368` |
| maxViewportDimensions | (4096,4096) | 8192 | as 2D size |
| viewportBoundsRange | (-8192, 8191) | software transform in SF_VIEWPORT; screen-space X/Y are clamped to [-8K,8K) after the viewport transform (PRM V2 s.7.3.8, added in verification), so the guardband must stay inside that range and anything beyond must be clipped by the CLIP stage. With the 2x supersampling of 3.2 a logical bound of +-8192 becomes +-16384 physical, i.e. outside the range: relies entirely on guardband clipping, **UNVERIFIED** | `gen40.xml:464` |
| minTexelOffset / maxTexelOffset | -8 / 7 | native (`_aoffimmi` U/V/R offsets in the message header) | PRM V4 sampler message header "U Offset: the u offset from the _aoffimmi modifier on the sample or ld instruction" |
| minTexelGatherOffset / max | 0 / 0 allowed | n/a | optional (`shaderImageGatherExtended`) |
| maxFramebufferWidth / Height / Layers | 4096 / 4096 / 256 | 8192 / 8192 / 512 | as above; layered rendering has no GS, see 3.8 |
| **framebufferColorSampleCounts** | **1 \| 4** | **1 only** | 3.2 |
| framebufferIntegerColorSampleCounts | 1 | 1 | - |
| **framebufferDepthSampleCounts / StencilSampleCounts / NoAttachmentsSampleCounts** | **1 \| 4** | **1 only** | 3.2 |
| **sampledImageColorSampleCounts / Depth / Stencil** | **1 \| 4** | **1 only** | 3.2 |
| sampledImageIntegerSampleCounts, storageImageSampleCounts | 1 | 1 | - |
| maxSampleMaskWords | 1 | software | - |
| maxClipDistances / maxCullDistances | 0 allowed | G4X: user clip planes handled differently, optional anyway | `crocus_screen.c:359` |
| pointSizeRange, lineWidthRange | (1,1) allowed | 255 / 7.0 | `crocus_screen.c:440-444` |
| maxMultiviewViewCount / InstanceIndex | 6 / 2^27-1 | emulated | 3.8 |
| maxPerSetDescriptors | 1024 | software | - |
| maxMemoryAllocationSize | 2^30 | reportable; binding a 1 GiB object into the global GTT is **UNVERIFIED** | open question |
| min{Uniform,Storage,Texel}BufferOffsetAlignment | <= 256 | 16-32 bytes plausible | `crocus_screen.c:361,365` |

### 2.4 Mandatory format support

Source: Vulkan-Docs `chapters/formats.adoc`, section `features-required-format-support`, tables
`formats-mandatory-features-*`, summarised mechanically. "CA" = COLOR_ATTACHMENT, "BLEND" =
COLOR_ATTACHMENT_BLEND, "STOR" = STORAGE_IMAGE, "VB" = VERTEX_BUFFER, "UTB/STB" = uniform/storage texel
buffer. In 1.1, formats with SAMPLED_IMAGE must also support TRANSFER_SRC/DST. Hardware columns come
from `mesa:src/intel/isl/isl_format.c:106-379`, whose header documents that a bare `Y` means
"supported on all generations" and a number is the minimum `verx10` (the Gen4.5 device is verx10 = 45,
`mesa:src/intel/dev/intel_device_info.c:140-142`).

| Vulkan format(s) | Mandatory features | isl format / Gen4.5 support | Gap |
|---|---|---|---|
| B4G4R4A4_UNORM_PACK16 | sample, linear | B4G4R4A4_UNORM smpl/filt Y (`isl_format.c:207`) | *corrected in verification:* the isl format of that name has the opposite bit order (it is Vulkan's A4R4G4B4, `mesa:src/intel/vulkan_hasvk/anv_formats.c:339`); hasvk maps the Vulkan format to it with swizzle (G,R,A,B) below Gen8 (`anv_formats.c:532-538`). There is no hardware channel select before Haswell, so the swizzle has to be applied in the shader (`elk_sampler_prog_key_data::swizzles`, `mesa:src/intel/compiler/elk/elk_compiler.h:168-175`). Small, but not "none" |
| R5G6B5_UNORM_PACK16, A1R5G5B5_UNORM_PACK16 | sample, linear, CA, BLEND | B5G6R5 / B5G5R5A1: smpl, filt, RT, AB = Y (`:203,205`) | none |
| R8_UNORM, R8G8_UNORM | sample, linear, CA, BLEND, VB, UTB | all Y (`:246,209`) | none |
| R8_SNORM, R8G8_SNORM, R8G8B8A8_SNORM | sample, linear, VB, UTB (no CA; RGBA8_SNORM also STOR and STB - added in verification from `formats.adoc` table `formats-mandatory-features-4byte`) | smpl/filt Y; AB needs 60 but is not required (`:247,210,162`) | none (storage write only for RGBA8_SNORM) |
| R8/R8G8/R8G8B8A8 _UINT/_SINT | sample, CA, VB, UTB (+STOR for RGBA8) | smpl Y, RT Y (`:248-249,211-212,163-164`); PRM V4 s.4.7.2.1.1 lists the UINT/SINT formats; on DevCTG the sampler returns UINT32/SINT32 according to the surface format (PRM V4 s.4.8.1.1.2 - section corrected in verification; the explicit "Data Return Format" field is DevBW/DevCL only) | storage **write**; **and (added in verification, applies to every UINT/SINT row below) the `sample`, `sample_b`, `sample_l` and `sample_g` messages are documented as not usable with UINT/SINT formats (PRM V4 s.4.8.1.4), so `texture*()` on integer samplers must be lowered to `ld` with address-mode logic in the shader - see 3.4** |
| R8G8B8A8_UNORM / _SRGB, B8G8R8A8_UNORM / _SRGB, A8B8G8R8_*_PACK32 | sample, linear, CA, BLEND (+STOR, VB, UTB, STB for UNORM) | all Y (`:153-154,160-161`) | storage write only |
| A2B10G10R10_UNORM_PACK32 | sample, linear, CA, BLEND, VB, UTB | R10G10B10A2_UNORM all Y (`:156`) | none |
| A2B10G10R10_UINT_PACK32 | sample, CA, UTB | R10G10B10A2_UINT smpl Y, RT Y (`:158`) | none |
| R16_UNORM/SNORM, R16G16_*, R16G16B16A16_UNORM/SNORM | VB only | VB Y | none |
| R16*, R16G16*, R16G16B16A16 _UINT/_SINT | sample, CA, VB, UTB (+STOR, STB for RGBA16) | smpl Y, RT Y (`:129-130,167-168,215-216`) | storage write only |
| R16_SFLOAT, R16G16_SFLOAT, R16G16B16A16_SFLOAT | sample, linear, CA, BLEND, VB, UTB (+STOR for RGBA16F) | smpl, filt, RT, AB = Y (`:217,169,131`) | storage write only |
| R32_UINT/_SINT, R32G32_UINT/_SINT, R32G32B32A32_UINT/_SINT | sample, CA, STOR (+atomic for R32), VB, UTB, STB | smpl Y, RT Y (`:174-175,134-135,109-110`) | storage write/atomics only |
| R32_SFLOAT | sample, STOR, CA, VB, UTB, STB - **no linear, no blend** | smpl Y, RT Y, AB Y, filt 50 (`:176`) | none (filtering not required) |
| R32G32_SFLOAT, R32G32B32A32_SFLOAT | sample, STOR, CA, VB, UTB, STB - no linear, no blend | smpl Y, RT Y, AB Y, filt 50 (`:132,108`). 128 bpp targets must be X-tiled or linear (`mesa:src/intel/isl/isl_gfx4.c:72-83`) | none |
| R32G32B32_{UINT,SINT,SFLOAT} | VB | VB Y (`:119-121`) | none |
| B10G11R11_UFLOAT_PACK32 | sample, linear, UTB | R11G11B10_FLOAT smpl/filt Y (`:172`) | none |
| E5B9G9R9_UFLOAT_PACK32 | sample, linear | R9G9B9E5_SHAREDEXP smpl/filt Y (`:190`) | none |
| D16_UNORM | sample, depth attachment | hardware depth format D16_UNORM (`gen45.xml:396`); sampled as R16_UNORM/I16 (shadow Y, `:213,220`). crocus disables it for speed only (`crocus_formats.c:475-477,521-523`) | none for plain sampling; *added in verification:* shadow comparison (`sample_c`) is documented for non-array 1D/2D/cube surfaces only (PRM V4 s.4.8.1.4), so array shadow lookups need a shader-side compare (also applies to D32_SFLOAT) - see 3.4 |
| X8_D24_UNORM_PACK32 **or** D32_SFLOAT | depth attachment (D32F also sample) | both native (`gen45.xml:391-395`); R32_FLOAT smpl + shadow Y | none |
| D24_UNORM_S8_UINT **or** D32_SFLOAT_S8_UINT | depth/stencil attachment | D24_UNORM_S8_UINT native, packed (no separate stencil: `isl_gfx4.c:52` asserts `!use_separate_stencil`) | stencil *reads* via input attachment need a workaround, 3.9 |
| BC1-BC7 **or** ETC2/EAC **or** ASTC LDR (all formats of one family) | sample, linear, blit src | BC1/2/3/4/5 (+sRGB) Y (`:273-280,293-294`); BC6H/BC7 = 70 (`:300-303`); ETC2 = 80; ASTC = 90. The G45 PRM surface-format table contains no BC6H/BC7 entries | **BC6H + BC7 need CPU decode**, 3.3 |

The uncompressed side of the mandatory table is therefore satisfied by the hardware as documented in
isl. This is the single most favourable finding of the analysis and deserves confirmation on the
device (integer render targets and float32 render targets on Gen4.5 are exercised by crocus only in a
GL 2.1-level driver).

**Qualification added in the verification pass.** The isl "smpl" column records that the sampling
engine can read a format; it does not say with which message. For the G45 the PRM is explicit
(V4 s.4.8.1.4 "Message Types"): for `sample`, `sample+killpix`, `sample_b` and `sample_g` "The
Surface Format of the associated surface cannot be MONO8 or any UINT or SINT format", and for
`sample_l` it "cannot be a UINT or SINT format". Only `ld` (and `resinfo`) are documented for integer
surfaces. This is consistent with crocus not exposing GL 3.0 below Gen6 (`mesa:docs/features.txt:39`);
the likely origin is D3D10, where integer textures are `Load`-only (that attribution is from memory,
**UNVERIFIED**). Vulkan, however, requires `SAMPLED_IMAGE` on the UINT/SINT
formats for every image type including cube, i.e. `texture()`/`textureLod()` with NEAREST filtering
and all address modes must work. So "satisfied by the hardware" holds for float/normalised formats
and for integer render targets (PRM V4 s.5.10.6 Render Target Write payload: "SINT formats use S31,
UINT formats use U32"), but integer *sampling* is **EMULATABLE-ON-GPU via `ld`**, not NATIVE, and
whether the hardware tolerates `sample*` on integer formats anyway is **UNVERIFIED (needs
hardware)**. The per-row support counts in the PRM table (re-extracted in reading order) agree with
the isl table for every row checked.

---

## 3. Item-by-item findings

### 3.1 Compute shaders (mandatory)

- The device has 10 EUs x 5 threads and the classic fixed-function 3D pipeline (VS, GS, CLIP, SF, WM)
  (`intel_device_info.c:140-158`; `gen45.xml` state structs `CLIP_STATE`, `GS_STATE`, `SF_STATE`,
  `WM_STATE`). There is no GPGPU pipeline or `GPGPU_WALKER`.
- crocus exposes only vertex and fragment stages below Gen6 (`crocus_screen.c:147-150`) and initialises
  compute caps only for `ver >= 7` (`crocus_screen.c:203-204`, and `caps->compute` at `:311-321`).
- The hardware does have a second pipeline: PRM V2 s.10.1 "Media and General Purpose Pipeline" states
  the media pipeline "can be used for non-media applications, and therefore, can also be referred to as
  the general purpose pipeline", but also "Concurrency of the media pipeline and the 3D pipeline is not
  supported". Threads spawned this way can use data-port messages, including **DWord Scattered
  Read/Write** on `SURFTYPE_BUFFER` surfaces (PRM V4 s.5.10.5; opcodes in
  `mesa:src/intel/compiler/elk/elk_eu_defines.h:589-623`). So arbitrary memory reads and writes from EU
  threads are architecturally possible.
- What is missing for a GLSL-compute-class implementation on the GPU: thread-group semantics
  (`barrier()`), shared (workgroup-local) memory, atomic operations (first data-port atomic is
  `GFX6_DATAPORT_WRITE_MESSAGE_DWORD_ATOMIC_WRITE`/Gen7 untyped atomics, `elk_eu_defines.h:626,649`),
  typed surface writes (Gen7, `elk_eu_defines.h:637-642`), and any compiler support in elk for a Gen4
  compute thread payload.

Classification: **CPU-FALLBACK** (recommended) - compile compute SPIR-V with a CPU JIT (llvmpipe's
compute path is the obvious donor; lavapipe reports conformance version 1.3.1.1,
`mesa:src/gallium/frontends/lavapipe/lvp_device.c:1124-1129`). The platform is UMA, so buffers and
images are ordinary pages the CPU can map. Costs: (1) every dispatch that touches a resource the GPU
has pending work on forces a flush + wait; (2) images the CPU must touch need to be linear, or the CPU
path must de/re-tile (depth must be Y-tiled on this hardware, `isl_gfx4.c:52-66`); (3) throughput is
that of a 1.86 GHz dual-core ULV Penryn. A GPU implementation over the media pipeline for the
barrier-free, atomic-free subset is a possible later optimisation, not a route to conformance.
Subgroup requirements (size >= 1, BASIC, compute stage) are trivially met on the CPU path.

### 3.2 Multisampling (4x mandatory)

- `mesa:src/intel/isl/isl_gfx4.c:29-39`: "Gfx4 and Gfx5 do not support MSAA".
- `mesa:src/gallium/drivers/crocus/crocus_formats.c:435-443`: any `sample_count > 1` is rejected below
  Gen6.
- PRM V4 SURFACE_STATE: "Number of Multisamples. Reserved : MBZ".
- For reference, hasvk on Gen7 restricts integer MSAA but has real MSAA
  (`mesa:src/intel/vulkan_hasvk/anv_device.c:1091-1092`); there is no upstream precedent for a Vulkan
  driver without MSAA hardware other than software rasterisers.

Classification: **EMULATABLE-ON-GPU** by supersampling: back a 4-sample image with a 2W x 2H
single-sample surface (max 8192 -> 4096x4096 logical, exactly the required `maxFramebufferWidth/Height`;
larger framebuffers would have to be single-sample only) or with four per-sample planes rendered in
four passes with sub-pixel viewport offsets. Supporting facts and caveats:

- The spec allows shading more often than once per fragment: Vulkan-Docs `chapters/primsrast.adoc`
  "Sample Shading": the implementation "must invoke the fragment shader **at least** max(ceil(
  minSampleShading x rasterizationSamples), 1) times per fragment". `standardSampleLocations` is a
  reported limit, not a requirement, so an ordered 2x2 grid is permissible.
  *Verification note:* that sentence is conditional ("If sample shading is enabled ..."), and
  `sampleRateShading` is optional, so on its own it does not cover the default case. The default
  case is covered by two other passages, which are the better citations: Vulkan-Docs
  `chapters/fragops.adoc` "Fragment Shading" - "Otherwise, at least one fragment shader must be
  executed ... Each covered sample must be included in at least one fragment shader invocation"
  (a lower bound only), and `chapters/shaders.adoc` "Interpolation Decorations" - "Interpolation of
  input variables is performed at an implementation-defined position within the fragment area being
  shaded" (constrained only for `Centroid`, `Sample`, and a sample count of 1). The limits table row
  for `standardSampleLocations` is "- / - / implementation-dependent" (`limits.adoc`,
  `limits-required`). The permissibility argument therefore holds on the spec text; CTS behaviour
  remains unproven as stated below.
- On Gen4 the fragment shader itself evaluates interpolation from plane equations and pixel
  coordinates (`mesa:src/intel/compiler/elk/elk_nir.c:569-573`,
  `elk_fs_generator.cpp:810-820`), so the driver controls where attributes and `gl_FragCoord` are
  evaluated. That makes "report logical pixel coordinates / centre" fixable in the compiler, at the
  cost of derivative scaling (implicit LOD needs a +1 bias or coordinates snapped per logical pixel).
- Still to be built in shader code: `sampleMask`, `gl_SampleMask` output, alpha-to-coverage,
  alpha-to-one, `texelFetch` on multisample images (index into the supersampled surface), resolve
  (box filter blit), depth/stencil resolve, line/point rasterisation rules under multisampling.
- Cost: 4x fill rate and 4x memory for MSAA targets on a 10-EU GPU.
- Risk: CTS multisample tests check coverage and interpolation rules closely; exact conformance of an
  SSAA emulation is **UNVERIFIED** and is the largest GPU-side conformance risk. A CPU rasteriser
  fallback for multisampled subpasses is the alternative of last resort.

### 3.3 Compressed textures (one full family mandatory)

- Spec (Vulkan-Docs `chapters/formats.adoc`, BC table footnote): SAMPLED_IMAGE, BLIT_SRC and
  SAMPLED_IMAGE_FILTER_LINEAR "must be supported in optimalTilingFeatures for all the formats in at
  least one of" the BC, ETC2/EAC, or ASTC LDR tables.
- Hardware: BC1-BC5 only (2.4). BC4_SNORM/BC5_SNORM appear in the G45 PRM table but the extracted text
  could not be aligned reliably with the support columns; isl lists them as supported on all
  generations (`isl_format.c:293-294`). **Needs hardware confirmation.** *Verification pass:*
  re-extracting PRM V4 s.4.7.2.1.1 in reading order (`pdftotext -raw`) gives two plain "Y" marks for
  each of `199 BC4_SNORM` and `19A BC5_SNORM`, the same as for `189 BC4_UNORM` / `18A BC5_UNORM`
  (sampling + filtering), so PRM and isl agree; hardware confirmation is still open.
- Precedent: hasvk advertises `textureCompressionETC2` only on Gen8/BYT and BC everywhere
  (`anv_device.c:366-369`, line numbers corrected in verification); Mesa ships software decoders for BPTC (BC6H/BC7), ETC and friends
  (`mesa:src/util/format/u_format_bptc.c`, `u_format_etc.c`) and Vulkan-runtime ETC2/ASTC transcode
  helpers (`mesa:src/vulkan/runtime/vk_texcompress_etc2.c`, `vk_texcompress_astc.c`).

Classification: BC1-BC5 **NATIVE**; BC6H/BC7 **CPU-FALLBACK** (decode at upload/copy time to
RGBA16F / RGBA8, keep the compressed bytes as a shadow copy so that `vkCopyImage`, readback and
maintenance2 `BLOCK_TEXEL_VIEW_COMPATIBLE` views keep block semantics). Cost: CPU time and 4-8x memory
for those textures only; BC7 is common in modern content, BC6H less so.

### 3.4 Shader execution model (vertex + fragment)

- Vertex shaders run through the vec4 backend, fragment shaders through the scalar FS backend, both
  supported for Gen4 in elk (numerous `devinfo->ver == 4` paths, e.g. `elk_fs.cpp:4675-4686`,
  `elk_vec4_nir.cpp:1930-1948`; the originally cited `elk_fs.cpp:4553` tests `verx10 == 40`, i.e.
  original 965 only, not the G45 - noted in verification).
- Integers: `caps->integers = true` on all generations (`crocus_screen.c:180`); integer divide via the
  extended math shared function (`elk_eu_defines.h:779-781`); `findLSB/findMSB/bitfieldReverse` and
  bitfield insert/extract are lowered in NIR below Gen7 (`mesa:src/intel/compiler/elk/elk_compiler.c:99-105`);
  booleans need resolves on Gen <= 5 (`elk_nir.c:1652`). No three-source instructions (`lrp`/`mad`)
  before Gen6 (`elk_compiler.c:89`).
- Fragment shaders: only one dispatch width per shader pre-Ironlake (`elk_fs.cpp:6744-6749`);
  derivatives are SIMD8 (`elk_fs.cpp:4625`); discard, MRT, loops, flow control are supported.
- Sampler messages on Gen4 (`elk_eu_defines.h:519-536`): sample, bias, LOD, gradients, compare,
  bias+compare, LOD+compare, **resinfo**, **ld** (texel fetch with LOD; SIMD16 only on the FS side,
  `elk_fs.cpp:4680-4686`). Not available: `gather4` (Gen7, `:546`), the LOD-query message (Gen5,
  `:547`), gradient+compare (HSW, `:553`), sample-info.
- **Per-message restrictions documented for the G45 (added in the verification pass; PRM V4
  s.4.8.1.4 "Message Types"; none of these were in the first pass):**
  - `sample`, `sample+killpix`, `sample_b`, `sample_l`, `sample_g`: surface type must be 1D, 2D, 3D
    or CUBE and the surface format "cannot be ... any UINT or SINT format". Integer textures are
    therefore reachable only through `ld`.
  - `sample_c`, `sample_b_c`, `sample_l_c` (shadow): surface type must be 1D, 2D or CUBE and "1D and
    2D arrays are not supported (Depth of the associated surface must be 0)"; the format must be
    flagged for shadow mapping in the format table. "[Pre-DevIL] Errata": a NaN reference or texel
    yields 1.0 instead of 0.0 for GEQUAL/GREATER/LEQUAL/LESS.
  - `ld`: surface type must be 1D, 2D, 3D or **BUFFER** (not CUBE); filters are forced to nearest
    and all address modes to "zero" - texels off the map or outside the MIP range return 0 in all
    channels (1 in alpha for formats without alpha). Array restrictions are listed only as a
    DevBW-A,B erratum.
  - `resinfo` returns UINT32 only on DevCTG (s.4.8.1.1.2).
  - `sample_b` bias range is [-16.0, +16.0).
  Consequences for Vulkan: (1) `texture*()` on `isampler*`/`usampler*` needs an `ld`-based lowering
  with wrap/mirror/clamp/border handling and nearest-mip selection in the shader, driven by sampler
  state passed as uniforms (Vulkan samplers are not known at pipeline compile time); integer cube
  maps additionally need face selection and a non-CUBE binding of the Gen4 cube layout
  (`isl.c:1865-1874`) because `ld` does not accept SURFTYPE_CUBE. (2) `sampler1DArrayShadow` /
  `sampler2DArrayShadow` need a plain fetch plus a compare in the shader; this is exact for NEAREST,
  and LINEAR filtering is not a mandatory feature of the depth formats (2.4). (3) `imageLoad` on a
  cube-view storage image cannot use `ld` on a CUBE surface either. No such lowerings exist in
  elk/crocus today (`nir_lower_tex` has none for integer `tex` -> `txf`); classification
  **EMULATABLE-ON-GPU, new work, needs hardware** (the hardware may or may not tolerate what the PRM
  forbids - **UNVERIFIED**).
- crocus advertises GLSL 1.40 feature level below Gen6 (`crocus_screen.c:356-357`), but the GL
  version stays at 2.1 because GL 3.0 requires `MaxSamples >= 4` and transform feedback
  (`mesa:src/mesa/main/version.c:273-294`; `mesa:docs/features.txt:39` lists GL 3.0 as "crocus/gen6+").
  This matters: a Vulkan driver would exercise shader features that crocus does not expose as a GL
  version on this hardware. (*Softened in verification:* the original wording "no shipping GL driver
  has ever exposed" is **UNVERIFIED** - crocus may expose individual GL 3.x-era extensions in its
  GL 2.1 context on Gen4, `features.txt` lists several without a generation qualifier, and i965 is no
  longer in this tree to check. `version.c:276` also accepts `FakeSWMSAA` in place of
  `MaxSamples >= 4`; crocus does not set `fake_sw_msaa`.)
- Fine derivatives: `caps->fs_fine_derivative` is `ver >= 7` only (`crocus_screen.c:307-321`), so the
  `dFdxFine`/`dFdyFine` code path (SPIR-V `DerivativeControl` is a mandatory capability: spec 1.1.127
  Appendix A capability table lists it with no enabling feature) is not exercised on Gen4 by crocus
  even though elk has the SIMD8 handling for it (`elk_fs.cpp:4597-4627`). Added in verification.

SPIR-V/GLSL-4.50 items and their status:

| Item | Status | How |
|---|---|---|
| Integer arithmetic, shifts, bit ops, int<->float conversion | NATIVE / lowered | above |
| `texelFetch`, `textureSize`, `textureQueryLevels` | NATIVE | `ld`, `resinfo` (PRM V4 s.4.8.1.4: `ld` accepts 1D/2D/3D/BUFFER surfaces, not CUBE) |
| `textureLod`, `textureGrad`, `textureProj`, shadow samplers | NATIVE for float/normalised formats and non-array shadow | Gen4 message set; shadow filtering per format (shad column) |
| `texture*()` on integer samplers (`isampler*`, `usampler*`) - *row added in verification* | EMULATABLE-ON-GPU | `sample*` messages exclude UINT/SINT formats (PRM V4 s.4.8.1.4); lower to `ld` + address-mode/LOD arithmetic with sampler state in uniforms; cube variants need extra work. Needs hardware |
| Shadow comparison on 1D/2D **array** textures - *row added in verification* | EMULATABLE-ON-GPU | `sample_c` family excludes arrays (PRM V4 s.4.8.1.4); fetch + compare in the shader (compare op from sampler state as uniform) |
| `textureGrad` on shadow samplers | EMULATABLE-ON-GPU | `nir_lower_tex` txd lowering (`elk_nir.c:926,1012`) |
| `textureGather` (basic form is core; only `Offset`/`ConstOffsets` operands are gated by `shaderImageGatherExtended`, `features.adoc` features-shaderImageGatherExtended) | EMULATABLE-ON-GPU | four `ld` fetches with wrap-mode arithmetic in the shader (needs sampler state in the shader key or uniforms); crocus reports 0 gather components below Gen6 (`crocus_screen.c:372-373`) |
| `textureQueryLod` (ImageQuery capability, core) | EMULATABLE-ON-GPU | compute from derivatives and `resinfo`; no hardware message before Gen5 (`crocus_screen.c:300-301`); exactness UNVERIFIED |
| Unnormalised sampler coordinates | EMULATABLE-ON-GPU | scale by 1/size in the shader; the Gen4 SAMPLER_STATE has no non-normalised bit (`crocus_state.c:2377-2379`; `elk_nir.c:1676-1677` lowers rect) |
| Texel offsets -8..7 | NATIVE | message header offsets (PRM V4) |
| Derivatives, fine/coarse | NATIVE (SIMD8) | `elk_fs.cpp:4599-4625` |
| `gl_VertexIndex`, `gl_InstanceIndex` | NATIVE + uniform add | `VFCOMP_STORE_VID` / `STORE_IID` (`gen40.xml:92-101`); base offsets added from pushed constants |
| `gl_FragCoord` (upper-left, half-integer), `gl_FrontFacing`, `gl_PointCoord` | NATIVE | `crocus_screen.c:252-253` |
| Centroid / sample interpolation qualifiers | no-ops without real MSAA | `elk_nir.c:561-564`; revisit under 3.2 |
| `interpolateAt*` (pull model) | optional: all three GLSL.std.450 `InterpolateAt*` functions need the SPIR-V `InterpolationFunction` capability, which is enabled only by `sampleRateShading` (spec 1.1.127 Appendix A capability table; corrected in verification - the first pass said only the sample variants were gated); `min/maxInterpolationOffset` may be 0.0 | not offered while `sampleRateShading` is FALSE; not a blocker |
| 64-bit int/float, 16/8-bit types | optional | not offered |
| Clip/cull distances | optional | not offered initially |

Classification of the shader model as a whole: **NATIVE with lowering**; main risk is untested paths
(integer textures/RTs, `ld`/`resinfo`, large shaders spilling through scratch) on real Gen4.5 silicon.

### 3.5 Uniform buffers, storage buffers, push constants

- Push constants: CURBE (`gen40.xml:781` `CONSTANT_BUFFER`, `:791` `CS_URB_STATE`). NATIVE.
- UBOs: read through binding-table buffer surfaces. crocus limits pre-Gen6 to one constant buffer
  (`crocus_screen.c:169`), which is a driver decision; the read primitives exist (OWord (dual) block
  read, DWord scattered read, `ld` on buffer surfaces; `elk_eu_defines.h:589-599`, `elk_fs.cpp:4590-4595`).
  Twelve UBOs per stage is **NATIVE in principle, UNVERIFIED in practice**.
- Storage buffers: `maxPerStageDescriptorStorageBuffers >= 4` applies to every stage, but without
  `vertexPipelineStoresAndAtomics` / `fragmentStoresAndAtomics` (both optional) all storage variables
  in those stages must be `NonWritable` (`features.adoc`, features-fragmentStoresAndAtomics). So the
  GPU only needs **read-only** SSBO access in VS/FS, which is the same mechanism as UBO pulls; PRM V4
  s.5.10.5 additionally guarantees "Reads to areas outside of the surface return 0", which is helpful
  for `robustBufferAccess`. Buffer surfaces reach exactly 2^27 bytes (`isl.c:418-419`).
  *Caveats added in verification (PRM V4 s.5.10.5, read in full):* (a) the section contradicts
  itself - its first paragraph says out-of-bounds read addresses are "clamped to the nearest edge of
  the surface" and out-of-bounds writes are "undefined", while its "Out-of-Bounds Accesses" paragraph
  says reads return 0 and writes are dropped; treat the return-0 behaviour as **UNVERIFIED** until
  measured. (b) Bounds are checked with "an element size (pitch) of 16 bytes", i.e. at 16-byte
  granularity, not per byte/DWord. (c) Restrictions: SURFTYPE_BUFFER only, untiled, DWord-aligned
  base, and the surface must be in render-cache read/write mode when the render cache is the
  target. (d) "2^27" is isl's limit for raw (1-byte-element) buffers; the hardware limit is 2^27
  *entries* of up to 2048 bytes (PRM V4 SURFACE_STATE Height/Width/Depth/Surface Pitch).
  The simpler and already-used read path is the sampler `ld` on a buffer surface, which elk emits on
  Gen4 for varying pull-constant loads (`elk_fs.cpp:4588-4595`,
  `mesa:src/intel/compiler/elk/elk_fs_generator.cpp:1408-1444`) and which has documented
  zero-on-out-of-range behaviour (PRM V4 s.4.8.1.4).
  Classification: **EMULATABLE-ON-GPU** (read-only), writes/atomics only in compute -> CPU.
  crocus offers no SSBOs below Gen7 (`crocus_screen.c:189-190`), so this is new driver territory.
- GPU-side SSBO *writes* from fragment shaders via DWord Scattered Write are architecturally allowed
  (PRM V4 s.5.10.5) and could enable `fragmentStoresAndAtomics`-less stores later; no Mesa code uses
  this message on Gen4. **UNVERIFIED**, not needed for 1.1.

### 3.6 Storage images and texel buffers

- Storage images: mandatory STORAGE_IMAGE formats are RGBA8 (UNORM/SNORM/UINT/SINT), RGBA16
  (UINT/SINT/SFLOAT), R32/RG32/RGBA32 (UINT/SINT/SFLOAT) (2.4). `imageLoad` in VS/FS maps to `ld`
  (**NATIVE**; R8G8B8A8_SNORM sampling is Y). `imageStore`/atomics have no hardware path (typed
  writes first appear at verx10 = 70 in `isl_format.c`), but are only unavoidable in compute ->
  **CPU-FALLBACK** together with 3.1.
- Uniform texel buffers: crocus disables TBOs below Gen6 (`crocus_screen.c:335`); the hardware reason
  was not established (**UNVERIFIED** whether `ld` on `SURFTYPE_BUFFER` works on Gen4.5).
  *Verification pass:* the G45 PRM documents it - V4 s.4.8.1.4, `ld`: "The Surface Type of the
  associated surface must be SURFTYPE_1D, SURFTYPE_2D, SURFTYPE_3D, or SURFTYPE_BUFFER" (with a
  DevBW/DevCL-only erratum about the lod channel), and elk already issues `ld` against buffer
  surfaces on Gen4 for pull constants (`elk_fs_generator.cpp:1408-1444`). So the native path is
  documented and partly exercised; the reason for the crocus gate is still unknown and typed
  (non-RGBA32F) buffer formats through `ld` are untested - downgraded from "UNVERIFIED" to "documented,
  needs hardware". Regardless,
  a texel buffer can be bound as a linear 2D surface (e.g. 8192 x N) with index-to-(x,y) arithmetic in
  the shader, which covers `maxTexelBufferElements >= 65536` with margin. **EMULATABLE-ON-GPU.**
- Storage texel buffers: reads as above; writes only from compute (CPU).

### 3.7 Draw-time features

| Requirement | Hardware | Class |
|---|---|---|
| Instancing, `firstInstance`, base vertex | `3DPRIMITIVE` has Instance Count, Start Instance Location, Base Vertex Location (`gen45.xml:355-372`); per-instance vertex buffers with step rate (`gen40.xml:473-483`) | NATIVE |
| Primitive restart (0xFFFF / 0xFFFFFFFF) | "Cut Index Enable" in `3DSTATE_INDEX_BUFFER` (`gen40.xml:692-706`) | NATIVE for line strips and triangle strips (list-topology restart is a later optional feature). **Corrected in verification: not native for `TRIANGLE_FAN`** - PRM V2 s.3.3.1 cut-index table: `3DPRIM_TRIFAN  N`, and "it is UNDEFINED to issue a 3DPRIMITIVE with a primitive topology type not supporting a Cut Index" while Cut Index Enable is set; crocus falls back to software restart for fans before Haswell (`crocus_draw.c:77-106`). Vulkan allows restart on fans (Vulkan-Docs `chapters/drawing.adoc`: only "list" topologies are excluded). -> **CPU-FALLBACK** (split the index buffer on the CPU; sync point if the index buffer is GPU-written) or rewrite fan+restart as an indexed triangle list |
| 16- and 32-bit indices | INDEX_WORD / INDEX_DWORD | NATIVE |
| `vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect` (core; `multiDrawIndirect` optional, `maxDrawIndirectCount >= 1`) | No `MI_LOAD_REGISTER_MEM` before Gen7 (first appears in `mesa:src/intel/genxml/gen70.xml:2702`; absent from gen40/45/50/60 XML; *verification:* also absent from the G45 PRM Vol 1b MI command list, which has only `MI_LOAD_REGISTER_IMM`, `MI_STORE_DATA_IMM`, `MI_STORE_DATA_INDEX`, `MI_STORE_REGISTER_MEM`); crocus: `draw_indirect` only for `ver >= 7` (`crocus_screen.c:303-321`). *Correction:* DevCTG does have one indirect draw parameter - `3DPRIMITIVE` DW0 bit 9 "Indirect Vertex Count: If set, the Vertex Count Per Instance field contains the graphics memory address of the DWord containing the vertex count" (PRM V2 s.3.6.1; `gen45.xml:357`; unused by Mesa). It covers `vertexCount`/`indexCount` only, not `instanceCount`, `firstVertex`/`firstIndex`, `vertexOffset` or `firstInstance`, so it does not remove the fallback | **CPU-FALLBACK**: read the parameters on the CPU when building the batch. If the buffer may be written by earlier GPU work in the same submission, split the batch, wait, read, continue. Cost: a possible mid-frame stall; trivial when the buffer is CPU-written |
| Dynamic state (viewport, scissor, line width, depth bias, blend constants, depth bounds*, stencil masks/ref) | state structs re-emitted per draw (`COLOR_CALC_STATE`, `SF_STATE`, `3DSTATE_CONSTANT_COLOR`, `gen40.xml:174-226,613`) | NATIVE (*`depthBounds` optional) |
| Viewport / scissor, negative viewport height (maintenance1) | viewport transform is a driver-supplied matrix (`SF_VIEWPORT`, `gen40.xml:464`); scissor rect in SF | NATIVE |
| Depth range [0,1], upper-left origin | `caps->clip_halfz`, `fs_coord_origin_upper_left` on all gens (`crocus_screen.c:252,268`) | NATIVE |
| `depthClamp` (optional), `depthBiasClamp` (optional) | `depth_clip_disable` cap true (`crocus_screen.c:254`); `3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP` exists (`gen40.xml:684-691`) | NATIVE, offerable |
| Wide lines / large points (optional) | line width to 7.0, point size 255 (`crocus_screen.c:440-444`) | NATIVE, offerable after rule checks |
| `independentBlend` (optional) | One global blend function in `COLOR_CALC_STATE` (`gen40.xml:174-226`); per-RT only blend *enable* and write masks in SURFACE_STATE (`gen45.xml:111-117`, line numbers corrected in verification); crocus `indep_blend_func` only `ver >= 6` (`crocus_screen.c:336`) | Not offered (feature FALSE). Per-attachment write masks/enable still work |
| `dualSrcBlend` (optional) | 1 dual-source target on G4X (`crocus_screen.c:342-344`), with a blend-enable workaround (`crocus_state.c:1564-1567`) | NATIVE, offerable |
| Logic ops (optional) | `COLOR_CALC_STATE` Logic Op Enable/Function | NATIVE, offerable |
| Stencil, two-sided | `COLOR_CALC_STATE` (`gen40.xml:175-195`) | NATIVE |

### 3.8 Multiview (mandatory in 1.1) and layered rendering

- No geometry-shader-less layer selection exists in the hardware pipeline; the Gen4 GS stage is used
  by Mesa only for fixed-function primitive decomposition (`crocus_screen.c:147-150`,
  `mesa:src/intel/compiler/elk/elk_compile_ff_gs.c`), and `geometryShader` is optional anyway.
- Render targets and the depth buffer do have "Minimum Array Element" / "Render Target View Extent"
  (`gen45.xml:142-143,425-426`, second range corrected in verification), so the driver can retarget
  a layer per draw.

Classification: **EMULATABLE-ON-GPU** by draw replication: for each bit in the view mask, rebind the
colour/depth surface states to that layer, push `gl_ViewIndex` as a constant, and re-emit the draw
(up to 6x draw calls and state uploads for 6 views; clears, queries and input attachments must follow
the same loop). hasvk's instancing-based `anv_nir_lower_multiview.c` relies on writing the layer from
the vertex stage, which this hardware cannot do, so it is not directly reusable; v3dv is an in-tree
example of a driver handling multiview on constrained hardware (`mesa:src/broadcom/vulkan/v3dv_cmd_buffer.c`,
mechanism not studied in this pass - **UNVERIFIED** as a template). `maxMultiviewInstanceIndex >=
2^27-1` is unaffected by this approach.

### 3.9 Attachments, input attachments, depth/stencil

- MRT: 8 draw buffers in the compiler, per-RT surface states (`elk_compiler.h:544`,
  `crocus_state.c:5411-5413`). >= 4 required. NATIVE.
- Depth formats: D16, D24X8, D24S8, D32F, D32F_S8X24 enumerated in `3DSTATE_DEPTH_BUFFER`
  (`gen45.xml:390-396`). No HiZ on Gen4 (`isl.c:4025-4027`), depth must be Y-tiled
  (`isl_gfx4.c:52-66`), stencil is always packed with depth.
- Input attachments: implemented as texel fetches of the attachment (`ld`) with a render-cache flush
  at subpass boundaries. Colour and depth reads are straightforward. **Stencil reads**: crocus refuses
  stencil texturing before Haswell (`crocus_formats.c:453-460`) although isl lists
  `X24_TYPELESS_G8_UINT` as sampleable everywhere (`isl_format.c:178`) and crocus has Gen<6 swizzle
  handling for it (`crocus_state.c:2717-2720`). Contradictory evidence -> **needs hardware**; fallback
  is to alias the D24S8 surface as a 32-bit UINT texture and extract the top byte in the shader
  (**EMULATABLE-ON-GPU**).
- Cube maps: Gen4 lays cube faces out like 3D surfaces (`isl.c:1865-1874`) and crocus needs a
  per-face surface adjustment when rendering to them (`crocus_state.c:5018,5103`). Seamless filtering
  uses `TEXCOORDMODE_CUBE` (`gen40.xml:102-109`; `crocus_state.c:2642-2652`), but PRM V4 s.4.2.4.6
  warns "some artifacts at cube corners may still be present" -> Vulkan's corner rule may not be met
  exactly (**conformance risk, needs hardware**).
  *Design risk added in verification (inference from `isl.c:1862-1877`, not confirmed on hardware):*
  on Gen4 a surface created with cube usage gets `ISL_DIM_LAYOUT_GFX4_3D`, every other 1D/2D surface
  `ISL_DIM_LAYOUT_GFX4_2D`. Vulkan lets one `CUBE_COMPATIBLE` image be viewed both as a cube and as a
  2D / 2D-array image, so one of the two view kinds cannot be bound directly as a multi-layer
  surface whichever layout is chosen; single-slice views can use the X/Y-offset path crocus uses for
  rendering (`crocus_state.c:5018`), multi-layer sampling views need emulation or a shadow copy.
  **UNVERIFIED** how best to resolve; belongs in the image-layout design.
- `imageCubeArray`: optional, not offered (`crocus_screen.c:330`, Gen6+).
- Border colours: Gen4 border colour state is float (`crocus_state.c:2577-2578`;
  PRM V4: "In DX10/OGL mode, the format of the border color is R32G32B32A32_FLOAT"). The six standard
  Vulkan border colours include integer variants for integer textures - behaviour with UINT/SINT
  formats is **UNVERIFIED**; shader-side border emulation is the fallback.

### 3.10 Queries

| Query | Hardware | Class |
|---|---|---|
| Occlusion (precise optional) | `PIPE_CONTROL` post-sync "Write PS Depth Count" (`gen45.xml:470-475`; PRM V2 s.2.8.3.1.1: "can be used to implement an (API/DDI) Occlusion Query") | NATIVE |
| Timestamp (support is reported per queue family via `timestampValidBits`, may be 0) | `PIPE_CONTROL` "Write Timestamp"; `timestamp_frequency = 12500000` (`intel_device_info.c:156`); crocus enables `query_timestamp` only `ver >= 6` (`crocus_screen.c:334`) for reasons not established | NATIVE in principle, **UNVERIFIED** |
| Pipeline statistics (optional) | statistics registers + `MI_STORE_REGISTER_MEM` (`gen40.xml:838-846`), `3DSTATE_VF_STATISTICS` | offerable later |
| `vkCmdCopyQueryPoolResults` | no GPU arithmetic (`MI_MATH` absent) | **CPU-FALLBACK** with a sync point |

### 3.11 Copies, blits, resolves, clears

- BLT engine commands exist (`XY_SRC_COPY_BLT`, `XY_COLOR_BLT`, `gen40.xml:923-996`) for linear/X-tiled
  colour copies; scaled/filtered blits and format conversions go through the 3D pipeline (crocus uses
  BLORP on all generations). NATIVE.
- Depth/stencil buffer<->image copies and stencil-only transfers on Y-tiled packed D24S8:
  **CPU-FALLBACK** (map + software de-tiling) or render-based paths; cost is a sync point.
  Whether the Gen4.5 BLT engine can touch Y-tiled surfaces is **UNVERIFIED**.
- Resolve: only meaningful with 3.2; a 2x2 box-filter draw.
- 3D-image blits and 2D(-array) views of 3D images for rendering (maintenance1): per-slice render
  targets via Minimum Array Element / X-Y offsets (`gen45.xml:142-146`). EMULATABLE-ON-GPU.

### 3.12 robustBufferAccess (mandatory)

- Vertex fetch: PRM V2 (vertex buffer state): "If an index value outside of the range [0,Max Index] is
  used to access this vertex buffer, the value 0 is returned." Index buffer has an explicit ending
  address (`gen40.xml:704-705`). NATIVE.
  *Caveat added in verification (PRM V2 s.3.4.2, Max Index):* "If zero, bounds checking is disabled
  ... The smallest vertex buffer that can be bounds-checked is a 2-entry buffer", so a binding whose
  valid range is a single element is not protected by the hardware and needs a driver-side guard.
- UBO/SSBO/texel-buffer reads on the GPU: surface-bounded; scattered reads out of bounds return 0
  (PRM V4 s.5.10.5 - but see the contradiction and 16-byte granularity noted in 3.5), `ld` out of
  range returns 0 by sampler definition (**UNVERIFIED** for Gen4.5; *verification:* documented for
  the G45 in PRM V4 s.4.8.1.4 - `ld` uses address mode "zero", "any texel off the map or outside the
  MIP range of the surface has a value of zero in all channels, except for surface formats without
  an alpha channel, which will return a value of one in the alpha channel"; hardware check still
  open).
  Where emulation aliases buffers as 2D textures, explicit clamping must be inserted
  (`mesa:src/compiler/nir/nir_lower_robust_access.c` exists for this).
- CPU compute path: bounds checks in generated code.
- crocus only claims `robust_buffer_access_behavior` on Haswell (`crocus_screen.c:323-324`), so this is
  not validated on Gen4 by any existing driver. Class: **EMULATABLE (GPU clamps + CPU checks)**.

### 3.13 API-only 1.1 content

maintenance1-3, bind_memory2, descriptor update templates, device groups, GPDP2,
get_memory_requirements2, dedicated allocation, external-* capability queries, sampler YCbCr
conversion entry points (feature FALSE), protected memory (FALSE): all are software in the Vulkan
runtime layer and largely provided by Mesa's common Vulkan runtime (`mesa:src/vulkan/runtime/`).
**NATIVE (software), no hardware gap.** One hardware-adjacent limit: `maxMemoryAllocationSize >= 2^30`
(maintenance3) - reportable, but Gen4 has only a global GTT (no per-process address space), so
actually binding a 1 GiB object for GPU use depends on the GTT size reported by i915
(**UNVERIFIED, needs hardware**).

---

## 4. Classification table

Legend: NATIVE = hardware does it (possibly with ordinary driver work); EMU-GPU = emulatable on the
GPU by lowering/multi-pass; CPU = CPU fallback; IMPOSSIBLE = cannot be made to work at all.

| # | Requirement | Mandatory in 1.1? | Class | Mechanism | Cost / risk |
|---|---|---|---|---|---|
| 1 | Vertex + fragment shading, flow control, integers | yes | NATIVE | elk vec4/FS backends for Gen4 | untested corners on real hardware |
| 2 | Compute pipelines, dispatch, dispatch indirect | yes | **CPU** | LLVM JIT (llvmpipe-style) on shared UMA memory | sync stalls; ULV CPU speed; de-tiling |
| 3 | Subgroups (BASIC, compute) | yes | CPU | follows #2 | none |
| 4 | Storage buffer read in VS/FS | yes | EMU-GPU | buffer surfaces + data-port/`ld` reads | new on this hardware in Mesa |
| 5 | Storage buffer write / atomics | compute only | CPU | follows #2 | - |
| 6 | Storage image load in VS/FS | yes | NATIVE | `ld` | - |
| 7 | Storage image store / atomics | compute only | CPU | follows #2; linear or de-tiled images | sync |
| 8 | Uniform / storage texel buffers (65536 elements) | yes | EMU-GPU (reads), CPU (writes) | alias as linear 2D surface or buffer-surface `ld` | hardware reason for crocus gate unknown |
| 9 | 12 UBOs per stage, 128-byte push constants | yes | NATIVE | binding table + CURBE | driver work |
| 10 | 16 samplers + 16 sampled images per stage, separate sampler/image | yes | NATIVE | 16-entry sampler table, binding table | VS texturing on Gen4.5 unverified |
| 11 | Mandatory uncompressed formats incl. integer and float32 RTs | yes | NATIVE (render, `ld`, float/normalised sampling) | isl table | needs device confirmation |
| 11a | `texture*()` on integer formats (*added in verification*) | yes | **EMU-GPU** | `ld` + shader address-mode/LOD logic; `sample*` excludes UINT/SINT (PRM V4 s.4.8.1.4) | new lowering; cube variants; needs hardware |
| 11b | Shadow compare on array depth textures (*added in verification*) | yes | **EMU-GPU** | fetch + shader compare; `sample_c` excludes arrays (PRM V4 s.4.8.1.4) | exact for NEAREST only |
| 12 | BC1-BC5 | part of #13 | NATIVE | sampler | BC4/5 SNORM to confirm |
| 13 | Full BC family (BC6H, BC7) | one family required | **CPU** | decode at upload, shadow copy | memory, upload time |
| 14 | 4x MSAA colour/depth/stencil/sampled/no-attachment | yes | **EMU-GPU** (SSAA) | 2x2 supersampled surfaces + shader-side mask/coverage/resolve | 4x fill and memory; exactness risk |
| 15 | Max sizes: 4096 2D/cube, 256 3D, 256 layers, 4096 FB | yes | NATIVE | 8192 / 2048 / 512 | with #14, MSAA FB limited to 4096 |
| 16 | >= 4 colour attachments | yes | NATIVE | 8 | - |
| 17 | Independent blend | optional | not offered | single global blend func | - |
| 18 | sRGB sampling/rendering/blending | yes (formats) | NATIVE | isl table | - |
| 19 | Depth D16, D24 or D32F, D24S8 or D32FS8 | yes | NATIVE | 3DSTATE_DEPTH_BUFFER formats | Y-tiled only, packed stencil |
| 20 | Stencil read via input attachment | yes (implicitly) | EMU-GPU | alias surface as UINT | needs hardware |
| 21 | Shadow samplers, LOD/grad/proj, texel offsets | yes | NATIVE (non-array shadow, non-integer formats; see 11a/11b) | Gen4 sampler messages | grad+shadow lowered |
| 22 | `textureGather` (basic) | yes | EMU-GPU | 4x `ld` + wrap logic | shader size; cube/shadow variants |
| 23 | `textureQueryLod` | yes | EMU-GPU | derivative math | exactness |
| 24 | Unnormalised coordinates | yes | EMU-GPU | shader scale | - |
| 25 | Cube maps, seamless edges | yes | NATIVE (edges), risk at corners | TEXCOORDMODE_CUBE | PRM admits corner artefacts |
| 26 | Anisotropy (optional), LOD bias >= 2 | bias yes | NATIVE | 16:1, s4.6 bias | - |
| 27 | Instancing, base vertex/instance, primitive restart, 32-bit indices | yes | NATIVE, except restart on triangle fans (*corrected in verification*) | 3DPRIMITIVE / VB / IB state | - |
| 27a | Primitive restart with `TRIANGLE_FAN` (*added in verification*) | yes | **CPU** | cut index unsupported for TRIFAN (PRM V2 s.3.3.1; `crocus_draw.c:77-106`); split or rewrite the index buffer | sync if GPU-written |
| 27b | Vertex binding stride of exactly 2048 (*added in verification*) | yes (Required Limit) | CPU / EMU | Buffer Pitch range [0,2047] (PRM V2 s.3.4.2); re-pack or fetch in the vertex shader | rare |
| 28 | Indirect draws | yes | **CPU** | read parameters at batch build; split batch if GPU-written (only the vertex count can be hardware-indirect on DevCTG, PRM V2 s.3.6.1) | possible stall |
| 29 | Occlusion queries | yes | NATIVE | PS_DEPTH_COUNT | - |
| 30 | Timestamp queries | reportable as unsupported | NATIVE (unverified) | PIPE_CONTROL timestamp | - |
| 31 | Copy query results to buffer | yes | CPU | wait + memcpy | stall |
| 32 | Viewport/scissor, negative height, [0,1] depth, upper-left origin | yes | NATIVE | SF/CLIP state | - |
| 33 | Multiview, 6 views | yes (1.1) | EMU-GPU | per-view draw replication with layer rebind | up to 6x draw overhead |
| 34 | Layered framebuffers (256 layers) without GS | yes (limit) | EMU-GPU | per-layer rebind for clears/multiview; no gl_Layer since GS is optional | - |
| 35 | Blit / copy / clear | yes | NATIVE + CPU for D/S buffer copies | BLT, BLORP, CPU de-tile | - |
| 36 | robustBufferAccess | yes | EMU-GPU + CPU | native VB clamp, surface bounds, NIR clamps | unvalidated |
| 37 | maintenance1-3, GPDP2, templates, device groups, etc. | yes | NATIVE (software) | Mesa Vulkan runtime | - |
| 38 | Geometry/tessellation, sample-rate shading, sparse, 64-bit, clip/cull distance, multi-viewport, cube arrays, fragment stores | optional | not offered | - | - |
| - | Anything strictly impossible | - | **none identified** | - | - |

---

## 5. Verdict

**Is a conformant Vulkan 1.1 feasible?**

- *In the letter of the specification*: yes, in principle. No mandatory requirement was found that
  cannot be met by some combination of native hardware paths, shader lowering, multi-pass GPU
  emulation and CPU execution on shared memory. The specification does not say which processor runs a
  shader.
- *As a GPU-only driver*: no. Compute pipelines, BC6H/BC7 and indirect-draw parameter loading cannot
  be done by this GPU with any known technique, and true multisampling does not exist.
  (*Verification note:* "indirect-draw parameter loading" is exact for everything except the vertex
  count, which DevCTG can read from memory - PRM V2 s.3.6.1. Triangle-fan primitive restart joins
  this list - PRM V2 s.3.3.1.)
- *As a practical conformance submission*: unlikely in the near term. The hybrid needs (a) a CPU
  compute backend with correct GPU<->CPU synchronisation for every resource type, (b) a supersampling
  MSAA emulation that satisfies CTS rasterisation, coverage, interpolation and resolve tests, (c) a
  large body of first-time bring-up on hardware paths no shipping driver exercises on Gen4.5 (integer
  textures and render targets, `ld`/`resinfo`, many buffer surfaces, SSBO reads), and (d) completing a
  full CTS run on a dual-core 1.86 GHz machine with a 10-EU GPU. Formal conformance additionally
  requires Khronos adopter status and a submission; that is outside the technical scope.

**Recommended framing**: "hardware-accelerated graphics subset + CPU compute, reporting Vulkan 1.1",
developed against the CTS as a measuring stick, with conformance as a long-range goal rather than a
promise. A defensible intermediate step is to report 1.0 until multiview and the 1.1 API surface pass.

**Smallest CPU-emulated set**

1. Compute pipelines (dispatch, dispatch-indirect), including every storage buffer/image/texel-buffer
   write and atomic, and subgroup operations.
2. BC6H / BC7 decode (or, alternatively, the whole ETC2/EAC family - larger and less useful on desktop
   content, so BC is the better family to complete).
3. Indirect draw parameter readback.
4. `vkCmdCopyQueryPoolResults` and other "GPU arithmetic on memory" operations.
5. Depth/stencil <-> buffer transfers on Y-tiled packed surfaces (unless a render-based path proves
   sufficient).
6. (*Added in verification*) Index-buffer rewriting for primitive restart on triangle fans, and
   vertex re-packing for a binding stride of exactly 2048.

**Kept on the GPU by emulation**: 4x MSAA (supersampling), multiview (draw replication), read-only
SSBOs, texel buffers, `textureGather`, `textureQueryLod`, unnormalised coordinates, stencil input
attachments, robust buffer access clamps; (*added in verification*) `texture*()` on integer formats
via `ld`, and shadow comparison on array textures.

---

## 6. Open questions / needs hardware

1. **Integer formats on real Gen4.5**: do `*_UINT/_SINT` sampling (`ld` and filtered-nearest) and
   integer render targets work as the isl table and PRM V4 s.4.7.2.1.1 claim? No shipping driver
   exposes them on this device. Includes integer border colours.
   *Sharpened in verification:* PRM V4 s.4.8.1.4 says the `sample*` messages must not be used with
   UINT/SINT formats at all, so "filtered-nearest" sampling of integer textures is documented as
   unsupported; the hardware question is now (a) does `ld` return correct UINT32/SINT32 data for
   every mandatory integer format, and (b) what does `sample` actually do on an integer surface
   (works / garbage / hang) - (b) decides whether the `ld`-based lowering of 3.4 can be skipped.
   Same test session: `sample_c` on 2D-array depth surfaces (documented as unsupported).
2. **Float32 render targets and blending** (`R32_FLOAT`, `R32G32_FLOAT`, `R32G32B32A32_FLOAT`; 128 bpp
   must be X-tiled/linear): confirm on hardware.
3. **BC4_SNORM / BC5_SNORM** support on G4X (PRM table extraction ambiguous; isl says yes).
   *Verification:* reading-order extraction of the PRM table shows both as supported for sampling
   and filtering (3.3); only the hardware check remains.
4. **Texture buffers**: why does crocus gate TBOs at Gen6 (`crocus_screen.c:335`)? Does `ld` on
   `SURFTYPE_BUFFER` work on Gen4.5, or is the 2D-alias approach required? *Verification:* the PRM
   documents `ld` on SURFTYPE_BUFFER for the G45 and elk uses it on Gen4 for pull constants (3.6);
   the reason for the crocus gate is still unknown.
5. **Vertex-stage texturing** on Gen4.5 through the vec4 backend with 16 samplers - works in practice?
6. **Number of buffer surfaces per stage**: 12 UBO + 4 SSBO + 16 textures + attachments in one binding
   table; any Gen4.5 binding-table or URB/CURBE limits that bite (URB size is 384, `intel_device_info.c:153-155`)?
7. **DWord Scattered Read/Write from WM/VS threads** (PRM V4 s.5.10.5): usable for SSBO reads with
   per-channel offsets? Performance versus `ld`-based pulls? Render-cache read/write mode implications.
8. **Stencil sampling** of packed D24S8 (`X24_TYPELESS_G8_UINT`) on Gen4.5: crocus and isl disagree.
9. **Cube corner filtering** versus the Vulkan rule (PRM admits corner artefacts).
10. **Supersampling-as-MSAA and the CTS**: which multisample test groups would fail (coverage with
    non-standard sample locations, alpha-to-coverage, interpolation at centre versus sample, line
    rasterisation)? Requires a prototype.
11. **Media ("general purpose") pipeline as a GPU compute path** for barrier-free kernels: worth it at
    all on 10 EUs versus a Penryn JIT? Requires measurement.
12. **GTT size and `maxMemoryAllocationSize`**: what aperture/GTT size does i915 report on the X200s
    (kernel 6.8.12), and can a 2^30-byte allocation be bound? Related: with 3.7 GB RAM, what heap size
    is sane to report?
13. **`maxVertexInputBindingStride >= 2048`** versus the 11-bit Buffer Pitch field (max 2047,
    `gen40.xml:474`; PRM range to be re-read). If the hardware maximum is 2047 (or 2048 via a special
    encoding), a stride of exactly 2048 needs a CPU re-pack fallback. Small, but a literal Required
    Limit. *Resolved on paper in verification:* PRM V2 s.3.4.2 gives "Format: U11 count of Bytes,
    Range: [0,2047] Bytes" with no special encoding, so the fallback is required. Only the choice of
    fallback (CPU re-pack versus fetching that binding from a buffer surface in the vertex shader)
    is open.
14. **Sub-pixel / sub-texel / mipmap precision bits and guardband extents** on Gen4.5 (required: 4/4/4
    and viewportBoundsRange +-8192). *Partly resolved in verification:* sub-pixel precision is 4 or
    8 bits and screen-space X/Y are clamped to [-8K,8K) (PRM V2 s.7.3.8). Sub-texel and mipmap
    precision remain open, as does the interaction of the [-8K,8K) range with 2x supersampled
    render targets (an 8192-wide physical target uses the whole positive half of that range, leaving
    no guardband on the right/bottom).
15. **Timestamp queries**: is `PIPE_CONTROL` Write Timestamp reliable on G4X (crocus enables timestamp
    queries only on Gen6+)?
16. **BLT engine and Y-tiled surfaces** on Gen4.5.
17. **Kernel side**: i915 on Gen4 uses relocations and a single global GTT with no hardware contexts;
    implications for multiple VkDevices/queues and for the CPU-fallback sync points (belongs to the
    kernel-interface research topic).
18. **Windows 7**: not analysed here; the hardware gap is identical, the driver model is not.
19. (*Added in verification*) **Primitive restart with triangle fans**: confirm the PRM / crocus
    position that cut index cannot be used with `3DPRIM_TRIFAN` on Gen4.5 and pick the fallback.
20. (*Added in verification*) **`CUBE_COMPATIBLE` images viewed as 2D arrays** given the two
    different Gen4 layouts (`isl.c:1862-1877`).
21. (*Added in verification*) **`3DPRIMITIVE` Indirect Vertex Count** (DevCTG, PRM V2 s.3.6.1): does
    it work on the X200s, and is it worth using for the count-only case?
22. (*Added in verification*) **DWord Scattered Read out-of-bounds behaviour**: PRM V4 s.5.10.5
    states both "clamped to the nearest edge" and "return 0"; measure before relying on it for
    `robustBufferAccess`.

---

## 7. Sources

### Vulkan specification (fetched 2026-11-22)

- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/limits.adoc` - Required
  Limits table (`limits-required`).
- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/features.adoc` - feature
  descriptions (stores-and-atomics, gather-extended, multiview, compression features).
- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/formats.adoc` - Required
  Format Support tables and footnotes.
- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/devsandqueues.adoc` -
  graphics+compute queue family rule.
- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/primsrast.adoc` - Sample
  Shading ("at least ... times per fragment").
- `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/fragops.adoc` - downloaded,
  not quoted.
- `https://registry.khronos.org/vulkan/specs/1.1/html/vkspec.html` - rendered spec (serves "Vulkan
  1.4.369 - A Specification (with all registered extensions)"); used for the generated Feature
  Requirements list, which is not present in the adoc sources.
- `https://docs.vulkan.org/spec/latest/chapters/limits.html` - attempted, HTTP 403; not used.

### Intel documentation (fetched 2026-11-22)

- `https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/g45-chipset.html`
  - index page listing the G45 PRM volumes.
- `https://cdrdv2.intel.com/v1/dl/getcontent/691004` - G45: Volume 1a Graphics Core, Revision 2.0a.
- `https://cdrdv2.intel.com/v1/dl/getcontent/691012` - G45: Volume 2: 3D/Media, Revision 2.0a
  (vertex buffer Max Index behaviour; s.2.8.3 PIPE_CONTROL / PS_DEPTH_COUNT; s.10.1 media pipeline).
- `https://cdrdv2.intel.com/v1/dl/getcontent/691014` - G45: Volume 4: Subsystem and Cores, Revision
  2.0a (s.4.2.4.6 TEXCOORDMODE_CUBE; s.4.7.2.1.1 Surface Formats; SURFACE_STATE field ranges; sampler
  messages `ld`/`resinfo`/offsets; s.5.10.1.2 and s.5.10.5 data port).
- `https://cdrdv2.intel.com/v1/dl/getcontent/691013` - G45 Volume 3 (registers): listed on the index
  page, not downloaded.
- `https://www.x.org/docs/intel/` (-> `https://xorg.freedesktop.org/docs/intel/`) - attempted; blocked
  by an anti-bot challenge (HTTP 418/403). Not used. Search results indicate it mirrors the same PRMs
  (e.g. `G45/Vol_1a_G45_core_updated.pdf`), **UNVERIFIED**.

### Mesa source (`third_party/mesa`, read-only)

- `src/intel/dev/intel_device_info.c` (g4x device info, lines 140-158)
- `src/gallium/drivers/crocus/crocus_screen.c` (caps, lines 138-448)
- `src/gallium/drivers/crocus/crocus_formats.c` (format support, lines 344-585)
- `src/gallium/drivers/crocus/crocus_state.c` (Gen4 state paths; lines cited inline)
- `src/gallium/drivers/crocus/crocus_context.h`, `crocus_resource.h`
- `src/intel/isl/isl_format.c` (format capability table, lines 61-379)
- `src/intel/isl/isl_gfx4.c`, `src/intel/isl/isl.c`
- `src/intel/genxml/gen40.xml`, `src/intel/genxml/gen45.xml`, `gen70.xml` (first MI_LOAD_REGISTER_MEM)
- `src/intel/compiler/elk/elk_eu_defines.h`, `elk_fs.cpp`, `elk_fs_generator.cpp`, `elk_nir.c`,
  `elk_compiler.c`, `elk_compiler.h`, `elk_vec4_nir.cpp`, `elk_lower_logical_sends.cpp`
- `src/intel/vulkan_hasvk/anv_device.c`, `anv_nir_lower_multiview.c` (Gen7/8 precedent; device gate at
  line 1603 accepts only ver 7-8)
- `src/gallium/frontends/lavapipe/lvp_device.c` (CPU Vulkan precedent, conformance version)
- `src/mesa/main/version.c` (GL 3.0 requirements), `docs/features.txt`
- `src/util/format/u_format_bptc.c`, `u_format_etc.c`; `src/vulkan/runtime/vk_texcompress_etc2.c`,
  `vk_texcompress_astc.c`; `src/compiler/nir/nir_lower_robust_access.c`, `nir_lower_multiview.c`,
  `nir_lower_tex.c`; `src/broadcom/vulkan/v3dv_cmd_buffer.c`

### Web search (context only, not relied on for claims)

- `https://lists.freedesktop.org/archives/mesa-dev/2021-July/225445.html` - crocus on GM45 thread
  (title seen in search results; body not fetched).
- `https://www.phoronix.com/review/intel_g45_dump` - G45 documentation release (title only).

---

## Verification log (independent pass)

Date: 2026-11-22. Scope: adversarial re-check of the load-bearing claims above against primary
sources. Edits made by this pass are marked inline with "verification" in italics; nothing correct
was removed.

### How the sources were opened

- **Mesa**: every `mesa:` path/line cited above was re-read in `third_party/mesa` (VERSION
  `27.0.0-devel`). Files: `crocus_screen.c`, `crocus_formats.c`, `crocus_state.c`, `crocus_draw.c`,
  `isl_format.c`, `isl_gfx4.c`, `isl.c`, `intel_device_info.c`, `genxml/gen40.xml`, `gen45.xml`,
  `gen50.xml`, `gen60.xml`, `gen70.xml`, `gen75.xml`, `elk_eu_defines.h`, `elk_fs.cpp`,
  `elk_fs_generator.cpp`, `elk_nir.c`, `elk_compiler.c`, `elk_compiler.h`, `elk_vec4_nir.cpp`,
  `vulkan_hasvk/anv_device.c`, `anv_formats.c`, `anv_nir_lower_multiview.c`, `lvp_device.c`,
  `mesa/main/version.c`, `docs/features.txt`, `include/pci_ids/crocus_pci_ids.h`.
- **Intel PRM**: the local copies in `reference/intel-prm-g45/` (`Vol_1a_G45_core_updated.pdf`,
  `Vol_1b_G45_core.pdf`, `Vol_2_G45_3dmedia.pdf`, `Vol_4_G45_subsystem.pdf`; title pages say
  "Revision 2.0a") were converted with `pdftotext -layout` and, for tables, `pdftotext -raw`
  (reading order), then searched. The four `cdrdv2.intel.com/v1/dl/getcontent/6910{04,12,13,14}`
  URLs in section 7 were fetched: all return HTTP 200 `application/pdf` with byte sizes identical to
  the local Vol 1a / Vol 2 / Vol 3 / Vol 4 files. The intel.com index page returned HTTP 403 to a
  scripted fetch and was **not** verified. PDF page rendering was not available, so table cells
  were checked by mark count per row, not by column position.
- **Vulkan**: fetched from `raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/`:
  `chapters/{limits,features,formats,devsandqueues,primsrast,fragops,shaders,interfaces,drawing}.adoc`
  and `xml/vk.xml` (`VK_HEADER_VERSION` 369). Cross-checked against the local 1.1-era PDF
  `reference/khronos/vkspec-1.1.127-core.pdf` where its text extraction was usable.
  `https://registry.khronos.org/vulkan/specs/1.1/html/vkspec.html` answers HTTP 301 to
  `.../specs/latest/html/vkspec.html` (so "serves 1.4.369" is accurate, via redirect).
- **Not checked**: Linux kernel source (no claim in this document's key list depends on it; open
  question 17 is untouched), the Windows 7 side, anything requiring the laptop.

### Verdicts on the key claims

| # | Claim | Outcome | Evidence |
|---|---|---|---|
| 1 | Mandatory features are only `robustBufferAccess` (1.0) and `multiview` (1.1) plus two conditional items | **Confirmed** | `vk.xml` `<feature name="VK_VERSION_1_0">` requires only `robustBufferAccess`; `VK_VERSION_1_1` requires `multiview`, and `storageBuffer16BitAccess` / `shaderDrawParameters` only under `depends=` conditions. Spec 1.1.127 s.30.1 "Feature Requirements": "robustBufferAccess; multiview, if Vulkan 1.1 is supported. All other features defined in the Specification are optional." `samplerYcbcrConversion` and `variablePointers*` first become required in the `VK_VERSION_1_4` block |
| 2 | 4x multisampling mandatory through Required Limits | **Confirmed** | `limits.adoc` table `limits-required`: the four `framebuffer*SampleCounts` and `sampledImage{Color,Depth,Stencil}SampleCounts` rows are `(VK_SAMPLE_COUNT_1_BIT \| VK_SAMPLE_COUNT_4_BIT)`, min; `sampledImageIntegerSampleCounts` and (under 1.2) `framebufferIntegerColorSampleCounts` are 1 only |
| 3 | Gen4/Gen5 have no MSAA | **Confirmed** | `isl_gfx4.c:33`; `crocus_formats.c:435-443`; PRM V4 SURFACE_STATE DW4 "6:4 Number of Multisamples. Reserved : MBZ". No occurrence of "multisampl" anywhere else in PRM V2/V4 text |
| 4 | Compute pipelines mandatory | **Confirmed** | `devsandqueues.adoc:1510-1513` (graphics implies a graphics+compute family); `limits-required` compute rows 16384 / (65535,65535,65535) / 128 / (128,128,64); `subgroupSupportedStages` >= COMPUTE, `subgroupSupportedOperations` >= BASIC, `subgroupSize` 1/4 |
| 5 | No GPGPU pipeline; VS+FS only below Gen6; media pipeline not concurrent and lacks atomics | **Confirmed** (barrier / shared-memory absence is by absence of any such mechanism in the PRM text searched, not by an explicit statement) | `crocus_screen.c:147-150,203-204,311-321`; `GPGPU_WALKER` first in `gen70.xml:1334`; PRM V2 s.10.1 both quotes verbatim; PRM V4 s.5.10.1.1.2 DevCTG data-port message list has no atomic message |
| 6 | Every mandatory uncompressed format feature is hardware-supported per isl | **Corrected** | The isl rows and the Vulkan tables were re-read and match as cited, and PRM row mark-counts agree with isl. But PRM V4 s.4.8.1.4 excludes UINT/SINT formats from all `sample*` messages (only `ld`), and excludes arrays from `sample_c`; `B4G4R4A4_UNORM_PACK16` maps to the isl format only with a shader swizzle (`anv_formats.c:532-538`). See 2.4 qualification and 3.4 |
| 7 | One compressed family mandatory; BC6H/BC7 need Gen7 | **Confirmed** | `formats.adoc` BC/ETC2/ASTC table footnotes ("all the formats in at least one of"); `isl_format.c:273-280,293-294,300-303,310-316,331-334,337-364`. BC4/BC5 SNORM now also confirmed against the PRM table |
| 8 | Indirect draws cannot be executed natively | **Corrected** (conclusion unchanged) | `MI_LOAD_REGISTER_MEM` only from `gen70.xml:2702` and absent from the G45 PRM Vol 1a opcode table / Vol 1b MI chapter; `crocus_screen.c:303-321`. However PRM V2 s.3.6.1 documents "Indirect Vertex Count" for DevCTG (`gen45.xml:357`): the vertex count, and only that, can be read from memory |
| 9 | Storage buffers/images may be read-only in VS/FS | **Confirmed** | `features.adoc:492-506` (both features: variables "must be decorated with the NonWritable decoration" when not enabled) |
| 10 | DWord Scattered Read/Write, OOB reads return 0, 2^27-byte buffers | **Corrected** | Message exists (`elk_eu_defines.h:593,599,620`; PRM V4 s.5.10.5) and the "return 0 / dropped" sentence is verbatim, but the same section also says OOB reads are clamped and OOB writes undefined, bounds use a 16-byte element size, and the hardware limit is 2^27 entries (isl's `1ull << 27` at `isl.c:419` is its raw-buffer limit). See 3.5 |
| 11 | Size limits 8192 / 2048 / 512 / 8 | **Confirmed** (citation off by one line) | `gen45.xml:133-134,141`; PRM V4 SURFACE_STATE Width/Height [0,8191], 3D [0,2047], Depth [0,511]; `crocus_screen.c:345-351`; `elk_compiler.h:544` |
| 12 | Gen4 sampler message set; no gather4 / LOD query | **Confirmed**, with restrictions the first pass missed | `elk_eu_defines.h:519-553`; `elk_fs.cpp:4680-4688`; PRM V4 s.4.8.1.2 offsets "Format is S3 2's complement" (= [-8,7]), "Must be zero if the Surface Type is SURFTYPE_CUBE or SURFTYPE_BUFFER"; `crocus_screen.c:300-301,372-373`. Restrictions: 3.4 |
| 13 | Global blend function, per-RT enable/write mask only; dual-source on G4X | **Confirmed** (citation off by one line) | `gen40.xml:174-226`; `gen45.xml:111-117`; `crocus_screen.c:336,342-344`; `crocus_state.c:1564-1567` |
| 14 | Spec permits supersampling-style MSAA emulation in principle | **Confirmed** | `primsrast.adoc` Sample Shading (conditional on sample shading), plus `fragops.adoc` "at least one fragment shader must be executed" and `shaders.adoc` "implementation-defined position within the fragment area"; `limits-required` `standardSampleLocations` implementation-dependent. CTS behaviour unverifiable here |
| 15 | No upstream Vulkan driver for this hardware; crocus Gen4 stuck at GL 2.1 | **Confirmed** | `anv_device.c:1603` (`intel_get_device_info_from_fd(fd, &devinfo, 7, 8)`); `version.c:273-294` (`MaxSamples >= 4 \|\| FakeSWMSAA`, `EXT_transform_feedback` among the GL 3.0 conditions); `crocus_screen.c:350` (no stream output buffers below Gen6); `features.txt:39`. Whether those are the *only* missing GL 3.0 conditions on Gen4 was not established |

### Errors and omissions found beyond the key claims

1. **Integer-format sampling** is not native on the G45 per the PRM (V4 s.4.8.1.4); the first pass
   listed it as "none"/NATIVE. Largest new item. Fixed in 1, 2.4, 3.4, 4 (row 11a), 6.
2. **Shadow comparison on array textures** not supported by `sample_c` per the same PRM section.
   Fixed in 2.4, 3.4, 4 (row 11b).
3. **Primitive restart on triangle fans** is not supported by the hardware cut index (PRM V2 s.3.3.1
   table; `crocus_draw.c:77-106`); the first pass listed primitive restart as NATIVE. Fixed in 1,
   3.7, 4 (row 27a), 5, 6.
4. **`3DPRIMITIVE` Indirect Vertex Count** exists on DevCTG; "no way to load draw parameters from
   memory" was too strong. Fixed in 1, 3.7, 4, 5.
5. **Buffer Pitch range** is confirmed as [0,2047] (PRM V2 s.3.4.2): the open question is closed on
   paper and `maxVertexInputBindingStride = 2048` needs a fallback. Fixed in 2.3, 4 (row 27b), 6.
6. **DWord Scattered Read**: PRM text self-contradictory on out-of-bounds behaviour; 16-byte bounds
   granularity. Fixed in 3.5, 3.12, 6.
7. **`maxTexelBufferElements` row**: buffer-surface size bits were described as "Width 13 + Height
   13 + Depth[26:20]" (33 bits); the PRM split is Width[6:0], Height[19:7], Depth[26:20] (27 bits).
   Fixed in 2.3.
8. **`interpolateAt*`**: all three functions are gated by `sampleRateShading`
   (`InterpolationFunction` capability), not only the sample variants. Fixed in 3.4.
9. **`B4G4R4A4_UNORM_PACK16`** needs a shader swizzle; the isl format of the same name is Vulkan's
   A4R4G4B4. Fixed in 2.4.
10. **Vertex-fetch robustness**: Max Index = 0 disables bounds checking (PRM V2 s.3.4.2). Added to
    3.12.
11. **Sub-pixel precision** was marked UNVERIFIED but is documented (4 or 8 bits, PRM V2 s.7.3.8),
    together with the [-8K,8K) screen-space clamp that interacts with 2x supersampling. Fixed in
    2.3, 6.
12. **`ld` on SURFTYPE_BUFFER** and **`ld` out-of-range = 0** were marked UNVERIFIED but are
    documented for the G45 (PRM V4 s.4.8.1.4) and the former is used by elk on Gen4. Fixed in 3.6,
    3.12, 6.
13. **Cube layout versus `CUBE_COMPATIBLE` 2D-array views** (`isl.c:1862-1877`): new design risk,
    added to 3.9 and 6 as UNVERIFIED.
14. **Line-number slips** (content correct): `gen45.xml:132-133` -> `133-134`; `110-116` ->
    `111-117`; `187-196` -> `191-200`; `424-425` -> `425-426`; hasvk `anv_device.c:364-368` ->
    `366-369`; `elk_fs.cpp:4553` is a `verx10 == 40` test, not a G45 path. PRM section for the
    sampler return format is s.4.8.1.1 (DevCTG: s.4.8.1.1.2), not s.4.7.2.1.1.
15. **Overstated sentence** "no shipping GL driver has ever exposed [these shader features] on this
    hardware": softened to UNVERIFIED in 3.4.
16. **R8G8B8A8_SNORM** mandatory features also include STORAGE_IMAGE and STORAGE_TEXEL_BUFFER
    (`formats.adoc`, 4-byte table); the 2.4 row omitted them (3.6 had them). Fixed in 2.4.

### Checked and found correct without change

`intel_device_info.c:140-158` (G4X: 10 EUs x 5 threads, URB 384, timestamp 12.5 MHz); PCI id
`0x2a42` -> `g4x` (`crocus_pci_ids.h:8`); `isl_gfx4.c:52-83` (Y-tiled depth, packed stencil, 128 bpp
not Y-tiled); `isl.c:4025-4027` (no HiZ before Gen5); all `crocus_screen.c` cap lines cited in 2.3,
3.4-3.12; `crocus_formats.c:453-460,475-477,521-523`; `crocus_state.c:1564-1567,2377-2379,2577-2578,
2642-2652,2717-2720,5018,5103,5411-5413`; `elk_nir.c:561-573,926,1012,1652,1676-1677`;
`elk_compiler.c:89,99-105`; `elk_fs.cpp:4588-4627,6744-6749`; `lvp_device.c:1124-1129` (1.3.1.1);
`gen40.xml` struct/instruction lines cited in 3.5, 3.7, 3.10, 3.11; PRM quotes for
TEXCOORDMODE_CUBE (V4 s.4.2.4.6), border colour format, 14 mip levels / 8192, Sampler Index U4
[0,15], PS_DEPTH_COUNT (V2 s.2.8.3.1.1), vertex-buffer Max Index, media pipeline (V2 s.10.1);
SPIR-V capabilities `ImageQuery`, `DerivativeControl`, `SampledBuffer`, `ImageBuffer`,
`InputAttachment` listed with no enabling feature in spec 1.1.127 Appendix A (so mandatory);
`shaderImageGatherExtended` gating only `Offset`/`ConstOffsets` (`features.adoc:522-534`).

### Still unverified after this pass

Everything already tagged UNVERIFIED / "needs hardware" in sections 2-6 that is not listed above as
resolved, in particular: real-hardware behaviour of integer textures and render targets, float32
render targets, the supersampling emulation against the CTS, cube-corner filtering, stencil
sampling, timestamp queries, BLT on Y-tiled surfaces, GTT size, sub-texel and mipmap precision
bits, v3dv as a multiview template, and the intel.com PRM index page (HTTP 403).
