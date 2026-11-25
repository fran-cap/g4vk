# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# g4sim: host-side simulator of the Gen4.5 EU (docs/design/eu-simulator.md).
# Entered from the driver's meson.build (subdir('sim'), after the driver
# library).  Nothing here is linked into libvulkan_intel_gen4.so or
# installed: the targets are built with the driver (so that they stay
# warning-free) and used from the build directory.
#
# File ownership per work package: tests/README.md, "Packages".  A package
# adds files only to its own list entry below.

g4sim_files = files(
  # P0 interfaces
  'g4sim.h',
  'g4sim_private.h',
  'g4sim_capture_format.h',
  'g4sim_util.c',
  'g4sim_testfile.c',
  # P1 decode + interpreter
  'g4sim_decode.c',
  'g4sim_region.c',
  'g4sim_alu.c',
  'g4sim_mask.c',
  'g4sim_exec.c',
  'g4sim_eutest.c',
  # P2 checkers, quirks, math, lint
  'g4sim_p2.h',
  'g4sim_check.c',
  'g4sim_quirks.c',
  'g4sim_sf_math.c',
  'g4sim_lint.c',
  # P3 capture reader
  'g4sim_capture_read.c',
  # P5 shared functions, payload, replay
  'g4sim_p5.h',
  'g4sim_sf_dp.c',
  'g4sim_sf_urb.c',
  'g4sim_payload.c',
  'g4sim_setup.c',
  'g4sim_rast.c',
  'g4sim_replay.c',
)

g4sim_deps = [idep_mesautil, idep_intel_dev, idep_intel_compiler_elk,
              dep_thread, dep_m]

libg4sim = static_library(
  'g4sim',
  g4sim_files,
  include_directories : [inc_include, inc_src, inc_intel],
  dependencies : g4sim_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  install : false,
)

g4sim = executable(
  'g4sim',
  'g4sim_main.c',
  include_directories : [inc_include, inc_src, inc_intel],
  link_with : [libg4sim, libintel_common],
  dependencies : g4sim_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  install : false,
)

# P4: Vulkan headers come from inc_include; the ICD is dlopen'ed.
g4sim_vkrun = executable(
  'g4sim_vkrun',
  'g4sim_vkrun.c',
  include_directories : [inc_include, inc_src, inc_intel],
  link_with : [libg4sim, libintel_common],
  dependencies : g4sim_deps + [dep_dl],
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  install : false,
)

g4sim_example_tests = files(
  'tests/eu/add-float.g4t',
  'tests/eu/math-scalar-group.g4t',
  'tests/bugs/math-scalar-pow.g4t',
  'tests/bugs/m14-mixed-pulls.g4t',
)

if with_tests
  test('g4sim selftest', g4sim, args : ['selftest', g4sim_example_tests],
       suite : ['g4sim'])
endif

# P2: unit tests of the checkers, quirks, math function and lint (they do
# not need the interpreter), and the syntax of P2's tests/eu files (run by
# "g4sim eu", P1).  The program is always built so that it stays
# warning-free.
g4sim_p2_test = executable(
  'g4sim_p2_test',
  'g4sim_p2_test.c',
  include_directories : [inc_include, inc_src, inc_intel],
  link_with : [libg4sim, libintel_common],
  dependencies : g4sim_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  install : false,
)

g4sim_p2_eu_tests = files(
  'tests/eu/math-functions.g4t',
  'tests/eu/math-int-div.g4t',
  'tests/eu/math-scalar-idiv.g4t',
  'tests/eu/math-simd16.g4t',
  'tests/eu/check-mrf-clobber.g4t',
  'tests/eu/check-mrf-header-idiom.g4t',
  'tests/eu/check-cmp-high-bits.g4t',
  'tests/eu/check-uninit.g4t',
  'tests/eu/check-cmp-and-resolve.g4t',
  'tests/eu/check-rt-write-enables.g4t',
)

if with_tests
  test('g4sim p2 unit', g4sim_p2_test, suite : ['g4sim'])
  test('g4sim p2 test files', g4sim, args : ['selftest', g4sim_p2_eu_tests],
       suite : ['g4sim'])
endif

# P1: the instruction-level tests (every tests/eu file, P2's included) and
# the decode cross-check over elk's gen4.5 assembler tests, both run by
# "g4sim eu" with the elk_asm built here.
g4sim_p1_eu_tests = files(
  'tests/eu/add-float-mods.g4t',
  'tests/eu/add-float.g4t',
  'tests/eu/add-int-sat.g4t',
  'tests/eu/align16-swizzle.g4t',
  'tests/eu/avg-lzd.g4t',
  'tests/eu/check-cmp-and-resolve.g4t',
  'tests/eu/check-cmp-high-bits.g4t',
  'tests/eu/check-mrf-clobber.g4t',
  'tests/eu/check-mrf-header-idiom.g4t',
  'tests/eu/check-rt-write-enables.g4t',
  'tests/eu/check-uninit.g4t',
  'tests/eu/cmod-alu.g4t',
  'tests/eu/cmp-float-nan.g4t',
  'tests/eu/cmp-int.g4t',
  'tests/eu/dp.g4t',
  'tests/eu/flow-halt-hang.g4t',
  'tests/eu/flow-halt.g4t',
  'tests/eu/flow-if-else.g4t',
  'tests/eu/flow-if-uniform.g4t',
  'tests/eu/flow-iff.g4t',
  'tests/eu/flow-jmpi.g4t',
  'tests/eu/flow-loop-break.g4t',
  'tests/eu/flow-loop-cont.g4t',
  'tests/eu/flow-nest-iff-16.g4t',
  'tests/eu/flow-nest-iff-17.g4t',
  'tests/eu/flow-nest-loop-8.g4t',
  'tests/eu/flow-nest-loop-9.g4t',
  'tests/eu/flow-spf-add-ip.g4t',
  'tests/eu/fp-alt.g4t',
  'tests/eu/fp-ieee-denorm.g4t',
  'tests/eu/fp-round-quirk.g4t',
  'tests/eu/frc-rnd.g4t',
  'tests/eu/indirect.g4t',
  'tests/eu/line-pln.g4t',
  'tests/eu/logic-shift.g4t',
  'tests/eu/math-functions.g4t',
  'tests/eu/math-int-div.g4t',
  'tests/eu/math-scalar-group.g4t',
  'tests/eu/math-scalar-idiv.g4t',
  'tests/eu/math-simd16.g4t',
  'tests/eu/mov-convert.g4t',
  'tests/eu/mov-imm-vector.g4t',
  'tests/eu/mul-mach.g4t',
  'tests/eu/mul-types.g4t',
  'tests/eu/pred-align1.g4t',
  'tests/eu/pred-align16.g4t',
  'tests/eu/sechalf.g4t',
  'tests/eu/sel.g4t',
  'tests/eu/send-implied-move-emask.g4t',
  'tests/eu/send-implied-move-whole.g4t',
  'tests/eu/send-implied-move.g4t',
  'tests/eu/simd16-compr.g4t',
  'tests/eu/unimplemented.g4t',
)

g4sim_p1_decode_tests = []
foreach t : ['add', 'and', 'asr', 'break', 'cmp', 'cont', 'do', 'dp2', 'dp3',
             'dp4', 'dph', 'else', 'endif', 'frc', 'if', 'iff', 'jmpi', 'mach',
             'mov', 'mul', 'not', 'or', 'pln', 'rndd', 'sel', 'send', 'shl',
             'shr', 'while', 'xor']
  g4sim_p1_decode_tests += files('../../compiler/elk/tests/gen4.5/' + t + '.asm')
endforeach

if with_tests and with_intel_tools
  test('g4sim eu', g4sim,
       args : ['eu', '--elk-asm', elk_asm_tool, g4sim_p1_eu_tests],
       suite : ['g4sim'])
  test('g4sim eu decode', g4sim,
       args : ['eu', '--elk-asm', elk_asm_tool, '--decode', g4sim_p1_decode_tests],
       suite : ['g4sim'])
endif
