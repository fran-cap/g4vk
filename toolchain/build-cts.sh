#!/usr/bin/env bash
# Build the Vulkan CTS (deqp-vk) for the X200 inside the ubuntu:22.04
# container/chroot and package it.
#
# Output: $X200_OUT/x200-deqp-vk-<cts-version>-<march>.tar.zst
#         archive root: deqp-vk, vulkan/ (test data), mustpass/, X200-BUILD-INFO.txt
#
# Target selection: VK-GL-CTS has no "x11_xcb" target. The targets/ directory
# of vulkan-cts-1.4.7.1 contains: android default fuchsia ios null nullws osx
# qnx raspi surfaceless vulkan_headless wayland x11_egl x11_egl_glx x11_glx.
# "default" (targets/default/default.cmake) auto-detects X11 and XCB via
# find_package and is what Mesa CI uses for deqp-vk; Wayland is picked up only
# if its headers exist, which is why the image does not install them.
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

usage() {
  cat <<'EOF'
usage: build-cts.sh [options]

  --src DIR           VK-GL-CTS checkout on the Linux filesystem
                      (default: $X200_WORK/src/VK-GL-CTS; fetched by this script)
  --tag REV           tag/commit to build              (default: CTS_TAG from versions.env)
  --no-fetch          use --src as it is (skips git fetch; fetch_sources.py still runs)
  --build DIR         build dir                        (default: $X200_WORK/build/cts-<march>)
  --target NAME       DEQP_TARGET                      (default: default)
  --march ARCH        -march/-mtune for C and C++      (default: core2; "none" = no flag)
  --buildtype TYPE    CMAKE_BUILD_TYPE                 (default: Release)
  --mesa-ci-backports apply the upstream commits Mesa CI cherry-picks on top of
                      this CTS release (list copied from Mesa's
                      .gitlab-ci/container/build-deqp.sh at the pinned commit)
  --jobs N            parallel jobs                    (default: min(nproc, RAM/3GiB))
  --comp zst|xz|gz    artifact compression             (default: zst)
  --clean             wipe the build dir first
  -h, --help
EOF
}

load_versions

SRC="" TAG="${CTS_TAG}" FETCH=1 BUILD="" TARGET=default MARCH="${X200_MARCH:-core2}"
BUILDTYPE=Release BACKPORTS=0 JOBS="" COMP=zst CLEAN=0

while [ $# -gt 0 ]; do
  case "$1" in
    --src) SRC="$2"; shift 2 ;;
    --tag) TAG="$2"; shift 2 ;;
    --no-fetch) FETCH=0; shift ;;
    --build) BUILD="$2"; shift 2 ;;
    --target) TARGET="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --buildtype) BUILDTYPE="$2"; shift 2 ;;
    --mesa-ci-backports) BACKPORTS=1; shift ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --comp) COMP="$2"; shift 2 ;;
    --clean) CLEAN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done
case "$COMP" in zst|xz|gz) ;; *) die "--comp must be zst, xz or gz" ;; esac

require_jammy
init_dirs

SRC="${SRC:-$X200_SRC_ROOT/VK-GL-CTS}"
BUILD="${BUILD:-$X200_BUILD_ROOT/cts-$MARCH}"
JOBS="${JOBS:-$(default_jobs 3)}"

# Commits Mesa CI backports onto vulkan-cts-1.4.7.1
# (third_party/mesa/.gitlab-ci/container/build-deqp.sh, vk_cts_commits_to_backport).
MESA_CI_VK_BACKPORTS=(
  4be0860ba5adbdb6aa06a3921a33d3b89a527f09   # Fix missing depth barrier in early_fragment sample count tests
  4c48fad37aaae27bbe25d40ce987575991bc1223   # Ignore padding bits when verifying packed format copies
  124a7d9e4417da60f7134c097c151377580ed53e   # Improve run time of reconvergence tests
)

if [ "$FETCH" = "1" ]; then
  # Backports are commits on top of the tag, not a dirty tree, so a re-run
  # simply resets to the tag and re-applies them.
  fetch_pinned "$SRC" "$CTS_REPO" "$TAG"
  if [ "$BACKPORTS" = "1" ]; then
    [ "$TAG" = "vulkan-cts-1.4.7.1" ] || warn "backport list was written for vulkan-cts-1.4.7.1, not $TAG"
    for c in "${MESA_CI_VK_BACKPORTS[@]}"; do
      log "backport $c"
      curl -fsSL --retry 4 "https://github.com/KhronosGroup/VK-GL-CTS/commit/$c.patch" |
        git -C "$SRC" -c user.name="x200 toolchain" -c user.email="x200@localhost" am -q -
    done
  fi
else
  [ -f "$SRC/external/fetch_sources.py" ] || die "--no-fetch given but $SRC is not a VK-GL-CTS tree"
fi
# fetch_pinned fetches the tag into FETCH_HEAD only (no local tag ref is
# created), so `git describe --tags` would print a bare short hash here.
if [ "$FETCH" = "1" ]; then
  CTS_DESC="$TAG"
  if [ "$BACKPORTS" = "1" ]; then CTS_DESC="$TAG+mesa-ci-backports"; fi
else
  CTS_DESC="$(git -C "$SRC" describe --tags --always 2>/dev/null || echo unknown)"
fi

# Mandatory per external/vulkancts/README.md: pulls glslang, SPIRV-Tools,
# SPIRV-Headers, amber, zlib, libpng ... at the revisions this CTS expects.
log "external/fetch_sources.py"
( cd "$SRC" && python3 external/fetch_sources.py )

ARCH_FLAGS=""
if [ "$MARCH" != "none" ]; then ARCH_FLAGS="-march=$MARCH -mtune=$MARCH"; fi

if [ "$CLEAN" = "1" ]; then log "removing $BUILD"; rm -rf "$BUILD"; fi
mkdir -p "$BUILD"

log "cmake (target=$TARGET, march=$MARCH, jobs=$JOBS)"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
  -DDEQP_TARGET="$TARGET" \
  -DCMAKE_BUILD_TYPE="$BUILDTYPE" \
  -DSELECTED_BUILD_TARGETS="deqp-vk" \
  -DDEQP_DISABLE_VK_VIDEO_TESTS=ON \
  -DCMAKE_C_FLAGS="$ARCH_FLAGS" \
  -DCMAKE_CXX_FLAGS="$ARCH_FLAGS" \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache

# Same guard Mesa CI uses: make sure "default" really detected X11 and XCB,
# and (ours) that it did not silently enable Wayland.
if [ "$TARGET" = "default" ]; then
  grep -q 'DEQP_SUPPORT_X11=1' "$BUILD/build.ninja" || die "CTS 'default' target did not detect X11 (libx11-dev missing?)"
  grep -q 'DEQP_SUPPORT_XCB=1' "$BUILD/build.ninja" || die "CTS 'default' target did not detect XCB (libxcb1-dev missing?)"
  if grep -q 'DEQP_SUPPORT_WAYLAND=1' "$BUILD/build.ninja"; then
    warn "CTS picked up Wayland; deqp-vk will need libwayland-client on the target."
  fi
fi

log "ninja deqp-vk"
ninja -C "$BUILD" -j "$JOBS" deqp-vk

MOD="$BUILD/external/vulkancts/modules/vulkan"
[ -x "$MOD/deqp-vk" ] || die "deqp-vk not found in $MOD"

log "packaging"
STAGE="$X200_STAGE_ROOT/cts-$MARCH"
rm -rf "$STAGE"; mkdir -p "$STAGE/mustpass"
# Binary + its data directory; drop build-system leftovers (same idea as the
# cleanup at the end of Mesa's build-deqp.sh).
rsync -a \
  --exclude 'CMakeFiles' --exclude '*.cmake' --exclude '*.ninja' --exclude '*.o' --exclude '*.a' \
  --exclude 'vk-default' --exclude 'vk-main*' \
  "$MOD/" "$STAGE/"
strip "$STAGE/deqp-vk"

# One flat must-pass list, built the way Mesa CI does it.
MP="$SRC/external/vulkancts/mustpass/main"
while read -r part; do
  if [ -n "$part" ]; then cat "$MP/$part"; fi
done < "$MP/vk-default.txt" > "$STAGE/mustpass/vk-main.txt"
zstd -q -f -3 --rm "$STAGE/mustpass/vk-main.txt"

{
  echo "x200-deqp-vk build info"
  echo "cts_version=$CTS_DESC"
  echo "cts_commit=$(git -C "$SRC" rev-parse HEAD 2>/dev/null || echo unknown)"
  echo "mesa_ci_backports=$BACKPORTS"
  echo "deqp_target=$TARGET"
  echo "march=$MARCH"
  echo "buildtype=$BUILDTYPE"
  echo "built_on=$(. /etc/os-release && echo "$PRETTY_NAME"), $(ldd --version | head -n 1)"
  echo "built_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "run_example=./deqp-vk --deqp-caselist-file=<list> --deqp-log-images=disable --deqp-log-filename=results.qpa"
} > "$STAGE/X200-BUILD-INFO.txt"
elf_report "$STAGE" "$STAGE/X200-NEEDED-LIBS.txt"

make_tarball "$STAGE" "$X200_OUT/x200-deqp-vk-${TAG#vulkan-cts-}-${MARCH}.tar.${COMP}"
