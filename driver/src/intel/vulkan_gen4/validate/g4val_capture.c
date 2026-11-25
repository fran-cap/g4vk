/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Capture model and the .g4x file format (g4val_capture.h).
 */

#include "g4val_capture.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_ZSTD
#include <zstd.h>
#endif

#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

const char *
g4val_status_string(int status)
{
   switch (status) {
   case G4VAL_OK:                  return "ok";
   case G4VAL_ERR_IO:              return "I/O error";
   case G4VAL_ERR_FORMAT:          return "malformed input";
   case G4VAL_ERR_NOMEM:           return "out of memory";
   case G4VAL_ERR_NOT_IMPLEMENTED: return "not implemented";
   case G4VAL_ERR_UNSUPPORTED:     return "unsupported";
   case G4VAL_ERR_INVALID:         return "invalid argument";
   default:                        return "unknown error";
   }
}

/* ------------------------------------------------------------------------
 * Construction
 * ------------------------------------------------------------------------ */

struct g4val_capture *
g4val_capture_create(void *mem_ctx)
{
   return rzalloc(mem_ctx, struct g4val_capture);
}

uint32_t
g4val_capture_add_bo(struct g4val_capture *cap, uint32_t handle,
                     uint64_t size, uint64_t gtt)
{
   struct g4val_bo *bos = reralloc(cap, cap->bos, struct g4val_bo,
                                   cap->bo_count + 1);
   if (bos == NULL)
      return G4VAL_NONE;
   cap->bos = bos;
   const uint32_t index = cap->bo_count++;
   struct g4val_bo *bo = &cap->bos[index];
   memset(bo, 0, sizeof(*bo));
   bo->handle = handle;
   bo->size = size;
   bo->gtt = gtt;
   bo->offset_in = gtt;
   bo->used = size;
   bo->role = G4VAL_ROLE_UNKNOWN;
   return index;
}

int
g4val_capture_set_contents(struct g4val_capture *cap, uint32_t bo_index,
                           const void *data, uint64_t size)
{
   struct g4val_bo *bo = g4val_capture_bo(cap, bo_index);
   if (bo == NULL || size != bo->size || size > SIZE_MAX)
      return G4VAL_ERR_INVALID;
   uint8_t *map = ralloc_size(cap, (size_t)size);
   if (map == NULL && size > 0)
      return G4VAL_ERR_NOMEM;
   if (size > 0)
      memcpy(map, data, (size_t)size);
   bo->map = map;
   return G4VAL_OK;
}

uint8_t *
g4val_capture_map_rw(struct g4val_capture *cap, uint32_t bo_index)
{
   struct g4val_bo *bo = g4val_capture_bo(cap, bo_index);
   if (bo == NULL || bo->size > SIZE_MAX)
      return NULL;
   if (bo->map == NULL)
      bo->map = rzalloc_size(cap, (size_t)MAX2(bo->size, 1));
   return (uint8_t *)bo->map;
}

int
g4val_capture_set_relocs(struct g4val_capture *cap, uint32_t bo_index,
                         const struct g4val_reloc *relocs, uint32_t count)
{
   struct g4val_bo *bo = g4val_capture_bo(cap, bo_index);
   if (bo == NULL)
      return G4VAL_ERR_INVALID;
   struct g4val_reloc *copy = NULL;
   if (count > 0) {
      copy = ralloc_array(cap, struct g4val_reloc, count);
      if (copy == NULL)
         return G4VAL_ERR_NOMEM;
      memcpy(copy, relocs, sizeof(*copy) * count);
   }
   bo->relocs = copy;
   bo->reloc_count = count;
   return G4VAL_OK;
}

static bool
str_eq(const char *a, const char *b)
{
   if (a == NULL || b == NULL)
      return a == b;
   return strcmp(a, b) == 0;
}

uint32_t
g4val_capture_intern_site(struct g4val_capture *cap, const char *file,
                          const char *func, uint32_t line)
{
   for (uint32_t i = 0; i < cap->site_count; i++) {
      const struct g4val_site *s = &cap->sites[i];
      if (s->line == line && str_eq(s->file, file) && str_eq(s->func, func))
         return i;
   }
   struct g4val_site *sites = reralloc(cap, (struct g4val_site *)cap->sites,
                                       struct g4val_site, cap->site_count + 1);
   if (sites == NULL)
      return G4VAL_NONE;
   cap->sites = sites;
   struct g4val_site *s = &sites[cap->site_count];
   s->file = ralloc_strdup(cap, file ? file : "");
   s->func = ralloc_strdup(cap, func ? func : "");
   s->line = line;
   return cap->site_count++;
}

static uint32_t
intern_site_ptr(struct g4val_capture *cap, const struct g4val_site *site)
{
   if (site == NULL)
      return G4VAL_NONE;
   return g4val_capture_intern_site(cap, site->file, site->func, site->line);
}

uint32_t
g4val_capture_find_handle(const struct g4val_capture *cap, uint32_t handle)
{
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      if (cap->bos[i].handle == handle)
         return i;
   }
   return G4VAL_NONE;
}

int
g4val_capture_set_annotation(struct g4val_capture *cap,
                             const struct g4val_annotation *a)
{
   if (a == NULL) {
      cap->ann = NULL;
      return G4VAL_OK;
   }
   if (a->version != G4VAL_ANNOTATION_VERSION ||
       a->size != sizeof(struct g4val_annotation))
      return G4VAL_ERR_UNSUPPORTED;

   struct g4val_cap_ann *ann = rzalloc(cap, struct g4val_cap_ann);
   if (ann == NULL)
      return G4VAL_ERR_NOMEM;
   ann->cmd_buffer_id = a->cmd_buffer_id;
   ann->segment = a->segment;
   ann->segment_count = a->segment_count;
   ann->flags = a->flags;

#define ANN_ARRAY(dst_field, count_field, type)                              \
   type *dst_field = NULL;                                                   \
   if (a->count_field > 0) {                                                 \
      dst_field = rzalloc_array(ann, type, a->count_field);                  \
      if (dst_field == NULL)                                                 \
         return G4VAL_ERR_NOMEM;                                             \
   }                                                                         \
   ann->count_field = a->count_field;                                        \
   ann->dst_field = dst_field;

   ANN_ARRAY(bos, bo_count, struct g4val_cap_ann_bo)
   for (uint32_t i = 0; i < a->bo_count; i++) {
      bos[i].handle = a->bos[i].handle;
      bos[i].bo_index = g4val_capture_find_handle(cap, a->bos[i].handle);
      bos[i].role = a->bos[i].role;
      bos[i].used = a->bos[i].used;
   }
   ANN_ARRAY(packets, packet_count, struct g4val_cap_ann_packet)
   for (uint32_t i = 0; i < a->packet_count; i++) {
      packets[i].bo_index = g4val_capture_find_handle(cap, a->packets[i].handle);
      packets[i].offset = a->packets[i].offset;
      packets[i].dwords = a->packets[i].dwords;
      packets[i].site = intern_site_ptr(cap, a->packets[i].site);
   }
   ANN_ARRAY(allocs, alloc_count, struct g4val_cap_ann_alloc)
   for (uint32_t i = 0; i < a->alloc_count; i++) {
      allocs[i].bo_index = g4val_capture_find_handle(cap, a->allocs[i].handle);
      allocs[i].offset = a->allocs[i].offset;
      allocs[i].size = a->allocs[i].size;
      allocs[i].align = a->allocs[i].align;
      allocs[i].site = intern_site_ptr(cap, a->allocs[i].site);
      allocs[i].hash = a->allocs[i].hash;
   }
   ANN_ARRAY(hostops, hostop_count, struct g4val_cap_ann_hostop)
   for (uint32_t i = 0; i < a->hostop_count; i++) {
      hostops[i].bo_index = g4val_capture_find_handle(cap, a->hostops[i].handle);
      hostops[i].offset = a->hostops[i].offset;
      hostops[i].dwords = a->hostops[i].dwords;
      hostops[i].kind = a->hostops[i].kind;
   }
   ANN_ARRAY(kernels, kernel_count, struct g4val_cap_ann_kernel)
   for (uint32_t i = 0; i < a->kernel_count; i++) {
      kernels[i].bo_index = g4val_capture_find_handle(cap, a->kernels[i].handle);
      kernels[i].offset = a->kernels[i].offset;
      kernels[i].size = a->kernels[i].size;
      kernels[i].stage = a->kernels[i].stage;
   }
   ANN_ARRAY(draws, draw_count, struct g4val_cap_ann_draw)
   for (uint32_t i = 0; i < a->draw_count; i++) {
      const struct g4val_ann_draw *d = &a->draws[i];
      draws[i].bo_index = g4val_capture_find_handle(cap, d->handle);
      draws[i].offset = d->offset;
      draws[i].rt_count = d->rt_count;
      draws[i].flags = d->flags;
      draws[i].pair_count = d->pair_count;
      if (d->pair_count > 0) {
         struct g4val_ann_pair *pairs =
            ralloc_array(ann, struct g4val_ann_pair, d->pair_count);
         if (pairs == NULL)
            return G4VAL_ERR_NOMEM;
         memcpy(pairs, d->pairs, sizeof(*pairs) * d->pair_count);
         draws[i].pairs = pairs;
      }
   }
#undef ANN_ARRAY

   cap->ann = ann;
   if (a->label != NULL)
      cap->label = ralloc_strdup(cap, a->label);
   return G4VAL_OK;
}

/* Copies @n elements of @src under @ctx (NULL for n == 0). */
static void *
dup_array(void *ctx, const void *src, size_t elem, size_t n)
{
   if (n == 0 || src == NULL)
      return NULL;
   void *dst = ralloc_size(ctx, elem * n);
   if (dst != NULL)
      memcpy(dst, src, elem * n);
   return dst;
}

static struct g4val_cap_ann *
clone_ann(void *ctx, const struct g4val_cap_ann *src)
{
   struct g4val_cap_ann *ann = ralloc(ctx, struct g4val_cap_ann);
   if (ann == NULL)
      return NULL;
   *ann = *src;
   ann->bos = dup_array(ann, src->bos, sizeof(*src->bos), src->bo_count);
   ann->packets = dup_array(ann, src->packets, sizeof(*src->packets),
                            src->packet_count);
   ann->allocs = dup_array(ann, src->allocs, sizeof(*src->allocs),
                           src->alloc_count);
   ann->hostops = dup_array(ann, src->hostops, sizeof(*src->hostops),
                            src->hostop_count);
   ann->kernels = dup_array(ann, src->kernels, sizeof(*src->kernels),
                            src->kernel_count);
   struct g4val_cap_ann_draw *draws =
      dup_array(ann, src->draws, sizeof(*src->draws), src->draw_count);
   for (uint32_t i = 0; draws != NULL && i < src->draw_count; i++)
      draws[i].pairs = dup_array(ann, src->draws[i].pairs,
                                 sizeof(*src->draws[i].pairs),
                                 src->draws[i].pair_count);
   ann->draws = draws;
   return ann;
}

struct g4val_capture *
g4val_capture_clone(void *mem_ctx, const struct g4val_capture *src)
{
   struct g4val_capture *cap = ralloc(mem_ctx, struct g4val_capture);
   if (cap == NULL)
      return NULL;
   *cap = *src;
   cap->bos = dup_array(cap, src->bos, sizeof(*src->bos), src->bo_count);
   for (uint32_t i = 0; cap->bos != NULL && i < src->bo_count; i++) {
      struct g4val_bo *bo = &cap->bos[i];
      bo->relocs = dup_array(cap, src->bos[i].relocs, sizeof(*bo->relocs),
                             src->bos[i].reloc_count);
      bo->map = dup_array(cap, src->bos[i].map, 1,
                          src->bos[i].map ? (size_t)src->bos[i].size : 0);
   }
   struct g4val_site *sites =
      dup_array(cap, src->sites, sizeof(*src->sites), src->site_count);
   for (uint32_t i = 0; sites != NULL && i < src->site_count; i++) {
      sites[i].file = ralloc_strdup(cap, src->sites[i].file);
      sites[i].func = ralloc_strdup(cap, src->sites[i].func);
   }
   cap->sites = sites;
   cap->ann = src->ann ? clone_ann(cap, src->ann) : NULL;
   cap->label = src->label ? ralloc_strdup(cap, src->label) : NULL;
   return cap;
}

/* ------------------------------------------------------------------------
 * Lookup
 * ------------------------------------------------------------------------ */

uint32_t
g4val_capture_find_addr(const struct g4val_capture *cap, uint64_t addr,
                        uint64_t *offset)
{
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      const struct g4val_bo *bo = &cap->bos[i];
      if (addr >= bo->gtt && addr - bo->gtt < bo->size) {
         if (offset != NULL)
            *offset = addr - bo->gtt;
         return i;
      }
   }
   return G4VAL_NONE;
}

const void *
g4val_capture_ptr(const struct g4val_capture *cap, uint32_t bo_index,
                  uint64_t offset, uint64_t size)
{
   const struct g4val_bo *bo = g4val_capture_bo(cap, bo_index);
   if (bo == NULL || bo->map == NULL || offset > bo->size ||
       size > bo->size - offset)
      return NULL;
   return bo->map + offset;
}

const char *
g4val_capture_site_string(const struct g4val_capture *cap, uint32_t site,
                          char *buf, size_t size)
{
   if (site >= cap->site_count) {
      snprintf(buf, size, "?");
      return buf;
   }
   const struct g4val_site *s = &cap->sites[site];
   snprintf(buf, size, "%s:%u %s", s->file, s->line, s->func);
   return buf;
}

/* ------------------------------------------------------------------------
 * Writing
 * ------------------------------------------------------------------------ */

#define TAG(a, b, c, d) \
   ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define TAG_EXEC TAG('E', 'X', 'E', 'C')
#define TAG_BOBJ TAG('B', 'O', 'B', 'J')
#define TAG_RELO TAG('R', 'E', 'L', 'O')
#define TAG_DATA TAG('D', 'A', 'T', 'A')
#define TAG_SITE TAG('S', 'I', 'T', 'E')
#define TAG_ANN  TAG('A', 'N', 'N', '_')
#define TAG_AHSH TAG('A', 'H', 'S', 'H')
#define TAG_LABL TAG('L', 'A', 'B', 'L')
#define TAG_END  TAG('E', 'N', 'D', '_')

#define CODEC_RAW  0
#define CODEC_ZSTD 1

struct wbuf {
   struct util_dynarray d;
   bool fail;
};

static void
put_bytes(struct wbuf *w, const void *p, size_t n)
{
   if (n == 0)
      return;
   void *dst = util_dynarray_grow_bytes(&w->d, 1, n);
   if (dst == NULL) {
      w->fail = true;
      return;
   }
   memcpy(dst, p, n);
}

static void
put_u8(struct wbuf *w, uint8_t v)
{
   put_bytes(w, &v, 1);
}

static void
put_u32(struct wbuf *w, uint32_t v)
{
   const uint8_t b[4] = { v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, v >> 24 };
   put_bytes(w, b, 4);
}

static void
put_u64(struct wbuf *w, uint64_t v)
{
   put_u32(w, (uint32_t)v);
   put_u32(w, (uint32_t)(v >> 32));
}

static void
put_str(struct wbuf *w, const char *s, size_t n)
{
   put_bytes(w, s, n);
}

/* Writes one chunk (header, payload, padding) and resets @w. */
static int
emit_chunk(FILE *f, uint32_t tag, struct wbuf *w)
{
   if (w->fail)
      return G4VAL_ERR_NOMEM;
   struct wbuf h;
   util_dynarray_init(&h.d, NULL);
   h.fail = false;
   put_u32(&h, tag);
   put_u32(&h, 0);
   put_u64(&h, w->d.size);
   static const uint8_t zero[8];
   const size_t pad = (8 - (w->d.size % 8)) % 8;
   int ret = G4VAL_OK;
   if (h.fail)
      ret = G4VAL_ERR_NOMEM;
   else if (fwrite(h.d.data, 1, h.d.size, f) != h.d.size ||
            (w->d.size > 0 && fwrite(w->d.data, 1, w->d.size, f) != w->d.size) ||
            (pad > 0 && fwrite(zero, 1, pad, f) != pad))
      ret = G4VAL_ERR_IO;
   util_dynarray_fini(&h.d);
   util_dynarray_clear(&w->d);
   return ret;
}

static void
put_data_chunk(struct wbuf *w, uint32_t index, const struct g4val_bo *bo,
               unsigned flags)
{
   const size_t raw = (size_t)bo->size;
#ifdef HAVE_ZSTD
   if (!(flags & G4VAL_WRITE_NO_COMPRESS) && raw > 0) {
      const size_t bound = ZSTD_compressBound(raw);
      void *tmp = malloc(bound);
      if (tmp == NULL) {
         w->fail = true;
         return;
      }
      const size_t n = ZSTD_compress(tmp, bound, bo->map, raw, 3);
      if (!ZSTD_isError(n)) {
         put_u32(w, index);
         put_u32(w, CODEC_ZSTD);
         put_u64(w, raw);
         put_u64(w, n);
         put_bytes(w, tmp, n);
         free(tmp);
         return;
      }
      free(tmp);
   }
#else
   (void)flags;
#endif
   put_u32(w, index);
   put_u32(w, CODEC_RAW);
   put_u64(w, raw);
   put_u64(w, raw);
   put_bytes(w, bo->map, raw);
}

static void
put_ann(struct wbuf *w, const struct g4val_cap_ann *a)
{
   put_u64(w, a->cmd_buffer_id);
   put_u32(w, a->segment);
   put_u32(w, a->segment_count);
   put_u32(w, a->flags);

   put_u32(w, a->bo_count);
   for (uint32_t i = 0; i < a->bo_count; i++) {
      put_u32(w, a->bos[i].handle);
      put_u32(w, a->bos[i].bo_index);
      put_u32(w, a->bos[i].role);
      put_u32(w, 0);
      put_u64(w, a->bos[i].used);
   }
   put_u32(w, a->packet_count);
   for (uint32_t i = 0; i < a->packet_count; i++) {
      put_u32(w, a->packets[i].bo_index);
      put_u32(w, a->packets[i].offset);
      put_u32(w, a->packets[i].dwords);
      put_u32(w, a->packets[i].site);
   }
   put_u32(w, a->alloc_count);
   for (uint32_t i = 0; i < a->alloc_count; i++) {
      put_u32(w, a->allocs[i].bo_index);
      put_u32(w, a->allocs[i].offset);
      put_u32(w, a->allocs[i].size);
      put_u32(w, a->allocs[i].align);
      put_u32(w, a->allocs[i].site);
   }
   put_u32(w, a->hostop_count);
   for (uint32_t i = 0; i < a->hostop_count; i++) {
      put_u32(w, a->hostops[i].bo_index);
      put_u32(w, a->hostops[i].offset);
      put_u32(w, a->hostops[i].dwords);
      put_u32(w, a->hostops[i].kind);
   }
   put_u32(w, a->kernel_count);
   for (uint32_t i = 0; i < a->kernel_count; i++) {
      put_u32(w, a->kernels[i].bo_index);
      put_u32(w, a->kernels[i].offset);
      put_u32(w, a->kernels[i].size);
      put_u32(w, a->kernels[i].stage);
   }
   put_u32(w, a->draw_count);
   for (uint32_t i = 0; i < a->draw_count; i++) {
      const struct g4val_cap_ann_draw *d = &a->draws[i];
      put_u32(w, d->bo_index);
      put_u32(w, d->offset);
      put_u32(w, d->rt_count);
      put_u32(w, d->flags);
      put_u32(w, d->pair_count);
      for (uint32_t j = 0; j < d->pair_count; j++) {
         put_u8(w, d->pairs[j].stage);
         put_u8(w, d->pairs[j].surface);
         put_u8(w, d->pairs[j].sampler);
         put_u8(w, d->pairs[j].flags);
      }
   }
}

int
g4val_capture_write(FILE *f, const struct g4val_capture *cap, unsigned flags)
{
   int ret;
   if (ftell(f) <= 0) {
      char magic[8] = { 0 };
      memcpy(magic, G4VAL_CAPTURE_MAGIC, sizeof(G4VAL_CAPTURE_MAGIC));
      struct wbuf h;
      util_dynarray_init(&h.d, NULL);
      h.fail = false;
      put_bytes(&h, magic, 8);
      put_u32(&h, G4VAL_CAPTURE_VERSION);
      put_u32(&h, 0);
      ret = h.fail ? G4VAL_ERR_NOMEM :
            fwrite(h.d.data, 1, h.d.size, f) == h.d.size ? G4VAL_OK :
                                                           G4VAL_ERR_IO;
      util_dynarray_fini(&h.d);
      if (ret != G4VAL_OK)
         return ret;
   }

   struct wbuf w;
   util_dynarray_init(&w.d, NULL);
   w.fail = false;

   put_u32(&w, cap->pci_id);
   put_u32(&w, cap->batch_start);
   put_u32(&w, cap->batch_len);
   put_u32(&w, cap->num_cliprects);
   put_u64(&w, cap->stream);
   put_u64(&w, cap->seq);
   put_u64(&w, cap->exec_flags);
   put_u64(&w, cap->cliprects_ptr);
   put_u64(&w, cap->rsvd1);
   put_u32(&w, (cap->moved ? 1u : 0u) | (cap->relocs_skipped ? 2u : 0u));
   put_u32(&w, cap->bo_count);
   if ((ret = emit_chunk(f, TAG_EXEC, &w)) != G4VAL_OK)
      goto out;

   put_u32(&w, cap->bo_count);
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      const struct g4val_bo *bo = &cap->bos[i];
      put_u32(&w, bo->handle);
      put_u32(&w, bo->flags);
      put_u64(&w, bo->gtt);
      put_u64(&w, bo->offset_in);
      put_u64(&w, bo->size);
      put_u64(&w, bo->exec_flags);
      put_u64(&w, bo->used);
      put_u64(&w, bo->create_ordinal);
      put_u32(&w, bo->tiling);
      put_u32(&w, bo->stride);
      put_u32(&w, bo->role);
      put_u32(&w, bo->reloc_count);
      put_u32(&w, bo->map != NULL && !(flags & G4VAL_WRITE_NO_CONTENTS));
      put_u32(&w, 0);
   }
   if ((ret = emit_chunk(f, TAG_BOBJ, &w)) != G4VAL_OK)
      goto out;

   for (uint32_t i = 0; i < cap->bo_count; i++) {
      const struct g4val_bo *bo = &cap->bos[i];
      if (bo->reloc_count > 0) {
         put_u32(&w, i);
         put_u32(&w, bo->reloc_count);
         for (uint32_t r = 0; r < bo->reloc_count; r++) {
            const struct g4val_reloc *e = &bo->relocs[r];
            put_u32(&w, e->offset);
            put_u32(&w, e->delta);
            put_u32(&w, e->target_index);
            put_u32(&w, e->read_domains);
            put_u32(&w, e->write_domain);
            put_u32(&w, e->applied);
            put_u64(&w, e->presumed_in);
         }
         if ((ret = emit_chunk(f, TAG_RELO, &w)) != G4VAL_OK)
            goto out;
      }
      if (bo->map != NULL && !(flags & G4VAL_WRITE_NO_CONTENTS)) {
         put_data_chunk(&w, i, bo, flags);
         if ((ret = emit_chunk(f, TAG_DATA, &w)) != G4VAL_OK)
            goto out;
      }
   }

   if (cap->site_count > 0) {
      put_u32(&w, cap->site_count);
      for (uint32_t i = 0; i < cap->site_count; i++) {
         const struct g4val_site *s = &cap->sites[i];
         const size_t fl = s->file ? strlen(s->file) : 0;
         const size_t nl = s->func ? strlen(s->func) : 0;
         put_u32(&w, s->line);
         put_u32(&w, (uint32_t)fl);
         put_u32(&w, (uint32_t)nl);
         put_str(&w, s->file, fl);
         put_str(&w, s->func, nl);
      }
      if ((ret = emit_chunk(f, TAG_SITE, &w)) != G4VAL_OK)
         goto out;
   }
   if (cap->ann != NULL) {
      put_ann(&w, cap->ann);
      if ((ret = emit_chunk(f, TAG_ANN, &w)) != G4VAL_OK)
         goto out;
      bool hashed = false;
      for (uint32_t i = 0; i < cap->ann->alloc_count && !hashed; i++)
         hashed = cap->ann->allocs[i].hash != 0;
      if (hashed) {
         put_u32(&w, cap->ann->alloc_count);
         for (uint32_t i = 0; i < cap->ann->alloc_count; i++)
            put_u64(&w, cap->ann->allocs[i].hash);
         if ((ret = emit_chunk(f, TAG_AHSH, &w)) != G4VAL_OK)
            goto out;
      }
   }
   if (cap->label != NULL) {
      const size_t n = strlen(cap->label);
      put_u32(&w, (uint32_t)n);
      put_str(&w, cap->label, n);
      if ((ret = emit_chunk(f, TAG_LABL, &w)) != G4VAL_OK)
         goto out;
   }
   ret = emit_chunk(f, TAG_END, &w);

out:
   util_dynarray_fini(&w.d);
   return ret;
}

int
g4val_capture_write_file(const char *path,
                         const struct g4val_capture *const *caps,
                         uint32_t count, unsigned flags)
{
   FILE *f = fopen(path, "wb");
   if (f == NULL)
      return G4VAL_ERR_IO;
   int ret = G4VAL_OK;
   for (uint32_t i = 0; i < count && ret == G4VAL_OK; i++)
      ret = g4val_capture_write(f, caps[i], flags);
   if (fclose(f) != 0 && ret == G4VAL_OK)
      ret = G4VAL_ERR_IO;
   return ret;
}

/* ------------------------------------------------------------------------
 * Reading
 * ------------------------------------------------------------------------ */

struct rbuf {
   const uint8_t *p, *end;
   bool fail;
};

static bool
need(struct rbuf *r, size_t n)
{
   if (r->fail || (size_t)(r->end - r->p) < n) {
      r->fail = true;
      return false;
   }
   return true;
}

static uint8_t
get_u8(struct rbuf *r)
{
   if (!need(r, 1))
      return 0;
   return *r->p++;
}

static uint32_t
get_u32(struct rbuf *r)
{
   if (!need(r, 4))
      return 0;
   const uint32_t v = (uint32_t)r->p[0] | ((uint32_t)r->p[1] << 8) |
                      ((uint32_t)r->p[2] << 16) | ((uint32_t)r->p[3] << 24);
   r->p += 4;
   return v;
}

static uint64_t
get_u64(struct rbuf *r)
{
   const uint64_t lo = get_u32(r);
   const uint64_t hi = get_u32(r);
   return lo | (hi << 32);
}

static const uint8_t *
get_bytes(struct rbuf *r, uint64_t n)
{
   if (n > SIZE_MAX || !need(r, (size_t)n))
      return NULL;
   const uint8_t *p = r->p;
   r->p += n;
   return p;
}

static char *
get_str(struct rbuf *r, void *ctx, uint32_t n)
{
   const uint8_t *p = get_bytes(r, n);
   if (p == NULL)
      return NULL;
   return ralloc_strndup(ctx, (const char *)p, n);
}

static int
read_data(struct rbuf *r, struct g4val_capture *cap)
{
   const uint32_t index = get_u32(r);
   const uint32_t codec = get_u32(r);
   const uint64_t raw = get_u64(r);
   const uint64_t stored = get_u64(r);
   const uint8_t *bytes = get_bytes(r, stored);
   struct g4val_bo *bo = g4val_capture_bo(cap, index);
   if (r->fail || bo == NULL || raw != bo->size || raw > SIZE_MAX)
      return G4VAL_ERR_FORMAT;

   uint8_t *map = ralloc_size(cap, (size_t)MAX2(raw, 1));
   if (map == NULL)
      return G4VAL_ERR_NOMEM;
   if (codec == CODEC_RAW) {
      if (stored != raw)
         return G4VAL_ERR_FORMAT;
      memcpy(map, bytes, (size_t)raw);
   } else if (codec == CODEC_ZSTD) {
#ifdef HAVE_ZSTD
      const size_t n = ZSTD_decompress(map, (size_t)raw, bytes, (size_t)stored);
      if (ZSTD_isError(n) || n != raw)
         return G4VAL_ERR_FORMAT;
#else
      return G4VAL_ERR_UNSUPPORTED;
#endif
   } else {
      return G4VAL_ERR_UNSUPPORTED;
   }
   bo->map = map;
   return G4VAL_OK;
}

static int
read_ann(struct rbuf *r, struct g4val_capture *cap)
{
   struct g4val_cap_ann *a = rzalloc(cap, struct g4val_cap_ann);
   if (a == NULL)
      return G4VAL_ERR_NOMEM;
   a->cmd_buffer_id = get_u64(r);
   a->segment = get_u32(r);
   a->segment_count = get_u32(r);
   a->flags = get_u32(r);

   /* Every record is at least 4 bytes per u32 field: reject counts the
    * remaining payload cannot hold before allocating.
    */
#define READ_TABLE(field, count, type, min_bytes)                            \
   a->count = get_u32(r);                                                    \
   if (r->fail || (uint64_t)a->count * (min_bytes) > (uint64_t)(r->end - r->p)) \
      return G4VAL_ERR_FORMAT;                                               \
   type *field = a->count ? rzalloc_array(a, type, a->count) : NULL;         \
   if (a->count && field == NULL)                                            \
      return G4VAL_ERR_NOMEM;                                                \
   a->field = field;

   READ_TABLE(bos, bo_count, struct g4val_cap_ann_bo, 24)
   for (uint32_t i = 0; i < a->bo_count; i++) {
      bos[i].handle = get_u32(r);
      bos[i].bo_index = get_u32(r);
      bos[i].role = (uint8_t)get_u32(r);
      (void)get_u32(r);
      bos[i].used = get_u64(r);
   }
   READ_TABLE(packets, packet_count, struct g4val_cap_ann_packet, 16)
   for (uint32_t i = 0; i < a->packet_count; i++) {
      packets[i].bo_index = get_u32(r);
      packets[i].offset = get_u32(r);
      packets[i].dwords = get_u32(r);
      packets[i].site = get_u32(r);
   }
   READ_TABLE(allocs, alloc_count, struct g4val_cap_ann_alloc, 20)
   for (uint32_t i = 0; i < a->alloc_count; i++) {
      allocs[i].bo_index = get_u32(r);
      allocs[i].offset = get_u32(r);
      allocs[i].size = get_u32(r);
      allocs[i].align = get_u32(r);
      allocs[i].site = get_u32(r);
   }
   READ_TABLE(hostops, hostop_count, struct g4val_cap_ann_hostop, 16)
   for (uint32_t i = 0; i < a->hostop_count; i++) {
      hostops[i].bo_index = get_u32(r);
      hostops[i].offset = get_u32(r);
      hostops[i].dwords = get_u32(r);
      hostops[i].kind = (uint8_t)get_u32(r);
   }
   READ_TABLE(kernels, kernel_count, struct g4val_cap_ann_kernel, 16)
   for (uint32_t i = 0; i < a->kernel_count; i++) {
      kernels[i].bo_index = get_u32(r);
      kernels[i].offset = get_u32(r);
      kernels[i].size = get_u32(r);
      kernels[i].stage = (uint8_t)get_u32(r);
   }
   READ_TABLE(draws, draw_count, struct g4val_cap_ann_draw, 20)
   for (uint32_t i = 0; i < a->draw_count; i++) {
      draws[i].bo_index = get_u32(r);
      draws[i].offset = get_u32(r);
      draws[i].rt_count = (uint8_t)get_u32(r);
      draws[i].flags = (uint8_t)get_u32(r);
      draws[i].pair_count = get_u32(r);
      if (r->fail ||
          (uint64_t)draws[i].pair_count * 4 > (uint64_t)(r->end - r->p))
         return G4VAL_ERR_FORMAT;
      if (draws[i].pair_count > 0) {
         struct g4val_ann_pair *pairs =
            ralloc_array(a, struct g4val_ann_pair, draws[i].pair_count);
         if (pairs == NULL)
            return G4VAL_ERR_NOMEM;
         for (uint32_t j = 0; j < draws[i].pair_count; j++) {
            pairs[j].stage = get_u8(r);
            pairs[j].surface = get_u8(r);
            pairs[j].sampler = get_u8(r);
            pairs[j].flags = get_u8(r);
         }
         draws[i].pairs = pairs;
      }
   }
#undef READ_TABLE
   if (r->fail)
      return G4VAL_ERR_FORMAT;
   cap->ann = a;
   return G4VAL_OK;
}

static int
read_chunk(uint32_t tag, struct rbuf *r, struct g4val_capture *cap)
{
   switch (tag) {
   case TAG_BOBJ: {
      const uint32_t count = get_u32(r);
      if (r->fail || count != cap->bo_count ||
          (uint64_t)count * 80 > (uint64_t)(r->end - r->p))
         return G4VAL_ERR_FORMAT;
      if (count > 0) {
         cap->bos = rzalloc_array(cap, struct g4val_bo, count);
         if (cap->bos == NULL)
            return G4VAL_ERR_NOMEM;
      }
      for (uint32_t i = 0; i < count; i++) {
         struct g4val_bo *bo = &cap->bos[i];
         bo->handle = get_u32(r);
         bo->flags = get_u32(r);
         bo->gtt = get_u64(r);
         bo->offset_in = get_u64(r);
         bo->size = get_u64(r);
         bo->exec_flags = get_u64(r);
         bo->used = get_u64(r);
         bo->create_ordinal = get_u64(r);
         bo->tiling = (uint8_t)get_u32(r);
         bo->stride = get_u32(r);
         bo->role = (uint8_t)get_u32(r);
         bo->reloc_count = get_u32(r);    /* checked against RELO */
         (void)get_u32(r);                /* has_contents: DATA follows */
         (void)get_u32(r);
      }
      return r->fail ? G4VAL_ERR_FORMAT : G4VAL_OK;
   }
   case TAG_RELO: {
      const uint32_t index = get_u32(r);
      const uint32_t count = get_u32(r);
      struct g4val_bo *bo = g4val_capture_bo(cap, index);
      if (r->fail || bo == NULL || count != bo->reloc_count ||
          (uint64_t)count * 32 > (uint64_t)(r->end - r->p))
         return G4VAL_ERR_FORMAT;
      struct g4val_reloc *relocs =
         count ? ralloc_array(cap, struct g4val_reloc, count) : NULL;
      if (count && relocs == NULL)
         return G4VAL_ERR_NOMEM;
      for (uint32_t i = 0; i < count; i++) {
         relocs[i].offset = get_u32(r);
         relocs[i].delta = get_u32(r);
         relocs[i].target_index = get_u32(r);
         relocs[i].read_domains = get_u32(r);
         relocs[i].write_domain = get_u32(r);
         relocs[i].applied = get_u32(r) != 0;
         relocs[i].presumed_in = get_u64(r);
      }
      bo->relocs = relocs;
      return r->fail ? G4VAL_ERR_FORMAT : G4VAL_OK;
   }
   case TAG_DATA:
      return read_data(r, cap);
   case TAG_SITE: {
      const uint32_t count = get_u32(r);
      if (r->fail || (uint64_t)count * 12 > (uint64_t)(r->end - r->p))
         return G4VAL_ERR_FORMAT;
      struct g4val_site *sites =
         count ? ralloc_array(cap, struct g4val_site, count) : NULL;
      if (count && sites == NULL)
         return G4VAL_ERR_NOMEM;
      for (uint32_t i = 0; i < count; i++) {
         sites[i].line = get_u32(r);
         const uint32_t fl = get_u32(r);
         const uint32_t nl = get_u32(r);
         sites[i].file = get_str(r, cap, fl);
         sites[i].func = get_str(r, cap, nl);
         if (r->fail || sites[i].file == NULL || sites[i].func == NULL)
            return G4VAL_ERR_FORMAT;
      }
      cap->sites = sites;
      cap->site_count = count;
      return G4VAL_OK;
   }
   case TAG_ANN:
      return read_ann(r, cap);
   case TAG_AHSH: {
      const uint32_t count = get_u32(r);
      if (r->fail || cap->ann == NULL || count != cap->ann->alloc_count ||
          (uint64_t)count * 8 > (uint64_t)(r->end - r->p))
         return G4VAL_ERR_FORMAT;
      struct g4val_cap_ann_alloc *allocs =
         (struct g4val_cap_ann_alloc *)cap->ann->allocs;
      for (uint32_t i = 0; i < count; i++)
         allocs[i].hash = get_u64(r);
      return r->fail ? G4VAL_ERR_FORMAT : G4VAL_OK;
   }
   case TAG_LABL: {
      const uint32_t n = get_u32(r);
      cap->label = get_str(r, cap, n);
      return r->fail || cap->label == NULL ? G4VAL_ERR_FORMAT : G4VAL_OK;
   }
   default:
      return G4VAL_OK;   /* unknown: skipped */
   }
}

int
g4val_capture_read_mem(const void *data, size_t size, void *mem_ctx,
                       struct g4val_capture ***caps_out, uint32_t *count_out)
{
   struct rbuf r = { .p = data, .end = (const uint8_t *)data + size };
   const uint8_t *magic = get_bytes(&r, 8);
   if (magic == NULL ||
       memcmp(magic, G4VAL_CAPTURE_MAGIC, sizeof(G4VAL_CAPTURE_MAGIC)) != 0)
      return G4VAL_ERR_FORMAT;
   const uint32_t version = get_u32(&r);
   (void)get_u32(&r);
   if (r.fail)
      return G4VAL_ERR_FORMAT;
   if (version > G4VAL_CAPTURE_VERSION)
      return G4VAL_ERR_UNSUPPORTED;

   struct g4val_capture **caps = NULL;
   uint32_t count = 0;
   struct g4val_capture *cur = NULL;
   int ret = G4VAL_OK;

   while (r.p < r.end && ret == G4VAL_OK) {
      const uint32_t tag = get_u32(&r);
      (void)get_u32(&r);
      const uint64_t len = get_u64(&r);
      const uint8_t *payload = get_bytes(&r, len);
      const uint64_t pad = (8 - (len % 8)) % 8;
      if (payload == NULL || get_bytes(&r, MIN2(pad, (uint64_t)(r.end - r.p))) == NULL) {
         ret = G4VAL_ERR_FORMAT;
         break;
      }
      struct rbuf c = { .p = payload, .end = payload + len };

      if (tag == TAG_EXEC) {
         if (cur != NULL) {
            ret = G4VAL_ERR_FORMAT;   /* EXEC without END_ */
            break;
         }
         cur = rzalloc(mem_ctx, struct g4val_capture);
         if (cur == NULL) {
            ret = G4VAL_ERR_NOMEM;
            break;
         }
         cur->pci_id = get_u32(&c);
         cur->batch_start = get_u32(&c);
         cur->batch_len = get_u32(&c);
         cur->num_cliprects = get_u32(&c);
         cur->stream = get_u64(&c);
         cur->seq = get_u64(&c);
         cur->exec_flags = get_u64(&c);
         cur->cliprects_ptr = get_u64(&c);
         cur->rsvd1 = get_u64(&c);
         const uint32_t f = get_u32(&c);
         cur->moved = f & 1;
         cur->relocs_skipped = (f >> 1) & 1;
         cur->bo_count = get_u32(&c);
         if (c.fail)
            ret = G4VAL_ERR_FORMAT;
      } else if (tag == TAG_END) {
         if (cur == NULL) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         if (cur->bo_count > 0 && cur->bos == NULL) {
            ret = G4VAL_ERR_FORMAT;   /* no BOBJ */
            break;
         }
         struct g4val_capture **n =
            reralloc(mem_ctx, caps, struct g4val_capture *, count + 1);
         if (n == NULL) {
            ret = G4VAL_ERR_NOMEM;
            break;
         }
         caps = n;
         caps[count++] = cur;
         cur = NULL;
      } else if (cur != NULL) {
         ret = read_chunk(tag, &c, cur);
      }
      /* Chunks outside an EXEC are skipped. */
   }
   if (ret == G4VAL_OK && (cur != NULL || r.fail))
      ret = G4VAL_ERR_FORMAT;   /* truncated */
   if (ret != G4VAL_OK) {
      ralloc_free(cur);
      for (uint32_t i = 0; i < count; i++)
         ralloc_free(caps[i]);
      ralloc_free(caps);
      return ret;
   }
   *caps_out = caps;
   *count_out = count;
   return G4VAL_OK;
}

int
g4val_capture_read_file(const char *path, void *mem_ctx,
                        struct g4val_capture ***caps, uint32_t *count)
{
   FILE *f = fopen(path, "rb");
   if (f == NULL)
      return G4VAL_ERR_IO;
   struct util_dynarray d;
   util_dynarray_init(&d, NULL);
   int ret = G4VAL_OK;
   uint8_t buf[65536];
   size_t n;
   while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
      void *dst = util_dynarray_grow_bytes(&d, 1, n);
      if (dst == NULL) {
         ret = G4VAL_ERR_NOMEM;
         break;
      }
      memcpy(dst, buf, n);
   }
   if (ret == G4VAL_OK && ferror(f))
      ret = G4VAL_ERR_IO;
   fclose(f);
   if (ret == G4VAL_OK)
      ret = g4val_capture_read_mem(d.data, d.size, mem_ctx, caps, count);
   util_dynarray_fini(&d);
   return ret;
}

/* ------------------------------------------------------------------------
 * Comparison
 * ------------------------------------------------------------------------ */

#define DIFF(cond, ...)                                                      \
   do {                                                                      \
      if (cond) {                                                            \
         snprintf(why, why_size, __VA_ARGS__);                               \
         return false;                                                       \
      }                                                                      \
   } while (0)

static bool
ann_equal(const struct g4val_cap_ann *a, const struct g4val_cap_ann *b,
          char *why, size_t why_size)
{
   DIFF(a->cmd_buffer_id != b->cmd_buffer_id || a->segment != b->segment ||
        a->segment_count != b->segment_count || a->flags != b->flags,
        "annotation header");
   DIFF(a->bo_count != b->bo_count || a->packet_count != b->packet_count ||
        a->alloc_count != b->alloc_count || a->hostop_count != b->hostop_count ||
        a->kernel_count != b->kernel_count || a->draw_count != b->draw_count,
        "annotation table sizes");
   for (uint32_t i = 0; i < a->bo_count; i++)
      DIFF(a->bos[i].handle != b->bos[i].handle ||
           a->bos[i].bo_index != b->bos[i].bo_index ||
           a->bos[i].role != b->bos[i].role || a->bos[i].used != b->bos[i].used,
           "annotation bo %u", i);
   for (uint32_t i = 0; i < a->packet_count; i++)
      DIFF(memcmp(&a->packets[i], &b->packets[i], sizeof(a->packets[i])) != 0,
           "annotation packet %u", i);
   for (uint32_t i = 0; i < a->alloc_count; i++)
      DIFF(memcmp(&a->allocs[i], &b->allocs[i], sizeof(a->allocs[i])) != 0,
           "annotation alloc %u", i);
   for (uint32_t i = 0; i < a->hostop_count; i++)
      DIFF(a->hostops[i].bo_index != b->hostops[i].bo_index ||
           a->hostops[i].offset != b->hostops[i].offset ||
           a->hostops[i].dwords != b->hostops[i].dwords ||
           a->hostops[i].kind != b->hostops[i].kind,
           "annotation hostop %u", i);
   for (uint32_t i = 0; i < a->kernel_count; i++)
      DIFF(a->kernels[i].bo_index != b->kernels[i].bo_index ||
           a->kernels[i].offset != b->kernels[i].offset ||
           a->kernels[i].size != b->kernels[i].size ||
           a->kernels[i].stage != b->kernels[i].stage,
           "annotation kernel %u", i);
   for (uint32_t i = 0; i < a->draw_count; i++) {
      const struct g4val_cap_ann_draw *x = &a->draws[i], *y = &b->draws[i];
      DIFF(x->bo_index != y->bo_index || x->offset != y->offset ||
           x->rt_count != y->rt_count || x->flags != y->flags ||
           x->pair_count != y->pair_count, "annotation draw %u", i);
      for (uint32_t j = 0; j < x->pair_count; j++)
         DIFF(memcmp(&x->pairs[j], &y->pairs[j], sizeof(x->pairs[j])) != 0,
              "annotation draw %u pair %u", i, j);
   }
   return true;
}

bool
g4val_capture_equal(const struct g4val_capture *a,
                    const struct g4val_capture *b, char *why, size_t why_size)
{
   DIFF(a->pci_id != b->pci_id, "pci_id");
   DIFF(a->stream != b->stream || a->seq != b->seq, "stream/seq");
   DIFF(a->exec_flags != b->exec_flags, "exec_flags");
   DIFF(a->batch_start != b->batch_start || a->batch_len != b->batch_len,
        "batch start/len");
   DIFF(a->num_cliprects != b->num_cliprects ||
        a->cliprects_ptr != b->cliprects_ptr, "cliprects");
   DIFF(a->rsvd1 != b->rsvd1, "rsvd1");
   DIFF(a->moved != b->moved || a->relocs_skipped != b->relocs_skipped,
        "moved/relocs_skipped");
   DIFF(a->bo_count != b->bo_count, "bo_count %u != %u", a->bo_count,
        b->bo_count);
   for (uint32_t i = 0; i < a->bo_count; i++) {
      const struct g4val_bo *x = &a->bos[i], *y = &b->bos[i];
      DIFF(x->handle != y->handle || x->gtt != y->gtt ||
           x->offset_in != y->offset_in || x->size != y->size ||
           x->exec_flags != y->exec_flags || x->tiling != y->tiling ||
           x->stride != y->stride || x->role != y->role ||
           x->used != y->used || x->create_ordinal != y->create_ordinal ||
           x->flags != y->flags, "bo %u metadata", i);
      DIFF((x->map == NULL) != (y->map == NULL), "bo %u contents presence", i);
      DIFF(x->map != NULL && memcmp(x->map, y->map, (size_t)x->size) != 0,
           "bo %u contents", i);
      DIFF(x->reloc_count != y->reloc_count, "bo %u reloc_count", i);
      for (uint32_t r = 0; r < x->reloc_count; r++) {
         const struct g4val_reloc *p = &x->relocs[r], *q = &y->relocs[r];
         DIFF(p->offset != q->offset || p->delta != q->delta ||
              p->target_index != q->target_index ||
              p->read_domains != q->read_domains ||
              p->write_domain != q->write_domain ||
              p->presumed_in != q->presumed_in || p->applied != q->applied,
              "bo %u reloc %u", i, r);
      }
   }
   DIFF(a->site_count != b->site_count, "site_count");
   for (uint32_t i = 0; i < a->site_count; i++)
      DIFF(a->sites[i].line != b->sites[i].line ||
           !str_eq(a->sites[i].file, b->sites[i].file) ||
           !str_eq(a->sites[i].func, b->sites[i].func), "site %u", i);
   DIFF((a->ann == NULL) != (b->ann == NULL), "annotation presence");
   if (a->ann != NULL && !ann_equal(a->ann, b->ann, why, why_size))
      return false;
   DIFF(!str_eq(a->label, b->label), "label");
   return true;
}
