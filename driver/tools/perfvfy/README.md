# perfvfy

Self-checking Vulkan tests written for the independent verification of the
performance milestone (BO cache, program signature, draw state and binding
caches, `I915_EXEC_NO_RELOC`, X-tiled swapchain images, pre-packed
SURFACE_STATE of image views). Every test computes the expected image on the
CPU and compares the read-back pixels, so no reference driver is needed; the
same binary runs on llvmpipe for a sanity check.

Exit status: 0 every image as expected, 1 a mismatch, 2 an API error or a
missing capability.

## Build

```sh
VK_INC=<dir with vulkan/vulkan.h> ./build.sh   # VK_LIB=<loader> optional
```

`build.sh` handles `VK_INC` and `VK_LIB` as `driver/tools/g4bench/build.sh`
does and links libxcb for the `wsi` mode. The SPIR-V arrays (`*_spv.h`) are
generated from `shaders/` by `regen-spv.sh` (glslangValidator, in the
toolchain image).

`run.sh [VAR=value ...] -- <mode> <args>` runs one mode and prints its exit
status, the wall time, the first line of the GPU error state and the dmesg
`GPU HANG` count (through `sudo -n`). Source the environment script of the
deployed build first (`X200_VK=gen4 source ~/x200-mesa/x200-env.sh`), or set
`PERFVFY_ENV` to the script.

## The draw workload

The modes other than `pingpong`, `wsi` and `views` render a grid of `N`
quads into a 256x256 RGBA8 target. Each draw's colour comes from four
independent sources: R from the VS UBO of set 0 (pipeline 0) or a uniform
texel buffer of set 1 (pipeline 1), G from a dynamic-offset FS UBO, B from
a 4x4 texture of set 1 read through one of two samplers (CLAMP_TO_EDGE or
REPEAT, which read different halves of the texture), A from vertex buffer 1.
A configuration (`struct cfg`) chooses the number of draws, the number of
distinct sets, dynamic offsets, textures and vertex buffers (`K0 KD K1 M`,
up to 20 each), the pipelines (`P`), the order pattern (cyclic, random,
one change per draw, runs of up to 700 equal draws), rebinding of unchanged
state, separate vertex buffers, barriers inside the render pass every few
draws, and a second submission of the same command buffer after other work.
Large `N` exceed one 256 KiB state BO, so the switch of state BO
(STATE_BASE_ADDRESS mid-segment) is exercised: about 1100 switches per 100
configurations.

## Modes

| Mode | Arguments | What it checks |
|---|---|---|
| `ksweep` | `count seed [maxN]` | `count` random configurations in one process, one target; prints each failing configuration as a `kone` line |
| `kone` | `N K0 KD K1 M P pattern seed rebind vbsep barrier resubmit` | one configuration (reproduces a `ksweep` failure); `VFY_DUMP=<file.ppm>` writes the image |
| `threads` | `nthreads iters seed` | one device, up to 16 threads each recording and submitting into its own target and pool (shared queue under a mutex) |
| `multidev` | `iters seed` | two devices in one process: alternating, concurrent, and one device after the other was destroyed |
| `heapfull` | `iters seed` | device memory allocated up to the heap limit (never touched), then frames: batch, state and temporary BOs must come from the BO cache |
| `pingpong` | `rounds frames` | render B sampling A, then A sampling B, in one command buffer with only the render pass dependencies; each round adds 8/255 |
| `wsi` | `frames-per-size rounds [WxH ...]` | swapchain at several window sizes (X-tiled scanout), each frame read back by a copy and, where the surface allows SAMPLED, by sampling it; even frames render through an application image bound to the swapchain image's memory; `VFY_XSHOT=1` also compares the window contents from X `GetImage` after the last present |
| `views` | none | image views of every type, including views whose image usage allows a use their type does not (a cube view of an image with INPUT_ATTACHMENT usage, `dEQP-VK.image.sample_cubemap.write_face_0`); then face views of a 6-layer (Gen4 cube layout) and a 12-layer (2D-array layout) cube-compatible image read as input attachments, cube views sampled per face, 2D-array views of faces 0-5 and 2-4 of the 6-layer image sampled per layer (sampled from its 2D-array shadow, STATUS missing item 7), and 3D images 64, 1024 and 2048 deep sampled per slice |
| `depthfilter` | none | a measurement, not a check (exit 0 unless an API call fails): an 8x8 0/1 column pattern in D32_SFLOAT and D24_UNORM_S8_UINT, 2D-array layer and cube faces, sampled with LINEAR and NEAREST plain samplers at a texel boundary, two texel centres and a quarter texel off, and through LESS_OR_EQUAL shadow samplers with references 0.05 ... 0.95 (STATUS missing item 9, validator rule M-06) |
| `samplers` | none | 16 separate samplers in one shader: 14 filtering ones (levels by `minLod` = `maxLod`, CLAMP_TO_BORDER or CLAMP_TO_EDGE, white or transparent black border) each used with a 2D, a 1D and a native (8x8) cube image, six of them with an NPOT (7x7, lowered) cube, and two compare samplers (LESS, GREATER) with a depth 2D array and a depth cube (per-texel compare through fetch-class entries), plus a `texelFetch`: more SAMPLER_STATE entries than the 4-bit Sampler Index of a Gen4 message reaches (`driver/patches/0005`); once in the FS (pixel k of a 64x1 target) and once in the VS (point k) |

Typical runs on the X200s: `ksweep 400 <seed>` (about 4 minutes), `threads
4 150 <seed>`, `multidev 100 <seed>`, `wsi 64 1`, `views`, `depthfilter`.

## Known results

- Build g4vk-7147723d6c4d (package D before the texture cache invalidate
  after STATE_BASE_ADDRESS): `ksweep 200` fails 19 configurations.
- Build g4vk-10953065dd2c: `views` aborts in `vkCreateImageView` (the
  input-attachment SURFACE_STATE template of a cube view).
- Build g4vk-95c4d504bcd4 (and the same driver library since): `views`
  0 checks failed; `depthfilter`: R24_UNORM_X8 with LINEAR filters
  (0.5 1 0 0.75), R32_FLOAT with LINEAR returns one texel of the
  footprint, not the nearest one (0 1 0 0; NEAREST gives 0 1 0 1).
