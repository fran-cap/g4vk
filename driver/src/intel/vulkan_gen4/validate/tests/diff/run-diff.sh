#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Differential mode on real g4vk command streams, in the toolchain container
# (toolchain/run.ps1 -Action shell -ScriptArgs 'bash /driver/src/intel/
# vulkan_gen4/validate/tests/diff/run-diff.sh <phase>...').
#
# Every workload runs twice under the validating drm-shim
# (libg4vk_val_drm_shim.so, G4VAL_MOVE=none, captures kept):
#   A  the driver as built (caches on)
#   B  G4VK_DEBUG=nostatecache,noprogcache,forcereloc,nobindcache
# and the captures of each run are recorded with `g4vk-batchcheck record`
# and compared with `g4vk-batchcheck diff`.  One workload also runs A
# twice (A/A2) as the nondeterminism control.
#
# Phases (in the order given):
#   build          build-mesa.sh --tests into $BUILD, meson test --suite
#                  g4val, warnings of vulkan_gen4 in the build log
#   real           g4bench and dEQP-VK workloads, A/B and A/A2
#   fault N        the driver with tests/diff/faults/N*.patch applied, built
#                  in $FAULT_BUILD (artifacts to a scratch X200_OUT), its
#                  workloads A/B
#   faults N...    fault N for each N (takes the remaining arguments)
#   restore        build-mesa.sh of the clean tree into $BUILD again; prints
#                  the sha256 of libvulkan_intel_gen4.so
#   progs          the program toggle classes A/B, "progs" also A/A2
#   attrib C R     attributes an A/B difference of toggle class C to one
#                  cache, R runs per configuration
#   perf C         toggle class C with G4VK_PERF=1, whole stderr
#   sha            the sha256 of the staged libvulkan_intel_gen4.so
# A fault build installs into the shared stage; real, progs, attrib and
# perf refuse to run until build or restore has replaced it.
# Results: $RES (artifacts/val-p5/ on the host).
set -uo pipefail

BUILD=${BUILD:-/work/build/mesa-core2-g4val}
FAULT_BUILD=${FAULT_BUILD:-/work/build/mesa-core2-g4val-p5fault}
JOBS=${JOBS:-3}
TMP=${TMP_ROOT:-/work/tmp/val-p5}
RES=${RES:-/out/val-p5}
STAGE=/work/stage/mesa-core2/opt/x200-mesa
LIB=$STAGE/lib
ICD=$STAGE/share/vulkan/icd.d/intel_gen4_icd.json
SHIM=$LIB/libg4vk_val_drm_shim.so
DEQP_DIR=/work/stage/cts-core2
DEBUG_B=nostatecache,noprogcache,forcereloc,nobindcache
FAULTS=/driver/src/intel/vulkan_gen4/validate/tests/diff/faults

mkdir -p "$TMP" "$RES"
log() { printf '==> %s\n' "$*" | tee -a "$RES/run.log"; }

# Which driver $STAGE holds: a fault build leaves $STAGED_FAULT behind
# (also when the container is stopped during the fault phase), and the
# phases that measure the clean driver refuse to run on it.
STAGED_FAULT=$TMP/staged-fault
require_clean_stage() {
  if [ -f "$STAGED_FAULT" ]; then
    log "the stage holds the $(cat "$STAGED_FAULT") driver: run build or restore first"
    return 1
  fi
}
CHECK="$BUILD/src/intel/vulkan_gen4/validate/g4vk-batchcheck"

# --- build ----------------------------------------------------------------

build_tree() {   # build_tree <driver dir> <build dir> <log>
  bash /toolchain/build-mesa.sh --march core2 --jobs "$JOBS" --tests \
       --driver "$1" --build "$2" 2>&1 | tee "$3" | grep -E "^==>|warning:|error:|FAILED" | tail -n 60
  return "${PIPESTATUS[0]}"
}

warnings() {     # warnings <log>
  local n
  n=$(grep -E "vulkan_gen4/.*warning:" "$1" | sort -u | tee "$1.warnings" | wc -l)
  log "warnings in vulkan_gen4: $n ($1.warnings)"
}

phase_build() {
  log "build $BUILD"
  if ! build_tree /driver "$BUILD" "$RES/build.log"; then
    log "build FAILED; every error (ninja -k 0):"
    ninja -C "$BUILD" -k 0 -j "$JOBS" 2>&1 | grep -E "error:|warning:|FAILED" | sort -u | head -n 120
    return 1
  fi
  rm -f "$STAGED_FAULT"
  warnings "$RES/build.log"
  log "meson test --suite g4val"
  meson test -C "$BUILD" --no-rebuild --suite g4val --print-errorlogs \
       > "$RES/test-g4val.log" 2>&1
  log "meson test rc=$? ($(grep -E '^Ok:|^Fail:|^Skipped:|^Expected Fail:|^Timeout:' "$RES/test-g4val.log" | tr '\n' ' '))"
  cp "$BUILD/meson-logs/testlog.txt" "$RES/testlog-g4val.txt" 2>/dev/null || true
}

# --- workloads --------------------------------------------------------------

G4BENCH=$TMP/g4bench/g4bench
G4BENCH_BUILT=0
build_g4bench() {   # once per invocation, from /driver/tools/g4bench
  [ "$G4BENCH_BUILT" = 1 ] && return 0
  G4BENCH_BUILT=1
  rm -rf "$TMP/g4bench"
  cp -r /driver/tools/g4bench "$TMP/g4bench"
  # SPIR-V arrays not in the tree yet: generated here, and copied to
  # $RES/gen for committing.
  local h v s
  mkdir -p "$RES/gen"
  for h in fs_flat2:fs_flat2_spv:flat2.frag vs2:vs2_spv:b2.vert vs_ps:vs_ps_spv:bps.vert fs_mrt2:fs_mrt2_spv:mrt2.frag; do
    IFS=: read -r h v s <<< "$h"
    [ -f "$TMP/g4bench/$h.h" ] && continue
    (cd "$TMP/g4bench" && glslangValidator -V --target-env vulkan1.1 --vn "$v" \
        -o "$h.h" "shaders/$s") >> "$RES/glslang.log" 2>&1 &&
      cp "$TMP/g4bench/$h.h" "$RES/gen/"
  done
  if ! bash "$TMP/g4bench/build.sh" > "$RES/g4bench-build.log" 2>&1; then
    local inc
    inc=$(dirname "$(dirname "$(find /work /usr -path '*/vulkan/vulkan.h' 2>/dev/null | head -n1)")")
    VK_INC="$inc" bash "$TMP/g4bench/build.sh" >> "$RES/g4bench-build.log" 2>&1 ||
      { log "g4bench build FAILED (see g4bench-build.log)"; return 1; }
  fi
  log "g4bench built, $(grep -c 'warning:' "$RES/g4bench-build.log") warnings"
}

# run_one <dir> <debug> <cmd...>: one run under the shim, captures in <dir>.
run_one() {
  local dir=$1 dbg=$2; shift 2
  rm -rf "$dir"; mkdir -p "$dir"
  local rc=0
  env LD_PRELOAD="$SHIM" INTEL_STUB_GPU_PLATFORM=g4x \
      VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" LD_LIBRARY_PATH="$LIB" \
      MESA_DEBUG=silent G4VAL_CAPTURE="$dir" G4VAL_MOVE=none \
      G4VAL_CAPTURE_MAXBO=4096 G4VK_DEBUG="$dbg" G4B_WARMUP=0 G4VK_PERF=1 \
      "$@" > "$dir.out" 2>&1 || rc=$?
  local n
  n=$(find "$dir" -name '*.g4x' | wc -l)
  echo "$rc $n"
}

# workload <name> <cmd...>: A, B (and A2 when CONTROL=1), records, diff.
SUMMARY=$RES/summary.txt
workload() {
  local name=$1; shift
  local base=$TMP/w/$name
  mkdir -p "$base"
  local ra rb
  ra=$(run_one "$base/A" "" "$@")
  rb=$(run_one "$base/B" "$DEBUG_B" "$@")
  local na=${ra#* } nb=${rb#* }
  local out=$RES/w/$name
  mkdir -p "$out"
  cp "$base/A.out" "$out/run-A.out" 2>/dev/null
  cp "$base/B.out" "$out/run-B.out" 2>/dev/null
  local hits
  hits=$(grep -ho "signature_hits=[0-9]*\|get_programs=[0-9]*" "$base/A.out" 2>/dev/null | tail -n 2 | tr '\n' ' ')
  rm -f "$base/A.g4rec" "$base/B.g4rec"
  [ "$na" -gt 0 ] && "$CHECK" record --debug "" "$base/A.g4rec" "$base/A" 2> "$out/record-A.log"
  [ "$nb" -gt 0 ] && "$CHECK" record --debug "$DEBUG_B" "$base/B.g4rec" "$base/B" 2> "$out/record-B.log"
  local verdict="-"
  if [ -s "$base/A.g4rec" ] && [ -s "$base/B.g4rec" ]; then
    "$CHECK" diff "$base/A.g4rec" "$base/B.g4rec" --jsonl "$out/diff.jsonl" > "$out/diff.txt" 2>&1
    case $? in 0) verdict=EQUAL ;; 1) verdict=DIFFERENT ;; *) verdict=ERROR ;; esac
  fi
  local ctl=""
  if [ "${CONTROL:-0}" = 1 ]; then
    run_one "$base/A2" "" "$@" > /dev/null
    "$CHECK" record "$base/A2.g4rec" "$base/A2" 2> /dev/null
    "$CHECK" diff "$base/A.g4rec" "$base/A2.g4rec" > "$out/diff-A-A2.txt" 2>&1
    ctl=" A/A2 rc=$?"
  fi
  local line
  line=$(printf '%-44s exit A %s B %s  execbufs A %s B %s  %s  %s%s' "$name" "${ra%% *}" "${rb%% *}" \
         "$na" "$nb" "$verdict" "$(tail -n1 "$out/diff.txt" 2>/dev/null)" "$ctl")
  echo "$line" | tee -a "$SUMMARY"
  grep -h "components compared" "$out/diff.txt" 2>/dev/null | sed 's/^diff: /    /' | tee -a "$SUMMARY"
  echo "    A: ${hits:-no G4VK_PERF totals}" | tee -a "$SUMMARY"
  [ "${KEEP:-0}" = 1 ] || rm -rf "$base/A" "$base/B" "$base/A2"
}

deqp() {   # deqp <case pattern>
  (cd "$DEQP_DIR" && ./deqp-vk --deqp-case="$1" --deqp-log-filename=/dev/null \
      --deqp-log-images=disable --deqp-log-shader-sources=disable \
      --deqp-surface-type=pbuffer --deqp-terminate-on-fail=disable)
}
export -f deqp
export DEQP_DIR

G4B_DRAW_VARIANTS="same pc ubo vb pipe tex texsame all rebind"
G4B_TOGGLE="viewport scissor blendconst bias pc vb ib desc pipe stencil cull clear indirect descalt descupd all"
DEQP_CASES="dEQP-VK.api.smoke.* dEQP-VK.draw.renderpass.indexed_draw.* dEQP-VK.texture.filtering.2d.formats.r8g8b8a8_unorm.* dEQP-VK.api.image_clearing.core.clear_color_image.2d.optimal.single_layer.r8g8b8a8_unorm* dEQP-VK.pipeline.monolithic.depth.format.d16_unorm.compare_ops.* dEQP-VK.api.copy_and_blit.core.image_to_image.simple_tests.*"

phase_real() {
  require_clean_stage || return 1
  build_g4bench || return 1
  echo "== real workloads $(date -u +%FT%TZ)" >> "$SUMMARY"
  for v in $G4B_DRAW_VARIANTS; do
    workload "g4bench-draws-64-$v" "$G4BENCH" draws 64 "$v" 2
  done
  for k in 4 16; do
    for v in ubo tex all; do
      G4B_SETS=$k workload "g4bench-draws-64-$v-sets$k" env G4B_SETS=$k "$G4BENCH" draws 64 "$v" 2
    done
  done
  # Enough state per command buffer for a state-BO switch.
  workload "g4bench-draws-4096-pc" "$G4BENCH" draws 4096 pc 1
  workload "g4bench-draws-4096-all-sets16" env G4B_SETS=16 "$G4BENCH" draws 4096 all 1
  for c in $G4B_TOGGLE; do
    if [ "$c" = all ]; then CONTROL=1 workload "g4bench-toggle-$c" "$G4BENCH" toggle "$c" 1
    else workload "g4bench-toggle-$c" "$G4BENCH" toggle "$c" 1; fi
  done
  for p in $DEQP_CASES; do
    if [ "$p" = "dEQP-VK.api.smoke.*" ]; then CONTROL=1 workload "deqp-$p" bash -c "deqp '$p'"
    else workload "deqp-$p" bash -c "deqp '$p'"; fi
  done
}

PROG_CLASSES="stenciltest depthtest biasline polymode cullfb cullline flipline samplemask stats prim fsswap vsswap subpass blitswz statskill rtunused msmask"

# The toggle classes in which consecutive draws differ in the input that
# signature fault N leaves out (tests/diff/faults/README.md).
fault_classes() {
  case $1 in
    4|7) echo stenciltest stencil ;;
    5) echo fsswap pipe ;;
    6) echo depthtest bias biasline ;;
    8|9) echo depthtest ;;
    10) echo biasline bias cullline ;;
    11|12) echo biasline ;;
    13|25|26) echo subpass ;;
    21) echo rtunused subpass ;;
    27) echo msmask subpass ;;
    14) echo polymode ;;
    15) echo cullline cullfb ;;
    16) echo cullline ;;
    17) echo flipline ;;
    18|19) echo samplemask ;;
    20) echo statskill stats ;;
    22) echo prim ;;
    23) echo blitswz ;;
    24) echo blitswz clear ;;
    28) echo vsswap ;;
  esac
}

# progs: the program classes on the driver as built, A/B (and A/A2 for
# "progs").
phase_progs() {
  require_clean_stage || return 1
  build_g4bench || return 1
  echo "== program classes $(date -u +%FT%TZ)" >> "$SUMMARY"
  local c
  for c in $PROG_CLASSES; do
    workload "g4bench-toggle-$c" "$G4BENCH" toggle "$c" 1
  done
  CONTROL=1 workload "g4bench-toggle-progs" "$G4BENCH" toggle progs 1
}

phase_fault() {
  local n=$1
  local drv=$TMP/driver-fault-$n
  rm -rf "$drv"; cp -r /driver "$drv"
  local p
  for p in "$FAULTS/$n"-*.patch "$FAULTS/${n}b"-*.patch; do
    [ -f "$p" ] || continue
    patch -p1 -d "$drv" < "$p" > /dev/null || { log "fault $n: $p does not apply"; return 1; }
  done
  # The fault build installs into the shared $STAGE: marked until a build
  # of the clean tree (phase build or restore) replaces it.
  echo "fault $n" > "$STAGED_FAULT"
  log "fault $n: build $FAULT_BUILD"
  # build-mesa.sh rewrites files of the Mesa tree just before meson runs,
  # which meson sometimes takes for clock skew: one retry after a pause.
  if ! X200_OUT=$TMP/out-fault build_tree "$drv" "$FAULT_BUILD" "$RES/build-fault-$n.log"; then
    grep -q "Clock skew detected" "$RES/build-fault-$n.log" &&
      { log "fault $n: clock skew, retrying"; sleep 3; } &&
      X200_OUT=$TMP/out-fault build_tree "$drv" "$FAULT_BUILD" "$RES/build-fault-$n.log" ||
      { log "fault $n: build FAILED"; return 1; }
  fi
  echo "== fault $n $(date -u +%FT%TZ)" >> "$SUMMARY"
  build_g4bench || return 1
  case $n in
    1) workload "fault1-g4bench-draws-64-pipe" "$G4BENCH" draws 64 pipe 2
       workload "fault1-g4bench-toggle-pipe" "$G4BENCH" toggle pipe 1
       workload "fault1-g4bench-toggle-all" "$G4BENCH" toggle all 1 ;;
    2) workload "fault2-g4bench-draws-4096-pc" "$G4BENCH" draws 4096 pc 1
       workload "fault2-g4bench-draws-4096-all-sets16" env G4B_SETS=16 "$G4BENCH" draws 4096 all 1 ;;
    3) workload "fault3-g4bench-toggle-clear" "$G4BENCH" toggle clear 1
       workload "fault3-g4bench-toggle-all" "$G4BENCH" toggle all 1
       workload "fault3-deqp-clear_color_image" bash -c "deqp 'dEQP-VK.api.image_clearing.core.clear_color_image.2d.optimal.single_layer.r8g8b8a8_unorm*'"
       workload "fault3-deqp-depth-compare_ops" bash -c "deqp 'dEQP-VK.pipeline.monolithic.depth.format.d16_unorm.compare_ops.*'" ;;
    *)
      # Program signature faults: the toggle classes that change the
      # omitted input between consecutive draws, then "progs" (every
      # program class) and the state classes ("all").
      local c
      for c in $(fault_classes "$n") progs all; do
        workload "fault$n-g4bench-toggle-$c" "$G4BENCH" toggle "$c" 1
      done ;;
  esac
}

phase_restore() {
  log "restore: clean tree into $BUILD"
  build_tree /driver "$BUILD" "$RES/build-restore.log" || { log "restore build FAILED"; return 1; }
  rm -f "$STAGED_FAULT"
  warnings "$RES/build-restore.log"
  log "libvulkan_intel_gen4.so sha256 $(sha256sum "$LIB/libvulkan_intel_gen4.so" | cut -c1-16)"
  log "$(grep g4vk_driver_tree_sha256 "$STAGE/X200-BUILD-INFO.txt")"
  ls -l /out/x200-mesa-*.tar.zst 2>/dev/null | tail -n 3 | tee -a "$RES/run.log"
}

# perf <class>: g4bench toggle <class> with G4VK_PERF=1 under the no-op
# shim and under the validating shim, the whole stderr kept.
phase_perf() {
  require_clean_stage || return 1
  build_g4bench || return 1
  local c=$1 shim
  for shim in "$LIB/libintel_noop_drm_shim.so" "$SHIM"; do
    log "perf: toggle $c under $(basename "$shim")"
    mkdir -p "$TMP/perf"
    env LD_PRELOAD="$shim" INTEL_STUB_GPU_PLATFORM=g4x \
        VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" LD_LIBRARY_PATH="$LIB" \
        MESA_DEBUG=silent G4VAL_CAPTURE="$TMP/perf" G4VAL_MOVE=none \
        G4VK_PERF=1 G4B_WARMUP=0 "$G4BENCH" toggle "$c" 1 > "$TMP/perf/out.txt" 2>&1
    log "  exit $?; $(wc -l < "$TMP/perf/out.txt") lines"
    tail -n 6 "$TMP/perf/out.txt" | cut -c1-600 | tee -a "$RES/run.log"
    rm -rf "$TMP/perf"
  done
}

# attrib <class> <reps>: attributes an A/B difference of g4bench toggle
# <class> to one cache.  B (every cache off) once as the reference; then
# <reps> runs each of: all caches on, each G4VK_DEBUG flag of B alone, all
# caches on without a pipeline cache (G4B_NOPCACHE=1), each recorded and
# compared with the reference.  The first run with all caches on and the
# reference keep their captures, printed with --fields to
# $RES/attrib/<class>-{A,B}-eb<N>.txt for the first differing execbuf.
# With valgrind in the image, one more run of A under memcheck.
phase_attrib() {
  require_clean_stage || return 1
  build_g4bench || return 1
  local c=$1 reps=${2:-3} out=$RES/attrib base=$TMP/attrib
  rm -rf "$out" "$base"; mkdir -p "$out" "$base"
  log "attrib: toggle $c, $reps runs per configuration"
  run_one "$base/ref" "$DEBUG_B" "$G4BENCH" toggle "$c" 1 > /dev/null
  "$CHECK" record --debug "$DEBUG_B" "$base/ref.g4rec" "$base/ref" 2> /dev/null
  local cfg dbg pre i name first=""
  for cfg in "on:" "nostatecache:nostatecache" "noprogcache:noprogcache" \
             "nobindcache:nobindcache" "forcereloc:forcereloc" "nopcache:" \
             "nopcache-noprogcache:noprogcache"; do
    name=${cfg%%:*} dbg=${cfg#*:}
    pre=""; case $name in nopcache*) pre="G4B_NOPCACHE=1" ;; esac
    for i in $(seq 1 "$reps"); do
      run_one "$base/$name-$i" "$dbg" env $pre "$G4BENCH" toggle "$c" 1 > /dev/null
      "$CHECK" record --debug "$dbg" "$base/$name-$i.g4rec" "$base/$name-$i" 2> /dev/null
      "$CHECK" diff "$base/$name-$i.g4rec" "$base/ref.g4rec" > "$out/$name-$i.txt" 2>&1
      local rc=$? hits
      hits=$(grep -ho "signature_hits=[0-9]*" "$base/$name-$i.out" | tail -n1)
      printf '%-24s run %s  diff rc %s  %s  %s\n' "$name" "$i" "$rc" "$hits" \
        "$(grep -m1 -A0 '^   [A-Z]' "$out/$name-$i.txt" | sed 's/  */ /g')" | tee -a "$out/summary.txt"
      if [ "$name-$i" = on-1 ]; then
        first=$(grep -m1 -o '^DIFF stream [0-9]*  execbuf [0-9]*' "$out/$name-$i.txt" | awk '{print $5}')
      else
        rm -rf "$base/$name-$i"
      fi
    done
  done
  if [ -n "$first" ]; then
    local s f
    for s in on-1 ref; do
      f=$(find "$base/$s" -name '*.g4x' | sort | sed -n "$((first + 1))p")
      echo "$s execbuf $first: $f" >> "$out/summary.txt"
      "$CHECK" print --fields "$f" > "$out/$c-$s-eb$first.txt" 2>&1
    done
  fi
  if command -v valgrind > /dev/null; then
    log "attrib: valgrind memcheck of A"
    run_one "$base/vg" "" valgrind --error-exitcode=0 --track-origins=yes \
        --log-file="$out/valgrind.txt" "$G4BENCH" toggle "$c" 1 > /dev/null
    grep -E "ERROR SUMMARY|uninitialised" "$out/valgrind.txt" | sort | uniq -c | head -n 20 | tee -a "$out/summary.txt"
  else
    echo "no valgrind in the image" | tee -a "$out/summary.txt"
  fi
}

while [ $# -gt 0 ]; do
  case $1 in
    attrib) phase_attrib "$2" "$3"; shift 3 ;;
    build) phase_build; shift ;;
    real) phase_real; shift ;;
    fault) phase_fault "$2"; shift 2 ;;
    restore) phase_restore; shift ;;
    perf) phase_perf "$2"; shift 2 ;;
    progs) phase_progs; shift ;;
    faults) shift; for f in "$@"; do phase_fault "$f"; done; shift $# ;;
    sha) log "libvulkan_intel_gen4.so sha256 $(sha256sum "$LIB/libvulkan_intel_gen4.so" | cut -c1-16)"; shift ;;
    *) echo "unknown phase $1" >&2; exit 2 ;;
  esac
done
