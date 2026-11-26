#!/usr/bin/env bash
# usage: run-toggle.sh <outdir> [frames]
#
# The draw state and program cache test: every "g4bench toggle" class plus
# "all" (the state classes) and "progs" (the program classes), once
# with the caches, once with G4VK_DEBUG=nodirty (the dirty tracking off:
# every group of every draw packed and compared) and once with
# G4VK_DEBUG=nostatecache,noprogcache, frames in
# <outdir>/{cache,nodirty,nocache}/toggle-<class>.ppm and the outputs
# (counters with G4VK_PERF=1 on stderr) next to them.  Prints one line per
# class: "same" or "DIFFERS".  A difference is a missed invalidation, a
# missed dirty bit, a stale compare or a program signature that misses an
# input.  The stats,
# statskill, subpass, rtunused and msmask classes have parts without a
# visible effect (an occlusion query, a second or a 4x target that is not
# resolved): those parts are covered by the
# differential mode of g4val only.  The environment selects the driver (on the X200s:
# X200_VK=gen4 source ~/x200-mesa/x200-env.sh).  Exit 1 if any image
# differs or a run failed.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: run-toggle.sh <outdir> [frames]}
FRAMES=${2:-1}
mkdir -p "$OUT/cache" "$OUT/nodirty" "$OUT/nocache"
[ -x "$HERE/g4bench" ] || "$HERE/build.sh"
rc=0
for c in viewport scissor blendconst bias pc vb ib desc pipe stencil cull \
         clear indirect descalt descupd redund stencilmask pcpart placed all \
         stenciltest depthtest biasline polymode cullfb cullline flipline \
         samplemask stats prim fsswap vsswap subpass blitswz \
         statskill rtunused msmask progs; do
  G4VK_PERF=${G4VK_PERF:-1} G4B_DUMP="$OUT/cache/toggle-$c.ppm" \
    "$HERE/g4bench" toggle "$c" "$FRAMES" > "$OUT/cache/toggle-$c.txt" 2>&1
  r1=$?
  G4VK_DEBUG=nodirty G4VK_PERF=${G4VK_PERF:-1} \
    G4B_DUMP="$OUT/nodirty/toggle-$c.ppm" \
    "$HERE/g4bench" toggle "$c" "$FRAMES" > "$OUT/nodirty/toggle-$c.txt" 2>&1
  r3=$?
  G4VK_DEBUG=nostatecache,noprogcache G4VK_PERF=${G4VK_PERF:-1} \
    G4B_DUMP="$OUT/nocache/toggle-$c.ppm" \
    "$HERE/g4bench" toggle "$c" "$FRAMES" > "$OUT/nocache/toggle-$c.txt" 2>&1
  r2=$?
  if [ $r1 -ne 0 ] || [ $r2 -ne 0 ] || [ $r3 -ne 0 ]; then
    echo "$c: run failed (rc $r1 / $r2 / $r3)"
    rc=1
  elif cmp -s "$OUT/cache/toggle-$c.ppm" "$OUT/nocache/toggle-$c.ppm" &&
       cmp -s "$OUT/cache/toggle-$c.ppm" "$OUT/nodirty/toggle-$c.ppm"; then
    echo "$c: same $(grep 'check:' "$OUT/cache/toggle-$c.txt")"
  else
    cmp -s "$OUT/cache/toggle-$c.ppm" "$OUT/nodirty/toggle-$c.ppm" &&
      d=nocache || d=nodirty
    echo "$c: DIFFERS (cache vs $d)"
    rc=1
  fi
done
exit $rc
