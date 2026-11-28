#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Runs CTS groups on the laptop with deqp-runner, single job, per-test
# timeout, error-state capture through deqp-hw-wrap.sh.
# usage: hw-group.sh <outroot> name=regex[@fraction] ...
#   <outroot> is relative to $G4VK_TEST; results go to <outroot>/<name>/
#   (results.csv, failures.csv), the log to <outroot>/<name>.log.
# env: BASELINE  deqp-runner baseline (a copy of driver/ci/g4vk-gm45-fails.txt)
#      TPG       tests per deqp-vk invocation (default 250)
#      STAGE     directory under $G4VK_TEST holding a staged (not deployed)
#                build to test instead of the deployed one
#      G4VK_TEST test directory (default ~/g4vk-test): holds the deqp-runner
#                binary (0.20.3 in every recorded run), hangs/, HANG_STOP
#      X200_PREFIX install prefix of scripts/x200-install.sh (default ~/x200-mesa)
#
# Tracked copy of the runner used on the X200s for every CTS result in
# driver/STATUS.md. Install: copy this directory's scripts into $G4VK_TEST.
set -u
T=${G4VK_TEST:-$HOME/g4vk-test}
P=${X200_PREFIX:-$HOME/x200-mesa}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$T/$1; shift
mkdir -p "$ROOT" "$T/hangs"
# Safety net (runtime only): a soft/hard lockup panics and the machine
# reboots itself after 15 s instead of staying frozen; NMI watchdog on.
sudo -n sysctl -q kernel.softlockup_panic=1 kernel.hardlockup_panic=1 kernel.hung_task_panic=0 kernel.panic=15 vm.panic_on_oom=0 kernel.nmi_watchdog=1
[ "$(cat /proc/sys/kernel/nmi_watchdog)" = 1 ] || { echo "nmi_watchdog off"; exit 1; }
TPG=${TPG:-250}
# Kernel log of the run, each line synced to disk (survives a freeze).
( sudo -n dmesg -w | while IFS= read -r l; do echo "$l" >> "$ROOT/dmesg-w.log"; sync "$ROOT/dmesg-w.log"; done ) &
DMESGW=$!
X200_VK=gen4 source "$P/x200-env.sh" >/dev/null
export MESA_VK_IGNORE_CONFORMANCE_WARNING=1 G4VK_TEST="$T"
# STAGE=<dir under $G4VK_TEST>: test a staged (not deployed) build.
if [ -n "${STAGE:-}" ]; then
  SL=$(dirname "$(find "$T/$STAGE/lib" -name libvulkan_intel_gen4.so)")
  export LD_LIBRARY_PATH=$SL:$LD_LIBRARY_PATH
  echo "## stage $(grep g4vk_driver_tree "$T/$STAGE/X200-BUILD-INFO.txt")"
fi
export DISPLAY=${DISPLAY:-:0}
C=$P/cts/current
# Keep the screen unblanked.  The M5a gate C wsi timeouts (FIFO presents
# never completing) happened with the screen blanked; blanking alone did not
# reproduce them afterwards, so this only restores the conditions of runs
# that had none.
( while sleep 30; do xscreensaver-command -deactivate >/dev/null 2>&1; done ) &
KEEP=$!
trap "kill $KEEP $DMESGW 2>/dev/null; sudo -n pkill -f dmesg.-w" EXIT
for spec in "$@"; do
  n="${spec%%=*}"; rest="${spec#*=}"
  re="${rest%@*}"; frac=1
  [ "$rest" != "$re" ] && frac="${rest##*@}"
  if [ -e "$T/HANG_STOP" ]; then echo "== $n skipped: HANG_STOP set"; continue; fi
  rm -rf "$ROOT/$n"
  s=$(date +%s)
  (cd "$C" && "$T/deqp-runner" run --deqp "$HERE/deqp-hw-wrap.sh" \
     --caselist "$C/mustpass/vk-main.txt.zst" -t "$re" --fraction "$frac" \
     ${BASELINE:+--baseline "$BASELINE"} --output "$ROOT/$n" -j 1 --timeout 120 --tests-per-group "$TPG" \
     --summary-limit 0 -- \
     --deqp-archive-dir="$C" --deqp-log-images=disable \
     --deqp-log-shader-sources=disable > "$ROOT/$n.log" 2>&1)
  rc=$?; e=$(date +%s)
  echo "== $n ($re, 1/$frac) rc=$rc wall=$((e-s))s"
  if [ -f "$ROOT/$n/results.csv" ]; then
    awk -F, '{c[$2]++} END {for (k in c) printf "   %s %d\n", k, c[k]}' "$ROOT/$n/results.csv" | sort
  else
    tail -5 "$ROOT/$n.log"
  fi
  st=$(sudo -n head -1 /sys/class/drm/card0/error)
  echo "   error state: $st"
done
echo "### dmesg i915/drm lines (last 5):"
sudo -n dmesg | grep -i "i915\|\[drm\]\|gpu hang" | tail -n 5
