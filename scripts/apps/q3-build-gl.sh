#!/usr/bin/env bash
# q3-build-gl.sh [workdir]: on the X200s, builds the OpenGL comparison
# binary $Q3_APPS/bin/quake3e-gl: Quake3e at QUAKE3E_COMMIT of
# toolchain/versions.env with the flags toolchain/build-apps.sh uses for the
# Vulkan binary, OpenGL renderer linked in instead.  Needs gcc, make, git and
# libsdl2-dev (jammy's gcc 11 is the compiler of the toolchain image too).
set -eu
C=dec793de9677bc9c16c7027e8905c2d4f4643a19
W=${1:-~/g4vk-test/apps}; A=${Q3_APPS:-~/x200-apps}
mkdir -p "$W"; cd "$W"
[ -d Quake3e ] || git clone -q https://github.com/ec-/Quake3e.git
git -C Quake3e checkout -q $C
make -C Quake3e -j 2 release BUILD_DIR="$W/q3gl" \
  BUILD_SERVER=0 USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=opengl \
  USE_VULKAN=0 USE_OPENGL=1 USE_SDL=1 USE_CURL=0 \
  OPTIMIZE="-O2 -g -ffast-math -march=core2 -mtune=core2" > build-gl.log 2>&1
b=$(find q3gl -maxdepth 2 -type f -name 'quake3e*' -perm -u+x | head -n 1)
install -m 755 "$b" "$A/bin/quake3e-gl"
echo "installed $A/bin/quake3e-gl ($C)"
