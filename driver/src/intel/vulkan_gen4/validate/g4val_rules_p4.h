/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Helpers shared by the U, S, M and B rules
 * (g4val_rules_unit.c, g4val_rules_surf.c, g4val_rules_blt.c); not part of
 * the contract between packages.
 *
 * Draw facts: which PS binding-table entries a draw writes as render
 * targets, which surface each sampler is used with and by which kind of
 * message.  From the annotation when the capture has one (rt_count and the
 * sampler/surface pairs of the draw), else from the kernels themselves:
 * every SEND of the VS and WM kernel up to the end of the extent the
 * resolver found (first SEND with End Of Thread) is decoded.  On Gen4 the
 * message descriptor of a SEND is an immediate (PRM G45 V4 s.2,
 * elk_inst.h): binding-table index 7:0, sampler 11:8 and message type 15:12
 * (G45) for the sampler; message type 14:12 (4 = render target write) and
 * control 10:8 (2, 3 = SIMD8 dual source) for the data port write.  The
 * kind of a sampler message follows the G45 message table (PRM V4 s.4.10,
 * PDF p.160): type, message length and SIMD width.
 *
 * Format capabilities on G45: isl's table evaluated at verx10 45, with the
 * differences the PRM's own table (V4 s.4.7.2.1.1, PDF pp.130-135) shows
 * applied (see p4_format()).
 */

#ifndef G4VAL_RULES_P4_H
#define G4VAL_RULES_P4_H

#include <string.h>

#include "util/bitscan.h"

#include "g4val_priv.h"

#define SURFTYPE_1D     0
#define SURFTYPE_2D     1
#define SURFTYPE_3D     2
#define SURFTYPE_CUBE   3
#define SURFTYPE_BUFFER 4
#define SURFTYPE_NULL   7

enum p4_msg {
   P4_MSG_SAMPLE = 0,       /* sample, sample_b, sample_l, sample_g, killpix */
   P4_MSG_COMPARE,          /* sample_c, sample_b_c, sample_l_c */
   P4_MSG_LD,               /* ld: no sampler state */
   P4_MSG_RESINFO,          /* resinfo: no sampler state */
};

struct p4_pair {
   uint8_t bt;              /* enum g4val_bt */
   uint8_t surface;         /* binding-table index */
   uint8_t sampler;         /* sampler index */
   uint8_t kind;            /* enum p4_msg */
};

#define P4_MAX_PAIRS 64

struct p4_facts {
   uint32_t ordinal;        /* draw ordinal + 1 the facts belong to */
   bool rt_known;           /* rt_mask is the complete set */
   uint32_t rt_mask[8];     /* PS binding-table entries written as RTs */
   bool dual_src_known;
   bool dual_src;           /* a dual-source render target write */
   bool pairs_known;        /* pairs[] is the complete set */
   uint32_t pair_count;
   struct p4_pair pairs[P4_MAX_PAIRS];
   bool from_kernel;        /* decoded from the kernels, not annotated */
};

/* Facts of @draw (computed once per draw, kept under ctx->draw_mem). */
const struct p4_facts *p4_facts(struct g4val_ctx *ctx,
                                const struct g4val_draw *draw);

static inline bool
p4_is_rt(const struct p4_facts *f, uint32_t index)
{
   return f->rt_known && index < 256 &&
          (f->rt_mask[index / 32] >> (index % 32)) & 1;
}

/* Number of PS entries the facts mark as render targets. */
uint32_t p4_rt_count(const struct p4_facts *f);

/* The PS / VS binding-table entry @index of @draw, or NULL. */
static inline const struct g4val_surface_use *
p4_surface(const struct g4val_draw *draw, enum g4val_bt bt, uint32_t index)
{
   if (index >= draw->surface_count[bt] || draw->surfaces[bt] == NULL)
      return NULL;
   return &draw->surfaces[bt][index];
}

/* Format capabilities on G45. */
struct p4_format {
   bool known;              /* a format isl knows */
   bool sample, filter, render, blend;
   bool integer;            /* a UINT or SINT channel */
   bool unorm;              /* every channel UNORM, not sRGB */
   bool unorm_or_float;     /* every channel UNORM (sRGB too) or FLOAT */
   uint32_t bpb;            /* bits per block */
   uint32_t bw, bh;         /* block width and height */
   const char *name;
};
void p4_format(uint32_t format, struct p4_format *out);

/* Bytes per element for the X/Y Offset rules (0 when the format has no
 * 8/16/32/64/128-bit element).
 */
uint32_t p4_format_cpp(uint32_t format);

/* The tile rows an X-tiled single-image surface covers (S-10, B-06): its
 * base tile, the tile columns and the pixel rows from that tile, X/Y
 * Offset included.  Two surfaces of one object whose byte ranges overlap
 * can still be apart: slices of a mip chain or of a Gen4 cube layout
 * addressed at their tile plus X/Y Offset share tiles, not rows.  A row of
 * an X tile is 512 contiguous bytes (PRM-G45 V1a, FENCE registers, PDF
 * p.384: "Tile height is 8 rows for X major tiles ... Tile Pitch is 512Bs"),
 * so surfaces that share no row of a tile share no 64-byte line either.
 * valid: SURFTYPE_2D, X-tiled, one level (MIP Count / LOD 0) and one
 * element, an element size of 1 to 16 bytes, a tile-aligned base and a
 * pitch of whole tiles.
 */
struct p4_xtile_rows {
   bool valid;
   uint32_t tiles_per_row;  /* pitch / 512 */
   uint64_t tile;           /* base offset / 4096 */
   uint32_t c0, c1;         /* tile columns from the base tile, inclusive */
   uint32_t y0, y1;         /* pixel rows from the base tile, [y0, y1) */
};

/* The levels and layers a surface selects through LOD and Minimum Array
 * Element (S-10, B-06), with what the place of a level and layer in memory
 * is computed from: base, element, LOD-0 size, pitch and tiling.  Two
 * surfaces that agree in all of those are views of one mip and array layout,
 * so views without a common level, or without a common layer, share no
 * texel, although both start at the same base.  They may share a cache line
 * (levels beside each other in one layer), which is harmless: a stale line
 * is wrong only in the bytes that were written, and a surface that samples
 * those shares a level and layer with the writer.
 * valid: SURFTYPE_2D, no X/Y Offset, a format isl knows.
 */
struct p4_subresources {
   bool valid;
   uint64_t base;
   uint32_t bpb, bw, bh;    /* of an element (a block) */
   uint32_t width, height, pitch;
   bool tiled, ymajor;
   uint32_t level0, levels, layer0, layers;
};

/* What a surface covers: a surface that neither description fits is known
 * by its byte range only.
 */
struct p4_coverage {
   struct p4_xtile_rows rows;
   struct p4_subresources sub;
};

/* @rt: the surface is a render target of its draw (MIP Count / LOD is its
 * level, Render Target View Extent its layers), else it is sampled (Surface
 * Min LOD and the levels after it, Depth layers).
 */
void p4_coverage(const struct g4val_ctx *ctx,
                 const struct g4val_surface_use *su, bool rt,
                 struct p4_coverage *out);

/* True when the two surfaces of one object, whose byte ranges overlap, are
 * known to share no texel: no row of a tile (one pitch), or no level or no
 * layer of one layout.
 */
bool p4_coverage_apart(const struct p4_coverage *a,
                       const struct p4_coverage *b);

#endif /* G4VAL_RULES_P4_H */
