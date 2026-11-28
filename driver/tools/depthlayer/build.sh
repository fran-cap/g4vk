#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Builds depthlayer with the system gcc (VK_INC and VK_LIB as in
# driver/tools/perfvfy/build.sh).  The SPIR-V arrays (*_spv.h) are generated
# from shaders/ by regen-spv.sh.
set -euo pipefail
cd "$(dirname "$0")"
INC=()
if [ -n "${VK_INC:-}" ]; then INC=(-I "$VK_INC"); fi
LIB=${VK_LIB:-}
if [ -z "$LIB" ]; then
  if gcc -print-file-name=libvulkan.so | grep -q /; then
    LIB=-lvulkan
  else
    # No early exit in awk: under pipefail, ldconfig dying of SIGPIPE
    # would end the script with status 141.
    LIB=$(ldconfig -p | awk '/libvulkan\.so\.1 / && !l {l=$NF} END {print l}')
  fi
fi
[ -n "$LIB" ] || { echo "no Vulkan loader found (set VK_LIB)" >&2; exit 1; }
gcc -O2 -g -Wall -Wextra -Wno-missing-field-initializers "${INC[@]}" \
    -o depthlayer depthlayer.c "$LIB"
echo "built $(pwd)/depthlayer"