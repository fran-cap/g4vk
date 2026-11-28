#!/usr/bin/env bash
# Opt the CURRENT SHELL in to the private X200 Mesa build. System Mesa is not
# touched: everything here is environment variables, undone by `x200_off` or by
# closing the shell.
#
#   source ~/x200-mesa/x200-env.sh            # all ICDs (gen4, hasvk, lavapipe), crocus GL
#   X200_VK=gen4 source ~/x200-mesa/x200-env.sh # the Gen4.5 driver only
#   X200_VK=lvp source ~/x200-mesa/x200-env.sh  # lavapipe only (CPU reference)
#   x200_status                                # show what is active
#   x200_off                                   # restore the previous environment
#
# Knobs (set before sourcing):
#   X200_PREFIX          install root (default: directory containing this file)
#   X200_VK=all|gen4|hasvk|lvp   which Vulkan ICD manifests to expose (default: all)
#   X200_GL=default|crocus|llvmpipe   force a GL driver (default: loader decides)
#   X200_BUNDLED_LOADER=1   prefer the Vulkan loader shipped with x200-vktools
#   X200_QUIET=1         no summary output
#
# Variable names follow third_party/mesa/docs/envvars.rst and docs/install.rst
# ("Running against a local build"): VK_DRIVER_FILES (VK_ICD_FILENAMES is the
# deprecated spelling, still needed by loaders older than 1.3.207 - jammy ships
# 1.3.204), LD_LIBRARY_PATH for libGLX_mesa/libEGL_mesa/libgallium,
# GBM_BACKENDS_PATH, MESA_LOADER_DRIVER_OVERRIDE. LIBGL_DRIVERS_PATH no longer
# exists in Mesa (removed in 24.2, see docs/relnotes/24.2.0.rst).

# This file must be sourced so that it can change the caller's environment.
if [ -n "${BASH_SOURCE:-}" ] && [ "${BASH_SOURCE[0]}" = "$0" ]; then
  echo "x200-env.sh must be sourced:  source ${BASH_SOURCE[0]}" >&2
  exit 2
fi

# A prefix that an earlier activation derived (and exported) must not win over
# the location of the file being sourced now, e.g. ~/x200-mesa first and
# /opt/x200-mesa later in the same shell. A prefix the user set stays.
if [ -n "${_X200_PREFIX_AUTO:-}" ] && [ "${X200_PREFIX:-}" = "$_X200_PREFIX_AUTO" ]; then unset X200_PREFIX; fi
unset _X200_PREFIX_AUTO
_x200_self="${BASH_SOURCE[0]:-$0}"
if [ -z "${X200_PREFIX:-}" ]; then
  X200_PREFIX="$(cd "$(dirname "$_x200_self")" && pwd)"
  _X200_PREFIX_AUTO="$X200_PREFIX"
fi
unset _x200_self

_x200_mesa="$X200_PREFIX/mesa/current"
if [ ! -d "$_x200_mesa/lib" ]; then
  echo "x200-env: no Mesa tree at $_x200_mesa (deploy an x200-mesa-*.tar.* first)" >&2
  unset _x200_mesa
  return 1
fi
_x200_mesa="$(cd "$_x200_mesa" && pwd -P)"

# Undo a previous activation first so that sourcing twice does not stack paths.
if [ -n "${X200_ACTIVE:-}" ] && command -v x200_off >/dev/null 2>&1; then x200_off >/dev/null; fi

# Remember what gets overwritten ("__unset__" = variable did not exist).
for _v in LD_LIBRARY_PATH PATH VK_DRIVER_FILES VK_ICD_FILENAMES GBM_BACKENDS_PATH \
          MESA_LOADER_DRIVER_OVERRIDE LIBGL_ALWAYS_SOFTWARE MESA_SHADER_CACHE_DIR; do
  if eval "[ -n \"\${$_v+x}\" ]"; then eval "_X200_SAVED_$_v=\"\${$_v}\""; else eval "_X200_SAVED_$_v=__unset__"; fi
done
unset _v

_x200_lib="$_x200_mesa/lib"
_x200_icd="$_x200_mesa/share/vulkan/icd.d"

# --- Vulkan ------------------------------------------------------------------
# The manifests are built with -Dvulkan-manifest-per-architecture=false, so
# their library_path is a bare file name that the loader resolves through
# LD_LIBRARY_PATH; nothing needs to be rewritten for the install location.
_x200_vk=""
case "${X200_VK:-all}" in
  gen4)  _x200_vk="$_x200_icd/intel_gen4_icd.json" ;;
  hasvk) _x200_vk="$_x200_icd/intel_hasvk_icd.json" ;;
  lvp)   _x200_vk="$_x200_icd/lvp_icd.json" ;;
  all)   for _f in "$_x200_icd"/*.json; do
           [ -e "$_f" ] && _x200_vk="${_x200_vk:+$_x200_vk:}$_f"
         done; unset _f ;;
  *)     echo "x200-env: X200_VK must be all, gen4, hasvk or lvp" >&2 ;;
esac
if [ -n "$_x200_vk" ]; then
  export VK_DRIVER_FILES="$_x200_vk"
  export VK_ICD_FILENAMES="$_x200_vk"
fi

# --- GL / EGL / GBM ----------------------------------------------------------
# libglvnd (system libGL.so.1 / libEGL.so.1) dlopens libGLX_mesa.so.0 /
# libEGL_mesa.so.0 by soname, so putting our lib dir first is sufficient.
_x200_ld="$_x200_lib"
if [ "${X200_BUNDLED_LOADER:-0}" = "1" ] && [ -d "$X200_PREFIX/vktools/current/lib/vulkan-loader" ]; then
  _x200_ld="$X200_PREFIX/vktools/current/lib/vulkan-loader:$_x200_ld"
fi
export LD_LIBRARY_PATH="$_x200_ld${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export GBM_BACKENDS_PATH="$_x200_lib/gbm"

case "${X200_GL:-default}" in
  default)  ;;
  crocus)   export MESA_LOADER_DRIVER_OVERRIDE=crocus ;;
  llvmpipe) export LIBGL_ALWAYS_SOFTWARE=true ;;
  *)        echo "x200-env: X200_GL must be default, crocus or llvmpipe" >&2 ;;
esac

# Separate shader cache: never mix cache entries of the private build with
# the distro Mesa's cache in ~/.cache/mesa_shader_cache.
export MESA_SHADER_CACHE_DIR="$X200_PREFIX/cache"
mkdir -p "$MESA_SHADER_CACHE_DIR" 2>/dev/null

# --- PATH: Intel tools (aubinator ...), vkcube/vulkaninfo, deqp-vk ------------
_x200_path="$_x200_mesa/bin"
[ -d "$X200_PREFIX/vktools/current/bin" ] && _x200_path="$_x200_path:$X200_PREFIX/vktools/current/bin"
[ -d "$X200_PREFIX/cts/current" ] && _x200_path="$_x200_path:$X200_PREFIX/cts/current"
export PATH="$_x200_path:$PATH"

export X200_PREFIX
export X200_ACTIVE="$_x200_mesa"
# Build id (the artifact name without x200-mesa-) and build type of the
# active tree: "...-g4vk-<hash>-release-core2" / buildtype=release for the
# shipped build, "...-g4vk-<hash>-core2" / debugoptimized for development.
X200_BUILD_ID="$(basename "$(readlink "$X200_PREFIX/mesa/current" 2>/dev/null || echo "$_x200_mesa")")"
X200_BUILD_ID="${X200_BUILD_ID#x200-mesa-}"
X200_BUILDTYPE="$(sed -n 's/^buildtype=//p' "$_x200_mesa/X200-BUILD-INFO.txt" 2>/dev/null)"
export X200_BUILD_ID X200_BUILDTYPE="${X200_BUILDTYPE:-unknown}"
unset _x200_mesa _x200_lib _x200_icd _x200_vk _x200_ld _x200_path

x200_status() {
  echo "x200 private Mesa: ${X200_ACTIVE:-<inactive>}"
  [ -n "${X200_ACTIVE:-}" ] || return 0
  echo "  build ${X200_BUILD_ID:-?} (buildtype=${X200_BUILDTYPE:-?})"
  [ -r "$X200_ACTIVE/X200-BUILD-INFO.txt" ] && sed -n '2,5p' "$X200_ACTIVE/X200-BUILD-INFO.txt" | sed 's/^/  /'
  echo "  VK_DRIVER_FILES=${VK_DRIVER_FILES:-}"
  echo "  LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-}"
  echo "  GBM_BACKENDS_PATH=${GBM_BACKENDS_PATH:-}"
  echo "  MESA_LOADER_DRIVER_OVERRIDE=${MESA_LOADER_DRIVER_OVERRIDE:-<unset>}  LIBGL_ALWAYS_SOFTWARE=${LIBGL_ALWAYS_SOFTWARE:-<unset>}"
  echo "  MESA_SHADER_CACHE_DIR=${MESA_SHADER_CACHE_DIR:-}"
  echo "  check:  glxinfo -B | grep -E 'renderer|version'    vulkaninfo --summary"
}

x200_off() {
  local v saved
  for v in LD_LIBRARY_PATH PATH VK_DRIVER_FILES VK_ICD_FILENAMES GBM_BACKENDS_PATH \
           MESA_LOADER_DRIVER_OVERRIDE LIBGL_ALWAYS_SOFTWARE MESA_SHADER_CACHE_DIR; do
    eval "saved=\"\${_X200_SAVED_$v-__unset__}\""
    if [ "$saved" = "__unset__" ]; then unset "$v"; else export "$v=$saved"; fi
    unset "_X200_SAVED_$v"
  done
  unset X200_ACTIVE X200_BUILD_ID X200_BUILDTYPE
  [ "${X200_QUIET:-0}" = "1" ] || echo "x200 private Mesa: off (system Mesa in use again)"
}

[ "${X200_QUIET:-0}" = "1" ] || x200_status
