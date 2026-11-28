#!/usr/bin/env bash
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Prints the g4vk build name of a driver directory, g4vk-<hash>, as
# build-mesa.sh names its artifacts (common.sh, driver_tree_hash). Runs in
# the toolchain container, on Linux and in Git Bash on Windows alike, on a
# checkout or on a `git archive` of the driver directory:
#
#   bash toolchain/driver-hash.sh [driver dir]     (default: <repo>/driver)
set -euo pipefail
# shellcheck source=common.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"
D="${1:-$X200_TOOLCHAIN_DIR/../driver}"
printf 'g4vk-%s\n' "$(driver_tree_hash "$D")"
