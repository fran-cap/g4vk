/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Shared by the three parts of the 3D draw path (compiled with
 * -DGFX_VERx10=45):
 *
 *  - genX_draw.c: the draw itself (unit states, viewports, CURBE, URB,
 *    vertex input, 3DPRIMITIVE), application draws, clears and the
 *    internal copy, resolve and blit draws;
 *  - genX_draw_programs.c: the VS/FS variants and the CLIP/SF kernels of a
 *    draw, genX(draw_get_programs); their keys: g4vk_prog_key.c;
 *  - genX_draw_bindings.c: binding tables, SURFACE_STATE and
 *    SAMPLER_STATE of a draw, genX(draw_emit_bindings).
 *
 * Include last among the driver headers (it includes genX_emit.h).
 */

#ifndef GENX_DRAW_H
#define GENX_DRAW_H

#include <assert.h>
#include <math.h>
#include <stdint.h>

#include "compiler/elk/elk_compiler.h"
#include "compiler/nir/nir.h"
#include "isl/isl.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "vk_format.h"
#include "vk_graphics_state.h"

#include "genX_emit.h"

struct draw_vb {
   struct g4vk_bo *bo;
   uint64_t offset;
   uint64_t size;
   uint32_t stride;
   bool per_instance;
};

struct draw_ve {
   uint32_t binding;
   enum isl_format format;
   uint32_t offset;
};

struct draw_stencil {
   VkStencilOp fail, pass, depth_fail;
   VkCompareOp compare;
   uint8_t compare_mask, write_mask, reference;
};

/* Everything emit_draw() needs; filled from the dynamic state for
 * application draws, synthesised for clears.
 */
struct draw_state {
   struct g4vk_shader *vs, *fs;
   uint32_t topology;            /* _3DPRIM_* */
   enum mesa_prim reduced;       /* MESA_PRIM_POINTS / LINES / TRIANGLES */
   bool primitive_restart;
   /* Clears (emit_rect_draw): a RECTLIST in screen space, so the CLIP unit
    * is off and the SF viewport transform disabled (PRM: RECTLIST needs
    * both; blorp's Gen4 clears, crocus gen4_blorp_exec.h).  Never set for
    * application draws.
    */
   bool rectlist;

   VkViewport viewport;
   VkRect2D scissor;
   VkCullModeFlags cull_mode;
   bool front_ccw;
   bool depth_clip;
   float line_width;
   VkPolygonMode polygon_mode;

   bool depth_bias;
   float bias_constant, bias_slope, bias_clamp;

   bool depth_test, depth_write;
   VkCompareOp depth_compare;
   bool stencil_test;
   struct draw_stencil front, back;

   /* Render targets: FS binding-table slot i writes colour attachment
    * rt_src[i] of the rendering (-1: none) with write_mask[i]
    * (VkColorComponentFlags) and blend_enable[i], which Gen4 keeps in each
    * render target's SURFACE_STATE.  The factors and functions are global
    * (COLOR_CALC_STATE): no independentBlend.
    */
   uint32_t rt_count;
   int8_t rt_src[G4VK_MAX_RTS];
   uint8_t write_mask[G4VK_MAX_RTS];
   bool blend_enable[G4VK_MAX_RTS];
   VkBlendFactor src_rgb, dst_rgb, src_a, dst_a;
   VkBlendOp op_rgb, op_a;
   float blend_constants[4];
   bool logic_op_enable;
   VkLogicOp logic_op;

   /* Push constants and descriptors the shaders read. */
   const uint8_t *push;
   const struct g4vk_descriptor_state *desc;
   /* Internal copy draws: SURFACE_STATE offset of the one texture the FS
    * fetches from, with a default sampler, instead of descriptors.
    */
   uint32_t internal_tex_ss;
   uint32_t internal_tex_ss2;    /* the second texture, if the FS has one */
   uint16_t internal_swizzle;    /* key swizzle (g4vk_image.c
                                  * view_key_swizzle) of both */
   bool internal_linear;         /* internal_tex_ss with a linear filter */

   /* Occlusion statistics: application draws while a query is active,
    * never the driver's clear and copy draws.
    */
   bool statistics;
   /* Application draws: the multisample state for the FS variant (internal
    * draws work on the physical pixels: 0, one sample, every bit).
    */
   uint8_t samples, sample_mask;
   bool alpha_to_coverage;

   uint32_t attribs_valid;       /* by location */
   uint32_t bindings_used;       /* by binding, application VBs */
   /* By binding: stride above the VERTEX_BUFFER_STATE pitch field (set with
    * the strides; vb_repack looks no further when no used binding has one).
    */
   uint32_t big_strides;
   struct draw_ve ve[MESA_VK_MAX_VERTEX_ATTRIBUTES];
   struct draw_vb vb[MESA_VK_MAX_VERTEX_BINDINGS];
};

static inline void
refuse(struct g4vk_cmd_buffer *cmd, const char *what)
{
   mesa_loge("g4vk: draw refused: %s", what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* URB and CURBE layouts of a draw (genX_draw.c compute_urb_layout,
 * compute_curbe_layout).
 */
enum { URB_VS, URB_GS, URB_CLP, URB_SF, URB_CS };

struct urb_layout {
   uint32_t nr[URB_CS + 1];
   uint32_t vsize, sfsize, csize;
   uint32_t vs_start, gs_start, clip_start, sf_start, cs_start, size;
   /* Fewer than the preferred entries (compute_urb_layout): the next draw
    * with other entry sizes lays the URB out again.
    */
   uint32_t constrained;
};

struct curbe_layout {
   uint32_t wm_start, clip_start, vs_start, total;
};

/* (face_image_surf and cube_view_as_array are in g4vk_private.h: view
 * creation uses them too.)
 */

/* The descriptor a bind-map entry refers to; NULL (and an error on @cmd)
 * if its set is not bound.
 */
static inline const struct g4vk_descriptor *
lookup_descriptor(struct g4vk_cmd_buffer *cmd,
                  const struct g4vk_descriptor_state *desc,
                  const struct g4vk_bind_entry *e,
                  const struct g4vk_descriptor_set_binding_layout **bl_out)
{
   const struct g4vk_descriptor_set *set =
      e->set < G4VK_MAX_SETS ? desc->sets[e->set] : NULL;
   if (set == NULL || e->binding >= set->layout->binding_count) {
      refuse(cmd, "a shader reads a descriptor set that is not bound");
      return NULL;
   }
   const struct g4vk_descriptor_set_binding_layout *bl =
      &set->layout->bindings[e->binding];
   if (e->element >= bl->descriptor_count) {
      refuse(cmd, "a descriptor index outside its binding");
      return NULL;
   }
   if (bl_out != NULL)
      *bl_out = bl;
   return &set->descriptors[bl->descriptor_index + e->element];
}

/* The programs of a draw (genX_draw_programs.c). */
struct draw_programs {
   struct g4vk_variant *vs, *fs, *clip, *sf;
   const struct elk_vs_prog_data *vs_pd;
   const struct elk_fs_prog_data *fs_pd;
   const struct elk_clip_prog_data *clip_pd;
   const struct elk_sf_prog_data *sf_pd;
   uint32_t color_outputs;   /* render targets the FS variant writes */
   bool depth_test, depth_write, stencil_test, stencil_write;
   /* CLIP_STATE UserClipDistanceClipTestEnableBitmask: the VS's
    * gl_ClipDistance elements, or 0 when the FS clips them by discard.
    */
   uint8_t clip_test_mask;
};

/* Picks or compiles the VS and FS variants and the CLIP and SF kernels
 * for @ds.  False (and the draw refused on @cmd) on failure.
 */
bool genX(draw_get_programs)(struct g4vk_cmd_buffer *cmd,
                             const struct draw_state *ds,
                             struct draw_programs *p);

/* Whether the programs genX(draw_get_programs) picks for @ds depend on
 * the bound descriptors (the texture and sampler key bits, and with @push
 * the UBO push masks): the dirty tracking re-derives the programs at a
 * descriptor bind only then.
 */
bool genX(draw_programs_read_descriptors)(const struct draw_state *ds,
                                          bool push);

/* Adaptive UBO push (genX_draw.c): a signature of the source buffers and
 * offsets of the bound shaders' UBO push candidates.
 */
uint64_t genX(draw_ubo_push_sources)(const struct g4vk_cmd_buffer *cmd);

/* The binding tables and sampler arrays of a draw, by offset in the state
 * BO, with each stage's buffer sizes by surface slot (CURBE parameters
 * G4VK_PARAM_BUFFER_SIZE).
 */
struct draw_bindings {
   uint32_t vs_bt, vs_bt_count, fs_bt, fs_bt_count;
   uint32_t vs_samp, fs_samp;
   uint32_t vs_sizes[G4VK_MAX_STAGE_SURFACES];
   uint32_t fs_sizes[G4VK_MAX_STAGE_SURFACES];
};

/* Packs the render-target surfaces, both stages' binding tables (with
 * their SURFACE_STATEs) and sampler arrays into the current state BO,
 * which the caller has reserved space in.  False (and the error recorded
 * on @cmd) on failure.
 */
bool genX(draw_emit_bindings)(struct g4vk_cmd_buffer *cmd,
                              const struct draw_state *ds,
                              const struct draw_programs *p,
                              struct draw_bindings *out);

/* G4VK_DEBUG=capture (g4vk_capture.c): what emit_draw knows about a draw
 * it has just recorded.  Here rather than in g4vk_private.h because the
 * structures it refers to are the draw path's own.
 */
struct draw_capture {
   const struct draw_state *ds;      /* as emitted (scaled for 4x) */
   const struct g4vk_draw *draw;
   const struct draw_programs *p;
   const struct urb_layout *urb;
   const struct curbe_layout *curbe;
   const struct draw_bindings *b;
   /* Indirect draws (ind_bo NULL: a direct draw). */
   struct g4vk_bo *ind_bo;
   uint64_t ind_offset;
   uint32_t ind_count, ind_stride;
   struct g4vk_bo *count_bo;         /* NULL: not a Count variant */
   uint64_t count_offset;
   uint32_t params_vb;               /* draw-parameter VB, UINT32_MAX: none */
   uint32_t sf_cull_mode;            /* SF_STATE CullMode as programmed */
   bool thread_dispatch;             /* WM ThreadDispatchEnable */
   bool writes_depth, depth_bias;
   /* The CURBE allocation, and whether it has pushed UBO ranges (filled
    * at submit time, genX_draw.c "UBO range push").
    */
   uint32_t curbe_offset;
   bool ubo_pushed;
};

/* Serialises the draw and records the CPU job that writes its capture at
 * submit time.  Called only with G4VK_DEBUG_CAPTURE set.
 */
void genX(capture_draw)(struct g4vk_cmd_buffer *cmd,
                        const struct draw_capture *dc);

#endif /* GENX_DRAW_H */
