/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * GEM buffer objects.  Modelled on crocus_bufmgr.c (GEM_CREATE, GEM_CLOSE,
 * GEM_MMAP_OFFSET with I915_MMAP_OFFSET_WC) and hasvk anv_gem.c, minus the
 * BO cache and every LLC / softpin / local-memory path.
 */

#include "g4vk_bo.h"
#include "g4vk_private.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>

#include "drm-uapi/i915_drm.h"
#include "common/intel_gem.h"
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

/* Returns MAP_FAILED and sets *err to a negative errno on failure. */
static void *
gem_mmap_wc(int fd, uint32_t handle, uint64_t size, int *err,
            const char **step)
{
   struct drm_i915_gem_mmap_offset mmap_arg = {
      .handle = handle,
      .flags = I915_MMAP_OFFSET_WC,
   };

   *step = "DRM_IOCTL_I915_GEM_MMAP_OFFSET(WC)";
   if (intel_ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &mmap_arg)) {
      *err = -errno;
      return MAP_FAILED;
   }

   /* Without x86 PAT the kernel accepts the ioctl on some paths and refuses
    * the mapping itself with -ENODEV (docs/research/04 section 1.6), so the
    * mmap result is checked separately.
    */
   *step = "mmap() of the WC offset";
   void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                    mmap_arg.offset);
   if (map == MAP_FAILED)
      *err = -errno;
   return map;
}

VkResult
g4vk_bo_create(struct g4vk_device *device, uint64_t size,
               struct g4vk_bo **bo_out)
{
   struct g4vk_bo *bo = vk_zalloc(&device->vk.alloc, sizeof(*bo), 8,
                                  VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (bo == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   size = align64(size, 4096);

   int ret = gem_create(device->fd, size, &bo->gem_handle);
   if (ret) {
      vk_free(&device->vk.alloc, bo);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "GEM_CREATE of %" PRIu64 " bytes failed: %s",
                       size, strerror(-ret));
   }

   bo->size = size;
   bo->refcount = 1;
   g4vk_stat_dev(device, gem_creates, 1);
   g4vk_stat_dev(device, gem_create_bytes, size);
   *bo_out = bo;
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

   if (bo->map) {
      VG(VALGRIND_FREELIKE_BLOCK(bo->map, 0));
      munmap(bo->map, bo->size);
   }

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
