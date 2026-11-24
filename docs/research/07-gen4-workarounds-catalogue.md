# 07 - Gen4 / Gen4.5 hardware workarounds and errata catalogue

Status: research pass 1 (2026-11-22). No hardware was available. Intel never published a Gen4
workaround ("WA") list, so this catalogue is reconstructed from driver source and from the errata
that are printed inline in the public PRMs and chipset specification updates. Every row was read in
the cited source; anything not confirmed from a primary source is marked **UNVERIFIED**.

Target of the project: GM45 / GMA 4500MHD (`g4x`, "CTG", Gen4.5, PCI 8086:2a42). "965" below means the
original Gen4 (Broadwater `DevBW` = 965G/Q, Crestline `DevCL` = GM965); "G4X" means Gen4.5
(Cantiga `DevCTG` = GM45, Eaglelake `DevEL`/ELK = G45).

## Sources and citation conventions

| Tag | Source | Version read |
|---|---|---|
| `mesa:` | `third_party/mesa/` (crocus, elk, isl, blorp) | 27.0.0-devel, commit `bb986060e010` (2026-10-29) |
| `amber:` | Mesa `amber` branch, `src/mesa/drivers/dri/i965/` | commit `027ccc89b2ab` (2024-04-23), files saved under `reference/_wayback/E-errata-workarounds/src/mesa-amber-i965/` |
| `i915:` | Linux `drivers/gpu/drm/i915/` | tag `v6.8`, files saved under `reference/_wayback/E-errata-workarounds/src/linux-v6.8/` (path separators replaced by `_`) |
| `sna:` | xf86-video-intel `src/sna/` | master `4a64400ec6a7`, files saved under `reference/_wayback/E-errata-workarounds/src/xf86-video-intel/` |
| PRM-G45 V*n* | `reference/intel-prm-g45/` (Jan/Feb 2009) | located by quoted text; "p." is the PDF page index from text extraction |
| PRM-965 V*n* | `reference/intel-prm-965-g35/` (Jan 2008) | same |
| SU *number* | chipset specification updates, see section 9 | revisions stated per row |
| fdo #*n* | `https://bugs.freedesktop.org/show_bug.cgi?id=n` | fetched live 2026-11-22 |
| list | `https://lists.freedesktop.org/archives/<list>/<month>/<id>.html` | fetched live 2026-11-22 |

Line numbers are those of the versions above and will drift.

Platform column: **965** = original Gen4 only, **G4X** = Gen4.5 only, **both** = all Gen4,
**4-5** = Gen4, Gen4.5 and Ironlake, **4.5-5** = G4X and Ironlake.

---

## 1. What matters for GM45 (summary)

1. **Most of the famous Gen4 errata do not apply to GM45.** The negative-RHW clip bug, the SEND
   destination-dependency errata, the mask-stack-not-reset erratum, the float-CMP destination-type
   bug, the depth-interpolator hang after CONSTANT_BUFFER, the "cannot render to a non-tile-aligned
   miplevel" restriction and the sampler return-format field are all gated on `verx10 == 40` /
   `!is_g4x` in Mesa (rows C1-C5, B1, A4, D1, D5).
2. **Still required on GM45** (rows marked G4X, both, 4-5 or 4.5-5): URB_FENCE must not straddle a
   64-byte cacheline (A1); STATE_BASE_ADDRESS requires re-emitting pipelined pointers, binding-table
   pointers and (for media) MEDIA_STATE_POINTERS (A2); CONSTANT_BUFFER must be re-sent in every batch
   because the kernel disables its save/restore (E3) and after every URB_FENCE that touches the CS
   allocation (A3); the pipeline must be flushed before PIPELINE_SELECT (A5); dual-source blending
   requires blending to be enabled on RT 0 (B4); depth buffers must be Y-tiled (D6); 128-bpp render
   targets must not be Y-tiled (D7); cube maps use the 3D-style layout and are addressed one face at
   a time for rendering/blits (D8); depth/stencil intra-tile offsets must have their low 3 bits clear
   (D4); SIMD16 code must obey the even-register alignment rule (C8); the kernel masks the pipelined
   render-cache flush (E1) and sets VS_TIMER_DISPATCH (E2); MSI is not used (E7); VT-d on the IGD is
   disabled by the kernel (E9).
3. **Unresolved hazard reported on GM45 itself**: the SNA 2D driver ships a permanent
   "flush after every rectangle" workaround for corruption that its author attributed to VUE reuse
   in the URB (section 7). Mesa has no equivalent and renders correctly without it; the trigger in
   SNA is its own SF kernel plus RECTLIST with high thread counts. Treat as a risk to test for when
   writing custom SF/clip kernels, not as an established hardware rule.
4. **Latent bug in crocus**: the URB_FENCE cacheline padding is computed on a byte count with the
   dword-based test inherited from i965 and can never fire (A1). A new driver should implement the
   rule from the PRM text, not copy crocus.
5. **Published chipset errata** (section 9) contain nothing about the render engine. The
   graphics-relevant ones are platform issues: VT-d + IGD hangs/corruption, GTT updates through I/O
   space under VT-d, overlay corruption after pipe B use, Flex Memory (asymmetric dual channel)
   corruption, and on GM965 the MSI de-feature for device 2.

---

## 2. Command stream, flushing and state management

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| A1 | Emitting `URB_FENCE` (3 dwords) | Pads with zero dwords / `MI_NOOP` so the command does not cross a 64-byte cacheline. i965: `if ((USED_BATCH & 15) > 12)` with `USED_BATCH` in dwords. SNA: `while ((nbatch & 15) > 12) OUT_BATCH(MI_NOOP)`. **crocus applies the same `& 15 > 12` test to a byte count (`crocus_batch_bytes_used`), which is always a multiple of 4, so the padding never happens.** | 4-5 (PRM note is untagged) | PRM-G45 V1a s.3.4.1 URB_FENCE, note 5: "To workaround a silicon issue it is required that this instruction be programmed within a 64 byte cacheline aligned memory chunk (i.e., it must not cross a 64-byte cacheline boundary.)"; `amber:brw_urb.c:259`; `sna:gen4_render.c:831`; `mesa:src/gallium/drivers/crocus/crocus_state.c:813`, `crocus_batch.h:218` | Rule confirmed in PRM. crocus defect found by reading only; not tested on hardware. |
| A2 | `STATE_BASE_ADDRESS` changed | Re-emits 3DSTATE_PIPELINED_POINTERS, 3DSTATE_BINDING_TABLE_POINTERS (and MEDIA_STATE_POINTERS for media) afterwards; code comment cites "section 3.6.1 of VOL1 of the 965 PRM" and says this "continues through Ironlake". | 4-5 | `mesa:.../crocus/crocus_state.c:5612`; `amber:brw_misc_state.c:900` | confirmed in source; PRM section number not re-checked: UNVERIFIED as to section |
| A3 | `URB_FENCE` changes the CS URB allocation | Re-issues `CONSTANT_BUFFER` before CURBE data is used ("Modifying the CS URB allocation via URB_FENCE invalidates any previous CURBE entries"). | 4-5 | `amber:brw_curbe.c:298` (quotes "gfx4 PRM, volume 1, section 3.9.8") | confirmed in source |
| A4 | 965 only: CC_STATE has all depth fields disabled, WM_STATE has only "PS Use Source Depth", then CONSTANT_BUFFER, then 3DPRIMITIVE -> GPU hang ("Broadwater/Crestline depth interpolator bug") | Emits a non-pipelined state command (`3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP`, value 0) after CONSTANT_BUFFER whenever the FS reads fragment depth, "to drain the windowizer pipeline". | 965 | `mesa:.../crocus/crocus_state.c:1029-1052`; `amber:brw_curbe.c:317-340` | confirmed; described in code as "the recommended workaround", Intel document not public |
| A5 | `PIPELINE_SELECT` | Emits `MI_FLUSH` first: "Software must ensure the current pipeline is flushed via an MI_FLUSH or PIPE_CONTROL prior to the execution of PIPELINE_SELECT" (Project: PRE-DEVSNB, quoted from Intel BXML). Opcode of PIPELINE_SELECT differs: `CMD_PIPELINE_SELECT_965` vs `CMD_PIPELINE_SELECT_GM45`. | 4-5 (opcode: 965 vs G4X+) | `mesa:.../crocus/crocus_state.c:1265-1273`; `amber:brw_misc_state.c:472-474`; `sna:gen4_render.c:881-884` | confirmed |
| A6 | Flushing render cache for readback / render-to-texture | Uses plain `PIPE_CONTROL`; "On gen4-5, a regular pipe control seems to suffice" (no CS-stall/post-sync dance as on Gen6). Texture Cache Flush bit and Indirect State Pointers Disable bit exist only from G4X. | both; TC flush bit G4X+ | `mesa:.../crocus/crocus_pipe_control.c:199`, `crocus_state.c:8908-8917`; `amber:brw_pipe_control.c:345,422`; `sna:gen4_render.c:645` | confirmed |
| A7 | Switching 3D -> media pipeline | PRM "Step 1.5: SF_STATE + URB_FENCE Errata": before PIPELINE_SELECT, send SF_STATE with Number of URB Entries = 0 and URB_FENCE with all 3D fences (CS, VS, GS, CL, SF) = 0. Not implemented in crocus (no media pipeline use). | untagged in PRM | PRM-G45 V2, media programming sequence, text "Step 1.5: SF_STATE + URB_FENCE Errata" (p.332); same text in PRM-965 V2 (p.300) | confirmed in PRM; no driver code found: UNVERIFIED in practice. Relevant to any media-pipeline compute experiment. |
| A8 | Ironlake only: change of clip max threads | `MI_FLUSH` before 3DSTATE_PIPELINED_POINTERS ("Need to flush before changing clip max threads for errata"). Listed because the code sits in the shared Gen4/5 path and is easy to mis-apply. | Gen5 only | `mesa:.../crocus/crocus_state.c:377-380`; `amber:brw_misc_state.c:59-63` | confirmed; not needed on G4X per source |
| A9 | SF/CLIP URB read length | Programs `urb_entry_read_length = ceil((max_source_attr + 1) / 2)`; quoted "[errata] Corruption/Hang possible if length programmed larger than recommended" is Sandy Bridge PRM text, used in the Gen6+ path. | Gen6+ | `mesa:.../crocus/crocus_state.c:4642` | not a Gen4 rule; listed to prevent misattribution |
| A10 | VS URB entry count | 965: up to 32 VS entries; G4X: up to 64 ("For VS, the number of entries may be 8, 12, 16, or 32 (or 64 on G4X)"). URB size 256 (965) vs 384 (G4X) units. | both, different limits | `mesa:.../crocus/crocus_state.c:743`; `amber:brw_urb.c:72,160`; `mesa:src/intel/dev/intel_device_info.c:122-158` | confirmed |
| A11 | Vertex element layout | `DestinationElementOffset = i * 4` must be programmed in VERTEX_ELEMENT_STATE (field exists only before Gen5). | both | `mesa:.../crocus/crocus_state.c:3880-3882, 7692-7711` | confirmed |
| A12 | Kernel start pointers | KSP is a relocated graphics address into the program cache BO on Gen4 (offset from General State Base on Gen5+); one FS kernel only (`KernelStartPointer0`), no separate 8/16-wide entry points. | both | `mesa:.../crocus/crocus_state.c:4883-4884, 7189-7196` | confirmed |
| A13 | 3DSTATE_AA_LINE_PARAMETERS | Not emitted on 965 ("Original Gfx4 doesn't have 3DSTATE_AA_LINE_PARAMETERS"); emitted on G4X+ with legacy coverage. `AALineDistanceMode = TRUE` in SF_STATE only on G4X+. | G4X+ | `amber:brw_misc_state.c:718`; `mesa:.../crocus/crocus_state.c:1382-1385, 7098-7100` | confirmed |

## 3. Clip / SF / WM fixed functions

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| B1 | Vertex with negative RHW (w < 0) on 965: "All VP and GB ObjectOutcodes are UNDEFINED if any vertex of the object has a negative RHW component" | VS: tests `ndc.w < 0`, sets NDC to 0 and sets user-clip flag 6 in the VUE header. CLIP_STATE: `UserClipDistanceClipTestEnableBitmask = (planes & 0x3f) \| 0x40` (hence only 6 user clip planes on 965). Clip kernel: if thread payload R0.2 bit 20 is set, forces clip against all fixed planes / re-runs the clip test; line clipper kills the thread when both endpoints are negative. On G4X instead: `NegativeWClipTestEnable = true`, 8 user planes. | 965 (G4X uses the hardware NEGW test) | `mesa:src/intel/compiler/elk/elk_compiler.c:32`, `elk_vec4_visitor.cpp:855-875`, `elk_clip_tri.c:606-617`, `elk_clip_line.c:122-128,176-186`, `elk_clip_util.c:399`; `mesa:.../crocus/crocus_state.c:6707-6722`, `crocus_screen.c:359`; PRM-G45 V2 s.6.2.3 "Negative-W Clipping Errata" (6.2.3.1 DevBW, DevCL-A; 6.2.3.2 DevCL-B partial fix) | confirmed |
| B2 | Tristrip crossing a viewport-XY or user clip boundary: trivial-reject object followed by trivial-accept object can be emitted with the wrong TRISTRIP/TRISTRIP_REV type, giving wrong face culling | PRM documents the clip-unit bug; no dedicated code found in crocus/elk (Mesa always runs a CLIP kernel with guardband test enabled). | PRM tag: [Pre-DevBW-E1], [DevCL], **[DevCTG-A]** | PRM-G45 V2 s.6.2.4 "Tristrip Clipping Errata" (p.156); the DevCTG-A tag is absent from the 965 edition (PRM-965 V2 s.6.2.4, p.138) | confirmed in PRM. Whether production GM45 (B-stepping per SU 320123) is affected: UNVERIFIED |
| B3 | Query needing depth statistics (occlusion) with alpha test / kill and a "promoted" early-Z mode | "Crazy workaround in the windowizer": when `stats_wm` and PS kill are set and the IZ table mode is P, source depth must be delivered in the payload and passed unmodified to the render-target write. | 4-5 | `mesa:src/intel/compiler/elk/elk_fs_thread_payload.cpp:309-329`, `elk_fs_visitor.cpp:334-343`; `amber:brw_queryobj.c:303` ("Depth statistics on Gfx4 require strange workarounds"); cites "11.5.3.2: Early Depth Test Cases [Pre-DevGT]" of the Windower B-Spec (not public) | confirmed in source; B-Spec text not available |
| B4 | Dual-source blend shader bound while blending disabled on RT 0 | Forces `ColorBufferBlendEnable = 1` with ADD / ONE / ZERO dummy factors: "Gen4/GM45/ILK can't handle ColorBufferBlendEnable == 0 when a dual src blend shader is in use". Dual source exposed only from G4X (`max_dual_source_render_targets = verx10 >= 45`; "in theory CL (965gm) can do this"). | 4-5 (feature G4X+) | `mesa:.../crocus/crocus_state.c:1564-1576, 5420-5421`, `crocus_screen.c:343-344`; PRM-G45 V4 "[Pre-DevCTG-B]: The dual source message cannot be used if the Antialias Alpha Present to Render Target bit ... / Alpha Test Enable ... is enabled", "[DevBW, DevCL-A] Errata: Dual Source messages are not supported" | confirmed |
| B5 | Transposed URB read (WM_STATE) | "[DevCTG-A] Errata: If this field is set, CURBE data into the pixel shader is also transposed on dispatch." Mesa does not use transposed reads. | PRM tag DevCTG-A | PRM-G45 V2 WM_STATE (p.249) | confirmed in PRM; effect on B-stepping UNVERIFIED |
| B6 | Write-only depth/stencil -> read/write depth/stencil transition | "[DevBW,DevCL-A] Errata: Software must issue a PIPE_CONTROL command with the Write Cache Flush Enable set before transitioning from write-only depth/stencil mode ... to read/write depth/stencil mode ..., otherwise operation is UNDEFINED." No dedicated code found in crocus. | 965 (DevBW, DevCL-A) | PRM-G45 V2 COLOR_CALC_STATE (p.318) | confirmed in PRM; not tagged for CTG |
| B7 | Blend factor SRC_ALPHA_SATURATE; post-blend clamp | Several "[DevBW,DevCL] Erratum" notes on BLENDFACTOR_SRC_ALPHA_SATURATE and Post-Blend Color Clamp. Not transcribed in full here. | 965 | PRM-G45 V2 (p.323-324) | confirmed present; details not transcribed |
| B8 | Depth buffer tiling | Depth buffer must be tiled and Y-major; errata table "BWT014 The Depth Buffer Must be Tiled, it cannot be linear" is tagged DevBW-A,B, but "In testing, the linear configuration doesn't seem to work on I965. We choose to be consistent and require tiling for gfx4-5." | both (by Mesa policy) | `mesa:src/intel/isl/isl_gfx4.c:49-65`; PRM-G45 V2 3DSTATE_DEPTH_BUFFER (p.273) | confirmed (also listed as D6) |
| B9 | Max WM threads | 965: 32 (8 EUs x 4); G4X: 50 (10 EUs x 5). SNA uses 32 / 50 and SF 24. | both | `mesa:src/intel/dev/intel_device_info.c:122-158`; `sna:gen4_render.c:98-100,3135` | confirmed |

## 4. EU / shader compiler

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| C1 | SEND writes a GRF that an earlier in-flight instruction also writes ("[DevBW, DevCL] ... the hardware does not check for post destination dependencies on this instruction") | Before each SEND, inserts dependency-resolving MOVs for every GRF the SEND will write that has a pending write in the block. | 965 | `mesa:src/intel/compiler/elk/elk_fs.cpp:3085-3165, 3224-3236` (skipped when `platform == G4X`) | confirmed |
| C2 | "[DevBW, DevCL] Errata: A destination register from a send can not be used as a destination register until after it has been sourced by an instruction with a different destination register." | After each SEND, inserts a read of the written registers before they can be overwritten. | 965 | `mesa:.../elk/elk_fs.cpp:3166-3222`; PRM-G45 V4 (p.517) | confirmed |
| C3 | "[DevBW, DevCL] Erratum: The subfields in mask stack register are reset to zero during graphics reset, however, they are not initialized at thread dispatch." | At the start of each FS kernel, zeroes the mask-stack depth and mask-stack registers. | 965 | `mesa:.../elk/elk_fs_generator.cpp:267-298`; PRM-G45 V4 (p.320, 323) | confirmed |
| C4 | `CMP null<d> src0<f> src1<f>`: "Original gfx4 does type conversion to the destination type before comparison, producing garbage results for floating point comparisons." | Retypes the (null) destination of CMP/CMPN to the type of src0. Done unconditionally (harmless elsewhere, helps compaction). | 965 | `mesa:.../elk/elk_fs_builder.h:684-727`, `elk_vec4_builder.h:439,464`, `elk_vec4_visitor.cpp:216-227` | confirmed |
| C5 | Sampler message return format | On 965 the message descriptor carries a return-format field (float32 / uint32 / sint32) that must match the surface; "G45+ determine the data type to return based on the Surface Format". | 965 | `mesa:.../elk/elk_inst.h:517`, `elk_eu.h:433`; list mesa-dev 2011-November/014301 (K. Graunke), 014531 (E. Anholt: "On original gen4, the surface format didn't determine the return data type from sampling like it does on g45 and later") | confirmed |
| C6 | Instruction compaction | Disabled on 965 (`ver == 4 && platform != G4X` returns early); G4X compaction uses its own tables and jump counts scaled by 2 (`shift = platform == G4X ? 1 : 0`). Comment: "The GM45 instruction compaction tables do not contain mapped meanings so it's not clear whether it has the restriction ... (FINISHME: decode the GM45 tables and check.)" | G4X has compaction, 965 does not | `mesa:.../elk/elk_eu_compact.c:8,1028-1030,1482,1562` | confirmed; immediate-operand restriction on GM45: UNVERIFIED (open FINISHME in Mesa) |
| C7 | Unary extended math (RCP, RSQ, SQRT, EXP, LOG, SIN, COS) in SIMD16 | Limited to SIMD8 on 965 (and Gen6); allowed at 16 on G4X/ILK. Binary math (POW, INT DIV/REM) is always SIMD8 before Gen6. Math is a SEND to the extended-math shared function on Gen4/5. | 965 for unary; 4-5 for binary | `mesa:.../elk/elk_fs.cpp:4548-4556`, `elk_fs_generator.cpp:1845-1867` | confirmed |
| C8 | Compressed (SIMD16) instructions | "Operand Alignment Rule: ... a source/destination operand in general should be aligned to even 256-bit physical register"; register classes for SIMD16 only contain even registers; payload registers handled separately. Align16 instructions cannot be compressed (SIMD8 only for vec4-style ops). | 4-5 | `mesa:.../elk/elk_fs_reg_allocate.cpp:116-128`, `elk_fs.cpp:4280-4290, 4614-4627`; quoted from "G45 PRM, Volume 4 Page 361" | confirmed |
| C9 | SEL with conditional modifier (min/max) | On Gen4/5 `sel.l`/`sel.ge` are emitted as a separate CMPN + SEL and therefore clobber the flag register; passes treat them as flag writers. | 4-5 | `mesa:.../elk/elk_fs.cpp:971-977`, `elk_fs_cmod_propagation.cpp:498`, `elk_fs_saturate_propagation.cpp:60` | confirmed |
| C10 | Extended-math SEND with saturate | "The saturate bit gets communicated as part of the message descriptor, and setting it in the instruction somehow trashes the results." (fixed piglit fog tests, fdo #48628). Current elk passes precision/saturate through the descriptor only. | both (reported for gen4 math sends) | list mesa-dev 2012-August/025225 (E. Anholt, K. Graunke) | confirmed as a developer statement; mechanism UNVERIFIED |
| C11 | Texturing dispatch widths | No SIMD8 variants of several sampler messages before ILK: TXF/TXS ("RESINFO and LD-with-LOD") forced to SIMD16; TXL/TXB are SIMD16 without shadow and SIMD8 with shadow; varying pull-constant loads expand to SIMD16. Shadow compare and dispatch width are inferred by hardware from message length ("G45 and older determines shadow compare and dispatch width from message length"). Register allocator keeps 8 contiguous registers "for workaround simd16 texturing". Sampler messages always carry a header on Gen4. | both | `mesa:.../elk/elk_fs.cpp:4589-4595, 4670-4688`, `elk_fs_generator.cpp:985-1000`, `elk_fs_reg_allocate.cpp:94-96`, `elk_vec4_nir.cpp:1922-1930` | confirmed |
| C12 | `textureSize` on array-less surfaces | "Gfx4-6 return 0 instead of 1 for single layer surfaces": depth component clamped to >= 1. RESINFO return type forced to UINT32. | 4-6 | `mesa:.../elk/elk_fs_nir.cpp:6585-6590`, `elk_vec4_nir.cpp:2071`, `elk_fs_generator.cpp:910-919` | confirmed |
| C13 | SIN/COS range | "Prior to Kaby Lake, the SIN and COS instructions ... can produce values slightly outside of the [-1.0, 1.0] range" (COS up to 1.000027 for inputs in (0.08296, 0.09888)); optional multiply by 0.99997 (`INTEL_PRECISE_TRIG`), and an optional input-range reduction (`limit_trig_input_range`, enabled for glmark2). The comment is written about the SIN/COS instructions of later generations; applicability to the Gen4 extended-math shared function is UNVERIFIED. | all (as coded) | `mesa:.../elk/elk_nir_trig_workarounds.py:4-13`, `elk_nir.c:988-993`, `mesa:.../crocus/00-crocus-defaults.conf` | confirmed in source; Gen4 relevance UNVERIFIED |
| C14 | Push constants | At most 16 registers (128 float components) of push constants on Gen4/5; CURBE total limited by CS_URB_STATE (32 registers / 1024 floats is the documented maximum of the CURBE). | 4-5 | `mesa:.../elk/elk_fs.cpp:1941-1947`; `mesa:.../crocus/crocus_state.c:866`; `amber:brw_curbe.c:98` | confirmed |
| C15 | SEND compression | "Instruction compression is not allowed for this instruction (that is, send). The hardware behavior is undefined if this instruction is set as compressed. However, compress control can be set to 'SecHalf' to affect the EMask generation." | all | `mesa:.../elk/elk_eu_emit.c:2268-2280` (quotes 965 PRM vol 4 s.14.2.41) | confirmed |
| C16 | Accumulator as source of certain ops | "Source operands cannot be an accumulator register" (965 PRM V4 s.14.2.28), enforced by the validator through Gen7. PRM also lists "[DevBW, DevCL] Errata: If ExecSize is 16, the implicit accumulator is forced to ..." and an acc1 back-to-back erratum. | all / 965 for the errata | `mesa:.../elk/elk_eu_validate.c:1908-1918`; PRM-G45 V4 (p.312, 361) | confirmed present; erratum text not transcribed in full |
| C17 | Flow control | Gen4/5 use IP-relative jump counts and a mask stack (`gfx4_jump_count`/`pop_count`); in single-program-flow mode IF/ELSE/ENDIF are converted to conditional ADDs on IP ("we only do this trick on Gfx4 and Gfx5"); WHILE/BREAK must name the IP register as dst and src0. | 4-5 | `mesa:.../elk/elk_eu_emit.c:1291-1321, 1428-1436, 1554-1561` | confirmed |
| C18 | Features absent on 965 but present on G4X | PLN and MOVI opcodes (GFX45+), NENOP (G45 only), `mask_control_ex` bit, compr4 MRF addressing (`verx10 > 40 && < 60`), byte-typed destination restriction check from 4.5. | G4X+ | `mesa:.../elk/elk_eu.c:616,702,706`, `elk_fs.cpp:3335`, `elk_inst.h:164`, `elk_eu_validate.c:805`, `mesa:src/intel/dev/intel_device_info.c:143` (`has_pln`) | confirmed |

## 5. Sampler, data port, surfaces, formats

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| D1 | Rendering to a miplevel/layer whose position inside the miptree is not tile-aligned | "Original gfx4 hardware couldn't draw to a non-tile-aligned destination": the slice is copied to a temporary single-level surface, rendered, and copied back. G4X has Tile X/Y Offset fields in SURFACE_STATE (`has_surface_tile_offset`). | 965 | `mesa:.../crocus/crocus_state.c:2914-2917`; `amber:brw_wm_surface_state.c:931-943`, `brw_mipmap_tree.c:847-856`, `brw_fbo.c:912` | confirmed |
| D2 | 1D texture sampling | "There's a bug in 1D texture sampling - it actually pays attention to the wrap_t value, though it should not": wrap_t forced to REPEAT for 1D textures. | all crocus generations (no gate) | `mesa:.../crocus/crocus_state.c:2633-2639` | confirmed in source; generation scope of the hardware bug UNVERIFIED |
| D3 | `ld` (texel fetch) and `sample_c` message restrictions, PRM "[Pre-DevIL] Errata" (therefore apply to GM45) | (a) "For the SIMD8 or SIMD4x2 forms of this message, the 'v' parameter must be set to zero for non-array SURFTYPE_1D, and 'r' must be set to zero for all SURFTYPE_1D and array SURFTYPE_2D surfaces." (b) sample_c: "When either the reference value or the source value from the texture map is NaN the compare value will be incorrectly replaced with 1.0 rather than 0.0 for Shadow Function of GEQUAL, GREATER, LEQUAL, or LESS." (c) untagged: "Surface formats with 8 bits per channel and no alpha channel will return zero in the alpha channel" for `ld`. | G4X and 965 (Pre-DevIL) | PRM-G45 V4, sampler message types (p.162, p.164) | confirmed in PRM. No matching special-case found in elk by grep: UNVERIFIED whether Mesa compensates |
| D4 | Depth/stencil buffer bound at a non-zero miplevel/layer | Gen4-5 program the depth buffer via intra-tile offsets; the low 3 bits of the X/Y offsets must be zero, otherwise the slice is rebased to a temporary ("HW workaround: blitting depth level %d to a temporary to fix alignment"). 965 has no intra-tile offsets at all ("We didn't even have intra-tile offsets before g45") and always rebases when the offset is non-zero. 3DSTATE_DEPTH_BUFFER is 6 dwords on G4X/ILK, 5 on 965. | both, stricter on 965 | `amber:brw_misc_state.c:150-170, 198-255, 290, 310`; blorp: "On Gfx4, we can't always render to depth due to issues with depth buffers and mip-mapping" `mesa:src/intel/blorp/blorp_blit.c:2199-2209` | confirmed in amber. The "3 LSBs" rule is quoted from the Sandy Bridge PRM and applied to Gen4-5 by the code. crocus equivalent not located: UNVERIFIED there |
| D5 | Stencil | No separate stencil before Gen6: packed depth-stencil only. `BRW_DEPTHFORMAT_D24_UNORM_X8_UINT` is not usable: "X8 depth formats weren't supported until Ironlake (Gen 5). Fixes GPU hangs". | both | `mesa:.../crocus/crocus_resource.c:206,328`; `amber:brw_mipmap_tree.c:1334`; list mesa-dev 2011-December/016270 (K. Graunke) | confirmed |
| D6 | Depth surface tiling | Y-tiled only (see B8). | both | `mesa:src/intel/isl/isl_gfx4.c:49-65` | confirmed |
| D7 | 128 bits-per-element render targets | "NOTE: 128BPE Format Color buffer (render target) MUST be either TileX or Linear" (required through Sandy Bridge): Y tiling removed for bpb >= 128. | 4-6 | `mesa:src/intel/isl/isl_gfx4.c:73-82` (quotes g35 PRM Vol 1 s.11.5.5) | confirmed |
| D8 | Cube maps | Stored like 3D surfaces with depth 6 and no depth minification (`ISL_DIM_LAYOUT_GFX4_3D`) on all Gen4 incl. G4X. "The MinLOD and MinimumArrayElement don't work properly for cube maps. Convert them to a single slice on gfx4." Render-target and sampler views of a cube face are rebuilt as single-image 2D surfaces. | both | `mesa:src/intel/isl/isl.c:1865-1873`; `mesa:src/intel/blorp/blorp_blit.c:2261-2270`, `blorp_clear.c:940`; `mesa:.../crocus/crocus_state.c:5018, 5103`; list mesa-dev 2011-December/016197 | confirmed |
| D9 | Filtering of float / depth formats | crocus advertises linear filtering for R32G32B32A32_FLOAT, R32_FLOAT, R24_UNORM_X8_TYPELESS and R32_FLOAT_X8X24_TYPELESS on Gen4 although the ISL format table says the hardware cannot filter them ("I said them, but I lied them"). | both | `mesa:.../crocus/crocus_formats.c:530-535` | confirmed in source: this is a GL-conformance shortcut, not hardware capability. A Vulkan driver must not copy it. |
| D10 | Blitter | "gen4/5 can't handle Y tiled blits" in the BLT path; an `MI_FLUSH` is emitted around BLT use. | 4-5 | `mesa:.../crocus/crocus_blt.c:229,250-252` | confirmed |
| D11 | Non-normalized texture coordinates | "Gfx4-5 don't support non-normalized texture coordinates" (blorp forces normalized coordinates through Gen6). | 4-6 | `mesa:src/intel/blorp/blorp_blit.c:2418-2422` | confirmed |
| D12 | Reading the same surface with two formats | `WaSamplerCacheFlushBetweenRedescribedSurfaceReads`: CS-stall flush plus texture cache invalidate when a view format differs from the surface format in blits. Applied on every crocus generation; origin is a later-generation WA name. | all (as coded) | `mesa:.../crocus/crocus_blit.c:317-342` | confirmed in source; Gen4 necessity UNVERIFIED |
| D13 | Data port surface bounds | PRM-965/G45 V4 data-port errata are tagged DevBW only: "[DevBW-A,B] Erratum BWT006: Issuing a stateless access is UNDEFINED unless ...", "Using a binding table index of 255 is UNDEFINED", "[DevBW-A] Erratum BWT001: Surfaces being read with this message by the ...", "[DevBW], [DevCL] Errata: Execution mask bits outside of ...". No DevCTG data-port erratum is printed. The out-of-bounds contradiction for DWord Scattered Read/Write (V4 s.5.10.5) is not resolved by any erratum found. | 965 | PRM-G45 V4 (p.176-193) | confirmed present; contradiction remains open |
| D14 | Constant-buffer surface size | Anecdote: an off-by-one made the "depth" field all 1s; "The hardware interpreted this as an extremely large surface, so overflow checking was effectively disabled." Shows that SURFTYPE_BUFFER bounds checking is driven purely by the Width/Height/Depth fields. | 4-6 | list mesa-dev 2012-January/017369 (P. Berry) | developer statement |
| D15 | Index buffer end address | "[DevBW, DevCL] Errata: In order to enable bounds checking, this field must be programmed to point to the last byte of a 64B cacheline (Bits[5:0] == 111111b), otherwise an UNDEFINED index value may be returned for accesses past the end address." | 965 | PRM-G45 V2 3DSTATE_INDEX_BUFFER (p.85) | confirmed in PRM |
| D16 | Sampler/BLT source alignment | SNA upload alignment comment: "Worst case seems to be 965gm where we cannot write within a cacheline that is being simultaneously being read by the GPU, or within the sampler prefetch. In general, the chipsets seem to have a requirement that sampler offsets be aligned to a cacheline (64 bytes)." Untiled surfaces must also be padded to 2 rows because "the data port accesses 2x2 blocks even if the bottom row isn't to be rendered". | 965gm worst case; padding all | `sna:kgem.c:112-121`; `amber:brw_bufmgr.c:735-741` | developer observation in source; no Intel document: UNVERIFIED as hardware rule |

## 6. Kernel i915 (render/GT/GEM side)

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| E1 | Engine init | `WaDisableRenderCachePipelinedFlush:g4x,ilk`: sets `CM0_PIPELINED_RENDER_FLUSH_DISABLE` in CACHE_MODE_0. | 4.5-5 | `i915:gt/intel_workarounds.c:1027-1033` | confirmed |
| E2 | Engine init | `WaTimedSingleVertexDispatch:cl,bw,ctg,elk,ilk,snb`: sets `VS_TIMER_DISPATCH` in MI_MODE ("bit doesn't stick on Broadwater"). | 4-6 | `i915:gt/intel_workarounds.c:2762-2767` | confirmed |
| E3 | Context image load | Sets `ECO_CONSTANT_BUFFER_SR_DISABLE` in ECOSKPD: "Disable CONSTANT_BUFFER before it is loaded from the context image. For as it is loaded, it is executed and the stored address may no longer be valid, leading to a GPU hang. This imposes the requirement that userspace reload their CONSTANT_BUFFER on every batch". | both | `i915:gt/intel_workarounds.c:2769-2784` | confirmed. Direct requirement on the userspace driver. |
| E4 | `EMIT_INVALIDATE` flush on the render ring | `MI_FLUSH \| MI_EXE_FLUSH` (plus `MI_INVALIDATE_ISP` on G4X/ILK), then a PIPE_CONTROL qword write to scratch, 12 x `MI_FLUSH`, another PIPE_CONTROL write, then the flush: "A random delay to let the CS invalidate take effect? Without this delay, the GPU relocation path fails as the CS does not see the updated contents." Also documents cache semantics: on 965 the sampler cache is always flushed by MI_FLUSH; the vertex cache is invalidated by every MI_FLUSH; the instruction cache only with MI_EXE_FLUSH. | 4-5 | `i915:gt/gen2_engine_cs.c:42-125` | confirmed |
| E5 | GPU reset | G4X: `WaVcpClkGateDisableForMediaReset:ctg,elk` (set VCP_UNIT_CLOCK_GATE_DISABLE in VDECCLK_GATE_D), then reset media and render domains separately through GDRST ("we can't reset both at the same time without also resetting the display unit"). 965: single reset that clobbers display (`gpu_reset_clobbers_display = true` for i965g/i965gm, false for g45/gm45). Engines are stopped first: `WaMediaResetMainRingCleanup:ctg,elk (presumably)`, `WaClearRingBufHeadRegAtInit:ctg,elk`. | G4X vs 965 | `i915:gt/intel_reset.c:158-226`, `gt/intel_ring_submission.c:312-325`, `i915_pci.c:199-240`; list intel-gfx 2012-April/017003, 2012-May/017120 (D. Vetter: gm45 reset "fairly reliable - it only died after well over 100 reset cycles") | confirmed |
| E6 | Ring init | "G45 appears quite sensitive to ring initialization register writes, sometimes leaving the HEAD register with the START register contents" (K. Packard, 2008). | G4X | list intel-gfx 2008-October/000365; v6.8 `i915:gt/intel_ring_submission.c:232-245` (xcs_resume writes HEAD and TAIL explicitly, then waits for RING_VALID) | 2008 statement confirmed as patch text; link to the v6.8 sequence is an inference: UNVERIFIED |
| E7 | Interrupt setup | MSI not enabled before Gen5: "According to chipset errata, on the 965GM, MSI interrupts may be lost or delayed, and was defeatured. MSI interrupts seem to get lost on g4x as well, and interrupt delivery seems to stay properly dead afterwards." | both | `i915:i915_driver.c:516-538`; SU 316274 erratum 5; list intel-gfx 2008-October/000400 | confirmed |
| E8 | DMA mask / page allocation | 965G/GM limited to 32-bit physical addresses for GPU pages ("The 965G (Broadwater) and 965GM (Crestline) chipsets had many errata in handling pages allocation above 4GiB"); G4X uses the 36-bit mask. Matches PRM erratum BWT007 (state/instructions/surface state "must be contained within 32-bit physical address space", tagged DevBW-A,B). Hardware status page must be a physical address on 965 (`hws_needs_physical`), not on G4X. | 965 | `i915:i915_driver.c:398-406`, `i915_pci.c:213-226`; list intel-gfx 2011-April/010160 (C. Wilson); PRM-G45 V1a (p.51) | confirmed |
| E9 | VT-d | Kernel quirk disables DMAR for G4X integrated graphics: "DMAR support on g4x/gm45 integrated gpus seems to be totally busted." Consistent with SU 320123 errata 2, 3, 7, 10, 12. | G4X | list intel-gfx 2013-January/023733 (D. Vetter) | confirmed as patch text; presence of the quirk in v6.8 `drivers/iommu/intel` not re-read: UNVERIFIED |
| E10 | Tiling / swizzling | Fence regions on Gen4+ only need page-multiple sizes (no power-of-two fences); 16 fence registers; stride 0 rejected. "L-shaped memory aka modified enhanced addressing" on Gen4 gives `I915_BIT_6_SWIZZLE_UNKNOWN`, in which case userspace must not CPU-detile ("some gfx4 have an L-shaped swizzle mode, where parts of the memory aren't swizzled at all. Userspace just can't handle that"). | both | `i915:gt/intel_ggtt_fencing.c:634-709, 855-858`, `gem/i915_gem_tiling.c:67-70`; `amber:brw_pixel_read.c:139-147`; `sna:kgem.c:1699` | confirmed |
| E11 | Stolen memory | G4X reads `CTG_STOLEN_RESERVED` (GM45) / `ELK_STOLEN_RESERVED` (G45) to find the reserved top of stolen memory; 965 instead trims stolen memory by the GTT location read from PGTBL_CTL. Early G45 BIOSes left the last stolen PTE invalid ("When the graphics hardware tried to access that page, it would get a segfault and lock up until it was reset"). | G4X vs 965 | `i915:gem/i915_gem_stolen.c:100-112, 203-226`; list intel-gfx 2008-October/000354 (K. Packard) | confirmed |
| E12 | Error interrupt | "Toggle all EMR bits to make sure we get an edge in the ISR master error bit ... Otherwise the edge triggered IIR on i965/g4x wouldn't notice that an interrupt is still pending." | both | `i915:i915_irq.c:922-934` | confirmed |
| E13 | Clock gating init | GM45/G45: RENCLK_GATE_D1 = 0, RENCLK_GATE_D2 = VF/GS/CL unit clock-gate disable, DSPCLK: VRH/OVR/OVC unit disable plus DSSUNIT on GM45; trickle feed disabled on all planes. 965GM: `I965_RCC_CLOCK_GATE_DISABLE`, trickle feed disabled via MI_ARB_STATE ("The programming notes for Broadwater and Crestline mandate that the trickle feed disable bit is asserted. See section 1.16.2 MI_ARB_STATE."). 965G: RCZ, RCC, RCPB, ISC, FBC clock gates disabled. | per platform | `i915:intel_clock_gating.c:140-150, 648-692`; list intel-gfx 2013-June/028412 | confirmed |
| E14 | Batch start | `MI_BATCH_BUFFER_START \| MI_BATCH_GTT \| MI_BATCH_NON_SECURE_I965`; single render ring on 965, RCS + VCS (BSD) on G4X. BSD user interrupt on G4X is `I915_BSD_USER_INTERRUPT` (differs from ILK). | both | `i915:gt/gen2_engine_cs.c:270-290`, `i915_pci.c:228-241`, `gt/intel_ring_submission.c:1204-1210`; list intel-gfx 2011-April/010420 | confirmed |
| E15 | Coherency | `has_snoop = false` on 965G/GM, true on G4X; SNA refuses set-caching/userptr on gen 4.0 only: "Incoherent blt and sampler hangs the GPU". | 965 | `i915:i915_pci.c:213-226`; `sna:kgem.c:1346-1348, 1367-1369` | confirmed in source |
| E16 | RC6 | "disable rc6 on Cantiga and Crestline ... The Ironlake code won't work on these old chips, so disable it to avoid hanging older systems." | 965GM, GM45 | list intel-gfx 2010-December/008944 (J. Barnes) | confirmed as patch text |

Display-side workarounds (FBC `WaFbcOnly1to1Ratio:ctg`, G4X watermarks, PLL limits, HDMI/DP hotplug
quirks, "Cantiga+ cannot handle a hsync front porch of 0", 128K alignment for untiled scanout on the
original 965) are the kernel's concern and are not catalogued row by row; see
`i915:display/intel_fbc.c:745,949`, `display/i9xx_plane.c:245-262,379` and the intel-gfx subjects
listed in the hunt report.

## 7. The SNA "flush every rectangle" workaround (GM45 and 965)

| ID | Trigger | What the code does | Platforms | Source | Status |
|---|---|---|---|---|---|
| F1 | SNA composite on Gen4/4.5: many RECTLIST primitives in flight, multi-threaded SF/WM kernels. Symptom: single corrupt glyphs / missing subspans. | Compile-time constants `FORCE_FLUSH 1`, `ALWAYS_FLUSH 1`, `MAX_FLUSH_VERTICES 1`: after every rectangle the vertex buffer is flushed and `MI_FLUSH \| MI_INHIBIT_RENDER_CACHE_FLUSH` is emitted; a full `MI_FLUSH` precedes every state emission; threaded box emission is compiled out. Header comment: "gen4 has a serious issue with its shaders that we need to flush after every rectangle... So until that is resolved, prefer the BLT engine." | both (the file drives gen 4.0 and 4.5; reports on GM45 and GM965) | `sna:gen4_render.c:49-68, 620-651, 738-759, 1129-1137` | confirmed in source |
| F2 | Explanation given by the SNA author | C. Wilson, fdo #55500 comment 136 (2013-12-13): "The issue that the VUE (which is a memory slot used by the GPU for a vertex entry) are reused by a second thread before the first thread is complete, causing the first thread to generate invalid texture coordinates and corrupt rendering. That is a hardware read-write hazard bug (or at least I have not found any controls in the EU state to prevent it)." Earlier (2013-07): "it is clearly that the hardware is not tracking lifetimes of its URB correctly"; commit 368c909b "Restore the flush-every-vertex w/a ... 16 is a magic number limiting the maximum number of inflight rectangles"; "It's a workaround. I still live in hope that after all these years we missed some configuration detail required for gen4." Comment 124 (2013-11): errors "only happen with rendering to the uncached frontbuffer ... and do not respond to adding extra MI_FLUSH". | GM45 confirmed by the author ("it does fail on my gm45 as well") | fdo #55500 (saved as `reference/_wayback/E-errata-workarounds/fdo-bug-55500_sna-gen4-flush-wa.html`), status RESOLVED MOVED, 8 duplicates | Developer diagnosis, never confirmed by an Intel hardware document: **UNVERIFIED as root cause**. The statements contradict each other over time (URB lifetime vs. frontbuffer coherency). |
| F3 | Thread-count experiment in the same bug | A tester patch reduced `GEN4_MAX_SF_THREADS 24 -> 8`, `GEN4_MAX_WM_THREADS 32 -> 16`, `G4X_MAX_WM_THREADS 50 -> 16` together with `FORCE_FLUSH 0`; shipped code kept 24/32/50 with the flush. | both | fdo #55500 (patch excerpt in comments) | outcome of that experiment not established from the bug text: UNVERIFIED |

Mesa (i965, crocus) never adopted this workaround. Differences that may explain it: Mesa uses its
own SF/clip kernels, does not use RECTLIST for general rendering, and sets VS/SF/WM URB entry counts
through its URB layout code (rows A10, A1).

## 8. Errata printed inline in the public PRMs

Counts of lines containing "errat" in the text extraction: PRM-965 V1 12, V2 72, V4 41; PRM-G45 V1a
12, V2 75, V4 46 (V1b: 2 table headers only). Almost all are tagged `[DevBW]`, `[DevBW-A,B]`,
`[DevCL]` or `[DevCL-A]`, i.e. they describe the original 965 and do not apply to GM45. Named errata
found: BWT001, BWT004, BWT005, BWT006, BWT007, BWT008, BWT010, BWT012, BWT013, BWT014, BWT015.

Entries that reach GM45 (tag DevCTG, DevCTG-A, Pre-DevCTG-B, Pre-DevIL, or untagged):

| ID | Text (abridged quote) | Tag | Where |
|---|---|---|---|
| P1 | URB_FENCE "must not cross a 64-byte cacheline boundary" ("To workaround a silicon issue") | untagged | PRM-G45 V1a s.3.4.1 (p.32); PRM-965 V1 URB_FENCE note 5 (p.40) |
| P2 | Tristrip clipping erratum (wrong TRISTRIP/TRISTRIP_REV after trivial-reject -> trivial-accept transition) | [Pre-DevBW-E1], [DevCL], [DevCTG-A] | PRM-G45 V2 s.6.2.4 (p.156) |
| P3 | Transposed URB Read: "CURBE data into the pixel shader is also transposed on dispatch" | [DevCTG-A] | PRM-G45 V2 WM_STATE (p.249) |
| P4 | Dual source message cannot be used with Antialias Alpha Present to Render Target, or with Alpha Test Enable | [Pre-DevCTG-B] | PRM-G45 V4 render target write (p.200) |
| P5 | Dual source message cannot be used if Render Target Rotation is not RTROTATE_0DEG | [DevCTG+] | PRM-G45 V4 (p.200) |
| P6 | sample_c NaN compare returns 1.0 instead of 0.0 for GEQUAL/GREATER/LEQUAL/LESS | [Pre-DevIL] | PRM-G45 V4 (p.162) |
| P7 | ld: 'v' must be zero for non-array 1D, 'r' must be zero for 1D and array 2D (SIMD8/SIMD4x2 forms) | [Pre-DevIL] | PRM-G45 V4 (p.164) |
| P8 | ld: 8-bit-per-channel formats without alpha return zero alpha | untagged | PRM-G45 V4 (p.164) |
| P9 | 3D -> media switch: "Step 1.5: SF_STATE + URB_FENCE Errata" | untagged | PRM-G45 V2 (p.332) |
| P10 | AVC weight-offset: "[Errata - DevCTG/DevEL] Driver needs to look ahead all slices for the frame and check if any weight value is 128 ..." | DevCTG/DevEL | PRM-G45 V2 s.10.7.3.2.2 (p.410); media decode only |
| P11 | "Sync Flush cannot be used while a media scoreboard kernel is running" | untagged | PRM-965 V1 (p.253); also present in PRM-G45 V1a |

Stepping note: SU 320123-013 lists the production GM45 as stepping B3 (SRID 07h at PCI 0/0/0 offset
08h). Whether "DevCTG-A" in the PRM corresponds to pre-production A-stepping silicon only is an
inference: **UNVERIFIED**. The revision ID of the actual X200s should be read (`lspci -nn -s 00:00.0`
and `00:02.0`) before relying on P2/P3/P4 being fixed.

No PRM "errata sheet", "documentation changes" page or later revision carrying additional DevCTG
errata was found in this territory (see the hunt report).

## 9. Chipset specification updates: graphics-relevant errata

Documents read in full (files under `reference/_wayback/E-errata-workarounds/` unless noted):

| Document | Revisions read | Errata count |
|---|---|---|
| Mobile Intel 4 Series Express Chipset Family (G)MCH Specification Update, 320123 | -005 (Jan 2009), -007 (Apr 2009), -013 (Feb 2010, `reference/intel-chipset/`) | 6 / 8 / 13 |
| Intel 4 Series Chipset Family Specification Update (desktop Q45/Q43/B43/G45/G43/G41/P45/P43), 319971 | -005 (Jan 2009), -014 (Jul 2010) | 3 / 11 |
| Mobile Intel 965 Express Chipset Family (G)MCH Specification Update, 316274 | -007 (Dec 2007), -008 (Mar 2008), -009 (May 2012) | 7 / 8 / 8 |
| Intel 965 Express Chipset Family Specification Update (Q965/Q963/G965/P965), 313054 | -001 (Jun 2006, P965 only), -003 (Sep 2006) | 2 / 6 |
| Intel G35 Express Chipset Specification Update, 317608 | -001 (Aug 2007) | 4 |

### 9.1 320123 (GM45/GS45/GL40/GS40/PM45) - all 13 errata of rev -013, all "No Fix"

Steppings: B3 (SRID 07h) for GM45/PM45/GS45/GL40/GS40; A1 "conversion" stepping (SRID 09h) for GL40.

| # | Title | Touches IGD? | Added in rev | Note |
|---|---|---|---|---|
| 1 | Miscorrelation Test Escape (VCCmin violation "during 3D intensive stress testing at extreme conditions"; may hang) | yes (3D load) | <= -005 | Workaround "includes a graphics driver (version 15.9.4 or later [Vista], 14.34.2 or later [XP]) and BIOS Update". What the Windows driver changed is not stated: UNVERIFIED |
| 2 | VTd Function Level Reset (FLR) on Integrated Graphics System Hang ("during iGFX decode of AVC or VC-1 bit streams") | yes (VT-d + media decode) | <= -005 | VMM workaround |
| 3 | VTd System Hang on RS2 Exit ("graphics IOTLB invalidation requests") | yes (VT-d + render standby) | <= -005 | VMM workaround |
| 4 | Integrated Audio Codec's SSID resets after warm reset | no (HDMI audio installer) | -003 | |
| 5 | GL40 audio corruption, 64-bit OS with 4 GB | no | -004 | |
| 6 | System hang on C4 exit | no | -005 | BIOS workaround |
| 7 | DMA errors: VT-d RWBF capability bit reports 0, must be treated as 1 | indirectly (VT-d) | -007 | |
| 8 | GL40 A1 conversion step hang on Windows idle | no | -007 | |
| 9 | Self-Refresh Exit VIX spec violation (DDR3) | partly | -009 | MRC 2.9 plus graphics driver 15.13.3.1787 (Vista) / 14.38.6.5082 (XP) "must also be updated" for IGD systems |
| 10 | Flex Memory + VT-d compatibility: "visual corruption" with IGD under Vista/Win7 in asymmetric dual-channel configurations | yes | -009 | Use symmetric or single-channel memory, or disable VT-d |
| 11 | Integrated Graphics Overlay Display Corruption: "may not be able to supply pixels to overlay on pipe A after overlay was previously enabled and then disabled on pipe B" | yes (overlay) | -010 | Driver update; XP not affected |
| 12 | VBIOS Parallel Initialization Issue: GTT update "through I/O space" in the same FSB clock as an Implicit Write Back may corrupt the snoop write-back address (GM45/GS45, VM with IGD assigned) | yes (GTT via I/O space) | -012 | VMM must convert I/O-space GTT access to MMIO |
| 13 | Audio popping with IGD and Flex Memory | indirectly | -013 | |

Differences between revisions: errata are only ever appended; none was removed or reworded between
-005, -007 and -013 (titles compared). -005 and -007 have "no documentation changes"; -013 adds
documentation change 1 (GS45 low-power GFX core voltage / TDP table: max GFX core frequency 533 MHz
for GM45, 320 MHz for GS45 low-power, 400 MHz for GL40/GS40). Revisions -001..-004, -006 and
-008..-012 were not found archived.

No erratum in any revision concerns the render engine, 3D pipeline, EUs, sampler, GTT faults in
normal (non-VT-d) operation, or stolen memory.

### 9.2 319971 (desktop 4 Series) rev -014 - graphics-relevant entries

| # | Title | Note |
|---|---|---|
| 5 | AUX CH low differential pk-pk voltage swing on digital port C | DisplayPort detection |
| 6 | Temporary display corruption during mode change in 1-lane and 2-lane DisplayPort configurations (wrong number of VB-IDs during idle pattern) | BIOS + graphics driver mitigation |
| 7 | Self-Refresh Exit VIX spec violation | same as mobile #9 |
| 8 | Integrated Graphics Overlay Display Corruption | same as mobile #11 |
| 9 | C3/C4 Shutdown Issue: "may exhibit display corruption or system hang while exiting C3 or C4 state" | BIOS workaround |

Rev -005 (Jan 2009) contains errata 1-3 only. The SKU matrix in this document states for the
integrated graphics of all six GMCH SKUs: "5th Generation Core", "DirectX 10", "OpenGL 2.0"; full
hardware decode of MPEG2/VC1/AVC on G45 only.

### 9.3 316274 (GM965/GL960/GME965, Crestline) rev -009 - graphics-relevant entries

| # | Title | Note |
|---|---|---|
| 2 | Rare visual defect with Intel S2DDT (Smart 2D Display Technology) | single-frame distortion, synthetic test only |
| 4 | Visual corruption with integrated graphics and Flex Memory under the Vista paging model ("when running 3D applications") | "Use latest Intel Graphics Driver (Revision 15.4.3 or later)" |
| 5 | **MSI De-Feature (Device 2 only)**: "interrupt may be delayed or missed ... with Message Signaled Interrupt enabled"; "Disable MSI for Device 2" | origin of row E7 |
| 6 | Display Brightness Erratum: "Writes to an integrated graphics display register are not always detected by the (G)MCH" | driver workaround 15.6 / 14.31 |

Documentation change 3 in the same document gives render clock options at 1.05 V: 267 / 333 / 444 MHz
(GM965). Rev -009 (May 2012) differs from -008 only by "Updated parts information to include FLI
Consolidation to 65 nm".

### 9.4 313054 (desktop 965) rev -003 and 317608 (G35) rev -001

| Doc | # | Title | Note |
|---|---|---|---|
| 313054 | 3 | SRID for (G)MCH-C2 is the same as C1 | "Download latest Graphics Driver (14.21.4598 and above) for proper overlay operation with (G)MCH-C2"; stepping bit at B/F/D 0/0/0 offset E4h bit 3 |
| 313054 / 317608 | 5 / 2 | VGA Engine Hangs with Upper-left Centering Mode | legacy VGA only |
| 317608 | 4 | Visual corruption with integrated graphics and Flex Memory (Vista) | driver 15.4.3 or newer |
| 313054 | doc changes 1-4 | Graphics core frequency 667 MHz, 1.33 Gp/s pixel rate; "support for only DX9.0c" | corrections to the 965 datasheet 313053 |

313054 erratum 6 refers to the "Broadwater Chipset BIOS Specification and Updates", a non-public
document.

## 10. Developer statements from archived lists and bug trackers

Statements by driver authors that add to or qualify the PRM (all fetched and read; URL form
`https://lists.freedesktop.org/archives/<list>/<month>/<id>.html`):

| Topic | Statement | Who / where |
|---|---|---|
| Sampler return type (965) | "G45+ determine the data type to return based on the Surface Format, but the original Gen4 hardware needs a bit more hand-holding." | K. Graunke, mesa-dev 2011-November/014301 |
| Integer textures (965) | "On original gen4, the surface format didn't determine the return data type from sampling like it does on g45 and later." | E. Anholt, quoted in mesa-dev 2011-November/014531 |
| X8 depth formats | "X8 depth formats weren't supported until Ironlake (Gen 5). Fixes GPU hangs" | K. Graunke, mesa-dev 2011-December/016270 |
| Cube map layout | "Prior to Ironlake, cube maps were stored as 3D textures"; same message: "Piglit on Mesa master hangs GM45 a lot" (Dec 2011) | K. Graunke, mesa-dev 2011-December/016197 |
| Math SEND saturate | "setting it in the instruction somehow trashes the results" | E. Anholt, mesa-dev 2012-August/025225 |
| 1D TXD | "v is not optional" (dvdx and dvdy must be loaded for 1D TXD on Broadwater/Crestline) | K. Graunke, mesa-dev 2011-July/009940 |
| PIPE_CONTROL availability | "Since it's supported on 965 and G4x, enable it there as well." (kernel PIPE_CONTROL notify for seqno; the follow-up fixed crashes on "non-Ironlake 965 class chips" caused by reading the wrong status location) | J. Barnes, intel-gfx 2010-April/006553, 006593 |
| MSI | "Current Intel errata for the GM965 says that using MSI may cause interrupts to be delayed or lost. The only workaround offered is to not use it." | K. Packard, intel-gfx 2008-October/000400 |
| >4 GiB pages | "The 965G (Broadwater) and 965GM (Crestline) chipsets had many errata in handling pages allocation above 4GiB." | C. Wilson, intel-gfx 2011-April/010160 |
| Scanout alignment | "The original i965, including the revised G35 and Q35, requires an alignment of 128K for the display surface with linear memory ... For the later chipsets in the i965 family, only a 4k alignment is required." | C. Wilson, intel-gfx 2010-July/007243 |
| Media reset register | "Cspec is a bit confused and doesn't explicitly say that all the other bits in this register are 'reserved, mbz'" (shows an internal "Cspec" exists for GM45 beyond the PRM) | D. Vetter, intel-gfx 2013-July/029845 |
| VT-d on IGD | "DMAR support on g4x/gm45 integrated gpus seems to be totally busted." | D. Vetter, intel-gfx 2013-January/023733 |
| SNA VUE hazard | see section 7 | C. Wilson, fdo #55500 |

No thread was found in which an Intel engineer resolves the data-port DWord Scattered Read/Write
out-of-bounds contradiction (PRM-G45 V4 s.5.10.5), states `ld` behaviour on integer formats for G4X
beyond the rows above, or documents PIPE_CONTROL restrictions specific to G4X. The search was by
monthly subject index (intel-gfx 2008-02..2013-12, mesa-dev 2010-04..2013-12), so statements inside
threads with unrelated subjects were not seen.

## 11. Open items

- A1/P1: confirm on hardware that crocus runs without the URB_FENCE padding only by luck (or that
  the silicon issue does not affect B3 GM45). Until then implement the padding per the PRM note.
- P2-P5: read the GMCH revision ID of the X200s and decide whether DevCTG-A / Pre-DevCTG-B items
  apply.
- D3 (P6-P8): no code in elk was matched to these `ld` / `sample_c` errata; check elk's texel-fetch
  lowering for 1D and 2D-array surfaces before relying on it.
- Section 7: reproduce or rule out the VUE-reuse corruption with the driver's own SF/clip kernels at
  full thread counts.
- Mesa git history could not be searched (the local checkout is a depth-1 clone); commit messages of
  crocus Gen4 fixes may hold further hardware statements.
- Intel internal documents referred to by the sources and not public: "Windower B-Spec" section
  11.5.3.2, "BXML" PIPELINE_SELECT note, "Cspec" for GM45, "Broadwater Chipset BIOS Specification and
  Updates", the errata archive mentioned in every specification update ("errata removed from the
  specification update are archived and available upon request").

---

## Appendix A - provenance of the documents cited (Wayback hunt, territory E, 2026-11-22)

Files are under `reference/_wayback/E-errata-workarounds/` (git-ignored). All PDFs start with `%PDF`;
no SHA256 matches an entry of `docs/reference-manifest.md`. Fetch form:
`https://web.archive.org/web/<timestamp>id_/<original URL>`.

| File | Document (read from first pages) | Pages | Bytes | SHA256 | Timestamp, original URL |
|---|---|---|---|---|---|
| `320123-005_mobile-4-series-gmch-spec-update_jan2009.pdf` | 320123-005, January 2009 | 15 | 90,024 | `3bd7034bd1117d3b3d171ffdc2907fcca9352eea2b66c92a69c2ff5265e94feb` | 20090126170438, `http://www.intel.com:80/assets/PDF/specupdate/320123.pdf` |
| `320123-007_mobile-4-series-gmch-spec-update_apr2009.pdf` | 320123-007, April 2009 | 16 | 154,800 | `0f8aa1a9f2c62ddeb6e621fc9a63b8c46dea8cc857523a66f703c0971cbd676c` | 20090419060732, `http://www.intel.com:80/Assets/PDF/specupdate/320123.pdf` |
| `319971_4-series-desktop-spec-update_jan2009.pdf` | 319971-005, January 2009 | 16 | 97,262 | `1b58ddfdeea142b87eddc258a04e07eb3947f788ca2a106025ac63d0b059a358` | 20090419140152, `http://www.intel.com:80/Assets/PDF/specupdate/319971.pdf` |
| `319971_4-series-desktop-spec-update_jul2010.pdf` | 319971, revision -014 per its revision history, July 2010 | 19 | 116,110 | `39ac7010a346ba4d31b2ff585169682cdd8058117c72ae9eb5ca4c32b45e62fc` | 20101123022207, `http://www.intel.com:80/assets/pdf/specupdate/319971.pdf` |
| `316274-007_mobile-965-gmch-spec-update_dec2007.pdf` | 316274 rev 007, December 2007 | 19 | 115,561 | `8ca8cea7f1167b36b2421ba1320197eeac1ab3feddb7130fee5214cf9f38d9d9` | 20080218221341, `http://download.intel.com/design/mobile/SPECUPDT/31627407.pdf` |
| `316274-008_mobile-965-gmch-spec-update_mar2008.pdf` | 316274-008, March 2008 | 19 | 119,181 | `4e8e152c64af89af3936aad7471f6386056ff5439690c7fc673aa7f8242d09bb` | 20081221074454, `http://www.intel.com:80/Assets/PDF/specupdate/316274.pdf` |
| `316274-009_mobile-965-gmch-spec-update_may2012.pdf` | 316274-009, May 2012 | 20 | 416,700 | `74686f70c432f73cf749880516207ca9833c004c8a18d7e01807e95baba0fb41` | 20121224043527, same URL |
| `313054-001_p965-express-spec-update_jun2006.pdf` | 313054-001 (82P965 MCH only), June 2006 | 13 | 83,831 | `a51930a23dbd068c1739b7e2e47c9bd0b948a29f9f6e5f102b012f8ae807bef6` | 20060702034611, `http://download.intel.com:80/design/chipsets/specupdt/31305401.pdf` |
| `313054-003_965-express-chipset-family-spec-update_sep2006.pdf` | 313054-003, September 2006 | 16 | 93,883 | `747170644dcb1bd3739dcdb0c409750faa2341848d25d9b433c0fd8ff68cbe3b` | 20090126115116, `http://www.intel.com:80/Assets/PDF/specupdate/313054.pdf` |
| `317608-001_g35-express-spec-update_aug2007.pdf` | 317608-001, August 2007 | 14 | 63,442 | `24b9f442f1604071d5c54dfad73a7ea8e3fe244ff9d66b375ba428cfcd781f2c` | 20090205095203, `http://www.intel.com:80/Assets/PDF/specupdate/317608.pdf` |
| `fdo-bug-55500_sna-gen4-flush-wa.html` | freedesktop.org Bugzilla 55500 | - | 286,924 | `44f466f5fce357b889242694712915e945a37fdecffcf387f1e3dff0838a5700` | live `https://bugs.freedesktop.org/show_bug.cgi?id=55500` (15 Wayback captures 2014-2026 also exist) |

Source snapshots under `src/`: `linux-v6.8/` (31 files from
`raw.githubusercontent.com/torvalds/linux/v6.8/drivers/gpu/drm/i915/`), `mesa-amber-i965/` (35 of the
114 files of `src/mesa/drivers/dri/i965/` at `027ccc89b2ab83fdb9dbc42c9f5a31c175c7f554`, via
`gitlab.freedesktop.org/mesa/mesa/-/raw/`), `xf86-video-intel/` (7 files of `src/sna/` at master
`4a64400ec6a7d8c0aba0e6a39b16a5e86d0af843`).

Downloaded, inspected, deleted: four further captures of 320123 that all read "320123-013, February
2010" (20110723011733 of the `Assets` URL; 20111208061654, 20241106124653 and the gzip-encoded
20251128190535 of the `content/dam` URL; 20120417125243 is byte-identical to the collected file);
316967-003 (3 Series), 317496-003 (G31/P31), 319974-002 (ICH10), 321329-001 (5520/5500), 322170-013
(5 Series); two `content/dam` copies of the July 2010 319971.

CDX queries (`output=json`, `filter=statuscode:200` unless noted) and row counts:

| # | `url=` (+ parameters) | Rows |
|---|---|---|
| 1 | `intel.com/Assets/PDF/specupdate/320123.pdf`, `collapse=digest` | 3 (rev 005, 007, 013) |
| 2 | `download.intel.com/design/mobile/specupdt/320123.pdf`, `collapse=digest` | 0 |
| 3 | `intel.com/content/dam/doc/specification-update/mobile-4-express-chipset-family-graphics-memory-controller-hub-specification-update.pdf`, `collapse=digest` | 4 (all rev 013) |
| 4 | `intel.com/Assets/PDF/specupdate/*`, `collapse=urlkey` | 95 |
| 5 | `download.intel.com/design/chipsets/specupdt/*`, `collapse=urlkey` | 61 |
| 6 | `download.intel.com/design/mobile/specupdt/*`, `collapse=urlkey` | 39 |
| 7 | `intel.com/design/chipsets/specupdt/*`, `collapse=urlkey` | 245 |
| 8 | `intel.com/design/mobile/specupdt/*`, `collapse=urlkey` | 63 |
| 9 | `intel.com/content/dam/doc/specification-update/*`, `collapse=urlkey` | 219 |
| 10 | `intel.com/Assets/PDF/specupdate/<n>.pdf`, `collapse=digest`, n = 313054 / 316274 / 319971 / 317608 / 316967 / 319974 / 321329 / 322170 / 317496 | 1 / 2 / 2 / 1 / 2 / 4 / 1 / 2 / 1 |
| 11 | `intel.com/content/dam/doc/specification-update/4-chipset-family-specification-update.pdf` and `.../3-chipsets-specification-update.pdf`, `collapse=digest` | 2 and 2 |
| 12 | `download.intel.com/design/chipsets/specupdt/313054*`; `.../mobile/specupdt/316274*`; `.../chipsets/specupdt/319971*`; `.../mobile/specupdt/32012*` | 2; 1; 0; 3 (all 320121) |
| 13 | `bugs.freedesktop.org/show_bug.cgi?id=55500` (no status filter) | 15 |
| 14 | `intellinuxgraphics.org/*`, `filter=original:.*(errat\|specupd\|spec-upd\|workaround\|changes\|revision).*` | 0 |
| 15 | `01.org/linuxgraphics/*`, `filter=original:.*(errat\|specupd\|workaround\|965\|g45\|gm45\|4-series).*` | 37 (PRM landing pages and PRM PDFs incl. `*_updated*` names handled by territory A, forum posts; no errata page) |
| 16 | `intel.com/content/dam/www/public/us/en/documents/specification-updates/*`, `filter=original:.*(4-series\|4-express\|4-chipset\|965\|g35\|gm45).*` | 0 |
| 17 | `intel.com`, `matchType=domain`, `filter=original:.*(320123\|316274\|319971\|313054\|317608).*` | failed 4 times (HTTP 504/504/503/502): not a "no results" answer |

Mailing lists were searched through the live monthly subject indexes of lists.freedesktop.org
(intel-gfx 2008-February..2013-December, mesa-dev 2010-April..2013-December, 116 pages, 3,653 matching
subject lines, 28 messages read), because pipermail and Bugzilla URLs are numeric and cannot be
filtered by URL text in CDX.

Not found: 320123 revisions -001..-004, -006, -008..-012; 319971 revisions other than -005 and -014;
any PRM errata or "documentation changes" page; any public copy of the internal documents listed in
section 11.

Incident observed during the hunt: `reference/intel-prm-g45/Vol_1b_G45_core.pdf` was overwritten at
22:15 on 2026-11-22 by a 634,968-byte text extraction (first bytes `\r\n=====p1`, sha256
`f4ac2071033d52f5a8788afce50c42f7f2a5e9c8df787c5e94b6d3ad62d84909`) and no longer matches the
manifest (2,503,949 bytes, sha256 `20f4f4ca...`). It was not written by this hunt and was left as
found; an intact copy with the manifest hash is at
`reference/_wayback/A-linux-doc-sites/intact-copy-of-collected/Vol_1b_G45_core.pdf` and was used for
the Vol 1b text searches above.
