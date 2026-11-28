#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# usage: run.sh [--direct] [case ...]
# Runs each depthlayer case (default: all of `depthlayer list`) in its own
# process under a timeout, on the X200s, with the lockup watchdog sysctls
# set, and prints per case: exit status, wall time, GPU error state and the
# dmesg GPU HANG count before and after.
#   --direct  G4VK_DEBUG=xdepthlayer: no refusal and no layer-0 temporary,
#             the hardware experiment of STATUS item 16 (cases may hang the
#             GPU; the kernel resets it, a hang is the measured result)
# Without --direct the driver's fallback runs: every case must pass with no
# hang.  About 30 s per case, about 10 minutes for both passes.
# Source the environment of the deployed build first:
#   X200_VK=gen4 source ~/x200-mesa/x200-env.sh
set -u
cd "$(dirname "$0")"
DEBUG=""
if [ "${1:-}" = "--direct" ]; then DEBUG=xdepthlayer; shift; fi
cases=("$@")
[ ${#cases[@]} -gt 0 ] || mapfile -t cases < <(./depthlayer list | awk '{print $1}')
# The lockup watchdog of hw-group.sh (STATUS "Hardware test procedure"): a
# CPU lockup reboots the machine after 15 s instead of freezing it.
sudo -n sysctl -q kernel.softlockup_panic=1 kernel.hardlockup_panic=1 \
     kernel.hung_task_panic=0 kernel.panic=15 vm.panic_on_oom=0 \
     kernel.nmi_watchdog=1 || { echo "cannot set the watchdog sysctls" >&2; exit 2; }
[ "$(cat /proc/sys/kernel/nmi_watchdog)" = 1 ] || { echo "NMI watchdog off" >&2; exit 2; }
sync
export DISPLAY=${DISPLAY:-:0} MESA_VK_IGNORE_CONFORMANCE_WARNING=1
hangs() { sudo -n dmesg 2>/dev/null | grep -c 'GPU HANG' || true; }
for c in "${cases[@]}"; do
  h0=$(hangs)
  s=$(date +%s)
  G4VK_DEBUG=${G4VK_DEBUG:+$G4VK_DEBUG,}$DEBUG timeout -k 5 60 ./depthlayer "$c"
  rc=$?
  sleep 2
  h1=$(hangs)
  err=$(sudo -n head -1 /sys/class/drm/card0/error 2>/dev/null || echo "?")
  echo "RESULT $c rc=$rc wall=$(( $(date +%s) - s ))s mode=${DEBUG:-fallback} hangs=$h0->$h1 error=\"$err\""
  if [ "$h1" != "$h0" ]; then sleep 10; fi   # let the reset settle
done