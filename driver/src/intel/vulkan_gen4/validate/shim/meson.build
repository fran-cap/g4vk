# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Owner: P1.  P0 stub: the shim source compiles into a static library that
# nothing links and nothing installs.  P1 replaces this with
#
#   if with_tools.contains('drm-shim')
#     libg4vk_val_drm_shim = shared_library('g4vk_val_drm_shim',
#       [files('g4val_shim.c'), intel_dev_serialize_src],
#       dependencies : [dep_libdrm, dep_drm_shim, idep_mesautil,
#                       idep_libintel_common, idep_intel_dev, idep_parson,
#                       idep_g4val],
#       gnu_symbol_visibility : 'hidden', install : true, ...)
#   endif

libg4val_shim_stub = static_library(
  'g4val_shim_stub',
  files('g4val_shim.c', 'g4val_shim.h'),
  include_directories : [inc_include, inc_src, inc_intel],
  dependencies : [idep_mesautil],
  gnu_symbol_visibility : 'hidden',
  build_by_default : true,
)
