/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Minimal GEM buffer-object layer (docs/research/04, "Buffer manager"):
 * plain GEM_CREATE, reference counted, no suballocation.  Placement is left
 * to the kernel; presumed_offset remembers where the last execbuf put the
 * object so relocations can be pre-filled.
 *
 * CPU access is a write-combined mmap through GEM_MMAP_OFFSET only (no LLC;
 * a WB map would not be coherent with the GPU).  Tiled images are never
 * mapped by applications, so there are no fenced GTT maps.
 *
 * The driver's own short-lived BOs (batch, state and temporary BOs of
 * command buffers) go through a device-level cache instead
 * (g4vk_bo_cache_get/put): an idle BO of the same size bucket is handed out
 * again with its WC mapping and its presumed_offset, so a reused BO costs
 * neither GEM_CREATE, mmap, page faults and zeroing, nor (while the kernel
 * leaves it in place) relocation rewrites of the dwords that point at it.
 */

#ifndef G4VK_BO_H
#define G4VK_BO_H

#include <stdbool.h>
#include <stdint.h>

#include "util/list.h"
#include "util/simple_mtx.h"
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

   /* Read-only CPU-cached (WB) mapping of the whole object, or NULL; only
    * for the UBO range push copies (g4vk_bo_map_wb).
    */
   void *map_wb;

   /* Validation-list bookkeeping while one execbuf is being built: the
    * index is valid only if exec_serial matches the current submission.
    */
   uint32_t exec_index;
   uint64_t exec_serial;

   /* While the BO sits in the device's BO cache (and only then, under
    * g4vk_bo_cache::lock): its links in the size bucket and in the
    * cache-wide list, and when it was put there (os_time_get_nano).
    */
   struct list_head cache_link;
   struct list_head cache_lru;
   int64_t cache_time_ns;

   /* Kernel tiling of the object (I915_TILING_*, zero is NONE) and its
    * stride, set only through g4vk_bo_set_tiling().  Non-zero only for the
    * dedicated memory of an X-tiled swapchain image.
    */
   uint32_t tiling;
   uint32_t tiling_stride;
};

/* Bucket sizes: 8 and 12 KiB, four per power of two from 16 KiB to 3.5 MiB
 * (16, 20, 24, 28, 32, 40, ... KiB), and 4 MiB.  All are page multiples,
 * and a page-aligned request is rounded up by less than a quarter (plain
 * powers of two would waste up to half of the memory of temporaries).
 * The batch BOs (8 KiB to 1 MiB, powers of two) and the state BOs (256 KiB)
 * fall on a bucket exactly.  Larger BOs are not cached.
 */
#define G4VK_BO_CACHE_BUCKETS 35

/* At most 16 MiB cached, and nothing idle in the cache for more than about
 * a second (crocus cleanup_bo_cache): the 2 GiB global GTT is shared with
 * every client, RAM is a few GiB, often without swap (the development
 * X200s: 3.8 GiB until 2026-11-28, 8 GiB since), and
 * cached BOs keep their pages (no MADV at this size) and stay in the GTT
 * until the kernel evicts them.  A fixed cap, not derived from the RAM
 * size; the memory heap is sized at run time (min of 3/4 of the GTT and
 * 3/4 of the RAM, g4vk_physical_device_init_memory).
 */
#define G4VK_BO_CACHE_MAX_BYTES (16ull * 1024 * 1024)
#define G4VK_BO_CACHE_IDLE_NS   (1000ll * 1000 * 1000)

struct g4vk_bo_cache {
   simple_mtx_t lock;
   /* Bytes of all cached BOs (at most G4VK_BO_CACHE_MAX_BYTES after a
    * put).
    */
   uint64_t bytes;
   /* Every cached BO through cache_lru, the most recently put first. */
   struct list_head lru;
   /* Per bucket through cache_link, the most recently put first. */
   struct list_head buckets[G4VK_BO_CACHE_BUCKETS];
};

VkResult g4vk_bo_create(struct g4vk_device *device, uint64_t size,
                        struct g4vk_bo **bo_out);
struct g4vk_bo *g4vk_bo_ref(struct g4vk_bo *bo);
void g4vk_bo_unref(struct g4vk_device *device, struct g4vk_bo *bo);

/* Maps the whole object write-combined; returns the cached mapping on later
 * calls.  The error is logged with the kernel's errno.
 */
VkResult g4vk_bo_map(struct g4vk_device *device, struct g4vk_bo *bo);

/* A read-only write-back (CPU-cached) mapping of the whole object in
 * bo->map_wb, for the UBO range push copies at submit (g4vk_queue.c), which
 * read memory the application writes through its WC map.  Reads through it
 * are coherent only after the lines are flushed and invalidated and an
 * MFENCE (util_flush_inval_range_no_fence, util_post_flush_inval_fence): the
 * WC writes bypass the CPU caches, so a line cached earlier (an earlier
 * read, a speculative fill) can hold older bytes.  The kernel's fault path
 * for I915_MMAP_OFFSET_WB maps the pages without a domain change or a wait
 * (i915_gem_mman.c vm_fault_cpu), unlike I915_GEM_PREAD, which waits for the
 * object's write fences (i915_gem_object_prepare_read).  Never written
 * through.  If the kernel refuses it, map_wb is the WC map.
 */
VkResult g4vk_bo_map_wb(struct g4vk_device *device, struct g4vk_bo *bo);

/* The device's cache of driver-internal BOs.  Thread-safe: command pools on
 * different threads share it.
 *
 * Not for VkDeviceMemory (an application may export, import or keep
 * relying on its BO's identity) nor for BOs that something other than the
 * owner may still reference: g4vk_bo_cache_put caches a BO only while its
 * refcount is 1.  Cached BOs are driver-internal and, like every internal
 * BO, are not counted in the memory heap's heap_used.
 */
void g4vk_bo_cache_init(struct g4vk_device *device);
/* Closes every cached BO.  At device destruction, after the last put. */
void g4vk_bo_cache_finish(struct g4vk_device *device);

/* A BO of at least @size bytes (bo->size says how many), mapped
 * write-combined if @map: a cached one that GEM_BUSY reports idle, or a new
 * one.  Contents are undefined (stale data of an earlier user), not zero.
 * When creating or mapping fails, the cache is emptied and the allocation
 * retried once before the error is returned (and logged).
 */
VkResult g4vk_bo_cache_get(struct g4vk_device *device, uint64_t size,
                           bool map, struct g4vk_bo **bo_out);
/* Gives up the caller's reference to @bo (NULL is ignored): the BO goes
 * into the cache if this is its last reference and its size is a bucket
 * size, else it is unreferenced.  The caller guarantees that no command
 * buffer that may still execute refers to @bo (Vulkan: the owning command
 * buffer is not pending); the busy check in g4vk_bo_cache_get covers the
 * cases where that does not hold (application bugs, lost devices).  Also
 * frees cached BOs idle for over G4VK_BO_CACHE_IDLE_NS and the oldest ones
 * beyond G4VK_BO_CACHE_MAX_BYTES.
 */
void g4vk_bo_cache_put(struct g4vk_device *device, struct g4vk_bo *bo);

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
