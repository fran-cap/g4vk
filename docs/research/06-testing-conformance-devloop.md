# 06 - Testing, conformance and the development loop

Research pass, 2026-11-22. Scope: how to test a new Vulkan 1.1 driver for Intel GM45 / GMA 4500MHD
(Gen4.5, `g4x`, PCI 8086:2a42) on a ThinkPad X200s (Core 2 Duo L9400, 3.7 GB RAM, Lubuntu 22.04,
glibc 2.35), developed from a Windows 10 desktop. No driver code is proposed here.

Conventions: `mesa/...` paths are relative to `third_party/mesa` (Mesa 27.0.0-devel, shallow clone
of 2026-11-22). **UNVERIFIED** marks anything not confirmed against a fetched source or the tree.
**ESTIMATE** marks numbers derived by reasoning rather than measured.

---

## 1. Bottom line

1. **There is no emulator for Gen4 graphics.** Every rendering result has to come from the real
   laptop. What the desktop *can* do is everything up to the ioctl boundary: Mesa's
   `intel_noop_drm_shim` accepts `INTEL_STUB_GPU_PLATFORM=g4x` (the only valid name for this
   hardware; `gm45`/`g45` are not in the table) and lets a driver initialise, compile shaders and
   build batches with `execbuffer2` no-oped. Combined with the genxml batch decoder (gen45.xml is
   in tree) and the ELK unit/assembler tests (which have a `gen4.5` folder), that gives a useful
   hardware-free loop for crashes, asserts, shader compilation and "golden batch" comparisons.
2. **Use current VK-GL-CTS, not the 2018-2019 `vulkan-cts-1.1.x` tags.** Khronos' own conformant
   product list shows Vulkan 1.0/1.1 submissions made with CTS 1.3.x/1.4.x in 2025 (e.g. PanVK,
   Vulkan 1.1, CTS 1.4.1.2). Mesa CI pins `vulkan-cts-1.4.7.1`. Tests for features a 1.1 driver
   does not expose return `NotSupported`, which is an allowed result.
3. **The full mustpass is not a development tool on this machine.** The current `vk-default`
   case lists total 432 MB of text in 196 files = **3,223,445 cases** (measured on `main`,
   2026-11-22, by downloading every file; the first draft's "217 MB / ~2 million" counted only the
   52 top-level files and missed the `image/`, `pipeline/` and `shader-object/` subdirectories -
   see the verification log). Mesa's hasvk Haswell job definition is configured for 1/10 of it
   (`DEQP_FRACTION: 10`) and comments that the full run "takes too long since the 1.3.7.0 CTS
   uprev" - note both definitions are dot-prefixed (hidden) templates that no job extends, so
   hasvk CTS is not actually executed by Mesa CI in this tree. On a 2-core 1.86 GHz Penryn a full
   run is a multi-day batch job (ESTIMATE). Plan around `deqp-runner` with baseline/skip/flake
   files, per-group case lists and fractions, exactly as Mesa CI does.
4. **"Conformant" is a legal status, not a test result.** Claiming it requires an executed Khronos
   Adopter Agreement and a reviewed submission (Vulkan adopter fee listed as USD 95,000 member /
   120,000 non-member). Mesa's documented route for individuals is to go through X.Org (a Khronos
   member via SFC). Until then the driver must not use the Vulkan trademark/logo to describe
   itself as conformant; Mesa's helper `vk_warn_non_conformant_implementation()` exists for
   exactly this state.
5. **Build in an Ubuntu 22.04 userland on the desktop, deploy with rsync to a private prefix.**
   The laptop's distro packages are too old for Mesa 27 in three places (meson 0.61.2 vs >= 1.7.0;
   wayland-protocols 1.25 vs >= 1.50; SPIRV-Tools 2022.1 vs >= 2024.1 if the CLC path is enabled),
   all of which have clean workarounds. Everything else Mesa needs is satisfied by jammy.
6. **The loader on 22.04 is 1.3.204, which predates `VK_DRIVER_FILES` (1.3.207).** Use
   `VK_ICD_FILENAMES` on the laptop, or both.
7. **The desktop currently cannot run WSL2 or Docker** (`HypervisorPresent=False`, firmware
   virtualisation enabled; `wsl.exe`, an "Ubuntu" distro registered as version 2, and Docker
   Desktop are all installed). Enabling the hypervisor is the lowest-friction fix. A no-hypervisor
   fallback that actually works is a VirtualBox/VMware Ubuntu 22.04 VM; cross-compiling Mesa from
   native Windows with clang + a sysroot is possible in principle but not recommended.
   **Correction (verification pass): VirtualBox 7.0.20 is already installed** at
   `C:\Program Files\Oracle\VirtualBox` (not on PATH, which is why the first pass missed it), and
   an Ubuntu-type VM already exists. That
   makes the no-hypervisor VM route available today and is also a plausible reason the Windows
   hypervisor is off. The guest's Ubuntu release is UNVERIFIED (the VM was not started).
8. **Realistic app targets are narrower than the task list suggests.** DXVK 1.10.3's D3D9
   front-end unconditionally enables `geometryShader`, `imageCubeArray`, `sampleRateShading`,
   `shaderCullDistance`, `textureCompressionBC`, `multiViewport` and `hostQueryReset`; crocus
   exposes none of GS/cube-arrays/sample-shading/cull-distance on gen < 6 and only one viewport.
   Zink needs a long list of post-1.1 extensions.
   vkcube, Sascha Willems basics, vkmark, vkQuake/vkQuake2/Quake3e are the plausible ladder.

---

## 2. Vulkan CTS (KhronosGroup/VK-GL-CTS)

### 2.1 Which CTS version for a Vulkan 1.1 driver

| Option | Evidence | Assessment |
|---|---|---|
| Old tags `vulkan-cts-1.1.0.3` ... `vulkan-cts-1.1.6.3` (branches `vulkan-cts-1.1.0` ... `1.1.6`) | GitHub refs API listing (fetched). Mustpass in that era lived under `external/vulkancts/mustpass/master`. | Era-correct but stale: years of test fixes missing, old toolchain assumptions (building with GCC 11+ UNVERIFIED), no longer accepted for new submissions (UNVERIFIED - the README does not state the validity window; the Khronos conformance process document does, and was not fetched). Not recommended. |
| Current release tag (`vulkan-cts-1.4.7.1` is newest tag seen; Mesa CI pins `DEQP_VK_VERSION=1.4.7.1`) | `mesa/.gitlab-ci/container/build-deqp.sh:26-27`; GitHub refs API | **Recommended.** Same binary Mesa CI uses, so Mesa's fails/skips lists are directly comparable. |
| `main` | Mesa CI also builds a `VK-main` variant from `DEQP_MAIN_COMMIT` | Only useful when chasing a test bug fixed upstream. |

Why a new CTS works for an old API version:

- The mustpass is a single list: `external/vulkancts/mustpass/main/vk-default.txt`, which is an
  index of 196 lines pointing at per-group files in `vk-default/`. **Corrected:** the top level
  of `vk-default/` has 55 *entries* = 52 files (217,128,685 bytes) + 3 subdirectories (`image/`
  33 files, `pipeline/` 101 files incl. two further subdirectories, `shader-object/` 10 files).
  All 196 indexed files together are **432,070,083 bytes and 3,223,445 case lines** on main
  (GitHub git-trees API on the `vk-default` tree, then every file downloaded and counted,
  2026-11-22). These numbers are for `main`; the `vulkan-cts-1.4.7.1` tag was not counted
  separately (UNVERIFIED that it is identical). There is no separate "1.1 mustpass" on main; the
  directory listing contains only `main/` (`src`, `vk-default.txt`, `vk-default/`,
  `vk-fraction-mandatory-tests.txt`, `vksc-*`, `waivers.xml`).
- The conformance criterion in the CTS README is that every test ends with an allowed status:
  `Pass`, `NotSupported`, `QualityWarning`, `CompatibilityWarning` or `Waiver`. Tests for
  functionality gated behind a newer API version or an unexposed extension/feature report
  `NotSupported`.
- Khronos' conformant-products list contains recent Vulkan 1.0/1.1 submissions against 1.3/1.4
  CTS: PanVK Mali-G610 Vulkan 1.1 with CTS 1.4.1.2 (2025-04-13), Qualcomm Vulkan 1.1 with CTS
  1.3.8.4 (2025-10-26), Imagination BXS-4-64 Vulkan 1.0 with CTS 1.3.8.4 (2025-08-02).

Caveat: newer CTS also *tightens* checks on old functionality. `dEQP-VK.info.device_mandatory_features`
and `dEQP-VK.api.info.*` verify the mandatory feature/limit set of whatever `apiVersion` the device
advertises, so advertising 1.1 on hardware that cannot meet a 1.1 mandatory limit fails immediately
and visibly. That is a feature: these tests are the cheapest "is 1.1 even claimable" oracle.

### 2.2 Building deqp-vk for x86_64 Linux

From the CTS README (fetched) and Mesa CI's recipe (`mesa/.gitlab-ci/container/build-deqp.sh:196-290`):

- Requirements: Git, Python 3 with `lxml`, **CMake >= 3.20.0**, a C++ toolchain; Ninja optional.
  Ubuntu 22.04 ships cmake 3.22.1, so the CTS builds inside a jammy userland without backports.
- Steps:
  ```sh
  git clone --depth 1 -b vulkan-cts-1.4.7.1 https://github.com/KhronosGroup/VK-GL-CTS
  cd VK-GL-CTS && python3 external/fetch_sources.py      # re-run after every checkout change
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DDEQP_TARGET=default \
        -DSELECTED_BUILD_TARGETS="deqp-vk" \
        -DDEQP_DISABLE_VK_VIDEO_TESTS=ON
  ninja -C build deqp-vk
  ```
  `fetch_sources.py` pulls zlib, libpng, jsoncpp, glslang, vulkan-docs, spirv-headers, spirv-tools
  (list per the README text mirrored in search results). Mesa CI passes `--insecure` because of
  certificate trouble on some mirrors; checksums are still verified.
  `SELECTED_BUILD_TARGETS` and `DEQP_DISABLE_VK_VIDEO_TESTS` are taken from Mesa's script; the
  latter avoids `fetch_video_*_samples.py` downloads that are irrelevant here.
- `DEQP_TARGET`: `default` auto-detects X11/XCB/Wayland (Mesa CI asserts all three are found).
  `docs/ci/drm-shim.rst` in Mesa names `-DDEQP_TARGET=vulkan_headless` for shim runs. For the
  laptop, `default` with X11 dev packages present gives working `dEQP-VK.wsi.xlib/xcb.*`; the
  README warns that `dEQP-VK.wsi` fails without a platform port.
- Size/time: the README's only number is that **a debug-info `deqp-vk` exceeds 700 MiB and links
  slowly with BFD/gold; LLD or mold are much faster**. Release builds are far smaller (size
  UNVERIFIED). Peak link RAM and wall-clock build time are not documented.
  ESTIMATE: tens of minutes on the 8-core desktop; many hours and a real risk of OOM at link on the
  3.7 GB laptop. **Build deqp-vk on the desktop (in the same jammy userland as Mesa) and copy the
  binary plus `mustpass/` and the `vulkan/` data directory to the laptop.** Do not build CTS on
  the laptop.
- Also build `testlog-to-xml` (Mesa CI's `tools` target) - `deqp-runner --testlog-to-xml` uses it
  to extract per-failure logs.

### 2.3 Running

Required options for a conformance-style run (README): `--deqp-caselist-file=<mustpass>`,
`--deqp-log-images=disable`, `--deqp-log-shader-sources=disable`. Useful: `--deqp-fraction=I,N`
(N in 1..16; the README on main says "the number of fractions must not exceed 16" for a
submission and requires `--deqp-fraction-mandatory-caselist-file=...vk-fraction-mandatory-tests.txt`
with it - the "at most 8" in the first draft came from a third-party mirror seen only as a
search snippet and does not match the README on main),
`--deqp-log-flush=disable` (speeds runs up), `--deqp-vk-device-id`, `--deqp-waiver-file`,
`-n/--deqp-case=<pattern>` for globbed subsets. Watchdog defaults quoted from the README: 300 s per
case, 30 s per iteration, watchdog disabled by default.

Smallest useful subsets (case names verified in the fetched `vk-default/*.txt`):

- `dEQP-VK.info.*` - 23 cases (`info.txt`, 800 bytes): `build`, `device`, `device_features`,
  `device_properties`, `device_extensions`, `device_mandatory_features`, `memory_limits`,
  `instance_extensions`, `physical_devices`, `platform`, ... Needs only instance/physical-device
  enumeration. These 23 are also the entire `vk-fraction-mandatory-tests.txt`.
- `dEQP-VK.api.smoke.*` - 8 cases: `create_sampler`, `create_shader`, `triangle`, `asm_triangle`,
  `asm_triangle_no_opname`, `unused_resolve_attachment`, `transfer`, `compute`.
  (`compute` will be `NotSupported`/fail territory on Gen4.5; whether Vulkan allows a
  no-compute queue is a spec question for another document - compute is mandatory in Vulkan 1.0,
  so this case is a known hard problem, not a skip. Verified against the spec source: "If an
  implementation exposes any queue family that supports graphics operations, at least one queue
  family of at least one physical device exposed by the implementation must support both
  graphics and compute operations" - Vulkan-Docs `chapters/devsandqueues.adoc`, VkQueueFlagBits
  description, line 1512 on main; and the Required Limits table gives non-zero core minimums
  for `maxComputeWorkGroupInvocations` (128), `maxPerStageDescriptorStorageBuffers` (4) and
  `maxPerStageDescriptorStorageImages` (4) - `chapters/limits.adoc`.)
- `dEQP-VK.api.version_check.*` - 3 cases.
- Then by group file size as a proxy for cost: `memory.txt` 0.5 MB / 6,402 cases, `glsl.txt`
  2.1 MB / 27,749 cases, `wsi.txt` 3.9 MB / 36,885, `draw.txt` 4.1 MB / 29,829 cases, ...
  `binding-model.txt` 22 MB / 152,469, `api.txt` 32.7 MB / 268,083 cases (of which
  `api.copy_and_blit` alone is 202,215), and the largest of all, missed by the first draft:
  **`pipeline/` 166.6 MB / 1,177,301 cases** (`pipeline.monolithic` 467,344; the
  `pipeline_library`, `fast_linked_library` and `shader_object_*` variants make up 709,921
  more, plus 36 `no_queues`; those variants are expected to be `NotSupported` on a driver without
  `VK_EXT_graphics_pipeline_library` / `VK_EXT_shader_object` - UNVERIFIED against CTS source).

### 2.4 Runtime on the X200s and how to cope

Facts:

- **Corrected (measured, not estimated):** 432,070,083 bytes of case names in 196 files =
  3,223,445 cases on main (134 bytes/case average). The first draft's "217 MB => 1.6-2.8 million"
  sampled 3 files and omitted the three subdirectories. Largest groups: `pipeline` 1,177,301,
  `api` 268,083, `shader_object` 243,870, `binding_model` 152,469, `transform_feedback` 133,719,
  `fragment_shading_rate` 110,923, `image` 105,646, `robustness` 98,465, `renderpasses` 81,952.
- Mesa's hasvk Haswell job definitions: `.hasvk-hsw-full` has `timeout: 2h` and the comment
  "Takes too long since the 1.3.7.0 CTS uprev"; `.hasvk-hsw` extends it and sets
  `DEQP_FRACTION: 10` (`mesa/src/intel/ci/gitlab-ci.yml:63-81`). **Corrected:** both names start
  with a dot, i.e. they are hidden GitLab templates, and a tree-wide grep finds no job extending
  either, so no hasvk CTS job runs in Mesa CI at this commit (the `.hasvk-manual-rules` they
  reference are therefore moot). The runner template they use, `.anholt-hsw-test`, sets
  `FDO_CI_CONCURRENT: 12` (`mesa/src/gallium/drivers/crocus/ci/gitlab-ci-inc.yml:12-17`), i.e.
  the 2 h budget was for 12 parallel deqp instances on a Haswell, not 2. How stale
  `hasvk-hsw-fails.txt` is relative to CTS 1.4.7.1 is UNVERIFIED.
- `deqp-runner.sh` in Mesa CI runs with `--jobs ${FDO_CI_CONCURRENT:-4}`, `--fraction`,
  `--fraction-start`, `--baseline`, `--skips`, `--flakes`
  (`mesa/.gitlab-ci/deqp-runner.sh:104-175`).

ESTIMATE for the L9400 (2 cores, no HT, slow single thread, GPU with tiny EU count, 3.7 GB RAM
shared with the iGPU): a large majority of cases will be `NotSupported` and return in
milliseconds, but shader-heavy groups compile through SPIR-V -> NIR -> ELK on the CPU for every
case. A complete pass is expected to take **days, not hours**. This must be measured on hardware
(see open questions); do not schedule milestones on it.

Strategies, in the order they should be adopted:

1. **deqp-runner** (`cargo install deqp-runner`, 0.24.0 on crates.io, which is also the version
   Mesa CI pins in `build-deqp-runner.sh:12`). It shards the case list across processes, isolates
   crashes (one crashed deqp process does not lose the run), reruns unexpected failures to detect
   flakes, and diffs against a baseline. README example shape:
   ```sh
   deqp-runner run --deqp ./deqp-vk --caselist mustpass/vk-default/glsl.txt \
       --output out/glsl --baseline baseline/glsl-fails.txt \
       --skips ci/g4x-skips.txt --flakes ci/g4x-flakes.txt \
       --testlog-to-xml ./testlog-to-xml --jobs 2 \
       -- --deqp-log-images=disable --deqp-log-shader-sources=disable
   ```
   (`--jobs`, `--fraction`, `--fraction-start` appear in Mesa's CI script; the crates.io README
   documents `--baseline`, `--flakes`, `--skips`, `--fraction`, suite TOML files and
   `failures.csv` as the baseline input.) It is a single self-contained Rust executable (not
   verified to be statically linked - a default cargo build links glibc dynamically, which is
   fine when built in the jammy userland); build it on the desktop and copy it over rather than
   installing a Rust toolchain on the laptop. crates.io metadata for 0.24.0 (published
   2026-10-12) declares `rust_version = 1.66`; jammy-updates ships rustc 1.75.0 / cargo 0.67.1
   and `rustc-1.80`/`rustc-1.85` packages (Launchpad, verification pass), so apt's toolchain
   should suffice (UNVERIFIED that every dependency crate builds with 1.75).
   Note `vk-default.txt` is an index of *file names*, not cases: for deqp-runner either pass the
   per-group files, or concatenate them as Mesa CI does into `mustpass/vk-main.txt`
   (`mesa/.gitlab-ci/container/build-deqp.sh:300-302`).
2. **Keep three text files per Mesa convention** - `<driver>-<gpu>-fails.txt` (expected failures,
   the baseline), `-skips.txt` (regexes never run: hangs, timeouts, irrelevant groups),
   `-flakes.txt`. In-tree examples closest to this project:
   - `mesa/src/intel/ci/hasvk-hsw-{fails,skips,flakes}.txt` (1819 / 7 / 6 lines). The skips file
     shows the pattern that matters most on fragile hardware: tests that hang the GPU and "take
     other tests out with them" are skipped by regex with a comment explaining why.
   - `mesa/src/gallium/drivers/crocus/ci/crocus-g41-{fails,skips,flakes}.txt` (246 / 8 / 35
     lines) with `deqp-crocus-g41.toml` - the GL baseline for G41, which is the same `g4x`
     platform (`mesa/include/pci_ids/crocus_pci_ids.h:8-14`). It is the best available prior for
     "what this hardware gets wrong even with a mature driver". Caveat (verification pass): the
     `.crocus-g41` job is a hidden template carrying the comment "System is dead at the moment.
     needs maintenance." (`mesa/src/gallium/drivers/crocus/ci/gitlab-ci-inc.yml:19-27`), so
     these baselines are not being refreshed and their age relative to current Mesa/CTS is
     UNVERIFIED.
   - Suite TOML shape: `mesa/src/intel/ci/deqp-hasvk-hsw.toml` (4 lines: binary, caselists,
     `renderer_check`).
3. **Run by group, smallest first**, and only promote a group into the nightly set once its
   baseline is stable. Skip whole groups that can never apply (ray tracing, video, mesh shading,
   fragment shading rate, sparse, ...) by regex in the skips file - they would only be
   `NotSupported`, but enumerating hundreds of thousands of them still costs time.
4. **Fractions for regression runs**: `--fraction 10` or higher nightly on the laptop, full group
   lists only at milestone gates. Use `--jobs 2` at most; with 3.7 GB RAM and each deqp-vk process
   holding its own driver + shader compiler state, `--jobs 1` may be necessary for memory-heavy
   groups (UNVERIFIED, needs measurement).
5. **Set `MESA_VK_IGNORE_CONFORMANCE_WARNING=1`** in test runs so the non-conformance warning
   does not pollute logs (`mesa/src/vulkan/util/vk_util.c:76-84`; Mesa CI sets it for hasvk in
   `gitlab-ci.yml:74`).
6. **Run the same lists against the drm-shim on the desktop first** (section 4.5): crashes and
   asserts reproduce without hardware at roughly 30x the speed (ESTIMATE, same basis as 5.6).

### 2.5 Conformance and trademark rules, in brief

Sources: Khronos adopters page (fetched), CTS README (fetched), `mesa/docs/conform.rst`.

- "Companies that implement a Khronos API standard must pass conformance tests defined by Khronos
  before you can use the name or logo of the standard." Membership is not required to become an
  Adopter, but the Adopter Agreement and fee are.
- Vulkan adopter fees as listed: subscription USD 95,000 (members) / 120,000 (non-members);
  renewal 60,000 / 75,000. The page lists no open-source or hobbyist waiver.
- Process: sign Adopters Agreement -> pay -> get Adopters-area access -> run tests and upload the
  results package -> working-group review -> may claim conformance and use the trademark.
- Submission package (CTS README): full `TestResults.qpa` for every fraction and driver build,
  `git status`/`git log` of the CTS tree, any patches (which must already be upstream or waived),
  and a `STATEMENT-<adopter>` file with `CONFORM_VERSION`, `PRODUCT`, `CPU`, `OS`; built from a
  clean release tag; packaged as `VK<major><minor>_<adopter>[_info].tgz`.
- Mesa's guidance: "Mesa as a project does not get certified conformant... individual driver teams
  run the conformance tests and submit their results". For individuals: "X.Org is a member through
  the Software Freedom Conservancy, and they can help submit your conformance results" - contact
  the X.Org board. That path presupposes the driver is part of Mesa/X.Org's umbrella
  (UNVERIFIED whether an out-of-tree fork qualifies).
- Practical rule for this project: describe the driver as "implements Vulkan 1.1, not conformant,
  passes N% of CTS x.y.z group G", never as "Vulkan 1.1 conformant" and never with the Vulkan
  logo. Developers and applications *using* the API need no adopter status. This is a summary, not
  legal advice; the Khronos Conformance Process Document and Trademark Guidelines were not fetched
  (UNVERIFIED in detail).
- The Mesa convention for the interim state is in tree: hasvk logs "Haswell Vulkan support is
  incomplete" and treats gen7 as alpha (`mesa/src/intel/vulkan_hasvk/anv_device.c:1608-1625`), and
  common code offers `vk_warn_non_conformant_implementation()`.

---

## 3. Other test and demo content, graded by difficulty

"Needs" lists what the driver must have working. Version/feature requirements are from fetched
READMEs or source where stated; anything else is marked.

| Tier | Content | Needs | Notes / evidence |
|---|---|---|---|
| 0 | `vulkaninfo` (Vulkan-Tools) | ICD loads, instance, physical-device queries, format/property tables | jammy ships vulkan-tools 1.3.204. No rendering. Run with `--summary` first. |
| 0 | `dEQP-VK.info.*` (23 cases), `dEQP-VK.api.version_check.*` | Same as above | Includes `device_mandatory_features`: first objective check of the 1.1 claim. |
| 1 | `dEQP-VK.api.smoke.create_sampler/create_shader`, `dEQP-VK.api.device_init.*` (258 cases), `dEQP-VK.api.object_management.*` (`...single.*` is 94 cases; group contents otherwise UNVERIFIED), `dEQP-VK.memory.allocation.*` (202), `dEQP-VK.memory.mapping.*` (4,466) | Device, queues, BO allocation, mapping; no batches | Runs fully on the desktop under the drm-shim. |
| 2 | `dEQP-VK.api.smoke.triangle`, `asm_triangle`; `dEQP-VK.api.copy_and_blit.*` small subset; Sascha Willems `triangle` (explicitly Vulkan 1.0) | First real batch: pipeline state, VS+FS through ELK, render target, readback | First gate that needs the laptop. Offscreen (no WSI) in deqp. |
| 3 | `vkcube` / `vkcubepp` (Vulkan-Tools) | Swapchain on X11 (xcb/xlib), depth, textures, UBO, presentation | Vulkan-Tools main builds `vulkaninfo`, `vkcube`, `vkcubepp`; needs CMake >= 3.22.1 and Python >= 3.10 (both satisfied by jammy). Use the jammy `vulkan-tools` package first. |
| 3 | `dEQP-VK.wsi.xcb/xlib.*` | WSI correctness | Requires deqp built with an X11 platform. |
| 4 | `dEQP-VK.glsl.*` (27,749 cases), `dEQP-VK.draw.*` (29,829), `dEQP-VK.pipeline.monolithic.*` (467,344 - by far the largest; start with sub-groups), `dEQP-VK.renderpasses.*` (81,952; corrected - there is no `dEQP-VK.renderpass.*` group on main), `dEQP-VK.texture.*` (25,669) | Breadth: shader compiler, blend/depth/stencil, vertex input, sampler state | The main bring-up body. `glsl` mostly stresses ELK, which is mature; `pipeline`/`draw` stress the new state-emission code. Build baselines group by group. |
| 4 | Sascha Willems "Basics": pipelines, descriptorsets, dynamicuniformbuffer, pushconstants, specializationconstants, texture, texturearray, texturecubemap, texture3d, inputattachments, subpasses, offscreen, stencilbuffer, vertexattributes | One Vulkan concept each, visual result | Order from the fetched README. `texturecubemaparray` needs `imageCubeArray` (not expected on Gen4.5). `--benchmark` mode gives repeatable frame counts. |
| 4 | vkrunner / Amber shader tests; piglit's Vulkan tests | Minimal single-draw reproducers | Mesa docs name vkrunner and Amber as the way to isolate a single bad draw (`mesa/docs/graphics-debugging/debugging-misrenderings-crashes.rst:22,519`). Use for writing permanent regression tests for each hardware quirk found. Piglit's vulkan profile runs vkrunner scripts (UNVERIFIED which profile name; jammy piglit is a 2022 snapshot). |
| 4 | Crucible (Mesa) | Small, readable Vulkan tests written by the anv authors | Listed in `mesa/docs/ci/index.rst:154`. The freedesktop GitLab blocked automated fetches (Anubis), so current state/requirements are UNVERIFIED. |
| 5 | `vkmark` | Model loading, several pipelines, post-processing scenes; XCB/Wayland/KMS backends | "Extensible Vulkan benchmarking suite with targeted, configurable scenes"; single scene via `vkmark -b vertex:duration=5.0`; needs C++17, glm, assimp. Not packaged for jammy (Launchpad query returned no jammy source) - build it. Required Vulkan version not stated in README (UNVERIFIED). |
| 6 | vkQuake2 (kondrak) | Fixed-function-style renderer, lightmaps, MSAA optional | README lists Raspberry Pi 4 / V3DV as a supported target, which is strong evidence of low feature requirements. No minimum Vulkan version stated. |
| 6 | Quake3e Vulkan renderer (ec-) | Similar class; optional FBO/MSAA/HDR/bloom paths (`r_fbo`, `r_hdr`) | README does not state requirements (UNVERIFIED). Disable `r_fbo` first. |
| 6 | vkQuake (Novum) | More demanding: many pipelines, compute for some paths (UNVERIFIED), heavier shaders | README: Linux needs Vulkan SDK >= 1.2.162 *to build*; meson >= 1.3.0 or `make`; RT features are optional. Minimum device API version not stated (UNVERIFIED - check `vkCreateInstance`/feature checks in source before promising it). |
| 7 | Zink on the new driver + piglit/glmark2 | See below | Late-stage integration test, not a bring-up tool. |
| 8 | DXVK / ANGLE / toolkits | See below | Mostly out of reach; listed to set expectations. |

### 3.1 Zink as an integration test

`mesa/docs/drivers/zink.rst:36-79` lists the *base* requirements for Zink (GL 2.1): Vulkan 1.0
plus `logicOp`, `fillModeNonSolid`, `alphaToOne`, `shaderClipDistance`, `independentBlend`, and the
device extensions `VK_KHR_maintenance1`, **`VK_KHR_maintenance5`**, `VK_KHR_create_renderpass2`,
`VK_KHR_imageless_framebuffer`, **`VK_KHR_timeline_semaphore`**, **`VK_KHR_dynamic_rendering`**,
`VK_EXT/KHR_robustness2` with `nullDescriptor`, `VK_EXT_custom_border_color` with
`customBorderColorWithoutFormat`, `VK_EXT_provoking_vertex`, `VK_EXT_line_rasterization` (all six
line modes), `VK_KHR_swapchain_mutable_format`, `VK_EXT_border_color_swizzle`,
`VK_KHR_descriptor_update_template`, plus `VK_EXT_scalar_block_layout` (or 1.2) and
`VK_KHR_external_memory` for DRI.

Consequences:

- A bare Vulkan 1.1 driver does **not** run Zink. Zink becomes available only after a substantial
  set of 1.2/1.3-era extensions is implemented. Several are largely provided by Mesa's common
  Vulkan runtime when a driver is built on it (dynamic rendering, timeline semaphores emulated
  over syncobj/`vk_sync_timeline`, renderpass2 - see `mesa/src/vulkan/runtime/`), others need
  hardware answers (custom border colour, null descriptors, `independentBlend`, `logicOp`).
  Which of these Gen4.5 can satisfy is for the hardware-capability document.
- The docs warn these are "not all validated"; missing ones produce misrendering or crashes
  rather than a clean refusal. So Zink failures are ambiguous evidence early on.
- Value once it works: piglit `quick`/`gpu` and glmark2 (jammy: 2021.02) through Zink can be
  diffed against crocus on the same machine, which is the only available *reference
  implementation on identical hardware*. That A/B comparison (crocus image vs Zink-on-new-driver
  image) is worth planning for even if Zink arrives late.

### 3.2 DXVK

- **DXVK 3.x (current)**: wiki "Driver support" (fetched) - requires **Vulkan 1.4**, Wine >= 10.1,
  plus `VK_EXT_depth_clip_enable`, `VK_KHR_maintenance5/6`, `VK_KHR_load_store_op_none`,
  `VK_EXT_robustness2`, `VK_EXT_transform_feedback`, descriptor indexing, 8/16/64-bit ints,
  `scalarBlockLayout`, 256 bytes of push constants. Out of the question.
- **DXVK 2.x**: required Vulkan 1.3 per the task brief and general knowledge; the current wiki page
  no longer documents 2.x (UNVERIFIED against a fetched source). Out of the question either way.
- **DXVK 1.10.3 (legacy)**: wiki: "Legacy versions of DXVK require a Vulkan 1.1 capable driver";
  source confirms `appInfo.apiVersion = VK_MAKE_VERSION(1, 1, 0)`
  (`src/dxvk/dxvk_instance.cpp:132` @ v1.10.3). Instance extensions (**corrected**): only
  `VK_KHR_surface` is `DxvkExtMode::Required`; `VK_KHR_get_surface_capabilities2` and
  `VK_EXT_debug_utils` are `Optional` (`src/dxvk/dxvk_extensions.h:319-323` @ v1.10.3).
  Required *device* extensions
  (`DxvkExtMode::Required` in `src/dxvk/dxvk_extensions.h:304,307` @ v1.10.3):
  `VK_KHR_image_format_list`, `VK_KHR_swapchain`. So far plausible. **But** the D3D9 front-end's
  `D3D9DeviceEx::GetDeviceFeatures` (`src/d3d9/d3d9_device.cpp:3890-3952` @ v1.10.3) sets these to
  `VK_TRUE` unconditionally:
  `geometryShader` ("used for some meta ops"), `robustBufferAccess`,
  `shaderStorageImageWriteWithoutFormat`, `imageCubeArray`, `depthClamp`, `depthBiasClamp`,
  `fillModeNonSolid`, `sampleRateShading`, `shaderClipDistance`, `shaderCullDistance`,
  `textureCompressionBC`, `extHostQueryReset.hostQueryReset`, `occlusionQueryPrecise`,
  and (SM3 block, read in the verification pass) `multiViewport`, `independentBlend`,
  `fullDrawIndexUint32`.
  **Corrected mechanism:** the D3D9 path does *not* call `DxvkAdapter::checkFeatureSupport`
  (its only caller at v1.10.3 is `src/d3d11/d3d11_device.cpp:1919`); D3D9 passes the struct
  straight to `dxvkAdapter->createDevice(...)` (`src/d3d9/d3d9_interface.cpp:336`), so the
  rejection comes from the driver's own `vkCreateDevice` returning
  `VK_ERROR_FEATURE_NOT_PRESENT`, surfacing as `DxvkError("DxvkAdapter: Failed to create
  device")`. The outcome is the same; a driver that silently accepted unsupported features
  would get further and then misrender.
  For comparison, crocus on this hardware reports GLSL 1.40 for gen < 6,
  `max_geometry_output_vertices = 0` for gen < 6, `fs_sample_variables` only for gen >= 7, storage
  buffers/images only for gen >= 7 (`mesa/src/gallium/drivers/crocus/crocus_screen.c:190,356-358,369`),
  `cull_distance`, `sample_shading`, `cube_map_array` and `texture_multisample` only for
  gen >= 6 (same file, l.326-340), `max_viewports = 1` for gen < 6 (l.368) and `compute` only for
  gen >= 7 (l.311-321).
  **Verdict: D3D9 via unmodified DXVK 1.10.3 is not plausible on Gen4.5** unless the driver
  emulates geometry shaders, cube arrays, storage-image writes and cull distance in software or
  falsely advertises them - or DXVK is patched to drop those requirements. Wine's own
  wined3d-on-OpenGL via crocus remains the realistic D3D9 path on this machine.

### 3.3 ANGLE, Chromium, GTK4, Qt

- **ANGLE Vulkan backend**: source comment in `vk_renderer.cpp` (fetched): "ANGLE specifically
  limits its core version to Vulkan 1.1 and relies on availability of extensions";
  `kPreferredVulkanAPIVersion = VK_API_VERSION_1_1`. An AOSP ANGLE commit message describes 1.1 as
  "already the minimum required version for ANGLE". So the *version* matches this project's target
  exactly; the extension/feature set ANGLE needs for GLES 2/3 on top of that was not enumerated
  (UNVERIFIED) and is likely the real obstacle. Mesa CI runs ANGLE-on-anv dEQP-GLES as a test
  suite (`mesa/src/intel/ci/deqp-anv-*-angle.toml`), which is a ready-made template if ANGLE
  ever starts on this driver.
- **Chromium**: uses ANGLE and Skia; Skia's Ganesh backend requires Vulkan 1.1 (commit title
  "[vulkan] Require Vulkan 1.1 in Ganesh" surfaced by search, not fetched). Chromium on Linux
  applies its own GPU blocklist and would not select Vulkan on this hardware by default
  (UNVERIFIED). Not a test target.
- **GTK4**: the GSK Vulkan renderer became default (on Wayland) in GTK 4.15 per Phoronix; the
  target laptop runs X11 with jammy's GTK 4.6, so it is not in play by default. Exact Vulkan
  requirements of GSK's `vulkan` renderer were not found (UNVERIFIED). `GSK_RENDERER=vulkan` on a
  newer GTK would be an interesting late test, nothing more.
- **Qt 6 RHI Vulkan**: requirements not researched to a citable source (UNVERIFIED).

---

## 4. Debug tooling for i965-class hardware

### 4.1 `INTEL_DEBUG` flags that matter for elk/crocus-class code

Parsed in `mesa/src/intel/dev/intel_debug.c:52-130`; documented in `mesa/docs/envvars.rst:551+`.
The table is shared by all Intel drivers; a new driver gets the flags by calling
`INTEL_DEBUG(DEBUG_x)` like crocus does.

| Flag | Bit | Use on Gen4.5 |
|---|---|---|
| `bat` | `DEBUG_BATCH` | Decode every submitted batch through genxml (crocus: `crocus_batch.c`). Frame-windowed with `INTEL_DEBUG_BATCH_FRAME_START/STOP`. The primary tool. `INTEL_DECODE=+color,-floats` tunes output. |
| `submit` | `DEBUG_SUBMIT` | Log each execbuf. |
| `sync` | `DEBUG_SYNC` | Wait for each batch to finish before continuing: turns "hang somewhere later" into "hang at this batch". |
| `buf` | `DEBUG_BUFMGR` | BO allocation/relocation tracing. |
| `color` | `DEBUG_COLOR` | Coloured decode. |
| `vs`, `fs`/`wm`, `shaders` | `DEBUG_VS`, `DEBUG_WM` | Dump NIR and generated EU assembly per stage. |
| `sf`, `clip` | `DEBUG_SF`, `DEBUG_CLIP` | **Gen4/5-specific**: dump the fixed-function-replacement SF and CLIP kernel programs (`elk_compile_sf.c`, `elk_compile_clip.c`). |
| `urb` | `DEBUG_URB` | **Gen4/5-specific**: URB partitioning decisions (crocus `crocus_state.c`). URB overflow is a classic gen4 failure. |
| `gs` | `DEBUG_GS` | On gen4/5 the GS stage is driver-generated (primitive decomposition); useful for quads/line-loop style lowering. |
| `ann`, `hex`, `nocompact` | | Annotate assembly with IR, add raw hex, disable instruction compaction (G45 has compaction; `nocompact` makes dumps diffable and rules out compaction bugs). |
| `optimizer` | `DEBUG_OPTIMIZER` | Dump shader IR after each backend pass. |
| `spill_fs`, `spill_vec4` | | Force register spilling - stress the spill path, which Gen4 hits early (few registers, no scratch headers niceties). |
| `perf` | `DEBUG_PERF` | Performance warnings (fallbacks, recompiles, URB reallocs). |
| `reemit` | `DEBUG_REEMIT` | Re-emit all state every draw (crocus `crocus_draw.c`): distinguishes dirty-tracking bugs from state-content bugs. Extremely valuable for a new state emitter. |
| `nofc`, `nohiz`, `noccs` | | Mostly irrelevant (no HiZ/CCS on Gen4). |
| `blorp` | `DEBUG_BLORP` | BLORP operation tracing if BLORP is used for blits/clears. |
| `mda`, `shader-hash`, `shaders-lineno` | | Newer shader-debug-archive tooling; applicability to ELK UNVERIFIED. |
| `fs8`/`fs16` (via `INTEL_SIMD_DEBUG`) | | Restrict FS dispatch widths (`intel_debug.c:138-155`). Verification pass: **ELK does not consult `fs8`/`fs16`** - there is no use of `DEBUG_FS_SIMD8/16` under `src/intel/compiler/elk`; the FS path only reads `intel_simd_overridden` to force SIMD32 (`elk_fs.cpp:6716-6717`), and only the compute path filters widths (`elk_simd_selection.cpp:47`). So this variable is not a usable knob for Gen4.5 fragment shaders. |

Also: `INTEL_NO_HW=1` "prevents batches from being submitted to the hardware. This is useful for
debugging hangs" (`envvars.rst:823`; crocus honours `devinfo.no_hw` in `crocus_batch.c`). With
`INTEL_DEBUG=bat` this yields a batch dump from the laptop without risking a hang.

### 4.2 Batch decoding and AUB tooling - what works for Gen4

- **genxml**: `mesa/src/intel/genxml/gen40.xml`, `gen45.xml`, `gen50.xml` are present. The decoder
  loads by `devinfo->verx10` (`mesa/src/intel/decoder/intel_decoder.c:977-997`).
- **In-driver decode** (`intel_batch_decode_ctx_init_elk`): used by crocus, iris, hasvk and
  `intel_tools.c`; ELK disassembly of kernels referenced from the batch is wired in
  (`mesa/src/intel/decoder/intel_batch_decoder_elk.c`). This is the path a new driver should
  reuse. Requires expat at build time, otherwise the stub decoder is linked
  (`mesa/src/intel/decoder/meson.build:12-26`). jammy has expat 2.4.7.
- **`aubinator`**: accepts `--gen=g4x` (error text lists "lpt, brw, g4x, ilk, snb, ..." at
  `mesa/src/intel/tools/aubinator.c:316-322`). So an AUB file for g4x can be *decoded*.
- **`intel_dump_gpu`** (LD_PRELOAD capture to AUB): the writer has an explicit legacy
  (ring-buffer, non-execlists) path selected for `ver < 8` (`aub_write.h:108-110`,
  `aub_write.c:139-142, 570-601, 764-830`) and uses 32-bit addresses for `ver < 8`
  (`aub_write.c:155`). Nothing in the code rejects gen4, so capture is *expected* to work, but no
  evidence was found that anyone exercises it on gen4 today. **UNVERIFIED on hardware.**
  (Verification pass: `intel_dump_gpu.c:122` calls `intel_get_device_info_from_fd(fd, &devinfo,
  -1, -1)`, i.e. no generation bound, which supports "nothing rejects gen4". Two caveats in the
  legacy path: its GTT setup is commented "The max we can handle is 64M" (`aub_write.c:574`),
  and `aub_file_init` writes the `GFX_MODE` "execlist enable" registers unconditionally
  (`aub_write.c:161-163`), even for ver < 8 - harmless for decode-only use, but a sign the path
  is not maintained for old hardware.)
  Simulator replay of AUBs is irrelevant here (Intel's internal simulator is not public and the
  context images in tree are gfx8/gfx10 only).
- **`aubinator_error_decode`** (the modern `intel_error_decode`): reads the i915 error state from
  `/sys/class/drm/card0/error` (README: `mesa/src/intel/tools/README.md`), and has explicit
  gen4/5 handling (`print_i965_fence` for `ver == 4 || ver == 5`,
  `aubinator_error_decode.c:228-232`). This is the tool for every GPU hang: copy the error file
  immediately after a hang (it is one-shot until cleared by writing to it - kernel behaviour
  stated from memory, UNVERIFIED in this pass), decode on the desktop.
  The README's literal path is `/sys/devices/pci0000:00/0000:00:02.0/drm/card0/error`.
  Requires a kernel with `CONFIG_DRM_I915_CAPTURE_ERROR=y` - to be checked in the custom 6.8.12
  config. (Upstream v6.8 `drivers/gpu/drm/i915/Kconfig:89-99` has it `default y`, so it is on
  unless the custom config turned it off. v6.8 `gt/intel_reset.c:677-697` selects
  `g4x_do_reset` for `IS_G4X`, which includes GM45 per `i915_drv.h:526-527`, so a GPU reset
  path exists for this chip; whether it recovers reliably still needs hardware.)
- `intel_error2hangdump` / `intel_hang_replay`: replay path is execlists-era; applicability to
  gen4 UNVERIFIED and unlikely.
- Build the tools with `-Dtools=intel,drm-shim` (`mesa/meson.options:564-570`); Intel tools
  require expat and `program_invocation_name` (glibc) (`mesa/meson.build:1792, 1947`).

### 4.3 intel-gpu-tools on Gen4

- jammy ships intel-gpu-tools 1.26. `intel_reg` (register dump/read/write), `intel_gpu_top`,
  `intel_gpu_frequency` etc. come from it.
- `intel_gpu_top` depends on the i915 PMU. Search results show a 2024 IGT patch titled
  "tools/intel_gpu_top: Fix intel_gpu_top for pre-snb" (requested-frequency counter check broke
  it "completely" on pre-SNB) and a kernel series re-adding PMU support for gen2; the patch page
  itself returned 403 and was not read. Interpretation: gen4 is intended to work, was broken for a
  period, and **the jammy 1.26 build may or may not work with kernel 6.8.12 - UNVERIFIED, needs
  hardware.** If it fails, build current IGT from source in the jammy userland.
- `intel_reg dump` and reading `INSTDONE`/`IPEHR`/`ACTHD` after a hang is the classic gen4
  workflow; the same registers appear in the error state, so the error state is preferred.
- Kernel-side: `/sys/kernel/debug/dri/0/i915_*` debugfs entries (availability depends on kernel
  config, UNVERIFIED for this kernel); `dmesg` for `GPU HANG` / reset messages; `drm.debug=0x02`.

### 4.4 Emulation and simulators: none for Gen4

- **QEMU** has no Intel iGPU device model (its display devices are VGA/virtio-gpu/QXL etc.).
  No source was found in this pass that states this explicitly; it is asserted from general
  knowledge of QEMU's device list (**UNVERIFIED by citation**, but high confidence).
- **GVT-g** (mediated passthrough, would still need real hardware) starts at Broadwell: Intel's
  support article says "Broadwell and later"; Arch wiki: 5th to 10th gen, now deprecated; the
  Intel repo is archived. No use for Gen4.
- **Intel's internal simulator** is what the AUB tooling and "simulator-backed drm-shim" language
  in `mesa/src/drm-shim/README.md` refer to. It is not public, and the tree's context templates
  cover gfx8/gfx10 only.
- **Conclusion**: all pixel-producing tests run on the laptop. A second Gen4.5 machine (any
  G41/G43/G45/Q45 desktop board - same `g4x` platform, `crocus_pci_ids.h:9-14`) would be a cheap,
  faster test host with identical graphics hardware semantics and is worth considering.

### 4.5 What can be tested on the desktop without hardware

1. **Compile + link** of the driver, with `-Dbuild-tests=true`.
2. **ELK unit tests**: `intel_compiler_elk_tests` gtest binary (EU compaction, EU validation,
   cmod/copy propagation, vec4 passes, SIMD selection, ...) and the assembler round-trip tests
   `elk_asm_gfx4`, `elk_asm_gfx4.5` (`mesa/src/intel/compiler/elk/meson.build:150-234`, test data
   in `elk/tests/gen4`, `gen4.5`). Run with `meson test -C build --suite intel`.
3. **genxml tests**: `genxml_test` (`mesa/src/intel/decoder/meson.build:76-121`).
4. **Null-hardware runs via the Intel drm-shim**:
   - Built when `-Dtools=drm-shim` (`mesa/src/intel/tools/meson.build:181-198`) as
     `libintel_noop_drm_shim.so` plus the `intel_stub_gpu` wrapper script.
   - Platform selection (`intel_noop_drm_shim.c:566-596`): `INTEL_STUB_GPU_JSON` (serialised
     devinfo) > `INTEL_STUB_GPU_DEVICE_ID` (hex PCI id) > `INTEL_STUB_GPU_PLATFORM` (name,
     default `skl`). Names come from `name_map[]` in `mesa/src/intel/dev/intel_device_info.c:47-86`:
     **`g4x` -> 0x2a42** is the entry for this exact chip. Other pre-gen6 names: `lpt` (0x27a2),
     `brw` (0x2a02), `ilk` (0x0042). **`gm45`, `g45`, `ctg` are not valid names.**
     `INTEL_STUB_GPU_DEVICE_ID=2a42` is equivalent.
   - The shim has pre-gen6 awareness: `I915_PARAM_HAS_ALIASING_PPGTT` returns
     `I915_GEM_PPGTT_NONE` for `ver < 6` (`intel_noop_drm_shim.c:236-242`). `EXECBUFFER2`,
     `GEM_WAIT`, `GEM_BUSY`, `MADVISE` are no-ops; BOs are real CPU memory that can be mapped.
   - Usage: `intel_stub_gpu -p g4x <cmd>` or
     `LD_PRELOAD=.../libintel_noop_drm_shim.so INTEL_STUB_GPU_PLATFORM=g4x <cmd>`; `-g` runs
     under gdb. Mesa documents the approach for CI reproduction in `mesa/docs/ci/drm-shim.rst`
     ("All rendering execution is no-oped ... tests will often run to completion, which is usually
     enough to reproduce crashes and assertion failures"), with deqp built for
     `vulkan_headless`.
   - Limits (`mesa/src/drm-shim/README.md`): no X11 fd passing (so no WSI/DRI3 path), glibc-
     specific interception, can confuse gdb. Queries/readbacks return garbage, so image-comparing
     tests fail; the value is crash/assert/validation coverage and batch capture.
   - **Not yet proven**: that any existing driver actually starts under `-p g4x`. Crocus is the
     only in-tree driver that accepts gen4; trying `intel_stub_gpu -p g4x` with crocus +
     `INTEL_DEBUG=bat` is the first toolchain smoke test and also produces reference batches for
     the new driver (UNVERIFIED until run).
     Verification pass, static evidence only (still not run - no Linux environment was
     available): crocus accepts ver 4..8 (`crocus_screen.c:561`); every `DRM_IOCTL_I915_*`
     that crocus, `src/intel/dev/i915` and `src/intel/common/i915` issue has an entry in the
     shim's ioctl table (`intel_noop_drm_shim.c:531-564`); GETPARAMs the shim does not know
     (`HUC_STATUS`, `SLICE_MASK`, `SUBSLICE_MASK`, `HAS_CONTEXT_FREQ_HINT` are referenced by Mesa
     but absent from `intel_noop_drm_shim.c:221-309`) print "Unknown DRM_IOCTL_I915_GET_PARAM"
     and return -1 - whether every gen4 path tolerates that is UNVERIFIED;
     `mesa/bin/drm-shim.py:125-134` lists `g4x`
     among its known Intel targets; and Mesa CI does run crocus under this shim for shader-db,
     but only for `hsw` and newer (`mesa/.gitlab-ci/run-shader-db.sh:52-60`: "hsw bdw skl mtl lnl
     ptl"). Nothing in tree exercises a pre-gen6 shim run.
5. **Golden-batch tests**: run a fixed test (e.g. `dEQP-VK.api.smoke.triangle`) under the shim
   with `INTEL_DEBUG=bat,nocompact` and diff the decoded text against a checked-in expectation, or
   against crocus rendering the equivalent GL scene. This catches unintended state-emission
   changes at desktop speed. (Technique proposed here; not an existing Mesa test type.)
6. **Vulkan validation layers + the driver under the shim** to catch the driver returning
   spec-invalid properties (layers validate app usage, not drivers, so the value is limited to
   `vulkaninfo`/property sanity).
7. **Sanitizers / valgrind**: `-Db_sanitize=address,undefined` builds on the desktop under the
   shim; `intel_stub_gpu --valgrind`. Far too slow to be practical on the laptop.
8. **shader-db / fossilize replays** against `g4x` for compiler coverage - the documented purpose
   of `intel_stub_gpu` (`mesa/src/intel/tools/README.md`).

---

## 5. Build and deploy loop

### 5.1 The glibc problem

The laptop has glibc 2.35 (Ubuntu 22.04). Binaries linked on a newer distro reference newer
versioned symbols (`GLIBC_2.36+`, newer `libstdc++` `GLIBCXX_*`) and fail to load. Options:

| Approach | Verdict |
|---|---|
| Build inside an **ubuntu:22.04 container / WSL distro / VM / chroot** | Recommended. Identical glibc, libstdc++, libdrm, libxcb, expat, zstd as the target; `apt` gives every -dev package; binaries copy over unmodified. WSL already offers "Ubuntu 22.04.5 LTS" as a distro (Microsoft Learn list). |
| Newer distro + sysroot of jammy (`--sysroot`, meson cross file) | Works, more moving parts; meson's cross mode needs native builds of code generators (Mesa docs `meson.rst:461-520`). Only worth it if a newer compiler is wanted *and* a container is impossible. |
| Build natively on the laptop | Works, slow (5.6). Keep as the fallback and for one-file fixes. |
| Static-link everything | Not applicable to an ICD that must share libdrm/libxcb/libwayland state with the process. |

Use the same jammy userland to build **deqp-vk**, **deqp-runner**, **Vulkan-Tools/vkmark/demos**
and **IGT** if needed, for the same reason.

### 5.2 Mesa 27 requirements vs Ubuntu 22.04 (jammy)

Mesa minimums from `mesa/meson.build` (line numbers given); jammy versions from the Launchpad
`getPublishedSources` API (queried 2026-11-22).

| Dependency | Mesa 27 requires | jammy has | Status / fix |
|---|---|---|---|
| meson | `>= 1.7.0` (l.9) | 0.61.2 | **Too old.** `pip3 install --user meson` (ninja 1.10.1 from apt is fine, UNVERIFIED against a stated minimum). |
| Python | `>= 3.10` (l.1160) | 3.10 | OK (exactly at the floor). |
| python mako | `>= 0.8` (l.1170) | 1.1.3 | OK. |
| python yaml | any (l.1173) | PyYAML 5.4.1 | OK. `packaging` or distutils also needed (l.1234) - `python3-packaging` from apt. |
| GCC | `>= 8.0.0` (`docs/install.rst:30`) | 11.4.0 (12.3 available) | OK. |
| flex / bison | 2.5.35 / 2.4.1 (`docs/install.rst:46`) | 2.6.4 / 3.8.2 | OK. |
| libdrm | `>= 2.4.109` base (l.779); `intel` 2.4.75 only for gallium i915; amdgpu 2.4.133 only for AMD | 2.4.113 (updates) | OK for an Intel-only build. If a newer one is ever needed: `-Dallow-fallback-for=libdrm` builds the meson wrap subproject (`meson.options:897-904`, l.805-818). |
| zlib | `>= 1.2.3` (l.1897) | 1.2.11 (UNVERIFIED exact) | OK. |
| zstd | optional (l.1914) | 1.4.8 | OK. |
| expat | required for Intel tools/decoder (l.1945-1961) | 2.4.7 | OK. |
| libglvnd | `>= 1.3.2` (l.694), only with GL/glvnd | 1.4.0 | OK (not needed for a Vulkan-only build). |
| libx11 | `>= 1.6` (l.2341; comment notes "U22.04 has 1.7") | 1.7.5 | OK. |
| xcb-dri3 / xcb-present | `>= 1.13` (l.2338-2340); 1.17 enables newer paths (l.2377) | libxcb 1.14 | OK. |
| xshmfence | `>= 1.1` (l.2343) | 1.3 | OK. |
| xrandr | `>= 1.3` (l.2342) | 1.5.2 | OK. |
| wayland-client/server | `>= 1.18` (l.2288-2289) | 1.20.0 | OK. |
| wayland-protocols | **`>= 1.50`** (l.2287) | 1.25 | **Too old.** The target is X11: configure `-Dplatforms=x11` and the check is never reached. (Alternative: build wayland-protocols into the private prefix - it is data-only.) |
| glslangValidator | `required` only when `with_vulkan_overlay_layer or with_aco_tests or with_bvh` (l.743-747; `with_bvh` = anv/radv/lvp/tu, l.738 - hasvk and crocus are not in it), otherwise optional; `>= 11.3.0` for depfiles; `>= 12.2` only `with_bvh` (l.739-763) | 11.8.0 | OK for a non-RT Intel legacy driver. (Corrected: the first draft said "needed".) |
| LLVM | `>= 8` generally; `>= 15` if `with_clc` (l.2031-2037) | 14.0.0 default, **15.0.7 available** (`llvm-15`) | See CLC row. Not needed at all if `-Dllvm=disabled` is possible. apt.llvm.org offers jammy packages for 22/23/main if newer is wanted. |
| CLC toolchain (libclc, LLVMSPIRVLib matching LLVM, **SPIRV-Tools >= 2024.1**) (l.1028-1049, 2106-2131) | pulled in because `with_driver_using_cl` includes `with_gallium_crocus` and `with_intel_hasvk` (and `with_intel_vk`) | SPIRV-Tools 2022.1 (too old); `spirv-llvm-translator-15` 15.0.0 **is** in jammy-updates (Launchpad, verification pass), as is LLVM 15.0.7 - so SPIRV-Tools is the only stock-jammy shortfall found (libclc/libclang-15 dev packages not checked, UNVERIFIED) | **Blocks building crocus/hasvk as-is on stock jammy.** Fixes: (a) `-Dmesa-clc=system` with a `mesa_clc`/`vtn_bindgen2` built once elsewhere (l.1037-1041 - precompiled-shader tools are build-time only); (b) build SPIRV-Tools >= 2024.1 into the build container (the translator can come from apt); (c) a new driver that does not use the OpenCL-C precompile path simply is not in that list. **Resolved in the verification pass: crocus and hasvk really need it.** `mesa/src/intel/meson.build:24-26` enters `blorp/` for hasvk/anv/crocus/iris, and `mesa/src/intel/blorp/meson.build:8-28` unconditionally compiles `blorp_shaders.cl` with `prog_mesa_clc` + `prog_vtn_bindgen2`; `libblorp_elk` depends on the result (l.75-83). Any new driver that links BLORP inherits the requirement. This only affects the *build container*, never the laptop runtime. |
| Rust / bindgen | only for rusticl / panfrost-rust (l.937-971) | n/a | Not needed. |
| libdisplay-info | `>= 0.1.1`, optional (l.1907) | not in jammy | Leave disabled. |
| Vulkan loader (runtime) | - | 1.3.204.1 | Works for a 1.1 ICD; predates `VK_DRIVER_FILES` (5.3). |

Reference configure line for a development build (to be validated once the driver directory
exists; `intel_hasvk` stands in for the new driver name):

```sh
meson setup build-g4x \
  --prefix=/opt/x200vk --libdir=lib \
  -Dbuildtype=debugoptimized -Db_ndebug=false \
  -Dplatforms=x11 -Dvulkan-drivers=intel_hasvk -Dgallium-drivers=crocus \
  -Dopengl=true -Dglx=dri -Degl=enabled -Dgbm=enabled \
  -Dllvm=disabled -Dvideo-codecs= -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dtools=intel,drm-shim -Dbuild-tests=true \
  -Dintel-elk=true
```

(`-Dintel-elk` defaults to true and "is required for Crocus and Hasvk", `meson.options:737-743`.
`-Dllvm=disabled` conflicts with CLC if CLC is forced on - see the table row.
**Verification pass: as written, this line cannot configure.** With crocus or `intel_hasvk`
enabled and the default `-Dmesa-clc=auto`, `with_clc` is true (`meson.build:1028-1046`) and
`with_llvm.enable_if(with_clc, error_message : 'CLC requires LLVM')` (l.1048-1049) turns
`-Dllvm=disabled` into a hard error. Either drop `-Dllvm=disabled` and provide LLVM >= 15 +
LLVMSPIRVLib + SPIRV-Tools >= 2024.1, or add `-Dmesa-clc=system` with prebuilt `mesa_clc` and
`vtn_bindgen2` on PATH (then `with_clc` is false and LLVM can stay disabled). Read from the
build files, not run. Building crocus too
is deliberate: it gives the A/B reference and exercises the shared ELK/ISL code from the same
tree. Option spellings were read from `meson.options` only where cited; the remainder are from
memory and must be checked with `meson configure` - UNVERIFIED.)

### 5.3 Private prefix and ICD selection

- Install to `/opt/x200vk` (or `$HOME/x200vk`); never `--prefix=/usr`. The system Mesa
  (23.2.1 from jammy-updates) stays untouched and remains the desktop's GL driver.
- Vulkan: Mesa docs give `VK_DRIVER_FILES="$MESA_INSTALLDIR/share/vulkan/icd.d/<icd>.json"`
  (`docs/install.rst:165`). **On the laptop this variable is not understood**: per the loader
  docs it "is only available with Loaders built with version 1.3.207 of the Vulkan headers and
  later", and jammy's loader is 1.3.204.1. Use the older name, which still works:
  ```sh
  export VK_ICD_FILENAMES=/opt/x200vk/share/vulkan/icd.d/<driver>_icd.x86_64.json
  export VK_DRIVER_FILES=$VK_ICD_FILENAMES     # harmless, future-proof
  export VK_LOADER_DEBUG=error,warn,driver     # see which ICD is actually loaded
  ```
  Both variables are ignored for setuid/elevated processes. The ICD JSON installed by Mesa
  contains an absolute `library_path`, so `LD_LIBRARY_PATH` is not needed for the ICD itself
  unless it links against a private libdrm.
- GL side (crocus A/B, Zink): `LD_LIBRARY_PATH=/opt/x200vk/lib` (docs/install.rst:154) plus
  `LIBGL_DRIVERS_PATH=/opt/x200vk/lib/dri` (UNVERIFIED whether still honoured in Mesa 27's
  single-`libgallium` layout), `MESA_LOADER_DRIVER_OVERRIDE=zink|crocus` (`envvars.rst:471`).
- `meson devenv -C build <cmd>` sets all of this automatically for an *uninstalled* tree
  (docs/install.rst:105-116), but requires meson and the build directory on the machine running
  the test - fine in the build container with the drm-shim, not applicable to the rsync'd laptop
  install. Provide a small `env.sh` in the prefix instead.
- Kernel/uAPI note: the ICD talks to the in-kernel i915 6.8.12; no kernel module is deployed.

### 5.4 Deploy

- `meson install -C build --destdir /tmp/stage` (or install straight into a prefix inside the
  container), then `rsync -az --delete stage/opt/x200vk/ x200:/opt/x200vk/`. Only changed files
  transfer; an incremental driver change is one `.so` of a few MB.
- From native Windows there is no `rsync` on PATH on this machine (checked); `ssh`/`scp` from
  Windows OpenSSH exist. Run rsync from inside the Linux build environment (WSL/VM/container),
  which also preserves modes and symlinks. `tar | ssh` is the fallback.
- Keep debug info: either unstripped `debugoptimized` libraries (simplest; size is irrelevant on
  an SSD) or `--strip` + separate `.debug` files kept on the desktop for gdb.
- Passwordless ssh key + `ControlMaster` for the X200 makes each deploy sub-second on a LAN.
- Tests needing a display: run on the laptop's real X session (`DISPLAY=:0` over ssh) - Xvfb
  would not use the GPU via DRI3.

### 5.5 Compiler flags, ccache

- `-march=core2` / `-mtune=core2`: Mesa already requires/uses SSE2 on x86 and builds SSE4.1
  variants of hot paths as separate objects with runtime dispatch (UNVERIFIED for 27 in detail).
  The L9400 is Penryn (SSSE3, SSE4.1). A driver's CPU cost is dominated by shader compilation and
  state emission - branchy pointer-chasing code where `-march` buys little. **Not worthwhile for
  development.** The one real hazard is the opposite direction: never build with
  `-march=native` on the Zen 5 desktop, which would emit AVX-512/AVX2 and SIGILL on the laptop.
  Default x86-64 baseline output from the jammy toolchain is safe. Optionally `-mtune=core2` for
  final benchmarking builds; expect low single-digit percent (ESTIMATE).
- `debugoptimized` (`-O2 -g`) with asserts enabled is the right default: `-O0` Mesa is painfully
  slow on a Core 2, and asserts are the main bug-finding tool during bring-up.
- ccache: jammy has 4.5.1; meson picks it up automatically when it is on PATH for native builds
  (for cross files it must be listed explicitly, `docs/meson.rst:517-520`). Worth enabling on the
  desktop for branch switching and on the laptop if native builds are ever used.
- mold (jammy 1.0.3) or lld for link speed (`-Dc_link_args=-fuse-ld=mold`); matters mostly for
  deqp-vk.

### 5.6 Build time expectations (all ESTIMATES, to be measured)

| Build | Desktop (9800X3D, 8c/16t, in jammy userland) | Laptop (L9400, 2c, 3.7 GB) |
|---|---|---|
| Mesa, Intel-only config, clean | a few minutes | 1-3 hours; `-j2`; debug-info links may swap |
| Mesa, incremental (one driver file) | seconds | 1-5 minutes (link dominated) |
| deqp-vk Release, clean | tens of minutes | impractical (many hours, link RAM > available) |
| deqp-runner (cargo) | ~1-2 minutes | tens of minutes |

Basis: roughly a 30-40x aggregate throughput gap between a 2008 ULV dual core and a 2024 8-core
desktop CPU (general benchmark knowledge, not measured here).

### 5.7 Remote debugging

- `gdbserver` on the laptop (`apt install gdbserver`, jammy gdb 12.1), gdb in the build
  environment with the unstripped libraries:
  ```sh
  # laptop
  VK_ICD_FILENAMES=... gdbserver :2345 ./deqp-vk -n dEQP-VK.api.smoke.triangle
  # build env
  gdb -ex 'set sysroot /path/to/stage' -ex 'set substitute-path /build/mesa /src/mesa' \
      -ex 'target remote x200:2345' ./deqp-vk
  ```
  Use a gdb built for Linux targets (the one inside the jammy userland). The MSYS2 `gdb.exe`
  present on the Windows host targets Windows PE and is the wrong tool (multi-target support
  UNVERIFIED).
- Core dumps: `ulimit -c unlimited` / `coredumpctl` on the laptop, copy the core back, open with
  the same sysroot. Often more convenient than live sessions for deqp crashes.
- GPU hangs are not debuggable with gdb: capture `/sys/class/drm/card0/error`, decode with
  `aubinator_error_decode`, correlate `IPEHR`/`ACTHD` with the `INTEL_DEBUG=bat` dump of the last
  batch (run with `INTEL_DEBUG=sync` to make "last batch" meaningful).
- A hung Gen4 GPU can take the X session with it. Keep an ssh session open, be prepared to
  `chvt`/restart the display manager, and for risky tests consider running from a VT with a
  minimal X (`xinit`) rather than the user's desktop session.
- rr is not an option (rr does not support Core 2-era CPUs - UNVERIFIED but long-standing).

---

## 6. Windows-host specifics

Observed on the dev machine during this pass (read-only queries):

- `Win32_ComputerSystem.HypervisorPresent = False`;
  `Win32_Processor.VirtualizationFirmwareEnabled = True`, SLAT = True.
- `wsl.exe` present; `wsl --status` reports "Default Distribution: Ubuntu, Default Version: 2".
  Docker Desktop's `docker.exe` is on PATH. MSYS2 exists at `C:\msys64`. Native `meson`, `ninja`,
  `cmake` (pip, Python 3.12), `cargo`, OpenSSH `ssh` are on PATH. Not found **on PATH**:
  `clang`, `ld.lld`, VirtualBox, VMware, QEMU, `rsync`.
- **Corrected by the verification pass (PATH is not the same as installed):**
  `C:\Program Files\Oracle\VirtualBox\VirtualBox.exe` and `VBoxManage.exe` exist, product version
  7.0.20.163906; an Ubuntu-type VM already exists.
  `C:\msys64\clang64\bin\clang.exe` also exists (MSYS2 clang64 environment; `ucrt64` has gcc and
  gdb only). Still absent at the usual locations: VMware, QEMU, `C:\Program Files\LLVM`, and
  `rsync` (neither MSYS2 `usr\bin` nor Git for Windows). `wsl -l -v` lists `Ubuntu` and
  `docker-desktop`, both version 2, both Stopped. The CPU reports as "AMD Ryzen 7 9800X3D",
  8 cores / 16 threads.

So WSL2 and Docker are installed but cannot start a VM because the Windows hypervisor is not
running. WSL2 needs the "Virtual Machine Platform" optional feature and virtualisation
capabilities (Microsoft Learn, manual install steps 2-3); Windows 10 19045 meets the build
requirement (>= 18362.1049). Likely causes: `bcdedit` `hypervisorlaunchtype` set to `off`, or the
VirtualMachinePlatform feature disabled (both need an elevated prompt to confirm - not done here).

| Option | Hypervisor needed | Assessment |
|---|---|---|
| **A. Re-enable the Windows hypervisor, use WSL2 Ubuntu 22.04** (`bcdedit /set hypervisorlaunchtype auto`, ensure `VirtualMachinePlatform`, reboot) | Yes | **Recommended.** Native-speed ext4 builds on all 16 threads, glibc 2.35 match, rsync/ssh/gdb all inside. Keep the source tree on the WSL filesystem (building on `/mnt/c` is slow - general WSL guidance, UNVERIFIED by citation) or accept the cost for the shared checkout. Check which distro "Ubuntu" actually is; install "Ubuntu 22.04.5 LTS" explicitly if it is 24.04. Side effects: the hypervisor being on changes behaviour of some anti-cheat/other-VM software, which may be why it was turned off - a user decision. |
| B. Docker Desktop with `ubuntu:22.04` | Yes (uses the WSL2 backend) | Same prerequisite as A with an extra layer. Useful later for a reproducible build image, not instead of A. |
| **C. VirtualBox / VMware Workstation VM with Ubuntu 22.04, hypervisor left off** | No (use VT-x/AMD-V directly) | **Best no-hypervisor option.** With Hyper-V off, VirtualBox uses its native engine (the "green turtle" slow mode is specifically the symptom of Hyper-V being *on*). Give it 12-16 vCPUs and 12-16 GB. Shared folders are slow; clone inside the VM. ~~Not installed today.~~ **Corrected: VirtualBox 7.0.20 is installed and an Ubuntu-type VM already exists** - check its release (`lsb_release -a`) and resize it, or create a fresh 22.04 guest. With this in place option C needs no system change at all, whereas option A changes boot configuration; which is "recommended" is now a closer call than the first draft suggests. |
| D. Spare Linux box (or a live-USB/dual-boot on the desktop) | No | Excellent if available; simplest toolchain story. A used G41/G45 desktop would double as a second hardware test target (4.4). |
| E. Build natively on the X200s | No | Always-available fallback; hours for a clean build (5.6). Reasonable for the Mesa incremental loop with ccache, unreasonable for deqp-vk. |
| F. MSYS2 / MinGW | No | Cannot target Linux: produces Windows PE binaries against Windows runtimes. Not applicable. (No cross-to-Linux-glibc toolchain package was verified to exist in MSYS2 - UNVERIFIED.) |
| G. Native Windows clang + lld cross-compiling to `x86_64-linux-gnu` with a jammy sysroot | No | **Technically possible, practically poor.** clang/lld can target Linux from Windows given `--target` and `--sysroot`, and meson supports cross files. But Mesa's build runs many host tools (Python generators - fine; flex/bison - winflexbison is supported per `meson.build:2225-2232`; `glslangValidator`; `pkg-config` against the sysroot; and *compiled* build-time helpers that must run on the build machine, which then need a second, native Windows toolchain), the sysroot has to be extracted from .debs with symlinks intact on NTFS, and nobody in Mesa CI exercises a Windows-hosted Linux cross build (UNVERIFIED - no evidence found either way). deqp-vk would need the same treatment. Expect days of yak-shaving and a fragile result. Not recommended while A or C exist. |

Editing on Windows, building elsewhere: all options above work with the Windows checkout as the
editing location (VS Code Remote-WSL/SSH, or plain `git push` to a bare repo in the build
environment). Line endings: keep `core.autocrlf=false` for this repo - Mesa's Python/shell
generators and `.in` scripts break with CRLF when the tree is shared into Linux (general
knowledge, UNVERIFIED by citation).

Windows 7 on the laptop: no part of this test stack applies. A Windows 7 Vulkan ICD would need
a WDDM kernel driver that exposes batch submission to user mode; Intel's GMA 4500 Windows driver
has no such public interface (UNVERIFIED; belongs in another document). CTS runs on Windows, but
there is nothing to run it against.

---

## 7. Recommended staged test plan

Each milestone has a **gate** (must pass, recorded in the baseline files) and the place it runs.
"Shim" = desktop build environment under `intel_stub_gpu -p g4x`. "HW" = the X200s.

| Milestone | Goal | Gate | Where |
|---|---|---|---|
| **M0 Toolchain** | Jammy build environment; Mesa builds with tests and tools; deqp-vk 1.4.7.1 + deqp-runner 0.24.0 built; deploy to `/opt/x200vk` works | `meson test --suite intel` green incl. `elk_asm_gfx4.5`, `intel_compiler_elk_tests`, `genxml_test`. `intel_stub_gpu -p g4x` starts **crocus** (e.g. a GBM/surfaceless GL program) and `INTEL_DEBUG=bat` prints decoded gen45 batches. On HW: system Mesa untouched; crocus from `/opt/x200vk` runs `glxgears`/`glmark2` via `LD_LIBRARY_PATH`. `aubinator_error_decode` reads a (possibly empty) error file. | Shim + HW |
| **M1 ICD enumerates** | Instance, physical device, properties/features/formats, memory heaps | `vulkaninfo --summary` shows the driver with `apiVersion 1.1.x` and correct device name; `dEQP-VK.info.*` 23/23; `dEQP-VK.api.version_check.*`. `device_mandatory_features` passing is the explicit "1.1 claim is honest" gate. | Shim first, then HW |
| **M2 Objects, no rendering** | Device, queues, memory alloc/map, buffers, images, command buffer recording, sync objects | `dEQP-VK.api.smoke.create_sampler`, `create_shader`; `dEQP-VK.api.device_init.*`; `dEQP-VK.memory.allocation.*`, `dEQP-VK.memory.mapping.*`; `dEQP-VK.api.object_management.single.*` - no crashes under ASan on the shim, then pass on HW. | Shim (ASan), HW |
| **M3 First pixels** | One pipeline, VS+FS, colour attachment, readback; then transfer ops | `dEQP-VK.api.smoke.triangle`, `asm_triangle`, `transfer`; Sascha Willems `triangle`. Golden decoded batch for the triangle checked in. No GPU hang over 1000 iterations of the smoke group. | HW (golden batch on Shim) |
| **M4 Presentation** | X11 WSI, depth, texturing, UBOs | `vkcube` and `vkcubepp` render correctly for 10 minutes; `dEQP-VK.wsi.xcb.swapchain.create.*` (13 cases) and `dEQP-VK.wsi.xcb.swapchain.render.basic*` (2 cases) - names verified in `wsi.txt` on main; `dEQP-VK.wsi.xcb.*` is 4,030 cases in total; Sascha Willems `texture`, `pipelines`, `descriptorsets`, `pushconstants`. | HW |
| **M5 Breadth by group** | Establish baselines per CTS group, smallest first | Baseline files exist and are stable (two consecutive identical runs, flakes listed) for: `glsl` (27.7k), `draw` (29.8k), `pipeline.monolithic` (467k - verification pass: this alone is 15x `glsl`; split it by sub-group and expect it to dominate M5), `renderpasses` (82k; group name corrected), `texture` (25.7k), `memory` (6.4k), `clipping` (308), `rasterization` (15k), `fragment_operations` (151), `ubo` (13.2k), `dynamic_state` (671), `query_pool` (19.6k). Hang-inducing tests moved to skips with a comment. Every newly found HW quirk gets a vkrunner/Amber reproducer. | HW nightly; Shim per-commit for crashes |
| **M6 API surface** | The large groups | Baselines for `api` (268k), `binding_model`, `synchronization`, `spirv_assembly`, `image`, `multiview`, `ycbcr`, `protected_memory`(NotSupported) etc. at `--fraction 10`; full lists once. Decide the compute story (`dEQP-VK.api.smoke.compute`, `dEQP-VK.compute.*`) explicitly. | HW (long batch) |
| **M7 Apps** | Real workloads | `vkmark` default run completes; vkQuake2 and Quake3e (Vulkan renderer) timedemo complete without visual defects; vkQuake attempted. Performance compared against crocus running the GL builds of the same games. | HW |
| **M8 Full mustpass, measured** | Know the real pass rate | One complete `vk-default` run with deqp-runner (expected to take days), results archived with CTS tag, kernel version and driver commit. Publish as "passes N of M, not conformant". | HW |
| **M9 Stretch** | Extensions beyond 1.1 for Zink; ANGLE | Zink-on-driver runs `glxgears`, then piglit `quick` diffed against crocus; ANGLE dEQP-GLES2 subset using Mesa's `deqp-anv-*-angle.toml` as a template. DXVK only if requirements are met honestly (3.2 says they are not). | HW |
| **Mx Conformance (optional)** | Legal conformance | Only via X.Org/Khronos adopter process, on a clean CTS release tag, all results in allowed statuses or waived. Not a prerequisite for anything else. | - |

Standing rules for every milestone:

1. No test is "fixed" by adding it to skips without a comment stating the hardware reason.
2. The fails baseline only shrinks in normal commits; growth requires an explanation in the
   commit message (Mesa CI convention).
3. Every GPU hang yields a saved error state + the `INTEL_DEBUG=bat` dump of the offending batch,
   stored with the commit hash.
4. Record wall-clock time of each group on HW at M5 - that data replaces every ESTIMATE in this
   document.

## 8. Recommended development loop

```
Windows 10 desktop                                   X200s (Lubuntu 22.04, kernel 6.8.12)
+------------------------------------------+         +-------------------------------------+
| edit (Windows checkout or in WSL)        |         | /opt/x200vk  (private prefix)       |
|                                          |         | deqp-vk + mustpass + deqp-runner    |
| Ubuntu 22.04 userland (WSL2 preferred;   |  rsync  | VK_ICD_FILENAMES=...json            |
|   VirtualBox VM if hypervisor stays off) | ------> | MESA_VK_IGNORE_CONFORMANCE_WARNING=1|
|  1. ninja -C build   (ccache, mold)      |   ssh   | real X session on :0                |
|  2. meson test --suite intel             | <------ | results/, error states, core dumps  |
|  3. intel_stub_gpu -p g4x deqp-vk <fast  |         | gdbserver :2345                     |
|     list>  (crash/assert/golden batch)   |         +-------------------------------------+
|  4. meson install --destdir stage        |
|  5. rsync stage -> x200                  |
|  6. ssh x200 run-tests.sh <list>         |
|  7. aubinator_error_decode / gdb here    |
+------------------------------------------+
```

- **Inner loop (seconds to a minute)**: steps 1-3. Most bugs in a new driver are CPU-side
  (asserts, bad state packing, NIR lowering) and never need the laptop.
- **Hardware loop (1-5 minutes)**: steps 4-6 with a targeted case list (the failing test plus
  the smoke group). `INTEL_DEBUG=bat,sync` and `reemit` as needed.
- **Nightly (unattended on the laptop, on AC power, screen-lock and suspend disabled)**:
  deqp-runner over the promoted groups at `--fraction N`, compared against the baseline; results
  rsync'd back in the morning.
- **Milestone runs**: full group lists; M8 full mustpass.
- **A/B reference**: crocus built from the same tree and installed in the same prefix, for image
  and batch comparison (`MESA_LOADER_DRIVER_OVERRIDE=crocus`).
- Thermal/reliability note: a 2008 ULV laptop running both cores flat out for days should be
  checked for throttling and fan health before M8 (needs hardware).

---

## 9. Open questions / needs hardware

1. **Real CTS throughput on the L9400**: cases/second for `NotSupported`-dominated groups and for
   `glsl`/`pipeline`; memory per deqp-vk process; whether `--jobs 2` is viable in 3.7 GB.
2. **Does `intel_stub_gpu -p g4x` actually bring up crocus** (or any driver) on the desktop today?
   Nothing in tree or CI demonstrates a pre-gen6 shim run.
3. **Does `intel_dump_gpu` capture work on gen4** (legacy ring path exists in code, untested as
   far as this pass could find)?
4. **Does jammy's intel_gpu_top 1.26 work on GM45 with kernel 6.8.12**, or is a newer IGT needed?
5. **Kernel config of the custom 6.8.12**: `CONFIG_DRM_I915_CAPTURE_ERROR`, debugfs, i915 PMU,
   and whether GPU reset works on GM45 (a failed reset means a reboot per hang, which changes how
   aggressive test runs can be).
6. **Hang blast radius**: does a GPU hang kill the X session / other clients on this machine?
7. **CLC dependency**: do crocus/hasvk (and therefore a derived driver) really require the
   OpenCL-C precompile toolchain at build time in Mesa 27, and is `llvm-spirv-15` /
   SPIRV-Tools >= 2024.1 obtainable for jammy without building from source?
   (Mostly answered by the verification pass: yes, they require it - BLORP's shaders are
   OpenCL C compiled by `mesa_clc`, see 5.2; `spirv-llvm-translator-15` 15.0.0 is in
   jammy-updates; SPIRV-Tools >= 2024.1 is not in jammy and has to be built or avoided via
   `-Dmesa-clc=system`. Still open: an actual configure run in a jammy userland.)
8. **Why is the Windows hypervisor off on the desktop** (deliberate, e.g. for anti-cheat or
   another VM product, or accidental)? Decides option A vs C in section 6. Requires an elevated
   `bcdedit /enum` and `Get-WindowsOptionalFeature`. (Verification pass: VirtualBox 7.0.20 with
   existing VMs is installed, which is a plausible deliberate reason; not confirmed.)
9. **Which "Ubuntu" is registered in WSL** on the desktop (22.04 or newer)?
10. **Compute shaders**: Vulkan requires a compute-capable queue; `dEQP-VK.api.smoke.compute`
    and `dEQP-VK.compute.*` are in the mustpass. How (or whether) Gen4.5 can satisfy this decides
    whether M8/Mx are reachable at all. (Hardware-capability question, noted here because it
    gates the test plan.)
11. **Khronos details not read in this pass**: the Conformance Process Document (CTS-version
    validity windows per API version), Trademark Guidelines wording, and whether X.Org would
    sponsor a submission for an out-of-tree or newly upstreamed legacy driver.
12. **App requirements not confirmed from source**: vkQuake, Quake3e, vkmark minimum API version
    and required features; GTK4/Qt/Chromium specifics; DXVK 2.x exact requirement text.
13. **Crucible and deqp-runner upstream docs** on gitlab.freedesktop.org could not be fetched
    (bot protection); crates.io README was used for deqp-runner instead.
14. **A second g4x machine** (G41/G45 desktop) as a faster test host: available/affordable?

---

## 10. Sources

### Local tree (`C:\code\GIT\Yes_We_Vul-can_x200\third_party\mesa`, Mesa 27.0.0-devel)

- `VERSION`
- `meson.build` (l.9, 116-140, 694, 739-768, 770-822, 937-971, 1024-1049, 1157-1238, 1792,
  1897-1961, 2020-2050, 2106-2131, 2221-2242, 2287-2291, 2338-2409)
- `meson.options` (l.192-202, 433-439, 498-503, 564-571, 737-743, 897-904)
- `docs/install.rst`, `docs/meson.rst`, `docs/envvars.rst`, `docs/conform.rst`,
  `docs/ci/drm-shim.rst`, `docs/ci/index.rst`, `docs/drivers/zink.rst`, `docs/features.txt`,
  `docs/graphics-debugging/debugging-misrenderings-crashes.rst`
- `src/intel/dev/intel_debug.c`, `src/intel/dev/intel_device_info.c` (l.47-86, 140-144)
- `include/pci_ids/crocus_pci_ids.h`
- `src/intel/tools/README.md`, `intel_noop_drm_shim.c`, `intel_stub_gpu.in`, `intel_dump_gpu.c`,
  `aub_write.c`, `aub_write.h`, `aubinator.c`, `aubinator_error_decode.c`, `meson.build`
- `src/drm-shim/README.md`
- `src/intel/decoder/meson.build`, `intel_decoder.c`, `intel_batch_decoder_elk.c`
- `src/intel/genxml/` (directory listing: gen40/45/50.xml present)
- `src/intel/compiler/elk/meson.build`, `elk/tests/` (gen4, gen4.5, ...)
- `src/intel/ci/gitlab-ci.yml`, `deqp-hasvk-hsw.toml`, `hasvk-hsw-{fails,skips,flakes}.txt`
- `src/gallium/drivers/crocus/ci/deqp-crocus-g41.toml`, `crocus-g41-{fails,skips,flakes}.txt`,
  `gitlab-ci.yml`
- `src/gallium/drivers/crocus/crocus_screen.c`, `crocus_batch.c` (grep)
- `src/intel/vulkan_hasvk/anv_device.c` (l.1600-1625), `src/vulkan/util/vk_util.c` (l.76-84)
- `.gitlab-ci/container/build-deqp.sh`, `build-deqp-runner.sh`, `.gitlab-ci/deqp-runner.sh`

### Web (fetched in this pass)

- https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/main/external/vulkancts/README.md
- https://api.github.com/repos/KhronosGroup/VK-GL-CTS/git/matching-refs/tags/vulkan-cts-1.1 (and `...1.4`)
- https://api.github.com/repos/KhronosGroup/VK-GL-CTS/branches?per_page=100
- https://api.github.com/repos/KhronosGroup/VK-GL-CTS/contents/external/vulkancts/mustpass?ref=main (and `/main`, `/main/vk-default`, and `?ref=vulkan-cts-1.1.6.3`)
- https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/main/external/vulkancts/mustpass/main/vk-default.txt, `vk-fraction-mandatory-tests.txt`, `vk-default/info.txt`, `glsl.txt`, `draw.txt`, `api.txt`
- https://www.khronos.org/conformance/adopters/
- https://www.khronos.org/conformance/adopters/conformant-products (first 100k characters only)
- https://crates.io/api/v1/crates/deqp-runner and https://static.crates.io/readmes/deqp-runner/deqp-runner-0.24.0.html
- https://raw.githubusercontent.com/KhronosGroup/Vulkan-Loader/main/docs/LoaderInterfaceArchitecture.md
- https://raw.githubusercontent.com/KhronosGroup/Vulkan-Tools/main/BUILD.md
- https://raw.githubusercontent.com/SaschaWillems/Vulkan/master/README.md
- https://raw.githubusercontent.com/vkmark/vkmark/master/README.md
- https://raw.githubusercontent.com/Novum/vkQuake/master/readme.md
- https://raw.githubusercontent.com/kondrak/vkQuake2/master/README.md
- https://raw.githubusercontent.com/ec-/Quake3e/master/README.md
- https://github.com/doitsujin/dxvk/wiki/Driver-support
- https://github.com/doitsujin/dxvk/wiki/Feature-support
- https://raw.githubusercontent.com/doitsujin/dxvk/master/README.md
- https://raw.githubusercontent.com/doitsujin/dxvk/v1.10.3/src/dxvk/dxvk_instance.cpp
- https://raw.githubusercontent.com/doitsujin/dxvk/v1.10.3/src/dxvk/dxvk_adapter.cpp
- https://raw.githubusercontent.com/doitsujin/dxvk/v1.10.3/src/dxvk/dxvk_extensions.h
- https://raw.githubusercontent.com/doitsujin/dxvk/v1.10.3/src/d3d9/d3d9_device.cpp
- https://chromium.googlesource.com/angle/angle.git/+/main/src/libANGLE/renderer/vulkan/vk_renderer.cpp (first 100k characters)
- https://raw.githubusercontent.com/google/angle/main/doc/DevSetup.md
- https://learn.microsoft.com/en-us/windows/wsl/install-manual
- https://apt.llvm.org/
- https://api.launchpad.net/1.0/ubuntu/+archive/primary?ws.op=getPublishedSources (jammy, per-package queries for meson, libdrm, wayland-protocols, glslang, mako, llvm-toolchain-14/15, libx11, libxcb, expat, libzstd, python3-defaults, bison, flex, cmake, ccache, vulkan-tools, vulkan-loader, libxshmfence, pyyaml, intel-gpu-tools, piglit, vkmark, gcc-11/12, glmark2, spirv-tools, libglvnd, wayland, libxrandr, mesa, rustc, libdisplay-info, ninja-build, gdb, mold)

### Web (seen only as search-result snippets, not fetched; treat as leads)

- https://www.intel.com/content/www/us/en/support/articles/000093216/graphics.html (GVT-g: Broadwell and later)
- https://wiki.archlinux.org/title/Intel_GVT-g
- https://lists.freedesktop.org/archives/igt-dev/2024-October/079634.html (intel_gpu_top pre-SNB fix; fetch returned 403)
- https://lists.freedesktop.org/archives/intel-xe/2024-October/053315.html (i915 PMU gen2)
- https://android.googlesource.com/platform/external/angle/+/c2219ef9ec (ANGLE: 1.1 is minimum)
- https://skia.googlesource.com/skia/+/0a3150b03b16cedb1643b559242ad86549a547f3 (Ganesh requires Vulkan 1.1)
- https://Phoronix.com/news/GTK-4.15-Vulkan-Default
- https://www.kicksecure.com/wiki/VirtualBox/Green_Turtle_Issue and https://forums.virtualbox.org/viewtopic.php?p=528455 (VirtualBox vs Hyper-V)
- https://fuchsia.googlesource.com/third_party/vulkan-cts/+/refs/heads/main/external/vulkancts/README.md (mirror; fraction limit of 8, `--deqp-log-flush=disable`, fetch_sources dependency list)

### Failed fetches

- https://gitlab.freedesktop.org/mesa/deqp-runner/-/raw/main/README.md (Anubis bot wall)
- https://raw.githubusercontent.com/Igalia/vkrunner/main/README.md (404)

### Local machine observations (read-only)

- PowerShell CIM queries for `HypervisorPresent`, `VirtualizationFirmwareEnabled`, SLAT;
  `Get-Command` for toolchain presence; `wsl.exe --status`.

---

## Verification log (independent pass)

Adversarial re-check of this document on 2026-11-22. Method: every load-bearing claim was
re-derived from the primary source (the Mesa tree at `third_party/mesa`, commit
`bb986060e01093a611b962b32fcc90b8d961b706`; files fetched from GitHub/Launchpad/Khronos/Microsoft
with `curl` or the fetch tool; read-only queries on the dev machine). Nothing was built or run
under Linux - no Linux environment could be started on the dev machine - so every "would
configure / would start" statement remains a reading of source, not an observation. Corrections
were made in place above and are flagged "Corrected" / "verification pass".

### Refuted or corrected

| # | Original statement | Finding | How checked |
|---|---|---|---|
| R1 | `vk-default/` is "55 files totalling 217,128,685 bytes"; "~1.6-2.8 million cases (ESTIMATE)" | Wrong by a factor of two. 55 is the number of top-level *entries*: 52 files (217,128,685 bytes) + 3 directories (`image/`, `pipeline/`, `shader-object/`). The 196 files indexed by `vk-default.txt` total **432,070,083 bytes and 3,223,445 cases**. `pipeline` alone is 1,177,301 cases (166.6 MB). | GitHub contents API for `vk-default` (type field), git-trees API recursive on tree `f05a6727bd872108150bf3c847e07c51afd91532`, then all 196 files downloaded from raw.githubusercontent.com (byte total matched the tree API exactly) and `wc -l`. `main` only; the 1.4.7.1 tag was not counted. |
| R2 | "Mesa's hasvk job runs with `DEQP_FRACTION: 10`", "both are behind manual rules" | The YAML is quoted correctly, but `.hasvk-hsw-full` and `.hasvk-hsw` are dot-prefixed hidden templates and nothing extends them, so no hasvk CTS job exists in Mesa CI at this commit. Likewise `.crocus-g41` is a hidden template commented "System is dead at the moment. needs maintenance." The baselines are therefore unmaintained priors, not live CI results. | `grep -rn hasvk-hsw --include=*.yml` over the tree; `src/intel/ci/gitlab-ci.yml:63-81`; `src/gallium/drivers/crocus/ci/gitlab-ci-inc.yml:1-27`. |
| R3 | "no clang, VirtualBox, VMware, QEMU or rsync is installed"; option C "Not installed today" | **VirtualBox 7.0.20 is installed** (`C:\Program Files\Oracle\VirtualBox`, not on PATH) with an existing Ubuntu-type VM. MSYS2's `clang64\bin\clang.exe` also exists. VMware, QEMU, rsync: still not found. `HypervisorPresent=False`, firmware virtualisation and SLAT `True`, `wsl --status` default "Ubuntu"/version 2, Docker Desktop present: all re-confirmed. | `Get-CimInstance`, `Get-Command`, `Test-Path`, file `VersionInfo`, reading the `.vbox` XML `OSType` attribute, `wsl -l -v`. No VM was started. |
| R4 | DXVK 1.10.3: "required instance extensions `VK_KHR_surface`, `VK_KHR_get_surface_capabilities2`"; "`DxvkAdapter::checkFeatureSupport` rejects the adapter" | `VK_KHR_get_surface_capabilities2` is `Optional`; only `VK_KHR_surface` is `Required`. The D3D9 path never calls `checkFeatureSupport` (sole caller: `d3d11_device.cpp:1919`); it goes straight to `createDevice` (`d3d9_interface.cpp:336`). The unconditional-`VK_TRUE` list is correct and additionally includes `multiViewport`, `independentBlend`, `fullDrawIndexUint32`. Conclusion (unmodified DXVK D3D9 not plausible on Gen4.5) stands. | Fetched `dxvk_extensions.h`, `dxvk_instance.cpp`, `dxvk_adapter.cpp`, `d3d9_device.cpp`, `d3d9_interface.cpp`, `d3d11_device.cpp` at tag `v1.10.3` from raw.githubusercontent.com. |
| R5 | "`--deqp-fraction` ... at most 8 for a submission" | README on main: "the number of fractions must not exceed 16". | Fetched `external/vulkancts/README.md` (main), lines 311-320. |
| R6 | Reference `meson setup` line with `-Dllvm=disabled -Dvulkan-drivers=intel_hasvk -Dgallium-drivers=crocus` | Cannot configure as written: `with_clc` is forced true by `with_driver_using_cl` and `with_llvm.enable_if(with_clc, error_message : 'CLC requires LLVM')` then errors. Needs LLVM >= 15 + LLVMSPIRVLib + SPIRV-Tools >= 2024.1, or `-Dmesa-clc=system`. | `meson.build:1028-1049, 2031-2037, 2101-2131`. Not run. |
| R7 | "Whether crocus/hasvk truly need [CLC] ... UNVERIFIED"; "llvm-spirv-15 availability UNVERIFIED" | They do: BLORP compiles `blorp_shaders.cl` with `mesa_clc` unconditionally and `libblorp_elk` depends on it. `spirv-llvm-translator-15` 15.0.0-1~ubuntu0.22.04.2 is in jammy-updates. | `src/intel/meson.build:24-26`, `src/intel/blorp/meson.build:8-28, 75-83`; Launchpad `getPublishedSources`. |
| R8 | `dEQP-VK.renderpass.*` (tier table, M5) | No such group on main; it is `dEQP-VK.renderpasses.*` (81,952 cases). | grep over the downloaded mustpass. |
| R9 | glslangValidator "needed" | Only `required` with the overlay layer, ACO tests or `with_bvh` (anv/radv/lvp/tu). | `meson.build:738-747`. |
| R10 | `INTEL_SIMD_DEBUG` `fs8`/`fs16`: "whether ELK honours ... UNVERIFIED" | ELK does not consult them for fragment shaders. | grep for `DEBUG_FS_SIMD` under `src/intel/compiler/elk` (no hits); `elk_fs.cpp:6716-6717`; `elk_simd_selection.cpp:47`. |
| R11 | deqp-runner "is a static Rust binary" | Not established; reworded. crates.io: 0.24.0 published 2026-10-12, `rust_version` 1.66; jammy-updates has rustc 1.75.0. | crates.io API; Launchpad. |

### Confirmed

| Claim | How checked |
|---|---|
| Shim device selection order `INTEL_STUB_GPU_JSON` > `INTEL_STUB_GPU_DEVICE_ID` > `INTEL_STUB_GPU_PLATFORM` (default `skl`); `g4x` -> 0x2a42 is the only name for this chip; lookup is an exact `strcmp`, so `gm45`/`g45`/`ctg` return -1; `EXECBUFFER2` is `i915_ioctl_noop`; `HAS_ALIASING_PPGTT` returns `PPGTT_NONE` for ver < 6 | `intel_noop_drm_shim.c:236-242, 546, 566-596`; `intel_device_info.c:47-86 (l.53), 99-108` |
| genxml `gen40/45/50.xml` present; decoder loads by `verx10`; `intel_batch_decode_ctx_init_elk` used by crocus, iris, hasvk, `intel_tools.c`; stub decoder without expat; `aubinator --gen` accepts `g4x`; `aubinator_error_decode` has `ver == 4 \|\| ver == 5` fence printing; `elk_asm_gfx4.5` (`['g4x', 'gfx4.5']`) and `intel_compiler_elk_tests` exist, `tests/gen4.5` exists. Note the asm tests sit inside `if with_intel_tools`, so they need `-Dtools=intel` as well as `-Dbuild-tests=true`. | directory listing; `intel_decoder.c:975-997`; `decoder/meson.build:12-26, 92-96`; `crocus_batch.c:255`, `iris_batch.c:227`, `anv_device.c:2472` (hasvk), `intel_tools.c:70`; `aubinator.c:316-322`; `aubinator_error_decode.c:228-232`; `elk/meson.build:150-234` |
| AUB writer: legacy path for ver < 8, 32-bit addresses for ver < 8, no generation check in `intel_dump_gpu` | `aub_write.h:108-111`; `aub_write.c:139-142, 155, 570-601, 763-830`; `intel_dump_gpu.c:122` |
| Mesa CI pins `DEQP_VK_VERSION=1.4.7.1`, `DEQP_RUNNER_VERSION=0.24.0`; `vulkan-cts-1.1.*` tags run 1.1.0.3 ... 1.1.6.3; `vulkan-cts-1.4.7.1` is the newest 1.4 tag; mustpass dir on main contains only `main/` | `build-deqp.sh:26-27`; `build-deqp-runner.sh:12`; GitHub `git/matching-refs/tags/vulkan-cts-1.1` and `...1.4`; contents API |
| `dEQP-VK.info.*` = 23 cases and byte-identical to `vk-fraction-mandatory-tests.txt`; `api.smoke` = the 8 named cases; `api.version_check` = 3; `glsl.txt` 27,749, `draw.txt` 29,829, `api.txt` 268,083; `vk-default.txt` 196 lines | files downloaded, `wc -l`, `diff`, `grep -c` |
| CTS README: CMake 3.20.0 or newer, `lxml`; mandatory run options; allowed status codes Pass / NotSupported / QualityWarning / CompatibilityWarning / Waiver; debug `deqp-vk` "over 700 MiB"; watchdog defaults disable / 300 / 30; submission package naming; `dEQP-VK.wsi` fails without a platform port | README on main, lines 23, 214, 275-290, 317, 572, 666-678, 693-696, 961-971 |
| Khronos conformant-products list: id 906 Mali-G610 / Mesa PanVK, Vulkan_1_1, CTS 1.4.1.2, 2025-04-13; ids 956/957 Qualcomm, Vulkan_1_1, CTS 1.3.8.4, 2025-10-26; id 936 PowerVR BXS-4-64, Vulkan_1_0, CTS 1.3.8.4, 2025-08-02. (No Vulkan_1_0/1_1 row newer than 2025-10-26 was present in the page fetched today.) | full page (650 kB) fetched and parsed |
| Khronos adopter fees: Vulkan subscription USD 95,000 / 120,000, renewal 60,000 / 75,000; "no requirement to be a Khronos member"; no open-source waiver listed for Vulkan; process steps | https://www.khronos.org/conformance/adopters/ (fetched; summarised by the fetch tool, numbers match) |
| Mesa `docs/conform.rst` X.Org / SFC wording; `vk_warn_non_conformant_implementation` and `MESA_VK_IGNORE_CONFORMANCE_WARNING`; hasvk "Haswell Vulkan support is incomplete" | `docs/conform.rst:1-26`; `vk_util.c:76-84`; `vulkan_hasvk/anv_device.c:1603-1625`; `src/intel/ci/gitlab-ci.yml:74` |
| Mesa 27 minimums: meson >= 1.7.0, Python >= 3.10, libdrm >= 2.4.109 (the `intel` 2.4.75 entry only applies to gallium i915), wayland-protocols >= 1.50 only inside `if with_platform_wayland`, SPIRV-Tools >= 2024.1, LLVM >= 15 with CLC, mako 0.8, x11/xcb/xshmfence versions | `meson.build:9, 694, 779-790, 1160, 1170-1173, 2031-2037, 2125-2129, 2286-2289, 2338-2343` |
| jammy versions: meson 0.61.2; libdrm 2.4.110 (release) / 2.4.113 (updates); wayland-protocols 1.25; glslang 11.8.0; LLVM 14.0.0 and 15.0.7; SPIRV-Tools 2022.1; vulkan-loader 1.3.204.1-2; vulkan-tools 1.3.204.0; cmake 3.22.1; Python 3.10; Mesa 22.0.1 / 23.2.1; intel-gpu-tools 1.26; libx11 1.7.5; libxcb 1.14; expat 2.4.7; wayland 1.20.0; gcc 11.4.0 / 12.3.0; ccache 4.5.1; mold 1.0.3; gdb 12.1; ninja 1.10.1; zlib 1.2.11 (the "UNVERIFIED exact" in 5.2 is now confirmed); zstd 1.4.8; glmark2 2021.02; piglit 0~git20220119; GTK 4.6; vkmark and libdisplay-info absent | Launchpad `getPublishedSources`, `distro_series=jammy`, `status=Published`, re-queried per package |
| `VK_DRIVER_FILES` "only available with Loaders built with version 1.3.207 of the Vulkan headers and later"; `VK_ICD_FILENAMES` still works; both ignored for elevated processes | Vulkan-Loader `docs/LoaderInterfaceArchitecture.md:604-618`, `docs/LoaderDriverInterface.md:116-122, 202` (main) |
| DXVK: 1.10.3 `apiVersion = VK_MAKE_VERSION(1, 1, 0)`; required device extensions `VK_KHR_image_format_list`, `VK_KHR_swapchain`; wiki: "Legacy versions of DXVK require a Vulkan 1.1 capable driver", current needs Vulkan 1.4 and Wine 10.1; releases API shows v3.0 (2026-06-25) ... v3.1.1 (2026-09-15) | `dxvk_instance.cpp:132`, `dxvk_extensions.h:304, 307` @ v1.10.3; wiki Driver-support; GitHub releases API |
| crocus caps on gen < 6: GLSL 140, no GS, no SSBO/images, no sample shading, no cube arrays, no cull distance, 1 viewport, no compute | `crocus_screen.c:187-190, 311-321, 326-340, 355-358, 368-369` |
| Zink base requirement list (maintenance5, dynamic_rendering, timeline_semaphore, imageless_framebuffer, custom_border_color, line_rasterization with six modes, robustness2 nullDescriptor, scalarBlockLayout, ...) | `docs/drivers/zink.rst:36-79` |
| `INTEL_DEBUG` flags all exist; consumers: `sf` -> `elk_compile_sf.c:855`, `clip` -> `elk_compile_clip.c:72`, `gs` -> `elk_compile_ff_gs.c:630`, `urb` -> `crocus_state.c:775-780`, `reemit` -> `crocus_draw.c:409, 488`, `sync`/`submit`/`bat` -> `crocus_batch.c:951-996`; `no_hw` honoured at `crocus_batch.c:891`; compaction applies to G4X but not original gen4 (`elk_eu_compact.c:1562`) | `intel_debug.c:52-130`; `docs/envvars.rst:551-560, 823-826`; grep |
| WSL 2 needs Windows 10 x64 build 18362.1049+, the "Virtual Machine Platform" feature and virtualisation capabilities; "Ubuntu 22.04.5 LTS" is offered | https://learn.microsoft.com/en-us/windows/wsl/install-manual (fetched), steps 2, 3, 6 |
| Compute is not optional in Vulkan: a graphics-capable implementation must expose a queue family supporting graphics and compute; core minimum limits for compute and storage buffers/images are non-zero; CTS encodes the same minimums in its limit table | Vulkan-Docs `chapters/devsandqueues.adoc:1512`, `chapters/limits.adoc` Required Limits table (main); VK-GL-CTS `vktApiFeatureInfo.cpp:165, 232` (main) |
| ANGLE: "limits its core version to Vulkan 1.1", `kPreferredVulkanAPIVersion = VK_API_VERSION_1_1` | google/angle `vk_renderer.cpp:192-196` (GitHub mirror, main) |
| App READMEs: Vulkan-Tools CMake >= 3.22.1 / Python >= 3.10; Sascha Willems "Basic triangle using Vulkan 1.0"; vkmark C++17/glm/assimp and `-b vertex:duration=5.0`; vkQuake SDK >= 1.2.162; vkQuake2 on Raspberry Pi 4 / V3DV | READMEs fetched from raw.githubusercontent.com |

### Still unverifiable in this pass (left marked UNVERIFIED / ESTIMATE above)

- Whether crocus (or anything) actually starts under `intel_stub_gpu -p g4x`. Static reading
  found no blocker, and Mesa CI runs the same shim with crocus for `hsw`, but nothing pre-gen6 is
  exercised anywhere in tree. First thing to run once a Linux build environment exists.
- `intel_dump_gpu` capture on gen4 hardware; `intel_gpu_top` 1.26 on GM45 with kernel 6.8.12;
  debugfs/PMU availability in the custom kernel; hang blast radius. All need the laptop.
- CTS wall-clock on the L9400, memory per `deqp-vk` process, all build-time figures in 5.6.
  The case count is now measured; the runtime is still an ESTIMATE.
- Whether the `vulkan-cts-1.4.7.1` tag's mustpass is identical to `main` (counts above are main).
- Khronos Conformance Process Document rules on which CTS versions are accepted for which API
  version, and whether X.Org would sponsor an out-of-tree driver. Not fetched.
- GTK4 / Qt / Chromium requirements; DXVK 2.x minimum version; IGT mailing-list items; GVT-g
  statements; QEMU having no Intel iGPU model. Not re-checked; treat as the original author's
  leads.
- The i915 error-state file being "one-shot until cleared by writing to it" (downgraded above).

### Additional observations not in the first draft

- vkQuake's current README lists `libsdl3-dev` as a build dependency; Launchpad returns no
  `libsdl3`/`sdl3` source package for jammy (only `libsdl2` 2.0.20), so vkQuake needs SDL3 built
  into the private prefix or an older SDL2-based vkQuake tag (which tag: UNVERIFIED).
- In Mesa's `build-deqp.sh` the amd64 build *does* fetch the Vulkan Video samples
  (l.207-211); `-DDEQP_DISABLE_VK_VIDEO_TESTS=ON` is only passed for other architectures
  (l.213). Using `ON` here is still appropriate and is a documented CTS option (README l.101).
- Upstream v6.8 has `CONFIG_DRM_I915_CAPTURE_ERROR` `default y` and a `g4x_do_reset` path for
  GM45 (`drivers/gpu/drm/i915/Kconfig:89-99`, `gt/intel_reset.c:677-697`,
  `i915_drv.h:526-527`, fetched from the `v6.8` tag on GitHub). The laptop's custom config still
  has to be read.
- The AUB legacy path's GTT is limited ("The max we can handle is 64M", `aub_write.c:574`).
- Mesa CI's deqp suite files point at a concatenated `mustpass/vk-main.txt`
  (`src/intel/ci/deqp-hasvk-hsw.toml`, `build-deqp.sh:300-302`), not at `vk-default.txt`.

### Sources added by this pass

- https://api.github.com/repos/KhronosGroup/VK-GL-CTS/git/trees/f05a6727bd872108150bf3c847e07c51afd91532?recursive=1
- https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/main/external/vulkancts/mustpass/main/vk-default/ (all 196 files)
- https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/main/external/vulkancts/modules/vulkan/api/vktApiFeatureInfo.cpp
- https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main/chapters/devsandqueues.adoc and `chapters/limits.adoc`
- https://raw.githubusercontent.com/KhronosGroup/Vulkan-Loader/main/docs/LoaderDriverInterface.md
- https://raw.githubusercontent.com/doitsujin/dxvk/v1.10.3/src/d3d9/d3d9_interface.cpp and `src/d3d11/d3d11_device.cpp`
- https://api.github.com/repos/doitsujin/dxvk/releases
- https://raw.githubusercontent.com/google/angle/main/src/libANGLE/renderer/vulkan/vk_renderer.cpp
- https://raw.githubusercontent.com/torvalds/linux/v6.8/drivers/gpu/drm/i915/Kconfig, `gt/intel_reset.c`, `i915_drv.h`
- Launchpad `getPublishedSources` additionally for `spirv-llvm-translator-14/15`, `rustc`, `cargo`, `rustc-1.80`, `rustc-1.85`, `gtk4`
- Failed: https://registry.khronos.org/vulkan/specs/latest/man/html/VkQueueFlagBits.html (HTTP 403; the Vulkan-Docs source was used instead)
- Mesa tree additionally: `bin/drm-shim.py`, `.gitlab-ci/run-shader-db.sh`, `src/intel/meson.build`, `src/intel/blorp/meson.build`, `src/gallium/drivers/crocus/ci/gitlab-ci-inc.yml`, `src/intel/compiler/elk/elk_fs.cpp`, `elk_simd_selection.cpp`, `elk_eu_compact.c`
