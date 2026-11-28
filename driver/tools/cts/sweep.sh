#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Resumable full-coverage sweep of the vk-main mustpass, one deqp-runner run
# per top-level group (hw-group.sh does the safety net, dmesg -w, error
# state).  A group whose <outroot>/<group>/DONE names the deployed build and
# the same fraction is skipped.
# usage: sweep.sh <outroot> <plan>      plan lines: "<group> <fraction>"
#   (sweep-plan.txt next to this script: the plan of every full sweep since M6)
# env: BASELINE (deqp-runner baseline), MAXWALL (stop starting groups after
#      this many seconds of this invocation; default unlimited),
#      G4VK_TEST (default ~/g4vk-test), X200_PREFIX (default ~/x200-mesa)
set -u
T=${G4VK_TEST:-$HOME/g4vk-test}
P=${X200_PREFIX:-$HOME/x200-mesa}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$1; PLAN=$2
ROOT=$T/$OUT
mkdir -p "$ROOT"
BUILD=$(readlink "$P/mesa/current")
start=$(date +%s)
while read -r g frac; do
  [ -z "$g" ] && continue
  case "$g" in \#*) continue;; esac
  d="$ROOT/$g"
  if [ -f "$d/DONE" ] && [ "$(cat "$d/DONE")" = "$BUILD $frac" ]; then
    echo "== $g done on this build (1/$frac), skipped"; continue
  fi
  if [ -e "$T/HANG_STOP" ]; then echo "== HANG_STOP set before $g (not from this sweep), stopping"; exit 3; fi
  if [ -n "${MAXWALL:-}" ] && [ $(( $(date +%s) - start )) -ge "$MAXWALL" ]; then
    echo "== MAXWALL reached before $g"; exit 4
  fi
  s=$(date +%s)
  bash "$HERE/hw-group.sh" "$OUT" "$g=dEQP-VK\\.$g\\..*@$frac" 2>&1 | grep -v "^\[\|^### dmesg"
  e=$(date +%s)
  st=$(sudo -n head -1 /sys/class/drm/card0/error)
  echo "$g $frac $((e-s))" >> "$ROOT/walltimes.txt"
  if [ -f "$d/results.csv" ] && ! grep -q ",Missing" "$d/results.csv" && \
     [ "$st" = "No error state collected" ] && [ ! -e "$T/HANG_STOP" ]; then
    echo "$BUILD $frac" > "$d/DONE"
  else
    echo "   NOT DONE (missing cases, error state or HANG_STOP)"
    # A GPU hang stops the rest of this group only (the hanging case is
    # not rerun); its artifacts are under hangs/.  The next group starts
    # from a cleared error state.
    if [ -e "$T/HANG_STOP" ]; then
      mv "$T/HANG_STOP" "$d/HANG_STOP.seen"
      echo "$st" > "$d/error-state-head.txt"
      echo 1 | sudo -n tee /sys/class/drm/card0/error >/dev/null
    fi
  fi
done < "$PLAN"
echo "== sweep wall this invocation: $(( $(date +%s) - start ))s"
