#!/usr/bin/env bash
# The g4sim routine step (docs/design/eu-simulator.md section 6.8): runs the
# EU simulator's tests against an existing Mesa build directory.
# Runs INSIDE the ubuntu:22.04 container (run.ps1 -Action simtest), after
# run.ps1 -Action mesa.
#
#   1. meson test --suite g4sim (if the build has tests configured), else
#      "g4sim selftest" over the example tests
#   2. sim/gen-corpus.py -> generated corpus (tests/gen of the design)
#   3. sim/run-corpus.py over sim/tests/{bugs,shaders,hw} and the generated
#      corpus, against driver/ci/g4sim-fails.txt
#   4. with --deqp GROUPS: deqp-vk under the shim with G4VK_DEBUG=capture for
#      the named groups, then "g4sim lint" over the captures
#
# Summary and results: $X200_OUT/sim/<build>/ (artifacts\sim\<build>\ on the
# host). Exit status: 0 nothing outside the baseline, 1 results outside the
# baseline (or a failing step), 2 setup error.
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
# Setup errors exit 2 (1 is a test failure).
die() { printf 'ERROR: %s\n' "$*" >&2; exit 2; }

usage() {
  cat <<'EOF'
usage: simtest.sh [options]

  --build DIR        Mesa build directory      (default: $X200_WORK/build/mesa-<march>)
  --driver DIR       driver tree (sim sources, baseline) (default: /driver)
  --march ARCH       only selects the default build directory (default: core2)
  --release          the release build: build directory mesa-<march>-release and
                     stage tree mesa-<march>-release (run.ps1 -Action mesa-release)
  --jobs N           parallel tests            (default: min(nproc, RAM / 0.5 GiB))
  --out DIR          result directory          (default: $X200_OUT/sim/<build name>)
  --seed N           generator seed            (default: 1)
  --filter REGEX     only tests whose name matches
  --reference-only   shader tests: compile and render on lavapipe only
  --no-gen           skip the generated corpus
  --stub-fails       count STUB results (packages not written yet) as failures
  --deqp GROUPS      comma-separated dEQP-VK groups (e.g. glsl.operator) to run
                     under the shim with capture, then lint the captures
  --deqp-fraction N  run every N-th case of those groups (default: 1)
  -h, --help
EOF
}

MARCH="${X200_MARCH:-core2}" BUILD="" DRIVER="${X200_DRIVER_DIR:-/driver}" JOBS="" OUT="" SEED=1
VARIANT=""
FILTER="" REFONLY=0 NOGEN=0 STUBFAILS=0 DEQP="" DEQP_FRACTION=1

while [ $# -gt 0 ]; do
  case "$1" in
    --build) BUILD="$2"; shift 2 ;;
    --driver) DRIVER="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --release) VARIANT="-release"; shift ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --out) OUT="$2"; shift 2 ;;
    --seed) SEED="$2"; shift 2 ;;
    --filter) FILTER="$2"; shift 2 ;;
    --reference-only) REFONLY=1; shift ;;
    --no-gen) NOGEN=1; shift ;;
    --stub-fails) STUBFAILS=1; shift ;;
    --deqp) DEQP="$2"; shift 2 ;;
    --deqp-fraction) DEQP_FRACTION="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

init_dirs
BUILD="${BUILD:-$X200_BUILD_ROOT/mesa-$MARCH$VARIANT}"
# A test runs a lavapipe process and a g4vk process of a few hundred MiB at
# most: two jobs per GiB of the memory cap.
JOBS="${JOBS:-$(( $(default_jobs 1) * 2 ))}"
if [ "$JOBS" -gt "$(nproc)" ]; then JOBS="$(nproc)"; fi
SIM_SRC="$DRIVER/src/intel/vulkan_gen4/sim"
SIM_BIN="$BUILD/src/intel/vulkan_gen4/sim"
G4SIM="$SIM_BIN/g4sim"
BASELINE="$DRIVER/ci/g4sim-fails.txt"

[ -x "$G4SIM" ] && [ -x "$SIM_BIN/g4sim_vkrun" ] || die "no g4sim in $BUILD: run toolchain/run.ps1 -Action mesa first"
[ -d "$SIM_SRC" ] || die "no $SIM_SRC (is <repo>/driver mounted?)"

# The build directory is shared by every checkout using the volume: make
# sure it was last built from this driver tree. The Python tools and the
# test files are used from $DRIVER directly and need no rebuild.
MESA_TREE="$X200_SRC_ROOT/mesa/src/intel/vulkan_gen4"
if [ -d "$MESA_TREE" ] && ! diff -rq --exclude='*.py' --exclude=tests \
       "$DRIVER/src/intel/vulkan_gen4" "$MESA_TREE" >/dev/null 2>&1; then
  die "the build in $BUILD was configured from a different driver tree than $DRIVER (another checkout built last): run toolchain/run.ps1 -Action mesa from this checkout first"
fi

BUILD_NAME="g4vk-$(cd "$DRIVER" && find . -type f ! -name STATUS.md \
                \( ! -path './src/intel/vulkan_gen4/sim/*' \
                   -o -path './src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
                -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-12)"
OUT="${OUT:-$X200_OUT/sim/$BUILD_NAME$VARIANT}"
# Per-test work directories stay on the volume (many small files); only
# results and summaries go to $OUT.
WORK="$X200_WORK/sim/$BUILD_NAME$VARIANT${X200_SLOT:+-$X200_SLOT}"
rm -rf "$WORK"
mkdir -p "$OUT" "$WORK"

STEP_RC=0
SUMMARY="$OUT/summary.txt"
: > "$SUMMARY"
note() { printf '%s\n' "$*" | tee -a "$SUMMARY"; }
note "g4sim simtest, driver $BUILD_NAME, build $BUILD, $(date -u +%Y-%m-%dT%H:%M:%SZ), jobs $JOBS"

# --- 1. unit tests -------------------------------------------------------------
log "1. g4sim unit tests"
T0=$SECONDS
if grep -q '"build-tests", "value": true' "$BUILD/meson-info/intro-buildoptions.json" 2>/dev/null ||
   python3 -c 'import json,sys; o=json.load(open(sys.argv[1])); sys.exit(0 if any(x["name"]=="build-tests" and x["value"] for x in o) else 1)' \
     "$BUILD/meson-info/intro-buildoptions.json" 2>/dev/null; then
  if meson test -C "$BUILD" --no-rebuild --suite g4sim --print-errorlogs > "$WORK/meson-test.log" 2>&1; then
    note "step 1 meson test --suite g4sim: pass ($((SECONDS - T0)) s)"
  else
    note "step 1 meson test --suite g4sim: FAIL ($((SECONDS - T0)) s, $WORK/meson-test.log)"
    tail -n 30 "$WORK/meson-test.log" || true
    STEP_RC=1
  fi
else
  EXAMPLES=()
  while IFS= read -r -d '' f; do EXAMPLES+=("$f"); done < <(find "$SIM_SRC/tests" -name '*.g4t' -print0 | LC_ALL=C sort -z)
  if "$G4SIM" selftest "${EXAMPLES[@]}" > "$WORK/selftest.log" 2>&1; then
    note "step 1 g4sim selftest (${#EXAMPLES[@]} test files; build without --tests): pass ($((SECONDS - T0)) s)"
  else
    note "step 1 g4sim selftest: FAIL ($WORK/selftest.log)"
    tail -n 30 "$WORK/selftest.log" || true
    STEP_RC=1
  fi
fi

# --- 2. generated corpus -------------------------------------------------------
PATHS=()
for d in bugs shaders hw; do
  if [ -d "$SIM_SRC/tests/$d" ]; then PATHS+=("$SIM_SRC/tests/$d"); fi
done
if [ "$NOGEN" = "0" ]; then
  log "2. generating the corpus (seed $SEED)"
  T0=$SECONDS
  python3 "$SIM_SRC/gen-corpus.py" --out "$WORK/gen" --seed "$SEED" | tee -a "$SUMMARY"
  note "step 2 gen-corpus.py: $((SECONDS - T0)) s"
  PATHS+=("$WORK/gen")
fi

# --- 3. corpus run ---------------------------------------------------------------
log "3. run-corpus.py over ${PATHS[*]}"
ARGS=(--build "$BUILD" --out "$WORK/corpus" --jobs "$JOBS")
if [ -f "$BASELINE" ]; then
  ARGS+=(--baseline "$BASELINE")
else
  note "no baseline $BASELINE: every non-pass outside STUB counts"
fi
if [ -n "$FILTER" ]; then ARGS+=(--filter "$FILTER"); fi
if [ "$REFONLY" = "1" ]; then ARGS+=(--reference-only); fi
if [ "$STUBFAILS" = "1" ]; then ARGS+=(--stub-fails); fi
T0=$SECONDS
CORPUS_RC=0
python3 "$SIM_SRC/run-corpus.py" "${ARGS[@]}" "${PATHS[@]}" || CORPUS_RC=$?
for f in results.csv failures.csv summary.txt; do
  if [ -f "$WORK/corpus/$f" ]; then cp "$WORK/corpus/$f" "$OUT/corpus-$f"; fi
done
note "step 3 run-corpus.py: exit $CORPUS_RC ($((SECONDS - T0)) s); results in $OUT/corpus-results.csv, kept work directories in $WORK/corpus/work"
if [ -f "$WORK/corpus/summary.txt" ]; then cat "$WORK/corpus/summary.txt" >> "$SUMMARY"; fi
if [ "$CORPUS_RC" = "2" ]; then die "run-corpus.py setup error"; fi
if [ "$CORPUS_RC" != "0" ]; then STEP_RC=1; fi

# --- 4. dEQP captures under the shim ------------------------------------------------
if [ -n "$DEQP" ]; then
  log "4. dEQP-VK $DEQP under the shim with capture"
  T0=$SECONDS
  DEQP_VK="$X200_STAGE_ROOT/cts-$MARCH/deqp-vk"
  RUNNER="${DEQP_RUNNER:-$X200_WORK/tools/deqp-runner/bin/deqp-runner}"
  [ -x "$DEQP_VK" ] || die "no $DEQP_VK: run toolchain/run.ps1 -Action cts"
  [ -x "$RUNNER" ] || die "no deqp-runner at $RUNNER (see docs/toolchain.md, shim gate)"
  CAPS="$WORK/deqp-captures"
  mkdir -p "$CAPS"
  LIB="$X200_STAGE_ROOT/mesa-$MARCH$VARIANT/opt/x200-mesa/lib"
  ICD="$X200_STAGE_ROOT/mesa-$MARCH$VARIANT/opt/x200-mesa/share/vulkan/icd.d/intel_gen4_icd.json"
  WRAP="$WORK/deqp-capture.sh"
  cat > "$WRAP" <<EOF
#!/bin/sh
# One directory per deqp-vk process: G4VK_CAPTURE_NOTE cannot name the case
# here (deqp-vk runs a group per process); the capture file names carry the pid.
export LD_PRELOAD="$BUILD/src/intel/tools/libintel_noop_drm_shim.so"
export INTEL_STUB_GPU_PLATFORM=g4x
export VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD"
export LD_LIBRARY_PATH="$LIB"
export MESA_DEBUG=silent MESA_SHADER_CACHE_DISABLE=true
export G4VK_DEBUG="\${G4VK_DEBUG:+\$G4VK_DEBUG,}capture" G4VK_CAPTURE_DIR="$CAPS" G4VK_CAPTURE_FILTER=app
exec "$DEQP_VK" "\$@"
EOF
  chmod +x "$WRAP"
  CASELIST="$WORK/vk-main.txt"
  zstd -dcq "$X200_STAGE_ROOT/cts-$MARCH/mustpass/vk-main.txt.zst" > "$CASELIST"
  INCLUDE=()
  IFS=',' read -r -a GROUPS_ARR <<< "$DEQP"
  for g in "${GROUPS_ARR[@]}"; do INCLUDE+=(--include-tests "dEQP-VK\\.${g//./\\.}\\..*"); done
  DEQP_RC=0
  "$RUNNER" run --deqp "$WRAP" --caselist "$CASELIST" --output "$WORK/deqp" \
    --jobs "$JOBS" --timeout 120 --fraction "$DEQP_FRACTION" "${INCLUDE[@]}" -- \
    --deqp-archive-dir="$X200_STAGE_ROOT/cts-$MARCH" --deqp-log-images=disable \
    --deqp-log-shader-sources=disable > "$WORK/deqp.log" 2>&1 || DEQP_RC=$?
  NCAP="$(find "$CAPS" -name '*.g4c' | wc -l)"
  note "step 4 deqp-runner ($DEQP, fraction $DEQP_FRACTION): exit $DEQP_RC (failures expected under the shim), $NCAP captures, $((SECONDS - T0)) s"
  if [ -f "$WORK/deqp/results.csv" ]; then cp "$WORK/deqp/results.csv" "$OUT/deqp-results.csv"; fi
  if [ "$NCAP" -gt 0 ]; then
    LINT_RC=0
    find "$CAPS" -name '*.g4c' -print0 | LC_ALL=C sort -z | xargs -0 -n 64 "$G4SIM" lint > "$WORK/deqp-lint.log" 2>&1 || LINT_RC=$?
    if grep -q 'not implemented (P[0-9])' "$WORK/deqp-lint.log"; then
      note "step 4 g4sim lint: STUB (not implemented yet), not counted"
    elif [ "$LINT_RC" != "0" ]; then
      note "step 4 g4sim lint: reports or errors (exit $LINT_RC), $WORK/deqp-lint.log"
      grep -E '^g4sim: [A-Z]' "$WORK/deqp-lint.log" | head -n 20 | tee -a "$SUMMARY" || true
      STEP_RC=1
    else
      note "step 4 g4sim lint: clean"
    fi
  elif strings "$BUILD/src/intel/vulkan_gen4/libvulkan_intel_gen4.so" | grep -q G4VK_CAPTURE_DIR; then
    note "step 4: the driver has the capture hook but wrote no captures"
    STEP_RC=1
  else
    note "step 4: no captures: the driver has no capture hook yet (P3), STUB, not counted"
  fi
fi

note "verdict: $([ "$STEP_RC" = "0" ] && echo PASS || echo FAIL) (summary $OUT/summary.txt)"
exit "$STEP_RC"
