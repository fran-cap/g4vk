# M5b design: CPU compute, storage reads in VS/FS, 4x MSAA (2026-11-23)

Status: design only, nothing built. Produced by a design pass over the Mesa tree at the pinned
commit; file references are relative to `third_party/mesa`. Items marked UNVERIFIED were not
checked in source or on hardware. CTS group names were recalled, not read.

Order of work: command-buffer segments (shared with indirect draws) -> compute -> SSBO/image reads
in VS/FS -> image shadows and storage formats -> MSAA.

## 1. Compute on the CPU: embedded llvmpipe

Decision: create an llvmpipe screen and context inside the driver and drive them through
`pipe_context`. softpipe sits behind the same glue as a fallback (`G4VK_CPU=softpipe`). A NIR
interpreter in the driver was rejected (3-4k lines, 50-100x slower, softpipe already is the safety net).

- Entry points: `llvmpipe_create_screen(sw_winsys*)` (lp_screen.c:1041), `create_compute_state`
  with NIR (lp_state_cs.c:999-1031), `set_constant_buffer`, `set_shader_buffers`,
  `set_sampler_views`, `bind_sampler_states`, `set_shader_images`, `launch_grid` (:1761-1800).
- Use the flat GL-style slots (16 cbufs, 32 SSBOs, 128 textures, 32 samplers, 64 images), not
  lavapipe's descriptor-handle scheme. `g4vk_nir_lower.c` already flattens (set, binding, element).
  Push constants = cbuf 0.
- Buffers: `resource_from_user_memory` on `PIPE_BUFFER` stores the pointer (lp_texture.c:897-922),
  so SSBOs wrap the BO map without a copy; UBOs can use `pipe_constant_buffer.user_buffer`.
- Images: always shadowed. Create an llvmpipe texture, copy needed levels/layers in with
  `isl_memcpy_tiled_to_linear`, copy written images back after the dispatch. Cache per image with a
  dirty serial bumped by every GPU segment that writes it. UNVERIFIED: tiled memcpy on ver 4,
  D24S8 bit order mapping.
- Lowering order: copy lvp_pipeline.c:528-604 (shared vars via `nir_lower_vars_to_explicit_types`
  + `nir_lower_explicit_io(nir_var_mem_shared)`). Barriers use llvmpipe coroutines; SSBO, shared and
  image atomics exist (lp_bld_nir_soa.c:5159-5194).
- Subgroup size becomes 4 (SSE vector width / 32), stages COMPUTE only, BASIC ops.
- Dispatch base -> `pipe_grid_info.grid_base`; indirect reads three dwords from the BO map at
  execute time.
- Memory model: spirv_to_nir implements VulkanMemoryModel and DeviceScope. On the CPU all three
  feature bits can be true. First check that the generated capability table enables them on a 1.1
  device through the extension (UNVERIFIED). VS/FS need a pass deleting memory-only barriers.
- Build: `-Dgallium-drivers=crocus,llvmpipe -Dllvm=enabled` is already set. `subdir('intel')`
  runs before `subdir('gallium')`, so the wiring patch moves the `vulkan_gen4` subdir to
  `src/meson.build` after the gallium block, and the driver links `libgallium`, `libws_null`,
  `driver_llvmpipe`, `dep_llvm` (as targets/lavapipe/meson.build does). Link closure UNVERIFIED.

### Ordering with the GPU (segments)

- A command buffer is an ordered list of segments: `GPU {batch BOs}` or `CPU {job}`.
- A split emits `MI_FLUSH` + `MI_BATCH_BUFFER_END`, invalidates emitted state, appends the job and
  starts a new batch that re-emits state.
- A job is `{execute, destroy}` with everything resolved at record time (shader ref,
  push-constant copy, flat binding list holding references).
- Submit loop: GPU segment -> execbuf; CPU segment -> `I915_GEM_WAIT` on the previous batch BO,
  then execute. Wait fences go on the first execbuf, signal fences on the last; a leading or
  trailing CPU segment is bracketed by a trivial batch so the kernel still signals every syncobj.
  Job failure -> `vk_queue_set_lost`.
- Runs in the thread calling `vkQueueSubmit` (IMMEDIATE submit mode). A submit thread is a later
  optimisation.
- Coherency: keep WC-only maps; GPU idle + `MI_FLUSH` before CPU reads, `sfence` after CPU
  writes. No `SET_DOMAIN`, no WB maps. Later: per-BO malloc shadows to avoid slow WC reads.

Steps and gates:
1. Meson move, link, screen/context at device init. `api.device_init.*`, valgrind under the shim.
2. Segments with a no-op job. `synchronization.basic.*`, 1000x `api.smoke.triangle`.
3. Dispatch with UBO/SSBO/push constants. `api.smoke.compute`, `compute.pipeline.basic.*`, `ssbo.*`.
4. Indirect/base dispatch, shared memory, barriers, atomics. `compute.*indirect_dispatch*`,
   `glsl.atomic_operations.*`, `memory_model.*`.
5. Image shadows, storage image formats, texel buffers. `image.*`, compute `texture.*` cases.
6. Subgroups, softpipe fallback, BO shadows. `subgroups.basic.compute.*`.

## 2. Storage buffers and images in VS/FS: read-only on the GPU

`vertexPipelineStoresAndAtomics` and `fragmentStoresAndAtomics` stay false, so only loads,
`OpArrayLength` and `imageSize` are required. elk has no SSBO or image support below ver 7
(asserts at elk_fs_nir.cpp:5220, 5259, 4489), so lower in NIR before elk:

- `load_ssbo` -> `load_ubo` on a second buffer SURFACE_STATE for the same BO (existing pull path).
- `get_ssbo_size` -> CURBE param.
- `image_deref_load` -> `txf` on a sampled-view SURFACE_STATE; `image_deref_size` -> `txs`.
- Storage and uniform texel buffers -> `txf` on SURFTYPE_BUFFER.
- Stores and atomics in VS/FS: pipeline creation fails.
- Raise the 31-entry binding-table cap (up to 44 needed; index is 8 bits).

Open: bit-exactness of integer patterns read through a FLOAT buffer surface (try a UINT surface);
`imageLoad` on cube views (2D binding of the cube layout, late step); VS `ld` on array layers
(pre-Ironlake erratum, needs a hardware test).

Gates: failing `binding_model.descriptor_update.*`, `ssbo.layout.*` vertex/fragment,
`binding_model.shader_access.*storage*`, `*texel_buffer*`.

## 3. 4x MSAA: ordered-grid supersampling

One 2W x 2H single-sample surface; sample `s` of pixel (x, y) is texel (2x + (s&1), 2y + (s>>1)).
Rendering at more than 4096 logical pixels is impossible (hardware limit 8192).

Ruling on limits: report `maxImageDimension2D` = 4096 (the 1.1 minimum) if
`api.info.image_format_properties` does not accept a smaller `maxExtent` for 4-sample images.

- Draw state for 4-sample passes: viewport and scissor x2, line width and point size x2,
  depth-bias slope x2.
- FS lowering (`g4vk_nir_lower_msaa.c`, FS variant key): sample id from physical `gl_FragCoord`
  parity; logical `gl_FragCoord.xy`; derivatives x2 and +1 LOD bias; `gl_SampleMaskIn = 1 << sid`;
  `gl_SampleMask`, pipeline sample mask and alpha-to-coverage become `discard`; `txf_ms` -> `txf`
  at the sample texel.
- Resolve (`genX_resolve.c`): draw with 4 `txf` + average; integer formats take sample 0.
- Claims: sample counts 1|4; `standardSampleLocations`, `sampleRateShading`, `alphaToOne`,
  `shaderStorageImageMultisample` false.

Expected fidelity: sample positions are each 0.125 px off the standard ones and every pixel is
shaded four times. Coverage, sample mask, alpha-to-coverage, resolve and per-sample depth/stencil
should pass; multisampled lines and exact single-evaluation references are the likely failures.

Steps and gates: image layout and `txf_ms` (`texture.multisample.*`); scaled draw state
(`pipeline.monolithic.multisample.raster_samples.*`); resolve (`api.copy_and_blit.core.resolve_image.*`);
sample mask and alpha-to-coverage; lines and points (`rasterization.primitives_multisample_4_bit.*`).

Risks: 4x fill cost on 10 EUs, memory (a 4096x4096 RGBA8 target is 256 MiB), guardband with
doubled viewport bounds.
