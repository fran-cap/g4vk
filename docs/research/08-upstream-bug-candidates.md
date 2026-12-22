# 08 - Upstream bug candidates exposed by g4vk

Status: candidate list, not a set of bug reports. Nothing in this document has
been posted anywhere.

The final, per-project list for the owner (with the patches in
`driver/patches/`, the CTS waiver families and the disclosure rules) is
`docs/upstream-candidates.md` (2026-11-28). This file stays the evidence
behind its Mesa and kernel entries, cited there as "08 #n".

## Read this first

* This list was produced by an AI-assisted review of the g4vk notes, the driver
  sources and the upstream sources. It is input for the human owner of the
  project, who has to evaluate each item, reproduce it on hardware **without
  g4vk**, and write any report or patch personally.
* Mesa does not accept AI-authored merge requests or issues. A Mesa submission
  therefore has to be the owner's own analysis, reproducer and patch text; this
  document may serve as a pointer to where to look, not as the text to submit.
* The Linux kernel requires disclosure of tool assistance and a human
  `Signed-off-by` from someone who takes responsibility for the change. A kernel
  submission needs the owner's own testing on the hardware and that disclosure.
* Upstream will not accept "a private Vulkan driver hits it". Every candidate
  below names a reproducer that uses only upstream components (crocus + piglit
  / dEQP-GLES, an IGT test, or plain code inspection for dead code).
* Evidence classes used below:
  * **CONFIRMED in source**: the defect is visible by reading current upstream
    code; where a hardware effect is claimed, the hardware evidence is listed
    separately.
  * **PLAUSIBLE**: source and a g4vk hardware observation point the same way,
    but a link in the chain is unverified.
  * **NOT A BUG / OURS**: upstream behaves as designed; the problem was a
    misuse or an unsupported use on the g4vk side.
  * **UNVERIFIED**: could not be checked from this machine; stated instead of
    guessed.

### What was compared

| Tree | Revision | How |
|---|---|---|
| Pinned Mesa | `third_party/mesa`, 27.0-devel, `bb986060e010` | local files |
| Mesa main | `bb59ce45785e` (2026-11-24) | shallow sparse clone of gitlab.freedesktop.org/mesa/mesa |
| Linux mainline | `8d7fe9885c62`, 7.4-rc4 | shallow sparse clone, `drivers/gpu/drm/i915` |
| Linux v6.8 | tag `v6.8` (the laptop runs 6.8.12) | four i915 files fetched individually |

`src/intel/compiler/elk`, `src/gallium/drivers/crocus` and `src/intel/isl` are
**byte-identical** between the pinned commit and Mesa main, so every elk /
crocus / isl line number below is valid for both. llvmpipe and gallivm differ
in a few unrelated files.

Duplicate search: web search only. The Mesa GitLab issue tracker blocks
automated fetches (noted earlier in `01-prior-art.md`), so "no existing report
found" below means "not found by web search" and is UNVERIFIED against the
tracker itself. The owner should search the tracker by hand before filing.

Hardware manuals quoted: `reference/intel-prm-g45/Vol_4_G45_subsystem.pdf`
(text extracted with pdftotext).

## Ranked table

| # | Candidate | Component | Status | Confidence | Upstreamable? |
|---|---|---|---|---|---|
| 1 | Two-operand extended math (POW, INT DIV/REM) sent in *scalar* mode when the first operand is a uniform: wrong result for 3 of 4 pixels of a subspan | elk (Gen4/5 FS) | CONFIRMED in source + PRM; hardware symptom on GM45 matches | high | yes: piglit shader_test on crocus G45/ILK |
| 2 | URB_FENCE cacheline padding is dead code (byte count tested with a dword-count mask) and, if it ran, would pad by the wrong amount | crocus (Gen4/5) | CONFIRMED in source; hardware effect UNVERIFIED | high (code), unknown (visible effect) | yes: code-inspection patch |
| 3 | `clip_halfz` (GL_ARB/EXT_clip_control ZERO_TO_ONE): fixed-function clip test in D3D mode, CLIP kernel still clips at z = -w | crocus + elk CLIP kernel (Gen4/5) | CONFIRMED in source; matches an entry in crocus' own CI fails list; g4vk hardware fix works | medium-high | yes: dEQP-GLES2 case already in crocus CI expectations |
| 4 | `has_bit6_swizzle()` asserts `tiling_mode == X` although i915 silently returns `TILING_NONE` when the swizzle is unknown (L-shaped memory) | Mesa intel/dev (+ crocus on such machines) | CONFIRMED in source on both sides; needs an L-shaped Gen4 machine | medium | yes, if reproduced with mismatched DIMMs |
| 5 | vec4 `load_ubo` with a non-constant offset ignores the offset's position inside the 16-byte vec4 | elk vec4 (VS, Gen4-7) | PLAUSIBLE: source + g4vk measurement; reachability from GL UNVERIFIED | medium-low | yes, if a GL reproducer fails |
| 6 | No texture-cache invalidation on G4X/ILK for render-to-texture and texture barriers (PIPE_CONTROL with Write Cache Flush only) | crocus (Gen4.5/5); related comment in i915 | PLAUSIBLE: source + g4vk measurement of a different path | medium-low | only with a GL reproducer |
| 7 | Shadow compare (`sample_c`) on array surfaces is emitted unguarded on Gen4; on GM45 it hangs the GPU | elk / crocus (Gen4) | PLAUSIBLE: source + g4vk hang; GL reachability via EXT_texture_array UNVERIFIED | medium | yes, if `shadow2DArray` hangs crocus on GM45 |
| 8 | `textureSize` single-layer fix-up clamps only component 2; a 1D array with one layer reports 0 layers | elk (Gen4-6) | PLAUSIBLE: source + g4vk measurement on Gen4.5; GL-visible only on Gen6 | low-medium | needs Sandybridge hardware |
| 9 | compute-to-MRF hoists a varying-pull offset into m14 above a uniform pull that reuses m14 (uniform pull gets its MRF only after the pass has run): one pull goes out with another pull's offsets | elk (Gen4-6 FS) | CONFIRMED in source; clobber visible in a GM45 `INTEL_DEBUG=fs` dump; intermittency of the test unexplained | medium-high | yes, once a GL shader_test on crocus shows it |
| 10 | `*ERROR* failed to set rcs0 head to zero` logged on every hang reset on GM45 | i915 ring submission | CONFIRMED in a g4vk hang log on 6.8.12; code changed in mainline since | low | re-test on a current kernel first |
| 13 | Gen4/5 jump fields (16 bits) truncated without a diagnostic for kernels over 32767 instructions; compaction then reads outside `compacted_counts[]` | elk (Gen4/5, all stages) | CONFIRMED in source and generated code; GPU hang on GM45 | high | yes: piglit shader_test with a large indexed local array |
| 11 | crocus G41 CI expectations (`vertex.texturecubelod`, cube mipmap/filtering) match g4vk hardware measurements | crocus / hardware | KNOWN, root cause unknown | n/a | no patch; supporting data only |
| - | Leads 4, 5, 6, 8, logic op, cube REPEAT, `cliprects_ptr`, elk asserts on Gen7-only opcodes | various | NOT A BUG / OURS | high | no |
| - | Hard machine freeze during `draw.renderpass.*` | i915 / platform | UNVERIFIED, no concrete lead | - | no |

Mapping from the ten leads handed over: lead 1 -> #2, lead 2 -> #1, lead 3 ->
#9 (root-caused from the driver agent's dump), lead 4/5/6/8 -> "Not a bug / ours", lead 7 -> #6, lead 9 -> #7 (shadow) and
"ours" (logic op), lead 10 -> #10 and "ours" (cliprects). Candidates #3, #4,
#5, #8 and #11 are additional findings.

---

## 1. elk: POW / integer division run in scalar mode when the first operand is a uniform (Gen4/5 FS)

**Status: CONFIRMED in source and against the G45 PRM. Hardware symptom
recorded by g4vk matches the PRM's description exactly.**

### What happens

* `elk_gfx4_math()` chooses the math message's data type from the SEND's
  source operand only:
  `src/intel/compiler/elk/elk_eu_emit.c:1799-1830`, in particular
  `:1809-1813` (`has_scalar_region(src)` -> `ELK_MATH_DATA_SCALAR`), with
  `ELK_MATH_DATA_VECTOR 0` / `ELK_MATH_DATA_SCALAR 1` at
  `elk_eu_defines.h:794-795`.
* For the two-operand functions, `lower_math_logical_send()`
  (`elk_lower_logical_sends.cpp:1549-1576`) leaves one operand as the SEND
  source (POW: the base; INT DIV/REM: the denominator, as the PRM requires)
  and moves the other one to `m3` with a separate MOV.
* A push-constant uniform reaches the generator as a scalar region `<0;1,0>`:
  `assign_curb_setup` maps UNIFORM to `elk_vec1_grf(...)`
  (`elk_fs.cpp:1254`). Copy propagation is allowed to put it there: the
  restriction for math is Gen6-only (`elk_fs_copy_propagation.cpp:731-736`),
  and `can_take_stride()` says in so many words "Pre-SNB, math instructions
  are sends, so the sources are moved to MRF's and there are no restrictions"
  (`elk_fs_copy_propagation.cpp:600-624`). Constant operands promoted by
  `elk_fs_combine_constants.cpp` (`:1211-1222`, `reg.stride = 0` at `:1437`,
  `:1534`, `:1630`) end up the same way.
* So `pow(uniform, varying)` and `varying / uniform`, `varying % uniform` are
  sent with Source Structure = scalar while the operand in `m3` is a real
  per-pixel vector.
* G45 PRM Vol 4, Extended Math message descriptor, "Source Structure":
  "If this bit is set, EM performs the math function on a 4-channel group
  basis. If any of the 4 channels within a group is enabled, the data on the
  first channel (channel 0) is used as the input. The result is broadcasted to
  all enabled channels within the group." Section 6.1.1.2 repeats it (two
  inputs, channels 0 and 4).
* In the FS a 4-channel group is one 2x2 subspan. The result of the upper-left
  pixel is therefore written to all four pixels.

### Hardware evidence (g4vk, GM45)

`driver/STATUS.md` (Graphics, "Shader stages") and
`driver/src/intel/vulkan_gen4/g4vk_shader.c:1168-1177`: `value %
pushC.bufferSize` in a fragment shader gave "every odd-x pixel wrong". With a
value that depends on x only, "upper-left pixel's result for the whole 2x2
subspan" is exactly "odd-x pixels wrong, odd-y pixels right". The note there
blames the operand order; the operand order is correct per the PRM (Operand0 =
denominator, `Vol_4` "M0.5 ... For the INT DIV functions, this operand is the
denominator"). See Part A, item 1.

### Scope

* Gen4, G4X and Ironlake (every `devinfo->ver < 6` user of `elk_gfx4_math`
  from the FS generator, `elk_fs_generator.cpp:1853-1867`).
* GL-visible: `pow(u, v)` with a uniform base needs only GLSL 1.10. The usual
  specular form `pow(v, u)` is unaffected (the varying is the SEND source, the
  uniform is replicated into `m3` by a MOV), which is a plausible reason this
  went unnoticed.
* Unary functions with a uniform operand are unaffected (the single input is
  genuinely uniform).
* The vec4 backend (`elk_vec4_generator.cpp:16-80`) passes Align16 vec4
  regions, which do not match `has_scalar_region`: UNVERIFIED, believed
  unaffected.
* History: the old `brw_math()` took the data type as an explicit argument and
  the FS passed `BRW_MATH_DATA_VECTOR`; which commit replaced that with the
  `has_scalar_region` inference is UNVERIFIED (not looked up).

### Fix sketch

Either of:

* give `elk_gfx4_math()` an explicit data-type argument again; the FS generator
  passes `ELK_MATH_DATA_VECTOR`, `elk_compile_sf.c` (`invert_det`, `:332`,
  `:620`) and `elk_eu_util.c:17` keep scalar; or
* in `lower_math_logical_send()`, when `inst->sources > 1` and the operand that
  stays as the SEND source is not a full-width vector (UNIFORM, IMM, stride 0),
  copy it to a temporary VGRF first.

The first is smaller and also removes the trap for future callers.

### Reproducer without g4vk

piglit `shader_runner` on crocus, GM45 or Ironlake, GLSL 1.10:

```
[require]
GLSL >= 1.10

[vertex shader passthrough]

[fragment shader]
uniform float base;
void main()
{
    float e = mod(floor(gl_FragCoord.x), 2.0);   /* 0 on even x, 1 on odd x */
    gl_FragColor = vec4(pow(base, e), 0.0, 0.0, 1.0);
}

[test]
uniform float base 0.5
draw rect -1 -1 2 2
probe rgba 10 10 1.0 0.0 0.0 1.0
probe rgba 11 10 0.5 0.0 0.0 1.0
```

Expected with the bug: the second probe reads 1.0. An integer variant
(`int(gl_FragCoord.x) / n` with `uniform int n`) is the second half of the
test if the frontend keeps the integer division.

### Existing reports

None found by web search. Related history that turned up: the 2011 commit that
swapped the INT DIV operands for pre-Gen6, and a 2016 patch + revert about
scalar source regions on **SNB** MATH instructions (mesa-dev 2016-May/118659,
2016-June/119397). Neither covers the Gen4/5 descriptor bit.

### What a human has to do

Run the shader_test on the X200s with stock crocus; if it fails as predicted,
write the piglit test and the elk patch personally, cite the PRM section, and
submit both (piglit MR first or together with the Mesa MR).

---

## 2. crocus: URB_FENCE cacheline padding never runs

**Status: CONFIRMED in source (dead code plus wrong pad amount). Hardware
effect UNVERIFIED.**

`src/gallium/drivers/crocus/crocus_state.c:813-822`:

```c
   /* erratum: URB_FENCE must not cross a 64byte cacheline */
   if ((crocus_batch_bytes_used(batch) & 15) > 12) {
      int pad = 16 - (crocus_batch_bytes_used(batch) & 15);
      do {
         *(uint32_t *)batch->command.map_next = 0;
         batch->command.map_next += sizeof(uint32_t);
      } while (--pad);
   }
```

* `crocus_batch_bytes_used()` returns **bytes**
  (`crocus_batch.h:218-221`), always a multiple of 4, so `& 15` is one of 0, 4,
  8, 12 and `> 12` is never true. The i965 original applied `& 15` to a
  **dword** count (16 dwords = one cacheline).
* If the condition were true, `pad` would be a byte remainder used as a dword
  count.
* The padding writes through `map_next` without
  `crocus_require_command_space()`; the three-dword command is emitted
  afterwards with `crocus_batch_emit()`, which may wrap.
* G45 PRM Vol 1a 3.4.1 note 5 (cited in `07-gen4-workarounds-catalogue.md`
  A1) states the rule; the i965 commit that added the workaround names
  Broadwater ("i965: Handle URB_FENCE erratum for Broadwater", mesa-commit
  2011-March/029426). Whether GM45 silicon misbehaves is not known; g4vk has
  always padded, so it has no failing observation.

Fix sketch:

```c
   const unsigned used = crocus_batch_bytes_used(batch);
   if ((used & 63) > 64 - 3 * 4) {
      const unsigned pad = (64 - (used & 63)) / 4;
      uint32_t *noop = crocus_get_command_space(batch, pad * 4);
      memset(noop, 0, pad * 4);                 /* MI_NOOP */
   }
```

with the space for padding plus command required in one call so that a batch
wrap cannot separate them (after a wrap the offset is 0 and no padding is
needed). g4vk's version is `genX_draw_emit.c` emit_urb_fence.

Reproducer: none needed for a dead-code fix; the argument is arithmetic. A
hardware demonstration would need a 965 (Broadwater/Crestline) where the
erratum is documented.

Existing reports: none found.

Human steps: confirm the arithmetic, write the patch, state plainly in the MR
that it is by inspection and untested on affected silicon unless a 965 is
available.

---

## 3. crocus / elk CLIP kernel: `clip_halfz` on Gen4/5

**Status: CONFIRMED in source. Matches a documented crocus CI failure. g4vk
runs the corrected configuration on GM45.**

* crocus programs `CLIP_STATE.APIMode = APIMODE_D3D` when the rasterizer has
  `clip_halfz` (`crocus_state.c:2118`, `:6716`), so the fixed-function clip
  test flags z < 0.
* The Gen4/5 CLIP kernel's near plane is z + w >= 0 in both of its sources:
  the immediate table `elk_clip_init_planes()`
  (`src/intel/compiler/elk/elk_clip_util.c:35-48`, plane 1 =
  `make_plane_ud(0, 0, 1, 1)` at `:41`) and the CURBE table crocus uploads
  when user clip planes exist (`crocus_state.c:954-961`, `{ 0, 0, 1, 1 }`).
  `struct elk_clip_prog_key` has no clip-space-Z field.
* Result: a primitive crossing z = 0 is sent to the kernel, which clips it at
  z = -w and passes vertices with -w < z < 0 through.
* crocus' own expectations file lists
  `dEQP-GLES2.functional.clip_control.depth_mode_zero_to_one,Fail` with the
  comment "Missing the red triangle"
  (`src/gallium/drivers/crocus/ci/crocus-g41-fails.txt:1-2`). That this entry
  is caused by the mismatch above is UNVERIFIED; it is the obvious suspect.
* g4vk uses D3D mode with the six view-volume planes supplied through CURBE
  and the near plane `(0, 0, 1, 0)` (`driver/STATUS.md`, "Depth convention");
  `clipping.clip_volume.*` passes and a hand test matched the Vulkan clip
  volume at every pixel (STATUS, Verification at M4). That is the hardware
  evidence that the corrected plane works on GM45.

Fix sketch: add a `clip_halfz` bit to `elk_clip_prog_key`; in
`elk_clip_init_planes()` emit `make_plane_ud(0, 0, 1, 0)` for plane 1 when it
is set; in crocus select a second `fixed_plane` table with `{ 0, 0, 1, 0 }`
and include the bit in the clip key (`crocus_state.c` near `:954` and the clip
program key setup in `crocus_program.c`).

Reproducer: `dEQP-GLES2.functional.clip_control.depth_mode_zero_to_one` on
crocus G45; piglit `arb_clip_control-*` tests as a cross-check.

Existing reports: none found beyond the CI expectation itself.

Human steps: run the dEQP case on the X200s with stock crocus to confirm the
failure, write the patch, re-run, and remove the expectation line in the same
MR.

---

## 4. Mesa `has_bit6_swizzle()` versus i915 "unknown swizzle" (L-shaped memory)

**Status: CONFIRMED in source on both sides. Not observed on the X200s (see
Part A item 3).**

* Kernel: on Gen4 with "L-shaped memory aka modified enhanced addressing" the
  swizzle is `I915_BIT_6_SWIZZLE_UNKNOWN`
  (`drivers/gpu/drm/i915/gt/intel_ggtt_fencing.c:709-714`, mainline), and
  `SET_TILING` then silently turns the request into `I915_TILING_NONE`:
  "If we can't handle the swizzling, make it untiled."
  (`gem/i915_gem_tiling.c:393-398`).
* Mesa: `has_bit6_swizzle()` sets X tiling on a probe BO, reads it back and
  does `assert(get_tiling.tiling_mode == I915_TILING_X)`
  (`src/intel/dev/i915/intel_device_info.c:329-372`, assert at `:368`).
* On such a machine an assert-enabled Mesa aborts while creating the screen;
  a release build reports "no swizzle". crocus then allocates BOs whose kernel
  tiling is NONE (`crocus_bufmgr.c:1186-1215` stores what the kernel
  returned) while ISL still lays the surface out X-tiled, and on Gen4 it maps
  tiled surfaces directly through the GTT expecting the fence to detile
  (`crocus_resource.c:1654-1661`). Whether rendering is then corrupt is
  UNVERIFIED; the code path strongly suggests it.

Fix sketch: in `has_bit6_swizzle()` treat a returned `TILING_NONE` as "cannot
use fenced tiling" and report it (a new `devinfo` bit or, minimally, drop the
assert and return true so CPU detiling stays off); in crocus refuse or fall
back when `bo->tiling_mode` differs from the requested mode.

Reproducer: a Gen4 mobile machine (965GM/GM45) with asymmetric DIMMs so that
`/sys/kernel/debug/dri/0/i915_swizzle_info` reports "unknown"; then `glxinfo`
with a debug-build crocus (assert), and a texture upload/readback piglit test
with a release build.

Existing reports: Mesa issue #5093 ("Crocus on GM45: texture corruption...",
2021) concerned Gen4 swizzling and was fixed; whether it covered this case is
UNVERIFIED (tracker not readable from here).

Human steps: decide whether refitting the X200s with mismatched DIMMs is worth
it; without a reproduction this is a by-inspection report at most.

---

## 5. elk vec4: `load_ubo` at a non-constant offset drops the component

**Status: PLAUSIBLE. Source is clear; whether GL frontends can produce the
triggering NIR is UNVERIFIED.**

`src/intel/compiler/elk/elk_vec4_nir.cpp:639-705`: for a constant offset the
load is aligned down to 16 bytes and the swizzle is advanced by
`load_offset % 16 / type_size` (`:697-704`). For a non-constant offset the
offset register is passed as is (`:662-666`) and the swizzle stays at
`elk_swizzle_for_size(num_components)`. On Gen6 the generator shifts the
offset right by 4 (`elk_vec4_generator.cpp:1268-1277`), discarding the low
bits; on Gen4/5 the byte offset goes into the OWord dual block read
(`:1278-1282`).

Hardware evidence: g4vk measured on GM45 that "a dword at offset 4k+1 read
dword 4k" in a vertex shader and works around it by loading the two aligned
vec4s and selecting components (`g4vk_nir_lower.c:765-790`,
`align_vs_ubo_load`; STATUS, "Uniform buffers").

Why it may be unreachable from GL: default-block uniforms are laid out one
vec4 slot per member, so dynamic offsets there are 16-byte multiples. A real
UBO with a struct array (`struct S { float a; float b; }; uniform B { S s[4];
};` and `s[i].b`) gives offset `16*i + 4`; whether the offset reaches elk in
that folded form or split in a way that hides the problem was not traced.

Fix sketch: handle the non-constant case like the constant one requires -
either require `align_mul >= 16 && align_offset == 0` and add `align_offset /
type_size` to the swizzle from the intrinsic's alignment info, or run
`nir_lower_ubo_vec4` (exists in `src/compiler/nir`, unused by elk) for vec4
stages.

Reproducer: piglit shader_test with the struct-array UBO above, index from a
uniform int, in a **vertex** shader, on crocus Gen6/Gen7 (GLSL 1.40) and, if
`GL_ARB_uniform_buffer_object` is exposed there, on GM45.

Existing reports: none found.

Human steps: write the shader_test first. If it passes on crocus, this item is
"ours" (a consequence of the offsets g4vk's own lowering produces) and should
be dropped.

---

## 6. crocus G4X/ILK: no sampler-cache invalidation after render-to-texture

**Status: PLAUSIBLE. The crocus code is as described; the hardware need is
inferred from a g4vk measurement on a different path.**

* Within a batch, crocus' cache tracker calls
  `crocus_flush_depth_and_render_caches()` (`crocus_resolve.c:413-432`), which
  below Gen6 is `crocus_emit_mi_flush()` = one PIPE_CONTROL with
  `PIPE_CONTROL_RENDER_TARGET_FLUSH` only (`crocus_pipe_control.c:210-225`).
  `crocus_texture_barrier()` does the same (`:301-306`).
  `TextureCacheFlushEnable` is wired up for G4X/ILK
  (`crocus_state.c:8913-8917`) but is only requested by the buffer "history"
  flush (`crocus_resource.c:1758-1778`, buffers only, `:1789`) and one blit
  path (`crocus_blit.c:342`).
* i915's Gen4 flush comment says the sampler cache "is always flushed on 965"
  by MI_FLUSH (`gt/gen2_engine_cs.c:52-56`); on G4X/ILK the kernel adds
  `MI_INVALIDATE_ISP` (`:69-73`).
* g4vk measured on GM45 that sampler reads returned stale data left by an
  earlier batch at the same graphics address until a PIPE_CONTROL with Texture
  Cache Flush Enable was added (`genX_emit.h:115-132`; tests
  `memory.pipeline_barrier.graphics.host_write_uniform_buffer.*` and
  `glsl.struct.uniform.struct_array_dynamic_index_fragment`). Both cases are
  CPU-written **buffers** read through the sampler by an FS pull-constant
  load, across batches - the one case crocus does cover with its history
  flush.

So the g4vk observation supports "MI_FLUSH does not invalidate the sampler
cache on G4X", which would make crocus' render-to-texture path (and the kernel
comment for G4X) wrong, but it does not show a GL failure, and 2D texture
reuse may behave differently from repeated reads of one buffer address.
Fifteen years of GL compositors on GM45 argue against a gross problem.

Fix sketch (if reproduced): add `PIPE_CONTROL_TEXTURE_CACHE_INVALIDATE` to the
flags in `crocus_emit_mi_flush()` for `verx10 == 45 || ver == 5`.

Reproducer: on crocus GM45, piglit FBO tests that render to a texture and
sample it in the same batch without an intervening flush
(`fbo-drawbuffers-*`, `ext_framebuffer_object/fbo-*`, `texture-barrier`
tests), with `INTEL_DEBUG=bat` to confirm no flush separates the draws; and a
small GL program that redraws a texture and samples a constant texel each
time.

Existing reports: none found.

Human steps: only worth pursuing if a GL test shows stale texels; otherwise
record it as a g4vk-specific requirement.

---

## 7. elk / crocus Gen4: shadow compare on array surfaces is unguarded

**Status: PLAUSIBLE.**

* g4vk hang artifacts: `artifacts/m5a/hangs/shadow-2d-array-x8d24` (GPU HANG
  ecode 4:1:fdffffff, IPEHR 0x02000000, INSTDONE 0xffffffff), and two cube
  cases. STATUS quotes the Ironlake PRM that `sample_c` on 1D/2D arrays is not
  supported before GT.
* elk's Gen4 sampler lowering has no restriction for a shadow comparator on an
  array coordinate (`elk_lower_logical_sends.cpp:345-440`); crocus' sampler
  work-arounds cover cube wrap modes only (`crocus_state.c:2354-2369`).
* crocus reports `max_texture_array_layers = 512` below Gen7
  (`crocus_screen.c:351`), which exposes `GL_EXT_texture_array` and with it
  `shadow1DArray` / `shadow2DArray` in GLSL 1.20. Whether crocus on GM45 really
  exposes the extension and whether the GL path emits the same message is
  UNVERIFIED.
* Cube shadow samplers need GLSL 1.30 and are not reachable on Gen4 GL.

Fix sketch: `nir_lower_tex` with a shadow-array lowering on Gen4 in elk, or
stop exposing shadow array samplers there. Either needs the hang reproduced
first.

Reproducer: piglit `spec/ext_texture_array` tests that use `shadow2DArray`
(for example `fs-shadow2darray*`, UNVERIFIED names) on crocus GM45, watching
`dmesg` for "GPU HANG".

Existing reports: issue #5134 ("Crocus on gen4.5: Non-stop GPU Hangs in
multiple games") exists; relation UNVERIFIED.

Human steps: run the piglit array-shadow tests on the X200s under crocus with
the hang watchdog procedure of STATUS M5b.

---

## 8. elk: `textureSize` on a single-layer 1D array (Gen4-6)

**Status: PLAUSIBLE, low priority.**

`elk_fs_nir.cpp:6585-6591` applies "Gfx4-6 return 0 instead of 1 for single
layer surfaces" only when `dest_size >= 3`, to component 2; the vec4 version
(`elk_vec4_nir.cpp:2070-2074`) clamps `.z` only. A `sampler1DArray` has a
two-component size with the layer count in `.y`. g4vk measured `.y == 0` for a
one-layer 1D array on GM45 and clamps in NIR (STATUS, "Texture functions").
`textureSize` needs GLSL 1.30, so in GL this is reachable on Sandybridge only.

Fix sketch: clamp component `dest_size - 1` when `instr->is_array`.

Reproducer: piglit `textureSize` with a 1-layer `sampler1DArray` on crocus
SNB. Not testable on the X200s through GL.

---

## 9. elk Gen4-6 FS: compute-to-MRF moves a varying-pull offset into m14 across a uniform pull that reuses m14 (lead "m14")

**Status: CONFIRMED in source; the generated code captured on GM45 shows the
clobbered payload. Not a scheduler defect. The pass/fail variation of the test
is not explained.**

### Observation (driver agent, GM45, `INTEL_DEBUG=fs`; recorded in STATUS "Verification at M6", no dump stored)

`dEQP-VK.glsl.struct.uniform.struct_array_dynamic_index_fragment`, SIMD16 FS
with three constant-offset UBO pulls and three varying-offset pulls:

* each uniform pull builds its header in m14 (`mov(8) m14, g0`,
  `mov(1) m14.2, 0`, `send(16) 14`);
* one varying pull's offset is computed straight into the message register
  (`shl(16) m14<1>D g4<0,1,0>D 0x4 {compr}`), and the next uniform pull's
  header then overwrites m14;
* that varying pull's `send(16) 13` (m13 header, offsets in m14-m15) goes out
  with whatever a later pull left in m14.

### Cause in source

* A Gen4-6 varying pull uses m13..m15: header at `FIRST_PULL_LOAD_MRF`
  (13 on Gen4/5, `elk_eu.h:1914`), offset written by a separate
  `MOV m14, offset` (`elk_lower_logical_sends.cpp:1529-1543`). That lowering
  happens in `lower_logical_sends` (`elk_fs.cpp:5620`).
* A uniform pull gets its MRF only in `lower_uniform_pull_constant_loads()`:
  `inst->base_mrf = FIRST_PULL_LOAD_MRF(devinfo->ver) + 1; inst->mlen = 1;`
  (`elk_lower_logical_sends.cpp:1940-1947`), called at `elk_fs.cpp:5694`. The
  comment there says: "We know it's safe to use this MRF because nothing else
  does except for register spill/unspill". On Gen4-6 that is false: it is the
  varying pull's first offset register.
* `compute_to_mrf()` runs at `elk_fs.cpp:5604`, `:5646` and `:5663`, all
  **before** `:5694`. While it scans backwards from `MOV m14, vgrf` for the
  instruction that produced the vgrf, the only thing that stops it at a
  message-register user is `scan_inst->mlen > 0 && scan_inst->base_mrf != -1`
  (`elk_fs.cpp:2742-2751`). A not-yet-lowered
  `ELK_FS_OPCODE_UNIFORM_PULL_CONSTANT_LOAD` has `mlen == 0` and
  `base_mrf == -1`, so the pass walks past it and rewrites the producing
  `SHL` to write m14 directly - above a uniform pull that will clobber m14 in
  the generator.
* The schedulers see consistent dependencies for the already-broken order
  (the uniform pull is by then a known m14 writer), which is why the result
  looks like a scheduling problem.

Scope: every `devinfo->ver < 7` FS that has a constant-offset pull between the
computation of a varying-pull offset and that pull's send (Gen6 uses m16/m17
the same way). In GL this needs a fragment shader with both kinds of pull,
i.e. uniform or UBO data outside the pushed ranges read at a constant offset
and a dynamically indexed read.

Not explained: the same code was captured from a passing run, and the test
failed 3 of 6 and later 1 of 6 runs. The generated code is deterministic, so
the variation must come from the data in m14 or from the comparison; that
needs to be understood before anything is claimed upstream.

### Fix sketch

Any of: assign `base_mrf`/`mlen` to the uniform pull when it is emitted on
`ver < 7` (so `compute_to_mrf`, `remove_duplicate_mrf_writes` and the
schedulers all see it); or make the `compute_to_mrf` scan stop at
`ELK_FS_OPCODE_UNIFORM_PULL_CONSTANT_LOAD` when the destination overlaps
`FIRST_PULL_LOAD_MRF + 1`; or move `lower_uniform_pull_constant_loads` ahead
of the first `compute_to_mrf`. The first is the most robust. The stale
comment should go in the same change.

### Reproducer without g4vk

piglit shader_test on crocus GM45/ILK/SNB: a fragment shader with a uniform
array large enough not to be pushed (or a UBO beyond the four pushed ranges),
reading three elements at constant indices and three at indices taken from
`uniform int`s, interleaved as in the CTS case; compare against the same
values passed as plain uniforms. `INTEL_DEBUG=fs` shows the `shl ... m14`
followed by `mov(8) m14, g0` if the pattern is hit. Whether crocus' push
layout lets both pull kinds occur in one shader on Gen4 is UNVERIFIED.

### Existing reports

None found. The old "Register spilling not supported with m14 used" reports
(fdo #86469, #90631, #91259) are a different m14 conflict: a shader that pulls
constants cannot spill because `get_used_mrfs()`
(`elk_fs_reg_allocate.cpp:398-424`, check at `:963-975`) counts the pull's
m14. That is a known limitation, not seen in the M6 sweeps, and relevant to
g4vk only because every UBO is a pull (Part A item 6).

### What a human has to do

Save the `INTEL_DEBUG=fs` dump of the CTS case under `artifacts/`, explain the
intermittency, build the GL shader_test and confirm the miscompile on stock
crocus, then write the elk patch and test personally.

---

## 10. i915: "failed to set rcs0 head to zero" on GM45 hang recovery

**Status: observed; low value.**

`artifacts/m5a/hangs/logic-op-r32g32b32a32_uint/dmesg.txt`:

```
i915 0000:00:02.0: [drm] GT0: Resetting chip for stopped heartbeat on rcs0
i915 0000:00:02.0: [drm] *ERROR* failed to set rcs0 head to zero ctl 00000400 head 2f4007ec tail 00000000 start 00005000
i915 0000:00:02.0: [drm] deqp-vk[22337] context reset due to GPU hang
```

v6.8 `gt/intel_ring_submission.c:330-349` (`reset_prepare`): `stop_ring()` is
tried twice and the failure is logged with `drm_err` although the chip reset
that follows recovers (the context reset line comes next and later tests
ran). The comment above it says "G45 ring initialization often fails to reset
head to zero". Mainline (`:361-386`) has since replaced the second attempt
with a 20 ms `wait_for_atomic()` retry, so the code has been touched after
6.8; whether the message still appears on GM45 is UNVERIFIED.

Human steps: boot a current mainline kernel on the X200s, provoke one hang
(any of the refused cases through a test build, or IGT `gem_exec_hang`-style
tests if they run on Gen4), and check `dmesg`. Only if the error-level message
persists is there something to report (a request to demote it or to skip the
head check when a full reset follows), with the usual tool-assistance
disclosure.

---

## 11. Known crocus G41 failures that g4vk measurements corroborate

No patch; data for whoever looks at these upstream.

| crocus-g41-fails.txt entry | g4vk observation on GM45 |
|---|---|
| `dEQP-GLES2...shaders.texture_functions.vertex.texturecubelod`, `texture.vertex.cube.filtering.linear_mipmap_linear_linear_clamp` | "the VS's SIMD4x2 `sample_l` returns wrong texels at LOD > 0 (measured)" (STATUS, Textures / Refused) |
| `texture.mipmap.cube.*`, `texture.filtering.cube.*` | cube seam and cube base-level errors (STATUS, "Cube seams", "Cube base level") |
| `texture.filtering.2d.*_npot` ("Subpixel precision errors") | NPOT + REPEAT + linear minification, about 0.8% of pixels (STATUS) |

---

## 12. elk on Gen4: `isinf()` false and `isnan()` true for an infinity

**Status: measured on the X200s (g4sim hardware probe `hw-alu-minmax`, build
g4vk-158a1d148871); no patch; affects crocus too (same compiler). In g4vk
accepted as is (owner's ruling 2026-11-26: same behaviour as crocus; STATUS,
g4sim section).**

Measured: `cmp.z` of two infinities of the same sign gives *false* and
`cmp.nz` *true* on GM45, while `cmp.ge` / `cmp.l` treat them as equal
(`sim/tests/eu/hw-cmp-inf.g4t` records the flag results lane by lane). elk
lowers GLSL `isinf(x)` to `cmp.z (abs)x, inf` and `isnan(x)` to
`cmp.nz x, x`, and `a == b` to `cmp.z`, so for x = +-inf:
`isinf(x) == false`, `isnan(x) == true`, `x == x` false. Finite values and
NaN behave as IEEE (NaN unequal to everything, `cmpn` aside).

Relevance: Vulkan 1.1 without `shaderSignedZeroInfNanPreserve` and GLSL ES
do not require infinities to be preserved, so this is arguably allowed, but
`isnan(inf) == true` is surprising and dEQP builtin-precision style tests
that feed infinities could see it.

Fix sketch (elk, Gen4/G45 only): emit `isinf` as `cmp.ge (abs)x, inf` and
`isnan` as `!(x >= x)` (`cmp.ge` is NaN-false and treats
inf = inf); generic `feq` on operands that may both be infinite would need
two compares. Whether Gen5 (Ironlake) behaves the same is UNVERIFIED.

What a human has to do: rerun the probe on another Gen4 part if available,
decide whether it is worth an upstream report (crocus `isinf`/`isnan`
behaviour on G4x), and write it with the tool-assistance disclosure.

---

## 13. elk Gen4/5: jumps beyond the 16-bit Jump Count are truncated silently

**Status: CONFIRMED in source and in the generated code (g4vk captures of
six `dEQP-VK.graphicsfuzz.spv-*` fragment shaders); a GPU hang on the GM45
from one of them (hw-int12); fixed in g4vk by `driver/patches/0009`
(host-verified in g4sim). Affects crocus and i965 on Gen4/5 equally: the
code is elk's.**

`elk_inst_set_gfx4_jump_count()` takes an `int16_t` (`elk_inst.h`, macro
`FJ`), and every Gen4/5 caller passes an `int` distance (`patch_IF_ELSE`,
`elk_WHILE`, `elk_patch_break_cont`): a distance beyond +-32767 units
(instructions on Gen4/G45, 64-bit chunks on Gen5) is truncated without an
assert. `update_gfx4_jump_count()` (compaction) then indexes
`compacted_counts[]` with the truncated target, outside the array, so the
final field is not even the truncated value (true distance -40712, plain
16-bit wrap 24824; encoded 24690, -3800 or 5224 in three of the shaders,
none of which compacted a single instruction). The hardware fields are
16 bits (G45 PRM Vol 4, 14.2.20 for jmpi: "hardware only uses lower 16
bits").

Reach: any Gen4/5 kernel over 32767 instructions with a loop or if around
most of it. GLSL reaches it with a large indexed local array: on Gen4-7
scalar stages `elk_nir_no_indirect_mask()` includes `nir_var_function_temp`
and `nir_lower_indirect_derefs_to_if_else_trees(..., UINT32_MAX)` turns
every access of a 256-element array into a tree of 256 leaves; six
accesses in a loop are 43096 instructions.

Fix sketch: the g4vk patch reroutes a long jump through `add(1) ip ip
imm32` blocks inserted after it (the SPF branch form elk already emits);
a minimal upstream fix would at least fail the compile instead of
emitting a wrong jump. Reproducer: the GraphicsFuzz "stable maze" GLSL
(`int map[256]` indexed in a `do ... while` walk) as a piglit shader_test
on crocus G45 or Ironlake.

What a human has to do: reproduce on crocus (expected: a GPU hang or wrong
image, compile succeeds), decide between the failure and the rewrite, and
write the report with the tool-assistance disclosure.

---

## Not a bug / ours

| Lead | Verdict | Why |
|---|---|---|
| 4. elk aborts on `load_sample_pos` / FragCoord ordering | OURS | `nir_lower_wpos_center` is a Vulkan-driver pass that rewrites `load_frag_coord`, which exists only after `nir_lower_system_values` (inside `elk_preprocess_nir`); hasvk runs it at the same point. It inserts `load_sample_pos_or_center`, which elk implements from the Gen6+ payload only (`elk_fs_nir.cpp:3576-3582`). Gen4 has no sample-position payload; replacing the intrinsic with 0.5 in the driver is the correct use. |
| 5. `gfx6_gather_wa` one-byte enum | OURS | `enum PACKED elk_gfx6_gather_sampler_wa` has three defined flags (`elk_compiler.h:150-154`, `:187`). Storing unrelated driver bits there was a misuse. |
| 6. llvmpipe abort on pack/unpackHalf2x16 | OURS | The gallium contract is to call `screen->finalize_nir()` on every shader; llvmpipe relies on it (`lp_screen.c:541-545`, `:1089`) and lavapipe and the GL frontends do so. The abort came from skipping that step. |
| 8. ISL tiled memcpy unusable on GM45 | OURS | Not an SSE issue. Bit-6 swizzling is outside ISL's knowledge unless the caller passes `has_swizzling`, and bit-17 / L-shaped placement cannot be handled by userspace at all; crocus deliberately uses the tiled memcpy only for `devinfo.ver > 4` (`crocus_resource.c:1654-1661`) and maps through the fenced GTT on Gen4. See Part A item 3 for the attribution. |
| 9b. Logic op on non-UNORM targets hangs | OURS | Documented restriction; crocus guards it (`can_emit_logic_op`, `crocus_state.c:1506-1518`). |
| REPEAT on cube samplers hangs | OURS | crocus overrides cube wrap modes (`crocus_state.c:2354-2364`). |
| 10a. execbuf EINVAL with a stale `cliprects_ptr` | OURS | uAPI: without `I915_EXEC_FENCE_ARRAY` or `I915_EXEC_USE_EXTENSIONS` both `num_cliprects` and `cliprects_ptr` must be zero (`gem/i915_gem_execbuffer.c:2204` mainline, `:2213` v6.8). |
| 10c. Whole-GPU reset on Gen4 | BY DESIGN | Ring-submission platforms have no per-engine reset; a non-recoverable context is banned afterwards, as STATUS already describes. |
| elk asserts on CBIT/BFREV, F32TO16/F16TO32, array `sample_d`, missing FS inputs, LOD query, gather | OURS | Gen7+ opcodes or GL-linker guarantees that GL on Gen4 never violates; a Vulkan front end has to lower them. |
| `while (true) { discard; }` loops forever | OURS | `OpKill` must terminate in Vulkan; elk implements GL discard semantics. Lowering to demote + return in the driver is the expected approach. |
| DWord-scattered read picking a cache target as SFID on Gen<6 (`05-...md`) | dead code | Both emitters are behind `assert(devinfo->ver >= 7)`; not worth a patch on its own. |

### Hard machine freeze (lead 10b)

UNVERIFIED and without a concrete lead. Nothing in the Gen4 execbuf,
relocation or reset code read for this review explains a freeze with no
kernel log. The same boot logged iwlwifi firmware errors (STATUS, M5b part 1),
and the event did not reproduce in 5 further runs of the group. No upstream
candidate. If it recurs, netconsole (STATUS notes pstore is unavailable) is
the only way to get evidence.

---

## Part A - review findings on the g4vk work

Bounded review; not an audit. Most severe first.

1. **Integer-division work-around is mis-attributed and leaves POW exposed.**
   `driver/src/intel/vulkan_gen4/g4vk_shader.c:1168-1177` (and STATUS, "Shader
   stages") blame the operand order of elk's INT DIV send. The order is what
   the PRM requires; the cause is the scalar Source Structure bit (candidate
   1). `nir_lower_idiv` hides it for division and modulo, but nothing does for
   `pow`: a fragment shader computing `pow(pushConstantOrUniform, perPixel)`
   gets the upper-left pixel's result in the whole 2x2 subspan today. No
   `fpow` lowering exists in the driver (`grep fpow` is empty). A cheaper and
   complete fix than `nir_lower_idiv` is to make sure the first operand of
   two-operand math is never a scalar region (or to patch elk as in candidate
   1 and drop the lowering).

2. **Two different root causes are recorded for the same failing tests.**
   `memory.pipeline_barrier.graphics.host_write_uniform_buffer.*` is cited
   both for the idiv problem (`g4vk_shader.c:1173-1174`) and for the
   sampler-cache problem (`genX_emit.h:115-124`). One of the two fixes may be
   unnecessary, or the cache claim rests on
   `glsl.struct.uniform.struct_array_dynamic_index_fragment` alone. The
   comment "crocus uses PIPE_CONTROL's Texture Cache Flush Enable on G4X" is
   stronger than the source: crocus requests that bit only for CPU-written
   buffers and one blit path, never for render-to-texture (candidate 6). The
   second witness, `struct_array_dynamic_index_fragment`, is now known to be
   miscompiled by elk (candidate 9: one varying pull is sent with another
   pull's offsets) and still fails 1 run in 6 with the cache flush in place.
   So neither cited test isolates the sampler cache: each has an independent
   compiler explanation. The texture-cache flush may still be right, but its
   evidence is currently confounded. An A/B run (each fix alone, on a shader
   that has neither a uniform divisor nor mixed pulls) would settle it.

3. **"L-shaped memory" is probably the wrong explanation for the detiling
   failure.** `g4vk_compute.c:868-871` and STATUS ("Image shadows") say the
   GM45 has L-shaped memory. If the kernel reported
   `I915_BIT_6_SWIZZLE_UNKNOWN`, Mesa's `has_bit6_swizzle()` probe would have
   hit its assert in the project's `debugoptimized` build (candidate 4), and
   the driver starts fine. More likely the machine reports swizzle 9/10 (with
   the bit-17 variant hidden by the kernel), in which case either
   `has_swizzling = true` was not passed to `isl_memcpy_tiled_to_linear`, or
   the placement really does depend on physical bit 17. The GPU-copy shadow
   path stays correct either way; what changes is the documented reason and
   the options: crocus' Gen4 approach (SET_TILING plus a fenced GTT map, which
   detiles in hardware) would avoid one GPU copy per image per dispatch.
   `/sys/kernel/debug/dri/0/i915_swizzle_info` on the X200s decides this; its
   value is not in `docs/hardware/`.

4. **Driver crashes in the M5a hang logs are attributed to deqp-vk.** Four of
   the `artifacts/m5a/hangs/*/dmesg.txt` files each contain 40 lines of
   `deqp-vk[...]: segfault at 0 ip ... in libvulkan_intel_gen4.so` (the files
   are cumulative captures, so these are probably the same 40 events), all at
   the same instruction (a compare against a magic number through a NULL
   pointer). STATUS (M5a table, `glsl.texture_functions`) describes 12 crashes
   as "a CTS crash ... (`std::operator+` in deqp-vk)". The faulting IP is
   inside the driver. Whether these are the same events and whether a later
   build removed them is UNVERIFIED; worth one check against the current
   baseline's Crash entries.

5. **`VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA` for an out-of-tree driver**
   (STATUS, first paragraph). Applications and layers key anv-specific
   work-arounds on this ID. A driver that is not anv/hasvk reporting it will
   receive them. No better ID exists without a Khronos registration, so this
   is a risk to record rather than a defect to fix now.

6. **Every UBO is a pull load, so any fragment shader that needs to spill and
   reads a UBO fails to compile** ("Register spilling not supported with m14
   used", see the end of candidate 9). The same design choice is what makes
   the candidate 9 miscompile reachable: constant-offset and dynamic UBO reads
   in one fragment shader always mix both pull kinds. Until elk is fixed, a
   driver-side guard is possible without touching `third_party`: emit
   constant-offset loads through the varying path (make the offset opaque to
   elk) whenever the shader also has a dynamic load, or push the first ranges. Variants are compiled at draw time, so this surfaces
   as a draw-time refusal rather than at pipeline creation. Pushing the first
   UBO ranges (elk supports four, crocus does it) would remove most cases.

7. **STATUS.md consistency (as read at the start of this review; a
   "Verification at M6" section has reportedly been added since).** The
   introduction has a dangling sentence
   ("Pipeline statistics and" before "M6 claims"), and four places refer to a
   "Verification at M6" section that the file does not contain. The M6 claims
   (sampler-cache behaviour, the depth-layer hang, the idiv measurement) have
   no evidence section yet.

8. **`vkEndCommandBuffer` returning `VK_ERROR_FEATURE_NOT_PRESENT`** for
   refused commands is outside the error codes the specification allows for
   that call. It is a deliberate "never report success for work not done"
   policy and fine for development, but it is a conformance item to list with
   the other missing pieces.

Reviewed without findings: `g4vk_queue.c` (execbuf construction, relocation
presumed-offset handling, segment waits, fence placement), the URB_FENCE
padding (`genX_draw_emit.c` emit_urb_fence, correct: pads when the offset in the
cacheline exceeds 52), `genX(host_op_indirect_draw)` (`genX_draw_emit.c`).

---

## Hardware experiments needed (X200s)

| For | Experiment | Outcome that confirms |
|---|---|---|
| #1 | Stock crocus, the shader_test in section 1 (plus the integer variant) | second probe reads 1.0 instead of 0.5 |
| #1 / Part A 1 | g4vk hand test: `pow(pushConstant, f(x))` in an FS | 2x2 blocks |
| #2 | none on GM45 (by inspection); optional: `INTEL_DEBUG=bat` on crocus to find a URB_FENCE at offset 56/60 mod 64 and note that nothing visibly breaks | - |
| #3 | Stock crocus: `dEQP-GLES2.functional.clip_control.depth_mode_zero_to_one`, then with the patch | Fail, then Pass |
| #4 / Part A 3 | `cat /sys/kernel/debug/dri/0/i915_swizzle_info`; optional DIMM mismatch run | value recorded; "unknown" + assert with mismatched DIMMs |
| #5 | crocus, VS reading `s[i].b` from a struct-array UBO with a uniform index (if UBOs are exposed on GM45) | reads `s[i].a` |
| #6 / Part A 2 | (a) g4vk A/B: barrier with MI_FLUSH only vs. with the PIPE_CONTROL, idiv lowering on/off, on the two cited tests; (b) crocus piglit FBO render-then-sample tests | (a) which fix each test needs; (b) stale texels |
| #7 | crocus piglit `ext_texture_array` shadow tests with the hang watchdog | "GPU HANG" in dmesg |
| #9 | (a) save the `INTEL_DEBUG=fs` dump of `struct_array_dynamic_index_fragment` under `artifacts/`; run it 20 times and log the failing pixels and the index values to explain the intermittency; (b) crocus shader_test with constant-index and dynamic-index reads of a non-pushed uniform array | (a) failures only where the clobbered pull's index differs from the one whose offsets it inherits; (b) wrong element read, `shl ... m14` followed by `mov(8) m14, g0` in the dump |
| #10 | current mainline kernel, one provoked hang | error-level message still printed |
| Part A 4 | re-run `glsl.texture_functions.query.texturesamples.*` on the current build, check dmesg | segfault IP inside the driver or not |
