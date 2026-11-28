#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# usage: run-bindcache.sh <outdir> [draws] [frames]
#
# The binding cache test (package D): the descriptor-heavy cases once with
# the cache and once with G4VK_DEBUG=nobindcache, frames in
# <outdir>/{cache,nocache}/<case>.ppm and the outputs (counters with
# G4VK_PERF=1 on stderr) next to them.  Cases:
#   toggle-<class>     the toggle classes that change descriptors (desc
#                      descalt descupd pipe all);
#   draws-<v>-k<K>     draws ubo, tex and all with G4B_SETS=K, K = 2 4 16;
#   draws-rebind       the same set bound before every draw;
#   draws-texsame      no descriptor change at all.
# Prints one line per case: "same" or "DIFFERS".  A difference is a stale
# binding-cache hit or a stale program-cache hit in the driver.  The
# environment selects the driver (on the X200s: X200_VK=gen4 source
# ~/x200-mesa/x200-env.sh).  Exit 1 if any image differs or a run failed.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: run-bindcache.sh <outdir> [draws] [frames]}
N=${2:-1000}
FRAMES=${3:-10}
mkdir -p "$OUT/cache" "$OUT/nocache"
[ -x "$HERE/g4bench" ] || "$HERE/build.sh"
rc=0

# compare <case> <env...> -- <g4bench args...>
compare() {
  local name=$1; shift
  local envs=()
  while [ "$1" != "--" ]; do envs+=("$1"); shift; done
  shift
  env "${envs[@]}" G4VK_PERF=${G4VK_PERF:-1} G4B_DUMP="$OUT/cache/$name.ppm" \
    "$HERE/g4bench" "$@" > "$OUT/cache/$name.txt" 2>&1
  local r1=$?
  env "${envs[@]}" G4VK_DEBUG=nobindcache G4VK_PERF=${G4VK_PERF:-1} \
    G4B_DUMP="$OUT/nocache/$name.ppm" \
    "$HERE/g4bench" "$@" > "$OUT/nocache/$name.txt" 2>&1
  local r2=$?
  if [ $r1 -ne 0 ] || [ $r2 -ne 0 ]; then
    echo "$name: run failed (rc $r1 / $r2)"
    rc=1
  elif cmp -s "$OUT/cache/$name.ppm" "$OUT/nocache/$name.ppm"; then
    echo "$name: same $(grep -E 'ms/frame|check:' "$OUT/cache/$name.txt" | tr '\n' ' ')"
  else
    echo "$name: DIFFERS"
    rc=1
  fi
}

for c in desc descalt descupd pipe all; do
  compare "toggle-$c" G4B_SETS=2 -- toggle "$c" 1
done
for k in 2 4 16; do
  for v in ubo tex all; do
    compare "draws-$v-k$k" G4B_SETS=$k -- draws "$N" "$v" "$FRAMES"
  done
done
compare draws-rebind G4B_SETS=2 -- draws "$N" rebind "$FRAMES"
compare draws-texsame G4B_SETS=2 -- draws "$N" texsame "$FRAMES"
exit $rc
