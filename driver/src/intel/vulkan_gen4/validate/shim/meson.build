# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Owner: P1.  libg4vk_val_drm_shim.so, built like libintel_noop_drm_shim.so
# (src/intel/tools/meson.build) and installed next to it.  It compiles the
# capture writer (../g4val_capture.c) itself and links nothing else of
# libg4val: no walker, no rules in the shim.

libg4vk_val_drm_shim = disabler()
if with_tools.contains('drm-shim')
  libg4vk_val_drm_shim = shared_library(
    'g4vk_val_drm_shim',
    [files('g4val_shim.c', 'g4val_shim.h', '../g4val_capture.c'),
     intel_dev_serialize_src],
    include_directories : [inc_include, inc_src, inc_intel],
    dependencies : [dep_libdrm, dep_drm_shim, idep_mesautil,
                    idep_libintel_common, idep_intel_dev, idep_parson,
                    dep_zstd],
    gnu_symbol_visibility : 'hidden',
    install : true,
  )
endif
