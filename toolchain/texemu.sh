#!/usr/bin/env bash
# Lowering-equivalence harness for g4vk's texture lowering (g4vk_nir_tex.c).
# Runs INSIDE the ubuntu:22.04 container (run.ps1 -Action texemu).
#
# A separate lavapipe build, from its own source copy and build directory
# (never the normal Mesa build), with
# driver/src/intel/vulkan_gen4/sim/texemu/lavapipe-texemu.patch applied and
# g4vk_nir_tex.c compiled in unchanged. With G4VK_TEXEMU set, every vertex
# and fragment shader with a lookup g4vk emulates (cube maps, gathers,
# array shadow compares, textureQueryLod, integer VS textureLod/Grad) is
# lowered at draw time with the key g4vk would compute from the bound views
# and samplers, cube views are created as 2D arrays of their faces (as g4vk
# samples them), and llvmpipe runs the result. dEQP-VK judges each case on
# plain lavapipe, on the lowered path (G4VK_TEXEMU=1: hardware filter inside
# a face, software path at the face edges) and with every filtered cube
# lookup on the software path (G4VK_TEXEMU=soft, G4VK_DEBUG=cubesoft in the
# driver).
#
# What it proves: the lowering's arithmetic (face selection, cube LOD,
# seamless edges, per-texel compares and PCF weights, gathers, level
# selection) agrees with the CTS reference wherever plain lavapipe does.
# What it does not: elk code generation, Gen4 sampler message behaviour
# (sample_l LOD, ld of sRGB, TCM_CLAMP), the mask stack, or hangs. Those
# need the X200s.
#
# Verdict PASS (exit 0): no case that passes on plain lavapipe fails, crashes
# or times out on a lowered mode. FAIL: exit 1. Setup error: exit 2.
# Results: $X200_OUT/texemu/<UTC time>/ (artifacts\texemu\ on the host):
# summary.txt, VERDICT, <set>/<mode>/results.csv and failures.csv.
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
die() { printf 'ERROR: %s\n' "$*" >&2; exit 2; }

# The case sets of the cube/shadow/gather work (docs/toolchain.md section 10).
# "@N": every N-th case (the lowered modes cost about 1-2 s per case in
# variant compiles); plain 2D shadow lookups are not lowered.
DEFAULT_SETS="shadow=dEQP-VK\\.texture\\.shadow\\.(cube|2d_array|1d_array)\\..*@6
gather=dEQP-VK\\.glsl\\.texture_gather\\..*@8
functions=dEQP-VK\\.glsl\\.texture_functions\\..*(cube|shadow).*@4
filtering_cube=dEQP-VK\\.texture\\.filtering\\.cube\\..*@4
mipmap_cube=dEQP-VK\\.texture\\.mipmap\\.cube.*
image_view=dEQP-VK\\.pipeline\\.monolithic\\.image_view\\.view_type\\.cube.*|dEQP-VK\\.api\\.image.*view.*@80
query_lod=dEQP-VK\\..*texturequerylod.*
explicit_lod=dEQP-VK\\.texture\\.explicit_lod\\..*@2
wrap_lod=dEQP-VK\\.glsl\\.texture_functions\\.(texturelod|texturegrad|textureprojlod|textureprojgrad)[a-z]*\\.(.*\\.)?sampler(1d|2d|3d)(array)?_(fixed|float)_(fragment|vertex)
srgb_cube=dEQP-VK\\.texture\\.filtering\\.cube\\.formats\\.a8b8g8r8_srgb\\..*seamless"

usage() {
  cat <<EOF
usage: texemu.sh [options]

  --sets SPEC       newline- or ';'-separated name=regex list over dEQP-VK case
                    names (default: shadow, gather, functions, filtering_cube,
                    mipmap_cube, image_view, query_lod, explicit_lod,
                    wrap_lod, srgb_cube)
  --only NAMES      comma-separated subset of the set names
  --baseline        instead: one set "baseline", the entries of
                    driver/ci/g4vk-gm45-fails.txt this work targets (cube,
                    NPOT REPEAT explicit LOD), every case
  --modes LIST      comma-separated: plain, emu, soft (default all three)
  --fraction N      run every N-th case (default 1)
  --jobs N          build and deqp-runner jobs (default from the memory cap)
  --timeout S       per-case timeout (default 180)
  --slice K/N       run the K-th of N slices of every set (deqp-runner
                    --fraction-start; one container hold each, see below)
  --out DIR         result directory to add to (default: a new one per run);
                    slices of one run share it, the comparison reads them all
  --compare-only    no runs: compare what --out DIR holds
  --build-only      build the harness lavapipe and stop
  --no-build        use the existing harness build
  --clean           remove the harness build directory first
  --driver DIR      driver tree (default /driver)
  --march ARCH      selects the CTS stage tree (default core2)
  -h, --help
EOF
}

SETS="$DEFAULT_SETS" ONLY="" MODES="plain,emu,soft" FRACTION=1 JOBS="" TIMEOUT=180
BUILD_ONLY=0 NO_BUILD=0 CLEAN=0 BASELINE=0 SLICE=1/1 OUT_DIR="" COMPARE_ONLY=0
# Baseline entries (driver/ci/g4vk-gm45-fails.txt) the cube/NPOT work
# targets: docs/release-1.0.md rows A-G and O.
BASELINE_RX='dEQP-VK\.(texture\.filtering\.cube\.|glsl\.texture_gather\.graphics\.basic\.cube\.|texture\.shadow\.cube\.|texture\.mipmap\.cubemap\.|glsl\.texture_functions\.texture(lod|grad)\.[iu]samplercube_vertex|texture\.explicit_lod\.2d\.sizes\.|image\.sample_texture\..*cubemap)'
MARCH="${X200_MARCH:-core2}" DRIVER="${X200_DRIVER_DIR:-/driver}"
while [ $# -gt 0 ]; do
  case "$1" in
    --sets) SETS="$(printf '%s' "$2" | tr ';' '\n')"; shift 2 ;;
    --only) ONLY="$2"; shift 2 ;;
    --modes) MODES="$2"; shift 2 ;;
    --fraction) FRACTION="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --baseline) BASELINE=1; shift ;;
    --slice) SLICE="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --compare-only) COMPARE_ONLY=1; shift ;;
    --build-only) BUILD_ONLY=1; shift ;;
    --no-build) NO_BUILD=1; shift ;;
    --clean) CLEAN=1; shift ;;
    --driver) DRIVER="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

load_versions
require_jammy
init_dirs
JOBS="${JOBS:-$(default_jobs 2)}"

MAIN_SRC="$X200_SRC_ROOT/mesa"
SRC="$X200_SRC_ROOT/mesa-texemu"
BUILD="$X200_BUILD_ROOT/lvp-texemu"
HOOK="$DRIVER/src/intel/vulkan_gen4/sim/texemu"
TEXDIR=src/gallium/frontends/lavapipe/texemu
DEQP_VK="$X200_STAGE_ROOT/cts-$MARCH/deqp-vk"
RUNNER="${DEQP_RUNNER:-$X200_WORK/tools/deqp-runner/bin/deqp-runner}"

[ -f "$HOOK/lavapipe-texemu.patch" ] && [ -f "$HOOK/lvp_texemu.c" ] || die "no harness sources in $HOOK"
f="$(grep -lI $'\r' "$HOOK"/* "$DRIVER"/src/intel/vulkan_gen4/g4vk_nir_tex.[ch] || true)"
[ -z "$f" ] || die "CRLF line endings in: $f"

# --- build ---------------------------------------------------------------------
# The sources of a harness build (patch, hook, lowering): their hash is
# stamped into the build directory, and a run checks it against the mounted
# tree (a --no-build run whose stamp differs builds first).
SRC_SHA="$(cat "$HOOK/lavapipe-texemu.patch" "$HOOK/lvp_texemu.c" \
             "$DRIVER/src/intel/vulkan_gen4/g4vk_nir_tex.c" \
             "$DRIVER/src/intel/vulkan_gen4/g4vk_nir_tex.h" | sha256sum | cut -c1-12)"
STAMP_FILE="$BUILD/x200-texemu-sources"
if [ "$NO_BUILD" = "1" ] && [ "$(cat "$STAMP_FILE" 2>/dev/null)" != "$SRC_SHA" ]; then
  log "harness build is not of these sources (stamp $(cat "$STAMP_FILE" 2>/dev/null || echo none), tree $SRC_SHA): building"
  NO_BUILD=0
fi
if [ "$NO_BUILD" = "0" ]; then
  # Own source copy at the pinned commit, sharing the objects of the main
  # Mesa checkout in the volume (which carries the g4vk overlay as local
  # changes; the copy is a clean checkout of the commit).
  if [ ! -d "$SRC/.git" ]; then
    if [ -d "$MAIN_SRC/.git" ]; then
      log "creating $SRC from $MAIN_SRC (shared objects)"
      git clone -q --shared --no-checkout "$MAIN_SRC" "$SRC"
    else
      fetch_pinned "$SRC" "$MESA_REPO" "$MESA_COMMIT"
    fi
  fi
  if ! git -C "$SRC" cat-file -e "$MESA_COMMIT^{commit}" 2>/dev/null; then
    git -C "$SRC" fetch -q --depth 1 "$MESA_REPO" "$MESA_COMMIT"
  fi
  log "resetting $SRC to $MESA_COMMIT"
  git -C "$SRC" -c advice.detachedHead=false checkout -q -f --detach "$MESA_COMMIT"
  git -C "$SRC" clean -q -fdx -- src/gallium/frontends/lavapipe
  log "applying lavapipe-texemu.patch"
  git -C "$SRC" apply --whitespace=nowarn "$HOOK/lavapipe-texemu.patch"
  mkdir -p "$SRC/$TEXDIR"
  cp "$HOOK/lvp_texemu.c" "$DRIVER/src/intel/vulkan_gen4/g4vk_nir_tex.c" \
     "$DRIVER/src/intel/vulkan_gen4/g4vk_nir_tex.h" "$SRC/$TEXDIR/"

  if [ "$CLEAN" = "1" ]; then rm -rf "$BUILD"; fi
  MESON_ARGS=(
    --native-file "$X200_TOOLCHAIN_DIR/native-x200.ini"
    --buildtype debugoptimized       # assertions and NIR validation stay on
    --wrap-mode nodownload
    -Dgallium-drivers=llvmpipe
    -Dvulkan-drivers=swrast
    -Dplatforms=x11
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false
    -Dgles1=disabled -Dgles2=disabled
    -Dllvm=enabled -Dshared-llvm=enabled
    -Dspirv-tools=enabled
    -Dgallium-va=disabled -Dgallium-rusticl=false
    -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled
    -Ddisplay-info=disabled -Dzstd=enabled -Dshader-cache=disabled
    -Dhtml-docs=disabled -Dperfetto=false -Dbuild-tests=false
    -Dtools=
  )
  log "meson setup $BUILD"
  if [ -f "$BUILD/build.ninja" ]; then
    meson setup --reconfigure "$BUILD" "$SRC" "${MESON_ARGS[@]}" > "$BUILD.meson.log" 2>&1 ||
      { tail -n 40 "$BUILD.meson.log"; die "meson setup failed"; }
  else
    meson setup "$BUILD" "$SRC" "${MESON_ARGS[@]}" > "$BUILD.meson.log" 2>&1 ||
      { tail -n 40 "$BUILD.meson.log"; die "meson setup failed"; }
  fi
  log "ninja (jobs $JOBS)"
  rc=0
  ninja -C "$BUILD" -j "$JOBS" src/gallium/targets/lavapipe/libvulkan_lvp.so \
        "src/gallium/targets/lavapipe/lvp_devenv_icd.$(uname -m).json" > "$BUILD.ninja.log" 2>&1 || rc=$?
  grep -E 'warning:|error:|FAILED' "$BUILD.ninja.log" | head -n 60 || true
  [ "$rc" = "0" ] || die "ninja failed ($BUILD.ninja.log)"
  W="$(grep -cE "lavapipe/texemu/[^:]*:[0-9]+:[0-9]+: warning:" "$BUILD.ninja.log" || true)"
  log "harness build done; warnings in the harness sources (lavapipe/texemu/): $W"
  echo "$SRC_SHA" > "$STAMP_FILE"
fi
ICD="$BUILD/src/gallium/targets/lavapipe/lvp_devenv_icd.$(uname -m).json"
[ -f "$ICD" ] || die "no harness build ($ICD): run without --no-build"
if [ "$BUILD_ONLY" = "1" ]; then exit 0; fi

[ -x "$DEQP_VK" ] || die "no $DEQP_VK: run toolchain/run.ps1 -Action cts"
[ -x "$RUNNER" ] || die "no deqp-runner at $RUNNER"

# --- runs ----------------------------------------------------------------------
STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT="${OUT_DIR:-$X200_OUT/texemu/$STAMP}"
SK="${SLICE%/*}" SN="${SLICE#*/}"
[ "$SK" -ge 1 ] && [ "$SK" -le "$SN" ] 2>/dev/null || die "--slice $SLICE: K/N with 1 <= K <= N"
RAW="$X200_WORK/texemu/last"
rm -rf "$RAW"
mkdir -p "$OUT" "$RAW"
SUMMARY="$OUT/summary.txt"
note() { printf '%s\n' "$*" | tee -a "$SUMMARY"; }
note "g4vk lowering-equivalence harness, $(date -u +%Y-%m-%dT%H:%M:%SZ)"
[ "$(cat "$STAMP_FILE" 2>/dev/null)" = "$SRC_SHA" ] || die "harness build stamp does not match the sources ($SRC_SHA)"
note "harness sources $SRC_SHA (build stamp verified); g4vk_nir_tex.c sha256 $(sha256sum "$DRIVER/src/intel/vulkan_gen4/g4vk_nir_tex.c" | cut -c1-12), fraction $FRACTION, slice $SLICE"

CASELIST="$RAW/vk-main.txt"
zstd -dcq "$X200_STAGE_ROOT/cts-$MARCH/mustpass/vk-main.txt.zst" > "$CASELIST"

for mode in ${MODES//,/ }; do
  case "$mode" in
    plain) EMU=0 ;;
    emu) EMU=1 ;;
    soft) EMU=soft ;;
    *) die "unknown mode $mode" ;;
  esac
  cat > "$RAW/deqp-vk-$mode.sh" <<EOF
#!/bin/sh
export VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD"
export G4VK_TEXEMU=$EMU MESA_DEBUG=silent LP_NUM_THREADS=0
exec "$DEQP_VK" "\$@"
EOF
  chmod +x "$RAW/deqp-vk-$mode.sh"
done

if [ "$BASELINE" = "1" ]; then
  BL="$DRIVER/ci/g4vk-gm45-fails.txt"
  [ -f "$BL" ] || die "no $BL"
  cut -d, -f1 "$BL" | grep -E "^$BASELINE_RX" | sed 's/[.]/\\./g' > "$RAW/baseline.names"
  note "baseline set: $(wc -l < "$RAW/baseline.names") entries of $BL"
  # Since hw-int14 no such entry is left (rows G and O pass on the X200s).
  [ -s "$RAW/baseline.names" ] || die "no texture entries left in $BL; use the default sets"
  SETS="baseline=^($(paste -sd'|' "$RAW/baseline.names"))$"
  ONLY=""
fi

SET_NAMES=()
if [ "$COMPARE_ONLY" = "1" ]; then
  [ -n "$OUT_DIR" ] || die "--compare-only needs --out DIR"
  for d in "$OUT"/*/; do [ -d "$d" ] && SET_NAMES+=("$(basename "$d")"); done
  SETS=""
fi
while IFS= read -r line; do
  [ -n "$line" ] || continue
  name="${line%%=*}" rx="${line#*=}" frac="$FRACTION"
  # name=regex@N: every N-th case of that set (times --fraction).
  case "$rx" in *@[0-9]*) frac=$(( ${rx##*@} * FRACTION )); rx="${rx%@*}" ;; esac
  if [ -n "$ONLY" ] && ! printf ',%s,' "$ONLY" | grep -q ",$name,"; then continue; fi
  SET_NAMES+=("$name")
  printf '%s\n' "$rx" > "$RAW/$name.regex"
  for mode in ${MODES//,/ }; do
    T0=$SECONDS
    rc=0
    (cd "$RAW" && "$RUNNER" run --deqp "$RAW/deqp-vk-$mode.sh" --caselist "$CASELIST" \
        --output "$RAW/$name/$mode" --include-tests "$rx" --jobs "$JOBS" --timeout "$TIMEOUT" \
        --fraction "$((frac * SN))" --fraction-start "$(( (SK - 1) * frac + 1 ))" --summary-limit 10 -- \
        --deqp-archive-dir="$X200_STAGE_ROOT/cts-$MARCH" --deqp-log-images=disable --deqp-log-shader-sources=disable) \
        > "$RAW/$name.$mode.log" 2>&1 || rc=$?
    if [ ! -f "$RAW/$name/$mode/results.csv" ]; then
      note "set $name, $mode: no results (exit $rc, $RAW/$name.$mode.log)"
      tail -n 20 "$RAW/$name.$mode.log" || true
      continue
    fi
    mkdir -p "$OUT/$name/$mode"
    cp "$RAW/$name/$mode/results.csv" "$OUT/$name/$mode/results.$SK-of-$SN.csv"
    note "set $name, $mode, slice $SK/$SN: $(wc -l < "$RAW/$name/$mode/results.csv") cases (every $frac), $((SECONDS - T0)) s"
  done
done <<< "$SETS"

CMP_RC=0
python3 - "$OUT" "$MODES" "${SET_NAMES[@]}" <<'PYEOF' | tee -a "$SUMMARY" || CMP_RC=$?
import csv, os, sys

import re
out, modes, sets = sys.argv[1], sys.argv[2].split(","), sys.argv[3:]
PASSLIKE = {"Pass", "UnexpectedPass"}
# Cases of features g4vk does not claim, which lavapipe runs: listed, not
# counted against the lowering.
NOT_G4VK = [
    (r"\.image_view_min_lod\.", "VK_EXT_image_view_min_lod (not claimed by g4vk; llvmpipe clamps the lowering's explicit LOD to the view minimum)"),
    (r"\.sparse_", "sparse residency (g4vk: no sparse features)"),
    (r"\.texture[a-z]*clamp", "shaderResourceMinLod (not claimed by g4vk)"),
    (r"non_seamless", "VK_EXT_non_seamless_cube_map (not claimed by g4vk)"),
]

def not_g4vk(name):
    for rx, why in NOT_G4VK:
        if re.search(rx, name):
            return why
    return None

def load(path):
    r = {}
    if os.path.isfile(path):
        with open(path) as f:
            for row in csv.reader(f):
                if len(row) >= 2:
                    r[row[0]] = row[1]
    return r

failed = False
print("\nper set and mode (status counts); 'lost' = Pass on plain lavapipe, not Pass lowered")
for s in sets:
    res = {}
    for m in modes:
        res[m] = {}
        d = os.path.join(out, s, m)
        for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
            if f.startswith("results") and f.endswith(".csv"):
                res[m].update(load(os.path.join(d, f)))
    base = res.get("plain", {})
    for m in modes:
        cur = res[m]
        if not cur:
            print("  %-15s %-5s no results" % (s, m))
            continue
        counts = {}
        for st in cur.values():
            counts[st] = counts.get(st, 0) + 1
        line = ", ".join("%s %d" % kv for kv in sorted(counts.items()))
        if m != "plain" and base:
            lost_all = sorted(n for n, st in base.items() if st in PASSLIKE and cur.get(n) not in PASSLIKE)
            flaky = [n for n in lost_all if cur.get(n) == "Flake"]
            lost = [n for n in lost_all if not not_g4vk(n) and cur.get(n) != "Flake"]
            na = [n for n in lost_all if not_g4vk(n)]
            gained = sorted(n for n, st in cur.items() if st in PASSLIKE and base.get(n) not in PASSLIKE)
            line += "; lost %d, gained %d" % (len(lost), len(gained))
            if na:
                line += ", not g4vk %d" % len(na)
            if flaky:
                line += ", flaky %d (rerun them alone)" % len(flaky)
            print("  %-15s %-5s %s" % (s, m, line))
            for n in flaky[:10]:
                print("      flaky: %s" % n)
            for n in na[:5]:
                print("      not g4vk: %s (%s)" % (n, not_g4vk(n)))
            for n in lost[:25]:
                print("      lost: %s (%s)" % (n, cur.get(n, "Missing")))
            if len(lost) > 25:
                print("      ... %d more" % (len(lost) - 25))
            for n in gained[:5]:
                print("      gained: %s" % n)
            if lost:
                failed = True
        else:
            print("  %-15s %-5s %s" % (s, m, line))
sys.exit(1 if failed else 0)
PYEOF
if [ "$CMP_RC" = "0" ]; then echo PASS > "$OUT/VERDICT"; else echo FAIL > "$OUT/VERDICT"; fi
note "verdict: $(cat "$OUT/VERDICT") ($OUT)"
[ "$CMP_RC" = "0" ]
