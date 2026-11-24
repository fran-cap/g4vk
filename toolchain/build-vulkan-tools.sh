#!/usr/bin/env bash
# Build vkcube / vkcubepp / vulkaninfo (KhronosGroup/Vulkan-Tools) for the X200
# inside the ubuntu:22.04 container/chroot and package them.
#
# Vulkan-Tools at vulkan-sdk-1.4.363.0 needs the VulkanHeaders 1.4.363 CMake
# package (CMakeLists.txt:59, REQUIRED); jammy only has 1.3.204. The
# VulkanLoader package is only looked up for APPLE or BUILD_TESTS
# (CMakeLists.txt:60-62), so on Linux the loader is NOT a build dependency:
# vkcube/vulkaninfo do not link libvulkan, they open libvulkan.so.1 at run
# time. The loader named in scripts/known_good.json is still built here (with
# Wayland WSI off, which -DUPDATE_DEPS=ON would not do) purely so that a
# matching, newer loader can be shipped next to the tools as an option.
#
# Output: $X200_OUT/x200-vktools-<tag>-<march>.tar.zst
#         archive root: bin/{vkcube,vkcubepp,vulkaninfo}
#                       lib/vulkan-loader/libvulkan.so.1*   (optional newer loader,
#                       only used when x200-env.sh is sourced with X200_BUNDLED_LOADER=1)
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

usage() {
  cat <<'EOF'
usage: build-vulkan-tools.sh [options]

  --march ARCH        -march/-mtune for C and C++   (default: core2; "none" = no flag)
  --buildtype TYPE    CMAKE_BUILD_TYPE              (default: RelWithDebInfo)
  --jobs N            parallel jobs                 (default: min(nproc, RAM/1GiB))
  --comp zst|xz|gz    artifact compression          (default: zst)
  --clean             wipe the build dirs first
  -h, --help

Pins (VULKAN_TOOLS_TAG, VULKAN_HEADERS_TAG, VULKAN_LOADER_TAG) come from
versions.env and can be overridden through the environment.
EOF
}

load_versions

MARCH="${X200_MARCH:-core2}" BUILDTYPE=RelWithDebInfo JOBS="" COMP=zst CLEAN=0
while [ $# -gt 0 ]; do
  case "$1" in
    --march) MARCH="$2"; shift 2 ;;
    --buildtype) BUILDTYPE="$2"; shift 2 ;;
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
JOBS="${JOBS:-$(default_jobs 1)}"

ARCH_FLAGS=""
if [ "$MARCH" != "none" ]; then ARCH_FLAGS="-march=$MARCH -mtune=$MARCH"; fi

S="$X200_SRC_ROOT"
B="$X200_BUILD_ROOT/vktools-$MARCH"
DEPS="$B/deps-install"        # private prefix for headers + loader (build-time)
STAGE="$X200_STAGE_ROOT/vktools-$MARCH"
if [ "$CLEAN" = "1" ]; then log "removing $B"; rm -rf "$B"; fi
mkdir -p "$B"
rm -rf "$STAGE" "$DEPS"

COMMON_CMAKE=(
  -G Ninja
  -DCMAKE_BUILD_TYPE="$BUILDTYPE"
  -DCMAKE_C_FLAGS="$ARCH_FLAGS"
  -DCMAKE_CXX_FLAGS="$ARCH_FLAGS"
  -DCMAKE_C_COMPILER_LAUNCHER=ccache
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
)

# --- Vulkan-Headers ---------------------------------------------------------
fetch_pinned "$S/Vulkan-Headers" "$VULKAN_HEADERS_REPO" "$VULKAN_HEADERS_TAG"
log "Vulkan-Headers $VULKAN_HEADERS_TAG"
cmake -S "$S/Vulkan-Headers" -B "$B/headers" "${COMMON_CMAKE[@]}" -DCMAKE_INSTALL_PREFIX="$DEPS"
cmake --build "$B/headers" -j "$JOBS"
cmake --install "$B/headers"

# --- Vulkan-Loader ----------------------------------------------------------
fetch_pinned "$S/Vulkan-Loader" "$VULKAN_LOADER_REPO" "$VULKAN_LOADER_TAG"
log "Vulkan-Loader $VULKAN_LOADER_TAG"
cmake -S "$S/Vulkan-Loader" -B "$B/loader" "${COMMON_CMAKE[@]}" \
  -DCMAKE_INSTALL_PREFIX="$DEPS" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_PREFIX_PATH="$DEPS" \
  -DBUILD_WSI_XCB_SUPPORT=ON \
  -DBUILD_WSI_XLIB_SUPPORT=ON \
  -DBUILD_WSI_XLIB_XRANDR_SUPPORT=ON \
  -DBUILD_WSI_WAYLAND_SUPPORT=OFF \
  -DBUILD_WSI_DIRECTFB_SUPPORT=OFF \
  -DBUILD_TESTS=OFF
cmake --build "$B/loader" -j "$JOBS"
cmake --install "$B/loader"

# --- Vulkan-Tools -----------------------------------------------------------
fetch_pinned "$S/Vulkan-Tools" "$VULKAN_TOOLS_REPO" "$VULKAN_TOOLS_TAG"
log "Vulkan-Tools $VULKAN_TOOLS_TAG"
cmake -S "$S/Vulkan-Tools" -B "$B/tools" "${COMMON_CMAKE[@]}" \
  -DCMAKE_INSTALL_PREFIX="$STAGE" \
  -DCMAKE_INSTALL_BINDIR=bin \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_PREFIX_PATH="$DEPS" \
  -DUPDATE_DEPS=OFF \
  -DBUILD_CUBE=ON \
  -DBUILD_VULKANINFO=ON \
  -DBUILD_ICD=OFF \
  -DBUILD_TESTS=OFF \
  -DBUILD_WSI_XCB_SUPPORT=ON \
  -DBUILD_WSI_XLIB_SUPPORT=ON \
  -DBUILD_WSI_WAYLAND_SUPPORT=OFF \
  -DBUILD_WSI_DIRECTFB_SUPPORT=OFF
cmake --build "$B/tools" -j "$JOBS"
# Prefix = stage dir, not DESTDIR + "/": GNUInstallDirs maps bindir to
# /usr/bin when the prefix is exactly "/".
cmake --install "$B/tools"

for t in vkcube vulkaninfo; do
  [ -x "$STAGE/bin/$t" ] || die "$t missing from $STAGE/bin after install"
done

# The tools open libvulkan.so.1 at run time (no DT_NEEDED on it); on the laptop
# that is the distro loader (1.3.204) unless the bundled one is opted into.
mkdir -p "$STAGE/lib/vulkan-loader"
cp -a "$DEPS"/lib/libvulkan.so.1* "$STAGE/lib/vulkan-loader/"

{
  echo "x200-vktools build info"
  echo "vulkan_tools=$VULKAN_TOOLS_TAG ($(git -C "$S/Vulkan-Tools" rev-parse HEAD))"
  echo "vulkan_headers=$VULKAN_HEADERS_TAG"
  echo "vulkan_loader=$VULKAN_LOADER_TAG (bundled copy in lib/vulkan-loader)"
  echo "march=$MARCH"
  echo "buildtype=$BUILDTYPE"
  echo "built_on=$(. /etc/os-release && echo "$PRETTY_NAME"), $(ldd --version | head -n 1)"
  echo "built_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} > "$STAGE/X200-BUILD-INFO.txt"
elf_report "$STAGE" "$STAGE/X200-NEEDED-LIBS.txt"

make_tarball "$STAGE" "$X200_OUT/x200-vktools-${VULKAN_TOOLS_TAG#vulkan-sdk-}-${MARCH}.tar.${COMP}"
