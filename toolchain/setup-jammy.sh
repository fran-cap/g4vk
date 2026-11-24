#!/usr/bin/env bash
# Provision an Ubuntu 22.04 (jammy) userland for building Mesa main, Vulkan CTS
# and Vulkan-Tools for the ThinkPad X200 (glibc 2.35 target).
#
# Single source of truth for BOTH environments:
#   - toolchain/Dockerfile runs each stage as its own layer
#   - toolchain/run-wsl.sh runs "all" inside a debootstrap'd jammy chroot
#
# Usage (as root, inside jammy):  setup-jammy.sh <apt|meson|spirv-tools|glslang|verify|all>
#
# Every apt package name below was checked against the jammy / jammy-updates
# Packages indices (main + universe, amd64) on 2026-11-22.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Pins: environment wins, then versions.env next to this script.
if [ -f "$HERE/versions.env" ]; then
  while IFS='=' read -r key value; do
    case "$key" in ''|\#*) continue ;; esac
    if [ -z "${!key:-}" ]; then export "$key=$value"; fi
  done < "$HERE/versions.env"
fi
: "${MESON_VERSION:?MESON_VERSION not set (versions.env missing?)}"
: "${SPIRV_TOOLS_TAG:?}" "${SPIRV_HEADERS_TAG:?}" "${GLSLANG_TAG:?}" "${LLVM_MAJOR:?}"

export DEBIAN_FRONTEND=noninteractive

require_jammy() {
  # shellcheck disable=SC1091
  . /etc/os-release
  if [ "${VERSION_CODENAME:-}" != "jammy" ]; then
    echo "ERROR: this must run inside Ubuntu 22.04 (jammy); found: ${PRETTY_NAME:-unknown}." >&2
    echo "       Binaries built against a newer glibc do not run on the X200 (glibc 2.35)." >&2
    exit 1
  fi
  if [ "$(id -u)" != "0" ]; then
    echo "ERROR: setup-jammy.sh must run as root (inside the container/chroot)." >&2
    exit 1
  fi
}

stage_apt() {
  # A minbase debootstrap only enables "main"; the build needs universe and
  # jammy-updates (llvm-15, libllvmspirvlib-15-dev live in -updates).
  if ! grep -rqs 'jammy-updates' /etc/apt/sources.list /etc/apt/sources.list.d 2>/dev/null; then
    cat > /etc/apt/sources.list <<'EOF'
deb http://archive.ubuntu.com/ubuntu jammy main universe
deb http://archive.ubuntu.com/ubuntu jammy-updates main universe
deb http://security.ubuntu.com/ubuntu jammy-security main universe
EOF
  fi

  apt-get update
  apt-get install -y --no-install-recommends \
    `# --- base tooling` \
    build-essential pkg-config git ca-certificates curl xz-utils zstd rsync file \
    ccache cmake ninja-build bison flex patchelf binutils \
    `# --- python: meson itself comes from pip (needs >= 1.7.0), generators need mako+yaml` \
    python3 python3-pip python3-setuptools python3-mako python3-yaml python3-packaging \
    python3-lxml python3-ply \
    `# --- LLVM 15 + clang libs + SPIRV-LLVM-Translator 15 (llvmpipe/lavapipe JIT and mesa_clc)` \
    "llvm-${LLVM_MAJOR}" "llvm-${LLVM_MAJOR}-dev" "clang-${LLVM_MAJOR}" \
    "libclang-${LLVM_MAJOR}-dev" "libclang-cpp${LLVM_MAJOR}-dev" "libclang-common-${LLVM_MAJOR}-dev" \
    "libllvmspirvlib-${LLVM_MAJOR}-dev" "libclc-${LLVM_MAJOR}-dev" "libclc-${LLVM_MAJOR}" \
    `# --- Mesa core deps (libdrm 2.4.113 in jammy-updates >= required 2.4.109)` \
    libdrm-dev libudev-dev libelf-dev libexpat1-dev zlib1g-dev libzstd-dev \
    libglvnd-dev libglvnd-core-dev libgl-dev libegl-dev \
    `# --- X11 platform (meson.build:2346-2411)` \
    libx11-dev libxext-dev libx11-xcb-dev libxcb1-dev libxcb-randr0-dev libxcb-glx0-dev \
    libxcb-shm0-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev libxcb-xfixes0-dev \
    libxcb-keysyms1-dev libxshmfence-dev libxxf86vm-dev libxrandr-dev x11proto-dev \
    `# --- Vulkan loader + headers from the distro (link target for vkcube/deqp; old but ABI-stable)` \
    libvulkan-dev
  # Deliberately NOT installed: libwayland-dev / wayland-protocols. Mesa needs
  # wayland-protocols >= 1.50 (meson.build:2287; jammy has 1.25) and the CTS
  # "default" target would start linking deqp-vk against libwayland as soon as
  # the headers are present. The X200 runs X11 only.
  rm -rf /var/lib/apt/lists/*
}

stage_meson() {
  python3 -m pip install --no-cache-dir "meson==${MESON_VERSION}"
  meson --version
}

stage_spirv_tools() {
  # Static + PIC, so Mesa libraries embed it and the X200 does not need a
  # newer libSPIRV-Tools than jammy's 2022.1 at run time.
  local w; w="$(mktemp -d)"
  git clone --depth 1 --branch "$SPIRV_TOOLS_TAG" https://github.com/KhronosGroup/SPIRV-Tools.git "$w/SPIRV-Tools"
  git clone --depth 1 --branch "$SPIRV_HEADERS_TAG" https://github.com/KhronosGroup/SPIRV-Headers.git \
    "$w/SPIRV-Tools/external/spirv-headers"
  # Headers first: SPIRV-Tools' exported config expects them to be installed.
  cmake -S "$w/SPIRV-Tools/external/spirv-headers" -B "$w/bh" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local
  cmake --build "$w/bh"
  cmake --install "$w/bh"
  cmake -S "$w/SPIRV-Tools" -B "$w/bt" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr/local \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF \
    -DSPIRV_TOOLS_BUILD_STATIC=ON \
    -DSPIRV_SKIP_TESTS=ON \
    -DSPIRV_WERROR=OFF
  cmake --build "$w/bt"
  cmake --install "$w/bt"
  rm -rf "$w"
  pkg-config --modversion SPIRV-Tools
}

stage_glslang() {
  # Only the glslangValidator binary is needed (build-time shader compiler).
  local w; w="$(mktemp -d)"
  git clone --depth 1 --branch "$GLSLANG_TAG" https://github.com/KhronosGroup/glslang.git "$w/glslang"
  cmake -S "$w/glslang" -B "$w/b" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr/local \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DENABLE_OPT=OFF \
    -DGLSLANG_TESTS=OFF \
    -DBUILD_SHARED_LIBS=OFF
  cmake --build "$w/b"
  cmake --install "$w/b"
  rm -rf "$w"
  # Newer glslang installs "glslang" plus a glslangValidator symlink
  # (StandAlone/CMakeLists.txt); keep a fallback in case that changes.
  if ! command -v glslangValidator >/dev/null 2>&1; then
    ln -s /usr/local/bin/glslang /usr/local/bin/glslangValidator
  fi
  glslangValidator --version | head -n 1
}

stage_verify() {
  echo "== toolchain versions =="
  . /etc/os-release; echo "os:            $PRETTY_NAME"
  echo "glibc:         $(ldd --version | head -n 1)"
  echo "gcc:           $(gcc -dumpfullversion)"
  echo "meson:         $(meson --version)"
  echo "ninja:         $(ninja --version)"
  echo "cmake:         $(cmake --version | head -n 1)"
  echo "python3:       $(python3 --version)"
  echo "llvm-config:   $("llvm-config-${LLVM_MAJOR}" --version)"
  echo "libdrm:        $(pkg-config --modversion libdrm)"
  echo "LLVMSPIRVLib:  $(pkg-config --modversion LLVMSPIRVLib)"
  echo "SPIRV-Tools:   $(pkg-config --modversion SPIRV-Tools)"
  echo "glslang:       $(glslangValidator --version | head -n 1)"
  echo "xcb-dri3:      $(pkg-config --modversion xcb-dri3)"
  python3 -c 'import mako, yaml, packaging, lxml; print("python mods:   mako", mako.__version__, "yaml", yaml.__version__)'
  if pkg-config --exists wayland-client; then
    echo "WARNING: wayland-client headers are present; build-cts.sh would produce a deqp-vk that needs libwayland." >&2
  fi
}

main() {
  require_jammy
  case "${1:-all}" in
    apt)         stage_apt ;;
    meson)       stage_meson ;;
    spirv-tools) stage_spirv_tools ;;
    glslang)     stage_glslang ;;
    verify)      stage_verify ;;
    all)         stage_apt; stage_meson; stage_spirv_tools; stage_glslang; stage_verify ;;
    *) echo "usage: $0 <apt|meson|spirv-tools|glslang|verify|all>" >&2; exit 2 ;;
  esac
}
main "$@"
