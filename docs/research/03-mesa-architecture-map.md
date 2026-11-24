# 03 - Mesa architecture map for a Gen4.5 (GM45 / GMA 4500MHD) Vulkan driver

Research pass, code-reading only. No driver code written.

- Mesa tree read: `third_party/mesa`, version `27.0.0-devel` (`VERSION`), HEAD `bb986060e01093a611b962b32fcc90b8d961b706` (commit date 2026-11-22).
- All paths below are relative to `third_party/mesa/` unless stated otherwise. `file:N` means line N in that checkout.
- Anything marked **UNVERIFIED** was not confirmed against source or a fetched document in this pass.
- No web sources were fetched for this document by the original author; every claim is backed by the local Mesa checkout or is marked UNVERIFIED.
- An independent verification pass (2026-11-22) re-opened the cited files and additionally fetched Linux v6.8.12 i915 sources, the Vulkan specification sources and Ubuntu 22.04 package pages. Its corrections are applied inline (tagged "verification pass") and summarised in the "Verification log (independent pass)" section at the end.

---

## 1. Bottom line

1. **Everything below the Vulkan API layer already exists in Mesa main for G4X and is still built.** Device info (`src/intel/dev/intel_device_info.c:140-158`, PCI `0x2a42` in `include/pci_ids/crocus_pci_ids.h:8`), genxml (`gen40.xml` + `gen45.xml`), ISL (`isl_gfx4.c`, per-gen libs), the ELK compiler (vec4 VS, scalar FS, fixed-function clip/SF/ff_gs kernels), blorp-on-ELK, the batch decoder, and a complete Gen4 state emitter inside crocus (`crocus_state.c`, 9,326 lines).
2. **hasvk cannot simply be "extended downward".** It hard-limits to gen 7-8 at probe time (`anv_device.c:1603`, `intel_get_device_info_from_fd(fd, &devinfo, 7, 8)`), builds per-gen libs only for 70/75/80 (`vulkan_hasvk/meson.build:101-103`), and its entire draw/pipeline path is written against Gen7+ `3DSTATE_*` packets (per-stage `3DSTATE_VS/HS/DS/GS/PS/SBE/CONSTANT_*`, `3DSTATE_URB_VS`, `GPGPU_WALKER`), none of which exist on Gen4, where state is delivered through indirect *unit state objects* (`VS_STATE`, `GS_STATE`, `CLIP_STATE`, `SF_STATE`, `WM_STATE`, `COLOR_CALC_STATE`) referenced by `3DSTATE_PIPELINED_POINTERS`, plus `URB_FENCE`, `CS_URB_STATE` and `CONSTANT_BUFFER` (CURBE).
3. **hasvk does still contain a working relocation (non-softpin) execbuf path** (`anv_device.c:1689`: `use_relocations = ver < 8 || CHV`), so it is a valid *reference* for a relocation-based Vulkan batch/BO/state-pool design. That is the most valuable thing to take from it.
4. **Recommended shape: a new driver directory inside a Mesa fork** (e.g. `src/intel/vulkan_gen4/`), built on the common Vulkan runtime + WSI, using ELK for codegen, ISL for surfaces, genxml gen40/45 for packing, and `crocus_state.c` as the reference for Gen4 state emission. Out-of-tree is not practical because none of the needed libraries (vulkan runtime, ELK, ISL, genxml headers) are installed or have stable APIs; they are internal static libraries.
5. **Hard architectural gaps that the Mesa code makes explicit** (these decide whether "Vulkan 1.1" is reachable at all, independent of driver structure):
   - ELK asserts `devinfo->ver >= 7` for compute shaders (`elk_fs.cpp:6247`), SSBO load/store (`elk_fs_nir.cpp:5220`, `5259`), shared/scratch memory. Vulkan 1.0 core requires compute pipelines and storage buffers. Gen4 has no GPGPU pipeline in genxml (`gen40.xml`/`gen45.xml` contain no `MEDIA_VFE_STATE`/`GPGPU_WALKER`).
     - Verification pass, spec side (Vulkan-Docs `main`, fetched 2026-11-22): `chapters/devsandqueues.adoc` - "If an implementation exposes any queue family that supports graphics operations, at least one queue family of at least one physical device exposed by the implementation must support both graphics and compute operations"; `chapters/limits.adoc` required-limits table - `maxPerStageDescriptorStorageBuffers` >= 4, `maxDescriptorSetStorageBuffers` >= 24, and also **`maxPerStageDescriptorStorageImages` >= 4** (storage images are a third mandatory item with no Gen4 path: ISL typed read/write is gen7+, section 2.3).
     - Verification pass, compiler side: the vec4 backend used for the Gen4 VS is equally closed - `elk_vec4_nir.cpp:461-462` and `:523-524` are `assert(devinfo->ver == 7)` for `store_ssbo`/`load_ssbo`.
   - ISL: no MSAA on Gen4/5 (`isl_gfx4.c:33-36`), no HiZ before Gen5 (`isl.c:4025-4027`), no separate stencil (`isl_gfx4.c:50`).
   - crocus on Gen<6 exposes only VS+FS (`crocus_screen.c:147-150`), 1 viewport (`:368`), no geometry shaders, no transform feedback, GLSL 1.40 (`:356-357`), max 2D texture 8192 (`:346`).
   - `vk_meta` buffer copy/fill and several image-copy paths are compute-shader based (`vk_meta_copy_fill_update.c:2470`, `2698`), so a Gen4 driver cannot take those for free.
6. **Build facts that matter for the X200 target (Ubuntu 22.04):** Meson `>= 1.7.0` (`meson.build:9`), Python `>= 3.10` with `mako >= 0.8`, `yaml`, and `packaging` (`meson.build:1160-1173`, `1189`), libdrm `>= 2.4.109` (`meson.build:779`). Building **crocus or hasvk drags in LLVM/Clang >= 15 + SPIRV-LLVM-Translator + SPIRV-Tools >= 2024.1** because blorp's shaders are now OpenCL C compiled by `mesa_clc` (`meson.build:1028-1049`, `2033-2034`, `2128`; `src/intel/blorp/meson.build:8-28`). A new driver that does not link blorp needs none of that: ELK, ISL, genxml and the Vulkan runtime have no LLVM/CLC dependency. No Rust is needed for any Intel component (`meson.build:937-943`).
7. **Upstream policy signal:** Mesa ships `AGENTS.md`/`CLAUDE.md` forbidding AI agents from opening MRs or commenting upstream and requiring `Generated-by: LLM` / `Assisted-by: LLM` trailers (`AGENTS.md:3-9`; `docs/submittingpatches.rst:46-99`). Treat this project as a fork that is not headed upstream unless the human owner decides otherwise and does the upstream communication personally.

---

## 2. What in Mesa main still supports Gen4 / Gen4.5

### 2.1 Device info (`src/intel/dev`)

| Fact | Evidence |
|---|---|
| PCI 0x2a42 = "Mobile Intel GM45 Express Chipset", family `g4x`, codename CTG | `include/pci_ids/crocus_pci_ids.h:8` |
| Name map `"g4x" -> 0x2a42` (usable with `INTEL_DEVID_OVERRIDE`-style tooling and `intel_stub_gpu -p g4x`) | `src/intel/dev/intel_device_info.c:53` |
| `intel_device_info_g4x`: `.ver = 4`, `.verx10 = 45`, `.has_pln = true`, `.platform = INTEL_PLATFORM_G4X`, 10 EUs x 5 threads, `max_vs_threads = 32`, `max_gs_threads = 2`, `max_wm_threads = 50`, `urb.size = 384`, `timestamp_frequency = 12500000` | `src/intel/dev/intel_device_info.c:140-158` |
| Original 965 (`i965`, verx10 = 40 implied) is a separate entry: 8 EUs x 4 threads, URB 256, no PLN | `src/intel/dev/intel_device_info.c:122-138` |
| Kernel-queried fields (aperture size, GTT size, tiling uAPI, mmap-offset version, context isolation) are filled at runtime | `src/intel/dev/i915/intel_device_info.c:521-538` |

No `has_llc`, HiZ, 64-bit, or PPGTT flags are set in the static g4x entry (all default to false/zero).

### 2.2 genxml (`src/intel/genxml`)

- `gen40.xml` (1,012 lines, `<genxml name="BRW" gen="4">`) and `gen45.xml` (507 lines, `<genxml name="CTG" gen="4.5">`, which starts with `<import name="gen40.xml" />`) are in the build list (`src/intel/genxml/meson.build:4-19`).
- `gen45.xml` overrides: `CLIP_STATE`, `GS_STATE`, `RENDER_SURFACE_STATE`, `SAMPLER_STATE`, `SF_STATE`, `WM_STATE`, `3DPRIMITIVE`, `3DSTATE_AA_LINE_PARAMETERS`, `3DSTATE_DEPTH_BUFFER`, `3DSTATE_LINE_STIPPLE`, `3DSTATE_VF_STATISTICS`, `PIPELINE_SELECT`, `PIPE_CONTROL`, `URB_FENCE`. (Verification pass: `3DSTATE_AA_LINE_PARAMETERS` is an addition, not an override - it does not exist in `gen40.xml`.)
- `gen40.xml` defines the full Gen4 command set: unit states `VS_STATE`, `GS_STATE`, `CLIP_STATE`, `SF_STATE`, `WM_STATE`, `COLOR_CALC_STATE`, `CC_VIEWPORT`, `SF_VIEWPORT`, `CLIP_VIEWPORT`, `SCISSOR_RECT`, `SAMPLER_STATE`, `SAMPLER_BORDER_COLOR_STATE`, `RENDER_SURFACE_STATE`, `VERTEX_BUFFER_STATE`, `VERTEX_ELEMENT_STATE`; commands `3DSTATE_PIPELINED_POINTERS`, `3DSTATE_BINDING_TABLE_POINTERS`, `URB_FENCE`, `CS_URB_STATE`, `CONSTANT_BUFFER`, `STATE_BASE_ADDRESS`, `STATE_SIP`, `PIPELINE_SELECT`, `PIPE_CONTROL`, `MI_FLUSH`, `3DSTATE_DEPTH_BUFFER`, `3DSTATE_DRAWING_RECTANGLE`, `3DSTATE_CONSTANT_COLOR`, `3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP`, `3DSTATE_INDEX_BUFFER`, `3DSTATE_VERTEX_BUFFERS`, `3DSTATE_VERTEX_ELEMENTS`, `3DSTATE_VF_STATISTICS`, line/poly stipple, and the BLT engine commands `XY_COLOR_BLT`, `XY_SETUP_BLT`, `XY_SRC_COPY_BLT`, `XY_TEXT_IMMEDIATE_BLT`.
- There is **no** media/GPGPU pipeline (`MEDIA_VFE_STATE`, `MEDIA_OBJECT`, `GPGPU_WALKER`) in gen40/gen45 XML.
- Verification pass: the `XY_*` commands are declared `engine="render"` in `gen40.xml` (`:923`, `:970`, `:996`). Gen4 has no separate blitter ring; "BLT engine" below means 2D BLT commands submitted on the render ring (Linux v6.8.12 `i915_pci.c` `gm45_info`: `platform_engine_mask = BIT(RCS0) | BIT(VCS0)`; crocus submits with `I915_EXEC_RENDER`, `crocus_batch.c:876`).
- Pack headers are selected with `-DGFX_VERx10=40` / `45` (`genxml/genX_pack.h:31-33`, `genxml/gen_macros.h:62-65`).

### 2.3 ISL (`src/intel/isl`)

- Per-gen libraries are built for `40, 50, 60, 70, 75, 80, ...` - there is no separate `45` library (`src/intel/isl/meson.build:52-56`). Dispatch maps verx10 == 45 to the **gfx5** surface-state code: "G45 surface state is the same as gfx5" (`isl.c:4400-4406`).
- `isl_gfx4.c` (120 lines) provides:
  - MSAA: "Gfx4 and Gfx5 do not support MSAA", layout forced to `ISL_MSAA_LAYOUT_NONE` (`isl_gfx4.c:28-38`).
  - Tiling filter: depth/stencil must be Y-tiled (`:50-65`), display surfaces only linear or X (`:67-70`), 128-bpp render targets may not be Y-tiled (`:74-82`), no separate stencil (`assert(!dev->use_separate_stencil)`, `:50`).
  - Image alignment fixed at 4x2 for uncompressed formats, not programmable (`:95-119`).
- Gen4 cube maps use the 3D-style layout `ISL_DIM_LAYOUT_GFX4_3D` (`isl.c:1872-1873`); everything else 2D uses `ISL_DIM_LAYOUT_GFX4_2D` (`:1875`).
- HiZ: "HiZ support does not exist prior to Gfx5" (`isl.c:4025-4027`).
- Format table (`isl_format.c`, columns `smpl filt shad CK RT AB VB SO color TW TR ccs_e TA`, value = minimum verx10, `Y` = all gens, `x` = never). Relevant rows for verx10 = 45:
  - `B8G8R8A8_UNORM` (`:153`), `R8G8B8A8_UNORM` (`:160`), sRGB variants (`:154`, `:161`), `R10G10B10A2_UNORM` (`:156`), `R16G16B16A16_FLOAT` (`:131`), `R11G11B10_FLOAT` (`:172`), `B5G6R5` (`:203`): sample + filter + render + blend on all gens.
  - `R16G16B16A16_UNORM`, `R16G16_UNORM`, `R16_UNORM`: alpha blend needs verx10 >= 45, so available on G4X (`:127`, `:165`, `:213`).
  - 32-bit float (`R32G32B32A32_FLOAT`, `R32G32_FLOAT`, `R32_FLOAT`) and depth formats (`R24_UNORM_X8_TYPELESS`, `R32_FLOAT_X8X24_TYPELESS`): **linear filtering requires verx10 >= 50**, i.e. not on G4X (`:108`, `:132`, `:136`, `:176`, `:177`; verification pass: the original citation `:118` was wrong - that line is `R64G64_PASSTHRU`; `R32G32B32A32_FLOAT` is `:108`). crocus papers over this for GL ("I said them, but I lied them", `crocus_formats.c:530-535`).
  - Integer formats (`R8G8B8A8_UINT`, `R32_UINT`, ...) are listed as sample/render capable on all gens (`:164`, `:174-175`); whether G4X silicon really handles them correctly under Vulkan semantics is **UNVERIFIED** (crocus only exposes GL 2.1/GLSL 1.40 on Gen4, which exercises few of them).
  - Typed write/read (storage images): minimum 70 for every format - never on Gen4.
  - BC1-5: sampling on all gens (`:273-277`); BC6H/BC7: gen7+ (`:300-303`); ETC2: gen8+ (`:311`).
  - `B8G8R8X8_UNORM` is not renderable before gen8 (`:186`) - relevant for X11 swapchain format choice.

### 2.4 ELK compiler (`src/intel/compiler/elk`)

ELK is the Gen4-Gen8 fork of the Intel backend (option text: "Build ELK compiler (used for Gfx8 and earlier)", `meson.options:737-743`). 91,309 lines (c/cpp/h/py counted by script), 93,964 including the `.y/.l` assembler grammar.

Stages relevant to Gen4:

| Stage | Entry point | Backend on Gen4 | Evidence |
|---|---|---|---|
| Vertex shader | `elk_compile_vs` (`elk_compiler.h:1393`) | **vec4** backend. `scalar_stage[i] = ver >= 8 \|\| FRAGMENT \|\| COMPUTE` | `elk_compiler.c:34-38`; vec4 reg set allocated for `ver < 8` (`:27-28`) |
| Fragment shader | `elk_compile_fs` (`elk_compiler.h:1517`) | scalar FS backend (SIMD8/16). Pre-Ironlake: exactly one dispatch width is emitted, the widest available ("the PS had a single shader offset with a jump table ... We've never implemented that") | `elk_fs.cpp:6739-6749` |
| Clipper kernel | `elk_compile_clip` (`elk_compiler.h:1485`) | Fixed-function EU program generated from a key + VUE map; sources `elk_clip_tri.c`, `elk_clip_line.c`, `elk_clip_point.c`, `elk_clip_unfilled.c`, `elk_clip_util.c`, `elk_compile_clip.c` | header comment `elk_compiler.h:1476-1484` |
| Strips-and-fans (SF) kernel | `elk_compile_sf` (`elk_compiler.h:1469`) | Fixed-function EU program doing attribute setup/interpolation coefficients | `elk_compiler.h:1460-1468`, `elk_compile_sf.c:786` |
| "ff_gs" kernel | `elk_compile_ff_gs_prog` (`elk_compiler.h:1547`) | Fixed-function GS used on Gen4/5 for primitive decomposition (quads, etc.) and on Gen6 for transform feedback | `elk_compile_ff_gs.c:539`; crocus use `crocus_program.c:2320-2372`, gated `ver <= 6` at `:2468-2472` |
| Geometry / tess / compute | `elk_compile_gs/tcs/tes/cs` | Not usable on Gen4: `run_cs` asserts `ver >= 7` (`elk_fs.cpp:6247`) | |

Other Gen4-specific compiler facts:

- `compiler->has_negative_rhw_bug = devinfo->verx10 == 40` - the original-965 clip bug workaround does **not** apply to G4X (`elk_compiler.c:32`).
- No 3-source instructions before Gen6: `lower_flrp32 = ver < 6`, no fused multiply-add (`elk_compiler.c:86-94`).
- No bitfield extract/insert, `find_lsb`, `ifind_msb`, `bitfield_reverse` natively before Gen7 - all lowered in NIR (`elk_compiler.c:99-105`).
- UBO reads work on Gen4 through pull-constant loads: `ELK_FS_OPCODE_UNIFORM_PULL_CONSTANT_LOAD` and `ELK_FS_OPCODE_VARYING_PULL_CONSTANT_LOAD_GFX4` (`elk_fs_generator.cpp:1383`, `1404`, `1956-1965`).
- SSBO load/store, shared memory, scratch: `assert(devinfo->ver >= 7)` (`elk_fs_nir.cpp:5220`, `5259`, `3991`, `4037`, `5449`, `5497`). Verification pass: the vec4 backend (the Gen4 VS path) asserts `devinfo->ver == 7` for SSBO store/load (`elk_vec4_nir.cpp:461-462`, `523-524`), so neither backend has a Gen4 SSBO path.
- Non-G4X Gen4 has an extra FS codegen quirk (`elk_fs_generator.cpp:267`: `ver == 4 && platform != G4X`), i.e. G4X is the "better" Gen4.
- Standalone tools `elk_asm` and `elk_disasm` are built by `src/intel/compiler/elk/meson.build:199`, `:237`, and there is a unit-test binary (`:152`).
- ELK consumes NIR, and hasvk feeds it SPIR-V-derived NIR via `spirv_to_nir` (`vulkan_hasvk/anv_pipeline.c:62`), so the SPIR-V -> NIR -> ELK path is exercised in-tree, but only for gen7/8 hardware. **Whether the vec4 and Gen4 FS paths cope with Vulkan-flavoured NIR (e.g. `load_ubo` with descriptor-set lowering, integer-heavy code, `gl_VertexIndex`/`gl_InstanceIndex`) is UNVERIFIED** - the vec4 backend is exercised by hasvk on gen7 (VS is vec4 for `ver < 8`), which is encouraging, but the Gen4 generator paths are not.

### 2.5 crocus (`src/gallium/drivers/crocus`)

29,568 lines. Per-gen libs for `40, 45, 50, 60, 70, 75, 80` compiled from `crocus_blorp.c`, `crocus_query.c`, `crocus_state.c`, `crocus_blt.c` with `-DGFX_VERx10=NN` (`crocus/meson.build:39-51`).

Gen4 behaviour confirmed in source:

- **Relocations, not softpin**: `struct drm_i915_gem_relocation_entry` lists per batch, separate *command* and *state* buffers each with their own reloc list (`crocus_batch.c:178-183`, `227-228`, `376-450`).
- **Kernel GEM context is created unconditionally**, on every gen: `batch->hw_ctx_id = crocus_create_hw_context(...)`, `assert(batch->hw_ctx_id)` (`crocus_batch.c:209-210`; `crocus_bufmgr.c:1553-1559`). So the i915 context ioctl is expected to succeed on Gen4. Whether the kernel actually saves/restores render state on Gen4 is **UNVERIFIED** here; crocus does not rely on it - every new batch resets dirty state (`crocus_batch.c:524-525`, `batch_reset_dirty`) and re-emits `STATE_BASE_ADDRESS`.
  - Verification pass (kernel source, Linux v6.8.12, `drivers/gpu/drm/i915`): confirmed at source level. `gt/intel_engine_cs.c:306-322` returns a non-zero render context size for `GRAPHICS_VER` 4 and 5 (read from the `CXT_SIZE` register), which sets `has_logical_contexts` (`:557`); `gem/i915_gem_context.c:2274` only rejects context creation when that flag is false. `gt/intel_ring_submission.c:579-586` allocates a per-context state object when `context_size` is non-zero and `:937-952` emits `MI_SET_CONTEXT` on a context switch. So on GM45 the kernel does create GEM contexts and does issue hardware context save/restore between them. Still **UNVERIFIED on hardware**: which 3D state the GM45 context image actually covers.
- **Shader stages**: only VS and FS on `ver < 6` (`crocus_screen.c:147-150`).
- **Unit-state emission** (the reference for a Vulkan Gen4 backend), all in `crocus_state.c`:
  - URB: `crocus_calculate_urb_fence` (`:700`), `crocus_upload_urb_fence` (`:795`, includes the "URB_FENCE must not cross a 64byte cacheline" erratum at `:813`), `CS_URB_STATE` (`:7581`).
  - CURBE / push constants: `gen4_upload_curbe` (`:964`), `CONSTANT_BUFFER` (`:1021`).
  - `3DSTATE_PIPELINED_POINTERS` (`:382`), `3DSTATE_BINDING_TABLE_POINTERS` (single packet for all stages, `:6343-6347`).
  - `CLIP_STATE` (`:6665`), `VS_STATE` (`:6782`), `GS_STATE` (`:6864`), `SF_STATE` (`:7070`), `WM_STATE` (`:7181`), `COLOR_CALC_STATE` (`:6220-6232`), `CC_VIEWPORT`/`SF_VIEWPORT`/`CLIP_VIEWPORT` (`:5919-6052`), `3DSTATE_CONSTANT_COLOR` (`:6280`).
  - Fixed-function program selection: `CROCUS_DIRTY_GEN4_CLIP_PROG`, `CROCUS_DIRTY_GEN4_SF_PROG`, `CROCUS_DIRTY_GEN4_FF_GS_PROG` (`crocus_program.c:2468-2480`), compiled via `elk_compile_clip` (`:2045`), `elk_compile_sf` (`:2199`), `elk_compile_ff_gs_prog` (`:2292`).
- **Limits on Gen4** (`crocus_screen.c`): 1 constant buffer per stage (`:169`), 1 viewport (`:368`), 16 varyings (`:402`), 2D textures 8192 (`:346`), 512 array layers (`:351`), no stream-out (`:350`), no GS (`:369`), dual-source blend and framebuffer fetch only on verx10 >= 45 (`:342-344`), user clip planes: cap expression `verx10 < 45 ? 6 : 1` with comment "defaults to MAX (8)" (`:359`) - read as 6 planes on original 965 and the gallium default maximum (8) on G4X; the "1 means default max" interpretation comes from the inline comment only and the gallium cap definition was not read (**UNVERIFIED**). Verification pass: now confirmed - `docs/gallium/screen.rst:613-614` defines `pipe_caps.clip_planes` as "0 denotes none, 1 denotes MAX_CLIP_PLANES. > 1 overrides MAX".
- `docs/features.txt` lists crocus full-GL-version support as `crocus/gen6+` for GL 3.0-3.3 and `gen7+`/`gen7.5+` above (`:39`, `:72`, `:85`, `:100`, `:114`...). Gen4/5 are therefore GL 2.1-class in crocus.
- TODO file: `crocus_todo.txt` lists "Gen4: rgb32 issue".

**Blorp on Gen4 - the "ver >= 6 only?" question, verified:** crocus **does** use blorp on Gen4/5, but not for everything:

- `crocus_blorp.c:46-50` includes `blorp/blorp_genX_exec_elk.h` and, for `GFX_VER <= 5`, `gen4_blorp_exec.h` (190 lines), which supplies driver-side emitters for Gen4 unit states (`blorp_emit_vs_state`, ... using `batch->ice->urb`).
- `blorp_genX_exec_elk.h` has explicit `GFX_VER == 4` / `GFX_VER <= 5` branches (`:425`, `:543-594`, `:1462`), and `blorp_elk.c:187-250` compiles an SF program through `elk_compile_sf` for `ver < 6` (`blorp_elk.c:45`, `:366`).
- Blits/copies on `ver <= 5` first try the **BLT engine** (`vtbl.blit_blt`, `copy_region_blt`: `crocus_blit.c:404-405`, `684-689`; implementation `crocus_blt.c`, 420 lines), then fall to blorp for colour (`goto use_blorp`, `crocus_blit.c:407-409`), and to `util_blitter` for depth/stencil (`crocus_blit.c:775-779`).
- Clears on `ver < 6`: no fast clears (`crocus_clear.c:402-403`), depth/stencil clears via `util_blitter_clear` (`:642-646`), `clear_texture` via `u_default_clear_texture` (`:695-698`). Verification pass: `:402-403` is the `ver < 6` early-out of `can_fast_clear_depth` only; colour fast clears are excluded by a different mechanism (`can_fast_clear_color`, `:79-80`, requires an aux usage with fast-clear support, which Gen4 never has). Colour clears on Gen4 go through `blorp_clear` (`:375`).

So: blorp works on Gen4 for colour blit/copy/clear; depth/stencil ops on Gen4 avoid blorp entirely.

### 2.6 `src/intel/common`, `decoder`, `tools`

- `intel/common`: `intel_gem.c/h` (GEM ioctl wrappers, context create), `intel_urb_config.c`, `intel_guardband.h`, `intel_sample_positions.*`, `intel_genX_state_elk.h`, `mi_builder.h` (Gen7+ MI math; not usable on Gen4 - **UNVERIFIED** for the exact minimum gen), `intel_measure.*`, `intel_aux_map.*` (Gen12+).
- `intel/decoder`: `intel_batch_decoder.c` knows Gen4 unit states - `decode_pipelined_pointers` (`:1604`), `VS_STATE`/`SF_STATE`/`WM_STATE` decoders (`:1341`, `:1422`, `:1460`), `ctx->devinfo.ver < 6` handling (`:1016`); ELK disassembly is linked via `intel_batch_decoder_elk.c` when `-Dintel-elk=true` (`decoder/meson.build:17-25`, `58-74`). crocus uses this for `INTEL_DEBUG=bat` (`crocus_batch.c:218-220`).
- `intel/tools` (enabled with `-Dtools=intel`): `aubinator`, `aubinator_error_decode` (decodes `/sys/.../drm/card0/error`, `tools/README.md`), `error2aub`, `intel_dump_gpu`, `intel_sanitize_gpu`, `intel_dev_info`.
- `intel_stub_gpu` + `libintel_noop_drm_shim` (`-Dtools=drm-shim,intel`, `tools/meson.build:181-192`): fakes an i915 device at ioctl level for a named platform (`-p NAME`, default `skl`; `tools/intel_stub_gpu.in`); `intel_noop_drm_shim.c:237` has a `ver < 6` branch. This allows exercising driver init and shader compilation for `g4x` on a Linux box with no GM45 hardware. Whether crocus fully initialises under the shim for `g4x` is **UNVERIFIED** (needs a Linux build).

---

## 3. hasvk (`src/intel/vulkan_hasvk`)

### 3.1 What it is

- 40,583 lines of `.c/.h` in the top-level directory (41,403 with `layers/`; 41,507 incl. python by the LOC script). (Verification pass: the original figure 40,714 could not be reproduced; 40,583 is `cat *.c *.h | wc -l` in the directory.)
- Option name `intel_hasvk` in `-Dvulkan-drivers` (`meson.options:195`; `meson.build:305`), ICD `libvulkan_intel_hasvk.so`, manifest advertises API 1.3 (`vulkan_hasvk/meson.build:19-37`).
- Per-gen libs: `70` + `gfx7_cmd_buffer.c`, `75` + `gfx7_cmd_buffer.c`, `80` + `gfx8_cmd_buffer.c`; common genX files `genX_blorp_exec.c`, `genX_cmd_buffer.c`, `genX_gpu_memcpy.c`, `genX_pipeline.c`, `genX_query.c`, `genX_state.c` (`vulkan_hasvk/meson.build:92-103`). Entry-point prefixes `gfx7`, `gfx75`, `gfx8` (`:11-13`).
- Probe: `intel_get_device_info_from_fd(fd, &devinfo, 7, 8)` (`anv_device.c:1603`); IVB/HSW/BYT are flagged "Vulkan support is incomplete", only gen8 is "fully supported" (`:1610-1622`).
- Reported API: 1.3 only with softpin, otherwise **1.2** (`anv_device.c:975-976`); conformance version minor 3 vs 2 likewise (`:762`). So relocation-mode gen7 hasvk is a Vulkan 1.2 driver. (Verification pass: one exception in the same expression - the drirc option `report_vk_1_3_version` forces 1.3 to be reported even without softpin, `anv_device.c:975`; the `VK_USE_PLATFORM_ANDROID_KHR` build reports `ANV_API_VERSION` unconditionally, `:972-973`.)
- `docs/features.txt` does **not** list hasvk in the "all DONE" lines for Vulkan 1.0 or 1.1 (`:443`, `:445`), though it is listed on every individual 1.1 extension line (`:447-469`).
- Depends on `idep_intel_blorp_elk`, `idep_intel_compiler_elk` family, vulkan runtime/util/wsi (`vulkan_hasvk/meson.build:117-121`, `155-166`); `-Dintel-elk=false` with hasvk or crocus is a configure error (`src/intel/meson.build:11-16`).

### 3.2 Dependencies on things Gen4 lacks

| Area | hasvk state | Gen4 reality | Evidence |
|---|---|---|---|
| Address binding | Relocations for `ver < 8` and CHV, softpin otherwise. Relocation mode is alive: `anv_use_relocations()` branches throughout (`anv_device.c:2537`, `2620`, `2722`, `2740`, `2792`), `HASVK_USERSPACE_RELOCS` (`anv_batch_chain.c:1505`; `docs/envvars.rst:1117`) | Gen4 needs relocations (crocus: `crocus_batch.c:376-450`) | `anv_device.c:1689-1690`, `1755-1756` |
| State pools | Block pool grown via memfd + `ftruncate` and submitted with GEM **userptr**, with a "center" offset so binding tables grow backwards (`anv_allocator.c:75-77`, `155`, `364-461`) | Userptr availability/behaviour on a non-LLC, non-PPGTT Gen4 is **UNVERIFIED**; crocus uses plain BOs for its state buffer. Verification pass (kernel source only): Linux v6.8.12 `gem/i915_gem_userptr.c:502-506` rejects userptr with `-ENODEV` only when the device has neither LLC nor snooping; `i915_pci.c` `GEN4_FEATURES` sets `has_snoop = true` and `gm45_info` does not override it (the original `i965g`/`i965gm` entries do set it false), so the ioctl is not refused on GM45. Behaviour on hardware remains **UNVERIFIED** | |
| Kernel features required at probe | render node, `HAS_WAIT_TIMEOUT`, `EXECBUF2`, WC mmap (non-LLC), `EXEC_FENCE_ARRAY` (syncobj), `EXEC_ASYNC`, `EXEC_CAPTURE`, `EXEC_TIMELINE_FENCES`, dma-buf sync-file import/export, plus `CMD_PARSER_VERSION` on gen7 | Mostly gen-independent kernel features, but none has been checked on GM45 with kernel 6.8 - **needs hardware**. Verification pass (kernel source only): in Linux v6.8.12 `i915_getparam.c:129-156`, `HAS_EXECBUF2`, `HAS_WAIT_TIMEOUT`, `HAS_EXEC_SOFTPIN`, `HAS_EXEC_ASYNC`, `HAS_EXEC_CAPTURE`, `HAS_EXEC_FENCE_ARRAY`, `HAS_EXEC_TIMELINE_FENCES` and `HAS_USERPTR_PROBE` all return 1 with no generation check, and `gem/i915_gem_execbuffer.c:506-511` refuses relocations only for `GRAPHICS_VER >= 12` (non-TGL). Render-node presence, dma-buf sync-file ioctls and actual behaviour on the X200 still need the machine | `anv_device.c:1581-1584`, `1660-1730` |
| Address space | Batches use `AddressSpaceIndicator = ASI_PPGTT` (`anv_batch_chain.c:594`, `635`, `1027`); decoder asserts `ppgtt` (`anv_device.c:2292`) | Gen4 has global GTT only | |
| Kernel context | One GEM context per device (`anv_device.c:2365-2374`), reset-stats queried (`:2845`) | Context create works for crocus on all gens (see 2.5) | |
| Pipeline state | `3DSTATE_VS/HS/TE/DS/GS/PS/PS_EXTRA/PS_BLEND/WM/SF/SBE/SBE_SWIZ/RASTER/CLIP/STREAMOUT/VF_*/MULTISAMPLE/SAMPLE_MASK/URB_VS/PUSH_CONSTANT_ALLOC_*/CONSTANT_VS/...` (script count over `genX_*.c`, `gfx7_cmd_buffer.c`, `gfx8_cmd_buffer.c`) | None exist in `gen40.xml`/`gen45.xml`; Gen4 uses unit-state structs + `3DSTATE_PIPELINED_POINTERS` + `URB_FENCE` + `CS_URB_STATE` + `CONSTANT_BUFFER` | section 2.2 |
| Binding tables / samplers | Per-stage `3DSTATE_BINDING_TABLE_POINTERS_VS...`, `3DSTATE_SAMPLER_STATE_POINTERS_VS...` | One `3DSTATE_BINDING_TABLE_POINTERS` for all stages; sampler state pointer lives inside `VS_STATE`/`WM_STATE` | `crocus_state.c:6343-6347` |
| Push constants | `3DSTATE_CONSTANT_*` with up to 4 ranges per stage, push-constant alloc (`genX_cmd_buffer.c:2067-2081`) | Single CURBE shared by clip/VS/WM, sized via `CS_URB_STATE` (`crocus_state.c:964-1021`, `7581`) | |
| Fixed-function stages | Hardware clipper/SF/SBE | Clip, SF and GS are **EU programs the driver must compile and bind** (section 2.4) | |
| Compute | `MEDIA_VFE_STATE`, `MEDIA_CURBE_LOAD`, `MEDIA_INTERFACE_DESCRIPTOR_LOAD`, `GPGPU_WALKER` | Not present; ELK `run_cs` asserts `ver >= 7` | `elk_fs.cpp:6247` |
| MI commands | `MI_PREDICATE` (12 uses), `MI_LOAD_REGISTER_MEM`, `MI_REPORT_PERF_COUNT`, `MI_SEMAPHORE_WAIT`; `PIPE_CONTROL` used 33 times | `gen40.xml` has only `MI_FLUSH`, `MI_LOAD_REGISTER_IMM`, `MI_STORE_DATA_IMM`, `MI_STORE_REGISTER_MEM`; `PIPE_CONTROL` exists on Gen4 but with a different, smaller layout (gen45: length 4) | `gen45.xml:463` |
| Blorp | All copies, blits, clears, resolves go through blorp (`anv_blorp.c`, 2,012 lines; entry points `CmdCopyImage2`, `CmdCopyBufferToImage2`, `CmdBlitImage2`, `CmdCopyBuffer2`, `CmdUpdateBuffer`, `CmdFillBuffer`, `CmdClear*`, `CmdResolveImage2` at `:417-1516`) | blorp-ELK does support Gen4 colour paths but needs driver-supplied unit-state emitters (crocus: `gen4_blorp_exec.h`), and depth/stencil need another path | section 2.5 |
| Aux surfaces | HiZ/MCS/CCS handling in `anv_image.c`, `genX_cmd_buffer.c` | None on Gen4 | `isl.c:4025-4027` |
| Features advertised | geometryShader, tessellationShader, multiViewport, imageCubeArray, sampleRateShading, fragmentStoresAndAtomics, independentBlend ... all `true` (`anv_device.c:346-375`) | Most impossible on Gen4 | section 2.5 limits |
| Multiview | Instanced rendering with per-instance layer selection (`anv_nir_lower_multiview.c:5-6`) | Needs layered rendering from VS, which crocus only exposes on gen6+ (`docs/features.txt:315`, `GL_ARB_shader_viewport_layer_array ... crocus/gen6+`; verification pass: the original citation `:178` is `GL_ARB_fragment_layer_viewport`, the fragment-side extension, also `crocus/gen6+`); hasvk's pass writes `VARYING_SLOT_LAYER` from the vertex stage (`anv_nir_lower_multiview.c:234`). A Gen4 driver would have to replay draws per view. Whether Gen4 hardware can select a render-target array index per primitive at all is **UNVERIFIED** (no PRM consulted) | |

### 3.3 Distance estimate and verdict

- Of the 40.7k lines, the parts that would survive a move to Gen4 largely unchanged are the generic ones: `anv_descriptor_set.c` (1,901), `anv_formats.c` (1,634, needs a new table filter), `anv_pipeline_cache.c`, `anv_wsi.c` (117), `anv_queue.c` (72), parts of `anv_image.c`, `anv_device.c`, and the reloc machinery in `anv_batch_chain.c` (2,446) / `anv_allocator.c` (2,005).
- The parts that would need to be rewritten or forked per-gen are exactly the big ones: `genX_cmd_buffer.c` (6,019), `genX_pipeline.c` (1,958; 32 `GFX_VER >= 8` conditionals already), `anv_pipeline.c` shader-stage pipeline (2,105), `anv_blorp.c` (2,012), `genX_query.c` (1,531; pipeline-statistics/`MI_*` based), `gfx7/gfx8_cmd_buffer.c`.
- **Comparison - how crocus diverged from iris:** iris builds only for `80, 90, 110, 120, 125, 200, 300, 350` (`iris/meson.build:58`) and uses softpin (`EXEC_OBJECT_PINNED`, `iris/i915/iris_kmd_backend.c:330`) with no relocation entries anywhere; crocus is a *separate driver* (not `#if` branches inside iris) covering `40..80` with relocations, a second state buffer, BLT-engine paths, fixed-function program compilation and a 9.3k-line `crocus_state.c` in which Gen4/5 conditionals appear on roughly 66 preprocessor lines. The upstream precedent for "old hardware with a different state model" is therefore a fork into a separate driver, not downward extension. Even so, crocus needed one genX file to span gen4-8, and that file is the least readable part of the driver.
- **Verdict:** "extend hasvk downward" would mean adding three more per-gen builds (40/45/50 or just 45) to a driver in which every draw-time function assumes Gen7 packets, PPGTT and blorp. That is a rewrite of ~14k lines inside a driver whose remaining users must not regress, and it buys nothing in upstreamability. **"New driver using the Vulkan runtime + ELK + ISL + genxml, with crocus as the Gen4 state reference and hasvk as the relocation/Vulkan-object reference" is the realistic route.**

---

## 4. Common Vulkan runtime (`src/vulkan`)

Sizes (script-counted `.c/.h/.cpp/.py/...`): `src/vulkan/runtime` 58,300 lines; `src/vulkan/util` 7,825; `src/vulkan/wsi` 22,127.

### 4.1 What a new driver gets for free

| Facility | Files | Notes |
|---|---|---|
| Instance / physical device / device / object base, dispatch tables, extension + feature + property tables generated from `vk.xml` | `vk_instance.*`, `vk_physical_device.*`, `vk_device.*`, `vk_object.*`; generators in `src/vulkan/util/*.py` (`vk_entrypoints_gen.py`, `vk_dispatch_table_gen.py`, `vk_physical_device_features_gen.py`, `vk_physical_device_properties_gen.py`, `vk_icd_gen.py`, `vk_extensions_gen.py`) | hasvk shows the usage pattern: `vk_physical_device_init` (`anv_device.c:1645`), `vk_device_init` (`:2464`); ICD JSON via `vk_icd_gen` (`vulkan_hasvk/meson.build:21-37`) |
| Command pools / command buffers lifecycle | `vk_command_pool.*`, `vk_command_buffer.*`; docs `docs/vulkan/command-pools.rst` | |
| Render passes lowered to dynamic rendering | `vk_render_pass.c` (2,887 lines): `vk_common_CreateRenderPass2` (`:460`), `vk_common_CmdBeginRenderPass2` (`:2644`) which calls the driver's `CmdBeginRendering` (`:1887`, `:2504`); docs `docs/vulkan/renderpass.rst` | Driver implements only `CmdBeginRendering`/`CmdEndRendering`. hasvk, v3dv, pvr, nvk, panvk, lavapipe all implement `CmdBeginRendering` |
| Graphics state tracking (static + dynamic, dirty bits) | `vk_graphics_state.c` (3,601); docs `docs/vulkan/graphics-state.rst` | Used by hasvk (`gfx7_cmd_buffer.c`, `genX_cmd_buffer.c`), v3dv, nvk, panvk, pvr, kk |
| Pipelines implemented in the runtime on top of driver shader objects | `vk_pipeline.c` (4,584): `vk_common_CreateGraphicsPipelines` (`:2245`), `vk_common_CreateComputePipelines` (`:2653`); `vk_shader.c` (779) with `struct vk_device_shader_ops` (`vk_shader.h:~224-260`: `get_nir_options`, `get_spirv_options`, `preprocess_nir`, `compile`, ...) | If the driver fills `device->shader_ops`, it writes **no** pipeline objects itself. Used by nvk, hk (asahi), panvk, kk, anv (script grep for `vk_device_shader_ops`). Not used by hasvk, v3dv, pvr, lavapipe, tu. (Verification pass: the original list included tu; `grep -rl vk_device_shader_ops src/freedreno/vulkan` returns nothing - turnip's `tu_shader_ops` is a `vk_pipeline_cache_object_ops`, `tu_shader.cc:3405`.) |
| Pipeline cache | `vk_pipeline_cache.c` (872) | hasvk uses it (`anv_device.c:2677-2692`) |
| Meta operations as Vulkan-level draws | `vk_meta.c`, `vk_meta_blit_resolve.c` (1,148), `vk_meta_clear.c` (597), `vk_meta_copy_fill_update.c` (2,795), `vk_meta_draw_rects.c` (337) | Knobs in `struct vk_meta_device`: `use_layered_rendering`, `use_gs_for_layer`, `use_stencil_export`, `use_rect_list_pipeline`, `sw_clamp_int_blits` (`vk_meta.h:112-117`). **Caveat for Gen4:** buffer copy/fill shaders are compute (`vk_meta_copy_fill_update.c:2470`, `:2698`), buffer<->image and image copies have compute variants (`:1009`, `:1192`, `:1899`) alongside graphics ones (bind-point switch at `:564`); the clear and blit/resolve files have no compute dependency. Verification pass: only two of these have a fragment-shader variant - buffer-to-image (`vk-meta-copy-buffer-to-image-frag`, `:1114`) and image-to-image (`vk-meta-copy-image-frag`, `:1813`). **Image-to-buffer is compute-only** (`vk-meta-copy-image-to-buffer`, `:1009`; `vk_meta_copy_image_to_buffer` at `:1535` takes no bind-point argument), as are copy-buffer (`:2470`) and fill-buffer (`:2698`). Users: nvk, hk, panvk, kk, lavapipe, radv, tu, anv |
| Synchronisation | `vk_sync.c`, `vk_sync_timeline.c` (emulated timelines), `vk_sync_binary.c`, `vk_sync_dummy.c`, `vk_drm_syncobj.c` (714), `vk_fence.*`, `vk_semaphore.*`, `vk_synchronization.c` | hasvk uses plain DRM syncobj as its only sync type and asserts timeline + CPU-wait support (`anv_device.c:1758-1764`) |
| Queue + submit threading | `vk_queue.c` (1,500); modes `IMMEDIATE`, `DEFERRED`, `THREADED`, `THREADED_ON_DEMAND` (`vk_device.h:50-97`); driver supplies `vk_queue::driver_submit` | hasvk: `anv_queue.c:39-54` |
| Descriptors (layout base, update templates, helpers) | `vk_descriptor_set_layout.c`, `vk_descriptor_update_template.c`, `vk_descriptors.c` (small: 100/107/159 lines) | Descriptor set *storage and binding-table lowering* remain driver work (hasvk: `anv_descriptor_set.c` 1,901 + `anv_nir_apply_pipeline_layout.c` 1,485) |
| Images / buffers / views / framebuffers / samplers / YCbCr base objects | `vk_image.*`, `vk_buffer.*`, `vk_buffer_view.*`, `vk_framebuffer.*`, `vk_sampler.*`, `vk_ycbcr_conversion.*`, `vk_nir_convert_ycbcr.c` (419) | |
| Format utilities | `src/vulkan/util/vk_format.*`, `vk_format_info_gen.py` | |
| Software texture decode helpers | `vk_texcompress_etc2.c`, `vk_texcompress_astc.c` | Compute-based - **UNVERIFIED** whether usable without compute |
| Secondary-command-buffer / software command recording | `vk_cmd_enqueue.c`, `vk_cmd_queue_gen.py` | lavapipe's model; also usable for emulating secondaries |
| SPIR-V front end | `src/compiler/spirv` (`spirv_to_nir`), `vk_nir.c`, `vk_spirv_caps` generator (`vk_physical_device_spirv_caps_gen.py`) | |
| NIR lowering passes relevant to Vulkan-on-old-hardware | `src/compiler/nir/nir_lower_multiview.c`, `nir_lower_input_attachments.c`, `nir_lower_blend.c`, `nir_lower_point_size.c`, `nir_lower_tex.c`, `nir_lower_two_sided_color.c`, `nir_lower_flatshade.c`, `nir_lower_wpos_center.c` | hasvk still carries its own multiview/YCbCr passes (`anv_nir_lower_multiview.c`, `anv_nir_lower_ycbcr_textures.c`) |
| WSI | `wsi_common.c`, `wsi_common_x11.c` (DRI3/Present, MIT-SHM software path when `wsi_dev->sw`, `:94-100`, `:272`), `wsi_common_drm.c`, `wsi_common_display.c`, `wsi_common_wayland.c`, `wsi_common_headless.c` | Driver calls `wsi_device_init` with `struct wsi_device_options { sw_device, extra_xwayland_image, emulate_24as32 }` (`wsi_common.h:270-283`); hasvk's whole WSI glue is 117 lines (`anv_wsi.c`). X11 needs `xcb-dri3 >= 1.13`, `xshmfence >= 1.1` (`meson.build:2338-2343`) |

### 4.2 Candidate template drivers (LOC by script)

Counting script: all `*.c *.h *.cpp *.hpp *.rs *.py *.m *.cl` under the directory (so `.cc` files are *not* counted; turnip's number is therefore meaningless and omitted).

| Driver | Directory | Lines | Runtime pieces used (file-count grep) | Fit as template |
|---|---|---:|---|---|
| kosmickrisp (kk) | `src/kosmickrisp/vulkan` | 20,069 | `CmdBeginRendering`, vk_graphics_state, vk_meta, vk_shader ops | Newest and smallest; layered on Metal, so its backend half is irrelevant, but the object/runtime half is the most modern minimal example |
| hk (asahi) | `src/asahi/vulkan` | 21,524 | all four | Good structure but under an AI-usage restriction for *changes* (`AGENTS.md:14-15`); reading is fine |
| lavapipe | `src/gallium/frontends/lavapipe` | 22,359 | `CmdBeginRendering`, vk_graphics_state, vk_meta, `vk_cmd_enqueue` | Shows the "record everything, execute later" model; needs LLVM (`meson.build:321-322`); useful as a software reference ICD for CTS diffing |
| dzn | `src/microsoft/vulkan` | 22,080 | minimal | Layered on D3D12; low relevance |
| nvk | `src/nouveau/vulkan` | 37,222 (33,444 in top-level `.c/.h`) | all four: `vk_device_shader_ops` (`nvk_shader.c`), vk_meta (`nvk_cmd_meta.c`), vk_graphics_state, render-pass lowering | **Best structural template.** Written runtime-first: no driver pipeline objects, one big `nvk_cmd_draw.c` (6,167) that flushes `vk_dynamic_graphics_state` to hardware - the same shape a Gen4 backend needs (flush dynamic state -> unit state objects). Verification pass, two corrections: (1) Rust is not confined to NAK - the Vulkan layer links `idep_nak` and `idep_nil` (NIL, the Rust image-layout library; `src/nouveau/vulkan/meson.build:158-159`, `src/nouveau/meson.build:8-10`) and contains its own Rust crate (`src/nouveau/vulkan/rust/`, 969 lines, built at `meson.build:181-233`), and it also compiles two OpenCL C files with `mesa_clc` (`meson.build:124-139`); none of that needs to be copied, but nvk cannot be built as a reference without Rust and CLC. (2) `src/nouveau` is on the AI-restricted list for *changes* (`AGENTS.md:16`, `:20`), the same status as hk and panvk; the linked nouveau policy page (fetched) addresses code submitted to nouveau and says nothing about derived code elsewhere. Reading it as a structural template is not restricted, but lifting nvk code into the fork is a decision for the owner |
| v3dv | `src/broadcom/vulkan` | 40,894 | render-pass lowering, vk_graphics_state; **own** meta, own pipelines | Closest in *hardware class* (weak GPU, no softpin, small limits) and has hand-written meta paths that do not rely on vk_meta; older structure |
| hasvk | `src/intel/vulkan_hasvk` | 41,507 | render-pass lowering, vk_graphics_state, vk_pipeline_cache; own pipelines, blorp instead of vk_meta | Reference for i915 execbuf + relocations + ISL/ELK glue, not for structure |
| panvk | `src/panfrost/vulkan` | 42,744 | all four | Multi-arch via per-arch compilation (`panvk_vX_*`), similar to genX; under a "no AI-generated patches" policy for changes (`docs/drivers/panfrost.rst:133-152`) |
| pvr | `src/imagination/vulkan` | 88,023 | render-pass lowering, vk_graphics_state | Too large; has its own contribution policy (`AGENTS.md:18`) |
| anv / radv | `src/intel/vulkan` 118,543; `src/amd/vulkan` 120,009 | | | Not templates |

Recommendation for structure: **nvk's layout** (runtime pipelines through `vk_device_shader_ops`, `vk_graphics_state`, render-pass lowering) **plus hasvk's i915 plumbing** (`anv_gem.c`, reloc lists in `anv_batch_chain.c`, `anv_wsi.c`), with **v3dv** as the example of doing meta copies without compute.

---

## 5. Build system facts

Source: `meson.build`, `meson.options` (the options file is named `meson.options`; there is no `meson_options.txt`), `src/meson.build`, `src/intel/meson.build`.

### 5.1 Versions and tools

| Requirement | Value | Evidence |
|---|---|---|
| Meson | `>= 1.7.0` | `meson.build:9` |
| C / C++ standard | `c11` / `c++17` | `meson.build:13-14` |
| Python | `>= 3.10` | `meson.build:1160` |
| Python modules | `mako >= 0.8` (always), `yaml` i.e. PyYAML (always), `packaging` (or distutils) for version checks; `pycparser >= 2.20` only for etnaviv; docutils/hawkmoth/sphinx only for html docs | `meson.build:1167-1174`, `1189`, `1234` |
| libdrm | base `>= 2.4.109`; `libdrm_intel >= 2.4.75` only for the old `i915` gallium driver (crocus/hasvk do **not** use libdrm_intel); `libdrm_amdgpu >= 2.4.133` for AMD | `meson.build:779-792` |
| LLVM | `>= 8.0.0` baseline; `>= 15.0.0` when CLC (`with_clc`) or ORCJIT is on; `>= 18.0.0` with AMD+LLVM | `meson.build:2031-2037` |
| LLVM-requiring drivers | llvmpipe, lavapipe ("Lavapipe Vulkan driver requires LLVM"), i915g, CLC | `meson.build:248-252`, `321-322`, `1048-1049` |
| SPIRV-Tools | `>= 2024.1`, required when CLC | `meson.build:2122-2129` |
| SPIRV-LLVM-Translator | `LLVMSPIRVLib >= 15.0.0.0`, matching chosen LLVM major.minor, required when CLC | `meson.build:2101-2117` |
| Clang libs | `clang-cpp` or individual clang modules, required when CLC | `meson.build:2134-2145` |
| glslang (`glslangValidator`) | required only for `with_bvh` (amd/intel anv/swrast/freedreno vk), overlay layer, ACO tests; `>= 12.2` when bvh | `meson.build:738-764` |
| Rust | Only for rusticl, nvk, panfrost-rust, etnaviv tools, virtgpu kumquat; `rustc >= 1.85`, `bindgen >= 0.71.1` (0.72.0, 0.73.0, 0.73.1 blacklisted) | `meson.build:937-971` |
| flex/bison | needed when any GL, gallium, intel tools, or freedreno vk | `meson.build:2222` |
| zlib `>= 1.2.3`, expat (required by intel tools), zstd optional | | `meson.build:1897`, `1914`, `1947-1952` |
| X11 WSI | `xcb-dri3 >= 1.13`, `xshmfence >= 1.1`, `xcb-present` | `meson.build:2338-2376` |
| LTO | configure error unless `-Dallow-broken-lto` | `meson.build:47-55` |
| hasvk extra | requires `dl_iterate_phdr` | `meson.build:1881-1882` |

Target-distro note (UNVERIFIED, from memory, to be checked by the toolchain task): Ubuntu 22.04 ships Meson far older than 1.7 and SPIRV-Tools older than 2024.1, so Meson must come from pip and any CLC-enabled build needs newer SPIRV-Tools/LLVM than the distro default.

Verification pass (packages.ubuntu.com fetched 2026-11-22, `jammy` and `jammy-updates` pockets) - the note above is now confirmed, with one refinement:

| Package (jammy) | Version | Against Mesa requirement |
|---|---|---|
| `meson` | 0.61.2-1 | too old (needs >= 1.7.0) |
| `python3` | 3.10.6 | satisfies >= 3.10 |
| `python3-mako` | 1.1.3 | satisfies >= 0.8 |
| `libdrm-dev` | 2.4.113 | satisfies >= 2.4.109 |
| `spirv-tools` | 2022.1 | too old for CLC (needs >= 2024.1) |
| `llvm-15` | 15.0.7 | satisfies the CLC minimum (>= 15.0.0) |
| `libllvmspirvlib-15-dev` | 15.0.0 | satisfies >= 15.0.0.0 and matches LLVM 15.0 |
| `glslang-tools` | 11.8.0 | too old for `with_bvh` drivers (needs >= 12.2); irrelevant to crocus/hasvk/a new Gen4 driver |

Refinement: LLVM itself is not the blocker for a CLC-enabled build on 22.04 (LLVM 15 and its SPIRV translator are packaged); SPIRV-Tools and Meson are.

### 5.2 Option names

| Goal | Options | Evidence |
|---|---|---|
| crocus | `-Dgallium-drivers=crocus` (in the x86 `auto` default set together with iris, i915, llvmpipe, softpipe, zink, ...) | `meson.options:83-95`; `meson.build:169-173`, `229` |
| hasvk | `-Dvulkan-drivers=intel_hasvk` (x86 `auto` = `amd, intel, intel_hasvk, nouveau, swrast`) | `meson.options:192-202`; `meson.build:274-276`, `305` |
| lavapipe | `-Dvulkan-drivers=swrast` (+ `-Dllvm=enabled`); llvmpipe is `-Dgallium-drivers=llvmpipe` | `meson.build:309`, `321-322` |
| ELK | `-Dintel-elk=true` (default true); false is an error with crocus/hasvk | `meson.options:737-743`; `src/intel/meson.build:7-16` |
| Intel tools | `-Dtools=intel` (aubinator etc.), `intel-ui` (imgui viewers), `drm-shim` (intel_stub_gpu) | `meson.options:564-571`; `meson.build:139`; `src/intel/tools/meson.build:181` |
| Platforms | `-Dplatforms=x11` | `meson.options:11-19` |
| CLC control | `-Dmesa-clc=auto|enabled|system`, `-Dinstall-mesa-clc`, `-Dprecomp-compiler=auto|enabled|system`, `-Dinstall-precomp-compiler` | `meson.options:853-894` |
| Host OS | Windows `auto` gallium = `llvmpipe, softpipe, zink, d3d12`; Vulkan `auto` on Windows = `[]` ("No vulkan driver supports windows or macOS currently"); KMS/DRM systems exclude Windows | `meson.build:162`, `198-199`, `289-291` |

Consequence: **neither crocus nor a new i915-based Vulkan driver can be configured natively on the Windows 10 dev machine**; a Linux environment (WSL2, container, VM or cross sysroot matching glibc 2.35) is required. Only lavapipe/llvmpipe-class code builds on Windows.

Verification pass - wording downgraded: the cited lines only show that `auto` never *selects* these drivers on Windows and that `system_has_kms_drm` is false there. No explicit `error()` for "crocus/hasvk on a non-DRM host" was found in `meson.build`; what actually happens is that `dep_libdrm` becomes `null_dep` (`meson.build:808-822`) while crocus includes `<xf86drm.h>` and `<sys/ioctl.h>` (`crocus_bufmgr.c:38`, `:46`), and hasvk needs `dl_iterate_phdr` (`meson.build:1879-1883`, an explicit error). So "cannot be *built* on Windows" is supported; "cannot be *configured*" is **UNVERIFIED** for crocus (meson was not run on the Windows host). The practical conclusion - a Linux build environment is required - stands.

### 5.3 How the LLVM/OpenCL dependency arises and how to avoid it

- `with_driver_using_cl` includes `with_gallium_crocus` and `with_intel_hasvk` (`meson.build:1028-1035`). Unless `-Dmesa-clc=system`, that sets `with_clc` (`:1042-1046`), which force-enables LLVM (`:1048-1049`) and pulls SPIRV-Tools, LLVMSPIRVLib and clang.
- The reason is blorp: `src/intel/blorp/meson.build:8-28` compiles `blorp_shaders.cl` with `prog_mesa_clc` and post-processes with `prog_vtn_bindgen2`; both `libblorp` and `libblorp_elk` depend on `idep_blorp_shaders` (`:56-66`, `:75-87`).
- Escape hatch for cross/minimal builds: `-Dmesa-clc=system` makes Meson look up prebuilt native `mesa_clc` and `vtn_bindgen2` (`meson.build:1037-1041`), so the *target* build needs no LLVM. Those two tools can be produced once on a host with `-Dinstall-mesa-clc=true` (`meson.options:862-867`); `docs/precompiled.rst` exists on this topic (not read in detail).
- **ELK itself, ISL, genxml, intel/dev, intel/common, the decoder and the Vulkan runtime have no clc/LLVM references in their meson files** (grep over `src/intel/compiler/elk/meson.build`, `src/intel/compiler/meson.build`, `src/intel/isl/meson.build`, `src/intel/common/meson.build`, `src/intel/dev/meson.build`, `src/vulkan/runtime/meson.build`, `src/vulkan/meson.build` returned nothing; genxml only *generates* CL pack headers, `genxml/meson.build:255-275`). An ELK-only Vulkan driver that does not link blorp therefore builds with no LLVM at all. If blorp is wanted (colour blits/clears with Gen4 exec glue), the `mesa_clc` requirement returns - use `-Dmesa-clc=system`.

### 5.4 How a new Intel driver is wired in

Touch points, modelled on hasvk:

1. `meson.options`: add a choice to `vulkan-drivers` (`:192-202`).
2. `meson.build`: `with_intel_<name> = _vulkan_drivers.contains('<choice>')` next to `:304-305`; add it to `with_any_intel` (`:394-401`) so `src/intel` is entered (`src/meson.build:101-102`) and `-DSUPPORT_INTEL_INTEGRATED_GPUS` is defined (`meson.build:1885-1887`). Do **not** add it to `with_driver_using_cl` unless blorp is linked.
3. `src/intel/meson.build`: add `subdir('vulkan_<name>')` (pattern at `:46-51`); extend the ELK guard at `:13-15`; add to the `subdir('blorp')` / `subdir('perf')` / `subdir('ds')` conditions only if those libs are used (`:23-36`). `genxml`, `dev`, `isl`, `common`, `compiler`, `decoder` are entered unconditionally (`:18-22`, `27`).
4. Driver `meson.build`: generate entrypoints with `vk_entrypoints_gen` and `--device-prefix` per gen, ICD JSON with `vk_icd_gen`, per-gen static libs with `-DGFX_VERx10=45` (and optionally 40/50), link `libisl`, `idep_intel_compiler_elk`, `idep_intel_dev`, `idep_genxml`, `idep_vulkan_runtime`, `idep_vulkan_wsi` (pattern: `vulkan_hasvk/meson.build:4-37`, `92-121`, `155-200`).

---

## 6. Licensing, policy, documented status

- **Licence:** project licence is MIT (`meson.build:8`); "Most of the Mesa code is licensed under MIT license, but individual files may have their own licenses", consult per-file SPDX (`docs/license.rst`); other licences present in `licenses/`: Apache-2.0, BSL-1.0, GPL-1.0-or-later, GPL-2.0-only, MIT, SGI-B-2.0. All Intel directories read for this document carry MIT headers (e.g. `src/intel/meson.build:2`, `crocus/gen4_blorp_exec.h:1-22`). A derived driver in a fork should stay MIT.
- **Contribution / AI policy (directly relevant to how this project is being developed):**
  - `AGENTS.md` (identical `CLAUDE.md`, `GEMINI.md`, 22 lines each): agents must not create MRs or post comments on Mesa's GitLab; AI-developed commits must carry `Generated-by: LLM` or `Assisted-by: LLM`; no changes by AI tools to `src/asahi`, `src/gallium/drivers/asahi`, `src/gallium/drivers/nouveau`, `src/nouveau`, `src/gallium/drivers/panfrost`, `src/panfrost`, `src/poly`, `src/imagination`, `src/intel/compiler/jay`. `src/intel` generally, crocus, hasvk, ELK and `src/vulkan` are **not** on the restricted list.
  - `docs/submittingpatches.rst:46-99`: submitter is fully responsible and must understand the code; no autonomous tools interacting with GitLab; AI must not write commit messages, code comments or GitLab comments for upstream submissions; disclosure trailers required; do not name the model; no `Co-authored-by` for tools.
- **Policy on new legacy-hardware drivers:** no document in `docs/` states a policy on accepting drivers for legacy hardware (grep for "legacy hardware", "maintenance mode", "new driver" in `docs/*.rst` and `docs/drivers/*.rst` returned nothing). The only related precedent in-tree is `docs/amber.rst`: classic DRI drivers (incl. i965) were removed after 21.3 and live on the `amber` branch; i965 users are told to move to iris or crocus. Upstream appetite for a new Gen4 Vulkan driver is **UNVERIFIED** and should be assumed low.
- **Documented status of crocus / hasvk / ELK:**
  - No `docs/drivers/crocus.rst`, `hasvk.rst` or ELK page exists (`docs/drivers/` listing). `docs/drivers/anv.rst` does not mention hasvk.
  - crocus appears in `docs/features.txt` (GL level by gen, see 2.5) and `docs/amber.rst:20-24`.
  - hasvk appears in `docs/features.txt` extension lines and `docs/envvars.rst:1080-1117` (`HASVK_*` variables).
  - ELK is documented only by its option description (`meson.options:737-743`).
  - No deprecation notice for any of the three was found in the tree. They are still in the default x86 `auto` driver sets (`meson.build:171-172`, `276`). `CODEOWNERS:150` assigns `/src/intel/` to three maintainers. Maintenance intensity (commit frequency) could not be assessed: the clone is shallow.
  - Risk: ELK/crocus/hasvk exist to serve hardware upstream no longer develops for; removal to an amber-like branch at some future point is plausible (**speculation**, UNVERIFIED) and is a reason to pin the fork to a release branch.

---

## 7. Recommended code organization

Options considered, in order of preference.

### Option A (recommended): Mesa fork, new self-contained directory `src/intel/vulkan_gen4/`

- Layout: runtime-first like nvk (`vk_device_shader_ops`, `vk_graphics_state`, render-pass lowering, `vk_queue` + DRM syncobj), per-gen compilation with `-DGFX_VERx10=45` (keep the genX macro discipline so 40/50 can be added later), i915 plumbing adapted from hasvk's relocation path, Gen4 state emission ported from `crocus_state.c` + `gen4_blorp_exec.h`, shaders via ELK (`elk_compile_vs/fs/clip/sf/ff_gs_prog`).
- Mesa-side patch surface is three small hunks (`meson.options`, `meson.build`, `src/intel/meson.build`) plus the new directory, so rebasing is cheap.
- Pin the fork to a **stable release branch/tag**, not `main` (27.0.0-devel today), and rebase deliberately.
- Decide early between (a) no blorp: vk_meta for clears/blits + hand-written BLT-engine/graphics copies, zero LLVM dependency; or (b) blorp-ELK with Gen4 exec glue: less new code for colour blits, but requires `mesa_clc` at build time (`-Dmesa-clc=system` to keep LLVM off the target). Preference: start with (a); it also sidesteps blorp's lack of Gen4 depth/stencil paths.
- Trade-offs: carries a full Mesa tree (large, but already cloned); exposed to internal API churn in `src/vulkan/runtime` and ELK on each rebase; not upstreamable without the owner personally taking it through Mesa's process and policy.

### Option B: extend hasvk in place (gen 4.5 added to its genX list)

- Pro: reuses descriptor sets, image code, WSI, reloc batch chain as-is.
- Con: every draw/pipeline/meta path must be forked per gen (section 3.2-3.3); hasvk advertises a fixed, Gen7-level feature set; requires blorp (LLVM/CLC at build time); high regression risk to gen7/8; diverges permanently from upstream hasvk. Not recommended. Borrow code from it instead.

### Option C: out-of-tree driver linking against an installed Mesa

- Not viable: the Vulkan runtime, ELK, ISL, genxml pack headers and WSI are internal static libraries (`build_by_default : false`, hidden visibility, no installed headers; e.g. `src/intel/blorp/meson.build:56-66`, `vulkan_hasvk/meson.build:180-200`). The only way to do "out-of-tree" is to vendor Mesa as a subproject, which is Option A with extra indirection.

### Option D: layered approach (Vulkan implemented on top of crocus/OpenGL)

- No such layer exists in the Mesa tree (zink goes the other way, GL on Vulkan). Would inherit crocus's GL 2.1-level feature ceiling on Gen4 and cannot express Vulkan semantics efficiently. Rejected; listed only for completeness.

### Suggested repo layout for this project

```
Yes_We_Vul-can_x200/
  docs/research/...            (this document and siblings)
  third_party/mesa/            (pristine upstream reference, read-only)
  mesa/                        (the fork: git subtree or separate clone on a release branch,
                                with src/intel/vulkan_gen4/ and the three meson hunks)
  tools/                       (build scripts, jammy container definition, CTS runners)
```

Keeping `third_party/mesa` pristine alongside a working fork makes "what did upstream change" diffs trivial.

---

## 8. Open questions / needs hardware

1. **Compute and storage buffers.** ELK refuses compute, SSBO and scratch on `ver < 7`. Vulkan 1.0 core mandates compute pipelines and storage buffers. Options (emulate on CPU, abuse the media pipeline, ship a knowingly non-conformant subset) are a project-level decision for the feasibility/spec research task; nothing in Mesa solves this for Gen4. Verification pass: the spec statements are confirmed (see section 1 item 5), and the same required-limits table also mandates storage images (`maxPerStageDescriptorStorageImages` >= 4) and at least 12 uniform buffers per stage (`maxPerStageDescriptorUniformBuffers` >= 12), against crocus exposing 1 constant buffer per stage on Gen4 (`crocus_screen.c:169`). Whether the Gen4 binding table / ELK pull-constant path can serve 12 UBOs per stage is **UNVERIFIED**.
2. **Does the vec4 VS / Gen4 FS backend accept Vulkan-style NIR?** Needs a `g4x` compile test (e.g. under `intel_stub_gpu -p g4x` or a small harness calling `elk_compile_vs/fs` with `devinfo` for 0x2a42) - can be done without the laptop on a Linux build.
3. **Kernel 6.8 i915 on GM45:** render node present? `I915_PARAM_HAS_EXEC_FENCE_ARRAY`, `HAS_EXEC_ASYNC`, `HAS_EXEC_CAPTURE`, `HAS_EXEC_TIMELINE_FENCES`, `MMAP_VERSION`/mmap-offset, userptr, dma-buf sync-file export, context create/priority - all need to be read from the real machine (`intel_dev_info`, a small ioctl probe). Verification pass: Linux v6.8.12 source answers several of these at source level (the exec-related params are unconditional 1, userptr is permitted on GM45, relocations are permitted below gen12, contexts exist on gen4 - see sections 2.5 and 3.2); the on-machine probe is still needed for the render node, mmap versions, dma-buf sync-file and aperture/GTT sizes.
4. **Does the kernel preserve any render state across batches/contexts on Gen4**, or must each batch be self-contained (crocus assumes the latter)? Matters for multi-queue / multi-device Vulkan semantics. Verification pass: Linux v6.8.12 allocates a context image and emits `MI_SET_CONTEXT` for gen4 (section 2.5), so some state is preserved per GEM context; exactly which state is in the GM45 context image is the remaining open part (PRM + hardware).
5. **Aperture size and GTT limits on the X200s** (global GTT, no PPGTT): determines `maxMemoryAllocationSize`, heap sizes, and how many BOs a batch may reference; crocus tracks `aperture_space` per batch (`crocus_batch.c:368`).
6. **X server on Lubuntu 22.04**: is DRI3 + Present available with the DDX in use (modesetting+glamor vs xf86-video-intel)? If not, WSI must use the software (`sw_device`, MIT-SHM) path.
7. **Integer render targets / integer texturing, sRGB blending, and 16-bit UNORM blending on real G4X** - ISL says yes; crocus's GL 2.1 exposure barely tests it.
8. **32-bit float and depth texture linear filtering** is absent on G4X per ISL; confirm Vulkan's required format-feature table does not need it (it should not, but check `VK_FORMAT_D16_UNORM`/`D32_SFLOAT` shadow sampling requirements against what `SAMPLER_STATE` on Gen4.5 can do).
9. **Exact semantics of `caps->clip_planes = verx10 < 45 ? 6 : 1`** (`crocus_screen.c:359`; verification pass: resolved - 1 means `MAX_CLIP_PLANES` per `docs/gallium/screen.rst:613-614`) and how user clip distances are implemented on G4X (clip kernel vs VS) - affects `shaderClipDistance`.
10. **Multiview on Gen4** (required for 1.1 as a feature that must be supported): no layered rendering from VS; needs per-view draw replay. Confirm against the spec task and check `nir_lower_multiview.c` applicability. Verification pass: the requirement is confirmed in the registry shipped with Mesa - `src/vulkan/registry/vk.xml:20745-20748` lists `multiview` (`VkPhysicalDeviceMultiviewFeatures`) under "Feature requirements" of `VK_VERSION_1_1` (the only unconditional one; `shaderDrawParameters` and `storageBuffer16BitAccess` are conditional, `:20749-20754`).
11. **MSAA:** none on Gen4 (ISL). Vulkan requires only `VK_SAMPLE_COUNT_1_BIT` plus 4x for some limits (`framebufferColorSampleCounts` minimum is 1 and 4) - conformance implication to be settled by the spec task. Verification pass: confirmed in Vulkan-Docs `chapters/limits.adoc` required-limits table - `framebufferColorSampleCounts` and `sampledImageColorSampleCounts` both have the required value `(VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT)`. The first sentence of this item ("Vulkan requires only `VK_SAMPLE_COUNT_1_BIT`") is therefore wrong as written: 4x MSAA is a core 1.0 requirement, and Gen4 without MSAA cannot meet it in hardware.
12. **`intel_stub_gpu -p g4x` with crocus**: does driver init succeed under the no-op shim? Determines how much CI can run on the dev machine.
13. **Mesa release branch to pin**: which stable branch still contains crocus/ELK/hasvk and has the mature `vk_shader`/`vk_meta` runtime; and what Meson/LLVM that branch needs versus Ubuntu 22.04 packages.
14. **Windows 7 dual-boot**: Mesa has no Vulkan driver path for Windows kernel drivers (`meson.build:289-291`); a Windows 7 ICD would need a WDDM 1.1 escape/kernel interface to the Intel GMA driver that nothing in this tree provides. Out of scope for this map; treat as a separate feasibility question.
15. **Upstream attitude** towards a Gen4 Vulkan driver, and the current maintenance cadence of crocus/hasvk/ELK (shallow clone prevented history analysis).

---

## 9. Sources

All sources are files in the local checkout `C:\code\GIT\Yes_We_Vul-can_x200\third_party\mesa` at commit `bb986060e01093a611b962b32fcc90b8d961b706`. No URLs were fetched by the original author; the URLs fetched by the verification pass are listed in the verification log below.

Build / top level
- `VERSION`, `meson.build`, `meson.options`, `src/meson.build`, `AGENTS.md`, `CLAUDE.md`, `GEMINI.md`, `CODEOWNERS`, `licenses/` (listing), `subprojects/` (listing)

Docs
- `docs/features.txt`, `docs/amber.rst`, `docs/license.rst`, `docs/submittingpatches.rst`, `docs/envvars.rst` (grep), `docs/drivers/` (listing), `docs/drivers/panfrost.rst` (AI policy section), `docs/vulkan/` (listing), `docs/systems.rst` (grep)

Intel common
- `src/intel/meson.build`
- `src/intel/dev/intel_device_info.c`, `src/intel/dev/i915/intel_device_info.c`, `include/pci_ids/crocus_pci_ids.h`
- `src/intel/genxml/gen40.xml`, `gen45.xml`, `gen50.xml` (size only), `genxml/meson.build`, `genX_pack.h`, `gen_macros.h`
- `src/intel/isl/meson.build`, `isl_gfx4.c`, `isl.c`, `isl_format.c`, `isl.h`, `isl_priv.h`
- `src/intel/blorp/meson.build`, `blorp_genX_exec_elk.h`, `blorp_elk.c`, `blorp.c`, `blorp_blit.c`, `blorp_clear.c` (grep)
- `src/intel/common/` (listing, `meson.build` grep), `src/intel/decoder/intel_batch_decoder.c`, `decoder/meson.build`
- `src/intel/tools/meson.build`, `tools/README.md`, `tools/intel_stub_gpu.in`, `tools/intel_noop_drm_shim.c` (grep)

ELK
- `src/intel/compiler/meson.build`, `src/intel/compiler/elk/meson.build`, `elk_compiler.c`, `elk_compiler.h`, `elk_fs.cpp`, `elk_fs_nir.cpp`, `elk_fs_generator.cpp`, `elk_nir.c`, `elk_lower_logical_sends.cpp`, `elk_eu_emit.c`, `elk_compile_clip.c`, `elk_compile_sf.c`, `elk_compile_ff_gs.c`

crocus / iris
- `src/gallium/drivers/crocus/meson.build`, `crocus_batch.c`, `crocus_bufmgr.c`, `crocus_blorp.c`, `gen4_blorp_exec.h`, `crocus_blit.c`, `crocus_clear.c`, `crocus_draw.c`, `crocus_context.c`, `crocus_formats.c`, `crocus_program.c`, `crocus_screen.c`, `crocus_state.c`, `crocus_todo.txt`
- `src/gallium/drivers/iris/meson.build`, `iris/i915/iris_kmd_backend.c`, `iris_state.c` (size)

hasvk
- `src/intel/vulkan_hasvk/meson.build`, `anv_device.c`, `anv_batch_chain.c`, `anv_allocator.c`, `anv_gem.c`, `anv_queue.c`, `anv_wsi.c`, `anv_blorp.c`, `anv_pipeline.c`, `anv_nir_lower_multiview.c`, `genX_cmd_buffer.c`, `genX_pipeline.c`, `gfx7_cmd_buffer.c`, `gfx8_cmd_buffer.c` (greps), `anv_private.h` (grep)

Vulkan runtime / other drivers
- `src/vulkan/runtime/` (listing; `vk_render_pass.c`, `vk_pipeline.c`, `vk_shader.c`, `vk_shader.h`, `vk_meta.h`, `vk_meta_*.c`, `vk_device.h`, `vk_queue.c`, `vk_sync*.c`, `vk_drm_syncobj.c` by grep/line count), `src/vulkan/util/` (listing), `src/vulkan/wsi/` (listing, `wsi_common.h`, `wsi_common_x11.c`)
- `src/compiler/meson.build`, `src/compiler/nir/` (listing of lowering passes), `src/compiler/clc/meson.build`, `src/compiler/spirv/meson.build` (grep)
- LOC and runtime-usage greps over `src/nouveau/vulkan`, `src/kosmickrisp/vulkan`, `src/broadcom/vulkan`, `src/panfrost/vulkan`, `src/imagination/vulkan`, `src/asahi/vulkan`, `src/microsoft/vulkan`, `src/gallium/frontends/lavapipe`, `src/intel/vulkan`, `src/amd/vulkan`

LOC method: `find <dir> -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name '*.hpp' -o -name '*.rs' -o -name '*.py' -o -name '*.m' -o -name '*.cl' \) | xargs cat | wc -l` (raw lines including comments and blanks; `.cc`, `.xml`, `.y`, `.l` excluded).

---

## Verification log (independent pass)

Date: 2026-11-22. Method: every key claim was re-checked by opening the cited file at the cited line in `third_party/mesa` (HEAD `bb986060e01093a611b962b32fcc90b8d961b706`, `VERSION` = `27.0.0-devel`, both re-read), re-running the line counts and greps, and - where the document had left a kernel or specification question open - fetching the primary source. Nothing under `third_party/` was modified. No Intel PRM was consulted in this pass, so statements about what the *silicon* can do rest on Mesa/kernel source only.

### External sources fetched

| Source | URL | Used for |
|---|---|---|
| Linux v6.8.12 i915 (`gt/intel_engine_cs.c`, `gt/intel_ring_submission.c`, `gem/i915_gem_context.c`, `gem/i915_gem_userptr.c`, `gem/i915_gem_execbuffer.c`, `i915_getparam.c`, `i915_pci.c`) | `https://raw.githubusercontent.com/gregkh/linux/v6.8.12/drivers/gpu/drm/i915/<path>` | GEM contexts on gen4, getparam values, userptr, relocations, GM45 engine mask |
| Vulkan specification sources, `main` branch (`chapters/devsandqueues.adoc`, `chapters/limits.adoc`, `chapters/features.adoc`) | `https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/<file>` | compute-queue requirement, required limits |
| Nouveau contribution policy | `https://nouveau.freedesktop.org/Humanity.html` | scope of the AI restriction on `src/nouveau` |
| Ubuntu package index | `https://packages.ubuntu.com/jammy/<pkg>`, `https://packages.ubuntu.com/jammy-updates/<pkg>` | distro versions of meson, python3, mako, libdrm, spirv-tools, llvm-15, LLVMSPIRVLib, glslang |

Caveats: the kernel tag is the stable tree's v6.8.12, not the laptop's custom build, whose config and patches are unknown. The Vulkan-Docs fetch is the current `main` branch, not a 1.1-era snapshot; the quoted requirements are 1.0-core rows of the required-limits table. `docs.vulkan.org` returned HTTP 403 to a scripted fetch, so the rendered specification was not used. `featurerequirements.adoc` is generated from `vk.xml`, so the copy in `third_party/mesa/src/vulkan/registry/vk.xml` (header version 368) was used for feature requirements. The Nouveau page was read through a summarising fetch tool, not as raw text.

### Outcome per key claim

| # | Claim (short) | Outcome | How checked |
|---|---|---|---|
| 1 | GM45 0x2a42 device info | Confirmed | `crocus_pci_ids.h:8`, `intel_device_info.c:53`, `:140-158` read line by line; every listed field matches |
| 2 | gen40/gen45 genxml contents, no media/GPGPU | Confirmed | struct/instruction names listed by script; no `MEDIA_*`/`GPGPU_*` instruction in either file. Minor: `3DSTATE_AA_LINE_PARAMETERS` is new in gen45, not an override |
| 3 | ELK: vec4 VS, scalar FS, clip/SF/ff_gs compilers | Confirmed | `elk_compiler.c:26-38`; `elk_compiler.h:1469`, `1485`, `1547`; `crocus_program.c:2045`, `2199`, `2292`, `2470-2480` |
| 4 | ELK has no compute/SSBO/shared/scratch below gen7; Vulkan mandates compute and storage buffers | Confirmed, strengthened | All seven asserts read. Added: vec4 backend asserts `ver == 7` for SSBOs. Spec side confirmed from Vulkan-Docs; storage images found to be an additional mandatory item |
| 5 | hasvk is gen 7/7.5/8 only | Confirmed | `anv_device.c:1603`, `vulkan_hasvk/meson.build:101-103` |
| 6 | hasvk relocation path; 1.2 in reloc mode | Confirmed with correction | `anv_device.c:1689-1690`, `1755-1756`, `762`, `975-976`. Correction: drirc `report_vk_1_3_version` overrides the 1.2 fallback |
| 7 | hasvk built on Gen7+ packets, PPGTT, blorp | Confirmed | `GENX(...)` usage count re-run over the same file set (e.g. `PIPE_CONTROL` 33, `MI_PREDICATE` 12, `GPGPU_WALKER` 1, `3DSTATE_URB_VS` 1); `anv_batch_chain.c:594`, `635`, `1027`; `anv_blorp.c` entry points at `:417-1516`; `wc -l` figures match except the directory total (40,583, not 40,714) |
| 8 | crocus: relocations, two buffers, unconditional GEM context, Gen4 state emission | Confirmed | `crocus_batch.c:178-183`, `209-210`, `227-228`, `525`; all fifteen `crocus_state.c` line citations land on the named function or packet |
| 9 | crocus blorp on Gen4, BLT first, util_blitter for depth/stencil, no fast clears | Confirmed with clarifications | `crocus_blorp.c:46-50`, `crocus_blit.c:404-409`, `684-689`, `775-779`, `crocus_clear.c:402-403`, `642-646`, `695-698`, `blorp_elk.c:193-242`, `blorp_genX_exec_elk.h:425`, `543-594`. Clarified: `:402-403` gates depth fast clears only; "BLT engine" is BLT commands on the render ring |
| 10 | ISL Gen4 limits and format table | Confirmed with citation fixes | `isl_gfx4.c` read in full; `isl.c:4025-4027`, `4400-4406`; format rows re-read. Fixed `:118` -> `:108`, added `:127`, corrected BC row ranges |
| 11 | crocus Gen<6 caps | Confirmed | `crocus_screen.c:147-150`, `169`, `346`, `350`, `356-357`, `368-369`, `402`; `docs/features.txt:39`, `72` |
| 12 | Vulkan runtime facilities; nvk best template | Partly confirmed, two corrections | All runtime line citations and LOC figures reproduce. Corrections: tu does not use `vk_device_shader_ops`; nvk needs Rust beyond NAK (NIL + an in-driver crate) and `mesa_clc`, and `src/nouveau` is AI-restricted for changes. "Best template" is a judgement, not a checkable fact |
| 13 | vk_meta buffer copy/fill are compute | Confirmed, strengthened | `vk_meta_copy_fill_update.c` shader-name list: image-to-buffer has no graphics variant at all |
| 14 | Build requirements | Confirmed | `meson.build:9`, `13-14`, `738-764`, `779-792`, `937-971`, `1160-1174`, `1189-1192`, `1233-1234` |
| 15 | crocus/hasvk force CLC; `-Dmesa-clc=system` escape; ELK/ISL/genxml/runtime CLC-free | Confirmed | `meson.build:1028-1049`, `2031-2037`, `2101-2145`; `blorp/meson.build:8-28`, `56-87`; grep for `clc`/`llvm` over the listed meson files returned nothing; every `prog_mesa_clc` use in the tree enumerated - in `src/intel` only `blorp` and `shaders` use it |
| 16 | DRM drivers cannot be configured on Windows | Downgraded | Cited lines confirmed, but they show default selection only. No configure-time error found for crocus; build failure is inferred from `dep_libdrm = null_dep` and Linux-only includes. Marked UNVERIFIED for "configure" |
| 17 | Licence and AI policy | Confirmed | `meson.build:8`; `AGENTS.md` read in full (`CLAUDE.md`/`GEMINI.md` are symlinks to it); `docs/submittingpatches.rst:46-99`; `docs/drivers/panfrost.rst:133-152`; `docs/amber.rst`; greps for deprecation/legacy-hardware wording returned nothing. One line number fixed (`AGENTS.md:17` -> `:18` for `src/imagination`) |

### Additional errors found (not among the self-reported key claims)

- Open question 11 stated "Vulkan requires only `VK_SAMPLE_COUNT_1_BIT`"; the required-limits table demands 1x and 4x for both `framebufferColorSampleCounts` and `sampledImageColorSampleCounts`. Corrected in place.
- Section 3.2 multiview row cited `docs/features.txt:178` (`GL_ARB_fragment_layer_viewport`); the relevant line is `:315` (`GL_ARB_shader_viewport_layer_array`). Corrected.
- Section 4.1 named turnip as a `vk_device_shader_ops` user. Corrected.
- Section 4.2 said nvk needs Rust only for NAK and omitted that `src/nouveau` is AI-restricted. Corrected.
- Section 4.1 implied every vk_meta image/buffer copy has a graphics variant; image-to-buffer does not. Corrected.
- Section 3.1 line total 40,714 not reproducible (40,583). Corrected.
- Section 2.3 format-table line numbers (`:118`, BC ranges) and section 4.2 `AGENTS.md:17`. Corrected.

### Items upgraded from UNVERIFIED

- GEM context creation and hardware context switching on gen4 (section 2.5, open question 4): confirmed at kernel-source level.
- `pipe_caps.clip_planes = 1` meaning (section 2.5, open question 9): confirmed from `docs/gallium/screen.rst`.
- Ubuntu 22.04 tool versions (section 5.1): confirmed from the package index.
- Kernel exec/fence/userptr parameters hasvk probes for (section 3.2, open question 3): confirmed at kernel-source level to be generation-independent; hardware probe still required.

### Still unverified after this pass

- Anything requiring the laptop: render node, aperture and GTT sizes, DRI3/Present availability, real behaviour of userptr and context switching on GM45.
- Anything requiring a Linux build: `intel_stub_gpu -p g4x` with crocus, whether the vec4 VS and Gen4 FS generators accept Vulkan-style NIR, whether meson configures crocus on Windows.
- Anything requiring an Intel PRM: contents of the GM45 hardware context image, per-primitive render-target array index on Gen4, integer render-target behaviour.
- Whether 12 uniform buffers per stage (Vulkan required limit) are reachable through the Gen4 binding table and ELK pull-constant path.
- `mi_builder.h` minimum generation (left as marked in section 2.6).
- Upstream appetite for a Gen4 Vulkan driver and maintenance cadence of crocus/hasvk/ELK (shallow clone; no upstream discussion fetched).
