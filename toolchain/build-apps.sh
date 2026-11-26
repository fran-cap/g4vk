#!/usr/bin/env bash
# Build the release applications for the X200 inside the ubuntu:22.04
# container and package them: the programs the 1.0.0 criterion "a real
# application runs on the driver" is checked with (docs/release-apps.md).
#
#   quake3e   Quake3e (ec-/Quake3e), Vulkan renderer linked in, SDL2.  Game
#             data: the upstream OpenArena 0.8.8 archive (GPL-2), not part
#             of the artifact; apps-shim.sh fetches it for the host run
#             (OPENARENA_URL in versions.env).  The jammy openarena data
#             packages do not work: their QVM files are stubs.
#   vkquake   vkQuake 1.13.1 (fallback; the last line of releases with at
#             most 4 descriptor sets, a plain Makefile and committed SPIR-V).
#             Data: LibreQuake (BSD-3-Clause), fetched by apps-shim.sh.
#
# mpv (the light secondary application) is the jammy package and is not
# built: it needs VK_KHR_timeline_semaphore from the driver first.
#
# The toolchain image has no SDL2 or audio development packages; they are
# installed into the running container (apt archives are kept in the volume,
# /work/apps/apt-archives), so the shared image stays as it is.
#
# Output: $X200_OUT/x200-apps-<date>-<march>.tar.zst
#         archive root: bin/quake3e [bin/vkquake], X200-BUILD-INFO.txt,
#         X200-NEEDED-LIBS.txt
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
# shellcheck source=apps/apps-common.sh
. "$X200_TOOLCHAIN_DIR/apps/apps-common.sh"

usage() {
  cat <<'EOF'
usage: build-apps.sh [options]

  --march ARCH     -march/-mtune (default: core2; "none" = no flag)
  --jobs N         parallel jobs (default: 2)
  --with LIST      comma-separated: quake3e,vkquake (default: quake3e)
  --comp zst|xz|gz artifact compression (default: zst)
  --clean          wipe the build directories first
  -h, --help

Pins (QUAKE3E_*, VKQUAKE_*) come from versions.env.
EOF
}

load_versions

MARCH="${X200_MARCH:-core2}" JOBS=2 WITH=quake3e COMP=zst CLEAN=0
while [ $# -gt 0 ]; do
  case "$1" in
    --march) MARCH="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --with) WITH="$2"; shift 2 ;;
    --comp) COMP="$2"; shift 2 ;;
    --clean) CLEAN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

require_jammy
init_dirs

ARCH_FLAGS=""
if [ "$MARCH" != "none" ]; then ARCH_FLAGS="-march=$MARCH -mtune=$MARCH"; fi

S="$X200_SRC_ROOT/apps"
B="$X200_BUILD_ROOT/apps-$MARCH"
STAGE="$X200_STAGE_ROOT/apps-$MARCH"
if [ "$CLEAN" = "1" ]; then log "removing $B"; rm -rf "$B"; fi
mkdir -p "$S" "$B"
rm -rf "$STAGE"
mkdir -p "$STAGE/bin"

apps_apt_install libsdl2-dev libogg-dev libvorbis-dev

INFO="$STAGE/X200-BUILD-INFO.txt"
{
  echo "x200-apps build info"
  echo "march=$MARCH"
  echo "built_on=$(. /etc/os-release && echo "$PRETTY_NAME"), $(ldd --version | head -n 1)"
  echo "built_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} > "$INFO"

want() { case ",$WITH," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }

# --- Quake3e ------------------------------------------------------------------
if want quake3e; then
  fetch_pinned "$S/Quake3e" "$QUAKE3E_REPO" "$QUAKE3E_COMMIT"
  log "Quake3e $QUAKE3E_COMMIT"
  # One binary with the Vulkan renderer linked in (BUILD.md): no renderer
  # dlopen, no dedicated server, no libcurl (downloads are not needed).
  # OPTIMIZE on the command line replaces the Makefile's own value.
  make -C "$S/Quake3e" -j "$JOBS" release \
    BUILD_DIR="$B/quake3e" \
    BUILD_SERVER=0 USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=vulkan \
    USE_VULKAN=1 USE_OPENGL=0 USE_SDL=1 USE_CURL=0 \
    OPTIMIZE="-O2 -g -ffast-math $ARCH_FLAGS" \
    CC="ccache gcc"
  q3bin="$(find "$B/quake3e" -maxdepth 2 -type f -name 'quake3e*' -perm -u+x | head -n 1)"
  [ -n "$q3bin" ] || die "no quake3e binary under $B/quake3e"
  install -m 755 "$q3bin" "$STAGE/bin/quake3e"
  echo "quake3e=$QUAKE3E_COMMIT ($(git -C "$S/Quake3e" log -1 --format=%cd --date=short)), Vulkan renderer static, SDL2" >> "$INFO"
fi

# --- vkQuake 1.13.1 (fallback) -------------------------------------------------
if want vkquake; then
  fetch_pinned "$S/vkQuake" "$VKQUAKE_REPO" "$VKQUAKE_TAG"
  log "vkQuake $VKQUAKE_TAG"
  rm -rf "$B/vkquake"
  cp -a "$S/vkQuake" "$B/vkquake"
  rm -rf "$B/vkquake/.git"
  # Plain Makefile build in Quake/ with the committed SPIR-V; no codecs.
  make -C "$B/vkquake/Quake" -j "$JOBS" \
    USE_CODEC_VORBIS=0 USE_CODEC_MP3=0 USE_CODEC_FLAC=0 USE_CODEC_OPUS=0 \
    USE_CODEC_MIKMOD=0 USE_CODEC_XMP=0 USE_CODEC_UMX=0 DO_USERDIRS=1 \
    CC="ccache gcc" CPUFLAGS="$ARCH_FLAGS" STRIP=true
  install -m 755 "$B/vkquake/Quake/vkquake" "$STAGE/bin/vkquake"
  echo "vkquake=$VKQUAKE_TAG" >> "$INFO"
fi

elf_report "$STAGE" "$STAGE/X200-NEEDED-LIBS.txt"
make_tarball "$STAGE" "$X200_OUT/x200-apps-$(date -u +%Y%m%d)-${MARCH}.tar.${COMP}"
