/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Used by the tests of every package.
 *
 * Test builder: execbuf captures packed with genxml/genX_pack.h
 * (GFX_VERx10=45), the same packing the driver uses, independently of the
 * validator's intel_spec unpacking.
 *
 *    g4t_build_golden()   one valid execbuf shaped like a g4vk draw
 *                         segment: render context, STATE_BASE_ADDRESS,
 *                         framebuffer, viewports, the six unit states,
 *                         CURBE, binding tables, surfaces, a sampler, the
 *                         pointer/URB/CURBE group, vertex and index
 *                         buffers, one indexed 3DPRIMITIVE, MI_FLUSH, and
 *                         optionally a BLT tail; annotated by default.
 *    mutation helpers     find a packet or state allocation of the golden
 *                         execbuf by name and change it; rule tests apply
 *                         exactly one mutation and expect exactly one rule.
 *    g4t_expect_rules()   runs a session on a capture and compares the
 *                         findings with the expected rule ids.
 *
 * The builder API below the golden functions (g4t_builder_*) builds other
 * execbufs; the golden builder is its main user and its example.
 */

#ifndef G4T_BUILDER_H
#define G4T_BUILDER_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "../g4val.h"
#include "../g4val_spec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- golden execbuf ------------------------------------------------------ */

/* Commands of the golden execbuf, in stream order (absent ones have no
 * offset: g4t_golden_info::pkt_offset = G4VAL_NONE).
 */
enum g4t_pkt {
   G4T_PKT_FLUSH_INVALIDATE = 0,  /* MI_FLUSH + state/instruction invalidate */
   G4T_PKT_PIPELINE_SELECT,
   G4T_PKT_TEX_INVALIDATE_0,      /* PIPE_CONTROL Texture Cache Flush */
   G4T_PKT_STATE_SIP,
   G4T_PKT_AA_LINE,
   G4T_PKT_POLY_STIPPLE_OFFSET,
   G4T_PKT_VF_STATISTICS,
   G4T_PKT_SBA,
   G4T_PKT_TEX_INVALIDATE_1,      /* after STATE_BASE_ADDRESS */
   G4T_PKT_FLUSH_FB,              /* MI_FLUSH before the depth buffer */
   G4T_PKT_DEPTH_BUFFER,
   G4T_PKT_DRAWING_RECT,
   G4T_PKT_PIPELINED_POINTERS,
   G4T_PKT_BTP,
   G4T_PKT_URB_FENCE,
   G4T_PKT_CS_URB,
   G4T_PKT_CONSTANT_BUFFER,
   G4T_PKT_VERTEX_ELEMENTS,
   G4T_PKT_VERTEX_BUFFERS,
   G4T_PKT_INDEX_BUFFER,
   G4T_PKT_PRIMITIVE,
   G4T_PKT_FLUSH_DRAW,            /* MI_FLUSH after the draw */
   G4T_PKT_SRC_COPY_BLT,          /* BLT tail (opts.blt) */
   G4T_PKT_FLUSH_BLT_0,
   G4T_PKT_COLOR_BLT,
   G4T_PKT_FLUSH_BLT_1,
   G4T_PKT_BBE,
   G4T_PKT_COUNT,
};

/* Indirect-state allocations of the golden execbuf (in the state object). */
enum g4t_st {
   G4T_ST_SF_VP = 0,
   G4T_ST_CLIP_VP,
   G4T_ST_CC_VP,
   G4T_ST_VS,
   G4T_ST_GS,
   G4T_ST_CLIP,
   G4T_ST_SF,
   G4T_ST_WM,
   G4T_ST_CC,
   G4T_ST_CURBE,
   G4T_ST_SS_RT,         /* SURFACE_STATE of render target 0 */
   G4T_ST_SS_TEX,        /* SURFACE_STATE of the sampled texture */
   G4T_ST_BT_PS,         /* PS binding table: [0] RT, [1] texture */
   G4T_ST_SAMPLER,       /* one SAMPLER_STATE (WM) */
   G4T_ST_BORDER,        /* its SAMPLER_BORDER_COLOR_STATE */
   G4T_ST_COUNT,
};

/* Exec objects of the golden execbuf (absent ones: G4VAL_NONE). */
enum g4t_obj {
   G4T_OBJ_BATCH = 0,
   G4T_OBJ_STATE,
   G4T_OBJ_KERNEL_VS,
   G4T_OBJ_KERNEL_CLIP,
   G4T_OBJ_KERNEL_SF,
   G4T_OBJ_KERNEL_WM,
   G4T_OBJ_RT,           /* 64x64 B8G8R8A8_UNORM, X-tiled, pitch 512 */
   G4T_OBJ_DEPTH,        /* 64x64 D24_UNORM_S8_UINT, Y-tiled, pitch 256 */
   G4T_OBJ_TEXTURE,      /* 16x16 R8G8B8A8_UNORM, linear, pitch 64 */
   G4T_OBJ_VB,           /* 3 vertices x 16 bytes */
   G4T_OBJ_IB,           /* 3 x uint16 */
   G4T_OBJ_BLT_DST,      /* 16x16 x 4 bytes, linear, pitch 64 */
   G4T_OBJ_COUNT,
};

struct g4t_golden_opts {
   bool depth;           /* D24S8 depth buffer + depth test (else NULL) */
   bool texture;         /* sampled texture, sampler, border colour */
   bool indexed;         /* RANDOM access with an index buffer */
   bool blt;             /* XY_SRC_COPY_BLT + XY_COLOR_BLT after the draw */
   bool annotate;        /* annotation (sites, allocations, roles, ...) */
   uint64_t gtt_base;    /* address of object 0 (default 0x00100000) */
   uint64_t gtt_stride;  /* spacing of objects (default 0x00100000) */
   uint32_t state_bias;  /* extra bytes before the first state allocation
                          * (default 0), for placement-independence tests */
   uint64_t stream, seq; /* capture ordinals (default 0, 1) */
};

/* Everything on. */
void g4t_golden_opts_default(struct g4t_golden_opts *opts);

struct g4t_golden_info {
   uint32_t pkt_offset[G4T_PKT_COUNT];   /* bytes in the batch object */
   uint32_t pkt_dwords[G4T_PKT_COUNT];
   uint32_t st_offset[G4T_ST_COUNT];     /* bytes in the state object */
   uint32_t st_size[G4T_ST_COUNT];
   uint32_t obj[G4T_OBJ_COUNT];          /* exec index, or G4VAL_NONE */
   uint32_t batch_used;                  /* bytes, before padding */
};

/* Builds the golden execbuf under @mem_ctx; @opts NULL = defaults; @info
 * (optional) receives the layout.  NULL on failure.
 */
struct g4val_capture *g4t_build_golden(void *mem_ctx,
                                       const struct g4t_golden_opts *opts,
                                       struct g4t_golden_info *info);

/* --- mutation helpers ---------------------------------------------------- */

/* Writable dwords of a golden packet / state allocation (NULL if absent). */
uint32_t *g4t_pkt(struct g4val_capture *cap, const struct g4t_golden_info *info,
                  enum g4t_pkt pkt);
uint32_t *g4t_st(struct g4val_capture *cap, const struct g4t_golden_info *info,
                 enum g4t_st st);

/* Graphics address of a golden packet / state allocation. */
uint64_t g4t_pkt_gtt(const struct g4val_capture *cap,
                     const struct g4t_golden_info *info, enum g4t_pkt pkt);
uint64_t g4t_st_gtt(const struct g4val_capture *cap,
                    const struct g4t_golden_info *info, enum g4t_st st);

/* Sets a field of a packet or state allocation through a spec handle,
 * e.g. g4t_set(cap, info, G4T_PKT_PRIMITIVE, -1,
 *              G4VAL_F(spec, 3DPRIMITIVE, INSTANCE_COUNT), 0).
 * Exactly one of @pkt / @st is >= 0.
 */
void g4t_set(struct g4val_capture *cap, const struct g4t_golden_info *info,
             int pkt, int st, const struct g4val_field *f, uint64_t value);

/* Replaces a packet with MI_NOOPs (drops it from the stream). */
void g4t_nop_pkt(struct g4val_capture *cap, const struct g4t_golden_info *info,
                 enum g4t_pkt pkt);

/* Removes the relocation entry of object @bo at byte @offset, if any;
 * returns whether one was removed.
 */
bool g4t_drop_reloc(struct g4val_capture *cap, uint32_t bo, uint32_t offset);

/* Moves object @bo to @gtt as the kernel would after an eviction: every
 * relocation targeting it is rewritten (applied = true) unless
 * @stale, in which case the dwords keep the old address (a missing or
 * skipped relocation).  Sets cap->moved and the object's flags.
 */
void g4t_move_obj(struct g4val_capture *cap, uint32_t bo, uint64_t gtt,
                  bool stale);

/* --- running the validator ---------------------------------------------- */

/* Checks @cap in a fresh quiet session.  Passes when every id in @ids
 * (NULL-terminated; may be empty) has a finding and no other rule has a
 * finding of severity above WARN.  Prints the difference to @log.
 * Returns 0 on pass, 1 on fail, G4T_EXPECT_STUB when nothing unexpected was
 * reported and every expected id that was not reported is a STUB rule, 77
 * (meson's skip) while the walker is not implemented, other values on
 * error.
 */
#define G4T_EXPECT_STUB 4
int g4t_expect_rules(const struct g4val_capture *cap, const char *const *ids,
                     FILE *log);
/* As g4t_expect_rules(), over @count captures checked in order in one
 * session (rules that keep session state, O-12); the findings of all of
 * them are compared with @ids.
 */
int g4t_expect_rules_seq(const struct g4val_capture *const *caps, uint32_t count,
                         const char *const *ids, FILE *log);

/* After a mutation that rewrote pointer dwords: every relocation entry
 * whose dword no longer equals target.gtt + delta gets the delta that
 * makes it so, and the object the dword now points into as its target
 * (presumed_in from that object's offset_in), as the driver would have
 * recorded it.  Entries are never added or removed.
 */
void g4t_sync_relocs(struct g4val_capture *cap);

/* --- generic builder --------------------------------------------------- */

#define G4T_MAX_OBJS 32

struct g4t_builder;

struct g4t_builder *g4t_builder_create(void *mem_ctx, uint64_t gtt_base,
                                       uint64_t gtt_stride);
/* Adds an object (zero-filled contents); returns its exec index. */
uint32_t g4t_builder_obj(struct g4t_builder *b, uint32_t size, uint8_t role,
                         uint8_t tiling, uint32_t stride, bool write);
uint8_t *g4t_builder_map(struct g4t_builder *b, uint32_t obj);
/* Batch and state objects receive g4t_emit / g4t_state output. */
void g4t_builder_set_batch(struct g4t_builder *b, uint32_t obj);
void g4t_builder_set_state(struct g4t_builder *b, uint32_t obj,
                           uint32_t first_offset);
uint32_t *g4t_builder_emit(struct g4t_builder *b, uint32_t dwords,
                           const char *file, const char *func, uint32_t line);
void *g4t_builder_state(struct g4t_builder *b, uint32_t size, uint32_t align,
                        uint32_t *offset, const char *file, const char *func,
                        uint32_t line);
/* Relocation for the dword at @location (inside an object's map) pointing
 * at @target + @delta; returns the address to write there.
 */
uint64_t g4t_builder_reloc(struct g4t_builder *b, void *location,
                           uint32_t target, uint32_t delta, bool write);
uint32_t g4t_builder_batch_used(const struct g4t_builder *b);
uint32_t g4t_builder_state_used(const struct g4t_builder *b);
/* Annotation extras (recorded only when annotation is on). */
void g4t_builder_annotate(struct g4t_builder *b, bool on);
void g4t_builder_kernel(struct g4t_builder *b, uint32_t obj, uint32_t offset,
                        uint32_t size, uint8_t stage);
void g4t_builder_draw(struct g4t_builder *b, uint32_t prim_offset,
                      uint8_t rt_count, const struct g4val_ann_pair *pairs,
                      uint16_t pair_count);
/* Pads the batch with MI_NOOP to 8 bytes and builds the capture: exec flags
 * RENDER | HANDLE_LUT | BATCH_FIRST | NO_RELOC (every presumed address is
 * current, as in the driver's steady state).
 */
struct g4val_capture *g4t_builder_finish(struct g4t_builder *b,
                                         void *mem_ctx, uint64_t stream,
                                         uint64_t seq);

#ifdef __cplusplus
}
#endif

#endif /* G4T_BUILDER_H */
