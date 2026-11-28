#!/usr/bin/env bash
# Copyright © 2026 g4vk contributors
# SPDX-License-Identifier: MIT
#
# Builds presentcheck with the system gcc (needs libxcb1-dev).  VK_INC and
# VK_LIB as in driver/tools/g4bench/build.sh.  The SPIR-V arrays (*_spv.h)
# are generated from shaders/ by regen-spv.sh.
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
gcc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    "${INC[@]}" -o presentcheck presentcheck.c "$LIB" -lxcb -lpthread
echo "built $(pwd)/presentcheck"
