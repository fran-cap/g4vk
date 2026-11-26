#!/usr/bin/env bash
# q3-timedemo.sh <name> <runs> [quake3e args...]
# Timedemo of demos/bench1 (recorded with plans/record.plan and copied to
# baseoa/demos of the data tree), Vulkan on g4vk and OpenGL on crocus
# interleaved <runs> times.  One line per run in $Q3_OUT/runs/<name>.txt.
set -u
S=$(cd "$(dirname "$0")" && pwd)
H=${Q3_OUT:-~/g4vk-test/apps}
N=$1; K=$2; shift 2
mkdir -p "$H/runs"; : > "$H/runs/$N.txt"
for r in $(seq "$K"); do
  for R in vk gl; do
    bash "$S/q3-run.sh" "$N-$R-$r" $R "$S/plans/timedemo.plan" "$@" > /dev/null 2>&1
    echo "$R $r $(grep -a ' fps' "$H/runs/$N-$R-$r/log.txt" | tr -d '\r]') | $(head -1 "$H/runs/$N-$R-$r/rc.txt")" >> "$H/runs/$N.txt"
  done
done
echo "error state: $(sudo -n head -1 /sys/class/drm/card0/error); GPU HANG: $(sudo -n dmesg | grep -c 'GPU HANG')" >> "$H/runs/$N.txt"
cat "$H/runs/$N.txt"
touch "$H/runs/$N.done"
