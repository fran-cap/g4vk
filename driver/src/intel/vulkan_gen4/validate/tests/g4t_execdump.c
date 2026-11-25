/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2.  Test helper, not installed: an LD_PRELOAD ioctl interposer
 * that writes the execbufs g4vk submits under the no-op drm-shim as .g4x
 * captures, so that the walker can be run on real g4vk command streams
 * before the validating shim (P1) exists.
 *
 *    LD_PRELOAD=libg4val_execdump.so:libintel_noop_drm_shim.so
 *    G4T_EXECDUMP_DIR=<dir>     where exec-<pid>-<n>.g4x go (required)
 *    G4T_EXECDUMP_MAX=<n>       execbufs written per process (default 64)
 *
 * It is not a model of the kernel (that is P1): objects get fixed
 * addresses on first sight (from 0x00100000, 4 KiB aligned, a guard page
 * between objects), every relocation entry is applied to a copy of the
 * contents, nothing is written back to the driver (exec_object.offset
 * stays 0, so the driver keeps taking its relocation path, as under the
 * plain no-op shim).  Contents come from the shim's own mapping
 * (DRM_IOCTL_I915_GEM_MMAP), sizes from GEM_CREATE / GEM_CREATE_EXT, the
 * tiling from GEM_GET_TILING.  Objects of unknown size are recorded
 * without contents.
 */

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/i915_drm.h"
#include "util/macros.h"
#include "util/ralloc.h"

#include "../g4val_capture.h"

struct obj {
   uint64_t size;
   uint64_t gtt;     /* 0 until first used by an execbuf */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int (*real_ioctl)(int, unsigned long, ...);
static struct obj *objs;
static uint32_t obj_count;
static uint64_t next_gtt = 0x00100000;
static uint32_t dumped;

static struct obj *
obj_get(uint32_t handle)
{
   if (handle >= obj_count) {
      const uint32_t n = MAX2(handle + 1, obj_count * 2 + 64);
      struct obj *o = realloc(objs, sizeof(*o) * n);
      if (o == NULL)
         return NULL;
      memset(o + obj_count, 0, sizeof(*o) * (n - obj_count));
      objs = o;
      obj_count = n;
   }
   return &objs[handle];
}

static uint32_t
dump_max(void)
{
   const char *s = getenv("G4T_EXECDUMP_MAX");
   return s != NULL && s[0] ? (uint32_t)strtoul(s, NULL, 0) : 64;
}

static void
dump_execbuf(int fd, const struct drm_i915_gem_execbuffer2 *eb)
{
   const char *dir = getenv("G4T_EXECDUMP_DIR");
   if (dir == NULL || dir[0] == '\0' || dumped >= dump_max())
      return;
   const struct drm_i915_gem_exec_object2 *eo =
      (const struct drm_i915_gem_exec_object2 *)(uintptr_t)eb->buffers_ptr;
   const uint32_t n = eb->buffer_count;

   void *mem = ralloc_context(NULL);
   struct g4val_capture *cap = g4val_capture_create(mem);
   if (cap == NULL)
      goto out;
   cap->pci_id = 0x2a42;
   cap->stream = 0;
   cap->seq = dumped;
   cap->exec_flags = eb->flags;
   cap->batch_start = eb->batch_start_offset;
   cap->batch_len = eb->batch_len;
   cap->num_cliprects = eb->num_cliprects;
   cap->cliprects_ptr = eb->cliprects_ptr;
   cap->rsvd1 = eb->rsvd1;

   uint64_t *gtt = calloc(MAX2(n, 1), sizeof(uint64_t));
   if (gtt == NULL)
      goto out;
   for (uint32_t i = 0; i < n; i++) {
      struct obj *o = obj_get(eo[i].handle);
      const uint64_t size = o != NULL && o->size ? o->size : 4096;
      if (o != NULL && o->gtt == 0) {
         o->gtt = next_gtt;
         next_gtt += (size + 4095) / 4096 * 4096 + 4096;
      }
      gtt[i] = o != NULL ? o->gtt : 0;
      const uint32_t index = g4val_capture_add_bo(cap, eo[i].handle, size, gtt[i]);
      if (index != i)
         goto out_gtt;
      struct g4val_bo *bo = &cap->bos[i];
      bo->offset_in = eo[i].offset;
      bo->exec_flags = eo[i].flags;
      if (bo->offset_in != bo->gtt)
         bo->flags |= G4VAL_BO_MOVED;

      struct drm_i915_gem_get_tiling t = { .handle = eo[i].handle };
      if (real_ioctl(fd, DRM_IOCTL_I915_GEM_GET_TILING, &t) == 0) {
         bo->tiling = (uint8_t)t.tiling_mode;
      }
      if (o == NULL || o->size == 0)
         continue;
      struct drm_i915_gem_mmap m = { .handle = eo[i].handle, .size = o->size };
      if (real_ioctl(fd, DRM_IOCTL_I915_GEM_MMAP, &m) == 0 && m.addr_ptr != 0)
         g4val_capture_set_contents(cap, i, (const void *)(uintptr_t)m.addr_ptr, o->size);
   }
   cap->moved = true;
   cap->relocs_skipped = false;

   /* Relocations, applied as a kernel that placed every object would. */
   for (uint32_t i = 0; i < n; i++) {
      const struct drm_i915_gem_relocation_entry *re =
         (const struct drm_i915_gem_relocation_entry *)(uintptr_t)eo[i].relocs_ptr;
      if (eo[i].relocation_count == 0)
         continue;
      struct g4val_reloc *r = ralloc_array(cap, struct g4val_reloc, eo[i].relocation_count);
      if (r == NULL)
         goto out_gtt;
      uint8_t *map = cap->bos[i].map ? g4val_capture_map_rw(cap, i) : NULL;
      for (uint32_t k = 0; k < eo[i].relocation_count; k++) {
         uint32_t target = re[k].target_handle;
         if (!(eb->flags & I915_EXEC_HANDLE_LUT)) {
            target = G4VAL_NONE;
            for (uint32_t j = 0; j < n; j++) {
               if (eo[j].handle == re[k].target_handle)
                  target = j;
            }
         }
         r[k] = (struct g4val_reloc) {
            .offset = (uint32_t)re[k].offset,
            .delta = re[k].delta,
            .target_index = target < n ? target : G4VAL_NONE,
            .read_domains = re[k].read_domains,
            .write_domain = re[k].write_domain,
            .presumed_in = re[k].presumed_offset,
         };
         if (target < n && map != NULL && re[k].offset + 4 <= cap->bos[i].size) {
            const uint32_t v = (uint32_t)(gtt[target] + re[k].delta);
            memcpy(map + re[k].offset, &v, 4);
            r[k].applied = true;
         }
      }
      cap->bos[i].relocs = r;
      cap->bos[i].reloc_count = eo[i].relocation_count;
   }

   char path[4096];
   snprintf(path, sizeof(path), "%s/exec-%ld-%04u%s", dir, (long)getpid(),
            dumped, G4VAL_CAPTURE_EXT);
   const struct g4val_capture *one[1] = { cap };
   const int ret = g4val_capture_write_file(path, one, 1, 0);
   if (ret != G4VAL_OK)
      fprintf(stderr, "g4t_execdump: %s: %s\n", path, g4val_status_string(ret));
   dumped++;
out_gtt:
   free(gtt);
out:
   ralloc_free(mem);
}

/* The libc symbol this module interposes. */
PUBLIC int ioctl(int fd, unsigned long request, ...);

PUBLIC int
ioctl(int fd, unsigned long request, ...)
{
   va_list args;
   va_start(args, request);
   void *arg = va_arg(args, void *);
   va_end(args);

   if (real_ioctl == NULL)
      real_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
   if (real_ioctl == NULL) {
      errno = ENOSYS;
      return -1;
   }

   const int ret = real_ioctl(fd, request, arg);
   if (ret != 0)
      return ret;

   pthread_mutex_lock(&lock);
   switch (request) {
   case DRM_IOCTL_I915_GEM_CREATE: {
      const struct drm_i915_gem_create *c = arg;
      struct obj *o = obj_get(c->handle);
      if (o != NULL)
         *o = (struct obj) { .size = c->size };
      break;
   }
   case DRM_IOCTL_I915_GEM_CREATE_EXT: {
      const struct drm_i915_gem_create_ext *c = arg;
      struct obj *o = obj_get(c->handle);
      if (o != NULL)
         *o = (struct obj) { .size = c->size };
      break;
   }
   case DRM_IOCTL_GEM_CLOSE: {
      const struct drm_gem_close *c = arg;
      if (c->handle < obj_count)
         objs[c->handle] = (struct obj) { 0 };
      break;
   }
   case DRM_IOCTL_I915_GEM_EXECBUFFER2:
   case DRM_IOCTL_I915_GEM_EXECBUFFER2_WR:
      dump_execbuf(fd, arg);
      break;
   default:
      break;
   }
   pthread_mutex_unlock(&lock);
   return ret;
}
