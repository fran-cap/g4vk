/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * 3D pipeline state and draws: the Gen4 paths of crocus_state.c
 * (crocus_upload_render_state and the GFX_VER < 6 unit-state code), with
 * Vulkan conventions:
 *
 *  - clip-space Z in [0, 1].  CLIP_STATE.APIMode = D3D makes the
 *    fixed-function clip test flag z < 0 (PRM V2 VertexClipTest pseudocode,
 *    docs/research/05).  The elk CLIP kernel would clip such primitives
 *    against its built-in GL near plane z = -w; with a non-zero
 *    nr_userclip in the key it instead reads all plane equations from
 *    CURBE (elk_clip_tri.c/elk_clip_line.c, deref_4f(plane_ptr)), where the
 *    near plane is (0, 0, 1, 0), i.e. z >= 0.  The user planes are only
 *    selected for the VS's gl_ClipDistance elements
 *    (UserClipDistanceClipTestEnableBitmask), whose distances the kernel
 *    reads from the VUE.  No VS change, no depth range remapping, no
 *    precision loss;
 *  - upper-left origin, Y not flipped: SF_VIEWPORT is the Vulkan viewport
 *    transform as written, so a negative height flips;
 *  - first-vertex provoking vertex (crocus's flatshade_first values);
 *  - front face as in hasvk (VK_FRONT_FACE_COUNTER_CLOCKWISE -> 1).
 *
 * Everything a draw depends on is emitted with that draw, into the same
 * batch: the unit states (VS, GS, CLIP, SF, WM, CC), viewports, binding
 * tables, surface and sampler state, CURBE and the draw-parameter vertex
 * buffer are written into the state BO and pointed at by
 * 3DSTATE_PIPELINED_POINTERS / 3DSTATE_BINDING_TABLE_POINTERS, followed by
 * URB_FENCE, CS_URB_STATE and CONSTANT_BUFFER (docs/research/07 A3/E3:
 * CONSTANT_BUFFER after every URB_FENCE and in every batch).
 * PIPELINE_SELECT and the invariant state are emitted once per command
 * buffer, STATE_BASE_ADDRESS once per state BO; 3DSTATE_PIPELINED_POINTERS
 * and 3DSTATE_BINDING_TABLE_POINTERS always follow it (A2).  The
 * non-pipelined 3DSTATE_DEPTH_BUFFER and 3DSTATE_DRAWING_RECTANGLE are
 * emitted once per render pass (state.fb_emitted).
 *
 * Programs: VS and FS variants from the bound vk_shaders, CLIP and SF
 * kernels from the device cache (g4vk_shader.c).  No GS: Vulkan has no
 * quads or line loops, the primitives that need the Gen4 fixed-function
 * GS kernel.
 */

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

/* Uses GFX_VER: after gen_macros.h. */
#include "common/intel_guardband.h"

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
 * - CURBE: 64 per unit, at 64.
 */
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

static void
refuse(struct g4vk_cmd_buffer *cmd, const char *what)
{
   mesa_loge("g4vk: draw refused: %s", what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* ------------------------------------------------------------------------
 * Vulkan -> hardware enums
 * ------------------------------------------------------------------------ */

static bool
translate_topology(VkPrimitiveTopology t, uint32_t *prim,
                   enum mesa_prim *reduced)
{
   switch (t) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
      *prim = _3DPRIM_POINTLIST; *reduced = MESA_PRIM_POINTS; return true;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
      *prim = _3DPRIM_LINELIST; *reduced = MESA_PRIM_LINES; return true;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
      *prim = _3DPRIM_LINESTRIP; *reduced = MESA_PRIM_LINES; return true;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
      *prim = _3DPRIM_TRILIST; *reduced = MESA_PRIM_TRIANGLES; return true;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
      *prim = _3DPRIM_TRISTRIP; *reduced = MESA_PRIM_TRIANGLES; return true;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
      *prim = _3DPRIM_TRIFAN; *reduced = MESA_PRIM_TRIANGLES; return true;
   default:
      /* Adjacency needs a geometry shader, patches tessellation. */
      return false;
   }
}

static uint32_t
translate_blend_factor(VkBlendFactor f)
{
   switch (f) {
   case VK_BLEND_FACTOR_ZERO:                     return BLENDFACTOR_ZERO;
   case VK_BLEND_FACTOR_ONE:                      return BLENDFACTOR_ONE;
   case VK_BLEND_FACTOR_SRC_COLOR:                return BLENDFACTOR_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:      return BLENDFACTOR_INV_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR:                return BLENDFACTOR_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:      return BLENDFACTOR_INV_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA:                return BLENDFACTOR_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:      return BLENDFACTOR_INV_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA:                return BLENDFACTOR_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:      return BLENDFACTOR_INV_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR:           return BLENDFACTOR_CONST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return BLENDFACTOR_INV_CONST_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA:           return BLENDFACTOR_CONST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return BLENDFACTOR_INV_CONST_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE:       return BLENDFACTOR_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR:               return BLENDFACTOR_SRC1_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:     return BLENDFACTOR_INV_SRC1_COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA:               return BLENDFACTOR_SRC1_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:     return BLENDFACTOR_INV_SRC1_ALPHA;
   default:                                       return BLENDFACTOR_ONE;
   }
}

static bool
translate_blend_op(VkBlendOp op, uint32_t *out)
{
   switch (op) {
   case VK_BLEND_OP_ADD:              *out = BLENDFUNCTION_ADD; return true;
   case VK_BLEND_OP_SUBTRACT:         *out = BLENDFUNCTION_SUBTRACT; return true;
   case VK_BLEND_OP_REVERSE_SUBTRACT: *out = BLENDFUNCTION_REVERSE_SUBTRACT; return true;
   case VK_BLEND_OP_MIN:              *out = BLENDFUNCTION_MIN; return true;
   case VK_BLEND_OP_MAX:              *out = BLENDFUNCTION_MAX; return true;
   default:                           return false;
   }
}

static uint32_t
translate_cull_mode(VkCullModeFlags cull)
{
   switch (cull & VK_CULL_MODE_FRONT_AND_BACK) {
   case VK_CULL_MODE_FRONT_BIT:      return CULLMODE_FRONT;
   case VK_CULL_MODE_BACK_BIT:       return CULLMODE_BACK;
   case VK_CULL_MODE_FRONT_AND_BACK: return CULLMODE_BOTH;
   default:                          return CULLMODE_NONE;
   }
}

/* VkCompareOp is ordered like the Gen compare functions except that it
 * starts at NEVER.
 */
static uint32_t
translate_compare(VkCompareOp op)
{
   static const uint32_t map[] = {
      [VK_COMPARE_OP_NEVER]            = COMPAREFUNCTION_NEVER,
      [VK_COMPARE_OP_LESS]             = COMPAREFUNCTION_LESS,
      [VK_COMPARE_OP_EQUAL]            = COMPAREFUNCTION_EQUAL,
      [VK_COMPARE_OP_LESS_OR_EQUAL]    = COMPAREFUNCTION_LEQUAL,
      [VK_COMPARE_OP_GREATER]          = COMPAREFUNCTION_GREATER,
      [VK_COMPARE_OP_NOT_EQUAL]        = COMPAREFUNCTION_NOTEQUAL,
      [VK_COMPARE_OP_GREATER_OR_EQUAL] = COMPAREFUNCTION_GEQUAL,
      [VK_COMPARE_OP_ALWAYS]           = COMPAREFUNCTION_ALWAYS,
   };
   return op < ARRAY_SIZE(map) ? map[op] : COMPAREFUNCTION_ALWAYS;
}

static uint32_t
translate_stencil_op(VkStencilOp op)
{
   static const uint32_t map[] = {
      [VK_STENCIL_OP_KEEP]                = STENCILOP_KEEP,
      [VK_STENCIL_OP_ZERO]                = STENCILOP_ZERO,
      [VK_STENCIL_OP_REPLACE]             = STENCILOP_REPLACE,
      [VK_STENCIL_OP_INCREMENT_AND_CLAMP] = STENCILOP_INCRSAT,
      [VK_STENCIL_OP_DECREMENT_AND_CLAMP] = STENCILOP_DECRSAT,
      [VK_STENCIL_OP_INVERT]              = STENCILOP_INVERT,
      [VK_STENCIL_OP_INCREMENT_AND_WRAP]  = STENCILOP_INCR,
      [VK_STENCIL_OP_DECREMENT_AND_WRAP]  = STENCILOP_DECR,
   };
   return op < ARRAY_SIZE(map) ? map[op] : STENCILOP_KEEP;
}

/* Sampler comparison: Vulkan returns 1 if ref <op> texel, the hardware 0
 * if texel <op> ref (crocus translate_shadow_func).
 */
static uint32_t
translate_shadow_func(VkCompareOp op)
{
   static const uint32_t map[] = {
      [VK_COMPARE_OP_NEVER]            = PREFILTEROP_ALWAYS,
      [VK_COMPARE_OP_LESS]             = PREFILTEROP_LEQUAL,
      [VK_COMPARE_OP_EQUAL]            = PREFILTEROP_NOTEQUAL,
      [VK_COMPARE_OP_LESS_OR_EQUAL]    = PREFILTEROP_LESS,
      [VK_COMPARE_OP_GREATER]          = PREFILTEROP_GEQUAL,
      [VK_COMPARE_OP_NOT_EQUAL]        = PREFILTEROP_EQUAL,
      [VK_COMPARE_OP_GREATER_OR_EQUAL] = PREFILTEROP_GREATER,
      [VK_COMPARE_OP_ALWAYS]           = PREFILTEROP_NEVER,
   };
   return op < ARRAY_SIZE(map) ? map[op] : PREFILTEROP_NEVER;
}

static uint32_t
translate_wrap(VkSamplerAddressMode mode)
{
   switch (mode) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:               return TCM_WRAP;
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:      return TCM_MIRROR;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:        return TCM_CLAMP;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:      return TCM_CLAMP_BORDER;
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return TCM_MIRROR_ONCE;
   default:                                           return TCM_WRAP;
   }
}

/* ------------------------------------------------------------------------
 * URB and CURBE layout (crocus_calculate_urb_fence, calculate_curbe_offsets)
 * ------------------------------------------------------------------------ */

enum { URB_VS, URB_GS, URB_CLP, URB_SF, URB_CS };

static const struct {
   uint32_t min_nr_entries;
   uint32_t preferred_nr_entries;
   uint32_t min_entry_size;
   uint32_t max_entry_size;
} urb_limits[URB_CS + 1] = {
   { 16, 32, 1, 5 },   /* vs */
   {  4,  8, 1, 5 },   /* gs */
   {  5, 10, 1, 5 },   /* clp */
   /* SF: up to the 5-bit URB Entry Allocation Size field (gen45.xml
    * SF_STATE).  i965's table says 12, which crocus does not enforce
    * either; elk asks for 16 with 15 vec4 varyings (nr_setup_regs * 2,
    * dEQP-VK.pipeline.monolithic.max_varyings.*, maxVertexOutputComponents
    * 64).
    */
   {  1,  8, 1, 32 },  /* sf */
   {  1,  4, 1, 32 },  /* cs */
};

struct urb_layout {
   uint32_t nr[URB_CS + 1];
   uint32_t vsize, sfsize, csize;
   uint32_t vs_start, gs_start, clip_start, sf_start, cs_start, size;
};

static bool
urb_layout_fits(struct urb_layout *l)
{
   l->vs_start = 0;
   l->gs_start = l->nr[URB_VS] * l->vsize;
   l->clip_start = l->gs_start + l->nr[URB_GS] * l->vsize;
   l->sf_start = l->clip_start + l->nr[URB_CLP] * l->vsize;
   l->cs_start = l->sf_start + l->nr[URB_SF] * l->sfsize;
   return l->cs_start + l->nr[URB_CS] * l->csize <= l->size;
}

static bool
compute_urb_layout(const struct intel_device_info *devinfo, uint32_t vsize,
                   uint32_t sfsize, uint32_t csize, struct urb_layout *l)
{
   *l = (struct urb_layout) {
      .vsize = MAX2(vsize, urb_limits[URB_VS].min_entry_size),
      .sfsize = MAX2(sfsize, urb_limits[URB_SF].min_entry_size),
      .csize = MAX2(csize, urb_limits[URB_CS].min_entry_size),
      .size = devinfo->urb.size,
   };
   if (l->vsize > urb_limits[URB_VS].max_entry_size ||
       l->sfsize > urb_limits[URB_SF].max_entry_size ||
       l->csize > urb_limits[URB_CS].max_entry_size)
      return false;

   for (int i = 0; i <= URB_CS; i++)
      l->nr[i] = urb_limits[i].preferred_nr_entries;

   /* G4X: up to 64 VS entries (docs/research/07 A10). */
   l->nr[URB_VS] = 64;
   if (urb_layout_fits(l))
      return true;
   l->nr[URB_VS] = urb_limits[URB_VS].preferred_nr_entries;
   if (urb_layout_fits(l))
      return true;

   for (int i = 0; i <= URB_CS; i++)
      l->nr[i] = urb_limits[i].min_nr_entries;
   return urb_layout_fits(l);
}

/* CURBE in 512-bit units (16 dwords): FS parameters, the CLIP kernel's
 * plane equations, VS parameters.  The pre-gen6 VS reads at least one
 * register "or the GPU would hang" (elk_vec4.cpp, crocus
 * calculate_curbe_offsets).  The total is limited to 32 units (CS_URB_STATE,
 * docs/research/07 C14); elk keeps FS <= 16 and VS <= 32 registers.
 */
#define CLIP_PLANE_COUNT 14  /* 6 fixed + 8 user planes */

struct curbe_layout {
   uint32_t wm_start, clip_start, vs_start, total;
};

static void
compute_curbe_layout(const struct elk_vs_prog_data *vs,
                     const struct elk_fs_prog_data *fs,
                     const struct elk_clip_prog_data *clip,
                     struct curbe_layout *c)
{
   const uint32_t wm_size = DIV_ROUND_UP(fs->base.curb_read_length, 2);
   const uint32_t clip_size = DIV_ROUND_UP(clip->curb_read_length, 2);
   const uint32_t vs_size =
      MAX2(DIV_ROUND_UP(vs->base.base.curb_read_length, 2), 1);
   c->wm_start = 0;
   c->clip_start = wm_size;
   c->vs_start = wm_size + clip_size;
   c->total = wm_size + clip_size + vs_size;
}

/* Clip planes as the CLIP kernel reads them with nr_userclip > 0: the six
 * view-volume planes in elk_clip_init_planes() order (far, near, -y, +y,
 * -x, +x) with the Vulkan near plane z >= 0, then the user planes, whose
 * equations are loaded but not used: the kernel takes gl_ClipDistance from
 * the VUE for them (vertex_src_mask 0x3fc0).
 */
static const float clip_planes[CLIP_PLANE_COUNT][4] = {
   {  0,  0, -1, 1 },
   {  0,  0,  1, 0 },
   {  0, -1,  0, 1 },
   {  0,  1,  0, 1 },
   { -1,  0,  0, 1 },
   {  1,  0,  0, 1 },
   {  0,  0,  0, 1 }, {  0,  0,  0, 1 }, {  0,  0,  0, 1 }, {  0,  0,  0, 1 },
   {  0,  0,  0, 1 }, {  0,  0,  0, 1 }, {  0,  0,  0, 1 }, {  0,  0,  0, 1 },
};

/* @sizes: the stage's buffer sizes by surface slot (emit_binding_table). */
static void
fill_params(uint32_t *dst, const uint32_t *param, uint32_t nr_params,
            const uint8_t *push, uint32_t view_index, const uint32_t *sizes)
{
   for (uint32_t i = 0; i < nr_params; i++) {
      const uint32_t p = param[i];
      if (G4VK_PARAM_IS_PUSH(p) &&
          G4VK_PARAM_PUSH_OFFSET(p) + 4 <= G4VK_MAX_PUSH_SIZE)
         memcpy(&dst[i], push + G4VK_PARAM_PUSH_OFFSET(p), 4);
      else if (p == G4VK_PARAM_VIEW_INDEX)
         dst[i] = view_index;
      else if (G4VK_PARAM_IS_BUFFER_SIZE(p) &&
               G4VK_PARAM_BUFFER_SIZE_SLOT(p) < G4VK_MAX_STAGE_SURFACES)
         dst[i] = sizes[G4VK_PARAM_BUFFER_SIZE_SLOT(p)];
      else
         dst[i] = 0;   /* ELK_PARAM_BUILTIN_ZERO: the only builtin used */
   }
}

static uint32_t
translate_logic_op(VkLogicOp op)
{
   switch (op) {
   case VK_LOGIC_OP_CLEAR:         return LOGICOP_CLEAR;
   case VK_LOGIC_OP_AND:           return LOGICOP_AND;
   case VK_LOGIC_OP_AND_REVERSE:   return LOGICOP_AND_REVERSE;
   case VK_LOGIC_OP_COPY:          return LOGICOP_COPY;
   case VK_LOGIC_OP_AND_INVERTED:  return LOGICOP_AND_INVERTED;
   case VK_LOGIC_OP_NO_OP:         return LOGICOP_NOOP;
   case VK_LOGIC_OP_XOR:           return LOGICOP_XOR;
   case VK_LOGIC_OP_OR:            return LOGICOP_OR;
   case VK_LOGIC_OP_NOR:           return LOGICOP_NOR;
   case VK_LOGIC_OP_EQUIVALENT:    return LOGICOP_EQUIV;
   case VK_LOGIC_OP_INVERT:        return LOGICOP_INVERT;
   case VK_LOGIC_OP_OR_REVERSE:    return LOGICOP_OR_REVERSE;
   case VK_LOGIC_OP_COPY_INVERTED: return LOGICOP_COPY_INVERTED;
   case VK_LOGIC_OP_OR_INVERTED:   return LOGICOP_OR_INVERTED;
   case VK_LOGIC_OP_NAND:          return LOGICOP_NAND;
   case VK_LOGIC_OP_SET:           return LOGICOP_SET;
   default:                        return LOGICOP_COPY;
   }
}

/* ------------------------------------------------------------------------
 * Emission
 * ------------------------------------------------------------------------ */

/* PIPELINE_SELECT and the state crocus_init_render_context() emits, once
 * per command buffer.
 */
static void
emit_render_context(struct g4vk_cmd_buffer *cmd)
{
   /* docs/research/07 A5: the pipeline must be flushed (MI_FLUSH) before
    * PIPELINE_SELECT.
    */
   g4vk_emit_mi_flush(cmd, true);
   g4vk_emit(cmd, GENX(PIPELINE_SELECT), sel) {
      sel.PipelineSelection = _3D;
   }
   /* Host writes, CPU jobs and earlier batches since the last segment. */
   g4vk_emit_texture_cache_invalidate(cmd);
   g4vk_emit(cmd, GENX(STATE_SIP), sip);
   /* G4X has 3DSTATE_AA_LINE_PARAMETERS (A13): legacy coverage. */
   g4vk_emit(cmd, GENX(3DSTATE_AA_LINE_PARAMETERS), aa);
   g4vk_emit(cmd, GENX(3DSTATE_POLY_STIPPLE_OFFSET), pso);
   g4vk_emit(cmd, GENX(3DSTATE_VF_STATISTICS), vfs) {
      vfs.StatisticsEnable = false;
   }
   cmd->state.render_ready = true;
   g4vk_stat_cmd(cmd, emit_render_context, 1);
}

void
genX(cmd_buffer_ensure_render_context)(struct g4vk_cmd_buffer *cmd)
{
   if (!cmd->state.render_ready)
      emit_render_context(cmd);
}

static void
emit_state_base_address(struct g4vk_cmd_buffer *cmd)
{
   /* General State Base Address 0: unit states, kernels, viewports,
    * samplers, scratch and CURBE are addressed by relocated absolute
    * addresses.  Surface State Base Address is the current state BO.
    */
   g4vk_emit(cmd, GENX(STATE_BASE_ADDRESS), sba) {
      sba.GeneralStateBaseAddressModifyEnable = true;
      sba.GeneralStateBaseAddress = g4vk_abs(0);
      sba.SurfaceStateBaseAddressModifyEnable = true;
      sba.SurfaceStateBaseAddress = g4vk_state_addr(cmd, 0);
      sba.IndirectObjectBaseAddressModifyEnable = true;
      sba.IndirectObjectBaseAddress = g4vk_abs(0);
      sba.GeneralStateAccessUpperBoundModifyEnable = true;
      sba.GeneralStateAccessUpperBound = g4vk_abs(0xfffff000);
      sba.IndirectObjectAccessUpperBoundModifyEnable = true;
   }
   cmd->state.sba_valid = true;
   g4vk_stat_cmd(cmd, emit_sba, 1);
}

/* docs/research/07 A1, PRM-G45 V1a s.3.4.1 note 5: URB_FENCE (3 dwords)
 * must not cross a 64-byte cacheline.  It does when it starts at more than
 * 52 bytes into a cacheline; pad with MI_NOOP to the next one.  (crocus
 * applies i965's dword-count test "& 15 > 12" to a byte count, which is
 * always a multiple of 4, so its padding never happens; not copied.)
 * Batch BOs are page aligned, so the offset in the BO decides.
 */
static void
emit_urb_fence(struct g4vk_cmd_buffer *cmd, const struct urb_layout *l)
{
   if (!g4vk_cmd_buffer_reserve(cmd, 16 + GENX(URB_FENCE_length)))
      return;

   const uint32_t in_line = cmd->current->used % 64;
   if (in_line > 64 - GENX(URB_FENCE_length) * 4) {
      const uint32_t pad = (64 - in_line) / 4;
      uint32_t *dw = g4vk_cmd_buffer_emit_dwords(cmd, pad);
      if (dw == NULL)
         return;
      memset(dw, 0, pad * 4);   /* MI_NOOP */
   }
   assert(cmd->current->used % 64 <= 64 - GENX(URB_FENCE_length) * 4);

   g4vk_emit(cmd, GENX(URB_FENCE), urb) {
      urb.VSUnitURBReallocationRequest = true;
      urb.GSUnitURBReallocationRequest = true;
      urb.CLIPUnitURBReallocationRequest = true;
      urb.SFUnitURBReallocationRequest = true;
      urb.VFEUnitURBReallocationRequest = true;
      urb.CSUnitURBReallocationRequest = true;
      urb.VSFence = l->gs_start;
      urb.GSFence = l->clip_start;
      urb.CLIPFence = l->sf_start;
      urb.SFFence = l->cs_start;
      urb.CSFence = l->size;
   }
}

/* 3DSTATE_DEPTH_BUFFER (through isl, which uses the 6-dword gfx5 layout
 * G4X shares, isl_priv.h) and 3DSTATE_DRAWING_RECTANGLE, once per render
 * pass.  Both are non-pipelined; the render cache is flushed first so a
 * depth buffer change never overlaps rendering to the previous one.
 */
/* Gen4 cube-compatible images have the 3D-like layout (isl GFX4_3D; G45
 * PRM Vol. 1a 6.17.4.1: "stored in the same way as 3D surfaces ... the
 * depth is ... not reduced for each MIP"), so Minimum Array Element of a 2D
 * render target or depth buffer does not address their faces.  A face is
 * rendered through a single-image surface at its tile plus intra-tile X/Y
 * offsets, as crocus does for Gen4 cube render targets (crocus_state.c
 * emit_surface_state, adjust_surf).  Returns false for other images.
 */
static bool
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

static void
emit_framebuffer(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   g4vk_emit_mi_flush(cmd, false);

   if (r->ds.image != NULL) {
      struct g4vk_image *image = r->ds.image;
      uint32_t *dw = g4vk_cmd_buffer_emit_dwords(cmd, isl_dev->ds.size / 4);
      if (dw == NULL)
         return;
      struct isl_view view = {
         .format = image->surf.format,
         .base_level = r->ds.level,
         .levels = 1,
         .base_array_layer = r->ds.layer + r->layer_offset,
         .array_len = 1,
         .swizzle = ISL_SWIZZLE_IDENTITY,
         .usage = ISL_SURF_USAGE_DEPTH_BIT,
      };
      struct isl_surf face;
      uint64_t offset_B = 0;
      uint32_t x_sa = 0, y_sa = 0;
      const bool is_face = face_image_surf(isl_dev, image, view.base_level,
                                           view.base_array_layer, &face,
                                           &offset_B, &x_sa, &y_sa);
      bool use_origin = false;
      cmd->state.rendering.ds_native_select =
         !is_face && (view.base_level != 0 || view.base_array_layer != 0);
      if (is_face) {
         /* 3DSTATE_DEPTH_BUFFER::Depth Coordinate Offset X/Y [DevCTG+]:
          * "The 3 LSBs of both offsets must be zero".  Otherwise the depth
          * buffer starts at the tile and the face is reached through the
          * Drawing Rectangle Origin, which moves gl_FragCoord too: only
          * the internal writes that set r->origin_* do that.
          */
         if (x_sa % 8 != 0 || y_sa % 8 != 0) {
            if (r->origin_x != x_sa || r->origin_y != y_sa ||
                r->color_count != 0) {
               refuse(cmd, "a depth/stencil cube face not 8-pixel aligned "
                           "in its tile");
               return;
            }
            use_origin = true;
         }
         /* Either way the depth coordinates reach (x_sa, y_sa) + the face
          * size, which have to be inside the depth buffer's Width/Height.
          */
         face.logical_level0_px.width += x_sa;
         face.logical_level0_px.height += y_sa;
         face.phys_level0_sa.width += x_sa;
         face.phys_level0_sa.height += y_sa;
         view.base_level = 0;
         view.base_array_layer = 0;
      }
      const uint64_t address =
         g4vk_cmd_buffer_reloc(cmd, (char *)dw + isl_dev->ds.depth_offset,
                               image->bo, image->offset + offset_B, true);
      const struct isl_depth_stencil_hiz_emit_info info = {
         .view = &view,
         .depth_surf = is_face ? &face : &image->surf,
         .depth_address = address,
         .mocs = 0,
      };
      isl_emit_depth_stencil_hiz_s(isl_dev, dw, &info);
      if (is_face && !use_origin) {
         /* Not an isl_emit_depth_stencil_hiz input: DWord 5 holds Depth
          * Coordinate Offset Y (31:16) and X (15:0).
          */
         dw[5] = (y_sa << 16) | x_sa;
      }
   } else {
      g4vk_emit(cmd, GENX(3DSTATE_DEPTH_BUFFER), db) {
         db.SurfaceType = SURFTYPE_NULL;
         db.SurfaceFormat = D32_FLOAT;
      }
   }

   g4vk_emit(cmd, GENX(3DSTATE_DRAWING_RECTANGLE), rect) {
      rect.ClippedDrawingRectangleXMin = r->origin_x;
      rect.ClippedDrawingRectangleYMin = r->origin_y;
      const uint32_t sc = g4vk_rendering_scale(r);
      rect.ClippedDrawingRectangleXMax = r->origin_x + MAX2(r->width, 1) * sc - 1;
      rect.ClippedDrawingRectangleYMax = r->origin_y + MAX2(r->height, 1) * sc - 1;
      rect.DrawingRectangleOriginX = r->origin_x;
      rect.DrawingRectangleOriginY = r->origin_y;
   }
   cmd->state.fb_emitted = true;
   g4vk_stat_cmd(cmd, emit_fb, 1);
}

/* ------------------------------------------------------------------------
 * Descriptors
 * ------------------------------------------------------------------------ */

/* The descriptor a bind-map entry refers to; NULL (and an error on @cmd)
 * if its set is not bound.
 */
static const struct g4vk_descriptor *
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

static uint16_t
swizzle_channel(VkComponentSwizzle s, uint32_t identity)
{
   switch (s) {
   case VK_COMPONENT_SWIZZLE_R:    return 0;
   case VK_COMPONENT_SWIZZLE_G:    return 1;
   case VK_COMPONENT_SWIZZLE_B:    return 2;
   case VK_COMPONENT_SWIZZLE_A:    return 3;
   case VK_COMPONENT_SWIZZLE_ZERO: return 4;
   case VK_COMPONENT_SWIZZLE_ONE:  return 5;
   default:                        return identity;
   }
}

/* Key swizzle of a sampled view (encoding: g4vk_shader.c
 * apply_view_swizzles).  Gen4 SURFACE_STATE has no channel select, so the
 * view's component mapping is applied in the shader.  docs/research/07
 * D3(c): `ld` returns alpha 0 for 8-bit formats without alpha, so alpha
 * reads of formats without an alpha channel are forced to one.
 */
static uint16_t
view_key_swizzle(const struct g4vk_image_view *view, enum isl_format format)
{
   uint16_t ch[4] = {
      swizzle_channel(view->vk.swizzle.r, 0),
      swizzle_channel(view->vk.swizzle.g, 1),
      swizzle_channel(view->vk.swizzle.b, 2),
      swizzle_channel(view->vk.swizzle.a, 3),
   };
   if (format == ISL_FORMAT_X24_TYPELESS_G8_UINT) {
      /* The stencil byte is the G channel of this format; Vulkan returns
       * it in R (with G = B = 0, A = 1).
       */
      static const uint16_t stencil[6] = { 1, 4, 4, 5, 4, 5 };
      for (uint32_t c = 0; c < 4; c++)
         ch[c] = stencil[ch[c]];
      return 0x8000 | ch[0] | ch[1] << 3 | ch[2] << 6 | ch[3] << 9;
   }
   const uint8_t *fswz = g4vk_format_swizzle(view->vk.view_format);
   if (fswz != NULL) {
      for (uint32_t c = 0; c < 4; c++) {
         if (ch[c] < 4)
            ch[c] = fswz[ch[c]];
      }
   }
   const struct isl_format_layout *fmtl = isl_format_get_layout(format);
   if (fmtl->channels.a.bits == 0 && !vk_format_is_depth_or_stencil(view->vk.view_format)) {
      for (uint32_t c = 0; c < 4; c++) {
         if (ch[c] == 3)
            ch[c] = 5;
      }
   }
   if (ch[0] == 0 && ch[1] == 1 && ch[2] == 2 && ch[3] == 3)
      return 0;
   return 0x8000 | ch[0] | ch[1] << 3 | ch[2] << 6 | ch[3] << 9;
}

/* A cube view of an image with the 2D-array layout (not a 6-layer
 * cube-compatible one): sampled as a 2D array with the face selected in
 * the shader (g4vk_nir_tex.c, G4VK_TX_CUBE_ARRAY).
 */
static bool
cube_view_as_array(const struct g4vk_image_view *view)
{
   const struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   return (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
           view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
          !(image->surf.usage & ISL_SURF_USAGE_CUBE_BIT);
}

/* Fills the swizzles of @key_tex for the textures @shader samples. */
static bool
texture_key(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
            const struct g4vk_shader *shader,
            struct elk_sampler_prog_key_data *key_tex,
            struct g4vk_tex_key *gk)
{
   const struct g4vk_bind_map *map = &shader->bind;
   /* Sampler state for the emulated texture operations (g4vk_nir_tex.c). */
   const bool emu = map->flags & G4VK_SHADER_TEX_EMU;
   if (ds->internal_tex_ss != 0) {
      if (ds->internal_swizzle != 0 && map->surface_count > 0) {
         for (uint32_t i = 0; i < map->surface_count; i++)
            key_tex->swizzles[map->surface_start + i] = ds->internal_swizzle;
      }
      return true;
   }
   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (e->kind != G4VK_BIND_TEXTURE &&
          e->kind != G4VK_BIND_INPUT_ATTACHMENT)
         continue;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, e, NULL);
      if (d == NULL)
         return false;
      const struct g4vk_image_view *view = d->image.image_view;
      const uint32_t index = map->surface_start + i;
      const enum isl_format format = view == NULL ? ISL_FORMAT_UNSUPPORTED :
         g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
      /* (An unsupported format is refused by fill_texture_surface.) */
      if (format != ISL_FORMAT_UNSUPPORTED && index < ELK_MAX_SAMPLERS) {
         key_tex->swizzles[index] = view_key_swizzle(view, format);
         if (emu && cube_view_as_array(view))
            gk->tex[index] |= G4VK_TX_CUBE_ARRAY;
         if (isl_format_has_int_channel(format)) {
            gk->tex[index] |=
               G4VK_IB_TEX_INT | isl_format_get_num_channels(format)
                                    << G4VK_IB_TEX_CHANNELS_SHIFT;
         } else if (emu) {
            gk->tex[index] |=
               isl_format_get_num_channels(format) << G4VK_IB_TEX_CHANNELS_SHIFT;
            if (vk_format_is_depth_or_stencil(view->vk.view_format))
               gk->tex[index] |= G4VK_TX_DEPTH;
            if (vk_format_is_depth_or_stencil(view->vk.view_format) &&
                view->vk.view_format != VK_FORMAT_D32_SFLOAT &&
                view->vk.view_format != VK_FORMAT_D32_SFLOAT_S8_UINT)
               gk->tex[index] |= G4VK_TX_DEPTH_UNORM;
         }
      }
   }
   /* Samplers with unnormalized coordinates (see g4vk_shader.c). */
   for (uint32_t i = 0; i < map->sampler_count && i < 32; i++) {
      if (map->samplers[i].set == G4VK_BIND_SET_INTERNAL)
         continue;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
      if (d == NULL)
         return false;
      const struct g4vk_sampler *s = d->image.sampler;
      if (s != NULL && s->unnormalized_coordinates)
         key_tex->gather_channel_quirk_mask |= 1u << i;
      if (emu && s != NULL && i < ELK_MAX_SAMPLERS) {
         uint32_t ts = G4VK_TS_VALID |
            (s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ?
             G4VK_TS_MIP_LINEAR : 0) |
            (s->mag_filter == VK_FILTER_LINEAR ? G4VK_TS_MAG_LINEAR : 0) |
            (s->compare_enable ? (uint32_t)s->compare_op :
                                 VK_COMPARE_OP_ALWAYS) << G4VK_TS_CMP_OP_SHIFT |
            (uint32_t)s->vk.address_mode_u << G4VK_TS_WRAP_SHIFT |
            (uint32_t)s->vk.address_mode_v << (G4VK_TS_WRAP_SHIFT + 3) |
            (uint32_t)s->vk.address_mode_w << (G4VK_TS_WRAP_SHIFT + 6);
         gk->samp[i] |= ts;
         if (i < G4VK_MAX_STAGE_SAMPLERS) {
            gk->lod[i][0] = s->mip_lod_bias;
            /* Finite (measured: a min() with an infinite maxLod returned
             * the infinity in the Gen4 shader).
             */
            gk->lod[i][1] = CLAMP(s->min_lod, -1000.0f, 1000.0f);
            gk->lod[i][2] = CLAMP(s->max_lod, -1000.0f, 1000.0f);
         }
      }
      /* Border colours of integer textures are substituted in the shader:
       * the sampler's border path is undefined for UINT/SINT surfaces (the
       * G45 PRM allows only ld on them; measured, 8/16-bit and one- or
       * two-channel 32-bit integer formats return zero or other dwords of
       * the border state).
       */
      uint32_t axes = 0;
      if (s != NULL) {
         axes = (s->vk.address_mode_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) |
                (s->vk.address_mode_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 1 |
                (s->vk.address_mode_w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 2;
      }
      if (axes != 0 && i < ELK_MAX_SAMPLERS) {
         uint32_t kind;
         switch (s->vk.border_color) {
         case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
         case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
            kind = 1;
            break;
         case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
         case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
            kind = 2;
            break;
         default:   /* transparent black (custom colours are not exposed) */
            kind = 0;
            break;
         }
         gk->samp[i] |=
            G4VK_IB_SAMPLER_VALID | axes | kind << G4VK_IB_SAMPLER_KIND_SHIFT;
      }
   }
   return true;
}

/* SURFACE_STATE for a sampled image view.  NULL view: a null surface.
 * @input_attachment: only the view's first level and its base layer plus
 * the multiview view being drawn.
 */
static bool
fill_texture_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                     const struct g4vk_image_view *view,
                     bool input_attachment)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   if (view == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }

   struct g4vk_image *image = container_of(view->vk.image, struct g4vk_image, vk);
   const enum isl_format format =
      g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
   if (format == ISL_FORMAT_UNSUPPORTED || image->bo == NULL) {
      refuse(cmd, "sampling this image view");
      return false;
   }

   /* An uncompressed (block-texel) view of a block-compressed image: one
    * texel per block of the stored blocks (the block store of BC6H/BC7),
    * as a single-image surface in the view format at the level's tile and
    * X/Y Offset (isl_surf_get_uncompressed_surf; dEQP-VK.api.
    * copy_and_blit.reinterpret.2d.copy_bc*_sample_*).  One level and layer
    * per view; SURFACE_STATE X/Y offsets need a tiled surface and 4/2-texel
    * alignment.
    */
   if (vk_format_is_block_compressed(image->vk.format) &&
       !vk_format_is_block_compressed(view->vk.view_format)) {
      struct g4vk_image phys;
      g4vk_image_physical_alias(image, &phys);
      const bool is_3d_view = image->vk.image_type == VK_IMAGE_TYPE_3D;
      struct isl_view bview = {
         .format = format,
         .base_level = view->vk.base_mip_level,
         .levels = 1,
         .base_array_layer = is_3d_view ? 0 : view->vk.base_array_layer,
         .array_len = 1,
         .swizzle = ISL_SWIZZLE_IDENTITY,
         .usage = ISL_SURF_USAGE_TEXTURE_BIT,
      };
      struct isl_surf usurf;
      struct isl_view uview;
      uint64_t uoff = 0;
      uint32_t ux = 0, uy = 0;
      if (view->vk.level_count != 1 || view->vk.layer_count != 1 ||
          is_3d_view || input_attachment ||
          isl_format_get_layout(format)->bpb !=
             isl_format_get_layout(phys.surf.format)->bpb ||
          !isl_surf_get_uncompressed_surf(isl_dev, &phys.surf, &bview, &usurf,
                                          &uview, &uoff, &ux, &uy) ||
          ((ux != 0 || uy != 0) &&
           (usurf.tiling == ISL_TILING_LINEAR || ux % 4 != 0 || uy % 2 != 0))) {
         refuse(cmd, "this uncompressed view of a block-compressed image in "
                     "a vertex or fragment shader");
         return false;
      }
      const uint64_t address =
         g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                               phys.bo, phys.offset + uoff, false);
      isl_surf_fill_state(isl_dev, ss, .surf = &usurf, .view = &uview,
                          .address = address, .x_offset_sa = ux,
                          .y_offset_sa = uy, .mocs = 0);
      return true;
   }

   isl_surf_usage_flags_t usage = ISL_SURF_USAGE_TEXTURE_BIT;
   if (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
       view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
      /* docs/research/07 D8: Gen4 cube maps are a 6-deep 3D-like layout
       * and MinimumArrayElement does not work for them.  Surface Min LOD
       * (a base mip level) selects the right level, but linear filtering
       * across the cube edges then uses a much smaller level's texel grid
       * (dEQP-VK.texture.mipmap.cubemap.base_level.linear_*).  Moving the
       * base level to SAMPLER_STATE (Base Mip Level, Min/Max LOD + base,
       * surface from level 0) is no substitute: measured, magnified pixels
       * then sample level 0.
       */
      if (cube_view_as_array(view)) {
         /* A 2D array: see cube_view_as_array. */
      } else if (view->vk.base_array_layer != 0 || view->vk.layer_count != 6) {
         refuse(cmd, "a cube view of part of a 6-layer cube-compatible image");
         return false;
      } else {
         usage |= ISL_SURF_USAGE_CUBE_BIT;
      }
   }

   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   struct isl_view iview = {
      .format = format,
      .base_level = view->vk.base_mip_level,
      .levels = view->vk.level_count,
      .base_array_layer = is_3d ? 0 : view->vk.base_array_layer,
      .array_len = is_3d ? image->vk.extent.depth : view->vk.layer_count,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = usage,
   };
   if (input_attachment) {
      const struct g4vk_rendering *r = &cmd->state.rendering;
      iview.levels = 1;
      iview.base_array_layer += r->view_mask ? r->layer_offset : 0;
      iview.array_len = 1;
   }
   /* A non-cube view of a cube-layout image (face_image_surf): one face at
    * one level is a single-image surface with X/Y Offset ([DevCTG+], tiled
    * surfaces only).
    */
   struct isl_surf face;
   uint64_t offset_B = 0;
   uint32_t x_sa = 0, y_sa = 0;
   bool is_face = false;
   if (!(usage & ISL_SURF_USAGE_CUBE_BIT)) {
      is_face = face_image_surf(isl_dev, image, iview.base_level,
                                iview.base_array_layer, &face, &offset_B,
                                &x_sa, &y_sa);
      if (is_face && (iview.levels != 1 || iview.array_len != 1 ||
                      ((x_sa != 0 || y_sa != 0) &&
                       face.tiling == ISL_TILING_LINEAR))) {
         refuse(cmd, "this non-cube view of a cube-compatible image");
         return false;
      }
      if (is_face) {
         iview.base_level = 0;
         iview.base_array_layer = 0;
      }
   }
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &iview,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return true;
}

/* SURFACE_STATE for a uniform texel buffer view (NULL: a null surface,
 * whose ld returns zero).
 */
static bool
fill_texel_buffer_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                          const struct g4vk_buffer_view *view)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   if (view == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }
   const struct g4vk_buffer *buffer =
      container_of(view->vk.buffer, struct g4vk_buffer, vk);
   const enum isl_format format = g4vk_get_surface_format(view->vk.format);
   if (buffer->bo == NULL || format == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "this texel buffer view");
      return false;
   }
   const uint32_t stride = isl_format_get_layout(format)->bpb / 8;
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            buffer->bo, buffer->offset + view->vk.offset,
                            false);
   isl_buffer_fill_state(isl_dev, ss,
                         .address = address,
                         .size_B = (uint64_t)view->vk.elements * stride,
                         .format = format,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = stride,
                         .mocs = 0);
   return true;
}

/* SURFACE_STATE for a UBO, or a storage buffer read as one: an
 * R32G32B32A32_FLOAT buffer with stride 1, as crocus emit_ubo_buffer() (elk
 * pull-constant loads address it in bytes; the sampler ld of the FS and the
 * data-port read of the VS return the bits unchanged, see g4vk_nir_lower.c).
 * *size: the bytes the shader may read (OpArrayLength).
 */
static bool
fill_ubo_surface(struct g4vk_cmd_buffer *cmd, void *ss,
                 const struct g4vk_descriptor *d,
                 const struct g4vk_descriptor_set_binding_layout *bl,
                 const struct g4vk_bind_entry *e,
                 const struct g4vk_descriptor_state *desc, uint32_t *size)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_buffer *buffer = d->buffer.buffer;

   *size = 0;
   if (buffer == NULL || buffer->bo == NULL) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }

   uint64_t offset = d->buffer.offset;
   if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
       bl->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
      const uint32_t dyn = bl->dynamic_index + e->element;
      if (dyn >= G4VK_MAX_DYNAMIC_BUFFERS) {
         refuse(cmd, "too many dynamic buffers in one set");
         return false;
      }
      offset += desc->dynamic_offsets[e->set][dyn];
   }
   uint64_t range = vk_buffer_range(&buffer->vk, d->buffer.offset,
                                    d->buffer.range);
   range = MIN2(range, buffer->vk.size > offset ? buffer->vk.size - offset : 0);
   if (range == 0) {
      isl_null_fill_state(isl_dev, ss, .size = isl_extent3d(1, 1, 1));
      return true;
   }
   *size = (uint32_t)MIN2(range, UINT32_MAX);

   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            buffer->bo, buffer->offset + offset, false);
   isl_buffer_fill_state(isl_dev, ss,
                         .address = address,
                         .size_B = range,
                         .format = ISL_FORMAT_R32G32B32A32_FLOAT,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = 1,
                         .mocs = 0);
   return true;
}

/* Builds the binding table of one stage: [RT 0 (FS only)] + the shader's
 * surfaces.  @rt_ss is the render-target surface state offset (FS).
 */
static bool
emit_binding_table(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                   const struct g4vk_shader *shader, const uint32_t *rt_ss,
                   uint32_t *bt_off, uint32_t *entries, uint32_t *sizes)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_bind_map *map = &shader->bind;
   const uint32_t count = map->surface_start + map->surface_count;

   *entries = count;
   *bt_off = 0;
   if (count == 0)
      return true;

   uint32_t *bt = g4vk_cmd_buffer_state_alloc(cmd, count * 4, 32, bt_off);
   if (bt == NULL)
      return false;
   /* FS: the render-target slots (surface_start of them). */
   for (uint32_t i = 0; rt_ss != NULL && i < map->surface_start; i++)
      bt[i] = rt_ss[i];

   for (uint32_t i = 0; i < map->surface_count; i++) {
      const struct g4vk_bind_entry *e = &map->surfaces[i];
      if (ds->internal_tex_ss != 0) {
         bt[map->surface_start + i] = i == 1 && ds->internal_tex_ss2 ?
                                      ds->internal_tex_ss2 :
                                      ds->internal_tex_ss;
         continue;
      }
      const struct g4vk_descriptor_set_binding_layout *bl;
      const struct g4vk_descriptor *d =
         lookup_descriptor(cmd, ds->desc, e, &bl);
      if (d == NULL)
         return false;

      uint32_t ss_off;
      void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                             isl_dev->ss.align, &ss_off);
      if (ss == NULL)
         return false;
      g4vk_stat_cmd(cmd, surface_states, 1);

      bool ok;
      if (e->kind == G4VK_BIND_TEXTURE ||
          e->kind == G4VK_BIND_INPUT_ATTACHMENT)
         ok = fill_texture_surface(cmd, ss, d->image.image_view,
                                   e->kind == G4VK_BIND_INPUT_ATTACHMENT);
      else if (e->kind == G4VK_BIND_TEXEL_BUFFER) {
         ok = fill_texel_buffer_surface(cmd, ss, d->buffer_view);
         sizes[i] = d->buffer_view != NULL ? d->buffer_view->vk.elements : 0;
      }
      else
         ok = fill_ubo_surface(cmd, ss, d, bl, e, ds->desc, &sizes[i]);
      if (!ok)
         return false;
      bt[map->surface_start + i] = ss_off;
   }
   return true;
}

/* SAMPLER_STATE array of one stage, each with its border colour
 * (crocus_upload_sampler_state, GFX_VER < 6 branch).
 */
static bool
emit_samplers(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              const struct g4vk_shader *shader, uint32_t *off)
{
   const struct g4vk_bind_map *map = &shader->bind;
   *off = 0;
   if (map->sampler_count == 0)
      return true;

   /* Cube views sampled as 2D arrays (cube_view_as_array) need CLAMP, not
    * the CUBE address mode; a shader with one uses CLAMP for all its cube
    * samplers (the sampler and texture of a lookup are not paired here).
    */
   bool cube_as_array = false;
   if ((map->flags & G4VK_SHADER_TEX_EMU) && ds->internal_tex_ss == 0) {
      for (uint32_t i = 0; i < map->surface_count; i++) {
         if (map->surfaces[i].kind != G4VK_BIND_TEXTURE)
            continue;
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->surfaces[i], NULL);
         if (d != NULL && d->image.image_view != NULL &&
             cube_view_as_array(d->image.image_view))
            cube_as_array = true;
      }
   }

   struct {
      uint32_t bc_off;
      const struct g4vk_sampler *s;
   } samplers[G4VK_MAX_STAGE_SAMPLERS];

   /* Internal copies only fetch texels (txf); any valid sampler does. */
   static const struct g4vk_sampler internal_sampler = {
      .vk = {
         .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      },
      .mag_filter = VK_FILTER_NEAREST,
      .min_filter = VK_FILTER_NEAREST,
   };

   /* Blits with VK_FILTER_LINEAR. */
   static const struct g4vk_sampler internal_linear_sampler = {
      .vk = {
         .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      },
      .mag_filter = VK_FILTER_LINEAR,
      .min_filter = VK_FILTER_LINEAR,
   };

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_sampler *sampler = ds->internal_linear ?
         &internal_linear_sampler : &internal_sampler;
      if (ds->internal_tex_ss == 0 &&
          map->samplers[i].set != G4VK_BIND_SET_INTERNAL) {
         const struct g4vk_descriptor *d =
            lookup_descriptor(cmd, ds->desc, &map->samplers[i], NULL);
         if (d == NULL)
            return false;
         sampler = d->image.sampler;
      }
      samplers[i].s = sampler;
      /* Unnormalized coordinates are divided by the size in the shader
       * (texture_key, g4vk_shader.c apply_unnormalized).
       */

      /* G45 border colour: four floats; integer surfaces return the bits
       * as they are (measured: INT_OPAQUE_WHITE as 1.0f read back
       * 0x3f800000), so integer border colours are stored as raw bits.
       */
      float border[4] = { 0, 0, 0, 0 };
      if (sampler != NULL) {
         const VkClearColorValue *bc = &sampler->vk.border_color_value;
         const bool is_int =
            sampler->vk.border_color == VK_BORDER_COLOR_INT_TRANSPARENT_BLACK ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_OPAQUE_BLACK ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_OPAQUE_WHITE ||
            sampler->vk.border_color == VK_BORDER_COLOR_INT_CUSTOM_EXT;
         for (uint32_t c = 0; c < 4; c++)
            border[c] = is_int ? uif(bc->uint32[c]) : bc->float32[c];
      }
      g4vk_state(cmd, GENX(SAMPLER_BORDER_COLOR_STATE), 32,
                 &samplers[i].bc_off, bcs) {
         bcs.BorderColorRed = border[0];
         bcs.BorderColorGreen = border[1];
         bcs.BorderColorBlue = border[2];
         bcs.BorderColorAlpha = border[3];
      }
   }

   uint32_t *dw = g4vk_cmd_buffer_state_alloc(
      cmd, map->sampler_count * GENX(SAMPLER_STATE_length) * 4, 32, off);
   if (dw == NULL)
      return false;
   g4vk_stat_cmd(cmd, sampler_states, map->sampler_count);

   for (uint32_t i = 0; i < map->sampler_count; i++) {
      const struct g4vk_sampler *s = samplers[i].s;
      g4vk_pack(cmd, GENX(SAMPLER_STATE),
                dw + i * GENX(SAMPLER_STATE_length), samp) {
         samp.BorderColorPointer = g4vk_state_addr(cmd, samplers[i].bc_off);
         if (s == NULL) {
            samp.SamplerDisable = true;
            continue;
         }
         const bool min_linear = s->min_filter == VK_FILTER_LINEAR;
         const bool mag_linear = s->mag_filter == VK_FILTER_LINEAR;
         samp.MinModeFilter = min_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
         samp.MagModeFilter = mag_linear ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
         samp.MaximumAnisotropy = RATIO21;
         if (s->anisotropy_enable && s->max_anisotropy >= 2.0f) {
            /* crocus_upload_sampler_state(). */
            if (min_linear)
               samp.MinModeFilter = MAPFILTER_ANISOTROPIC;
            if (mag_linear)
               samp.MagModeFilter = MAPFILTER_ANISOTROPIC;
            samp.MaximumAnisotropy =
               MIN2(((uint32_t)s->max_anisotropy - 2) / 2, RATIO161);
         }
         samp.MipModeFilter =
            s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? MIPFILTER_LINEAR
                                                            : MIPFILTER_NEAREST;
         samp.TCXAddressControlMode = translate_wrap(s->vk.address_mode_u);
         samp.TCYAddressControlMode = translate_wrap(s->vk.address_mode_v);
         samp.TCZAddressControlMode = translate_wrap(s->vk.address_mode_w);
         const uint32_t used = map->samplers[i].flags;
         if (used & G4VK_SAMPLER_USED_CUBE) {
            /* Vulkan cube sampling is seamless and ignores the address
             * modes; before Haswell only CUBE and CLAMP are valid for cube
             * maps, the same on all three coordinates (crocus
             * SAMP_CUBE_CUBE / SAMP_CUBE_CLAMP).  Measured on G45: REPEAT
             * on a cube hangs, and so does CUBE with a shadow compare
             * (artifacts/m5a/hangs/shadow-cube-d24s8), so compare samplers
             * use CLAMP: no filtering across faces for those.
             */
            const uint32_t mode = s->compare_enable || cube_as_array ?
                                  TCM_CLAMP : TCM_CUBE;
            samp.TCXAddressControlMode = mode;
            samp.TCYAddressControlMode = mode;
            samp.TCZAddressControlMode = mode;
         } else if (s->vk.address_mode_w ==
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER &&
                    s->vk.address_mode_u !=
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER &&
                    s->vk.address_mode_v !=
                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
            /* Measured on G45: a 3D lookup with only R clamping to the
             * border returns wrong texels for 14 of 30 formats
             * (dEQP-VK.pipeline.monolithic.sampler.view_type.3d.*
             * clamp_to_border with U/V not border).  R clamps to the edge
             * and the shader blends the border in (g4vk_nir_tex.c); 2D
             * lookups ignore R.
             */
            samp.TCZAddressControlMode = TCM_CLAMP;
         } else if (used & G4VK_SAMPLER_USED_1D) {
            /* crocus SAMP_T_WRAP: T of a 1D texture wraps, so that no
             * border texels float in.
             */
            samp.TCYAddressControlMode = TCM_WRAP;
         }
         if (min_linear) {
            samp.UAddressMinFilterRoundingEnable = true;
            samp.VAddressMinFilterRoundingEnable = true;
            samp.RAddressMinFilterRoundingEnable = true;
         }
         if (mag_linear) {
            samp.UAddressMagFilterRoundingEnable = true;
            samp.VAddressMagFilterRoundingEnable = true;
            samp.RAddressMagFilterRoundingEnable = true;
         }
         if (s->compare_enable)
            samp.ShadowFunction = translate_shadow_func(s->compare_op);
         samp.LODPreClampEnable = true;
         samp.MinLOD = CLAMP(s->min_lod, 0.0f, 13.0f);
         samp.MaxLOD = CLAMP(s->max_lod, 0.0f, 13.0f);
         samp.TextureLODBias = CLAMP(s->mip_lod_bias, -16.0f, 15.0f);
      }
   }
   return true;
}

/* ------------------------------------------------------------------------
 * Programs
 * ------------------------------------------------------------------------ */

struct draw_programs {
   struct g4vk_variant *vs, *fs, *clip, *sf;
   const struct elk_vs_prog_data *vs_pd;
   const struct elk_fs_prog_data *fs_pd;
   const struct elk_clip_prog_data *clip_pd;
   const struct elk_sf_prog_data *sf_pd;
   uint32_t color_outputs;   /* render targets the FS variant writes */
   bool depth_test, depth_write, stencil_test, stencil_write;
};

static bool
get_programs(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             struct draw_programs *p)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* VS key: only the texture swizzles depend on state (no user clip
    * planes, no point-size clamp, no attribute workaround formats).
    */
   struct g4vk_vs_key vs_key;
   memset(&vs_key, 0, sizeof(vs_key));
   if (!texture_key(cmd, ds, ds->vs, &vs_key.elk.base.tex, &vs_key.tex))
      return false;
   /* Polygon mode LINE/POINT: the CLIP kernel draws the polygon edges or
    * vertices and needs an edge flag in the VUE (elk_clip_unfilled.c
    * asserts VARYING_SLOT_EDGE); the VS variant writes 1.0, every edge
    * drawn (crocus_lower_default_edgeflags, g4vk_shader.c).
    */
   const bool unfilled = ds->reduced == MESA_PRIM_TRIANGLES &&
                         ds->polygon_mode != VK_POLYGON_MODE_FILL;
   vs_key.elk.copy_edgeflag = unfilled;
   p->vs = g4vk_shader_get_vs(device, ds->vs, &vs_key);
   if (p->vs == NULL) {
      refuse(cmd, "the vertex shader does not compile");
      return false;
   }
   p->vs_pd = p->vs->prog_data;
   const struct intel_vue_map *vue_map = &p->vs_pd->base.vue_map;

   /* Depth/stencil as the hardware will do it (no test without the
    * aspect).
    */
   p->depth_test = ds->depth_test && r->has_depth;
   p->depth_write = p->depth_test && ds->depth_write;
   p->stencil_test = ds->stencil_test && r->has_stencil;
   p->stencil_write = p->stencil_test &&
                      (ds->front.write_mask || ds->back.write_mask);

   /* WM key with the state-dependent fields of crocus_populate_fs_key()
    * for Gen4.
    */
   const nir_shader *fs_nir = ds->fs->nir;
   struct g4vk_fs_key g4_key;
   memset(&g4_key, 0, sizeof(g4_key));
   struct elk_fs_prog_key fs_key;
   memset(&fs_key, 0, sizeof(fs_key));
   if (!texture_key(cmd, ds, ds->fs, &fs_key.base.tex, &g4_key.tex))
      return false;
   fs_key.input_slots_valid = vue_map->slots_valid;
   /* Render targets the FS writes and the rendering has. */
   for (uint32_t i = 0; i < MIN2(ds->rt_count, ds->fs->bind.surface_start);
        i++) {
      if (ds->rt_src[i] >= 0 && r->color[ds->rt_src[i]].image != NULL &&
          (fs_nir->info.outputs_written &
           BITFIELD64_BIT(FRAG_RESULT_DATA0 + i)))
         fs_key.color_outputs_valid |= 1u << i;
   }
   fs_key.nr_color_regions = util_last_bit(fs_key.color_outputs_valid);
   p->color_outputs = fs_key.color_outputs_valid;
   if (fs_nir->info.fs.uses_discard)
      fs_key.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   /* docs/research/07 B3: the windower workaround while depth statistics
    * are on.
    */
   fs_key.stats_wm = ds->statistics;
   if (fs_nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH))
      fs_key.iz_lookup |= ELK_WM_IZ_PS_COMPUTES_DEPTH_BIT;
   if (p->depth_test) {
      fs_key.iz_lookup |= ELK_WM_IZ_DEPTH_TEST_ENABLE_BIT;
      if (p->depth_write)
         fs_key.iz_lookup |= ELK_WM_IZ_DEPTH_WRITE_ENABLE_BIT;
   }
   if (p->stencil_test) {
      fs_key.iz_lookup |= ELK_WM_IZ_STENCIL_TEST_ENABLE_BIT;
      if (p->stencil_write)
         fs_key.iz_lookup |= ELK_WM_IZ_STENCIL_WRITE_ENABLE_BIT;
   }

   /* Multisampling, sample masks and alpha-to-coverage (g4vk_nir_msaa.c);
    * the last two discard, as gl_SampleMask does.
    */
   g4_key.samples = ds->samples == 4 ? 4 : 1;
   g4_key.sample_mask = ds->samples ? ds->sample_mask & 0xf : 0xf;
   g4_key.alpha_to_coverage = ds->alpha_to_coverage;
   g4_key.per_sample = (ds->fs->bind.flags & G4VK_SHADER_SAMPLE_SHADING) ||
                       fs_nir->info.fs.uses_sample_shading;
   const uint32_t all = (1u << g4_key.samples) - 1;
   if (g4_key.alpha_to_coverage || (g4_key.sample_mask & all) != all ||
       (fs_nir->info.outputs_written &
        BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)))
      fs_key.iz_lookup |= ELK_WM_IZ_PS_KILL_ALPHATEST_BIT;
   g4_key.elk = fs_key;
   p->fs = g4vk_shader_get_fs(device, ds->fs, &g4_key, vue_map);
   if (p->fs == NULL) {
      refuse(cmd, "the fragment shader does not compile");
      return false;
   }
   p->fs_pd = p->fs->prog_data;

   /* CLIP kernel key (crocus_update_compiled_clip, Gen4 branch), with one
    * user plane so that the plane equations come from CURBE (see the
    * header comment: Vulkan's z >= 0 near plane).
    */
   struct elk_clip_prog_key clip_key;
   memset(&clip_key, 0, sizeof(clip_key));
   clip_key.contains_flat_varying = p->fs_pd->contains_flat_varying;
   clip_key.contains_noperspective_varying =
      p->fs_pd->contains_noperspective_varying;
   memcpy(clip_key.interp_mode, p->fs_pd->interp_mode,
          sizeof(clip_key.interp_mode));
   clip_key.primitive = ds->reduced;
   clip_key.attrs = vue_map->slots_valid;
   clip_key.pv_first = true;
   /* At least one user plane (see the header: the near plane), one per
    * gl_ClipDistance element otherwise.
    */
   clip_key.nr_userclip =
      MAX2(util_last_bit(p->vs_pd->base.clip_distance_mask), 1);
   clip_key.clip_mode = ELK_CLIP_MODE_NORMAL;
   if (ds->reduced == MESA_PRIM_TRIANGLES &&
       (ds->cull_mode & VK_CULL_MODE_FRONT_AND_BACK) ==
       VK_CULL_MODE_FRONT_AND_BACK) {
      clip_key.clip_mode = ELK_CLIP_MODE_REJECT_ALL;
   } else if (unfilled) {
      /* crocus_update_compiled_clip: every triangle goes through the
       * kernel, which culls by winding and emits lines or points.  elk's
       * "ccw" is a non-negative NDC cross product (dir.z >= 0,
       * elk_clip_unfilled.c compute_tri_direction), which is Vulkan's
       * clockwise when the viewport keeps the NDC y direction (positive
       * height) and counter-clockwise when a negative height flips it.
       */
      const enum elk_clip_fill_mode fill =
         ds->polygon_mode == VK_POLYGON_MODE_LINE ? ELK_CLIP_FILL_MODE_LINE :
                                                    ELK_CLIP_FILL_MODE_POINT;
      const enum elk_clip_fill_mode front =
         (ds->cull_mode & VK_CULL_MODE_FRONT_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                    fill;
      const enum elk_clip_fill_mode back =
         (ds->cull_mode & VK_CULL_MODE_BACK_BIT) ? ELK_CLIP_FILL_MODE_CULL :
                                                   fill;
      const bool front_is_elk_ccw =
         ds->front_ccw == (ds->viewport.height < 0.0f);
      clip_key.do_unfilled = true;
      clip_key.clip_mode = ELK_CLIP_MODE_CLIP_NON_REJECTED;
      clip_key.fill_ccw = front_is_elk_ccw ? front : back;
      clip_key.fill_cw = front_is_elk_ccw ? back : front;
      /* Depth bias of the edges/vertices: the WM global depth offset does
       * not reach the lines and points the kernel emits (measured, m5ahand
       * "line mode"), so the kernel adds it to NDC z (elk_clip_unfilled.c
       * compute_offset/apply_one_offset):
       *    off = max(|dz/dx|, |dz/dy|) (NDC) * factor + units, clamped.
       * Window z = z_ndc (maxDepth - minDepth) + minDepth and window x/y =
       * NDC * size / 2, so units = constant * r / (maxDepth - minDepth) and
       * factor = slope * 2 / size; with a non-square viewport the smaller
       * side is used (the kernel takes the maximum of both slopes before
       * scaling), which overestimates m along the longer side.  r is
       * 2^-16 for D16 and 2^-24 otherwise: exact for D24, and for
       * D32_SFLOAT the value for depths in [0.5, 1) (smaller depths would
       * need a smaller r; the kernel cannot take the exponent of each
       * primitive's depth).
       */
      const float range = ds->viewport.maxDepth - ds->viewport.minDepth;
      if (ds->depth_bias && r->has_depth && range != 0.0f) {
         const VkFormat zf = r->ds.format;
         const float mrd = zf == VK_FORMAT_D16_UNORM ? 1.0f / 65536.0f :
                                                       1.0f / 16777216.0f;
         const float size = MIN2(fabsf(ds->viewport.width),
                                 fabsf(ds->viewport.height));
         clip_key.offset_ccw = clip_key.fill_ccw != ELK_CLIP_FILL_MODE_CULL;
         clip_key.offset_cw = clip_key.fill_cw != ELK_CLIP_FILL_MODE_CULL;
         clip_key.offset_units = ds->bias_constant * mrd / range;
         clip_key.offset_factor = size > 0.0f ?
                                  ds->bias_slope * 2.0f / size : 0.0f;
         clip_key.offset_clamp = ds->bias_clamp / range;
      }
   }

   p->clip = g4vk_get_clip_kernel(device, &clip_key, vue_map);
   if (p->clip == NULL) {
      refuse(cmd, "the CLIP kernel does not compile");
      return false;
   }
   p->clip_pd = p->clip->prog_data;

   /* SF kernel key (crocus_update_compiled_sf): unfilled triangles when
    * the VUE has the edge flag (polygon mode LINE/POINT), no two-sided
    * colour.  Points are sprites with an upper-left origin and no texture
    * coordinate replacement; the kernel computes gl_PointCoord (PNTC) when
    * the FS reads it (since M6: without it the FS read an URB slot nobody
    * set up, dEQP-VK.glsl.builtin_var.simple.pointcoord).
    */
   struct elk_sf_prog_key sf_key;
   memset(&sf_key, 0, sizeof(sf_key));
   sf_key.attrs = vue_map->slots_valid;
   switch (ds->reduced) {
   case MESA_PRIM_POINTS: sf_key.primitive = ELK_SF_PRIM_POINTS; break;
   case MESA_PRIM_LINES:  sf_key.primitive = ELK_SF_PRIM_LINES; break;
   default:
      sf_key.primitive = unfilled ? ELK_SF_PRIM_UNFILLED_TRIS :
                                    ELK_SF_PRIM_TRIANGLES;
      break;
   }
   if (sf_key.primitive == ELK_SF_PRIM_POINTS) {
      sf_key.do_point_sprite = true;
      sf_key.do_point_coord = p->fs_pd->urb_setup[VARYING_SLOT_PNTC] != -1;
   }
   sf_key.contains_flat_varying = p->fs_pd->contains_flat_varying;
   memcpy(sf_key.interp_mode, p->fs_pd->interp_mode,
          sizeof(sf_key.interp_mode));

   p->sf = g4vk_get_sf_kernel(device, &sf_key, vue_map);
   if (p->sf == NULL) {
      refuse(cmd, "the SF kernel does not compile");
      return false;
   }
   p->sf_pd = p->sf->prog_data;
   return true;
}

static uint32_t
scratch_encoding(const struct g4vk_variant *v)
{
   return v->scratch_bo != NULL ? util_logbase2(v->scratch_per_thread) - 10 : 0;
}

/* SURFACE_STATE Color Buffer Component Write Disables: A = 8, R = 4,
 * G = 2, B = 1 (gen45.xml WRITEDISABLE_*, crocus_state.c), not the
 * VkColorComponentFlags order.
 */
static uint32_t
write_disables(VkColorComponentFlags mask)
{
   return (mask & VK_COLOR_COMPONENT_R_BIT ? 0 : 0x4) |
          (mask & VK_COLOR_COMPONENT_G_BIT ? 0 : 0x2) |
          (mask & VK_COLOR_COMPONENT_B_BIT ? 0 : 0x1) |
          (mask & VK_COLOR_COMPONENT_A_BIT ? 0 : 0x8);
}

/* Render-target SURFACE_STATEs of FS binding-table slots 0 .. @count-1
 * (null surfaces where nothing is rendered to).
 */
static bool
emit_rt_surfaces(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                 uint32_t count, bool dual_src, uint32_t *ss_off)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   uint32_t null_ss = 0;
   for (uint32_t i = 0; i < count; i++) {
      const struct g4vk_attachment *rt =
         i < ds->rt_count && ds->rt_src[i] >= 0 &&
         r->color[ds->rt_src[i]].image != NULL ? &r->color[ds->rt_src[i]]
                                               : NULL;
      if (rt == NULL && null_ss != 0) {
         ss_off[i] = null_ss;
         continue;
      }

      void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                             isl_dev->ss.align, &ss_off[i]);
      if (ss == NULL)
         return false;
      g4vk_stat_cmd(cmd, surface_states, 1);

      if (rt == NULL) {
         /* With a depth buffer: its level-0 size, LOD and Minimum Array
          * Element, as crocus emit_null_fb_surface().  A null render
          * target at array element 0 with depth at a later layer hangs
          * G45 in a depth-only draw (measured; artifacts/m5a/hangs).
          */
         const struct g4vk_image *dsi = r->ds.image;
         struct isl_surf face;
         uint64_t face_off;
         uint32_t fx, fy;
         if (dsi != NULL &&
             face_image_surf(isl_dev, dsi, r->ds.level,
                             r->ds.layer + r->layer_offset, &face,
                             &face_off, &fx, &fy)) {
            /* Depth on a cube face: a single-image 2D depth buffer (grown
             * by the drawing rectangle origin, if any).
             */
            isl_null_fill_state(isl_dev, ss,
                                .size = isl_extent3d(
                                   face.logical_level0_px.width + r->origin_x,
                                   face.logical_level0_px.height + r->origin_y,
                                   1));
         } else {
            isl_null_fill_state(isl_dev, ss,
                                .size = dsi ?
                                   isl_extent3d(
                                      dsi->surf.logical_level0_px.width,
                                      dsi->surf.logical_level0_px.height, 1) :
                                   isl_extent3d(MAX2(r->width, 1) *
                                                g4vk_rendering_scale(r),
                                                MAX2(r->height, 1) *
                                                g4vk_rendering_scale(r), 1),
                                .levels = dsi ? r->ds.level : 0,
                                .minimum_array_element = dsi ?
                                   r->ds.layer + r->layer_offset : 0);
         }
         null_ss = ss_off[i];
         continue;
      }

      struct g4vk_image *image = rt->image;
      const enum isl_format format = g4vk_get_surface_format(rt->format);
      struct isl_view view = {
         .format = format,
         .base_level = rt->level,
         .levels = 1,
         .base_array_layer = rt->layer + r->layer_offset,
         .array_len = 1,
         .swizzle = ISL_SWIZZLE_IDENTITY,
         .usage = ISL_SURF_USAGE_RENDER_TARGET_BIT,
      };
      struct isl_surf face;
      uint64_t offset_B = 0;
      uint32_t x_sa = 0, y_sa = 0;
      const bool is_face = face_image_surf(isl_dev, image, view.base_level,
                                           view.base_array_layer, &face,
                                           &offset_B, &x_sa, &y_sa);
      if (is_face) {
         /* SURFACE_STATE X/Y Offset: tiled surfaces only (isl). */
         if ((x_sa != 0 || y_sa != 0) && face.tiling == ISL_TILING_LINEAR) {
            refuse(cmd, "rendering to a face of a linear cube image");
            return false;
         }
         view.base_level = 0;
         view.base_array_layer = 0;
      }
      const uint64_t address =
         g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                               image->bo, image->offset + offset_B, true);
      /* The colour write mask and blend enable live in SURFACE_STATE on
       * Gen4.  Integer formats are never blended (Vulkan ignores blending
       * for them); a logic op replaces blending.
       */
      /* A dual-source FS always blends RT 0 (see dummy_blend). */
      const bool blend = (ds->blend_enable[i] || (dual_src && i == 0)) &&
                         !ds->logic_op_enable &&
                         !isl_format_has_int_channel(format);
      /* Logic ops hang or misrender on anything but UNORM (G45 PRM Vol. 2
       * 9.1.11); the feature is not claimed, internal use only.
       */
      if (ds->logic_op_enable &&
          (isl_format_get_layout(format)->channels.r.type != ISL_UNORM ||
           isl_format_is_srgb(format))) {
         refuse(cmd, "logic ops on non-UNORM render targets");
         return false;
      }
      isl_surf_fill_state(isl_dev, ss,
                          .surf = is_face ? &face : &image->surf,
                          .view = &view,
                          .address = address,
                          .mocs = 0,
                          .x_offset_sa = x_sa,
                          .y_offset_sa = y_sa,
                          .write_disables = write_disables(ds->write_mask[i]),
                          .blend_enable = blend);
   }
   return true;
}

/* ------------------------------------------------------------------------
 * The draw
 * ------------------------------------------------------------------------ */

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

static void
emit_draw_body(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
               const struct g4vk_draw *draw, const struct draw_indirect *ind)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct intel_device_info *devinfo = &device->physical->info;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* A 4-sample rendering runs at twice the size: everything in pixels
    * is scaled (the depth-bias slope too: a physical pixel is half a
    * logical one).
    */
   const uint32_t sc = g4vk_rendering_scale(r);
   struct draw_state scaled;
   if (sc != 1) {
      scaled = *ds;
      scaled.viewport.x *= sc;
      scaled.viewport.y *= sc;
      scaled.viewport.width *= sc;
      scaled.viewport.height *= sc;
      scaled.scissor.offset.x *= sc;
      scaled.scissor.offset.y *= sc;
      scaled.scissor.extent.width *= sc;
      scaled.scissor.extent.height *= sc;
      scaled.line_width *= sc;
      scaled.bias_slope *= sc;
      ds = &scaled;
   }

   struct draw_programs p;
   g4vk_stat_cmd(cmd, get_programs, 1);
   if (!get_programs(cmd, ds, &p))
      return;

   const struct elk_vs_prog_data *vs_pd = p.vs_pd;
   const bool needs_sgvs = vs_pd->uses_vertexid || vs_pd->uses_instanceid ||
                           vs_pd->uses_firstvertex || vs_pd->uses_baseinstance;
   const bool needs_draw_params = vs_pd->uses_firstvertex ||
                                  vs_pd->uses_baseinstance;
   const bool needs_derived = vs_pd->uses_drawid ||
                              vs_pd->uses_is_indexed_draw;

   struct urb_layout urb;
   struct curbe_layout curbe;
   compute_curbe_layout(p.vs_pd, p.fs_pd, p.clip_pd, &curbe);
   if (curbe.total > 32 ||
       !compute_urb_layout(devinfo, p.vs_pd->base.urb_entry_size,
                           p.sf_pd->urb_entry_size, curbe.total, &urb)) {
      mesa_loge("g4vk: URB: VS entry %u, SF entry %u, CURBE %u units",
                p.vs_pd->base.urb_entry_size, p.sf_pd->urb_entry_size,
                curbe.total);
      refuse(cmd, "the VUE or the constants do not fit in the URB");
      return;
   }

   /* All indirect state of this draw goes into one state BO, including
    * the per-draw parameters of a multi-draw: 16 bytes at 16-byte
    * alignment per command, only when the VS reads draw parameters (else
    * none are allocated; see the indirect loop below).
    */
   const uint32_t ind_params_bytes =
      ind != NULL && (needs_draw_params || needs_derived) ?
      16 * ind->count + 16 : 0;
   /* This draw's own bound (DRAW_STATE_BOUND), never less than the
    * constant internal draws' callers count on.
    */
   const uint32_t state_bytes =
      DRAW_STATE_BOUND(ds->vs->bind.surface_start +
                       ds->vs->bind.surface_count +
                       ds->fs->bind.surface_start +
                       ds->fs->bind.surface_count,
                       ds->vs->bind.sampler_count +
                       ds->fs->bind.sampler_count,
                       curbe.total);
   if (!g4vk_cmd_buffer_state_reserve(cmd, MAX2(state_bytes,
                                                (uint32_t)DRAW_STATE_BYTES) +
                                      ind_params_bytes))
      return;

   if (!cmd->state.render_ready)
      emit_render_context(cmd);
   if (!cmd->state.sba_valid)
      emit_state_base_address(cmd);
   if (!cmd->state.fb_emitted)
      emit_framebuffer(cmd);

   const float fb_w = r->width * sc, fb_h = r->height * sc;
   const VkViewport *vp = &ds->viewport;
   const float m00 = vp->width / 2.0f, m30 = vp->x + vp->width / 2.0f;
   const float m11 = vp->height / 2.0f, m31 = vp->y + vp->height / 2.0f;

   /* Viewports (crocus SF_CL_VIEWPORT / CC_VIEWPORT, Gen4 split form). */
   uint32_t sf_vp, clip_vp, cc_vp;
   g4vk_state(cmd, GENX(SF_VIEWPORT), 32, &sf_vp, v) {
      v.ViewportMatrixElementm00 = m00;
      v.ViewportMatrixElementm11 = m11;
      v.ViewportMatrixElementm22 = vp->maxDepth - vp->minDepth;
      v.ViewportMatrixElementm30 = m30;
      v.ViewportMatrixElementm31 = m31;
      v.ViewportMatrixElementm32 = vp->minDepth;

      /* Scissor clipped to the framebuffer; an empty one is min > max
       * (crocus_set_scissor_states).
       */
      const int64_t x0 = MAX2(ds->scissor.offset.x, 0);
      const int64_t y0 = MAX2(ds->scissor.offset.y, 0);
      const int64_t x1 = MIN2((int64_t)ds->scissor.offset.x +
                              ds->scissor.extent.width,
                              (int64_t)r->width * sc);
      const int64_t y1 = MIN2((int64_t)ds->scissor.offset.y +
                              ds->scissor.extent.height,
                              (int64_t)r->height * sc);
      if (x1 <= x0 || y1 <= y0) {
         v.ScissorRectangle.ScissorRectangleXMin = 1;
         v.ScissorRectangle.ScissorRectangleXMax = 0;
         v.ScissorRectangle.ScissorRectangleYMin = 1;
         v.ScissorRectangle.ScissorRectangleYMax = 0;
      } else {
         v.ScissorRectangle.ScissorRectangleXMin = x0;
         v.ScissorRectangle.ScissorRectangleXMax = x1 - 1;
         v.ScissorRectangle.ScissorRectangleYMin = y0;
         v.ScissorRectangle.ScissorRectangleYMax = y1 - 1;
      }
   }

   float gb_xmin, gb_xmax, gb_ymin, gb_ymax;
   intel_calculate_guardband_size(0, fb_w, 0, fb_h, m00, m11, m30, m31,
                                  &gb_xmin, &gb_xmax, &gb_ymin, &gb_ymax);
   g4vk_state(cmd, GENX(CLIP_VIEWPORT), 32, &clip_vp, v) {
      v.XMinClipGuardband = gb_xmin;
      v.XMaxClipGuardband = gb_xmax;
      v.YMinClipGuardband = gb_ymin;
      v.YMaxClipGuardband = gb_ymax;
   }

   g4vk_state(cmd, GENX(CC_VIEWPORT), 32, &cc_vp, v) {
      v.MinimumDepth = MIN2(vp->minDepth, vp->maxDepth);
      v.MaximumDepth = MAX2(vp->minDepth, vp->maxDepth);
   }
   g4vk_stat_cmd(cmd, emit_viewports, 1);

   /* Binding tables and samplers. */
   uint32_t rt_ss[G4VK_MAX_RTS];
   assert(ds->fs->bind.surface_start <= G4VK_MAX_RTS);
   if (!emit_rt_surfaces(cmd, ds, ds->fs->bind.surface_start,
                         p.fs_pd->dual_src_blend, rt_ss))
      return;
   uint32_t vs_bt, vs_bt_count, fs_bt, fs_bt_count;
   uint32_t vs_samp, fs_samp;
   uint32_t vs_sizes[G4VK_MAX_STAGE_SURFACES] = { 0 };
   uint32_t fs_sizes[G4VK_MAX_STAGE_SURFACES] = { 0 };
   if (!emit_binding_table(cmd, ds, ds->vs, NULL, &vs_bt, &vs_bt_count,
                           vs_sizes) ||
       !emit_binding_table(cmd, ds, ds->fs, rt_ss, &fs_bt, &fs_bt_count,
                           fs_sizes) ||
       !emit_samplers(cmd, ds, ds->vs, &vs_samp) ||
       !emit_samplers(cmd, ds, ds->fs, &fs_samp))
      return;

   /* VS_STATE (crocus INIT_THREAD_DISPATCH_FIELDS + GFX_VER < 6). */
   const struct elk_vue_prog_data *vue = &p.vs_pd->base;
   uint32_t vs_off;
   g4vk_state(cmd, GENX(VS_STATE), 32, &vs_off, vs) {
      vs.KernelStartPointer = g4vk_ro(p.vs->bo, 0);
      vs.GRFRegisterCount = DIV_ROUND_UP(vue->total_grf, 16) - 1;
      vs.FloatingPointMode = vue->base.use_alt_mode;
      vs.BindingTableEntryCount = MIN2(vs_bt_count, 255);
      if (p.vs->scratch_bo != NULL) {
         vs.PerThreadScratchSpace = scratch_encoding(p.vs);
         vs.ScratchSpaceBasePointer = g4vk_rw(p.vs->scratch_bo, 0);
      }
      vs.DispatchGRFStartRegisterForURBData = vue->base.dispatch_grf_start_reg;
      vs.VertexURBEntryReadLength = vue->urb_read_length;
      vs.VertexURBEntryReadOffset = 0;
      vs.ConstantURBEntryReadLength = vue->base.curb_read_length;
      vs.ConstantURBEntryReadOffset = curbe.vs_start * 2;
      vs.NumberofURBEntries = urb.nr[URB_VS];
      vs.URBEntryAllocationSize = urb.vsize - 1;
      vs.MaximumNumberofThreads =
         CLAMP(urb.nr[URB_VS] / 2, 1, devinfo->max_vs_threads) - 1;
      vs.StatisticsEnable = false;
      /* No VS sampler prefetch: crocus leaves SamplerCount 0 on Gen4 and
       * calls 0 a "hardware requirement" on Ironlake.
       */
      vs.SamplerCount = 0;
      if (ds->vs->bind.sampler_count > 0)
         vs.SamplerStatePointer = g4vk_state_addr(cmd, vs_samp);
      vs.Enable = true;
   }
   g4vk_stat_cmd(cmd, emit_vs, 1);

   /* GS_STATE, disabled (no ff_gs kernel is needed for Vulkan topologies). */
   uint32_t gs_off;
   g4vk_state(cmd, GENX(GS_STATE), 32, &gs_off, gs) {
      gs.DispatchGRFStartRegisterForURBData = 1;
      gs.MaximumVPIndex = 0;
   }
   g4vk_stat_cmd(cmd, emit_gs, 1);

   /* CLIP_STATE. */
   uint32_t clip_off;
   g4vk_state(cmd, GENX(CLIP_STATE), 32, &clip_off, clip) {
      clip.KernelStartPointer = g4vk_ro(p.clip->bo, 0);
      clip.FloatingPointMode = FLOATING_POINT_MODE_Alternate;
      clip.SingleProgramFlow = true;
      clip.GRFRegisterCount = DIV_ROUND_UP(p.clip_pd->total_grf, 16) - 1;
      clip.VertexURBEntryReadLength = p.clip_pd->urb_read_length;
      clip.ConstantURBEntryReadLength = p.clip_pd->curb_read_length;
      clip.DispatchGRFStartRegisterForURBData = 1;
      clip.VertexURBEntryReadOffset = 0;
      clip.ConstantURBEntryReadOffset = curbe.clip_start * 2;
      clip.NumberofURBEntries = urb.nr[URB_CLP];
      clip.URBEntryAllocationSize = urb.vsize - 1;
      if (urb.nr[URB_CLP] >= 10) {
         /* Half of the entries go to each of the two threads. */
         assert(urb.nr[URB_CLP] % 2 == 0);
         clip.MaximumNumberofThreads = 2 - 1;
      } else {
         assert(urb.nr[URB_CLP] >= 5);
         clip.MaximumNumberofThreads = 1 - 1;
      }
      clip.VertexPositionSpace = VPOS_NDCSPACE;
      clip.UserClipFlagsMustClipEnable = true;
      clip.GuardbandClipTestEnable = true;
      clip.ClipperViewportStatePointer = g4vk_state_addr(cmd, clip_vp);
      clip.ScreenSpaceViewportXMin = -1.0f;
      clip.ScreenSpaceViewportXMax = 1.0f;
      clip.ScreenSpaceViewportYMin = -1.0f;
      clip.ScreenSpaceViewportYMax = 1.0f;
      clip.ViewportXYClipTestEnable = true;
      clip.ViewportZClipTestEnable = ds->depth_clip;
      /* G45: no negative-RHW workaround flag (docs/research/07 B1).  The
       * VS's gl_ClipDistance outcodes; without any, the CURBE user plane is
       * never selected.
       */
      clip.UserClipDistanceClipTestEnableBitmask =
         p.vs_pd->base.clip_distance_mask & 0xff;
      /* Vulkan clip-space Z in [0, 1]: z < 0 must-clip, and the CLIP
       * kernel clips against the CURBE near plane z >= 0.
       */
      clip.APIMode = APIMODE_D3D;
      clip.ClipMode = p.clip_pd->clip_mode;
      clip.NegativeWClipTestEnable = true;
   }
   g4vk_stat_cmd(cmd, emit_clip, 1);

   /* SF_STATE. */
   uint32_t sf_off;
   g4vk_state(cmd, GENX(SF_STATE), 32, &sf_off, sf) {
      sf.KernelStartPointer = g4vk_ro(p.sf->bo, 0);
      sf.FloatingPointMode = FLOATING_POINT_MODE_Alternate;
      sf.GRFRegisterCount = DIV_ROUND_UP(p.sf_pd->total_grf, 16) - 1;
      sf.DispatchGRFStartRegisterForURBData = 3;
      sf.VertexURBEntryReadOffset = ELK_SF_URB_ENTRY_READ_OFFSET;
      sf.VertexURBEntryReadLength = p.sf_pd->urb_read_length;
      sf.URBEntryAllocationSize = urb.sfsize - 1;
      sf.NumberofURBEntries = urb.nr[URB_SF];
      /* Upper-left origin, no Y flip: hasvk's Vulkan value (crocus uses
       * UPPER_RIGHT for GL's flipped window coordinates).
       */
      sf.PointRasterizationRule = RASTRULE_UPPER_LEFT;
      sf.SetupViewportStateOffset = g4vk_state_addr(cmd, sf_vp);
      sf.MaximumNumberofThreads = MIN2(24, urb.nr[URB_SF]) - 1;
      sf.SpritePointEnable = false;
      sf.DestinationOriginHorizontalBias = 0.5f;
      sf.DestinationOriginVerticalBias = 0.5f;
      sf.LineEndCapAntialiasingRegionWidth = _05pixels;
      sf.LastPixelEnable = false;
      sf.AntialiasingEnable = false;
      sf.LineWidth = roundf(ds->line_width);
      sf.PointWidth = (float)sc;
      sf.PointWidthSource = State;
      sf.AALineDistanceMode = AALINEDISTANCE_TRUE;   /* G4X, A13 */
      sf.ViewportTransformEnable = true;
      sf.FrontWinding = ds->front_ccw ? 1 : 0;
      sf.ScissorRectangleEnable = true;
      sf.CullMode = translate_cull_mode(ds->cull_mode);
      /* First-vertex provoking vertex (crocus flatshade_first). */
      sf.TriangleFanProvokingVertexSelect = 1;
      sf.TriangleStripListProvokingVertexSelect = 0;
      sf.LineStripListProvokingVertexSelect = 0;
   }
   g4vk_stat_cmd(cmd, emit_sf, 1);

   /* WM_STATE. */
   const struct elk_fs_prog_data *fs = p.fs_pd;
   bool writes_color = false;
   bool blend = false;
   u_foreach_bit(i, p.color_outputs) {
      writes_color |= ds->write_mask[i] != 0;
      blend |= ds->blend_enable[i];
   }
   blend &= !ds->logic_op_enable;
   const bool dummy_blend = !blend && p.fs_pd->dual_src_blend;
   const bool writes_depth = fs->computed_depth_mode != ELK_PSCDEPTH_OFF;
   /* (Polygon mode LINE/POINT: the CLIP kernel applies the bias.) */
   const bool depth_bias = ds->depth_bias &&
                           ds->reduced == MESA_PRIM_TRIANGLES &&
                           ds->polygon_mode == VK_POLYGON_MODE_FILL;
   /* Measured: an application pixel shader computing depth (gl_FragDepth
    * plus a colour output) into Minimum Array Element 1 of a 1024x1024x3
    * D24S8 image hangs the G45 (GPU HANG ecode 4:1:fdfffffd, the
    * 3DPRIMITIVE never retires; dEQP-VK.renderpasses.renderpass2.
    * suballocation.low_resolution_z.fuzz.4).  The same draw does not hang
    * at layer 0, nor with a shader that does not compute depth at layer 1;
    * it still hangs with early depth test off, the depth function ALWAYS,
    * depth writes off or thread dispatch forced on.  Rendering the layer
    * through Depth Coordinate Offset instead hung the internal depth upload
    * (dEQP-VK.api.image_clearing.dedicated_allocation.
    * clear_depth_stencil_image.2d.multiple_layers.
    * d24_unorm_s8_uint_separate_layouts_depth_64x11).  So computed depth
    * is refused there; the internal depth upload (ds_write) keeps Minimum
    * Array Element, as the copy tests have run it.  Root cause unknown.
    */
   if (writes_depth && cmd->state.rendering.ds_native_select &&
       cmd->state.rendering.has_depth &&
       ds->fs != g4vk_cmd_buffer_device(cmd)->copy.depth_fs) {
      refuse(cmd, "a pixel shader computing depth into a depth array "
                  "layer or mip level other than 0 (hangs the G45)");
      return;
   }
   uint32_t wm_off;
   g4vk_state(cmd, GENX(WM_STATE), 32, &wm_off, wm) {
      wm._8PixelDispatchEnable = fs->dispatch_8;
      wm._16PixelDispatchEnable = fs->dispatch_16;
      wm._32PixelDispatchEnable = fs->dispatch_32;
      /* Gen4: one kernel only (A12). */
      if (elk_wm_state_has_ksp(wm, 0)) {
         wm.KernelStartPointer0 = g4vk_ro(p.fs->bo, 0);
         wm.GRFRegisterCount0 = elk_fs_prog_data_reg_blocks(fs, wm, 0);
         wm.DispatchGRFStartRegisterForConstantSetupData0 =
            fs->base.dispatch_grf_start_reg;
      }
      if (p.fs->scratch_bo != NULL) {
         wm.PerThreadScratchSpace = scratch_encoding(p.fs);
         wm.ScratchSpaceBasePointer = g4vk_rw(p.fs->scratch_bo, 0);
      }
      wm.ConstantURBEntryReadLength = fs->base.curb_read_length;
      wm.ConstantURBEntryReadOffset = curbe.wm_start * 2;
      wm.SetupURBEntryReadLength = fs->num_varying_inputs * 2;
      wm.SetupURBEntryReadOffset = 0;
      wm.EarlyDepthTestEnable = true;
      wm.LineAntialiasingRegionWidth = _05pixels;
      wm.LineEndCapAntialiasingRegionWidth = _10pixels;
      wm.DepthCoefficientURBReadOffset = 1;
      if (depth_bias) {
         /* Bias = Constant * r + Scale * MaxDepthSlope with r the format's
          * minimum resolvable difference, as Vulkan defines it: the factor
          * goes in unscaled (anv, hasvk).  crocus doubles it for GL; doubled,
          * a constant factor of 100 on D16 measured 199.5 steps instead of
          * 100 (m5ahand bias test).
          */
         wm.GlobalDepthOffsetEnable = true;
         wm.GlobalDepthOffsetConstant = ds->bias_constant;
         wm.GlobalDepthOffsetScale = ds->bias_slope;
      }
      /* PS_DEPTH_COUNT for occlusion queries (crocus stats_wm). */
      wm.StatisticsEnable = ds->statistics;
      if (fs->base.use_alt_mode)
         wm.FloatingPointMode = FLOATING_POINT_MODE_Alternate;
      wm.BindingTableEntryCount = MIN2(fs_bt_count, 255);
      if (ds->fs->bind.sampler_count > 0) {
         wm.SamplerCount = DIV_ROUND_UP(ds->fs->bind.sampler_count, 4);
         wm.SamplerStatePointer = g4vk_state_addr(cmd, fs_samp);
      }
      wm.MaximumNumberofThreads = devinfo->max_wm_threads - 1;
      wm.PixelShaderUsesSourceDepth = fs->uses_src_depth;
      wm.PixelShaderKillsPixel = fs->uses_kill;
      wm.ThreadDispatchEnable = writes_color || writes_depth || fs->uses_kill;
      wm.PixelShaderComputedDepth = writes_depth;
   }
   g4vk_stat_cmd(cmd, emit_wm, 1);

   /* COLOR_CALC_STATE: depth, stencil, one blend state for RT 0 (crocus
    * set_blend_entry_bits / set_depth_stencil_bits).
    */
   uint32_t rgb_op = BLENDFUNCTION_ADD, a_op = BLENDFUNCTION_ADD;
   if (blend &&
       (!translate_blend_op(ds->op_rgb, &rgb_op) ||
        !translate_blend_op(ds->op_a, &a_op))) {
      refuse(cmd, "advanced blend operations");
      return;
   }
   uint32_t cc_off;
   g4vk_state(cmd, GENX(COLOR_CALC_STATE), 64, &cc_off, cc) {
      cc.AlphaTestFormat = ALPHATEST_FLOAT32;
      /* Vulkan clamps the source colour of fixed-point attachments before
       * blending (and the result after): RTFORMAT clamps UNORM to [0, 1],
       * SNORM to [-1, 1] and leaves float formats alone.  crocus leaves
       * these 0 on Gen4 (GL clamps in the shader instead).
       */
      cc.PreBlendColorClampEnable = true;
      cc.PostBlendColorClampEnable = true;
      cc.ColorClampRange = COLORCLAMP_RTFORMAT;
      if (ds->logic_op_enable) {
         cc.LogicOpEnable = true;
         cc.LogicOpFunction = translate_logic_op(ds->logic_op);
      }
      if (dummy_blend) {
         /* crocus set_blend_entry_bits: Gen4/GM45 cannot run a dual-source
          * FS with ColorBufferBlendEnable 0; blend src * 1 + dst * 0.
          */
         cc.ColorBufferBlendEnable = true;
         cc.ColorBlendFunction = BLENDFUNCTION_ADD;
         cc.AlphaBlendFunction = BLENDFUNCTION_ADD;
         cc.SourceBlendFactor = BLENDFACTOR_ONE;
         cc.DestinationBlendFactor = BLENDFACTOR_ZERO;
         cc.SourceAlphaBlendFactor = BLENDFACTOR_ONE;
         cc.DestinationAlphaBlendFactor = BLENDFACTOR_ZERO;
      } else if (blend) {
         uint32_t src_rgb = translate_blend_factor(ds->src_rgb);
         uint32_t dst_rgb = translate_blend_factor(ds->dst_rgb);
         uint32_t src_a = translate_blend_factor(ds->src_a);
         uint32_t dst_a = translate_blend_factor(ds->dst_a);
         /* MIN/MAX ignore the factors in Vulkan; program ONE, as i965. */
         if (rgb_op == BLENDFUNCTION_MIN || rgb_op == BLENDFUNCTION_MAX)
            src_rgb = dst_rgb = BLENDFACTOR_ONE;
         if (a_op == BLENDFUNCTION_MIN || a_op == BLENDFUNCTION_MAX)
            src_a = dst_a = BLENDFACTOR_ONE;

         cc.ColorBufferBlendEnable = true;
         cc.ColorBlendFunction = rgb_op;
         cc.AlphaBlendFunction = a_op;
         cc.SourceBlendFactor = src_rgb;
         cc.DestinationBlendFactor = dst_rgb;
         cc.SourceAlphaBlendFactor = src_a;
         cc.DestinationAlphaBlendFactor = dst_a;
         cc.IndependentAlphaBlendEnable =
            rgb_op != a_op || src_rgb != src_a || dst_rgb != dst_a;
      }

      if (p.depth_test) {
         cc.DepthTestEnable = true;
         cc.DepthTestFunction = translate_compare(ds->depth_compare);
         cc.DepthBufferWriteEnable = p.depth_write;
      }
      if (p.stencil_test) {
         cc.StencilTestEnable = true;
         cc.StencilBufferWriteEnable = p.stencil_write;
         cc.StencilTestFunction = translate_compare(ds->front.compare);
         cc.StencilFailOp = translate_stencil_op(ds->front.fail);
         cc.StencilPassDepthFailOp = translate_stencil_op(ds->front.depth_fail);
         cc.StencilPassDepthPassOp = translate_stencil_op(ds->front.pass);
         cc.StencilReferenceValue = ds->front.reference;
         cc.StencilTestMask = ds->front.compare_mask;
         cc.StencilWriteMask = ds->front.write_mask;
         cc.DoubleSidedStencilEnable = true;
         cc.BackfaceStencilTestFunction = translate_compare(ds->back.compare);
         cc.BackfaceStencilFailOp = translate_stencil_op(ds->back.fail);
         cc.BackfaceStencilPassDepthFailOp =
            translate_stencil_op(ds->back.depth_fail);
         cc.BackfaceStencilPassDepthPassOp = translate_stencil_op(ds->back.pass);
         cc.BackfaceStencilReferenceValue = ds->back.reference;
         cc.BackfaceStencilTestMask = ds->back.compare_mask;
         cc.BackfaceStencilWriteMask = ds->back.write_mask;
      }
      cc.StatisticsEnable = ds->statistics;
      cc.CCViewportStatePointer = g4vk_state_addr(cmd, cc_vp);
   }
   g4vk_stat_cmd(cmd, emit_cc, 1);

   /* CURBE: FS parameters, clip planes, VS parameters. */
   uint32_t curbe_off;
   uint32_t *curbe_map = g4vk_cmd_buffer_state_alloc(cmd, curbe.total * 64, 64,
                                                     &curbe_off);
   if (curbe_map == NULL)
      return;
   const uint32_t view_index = r->view_mask ? r->layer_offset : 0;
   fill_params(curbe_map + curbe.wm_start * 16, p.fs->param,
               fs->base.nr_params, ds->push, view_index, fs_sizes);
   if (p.clip_pd->curb_read_length > 0) {
      /* 6 + nr_userclip planes, as much as the kernel's CURBE area holds. */
      memcpy(curbe_map + curbe.clip_start * 16, clip_planes,
             MIN2(sizeof(clip_planes),
                  (curbe.vs_start - curbe.clip_start) * 64));
   }
   fill_params(curbe_map + curbe.vs_start * 16, p.vs->param,
               vue->base.nr_params, ds->push, view_index, vs_sizes);
   g4vk_stat_cmd(cmd, emit_curbe, 1);

   /* Draw parameters: (first vertex, base instance, draw id, is indexed),
    * read by the SGVS elements as two R32G32_UINT (crocus draw_params and
    * derived_draw_params) from a pitch-0 buffer.
    */
   uint32_t params_off = 0;
   uint32_t params_vb = UINT32_MAX;
   if (needs_draw_params || needs_derived) {
      int32_t *params = g4vk_cmd_buffer_state_alloc(cmd, 16, 16, &params_off);
      if (params == NULL)
         return;
      params[0] = draw->indexed ? draw->vertex_offset : (int32_t)draw->first;
      params[1] = draw->first_instance;
      params[2] = 0;
      params[3] = draw->indexed ? -1 : 0;
      /* VB 16: the hardware has 17 (PRM V2 VERTEX_BUFFER_STATE "Range:
       * [0,16]"), Vulkan bindings use 0-15 (maxVertexInputBindings 16).
       */
      params_vb = 16;
   }

   /* ---- Commands ---- */

   g4vk_emit(cmd, GENX(3DSTATE_PIPELINED_POINTERS), pp) {
      pp.PointertoVSState = g4vk_state_addr(cmd, vs_off);
      pp.GSEnable = false;
      pp.PointertoGSState = g4vk_state_addr(cmd, gs_off);
      pp.ClipEnable = true;
      pp.PointertoCLIPState = g4vk_state_addr(cmd, clip_off);
      pp.PointertoSFState = g4vk_state_addr(cmd, sf_off);
      pp.PointertoWMState = g4vk_state_addr(cmd, wm_off);
      pp.PointertoColorCalcState = g4vk_state_addr(cmd, cc_off);
   }

   g4vk_emit(cmd, GENX(3DSTATE_BINDING_TABLE_POINTERS), btp) {
      btp.PointertoVSBindingTable = vs_bt;
      btp.PointertoPSBindingTable = fs_bt;
   }
   g4vk_stat_cmd(cmd, emit_btp, 1);

   emit_urb_fence(cmd, &urb);
   g4vk_emit(cmd, GENX(CS_URB_STATE), cs) {
      cs.NumberofURBEntries = urb.nr[URB_CS];
      cs.URBEntryAllocationSize = urb.csize - 1;
   }
   /* After URB_FENCE (A3) and in every batch (E3). */
   g4vk_emit(cmd, GENX(CONSTANT_BUFFER), cb) {
      cb.Valid = true;
      cb.BufferLength = curbe.total - 1;
      cb.BufferStartingAddress = g4vk_state_addr(cmd, curbe_off);
   }
   g4vk_stat_cmd(cmd, emit_psp, 1);

   g4vk_emit(cmd, GENX(3DSTATE_CONSTANT_COLOR), cc) {
      cc.BlendConstantColorRed = ds->blend_constants[0];
      cc.BlendConstantColorGreen = ds->blend_constants[1];
      cc.BlendConstantColorBlue = ds->blend_constants[2];
      cc.BlendConstantColorAlpha = ds->blend_constants[3];
   }
   g4vk_stat_cmd(cmd, emit_cc_color, 1);

   if (depth_bias) {
      g4vk_emit(cmd, GENX(3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP), clamp) {
         clamp.GlobalDepthOffsetClamp = ds->bias_clamp;
      }
      g4vk_stat_cmd(cmd, emit_bias_clamp, 1);
   }

   /* Vertex elements, in location order: the VS reads its inputs from
    * consecutive VUE slots in that order (elk_nir_lower_vs_inputs);
    * DestinationElementOffset = i * 4 (A11).  The VS always reads at least
    * one slot, so an empty input gets one constant element (crocus).  Then
    * the SGVS element (base vertex, base instance, VertexID, InstanceID) and
    * the derived one (draw id, is indexed), as crocus for GFX_VER < 8.
    */
   const uint64_t inputs = vs_pd->inputs_read >> VERT_ATTRIB_GENERIC0;
   const uint32_t ve_count =
      util_bitcount64(inputs) + needs_sgvs + needs_derived;
   const uint32_t ve_emitted = MAX2(ve_count, 1);
   uint32_t used_bindings = 0;

   uint32_t *ve = g4vk_cmd_buffer_emit_dwords(
      cmd, 1 + GENX(VERTEX_ELEMENT_STATE_length) * ve_emitted);
   if (ve == NULL)
      return;
   {
      struct GENX(3DSTATE_VERTEX_ELEMENTS) h = {
         GENX(3DSTATE_VERTEX_ELEMENTS_header),
      };
      h.DWordLength = 1 + GENX(VERTEX_ELEMENT_STATE_length) * ve_emitted - 2;
      GENX(3DSTATE_VERTEX_ELEMENTS_pack)(cmd, ve, &h);
      ve++;
   }
   uint32_t ve_index = 0;
   if (ve_count == 0) {
      struct GENX(VERTEX_ELEMENT_STATE) e = {
         .Valid = true,
         .SourceElementFormat = ISL_FORMAT_R32G32B32A32_FLOAT,
         .Component0Control = VFCOMP_STORE_0,
         .Component1Control = VFCOMP_STORE_0,
         .Component2Control = VFCOMP_STORE_0,
         .Component3Control = VFCOMP_STORE_1_FP,
      };
      GENX(VERTEX_ELEMENT_STATE_pack)(cmd, ve, &e);
   }
   u_foreach_bit64(loc, inputs) {
      if (!(ds->attribs_valid & BITFIELD_BIT(loc))) {
         refuse(cmd, "the vertex shader reads an attribute with no "
                     "vertex input description");
         return;
      }
      const struct draw_ve *a = &ds->ve[loc];
      if (ds->vb[a->binding].bo == NULL) {
         refuse(cmd, "an attribute reads an unbound vertex buffer");
         return;
      }
      const struct isl_format_layout *fmtl =
         isl_format_get_layout(a->format);
      uint32_t comp[4] = { VFCOMP_STORE_SRC, VFCOMP_STORE_SRC,
                           VFCOMP_STORE_SRC, VFCOMP_STORE_SRC };
      switch (isl_format_get_num_channels(a->format)) {
      case 0: comp[0] = VFCOMP_STORE_0; FALLTHROUGH;
      case 1: comp[1] = VFCOMP_STORE_0; FALLTHROUGH;
      case 2: comp[2] = VFCOMP_STORE_0; FALLTHROUGH;
      case 3:
         comp[3] = isl_format_has_int_channel(a->format) ?
                   VFCOMP_STORE_1_INT : VFCOMP_STORE_1_FP;
         break;
      }
      if (fmtl->channels.r.bits > 32) {
         refuse(cmd, "64-bit vertex attributes");
         return;
      }
      struct GENX(VERTEX_ELEMENT_STATE) e = {
         .VertexBufferIndex = a->binding,
         .Valid = true,
         .SourceElementFormat = a->format,
         .SourceElementOffset = a->offset,
         .Component0Control = comp[0],
         .Component1Control = comp[1],
         .Component2Control = comp[2],
         .Component3Control = comp[3],
         .DestinationElementOffset = ve_index * 4,
      };
      GENX(VERTEX_ELEMENT_STATE_pack)(cmd, ve, &e);
      ve += GENX(VERTEX_ELEMENT_STATE_length);
      ve_index++;
      used_bindings |= BITFIELD_BIT(a->binding);
   }
   if (needs_sgvs) {
      const uint32_t base_ctrl =
         needs_draw_params ? VFCOMP_STORE_SRC : VFCOMP_STORE_0;
      struct GENX(VERTEX_ELEMENT_STATE) e = {
         .VertexBufferIndex = needs_draw_params ? params_vb : 0,
         .Valid = true,
         .SourceElementFormat = ISL_FORMAT_R32G32_UINT,
         .SourceElementOffset = 0,
         .Component0Control = base_ctrl,
         .Component1Control = base_ctrl,
         .Component2Control = vs_pd->uses_vertexid ? VFCOMP_STORE_VID
                                                   : VFCOMP_STORE_0,
         .Component3Control = vs_pd->uses_instanceid ? VFCOMP_STORE_IID
                                                     : VFCOMP_STORE_0,
         .DestinationElementOffset = ve_index * 4,
      };
      GENX(VERTEX_ELEMENT_STATE_pack)(cmd, ve, &e);
      ve += GENX(VERTEX_ELEMENT_STATE_length);
      ve_index++;
   }
   if (needs_derived) {
      struct GENX(VERTEX_ELEMENT_STATE) e = {
         .VertexBufferIndex = params_vb,
         .Valid = true,
         .SourceElementFormat = ISL_FORMAT_R32G32_UINT,
         .SourceElementOffset = 8,
         .Component0Control = VFCOMP_STORE_SRC,
         .Component1Control = VFCOMP_STORE_SRC,
         .Component2Control = VFCOMP_STORE_0,
         .Component3Control = VFCOMP_STORE_0,
         .DestinationElementOffset = ve_index * 4,
      };
      GENX(VERTEX_ELEMENT_STATE_pack)(cmd, ve, &e);
   }
   g4vk_stat_cmd(cmd, emit_ve, 1);

   const uint32_t vb_count = util_bitcount(used_bindings) +
                             (params_vb != UINT32_MAX);
   if (vb_count > 0) {
      uint32_t *vbs = g4vk_cmd_buffer_emit_dwords(
         cmd, 1 + GENX(VERTEX_BUFFER_STATE_length) * vb_count);
      if (vbs == NULL)
         return;
      struct GENX(3DSTATE_VERTEX_BUFFERS) h = {
         GENX(3DSTATE_VERTEX_BUFFERS_header),
      };
      h.DWordLength = 1 + GENX(VERTEX_BUFFER_STATE_length) * vb_count - 2;
      GENX(3DSTATE_VERTEX_BUFFERS_pack)(cmd, vbs, &h);
      vbs++;

      u_foreach_bit(b, used_bindings) {
         const struct draw_vb *vb = &ds->vb[b];
         if (vb->stride > 2047) {
            /* BufferPitch is U11 (PRM V2 VERTEX_BUFFER_STATE). */
            refuse(cmd, "a vertex binding stride above 2047 bytes");
            return;
         }
         /* MaxIndex: 0 disables bounds checking; otherwise the last valid
          * index (inclusive), an index whose every attribute of this
          * binding lies inside the buffer (robustBufferAccess).  The
          * smallest checkable buffer has two entries (PRM V2), so
          * one-entry buffers are unchecked.
          */
         uint32_t attr_end = 0;
         u_foreach_bit(a, ds->attribs_valid) {
            if (ds->ve[a].binding == b) {
               attr_end = MAX2(attr_end, ds->ve[a].offset +
                               isl_format_get_layout(ds->ve[a].format)->bpb / 8);
            }
         }
         uint32_t max_index = 0;
         if (vb->stride > 0 && vb->size >= MAX2(attr_end, vb->stride)) {
            const uint64_t n =
               (vb->size - MAX2(attr_end, vb->stride)) / vb->stride + 1;
            if (n >= 2)
               max_index = MIN2(n - 1, UINT32_MAX);
         }
         struct GENX(VERTEX_BUFFER_STATE) s = {
            .VertexBufferIndex = b,
            .BufferAccessType = vb->per_instance ? INSTANCEDATA : VERTEXDATA,
            .BufferPitch = vb->stride,
            .BufferStartingAddress = g4vk_ro(vb->bo, vb->offset),
            .MaxIndex = max_index,
            .InstanceDataStepRate = vb->per_instance ? 1 : 0,
         };
         GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs, &s);
         vbs += GENX(VERTEX_BUFFER_STATE_length);
      }
      if (params_vb != UINT32_MAX) {
         struct GENX(VERTEX_BUFFER_STATE) s = {
            .VertexBufferIndex = params_vb,
            .BufferAccessType = VERTEXDATA,
            .BufferPitch = 0,
            .BufferStartingAddress = g4vk_state_addr(cmd, params_off),
            .MaxIndex = 0,
         };
         GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs, &s);
      }
      g4vk_stat_cmd(cmd, emit_vb, 1);
   }

   if (draw->indexed) {
      const struct g4vk_ib_binding *ib = &cmd->state.ib;
      if (ib->bo == NULL || ib->size == 0) {
         refuse(cmd, "an indexed draw without an index buffer");
         return;
      }
      g4vk_emit(cmd, GENX(3DSTATE_INDEX_BUFFER), ibs) {
         ibs.CutIndexEnable = ds->primitive_restart;
         ibs.IndexFormat = ib->type == VK_INDEX_TYPE_UINT8_KHR ? INDEX_BYTE :
                           ib->type == VK_INDEX_TYPE_UINT16 ? INDEX_WORD :
                                                              INDEX_DWORD;
         ibs.BufferStartingAddress = g4vk_ro(ib->bo, ib->offset);
         ibs.BufferEndingAddress = g4vk_ro(ib->bo, ib->offset + ib->size - 1);
      }
      g4vk_stat_cmd(cmd, emit_ib, 1);
   }

   if (ind == NULL) {
      g4vk_emit(cmd, GENX(3DPRIMITIVE), prim) {
         prim.VertexAccessType = draw->indexed ? RANDOM : SEQUENTIAL;
         prim.PrimitiveTopologyType = ds->topology;
         prim.VertexCountPerInstance = draw->vertex_count;
         prim.StartVertexLocation = draw->first;
         prim.InstanceCount = draw->instance_count;
         prim.StartInstanceLocation = draw->first_instance;
         prim.BaseVertexLocation = draw->indexed ? draw->vertex_offset : 0;
      }
      return;
   }

   /* Indirect: one placeholder 3DPRIMITIVE (MI_NOOPs until the host
    * operation writes it) per command, each with its own draw parameters
    * (draw id i) on VB 16; those of command 0 are bound above.
    */
   for (uint32_t i = 0; i < ind->count; i++) {
      struct g4vk_batch_bo *params_state = NULL;
      uint32_t off = params_off;
      if (params_vb != UINT32_MAX) {
         if (i > 0) {
            int32_t *params = g4vk_cmd_buffer_state_alloc(cmd, 16, 16, &off);
            if (params == NULL)
               return;
            params[2] = i;
            params[3] = draw->indexed ? -1 : 0;
            uint32_t *vbs = g4vk_cmd_buffer_emit_dwords(
               cmd, 1 + GENX(VERTEX_BUFFER_STATE_length));
            if (vbs == NULL)
               return;
            struct GENX(3DSTATE_VERTEX_BUFFERS) h = {
               GENX(3DSTATE_VERTEX_BUFFERS_header),
            };
            h.DWordLength = 1 + GENX(VERTEX_BUFFER_STATE_length) - 2;
            GENX(3DSTATE_VERTEX_BUFFERS_pack)(cmd, vbs, &h);
            struct GENX(VERTEX_BUFFER_STATE) s = {
               .VertexBufferIndex = params_vb,
               .BufferAccessType = VERTEXDATA,
               .BufferPitch = 0,
               .BufferStartingAddress = g4vk_state_addr(cmd, off),
               .MaxIndex = 0,
            };
            GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs + 1, &s);
            g4vk_stat_cmd(cmd, emit_vb, 1);
         }
         params_state = cmd->state_bo;
      }

      uint32_t *prim = g4vk_cmd_buffer_emit_dwords(cmd,
                                                   GENX(3DPRIMITIVE_length));
      if (prim == NULL)
         return;
      memset(prim, 0, GENX(3DPRIMITIVE_length) * 4);   /* MI_NOOP */

      const struct g4vk_host_op op = {
         .kind = G4VK_HOST_OP_INDIRECT_DRAW,
         .draw = {
            .batch = cmd->current,
            .prim_offset = (char *)prim - (char *)cmd->current->bo->map,
            .params_state = params_state,
            .params_offset = off,
            .bo = ind->bo,
            .offset = ind->offset + (uint64_t)i * ind->stride,
            .count_bo = ind->count_bo,
            .count_offset = ind->count_offset,
            .index = i,
            .topology = ds->topology,
            .indexed = draw->indexed,
         },
      };
      if (!g4vk_cmd_buffer_add_host_op(cmd, &op))
         return;
   }
}

static void
emit_draw(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
          const struct g4vk_draw *draw, const struct draw_indirect *ind)
{
   /* G4VK_PERF=2: the time spent emitting each draw. */
   if (likely(g4vk_perf < 2)) {
      emit_draw_body(cmd, ds, draw, ind);
      return;
   }
   const int64_t start = os_time_get_nano();
   emit_draw_body(cmd, ds, draw, ind);
   cmd->stats.v[G4VK_STAT_draw_ns] += os_time_get_nano() - start;
}

void
genX(host_op_indirect_draw)(const struct g4vk_host_op *op)
{
   assert(op->kind == G4VK_HOST_OP_INDIRECT_DRAW);

   /* VkDrawIndirectCommand {vertexCount, instanceCount, firstVertex,
    * firstInstance}; VkDrawIndexedIndirectCommand {indexCount,
    * instanceCount, firstIndex, vertexOffset, firstInstance}.  Read through
    * the write-combined (uncached) map.
    */
   uint32_t *dw = (uint32_t *)((char *)op->draw.batch->bo->map +
                               op->draw.prim_offset);
   if (op->draw.count_bo != NULL) {
      uint32_t draw_count;
      memcpy(&draw_count,
             (const char *)op->draw.count_bo->map + op->draw.count_offset,
             sizeof(draw_count));
      if (op->draw.index >= draw_count) {
         memset(dw, 0, GENX(3DPRIMITIVE_length) * 4);
         return;
      }
   }

   uint32_t v[5] = { 0 };
   memcpy(v, (const char *)op->draw.bo->map + op->draw.offset,
          (op->draw.indexed ? 5 : 4) * sizeof(uint32_t));
   const uint32_t count = v[0], instances = v[1], first = v[2];
   const int32_t vertex_offset = op->draw.indexed ? (int32_t)v[3] : 0;
   const uint32_t first_instance = op->draw.indexed ? v[4] : v[3];

   if (count == 0 || instances == 0) {
      /* Nothing to draw (genX(cmd_buffer_draw) skips these too). */
      memset(dw, 0, GENX(3DPRIMITIVE_length) * 4);
      return;
   }

   if (op->draw.params_state != NULL) {
      int32_t *params = (int32_t *)((char *)op->draw.params_state->bo->map +
                                    op->draw.params_offset);
      params[0] = op->draw.indexed ? vertex_offset : (int32_t)first;
      params[1] = first_instance;
   }

   struct GENX(3DPRIMITIVE) prim = {
      GENX(3DPRIMITIVE_header),
      .VertexAccessType = op->draw.indexed ? RANDOM : SEQUENTIAL,
      .PrimitiveTopologyType = op->draw.topology,
      .VertexCountPerInstance = count,
      .StartVertexLocation = first,
      .InstanceCount = instances,
      .StartInstanceLocation = first_instance,
      .BaseVertexLocation = vertex_offset,
   };
   GENX(3DPRIMITIVE_pack)(NULL, dw, &prim);
}

/* ------------------------------------------------------------------------
 * Application draws
 * ------------------------------------------------------------------------ */

static void
fill_stencil(struct draw_stencil *out, const struct vk_stencil_test_face_state *f)
{
   *out = (struct draw_stencil) {
      .fail = f->op.fail,
      .pass = f->op.pass,
      .depth_fail = f->op.depth_fail,
      .compare = f->op.compare,
      .compare_mask = f->compare_mask,
      .write_mask = f->write_mask,
      .reference = f->reference,
   };
}

static bool
fill_app_state(struct g4vk_cmd_buffer *cmd, struct draw_state *ds)
{
   const struct vk_dynamic_graphics_state *dyn =
      &cmd->vk.dynamic_graphics_state;

   memset(ds, 0, sizeof(*ds));
   ds->vs = cmd->state.vs;
   ds->fs = cmd->state.fs;
   ds->statistics = cmd->state.occlusion_active > 0;
   /* Without attachments the pipeline's rasterizationSamples is the
    * sample count (framebufferNoAttachmentsSampleCounts).
    */
   struct g4vk_rendering *rend = &cmd->state.rendering;
   if (rend->no_attachments) {
      const uint32_t s = dyn->ms.rasterization_samples == 4 ? 4 : 1;
      if (rend->samples != s) {
         rend->samples = s;
         cmd->state.fb_emitted = false;
      }
   }
   ds->samples = g4vk_rendering_scale(rend) == 2 ? 4 : 1;
   ds->sample_mask = dyn->ms.sample_mask;
   ds->alpha_to_coverage = dyn->ms.alpha_to_coverage_enable;
   if (dyn->ms.alpha_to_one_enable) {
      refuse(cmd, "alphaToOne");
      return false;
   }
   if (ds->vs == NULL) {
      refuse(cmd, "no vertex shader bound");
      return false;
   }
   /* No fragment shader (depth-only pipelines): an empty one, so the WM
    * still does the depth/stencil work and writes no colour.
    */
   if (ds->fs == NULL)
      ds->fs = g4vk_cmd_buffer_device(cmd)->empty_fs;
   ds->push = cmd->state.push;
   ds->desc = &cmd->state.desc;

   if (!translate_topology(dyn->ia.primitive_topology, &ds->topology,
                           &ds->reduced)) {
      refuse(cmd, "adjacency or patch topologies");
      return false;
   }
   ds->primitive_restart = dyn->ia.primitive_restart_enable;

   if (dyn->vp.viewport_count < 1 || dyn->vp.scissor_count < 1) {
      refuse(cmd, "a draw without a viewport or scissor");
      return false;
   }
   ds->viewport = dyn->vp.viewports[0];
   ds->scissor = dyn->vp.scissors[0];

   if (dyn->rs.polygon_mode != VK_POLYGON_MODE_FILL &&
       dyn->rs.polygon_mode != VK_POLYGON_MODE_LINE &&
       dyn->rs.polygon_mode != VK_POLYGON_MODE_POINT) {
      refuse(cmd, "polygon modes other than FILL, LINE and POINT");
      return false;
   }
   ds->polygon_mode = dyn->rs.polygon_mode;
   ds->cull_mode = dyn->rs.cull_mode;
   ds->front_ccw = dyn->rs.front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
   ds->depth_clip = vk_rasterization_state_depth_clip_enable(&dyn->rs);
   ds->line_width = dyn->rs.line.width;
   ds->depth_bias = dyn->rs.depth_bias.enable;
   ds->bias_constant = dyn->rs.depth_bias.constant_factor;
   ds->bias_slope = dyn->rs.depth_bias.slope_factor;
   ds->bias_clamp = dyn->rs.depth_bias.clamp;

   ds->depth_test = dyn->ds.depth.test_enable;
   ds->depth_write = dyn->ds.depth.write_enable;
   ds->depth_compare = dyn->ds.depth.compare_op;
   if (dyn->ds.depth.bounds_test.enable) {
      refuse(cmd, "depth bounds tests");
      return false;
   }
   ds->stencil_test = dyn->ds.stencil.test_enable;
   fill_stencil(&ds->front, &dyn->ds.stencil.front);
   fill_stencil(&ds->back, &dyn->ds.stencil.back);

   /* Colour attachment i is written by FS output location i (no
    * dynamic rendering local read remapping).
    */
   ds->rt_count = MIN2(cmd->state.rendering.color_count, G4VK_MAX_RTS);
   const struct vk_color_blend_attachment_state *att = NULL;
   for (uint32_t i = 0; i < ds->rt_count; i++) {
      ds->rt_src[i] = i;
      if (i >= dyn->cb.attachment_count)
         continue;
      const struct vk_color_blend_attachment_state *a =
         &dyn->cb.attachments[i];
      if (dyn->cb.color_write_enables & BITFIELD_BIT(i))
         ds->write_mask[i] = a->write_mask;
      ds->blend_enable[i] = a->blend_enable;
      /* Global factors: those of the first blended attachment (they are
       * all the same without independentBlend).
       */
      if (att == NULL && a->blend_enable)
         att = a;
   }
   if (att == NULL)
      att = &dyn->cb.attachments[0];
   ds->logic_op_enable = dyn->cb.logic_op_enable;
   ds->logic_op = dyn->cb.logic_op;
   ds->src_rgb = att->src_color_blend_factor;
   ds->dst_rgb = att->dst_color_blend_factor;
   ds->src_a = att->src_alpha_blend_factor;
   ds->dst_a = att->dst_alpha_blend_factor;
   ds->op_rgb = att->color_blend_op;
   ds->op_a = att->alpha_blend_op;
   memcpy(ds->blend_constants, dyn->cb.blend_constants,
          sizeof(ds->blend_constants));

   const struct vk_vertex_input_state *vi = dyn->vi;
   ds->attribs_valid = vi->attributes_valid;
   u_foreach_bit(loc, vi->attributes_valid) {
      const struct vk_vertex_attribute_state *a = &vi->attributes[loc];
      const enum isl_format format = g4vk_get_surface_format(a->format);
      if (format == ISL_FORMAT_UNSUPPORTED) {
         refuse(cmd, "a vertex attribute format without an ISL format");
         return false;
      }
      ds->ve[loc] = (struct draw_ve) {
         .binding = a->binding,
         .format = format,
         .offset = a->offset,
      };
      ds->bindings_used |= BITFIELD_BIT(a->binding);
   }
   u_foreach_bit(b, vi->bindings_valid) {
      const struct g4vk_vb_binding *vb = &cmd->state.vb[b];
      if (vi->bindings[b].divisor != 1) {
         refuse(cmd, "vertex attribute divisors");
         return false;
      }
      ds->vb[b] = (struct draw_vb) {
         .bo = vb->bo,
         .offset = vb->offset,
         .size = vb->size,
         .stride = dyn->vi_binding_strides[b],
         .per_instance =
            vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE,
      };
   }
   return true;
}

/* Selects the layer offset of the attachments for the next draws. */
static void
set_layer_offset(struct g4vk_cmd_buffer *cmd, uint32_t offset)
{
   if (cmd->state.rendering.layer_offset != offset) {
      cmd->state.rendering.layer_offset = offset;
      cmd->state.fb_emitted = false;
   }
}

/* Multiview: the views a draw is replayed for (bit 0 alone otherwise). */
static uint32_t
draw_views(const struct g4vk_cmd_buffer *cmd)
{
   return cmd->state.rendering.view_mask ? cmd->state.rendering.view_mask : 1;
}

void
genX(cmd_buffer_draw)(struct g4vk_cmd_buffer *cmd,
                      const struct g4vk_draw *draw)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   if (!cmd->state.rendering.active) {
      /* Invalid usage; never emit a draw without a render target. */
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (draw->vertex_count == 0 || draw->instance_count == 0)
      return;

   /* Nothing reaches the rasteriser and no stage has side effects (no
    * storage buffers, no transform feedback): the draw is a no-op.
    */
   if (cmd->vk.dynamic_graphics_state.rs.rasterizer_discard_enable)
      return;

   struct draw_state ds;
   if (!fill_app_state(cmd, &ds))
      return;

   /* Multiview: one draw per view, gl_ViewIndex in CURBE, the
    * attachments at layer + view.  (A CPU pre/post step for a draw would
    * go around this loop, through a host operation.)
    */
   u_foreach_bit(view, draw_views(cmd)) {
      set_layer_offset(cmd, cmd->state.rendering.view_mask ? view : 0);
      emit_draw(cmd, &ds, draw, NULL);
      g4vk_stat_cmd(cmd, draws, 1);
   }
   set_layer_offset(cmd, 0);
}

void
genX(cmd_buffer_draw_indirect)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_bo *bo, uint64_t offset,
                               uint32_t count, uint32_t stride, bool indexed,
                               struct g4vk_bo *count_bo,
                               uint64_t count_offset)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   if (!cmd->state.rendering.active || bo == NULL ||
       (count_offset != UINT64_MAX && count_bo == NULL)) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   if (count == 0 ||
       cmd->vk.dynamic_graphics_state.rs.rasterizer_discard_enable)
      return;

   /* The host operation reads the commands through the CPU map. */
   VkResult result = g4vk_bo_map(g4vk_cmd_buffer_device(cmd), bo);
   if (result == VK_SUCCESS && count_bo != NULL)
      result = g4vk_bo_map(g4vk_cmd_buffer_device(cmd), count_bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   struct draw_state ds;
   if (!fill_app_state(cmd, &ds))
      return;

   if (!g4vk_cmd_buffer_split(cmd))
      return;

   /* The counts are placeholders; draw id and is-indexed are final. */
   const struct g4vk_draw draw = {
      .vertex_count = 1,
      .instance_count = 1,
      .indexed = indexed,
   };
   const struct draw_indirect ind = {
      .bo = bo,
      .offset = offset,
      .count = count,
      .stride = stride,
      .count_bo = count_bo,
      .count_offset = count_offset,
   };
   u_foreach_bit(view, draw_views(cmd)) {
      set_layer_offset(cmd, cmd->state.rendering.view_mask ? view : 0);
      emit_draw(cmd, &ds, &draw, &ind);
      g4vk_stat_cmd(cmd, draws, count);
   }
   set_layer_offset(cmd, 0);
   g4vk_cmd_buffer_end_host_op(cmd);
}

/* ------------------------------------------------------------------------
 * Clears: a driver draw of two triangles per rectangle with the internal
 * clear shaders.  The colour goes through push constants (raw dwords, so
 * integer formats clear exactly); depth is the vertex z with the identity
 * depth range and an ALWAYS test, stencil an ALWAYS/REPLACE pass.  Not
 * RECTLIST: the SNA hazard of docs/research/07 F1 was seen with RECTLIST,
 * and a TRILIST needs nothing from the SF kernel the application path does
 * not.
 * ------------------------------------------------------------------------ */

/* Draws @rect_count rectangles (framebuffer pixels of the current
 * rendering) at depth @z with the state of @proto, which supplies
 * everything but the topology, the vertex input and the draw.
 */
static void
emit_rect_draw(struct g4vk_cmd_buffer *cmd, struct draw_state *ds,
               uint32_t rect_count, const VkRect2D *rects, float z)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* Vertex data: pos.xyzw, 6 vertices a rect. */
   const uint32_t stride = 16;
   const uint32_t vb_size = rect_count * 6 * stride;
   if (!g4vk_cmd_buffer_state_reserve(cmd, vb_size + DRAW_STATE_BYTES))
      return;
   uint32_t vb_off;
   float *v = g4vk_cmd_buffer_state_alloc(cmd, vb_size, 64, &vb_off);
   if (v == NULL)
      return;

   const float w = r->width, h = r->height;
   for (uint32_t i = 0; i < rect_count; i++) {
      const float x0 = 2.0f * rects[i].offset.x / w - 1.0f;
      const float y0 = 2.0f * rects[i].offset.y / h - 1.0f;
      const float x1 = 2.0f * (rects[i].offset.x + rects[i].extent.width) /
                       w - 1.0f;
      const float y1 = 2.0f * (rects[i].offset.y + rects[i].extent.height) /
                       h - 1.0f;
      const float corners[6][2] = {
         { x0, y0 }, { x1, y0 }, { x0, y1 },
         { x0, y1 }, { x1, y0 }, { x1, y1 },
      };
      for (uint32_t k = 0; k < 6; k++) {
         float *vtx = v + (i * 6 + k) * 4;
         vtx[0] = corners[k][0];
         vtx[1] = corners[k][1];
         vtx[2] = z;
         vtx[3] = 1.0f;
      }
   }

   ds->vs = g4vk_cmd_buffer_device(cmd)->clear.vs;
   ds->topology = _3DPRIM_TRILIST;
   ds->reduced = MESA_PRIM_TRIANGLES;
   ds->viewport = (VkViewport) { 0, 0, w, h, 0.0f, 1.0f };
   ds->scissor = (VkRect2D) { { 0, 0 }, { r->width, r->height } };
   ds->cull_mode = VK_CULL_MODE_NONE;
   ds->depth_clip = false;
   ds->line_width = 1.0f;
   ds->attribs_valid = 0x1;
   ds->bindings_used = 0x1;
   ds->ve[0] = (struct draw_ve) {
      .binding = 0,
      .format = ISL_FORMAT_R32G32B32A32_FLOAT,
      .offset = 0,
   };
   ds->vb[0] = (struct draw_vb) {
      .bo = cmd->state_bo->bo,
      .offset = vb_off,
      .size = vb_size,
      .stride = stride,
   };
   const struct g4vk_draw draw = {
      .vertex_count = rect_count * 6,
      .instance_count = 1,
   };
   emit_draw(cmd, ds, &draw, NULL);
   g4vk_stat_cmd(cmd, internal_draws, 1);
}

void
genX(cmd_buffer_clear)(struct g4vk_cmd_buffer *cmd,
                       const struct g4vk_clear_params *c,
                       uint32_t rect_count, const VkRect2D *rects)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct g4vk_rendering *r = &cmd->state.rendering;

   if (vk_command_buffer_has_error(&cmd->vk) || rect_count == 0)
      return;

   uint32_t color_rts = 0;
   for (uint32_t i = 0; i < r->color_count; i++) {
      if ((c->color_rts & (1u << i)) && r->color[i].image != NULL)
         color_rts |= 1u << i;
   }
   const bool depth = (c->ds_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                      r->has_depth;
   const bool stencil = (c->ds_aspects & VK_IMAGE_ASPECT_STENCIL_BIT) &&
                        r->has_stencil;
   if (!color_rts && !depth && !stencil)
      return;

   uint8_t push[G4VK_MAX_PUSH_SIZE] = { 0 };
   memcpy(push, c->color.uint32, sizeof(c->color.uint32));

   const struct draw_stencil st = {
      .fail = VK_STENCIL_OP_REPLACE,
      .pass = VK_STENCIL_OP_REPLACE,
      .depth_fail = VK_STENCIL_OP_REPLACE,
      .compare = VK_COMPARE_OP_ALWAYS,
      .compare_mask = 0xff,
      .write_mask = 0xff,
      .reference = c->stencil & 0xff,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };

   /* The clear FS writes FS output 0, i.e. binding-table slot 0: one draw
    * per colour attachment, the first one also clearing depth/stencil.
    */
   /* Every view of the view mask, or every layer: a plain count, since
    * layer counts go up to maxFramebufferLayers (256) and a 32-bit layer
    * mask would wrap.
    */
   const uint32_t layer_end = r->view_mask ? util_last_bit(r->view_mask) :
                              MAX2(c->layer_count, 1);
   for (uint32_t l = 0; l < layer_end; l++) {
      if (r->view_mask && !(r->view_mask & BITFIELD_BIT(l)))
         continue;
      set_layer_offset(cmd, r->view_mask ? l : c->base_layer + l);
      uint32_t todo = color_rts;
      bool ds_todo = depth || stencil;
      do {
         const int rt = todo ? (int)u_bit_scan(&todo) : -1;
         /* A swizzled format: ISL channel swz[c] holds Vulkan channel c. */
         uint8_t rt_push[G4VK_MAX_PUSH_SIZE];
         memcpy(rt_push, push, sizeof(rt_push));
         const uint8_t *fswz = rt >= 0 ?
            g4vk_format_swizzle(r->color[rt].format) : NULL;
         if (fswz != NULL) {
            uint32_t v[4] = { 0, 0, 0, 0 };
            for (uint32_t ch = 0; ch < 4; ch++) {
               if (fswz[ch] < 4)
                  v[fswz[ch]] = c->color.uint32[ch];
            }
            memcpy(rt_push, v, sizeof(v));
         }
         struct draw_state ds = {
            .fs = device->clear.fs,
            .depth_test = ds_todo && depth,
            .depth_write = ds_todo && depth,
            .depth_compare = VK_COMPARE_OP_ALWAYS,
            .stencil_test = ds_todo && stencil,
            .front = st,
            .back = st,
            .rt_count = rt >= 0 ? 1 : 0,
            .rt_src = { rt },
            .write_mask = { rt >= 0 ? 0xf : 0 },
            .push = rt_push,
            .desc = &no_desc,
         };
         emit_rect_draw(cmd, &ds, rect_count, rects,
                        depth ? CLAMP(c->depth, 0.0f, 1.0f) : 0.0f);
         ds_todo = false;
      } while (todo);
   }
   set_layer_offset(cmd, 0);
}

/* ------------------------------------------------------------------------
 * Depth/stencil copies.  Depth surfaces are Y-tiled, which the BLT engine
 * cannot address on Gen4 (docs/research/07 D10), so genX_blt.c copies
 * through a linear integer temporary that these draws fill from, or write
 * into, the depth/stencil image with the sampler's txf (any tiling):
 * - read: temporary RT0 = (raw texel >> shift) & mask, which extracts the
 *   depth bits or the stencil byte of a packed D24S8 texel exactly;
 * - write: depth = (texel & mask) * scale, or the raw bits for D32_SFLOAT,
 *   through oDepth.  Stencil cannot be written from a Gen4 FS, so stencil
 *   uploads are refused by the caller.
 * ------------------------------------------------------------------------ */

/* SURFACE_STATE of one level/layer of @image seen as @format (same bpp). */
static uint32_t
copy_source_surface(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                    enum isl_format format, uint32_t level, uint32_t layer)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   uint32_t ss_off;
   void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                          isl_dev->ss.align, &ss_off);
   if (ss == NULL)
      return 0;
   struct isl_view view = {
      .format = format,
      .base_level = level,
      .levels = 1,
      .base_array_layer = layer,
      .array_len = 1,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = ISL_SURF_USAGE_TEXTURE_BIT,
   };
   /* A face of a cube-layout image: see fill_texture_surface. */
   struct isl_surf face;
   uint64_t offset_B = 0;
   uint32_t x_sa = 0, y_sa = 0;
   const bool is_face = face_image_surf(isl_dev, image, level, layer, &face,
                                        &offset_B, &x_sa, &y_sa);
   if (is_face) {
      if ((x_sa != 0 || y_sa != 0) && face.tiling == ISL_TILING_LINEAR) {
         refuse(cmd, "reading a face of a linear cube image");
         return 0;
      }
      view.base_level = 0;
      view.base_array_layer = 0;
   }
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &view,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return ss_off;
}

void
genX(cmd_buffer_resolve)(struct g4vk_cmd_buffer *cmd,
                         struct g4vk_image *src, VkFormat src_format,
                         uint32_t src_layer, VkOffset2D src_offset,
                         struct g4vk_image *dst, VkFormat dst_format,
                         uint32_t dst_level, uint32_t dst_layer,
                         VkRect2D dst_rect, bool sample_zero)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_rendering *r = &cmd->state.rendering;
   const enum isl_format fmt = g4vk_get_surface_format(src_format);
   if (fmt == ISL_FORMAT_UNSUPPORTED ||
       g4vk_get_surface_format(dst_format) == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "resolves of this format");
      return;
   }
   if (dst_rect.extent.width == 0 || dst_rect.extent.height == 0)
      return;

   /* The rendering to the source reaches memory, the sampler sees it:
    * MI_FLUSH does not invalidate the texture cache on the G45, so the
    * barrier sequence (genX_cmd_buffer.c) is used.
    */
   genX(cmd_buffer_emit_barrier)(cmd);
   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   struct g4vk_image phys;
   g4vk_image_physical_alias(src, &phys);
   const uint32_t ss = copy_source_surface(cmd, &phys, fmt, 0, src_layer);
   if (ss == 0)
      return;

   const VkExtent3D dext = vk_image_mip_level_extent(&dst->vk, dst_level);
   *r = (struct g4vk_rendering) {
      .active = true,
      .area = { { 0, 0 }, { dext.width, dext.height } },
      .width = dext.width,
      .height = dext.height,
      .color_count = 1,
      .color = { {
         .image = dst, .format = dst_format,
         .level = dst_level, .layer = dst_layer,
      } },
   };
   cmd->state.fb_emitted = false;

   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)(src_offset.x - dst_rect.offset.x),
      (uint32_t)(src_offset.y - dst_rect.offset.y),
      sample_zero,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.resolve_fs,
      .rt_count = 1,
      .rt_src = { 0 },
      .write_mask = { 0xf },
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &dst_rect, 0.0f);

   *r = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
   g4vk_emit_mi_flush(cmd, false);
}

void
genX(cmd_buffer_ds_read)(struct g4vk_cmd_buffer *cmd,
                         const struct g4vk_image *src, enum isl_format raw,
                         uint32_t level, uint32_t layer, VkOffset2D offset,
                         uint32_t mask, uint32_t shift,
                         struct g4vk_image *temp, VkFormat temp_format)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_rendering *r = &cmd->state.rendering;
   const uint32_t w = temp->surf.logical_level0_px.width;
   const uint32_t h = temp->surf.logical_level0_px.height;

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, src, raw, level, layer);
   if (ss == 0)
      return;

   *r = (struct g4vk_rendering) {
      .active = true,
      .area = { { 0, 0 }, { w, h } },
      .width = w,
      .height = h,
      .color_count = 1,
      .color = { { .image = temp, .format = temp_format } },
   };
   cmd->state.fb_emitted = false;

   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)offset.x, (uint32_t)offset.y, mask, shift,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.read_fs,
      .rt_count = 1,
      .rt_src = { 0 },
      .write_mask = { 0xf },
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &r->area, 0.0f);

   *r = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
}

/* The Drawing Rectangle Origin an internal depth/stencil write to @level /
 * @layer of @image needs (see emit_framebuffer): the face's intra-tile
 * position when it is not 8-pixel aligned, else 0.
 */
static void
ds_write_origin(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                uint32_t level, uint32_t layer, uint32_t *ox, uint32_t *oy)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct isl_surf face;
   uint64_t offset_B;
   uint32_t x_sa, y_sa;
   *ox = *oy = 0;
   if (face_image_surf(&device->physical->isl_dev, image, level, layer,
                       &face, &offset_B, &x_sa, &y_sa) &&
       (x_sa % 8 != 0 || y_sa % 8 != 0)) {
      *ox = x_sa;
      *oy = y_sa;
   }
}

void
genX(cmd_buffer_ds_write)(struct g4vk_cmd_buffer *cmd,
                          struct g4vk_image *dst, uint32_t level,
                          uint32_t layer, VkRect2D rect,
                          const struct g4vk_image *temp, enum isl_format raw,
                          uint32_t mask, float scale, bool bitcast)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_rendering *r = &cmd->state.rendering;

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, temp, raw, 0, 0);
   if (ss == 0)
      return;

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   *r = (struct g4vk_rendering) {
      .active = true,
      .area = { { 0, 0 }, { ext.width, ext.height } },
      .width = ext.width,
      .height = ext.height,
      .ds = {
         .image = dst, .format = dst->vk.format,
         .level = level, .layer = layer,
      },
      .has_depth = true,
      .origin_x = ox,
      .origin_y = oy,
   };
   cmd->state.fb_emitted = false;

   /* The FS fetches temp at gl_FragCoord + push[0..1]; gl_FragCoord
    * includes the drawing rectangle origin.
    */
   uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
      (uint32_t)-(rect.offset.x + (int32_t)ox),
      (uint32_t)-(rect.offset.y + (int32_t)oy), mask,
      fui(scale), bitcast,
   };
   const struct g4vk_descriptor_state no_desc = { 0 };
   struct draw_state ds = {
      .fs = device->copy.depth_fs,
      .depth_test = true,
      .depth_write = true,
      .depth_compare = VK_COMPARE_OP_ALWAYS,
      .push = (const uint8_t *)push32,
      .desc = &no_desc,
      .internal_tex_ss = ss,
   };
   emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);

   *r = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
}

void
genX(cmd_buffer_stencil_write)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_image *dst, uint32_t level,
                               uint32_t layer, VkRect2D rect,
                               const struct g4vk_image *temp)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_rendering *r = &cmd->state.rendering;

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   *r = (struct g4vk_rendering) {
      .active = true,
      .area = { { 0, 0 }, { ext.width, ext.height } },
      .width = ext.width,
      .height = ext.height,
      .ds = {
         .image = dst, .format = dst->vk.format,
         .level = level, .layer = layer,
      },
      .has_stencil = true,
      .origin_x = ox,
      .origin_y = oy,
   };
   cmd->state.fb_emitted = false;

   const struct g4vk_descriptor_state no_desc = { 0 };
   for (int bit = -1; bit < 8 && !vk_command_buffer_has_error(&cmd->vk);
        bit++) {
      if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
         break;
      const uint32_t ss = copy_source_surface(cmd, temp, ISL_FORMAT_R8_UINT,
                                              0, 0);
      if (ss == 0)
         break;
      /* Pass -1 clears the rect's stencil (no discard); pass b sets bit b
       * where the texel has it.
       */
      const struct draw_stencil st = {
         .fail = VK_STENCIL_OP_REPLACE,
         .pass = VK_STENCIL_OP_REPLACE,
         .depth_fail = VK_STENCIL_OP_REPLACE,
         .compare = VK_COMPARE_OP_ALWAYS,
         .compare_mask = 0xff,
         .write_mask = bit < 0 ? 0xff : 1u << bit,
         .reference = bit < 0 ? 0 : 0xff,
      };
      uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = {
         (uint32_t)-(rect.offset.x + (int32_t)ox),
         (uint32_t)-(rect.offset.y + (int32_t)oy),
         bit < 0 ? 0 : 1u << bit,
      };
      struct draw_state ds = {
         .fs = bit < 0 ? device->empty_fs : device->copy.stencil_fs,
         .stencil_test = true,
         .front = st,
         .back = st,
         .push = (const uint8_t *)push32,
         .desc = &no_desc,
         .internal_tex_ss = bit < 0 ? 0 : ss,
      };
      emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);
   }

   *r = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
}

/* SURFACE_STATE of one level and layer (or 3D slice @z) of @image for the
 * blit FS: a 3D slice is a single-image 2D surface at its tile with X/Y
 * Offset (as face_image_surf; isl GFX4_3D layout).
 */
static uint32_t
blit_source_surface(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
                    enum isl_format format, uint32_t level, uint32_t layer,
                    uint32_t z)
{
   if (image->vk.image_type != VK_IMAGE_TYPE_3D)
      return copy_source_surface(cmd, image, format, level, layer);

   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   struct isl_surf slice;
   uint64_t offset_B;
   uint32_t x_sa, y_sa;
   isl_surf_get_image_surf(isl_dev, &image->surf, level, 0, z, &slice,
                           &offset_B, &x_sa, &y_sa, NULL);
   if ((x_sa != 0 || y_sa != 0) && slice.tiling == ISL_TILING_LINEAR) {
      refuse(cmd, "blitting from a slice of a linear 3D image");
      return 0;
   }
   uint32_t ss_off;
   void *ss = g4vk_cmd_buffer_state_alloc(cmd, isl_dev->ss.size,
                                          isl_dev->ss.align, &ss_off);
   if (ss == NULL)
      return 0;
   const struct isl_view view = {
      .format = format,
      .base_level = 0,
      .levels = 1,
      .base_array_layer = 0,
      .array_len = 1,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = ISL_SURF_USAGE_TEXTURE_BIT,
   };
   const uint64_t address =
      g4vk_cmd_buffer_reloc(cmd, (char *)ss + isl_dev->ss.addr_offset,
                            image->bo, image->offset + offset_B, false);
   isl_surf_fill_state(isl_dev, ss,
                       .surf = &slice,
                       .view = &view,
                       .address = address,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return ss_off;
}

/* @src_vk / @dst_vk: the formats the images are sampled and rendered as
 * (raw same-size UINT formats for copies).
 */
static void
blit_image(struct g4vk_cmd_buffer *cmd, struct g4vk_image *src,
           VkFormat src_vk, struct g4vk_image *dst, VkFormat dst_vk,
           const VkImageBlit2 *region, VkFilter filter)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_rendering *r = &cmd->state.rendering;
   const VkImageSubresourceLayers *ssub = &region->srcSubresource;
   const VkImageSubresourceLayers *dsub = &region->dstSubresource;

   if (ssub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       dsub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT) {
      /* No depth/stencil format has BLIT_DST (g4vk_formats.c). */
      refuse(cmd, "a depth/stencil blit");
      return;
   }
   if (src->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT) {
      refuse(cmd, "a multisampled blit");
      return;
   }
   const enum isl_format src_fmt = g4vk_get_surface_format(src_vk);
   const enum isl_format dst_fmt = g4vk_get_surface_format(dst_vk);
   if (src_fmt == ISL_FORMAT_UNSUPPORTED || dst_fmt == ISL_FORMAT_UNSUPPORTED) {
      refuse(cmd, "blits of this format");
      return;
   }
   const enum g4vk_blit_kind kind =
      vk_format_is_sint(dst_vk) ? G4VK_BLIT_SINT :
      vk_format_is_uint(dst_vk) ? G4VK_BLIT_UINT : G4VK_BLIT_FLOAT;

   const VkOffset3D *so = region->srcOffsets, *dof = region->dstOffsets;
   const VkExtent3D sext = vk_image_mip_level_extent(&src->vk, ssub->mipLevel);
   const VkExtent3D dext = vk_image_mip_level_extent(&dst->vk, dsub->mipLevel);

   /* The destination box, in pixels; the source coordinate of a pixel
    * centre is a linear function of it, which can mirror.
    */
   const int32_t dx0 = MIN2(dof[0].x, dof[1].x), dx1 = MAX2(dof[0].x, dof[1].x);
   const int32_t dy0 = MIN2(dof[0].y, dof[1].y), dy1 = MAX2(dof[0].y, dof[1].y);
   const int32_t dz0 = MIN2(dof[0].z, dof[1].z), dz1 = MAX2(dof[0].z, dof[1].z);
   if (dx1 <= dx0 || dy1 <= dy0)
      return;
   const float sx = (float)(so[1].x - so[0].x) / (float)(dof[1].x - dof[0].x);
   const float sy = (float)(so[1].y - so[0].y) / (float)(dof[1].y - dof[0].y);
   const float push_f[4] = {
      sx / sext.width, sy / sext.height,
      (so[0].x - dof[0].x * sx) / sext.width,
      (so[0].y - dof[0].y * sy) / sext.height,
   };

   const bool src_3d = src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_3d = dst->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t count = dst_3d ? (uint32_t)(dz1 - dz0) :
      vk_image_subresource_layer_count(&dst->vk, dsub);
   const float sz = dst_3d && dof[1].z != dof[0].z ?
      (float)(so[1].z - so[0].z) / (float)(dof[1].z - dof[0].z) : 0.0f;

   /* Earlier transfers and rendering reach memory first, and the texture
    * cache is invalidated (barrier sequence, genX_cmd_buffer.c).
    */
   genX(cmd_buffer_emit_barrier)(cmd);

   for (uint32_t i = 0; i < count && !vk_command_buffer_has_error(&cmd->vk);
        i++) {
      uint32_t src_layer = 0, src_z = 0, src_z2 = 0, dst_layer = 0;
      float weight = 0.0f;
      bool two = false;
      if (dst_3d) {
         const int32_t z = dz0 + (int32_t)i;
         dst_layer = z;
         const float szf = so[0].z + (z + 0.5f - dof[0].z) * sz;
         if (src_3d && filter == VK_FILTER_LINEAR && kind == G4VK_BLIT_FLOAT) {
            /* Linear in Z: the two slices around the centre. */
            const float t = szf - 0.5f;
            const int32_t z0 = (int32_t)floorf(t);
            weight = t - z0;
            src_z = CLAMP(z0, 0, (int32_t)sext.depth - 1);
            src_z2 = CLAMP(z0 + 1, 0, (int32_t)sext.depth - 1);
            two = true;
         } else {
            /* Nearest source slice of this slice's centre. */
            src_z = CLAMP((int32_t)floorf(szf), 0, (int32_t)sext.depth - 1);
         }
      } else {
         dst_layer = dsub->baseArrayLayer + i;
      }
      if (!dst_3d && src_3d) {
         src_z = CLAMP(so[0].z + (int32_t)i, 0, (int32_t)sext.depth - 1);
      } else if (!src_3d) {
         src_layer = ssub->baseArrayLayer + (dst_3d ? 0 : i);
      }

      if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
         return;
      const uint32_t ss = blit_source_surface(cmd, src, src_fmt,
                                              ssub->mipLevel, src_layer,
                                              src_z);
      if (ss == 0)
         return;
      const uint32_t ss2 = two ?
         blit_source_surface(cmd, src, src_fmt, ssub->mipLevel, 0, src_z2) :
         0;
      if (two && ss2 == 0)
         return;

      *r = (struct g4vk_rendering) {
         .active = true,
         .area = { { 0, 0 }, { dext.width, dext.height } },
         .width = dext.width,
         .height = dext.height,
         .color_count = 1,
         .color = { {
            .image = dst, .format = dst_vk,
            .level = dsub->mipLevel, .layer = dst_layer,
         } },
      };
      cmd->state.fb_emitted = false;

      uint32_t push32[G4VK_MAX_PUSH_SIZE / 4] = { 0 };
      memcpy(push32, push_f, sizeof(push_f));
      push32[4] = fui(weight);
      const struct g4vk_descriptor_state no_desc = { 0 };
      const uint8_t *fswz = g4vk_format_swizzle(src_vk);
      const uint16_t key_swz = fswz == NULL ? 0 :
         0x8000 | fswz[0] | fswz[1] << 3 | fswz[2] << 6 | fswz[3] << 9;
      struct draw_state ds = {
         .internal_swizzle = key_swz,
         .fs = two ? device->copy.blit_3d_fs : device->copy.blit_fs[kind],
         .internal_tex_ss2 = ss2,
         .rt_count = 1,
         .rt_src = { 0 },
         .write_mask = { 0xf },
         .push = (const uint8_t *)push32,
         .desc = &no_desc,
         .internal_tex_ss = ss,
         .internal_linear = filter == VK_FILTER_LINEAR,
      };
      const VkRect2D rect = {
         { dx0, dy0 }, { (uint32_t)(dx1 - dx0), (uint32_t)(dy1 - dy0) },
      };
      emit_rect_draw(cmd, &ds, 1, &rect, 0.0f);
   }

   *r = (struct g4vk_rendering) { 0 };
   cmd->state.fb_emitted = false;
   /* Render cache to memory for what reads the destination next. */
   g4vk_emit_mi_flush(cmd, false);
}

void
genX(cmd_buffer_blit_image)(struct g4vk_cmd_buffer *cmd,
                            struct g4vk_image *src, struct g4vk_image *dst,
                            const VkImageBlit2 *region, VkFilter filter)
{
   blit_image(cmd, src, src->vk.format, dst, dst->vk.format, region, filter);
}

/* A same-size UINT format of @bpb bits for draw-based raw copies. */
static VkFormat
raw_copy_format(uint32_t bpb)
{
   switch (bpb) {
   case 8:   return VK_FORMAT_R8_UINT;
   case 16:  return VK_FORMAT_R16_UINT;
   case 32:  return VK_FORMAT_R32_UINT;
   case 64:  return VK_FORMAT_R32G32_UINT;
   case 128: return VK_FORMAT_R32G32B32A32_UINT;
   default:  return VK_FORMAT_UNDEFINED;
   }
}

bool
genX(cmd_buffer_copy_image_draw)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_image *src,
                                 struct g4vk_image *dst,
                                 const VkImageCopy2 *region)
{
   const struct isl_format_layout *sl = isl_format_get_layout(src->surf.format);
   const struct isl_format_layout *dl = isl_format_get_layout(dst->surf.format);
   const VkFormat raw = raw_copy_format(sl->bpb);
   if (sl->bw != 1 || sl->bh != 1 || dl->bw != 1 || dl->bh != 1 ||
       sl->bpb != dl->bpb || raw == VK_FORMAT_UNDEFINED)
      return false;

   const VkExtent3D e = region->extent;
   const bool src_3d = src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_3d = dst->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t slices = src_3d || dst_3d ? e.depth :
      vk_image_subresource_layer_count(&src->vk, &region->srcSubresource);
   /* One 1:1 nearest blit per slice (copies may pair 2D layers with 3D
    * slices, which a single blit region cannot).
    */
   for (uint32_t i = 0; i < slices; i++) {
      VkImageBlit2 b = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
         .srcSubresource = region->srcSubresource,
         .dstSubresource = region->dstSubresource,
      };
      b.srcSubresource.layerCount = 1;
      b.dstSubresource.layerCount = 1;
      const int32_t sz = src_3d ? region->srcOffset.z + i : 0;
      const int32_t dz = dst_3d ? region->dstOffset.z + i : 0;
      if (!src_3d)
         b.srcSubresource.baseArrayLayer += i;
      if (!dst_3d)
         b.dstSubresource.baseArrayLayer += i;
      b.srcOffsets[0] = (VkOffset3D) { region->srcOffset.x,
                                       region->srcOffset.y, sz };
      b.srcOffsets[1] = (VkOffset3D) { region->srcOffset.x + e.width,
                                       region->srcOffset.y + e.height,
                                       sz + 1 };
      b.dstOffsets[0] = (VkOffset3D) { region->dstOffset.x,
                                       region->dstOffset.y, dz };
      b.dstOffsets[1] = (VkOffset3D) { region->dstOffset.x + e.width,
                                       region->dstOffset.y + e.height,
                                       dz + 1 };
      blit_image(cmd, src, raw, dst, raw, &b, VK_FILTER_NEAREST);
      if (vk_command_buffer_has_error(&cmd->vk))
         break;
   }
   return true;
}
