#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Builds gldraws, the OpenGL counterpart of "g4bench draws" / "g4bench fill"
# (the crocus figures of the draw-loop work in driver/STATUS.md), with the
# system gcc on the laptop.  Needs the EGL and GL development headers:
#   sudo apt-get install -y libegl-dev libgl-dev
# It links the glvnd libraries of the distribution, so the OpenGL driver is
# chosen at run time (run-gl.sh: the distribution's crocus or the crocus of
# the deployed Mesa build).
set -e
cd "$(dirname "$0")"
gcc -O2 -g -Wall -o gldraws gldraws.c /usr/lib/x86_64-linux-gnu/libEGL.so.1 /usr/lib/x86_64-linux-gnu/libGL.so.1
echo built gldraws
