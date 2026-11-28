#!/usr/bin/env bash
# g4val: the command-stream validation of g4vk on the host, as one command.
# Runs INSIDE the ubuntu:22.04 container (run.ps1 -Action validate), after
# run.ps1 -Action cts (deqp-vk in the stage tree).  docs/toolchain.md
# section "Command-stream validation (g4val)"; design:
# docs/design/batch-validator.md.
#
# Every workload (a chunk of a dEQP-VK case list, or one g4bench run) runs
# under the modelling drm-shim libg4vk_val_drm_shim.so, which keeps every
# execbuf as a capture.  Per workload, three checks:
#   1. rules: g4vk-batchcheck over every capture of every mode;
#   2. differential: mode A (caches on) against mode B
#      (G4VK_DEBUG=nostatecache,noprogcache,forcereloc,nobindcache), both
#      with G4VAL_MOVE=none, compared with g4vk-batchcheck diff;
#   3. movement: mode E, caches on with G4VAL_MOVE=evict:7 (objects move
#      between execbufs: relocations and NO_RELOC paths), rules only.
# Waivers: driver/ci/g4val-waivers.txt; known shim crashes:
# driver/ci/g4val-shim-crashes.txt.  Test verdicts of the cases are not
# judged (the shim executes nothing; shim-gate.sh covers API behaviour).
#
# Exit status: 0 clean; otherwise a sum of
#   1  findings above WARN outside the waivers
#   2  differential DIFF (or STRUCTURE) between modes A and B, or A and N
#   4  a crash or timeout outside the crash baseline
# and 8 alone for a setup error (no build, no deqp-vk, runner failure).
# Results: $X200_OUT/validate/<build>/<UTC time>/ (artifacts\validate\ on
# the host): summary.txt, VERDICT, findings.jsonl, diff.jsonl,
# crashes.jsonl, workloads.jsonl, findings/ (captures of the first
# unwaived findings), diff/ (diff reports).
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
die() { printf 'ERROR: %s\n' "$*" >&2; exit 8; }

usage() {
  cat <<EOF
usage: validate.sh [options]

  --tier quick|full   case list driver/ci/validate/<tier>.txt (default quick)
  --cases FILE        another case list (same format)
  --only REGEX        only workloads whose name matches
  --modes LIST        comma-separated subset of A,B,E,N (default A,B,E,N;
                      N: G4VK_DEBUG=nodirty, its stream compared with A's)
  --debug-a FLAGS     G4VK_DEBUG of modes A and E (e.g. checkdirty)
  --chunk N           dEQP cases per process (default 150)
  --jobs N            parallel workloads (default 2)
  --timeout S         seconds without output before a process is killed (120)
  --build DIR         Mesa build directory (default /work/build/mesa-core2-g4val)
  --no-build          use the staged build (it must hold this driver tree)
  --keep              keep the per-workload scratch directories
  --march ARCH        selects the stage trees (default core2)
  --release           the release build type: builds with --buildtype release
                      into /work/build/mesa-<march>-release-g4val and tests the
                      stage tree mesa-<march>-release
  -h, --help
EOF
}

MARCH="${X200_MARCH:-core2}" TIER=quick CASES="" ONLY="" MODES="A,B,E,N" CHUNK=150
DEBUG_A="" VARIANT=""
JOBS=2 TIMEOUT=120 BUILD="" NOBUILD=0 KEEP=0
DRIVER="${X200_DRIVER_DIR:-/driver}"
while [ $# -gt 0 ]; do
  case "$1" in
    --tier) TIER="$2"; shift 2 ;;
    --cases) CASES="$2"; shift 2 ;;
    --only) ONLY="$2"; shift 2 ;;
    --modes) MODES="$2"; shift 2 ;;
    --debug-a) DEBUG_A="$2"; shift 2 ;;
    --chunk) CHUNK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --build) BUILD="$2"; shift 2 ;;
    --no-build) NOBUILD=1; shift ;;
    --keep) KEEP=1; shift ;;
    --march) MARCH="$2"; shift 2 ;;
    --release) VARIANT="-release"; shift ;;
    --driver) DRIVER="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

init_dirs
BUILD="${BUILD:-$X200_BUILD_ROOT/mesa-$MARCH$VARIANT-g4val}"
CASES="${CASES:-$DRIVER/ci/validate/$TIER.txt}"
[ -f "$CASES" ] || die "no case list $CASES"
WAIVERS="$DRIVER/ci/g4val-waivers.txt"
CRASHES="$DRIVER/ci/g4val-shim-crashes.txt"
[ -f "$WAIVERS" ] || die "no $WAIVERS"
[ -f "$CRASHES" ] || die "no $CRASHES"

PREFIX="$X200_STAGE_ROOT/mesa-$MARCH$VARIANT/opt/x200-mesa"
LIB="$PREFIX/lib"
ICD="$PREFIX/share/vulkan/icd.d/intel_gen4_icd.json"
SHIM="$LIB/libg4vk_val_drm_shim.so"
DEQP_DIR="$X200_STAGE_ROOT/cts-$MARCH"
DEQP_VK="$DEQP_DIR/deqp-vk"
CHECK="$BUILD/src/intel/vulkan_gen4/validate/g4vk-batchcheck"
[ -x "$DEQP_VK" ] || die "no $DEQP_VK: run toolchain/run.ps1 -Action cts"

# --- build ----------------------------------------------------------------------
T_START=$SECONDS
if [ "$NOBUILD" = "0" ]; then
  log "build $BUILD (build-mesa.sh --tests)"
  mkdir -p "$X200_OUT/validate"
  if ! bash "$X200_TOOLCHAIN_DIR/build-mesa.sh" --march "$MARCH" --jobs "$JOBS" --tests \
       ${VARIANT:+--buildtype release} \
       --driver "$DRIVER" --build "$BUILD" > "$X200_OUT/validate/build-last.log" 2>&1; then
    tail -n 30 "$X200_OUT/validate/build-last.log" >&2
    die "build failed ($X200_OUT/validate/build-last.log)"
  fi
fi
[ -f "$ICD" ] && [ -f "$LIB/libvulkan_intel_gen4.so" ] || die "no g4vk in $PREFIX"
[ -f "$SHIM" ] || die "no $SHIM (build-mesa.sh --tests builds the modelling shim)"
[ -x "$CHECK" ] || die "no $CHECK (build with --tests)"
BUILT_SHA="$(sed -n 's/^g4vk_driver_tree_sha256=//p' "$PREFIX/X200-BUILD-INFO.txt" 2>/dev/null || true)"
TREE_SHA="$(cd "$DRIVER" && find . -type f ! -name STATUS.md \
              \( ! -path './src/intel/vulkan_gen4/sim/*' \
                 -o -path './src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
              -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-12)"
if [ "$BUILT_SHA" != "$TREE_SHA" ]; then
  die "the stage tree holds g4vk-${BUILT_SHA:-unknown}, this checkout is g4vk-$TREE_SHA: run without --no-build"
fi
T_BUILD=$((SECONDS - T_START))

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT="$X200_OUT/validate/g4vk-$TREE_SHA$VARIANT/$STAMP"
WORK="$X200_WORK/validate/$STAMP"
mkdir -p "$OUT" "$WORK"
[ "$NOBUILD" = "0" ] && cp "$X200_OUT/validate/build-last.log" "$OUT/build.log"

# --- g4bench ----------------------------------------------------------------------
G4B="$WORK/g4bench"
cp -r "$DRIVER/tools/g4bench" "$G4B"
if ! bash "$G4B/build.sh" > "$OUT/g4bench-build.log" 2>&1; then
  inc=$(dirname "$(dirname "$(find /work /usr -path '*/vulkan/vulkan.h' 2>/dev/null | head -n1)")")
  VK_INC="$inc" bash "$G4B/build.sh" >> "$OUT/g4bench-build.log" 2>&1 ||
    die "g4bench build failed ($OUT/g4bench-build.log)"
fi

# --- perfvfy, depthlayer (self-checking tools; built when the case list names
# one) ---------------------------------------------------------------------------
build_tool() {   # name -> path of the binary on stdout
  local d="$WORK/$1"
  cp -r "$DRIVER/tools/$1" "$d"
  if ! bash "$d/build.sh" > "$OUT/$1-build.log" 2>&1; then
    local inc
    inc=$(dirname "$(dirname "$(find /work /usr -path '*/vulkan/vulkan.h' 2>/dev/null | head -n1)")")
    VK_INC="$inc" bash "$d/build.sh" >> "$OUT/$1-build.log" 2>&1 ||
      die "$1 build failed ($OUT/$1-build.log)"
  fi
  echo "$d/$1"
}
PVF="" DLY=""
if grep -q '^perfvfy' "$CASES"; then PVF=$(build_tool perfvfy); fi
if grep -q '^depthlayer' "$CASES"; then DLY=$(build_tool depthlayer); fi

# --- workloads ----------------------------------------------------------------------
CASELIST="$WORK/vk-main.txt"
zstd -dcq "$DEQP_DIR/mustpass/vk-main.txt.zst" > "$CASELIST"
log "workloads from $CASES"
python3 "$X200_TOOLCHAIN_DIR/validate/make_config.py" \
  --cases "$CASES" --mustpass "$CASELIST" --only "$ONLY" --modes "$MODES" \
  --chunk "$CHUNK" --jobs "$JOBS" --timeout "$TIMEOUT" --keep "$KEEP" \
  --out "$OUT" --work "$WORK/w" --check "$CHECK" --waivers "$WAIVERS" \
  --crashes "$CRASHES" --shim "$SHIM" --icd "$ICD" --lib "$LIB" \
  --deqp "$DEQP_VK" --deqp-dir "$DEQP_DIR" --g4bench "$G4B/g4bench" \
  --perfvfy "$PVF" --depthlayer "$DLY" \
  --debug-a "$DEBUG_A" \
  > "$OUT/config.json" || die "case list $CASES: see above"

T_RUN=$SECONDS
rc=0
python3 "$X200_TOOLCHAIN_DIR/validate/run_caselist.py" --config "$OUT/config.json" || rc=$?
[ "$rc" = "0" ] || die "run_caselist.py failed (exit $rc)"
T_RUN=$((SECONDS - T_RUN))

# --- summary ------------------------------------------------------------------------
STATUS=0
python3 "$X200_TOOLCHAIN_DIR/validate/summarize.py" "$OUT" \
  "build $T_BUILD s, workloads $T_RUN s, case list $CASES, modes $MODES${DEBUG_A:+ (A: G4VK_DEBUG=$DEBUG_A)}, g4vk-$TREE_SHA" || STATUS=$?
[ "$KEEP" = "1" ] || rm -rf "$WORK"
cat "$OUT/summary.txt"
echo "results: $OUT"
exit "$STATUS"
