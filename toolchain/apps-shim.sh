#!/usr/bin/env bash
# First run of the release applications on g4vk without hardware: the
# application runs in the container against g4vk under a drm-shim, with a
# window on Xvfb.  The shim executes nothing, so no picture is judged; the
# point is what the application asks of the driver: every message g4vk logs
# (refusals, unimplemented paths, invalid-usage reports), every assert or
# crash, and every finding of the command-stream validator over the
# execbufs the application submitted.  docs/release-apps.md.
#
# How a swapchain works here: Xvfb has no DRI3, and the shims have no
# dma-buf passing, so the common WSI runs with MESA_VK_WSI_DEBUG=sw: the
# swapchain images are linear CPU-mapped images of the driver and presents
# are X11 PutImage/SHM copies.  Rendering goes through the same driver paths
# as on the laptop; only the scanout allocation (X-tiled, dma-buf) differs.
#
# Runs INSIDE the ubuntu:22.04 container (run.ps1 -Action apps-shim), after
# -Action mesa (or validate, which builds the modelling shim and the
# checker), -Action vulkan-tools and -Action apps.
#
# Results: $X200_OUT/apps-shim/<UTC time>/<workload>/
#   app.log         stdout+stderr of the application
#   driver.txt      the lines g4vk and Mesa logged, with counts
#   gdb.txt         with --gdb: backtrace of every driver log call and the
#                   features/extensions of vkCreateDevice
#   validate.txt    g4vk-batchcheck summary over the captures (modelling shim)
#   STATUS          exit status / signal of the application
# Exit status: 0 every workload ran and exited cleanly, 1 otherwise, 2 setup.
set -euo pipefail

# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
# shellcheck source=apps/apps-common.sh
. "$X200_TOOLCHAIN_DIR/apps/apps-common.sh"
die() { printf 'ERROR: %s\n' "$*" >&2; exit 2; }

usage() {
  cat <<'EOF'
usage: apps-shim.sh [options]

  --only LIST      comma-separated workloads (default: vkcube,quake3e,mpv)
                   known: vkcube, quake3e, quake3e-fbo, vkquake, mpv
  --shim noop|val  drm-shim (default: val when it is staged, else noop)
  --gdb            run each workload a second time under gdb for the call
                   site of every driver message
  --seconds N      time limit per workload (default 90)
  --march ARCH     selects the stage trees (default core2)
  --keep           keep the capture files
  -h, --help
EOF
}

MARCH="${X200_MARCH:-core2}" ONLY="vkcube,quake3e,mpv" SHIMKIND="" GDB=0 SECONDS_MAX=90 KEEP=0
DRIVER="${X200_DRIVER_DIR:-/driver}"
while [ $# -gt 0 ]; do
  case "$1" in
    --only) ONLY="$2"; shift 2 ;;
    --shim) SHIMKIND="$2"; shift 2 ;;
    --gdb) GDB=1; shift ;;
    --seconds) SECONDS_MAX="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --keep) KEEP=1; shift ;;
    --jobs) shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
  esac
done

init_dirs
PREFIX="$X200_STAGE_ROOT/mesa-$MARCH/opt/x200-mesa"
LIB="$PREFIX/lib"
ICD="$PREFIX/share/vulkan/icd.d/intel_gen4_icd.json"
APPS="$X200_STAGE_ROOT/apps-$MARCH/bin"
VKTOOLS="$X200_STAGE_ROOT/vktools-$MARCH/bin"
CHECK="$X200_BUILD_ROOT/mesa-$MARCH-g4val/src/intel/vulkan_gen4/validate/g4vk-batchcheck"
[ -f "$ICD" ] && [ -f "$LIB/libvulkan_intel_gen4.so" ] || die "no g4vk in $PREFIX (run -Action mesa)"

if [ -z "$SHIMKIND" ]; then
  if [ -f "$LIB/libg4vk_val_drm_shim.so" ]; then SHIMKIND=val; else SHIMKIND=noop; fi
fi
case "$SHIMKIND" in
  val)  SHIM="$LIB/libg4vk_val_drm_shim.so" ;;
  noop) SHIM="$LIB/libintel_noop_drm_shim.so" ;;
  *) die "--shim must be noop or val" ;;
esac
[ -f "$SHIM" ] || die "no $SHIM"

PKGS=(xvfb xauth x11-utils libsdl2-2.0-0 libvorbisfile3)
[ "$GDB" = "1" ] && PKGS+=(gdb)
case ",$ONLY," in *,mpv,*) PKGS+=(mpv) ;; esac
apps_apt_install "${PKGS[@]}"

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT="$X200_OUT/apps-shim/$STAMP"
WORK="$X200_APPS_ROOT/shim-run/$STAMP"
mkdir -p "$OUT" "$WORK"
{
  echo "apps-shim $STAMP"
  echo "shim=$SHIMKIND ($SHIM)"
  sed -n 's/^g4vk_driver_tree_sha256=/driver_build=g4vk-/p; s/^mesa_commit=/mesa_commit=/p' \
    "$PREFIX/X200-BUILD-INFO.txt" 2>/dev/null || true
  cat "$X200_STAGE_ROOT/apps-$MARCH/X200-BUILD-INFO.txt" 2>/dev/null || true
} > "$OUT/info.txt"

# --- X server ------------------------------------------------------------------
export DISPLAY=:99
Xvfb "$DISPLAY" -screen 0 1280x800x24 -nolisten tcp > "$WORK/xvfb.log" 2>&1 &
XVFB_PID=$!
trap 'kill "$XVFB_PID" 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do
  xdpyinfo > /dev/null 2>&1 && break
  sleep 0.1
done
xdpyinfo > /dev/null 2>&1 || die "Xvfb did not start ($WORK/xvfb.log)"

# --- game data (freely redistributable only; kept in the volume) ---------------
OA_BASE=""
prepare_openarena() {
  # The upstream OpenArena 0.8.8 archive (GPL-2).  The jammy data packages
  # (openarena-088-data and friends) do not work with Quake3e: their
  # vm/*.qvm files are 29-byte stubs, because the distribution's own engine
  # loads native game libraries instead ("VM_Create on UI failed").
  local d="$X200_APPS_ROOT/data/oa"
  load_versions
  apps_apt_install unzip
  apps_fetch "$OPENARENA_URL" "$OPENARENA_SHA256" "$d/openarena-0.8.8.zip"
  if [ ! -f "$d/openarena-0.8.8/baseoa/pak0.pk3" ]; then
    unzip -q -o "$d/openarena-0.8.8.zip" -d "$d"
  fi
  OA_BASE="$d/openarena-0.8.8"
  [ -f "$OA_BASE/baseoa/pak0.pk3" ] || die "no baseoa/pak0.pk3 under $OA_BASE"
}
LQ_BASE=""
prepare_librequake() {
  local d="$X200_APPS_ROOT/data/librequake"
  apps_apt_install unzip
  apps_fetch "$LIBREQUAKE_URL" "${LIBREQUAKE_SHA256:-}" "$d/full.zip"
  if [ ! -d "$d/base/id1" ]; then
    mkdir -p "$d/base"
    unzip -q -o "$d/full.zip" -d "$d/unzip"
    local id1
    id1="$(dirname "$(find "$d/unzip" -iname 'pak0.pak' | head -n 1)")"
    [ -n "$id1" ] || die "no pak0.pak in the LibreQuake archive"
    cp -a "$id1" "$d/base/id1"
  fi
  LQ_BASE="$d/base"
}

# --- one workload ----------------------------------------------------------------
# run_workload <name> <command...>
FAILED=0
run_workload() {
  local name="$1"; shift
  local o="$OUT/$name" w="$WORK/$name"
  mkdir -p "$o" "$w/home" "$w/cap"
  log "workload $name: $*"
  printf '%s\n' "$*" > "$o/command.txt"
  local -a env=(
    env "HOME=$w/home" "XDG_RUNTIME_DIR=$w/home" "DISPLAY=$DISPLAY"
    "LD_LIBRARY_PATH=$LIB" "VK_DRIVER_FILES=$ICD" "VK_ICD_FILENAMES=$ICD"
    "INTEL_STUB_GPU_PLATFORM=g4x" "MESA_VK_WSI_DEBUG=sw" "DRM_SHIM_SYNCOBJ=1"
    "MESA_SHADER_CACHE_DISABLE=true" "SDL_AUDIODRIVER=dummy"
    "G4VAL_MOVE=none"
  )
  [ "$SHIMKIND" = "val" ] && env+=("G4VAL_CAPTURE=$w/cap" "G4VAL_CAPTURE_MAXBO=4096")
  local rc=0
  (cd "$w" && timeout -s INT -k 10 "$SECONDS_MAX" "${env[@]}" "LD_PRELOAD=$SHIM" "$@" \
     > "$o/app.log" 2>&1) || rc=$?
  case "$rc" in
    0) echo "exit 0" > "$o/STATUS" ;;
    124) echo "time limit ($SECONDS_MAX s), stopped with SIGINT" > "$o/STATUS" ;;
    *) echo "exit $rc$( [ "$rc" -gt 128 ] && echo " (signal $((rc - 128)))")" > "$o/STATUS"; FAILED=1 ;;
  esac
  # Driver and Mesa messages, with counts.
  grep -a -E 'g4vk|MESA|vulkan:|WARNING: |Assertion|assert|not implemented|FINISHME' "$o/app.log" |
    sed -E 's/0x[0-9a-f]+/0xN/g' | sort | uniq -c | sort -rn > "$o/driver.txt" || true
  # Command-stream validation of what the application submitted.
  if [ "$SHIMKIND" = "val" ]; then
    local n
    n="$(find "$w/cap" -type f | wc -l)"
    if [ "$n" -gt 0 ] && [ -x "$CHECK" ]; then
      find "$w/cap" -type f | sort -V > "$w/caps.txt"
      xargs -a "$w/caps.txt" "$CHECK" check --every --brief --summary \
        --waivers "$DRIVER/ci/g4val-waivers.txt" --jsonl "$o/findings.jsonl" \
        > "$o/validate.txt" 2>&1 || true
    else
      echo "captures: $n, checker: $CHECK $( [ -x "$CHECK" ] || echo '(missing)')" > "$o/validate.txt"
    fi
    echo "captures: $n" >> "$o/STATUS"
  fi
  if [ "$GDB" = "1" ]; then
    cat > "$w/gdb.cmd" <<EOF
set pagination off
set confirm off
set breakpoint pending on
set print pretty on
handle SIGPIPE SIGUSR1 SIGUSR2 nostop noprint pass
set exec-wrapper env LD_PRELOAD=$SHIM
break mesa_log_v
commands
  silent
  printf "=== driver message: %s\n", format
  bt 14
  continue
end
break vk_device_init
commands
  silent
  printf "=== vkCreateDevice\n"
  set \$i = 0
  while \$i < pCreateInfo->enabledExtensionCount
    printf "extension %s\n", pCreateInfo->ppEnabledExtensionNames[\$i]
    set \$i = \$i + 1
  end
  if pCreateInfo->pEnabledFeatures
    print *pCreateInfo->pEnabledFeatures
  end
  continue
end
run
bt 14
EOF
    (cd "$w" && timeout -s INT -k 10 "$((SECONDS_MAX * 3))" "${env[@]}" \
       gdb -q -batch -x "$w/gdb.cmd" --args "$@" > "$o/gdb.txt" 2>&1) || true
  fi
  [ "$KEEP" = "1" ] || rm -rf "$w/cap"
  printf '  %s: %s\n' "$name" "$(tr '\n' ' ' < "$o/STATUS")"
}

want() { case ",$ONLY," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }

Q3_COMMON=(
  +set fs_basegame baseoa +set com_introplayed 1 +set s_initsound 0 +set in_nograb 1
  +set r_fullscreen 0 +set r_mode -1 +set r_customwidth 1280 +set r_customheight 800
  +set r_swapInterval 0 +set sv_pure 0 +set com_maxfps 0 +set cl_renderer vulkan
)

if want vkcube; then
  [ -x "$VKTOOLS/vkcube" ] || die "no $VKTOOLS/vkcube (run -Action vulkan-tools)"
  run_workload vkcube "$VKTOOLS/vkcube" --c 120
fi
if want quake3e || want quake3e-fbo; then
  [ -x "$APPS/quake3e" ] || die "no $APPS/quake3e (run -Action apps)"
  prepare_openarena
fi
if want quake3e; then
  # Defaults: one pass straight to the swapchain.  A map with bots, 600
  # frames, then quit.
  run_workload quake3e "$APPS/quake3e" +set fs_basepath "$OA_BASE" +set fs_homepath "$WORK/quake3e/home/q3" \
    "${Q3_COMMON[@]}" +set bot_enable 1 +set g_spSkill 1 +devmap oa_dm1 +addbot sarge 1 +wait 600 +quit
fi
if want quake3e-fbo; then
  # The optional paths: offscreen framebuffer with 4x multisampling, bloom
  # and HDR targets, anisotropic filtering.
  run_workload quake3e-fbo "$APPS/quake3e" +set fs_basepath "$OA_BASE" +set fs_homepath "$WORK/quake3e-fbo/home/q3" \
    "${Q3_COMMON[@]}" +set r_fbo 1 +set r_ext_multisample 4 +set r_bloom 1 +set r_hdr 1 \
    +set r_ext_texture_filter_anisotropic 1 +set r_ext_max_anisotropy 16 \
    +devmap oa_dm1 +wait 600 +quit
fi
if want vkquake; then
  [ -x "$APPS/vkquake" ] || die "no $APPS/vkquake (run -Action apps -ScriptArgs '--with','quake3e,vkquake')"
  load_versions
  prepare_librequake
  run_workload vkquake "$APPS/vkquake" -basedir "$LQ_BASE" -window -width 1280 -height 800 -nosound \
    +r_gpulightmapupdate 0 +r_waterwarpcompute 0 +r_waterwarp 0 +vid_fsaa 0 +map e1m1
fi
if want mpv; then
  # The jammy package (mpv 0.34.1, libplacebo 4.192.1) on a generated test
  # picture: no media file is needed.
  run_workload mpv mpv --no-config --vo=gpu --gpu-api=vulkan --gpu-context=x11vk --no-audio \
    --frames=120 --msg-level=all=v 'av://lavfi:testsrc=size=640x360:rate=25'
fi

{
  echo
  for d in "$OUT"/*/; do
    n="$(basename "$d")"
    echo "== $n: $(tr '\n' ' ' < "$d/STATUS")"
    echo "   driver messages: $(wc -l < "$d/driver.txt") distinct"
    head -n 12 "$d/driver.txt" | sed 's/^/   /'
    [ -f "$d/validate.txt" ] && tail -n 6 "$d/validate.txt" | sed 's/^/   | /'
  done
} | tee -a "$OUT/info.txt"
[ "$KEEP" = "1" ] || rm -rf "$WORK"
echo "results: $OUT"
exit "$FAILED"
