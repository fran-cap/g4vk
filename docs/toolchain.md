# Build toolchain

This document covers how Mesa with the g4vk driver, the Vulkan CTS and the
Vulkan demo tools get built for the ThinkPad X200 and how a build reaches
the laptop. End-user installation is in `docs/install.md`.

Sections 1 to 8 were written on 2026-11-22, before the driver existed, and
keep that state where they say so (section 2 and the legend-marked parts of
section 7 describe the first set-up of the build host; the meson command
line in section 3 predates the driver). Since then every script here has
run many times: `build-mesa.sh` overlays `driver/src/intel/vulkan_gen4`
onto the pinned Mesa tree, applies `driver/mesa-wiring.patch` and
`driver/patches/*.patch`, adds `intel_gen4` to `-Dvulkan-drivers`, and
names the tarball `x200-mesa-<version>-<commit>-g4vk-<driver hash>-<march>`
(section "Build name").
Sections 9 and 10 and "Slots" are current.

Legend used throughout:

- **VERIFIED-RUN** - executed on the dev machine on 2026-11-22
- **VERIFIED-STATIC** - checked against source, package indices or a parser, but not executed end to end
- **UNTESTED** - written, never executed (nothing that needs a Linux userland could run, see section 2)

## 1. Overview

```
Windows 10 dev machine                              ThinkPad X200 (Lubuntu 22.04.5)
----------------------                              -------------------------------
toolchain\run.ps1  --docker-->  ubuntu:22.04 image
   (or run-wsl.sh in WSL)        setup-jammy.sh  (packages, meson, SPIRV-Tools, glslang)
                                 build-mesa.sh          -> artifacts\x200-mesa-*.tar.zst
                                 build-vulkan-tools.sh  -> artifacts\x200-vktools-*.tar.zst
                                 build-cts.sh           -> artifacts\x200-deqp-vk-*.tar.zst
scripts\deploy-to-x200.ps1  --scp/ssh-->  ~/x200-mesa/{mesa,vktools,cts}/<build>/ + current
                                          source ~/x200-mesa/x200-env.sh   (per-shell opt-in)
scripts\x200-probe.sh       read-only inventory of the laptop
```

Why a jammy userland and not "whatever WSL has": the laptop has glibc 2.35.
Binaries linked on a newer distribution (Ubuntu 24.04 = glibc 2.39) fail to
load there. Every build script refuses to run outside Ubuntu 22.04
(`require_jammy` in `toolchain/common.sh`), and each artifact carries
`X200-NEEDED-LIBS.txt`; the build fails if anything references a glibc symbol
version above 2.35.

### Files

| Path | Purpose |
| --- | --- |
| `toolchain/versions.env` | All version pins (Mesa commit, meson, SPIRV-Tools, glslang, CTS, Vulkan-Tools) |
| `toolchain/Dockerfile` | `FROM ubuntu:22.04`, runs `setup-jammy.sh` stage by stage |
| `toolchain/setup-jammy.sh` | Package list and from-source pieces; shared by Docker and the WSL chroot |
| `toolchain/native-x200.ini` | Meson native file pinning `llvm-config-15` |
| `toolchain/common.sh` | Helpers: pins, work dirs, pinned fetch, tarball, ELF/glibc report |
| `toolchain/build-mesa.sh` | Mesa: configure, build, DESTDIR install, tarball |
| `toolchain/build-cts.sh` | Vulkan CTS `deqp-vk` |
| `toolchain/build-vulkan-tools.sh` | `vkcube`, `vkcubepp`, `vulkaninfo` (+ a newer Vulkan loader, optional) |
| `toolchain/simtest.sh` | g4sim routine step: unit tests, generated corpus, corpus run (section 9) |
| `toolchain/shim-gate.sh` | Gate B: vulkaninfo and dEQP-VK on the no-op drm-shim, compared with a reference run (section 9) |
| `toolchain/texemu.sh` | Lowering-equivalence harness: g4vk's texture lowering run inside a separate lavapipe build and judged by dEQP-VK (section 10) |
| `toolchain/run.ps1` | Windows entry point (Docker Desktop) |
| `toolchain/run-wsl.sh` | Alternative entry point inside WSL (chroot, docker-in-WSL, native) |
| `scripts/deploy-to-x200.ps1` | Copy artifacts to the laptop and unpack into a private prefix |
| `scripts/x200-install.sh` | Laptop-side half of the deployment (invoked by the deploy script) |
| `scripts/x200-env.sh` | Laptop: per-shell opt-in to the private build |
| `scripts/x200-probe.sh` | Laptop: read-only inventory report |

## 2. Enabling the Linux build path (one-time, needs the user)

### Diagnosis (as far as an unelevated shell can see)

| Check | Result on 2026-11-22 | How it was read |
| --- | --- | --- |
| Hypervisor running | **False** | `(Get-CimInstance Win32_ComputerSystem).HypervisorPresent` |
| Virtualization enabled in firmware | True | `Win32_Processor.VirtualizationFirmwareEnabled`, `systeminfo` |
| `VirtualMachinePlatform` feature | Enabled (InstallState 1) | `Get-CimInstance Win32_OptionalFeature` (works unelevated) |
| `Microsoft-Windows-Subsystem-Linux` feature | Enabled (InstallState 1) | same |
| `Microsoft-Hyper-V-All`, `HypervisorPlatform` | Disabled (InstallState 2) | same; not required for WSL2/Docker Desktop |
| WSL | 3.0.5.0, default distro `Ubuntu` (version 2), stopped | `wsl --status`, `wsl -l -v` |
| Docker | CLI 29.1.3 present; daemon not running (`com.docker.service` stopped) | `docker info` |
| `hypervisorlaunchtype` | **could not be read**: `bcdedit` answers "Access is denied" unelevated | `bcdedit /enum` |
| `Get-WindowsOptionalFeature -Online` | not usable: "The requested operation requires elevation" | |

Conclusion: firmware virtualization is on and both required Windows features
are enabled, yet no hypervisor is running. That combination points at the boot
configuration: `hypervisorlaunchtype` is `Off`. The setting was
confirmed as the cause on 2026-11-22: after `hypervisorlaunchtype auto` and a
reboot, `HypervisorPresent` is True and WSL2 starts.

Trade-off to be aware of: with the hypervisor on, tools that need bare-metal
access to performance counters are restricted. The switch is a single BCD value
and can be flipped back.

### Fix (elevated prompt, then reboot)

Open an **elevated** PowerShell or cmd ("Run as administrator"). The commands
below keep the double quotes around `"{current}"` / `"{default}"` on purpose:
cmd does not need them, but PowerShell (5.1 and 7) parses a bare `{current}`
as a script block and hands bcdedit `-encodedCommand ...` instead (checked on
this machine on 2026-11-22 with `cmd /c echo /enum {current}`).

1. Read the current value:

   ```
   bcdedit /enum "{current}"
   ```

   Look for a `hypervisorlaunchtype` line (`Off` / `Auto`). If there is no such
   line the value was never set; what the boot loader does then is UNVERIFIED
   here, so run step 2 in either case.

2. Turn the hypervisor back on:

   ```
   bcdedit /set hypervisorlaunchtype auto
   ```

3. This machine has two EFI system partitions, and plain `bcdedit` is known to
   fail here even when elevated with *"The boot configuration data store could
   not be opened. The system cannot find the file specified."* In that case
   name the live store explicitly:

   ```
   mountvol S: /S
   bcdedit /store S:\EFI\Microsoft\Boot\BCD /enum "{default}"
   bcdedit /store S:\EFI\Microsoft\Boot\BCD /set "{default}" hypervisorlaunchtype auto
   mountvol S: /D
   ```

   (`{default}` is the "Windows 10" entry on that store. Pick another free
   letter if `S:` is taken. Check the `/enum` output shows `device
   partition=C:` before running the `/set` line.)

4. Only if step 1 was fine but the feature state differs from the table above,
   check and enable the features (also elevated):

   ```
   Get-WindowsOptionalFeature -Online -FeatureName VirtualMachinePlatform
   Get-WindowsOptionalFeature -Online -FeatureName Microsoft-Windows-Subsystem-Linux
   Enable-WindowsOptionalFeature -Online -FeatureName VirtualMachinePlatform -NoRestart
   ```

   or `dism /online /enable-feature /featurename:VirtualMachinePlatform /all /norestart`.

5. Reboot.

6. Verify, unelevated:

   ```
   .\toolchain\run.ps1 -Action check
   wsl -d Ubuntu -- uname -r
   ```

   `run.ps1 -Action check` must report "Windows hypervisor running ... True".
   Then start Docker Desktop (or use the WSL path, section 4).

To go back to the bare-metal configuration later: the same commands with `off`
instead of `auto`, and a reboot.

## 3. Docker Desktop path (primary)

```
.\toolchain\run.ps1 -Action check          # prerequisites only; changes nothing
.\toolchain\run.ps1 -Action image          # docker build -t x200-toolchain:jammy
.\toolchain\run.ps1 -Action mesa           # -> artifacts\x200-mesa-27.0.0-devel-bb986060e010-core2.tar.zst
.\toolchain\run.ps1 -Action mesa-release   # shipped build type -> x200-mesa-...-g4vk-<hash>-release-core2.tar.zst
.\toolchain\run.ps1 -Action vulkan-tools   # -> artifacts\x200-vktools-1.4.363.0-core2.tar.zst
.\toolchain\run.ps1 -Action cts            # -> artifacts\x200-deqp-vk-1.4.7.1-core2.tar.zst
.\toolchain\run.ps1 -Action all
.\toolchain\run.ps1 -Action apps           # release applications -> artifacts\x200-apps-<date>-core2.tar.zst
.\toolchain\run.ps1 -Action apps-shim      # their first run on g4vk under a shim (docs\release-apps.md)
.\toolchain\run.ps1 -Action shell          # interactive shell in the container
.\toolchain\run.ps1 -Action mesa -March penryn -ScriptArgs '--tests','--clean'
```

If script execution is blocked: `powershell -ExecutionPolicy Bypass -File .\toolchain\run.ps1 ...`.

What the script sets up:

- image `x200-toolchain:jammy`
- named volume `x200-work` mounted at `/work`: `src/` (git checkouts), `build/`,
  `stage/`, `ccache/`. Sources are **cloned inside the volume**, never bind
  mounted from `C:\`: a Mesa tree has on the order of 10^5 small files, and
  Windows-backed mounts are slow and lose exec bits and symlinks.
- `<repo>\toolchain` mounted read-only at `/toolchain` (the scripts)
- `<repo>\artifacts` mounted at `/out` (only finished tarballs are written there)

Housekeeping: `docker volume rm x200-work` discards all sources, build trees and
the compiler cache.

### `build-mesa.sh`

Pinned source: `MESA_COMMIT=bb986060e01093a611b962b32fcc90b8d961b706` (HEAD of
`third_party/mesa`, `VERSION` = 27.0.0-devel), fetched with
`git fetch --depth 1 origin <sha>` from gitlab.freedesktop.org into
`/work/src/mesa`.

Meson command line (all option names and values validated, section 7):

```
meson setup /work/build/mesa-core2 /work/src/mesa \
  --native-file /toolchain/native-x200.ini \
  --prefix /opt/x200-mesa --libdir lib --buildtype debugoptimized --wrap-mode nodownload \
  -Dc_args="-march=core2 -mtune=core2" -Dcpp_args="-march=core2 -mtune=core2" \
  -Dgallium-drivers=crocus,llvmpipe -Dvulkan-drivers=intel_hasvk,swrast \
  -Dplatforms=x11 -Dtools=intel,drm-shim -Dintel-elk=true \
  -Dglx=dri -Degl=enabled -Dgbm=enabled -Dglvnd=enabled \
  -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dxlib-lease=disabled \
  -Dvulkan-manifest-per-architecture=false \
  -Dllvm=enabled -Dshared-llvm=enabled -Dspirv-tools=enabled \
  -Dgallium-va=disabled -Dgallium-rusticl=false -Dvalgrind=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Ddisplay-info=disabled \
  -Dzstd=enabled -Dshader-cache=enabled -Dhtml-docs=disabled -Dperfetto=false \
  -Dbuild-tests=false
```

Useful options: `--march core2|penryn|none` (the L9400 is a Penryn; `core2`
stops at SSSE3, `penryn` adds SSE4.1 code generation; Mesa's own SSE4.1 paths
are compiled with `-msse4.1` and selected at run time either way),
`--tests` (unit tests, runs the `intel` suite: elk, isl, genxml),
`--no-fetch --src DIR` (build a local tree as-is: the mode for driver work
later), `--commit REV`, `--repo URL`, `--clean`, `--configure-only`,
`--comp zst|xz|gz`.

The install goes to a `DESTDIR` staging tree; the tarball root is the prefix
content (`bin/ lib/ share/ include/` plus `X200-BUILD-INFO.txt` and
`X200-NEEDED-LIBS.txt`).

Expectation for the first run on real hardware: the Vulkan loader will list
lavapipe but **no hasvk device**. hasvk only accepts Gen7-Gen8
(`intel_get_device_info_from_fd(fd, &devinfo, 7, 8)`,
`src/intel/vulkan_hasvk/anv_device.c:1603`); GM45 is Gen4.5. That gap is the
project, not a toolchain fault. crocus (GL) does cover Gen4-Gen7.

### `build-cts.sh`

- Pin: `vulkan-cts-1.4.7.1`, the release Mesa CI builds `deqp-vk` from at the
  pinned Mesa commit (`.gitlab-ci/container/build-deqp.sh`, `DEQP_VK_VERSION`).
  `--mesa-ci-backports` applies the three upstream commits Mesa CI cherry-picks
  on top of it.
- `python3 external/fetch_sources.py` first (required by the CTS README).
- `cmake -G Ninja -DDEQP_TARGET=default -DCMAKE_BUILD_TYPE=Release
  -DSELECTED_BUILD_TARGETS=deqp-vk -DDEQP_DISABLE_VK_VIDEO_TESTS=ON`.
- Target choice: there is **no `x11_xcb` target** in VK-GL-CTS. `targets/` at
  this tag holds `android default fuchsia ios null nullws osx qnx raspi
  surfaceless vulkan_headless wayland x11_egl x11_egl_glx x11_glx`. `default`
  detects X11 and XCB itself (`targets/default/default.cmake`) and is what Mesa
  CI uses. It also enables Wayland when the headers exist, so the image
  deliberately has no Wayland development packages; the script checks
  `DEQP_SUPPORT_X11=1` / `DEQP_SUPPORT_XCB=1` in `build.ninja` and warns on
  `DEQP_SUPPORT_WAYLAND=1`.
- Package: stripped `deqp-vk`, its `vulkan/` data directory, and
  `mustpass/vk-main.txt.zst` (concatenated the way Mesa CI does it).

### `build-vulkan-tools.sh`

Vulkan-Tools `vulkan-sdk-1.4.363.0` (same SDK release as on the dev machine)
needs the Vulkan-Headers 1.4.363 CMake package (`CMakeLists.txt:59`); jammy has
1.3.204. The Vulkan-Loader package is not a Linux build dependency at this tag
(it is only looked up for `APPLE OR BUILD_TESTS`, `CMakeLists.txt:60-62`; the
tools open `libvulkan.so.1` at run time). The script builds Vulkan-Headers
`v1.4.363` and, for the optional bundle only, Vulkan-Loader `v1.4.363` (the
versions in Vulkan-Tools' `scripts/known_good.json`) into a private prefix
with Wayland WSI off, then Vulkan-Tools with XCB + Xlib WSI. The
artifact contains `bin/vkcube`, `bin/vkcubepp`, `bin/vulkaninfo` and a copy of
the 1.4.363 loader under `lib/vulkan-loader/`, used only when `x200-env.sh` is
sourced with `X200_BUNDLED_LOADER=1`.

## 4. WSL path (no Docker Desktop)

WSL2 needs the same hypervisor fix (section 2). From inside the WSL distro:

```
sudo apt-get install -y debootstrap
bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot setup
bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot mesa --march core2
bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot all
bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot shell
```

- `chroot`: `debootstrap --variant=minbase jammy` into
  `~/x200-build/jammy-root`, provisioned by the same `setup-jammy.sh` the
  Dockerfile uses; `/proc`, `/sys`, `/dev` and the work/out directories are bind
  mounted for the duration of a command and unmounted on exit
  (`run-wsl.sh chroot umount` if a run was killed). Needs `sudo` inside WSL.
- `docker`: for a docker engine installed inside the WSL distro (`docker.io`);
  same image and volume as section 3.
- `native`: only when the WSL distro itself is Ubuntu 22.04; refused otherwise.

Work data lives in `~/x200-build` on the WSL ext4 filesystem (override with
`X200_WSL_HOME`; paths under `/mnt/<drive>` are rejected). Finished tarballs are
copied to `<repo>/artifacts`.

## 5. What is in the build environment, and why

Derived from `third_party/mesa` at the pinned commit; package names and
versions from the jammy / jammy-updates `Packages` indices (main + universe,
amd64) fetched on 2026-11-22.

| Requirement | Evidence | jammy has | Resolution |
| --- | --- | --- | --- |
| meson >= 1.7.0 | `meson.build:9` | 0.61.2 | `pip install meson==1.9.2` (Mesa CI's pin, `.gitlab-ci/container/install-meson.sh`) |
| Python >= 3.10 with mako >= 0.8, yaml, packaging | `meson.build:1160-1243` | 3.10, mako 1.1.3 | apt: `python3-mako python3-yaml python3-packaging` |
| libdrm >= 2.4.109 (no `libdrm_intel` needed: only gallium i915 asks for it) | `meson.build:779-812` | 2.4.113 (updates) | apt `libdrm-dev`; no wrap fallback needed |
| CLC is forced on by crocus and hasvk | `meson.build:1028-1046` (`with_driver_using_cl`) | | cannot be avoided short of a prebuilt `mesa_clc` |
| LLVM >= 15 once CLC is on | `meson.build:2031-2037` | 14 (release), **15.0.7** (updates, main) | apt `llvm-15-dev clang-15 libclang-15-dev libclang-cpp15-dev`; apt.llvm.org not needed |
| LLVMSPIRVLib `>= 15.0.0.0`, same major.minor as LLVM | `meson.build:2101-2117` | `libllvmspirvlib-15-dev` 15.0.0 (updates, universe); its `.pc` says `Version: 15.0.0.0` | apt; this is why LLVM 15 and not a newer LLVM from apt.llvm.org (no matching translator package) |
| SPIRV-Tools >= 2024.1 | `meson.build:2122-2129` | 2022.1 | built from source, tag `vulkan-sdk-1.4.363.0` (= v2026.4), static + PIC into `/usr/local` |
| glslangValidator >= 12.2 (BVH shaders: lavapipe) | `meson.build:738-765` | 11.8.0 | built from source, tag `vulkan-sdk-1.4.363.0` (= 16.6.0), `ENABLE_OPT=OFF` |
| flex, bison | `meson.build:2222-2267` | yes | apt |
| X11: xcb, xcb-randr, xcb-glx >= 1.8.1, xcb-shm, xcb-dri3 >= 1.13, xcb-present >= 1.13, xcb-sync, xcb-xfixes, xcb-keysyms, x11-xcb, xshmfence >= 1.1, xxf86vm, glproto >= 1.4.14, x11 >= 1.6, xext | `meson.build:2337-2411` | xcb 1.14 | apt `libxcb-*-dev libx11-dev libxext-dev libx11-xcb-dev libxshmfence-dev libxxf86vm-dev x11proto-dev` |
| libglvnd >= 1.3.2 | `meson.build:694` | 1.4.0 | apt `libglvnd-dev` |
| wayland-protocols >= 1.50 | `meson.build:2287` | 1.25 | not installed; `-Dplatforms=x11` |
| Rust >= 1.85, bindgen >= 0.71.1 | `meson.build:937-970` | | not needed: `with_any_rust` is only rusticl, nvk, panfrost-rust, etnaviv tools, virtgpu_kumquat |
| zlib, zstd, expat, libelf, libudev | `meson.build:1897-1990`, `2181` | yes | apt |
| Intel tools need `program_invocation_name`, expat | `meson.build:1790-1797`, `1947` | glibc | fine on Linux; `intel-ui` (GTK/epoxy) not selected |
| cmake >= 3.22.1 (SPIRV-Tools, glslang, Vulkan-Tools, Vulkan-Loader), >= 3.20 (CTS) | their `CMakeLists.txt` at the pinned tags | 3.22.1 | apt |

Not derivable from the sources alone, therefore **UNTESTED**: whether Mesa main
actually compiles against LLVM 15.0.7 / SPIRV-LLVM-Translator 15.0.0 in
practice (the declared minimum says yes), and whether GCC 11.4 compiles all of
Mesa main and CTS 1.4.7.1 without issues.

### Target-side (laptop) run-time dependencies

The Mesa artifact links against shared LLVM, so the laptop needs
`libLLVM-15.so.1` (package `libllvm15`, in jammy-updates; normally present
because jammy's own Mesa 23.2 uses it). `x200-install.sh` compares
`X200-NEEDED-LIBS.txt` with the laptop's `ldconfig` cache and prints anything
missing. If that dependency becomes a problem, `X200_SHARED_LLVM=disabled`
makes `build-mesa.sh` link LLVM statically (UNTESTED). The exact list of needed
libraries is only known after the first real build.

## 6. Deploying and using a build on the laptop

```
.\scripts\deploy-to-x200.ps1 -Target user@<ip-or-ssh-alias>            # newest artifacts -> ~/x200-mesa
.\scripts\deploy-to-x200.ps1 -Target x200 -Artifact .\artifacts\x200-mesa-...tar.zst
.\scripts\deploy-to-x200.ps1 -Target x200 -Release -Keep 10                # newest release-type build
.\scripts\deploy-to-x200.ps1 -Target x200 -System                      # /opt/x200-mesa, sudo prompt once
.\scripts\deploy-to-x200.ps1 -Target x200 -ProbeOnly                   # inventory only
.\scripts\deploy-to-x200.ps1 -Target x200 -DryRun                      # print the ssh/scp commands
```

`-Target` is mandatory: the script has no default host, so pass
`user@address` or add a `Host` entry to `~/.ssh/config` and pass its alias.

Without `-Artifact` the newest debugoptimized Mesa artifact is deployed,
with `-Release` the newest release one; `-EXPERIMENT-` artifacts only go
with `-Artifact`. `--keep` (`-Keep`) counts builds per kind on the laptop:
raise it when an earlier build must stay installed for A/B. After
`source x200-env.sh` the build id is in `X200_BUILD_ID` (for example
`27.0.0-devel-bb986060e010-g4vk-<hash>-release-core2`) and the build type
in `X200_BUILDTYPE`; `x200_status` prints both.

Layout on the laptop (default prefix `~/x200-mesa`, no root involved):

```
~/x200-mesa/mesa/<artifact-name>/      one directory per deployed build (newest 3 kept)
~/x200-mesa/mesa/current -> <artifact-name>
~/x200-mesa/vktools/current, ~/x200-mesa/cts/current
~/x200-mesa/{lib,share,bin,include} -> mesa/current/...
~/x200-mesa/x200-env.sh, x200-probe.sh
```

Nothing is written outside the prefix; `x200-install.sh` refuses `/usr`, `/opt`
itself, `$HOME` itself and any non-empty directory it did not create. `-System`
uses `/opt/x200-mesa` (the configured prefix, so compiled-in paths such as the
drirc directory resolve); the directory is created once with
`sudo install -d -o <user>` over `ssh -t`, which asks for the password on the
terminal, and later deployments need no sudo. `.tar.zst` needs the `zstd`
program on the laptop (UNVERIFIED whether it is installed; the installer says
so and `--comp xz` at build time avoids it).

Using it, per shell:

```
source ~/x200-mesa/x200-env.sh          # every ICD of the build (gen4, hasvk, lavapipe), GL via the private build
X200_VK=gen4 source ~/x200-mesa/x200-env.sh   # g4vk only: what every test run uses
X200_VK=lvp source ~/x200-mesa/x200-env.sh
X200_GL=llvmpipe source ~/x200-mesa/x200-env.sh
x200_status
x200_off                                # back to system Mesa in this shell
```

Variables set (names checked against `third_party/mesa/docs/envvars.rst` and
`docs/install.rst`, "Running against a local build"):

- `VK_DRIVER_FILES` and the deprecated `VK_ICD_FILENAMES`, both: the Vulkan
  loader in jammy is 1.3.204, and `VK_DRIVER_FILES` only exists from loader
  1.3.207 on (Vulkan-Loader `docs/LoaderInterfaceArchitecture.md`).
- `LD_LIBRARY_PATH=<prefix>/mesa/current/lib`: the system libglvnd
  (`libGL.so.1`, `libEGL.so.1`) loads `libGLX_mesa.so.0` / `libEGL_mesa.so.0` by
  soname, and the ICD manifests reference `libvulkan_intel_hasvk.so` /
  `libvulkan_lvp.so` by bare name (`-Dvulkan-manifest-per-architecture=false`),
  so the tree is relocatable.
- `GBM_BACKENDS_PATH`, `MESA_SHADER_CACHE_DIR` (separate cache directory),
  optionally `MESA_LOADER_DRIVER_OVERRIDE` / `LIBGL_ALWAYS_SOFTWARE`.
- `LIBGL_DRIVERS_PATH` is **not** set: it no longer exists (removed in Mesa
  24.2, `docs/relnotes/24.2.0.rst`).

Limits: the X server itself keeps using the distro Mesa (glamor in the
modesetting DDX); only clients started from the opted-in shell use the private
build. Snap applications (Firefox) bring their own Mesa and ignore all of this.

Inventory: `bash ~/x200-mesa/x200-probe.sh` (or `-ProbeOnly` / `-Probe` from the
dev machine, which stores the report under `reference\x200-probe\`). The script
is read-only; debugfs and `dmesg` sections need root and are reported as "not
readable" unless the user runs it with `sudo -E` personally. Run it from a
terminal inside the X session for complete `glxinfo` / `xdpyinfo` output.

## 7. What works today, and what is untested

### VERIFIED-RUN (2026-11-22, on the Windows dev machine)

- `python -m pip install --user meson mako pyyaml packaging`: meson 1.12.1,
  Mako 1.4.3, PyYAML 6.0.3, packaging 26.3; `meson --version` -> 1.12.1
  (`%APPDATA%\Python\Python312\Scripts` is on PATH).
- Mesa Python generators run natively:
  `python third_party\mesa\src\intel\genxml\gen_pack_header.py third_party\mesa\src\intel\genxml\gen45.xml --engines=render,blitter,compute --pack`
  produced a 2772-line header with 45 `GFX45_*` structs (output kept outside the repo).
- `meson introspect --buildoptions third_party\mesa\meson.build` works; every
  `-D` option and value in `build-mesa.sh` was checked against it (192 options
  in the tree, 28 distinct ones used, 0 mismatches).
- Vulkan SDK 1.4.363.0 tools: `glslangValidator -V --target-env vulkan1.1`
  (glslang 16.6.0) on a trivial vertex shader, `spirv-val --target-env
  vulkan1.1`, `spirv-dis`, `spirv-as` (SPIRV-Tools v2026.4) all exit 0; output
  is SPIR-V 1.3 as expected for Vulkan 1.1.
- `docker info`: CLI works, daemon not running. Docker Desktop was not started
  (it cannot work without the hypervisor).
- `toolchain\run.ps1 -Action check` and `-Action mesa` in PowerShell 7.7 and
  Windows PowerShell 5.1: prerequisite table printed, refusal with the fix
  instructions, exit codes 1 / 2.
- `scripts\deploy-to-x200.ps1 -DryRun` in both PowerShell editions (command
  construction, artifact selection, argument validation).
- `x200-install.sh` + `x200-env.sh` with fake artifacts under Git Bash:
  refusal of `/usr/...`, unpack, `current` link, activation, re-activation with
  other knobs, `x200_off` restoring `PATH` / `LD_LIBRARY_PATH` exactly.
- `x200-probe.sh` under Git Bash (control flow only; almost every probed tool
  is absent there).
- `common.sh`: `load_versions`, `require_jammy` refusal, `fetch_pinned` (real
  shallow fetch of Vulkan-Headers `v1.4.363`, twice), `make_tarball`.
- Fetch-by-SHA of the pinned Mesa commit from gitlab.freedesktop.org
  (`git fetch --depth 1 --filter=tree:0 origin bb986060...`).
- All pinned tags exist (`git ls-remote`): `vulkan-cts-1.4.7.1`,
  `vulkan-sdk-1.4.363.0` in Vulkan-Tools / SPIRV-Tools / SPIRV-Headers / glslang,
  `v1.4.363` in Vulkan-Headers / Vulkan-Loader.

### VERIFIED-STATIC

- `bash -n` on all nine `.sh` files (Git Bash, LF line endings confirmed
  byte-wise); PowerShell parser (`Parser::ParseFile`, 0 errors) on both `.ps1`
  in PowerShell 7.7 and 5.1.
- Every apt package in `setup-jammy.sh` exists in jammy / jammy-updates (main,
  universe; amd64 `Packages.gz` downloaded and searched).
- `LLVMSPIRVLib.pc` `Version: 15.0.0.0`, `/usr/bin/llvm-config-15`, and
  `opencl-c.h` under `/usr/lib/llvm-15/lib/clang/15.0.7/include` confirmed by
  unpacking the actual jammy `.deb` files.
- CTS target, CMake minimum versions, Vulkan-Tools / Vulkan-Loader option
  names, glslang's `glslangValidator` install symlink: read from the upstream
  files at the pinned tags.

### UNTESTED (needs Docker or WSL, i.e. the hypervisor)

- `docker build` of the image; `setup-jammy.sh` as a whole (apt install, pip,
  SPIRV-Tools and glslang source builds).
- `build-mesa.sh`, `build-cts.sh`, `build-vulkan-tools.sh` beyond argument
  parsing: no configure, compile, install or packaging has run. Expect at
  least one round of fixes on first use.
- `run.ps1` beyond the prerequisite check (image build, volume, `docker run`
  with the bind mounts); `run-wsl.sh` entirely.
- `elf_report` on a real Mesa / CTS install tree. The function itself was run
  during the review pass with MSYS2 `readelf` / `objdump` on a tree holding a
  jammy `libzstd.so.1.4.8` and a non-ELF executable script: DT_NEEDED list,
  highest `GLIBC_` version (2.14) and the limit guard work. That run exposed an
  abort on non-ELF executables (Mesa installs scripts such as `intel_dump_gpu`
  into `bin/`), which would have killed `build-mesa.sh` after the compile and
  before the tarball; fixed in `common.sh`.
- `deploy-to-x200.ps1` against a real host; `x200-install.sh --system` (sudo);
  everything on the laptop itself (it was powered off).
- `ubuntu:22.04` is not pinned by digest (the registry could not be queried
  through a running daemon); pin it after the first successful build.

### Native Windows build attempts (bounded: three configure attempts, then stopped)

Goal: get at least the elk compiler unit tests configured with MSYS2 (ucrt64
GCC 13.1, MSYS flex/bison, native meson 1.12.1). Result: **not possible with
upstream meson logic**, for structural reasons:

1. `-Dtools=intel` with all drivers off: first failed because the MSYS2 Python
   was picked up without mako/yaml (fixed by putting Python 3.12 first on PATH).
2. Same, retried: `meson.build:1796: ERROR: Intel tools require the
   program_invocation_name variable` - a glibc-only symbol; MinGW has none.
3. `-Dgallium-drivers=crocus`: `meson.build:1049: ERROR: Feature llvm cannot be
   enabled: CLC requires LLVM` - crocus forces CLC, which needs LLVM, clang and
   SPIRV-LLVM-Translator development libraries, and after that libdrm.

`src/intel` is only entered when an Intel driver or the Intel tools are enabled
(`src/meson.build:101`, `with_any_intel`), and each of those needs Linux
(DRM, glibc). The elk unit tests therefore run in the container
(`build-mesa.sh --tests`). No MSYS2 packages were installed and nothing under
`third_party/` was modified by these attempts.

## 8. Expected build times

**Estimates, not measurements** (nothing could be built today). Assumptions:
Ryzen 9800X3D (8 cores / 16 threads), Docker Desktop on WSL2 with its default
memory limit of half the host RAM (16 GB), cold ccache.

| Step | Estimate | Notes |
| --- | --- | --- |
| Image build | 10-20 min | dominated by apt downloads (~1.5 GB of LLVM/clang) and the SPIRV-Tools build |
| Mesa, clean | 5-15 min | two gallium + two Vulkan drivers, mesa_clc, Intel tools; seconds to a few minutes incremental with ccache |
| Vulkan-Tools (+ headers, loader) | 1-3 min | |
| Vulkan CTS `deqp-vk`, clean | 45-120 min | very large; `build-cts.sh` limits jobs to RAM / 3 GiB, so about 5 parallel jobs at the default 16 GB VM size; raise the WSL memory limit (`%UserProfile%\.wslconfig`, `[wsl2] memory=28GB`) to use all cores |
| CTS disk use | 20-40 GB in the volume | source + externals + build tree |

Replace this table with measured numbers after the first successful run.

## 9. Host test actions: `simtest`, `shim-gate` and `validate`

`simtest` and `shim-gate` run in the build container against what the last `-Action mesa` left in
the shared volume, after checking that it was built from the same checkout
(the volume is shared by every worktree; a mismatch stops the action with a
message instead of testing another tree). One container at a time, as for
builds.

```
.\toolchain\run.ps1 -Action simtest                                  # g4sim routine step
.\toolchain\run.ps1 -Action simtest -ScriptArgs '--reference-only'   # corpus on lavapipe only
.\toolchain\run.ps1 -Action simtest -ScriptArgs '--deqp','glsl.operator'
.\toolchain\run.ps1 -Action shim-gate                                # gate B, smoke set
.\toolchain\run.ps1 -Action shim-gate -ScriptArgs '--full'           # gate B, milestone groups
.\toolchain\run.ps1 -Action shim-gate -ScriptArgs '--groups','api.smoke,glsl.loops','--against','/out/shim-gate/<build>/<time>'
```

Exit status of both: 0 pass, 1 fail, 2 setup error (passed through by
`run.ps1`).

Measured on 2026-11-25 (container with the 6 GiB cap, 12 jobs, replay and
cmp still stubs): `simtest` 23-26 s, of which the corpus run (825 generated
cases plus `tests/bugs`: every shader compiled by glslang, rendered on
lavapipe and drawn on g4vk under the shim) 22-25 s wall, about 0.33 s of
lavapipe per case; `shim-gate` smoke set 10 s, with counts equal to
STATUS M1/M2 (`info` 20/0/3, `api.version_check` 2/0/1, `api.device_init`
239/0/13, `memory.allocation` 202/0/0).

The build directory and stage tree in the volume are shared with every
other checkout and may be replaced by another build between two
containers. When that matters, run the build and the test in one
container:

```
.\toolchain\run.ps1 -Action shell -ScriptArgs 'bash /toolchain/build-mesa.sh && bash /toolchain/simtest.sh'
```

### `simtest` (`toolchain/simtest.sh`, design `docs/design/eu-simulator.md` 6.8)

1. `meson test --suite g4sim` when the build was configured with `--tests`,
   otherwise `g4sim selftest` over the example test files.
2. `sim/gen-corpus.py --seed 1` writes the generated corpus (operators,
   built-ins, control flow; about 800 cases) to `/work/sim/<build>/gen`.
3. `sim/run-corpus.py` over `sim/tests/bugs`, `sim/tests/shaders` (if
   present) and the generated corpus, against `driver/ci/g4sim-fails.txt`
   (no file: empty baseline). Per shader test: reference render on
   lavapipe, probes, draw on g4vk under the no-op shim with
   `G4VK_DEBUG=capture`, `g4sim replay`, `g4sim cmp`. A step whose program
   is still a stub ("not implemented (P<n>)") or a missing capture while the
   driver has no capture hook is reported as `Unimplemented` with checker
   `STUB`; STUB results are counted in the summary and do not fail the run
   unless `--stub-fails` is given.
4. With `--deqp GROUPS`: `deqp-vk` under the shim with `G4VK_DEBUG=capture`,
   then `g4sim lint` over the captures.

Results: `artifacts\sim\g4vk-<hash>\` (`summary.txt`,
`corpus-results.csv`, `corpus-failures.csv`); work directories of
non-passing tests in `/work/sim/g4vk-<hash>/corpus/work/`.
`g4sim_vkrun` can also be run alone, e.g. against lavapipe:

```
B=/work/build/mesa-core2
$B/src/intel/vulkan_gen4/sim/g4sim_vkrun --icd $B/src/gallium/targets/lavapipe/libvulkan_lvp.so \
    --out /tmp/ref /driver/src/intel/vulkan_gen4/sim/tests/bugs/math-scalar-pow.g4t
$B/src/intel/vulkan_gen4/sim/g4sim_vkrun --icd $B/src/intel/vulkan_gen4/libvulkan_intel_gen4.so \
    --shim $B/src/intel/tools/libintel_noop_drm_shim.so --capture-dir /tmp/cap \
    /driver/src/intel/vulkan_gen4/sim/tests/bugs/math-scalar-pow.g4t
```

The environment it sets is listed at the top of `sim/g4sim_vkrun.c`
(`MESA_SHADER_CACHE_DISABLE=true`; with `--capture-dir`
`G4VK_DEBUG=...,capture`, `G4VK_CAPTURE_DIR`, `G4VK_CAPTURE_FILTER=app`,
`G4VK_CAPTURE_MAX=1`, `G4VK_CAPTURE_NOTE=<test name>`; with `--shim`
`LD_PRELOAD=<shim>` and `INTEL_STUB_GPU_PLATFORM=g4x`, applied by
re-executing itself once).

### `shim-gate` (`toolchain/shim-gate.sh`, "gate B")

The scripted form of the pre-check that `driver/STATUS.md` records for every
milestone and that was run by hand until now, on the stage tree of the last
build (`/work/stage/mesa-<march>`):

1. `vulkaninfo --summary`, plain and `--show-formats --show-promoted-structs`
   with only the gen4 ICD under the shim (`INTEL_STUB_GPU_PLATFORM=g4x`):
   exit 0, GM45 listed.
2. The shim as `hsw`, `ilk`, `brw`: refused, no crash.
3. `deqp-runner` (`/work/tools/deqp-runner`, 0.20.3, installed in the volume
   with cargo; not part of the image) over the named groups of the vk-main
   mustpass with `--renderer-check GM45`, then a per-case comparison with
   the newest earlier PASS run (or `--against DIR`, `--against none`). FAIL
   on any Pass -> non-Pass (Flake reported, not counted) and on any Crash,
   Timeout or Missing that the reference does not have, apart from the
   recorded shim classes listed in the script (occlusion-query WAIT cases,
   the device-lost image case after them, the CTS's NULL
   `vkCreateRenderPass2` call).

Default groups: `info`, `api.version_check`, `api.device_init`, `api.smoke`,
`api.object_management.single`, `memory.allocation`,
`draw.renderpass.simple_draw`, `glsl.builtin.function.common`. `--full`: the
M6 groups. Results: `artifacts\shim-gate\g4vk-<hash>\<UTC time>\`
(`summary.txt`, `VERDICT`, vulkaninfo logs, per group `results.csv`); the raw
deqp-runner output of the last run stays in `/work/shim-gate/last/`.

The gate still uses the no-op shim. The modelling shim
(`libg4vk_val_drm_shim.so`, with `G4VAL_MOVE=evict:7`) gave the same status
for all 620 cases of the smoke set (2026-11-25); the `--full` groups have not
been compared, so the switch waits for that comparison.

### Command-stream validation: `validate` (`toolchain/validate.sh`)

The host form of the g4val validator (design `docs/design/batch-validator.md`).
It builds the tree with `--tests` into `/work/build/mesa-<march>-g4val` (skip
with `--no-build`), then runs every workload of a case list under the
modelling drm-shim `libg4vk_val_drm_shim.so`, which models the i915 contract of
a GM45 (GTT placement, relocations, `NO_RELOC`) and keeps every execbuf as a
`.g4x` capture. Each workload runs in three modes:

| Mode | Environment | Checks |
|---|---|---|
| A | caches on, `G4VAL_MOVE=none` | rules over every capture; record |
| B | `G4VK_DEBUG=nostatecache,noprogcache,forcereloc,nobindcache`, `G4VAL_MOVE=none` | rules over every capture; record, compared with A (`g4vk-batchcheck diff`) |
| E | caches on, `G4VAL_MOVE=evict:7` (objects move between execbufs) | rules over every capture |

A workload whose A and B records differ runs in mode A once more: if A and A2
differ as well, the workload is not deterministic and is reported as
`UNSTABLE` (not counted) instead of `DIFF`.

```
.\toolchain\run.ps1 -Action validate -Memory 4g                          # quick tier, builds first
.\toolchain\run.ps1 -Action validate -Memory 4g -ScriptArgs '--tier','full'
.\toolchain\run.ps1 -Action validate -Memory 4g -ScriptArgs '--no-build','--only','g4bench'
```

- Case lists: `driver/ci/validate/quick.txt` and `full.txt`, format in
  `toolchain/validate/make_config.py` (`deqp NAME REGEX [EVERY]` over the
  vk-main mustpass, in chunks of `--chunk` cases per process; `g4bench NAME
  [VAR=VALUE...] ARGS`, with `G4B_WARMUP=0`).
- Runner: `toolchain/validate/run_caselist.py` runs `deqp-vk` itself (no
  deqp-runner) with `--deqp-caselist-file`. The shim prints `g4val-shim:
  capture <file>` on stdout after each capture (`G4VAL_CAPTURE_LOG=1`),
  between deqp-vk's `Test case '...'..` lines, so every execbuf and every
  finding is attributed to the case that submitted it. The captures of one
  process are checked once, in submission order (`check --every`), so that
  state carried between execbufs (O-12) is seen. A process that crashes or
  prints nothing for `--timeout` seconds is restarted after the running case.
- Baselines: `driver/ci/g4val-waivers.txt` (rule, selector, reason; the
  `case:` selector applies to the attributed case) and
  `driver/ci/g4val-shim-crashes.txt` (crashes and timeouts known under a
  shim). Waived findings are listed with their reason in `summary.txt`.
- Results: `artifacts\validate\g4vk-<hash>\<UTC time>\`: `summary.txt`,
  `VERDICT`, `findings.jsonl` (one line per finding occurrence with its case,
  mode and capture), `diff.jsonl`, `crashes.jsonl`, `workloads.jsonl`,
  `findings\` (the captures of the first 40 unwaived findings, for
  `g4vk-batchcheck check` or `print`), `diff\` (diff reports).
- Exit status: 0 clean; otherwise the sum of 1 (findings above WARN outside
  the waivers), 2 (A/B differential DIFF), 4 (crash or timeout outside the
  baseline); 8 alone for a setup error (build, missing deqp-vk, a g4bench
  workload that captured no draw, a checker error).

The test verdicts of the cases are not judged: the shim executes nothing, so
most cases that check GPU output fail. `shim-gate` covers API behaviour.

A/B differences that are only in the contents of the same objects (same
object, offset and layout, other bytes) are reported as `DATA` and not
counted: the command streams agree, and the bytes are ones the shim never
wrote (a recycled buffer object holds what an earlier case left in it; on
hardware the GPU overwrites them). A2, the second mode-A run of a workload
with a DIFF, tells a workload that is not deterministic (`UNSTABLE`, not
counted) from a cache bug.

Timing (2026-11-25, 4 GiB cap, 2 jobs): a calibration sample of 1162 cases
from nine areas ran in 11 s for all three modes (about 100 cases/s per job
and mode; most cases of a sampled group are NotSupported on the GM45 and
cost a few milliseconds, compile-heavy `glsl` about 35 cases/s). The quick
tier was sized from that: 32254 dEQP-VK cases from 26 areas (each line of
`quick.txt` names its area and sampling) plus 47 g4bench runs (every
`draws` variant, every toggle class), 279 workloads, 33452 execbufs
and 100704 draws per mode, in 485 s for the workloads plus the build
(incremental: 24 s). `full.txt` samples the same areas 2 to 10 times
more densely and adds `spirv_assembly` graphics, all of `synchronization`,
`binding_model`, `image`, `memory`, `query_pool` and `graphicsfuzz`.

Acceptance (2026-11-25): faults 1, 20, 21 and 27 (cache faults) give exit 2
(fault 1 also 1: O-04 in modes A and E), fault 29 exit 1 (S-11), fault 30
exit 4; the clean tree on the g4bench workloads and on the `clear` and
`depth` areas exit 0; the whole quick tier exit 1 on the current driver,
for the open findings listed in its `summary.txt`.

### `build-mesa.sh` options for the simulator

- The driver hash in the artifact name leaves out `sim/` except
  `sim/g4sim_capture_format.h` (compiled into the driver): a simulator-only
  change does not rename the driver build.
- `--skip-patches`: experiment build without `driver/patches/*.patch` (for
  fixtures from the unpatched elk). It builds into
  `/work/build/mesa-<march>-nopatches` (refuses the normal build directory),
  stages into `/work/stage/mesa-<march>-nopatches`, records
  `g4vk_patches=SKIPPED` in `X200-BUILD-INFO.txt`, and names the artifact
  `x200-mesa-<version>-<sha>-g4vk-<hash>-EXPERIMENT-nopatches-<march>.tar.zst`.
  The next normal build re-applies the patches to the shared source tree.

### Build types: debugoptimized (development) and release (shipped)

- `debugoptimized` is the default and the development build: build
  directory `/work/build/mesa-<march>`, stage tree `/work/stage/mesa-<march>`,
  artifact `x200-mesa-<version>-<sha>-g4vk-<hash>-<march>.tar.zst`.
- `release` (`run.ps1 -Action mesa-release`, the same as `-Action mesa
  -ScriptArgs '--buildtype','release'`) is the shipped build, with the
  patches and without LTO: build directory `/work/build/mesa-<march>-release`,
  stage tree `/work/stage/mesa-<march>-release`, artifact
  `x200-mesa-<version>-<sha>-g4vk-<hash>-release-<march>.tar.zst`,
  `buildtype=release` in `X200-BUILD-INFO.txt`. The two types never share a
  build directory, stage tree or artifact name.
- The host test actions take `--release` to use the release trees:
  `-Action simtest -ScriptArgs '--release'` (build directory
  `mesa-<march>-release`), `-Action shim-gate -ScriptArgs '--release'`
  (stage tree `mesa-<march>-release`), `-Action validate -ScriptArgs
  '--release',...` (builds with `--buildtype release --tests` into
  `/work/build/mesa-<march>-release-g4val`, stages into
  `mesa-<march>-release`). Their result directories carry `-release`
  after the driver hash.
- `validate` builds with `--tests` and stages and packages that build, so
  afterwards the stage tree and the artifact of its build type hold a
  `--tests` build (for both types, as before): rebuild with `-Action mesa`
  or `-Action mesa-release` before deploying.

### `build-mesa.sh` options for build-setting experiments

- `--buildtype <type>` other than `debugoptimized` and `release`, `--lto`
  (with any type) and `--skip-patches` are experiment builds: build
  directory `/work/build/mesa-<march>-<type>[-lto]`, artifact name suffix
  `-EXPERIMENT-<type>[-lto]`, never the normal build directory or artifact,
  and a "not for deployment" warning. `--lto` sets `-Db_lto=true
  -Dallow-broken-lto=true -Db_lto_threads=<jobs>` (Mesa refuses LTO without
  the second option; LTO builds are not supported upstream).
- `--driver-only`: builds only `libvulkan_intel_gen4.so` and copies it to
  `artifacts/libvulkan_intel_gen4-<version>-<sha>-g4vk-<hash>[-EXPERIMENT-...]-<march>.so`
  with the effective meson options in `<same>.options.txt`; no install, no
  tarball. On the laptop, prepending the directory of such a library to
  `LD_LIBRARY_PATH` after sourcing `x200-env.sh` selects it (the ICD
  manifest names the bare soname), without deploying it.
- `release` compiles with `-O3 -DNDEBUG` (meson `optimization=3`,
  `debug=false`, Mesa's `b_ndebug=if-release` turns assertions off),
  `debugoptimized` with `-O2 -g` and assertions on; both
  `-DMESA_DEBUG=0 -march=core2`. With `--driver-only` a release build writes
  `libvulkan_intel_gen4-<version>-<sha>-g4vk-<hash>-release-<march>.so`.

## 10. Lowering-equivalence harness: `texemu` (`toolchain/texemu.sh`)

Checks g4vk's per-variant texture lowering (`g4vk_nir_tex.c`) without the
laptop. A separate lavapipe build runs that lowering at draw time and dEQP-VK
judges the result:

- Its own source copy (`/work/src/mesa-texemu`, a clean checkout of the
  pinned commit that shares the objects of `/work/src/mesa`) and build
  directory (`/work/build/lvp-texemu`).
- The test-only patch `driver/src/intel/vulkan_gen4/sim/texemu/lavapipe-texemu.patch`
  is applied to that copy, and `g4vk_nir_tex.[ch]` and `sim/texemu/lvp_texemu.c`
  are copied into `src/gallium/frontends/lavapipe/texemu/`.
- Nothing of this reaches the normal Mesa build or the driver. The driver
  hash leaves `sim/` out.

```
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2                       # build + all sets, 3 modes
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--build-only'
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--no-build','--only','shadow,gather'
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--no-build','--sets','cube=dEQP-VK\.texture\.filtering\.cube\.linear.*','--modes','plain,emu'
```

Long runs go in chunks, one short build-lock hold each. `--slice K/N` runs
the K-th of N interleaved slices of every set, `--out DIR` adds the results
to one directory, and `--compare-only --out DIR` compares what DIR holds.
Every result's `summary.txt` names the hash of the harness sources (patch,
hook, `g4vk_nir_tex.[ch]`). The build directory carries the same hash as a
stamp. A `--no-build` run whose stamp differs from the mounted tree builds
first, and a run never reports against a stale build. The harness's source
copy and build directory are its own, so other agents' Mesa builds in the
shared volume do not affect it.

```
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--no-build','--only','shadow','--modes','emu','--slice','1/2','--out','/out/texemu/run1'
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--no-build','--compare-only','--out','/out/texemu/run1'
.\toolchain\run.ps1 -Action texemu -Memory 4g -Jobs 2 -ScriptArgs '--baseline'    # the targeted baseline entries
```

Cost: plain lavapipe takes about 0.2 s per case. The lowered modes take
2-3 s, mostly LLVM compiles of the variants (measured on the
364-case `--baseline` set: 68, 813 and 1139 s). Two jobs under the 4 GiB cap
occasionally crash or flake a case. Such a case is listed as `flaky` or
`lost`, and is rerun alone before it counts.

In the harness, the native-layout direction reads (gathers, base-level
views) go through the application's sampler, because lavapipe has no
fetch-class entry. The cases' default LOD parameters make that
equivalent.

What the hook does when `G4VK_TEXEMU` is set (`lvp_texemu.c`):

- When a VS or FS is created, it clones the deref-form NIR of every shader
  with a lookup that g4vk emulates. That is the point in `lvp_shader_lower`
  before the descriptor lowering. The emulated lookups are cube maps,
  `textureGather`, array shadow compares, `textureQueryLod`, and integer
  VS `textureLod`/`textureGrad`.
- It gives each texture/sampler pair a slot, the way the g4vk binding table
  does.
- At each draw it reads the bound descriptors and builds the
  `g4vk_tex_key` that g4vk would compute, mirroring
  `g4vk_sampler_compute_key` and `g4vk_image_view_compute_key`. It then
  runs `g4vk_nir_lower_tex_emu` on a copy, re-attaches the texture
  derefs, runs the rest of lavapipe's lowering, and caches the compiled
  variant per key.
- Cube views are created as 2D arrays of their faces, as g4vk samples them.

Modes: `plain` is unpatched behaviour, `emu` is `G4VK_TEXEMU=1`, and
`soft` is `G4VK_TEXEMU=soft`. In `soft`, every filtered cube lookup takes
the software edge path, as `G4VK_DEBUG=cubesoft` does in the driver.
`G4VK_TEXEMU_LOG=1` names what was lowered or skipped, and
`G4VK_TEXEMU_PRINT=1` prints the lowered NIR.

Default sets, as name=regex over `vk-main` (`--only` selects some):

| Set | Regex |
|---|---|
| `shadow` | `texture.shadow.*` |
| `gather` | `glsl.texture_gather.*` |
| `functions` | `glsl.texture_functions.*` cube and shadow cases |
| `filtering_cube` | `texture.filtering.cube.*` |
| `mipmap_cube` | `texture.mipmap.cube*` |
| `image_view` | `pipeline.monolithic.image_view.*` and `api.image*view*` |
| `query_lod` | `*texturequerylod*` |
| `explicit_lod` | `texture.explicit_lod.*` (NPOT REPEAT) |
| `wrap_lod` | `glsl.texture_functions.texture{lod,grad,projlod,projgrad}*` of 1D/2D/3D (array) samplers: in `soft`, every lookup takes the wrap-edge `ld` filter of `lower_npot_wrap` |
| `srgb_cube` | `texture.filtering.cube.formats.a8b8g8r8_srgb.*`: in `soft`, the cube edge `ld` filter on an sRGB view |

In `soft` the wrap-edge filter of `lower_npot_wrap` also runs for every
pixel and for power-of-two views, so the POT cases of `wrap_lod` exercise
it in 1D, 3D and array forms, which no non-power-of-two CTS case does.

Cases of features that g4vk does not claim are run by lavapipe but are
listed as `not g4vk` and not counted. The list is `NOT_G4VK` in
`texemu.sh`: `image_view_min_lod`, `sparse_*` (sparse residency),
`texture*Clamp` (shaderResourceMinLod) and `non_seamless`
(VK_EXT_non_seamless_cube_map). In this build g4vk reports every one of
them NotSupported (shim-gate).

The capture point is ahead of lavapipe's `lower_tg4_offsets`, so the
harness lowers `textureGatherOffsets` with explicit offsets. In the driver,
elk's preprocessing has already split those into four gathers with one
offset each.

Verdict PASS (exit 0) means that no case that passes on plain lavapipe
fails, crashes or times out in a lowered mode. FAIL is exit 1, and a setup
error is exit 2. Results go to `artifacts\texemu\<UTC time>\`:
`summary.txt` (status counts per set and mode, and the "lost" and "gained"
cases), `VERDICT`, and `<set>\<mode>\results.csv`.

What it shows and what it does not:

- It shows that the lowering's arithmetic agrees with the CTS reference
  wherever lavapipe does: face selection, cube LOD, the seamless edge
  path, per-texel compares, gathers, and level selection.
- The hardware stand-ins are llvmpipe's `txf`, `txs`, `query_levels` and
  explicit-LOD 2D-array lookups. So elk code generation, the Gen4
  sampler's `sample_l` and `ld` behaviour, TCM_CLAMP, the 16-level mask
  stack and GPU hangs are not covered. Those still need the X200s.

## Build name: `g4vk-<hash>`

Every artifact, stage tree and result directory of a driver build carries
`g4vk-<hash>`, and `X200-BUILD-INFO.txt` records it as
`g4vk_driver_tree_sha256`. Since 2026-11-28 (rel-fin) the hash covers
exactly what `build-mesa.sh` puts into the Mesa tree
(`driver_tree_hash` in `toolchain/common.sh`):

- `driver/mesa-wiring.patch` and `driver/patches/*.patch`;
- `driver/src/intel/vulkan_gen4/`, without the simulator `sim/` (built
  beside the driver, not linked into it) except
  `sim/g4sim_capture_format.h`, which the capture hook compiles in.

Not in it: `driver/STATUS.md`, `driver/ci/`, `driver/tools/` and the
editor, Python and patch leftovers `.gitignore` ignores (`__pycache__/`,
`*.pyc`, `*.orig`, `*.rej`, `*~`, `*.swp`, `*.log`). A change to
documentation, baselines, tools or simulator tests therefore keeps the
name of a byte-identical library.

Each file is hashed with its CR bytes removed and the listing
(`<sha256>  <path>`, C locale order) is written by the function itself,
so the name is the same on a CRLF or LF checkout, inside the container,
in Git Bash on Windows and on a `git archive` of the driver directory:

```
bash toolchain/driver-hash.sh [driver dir]     # prints g4vk-<hash>
```

Untracked files that are not ignored are copied by the overlay and are
part of the build, so they are part of the hash too; `run.ps1` warns
about them before `-Action mesa` and `mesa-release` (the container has no
`.git` to tell tracked from untracked).

Why the old name could not be reproduced. Until rel-fin the hash was
`find driver -type f ... | xargs sha256sum | sha256sum` over the whole
`driver/` directory (STATUS.md and `sim/` aside). Two things made it
unstable:

- It covered `driver/tools/` and `driver/ci/`: the hw-final commit that
  added `driver/tools/cts/` and `driver/tools/gldraws/` renamed the build
  (9b82019f6a01 to cdb0dcdc81b2 with the old formula), and the licence
  headers of three g4bench shaders renamed it again (21bc596e16f7),
  without changing a byte of the library.
- The inner `sha256sum` writes the file name into the listing that is
  hashed, and Git for Windows' MSYS `sha256sum` writes `<sum> *<name>`
  where GNU coreutils writes `<sum>  <name>`. The same files give
  different hashes on the Windows host and in the container. This, not
  line endings or untracked files, is why a `git archive` of 335540e
  hashed on the host gave 8b936fb6e1b0 instead of 9b82019f6a01; the same
  archive hashed in the container gives 9b82019f6a01. (The checkout has
  no CRLF under `driver/`: `.gitattributes` pins LF there.)

Old and new name of the same tree:

| Tree | Old formula | New formula | Release library |
|---|---|---|---|
| 335540e (hw-final release build, `current` on the X200s) | g4vk-9b82019f6a01 | g4vk-451024ca9ee2 | sha256 b81aaf87da7e7d59... |
| a2cf588 | g4vk-cdb0dcdc81b2 (111823f2e9a0 in Git Bash) | g4vk-451024ca9ee2 | not rebuilt |
| the rel-fin commits (no build input changed) | g4vk-21bc596e16f7 | g4vk-451024ca9ee2 | rebuilt with `-Action mesa-release -Slot gap-misc`: byte-identical, b81aaf87da7e7d59...; of the 56 files of the tarball only `X200-BUILD-INFO.txt` differs (hash and `built_at`) |

## Slots: several containers at once

The trees in the work volume that every build writes (the Mesa source tree
with the driver overlay, `stage/mesa-<march>`, `build/mesa-<march>`,
`build/mesa-<march>-g4val` and their release counterparts
`stage/mesa-<march>-release`, `build/mesa-<march>-release`,
`build/mesa-<march>-release-g4val`) exist once, so by default only one
container may run. A slot is a private copy of those seven trees, mounted
over the usual paths (the three release trees start empty; `run.ps1`
creates them in a slot that `slot-init.sh` made before they existed):

```powershell
# once, while no toolchain container runs
docker run --rm -v x200-work:/work -v <repo>\toolchain:/toolchain:ro x200-toolchain:jammy bash /toolchain/slot-init.sh <slot>...
# then
.\toolchain\run.ps1 -Action mesa -Slot <slot> -Memory 4g
.\toolchain\run.ps1 -Action mesa-release -Slot <slot> -Memory 4g
```

Containers of different slots can run at the same time; one slot never runs
two. Private in a slot: the source tree and the seven trees above. Not
private: every other build directory or stage tree in the volume, among
them `--build DIR`, the experiment trees (`mesa-<march>-<type>`, `-lto`,
`-nopatches`), the texemu trees, `stage/cts-<march>` and
`stage/vktools-<march>` (read only by the test actions), and the ccache;
give an own `--build` directory a name of its own (for example with the
slot in it). Before starting a container, check that fewer than six
toolchain containers are running, that the build VM has 5 GiB available (`docker run --rm x200-toolchain:jammy free -g`, column "available") and that the host has 2 GiB free
(each container is capped at 4 GiB and the WSL VM is limited to half of the
host's memory). The lock directory `artifacts/build.lock` is only needed for
runs without a slot.
