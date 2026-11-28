#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Builds perfvfy with the system gcc (on the laptop or any x86-64 Linux).
#   VK_INC  directory that holds vulkan/vulkan.h (default: the system headers;
#           on a machine without libvulkan-dev, a copy of the Vulkan-Headers
#           include directory)
#   VK_LIB  the Vulkan loader to link (default: -lvulkan if the development
#           symlink exists, else the runtime library libvulkan.so.1)
# Needs the libxcb development files (xcb/xcb.h, libxcb.so) for the wsi mode.
# The SPIR-V arrays (*_spv.h) are generated from shaders/ with glslang, e.g.
#   glslangValidator -V --target-env vulkan1.1 --vn v_spv -o v_spv.h shaders/v.vert
# (regen-spv.sh does all of them).
set -euo pipefail
cd "$(dirname "$0")"
INC=()
if [ -n "${VK_INC:-}" ]; then INC=(-I "$VK_INC"); fi
LIB=${VK_LIB:-}
if [ -z "$LIB" ]; then
  if gcc -print-file-name=libvulkan.so | grep -q /; then
    LIB=-lvulkan
  else
    LIB=$(gcc -print-file-name=libvulkan.so.1)
    case "$LIB" in
      */*) ;;
      *) LIB=$(ldconfig -p | awk '/libvulkan\.so\.1 /{print $NF; exit}') ;;
    esac
  fi
fi
[ -n "$LIB" ] || { echo "no Vulkan loader found (set VK_LIB)" >&2; exit 1; }
XCB=-lxcb
if ! gcc -print-file-name=libxcb.so | grep -q /; then
  XCB=$(ldconfig -p | awk '/libxcb\.so\.1 /{print $NF; exit}')
fi
gcc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    "${INC[@]}" -o perfvfy perfvfy.c "$LIB" $XCB -lpthread
echo "built $(pwd)/perfvfy"
