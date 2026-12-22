# Fault injection for the differential mode (g4val P5)

Each patch here is a deliberate cache bug in the driver. They are applied
only to a scratch copy of `driver/` and built in a separate build
directory, never to the tree that is committed or deployed:

```sh
# in the toolchain container (toolchain/run.ps1 -Action shell)
bash /driver/src/intel/vulkan_gen4/validate/tests/diff/run-diff.sh \
     faults 1 2 3 4
bash /driver/src/intel/vulkan_gen4/validate/tests/diff/run-diff.sh restore
```

`run-diff.sh fault N` copies `/driver` to `/work/tmp/val-p5/driver-fault-N`,
applies `N-*.patch` (and `Nb-*.patch`) with `patch -p1`, builds it with
`build-mesa.sh --driver <copy> --build /work/build/mesa-core2-g4val-p5fault`
(tarball to a scratch `X200_OUT`, not to `artifacts/`), and runs the
fault's workloads twice under the validating shim: caches on (A) and
`G4VK_DEBUG=nostatecache,noprogcache,forcereloc,nobindcache` (B). The stage
tree under `/work/stage` is overwritten by each build, so the run ends with
`restore`: the clean tree built into the normal build directory again, with
the sha256 of `libvulkan_intel_gen4.so` printed for comparison with the
value before the experiments. Until then a marker records that the stage
holds a fault driver, also when the container is stopped during a fault
phase, and the phases that measure the clean driver (`real`, `progs`,
`attrib`, `perf`) refuse to run: one such run, after an interrupted
fault 7, once reported fault 7's difference as a finding on the clean
driver.

| Patch | Fault | Workloads | Result (2026-11-25, toolchain container) |
|---|---|---|---|
| `1-curbe-after-urb-fence.patch` | CONSTANT_BUFFER is not sent after URB_FENCE when the CURBE contents did not change | `g4bench draws 64 pipe`, `toggle pipe`, `toggle all` | DIFF on the CURBE in all three (126, 255, 142 draws): no CONSTANT_BUFFER since the last URB_FENCE, so none in force |
| `2-*.patch` + `2b-*.patch` | the binding cache keeps its epoch across a state-BO switch, so binding tables and SURFACE_STATEs of the old state BO are named by offset in the new one | `g4bench draws 4096 pc`, `draws 4096 all` with `G4B_SETS=16` | DIFF on the VS/PS binding tables and surfaces from the first draw after the switch (draw 1301 of `pc`) to the end |
| `3-no-invalidate-at-framebuffer.patch` | `emit_framebuffer` does not call `g4vk_cmd_buffer_invalidate_gfx()` | `toggle clear`, `toggle all`, dEQP clear_color_image, depth compare_ops | EQUAL: every group the invalidation forgets is compared by content again, so the call is conservative for the resolved state |
## Program signature faults (4 to 28)

Faults 4 to 28 each leave one input out of the comparison of program
signatures (`sig_equal()` in `genX_draw_programs.c`, `struct
g4vk_prog_sig`), so that a draw whose programs depend on that input can
reuse the programs of an earlier draw that differs only there. (The keys are
built from the signature, `g4vk_prog_key.c`: an input that is not gathered
into it is missing with and without the cache, and an A/B run compares equal.
Until the keys were built that way, these patches left the input out of the
gathering.) Each runs
`g4bench toggle` classes that change the input between consecutive draws
with everything else equal (`fault_classes` in `run-diff.sh`), then
`toggle progs` (every program class, one row each) and `toggle all`.

The first runs of faults 4 to 6 were EQUAL because the cache was never
hit: g4vk has no device-internal shader cache and g4bench created its
pipelines without a pipeline cache, so every pipeline had its own shader
objects, which the signature compares by pointer. g4bench now creates
every toggle pipeline through one `VkPipelineCache`, as an application
with a pipeline cache does, and pipelines with the same shaders share
the shader objects (`G4B_NOPCACHE=1`: the old behaviour). The results
below are with the shared cache (2026-11-26, toolchain container); on
the clean driver every class is EQUAL.

| Patch | Field left out | Classes | Result: what the collision changes |
|---|---|---|---|
| 4 | `stencil_test` | `stenciltest`, `progs`, `all` | DIFF: COLOR_CALC_STATE Stencil Test Enable (`draw_programs.stencil_test`) |
| 5 | `fs` | `fsswap`, `pipe` | EQUAL, redundant: see below |
| 6 | `depth_test` and `depth_bias` | `depthtest`, `progs`, `all` | DIFF: COLOR_CALC_STATE Depth Test Enable |
| 7 | `stencil_write` | `stenciltest`, `progs` | DIFF: COLOR_CALC_STATE Stencil Buffer Write Enable |
| 8 | `depth_test` | `depthtest`, `progs` | DIFF: COLOR_CALC_STATE Depth Test Enable |
| 9 | `depth_write` | `depthtest`, `progs` | DIFF: COLOR_CALC_STATE Depth Buffer Write Enable |
| 10 | `depth_bias` | `biasline`, `bias`, `cullline` | EQUAL, redundant: see below |
| 11 | bias constant, slope, clamp | `biasline`, `progs` | DIFF: CLIP kernel (depth offset of unfilled triangles) |
| 12 | viewport size and depth range | `biasline`, `progs` | DIFF: CLIP kernel |
| 13 | `ds_format` | `subpass`, `progs` | DIFF: CLIP kernel (D16 against D24 offset units) |
| 14 | `polygon_mode` | `polymode`, `progs` | DIFF: VS kernel (edge flag), CLIP_STATE and kernels |
| 15 | `cull_mode` | `cullline`, `cullfb`, `progs` | DIFF: CLIP kernel (unfilled), CLIP_STATE Clip Mode REJECT_ALL |
| 16 | `front_ccw` | `cullline`, `progs` | DIFF: CLIP kernel (unfilled winding) |
| 17 | `flip_y` | `flipline`, `progs` | DIFF: CLIP kernel (unfilled winding under a negative viewport height) |
| 18 | `sample_mask` | `samplemask`, `progs` | DIFF: WM_STATE Pixel Shader Kills Pixel, WM kernel |
| 19 | `alpha_to_coverage` | `samplemask`, `progs` | DIFF: WM_STATE Pixel Shader Kills Pixel, WM kernel |
| 20 | `statistics` | `statskill`, `stats`, `progs` | DIFF in `statskill` and `progs` (2026-11-25): WM kernel, 336 against 352 bytes (the windower statistics workaround of a killing FS under the depth test); `stats` alone stays EQUAL |
| 21 | `rt_valid` | `rtunused`, `subpass`, `progs` | DIFF in `rtunused` and `progs` (2026-11-25): WM kernel, 400 against 256 bytes (render-target writes of the second location); `subpass` alone stays EQUAL |
| 22 | `reduced` (primitive class) | `prim`, `progs` | DIFF: CLIP_STATE and the CLIP/SF kernels |
| 23 | `internal_swizzle` | `blitswz`, `progs` | DIFF: the blit's WM kernel (swizzle in the texture key) |
| 24 | `internal_tex` | `blitswz`, `clear`, `progs` | EQUAL, redundant: see below |
| 25 | `has_depth` | `subpass` | EQUAL, redundant: see below |
| 26 | `has_stencil` | `subpass`, `progs` | DIFF: COLOR_CALC_STATE stencil fields (X8_D24 after D24S8) |
| 27 | `samples` | `msmask`, `subpass`, `progs` | DIFF in `msmask` and `progs` (2026-11-25): WM_STATE Pixel Shader Kills Pixel and the WM kernel (sample mask 0x5 is partial at 4x only); `subpass` alone stays EQUAL |
| 28 | `vs` | `vsswap`, `progs` | EQUAL, redundant: see below |

Fields whose omission is EQUAL, and why (redundant: no workload can
detect it; not detected: these classes do not reach a case that would):

- **`fs` (5) and `vs` (28): each redundant given the other.** The Vulkan
  runtime compiles the stages of a monolithic pipeline together, under
  one cache key over all of them (`vk_pipeline.c`): two pipelines with
  different fragment shaders never share a vertex shader object, and the
  other way round. Either pointer alone identifies the pair. They would
  stop being redundant with pipeline libraries or shader objects, which
  g4vk does not expose.
- **`depth_bias` (10): redundant.** `g4vk_prog_clip_key()` reads it only for
  unfilled triangles with a depth aspect, and there the bias block of the
  signature is filled, with a nonzero `ds_format`, only when it is set; for
  every other draw the field changes nothing.
- **`internal_tex` (24): redundant given `fs`.** Only internal draws
  have an internal texture, and each internal fragment shader is used
  either always with one (blits, copies) or never (clears, depth/stencil
  writes); application shaders never are. The signature hit counts of
  `blitswz` are those of the clean driver: no collision happens.
- **`has_depth` (25): redundant with render passes.** A pipeline used
  without a depth attachment was created for a subpass without one, and
  the runtime then leaves its depth state out, so `depth_test`,
  `depth_write` and the bias block are already zero.
- **`rt_valid` (21): detected by `rtunused` since P7.** The `subpass` class has one colour
  attachment, UNUSED in subpass B. With no colour attachment format the
  pipeline has no colour blend state, so the colour write mask is zero,
  no colour is written and the PS is not dispatched either way; the
  FS variant the collision selects is then never in force. A collision
  that matters needs two colour attachments with one UNUSED (an FS
  writing both locations): the `rtunused` class (FS `shaders/mrt2.frag`).
- **`samples` (27): detected by `msmask` since P7.** With a full sample mask, no alpha to
  coverage and an FS that reads no sample state, the 1-sample and
  4-sample variants of the flat FS are the same kernel (4x MSAA is
  supersampling; the sample count reaches the FS only through the
  sample mask lowering). The `msmask` class alternates a 1x and a 4x
  subpass with the same FS and `pSampleMask` 0x5, which is partial at 4x
  only.
- **`statistics` (20): detected by `statskill` since P7.** `stats_wm` changes the WM kernel
  only for the windower workaround of an FS that kills pixels in a
  promoted early-depth mode (`elk_fs_thread_payload.cpp`); the flat FS of
  the `stats` class kills nothing, so the variants are the same kernel,
  and COLOR_CALC_STATE takes its Statistics Enable from the draw state,
  not from the programs. The `statskill` class puts every other draw of
  an alpha-to-coverage pipeline (a killing FS) with the depth test inside
  an occlusion query.

Over-specified fields (they cause misses, not wrong programs):
`cull_mode`, `front_ccw` and `flip_y` for filled triangles (except
FRONT_AND_BACK, which selects REJECT_ALL), `polygon_mode` for points and
lines, `depth_write` while the depth test is off, `stencil_write` while
the stencil test is off.

Fault 2 needs both patches: `g4vk_cmd_buffer_state_reserve` and the
STATE_BASE_ADDRESS that follows it each end the binding-cache epoch, and
either one alone hides the other. Fault 3 is the only
`g4vk_cmd_buffer_invalidate_gfx()` call site that no other site covers:
reset, segment split, render context, state-BO switch and
STATE_BASE_ADDRESS all run together at the points where any one of them
runs.

## Faults for the status of `toolchain/validate.sh` (29, 30)

`validate.sh` distinguishes findings, differential DIFFs and crashes in its
exit status. Two patches here have no cache bug; they exist so that every
status can be produced on purpose:

| Patch | Fault | Status it must give |
|---|---|---|
| `29-null-rt-wider-than-depth.patch` | the null render target of a depth-only draw is one pixel wider than the depth buffer | findings (exit 1): S-11 |
| `30-crash-in-depth-stencil-clear.patch` | `vkCmdClearDepthStencilImage` calls `abort()` | crash (exit 4) |

They are applied like the others, to a copy of `driver/`, and built with
`validate.sh --driver <copy> --build /work/build/mesa-core2-g4val-p5fault`;
the next normal `validate.sh` (without `--no-build`) restores the stage.
The acceptance results of P7 are in `docs/toolchain.md` (section 9,
`validate`).

## What this mode cannot see

The differential mode compares the state each draw resolves to: the bytes
the hardware would read through every pointer in force at the draw. A bug
that leaves the resolved state equal is invisible to it:

- **Hardware caches keyed by address or offset.** The real-world analogue of
  fault 2, commit b56a248, was not a driver cache at all: the sampler
  caches binding-table entries and SURFACE_STATEs by their offset from
  Surface State Base Address, and a new STATE_BASE_ADDRESS does not drop
  them. After a state-BO switch the new BO handed out the offsets the old
  one used, and a draw sampled the texture whose SURFACE_STATE had been at
  that offset before. The command stream was correct: both binding tables
  and surfaces pointed at the right contents, so the resolved state is
  equal in both runs and the diff reports nothing. The fix was a texture
  cache invalidate after every STATE_BASE_ADDRESS. Missing cache invalidations or flushes
  (texture, sampler, instruction or render cache) are the rules' job (P3
  order rules), not this mode's. The flushes before each event are recorded
  for information only, because the uncached run switches state BOs at
  other points and so has STATE_BASE_ADDRESS + invalidate pairs elsewhere.
- **Ordering and timing requirements.** A packet that must come before
  another, a flush that must separate two packets, or a re-emission the
  hardware requires after non-pipelined state (such as the conservative
  invalidation of fault 3) changes when state is loaded, not what it
  resolves to.
- **Contents not captured.** Objects above `G4VAL_CAPTURE_MAXBO` and memory
  the GPU writes during the run (the shim executes nothing) are compared by
  name, size and layout only.
- **Bugs present in both runs.** With the caches off the driver takes the
  uncached paths, but code shared by both paths (packing, the compiler,
  descriptor translation) is compared with itself.
