#!/usr/bin/env bash
# Gate B: the host pre-check of g4vk on the no-op drm-shim, as one command.
# Runs INSIDE the ubuntu:22.04 container (run.ps1 -Action shim-gate), after
# run.ps1 -Action mesa (and once -Action vulkan-tools and -Action cts).
#
# What it reproduces (driver/STATUS.md "Verification at M1/M2", the gate B
# entries of M5a-M6; docs/design/eu-simulator.md section 2.1), so far run
# by hand in the container:
#
#   1. vulkaninfo --summary, vulkaninfo, vulkaninfo --show-formats
#      --show-promoted-structs with only the gen4 ICD under the shim
#      (INTEL_STUB_GPU_PLATFORM=g4x = PCI 8086:2a42): each exits 0 and the
#      summary names the GM45.
#   2. The same summary with the shim posing as hsw, ilk and brw: g4vk
#      refuses them (no GM45 device listed, no crash).
#   3. deqp-runner over dEQP-VK groups (vk-main mustpass) under the shim,
#      compared per case with a reference run (the newest earlier passing
#      gate run of this checkout's artifacts, or --against DIR).
#
# The shim executes no GPU work: every case that checks GPU output fails,
# so the gate catches crashes, asserts, timeouts, compile failures,
# refusals and API-level regressions only.
#
# Pass criteria (verdict PASS, exit 0): every vulkaninfo check holds; no
# case that passed in the reference is now not passing (Flake excepted,
# reported); no Crash, Timeout or Missing that the reference does not have
# with the same status, apart from the known shim classes below; with no
# reference, no Crash/Timeout/Missing apart from the known classes.
# Verdict FAIL: exit 1. Setup error: exit 2.
#
# Results: $X200_OUT/shim-gate/<build>/<UTC time>/ (artifacts\shim-gate\ on
# the host): summary.txt, VERDICT, vulkaninfo logs, <group>/results.csv and
# failures.csv. deqp-runner's raw output (qpa logs) stays in
# $X200_WORK/shim-gate/last/.
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
# Setup errors exit 2 (1 is a test failure).
die() { printf 'ERROR: %s\n' "$*" >&2; exit 2; }

# Quick set: the M1-M3 groups plus a draw and a compile-heavy group.
SMOKE_GROUPS="info,api.version_check,api.device_init,api.smoke,api.object_management.single,memory.allocation,draw.renderpass.simple_draw,glsl.builtin.function.common"
# Milestone set: the groups of the M6 gate B (STATUS "Verification at M6").
FULL_GROUPS="api,memory,synchronization,draw,pipeline.monolithic,texture,renderpass,renderpass2,binding_model,compute,ssbo,ubo,image,memory_model,glsl,spirv_assembly,graphicsfuzz,rasterization"

usage() {
  cat <<EOF
usage: shim-gate.sh [options]

  --groups LIST     comma-separated dEQP-VK groups (default: the smoke set
                    $SMOKE_GROUPS)
  --full            the milestone set: $FULL_GROUPS
  --fraction N      run every N-th case (default 1)
  --against DIR     reference run (a shim-gate result directory); "none" for
                    no comparison (default: newest earlier PASS run)
  --jobs N          deqp-runner jobs (default: min(nproc, 2 per GiB of the memory cap))
  --timeout S       per-case timeout (default 120)
  --march ARCH      selects the stage trees (default core2)
  --release         test the release build (stage tree mesa-<march>-release,
                    run.ps1 -Action mesa-release) instead of the debugoptimized one
  --no-deqp         vulkaninfo checks only
  -h, --help
EOF
}

MARCH="${X200_MARCH:-core2}" GROUPS_LIST="$SMOKE_GROUPS" FRACTION=1 AGAINST="" JOBS="" TIMEOUT=120 NODEQP=0
VARIANT=""
DRIVER="${X200_DRIVER_DIR:-/driver}"
while [ $# -gt 0 ]; do
  case "$1" in
    --groups) GROUPS_LIST="$2"; shift 2 ;;
    --full) GROUPS_LIST="$FULL_GROUPS"; shift ;;
    --fraction) FRACTION="$2"; shift 2 ;;
    --against) AGAINST="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --release) VARIANT="-release"; shift ;;
    --driver) DRIVER="$2"; shift 2 ;;
    --no-deqp) NODEQP=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

init_dirs
JOBS="${JOBS:-$(( $(default_jobs 1) * 2 ))}"
if [ "$JOBS" -gt "$(nproc)" ]; then JOBS="$(nproc)"; fi

PREFIX="$X200_STAGE_ROOT/mesa-$MARCH$VARIANT/opt/x200-mesa"
LIB="$PREFIX/lib"
ICD="$PREFIX/share/vulkan/icd.d/intel_gen4_icd.json"
SHIM="$LIB/libintel_noop_drm_shim.so"
VULKANINFO="$X200_STAGE_ROOT/vktools-$MARCH/bin/vulkaninfo"
DEQP_VK="$X200_STAGE_ROOT/cts-$MARCH/deqp-vk"
RUNNER="${DEQP_RUNNER:-$X200_WORK/tools/deqp-runner/bin/deqp-runner}"

[ -f "$ICD" ] && [ -f "$LIB/libvulkan_intel_gen4.so" ] || die "no g4vk in $PREFIX: run toolchain/run.ps1 -Action mesa"
[ -f "$SHIM" ] || die "no $SHIM (build-mesa.sh builds -Dtools=drm-shim)"
[ -x "$VULKANINFO" ] || die "no $VULKANINFO: run toolchain/run.ps1 -Action vulkan-tools"
if [ "$NODEQP" = "0" ]; then
  [ -x "$DEQP_VK" ] || die "no $DEQP_VK: run toolchain/run.ps1 -Action cts"
  [ -x "$RUNNER" ] || die "no deqp-runner at $RUNNER (installed in the volume with cargo, docs/toolchain.md)"
fi

# The stage tree is shared by every checkout using the volume: it must hold
# the build of this driver tree.
BUILT_SHA="$(sed -n 's/^g4vk_driver_tree_sha256=//p' "$PREFIX/X200-BUILD-INFO.txt" 2>/dev/null || true)"
TREE_SHA="$(cd "$DRIVER" && find . -type f ! -name STATUS.md \
              \( ! -path './src/intel/vulkan_gen4/sim/*' \
                 -o -path './src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
              -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-12)"
if [ "$BUILT_SHA" != "$TREE_SHA" ]; then
  die "the stage tree holds g4vk-${BUILT_SHA:-unknown}, this checkout is g4vk-$TREE_SHA: run toolchain/run.ps1 -Action mesa from this checkout first"
fi
BUILD_NAME="g4vk-$TREE_SHA$VARIANT"

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
RESULTS_ROOT="$X200_OUT/shim-gate"
OUT="$RESULTS_ROOT/$BUILD_NAME/$STAMP"
RAW="$X200_WORK/shim-gate/last${X200_SLOT:+-$X200_SLOT}"
rm -rf "$RAW"
mkdir -p "$OUT" "$RAW"
SUMMARY="$OUT/summary.txt"
FAILED=0
note() { printf '%s\n' "$*" | tee -a "$SUMMARY"; }
bad() { FAILED=1; note "FAIL: $*"; }

# Environment of every process under test.
shim_env() {
  local platform="$1"; shift
  env LD_PRELOAD="$SHIM" INTEL_STUB_GPU_PLATFORM="$platform" \
      VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" LD_LIBRARY_PATH="$LIB" \
      MESA_DEBUG=silent "$@"
}

note "gate B (no-op drm-shim), $BUILD_NAME, $(date -u +%Y-%m-%dT%H:%M:%SZ)"
note "env: LD_PRELOAD=$SHIM INTEL_STUB_GPU_PLATFORM=g4x VK_DRIVER_FILES=VK_ICD_FILENAMES=$ICD LD_LIBRARY_PATH=$LIB MESA_DEBUG=silent"

# --- 1. vulkaninfo -------------------------------------------------------------
log "1. vulkaninfo under the shim (g4x)"
n=0
for mode in "--summary" "" "--show-formats --show-promoted-structs"; do
  n=$((n + 1))
  rc=0
  # shellcheck disable=SC2086
  shim_env g4x "$VULKANINFO" $mode > "$OUT/vulkaninfo-$n.txt" 2>&1 || rc=$?
  if [ "$rc" = "0" ]; then note "vulkaninfo ${mode:-(plain)}: exit 0"; else bad "vulkaninfo ${mode:-(plain)}: exit $rc ($OUT/vulkaninfo-$n.txt)"; fi
done
if grep -q 'GM45' "$OUT/vulkaninfo-1.txt"; then
  note "vulkaninfo --summary lists: $(grep -m1 'deviceName' "$OUT/vulkaninfo-1.txt" | sed 's/^ *//')"
else
  bad "vulkaninfo --summary does not list a GM45 device"
fi

log "2. refusal of other platforms"
for p in hsw ilk brw; do
  rc=0
  shim_env "$p" "$VULKANINFO" --summary > "$OUT/vulkaninfo-$p.txt" 2>&1 || rc=$?
  if [ "$rc" -ge 128 ]; then
    bad "vulkaninfo with the shim as $p: killed by signal $((rc - 128))"
  elif grep -qE 'deviceName *= *.*(GM45|G45|Intel)' "$OUT/vulkaninfo-$p.txt"; then
    bad "g4vk did not refuse $p: $(grep -m1 deviceName "$OUT/vulkaninfo-$p.txt")"
  else
    note "platform $p: refused (vulkaninfo exit $rc, no Intel device listed)"
  fi
done

# --- 3. dEQP ---------------------------------------------------------------------
if [ "$NODEQP" = "0" ]; then
  log "3. dEQP-VK under the shim: $GROUPS_LIST"
  WRAP="$RAW/deqp-vk-shim.sh"
  cat > "$WRAP" <<EOF
#!/bin/sh
export LD_PRELOAD="$SHIM" INTEL_STUB_GPU_PLATFORM=g4x DRM_SHIM_SYNCOBJ=1
export VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" LD_LIBRARY_PATH="$LIB"
export MESA_DEBUG=silent
exec "$DEQP_VK" "\$@"
EOF
  chmod +x "$WRAP"
  CASELIST="$RAW/vk-main.txt"
  zstd -dcq "$X200_STAGE_ROOT/cts-$MARCH/mustpass/vk-main.txt.zst" > "$CASELIST"
  IFS=',' read -r -a GROUP_ARR <<< "$GROUPS_LIST"
  for g in "${GROUP_ARR[@]}"; do
    T0=$SECONDS
    rc=0
    (cd "$RAW" && "$RUNNER" run --deqp "$WRAP" --caselist "$CASELIST" --output "$RAW/$g" \
        --include-tests "dEQP-VK\\.${g//./\\.}\\..*" --jobs "$JOBS" --timeout "$TIMEOUT" \
        --fraction "$FRACTION" --renderer-check 'GM45' --summary-limit 10 -- \
        --deqp-archive-dir="$X200_STAGE_ROOT/cts-$MARCH" --deqp-log-images=disable \
        --deqp-log-shader-sources=disable) > "$RAW/$g.log" 2>&1 || rc=$?
    if [ ! -f "$RAW/$g/results.csv" ]; then
      bad "deqp-runner $g produced no results (exit $rc, $RAW/$g.log)"
      tail -n 20 "$RAW/$g.log" || true
      continue
    fi
    mkdir -p "$OUT/$g"
    cp "$RAW/$g/results.csv" "$OUT/$g/"
    if [ -f "$RAW/$g/failures.csv" ]; then cp "$RAW/$g/failures.csv" "$OUT/$g/"; fi
    echo "$((SECONDS - T0))" > "$OUT/$g/wall-seconds"
    note "group $g: $(wc -l < "$RAW/$g/results.csv") cases, $((SECONDS - T0)) s"
  done

  # Reference run.
  REF=""
  if [ "$AGAINST" = "none" ]; then
    REF=""
  elif [ -n "$AGAINST" ]; then
    [ -d "$AGAINST" ] || die "--against $AGAINST: no such directory"
    REF="$AGAINST"
  else
    REF="$(find "$RESULTS_ROOT" -mindepth 3 -maxdepth 3 -name VERDICT -print0 2>/dev/null |
           xargs -0 -r grep -l '^PASS' 2>/dev/null | xargs -r -n1 dirname | grep -v "/$STAMP\$" |
           while read -r d; do printf '%s %s\n' "$(basename "$d")" "$d"; done | LC_ALL=C sort | tail -n 1 | cut -d' ' -f2- || true)"
  fi
  note "reference: ${REF:-none}"

  CMP_RC=0
  python3 - "$OUT" "${REF:-}" "$GROUPS_LIST" <<'PYEOF' | tee -a "$SUMMARY" || CMP_RC=$?
import csv, os, re, sys

out, ref, groups = sys.argv[1], sys.argv[2], sys.argv[3].split(",")
# Known shim-only (or recorded) crash/timeout classes, driver/STATUS.md:
KNOWN = [
    # M5b/M6: occlusion queries never become available under the shim; the
    # WAIT cases end in VK_ERROR_DEVICE_LOST after the 10 s bound (Crash).
    (r"^dEQP-VK\.query_pool\.occlusion_query\..*wait", "occlusion query WAIT under the shim (STATUS M5b)"),
    # M5b part 2/M6: device lost left by an earlier occlusion query of the process.
    (r"^dEQP-VK\.pipeline\.monolithic\.image\..*r16g16b16a16_sfloat\.count_1\.size\.13x13$",
     "device lost from an earlier occlusion query (STATUS M5b part 2)"),
    # M5b part 2: the CTS calls vkCreateRenderPass2 without the extension.
    (r"^dEQP-VK\.renderpass2\..*mixed_sample_count_subpasses", "CTS calls a NULL vkCreateRenderPass2 (STATUS M5b part 2)"),
]
BAD = {"Crash", "Timeout", "Missing"}
PASSLIKE = {"Pass", "UnexpectedPass"}

def load(path):
    r = {}
    if os.path.isfile(path):
        with open(path) as f:
            for row in csv.reader(f):
                if len(row) >= 2:
                    r[row[0]] = row[1]
    return r

def known(name):
    for rx, why in KNOWN:
        if re.search(rx, name):
            return why
    return None

failed = False
for g in groups:
    cur = load(os.path.join(out, g, "results.csv"))
    if not cur:
        continue
    counts = {}
    for s in cur.values():
        counts[s] = counts.get(s, 0) + 1
    print("  %-34s %s" % (g, ", ".join("%s %d" % kv for kv in sorted(counts.items()))))
    old = load(os.path.join(ref, g, "results.csv")) if ref else {}
    regress, newbad, fixed, flakes, known_hits = [], [], 0, [], []
    for name, s in sorted(cur.items()):
        o = old.get(name)
        if s in BAD and o != s:
            why = known(name)
            if why:
                known_hits.append((name, s, why))
            else:
                newbad.append((name, s, o))
        if o in PASSLIKE and s not in PASSLIKE and s not in BAD:
            if s in ("Flake", "KnownFlake"):
                flakes.append(name)
            else:
                regress.append((name, s))
        if o is not None and o not in PASSLIKE and s in PASSLIKE:
            fixed += 1
    if ref and not old:
        print("    no reference results for this group: crash/timeout check only")
    for name, s, o in newbad[:20]:
        print("    FAIL %s %s%s" % (s, name, " (reference: %s)" % o if o else ""))
    for name, s in regress[:20]:
        print("    FAIL Pass -> %s %s" % (s, name))
    if len(newbad) + len(regress) > 40:
        print("    ... %d more" % (len(newbad) + len(regress) - 40))
    for name, s, why in known_hits[:5]:
        print("    known: %s %s: %s" % (s, name, why))
    if len(known_hits) > 5:
        print("    known: %d more" % (len(known_hits) - 5))
    for name in flakes[:10]:
        print("    flake (not counted): %s" % name)
    if old:
        print("    against the reference: %d Pass -> non-Pass, %d new crash/timeout, %d non-Pass -> Pass, %d flakes"
              % (len(regress), len(newbad), fixed, len(flakes)))
    if regress or newbad:
        failed = True
sys.exit(1 if failed else 0)
PYEOF
  if [ "$CMP_RC" != "0" ]; then bad "dEQP results outside the gate (above)"; fi
fi

if [ "$FAILED" = "0" ]; then echo PASS > "$OUT/VERDICT"; else echo FAIL > "$OUT/VERDICT"; fi
note "verdict: $(cat "$OUT/VERDICT") ($OUT)"
exit "$FAILED"
