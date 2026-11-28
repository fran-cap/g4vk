#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Regenerates the SPIR-V arrays (*_spv.h) from shaders/ with glslangValidator
# (in the toolchain image, or any glslang 11+).
set -euo pipefail
cd "$(dirname "$0")"
for s in shaders/*.vert shaders/*.frag; do
  n=$(basename "$s"); n=${n%.*}
  glslangValidator -V --target-env vulkan1.1 --vn "${n}_spv" -o "${n}_spv.h" "$s"
done
