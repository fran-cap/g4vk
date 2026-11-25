/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * k1test: does i915 still process the relocation lists of an execbuf with
 * I915_EXEC_NO_RELOC when an object is not where execobject.offset says?
 * g4vk sets NO_RELOC whenever its presumed offsets match the last placement
 * the kernel reported (g4vk_queue.c) and relies on this when the kernel has
 * moved an object since (evicted from the shared GTT by another client and
 * rebound elsewhere).
 *
 * Per round, on the render node:
 *  1. A batch writes V1 into a 4 KiB target T (PIPE_CONTROL write
 *     immediate, GGTT, address through a relocation).  Normal execbuf; T
 *     lands at X and the batch's address dword holds X + 4.
 *  2. The immediate is changed to V2 (pwrite); the address dword keeps X.
 *  3. The batch is submitted again with I915_EXEC_NO_RELOC, T's
 *     execobject.offset X, the relocation's presumed offset X, and
 *     EXEC_OBJECT_PAD_TO_SIZE 16 MiB on T: its 4 KiB node no longer fits
 *     the request, so the kernel has to bind T elsewhere (the path of an
 *     object rebound after eviction).
 * K1 holds if the kernel reports T at a new offset X2, rewrote the batch's
 * address dword to X2 + 4 and the GPU wrote V2 into T.
 *
 * Build and run on the target (needs only the render node):
 *   gcc -O2 -Wall -Wextra -o k1test k1test.c && ./k1test [rounds]
 * Exit 0: held in every round; 2: broken; 3: T never moved (inconclusive).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/i915_drm.h>

static int fd;

static int
xioctl(unsigned long req, void *arg)
{
   int r;
   do {
      r = ioctl(fd, req, arg);
   } while (r == -1 && (errno == EINTR || errno == EAGAIN));
   return r;
}

static uint32_t
create(uint64_t size)
{
   struct drm_i915_gem_create c = { .size = size };
   if (xioctl(DRM_IOCTL_I915_GEM_CREATE, &c)) {
      perror("GEM_CREATE");
      exit(1);
   }
   return c.handle;
}

static void
pwrite_(uint32_t h, uint64_t off, const void *data, uint64_t size)
{
   struct drm_i915_gem_pwrite p = { .handle = h, .offset = off, .size = size,
                                    .data_ptr = (uintptr_t)data };
   if (xioctl(DRM_IOCTL_I915_GEM_PWRITE, &p)) {
      perror("PWRITE");
      exit(1);
   }
}

static uint32_t
pread32(uint32_t h, uint64_t off)
{
   uint32_t v = 0xdeadbeef;
   struct drm_i915_gem_pread p = { .handle = h, .offset = off, .size = 4,
                                   .data_ptr = (uintptr_t)&v };
   if (xioctl(DRM_IOCTL_I915_GEM_PREAD, &p)) {
      perror("PREAD");
      exit(1);
   }
   return v;
}

static void
wait_bo(uint32_t h)
{
   struct drm_i915_gem_wait w = { .bo_handle = h, .timeout_ns = -1 };
   xioctl(DRM_IOCTL_I915_GEM_WAIT, &w);
}

static void
gclose(uint32_t h)
{
   struct drm_gem_close c = { .handle = h };
   xioctl(DRM_IOCTL_GEM_CLOSE, &c);
}

int
main(int argc, char **argv)
{
   const int rounds = argc > 1 ? atoi(argv[1]) : 8;
   fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      perror("open /dev/dri/renderD128");
      return 1;
   }
   int held = 0, unmoved = 0, broken = 0;
   for (int r = 0; r < rounds; r++) {
      const uint32_t T = create(4096), B = create(4096);
      const uint32_t V1 = 0x11110000u + r, V2 = 0x22220000u + r;
      const uint32_t batch[8] = {
         0x69040000,             /* PIPELINE_SELECT 3D */
         0x7a004002,             /* PIPE_CONTROL, post-sync write immediate */
         0x00000004,             /* address (relocated) | GGTT */
         V1, 0,                  /* immediate data */
         0x05000000,             /* MI_BATCH_BUFFER_END */
         0, 0,
      };
      pwrite_(B, 0, batch, sizeof(batch));

      struct drm_i915_gem_relocation_entry rel = {
         .target_handle = T,
         .delta = 4,
         .offset = 2 * 4,
         .presumed_offset = 0,
         .read_domains = I915_GEM_DOMAIN_RENDER,
         .write_domain = I915_GEM_DOMAIN_RENDER,
      };
      struct drm_i915_gem_exec_object2 obj[2] = {
         { .handle = T, .flags = EXEC_OBJECT_WRITE },
         { .handle = B, .relocation_count = 1, .relocs_ptr = (uintptr_t)&rel },
      };
      struct drm_i915_gem_execbuffer2 eb = {
         .buffers_ptr = (uintptr_t)obj, .buffer_count = 2,
         .batch_len = sizeof(batch), .flags = I915_EXEC_RENDER,
      };
      if (xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb)) {
         perror("EXECBUFFER2 (1)");
         return 1;
      }
      wait_bo(B);
      const uint64_t X = obj[0].offset, BX = obj[1].offset;
      const uint32_t t1 = pread32(T, 0), d1 = pread32(B, 2 * 4);

      pwrite_(B, 3 * 4, &V2, 4);

      rel.presumed_offset = X;
      obj[0].offset = X;
      obj[0].flags |= EXEC_OBJECT_PAD_TO_SIZE;
      obj[0].pad_to_size = 16u << 20;
      obj[1].offset = BX;
      eb.flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC;
      if (xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb)) {
         perror("EXECBUFFER2 (2, NO_RELOC)");
         return 1;
      }
      wait_bo(B);
      const uint64_t X2 = obj[0].offset;
      const uint32_t t2 = pread32(T, 0), d2 = pread32(B, 2 * 4);

      const char *verdict;
      if (t1 != V1 || d1 != (uint32_t)(X + 4)) {
         verdict = "BROKEN (first submission)";
         broken++;
      } else if (X2 == X) {
         verdict = t2 == V2 ? "inconclusive (T did not move)" : "BROKEN";
         if (t2 == V2)
            unmoved++;
         else
            broken++;
      } else if (t2 == V2 && d2 == (uint32_t)(X2 + 4)) {
         verdict = "holds (moved and relocated)";
         held++;
      } else {
         verdict = "BROKEN (moved, not relocated)";
         broken++;
      }
      printf("round %d: T at 0x%llx -> 0x%llx, address dword 0x%08x -> "
             "0x%08x, T 0x%08x -> 0x%08x: %s\n", r,
             (unsigned long long)X, (unsigned long long)X2, d1, d2, t1, t2,
             verdict);
      gclose(T);
      gclose(B);
   }
   printf("k1test: %d held, %d inconclusive, %d broken\n", held, unmoved,
          broken);
   return broken ? 2 : unmoved == rounds ? 3 : 0;
}
