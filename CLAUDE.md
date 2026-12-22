# g4vk: Vulkan 1.1 for Intel GM45

A Vulkan driver (`g4vk`, library `libvulkan_intel_gen4.so`) for the Intel GM45 / GMA 4500MHD
(Gen4.5, PCI 8086:2a42), developed against one ThinkPad X200s (Lubuntu 22.04, kernel 6.8, Core 2
Duo, 8 GiB RAM since an upgrade on 2026-11-28, after all recorded results, which ran with 3.8 GiB;
no swap). It is a userspace Vulkan ICD only: the kernel `i915` driver, Xorg and
the OpenGL driver (crocus) are untouched, and an application selects it per process through the
Vulkan loader.

## Scope (fixed)

- Vulkan 1.1 including `VK_KHR_swapchain` and `VK_KHR_vulkan_memory_model`.
- Where the hardware cannot do something, emulate it on the CPU or with a CPU/GPU hybrid. Dropping
  a mandatory feature is not an option; refusing an optional one is.
- Compute shaders run on the CPU through an embedded llvmpipe. 4x MSAA is ordered-grid
  supersampling. See `driver/STATUS.md` for every such decision.

## Layout

| Path | Content |
|---|---|
| `driver/src/intel/vulkan_gen4/` | Driver sources, overlaid onto the Mesa tree at build time |
| `driver/mesa-wiring.patch`, `driver/patches/` | The only changes applied to Mesa itself |
| `driver/STATUS.md` | Authoritative status: implemented, refused, open items, verification per milestone |
| `driver/ci/g4vk-gm45-fails.txt` | Known-failures baseline for deqp-runner on the X200s |
| `toolchain/` | Container build (Ubuntu 22.04 image) of Mesa, Vulkan CTS and Vulkan tools for `-march=core2` |
| `scripts/` | Deploy, install, environment and probe scripts for the laptop |
| `docs/research/` | Prior art, hardware gap analysis, Mesa/i915 notes, upstream bug candidates |
| `docs/design/` | Design notes written before larger pieces of work |
| `docs/toolchain.md` | How the build works and how to deploy a build |
| `third_party/`, `reference/`, `artifacts/` | Git-ignored: Mesa checkout, datasheets, build outputs and test results |

`third_party/mesa` is a pristine checkout at the commit pinned in `toolchain/versions.env`. Never
edit it. Changes to Mesa go into `driver/mesa-wiring.patch` or a small numbered patch under
`driver/patches/`, applied by `toolchain/build-mesa.sh`.

`driver/STATUS.md` is over 8000 lines. List its headings (`grep -n '^##' driver/STATUS.md`) and read
only the sections that matter; later sections supersede earlier milestone ones.

## Build

```powershell
.\toolchain\run.ps1 -Action check          # prerequisites
.\toolchain\run.ps1 -Action mesa           # Mesa + g4vk, development build (debugoptimized) -> artifacts\x200-mesa-*.tar.zst
.\toolchain\run.ps1 -Action mesa-release   # shipped build (release) -> artifacts\x200-mesa-*-release-core2.tar.zst
.\toolchain\run.ps1 -Action mesa -ScriptArgs '--clean'
```

- Builds run in Docker Desktop on the Windows host. Run one build container at a time and cap it
  with `-Memory 4g -Jobs 2` (the script defaults to 6g and more jobs); an uncapped build
  has hung the whole WSL VM before.
- Restarting WSL or Docker affects unrelated work on the host. Ask the user first, every time.
- A driver change is expected to build with zero warnings in `vulkan_gen4`, in both build types.
- The release build type is the shipped one and is what runs as `current` on the laptop; debugoptimized
  (assertions on) is the development build. Deploy with `scripts\deploy-to-x200.ps1 -Release`; details,
  and which trees a `-Slot` keeps private, in `docs/toolchain.md`.

## Testing

Nothing counts as working until it has run on the X200s. A no-op shim run on the host is a
pre-check only.

- Connection details for the laptop are in `CLAUDE.local.md` (git-ignored).
- On the laptop: `X200_VK=gen4 source ~/x200-mesa/x200-env.sh`, `DISPLAY=:0`. Without the
  environment script the loader picks llvmpipe and the result is meaningless.
- CTS groups run through `~/g4vk-test/hw-group.sh <outdir> "name=regex[@fraction]"`, with
  `BASELINE=` pointing at a copy of `driver/ci/g4vk-gm45-fails.txt`. The script sets the lockup
  watchdog sysctls, keeps the screen unblanked (window-system tests time out on a blanked screen)
  and prints the GPU error state after each group. The tracked copy of it, of its deqp-vk wrapper
  and of the full-sweep runner and plan is `driver/tools/cts/`; the OpenGL draw-loop counterpart
  of g4bench (the crocus figures) is `driver/tools/gldraws/`.
- There is one laptop: only one agent uses it at a time. Wait for test runs in the foreground.
- After any run check `/sys/class/drm/card0/error` and `dmesg` for `GPU HANG`. A hang is a
  regression even if the tests pass.
- Routine for a fix: rerun the failing cases, then the groups the fix can reach. A full sweep of
  all groups takes about six hours and is done once per milestone.
- Ask before anything hard to undo on the laptop: kernel or bootloader changes, removing
  packages, anything touching the Windows partition. Installs, log reads and runtime sysctls are fine.

## Rules for changes

- Commit locally, one commit per logical change: subject `g4vk: <what>`, body says what was wrong
  and how it was verified on hardware (group and result). No attribution or co-author lines.
  Never push unless the user asks. Never `git add -f`.
- Text that ends up under the user's account (commit messages, docs, comments) is impersonal:
  no "we", "I", "our".
- No personal details in the repository or in requests to outside services: no user names, email
  addresses, IP addresses, host names, serial numbers. Hardware model information is fine.
- A feature bit, limit or format is claimed only when it works on hardware. If something is
  claimed but not working, it is listed in `driver/STATUS.md`.
- When the hardware hangs on a construct, refuse or lower it; do not leave a hang reachable.
- Update `driver/STATUS.md` and the baseline in the same change that alters behaviour.
- Upstream policy (`third_party/mesa/AGENTS.md`, `docs/submittingpatches.rst`): agents do not
  create merge requests or post comments on Mesa's GitLab; a human submits and takes
  responsibility; AI-written code carries the trailer `Generated-by: LLM` (or `Assisted-by: LLM`);
  commit messages and code comments sent upstream are to be written by the human. The kernel
  requires disclosure plus a human sign-off. Nothing is posted upstream from here; candidates are
  collected in `docs/research/08-upstream-bug-candidates.md` for the owner to evaluate.
- Patches under `driver/patches/` keep the `Generated-by: LLM` trailer in the patch header. This
  is separate from the no-attribution rule for this repository's own commit messages.

## Hardware facts that keep mattering

- Gen4.5 has no hardware MSAA, no GPGPU, a driver-supplied clip/setup stage, a shared 2 GiB
  global GTT with relocations, and only a whole-GPU reset.
- The shader compiler is Mesa's `elk`. Its Gen4 paths are little exercised: integer divide and
  `pow` through the math unit, pull-constant loads and message registers have all produced wrong
  results. Suspect the compiler when a shader result is wrong on a per-pixel pattern.
- The EU mask stack is 16 IF / 8 loop levels deep; deeper shaders are refused.
- Sampler shadow compare on cube/array surfaces and logic ops on non-UNORM targets hang the GPU
  and are lowered or refused.
