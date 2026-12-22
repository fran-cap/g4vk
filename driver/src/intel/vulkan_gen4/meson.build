# Copyright © 2026 g4vk contributors
# SPDX-License-Identifier: MIT
#
# Unofficial Vulkan driver for Intel Gen4.5 (G4X / GM45).  Overlaid onto a
# pristine Mesa tree by toolchain/build-mesa.sh; wired in by
# driver/mesa-wiring.patch.  No blorp, no CLC.  Compute runs on the CPU in
# an embedded llvmpipe (g4vk_compute.c), so the driver links libgallium,
# llvmpipe and the null sw winsys, as the lavapipe target does.

if not with_intel_elk
  # The batch decoder (INTEL_DEBUG=bat) and, from M3, the shader compiler.
  error('The intel_gen4 Vulkan driver needs -Dintel-elk=true.')
endif
if not with_gallium_llvmpipe or not dep_llvm.found()
  error('The intel_gen4 Vulkan driver needs -Dgallium-drivers=llvmpipe and -Dllvm=enabled.')
endif

g4vk_entrypoints = custom_target(
  'g4vk_entrypoints',
  input : [vk_entrypoints_gen, vk_api_xml],
  output : ['g4vk_entrypoints.h', 'g4vk_entrypoints.c'],
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@', '--proto', '--weak',
    '--out-h', '@OUTPUT0@', '--out-c', '@OUTPUT1@', '--prefix', 'g4vk',
    vulkan_gen_beta_arg,
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

# Fail-cleanly fallbacks for device entrypoints that are not implemented
# yet (see g4vk_stubs_gen.py).
g4vk_stubs = custom_target(
  'g4vk_stubs',
  input : ['g4vk_stubs_gen.py', vk_api_xml],
  output : 'g4vk_stubs.c',
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@',
    '--import-path', meson.project_source_root() / 'src' / 'vulkan' / 'util',
    '--out-c', '@OUTPUT@', vulkan_gen_beta_arg,
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

g4vk_icd_file_name = libname_prefix + 'vulkan_intel_gen4.' + libname_suffix

intel_gen4_icd = custom_target(
  'intel_gen4_icd',
  input : [vk_icd_gen, vk_api_xml],
  output : 'intel_gen4_icd.' + vulkan_manifest_suffix,
  command : [
    prog_python, '@INPUT0@',
    '--api-version', '1.1', '--xml', '@INPUT1@',
    '--sizeof-pointer', sizeof_pointer,
    '--icd-lib-path', vulkan_icd_lib_path,
    '--icd-filename', g4vk_icd_file_name,
    '--out', '@OUTPUT@',
  ],
  build_by_default : true,
  install_dir : with_vulkan_icd_dir,
  install_tag : 'runtime',
  install : true,
)

_g4vk_dev_icdname = 'intel_gen4_devenv_icd.@0@.json'.format(host_machine.cpu())
_g4vk_dev_icd = custom_target(
  'intel_gen4_devenv_icd',
  input : [vk_icd_gen, vk_api_xml],
  output : _g4vk_dev_icdname,
  command : [
    prog_python, '@INPUT0@',
    '--api-version', '1.1', '--xml', '@INPUT1@',
    '--sizeof-pointer', sizeof_pointer,
    '--icd-lib-path', meson.current_build_dir(),
    '--icd-filename', g4vk_icd_file_name,
    '--out', '@OUTPUT@',
  ],
  build_by_default : true,
)

devenv.append('VK_DRIVER_FILES', _g4vk_dev_icd.full_path())

g4vk_files = files(
  'g4vk_bo.c',
  'g4vk_bo.h',
  'g4vk_cmd_buffer.c',
  'g4vk_cmd_draw.c',
  'g4vk_compute.c',
  'g4vk_descriptor_set.c',
  'g4vk_device.c',
  'g4vk_draw_cache.h',
  'g4vk_formats.c',
  'g4vk_genX.h',
  'g4vk_image.c',
  'g4vk_memory.c',
  'g4vk_nir_flatten.c',
  'g4vk_nir_lower.c',
  'g4vk_nir_msaa.c',
  'g4vk_nir_tex.c',
  'g4vk_objects.c',
  'g4vk_prog_key.c',
  'g4vk_prog_key.h',
  'g4vk_query.c',
  'g4vk_private.h',
  'g4vk_queue.c',
  'g4vk_shader.c',
  'g4vk_stats.c',
  'g4vk_stats.h',
  'g4vk_wsi.c',
)

g4vk_deps = [
  dep_libdrm,
  dep_thread,
  dep_dl,
  dep_m,
  dep_valgrind,
  idep_genxml,
  idep_intel_dev,
  idep_libintel_common,
  idep_intel_decoder_elk,
  idep_intel_compiler_elk,
  idep_nir,
  idep_mesautil,
  idep_vulkan_util,
  idep_vulkan_runtime,
  idep_vulkan_wsi,
  driver_llvmpipe,
]

if with_platform_x11
  g4vk_deps += dep_xcb_dri3
endif

# Per-generation code, compiled once per GFX_VERx10 (pattern of hasvk's
# libanv_per_hw_ver_libs).  Only Gen4.5 is built.
g4vk_per_hw_ver_libs = []
foreach _gfx_ver : ['45']
  g4vk_per_hw_ver_libs += static_library(
    'g4vk_per_hw_ver@0@'.format(_gfx_ver),
    [files('genX_cmd_buffer.c', 'genX_draw.c', 'genX_draw_bindings.c',
           'genX_draw_emit.c', 'genX_draw_programs.c', 'genX_draw_state.c',
           'genX_draw_ubo.c', 'genX_draw_workarounds.c', 'genX_meta.c',
           'genX_blt.c', 'genX_draw.h', 'genX_draw_internal.h', 'genX_emit.h',
           'g4vk_capture.c', 'sim/g4sim_capture_format.h'),
     g4vk_entrypoints[0]],
    include_directories : [inc_include, inc_src, inc_intel],
    c_args : [no_override_init_args, '-DGFX_VERx10=@0@'.format(_gfx_ver)],
    gnu_symbol_visibility : 'hidden',
    # Headers only: the libraries are linked once, into the driver.
    dependencies : [
      dep_libdrm, dep_valgrind, idep_genxml, idep_intel_dev_wa,
      idep_intel_dev_info_gen, idep_mesautil, idep_nir_headers,
      idep_vulkan_util_headers, idep_vulkan_runtime_headers,
      idep_vulkan_wsi_headers,
    ],
  )
endforeach

libvulkan_intel_gen4 = shared_library(
  'vulkan_intel_gen4',
  [g4vk_files, g4vk_entrypoints, g4vk_stubs, sha1_h],
  include_directories : [inc_include, inc_src, inc_intel, inc_gallium,
                         inc_gallium_aux, inc_gallium_drivers,
                         inc_gallium_winsys],
  link_with : [libisl, libgallium, libws_null],
  link_whole : g4vk_per_hw_ver_libs,
  dependencies : g4vk_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  link_args : [vulkan_icd_link_args, ld_args_build_id,
               ld_args_bsymbolic, ld_args_gc_sections],
  link_depends : vulkan_icd_link_depends,
  install : true,
)

if with_symbols_check
  test(
    'intel_gen4 symbols check',
    symbols_check,
    args : [
      '--lib', libvulkan_intel_gen4,
      '--symbols-file', vulkan_icd_symbols,
      symbols_check_args,
    ],
    suite : ['intel'],
  )
endif

# The EU simulator (host tool; neither linked into the driver nor
# installed, see sim/meson.build).
subdir('sim')

# Host-side tools; nothing below is linked into the driver.
subdir('validate')
