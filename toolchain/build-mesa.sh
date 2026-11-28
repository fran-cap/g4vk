#!/usr/bin/env bash
# Configure, build and package Mesa for the ThinkPad X200 (GM45 / Gen4.5).
# Runs INSIDE the ubuntu:22.04 container/chroot (see run.ps1 / run-wsl.sh).
#
# Output: $X200_OUT/x200-mesa-<version>-<shortsha>-<march>.tar.zst
#         archive root == install prefix content (bin/ lib/ share/ include/)
#
# Every -D option below was checked against third_party/mesa/meson.options at
# commit bb986060e010 (27.0.0-devel).
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

usage() {
  cat <<'EOF'
usage: build-mesa.sh [options]

  --src DIR          Mesa source dir on the Linux filesystem
                     (default: $X200_WORK/src/mesa; cloned/fetched by this script)
  --repo URL         git remote to fetch from          (default: MESA_REPO from versions.env)
  --commit REV       commit/tag/branch to build        (default: MESA_COMMIT from versions.env)
  --no-fetch         build --src as it is (no git fetch/checkout); for local driver work
  --build DIR        build dir                         (default: $X200_WORK/build/mesa-<march>)
  --prefix DIR       configured prefix                 (default: /opt/x200-mesa)
  --march ARCH       add -march=ARCH -mtune=ARCH to c_args/cpp_args (default: core2)
                     use "penryn" for SSE4.1 code generation, "none" for no flag
  --buildtype TYPE   meson buildtype                   (default: debugoptimized)
                     debugoptimized: the development build (-O2 -g, assertions on);
                     release: the shipped build (-O3, NDEBUG), with its own build
                     dir <build dir>-release, stage tree mesa-<march>-release and
                     artifact ...-g4vk-<hash>-release-<march>; any other type (and
                     release with --lto or --skip-patches) is an EXPERIMENT BUILD:
                     own build dir, stage tree and artifact suffix -EXPERIMENT-<type>
  --lto              EXPERIMENT BUILD: -Db_lto=true (Mesa refuses LTO unless
                     -Dallow-broken-lto=true, which this sets; LTO link jobs =
                     --jobs); suffix -lto
  --driver-only      build only libvulkan_intel_gen4.so and copy it to
                     $X200_OUT/libvulkan_intel_gen4-<version>-<shortsha>-<march>.so
                     (no install, no tarball); for build-setting experiments
  --tests            also configure unit tests (-Dbuild-tests=true) and run the
                     Intel compiler suites (elk) after the build
  --jobs N           parallel jobs                     (default: min(nproc, RAM/2GiB))
  --comp zst|xz|gz   artifact compression              (default: zst)
  --clean            wipe the build dir first
  --configure-only   stop after meson setup
  --driver DIR       Gen4 Vulkan driver overlay to apply (default: /driver, the
                     read-only mount of <repo>/driver set up by run.ps1)
  --no-overlay       build stock Mesa, without the Gen4 driver overlay
  --skip-patches     EXPERIMENT BUILD: apply the overlay but not <driver>/patches/*.patch
                     (e.g. to produce simulator fixtures from the unpatched elk).
                     Builds into <build dir>-nopatches, stages into its own tree and
                     names the artifact ...-g4vk-<hash>-EXPERIMENT-nopatches-<march>
  -h, --help

Overlay: after the pinned commit is checked out, the three Mesa build files
touched by <driver>/mesa-wiring.patch are reset to the commit, the patch is
applied and <driver>/src/intel/vulkan_gen4 is copied into the tree. This is
repeated on every run, so builds are idempotent; the artifact name carries
"-g4vk-<hash of the driver directory>". The hash leaves out STATUS.md and
the simulator (src/intel/vulkan_gen4/sim/, not part of the driver library)
except sim/g4sim_capture_format.h, which the driver's capture hook compiles.
EOF
}

load_versions

SRC="" REPO="${MESA_REPO}" COMMIT="${MESA_COMMIT}" FETCH=1 BUILD="" PREFIX=/opt/x200-mesa
MARCH="${X200_MARCH:-core2}" BUILDTYPE=debugoptimized TESTS=0 JOBS="" COMP=zst CLEAN=0 CONFIGURE_ONLY=0
DRIVER="${X200_DRIVER_DIR:-/driver}" OVERLAY=1 SKIP_PATCHES=0 LTO=0 DRIVER_ONLY=0

while [ $# -gt 0 ]; do
  case "$1" in
    --src) SRC="$2"; shift 2 ;;
    --repo) REPO="$2"; shift 2 ;;
    --commit) COMMIT="$2"; shift 2 ;;
    --no-fetch) FETCH=0; shift ;;
    --build) BUILD="$2"; shift 2 ;;
    --prefix) PREFIX="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --buildtype) BUILDTYPE="$2"; shift 2 ;;
    --tests) TESTS=1; shift ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --comp) COMP="$2"; shift 2 ;;
    --clean) CLEAN=1; shift ;;
    --configure-only) CONFIGURE_ONLY=1; shift ;;
    --driver) DRIVER="$2"; shift 2 ;;
    --no-overlay) OVERLAY=0; shift ;;
    --skip-patches) SKIP_PATCHES=1; shift ;;
    --lto) LTO=1; shift ;;
    --driver-only) DRIVER_ONLY=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

require_jammy
init_dirs

SRC="${SRC:-$X200_SRC_ROOT/mesa}"
NORMAL_BUILD="$X200_BUILD_ROOT/mesa-$MARCH"
# Suffix of everything an experiment build writes (build dir, stage tree,
# artifact), so that it can never be taken for a normal build.
EXPERIMENT=""
if [ "$SKIP_PATCHES" = "1" ]; then
  [ "$OVERLAY" = "1" ] || die "--skip-patches needs the driver overlay (drop --no-overlay)"
  EXPERIMENT="-nopatches"
  BUILD="${BUILD:-$NORMAL_BUILD$EXPERIMENT}"
  [ "$(realpath -m "$BUILD")" != "$(realpath -m "$NORMAL_BUILD")" ] ||
    die "--skip-patches must not build into the normal build directory $NORMAL_BUILD"
  warn "EXPERIMENT BUILD without $DRIVER/patches/*.patch: not for deployment"
fi
# The two first-class build types: debugoptimized (development, the default)
# and release (shipped). Both apply the patches and build without LTO.
# release has a build directory, stage tree and artifact suffix of its own
# ("-release"), so that it never replaces the development build.
# Everything else is an experiment.
VARIANT=""
if [ "$BUILDTYPE" = "release" ] && [ "$LTO" = "0" ] && [ "$SKIP_PATCHES" = "0" ]; then
  VARIANT="-release"
elif [ "$BUILDTYPE" != "debugoptimized" ]; then
  EXPERIMENT="$EXPERIMENT-$BUILDTYPE"
fi
if [ "$LTO" = "1" ]; then EXPERIMENT="$EXPERIMENT-lto"; fi
if [ -n "$EXPERIMENT" ] && [ "$SKIP_PATCHES" = "0" ]; then
  BUILD="${BUILD:-$NORMAL_BUILD$EXPERIMENT}"
  [ "$(realpath -m "$BUILD")" != "$(realpath -m "$NORMAL_BUILD")" ] ||
    die "an experiment build must not build into the normal build directory $NORMAL_BUILD"
  warn "EXPERIMENT BUILD ($EXPERIMENT): not for deployment as current"
fi
if [ -n "$VARIANT" ]; then
  BUILD="${BUILD:-$NORMAL_BUILD$VARIANT}"
  [ "$(realpath -m "$BUILD")" != "$(realpath -m "$NORMAL_BUILD")" ] ||
    die "the release build must not build into the debugoptimized build directory $NORMAL_BUILD"
  log "release build (shipped build type): $BUILD"
fi
BUILD="${BUILD:-$NORMAL_BUILD}"
JOBS="${JOBS:-$(default_jobs 2)}"
case "$SRC" in /mnt/[a-z]/*) warn "--src is under /mnt/<drive>: Windows-backed checkouts build slowly and lose exec bits." ;; esac

# --- Gen4 driver overlay ------------------------------------------------------
# Files the wiring patch modifies; they are owned by the overlay once a marker
# exists, and are put back to the checked-out commit before every run.
OVERLAY_FILES=(meson.options meson.build src/intel/meson.build)
OVERLAY_DIR=src/intel/vulkan_gen4
OVERLAY_MARKER=.git/x200-overlay

overlay_reset() {
  [ -f "$SRC/$OVERLAY_MARKER" ] || return 0
  log "removing previous driver overlay from $SRC"
  git -C "$SRC" checkout -q -- "${OVERLAY_FILES[@]}"
  # Files changed by <driver>/patches/*.patch, listed in the marker.
  local f
  while read -r f; do
    if [ -n "$f" ]; then git -C "$SRC" checkout -q -- "$f"; fi
  done < "$SRC/$OVERLAY_MARKER"
  rm -rf "${SRC:?}/$OVERLAY_DIR"
  rm -f "$SRC/$OVERLAY_MARKER"
}

overlay_apply() {
  local f
  [ -f "$DRIVER/mesa-wiring.patch" ] || die "no $DRIVER/mesa-wiring.patch (is <repo>/driver mounted? use --no-overlay for stock Mesa)"
  [ -d "$DRIVER/$OVERLAY_DIR" ] || die "no $DRIVER/$OVERLAY_DIR"
  # Everything here is compiled or parsed on Linux: refuse CRLF.
  f="$(grep -rlI $'\r' "$DRIVER/mesa-wiring.patch" "$DRIVER/src" || true)"
  [ -z "$f" ] || die "CRLF line endings in: $f"
  log "applying driver overlay from $DRIVER"
  git -C "$SRC" apply --whitespace=nowarn "$DRIVER/mesa-wiring.patch"
  rm -rf "${SRC:?}/$OVERLAY_DIR"
  cp -r "$DRIVER/$OVERLAY_DIR" "$SRC/$OVERLAY_DIR"
  : > "$SRC/$OVERLAY_MARKER"
  # Small fixes to Mesa outside the driver (third_party stays pristine),
  # applied in name order after the wiring patch; the files they touch are
  # recorded in the marker so that overlay_reset() puts them back.
  local p
  for p in "$DRIVER"/patches/*.patch; do
    [ -f "$p" ] || continue
    if [ "$SKIP_PATCHES" = "1" ]; then
      log "skipping $(basename "$p") (--skip-patches, experiment build)"
      continue
    fi
    ! grep -qI $'\r' "$p" || die "CRLF line endings in: $p"
    log "applying $(basename "$p")"
    git -C "$SRC" apply --numstat "$p" | cut -f3 >> "$SRC/$OVERLAY_MARKER"
    git -C "$SRC" apply --whitespace=nowarn "$p"
  done
}

if [ -d "$SRC/.git" ]; then overlay_reset; fi

if [ "$FETCH" = "1" ]; then
  fetch_pinned "$SRC" "$REPO" "$COMMIT"
else
  [ -f "$SRC/meson.build" ] || die "--no-fetch given but $SRC is not a Mesa tree"
  log "building $SRC as-is (no fetch)"
fi

MESA_VERSION="$(cat "$SRC/VERSION")"
MESA_SHA="$(git -C "$SRC" rev-parse HEAD 2>/dev/null || echo unknown)"
MESA_SHORT="$(printf '%s' "$MESA_SHA" | cut -c1-12)"
if [ -n "$(git -C "$SRC" status --porcelain --untracked-files=no 2>/dev/null)" ]; then MESA_SHORT="${MESA_SHORT}-dirty"; fi

VK_DRIVERS=intel_hasvk,swrast
DRIVER_SHA="" WIRING_SHA=""
if [ "$OVERLAY" = "1" ]; then
  overlay_apply
  # Content hash of the driver directory. Excluded: STATUS.md (not built)
  # and the simulator under sim/ (built beside the driver, not linked into
  # it), except sim/g4sim_capture_format.h, which the driver's capture hook
  # compiles in (docs/design/eu-simulator.md, ruling 2 / C14).
  DRIVER_SHA="$(cd "$DRIVER" && find . -type f ! -name STATUS.md \
                  \( ! -path './src/intel/vulkan_gen4/sim/*' \
                     -o -path './src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
                  -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-12)"
  WIRING_SHA="$(sha256sum "$DRIVER/mesa-wiring.patch" | cut -c1-12)"
  MESA_SHORT="${MESA_SHORT}-g4vk-${DRIVER_SHA}"
  if [ -n "$EXPERIMENT" ]; then MESA_SHORT="${MESA_SHORT}-EXPERIMENT${EXPERIMENT}"; fi
  VK_DRIVERS="$VK_DRIVERS,intel_gen4"
fi
MESA_SHORT="${MESA_SHORT}${VARIANT}"

ARCH_FLAGS=""
if [ "$MARCH" != "none" ]; then ARCH_FLAGS="-march=$MARCH -mtune=$MARCH"; fi

# ---------------------------------------------------------------------------
# meson command line (kept as one explicit array; nothing is left to 'auto'
# where auto could silently change what gets built).
# ---------------------------------------------------------------------------
MESON_ARGS=(
  --native-file "$X200_TOOLCHAIN_DIR/native-x200.ini"
  --prefix "$PREFIX"
  --libdir lib                      # not lib/x86_64-linux-gnu: one fixed path for x200-env.sh
  --buildtype "$BUILDTYPE"
  --wrap-mode nodownload            # all deps come from the image; no surprise subproject downloads
  -Dc_args="$ARCH_FLAGS"
  -Dcpp_args="$ARCH_FLAGS"

  # Drivers. crocus = Gen4-Gen7 GL (covers GM45); llvmpipe = CPU reference.
  # intel_hasvk = the Gen7/Gen8 Vulkan driver the project studies/extends;
  # swrast = lavapipe, the CPU Vulkan reference.
  # zink = GL on top of a Vulkan driver (MESA_LOADER_DRIVER_OVERRIDE=zink),
  # an application test of intel_gen4.
  -Dgallium-drivers=crocus,llvmpipe,zink
  -Dvulkan-drivers="$VK_DRIVERS"
  -Dplatforms=x11
  -Dtools=intel,drm-shim            # aubinator, aubinator_error_decode, intel_dump_gpu, elk asm tools, intel_noop_drm_shim
  -Dintel-elk=true                  # required by crocus and hasvk (src/intel/meson.build)

  # Window-system glue
  -Dglx=dri
  -Degl=enabled
  -Dgbm=enabled
  -Dglvnd=enabled                   # system libGL/libEGL (libglvnd) dispatch to our libGLX_mesa/libEGL_mesa via LD_LIBRARY_PATH
  -Dopengl=true
  -Dgles1=disabled
  -Dgles2=enabled
  -Dxlib-lease=disabled

  # Relocatable ICD manifests: library_path becomes the bare soname, resolved
  # through LD_LIBRARY_PATH, so the tree works from ~/x200-mesa or /opt alike
  # (src/vulkan/util/vk_icd_gen.py).
  -Dvulkan-manifest-per-architecture=false

  # LLVM 15 from jammy-updates: llvmpipe/lavapipe JIT + mesa_clc
  -Dllvm=enabled
  -Dshared-llvm="${X200_SHARED_LLVM:-enabled}"
  -Dspirv-tools=enabled

  # Things that would only add target-side dependencies
  -Dgallium-va=disabled
  -Dgallium-rusticl=false
  -Dvalgrind=disabled
  -Dlibunwind=disabled
  -Dlmsensors=disabled
  -Ddisplay-info=disabled
  -Dzstd=enabled
  -Dshader-cache=enabled
  -Dhtml-docs=disabled
  -Dperfetto=false
)
if [ "$TESTS" = "1" ]; then MESON_ARGS+=(-Dbuild-tests=true); else MESON_ARGS+=(-Dbuild-tests=false); fi
if [ "$LTO" = "1" ]; then
  MESON_ARGS+=(-Db_lto=true -Dallow-broken-lto=true -Db_lto_threads="$JOBS")
else
  MESON_ARGS+=(-Db_lto=false)
fi

# Removes a tree's contents. In a slot (run.ps1 -Slot) the stage tree and the
# shared build trees are mount points, which rm -rf cannot remove.
remove_tree() {
  if [ -d "$1" ]; then find "$1" -mindepth 1 -delete; rmdir "$1" 2>/dev/null || true; fi
}
if [ "$CLEAN" = "1" ]; then log "removing $BUILD"; remove_tree "$BUILD"; fi
# meson --reconfigure validates -D values against the option choices cached
# in the build dir, so a build dir configured without the overlay cannot take
# -Dvulkan-drivers=...,intel_gen4 (and vice versa): start it fresh instead.
if [ -f "$BUILD/build.ninja" ] && [ "$(cat "$BUILD/x200-overlay-state" 2>/dev/null || echo 0)" != "$OVERLAY" ]; then
  log "overlay state changed since $BUILD was configured: removing it"
  remove_tree "$BUILD"
fi

log "meson setup ($MESA_VERSION @ $MESA_SHORT, march=$MARCH, jobs=$JOBS)"
if [ -f "$BUILD/build.ninja" ]; then
  meson setup --reconfigure "$BUILD" "$SRC" "${MESON_ARGS[@]}"
else
  meson setup "$BUILD" "$SRC" "${MESON_ARGS[@]}"
fi
echo "$OVERLAY" > "$BUILD/x200-overlay-state"
[ "$CONFIGURE_ONLY" = "1" ] && { log "configure-only: done ($BUILD)"; exit 0; }

if [ "$DRIVER_ONLY" = "1" ]; then
  [ "$OVERLAY" = "1" ] || die "--driver-only needs the driver overlay"
  LIB=src/intel/vulkan_gen4/libvulkan_intel_gen4.so
  log "ninja $LIB (driver only)"
  ninja -C "$BUILD" -j "$JOBS" "$LIB"
  OUTLIB="$X200_OUT/libvulkan_intel_gen4-${MESA_VERSION}-${MESA_SHORT}-${MARCH}.so"
  cp "$BUILD/$LIB" "$OUTLIB"
  meson introspect --buildoptions "$BUILD" |
    python3 -c 'import json,sys; o={x["name"]:x["value"] for x in json.load(sys.stdin)}; print(" ".join("%s=%s" % (k, o[k]) for k in ("buildtype","optimization","debug","b_ndebug","b_lto","b_lto_threads","allow-broken-lto") if k in o))' \
    > "$OUTLIB.options.txt"
  log "driver only: $OUTLIB ($(cat "$OUTLIB.options.txt"))"
  exit 0
fi

log "ninja"
ninja -C "$BUILD" -j "$JOBS"

if [ "$TESTS" = "1" ]; then
  log "unit tests (suite: intel)"
  meson test -C "$BUILD" --no-rebuild --suite intel --print-errorlogs || warn "some unit tests failed (see $BUILD/meson-logs/testlog.txt)"
fi

log "install to staging"
STAGE="$X200_STAGE_ROOT/mesa-$MARCH$EXPERIMENT$VARIANT"
remove_tree "$STAGE"
DESTDIR="$STAGE" meson install -C "$BUILD" --no-rebuild >"$BUILD/meson-logs/x200-install.log"
ROOT="$STAGE$PREFIX"
[ -d "$ROOT/lib" ] || die "expected $ROOT/lib after install"

# Sanity: the pieces the project is about must be there.
for f in lib/libvulkan_intel_hasvk.so lib/libvulkan_lvp.so share/vulkan/icd.d/intel_hasvk_icd.json share/vulkan/icd.d/lvp_icd.json; do
  [ -e "$ROOT/$f" ] || warn "expected file missing from install tree: $f"
done
if [ "$OVERLAY" = "1" ]; then
  for f in lib/libvulkan_intel_gen4.so share/vulkan/icd.d/intel_gen4_icd.json; do
    [ -e "$ROOT/$f" ] || die "Gen4 driver missing from install tree: $f"
  done
fi

{
  echo "x200-mesa build info"
  echo "mesa_version=$MESA_VERSION"
  echo "mesa_commit=$MESA_SHA"
  echo "mesa_repo=$REPO"
  if [ "$OVERLAY" = "1" ]; then
    echo "g4vk_overlay=applied"
    echo "g4vk_driver_tree_sha256=$DRIVER_SHA"
    echo "g4vk_wiring_patch_sha256=$WIRING_SHA"
    if [ "$SKIP_PATCHES" = "1" ]; then
      echo "g4vk_patches=SKIPPED (experiment build, --skip-patches; not for deployment)"
    else
      echo "g4vk_patches=$(cd "$DRIVER" && ls patches/*.patch 2>/dev/null | tr '\n' ' ')"
    fi
  else
    echo "g4vk_overlay=none"
  fi
  echo "configured_prefix=$PREFIX"
  echo "march=$MARCH"
  echo "buildtype=$BUILDTYPE"
  echo "built_on=$(. /etc/os-release && echo "$PRETTY_NAME"), $(ldd --version | head -n 1)"
  echo "built_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "gcc=$(gcc -dumpfullversion)"
  echo "llvm=$("llvm-config-${LLVM_MAJOR}" --version)"
  echo "meson_args=${MESON_ARGS[*]}"
} > "$ROOT/X200-BUILD-INFO.txt"
elf_report "$ROOT" "$ROOT/X200-NEEDED-LIBS.txt"

case "$COMP" in zst|xz|gz) ;; *) die "--comp must be zst, xz or gz" ;; esac
make_tarball "$ROOT" "$X200_OUT/x200-mesa-${MESA_VERSION}-${MESA_SHORT}-${MARCH}.tar.${COMP}"
