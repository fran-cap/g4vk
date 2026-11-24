#!/usr/bin/env bash
# READ-ONLY inventory of the ThinkPad X200 target, for the Vulkan driver
# project. Changes nothing on the system: no sudo, no package operations, no
# writes outside the single report file.
#
# Run it on the laptop, ideally from a terminal inside the X session (so that
# DISPLAY is set and glxinfo/xdpyinfo can talk to the X server):
#
#   bash x200-probe.sh                 # writes ./x200-probe-<host>-<date>.txt
#   bash x200-probe.sh /tmp/report.txt
#
# Over ssh the script falls back to DISPLAY=:0 and ~/.Xauthority.
# Some sections (debugfs, dmesg) are only readable by root; they are reported
# as "not readable" rather than escalated. To include them, run the script once
# with sudo yourself:  sudo -E bash x200-probe.sh
#
# The report contains the host name and hardware identifiers; review it before
# sharing it anywhere public.

export LC_ALL=C
# Keep GL/Vulkan queries from creating or touching an on-disk shader cache.
export MESA_SHADER_CACHE_DISABLE=true
OUT="${1:-x200-probe-$(hostname 2>/dev/null || echo host)-$(date +%Y%m%d-%H%M%S).txt}"

if [ -z "${DISPLAY:-}" ]; then
  export DISPLAY=:0
  DISPLAY_NOTE="DISPLAY was unset; assumed :0"
  if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then export XAUTHORITY="$HOME/.Xauthority"; fi
else
  DISPLAY_NOTE="DISPLAY=$DISPLAY (from environment)"
fi

section() { printf '\n\n######## %s\n' "$*"; }

# run <command...>: print the command, then its output (stderr included).
run() {
  printf '\n$ %s\n' "$*"
  if command -v "$1" >/dev/null 2>&1; then
    timeout 30 "$@" 2>&1 || printf '[exit status %s]\n' "$?"
  else
    printf '[%s: not installed]\n' "$1"
  fi
}

# sh_run <shell snippet>: same, for pipelines.
sh_run() {
  printf '\n$ %s\n' "$1"
  timeout 30 bash -c "$1" 2>&1 || printf '[exit status %s]\n' "$?"
}

# show <file>: print a readable file, or say why not.
show() {
  printf '\n--- %s\n' "$1"
  if [ -r "$1" ] && [ -f "$1" ]; then
    head -c 65536 "$1" 2>&1 || printf '[read error]\n'
  elif [ -e "$1" ]; then
    printf '[not readable as %s]\n' "$(id -un)"
  else
    printf '[does not exist]\n'
  fi
}

report() {
  echo "x200-probe report"
  echo "date:    $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "user:    $(id -un) (uid $(id -u))"
  echo "display: $DISPLAY_NOTE"

  section "OS / kernel"
  show /etc/os-release
  run uname -a
  show /proc/cmdline
  run ldd --version
  sh_run 'cat /sys/devices/system/clocksource/clocksource0/current_clocksource'

  section "CPU"
  sh_run "grep -m1 'model name' /proc/cpuinfo; grep -c '^processor' /proc/cpuinfo"
  sh_run "grep -m1 '^flags' /proc/cpuinfo"
  sh_run "for f in sse2 sse3 ssse3 sse4_1 sse4_2 avx avx2 popcnt cx16 lahf_lm; do if grep -m1 '^flags' /proc/cpuinfo | grep -qw \$f; then echo \"\$f: yes\"; else echo \"\$f: NO\"; fi; done"
  run lscpu

  section "Memory"
  run free -m
  sh_run "grep -E '^(MemTotal|MemAvailable|SwapTotal|Shmem|CmaTotal)' /proc/meminfo"

  section "PCI / GPU"
  run lspci -nn
  sh_run "lspci -nnk -d 8086: | grep -A3 -E 'VGA|Display'"
  sh_run "lspci -vv -s 00:02.0 2>/dev/null | head -n 40"
  sh_run "lspci -vv -s 00:02.1 2>/dev/null | head -n 20"

  section "DRM / i915 sysfs"
  sh_run 'ls -l /sys/class/drm/'
  sh_run 'for c in /sys/class/drm/card[0-9]; do echo "$c -> $(readlink -f "$c/device")"; cat "$c/device/vendor" "$c/device/device" "$c/device/revision" 2>/dev/null; done'
  sh_run 'for c in /sys/class/drm/card*-*; do printf "%s: %s %s\n" "$c" "$(cat "$c/status" 2>/dev/null)" "$(cat "$c/enabled" 2>/dev/null)"; done'
  sh_run 'ls -l /dev/dri/ /dev/dri/by-path/ 2>&1'
  sh_run 'id; getent group video render'
  sh_run 'if [ -d /sys/module/i915/parameters ]; then for p in /sys/module/i915/parameters/*; do printf "%s = %s\n" "$(basename "$p")" "$(cat "$p" 2>/dev/null || echo "[not readable]")"; done; else echo "[/sys/module/i915/parameters missing]"; fi'
  sh_run 'ls /sys/module/i915/ 2>&1; cat /sys/module/i915/version 2>/dev/null'
  sh_run 'ls /sys/class/drm/card0/ 2>&1'
  sh_run 'for f in gt_min_freq_mhz gt_max_freq_mhz gt_cur_freq_mhz error; do [ -e /sys/class/drm/card0/$f ] && printf "%s: %s\n" "$f" "$(head -c 200 /sys/class/drm/card0/$f 2>&1)"; done; true'

  section "i915 debugfs (root only on most systems)"
  if [ -r /sys/kernel/debug/dri/0/name ]; then
    for f in name i915_capabilities i915_gem_objects i915_engine_info i915_frequency_info i915_wa_registers i915_gem_fence_regs i915_fbc_status i915_sr_status; do
      show "/sys/kernel/debug/dri/0/$f"
    done
    sh_run 'ls /sys/kernel/debug/dri/0/'
  else
    echo "[/sys/kernel/debug/dri/0 not readable as $(id -un); rerun with: sudo -E bash $0 to include it]"
  fi

  section "Kernel configuration (graphics related)"
  sh_run 'cfg=/boot/config-$(uname -r); if [ -r /proc/config.gz ]; then zcat /proc/config.gz; elif [ -r "$cfg" ]; then cat "$cfg"; else echo "[no kernel config readable]"; fi | grep -E "^(# )?CONFIG_(DRM_I915|DRM_I915_[A-Z_]+|DRM|DRM_KMS_HELPER|DRM_FBDEV_EMULATION|AGP|AGP_INTEL|INTEL_GTT|FB|SYNC_FILE|DMA_SHARED_BUFFER|UDMABUF|MEMFD_CREATE|TRANSPARENT_HUGEPAGE|SHMEM|TMPFS|DEBUG_FS|X86_PAT|MTRR)[= ]"'

  section "Kernel log (graphics related)"
  sh_run "dmesg 2>&1 | grep -i -E 'i915|drm|agp|gtt|fbcon|firmware' | tail -n 80"
  sh_run "journalctl -k -b --no-pager 2>&1 | grep -i -E 'i915|\\[drm\\]|agpgart|gtt' | tail -n 80"

  section "Installed packages (Mesa / DRM / Vulkan / X drivers / LLVM)"
  sh_run "dpkg-query -W -f='\${Package} \${Version} \${Status}\n' 2>/dev/null | grep -E '^(libgl1-mesa-dri|libglx-mesa0|libegl-mesa0|libgbm1|libglapi-mesa|mesa-[a-z0-9-]+|libdrm[a-z0-9-]*|libvulkan1|libvulkan-dev|vulkan-tools|mesa-utils[a-z-]*|libglvnd[0-9a-z-]*|libgl1|libglx0|libegl1|libllvm[0-9]+|libspirv[a-z0-9-]*|spirv-tools|xserver-xorg-core[a-z0-9-]*|xserver-xorg-video-[a-z0-9-]+|xserver-xorg-hwe[a-z0-9.-]*|libxcb-dri3-0|libxcb-present0|libxshmfence1|libx11-xcb1|libwayland-client0|zstd|libzstd1|intel-gpu-tools|intel-media-va-driver|i965-va-driver|libva2|linux-image-[a-z0-9.-]+|linux-firmware|sddm|lxqt-session|openbox|picom|xfwm4|compton) ' | grep ' installed\$'"
  sh_run 'apt-cache policy libgl1-mesa-dri libvulkan1 libdrm2 mesa-vulkan-drivers xserver-xorg-video-intel libllvm15 2>&1'
  sh_run 'grep -rhE "^deb " /etc/apt/sources.list /etc/apt/sources.list.d/ 2>/dev/null | sort -u'
  sh_run 'snap list 2>&1 | head -n 30'

  section "Shared libraries present"
  sh_run "(/sbin/ldconfig -p || ldconfig -p) 2>/dev/null | grep -E 'libvulkan|libLLVM|libdrm|libGLX|libEGL|libGL\\.|libgbm|libglapi|libgallium|libSPIRV|libxcb-dri3|libxcb-present|libxshmfence|libzstd|libexpat|libelf|libwayland-client|libstdc\\+\\+'"
  sh_run 'ls -l /usr/lib/x86_64-linux-gnu/dri/ 2>&1 | head -n 60'
  sh_run "strings /usr/lib/x86_64-linux-gnu/libstdc++.so.6 2>/dev/null | grep -E '^GLIBCXX_3\\.4\\.[0-9]+\$' | sort -V | tail -n 3"

  section "Vulkan (system)"
  sh_run 'ls -l /usr/share/vulkan/icd.d/ /etc/vulkan/icd.d/ /usr/local/share/vulkan/icd.d/ ~/.local/share/vulkan/icd.d/ 2>&1'
  sh_run 'for f in /usr/share/vulkan/icd.d/*.json /etc/vulkan/icd.d/*.json; do [ -r "$f" ] && { echo "== $f"; cat "$f"; echo; }; done; true'
  sh_run 'ls -l /usr/share/vulkan/implicit_layer.d/ /usr/share/vulkan/explicit_layer.d/ 2>&1'
  run vulkaninfo --summary
  sh_run 'env | grep -E "^(VK_|MESA_|LIBGL_|GALLIUM_|INTEL_|GBM_|__GL|__EGL|LD_LIBRARY_PATH|DRI_PRIME|X200_)" | sort'

  section "OpenGL (system)"
  run glxinfo -B
  sh_run "glxinfo 2>&1 | grep -E 'direct rendering|OpenGL (vendor|renderer|version|core profile version|shading language version|ES profile version)|GLX version' "
  sh_run "glxinfo 2>&1 | grep -c 'GL_' "
  run eglinfo -B

  section "X server"
  sh_run 'echo "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-} XDG_CURRENT_DESKTOP=${XDG_CURRENT_DESKTOP:-} DESKTOP_SESSION=${DESKTOP_SESSION:-}"; loginctl list-sessions --no-legend 2>&1'
  sh_run "xdpyinfo 2>&1 | grep -E 'name of display|version number|vendor string|vendor release|X.Org version|dimensions|resolution|depth of root'"
  sh_run "xdpyinfo -queryExtensions 2>&1 | grep -E 'DRI2|DRI3|Present|GLX|MIT-SHM|SYNC|XFIXES|RANDR|Composite|DAMAGE|XVideo|X-Resource' | sort"
  run xrandr --listproviders
  sh_run 'xrandr --verbose 2>&1 | head -n 60'
  sh_run 'ps -eo pid,user,args | grep -E "[X]org|[X]wayland|[s]ddm|[p]icom|[c]ompton|[o]penbox|[k]win|[x]fwm" '
  # Which DDX drives the screen: modesetting (glamor, uses Mesa GL in the X
  # server) or xf86-video-intel (SNA/UXA).
  for log in "$HOME/.local/share/xorg/Xorg.0.log" /var/log/Xorg.0.log; do
    if [ -r "$log" ]; then
      printf '\n--- %s (driver related lines)\n' "$log"
      grep -E 'X.Org X Server|Kernel command line|LoadModule: "(modesetting|intel|glamoregl|glx|dri2|dri3|fbdev|vesa)"|modeset\(0\)|intel\(0\)|glamor|DRI2|DRI3|AIGLX|SNA|UXA|AccelMethod|Present|\(EE\)|\(WW\) (modeset|intel)|Using config|TearFree' "$log" | head -n 120
    else
      printf '\n--- %s [not readable or missing]\n' "$log"
    fi
  done
  sh_run 'ls -l /etc/X11/xorg.conf /etc/X11/xorg.conf.d/ /usr/share/X11/xorg.conf.d/ 2>&1'
  sh_run 'for f in /etc/X11/xorg.conf /etc/X11/xorg.conf.d/*.conf; do [ -r "$f" ] && { echo "== $f"; cat "$f"; }; done; true'
  sh_run 'ls -l /usr/lib/xorg/modules/drivers/ 2>&1'

  section "Private x200 Mesa prefix (if deployed)"
  sh_run 'for p in "$HOME/x200-mesa" /opt/x200-mesa; do if [ -d "$p" ]; then echo "== $p"; ls -l "$p" "$p/mesa" 2>&1; cat "$p/mesa/current/X200-BUILD-INFO.txt" 2>/dev/null; else echo "$p: not present"; fi; done'

  section "Disk"
  sh_run 'df -h / /home /opt /tmp 2>&1'

  echo
  echo "######## end of report"
}

report > "$OUT" 2>&1
echo "x200-probe: wrote $OUT ($(wc -l < "$OUT") lines)"
echo "x200-probe: nothing on this system was modified."
