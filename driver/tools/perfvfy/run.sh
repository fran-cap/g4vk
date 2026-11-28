#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# usage: run.sh [VAR=value ...] -- <perfvfy args>
# Runs perfvfy with the given environment and prints its exit status, the
# wall time, the first line of the GPU error state and the dmesg GPU HANG
# count afterwards (both through sudo -n; "?" when not permitted).
# The driver is whatever the Vulkan loader selects: source the environment
# script of the deployed build first (scripts/x200-env.sh), or set
# PERFVFY_ENV to a script to source.
envs=()
while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
[ "${1:-}" = "--" ] && shift
if [ -n "${PERFVFY_ENV:-}" ]; then
  # shellcheck disable=SC1090
  X200_QUIET=1 source "$PERFVFY_ENV" >/dev/null
fi
export DISPLAY=${DISPLAY:-:0}
export MESA_VK_IGNORE_CONFORMANCE_WARNING=1
s=$(date +%s.%N)
env "${envs[@]}" "$(dirname "$0")/perfvfy" "$@"
rc=$?
e=$(date +%s.%N)
echo "rc=$rc wall=$(awk "BEGIN{print $e - $s}")s env=${envs[*]:-none}"
err=$(sudo -n head -1 /sys/class/drm/card0/error 2>/dev/null || echo "?")
hangs=$(sudo -n dmesg 2>/dev/null | grep -c 'GPU HANG' || true)
echo "error state: $err; GPU HANG count: ${hangs:-?}"
exit $rc
