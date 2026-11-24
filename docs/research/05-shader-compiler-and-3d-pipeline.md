# 05 - Shader compiler and 3D pipeline mapping (SPIR-V / Vulkan state -> Gen4.5 fixed function + EUs)

Research pass only; no driver code. Date: 2026-11-22.
Target: Intel GM45 / GMA 4500MHD (`verx10 == 45`, `INTEL_PLATFORM_G4X`, PCI 8086:2a42).

Citation conventions

- `mesa:<path>:<line>` = file under `third_party/mesa` (upstream main, commit `bb986060e010`, 27.0.0-devel, 2026-11-22). Line numbers are from that checkout.
- `PRM-V2 §x` / `PRM-V4 §x` = Intel "G45: Volume 2: 3D/Media" (doc 321393-001, rev 2.0a, Feb 2009) and "G45: Volume 4: Subsystem and Cores" (doc 321395-001, rev 2.0a). Both PDFs were downloaded from Intel and read as text (`pdftotext -layout`); section numbers are quoted, page numbers only where the text dump shows them unambiguously.
- **UNVERIFIED** = not confirmed from a source in this pass. **SPECULATIVE** = a design idea, not an existing implementation.

---

## 1. Bottom line

1. **The Gen4.5 pipeline and a working compiler for it already exist in Mesa** (`src/intel/compiler/elk` + `src/gallium/drivers/crocus`). elk compiles VS (vec4/Align16 backend only) and FS (scalar SIMD8/SIMD16 backend) for `ver == 4`, plus the three driver-supplied fixed-function kernels the hardware needs: CLIP, SF (setup) and an optional GS used only to decompose quads / quad strips / line loops. No GS/TCS/TES/CS stage compiles for gen4.
2. **elk's Vulkan-facing paths stop at gen7.** hasvk only builds gen 7.0/7.5/8.0 (`mesa:src/intel/vulkan_hasvk/meson.build:98-100`). SSBO load/store assert `devinfo->ver >= 7` in the FS backend (`mesa:src/intel/compiler/elk/elk_fs_nir.cpp:5220,5259`) and `devinfo->ver == 7` in the vec4 backend (`mesa:src/intel/compiler/elk/elk_vec4_nir.cpp:462,524`). Storage images, shared memory, scratch load/store, compute payload and timestamps are gen7+ as well.
3. **The hardware is less limited than the software.** PRM-V4 §5.10 documents data-port messages on G45 that Mesa never used for API-visible buffers: OWord Block Read/Write, OWord Dual Block Read/Write, DWord Scattered Read/Write (all on `SURFTYPE_BUFFER`; out-of-bounds reads return 0 and out-of-bounds writes are dropped for the two OWord messages, while the DWord Scattered text is **self-contradictory** on this point - see §3.4 and the verification log) and Media Block Read/Write (2D surfaces). The sampler has `ld` (texelFetch, including `SURFTYPE_BUFFER`), `resinfo`, `sample_l`, `sample_b`, `sample_g` (explicit gradients), shadow compares and texel offsets. That is enough raw capability for UBO pull, read-only SSBOs, texel buffers and input attachments; write paths are plausible but unproven.
4. **What Vulkan 1.1 strictly requires is narrower than it first looks.** The only required features are `robustBufferAccess` (1.0) and `multiview` (1.1) (`mesa:src/vulkan/registry/vk.xml:20389,20747`). Geometry and tessellation shaders, `fragmentStoresAndAtomics`, `vertexPipelineStoresAndAtomics`, `fillModeNonSolid`, `independentBlend`, `dualSrcBlend`, `shaderClipDistance`, `multiViewport`, `wideLines`, `largePoints` are all optional. Consequently VS/FS need only *read* access to storage buffers/images; writes are mandatory only in the compute stage. (Verified against Vulkan 1.1.127 §30.1 "Feature Requirements". Note this is a statement about *feature bits* only: mandatory limits, mandatory formats - including one complete compressed-texture family - and the unconditional SPIR-V capabilities are separate obligations; see `02-hardware-vs-vulkan-1.1-gap.md`.)
5. **The three hard blockers on the shader side are:** (a) the **compute stage** - there is no GPGPU pipeline on gen4 and nothing in elk/crocus for it; (b) **storage-image/SSBO writes** (needed by compute) with no typed/untyped surface messages; (c) **multiview** without layered rendering support in elk for gen<6. A fourth blocker outside the compiler is **4x MSAA**, which the Required Limits table demands (`framebufferColorSampleCounts` must include `VK_SAMPLE_COUNT_4_BIT`) and gen4 has no multisampling at all (`mesa:src/intel/compiler/elk/elk_nir.c:557-564`).
6. **Most realistic shape:** reuse elk unchanged where possible (VS vec4, FS scalar, clip/sf/ff_gs kernels, EU emitter, register allocator), add gen4 lowering for Vulkan resource access (UBO pull exists; add SSBO/texel-buffer/storage-image *reads*), run **compute on the CPU** (SPECULATIVE), and implement multiview by draw replication first.
7. **Untested territory:** crocus on G41/G45 exposes only GLSL 1.20 / ES 1.00 in CI (`mesa:src/gallium/drivers/crocus/ci/crocus-g41-fails.txt:97`), so every GLSL-1.30+ feature that SPIR-V takes for granted (integer ops, `texelFetch`, `textureSize`, flat integer varyings, `gl_VertexID`/`gl_InstanceID`) has code in elk for gen4 but essentially no CI coverage on this hardware.

---

## 2. The Gen4 / Gen4.5 3D pipeline

### 2.1 Stages are "unit state" objects, not 3DSTATE_xx commands

Gen4/5 has no `3DSTATE_VS`/`3DSTATE_PS`. Each fixed-function unit is described by an indirect state structure in the general-state buffer, and one command points at all of them:

| Unit | State struct (genxml) | Kernel supplied by | Notes |
|---|---|---|---|
| VF | `3DSTATE_VERTEX_BUFFERS`, `3DSTATE_VERTEX_ELEMENTS`, `3DSTATE_INDEX_BUFFER` | none (fixed) | writes vertex elements into a VUE in the URB |
| VS | `VS_STATE` (`mesa:src/intel/genxml/gen40.xml:495`) | application shader (elk vec4) | reads attributes from the VUE, overwrites it with outputs |
| GS | `GS_STATE` (`gen45.xml` override) | driver "ff_gs" kernel, optional | only for QUADLIST/QUADSTRIP/LINELOOP decomposition |
| CLIP | `CLIP_STATE` (`gen45.xml` override, length 11) | **driver kernel, always** (`elk_clip*.c`) | fixed function does clip *test*; the kernel does the actual clipping |
| SF | `SF_STATE` (`gen45.xml` override, length 8) | **driver kernel, always** (`elk_compile_sf.c`) | computes per-attribute interpolation coefficients |
| WM | `WM_STATE` (`gen45.xml` override, length 8) | application shader (elk FS) | one kernel start pointer used on gen4 |
| CC | `COLOR_CALC_STATE` (`gen40.xml:174`), `CC_VIEWPORT` | none | depth/stencil/alpha test, blend, logic op |

`3DSTATE_PIPELINED_POINTERS` carries pointers to VS, GS (+enable), CLIP (+enable), SF, WM and CC state (`gen40.xml:720`; emitted at `mesa:src/gallium/drivers/crocus/crocus_state.c:370-393`). Anything that changes a unit state re-uploads the struct and re-emits pipelined pointers, then `URB_FENCE` and `CS_URB_STATE` (`crocus_state.c:7574-7586`).

Kernel pointers are relocations into a program-cache BO on gen4 (`KSP()` at `crocus_state.c:4883-4884`), all relative to `STATE_BASE_ADDRESS` (general state, surface state, indirect object bases only on gen4: `gen40.xml:879-895`; no dynamic-state or instruction base).

Consequence for a Vulkan driver: `VkPipeline` creation cannot produce a finished state blob on its own. CLIP and SF kernels are keyed on primitive type, VUE layout, FS interpolation modes, provoking vertex, polygon mode and offset (`mesa:src/gallium/drivers/crocus/crocus_program.c:2066-2186`, `2220-2265`). With Vulkan 1.1 (no extended dynamic state) all of those are static pipeline state, so the kernels can be compiled at pipeline creation.

### 2.2 CLIP and SF are programmable kernels supplied by the driver

- `elk_compile_clip()` (`mesa:src/intel/compiler/elk/elk_compile_clip.c:20-80`) selects one of four hand-written EU programs: triangle clip, unfilled (polygon mode line/point, including offset and edge flags), line clip, point clip. They run in `single_program_flow` mode with mask control disabled.
- `elk_compile_sf()` (`mesa:src/intel/compiler/elk/elk_compile_sf.c`, 863 lines) produces the setup kernel that reads 1-3 VUEs and writes plane equations (a0, dA/dx, dA/dy) for each varying, handles flat shading by copying the provoking vertex, two-sided colour, perspective vs. non-perspective interpolation (`interp_mode[]`), and point-sprite coordinate replacement (`crocus_program.c:2244-2256`).
- Clip mode on gen4 is `ELK_CLIP_MODE_NORMAL`; `CLIP_NON_REJECTED` is used when unfilled polygons need the kernel to see everything (`crocus_program.c:2090-2093`, `2142-2148`).
- The 965 "negative rhw" bug workaround applies only to `verx10 == 40` (`mesa:src/intel/compiler/elk/elk_compiler.c:32`); G45 instead sets `NegativeWClipTestEnable` (`crocus_state.c:6720-6722`).

These files are generation-generic C using the EU emitter and can be reused as-is; they are not NIR based.

### 2.3 URB and URB_FENCE

The URB is a small on-chip buffer shared by VS, GS, CLIP, SF and CS (constant) entries. Software partitions it with `URB_FENCE` (`gen40.xml:904-921`) and sizes entries in 512-bit (64-byte) units.

- crocus limits (inherited from i965): VS 16..32 entries (64 preferred on G45), entry size 1..5 units; GS 4..8; CLIP 5..10; SF 1..8 entries of up to 12 units; CS 1..4 entries of up to 32 units (`crocus_state.c:672-684`, `743-751`).
- G4X URB size is 384 units (`mesa:src/intel/dev/intel_device_info.c:153-154`).
- The hardware field itself allows 1..32 units per entry (PRM-V2, VS_STATE "URB Entry Allocation Size": "Range [0,31] = [1,32] 512-bit units"). The 5-unit VS limit is a software choice. Correction (verification pass): the `max_entry_size` column of that crocus table is declared but **never read** - only `min_entry_size` is referenced (`crocus_state.c:704-711`) - so crocus does not actually enforce 5 units; the effective bound is `max_varyings = 16` plus the header.

### 2.4 VUE layout and limits

On gen<6 the VUE map is always the fixed/packed layout (`mesa:src/intel/compiler/elk/elk_vue_map.c:55-56`) and starts with a 3-slot header (`elk_vue_map.c:101-112`):

| Slot | Content |
|---|---|
| 0 | `VARYING_SLOT_PSIZ` - dwords 0-3: indices, point width, clip flags |
| 1 | `ELK_VARYING_SLOT_NDC` - NDC position, **computed by the VS kernel** |
| 2 | `VARYING_SLOT_POS` - clip-space position |
| 3.. | user varyings, contiguous |

- The VS kernel does the perspective divide itself (`emit_ndc_computation()`, `mesa:src/intel/compiler/elk/elk_vec4_visitor.cpp:1015-1017`) because `CLIP_STATE.VertexPositionSpace = VPOS_NDCSPACE` (`crocus_state.c:6695`).
- Point size is packed into header dword 3 as U8.3 at bit 8, with user clip flags in the low bits (`elk_vec4_visitor.cpp:817-852`).
- PRM-V2 Table 2-2 ("VUE Vertex Header") additionally defines **Render Target Array Index** (D0, 11 bits) and **Viewport Index** (D1) in the header, routed to the PS payload and the RT-write message header. Correction (verification pass): the PRM's "(even if disabled)" read-back wording is attached to the **Viewport Index** only; for the Render Target Array Index it says "read back by the GS unit (for all exiting vertices) and the Clip unit (for all clip-generated vertices)" without stating what a disabled GS does. elk writes zero there on gen<6 (`elk_vec4_visitor.cpp:878-879` when nothing else is in the header; otherwise the header temporary is zero-initialised at 828 and written at 877). See §6.2.
- With `shaderClipDistance`, `VARYING_SLOT_CLIP_DIST0/1` also take ordinary VUE slots on gen<6 (they fall into the "builtins" loop, `elk_vue_map.c:173-180`), so 3 + 2 + 16 = 21 slots = 6 URB units; that exceeds the (unenforced) 5 in the crocus table but is far below the hardware's 32.
- Varying budget: crocus reports `max_varyings = 16` for gen<6 (`mesa:src/gallium/drivers/crocus/crocus_screen.c:402`). 3 header slots + 16 varyings = 19 slots = 5 URB units, exactly the software limit. Vulkan requires `maxVertexOutputComponents`/`maxFragmentInputComponents` >= 64 = 16 vec4, so this is just enough.
- VS input and output share one URB entry: `urb_entry_size = DIV_ROUND_UP(MAX2(nr_attribute_slots, vue_map.num_slots), 4)` on gen<6 (`mesa:src/intel/compiler/elk/elk_vec4.cpp:2620-2626`).
- A VUE that does not fit in one message is written with several URB writes (max message length 15 registers; `elk_vec4_visitor.cpp:1019-1047`).

### 2.5 CURBE (CONSTANT_BUFFER) - push constants

One constant buffer, pointed to by `CONSTANT_BUFFER` (`gen40.xml:781-790`, 6-bit length in 64-byte units), is copied into the URB "CS" entry and delivered to VS, CLIP and WM threads as payload registers. Each unit state selects its slice with `ConstantURBEntryReadOffset/Length`.

- Layout in crocus: `[WM consts][clip planes][VS consts]` (`crocus_state.c:889-897`), with an assert that the total is <= 32 units (`crocus_state.c:866-876`). (The comment there says "128 EU registers, or 1024 floats"; 32 x 64 bytes is 2048 bytes = 512 floats = 64 EU registers. The code limit of 32 units is what matters; the comment's arithmetic is inconsistent.)
- Compiler limits: FS pushes at most 16 EU registers = 128 floats on gen4/5 (`mesa:src/intel/compiler/elk/elk_fs.cpp:1941-1947`); VS pushes at most 32 registers = 256 floats (`elk_vec4.cpp:1529-1535`). Everything else becomes a pull load.
- The clip kernel takes 6 fixed planes plus enabled user planes from CURBE (`crocus_state.c:954-988`) - but only when user clip planes are enabled (`nr_clip_regs` is 0 otherwise, `crocus_state.c:843-846`; `curb_read_length = 0`, `elk_clip_tri.c:28-35`). Without user planes the kernel loads the six fixed planes as immediates (`elk_clip_util.c:39-45`).
- Erratum-like requirement: "The pre-gen6 VS requires that some push constants get loaded no matter what, or the GPU would hang" (`elk_vec4.cpp:1566-1576`, `crocus_state.c:857-862`).
- Vulkan mapping: 128 bytes of push constants = 32 floats = 4 EU registers per stage - fits easily. The remaining FS budget (12 registers = 384 bytes) can hold pushed UBO ranges, which is what `elk_nir_analyze_ubo_ranges` + `upload_shader_consts()` already do (`crocus_state.c:910-950`).

### 2.6 Binding tables, surface state, sampler state

- `3DSTATE_BINDING_TABLE_POINTERS` has five pointers - VS, GS, CLIP, SF, PS (`gen40.xml:601-611`). Binding table index is 8 bits; 255 means "stateless" (PRM-V4 §5.2.2 / §5.10.1.1).
- `RENDER_SURFACE_STATE` on G45 is 6 dwords (`gen45.xml`), with `SURFTYPE_1D/2D/3D/CUBE/BUFFER/NULL`, **per-surface `Color Blend Enable` and `Color Buffer Component Write Disables`**, `Render Cache Read Write Mode`, `Minimum Array Element`, `Render Target View Extent`, and X/Y offset (tile offset; gen45 addition).
- Sampler state is a table of 4-dword `SAMPLER_STATE` entries pointed to from `VS_STATE`/`WM_STATE` (`crocus_state.c:6800`, `7245-7246`). The sampler index in the message descriptor is 4 bits (PRM-V4 §4.8.1.1: "Range = [0,15]"), and elk emits `sampler_index.ud % 16` (`mesa:src/intel/compiler/elk/elk_fs_generator.cpp:1094`). 16 samplers per stage is a hard limit on gen4; crocus reports 16 (`crocus_screen.c:181-183`). Vulkan needs 16.
- VS texturing works (SIMD4x2 messages, `VS_STATE.SamplerStatePointer`).

### 2.7 Vertex fetch: buffers, elements, instancing, system values

- **Limits:** "Up to 18 vertex elements are supported" and "Range: [0,16] (Up to 17 VBs are supported)" (PRM-V2, 3DSTATE_VERTEX_ELEMENTS / VERTEX_ELEMENT_STATE text). Vulkan needs 16 bindings and 16 attributes: 16 attributes + 1 system-value element + 1 draw-parameter element = 18 elements, and 16 bindings + up to 2 internal buffers = 18 buffers, **one more than the 17 available**. A shader using 16 bindings *and* both internal buffers would not fit. In practice crocus uses a VB for `draw_params` only when base vertex/base instance are read, and another for derived params (`crocus_state.c:7600-7645`); VertexID/InstanceID come from the VF with no buffer. Needs care but is not a blocker.
- **Instancing is native on gen4:** `VERTEX_BUFFER_STATE` has `Buffer Access Type` (VERTEXDATA/INSTANCEDATA) and `Instance Data Step Rate` (`gen40.xml:473-483`); `3DPRIMITIVE` has `Instance Count`, `Start Vertex Location`, `Base Vertex Location` (`gen40.xml:582-599`). The gen4.0 3DPRIMITIVE has no `Start Instance Location` (dword 4 is undefined in `gen40.xml:582-599`), but the **G45 override adds it**: `Start Instance Location` at dword 4 (`gen45.xml:370`), and PRM-V2 3DPRIMITIVE DW4 documents it ("VBIndex = StartInstanceLocation; if (VB.InstanceDataStepRate > 0) VBIndex += InstanceID/VB.InstanceDataStepRate"); the 965/G35 Vol 2 text has no such field. Correction (verification pass): crocus does **not** program it on G45 - the assignment at `crocus_state.c:8046` is inside `#if GFX_VER >= 5` (line 8045), and a G45 build has `GFX_VER == 4`. So `firstInstance` is native on G45 according to the PRM and genxml, but there is **no Mesa precedent** for it on this hardware (UNVERIFIED on hardware). The VF-generated `InstanceID` in that pseudocode is the zero-based instance counter, i.e. `STORE_IID` should not include the start instance.
- **Vertex buffer pitch is one byte short of the Vulkan minimum:** `VERTEX_BUFFER_STATE.Buffer Pitch` is "Format: U11 count of Bytes, Range: [0,2047] Bytes" (PRM-V2 §3.4.2; `gen40.xml:474`, bits 10:0; gen5 widens it to 12 bits, `gen50.xml:271`), while the Required Limits table demands `maxVertexInputBindingStride` >= 2048. `maxVertexInputAttributeOffset` 2047 does fit the 11-bit `Source Element Offset`. See `02-hardware-vs-vulkan-1.1-gap.md`. (Added in verification pass.)
- **gl_VertexIndex / gl_InstanceIndex:** `VFCOMP_STORE_VID` / `VFCOMP_STORE_IID` component controls exist on gen4 (`gen40.xml:92-101`). crocus appends an extra vertex element with components (firstvertex, baseinstance, VID, IID) (`crocus_state.c:7675-7692`) and elk rewrites the system-value intrinsics to `load_input` of that element (`mesa:src/intel/compiler/elk/elk_nir.c:271-316`). `vertex_id_zero_based` + `lower_base_vertex` are set (`mesa:src/intel/compiler/elk/elk_nir_options.c:32-33`), so Vulkan's `gl_VertexIndex` (= zero-based id + first vertex) and `gl_InstanceIndex` (= instance id + base instance) are built from these four components.
- `VERTEX_BUFFER_STATE.Max Index` exists on gen4 (`gen40.xml:481`); crocus leaves it unset for gen4 and only programs `EndAddress` on gen5+ (`crocus_state.c:5856-5861`). Relevant to `robustBufferAccess` for vertex fetch - see open questions. PRM-V2 §3.4.2 defines the semantics: "If non-zero (bounds-checking enabled), this field defines the maximum (inclusive) structure index accessible ... Use of an index larger than the Max Index returns 0 for all components ... If zero, bounds checking is disabled"; smallest checkable buffer is 2 entries. So crocus on G45 runs with vertex-fetch bounds checking off.
- Attribute formats the VF cannot convert are fixed up in the shader via `gl_attrib_wa_flags` (`crocus_state.c:4726-4735`, `elk_nir_attribute_workarounds.c`).

### 2.8 Primitive topologies and the fixed-function GS

Topology enum on gen4 (`gen40.xml:59-81`): POINTLIST, LINELIST, LINESTRIP, TRILIST, TRISTRIP, TRIFAN, QUADLIST, QUADSTRIP, the four `_ADJ` types, TRISTRIP_REVERSE, POLYGON, RECTLIST, LINELOOP, and several `_BF`/`_CONT` variants.

- All Vulkan topologies without GS/tessellation (point list, line list/strip, triangle list/strip/fan) are native. Adjacency topologies need `geometryShader`; patch lists need `tessellationShader`.
- The ff_gs kernel is needed only for QUADLIST, QUADSTRIP and LINELOOP on gen4-5 (`mesa:src/intel/compiler/elk/elk_compile_ff_gs.c:603-620`). None of those are Vulkan topologies, so **a Vulkan driver never needs the GS unit enabled** (it stays disabled in pipelined pointers).
- RECTLIST is available for clears/blits/meta.
- Primitive restart: crocus exposes it; handled by other research topic.

### 2.9 Transform feedback

Not implemented for gen4/5 in Mesa (`max_stream_output_buffers = devinfo->ver >= 6 ? 4 : 0`, `crocus_screen.c:350`). The hardware does have a "Streamed Vertex Buffer Write" data-port message intended for a GS kernel (PRM-V2 §5.5.2; PRM-V4 §5.10.7). `VK_EXT_transform_feedback` is an extension, not core; ignore.

### 2.10 What G45 adds over 965 (as visible in Mesa and the PRM)

| Addition | Evidence |
|---|---|
| EU opcodes `MOVI`, `PLN`, `NENOP` | `mesa:src/intel/compiler/elk/elk_eu.c:616,702,706`; `has_pln = true` (`intel_device_info.c:143`) |
| COMPR4 message-register addressing | `mesa:src/intel/compiler/elk/elk_fs.cpp:3333-3336` |
| No mask-stack reset erratum, no negative-rhw bug | `elk_fs_generator.cpp:267`; `elk_compiler.c:32` |
| 8 user clip flags (965: 6) | `crocus_state.c:6707-6715`; `mesa:src/intel/compiler/elk/elk_clip_util.c:399-402` |
| `NegativeWClipTestEnable` in CLIP_STATE | `crocus_state.c:6720-6722` |
| `3DSTATE_AA_LINE_PARAMETERS`, `AALineDistanceMode` | `crocus_state.c:1382-1385`, `7098-7100` |
| Dual-source blend RT write (not on DevBW / DevCL-A) | PRM-V4 §5.10.6 restrictions; `crocus_screen.c:344` |
| Sampler return format derived from surface format | PRM-V4 §4.8.1.1.2 [DevCTG] |
| Data-port message type re-encoding, Render Target UNORM Read/Write, AVC loop filter read | PRM-V4 §5.10.1.1.2; `mesa:src/intel/compiler/elk/elk_eu_defines.h:595-599`; `elk_vec4_generator.cpp:1139-1144` |
| 64 VS URB entries; 32 VS threads, 10 EUs x 5 threads | `crocus_state.c:743-751`; `intel_device_info.c:140-152` |
| `3DSTATE_DEPTH_BUFFER` 6 dwords, surface X/Y tile offsets | `gen45.xml` |
| `3DPRIMITIVE.StartInstanceLocation`, `Indirect Vertex Count` bit | `gen45.xml:368-371` vs `gen40.xml:582-599` |

Present on both 4.0 and 4.5: `PIPE_CONTROL` post-sync "Write PS Depth Count" (occlusion queries) and "Write Timestamp" (`gen40.xml:857-877`); depth formats D32_FLOAT_S8X24, D32_FLOAT, D24_UNORM_S8_UINT, D24_UNORM_X8, D16_UNORM (`gen45.xml` 3DSTATE_DEPTH_BUFFER); per-RT blend enable; NPOT textures; shadow compare; MRT with 8 targets in elk (`ELK_MAX_DRAW_BUFFERS 8`, `elk_compiler.h:544`). There is no HiZ and no separate stencil. crocus reports `query_time_elapsed`/`texture_query_lod` only for gen5+ and `query_timestamp` only for gen6+ (`crocus_screen.c:298-301`), i.e. the timestamp post-sync op is not used on gen4 by Mesa.

---

## 3. EU capabilities on Gen4.5

### 3.1 Instruction set vs. gen6+

From the opcode table (`mesa:src/intel/compiler/elk/elk_eu.c:611-708`):

| Class | Gen4.5 has | Gen4.5 lacks |
|---|---|---|
| Moves / logic | MOV, SEL, MOVI, NOT, AND, OR, XOR, SHR, SHL, ASR | CSEL (gen8) |
| Compare | CMP, CMPN | |
| Arithmetic | ADD, MUL, AVG, FRC, RNDU/RNDD/RNDE/RNDZ, MAC, MACH, LZD, SAD2/SADA2, DP4/DPH/DP3/DP2, LINE, PLN | MAD, LRP (gen6+); MATH instruction (gen6+) |
| Bit ops | LZD only | BFREV, BFE, BFI1/BFI2, FBH, FBL, CBIT, ADDC, SUBB (all gen7+) |
| Flow control | JMPI, IF, IFF, ELSE, ENDIF, DO, WHILE, BREAK, CONTINUE, HALT, MSAVE/MREST/PUSH/POP | IF with embedded compare (gen6), CALL/RET (gen6+), BRD/BRC (gen7+) |
| Messages | SEND, SENDC (opcode exists; RT writes use SEND on gen<6, `elk_eu_emit.c:2209-2213`) | split sends, SEND from GRF (gen4 sends from the 16-entry MRF file) |
| Conversions | via MOV with type change | F32TO16/F16TO32 (gen7 only) |

Details that matter:

- **Math is a shared function.** RCP, RSQ, SQRT, EXP2, LOG2, SIN, COS, POW and integer quotient/remainder are `SEND`s to `ELK_SFID_MATH` (`elk_eu_defines.h:491`, `769-781`; `elk_eu_emit.c:1800-1830`). On G45 unary math can be SIMD16; POW and integer division are SIMD8 only (`elk_fs.cpp:4545-4576`). So **32-bit integer division exists** (INT_DIV_QUOTIENT / REMAINDER), just slowly.
- **Flow control is mask-stack based.** IF/ELSE/ENDIF/DO/WHILE/BREAK/CONT are all present with gen4 jump-count/pop-count encodings (`elk_eu_emit.c:1141-1710`); loops and nested conditionals work in SIMD code.
- **Booleans** need "resolves" on gen<=5 because CMP writes only the low bit reliably (`elk_nir.c:1652-1653`, `elk_fs_nir.cpp:1791-1798`).
- **Integer multiply:** `has_integer_dword_mul` is only set from gen8 (`intel_device_info.c:447`); on gen4 the FS lowers 32x32 MUL through `lower_mul_dword_inst()` (`elk_fs.cpp:3901-3907`) and MULH through MUL/MACH.
- **Rounding:** `ftrunc` and `fround_even` need a fix-up sequence on gen<6 (`elk_fs_nir.cpp:1502-1533`); min/max are lowered to CMP+SEL (`elk_fs.cpp:5677`); `flrp` is lowered in NIR (`elk_compiler.c:91`).
- **Compressed-instruction alignment rule** (SIMD16 operands on even registers): quoted from "G45 PRM, Volume 4 Page 361" at `elk_fs.cpp:4281-4296` and `elk_fs_reg_allocate.cpp:117-131`.
- **Register file:** 128 GRFs of 256 bits (`elk_reg.h:37`), 16 MRFs (`elk_reg.h:61`), max message length 15 (`elk_eu.h:1908`).
- **Program size:** no hard limit found in elk for gen4 beyond relative jump fields. **UNVERIFIED** what the practical kernel size limit is.

### 3.2 Dispatch widths

- FS: SIMD8 and SIMD16 are both compiled, but "Prior to Iron Lake, the PS had a single shader offset with a jump table at the top to select the shader. We've never implemented that. Instead, we just give them exactly one shader and we pick the widest one available" (`elk_fs.cpp:6739-6749`). So a gen4 FS is SIMD16 if SIMD16 compiled, else SIMD8. No SIMD32 (`elk_fs.cpp:6698`).
- VS: SIMD4x2 (two vertices per thread, Align16), vec4 backend only: `scalar_stage[i] = devinfo->ver >= 8 || i == FRAGMENT || i == COMPUTE` (`elk_compiler.c:35-38`).
- Derivatives (`ddx/ddy`) are SIMD8-only on gen4 because they use compressed Align16 instructions (`elk_fs.cpp:4598-4627`); the lowering pass splits SIMD16.

### 3.3 Sampler messages on Gen4.5

PRM-V4 §4.8.1.3 message table for pre-Ironlake hardware, as text-extracted (message type bits, length, response length, mode, name) confirms these variants exist: SIMD16 `sample`, SIMD8 `sample+killpix`, SIMD16 `sample_b`, SIMD16/SIMD4x2 `sample_l`, SIMD16/SIMD4x2 `sample_c`, SIMD8 `sample_b_c`, SIMD8/SIMD4x2 `sample_l_c`, SIMD16/SIMD8/SIMD4x2 `ld`, SIMD8/SIMD4x2 `sample_g`, SIMD16/SIMD4x2 `resinfo`. elk mirrors this exactly (`elk_eu_defines.h:519-536`; `elk_fs_generator.cpp:984-1047`; `elk_vec4_generator.cpp:160-186`).

| GLSL/SPIR-V op | FS (scalar) | VS (vec4) | Notes |
|---|---|---|---|
| `texture()` implicit LOD | SIMD8 `sample` or SIMD16 `sample` | n/a (VS uses `sample_l`) | |
| bias | SIMD16 `sample_b` only | n/a | no SIMD8 form without compare (`elk_lower_logical_sends.cpp:413-418`) |
| `textureLod` | SIMD16 `sample_l` only | SIMD4x2 `sample_l` | |
| shadow | SIMD8 `sample_b_c` with bias 0 ("There's no plain shadow compare message", `elk_lower_logical_sends.cpp:427-434`), SIMD16 `sample_c` | SIMD4x2 `sample_l_c` | `sample_c` on cube surfaces has restrictions (PRM-V4 §4.8.1.4) |
| `textureGrad` | SIMD8 `sample_g` | SIMD4x2 `sample_g` | no `sample_d_c`; shadow + gradients lowered in NIR (`elk_nir.c:931-932`); cube gradients always lowered (`elk_nir.c:954-955`) |
| `texelFetch` | SIMD16 `ld` (elk uses SIMD16 only: "Gfx4 doesn't have SIMD8 variants for the RESINFO and LD-with-LOD messages", `elk_fs.cpp:4680-4688`) | SIMD4x2 `ld` | `ld` allows 1D/2D/3D/**BUFFER** surfaces; address mode "zero" off the map (PRM-V4 §4.8.1.4) |
| `textureSize` | SIMD16 `resinfo` | SIMD4x2 `resinfo` | returns UINT32 width/height/depth/MIPCount |
| `textureQueryLod` | none (`GFX5_SAMPLER_MESSAGE_LOD` is gen5+; crocus `texture_query_lod = ver >= 5`) | | `imageQueryLod` requires no Vulkan feature bit - see §5 |
| `textureGather` | none (`GATHER4` gen6/7+) | | Basic `OpImageGather` is not behind a Vulkan feature bit. Verified in the verification pass against Vulkan 1.1.127: "`shaderImageGatherExtended` ... If this feature is not enabled, the OpImage*Gather instructions do not support the Offset and ConstOffsets operands" (Features chapter), and Appendix A lists `Shader`, `ImageQuery`, `SampledBuffer`, `ImageBuffer`, `Sampled1D`, `Image1D`, `InputAttachment`, `DerivativeControl` with no gating feature. See §5.9 |
| texel offsets | header U/V/R offset fields, S3 two's-complement, usable with `sample*` and `ld` (PRM-V4 §4.8.1.2) | same | elk: `lower_txf_offset = true`, `lower_rect_offset`, `lower_tg4_offsets` (`elk_nir.c:1004-1009`); range -8..7 matches Vulkan's required `minTexelOffset/maxTexelOffset` |
| projective | lowered in NIR (`lower_txp = ~0`) | | |
| cube arrays, MSAA fetch | not available | | cube arrays "not supported" (PRM-V4 SURFACE_STATE Depth field text); `imageCubeArray` is optional |

Integer textures: on DevCTG "UINT formats return UINT32, SINT formats return SINT32, and all other formats return FLOAT32" (PRM-V4 §4.8.1.1.2). Correction (verification pass): PRM-V4 §4.8.1.4 forbids UINT/SINT surface formats for **every** `sample*` message type, including `sample_l` ("The Surface Format of the associated surface cannot be a UINT or SINT format") - `sample`, `sample+killpix`, `sample_b` and `sample_g` carry "cannot be MONO8 or any UINT or SINT format". Only `ld` (and `resinfo`) are documented as usable on integer formats. So a Vulkan `texture()`/`textureLod()` on an integer sampler (which is core, nearest-filtered) has **no documented native path**: it must be lowered to `ld` with wrap-mode, LOD-selection and (for cubes, which `ld` does not accept at all) face math in shader code, or the restriction must be shown on hardware not to matter. Mesa never exercised integer textures on gen4/5 (GL 2.1 only). **UNVERIFIED on hardware**: which integer formats G45 can sample (formats topic).

Two further §4.8.1.4 restrictions found in the verification pass that the tables above do not show: (a) `sample_c`/`sample_b_c`/`sample_l_c`: "1D and 2D arrays are not supported (Depth of the associated surface must be 0)" - Vulkan has no feature bit that excuses shadow comparison on array depth textures, so `sampler2DArrayShadow` needs a manual compare (`ld`/`sample_l` + compare in the shader, losing PCF); (b) "[Pre-DevIL] Errata: For the SIMD8 or SIMD4x2 forms of [ld], the 'v' parameter must be set to zero for non-array SURFTYPE_1D, and 'r' must be set to zero for all SURFTYPE_1D and array SURFTYPE_2D surfaces" - taken literally the VS (SIMD4x2) cannot `texelFetch` a non-zero layer of a 2D array; the FS uses the SIMD16 form and is not covered by the erratum. Both **UNVERIFIED on hardware**.

Sampler and surface indices are immediates in the gen4 generator (`elk_fs_generator.cpp:1086-1087` asserts both are `ELK_IMMEDIATE_VALUE`), and `force_indirect_unrolling_sampler = devinfo->ver < 7` (`elk_compiler.c:118`): **dynamically indexed sampler arrays are unrolled into if-ladders**, there is no indirect send descriptor on gen4.

### 3.4 Data port (read/write) messages

PRM-V4 §5.10 for DevCTG (message type encodings at §5.10.1.1.2) lists:

| Message | Surface types | What it does | elk use today on gen4 |
|---|---|---|---|
| OWord Block Read / Write (§5.10.2) | BUFFER only (or stateless, BTI 255) | 1/2/4/8 contiguous OWords at one offset; raw, no format conversion | FS uniform pull-constant load (`elk_eu_emit.c:2123-2182`); FS spill/unspill to scratch (`elk_eu_emit.c:1909-2005`) |
| OWord Dual Block Read / Write (§5.10.3) | BUFFER only | two offsets (one per SIMD4x2 vertex), 1 or 4 OWords each; on write "each mask bit is considered for its corresponding DWord" | vec4 pull-constant load and vec4 scratch read/write (`elk_vec4_generator.cpp:1125-1245`) |
| DWord Scattered Read / Write (§5.10.5) | BUFFER only | 8 or 16 DWords at per-channel offsets, execution-masked. "Reads to areas outside of the surface return 0. Writes to areas outside of the surface are dropped" - **but** the opening paragraph of the same section says "For read messages with X/Y offsets that are outside the bounds of the surface, the address is clamped to the nearest edge of the surface. For write messages with X/Y offsets that are outside the bounds of the surface, the behavior is undefined." The two statements conflict (the X/Y sentence looks pasted from a 2D message, but that is a guess); out-of-bounds behaviour of this message is therefore **UNVERIFIED** until tested on hardware (added in verification pass) | **not used on gen4** |
| Media Block Read / Write (§5.10.4) | 2D only, no stateless, not via data cache | rectangular raw block; execution mask ignored; write needs X offset and width DWord aligned; OOB writes dropped | not used |
| Render Target Write (§5.10.6) | "All surface types are allowed" incl. BUFFER and 1D | 4 subspans, triggers depth/stencil/alpha/blend; PS kernels only; header carries Viewport Index and Render Target Array Index | FS output (`elk_eu_emit.c:2187-2290`) |
| Render Target UNORM Read / Write | [DevCTG+] | media-oriented | not used |
| Streamed Vertex Buffer Write (§5.10.7) | BUFFER | GS stream-out | not used |
| Flush Render Cache (§5.10.9) | | debug/app flush; PRM says use PIPE_CONTROL/MI_FLUSH instead | not used |

Shared restrictions for the three buffer messages (PRM-V4 §5.10.2/3/5): surface cannot be tiled; base address OWord (or DWord) aligned; surface format ignored; "An element size (pitch) of 16 bytes is used to determine the size of the buffer for out-of-bounds checking if using the surface state model"; and **"the Render Cache Read Write Mode field in SURFACE_STATE must be set to read/write mode when using this message with the render cache"**.

Ordering (PRM-V4 §5.4): "Hardware does not guarantee ordering between read and write messages issued to the data port, even between messages issued by the same thread." A write followed by a read of the same location must use the write-commit bit and wait on the returned register. elk already does this for gen<6 scratch writes (`elk_eu_emit.c:1964-1985`; `elk_vec4_generator.cpp:1206-1222`).

Not available on gen4: untyped/typed surface read/write, byte-scattered, atomics, memory fence (all gen7+; `elk_eu_defines.h:636-655`), DWord atomic write (gen6, `elk_eu_defines.h:626`). **There is no atomic memory operation of any kind in the gen4 data port.**

A latent bug to be aware of: the generic logical-send lowering picks `ELK_DATAPORT_READ_TARGET_RENDER_CACHE` (value 1, which as an SFID is `ELK_SFID_MATH`) as the *SFID* for DWord-scattered messages on gen<6 (`mesa:src/intel/compiler/elk/elk_lower_logical_sends.cpp:1253-1257`). That path is evidently never executed on gen4/5 and must not be relied on.

### 3.5 Constants: push and pull

- FS `load_ubo` with constant offset and constant block: 64-byte OWord block read (`elk_fs_nir.cpp:5061-5089` -> `generate_uniform_pull_constant_load`, `elk_fs_generator.cpp:1383-1401`).
- FS `load_ubo` with a varying offset: sampler `ld` on the UBO bound as a float buffer surface, forced to SIMD16 on gen4 (`elk_lower_logical_sends.cpp:1528-1545`, `elk_fs_generator.cpp:1404-1459`, `elk_fs.cpp:4587-4595`). The surface index must be an immediate (`elk_fs_generator.cpp:1412-1414`).
- VS `load_ubo`: OWord dual block read, 16 bytes per vertex (`elk_vec4_nir.cpp:615-710`; `elk_vec4_generator.cpp:1249-1308`). A non-constant block index is uniformized in the visitor (`elk_vec4_nir.cpp:626-635`), but - correction from the verification pass - on gen<7 the visitor emits `ELK_VS_OPCODE_PULL_CONSTANT_LOAD` (`elk_vec4_visitor.cpp:748-755`), whose generator asserts `index.file == ELK_IMMEDIATE_VALUE` (`elk_vec4_generator.cpp:1260-1261`). Only the gen7 variant accepts a register index. So on gen4 **neither** backend supports a dynamic UBO block index.
- crocus exposes only one constant buffer per stage on gen<6 (`crocus_screen.c:169`), so multi-UBO paths in elk for gen4 are compiled but not exercised by GL.

### 3.6 Scratch / spilling

- FS: spills use the OWord block write/read with BTI 255 (stateless) and write-commit (`elk_fs_reg_allocate.cpp:781-810`; `elk_eu_emit.c:1909-2005`). The unit state supplies `ScratchSpaceBasePointer` and `PerThreadScratchSpace` (`crocus_state.c:4916-4917` for the VS-style macro, `7335-7336` for `WM_STATE`).
- VS: indirectly addressed temporaries and spills use OWord dual block messages (`elk_vec4_visitor.cpp:1050-1070`).
- `nir_intrinsic_load_scratch/store_scratch` (large local arrays lowered to scratch) assert gen7+ (`elk_fs_nir.cpp:5448-5449`, `5496-5497`); on gen4 indirect local arrays are lowered to if-else trees (`elk_nir.c:1075-1093`).

### 3.7 Render target writes, MRT, discard, depth

- Each RT is a separate RT-write message with its own BTI; the last one sets End-Of-Thread and Last Render Target (PRM-V4 §5.7.4; `elk_lower_logical_sends.cpp:142-164`). The message header is implied from g0/g1 on gen4-5.
- Discard: live pixels tracked in a flag register, pixel mask written into g0 before the write (`elk_lower_logical_sends.cpp:157-161`; `elk_fs.cpp:6187-6208`); `WM_STATE.PixelShaderKillsPixel` must be set (`gen45.xml`). `discard_is_demote = true` (`elk_nir_options.c:10`).
- `gl_FragDepth`: `WM_STATE.PixelShaderComputedDepth`; source depth pass-through cases are handled (`elk_fs_visitor.cpp:335-344`).
- Dual-source blend: SIMD8 dual-source message exists on G45 (`elk_eu_defines.h:613-614`; PRM-V4 §5.10.6.7 "[DevCL-B]"); cannot be combined with alpha test or AA alpha; crocus forces a dummy blend when a dual-source shader runs with blending off (`crocus_state.c:1564-1580`). So the task brief's "dual-source blend absent" is **wrong for G45**; it is absent on original 965 (DevBW).
- Alpha test with MRT is done in the shader on gen<=5 (`crocus_state.c:4868-4874`). Vulkan has no alpha test; irrelevant.
- Framebuffer fetch: crocus sets the `fbfetch` cap for `verx10 >= 45` (`crocus_screen.c:342`) but only creates the render-target-read binding group for `ver >= 6` (`crocus_program.c:839-842`). Treat FB fetch on G45 as **not working / UNVERIFIED**.
- No multisampling: sample position/id/mask-in all assert `ver >= 6` (`elk_fs_nir.cpp:3353,3406,3523`).

---

## 4. What elk supports for `ver == 4` at the NIR level

### 4.1 Stages

| Stage | gen4 status | Evidence |
|---|---|---|
| Vertex | vec4 backend | `elk_compiler.c:35-38`; crocus enables only VS and FS shader caps for `ver < 6` (`crocus_screen.c:147-150`) |
| Fragment | scalar backend, SIMD8/16 | `elk_fs.cpp:6590-6770` |
| Geometry | none (gen6+ in crocus) | `crocus_screen.c:152-156` |
| Tess ctrl / eval | none (gen7+) | same |
| Compute | none (`crocus_init_compute_caps` returns for `ver < 7`) | `crocus_screen.c:203-204` |
| CLIP / SF / ff_gs kernels | hand-written EU | `elk_compile_clip.c`, `elk_compile_sf.c`, `elk_compile_ff_gs.c` |

`elk_compiler_create()` only asserts `devinfo->ver <= 8` (`elk_compiler.c:18`), so the compiler object itself is fine with gen4.

### 4.2 NIR options and lowerings relevant to gen4

Common (`elk_nir_options.c:8-37`): `lower_fdiv`, `lower_fmod`, `lower_scmp`, `lower_ufind_msb` (uses `has_uclz` -> LZD), `lower_isign`, `lower_bitfield_extract`, `lower_bitfield_insert`, `lower_insert_byte/word`, `lower_uniforms_to_ubo`, `vertex_id_zero_based`, `lower_base_vertex`, `discard_is_demote`, `has_f2i_sat/f2u_sat`, `support_16bit_alu`, `lower_device_index_to_zero`.

Generation-dependent (`elk_compiler.c:88-118`): `lower_flrp32` (ver<6), no fused multiply-add (ver<6), `has_bfe/has_bfm/has_bfi = false`, `lower_bitfield_reverse`, `lower_find_lsb`, `lower_ifind_msb` (ver<7), full 64-bit int lowering (`has_64bit_int` false) and full software fp64 (`has_64bit_float` false), `force_indirect_unrolling_sampler` (ver<7).

Scalar-only (`elk_nir_options.c:39-62`): pack/unpack lowering, `max_unroll_iterations = 32`, `force_indirect_unrolling = nir_var_function_temp`.

FS input handling on gen<6 (`elk_nir.c:557-573`): centroid/sample qualifiers dropped, `elk_nir_lower_fs_smooth_interp_gfx4`, `elk_nir_lower_load_frag_coord_w_gfx4`; `elk_setup_vue_interpolation` (`elk_fs.cpp:6606-6607`). Texture lowering: rect textures lowered on ver<6 (`elk_nir.c:1676-1677`).

### 4.3 Feature-by-feature status on gen4

| Feature | Status in elk for gen4 | Evidence |
|---|---|---|
| UBO load, const offset | works (OWord block read) | §3.5 |
| UBO load, varying offset | works (sampler `ld`, SIMD16) | §3.5 |
| UBO array dynamic indexing | FS: no (immediate BTI required); VS: also no on gen<7 - the index is uniformized in the visitor but the gen4-6 generator asserts an immediate (corrected in verification pass) | `elk_fs_generator.cpp:1391-1393,1412-1414`; `elk_vec4_nir.cpp:626-635`; `elk_vec4_generator.cpp:1260-1261` |
| SSBO load/store | **asserts** | `elk_fs_nir.cpp:5219-5220,5258-5259`; `elk_vec4_nir.cpp:461-462,523-524` |
| SSBO atomics, `get_ssbo_size` | gen7 paths only | `elk_fs_nir.cpp:5379-5386` |
| image load/store/atomic/size | gen7 typed-surface paths; `elk_nir_lower_storage_image` has only 7.0/7.5 special cases | `elk_fs_nir.cpp:4562-4700`; `elk_nir_lower_storage_image.c` |
| shared memory, scratch intrinsics | assert ver>=7 | `elk_fs_nir.cpp:3991,4037,5449,5497` |
| `txf`, `txs`, `txl`, `txb`, `txd`, shadow | implemented with gen4 message forms | §3.3 |
| `tg4`, `lod` query, `txf_ms`, sampleinfo | not available | `elk_fs_generator.cpp:984-1047` default -> `UNREACHABLE` |
| texture offsets | header offset bits supported; `txf` offsets lowered in NIR | `elk_fs_generator.cpp:1061-1081`; `elk_nir.c:1005` |
| integer / flat varyings | SF kernel copies provoking vertex for flat; FS reads constant term | `crocus_program.c:2075-2079`; `elk_compile_sf.c` |
| noperspective | SF kernel handles via `interp_mode[]`; "The SF program automatically handles doing the perspective correction or not" | `elk_fs_visitor.cpp:86-91` |
| `gl_FrontFacing` | bit 31 of g1.6 | `elk_fs_nir.cpp:3324-3339` |
| `gl_FragCoord` | pixel coords from g1 subspan origins; z from payload; w via interpolation | `elk_fs_visitor.cpp:47-94`; `elk_nir.c:569-573` |
| `gl_PointCoord` | SF kernel point-sprite replacement (`do_point_coord`, `ELK_VARYING_SLOT_PNTC`) | `crocus_program.c:2244-2256` |
| `gl_FragDepth` | supported | §3.7 |
| `gl_PointSize` | VUE header, `SF_STATE.PointWidthSource = Vertex` | `elk_vec4_visitor.cpp:829-835`; `crocus_state.c:7096-7097` |
| clip distances / user clip planes | VS computes "outside" flags into the VUE header; clip kernel reads planes from CURBE (GL path). 8 flags on G45 | `elk_vec4_visitor.cpp:837-852`; `crocus_state.c:954-988,6707-6715` |
| cull distances | none on gen<8 fixed function | `crocus_state.c:6812-6814` |
| `gl_Layer`, `gl_ViewportIndex` | not written on gen<6 (header zeroed); FS `load_layer_id` uses a gen6+ payload path | `elk_vec4_visitor.cpp:878-879` |
| `gl_VertexID`, `gl_InstanceID`, base vertex/instance | extra vertex element | §2.7 |
| `gl_DrawID` | derived-params VB; `draw_parameters` cap gen6+ in crocus but the lowering is generic | `elk_nir.c:302-312`; `crocus_screen.c` caps |
| sample mask in/out, sample shading | none (no MSAA) | `elk_fs_nir.cpp:3523` |
| helper invocations / derivatives | supported (`ddx/ddy` SIMD8) | `elk_fs.cpp:4598-4627` |
| `bitCount` | **emits CBIT, a gen7+ opcode, in both backends; no `lower_bit_count` set** - would produce an invalid instruction on gen4 (source-level finding; not run) | `elk_fs_nir.cpp:1597-1600`; `elk_vec4_nir.cpp:1526-1529`; `elk_eu.c:692`; no `lower_bit_count` in `elk_nir_options.c`/`elk_compiler.c` (only `nir_lower_bit_count64` at `elk_compiler.c:47`) |
| `findLSB`, `findMSB`, `bitfieldReverse`, extract/insert | lowered in NIR | `elk_compiler.c:102-108` |
| `uaddCarry`/`usubBorrow`/`umulExtended` | Resolved in verification pass: spirv_to_nir never hands the backend a carry/borrow opcode - `OpIAddCarry` becomes `iadd` + `b2i(ult)`, `OpISubBorrow` becomes `isub` + `b2i(ult)`, `OpUMulExtended`/`OpSMulExtended` become `umul_2x32_64`/`imul_2x32_64` + unpack (then elk's 64-bit lowering -> `umul_high`/`imul_high`, which both backends implement with MUL/MACH). Not executed on gen4 | `compiler/spirv/vtn_alu.c:831-866`; `elk_compiler.c:64-72` (`nir_lower_imul_2x32_64` for ver < 8); `elk_fs_nir.cpp:1277-1287`; `elk_vec4_nir.cpp:1191-1199` |
| 16-bit / 8-bit ints, half float | F32TO16/F16TO32 are gen7 only; `shaderInt16`/`shaderFloat16` are optional | `elk_eu.c:641-642` |
| int64 / float64 | fully lowered to software; both optional in Vulkan | `elk_compiler.c:63-66` |

---

## 5. Mandatory Vulkan shader-visible features with no native path

Required limits quoted below are from the Vulkan specification "Required Limits" table (`chapters/limits.adoc` in KhronosGroup/Vulkan-Docs, fetched): `maxUniformBufferRange` 16384, `maxStorageBufferRange` 2^27, `maxPushConstantsSize` 128, `maxBoundDescriptorSets` 4, per-stage samplers 16, uniform buffers 12, storage buffers 4, sampled images 16, storage images 4, input attachments 4, `maxVertexInputAttributes` 16, `maxVertexInputBindings` 16, `maxVertexOutputComponents` 64, `maxFragmentInputComponents` 64, `maxFragmentOutputAttachments` 4, `maxColorAttachments` 4, `maxComputeSharedMemorySize` 16384, `maxComputeWorkGroupInvocations` 128, `maxComputeWorkGroupSize` (128,128,64), `maxTexelBufferElements` 65536, `maxImageDimension2D` 4096, `maxImageArrayLayers` 256, `maxFramebufferLayers` 256, `maxMultiviewViewCount` 6, `maxMultiviewInstanceIndex` 2^27-1, `minTexelOffset` -8, `maxTexelOffset` 7, `maxViewports` 16 (1 if unsupported), `maxClipDistances` 8 (0 if unsupported), framebuffer colour/depth sample counts must include 1 and 4.

Everything marked SPECULATIVE below is a proposal with no existing Mesa implementation for gen4.

### 5.1 Uniform buffers (12 per stage, 16384 bytes, dynamic offsets)

- Native mechanism exists (§3.5). Bind each UBO as a `SURFTYPE_BUFFER` surface; FS constant-offset loads use OWord block reads, varying offsets use `ld`; VS uses OWord dual block reads; hot ranges are pushed through CURBE.
- 12 UBOs x 2 stages fit in the 8-bit binding table.
- Dynamic UBO offsets: just a different surface base address / CURBE content per bind.
- `shaderUniformBufferArrayDynamicIndexing` is an optional feature; do not expose it (FS needs immediate BTI).
- Risk: the `ld`-based varying path treats the buffer as `R32G32B32A32_FLOAT` and relies on the sampler returning raw float bits; integer data read through a float surface passes through unchanged only if the sampler does not canonicalise NaNs/denormals. i965/crocus have shipped this for years with GL uniforms on gen4, which is reasonable evidence, but UBOs containing arbitrary integer bit patterns under a varying index are **UNVERIFIED** on G45. Alternative (SPECULATIVE): DWord scattered read, which is defined as raw.
- Risk: OWord block read bounds check granularity is 16 bytes (PRM-V4 §5.10.2), fine for `robustBufferAccess`.

### 5.2 Storage buffers

Requirement: 4 per stage in every stage; writes from VS/FS only if `vertexPipelineStoresAndAtomics` / `fragmentStoresAndAtomics` are advertised (optional). Compute must read, write and do atomics.

- **Read, FS (SPECULATIVE):** DWord Scattered Read, 8 or 16 DWords per message, one message per component, per-channel offsets. This is the textbook mapping (PRM-V4 §5.5 lists "SIMD8/16 constant buffer reads where the indices of each pixel are different" as its intended application). Whether out-of-bounds reads return 0 (as one PRM sentence says) or clamp to the surface edge (as another says, §3.4) is **UNVERIFIED**; either is acceptable for `robustBufferAccess` reads, but out-of-bounds *writes* being "undefined" would not be. Requires new codegen (the existing gen<6 branch in `elk_lower_logical_sends.cpp:1253-1257` is wrong, §3.4). Alternative with existing codegen: sampler `ld` on a buffer surface (what the varying UBO pull does), limited by buffer-surface size encoding.
- **Read, VS (SPECULATIVE):** OWord Dual Block Read against the SSBO's BTI instead of the scratch BTI - same generator function as `generate_pull_constant_load` (`elk_vec4_generator.cpp:1247`). Offsets must be OWord aligned; unaligned vec4 loads need two reads and a shuffle.
- **Write (SPECULATIVE):** DWord Scattered Write (FS) / OWord Dual Block Write with per-DWord channel enables (VS). Needs `Render Cache Read Write Mode = READ_WRITE` in the surface state, an untiled buffer, and write-commit handling for read-after-write within a thread. Cross-thread ordering is undefined, which Vulkan permits for unsynchronised SSBO writes.
- **`maxStorageBufferRange` 2^27:** buffer surface size is encoded in the Width/Height/Depth fields. Correction (verification pass): the nominal range is **2^27 entries, not 2^37** - PRM-V4 SURFACE_STATE: "For buffer surfaces, the number of entries in the buffer ranges from 1 to 2^27", with (entries - 1) split as Width = bits [6:0], Height = bits [19:7], Depth = bits [26:20]; isl programs exactly that for gen<7 (`mesa:src/intel/isl/isl_surface_state.c:1129-1131`); crocus uses `CROCUS_MAX_TEXTURE_BUFFER_SIZE = 1 << 27` (`crocus_context.h:45`). With the 16-byte element pitch the buffer data-port messages use for bounds checks, 2^27 bytes is 2^23 entries, well inside the field. Whether the data port honours the full range on G45 is **UNVERIFIED**; the 16-byte pitch means sizes round to 16 bytes.
- **Atomics:** none in hardware. Only needed in compute (and in FS/VS if the optional features are exposed). See §5.4.
- **`OpArrayLength`:** `resinfo` on a buffer surface or simply push the size as a constant (SPECULATIVE; the latter is simpler).
- Cache coherency: a buffer written through the render cache and then read through the sampler/data cache in a later draw needs a render-cache flush in between (PIPE_CONTROL write-cache flush / MI_FLUSH). Within one draw it is racy by nature.

### 5.3 Storage images and texel buffers

- **Uniform texel buffers (read):** `ld` supports `SURFTYPE_BUFFER` (PRM-V4 §4.8.1.4 `ld` notes). crocus does not expose TBOs below gen6 (`texture_buffer_objects = ver >= 6`, `crocus_screen.c` caps) and the reason is not recorded in the source - **UNVERIFIED** whether that is a hardware limit or just GL-version gating. The pull-constant path proves float-format buffer `ld` works on gen4. `maxTexelBufferElements` 65536 is small.
- **Storage image read (SPECULATIVE):** `ld` (`txf`) on the image bound as a texture; integer formats rely on DevCTG automatic return-format selection.
- **Storage image write (SPECULATIVE, three options):**
  1. *Alias as a buffer.* Keep storage-capable images linear (untiled), bind the same BO a second time as `SURFTYPE_BUFFER`, compute `y * pitch + x * cpp` in the shader and use DWord Scattered Write. All formats Vulkan requires for storage images (`R32*`, `R32G32*`, `R32G32B32A32*`, `R16G16B16A16*`, `R8G8B8A8*`) are 4, 8 or 16 bytes per texel, so whole-DWord writes suffice, but the shader must do format packing itself (elk's `elk_nir_lower_storage_image` already contains packing code for formats without typed-write support). Risk: linear surfaces as render targets/textures have performance and possibly alignment restrictions on gen4; bounds checking must be done in shader code because the buffer alias has no 2D extent.
  2. *Media Block Write.* 2D surfaces, raw data, X offset and width DWord aligned, **execution mask ignored** - so each texel store is an unmasked message that must be guarded by flow control per channel. Extremely slow, and only works from a data-port target other than the data cache.
  3. *Render target write to a `SURFTYPE_BUFFER`/2D surface.* Only writes at the fragment's own position; not a general `imageStore`.
- Storage texel buffer writes: same as SSBO writes.
- `shaderStorageImageExtendedFormats`, multisample storage images: optional; do not expose.

### 5.4 Compute stage

Vulkan requires at least one queue family supporting both graphics and compute if graphics is exposed, so compute pipelines are mandatory. Verified in the verification pass against the local Vulkan 1.1.127 specification (`reference/khronos/vkspec-1.1.127-core.pdf`, `VkQueueFlagBits` description): "If an implementation exposes any queue family that supports graphics operations, at least one queue family of at least one physical device exposed by the implementation must support both graphics and compute operations."

Gen4 has no GPGPU pipeline, no thread-group dispatch, no barriers, no shared-local memory. Options, all SPECULATIVE:

1. **CPU execution.** Compile compute SPIR-V -> NIR -> LLVM (the lavapipe/llvmpipe route) and run it on the Penryn CPU against mapped GEM buffers. Gives correct `barrier()`, shared memory, atomics and arbitrary SSBO/image writes with no hardware dependency. Costs: GPU/CPU synchronisation on every dispatch (wait for rendering to idle, flush caches), a software sampler for `texture()` in compute, tiled images must be detiled or kept linear, a second code generator in the driver, and SSE4.1-only performance on a 1.86 GHz dual core. This also makes `fragmentStoresAndAtomics`/`vertexPipelineStoresAndAtomics` unnecessary (leave them unadvertised), which removes GPU-side write paths from the conformance-critical set.
2. **Fragment-shader emulation.** Draw a RECTLIST where each pixel is one invocation; derive `gl_GlobalInvocationID` from pixel coordinates; writes go through §5.2/§5.3 paths. Cannot implement `barrier()` + shared memory in general (invocations of one workgroup are not co-scheduled; SIMD16 groups are 2x2 subspans, not workgroups), cannot implement atomics, and 3D workgroup counts need tiling. Viable only for the subset of shaders with neither shared variables, barriers nor atomics.
3. **Media pipeline kernels** (`PIPELINE_SELECT` = media, VFE + MEDIA_OBJECT with one root thread per object, as used by libva on G45). Would allow "one thread per workgroup" kernels with loops over invocations, which makes `barrier()` trivially correct per thread. No Mesa code exists for the gen4 media pipeline (`gen40.xml`/`gen45.xml` contain no MEDIA_* commands), elk's compute path (payload, `elk_nir_lower_cs_intrinsics`, shared memory at `elk_fs_nir.cpp:3990-4037`) is written for the gen7+ GPGPU pipeline, and atomics still do not exist. **UNVERIFIED** end to end.

Recommendation for the design phase: option 1 as the baseline, option 2 as an optional accelerator later.

### 5.5 Samplers and sampled images (16 per stage)

Native: 16 sampler-state slots (4-bit index), surfaces limited only by the 8-bit BTI. Vulkan's separate samplers/images and combined image samplers both map to (BTI, sampler index) pairs chosen at pipeline-layout time. Sampler arrays with dynamic indexing (`shaderSampledImageArrayDynamicIndexing`) are optional; if exposed they are unrolled to if-ladders (`force_indirect_unrolling_sampler`).

Distinct (image, sampler) combinations per stage are capped at 16 sampler states but not 16 pairs; a shader combining 16 textures with 16 samplers arbitrarily still only needs 16 sampler states. OK.

### 5.6 Input attachments (4 per stage)

SPECULATIVE but straightforward: lower `subpassLoad` to `txf` at integer `gl_FragCoord.xy` (hasvk's `nir_lower_input_attachments` approach; elk already calls out "lower_input_attachments" ordering at `elk_nir.c:567`), i.e. sampler `ld`, with the attachment bound as a texture. Needs a render-cache flush between the subpass that wrote the attachment and the one that reads it. Reading an attachment that is simultaneously a colour/depth attachment of the same subpass is a feedback loop through two different caches; results would be stale at best. Stencil input attachments need stencil sampled as a texture from a packed D24S8 surface - **UNVERIFIED** (formats topic). For multiview, the layer must be selected by the surface's `Minimum Array Element` per view.

### 5.7 Push constants (128 bytes)

Native via CURBE (§2.5). Each stage gets its own slice; 128 bytes = 4 EU registers out of a 16 (FS) / 32 (VS) register budget.

### 5.8 Integer and bit operations for SPIR-V

- Native: add, sub, mul (lowered sequence), shifts, and/or/xor/not, compares, int<->float conversions, saturating conversions, select; signed/unsigned div and mod via MATH (SIMD8).
- Lowered in NIR: `findLSB`, `findMSB`, `bitfieldReverse`, `bitfieldExtract/Insert`, `isign`, `countLeadingZeros` via LZD.
- **Gap:** `bitCount` (§4.3) - needs `lower_bit_count`. One-line option change, but indicates nobody has run GLSL 4.00-level integer code through elk on gen4.
- **Audit needed:** `uaddCarry`, `usubBorrow`, `umulExtended`/`imulExtended`, `OpSMulExtended`, packing built-ins on the vec4 backend, and every integer op on the vec4 (VS) backend. crocus-on-G41 CI only runs GLSL 1.20 (`crocus-g41-fails.txt:97`), so there is no regression evidence either way.
- Boolean resolve logic on gen<=5 (`elk_nir_analyze_boolean_resolves.c`) is subtle and was written for GLSL IR-era shaders; SPIR-V-originated NIR will stress different patterns.

### 5.9 Texture functions

| Vulkan/SPIR-V op | Gen4.5 path | Risk |
|---|---|---|
| `OpImageFetch` (texelFetch) | `ld` | SIMD16-only in FS; fine |
| `OpImageQuerySizeLod` (textureSize) | `resinfo` | array layer count comes from surface Depth; cube returns 0 in blue pre-DevGT (PRM-V4 §4.8.1.4) - fix up in shader |
| `OpImageQueryLevels` | `resinfo` alpha = MIPCount | check off-by-one semantics on hardware |
| `OpImageSampleExplicitLod` (Lod) | `sample_l` | |
| `OpImageSampleExplicitLod` (Grad) | `sample_g`; cube and shadow variants lowered in NIR | precision of NIR-lowered cube gradients |
| `ConstOffset` | header offsets -8..7 | 1D/2D "PreDevIL" restrictions on V/R offsets (PRM-V4 §4.8.1.2) |
| `OpImageSampleDref*` | `sample_c`/`sample_b_c`/`sample_l_c` | `sample_c` on cube maps has documented undefined cases (PRM-V4 §4.8.1.4) |
| `OpImageGather` | **no message** | Core SPIR-V for Vulkan. Must be emulated with four `ld` fetches plus coordinate math (SPECULATIVE). Verification pass: `nir_lower_tex_options` offers only `lower_tg4_offsets`, `lower_tg4_broadcom_swizzle` and `lower_tg4_shadow_to_16bit` for gather (`compiler/nir/nir.h:6627-6678`) - there is no generic tg4->txf lowering, nor an `OpImageQueryLod` emulation (only `lower_lod_zero_width`), so both would have to be written. Wrap modes and cube gather make exact emulation hard |
| `OpImageQueryLod` | **no message on gen4** | Must compute LOD from derivatives in shader code (SPECULATIVE); results need only be approximately right for CTS but anisotropy/cube make it fiddly |
| Cube arrays, MS fetch | n/a | optional features |
| Seamless cube filtering | gen4 cube maps need address-mode workarounds (`crocus_state.c:5018,5103`) | Vulkan requires seamless cube; **UNVERIFIED** what G45 does at cube edges |

### 5.10 gl_VertexIndex / gl_InstanceIndex

Native through VF-generated IDs plus a draw-params element (§2.7); `firstInstance` is native on G45 (`gen45.xml:370`).

### 5.11 32-bit integer vertex attributes and integer varyings

- Vertex attributes: the VF passes UINT/SINT source formats through; unsupported formats are converted in the VS (`elk_nir_attribute_workarounds.c`). Which integer vertex formats the G45 VF accepts natively is a formats-topic question.
- Integer varyings must be `flat`; the SF kernel copies the provoking vertex's raw value into the constant coefficient and the FS reads it without arithmetic. This depends on the SF kernel moving values with type-preserving MOVs; SF runs with `FloatingPointMode = Alternate` (`crocus_state.c:7072`). **UNVERIFIED on hardware** that arbitrary 32-bit patterns (denormals, NaNs) survive the SF kernel and the WM setup path bit-exactly.

---

## 6. Pipeline-state mapping

### 6.1 Optional stages

Geometry and tessellation shaders are optional: the only unconditionally required features are `robustBufferAccess` (VK_VERSION_1_0) and `multiview` (VK_VERSION_1_1) (`mesa:src/vulkan/registry/vk.xml:20387-20391`, `20745-20748`); the Required Limits table gives "unsupported: 0" values for all geometry and tessellation limits. Do not expose either.

### 6.2 Multiview without layered rendering

Requirement: `multiview` feature, `maxMultiviewViewCount >= 6`; `multiviewGeometryShader`/`multiviewTessellationShader` optional.

- **Option A - draw replication (baseline).** For each bit in the view mask: bind colour/depth surface states whose `Minimum Array Element` selects that layer, push `gl_ViewIndex` as a constant, re-emit the draw. Needs no hardware feature beyond array surfaces. Cost: N x draw calls and state re-emission; clears, resolves and input attachments must be per view as well. hasvk has `anv_nir_lower_multiview.c` which implements view index via instancing and a layer output; its primitive-replication path is gen12-only.
- **Option B - instanced multiview via the VUE header (SPECULATIVE, needs hardware test).** PRM-V2 Table 2-2 says the VUE header has a Render Target Array Index that "is read back by the GS unit (for all exiting vertices) and the Clip unit (for all clip-generated vertices), subsequently routed into the PS thread payload, and eventually included in the RTWrite DataPort message header", and a Viewport Index read back by the GS unit "(even if disabled)". If a VS kernel can write D0 on G45 with the GS disabled, the anv instancing scheme (instance count x view count, `gl_ViewIndex = instance % views`, layer = view) would work in a single draw. Unknowns: whether the disabled-GS read-back applies to RTAI as well as viewport index (the text says so for "all exiting vertices" of the GS unit); whether the clip kernel in elk propagates header dword 0 to clip-generated vertices (verified at source level in the verification pass: `elk_clip_interp_vertex()` copies the first VUE register, i.e. the whole 8-dword vertex header, from `v0` to the new vertex before re-projecting NDC, `elk_clip_util.c:110-116,145-146`; not tested on hardware); whether the depth buffer honours RTAI; elk writes zero there today (`elk_vec4_visitor.cpp:874-879`).
- `gl_Layer` from VS without multiview (`shaderOutputLayer`) is a 1.2 feature; not needed.

### 6.3 Clip space, depth range, viewport

- **Clip-space Z [0,1]:** `CLIP_STATE.APIMode`. The PRM pseudocode for VertexClipTest is unambiguous: `if (CLIP_STATE.APIMode == APIMODE_D3D) { vp_ZMIN = 0.0f; vp_ZMAX = 1.0f } else { vp_ZMIN = -1.0f; vp_ZMAX = 1.0f }` (PRM-V2, CLIP VertexClipTest algorithm). (The field description table in the same volume prints the NEAR values the other way round; trust the pseudocode and Mesa.) crocus sets `APIMODE_D3D` when `clip_halfz` (`crocus_state.c:6717`).
  **Risk:** crocus CI on G41 lists `dEQP-GLES2.functional.clip_control.depth_mode_zero_to_one,Fail` with the note "Missing the red triangle" (`crocus-g41-fails.txt:1-2`). That is direct evidence that the [0,1] clip mode path is not fully working on Gen4.5 in the only existing driver. It must be root-caused on hardware. A possible culprit is the clip *kernel*: `fixed_plane[]` in CURBE and the kernel's plane math assume the GL near plane `z >= -w` (`crocus_state.c:954-961` uploads `{0,0,1,1}` as the near plane) - **UNVERIFIED hypothesis**. Verification-pass note: the source supports the premise, though not the causal link. The clip kernel has no half-Z awareness at all: `struct elk_clip_prog_key` has no clip-space-Z field (`elk_compiler.h:405-425`), the only `clip_halfz` consumers in crocus are the `APIMode` bit and the viewport zmin/zmax helper (`crocus_state.c:2118,5930,6716`), and the kernel's near plane is the constant `z + w >= 0` both in the CURBE table and in the immediate table used when no user clip planes are enabled (`elk_clip_util.c:39-45`, `make_plane_ud(0, 0, 1, 1)`). So with `APIMODE_D3D` the fixed-function test flags a primitive as must-clip at `z < 0` while the kernel clips it at `z = -w`. Whether that mismatch is what the dEQP failure shows is still unproven. Fallback: lower clip-space Z in the VS (`z' = 2z - w`) and keep `APIMODE_OGL`, at the cost of depth precision.
- **Viewport transform:** done by the SF unit from `SF_VIEWPORT` (m00, m11, m22, m30, m31, m32; `gen40.xml:464-472`), with `ViewportTransformEnable` (`crocus_state.c:7101`). Vulkan's viewport (x, y, w, h, minDepth, maxDepth) maps directly: scale = (w/2, h/2, maxDepth - minDepth), translate = (x + w/2, y + h/2, minDepth).
- **Y direction:** Vulkan's framebuffer origin is upper-left with Y down, which is the hardware's native orientation; no flip is needed, and negative-height viewports (VK_KHR_maintenance1, core in 1.1) are just a negative m11. Winding must be evaluated accordingly (`SF_STATE.FrontWinding`).
- **Guardband:** `CLIP_VIEWPORT` holds XMin/XMax/YMin/YMax guardband in NDC units (`gen40.xml:168-173`), computed by `intel_calculate_guardband_size` (`crocus_state.c:5990`); `GuardbandClipTestEnable = true`. PRM-V2 §6.2.6.3 notes guardband should be disabled for wide lines; crocus CI shows wide line/point clipping failures on G41 (`crocus-g41-fails.txt:4-9`). `wideLines`/`largePoints` are optional.
- **Depth clamp** (`depthClamp`, optional): `ViewportZClipTestEnable` off (`crocus_state.c:6705`) plus CC viewport min/max depth clamp.
- **Only one viewport/scissor** in elk/crocus for gen4 (`max_viewports = ver >= 6 ? 16 : 1`); `multiViewport` is optional. (The hardware has a viewport index and `GS_STATE.MaximumVPIndex`, see §6.2.)

### 6.4 Rasterisation conventions

| Vulkan requirement | Gen4.5 mechanism | Status |
|---|---|---|
| Pixel centres at half-integers, top-left fill rule | `SF_STATE.DestinationOriginHorizontal/VerticalBias = 0.5` (`crocus_state.c:7089-7090`) | matches GL usage; top-left rule on hardware **UNVERIFIED** for the upper-left origin without GL's flip |
| Sub-pixel precision >= 4 bits | `VertexSubPixelPrecisionSelect` 8 or 4 bits (`gen45.xml` SF_STATE) | OK |
| Provoking vertex = first | `SF_STATE.*ProvokingVertexSelect` (tri strip/list 0..2, line 0..1, fan 0..2); clip and SF kernels take `pv_first` (`crocus_state.c:7106-7112`; `crocus_program.c:2083-2084`) | native. For Vulkan "first vertex": strip/list select 0, line select 0, fan select 1 - the values crocus programs for `flatshade_first`. (Verified in the verification pass: Vulkan 1.1.127 §19.1.6 "Triangle Fans": "p_i = {v_(i+1), v_(i+2), v_0}. The provoking vertex for p_i is v_(i+1)", i.e. the second vertex in the hardware's (v_0, v_(i+1), v_(i+2)) order, select value 1) |
| Point size from shader | VUE header point width U8.3, `PointWidthSource = Vertex` | native; range up to 255.875. Without `largePoints` only size 1.0 is required |
| Point rasterisation as squares | `SpritePointEnable` / `PointRasterizationRule = RASTRULE_UPPER_RIGHT` (`crocus_state.c:7079,7088`) | CTS point-coverage rules **UNVERIFIED** |
| Lines | zero-width "cosmetic" lines use diamond-exit (GIQ) rules; non-AA wide lines are parallelograms along the major axis; AA lines are rectangles (PRM-V2 §7.3.13). `WM_STATE.LegacyDiamondLineRasterization`, `SF_STATE.LastPixelEnable` | Vulkan non-strict lines (`strictLines = VK_FALSE`) permit Bresenham/diamond-exit; that fits the hardware. Width 1.0 only unless `wideLines`. crocus uses line width 1.5 internally for some GL cases on gen<6 (`crocus_state.c:1988`) - examine |
| Depth bias | `WM_STATE.GlobalDepthOffsetEnable/Constant/Scale`, `3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP` (`crocus_state.c:7229-7240`, `7371-7377`) | native incl. clamp (`depthBiasClamp` optional). crocus comment: "Something weird going on with legacy_global_depth_bias, offset_constant, scaling and MRD"; piglit `gl-1.4-polygon-offset` fails on G41 (`crocus-g41-fails.txt:76`). Units need hardware calibration |
| Polygon mode line/point | clip kernel "unfilled" path with edge flags (`crocus_program.c:2100-2165`; `elk_clip_unfilled.c`) | `fillModeNonSolid` is optional; available if wanted |
| Cull mode, front face | `SF_STATE.CullMode`, `FrontWinding` | native |
| Scissor | per-viewport `SCISSOR_RECT` inside `SF_VIEWPORT`, `ScissorRectangleEnable` | native |
| Depth bounds test | none | optional |
| Blend | global factors/functions in `COLOR_CALC_STATE` (`gen40.xml:174-226`), per-RT enable + write mask in surface state (`crocus_state.c:5411-5425`) | `independentBlend` is optional -> do not expose (crocus: `indep_blend_func = ver >= 6`). Without it all attachments use identical blend state, so the hardware's per-surface enable and write mask are more than base Vulkan needs |
| Logic op | `COLOR_CALC_STATE.LogicOpEnable/Function` | `logicOp` optional; available |
| Occlusion queries | PIPE_CONTROL "Write PS Depth Count" | precise counts available |
| Pipeline statistics | `StatisticsEnable` bits exist per unit | optional feature |

---

## 7. Summary table: Vulkan concept -> Gen4 mechanism -> Mesa code to reuse -> gap

Paths are relative to `third_party/mesa/src`.

| Vulkan pipeline concept | Gen4.5 mechanism | Existing Mesa code to reuse | Gap |
|---|---|---|---|
| Vertex input bindings/attributes | `3DSTATE_VERTEX_BUFFERS` (<=17), `3DSTATE_VERTEX_ELEMENTS` (<=18) | `gallium/drivers/crocus/crocus_state.c` (VB/VE emission ~5835-5870, 7598-7730) | 16 bindings + 2 internal VBs exceeds 17; `Max Index` unused on gen4 (robustness); `Buffer Pitch` max 2047 vs `maxVertexInputBindingStride` 2048 |
| Instance rate / divisor | `VERTEX_BUFFER_STATE` INSTANCEDATA + step rate; `3DPRIMITIVE.StartInstanceLocation` (G45) | same; `crocus_state.c:8046` (compiled only for `GFX_VER >= 5`) | `StartInstanceLocation` never programmed by Mesa on G45; hardware test needed |
| `gl_VertexIndex`, `gl_InstanceIndex` | VF `STORE_VID`/`STORE_IID` + draw-params element | `intel/compiler/elk/elk_nir.c:228-330`; `crocus_state.c:7675-7692` | none known |
| Vertex shader | VS unit + `VS_STATE`, SIMD4x2 kernel | `intel/compiler/elk/elk_vec4*.cpp` | SSBO/image reads; integer-op audit; `gl_Layer`/view index |
| Tessellation / geometry | none / GS unit | - | optional; not exposed |
| Primitive topology | `3DPRIMITIVE` topology field | `crocus_state.c:190-214` | none (GS unit unused) |
| Clipping, clip distances | CLIP unit + driver kernel; user clip flags in VUE header | `intel/compiler/elk/elk_clip_*.c`, `elk_compile_clip.c`; `crocus_program.c:2066-2186` | [0,1] depth clip mode failing in crocus G41 CI; `shaderClipDistance` path through Vulkan (VS writes distances -> flags + clip kernel interpolation) untested |
| Viewport / scissor | `SF_VIEWPORT`, `CLIP_VIEWPORT`, `CC_VIEWPORT` | `crocus_state.c:5960-6055` | single viewport only |
| Rasterisation state | `SF_STATE` + driver SF kernel | `intel/compiler/elk/elk_compile_sf.c`; `crocus_state.c:7064-7113` | line/point rule conformance unverified |
| Varyings / interpolation | VUE (3-slot header + <=16 slots), SF kernel coefficients, FS LINE/PLN | `elk_vue_map.c`, `elk_interpolation_map.c`, `elk_fs_visitor.cpp:47-94` | exactly at the 64-component minimum; bit-exact flat integers unverified |
| Depth bias | `WM_STATE` global depth offset + clamp command | `crocus_state.c:7229-7240` | unit scaling needs calibration |
| Fragment shader | WM unit + `WM_STATE`, one SIMD8 or SIMD16 kernel | `intel/compiler/elk/elk_fs*.cpp`, `elk_lower_logical_sends.cpp` | SSBO/image access; `OpImageGather`, `OpImageQueryLod`; `bitCount` |
| Colour outputs / MRT | one RT-write message per target | `elk_lower_logical_sends.cpp:117-340`; `elk_eu_emit.c:2187-2290` | none for 4 attachments |
| Blend / logic op / write mask | `COLOR_CALC_STATE` (global) + per-surface enable and write disables | `crocus_state.c:1500-1600`, `5405-5460` | no independent blend functions (optional) |
| Depth / stencil test | `COLOR_CALC_STATE`, `3DSTATE_DEPTH_BUFFER` | crocus | no separate stencil, no HiZ (formats topic) |
| Multisampling | none | - | **4x MSAA required by limits table; no hardware support** (outside this topic, but blocks conformance) |
| Push constants | CURBE slice per stage | `crocus_state.c:820-1028`; `elk_fs.cpp:1925-1957`; `elk_vec4.cpp:1525-1582` | wire Vulkan push ranges to `param[]` |
| Uniform buffers | CURBE push + OWord (dual) block read + sampler `ld` | `elk_fs_nir.cpp:4939-5092`; `elk_vec4_nir.cpp:615-710`; `elk_nir_analyze_ubo_ranges.c` | multi-UBO on gen4 never exercised (crocus exposes 1); no dynamic array indexing |
| Storage buffers (read) | DWord scattered read / OWord dual block read / `ld` | `elk_vec4_generator.cpp:1125-1160, 1247-1320` as templates | no gen4 codegen; asserts at `elk_fs_nir.cpp:5220`, `elk_vec4_nir.cpp:524` |
| Storage buffers (write), atomics | DWord scattered write / OWord dual block write; no atomics | `generate_scratch_write` (`elk_vec4_generator.cpp:1168-1245`) as template | new codegen; only mandatory in compute |
| Sampled images / samplers | sampler shared function, 16 sampler states, `SAMPLER_STATE` table | `elk_lower_logical_sends.cpp:345-449`; `elk_fs_generator.cpp:900-1100`; crocus sampler upload | separate sampler/image mapping; gather; query LOD; seamless cube; integer formats documented for `ld` only; no shadow compare on arrays |
| Texel buffers | `ld` on `SURFTYPE_BUFFER` | UBO varying-pull path | integer formats and size limits unverified; not exposed by crocus on gen4 |
| Storage images | `ld` for read; buffer alias + scattered write, or media block write | `elk_nir_lower_storage_image.c` (format packing only) | no write path; only mandatory in compute |
| Input attachments | `txf` at fragment coordinate | `nir_lower_input_attachments` (used by hasvk) | flush between subpasses; stencil sampling; per-view layer |
| Compute pipelines | none (no GPGPU pipeline) | - | **CPU execution or FS/media emulation; nothing exists** |
| Multiview | array surfaces via `Minimum Array Element`; possibly VUE-header RTAI | `intel/vulkan_hasvk/anv_nir_lower_multiview.c` (logic only) | draw replication to be written; RTAI route unverified |
| Occlusion query | PIPE_CONTROL write PS depth count | `crocus_query.c` | none known |
| Dynamic state (viewport, scissor, bias, blend constants, stencil ref) | unit-state re-upload + pipelined pointers | crocus dirty-bit machinery | every change re-emits indirect state |

---

## 8. Open questions / needs hardware

1. **[0,1] depth clip mode.** Why does `clip_control.depth_mode_zero_to_one` fail on G41 in crocus CI? Is `APIMODE_D3D` broken in hardware, or is the clip kernel's near plane wrong? Decides native vs. shader-lowered clip-space Z.
2. **DWord Scattered Read/Write on G45 from VS and FS kernels.** Does it work through the surface-state model against an ordinary GEM buffer, which target cache (data/render/sampler) must be used for reads, and does the bounds check behave as documented? Underpins SSBOs and `robustBufferAccess`.
3. **Buffer writes from shaders:** `Render Cache Read Write Mode`, write-commit behaviour, and coherency with the sampler cache after a flush.
4. **Start instance:** `gen45.xml` defines `Start Instance Location`; confirm on hardware that instance-rate buffers and `STORE_IID` behave as Vulkan expects with a non-zero `firstInstance` (InstanceIndex must include the base; the VF's IID may or may not). Verification-pass note: crocus only sets this field for `GFX_VER >= 5`, so nothing in Mesa has ever used it on G45; the PRM pseudocode adds `StartInstanceLocation` to the buffer index separately from `InstanceID`, which suggests IID excludes the base.
5. **VUE header Render Target Array Index / Viewport Index written by the VS with GS disabled** - does it reach the RT write and the depth buffer? Decides single-draw multiview and whether `multiViewport` is feasible.
6. **Integer bit-exactness through SF/WM** for flat integer varyings with denormal/NaN bit patterns under `FLOATING_POINT_MODE_Alternate`.
7. **Raw integer data through float `ld`** on buffer surfaces (varying-offset UBO path); alternatively switch to scattered reads.
8. **Texel buffers with integer formats and >64k elements** via `ld` on G45; why crocus gates TBOs at gen6.
9. **`resinfo` semantics** (MIPCount off-by-one, array/cube depth) and `ld` LOD handling on G45.
10. **Seamless cube map filtering** behaviour on G45 and the cost of emulating it.
11. **`OpImageGather` and `OpImageQueryLod` emulation accuracy** against CTS tolerances.
12. **Line and point rasterisation rules vs. Vulkan CTS** (diamond-exit, last pixel, point sprite coverage, upper-left origin fill rule).
13. **Depth bias units** on D16/D24/D32F and the "weird" MRD scaling noted in crocus.
14. **Maximum practical kernel size and FS register pressure** for SPIR-V-sized shaders: spilling works, but with 16 MRFs, SIMD16-only `ld`/`sample_l` and SIMD8-only gradients/int-div, how often does SIMD16 compilation fail?
15. **Vertex fetch robustness:** is `VERTEX_BUFFER_STATE.Max Index` enforced on G45, and what does out-of-range fetch return?
16. **Compute strategy:** CPU execution cost and GPU/CPU synchronisation model; whether the gen4 media pipeline is a realistic accelerator.
17. **Integer built-in completeness** in elk for gen4 on both backends (`bitCount` confirmed broken; carry/borrow/extended multiply unverified).
18. **4x MSAA requirement** - hardware has none; decide between non-conformant exposure and software/supersampling emulation (belongs to the conformance topic but affects FS compilation: sample mask, `gl_SampleID`).
19. ~~Vulkan spec statement that a graphics-capable implementation must expose a graphics+compute queue family was not re-fetched in this pass.~~ Resolved in the verification pass (confirmed, see §5.4).
20. (Added in verification pass) **DWord Scattered out-of-bounds behaviour** - the PRM gives two incompatible descriptions (§3.4); test reads and writes past the end of a `SURFTYPE_BUFFER`.
21. (Added in verification pass) **Integer-format sampling:** does `sample_l`/`sample` on UINT/SINT formats really fail on G45 as PRM-V4 §4.8.1.4 says, or only filtering? Decides whether integer `texture()` must be lowered to `ld`.
22. (Added in verification pass) **Shadow compare on 2D-array depth textures** (`sample_c` "arrays are not supported") and **SIMD4x2 `ld` on 2D arrays** (Pre-DevIL erratum).
23. (Added in verification pass) **Vertex stride 2048** versus the 11-bit `Buffer Pitch` field.

---

## 9. Sources

### Mesa source (third_party/mesa, commit bb986060e010, read directly)

- `src/intel/compiler/elk/elk_compiler.c`, `elk_compiler.h`, `elk_nir.c`, `elk_nir_options.c`
- `src/intel/compiler/elk/elk_fs.cpp`, `elk_fs_nir.cpp`, `elk_fs_visitor.cpp`, `elk_fs_generator.cpp`, `elk_fs_reg_allocate.cpp`, `elk_fs_thread_payload.cpp`, `elk_lower_logical_sends.cpp`
- `src/intel/compiler/elk/elk_vec4.cpp`, `elk_vec4_nir.cpp`, `elk_vec4_visitor.cpp`, `elk_vec4_generator.cpp`
- `src/intel/compiler/elk/elk_eu.c`, `elk_eu.h`, `elk_eu_emit.c`, `elk_eu_defines.h`, `elk_reg.h`
- `src/intel/compiler/elk/elk_compile_clip.c`, `elk_clip_util.c` (and line counts/greps of `elk_clip_tri.c`, `elk_clip_line.c`, `elk_clip_unfilled.c`), `elk_compile_sf.c` (grep only), `elk_compile_ff_gs.c`, `elk_vue_map.c`, `elk_nir_lower_storage_image.c` (grep only)
- `src/intel/genxml/gen40.xml`, `src/intel/genxml/gen45.xml`
- `src/intel/dev/intel_device_info.c`
- `src/gallium/drivers/crocus/crocus_state.c`, `crocus_program.c`, `crocus_draw.c`, `crocus_screen.c`, `crocus_context.h`
- `src/gallium/drivers/crocus/ci/crocus-g41-fails.txt`, `crocus-g41-skips.txt`, `deqp-crocus-g41.toml`
- `src/intel/vulkan_hasvk/meson.build`, `anv_device.c` (grep), directory listing
- `src/vulkan/registry/vk.xml` (feature requirement blocks for VK_VERSION_1_0 / 1_1)
- `include/pci_ids/crocus_pci_ids.h` (0x2a42 = g4x "Mobile Intel GM45 Express Chipset")

### Intel PRM (downloaded and text-extracted)

- Index page: https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/g45-chipset.html
- G45 Volume 2: 3D/Media (321393-001 rev 2.0a): https://cdrdv2.intel.com/v1/dl/getcontent/691012 - VUE vertex header (Table 2-2), 3DSTATE_VERTEX_BUFFERS/ELEMENTS, CLIP_STATE API mode and VertexClipTest, §5.5.2 Stream Output, §6.2.6 guardband/wide lines, §7.3.13 line rasterisation, URB entry size fields
- G45 Volume 4: Subsystem and Cores (321395-001 rev 2.0a): https://cdrdv2.intel.com/v1/dl/getcontent/691014 - §4.8.1 sampler messages, §5.2-5.7 data-port models/ordering/MRT, §5.10.1-5.10.9 data-port messages

### Vulkan specification

- Required Limits table: https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/limits.adoc
- Feature Requirements section (generated list not included in the file; used `vk.xml` instead): https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/features.adoc

### Attempted but not retrievable (HTTP 403 / too large)

- https://docs.vulkan.org/spec/latest/chapters/limits.html, https://docs.vulkan.org/spec/latest/chapters/features.html
- https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html (exceeds fetch size limit)
- https://xorg.freedesktop.org/docs/intel/G45/ , https://www.phoronix.com/review/intel_g45_dump

---

## Verification log (independent pass)

Date: 2026-11-22. Adversarial re-check of the load-bearing claims above. Nothing was run on hardware; "confirmed" below means "the cited source says what the document says it says".

### Method

- Mesa: every cited file was re-opened in `third_party/mesa` (commit `bb986060e01093a611b962b32fcc90b8d961b706`, `VERSION` = 27.0.0-devel) and the cited line ranges were printed with line numbers.
- Intel PRM: `reference/intel-prm-g45/Vol_2_G45_3dmedia.pdf` and `Vol_4_G45_subsystem.pdf` were re-extracted with `pdftotext -layout` and the cited sections read. The two `cdrdv2.intel.com` URLs in §9 were downloaded again and are byte-identical to those local copies (SHA-256 `f9b4d21c...0fc4c0` for Vol 2, `dd5b1535...4c7398` for Vol 4; title pages read "Document Number: 321393-001" / "321395-001", Revision 2.0a, February 2009). The 965/G35 Vol 2 (`reference/intel-prm-965-g35/VOL_2_3D_media.pdf`) was used for one negative check.
- Vulkan: `reference/khronos/vkspec-1.1.127-core.pdf` (text-extracted) for §30.1 Feature Requirements, Table 30 Required Limits, §19.1.6, the `VkQueueFlagBits` text and Appendix A; `chapters/limits.adoc` re-downloaded from the URL in §9 (HTTP 200, 441,254 bytes) and the Required Limits rows grepped; `src/vulkan/registry/vk.xml` lines 20387-20391 and 20745-20753 read.
- The Intel index page (`www.intel.com/.../g45-chipset.html`) answered HTTP 403 to a scripted client and was not re-read.

### Outcome per key claim

| # | Claim | Outcome |
|---|---|---|
| 1 | elk compiles only VS (vec4) and FS (scalar) on gen4; crocus enables only VS+FS caps below gen6 | Confirmed (`elk_compiler.c:35-38`; `crocus_screen.c:147-150,203-204`) |
| 2 | hasvk builds 7.0/7.5/8.0 only; SSBO asserts `ver >= 7` (FS) / `ver == 7` (vec4) | Confirmed (`vulkan_hasvk/meson.build:98-100`; `elk_fs_nir.cpp:5220,5259`; `elk_vec4_nir.cpp:462,524`) |
| 3 | Gen4 unit-state structs + `3DSTATE_PIPELINED_POINTERS`; CLIP/SF kernels keyed on primitive, VUE layout, interpolation, provoking vertex, polygon mode | Confirmed. Nuance: with `ELK_CLIP_MODE_NORMAL` the kernel is always *supplied* but only *runs* for must-clip primitives |
| 4 | CURBE split WM/clip/VS, 32 x 64-byte units; FS 16 / VS 32 EU registers; 128-byte push constants fit | Confirmed, including the inconsistent arithmetic in the crocus comment. Added: clip planes come from CURBE only when user planes are enabled |
| 5 | 3-slot VUE header; varyings capped at 16; VS URB entry capped at 5 units; hardware allows 32 | Confirmed except the "5-unit cap": `max_entry_size` in the crocus table is never read. Corrected in §2.3 |
| 6 | 18 vertex elements, 17 VBs, native instancing, VF VertexID/InstanceID, Start Instance Location on G45 | Corrected. PRM and genxml confirm all of it and the 965 Vol 2 has no Start Instance field, but "crocus programs it (`crocus_state.c:8046`)" is wrong for G45: the line is under `#if GFX_VER >= 5`. Fixed in §2.7, §7, §8 |
| 7 | G45 data port: OWord Block, OWord Dual Block, DWord Scattered read and write on `SURFTYPE_BUFFER`; OOB reads 0 / writes dropped for DWord Scattered; no typed/untyped/atomics | Corrected. Message set, restrictions and the absence of atomics are confirmed (PRM-V4 §5.10.1.1.2, §5.10.2, §5.10.3, §5.10.5; `elk_eu_defines.h:589-655`). The DWord Scattered OOB statement is one of two contradictory sentences in §5.10.5; downgraded to UNVERIFIED in §1, §3.4, §5.2 |
| 8 | elk uses these messages on gen4 only for constants and scratch; generic gen<6 DWord-scattered branch has a wrong SFID and is dead | Confirmed. The only emitters of the logical DWord-scattered opcodes are `load_scratch`/`store_scratch` (`elk_fs_nir.cpp:5480,5537`), both behind `assert(devinfo->ver >= 7)`; value 1 is `ELK_SFID_MATH` (`elk_eu_defines.h:491`) |
| 9 | Gen4.5 sampler message set, 4-bit sampler index, single-width forms | Confirmed against the §4.8.1.3 table and elk. Minor: the PRM also lists a plain SIMD8 `sample` and a SIMD8 `ld` (without LOD); elk's "no SIMD8 LD-with-LOD" comment is consistent with that. Line ref fixed (1093 -> 1094). The adjacent sentence about integer textures via `sample_l` was wrong and is corrected in §3.3 |
| 10 | EU: structured flow control, shifts/logic/MUL, LZD, PLN/MOVI, MATH shared function incl. integer divide (SIMD8); no MAD/LRP/MATH instruction/gen7 bit ops | Confirmed (`elk_eu.c:609-709`; `elk_fs.cpp:4543-4578`) |
| 11 | `bitCount` broken on gen4 | Confirmed at source level and extended: the vec4 backend emits CBIT as well (`elk_vec4_nir.cpp:1526-1529`). Not executed, so "invalid instruction" remains an inference |
| 12 | Only `robustBufferAccess` and `multiview` are required features; listed limits | Confirmed (Vulkan 1.1.127 §30.1: "All other features defined in the Specification are optional"; Table 30; `limits.adoc`; `vk.xml`). Caveat added in §1: feature bits are not the whole mandatory set |
| 13 | No multisampling on gen4; 4x MSAA limit cannot be met natively | Confirmed, and stronger than "medium": besides the elk asserts, PRM-V4 SURFACE_STATE reads "Number of Multisamples. Reserved : MBZ" and `gen40.xml`/`gen45.xml` contain no multisample field |
| 14 | `APIMode = D3D` gives clip Z [0,1] per PRM pseudocode; G41 CI fails `depth_mode_zero_to_one` | Confirmed, including the field-table/pseudocode disagreement (PRM-V2 CLIP_STATE DW5 bit 30 vs VertexClipTest). The near-plane hypothesis is now backed by source (§6.3) but its link to the CI failure is still unproven |
| 15 | VUE header RTAI / Viewport Index read back by the GS unit even when disabled, routed to RT write | Partly corrected. Table 2-2 and PRM-V4 §5.10.6.3 say what is quoted, and the PS thread payload carries both fields in R1 (PRM-V2 WM chapter, thread-payload table; the exact dword is not resolvable from the text dump), but "(even if disabled)" is stated for the Viewport Index only. Wording fixed in §2.4. Remains untested |

### Other statements checked

- Upgraded from UNVERIFIED to confirmed: graphics+compute queue family requirement (§5.4, §8.19); basic `OpImageGather` not feature-gated (§3.3); triangle-fan provoking vertex (§6.4); clip kernel copies the vertex header to generated vertices (§6.2); no generic tg4->txf or query-LOD lowering in `nir_lower_tex` (§5.9); carry/borrow/extended-multiply handling (§4.3).
- Corrected: buffer surface size is 2^27 entries, not 2^37 (§5.2); gen4 vec4 UBO loads also need an immediate block index (§3.5, §4.3); scratch-pointer line reference (§3.6).
- Confirmed without change: `has_negative_rhw_bug` only for `verx10 == 40`; `NegativeWClipTestEnable` and 8 clip flags on G45; G4X URB size 384, 32 VS threads, 10 EUs x 5 threads; ff_gs only for QUADLIST/QUADSTRIP/LINELOOP; system-value element lowering (`elk_nir.c:271-316`); single FS kernel, widest wins (`elk_fs.cpp:6739-6749`); COMPR4 on G45; 128 GRF / 16 MRF / message length 15; write-commit use for gen<6 scratch; dual-source blend supported on DevCL-B and DevCTG; MRT via one RT write per target; PRM section numbers 5.5.2, 6.2.6.3 and 7.3.13 in Vol 2 and 5.4, 5.7.4, 5.10.x and 4.8.1.x in Vol 4; `max_stream_output_buffers`, `max_viewports`, `texture_buffer_objects`, `fbfetch` caps; `crocus-g41-fails.txt` lines 1-2, 4-9, 76 and 97.
- PRM-V4 §5.1 additionally states that all data-port writes go through the render cache, that the data cache is read-only, linear-only and physically the sampler cache; this supports the flush requirement described in §5.2.

### New findings added to the document

1. `Buffer Pitch` is U11, [0,2047] bytes, against a required `maxVertexInputBindingStride` of 2048 (§2.7).
2. Integer (UINT/SINT) surface formats are documented as legal only for `ld`/`resinfo`, not for any `sample*` message (§3.3).
3. `sample_c` family: "1D and 2D arrays are not supported"; Pre-DevIL erratum on SIMD8/SIMD4x2 `ld` coordinates (§3.3).
4. DWord Scattered out-of-bounds semantics are contradictory in the PRM (§3.4).
5. `Max Index` semantics are spelled out by the PRM (0 disables checking; out-of-range returns 0) (§2.7).
6. The clip kernel has no clip-space-Z awareness (§6.3).

### Not verified in this pass

- Anything requiring the hardware: every item still marked UNVERIFIED on hardware, and all open questions in §8 other than item 19.
- A number of secondary line references were spot-checked rather than exhaustively re-read; several are off by a few lines without affecting the claim (e.g. `SpritePointEnable` is at `crocus_state.c:7086`, the origin biases at 7087-7088, the depth-offset block at 7236-7242, the cube-gradient check at `elk_nir.c:956-957`).
- §6.4 rasterisation-rule statements beyond the existence of the cited PRM sections; the Ironlake PRM was not consulted to cross-check the [DevCTG]/[Pre-DevIL] tags.
- `VkPhysicalDeviceSubgroupProperties` obligations for the compute stage and the mandatory-format tables are outside this document and were not examined here.
