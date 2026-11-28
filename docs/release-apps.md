# Release applications

The 1.0.0 criterion "a real application runs on the driver: a basic 3D
renderer or an emulation engine that has Vulkan" is checked with the
applications below. This page records the choice, the build recipe, the
first run on the host and the first run on the X200s (2026-11-26: Quake3e
with OpenArena ran correctly and 24-33 % faster than the same engine on
crocus; full results in `driver/STATUS.md`, "Applications").

## Choice

| Role | Application | Why |
|---|---|---|
| Primary | Quake3e (Vulkan renderer) with OpenArena 0.8.8 data | A complete 3D game on libre data. Vulkan 1.0, one required feature (`fillModeNonSolid`), `VK_KHR_swapchain` only; adapts by itself to 4 descriptor sets, missing `wideLines` and missing VS/FS stores. Default path is one pass to the swapchain |
| Light secondary | mpv 0.34.1 with libplacebo 4.192.1 (the jammy packages), `--vo=gpu --gpu-api=vulkan` | An everyday use. Runs on the X200s since hw-int12 (timeline semaphores enabled in gap-rest2; STATUS "Applications") |
| Fallback (3D) | vkQuake 1.13.1 with LibreQuake | Older release line that still fits 4 descriptor sets; exercises input attachments, storage-usage colour buffers and CPU compute. Recipe present, not built or run |
| Emulator option | PPSSPP 1.20.4 | Vulkan 1.0, every feature optional, picks D24S8, builds with jammy's toolchain. No recipe yet |

### Candidates

Requirements were read from each project's device-selection code (file and
line at the revision named). "Lacks" lists only what is fatal at start-up.

| Candidate (revision) | Vulkan | Fatal requirements g4vk lacks | Code / data licence | jammy package | Verdict |
|---|---|---|---|---|---|
| Quake3e (dec793d) | 1.0 (`code/renderervk/vk.c:1347`) | none; `fillModeNonSolid` required (`vk.c:1767`) and present | GPL-2 / OpenArena GPL-2 | no (data packages exist but carry stub QVMs) | primary |
| vkQuake 1.36 / 1.37 | 1.0/1.1 | 5 descriptor sets in the world and MD5 layouts (`Quake/gl_rmisc.c:1815,1869`) against `maxBoundDescriptorSets` 4; build needs meson >= 1.3 and Vulkan headers 1.4 | GPL-2 / shareware or LibreQuake (BSD-3) | no | no |
| vkQuake 1.13.1 | 1.0/1.1 | none; three compute paths, each with a cvar to turn it off; a full-screen pass with `pow()` every frame | same | no | fallback |
| Yamagi Quake II + ref_vk (338ba2f) | 1.0 | none; unnormalized-coordinate sampler and `pow()` on the main path, point sprites need `largePoints` (1 px here) | GPL-2 / demo data not redistributable | 8.01 without `ref_vk.so` | data rules it out |
| vkQuake2 (6763f20) | 1.0 | none; first device taken, errors discarded in release builds | same | no | worse than ref_vk |
| vkQuake3 (650bd62) | 1.0 | none; push constants exactly 128 bytes, `VK_CHECK` never aborts | GPL-2 | no | nothing over Quake3e |
| vkDOOM3 (be53b9d) | 1.0 | Windows only; `imageCubeArray`, `depthClamp` (`RenderBackend_VK.cpp:584`) | GPL-3 / commercial data | no | no |
| RBDOOM-3-BFG (ea29c00) | 1.2 | version, `imageCubeArray`, descriptor indexing, timeline semaphores (`neo/sys/DeviceManager_VK.cpp:1010`) | GPL-3 / commercial data | no | no |
| PPSSPP 1.20.4 | 1.0 (`Common/GPU/Vulkan/VulkanContext.cpp:116`) | none; every feature optional (`:730-740`) | GPL-2+ / homebrew | no | emulator option |
| Flycast 2.7 | 1.0 | none (`core/rend/vulkan/vulkan_context.cpp:555`) | GPL-2 / homebrew, BIOS-free start unverified | no | second emulator |
| Dolphin (44a1e006) | 1.0 | none at device creation; build needs cmake 3.25 and C++23, CPU far too slow | GPL-2+ | no | no |
| DuckStation (030a6179) | 1.0 | none at device creation; CC-BY-NC-ND code | non-free | no | no |
| PCSX2 2.8.2 | 1.1 | `VK_KHR_push_descriptor` (`GSDeviceVK.cpp:82`) | GPL-3 | 1.6.0 without Vulkan | no |
| RetroArch 1.22.2 | 1.0 | none (`gfx/common/vulkan_common.c:527`) | GPL-3 / cores and homebrew | 1.7.3 built with `--disable-vulkan` | possible, only the presentation is Vulkan |
| mpv 0.34.1 + libplacebo 4.192.1 | 1.1 | timeline semaphores (`src/vulkan/context.c:1140`) | GPL-2+ / any video | yes | secondary, runs on the X200s (hw-int12) |
| mpv with libplacebo >= 6.292 | 1.2 | version | | no | no |
| SDL3 GPU 3.4.20 | 1.0 | `independentBlend`, `imageCubeArray`, `depthClamp` (`src/gpu/vulkan/SDL_gpu_vulkan.c:12668-12676`) | zlib | no | no |
| SDL3 2D renderer | 1.0 | none | zlib | no | trivial load |
| Godot 4.7.2 | 1.0 | none at device creation; Forward+/Mobile need compute and more descriptors than claimed (not verified in the renderer sources); the Compatibility renderer is GLES3 | MIT | 3.2.3 (GLES) | no |
| bgfx (3fe177f6), Filament 1.81.0 | 1.1 | none at device creation; examples not checked | BSD-2 / Apache-2 | no / 1.9.25 | not pursued |
| zink (Mesa bb986060) | | `nullDescriptor`, timeline semaphores, `KHR_maintenance5`, `KHR_dynamic_rendering` (`zink_screen.c:3889,3960`, `zink_device_info.py:69,217`) | | | no |
| DXVK 2.x / 1.10.3 | 1.3 / 1.1 | version; or geometry shaders, `depthClamp`, `independentBlend`, `multiViewport` (`src/d3d9/d3d9_device.cpp:3895`) | | 1.9.4 | no |
| Sascha Willems examples (d2d49bf7) | 1.1 | none for the base examples; already run at M6 | MIT | no | renderer test, not an application |

## Build

```powershell
.\toolchain\run.ps1 -Action apps -Memory 4g -Jobs 2          # Quake3e -> artifacts\x200-apps-<date>-core2.tar.zst
.\toolchain\run.ps1 -Action apps -Memory 4g -Jobs 2 -ScriptArgs '--with','quake3e,vkquake'
```

`toolchain/build-apps.sh` follows `build-vulkan-tools.sh`: pinned sources
(`versions.env`: `QUAKE3E_COMMIT`, `VKQUAKE_TAG`) fetched into the volume,
`-march=core2`, ccache, a stage tree, `X200-BUILD-INFO.txt`, the ELF report
with the glibc 2.35 check, and a tarball. The toolchain image has no SDL2 or
audio development packages; the script installs `libsdl2-dev`, `libogg-dev`
and `libvorbis-dev` into the running container and keeps the archives in the
volume (`/work/apps/apt-archives`), so the shared image is unchanged.

Quake3e is built as one binary with the Vulkan renderer linked in
(`BUILD_SERVER=0 USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=vulkan USE_OPENGL=0
USE_CURL=0`). Measured: 3.3 MiB artifact, highest glibc symbol version 2.34.
Run-time libraries on the laptop: `libsdl2-2.0-0`, `libvorbisfile3`.

Game data is not built, packaged or committed. OpenArena 0.8.8 is the
upstream release archive (GPL-2, 425 MB, `OPENARENA_URL` and
`OPENARENA_SHA256` in `versions.env`). The jammy packages
(`openarena-088-data` and the six it depends on) do not work with Quake3e:
their `vm/*.qvm` files are 29-byte stubs because the distribution's engine
loads native game libraries, and Quake3e stops with "VM_Create on UI
failed".

mpv is the jammy package (`apt install mpv`) and is not built.

## First run on the host: `apps-shim`

```powershell
.\toolchain\run.ps1 -Action apps-shim -Memory 4g
.\toolchain\run.ps1 -Action apps-shim -Memory 4g -ScriptArgs '--only','quake3e,quake3e-fbo','--gdb'
```

`toolchain/apps-shim.sh` runs each application in the container on g4vk
under a drm-shim with a window on Xvfb, and reports what the application
asked of the driver: every line g4vk logs (refusals, unimplemented paths,
invalid-usage reports), the exit status or signal, and the findings of the
command-stream validator over every execbuf the application submitted
(modelling shim `libg4vk_val_drm_shim.so` plus `g4vk-batchcheck`, when
`-Action validate` has built them; otherwise the no-op shim without
captures). With `--gdb` each application runs a second time under gdb,
which prints the extensions and features of `vkCreateDevice` and a
backtrace into the application for every driver message.

Presenting under a shim: Xvfb has no DRI3 and the shims pass no dma-bufs, so
the swapchain path of the laptop cannot run. `MESA_VK_WSI_DEBUG=sw` makes
the common WSI use CPU-mapped linear images of the driver and present them
with X11 PutImage/SHM. That needed no driver change: vkcube presents 120
frames this way (243 execbufs, validator clean). Rendering goes through the
same driver paths as on the laptop; the scanout allocation (X-tiled,
dma-buf, kernel tiling) does not, and stays a hardware check. This is the
"headless WSI loop" the validator work left open (`docs/design/
batch-validator.md` 5.3, option 1).

The shim executes nothing, so no picture is judged and a shader that would
hang or miscompute on the GM45 is not seen. What the run does show is every
API path that is refused, asserts or crashes, and every command stream the
validator rules reject.

### Results (2026-11-26, driver build g4vk-e4ad3d0fc82d, modelling shim)

| Workload | Result | Execbufs / draws | Driver messages | Validator |
|---|---|---|---|---|
| vkcube, 120 frames | exit 0 | 243 / - | none | clean |
| Quake3e, OpenArena map `oa_dm1` with one bot, 600 frames, defaults | exit 0 | 1885 / 21024 | none | 0 findings |
| Quake3e, same map, `r_fbo 1`, 4x multisampling, bloom, HDR (R16G16B16A16_UNORM colour), 16x anisotropy | exit 0 | 1783 / 36853 | none | 0 findings |
| mpv, generated test picture | exit 2 before any submission | 0 | none | - |

What Quake3e asks for at `vkCreateDevice` (gdb): extensions
`VK_KHR_swapchain`, `VK_KHR_dedicated_allocation`,
`VK_KHR_get_memory_requirements2`; features `fillModeNonSolid` and
`samplerAnisotropy`. It selects D24_UNORM_S8_UINT, B8G8R8A8_UNORM
presentation, IMMEDIATE present mode, and reports a 2048 maximum texture
size and 8 texture units for itself. No refusal, assert, unsupported-feature
path or validator finding occurred in either configuration.

Problems found:

| # | Application call site | What happens | What it needs |
|---|---|---|---|
| 1 | mpv / libplacebo 4.192.1 `src/vulkan/context.c:1140` (`pl_vulkan_create`, device creation) | "Selected vulkan device does not support timeline semaphores!", no device is created | `VK_KHR_timeline_semaphore` with `timelineSemaphore`. g4vk has binary DRM syncobjs only (`g4vk_device.c:832`); Mesa's emulated timeline type (`vk_sync_timeline` over the binary type, threaded submit, as hasvk uses it) is the route. Everything else libplacebo asks for is optional (push descriptor, external memory fd, host query reset); timers are skipped when `timestampValidBits` is 0 (`src/vulkan/gpu.c:126`) |
| 2 | Quake3e with the jammy OpenArena data packages, `VM_Create` | "truncated image header (29 bytes long)", "VM_Create on UI failed" | not a driver matter: use the upstream archive |

Not covered by this run, and therefore open for the hardware session:
correctness of the picture, frame rate, the X-tiled scanout path with
DRI3, sound, input, the `pow`-heavy and compute paths of the vkQuake
fallback, and mpv beyond device creation.

## On the laptop

Done on 2026-11-26 as described below; the scripts used are in
`scripts/apps/` (copy the directory to the laptop):

| Script | Does |
|---|---|
| `q3-build-gl.sh` | builds the OpenGL comparison binary `~/x200-apps/bin/quake3e-gl` on the laptop: same commit and flags, OpenGL renderer (needs `libsdl2-dev`) |
| `q3-run.sh <tag> vk/gl/glx <plan> [args]` | one run on `:0` driven by a plan file; log, exit status, in-game and X screenshots, error state and GPU HANG count |
| `plans/record.plan` | `oa_dm1` with three bots, spectator following one, records `demos/bench1` (copy it to `baseoa/demos` of the data tree) |
| `q3-timedemo.sh <name> <runs> [args]` | timedemo of `bench1`, Vulkan and OpenGL interleaved |
| `q3-maps.sh <tag> <map...> [-- args]` | the same view on both renderers per map (`viewpos` / `setviewpos`) |

Learned on the laptop: the client reads console commands only from a tty,
so `q3-run.sh` runs it on a pty; `in_nograb 1` forbids fullscreen (use
`in_nograb 0` with `r_fullscreen 1`); the panel is 1440x900, which
`r_mode -2` selects; the jammy `ioquake3` was not needed, the OpenGL
build of the same Quake3e commit is the closer comparison.

```sh
tar -C ~/x200-apps -xf x200-apps-<date>-core2.tar.zst
sudo apt install libsdl2-2.0-0 libvorbisfile3 unzip
# OpenArena 0.8.8: fetch OPENARENA_URL (versions.env), check the SHA-256, unzip to ~/x200-apps/data
X200_VK=gen4 source ~/x200-mesa/x200-env.sh
DISPLAY=:0 ~/x200-apps/bin/quake3e +set fs_basepath ~/x200-apps/data/openarena-0.8.8 \
  +set fs_basegame baseoa +set r_fullscreen 0 +set r_mode -1 \
  +set r_customwidth 1280 +set r_customheight 800 +set s_initsound 0 +set in_nograb 1 \
  +set r_swapInterval 0 +devmap oa_dm1 +addbot sarge 1 +wait 600 +quit
```

For a repeatable benchmark, record a demo once on the laptop (`g_synchronousClients 1`,
`record <name>`, play, `stoprecord`) and replay it with
`+set timedemo 1 +set nextdemo quit +demo <name>`; OpenArena ships no demo.
The same demo on `ioquake3` with crocus (jammy package) gives the OpenGL
comparison.
