#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# usage: run-gl.sh sys|x200 <outfile>
# gldraws matrix on crocus: the distro Mesa (sys) or the crocus of the
# deployed build (x200).
cd "$(dirname "$0")"
source ./env.sh gen4
if [ "$1" = sys ]; then x200_off >/dev/null; else export MESA_LOADER_DRIVER_OVERRIDE=crocus; fi
export vblank_mode=0
B=./gldraws
{
echo "## gldraws matrix, GL $1, $(date -u +%FT%TZ)"
for v in same uni tex one; do $B draws 1000 $v 200; done
for n in 10 100 5000; do $B draws $n same 200; done
for l in 1 4 16; do $B fill 1280 800 $l flat 50; done
$B fill 1280 800 4 tex 50
$B fill 1280 800 4 tex 50 0.5
$B fill 256 256 4 flat 100
errstate
} 2>&1 | grep -v ATTENTION > "$2"
