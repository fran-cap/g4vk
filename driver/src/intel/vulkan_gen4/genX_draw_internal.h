/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Shared by the files of a draw's recording only (genX_draw.h lists the
 * parts): the state a draw keeps for the next one, the groups of the dirty
 * tracking, and the functions that cross a file.  What every application
 * draw runs before it finds out that there is nothing to do is inline here;
 * what is called sits behind a changed input or does the emission.
 */

#ifndef GENX_DRAW_INTERNAL_H
#define GENX_DRAW_INTERNAL_H

#include "util/log.h"

#include "genX_draw.h"

/* ---- State space of a draw ----------------------------------------------- */

/* Upper bound of the indirect state one draw allocates (emit_draw), not
 * counting vertex data of internal draws, for @entries binding-table
 * entries (render targets included) and @samplers samplers over both
 * stages and @curbe CURBE units.  Every allocation is counted with its
 * alignment as padding:
 * - fixed: SF/CLIP/CC viewports 32 + 16 + 8, VS/GS/CLIP/SF/WM unit states
 *   28 + 28 + 44 + 32 + 32, each at 32 (8 * 32 padding); COLOR_CALC_STATE
 *   32 at 64; draw parameters 16 at 16: 252 + 256 + 64 + 16 + 16 = 604;
 * - per binding-table entry: 4 + SURFACE_STATE 24 at 32 (isl ss.size and
 *   ss.align on Gen4) = 60, plus 32 padding per stage's table;
 * - per sampler: SAMPLER_BORDER_COLOR_STATE 48 at 32 + SAMPLER_STATE 16 =
 *   96, plus 32 padding per stage's sampler array;
 * - CURBE: 64 per unit, at 64. */
#define DRAW_STATE_FIXED_BYTES                                              \
   (4 * (GENX(SF_VIEWPORT_length) + GENX(CLIP_VIEWPORT_length) +             \
         GENX(CC_VIEWPORT_length) + GENX(VS_STATE_length) +                  \
         GENX(GS_STATE_length) + GENX(CLIP_STATE_length) +                   \
         GENX(SF_STATE_length) + GENX(WM_STATE_length) +                     \
         GENX(COLOR_CALC_STATE_length)) +                                    \
    8 * 32 + 64 + 16 + 16)
#define DRAW_STATE_ENTRY_BYTES (4 + 4 * GENX(RENDER_SURFACE_STATE_length) + 32)
#define DRAW_STATE_SAMPLER_BYTES                                            \
   (4 * (GENX(SAMPLER_BORDER_COLOR_STATE_length) +                           \
         GENX(SAMPLER_STATE_length)) + 32)
#define DRAW_STATE_BOUND(entries, samplers, curbe)                          \
   (DRAW_STATE_FIXED_BYTES +                                                 \
    2 * 32 + (entries) * DRAW_STATE_ENTRY_BYTES +                            \
    2 * 32 + (samplers) * DRAW_STATE_SAMPLER_BYTES +                         \
    (curbe) * 64 + 64)

/* The bound at the advertised per-stage limits (g4vk_device.c): VS 40
 * resources (12 UBOs + 4 SSBOs + 16 sampled images + 4 storage images +
 * 4 input attachments), FS the same plus 8 render targets
 * (maxPerStageResources 48), 16 samplers per stage, CURBE at most 32 units
 * (emit_draw):
 *   604 + (64 + 88 * 60) + (64 + 32 * 96) + (32 * 64 + 64)
 *   = 604 + 5344 + 3136 + 2112 = 11196 bytes.
 * Internal draws reserve this much (their callers allocate surface states
 * first and rely on the same constant); application draws reserve the
 * larger of this and their own bound (the lowering allows more binding-
 * table entries per stage than the per-kind limits add up to).
 */
#define DRAW_STATE_BYTES DRAW_STATE_BOUND(40 + 8 + 40, 2 * 16, 32)

/* ---- UBO range push (genX_draw_ubo.c) ------------------------------------ */

#define UBO_PUSH_TAG 0x67347075u   /* "up4g" */

/* One pushed range of a draw: @len bytes at CURBE dword @dw, of which the
 * first @copy come from @bo at @offset.
 */
struct ubo_push_src {
   uint32_t dw;
   uint32_t len;
   uint32_t copy;
   struct g4vk_bo *bo;
   uint64_t offset;
   struct g4vk_device_memory *mem;
   uint32_t gen;
};

/* The pushed ranges of the programs and bindings in force (struct
 * draw_ctx): valid from the G_CURBE that filled them until G_PROG or G_BIND
 * runs again.  Descriptor binds, dynamic offsets and a moved alias
 * generation all reach G_BIND (G4VK_DIRTY_DESC, "Dirty tracking"), so a draw
 * that changes only push constants does not walk the descriptors again.
 */
struct ubo_push_cache {
   bool valid;
   uint32_t n;
   struct ubo_push_src src[8];
};

/* The tag of @s at its place in @curbe_map: what makes two CURBEs with a
 * pushed range equal for the draw state cache (the copy is the same bytes
 * when the source and sizes are, "UBO range push").
 */
static inline void
write_ubo_tag(uint32_t *curbe_map, const struct ubo_push_src *s)
{
   uint32_t *tag = curbe_map + s->dw;
   tag[0] = UBO_PUSH_TAG;
   tag[1] = (uint32_t)(uintptr_t)s->bo;
   tag[2] = (uint32_t)((uint64_t)(uintptr_t)s->bo >> 32);
   tag[3] = (uint32_t)s->offset;
   tag[4] = (uint32_t)(s->offset >> 32);
   tag[5] = s->copy;
   tag[6] = s->len;
   tag[7] = UBO_PUSH_TAG;
}

/* The tags of the pushed ranges of @pd in @curbe_map and their sources. */
void genX(fill_ubo_push)(const struct draw_state *ds,
                         const struct g4vk_shader *shader,
                         const struct elk_stage_prog_data *pd,
                         uint32_t *curbe_map, uint32_t stage_dw,
                         uint32_t end_dw, struct ubo_push_src *src,
                         uint32_t *n);

/* The copies of the CURBE just committed at @curbe_off. */
bool genX(record_ubo_push)(struct g4vk_cmd_buffer *cmd, uint32_t curbe_off,
                           const struct ubo_push_src *src, uint32_t n);

/* ---- Emission (genX_draw_emit.c) ----------------------------------------- */

/* Indirect draws: @count commands at @offset + i * @stride in @bo, read
 * at submit time (struct g4vk_host_op).
 */
struct draw_indirect {
   struct g4vk_bo *bo;
   uint64_t offset;
   uint32_t count;            /* the maximum for the Count variants */
   uint32_t stride;
   struct g4vk_bo *count_bo;  /* NULL: not a Count variant */
   uint64_t count_offset;
};

/* What a draw has packed into the state BO, by offset. */
struct draw_units {
   uint32_t sf_vp, clip_vp, cc_vp;
   uint32_t vs, gs, clip, sf, wm, cc;
   uint32_t curbe;
   /* Draw parameters on VB params_vb (16), or params_vb UINT32_MAX. */
   uint32_t params;
   uint32_t params_vb;
   /* A unit state was committed (not reused from an earlier draw). */
   bool units_changed;
   /* The CURBE contents were committed to a new offset. */
   bool curbe_changed;
};

/* Unit state the WM, CC and command stages share. */
struct draw_derived {
   bool writes_color;
   bool blend;
   bool dummy_blend;
   bool writes_depth;
   bool depth_bias;
};

/* The groups of a draw that the dirty tracking can skip ("Dirty tracking",
 * genX_draw_state.c).  The pointer group (PIPELINED_POINTERS, URB_FENCE,
 * CS_URB_STATE, CONSTANT_BUFFER, BINDING_TABLE_POINTERS) runs whenever
 * G_PROG, G_BIND, G_UNITS or G_CURBE does; the draw parameters, their
 * vertex buffer and 3DPRIMITIVE are emitted by every draw.
 */
#define G_PROG    (1u << 0)   /* programs, URB and CURBE layouts */
#define G_VP      (1u << 1)   /* SF/CLIP/CC viewports */
#define G_BIND    (1u << 2)   /* binding tables, surfaces, samplers */
#define G_UNITS   (1u << 3)   /* VS/GS/CLIP/SF/WM/CC unit states */
#define G_CURBE   (1u << 4)   /* CURBE contents */
#define G_CCOLOR  (1u << 5)   /* 3DSTATE_CONSTANT_COLOR */
#define G_CLAMP   (1u << 6)   /* 3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP */
#define G_VE      (1u << 7)   /* 3DSTATE_VERTEX_ELEMENTS */
#define G_VB      (1u << 8)   /* 3DSTATE_VERTEX_BUFFERS of the application */
#define G_IB      (1u << 9)   /* 3DSTATE_INDEX_BUFFER */
#define G_EMITTED (G_VP | G_BIND | G_UNITS | G_CURBE | G_CCOLOR | G_CLAMP |  \
                   G_VE | G_VB | G_IB)
#define G_ALL     (G_PROG | G_EMITTED)
/* What reads the programs (or the layouts) when they change. */
#define G_PROG_READERS (G_BIND | G_UNITS | G_CURBE | G_CLAMP | G_VE | G_VB)

/* What the groups of the last draw derived, for the groups a draw skips.
 * Application draws keep one in struct app_draw; internal draws use one
 * of their own and run every group.
 */
struct draw_ctx {
   struct draw_programs p;
   struct urb_layout urb;
   struct curbe_layout curbe;
   struct draw_bindings b;
   struct draw_derived d;
   struct draw_units u;
   struct ubo_push_cache push;   /* emit_curbe */
   uint32_t used_bindings;   /* emit_vertex_elements */
   /* The index buffer in the batch is the bound one with this draw's
    * primitive restart (G_IB ran for an indexed draw since it last
    * changed).
    */
   bool ib_ok;
   /* The groups the last draw ran (checkdirty). */
   uint32_t ran;
};

/* A 4-sample rendering runs at twice the size: everything in pixels is
 * scaled (the depth-bias slope too: a physical pixel is half a logical
 * one).  Returns @ds, or @scaled holding the scaled copy.
 */
static inline const struct draw_state *
scale_draw_state(const struct g4vk_rendering *r, const struct draw_state *ds,
                 struct draw_state *scaled)
{
   const uint32_t sc = g4vk_rendering_scale(r);
   if (sc == 1)
      return ds;
   *scaled = *ds;
   scaled->viewport.x *= sc;
   scaled->viewport.y *= sc;
   scaled->viewport.width *= sc;
   scaled->viewport.height *= sc;
   scaled->scissor.offset.x *= sc;
   scaled->scissor.offset.y *= sc;
   scaled->scissor.extent.width *= sc;
   scaled->scissor.extent.height *= sc;
   scaled->line_width *= sc;
   scaled->bias_slope *= sc;
   return scaled;
}

static inline bool
programs_equal(const struct draw_programs *a, const struct draw_programs *b)
{
   return a->vs == b->vs && a->fs == b->fs && a->clip == b->clip &&
          a->sf == b->sf && a->color_outputs == b->color_outputs &&
          a->depth_test == b->depth_test && a->depth_write == b->depth_write &&
          a->stencil_test == b->stencil_test &&
          a->stencil_write == b->stencil_write;
}

/* The URB and CURBE layouts of @p; @prev: the URB layout in force, or NULL. */
bool genX(compute_layouts)(struct g4vk_cmd_buffer *cmd,
                           const struct draw_programs *p,
                           const struct urb_layout *prev,
                           struct urb_layout *urb, struct curbe_layout *curbe);

/* One draw of @ds: the groups @g (G_*) derived into @c, then the commands. */
void genX(emit_draw_body)(struct g4vk_cmd_buffer *cmd,
                          const struct draw_state *ds, struct draw_ctx *c,
                          uint32_t g, const struct g4vk_draw *draw,
                          const struct draw_indirect *ind);

/* One draw of the driver's own (genX_meta.c), every group. */
void genX(emit_internal_draw)(struct g4vk_cmd_buffer *cmd,
                              const struct draw_state *ds,
                              const struct g4vk_draw *draw);

static inline void
emit_draw(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
          struct draw_ctx *c, uint32_t g, const struct g4vk_draw *draw,
          const struct draw_indirect *ind)
{
   /* G4VK_PERF=2: the time spent emitting each draw. */
   if (likely(g4vk_perf < 2)) {
      genX(emit_draw_body)(cmd, ds, c, g, draw, ind);
      return;
   }
   const int64_t start = os_time_get_nano();
   genX(emit_draw_body)(cmd, ds, c, g, draw, ind);
   cmd->stats.v[G4VK_STAT_draw_ns] += os_time_get_nano() - start;
}

/* checkdirty: what the batch holds (@c) against @ds, compare-only. */
void genX(draw_check_emitted)(struct g4vk_cmd_buffer *cmd,
                              const struct draw_state *ds,
                              const struct draw_programs *p,
                              const struct urb_layout *urb,
                              const struct curbe_layout *curbe,
                              const struct draw_ctx *c,
                              const struct g4vk_draw *draw);

/* checkdirty found @group stale: logs it and aborts. */
void genX(dirty_check_failed)(const char *group);

/* ---- Draw state and dirty tracking (genX_draw_state.c) ------------------- */

/* The application draw context (in cmd->state.draw_ctx). */
struct app_draw {
   struct draw_state ds;      /* unscaled, from the dynamic state */
   struct draw_ctx c;
   /* The shaders' variant keys read descriptors (texture_key,
    * ubo_push_mask), and without the UBO push masks (texture_key only).
    */
   bool prog_reads_desc;
   bool prog_reads_tex;
   /* checkdirty: the inputs of the bindings when G_BIND last ran. */
   struct g4vk_descriptor_state desc;
   uint64_t desc_set_serial[G4VK_MAX_SETS];
   struct g4vk_rendering rendering;
};

static_assert(sizeof(struct app_draw) <= G4VK_DRAW_CTX_QWORDS * sizeof(uint64_t),
              "G4VK_DRAW_CTX_QWORDS too small");

static inline struct app_draw *
app_draw(struct g4vk_cmd_buffer *cmd)
{
   return (struct app_draw *)cmd->state.draw_ctx;
}

/* The debug bits under which every application draw runs every group. */
#define DIRTY_OFF_BITS (G4VK_DEBUG_NODIRTY | G4VK_DEBUG_NOSTATECACHE |        \
                        G4VK_DEBUG_CAPTURE)

static inline bool
checkdirty(void)
{
   return MESA_DEBUG || unlikely(g4vk_debug & G4VK_DEBUG_CHECKDIRTY);
}

/* Selects the layer offset of the attachments for the next draws. */
static inline void
set_layer_offset(struct g4vk_cmd_buffer *cmd, uint32_t offset)
{
   if (cmd->state.rendering.layer_offset != offset) {
      cmd->state.rendering.layer_offset = offset;
      cmd->state.fb_emitted = false;
   }
}

/* Multiview: the views a draw is replayed for (bit 0 alone otherwise). */
static inline uint32_t
draw_views(const struct g4vk_cmd_buffer *cmd)
{
   return cmd->state.rendering.view_mask ? cmd->state.rendering.view_mask : 1;
}

/* prepare_app_draw (genX_draw.c) for a draw with something dirty: the groups
 * to run, @a->ds up to date; ~0u if the draw is refused.
 */
uint32_t genX(prepare_app_draw_groups)(struct g4vk_cmd_buffer *cmd,
                                       struct app_draw *a);

/* checkdirty: the inputs of the bindings as the last G_BIND saw them. */
void genX(save_binding_inputs)(struct g4vk_cmd_buffer *cmd,
                               struct app_draw *a);

/* checkdirty, after an application draw that skipped a group; aborts on a
 * difference.
 */
void genX(check_draw)(struct g4vk_cmd_buffer *cmd, struct app_draw *a,
                      const struct g4vk_draw *draw);

/* ---- Adaptive UBO push (genX_draw_ubo.c) --------------------------------- */

#define UBO_ADAPT_RELOAD_NS 110
#define UBO_ADAPT_NEW_NS    1000
#define UBO_ADAPT_VERT_NS   4
#define UBO_ADAPT_SWITCH_NS 2200
#define UBO_ADAPT_REWRITE_NS 300
#define UBO_ADAPT_BIG_VERTS                                                  \
   ((UBO_ADAPT_NEW_NS + UBO_ADAPT_RELOAD_NS) / UBO_ADAPT_VERT_NS)

/* One estimate step at a small draw: with a descriptor change (@desc), or
 * after UBO_ADAPT_STEP_VERTS small-draw vertices without one (so that the
 * pull cost of unchanging draws also reaches the mode).
 */
#define UBO_ADAPT_STEP_VERTS 64

/* One step of the estimates (above UBO_ADAPT_STEP_VERTS). */
void genX(ubo_adapt_step)(struct g4vk_cmd_buffer *cmd, bool desc);

/* The push/pull choice of an application draw of @verts vertices x
 * instances (UINT64_MAX: unknown, an indirect draw).
 */
static ALWAYS_INLINE void
ubo_adapt_draw(struct g4vk_cmd_buffer *cmd, uint64_t verts)
{
   struct g4vk_ubo_adapt *a = &cmd->state.ubo_adapt;
   if (unlikely(cmd->state.dirty & (G4VK_DIRTY_SHADERS | G4VK_DIRTY_ALL))) {
      const struct g4vk_shader *vs = cmd->state.vs, *fs = cmd->state.fs;
      a->active = !(g4vk_debug & G4VK_DEBUG_NOUBOPUSH) &&
                  ((vs != NULL && vs->ubo_cand_count > 0) ||
                   (fs != NULL && fs->ubo_cand_count > 0));
   }
   if (likely(!a->active))
      return;
   const bool big = verts >= UBO_ADAPT_BIG_VERTS;
   if (big != a->last_big) {
      a->switches++;
      a->last_big = big;
   }
   if (!big) {
      a->pend_verts += verts;
      a->pend_rewrites += !!(cmd->state.dirty & G4VK_DIRTY_PUSH);
      const bool desc = cmd->state.dirty & G4VK_DIRTY_DESC;
      if (desc || a->pend_verts >= UBO_ADAPT_STEP_VERTS)
         genX(ubo_adapt_step)(cmd, desc);
   }
   const bool pull = !big && a->pull;
   if (pull != a->cur_pull) {
      a->cur_pull = pull;
      cmd->state.dirty |= G4VK_DIRTY_UBO_CHOICE;
      g4vk_stat_cmd(cmd, ubo_adapt_switches, 1);
   }
   if (pull)
      g4vk_stat_cmd(cmd, ubo_adapt_pull, 1);
   else
      g4vk_stat_cmd(cmd, ubo_adapt_push, 1);
}

/* ---- Workarounds (genX_draw_workarounds.c) ------------------------------- */

#define VB_PITCH_MAX 2047

/* vb_repack for a draw state with a stride above the pitch field. */
const struct draw_state *genX(vb_repack_bindings)(struct g4vk_cmd_buffer *cmd,
                                                  const struct draw_state *ds,
                                                  const struct g4vk_draw *draw,
                                                  struct draw_state *out);

/* @ds with every binding of a stride above the pitch field that an
 * attribute reads repacked for @draw (NULL: an indirect draw), in @out; @ds
 * itself if there is none.  NULL on failure (recorded on @cmd).
 */
static inline const struct draw_state *
vb_repack(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
          const struct g4vk_draw *draw, struct draw_state *out)
{
   /* The per-draw cost when nothing is repacked: one test. */
   if (likely((ds->big_strides & ds->bindings_used) == 0))
      return ds;
   return genX(vb_repack_bindings)(cmd, ds, draw, out);
}

/* The layer-0 temporary that @layer (attachment layer plus layer offset) of
 * the depth attachment is redirected to, or NULL.
 */
static inline struct g4vk_image *
ds_redirect_temp(const struct g4vk_rendering *r, uint32_t layer)
{
   for (uint32_t i = 0; i < r->ds_redirect_count; i++) {
      if (r->ds_redirect[i].layer == layer)
         return r->ds_redirect[i].temp;
   }
   return NULL;
}

/* Redirects the depth layer the next application draw renders to, if it
 * needs that.  False on failure.
 */
bool genX(ds_redirect_begin)(struct g4vk_cmd_buffer *cmd);

/* ds_redirect_begin for every view of the next application draw. */
static inline bool
ds_redirect_draw(struct g4vk_cmd_buffer *cmd)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   const struct g4vk_shader *fs = cmd->state.fs;
   if (likely(r->ds.image == NULL || !r->has_depth || fs == NULL ||
              !(fs->nir->info.outputs_written &
                BITFIELD64_BIT(FRAG_RESULT_DEPTH))))
      return true;
   if (r->view_mask == 0)
      return genX(ds_redirect_begin)(cmd);
   bool ok = true;
   u_foreach_bit(view, r->view_mask) {
      set_layer_offset(cmd, view);
      ok = ok && genX(ds_redirect_begin)(cmd);
   }
   set_layer_offset(cmd, 0);
   return ok;
}

/* The shadow copies the next application draw needs.  False on failure. */
bool genX(shadow_sync_draw)(struct g4vk_cmd_buffer *cmd);

#endif /* GENX_DRAW_INTERNAL_H */
