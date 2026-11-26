/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2.  Indirect-state resolution per draw and BLT, the bounds-
 * checked dereference, and the rules K-03 (K-PTR-RESOLVES), K-05
 * (K-PTR-EXTENT / K-STATE-WRITTEN) and K-06 (K-ONE-STATE-BO)
 * (docs/design/batch-validator.md section 2.5).
 *
 * Addressing as g4vk programs it (genX_draw.c emit_state_base_address):
 * General State Base is 0, so unit states, kernels, viewports, samplers,
 * border colours, scratch and CURBE are absolute graphics addresses
 * written through relocations; binding tables and SURFACE_STATEs are
 * offsets from Surface State Base Address, the current state BO.  The
 * resolver follows exactly that and does not add General State Base: a
 * non-zero base is C-05's finding.
 *
 * Extents (struct g4val_deref::size):
 *    unit states, viewports, SURFACE_STATE, SAMPLER_STATE, border colour:
 *       the genxml struct length.
 *    binding table: Binding Table Entry Count x 4.
 *    sampler table: 16 bytes per entry; entries from the annotated
 *       allocation (at most Sampler Count x 4), else the lower bound
 *       (Sampler Count - 1) x 4 + 1 (flag EXTENT_UNKNOWN).
 *    kernel: the annotated kernel size, else up to and including the first
 *       SEND with End Of Thread (Gen4 has no compaction; 16-byte
 *       instructions), else to the end of the object (EXTENT_UNKNOWN).
 *    CURBE: (Buffer Length + 1) x 64.
 *    scratch: (1 KiB << Per-Thread Scratch Space) x (Maximum Threads + 1).
 *    surface / depth memory: LOD 0 rows from the base (tiled: whole tile
 *       rows; linear: pitch x (rows - 1) + min(width, pitch); BUFFER:
 *       entries x pitch, entries - 1 = Width[6:0] | Height << 7 |
 *       Depth[6:0] << 20; read by a sampler message of the stage's kernel
 *       at least (entries - 1) x pitch + element size, by an OWord block
 *       or dual block read entries x 16), EXTENT_UNKNOWN: a lower bound.  A row of a
 *       block-compressed format (DXT1-5, FXT1) is a row of blocks:
 *       rows = height / block height, rounded up.
 *    vertex buffer: Max Index x pitch + the largest Source Element Offset
 *       + 1 (Max Index 0 = unchecked: the largest offset + 1),
 *       EXTENT_UNKNOWN.
 *    index buffer: end - start + 1.
 *    BLT: from the base to the end of the last pixel of the rectangle
 *       (tiled: whole X-tile rows).
 */

#include "g4val_priv.h"

#include <inttypes.h>

#include "isl/isl.h"

#include "util/ralloc.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

#define SURFTYPE_BUFFER 4
#define SURFTYPE_NULL   7

static const char *const unit_names[G4VAL_UNIT_COUNT] = {
   "VS", "GS", "CLIP", "SF", "WM", "CC",
};

const char *
g4val_deref_kind_name(enum g4val_deref_kind kind)
{
   static const char *const names[G4VAL_DEREF_COUNT] = {
      [G4VAL_DEREF_BATCH] = "batch",
      [G4VAL_DEREF_BBS_TARGET] = "MI_BATCH_BUFFER_START target",
      [G4VAL_DEREF_UNIT_STATE] = "unit state",
      [G4VAL_DEREF_KERNEL] = "kernel",
      [G4VAL_DEREF_SCRATCH] = "scratch space",
      [G4VAL_DEREF_SAMPLER_TABLE] = "sampler table",
      [G4VAL_DEREF_BORDER_COLOR] = "border colour",
      [G4VAL_DEREF_VIEWPORT] = "viewport",
      [G4VAL_DEREF_BINDING_TABLE] = "binding table",
      [G4VAL_DEREF_SURFACE_STATE] = "SURFACE_STATE",
      [G4VAL_DEREF_SURFACE] = "surface",
      [G4VAL_DEREF_CURBE] = "CURBE",
      [G4VAL_DEREF_VERTEX_BUFFER] = "vertex buffer",
      [G4VAL_DEREF_INDEX_BUFFER] = "index buffer",
      [G4VAL_DEREF_DEPTH_BUFFER] = "depth buffer",
      [G4VAL_DEREF_BLT_DST] = "BLT destination",
      [G4VAL_DEREF_BLT_SRC] = "BLT source",
      [G4VAL_DEREF_POSTSYNC] = "PIPE_CONTROL destination",
   };
   return (unsigned)kind < G4VAL_DEREF_COUNT ? names[kind] : "?";
}

/* ------------------------------------------------------------------------
 * Dereference
 * ------------------------------------------------------------------------ */

static void
unresolved(struct g4val_ref *r)
{
   memset(r, 0, sizeof(*r));
   r->bo = G4VAL_NONE;
   r->alloc = G4VAL_NONE;
}

bool
g4val_deref(struct g4val_ctx *ctx, struct g4val_deref *d)
{
   const struct g4val_capture *cap = ctx->cap;
   struct g4val_ref *r = &d->ref;
   unresolved(r);
   r->addr = d->addr;
   r->size = d->size;
   d->reloc = G4VAL_NONE;

   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(cap, d->addr, &off);
   if (bo != G4VAL_NONE) {
      const struct g4val_bo *b = &cap->bos[bo];
      r->bo = bo;
      r->offset = off;
      r->ok = d->size <= b->size - off;
      if (r->ok)
         r->dw = g4val_capture_ptr(cap, bo, off, d->size);
      r->alloc = g4val_ann_alloc_at(ctx, bo, off);
   }
   if (d->ptr_bo != G4VAL_NONE)
      d->reloc = g4val_reloc_at(ctx, d->ptr_bo, d->ptr_offset);

   const struct g4val_event ev = {
      .type = G4VAL_HOOK_DEREF, .pkt = ctx->pkt, .draw = ctx->draw, .deref = d,
   };
   g4val_emit_event(ctx, &ev);
   return r->ok;
}

/* Location of a pointer dword: field @f of the struct at @r. */
struct loc {
   uint32_t bo;
   uint32_t offset;
};

static struct loc
in_ref(const struct g4val_ref *r, const struct g4val_field *f)
{
   if (r->bo == G4VAL_NONE)
      return (struct loc) { G4VAL_NONE, 0 };
   return (struct loc) { r->bo, (uint32_t)r->offset + 4u * f->dword };
}

/* Field @f (dword @dword_base onwards) of packet @seq. */
static struct loc
in_packet(const struct g4val_ctx *ctx, uint32_t seq, uint32_t dword_base,
          const struct g4val_field *f)
{
   const struct g4val_packet_info *p = g4val_packet_info_get(ctx, seq);
   if (p == NULL)
      return (struct loc) { G4VAL_NONE, 0 };
   return (struct loc) { p->bo_index, p->offset + 4u * (dword_base + f->dword) };
}

static bool
follow(struct g4val_ctx *ctx, enum g4val_deref_kind kind, uint32_t flags,
       uint64_t addr, uint64_t size, uint32_t align, struct loc ptr,
       uint32_t from_seq, uint32_t unit, struct g4val_ref *out)
{
   struct g4val_deref d = {
      .kind = kind,
      .flags = flags,
      .addr = addr,
      .size = (uint32_t)MIN2(size, UINT32_MAX),
      .align = MAX2(align, 1),
      .ptr_bo = ptr.bo,
      .ptr_offset = ptr.offset,
      .from_seq = from_seq,
      .unit = unit,
   };
   g4val_deref(ctx, &d);
   *out = d.ref;
   return d.ref.ok;
}

/* ------------------------------------------------------------------------
 * Extents
 * ------------------------------------------------------------------------ */

static uint32_t
field_width(const struct g4val_field *f)
{
   return (uint32_t)f->hi - f->lo + 1;
}

/* Up to and including the first SEND with End Of Thread at @off. */
static uint64_t
kernel_scan(const struct g4val_capture *cap, uint32_t bo, uint64_t off,
            bool *found)
{
   const struct g4val_bo *b = &cap->bos[bo];
   *found = false;
   if (b->map == NULL || off >= b->size)
      return 16;
   for (uint64_t p = off; p + 16 <= b->size; p += 16) {
      uint32_t insn[4];
      memcpy(insn, b->map + p, sizeof(insn));
      if ((insn[0] & 0x7f) == 0x31 /* SEND */ && (insn[3] >> 31)) {
         *found = true;
         return p + 16 - off;
      }
   }
   return b->size - off;
}

/* Lower bound for a tiled surface of @rows rows from a tile-aligned base:
 * every tile row but the last is whole, the last holds at least one tile
 * (the base may sit at a tile column other than 0, for a mip level or an
 * array slice, so the full width of the last tile row is not certain).
 */
static uint64_t
tiled_extent(uint64_t pitch, uint64_t rows, bool ymajor)
{
   const uint64_t th = ymajor ? 32 : 8;
   const uint64_t tile_rows = (rows + th - 1) / th;
   return (tile_rows - 1) * pitch * th + 4096;
}

/* Message kinds by which a kernel reads a binding-table entry
 * (kernel_surface_reads).
 */
#define READ_SAMPLER  (1u << 0)   /* any sampler message */
#define READ_DP_OWORD (1u << 1)   /* data port OWord block / dual block read */

/* For every binding-table index, the kinds of message the kernel at @k
 * sends to it.  Gen4 SEND (opcode 0x31, no compaction): the message
 * descriptor is dword 3, SFID in bits 27:24 (elk_inst.h, "msg_target"),
 * binding-table index 7:0; data port read message type 13:11 on G45 (0
 * OWord block read, 2 OWord dual block read).
 */
static void
kernel_surface_reads(const struct g4val_ref *k, uint8_t reads[256])
{
   memset(reads, 0, 256);
   if (k->dw == NULL)
      return;
   for (uint64_t p = 0; p + 16 <= k->size; p += 16) {
      const uint32_t *insn = k->dw + p / 4;
      if ((insn[0] & 0x7f) != 0x31)
         continue;
      const uint32_t desc = insn[3];
      const uint32_t sfid = (desc >> 24) & 0xf;
      const uint32_t bti = desc & 0xff;
      if (sfid == 2 /* ELK_SFID_SAMPLER */) {
         reads[bti] |= READ_SAMPLER;
      } else if (sfid == 4 /* ELK_SFID_DATAPORT_READ */) {
         const uint32_t type = (desc >> 11) & 7;
         if (type == 0 || type == 2)
            reads[bti] |= READ_DP_OWORD;
      }
   }
}

/* Lower bound of the LOD-0 extent of a surface from its base.  @reads:
 * the message kinds the stage's kernel reads it with (a buffer is reached
 * further than entries x pitch by them, see below).
 */
static uint64_t
surface_extent(const struct g4val_ctx *ctx, const uint32_t *ss, uint32_t reads)
{
   const uint32_t type = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, SURFACE_TYPE));
   const uint64_t pitch = g4val_get(ss, F(RENDER_SURFACE_STATE, PITCH)) + 1;
   const uint64_t w = g4val_get(ss, F(RENDER_SURFACE_STATE, WIDTH));
   const uint64_t h = g4val_get(ss, F(RENDER_SURFACE_STATE, HEIGHT));
   if (type == SURFTYPE_BUFFER) {
      /* The number of entries minus one: bits [6:0] in Width, [19:7] in
       * Height and [26:20] in Depth, whatever the widths of those fields
       * (PRM-G45 V4 SURFACE_STATE, L6246-6257, L6294, L6398; isl
       * isl_buffer_fill_state, GFX_VER < 7).  Width is a 13-bit field, so
       * shifting Height by the field width counted 64 times too many
       * entries per unit of Height.
       */
      const uint64_t d = g4val_get(ss, F(RENDER_SURFACE_STATE, DEPTH));
      const uint64_t n = ((w & 0x7f) | (h & 0x1fff) << 7 | (d & 0x7f) << 20) + 1;
      uint64_t ext = n * pitch;
      /* The sampler checks bounds per entry and fetches a whole element
       * from the last one (PRM-G45 V4 4.8.1.5, ld: "Input of any value
       * outside of the range returns zero"): with a pitch below the
       * element size it reads past entries x pitch.
       */
      const uint32_t format =
         (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, FORMAT));
      if ((reads & READ_SAMPLER) && format < ISL_NUM_FORMATS &&
          isl_format_is_valid((enum isl_format)format)) {
         const uint64_t bpp =
            isl_format_get_layout((enum isl_format)format)->bpb / 8;
         ext = MAX2(ext, (n - 1) * pitch + bpp);
      }
      /* OWord block and dual block reads ignore the pitch and check bounds
       * with 16-byte elements (PRM-G45 V4 5.10.2, 5.10.3: "An element size
       * (pitch) of 16 bytes is used to determine the size of the buffer
       * for out-of-bounds checking").
       */
      if (reads & READ_DP_OWORD)
         ext = MAX2(ext, n * 16);
      return ext;
   }
   /* Rows of blocks: a 4x4 block of a compressed format is one row of the
    * pitch (an unknown format counts as one pixel high).
    */
   const uint32_t format = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, FORMAT));
   uint32_t bh = 1;
   if (format < ISL_NUM_FORMATS && isl_format_is_valid((enum isl_format)format))
      bh = MAX2(isl_format_get_layout((enum isl_format)format)->bh, 1);
   const uint64_t rows = DIV_ROUND_UP(h + 1, bh);
   if (g4val_get_bool(ss, F(RENDER_SURFACE_STATE, TILED)))
      return tiled_extent(pitch, rows,
                          g4val_get(ss, F(RENDER_SURFACE_STATE, TILE_WALK)) != 0);
   return pitch * (rows - 1) + MIN2(w + 1, pitch);
}

static uint64_t
depth_extent(const struct g4val_ctx *ctx, const uint32_t *db)
{
   const uint64_t pitch = g4val_get(db, F(3DSTATE_DEPTH_BUFFER, PITCH)) + 1;
   const uint64_t w = g4val_get(db, F(3DSTATE_DEPTH_BUFFER, WIDTH)) + 1;
   const uint64_t rows = g4val_get(db, F(3DSTATE_DEPTH_BUFFER, HEIGHT)) + 1;
   if (g4val_get_bool(db, F(3DSTATE_DEPTH_BUFFER, TILED)))
      return tiled_extent(pitch, rows,
                          g4val_get(db, F(3DSTATE_DEPTH_BUFFER, TILE_WALK)) != 0);
   return pitch * (rows - 1) + MIN2(w, pitch);
}

/* ------------------------------------------------------------------------
 * Draw resolution
 * ------------------------------------------------------------------------ */

static const uint16_t pp_field[G4VAL_UNIT_COUNT] = {
   G4VAL_F_3DSTATE_PIPELINED_POINTERS_VS, G4VAL_F_3DSTATE_PIPELINED_POINTERS_GS,
   G4VAL_F_3DSTATE_PIPELINED_POINTERS_CLIP, G4VAL_F_3DSTATE_PIPELINED_POINTERS_SF,
   G4VAL_F_3DSTATE_PIPELINED_POINTERS_WM, G4VAL_F_3DSTATE_PIPELINED_POINTERS_CC,
};

static const enum g4val_struct unit_struct[G4VAL_UNIT_COUNT] = {
   G4VAL_STRUCT_VS_STATE, G4VAL_STRUCT_GS_STATE, G4VAL_STRUCT_CLIP_STATE,
   G4VAL_STRUCT_SF_STATE, G4VAL_STRUCT_WM_STATE, G4VAL_STRUCT_COLOR_CALC_STATE,
};

/* Per-stage fields: kernel pointer, scratch base, scratch size, threads. */
static const struct {
   uint16_t ksp, scratch_base, scratch_space, threads;
} stage_fields[G4VAL_STAGE_COUNT] = {
   { G4VAL_F_VS_STATE_KSP, G4VAL_F_VS_STATE_SCRATCH_BASE,
     G4VAL_F_VS_STATE_SCRATCH_SPACE, G4VAL_F_VS_STATE_MAX_THREADS },
   { G4VAL_F_GS_STATE_KSP, G4VAL_F_GS_STATE_SCRATCH_BASE,
     G4VAL_F_GS_STATE_SCRATCH_SPACE, G4VAL_F_GS_STATE_MAX_THREADS },
   { G4VAL_F_CLIP_STATE_KSP, G4VAL_F_CLIP_STATE_SCRATCH_BASE,
     G4VAL_F_CLIP_STATE_SCRATCH_SPACE, G4VAL_F_CLIP_STATE_MAX_THREADS },
   { G4VAL_F_SF_STATE_KSP, G4VAL_F_SF_STATE_SCRATCH_BASE,
     G4VAL_F_SF_STATE_SCRATCH_SPACE, G4VAL_F_SF_STATE_MAX_THREADS },
   { G4VAL_F_WM_STATE_KSP0, G4VAL_F_WM_STATE_SCRATCH_BASE,
     G4VAL_F_WM_STATE_SCRATCH_SPACE, G4VAL_F_WM_STATE_MAX_THREADS },
};

static void
resolve_kernel(struct g4val_ctx *ctx, struct g4val_draw *draw, unsigned u)
{
   const struct g4val_ref *unit = &draw->unit[u];
   const struct g4val_field *f = &ctx->spec->field[stage_fields[u].ksp];
   const uint64_t addr = g4val_get_addr(unit->dw, f);

   uint64_t size = 16;
   uint32_t flags = G4VAL_DEREF_F_EXTENT_UNKNOWN;
   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(ctx->cap, addr, &off);
   if (bo != G4VAL_NONE) {
      const uint32_t k = g4val_ann_kernel_at(ctx, bo, off);
      if (k != G4VAL_NONE) {
         size = MAX2(ctx->cap->ann->kernels[k].size, 1);
         flags = 0;
      } else {
         bool found;
         size = kernel_scan(ctx->cap, bo, off, &found);
      }
   }
   follow(ctx, G4VAL_DEREF_KERNEL, flags, addr, size, 64, in_ref(unit, f),
          ctx->state.pp.seq, u, &draw->kernel[u]);
}

static void
resolve_scratch(struct g4val_ctx *ctx, struct g4val_draw *draw, unsigned u)
{
   const struct g4val_ref *unit = &draw->unit[u];
   const struct g4val_field *fb = &ctx->spec->field[stage_fields[u].scratch_base];
   const uint64_t base = g4val_get_addr(unit->dw, fb);
   if (base == 0)
      return;
   const uint32_t space = MIN2((uint32_t)g4val_get(unit->dw,
                                  &ctx->spec->field[stage_fields[u].scratch_space]), 11);
   const uint64_t threads =
      g4val_get(unit->dw, &ctx->spec->field[stage_fields[u].threads]) + 1;
   follow(ctx, G4VAL_DEREF_SCRATCH, G4VAL_DEREF_F_WRITE, base,
          (1024ull << space) * threads, 1024, in_ref(unit, fb),
          ctx->state.pp.seq, u, &draw->scratch[u]);
}

static void
resolve_viewport(struct g4val_ctx *ctx, const struct g4val_ref *unit,
                 const struct g4val_field *f, enum g4val_struct vp, unsigned u,
                 struct g4val_ref *out)
{
   follow(ctx, G4VAL_DEREF_VIEWPORT, 0, g4val_get_addr(unit->dw, f),
          4ull * ctx->spec->struct_length[vp], 32, in_ref(unit, f),
          ctx->state.pp.seq, u, out);
}

static void
resolve_samplers(struct g4val_ctx *ctx, struct g4val_draw *draw,
                 enum g4val_bt bt, unsigned u, const struct g4val_field *count_f,
                 const struct g4val_field *ptr_f)
{
   const struct g4val_ref *unit = &draw->unit[u];
   const uint32_t groups = (uint32_t)g4val_get(unit->dw, count_f);
   if (groups == 0)
      return;
   const uint64_t addr = g4val_get_addr(unit->dw, ptr_f);

   uint32_t entries = (groups - 1) * 4 + 1;
   uint32_t flags = G4VAL_DEREF_F_EXTENT_UNKNOWN;
   uint64_t off;
   const uint32_t bo = g4val_capture_find_addr(ctx->cap, addr, &off);
   if (bo != G4VAL_NONE) {
      const uint32_t a = g4val_ann_alloc_at(ctx, bo, off);
      if (a != G4VAL_NONE) {
         const struct g4val_cap_ann_alloc *al = &ctx->cap->ann->allocs[a];
         const uint64_t room = al->offset + al->size - off;
         entries = (uint32_t)MAX2(MIN2(room / 16, groups * 4ull), 1);
         flags = 0;
      }
   }
   struct g4val_ref *table = &draw->sampler_table[bt];
   follow(ctx, G4VAL_DEREF_SAMPLER_TABLE, flags, addr, 16ull * entries, 32,
          in_ref(unit, ptr_f), ctx->state.pp.seq, u, table);
   if (table->dw == NULL)
      return;

   struct g4val_sampler_use *uses =
      rzalloc_array(ctx->draw_mem, struct g4val_sampler_use, entries);
   if (uses == NULL)
      return;
   const struct g4val_cap_ann_draw *ad =
      draw->ann_draw != G4VAL_NONE ? &ctx->cap->ann->draws[draw->ann_draw] : NULL;
   const uint8_t stage = bt == G4VAL_BT_VS ? G4VAL_ANN_STAGE_VS : G4VAL_ANN_STAGE_WM;
   const struct g4val_field *bcp = F(SAMPLER_STATE, BORDER_COLOR_POINTER);
   for (uint32_t i = 0; i < entries; i++) {
      struct g4val_sampler_use *s = &uses[i];
      s->bt = bt;
      s->index = i;
      s->state = *table;
      s->state.addr = table->addr + 16ull * i;
      s->state.offset = table->offset + 16ull * i;
      s->state.size = 16;
      s->state.dw = table->dw + 4 * i;
      s->surface = G4VAL_NONE;
      for (uint32_t p = 0; ad != NULL && p < ad->pair_count; p++) {
         const struct g4val_ann_pair *pair = &ad->pairs[p];
         if (pair->stage == stage && pair->sampler == i &&
             !(pair->flags & G4VAL_ANN_PAIR_LD)) {
            s->surface = pair->surface;
            s->pair_flags = pair->flags;
         }
      }
      unresolved(&s->border);
      if (!g4val_get_bool(s->state.dw, F(SAMPLER_STATE, DISABLE))) {
         follow(ctx, G4VAL_DEREF_BORDER_COLOR, 0,
                g4val_get_addr(s->state.dw, bcp),
                4ull * ctx->spec->struct_length[G4VAL_STRUCT_SAMPLER_BORDER_COLOR_STATE],
                32, in_ref(&s->state, bcp), ctx->state.pp.seq, u, &s->border);
      }
   }
   draw->samplers[bt] = uses;
   draw->sampler_count[bt] = entries;
}

static void
resolve_binding_table(struct g4val_ctx *ctx, struct g4val_draw *draw,
                      enum g4val_bt bt, unsigned u,
                      const struct g4val_field *count_f)
{
   const struct g4val_state *s = &ctx->state;
   const uint32_t count = (uint32_t)g4val_get(draw->unit[u].dw, count_f);
   if (count == 0 || !s->btp.valid || !s->sba.valid)
      return;
   const struct g4val_field *bf = bt == G4VAL_BT_VS ?
      F(3DSTATE_BINDING_TABLE_POINTERS, VS) : F(3DSTATE_BINDING_TABLE_POINTERS, PS);
   const uint32_t bt_off = s->bt_offset[bt == G4VAL_BT_VS ? 0 : 4];
   struct g4val_ref *table = &draw->bt[bt];
   follow(ctx, G4VAL_DEREF_BINDING_TABLE, G4VAL_DEREF_F_SURFACE_RELATIVE,
          s->surface_base + bt_off, 4ull * count, 32,
          in_packet(ctx, s->btp.seq, 0, bf), s->btp.seq, u, table);
   if (table->dw == NULL)
      return;

   struct g4val_surface_use *uses =
      rzalloc_array(ctx->draw_mem, struct g4val_surface_use, count);
   if (uses == NULL)
      return;
   const uint32_t ss_size =
      4 * ctx->spec->struct_length[G4VAL_STRUCT_RENDER_SURFACE_STATE];
   const struct g4val_field *basef = F(RENDER_SURFACE_STATE, BASE);
   uint8_t reads[256];
   kernel_surface_reads(&draw->kernel[u], reads);
   for (uint32_t i = 0; i < count; i++) {
      struct g4val_surface_use *su = &uses[i];
      su->bt = bt;
      su->index = i;
      su->entry = table->dw[i];
      su->rt_known = draw->rt_count != G4VAL_NONE;
      su->is_rt = bt == G4VAL_BT_PS && su->rt_known && i < draw->rt_count;
      unresolved(&su->ss);
      unresolved(&su->base);
      if (su->entry == 0) {
         su->null = true;
         continue;
      }
      const struct loc entry_loc = { table->bo, (uint32_t)table->offset + 4 * i };
      follow(ctx, G4VAL_DEREF_SURFACE_STATE, G4VAL_DEREF_F_SURFACE_RELATIVE,
             s->surface_base + su->entry, ss_size, 32, entry_loc, s->btp.seq, u,
             &su->ss);
      if (su->ss.dw == NULL)
         continue;
      if (g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, SURFACE_TYPE)) == SURFTYPE_NULL) {
         su->null = true;
         continue;
      }
      follow(ctx, G4VAL_DEREF_SURFACE,
             G4VAL_DEREF_F_EXTENT_UNKNOWN | (su->is_rt ? G4VAL_DEREF_F_WRITE : 0),
             g4val_get_addr(su->ss.dw, basef),
             surface_extent(ctx, su->ss.dw, i < 256 ? reads[i] : 0), 1,
             in_ref(&su->ss, basef), s->btp.seq, u, &su->base);
   }
   draw->surfaces[bt] = uses;
   draw->surface_count[bt] = count;
}

static void
resolve_units(struct g4val_ctx *ctx, struct g4val_draw *draw)
{
   const struct g4val_state *s = &ctx->state;
   draw->unit_enabled[G4VAL_UNIT_VS] = true;
   draw->unit_enabled[G4VAL_UNIT_GS] = s->gs_enable;
   draw->unit_enabled[G4VAL_UNIT_CLIP] = s->clip_enable;
   draw->unit_enabled[G4VAL_UNIT_SF] = true;
   draw->unit_enabled[G4VAL_UNIT_WM] = true;
   draw->unit_enabled[G4VAL_UNIT_CC] = true;
   if (!s->pp.valid)
      return;

   for (unsigned u = 0; u < G4VAL_UNIT_COUNT; u++) {
      if (!draw->unit_enabled[u])
         continue;
      const struct g4val_field *f = &ctx->spec->field[pp_field[u]];
      follow(ctx, G4VAL_DEREF_UNIT_STATE, 0, s->unit_addr[u],
             4ull * ctx->spec->struct_length[unit_struct[u]],
             u == G4VAL_UNIT_CC ? 64 : 32, in_packet(ctx, s->pp.seq, 0, f),
             s->pp.seq, u, &draw->unit[u]);
   }

   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      const uint32_t *dw = draw->unit[u].dw;
      if (!draw->unit_enabled[u] || dw == NULL)
         continue;
      bool runs = true;
      if (u == G4VAL_UNIT_VS)
         runs = g4val_get_bool(dw, F(VS_STATE, ENABLE));
      else if (u == G4VAL_UNIT_WM)
         runs = g4val_get_bool(dw, F(WM_STATE, THREAD_DISPATCH));
      if (runs)
         resolve_kernel(ctx, draw, u);
      resolve_scratch(ctx, draw, u);
   }

   const struct g4val_ref *sf = &draw->unit[G4VAL_UNIT_SF];
   const struct g4val_ref *clip = &draw->unit[G4VAL_UNIT_CLIP];
   const struct g4val_ref *cc = &draw->unit[G4VAL_UNIT_CC];
   if (sf->dw != NULL)
      resolve_viewport(ctx, sf, F(SF_STATE, VIEWPORT_POINTER),
                       G4VAL_STRUCT_SF_VIEWPORT, G4VAL_UNIT_SF, &draw->sf_vp);
   if (clip->dw != NULL)
      resolve_viewport(ctx, clip, F(CLIP_STATE, VIEWPORT_POINTER),
                       G4VAL_STRUCT_CLIP_VIEWPORT, G4VAL_UNIT_CLIP, &draw->clip_vp);
   if (cc->dw != NULL)
      resolve_viewport(ctx, cc, F(COLOR_CALC_STATE, CC_VIEWPORT_POINTER),
                       G4VAL_STRUCT_CC_VIEWPORT, G4VAL_UNIT_CC, &draw->cc_vp);

   if (draw->unit[G4VAL_UNIT_VS].dw != NULL) {
      resolve_binding_table(ctx, draw, G4VAL_BT_VS, G4VAL_UNIT_VS,
                            F(VS_STATE, BT_ENTRY_COUNT));
      resolve_samplers(ctx, draw, G4VAL_BT_VS, G4VAL_UNIT_VS,
                       F(VS_STATE, SAMPLER_COUNT), F(VS_STATE, SAMPLER_POINTER));
   }
   if (draw->unit[G4VAL_UNIT_WM].dw != NULL) {
      resolve_binding_table(ctx, draw, G4VAL_BT_PS, G4VAL_UNIT_WM,
                            F(WM_STATE, BT_ENTRY_COUNT));
      resolve_samplers(ctx, draw, G4VAL_BT_PS, G4VAL_UNIT_WM,
                       F(WM_STATE, SAMPLER_COUNT), F(WM_STATE, SAMPLER_POINTER));
   }
}

static void
resolve_depth(struct g4val_ctx *ctx, struct g4val_draw *draw)
{
   const struct g4val_state *s = &ctx->state;
   if (!s->depth.valid)
      return;
   const uint32_t *db = s->depth_dw;
   if (g4val_get(db, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE)) == SURFTYPE_NULL)
      return;
   /* Written when CC writes depth or stencil, or when CC is unknown. */
   bool write = true;
   const uint32_t *cc = draw->unit[G4VAL_UNIT_CC].dw;
   if (cc != NULL) {
      write = g4val_get_bool(cc, F(COLOR_CALC_STATE, DEPTH_WRITE)) ||
              (g4val_get_bool(cc, F(COLOR_CALC_STATE, STENCIL_TEST)) &&
               g4val_get_bool(cc, F(COLOR_CALC_STATE, STENCIL_WRITE)));
   }
   const struct g4val_field *bf = F(3DSTATE_DEPTH_BUFFER, BASE);
   follow(ctx, G4VAL_DEREF_DEPTH_BUFFER,
          G4VAL_DEREF_F_EXTENT_UNKNOWN | (write ? G4VAL_DEREF_F_WRITE : 0),
          g4val_get_addr(db, bf), depth_extent(ctx, db), 1,
          in_packet(ctx, s->depth.seq, 0, bf), s->depth.seq, G4VAL_NONE,
          &draw->depth);
}

/* Dword index, in the 3DSTATE_VERTEX_BUFFERS packet @seq, of the last
 * entry for VB @index (the one in force), or 0 if not found.
 */
static uint32_t
vb_entry_dword(const struct g4val_ctx *ctx, uint32_t seq, uint32_t index)
{
   const struct g4val_packet_info *p = g4val_packet_info_get(ctx, seq);
   if (p == NULL)
      return 0;
   const uint32_t *h = g4val_capture_ptr(ctx->cap, p->bo_index, p->offset, 4);
   if (h == NULL)
      return 0;
   const uint32_t ndw = (uint32_t)g4val_get(h, F(3DSTATE_VERTEX_BUFFERS, DWORD_LENGTH)) + 2;
   const uint32_t *dw = g4val_capture_ptr(ctx->cap, p->bo_index, p->offset, 4ull * ndw);
   if (dw == NULL)
      return 0;
   uint32_t found = 0;
   for (uint32_t e = 1; e + 4 <= ndw; e += 4) {
      if (g4val_get(dw + e, F(VERTEX_BUFFER_STATE, INDEX)) == index)
         found = e;
   }
   return found;
}

static void
resolve_vertex(struct g4val_ctx *ctx, struct g4val_draw *draw)
{
   const struct g4val_state *s = &ctx->state;
   for (unsigned i = 0; i < G4VAL_MAX_VB; i++)
      unresolved(&draw->vb[i]);
   unresolved(&draw->ib);
   if (!s->ve.valid)
      return;

   draw->ve_count = s->ve_count;
   uint32_t max_off[G4VAL_MAX_VB] = { 0 };
   for (uint32_t e = 0; e < s->ve_count; e++) {
      const uint32_t *ve = s->ve_dw + 2 * e;
      if (!g4val_get_bool(ve, F(VERTEX_ELEMENT_STATE, VALID)))
         continue;
      const uint32_t index = (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, VB_INDEX));
      if (index >= G4VAL_MAX_VB)
         continue;
      draw->vb_used |= 1u << index;
      max_off[index] = MAX2(max_off[index],
                            (uint32_t)g4val_get(ve, F(VERTEX_ELEMENT_STATE, SRC_OFFSET)));
   }

   const struct g4val_field *startf = F(VERTEX_BUFFER_STATE, START);
   for (unsigned i = 0; i < G4VAL_MAX_VB; i++) {
      if (!(draw->vb_used & (1u << i)) || !s->vb[i].valid)
         continue;
      const uint32_t *vb = s->vb_dw[i];
      const uint64_t pitch = g4val_get(vb, F(VERTEX_BUFFER_STATE, PITCH));
      const uint64_t max_index = g4val_get(vb, F(VERTEX_BUFFER_STATE, MAX_INDEX));
      const uint64_t size = max_index * pitch + max_off[i] + 1;
      follow(ctx, G4VAL_DEREF_VERTEX_BUFFER, G4VAL_DEREF_F_EXTENT_UNKNOWN,
             g4val_get_addr(vb, startf), size, 1,
             in_packet(ctx, s->vb[i].seq, vb_entry_dword(ctx, s->vb[i].seq, i), startf),
             s->vb[i].seq, G4VAL_NONE, &draw->vb[i]);
   }

   const bool random = draw->skipped ||
      g4val_get(draw->prim->dw, F(3DPRIMITIVE, ACCESS_TYPE)) == 1;
   if (random && s->ib.valid) {
      const struct g4val_field *sf = F(3DSTATE_INDEX_BUFFER, START);
      const uint64_t start = g4val_get_addr(s->ib_dw, sf);
      const uint64_t end = g4val_get_addr(s->ib_dw, F(3DSTATE_INDEX_BUFFER, END));
      const uint32_t fmt = (uint32_t)g4val_get(s->ib_dw, F(3DSTATE_INDEX_BUFFER, FORMAT));
      const uint32_t isz = 1u << MIN2(fmt, 2);
      follow(ctx, G4VAL_DEREF_INDEX_BUFFER, 0, start,
             end >= start ? end - start + 1 : isz, isz,
             in_packet(ctx, s->ib.seq, 0, sf), s->ib.seq, G4VAL_NONE, &draw->ib);
   }
}

int
g4val_resolve_draw(struct g4val_ctx *ctx, struct g4val_draw *draw)
{
   const struct g4val_state *s = &ctx->state;
   for (unsigned u = 0; u < G4VAL_UNIT_COUNT; u++)
      unresolved(&draw->unit[u]);
   for (unsigned u = 0; u < G4VAL_STAGE_COUNT; u++) {
      unresolved(&draw->kernel[u]);
      unresolved(&draw->scratch[u]);
   }
   unresolved(&draw->sf_vp);
   unresolved(&draw->clip_vp);
   unresolved(&draw->cc_vp);
   for (unsigned bt = 0; bt < G4VAL_BT_COUNT; bt++) {
      unresolved(&draw->bt[bt]);
      unresolved(&draw->sampler_table[bt]);
   }
   unresolved(&draw->curbe);
   unresolved(&draw->depth);

   draw->ann_draw = draw->prim != NULL ?
      g4val_ann_draw_at(ctx, draw->prim->bo_index, draw->prim->offset) : G4VAL_NONE;
   draw->rt_count = draw->ann_draw != G4VAL_NONE ?
      ctx->cap->ann->draws[draw->ann_draw].rt_count : G4VAL_NONE;

   resolve_units(ctx, draw);

   if (s->curbe.valid && s->curbe_valid) {
      const struct g4val_field *af = F(CONSTANT_BUFFER, ADDRESS);
      draw->curbe_units = s->curbe_length + 1;
      follow(ctx, G4VAL_DEREF_CURBE, 0, s->curbe_addr, 64ull * draw->curbe_units,
             64, in_packet(ctx, s->curbe.seq, 0, af), s->curbe.seq, G4VAL_NONE,
             &draw->curbe);
   }

   resolve_depth(ctx, draw);
   resolve_vertex(ctx, draw);
   return G4VAL_OK;
}

/* ------------------------------------------------------------------------
 * BLT resolution
 * ------------------------------------------------------------------------ */

static int64_t
get_sv(const uint32_t *dw, const struct g4val_field *f)
{
   return f->type == G4VAL_TYPE_INT ? g4val_get_signed(dw, f) : (int64_t)g4val_get(dw, f);
}

/* Bytes from the base to the end of the last pixel of a @w x @h rectangle
 * at (@x, @y); 0 when it is empty or negative.
 */
static uint64_t
blt_extent(int64_t x, int64_t y, int64_t w, int64_t h, int64_t pitch,
           uint32_t cpp, bool tiled)
{
   if (w <= 0 || h <= 0 || x < 0 || y < 0 || pitch <= 0)
      return 0;
   if (tiled) {
      /* X tiles: 512 bytes x 8 rows, 4 KiB, row-major across the pitch.
       * The base is tile aligned; the last tile row is touched up to the
       * last tile column the rectangle reaches.
       */
      const uint64_t tile_rows = (uint64_t)(y + h + 7) / 8;
      const uint64_t tile_cols = ((uint64_t)(x + w) * cpp + 511) / 512;
      return (tile_rows - 1) * (uint64_t)pitch * 8 + tile_cols * 4096;
   }
   return (uint64_t)pitch * (uint64_t)(y + h - 1) + (uint64_t)(x + w) * cpp;
}

int
g4val_resolve_blt(struct g4val_ctx *ctx, const struct g4val_packet *pkt,
                  struct g4val_blt *blt)
{
   static const uint32_t cpp_of[4] = { 1, 2, 2, 4 };
   const uint32_t *dw = pkt->dw;
   memset(blt, 0, sizeof(*blt));
   blt->pkt = pkt;
   blt->cmd = pkt->cmd;
   unresolved(&blt->dst);
   unresolved(&blt->src);

   const struct g4val_field *dst_base, *src_base = NULL;
   int64_t dst_pitch, src_pitch = 0;
   if (pkt->cmd == G4VAL_CMD_XY_COLOR_BLT) {
      blt->dst_tiled = g4val_get_bool(dw, F(XY_COLOR_BLT, TILING));
      dst_pitch = get_sv(dw, F(XY_COLOR_BLT, DST_PITCH));
      blt->cpp = cpp_of[g4val_get(dw, F(XY_COLOR_BLT, COLOR_DEPTH)) & 3];
      blt->x1 = (int32_t)get_sv(dw, F(XY_COLOR_BLT, DST_X1));
      blt->y1 = (int32_t)get_sv(dw, F(XY_COLOR_BLT, DST_Y1));
      blt->x2 = (int32_t)get_sv(dw, F(XY_COLOR_BLT, DST_X2));
      blt->y2 = (int32_t)get_sv(dw, F(XY_COLOR_BLT, DST_Y2));
      dst_base = F(XY_COLOR_BLT, DST_BASE);
   } else {
      blt->dst_tiled = g4val_get_bool(dw, F(XY_SRC_COPY_BLT, DST_TILING));
      blt->src_tiled = g4val_get_bool(dw, F(XY_SRC_COPY_BLT, SRC_TILING));
      dst_pitch = get_sv(dw, F(XY_SRC_COPY_BLT, DST_PITCH));
      src_pitch = get_sv(dw, F(XY_SRC_COPY_BLT, SRC_PITCH));
      blt->cpp = cpp_of[g4val_get(dw, F(XY_SRC_COPY_BLT, COLOR_DEPTH)) & 3];
      blt->x1 = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, DST_X1));
      blt->y1 = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, DST_Y1));
      blt->x2 = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, DST_X2));
      blt->y2 = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, DST_Y2));
      blt->src_x = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, SRC_X1));
      blt->src_y = (int32_t)get_sv(dw, F(XY_SRC_COPY_BLT, SRC_Y1));
      dst_base = F(XY_SRC_COPY_BLT, DST_BASE);
      src_base = F(XY_SRC_COPY_BLT, SRC_BASE);
   }
   /* Tiled pitches are in dwords. */
   if (blt->dst_tiled)
      dst_pitch *= 4;
   if (blt->src_tiled)
      src_pitch *= 4;
   blt->dst_pitch = (uint32_t)(dst_pitch < 0 ? -dst_pitch : dst_pitch);
   blt->src_pitch = (uint32_t)(src_pitch < 0 ? -src_pitch : src_pitch);

   const int64_t w = (int64_t)blt->x2 - blt->x1, h = (int64_t)blt->y2 - blt->y1;
   uint64_t size = blt_extent(blt->x1, blt->y1, w, h, dst_pitch, blt->cpp,
                              blt->dst_tiled);
   follow(ctx, G4VAL_DEREF_BLT_DST,
          G4VAL_DEREF_F_WRITE | (size == 0 ? G4VAL_DEREF_F_EXTENT_UNKNOWN : 0),
          g4val_get_addr(dw, dst_base), MAX2(size, 1), 1,
          (struct loc) { pkt->bo_index, pkt->offset + 4u * dst_base->dword },
          pkt->seq, G4VAL_NONE, &blt->dst);
   if (src_base != NULL) {
      size = blt_extent(blt->src_x, blt->src_y, w, h, src_pitch, blt->cpp,
                        blt->src_tiled);
      follow(ctx, G4VAL_DEREF_BLT_SRC,
             size == 0 ? G4VAL_DEREF_F_EXTENT_UNKNOWN : 0,
             g4val_get_addr(dw, src_base), MAX2(size, 1), 1,
             (struct loc) { pkt->bo_index, pkt->offset + 4u * src_base->dword },
             pkt->seq, G4VAL_NONE, &blt->src);
   }
   return G4VAL_OK;
}

/* ------------------------------------------------------------------------
 * Rules K-03, K-05, K-06 (hook DEREF)
 * ------------------------------------------------------------------------ */

static const char *
unit_suffix(const struct g4val_deref *d, char *buf, size_t size)
{
   if (d->unit < G4VAL_UNIT_COUNT)
      snprintf(buf, size, " (%s)", unit_names[d->unit]);
   else
      buf[0] = '\0';
   return buf;
}

void
g4val_check_K_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_deref *d = ev->deref;
   if (d->ref.bo != G4VAL_NONE)
      return;
   char u[16];
   g4val_finding(ctx, G4VAL_RULE_K_03, NULL, d->from_seq,
                 "%s%s pointer 0x%08" PRIx64 " lands in no object of this execbuf",
                 g4val_deref_kind_name(d->kind), unit_suffix(d, u, sizeof(u)),
                 d->addr);
}

/* Kinds that are one state allocation each and must start at its start. */
static bool
is_state_struct(enum g4val_deref_kind kind)
{
   switch (kind) {
   case G4VAL_DEREF_UNIT_STATE:
   case G4VAL_DEREF_VIEWPORT:
   case G4VAL_DEREF_SAMPLER_TABLE:
   case G4VAL_DEREF_BORDER_COLOR:
   case G4VAL_DEREF_BINDING_TABLE:
   case G4VAL_DEREF_SURFACE_STATE:
   case G4VAL_DEREF_CURBE:
      return true;
   default:
      return false;
   }
}

void
g4val_check_K_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_deref *d = ev->deref;
   const struct g4val_ref *r = &d->ref;
   if (r->bo == G4VAL_NONE)
      return;
   const struct g4val_bo *bo = &ctx->cap->bos[r->bo];
   const uint64_t end = r->offset + d->size;
   const uint64_t used = bo->used != 0 ? MIN2(bo->used, bo->size) : bo->size;
   char u[16];
   unit_suffix(d, u, sizeof(u));

   if (end > bo->size) {
      g4val_finding(ctx, G4VAL_RULE_K_05, NULL, d->from_seq,
                    "%s%s [+0x%" PRIx64 ", +0x%" PRIx64 ") runs past the end of "
                    "object %u (size 0x%" PRIx64 ")",
                    g4val_deref_kind_name(d->kind), u, r->offset, end, r->bo,
                    bo->size);
      return;
   }
   if (end > used) {
      g4val_finding(ctx, G4VAL_RULE_K_05, NULL, d->from_seq,
                    "%s%s [+0x%" PRIx64 ", +0x%" PRIx64 ") of object %u reaches "
                    "past its written bytes (used 0x%" PRIx64 "%s)",
                    g4val_deref_kind_name(d->kind), u, r->offset, end, r->bo,
                    used, (bo->flags & G4VAL_BO_USED_ANNOTATED) ? ", annotated" : "");
      return;
   }
   if (!g4val_ann_has_allocs(ctx, r->bo))
      return;
   if (r->alloc == G4VAL_NONE) {
      g4val_finding(ctx, G4VAL_RULE_K_05, NULL, d->from_seq,
                    "%s%s at +0x%" PRIx64 " of object %u is in no annotated "
                    "state allocation", g4val_deref_kind_name(d->kind), u,
                    r->offset, r->bo);
      return;
   }
   const struct g4val_cap_ann_alloc *al = &ctx->cap->ann->allocs[r->alloc];
   char site[256];
   g4val_capture_site_string(ctx->cap, al->site, site, sizeof(site));
   if (end > (uint64_t)al->offset + al->size) {
      g4val_finding(ctx, G4VAL_RULE_K_05, NULL, d->from_seq,
                    "%s%s [+0x%" PRIx64 ", +0x%" PRIx64 ") of object %u runs past "
                    "the allocation [+0x%x, +0x%x) from %s",
                    g4val_deref_kind_name(d->kind), u, r->offset, end, r->bo,
                    al->offset, al->offset + al->size, site);
   } else if (is_state_struct(d->kind) && r->offset != al->offset) {
      g4val_finding(ctx, G4VAL_RULE_K_05, NULL, d->from_seq,
                    "%s%s at +0x%" PRIx64 " of object %u starts inside the "
                    "allocation at +0x%x from %s, not at its start",
                    g4val_deref_kind_name(d->kind), u, r->offset, r->bo,
                    al->offset, site);
   }
}

void
g4val_check_K_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_deref *d = ev->deref;
   const struct g4val_state *s = &ctx->state;
   if (!is_state_struct(d->kind) || d->ref.bo == G4VAL_NONE ||
       !s->sba.valid || s->surface_bo == G4VAL_NONE || d->ref.bo == s->surface_bo)
      return;
   char u[16];
   g4val_finding(ctx, G4VAL_RULE_K_06, NULL, s->sba.seq,
                 "%s%s at 0x%08" PRIx64 " is in object %u, but the STATE_BASE_ADDRESS "
                 "in force (packet %u) names object %u as the state object",
                 g4val_deref_kind_name(d->kind), unit_suffix(d, u, sizeof(u)),
                 d->addr, d->ref.bo, s->sba.seq, s->surface_bo);
}
