/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4 (runner + corpus tooling).  g4sim_vkrun: loads one Vulkan ICD
 * library directly (dlopen + vk_icdGetInstanceProcAddr, no loader), reads a
 * shader test file (tests/README.md, kind: shader), builds the pipeline,
 * draws into a small target and writes the read-back as .g4i files
 * (g4sim_private.h section 7).
 *
 *   g4sim_vkrun --icd <libvulkan_*.so> --out <prefix> test.g4t
 *
 * Run against libvulkan_lvp.so for the reference image and against
 * libvulkan_intel_gen4.so under the no-op shim with G4VK_DEBUG=capture
 * for the capture (its read-back is meaningless until tier 3b).
 *
 * P0 stub: prints "not implemented" and exits with status 3.
 */

#include "g4sim_private.h"

int
main(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim_vkrun: not implemented (P4)\n");
   return 3;
}
