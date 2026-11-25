/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1.  Unit tests of libg4vk_val_drm_shim.so: run with the shim in
 * LD_PRELOAD (meson sets it, with INTEL_STUB_GPU_PLATFORM=g4x,
 * G4VAL_MOVE=none and G4VAL_CAPTURE=<argv[1]>), the test drives the ioctl
 * handlers through ioctl() on the shim's render node, as the driver does:
 *
 *    GEM_CREATE zero fill and size rounding; relocation written when the
 *    presumed offset differs; skipped under NO_RELOC with nothing moved
 *    (even a wrong presumed value: the stale dword stays); processed under
 *    NO_RELOC after an eviction; per-entry skip without NO_RELOC; offsets
 *    and presumed offsets written back, not written back after a failed
 *    relocation; HANDLE_LUT and handle targets; the EINVAL/ENOENT/EPERM
 *    cases; movement modes; SET/GET_TILING stride rules; MMAP_OFFSET
 *    flags; BUSY/WAIT busy model; caching; GETPARAM; the annotation
 *    receiver and the capture written per execbuf (read back with the
 *    library and printed with g4vk-batchcheck, argv[2]).
 *
 * Usage: g4val-test-shim <capture dir> <g4vk-batchcheck>
 */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "drm-uapi/i915_drm.h"
#include "util/ralloc.h"

#include "../../g4val_capture.h"
#include "../../shim/g4val_shim.h"

extern char **environ;

static int failures;
static int fd = -1;
static const char *capture_dir;
static const char *batchcheck;

#define CHECK(cond, ...)                                                     \
   do {                                                                      \
      if (!(cond)) {                                                         \
         failures++;                                                         \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
         fprintf(stderr, __VA_ARGS__);                                       \
         fputc('\n', stderr);                                                \
      }                                                                      \
   } while (0)

#define MI_BATCH_BUFFER_END (0x0Au << 23)

static g4val_shim_set_move_fn set_move;
static g4val_shim_evict_all_fn evict_all;
static g4val_shim_set_busy_fn set_busy;
static g4val_annotate_fn annotate;

/* ioctl(); returns 0 or the errno. */
static int
xioctl(unsigned long request, void *arg)
{
   int ret;
   do {
      ret = ioctl(fd, request, arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   return ret == 0 ? 0 : (ret == -1 ? errno : -ret);
}

static uint32_t
create(uint64_t size)
{
   struct drm_i915_gem_create c = { .size = size };
   const int err = xioctl(DRM_IOCTL_I915_GEM_CREATE, &c);
   CHECK(err == 0, "GEM_CREATE(%" PRIu64 "): %s", size, strerror(err));
   return c.handle;
}

static void
gem_close(uint32_t handle)
{
   struct drm_gem_close c = { .handle = handle };
   CHECK(xioctl(DRM_IOCTL_GEM_CLOSE, &c) == 0, "GEM_CLOSE");
}

static uint32_t *
map(uint32_t handle, uint64_t size)
{
   struct drm_i915_gem_mmap_offset m = {
      .handle = handle, .flags = I915_MMAP_OFFSET_WC,
   };
   const int err = xioctl(DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m);
   CHECK(err == 0, "MMAP_OFFSET: %s", strerror(err));
   void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
   CHECK(p != MAP_FAILED, "mmap: %s", strerror(errno));
   return p == MAP_FAILED ? NULL : p;
}

/* One batch BO and one target BO, with one relocation at batch dword 4
 * pointing at target + 0x40.
 */
struct pair {
   uint32_t batch, target;
   uint32_t *bmap;
   struct drm_i915_gem_exec_object2 obj[2];
   struct drm_i915_gem_relocation_entry reloc;
};

static void
pair_init(struct pair *p)
{
   memset(p, 0, sizeof(*p));
   p->batch = create(4096);
   p->target = create(8192);
   p->bmap = map(p->batch, 4096);
   if (p->bmap != NULL) {
      p->bmap[0] = MI_BATCH_BUFFER_END;
      p->bmap[1] = 0;
   }
   p->reloc = (struct drm_i915_gem_relocation_entry) {
      .target_handle = 1,          /* HANDLE_LUT index */
      .delta = 0x40,
      .offset = 16,
      .presumed_offset = 0,
      .read_domains = I915_GEM_DOMAIN_INSTRUCTION,
   };
   p->obj[0] = (struct drm_i915_gem_exec_object2) {
      .handle = p->batch,
      .relocation_count = 1,
      .relocs_ptr = (uintptr_t)&p->reloc,
   };
   p->obj[1] = (struct drm_i915_gem_exec_object2) { .handle = p->target };
}

static void
pair_fini(struct pair *p)
{
   if (p->bmap)
      munmap(p->bmap, 4096);
   gem_close(p->batch);
   gem_close(p->target);
}

static struct drm_i915_gem_execbuffer2
exec_args(struct drm_i915_gem_exec_object2 *obj, uint32_t count, uint64_t flags)
{
   return (struct drm_i915_gem_execbuffer2) {
      .buffers_ptr = (uintptr_t)obj,
      .buffer_count = count,
      .batch_len = 8,
      .flags = I915_EXEC_RENDER | I915_EXEC_BATCH_FIRST | flags,
   };
}

static int
exec(struct pair *p, uint64_t flags)
{
   struct drm_i915_gem_execbuffer2 eb =
      exec_args(p->obj, 2, I915_EXEC_HANDLE_LUT | flags);
   return xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb);
}

static bool
valid_gtt(uint64_t a)
{
   return a >= 0x100000 && a < 0x80000000ull && (a & 4095) == 0;
}

/* --- tests ----------------------------------------------------------------------- */

static void
test_create(void)
{
   struct drm_i915_gem_create c = { .size = 100 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_CREATE, &c) == 0 && c.size == 4096,
         "GEM_CREATE rounds 100 to a page (got %" PRIu64 ")", (uint64_t)c.size);
   gem_close(c.handle);

   c = (struct drm_i915_gem_create) { .size = 0 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_CREATE, &c) == EINVAL, "size 0: EINVAL");

   /* Contents of a freed object never show up in a new one. */
   for (int round = 0; round < 3; round++) {
      const uint32_t h = create(65536);
      uint32_t *m = map(h, 65536);
      if (m == NULL)
         return;
      bool zero = true;
      for (uint32_t i = 0; i < 65536 / 4; i++)
         zero &= m[i] == 0;
      CHECK(zero, "new object not zero-filled (round %d)", round);
      memset(m, 0xa5, 65536);
      munmap(m, 65536);
      gem_close(h);
   }
}

static void
test_reloc_basic(void)
{
   set_move("none");
   struct pair p;
   pair_init(&p);
   if (p.bmap == NULL)
      return;

   /* First execbuf: nothing placed, presumed 0: the dword is written. */
   int err = exec(&p, 0);
   CHECK(err == 0, "execbuf: %s", strerror(err));
   const uint64_t b0 = p.obj[0].offset, t0 = p.obj[1].offset;
   CHECK(valid_gtt(b0) && valid_gtt(t0) && b0 != t0,
         "offsets written back: 0x%" PRIx64 " 0x%" PRIx64, b0, t0);
   CHECK(t0 >= b0 + 4096 + 4096 || b0 >= t0 + 8192 + 4096,
         "objects overlap or lack the guard page");
   CHECK(p.bmap[4] == (uint32_t)(t0 + 0x40), "relocated dword 0x%08x, "
         "expected 0x%08" PRIx64, p.bmap[4], t0 + 0x40);
   CHECK(p.reloc.presumed_offset == t0, "presumed_offset written back");

   /* NO_RELOC, nothing moved: the lists are not processed at all, even
    * an entry whose presumed value is wrong (the stale dword stays: what
    * K-02 / K-01 then report).
    */
   p.bmap[4] = 0xdeadbeef;
   p.reloc.presumed_offset = 0x12345000;
   err = exec(&p, I915_EXEC_NO_RELOC);
   CHECK(err == 0, "NO_RELOC execbuf: %s", strerror(err));
   CHECK(p.bmap[4] == 0xdeadbeef, "NO_RELOC with nothing moved rewrote the "
         "dword (0x%08x)", p.bmap[4]);
   CHECK(p.reloc.presumed_offset == 0x12345000,
         "NO_RELOC skip touched presumed_offset");
   CHECK(p.obj[0].offset == b0 && p.obj[1].offset == t0, "objects moved");

   /* Without NO_RELOC: entries are still skipped one by one when their
    * presumed value equals the placement (the kernel trusts it).
    */
   p.reloc.presumed_offset = t0;
   err = exec(&p, 0);
   CHECK(err == 0 && p.bmap[4] == 0xdeadbeef,
         "entry with a matching presumed offset was rewritten");
   /* ... and rewritten when it differs. */
   p.reloc.presumed_offset = 0;
   err = exec(&p, 0);
   CHECK(err == 0 && p.bmap[4] == (uint32_t)(t0 + 0x40),
         "entry with a stale presumed offset not rewritten (0x%08x)", p.bmap[4]);

   /* Eviction (another client), then NO_RELOC with the old offsets: the
    * objects move, so every list is processed after all.
    */
   evict_all();
   err = exec(&p, I915_EXEC_NO_RELOC);
   CHECK(err == 0, "NO_RELOC after eviction: %s", strerror(err));
   const uint64_t b1 = p.obj[0].offset, t1 = p.obj[1].offset;
   CHECK(valid_gtt(b1) && valid_gtt(t1) && b1 != b0 && t1 != t0,
         "evicted objects did not get new addresses (0x%" PRIx64 " 0x%" PRIx64
         ")", b1, t1);
   CHECK(p.bmap[4] == (uint32_t)(t1 + 0x40),
         "relocation not processed after the move (0x%08x)", p.bmap[4]);
   CHECK(p.reloc.presumed_offset == t1, "presumed_offset after the move");

   /* Without HANDLE_LUT the target is a GEM handle. */
   evict_all();
   p.reloc.target_handle = p.target;
   struct drm_i915_gem_execbuffer2 eb = exec_args(p.obj, 2, 0);
   err = xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb);
   CHECK(err == 0 && p.bmap[4] == (uint32_t)(p.obj[1].offset + 0x40),
         "relocation by handle: %s", strerror(err));
   /* ... and an index that is no handle of the list is ENOENT. */
   p.reloc.target_handle = 0x7fff;
   p.reloc.presumed_offset = 0;
   err = xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb);
   CHECK(err == ENOENT, "unknown relocation target handle: %s", strerror(err));
   pair_fini(&p);
}

static void
test_moves(void)
{
   struct pair a, b;
   pair_init(&a);
   pair_init(&b);

   set_move("none");
   CHECK(exec(&a, 0) == 0 && exec(&b, 0) == 0, "execbufs");
   uint64_t a0 = a.obj[1].offset;
   CHECK(exec(&a, I915_EXEC_NO_RELOC) == 0 && a.obj[1].offset == a0,
         "move=none moved an object");

   /* evict:1: every execbuf unbinds what it did not name. */
   set_move("evict:1");
   CHECK(exec(&b, I915_EXEC_NO_RELOC) == 0, "execbuf b");
   CHECK(exec(&a, I915_EXEC_NO_RELOC) == 0, "execbuf a");
   CHECK(a.obj[1].offset != a0 && a.bmap[4] == (uint32_t)(a.obj[1].offset + 0x40),
         "evict:1 did not move a's objects or the relocation was not applied");

   /* all: movement happens after an execbuf, so from the second execbuf
    * on every execbuf finds every object moved.
    */
   set_move("all");
   CHECK(exec(&a, I915_EXEC_NO_RELOC) == 0, "execbuf a");
   for (int i = 0; i < 3; i++) {
      const uint64_t before = a.obj[1].offset;
      CHECK(exec(&a, I915_EXEC_NO_RELOC) == 0 && a.obj[1].offset != before &&
            a.bmap[4] == (uint32_t)(a.obj[1].offset + 0x40),
            "move=all round %d", i);
   }
   set_move("none");
   CHECK(set_move("evict:0") != 0 && set_move("random:101") != 0 &&
         set_move("bogus") != 0 && set_move("random:5") == 0,
         "G4VAL_MOVE parsing");
   set_move("none");
   pair_fini(&a);
   pair_fini(&b);
}

static void
test_exec_errors(void)
{
   set_move("none");
   struct pair p;
   pair_init(&p);
   CHECK(exec(&p, 0) == 0, "baseline execbuf");
   const uint64_t b0 = p.obj[0].offset, t0 = p.obj[1].offset;
   struct drm_i915_gem_execbuffer2 eb;

#define EXPECT(errv, what)                                                   \
   do {                                                                      \
      const int _e = xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb);            \
      CHECK(_e == (errv), "%s: got %s, expected %s", what, strerror(_e),     \
            strerror(errv));                                                 \
   } while (0)

   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.batch_len = 12;
   EXPECT(EINVAL, "batch_len not a multiple of 8");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.batch_start_offset = 4;
   EXPECT(EINVAL, "batch_start_offset not a multiple of 8");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.batch_len = 8192;
   EXPECT(EINVAL, "batch beyond its object");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.cliprects_ptr = 0x1000;
   EXPECT(EINVAL, "cliprects_ptr without FENCE_ARRAY");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.num_cliprects = 1;
   EXPECT(EINVAL, "num_cliprects without FENCE_ARRAY");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT | (1ull << 40));
   EXPECT(EINVAL, "unknown execbuf flag");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.flags = (eb.flags & ~(uint64_t)I915_EXEC_RING_MASK) | I915_EXEC_BLT;
   EXPECT(EINVAL, "BLT ring on Gen4");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT | I915_EXEC_SECURE);
   EXPECT(EPERM, "SECURE");
   eb = exec_args(p.obj, 0, I915_EXEC_HANDLE_LUT);
   EXPECT(EINVAL, "buffer_count 0");
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.rsvd1 = 77;
   EXPECT(ENOENT, "unknown context");

   /* Objects. */
   struct drm_i915_gem_exec_object2 o[3] = { p.obj[0], p.obj[1], p.obj[1] };
   eb = exec_args(o, 3, I915_EXEC_HANDLE_LUT);
   EXPECT(EINVAL, "object listed twice");
   o[2].handle = 0x7ffe;
   EXPECT(ENOENT, "unknown handle");
   o[0].flags = EXEC_OBJECT_WRITE;
   o[2] = p.obj[1];
   eb = exec_args(o, 2, I915_EXEC_HANDLE_LUT);
   EXPECT(EINVAL, "EXEC_OBJECT_WRITE on the batch");
   o[0].flags = 1ull << 40;
   EXPECT(EINVAL, "unknown object flag");
   o[0].flags = 0;
   o[1].alignment = 3 * 4096;
   EXPECT(EINVAL, "alignment not a power of two");
   o[1].alignment = 0;

   /* Relocation entries (checked when the entry is applied).  After the
    * failure the offsets are not written back.
    */
   p.obj[0].offset = p.obj[1].offset = 0x4000;    /* stale: forces relocation */
   p.reloc.presumed_offset = 0;
   p.reloc.offset = 4096;
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   EXPECT(EINVAL, "relocation beyond its object");
   CHECK(p.obj[0].offset == 0x4000 && p.obj[1].offset == 0x4000,
         "offsets written back after a failed relocation");
   p.reloc.offset = 18;
   EXPECT(EINVAL, "relocation not 4-byte aligned");
   p.reloc.offset = 16;
   p.reloc.write_domain = I915_GEM_DOMAIN_RENDER | I915_GEM_DOMAIN_SAMPLER;
   EXPECT(EINVAL, "two write domains");
   p.reloc.write_domain = I915_GEM_DOMAIN_CPU;
   EXPECT(EINVAL, "CPU write domain");
   p.reloc.write_domain = 0;
   p.reloc.target_handle = 2;
   EXPECT(ENOENT, "relocation index outside the list (HANDLE_LUT)");
   p.reloc.target_handle = 1;
   /* An out-of-bounds entry whose presumed value matches is never looked
    * at (the kernel skips it before the bounds check).
    */
   p.obj[0].offset = b0;
   p.obj[1].offset = t0;
   p.reloc.offset = 4096;
   p.reloc.presumed_offset = t0;
   EXPECT(0, "skipped out-of-bounds entry");
   p.reloc.offset = 16;
   eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   EXPECT(0, "valid execbuf after the errors");
#undef EXPECT
   pair_fini(&p);
}

static void
test_tiling(void)
{
   const uint32_t h = create(64 * 1024);
   struct drm_i915_gem_set_tiling t;
   struct drm_i915_gem_get_tiling gt;

   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_X, .stride = 512 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == 0 &&
         t.tiling_mode == I915_TILING_X && t.stride == 512, "X, 512");
   gt = (struct drm_i915_gem_get_tiling) { .handle = h };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_GET_TILING, &gt) == 0 &&
         gt.tiling_mode == I915_TILING_X, "GET_TILING after X");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_X, .stride = 256 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == EINVAL, "X, 256: EINVAL");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_X, .stride = 0 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == EINVAL, "X, 0: EINVAL");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_X, .stride = 512 * 257 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == EINVAL, "X, pitch over the fence limit: EINVAL");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_Y, .stride = 128 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == 0 && t.stride == 128, "Y, 128");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = 3, .stride = 512 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == EINVAL, "mode 3: EINVAL");
   t = (struct drm_i915_gem_set_tiling) { .handle = h, .tiling_mode = I915_TILING_NONE, .stride = 512 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == 0 && t.stride == 0, "NONE clears the stride");
   t = (struct drm_i915_gem_set_tiling) { .handle = 0x7ffe, .tiling_mode = I915_TILING_X, .stride = 512 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_TILING, &t) == ENOENT, "unknown handle: ENOENT");
   gem_close(h);
}

static void
test_mmap_caching_param(void)
{
   const uint32_t h = create(4096);
   struct drm_i915_gem_mmap_offset m = { .handle = h, .flags = 7 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m) == EINVAL, "mmap flags 7");
   m = (struct drm_i915_gem_mmap_offset) { .handle = h, .flags = I915_MMAP_OFFSET_FIXED };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m) == ENODEV, "FIXED on integrated");
   m = (struct drm_i915_gem_mmap_offset) { .handle = 0x7ffe, .flags = I915_MMAP_OFFSET_WC };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m) == ENOENT, "mmap unknown handle");

   struct drm_i915_gem_caching c = { .handle = h, .caching = I915_CACHING_CACHED };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_CACHING, &c) == 0, "SET_CACHING");
   c = (struct drm_i915_gem_caching) { .handle = h };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_GET_CACHING, &c) == 0 &&
         c.caching == I915_CACHING_CACHED, "GET_CACHING");
   c = (struct drm_i915_gem_caching) { .handle = h, .caching = 5 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_SET_CACHING, &c) == EINVAL, "caching 5");
   gem_close(h);

   static const struct { int param, value; } params[] = {
      { I915_PARAM_CHIPSET_ID, 0x2a42 },
      { I915_PARAM_HAS_EXEC_NO_RELOC, 1 },
      { I915_PARAM_HAS_EXEC_HANDLE_LUT, 1 },
      { I915_PARAM_HAS_EXEC_BATCH_FIRST, 1 },
      { I915_PARAM_HAS_EXEC_FENCE_ARRAY, 1 },
      { I915_PARAM_HAS_BLT, 0 },
      { I915_PARAM_HAS_LLC, 0 },
      { I915_PARAM_HAS_ALIASING_PPGTT, I915_GEM_PPGTT_NONE },
      { I915_PARAM_MMAP_GTT_VERSION, 4 },
   };
   for (unsigned i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
      int v = -1;
      drm_i915_getparam_t gp = { .param = params[i].param, .value = &v };
      CHECK(xioctl(DRM_IOCTL_I915_GETPARAM, &gp) == 0 && v == params[i].value,
            "GETPARAM %d = %d, expected %d", params[i].param, v,
            params[i].value);
   }
}

static void
test_busy(void)
{
   set_move("none");
   struct pair p;
   pair_init(&p);
   struct drm_i915_gem_busy b;

   CHECK(exec(&p, 0) == 0, "execbuf");
   b = (struct drm_i915_gem_busy) { .handle = p.target };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy == 0,
         "G4VAL_BUSY=0: idle");

   set_busy(1);
   p.reloc.write_domain = I915_GEM_DOMAIN_RENDER;
   p.reloc.read_domains = I915_GEM_DOMAIN_RENDER;
   CHECK(exec(&p, 0) == 0, "execbuf");
   b = (struct drm_i915_gem_busy) { .handle = p.target };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy == 0x10001,
         "busy=1: busy, written (0x%x)", b.busy);
   CHECK(xioctl(DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy == 0,
         "busy=1: idle on the second query");

   set_busy(3);
   CHECK(exec(&p, 0) == 0, "execbuf");
   struct drm_i915_gem_wait w = { .bo_handle = p.target, .timeout_ns = 0 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_WAIT, &w) == ETIME, "poll on a busy object: ETIME");
   w = (struct drm_i915_gem_wait) { .bo_handle = p.target, .timeout_ns = -1 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_WAIT, &w) == 0, "wait");
   b = (struct drm_i915_gem_busy) { .handle = p.target };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy == 0, "idle after the wait");
   w = (struct drm_i915_gem_wait) { .bo_handle = 0x7ffe, .timeout_ns = -1 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_WAIT, &w) == ENOENT, "wait on an unknown handle");
   b = (struct drm_i915_gem_busy) { .handle = 0x7ffe };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_BUSY, &b) == ENOENT, "busy on an unknown handle");
   set_busy(0);
   pair_fini(&p);
}

/* --- annotation and capture -------------------------------------------------------- */

/* The newest capture of this process: highest seq on stream 0. */
static bool
newest_capture(char *path, size_t size, uint64_t *seq_out)
{
   DIR *d = opendir(capture_dir);
   if (d == NULL)
      return false;
   char prefix[64];
   snprintf(prefix, sizeof(prefix), "exec-%d-0-", (int)getpid());
   bool found = false;
   uint64_t best = 0;
   struct dirent *de;
   while ((de = readdir(d)) != NULL) {
      if (strncmp(de->d_name, prefix, strlen(prefix)) != 0)
         continue;
      const uint64_t seq = strtoull(de->d_name + strlen(prefix), NULL, 10);
      if (!found || seq > best) {
         best = seq;
         found = true;
      }
   }
   closedir(d);
   if (found) {
      snprintf(path, size, "%s/%s%" PRIu64 ".g4x", capture_dir, prefix, best);
      *seq_out = best;
   }
   return found;
}

static struct g4val_capture *
read_newest(void *ctx, char *path, size_t size)
{
   uint64_t seq;
   if (!newest_capture(path, size, &seq)) {
      CHECK(false, "no capture written to %s", capture_dir);
      return NULL;
   }
   struct g4val_capture **caps = NULL;
   uint32_t count = 0;
   const int ret = g4val_capture_read_file(path, ctx, &caps, &count);
   CHECK(ret == G4VAL_OK && count == 1, "%s: %s, %u captures", path,
         g4val_status_string(ret), ret == G4VAL_OK ? count : 0);
   if (ret != G4VAL_OK || count != 1)
      return NULL;
   CHECK(caps[0]->stream == 0 && caps[0]->seq == seq, "stream/seq in the file");
   return caps[0];
}

static int
run_print(const char *path)
{
   size_t n = 0;
   while (environ[n] != NULL)
      n++;
   char **envp = calloc(n + 1, sizeof(char *));
   size_t k = 0;
   for (size_t i = 0; i < n; i++) {
      if (strncmp(environ[i], "LD_PRELOAD=", 11) != 0)
         envp[k++] = environ[i];
   }
   char *argv[] = { (char *)batchcheck, (char *)"print", (char *)"--objects",
                    (char *)path, NULL };
   pid_t pid;
   int status = -1, ws;
   if (posix_spawn(&pid, batchcheck, NULL, NULL, argv, envp) == 0 &&
       waitpid(pid, &ws, 0) == pid && WIFEXITED(ws))
      status = WEXITSTATUS(ws);
   free(envp);
   return status;
}

static void
test_capture(void)
{
   set_move("none");
   void *ctx = ralloc_context(NULL);
   char path[4096];
   struct pair p;
   pair_init(&p);
   p.bmap[2] = 0x11111111;    /* stays after BBE, not decoded */

   static const struct g4val_site s_pkt = { "genX_cmd_buffer.c", "emit_bbe", 77 };
   static const struct g4val_site s_alloc = { "genX_draw.c", "state_alloc", 123 };
   const struct g4val_ann_bo bos[2] = {
      { .handle = p.batch, .role = G4VAL_ROLE_BATCH, .used = 8 },
      { .handle = p.target, .role = G4VAL_ROLE_STATE, .used = 0 },
   };
   const struct g4val_ann_packet pk[1] = {
      { .handle = p.batch, .offset = 0, .dwords = 1, .site = &s_pkt },
   };
   const struct g4val_ann_alloc al[2] = {
      { .handle = p.target, .offset = 0x40, .size = 32, .align = 32,
        .site = &s_alloc, .hash = 0x0123456789abcdefull },
      { .handle = p.target, .offset = 0x80, .size = 64, .align = 64,
        .site = NULL, .hash = 0 },
   };
   struct g4val_annotation a = {
      .version = G4VAL_ANNOTATION_VERSION,
      .size = sizeof(struct g4val_annotation),
      .cmd_buffer_id = 42, .segment = 1, .segment_count = 3,
      .flags = G4VAL_ANN_LAST_SEGMENT,
      .bo_count = 2, .bos = bos,
      .packet_count = 1, .packets = pk,
      .alloc_count = 2, .allocs = al,
      .label = "test-label",
   };

   /* Annotated execbuf, first placement: everything relocated. */
   annotate(&a);
   CHECK(exec(&p, 0) == 0, "annotated execbuf");
   struct g4val_capture *cap = read_newest(ctx, path, sizeof(path));
   if (cap != NULL && cap->bo_count == 2) {
      const struct g4val_bo *b = &cap->bos[0], *t = &cap->bos[1];
      CHECK(cap->pci_id == 0x2a42, "pci id 0x%x", cap->pci_id);
      CHECK(b->handle == p.batch && t->handle == p.target, "handles");
      CHECK(b->gtt == p.obj[0].offset && t->gtt == p.obj[1].offset,
            "final addresses");
      CHECK(b->offset_in == 0 && (b->flags & G4VAL_BO_BOUND_NOW) &&
            (b->flags & G4VAL_BO_MOVED), "offset_in / flags of a new object");
      CHECK(cap->moved && !cap->relocs_skipped, "moved, relocations processed");
      CHECK(b->reloc_count == 1 && b->relocs[0].applied &&
            b->relocs[0].presumed_in == 0 && b->relocs[0].target_index == 1 &&
            b->relocs[0].delta == 0x40 && b->relocs[0].offset == 16,
            "relocation table");
      const uint32_t *dw = g4val_capture_ptr(cap, 0, 16, 4);
      CHECK(dw != NULL && *dw == (uint32_t)(t->gtt + 0x40),
            "contents are after relocation");
      CHECK(b->role == G4VAL_ROLE_BATCH && b->used == 8 &&
            (b->flags & G4VAL_BO_USED_ANNOTATED), "batch role/used from the annotation");
      CHECK(t->role == G4VAL_ROLE_STATE && t->used == t->size &&
            !(t->flags & G4VAL_BO_USED_ANNOTATED), "state role, used = size");
      CHECK(cap->ann != NULL && cap->ann->cmd_buffer_id == 42 &&
            cap->ann->segment == 1 && cap->ann->segment_count == 3 &&
            cap->ann->packet_count == 1 && cap->ann->alloc_count == 2,
            "annotation copied");
      if (cap->ann != NULL && cap->ann->alloc_count == 2) {
         CHECK(cap->ann->allocs[0].hash == 0x0123456789abcdefull &&
               cap->ann->allocs[1].hash == 0 && cap->ann->allocs[0].bo_index == 1,
               "allocation hashes (K-07 channel)");
         char buf[128];
         g4val_capture_site_string(cap, cap->ann->allocs[0].site, buf, sizeof(buf));
         CHECK(strstr(buf, "genX_draw.c") && strstr(buf, "123") &&
               strstr(buf, "state_alloc"), "allocation site: %s", buf);
      }
      CHECK(cap->label != NULL && strcmp(cap->label, "test-label") == 0, "label");
   }
   if (cap != NULL)
      CHECK(run_print(path) == 0, "g4vk-batchcheck print %s", path);

   /* NO_RELOC, nothing moved: the capture says so, the entry is not applied. */
   CHECK(exec(&p, I915_EXEC_NO_RELOC) == 0, "NO_RELOC execbuf");
   cap = read_newest(ctx, path, sizeof(path));
   if (cap != NULL && cap->bo_count == 2) {
      CHECK(!cap->moved && cap->relocs_skipped && !cap->bos[0].relocs[0].applied,
            "skipped relocations recorded");
      CHECK(cap->ann == NULL, "an annotation was attached to a later execbuf");
      CHECK(!(cap->bos[0].flags & (G4VAL_BO_MOVED | G4VAL_BO_BOUND_NOW)),
            "flags of an unmoved object");
   }

   /* An annotation followed by another ioctl is dropped. */
   annotate(&a);
   int v;
   drm_i915_getparam_t gp = { .param = I915_PARAM_CHIPSET_ID, .value = &v };
   xioctl(DRM_IOCTL_I915_GETPARAM, &gp);
   CHECK(exec(&p, I915_EXEC_NO_RELOC) == 0, "execbuf");
   cap = read_newest(ctx, path, sizeof(path));
   CHECK(cap == NULL || cap->ann == NULL, "annotation survived another ioctl");

   /* An annotation of another version is ignored. */
   a.version = G4VAL_ANNOTATION_VERSION + 1;
   annotate(&a);
   CHECK(exec(&p, I915_EXEC_NO_RELOC) == 0, "execbuf");
   cap = read_newest(ctx, path, sizeof(path));
   CHECK(cap == NULL || cap->ann == NULL, "annotation of an unknown version kept");

   /* A rejected execbuf writes no capture. */
   uint64_t before = 0, after = 0;
   newest_capture(path, sizeof(path), &before);
   struct drm_i915_gem_execbuffer2 eb = exec_args(p.obj, 2, I915_EXEC_HANDLE_LUT);
   eb.batch_len = 4;
   CHECK(xioctl(DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb) == EINVAL, "EINVAL");
   newest_capture(path, sizeof(path), &after);
   CHECK(before == after, "capture written for a rejected execbuf");

   pair_fini(&p);
   ralloc_free(ctx);
}

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <capture dir> <g4vk-batchcheck>\n", argv[0]);
      return 2;
   }
   capture_dir = argv[1];
   batchcheck = argv[2];
   mkdir(capture_dir, 0755);

   fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      fprintf(stderr, "cannot open the shim's render node (LD_PRELOAD=%s): %s\n",
              getenv("LD_PRELOAD") ? getenv("LD_PRELOAD") : "", strerror(errno));
      return 1;
   }
   set_move = (g4val_shim_set_move_fn)dlsym(RTLD_DEFAULT, "g4val_shim_set_move");
   evict_all = (g4val_shim_evict_all_fn)dlsym(RTLD_DEFAULT, "g4val_shim_evict_all");
   set_busy = (g4val_shim_set_busy_fn)dlsym(RTLD_DEFAULT, "g4val_shim_set_busy");
   annotate = (g4val_annotate_fn)dlsym(RTLD_DEFAULT, G4VAL_ANNOTATE_SYMBOL);
   if (!set_move || !evict_all || !set_busy || !annotate) {
      fprintf(stderr, "the shim's exported symbols are missing (not preloaded?)\n");
      return 1;
   }

   /* The context the driver would create (rsvd1 0 is used below). */
   struct drm_i915_gem_context_create cc = { 0 };
   CHECK(xioctl(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &cc) == 0 && cc.ctx_id != 0,
         "context create");

   test_create();
   test_reloc_basic();
   test_moves();
   test_exec_errors();
   test_tiling();
   test_mmap_caching_param();
   test_busy();
   test_capture();

   close(fd);
   if (failures)
      fprintf(stderr, "%d failures\n", failures);
   else
      printf("g4val-test-shim: all checks passed\n");
   return failures ? 1 : 0;
}
