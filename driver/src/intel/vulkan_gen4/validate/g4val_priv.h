/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Internal contract of libg4val between
 *    the walker, state tracker and resolver (P2: g4val_walk.c,
 *    g4val_resolve.c),
 *    the rule sets (P3: g4val_rules_{order,cmd,abi}.c; P4:
 *    g4val_rules_{unit,surf,blt}.c),
 *    the records (P5: g4val_record.c, g4val_diff.c),
 *    and the session/report core (P0: g4val_report.c, g4val_rules.c).
 *
 * Who writes what, per execbuf (g4val_check_execbuf, g4val_report.c):
 *
 *    P0  creates struct g4val_ctx, zeroes ctx->state and the per-rule
 *        scratch, calls g4val_record_exec_begin() (when recording),
 *        g4val_walk(ctx), g4val_record_exec_end(), then reports the result.
 *    P2  g4val_walk(): dispatches EXEC_BEGIN; walks the batch; for every
 *        command (MI_NOOP excepted) appends a g4val_packet_info to
 *        ctx->packets, computes the state after the command into a copy
 *        (ctx->next), dispatches PACKET with ctx->state still the state in
 *        force when the command arrives, then:
 *          3DPRIMITIVE (and annotated placeholders): resolves ctx->draw
 *            (g4val_resolve_draw), dispatches DRAW, then SURFACE per
 *            reachable binding-table entry, SAMPLER per sampler entry;
 *          XY_*_BLT: resolves and dispatches BLT;
 *        both still with ctx->state = before and ctx->next = after the
 *        command (so B-05 sees the engine of the previous command), and
 *        only then commits ctx->next into ctx->state.  After the commit it
 *        calls g4val_record_draw() / g4val_record_blt() if recording
 *        (ctx->v->record != NULL), and g4val_record_postsync() at a
 *        PIPE_CONTROL with a post-sync operation.  Every pointer it follows
 *        goes through g4val_deref(), which dispatches DEREF.  At the end
 *        (normal or aborted walk) it sets ctx->walk_complete and
 *        ctx->walk_end, then dispatches EXEC_END.
 *
 *        Structural findings are raised by the walker itself, whatever the
 *        rule's STUB/ACTIVE status (a rule cannot see what the walk could
 *        not decode): C-01 for a header that does not decode (walk stops),
 *        a genxml command outside the whitelist or a DWord Length that
 *        differs from the fixed genxml length (walk continues with the
 *        header's length); O-14 for a chain loop, a batch that runs off the
 *        end of its object without MI_BATCH_BUFFER_END (truncated), a
 *        chained object without stored contents, and a runaway walk.  An
 *        unresolved MI_BATCH_BUFFER_START target is K-03 through DEREF.
 *        P3's C-01 and O-14 checks must not report these again; they own
 *        the rest (reserved bits, padding, BBS bits and alignment).
 *    P3/P4  check functions g4val_check_<ident>() named by g4val_rules.def,
 *        reading ctx->state / the event and calling g4val_finding().
 *        They never modify ctx->state, the capture or ctx->draw.
 *    P5  g4val_record_*() called by the walker; reads ctx->draw and
 *        ctx->state.
 *
 * Packet ordinals ("seq" below) count dispatched commands of one execbuf
 * from 0 in walk order (MI_NOOP is not counted).  G4VAL_NONE means never.
 */

#ifndef G4VAL_PRIV_H
#define G4VAL_PRIV_H

#include <stdarg.h>

#include "util/macros.h"
#include "util/simple_mtx.h"
#include "util/u_dynarray.h"

#include "g4val.h"
#include "g4val_capture.h"
#include "g4val_spec.h"

#ifdef __cplusplus
extern "C" {
#endif

struct hash_table;
struct g4val_record_writer;

/* --- hooks and events --------------------------------------------------- */

enum g4val_hook {
   G4VAL_HOOK_EXEC_BEGIN = 0,  /* once, before the walk */
   G4VAL_HOOK_PACKET,          /* every command except MI_NOOP, before the
                                * tracker applies it (unknown commands too,
                                * with pkt->cmd UNKNOWN) */
   G4VAL_HOOK_DRAW,            /* each 3DPRIMITIVE / placeholder, ctx->draw
                                * resolved, state as at the draw */
   G4VAL_HOOK_SURFACE,         /* each binding-table entry of the draw */
   G4VAL_HOOK_SAMPLER,         /* each sampler entry of the draw */
   G4VAL_HOOK_BLT,             /* each XY_*_BLT, operands resolved */
   G4VAL_HOOK_DEREF,           /* each g4val_deref(), result filled in */
   G4VAL_HOOK_EXEC_END,        /* once, after the walk (also when aborted) */
   G4VAL_HOOK_COUNT,
};

#define G4VAL_ON_EXEC_BEGIN (1u << G4VAL_HOOK_EXEC_BEGIN)
#define G4VAL_ON_PACKET     (1u << G4VAL_HOOK_PACKET)
#define G4VAL_ON_DRAW       (1u << G4VAL_HOOK_DRAW)
#define G4VAL_ON_SURFACE    (1u << G4VAL_HOOK_SURFACE)
#define G4VAL_ON_SAMPLER    (1u << G4VAL_HOOK_SAMPLER)
#define G4VAL_ON_BLT        (1u << G4VAL_HOOK_BLT)
#define G4VAL_ON_DEREF      (1u << G4VAL_HOOK_DEREF)
#define G4VAL_ON_EXEC_END   (1u << G4VAL_HOOK_EXEC_END)

/* One command of the walk. */
struct g4val_packet {
   uint32_t seq;               /* packet ordinal */
   enum g4val_cmd cmd;         /* UNKNOWN for undecodable/non-whitelisted */
   const struct intel_group *group;   /* genxml group or NULL */
   uint32_t bo_index;          /* exec object holding it */
   uint32_t offset;            /* bytes in that object */
   uint64_t gtt;               /* its graphics address */
   uint32_t chain;             /* 0 for the first batch object, +1 per
                                * MI_BATCH_BUFFER_START followed */
   uint32_t ndw;               /* dwords (header length; 0 if unknown) */
   const uint32_t *dw;         /* the command's dwords in the capture */
   uint32_t noops_before;      /* MI_NOOPs since the previous packet */
   uint32_t site;              /* capture site index (annotation), or NONE */
};

/* Kept for every packet of the execbuf (ctx->packets), so that findings
 * can name the site of an earlier, conflicting packet by its seq.
 */
struct g4val_packet_info {
   enum g4val_cmd cmd;
   uint32_t bo_index, offset;
   uint32_t site;
};

/* A resolved pointer. */
struct g4val_ref {
   uint64_t addr;              /* the graphics address followed */
   uint32_t bo;                /* exec index, or G4VAL_NONE (unresolved) */
   uint64_t offset;            /* bytes in that object */
   uint32_t size;              /* bytes the hardware reads there */
   const uint32_t *dw;         /* contents (size bytes), NULL if the object
                                * is unresolved, too small or not stored */
   uint32_t alloc;             /* annotation allocation index, or NONE */
   bool ok;                    /* resolved and the whole extent inside */
};

/* What a dereference reads (struct g4val_deref::kind). */
enum g4val_deref_kind {
   G4VAL_DEREF_BATCH = 0,      /* the batch start / next command */
   G4VAL_DEREF_BBS_TARGET,
   G4VAL_DEREF_UNIT_STATE,     /* VS/GS/CLIP/SF/WM/CC state */
   G4VAL_DEREF_KERNEL,
   G4VAL_DEREF_SCRATCH,
   G4VAL_DEREF_SAMPLER_TABLE,
   G4VAL_DEREF_BORDER_COLOR,
   G4VAL_DEREF_VIEWPORT,       /* SF, CLIP or CC viewport */
   G4VAL_DEREF_BINDING_TABLE,
   G4VAL_DEREF_SURFACE_STATE,
   G4VAL_DEREF_SURFACE,        /* surface memory (Surface Base Address) */
   G4VAL_DEREF_CURBE,
   G4VAL_DEREF_VERTEX_BUFFER,
   G4VAL_DEREF_INDEX_BUFFER,
   G4VAL_DEREF_DEPTH_BUFFER,
   G4VAL_DEREF_BLT_DST,
   G4VAL_DEREF_BLT_SRC,
   G4VAL_DEREF_POSTSYNC,       /* PIPE_CONTROL destination */
   G4VAL_DEREF_COUNT,
};

/* struct g4val_deref::flags */
#define G4VAL_DEREF_F_SURFACE_RELATIVE (1u << 0) /* offset from Surface State
                                                  * Base: no relocation */
#define G4VAL_DEREF_F_ABSOLUTE         (1u << 1) /* constant, no relocation
                                                  * expected (SBA bounds) */
#define G4VAL_DEREF_F_WRITE            (1u << 2) /* the GPU writes there */
#define G4VAL_DEREF_F_EXTENT_UNKNOWN   (1u << 3) /* size is a lower bound */

struct g4val_deref {
   /* in */
   enum g4val_deref_kind kind;
   uint32_t flags;             /* G4VAL_DEREF_F_* */
   uint64_t addr;              /* absolute graphics address */
   uint32_t size;              /* bytes read (or written) */
   uint32_t align;             /* required alignment, 1 if none */
   uint32_t ptr_bo;            /* object holding the pointer dword, or NONE */
   uint32_t ptr_offset;        /* bytes, of that dword */
   uint32_t from_seq;          /* packet that (indirectly) led here */
   uint32_t unit;              /* enum g4val_unit or NONE, for messages */
   /* out (g4val_deref) */
   struct g4val_ref ref;
   uint32_t reloc;             /* index in ptr_bo's relocation list of the
                                * entry covering ptr_offset, or NONE */
};

enum g4val_unit {
   G4VAL_UNIT_VS = 0,
   G4VAL_UNIT_GS,
   G4VAL_UNIT_CLIP,
   G4VAL_UNIT_SF,
   G4VAL_UNIT_WM,
   G4VAL_UNIT_CC,
   G4VAL_UNIT_COUNT,
};
#define G4VAL_STAGE_COUNT G4VAL_UNIT_CC   /* units that run kernels */

/* Binding tables the resolver follows: VS and PS (GS/CLIP/SF are not used
 * by g4vk and are only checked for being 0 or valid).
 */
enum g4val_bt { G4VAL_BT_VS = 0, G4VAL_BT_PS, G4VAL_BT_COUNT };

#define G4VAL_MAX_BT_ENTRIES 256     /* Binding Table Entry Count is 8 bits */
#define G4VAL_MAX_SAMPLERS   16      /* Sampler Count 3 bits x 4 */
#define G4VAL_MAX_VB         17
#define G4VAL_MAX_VE         18

struct g4val_surface_use {
   enum g4val_bt bt;
   uint32_t index;             /* binding-table index */
   uint32_t entry;             /* the entry: offset from Surface State Base */
   struct g4val_ref ss;        /* the SURFACE_STATE (6 dwords) */
   struct g4val_ref base;      /* Surface Base Address, extent from the
                                * state (pitch x height ...) */
   bool null;                  /* SURFTYPE_NULL (or entry 0) */
   bool is_rt;                 /* PS index < rt_count */
   bool rt_known;              /* rt_count came from the annotation */
};

struct g4val_sampler_use {
   enum g4val_bt bt;           /* VS or PS (WM) */
   uint32_t index;
   struct g4val_ref state;     /* SAMPLER_STATE (4 dwords) */
   struct g4val_ref border;    /* SAMPLER_BORDER_COLOR_STATE (12 dwords) */
   uint32_t surface;           /* paired binding-table index from the
                                * annotation, or NONE */
   uint32_t pair_flags;        /* G4VAL_ANN_PAIR_* */
};

/* Resolved state of one draw (design section 2.5). */
struct g4val_draw {
   uint32_t ordinal;           /* draw ordinal in the execbuf, from 0 */
   /* The 3DPRIMITIVE, or for a skipped placeholder a packet with cmd
    * MI_NOOP, seq G4VAL_NONE and dw the NOOP dwords: rules that read the
    * 3DPRIMITIVE fields check `skipped` first.
    */
   const struct g4val_packet *prim;
   bool skipped;               /* annotated placeholder still MI_NOOP */
   uint32_t ann_draw;          /* annotation draw index, or NONE */

   bool unit_enabled[G4VAL_UNIT_COUNT];   /* GS/CLIP from the PP enables */
   struct g4val_ref unit[G4VAL_UNIT_COUNT];
   struct g4val_ref kernel[G4VAL_STAGE_COUNT];
   struct g4val_ref scratch[G4VAL_STAGE_COUNT];
   struct g4val_ref sf_vp, clip_vp, cc_vp;

   struct g4val_ref bt[G4VAL_BT_COUNT];
   uint32_t surface_count[G4VAL_BT_COUNT];
   struct g4val_surface_use *surfaces[G4VAL_BT_COUNT];  /* ralloc arrays */
   struct g4val_ref sampler_table[G4VAL_BT_COUNT];
   uint32_t sampler_count[G4VAL_BT_COUNT];
   struct g4val_sampler_use *samplers[G4VAL_BT_COUNT];

   struct g4val_ref curbe;     /* (length + 1) x 64 bytes; ok false when
                                * CONSTANT_BUFFER is not valid */
   uint32_t curbe_units;       /* 512-bit units, 0 when not valid */

   struct g4val_ref depth;     /* depth buffer memory, bo NONE when NULL */
   uint32_t rt_count;          /* from the annotation, else NONE */

   uint32_t ve_count;
   struct g4val_ref vb[G4VAL_MAX_VB];     /* referenced VBs only */
   uint32_t vb_used;           /* mask of VB indices the elements read */
   struct g4val_ref ib;        /* RANDOM access only */
};

struct g4val_blt {
   const struct g4val_packet *pkt;
   enum g4val_cmd cmd;         /* XY_SRC_COPY_BLT or XY_COLOR_BLT */
   struct g4val_ref dst, src;  /* src.bo NONE for XY_COLOR_BLT */
   uint32_t dst_pitch, src_pitch;   /* bytes (tiled: field x 4) */
   bool dst_tiled, src_tiled;
   int32_t x1, y1, x2, y2;     /* destination rectangle, exclusive end */
   int32_t src_x, src_y;
   uint32_t cpp;
};

struct g4val_event {
   enum g4val_hook type;
   const struct g4val_packet *pkt;        /* current command, or NULL */
   const struct g4val_draw *draw;         /* DRAW, SURFACE, SAMPLER */
   const struct g4val_surface_use *surf;  /* SURFACE */
   const struct g4val_sampler_use *samp;  /* SAMPLER */
   const struct g4val_blt *blt;           /* BLT */
   const struct g4val_deref *deref;       /* DEREF */
};

/* --- state tracker (P2 updates it, rules read it) ---------------------- */

/* Every tracked item: sent in this execbuf (valid), packet that last sent
 * it (seq), site of that packet.
 */
struct g4val_tracked {
   bool valid;
   uint32_t seq;
   uint32_t site;
};

enum g4val_engine { G4VAL_ENGINE_NONE = 0, G4VAL_ENGINE_3D, G4VAL_ENGINE_BLT };

/* One instance per execbuf, zeroed (and every seq set to NONE by
 * g4val_state_reset) at its start: nothing is inherited, because Gen4 has
 * no hardware contexts and other clients run between execbufs.
 */
struct g4val_state {
   /* pipeline */
   struct g4val_tracked select;
   uint32_t select_value;          /* Pipeline Selection: 0 3D, 1 media */
   uint32_t last_flush_seq;        /* MI_FLUSH */
   uint32_t last_isc_invalidate_seq;   /* MI_FLUSH with State/Instruction
                                        * Cache Invalidate */
   uint32_t last_tex_invalidate_seq;   /* PIPE_CONTROL Texture Cache Flush */
   uint32_t last_3d_seq;           /* last command of type 3 other than
                                    * PIPELINE_SELECT (PIPE_CONTROL, SBA,
                                    * URB_FENCE, CONSTANT_BUFFER included) */
   enum g4val_cmd prev_cmd;        /* previous dispatched command */

   /* STATE_BASE_ADDRESS (absolute values; bounds 0 = none) */
   struct g4val_tracked sba;
   uint64_t general_base, surface_base, indirect_base;
   uint64_t general_bound, indirect_bound;
   uint32_t surface_bo;            /* exec index of the Surface State Base
                                    * object, or NONE */

   /* 3DSTATE_PIPELINED_POINTERS, 3DSTATE_BINDING_TABLE_POINTERS */
   struct g4val_tracked pp;
   uint32_t pp_dw[7];
   uint64_t unit_addr[G4VAL_UNIT_COUNT];
   bool gs_enable, clip_enable;
   struct g4val_tracked btp;
   uint32_t bt_offset[5];          /* VS, GS, CLIP, SF, PS */

   /* URB */
   struct g4val_tracked urb_fence;
   uint32_t fence[6];              /* VS, GS, CLIP, SF, VFE, CS (fence values) */
   uint32_t realloc_mask;          /* the six reallocation bits, VS = bit 0 */
   bool urb_stale;                 /* O-05: a PP after the fence changed URB
                                    * entries/sizes/threads; set by P2 */
   /* URB fields (Number of URB Entries, URB Entry Allocation Size,
    * Maximum Number of Threads) of VS, GS, CLIP, SF as in force at the
    * last URB_FENCE: read from the unit states the PIPELINED_POINTERS of
    * that time named, or from the first PIPELINED_POINTERS after the fence
    * when none had been sent (P2, for urb_stale).
    */
   bool urb_snapshot_valid;
   uint32_t urb_snapshot[4][3];
   struct g4val_tracked cs_urb;
   uint32_t cs_entries, cs_alloc_size;

   /* CONSTANT_BUFFER */
   struct g4val_tracked curbe;
   bool curbe_valid;               /* the Valid bit */
   uint64_t curbe_addr;
   uint32_t curbe_length;          /* Buffer Length field (units - 1) */
   uint32_t curbe_since_fence;     /* seq of the first CONSTANT_BUFFER after
                                    * the last URB_FENCE, or NONE (also
                                    * NONE while no URB_FENCE was sent) */

   /* framebuffer */
   struct g4val_tracked depth;
   uint32_t depth_dw[6];
   struct g4val_tracked rect;
   uint32_t rect_dw[4];

   /* vertex fetch */
   struct g4val_tracked ve;
   uint32_t ve_count;
   uint32_t ve_dw[2 * G4VAL_MAX_VE];
   struct g4val_tracked vb[G4VAL_MAX_VB];
   uint32_t vb_dw[G4VAL_MAX_VB][4];
   uint32_t vb_defined;            /* mask */
   struct g4val_tracked ib;
   uint32_t ib_dw[3];

   /* non-pipelined odds and ends */
   struct g4val_tracked sip, aa_line, poly_stipple_offset, vf_statistics;
   struct g4val_tracked constant_color, depth_offset_clamp;
   struct g4val_tracked line_stipple, poly_stipple_pattern;
   uint32_t constant_color_dw[4];
   uint32_t depth_offset_clamp_dw;

   /* caches */
   bool render_dirty;              /* a draw or BLT since the last render-
                                    * cache flush */
   uint32_t render_flush_seq;      /* last MI_FLUSH without Render Cache
                                    * Flush Inhibit */

   /* engine: last_engine is the engine of the last 3DPRIMITIVE or BLT;
    * flush_since_engine_switch is true when an MI_FLUSH came after it.
    */
   enum g4val_engine last_engine;
   bool flush_since_engine_switch;

   /* counters (at DRAW/BLT the current command is not counted yet; draws
    * count annotated placeholders too)
    */
   uint32_t packets, noops, draws, blts, postsyncs;
   uint32_t last_draw_seq, last_blt_seq;
};

/* Sets every seq to G4VAL_NONE and everything else to 0 (P2 implements,
 * P0 calls it before the walk).
 */
void g4val_state_reset(struct g4val_state *s);

/* --- rules ---------------------------------------------------------------- */

struct g4val_ctx;

typedef void (*g4val_check_fn)(struct g4val_ctx *ctx,
                               const struct g4val_event *ev);

struct g4val_rule {
   struct g4val_rule_info info;
   g4val_check_fn check;
};

/* Every check function, declared from g4val_rules.def. */
#define G4VAL_RULE(ident, id, alias, sev, hooks, owner, status, name, source) \
   void g4val_check_##ident(struct g4val_ctx *ctx, const struct g4val_event *ev);
#include "g4val_rules.def"
#undef G4VAL_RULE

/* Body of a rule that is not implemented yet (STUB in g4val_rules.def). */
#define G4VAL_STUB_CHECK(ident)                                              \
   void g4val_check_##ident(struct g4val_ctx *ctx,                           \
                            const struct g4val_event *ev)                    \
   {                                                                         \
      (void)ctx;                                                             \
      (void)ev;                                                              \
   }

extern const struct g4val_rule g4val_rules[G4VAL_RULE_COUNT];

/* Per-rule scratch, zeroed per execbuf (ctx->rule_scratch[rule]). */
#define G4VAL_RULE_SCRATCH_WORDS 8

/* Calls every enabled ACTIVE rule whose hooks include ev->type. */
void g4val_dispatch(struct g4val_ctx *ctx, const struct g4val_event *ev);

/* --- session and per-execbuf context ----------------------------------- */

/* What a waiver line's selector matches (g4val_waivers_load). */
enum g4val_waiver_kind {
   G4VAL_WAIVE_SITE = 0,      /* glob over "file:line func" ("?" without) */
   G4VAL_WAIVE_INTERNAL_DRAW, /* "draw:internal": the finding's draw is
                               * annotated G4VAL_ANN_DRAW_INTERNAL */
   G4VAL_WAIVE_CASE,          /* "case:GLOB": the workload name (option
                               * workload, G4VAL_WORKLOAD) or the capture
                               * label; the runner also applies these to
                               * the dEQP case it attributes a finding to */
};

struct g4val_waiver {
   enum g4val_rule_id rule;
   enum g4val_waiver_kind kind;
   const char *glob;          /* the selector as written */
   const char *pattern;       /* fnmatch pattern (SITE, CASE) */
   const char *reason;
   uint32_t hits;
};

struct g4val {
   void *mem_ctx;                    /* ralloc root of the session */
   struct g4val_options opts;        /* strings copied */
   struct g4val_spec *spec;
   simple_mtx_t lock;

   bool rule_enabled[G4VAL_RULE_COUNT];
   /* Session-lifetime data a rule keeps across execbufs (O-12: contents
    * seen per GTT range); allocate under mem_ctx, freed with the session.
    */
   void *rule_session[G4VAL_RULE_COUNT];

   struct util_dynarray findings;    /* struct g4val_finding */
   struct hash_table *dedupe;        /* key string -> index + 1 */
   struct util_dynarray waivers;     /* struct g4val_waiver */

   struct g4val_record_writer *record;   /* P5, NULL when off */

   uint64_t only_stream, only_seq_first, only_seq_last;
   bool only_set;

   uint64_t execbufs, packets, draws;

   /* P2: optional observer, called by the walker for every event after
    * the rules (also with G4VAL_OPT_NO_RULES).  For tests and tracing;
    * NULL normally.
    */
   void (*observer)(struct g4val_ctx *ctx, const struct g4val_event *ev,
                    void *data);
   void *observer_data;
};

/* Why the walk ended (struct g4val_ctx::walk_end). */
enum g4val_walk_end {
   G4VAL_WALK_RUNNING = 0,
   G4VAL_WALK_BBE,             /* MI_BATCH_BUFFER_END reached */
   G4VAL_WALK_TRUNCATED,       /* ran off the end of an object (O-14) */
   G4VAL_WALK_UNKNOWN_CMD,     /* undecodable header (C-01) */
   G4VAL_WALK_LOOP,            /* chain into walked bytes (O-14) */
   G4VAL_WALK_BBS_UNRESOLVED,  /* BBS target in no object (K-03) */
   G4VAL_WALK_NO_CONTENTS,     /* chained object without contents (O-14) */
   G4VAL_WALK_RUNAWAY,         /* packet limit reached (O-14) */
};

struct g4val_ann_index;         /* P2 private (g4val_walk.c) */

struct g4val_ctx {
   struct g4val *v;
   const struct g4val_spec *spec;
   const struct g4val_capture *cap;

   struct g4val_state state;
   struct util_dynarray packets;     /* struct g4val_packet_info, by seq */

   const struct g4val_packet *pkt;   /* current command, or NULL */
   struct g4val_draw *draw;          /* current draw, or NULL */
   void *draw_mem;                   /* ralloc context freed per draw (P2) */

   bool walk_complete;               /* set by P2 */
   uint32_t walk_abort_seq;          /* packet that stopped the walk, NONE */

   /* P2: during PACKET, DRAW, SURFACE, SAMPLER and BLT the state after the
    * current command (ctx->state is the state before it); NULL otherwise.
    */
   const struct g4val_state *next;
   enum g4val_walk_end walk_end;     /* set by P2 before EXEC_END */
   struct g4val_ann_index *ann_index;   /* P2: annotation lookups */

   uint64_t rule_scratch[G4VAL_RULE_COUNT][G4VAL_RULE_SCRATCH_WORDS];

   struct g4val_exec_result *res;
};

/* --- entry points between packages ------------------------------------- */

/* P2 (g4val_walk.c): the whole walk of ctx->cap, as described at the top.
 * G4VAL_OK when the walk ran (findings or not), an error when the capture
 * cannot be walked at all.
 */
int g4val_walk(struct g4val_ctx *ctx);

/* P2 (g4val_resolve.c): fills @draw from ctx->state at the current packet;
 * allocations under ctx->draw_mem.
 */
int g4val_resolve_draw(struct g4val_ctx *ctx, struct g4val_draw *draw);

/* P2 (g4val_resolve.c): resolves d->addr..+size against the capture, fills
 * d->ref and d->reloc, dispatches DEREF.  True when d->ref.ok.
 */
bool g4val_deref(struct g4val_ctx *ctx, struct g4val_deref *d);

/* P2 (g4val_walk.c): annotation lookups of the current execbuf, G4VAL_NONE
 * when not annotated or not found.  Indices into ctx->cap->ann->allocs /
 * kernels / draws / hostops / packets.
 *    alloc_at   the allocation of object @bo that contains byte @offset
 *    kernel_at  the kernel that starts at @offset of @bo
 *    draw_at    the draw annotation of the 3DPRIMITIVE at @offset of @bo
 *    hostop_at  the host-op range that starts at @offset of @bo
 *    packet_at  the packet annotation that starts at @offset of @bo
 */
uint32_t g4val_ann_alloc_at(const struct g4val_ctx *ctx, uint32_t bo,
                            uint64_t offset);
uint32_t g4val_ann_kernel_at(const struct g4val_ctx *ctx, uint32_t bo,
                             uint64_t offset);
uint32_t g4val_ann_draw_at(const struct g4val_ctx *ctx, uint32_t bo,
                           uint64_t offset);
uint32_t g4val_ann_hostop_at(const struct g4val_ctx *ctx, uint32_t bo,
                             uint64_t offset);
uint32_t g4val_ann_packet_at(const struct g4val_ctx *ctx, uint32_t bo,
                             uint64_t offset);
/* True when the annotation lists allocations in object @bo. */
bool g4val_ann_has_allocs(const struct g4val_ctx *ctx, uint32_t bo);

/* P2 (g4val_walk.c): index into ctx->cap->bos[@bo].relocs of the entry for
 * the dword at byte @offset, or G4VAL_NONE (sorted lookup, built per
 * object on first use).
 */
uint32_t g4val_reloc_at(const struct g4val_ctx *ctx, uint32_t bo,
                        uint64_t offset);

/* P2 (g4val_resolve.c): fills @blt for the XY_*_BLT @pkt (dereferences
 * destination and source, dispatching DEREF).
 */
int g4val_resolve_blt(struct g4val_ctx *ctx, const struct g4val_packet *pkt,
                      struct g4val_blt *blt);

/* P2 (g4val_walk.c): dispatches @ev to the enabled ACTIVE rules (unless
 * G4VAL_OPT_NO_RULES) and to the session observer.
 */
void g4val_emit_event(struct g4val_ctx *ctx, const struct g4val_event *ev);

/* P2: packet info of packet @seq of the current execbuf, or NULL. */
const struct g4val_packet_info *g4val_packet_info_get(const struct g4val_ctx *ctx,
                                                      uint32_t seq);

/* P2: name of a dereference kind ("unit state", ...). */
const char *g4val_deref_kind_name(enum g4val_deref_kind kind);

/* P0 (g4val_report.c): records a finding of @rule at packet @at (NULL: the
 * current packet), with @conflict_seq the packet that set the conflicting
 * state (G4VAL_NONE if none).  De-duplicated on (rule, site, conflict
 * site), and on the message when there is no site.
 */
void g4val_finding(struct g4val_ctx *ctx, enum g4val_rule_id rule,
                   const struct g4val_packet *at, uint32_t conflict_seq,
                   const char *fmt, ...) PRINTFLIKE(5, 6);

/* P0: site string of packet @seq of the current execbuf, or NULL. */
const char *g4val_packet_site(struct g4val_ctx *ctx, uint32_t seq,
                              char *buf, size_t size);

/* P5 (g4val_record.c): record writer of the session.  Opened by
 * g4val_create() when opts->record_path is set; every call returns
 * G4VAL_ERR_NOT_IMPLEMENTED until P5.
 */
int g4val_record_open(struct g4val *v, const char *path,
                      struct g4val_record_writer **out);
void g4val_record_close(struct g4val_record_writer *w);
int g4val_record_exec_begin(struct g4val_ctx *ctx);
int g4val_record_draw(struct g4val_ctx *ctx, const struct g4val_draw *draw);
int g4val_record_blt(struct g4val_ctx *ctx, const struct g4val_blt *blt);
int g4val_record_postsync(struct g4val_ctx *ctx,
                          const struct g4val_packet *pc);
int g4val_record_exec_end(struct g4val_ctx *ctx);

/* P0 helper: expands "%p" to the pid; result under @mem_ctx. */
char *g4val_expand_path(void *mem_ctx, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_PRIV_H */
