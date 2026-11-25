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

   /* Kernel tiling of the object (I915_TILING_*, zero is NONE) and its
    * stride, set only through g4vk_bo_set_tiling().  Non-zero only for the
    * dedicated memory of an X-tiled swapchain image.
    */
   uint32_t tiling;
   uint32_t tiling_stride;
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

/* ------------------------------------------------------------------------
 * Kernel tiling (legacy I915_GEM_SET_TILING), for X-tiled swapchain images
 * ------------------------------------------------------------------------ */

/* Without modifiers the X server (crocus' dma-buf import) learns the tiling
 * of a shared BO only from the kernel (DRM_IOCTL_I915_GEM_GET_TILING), so an
 * X-tiled swapchain image needs the same tiling and stride set on its BO,
 * before the BO is exported or used.  @tiling is I915_TILING_*.  Fails with
 * VK_ERROR_OUT_OF_DEVICE_MEMORY, BO unchanged as far as g4vk knows, if the
 * ioctl fails or the kernel returns another mode or stride (it silently
 * degrades to NONE when it cannot handle the bit-6 swizzle).
 */
VkResult g4vk_bo_set_tiling(struct g4vk_device *device, struct g4vk_bo *bo,
                            uint32_t tiling, uint32_t stride);

/* A BO with kernel tiling must never be handed out again for another use
 * (a BO cache would give a tiled object to a linear user): only untiled BOs
 * may be recycled.
 */
static inline bool
g4vk_bo_is_reusable(const struct g4vk_bo *bo)
{
   return bo->tiling == 0;
}

/* Probe used at physical-device creation: SET_TILING(X, 512) on a fresh
 * object, then GET_TILING.  True only if both report X with that stride.
 * Never fails the device: without it swapchain images stay linear.
 */
bool g4vk_probe_set_tiling(int fd);

#endif /* G4VK_BO_H */
