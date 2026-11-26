#!/usr/bin/env bash
# q3-run.sh <tag> <vk|gl|glx> <plan> [quake3e args...]
# On the X200s: runs Quake3e with OpenArena 0.8.8 (docs/release-apps.md) on
# :0.  vk: Vulkan renderer on g4vk (G4VK_PERF=1 unless set); gl: the OpenGL
# build (q3-build-gl.sh) on the distro crocus; glx: the OpenGL build on the
# deployed build's crocus.  The console is fed from a plan file through a
# FIFO.  The plan has one item per line:
#   sleep N        wait N seconds
#   shot NAME      X screenshot of the root window (NAME.png)
#   cpu NAME       append NAME, time and the game's utime+stime ticks to cpu.txt
#   waitlog RE N   wait until the log matches RE (no spaces), at most N s
#   anything else  sent to the game console
# After the plan "quit" is sent; the process gets 30 s to exit, then is killed.
# In-game screenshots (TGA, bottom-up) are converted to g-*.png, X ones are
# x-*.png.  Lockup watchdog sysctls as hw-group.sh; the screen is kept
# unblanked.  Output: $Q3_OUT/runs/<tag>/ (log, rc, shots, fs_homepath);
# Q3_OUT defaults to ~/g4vk-test/apps, Q3_APPS (binaries and data) to
# ~/x200-apps.
set -u
TAG=$1; R=$2; PLAN=$3; shift 3
H=${Q3_OUT:-~/g4vk-test/apps}
A=${Q3_APPS:-~/x200-apps}
O=$H/runs/$TAG; rm -rf "$O"; mkdir -p "$O/home"
sudo -n sysctl -q kernel.softlockup_panic=1 kernel.hardlockup_panic=1 kernel.hung_task_panic=0 kernel.panic=15 vm.panic_on_oom=0 kernel.nmi_watchdog=1
export DISPLAY=:0
case $R in
  vk) X200_VK=gen4 X200_QUIET=1 source ~/x200-mesa/x200-env.sh > /dev/null 2>&1
      export MESA_VK_IGNORE_CONFORMANCE_WARNING=1 G4VK_PERF=${G4VK_PERF:-1}
      BIN=$A/bin/quake3e ;;
  gl) BIN=$A/bin/quake3e-gl; export vblank_mode=0 ;;
  glx) X200_QUIET=1 source ~/x200-mesa/x200-env.sh > /dev/null 2>&1
      export MESA_LOADER_DRIVER_OVERRIDE=crocus vblank_mode=0
      BIN=$A/bin/quake3e-gl ;;
esac
D=$A/data/openarena-0.8.8
xscreensaver-command -deactivate > /dev/null 2>&1
( while sleep 20; do xscreensaver-command -deactivate > /dev/null 2>&1; done ) &
KEEP=$!
F=$O/fifo; mkfifo "$F"
s=$(date +%s)
# The client reads console input only from a tty (unix_main.c
# Sys_ConsoleInputInit): run it on a pty through script(1).
CMD=$(printf '%q ' "$BIN" +set fs_basepath "$D" +set fs_homepath "$O/home" +set fs_basegame baseoa \
  +set ttycon 1 +set ttycon_ansicolor 0 +set s_initsound 0 +set in_nograb 1 +set com_maxfps 1000 \
  +set r_swapInterval 0 +set cl_allowDownload 0 "$@")
echo "$CMD" > "$O/cmd.txt"
TERM=xterm script -qfec "$CMD" /dev/null < "$F" > "$O/log.txt" 2>&1 &
P=$!
exec 3> "$F"
while IFS= read -r l; do
  case "$l" in
    "") ;;
    sleep\ *) sleep "${l#sleep }" ;;
    waitlog\ *) set -- ${l#waitlog }; for i in $(seq "$2"); do grep -qE "$1" "$O/log.txt" && break; kill -0 $P 2> /dev/null || break; sleep 1; done ;;
    cpu\ *) q=$(pgrep -n -x "quake3e|quake3e-gl"); echo "${l#cpu } $(date +%s.%N) $(awk '{print $14+$15}' /proc/$q/stat)" >> "$O/cpu.txt" ;;
    shot\ *) xwd -root -silent | convert xwd:- "$O/x-${l#shot }.png" ;;
    *) echo "$l" >&3; echo "$(date +%T) > $l" >> "$O/sent.txt" ;;
  esac
  kill -0 $P 2> /dev/null || break
done < "$PLAN"
echo quit >&3
for i in $(seq 30); do kill -0 $P 2> /dev/null || break; sleep 1; done
kill -0 $P 2> /dev/null && { echo "killed after quit timeout" >> "$O/rc.txt"; kill -9 $P; }
wait $P; rc=$?
exec 3>&-
e=$(date +%s)
kill $KEEP 2> /dev/null
for t in "$O"/home/baseoa/screenshots/*.tga; do
  [ -f "$t" ] && convert "$t" -flip "$O/g-$(basename "${t%.tga}").png"
done
{
  echo "rc=$rc wall=$((e - s))s"
  echo "error state: $(sudo -n head -1 /sys/class/drm/card0/error)"
  echo "GPU HANG: $(sudo -n dmesg | grep -c 'GPU HANG')"
} >> "$O/rc.txt"
cat "$O/rc.txt"
touch "$O.done"
