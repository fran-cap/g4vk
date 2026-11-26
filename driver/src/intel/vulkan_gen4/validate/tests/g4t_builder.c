/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Test builder and the golden execbuf (g4t_builder.h).
 * Compiled with -DGFX_VERx10=45: commands and states are packed with
 * genxml/genX_pack.h exactly as the driver packs them (genX_emit.h).
 */

#include "g4t_builder.h"

#include <stdlib.h>
#include <string.h>

#include "drm-uapi/i915_drm.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"

#define G4T_PCI_ID 0x2a42

/* ------------------------------------------------------------------------
 * Generic builder
 * ------------------------------------------------------------------------ */

struct g4t_object {
   uint64_t gtt;
   uint32_t size;
   uint8_t *map;
   uint8_t role, tiling;
   uint32_t stride;
   bool write;
   struct util_dynarray relocs;     /* struct g4val_reloc */
};

struct g4t_builder {
   void *mem_ctx;
   uint64_t gtt_base, gtt_stride;
   struct g4t_object obj[G4T_MAX_OBJS];
   uint32_t obj_count;
   uint32_t batch, state;
   uint32_t batch_used, state_used;
   bool annotate;
   struct util_dynarray packets;    /* struct g4val_ann_packet */
   struct util_dynarray allocs;     /* struct g4val_ann_alloc */
   struct util_dynarray kernels;    /* struct g4val_ann_kernel */
   struct util_dynarray draws;      /* struct g4val_ann_draw */
   bool fail;
};

/* Room kept at the end of the batch for MI_BATCH_BUFFER_END + padding. */
#define G4T_BATCH_RESERVED 8

static bool
push(struct util_dynarray *a, const void *elem, size_t size)
{
   void *dst = util_dynarray_grow_bytes(a, 1, size);
   if (dst == NULL)
      return false;
   memcpy(dst, elem, size);
   return true;
}

struct g4t_builder *
g4t_builder_create(void *mem_ctx, uint64_t gtt_base, uint64_t gtt_stride)
{
   struct g4t_builder *b = rzalloc(mem_ctx, struct g4t_builder);
   if (b == NULL)
      return NULL;
   b->mem_ctx = b;
   b->gtt_base = gtt_base ? gtt_base : 0x00100000;
   b->gtt_stride = gtt_stride ? gtt_stride : 0x00100000;
   b->batch = b->state = G4VAL_NONE;
   util_dynarray_init(&b->packets, b);
   util_dynarray_init(&b->allocs, b);
   util_dynarray_init(&b->kernels, b);
   util_dynarray_init(&b->draws, b);
   return b;
}

uint32_t
g4t_builder_obj(struct g4t_builder *b, uint32_t size, uint8_t role,
                uint8_t tiling, uint32_t stride, bool write)
{
   if (b->obj_count >= G4T_MAX_OBJS) {
      b->fail = true;
      return G4VAL_NONE;
   }
   const uint32_t i = b->obj_count++;
   struct g4t_object *o = &b->obj[i];
   o->gtt = b->gtt_base + i * b->gtt_stride;
   o->size = size;
   o->map = rzalloc_size(b, size);
   o->role = role;
   o->tiling = tiling;
   o->stride = stride;
   o->write = write;
   util_dynarray_init(&o->relocs, b);
   if (o->map == NULL)
      b->fail = true;
   return i;
}

uint8_t *
g4t_builder_map(struct g4t_builder *b, uint32_t obj)
{
   return obj < b->obj_count ? b->obj[obj].map : NULL;
}

void
g4t_builder_set_batch(struct g4t_builder *b, uint32_t obj)
{
   b->batch = obj;
   b->batch_used = 0;
}

void
g4t_builder_set_state(struct g4t_builder *b, uint32_t obj, uint32_t first_offset)
{
   b->state = obj;
   b->state_used = first_offset;
}

void
g4t_builder_annotate(struct g4t_builder *b, bool on)
{
   b->annotate = on;
}

static const struct g4val_site *
make_site(struct g4t_builder *b, const char *file, const char *func,
          uint32_t line)
{
   struct g4val_site *s = ralloc(b, struct g4val_site);
   if (s == NULL) {
      b->fail = true;
      return NULL;
   }
   const char *base = strrchr(file, '/');
   s->file = base ? base + 1 : file;
   s->func = func;
   s->line = line;
   return s;
}

uint32_t *
g4t_builder_emit(struct g4t_builder *b, uint32_t dwords, const char *file,
                 const char *func, uint32_t line)
{
   if (b->batch == G4VAL_NONE) {
      b->fail = true;
      return NULL;
   }
   struct g4t_object *o = &b->obj[b->batch];
   if (b->batch_used + dwords * 4 + G4T_BATCH_RESERVED > o->size) {
      b->fail = true;
      return NULL;
   }
   uint32_t *dw = (uint32_t *)(o->map + b->batch_used);
   if (b->annotate) {
      const struct g4val_ann_packet p = {
         .handle = b->batch + 1,
         .offset = b->batch_used,
         .dwords = dwords,
         .site = make_site(b, file, func, line),
      };
      if (!push(&b->packets, &p, sizeof(p)))
         b->fail = true;
   }
   b->batch_used += dwords * 4;
   return dw;
}

void *
g4t_builder_state(struct g4t_builder *b, uint32_t size, uint32_t align,
                  uint32_t *offset, const char *file, const char *func,
                  uint32_t line)
{
   if (b->state == G4VAL_NONE) {
      b->fail = true;
      return NULL;
   }
   struct g4t_object *o = &b->obj[b->state];
   const uint32_t a = MAX2(align, 1);
   const uint32_t off = (b->state_used + a - 1) / a * a;
   if (off + size > o->size) {
      b->fail = true;
      return NULL;
   }
   if (b->annotate) {
      const struct g4val_ann_alloc a = {
         .handle = b->state + 1,
         .offset = off,
         .size = size,
         .align = align,
         .site = make_site(b, file, func, line),
      };
      if (!push(&b->allocs, &a, sizeof(a)))
         b->fail = true;
   }
   b->state_used = off + size;
   *offset = off;
   return o->map + off;
}

uint64_t
g4t_builder_reloc(struct g4t_builder *b, void *location, uint32_t target,
                  uint32_t delta, bool write)
{
   if (target >= b->obj_count) {
      b->fail = true;
      return delta;
   }
   const uint8_t *loc = location;
   for (uint32_t i = 0; i < b->obj_count; i++) {
      struct g4t_object *o = &b->obj[i];
      if (loc < o->map || loc >= o->map + o->size)
         continue;
      const struct g4val_reloc r = {
         .offset = (uint32_t)(loc - o->map),
         .delta = delta,
         .target_index = target,
         .presumed_in = b->obj[target].gtt,
         .applied = false,
      };
      if (!push(&o->relocs, &r, sizeof(r)))
         b->fail = true;
      if (write)
         b->obj[target].write = true;
      return b->obj[target].gtt + delta;
   }
   b->fail = true;   /* location outside every object */
   return b->obj[target].gtt + delta;
}

uint32_t
g4t_builder_batch_used(const struct g4t_builder *b)
{
   return b->batch_used;
}

uint32_t
g4t_builder_state_used(const struct g4t_builder *b)
{
   return b->state_used;
}

void
g4t_builder_kernel(struct g4t_builder *b, uint32_t obj, uint32_t offset,
                   uint32_t size, uint8_t stage)
{
   if (!b->annotate)
      return;
   const struct g4val_ann_kernel k = {
      .handle = obj + 1, .offset = offset, .size = size, .stage = stage,
   };
   if (!push(&b->kernels, &k, sizeof(k)))
      b->fail = true;
}

void
g4t_builder_draw(struct g4t_builder *b, uint32_t prim_offset, uint8_t rt_count,
                 const struct g4val_ann_pair *pairs, uint16_t pair_count)
{
   if (!b->annotate)
      return;
   struct g4val_ann_pair *copy = NULL;
   if (pair_count > 0) {
      copy = ralloc_array(b, struct g4val_ann_pair, pair_count);
      if (copy == NULL) {
         b->fail = true;
         return;
      }
      memcpy(copy, pairs, sizeof(*copy) * pair_count);
   }
   const struct g4val_ann_draw d = {
      .handle = b->batch + 1,
      .offset = prim_offset,
      .rt_count = rt_count,
      .pair_count = pair_count,
      .pairs = copy,
   };
   if (!push(&b->draws, &d, sizeof(d)))
      b->fail = true;
}

struct g4val_capture *
g4t_builder_finish(struct g4t_builder *b, void *mem_ctx, uint64_t stream,
                   uint64_t seq)
{
   if (b->batch == G4VAL_NONE || b->batch != 0)
      b->fail = true;   /* BATCH_FIRST: the batch is object 0 */
   if (b->fail)
      return NULL;

   while (b->batch_used % 8)
      b->batch_used += 4;     /* MI_NOOP (the map is zero-filled) */

   struct g4val_capture *cap = g4val_capture_create(mem_ctx);
   if (cap == NULL)
      return NULL;
   cap->pci_id = G4T_PCI_ID;
   cap->stream = stream;
   cap->seq = seq;
   cap->exec_flags = I915_EXEC_RENDER | I915_EXEC_HANDLE_LUT |
                     I915_EXEC_BATCH_FIRST | I915_EXEC_NO_RELOC;
   cap->batch_start = 0;
   cap->batch_len = b->batch_used;
   cap->moved = false;
   cap->relocs_skipped = true;   /* NO_RELOC and nothing moved */

   struct g4val_ann_bo *ann_bos = ralloc_array(b, struct g4val_ann_bo,
                                               MAX2(b->obj_count, 1));
   if (ann_bos == NULL)
      goto fail;
   for (uint32_t i = 0; i < b->obj_count; i++) {
      const struct g4t_object *o = &b->obj[i];
      const uint32_t index = g4val_capture_add_bo(cap, i + 1, o->size, o->gtt);
      if (index != i)
         goto fail;
      struct g4val_bo *bo = &cap->bos[i];
      bo->exec_flags = o->write ? EXEC_OBJECT_WRITE : 0;
      bo->tiling = o->tiling;
      bo->stride = o->stride;
      bo->create_ordinal = i + 1;
      const uint32_t used = i == b->batch ? b->batch_used :
                            i == b->state ? b->state_used : o->size;
      if (b->annotate) {
         bo->role = o->role;
         bo->used = used;
         bo->flags |= G4VAL_BO_USED_ANNOTATED;
      }
      ann_bos[i] = (struct g4val_ann_bo) {
         .handle = i + 1,
         .role = o->role,
         .used = used,
      };
      if (g4val_capture_set_contents(cap, i, o->map, o->size) != G4VAL_OK ||
          g4val_capture_set_relocs(cap, i, o->relocs.data,
                                   util_dynarray_num_elements(&o->relocs,
                                                              struct g4val_reloc))
             != G4VAL_OK)
         goto fail;
   }

   if (b->annotate) {
      const struct g4val_annotation a = {
         .version = G4VAL_ANNOTATION_VERSION,
         .size = sizeof(struct g4val_annotation),
         .cmd_buffer_id = 1,
         .segment = 0,
         .segment_count = 1,
         .flags = G4VAL_ANN_LAST_SEGMENT,
         .bo_count = b->obj_count,
         .bos = ann_bos,
         .packet_count = util_dynarray_num_elements(&b->packets,
                                                    struct g4val_ann_packet),
         .packets = b->packets.data,
         .alloc_count = util_dynarray_num_elements(&b->allocs,
                                                   struct g4val_ann_alloc),
         .allocs = b->allocs.data,
         .kernel_count = util_dynarray_num_elements(&b->kernels,
                                                    struct g4val_ann_kernel),
         .kernels = b->kernels.data,
         .draw_count = util_dynarray_num_elements(&b->draws,
                                                  struct g4val_ann_draw),
         .draws = b->draws.data,
         .label = "g4t golden",
      };
      if (g4val_capture_set_annotation(cap, &a) != G4VAL_OK)
         goto fail;
   }
   return cap;

fail:
   ralloc_free(cap);
   return NULL;
}

/* ------------------------------------------------------------------------
 * genxml packing (as genX_emit.h)
 * ------------------------------------------------------------------------ */

struct g4t_addr {
   uint32_t obj1;     /* exec index + 1; 0: absolute value, so that an
                       * address field left zero in a packed struct is
                       * 0 and not a relocation to object 0 */
   uint32_t offset;
   bool write;
};

static inline uint64_t
__gen_combine_address(struct g4t_builder *b, void *location,
                      struct g4t_addr addr, uint32_t delta)
{
   if (addr.obj1 == 0)
      return (uint64_t)addr.offset + delta;
   return g4t_builder_reloc(b, location, addr.obj1 - 1, addr.offset + delta,
                            addr.write);
}

#define __gen_address_type struct g4t_addr
#define __gen_user_data struct g4t_builder

#include "genxml/gen_macros.h"
#include "genxml/genX_pack.h"

static inline struct g4t_addr
ro(uint32_t obj, uint32_t offset)
{
   return (struct g4t_addr) { .obj1 = obj + 1, .offset = offset };
}

static inline struct g4t_addr
rw(uint32_t obj, uint32_t offset)
{
   return (struct g4t_addr) { .obj1 = obj + 1, .offset = offset, .write = true };
}

static inline struct g4t_addr
absolute(uint32_t value)
{
   return (struct g4t_addr) { .obj1 = 0, .offset = value };
}

#define __g4t_len(s) s ## _length
#define __g4t_hdr(s) s ## _header
#define __g4t_pack(s) s ## _pack

/* g4t_emit(b, GENX(X), x) { x.F = v; } packs a command into the batch. */
#define g4t_emit(b, struct_name, name)                                      \
   for (struct struct_name name = { __g4t_hdr(struct_name) },              \
        *_dst = (void *)g4t_builder_emit(b, __g4t_len(struct_name),        \
                                         __FILE__, __func__, __LINE__);     \
        _dst != NULL;                                                       \
        ({ __g4t_pack(struct_name)(b, (void *)_dst, &name); _dst = NULL; }))

/* g4t_state(b, GENX(X), align, &offset, x) { ... } packs indirect state. */
#define g4t_state(b, struct_name, align, offset, name)                      \
   for (struct struct_name name = { 0 },                                    \
        *_dst = g4t_builder_state(b, __g4t_len(struct_name) * 4, align,     \
                                  offset, __FILE__, __func__, __LINE__);    \
        _dst != NULL;                                                       \
        ({ __g4t_pack(struct_name)(b, (void *)_dst, &name); _dst = NULL; }))

/* ------------------------------------------------------------------------
 * Golden execbuf
 * ------------------------------------------------------------------------ */

void
g4t_golden_opts_default(struct g4t_golden_opts *opts)
{
   *opts = (struct g4t_golden_opts) {
      .depth = true,
      .texture = true,
      .indexed = true,
      .blt = true,
      .annotate = true,
      .gtt_base = 0x00100000,
      .gtt_stride = 0x00100000,
      .state_bias = 0,
      .stream = 0,
      .seq = 1,
   };
}

/* URB layout as compute_urb_layout() picks it on G4X with
 * G4VK_DEBUG=nourbopt (crocus's table) for VUEs and setup entries of 2
 * rows and CURBE entries of 2 units (genX_draw.c).  The default layout
 * (GS 0, SF up to 64) is exercised by the driver workloads.
 */
#define URB_SIZE   384
#define URB_VSIZE  2
#define URB_SFSIZE 2
#define URB_CSIZE  2
#define NR_VS      64
#define NR_GS      8
#define NR_CLIP    10
#define NR_SF      8
#define NR_CS      4
#define CURBE_UNITS 2

#define RT_W 64
#define RT_H 64

/* Records the next packet's offset in @info. */
#define MARK(p) do {                                                         \
      info->pkt_offset[p] = g4t_builder_batch_used(b);                      \
      mark_pkt = (p);                                                       \
   } while (0)
#define END_MARK() do {                                                      \
      info->pkt_dwords[mark_pkt] =                                          \
         (g4t_builder_batch_used(b) - info->pkt_offset[mark_pkt]) / 4;      \
   } while (0)

static void
emit_mi_flush(struct g4t_builder *b, bool invalidate)
{
   g4t_emit(b, GENX(MI_FLUSH), f) {
      f.StateInstructionCacheInvalidate = invalidate;
      f.RenderCacheFlushInhibit = false;
   }
}

static void
emit_tex_invalidate(struct g4t_builder *b)
{
   g4t_emit(b, GENX(PIPE_CONTROL), pc) {
      pc.TextureCacheFlushEnable = true;
   }
}

static void
fill_pattern(uint8_t *map, uint32_t size, uint8_t seed)
{
   for (uint32_t i = 0; i < size; i++)
      map[i] = (uint8_t)(seed + i * 7);
}

struct g4val_capture *
g4t_build_golden(void *mem_ctx, const struct g4t_golden_opts *opts_in,
                 struct g4t_golden_info *info_out)
{
   struct g4t_golden_opts opts;
   if (opts_in != NULL)
      opts = *opts_in;
   else
      g4t_golden_opts_default(&opts);
   struct g4t_golden_info info_local;
   struct g4t_golden_info *info = info_out ? info_out : &info_local;
   memset(info, 0, sizeof(*info));
   for (unsigned i = 0; i < G4T_PKT_COUNT; i++)
      info->pkt_offset[i] = G4VAL_NONE;
   for (unsigned i = 0; i < G4T_ST_COUNT; i++)
      info->st_offset[i] = G4VAL_NONE;
   for (unsigned i = 0; i < G4T_OBJ_COUNT; i++)
      info->obj[i] = G4VAL_NONE;
   enum g4t_pkt mark_pkt = G4T_PKT_COUNT;

   void *tmp = ralloc_context(NULL);
   struct g4t_builder *b = g4t_builder_create(tmp, opts.gtt_base, opts.gtt_stride);
   if (b == NULL) {
      ralloc_free(tmp);
      return NULL;
   }
   g4t_builder_annotate(b, opts.annotate);

   /* Objects (exec order: batch first, then state, kernels, data). */
   uint32_t *obj = info->obj;
   obj[G4T_OBJ_BATCH] = g4t_builder_obj(b, 8192, G4VAL_ROLE_BATCH, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_STATE] = g4t_builder_obj(b, 16384, G4VAL_ROLE_STATE, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_KERNEL_VS] = g4t_builder_obj(b, 4096, G4VAL_ROLE_KERNEL, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_KERNEL_CLIP] = g4t_builder_obj(b, 4096, G4VAL_ROLE_KERNEL, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_KERNEL_SF] = g4t_builder_obj(b, 4096, G4VAL_ROLE_KERNEL, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_KERNEL_WM] = g4t_builder_obj(b, 4096, G4VAL_ROLE_KERNEL, I915_TILING_NONE, 0, false);
   /* X tiles are 512 B x 8 rows: 64 rows of pitch 512. */
   obj[G4T_OBJ_RT] = g4t_builder_obj(b, 512 * RT_H, G4VAL_ROLE_APP, I915_TILING_X, 512, false);
   if (opts.depth) {
      /* Y tiles are 128 B x 32 rows: pitch 256 >= 64 x 4 B, 64 rows. */
      obj[G4T_OBJ_DEPTH] = g4t_builder_obj(b, 256 * RT_H, G4VAL_ROLE_APP, I915_TILING_Y, 256, false);
   }
   if (opts.texture || opts.blt)
      obj[G4T_OBJ_TEXTURE] = g4t_builder_obj(b, 4096, G4VAL_ROLE_APP, I915_TILING_NONE, 0, false);
   obj[G4T_OBJ_VB] = g4t_builder_obj(b, 4096, G4VAL_ROLE_APP, I915_TILING_NONE, 0, false);
   if (opts.indexed)
      obj[G4T_OBJ_IB] = g4t_builder_obj(b, 4096, G4VAL_ROLE_APP, I915_TILING_NONE, 0, false);
   if (opts.blt)
      obj[G4T_OBJ_BLT_DST] = g4t_builder_obj(b, 4096, G4VAL_ROLE_APP, I915_TILING_NONE, 0, false);

   g4t_builder_set_batch(b, obj[G4T_OBJ_BATCH]);
   /* Offset 0 of a state BO is never handed out (g4vk_cmd_buffer.c). */
   g4t_builder_set_state(b, obj[G4T_OBJ_STATE], 64 + opts.state_bias);

   /* Data. */
   static const uint32_t kernel_obj[] = {
      G4T_OBJ_KERNEL_VS, G4T_OBJ_KERNEL_CLIP, G4T_OBJ_KERNEL_SF, G4T_OBJ_KERNEL_WM,
   };
   static const uint8_t kernel_stage[] = {
      G4VAL_ANN_STAGE_VS, G4VAL_ANN_STAGE_CLIP, G4VAL_ANN_STAGE_SF, G4VAL_ANN_STAGE_WM,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(kernel_obj); i++) {
      fill_pattern(g4t_builder_map(b, obj[kernel_obj[i]]), 256, (uint8_t)(0x40 + i));
      g4t_builder_kernel(b, obj[kernel_obj[i]], 0, 256, kernel_stage[i]);
   }
   {
      float *v = (float *)g4t_builder_map(b, obj[G4T_OBJ_VB]);
      static const float verts[3][4] = {
         { -1.0f, -1.0f, 0.5f, 1.0f },
         {  1.0f, -1.0f, 0.5f, 1.0f },
         {  0.0f,  1.0f, 0.5f, 1.0f },
      };
      memcpy(v, verts, sizeof(verts));
   }
   if (opts.indexed) {
      uint16_t *ib = (uint16_t *)g4t_builder_map(b, obj[G4T_OBJ_IB]);
      ib[0] = 0;
      ib[1] = 1;
      ib[2] = 2;
   }
   if (obj[G4T_OBJ_TEXTURE] != G4VAL_NONE)
      fill_pattern(g4t_builder_map(b, obj[G4T_OBJ_TEXTURE]), 16 * 64, 0x11);

   /* --- render context (emit_render_context) --- */
   MARK(G4T_PKT_FLUSH_INVALIDATE);
   emit_mi_flush(b, true);
   END_MARK();
   MARK(G4T_PKT_PIPELINE_SELECT);
   g4t_emit(b, GENX(PIPELINE_SELECT), sel) {
      sel.PipelineSelection = _3D;
   }
   END_MARK();
   MARK(G4T_PKT_TEX_INVALIDATE_0);
   emit_tex_invalidate(b);
   END_MARK();
   MARK(G4T_PKT_STATE_SIP);
   g4t_emit(b, GENX(STATE_SIP), sip);
   END_MARK();
   MARK(G4T_PKT_AA_LINE);
   g4t_emit(b, GENX(3DSTATE_AA_LINE_PARAMETERS), aa);
   END_MARK();
   MARK(G4T_PKT_POLY_STIPPLE_OFFSET);
   g4t_emit(b, GENX(3DSTATE_POLY_STIPPLE_OFFSET), pso);
   END_MARK();
   MARK(G4T_PKT_VF_STATISTICS);
   g4t_emit(b, GENX(3DSTATE_VF_STATISTICS), vfs) {
      vfs.StatisticsEnable = false;
   }
   END_MARK();

   /* --- STATE_BASE_ADDRESS (emit_state_base_address) --- */
   MARK(G4T_PKT_SBA);
   g4t_emit(b, GENX(STATE_BASE_ADDRESS), sba) {
      sba.GeneralStateBaseAddressModifyEnable = true;
      sba.GeneralStateBaseAddress = absolute(0);
      sba.SurfaceStateBaseAddressModifyEnable = true;
      sba.SurfaceStateBaseAddress = ro(obj[G4T_OBJ_STATE], 0);
      sba.IndirectObjectBaseAddressModifyEnable = true;
      sba.IndirectObjectBaseAddress = absolute(0);
      sba.GeneralStateAccessUpperBoundModifyEnable = true;
      sba.GeneralStateAccessUpperBound = absolute(0xfffff000);
      sba.IndirectObjectAccessUpperBoundModifyEnable = true;
   }
   END_MARK();
   MARK(G4T_PKT_TEX_INVALIDATE_1);
   emit_tex_invalidate(b);
   END_MARK();

   /* --- framebuffer (emit_framebuffer) --- */
   MARK(G4T_PKT_FLUSH_FB);
   emit_mi_flush(b, false);
   END_MARK();
   MARK(G4T_PKT_DEPTH_BUFFER);
   g4t_emit(b, GENX(3DSTATE_DEPTH_BUFFER), db) {
      if (opts.depth) {
         db.SurfaceType = 1;            /* SURFTYPE_2D */
         db.SurfaceFormat = 2;          /* D24_UNORM_S8_UINT */
         db.TiledSurface = true;
         db.TileWalk = 1;               /* TILEWALK_YMAJOR */
         db.SurfacePitch = 256 - 1;
         db.SurfaceBaseAddress = rw(obj[G4T_OBJ_DEPTH], 0);
         db.Width = RT_W - 1;
         db.Height = RT_H - 1;
      } else {
         db.SurfaceType = 7;            /* SURFTYPE_NULL */
         db.SurfaceFormat = 1;          /* D32_FLOAT */
      }
   }
   END_MARK();
   MARK(G4T_PKT_DRAWING_RECT);
   g4t_emit(b, GENX(3DSTATE_DRAWING_RECTANGLE), rect) {
      rect.ClippedDrawingRectangleXMin = 0;
      rect.ClippedDrawingRectangleYMin = 0;
      rect.ClippedDrawingRectangleXMax = RT_W - 1;
      rect.ClippedDrawingRectangleYMax = RT_H - 1;
      rect.DrawingRectangleOriginX = 0;
      rect.DrawingRectangleOriginY = 0;
   }
   END_MARK();

   /* --- indirect state (emit_viewports, emit_units, emit_curbe,
    *     bindings) --- */
   uint32_t *st = info->st_offset;
   g4t_state(b, GENX(SF_VIEWPORT), 32, &st[G4T_ST_SF_VP], v) {
      v.ViewportMatrixElementm00 = RT_W / 2.0f;
      v.ViewportMatrixElementm11 = RT_H / 2.0f;
      v.ViewportMatrixElementm22 = 1.0f;
      v.ViewportMatrixElementm30 = RT_W / 2.0f;
      v.ViewportMatrixElementm31 = RT_H / 2.0f;
      v.ViewportMatrixElementm32 = 0.0f;
      v.ScissorRectangle.ScissorRectangleXMin = 0;
      v.ScissorRectangle.ScissorRectangleXMax = RT_W - 1;
      v.ScissorRectangle.ScissorRectangleYMin = 0;
      v.ScissorRectangle.ScissorRectangleYMax = RT_H - 1;
   }
   g4t_state(b, GENX(CLIP_VIEWPORT), 32, &st[G4T_ST_CLIP_VP], v) {
      v.XMinClipGuardband = -16.0f;
      v.XMaxClipGuardband = 16.0f;
      v.YMinClipGuardband = -16.0f;
      v.YMaxClipGuardband = 16.0f;
   }
   g4t_state(b, GENX(CC_VIEWPORT), 32, &st[G4T_ST_CC_VP], v) {
      v.MinimumDepth = 0.0f;
      v.MaximumDepth = 1.0f;
   }

   /* Samplers and surfaces before the units that point at them. */
   if (opts.texture) {
      g4t_state(b, GENX(SAMPLER_BORDER_COLOR_STATE), 32, &st[G4T_ST_BORDER], bc) {
         bc.BorderColorRed = 0.0f;
         bc.BorderColorGreen = 0.0f;
         bc.BorderColorBlue = 0.0f;
         bc.BorderColorAlpha = 1.0f;
      }
      g4t_state(b, GENX(SAMPLER_STATE), 32, &st[G4T_ST_SAMPLER], s) {
         s.MinModeFilter = 1;           /* MAPFILTER_LINEAR */
         s.MagModeFilter = 1;
         s.MipModeFilter = 0;           /* MIPFILTER_NONE */
         s.TCXAddressControlMode = 2;   /* TCM_CLAMP */
         s.TCYAddressControlMode = 2;
         s.TCZAddressControlMode = 2;
         s.MaxLOD = 0.0f;
         s.BorderColorPointer = ro(obj[G4T_OBJ_STATE], st[G4T_ST_BORDER]);
      }
   }
   g4t_state(b, GENX(RENDER_SURFACE_STATE), 32, &st[G4T_ST_SS_RT], ss) {
      ss.SurfaceType = 1;               /* SURFTYPE_2D */
      ss.SurfaceFormat = 0x0C0;         /* B8G8R8A8_UNORM */
      ss.Width = RT_W - 1;
      ss.Height = RT_H - 1;
      ss.SurfacePitch = 512 - 1;
      ss.TiledSurface = 1;
      ss.TileWalk = 0;                  /* TILEWALK_XMAJOR */
      ss.SurfaceBaseAddress = rw(obj[G4T_OBJ_RT], 0);
   }
   uint32_t bt_entries = 1;
   if (opts.texture) {
      g4t_state(b, GENX(RENDER_SURFACE_STATE), 32, &st[G4T_ST_SS_TEX], ss) {
         ss.SurfaceType = 1;            /* SURFTYPE_2D */
         ss.SurfaceFormat = 0x0C7;      /* R8G8B8A8_UNORM */
         ss.Width = 16 - 1;
         ss.Height = 16 - 1;
         ss.SurfacePitch = 64 - 1;
         ss.SurfaceBaseAddress = ro(obj[G4T_OBJ_TEXTURE], 0);
      }
      bt_entries = 2;
   }
   {
      uint32_t *bt = g4t_builder_state(b, bt_entries * 4, 32, &st[G4T_ST_BT_PS],
                                       __FILE__, __func__, __LINE__);
      if (bt != NULL) {
         bt[0] = st[G4T_ST_SS_RT];
         if (opts.texture)
            bt[1] = st[G4T_ST_SS_TEX];
      }
   }

   g4t_state(b, GENX(VS_STATE), 32, &st[G4T_ST_VS], vs) {
      vs.KernelStartPointer = ro(obj[G4T_OBJ_KERNEL_VS], 0);
      vs.GRFRegisterCount = 1;
      vs.FloatingPointMode = 0;
      vs.BindingTableEntryCount = 0;
      vs.DispatchGRFStartRegisterForURBData = 1;
      vs.VertexURBEntryReadLength = 1;
      vs.VertexURBEntryReadOffset = 0;
      vs.ConstantURBEntryReadLength = 2;
      vs.ConstantURBEntryReadOffset = 2;
      vs.NumberofURBEntries = NR_VS;
      vs.URBEntryAllocationSize = URB_VSIZE - 1;
      vs.MaximumNumberofThreads = 32 - 1;
      vs.StatisticsEnable = false;
      vs.SamplerCount = 0;
      vs.Enable = true;
   }
   g4t_state(b, GENX(GS_STATE), 32, &st[G4T_ST_GS], gs) {
      gs.DispatchGRFStartRegisterForURBData = 1;
      gs.MaximumVPIndex = 0;
   }
   g4t_state(b, GENX(CLIP_STATE), 32, &st[G4T_ST_CLIP], clip) {
      clip.KernelStartPointer = ro(obj[G4T_OBJ_KERNEL_CLIP], 0);
      clip.FloatingPointMode = 1;       /* Alternate */
      clip.SingleProgramFlow = true;
      clip.GRFRegisterCount = 1;
      clip.VertexURBEntryReadLength = 1;
      clip.ConstantURBEntryReadLength = 0;
      clip.DispatchGRFStartRegisterForURBData = 1;
      clip.VertexURBEntryReadOffset = 0;
      clip.ConstantURBEntryReadOffset = 0;
      clip.NumberofURBEntries = NR_CLIP;
      clip.URBEntryAllocationSize = URB_VSIZE - 1;
      clip.MaximumNumberofThreads = 2 - 1;   /* >= 10 entries: two threads */
      clip.VertexPositionSpace = 0;     /* VPOS_NDCSPACE */
      clip.UserClipFlagsMustClipEnable = true;
      clip.GuardbandClipTestEnable = true;
      clip.ClipperViewportStatePointer = ro(obj[G4T_OBJ_STATE], st[G4T_ST_CLIP_VP]);
      clip.ScreenSpaceViewportXMin = -1.0f;
      clip.ScreenSpaceViewportXMax = 1.0f;
      clip.ScreenSpaceViewportYMin = -1.0f;
      clip.ScreenSpaceViewportYMax = 1.0f;
      clip.ViewportXYClipTestEnable = true;
      clip.ViewportZClipTestEnable = true;
      clip.APIMode = 1;                 /* APIMODE_D3D */
      clip.ClipMode = 0;                /* NORMAL */
      clip.NegativeWClipTestEnable = true;
   }
   g4t_state(b, GENX(SF_STATE), 32, &st[G4T_ST_SF], sf) {
      sf.KernelStartPointer = ro(obj[G4T_OBJ_KERNEL_SF], 0);
      sf.FloatingPointMode = 1;
      sf.GRFRegisterCount = 1;
      sf.DispatchGRFStartRegisterForURBData = 3;
      sf.VertexURBEntryReadOffset = 1;
      sf.VertexURBEntryReadLength = 1;
      sf.URBEntryAllocationSize = URB_SFSIZE - 1;
      sf.NumberofURBEntries = NR_SF;
      sf.PointRasterizationRule = 0;    /* RASTRULE_UPPER_LEFT */
      sf.SetupViewportStateOffset = ro(obj[G4T_OBJ_STATE], st[G4T_ST_SF_VP]);
      sf.MaximumNumberofThreads = MIN2(24, NR_SF) - 1;
      sf.DestinationOriginHorizontalBias = 0.5f;
      sf.DestinationOriginVerticalBias = 0.5f;
      sf.LineWidth = 1.0f;
      sf.PointWidth = 1.0f;
      sf.PointWidthSource = 1;          /* State */
      sf.AALineDistanceMode = 1;        /* AALINEDISTANCE_TRUE */
      sf.ViewportTransformEnable = true;
      sf.ScissorRectangleEnable = true;
      sf.CullMode = 1;                  /* CULLMODE_NONE */
      sf.TriangleFanProvokingVertexSelect = 1;
   }
   g4t_state(b, GENX(WM_STATE), 32, &st[G4T_ST_WM], wm) {
      wm._8PixelDispatchEnable = true;
      wm.KernelStartPointer0 = ro(obj[G4T_OBJ_KERNEL_WM], 0);
      wm.GRFRegisterCount0 = 1;
      wm.DispatchGRFStartRegisterForConstantSetupData0 = 2;
      wm.ConstantURBEntryReadLength = 2;
      wm.ConstantURBEntryReadOffset = 0;
      wm.SetupURBEntryReadLength = 2;
      wm.SetupURBEntryReadOffset = 0;
      wm.EarlyDepthTestEnable = true;
      wm.LineAntialiasingRegionWidth = 0;
      wm.LineEndCapAntialiasingRegionWidth = 1;
      wm.DepthCoefficientURBReadOffset = 1;
      wm.StatisticsEnable = false;
      wm.BindingTableEntryCount = bt_entries;
      if (opts.texture) {
         wm.SamplerCount = 1;           /* groups of four */
         wm.SamplerStatePointer = ro(obj[G4T_OBJ_STATE], st[G4T_ST_SAMPLER]);
      }
      wm.MaximumNumberofThreads = 50 - 1;
      wm.ThreadDispatchEnable = true;
   }
   g4t_state(b, GENX(COLOR_CALC_STATE), 64, &st[G4T_ST_CC], cc) {
      cc.AlphaTestFormat = 1;           /* ALPHATEST_FLOAT32 */
      cc.PreBlendColorClampEnable = true;
      cc.PostBlendColorClampEnable = true;
      cc.ColorClampRange = 2;           /* COLORCLAMP_RTFORMAT */
      if (opts.depth) {
         cc.DepthTestEnable = true;
         cc.DepthTestFunction = 2;      /* LESS */
         cc.DepthBufferWriteEnable = true;
      }
      cc.StatisticsEnable = false;
      cc.CCViewportStatePointer = ro(obj[G4T_OBJ_STATE], st[G4T_ST_CC_VP]);
   }
   {
      float *curbe = g4t_builder_state(b, CURBE_UNITS * 64, 64, &st[G4T_ST_CURBE],
                                       __FILE__, __func__, __LINE__);
      for (unsigned i = 0; curbe != NULL && i < CURBE_UNITS * 16; i++)
         curbe[i] = (float)i * 0.25f;
   }
   for (unsigned i = 0; i < G4T_ST_COUNT; i++) {
      static const uint32_t sizes[G4T_ST_COUNT] = {
         [G4T_ST_SF_VP] = 32, [G4T_ST_CLIP_VP] = 16, [G4T_ST_CC_VP] = 8,
         [G4T_ST_VS] = 28, [G4T_ST_GS] = 28, [G4T_ST_CLIP] = 44,
         [G4T_ST_SF] = 32, [G4T_ST_WM] = 32, [G4T_ST_CC] = 32,
         [G4T_ST_CURBE] = CURBE_UNITS * 64, [G4T_ST_SS_RT] = 24,
         [G4T_ST_SS_TEX] = 24, [G4T_ST_BT_PS] = 0, [G4T_ST_SAMPLER] = 16,
         [G4T_ST_BORDER] = 48,
      };
      if (st[i] != G4VAL_NONE)
         info->st_size[i] = i == G4T_ST_BT_PS ? bt_entries * 4 : sizes[i];
   }

   /* --- pointers, URB, CURBE (emit_pointers) --- */
   MARK(G4T_PKT_PIPELINED_POINTERS);
   g4t_emit(b, GENX(3DSTATE_PIPELINED_POINTERS), pp) {
      pp.PointertoVSState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_VS]);
      pp.GSEnable = false;
      pp.PointertoGSState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_GS]);
      pp.ClipEnable = true;
      pp.PointertoCLIPState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_CLIP]);
      pp.PointertoSFState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_SF]);
      pp.PointertoWMState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_WM]);
      pp.PointertoColorCalcState = ro(obj[G4T_OBJ_STATE], st[G4T_ST_CC]);
   }
   END_MARK();
   MARK(G4T_PKT_BTP);
   g4t_emit(b, GENX(3DSTATE_BINDING_TABLE_POINTERS), btp) {
      btp.PointertoVSBindingTable = 0;  /* no VS surfaces */
      btp.PointertoPSBindingTable = st[G4T_ST_BT_PS];
   }
   END_MARK();
   /* URB_FENCE must not cross a 64-byte line (emit_urb_fence). */
   {
      const uint32_t in_line = g4t_builder_batch_used(b) % 64;
      if (in_line > 64 - 12) {
         const uint32_t pad = (64 - in_line) / 4;
         uint32_t *dw = g4t_builder_emit(b, pad, __FILE__, __func__, __LINE__);
         if (dw != NULL)
            memset(dw, 0, pad * 4);
      }
   }
   MARK(G4T_PKT_URB_FENCE);
   g4t_emit(b, GENX(URB_FENCE), urb) {
      const uint32_t gs_start = NR_VS * URB_VSIZE;
      const uint32_t clip_start = gs_start + NR_GS * URB_VSIZE;
      const uint32_t sf_start = clip_start + NR_CLIP * URB_VSIZE;
      const uint32_t cs_start = sf_start + NR_SF * URB_SFSIZE;
      urb.VSUnitURBReallocationRequest = true;
      urb.GSUnitURBReallocationRequest = true;
      urb.CLIPUnitURBReallocationRequest = true;
      urb.SFUnitURBReallocationRequest = true;
      urb.VFEUnitURBReallocationRequest = true;
      urb.CSUnitURBReallocationRequest = true;
      urb.VSFence = gs_start;
      urb.GSFence = clip_start;
      urb.CLIPFence = sf_start;
      urb.SFFence = cs_start;
      urb.CSFence = URB_SIZE;
   }
   END_MARK();
   MARK(G4T_PKT_CS_URB);
   g4t_emit(b, GENX(CS_URB_STATE), cs) {
      cs.NumberofURBEntries = NR_CS;
      cs.URBEntryAllocationSize = URB_CSIZE - 1;
   }
   END_MARK();
   MARK(G4T_PKT_CONSTANT_BUFFER);
   g4t_emit(b, GENX(CONSTANT_BUFFER), cb) {
      cb.Valid = true;
      cb.BufferLength = CURBE_UNITS - 1;
      cb.BufferStartingAddress = ro(obj[G4T_OBJ_STATE], st[G4T_ST_CURBE]);
   }
   END_MARK();

   /* --- vertex fetch (emit_vertex_elements/buffers, emit_index_buffer) --- */
   MARK(G4T_PKT_VERTEX_ELEMENTS);
   {
      uint32_t *dw = g4t_builder_emit(b, 1 + GENX(VERTEX_ELEMENT_STATE_length),
                                      __FILE__, __func__, __LINE__);
      if (dw != NULL) {
         struct GENX(3DSTATE_VERTEX_ELEMENTS) h = {
            GENX(3DSTATE_VERTEX_ELEMENTS_header),
         };
         h.DWordLength = 1 + GENX(VERTEX_ELEMENT_STATE_length) - 2;
         GENX(3DSTATE_VERTEX_ELEMENTS_pack)(b, dw, &h);
         const struct GENX(VERTEX_ELEMENT_STATE) e = {
            .VertexBufferIndex = 0,
            .Valid = true,
            .SourceElementFormat = 0,   /* R32G32B32A32_FLOAT */
            .SourceElementOffset = 0,
            .Component0Control = VFCOMP_STORE_SRC,
            .Component1Control = VFCOMP_STORE_SRC,
            .Component2Control = VFCOMP_STORE_SRC,
            .Component3Control = VFCOMP_STORE_SRC,
            .DestinationElementOffset = 0,
         };
         GENX(VERTEX_ELEMENT_STATE_pack)(b, dw + 1, &e);
      }
   }
   END_MARK();
   MARK(G4T_PKT_VERTEX_BUFFERS);
   {
      uint32_t *dw = g4t_builder_emit(b, 1 + GENX(VERTEX_BUFFER_STATE_length),
                                      __FILE__, __func__, __LINE__);
      if (dw != NULL) {
         struct GENX(3DSTATE_VERTEX_BUFFERS) h = {
            GENX(3DSTATE_VERTEX_BUFFERS_header),
         };
         h.DWordLength = 1 + GENX(VERTEX_BUFFER_STATE_length) - 2;
         GENX(3DSTATE_VERTEX_BUFFERS_pack)(b, dw, &h);
         const struct GENX(VERTEX_BUFFER_STATE) s = {
            .VertexBufferIndex = 0,
            .BufferAccessType = VERTEXDATA,
            .BufferPitch = 16,
            .BufferStartingAddress = ro(obj[G4T_OBJ_VB], 0),
            .MaxIndex = 2,
         };
         GENX(VERTEX_BUFFER_STATE_pack)(b, dw + 1, &s);
      }
   }
   END_MARK();
   if (opts.indexed) {
      MARK(G4T_PKT_INDEX_BUFFER);
      g4t_emit(b, GENX(3DSTATE_INDEX_BUFFER), ibs) {
         ibs.CutIndexEnable = false;
         ibs.IndexFormat = INDEX_WORD;
         ibs.BufferStartingAddress = ro(obj[G4T_OBJ_IB], 0);
         ibs.BufferEndingAddress = ro(obj[G4T_OBJ_IB], 3 * 2 - 1);
      }
      END_MARK();
   }
   MARK(G4T_PKT_PRIMITIVE);
   g4t_emit(b, GENX(3DPRIMITIVE), prim) {
      prim.VertexAccessType = opts.indexed ? RANDOM : SEQUENTIAL;
      prim.PrimitiveTopologyType = 4;   /* 3DPRIM_TRILIST */
      prim.VertexCountPerInstance = 3;
      prim.StartVertexLocation = 0;
      prim.InstanceCount = 1;
      prim.StartInstanceLocation = 0;
      prim.BaseVertexLocation = 0;
   }
   END_MARK();
   {
      const struct g4val_ann_pair pair = {
         .stage = G4VAL_ANN_STAGE_WM, .surface = 1, .sampler = 0, .flags = 0,
      };
      g4t_builder_draw(b, info->pkt_offset[G4T_PKT_PRIMITIVE], 1, &pair,
                       opts.texture ? 1 : 0);
   }
   MARK(G4T_PKT_FLUSH_DRAW);
   emit_mi_flush(b, false);
   END_MARK();

   /* --- BLT tail (genX_blt.c: an MI_FLUSH after every blit) --- */
   if (opts.blt) {
      MARK(G4T_PKT_SRC_COPY_BLT);
      g4t_emit(b, GENX(XY_SRC_COPY_BLT), blt) {
         blt.RasterOperation = 0xCC;
         blt.DestinationTilingEnable = false;
         blt.SourceTilingEnable = false;
         blt.ColorDepth = COLOR_DEPTH_32bit;
         blt._32bppByteMask = 0x3;
         blt.DestinationPitch = 64;
         blt.SourcePitch = 64;
         blt.DestinationBaseAddress = rw(obj[G4T_OBJ_BLT_DST], 0);
         blt.SourceBaseAddress = ro(obj[G4T_OBJ_TEXTURE], 0);
         blt.DestinationX1Coordinate = 0;
         blt.DestinationY1Coordinate = 0;
         blt.DestinationX2Coordinate = 16;
         blt.DestinationY2Coordinate = 16;
         blt.SourceX1Coordinate = 0;
         blt.SourceY1Coordinate = 0;
      }
      END_MARK();
      MARK(G4T_PKT_FLUSH_BLT_0);
      emit_mi_flush(b, false);
      END_MARK();
      MARK(G4T_PKT_COLOR_BLT);
      g4t_emit(b, GENX(XY_COLOR_BLT), blt) {
         blt.TilingEnable = false;
         blt.ColorDepth = COLOR_DEPTH_32bit;
         blt.RasterOperation = 0xF0;
         blt._32bppByteMask = 0x3;
         blt.DestinationPitch = 64;
         blt.DestinationBaseAddress = rw(obj[G4T_OBJ_BLT_DST], 0);
         blt.DestinationX1Coordinate = 0;
         blt.DestinationY1Coordinate = 0;
         blt.DestinationX2Coordinate = 16;
         blt.DestinationY2Coordinate = 16;
         blt.SolidPatternColor = (int32_t)0xff00ff00u;
      }
      END_MARK();
      MARK(G4T_PKT_FLUSH_BLT_1);
      emit_mi_flush(b, false);
      END_MARK();
   }

   MARK(G4T_PKT_BBE);
   {
      uint32_t *dw = g4t_builder_emit(b, 1, __FILE__, __func__, __LINE__);
      if (dw != NULL)
         dw[0] = G4VAL_MI_BBE;
   }
   END_MARK();
   info->batch_used = g4t_builder_batch_used(b);

   struct g4val_capture *cap = g4t_builder_finish(b, mem_ctx, opts.stream, opts.seq);
   ralloc_free(tmp);
   return cap;
}

/* ------------------------------------------------------------------------
 * Mutation helpers
 * ------------------------------------------------------------------------ */

uint32_t *
g4t_pkt(struct g4val_capture *cap, const struct g4t_golden_info *info,
        enum g4t_pkt pkt)
{
   if (pkt >= G4T_PKT_COUNT || info->pkt_offset[pkt] == G4VAL_NONE)
      return NULL;
   uint8_t *map = g4val_capture_map_rw(cap, info->obj[G4T_OBJ_BATCH]);
   return map ? (uint32_t *)(map + info->pkt_offset[pkt]) : NULL;
}

uint32_t *
g4t_st(struct g4val_capture *cap, const struct g4t_golden_info *info,
       enum g4t_st st)
{
   if (st >= G4T_ST_COUNT || info->st_offset[st] == G4VAL_NONE)
      return NULL;
   uint8_t *map = g4val_capture_map_rw(cap, info->obj[G4T_OBJ_STATE]);
   return map ? (uint32_t *)(map + info->st_offset[st]) : NULL;
}

uint64_t
g4t_pkt_gtt(const struct g4val_capture *cap, const struct g4t_golden_info *info,
            enum g4t_pkt pkt)
{
   return cap->bos[info->obj[G4T_OBJ_BATCH]].gtt + info->pkt_offset[pkt];
}

uint64_t
g4t_st_gtt(const struct g4val_capture *cap, const struct g4t_golden_info *info,
           enum g4t_st st)
{
   return cap->bos[info->obj[G4T_OBJ_STATE]].gtt + info->st_offset[st];
}

void
g4t_set(struct g4val_capture *cap, const struct g4t_golden_info *info,
        int pkt, int st, const struct g4val_field *f, uint64_t value)
{
   uint32_t *dw = pkt >= 0 ? g4t_pkt(cap, info, (enum g4t_pkt)pkt)
                           : g4t_st(cap, info, (enum g4t_st)st);
   if (dw != NULL)
      g4val_set(dw, f, value);
}

void
g4t_nop_pkt(struct g4val_capture *cap, const struct g4t_golden_info *info,
            enum g4t_pkt pkt)
{
   uint32_t *dw = g4t_pkt(cap, info, pkt);
   if (dw != NULL)
      memset(dw, 0, info->pkt_dwords[pkt] * 4);
}

bool
g4t_drop_reloc(struct g4val_capture *cap, uint32_t bo_index, uint32_t offset)
{
   struct g4val_bo *bo = g4val_capture_bo(cap, bo_index);
   if (bo == NULL)
      return false;
   for (uint32_t i = 0; i < bo->reloc_count; i++) {
      if (bo->relocs[i].offset != offset)
         continue;
      struct g4val_reloc *copy =
         ralloc_array(cap, struct g4val_reloc, MAX2(bo->reloc_count, 1));
      if (copy == NULL)
         return false;
      uint32_t n = 0;
      for (uint32_t j = 0; j < bo->reloc_count; j++) {
         if (j != i)
            copy[n++] = bo->relocs[j];
      }
      bo->relocs = copy;
      bo->reloc_count = n;
      return true;
   }
   return false;
}

void
g4t_move_obj(struct g4val_capture *cap, uint32_t target, uint64_t gtt,
             bool stale)
{
   struct g4val_bo *t = g4val_capture_bo(cap, target);
   if (t == NULL)
      return;
   t->gtt = gtt;
   t->flags |= G4VAL_BO_MOVED;
   cap->moved = true;
   if (stale)
      return;
   cap->relocs_skipped = false;
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      struct g4val_bo *bo = &cap->bos[i];
      if (bo->reloc_count == 0)
         continue;
      uint8_t *map = g4val_capture_map_rw(cap, i);
      struct g4val_reloc *relocs =
         ralloc_array(cap, struct g4val_reloc, bo->reloc_count);
      if (map == NULL || relocs == NULL)
         return;
      memcpy(relocs, bo->relocs, sizeof(*relocs) * bo->reloc_count);
      for (uint32_t r = 0; r < bo->reloc_count; r++) {
         if (relocs[r].target_index != target || relocs[r].offset + 4 > bo->size)
            continue;
         const uint32_t v = (uint32_t)(gtt + relocs[r].delta);
         memcpy(map + relocs[r].offset, &v, 4);
         relocs[r].applied = true;
      }
      bo->relocs = relocs;
   }
}

/* ------------------------------------------------------------------------
 * Running the validator
 * ------------------------------------------------------------------------ */

void
g4t_sync_relocs(struct g4val_capture *cap)
{
   for (uint32_t b = 0; b < cap->bo_count; b++) {
      struct g4val_bo *bo = &cap->bos[b];
      if (bo->map == NULL || bo->reloc_count == 0)
         continue;
      struct g4val_reloc *relocs = NULL;
      for (uint32_t i = 0; i < bo->reloc_count; i++) {
         const struct g4val_reloc *r = &bo->relocs[i];
         if (r->target_index >= cap->bo_count || r->offset + 4ull > bo->size)
            continue;
         uint32_t v;
         memcpy(&v, bo->map + r->offset, 4);
         if (v == (uint32_t)(cap->bos[r->target_index].gtt + r->delta))
            continue;
         if (relocs == NULL) {
            relocs = ralloc_array(cap, struct g4val_reloc, bo->reloc_count);
            if (relocs == NULL)
               return;
            memcpy(relocs, bo->relocs, sizeof(*relocs) * bo->reloc_count);
         }
         struct g4val_reloc *w = &relocs[i];
         uint64_t off;
         const uint32_t into = g4val_capture_find_addr(cap, v, &off);
         if (into != G4VAL_NONE && into != w->target_index) {
            w->target_index = into;
            w->presumed_in = cap->bos[into].offset_in;
         }
         w->delta = v - (uint32_t)cap->bos[w->target_index].gtt;
      }
      if (relocs != NULL)
         bo->relocs = relocs;
   }
}

int
g4t_expect_rules(const struct g4val_capture *cap, const char *const *ids,
                 FILE *log)
{
   return g4t_expect_rules_seq(&cap, 1, ids, log);
}

int
g4t_expect_rules_seq(const struct g4val_capture *const *caps, uint32_t count,
                     const char *const *ids, FILE *log)
{
   if (count == 0)
      return 2;
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.pci_id = caps[0]->pci_id;
   opts.flags = G4VAL_OPT_QUIET;
   char err[256];
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   if (v == NULL) {
      fprintf(log, "g4val_create: %s\n", err);
      return 2;
   }
   for (uint32_t c = 0; c < count; c++) {
      struct g4val_exec_result res;
      const int ret = g4val_check_execbuf(v, caps[c], &res);
      if (ret == G4VAL_ERR_NOT_IMPLEMENTED) {
         fprintf(log, "walker not implemented yet (P2): skipped\n");
         g4val_destroy(v);
         return 77;
      }
      if (ret != G4VAL_OK) {
         fprintf(log, "g4val_check_execbuf: %s\n", g4val_status_string(ret));
         g4val_destroy(v);
         return 2;
      }
   }

   int fail = 0;
   bool stub = false;
   for (const char *const *id = ids; id != NULL && *id != NULL; id++) {
      const struct g4val_rule_info *r = g4val_rule_find(*id);
      if (r == NULL) {
         fprintf(log, "unknown rule %s\n", *id);
         fail = 1;
         continue;
      }
      bool found = false;
      for (uint32_t i = 0; i < g4val_finding_count(v); i++)
         found |= g4val_finding_get(v, i)->rule == r->rule;
      if (!found && r->status == G4VAL_STATUS_STUB) {
         /* Not implemented yet: not a failure of the test. */
         fprintf(log, "expected %s, not reported: rule is a stub\n", r->id);
         stub = true;
      } else if (!found) {
         fprintf(log, "expected %s, not reported\n", r->id);
         fail = 1;
      }
   }
   for (uint32_t i = 0; i < g4val_finding_count(v); i++) {
      const struct g4val_finding *f = g4val_finding_get(v, i);
      bool expected = false;
      for (const char *const *id = ids; id != NULL && *id != NULL; id++) {
         const struct g4val_rule_info *r = g4val_rule_find(*id);
         expected |= r != NULL && r->rule == f->rule;
      }
      if (!expected && f->sev != G4VAL_SEV_WARN) {
         fprintf(log, "unexpected %s (%s): %s\n", g4val_rule_info(f->rule)->id,
                 g4val_sev_name(f->sev), f->message);
         fail = 1;
      }
   }
   if (fail)
      g4val_report_text(v, log);
   g4val_destroy(v);
   return fail ? 1 : stub ? G4T_EXPECT_STUB : 0;
}
