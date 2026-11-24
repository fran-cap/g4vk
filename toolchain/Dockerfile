# syntax=docker/dockerfile:1
#
# Build environment for the X200 Vulkan driver project.
#
# ubuntu:22.04 on purpose: the target laptop runs Lubuntu 22.04.5 (glibc 2.35).
# Anything built against a newer glibc (e.g. Ubuntu 24.04 = 2.39) fails to load
# there, so every binary that is deployed must be linked inside this userland.
#
# Build (from the repo root):
#   docker build -t x200-toolchain:jammy -f toolchain/Dockerfile toolchain
#
# What goes in, and why, is documented in docs/toolchain.md; the package list
# and the from-source pieces live in setup-jammy.sh so that the WSL chroot path
# (run-wsl.sh) provisions exactly the same environment.
FROM ubuntu:22.04

ARG DEBIAN_FRONTEND=noninteractive

ENV LANG=C.UTF-8 \
    LC_ALL=C.UTF-8 \
    PIP_NO_CACHE_DIR=1 \
    PIP_DISABLE_PIP_VERSION_CHECK=1 \
    X200_WORK=/work \
    CCACHE_DIR=/work/ccache \
    CCACHE_MAXSIZE=20G

COPY versions.env setup-jammy.sh /opt/x200-toolchain/

# One layer per stage: a failing from-source stage can be retried without
# redoing the apt layer. (Editing versions.env or setup-jammy.sh invalidates
# all of them, which is the intended behaviour for a pin change.)
RUN bash /opt/x200-toolchain/setup-jammy.sh apt
RUN bash /opt/x200-toolchain/setup-jammy.sh meson
RUN bash /opt/x200-toolchain/setup-jammy.sh spirv-tools
RUN bash /opt/x200-toolchain/setup-jammy.sh glslang
RUN bash /opt/x200-toolchain/setup-jammy.sh verify

# /work     named volume: sources, build trees, ccache (Linux filesystem, never
#           a bind mount of the Windows checkout)
# /toolchain  read-only bind mount of <repo>/toolchain (the build scripts)
# /out      bind mount of <repo>/artifacts (only tarballs are written there)
VOLUME ["/work"]
WORKDIR /work

CMD ["bash"]
