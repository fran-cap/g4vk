# Installing g4vk from a tarball built from source

For a ThinkPad X200-family machine with the Intel GM45 (PCI 8086:2a42)
running Ubuntu or Lubuntu 22.04. This page documents what the existing
scripts do (`scripts/x200-install.sh`, `scripts/x200-env.sh`,
`scripts/deploy-to-x200.ps1`); it introduces no other mechanism. What a
packaged release would still need is listed under "Open" at the end.

The installation is private: one directory, no root, no change to the
distribution's Mesa, the kernel or Xorg. A process uses the driver only
when its environment says so.

This page was followed as written on the X200s on 2026-11-28 (hw-final,
release build g4vk-9b82019f6a01, `--prefix` form, then removed again):
install, `vulkaninfo --summary` and `vkcube` as described under
"Verify".

## Requirements

- Intel GM45 / GMA 4500MHD (Gen4.5, "G4X"). Every other device is refused
  with `VK_ERROR_INCOMPATIBLE_DRIVER`. The only machine tested is a
  ThinkPad X200s.
- Ubuntu 22.04 userland (glibc 2.35). The binaries are built on 22.04 for
  `-march=core2`; an older glibc cannot load them. Kernel 6.8 is the one
  tested.
- An X11 session with DRI3 (Xorg with the modesetting driver as installed
  by Lubuntu 22.04). Wayland surfaces are not offered.
- Read and write access to `/dev/dri/renderD128`, as for any GPU client.
  On Lubuntu 22.04 the user logged in at the local seat gets it through an
  ACL set by logind (`ls -l /dev/dri` shows a `+`), with no group
  membership: the tested user is in neither `render` nor `video`. Other
  users (a second account, a service) need membership of `render`.
- Packages: `libllvm15` (normally present, the distribution's Mesa uses
  it) and `zstd` for `.tar.zst` tarballs. For checking the result:
  `vulkan-tools` (`vulkaninfo`, `vkcube`), or the `x200-vktools` tarball.

## What a tarball contains

`toolchain/build-mesa.sh` produces
`x200-mesa-<mesa version>-<mesa commit>-g4vk-<driver hash>-release-core2.tar.zst`
(`run.ps1 -Action mesa-release`; the development build has no `-release`).
Its root is a complete Mesa install tree, not the Vulkan driver alone:

| Path in the tarball | Content |
|---|---|
| `lib/libvulkan_intel_gen4.so` | g4vk |
| `share/vulkan/icd.d/intel_gen4_icd.json` | its ICD manifest. `library_path` is the bare file name (the build uses `-Dvulkan-manifest-per-architecture=false`), so the tree can be unpacked anywhere and the loader finds the library through `LD_LIBRARY_PATH` |
| `lib/libvulkan_intel_hasvk.so`, `lib/libvulkan_lvp.so` and their manifests | Mesa's hasvk (not usable on a GM45) and lavapipe (CPU reference) from the same build |
| `lib/libgallium-*.so`, `lib/libGLX_mesa.so.0`, `lib/libEGL_mesa.so.0`, `lib/gbm/` | the OpenGL side of the same Mesa build (crocus, llvmpipe) |
| `bin/`, drm-shim libraries under `lib/` | Mesa's Intel tools (`aubinator_error_decode` and others) and the no-op DRM shim used for host tests |
| `X200-BUILD-INFO.txt` | Mesa commit, hash of the driver tree and of the wiring patch, the patches applied, build type, compiler, the meson options |
| `X200-NEEDED-LIBS.txt` | the system libraries the binaries need; checked by the installer |

Optional companions, same naming scheme: `x200-vktools-*.tar.zst`
(`vkcube`, `vulkaninfo` and a newer Vulkan loader under
`lib/vulkan-loader/`) and `x200-deqp-vk-*.tar.zst` (the Vulkan CTS).

The two scripts are not inside the tarball; they are
`scripts/x200-install.sh` and `scripts/x200-env.sh` of this repository
and have to be copied next to it.

## Get the files

No binaries are published (owner's decision, 2026-11-28): the driver is
built from source, and there is no download. The tarball is built on a build host
(`docs/toolchain.md`: `.\toolchain\run.ps1 -Action mesa-release`, output
in `artifacts\`); the two scripts come from `scripts/` of the same commit.
Copy all three into one directory on the laptop, for example:

```sh
mkdir -p ~/g4vk-dl
scp <build host>:<repo>/artifacts/x200-mesa-<...>-release-core2.tar.zst \
    <build host>:<repo>/scripts/x200-install.sh \
    <build host>:<repo>/scripts/x200-env.sh  ~/g4vk-dl/
```

`x200-install.sh` copies `x200-env.sh` (and `x200-probe.sh`, if present)
from its own directory into the prefix. If `x200-env.sh` is not next to
it, the installation succeeds without the environment script and the
steps below do not work.

## Install

On the laptop, in the directory with the tarball and the two scripts:

```sh
cd ~/g4vk-dl
bash x200-install.sh x200-mesa-<...>-release-core2.tar.zst                 # into ~/x200-mesa
bash x200-install.sh --prefix ~/g4vk x200-mesa-<...>-release-core2.tar.zst  # or another prefix
```

If `~/x200-mesa` already holds an installation, the first form adds the
build to it and switches its `current` to the new build (the earlier ones
stay, see `--keep` below). The tarball can be deleted afterwards. The
rest of this page writes `<prefix>` for `~/x200-mesa` or the directory
given with `--prefix`.

From a Windows build host over ssh, `scripts/deploy-to-x200.ps1 -Target
<user@address or ssh alias>` does the same: it copies the scripts and the
newest tarballs from `artifacts\` to `~/x200-incoming`, runs
`x200-install.sh` there and deletes the copied tarballs.

What `x200-install.sh` does:

- Default prefix `~/x200-mesa`; `--prefix DIR` for another directory;
  `--system` for `/opt/x200-mesa` (the directory is created once with
  `sudo` and owned by the installing user; nothing else needs root).
- It refuses `/`, `/usr`, `/lib`, `/etc`, `/opt` itself, the home
  directory itself and any non-empty directory it did not create (marker
  file `.x200-prefix`). It never calls `apt`.
- Each tarball is unpacked into its own directory and a `current` symlink
  is switched to it:

  ```
  ~/x200-mesa/mesa/<tarball name>/         one directory per build
  ~/x200-mesa/mesa/current -> <tarball name>
  ~/x200-mesa/vktools/current, cts/current (if those tarballs were given)
  ~/x200-mesa/{lib,share,bin,include} -> mesa/current/...
  ~/x200-mesa/x200-env.sh                  (x200-probe.sh only if it was next to the installer)
  ```

- The newest three builds per slot are kept (`--keep N`), older ones are
  deleted; the build `current` points to is never deleted.
- It compares `X200-NEEDED-LIBS.txt` with the `ldconfig` cache and prints
  the libraries that are missing.

Switching back to an earlier build: `ln -sfn <tarball name>
<prefix>/mesa/current` (the tarball name without `.tar.zst`).

## Select the driver for a process

The driver is used only by processes whose environment points the Vulkan
loader at its manifest.

With the environment script, for the current shell:

```sh
X200_VK=gen4 source <prefix>/x200-env.sh       # g4vk only; prints the x200_status summary
x200_status                                    # what is active
x200_off                                       # back to the previous environment
```

The script finds its prefix from its own location (`X200_PREFIX`
overrides it). `x200_status` names the build, e.g.
`build 27.0.0-devel-...-g4vk-<hash>-release-core2 (buildtype=release)`.

`x200-env.sh` sets, and `x200_off` restores:

| Variable | Value | Why |
|---|---|---|
| `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` | the manifest(s) under `mesa/current/share/vulkan/icd.d/` | the loader then uses only these manifests. Both names are set: `VK_DRIVER_FILES` exists from loader 1.3.207 on, Ubuntu 22.04 ships 1.3.204, which reads `VK_ICD_FILENAMES` |
| `LD_LIBRARY_PATH` | `mesa/current/lib` first | the manifest names the library without a path |
| `GBM_BACKENDS_PATH`, `MESA_SHADER_CACHE_DIR` | inside the prefix | the private build keeps its own shader cache (`<prefix>/cache`) |
| `PATH` | `mesa/current/bin`, plus `vktools` and `cts` if installed | tools |

`X200_VK` chooses the manifests: `gen4` (g4vk only), `lvp` (lavapipe
only), `hasvk`, or `all` (the default: every manifest of the build, so an
application may pick lavapipe; use `gen4` to be sure). `X200_GL=crocus` or
`llvmpipe` forces an OpenGL driver, `X200_BUNDLED_LOADER=1` prefers the
loader of the `x200-vktools` tarball, `X200_QUIET=1` suppresses the
summary.

Side effect to know: because `LD_LIBRARY_PATH` puts the build's library
directory first, OpenGL programs started from the same shell use the
crocus of this Mesa build instead of the distribution's.

Without the script, for one command:

```sh
P=<prefix>/mesa/current
VK_ICD_FILENAMES=$P/share/vulkan/icd.d/intel_gen4_icd.json \
VK_DRIVER_FILES=$P/share/vulkan/icd.d/intel_gen4_icd.json \
LD_LIBRARY_PATH=$P/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH} \
  vkcube
```

## Verify

In a terminal of the X session (or with `DISPLAY=:0`):

```sh
X200_VK=gen4 source <prefix>/x200-env.sh
vulkaninfo --summary
vkcube
```

`vulkaninfo --summary` must list one device, `GPU0`: `deviceName` Mobile
Intel GM45 Express Chipset (CTG), `deviceID` 0x2a42, `apiVersion` 1.1.x,
`deviceType` INTEGRATED_GPU, `driverName` "Intel open-source Mesa driver
(Gen4, unofficial)", `conformanceVersion` 0.0.0.0. If it lists `llvmpipe`
instead, the environment is not set in that shell. The driver prints a
"not conformant" warning on stderr at instance creation;
`MESA_VK_IGNORE_CONFORMANCE_WARNING=1` silences it. The `vulkaninfo` of
Ubuntu 22.04 also prints "Xlib is not thread-safe ..."; that line comes
from the tool and is harmless. The instance layers listed are the
distribution's implicit layers (`VK_LAYER_MESA_device_select` and
others); they stay as they are. `vkcube` must print `Selected GPU 0:
Mobile Intel® GM45 Express Chipset (CTG)` and show the rotating cube in a
window until it is closed.

After any use, a GPU problem would show in the kernel log and in the i915
error state:

```sh
sudo dmesg | grep -c 'GPU HANG'
sudo cat /sys/class/drm/card0/error        # "No error state collected"
```

`G4VK_PERF=1` prints the driver's counters once per second;
`driver/STATUS.md` lists the `G4VK_DEBUG` switches.

## Coexistence with the distribution's Mesa

- Nothing is written outside the prefix. The packages `libgl1-mesa-dri`,
  `mesa-vulkan-drivers` and the manifests in `/usr/share/vulkan/icd.d/`
  stay as they are.
- A process without the variables above sees only the distribution's
  drivers; on a GM45 that means lavapipe for Vulkan and crocus for OpenGL.
- The X server keeps running on the distribution's Mesa (glamor in the
  modesetting driver). Only clients started with the environment set use
  the private build.
- Snap and Flatpak applications bring their own Mesa and loader and
  ignore the variables.
- The GM45 has one global GTT shared by every client and only a whole-GPU
  reset. A hang caused by one client is visible to all of them, the X
  server included.

## Remove

```sh
x200_off                      # in every shell that sourced the script, or close it
rm -rf ~/x200-mesa            # or the --prefix directory; or: sudo rm -rf /opt/x200-mesa
rm -rf ~/x200-incoming        # if deploy-to-x200.ps1 was used
```

Nothing else was installed: no package, no file under `/usr` or `/etc`,
no service, no kernel module, no loader configuration.

## Open

- No binaries are published (decided for now): no distribution package
  (`.deb`), no PPA, no signed release artefact, no checksum file next to
  the tarball, no download location. A user builds from source on a
  build host (or gets a copy of its `artifacts\` output). The items below
  matter only if binaries are published later.
- The tarball does not contain `x200-install.sh` and `x200-env.sh`; a
  release has to ship them beside it or pack them in.
- The tarball is a whole Mesa build (crocus, llvmpipe, hasvk, lavapipe,
  Intel tools), where a release needs `libvulkan_intel_gen4.so` and its manifest. A driver-only tarball
  with a manifest that carries an absolute `library_path` would remove
  the need for `LD_LIBRARY_PATH` and its OpenGL side effect; it does not
  exist.
- No system-wide registration (a manifest in
  `/usr/local/share/vulkan/icd.d` or `/etc/vulkan/icd.d`) is provided or
  tested; with it, every Vulkan application would see the driver without
  an environment variable.
- Script and variable names (`x200-*`, `X200_*`) come from the development
  setup, and the default selection is `all`, not `gen4`.
- Only Ubuntu 22.04 on one machine is tested. Other distributions and
  releases need a rebuild (`docs/toolchain.md`): the binaries depend on
  glibc 2.35 or newer and on the shared LLVM 15 of Ubuntu 22.04.
- The shipped build type is `release` (no assertions; the refusals that
  keep the GPU from hanging are runtime checks in both types). The
  `debugoptimized` build without the `-release` suffix is the development
  build.
