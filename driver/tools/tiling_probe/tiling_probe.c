/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 */

/* tiling_probe: checks with raw i915 ioctls what X-tiled swapchain images
 * rely on (performance package S, X-tiled scanout through legacy
 * I915_GEM_SET_TILING), before the driver change is deployed.
 *
 * For each stride a swapchain image of that width gets from ISL (X tiles
 * are 512 bytes wide): GEM_CREATE of stride x 8-row-aligned height,
 * SET_TILING(X, stride) with the returned mode, stride and swizzle checked,
 * GET_TILING on the same fd, PRIME export, import on a second, separately
 * opened fd (what the X server's crocus does with a DRI3 pixmap: no
 * modifier, so GET_TILING decides the layout) and GET_TILING there.  Also
 * checks that the kernel rejects a stride that is not a multiple of 512
 * (5760, a linear 1440-pixel row), docs/research/04 section 1.5.
 *
 * Build (on the laptop; kernel uapi headers from linux-libc-dev, no
 * libdrm):  gcc -O2 -Wall -o tiling_probe tiling_probe.c
 * Run:      ./tiling_probe [node] [second-node]
 *           (default /dev/dri/renderD128 for both; the second fd is always a
 *           separate open, so the import gets its own handle)
 * Exit 0 = every check passed, 1 = a check failed, 2 = setup error.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/i915_drm.h>

static int failures;

static int
xioctl(int fd, unsigned long req, void *arg)
{
   int ret;
   do {
      ret = ioctl(fd, req, arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   return ret;
}

static void
check(int ok, const char *what)
{
   printf("  %-58s %s\n", what, ok ? "ok" : "FAIL");
   if (!ok)
      failures++;
}

static const char *
tiling_name(uint32_t t)
{
   switch (t) {
   case I915_TILING_NONE: return "NONE";
   case I915_TILING_X: return "X";
   case I915_TILING_Y: return "Y";
   default: return "?";
   }
}

static int
gem_create(int fd, uint64_t size, uint32_t *handle)
{
   struct drm_i915_gem_create c = { .size = size };
   if (xioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &c))
      return -errno;
   *handle = c.handle;
   return 0;
}

static void
gem_close(int fd, uint32_t handle)
{
   struct drm_gem_close c = { .handle = handle };
   ioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* The kernel overwrites the arguments on its error path: one attempt per
 * fresh struct, as crocus and g4vk do.
 */
static int
set_tiling(int fd, uint32_t handle, uint32_t tiling, uint32_t stride,
           struct drm_i915_gem_set_tiling *out)
{
   int ret;
   do {
      *out = (struct drm_i915_gem_set_tiling) {
         .handle = handle, .tiling_mode = tiling, .stride = stride,
      };
      ret = ioctl(fd, DRM_IOCTL_I915_GEM_SET_TILING, out);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   return ret == -1 ? -errno : 0;
}

static int
get_tiling(int fd, uint32_t handle, struct drm_i915_gem_get_tiling *out)
{
   *out = (struct drm_i915_gem_get_tiling) { .handle = handle };
   return xioctl(fd, DRM_IOCTL_I915_GEM_GET_TILING, out) ? -errno : 0;
}

static void
probe_stride(int fd, int fd2, uint32_t width_px, uint32_t height_px,
             uint32_t stride)
{
   const uint64_t rows = (height_px + 7) & ~7u;
   const uint64_t size = (stride * rows + 4095) & ~4095ull;
   printf("%ux%u (4 B/px): stride %u, %llu bytes\n", width_px, height_px,
          stride, (unsigned long long)size);

   uint32_t handle;
   int ret = gem_create(fd, size, &handle);
   if (ret) {
      printf("  GEM_CREATE failed: %s\n", strerror(-ret));
      failures++;
      return;
   }

   struct drm_i915_gem_set_tiling st;
   ret = set_tiling(fd, handle, I915_TILING_X, stride, &st);
   if (ret) {
      printf("  SET_TILING(X, %u) failed: %s\n", stride, strerror(-ret));
      failures++;
      gem_close(fd, handle);
      return;
   }
   printf("  SET_TILING returned mode %s, stride %u, swizzle %u\n",
          tiling_name(st.tiling_mode), st.stride, st.swizzle_mode);
   check(st.tiling_mode == I915_TILING_X, "SET_TILING returned mode X");
   check(st.stride == stride, "SET_TILING returned the requested stride");

   struct drm_i915_gem_get_tiling gt;
   ret = get_tiling(fd, handle, &gt);
   if (ret) {
      printf("  GET_TILING failed: %s\n", strerror(-ret));
      failures++;
   } else {
      printf("  GET_TILING (same fd): mode %s, swizzle %u, phys_swizzle %u\n",
             tiling_name(gt.tiling_mode), gt.swizzle_mode,
             gt.phys_swizzle_mode);
      check(gt.tiling_mode == I915_TILING_X, "GET_TILING on the same fd: X");
   }

   struct drm_prime_handle exp = {
      .handle = handle, .flags = DRM_CLOEXEC | DRM_RDWR,
   };
   if (xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &exp)) {
      printf("  PRIME_HANDLE_TO_FD failed: %s\n", strerror(errno));
      failures++;
      gem_close(fd, handle);
      return;
   }
   const off_t dmabuf_size = lseek(exp.fd, 0, SEEK_END);
   check(dmabuf_size == (off_t)size, "dma-buf size (lseek) equals the BO");

   struct drm_prime_handle imp = { .fd = exp.fd };
   if (xioctl(fd2, DRM_IOCTL_PRIME_FD_TO_HANDLE, &imp)) {
      printf("  PRIME_FD_TO_HANDLE on the second fd failed: %s\n",
             strerror(errno));
      failures++;
   } else {
      ret = get_tiling(fd2, imp.handle, &gt);
      if (ret) {
         printf("  GET_TILING (second fd) failed: %s\n", strerror(-ret));
         failures++;
      } else {
         printf("  GET_TILING (second fd, handle %u): mode %s, swizzle %u, "
                "phys_swizzle %u\n", imp.handle, tiling_name(gt.tiling_mode),
                gt.swizzle_mode, gt.phys_swizzle_mode);
         check(gt.tiling_mode == I915_TILING_X,
               "GET_TILING after PRIME import on a second fd: X");
      }
      gem_close(fd2, imp.handle);
   }
   close(exp.fd);
   gem_close(fd, handle);
}

static void
probe_bad_stride(int fd, uint32_t stride)
{
   printf("stride %u (not a multiple of 512)\n", stride);
   uint32_t handle;
   int ret = gem_create(fd, 1 << 20, &handle);
   if (ret) {
      printf("  GEM_CREATE failed: %s\n", strerror(-ret));
      failures++;
      return;
   }
   struct drm_i915_gem_set_tiling st;
   ret = set_tiling(fd, handle, I915_TILING_X, stride, &st);
   printf("  SET_TILING(X, %u): %s\n", stride,
          ret ? strerror(-ret) : "accepted");
   check(ret == -EINVAL, "SET_TILING with a stride not a multiple of 512: EINVAL");
   gem_close(fd, handle);
}

int
main(int argc, char **argv)
{
   const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
   const char *node2 = argc > 2 ? argv[2] : node;

   int fd = open(node, O_RDWR | O_CLOEXEC);
   int fd2 = open(node2, O_RDWR | O_CLOEXEC);
   if (fd < 0 || fd2 < 0) {
      fprintf(stderr, "cannot open %s / %s: %s\n", node, node2,
              strerror(errno));
      return 2;
   }

   char name[32] = { 0 };
   struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };
   if (xioctl(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "i915") != 0) {
      fprintf(stderr, "%s is not an i915 node (driver \"%s\")\n", node, name);
      return 2;
   }

   /* The driver's own probe (g4vk_probe_set_tiling) uses stride 512. */
   probe_stride(fd, fd2, 128, 128, 512);
   /* Swapchain widths: ISL's X pitch is the row rounded up to 512 bytes. */
   probe_stride(fd, fd2, 640, 480, 2560);
   probe_stride(fd, fd2, 1280, 800, 5120);
   probe_stride(fd, fd2, 1440, 900, 6144);
   probe_stride(fd, fd2, 1001, 701, 4096);
   probe_bad_stride(fd, 5760);

   printf("%s: %d check(s) failed\n", failures ? "FAIL" : "PASS", failures);
   close(fd2);
   close(fd);
   return failures ? 1 : 0;
}
