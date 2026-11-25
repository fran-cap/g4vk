# Fault injection for the differential mode (g4val P5)

Each patch here is a deliberate cache bug in the driver. They are applied
only to a scratch copy of `driver/` and built in a separate build
directory, never to the tree that is committed or deployed:

```sh
# in the toolchain container (toolchain/run.ps1 -Action shell)
bash /driver/src/intel/vulkan_gen4/validate/tests/diff/run-diff.sh \
     fault 1 fault 2 fault 3 fault 4 restore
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
value before the experiments.

| Patch | Fault | Workloads | Result (2026-11-25, toolchain container) |
|---|---|---|---|
| `1-curbe-after-urb-fence.patch` | CONSTANT_BUFFER is not sent after URB_FENCE when the CURBE contents did not change | `g4bench draws 64 pipe`, `toggle pipe`, `toggle all` | DIFF on the CURBE in all three (126, 255, 142 draws): no CONSTANT_BUFFER since the last URB_FENCE, so none in force |
| `2-*.patch` + `2b-*.patch` | the binding cache keeps its epoch across a state-BO switch, so binding tables and SURFACE_STATEs of the old state BO are named by offset in the new one | `g4bench draws 4096 pc`, `draws 4096 all` with `G4B_SETS=16` | DIFF on the VS/PS binding tables and surfaces from the first draw after the switch (draw 1301 of `pc`) to the end |
| `3-no-invalidate-at-framebuffer.patch` | `emit_framebuffer` does not call `g4vk_cmd_buffer_invalidate_gfx()` | `toggle clear`, `toggle all`, dEQP clear_color_image, depth compare_ops | EQUAL: every group the invalidation forgets is compared by content again, so the call is conservative for the resolved state |
| `4-signature-without-stencil-test.patch` | the program signature omits the stencil test, an input of the WM key (`iz_lookup`) | `toggle stencil`, `toggle all` | EQUAL: the stencil-only pipeline reuses the WM program of the base pipeline, and the kernel and WM_STATE are the same bytes |
| `5-signature-without-fs.patch` | the program signature omits the fragment shader | `toggle pipe`, `toggle all` | EQUAL: the descriptor words of the cache key (`desc_words`) already tell the flat and the textured FS apart, so no entry is shared |
| `6-signature-without-depth-test.patch` | the program signature omits the depth test and depth-bias enable | `toggle bias`, `toggle all` | EQUAL |

Faults 4 to 6 are not detected, and it is open why. Either the omitted
inputs change no byte of the programs these workloads use (the Gen4 WM
kernel and WM_STATE the same with and without the depth or stencil bits
of `iz_lookup`), or the program cache is not hit on the draws where the
signatures collide. The `signature_hits` counter would tell, but
G4VK_PERF printed nothing under the shim (the totals come at device
destruction). Settling it needs a workload with two pipelines that
differ only in an input known to change the WM kernel, or the counter
under the shim. Until then, the differential mode has shown sensitivity
to emission faults (1, 2), not to program-cache faults.

Fault 2 needs both patches: `g4vk_cmd_buffer_state_reserve` and the
STATE_BASE_ADDRESS that follows it each end the binding-cache epoch, and
either one alone hides the other. Fault 3 is the only
`g4vk_cmd_buffer_invalidate_gfx()` call site that no other site covers:
reset, segment split, render context, state-BO switch and
STATE_BASE_ADDRESS all run together at the points where any one of them
runs.

## What this mode cannot see

The differential mode compares the state each draw resolves to: the bytes
the hardware would read through every pointer in force at the draw. A bug
that leaves the resolved state equal is invisible to it:

- **Hardware caches keyed by address or offset.** The real-world analogue of
  fault 2, commit 427acdc, was not a driver cache at all: the sampler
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
