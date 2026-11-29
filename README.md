# g4vk: Vulkan 1.1 for the Intel GM45  

`g4vk` is a Vulkan 1.1 driver for Intel GM45 / GMA 4500MHD integrated  
graphics chipsets. It is a userspace, out of tree Vulkan ICD only (library `libvulkan_intel_gen4.so`,
manifest `intel_gen4_icd.json`) pinned to Mesa's tree.  

**WARNING: G4VK IS NOT FULLY COMPLIANT WITH VULKAN 1.1** 
Several features are emulated in the CPU.  
On load the log will report `conformanceVersion` 0.0.0.0
and logs a "not conformant" warning at start-up. 

## Status

Project status is tracked in [`driver/STATUS.md`](driver/STATUS.md).

Current status:

1. Advertises Vulkan 1.1 with `VK_KHR_swapchain` (X11, xcb and xlib) and
   `VK_KHR_vulkan_memory_model`
2. Vertex and fragment shaders run on the GPU through Mesa's `elk`
   compiler. Compute shaders run on the CPU in an embedded llvmpipe.
3. 4x multisampling is ordered-grid supersampling on a surface of twice
   the width and height (on the cpu).
4. Vulkan CTS 1.4.7.1 was ran on a x200s sucessfully with 0 known failures
   several test suite failures with the CTS suite itself, see:
   ([`driver/ci/g4vk-gm45-waivers.txt`](driver/ci/g4vk-gm45-waivers.txt)).
5. Tested with: Quake3e with OpenArena data, and mpv.

### What is emulated

| Vulkan functionality | How |
|---|---|
| Compute pipelines, storage buffers and images, atomics, the memory model | CPU, embedded llvmpipe; images are copied to and from the GPU around each dispatch |
| 4x multisampling, sample shading, resolves, alpha-to-coverage | 2x2 supersampling; the fragment shader runs per sample |
| BC6H and BC7 textures | decoded on the CPU after every write (BC1 to BC5 are native) |
| Cube maps with non-power-of-two faces, depth, integer or compressed formats; cube base level and level-count views | sampled as 2D arrays with face selection, LOD and seamless edges in the shader |
| Depth compare on cube and array textures, `textureGather`, `textureQueryLod`, integer `textureLod`/`textureGrad` in vertex shaders, integer border colours, unnormalized coordinates | texel fetches and arithmetic in the shader |
| Linear minification of non-power-of-two REPEAT textures at the wrap edge | filtered in the shader |
| Indirect draws and the Count variants, device-side events, query-result copies | CPU jobs between batches |
| Multiview | every draw replayed per view |
| Timeline semaphores | Mesa's emulation over binary sync objects |
| Vertex binding stride 2048 | repacked per draw on the CPU |
| Integer division, `pow`, half-float packing, bit counting | lowered to plain ALU code |
| Shaders that nest control flow deeper than the EU mask stacks (16 IF, 8 loops) | control flow flattened |
| Read-only storage buffers and images in vertex and fragment shaders | buffer surfaces and texel fetches |

Not implemented:
Geometry and tessellation shaders,
storage writes and atomics in vertex and fragment shaders, pipeline
statistics queries, `independentBlend`, `logicOp`, `depthClamp`,
`depthBounds`, wide lines, large points, multiple viewports, cull
distances, ETC2/ASTC, sparse and protected memory, host-cached memory,
Wayland surfaces.

### CTS state

- Suite: dEQP-VK 1.4.7.1
- The release build ran a full sweep of all 55
  groups, with both halves of `pipeline.*`: about 200,000 passing cases.
- Known Failure Count: 326: 292 are tests that write
  storage memory from a vertex or fragment shader without requiring the
  optional feature that allows it (seven test families), 32 are multiview
  multisample tests that assume the standard sample locations without
  checking the property, 1 is the conformance-version check, 1 depends on
  the version of the Vulkan loader.
- Constructs found to hang the GPU are lowered or refused in the driver

## Performance against crocus (openGL)

All numbers are from one ThinkPad X200s, measured in the sessions recorded
in `driver/STATUS.md`. The comparison is the OpenGL driver for the same hardware
(crocus, Mesa 23.2.1 of Ubuntu 22.04) running the OpenGL counterpart of
each workload.

| Workload | g4vk | crocus | Ahead |
|---|---|---|---|
| Quake3e timedemo, OpenArena, 640x480 (fps) | 267 | 201 | g4vk |
| Quake3e timedemo, 1440x900 (fps) | 74.6 | 55.7 | g4vk |
| vkmark vertex (fps; glmark2-es2 build) | 364 | 318 | g4vk |
| vkmark texture (fps) | 349-357 | 319-321 | g4vk |
| vkmark shading: gouraud / blinn-phong / phong / cel (fps) | 296 / 255 / 208 / 199 | 262 / 233 / 195 / 187 | g4vk |
| vkmark effect2d edge (fps) | 202 | 171 | g4vk |
| vkmark effect2d blur (fps; not the same work, see below) | 92 | 95 | - |
| 5x3 blur, 800x600, same shader and texture (ms per frame) | 9.016 | 9.052 | level |
| 3 full-screen textured layers, 800x600 (ms) | 5.298 | 5.521 | g4vk |
| 1000 draws per frame, no state change (ms) | 0.352 | 0.456 | g4vk |
| 1000 draws, a push constant or uniform per draw (ms) | 1.174 | 1.891 | g4vk |
| 1000 textured draws (ms) | 1.520 | 2.320 | g4vk |
| 1000 triangles in one draw (ms) | 0.214 | 0.272 | g4vk |
| 10 draws per frame (ms) | 0.147 | 0.175 | g4vk |
| 1 draw per frame (ms) | 0.145 | 0.180 | g4vk |
| Bare 800x600 clear (ms) | 0.659 | 0.683 | g4vk |
| Bare 256x256 clear (ms) | 0.129 | 0.167 | g4vk |

Figures are from release 1.0.1 at the normal power management. vkmark's
blur scene samples an sRGB texture and glmark2's does not; the sRGB decode
costs either driver about 21 %. On the same shader and texture the two
drivers are within 0.6 % of each other in four variants, each ahead in
two. Frames that wait for a very short GPU job use an adaptive wait
(`G4VK_DEBUG=nowaitspin` turns it off), which keeps one core busier in
such loops.

## Developed and tested on

| | |
|---|---|
| Machine | Lenovo ThinkPad X200s |
| GPU | Intel GM45 Express (Mobile 4 Series), GMA 4500MHD, PCI 8086:2a42, revision 07 |
| CPU, memory | Core 2 Duo L9400 (1.86 GHz, Penryn), 8 GiB RAM (upgraded on 2026-11-28, after all recorded results, which ran with 3.8 GiB), no swap |
| Panel | 1440x900 |
| System | Lubuntu 22.04 (Ubuntu 22.04.5, glibc 2.35), kernel 6.8, Xorg with the modesetting driver |
| Mesa | 27.0.0-devel at the commit pinned in `toolchain/versions.env` |
| Vulkan loader | 1.3.204 (distribution) |

## Build

Builds run in an Ubuntu 22.04 container (Docker Desktop on Windows is the
path that was used; a WSL chroot path exists) and produce a relocatable
tarball for `-march=core2`:

```powershell
.\toolchain\run.ps1 -Action check     # prerequisites
.\toolchain\run.ps1 -Action image     # the toolchain image
.\toolchain\run.ps1 -Action mesa      # Mesa + g4vk -> artifacts\x200-mesa-*.tar.zst
```

The driver sources under `driver/src/intel/vulkan_gen4/` are overlaid
onto the pinned Mesa checkout and wired in by `driver/mesa-wiring.patch`
and the numbered patches under `driver/patches/`. Details, options and
the host-side test actions: [`docs/toolchain.md`](docs/toolchain.md).

## Install, select, remove

[`docs/install.md`](docs/install.md) has the full procedure. In short, on
the laptop:

```sh
bash x200-install.sh x200-mesa-<version>.tar.zst      # unpacks into ~/x200-mesa
X200_VK=gen4 source ~/x200-mesa/x200-env.sh           # this shell only
vulkaninfo --summary                                  # shows the GM45 device
vkcube
```

Without the environment script the Vulkan loader does not see the driver.
`x200_off` (or closing the shell) undoes the selection;
`rm -rf ~/x200-mesa` removes the installation. There is no distribution
package.

## Known limits

- One device family (GM45/G4X), one tested machine, X11 only.
- Not conformant; 326 waived CTS cases as described above.
- The GM45 has one 2 GiB global GTT shared by all clients and only a
  whole-GPU reset: a GPU hang caused by any client disturbs every client.
  Known hanging constructs are fenced in the driver; an unknown one would
  not be.
- The heap is reported as 1.5 GiB on a 4 GiB machine; a single allocation
  is at most 1 GiB.
- Large shaders compile slowly (the largest CTS fragment shaders take 30
  to 45 s on the Core 2).
- A wait on a compute dispatch blocks the submitting thread for the
  duration of the CPU work.
- `isinf()` is false and `isnan()` true for an infinity in vertex and
  fragment shaders, as on crocus (an `elk` property on Gen4).
- 4x sample positions are an ordered grid, not the standard pattern.
- The X server keeps using the distribution's Mesa; only processes started
  with the environment set use this build.

## How this was developed

The code, the patches to Mesa, the tools and the documentation in this
repository were written by an AI coding assistant (large language model)
directed by the repository owner. They were not written by hand and
then assisted; the model produced them. Verification is by execution: a
change counts as working only after it ran on the ThinkPad X200s, with
the kernel log and the GPU error state checked after every run, and
`driver/STATUS.md` records for each claim where and how it was verified.

Consequences a reader should know:

- The patches under `driver/patches/` carry a `Generated-by: LLM` trailer,
  as Mesa's contribution policy asks for AI-generated changes.
- Nothing from this repository has been submitted to Mesa, the kernel or
  the CTS. Mesa's policy requires a human to submit, to take
  responsibility and to write commit messages and comments personally;
  the defects found in upstream components along the way are collected in
  [`docs/research/08-upstream-bug-candidates.md`](docs/research/08-upstream-bug-candidates.md)
  as pointers for a human to evaluate, not as reports.
- Session names such as `hw-int12` in the documents identify the hardware
  test session a result comes from; the raw logs of those sessions are
  not part of the repository.

## Documents

| Path | Content |
|---|---|
| [`driver/STATUS.md`](driver/STATUS.md) | implemented, emulated, refused; verification per milestone and round |
| [`CHANGELOG.md`](CHANGELOG.md) | milestones up to 1.0.1 |
| [`docs/install.md`](docs/install.md) | install from a tarball, select per process, remove |
| [`docs/toolchain.md`](docs/toolchain.md) | build environment, build scripts, host-side tests |
| [`docs/release-1.0.md`](docs/release-1.0.md) | release checklist and the audit of the expected failures |
| [`docs/release-apps.md`](docs/release-apps.md) | the applications run for the release |
| [`docs/research/`](docs/research/) | prior art, the gap between Gen4.5 and Vulkan 1.1, Mesa and i915 notes, hardware workarounds, upstream bug candidates |
| [`docs/design/`](docs/design/) | design notes: CPU compute and supersampling, the EU simulator, the command-stream validator |
| [`docs/hardware/`](docs/hardware/) | inventory of the test machine |
| [`NOTICE.md`](NOTICE.md), [`LICENSE`](LICENSE) | licences and origins |

## Licence

MIT, as Mesa; see [`LICENSE`](LICENSE) (copyright "g4vk
contributors"). Two groups of files keep the licence of their source,
and none of them is part of the driver library:

- simulator test inputs derived from the Vulkan CTS: 21 GraphicsFuzz
  shader tests and two draw captures, Apache-2.0, each with the copyright
  notice of its CTS source;
- six files of the `g4bench` benchmark tool (three shaders derived from
  vkmark and their SPIR-V arrays), LGPL-2.1-or-later, Copyright © 2017
  Collabora Ltd.

[`NOTICE.md`](NOTICE.md) lists them by path; the licence texts are in
[`LICENSES/`](LICENSES/). Upstream reports and patches that could come
out of this work are listed for the owner in
[`docs/upstream-candidates.md`](docs/upstream-candidates.md); nothing has
been submitted.

No binaries are published: the driver is built from source with the
toolchain in this repository (section "Build" above,
[`docs/toolchain.md`](docs/toolchain.md)), and installed from the
resulting tarball ([`docs/install.md`](docs/install.md)).
