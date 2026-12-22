# g4sim tests, file grammar and package contract

The design is `docs/design/eu-simulator.md`; this file fixes what the
parallel work packages P1-P4 (and later P5-P9) code against: who owns which
file, the `.g4t` test-file grammar, fixtures, results, the driver-side
switches and how to build. The C contract is in `../g4sim.h`,
`../g4sim_private.h`, `../g4sim_capture_format.h`, `../g4sim_checks.def` and
`../g4sim_quirks.def`. A change to any of these that existing code or tests
must follow bumps `G4SIM_VERSION_MAJOR` and needs a ruling from the lead
before it is merged.

## 1. Packages

Each file has exactly one writer. A package may read every header, call
every function listed as "may call", and add `static` helpers to its own
files; it does not edit another package's files. Missing functionality in
another package's area is reported to the lead, not patched around.

| Pkg | Files it owns (paths under `driver/src/intel/vulkan_gen4/`) | Implements | May call |
|---|---|---|---|
| P0 | `sim/g4sim.h`, `sim/g4sim_private.h`, `sim/g4sim_capture_format.h`, `sim/g4sim_checks.def`, `sim/g4sim_quirks.def`, `sim/meson.build`, `sim/g4sim_util.c`, `sim/g4sim_testfile.c`, `sim/g4sim_main.c` (P5 may extend), `sim/tests/README.md`, the `subdir('sim')` line in `meson.build` | `g4_status_name`, `g4_stage_name`, `g4_devinfo_init_g4x`, `g4t_*`, `main` (dispatch, `--version`, `selftest`) | elk, libintel_dev |
| P1 decode + interpreter | `sim/g4sim_decode.c`, `sim/g4sim_region.c`, `sim/g4sim_alu.c`, `sim/g4sim_mask.c`, `sim/g4sim_exec.c`, `sim/g4sim_eutest.c`, `sim/tests/eu/*` for opcodes, regions, types, flow control, compression | `g4_kernel_decode`, `g4_kernel_finish`, `g4_kernel_insn_at`, `g4_env_init`, `g4_thread_init`, `g4_thread_run`, `g4_disasm_insn`, all of `g4sim_private.h` section 1, `g4sim_cmd_eu` | elk (`elk_inst_*`, `elk_uncompact_instruction`, `elk_disassemble_inst`, `elk_opcode_desc`), section 2 hooks (`g4_chk_*`), `g4_report`, `g4_sf_math`, `g4_sf_dp_*`, `g4_sf_urb` through `env->sfid`, `g4_quirk_get`, `g4t_*` |
| P2 checkers, quirks, math, lint | `sim/g4sim_p2.h` (helpers shared by the P2 files, not a contract), `sim/g4sim_check.c`, `sim/g4sim_quirks.c`, `sim/g4sim_sf_math.c`, `sim/g4sim_lint.c`, `sim/g4sim_p2_test.c` (unit tests, `g4sim_p2_test`), `sim/tests/eu/*` for math and checkers | `g4_check_info`, `g4_check_from_name`, `g4_report`, `g4_allow_parse`, `g4_report_to_stderr`, `g4_quirk*`, `g4_sf_math`, `g4_lint_kernel`, `g4_lint_depth_scan`, section 2 of `g4sim_private.h`, `g4sim_cmd_lint`, `g4sim_cmd_checks`, `g4sim_cmd_quirks` | elk (`elk_validate_instructions`, accessors), `g4_kernel_*` (P1; until P1 lands, unit tests build `struct g4_kernel`/`g4_insn` by hand), `g4c_*` (P3) in `g4sim_cmd_lint` |
| P3 capture hook | `g4vk_capture.c` (new, driver), the `G4VK_DEBUG` additions in `g4vk_stats.[ch]`, the one call in `genX_draw_emit.c`, its declaration in `g4vk_private.h`, `meson.build` file list entry for `g4vk_capture.c`, `sim/g4sim_capture_read.c` | the writer of `g4sim_capture_format.h`, `g4c_*` (section 3), `g4sim_cmd_info` | `g4sim_capture_format.h` only, from the driver (never `g4sim.h`); in the reader: `g4_kernel_decode`, `g4_disasm_insn` (P1) with a fallback to `elk_disassemble_with_labels` while P1 is a stub |
| P4 runner + corpus tooling | `sim/g4sim_vkrun.c`, `sim/run-corpus.py`, `sim/gen-corpus.py`, `toolchain/simtest.sh`, `toolchain/shim-gate.sh`, the `simtest`/`shim-gate` actions in `toolchain/run.ps1`, the `build-mesa.sh` changes (section 8) | `g4sim_vkrun` (writes `.g4i`, section 7 of `g4sim_private.h`), the corpus driver | `g4t_*`, the `g4sim` program (as a subprocess) |
| P5 shared functions + payload + replay | `sim/g4sim_p5.h` (structures shared by the P5 files, not a contract), `sim/g4sim_sf_dp.c`, `sim/g4sim_sf_urb.c`, `sim/g4sim_payload.c`, `sim/g4sim_setup.c`, `sim/g4sim_rast.c`, `sim/g4sim_replay.c`, extensions of `sim/g4sim_main.c` | `g4_sf_dp_write`, `g4_sf_dp_read` (scratch), `g4_sf_urb`, section 4, `g4sim_cmd_replay`, `g4sim_cmd_cmp` | everything above |
| P6-P9 | as in design section 7.5 | | |

Rules every package follows:

- A driver change builds with zero warnings in `vulkan_gen4`, including
  `sim/`. The simulator is built with the driver (not installed, not linked
  into `libvulkan_intel_gen4.so`).
- Text in files and commit messages is impersonal; commit subjects are
  `g4vk: sim: <what>`.
- A function that is not written yet returns `G4_ERR_STUB`; a subcommand
  that is not written prints `g4sim <cmd>: not implemented (P<n>)` and exits
  with status 3.
- Every `[PRM-recon]` item of the design is cross-checked against elk's
  definitions before it is coded; where the design and elk disagree, elk is
  what has run on the hardware (design section "Corrections").

## 2. File syntax (all `.g4t` files)

Parsed by `g4t_parse_file()` (`g4sim_testfile.c`); `g4sim selftest` covers
the rules below.

- UTF-8 text, LF line endings (a CR before LF is ignored).
- A line whose first non-blank character is `#` is a comment, except inside
  a block. There are no end-of-line comments: `#` after a value is part of
  the value.
- Blank lines outside blocks are ignored.
- An entry starts in column 0: `key: value` or `key[qualifier]: value`.
  `key` is made of `a-z 0-9 - _ .`; the qualifier is any text without `]`.
  The value is the rest of the line, with blanks around it removed (it may
  be empty).
- A value that is exactly `|` starts a block: every following line that is
  blank or starts with a blank belongs to it; the first non-blank line in
  column 0 ends it. The indentation of the first non-blank block line is
  removed from every block line (a line indented less is an error); blank
  lines inside the block are kept, trailing blank lines dropped; the value
  is the lines joined with `\n`, ending in `\n`.
- An indented line outside a block is an error. Keys may repeat; order is
  kept.

Common keys, every kind:

| Key | Required | Meaning |
|---|---|---|
| `name` | yes | unique test name; results and the baseline use it |
| `kind` | yes | `eu`, `shader` or `capture` |
| `origin` | yes | where the expected behaviour comes from: PRM volume, section and text lines, a `driver/STATUS.md` entry, a bug in `docs/research/08`, or `elk tests/gen4.5/<file>` |
| `quirks` | no | quirk spec applied to every run (`+name,-name`, `g4_quirks_parse`) |
| `allow` | no, repeats | `ID` or `ID@ip=0x<hex>`: checker event not counted (`g4_allow_parse`) |
| `skip` | no | reason; the test is reported `Skip` and not run |
| `expect` | yes, repeats | kind-specific, below |

A qualifier on `expect` names a quirk spec: `expect[+flag_write_all]: ...`
applies to an extra run with that spec applied on top of `quirks`. All
expectations with the same qualifier belong to one run; unqualified ones
to the base run.

## 3. `kind: eu` - instruction-level tests (`tests/eu/`, runner: `g4sim eu`, P1)

The runner assembles the kernel with `elk_asm -g g4x -t bin` (path from
`--elk-asm`, default `<build>/src/intel/compiler/elk/elk_asm`), compacts it
in-process with `elk_compact_instructions()` as the driver's generators do
(unless `compact: no`), decodes it, builds a thread from the `set` entries,
runs it, and compares. elk_asm's own `--compact` is not used: it prints only
as many entries as the program had uncompacted instructions and drops the
tail when a `nenop` pad is inserted. The runner appends one `nop` to every
program, because elk's compactor reads the compaction count of a jump target
and a target just past the last instruction would lie outside its table.
IPs in expectations (`check ID@ip=`) are those of the compacted program.

| Key | Default | Meaning |
|---|---|---|
| `asm` | - | block of elk_asm source for g4x (`tests/gen4.5/*.asm` syntax: `{ align1 }` options, flow control with explicit `Jump: N Pop: M` counts in 16-byte units; no labels on Gen4; `//` and `/* */` comments) |
| `asm-file` | - | instead of `asm`: a file next to the test |
| `compact` | `yes` | assemble with `--compact` (what the driver ships) |
| `stage` | `fs` | `vs`, `fs`, `clip`, `sf`: names the stage in reports |
| `simd` | `8` | dispatch width; sets the default `dmask` |
| `dmask` | `0x00ff` (simd 8), `0xffff` (simd 16) | dispatch mask (initial AMask, sr0.1) |
| `fp` | `ieee` | `ieee` or `alt` (cr0.0 bit 0) |
| `spf` | `0` | single program flow (cr0.0 bit 2) |
| `grf-count` | `128` | GRF registers granted (GRF_RANGE) |
| `step-limit` | `10000` | step budget (HANG) |
| `end` | `fallthrough` | `fallthrough`: running past the last instruction ends the thread like an EOT without the EOT checks; `eot`: the kernel must end with an EOT send (NO_EOT otherwise) |
| `fill` | none | 32-bit pattern written to every GRF byte not set (contents only; still undefined) |
| `set` | - | repeats: initial register contents, marked defined (syntax below) |

Register syntax (`set`, `expect`):

```
reg     := grf | mrf | arf
grf     := "g" N [ "." SUB ] ":" type          g2:f  g3.4:ud
mrf     := "m" N [ "." SUB ] ":" type
arf     := "f0.0" | "f0.1" | "a0." SUB | "acc0:" type | "acc1:" type
         | "amask" | "imask" | "lmask" | "cmask" | "dmask"
         | "istack" | "lstack" | "imsd" | "lmsd" | "cr0." SUB | "sr0." SUB | "ip"
type    := ub | b | uw | w | ud | d | f   (case-insensitive)
values  := value { "," value }
value   := int | float | "undef" | value "*" N
int     := decimal | "0x" hex             (two's complement for b/w/d)
float   := C float literal | "inf" | "-inf" | "nan"   (type f only)
```

- `SUB` counts elements of the type, as in the assembler (`g2.3:f` is byte
  12). Values are written element by element from there and may continue
  into the following registers (`g2:f = 1.0*16` covers g2 and g3).
- Mask registers, flags, `istack`/`lstack` take one value: a 16-bit channel
  mask, or for `istack`/`lstack` 16 comma-separated counters.
- `undef` in `set` leaves the element undefined; in `expect` it means
  "do not compare".
- `ip` in `expect` is the byte offset where the thread stopped.

Expectations (`expect:`):

| Form | Meaning |
|---|---|
| `<reg> = <values>` | exact comparison (floats bit-exact; `-0.0` and `0.0` differ) |
| `<reg> ~ <values> tol=<rel X \| abs X \| ulp N>` | float comparison with tolerance |
| `defined <reg>` / `undefined <reg>` | shadow state of the bytes (P2 tests) |
| `status <S>` | `OK` (default), `HANG`, `NO_EOT`, `UNIMPLEMENTED`, `CHECK` |
| `check <ID>[@ip=0x<hex>] [count=N]` | the checker fired (at that IP, N times) |
| `no-check` | no checker fired other than allowed ones |
| `send[<i>] <field>=<v> ...` | the i-th SEND executed: `sfid=`, `mlen=`, `rlen=`, `desc=`, `eot` |
| `send[<i>].m<K>:<type> = <values>` | payload register K of that message (m(n+K)) |

SENDs to the math function run through `g4_sf_math`. SENDs to every other
SFID are recorded by the runner and not executed: their response registers
are written with zeros and marked defined.

## 4. `kind: shader` - one draw from GLSL (`tests/shaders/`, `tests/bugs/`, `tests/gen/`; runner: `run-corpus.py` + `g4sim_vkrun`, P4)

| Key | Default | Meaning |
|---|---|---|
| `target` | - | `<W>x<H> <format>`, the format as the VkFormat name in lower case without `VK_FORMAT_` (`32x32 r32g32b32a32_sfloat`) |
| `vs` | `fullscreen` | `fullscreen` (two triangles covering the target, position only) or a GLSL block |
| `fs` | - | GLSL block (`#version 450`), compiled with the image's `glslangValidator -V` |
| `vs-spvasm`, `fs-spvasm` | - | instead of GLSL: SPIR-V assembly for `spirv-as` |
| `push` | none | repeats: `<f32\|i32\|u32> v1 v2 ...`, appended in order from push-constant offset 0, 4 bytes per value |
| `simd` | `both` | `8`, `16` or `both` (`both` adds the SIMD_MISMATCH differential) |
| `samples` | `1` | `1` or `4`: a 4-sample colour attachment resolved into the target (float or normalized formats). The replay draws the driver's 2W x 2H surface and writes its 2x2 average, so both images are the resolved target |
| `step-limit` | `1000000` | step budget per thread for `g4sim replay` (HANG); raised only for shaders that run long loops by design |
| `tolerance` | `exact` for integer targets, `unorm 1` for UNORM, `rel 2^-18` for float | `exact`, `unorm N` (LSBs), `abs X`, `rel X`, `ulp N` |
| `probe` | none | repeats: `x,y = r,g,b,a`; absolute expectation for one pixel, checked against lavapipe and the simulator |
| `expect` | - | `pass`, `fail` (image differs from lavapipe), `check <ID>`, `status <S>` |
| `expect-with` | none | repeats: `<VAR>=<value>[,<VAR>=<value>] -> <expect form>`: an extra run with those environment variables for the driver (typically `G4VK_DEBUG=nofpowlower`) |

Example: `tests/bugs/math-scalar-pow.g4t`.

## 5. `kind: capture` - fixtures (`tests/bugs/`; runner: `run-corpus.py` + `g4sim lint`/`g4sim replay`)

Regression fixtures for kernels the normal build no longer produces
(decision 1 of the owner's rulings): stored as **elk_asm text** where the
assembler round-trips the kernel, otherwise as a **small binary `.g4c`**.

| Key | Meaning |
|---|---|
| `capture` | a `.g4c` file next to the test; replayed unless `lint-only` |
| `vs-asm`, `fs8-asm`, `fs16-asm` | blocks of elk_asm text (`*-asm-file` for a file). With `capture`: replaces that program of the captured stage (the FS buffer is rebuilt as the SIMD8 program, `nop` padding to a multiple of 64 bytes, the SIMD16 program; `prog_offset_16` follows). Without `capture`: the kernel is linted only |
| `lint-only` | `yes`: run `g4sim lint` only (tier 0) |
| `built-from` | **mandatory**: Mesa commit, driver artifact name (`x200-mesa-...-g4vk-<hash>`), patch state (e.g. "without driver/patches/0002"), `G4VK_DEBUG`, the program or dEQP case, shim or hardware |
| `round-trip` | for asm fixtures, mandatory: the command that showed that `elk_disasm` output re-assembles to the captured bytes, and the date |
| `regenerate` | block: the recipe to produce the fixture again (experiment build, command line) |

`expect` takes the forms of `kind: eu` (`check`, `no-check`, `status`)
plus `pass`/`fail` for a replay.

Round-trip check for an asm fixture: disassemble the captured kernel
(`g4sim info`, or `elk_disasm` on the bytes), assemble the text with
`elk_asm -g g4x -t bin --compact`, and compare with the captured bytes; only
on identity is the text stored instead of the `.g4c`.

Example: `tests/bugs/m14-mixed-pulls.g4t`.

## 6. Results and baseline

`run-corpus.py` writes one line per test to `results.csv`:
`name,status,checker,detail`, status one of `Pass`, `Fail` (image
mismatch), `Check` (a checker of severity ERROR fired), `Hang`,
`Unimplemented`, `CompileFail`, `Skip` (deqp-runner vocabulary). An
expected non-pass is listed in `driver/ci/g4sim-fails.txt`, one
`<name>,<Status>` per line with a `#` comment line above giving the reason,
as in `driver/ci/g4vk-gm45-fails.txt`. A `Stub` result (any `G4_ERR_STUB` or
exit status 3) counts as `Unimplemented`.

`g4sim` exit status: 0 pass, 1 a test failed or a checker fired, 2 usage or
input error, 3 not implemented.

## 7. Driver-side switches

`G4VK_DEBUG` bits 0, 2 and 8 are taken (`nostatecache`, `forcereloc`,
`linearscanout`), 1 and 3 reserved (`noprogcache` and `nobindcache` of
earlier builds, since retired). Reserved for
the simulator (decision 3: ordinary bits in the shipped driver), added by
P3 to `g4vk_stats.[ch]`:

| Bit | Name | Effect |
|---|---|---|
| 9 | `capture` | write a `.g4c` per draw (`g4sim_capture_format.h`: `G4VK_CAPTURE_DIR`, `_MAX`, `_FILTER`, `_NOTE`, `_MAX_BYTES`); off, the hook costs one predictable branch |
| 10 | `noidivlower` | skip both `nir_lower_idiv` calls (`g4vk_shader.c`, `g4vk_nir_tex.c`); experiment switch, listed in STATUS as such |
| 11 | `nofpowlower` | leave `lower_fpow` false; experiment switch |

## 8. Build

The worktree's own `toolchain\run.ps1` mounts the worktree's `driver\` and
`toolchain\` and writes the tarball to the worktree's `artifacts\`; the
Mesa source (`/work/src/mesa`, the pinned commit), the build directory
(`/work/build/mesa-core2`) and ccache live in the `x200-work` volume and are
shared by every checkout, so switching trees only rebuilds what differs.
One container at a time: check `docker ps` first and wait while another
`x200-toolchain` container runs.

```powershell
docker ps
.\toolchain\run.ps1 -Action mesa       # 6 GiB cap, 3 jobs (run.ps1 -Memory, common.sh)
.\toolchain\run.ps1 -Action shell -ScriptArgs '/work/build/mesa-core2/src/intel/vulkan_gen4/sim/g4sim selftest'
```

`build-mesa.sh` changes owned by P4 (decision 2): exclude `sim/` from the
driver hash so that simulator-only changes do not rename driver builds,
**except** `sim/g4sim_capture_format.h`, which the driver's capture hook
compiles in:

```sh
DRIVER_SHA="$(cd "$DRIVER" && find . -type f ! -name STATUS.md \
                \( ! -path './src/intel/vulkan_gen4/sim/*' \
                   -o -path './src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
                -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-12)"
```

plus `--skip-patches` (build without `driver/patches/*.patch`, for the
experiment builds of fixtures, into a separate `--build` directory).
