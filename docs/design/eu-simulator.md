# g4sim: a shader-level simulator for the Gen4.5 execution unit

Status: design, 2026-11-25. No code exists. Nothing here has run.
Package P0 (interfaces and build skeleton) is in the tree under
`driver/src/intel/vulkan_gen4/sim/`; the owner's rulings and the
corrections found while writing it are in section 10, which overrides the
sections above where they differ.

Purpose: execute, on the build host, the EU machine code that elk emits for
g4vk's shaders, with enough thread model to produce shader outputs, compare
them with a reference, and flag constructs that are undefined or known-bad on
the GM45. Two aims: catch compiler and lowering bugs before a build reaches
the single X200s, and turn every hardware discovery into a permanent host-side
regression test.

Claim tags used throughout:

| Tag | Meaning |
|---|---|
| [SRC] | read in a source file of this repository or of `third_party/mesa` for this design (path given) |
| [PRM] | read in the pdftotext extraction of a PRM under `artifacts/reference-text/`; file, section and text line given. Read by a research sub-agent; only the mask-stack counter text (V4 L16059-16099) was re-read directly |
| [PRM-recon] | as [PRM], but the bit table is column-scrambled in the text and the bit positions were rebuilt by pairing rows in order. **Re-read the cited lines, or the PDF page, before coding the element** |
| [WEB] | read on a web page by a research sub-agent (generic queries only) |
| [RECALLED] | from memory, not checked |
| [INFERRED] | a conclusion of this design, not stated in any source |

PRM short names: V4 = `intel-prm-g45/Vol_4_G45_subsystem.txt`, V2 =
`intel-prm-g45/Vol_2_G45_3dmedia.txt`, 965V2/965V4 = the 965/G35 volumes,
ILK = the Ironlake volumes. PDFs are under `reference/`.

Two points of the task brief are corrected by the research:

* **G4X code is compacted.** elk compacts G45 code (8-byte instructions with
  CmptCtrl, bit 29; jump counts stay in 16-byte units, targets are 16-byte
  aligned, `nenop` pads) [SRC `elk_eu_compact.c:23-28`; SRC
  `g4vk_shader.c:547-549`; PRM V4 §13.2.2 "CompactCtrl on DevCTG-B+"]. The
  simulator must uncompact.
* **The scalar-mode math behaviour is documented, not a quirk.** The PRM
  states the 4-channel-group semantics of the Source Structure bit [PRM V4
  §6.1.1.1 L12004-12016]. A simulator that follows the PRM reproduces the
  elk bug without any quirk model.

---

## 1. Decisions in brief

| Question | Decision |
|---|---|
| Existing simulator to reuse | None executes Gen4 code. Written from scratch; structure borrowed from ksim, decode/disasm/validate/assemble reused from elk |
| Language, build | C11, built inside the Mesa tree as part of the driver overlay (`src/intel/vulkan_gen4/sim/`), linking `libintel_compiler_elk` for decode, uncompaction, disassembly and validation |
| How shaders get in | A **draw capture** written by the driver itself (`G4VK_DEBUG=capture`): kernels, prog_data, CURBE, vertex data, surfaces, as the driver built them for a real draw. Works under the no-op shim and on the X200s |
| Reference oracle | (1) hand-written expected values for instruction-level tests; (2) lavapipe rendering the same SPIR-V and draw for shader-level tests; (3) reference-free differentials (SIMD8 against SIMD16, payload noise, quirk on/off); (4) from tier 3, dEQP's own verdicts with the simulator running in-process behind the shim |
| First deliverable | Tier 1: interpreter, math function, render-target and URB write capture, checkers, capture and replay of one full-screen draw, lavapipe comparison. Acceptance: both known elk bugs reproduced with the fixes off and gone with them on |
| Routine | `toolchain/run.ps1 -Action simtest` after `-Action mesa`, before deploying |

---

## 2. What exists and what is reused

### 2.1 Today's host pre-check (the no-op shim)

* `toolchain/build-mesa.sh` builds with `-Dtools=intel,drm-shim`, which
  produces `libintel_noop_drm_shim.so`, `elk_asm`, `elk_disasm` and the
  aubinator tools [SRC `toolchain/build-mesa.sh:179`].
* The shim is used as `LD_PRELOAD=.../libintel_noop_drm_shim.so
  INTEL_STUB_GPU_PLATFORM=g4x <cmd>` (the only platform name for 8086:2a42)
  [SRC `docs/research/06-testing-conformance-devloop.md:517-552`].
* Under it `DRM_I915_GEM_EXECBUFFER2`, `GEM_WAIT` and `GEM_BUSY` are
  `i915_ioctl_noop` [SRC `third_party/mesa/src/intel/tools/intel_noop_drm_shim.c:546-562`]:
  nothing executes, relocations are not applied, fences are not signalled
  [SRC `driver/STATUS.md` "Verification at M2"].
* "Gate B" in every milestone is deqp-runner with 16 jobs under that shim
  inside the build container, compared per case with the previous run
  [SRC `driver/STATUS.md` M5b/M6 sections]. Every case that checks GPU output
  fails there; the gate catches crashes, asserts, compile failures, refusals
  and leaks only.
* Gate B is one command since P4: `toolchain/shim-gate.sh`
  (`run.ps1 -Action shim-gate`, smoke set by default, `--full` for the
  milestone groups): vulkaninfo checks under the shim, the refusal of other
  stub platforms, and deqp-runner over dEQP-VK groups compared per case with
  a reference run [SRC `toolchain/shim-gate.sh`, `docs/toolchain.md`
  section 9]. When this design was written the runs were made by hand in
  the container (`run.ps1 -Action shell`).
* The idiv and pow lowerings have runtime switches since P3:
  `G4VK_DEBUG=noidivlower` and `nofpowlower` (experiment switches, latched
  at the first parse) [SRC `g4vk_stats.h`, `driver/STATUS.md` G4VK_DEBUG
  table]. At design time only an "experiment build" existed.

### 2.2 Mesa (pinned tree) - reused

| Piece | Use | Source |
|---|---|---|
| `elk_inst.h` field accessors (`elk_inst_opcode`, `elk_inst_exec_size`, `elk_inst_base_mrf`, `elk_inst_gfx4_jump_count`, `..._pop_count`, align16 swizzle/writemask, ...) | instruction decode | [SRC `elk_inst.h`, 1045 lines, MIT] |
| `elk_uncompact_instruction()` | expand 8-byte G4X instructions | [SRC `elk_eu.h:1877`] |
| `elk_disassemble_inst()`, `elk_disassemble_with_labels()` | trace output, error context | [SRC `elk_disasm.h:20-34`] |
| `elk_validate_instructions()` | static pre-check of every kernel before it runs | [SRC `elk_eu.h:1890`, `elk_eu_validate.c`, 2315 lines] |
| `elk_asm` (bison/flex tool) and its `tests/gen4.5/*.asm` (36 opcodes with expected encodings) | unit-test kernels written as assembly; decode cross-check | [SRC `elk/meson.build`, `elk/tests/gen4.5/`] |
| `elk_init_isa_info()`, `intel_device_info` for g4x | ISA tables | [SRC `elk_isa_info.h:27`] |
| `util/format` unpack/pack | vertex fetch, render-target store, texel fetch | [RECALLED: `util_format_unpack_rgba`, in `libmesa_util`] |

Mesa has no EU simulator or interpreter [WEB, file listing of
`src/intel/compiler/elk`; SRC, directory listing]. The NIR interpreter does
not exist; `nir_constant_expressions` folds constants only [RECALLED].

Which helper kernels live where [SRC]:

| Kernel | Generator | Used by g4vk |
|---|---|---|
| FS (scalar backend, SIMD8 and SIMD16, align1) | `elk_fs*.cpp`, `elk_fs_generator.cpp` | yes |
| VS (vec4 backend, align16, dual vertex) | `elk_vec4*.cpp`, `elk_vec4_generator.cpp` | yes |
| CLIP (`elk_compile_clip.c`, `elk_clip_{tri,line,point,unfilled,util}.c`) | elk, direct `elk_eu_emit` calls, no IR | yes (`elk_compile_clip`, `g4vk_shader.c:511`) |
| SF (`elk_compile_sf.c`) | elk, direct emit | yes (`elk_compile_sf`, `g4vk_shader.c:523`) |
| Fixed-function GS for quads/unfilled (`elk_compile_ff_gs.c`) | elk | no: "No GS kernel: no Vulkan topology needs the Gen4 fixed-function GS" [SRC STATUS, Graphics/Pipelines] |

Nothing kernel-generating lives in crocus or in the driver; both only fill the
keys.

### 2.3 Other open source

All [WEB] unless tagged; fetched by a research sub-agent, not re-verified.

| Project | Licence | Covers | Verdict for Gen4 |
|---|---|---|---|
| ksim (github.com/krh/ksim; last commit 2017) | MIT headers in `eu.c`/`eu.h`; no top-level licence file | Skylake only (devinfo hard-wired to Gen9). LD_PRELOAD stub of ioctl/mmap, GEM emulation, simulated GTT with relocations, command-stream walker, rasteriser, sampler, URB, render cache. EU kernels are translated to an own IR and JIT-compiled to AVX2, not interpreted. IF/ELSE/ENDIF only; DO/WHILE/BREAK/CONT/HALT/JMPI stubbed | **Design reference only.** Structure is worth copying (one file per shared function, preload stub, GTT). The EU code is the Gen8+ layout, has no MRFs, no mask stacks, no jump counts, no math SEND. No code reused |
| igt `assembler/` (intel-gen4asm) | MIT [RECALLED] | assembler for 965-era kernels; build support dropped 2019 | Nothing beyond a second opinion on syntax. `elk_asm` supersedes it |
| igt `debugger/` (eudb) | - | hardware-assisted debugger through the EU system routine, Gen6/7 [RECALLED], removed 2019 | Not a simulator |
| Intel IGA (`visa/iga`) | MIT | lowest platform Gen7 | No Gen4 encoding |
| GT-Pin, fulsim/perfsim | binary / internal | instrumentation on hardware; internal simulators (beignet carried hook scripts for them) | Nothing public |
| QEMU, PCem/86Box, MAME | - | no GMA 965/GM45 3D emulation found | None |
| MacSim iGPU module (academic) | - | Gen9 timing model fed by GT-Pin traces | Not a functional executor |
| beignet early "sim" backend | LGPL [RECALLED] | generated C++ from beignet IR, Gen6/7 [RECALLED] | Not usable |

Documentation beyond the local PRMs that an implementer may want: the Sandy
Bridge and Ivy Bridge EU ISA volumes have clearer per-instruction pseudocode
[RECALLED]; they differ from Gen4 in control flow and math, so they are a
reading aid only.

---

## 3. The Gen4.5 EU model

Scope of the model: what elk's FS, VS, CLIP and SF kernels use on g4x. An
instruction or mode outside it stops the simulation with `SIM_ERR_UNIMPLEMENTED`
and the disassembled instruction; it is never guessed.

### 3.1 Register files

| File | Model | Citation |
|---|---|---|
| GRF | up to 128 x 256 bit, byte addressable; a source may span two adjacent registers, a destination must fit in one; only the payload registers are initialised | [PRM V4 §11.3.2 L15216-15277] |
| MRF | m0..m15, 256 bit, destination only ("write-only") | [PRM V4 §11.3.3 L15279-15326] |
| null | write discarded; implicit accumulator write and flag update still happen | [PRM V4 §11.3.4.3 L15400-15448] |
| a0 | 8 x UW; index for indirect addressing; `a0.0:ud` as SEND descriptor | [PRM V4 §11.3.4.4 L15450-15617] |
| acc0/acc1 | per channel: D/UD 64 bit, W/UW 33 bit, F extended; implicit destination of arithmetic opcodes; acc1 for the second half; channel enables do not apply ("content of the disabled channels is unpredictable"); no per-instruction AccWrCtrl on Gen4 | [PRM V4 §11.3.4.5 L15624-15851] |
| f0 | 16 bits (f0.0); the PRM text also names f0.1 via FlagSubRegNum, bit 89 - **underspecified for CTG**; elk on Gen4 uses f0.0 only [RECALLED]. Model both, flag any f0.1 use as `SIM_WARN_F01` | [PRM V4 §11.3.4.6 L15858-15932] |
| mask0 | amask, imask, lmask, cmask, 16 bits each, default DMask | [PRM V4 §11.3.4.7 L15934-16020] |
| ms0 | istack, lstack: 16 per-channel 4-bit counters each, zero at dispatch | [PRM V4 §11.3.4.8 L16059-16099, re-read directly] |
| msd0 | imsd, lmsd: 4-bit depth counters | [PRM V4 §11.3.4.9 L16189-16357] |
| sr0 | read-only; sr0.1[15:0] = DMask | [PRM-recon V4 §11.3.4.10 L16364-16482] |
| cr0 | cr0.0 bit 0 FP mode (IEEE/ALT), bit 1 accumulator disable, bit 2 single program flow; no rounding-mode field exists on Gen4 | [PRM-recon V4 §11.3.4.11 L16484-16940] |
| ip | byte address | [PRM V4 §11.3.4.13 L17061-17105] |
| n0/n1, tdr | not modelled (media/threads) | |

Initial state at dispatch: flag, accumulator and address registers have no
default value [PRM V4 L15456, L15630, L15864]; mask stacks zero on CTG, and
**not re-initialised on DevBW/DevCL** (erratum) [PRM V4 L16182-16187]. See the
quirk `maskstack_persist` in section 5: a hardware observation on the GM45
contradicts the CTG statement.

### 3.2 Instruction word

128 bits, or 64 bits compacted and expanded with `elk_uncompact_instruction`.
Decode goes through the `elk_inst_*` accessors with the g4x devinfo, never
through own bit masks. The PRM layout, for cross-reading only
[PRM-recon V4 §13.2 L20006-21404]:

* DW0: 6:0 opcode, 8 access mode, 9 mask control, 11:10 dependency control,
  13:12 compression control (00 none, 01 SecHalf, 10 Compressed), 15:14
  thread control, 19:16 predicate control, 20 predicate inverse, 23:21 exec
  size, 27:24 conditional modifier (for SEND: message register number), 29
  CmptCtrl, 30 debug control, 31 saturate.
* DW1: operand files and types, destination region (align1: subreg, reg,
  horizontal stride, address mode; align16: writemask).
* DW2/DW3: source regions (align1: subreg, reg, modifier, horizontal stride,
  width, vertical stride; align16: 8-bit swizzle), or a 32-bit immediate in
  DW3; for SEND DW3 is the descriptor: 31 EOT, 27:24 SFID, 23:20 message
  length, 19:16 response length, 15:0 function control
  [PRM-recon V4 §14.2.44 L25939-25981, confirmed there by the example
  `0x01110001`].

### 3.3 Regions and data types

* Align1 source region `<V;W,H>`: element address for channel c is
  `reg*32 + subreg + (c / W) * V * size + (c % W) * H * size`, with
  `ExecSize / W` rows [PRM V4 §11.3.6 L17385-17409]. The pseudocode there
  multiplies SubRegNum by the element size while the encoded field is in
  bytes [PRM V4 §13.2.1 L20231-20255]: the byte interpretation is used, as
  elk encodes it [INFERRED].
* Destination: one-dimensional, horizontal stride only, within one register
  [PRM V4 L17416-17430].
* Region restrictions (checked, section 5): ExecSize >= Width; Width = 1
  implies HorzStride = 0; a row may not cross a register; an align1 source
  lies within two adjacent registers; an align16 source within one
  [PRM V4 §11.3.10 L17717-17852]. `elk_validate_instructions` covers most of
  these statically.
* Align16: 4-element rows of 16 bytes, swizzle and writemask repeat per group
  of four, vertical stride 0 or 4 only [PRM V4 §11.3.8 L17657-17683].
* Indirect addressing through a0 (1x1, Vx1, VxH) [PRM V4 §11.3.7
  L17432-17655]: implemented for 1x1 and VxH because the CLIP kernel and
  scratch reads use it [RECALLED]; Vx1 is `UNIMPLEMENTED` until a kernel
  needs it.
* Types: register UD, D, UW, W, UB, B, F; immediate UD, D, UW, W, VF, V, F
  [PRM V4 §13.2.3 L20857-20913]. V = 8 signed nibbles to 8 words; VF = 4
  bytes, sign | 3-bit exponent excess 3 | 4-bit fraction, 0x00 = +0, 0x80 =
  -0 [PRM V4 §10.2.4-10.2.5 L14167-14316].
* Execution type: same types -> that type; any F -> F; else any dword -> D;
  else W. Integer execution is signed with extra precision, destination
  conversion afterwards [PRM V4 §11.3.9 L17690-17715].
* Conversion: float to int rounds toward zero, NaN -> 0, out of range clamps
  to the type's limits unconditionally; narrowing truncates, or clamps with
  saturate [PRM V4 §10.4 L14760-14824]. **Underspecified:** int to float
  ("round to the closest", then describes truncation), and signed to wider
  unsigned. Model: round to nearest even for int to float [INFERRED], flagged
  in section 9.
* Float mode: the IEEE mode text says arithmetic is round-toward-zero within
  1 ULP and denormals are flushed to signed zero except in a raw move; ALT
  mode replaces infinite results with +-FLT_MAX [PRM V4 §10.3.1-10.3.2
  L14337-14751]. **Risk:** host arithmetic is round-to-nearest; results can
  differ in the last bit. Model: host IEEE arithmetic, denormal flush on
  arithmetic inputs and outputs, raw moves bit-exact (STATUS measured that
  every 32-bit pattern survives the surface read paths); the comparison
  tolerance absorbs the last bit. A switch `fp_round_toward_zero` selects
  `fesetround(FE_TOWARDZERO)` for experiments.

### 3.4 Execution mask, predication, flags

Per instruction [PRM V4 §14.1.3 L22357-22398, verbatim order]:

```
EMask = AMask & IMask & LMask
if (!NoCMask)            EMask &= CMask        /* while passes NoCMask */
if (MaskCtrl == NoMask)  EMask = 0xFFFF
if (!NoPMask)            EMask &= PMask        /* sel passes NoPMask */
if (CompCtrl == SecHalf) EMask[7:0] = EMask[15:8]
EMask &= (1 << ExecSize) - 1                   /* printed as 0xFFFF: doc bug */
EMask &= DestMask                              /* align16 writemask per group */
```

* Predicate control, align1: none, sequential, anyv, allv, any2h, all2h,
  any4h, all4h, any8h, all8h, any16h, all16h; align16: sequential, .x, .y,
  .z, .w, any4h, all4h; inverse applied after combining [PRM V4 §13.2.2
  L20629-20686]. The PMask pseudocode in §11.4 has errors (and/or swapped in
  the prose, PredInv missing in the group forms) [PRM V4 L18011-18189]:
  implement from the field definitions, and unit-test against the hardware
  once (section 9).
* Conditional modifiers: z, nz, g, ge, l, le, r (round increment), o, u; no
  carry [PRM V4 §13.2.1 L20150-20161]. For `cmp`/`cmpn` the flags come from
  src0 - src1 before any conversion; for other opcodes from the result after
  saturation and conversion. Any NaN makes every float condition false
  except nz [PRM V4 §11.8 L18823-18981].
* Flag write: "only the bits corresponding to the enabled channels in EMask
  are updated" [PRM V4 §11.3.4.6 L15896-15899]; the `cmp` pseudocode writes
  the whole mask [PRM V4 §14.2.6 L22868-22941]. **Contradiction.** Model:
  enabled channels only (elk relies on it for discard masks [RECALLED]);
  quirk switch `flag_write_all`.
* `cmp` destination: "the LSB of the result in the destination channel
  contains the flag value... The other bits are undefined" [PRM V4 §14.2.6].
  Model: all-ones or zero (what elk assumes on Gen4/5 only for the LSB:
  `elk_nir_analyze_boolean_resolves.c` exists for this [SRC, file list]),
  plus checker `CMP_HIGH_BITS`: the upper 31 bits are tainted and a read of
  them other than through an AND with 1 or a compare is reported.
* Saturate: float to [0, 1] with NaN -> 0; integer to the destination range
  [PRM V4 Table 13-4 L20543-20574].

### 3.5 Control flow

Jump counts are in 16-byte instructions relative to the current instruction
(`IP += count * 16`), in src1 as imm D, bits 15:0; pop count in bits 19:16
[PRM V4 §14.1.2 L22219-22265]. On G4X with compaction the unit stays 16 bytes
and targets are 16-byte aligned [SRC `elk_eu_compact.c:23-28`]. `jmpi` is
relative to the next instruction [PRM V4 §14.2.20 L23977-24046].

Mask stacks are per-channel counters, not stored masks
[PRM V4 §11.3.4.8 L16059-16099; pseudocode §14.1.3 L22271-22355]:

```
push(stack, depth, mask):  depth = (depth + 1) & 15;  for ch: if !mask[ch] ctr[ch]++   (4 bits)
pop(stack, depth, n):      depth -= n;                for ch: ctr[ch] = max(ctr[ch] - n, 0)
top(stack):                bit[ch] = (ctr[ch] == 0)
```

Pseudocode per opcode [PRM V4 §14.2.x; line ranges in the sub-report:
if L23796, iff L23882, else L23453, endif L23559, do L23143, while L26299,
break L22749, cont L23033, halt L23715]:

```
if     Evaluate(E); push(I, IMask); IMask = E; if (E == 0) jump
iff    Evaluate(E); if (E != 0) { push(I, IMask); IMask = E } else jump
else   IMask = ~IMask & top(I); Evaluate(E); if (E == 0) { IMask = top(I); pop(I, popcount); jump }
endif  IMask = top(I); pop(I, popcount)
do     Evaluate(E); push(L, LMask); push(L, CMask); LMask = E; CMask = E
while  Evaluate(E, NoCMask); if (E != 0) { CMask = E; LMask = E; jump }
       else { CMask = top(L); pop(L,1); LMask = top(L); pop(L,1) }
break  Evaluate(E); LMask &= ~E; CMask &= ~E;
       if ((LMask & AMask) == 0) { CMask = top(L); pop; LMask = top(L); pop;
                                   if (popcount) { pop(I, popcount-1); IMask = top(I); pop(I,1) } jump }
cont   Evaluate(E); CMask &= ~E; if ((CMask & AMask) == 0) { [same IStack pop]; jump }
halt   Evaluate(E); AMask &= ~E; if (AMask == 0) jump      /* no stack change */
```

* Depth: a channel disabled at one level counts one per nested push; the
  counter is 4 bits, so the 16th push on top of a disabled channel wraps to
  0 and re-enables it on the way out [INFERRED from the counter text]. That
  is consistent with the driver's refusal at IF depth > 16 and loop depth > 8
  (`do` pushes twice) [SRC `g4vk_shader.c:539-549`]. The exception trigger
  for DevCTG is listed as 12, the text elsewhere says 16 levels, and one
  paragraph says the overflow exceptions "are not supported"
  [PRM V4 L16237-16255, L16359-16362, §12.4.3 L19472-19495]:
  **contradictory**; g4vk programs no system routine. The simulator treats
  any counter wrap as an error (section 5), which sidesteps the question.
* `halt` leaves AMask cleared; elk restores it with `mov amask, sr0.1:uw`
  after the discard jump target [SRC `elk_fs_generator.cpp:250-266`]. The
  interpreter therefore needs mask0 and sr0 as explicit operands.
* Flow-control instructions are not compressed and act on 16 bits
  [PRM V4 §13.3 L21579-21583].
* Single program flow (cr0.0 bit 2): push and pop inhibited. The SF and CLIP
  kernels run with it [RECALLED: `elk_compile_sf.c` sets
  `single_program_flow`]; the unit-state bit is in the capture. Implement
  both modes.
* Examples 15-3/15-5 in the PRM label the `endif` itself as the `else`
  target, which would double-pop [PRM V4 §15.2.7.1 L27413-27425]: follow
  what elk emits and the opcode text, test against the kernels.

### 3.6 Opcodes

Numbers and semantics [PRM V4 §13.3 tables L21540-21780 and §14.2.x]:

| Group | Opcodes | Notes for the interpreter |
|---|---|---|
| move | mov 0x01, sel 0x02, movi 0x03 | sel: predicate mandatory, no cmod on Gen4 (min/max are cmpn + sel) |
| logic | not 0x04, and 0x05, or 0x06, xor 0x07, shr 0x08, shl 0x09, asr 0x0C | shift count = low 5 bits; no accumulator write; negate on a logic source is arithmetic on Gen4 (no bitwise meaning found) |
| compare | cmp 0x10, cmpn 0x11 | cmpn: NaN in src1 makes the condition true (except nz); used only for min/max [PRM V4 §10.3.1.4 L14549-14673] |
| flow | jmpi 0x20, if 0x22, iff 0x23, else 0x24, endif 0x25 (printed 0x24: typo), do 0x26, while 0x27, break 0x28, cont 0x29, halt 0x2A, msave 0x2C, mrest 0x2D, push 0x2E, pop 0x2F | section 3.5 |
| send | send 0x31 | section 3.7; no `sendc`, no `math` opcode |
| arithmetic | add 0x40, mul 0x41, avg 0x42, frc 0x43, rndu 0x44, rndd 0x45, rnde 0x46, rndz 0x47, mac 0x48, mach 0x49, lzd 0x4A | implicit accumulator update; rndu/rnde/rndz write floor() and put the increment into the flag (`.r`), followed by a predicated add of 1.0 |
| vector | dp4 0x54, dph 0x55, dp3 0x56, dp2 0x57 | per group of four, scalar result to all four enabled channels |
| interpolation | line 0x59, pln 0x5A | line: `dst = P*src1 + Q`, P at src0 subreg .0, Q the 4th component; pln (DevCTG-B+): `dst = P*src1 + Q*src2 + R`, Q/R the 2nd/4th component, src2 = the register after src1 [PRM V4 §14.2.21 L24053-24122, §14.2.34 L24920-25006] |
| other | nop 0x7E, nenop 0x7D (DevCTG-B+), illegal 0x00 | sad2/sada2/wait: `UNIMPLEMENTED` |

Integer multiply: for D x D "only the lower 16 bits of each element of src0
are used. Accumulator maintains full 48-bit precision"; `mach` adds
`src0[31:16] * src1 << 16` and returns acc[63:32]; the 32-bit product idiom is
`mul acc; mach; mov lo, acc` [PRM V4 §14.2.29 L24588-24715, §14.2.24
L24236-24315]. What a GRF destination of a D x D `mul` receives is **not
stated**. elk's Gen4 integer multiply is the three-instruction idiom
[RECALLED]. Model: accumulator as specified; a `mul` with two D sources and a
non-accumulator destination writes the low 32 bits of the 32x16 product and
raises `SIM_WARN_MUL_DD_DST`.

### 3.7 Compression (SIMD16)

A compressed instruction runs as two halves of ExecSize/2. In the second half
a direct GRF operand has the register number's LSB set (not incremented: an
odd register repeats), acc0 becomes acc1, a scalar source is unchanged, an
MRF destination is m(n+1), or m(n+4) with COMPR4 (MRF number bit 7; not on
DevBW/DevCL, available on CTG); mask and flag bits 15:8 are used
[PRM V4 §11.5.2 L18237-18376]. Rules: align1 only, operands even-register
aligned, not for jmpi/send/do/while [PRM V4 §11.5.3 L18388-18459]. elk uses
COMPR4 on g4x [RECALLED: `ELK_MRF_COMPR4`].

### 3.8 SEND and shared functions

`send (exec) dst m(n) src0 desc`: an implied move copies one whole register
src0 into m(n), not subject to EMask (src0 null = no move); the payload is
m(n)..m(n+mlen-1); wrap past m15 must not be assumed; the MRF contents are
unaltered after the send; the 16-bit EMask travels with the message (only the
low 8 bits for a dword-typed destination); EOT is DW3 bit 31 and requires a
null destination [PRM V4 §14.2.44 L25740-26052, §2.6 L1817-2044]. SFIDs: 0
null, 1 extended math, 2 sampler, 3 gateway, 4 data port read, 5 data port
write, 6 URB, 7 thread spawner [PRM-recon V4 L25952-25962].

**Extended math** [PRM-recon V4 §6.1 L11990-12268; special cases §6.3]:

* Descriptor: [7] source structure (0 vector, 1 scalar), [6] saturate, [5]
  precision, [4] integer type signed, [3:0] function: 1 inv, 2 log2, 3 exp2,
  4 sqrt, 5 rsq, 6 sin, 7 cos, 8 sincos, 0xA pow, 0xB int div
  quotient+remainder, 0xC quotient, 0xD remainder. Cross-check against
  `elk_eu_defines.h` (`ELK_MATH_FUNCTION_*`, `ELK_MATH_DATA_SCALAR 1`
  [SRC `elk_eu_defines.h:794-795` via docs/research/08]).
* No header. Operand 0 = m(n), operand 1 = m(n+1) (pow, int div). Only the
  low 8 EMask bits. SIMD16 is two messages for pow and int div.
* Scalar structure, verbatim: "If any of the 4 channels within a group is
  enabled, the data on the first channel (channel 0) is used as the input.
  The result is broadcasted to all enabled channels within the group."
* INT DIV: the payload table makes operand 0 the denominator; §6.3.10 says
  "src0 divided by src1" [PRM V4 L12162, L12176 against L12684-12698].
  **Contradiction in the PRM**; elk follows the payload table and the
  hardware agrees (docs/research/08 section 1). Division by zero: unsigned
  Q = R = 0xFFFFFFFF; signed 0x7FFFFFFF or 0x80000000 by numerator sign
  [PRM-recon V4 L12720-12733].
* Special values (IEEE mode): log(+-0) = -inf, log(negative) = NaN,
  sqrt(negative) = NaN, rsq(+0) = +inf; ALT mode uses abs() and FLT_MAX
  [PRM-recon V4 L12368-12602]. The pow table including pow(0, 0) is
  unreadable in the text: **underspecified**; pow is modelled as
  `exp2(src1 * log2(|src0|))` as §6.3.6 states.
* Precision: inv/sqrt/rsq 1 ULP; log/exp 2^-21 relative; pow 2^-15; sin/cos
  absolute 0.0008 [PRM V4 L12366-12595]. The host libm is far more accurate,
  so a shader that only works with exact results passes in the simulator and
  may fail on hardware. Switch `math_fuzz` perturbs results inside the stated
  bounds (section 5).

**Data port write, render target write** [PRM-recon V4 §5.10.6 L10561-11080]:
type in [14:12] = 4; [11] last render target select; [10:8] 000 SIMD16 single
source, 001 SIMD16 replicated, 010/011 SIMD8 dual source subspans 0-1 / 2-3,
100 SIMD8 single source; [7:0] binding table index. Header m0 = r0 copy
(m0.0[15:0] pixel enables = the kernel's kill mask, m0.0[31:16] dispatched
pixel enables), m1 = r1 copy (subspan X/Y in m1.2..m1.5). "The execution mask
for render target messages is ignored" [PRM V4 L10531-10533]. Payload:
optional stencil/AA register, then R, G, B, A (two registers each for
SIMD16), then source depth, then destination depth. Computed depth travels in
the source-depth phase [INFERRED by the sub-agent from the header bits]; elk's
`fire_fb_write` and the FB_WRITE lowering are the authority for the order
[SRC `elk_fs_generator.cpp:324-405`]. Slot to pixel: slots 0-3 = subspan 0
pixels UL, UR, LL, LR; 4-7 subspan 1; and so on.

**URB write** [PRM-recon V4 §8.4 L13254-13744]: opcode 0 only (no FF_SYNC on
G45); [15] complete, [14] used, [13] allocate, [11:10] swizzle (0 none, 1
interleave, 2 transpose), [9:4] offset in 256-bit rows. Header m0 = r0
(handles in m0.0, m0.1). Interleave: dwords 3:0 of each register go to
vertex 0, 7:4 to vertex 1 (VS dual vertex). Transpose (SF): rows Cx, Cy, Co
of eight attributes become `{Cx, Cy, 0, Co}` pairs, the layout the WM payload
delivers. Allocate returns a new handle in the response register (CLIP).

**Data port read** [PRM-recon V4 §5.10.1-5.10.5 L9585-10475]: DevCTG
descriptor [15:14] target cache, [13:11] type (000 OWord block, 010 OWord
dual block, 110 DWord scattered), [10:8] block size, [7:0] binding table
index (255 = stateless scratch). m0.2 = global offset in bytes; dual block:
m1.0 and m1.4 = the two offsets. Out-of-bounds reads return 0. Scratch
reads/writes (OWord block write, type 000 on SFID 5) are needed for spilled
shaders.

**Sampler** [PRM-recon V4 §4.8 L8298-9202]: the G45 volume has one message
table with 2-bit type codes; the message is identified by (type, message
length); elk places the codes in the 4-bit CTG field [RECALLED]. Messages elk
emits on g4x: sample (SIMD8 mlen 4 / SIMD16), sample+bias, sample_l,
sample_c and variants, sample_g (SIMD8 only), ld, resinfo; SIMD4x2 forms in
the VS. Header m0.2: texel offsets [11:0], channel masks [15:12]. Response:
4 registers (SIMD8), 8 (SIMD16), 1 (SIMD4x2). LOD from the 2x2 subspan,
"implementation-dependent" [PRM V4 §4.2.1.1 L5091-5114]. The FS's
varying-offset pull constant load is a sampler `ld` on a buffer surface
(`send(16) 13`, header m13, offsets m14-m15) [SRC STATUS "Verification at
M6"].

### 3.9 Thread payloads

Common: r0 header; CURBE at "Dispatch GRF Start Register", `curb_read_length`
registers; then URB data [PRM V2 §2.7.8.2 L3409-3442, L3704-3793].

**FS (WM thread)** - layout as elk assumes it on Gen4
[SRC `elk_fs_thread_payload.cpp:293-344`] and as the PRM defines it
[PRM-recon V2 §8.5.2 L15429-15974]:

| Register | Content |
|---|---|
| r0 | r0.0[15:0] pixel mask copy (modifiable, kill), r0.0[31:16] pixel mask; r0.1 colour-calc state pointer; r0.3 sampler state pointer; r0.4 binding table pointer; r0.5 scratch pointer, FFTID; r0.6/r0.7 thread ids |
| r1 | r1.2..r1.5 = Y:X (U16 each) of the upper-left pixel of subspans 0..3; r1.0/r1.1 = start vertex X/Y (float); r1.6 flags (bit 31 back-facing, 30 source depth present, ...); r1.7 viewport and render-target array index |
| r2-r3 | source depth per pixel, only if present (`wm_iz_table[iz_lookup].sd_present` or `uses_src_depth` or the kill/stats workaround) |
| +1 | AA alpha / destination stencil, if `ds_present` or line AA |
| +2 | destination depth, if `dd_present` |
| dispatch_grf_start_reg.. | CURBE (`curb_read_length` registers) |
| then | setup data: per register two attribute components, dwords `{Cx, Cy, 0, Co}` x 2; Co is the value at the start vertex in the PRM's description, and what the FS really expects is decided by the SF kernel ("The order/content/format of this data is actually determined by the Setup kernel") [PRM V2 L15944-15974] |

* The dispatch mask (sr0.1, initial AMask) has all four pixels of a lit
  subspan set, for derivatives; the pixel mask in r0.0 has only the covered
  pixels [PRM V2 L15514-15516]. Both come from the rasteriser.
* SIMD8 dispatch = 2 subspans, SIMD16 = 4; "no implied spatial relationship
  between the subspans" [PRM V2 §8.5.1 L15211-15217]. The driver enables
  16-pixel dispatch when elk produced a SIMD16 kernel
  [SRC `genX_draw_emit.c` emit_wm_unit], with `prog_offset_16` and
  `dispatch_grf_start_reg_16` from prog_data [SRC `elk_compiler.h:735-737`].
  The DevCTG rule for choosing a width per group of subspans is garbled in
  the text [PRM V2 L15407-15416]: **underspecified**. The simulator runs each
  primitive with both widths and requires equal results (section 6.3), which
  makes the rule irrelevant for correctness.
* Pixel position: the kernel adds (0,0), (1,0), (0,1), (1,1) to the subspan
  origin; elk's Gen4 FragCoord is the pixel corner and the driver adds 0.5
  [SRC STATUS "Shader built-ins"].
* What elk's FS expects in the setup registers (Co at the start vertex with
  deltas relative to r1.0/r1.1, or at the origin) must be read from
  `elk_fs_visitor.cpp:52-80` (`delta_xy` = pixel - xstart) and
  `generate_linterp`/`pln` [SRC, seen but not read line by line]. The delta
  form says: **relative to the start vertex in r1.0/r1.1**. The payload
  builder must match `elk_compile_sf.c`; in tier 3 the real SF kernel
  produces it.

**VS thread** [PRM-recon V2 §4.3-4.4 L6603-6788; SRC `elk_vec4*`]: r0 with
URB return handles in r0.0 (vertex 0) and r0.1 (vertex 1); CURBE; then vertex
elements, vertex 0 in dwords 3:0 and vertex 1 in dwords 7:4 of each register,
`urb_read_length` registers; DMask 0x00FF for two vertices, 0x000F for one
[PRM V4 §11.2.3 L15036-15045]. Output: URB_WRITE, interleaved, complete +
used + EOT on the last. The VUE starts with the vertex header: D1 RT array
index, D2 viewport index, D3 point width [18:8] and user clip codes [7:0],
D4-D7 NDC x, y, z and 1/w; the kernel computes NDC and the clip codes itself
[PRM-recon V2 Table 2-2 L2507-2627, §2.6.2.1 L2694-2696]. The layout elk
writes is in `prog_data->vue_map` (`elk_compute_vue_map`,
`INTEL_VUE_LAYOUT_SEPARATE` [SRC `g4vk_shader.c:441-443`]).

**SF thread** [PRM-recon V2 §7.5 L12610-13022]: r0; r1: r1.0 flags and
primitive type, r1.1 provoking vertex, r1.2 determinant, r1.3..r1.6 X1-X0,
X2-X0, Y1-Y0, Y2-Y0; r2: Z and 1/W of the three vertices; CURBE; then the
VUEs of V0, V1, V2 (reordered: V0 top-most then left-most). Output: one
URB_WRITE with transpose. **The dword placement in r1 was reconstructed by
counting lines**; `elk_compile_sf.c` is the cross-check.

**CLIP thread** [PRM-recon V2 §6 L9122-10449]: r0.2 holds the outcodes ORed
over the vertices and the topology; vertices follow CURBE one after the
other, `urb_read_length` registers each; the kernel allocates VUEs with
URB_WRITE allocate, writes them with valid headers and ends with complete +
EOT. Which objects reach the kernel depends on ClipMode and the
fixed-function clip test.

GS thread: not modelled (g4vk uses no GS kernel).

---

## 4. Scope tiers

| Tier | Content | Size (C, estimate) |
|---|---|---|
| 0 | Static pass over every captured kernel: uncompact, `elk_validate_instructions`, independent mask-stack depth scan, SEND/MRF pattern lint (section 5), disassembly on error. No execution | 400 lines |
| 1 | Interpreter for the full opcode table of 3.6 in align1 and align16, compression, mask stacks, math function, render-target write capture, URB write capture, data-port scratch, checkers, quirk switches. Payload builders for FS and VS. Capture hook in the driver, replay of single draws with a minimal rasteriser and a C setup step, lavapipe comparison | 2600 interpreter + 700 shared functions + 700 payload/replay + 500 capture hook + 700 Vulkan runner + 500 tests |
| 2 | Data-port reads (OWord block, dual block) on buffer surfaces; sampler `ld` and `resinfo`; a software sampler for sample/bias/lod/compare/gradients on 1D/2D/3D/cube with mip selection from subspan derivatives, with the measured quirks as switchable models | 1800 |
| 3a | Real SF and CLIP kernels in the replay, fixed-function clip test and viewport, full rasteriser (lines, points, top-left rule, 8 subpixel bits), depth/stencil, blending, several render targets | 3000 |
| 3b | In-process mode: the driver under the no-op shim calls the simulator per draw and per BLT, so read-backs work and dEQP's own verdicts become the oracle on the host | 1500 plus driver hooks |

**Recommended first deliverable: tiers 0 and 1.** It contains every piece the
two confirmed elk bugs need, it is small enough for three coding agents in
parallel, and its acceptance test is binary.

### 4.1 What each tier would have caught

From `driver/STATUS.md` (tables read in full; the M6, after-M6 and M1-M3
verification sections read in full; M4, M5a, M5b verification sections not
read line by line) and `docs/research/08`.

| # | Bug as found | Class | Caught by |
|---|---|---|---|
| 1 | idiv, imod, pow: scalar math mode with a uniform first operand, 3 of 4 pixels of a subspan wrong | elk | **Tier 1**, plain PRM semantics; also checker `MATH_SCALAR_NONUNIFORM` without any oracle |
| 2 | compute-to-MRF moves a varying-pull offset into m14 above a uniform pull | elk | **Tier 0/1** checker `MRF_CLOBBER` on the kernel alone; wrong output needs tier 2 (`ld` on a buffer). The hardware intermittency (m14 = copy of r0) is reproduced by the payload-noise differential |
| 3 | vec4 `load_ubo` at a non-constant offset drops the component | elk | Tier 2 (OWord dual block read) |
| 4 | `while (true) { discard; }` never terminates: GPU hang | elk semantics / driver lowering | **Tier 1**: step limit, reported as `HANG` |
| 5 | demote inside a loop: HALT skips WHILE, loop entries stay on the mask stack, later shaders wrong | elk / driver lowering | **Tier 1** checker `MASKSTACK_AT_EOT`; the cross-thread effect itself needs quirk `maskstack_persist` |
| 6 | 36 nested loops overflow the mask stack: GPU hang | driver (no refusal) | **Tier 0/1** checker `MASKSTACK_WRAP` |
| 7 | the driver's own mask-stack scan stepped wrongly over compacted instructions and double-counted | driver | **Tier 0**: independent depth scan compared with the driver's refusal |
| 8 | `gl_FragCoord.xy` read x.0 (pixel-centre pass ran too early) | driver lowering | **Tier 1** with the lavapipe oracle |
| 9 | half-float, bitCount, 4x MSAA FS rewrite, unnormalized coordinates, integer border, view swizzles: any error in the driver's own NIR lowering | driver lowering | Tier 1 (ALU-only ones) or tier 2 (texture ones) with the lavapipe oracle |
| 10 | pre-Gen6 VS takes clip outcodes from the component-0 store only | elk | **Tier 1**: checker comparing the VUE header clip codes with the signs of the written clip distances |
| 11 | `gl_PointCoord`: SF key had no point sprite, FS read an URB slot nobody set up | driver | Tier 1 checker `SETUP_SLOT_UNSET` when the setup step has no source for a slot the FS reads; the sprite path itself tier 3a |
| 12 | fragment input the VS does not write | elk assert | compile only (today's shim gate) |
| 13 | CBIT/BFREV, F32TO16, MOV_INDIRECT in vec4, array `sample_d`, LOD query, gather: generator asserts | elk asserts | compile only (shim gate); a capture corpus widens the set of shaders compiled on the host |
| 14 | "Register spilling not supported with m14 used", compile timeouts | elk | compile only |
| 15 | `textureSize` of a one-layer 1D array returns 0 layers; resinfo on a buffer returns 1 in the VS | hardware/elk fix-up | only by a quirk model (tier 2, `resinfo_*`) |
| 16 | VS SIMD4x2 `sample_l` wrong at LOD > 0; integer border garbage; 3D R-only border wrong; NPOT REPEAT precision; cube seams; cube base level; sRGB texel buffers | sampler hardware | only by a quirk model, and only once measured. Never found first by a simulator |
| 17 | shadow compare on cube/array surfaces, REPEAT on a cube: GPU hang | sampler hardware | only by a quirk model, as a checker (`HANG_KNOWN: sample_c on array surface`) |
| 18 | clip_halfz near plane; unfilled-polygon winding; depth bias on LINE/POINT faces | CLIP kernel + fixed function | Tier 3a for the kernel part; the fixed-function measurements never |
| 19 | computed depth into a depth layer other than 0, logic op on non-UNORM: GPU hang | fixed function | never (a state lint could list known ones; out of scope) |
| 20 | texture cache not invalidated by MI_FLUSH or across STATE_BASE_ADDRESS; stale `cliprects_ptr`; tiling/swizzle; execbuf, fences | state, kernel, timing | never |
| 21 | llvmpipe compute path defects (use-after-free, shader_temp abort) | CPU compute | never (not EU code; valgrind/ASan under the shim is the tool) |

Of the two bugs that cost the most hardware time (1 and 2), both are caught
at tier 1. Items 4-6 are the three shader-induced GPU hangs of M6; all three
are tier 1.

---

## 5. Hardware-quirk models and checkers

### 5.1 Quirk registry

One table, `sim/g4sim_quirks.def`, an X-macro list. Each entry: identifier,
default, evidence class, citation, one-line description. The registry is the
host-side record of hardware discoveries; a new measurement on the X200s adds
a line here and a test in the corpus in the same commit.

```c
/* name, default, evidence, reference, description */
G4SIM_QUIRK(math_scalar_group,      true,  PRM,      "V4 6.1.1.1",
            "scalar source structure: channel 0 of each group of 4 is the input")
G4SIM_QUIRK(maskstack_persist,      false, MEASURED, "STATUS M6, glsl.discard.dynamic_loop_*",
            "mask stack counters are not reset at dispatch (PRM: DevBW/DevCL only)")
G4SIM_QUIRK(flag_write_all,         false, PRM_CONFLICT, "V4 11.3.4.6 vs 14.2.6", "...")
G4SIM_QUIRK(fp_round_toward_zero,   false, PRM,      "V4 10.3.1", "...")
G4SIM_QUIRK(math_fuzz,              false, PRM,      "V4 6.3.x precision", "...")
G4SIM_QUIRK(resinfo_1d_array_zero,  true,  MEASURED, "STATUS Texture functions", "...")
G4SIM_QUIRK(resinfo_buffer_vs_one,  true,  MEASURED, "STATUS Storage buffers", "...")
G4SIM_QUIRK(vs_sample_l_lod_wrong,  true,  MEASURED, "STATUS Textures/Refused", "poison result at LOD > 0")
G4SIM_QUIRK(int_border_garbage,     true,  MEASURED, "STATUS Samplers", "poison result")
```

Evidence classes: `PRM` (documented), `PRM_CONFLICT` (documentation
contradicts itself; default = what elk relies on), `MEASURED` (X200s
observation, STATUS reference mandatory), `GUESS` (not allowed as default
true).

Selection: `G4SIM_QUIRKS=+name,-name` in the environment or `--quirk` on the
command line. Two modes of use:

* **Model**: the simulator behaves as the hardware was measured to behave.
* **Poison**: where the hardware result is wrong in an unmodelled way
  (garbage border, wrong LOD), the result is marked poisoned (section 5.3)
  and any use of it in a render-target or URB write is an error. This turns
  "hardware returns garbage here" into "the shader must not depend on this".

Items the brief names that were not found in STATUS: a log2(0) measurement
and "LOD bias on explicit LOD" [SRC, grep of STATUS]. The PRM gives log(+-0)
= -inf in IEEE mode; no quirk entry is created without a measurement.

Hardware probes (driver/STATUS.md "g4sim", hardware probes) later measured
these entries and the arithmetic defaults on the X200s: log2(+-0) is -inf
(the PRM is right; `math_log2_zero_nan` is refuted and off),
`fp_round_toward_zero` is on, and `nan_canonical`, `cmp_inf_eq`,
`cmpn_src0_nan` and `sat_keeps_denorm` were added as MEASURED.

### 5.2 Checkers

Each has an identifier, a severity (error by default) and can be allow-listed
per test (`allow: MRF_CLOBBER@ip=0x1c0`).

| Checker | Condition | Why |
|---|---|---|
| `GRF_UNINIT` | a read of GRF bytes never written and not part of the payload, in an enabled channel | "the rest of GRF registers of a thread are not initialized" [PRM V4 L15228-15237] |
| `GRF_RANGE` | register >= 16 x block count of the unit state | "unpredictable" |
| `REGION_BOUNDS` | region rules of 3.3 violated at run time (indirect addressing included) | [PRM V4 §11.3.10] |
| `MRF_UNINIT` | a SEND consumes payload bytes that no instruction wrote since dispatch (bytes the message type reads, enabled channels) | undefined data in a message |
| `MRF_CLOBBER` | an MRF byte range written by a non-header instruction is overwritten before any SEND consumed it. Exempt: overwriting bytes of a whole-register copy of r0 (the header fix-up idiom `mov(8) m14, g0; mov(1) m14.2, 0`), and the SEND's implied move | the m14 hazard: `shl(16) m14` then `mov(8) m14, g0` |
| `MRF_STALE` | a SEND consumes a register whose last writer ran before the previous SEND that consumed the same register and whose message kind differs | reuse of a leftover payload |
| `MRF_WRAP` | base + mlen > 16 | "wrap must not be assumed" |
| `MATH_SCALAR_NONUNIFORM` | math SEND with scalar structure whose operand 1, or operand 0, differs between enabled channels of a group | the elk scalar-mode bug, without an oracle |
| `MASKSTACK_WRAP` | a 4-bit counter or depth wraps; pop below zero | 16 IF / 8 loop limit |
| `MASKSTACK_AT_EOT` | counters or depths non-zero, or IMask/LMask/CMask not restored, at EOT | demote-in-loop bug |
| `AMASK_AT_EOT` | AMask != DMask at EOT after a `halt` (elk restores it) | [SRC `elk_fs_generator.cpp:250-266`] |
| `HANG` | instruction budget per thread exceeded (default 1 000 000) | discard-in-loop hang |
| `NO_EOT` | IP leaves the kernel, or `illegal` executed | |
| `COMPR_RULE` | compressed instruction outside the rules of 3.7 | SIMD16 restrictions |
| `FLAG_UNINIT`, `ACC_UNINIT` | predication on, or a read of, flag/accumulator channels never written | no default value at dispatch |
| `ACC_DISABLED_CHANNEL` | a read of an accumulator channel last written while the channel was disabled | "unpredictable" [PRM V4 §11.3.4.5] |
| `CMP_HIGH_BITS` | a use of bits 31:1 of a `cmp` result | "other bits are undefined" |
| `SEND_EOT_DST`, `SEND_DESC` | EOT with a non-null destination, EOT to math/sampler, response length inconsistent with the message type, sampler (type, mlen) pair not in the table | [PRM V4 §14.2.44, §4.8.1.3] |
| `RT_NOT_LAST`, `RT_HEADER` | thread ends without a render-target write carrying EOT and last-RT select; m0.0[31:16] modified | [PRM V4 L10505-10507, L10626-10636] |
| `URB_PROTOCOL` | VS ends without complete+used+EOT, writes beyond the allocation size, writes a handle it does not own | [PRM V2 §4.4] |
| `VUE_CLIPCODES` | user clip codes in the VUE header disagree with the signs of the written clip distances | elk outcode bug |
| `SETUP_SLOT_UNSET` | the FS reads a setup register the setup step did not fill | pointcoord bug |
| `SURFACE_OOB`, `SAMPLER_KNOWN_HANG`, `SAMPLER_UNSUPPORTED` | message/surface combinations the PRM excludes or STATUS records as hanging (sample_c on arrays and cubes, UINT/SINT with sample_l/sample_g, REPEAT on a cube) | tier 2 |
| `SIMD_MISMATCH`, `NOISE_MISMATCH` | section 6.3 differentials | |

Undefined values are tracked with a **definedness shadow**: one bit per byte
of GRF, MRF, flag and accumulator ("written since dispatch"), plus a poison
bit per byte that propagates through moves and arithmetic. Cost: one extra
256-bit mask per register, updated in the write-back step.

Tier 0 runs the subset that needs no execution (`MASKSTACK` depth by nesting,
`SEND_DESC`, `MRF_WRAP`, and a straight-line `MRF_CLOBBER` scan within basic
blocks) on every kernel the driver compiles, including the driver's internal
shaders.

---

## 6. Integration

### 6.1 Where the code lives

**Decision: inside the overlay, `driver/src/intel/vulkan_gen4/sim/`, built by
meson with the driver.**

| Option | For | Against |
|---|---|---|
| In the Mesa build (chosen) | links `libintel_compiler_elk` (uncompact, disasm, validate, accessors), `libmesa_util` (formats), devinfo; one build, one container; the capture hook and the in-process mode of tier 3b share headers with the driver | shares elk's field accessors with the compiler: an encoding bug common to both is invisible (section 9) |
| Standalone, consuming dumped kernels | independent decode; builds anywhere | needs an own decoder, uncompaction tables and disassembler (about 2500 lines duplicated), and cannot run in-process |

The interpreter core keeps a narrow interface (`g4sim.h`) that takes kernel
bytes and a payload, so it stays a library that knows nothing about Vulkan.

Build wiring:

* `driver/src/intel/vulkan_gen4/meson.build` gains `subdir('sim')` at the
  end. No new meson option (that would need the wiring patch); the simulator
  is always built, the tests are registered under `if with_tests` in suite
  `g4sim`.
* `toolchain/build-mesa.sh` computes the artifact name from a hash of the
  driver directory [SRC `build-mesa.sh` DRIVER_SHA]. `sim/` should be
  excluded from that hash like `STATUS.md`, so that a simulator-only change
  does not rename driver builds. The capture hook (`g4vk_capture.c`) is
  driver code and stays in the hash.
* The driver library does not link the simulator in tiers 0-2. In tier 3b
  the driver `dlopen`s `libg4sim.so` when `G4VK_DEBUG=sim` is set, so a
  normal build for the laptop carries no simulator code.

### 6.2 How shaders get in: the draw capture

`G4VK_DEBUG=capture` with `G4VK_CAPTURE_DIR=<dir>` (and optionally
`G4VK_CAPTURE_MAX=<n>` draws, `G4VK_CAPTURE_FILTER=app|internal|all`). New
file `g4vk_capture.c`, one call from `emit_draw` in `genX_draw_emit.c`, which is
"one function call with the state fully known" [SRC STATUS "Draw-time
state"]. One file per draw, `draw-<pid>-<seq>.g4c`, little-endian chunks:

| Chunk | Content |
|---|---|
| `HEAD` | format version, driver build hash, devinfo PCI id, `G4VK_DEBUG` bits in effect |
| `KERN` x4 | stage (VS, FS, CLIP, SF), kernel bytes as uploaded (compacted), the elk key bytes, and the serialised prog_data fields the replay needs: `dispatch_grf_start_reg(_16)`, `prog_offset_16`, `dispatch_8/16`, `curb_read_length`, `urb_read_length`, `total_grf`, `urb_setup[]`, `num_varying_inputs`, `uses_kill`, `computed_depth_mode`, `uses_src_depth`, the vue_map, `nr_params` and binding-table size |
| `UNIT` | the fields of VS/CLIP/SF/WM unit state that shape the payload: GRF block count, CURBE and URB read offsets and lengths, FP mode, single program flow, dispatch enables, iz lookup, kill/computed-depth bits, clip mode, `nr_userclip` |
| `CURB` | the CONSTANT_BUFFER contents as packed (FS parameters, clip planes, VS parameters) and the three offsets |
| `VERT` | vertex elements (format, offset, binding, instancing), the 3DPRIMITIVE parameters, and the bytes of each bound vertex-buffer range and the index buffer that the draw can reach (capped; a draw over the cap is recorded as `TRUNCATED` and skipped by the replay) |
| `SURF` | per stage binding table: for each entry kind, format, dimensions, pitch, tiling, level/layer, and the bytes (buffers: the range; images: all levels, detiled to linear by the capture) - tier 2 |
| `SAMP` | SAMPLER_STATE fields and border colours - tier 2 |
| `RAST` | viewport, scissor, drawing rectangle, cull/front-face, polygon mode, depth bias, depth/stencil and blend state, render-target formats and sizes, sample count |
| `NOTE` | free text: the dEQP case name from `G4VK_CAPTURE_NOTE`, or the refusal reason if the driver refused the draw |

Why a capture and not a harness that calls the compiler itself:

* The kernels are compiled by the driver's own code path with the real
  variant keys, lowering order and CURBE packing. "Exactly as the driver
  does" holds by construction, with no refactoring of `g4vk_shader.c`, whose
  compile functions are static and take a `g4vk_device`
  [SRC `g4vk_shader.c:397`, `:1129`].
* It works under the no-op shim (BO maps are ordinary host memory there) and
  **on the X200s**: a draw that renders wrongly on hardware is captured on
  the laptop, copied to the host and replayed. That is the path from a
  hardware discovery to a permanent fixture.
* Any Vulkan program is a shader source: the hand benchmark, a dEQP case
  under the shim, the test runner below.

Reading tiled or write-combined BOs on the laptop is slow and, for tiled
images, goes through the GPU copy path [SRC STATUS "Image shadows"]; on
hardware the capture records buffers and linear images only and marks tiled
image contents as absent. Under the shim everything is readable.

The lowering switches needed for the acceptance test are added to the
`G4VK_DEBUG` table: `noidivlower` (skip both `nir_lower_idiv` calls,
`g4vk_shader.c:1238`, `g4vk_nir_tex.c:775`) and `nofpowlower` (leave
`lower_fpow` false, `g4vk_shader.c:90`). They are experiment switches, listed
in STATUS as such. The elk patch `0002` is a build-time change; its "off"
state is covered by a stored capture (section 6.5) produced once from a build
made with a new `build-mesa.sh --skip-patches` option into a separate build
directory.

### 6.3 Reference oracles

| Level | Oracle | Used for |
|---|---|---|
| Instruction | expected register/flag/mask values written by hand in the test file, derived from the PRM text cited beside them | `tests/eu/*.g4t` (assembly through `elk_asm`) |
| Shader, with reference | **lavapipe** renders the same SPIR-V with the same draw in the same container (`-Dvulkan-drivers=...,swrast` is already built [SRC `build-mesa.sh`]). Integer render targets compare exactly; float and UNORM with a per-test tolerance (default 1 LSB for UNORM8, 2^-18 relative for float outputs of ALU-only shaders, 2^-12 when a math function is involved, matching the PRM precision classes) | shader corpus |
| Shader, reference-free | `SIMD_MISMATCH`: the SIMD8 and SIMD16 kernels of one variant must give the same pixels. `NOISE_MISMATCH`: two runs with different contents of the opaque r0 fields, of uninitialised GRFs (0x5a5a... against 0xa5a5...) and of the subspan order must agree. Quirk differential: `PRM_CONFLICT` quirks on and off must agree | every replay, also captures from dEQP or applications where no reference exists |
| Draw level (tier 3b) | dEQP-VK's own result | CTS groups on the host |

Rejected: constant-folded NIR as the oracle (covers constant-input cases
only, and shares NIR's folding code with the compiler under test); llvmpipe
through gallium (lavapipe already wraps it with the Vulkan semantics the
tests are written in).

lavapipe is not ground truth for the hardware: sampling footprints, LOD
selection and precision differ. Texture tests in tier 2 therefore use point
sampling or texel fetches by default and compare filtered results with wide
tolerances; hardware filtering precision is out of scope (section 9).

### 6.4 Tools

All built into the Mesa build directory.

| Program | Role |
|---|---|
| `g4sim` | `g4sim lint <file.g4c>...` (tier 0); `g4sim replay <file.g4c> --out img.raw [--width 8|16|both] [--quirk ...] [--trace]`; `g4sim eu <test.g4t>` (instruction tests); `g4sim cmp a.raw b.raw --tol ...`; `g4sim info <file.g4c>` (disassembly, keys, payload map) |
| `g4sim_vkrun` | a small Vulkan program that loads an ICD library directly through `vk_icdGetInstanceProcAddr` (no loader needed in the container), reads a shader test file, builds the pipeline, draws into a small target and writes the read-back. Run once against `libvulkan_lvp.so` (reference image) and once against `libvulkan_intel_gen4.so` under the shim with `G4VK_DEBUG=capture` (capture file; its own read-back is ignored until tier 3b) |
| `sim/run-corpus.py` | drives the three steps per test, 16 jobs, writes results |

Shader test file (`tests/shaders/*.g4t`, plain text, one draw):

```
name: pow-uniform-base
origin: docs/research/08 #1; STATUS "After M6 acceptance" hand test
target: 32x32 r32g32b32a32_sfloat
vs: fullscreen                      # built-in full-target triangle pair
push: f32 0.5
fs: |
  #version 450
  layout(push_constant) uniform P { float base; } pc;
  layout(location = 0) out vec4 o;
  void main() { o = vec4(pow(pc.base, mod(floor(gl_FragCoord.x), 4.0)), 0, 0, 1); }
tolerance: rel 2e-4
expect-with: G4VK_DEBUG=nofpowlower -> fail MATH_SCALAR_NONUNIFORM
expect: pass
```

GLSL is compiled with the `glslangValidator` of the image (16.6.0
[SRC `docs/toolchain.md` section 5]); `.spvasm` through `spirv-as` is also
accepted.

### 6.5 Test corpus

| Set | Content | Count at first delivery |
|---|---|---|
| `tests/eu/` | one file per opcode and per rule of section 3: regions, types and conversions, immediates V/VF, saturate, every cmod with NaN operands, every predicate mode, compression and COMPR4, each flow-control opcode alone and nested to depth 16/8 and 17/9 (expecting `MASKSTACK_WRAP`), accumulator idioms (mul/mach), rnd* two-step, line/pln, math function codes with special values, scalar-structure grouping. Decode is cross-checked by assembling `third_party/mesa/src/intel/compiler/elk/tests/gen4.5/*.asm` and comparing with the `.expected` bytes | about 150 |
| `tests/bugs/` | one test per hardware discovery, named after its STATUS entry: `math-scalar-{pow,idiv,imod}`, `m14-mixed-pulls` (shader form, tier 2) and `m14-mixed-pulls.g4c` (stored capture from an unpatched build, tier 1 checker), `discard-in-loop-hang`, `demote-in-loop-maskstack`, `nested-loops-36`, `if-depth-17`, `fragcoord-centre`, `clipdistance-outcodes`, `vs-ubo-unaligned` (tier 2), `halffloat-*`, `pointcoord` (tier 3a) | 12 at tier 1 |
| `tests/gen/` | generated by `gen-corpus.py` with a fixed seed: every GLSL operator and built-in over float/int/uint/bool and vector sizes, with each operand in turn constant, uniform (push constant) or varying (function of `gl_FragCoord`), in FS and in VS (result passed through a flat varying); control flow templates (if/else chains, loops with break/continue/return, discard) around the expressions. The uniform-against-varying axis is the one that exposed bug 1 | about 1500 |
| `tests/hw/` | hardware probes: FS probes generated by `tests/hw/probes.py` (math special values, conversions, ADD/MUL rounding, rnd*, min/max and compares, integer bit ops and multiplies, saturation), each captured on the X200s with `G4VK_DEBUG=capture` in SIMD16 and SIMD8 (`INTEL_SIMD_DEBUG=fs8`). The fixture (`kind: capture` with `expect-image:`) compares the replay with the hardware image (`tolerance: fbits ...` for float bit patterns in uint targets); `expect[<quirk>]: fail` lines check that the refuted alternatives do not reproduce the hardware. `tests/hw/kernels.py` holds hand-assembled SIMD8 kernels for forms without a GLSL spelling, run through an experiment build only | added after the first delivery |
| `tests/deqp/` | captures of dEQP-VK cases run under the shim with `G4VK_CAPTURE_NOTE` set: `glsl.operator.*`, `glsl.builtin.function.*`, `glsl.loops.*`, `glsl.discard.*`, `glsl.functions.*`, `glsl.struct.*`, `graphicsfuzz.*`. Before tier 3b there is no expected image, so these run with tier 0 lint, all checkers and the reference-free differentials only. They are not stored in the repository (regenerated per build, written under `artifacts/sim/deqp-captures/`) | several thousand draws |

Stored fixtures are text where possible; the one binary capture
(`m14-mixed-pulls.g4c`, a few kilobytes) is committed with a README stating
the build it came from.

### 6.6 Output

Per test one line in `results.csv` (`name,status,checker,detail`), status one
of `Pass`, `Fail` (image mismatch), `Check` (a checker fired), `Hang`,
`Unimplemented`, `CompileFail`, `Skip`; the same vocabulary as deqp-runner so
that the baseline mechanism is familiar. On a non-pass, a directory with the
capture, both images, a per-pixel diff summary (first differing pixel, count,
pattern by x/y parity, which is what identified bug 1), and the trace of one
failing thread: disassembly with `elk_disassemble_inst` and the changed
registers per instruction. A baseline file `driver/ci/g4sim-fails.txt` lists
expected non-passes with reasons, on the model of `g4vk-gm45-fails.txt`.

### 6.7 Runtime budget

[INFERRED] estimates, to be replaced by measurements:

* Interpreter: a plain switch interpreter handles on the order of 10^7
  channel-instructions per second per core. A 32x32 target is 64 SIMD16
  threads; a 300-instruction shader is about 3 x 10^5 channel-instructions:
  milliseconds.
* Per shader test the cost is three process starts, one glslang run and one
  lavapipe JIT: about 0.3 s. 1700 tests on 16 jobs: under one minute; with
  the dEQP captures a few minutes.
* Target for the routine step: **under 5 minutes** in the container with the
  existing memory cap. Only one build or test container runs at a time
  (repository rule), so `simtest` runs after the Mesa build, not beside it.
* Tier 3b: a 256x256 full-target draw is about 4096 threads; 0.1 to 1 s per
  draw. With 16 jobs a `glsl.*` run (16 000 cases) is expected within an
  hour; not part of the per-change routine.

### 6.8 Routine

New action in `toolchain/run.ps1`: `-Action simtest` runs
`toolchain/simtest.sh` in the container against the existing build directory:

1. `meson test -C $BUILD --suite g4sim` (instruction tests, decode
   cross-check, self-tests of the checkers).
2. `sim/run-corpus.py tests/bugs tests/gen` against
   `driver/ci/g4sim-fails.txt`.
3. With `-ScriptArgs '--deqp','glsl.operator'`: shim run of the named groups
   with capture, then lint and differentials over the captures.
4. Exit code non-zero on any result outside the baseline; summary to
   `artifacts/sim/<build>/`.

Order of work for a driver change: `-Action mesa`, `-Action simtest`, then
deploy and the hardware routine of CLAUDE.md. The simulator is a pre-check
like the shim: nothing counts as working until it has run on the X200s.

When hardware finds a bug: capture the draw on the laptop
(`G4VK_DEBUG=capture`), replay on the host. If the simulator reproduces it,
reduce to a `tests/bugs/` shader. If it does not, the difference is a missing
model: add a quirk entry with the STATUS reference and a test that fails
without the driver's work-around.

---

## 7. Implementation

### 7.1 Data structures

```c
/* g4sim.h - public interface of the core */
typedef union { uint8_t ub[32]; uint16_t uw[16]; uint32_t ud[8]; int32_t d[8]; float f[8]; } g4_reg;

struct g4_thread {
   g4_reg   grf[128], mrf[16];
   g4_reg   grf_def[128], mrf_def[16];     /* definedness: 1 bit per byte, in ud[0] */
   g4_reg   grf_poison[128], mrf_poison[16];
   uint32_t mrf_writer_ip[16][32];         /* per byte: ip of last writer; 0 = consumed */
   uint8_t  mrf_is_r0copy[16];
   uint64_t acc_i[2][8];  float acc_f[2][8];  uint16_t acc_def[2];
   uint16_t a0[8];
   uint16_t f0[2];  uint16_t f0_def[2];
   uint16_t dmask, amask, imask, lmask, cmask;
   uint8_t  istack[16], lstack[16];        /* 4-bit counters */
   uint8_t  imsd, lmsd;
   uint32_t cr0[3], sr0[2];
   uint32_t ip;                            /* byte offset into the kernel */
   uint64_t steps, step_limit;
   enum g4_stage stage;
   const struct g4_kernel *kernel;
   struct g4_env *env;                     /* shared functions, quirks, report sink */
};

struct g4_kernel {                         /* one per (stage, entry point) */
   const struct intel_device_info *devinfo;
   const struct elk_isa_info *isa;
   uint32_t *ip_to_index;                  /* byte offset -> decoded index, -1 if not a boundary */
   struct g4_insn *insns;  unsigned num_insns;
   unsigned grf_count;
};

struct g4_insn {                           /* pre-decoded once per kernel */
   uint8_t  opcode, exec_size, access_mode, compression, pred_ctrl, cmod;
   bool     pred_inv, saturate, nomask;
   struct g4_operand dst, src[2];          /* file, type, nr, subnr, strides, swizzle, writemask, modifier, imm */
   int32_t  jump_count;  uint8_t pop_count;
   uint32_t send_desc;  uint8_t send_mrf;  bool eot;
   uint32_t ip;  uint8_t length;           /* 8 or 16 bytes */
   elk_inst raw;                           /* uncompacted, for the disassembler */
};

struct g4_env {
   struct g4_quirks quirks;
   struct g4_sfid_ops {
      bool (*math)   (struct g4_thread *, const struct g4_msg *);
      bool (*sampler)(struct g4_thread *, const struct g4_msg *);
      bool (*dp_read)(struct g4_thread *, const struct g4_msg *);
      bool (*dp_write)(struct g4_thread *, const struct g4_msg *);
      bool (*urb)    (struct g4_thread *, const struct g4_msg *);
   } sfid;
   void (*report)(struct g4_env *, enum g4_check id, const struct g4_thread *, const char *fmt, ...);
   void *user;                             /* replay context: surfaces, render targets, URB */
   FILE *trace;
};

struct g4_msg { unsigned sfid, mlen, rlen; uint32_t desc; bool eot;
                g4_reg *payload; uint16_t emask; g4_reg *response; unsigned exec_size; };
```

### 7.2 Interpreter loop

```c
enum g4_result g4_thread_run(struct g4_thread *t)
{
   for (;;) {
      if (++t->steps > t->step_limit)            return report(t, G4_CHECK_HANG);
      int idx = lookup_ip(t);                    /* NO_EOT if outside or misaligned */
      const struct g4_insn *in = &t->kernel->insns[idx];
      uint32_t next_ip = t->ip + in->length;

      if (is_flow_control(in->opcode)) {         /* section 3.5; computes next_ip, updates masks/stacks */
         exec_flow(t, in, &next_ip);
      } else if (in->opcode == ELK_OPCODE_SEND) {
         uint16_t emask = evaluate(t, in, 0, 0);
         implied_move(t, in);                    /* src0 -> m(n), whole register, unmasked */
         struct g4_msg msg = build_msg(t, in, emask);
         check_mrf_consumed(t, &msg);            /* MRF_UNINIT, MRF_STALE; marks bytes consumed */
         if (!dispatch_sfid(t, &msg))            return G4_RESULT_ERROR;
         write_response(t, in, &msg, emask);
         if (msg.eot) { check_eot(t);            return G4_RESULT_EOT; }
      } else {
         int halves = in->compression == COMPRESSED ? 2 : 1;
         for (int h = 0; h < halves; h++) {
            uint16_t emask = evaluate(t, in, h, in->opcode == ELK_OPCODE_SEL ? NO_PMASK : 0);
            g4_vals a, b, r;                     /* up to 16 channels, 64-bit ints or doubles + def/poison bits */
            fetch_src(t, in, 0, h, &a);          /* region gather, type extend, source modifier; GRF_UNINIT */
            if (num_srcs(in) > 1) fetch_src(t, in, 1, h, &b);
            exec_alu(t, in, h, &a, &b, &r);      /* per opcode; implicit accumulator update */
            uint16_t cond = in->cmod ? compute_flags(in, &a, &b, &r) : 0;
            store_dst(t, in, h, &r, emask);      /* convert, saturate, write enabled channels, def/poison,
                                                    MRF writer tracking -> MRF_CLOBBER */
            if (in->cmod) write_flag(t, in, h, cond, emask);
         }
      }
      if (t->env->trace) trace_insn(t, in);
      t->ip = next_ip;
   }
}
```

Values are fetched into a canonical per-channel form (int64 or double plus
flags) so that each ALU opcode is written once; a raw move (same types, no
modifier, no saturate) bypasses it and copies bytes, as the hardware keeps
bit patterns there.

### 7.3 Payload builders and replay

```c
/* g4sim_payload.c */
void g4_build_fs_payload(struct g4_thread *t, const struct g4_fs_dispatch *d);
   /* d: width 8|16, subspan origins[4], pixel mask, dispatch mask, front-facing,
      optional per-pixel depth, CURBE pointer/length, setup registers pointer/length,
      prog_data-derived register numbers from the capture. Fills r0, r1, optional
      r2.., CURBE at dispatch_grf_start_reg(_16), setup data after it; marks exactly
      those registers defined; fills the opaque r0 fields from the noise seed. */
void g4_build_vs_payload(struct g4_thread *t, const struct g4_vs_dispatch *d);
   /* two vertices interleaved, handles in r0.0/r0.1, DMask 0x00ff or 0x000f */
void g4_build_sf_payload(...);  void g4_build_clip_payload(...);      /* tier 3a */
```

Tier 1 replay of a capture (`g4sim_replay.c`):

1. Vertex fetch from `VERT` with `util_format` unpacking, including the
   driver's two extra elements (vertex/instance id, draw parameters).
2. VS threads, two vertices each; URB writes collected into VUE arrays;
   `URB_PROTOCOL` and `VUE_CLIPCODES` checks.
3. Primitive assembly for triangle lists and strips; primitives touching the
   view-volume planes are skipped with `Skip(needs-clip)` at tier 1 (the
   corpus draws stay inside).
4. Setup in C (`g4sim_setup.c`): for each FS input slot of `urb_setup[]`,
   plane coefficients in the layout the FS kernel reads, written to match
   `elk_compile_sf.c` (flat, perspective and linear modes from the SF key in
   the capture). At tier 3a the real SF kernel runs as well and the two
   results are compared, which tests both.
5. Rasterisation (`g4sim_rast.c`): edge functions with the top-left rule on
   8 subpixel bits, 2x2 subspans, pixel and dispatch masks, per-pixel depth
   from the plane, subspans grouped by 2 or 4 in scan order and, for the
   noise run, in shuffled order.
6. FS threads; render-target writes collected into a float/integer image per
   target (no blending at tier 1: tests use opaque writes; a blend-enabled
   draw is `Skip(needs-blend)`), with the kill mask applied; conversion to
   the target format through `util_format` packing.

### 7.4 File list

All under `driver/src/intel/vulkan_gen4/sim/` unless a path is given.

| File | Content | Tier |
|---|---|---|
| `meson.build` | `libg4sim` static library, `g4sim`, `g4sim_vkrun`, tests | 1 |
| `g4sim.h`, `g4sim_private.h` | interfaces and structures of 7.1 | 1 |
| `g4sim_decode.c` | uncompact, pre-decode through `elk_inst_*`, ip table | 0 |
| `g4sim_lint.c` | tier-0 static checks, depth scan | 0 |
| `g4sim_region.c` | operand fetch and store, types, immediates, conversions, saturate | 1 |
| `g4sim_alu.c` | arithmetic, logic, compare, vector, line/pln, accumulator | 1 |
| `g4sim_mask.c` | Evaluate, predication, flags, mask stacks, flow control | 1 |
| `g4sim_exec.c` | the loop of 7.2, compression, SEND dispatch, trace | 1 |
| `g4sim_check.c`, `g4sim_checks.def` | checker table, definedness and poison helpers, MRF tracking, report formatting | 1 |
| `g4sim_quirks.def`, `g4sim_quirks.c` | registry and parsing | 1 |
| `g4sim_sf_math.c` | extended math | 1 |
| `g4sim_sf_dp.c` | render-target write, OWord block read/write, dual block, scratch | 1 (write, scratch), 2 (reads) |
| `g4sim_sf_urb.c` | URB write: none, interleave, transpose; allocate | 1, 3a |
| `g4sim_sf_sampler.c`, `g4sim_texture.c` | message decode; ld, resinfo, software sampler | 2 |
| `g4sim_payload.c` | payload builders | 1, 3a |
| `g4sim_capture_format.h`, `g4sim_capture_read.c` | `.g4c` format (shared with the driver hook) and reader | 1 |
| `g4sim_setup.c`, `g4sim_rast.c`, `g4sim_replay.c` | setup, rasteriser, replay driver | 1 |
| `g4sim_ff.c` | clip test, viewport, depth/stencil, blend, lines and points | 3a |
| `g4sim_main.c` | the `g4sim` command line | 1 |
| `g4sim_vkrun.c` | Vulkan runner | 1 |
| `g4sim_inproc.c` | `libg4sim.so` entry points for the driver | 3b |
| `run-corpus.py`, `gen-corpus.py` | corpus driver and generator | 1 |
| `tests/eu/`, `tests/bugs/`, `tests/shaders/`, `tests/README.md` | corpus | 1 |
| `../g4vk_capture.c` (driver) | capture hook; `G4VK_DEBUG` bits `capture`, `noidivlower`, `nofpowlower` in `../g4vk_stats.c`/`.h` | 1 |
| `toolchain/simtest.sh`, `toolchain/shim-gate.sh`, `toolchain/run.ps1`, `toolchain/build-mesa.sh` | routine step, scripted gate B, `--skip-patches`, hash exclusion | 1 |
| `driver/ci/g4sim-fails.txt` | baseline | 1 |
| `docs/design/eu-simulator.md` | this document, moved into the repository when work starts | - |

### 7.5 Work packages

Packages of one row can be written in parallel once P0 is merged; each owns
its files exclusively.

| Pkg | Owner files | Depends on | Acceptance |
|---|---|---|---|
| **P0** interfaces | `g4sim.h`, `g4sim_private.h`, `g4sim_capture_format.h`, `g4sim_checks.def`, `g4sim_quirks.def`, `meson.build` skeleton, `tests/README.md` (test file grammar) | - | the tree builds with stubs; zero warnings; reviewed by the lead before P1-P4 start |
| **P1** decode + interpreter | `g4sim_decode.c`, `g4sim_region.c`, `g4sim_alu.c`, `g4sim_mask.c`, `g4sim_exec.c`, `tests/eu/` for opcodes | P0 | every `tests/eu` file passes; all 36 `elk/tests/gen4.5/*.asm` decode to the fields the test expects; nesting tests at 16/8 pass and at 17/9 report `MASKSTACK_WRAP` |
| **P2** checkers, quirks, math, lint | `g4sim_check.c`, `g4sim_quirks.c`, `g4sim_sf_math.c`, `g4sim_lint.c`, `tests/eu/` for math and checkers | P0 (stubs of P1 for unit tests) | each checker has one test that fires it and one that does not; scalar-structure test gives channel 0's result per group; `MRF_CLOBBER` fires on the hand-assembled m14 sequence and not on the header fix-up idiom |
| **P3** capture hook | `g4vk_capture.c`, the `G4VK_DEBUG` additions, `g4sim_capture_read.c`, `g4sim info` | P0 | under the shim, `dEQP-VK.api.smoke.triangle` and the hand benchmark write captures that `g4sim info` prints with disassembly; no warnings in `vulkan_gen4`; with the variable unset the hook costs one branch (as `G4VK_PERF`) |
| **P4** runner + corpus tooling | `g4sim_vkrun.c`, `run-corpus.py`, `gen-corpus.py`, `toolchain/simtest.sh`, `toolchain/shim-gate.sh`, `run.ps1`, `build-mesa.sh` changes | P0 | `g4sim_vkrun` renders a test on lavapipe and produces a capture on g4vk under the shim; `-Action simtest` runs end to end with a stub replay; gate B reproducible from one command |
| **P5** shared functions + payload + replay | `g4sim_sf_dp.c` (write, scratch), `g4sim_sf_urb.c`, `g4sim_payload.c`, `g4sim_setup.c`, `g4sim_rast.c`, `g4sim_replay.c`, `g4sim_main.c` | P1, P3 | a constant-colour and a varying-interpolating full-target draw match lavapipe exactly in SIMD8 and SIMD16; `fragcoord-centre` passes |
| **P6** tier-1 acceptance | `tests/bugs/`, `tests/gen/`, `driver/ci/g4sim-fails.txt`, STATUS entry | P1-P5 | **first acceptance, below** |
| **P7** tier 2 | `g4sim_sf_dp.c` (reads), `g4sim_sf_sampler.c`, `g4sim_texture.c`, `SURF`/`SAMP` chunks in the hook | P6 | `m14-mixed-pulls` shader form fails on an unpatched build and passes on the patched one; `vs-ubo-unaligned` fails with `align_vs_ubo_load` disabled; texel-fetch tests match lavapipe exactly |
| **P8** tier 3a | `g4sim_ff.c`, SF/CLIP payloads | P7 | the C setup and the SF kernel agree on the corpus; `clipping.clip_volume`-style hand draws match lavapipe; `pointcoord` passes and fails with the sprite key bit cleared |
| **P9** tier 3b | `g4sim_inproc.c`, driver hooks in `genX_draw_emit.c` and `genX_blt.c`, forced-linear layout under simulation | P8 | `dEQP-VK.glsl.operator.*` and `glsl.builtin.function.*` under shim + simulator give the same verdicts as the last X200s sweep, differences classified |

**First acceptance (P6), all on the host:**

1. `math-scalar-pow`, `math-scalar-idiv`, `math-scalar-imod`: with
   `G4VK_DEBUG=nofpowlower,noidivlower` the replay reports
   `MATH_SCALAR_NONUNIFORM` and the image differs from lavapipe on the pixels
   the STATUS hand test names (odd-x pixels of each subspan carry the even-x
   result; the SIMD16 kernel); with the lowerings on: pass, no checker.
2. `m14-mixed-pulls.g4c` (capture from a build without patch 0002): `g4sim
   lint` and the replay report `MRF_CLOBBER` at the `mov(8) m14, g0` that
   follows `shl(16) m14`; the capture of the same shader from the normal
   build: no report. (`artifacts/m6/m14/fs-before-*.txt` and `fs-after-*.txt`
   hold the reference disassembly.)
3. `discard-in-loop-hang` with the driver's kill lowering bypassed in a
   stored capture: `HANG`; `demote-in-loop-maskstack` likewise:
   `MASKSTACK_AT_EOT`; `nested-loops-36`: refused by the driver, and the
   tier-0 scan of a stored unrefused kernel reports `MASKSTACK_WRAP`.
4. The generated corpus runs with zero results outside the baseline, in
   under 5 minutes.
5. One shader from the corpus is run on the X200s and its read-back matches
   the simulator's image within the test tolerance (the simulator's own
   hardware check; a serial laptop slot of a few minutes).

Stored captures for items 2 and 3 are produced once by experiment builds;
they are the regression fixtures for bugs whose trigger no longer exists in
the normal build.

---

## 8. Sequence and effort

| Step | Packages | Parallel agents |
|---|---|---|
| 1 | P0 | 1 |
| 2 | P1, P2, P3, P4 | 4 |
| 3 | P5 | 1-2 |
| 4 | P6, hardware check | 1 |
| 5 | P7 | 1-2 |
| 6 | P8, then P9 | 1-2 each |

Tier 0 + 1 is about 6000 lines of C and 600 of Python plus the corpus.
Laptop time needed before step 4: none.

---

## 9. Risks and limits

**What the simulator cannot catch**

* GPU hangs and wrong results from fixed-function state: logic ops on
  non-UNORM targets, computed depth into a depth layer other than 0, URB
  fence and unit-state errors, anything in `genX_draw_emit.c` state packing. The
  capture bypasses packed state on purpose.
* Sampler hardware behaviour not yet measured: filtering precision, LOD
  selection, cube seams, border handling, format-specific defects. A quirk
  model only repeats what hardware already showed.
* Cache and ordering effects: texture cache invalidation, render cache
  flushes, relocations, tiling and swizzling, execbuf and fence handling,
  everything between batches.
* Timing, memory pressure, the kernel driver, WSI.
* The CPU compute path (llvmpipe): not EU code.
* Cross-thread EU effects, apart from the one modelled quirk
  (`maskstack_persist`).

**Risks of the simulator itself**

* **It encodes the documentation.** Where the PRM is wrong, a simulator
  written from it agrees with a compiler written from it, and both disagree
  with the hardware. Known weak spots, each to be settled by one small
  hardware probe shader (a single laptop session, results recorded in the
  quirk registry): flag update of disabled channels; int-to-float rounding;
  arithmetic rounding mode (toward zero or nearest); D x D `mul` to a GRF;
  predicate group pseudocode; accumulator contents after masked writes; math
  special cases including pow(0, 0) and division by zero; whether the mask
  stack is really reset at dispatch on the GM45 (the M6 demote observation
  says it may not be, the PRM says DevBW/DevCL only); the size of the
  SEND's implied move (quirk `implied_move_region`, PRM V4 2.6.7 against
  14.2.44: one whole register, or only the post_dest region). Indirect
  evidence for the whole register: elk's (and crocus') SIMD8 render-target
  write sends its header as `send(8) ... g0<8,8,1>UW`, 8 words, while the
  header's FFTID lies beyond them. Probe: a SIMD8 FS that first writes
  dwords 4-7 of m(n) with other values (`mov(4) m1.4<1>UD`), then sends
  the EOT render-target write with that implied move; whole register: the
  draw completes with the expected image; region only: the thread frees a
  wrong FFTID (a hang or lost thread is expected, so run it with the hang
  watchdog of `hw-group.sh`).
* **Reconstructed tables.** Many bit layouts in this document come from
  column-scrambled text ([PRM-recon]). An implementer coding from the tag
  without re-reading the PDF page builds on sand. The cross-check for
  payload and message layouts is always the elk code that produces or
  consumes them; where PRM and elk disagree, elk is what the hardware has
  been running, and the disagreement is recorded.
* **Shared decode.** Decoding through `elk_inst.h` hides an encoding bug
  common to encoder and decoder. Accepted: field positions have run on
  hardware for years; semantics are implemented independently.
* **False confidence from a too-exact host.** libm is more precise than the
  math function, and host float arithmetic rounds differently. `math_fuzz`
  and `fp_round_toward_zero` exist to expose shaders that depend on it; the
  default tolerances must not be tightened to the simulator's own precision.
* **Oracle mismatch.** lavapipe is not the GM45. Texture filtering and
  derivative-dependent results need wide tolerances or are excluded; a
  lavapipe bug shows up as a simulator failure and needs triage.
* **Checker noise.** `MRF_CLOBBER` and `CMP_HIGH_BITS` rest on heuristics
  about elk's idioms; expect allow-list entries in the first runs over dEQP
  captures. A checker that needs more than a handful is redesigned, not
  silenced.
* **Capture fidelity.** The replay trusts the prog_data and unit-state
  summary in the capture. A bug in how the driver packs those into hardware
  state is invisible. Tier 3b can add a decode of the real unit state from
  the batch (the `INTEL_DEBUG=bat` decoder exists) as a cross-check.
* **Scope creep.** Tier 3 is a software GM45. It stops at what the test
  suites need; each added fixed-function feature needs a test that fails
  without it.
* **Maintenance.** The capture format follows prog_data; a Mesa pin update
  can change it. The format carries a version and the driver build hash; old
  fixtures are regenerated, the stored binary fixtures re-captured from
  their experiment builds (recipe in `tests/README.md`).

**Open questions for the owner**

1. Is committing one small binary capture fixture acceptable, or should the
   m14 fixture be stored as assembly for `elk_asm` (needs a check that the
   `INTEL_DEBUG=fs` dump re-assembles)?
2. May `sim/` be excluded from the driver hash in `build-mesa.sh`?
3. Are the experiment switches `noidivlower`/`nofpowlower` acceptable in the
   shipped driver, or should they exist only in a `-DG4VK_EXPERIMENT` build?
4. One laptop session for the probe shaders listed under "It encodes the
   documentation": before P6 or after?

---

## 10. Rulings and corrections

Added with work package P0 (interfaces, 2026-11-25). The sections above are
the design as written; where this section disagrees, this section holds.
The P0 contract (`driver/src/intel/vulkan_gen4/sim/g4sim.h`,
`g4sim_private.h`, `g4sim_capture_format.h`, `g4sim_checks.def`,
`g4sim_quirks.def`, `tests/README.md`) follows this section.

### 10.1 Rulings on the open questions

1. Regression fixtures for kernels the normal build no longer produces are
   stored as elk_asm text where the assembler round-trips them, otherwise as
   a small binary `.g4c` (grammar: `tests/README.md` section 5).
2. `sim/` is excluded from the driver hash in `build-mesa.sh` (P4 makes the
   change). Exception found in P0: `sim/g4sim_capture_format.h` is compiled
   into the driver by the capture hook and stays in the hash.
3. `capture`, `noidivlower`, `nofpowlower` are ordinary `G4VK_DEBUG` bits
   of the shipped driver: bits 9, 10, 11 (bits 0-3 and 8 are taken).
4. The hardware probe session comes after tier-1 acceptance (P6).

### 10.2 Corrections from the cross-check against elk and the PRM

Every `[PRM-recon]` element that went into the P0 headers was compared with
the elk definitions at the pinned commit (`elk_inst.h`, `elk_eu_defines.h`,
`elk_reg.h`, `elk_eu.c`, `elk_eu_compact.c`, `elk_eu_emit.c`) and, where elk
has no definition, re-read in the PRM text.

Confirmed (no change): the DW0 fields of 3.2 other than bit 28; the SEND
descriptor of 3.2 (EOT 127, SFID 123:120, mlen 119:116, rlen 115:112,
function control 111:96; `elk_inst_send_desc` returns bits 119:96, without
SFID and EOT); the SFID numbers of 3.8 (`enum elk_message_target`); the
extended math descriptor (`elk_inst_math_msg_*`: data type 7, saturate 6,
precision 5, signed 4, function 3:0; function codes `ELK_MATH_FUNCTION_*`);
the render-target write fields (`rt_last` bit 11, `rt_message_type` 10:8,
`dp_write_msg_type` 14:12 = 4, `ELK_DATAPORT_RENDER_TARGET_WRITE_*`); the
URB write fields (`urb_complete` 15, `urb_used` 14, `urb_allocate` 13,
`urb_swizzle_control` 11:10, `urb_global_offset` 9:4, `urb_opcode` 3:0);
the G45 data port read fields (`dp_read_target_cache` 15:14,
`dp_read_msg_type` 13:11 with `G45_DATAPORT_READ_MESSAGE_*` 0 OWord block,
2 OWord dual block, 6 DWord scattered, `dp_read_msg_control` 10:8); the
sampler fields on G45 (`sampler_msg_type` 15:12, four bits, sampler 11:8,
binding table index 7:0; no SIMD-mode field before Gen5, the return-format
field exists on the 965 only); every opcode number of 3.6 (`opcode_descs`
in `elk_eu.c`; `endif` is 37 = 0x25, `nenop` 125 is G45-only, `pln` G45+);
the jump-count fields (`elk_inst_gfx4_jump_count` 111:96,
`elk_inst_gfx4_pop_count` 115:112, units of 16-byte instructions on G45,
`elk_jump_scale` = 1); `jmpi` relative to the next instruction
(`elk_eu_emit.c` `elk_land_fwd_jump`: count = target - jmpi - 1); sr0.1
holding DMask (`elk_fs_generator.cpp:257-260`); `FlagSubRegNum` at bit 89.
cr0.0 bits 0 (FP mode), 1 (accumulator disable) and 2 (single program flow)
were re-read in V4 L16484-16700: the field descriptions appear in the order
FPMode, Accumulator Disable, SPF from the bottom of the table, consistent
with the design, but the text is still column-scrambled and elk has no
definition to compare against.

Corrections:

| # | Section | Design | Correct | Source |
|---|---|---|---|---|
| C1 | 3.2 | DW0 bit 28 not listed | bit 28 is **MaskCtrlEx** on G45 (`elk_inst_mask_control_ex`, also in the compacted form, bit 23). `[MaskCtrlEx, MaskCtrl]`: 00 normal, 01 NoMask, 1x reserved. The interpreter stops with `UNIMPLEMENTED` on 1x | `elk_inst.h:164`, `elk_eu_compact.c:1137`; PRM V4 L20588-20591, L20776-20789 |
| C2 | 3.5, 3.9 | single program flow: push/pop inhibited, "SF and CLIP kernels run with it" [RECALLED] | Only the **CLIP** kernel is compiled with `single_program_flow` (`elk_compile_clip.c:26`); the driver sets the SPF bit only in CLIP_STATE (`genX_draw_emit.c` emit_clip_unit). In SPF mode elk emits **no if/else/endif/do/while**: they become predicated `add ip, ip, imm` with a byte offset relative to the address of the `add` itself (IF: `(-f0) add ip, ip, (else - if + 1) * 16`, ELSE: `add ip, ip, (endif - else) * 16`, WHILE: `add ip, ip, (do - while) * 16`). The interpreter must therefore implement ARF `ip` as a source (reads the current instruction's IP) and as an ALU destination (sets the next IP, no further increment). Compaction adjusts these immediates (`elk_eu_compact.c:1704-1720`) | `elk_eu_emit.c` `convert_IF_ELSE_to_ADD`, `elk_WHILE`, `elk_DO` |
| C3 | 3.5 | not stated | A non-SPF `if` on Gen4 carries Thread Control = Switch (`ELK_THREAD_SWITCH`); the interpreter ignores thread control | `elk_eu_emit.c:1176` |
| C4 | 3.2, 4 | `nenop` pads | `nenop` pads before an uncompacted instruction to reach 16-byte alignment; the padding at the **end** of a program is a compacted `nop` | `elk_eu_compact.c:1622`, `:1736-1742` |
| C5 | 2.2, 6.5 | 36 `tests/gen4.5/*.asm` | **30** files (add, and, asr, break, cmp, cont, do, dp2, dp3, dp4, dph, else, endif, frc, if, iff, jmpi, mach, mov, mul, not, or, pln, rndd, sel, send, shl, shr, while, xor) | `src/intel/compiler/elk/tests/gen4.5/` |
| C6 | 6.2 | KERN carries `total_grf` for every stage | `struct elk_fs_prog_data` has no `total_grf`; the FS register count is `reg_blocks_8` / `reg_blocks_16` (elk-encoded blocks of 16), and the driver programs only Kernel Start Pointer 0 (`elk_fs_prog_data_reg_blocks(fs, wm, 0)`) | `elk_compiler.h` `struct elk_fs_prog_data`; `genX_draw_emit.c` emit_wm_unit |
| C7 | 7.1 | `uint32_t cr0[3], sr0[2]` | cr0 has four subregisters (cr0.3 reserved), sr0 at least four (`elk_vmask_reg()` is sr0.3): `cr0[4], sr0[4]` | PRM V4 11.3.4.11; `elk_reg.h:983-986` |
| C8 | 7.1 | `acc_i[2][8]` | word-typed SIMD16 instructions are not compressed and use 16 accumulator channels: `[2][16]` | PRM V4 11.3.4.5 (W/UW 33-bit channels) |
| C9 | 7.1 | `mrf_writer_ip` "0 = consumed" | IP 0 is a valid instruction: sentinel `G4_MRF_NO_WRITER` (UINT32_MAX) | `g4sim.h` `struct g4_mrf_track` |
| C10 | 7.1 | `g4_insn.opcode` holds the 3.6 numbers | `elk_inst_opcode()` returns `enum elk_opcode` (IR numbering, not the hardware one); the hardware number is kept as `hw_opcode` | `elk_isa_info.h` `elk_opcode_decode` |
| C11 | 3.8 | data port write descriptor: type and control only | bit 15 is **Send Write Commit** on G45 (`elk_inst_dp_write_commit`); a write with it set returns one register | `elk_inst.h:565-570` |
| C12 | 3.9, 6.2 | floating-point mode not stated per stage | CLIP and SF run in ALT mode (driver: `FLOATING_POINT_MODE_Alternate`), VS and FS per `prog_data->use_alt_mode`; the UNIT chunk carries it | `genX_draw_emit.c` emit_vs_unit, emit_clip_unit, emit_sf_unit, emit_wm_unit |
| C13 | 6.4 | `vs: fullscreen   # built-in ...` | the test grammar has no end-of-line comments (`origin:` values contain `#`); comments are whole lines | `tests/README.md` section 2 |
| C14 | 6.1 | the hash exclusion covers all of `sim/` | `sim/g4sim_capture_format.h` stays in the hash (ruling 2) | this section |

Also changed in the contract against 7.1, without a source conflict: the
report sink takes a `struct g4_report_event`; `g4_report()` takes the kernel
for static (lint) reports; shared functions return `enum g4_status`; the
definedness and poison shadows are `uint32_t` byte masks per register
instead of `g4_reg`; a `CMP_HIGH_BITS` taint shadow, flag/accumulator
definedness and the per-byte MRF tracking are explicit fields.

Toolchain finding: `toolchain/run.ps1` started the build container without
a memory cap although `CLAUDE.md` requires one; P0 added `-Memory` (default
6g) and made `default_jobs` follow the cgroup limit.
