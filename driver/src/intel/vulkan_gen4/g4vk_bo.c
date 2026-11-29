/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_bufmgr.c; hasvk anv_gem.c.
 *
 * GEM buffer objects.  Modelled on crocus_bufmgr.c (GEM_CREATE, GEM_CLOSE,
 * GEM_MMAP_OFFSET with I915_MMAP_OFFSET_WC, the bucketed BO cache with its
 * busy check and idle-time cleanup) and hasvk anv_gem.c, minus MADV and
 * every LLC / softpin / local-memory path. */

#include "g4vk_bo.h"
#include "g4vk_private.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <sys/mman.h>

#include "drm-uapi/i915_drm.h"
#include "common/intel_gem.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"

#ifdef HAVE_VALGRIND
#include <memcheck.h>
#include <valgrind.h>
#define VG(x) x
#else
#define VG(x)
#endif

static int
gem_create(int fd, uint64_t size, uint32_t *handle)
{
   struct drm_i915_gem_create create = { .size = size };
   if (intel_ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &create))
      return -errno;
   *handle = create.handle;
   return 0;
}

static void
gem_close(int fd, uint32_t handle)
{
   struct drm_gem_close close_arg = { .handle = handle };
   intel_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_arg);
}

/* Returns MAP_FAILED and sets *err to a negative errno on failure.
 * @flags: I915_MMAP_OFFSET_WC, or I915_MMAP_OFFSET_WB for the read-only
 * cached mapping of g4vk_bo_map_wb(). */
static void *
gem_mmap_offset(int fd, uint32_t handle, uint64_t size, uint64_t flags,
                int *err, const char **step)
{
   struct drm_i915_gem_mmap_offset mmap_arg = {
      .handle = handle,
      .flags = flags,
   };

   const bool wc = flags == I915_MMAP_OFFSET_WC;
   *step = wc ? "DRM_IOCTL_I915_GEM_MMAP_OFFSET(WC)" :
                "DRM_IOCTL_I915_GEM_MMAP_OFFSET(WB)";
   if (intel_ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &mmap_arg)) {
      *err = -errno;
      return MAP_FAILED;
   }

   /* Without x86 PAT the kernel accepts the ioctl on some paths and refuses
    * the mapping itself with -ENODEV (docs/research/04 section 1.6), so the
    * mmap result is checked separately.
    */
   *step = wc ? "mmap() of the WC offset" : "mmap() of the WB offset";
   void *map = mmap(NULL, size, wc ? PROT_READ | PROT_WRITE : PROT_READ,
                    MAP_SHARED, fd, mmap_arg.offset);
   if (map == MAP_FAILED)
      *err = -errno;
   return map;
}

static void *
gem_mmap_wc(int fd, uint32_t handle, uint64_t size, int *err,
            const char **step)
{
   return gem_mmap_offset(fd, handle, size, I915_MMAP_OFFSET_WC, err, step);
}

/* A new BO of @size bytes (page-aligned), mapped write-combined if @map.
 * Logs nothing: on failure *step names what failed and *err holds the
 * negative errno.
 */
static VkResult
bo_alloc(struct g4vk_device *device, uint64_t size, bool map,
         struct g4vk_bo **bo_out, const char **step, int *err)
{
   *step = "host allocation";
   *err = -ENOMEM;
   struct g4vk_bo *bo = vk_zalloc(&device->vk.alloc, sizeof(*bo), 8,
                                  VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (bo == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   *step = "GEM_CREATE";
   *err = gem_create(device->fd, size, &bo->gem_handle);
   if (*err) {
      vk_free(&device->vk.alloc, bo);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   bo->size = size;
   bo->refcount = 1;
   g4vk_stat_dev(device, gem_creates, 1);
   g4vk_stat_dev(device, gem_create_bytes, size);

   if (map) {
      void *m = gem_mmap_wc(device->fd, bo->gem_handle, size, err, step);
      if (m == MAP_FAILED) {
         gem_close(device->fd, bo->gem_handle);
         vk_free(&device->vk.alloc, bo);
         /* Driver-internal memory: out of device memory, not a map
          * failure, as far as the application is concerned.
          */
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
      g4vk_stat_dev(device, mmaps, 1);
      VG(VALGRIND_MALLOCLIKE_BLOCK(m, size, 0, 1));
      bo->map = m;
   }

   *bo_out = bo;
   return VK_SUCCESS;
}

VkResult
g4vk_bo_create(struct g4vk_device *device, uint64_t size,
               struct g4vk_bo **bo_out)
{
   size = align64(size, 4096);

   const char *step;
   int err;
   VkResult result = bo_alloc(device, size, false, bo_out, &step, &err);
   if (result == VK_ERROR_OUT_OF_HOST_MEMORY)
      return vk_error(device, result);
   if (result != VK_SUCCESS) {
      return vk_errorf(device, result, "%s of %" PRIu64 " bytes failed: %s",
                       step, size, strerror(-err));
   }
   return VK_SUCCESS;
}

struct g4vk_bo *
g4vk_bo_ref(struct g4vk_bo *bo)
{
   p_atomic_inc(&bo->refcount);
   return bo;
}

void
g4vk_bo_unref(struct g4vk_device *device, struct g4vk_bo *bo)
{
   if (bo == NULL || !p_atomic_dec_zero(&bo->refcount))
      return;

   /* A submission whose last execbuf passed this BO may still be writing
    * its presumed_offset (g4vk_queue_submit, exec_lock): the application
    * may free memory as soon as the submission has signalled, and with
    * DEFERRED submission that can happen while the submitting thread is
    * still in g4vk_queue_submit.
    */
   simple_mtx_lock(&device->exec_lock);
   simple_mtx_unlock(&device->exec_lock);

   if (bo->map) {
      VG(VALGRIND_FREELIKE_BLOCK(bo->map, 0));
      munmap(bo->map, bo->size);
   }
   if (bo->map_wb != NULL && bo->map_wb != bo->map)
      munmap(bo->map_wb, bo->size);

   /* The kernel keeps the object alive while a request still uses it. */
   gem_close(device->fd, bo->gem_handle);
   vk_free(&device->vk.alloc, bo);
}

/* Called from any thread at record time (indirect draws, BC decode, query
 * copies, compute) and from vkMapMemory on the same object: the first map
 * is published with a compare-and-swap, and a thread that loses the race
 * unmaps its own mapping and uses the winner's.
 */
VkResult
g4vk_bo_map(struct g4vk_device *device, struct g4vk_bo *bo)
{
   if (p_atomic_read(&bo->map) != NULL)
      return VK_SUCCESS;

   int err = 0;
   const char *step;
   void *map = gem_mmap_wc(device->fd, bo->gem_handle, bo->size, &err, &step);
   if (map == MAP_FAILED) {
      return vk_errorf(device, VK_ERROR_MEMORY_MAP_FAILED,
                       "%s failed: %s", step, strerror(-err));
   }
   g4vk_stat_dev(device, mmaps, 1);

   void *prev = p_atomic_cmpxchg_ptr(&bo->map, NULL, map);
   if (prev != NULL) {
      munmap(map, bo->size);
      return VK_SUCCESS;
   }

   VG(VALGRIND_MALLOCLIKE_BLOCK(map, bo->size, 0, 1));
   return VK_SUCCESS;
}

/* As g4vk_bo_map(), for the CPU-cached read mapping (see g4vk_bo.h).  If
 * the kernel refuses a WB mapping, map_wb is the WC map instead (reads are
 * then uncached, and correct without flushes).
 */
VkResult
g4vk_bo_map_wb(struct g4vk_device *device, struct g4vk_bo *bo)
{
   if (p_atomic_read(&bo->map_wb) != NULL)
      return VK_SUCCESS;

   int err = 0;
   const char *step;
   void *map = gem_mmap_offset(device->fd, bo->gem_handle, bo->size,
                               I915_MMAP_OFFSET_WB, &err, &step);
   if (map == MAP_FAILED) {
      VkResult result = g4vk_bo_map(device, bo);
      if (result != VK_SUCCESS)
         return result;
      (void)p_atomic_cmpxchg_ptr(&bo->map_wb, NULL, bo->map);
      return VK_SUCCESS;
   }
   g4vk_stat_dev(device, mmaps, 1);

   void *prev = p_atomic_cmpxchg_ptr(&bo->map_wb, NULL, map);
   if (prev != NULL)
      munmap(map, bo->size);
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * BO cache (see g4vk_bo.h)
 *
 * Why a cached BO is never handed out while the GPU may still use it: a
 * BO is put only by the owner of its last reference, i.e. when the command
 * buffer that used it is reset or freed, which Vulkan allows only once the
 * command buffer is no longer pending.  The CPU jobs of a submission
 * (compute dispatches reading and writing temporaries through their maps)
 * run inside vkQueueSubmit, so they are over by then too.  In addition
 * g4vk_bo_cache_get asks the kernel (GEM_BUSY) and skips a BO that any
 * request still uses, which covers command buffers freed while pending (an
 * application bug) and the device-lost paths that return before the GPU
 * finished, at one ioctl per hit.  Nothing can submit a cached BO meanwhile
 * (no reference to it is left), so it stays idle once it is idle.  GPU
 * caches holding the old contents at the same GTT address are the
 * consumer's concern: every segment starts with the state and instruction
 * cache invalidation of emit_render_context, and temporaries are sampled
 * only after a barrier that invalidates the texture cache.
 * ------------------------------------------------------------------------ */

/* Busy entries looked at per get before a new BO is created instead: the
 * list is most-recent-first, so behind a busy entry the next one is likely
 * busy too.
 */
#define G4VK_BO_CACHE_BUSY_TRIES 4

static uint64_t
bucket_size(uint32_t i)
{
   if (i < 2)
      return (8 + 4 * i) * 1024;
   if (i == G4VK_BO_CACHE_BUCKETS - 1)
      return 4 * 1024 * 1024;
   const uint64_t base = 16384ull << ((i - 2) / 4);
   return base + base / 4 * ((i - 2) % 4);
}

/* The smallest bucket that holds @size bytes, or -1 if none does. */
static int
bucket_index(uint64_t size)
{
   for (uint32_t i = 0; i < G4VK_BO_CACHE_BUCKETS; i++) {
      if (bucket_size(i) >= size)
         return i;
   }
   return -1;
}

static bool
bo_busy(struct g4vk_device *device, struct g4vk_bo *bo)
{
   struct drm_i915_gem_busy busy = { .handle = bo->gem_handle };
   /* A failed query counts as busy: the BO then ages out of the cache. */
   if (intel_ioctl(device->fd, DRM_IOCTL_I915_GEM_BUSY, &busy))
      return true;
   return busy.busy != 0;
}

/* Under the lock: takes @bo out of the cache. */
static void
cache_unlink(struct g4vk_bo_cache *cache, struct g4vk_bo *bo)
{
   list_del(&bo->cache_link);
   list_del(&bo->cache_lru);
   cache->bytes -= bo->size;
}

/* Under the lock: moves the BOs to free onto @freed (through cache_lru),
 * from the oldest: all of them if @all, else those idle in the cache for
 * longer than G4VK_BO_CACHE_IDLE_NS and the oldest beyond
 * G4VK_BO_CACHE_MAX_BYTES.  The caller frees them after unlocking.
 */
static void
cache_trim(struct g4vk_bo_cache *cache, int64_t now, bool all,
           struct list_head *freed)
{
   while (!list_is_empty(&cache->lru)) {
      struct g4vk_bo *bo =
         list_last_entry(&cache->lru, struct g4vk_bo, cache_lru);
      if (!all && cache->bytes <= G4VK_BO_CACHE_MAX_BYTES &&
          now - bo->cache_time_ns <= G4VK_BO_CACHE_IDLE_NS)
         break;
      cache_unlink(cache, bo);
      list_addtail(&bo->cache_lru, freed);
   }
}

/* Closes the BOs cache_trim collected (each holds its last reference; a BO
 * the GPU still uses is kept alive by the kernel until it is idle).
 */
static void
free_list(struct g4vk_device *device, struct list_head *freed)
{
   list_for_each_entry_safe(struct g4vk_bo, bo, freed, cache_lru) {
      list_del(&bo->cache_lru);
      g4vk_bo_unref(device, bo);
   }
}

/* Empties the cache; returns whether it held anything. */
static bool
cache_drain(struct g4vk_device *device)
{
   struct g4vk_bo_cache *cache = &device->bo_cache;
   struct list_head freed;
   list_inithead(&freed);

   simple_mtx_lock(&cache->lock);
   cache_trim(cache, 0, true, &freed);
   simple_mtx_unlock(&cache->lock);

   const bool any = !list_is_empty(&freed);
   free_list(device, &freed);
   return any;
}

void
g4vk_bo_cache_init(struct g4vk_device *device)
{
   struct g4vk_bo_cache *cache = &device->bo_cache;
   simple_mtx_init(&cache->lock, mtx_plain);
   cache->bytes = 0;
   list_inithead(&cache->lru);
   for (uint32_t i = 0; i < G4VK_BO_CACHE_BUCKETS; i++)
      list_inithead(&cache->buckets[i]);
}

void
g4vk_bo_cache_finish(struct g4vk_device *device)
{
   cache_drain(device);
   simple_mtx_destroy(&device->bo_cache.lock);
}

/* An idle cached BO of bucket @b, or NULL. */
static struct g4vk_bo *
cache_take(struct g4vk_device *device, int b)
{
   struct g4vk_bo_cache *cache = &device->bo_cache;
   struct g4vk_bo *found = NULL;
   uint32_t tries = 0;

   simple_mtx_lock(&cache->lock);
   list_for_each_entry(struct g4vk_bo, bo, &cache->buckets[b], cache_link) {
      if (!bo_busy(device, bo)) {
         found = bo;
         break;
      }
      if (++tries == G4VK_BO_CACHE_BUSY_TRIES)
         break;
   }
   if (found != NULL)
      cache_unlink(cache, found);
   simple_mtx_unlock(&cache->lock);
   return found;
}

VkResult
g4vk_bo_cache_get(struct g4vk_device *device, uint64_t size, bool map,
                  struct g4vk_bo **bo_out)
{
   size = align64(MAX2(size, 1), 4096);
   const int b = bucket_index(size);
   if (b >= 0) {
      size = bucket_size(b);
      struct g4vk_bo *bo = cache_take(device, b);
      if (bo != NULL && (!map || g4vk_bo_map(device, bo) == VK_SUCCESS)) {
         assert(bo->size == size && bo->refcount == 1);
         g4vk_stat_dev(device, bo_cache_hits, 1);
         g4vk_stat_dev(device, bo_cached_bytes, size);
         *bo_out = bo;
         return VK_SUCCESS;
      }
      /* (A cached BO that cannot be mapped is closed; a new one is tried.) */
      g4vk_bo_unref(device, bo);
   }
   g4vk_stat_dev(device, bo_cache_misses, 1);

   const char *step;
   int err;
   VkResult result = bo_alloc(device, size, map, bo_out, &step, &err);
   /* Out of memory, address space or GTT: give the cached BOs back to the
    * kernel and try once more.
    */
   if (result != VK_SUCCESS && cache_drain(device))
      result = bo_alloc(device, size, map, bo_out, &step, &err);

   if (result == VK_ERROR_OUT_OF_HOST_MEMORY)
      return vk_error(device, result);
   if (result != VK_SUCCESS) {
      return vk_errorf(device, result, "%s of %" PRIu64 " bytes failed: %s",
                       step, size, strerror(-err));
   }
   return VK_SUCCESS;
}

void
g4vk_bo_cache_put(struct g4vk_device *device, struct g4vk_bo *bo)
{
   if (bo == NULL)
      return;

   /* Only batch, state and temporary BOs come here; a BO with kernel
    * tiling (swapchain memory) must never be handed out again.  Without
    * asserts it goes back to the kernel below.
    */
   assert(g4vk_bo_is_reusable(bo));

   /* Another reference (a CPU job, say) may outlive the caller's: the BO
    * then goes back to the kernel with the last unref instead.
    */
   const int b = bucket_index(bo->size);
   if (b < 0 || bucket_size(b) != bo->size || !g4vk_bo_is_reusable(bo) ||
       p_atomic_read(&bo->refcount) != 1) {
      g4vk_bo_unref(device, bo);
      return;
   }

   struct g4vk_bo_cache *cache = &device->bo_cache;
   struct list_head freed;
   list_inithead(&freed);
   const int64_t now = os_time_get_nano();

   simple_mtx_lock(&cache->lock);
   bo->cache_time_ns = now;
   list_add(&bo->cache_link, &cache->buckets[b]);
   list_add(&bo->cache_lru, &cache->lru);
   cache->bytes += bo->size;
   /* @bo itself is the newest and at most 4 MiB: it is never trimmed. */
   cache_trim(cache, now, false, &freed);
   simple_mtx_unlock(&cache->lock);

   free_list(device, &freed);
}

VkResult
g4vk_probe_wc_mmap(int fd, void *log_obj)
{
   const uint64_t size = 4096;
   uint32_t handle = 0;
   int ret = gem_create(fd, size, &handle);
   if (ret) {
      return g4vk_loud_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
                              "WC mmap probe: GEM_CREATE failed: %s",
                              strerror(-ret));
   }

   VkResult result = VK_SUCCESS;
   int err = 0;
   const char *step;
   volatile uint32_t *map = gem_mmap_wc(fd, handle, size, &err, &step);
   if (map == MAP_FAILED) {
      result = g4vk_loud_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
                         "WC mmap probe: %s failed: %s%s", step,
                         strerror(-err),
                         err == -ENODEV ?
                         " (x86 PAT disabled? HOST_VISIBLE memory needs it)" :
                         "");
      goto out;
   }

   /* Two patterns at both ends of the page must read back.  (Not checked:
    * that a new object reads as zero; the drm-shim used for testing reuses
    * memory without clearing it.)
    */
   static const uint32_t patterns[] = { 0x4b56345a, 0xb4a9cba5 };
   for (unsigned p = 0; p < ARRAY_SIZE(patterns) && result == VK_SUCCESS; p++) {
      map[0] = patterns[p];
      map[size / 4 - 1] = ~patterns[p];
      if (map[0] != patterns[p] || map[size / 4 - 1] != ~patterns[p]) {
         result = g4vk_loud_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
                                   "WC mmap probe: read-back 0x%08x/0x%08x, "
                                   "expected 0x%08x/0x%08x", map[0],
                                   map[size / 4 - 1], patterns[p],
                                   ~patterns[p]);
      }
   }
   munmap((void *)map, size);

out:
   gem_close(fd, handle);
   return result;
}

/* ------------------------------------------------------------------------
 * Kernel tiling (legacy I915_GEM_SET_TILING), for X-tiled swapchain images
 * ------------------------------------------------------------------------ */

/* *tiling and *stride in: the request; out: what the kernel set.  Returns
 * a negative errno.  The kernel overwrites the arguments on its error path
 * (crocus_bufmgr.c bo_set_tiling_internal), so they are rebuilt for every
 * retry instead of going through intel_ioctl.
 */
static int
gem_set_tiling(int fd, uint32_t handle, uint32_t *tiling, uint32_t *stride)
{
   struct drm_i915_gem_set_tiling arg;
   int ret;
   do {
      arg = (struct drm_i915_gem_set_tiling) {
         .handle = handle,
         .tiling_mode = *tiling,
         .stride = *stride,
      };
      ret = ioctl(fd, DRM_IOCTL_I915_GEM_SET_TILING, &arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   if (ret == -1)
      return -errno;
   *tiling = arg.tiling_mode;
   *stride = arg.stride;
   return 0;
}

VkResult
g4vk_bo_set_tiling(struct g4vk_device *device, struct g4vk_bo *bo,
                   uint32_t tiling, uint32_t stride)
{
   uint32_t got_tiling = tiling, got_stride = stride;
   int ret = gem_set_tiling(device->fd, bo->gem_handle, &got_tiling,
                            &got_stride);
   if (ret) {
      return g4vk_loud_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                              "SET_TILING(%u, stride %u) failed: %s", tiling,
                              stride, strerror(-ret));
   }

   /* What the kernel now holds, whether or not it is what was asked. */
   bo->tiling = got_tiling;
   bo->tiling_stride = got_stride;

   if (got_tiling != tiling ||
       (tiling != I915_TILING_NONE && got_stride != stride)) {
      return g4vk_loud_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                              "SET_TILING(%u, stride %u) returned mode %u, "
                              "stride %u", tiling, stride, got_tiling,
                              got_stride);
   }
   return VK_SUCCESS;
}

bool
g4vk_probe_set_tiling(int fd)
{
   struct drm_i915_gem_create create = { .size = 64 * 1024 };
   if (intel_ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &create)) {
      mesa_logw("g4vk: tiling probe: GEM_CREATE failed: %s; swapchain "
                "images stay linear", strerror(errno));
      return false;
   }

   const uint32_t want_stride = 512;
   uint32_t tiling = I915_TILING_X, stride = want_stride;
   bool ok = false;
   int ret = gem_set_tiling(fd, create.handle, &tiling, &stride);
   if (ret) {
      mesa_logw("g4vk: tiling probe: SET_TILING(X, %u) failed: %s; "
                "swapchain images stay linear", want_stride, strerror(-ret));
   } else if (tiling != I915_TILING_X || stride != want_stride) {
      mesa_logw("g4vk: tiling probe: SET_TILING(X, %u) returned mode %u, "
                "stride %u; swapchain images stay linear", want_stride,
                tiling, stride);
   } else {
      /* What another process (the X server's dma-buf import) will read. */
      struct drm_i915_gem_get_tiling get = { .handle = create.handle };
      if (intel_ioctl(fd, DRM_IOCTL_I915_GEM_GET_TILING, &get)) {
         mesa_logw("g4vk: tiling probe: GET_TILING failed: %s; swapchain "
                   "images stay linear", strerror(errno));
      } else if (get.tiling_mode != I915_TILING_X) {
         mesa_logw("g4vk: tiling probe: GET_TILING returned mode %u after "
                   "SET_TILING(X); swapchain images stay linear",
                   get.tiling_mode);
      } else {
         ok = true;
      }
   }

   gem_close(fd, create.handle);
   return ok;
}
