/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Shared by the three parts of the 3D draw path (compiled with
 * -DGFX_VERx10=45):
 *
 *  - genX_draw.c: the draw itself (unit states, viewports, CURBE, URB,
 *    vertex input, 3DPRIMITIVE), application draws, clears and the
 *    internal copy, resolve and blit draws;
 *  - genX_draw_programs.c: the VS/FS variant keys and the CLIP/SF kernels
 *    of a draw, genX(draw_get_programs);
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
   uint16_t internal_swizzle;    /* key swizzle (view_key_swizzle) of both */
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
};

struct curbe_layout {
   uint32_t wm_start, clip_start, vs_start, total;
};

/* Gen4 cube-compatible images have the 3D-like layout (isl GFX4_3D; G45
 * PRM Vol. 1a 6.17.4.1: "stored in the same way as 3D surfaces ... the
 * depth is ... not reduced for each MIP"), so Minimum Array Element of a 2D
 * render target or depth buffer does not address their faces.  A face is
 * rendered through a single-image surface at its tile plus intra-tile X/Y
 * offsets, as crocus does for Gen4 cube render targets (crocus_state.c
 * emit_surface_state, adjust_surf).  Returns false for other images.
 */
static inline bool
face_image_surf(const struct isl_device *isl_dev,
                const struct g4vk_image *image, uint32_t level,
                uint32_t layer, struct isl_surf *surf, uint64_t *offset_B,
                uint32_t *x_sa, uint32_t *y_sa)
{
   if (image->surf.dim_layout != ISL_DIM_LAYOUT_GFX4_3D ||
       image->vk.image_type == VK_IMAGE_TYPE_3D)
      return false;
   isl_surf_get_image_surf(isl_dev, &image->surf, level, layer, 0, surf,
                           offset_B, x_sa, y_sa, NULL);
   return true;
}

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

/* A cube view of an image with the 2D-array layout (not a 6-layer
 * cube-compatible one): sampled as a 2D array with the face selected in
 * the shader (g4vk_nir_tex.c, G4VK_TX_CUBE_ARRAY).
 */
static inline bool
cube_view_as_array(const struct g4vk_image_view *view)
{
   const struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   return (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
           view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
          !(image->surf.usage & ISL_SURF_USAGE_CUBE_BIT);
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
};

/* Picks or compiles the VS and FS variants and the CLIP and SF kernels
 * for @ds.  False (and the draw refused on @cmd) on failure.
 */
bool genX(draw_get_programs)(struct g4vk_cmd_buffer *cmd,
                             const struct draw_state *ds,
                             struct draw_programs *p);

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

#endif /* GENX_DRAW_H */
