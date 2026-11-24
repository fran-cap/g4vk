#!/usr/bin/env bash
# Alternative to run.ps1 for people who do not want Docker Desktop:
# run the same build scripts from inside a WSL2 distro (any Ubuntu/Debian),
# either in a debootstrap'd Ubuntu 22.04 chroot or with a docker engine that
# is installed inside WSL.
#
# Start it from WSL, addressing the repo through /mnt/c (only the small build
# scripts are read from there; sources and build trees live on the WSL ext4
# filesystem under $X200_WSL_HOME):
#
#   bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot setup
#   bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh chroot mesa --march core2
#   bash /mnt/c/code/GIT/Yes_We_Vul-can_x200/toolchain/run-wsl.sh docker mesa
#
# WSL2 itself needs the Windows hypervisor; see docs/toolchain.md if
# `wsl -d Ubuntu` fails with "virtualization is not enabled".
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"

X200_WSL_HOME="${X200_WSL_HOME:-$HOME/x200-build}"   # must be on the Linux filesystem
CHROOT="${X200_CHROOT:-$X200_WSL_HOME/jammy-root}"
WORK="$X200_WSL_HOME/work"
OUT_LINUX="$X200_WSL_HOME/artifacts"
OUT_REPO="$REPO/artifacts"
IMAGE="${X200_IMAGE:-x200-toolchain:jammy}"
VOLUME="${X200_VOLUME:-x200-work}"
MIRROR="${X200_UBUNTU_MIRROR:-http://archive.ubuntu.com/ubuntu}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '\n==> %s\n' "$*"; }

usage() {
  cat <<EOF
usage: run-wsl.sh <mode> <action> [script options...]

modes
  chroot   debootstrap'd Ubuntu 22.04 root at $CHROOT (needs sudo)
  docker   docker engine inside this WSL distro (docker.io or docker-ce)
  native   no isolation; only allowed when this distro itself is Ubuntu 22.04

actions
  setup          create/provision the environment (chroot: debootstrap + setup-jammy.sh;
                 docker: docker build; native: sudo setup-jammy.sh all)
  mesa           build-mesa.sh
  vulkan-tools   build-vulkan-tools.sh
  cts            build-cts.sh
  all            mesa + vulkan-tools + cts
  shell          interactive shell in the environment
  umount         (chroot only) unmount the chroot's pseudo filesystems

Everything after the action is passed to the build script (e.g. --march penryn --tests).
Artifacts end up in $OUT_LINUX and are copied to $OUT_REPO.
EOF
}

[ $# -ge 2 ] || { usage; exit 2; }
MODE="$1"; ACTION="$2"; shift 2

grep -qi microsoft /proc/version 2>/dev/null || echo "note: this does not look like WSL; continuing anyway." >&2
case "$X200_WSL_HOME" in
  /mnt/[a-z]|/mnt/[a-z]/*) die "X200_WSL_HOME=$X200_WSL_HOME is on a Windows drive; use a path on the Linux filesystem (e.g. \$HOME/x200-build)." ;;
esac
mkdir -p "$WORK" "$OUT_LINUX"

script_for() {
  case "$1" in
    mesa) echo build-mesa.sh ;;
    vulkan-tools) echo build-vulkan-tools.sh ;;
    cts) echo build-cts.sh ;;
    *) return 1 ;;
  esac
}

publish_artifacts() {
  mkdir -p "$OUT_REPO" 2>/dev/null || return 0
  # Plain copy onto the Windows drive: these are a few big tarballs, not a build tree.
  cp -u "$OUT_LINUX"/x200-*.tar.* "$OUT_REPO"/ 2>/dev/null || true
  log "artifacts: $OUT_LINUX (copied to $OUT_REPO)"
}

# ------------------------------------------------------------------ chroot --
chroot_mounts_up() {
  local m
  for m in proc sys dev dev/pts; do
    sudo mkdir -p "$CHROOT/$m"
  done
  mountpoint -q "$CHROOT/proc"    || sudo mount -t proc proc "$CHROOT/proc"
  mountpoint -q "$CHROOT/sys"     || sudo mount -t sysfs sys "$CHROOT/sys"
  mountpoint -q "$CHROOT/dev"     || sudo mount --bind /dev "$CHROOT/dev"
  mountpoint -q "$CHROOT/dev/pts" || sudo mount --bind /dev/pts "$CHROOT/dev/pts"
  sudo mkdir -p "$CHROOT/work" "$CHROOT/out" "$CHROOT/toolchain"
  mountpoint -q "$CHROOT/work"    || sudo mount --bind "$WORK" "$CHROOT/work"
  mountpoint -q "$CHROOT/out"     || sudo mount --bind "$OUT_LINUX" "$CHROOT/out"
  # Scripts are copied, not bind-mounted from /mnt/c, so a CRLF checkout is
  # the only way they could break (prevented by .gitattributes).
  sudo rm -rf "$CHROOT/toolchain"; sudo mkdir -p "$CHROOT/toolchain"
  sudo cp "$HERE"/*.sh "$HERE"/*.env "$HERE"/*.ini "$CHROOT/toolchain/"
  sudo cp -L /etc/resolv.conf "$CHROOT/etc/resolv.conf"
}

chroot_mounts_down() {
  local m
  for m in out work dev/pts dev sys proc; do
    if mountpoint -q "$CHROOT/$m"; then sudo umount "$CHROOT/$m" || sudo umount -l "$CHROOT/$m" || true; fi
  done
}

chroot_run() {
  # Clean environment: nothing from the (newer) host distro leaks in.
  sudo chroot "$CHROOT" /usr/bin/env -i \
    HOME=/root TERM="${TERM:-xterm}" LANG=C.UTF-8 LC_ALL=C.UTF-8 \
    PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    X200_WORK=/work X200_OUT=/out CCACHE_DIR=/work/ccache CCACHE_MAXSIZE=20G \
    "$@"
}

chroot_setup() {
  command -v debootstrap >/dev/null 2>&1 || die "debootstrap is not installed: sudo apt-get install -y debootstrap"
  if [ ! -x "$CHROOT/usr/bin/apt-get" ]; then
    log "debootstrap jammy -> $CHROOT"
    sudo mkdir -p "$CHROOT"
    sudo debootstrap --variant=minbase --arch=amd64 --components=main,universe jammy "$CHROOT" "$MIRROR"
  fi
  chroot_mounts_up
  log "provisioning (setup-jammy.sh all)"
  chroot_run bash /toolchain/setup-jammy.sh all
  sudo touch "$CHROOT/.x200-provisioned"
}

mode_chroot() {
  case "$ACTION" in
    umount) chroot_mounts_down; return ;;
    setup)  trap chroot_mounts_down EXIT; chroot_setup; return ;;
  esac
  [ -f "$CHROOT/.x200-provisioned" ] || die "chroot not provisioned yet: run '$0 chroot setup' first."
  trap chroot_mounts_down EXIT
  chroot_mounts_up
  case "$ACTION" in
    shell) chroot_run bash -l ;;
    all)   for a in mesa vulkan-tools cts; do chroot_run bash "/toolchain/$(script_for "$a")" "$@"; done ;;
    *)     s="$(script_for "$ACTION")" || { usage; exit 2; }
           chroot_run bash "/toolchain/$s" "$@" ;;
  esac
  publish_artifacts
}

# ------------------------------------------------------------------ docker --
mode_docker() {
  command -v docker >/dev/null 2>&1 || die "docker is not installed in this distro (sudo apt-get install -y docker.io) and Docker Desktop's WSL integration is not active."
  docker info >/dev/null 2>&1 || die "docker daemon not reachable: sudo service docker start (and add yourself to the 'docker' group), or enable Docker Desktop WSL integration."
  # Build context is copied to the Linux filesystem first: a context on /mnt/c works but is slow.
  local ctx="$X200_WSL_HOME/docker-context"
  rm -rf "$ctx"; mkdir -p "$ctx"
  cp "$HERE"/Dockerfile "$HERE"/*.sh "$HERE"/*.env "$HERE"/*.ini "$ctx/"
  local run=(docker run --rm -v "$VOLUME:/work" -v "$ctx:/toolchain:ro" -v "$OUT_LINUX:/out")
  if [ "$ACTION" = "setup" ] || ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    log "docker build $IMAGE"
    docker build -t "$IMAGE" -f "$ctx/Dockerfile" "$ctx"
  fi
  docker volume inspect "$VOLUME" >/dev/null 2>&1 || docker volume create "$VOLUME" >/dev/null
  case "$ACTION" in
    setup) return ;;
    shell) "${run[@]}" -it "$IMAGE" bash ;;
    all)   for a in mesa vulkan-tools cts; do "${run[@]}" "$IMAGE" bash "/toolchain/$(script_for "$a")" "$@"; done ;;
    *)     s="$(script_for "$ACTION")" || { usage; exit 2; }
           "${run[@]}" "$IMAGE" bash "/toolchain/$s" "$@" ;;
  esac
  publish_artifacts
}

# ------------------------------------------------------------------ native --
mode_native() {
  local codename; codename="$(. /etc/os-release && printf '%s' "${VERSION_CODENAME:-}")"
  [ "$codename" = "jammy" ] || die "native mode needs this distro to be Ubuntu 22.04 (found '$codename'): a newer glibc produces binaries that do not run on the X200. Use 'chroot' or 'docker'."
  export X200_WORK="$WORK" X200_OUT="$OUT_LINUX"
  case "$ACTION" in
    setup) sudo bash "$HERE/setup-jammy.sh" all; return ;;
    shell) bash -l ;;
    all)   for a in mesa vulkan-tools cts; do bash "$HERE/$(script_for "$a")" "$@"; done ;;
    *)     s="$(script_for "$ACTION")" || { usage; exit 2; }
           bash "$HERE/$s" "$@" ;;
  esac
  publish_artifacts
}

case "$MODE" in
  chroot) mode_chroot "$@" ;;
  docker) mode_docker "$@" ;;
  native) mode_native "$@" ;;
  -h|--help|help) usage ;;
  *) usage; exit 2 ;;
esac
