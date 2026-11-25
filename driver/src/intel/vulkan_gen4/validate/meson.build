# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# g4val: host-side command-stream validator for g4vk
# (docs/design/batch-validator.md).  Nothing here is linked into
# libvulkan_intel_gen4.so.
#
# Owners: P0 this file and the library skeleton; P1 shim/; P2 walk and
# resolve; P3 order/cmd/abi rules; P4 unit/surf/blt rules; P5 record/diff.
# New sources are added to the list of the owning package only.

g4val_c_args = [no_override_init_args]

# The .def files are #included (not listed: meson has no compiler for them).
libg4val_files = files(
  # P0
  'g4val.h',
  'g4val_annotation.h',
  'g4val_capture.c',
  'g4val_capture.h',
  'g4val_print.c',
  'g4val_priv.h',
  'g4val_report.c',
  'g4val_rules.c',
  'g4val_spec.c',
  'g4val_spec.h',
  # P2
  'g4val_walk.c',
  'g4val_resolve.c',
  # P3
  'g4val_rules_order.c',
  'g4val_rules_cmd.c',
  'g4val_rules_abi.c',
  # P4
  'g4val_rules_unit.c',
  'g4val_rules_surf.c',
  'g4val_rules_blt.c',
  'g4val_rules_p4.h',
  # P5
  'g4val_record.c',
  'g4val_record.h',
  'g4val_diff.c',
)

libg4val = static_library(
  'g4val',
  libg4val_files,
  include_directories : [inc_include, inc_src, inc_intel],
  c_args : g4val_c_args,
  gnu_symbol_visibility : 'hidden',
  dependencies : [idep_intel_decoder, idep_intel_dev, idep_genxml,
                  idep_mesautil, dep_libdrm, dep_zstd],
  build_by_default : true,
)

idep_g4val = declare_dependency(
  # intel_decoder.c prints surface formats through isl.
  link_with : [libg4val, libisl],
  include_directories : include_directories('.'),
  dependencies : [idep_intel_decoder, idep_intel_dev, idep_mesautil,
                  dep_zstd],
)

subdir('shim')

g4vk_batchcheck = executable(
  'g4vk-batchcheck',
  files('tool/g4vk_batchcheck.c'),
  include_directories : [inc_include, inc_src, inc_intel],
  c_args : g4val_c_args,
  dependencies : [idep_g4val],
  install : true,
)

if with_tests
  # Golden-execbuf builder: packs with genX_pack.h for Gen4.5.
  libg4val_test = static_library(
    'g4val_test',
    files('tests/g4t_builder.c', 'tests/g4t_builder.h'),
    include_directories : [inc_include, inc_src, inc_intel],
    c_args : [g4val_c_args, '-DGFX_VERx10=45'],
    dependencies : [idep_g4val, idep_genxml, dep_libdrm],
  )
  idep_g4val_test = declare_dependency(
    link_with : libg4val_test,
    dependencies : [idep_g4val],
  )

  foreach t : ['capture', 'spec', 'golden']
    _exe = executable(
      'g4val-test-' + t,
      files('tests/test_' + t + '.c'),
      include_directories : [inc_include, inc_src, inc_intel],
      c_args : g4val_c_args,
      dependencies : [idep_g4val_test],
    )
    set_variable('g4val_test_' + t, _exe)
    test('g4val-' + t, _exe, suite : ['g4val'],
         workdir : meson.current_build_dir())
  endforeach

  test('g4val-selftest', g4vk_batchcheck, args : ['selftest'],
       suite : ['g4val'])
  test('g4val-rules-list', g4vk_batchcheck, args : ['rules'],
       suite : ['g4val'])

  # The golden execbuf as a file, printed by the tool.
  g4val_golden_g4x = custom_target(
    'g4val-golden.g4x',
    output : 'g4val-golden.g4x',
    command : [g4val_test_golden, '--write', '@OUTPUT@'],
    build_by_default : true,
  )
  test('g4val-print-golden', g4vk_batchcheck,
       args : ['print', '--fields', '--objects', g4val_golden_g4x],
       depends : g4val_golden_g4x,
       suite : ['g4val'])

  # Rule mutation tests: P3 and P4 add lines to tests/rules/rule_tests.def
  # and functions to their file; a case of a rule still STUB prints "stub"
  # and does not fail.
  test('g4val-rules', executable(
         'g4val-rules',
         files('tests/rules/rules_main.c', 'tests/rules/rules_p2.c',
               'tests/rules/rules_p3.c', 'tests/rules/rules_p4.c',
               'tests/rules/g4t_rules.h'),
         include_directories : [inc_include, inc_src, inc_intel],
         c_args : g4val_c_args,
         dependencies : [idep_g4val_test],
       ),
       suite : ['g4val'])

  # P3: valid variants of the golden execbuf give no finding, WARN included.
  test('g4val-rules-p3-clean', executable(
         'g4val-rules-p3-clean',
         files('tests/rules/rules_p3_clean.c', 'tests/rules/rules_p3.c',
               'tests/rules/rules_p3.h'),
         include_directories : [inc_include, inc_src, inc_intel],
         c_args : g4val_c_args,
         dependencies : [idep_g4val_test],
       ),
       suite : ['g4val'])

  # P1: the shim's ioctl model, driven through ioctl() with the shim
  # preloaded; captures go to the build directory and are printed with
  # g4vk-batchcheck.
  if with_tools.contains('drm-shim')
    test('g4val-shim', executable(
           'g4val-test-shim',
           files('tests/shim/test_shim.c'),
           include_directories : [inc_include, inc_src, inc_intel],
           c_args : g4val_c_args,
           dependencies : [idep_g4val, dep_dl],
         ),
         args : [meson.current_build_dir() / 'shim-captures', g4vk_batchcheck],
         env : {
           'LD_PRELOAD' : libg4vk_val_drm_shim.full_path(),
           'INTEL_STUB_GPU_PLATFORM' : 'g4x',
           'G4VAL_MOVE' : 'none',
           'G4VAL_CAPTURE' : meson.current_build_dir() / 'shim-captures',
           'G4VAL_CAPTURE_ALL' : '1',
           'G4VAL_VERBOSE' : '1',
         },
         depends : [libg4vk_val_drm_shim, g4vk_batchcheck],
         suite : ['g4val'])
  endif

  # P2: walker, state tracker, resolver; the tool checks the golden file.
  test('g4val-walk', executable(
         'g4val-test-walk',
         files('tests/test_walk.c'),
         include_directories : [inc_include, inc_src, inc_intel],
         c_args : g4val_c_args,
         dependencies : [idep_g4val_test],
       ),
       suite : ['g4val'])
  test('g4val-check-golden', g4vk_batchcheck,
       args : ['check', g4val_golden_g4x],
       depends : g4val_golden_g4x,
       suite : ['g4val'])
  # LD_PRELOAD helper that dumps execbufs under the no-op drm-shim as .g4x
  # (tests/g4t_execdump.c); built for manual runs, not installed.
  shared_module(
    'g4val_execdump',
    files('tests/g4t_execdump.c'),
    include_directories : [inc_include, inc_src, inc_intel],
    c_args : g4val_c_args,
    dependencies : [idep_g4val, dep_dl, dep_thread],
    gnu_symbol_visibility : 'hidden',
  )

  # P5: canonical records and the differential mode on the golden execbuf
  # (tests/diff/test_diff.c), and the tool on two records of the golden
  # file (equal: exit 0).
  test('g4val-diff', executable(
         'g4val-test-diff',
         files('tests/diff/test_diff.c'),
         include_directories : [inc_include, inc_src, inc_intel],
         c_args : g4val_c_args,
         dependencies : [idep_g4val_test],
       ),
       workdir : meson.current_build_dir(),
       suite : ['g4val'])
  g4val_golden_g4rec = custom_target(
    'g4val-golden.g4rec',
    output : 'g4val-golden.g4rec',
    input : g4val_golden_g4x,
    command : [g4vk_batchcheck, 'record', '@OUTPUT@', '@INPUT@'],
    build_by_default : true,
  )
  test('g4val-diff-golden', g4vk_batchcheck,
       args : ['diff', g4val_golden_g4rec, g4val_golden_g4rec],
       depends : g4val_golden_g4rec,
       suite : ['g4val'])
endif
