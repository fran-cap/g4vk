/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * libg4vk_val_drm_shim.so: Mesa's no-op i915 drm-shim with a model of the
 * kernel's GEM/execbuffer contract on a GM45 (g4val_shim.h,
 * docs/design/batch-validator.md section 1.3).
 *
 * intel_noop_drm_shim.c is reused by inclusion, without a copy or a patch:
 * its handlers and its (non-const, static) driver_ioctls[] table land in
 * this translation unit, its drm_shim_driver_init() is renamed and called
 * from ours, which then replaces table entries.  If a Mesa pin restructures
 * that file, the fallback is a copy of it here with its licence header.
 *
 * Kernel semantics follow drivers/gpu/drm/i915/gem/i915_gem_execbuffer.c,
 * i915_gem_tiling.c, i915_gem_create.c and i915_getparam.c of Linux 6.8;
 * the deviations are listed in docs/design/batch-validator.md section 10.
 *
 * Locking: g.lock protects the GTT model, the per-BO model state and the
 * statistics.  drm-shim calls driver_bo_free() with an fd's handle_lock
 * held (GEM_CLOSE), so g.lock is never held while a drm-shim function that
 * takes handle_lock runs: handles are looked up first, references are
 * dropped after unlocking.
 */

#define drm_shim_driver_init g4val_noop_driver_init
#include "tools/intel_noop_drm_shim.c"
#undef drm_shim_driver_init

void drm_shim_driver_init(void);

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <spawn.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "util/hash_table.h"
#include "util/list.h"
#include "util/ralloc.h"
#include "util/u_math.h"

#include "../g4val_capture.h"
#include "g4val_shim.h"

extern char **environ;

/* --- constants of the model ---------------------------------------------- */

#define GTT_START      0x00100000ull     /* nothing below 1 MiB, never 0 */
#define GTT_END        0x80000000ull     /* 2 GiB global GTT */
#define GTT_PAGE       4096ull
#define GTT_GUARD      GTT_PAGE          /* unmapped page after each object */

/* Kernel-internal in i915 (i915_gem.h); the uapi has the bits. */
#define GPU_DOMAINS (I915_GEM_DOMAIN_RENDER | I915_GEM_DOMAIN_SAMPLER |     \
                     I915_GEM_DOMAIN_COMMAND | I915_GEM_DOMAIN_INSTRUCTION | \
                     I915_GEM_DOMAIN_VERTEX)

/* i965+ fence pitch limit (I965_FENCE_MAX_PITCH_VAL, in 128-byte units). */
#define I965_FENCE_MAX_PITCH_VAL 0x0400

/* --- state ------------------------------------------------------------------ */

/* Per-object model state.  The drm-shim BO is the first member: drm-shim
 * frees the block through it after driver_bo_free().
 */
struct vbo {
   struct i915_bo base;           /* base.tiling_mode / base.stride used */
   uint64_t gtt;                  /* 0: not bound */
   uint64_t node_size;            /* object pages + guard */
   struct list_head bound_link;   /* g.bound while gtt != 0 */
   uint64_t create_ordinal;
   uint64_t exec_mark;            /* ordinal of the last execbuf naming it */
   uint32_t busy;                 /* GEM_BUSY calls that still report busy */
   bool busy_write;
   uint32_t caching;
};

struct hole {
   struct list_head link;
   uint64_t addr, size;
};

struct stream {
   uint64_t id;
   uint64_t seq;                  /* next execbuf ordinal on the stream */
};

struct stats {
   uint64_t execbufs, rejected, no_reloc, relocs_skipped, moved_execbufs;
   uint64_t moved_objects, binds, relocs, relocs_applied, evictions;
   uint64_t captures, capture_errors, checks_failed, annotations;
   uint64_t busy_reported;
};

static struct {
   mtx_t lock;
   bool inited;
   struct g4val_shim_config cfg;
   struct util_vma_heap heap;
   struct list_head bound;        /* struct vbo, bind order */
   struct list_head quarantine;   /* struct hole, oldest first */
   uint64_t create_count;
   uint64_t exec_count;
   uint64_t rng;
   uint8_t *mem;                  /* the drm-shim memfd, mapped whole */
   size_t mem_size;
   struct hash_table *streams;    /* struct shim_fd * -> struct stream * */
   uint64_t stream_count;
   uint32_t context_count;
   struct stats st;
} g;

static inline struct vbo *
vbo(struct shim_bo *bo)
{
   return (struct vbo *)bo;
}

static int
fail(int err)
{
   errno = err;
   return -1;
}

static uint64_t
rng_next(void)
{
   /* xorshift64* */
   uint64_t x = g.rng;
   x ^= x >> 12;
   x ^= x << 25;
   x ^= x >> 27;
   g.rng = x;
   return x * 0x2545F4914F6CDD1Dull;
}

static uint8_t *
bo_mem(struct shim_bo *bo)
{
   return g.mem != NULL ? g.mem + bo->mem_addr : NULL;
}

/* --- configuration -------------------------------------------------------- */

static bool
parse_u64(const char *s, uint64_t *out)
{
   char *end;
   errno = 0;
   const unsigned long long v = strtoull(s, &end, 0);
   if (errno != 0 || end == s || *end != '\0')
      return false;
   *out = v;
   return true;
}

int
g4val_shim_parse_move(const char *spec, struct g4val_shim_config *cfg)
{
   uint64_t v;
   if (strcmp(spec, "none") == 0) {
      cfg->move = G4VAL_MOVE_NONE;
      cfg->move_arg = 0;
   } else if (strcmp(spec, "all") == 0) {
      cfg->move = G4VAL_MOVE_ALL;
      cfg->move_arg = 0;
   } else if (strncmp(spec, "evict:", 6) == 0 && parse_u64(spec + 6, &v) &&
              v >= 1 && v <= UINT32_MAX) {
      cfg->move = G4VAL_MOVE_EVICT;
      cfg->move_arg = (uint32_t)v;
   } else if (strncmp(spec, "random:", 7) == 0 && parse_u64(spec + 7, &v) &&
              v <= 100) {
      cfg->move = G4VAL_MOVE_RANDOM;
      cfg->move_arg = (uint32_t)v;
   } else {
      return G4VAL_ERR_INVALID;
   }
   return G4VAL_OK;
}

static void
config_defaults(struct g4val_shim_config *cfg)
{
   memset(cfg, 0, sizeof(*cfg));
   cfg->move = G4VAL_MOVE_EVICT;
   cfg->move_arg = 7;
   cfg->seed = 1;
   cfg->capture_maxbo = 1024 * 1024;
}

static int
parse_only(const char *s, struct g4val_shim_config *cfg)
{
   char buf[96];
   if (strlen(s) >= sizeof(buf))
      return G4VAL_ERR_INVALID;
   strcpy(buf, s);
   char *colon = strchr(buf, ':');
   if (colon == NULL)
      return G4VAL_ERR_INVALID;
   *colon = '\0';
   char *dash = strchr(colon + 1, '-');
   if (dash != NULL)
      *dash = '\0';
   uint64_t stream, first, last;
   if (!parse_u64(buf, &stream) || !parse_u64(colon + 1, &first))
      return G4VAL_ERR_INVALID;
   last = first;
   if (dash != NULL && !parse_u64(dash + 1, &last))
      return G4VAL_ERR_INVALID;
   if (last < first)
      return G4VAL_ERR_INVALID;
   cfg->only = true;
   cfg->only_stream = stream;
   cfg->only_seq_first = first;
   cfg->only_seq_last = last;
   return G4VAL_OK;
}

int
g4val_shim_config_from_env(struct g4val_shim_config *cfg)
{
   int ret = G4VAL_OK;
   uint64_t v;
   const char *s;

   config_defaults(cfg);

#define BAD(name, value)                                                     \
   do {                                                                      \
      fprintf(stderr, "g4val-shim: ignoring malformed %s=%s\n", name, value); \
      ret = G4VAL_ERR_INVALID;                                               \
   } while (0)

   if ((s = getenv("G4VAL_MOVE")) != NULL && *s) {
      struct g4val_shim_config tmp = *cfg;
      if (g4val_shim_parse_move(s, &tmp) == G4VAL_OK) {
         cfg->move = tmp.move;
         cfg->move_arg = tmp.move_arg;
      } else {
         BAD("G4VAL_MOVE", s);
      }
   }
   if ((s = getenv("G4VAL_SEED")) != NULL && *s) {
      if (parse_u64(s, &v))
         cfg->seed = v;
      else
         BAD("G4VAL_SEED", s);
   }
   if ((s = getenv("G4VAL_BUSY")) != NULL && *s) {
      if (parse_u64(s, &v) && v <= UINT32_MAX)
         cfg->busy = (uint32_t)v;
      else
         BAD("G4VAL_BUSY", s);
   }
   if ((s = getenv("G4VAL_CAPTURE")) != NULL && *s)
      cfg->capture_dir = s;
   if ((s = getenv("G4VAL_CAPTURE_ALL")) != NULL && *s)
      cfg->capture_all = strcmp(s, "0") != 0;
   if ((s = getenv("G4VAL_CAPTURE_LOG")) != NULL && *s)
      cfg->capture_log = strcmp(s, "0") != 0;
   if ((s = getenv("G4VAL_CAPTURE_MAXBO")) != NULL && *s) {
      if (parse_u64(s, &v) && v <= UINT64_MAX / 1024)
         cfg->capture_maxbo = v * 1024;
      else
         BAD("G4VAL_CAPTURE_MAXBO", s);
   }
   if ((s = getenv("G4VAL_CAPTURE_MAX")) != NULL && *s) {
      if (parse_u64(s, &v))
         cfg->capture_max = v;
      else
         BAD("G4VAL_CAPTURE_MAX", s);
   }
   if ((s = getenv("G4VAL_ONLY")) != NULL && *s) {
      if (parse_only(s, cfg) != G4VAL_OK)
         BAD("G4VAL_ONLY", s);
   }
   if ((s = getenv("G4VAL_CHECK")) != NULL && *s)
      cfg->check_path = s;
   if ((s = getenv("G4VAL_ABORT")) != NULL && *s)
      cfg->abort_on_finding = strcmp(s, "0") != 0;
   if ((s = getenv("G4VAL_VERBOSE")) != NULL && *s) {
      if (parse_u64(s, &v) && v <= 9)
         cfg->verbose = (uint32_t)v;
      else
         BAD("G4VAL_VERBOSE", s);
   }
#undef BAD
   return ret;
}

/* --- GTT model ---------------------------------------------------------------- */

/* Under g.lock. */
static void
gtt_unbind(struct vbo *b)
{
   if (b->gtt == 0)
      return;
   struct hole *h = malloc(sizeof(*h));
   if (h != NULL) {
      h->addr = b->gtt;
      h->size = b->node_size;
      list_addtail(&h->link, &g.quarantine);
   } else {
      util_vma_heap_free(&g.heap, b->gtt, b->node_size);
   }
   list_del(&b->bound_link);
   b->gtt = 0;
   b->node_size = 0;
   g.st.evictions++;
}

/* Under g.lock: gives every quarantined range back to the heap. */
static bool
gtt_drain_quarantine(void)
{
   bool any = false;
   list_for_each_entry_safe(struct hole, h, &g.quarantine, link) {
      util_vma_heap_free(&g.heap, h->addr, h->size);
      list_del(&h->link);
      free(h);
      any = true;
   }
   return any;
}

/* Under g.lock: binds @b (not bound) for execbuf @ordinal.  Free space is
 * used first; quarantined ranges (freed by an unbind) only when it runs
 * out; objects not named by the current execbuf are evicted last, as the
 * kernel's eviction does for a full GTT.  Returns 0 or an errno.
 */
static int
gtt_bind(struct vbo *b, uint64_t alignment, uint64_t ordinal)
{
   const uint64_t size =
      align64(MAX2(b->base.base.size, 1), GTT_PAGE) + GTT_GUARD;
   alignment = MAX2(alignment, GTT_PAGE);

   uint64_t addr = util_vma_heap_alloc(&g.heap, size, alignment);
   if (addr == 0 && gtt_drain_quarantine())
      addr = util_vma_heap_alloc(&g.heap, size, alignment);
   if (addr == 0) {
      list_for_each_entry_safe(struct vbo, o, &g.bound, bound_link) {
         if (o->exec_mark != ordinal)
            gtt_unbind(o);
      }
      gtt_drain_quarantine();
      addr = util_vma_heap_alloc(&g.heap, size, alignment);
   }
   if (addr == 0)
      return ENOSPC;

   b->gtt = addr;
   b->node_size = size;
   list_addtail(&b->bound_link, &g.bound);
   g.st.binds++;
   return 0;
}

/* Under g.lock: movement after execbuf @ordinal. */
static void
gtt_move_after_exec(uint64_t ordinal)
{
   switch (g.cfg.move) {
   case G4VAL_MOVE_NONE:
      break;
   case G4VAL_MOVE_EVICT:
      if (g.cfg.move_arg > 0 && ordinal % g.cfg.move_arg == 0) {
         list_for_each_entry_safe(struct vbo, o, &g.bound, bound_link) {
            if (o->exec_mark != ordinal)
               gtt_unbind(o);
         }
      }
      break;
   case G4VAL_MOVE_ALL:
      list_for_each_entry_safe(struct vbo, o, &g.bound, bound_link)
         gtt_unbind(o);
      break;
   case G4VAL_MOVE_RANDOM:
      list_for_each_entry_safe(struct vbo, o, &g.bound, bound_link) {
         if (rng_next() % 100 < g.cfg.move_arg)
            gtt_unbind(o);
      }
      break;
   }
}

static void
g4val_bo_free(struct shim_bo *bo)
{
   mtx_lock(&g.lock);
   gtt_unbind(vbo(bo));
   mtx_unlock(&g.lock);
}

/* --- annotation receiver ---------------------------------------------------- */

/* Deep copy of one struct g4val_annotation, owned by a ralloc context. */
struct pending_ann {
   void *ctx;
   struct g4val_annotation a;
};

static __thread struct pending_ann *pending;

static void
pending_drop(void)
{
   if (pending != NULL) {
      ralloc_free(pending->ctx);
      pending = NULL;
   }
}

static const struct g4val_site *
copy_site(void *ctx, const struct g4val_site *s)
{
   if (s == NULL)
      return NULL;
   struct g4val_site *c = ralloc(ctx, struct g4val_site);
   if (c == NULL)
      return NULL;
   c->file = s->file ? ralloc_strdup(ctx, s->file) : NULL;
   c->func = s->func ? ralloc_strdup(ctx, s->func) : NULL;
   c->line = s->line;
   return c;
}

static void *
copy_array(void *ctx, const void *src, size_t elem, uint32_t n, bool *ok)
{
   if (n == 0 || src == NULL)
      return NULL;
   void *dst = ralloc_size(ctx, elem * n);
   if (dst == NULL) {
      *ok = false;
      return NULL;
   }
   memcpy(dst, src, elem * n);
   return dst;
}

PUBLIC void
g4val_annotate(const struct g4val_annotation *a)
{
   static bool warned;

   pending_drop();
   if (a == NULL)
      return;
   if (a->version != G4VAL_ANNOTATION_VERSION ||
       a->size != sizeof(struct g4val_annotation)) {
      if (!warned) {
         fprintf(stderr, "g4val-shim: ignoring annotations of version %u "
                 "(size %u); this shim knows version %u (size %zu)\n",
                 a->version, a->size, G4VAL_ANNOTATION_VERSION,
                 sizeof(struct g4val_annotation));
         warned = true;
      }
      return;
   }
   if (g.cfg.capture_dir == NULL)
      return;   /* nothing would keep it */

   void *ctx = ralloc_context(NULL);
   struct pending_ann *p = ctx ? rzalloc(ctx, struct pending_ann) : NULL;
   if (p == NULL) {
      ralloc_free(ctx);
      return;
   }
   bool ok = true;
   p->ctx = ctx;
   p->a = *a;
   p->a.bos = copy_array(ctx, a->bos, sizeof(*a->bos), a->bo_count, &ok);
   struct g4val_ann_packet *pk =
      copy_array(ctx, a->packets, sizeof(*a->packets), a->packet_count, &ok);
   for (uint32_t i = 0; pk != NULL && i < a->packet_count; i++)
      pk[i].site = copy_site(ctx, a->packets[i].site);
   p->a.packets = pk;
   struct g4val_ann_alloc *al =
      copy_array(ctx, a->allocs, sizeof(*a->allocs), a->alloc_count, &ok);
   for (uint32_t i = 0; al != NULL && i < a->alloc_count; i++)
      al[i].site = copy_site(ctx, a->allocs[i].site);
   p->a.allocs = al;
   p->a.hostops = copy_array(ctx, a->hostops, sizeof(*a->hostops),
                             a->hostop_count, &ok);
   p->a.kernels = copy_array(ctx, a->kernels, sizeof(*a->kernels),
                             a->kernel_count, &ok);
   struct g4val_ann_draw *dr =
      copy_array(ctx, a->draws, sizeof(*a->draws), a->draw_count, &ok);
   for (uint32_t i = 0; dr != NULL && i < a->draw_count; i++) {
      dr[i].pairs = copy_array(ctx, a->draws[i].pairs, sizeof(*dr[i].pairs),
                               a->draws[i].pair_count, &ok);
   }
   p->a.draws = dr;
   p->a.label = a->label ? ralloc_strdup(ctx, a->label) : NULL;
   if (!ok) {
      ralloc_free(ctx);
      return;
   }
   pending = p;
}

/* --- small ioctls ------------------------------------------------------------- */

static ioctl_fn_t orig_ioctls[ARRAY_SIZE(driver_ioctls)];

/* Every driver ioctl other than EXECBUFFER2 drops a pending annotation
 * (g4val_annotation.h: it belongs to the thread's next ioctl only).
 */
static int
g4val_ioctl_other(int fd, unsigned long request, void *arg)
{
   pending_drop();
   const int nr = _IOC_NR(request) - DRM_COMMAND_BASE;
   if (nr < 0 || nr >= (int)ARRAY_SIZE(orig_ioctls) || orig_ioctls[nr] == NULL)
      return fail(EINVAL);
   return orig_ioctls[nr](fd, request, arg);
}

/* Looks up @handle; NULL and errno ENOENT if it is not open on @fd. */
static struct shim_bo *
lookup(int fd, uint32_t handle)
{
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   struct shim_bo *bo = shim_fd ? drm_shim_bo_lookup(shim_fd, handle) : NULL;
   if (bo == NULL)
      errno = ENOENT;
   return bo;
}

static int
create_bo(int fd, uint64_t req_size, uint32_t *handle, uint64_t *size_out)
{
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   if (shim_fd == NULL)
      return fail(EBADF);
   /* i915_gem_create.c: size 0 is EINVAL, the size is rounded up to the
    * page size and written back.  The drm-shim BO size is 32-bit; nothing
    * bigger than the 2 GiB GTT could ever be bound anyway.
    */
   if (req_size == 0)
      return fail(EINVAL);
   const uint64_t size = align64(req_size, GTT_PAGE);
   if (size > GTT_END - GTT_START)
      return fail(E2BIG);

   struct vbo *b = calloc(1, sizeof(*b));
   if (b == NULL)
      return fail(ENOMEM);
   if (drm_shim_bo_init(&b->base.base, size) != 0) {
      free(b);
      return fail(ENOMEM);
   }
   list_inithead(&b->bound_link);

   /* The kernel hands out cleared pages; the drm-shim heap reuses memory.
    * Punching the range out of the memfd frees and zeroes it.
    */
   if (fallocate(shim_device.mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                 (off_t)b->base.base.mem_addr, (off_t)size) != 0 &&
       g.mem != NULL)
      memset(bo_mem(&b->base.base), 0, size);

   mtx_lock(&g.lock);
   b->create_ordinal = ++g.create_count;
   b->caching = I915_CACHING_NONE;   /* no LLC on GM45 */
   mtx_unlock(&g.lock);

   *handle = drm_shim_bo_get_handle(shim_fd, &b->base.base);
   *size_out = size;
   drm_shim_bo_put(&b->base.base);
   return 0;
}

static int
g4val_gem_create(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_create *c = arg;
   uint64_t size;
   if (create_bo(fd, c->size, &c->handle, &size) != 0)
      return -1;
   c->size = size;
   return 0;
}

static int
g4val_gem_create_ext(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_create_ext *c = arg;
   if (c->flags & ~I915_GEM_CREATE_EXT_FLAG_NEEDS_CPU_ACCESS)
      return fail(EINVAL);
   if (c->extensions != 0) {
      fprintf(stderr, "g4val-shim: GEM_CREATE_EXT extensions are not "
              "modelled\n");
      return fail(EINVAL);
   }
   uint64_t size;
   if (create_bo(fd, c->size, &c->handle, &size) != 0)
      return -1;
   c->size = size;
   return 0;
}

/* Contents are not shared with the user pages (as in the no-op shim). */
static int
g4val_gem_userptr(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_userptr *u = arg;
   if (u->user_size == 0 || (u->user_ptr | u->user_size) & (GTT_PAGE - 1))
      return fail(EINVAL);
   uint64_t size;
   return create_bo(fd, u->user_size, &u->handle, &size);
}

static int
g4val_gem_mmap_offset(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_mmap_offset *m = arg;
   struct shim_bo *bo = lookup(fd, m->handle);
   if (bo == NULL)
      return -1;
   drm_shim_bo_put(bo);
   if (m->extensions != 0)
      return fail(EINVAL);
   switch (m->flags) {
   case I915_MMAP_OFFSET_GTT:
   case I915_MMAP_OFFSET_WC:   /* needs PAT; the X200s has it */
   case I915_MMAP_OFFSET_WB:
   case I915_MMAP_OFFSET_UC:
      break;
   case I915_MMAP_OFFSET_FIXED:
      return fail(ENODEV);     /* integrated: no FIXED */
   default:
      return fail(EINVAL);
   }
   return i915_ioctl_gem_mmap_offset(fd, request, arg);
}

static int
g4val_gem_mmap(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_mmap *m = arg;
   struct shim_bo *bo = lookup(fd, m->handle);
   if (bo == NULL)
      return -1;
   const uint64_t size = bo->size;
   drm_shim_bo_put(bo);
   if (m->flags & ~(uint64_t)I915_MMAP_WC)
      return fail(EINVAL);
   if (m->offset > size || m->size > size - m->offset)
      return fail(EINVAL);
   return i915_ioctl_gem_mmap(fd, request, arg);
}

/* i915_gem_tiling.c i915_tiling_ok() for GRAPHICS_VER 4 with 128-byte Y
 * tiles (G4X), then the write-back of mode and stride.  Swizzling is
 * reported as NONE (the no-op shim's value; the real bit-6 swizzle of a
 * GM45 depends on its memory configuration and is not modelled).
 */
static int
g4val_set_tiling(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_set_tiling *t = arg;
   struct shim_bo *bo = lookup(fd, t->handle);
   if (bo == NULL)
      return -1;

   bool ok = true;
   if (t->tiling_mode != I915_TILING_NONE) {
      const uint32_t tile_width = t->tiling_mode == I915_TILING_Y ? 128 : 512;
      ok = t->tiling_mode <= I915_TILING_Y &&
           t->stride / 128 <= I965_FENCE_MAX_PITCH_VAL &&
           t->stride != 0 && t->stride % tile_width == 0;
   }
   if (!ok) {
      drm_shim_bo_put(bo);
      return fail(EINVAL);
   }
   struct i915_bo *ib = (struct i915_bo *)bo;
   mtx_lock(&g.lock);
   ib->tiling_mode = t->tiling_mode;
   ib->stride = t->tiling_mode == I915_TILING_NONE ? 0 : t->stride;
   t->stride = ib->stride;
   t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
   mtx_unlock(&g.lock);
   drm_shim_bo_put(bo);
   return 0;
}

static int
g4val_get_tiling(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_get_tiling *t = arg;
   struct shim_bo *bo = lookup(fd, t->handle);
   if (bo == NULL)
      return -1;
   mtx_lock(&g.lock);
   t->tiling_mode = ((struct i915_bo *)bo)->tiling_mode;
   mtx_unlock(&g.lock);
   t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
   t->phys_swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
   drm_shim_bo_put(bo);
   return 0;
}

/* Busy model (G4VAL_BUSY): busy reads as the render engine reading, and
 * writing for objects the execbuf wrote (i915_gem_busy_ioctl encoding:
 * readers in the high word as 1 << (16 + class), writer as class + 1).
 */
static int
g4val_gem_busy(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_busy *b = arg;
   struct shim_bo *bo = lookup(fd, b->handle);
   if (bo == NULL)
      return -1;
   mtx_lock(&g.lock);
   struct vbo *v = vbo(bo);
   b->busy = 0;
   if (v->busy > 0) {
      v->busy--;
      b->busy = (1u << (16 + I915_ENGINE_CLASS_RENDER)) |
                (v->busy_write ? I915_ENGINE_CLASS_RENDER + 1 : 0);
      g.st.busy_reported++;
   }
   mtx_unlock(&g.lock);
   drm_shim_bo_put(bo);
   return 0;
}

static int
g4val_gem_wait(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_wait *w = arg;
   if (w->flags != 0)
      return fail(EINVAL);
   struct shim_bo *bo = lookup(fd, w->bo_handle);
   if (bo == NULL)
      return -1;
   int ret = 0;
   mtx_lock(&g.lock);
   struct vbo *v = vbo(bo);
   if (v->busy > 0) {
      if (w->timeout_ns == 0) {
         v->busy--;          /* a poll, like GEM_BUSY */
         ret = ETIME;
      } else {
         v->busy = 0;        /* the GPU finished within the wait */
      }
   }
   mtx_unlock(&g.lock);
   drm_shim_bo_put(bo);
   return ret ? fail(ret) : 0;
}

static int
g4val_set_caching(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_caching *c = arg;
   if (c->caching > I915_CACHING_DISPLAY)
      return fail(EINVAL);
   struct shim_bo *bo = lookup(fd, c->handle);
   if (bo == NULL)
      return -1;
   mtx_lock(&g.lock);
   vbo(bo)->caching = c->caching;
   mtx_unlock(&g.lock);
   drm_shim_bo_put(bo);
   return 0;
}

static int
g4val_get_caching(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_caching *c = arg;
   struct shim_bo *bo = lookup(fd, c->handle);
   if (bo == NULL)
      return -1;
   mtx_lock(&g.lock);
   c->caching = vbo(bo)->caching;
   mtx_unlock(&g.lock);
   drm_shim_bo_put(bo);
   return 0;
}

static int
g4val_set_domain(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_set_domain *d = arg;
   /* i915_gem_set_domain_ioctl: only CPU/GTT/WC domains, write implies
    * the same read domain.
    */
   if ((d->write_domain | d->read_domains) & GPU_DOMAINS)
      return fail(EINVAL);
   if (d->write_domain && d->write_domain != d->read_domains)
      return fail(EINVAL);
   struct shim_bo *bo = lookup(fd, d->handle);
   if (bo == NULL)
      return -1;
   drm_shim_bo_put(bo);
   return 0;
}

static int
g4val_madvise(int fd, unsigned long request, void *arg)
{
   pending_drop();
   struct drm_i915_gem_madvise *m = arg;
   if (m->madv != I915_MADV_WILLNEED && m->madv != I915_MADV_DONTNEED)
      return fail(EINVAL);
   struct shim_bo *bo = lookup(fd, m->handle);
   if (bo == NULL)
      return -1;
   drm_shim_bo_put(bo);
   m->retained = 1;
   return 0;
}

static int
g4val_context_create(int fd, unsigned long request, void *arg)
{
   pending_drop();
   const int ret = i915_ioctl_gem_context_create(fd, request, arg);
   mtx_lock(&g.lock);
   g.context_count++;
   mtx_unlock(&g.lock);
   return ret;
}

/* GETPARAM: the values i915_getparam.c gives on a GM45 where the no-op
 * shim's table differs or lacks them; everything else as the no-op shim.
 */
static int
g4val_get_param(int fd, unsigned long request, void *arg)
{
   pending_drop();
   drm_i915_getparam_t *gp = arg;
   switch (gp->param) {
   case I915_PARAM_HAS_BLT:              /* no copy engine before Gen6 */
   case I915_PARAM_HAS_CONTEXT_ISOLATION:
   case I915_PARAM_HAS_SCHEDULER:        /* ring submission */
      *gp->value = 0;
      return 0;
   case I915_PARAM_HAS_EXEC_HANDLE_LUT:
   case I915_PARAM_HAS_PINNED_BATCHES:
   case I915_PARAM_HAS_RELAXED_DELTA:
      *gp->value = 1;
      return 0;
   case I915_PARAM_NUM_FENCES_AVAIL:     /* i965+: 16 fence registers */
      *gp->value = 16;
      return 0;
   default:
      return i915_ioctl_get_param(fd, request, arg);
   }
}

/* --- EXECBUFFER2 ------------------------------------------------------------- */

struct exec_obj {
   struct shim_bo *bo;
   struct drm_i915_gem_exec_object2 *e;
   uint64_t offset_in;
   bool bound_now;
   bool written;
};

static void
reject_msg(const char *what, int err)
{
   g.st.rejected++;
   fprintf(stderr, "g4val-shim: execbuf rejected (%s): %s\n",
           strerror(err), what);
}

/* i915_gem_check_execbuffer() and the flag handling of
 * i915_gem_do_execbuffer(); 0 or an errno (message in *why).
 */
static int
check_exec_args(const struct drm_i915_gem_execbuffer2 *eb, const char **why)
{
   const uint64_t f = eb->flags;
   if (eb->buffer_count < 1 || eb->buffer_count > INT_MAX) {
      *why = "buffer_count";
      return EINVAL;
   }
   if (f & __I915_EXEC_UNKNOWN_FLAGS) {
      *why = "unknown flags";
      return EINVAL;
   }
   if (!(f & (I915_EXEC_FENCE_ARRAY | I915_EXEC_USE_EXTENSIONS)) &&
       (eb->num_cliprects || eb->cliprects_ptr)) {
      *why = "cliprects without FENCE_ARRAY";
      return EINVAL;
   }
   if (eb->DR1 || (eb->DR4 && eb->DR4 != 0xffffffff)) {
      *why = "DR1/DR4";
      return EINVAL;
   }
   if ((eb->batch_start_offset | eb->batch_len) & 7) {
      *why = "batch_start_offset or batch_len not a multiple of 8";
      return EINVAL;
   }
   if (f & I915_EXEC_SECURE) {
      *why = "SECURE (needs DRM master and CAP_SYS_ADMIN)";
      return EPERM;
   }
   const uint64_t ring = f & I915_EXEC_RING_MASK;
   if (ring != I915_EXEC_DEFAULT && ring != I915_EXEC_RENDER) {
      *why = ring == I915_EXEC_BSD ? "BSD ring (not modelled)"
                                   : "no such ring on Gen4";
      return EINVAL;
   }
   if (f & I915_EXEC_BSD_MASK) {
      *why = "BSD ring selector without the BSD ring";
      return EINVAL;
   }
   if (f & I915_EXEC_CONSTANTS_MASK) {
      *why = "constants addressing mode";
      return EINVAL;
   }
   if (f & I915_EXEC_GEN7_SOL_RESET) {
      *why = "GEN7_SOL_RESET on Gen4";
      return EINVAL;
   }
   if (f & (I915_EXEC_RESOURCE_STREAMER | I915_EXEC_FENCE_IN |
            I915_EXEC_FENCE_OUT | I915_EXEC_FENCE_SUBMIT |
            I915_EXEC_USE_EXTENSIONS)) {
      *why = "RESOURCE_STREAMER/FENCE_IN/OUT/SUBMIT/USE_EXTENSIONS "
             "(not modelled)";
      return EINVAL;
   }
   if (f & I915_EXEC_FENCE_ARRAY) {
      const struct drm_i915_gem_exec_fence *fences =
         (const void *)(uintptr_t)eb->cliprects_ptr;
      if (eb->num_cliprects > 0 && fences == NULL) {
         *why = "fence array pointer";
         return EFAULT;
      }
      for (uint32_t i = 0; i < eb->num_cliprects; i++) {
         if (fences[i].flags & __I915_EXEC_FENCE_UNKNOWN_FLAGS) {
            *why = "fence flags";
            return EINVAL;
         }
      }
   }
   /* The context id (rsvd1, lower 32 bits): 0 or one handed out. */
   const uint32_t ctx = (uint32_t)eb->rsvd1;
   if (ctx != 0 && (ctx != 1 || g.context_count == 0)) {
      *why = "unknown context";
      return ENOENT;
   }
   return 0;
}

static struct stream *
stream_get(struct shim_fd *shim_fd)
{
   struct hash_entry *e = _mesa_hash_table_search(g.streams, shim_fd);
   if (e != NULL)
      return e->data;
   struct stream *s = calloc(1, sizeof(*s));
   if (s == NULL)
      return NULL;
   s->id = g.stream_count++;
   _mesa_hash_table_insert(g.streams, shim_fd, s);
   return s;
}

static bool
capture_selected(uint64_t stream, uint64_t seq)
{
   if (g.cfg.capture_dir == NULL)
      return false;
   if (g.cfg.capture_max && g.st.captures >= g.cfg.capture_max)
      return false;
   if (g.cfg.only && (stream != g.cfg.only_stream ||
                      seq < g.cfg.only_seq_first || seq > g.cfg.only_seq_last))
      return false;
   return true;
}

/* Runs the checker on @path; returns its exit status (or -1). */
static int
run_check(const char *path)
{
   /* The checker must not load this shim again. */
   size_t n = 0;
   while (environ[n] != NULL)
      n++;
   char **envp = calloc(n + 1, sizeof(char *));
   if (envp == NULL)
      return -1;
   size_t k = 0;
   for (size_t i = 0; i < n; i++) {
      if (strncmp(environ[i], "LD_PRELOAD=", 11) != 0)
         envp[k++] = environ[i];
   }
   envp[k] = NULL;

   char *argv[] = { (char *)g.cfg.check_path, (char *)"check",
                    (char *)path, NULL };
   posix_spawn_file_actions_t fa;
   posix_spawn_file_actions_init(&fa);
   posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
   pid_t pid;
   int status = -1;
   if (posix_spawn(&pid, g.cfg.check_path, &fa, NULL, argv, envp) == 0) {
      int ws;
      while (waitpid(pid, &ws, 0) < 0 && errno == EINTR)
         ;
      status = WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
   } else {
      fprintf(stderr, "g4val-shim: cannot run %s\n", g.cfg.check_path);
   }
   posix_spawn_file_actions_destroy(&fa);
   free(envp);
   return status;
}

/* Outside g.lock: writes @cap, runs the checker. */
static void
capture_finish(struct g4val_capture *cap)
{
   char path[4096];
   snprintf(path, sizeof(path), "%s/exec-%d-%" PRIu64 "-%" PRIu64 "%s",
            g.cfg.capture_dir, (int)getpid(), cap->stream, cap->seq,
            G4VAL_CAPTURE_EXT);
   const struct g4val_capture *const one[1] = { cap };
   const int ret = g4val_capture_write_file(path, one, 1, 0);
   ralloc_free(cap);
   mtx_lock(&g.lock);
   if (ret == G4VAL_OK)
      g.st.captures++;
   else
      g.st.capture_errors++;
   mtx_unlock(&g.lock);
   if (ret != G4VAL_OK) {
      static bool warned;
      if (!warned) {
         fprintf(stderr, "g4val-shim: cannot write %s: %s\n", path,
                 g4val_status_string(ret));
         warned = true;
      }
      return;
   }
   if (g.cfg.capture_log) {
      /* stdout, not stderr: the same stdio stream as the test program's
       * own progress lines, so the order between them is kept.
       */
      const char *name = strrchr(path, '/');
      printf("g4val-shim: capture %s\n", name != NULL ? name + 1 : path);
      fflush(stdout);
   }
   if (g.cfg.check_path == NULL)
      return;

   const int status = run_check(path);
   if (status == 0) {
      if (!g.cfg.capture_all)
         unlink(path);
   } else if (status == 1) {
      mtx_lock(&g.lock);
      g.st.checks_failed++;
      mtx_unlock(&g.lock);
      fprintf(stderr, "g4val-shim: findings in %s\n", path);
      if (g.cfg.abort_on_finding)
         abort();
   } else if (status == 3) {
      static bool noted;
      if (!noted) {
         fprintf(stderr, "g4val-shim: the checker is not complete yet "
                 "(exit 3); captures are kept\n");
         noted = true;
      }
   } else {
      fprintf(stderr, "g4val-shim: checker failed on %s (status %d)\n",
              path, status);
   }
}

/* Under g.lock: the capture skeleton before relocation processing (the
 * relocation entries as the driver passed them).
 */
static struct g4val_capture *
capture_begin(const struct drm_i915_gem_execbuffer2 *eb,
              const struct exec_obj *objs, uint32_t count,
              uint64_t stream, uint64_t seq)
{
   struct g4val_capture *cap = g4val_capture_create(NULL);
   if (cap == NULL)
      return NULL;
   cap->pci_id = i915.device_id;
   cap->stream = stream;
   cap->seq = seq;
   cap->exec_flags = eb->flags;
   cap->batch_start = eb->batch_start_offset;
   cap->batch_len = eb->batch_len;
   cap->num_cliprects = eb->num_cliprects;
   cap->cliprects_ptr = eb->cliprects_ptr;
   cap->rsvd1 = eb->rsvd1;
   for (uint32_t i = 0; i < count; i++) {
      const struct drm_i915_gem_exec_object2 *e = objs[i].e;
      if (g4val_capture_add_bo(cap, e->handle, objs[i].bo->size, 0) != i)
         goto fail;
      struct g4val_bo *b = g4val_capture_bo(cap, i);
      b->offset_in = objs[i].offset_in;
      b->exec_flags = e->flags;
      const struct i915_bo *ib = (const struct i915_bo *)objs[i].bo;
      b->tiling = (uint8_t)ib->tiling_mode;
      b->stride = ib->stride;
      b->create_ordinal = vbo(objs[i].bo)->create_ordinal;
   }
   for (uint32_t i = 0; i < count; i++) {
      const struct drm_i915_gem_exec_object2 *e = objs[i].e;
      if (e->relocation_count == 0)
         continue;
      const struct drm_i915_gem_relocation_entry *r =
         (const void *)(uintptr_t)e->relocs_ptr;
      struct g4val_reloc *rel =
         calloc(e->relocation_count, sizeof(struct g4val_reloc));
      if (rel == NULL)
         goto fail;
      for (uint32_t j = 0; j < e->relocation_count; j++) {
         uint32_t t = G4VAL_NONE;
         if (eb->flags & I915_EXEC_HANDLE_LUT) {
            if (r[j].target_handle < count)
               t = r[j].target_handle;
         } else {
            for (uint32_t k = 0; k < count; k++) {
               if (objs[k].e->handle == r[j].target_handle) {
                  t = k;
                  break;
               }
            }
         }
         rel[j] = (struct g4val_reloc) {
            .offset = (uint32_t)r[j].offset,
            .delta = r[j].delta,
            .target_index = t,
            .read_domains = r[j].read_domains,
            .write_domain = r[j].write_domain,
            .presumed_in = r[j].presumed_offset,
         };
      }
      const int ret = g4val_capture_set_relocs(cap, i, rel, e->relocation_count);
      free(rel);
      if (ret != G4VAL_OK)
         goto fail;
   }
   return cap;
fail:
   ralloc_free(cap);
   return NULL;
}

/* Under g.lock, after relocation: final addresses, contents, annotation. */
static void
capture_complete(struct g4val_capture *cap, const struct exec_obj *objs,
                 uint32_t count, bool moved, bool skipped,
                 const struct pending_ann *ann)
{
   cap->moved = moved;
   cap->relocs_skipped = skipped;
   const bool batch_first = cap->exec_flags & I915_EXEC_BATCH_FIRST;
   for (uint32_t i = 0; i < count; i++) {
      struct g4val_bo *b = g4val_capture_bo(cap, i);
      struct vbo *v = vbo(objs[i].bo);
      b->gtt = v->gtt;
      b->flags = (objs[i].bound_now ? G4VAL_BO_BOUND_NOW : 0) |
                 (b->gtt != b->offset_in ? G4VAL_BO_MOVED : 0);
      const bool is_batch = batch_first ? i == 0 : i == count - 1;
      const bool store = is_batch || b->reloc_count > 0 ||
                         g.cfg.capture_maxbo == 0 ||
                         b->size <= g.cfg.capture_maxbo;
      if (store && g.mem != NULL)
         g4val_capture_set_contents(cap, i, bo_mem(objs[i].bo), b->size);
   }
   if (ann != NULL) {
      if (g4val_capture_set_annotation(cap, &ann->a) == G4VAL_OK) {
         /* Roles and written extents of the objects, as claimed. */
         for (uint32_t i = 0; i < ann->a.bo_count; i++) {
            const uint32_t k =
               g4val_capture_find_handle(cap, ann->a.bos[i].handle);
            struct g4val_bo *b = g4val_capture_bo(cap, k);
            if (b == NULL)
               continue;
            b->role = ann->a.bos[i].role;
            if (ann->a.bos[i].used != 0) {
               b->used = ann->a.bos[i].used;
               b->flags |= G4VAL_BO_USED_ANNOTATED;
            }
         }
      }
   }
}

static int
g4val_execbuffer2(int fd, unsigned long request, void *arg)
{
   struct drm_i915_gem_execbuffer2 *eb = arg;
   struct pending_ann *ann = pending;
   pending = NULL;

   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   const char *why = "";
   int err = 0;
   struct exec_obj *objs = NULL;
   uint32_t count = 0, looked_up = 0;
   struct g4val_capture *cap = NULL;
   bool locked = false;

   if (shim_fd == NULL) {
      err = EBADF;
      why = "not a DRM fd";
      goto out;
   }
   mtx_lock(&g.lock);
   err = check_exec_args(eb, &why);
   mtx_unlock(&g.lock);
   if (err)
      goto out;

   count = eb->buffer_count;
   struct drm_i915_gem_exec_object2 *e = (void *)(uintptr_t)eb->buffers_ptr;
   if (e == NULL) {
      err = EFAULT;
      why = "buffers_ptr";
      goto out;
   }
   objs = calloc(count, sizeof(*objs));
   if (objs == NULL) {
      err = ENOMEM;
      why = "host memory";
      goto out;
   }
   /* eb_lookup_vmas: every handle must name an object of this fd. */
   for (uint32_t i = 0; i < count; i++, looked_up++) {
      objs[i].e = &e[i];
      objs[i].offset_in = e[i].offset;
      objs[i].bo = drm_shim_bo_lookup(shim_fd, e[i].handle);
      if (objs[i].bo == NULL) {
         err = ENOENT;
         why = "unknown handle in the object list";
         goto out;
      }
   }

   mtx_lock(&g.lock);
   locked = true;
   const uint64_t ordinal = ++g.exec_count;
   g.st.execbufs++;

   /* eb_validate_vma / eb_add_vma. */
   for (uint32_t i = 0; i < count; i++) {
      struct vbo *v = vbo(objs[i].bo);
      if (v->exec_mark == ordinal) {
         /* The kernel finds the second entry through the same LUT
          * slot; the model refuses the list instead.
          */
         err = EINVAL;
         why = "object listed twice";
         goto out;
      }
      v->exec_mark = ordinal;
      if (e[i].flags & __EXEC_OBJECT_UNKNOWN_FLAGS) {
         err = EINVAL;
         why = "unknown exec object flags";
         goto out;
      }
      if (e[i].flags & EXEC_OBJECT_PINNED) {
         err = EINVAL;
         why = "EXEC_OBJECT_PINNED (softpin is not modelled)";
         goto out;
      }
      if (e[i].alignment && !util_is_power_of_two_or_zero64(e[i].alignment)) {
         err = EINVAL;
         why = "alignment not a power of two";
         goto out;
      }
      if ((e[i].flags & EXEC_OBJECT_PAD_TO_SIZE) && (e[i].pad_to_size & 4095)) {
         err = EINVAL;
         why = "pad_to_size";
         goto out;
      }
   }
   const uint32_t batch = (eb->flags & I915_EXEC_BATCH_FIRST) ? 0 : count - 1;
   if (e[batch].flags & EXEC_OBJECT_WRITE) {
      err = EINVAL;
      why = "self-modifying batch (EXEC_OBJECT_WRITE on the batch)";
      goto out;
   }
   {
      const uint64_t bsize = objs[batch].bo->size;
      const uint64_t start = eb->batch_start_offset;
      const uint64_t len = eb->batch_len ? eb->batch_len : bsize - MIN2(start, bsize);
      if (start > bsize || len > bsize - start || len == 0) {
         err = EINVAL;
         why = "batch outside its object";
         goto out;
      }
   }

   struct stream *st = stream_get(shim_fd);
   if (st == NULL) {
      err = ENOMEM;
      why = "host memory";
      goto out;
   }
   const uint64_t seq = st->seq++;
   if (capture_selected(st->id, seq))
      cap = capture_begin(eb, objs, count, st->id, seq);

   /* Placement (eb_reserve): every object without a node gets one;
    * an object whose passed offset differs from its node "moved".
    */
   bool moved = false;
   for (uint32_t i = 0; i < count; i++) {
      struct vbo *v = vbo(objs[i].bo);
      if (v->gtt == 0) {
         err = gtt_bind(v, e[i].alignment, ordinal);
         if (err) {
            why = "GTT full";
            goto out;
         }
         objs[i].bound_now = true;
      }
      if (objs[i].offset_in != v->gtt) {
         moved = true;
         g.st.moved_objects++;
      }
   }

   /* Relocations (eb_relocate_parse): skipped entirely under NO_RELOC
    * when nothing moved; otherwise every list, each entry rewritten when
    * its presumed_offset differs from the target's placement.
    */
   const bool has_reloc = !(eb->flags & I915_EXEC_NO_RELOC) || moved;
   const bool lut = eb->flags & I915_EXEC_HANDLE_LUT;
   if (has_reloc) {
      for (uint32_t i = 0; i < count && !err; i++) {
         if (e[i].relocation_count == 0)
            continue;
         struct drm_i915_gem_relocation_entry *r =
            (void *)(uintptr_t)e[i].relocs_ptr;
         if (r == NULL) {
            err = EFAULT;
            why = "relocs_ptr";
            break;
         }
         struct g4val_reloc *crel =
            cap ? (struct g4val_reloc *)g4val_capture_bo(cap, i)->relocs : NULL;
         uint8_t *mem = bo_mem(objs[i].bo);
         const uint64_t osize = objs[i].bo->size;
         for (uint32_t j = 0; j < e[i].relocation_count; j++) {
            g.st.relocs++;
            int t = -1;
            if (lut) {
               if (r[j].target_handle < count)
                  t = (int)r[j].target_handle;
            } else {
               for (uint32_t k = 0; k < count; k++) {
                  if (e[k].handle == r[j].target_handle) {
                     t = (int)k;
                     break;
                  }
               }
            }
            if (t < 0) {
               err = ENOENT;
               why = "relocation target not in the object list";
               break;
            }
            if (r[j].write_domain & (r[j].write_domain - 1)) {
               err = EINVAL;
               why = "relocation with several write domains";
               break;
            }
            if ((r[j].write_domain | r[j].read_domains) & ~GPU_DOMAINS) {
               err = EINVAL;
               why = "relocation with non-GPU domains";
               break;
            }
            if (r[j].write_domain)
               objs[t].written = true;
            const uint64_t target = vbo(objs[t].bo)->gtt;
            if (target == r[j].presumed_offset)
               continue;
            if (osize < 4 || r[j].offset > osize - 4) {
               err = EINVAL;
               why = "relocation beyond its object";
               break;
            }
            if (r[j].offset & 3) {
               err = EINVAL;
               why = "relocation not 4-byte aligned";
               break;
            }
            const uint32_t value = (uint32_t)(target + r[j].delta);
            if (mem != NULL)
               memcpy(mem + r[j].offset, &value, 4);
            r[j].presumed_offset = target;
            g.st.relocs_applied++;
            if (crel != NULL)
               crel[j].applied = true;
         }
      }
      if (err)
         goto out;   /* offsets are not written back (__EXEC_HAS_RELOC cleared) */
      /* Offsets back to the user's list, for objects whose offset changed. */
      for (uint32_t i = 0; i < count; i++) {
         struct vbo *v = vbo(objs[i].bo);
         if (e[i].offset != v->gtt)
            e[i].offset = v->gtt;
      }
   } else {
      /* Nothing moved: written objects are still known from the flags. */
      g.st.relocs_skipped++;
   }
   if (eb->flags & I915_EXEC_NO_RELOC)
      g.st.no_reloc++;
   if (moved)
      g.st.moved_execbufs++;

   if (cap != NULL)
      capture_complete(cap, objs, count, moved, !has_reloc, ann);

   /* Busy model. */
   for (uint32_t i = 0; i < count; i++) {
      struct vbo *v = vbo(objs[i].bo);
      v->busy = g.cfg.busy;
      v->busy_write = objs[i].written || (e[i].flags & EXEC_OBJECT_WRITE);
   }
   if (ann != NULL)
      g.st.annotations++;

   if (g.cfg.verbose >= 2) {
      fprintf(stderr, "g4val-shim: execbuf %" PRIu64 " (stream %" PRIu64
              " seq %" PRIu64 "): %u objects, flags 0x%" PRIx64 "%s%s\n",
              ordinal, st->id, seq, count, (uint64_t)eb->flags,
              moved ? ", moved" : "", has_reloc ? "" : ", relocations skipped");
   }

   gtt_move_after_exec(ordinal);

out:
   if (err) {
      if (!locked) {
         mtx_lock(&g.lock);
         locked = true;
      }
      reject_msg(why, err);
   }
   if (locked)
      mtx_unlock(&g.lock);
   for (uint32_t i = 0; i < looked_up; i++)
      drm_shim_bo_put(objs[i].bo);
   free(objs);
   if (ann != NULL)
      ralloc_free(ann->ctx);
   if (err) {
      ralloc_free(cap);
      if (g.cfg.abort_on_finding)
         abort();
      return fail(err);
   }
   if (cap != NULL)
      capture_finish(cap);
   /* The fence array with drm-shim's syncobj model (DRM_SHIM_SYNCOBJ=1,
    * driver/patches/0007): signals the batch's syncobjs.  Its EINVAL for
    * a wait on a syncobj without a fence comes after the checks above.
    */
   return i915_ioctl_gem_execbuffer2(fd, request, arg);
}

/* --- test controls ------------------------------------------------------------- */

PUBLIC int
g4val_shim_set_move(const char *spec)
{
   mtx_lock(&g.lock);
   const int ret = g4val_shim_parse_move(spec, &g.cfg);
   mtx_unlock(&g.lock);
   return ret;
}

PUBLIC void
g4val_shim_evict_all(void)
{
   mtx_lock(&g.lock);
   list_for_each_entry_safe(struct vbo, o, &g.bound, bound_link)
      gtt_unbind(o);
   mtx_unlock(&g.lock);
}

PUBLIC void
g4val_shim_set_busy(uint32_t n)
{
   mtx_lock(&g.lock);
   g.cfg.busy = n;
   mtx_unlock(&g.lock);
}

/* --- init ------------------------------------------------------------------------ */

static void
print_stats(void)
{
   if (!g.inited || g.cfg.verbose == 0)
      return;
   const struct stats *s = &g.st;
   fprintf(stderr, "g4val-shim: %" PRIu64 " execbufs (%" PRIu64 " rejected, %"
           PRIu64 " NO_RELOC, %" PRIu64 " with relocations skipped, %" PRIu64
           " with moved objects), %" PRIu64 " objects moved, %" PRIu64
           " binds, %" PRIu64 " unbinds, %" PRIu64 " relocation entries "
           "processed, %" PRIu64 " rewritten, %" PRIu64 " busy replies, %" PRIu64
           " annotated, %" PRIu64 " captures (%" PRIu64 " errors), %" PRIu64
           " checks with findings\n",
           s->execbufs, s->rejected, s->no_reloc, s->relocs_skipped,
           s->moved_execbufs, s->moved_objects, s->binds, s->evictions,
           s->relocs, s->relocs_applied, s->busy_reported, s->annotations,
           s->captures, s->capture_errors, s->checks_failed);
}

static void
replace(unsigned nr, ioctl_fn_t fn)
{
   assert(nr < ARRAY_SIZE(driver_ioctls));
   orig_ioctls[nr] = fn;
   driver_ioctls[nr] = fn;
}

void
drm_shim_driver_init(void)
{
   g4val_noop_driver_init();
   if (shim_device.driver_ioctls != driver_ioctls)
      return;   /* the no-op shim refused the device */

   mtx_init(&g.lock, mtx_plain);
   g4val_shim_config_from_env(&g.cfg);
   g.rng = g.cfg.seed ? g.cfg.seed : 1;
   util_vma_heap_init(&g.heap, GTT_START, GTT_END - GTT_START);
   g.heap.alloc_high = false;
   list_inithead(&g.bound);
   list_inithead(&g.quarantine);
   g.streams = _mesa_pointer_hash_table_create(NULL);

   struct stat sb;
   if (fstat(shim_device.mem_fd, &sb) == 0 && sb.st_size > 0) {
      void *m = mmap(NULL, (size_t)sb.st_size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, shim_device.mem_fd, 0);
      if (m != MAP_FAILED) {
         g.mem = m;
         g.mem_size = (size_t)sb.st_size;
      }
   }
   if (g.mem == NULL)
      fprintf(stderr, "g4val-shim: cannot map the BO memory: relocations "
              "are not written and nothing is captured\n");

   /* Every driver ioctl first drops a pending annotation. */
   for (unsigned i = 0; i < ARRAY_SIZE(driver_ioctls); i++) {
      orig_ioctls[i] = driver_ioctls[i];
      if (driver_ioctls[i] != NULL)
         driver_ioctls[i] = g4val_ioctl_other;
   }
   driver_ioctls[DRM_I915_GEM_EXECBUFFER2] = g4val_execbuffer2;
   replace(DRM_I915_GEM_CREATE, g4val_gem_create);
   replace(DRM_I915_GEM_CREATE_EXT, g4val_gem_create_ext);
   replace(DRM_I915_GEM_USERPTR, g4val_gem_userptr);
   replace(DRM_I915_GEM_MMAP, g4val_gem_mmap);
   replace(DRM_I915_GEM_MMAP_GTT, g4val_gem_mmap_offset);   /* == MMAP_OFFSET */
   replace(DRM_I915_GEM_SET_TILING, g4val_set_tiling);
   replace(DRM_I915_GEM_GET_TILING, g4val_get_tiling);
   replace(DRM_I915_GEM_BUSY, g4val_gem_busy);
   replace(DRM_I915_GEM_WAIT, g4val_gem_wait);
   replace(DRM_I915_GEM_SET_CACHING, g4val_set_caching);
   replace(DRM_I915_GEM_GET_CACHING, g4val_get_caching);
   replace(DRM_I915_GEM_SET_DOMAIN, g4val_set_domain);
   replace(DRM_I915_GEM_MADVISE, g4val_madvise);
   replace(DRM_I915_GEM_CONTEXT_CREATE, g4val_context_create);
   replace(DRM_I915_GETPARAM, g4val_get_param);
   shim_device.driver_bo_free = g4val_bo_free;

   g.inited = true;
   atexit(print_stats);
}
