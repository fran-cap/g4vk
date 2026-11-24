/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Minimal GEM buffer-object layer (docs/research/04, "Buffer manager"):
 * plain GEM_CREATE, reference counted, no cache and no suballocation.
 * Placement is left to the kernel; presumed_offset remembers where the last
 * execbuf put the object so relocations can be pre-filled.
 *
 * CPU access is a write-combined mmap through GEM_MMAP_OFFSET only (no LLC;
 * a WB map would not be coherent with the GPU).  Tiled images are never
 * mapped by applications, so there are no fenced GTT maps.
 */

#ifndef G4VK_BO_H
#define G4VK_BO_H

#include <stdbool.h>
#include <stdint.h>

#include "vulkan/vulkan_core.h"

struct g4vk_device;

struct g4vk_bo {
   uint32_t gem_handle;
   uint32_t refcount;

   uint64_t size;

   /* GTT address of the object after the last execbuf that used it, or 0
    * if it has never been bound.  Used as presumed_offset in relocations.
    */
   uint64_t presumed_offset;

   /* Write-combined CPU mapping of the whole object, or NULL. */
   void *map;

   /* Validation-list bookkeeping while one execbuf is being built: the
    * index is valid only if exec_serial matches the current submission.
    */
   uint32_t exec_index;
   uint64_t exec_serial;
};

VkResult g4vk_bo_create(struct g4vk_device *device, uint64_t size,
                        struct g4vk_bo **bo_out);
struct g4vk_bo *g4vk_bo_ref(struct g4vk_bo *bo);
void g4vk_bo_unref(struct g4vk_device *device, struct g4vk_bo *bo);

/* Maps the whole object write-combined; returns the cached mapping on later
 * calls.  The error is logged with the kernel's errno.
 */
VkResult g4vk_bo_map(struct g4vk_device *device, struct g4vk_bo *bo);

/* Probe used at physical-device creation: create one page, map it WC,
 * write and read it back.  Fails (with a message naming the step and the
 * errno) instead of falling back, because without WC maps there is no
 * coherent HOST_VISIBLE memory type on this non-LLC GPU.
 */
VkResult g4vk_probe_wc_mmap(int fd, void *log_obj);

#endif /* G4VK_BO_H */
