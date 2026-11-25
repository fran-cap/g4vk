/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5.  Canonical per-draw records and the .g4rec writer and reader
 * (g4val_record.h for the format; docs/design/batch-validator.md sections
 * 4.2-4.5 and 11).
 *
 * The walker calls g4val_record_draw/blt/postsync() after each event, with
 * ctx->state the state in force and ctx->draw resolved.  Each event becomes
 * a list of components, each component one of:
 *
 *    HASH    the canonical bytes of what the hardware reads there, stored
 *            once per file as a blob: the struct or command dwords with
 *            every bit outside a relevant genxml field cleared (address and
 *            offset fields, MBZ fields, bits no field describes), so that
 *            placement, state offsets and padding never enter it.  Pointers
 *            are not folded into their parent: each pointee is a component
 *            of its own, so that a difference names the exact state.
 *    REF     a data object (application memory, scratch, temporaries) by
 *            alpha-renamed name + offset.  Names are given in the order of
 *            first reference in this record stream (the two runs allocate
 *            different numbers of internal BOs, so handles, GTT addresses
 *            and creation ordinals differ); the name's definition carries
 *            size, tiling, stride and the content hash at the first
 *            reference, so that two different objects first met at the same
 *            point do not compare equal.
 *    INLINE, NULL, INVALID, ABSENT   small values, disabled units / null
 *            surfaces, never sent / unresolved, not relevant.
 *
 * A pointer into a stream object (batch, state or temporary BO: annotated
 * role, or without annotation an object that carries relocations or that a
 * STATE_BASE_ADDRESS, unit or CURBE pointer of this draw points into) is
 * replaced by the hash of the bytes the hardware reads there: these
 * objects come from the BO cache and are laid out differently in a run
 * without the caches, so only their contents are comparable.
 *
 * Relevance (state the hardware does not read for this draw is left out,
 * so that the "last emitted" value of unused state cannot differ):
 *
 *    GS unit, kernel                only with GS Enable (PIPELINED_POINTERS)
 *    CLIP unit, kernel, viewport    only with Clip Enable
 *    VS / WM kernel                 only with VS Enable / Thread Dispatch
 *                                   Enable
 *    samplers of a stage            the slots the stage's kernel addresses
 *                                   (immediate sampler index of its sampler
 *                                   SENDs); the VS has Sampler Count 0 on
 *                                   g4vk, so this is the only way to see its
 *                                   samplers.  An indirect descriptor falls
 *                                   back to the resolver's entries.
 *    border colour                  not for a disabled sampler
 *    binding-table entries          Binding Table Entry Count of the unit
 *                                   (exact: g4vk sizes it to the bind map)
 *    surface memory                 not for SURFTYPE_NULL or entry 0
 *    CONSTANT_COLOR                 a blend factor of CC is CONST_COLOR,
 *                                   CONST_ALPHA or their inverses
 *    GLOBAL_DEPTH_OFFSET_CLAMP      WM Global Depth Offset Enable
 *    depth buffer memory            not for SURFTYPE_NULL
 *    vertex buffers                 the indices a valid vertex element reads
 *    index buffer                   RANDOM access (and skipped placeholders)
 *    bits inside a struct           genxml fields other than ADDRESS,
 *                                   OFFSET and MBZ (padding, reserved bits)
 *    flushes                        information only (FLUSH_BITS): the run
 *                                   without the caches switches state BOs at
 *                                   other points and so has other
 *                                   STATE_BASE_ADDRESS + invalidate pairs
 *
 * A false difference is fixed by a predicate here, with the reason the
 * hardware does not read the component.
 */

#include "g4val_priv.h"
#include "g4val_record.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "decoder/intel_decoder.h"
#include "isl/isl.h"
#include "util/hash_table.h"
#include "util/ralloc.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

#define TAG(a, b, c, d) \
   ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TAG_HEAD TAG('H', 'E', 'A', 'D')
#define TAG_BLOB TAG('B', 'L', 'O', 'B')
#define TAG_NAME TAG('N', 'A', 'M', 'E')
#define TAG_SITE TAG('S', 'I', 'T', 'E')
#define TAG_EXEC TAG('E', 'X', 'E', 'C')
#define TAG_EVNT TAG('E', 'V', 'N', 'T')
#define TAG_END  TAG('E', 'N', 'D', '_')

#define SURFTYPE_NULL 7
#define SFID_SAMPLER  2      /* Gen4 msg_target (elk_inst.h sfid) */
#define REG_FILE_IMM  3      /* ELK_IMMEDIATE_VALUE */
#define OPCODE_SEND   0x31
#define SAMPLERS_UNKNOWN UINT32_MAX

/* ------------------------------------------------------------------------
 * Names of components and events (also used by the diff report)
 * ------------------------------------------------------------------------ */

const char *
g4val_rec_component_name(uint32_t c)
{
   static const char *const names[G4VAL_RC_COUNT] = {
      [G4VAL_RC_PRIM] = "3DPRIMITIVE",
      [G4VAL_RC_SELECT] = "PIPELINE_SELECT",
      [G4VAL_RC_SIP] = "STATE_SIP",
      [G4VAL_RC_AA_LINE] = "3DSTATE_AA_LINE_PARAMETERS",
      [G4VAL_RC_POLY_STIPPLE_OFFSET] = "3DSTATE_POLY_STIPPLE_OFFSET",
      [G4VAL_RC_VF_STATISTICS] = "3DSTATE_VF_STATISTICS",
      [G4VAL_RC_URB] = "URB_FENCE + CS_URB_STATE",
      [G4VAL_RC_CURBE] = "CURBE (CONSTANT_BUFFER)",
      [G4VAL_RC_UNIT_VS] = "VS_STATE",
      [G4VAL_RC_UNIT_GS] = "GS_STATE",
      [G4VAL_RC_UNIT_CLIP] = "CLIP_STATE",
      [G4VAL_RC_UNIT_SF] = "SF_STATE",
      [G4VAL_RC_UNIT_WM] = "WM_STATE",
      [G4VAL_RC_UNIT_CC] = "COLOR_CALC_STATE",
      [G4VAL_RC_KERNEL] = "kernel",
      [G4VAL_RC_SAMPLER_VS] = "VS sampler",
      [G4VAL_RC_SAMPLER_PS] = "PS sampler",
      [G4VAL_RC_SF_VIEWPORT] = "SF_VIEWPORT",
      [G4VAL_RC_CLIP_VIEWPORT] = "CLIP_VIEWPORT",
      [G4VAL_RC_CC_VIEWPORT] = "CC_VIEWPORT",
      [G4VAL_RC_SCRATCH] = "scratch",
      [G4VAL_RC_BT_VS] = "VS binding table -> SURFACE_STATE",
      [G4VAL_RC_BT_PS] = "PS binding table -> SURFACE_STATE",
      [G4VAL_RC_SURFACE_BO_VS] = "VS surface memory",
      [G4VAL_RC_SURFACE_BO_PS] = "PS surface memory",
      [G4VAL_RC_CONSTANT_COLOR] = "3DSTATE_CONSTANT_COLOR",
      [G4VAL_RC_DEPTH_CLAMP] = "3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP",
      [G4VAL_RC_DEPTH_BUFFER] = "3DSTATE_DEPTH_BUFFER",
      [G4VAL_RC_DEPTH_BO] = "depth buffer memory",
      [G4VAL_RC_DRAWING_RECT] = "3DSTATE_DRAWING_RECTANGLE",
      [G4VAL_RC_VE] = "3DSTATE_VERTEX_ELEMENTS",
      [G4VAL_RC_VB] = "VERTEX_BUFFER_STATE",
      [G4VAL_RC_IB] = "3DSTATE_INDEX_BUFFER",
      [G4VAL_RC_BLT_OP] = "BLT command",
      [G4VAL_RC_BLT_DST] = "BLT destination",
      [G4VAL_RC_BLT_SRC] = "BLT source",
      [G4VAL_RC_POSTSYNC_OP] = "PIPE_CONTROL",
      [G4VAL_RC_POSTSYNC_DST] = "PIPE_CONTROL destination",
      [G4VAL_RC_FLUSH_BITS] = "flushes since the previous event",
      [G4VAL_RC_VB_BO] = "vertex buffer memory",
      [G4VAL_RC_IB_BO] = "index buffer memory",
   };
   return c < G4VAL_RC_COUNT && names[c] != NULL ? names[c] : "?";
}

const char *
g4val_rec_event_name(uint32_t type)
{
   switch (type) {
   case G4VAL_REC_DRAW:     return "DRAW";
   case G4VAL_REC_BLT:      return "BLT";
   case G4VAL_REC_POSTSYNC: return "POSTSYNC";
   case G4VAL_REC_FLUSHGAP: return "FLUSHGAP";
   default:                 return "?";
   }
}

/* ------------------------------------------------------------------------
 * Byte buffers and chunks
 * ------------------------------------------------------------------------ */

static void
put_bytes(struct util_dynarray *b, const void *p, size_t n)
{
   if (n == 0)
      return;
   void *dst = util_dynarray_grow_bytes(b, 1, n);
   if (dst != NULL)
      memcpy(dst, p, n);
}

static void
put_u32(struct util_dynarray *b, uint32_t v)
{
   put_bytes(b, &v, 4);
}

static void
put_u64(struct util_dynarray *b, uint64_t v)
{
   put_bytes(b, &v, 8);
}

static void
put_chunk(struct util_dynarray *b, uint32_t tag, const void *payload,
          size_t len)
{
   put_u32(b, tag);
   put_u32(b, 0);
   put_u64(b, len);
   put_bytes(b, payload, len);
   static const uint8_t zero[8] = { 0 };
   if (len % 8)
      put_bytes(b, zero, 8 - len % 8);
}

/* ------------------------------------------------------------------------
 * Writer
 * ------------------------------------------------------------------------ */

struct g4val_record_writer {
   struct g4val *v;
   void *mem;
   FILE *f;
   char *path;
   bool error;

   struct hash_table_u64 *blobs;       /* hash -> (void *)1 once written */
   struct hash_table_u64 *names;       /* object identity -> name + 1 */
   uint32_t next_name;
   struct hash_table *sites;           /* "file\nfunc\nline" -> index + 1 */
   uint32_t next_site;
   struct hash_table *masks;           /* intel_group * -> uint32_t[] */
   struct hash_table_u64 *kernel_samplers;   /* kernel hash -> count + 1 */

   /* Per execbuf. */
   bool in_exec;
   struct util_dynarray defs;          /* BLOB, NAME, SITE chunks */
   struct util_dynarray events;        /* EVNT chunks */
   uint32_t event_count, other_events;
   struct util_dynarray draw_seqs;     /* uint32_t, packet seq of each draw */
   bool *stream;                       /* per exec object */
   uint32_t stream_count;
   uint32_t last_render_flush, last_tex, last_isc, last_sba;

   /* Field handles not in g4val_fields.def. */
   struct g4val_field cc_factor[4];
   bool have_cc_factor;
};

static void
writer_fail(struct g4val_record_writer *w, const char *what)
{
   if (!w->error)
      fprintf(stderr, "g4val: record %s: %s: %s\n", w->path, what,
              strerror(errno));
   w->error = true;
}

static void
write_out(struct g4val_record_writer *w, const void *p, size_t n)
{
   if (w->error || n == 0)
      return;
   if (fwrite(p, 1, n, w->f) != n)
      writer_fail(w, "write");
}

int
g4val_record_open(struct g4val *v, const char *path,
                  struct g4val_record_writer **out)
{
   *out = NULL;
   struct g4val_record_writer *w = rzalloc(v->mem_ctx, struct g4val_record_writer);
   if (w == NULL)
      return G4VAL_ERR_NOMEM;
   w->v = v;
   w->mem = w;
   w->path = ralloc_strdup(w, path);
   w->f = fopen(path, "wb");
   if (w->f == NULL) {
      ralloc_free(w);
      return G4VAL_ERR_IO;
   }
   w->blobs = _mesa_hash_table_u64_create(w);
   w->names = _mesa_hash_table_u64_create(w);
   w->kernel_samplers = _mesa_hash_table_u64_create(w);
   w->sites = _mesa_hash_table_create(w, _mesa_hash_string, _mesa_key_string_equal);
   w->masks = _mesa_hash_table_create(w, _mesa_hash_pointer, _mesa_key_pointer_equal);
   util_dynarray_init(&w->defs, w);
   util_dynarray_init(&w->events, w);
   util_dynarray_init(&w->draw_seqs, w);

   const struct g4val_spec *spec = v->spec;
   w->cc_factor[0] = *G4VAL_F(spec, COLOR_CALC_STATE, SRC_BLEND_FACTOR);
   w->cc_factor[1] = *G4VAL_F(spec, COLOR_CALC_STATE, DST_BLEND_FACTOR);
   w->cc_factor[2] = *G4VAL_F(spec, COLOR_CALC_STATE, SRC_ALPHA_FACTOR);
   w->cc_factor[3] = *G4VAL_F(spec, COLOR_CALC_STATE, DST_ALPHA_FACTOR);
   w->have_cc_factor = true;

   const char *debug = getenv("G4VAL_RECORD_DEBUG");
   if (debug == NULL)
      debug = getenv("G4VK_DEBUG");
   if (debug == NULL)
      debug = "";
   const char *seed_s = getenv("G4VAL_SEED");
   const uint64_t seed = seed_s != NULL && *seed_s ? strtoull(seed_s, NULL, 0) : 1;

   uint8_t header[16] = { 0 };
   memcpy(header, G4VAL_RECORD_MAGIC, strlen(G4VAL_RECORD_MAGIC));
   const uint32_t version = G4VAL_RECORD_VERSION;
   memcpy(header + 8, &version, 4);
   write_out(w, header, sizeof(header));

   struct util_dynarray b;
   util_dynarray_init(&b, w);
   struct util_dynarray head;
   util_dynarray_init(&head, w);
   put_u32(&head, spec->pci_id);
   put_u32(&head, 0);
   put_u64(&head, seed);
   put_u32(&head, (uint32_t)strlen(debug));
   put_bytes(&head, debug, strlen(debug));
   put_chunk(&b, TAG_HEAD, head.data, head.size);
   write_out(w, b.data, b.size);
   util_dynarray_fini(&b);
   util_dynarray_fini(&head);
   if (w->error) {
      fclose(w->f);
      ralloc_free(w);
      return G4VAL_ERR_IO;
   }
   *out = w;
   return G4VAL_OK;
}

void
g4val_record_close(struct g4val_record_writer *w)
{
   if (w == NULL)
      return;
   if (w->f != NULL && fclose(w->f) != 0)
      writer_fail(w, "close");
   w->f = NULL;
}

/* --- masks ------------------------------------------------------------- */

/* Bits of @g that the hardware reads as state: every top-level genxml
 * field except ADDRESS, OFFSET and MBZ.  Bits no field covers (padding,
 * reserved) are cleared too.  One array of dw_length dwords per group.
 */
static const uint32_t *
group_mask(struct g4val_record_writer *w, const struct intel_group *g)
{
   struct hash_entry *e = _mesa_hash_table_search(w->masks, g);
   if (e != NULL)
      return e->data;
   const uint32_t ndw = MAX2(g->dw_length, 1);
   uint32_t *mask = rzalloc_array(w, uint32_t, ndw);
   if (mask == NULL)
      return NULL;
   for (const struct intel_field *f = g->fields; f != NULL; f = f->next) {
      if (f->array != NULL)
         continue;
      if (f->type.kind == INTEL_TYPE_ADDRESS || f->type.kind == INTEL_TYPE_OFFSET ||
          f->type.kind == INTEL_TYPE_MBZ)
         continue;
      for (int bit = f->start; bit <= f->end; bit++) {
         if (bit >= 0 && (uint32_t)bit / 32 < ndw)
            mask[bit / 32] |= 1u << (bit % 32);
      }
   }
   _mesa_hash_table_insert(w->masks, g, mask);
   return mask;
}

/* @n dwords of @src masked with @g (repeated every dw_length dwords, for
 * arrays of elements) into @out.
 */
static void
masked(struct g4val_record_writer *w, const struct intel_group *g,
       const uint32_t *src, uint32_t n, uint32_t *out)
{
   const uint32_t *mask = g != NULL ? group_mask(w, g) : NULL;
   const uint32_t len = g != NULL ? MAX2(g->dw_length, 1) : 1;
   for (uint32_t i = 0; i < n; i++)
      out[i] = mask != NULL ? src[i] & mask[i % len] : src[i];
}

/* --- blobs, names, sites -------------------------------------------------- */

static uint64_t
blob(struct g4val_record_writer *w, uint32_t kind, const void *data, uint32_t len)
{
   uint64_t h = XXH64(data, len, 0);
   if (h == 0)
      h = 1;      /* 0 means "none" in names and sampler blobs */
   if (_mesa_hash_table_u64_search(w->blobs, h) != NULL)
      return h;
   _mesa_hash_table_u64_insert(w->blobs, h, (void *)(uintptr_t)1);
   struct util_dynarray p;
   util_dynarray_init(&p, NULL);
   put_u64(&p, h);
   put_u32(&p, kind);
   put_u32(&p, 0);         /* codec raw */
   put_u32(&p, len);
   put_u32(&p, len);
   put_bytes(&p, data, len);
   put_chunk(&w->defs, TAG_BLOB, p.data, p.size);
   util_dynarray_fini(&p);
   return h;
}

static uint64_t
masked_blob(struct g4val_record_writer *w, uint32_t kind,
            const struct intel_group *g, const uint32_t *src, uint32_t n)
{
   uint32_t tmp[64];
   n = MIN2(n, (uint32_t)ARRAY_SIZE(tmp));
   masked(w, g, src, n, tmp);
   return blob(w, kind, tmp, n * 4);
}

static uint32_t
site_index(struct g4val_record_writer *w, const struct g4val_capture *cap,
           uint32_t site)
{
   if (site == G4VAL_NONE || site >= cap->site_count)
      return G4VAL_NONE;
   const struct g4val_site *s = &cap->sites[site];
   const char *file = s->file ? s->file : "";
   const char *func = s->func ? s->func : "";
   char *key = ralloc_asprintf(w, "%s\n%s\n%u", file, func, s->line);
   struct hash_entry *e = _mesa_hash_table_search(w->sites, key);
   if (e != NULL) {
      ralloc_free(key);
      return (uint32_t)(uintptr_t)e->data - 1;
   }
   const uint32_t index = w->next_site++;
   _mesa_hash_table_insert(w->sites, key, (void *)(uintptr_t)(index + 1));
   struct util_dynarray p;
   util_dynarray_init(&p, NULL);
   put_u32(&p, index);
   put_u32(&p, s->line);
   put_u32(&p, (uint32_t)strlen(file));
   put_u32(&p, (uint32_t)strlen(func));
   put_bytes(&p, file, strlen(file));
   put_bytes(&p, func, strlen(func));
   put_chunk(&w->defs, TAG_SITE, p.data, p.size);
   util_dynarray_fini(&p);
   return index;
}

/* The alpha-renamed name of exec object @bo (defined at first use). */
static uint32_t
name_of(struct g4val_record_writer *w, const struct g4val_capture *cap,
        uint32_t bo, bool hash_contents)
{
   const struct g4val_bo *b = &cap->bos[bo];
   /* The GEM object, not the handle: the drm-shim hands out the lowest
    * free handle again after a close.  Builder captures without an
    * ordinal use the handle.
    */
   const uint64_t key = b->create_ordinal != 0 ? b->create_ordinal
                                               : (1ull << 63) | b->handle;
   void *found = _mesa_hash_table_u64_search(w->names, key);
   if (found != NULL)
      return (uint32_t)(uintptr_t)found - 1;
   const uint32_t name = w->next_name++;
   _mesa_hash_table_u64_insert(w->names, key, (void *)(uintptr_t)(name + 1));
   const uint64_t content = hash_contents && b->map != NULL ? XXH64(b->map, b->size, 0) : 0;
   struct util_dynarray p;
   util_dynarray_init(&p, NULL);
   put_u32(&p, name);
   put_u32(&p, b->tiling);
   put_u32(&p, b->stride);
   put_u32(&p, 0);
   put_u64(&p, b->size);
   put_u64(&p, content);
   put_chunk(&w->defs, TAG_NAME, p.data, p.size);
   util_dynarray_fini(&p);
   return name;
}

/* --- components ----------------------------------------------------------- */

struct comp_list {
   struct util_dynarray c;        /* struct g4val_rec_comp */
};

static struct g4val_rec_comp *
add(struct g4val_record_writer *w, struct g4val_ctx *ctx, struct comp_list *l,
    uint32_t component, uint32_t sub, uint32_t kind, uint64_t value,
    uint32_t seq)
{
   struct g4val_rec_comp *c = util_dynarray_grow(&l->c, struct g4val_rec_comp, 1);
   if (c == NULL)
      return NULL;
   memset(c, 0, sizeof(*c));
   c->component = (uint16_t)component;
   c->sub = (uint16_t)sub;
   c->kind = kind;
   c->value = value;
   c->seq = seq;
   c->pkt_bo = G4VAL_NONE;
   c->site = G4VAL_NONE;
   c->age = G4VAL_NONE;
   const struct g4val_packet_info *p =
      seq != G4VAL_NONE ? g4val_packet_info_get(ctx, seq) : NULL;
   if (p != NULL) {
      c->pkt_bo = p->bo_index;
      c->pkt_offset = p->offset;
      c->site = site_index(w, ctx->cap, p->site);
      /* Draws recorded before the packet: the ordinal of the first draw
       * after it.
       */
      const uint32_t n = util_dynarray_num_elements(&w->draw_seqs, uint32_t);
      const uint32_t *d = w->draw_seqs.data;
      uint32_t lo = 0, hi = n;
      while (lo < hi) {
         const uint32_t mid = lo + (hi - lo) / 2;
         if (d[mid] < seq)
            lo = mid + 1;
         else
            hi = mid;
      }
      c->age = lo;
   }
   return c;
}

static bool
is_stream(struct g4val_record_writer *w, const struct g4val_capture *cap,
          uint32_t bo)
{
   if (bo >= cap->bo_count)
      return false;
   if (bo < w->stream_count && w->stream[bo])
      return true;
   const struct g4val_bo *b = &cap->bos[bo];
   if (b->role == G4VAL_ROLE_BATCH || b->role == G4VAL_ROLE_STATE ||
       b->role == G4VAL_ROLE_TEMP)
      return true;
   if (b->role != G4VAL_ROLE_UNKNOWN)
      return false;
   return b->reloc_count > 0;
}

static void
mark_stream(struct g4val_record_writer *w, const struct g4val_capture *cap,
            uint32_t bo)
{
   /* Annotated objects are classified by their role only. */
   if (bo < w->stream_count && cap->bos[bo].role == G4VAL_ROLE_UNKNOWN)
      w->stream[bo] = true;
}

/* The value of a pointer to @size bytes at @offset of object @bo, whose
 * bytes are @dw (NULL: not readable through the resolver).
 */
static void
set_ref(struct g4val_record_writer *w, struct g4val_ctx *ctx,
        struct g4val_rec_comp *c, uint32_t bo, uint64_t offset, uint64_t size,
        const void *dw)
{
   if (c == NULL)
      return;
   const struct g4val_capture *cap = ctx->cap;
   if (bo == G4VAL_NONE || bo >= cap->bo_count) {
      c->kind = G4VAL_RV_INVALID;
      c->value = 0;
      return;
   }
   if (is_stream(w, cap, bo)) {
      const uint64_t room = cap->bos[bo].size > offset ? cap->bos[bo].size - offset : 0;
      size = MIN2(size, room);
      if (dw == NULL)
         dw = g4val_capture_ptr(cap, bo, offset, size);
      if (dw == NULL || size == 0) {
         c->kind = G4VAL_RV_INVALID;
         c->flags |= G4VAL_RC_F_UNSTORED;
         return;
      }
      c->kind = G4VAL_RV_HASH;
      c->value = blob(w, G4VAL_BLOB_DATA, dw, (uint32_t)MIN2(size, UINT32_MAX));
      return;
   }
   c->kind = G4VAL_RV_REF;
   /* Scratch contents are not state: the BO cache hands out scratch with
    * whatever an earlier user left in it.
    */
   c->value = name_of(w, cap, bo, c->component != G4VAL_RC_SCRATCH);
   c->offset = (uint32_t)MIN2(offset, UINT32_MAX);
}

/* Dwords of packet @seq (its decoded length in *@ndw), or NULL. */
static const uint32_t *
packet_dwords(struct g4val_ctx *ctx, uint32_t seq, uint32_t *ndw)
{
   *ndw = 0;
   const struct g4val_packet_info *p = g4val_packet_info_get(ctx, seq);
   if (p == NULL || p->bo_index >= ctx->cap->bo_count)
      return NULL;
   const struct g4val_bo *b = &ctx->cap->bos[p->bo_index];
   if (b->map == NULL || p->offset + 4ull > b->size)
      return NULL;
   const uint32_t *dw = (const uint32_t *)(b->map + p->offset);
   struct g4val_decoded d;
   g4val_spec_decode(ctx->spec, dw, (uint32_t)MIN2((b->size - p->offset) / 4, UINT32_MAX), &d);
   if (d.length == 0 || p->offset + 4ull * d.length > b->size)
      return NULL;
   *ndw = d.length;
   return dw;
}

static const struct intel_group *
cmd_group(const struct g4val_ctx *ctx, enum g4val_cmd cmd)
{
   return (unsigned)cmd < G4VAL_CMD_COUNT ? ctx->spec->cmd_group[cmd] : NULL;
}

static const struct intel_group *
struct_group(const struct g4val_ctx *ctx, enum g4val_struct s)
{
   return ctx->spec->struct_group[s];
}

/* A once-per-execbuf command: masked dwords of the packet that sent it. */
static void
add_tracked_cmd(struct g4val_record_writer *w, struct g4val_ctx *ctx,
                struct comp_list *l, uint32_t component,
                const struct g4val_tracked *t, enum g4val_cmd cmd)
{
   if (!t->valid) {
      add(w, ctx, l, component, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
      return;
   }
   uint32_t ndw;
   const uint32_t *dw = packet_dwords(ctx, t->seq, &ndw);
   struct g4val_rec_comp *c = add(w, ctx, l, component, 0, G4VAL_RV_INVALID, 0, t->seq);
   if (dw != NULL && c != NULL) {
      c->kind = G4VAL_RV_HASH;
      c->value = masked_blob(w, G4VAL_BLOB_DWORDS, cmd_group(ctx, cmd), dw, ndw);
   }
}

/* --- kernels: sampler slots they address ---------------------------------- */

/* Highest sampler index + 1 that the kernel's sampler SENDs name in their
 * immediate descriptor (Gen4: msg_target 123:120, descriptor 119:96 with
 * the sampler index in 11:8; src1 register file 43:42), 0 when it samples
 * nothing, SAMPLERS_UNKNOWN with an indirect descriptor.
 */
static uint32_t
kernel_samplers(struct g4val_record_writer *w, const uint8_t *k, uint32_t size,
                uint64_t hash)
{
   void *found = _mesa_hash_table_u64_search(w->kernel_samplers, hash);
   if (found != NULL)
      return (uint32_t)(uintptr_t)found - 1;
   uint32_t count = 0;
   for (uint32_t p = 0; p + 16 <= size; p += 16) {
      uint32_t insn[4];
      memcpy(insn, k + p, sizeof(insn));
      if ((insn[0] & 0x7f) != OPCODE_SEND)
         continue;
      if (((insn[3] >> 24) & 0xf) != SFID_SAMPLER)
         continue;
      if (((insn[1] >> 10) & 0x3) != REG_FILE_IMM) {
         count = SAMPLERS_UNKNOWN;
         break;
      }
      count = MAX2(count, ((insn[3] >> 8) & 0xf) + 1);
   }
   _mesa_hash_table_u64_insert(w->kernel_samplers, hash,
                               (void *)(uintptr_t)(count + 1));
   return count;
}

/* --- draws ------------------------------------------------------------ */

static const enum g4val_struct unit_struct[G4VAL_UNIT_COUNT] = {
   G4VAL_STRUCT_VS_STATE, G4VAL_STRUCT_GS_STATE, G4VAL_STRUCT_CLIP_STATE,
   G4VAL_STRUCT_SF_STATE, G4VAL_STRUCT_WM_STATE, G4VAL_STRUCT_COLOR_CALC_STATE,
};

static void
add_samplers(struct g4val_record_writer *w, struct g4val_ctx *ctx,
             struct comp_list *l, const struct g4val_draw *d, enum g4val_bt bt,
             const uint64_t *kernel_hash)
{
   const unsigned u = bt == G4VAL_BT_VS ? G4VAL_UNIT_VS : G4VAL_UNIT_WM;
   const uint32_t *unit = d->unit[u].dw;
   const struct g4val_ref *k = &d->kernel[u];
   if (unit == NULL || k->dw == NULL)
      return;
   const uint32_t component = bt == G4VAL_BT_VS ? G4VAL_RC_SAMPLER_VS : G4VAL_RC_SAMPLER_PS;
   const uint32_t seq = ctx->state.pp.seq;

   uint32_t count = kernel_samplers(w, (const uint8_t *)k->dw, k->size, kernel_hash[u]);
   if (count == SAMPLERS_UNKNOWN)
      count = d->sampler_count[bt];
   if (count == 0)
      return;
   const uint64_t table = g4val_get_addr(unit, bt == G4VAL_BT_VS ?
                                         F(VS_STATE, SAMPLER_POINTER) :
                                         F(WM_STATE, SAMPLER_POINTER));
   uint64_t off;
   const uint32_t tbo = g4val_capture_find_addr(ctx->cap, table, &off);
   if (tbo != G4VAL_NONE)
      mark_stream(w, ctx->cap, tbo);
   const struct g4val_field *bcp = F(SAMPLER_STATE, BORDER_COLOR_POINTER);
   const uint32_t border_dw =
      ctx->spec->struct_length[G4VAL_STRUCT_SAMPLER_BORDER_COLOR_STATE];
   for (uint32_t i = 0; i < count && i < G4VAL_MAX_SAMPLERS; i++) {
      struct g4val_rec_comp *c = add(w, ctx, l, component, i, G4VAL_RV_INVALID, 0, seq);
      const uint32_t *s = tbo == G4VAL_NONE ? NULL :
         g4val_capture_ptr(ctx->cap, tbo, off + 16ull * i, 16);
      if (s == NULL || c == NULL) {
         if (c != NULL && tbo != G4VAL_NONE)
            c->flags |= G4VAL_RC_F_UNSTORED;
         continue;
      }
      uint32_t canon[6];
      masked(w, struct_group(ctx, G4VAL_STRUCT_SAMPLER_STATE), s, 4, canon);
      uint64_t bh = 0;
      if (!g4val_get_bool(s, F(SAMPLER_STATE, DISABLE))) {
         uint64_t boff;
         const uint32_t bbo = g4val_capture_find_addr(ctx->cap, g4val_get_addr(s, bcp), &boff);
         const uint32_t *b = bbo == G4VAL_NONE ? NULL :
            g4val_capture_ptr(ctx->cap, bbo, boff, 4ull * border_dw);
         if (b != NULL)
            bh = masked_blob(w, G4VAL_BLOB_BORDER,
                             struct_group(ctx, G4VAL_STRUCT_SAMPLER_BORDER_COLOR_STATE),
                             b, border_dw);
         else
            bh = 2;    /* unresolved border colour */
      }
      canon[4] = (uint32_t)bh;
      canon[5] = (uint32_t)(bh >> 32);
      c->kind = G4VAL_RV_HASH;
      c->value = blob(w, G4VAL_BLOB_SAMPLER, canon, sizeof(canon));
   }
}

static void
add_bindings(struct g4val_record_writer *w, struct g4val_ctx *ctx,
             struct comp_list *l, const struct g4val_draw *d, enum g4val_bt bt)
{
   const unsigned u = bt == G4VAL_BT_VS ? G4VAL_UNIT_VS : G4VAL_UNIT_WM;
   const uint32_t *unit = d->unit[u].dw;
   if (unit == NULL)
      return;
   const uint32_t entries = (uint32_t)g4val_get(unit, bt == G4VAL_BT_VS ?
                                                F(VS_STATE, BT_ENTRY_COUNT) :
                                                F(WM_STATE, BT_ENTRY_COUNT));
   if (entries == 0)
      return;
   const uint32_t bt_comp = bt == G4VAL_BT_VS ? G4VAL_RC_BT_VS : G4VAL_RC_BT_PS;
   const uint32_t bo_comp = bt == G4VAL_BT_VS ? G4VAL_RC_SURFACE_BO_VS : G4VAL_RC_SURFACE_BO_PS;
   const uint32_t seq = ctx->state.btp.seq;
   if (d->surface_count[bt] == 0) {
      /* Binding table pointer missing or the table unreadable. */
      add(w, ctx, l, bt_comp, 0, G4VAL_RV_INVALID, 0, seq);
      return;
   }
   if (d->bt[bt].bo != G4VAL_NONE)
      mark_stream(w, ctx->cap, d->bt[bt].bo);
   const struct intel_group *ssg = struct_group(ctx, G4VAL_STRUCT_RENDER_SURFACE_STATE);
   const uint32_t ss_dw = ctx->spec->struct_length[G4VAL_STRUCT_RENDER_SURFACE_STATE];
   for (uint32_t i = 0; i < d->surface_count[bt]; i++) {
      const struct g4val_surface_use *su = &d->surfaces[bt][i];
      if (su->entry == 0) {
         add(w, ctx, l, bt_comp, i, G4VAL_RV_NULL, 0, seq);
         continue;
      }
      struct g4val_rec_comp *c = add(w, ctx, l, bt_comp, i, G4VAL_RV_INVALID, 0, seq);
      if (su->ss.dw == NULL || c == NULL)
         continue;
      c->kind = G4VAL_RV_HASH;
      c->value = masked_blob(w, G4VAL_BLOB_SURFACE, ssg, su->ss.dw, ss_dw);
      if (su->null)
         continue;
      struct g4val_rec_comp *m = add(w, ctx, l, bo_comp, i, G4VAL_RV_INVALID, 0, seq);
      set_ref(w, ctx, m, su->base.bo, su->base.offset, su->base.size, su->base.dw);
      if (m != NULL)
         m->flags |= G4VAL_RC_F_PARTIAL;   /* LOD-0 lower bound */
   }
}

/* Bytes of vertex buffer @i a draw reads from its start (stream objects
 * only, where the bytes are hashed): elements' end, times the vertices or
 * instances the draw fetches.  *@partial when the count is not known.
 */
static uint64_t
vb_extent(const struct g4val_ctx *ctx, const struct g4val_draw *d, unsigned i,
          bool *partial)
{
   const struct g4val_state *s = &ctx->state;
   const uint32_t *vb = s->vb_dw[i];
   const uint64_t pitch = g4val_get(vb, F(VERTEX_BUFFER_STATE, PITCH));
   const uint64_t max_index = g4val_get(vb, F(VERTEX_BUFFER_STATE, MAX_INDEX));
   const bool instanced = g4val_get(vb, F(VERTEX_BUFFER_STATE, ACCESS_TYPE)) != 0;
   uint64_t end = 0;
   for (uint32_t e = 0; e < s->ve_count; e++) {
      const uint32_t *ve = s->ve_dw + 2 * e;
      if (!g4val_get_bool(ve, F(VERTEX_ELEMENT_STATE, VALID)) ||
          g4val_get(ve, F(VERTEX_ELEMENT_STATE, VB_INDEX)) != i)
         continue;
      const uint32_t fmt = (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, SRC_FORMAT));
      uint32_t bytes = 16;
      if (fmt < ISL_NUM_FORMATS && isl_format_is_valid((enum isl_format)fmt))
         bytes = MAX2(isl_format_get_layout((enum isl_format)fmt)->bpb / 8, 1);
      end = MAX2(end, g4val_get(ve, F(VERTEX_ELEMENT_STATE, SRC_OFFSET)) + bytes);
   }
   *partial = false;
   if (pitch == 0)
      return end;
   uint64_t n;
   if (max_index > 0) {
      n = max_index + 1;
   } else if (!d->skipped && instanced) {
      const uint32_t *p = d->prim->dw;
      const uint64_t step = MAX2(g4val_get(vb, F(VERTEX_BUFFER_STATE, STEP_RATE)), 1);
      n = (g4val_get(p, F(3DPRIMITIVE, START_INSTANCE)) +
           g4val_get(p, F(3DPRIMITIVE, INSTANCE_COUNT)) + step - 1) / step;
   } else if (!d->skipped && g4val_get(d->prim->dw, F(3DPRIMITIVE, ACCESS_TYPE)) == 0) {
      const uint32_t *p = d->prim->dw;
      n = g4val_get(p, F(3DPRIMITIVE, START_VERTEX)) +
          g4val_get(p, F(3DPRIMITIVE, VERTEX_COUNT));
   } else {
      *partial = true;
      n = 1;
   }
   return n > 0 ? (n - 1) * pitch + end : end;
}

static void
add_vertex(struct g4val_record_writer *w, struct g4val_ctx *ctx,
           struct comp_list *l, const struct g4val_draw *d)
{
   const struct g4val_state *s = &ctx->state;
   if (!s->ve.valid) {
      add(w, ctx, l, G4VAL_RC_VE, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
   } else {
      struct g4val_rec_comp *c = add(w, ctx, l, G4VAL_RC_VE, 0, G4VAL_RV_HASH, 0, s->ve.seq);
      if (c != NULL)
         c->value = masked_blob(w, G4VAL_BLOB_DWORDS,
                                struct_group(ctx, G4VAL_STRUCT_VERTEX_ELEMENT_STATE),
                                s->ve_dw, 2 * s->ve_count);
   }

   for (unsigned i = 0; i < G4VAL_MAX_VB; i++) {
      if (!(d->vb_used & (1u << i)))
         continue;
      if (!s->vb[i].valid) {
         add(w, ctx, l, G4VAL_RC_VB, i, G4VAL_RV_INVALID, 0, G4VAL_NONE);
         continue;
      }
      struct g4val_rec_comp *c = add(w, ctx, l, G4VAL_RC_VB, i, G4VAL_RV_HASH, 0, s->vb[i].seq);
      if (c != NULL)
         c->value = masked_blob(w, G4VAL_BLOB_DWORDS,
                                struct_group(ctx, G4VAL_STRUCT_VERTEX_BUFFER_STATE),
                                s->vb_dw[i], 4);
      struct g4val_rec_comp *m = add(w, ctx, l, G4VAL_RC_VB_BO, i, G4VAL_RV_INVALID, 0, s->vb[i].seq);
      bool partial = false;
      const uint64_t ext = is_stream(w, ctx->cap, d->vb[i].bo) ?
                           vb_extent(ctx, d, i, &partial) : 0;
      set_ref(w, ctx, m, d->vb[i].bo, d->vb[i].offset, ext, NULL);
      if (m != NULL && partial)
         m->flags |= G4VAL_RC_F_PARTIAL;
   }

   const bool random = d->skipped ||
      g4val_get(d->prim->dw, F(3DPRIMITIVE, ACCESS_TYPE)) == 1;
   if (!random)
      return;
   if (!s->ib.valid) {
      add(w, ctx, l, G4VAL_RC_IB, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
      return;
   }
   const uint64_t start = g4val_get_addr(s->ib_dw, F(3DSTATE_INDEX_BUFFER, START));
   const uint64_t end = g4val_get_addr(s->ib_dw, F(3DSTATE_INDEX_BUFFER, END));
   uint32_t canon[4];
   masked(w, cmd_group(ctx, G4VAL_CMD_3DSTATE_INDEX_BUFFER), s->ib_dw, 3, canon);
   canon[3] = end >= start ? (uint32_t)(end - start) : UINT32_MAX;
   struct g4val_rec_comp *c = add(w, ctx, l, G4VAL_RC_IB, 0, G4VAL_RV_HASH, 0, s->ib.seq);
   if (c != NULL)
      c->value = blob(w, G4VAL_BLOB_DWORDS, canon, sizeof(canon));
   struct g4val_rec_comp *m = add(w, ctx, l, G4VAL_RC_IB_BO, 0, G4VAL_RV_INVALID, 0, s->ib.seq);
   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(ctx->cap, start, &off);
   set_ref(w, ctx, m, bo, off, end >= start ? end - start + 1 : 0, NULL);
}

static bool
uses_constant_color(const struct g4val_record_writer *w, const uint32_t *cc)
{
   for (unsigned i = 0; i < 4; i++) {
      switch (g4val_get(cc, &w->cc_factor[i])) {
      case 7:  /* CONST_COLOR */
      case 8:  /* CONST_ALPHA */
      case 23: /* INV_CONST_COLOR */
      case 24: /* INV_CONST_ALPHA */
         return true;
      default:
         break;
      }
   }
   return false;
}

static void
add_flush_bits(struct g4val_record_writer *w, struct g4val_ctx *ctx,
               struct comp_list *l)
{
   const struct g4val_state *s = &ctx->state;
   uint64_t bits = 0;
   if (s->render_flush_seq != w->last_render_flush)
      bits |= 1;
   if (s->last_tex_invalidate_seq != w->last_tex)
      bits |= 2;
   if (s->last_isc_invalidate_seq != w->last_isc)
      bits |= 4;
   if (s->sba.seq != w->last_sba)
      bits |= 8;
   w->last_render_flush = s->render_flush_seq;
   w->last_tex = s->last_tex_invalidate_seq;
   w->last_isc = s->last_isc_invalidate_seq;
   w->last_sba = s->sba.seq;
   struct g4val_rec_comp *c = add(w, ctx, l, G4VAL_RC_FLUSH_BITS, 0, G4VAL_RV_INLINE, bits, G4VAL_NONE);
   if (c != NULL)
      c->flags |= G4VAL_RC_F_INFO;
}

static void
emit_event(struct g4val_record_writer *w, struct g4val_ctx *ctx, uint32_t type,
           uint32_t ordinal, const struct g4val_packet *pkt,
           struct comp_list *l)
{
   const uint32_t n = util_dynarray_num_elements(&l->c, struct g4val_rec_comp);
   const struct g4val_rec_event_hdr h = {
      .type = type,
      .ordinal = ordinal,
      .site = pkt != NULL ? site_index(w, ctx->cap, pkt->site) : G4VAL_NONE,
      .comp_count = n,
      .seq = pkt != NULL ? pkt->seq : G4VAL_NONE,
      .bo = pkt != NULL ? pkt->bo_index : G4VAL_NONE,
      .offset = pkt != NULL ? pkt->offset : 0,
      .sba_seq = ctx->state.sba.valid ? ctx->state.sba.seq : G4VAL_NONE,
   };
   struct util_dynarray p;
   util_dynarray_init(&p, NULL);
   put_bytes(&p, &h, sizeof(h));
   put_bytes(&p, l->c.data, l->c.size);
   put_chunk(&w->events, TAG_EVNT, p.data, p.size);
   util_dynarray_fini(&p);
   w->event_count++;
}

int
g4val_record_exec_begin(struct g4val_ctx *ctx)
{
   struct g4val_record_writer *w = ctx->v->record;
   if (w == NULL)
      return G4VAL_ERR_INVALID;
   util_dynarray_clear(&w->defs);
   util_dynarray_clear(&w->events);
   util_dynarray_clear(&w->draw_seqs);
   w->event_count = 0;
   w->other_events = 0;
   ralloc_free(w->stream);
   w->stream_count = ctx->cap->bo_count;
   w->stream = rzalloc_array(w, bool, MAX2(w->stream_count, 1));
   if (w->stream == NULL)
      w->stream_count = 0;
   w->last_render_flush = w->last_tex = w->last_isc = w->last_sba = G4VAL_NONE;
   w->in_exec = true;
   return G4VAL_OK;
}

int
g4val_record_draw(struct g4val_ctx *ctx, const struct g4val_draw *d)
{
   struct g4val_record_writer *w = ctx->v->record;
   if (w == NULL || !w->in_exec)
      return G4VAL_ERR_INVALID;
   const struct g4val_state *s = &ctx->state;
   const struct g4val_capture *cap = ctx->cap;

   /* Objects the state of this draw lives in. */
   if (s->sba.valid && s->surface_bo != G4VAL_NONE)
      mark_stream(w, cap, s->surface_bo);
   for (unsigned u = 0; u < G4VAL_UNIT_COUNT; u++) {
      if (d->unit[u].bo != G4VAL_NONE)
         mark_stream(w, cap, d->unit[u].bo);
   }
   if (d->curbe.bo != G4VAL_NONE)
      mark_stream(w, cap, d->curbe.bo);

   struct comp_list l;
   util_dynarray_init(&l.c, NULL);

   /* 3DPRIMITIVE (after host patching) */
   if (d->skipped) {
      add(w, ctx, &l, G4VAL_RC_PRIM, 0, G4VAL_RV_ABSENT, 0, G4VAL_NONE);
   } else {
      struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_PRIM, 0, G4VAL_RV_HASH, 0, d->prim->seq);
      if (c != NULL)
         c->value = masked_blob(w, G4VAL_BLOB_DWORDS, cmd_group(ctx, G4VAL_CMD_3DPRIMITIVE),
                                d->prim->dw, d->prim->ndw);
   }

   add(w, ctx, &l, G4VAL_RC_SELECT, 0, s->select.valid ? G4VAL_RV_INLINE : G4VAL_RV_INVALID,
       s->select.valid ? s->select_value : 0, s->select.valid ? s->select.seq : G4VAL_NONE);
   add_tracked_cmd(w, ctx, &l, G4VAL_RC_SIP, &s->sip, G4VAL_CMD_STATE_SIP);
   add_tracked_cmd(w, ctx, &l, G4VAL_RC_AA_LINE, &s->aa_line, G4VAL_CMD_3DSTATE_AA_LINE_PARAMETERS);
   add_tracked_cmd(w, ctx, &l, G4VAL_RC_POLY_STIPPLE_OFFSET, &s->poly_stipple_offset,
                   G4VAL_CMD_3DSTATE_POLY_STIPPLE_OFFSET);
   add_tracked_cmd(w, ctx, &l, G4VAL_RC_VF_STATISTICS, &s->vf_statistics,
                   G4VAL_CMD_3DSTATE_VF_STATISTICS);

   /* URB layout */
   if (s->urb_fence.valid && s->cs_urb.valid) {
      uint32_t ndw_f, ndw_c;
      const uint32_t *f = packet_dwords(ctx, s->urb_fence.seq, &ndw_f);
      const uint32_t *cs = packet_dwords(ctx, s->cs_urb.seq, &ndw_c);
      struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_URB, 0, G4VAL_RV_INVALID, 0,
                                     s->urb_fence.seq);
      if (f != NULL && cs != NULL && ndw_f == 3 && ndw_c == 2 && c != NULL) {
         uint32_t canon[5];
         masked(w, cmd_group(ctx, G4VAL_CMD_URB_FENCE), f, 3, canon);
         masked(w, cmd_group(ctx, G4VAL_CMD_CS_URB_STATE), cs, 2, canon + 3);
         c->kind = G4VAL_RV_HASH;
         c->value = blob(w, G4VAL_BLOB_DWORDS, canon, sizeof(canon));
      }
   } else {
      add(w, ctx, &l, G4VAL_RC_URB, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
   }

   /* CURBE.  A URB_FENCE moves the CURBE's URB section, and the constants
    * the CS loaded before it are not read again (docs/research/07 A3):
    * without a CONSTANT_BUFFER after the last URB_FENCE no CURBE is in
    * force, whatever the tracker remembers.
    */
   if (s->curbe.valid && s->urb_fence.valid && s->curbe_since_fence == G4VAL_NONE) {
      add(w, ctx, &l, G4VAL_RC_CURBE, 0, G4VAL_RV_INVALID, 0, s->curbe.seq);
   } else if (!s->curbe.valid) {
      add(w, ctx, &l, G4VAL_RC_CURBE, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
   } else if (!s->curbe_valid) {
      add(w, ctx, &l, G4VAL_RC_CURBE, 0, G4VAL_RV_NULL, 0, s->curbe.seq);
   } else {
      struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_CURBE, 0, G4VAL_RV_INVALID, 0,
                                     s->curbe.seq);
      if (c != NULL && d->curbe.dw != NULL) {
         c->kind = G4VAL_RV_HASH;
         c->value = blob(w, G4VAL_BLOB_CURBE, d->curbe.dw, d->curbe.size);
      } else if (c != NULL && d->curbe.bo != G4VAL_NONE) {
         c->flags |= G4VAL_RC_F_UNSTORED;
      }
   }

   /* Units, their kernels, scratch */
   uint64_t kernel_hash[G4VAL_STAGE_COUNT] = { 0 };
   for (unsigned u = 0; u < G4VAL_UNIT_COUNT; u++) {
      const uint32_t comp = G4VAL_RC_UNIT_VS + u;
      if (!s->pp.valid) {
         add(w, ctx, &l, comp, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
         continue;
      }
      if (!d->unit_enabled[u]) {
         add(w, ctx, &l, comp, 0, G4VAL_RV_NULL, 0, s->pp.seq);
         continue;
      }
      const uint32_t *dw = d->unit[u].dw;
      struct g4val_rec_comp *c = add(w, ctx, &l, comp, 0, G4VAL_RV_INVALID, 0, s->pp.seq);
      if (dw == NULL || c == NULL)
         continue;
      c->kind = G4VAL_RV_HASH;
      c->value = masked_blob(w, G4VAL_BLOB_UNIT, struct_group(ctx, unit_struct[u]), dw,
                             ctx->spec->struct_length[unit_struct[u]]);
      if (u >= G4VAL_STAGE_COUNT)
         continue;
      bool runs = true;
      if (u == G4VAL_UNIT_VS)
         runs = g4val_get_bool(dw, F(VS_STATE, ENABLE));
      else if (u == G4VAL_UNIT_WM)
         runs = g4val_get_bool(dw, F(WM_STATE, THREAD_DISPATCH));
      if (runs) {
         const struct g4val_ref *k = &d->kernel[u];
         struct g4val_rec_comp *kc = add(w, ctx, &l, G4VAL_RC_KERNEL, u, G4VAL_RV_INVALID, 0,
                                         s->pp.seq);
         if (kc != NULL && k->dw != NULL) {
            kc->kind = G4VAL_RV_HASH;
            kc->value = kernel_hash[u] = blob(w, G4VAL_BLOB_KERNEL, k->dw, k->size);
         } else if (kc != NULL && k->bo != G4VAL_NONE) {
            kc->flags |= G4VAL_RC_F_UNSTORED;
         }
      }
      if (d->scratch[u].addr != 0) {
         struct g4val_rec_comp *sc = add(w, ctx, &l, G4VAL_RC_SCRATCH, u, G4VAL_RV_INVALID, 0,
                                         s->pp.seq);
         set_ref(w, ctx, sc, d->scratch[u].bo, d->scratch[u].offset, 0, NULL);
      }
   }

   add_samplers(w, ctx, &l, d, G4VAL_BT_VS, kernel_hash);
   add_samplers(w, ctx, &l, d, G4VAL_BT_PS, kernel_hash);

   /* Viewports */
   const struct {
      uint32_t comp;
      unsigned unit;
      const struct g4val_ref *ref;
      enum g4val_struct st;
   } vps[] = {
      { G4VAL_RC_SF_VIEWPORT, G4VAL_UNIT_SF, &d->sf_vp, G4VAL_STRUCT_SF_VIEWPORT },
      { G4VAL_RC_CLIP_VIEWPORT, G4VAL_UNIT_CLIP, &d->clip_vp, G4VAL_STRUCT_CLIP_VIEWPORT },
      { G4VAL_RC_CC_VIEWPORT, G4VAL_UNIT_CC, &d->cc_vp, G4VAL_STRUCT_CC_VIEWPORT },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(vps); i++) {
      if (d->unit[vps[i].unit].dw == NULL || !d->unit_enabled[vps[i].unit])
         continue;
      struct g4val_rec_comp *c = add(w, ctx, &l, vps[i].comp, 0, G4VAL_RV_INVALID, 0, s->pp.seq);
      if (c != NULL && vps[i].ref->dw != NULL) {
         c->kind = G4VAL_RV_HASH;
         c->value = masked_blob(w, G4VAL_BLOB_VIEWPORT, struct_group(ctx, vps[i].st),
                                vps[i].ref->dw, ctx->spec->struct_length[vps[i].st]);
      }
   }

   add_bindings(w, ctx, &l, d, G4VAL_BT_VS);
   add_bindings(w, ctx, &l, d, G4VAL_BT_PS);

   /* Non-pipelined state, as far as the hardware reads it */
   const uint32_t *cc = d->unit[G4VAL_UNIT_CC].dw;
   if (cc != NULL && uses_constant_color(w, cc)) {
      if (s->constant_color.valid) {
         struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_CONSTANT_COLOR, 0, G4VAL_RV_HASH, 0,
                                        s->constant_color.seq);
         if (c != NULL)
            c->value = blob(w, G4VAL_BLOB_DWORDS, s->constant_color_dw,
                            sizeof(s->constant_color_dw));
      } else {
         add(w, ctx, &l, G4VAL_RC_CONSTANT_COLOR, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
      }
   }
   const uint32_t *wm = d->unit[G4VAL_UNIT_WM].dw;
   if (wm != NULL && g4val_get_bool(wm, F(WM_STATE, GLOBAL_DEPTH_OFFSET))) {
      add(w, ctx, &l, G4VAL_RC_DEPTH_CLAMP, 0,
          s->depth_offset_clamp.valid ? G4VAL_RV_INLINE : G4VAL_RV_INVALID,
          s->depth_offset_clamp.valid ? s->depth_offset_clamp_dw : 0,
          s->depth_offset_clamp.valid ? s->depth_offset_clamp.seq : G4VAL_NONE);
   }

   if (s->depth.valid) {
      struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_DEPTH_BUFFER, 0, G4VAL_RV_HASH, 0,
                                     s->depth.seq);
      if (c != NULL)
         c->value = masked_blob(w, G4VAL_BLOB_DWORDS, cmd_group(ctx, G4VAL_CMD_3DSTATE_DEPTH_BUFFER),
                                s->depth_dw, 6);
      if (g4val_get(s->depth_dw, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE)) != SURFTYPE_NULL) {
         struct g4val_rec_comp *m = add(w, ctx, &l, G4VAL_RC_DEPTH_BO, 0, G4VAL_RV_INVALID, 0,
                                        s->depth.seq);
         set_ref(w, ctx, m, d->depth.bo, d->depth.offset, d->depth.size, d->depth.dw);
         if (m != NULL)
            m->flags |= G4VAL_RC_F_PARTIAL;
      }
   } else {
      add(w, ctx, &l, G4VAL_RC_DEPTH_BUFFER, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
   }
   if (s->rect.valid) {
      struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_DRAWING_RECT, 0, G4VAL_RV_HASH, 0,
                                     s->rect.seq);
      if (c != NULL)
         c->value = masked_blob(w, G4VAL_BLOB_DWORDS,
                                cmd_group(ctx, G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE),
                                s->rect_dw, 4);
   } else {
      add(w, ctx, &l, G4VAL_RC_DRAWING_RECT, 0, G4VAL_RV_INVALID, 0, G4VAL_NONE);
   }

   add_vertex(w, ctx, &l, d);
   add_flush_bits(w, ctx, &l);

   emit_event(w, ctx, G4VAL_REC_DRAW, d->ordinal, d->prim, &l);
   util_dynarray_fini(&l.c);

   const uint32_t seq = d->skipped ? (d->prim->seq == G4VAL_NONE ? ctx->state.packets : d->prim->seq)
                                   : d->prim->seq;
   util_dynarray_append(&w->draw_seqs, seq);
   return G4VAL_OK;
}

int
g4val_record_blt(struct g4val_ctx *ctx, const struct g4val_blt *blt)
{
   struct g4val_record_writer *w = ctx->v->record;
   if (w == NULL || !w->in_exec)
      return G4VAL_ERR_INVALID;
   struct comp_list l;
   util_dynarray_init(&l.c, NULL);
   const struct g4val_packet *pkt = blt->pkt;
   struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_BLT_OP, 0, G4VAL_RV_HASH, 0, pkt->seq);
   if (c != NULL)
      c->value = masked_blob(w, G4VAL_BLOB_DWORDS, cmd_group(ctx, blt->cmd), pkt->dw, pkt->ndw);
   c = add(w, ctx, &l, G4VAL_RC_BLT_DST, 0, G4VAL_RV_INVALID, 0, pkt->seq);
   set_ref(w, ctx, c, blt->dst.bo, blt->dst.offset, blt->dst.size, blt->dst.dw);
   if (blt->cmd == G4VAL_CMD_XY_SRC_COPY_BLT) {
      c = add(w, ctx, &l, G4VAL_RC_BLT_SRC, 0, G4VAL_RV_INVALID, 0, pkt->seq);
      set_ref(w, ctx, c, blt->src.bo, blt->src.offset, blt->src.size, blt->src.dw);
   }
   add_flush_bits(w, ctx, &l);
   emit_event(w, ctx, G4VAL_REC_BLT, w->other_events++, pkt, &l);
   util_dynarray_fini(&l.c);
   return G4VAL_OK;
}

int
g4val_record_postsync(struct g4val_ctx *ctx, const struct g4val_packet *pc)
{
   struct g4val_record_writer *w = ctx->v->record;
   if (w == NULL || !w->in_exec)
      return G4VAL_ERR_INVALID;
   struct comp_list l;
   util_dynarray_init(&l.c, NULL);
   struct g4val_rec_comp *c = add(w, ctx, &l, G4VAL_RC_POSTSYNC_OP, 0, G4VAL_RV_HASH, 0, pc->seq);
   if (c != NULL)
      c->value = masked_blob(w, G4VAL_BLOB_DWORDS, cmd_group(ctx, G4VAL_CMD_PIPE_CONTROL),
                             pc->dw, pc->ndw);
   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(ctx->cap,
                                               g4val_get_addr(pc->dw, F(PIPE_CONTROL, ADDRESS)),
                                               &off);
   c = add(w, ctx, &l, G4VAL_RC_POSTSYNC_DST, 0, G4VAL_RV_INVALID, 0, pc->seq);
   set_ref(w, ctx, c, bo, off, 8, NULL);
   add_flush_bits(w, ctx, &l);
   emit_event(w, ctx, G4VAL_REC_POSTSYNC, w->other_events++, pc, &l);
   util_dynarray_fini(&l.c);
   return G4VAL_OK;
}

int
g4val_record_exec_end(struct g4val_ctx *ctx)
{
   struct g4val_record_writer *w = ctx->v->record;
   if (w == NULL || !w->in_exec)
      return G4VAL_ERR_INVALID;
   w->in_exec = false;
   const struct g4val_rec_exec e = {
      .stream = ctx->cap->stream,
      .seq = ctx->cap->seq,
      .flags = ctx->walk_complete ? G4VAL_REC_EXEC_WALK_COMPLETE : 0,
      .event_count = w->event_count,
      .exec_flags = ctx->cap->exec_flags,
      .packets = ctx->state.packets,
      .draws = ctx->state.draws,
      .bo_count = ctx->cap->bo_count,
   };
   struct util_dynarray b;
   util_dynarray_init(&b, NULL);
   put_chunk(&b, TAG_EXEC, &e, sizeof(e));
   write_out(w, b.data, b.size);
   write_out(w, w->defs.data, w->defs.size);
   write_out(w, w->events.data, w->events.size);
   util_dynarray_clear(&b);
   put_chunk(&b, TAG_END, NULL, 0);
   write_out(w, b.data, b.size);
   util_dynarray_fini(&b);
   util_dynarray_clear(&w->defs);
   util_dynarray_clear(&w->events);
   return w->error ? G4VAL_ERR_IO : G4VAL_OK;
}

/* ------------------------------------------------------------------------
 * Reader
 * ------------------------------------------------------------------------ */

struct reader {
   const uint8_t *p, *end;
};

static bool
rd(struct reader *r, void *out, size_t n)
{
   if ((size_t)(r->end - r->p) < n)
      return false;
   memcpy(out, r->p, n);
   r->p += n;
   return true;
}

int
g4val_record_read_mem(const void *data, size_t size, void *mem_ctx,
                      struct g4val_rec_file **out)
{
   *out = NULL;
   const uint8_t *base = data;
   if (size < 16 || memcmp(base, G4VAL_RECORD_MAGIC, strlen(G4VAL_RECORD_MAGIC)) != 0)
      return G4VAL_ERR_FORMAT;
   uint32_t version;
   memcpy(&version, base + 8, 4);
   if (version != G4VAL_RECORD_VERSION)
      return G4VAL_ERR_UNSUPPORTED;

   struct g4val_rec_file *f = rzalloc(mem_ctx, struct g4val_rec_file);
   if (f == NULL)
      return G4VAL_ERR_NOMEM;
   f->version = version;
   f->debug = "";
   f->blobs = _mesa_hash_table_u64_create(f);
   /* The blobs point into a copy of the file. */
   uint8_t *copy = ralloc_size(f, MAX2(size, 1));
   if (copy == NULL || f->blobs == NULL) {
      ralloc_free(f);
      return G4VAL_ERR_NOMEM;
   }
   memcpy(copy, data, size);

   struct util_dynarray execs, events, names, sites;
   util_dynarray_init(&execs, f);
   util_dynarray_init(&events, f);
   util_dynarray_init(&names, f);
   util_dynarray_init(&sites, f);
   bool in_exec = false;
   struct g4val_rec_execbuf cur;
   memset(&cur, 0, sizeof(cur));
   int ret = G4VAL_OK;

   struct reader r = { copy + 16, copy + size };
   while (r.p < r.end) {
      uint32_t tag, flags;
      uint64_t len;
      if (!rd(&r, &tag, 4) || !rd(&r, &flags, 4) || !rd(&r, &len, 8) ||
          len > (uint64_t)(r.end - r.p)) {
         ret = G4VAL_ERR_FORMAT;
         break;
      }
      const uint8_t *payload = r.p;
      const uint64_t padded = (len + 7) & ~7ull;
      r.p += MIN2(padded, (uint64_t)(r.end - r.p));
      struct reader c = { payload, payload + len };

      if (tag == TAG_HEAD) {
         uint32_t pci, rsv, dlen;
         if (!rd(&c, &pci, 4) || !rd(&c, &rsv, 4) || !rd(&c, &f->seed, 8) ||
             !rd(&c, &dlen, 4) || dlen > (size_t)(c.end - c.p)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         f->pci_id = pci;
         f->debug = ralloc_strndup(f, (const char *)c.p, dlen);
      } else if (tag == TAG_BLOB) {
         struct g4val_rec_blob_info *b = rzalloc(f, struct g4val_rec_blob_info);
         uint32_t codec, raw, stored;
         if (b == NULL || !rd(&c, &b->hash, 8) || !rd(&c, &b->kind, 4) ||
             !rd(&c, &codec, 4) || !rd(&c, &raw, 4) || !rd(&c, &stored, 4) ||
             stored > (size_t)(c.end - c.p)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         if (codec != 0) {
            ret = G4VAL_ERR_UNSUPPORTED;
            break;
         }
         b->len = raw;
         b->data = c.p;
         _mesa_hash_table_u64_insert(f->blobs, b->hash, b);
      } else if (tag == TAG_NAME) {
         struct g4val_rec_name n;
         uint32_t rsv;
         if (!rd(&c, &n.name, 4) || !rd(&c, &n.tiling, 4) || !rd(&c, &n.stride, 4) ||
             !rd(&c, &rsv, 4) || !rd(&c, &n.size, 8) || !rd(&c, &n.content, 8)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         const uint32_t have = util_dynarray_num_elements(&names, struct g4val_rec_name);
         if (n.name >= have) {
            const uint32_t grow = n.name + 1 - have;
            struct g4val_rec_name *g = util_dynarray_grow(&names, struct g4val_rec_name, grow);
            if (g == NULL) {
               ret = G4VAL_ERR_NOMEM;
               break;
            }
            memset(g, 0, sizeof(*g) * grow);
         }
         *util_dynarray_element(&names, struct g4val_rec_name, n.name) = n;
      } else if (tag == TAG_SITE) {
         uint32_t index, line, flen, glen;
         if (!rd(&c, &index, 4) || !rd(&c, &line, 4) || !rd(&c, &flen, 4) ||
             !rd(&c, &glen, 4) || (uint64_t)flen + glen > (size_t)(c.end - c.p)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         const uint32_t have = util_dynarray_num_elements(&sites, struct g4val_rec_site);
         if (index >= have) {
            const uint32_t grow = index + 1 - have;
            struct g4val_rec_site *g = util_dynarray_grow(&sites, struct g4val_rec_site, grow);
            if (g == NULL) {
               ret = G4VAL_ERR_NOMEM;
               break;
            }
            memset(g, 0, sizeof(*g) * grow);
         }
         struct g4val_rec_site *s = util_dynarray_element(&sites, struct g4val_rec_site, index);
         s->file = ralloc_strndup(f, (const char *)c.p, flen);
         s->func = ralloc_strndup(f, (const char *)c.p + flen, glen);
         s->line = line;
      } else if (tag == TAG_EXEC) {
         if (in_exec || len < sizeof(cur.hdr)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         memset(&cur, 0, sizeof(cur));
         memcpy(&cur.hdr, payload, sizeof(cur.hdr));
         util_dynarray_clear(&events);
         in_exec = true;
      } else if (tag == TAG_EVNT) {
         struct g4val_rec_event ev;
         if (!in_exec || !rd(&c, &ev.hdr, sizeof(ev.hdr)) ||
             (uint64_t)ev.hdr.comp_count * sizeof(struct g4val_rec_comp) >
                (size_t)(c.end - c.p)) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         /* Copy: the payload is only 8-byte aligned by the framing, which
          * suffices, but a copy keeps the reader independent of it.
          */
         struct g4val_rec_comp *comps =
            ralloc_array(f, struct g4val_rec_comp, MAX2(ev.hdr.comp_count, 1));
         if (comps == NULL) {
            ret = G4VAL_ERR_NOMEM;
            break;
         }
         memcpy(comps, c.p, sizeof(*comps) * ev.hdr.comp_count);
         ev.comps = comps;
         util_dynarray_append(&events, ev);
         if (ev.hdr.type == G4VAL_REC_DRAW)
            f->draws++;
         else if (ev.hdr.type == G4VAL_REC_BLT)
            f->blts++;
         else if (ev.hdr.type == G4VAL_REC_POSTSYNC)
            f->postsyncs++;
      } else if (tag == TAG_END) {
         if (!in_exec) {
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         cur.event_count = util_dynarray_num_elements(&events, struct g4val_rec_event);
         struct g4val_rec_event *evs =
            ralloc_array(f, struct g4val_rec_event, MAX2(cur.event_count, 1));
         if (evs == NULL) {
            ret = G4VAL_ERR_NOMEM;
            break;
         }
         memcpy(evs, events.data, sizeof(*evs) * cur.event_count);
         cur.events = evs;
         util_dynarray_append(&execs, cur);
         in_exec = false;
      }
      /* Unknown tags are skipped. */
   }
   if (ret == G4VAL_OK && in_exec)
      ret = G4VAL_ERR_FORMAT;   /* truncated: EXEC without END_ */
   if (ret != G4VAL_OK) {
      ralloc_free(f);
      return ret;
   }
   f->exec_count = util_dynarray_num_elements(&execs, struct g4val_rec_execbuf);
   f->execs = execs.data;
   f->name_count = util_dynarray_num_elements(&names, struct g4val_rec_name);
   f->names = names.data;
   f->site_count = util_dynarray_num_elements(&sites, struct g4val_rec_site);
   f->sites = sites.data;
   *out = f;
   return G4VAL_OK;
}

int
g4val_record_read_file(const char *path, void *mem_ctx, struct g4val_rec_file **out)
{
   *out = NULL;
   FILE *fp = fopen(path, "rb");
   if (fp == NULL)
      return G4VAL_ERR_IO;
   void *tmp = ralloc_context(NULL);
   struct util_dynarray buf;
   util_dynarray_init(&buf, tmp);
   uint8_t chunk[65536];
   size_t n;
   while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0)
      put_bytes(&buf, chunk, n);
   const bool err = ferror(fp) != 0;
   fclose(fp);
   int ret = err ? G4VAL_ERR_IO : g4val_record_read_mem(buf.data, buf.size, mem_ctx, out);
   if (ret == G4VAL_OK)
      (*out)->path = ralloc_strdup(*out, path);
   ralloc_free(tmp);
   return ret;
}

const struct g4val_rec_blob_info *
g4val_rec_blob(const struct g4val_rec_file *f, uint64_t hash)
{
   return _mesa_hash_table_u64_search(f->blobs, hash);
}

const struct g4val_rec_name *
g4val_rec_name_get(const struct g4val_rec_file *f, uint32_t name)
{
   return name < f->name_count ? &f->names[name] : NULL;
}
