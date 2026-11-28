#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Source this: env.sh gen4|lvp.  Selects the Vulkan driver of the deployed
# build (X200_PREFIX, default ~/x200-mesa), sets the display and the lockup
# safety net, keeps the screen on.  The same file served g4bench and gldraws
# on the laptop.
X200_VK=${1:-gen4} X200_QUIET=1 source "${X200_PREFIX:-$HOME/x200-mesa}/x200-env.sh" >/dev/null
export MESA_VK_IGNORE_CONFORMANCE_WARNING=1 DISPLAY=${DISPLAY:-:0}
sudo -n sysctl -q kernel.softlockup_panic=1 kernel.hardlockup_panic=1 kernel.hung_task_panic=0 kernel.panic=15 vm.panic_on_oom=0 kernel.nmi_watchdog=1
xscreensaver-command -deactivate >/dev/null 2>&1
xset s reset >/dev/null 2>&1
errstate() {
  echo "   error state: $(sudo -n head -1 /sys/class/drm/card0/error); GPU HANG lines in dmesg: $(sudo -n dmesg | grep -c 'GPU HANG')"
}
