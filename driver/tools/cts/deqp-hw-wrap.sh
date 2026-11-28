#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# deqp-vk wrapper for deqp-runner on the laptop (hw-group.sh passes it as
# --deqp): after every deqp-vk invocation, checks the i915 error state.  On
# a GPU hang it saves the error state, dmesg and the caselist of that
# invocation under $G4VK_TEST/hangs/, and sets a stop flag so that every
# later invocation exits at once (deqp-runner would otherwise re-run the
# hanging group test by test).
# env: G4VK_TEST (default ~/g4vk-test), X200_PREFIX (default ~/x200-mesa)
set -u
T=${G4VK_TEST:-$HOME/g4vk-test}
P=${X200_PREFIX:-$HOME/x200-mesa}
STOP=$T/HANG_STOP
if [ -e "$STOP" ]; then
  echo "g4vk-wrap: stop flag $STOP is set (earlier GPU hang); not running" >&2
  exit 99
fi
# deqp-runner's per-test timeout SIGKILLs this script, not deqp-vk; without
# a parent-death signal deqp-vk was orphaned and kept sleeping (seen with
# wsi FIFO presents on a DPMS-off screen).  setpriv makes the kernel KILL
# deqp-vk when this shell dies; TERM/INT/HUP are forwarded as KILL.
# Make the chunk identifiable after a machine crash: the caselist (written
# by deqp-runner just before) is flushed to disk first.
for a in "$@"; do
  case "$a" in
    --deqp-caselist-file=*) sync "${a#*=}" ;;
  esac
done
# A runaway allocation fails instead of exhausting the swapless 3.8 GiB
# machine (a compute case peaks at about 0.7 GiB of address space).
ulimit -v 2621440
setpriv --pdeathsig KILL -- "$P/cts/current/deqp-vk" "$@" &
child=$!
trap 'kill -KILL $child 2>/dev/null; exit 143' TERM INT HUP
wait $child
rc=$?
st=$(sudo -n head -1 /sys/class/drm/card0/error 2>/dev/null)
if [ -n "$st" ] && [ "$st" != "No error state collected" ]; then
  d=$T/hangs/$(date +%Y%m%d-%H%M%S)-$$
  mkdir -p "$d"
  sudo -n cat /sys/class/drm/card0/error > "$d/error-state.txt"
  sudo -n dmesg | tail -n 100 > "$d/dmesg.txt"
  for a in "$@"; do
    case "$a" in
      --deqp-caselist-file=*) cp "${a#*=}" "$d/caselist.txt" ;;
      --deqp-log-filename=*) cp "${a#*=}" "$d/" 2>/dev/null ;;
    esac
  done
  touch "$STOP"
  echo "g4vk-wrap: GPU error state saved to $d" >&2
fi
exit $rc
