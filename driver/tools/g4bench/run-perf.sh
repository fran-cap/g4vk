#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# usage: run-perf.sh <outdir> [draws] [frames]
#
# The fixed hand benchmark of the performance work: every draws variant
# with G4VK_PERF=1, its counter lines (stderr) and timing (stdout) in
# <outdir>/draws-<variant>.txt and the final frame in
# <outdir>/draws-<variant>.ppm.  The environment selects the driver (on
# the X200s: X200_VK=gen4 source ~/x200-mesa/x200-env.sh); extra driver
# variables such as G4VK_DEBUG=nostatecache pass through, so that a second
# run into another directory can be image-compared with this one
# (cmp <dir1>/draws-pc.ppm <dir2>/draws-pc.ppm).
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: run-perf.sh <outdir> [draws] [frames]}
N=${2:-1000}
FRAMES=${3:-100}
mkdir -p "$OUT"
[ -x "$HERE/g4bench" ] || "$HERE/build.sh"
{
  echo "g4bench draws $N, $FRAMES frames, $(date -u +%FT%TZ)"
  echo "ICD: $(basename "${VK_DRIVER_FILES:-${VK_ICD_FILENAMES:-none}}")"
  echo "G4VK_DEBUG=${G4VK_DEBUG:-}"
} > "$OUT/info.txt"
rc=0
for v in same pc ubo vb pipe texsame tex all one rebind; do
  G4VK_PERF=${G4VK_PERF:-1} G4B_DUMP="$OUT/draws-$v.ppm" \
    "$HERE/g4bench" draws "$N" "$v" "$FRAMES" > "$OUT/draws-$v.txt" 2>&1
  r=$?
  [ $r -eq 0 ] || rc=$r
  echo "$v rc=$r $(grep -E 'ms/frame|draw/s|check:' "$OUT/draws-$v.txt" | tr '\n' ' ')"
done
exit $rc
