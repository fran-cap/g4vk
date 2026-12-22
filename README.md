# g4vk: Vulkan 1.1 for the Intel GM45  

`g4vk` is a Vulkan 1.1 driver for Intel GM45 / GMA 4500MHD integrated graphics chipsets.    

**WARNING: G4VK IS NOT FULLY COMPLIANT WITH VULKAN 1.1**   
Several features are emulated in the CPU (see below table).    
g4bvk reports `conformanceVersion` 0.0.0.0 and logs as "not conformant" so make sure your program can support this.   

## Status

Project status is tracked in [`driver/STATUS.md`](driver/STATUS.md).

Current status:

1. Advertises Vulkan 1.1 with `VK_KHR_swapchain` (X11, xcb and xlib) and
   `VK_KHR_vulkan_memory_model`  
2. Vertex and fragment shaders run on the GPU through Mesa's `elk`
   compiler.  
   Compute shaders run on the CPU in an embedded llvmpipe.  
4. 4x multisampling is ordered-grid supersampling on a surface of twice
   the width and height (on the cpu).
5. Vulkan CTS 1.4.7.1 was ran on a x200s successfully w/ some test suite issues waived:
   ([`driver/ci/g4vk-gm45-waivers.txt`](driver/ci/g4vk-gm45-waivers.txt)).
6. Tested with Quake3e  using OpenArena, and mpv playing a video.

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
storage writes, atomics in vertex and fragment shaders, pipeline
statistics queries, `independentBlend`, `logicOp`, `depthClamp`,
`depthBounds`, wide lines, large points, multiple viewports, cull
distances, ETC2/ASTC, sparse and protected memory, host-cached memory,
Wayland surfaces.

### CTS state

- Suite: dEQP-VK 1.4.7.1
- Full sweep of all 55 groups aprox. 200,000 passing cases.  
- Known Failure Count: 326: 292 tests that write
  storage memory from a vertex or fragment shader, 32 multiview
  multisample tests, 1 confrmance-version check, 1 version of the Vulkan loader check.
- Constructs found to hang the GPU are lowered or refused in the driver (see compliance notes)  

## Performance against crocus (openGL)

Measured on a x200s vs Crocus:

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

## Build

Builds run in an Ubuntu 22.04 container and produce a relocatable
tarball for `-march=core2`:  

```powershell
.\toolchain\run.ps1 -Action check     # prerequisites
.\toolchain\run.ps1 -Action image     # the toolchain image
.\toolchain\run.ps1 -Action mesa      # Mesa + g4vk -> artifacts\x200-mesa-*.tar.zst
```

The driver sources under `driver/src/intel/vulkan_gen4/` are overlaid
onto the pinned Mesa checkout and wired in by `driver/mesa-wiring.patch`
and the numbered patches under `driver/patches/`.   
Details, options, actions @: [`docs/toolchain.md`](docs/toolchain.md).  

## Install, select, remove

[`docs/install.md`](docs/install.md) has the full procedure. 
TL;DR:  

```sh
bash x200-install.sh x200-mesa-<version>.tar.zst      # unpacks into ~/x200-mesa
X200_VK=gen4 source ~/x200-mesa/x200-env.sh           # this shell only
vulkaninfo --summary                                  # shows the GM45 device
vkcube
```

Without the environment script the Vulkan loader does not see the driver.
`x200_off` (or closing the shell) undoes the selection;
`rm -rf ~/x200-mesa` removes the installation.   
There is no distribution package.  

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
  
Limitations:

- The patches under `driver/patches/` carry a `Generated-by: LLM` trailer,
  as Mesa's contribution policy asks for AI-generated changes.
- Nothing from this repository has been submitted to Mesa, the kernel or
  the CTS. Mesa's policy requires a human to submit, to take
  responsibility and to write commit messages and comments personally;
  the defects found in upstream components along the way are collected in
  [`docs/research/08-upstream-bug-candidates.md`](docs/research/08-upstream-bug-candidates.md)
  as pointers for a human to evaluate, not as reports.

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

## License

MIT; see [`LICENSE`](LICENSE)
Other licenses not considered part of the library:

- simulator test inputs derived from the Vulkan CTS: 21 GraphicsFuzz shader tests and two draw captures, Apache-2.0  
- `g4bench` benchmark tool: , LGPL-2.1-or-later, Copyright © 2017 Collabora Ltd.

Additonal info:
[`NOTICE.md`](NOTICE.md)
[`LICENSES/`](LICENSES/).
[`docs/upstream-candidates.md`](docs/upstream-candidates.md)
