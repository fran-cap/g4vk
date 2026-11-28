#!/usr/bin/env bash
# Shared helpers for build-mesa.sh / build-cts.sh / build-vulkan-tools.sh.
# Sourced, not executed.

X200_TOOLCHAIN_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

log()  { printf '\n==> %s\n' "$*"; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }
die()  { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

# The g4vk build name: driver_tree_hash <driver dir> prints the 12-digit
# hash in "g4vk-<hash>". Input is exactly what build-mesa.sh puts into the
# Mesa tree: mesa-wiring.patch, patches/*.patch and the overlaid
# src/intel/vulkan_gen4/, minus the simulator (sim/, built beside the
# driver and not linked into it) except sim/g4sim_capture_format.h, which
# the capture hook compiles in (docs/design/eu-simulator.md, ruling 2 /
# C14). Not in it: STATUS.md, ci/, tools/ (they never reach the build) and
# editor, Python and patch leftovers that .gitignore ignores. Per file the
# content is hashed with CR bytes removed, so a CRLF checkout gives the
# LF hash; the listing is "<sha256>  <path>" lines in C locale order
# written by this function itself, so GNU coreutils on Linux and the
# MSYS coreutils of Git for Windows (whose sha256sum marks every name
# with "*") agree. Untracked files that are not ignored are part of the
# overlay and therefore of the hash. docs/toolchain.md, "Build name".
driver_tree_hash() {
  local d="$1" f
  [ -f "$d/mesa-wiring.patch" ] && [ -d "$d/src/intel/vulkan_gen4" ] ||
    { printf 'driver_tree_hash: %s is not a driver directory\n' "$d" >&2; return 1; }
  (
    cd "$d" || exit 1
    {
      printf '%s\0' mesa-wiring.patch
      if [ -d patches ]; then find patches -maxdepth 1 -type f -name '*.patch' -print0; fi
      find src/intel/vulkan_gen4 -type f \
        \( ! -path 'src/intel/vulkan_gen4/sim/*' \
           -o -path 'src/intel/vulkan_gen4/sim/g4sim_capture_format.h' \) \
        ! -path '*/__pycache__/*' ! -name '*.pyc' ! -name '*.orig' ! -name '*.rej' \
        ! -name '*~' ! -name '*.swp' ! -name '*.log' -print0
    } | LC_ALL=C sort -z | while IFS= read -r -d '' f; do
      printf '%s  %s\n' "$(tr -d '\r' < "$f" | sha256sum | cut -c1-64)" "$f"
    done | sha256sum | cut -c1-12
  )
}

# Load pins from versions.env without overriding values already in the
# environment.
load_versions() {
  local f="$X200_TOOLCHAIN_DIR/versions.env" key value
  [ -f "$f" ] || die "missing $f"
  while IFS='=' read -r key value; do
    case "$key" in ''|\#*) continue ;; esac
    if [ -z "${!key:-}" ]; then export "$key=$value"; fi
  done < "$f"
}

# Refuse to build anywhere but jammy unless explicitly overridden: the whole
# point of this toolchain is the glibc 2.35 ceiling of the target.
require_jammy() {
  local codename=""
  if [ -r /etc/os-release ]; then
    codename="$(. /etc/os-release && printf '%s' "${VERSION_CODENAME:-}")"
  fi
  if [ "$codename" != "jammy" ]; then
    if [ "${X200_ALLOW_NON_JAMMY:-0}" = "1" ]; then
      warn "not running on Ubuntu 22.04 (found '${codename:-unknown}'); output may not run on the X200."
    else
      die "not running on Ubuntu 22.04 (found '${codename:-unknown}'). Use the container/chroot, or set X200_ALLOW_NON_JAMMY=1 for experiments."
    fi
  fi
}

# Work area layout. Must be a Linux filesystem (ext4 volume), not DrvFs/9p:
# /mnt/c bind mounts are slow for the ~100k small files of a Mesa build and do
# not preserve exec bits or symlinks reliably.
init_dirs() {
  X200_WORK="${X200_WORK:-/work}"
  mkdir -p "$X200_WORK" || die "cannot create work dir $X200_WORK"
  case "$(stat -f -c %T "$X200_WORK" 2>/dev/null || echo unknown)" in
    v9fs|9p|drvfs|fuseblk|cifs|smb2|vboxsf)
      warn "work dir $X200_WORK is on a Windows-backed filesystem; expect slow builds and exec-bit problems." ;;
  esac
  X200_SRC_ROOT="$X200_WORK/src"
  X200_BUILD_ROOT="$X200_WORK/build"
  X200_STAGE_ROOT="$X200_WORK/stage"
  if [ -z "${X200_OUT:-}" ]; then
    if [ -d /out ] && [ -w /out ]; then X200_OUT=/out; else X200_OUT="$X200_WORK/artifacts"; fi
  fi
  mkdir -p "$X200_SRC_ROOT" "$X200_BUILD_ROOT" "$X200_STAGE_ROOT" "$X200_OUT"
  export CCACHE_DIR="${CCACHE_DIR:-$X200_WORK/ccache}"
  mkdir -p "$CCACHE_DIR"
}

# default_jobs <GiB of RAM assumed per compile job>
# min(nproc, MemAvailable / per-job). WSL2 / Docker Desktop VMs get only half
# of the host RAM by default, and CTS translation units need > 2 GiB each.
default_jobs() {
  local per_job_gb="${1:-2}" cpus mem_kb by_mem
  cpus="$(nproc)"
  mem_kb="$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo 2>/dev/null || echo 0)"
  # A container memory cap (docker --memory, run.ps1 -Memory) is not visible
  # in /proc/meminfo: take the cgroup limit when it is lower.
  local cg
  for cg in /sys/fs/cgroup/memory.max /sys/fs/cgroup/memory/memory.limit_in_bytes; do
    if [ -r "$cg" ] && [ "$(cat "$cg")" != "max" ]; then
      local cg_kb=$(( $(cat "$cg") / 1024 ))
      if [ -n "$mem_kb" ] && [ "$cg_kb" -gt 0 ] && [ "$cg_kb" -lt "$mem_kb" ]; then mem_kb="$cg_kb"; fi
      break
    fi
  done
  if [ -z "$mem_kb" ] || [ "$mem_kb" -le 0 ]; then echo "$cpus"; return; fi
  by_mem=$(( mem_kb / 1024 / 1024 / per_job_gb ))
  if [ "$by_mem" -lt 1 ]; then by_mem=1; fi
  if [ "$by_mem" -lt "$cpus" ]; then echo "$by_mem"; else echo "$cpus"; fi
}

# fetch_pinned <dir> <url> <commit-or-tag>
# Shallow-fetches exactly one revision and checks it out detached. Refuses to
# throw away uncommitted changes to tracked files unless X200_FORCE=1.
fetch_pinned() {
  local dir="$1" url="$2" ref="$3"
  if [ ! -d "$dir/.git" ]; then
    mkdir -p "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
  else
    git -C "$dir" remote set-url origin "$url"
    if [ -n "$(git -C "$dir" status --porcelain --untracked-files=no)" ]; then
      if [ "${X200_FORCE:-0}" = "1" ]; then
        warn "discarding local changes in $dir (X200_FORCE=1)"
      else
        die "$dir has local changes to tracked files; commit/stash them or set X200_FORCE=1."
      fi
    fi
  fi
  log "fetching $ref from $url"
  git -C "$dir" fetch --depth 1 origin "$ref"
  git -C "$dir" -c advice.detachedHead=false checkout -q -f --detach FETCH_HEAD
  git -C "$dir" log -1 --format='    checked out %H (%cd) %s' --date=short
}

# make_tarball <dir-whose-content-becomes-the-archive-root> <output-file>
# Compression follows the file suffix (.tar.zst default, .tar.xz, .tar.gz).
make_tarball() {
  local root="$1" out="$2"
  mkdir -p "$(dirname "$out")"
  case "$out" in
    *.tar.zst) tar -C "$root" --owner=0 --group=0 --numeric-owner -I 'zstd -T0 -10' -cf "$out" . ;;
    *.tar.xz)  tar -C "$root" --owner=0 --group=0 --numeric-owner -I 'xz -T0 -6' -cf "$out" . ;;
    *.tar.gz)  tar -C "$root" --owner=0 --group=0 --numeric-owner -czf "$out" . ;;
    *) die "unknown archive suffix: $out" ;;
  esac
  log "artifact: $out ($(du -h "$out" | cut -f1))"
}

# elf_report <tree> <report-file>
# Records what the deployed tree will need from the target system and fails if
# anything references a glibc symbol version newer than the target's 2.35.
elf_report() {
  local tree="$1" report="$2" max_glibc="" f lib
  local limit="${X200_GLIBC_MAX:-2.35}"
  {
    echo "# DT_NEEDED libraries not provided by the tree itself"
    echo "# (must exist on the target; compare with scripts/x200-probe.sh output)"
    find "$tree" -type f \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) -print0 |
      while IFS= read -r -d '' f; do
        # "|| true": the tree also holds executable non-ELF files (Mesa
        # installs shell/python scripts into bin/); readelf fails on those,
        # and with pipefail + errexit that would abort the whole build script
        # right before the tarball is written.
        readelf -d "$f" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' || true
      done | sort -u | while read -r lib; do
        if [ -z "$(find "$tree" -name "$lib" -print -quit)" ]; then echo "$lib"; fi
      done
  } > "$report"
  max_glibc="$(
    find "$tree" -type f \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) -print0 |
      while IFS= read -r -d '' f; do
        objdump -T "$f" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' || true
      done | sed 's/^GLIBC_//' | sort -uV | tail -n 1
  )"
  {
    echo
    echo "# highest GLIBC symbol version referenced: ${max_glibc:-none}"
    echo "# limit for the X200 (Lubuntu 22.04): $limit"
  } >> "$report"
  if [ -n "$max_glibc" ] && [ "$(printf '%s\n%s\n' "$limit" "$max_glibc" | sort -V | tail -n 1)" != "$limit" ]; then
    die "tree references GLIBC_$max_glibc > $limit: it will not load on the X200. Was this built outside jammy?"
  fi
  log "ELF report: $report (max GLIBC_${max_glibc:-none})"
}
