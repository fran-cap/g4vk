#!/usr/bin/env bash
# q3-maps.sh <tag> <map...> [-- quake3e args]
# Picture comparison per map: a Vulkan run at the spawn point prints the
# view (viewpos); the same view is then set with setviewpos on OpenGL
# (crocus) and on Vulkan (g4vk), each with an in-game and an X screenshot.
# Default window 640x480.  Summary in $Q3_OUT/runs/<tag>.txt; driver
# messages counted from the Vulkan logs.
set -u
S=$(cd "$(dirname "$0")" && pwd)
H=${Q3_OUT:-~/g4vk-test/apps}
TAG=$1; shift
MAPS=(); while [ $# -gt 0 ] && [ "$1" != "--" ]; do MAPS+=("$1"); shift; done
[ "${1:-}" = "--" ] && shift
ARGS=("$@"); [ ${#ARGS[@]} -eq 0 ] && ARGS=(+set r_mode -1 +set r_customwidth 640 +set r_customheight 480 +set r_fullscreen 0)
mkdir -p "$H/runs"; : > "$H/runs/$TAG.txt"
for m in "${MAPS[@]}"; do
  pa=$H/runs/$TAG-$m-a.plan; pb=$H/runs/$TAG-$m-b.plan
  printf 'sleep 10\ndevmap %s\nwaitlog CL_InitCGame 120\nsleep 6\ncg_drawFPS 1\nviewpos\nsleep 1\nshot spawn\nscreenshot\nsleep 12\nscreenshot\nsleep 1\n' "$m" > "$pa"
  bash "$S/q3-run.sh" "$TAG-$m-a" vk "$pa" "${ARGS[@]}" > /dev/null 2>&1
  vp=$(grep -a -o '([-0-9 ]*) : [-0-9]*' "$H/runs/$TAG-$m-a/log.txt" | head -1 | tr -d '()]:' | tr -s ' ')
  set -- $vp
  printf 'sleep 10\ndevmap %s\nwaitlog CL_InitCGame 120\nsleep 6\ncg_drawFPS 1\nsetviewpos %s %s %s %s\nsleep 3\nshot view\nscreenshot\nsleep 1\n' "$m" "${1:-0}" "${2:-0}" "${3:-0}" "${4:-0}" > "$pb"
  for R in gl vk; do
    bash "$S/q3-run.sh" "$TAG-$m-$R" $R "$pb" "${ARGS[@]}" > /dev/null 2>&1
  done
  msgs=$(cat "$H/runs/$TAG-$m-a/log.txt" "$H/runs/$TAG-$m-vk/log.txt" | grep -av 'g4vk perf' | grep -aic 'g4vk\|assert\|validation')
  echo "$m viewpos [$vp] a:$(head -1 "$H/runs/$TAG-$m-a/rc.txt") gl:$(head -1 "$H/runs/$TAG-$m-gl/rc.txt") vk:$(head -1 "$H/runs/$TAG-$m-vk/rc.txt") msgs:$msgs" >> "$H/runs/$TAG.txt"
done
echo "error state: $(sudo -n head -1 /sys/class/drm/card0/error); GPU HANG: $(sudo -n dmesg | grep -c 'GPU HANG')" >> "$H/runs/$TAG.txt"
cat "$H/runs/$TAG.txt"
touch "$H/runs/$TAG.done"
