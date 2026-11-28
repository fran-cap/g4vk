#!/usr/bin/env bash
# Creates private slots in the work volume: copies of the Mesa source tree,
# the Mesa stage tree and the two shared Mesa build trees, plus empty
# release-type stage and build trees, which
# "run.ps1 -Slot <name>" mounts at the usual paths. Run without -Slot, while
# no other toolchain container is running.
#
#   bash /toolchain/slot-init.sh [--march core2] <slot>...
set -euo pipefail
MARCH=core2
if [ "${1:-}" = "--march" ]; then MARCH="$2"; shift 2; fi
[ "$#" -ge 1 ] || { echo "usage: slot-init.sh [--march ARCH] <slot>..." >&2; exit 2; }
W="${X200_WORK:-/work}"
for s in "$@"; do
  case "$s" in *[!A-Za-z0-9_-]*) echo "invalid slot name: $s" >&2; exit 2 ;; esac
  d="$W/slots/$s"
  mkdir -p "$d"
  copy() { # <source> <name in slot>
    if [ -e "$d/$2" ]; then echo "slot $s: $2 exists, kept"; return; fi
    if [ -d "$1" ]; then
      echo "slot $s: copying $1"
      cp -a "$1" "$d/$2.tmp" && mv "$d/$2.tmp" "$d/$2"
    else
      echo "slot $s: $1 missing, creating an empty $2"
      mkdir -p "$d/$2"
    fi
  }
  copy "$W/src/mesa" src-mesa
  copy "$W/stage/mesa-$MARCH" stage-mesa
  copy "$W/build/mesa-$MARCH" build-mesa
  copy "$W/build/mesa-$MARCH-g4val" build-mesa-g4val
  # Release build type (run.ps1 -Action mesa-release): empty until built.
  for t in stage-mesa-release build-mesa-release build-mesa-release-g4val; do mkdir -p "$d/$t"; done
done
du -sh "$W"/slots/* 2>/dev/null || true
