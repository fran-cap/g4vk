#!/usr/bin/env bash
# Runs ON THE LAPTOP (copied and invoked by scripts/deploy-to-x200.ps1).
# Unpacks x200-* artifact tarballs into a private prefix. Never writes outside
# that prefix, never touches the distro's Mesa, never calls apt.
#
# Layout created under <prefix>:
#   mesa/<artifact-name>/      one directory per deployed Mesa build
#   mesa/current -> <artifact-name>
#   vktools/<artifact-name>/, vktools/current      (vkcube, vulkaninfo)
#   cts/<artifact-name>/, cts/current              (deqp-vk)
#   lib, share, bin, include -> mesa/current/...   (so that a prefix of
#                                /opt/x200-mesa matches the configured prefix)
#   x200-env.sh, x200-probe.sh
#
# usage: x200-install.sh [--prefix DIR] [--system] [--keep N] ARTIFACT.tar.{zst,xz,gz}...
set -euo pipefail

PREFIX='~/x200-mesa'
SYSTEM=0
KEEP=10
ARTIFACTS=()

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '==> %s\n' "$*"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2 ;;
    --system) SYSTEM=1; shift ;;
    --keep)   KEEP="$2"; shift 2 ;;
    -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
    -*) die "unknown option: $1" ;;
    *) ARTIFACTS+=("$1"); shift ;;
  esac
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$SYSTEM" = "1" ]; then PREFIX=/opt/x200-mesa; fi
# The prefix arrives single-quoted through ssh, so expand a leading ~ here.
case "$PREFIX" in
  '~')   PREFIX="$HOME" ;;
  '~/'*) PREFIX="$HOME/${PREFIX#\~/}" ;;
esac
case "$PREFIX" in /*) ;; *) die "prefix must be absolute or start with ~/ (got: $PREFIX)" ;; esac
PREFIX="${PREFIX%/}"

# Hard stop for anything that could collide with the distro.
case "$PREFIX" in
  ''|/|/usr|/usr/*|/lib|/lib/*|/lib64|/lib64/*|/bin|/sbin|/etc|/etc/*|/boot|/boot/*|/var|/opt|/home|"$HOME")
    die "refusing to install into '$PREFIX': choose a dedicated directory such as ~/x200-mesa or /opt/x200-mesa." ;;
esac

if [ ! -d "$PREFIX" ]; then
  if ! mkdir -p "$PREFIX" 2>/dev/null; then
    [ "$SYSTEM" = "1" ] || die "cannot create $PREFIX (not writable). Use a prefix under \$HOME, or --system for /opt/x200-mesa."
    log "creating $PREFIX with sudo (owned by $(id -un), so later deployments need no sudo)"
    sudo install -d -o "$(id -un)" -g "$(id -gn)" "$PREFIX"
  fi
elif [ ! -w "$PREFIX" ]; then
  die "$PREFIX exists but is not writable by $(id -un)."
fi
if [ -n "$(ls -A "$PREFIX" 2>/dev/null)" ] && [ ! -e "$PREFIX/.x200-prefix" ]; then
  die "$PREFIX is not empty and was not created by this script (no .x200-prefix marker); refusing to unpack into it."
fi
: > "$PREFIX/.x200-prefix"

extract() {
  local archive="$1" dest="$2"
  case "$archive" in
    *.tar.zst)
      command -v zstd >/dev/null 2>&1 || die "zstd is not installed on this machine. Either 'sudo apt install zstd' once, or rebuild the artifact with '--comp xz'."
      tar -I zstd -xf "$archive" -C "$dest" ;;
    *.tar.xz) tar -xJf "$archive" -C "$dest" ;;
    *.tar.gz|*.tgz) tar -xzf "$archive" -C "$dest" ;;
    *) die "unknown archive type: $archive" ;;
  esac
}

prune() {
  # Keep the newest $KEEP builds of a slot (never the one 'current' points to).
  local slotdir="$1" cur n=0 d
  cur="$(readlink "$slotdir/current" 2>/dev/null || true)"
  # shellcheck disable=SC2012
  for d in $(ls -1t "$slotdir" 2>/dev/null); do
    [ "$d" = "current" ] && continue
    [ -d "$slotdir/$d" ] || continue
    n=$((n + 1))
    if [ "$n" -gt "$KEEP" ] && [ "$d" != "$cur" ]; then
      log "pruning old build $slotdir/$d"
      rm -rf "${slotdir:?}/$d"
    fi
  done
}

for a in "${ARTIFACTS[@]:-}"; do
  [ -n "$a" ] || continue
  case "$a" in '~/'*) a="$HOME/${a#\~/}" ;; esac
  [ -f "$a" ] || die "artifact not found: $a"
  base="$(basename "$a")"
  name="${base%.tar.*}"; name="${name%.tgz}"
  case "$base" in
    x200-mesa-*)    slot=mesa ;;
    x200-vktools-*) slot=vktools ;;
    x200-deqp-vk-*) slot=cts ;;
    *) die "do not know where '$base' belongs (expected x200-mesa-*, x200-vktools-* or x200-deqp-vk-*)" ;;
  esac
  dest="$PREFIX/$slot/$name"
  log "$base -> $dest"
  rm -rf "$dest.partial"
  mkdir -p "$dest.partial"
  extract "$a" "$dest.partial"
  rm -rf "$dest"
  mv "$dest.partial" "$dest"
  ln -sfn "$name" "$PREFIX/$slot/current"
  prune "$PREFIX/$slot"
done

if [ -d "$PREFIX/mesa/current" ]; then
  for d in lib share bin include; do
    if [ -e "$PREFIX/mesa/current/$d" ]; then ln -sfn "mesa/current/$d" "$PREFIX/$d"; fi
  done
fi

for f in x200-env.sh x200-probe.sh; do
  if [ -f "$HERE/$f" ] && [ "$HERE" != "$PREFIX" ]; then install -m 0755 "$HERE/$f" "$PREFIX/$f"; fi
done

echo
log "installed under $PREFIX"
ls -l "$PREFIX" | sed 's/^/    /'
if [ -r "$PREFIX/mesa/current/X200-NEEDED-LIBS.txt" ]; then
  missing=""
  ldcache="$( (/sbin/ldconfig -p || ldconfig -p) 2>/dev/null || true)"
  while read -r lib; do
    case "$lib" in ''|\#*) continue ;; esac
    # No "printf | grep -q" here: with pipefail, grep exiting at an early
    # match makes printf die of SIGPIPE (the cache is ~85 KB) and a library
    # that is present was reported missing.
    case "$ldcache" in
      *[[:space:]]"$lib "*) ;;
      *) missing="$missing $lib" ;;
    esac
  done < "$PREFIX/mesa/current/X200-NEEDED-LIBS.txt"
  if [ -z "$ldcache" ]; then
    echo "note: could not read the ldconfig cache; skipped the system library check."
  elif [ -n "$missing" ]; then
    echo
    echo "WARNING: the Mesa build needs system libraries that ldconfig does not know about:$missing"
    echo "         (install the matching Ubuntu packages, e.g. libllvm15 for libLLVM-15.so.1)"
  fi
fi
echo
echo "Activate in a shell with:   source $PREFIX/x200-env.sh"
