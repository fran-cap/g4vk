#!/usr/bin/env bash
# Helpers shared by build-apps.sh and apps-shim.sh.  Sourced after common.sh.

X200_APPS_ROOT="${X200_APPS_ROOT:-${X200_WORK:-/work}/apps}"

# apps_apt_install <package>...
# Installs jammy packages into the running container.  The toolchain image
# is shared by every build and is left as it is; the downloaded archives stay
# in the volume, so a later container installs them without the network.
apps_apt_install() {
  local missing=() p
  for p in "$@"; do
    dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'install ok installed' || missing+=("$p")
  done
  [ "${#missing[@]}" -gt 0 ] || return 0
  [ "$(id -u)" = "0" ] || die "packages missing and not root: ${missing[*]}"
  local arch="$X200_APPS_ROOT/apt-archives"
  mkdir -p "$arch/partial"
  log "apt: ${missing[*]}"
  export DEBIAN_FRONTEND=noninteractive
  apt-get -q update > "$X200_APPS_ROOT/apt-update.log" 2>&1 || die "apt-get update failed ($X200_APPS_ROOT/apt-update.log)"
  apt-get -q -y --no-install-recommends -o Dir::Cache::archives="$arch" install "${missing[@]}" \
    > "$X200_APPS_ROOT/apt-install.log" 2>&1 || {
      tail -n 20 "$X200_APPS_ROOT/apt-install.log" >&2
      die "apt-get install failed ($X200_APPS_ROOT/apt-install.log)"
    }
}

# apps_fetch <url> <sha256-or-empty> <output-file>
apps_fetch() {
  local url="$1" sum="$2" out="$3"
  if [ ! -f "$out" ]; then
    log "fetch: $url"
    mkdir -p "$(dirname "$out")"
    curl -fL --retry 3 -o "$out.part" "$url" || die "download failed: $url"
    mv "$out.part" "$out"
  fi
  if [ -n "$sum" ]; then
    echo "$sum  $out" | sha256sum -c --quiet - || die "checksum mismatch: $out"
  fi
}
