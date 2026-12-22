/* Copyright © 2026 g4vk contributors
 * Copyright © 2017 Intel Corporation
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_state.c; hasvk genX_pipeline.c.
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
 * Everything a draw depends on is in the same execbuf as that draw: the
 * unit states (VS, GS, CLIP, SF, WM, CC), viewports, binding tables,
 * surface and sampler state, CURBE and the draw-parameter vertex buffer are
 * written into the state BO and pointed at by 3DSTATE_PIPELINED_POINTERS /
 * 3DSTATE_BINDING_TABLE_POINTERS, followed by URB_FENCE, CS_URB_STATE and
 * CONSTANT_BUFFER (docs/research/07 A3/E3: CONSTANT_BUFFER after every
 * URB_FENCE and in every batch).  What equals the previous draw's copy is
 * not written or emitted again (the draw state cache, struct
 * g4vk_gfx_emitted; G4VK_DEBUG=nostatecache turns it off).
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
 *
 * The programs of a draw are looked up in genX_draw_programs.c, its binding
 * tables, surface and sampler state are packed in genX_draw_bindings.c;
 * genX_draw.h has what the three share. */

#include "genX_draw.h"

/* Uses GFX_VER: after gen_macros.h. */
#include "common/intel_guardband.h"
#include "util/log.h"
#include "vk_command_pool.h"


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

/* ------------------------------------------------------------------------
 * URB and CURBE layout (crocus_calculate_urb_fence, calculate_curbe_offsets)
 * ------------------------------------------------------------------------ */

static const struct {
   uint32_t min_nr_entries;
   uint32_t preferred_nr_entries;
   uint32_t min_entry_size;
   uint32_t max_entry_size;
} urb_limits[URB_CS + 1] = {
   /* VS and CLIP (their entries are VUEs): the URB Entry Allocation Size
    * field of VS_STATE / CLIP_STATE takes [1,32] (PRM G45 Vol 2, VS_STATE
    * p.119, CLIP_STATE p.168; i965's table says 5, the 3-slot Gen4 header
    * and the 17 slots GL 2.1 can write).  g4vk's largest VUE is 22 slots,
    * 6 units: 16 generic outputs, gl_ClipDistance (2 slots), the edge
    * flag of polygon modes LINE/POINT and the header.  Between the
    * gap-rest round and the gap-rest2 round the limit was 5 again: elk's
    * CLIP kernel for such a VUE with 8 user planes needed more than the
    * 128 GRFs of CLIP_STATE's 3-bit GRF Register Count (hw-int9, g4bench
    * geom vue6: 12 blocks, 13 with polygon mode LINE).  Since gap-rest2 the
    * FS clips by discard when the kernel would not fit
    * (genX_draw_programs.c), and compute_layouts still refuses any kernel
    * above 128 GRFs.
    */
   { 16, 32, 1, 32 },  /* vs */
   {  4,  8, 1, 5 },   /* gs (no GS entries, see compute_urb_layout) */
   {  5, 10, 1, 32 },  /* clp */
   /* SF: up to the 5-bit URB Entry Allocation Size field (gen45.xml
    * SF_STATE).  i965's table says 12, which crocus does not enforce
    * either; elk asks for 16 with 15 vec4 varyings (nr_setup_regs * 2,
    * dEQP-VK.pipeline.monolithic.max_varyings.*, maxVertexOutputComponents
    * 64).
    */
   {  1,  8, 1, 32 },  /* sf */
   {  1,  4, 1, 32 },  /* cs */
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

/* G4VK_DEBUG=nourbopt: crocus_calculate_urb_fence's table for every draw,
 * the layout before the geometry round.
 */
static bool
compute_urb_layout_crocus(struct urb_layout *l)
{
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
   l->constrained = true;
   return urb_layout_fits(l);
}

/* The partition (PRM G45 Vol 2 s.2.7.6-2.7.7 "URB Entry Management" and
 * "Thread Initiation Management", PDF pp.52-57; field ranges in VS_STATE
 * p.120, GS_STATE p.132, CLIP_STATE p.168, SF_STATE p.228):
 * - GS: 0 entries.  The GS unit is disabled (PIPELINED_POINTERS GS Enable
 *   0), its entries are "Only required if GS stage is ENABLED" and
 *   "ignored" otherwise, and "if a stage does not require any URB
 *   allocation, its fence value should be set equal to the fence value of
 *   the preceding stage".  crocus reserves 8 whenever it could run its
 *   fixed-function GS (quads, line loops), which no Vulkan topology needs.
 *   SNA's Gen4 render path runs with GS 0 (research-techniques.md s.4.7).
 * - VS: 64 entries when they fit (the maximum of [8, 12, 16, 32, 64] on
 *   CTG-B+), else 32, as crocus; 2 vertices per thread, so 32 threads.
 * - CLIP: 10 entries, 2 threads, as crocus (two threads need an even count;
 *   each holds the 3-5 handles of a strip or fan object, s.2.7.7.2).
 * - CS: 4 entries, as crocus.
 * - SF: every row left, up to 64 entries ("Range [1,64]").  crocus keeps 8,
 *   which caps the SF unit at 8 setup threads of the 24 the field allows
 *   ("a larger number of possibly-concurrent threads will better ensure the
 *   GENX cores are fully utilized", s.2.7.7.2); one entry holds the result
 *   of one setup thread until the WM has rasterised the object.  At least 8
 *   (crocus) with 64 VS entries, else the VS gets 32.
 * - Last, the minimum crocus falls back to (GS 0 instead of 4).
 * Constrained: fewer than 64 VS or 24 SF entries.
 *
 * Hysteresis (crocus_calculate_urb_fence; PRM s.2.7.6: "One possible reason
 * for allocating more space than required in a fenced URB region is to
 * allow for some expansion/contraction of URB entries within that region
 * without requiring reprogramming of adjacent regions"): a layout @prev
 * that is not constrained is kept while every entry size fits in it, so
 * pipelines with smaller VUEs, setup entries or CURBEs than the last one
 * do not re-fence.  Threads read and write less than the allocation size
 * (s.2.7.6), and CONSTANT_BUFFER's length is the CURBE's, not the entry's.
 * The result for an equal @prev is @prev itself, so checkdirty's rebuild
 * with the layout in force as @prev reproduces it.  @prev is the last
 * layout of the command buffer's application draws (G_PROG, "Dirty
 * tracking"); it survives a reset, which changes only which of the layouts
 * that fit is used.
 */
static bool
compute_urb_layout(const struct intel_device_info *devinfo, uint32_t vsize,
                   uint32_t sfsize, uint32_t csize,
                   const struct urb_layout *prev, struct urb_layout *l)
{
   const struct urb_layout want = {
      .vsize = MAX2(vsize, urb_limits[URB_VS].min_entry_size),
      .sfsize = MAX2(sfsize, urb_limits[URB_SF].min_entry_size),
      .csize = MAX2(csize, urb_limits[URB_CS].min_entry_size),
      .size = devinfo->urb.size,
   };
   if (want.vsize > urb_limits[URB_VS].max_entry_size ||
       want.sfsize > urb_limits[URB_SF].max_entry_size ||
       want.csize > urb_limits[URB_CS].max_entry_size)
      return false;

   *l = want;
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOURBOPT))
      return compute_urb_layout_crocus(l);

   if (prev != NULL && prev->size == want.size &&
       (prev->constrained ?
        prev->vsize == want.vsize && prev->sfsize == want.sfsize &&
        prev->csize == want.csize :
        prev->vsize >= want.vsize && prev->sfsize >= want.sfsize &&
        prev->csize >= want.csize)) {
      *l = *prev;
      return true;
   }

   static const struct {
      uint32_t vs, clip, cs, min_sf;
   } tries[] = {
      { 64, 10, 4, 8 },
      { 32, 10, 4, 8 },
      { 16,  5, 1, 1 },
   };
   for (uint32_t i = 0; i < ARRAY_SIZE(tries); i++) {
      const uint32_t fixed = (tries[i].vs + tries[i].clip) * l->vsize +
                             tries[i].cs * l->csize;
      if (fixed + tries[i].min_sf * l->sfsize > l->size)
         continue;
      l->nr[URB_VS] = tries[i].vs;
      l->nr[URB_GS] = 0;
      l->nr[URB_CLP] = tries[i].clip;
      l->nr[URB_CS] = tries[i].cs;
      l->nr[URB_SF] = MIN2((l->size - fixed) / l->sfsize, 64);
      l->constrained = l->nr[URB_VS] < 64 || l->nr[URB_SF] < 24;
      const bool fits = urb_layout_fits(l);
      assert(fits);
      return fits;
   }
   return false;
}

/* CURBE in 512-bit units (16 dwords): FS parameters, the CLIP kernel's
 * plane equations, VS parameters.  The pre-gen6 VS reads at least one
 * register "or the GPU would hang" (elk_vec4.cpp, crocus
 * calculate_curbe_offsets).  The total is limited to 32 units (CS_URB_STATE,
 * docs/research/07 C14); elk keeps FS <= 16 and VS <= 32 registers.
 */
#define CLIP_PLANE_COUNT 14  /* 6 fixed + 8 user planes */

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
   g4vk_cmd_buffer_invalidate_gfx(cmd);
   g4vk_stat_cmd(cmd, emit_render_context, 1);
}

void
genX(cmd_buffer_ensure_render_context)(struct g4vk_cmd_buffer *cmd)
{
   if (!cmd->state.render_ready)
      emit_render_context(cmd);
}

/* @flush: draws may have run since the last MI_FLUSH with State/Instruction
 * Cache Invalidate (a state BO switch inside a segment).
 */
static void
emit_state_base_address(struct g4vk_cmd_buffer *cmd, bool flush)
{
   /* G45 PRM Vol. 1a STATE_BASE_ADDRESS: "MI_FLUSH command with ISC
    * invalidate bit set should always be programmed prior to
    * STATE_BASE_ADDRESS command".  The units read indirect state through
    * the instruction/state cache; the new state BO puts other state at the
    * offsets the old one used.
    */
   if (flush)
      g4vk_emit_mi_flush(cmd, true);
   const bool after_context = !flush;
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
   /* The sampler caches binding-table entries and SURFACE_STATEs by their
    * offset from Surface State Base Address, and STATE_BASE_ADDRESS does
    * not drop them (crocus flush_after_state_base_change: the texture
    * cache invalidate is what works).  A state BO switch inside a segment
    * puts new surfaces at offsets the old BO used: without the invalidate
    * a draw sampled the texture of the surface that sat at the same
    * offset in the previous state BO (measured, g4bench draws all with
    * G4B_SETS=4 and the binding cache, whose surfaces stay at low offsets
    * and stay cached).  Only after PIPELINE_SELECT, which
    * emit_render_context has emitted before any of this.
    * Left out right after the render context's own texture cache
    * invalidate (perf-frame2; the xsbatexinv experiment before): nothing
    * has sampled since, so the caches hold nothing to drop.
    * G4VK_DEBUG=noflushtrim emits it.
    */
   if (after_context && g4vk_flush_trim(G4VK_DEBUG_XSBATEXINV))
      g4vk_stat_cmd(cmd, flushes_trimmed, 1);
   else
      g4vk_emit_texture_cache_invalidate(cmd);
   cmd->state.sba_valid = true;
   /* A2: PIPELINED_POINTERS and BINDING_TABLE_POINTERS follow every
    * STATE_BASE_ADDRESS.  Every place that clears sba_valid invalidates
    * already; this keeps the rule independent of them.
    */
   g4vk_cmd_buffer_invalidate_gfx(cmd);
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

/* The layer-0 temporary that @layer (attachment layer plus layer offset) of
 * the depth attachment is redirected to, or NULL.
 */
static struct g4vk_image *
ds_redirect_temp(const struct g4vk_rendering *r, uint32_t layer)
{
   for (uint32_t i = 0; i < r->ds_redirect_count; i++) {
      if (r->ds_redirect[i].layer == layer)
         return r->ds_redirect[i].temp;
   }
   return NULL;
}

/* 3DSTATE_DEPTH_BUFFER (through isl, which uses the 6-dword gfx5 layout
 * G4X shares, isl_priv.h) and 3DSTATE_DRAWING_RECTANGLE, once per render
 * pass.  Both are non-pipelined; the render cache is flushed first so a
 * depth buffer change never overlaps rendering to the previous one.
 */
static void
emit_framebuffer(struct g4vk_cmd_buffer *cmd, bool after_context)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct isl_device *isl_dev = &device->physical->isl_dev;
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* Left out when the render context was emitted in the same prologue
    * (@after_context; perf-frame2, the xfbflush experiment before): nothing
    * has rendered since its MI_FLUSH, so the render cache holds nothing of
    * another depth buffer or drawing rectangle.  G4VK_DEBUG=noflushtrim
    * emits it.
    */
   if (after_context && g4vk_flush_trim(G4VK_DEBUG_XFBFLUSH))
      g4vk_stat_cmd(cmd, flushes_trimmed, 1);
   else
      g4vk_emit_mi_flush(cmd, false);

   if (r->ds.image != NULL) {
      struct g4vk_image *image = r->ds.image;
      uint32_t level = r->ds.level, layer = r->ds.layer + r->layer_offset;
      /* A layer redirected to its layer-0 temporary (computed depth into a
       * layer or level other than 0, ds_redirect_begin).
       */
      struct g4vk_image *temp = ds_redirect_temp(r, layer);
      if (temp != NULL) {
         image = temp;
         level = 0;
         layer = 0;
      }
      uint32_t *dw = g4vk_cmd_buffer_emit_dwords(cmd, isl_dev->ds.size / 4);
      if (dw == NULL)
         return;
      struct isl_view view = {
         .format = image->surf.format,
         .base_level = level,
         .levels = 1,
         .base_array_layer = layer,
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
   /* Conservative, not a documented rule: after the MI_FLUSH and the
    * non-pipelined depth buffer and drawing rectangle the next draw emits
    * every group again.  Once per render pass (and per view and internal
    * draw), and the viewports and units change with the framebuffer size
    * anyway.
    */
   g4vk_cmd_buffer_invalidate_gfx(cmd);
   g4vk_stat_cmd(cmd, emit_fb, 1);
}

static uint32_t
scratch_encoding(const struct g4vk_variant *v)
{
   return v->scratch_bo != NULL ? util_logbase2(v->scratch_per_thread) - 10 : 0;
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

/* System values the VS reads through vertex elements. */
static bool
vs_needs_sgvs(const struct elk_vs_prog_data *vs_pd)
{
   return vs_pd->uses_vertexid || vs_pd->uses_instanceid ||
          vs_pd->uses_firstvertex || vs_pd->uses_baseinstance;
}

static bool
vs_needs_draw_params(const struct elk_vs_prog_data *vs_pd)
{
   return vs_pd->uses_firstvertex || vs_pd->uses_baseinstance;
}

static bool
vs_needs_derived(const struct elk_vs_prog_data *vs_pd)
{
   return vs_pd->uses_drawid || vs_pd->uses_is_indexed_draw;
}

/* A 4-sample rendering runs at twice the size: everything in pixels is
 * scaled (the depth-bias slope too: a physical pixel is half a logical
 * one).  Returns @ds, or @scaled holding the scaled copy.
 */
static const struct draw_state *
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

/* @prev: the URB layout in force for the hysteresis (compute_urb_layout),
 * or NULL.
 */
static bool
compute_layouts(struct g4vk_cmd_buffer *cmd, const struct draw_programs *p,
                const struct urb_layout *prev, struct urb_layout *urb,
                struct curbe_layout *curbe)
{
   const struct intel_device_info *devinfo =
      &g4vk_cmd_buffer_device(cmd)->physical->info;

   compute_curbe_layout(p->vs_pd, p->fs_pd, p->clip_pd, curbe);
   if (curbe->total > 32 ||
       !compute_urb_layout(devinfo, p->vs_pd->base.urb_entry_size,
                           p->sf_pd->urb_entry_size, curbe->total, prev,
                           urb)) {
      mesa_loge("g4vk: URB: VS entry %u, SF entry %u, CURBE %u units",
                p->vs_pd->base.urb_entry_size, p->sf_pd->urb_entry_size,
                curbe->total);
      refuse(cmd, "the VUE or the constants do not fit in the URB");
      return false;
   }
   /* The GRF Register Count of VS_STATE, CLIP_STATE and SF_STATE is 3 bits
    * of 16-register blocks: at most 128 GRFs.  elk's Gen4 CLIP and SF
    * kernels for a VUE of 20 or more slots with user clip distances need
    * more (on the X200s 15 generic outputs and 8 clip distances gave 12
    * blocks, open item 20); the field would wrap.
    */
   if (p->vs_pd->base.total_grf > 128 || p->clip_pd->total_grf > 128 ||
       p->sf_pd->total_grf > 128) {
      mesa_loge("g4vk: GRFs: VS %u, CLIP %u, SF %u",
                p->vs_pd->base.total_grf, p->clip_pd->total_grf,
                p->sf_pd->total_grf);
      refuse(cmd, "a CLIP or SF kernel needs more than 128 registers");
      return false;
   }
   return true;
}

/* All indirect state of this draw goes into one state BO, including the
 * per-draw parameters of a multi-draw: 16 bytes at 16-byte alignment per
 * command, only when the VS reads draw parameters (else none are
 * allocated; see emit_indirect_primitives).
 */
static bool
reserve_draw_state(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                   const struct draw_programs *p,
                   const struct curbe_layout *curbe,
                   const struct draw_indirect *ind)
{
   const uint32_t ind_params_bytes =
      ind != NULL && (vs_needs_draw_params(p->vs_pd) ||
                      vs_needs_derived(p->vs_pd)) ?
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
                       curbe->total);
   return g4vk_cmd_buffer_state_reserve(cmd, MAX2(state_bytes,
                                                  (uint32_t)DRAW_STATE_BYTES) +
                                        ind_params_bytes);
}

/* The per-command-buffer, per-state-BO and per-rendering state, when it is
 * not in the batch yet.
 */
static void
emit_draw_prologue(struct g4vk_cmd_buffer *cmd)
{
   /* emit_render_context ends with nothing drawn since its MI_FLUSH. */
   const bool flushed = !cmd->state.render_ready;
   if (!cmd->state.render_ready)
      emit_render_context(cmd);
   if (!cmd->state.sba_valid)
      emit_state_base_address(cmd, !flushed);
   if (!cmd->state.fb_emitted)
      emit_framebuffer(cmd, flushed);
}

/* ------------------------------------------------------------------------
 * Draw state cache (struct g4vk_gfx_emitted, design: pack, compare,
 * commit).  Indirect state is packed into cmd->pack.scratch, its address
 * dwords' relocations pending, and compared with the last committed copy:
 * bytes, and the relocation targets, deltas and places (bytes alone are
 * not enough: two kernel BOs never submitted both have presumed offset 0,
 * so two different programs can pack to the same dwords).  Equal and still
 * valid: the copy's offset is used again and the pending relocations are
 * dropped.  Otherwise the packed bytes go to a new offset, never over the
 * old copy (Gen4 units may still be reading it).
 *
 * The emitted copies and the commands referring to them are valid only
 * within one execbuf and one state BO: g4vk_cmd_buffer_invalidate_gfx()
 * runs at reset, at every split, at every state BO switch, in
 * emit_render_context, emit_state_base_address and emit_framebuffer.  A
 * skipped command relies on the earlier one in the same execbuf, whose
 * relocations the kernel applies to that execbuf like any other; objects
 * do not move during an execbuf.
 * ------------------------------------------------------------------------ */

static bool
packed_equal(const struct g4vk_packed *a, const struct g4vk_packed *b)
{
   if (a->ndw != b->ndw || a->nreloc != b->nreloc ||
       memcmp(a->dw, b->dw, a->ndw * 4) != 0)
      return false;
   for (uint32_t i = 0; i < a->nreloc; i++) {
      if (a->target[i] != b->target[i] || a->delta[i] != b->delta[i] ||
          a->reloc_dw[i] != b->reloc_dw[i])
         return false;
   }
   return true;
}

/* checkdirty's compare: as packed_equal, but each address dword relative
 * to the presumed offset it was packed with.  A target can get a new
 * presumed offset between the draw that packed a copy and a later draw
 * that keeps it (another submission placed or moved the object while this
 * command buffer was being recorded, e.g. a pipeline's kernel used by
 * another thread).  The copy kept is still right: its relocation records
 * the address its dword holds, so the submission relocates it
 * (g4vk_queue.c, NO_RELOC only when every presumed value is current).
 */
static bool
packed_equal_placed(const struct g4vk_packed *a, const struct g4vk_packed *b)
{
   if (a->ndw != b->ndw || a->nreloc != b->nreloc)
      return false;
   uint32_t da[G4VK_PACKED_MAX_DWORDS], db[G4VK_PACKED_MAX_DWORDS];
   memcpy(da, a->dw, a->ndw * 4);
   memcpy(db, b->dw, b->ndw * 4);
   for (uint32_t i = 0; i < a->nreloc; i++) {
      if (a->target[i] != b->target[i] || a->delta[i] != b->delta[i] ||
          a->reloc_dw[i] != b->reloc_dw[i])
         return false;
      const uint32_t k = a->reloc_dw[i] & 0x7f;
      if (k >= a->ndw)
         return false;
      da[k] -= a->presumed[i];
      db[k] -= b->presumed[i];
   }
   return memcmp(da, db, a->ndw * 4) == 0;
}

/* G4VK_DEBUG=checkdirty (check_draw, "Dirty tracking" below): a group of
 * the draw just recorded is not what the inputs in force give.
 */
static void ATTRIBUTE_NOINLINE
dirty_check_failed(const char *group)
{
   mesa_loge("g4vk: checkdirty: %s differs from what the state in force "
             "gives: a missing dirty bit (genX_draw.c \"Dirty tracking\")",
             group);
   abort();
}

/* The name of the emitted copy @last (checkdirty's message). */
static const char *
packed_name(const struct g4vk_cmd_buffer *cmd, const struct g4vk_packed *last)
{
   static const char *const vp[] = { "SF_VIEWPORT", "CLIP_VIEWPORT",
                                     "CC_VIEWPORT" };
   static const char *const unit[] = { "VS_STATE", "GS_STATE", "CLIP_STATE",
                                       "SF_STATE", "WM_STATE",
                                       "COLOR_CALC_STATE" };
   const struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   if (last >= e->vp && last < e->vp + ARRAY_SIZE(e->vp))
      return vp[last - e->vp];
   if (last >= e->unit && last < e->unit + ARRAY_SIZE(e->unit))
      return unit[last - e->unit];
   return "packed state";
}

/* Before packing into cmd->pack.scratch: nothing may be pending there. */
static void *
pack_scratch(struct g4vk_cmd_buffer *cmd)
{
   if (cmd->pack.reloc_count != 0) {
      /* A driver bug: relocations of something never committed. */
      g4vk_cmd_invalid(cmd);
      g4vk_cmd_buffer_pack_reset(cmd);
   }
   return cmd->pack.scratch;
}

/* @ndw dwords just packed at pack_scratch(), with their pending
 * relocations: the copy in @last at *@last_off again if equal and @valid,
 * else committed to the current state BO at @alignment and remembered in
 * @last.  *@offset receives the offset used.  Returns whether it was
 * committed.
 */
static bool
pack_commit(struct g4vk_cmd_buffer *cmd, bool valid, uint32_t ndw,
            uint32_t alignment, struct g4vk_packed *last, uint32_t *last_off,
            uint32_t *offset)
{
   struct g4vk_packed cur;
   memset(&cur, 0, sizeof(cur));
   const uint32_t nreloc = cmd->pack.reloc_count;
   const bool cacheable = ndw <= G4VK_PACKED_MAX_DWORDS &&
                          nreloc <= G4VK_PACKED_MAX_RELOCS;
   if (cacheable) {
      cur.ndw = ndw;
      cur.nreloc = nreloc;
      memcpy(cur.dw, cmd->pack.scratch, ndw * 4);
      for (uint32_t i = 0; i < nreloc; i++) {
         const struct g4vk_reloc *r = &cmd->pack.relocs[i];
         cur.reloc_dw[i] = (r->offset / 4) | (r->write ? 0x80 : 0);
         cur.target[i] = r->target;
         cur.delta[i] = r->delta;
         cur.presumed[i] = (uint32_t)r->presumed;
      }
   }
   if (unlikely(cmd->state.dirty_check)) {
      /* checkdirty: compare only (check_draw), addresses by target. */
      if (!(valid && cacheable && last->ndw != 0 &&
            packed_equal_placed(&cur, last)))
         dirty_check_failed(packed_name(cmd, last));
      g4vk_cmd_buffer_pack_reset(cmd);
      *offset = *last_off;
      return false;
   }
   if (valid && cacheable && last->ndw != 0 && packed_equal(&cur, last)) {
      g4vk_cmd_buffer_pack_reset(cmd);
      *offset = *last_off;
      return false;
   }

   *offset = 0;
   if (!g4vk_cmd_buffer_state_commit(cmd, cmd->pack.scratch, ndw * 4,
                                     alignment, offset)) {
      last->ndw = 0;
      return true;
   }
   *last = cur;     /* ndw 0 if not cacheable: never reused */
   *last_off = *offset;
   return true;
}

/* Viewports (crocus SF_CL_VIEWPORT / CC_VIEWPORT, Gen4 split form). */
static void
emit_viewports(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
               struct draw_units *u)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   const uint32_t sc = g4vk_rendering_scale(r);
   const float fb_w = r->width * sc, fb_h = r->height * sc;
   const VkViewport *vp = &ds->viewport;
   const float m00 = vp->width / 2.0f, m30 = vp->x + vp->width / 2.0f;
   const float m11 = vp->height / 2.0f, m31 = vp->y + vp->height / 2.0f;
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   const bool valid = e->valid & G4VK_EMIT_VP;
   bool changed = false;

   g4vk_pack(cmd, GENX(SF_VIEWPORT), pack_scratch(cmd), v) {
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
   changed |= pack_commit(cmd, valid, GENX(SF_VIEWPORT_length), 32,
                          &e->vp[0], &e->vp_off[0], &u->sf_vp);

   float gb_xmin, gb_xmax, gb_ymin, gb_ymax;
   intel_calculate_guardband_size(0, fb_w, 0, fb_h, m00, m11, m30, m31,
                                  &gb_xmin, &gb_xmax, &gb_ymin, &gb_ymax);
   g4vk_pack(cmd, GENX(CLIP_VIEWPORT), pack_scratch(cmd), v) {
      v.XMinClipGuardband = gb_xmin;
      v.XMaxClipGuardband = gb_xmax;
      v.YMinClipGuardband = gb_ymin;
      v.YMaxClipGuardband = gb_ymax;
   }
   changed |= pack_commit(cmd, valid, GENX(CLIP_VIEWPORT_length), 32,
                          &e->vp[1], &e->vp_off[1], &u->clip_vp);

   g4vk_pack(cmd, GENX(CC_VIEWPORT), pack_scratch(cmd), v) {
      v.MinimumDepth = MIN2(vp->minDepth, vp->maxDepth);
      v.MaximumDepth = MAX2(vp->minDepth, vp->maxDepth);
   }
   changed |= pack_commit(cmd, valid, GENX(CC_VIEWPORT_length), 32,
                          &e->vp[2], &e->vp_off[2], &u->cc_vp);

   /* All three are known now (committed or equal to the known copy). */
   e->valid |= G4VK_EMIT_VP;
   if (changed)
      g4vk_stat_cmd(cmd, emit_viewports, 1);
   else
      g4vk_stat_cmd(cmd, skip_viewports, 1);
}

/* Unit state @i (VS, GS, CLIP, SF, WM, CC) of @ndw dwords just packed at
 * pack_scratch(): reused or committed (pack_commit).
 */
enum { UNIT_VS, UNIT_GS, UNIT_CLIP, UNIT_SF, UNIT_WM, UNIT_CC };

static bool
commit_unit(struct g4vk_cmd_buffer *cmd, uint32_t i, uint32_t ndw,
            uint32_t alignment, struct draw_units *u, uint32_t *offset)
{
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   const bool committed =
      pack_commit(cmd, e->valid & G4VK_EMIT_UNITS, ndw, alignment,
                  &e->unit[i], &e->unit_off[i], offset);
   u->units_changed |= committed;
   return committed;
}

/* VS_STATE (crocus INIT_THREAD_DISPATCH_FIELDS + GFX_VER < 6). */
static void
emit_vs_unit(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct draw_programs *p, const struct urb_layout *urb,
             const struct curbe_layout *curbe,
             const struct draw_bindings *b, struct draw_units *u)
{
   const struct intel_device_info *devinfo =
      &g4vk_cmd_buffer_device(cmd)->physical->info;
   const struct elk_vue_prog_data *vue = &p->vs_pd->base;

   g4vk_pack(cmd, GENX(VS_STATE), pack_scratch(cmd), vs) {
      vs.KernelStartPointer = g4vk_ro(p->vs->bo, p->vs->offset);
      vs.GRFRegisterCount = DIV_ROUND_UP(vue->total_grf, 16) - 1;
      vs.FloatingPointMode = vue->base.use_alt_mode;
      vs.BindingTableEntryCount = MIN2(b->vs_bt_count, 255);
      if (p->vs->scratch_bo != NULL) {
         vs.PerThreadScratchSpace = scratch_encoding(p->vs);
         vs.ScratchSpaceBasePointer = g4vk_rw(p->vs->scratch_bo, 0);
      }
      vs.DispatchGRFStartRegisterForURBData = vue->base.dispatch_grf_start_reg;
      vs.VertexURBEntryReadLength = vue->urb_read_length;
      vs.VertexURBEntryReadOffset = 0;
      vs.ConstantURBEntryReadLength = vue->base.curb_read_length;
      vs.ConstantURBEntryReadOffset = curbe->vs_start * 2;
      vs.NumberofURBEntries = urb->nr[URB_VS];
      vs.URBEntryAllocationSize = urb->vsize - 1;
      vs.MaximumNumberofThreads =
         CLAMP(urb->nr[URB_VS] / 2, 1, devinfo->max_vs_threads) - 1;
      vs.StatisticsEnable = false;
      /* No VS sampler prefetch: crocus leaves SamplerCount 0 on Gen4 and
       * calls 0 a "hardware requirement" on Ironlake.
       */
      vs.SamplerCount = 0;
      if (ds->vs->bind.sampler_count > 0)
         vs.SamplerStatePointer = g4vk_state_addr(cmd, b->vs_samp);
      vs.Enable = true;
   }
   if (commit_unit(cmd, UNIT_VS, GENX(VS_STATE_length), 32, u, &u->vs))
      g4vk_stat_cmd(cmd, emit_vs, 1);
   else
      g4vk_stat_cmd(cmd, skip_vs, 1);
}

/* GS_STATE, disabled (no ff_gs kernel is needed for Vulkan topologies). */
static void
emit_gs_unit(struct g4vk_cmd_buffer *cmd, struct draw_units *u)
{
   g4vk_pack(cmd, GENX(GS_STATE), pack_scratch(cmd), gs) {
      gs.DispatchGRFStartRegisterForURBData = 1;
      gs.MaximumVPIndex = 0;
   }
   if (commit_unit(cmd, UNIT_GS, GENX(GS_STATE_length), 32, u, &u->gs))
      g4vk_stat_cmd(cmd, emit_gs, 1);
   else
      g4vk_stat_cmd(cmd, skip_gs, 1);
}

static void
emit_clip_unit(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
               const struct draw_programs *p, const struct urb_layout *urb,
               const struct curbe_layout *curbe, struct draw_units *u)
{
   g4vk_pack(cmd, GENX(CLIP_STATE), pack_scratch(cmd), clip) {
      clip.KernelStartPointer = g4vk_ro(p->clip->bo, p->clip->offset);
      clip.FloatingPointMode = FLOATING_POINT_MODE_Alternate;
      clip.SingleProgramFlow = true;
      clip.GRFRegisterCount = DIV_ROUND_UP(p->clip_pd->total_grf, 16) - 1;
      clip.VertexURBEntryReadLength = p->clip_pd->urb_read_length;
      clip.ConstantURBEntryReadLength = p->clip_pd->curb_read_length;
      clip.DispatchGRFStartRegisterForURBData = 1;
      clip.VertexURBEntryReadOffset = 0;
      clip.ConstantURBEntryReadOffset = curbe->clip_start * 2;
      clip.NumberofURBEntries = urb->nr[URB_CLP];
      clip.URBEntryAllocationSize = urb->vsize - 1;
      if (urb->nr[URB_CLP] >= 10) {
         /* Half of the entries go to each of the two threads. */
         assert(urb->nr[URB_CLP] % 2 == 0);
         clip.MaximumNumberofThreads = 2 - 1;
      } else {
         assert(urb->nr[URB_CLP] >= 5);
         clip.MaximumNumberofThreads = 1 - 1;
      }
      clip.VertexPositionSpace = VPOS_NDCSPACE;
      clip.UserClipFlagsMustClipEnable = true;
      clip.GuardbandClipTestEnable = true;
      clip.ClipperViewportStatePointer = g4vk_state_addr(cmd, u->clip_vp);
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
      clip.UserClipDistanceClipTestEnableBitmask = p->clip_test_mask;
      /* Vulkan clip-space Z in [0, 1]: z < 0 must-clip, and the CLIP
       * kernel clips against the CURBE near plane z >= 0.
       */
      clip.APIMode = APIMODE_D3D;
      clip.ClipMode = p->clip_pd->clip_mode;
      clip.NegativeWClipTestEnable = true;
   }
   if (commit_unit(cmd, UNIT_CLIP, GENX(CLIP_STATE_length), 32, u, &u->clip))
      g4vk_stat_cmd(cmd, emit_clip, 1);
   else
      g4vk_stat_cmd(cmd, skip_clip, 1);
}

static void
emit_sf_unit(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct draw_programs *p, const struct urb_layout *urb,
             struct draw_units *u)
{
   const uint32_t sc = g4vk_rendering_scale(&cmd->state.rendering);

   g4vk_pack(cmd, GENX(SF_STATE), pack_scratch(cmd), sf) {
      sf.KernelStartPointer = g4vk_ro(p->sf->bo, p->sf->offset);
      sf.FloatingPointMode = FLOATING_POINT_MODE_Alternate;
      sf.GRFRegisterCount = DIV_ROUND_UP(p->sf_pd->total_grf, 16) - 1;
      sf.DispatchGRFStartRegisterForURBData = 3;
      sf.VertexURBEntryReadOffset = ELK_SF_URB_ENTRY_READ_OFFSET;
      sf.VertexURBEntryReadLength = p->sf_pd->urb_read_length;
      sf.URBEntryAllocationSize = urb->sfsize - 1;
      sf.NumberofURBEntries = urb->nr[URB_SF];
      /* Upper-left origin, no Y flip: hasvk's Vulkan value (crocus uses
       * UPPER_RIGHT for GL's flipped window coordinates).
       */
      sf.PointRasterizationRule = RASTRULE_UPPER_LEFT;
      sf.SetupViewportStateOffset = g4vk_state_addr(cmd, u->sf_vp);
      sf.MaximumNumberofThreads = MIN2(24, urb->nr[URB_SF]) - 1;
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
      /* RECTLIST: "Viewport Mapping must be DISABLED" (blorp); the clear's
       * vertices are in screen space already.
       */
      sf.ViewportTransformEnable = !ds->rectlist;
      sf.FrontWinding = ds->front_ccw ? 1 : 0;
      sf.ScissorRectangleEnable = true;
      sf.CullMode = translate_cull_mode(ds->cull_mode);
      /* First-vertex provoking vertex (crocus flatshade_first). */
      sf.TriangleFanProvokingVertexSelect = 1;
      sf.TriangleStripListProvokingVertexSelect = 0;
      sf.LineStripListProvokingVertexSelect = 0;
   }
   if (commit_unit(cmd, UNIT_SF, GENX(SF_STATE_length), 32, u, &u->sf))
      g4vk_stat_cmd(cmd, emit_sf, 1);
   else
      g4vk_stat_cmd(cmd, skip_sf, 1);
}

static void
compute_derived(const struct draw_state *ds, const struct draw_programs *p,
                struct draw_derived *d)
{
   d->writes_color = false;
   d->blend = false;
   u_foreach_bit(i, p->color_outputs) {
      d->writes_color |= ds->write_mask[i] != 0;
      d->blend |= ds->blend_enable[i];
   }
   d->blend &= !ds->logic_op_enable;
   d->dummy_blend = !d->blend && p->fs_pd->dual_src_blend;
   d->writes_depth = p->fs_pd->computed_depth_mode != ELK_PSCDEPTH_OFF;
   /* (Polygon mode LINE/POINT: the CLIP kernel applies the bias.) */
   d->depth_bias = ds->depth_bias &&
                   ds->reduced == MESA_PRIM_TRIANGLES &&
                   ds->polygon_mode == VK_POLYGON_MODE_FILL;
}

static bool
emit_wm_unit(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct draw_programs *p, const struct curbe_layout *curbe,
             const struct draw_bindings *b, const struct draw_derived *d,
             struct draw_units *u)
{
   const struct intel_device_info *devinfo =
      &g4vk_cmd_buffer_device(cmd)->physical->info;
   const struct elk_fs_prog_data *fs = p->fs_pd;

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
    * d24_unorm_s8_uint_separate_layouts_depth_64x11).  Root cause unknown
    * (driver/tools/depthlayer separates the differences).  Application
    * draws of such shaders render into a layer-0 temporary of the layer
    * instead (ds_redirect_begin); the internal depth write (ds_write)
    * keeps Minimum Array Element, as the copy tests have run it.  This
    * refusal is the safety net for a draw that was not redirected;
    * G4VK_DEBUG=xdepthlayer (the experiment) draws directly.
    */
   if (d->writes_depth && cmd->state.rendering.ds_native_select &&
       cmd->state.rendering.has_depth &&
       ds->fs != g4vk_cmd_buffer_device(cmd)->copy.depth_fs &&
       likely(!(g4vk_debug & G4VK_DEBUG_XDEPTHLAYER))) {
      refuse(cmd, "a pixel shader computing depth into a depth array "
                  "layer or mip level other than 0 (hangs the G45)");
      return false;
   }
   g4vk_pack(cmd, GENX(WM_STATE), pack_scratch(cmd), wm) {
      wm._8PixelDispatchEnable = fs->dispatch_8;
      wm._16PixelDispatchEnable = fs->dispatch_16;
      wm._32PixelDispatchEnable = fs->dispatch_32;
      /* Gen4: one kernel only (A12). */
      if (elk_wm_state_has_ksp(wm, 0)) {
         wm.KernelStartPointer0 = g4vk_ro(p->fs->bo, p->fs->offset);
         wm.GRFRegisterCount0 = elk_fs_prog_data_reg_blocks(fs, wm, 0);
         wm.DispatchGRFStartRegisterForConstantSetupData0 =
            fs->base.dispatch_grf_start_reg;
      }
      if (p->fs->scratch_bo != NULL) {
         wm.PerThreadScratchSpace = scratch_encoding(p->fs);
         wm.ScratchSpaceBasePointer = g4vk_rw(p->fs->scratch_bo, 0);
      }
      wm.ConstantURBEntryReadLength = fs->base.curb_read_length;
      wm.ConstantURBEntryReadOffset = curbe->wm_start * 2;
      wm.SetupURBEntryReadLength = fs->num_varying_inputs * 2;
      wm.SetupURBEntryReadOffset = 0;
      wm.EarlyDepthTestEnable = true;
      wm.LineAntialiasingRegionWidth = _05pixels;
      wm.LineEndCapAntialiasingRegionWidth = _10pixels;
      wm.DepthCoefficientURBReadOffset = 1;
      if (d->depth_bias) {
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
      wm.BindingTableEntryCount = MIN2(b->fs_bt_count, 255);
      if (ds->fs->bind.sampler_count > 0) {
         /* A prefetch hint, [0,4] groups of 4; entries from 16 on are
          * reached through the message header (driver/patches/0005).
          */
         wm.SamplerCount = DIV_ROUND_UP(MIN2(ds->fs->bind.sampler_count, 16), 4);
         wm.SamplerStatePointer = g4vk_state_addr(cmd, b->fs_samp);
      }
      wm.MaximumNumberofThreads = devinfo->max_wm_threads - 1;
      wm.PixelShaderUsesSourceDepth = fs->uses_src_depth;
      wm.PixelShaderKillsPixel = fs->uses_kill;
      wm.ThreadDispatchEnable = d->writes_color || d->writes_depth ||
                                fs->uses_kill;
      wm.PixelShaderComputedDepth = d->writes_depth;
   }
   if (commit_unit(cmd, UNIT_WM, GENX(WM_STATE_length), 32, u, &u->wm))
      g4vk_stat_cmd(cmd, emit_wm, 1);
   else
      g4vk_stat_cmd(cmd, skip_wm, 1);
   return true;
}

/* COLOR_CALC_STATE: depth, stencil, one blend state for RT 0 (crocus
 * set_blend_entry_bits / set_depth_stencil_bits).
 */
static bool
emit_cc_unit(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct draw_programs *p, const struct draw_derived *d,
             struct draw_units *u)
{
   uint32_t rgb_op = BLENDFUNCTION_ADD, a_op = BLENDFUNCTION_ADD;
   if (d->blend &&
       (!translate_blend_op(ds->op_rgb, &rgb_op) ||
        !translate_blend_op(ds->op_a, &a_op))) {
      refuse(cmd, "advanced blend operations");
      return false;
   }
   g4vk_pack(cmd, GENX(COLOR_CALC_STATE), pack_scratch(cmd), cc) {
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
      if (d->dummy_blend) {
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
      } else if (d->blend) {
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

      if (p->depth_test) {
         cc.DepthTestEnable = true;
         cc.DepthTestFunction = translate_compare(ds->depth_compare);
         cc.DepthBufferWriteEnable = p->depth_write;
      }
      if (p->stencil_test) {
         cc.StencilTestEnable = true;
         cc.StencilBufferWriteEnable = p->stencil_write;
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
      cc.CCViewportStatePointer = g4vk_state_addr(cmd, u->cc_vp);
   }
   if (commit_unit(cmd, UNIT_CC, GENX(COLOR_CALC_STATE_length), 64, u, &u->cc))
      g4vk_stat_cmd(cmd, emit_cc, 1);
   else
      g4vk_stat_cmd(cmd, skip_cc, 1);
   return true;
}

/* The six unit states, in this order (VS, GS, CLIP, SF, WM, CC), each
 * reused when equal to the copy the last draw committed or pointed at.
 */
static bool
emit_units(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
           const struct draw_programs *p, const struct urb_layout *urb,
           const struct curbe_layout *curbe, const struct draw_bindings *b,
           const struct draw_derived *d, struct draw_units *u)
{
   emit_vs_unit(cmd, ds, p, urb, curbe, b, u);
   emit_gs_unit(cmd, u);
   emit_clip_unit(cmd, ds, p, urb, curbe, u);
   emit_sf_unit(cmd, ds, p, urb, u);
   if (!emit_wm_unit(cmd, ds, p, curbe, b, d, u) ||
       !emit_cc_unit(cmd, ds, p, d, u))
      return false;
   /* All six are known now. */
   cmd->state.emitted.valid |= G4VK_EMIT_UNITS;
   return true;
}

/* ------------------------------------------------------------------------
 * UBO range push
 *
 * The VS and FS variants of an application draw read the constant-offset
 * UBO ranges g4vk_nir_ubo_push_candidates() chose from CURBE instead of
 * pulling them through the data port or sampler (elk's ubo_ranges, Gen4
 * paths as crocus uses them), when the buffer bound there is pushable;
 * every other UBO read is a pull as before.  A stage's CURBE area is its
 * parameters (push constants, driver uniforms), padded to 8 dwords, then
 * the ranges in prog_data order.  CURBE is plain memory in the state BO,
 * read by the CS unit when CONSTANT_BUFFER executes (G45 PRM Vol 1a
 * 3.5.4), so the ranges have to be in it with the contents the draw would
 * have read from the buffer at that point of execution.
 *
 * Contents are copied by the CPU from the buffer's memory into the CURBE
 * allocation (struct g4vk_ubo_push) at submit time, in g4vk_queue.c right
 * before the execbuf of the segment the draw is in, after that segment's
 * host operations; at record time the allocation holds a tag of the
 * source (magic, BO, offset, sizes), so that the draw state cache shares an
 * allocation only between draws in one segment that push the same bytes
 * (a split forgets the cache).  The copy is what the draw reads when no
 * write to those bytes can be ordered between the copy and the draw's
 * execution, and every write ordered before the draw has completed and is
 * visible at the copy.  By the Vulkan 1.1 rules:
 *
 *  - Device writes.  A pushable buffer (g4vk_buffer_ubo_pushable,
 *    g4vk_memory.c) has no usage through which a command can write it (all
 *    of vkCmdCopyBuffer, vkCmdCopyImageToBuffer, vkCmdUpdateBuffer,
 *    vkCmdFillBuffer and vkCmdCopyQueryPoolResults require TRANSFER_DST;
 *    storage buffers and storage texel buffers, the CPU compute path's
 *    writes, need their usage bits; the VS and FS write nothing:
 *    vertexPipelineStoresAndAtomics and fragmentStoresAndAtomics are off;
 *    no transform feedback), and no image or device-writable buffer is
 *    bound over its bytes in an allocation that is not exported (WSI
 *    images and every exportable allocation are never pushed).  An alias
 *    bound later is caught three ways: (a) a draw that records after it
 *    sees device->ubo_alias_gen moved (prepare_app_draw: G4VK_DIRTY_DESC,
 *    the variants and the CURBE are chosen again and the buffer is now
 *    pulled), so no command recorded after the alias exists precedes a
 *    pushed draw in the same command buffer; (b) the copy compares the
 *    allocation's alias generation with the one the draw recorded and, if
 *    it moved and an alias overlaps the copied bytes, waits for the BO to
 *    be idle first (GEM_WAIT: every execbuf submitted earlier on the
 *    queue, which the render ring runs in order; CPU jobs of earlier
 *    segments and submissions ran in the submitting thread before); (c)
 *    recording that started before the alias existed cannot write through
 *    it.  So no device command, earlier or later in submission order, can
 *    write the pushed bytes unless the copy has waited for it.
 *  - Host writes.  A host write is ordered before a device read only by
 *    vkQueueSubmit (writes before the call are in its first
 *    synchronization scope) or by vkSetEvent with a vkCmdWaitEvents whose
 *    source stage mask has HOST (Vulkan 1.1 has no host-signalled
 *    semaphores; g4vk exposes no timeline semaphores).  The copy runs
 *    inside vkQueueSubmit, so writes before the call are seen; a
 *    vkCmdWaitEvents outside a render pass is a CPU job at a segment split
 *    that polls the event (g4vk_cmd_buffer.c), and the copies of the
 *    segment after it run after that job returns, so writes before
 *    vkSetEvent are seen; inside a render pass HOST is not allowed in the
 *    source stage mask.  Any other host write to the bytes while the
 *    command is pending races with the draw's read, which Vulkan leaves
 *    undefined.  A host write after the copy can therefore not be ordered
 *    before the draw.
 *  - Resubmission.  The copy rewrites the CURBE allocation of a recorded
 *    command buffer.  One without SIMULTANEOUS_USE is not pending when it
 *    is submitted again (valid usage); with SIMULTANEOUS_USE the copies
 *    first wait for its previous execution (GEM_WAIT on the first batch BO
 *    of its last segment).
 *
 * The fallback is the pull path: a candidate whose bound buffer is not
 * pushable gets a variant that pulls it (the key's ubo_push bit is clear).
 * Bounds: the copy reads [start, start + length) of the range clamped to
 * the bound range rounded up to 16 bytes, the reach of the pull paths
 * ("Buffer reads at the end of a range" in STATUS.md), and the rest of the
 * pushed registers is zero, which is what an OWord read past the surface
 * returns.
 * ------------------------------------------------------------------------ */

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

/* The pushed ranges of @pd (stage area at CURBE dword @stage_dw): the tag
 * of each copied range in @curbe_map, its source in @src[*@n].  The
 * descriptor is the one the variant was chosen for (G4VK_DIRTY_DESC runs
 * G_PROG with G_CURBE; ubo_push_mask).
 */
static void
fill_ubo_push(const struct draw_state *ds, const struct g4vk_shader *shader,
              const struct elk_stage_prog_data *pd, uint32_t *curbe_map,
              uint32_t stage_dw, uint32_t end_dw, struct ubo_push_src *src,
              uint32_t *n)
{
   const struct g4vk_bind_map *map = &shader->bind;
   uint32_t reg = DIV_ROUND_UP(pd->nr_params, 8);
   for (uint32_t i = 0; i < 4; i++) {
      const struct elk_ubo_range *r = &pd->ubo_ranges[i];
      if (r->length == 0)
         continue;
      const uint32_t dw = stage_dw + 8 * reg;
      const uint32_t len = 32 * r->length;
      reg += r->length;
      if (dw + len / 4 > end_dw) {
         assert(!"UBO range outside the stage's CURBE area");
         continue;
      }
      const uint32_t slot = r->block - map->surface_start;
      if (slot >= map->surface_count)
         continue;
      const struct g4vk_bind_entry *e = &map->surfaces[slot];
      const struct g4vk_descriptor_set *set =
         e->set < G4VK_MAX_SETS ? ds->desc->sets[e->set] : NULL;
      if (set == NULL || e->binding >= set->layout->binding_count)
         continue;
      const struct g4vk_descriptor_set_binding_layout *bl =
         &set->layout->bindings[e->binding];
      if (e->element >= bl->descriptor_count)
         continue;
      const struct g4vk_descriptor *d =
         &set->descriptors[bl->descriptor_index + e->element];
      struct g4vk_buffer *buffer = d->buffer.buffer;
      if (buffer == NULL || buffer->bo == NULL || buffer->mem == NULL)
         continue;   /* zeros, as the null surface reads */

      /* The bound range as emit_ubo_surface() computes it. */
      uint64_t offset = d->buffer.offset;
      if (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
         const uint32_t dyn = bl->dynamic_index + e->element;
         if (dyn < G4VK_MAX_DYNAMIC_BUFFERS)
            offset += ds->desc->dynamic_offsets[e->set][dyn];
      }
      uint64_t range = vk_buffer_range(&buffer->vk, d->buffer.offset,
                                       d->buffer.range);
      range = MIN2(range, buffer->vk.size > offset ? buffer->vk.size - offset
                                                   : 0);
      const uint64_t bound = align64(range, 16);
      const uint64_t start = 32 * (uint64_t)r->start;
      uint64_t copy = start < bound ? MIN2(len, bound - start) : 0;
      const uint64_t src_off = buffer->offset + offset + start;
      copy = src_off < buffer->bo->size ?
             MIN2(copy, buffer->bo->size - src_off) : 0;
      if (copy == 0)
         continue;

      uint32_t gen;
      if (!g4vk_buffer_ubo_pushable(buffer, &gen))
         gen = ~gen;   /* an alias since the variant was chosen: re-check */
      src[*n] = (struct ubo_push_src) {
         .dw = dw,
         .len = len,
         .copy = (uint32_t)copy,
         .bo = buffer->bo,
         .offset = src_off,
         .mem = buffer->mem,
         .gen = gen,
      };
      write_ubo_tag(curbe_map, &src[(*n)++]);
   }
}

/* The copies of the CURBE just committed at @curbe_off. */
static bool
record_ubo_push(struct g4vk_cmd_buffer *cmd, uint32_t curbe_off,
                const struct ubo_push_src *src, uint32_t n)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   for (uint32_t i = 0; i < n; i++) {
      /* Read at submit time through the CPU-cached map (g4vk_queue.c). */
      VkResult result = g4vk_bo_map_wb(device, src[i].bo);
      const struct g4vk_ubo_push op = {
         .state = cmd->state_bo,
         .dst_offset = curbe_off + 4 * src[i].dw,
         .copy = src[i].copy,
         .zero = src[i].len - src[i].copy,
         .src = src[i].bo,
         .src_offset = src[i].offset,
         .mem = src[i].mem,
         .alias_gen = src[i].gen,
      };
      if (result != VK_SUCCESS ||
          !g4vk_dynarray_push(&cmd->ubo_pushes, struct g4vk_ubo_push, op)) {
         vk_command_buffer_set_error(&cmd->vk, result != VK_SUCCESS ? result :
                                     VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
      g4vk_stat_cmd(cmd, ubo_pushes, 1);
   }
   return true;
}

/* CURBE: FS parameters, clip planes, VS parameters.  Filled on the stack
 * and compared with the last committed contents; equal, the same offset
 * is used again (u->curbe_changed false).  No relocations: plain data.
 * Pushed UBO ranges are tags here, copied at submit ("UBO range push"),
 * their sources from @pcache when it is valid (NULL: always looked up).
 */
static bool
emit_curbe(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
           const struct draw_programs *p, const struct curbe_layout *curbe,
           const struct draw_bindings *b, struct draw_units *u,
           struct ubo_push_cache *pcache)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   /* compute_layouts refuses more than 32 units. */
   assert(curbe->total <= 32);
   const uint32_t ndw = MIN2(curbe->total, 32) * 16;
   uint32_t curbe_map[32 * 16];
   STATIC_ASSERT(sizeof(curbe_map) == sizeof(e->curbe_data));
   memset(curbe_map, 0, ndw * 4);
   const uint32_t view_index = r->view_mask ? r->layer_offset : 0;
   fill_params(curbe_map + curbe->wm_start * 16, p->fs->param,
               p->fs_pd->base.nr_params, ds->push, view_index, b->fs_sizes);
   if (p->clip_pd->curb_read_length > 0) {
      /* 6 + nr_userclip planes, as much as the kernel's CURBE area holds. */
      memcpy(curbe_map + curbe->clip_start * 16, clip_planes,
             MIN2(sizeof(clip_planes),
                  (curbe->vs_start - curbe->clip_start) * 64));
   }
   fill_params(curbe_map + curbe->vs_start * 16, p->vs->param,
               p->vs_pd->base.base.nr_params, ds->push, view_index,
               b->vs_sizes);
   struct ubo_push_src push[8];
   uint32_t npush = 0;
   if (unlikely(p->fs->ubo_push_count | p->vs->ubo_push_count)) {
      if (pcache != NULL && pcache->valid) {
         npush = pcache->n;
         memcpy(push, pcache->src, npush * sizeof(push[0]));
         for (uint32_t i = 0; i < npush; i++)
            write_ubo_tag(curbe_map, &push[i]);
      } else {
         fill_ubo_push(ds, ds->fs, &p->fs_pd->base, curbe_map,
                       curbe->wm_start * 16, curbe->clip_start * 16, push,
                       &npush);
         fill_ubo_push(ds, ds->vs, &p->vs_pd->base.base, curbe_map,
                       curbe->vs_start * 16, ndw, push, &npush);
         if (pcache != NULL) {
            pcache->n = npush;
            memcpy(pcache->src, push, npush * sizeof(push[0]));
            pcache->valid = true;
         }
      }
   }

   if ((e->valid & G4VK_EMIT_CURBE) && e->curbe_len == curbe->total &&
       memcmp(e->curbe_data, curbe_map, ndw * 4) == 0) {
      u->curbe = e->curbe;
      u->curbe_changed = false;
      g4vk_stat_cmd(cmd, skip_curbe, 1);
      return true;
   }
   if (unlikely(cmd->state.dirty_check))
      dirty_check_failed("CURBE");

   /* An earlier copy of this epoch with the same contents: the parameters
    * and clip planes are its bytes, and pushed ranges are equal tags, i.e.
    * the same source bytes copied once at this segment's submit (the epoch
    * is one segment and one state BO, so that copy precedes this draw's
    * execution as the first draw's own did; "UBO range push").  Only
    * CURBEs with pushed ranges are kept and looked up: a hit there saves
    * the copy at submit, while for plain parameters (push constants change
    * per draw) the four compares and the extra copy cost more than the
    * state space they save (X200s, hw-int10: draws 1000 pc +0.17 ms per
    * frame under noubopush).  A CURBE without tags never equals one with.
    */
   const uint64_t epoch = cmd->state.bind_cache.epoch;
   for (uint32_t i = 0; npush > 0 && ndw > 0 && i < G4VK_CURBE_MRU; i++) {
      if (e->curbe_mru[i].epoch == epoch &&
          e->curbe_mru[i].len == curbe->total &&
          memcmp(e->curbe_mru[i].data, curbe_map, ndw * 4) == 0) {
         u->curbe = e->curbe_mru[i].offset;
         memcpy(e->curbe_data, curbe_map, ndw * 4);
         e->curbe_len = curbe->total;
         e->curbe = u->curbe;
         e->valid |= G4VK_EMIT_CURBE;
         u->curbe_changed = true;
         g4vk_stat_cmd(cmd, curbe_mru_hits, 1);
         return true;
      }
   }

   uint32_t *dst = g4vk_cmd_buffer_state_alloc_raw(cmd, ndw * 4, 64,
                                                   &u->curbe);
   if (dst == NULL)
      return false;
   memcpy(dst, curbe_map, ndw * 4);
   if (npush > 0 && !record_ubo_push(cmd, u->curbe, push, npush))
      return false;
   memcpy(e->curbe_data, curbe_map, ndw * 4);
   e->curbe_len = curbe->total;
   e->curbe = u->curbe;
   e->valid |= G4VK_EMIT_CURBE;
   u->curbe_changed = true;
   g4vk_stat_cmd(cmd, emit_curbe, 1);
   if (npush == 0)
      return true;
   /* The allocation may have switched the state BO (a new epoch). */
   const uint32_t slot = e->curbe_mru_next++ % G4VK_CURBE_MRU;
   e->curbe_mru[slot].epoch = cmd->state.bind_cache.epoch;
   e->curbe_mru[slot].offset = u->curbe;
   e->curbe_mru[slot].len = curbe->total;
   memcpy(e->curbe_mru[slot].data, curbe_map, ndw * 4);
   return true;
}

/* Draw parameters: (first vertex, base instance, draw id, is indexed),
 * read by the SGVS elements as two R32G32_UINT (crocus draw_params and
 * derived_draw_params) from a pitch-0 buffer.
 */
static bool
alloc_draw_params(struct g4vk_cmd_buffer *cmd, const struct g4vk_draw *draw,
                  const struct draw_programs *p, struct draw_units *u)
{
   u->params = 0;
   u->params_vb = UINT32_MAX;
   if (!vs_needs_draw_params(p->vs_pd) && !vs_needs_derived(p->vs_pd))
      return true;
   int32_t *params = g4vk_cmd_buffer_state_alloc_raw(cmd, 16, 16, &u->params);
   if (params == NULL)
      return false;
   params[0] = draw->indexed ? draw->vertex_offset : (int32_t)draw->first;
   params[1] = draw->first_instance;
   params[2] = 0;
   params[3] = draw->indexed ? -1 : 0;
   /* VB 16: the hardware has 17 (PRM V2 VERTEX_BUFFER_STATE "Range:
    * [0,16]"), Vulkan bindings use 0-15 (maxVertexInputBindings 16).
    */
   u->params_vb = 16;
   return true;
}

static void
emit_constant_buffer(struct g4vk_cmd_buffer *cmd,
                     const struct curbe_layout *curbe,
                     const struct draw_units *u)
{
   g4vk_emit(cmd, GENX(CONSTANT_BUFFER), cb) {
      cb.Valid = true;
      cb.BufferLength = curbe->total - 1;
      cb.BufferStartingAddress = g4vk_state_addr(cmd, u->curbe);
   }
}

/* PIPELINED_POINTERS, BINDING_TABLE_POINTERS, then URB_FENCE,
 * CS_URB_STATE and CONSTANT_BUFFER, as far as they changed:
 * - PIPELINED_POINTERS, URB_FENCE, CS_URB_STATE and CONSTANT_BUFFER as
 *   one group whenever a unit state was committed, the URB layout or CURBE
 *   size differs, or the group is not known (crocus_state.c
 *   CROCUS_DIRTY_GEN5_PIPELINED_POINTERS, which also sets the CURBE dirty:
 *   CONSTANT_BUFFER after every URB_FENCE, A3).  The URB entry counts and
 *   sizes are also unit-state fields, so a URB change commits units too.
 * - Otherwise CONSTANT_BUFFER alone when the CURBE moved (crocus
 *   CROCUS_DIRTY_GEN4_CURBE).  E3 (a reload in every batch) holds because
 *   every execbuf starts with the group unknown (g4vk_cmd_buffer_split).
 * - BINDING_TABLE_POINTERS on its own compare; after STATE_BASE_ADDRESS
 *   both are unknown (A2).
 * With nothing known (G4VK_DEBUG=nostatecache) this is the sequence every
 * draw emitted before the cache.
 */
static void
emit_pointers(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
              const struct urb_layout *urb, const struct curbe_layout *curbe,
              const struct draw_bindings *b, const struct draw_units *u)
{
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   struct g4vk_urb_key key;
   memset(&key, 0, sizeof(key));
   STATIC_ASSERT(sizeof(key.nr) == sizeof(urb->nr));
   memcpy(key.nr, urb->nr, sizeof(key.nr));
   key.vsize = urb->vsize;
   key.sfsize = urb->sfsize;
   key.csize = urb->csize;
   key.no_clip = ds->rectlist;

   const bool need_psp = !(e->valid & G4VK_EMIT_PSP) || u->units_changed ||
                    memcmp(&key, &e->urb, sizeof(key)) != 0;
   const bool need_btp = !(e->valid & G4VK_EMIT_BTP) ||
                    b->vs_bt != e->vs_bt || b->fs_bt != e->fs_bt;
   if (unlikely(cmd->state.dirty_check)) {
      if (need_psp || need_btp || u->curbe_changed)
         dirty_check_failed(need_btp ? "BINDING_TABLE_POINTERS" :
                            "PIPELINED_POINTERS, URB_FENCE, CONSTANT_BUFFER");
      return;
   }

   if (need_psp) {
      g4vk_emit(cmd, GENX(3DSTATE_PIPELINED_POINTERS), pp) {
         pp.PointertoVSState = g4vk_state_addr(cmd, u->vs);
         pp.GSEnable = false;
         pp.PointertoGSState = g4vk_state_addr(cmd, u->gs);
         /* A RECTLIST clear: the VUEs go from the VS straight to the SF
          * (the rectangle lies inside the framebuffer, nothing to clip).
          */
         pp.ClipEnable = !ds->rectlist;
         pp.PointertoCLIPState = g4vk_state_addr(cmd, u->clip);
         pp.PointertoSFState = g4vk_state_addr(cmd, u->sf);
         pp.PointertoWMState = g4vk_state_addr(cmd, u->wm);
         pp.PointertoColorCalcState = g4vk_state_addr(cmd, u->cc);
      }
   }

   if (need_btp) {
      g4vk_emit(cmd, GENX(3DSTATE_BINDING_TABLE_POINTERS), btp) {
         btp.PointertoVSBindingTable = b->vs_bt;
         btp.PointertoPSBindingTable = b->fs_bt;
      }
      e->vs_bt = b->vs_bt;
      e->fs_bt = b->fs_bt;
      e->valid |= G4VK_EMIT_BTP;
      g4vk_stat_cmd(cmd, emit_btp, 1);
   } else {
      g4vk_stat_cmd(cmd, skip_btp, 1);
   }

   if (need_psp) {
      emit_urb_fence(cmd, urb);
      g4vk_emit(cmd, GENX(CS_URB_STATE), cs) {
         cs.NumberofURBEntries = urb->nr[URB_CS];
         cs.URBEntryAllocationSize = urb->csize - 1;
      }
      /* After URB_FENCE (A3) and in every batch (E3). */
      emit_constant_buffer(cmd, curbe, u);
      e->urb = key;
      e->valid |= G4VK_EMIT_PSP;
      g4vk_stat_cmd(cmd, emit_psp, 1);
   } else {
      g4vk_stat_cmd(cmd, skip_psp, 1);
      if (u->curbe_changed) {
         emit_constant_buffer(cmd, curbe, u);
         g4vk_stat_cmd(cmd, emit_curbe_only, 1);
      }
   }
}

static void
emit_constant_color(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds)
{
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   if ((e->valid & G4VK_EMIT_CC_COLOR) &&
       memcmp(e->blend_constants, ds->blend_constants,
              sizeof(e->blend_constants)) == 0) {
      g4vk_stat_cmd(cmd, skip_cc_color, 1);
      return;
   }
   if (unlikely(cmd->state.dirty_check))
      dirty_check_failed("3DSTATE_CONSTANT_COLOR");
   g4vk_emit(cmd, GENX(3DSTATE_CONSTANT_COLOR), cc) {
      cc.BlendConstantColorRed = ds->blend_constants[0];
      cc.BlendConstantColorGreen = ds->blend_constants[1];
      cc.BlendConstantColorBlue = ds->blend_constants[2];
      cc.BlendConstantColorAlpha = ds->blend_constants[3];
   }
   memcpy(e->blend_constants, ds->blend_constants,
          sizeof(e->blend_constants));
   e->valid |= G4VK_EMIT_CC_COLOR;
   g4vk_stat_cmd(cmd, emit_cc_color, 1);
}

/* Only draws with depth bias read the clamp, so draws without leave the
 * last value (and its validity) alone.
 */
static void
emit_depth_offset_clamp(struct g4vk_cmd_buffer *cmd,
                        const struct draw_state *ds,
                        const struct draw_derived *d)
{
   if (!d->depth_bias)
      return;
   struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   if ((e->valid & G4VK_EMIT_BIAS_CLAMP) &&
       memcmp(&e->bias_clamp, &ds->bias_clamp, sizeof(e->bias_clamp)) == 0) {
      g4vk_stat_cmd(cmd, skip_bias_clamp, 1);
      return;
   }
   if (unlikely(cmd->state.dirty_check))
      dirty_check_failed("3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP");
   g4vk_emit(cmd, GENX(3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP), clamp) {
      clamp.GlobalDepthOffsetClamp = ds->bias_clamp;
   }
   e->bias_clamp = ds->bias_clamp;
   e->valid |= G4VK_EMIT_BIAS_CLAMP;
   g4vk_stat_cmd(cmd, emit_bias_clamp, 1);
}

/* Vertex elements, in location order: the VS reads its inputs from
 * consecutive VUE slots in that order (elk_nir_lower_vs_inputs);
 * DestinationElementOffset = i * 4 (A11).  The VS always reads at least
 * one slot, so an empty input gets one constant element (crocus).  Then
 * the SGVS element (base vertex, base instance, VertexID, InstanceID) and
 * the derived one (draw id, is indexed), as crocus for GFX_VER < 8.
 * *used_bindings: the vertex buffers the elements read.  Packed on the
 * stack and emitted only when it differs from the packet in the batch.
 */
static bool
emit_vertex_elements(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                     const struct draw_programs *p,
                     const struct draw_units *u, uint32_t *used_bindings)
{
   const struct elk_vs_prog_data *vs_pd = p->vs_pd;
   const bool needs_sgvs = vs_needs_sgvs(vs_pd);
   const bool needs_draw_params = vs_needs_draw_params(vs_pd);
   const bool needs_derived = vs_needs_derived(vs_pd);
   const uint64_t inputs = vs_pd->inputs_read >> VERT_ATTRIB_GENERIC0;
   const uint32_t ve_count =
      util_bitcount64(inputs) + needs_sgvs + needs_derived;
   const uint32_t ve_emitted = MAX2(ve_count, 1);
   *used_bindings = 0;

   struct g4vk_gfx_emitted *em = &cmd->state.emitted;
   const uint32_t len = 1 + GENX(VERTEX_ELEMENT_STATE_length) * ve_emitted;
   uint32_t packed[ARRAY_SIZE(em->ve_dw)];
   STATIC_ASSERT(ARRAY_SIZE(em->ve_dw) >=
                 1 + GENX(VERTEX_ELEMENT_STATE_length) *
                     (MESA_VK_MAX_VERTEX_ATTRIBUTES + 2));
   if (len > ARRAY_SIZE(packed)) {
      /* Not reachable: at most 32 generic inputs plus two elements. */
      refuse(cmd, "more vertex elements than vertex attributes");
      return false;
   }
   uint32_t *ve = packed;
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
         return false;
      }
      const struct draw_ve *a = &ds->ve[loc];
      if (ds->vb[a->binding].bo == NULL) {
         refuse(cmd, "an attribute reads an unbound vertex buffer");
         return false;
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
         return false;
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
      *used_bindings |= BITFIELD_BIT(a->binding);
   }
   if (needs_sgvs) {
      const uint32_t base_ctrl =
         needs_draw_params ? VFCOMP_STORE_SRC : VFCOMP_STORE_0;
      struct GENX(VERTEX_ELEMENT_STATE) e = {
         .VertexBufferIndex = needs_draw_params ? u->params_vb : 0,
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
         .VertexBufferIndex = u->params_vb,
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

   if ((em->valid & G4VK_EMIT_VE) && em->ve_len == len &&
       memcmp(em->ve_dw, packed, len * 4) == 0) {
      g4vk_stat_cmd(cmd, skip_ve, 1);
      return true;
   }
   if (unlikely(cmd->state.dirty_check))
      dirty_check_failed("3DSTATE_VERTEX_ELEMENTS");
   uint32_t *dw = g4vk_cmd_buffer_emit_dwords(cmd, len);
   if (dw == NULL)
      return false;
   memcpy(dw, packed, len * 4);
   memcpy(em->ve_dw, packed, len * 4);
   em->ve_len = len;
   em->valid |= G4VK_EMIT_VE;
   g4vk_stat_cmd(cmd, emit_ve, 1);
   return true;
}

/* A 3DSTATE_VERTEX_BUFFERS of the draw-parameter buffer alone: 16 bytes
 * at @offset in the current state BO on VB @index, pitch 0.
 */
static bool
emit_params_vb(struct g4vk_cmd_buffer *cmd, uint32_t index, uint32_t offset)
{
   uint32_t *vbs = g4vk_cmd_buffer_emit_dwords(
      cmd, 1 + GENX(VERTEX_BUFFER_STATE_length));
   if (vbs == NULL)
      return false;
   struct GENX(3DSTATE_VERTEX_BUFFERS) h = {
      GENX(3DSTATE_VERTEX_BUFFERS_header),
   };
   h.DWordLength = 1 + GENX(VERTEX_BUFFER_STATE_length) - 2;
   GENX(3DSTATE_VERTEX_BUFFERS_pack)(cmd, vbs, &h);
   struct GENX(VERTEX_BUFFER_STATE) s = {
      .VertexBufferIndex = index,
      .BufferAccessType = VERTEXDATA,
      .BufferPitch = 0,
      .BufferStartingAddress = g4vk_state_addr(cmd, offset),
      .MaxIndex = 0,
   };
   GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs + 1, &s);
   g4vk_stat_cmd(cmd, emit_vb, 1);
   return true;
}

static bool
vb_key_equal(const struct g4vk_vb_key *a, const struct g4vk_vb_key *b)
{
   return a->bo == b->bo && a->offset == b->offset && a->pitch == b->pitch &&
          a->max_index == b->max_index && a->inst == b->inst;
}

/* The application vertex buffers the elements read, plus the draw
 * parameters (VB 16).  The key of each binding is everything its
 * VERTEX_BUFFER_STATE encodes (BO, offset, pitch, MaxIndex, which covers
 * size and attribute extent, and the access type with its step rate).
 * When every used binding equals what the batch holds, only the draw
 * parameters (new every draw) are sent, in a packet of their own as the
 * indirect loop does.  A skipped binding relies on the earlier packet's
 * relocation, which the kernel applies in the same execbuf (BOs do not
 * move during one; the cache does not survive a split).
 */
static bool
emit_vertex_buffers(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                    uint32_t used_bindings, const struct draw_units *u)
{
   struct g4vk_gfx_emitted *em = &cmd->state.emitted;
   struct g4vk_vb_key keys[ARRAY_SIZE(em->vb)];
   STATIC_ASSERT(ARRAY_SIZE(em->vb) >= MESA_VK_MAX_VERTEX_BINDINGS);
   STATIC_ASSERT(ARRAY_SIZE(em->vb) <= 32);   /* vb_mask */
   bool known = (em->valid & G4VK_EMIT_VB) &&
                (used_bindings & ~em->vb_mask) == 0;

   u_foreach_bit(b, used_bindings) {
      const struct draw_vb *vb = &ds->vb[b];
      if (vb->stride > 2047) {
         /* BufferPitch is U11 (PRM V2 VERTEX_BUFFER_STATE). */
         refuse(cmd, "a vertex binding stride above 2047 bytes");
         return false;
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
      keys[b] = (struct g4vk_vb_key) {
         .bo = vb->bo,
         .offset = vb->offset,
         .pitch = vb->stride,
         .max_index = max_index,
         .inst = vb->per_instance,
      };
      known &= vb_key_equal(&keys[b], &em->vb[b]);
   }

   if (unlikely(cmd->state.dirty_check)) {
      if (used_bindings != 0 && !known)
         dirty_check_failed("3DSTATE_VERTEX_BUFFERS");
      return true;
   }
   const bool params = u->params_vb != UINT32_MAX;
   if (used_bindings != 0 && known) {
      g4vk_stat_cmd(cmd, skip_vb, 1);
      return !params || emit_params_vb(cmd, u->params_vb, u->params);
   }

   const uint32_t vb_count = util_bitcount(used_bindings) + params;
   if (vb_count == 0)
      return true;

   uint32_t *vbs = g4vk_cmd_buffer_emit_dwords(
      cmd, 1 + GENX(VERTEX_BUFFER_STATE_length) * vb_count);
   if (vbs == NULL)
      return false;
   struct GENX(3DSTATE_VERTEX_BUFFERS) h = {
      GENX(3DSTATE_VERTEX_BUFFERS_header),
   };
   h.DWordLength = 1 + GENX(VERTEX_BUFFER_STATE_length) * vb_count - 2;
   GENX(3DSTATE_VERTEX_BUFFERS_pack)(cmd, vbs, &h);
   vbs++;

   if (!(em->valid & G4VK_EMIT_VB))
      em->vb_mask = 0;
   u_foreach_bit(b, used_bindings) {
      const struct g4vk_vb_key *k = &keys[b];
      struct GENX(VERTEX_BUFFER_STATE) s = {
         .VertexBufferIndex = b,
         .BufferAccessType = k->inst ? INSTANCEDATA : VERTEXDATA,
         .BufferPitch = k->pitch,
         .BufferStartingAddress = g4vk_ro(k->bo, k->offset),
         .MaxIndex = k->max_index,
         .InstanceDataStepRate = k->inst ? 1 : 0,
      };
      GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs, &s);
      vbs += GENX(VERTEX_BUFFER_STATE_length);
      em->vb[b] = *k;
   }
   em->vb_mask |= used_bindings;
   em->valid |= G4VK_EMIT_VB;
   if (params) {
      struct GENX(VERTEX_BUFFER_STATE) s = {
         .VertexBufferIndex = u->params_vb,
         .BufferAccessType = VERTEXDATA,
         .BufferPitch = 0,
         .BufferStartingAddress = g4vk_state_addr(cmd, u->params),
         .MaxIndex = 0,
      };
      GENX(VERTEX_BUFFER_STATE_pack)(cmd, vbs, &s);
   }
   g4vk_stat_cmd(cmd, emit_vb, 1);
   return true;
}

/* 3DSTATE_INDEX_BUFFER on its own compare: BO, offset, size (the ending
 * address), index type and the cut-index enable.  Non-indexed draws leave
 * it alone.
 */
static bool
emit_index_buffer(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                  const struct g4vk_draw *draw)
{
   if (!draw->indexed)
      return true;

   const struct g4vk_ib_binding *ib = &cmd->state.ib;
   if (ib->bo == NULL || ib->size == 0) {
      refuse(cmd, "an indexed draw without an index buffer");
      return false;
   }
   struct g4vk_gfx_emitted *em = &cmd->state.emitted;
   if ((em->valid & G4VK_EMIT_IB) && em->ib.bo == ib->bo &&
       em->ib.offset == ib->offset && em->ib.size == ib->size &&
       em->ib.type == ib->type && em->ib_restart == ds->primitive_restart) {
      g4vk_stat_cmd(cmd, skip_ib, 1);
      return true;
   }
   if (unlikely(cmd->state.dirty_check))
      dirty_check_failed("3DSTATE_INDEX_BUFFER");
   g4vk_emit(cmd, GENX(3DSTATE_INDEX_BUFFER), ibs) {
      ibs.CutIndexEnable = ds->primitive_restart;
      ibs.IndexFormat = ib->type == VK_INDEX_TYPE_UINT8_KHR ? INDEX_BYTE :
                        ib->type == VK_INDEX_TYPE_UINT16 ? INDEX_WORD :
                                                           INDEX_DWORD;
      ibs.BufferStartingAddress = g4vk_ro(ib->bo, ib->offset);
      ibs.BufferEndingAddress = g4vk_ro(ib->bo, ib->offset + ib->size - 1);
   }
   em->ib = *ib;
   em->ib_restart = ds->primitive_restart;
   em->valid |= G4VK_EMIT_IB;
   g4vk_stat_cmd(cmd, emit_ib, 1);
   return true;
}

static void
emit_primitive(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
               const struct g4vk_draw *draw)
{
   g4vk_emit(cmd, GENX(3DPRIMITIVE), prim) {
      prim.VertexAccessType = draw->indexed ? RANDOM : SEQUENTIAL;
      prim.PrimitiveTopologyType = ds->topology;
      prim.VertexCountPerInstance = draw->vertex_count;
      prim.StartVertexLocation = draw->first;
      prim.InstanceCount = draw->instance_count;
      prim.StartInstanceLocation = draw->first_instance;
      prim.BaseVertexLocation = draw->indexed ? draw->vertex_offset : 0;
   }
}

/* Indirect: one placeholder 3DPRIMITIVE (MI_NOOPs until the host
 * operation writes it) per command, each with its own draw parameters
 * (draw id i) on VB 16; those of command 0 are bound by
 * emit_vertex_buffers.
 */
static void
emit_indirect_primitives(struct g4vk_cmd_buffer *cmd,
                         const struct draw_state *ds,
                         const struct g4vk_draw *draw,
                         const struct draw_indirect *ind,
                         const struct draw_units *u)
{
   for (uint32_t i = 0; i < ind->count; i++) {
      struct g4vk_batch_bo *params_state = NULL;
      uint32_t off = u->params;
      if (u->params_vb != UINT32_MAX) {
         if (i > 0) {
            int32_t *params = g4vk_cmd_buffer_state_alloc(cmd, 16, 16, &off);
            if (params == NULL)
               return;
            params[2] = i;
            params[3] = draw->indexed ? -1 : 0;
            /* VB 16 is not in the draw state cache: nothing to update. */
            if (!emit_params_vb(cmd, u->params_vb, off))
               return;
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

/* G4VK_DEBUG=capture: hands the draw to g4vk_capture.c.  Out of line, so
 * that the draw path pays one predictable branch when the bit is unset.
 */
static void ATTRIBUTE_NOINLINE
capture_draw(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
             const struct g4vk_draw *draw, const struct draw_indirect *ind,
             const struct draw_programs *p, const struct urb_layout *urb,
             const struct curbe_layout *curbe, const struct draw_bindings *b,
             const struct draw_derived *d, const struct draw_units *u)
{
   const struct draw_capture dc = {
      .ds = ds,
      .draw = draw,
      .p = p,
      .urb = urb,
      .curbe = curbe,
      .b = b,
      .ind_bo = ind != NULL ? ind->bo : NULL,
      .ind_offset = ind != NULL ? ind->offset : 0,
      .ind_count = ind != NULL ? ind->count : 0,
      .ind_stride = ind != NULL ? ind->stride : 0,
      .count_bo = ind != NULL ? ind->count_bo : NULL,
      .count_offset = ind != NULL ? ind->count_offset : 0,
      .params_vb = u->params_vb,
      .sf_cull_mode = translate_cull_mode(ds->cull_mode),
      .thread_dispatch = d->writes_color || d->writes_depth ||
                         p->fs_pd->uses_kill,
      .writes_depth = d->writes_depth,
      .depth_bias = d->depth_bias,
      .curbe_offset = u->curbe,
      .ubo_pushed = (p->vs->ubo_push_count | p->fs->ubo_push_count) != 0,
   };
   genX(capture_draw)(cmd, &dc);
}

/* The groups of a draw that the dirty tracking can skip ("Dirty tracking"
 * below).  The pointer group (PIPELINED_POINTERS, URB_FENCE, CS_URB_STATE,
 * CONSTANT_BUFFER, BINDING_TABLE_POINTERS) runs whenever G_PROG, G_BIND,
 * G_UNITS or G_CURBE does; the draw parameters, their vertex buffer and
 * 3DPRIMITIVE are emitted by every draw.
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

static bool
programs_equal(const struct draw_programs *a, const struct draw_programs *b)
{
   return a->vs == b->vs && a->fs == b->fs && a->clip == b->clip &&
          a->sf == b->sf && a->color_outputs == b->color_outputs &&
          a->depth_test == b->depth_test && a->depth_write == b->depth_write &&
          a->stencil_test == b->stencil_test &&
          a->stencil_write == b->stencil_write;
}

/* One draw: the groups in @g (G_*), re-derived into @c, then the commands.
 * A group not in @g is in force as @c holds it (the dirty tracking's
 * guarantee); a group that comes out different adds the groups that read
 * it.  Every stage that fails has recorded the error on @cmd.
 */
static void
emit_draw_body(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
               struct draw_ctx *c, uint32_t g, const struct g4vk_draw *draw,
               const struct draw_indirect *ind)
{
   /* G4VK_DEBUG=nostatecache: nothing is reused from earlier draws (nor
    * in genX_draw_programs.c and genX_draw_bindings.c).
    */
   if (unlikely(g4vk_debug & G4VK_DEBUG_NOSTATECACHE))
      g4vk_cmd_buffer_invalidate_gfx(cmd);

   struct draw_state scaled;
   ds = scale_draw_state(&cmd->state.rendering, ds, &scaled);

   if (g & G_PROG) {
      struct draw_programs p;
      g4vk_stat_cmd(cmd, get_programs, 1);
      if (!genX(draw_get_programs)(cmd, ds, &p))
         return;
      if (!programs_equal(&p, &c->p)) {
         g |= G_PROG_READERS;
         c->p = p;
      }
      /* The layout of the last draw of this context is the hysteresis's
       * @prev (an internal draw's context starts zeroed: none).
       */
      const struct urb_layout prev = c->urb;
      if (!compute_layouts(cmd, &c->p, &prev, &c->urb, &c->curbe))
         return;
      /* Application draws: whether a later alias generation has to make
       * the next draw choose again ("UBO range push").
       */
      if (ds->desc == &cmd->state.desc) {
         cmd->state.ubo_push_in_force =
            (c->p.vs->ubo_push_count | c->p.fs->ubo_push_count) != 0;
      }
   }
   if (!reserve_draw_state(cmd, ds, &c->p, &c->curbe, ind))
      return;
   emit_draw_prologue(cmd);
   /* Forgotten state (here, or since the last draw): every emitted group
    * again, by compare.
    */
   if (cmd->state.dirty & G4VK_DIRTY_BATCH) {
      g |= G_EMITTED;
      cmd->state.dirty &= ~G4VK_DIRTY_BATCH;
   }

   struct draw_units *u = &c->u;
   u->units_changed = false;
   u->curbe_changed = false;
   if (g & G_VP) {
      const uint32_t sf_vp = u->sf_vp, clip_vp = u->clip_vp, cc_vp = u->cc_vp;
      emit_viewports(cmd, ds, u);
      /* The unit states point at them. */
      if (u->sf_vp != sf_vp || u->clip_vp != clip_vp || u->cc_vp != cc_vp)
         g |= G_UNITS;
   }

   if (g & G_BIND) {
      /* Entry counts and sampler offsets are unit-state fields (VS_STATE,
       * WM_STATE); the binding-table offsets are not: only
       * BINDING_TABLE_POINTERS reads them, and the pointer group runs with
       * G_BIND.  The buffer sizes are CURBE parameters (not compared when
       * G_CURBE runs anyway).
       */
      const uint32_t vs_n = ds->vs->bind.surface_count;
      const uint32_t fs_n = ds->fs->bind.surface_count;
      const bool sizes = !(g & G_CURBE);
      uint32_t vs_sizes[G4VK_MAX_STAGE_SURFACES];
      uint32_t fs_sizes[G4VK_MAX_STAGE_SURFACES];
      const uint32_t old[4] = { c->b.vs_bt_count, c->b.fs_bt_count,
                                c->b.vs_samp, c->b.fs_samp };
      if (sizes) {
         memcpy(vs_sizes, c->b.vs_sizes, vs_n * 4);
         memcpy(fs_sizes, c->b.fs_sizes, fs_n * 4);
      }
      if (!genX(draw_emit_bindings)(cmd, ds, &c->p, &c->b))
         return;
      if (c->b.vs_bt_count != old[0] || c->b.fs_bt_count != old[1] ||
          c->b.vs_samp != old[2] || c->b.fs_samp != old[3])
         g |= G_UNITS;
      if (sizes && (memcmp(c->b.vs_sizes, vs_sizes, vs_n * 4) != 0 ||
                    memcmp(c->b.fs_sizes, fs_sizes, fs_n * 4) != 0))
         g |= G_CURBE;
   }

   if (g & (G_UNITS | G_CLAMP))
      compute_derived(ds, &c->p, &c->d);
   /* The pushed ranges' sources follow the programs and the bindings. */
   if (g & (G_PROG | G_BIND))
      c->push.valid = false;
   if (((g & G_UNITS) &&
        !emit_units(cmd, ds, &c->p, &c->urb, &c->curbe, &c->b, &c->d, u)) ||
       ((g & G_CURBE) &&
        !emit_curbe(cmd, ds, &c->p, &c->curbe, &c->b, u, &c->push)) ||
       !alloc_draw_params(cmd, draw, &c->p, u))
      return;

   /* ---- Commands ---- */

   if (g & (G_PROG | G_BIND | G_UNITS | G_CURBE))
      emit_pointers(cmd, ds, &c->urb, &c->curbe, &c->b, u);
   if (g & G_CCOLOR)
      emit_constant_color(cmd, ds);
   if (g & G_CLAMP)
      emit_depth_offset_clamp(cmd, ds, &c->d);

   if (g & G_VE) {
      uint32_t used_bindings;
      if (!emit_vertex_elements(cmd, ds, &c->p, u, &used_bindings))
         return;
      if (used_bindings != c->used_bindings) {
         c->used_bindings = used_bindings;
         g |= G_VB;
      }
   }
   if (g & G_VB) {
      if (!emit_vertex_buffers(cmd, ds, c->used_bindings, u))
         return;
   } else if (u->params_vb != UINT32_MAX &&
              !emit_params_vb(cmd, u->params_vb, u->params)) {
      return;
   }
   if (draw->indexed) {
      if ((g & G_IB) || !c->ib_ok) {
         if (!emit_index_buffer(cmd, ds, draw))
            return;
         c->ib_ok = true;
      }
   } else if (g & G_IB) {
      c->ib_ok = false;
   }
   c->ran = g;

   if (ind == NULL)
      emit_primitive(cmd, ds, draw);
   else
      emit_indirect_primitives(cmd, ds, draw, ind, u);

   if (unlikely(g4vk_debug & G4VK_DEBUG_CAPTURE))
      capture_draw(cmd, ds, draw, ind, &c->p, &c->urb, &c->curbe, &c->b,
                   &c->d, u);
}

static void
emit_draw(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
          struct draw_ctx *c, uint32_t g, const struct g4vk_draw *draw,
          const struct draw_indirect *ind)
{
   /* G4VK_PERF=2: the time spent emitting each draw. */
   if (likely(g4vk_perf < 2)) {
      emit_draw_body(cmd, ds, c, g, draw, ind);
      return;
   }
   const int64_t start = os_time_get_nano();
   emit_draw_body(cmd, ds, c, g, draw, ind);
   cmd->stats.v[G4VK_STAT_draw_ns] += os_time_get_nano() - start;
}

/* Clears, resolves, blits, depth/stencil copies: every group, with a
 * context of their own.  They leave other contents in the emitted copies
 * of the draw state cache, so the next application draw compares every
 * emitted group again.
 */
static void
emit_internal_draw(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                   const struct g4vk_draw *draw)
{
   struct draw_ctx c;
   memset(&c, 0, sizeof(c));
   emit_draw(cmd, ds, &c, G_ALL, draw, NULL);
   cmd->state.dirty |= G4VK_DIRTY_BATCH;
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
 * Vertex strides above the pitch field (STATUS open item 12)
 *
 * VERTEX_BUFFER_STATE.BufferPitch is U11 (PRM V2), maxVertexInputBindingStride
 * is 2048 (the Vulkan 1.1 minimum).  A binding of stride 2048 is repacked
 * for each draw: a CPU job (it runs at submit time, after every GPU command
 * recorded before the draw) copies the attributes of the binding that the
 * draw fetches into a temporary buffer of a legal stride (the attributes
 * packed at 4-byte aligned offsets, at most 16 x 16 bytes), and the draw
 * reads that buffer with the attribute offsets rebased.  Row r of the
 * temporary is vertex (or instance) index r of the source, so the draw's
 * indices and parameters stay as they are.  The rows copied: the vertex
 * range of a non-indexed draw, the instance range of a per-instance
 * binding, the index range found by scanning the index buffer of an indexed
 * draw, every row of the bound range for indirect draws.  The temporary has
 * a row for every index whose attributes lie inside the bound range, so
 * MaxIndex, and with it robustBufferAccess, is as before; at least two rows,
 * the extra ones zero.  Cost: a batch split per such draw and the copy on
 * the CPU through the write-combined maps.
 * ------------------------------------------------------------------------ */

#define VB_PITCH_MAX 2047

static void set_layer_offset(struct g4vk_cmd_buffer *cmd, uint32_t offset);

enum vb_repack_rows {
   VB_ROWS_RANGE,      /* [first, first + count) */
   VB_ROWS_INDICES,    /* the indices of the index buffer range */
   VB_ROWS_ALL,        /* every row of the bound range */
};

struct vb_repack {
   struct g4vk_bo *src, *dst;
   uint64_t src_offset;
   uint32_t src_stride, dst_stride;
   uint32_t rows, alloc_rows;
   uint32_t attr_count;
   struct {
      uint32_t src, dst, size;
   } attr[MESA_VK_MAX_VERTEX_ATTRIBUTES];
   enum vb_repack_rows mode;
   uint32_t first, count;
   struct g4vk_bo *ib;
   uint64_t ib_offset, ib_size;
   uint32_t index_size;
   int32_t vertex_offset;
   bool restart;
   bool check;
};

static uint32_t
vb_read_index(const struct vb_repack *j, const uint8_t *p, uint64_t i)
{
   switch (j->index_size) {
   case 1: return p[i];
   case 2: { uint16_t v; memcpy(&v, p + 2 * i, 2); return v; }
   default: { uint32_t v; memcpy(&v, p + 4 * i, 4); return v; }
   }
}

/* The indices of an indexed draw that fetch row @row of the binding, as an
 * int64 (an index plus the vertex offset), or -1 for a restart index.
 */
static int64_t
vb_index_row(const struct vb_repack *j, const uint8_t *p, uint64_t i)
{
   const uint32_t v = vb_read_index(j, p, i);
   const uint32_t restart = j->index_size == 1 ? 0xff :
                            j->index_size == 2 ? 0xffff : 0xffffffffu;
   if (j->restart && v == restart)
      return -1;
   return (int64_t)v + j->vertex_offset;
}

/* The index buffer range of the draw: its first index, and the number of
 * indices that lie inside the bound index buffer.
 */
static uint64_t
vb_index_count(const struct vb_repack *j, const uint8_t **p)
{
   const uint64_t start = (uint64_t)j->first * j->index_size;
   *p = (const uint8_t *)j->ib->map + j->ib_offset + start;
   if (start >= j->ib_size)
      return 0;
   return MIN2((uint64_t)j->count, (j->ib_size - start) / j->index_size);
}

static void
vb_rows(const struct vb_repack *j, uint64_t *lo, uint64_t *hi)
{
   *lo = 0;
   *hi = j->rows;
   if (j->mode == VB_ROWS_RANGE) {
      *lo = j->first;
      *hi = (uint64_t)j->first + j->count;
   } else if (j->mode == VB_ROWS_INDICES) {
      const uint8_t *p;
      const uint64_t n = vb_index_count(j, &p);
      int64_t min = INT64_MAX, max = -1;
      for (uint64_t i = 0; i < n; i++) {
         const int64_t r = vb_index_row(j, p, i);
         if (r < 0)
            continue;
         min = MIN2(min, r);
         max = MAX2(max, r);
      }
      *lo = max < 0 ? 0 : (uint64_t)min;
      *hi = max < 0 ? 0 : (uint64_t)max + 1;
   }
   *hi = MIN2(*hi, (uint64_t)j->rows);
   *lo = MIN2(*lo, *hi);
}

static void
vb_copy_row(const struct vb_repack *j, uint64_t r)
{
   const uint8_t *src = (const uint8_t *)j->src->map + j->src_offset +
                        r * j->src_stride;
   uint8_t *dst = (uint8_t *)j->dst->map + r * j->dst_stride;
   for (uint32_t a = 0; a < j->attr_count; a++)
      memcpy(dst + j->attr[a].dst, src + j->attr[a].src, j->attr[a].size);
}

/* G4VK_DEBUG=checkrepack: every row the draw fetches (each index of an
 * indexed draw, found again from the index buffer) compared with the
 * source attribute it stands for.
 */
static void
vb_check(const struct vb_repack *j)
{
   uint64_t fetched = 0, bad = 0;
   const uint8_t *p = NULL;
   const uint64_t n = j->mode == VB_ROWS_INDICES ? vb_index_count(j, &p) :
                      j->mode == VB_ROWS_RANGE ? j->count : j->rows;
   for (uint64_t i = 0; i < n; i++) {
      const int64_t r = j->mode == VB_ROWS_INDICES ? vb_index_row(j, p, i) :
                        j->mode == VB_ROWS_RANGE ? (int64_t)j->first + (int64_t)i :
                        (int64_t)i;
      if (r < 0 || r >= j->rows)
         continue;
      fetched++;
      const uint8_t *src = (const uint8_t *)j->src->map + j->src_offset +
                           (uint64_t)r * j->src_stride;
      const uint8_t *dst = (const uint8_t *)j->dst->map +
                           (uint64_t)r * j->dst_stride;
      for (uint32_t a = 0; a < j->attr_count; a++) {
         if (memcmp(dst + j->attr[a].dst, src + j->attr[a].src,
                    j->attr[a].size) != 0)
            bad++;
      }
   }
   /* The rows past the source's are zero. */
   uint64_t tail_bad = 0;
   for (uint64_t b = (uint64_t)j->rows * j->dst_stride;
        b < (uint64_t)j->alloc_rows * j->dst_stride; b++)
      tail_bad += ((const uint8_t *)j->dst->map)[b] != 0;
   mesa_log(bad || tail_bad ? MESA_LOG_ERROR : MESA_LOG_INFO, MESA_LOG_TAG,
      "g4vk: checkrepack: stride %u -> %u, %u attributes, %u rows, "
      "%" PRIu64 " fetches checked, %" PRIu64 " attribute mismatches, "
      "%" PRIu64 " nonzero tail bytes", j->src_stride, j->dst_stride,
      j->attr_count, j->rows, fetched, bad, tail_bad);
}

static VkResult
vb_repack_execute(struct g4vk_device *device, void *data)
{
   const struct vb_repack *j = data;
   if (j->alloc_rows > j->rows) {
      memset((uint8_t *)j->dst->map + (uint64_t)j->rows * j->dst_stride, 0,
             (uint64_t)(j->alloc_rows - j->rows) * j->dst_stride);
   }
   uint64_t lo, hi;
   vb_rows(j, &lo, &hi);
   for (uint64_t r = lo; r < hi; r++)
      vb_copy_row(j, r);
   if (unlikely(j->check))
      vb_check(j);
   return VK_SUCCESS;
}

static void
vb_repack_destroy(struct g4vk_device *device, void *data)
{
   vk_free(&device->vk.alloc, data);
}

/* @ds with every binding of a stride above the pitch field that an
 * attribute reads repacked for @draw (NULL: an indirect draw), in @out; @ds
 * itself if there is none.  NULL on failure (recorded on @cmd).
 */
static const struct draw_state *
vb_repack(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
          const struct g4vk_draw *draw, struct draw_state *out)
{
   /* The per-draw cost when nothing is repacked: one test. */
   if (likely((ds->big_strides & ds->bindings_used) == 0))
      return ds;
   uint32_t todo = 0;
   u_foreach_bit(a, ds->attribs_valid) {
      const uint32_t b = ds->ve[a].binding;
      if (ds->vb[b].stride > VB_PITCH_MAX && ds->vb[b].bo != NULL)
         todo |= BITFIELD_BIT(b);
   }
   if (likely(todo == 0))
      return ds;

   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   *out = *ds;
   u_foreach_bit(b, todo) {
      const struct draw_vb *vb = &ds->vb[b];
      struct vb_repack *j = vk_zalloc(&device->vk.alloc, sizeof(*j), 8,
                                      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (j == NULL) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }
      uint32_t packed = 0, src_end = 0;
      u_foreach_bit(a, ds->attribs_valid) {
         if (ds->ve[a].binding != b)
            continue;
         const uint32_t size = isl_format_get_layout(ds->ve[a].format)->bpb / 8;
         j->attr[j->attr_count].src = ds->ve[a].offset;
         j->attr[j->attr_count].dst = packed;
         j->attr[j->attr_count].size = size;
         j->attr_count++;
         out->ve[a].offset = packed;
         packed += align(size, 4);
         src_end = MAX2(src_end, ds->ve[a].offset + size);
      }
      j->src = vb->bo;
      j->src_offset = vb->offset;
      j->src_stride = vb->stride;
      j->dst_stride = MAX2(packed, 4);
      const uint64_t rows = vb->size >= src_end ?
         (vb->size - src_end) / vb->stride + 1 : 0;
      j->rows = (uint32_t)MIN2(rows, UINT32_MAX / j->dst_stride);
      j->alloc_rows = MAX2(j->rows, 2);
      j->check = (g4vk_debug & G4VK_DEBUG_CHECKREPACK) != 0;
      if (draw == NULL) {
         j->mode = VB_ROWS_ALL;
      } else if (vb->per_instance) {
         j->mode = VB_ROWS_RANGE;
         j->first = draw->first_instance;
         j->count = draw->instance_count;
      } else if (draw->indexed) {
         const struct g4vk_ib_binding *ib = &cmd->state.ib;
         j->mode = VB_ROWS_INDICES;
         j->first = draw->first;
         j->count = draw->vertex_count;
         j->ib = ib->bo;
         j->ib_offset = ib->offset;
         j->ib_size = ib->size;
         j->index_size = ib->type == VK_INDEX_TYPE_UINT8_KHR ? 1 :
                         ib->type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
         j->vertex_offset = draw->vertex_offset;
         j->restart = ds->primitive_restart;
      } else {
         j->mode = VB_ROWS_RANGE;
         j->first = draw->first;
         j->count = draw->vertex_count;
      }

      VkResult result = g4vk_bo_map(device, j->src);
      if (result == VK_SUCCESS && j->mode == VB_ROWS_INDICES) {
         result = j->ib == NULL ? VK_ERROR_UNKNOWN : g4vk_bo_map(device, j->ib);
      }
      j->dst = result == VK_SUCCESS ?
         g4vk_cmd_buffer_temp_bo(cmd, (uint64_t)j->alloc_rows * j->dst_stride) :
         NULL;
      if (j->dst != NULL)
         result = g4vk_bo_map(device, j->dst);
      if (result != VK_SUCCESS || j->dst == NULL) {
         if (j->mode == VB_ROWS_INDICES && j->ib == NULL)
            refuse(cmd, "an indexed draw without an index buffer");
         else if (result != VK_SUCCESS)
            vk_command_buffer_set_error(&cmd->vk, result);
         vk_free(&device->vk.alloc, j);
         return NULL;
      }

      out->vb[b] = (struct draw_vb) {
         .bo = j->dst,
         .offset = 0,
         .size = (uint64_t)j->alloc_rows * j->dst_stride,
         .stride = j->dst_stride,
         .per_instance = vb->per_instance,
      };
      const struct g4vk_cpu_job job = {
         .execute = vb_repack_execute,
         .destroy = vb_repack_destroy,
         .data = j,
      };
      if (!g4vk_cmd_buffer_add_cpu_job(cmd, &job))
         return NULL;
      g4vk_stat_cmd(cmd, vb_repacks, 1);
   }
   /* What the batch holds now is the repacked state: the next draw runs
    * every group (it repacks again, or reads the bindings as bound).
    */
   cmd->state.dirty |= G4VK_DIRTY_ALL;
   return out;
}

/* ------------------------------------------------------------------------
 * Computed depth into a layer or level other than 0 (STATUS open item 16)
 *
 * An application pixel shader computing depth into a depth surface at
 * Minimum Array Element or LOD other than 0 hung the G45 (measured, see
 * emit_wm_unit); at layer 0 of level 0 it does not, and neither does the
 * driver's internal depth write (ds_write) at layers 1-15 and LODs 1-6.  So
 * before the first such draw of a rendering, the attachment's layer (per
 * view in multiview) is copied into a single-level, single-layer
 * temporary of the level's size (render area only; depth, and stencil when
 * the rendering has a stencil attachment) through the depth/stencil copy
 * path (ds_read + ds_write and the stencil passes, genX_blt.c), and every
 * later draw and clear of that layer in the rendering goes to the
 * temporary (emit_framebuffer).  The rendering's end or suspension copies
 * it back the same way (genX(cmd_buffer_ds_redirect_end)); a resumed
 * rendering redirects again at its first such draw.  Cost: two copies per
 * rendering and layer that has such draws.  Load-op clears happened in the
 * real layer before the copy in; vkCmdClearAttachments after it clear the
 * temporary.  4-sample attachments: the temporary is a 4-sample image
 * (its 2W x 2H surface).  Input attachments read the real layer, which
 * equals the temporary while depth writes are off (the only way a pass may
 * read the depth attachment it renders to).
 * ------------------------------------------------------------------------ */

/* A single-level, single-layer depth/stencil image like level @level of
 * @real, on a temporary BO of @cmd.
 */
static struct g4vk_image *
ds_temp_create(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *real,
               uint32_t level)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_image *t = vk_zalloc(&cmd->vk.pool->alloc, sizeof(*t), 8,
                                    VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (t == NULL ||
       !g4vk_dynarray_push(&cmd->temp_images, struct g4vk_image *, t)) {
      if (t != NULL)
         vk_free(&cmd->vk.pool->alloc, t);
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   const struct isl_surf_init_info info = {
      .dim = ISL_SURF_DIM_2D,
      .format = real->surf.format,
      .width = u_minify(real->surf.logical_level0_px.width, level),
      .height = u_minify(real->surf.logical_level0_px.height, level),
      .depth = 1,
      .levels = 1,
      .array_len = 1,
      .samples = 1,
      .usage = real->surf.usage,
      .tiling_flags = 1u << real->surf.tiling,
   };
   if (!isl_surf_init_s(&device->physical->isl_dev, &t->surf, &info)) {
      refuse(cmd, "a depth/stencil temporary ISL cannot lay out");
      return NULL;
   }
   t->bo = g4vk_cmd_buffer_temp_bo(cmd, t->surf.size_B);
   if (t->bo == NULL)
      return NULL;
   t->offset = 0;
   t->vk.image_type = VK_IMAGE_TYPE_2D;
   t->vk.format = real->vk.format;
   t->vk.aspects = real->vk.aspects;
   t->vk.usage = real->vk.usage;
   t->vk.samples = real->vk.samples;
   t->vk.extent = vk_image_mip_level_extent(&real->vk, level);
   t->vk.extent.depth = 1;
   t->vk.mip_levels = 1;
   t->vk.array_layers = 1;
   return t;
}

/* Copies the render area of depth layer @layer of the current rendering
 * between the attachment and @temp (@in: into the temporary).  The draws of
 * the copy leave the rendering as it is (meta_begin).
 */
static void
ds_redirect_copy(struct g4vk_cmd_buffer *cmd, struct g4vk_image *temp,
                 uint32_t layer, bool in)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   struct g4vk_image *real = r->ds.image;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
   if (r->has_stencil && vk_format_has_stencil(real->vk.format))
      aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
   const VkExtent3D ext = vk_image_mip_level_extent(&real->vk, r->ds.level);
   const int32_t x0 = MAX2(r->area.offset.x, 0);
   const int32_t y0 = MAX2(r->area.offset.y, 0);
   const int64_t x1 = MIN2((int64_t)r->area.offset.x + r->area.extent.width,
                           (int64_t)ext.width);
   const int64_t y1 = MIN2((int64_t)r->area.offset.y + r->area.extent.height,
                           (int64_t)ext.height);
   if (x1 <= x0 || y1 <= y0)
      return;
   const VkImageCopy2 region = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
      .srcSubresource = {
         .aspectMask = aspects,
         .mipLevel = in ? r->ds.level : 0,
         .baseArrayLayer = in ? layer : 0,
         .layerCount = 1,
      },
      .srcOffset = { x0, y0, 0 },
      .dstSubresource = {
         .aspectMask = aspects,
         .mipLevel = in ? 0 : r->ds.level,
         .baseArrayLayer = in ? 0 : layer,
         .layerCount = 1,
      },
      .dstOffset = { x0, y0, 0 },
      .extent = { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1 },
   };
   /* The rendering so far reaches memory and the sampler sees it. */
   genX(cmd_buffer_emit_barrier)(cmd);
   genX(cmd_buffer_copy_image)(cmd, in ? real : temp, in ? temp : real,
                               &region);
   genX(cmd_buffer_emit_barrier)(cmd);
}

/* The depth layer the next application draw renders to (attachment layer
 * plus layer offset) is redirected if the bound pixel shader computes
 * depth and the layer or level is not 0 (and not a face of a cube-layout
 * image, which is reached through tile offsets).  False on failure.
 */
static bool
ds_redirect_begin(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_rendering *r = &cmd->state.rendering;
   const struct g4vk_shader *fs = cmd->state.fs;
   if (r->ds.image == NULL || !r->has_depth || fs == NULL ||
       !(fs->nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) ||
       unlikely(g4vk_debug & G4VK_DEBUG_XDEPTHLAYER))
      return true;
   const uint32_t layer = r->ds.layer + r->layer_offset;
   if ((r->ds.level == 0 && layer == 0) ||
       r->ds.image->surf.dim_layout == ISL_DIM_LAYOUT_GFX4_3D ||
       ds_redirect_temp(r, layer) != NULL)
      return true;
   if (r->ds_redirect_count == ARRAY_SIZE(r->ds_redirect)) {
      /* Not reachable: one layer per view, maxMultiviewViewCount views. */
      refuse(cmd, "a pixel shader computing depth into more depth layers "
                  "than views");
      return false;
   }

   struct g4vk_image *temp = ds_temp_create(cmd, r->ds.image, r->ds.level);
   if (temp == NULL)
      return false;
   ds_redirect_copy(cmd, temp, layer, true);
   r->ds_redirect[r->ds_redirect_count].layer = layer;
   r->ds_redirect[r->ds_redirect_count].temp = temp;
   r->ds_redirect_count++;
   /* Another depth buffer. */
   cmd->state.fb_emitted = false;
   cmd->state.dirty |= G4VK_DIRTY_ALL;
   g4vk_stat_cmd(cmd, ds_redirects, 1);
   return !vk_command_buffer_has_error(&cmd->vk);
}

/* ds_redirect_begin for every view of the next application draw. */
static bool
ds_redirect_draw(struct g4vk_cmd_buffer *cmd)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   const struct g4vk_shader *fs = cmd->state.fs;
   if (likely(r->ds.image == NULL || !r->has_depth || fs == NULL ||
              !(fs->nir->info.outputs_written &
                BITFIELD64_BIT(FRAG_RESULT_DEPTH))))
      return true;
   if (r->view_mask == 0)
      return ds_redirect_begin(cmd);
   bool ok = true;
   u_foreach_bit(view, r->view_mask) {
      set_layer_offset(cmd, view);
      ok = ok && ds_redirect_begin(cmd);
   }
   set_layer_offset(cmd, 0);
   return ok;
}

/* ------------------------------------------------------------------------
 * Shadow copies
 *
 * A 2D or 2D-array view of several faces or levels of a native cube image
 * (struct g4vk_image_view::shadowed) samples the image's 2D-array shadow.
 * Before an application draw whose VS or FS reads such a view, the image is
 * copied into the shadow with the BLT (every level and face: XY_SRC_COPY_BLT
 * per face and level, genX(cmd_buffer_copy_image), whose draw fallback for
 * wide pitches leaves the pass's rendering alone too), between barriers that
 * flush the render cache before and invalidate the texture cache after.
 * The copy is skipped when the same command buffer copied the image since
 * the last barrier or rendering begin/end (state.shadow_epoch): valid
 * usage orders every write of an image before such a read with one of
 * those.  Draws without such a view pay one atomic read
 * (device->shadow_views).  Cost when it triggers: the image's size in BLT
 * bandwidth plus two full barriers per draw-and-epoch, and every state group
 * of the draw again.
 * ------------------------------------------------------------------------ */

static bool
shadow_synced(const struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image)
{
   util_dynarray_foreach(&cmd->shadow_synced, struct g4vk_shadow_sync, s) {
      if (s->image == image && s->epoch == cmd->state.shadow_epoch)
         return true;
   }
   return false;
}

static bool
shadow_copy(struct g4vk_cmd_buffer *cmd, struct g4vk_image *image)
{
   struct g4vk_image shadow;
   g4vk_image_shadow_alias(image, &shadow);
   /* The barriers of the copy order no application write. */
   const uint32_t epoch = cmd->state.shadow_epoch;
   genX(cmd_buffer_emit_barrier)(cmd);
   for (uint32_t l = 0; l < image->vk.mip_levels; l++) {
      const VkExtent3D ext = vk_image_mip_level_extent(&image->vk, l);
      const VkImageCopy2 region = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0,
                             image->vk.array_layers },
         .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0,
                             image->vk.array_layers },
         .extent = { ext.width, ext.height, 1 },
      };
      genX(cmd_buffer_copy_image)(cmd, image, &shadow, &region);
      if (vk_command_buffer_has_error(&cmd->vk))
         return false;
   }
   genX(cmd_buffer_emit_barrier)(cmd);
   cmd->state.shadow_epoch = epoch;
   const struct g4vk_shadow_sync s = {
      .image = image,
      .epoch = epoch,
   };
   if (!g4vk_dynarray_push(&cmd->shadow_synced, struct g4vk_shadow_sync, s)) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return false;
   }
   return true;
}

/* The shadow copies the next application draw needs.  False on failure. */
static bool
shadow_sync_draw(struct g4vk_cmd_buffer *cmd)
{
   if (likely(p_atomic_read(&g4vk_cmd_buffer_device(cmd)->shadow_views) == 0))
      return true;
   const struct g4vk_shader *stages[2] = { cmd->state.vs, cmd->state.fs };
   bool copied = false;
   for (uint32_t s = 0; s < 2; s++) {
      if (stages[s] == NULL)
         continue;
      const struct g4vk_bind_map *map = &stages[s]->bind;
      for (uint32_t i = 0; i < map->surface_count; i++) {
         const struct g4vk_bind_entry *e = &map->surfaces[i];
         if (e->kind != G4VK_BIND_TEXTURE || e->set >= G4VK_MAX_SETS)
            continue;
         /* (A set that is not bound is refused by the draw itself.) */
         const struct g4vk_descriptor_set *set = cmd->state.desc.sets[e->set];
         if (set == NULL || e->binding >= set->layout->binding_count)
            continue;
         const struct g4vk_descriptor_set_binding_layout *bl =
            &set->layout->bindings[e->binding];
         if (e->element >= bl->descriptor_count)
            continue;
         const struct g4vk_image_view *view =
            set->descriptors[bl->descriptor_index + e->element].image.image_view;
         if (view == NULL || !view->shadowed)
            continue;
         struct g4vk_image *image =
            container_of(view->vk.image, struct g4vk_image, vk);
         if (shadow_synced(cmd, image))
            continue;
         if (!shadow_copy(cmd, image))
            return false;
         copied = true;
      }
   }
   if (copied) {
      /* Conservative after BLTs alone, which change no 3D state (a draw
       * fallback has marked both already, meta_end).
       */
      cmd->state.fb_emitted = false;
      cmd->state.dirty |= G4VK_DIRTY_ALL;
   }
   return true;
}

void
genX(cmd_buffer_ds_redirect_end)(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_rendering *r = &cmd->state.rendering;
   for (uint32_t i = 0; i < r->ds_redirect_count; i++) {
      ds_redirect_copy(cmd, r->ds_redirect[i].temp, r->ds_redirect[i].layer,
                       false);
   }
   /* The attachment's own layers again: another depth buffer. */
   r->ds_redirect_count = 0;
   cmd->state.fb_emitted = false;
   cmd->state.dirty |= G4VK_DIRTY_ALL;
}

/* ------------------------------------------------------------------------
 * Dirty tracking (the early-out of application draws)
 *
 * An application draw re-derives only the groups (G_*) whose inputs changed
 * since the last application draw; with nothing changed it emits the draw
 * parameters, their vertex buffer and 3DPRIMITIVE only.  Underneath, every
 * group that runs is still the compare-based draw state cache, so a dirty
 * bit set too often costs time, never correctness; a dirty bit missing is
 * the one error this adds.  G4VK_DEBUG=nodirty runs every group for every
 * draw (as before); G4VK_DEBUG=checkdirty (always in buildtype=debug)
 * rebuilds the whole state after every draw that skipped a group and aborts
 * with the name of the first group that differs from what is in force
 * (check_draw).
 *
 * Correctness argument: every input of every group, the entry points that
 * change it, and how the change reaches the draw.  "fill" names the part of
 * struct draw_state filled from it (fill_app_state, F_*); groups in
 * brackets are added only when the group before them comes out different
 * (emit_draw_body).
 *
 *  input                     changed by                  reaches the draw as
 *  ------------------------  --------------------------  -------------------------
 *  state.vs / state.fs       vkCmdBindPipeline,          G4VK_DIRTY_SHADERS
 *                            vkCmdBindShadersEXT          (compare-and-set,
 *                            (g4vk_cmd_bind_shaders)      g4vk_shader.c):
 *                                                         F_SHADERS; G_PROG,
 *                                                         G_BIND, G_UNITS,
 *                                                         G_CURBE, G_CLAMP,
 *                                                         G_VE, G_VB
 *  dynamic state, by         vkCmdSet*, vkCmdBindPipeline dyn->dirty (the
 *  MESA_VK_DYNAMIC_* (the    (vk_cmd_set_dynamic_         runtime compares
 *  switch in dirty_groups)   graphics_state copies only   before it sets a
 *                            what differs)                bit), dirty_groups:
 *    VI, VI_BINDINGS_VALID,                               F_VI | F_VB; G_VE, G_VB
 *    VI_BINDING_STRIDES
 *    IA_*                                                 F_IA; G_PROG, G_UNITS,
 *                                                         G_CLAMP, G_IB
 *    VP_VIEWPORT(S|_COUNT),                               F_VP; G_VP, G_PROG
 *    VP_SCISSOR(S|_COUNT)                                 (flip_y, unfilled bias)
 *    RS_* read by fill                                    F_RS; G_PROG, G_UNITS,
 *                                                         G_CLAMP
 *    MS_RASTERIZATION_SAMPLES,                            F_MS; G_PROG (a sample
 *    MS_SAMPLE_MASK, MS_ALPHA_*                           count change of a pass
 *                                                         without attachments
 *                                                         also clears fb_emitted)
 *    DS_*                                                 F_DS; G_PROG, G_UNITS
 *    CB_* but BLEND_CONSTANTS                             F_CB; G_BIND (RT
 *                                                         surfaces), G_UNITS
 *    CB_BLEND_CONSTANTS                                   F_CC; G_CCOLOR
 *    state not read by g4vk                               nothing (listed)
 *    anything else                                        fill all; all groups
 *  rendering (attachments,   vkCmdBeginRendering, End-   G4VK_DIRTY_ALL from
 *  size, samples, layer      Rendering (render passes    rendering_begin/_end
 *  offset, origin)           and subpasses through the   (clears at the start
 *                            runtime)                    emit the framebuffer
 *                                                         before the first
 *                                                         draw); fill all
 *                            internal draws (meta_begin, state.fb_emitted false
 *                            meta_end),
 *                            set_layer_offset (multiview (every other writer of
 *                            and layered clears), the    state.rendering clears
 *                            F_MS sample count of a      it; prepare_app_draw):
 *                            pass without attachments    fill all; all groups
 *  descriptor sets, their    vkCmdBindDescriptorSets     G4VK_DIRTY_DESC (sets,
 *  serials (contents) and    (bind_descriptor_sets)      serials and offsets
 *  dynamic offsets                                       compared): G_BIND,
 *                                                         G_PROG if the shaders'
 *                                                         variant keys read
 *                                                         descriptors (texture
 *                                                         bits, UBO push masks),
 *                                                         G_CURBE if the
 *                                                         programs in force push
 *                                                         UBO ranges (their
 *                                                         source: buffer, offset,
 *                                                         dynamic offset, range)
 *  device-writable alias     vkBindBufferMemory2 of a    device->ubo_alias_gen
 *  over a pushable UBO's     writable buffer, vkBind-    moved since G_PROG ran,
 *  memory (g4vk_memory.c)    ImageMemory2                checked by every draw
 *                                                         while programs push:
 *                                                         G4VK_DIRTY_DESC
 *  adaptive UBO push choice  the draw's size, the        ubo_adapt_draw
 *  (ubo_adapt.cur_pull, read prepare_app_draw estimate   (prepare_app_draw):
 *  by ubo_push_mask)         ("Adaptive UBO push")       G4VK_DIRTY_UBO_CHOICE
 *                                                         when it changes:
 *                                                         G_PROG, G_CURBE; while
 *                                                         it pulls, a descriptor
 *                                                         bind runs G_PROG only
 *                                                         if texture_key reads
 *                                                         descriptors
 *  push constants            vkCmdPushConstants          G4VK_DIRTY_PUSH
 *                                                         (memcmp): G_CURBE
 *  vertex buffers            vkCmdBindVertexBuffers      G4VK_DIRTY_VB: F_VB;
 *                                                         G_VB
 *  index buffer              vkCmdBindIndexBuffer        G4VK_DIRTY_IB: G_IB
 *  occlusion statistics      vkCmdBegin/EndQuery         G4VK_DIRTY_STATS (on
 *                            (g4vk_query.c)              0 <-> 1): F_STATS;
 *                                                         G_PROG, G_UNITS
 *  emitted copies, state BO  reset, segment split (indi- G4VK_DIRTY_BATCH from
 *  offsets, binding-cache    rect draws, CPU jobs: events, g4vk_cmd_buffer_
 *  epoch                     compute), state BO switch,  invalidate_gfx, and
 *                            render context, STATE_BASE_ from every internal
 *                            ADDRESS, framebuffer        draw (emit_internal_
 *                            emission; internal draws    draw): every emitted
 *                            (clears, resolves, blits,   group (G_EMITTED), by
 *                            lowered copies)             compare
 *  recording start           vkBeginCommandBuffer, reset G4VK_DIRTY_ALL
 *
 * Derived inputs (emit_draw_body): G_PROG coming out different adds
 * G_BIND, G_UNITS, G_CURBE, G_CLAMP, G_VE, G_VB; viewport offsets that
 * moved add G_UNITS; binding-table entry counts or sampler offsets that
 * moved add G_UNITS (binding-table offsets are read only by
 * BINDING_TABLE_POINTERS, in the pointer group that G_BIND runs), buffer
 * sizes that changed add G_CURBE; vertex elements that
 * read other bindings add G_VB.  The pointer group runs with any of G_PROG,
 * G_BIND, G_UNITS, G_CURBE.
 *
 * Inputs of G_PROG without an entry of their own: the varying linking of
 * the VS and FS variants (g4vk_prog_key.c: drop_outputs, flat_inputs) is
 * a function of state.vs and state.fs alone (G4VK_DIRTY_SHADERS; the
 * program signature holds both); the URB layout's hysteresis reads the
 * layout of the previous application draw, which only G_PROG writes
 * (compute_urb_layout; check_draw passes the layout in force).
 *
 * Not inputs: pipeline barriers and MI_FLUSH (no group reads them, and
 * the cache keeps its state across them as before), BLT commands, queries'
 * PIPE_CONTROLs (a render context they emit invalidates), descriptor
 * contents of a bound set changed without a new bind (invalid usage; the
 * serial is compared at the next bind), compute dispatches (CPU jobs:
 * a segment split).  Secondary command buffers record into the runtime's
 * command queue and are replayed through the same entry points.  Multiview
 * draws re-emit the framebuffer per view, so every view runs every
 * emitted group.
 * ------------------------------------------------------------------------ */

/* The parts of struct draw_state fill_app_state() fills. */
#define F_SHADERS (1u << 0)   /* vs, fs, push, desc */
#define F_STATS   (1u << 1)
#define F_MS      (1u << 2)
#define F_IA      (1u << 3)
#define F_VP      (1u << 4)
#define F_RS      (1u << 5)
#define F_DS      (1u << 6)
#define F_CB      (1u << 7)   /* render targets, write masks, blending */
#define F_CC      (1u << 8)   /* blend constants */
#define F_VI      (1u << 9)   /* vertex attributes, binding strides, rates */
#define F_VB      (1u << 10)  /* vertex buffer objects, offsets, sizes */
#define F_ALL     ((1u << 11) - 1)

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

static void
fill_vertex_buffers(struct g4vk_cmd_buffer *cmd, struct draw_state *ds)
{
   u_foreach_bit(b, cmd->vk.dynamic_graphics_state.vi->bindings_valid) {
      const struct g4vk_vb_binding *vb = &cmd->state.vb[b];
      ds->vb[b].bo = vb->bo;
      ds->vb[b].offset = vb->offset;
      ds->vb[b].size = vb->size;
   }
}

/* The parts @f (F_*) of @ds, from the bound state and the dynamic state.
 * Every part writes all of its fields, so that a part filled again equals
 * the part of a fresh fill (F_ALL, from zero: what check_draw compares).
 */
static bool
fill_app_state(struct g4vk_cmd_buffer *cmd, struct draw_state *ds, uint32_t f)
{
   const struct vk_dynamic_graphics_state *dyn =
      &cmd->vk.dynamic_graphics_state;

   if (f == F_ALL)
      memset(ds, 0, sizeof(*ds));

   if (f & F_STATS)
      ds->statistics = cmd->state.occlusion_active > 0;
   if (f & F_MS) {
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
   }
   if (f & F_SHADERS) {
      ds->vs = cmd->state.vs;
      ds->fs = cmd->state.fs;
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
   }

   if (f & F_IA) {
      if (!translate_topology(dyn->ia.primitive_topology, &ds->topology,
                              &ds->reduced)) {
         refuse(cmd, "adjacency or patch topologies");
         return false;
      }
      ds->primitive_restart = dyn->ia.primitive_restart_enable;
   }

   if (f & F_VP) {
      if (dyn->vp.viewport_count < 1 || dyn->vp.scissor_count < 1) {
         refuse(cmd, "a draw without a viewport or scissor");
         return false;
      }
      ds->viewport = dyn->vp.viewports[0];
      ds->scissor = dyn->vp.scissors[0];
   }

   if (f & F_RS) {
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
   }

   if (f & F_DS) {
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
   }

   if (f & F_CB) {
      /* Colour attachment i is written by FS output location i (no
       * dynamic rendering local read remapping).
       */
      memset(ds->rt_src, 0, sizeof(ds->rt_src));
      memset(ds->write_mask, 0, sizeof(ds->write_mask));
      memset(ds->blend_enable, 0, sizeof(ds->blend_enable));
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
         /* Global factors: those of the first blended attachment (they
          * are all the same without independentBlend).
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
   }
   if (f & F_CC) {
      memcpy(ds->blend_constants, dyn->cb.blend_constants,
             sizeof(ds->blend_constants));
   }

   if (f & F_VI) {
      const struct vk_vertex_input_state *vi = dyn->vi;
      ds->attribs_valid = vi->attributes_valid;
      ds->bindings_used = 0;
      ds->big_strides = 0;
      if (f != F_ALL) {
         memset(ds->ve, 0, sizeof(ds->ve));
         memset(ds->vb, 0, sizeof(ds->vb));
      }
      u_foreach_bit(loc, vi->attributes_valid) {
         const struct vk_vertex_attribute_state *a = &vi->attributes[loc];
         const enum isl_format format = g4vk_get_surface_format(a->format);
         if (format == ISL_FORMAT_UNSUPPORTED) {
            refuse(cmd, "a vertex attribute format without an ISL format");
            return false;
         }
         ds->ve[loc].binding = a->binding;
         ds->ve[loc].format = format;
         ds->ve[loc].offset = a->offset;
         ds->bindings_used |= BITFIELD_BIT(a->binding);
      }
      u_foreach_bit(b, vi->bindings_valid) {
         if (vi->bindings[b].divisor != 1) {
            refuse(cmd, "vertex attribute divisors");
            return false;
         }
         ds->vb[b].stride = dyn->vi_binding_strides[b];
         if (ds->vb[b].stride > VB_PITCH_MAX)
            ds->big_strides |= BITFIELD_BIT(b);
         ds->vb[b].per_instance =
            vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE;
      }
      fill_vertex_buffers(cmd, ds);
   } else if (f & F_VB) {
      fill_vertex_buffers(cmd, ds);
   }
   return true;
}

/* The debug bits under which every application draw runs every group. */
#define DIRTY_OFF_BITS (G4VK_DEBUG_NODIRTY | G4VK_DEBUG_NOSTATECACHE |        \
                        G4VK_DEBUG_CAPTURE)

static inline bool
checkdirty(void)
{
   return MESA_DEBUG || unlikely(g4vk_debug & G4VK_DEBUG_CHECKDIRTY);
}

/* The groups (G_*) and the parts of the draw state (F_* in *@fills) the
 * changes since the last application draw reach (the table above); clears
 * the dirty bits it consumed.  Out of line: only draws after a change get
 * here.
 */
static uint32_t ATTRIBUTE_NOINLINE
dirty_groups(struct g4vk_cmd_buffer *cmd, uint32_t *fills)
{
   struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   const uint32_t d = cmd->state.dirty;
   uint32_t f = 0, g = 0;

   /* The batch bit stays for emit_draw_body, which also sees the ones its
    * own state reservation and prologue set.
    */
   cmd->state.dirty &= G4VK_DIRTY_BATCH;
   if ((d & G4VK_DIRTY_ALL) || !cmd->state.fb_emitted ||
       (g4vk_debug & DIRTY_OFF_BITS)) {
      BITSET_ZERO(dyn->dirty);
      *fills = F_ALL;
      return G_ALL;
   }

   /* New shaders: everything that reads them (the viewports, the blend
    * constants and the index buffer do not).
    */
   if (d & G4VK_DIRTY_SHADERS) {
      f |= F_SHADERS;
      g |= G_PROG | G_PROG_READERS;
   }

   if (d & G4VK_DIRTY_DESC) {
      /* Pulled by the adaptive choice, the variant keys read no UBO
       * descriptors (ubo_push_mask is 0).
       */
      const struct app_draw *ad = app_draw(cmd);
      const bool reads = cmd->state.ubo_adapt.cur_pull ? ad->prog_reads_tex :
                                                         ad->prog_reads_desc;
      g |= G_BIND | (reads ? G_PROG : 0);
      /* Pushed UBO ranges come from the bound buffers at their offsets. */
      if (cmd->state.ubo_push_in_force)
         g |= G_CURBE;
   }
   if (d & G4VK_DIRTY_PUSH)
      g |= G_CURBE;
   /* The other variants ("Adaptive UBO push"); a different variant adds
    * its readers, G_CURBE among them.
    */
   if (d & G4VK_DIRTY_UBO_CHOICE)
      g |= G_PROG | G_CURBE;
   if (d & G4VK_DIRTY_VB) {
      f |= F_VB;
      g |= G_VB;
   }
   if (d & G4VK_DIRTY_IB)
      g |= G_IB;
   if (d & G4VK_DIRTY_STATS) {
      f |= F_STATS;
      g |= G_PROG | G_UNITS;
   }

   unsigned i;
   BITSET_FOREACH_SET(i, dyn->dirty, MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX) {
      switch (i) {
      case MESA_VK_DYNAMIC_VI:
      case MESA_VK_DYNAMIC_VI_BINDINGS_VALID:
      case MESA_VK_DYNAMIC_VI_BINDING_STRIDES:
         f |= F_VI | F_VB;
         g |= G_VE | G_VB;
         break;
      case MESA_VK_DYNAMIC_IA_PRIMITIVE_TOPOLOGY:
      case MESA_VK_DYNAMIC_IA_PRIMITIVE_RESTART_ENABLE:
         f |= F_IA;
         g |= G_PROG | G_UNITS | G_CLAMP | G_IB;
         break;
      case MESA_VK_DYNAMIC_VP_VIEWPORT_COUNT:
      case MESA_VK_DYNAMIC_VP_VIEWPORTS:
      case MESA_VK_DYNAMIC_VP_SCISSOR_COUNT:
      case MESA_VK_DYNAMIC_VP_SCISSORS:
         f |= F_VP;
         g |= G_VP | G_PROG;
         break;
      case MESA_VK_DYNAMIC_RS_DEPTH_CLAMP_ENABLE:
      case MESA_VK_DYNAMIC_RS_DEPTH_CLIP_ENABLE:
      case MESA_VK_DYNAMIC_RS_POLYGON_MODE:
      case MESA_VK_DYNAMIC_RS_CULL_MODE:
      case MESA_VK_DYNAMIC_RS_FRONT_FACE:
      case MESA_VK_DYNAMIC_RS_DEPTH_BIAS_ENABLE:
      case MESA_VK_DYNAMIC_RS_DEPTH_BIAS_FACTORS:
      case MESA_VK_DYNAMIC_RS_LINE_WIDTH:
         f |= F_RS;
         g |= G_PROG | G_UNITS | G_CLAMP;
         break;
      case MESA_VK_DYNAMIC_MS_RASTERIZATION_SAMPLES:
      case MESA_VK_DYNAMIC_MS_SAMPLE_MASK:
      case MESA_VK_DYNAMIC_MS_ALPHA_TO_COVERAGE_ENABLE:
      case MESA_VK_DYNAMIC_MS_ALPHA_TO_ONE_ENABLE:
         f |= F_MS;
         g |= G_PROG;
         break;
      case MESA_VK_DYNAMIC_DS_DEPTH_TEST_ENABLE:
      case MESA_VK_DYNAMIC_DS_DEPTH_WRITE_ENABLE:
      case MESA_VK_DYNAMIC_DS_DEPTH_COMPARE_OP:
      case MESA_VK_DYNAMIC_DS_DEPTH_BOUNDS_TEST_ENABLE:
      case MESA_VK_DYNAMIC_DS_STENCIL_TEST_ENABLE:
      case MESA_VK_DYNAMIC_DS_STENCIL_OP:
      case MESA_VK_DYNAMIC_DS_STENCIL_COMPARE_MASK:
      case MESA_VK_DYNAMIC_DS_STENCIL_WRITE_MASK:
      case MESA_VK_DYNAMIC_DS_STENCIL_REFERENCE:
         f |= F_DS;
         g |= G_PROG | G_UNITS;
         break;
      case MESA_VK_DYNAMIC_CB_LOGIC_OP_ENABLE:
      case MESA_VK_DYNAMIC_CB_LOGIC_OP:
      case MESA_VK_DYNAMIC_CB_ATTACHMENT_COUNT:
      case MESA_VK_DYNAMIC_CB_COLOR_WRITE_ENABLES:
      case MESA_VK_DYNAMIC_CB_BLEND_ENABLES:
      case MESA_VK_DYNAMIC_CB_BLEND_EQUATIONS:
      case MESA_VK_DYNAMIC_CB_WRITE_MASKS:
         f |= F_CB;
         g |= G_BIND | G_UNITS;
         break;
      case MESA_VK_DYNAMIC_CB_BLEND_CONSTANTS:
         f |= F_CC;
         g |= G_CCOLOR;
         break;
      /* Not read by the draw path (rasterizer discard: at the start of the
       * draw entry points, before any of this).
       */
      case MESA_VK_DYNAMIC_IA_PRIMITIVE_RESTART_INDEX:
      case MESA_VK_DYNAMIC_TS_PATCH_CONTROL_POINTS:
      case MESA_VK_DYNAMIC_TS_DOMAIN_ORIGIN:
      case MESA_VK_DYNAMIC_VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE:
      case MESA_VK_DYNAMIC_VP_DEPTH_CLAMP_RANGE:
      case MESA_VK_DYNAMIC_DR_RECTANGLES:
      case MESA_VK_DYNAMIC_DR_MODE:
      case MESA_VK_DYNAMIC_DR_ENABLE:
      case MESA_VK_DYNAMIC_RS_RASTERIZER_DISCARD_ENABLE:
      case MESA_VK_DYNAMIC_RS_CONSERVATIVE_MODE:
      case MESA_VK_DYNAMIC_RS_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE:
      case MESA_VK_DYNAMIC_RS_RASTERIZATION_ORDER_AMD:
      case MESA_VK_DYNAMIC_RS_PROVOKING_VERTEX:
      case MESA_VK_DYNAMIC_RS_RASTERIZATION_STREAM:
      case MESA_VK_DYNAMIC_RS_LINE_MODE:
      case MESA_VK_DYNAMIC_RS_LINE_STIPPLE_ENABLE:
      case MESA_VK_DYNAMIC_RS_LINE_STIPPLE:
      case MESA_VK_DYNAMIC_FSR:
      case MESA_VK_DYNAMIC_MS_SAMPLE_LOCATIONS_ENABLE:
      case MESA_VK_DYNAMIC_MS_SAMPLE_LOCATIONS:
      case MESA_VK_DYNAMIC_DS_DEPTH_BOUNDS_TEST_BOUNDS:
      case MESA_VK_DYNAMIC_RP_MULTIVIEW_MASK:
      case MESA_VK_DYNAMIC_RP_ATTACHMENTS:
      case MESA_VK_DYNAMIC_ATTACHMENT_FEEDBACK_LOOP_ENABLE:
      case MESA_VK_DYNAMIC_COLOR_ATTACHMENT_MAP:
      case MESA_VK_DYNAMIC_INPUT_ATTACHMENT_MAP:
      case MESA_VK_DYNAMIC_CB_BLEND_ADVANCED:
         break;
      default:
         /* A state this table does not know: everything. */
         f = F_ALL;
         g = G_ALL;
         break;
      }
   }
   BITSET_ZERO(dyn->dirty);
   *fills = f;
   return g;
}


/* The parts of struct draw_state, for check_draw's message. */
static const struct {
   const char *name;
   size_t start, end;
} ds_parts[] = {
#define DS_PART(name, first, next) \
   { name, offsetof(struct draw_state, first), offsetof(struct draw_state, next) }
   DS_PART("draw state: shaders", vs, topology),
   DS_PART("draw state: input assembly", topology, viewport),
   DS_PART("draw state: viewport and scissor", viewport, cull_mode),
   DS_PART("draw state: rasterization", cull_mode, depth_test),
   DS_PART("draw state: depth and stencil", depth_test, rt_count),
   DS_PART("draw state: colour blending", rt_count, push),
   DS_PART("draw state: push constant and descriptor pointers", push,
           internal_tex_ss),
   DS_PART("draw state: internal texture", internal_tex_ss, statistics),
   DS_PART("draw state: statistics", statistics, samples),
   DS_PART("draw state: multisampling", samples, attribs_valid),
   { "draw state: vertex input", offsetof(struct draw_state, attribs_valid),
     sizeof(struct draw_state) },
#undef DS_PART
};

/* checkdirty: the inputs of the bindings as the last G_BIND saw them. */
static void
save_binding_inputs(struct g4vk_cmd_buffer *cmd, struct app_draw *a)
{
   a->desc = cmd->state.desc;
   memcpy(a->desc_set_serial, cmd->state.desc_set_serial,
          sizeof(a->desc_set_serial));
   a->rendering = cmd->state.rendering;
}

/* checkdirty, after an application draw that skipped a group: every group
 * rebuilt from the inputs in force and compared with what the batch holds
 * (the draw state cache's compares, cmd->state.dirty_check making them
 * compare-only), the bindings by their inputs.  Aborts on a difference.
 */
static void ATTRIBUTE_NOINLINE
check_draw(struct g4vk_cmd_buffer *cmd, struct app_draw *a,
           const struct g4vk_draw *draw)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   /* Bindings that ran are compared with themselves. */
   if (a->c.ran & G_BIND)
      save_binding_inputs(cmd, a);

   struct draw_state fresh;
   if (!fill_app_state(cmd, &fresh, F_ALL))
      dirty_check_failed("draw state (now refused)");
   for (uint32_t i = 0; i < ARRAY_SIZE(ds_parts); i++) {
      if (memcmp((const char *)&fresh + ds_parts[i].start,
                 (const char *)&a->ds + ds_parts[i].start,
                 ds_parts[i].end - ds_parts[i].start) != 0)
         dirty_check_failed(ds_parts[i].name);
   }

   struct draw_state scaled;
   const struct draw_state *ds =
      scale_draw_state(&cmd->state.rendering, &fresh, &scaled);
   struct draw_programs p;
   if (!genX(draw_get_programs)(cmd, ds, &p))
      dirty_check_failed("programs (now refused)");
   if (!programs_equal(&p, &a->c.p)) {
      mesa_loge("g4vk: checkdirty: programs in force vs %p %p clip %p sf %p "
                "rt %x z %d%d s %d%d; now %p %p %p %p rt %x z %d%d s %d%d "
                "(groups of the draw %#x)",
                (void *)a->c.p.vs, (void *)a->c.p.fs, (void *)a->c.p.clip,
                (void *)a->c.p.sf, a->c.p.color_outputs, a->c.p.depth_test,
                a->c.p.depth_write, a->c.p.stencil_test, a->c.p.stencil_write,
                (void *)p.vs, (void *)p.fs, (void *)p.clip, (void *)p.sf,
                p.color_outputs, p.depth_test, p.depth_write, p.stencil_test,
                p.stencil_write, a->c.ran);
      dirty_check_failed("programs");
   }
   struct urb_layout urb;
   struct curbe_layout curbe;
   if (!compute_layouts(cmd, &p, &a->c.urb, &urb, &curbe) ||
       memcmp(&urb, &a->c.urb, sizeof(urb)) != 0 ||
       memcmp(&curbe, &a->c.curbe, sizeof(curbe)) != 0)
      dirty_check_failed("URB or CURBE layout");

   if (memcmp(&a->desc, &cmd->state.desc, sizeof(a->desc)) != 0 ||
       memcmp(a->desc_set_serial, cmd->state.desc_set_serial,
              sizeof(a->desc_set_serial)) != 0)
      dirty_check_failed("bindings: descriptor sets or dynamic offsets");
   if (memcmp(&a->rendering, &cmd->state.rendering,
              sizeof(a->rendering)) != 0)
      dirty_check_failed("bindings: rendering");

   struct draw_derived d;
   compute_derived(ds, &p, &d);
   if (memcmp(&d, &a->c.d, sizeof(d)) != 0)
      dirty_check_failed("derived unit state (blend, depth writes)");

   struct draw_units u = a->c.u;
   u.units_changed = false;
   u.curbe_changed = false;
   cmd->state.dirty_check = true;
   emit_viewports(cmd, ds, &u);
   if (u.sf_vp != a->c.u.sf_vp || u.clip_vp != a->c.u.clip_vp ||
       u.cc_vp != a->c.u.cc_vp)
      dirty_check_failed("viewport offsets");
   emit_units(cmd, ds, &p, &urb, &curbe, &a->c.b, &d, &u);
   emit_curbe(cmd, ds, &p, &curbe, &a->c.b, &u, NULL);
   emit_pointers(cmd, ds, &urb, &curbe, &a->c.b, &u);
   emit_constant_color(cmd, ds);
   emit_depth_offset_clamp(cmd, ds, &d);
   uint32_t used_bindings;
   emit_vertex_elements(cmd, ds, &p, &u, &used_bindings);
   if (used_bindings != a->c.used_bindings)
      dirty_check_failed("vertex elements: bindings read");
   emit_vertex_buffers(cmd, ds, used_bindings, &u);
   if (draw->indexed)
      emit_index_buffer(cmd, ds, draw);
   cmd->state.dirty_check = false;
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

/* ------------------------------------------------------------------------
 * Adaptive UBO push
 *
 * A pushed UBO range costs per CURBE, a pulled one per vertex.  When a
 * draw's UBO source differs from the last draw's, the push needs another
 * CURBE: a CONSTANT_BUFFER reload on the GPU, and, unless an equal CURBE
 * of the segment is reused (emit_curbe's MRU), a new allocation and a copy
 * at submit.  Pulling instead costs the VS's (and FS's) data-port reads of
 * every vertex (pixel).  So for many small draws that each change the
 * source the pull is cheaper, and for big draws the push.
 *
 * Costs (X200s, hw-int8 and hw-app1 measurements):
 *   UBO_ADAPT_RELOAD_NS 110  GPU CURBE reload per draw (draws 1000 ubo,
 *                            push vs pull: +0.11 ms wait per 1000 draws)
 *   UBO_ADAPT_NEW_NS   1000  a new CURBE and its copy (+0.75 ms record,
 *                            +0.26 ms submit per 1000 draws before the
 *                            copy dedup and the CURBE MRU; an upper bound)
 *   UBO_ADAPT_VERT_NS     4  the pulls per vertex: geom 10000 phong (30000
 *                            vertices, the vkmark phong VS with 12 pulls)
 *                            0.112 ms slower pulled; vkmark's phong model
 *                            draw (43044 vertices) gained 0.68 ms pushed,
 *                            16 ns per vertex.  The lower value is taken, so
 *                            that a draw is called big only when the push
 *                            wins even at the cheapest measured pull.
 *   UBO_ADAPT_SWITCH_NS 2200 switching between the push and pull variants
 *                            reloads the unit states (pipeline-switch cost,
 *                            hw-int6 draws 1000 pipe: about 2.2 us per draw)
 *   UBO_ADAPT_REWRITE_NS 300 a draw that changes only push constants needs a
 *                            new CURBE in either variant, and under the push
 *                            one more copy of the pushed ranges with it
 *                            (hw-int10 draws 1000 pc, push against pull:
 *                            +0.22 ms record and +0.074 ms submit per 1000
 *                            draws; the GPU wait was 0.05 ms lower, which
 *                            the per-vertex pull cost already counts)
 * A draw of at least UBO_ADAPT_BIG_VERTS = (NEW + RELOAD) / VERT = 277
 * vertices x instances always pushes: its pulls cost more than a new CURBE
 * even when every such draw needs one.  Indirect draws (counts unknown at
 * record time) count as big: each starts a segment of its own and writes
 * its CURBE anyway.  vkmark's model draws (43044) and geom 1000 (3000) are
 * big; g4bench draws (3 vertices) and toggle cells (6) are small.
 *
 * Small draws follow one mode per command buffer, kept across recordings,
 * from three decayed estimates (each step: x = x - x/8 + new), updated at
 * every small draw with a descriptor change (G4VK_DIRTY_DESC, the only way
 * a source can change) and after every 64 small-draw vertices without one:
 * push_ns adds RELOAD (a source seen among the last four) or NEW + RELOAD
 * (a new one) when the bound sources' signature changed
 * (genX(draw_ubo_push_sources); the first source of a recording costs
 * nothing, its CURBE is written in either variant);
 * push_ns also adds REWRITE per small draw since the last step whose push
 * constants changed (open item 21; G4VK_DEBUG=nopcrewrite leaves it out);
 * pull_ns adds VERT per small-draw vertex since the last step (draws
 * without a change included); switch_ns adds SWITCH per change between a
 * big and a small draw since the last step (pulling small draws would
 * switch variants there).  Hysteresis: the mode becomes pull when push_ns >
 * 2 (pull_ns + switch_ns) and push again when 2 push_ns < pull_ns +
 * switch_ns, so alternating patterns settle on one variant.
 *
 * The choice of a draw (cur_pull = small and mode pull) is read by
 * ubo_push_mask (genX_draw_programs.c), whose result the program signature
 * includes; a change sets G4VK_DIRTY_UBO_CHOICE, so G_PROG chooses the
 * variants again, with G_CURBE ("Dirty tracking").  While a
 * draw pulls by this choice its variant keys read no UBO descriptors, so a
 * descriptor bind then runs G_PROG only for texture key bits (as with
 * noubopush).  G4VK_DEBUG=noubopushadapt
 * always pushes (the behaviour before), noubopush never.
 * ------------------------------------------------------------------------ */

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

static void ATTRIBUTE_NOINLINE
ubo_adapt_step(struct g4vk_cmd_buffer *cmd, bool desc)
{
   struct g4vk_ubo_adapt *a = &cmd->state.ubo_adapt;
   const uint64_t sig = desc ? genX(draw_ubo_push_sources)(cmd) : a->sig;
   uint64_t push = 0;
   if (!a->have_sig) {
      /* The recording's first source: a CURBE in either variant. */
      a->have_sig = true;
      a->sig = sig;
      a->recent[a->recent_next++ % ARRAY_SIZE(a->recent)] = sig;
   } else if (sig != a->sig) {
      bool seen = false;
      for (uint32_t i = 0; i < ARRAY_SIZE(a->recent); i++)
         seen |= a->recent[i] == sig;
      if (!seen)
         a->recent[a->recent_next++ % ARRAY_SIZE(a->recent)] = sig;
      push = seen ? UBO_ADAPT_RELOAD_NS :
                    UBO_ADAPT_NEW_NS + UBO_ADAPT_RELOAD_NS;
      a->sig = sig;
   }
   if (!(g4vk_debug & G4VK_DEBUG_NOPCREWRITE))
      push += (uint64_t)a->pend_rewrites * UBO_ADAPT_REWRITE_NS;
   a->push_ns = a->push_ns - (a->push_ns >> 3) + push;
   a->pull_ns = a->pull_ns - (a->pull_ns >> 3) +
                a->pend_verts * UBO_ADAPT_VERT_NS;
   a->switch_ns = a->switch_ns - (a->switch_ns >> 3) +
                  (uint64_t)a->switches * UBO_ADAPT_SWITCH_NS;
   a->pend_verts = 0;
   a->pend_rewrites = 0;
   a->switches = 0;
   const uint64_t keep = a->pull_ns + a->switch_ns;
   if (!a->pull && a->push_ns > 2 * keep) {
      a->pull = true;
      g4vk_stat_cmd(cmd, ubo_adapt_flips, 1);
   } else if (a->pull && 2 * a->push_ns < keep) {
      a->pull = false;
      g4vk_stat_cmd(cmd, ubo_adapt_flips, 1);
   }
}

/* The push/pull choice of an application draw of @verts vertices x
 * instances (UINT64_MAX: unknown, an indirect draw).
 */
static ALWAYS_INLINE void
ubo_adapt_draw(struct g4vk_cmd_buffer *cmd, uint64_t verts)
{
   struct g4vk_ubo_adapt *a = &cmd->state.ubo_adapt;
   if (unlikely(cmd->state.dirty & (G4VK_DIRTY_SHADERS | G4VK_DIRTY_ALL))) {
      const struct g4vk_shader *vs = cmd->state.vs, *fs = cmd->state.fs;
      a->active = !(g4vk_debug & (G4VK_DEBUG_NOUBOPUSH |
                                  G4VK_DEBUG_NOUBOPUSHADAPT)) &&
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
         ubo_adapt_step(cmd, desc);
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

/* prepare_app_draw for a draw with something dirty (not inlined: the
 * draws that change nothing stay a short path in the draw entry points).
 */
static ATTRIBUTE_NOINLINE uint32_t
prepare_app_draw_groups(struct g4vk_cmd_buffer *cmd, struct app_draw *a)
{
   uint32_t fills;
   uint32_t g = dirty_groups(cmd, &fills);
   if (fills != 0 && !fill_app_state(cmd, &a->ds, fills)) {
      cmd->state.dirty |= G4VK_DIRTY_ALL;
      return ~0u;
   }
   /* The sample count of a rendering without attachments followed the
    * pipeline (F_MS): a new framebuffer, every group.
    */
   if (unlikely(!cmd->state.fb_emitted) && g != G_ALL) {
      if (!fill_app_state(cmd, &a->ds, F_ALL)) {
         cmd->state.dirty |= G4VK_DIRTY_ALL;
         return ~0u;
      }
      g = G_ALL;
   }
   if (fills & F_SHADERS) {
      a->prog_reads_desc = genX(draw_programs_read_descriptors)(&a->ds, true);
      a->prog_reads_tex = genX(draw_programs_read_descriptors)(&a->ds, false);
   }
   return g;
}

/* The groups an application draw runs, its draw state up to date; ~0u if
 * the draw is refused.
 */
static ALWAYS_INLINE uint32_t
prepare_app_draw(struct g4vk_cmd_buffer *cmd, struct app_draw *a,
                 uint64_t verts)
{
   /* Push or pull the UBO ranges ("Adaptive UBO push"). */
   ubo_adapt_draw(cmd, verts);
   /* UBO range push: a device-writable alias bound over memory of a
    * pushable UBO since the programs in force were chosen ("UBO range
    * push" (a)): choose the variants and the CURBE again.
    */
   if (unlikely(cmd->state.ubo_push_in_force) &&
       p_atomic_read(&g4vk_cmd_buffer_device(cmd)->ubo_alias_gen) !=
       cmd->state.ubo_alias_gen)
      cmd->state.dirty |= G4VK_DIRTY_DESC;
   const BITSET_WORD dyn_dirty = g4vk_cmd_dyn_fold(cmd);
   if (likely((cmd->state.dirty & ~G4VK_DIRTY_BATCH) == 0 && dyn_dirty == 0 &&
              cmd->state.fb_emitted && !(g4vk_debug & DIRTY_OFF_BITS)))
      return 0;
   return prepare_app_draw_groups(cmd, a);
}

/* After an application draw that ran @g. */
static inline void
finish_app_draw(struct g4vk_cmd_buffer *cmd, struct app_draw *a, uint32_t g,
                const struct g4vk_draw *draw)
{
   /* By what ran: the batch bit adds groups to a clean draw. */
   if ((a->c.ran & G_ALL) == 0)
      g4vk_stat_cmd(cmd, dirty_fast, 1);
   else if ((a->c.ran & G_ALL) != G_ALL)
      g4vk_stat_cmd(cmd, dirty_partial, 1);
   if (vk_command_buffer_has_error(&cmd->vk)) {
      cmd->state.dirty |= G4VK_DIRTY_ALL;
      return;
   }
   if (unlikely(checkdirty()) && cmd->state.rendering.view_mask == 0) {
      if ((a->c.ran & G_ALL) != G_ALL)
         check_draw(cmd, a, draw);
      else
         save_binding_inputs(cmd, a);
   }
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

   /* Computed depth into a depth layer or level other than 0: the layer
    * through a layer-0 temporary, copied in here (before the draw state).
    */
   if (!ds_redirect_draw(cmd))
      return;
   /* Views of several faces or levels of a native cube image: their
    * shadow copied in here (before the draw state).
    */
   if (!shadow_sync_draw(cmd))
      return;

   struct app_draw *a = app_draw(cmd);
   uint32_t g = prepare_app_draw(cmd, a, (uint64_t)draw->vertex_count *
                                               draw->instance_count);
   if (g == ~0u)
      return;

   /* Bindings of stride 2048: repacked by a CPU job (a batch split), every
    * group again.
    */
   struct draw_state repacked;
   const struct draw_state *ds = vb_repack(cmd, &a->ds, draw, &repacked);
   if (ds == NULL)
      return;
   if (ds != &a->ds)
      g = G_ALL;

   /* Multiview: one draw per view, gl_ViewIndex in CURBE, the
    * attachments at layer + view.
    */
   if (likely(cmd->state.rendering.view_mask == 0)) {
      emit_draw(cmd, ds, &a->c, g, draw, NULL);
      g4vk_stat_cmd(cmd, draws, 1);
   } else {
      u_foreach_bit(view, draw_views(cmd)) {
         set_layer_offset(cmd, view);
         emit_draw(cmd, ds, &a->c, g, draw, NULL);
         g4vk_stat_cmd(cmd, draws, 1);
      }
      set_layer_offset(cmd, 0);
   }
   finish_app_draw(cmd, a, g, draw);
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

   if (!ds_redirect_draw(cmd) || !shadow_sync_draw(cmd))
      return;

   struct app_draw *a = app_draw(cmd);
   /* Counts unknown at record time: big ("Adaptive UBO push"). */
   uint32_t g = prepare_app_draw(cmd, a, UINT64_MAX);
   if (g == ~0u)
      return;

   /* Bindings of stride 2048: every row of the bound range repacked (the
    * draw parameters are not known before submit), in the CPU jobs right
    * before this draw's segment.
    */
   struct draw_state repacked;
   const struct draw_state *ds = vb_repack(cmd, &a->ds, NULL, &repacked);
   if (ds == NULL)
      return;
   if (ds != &a->ds)
      g = G_ALL;

   /* A new segment: G4VK_DIRTY_BATCH, every emitted group again. */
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
      emit_draw(cmd, ds, &a->c, g, &draw, &ind);
      g4vk_stat_cmd(cmd, draws, count);
   }
   set_layer_offset(cmd, 0);
   g4vk_cmd_buffer_end_host_op(cmd);
   finish_app_draw(cmd, a, g, &draw);
}

/* ------------------------------------------------------------------------
 * Clears: a driver draw of one RECTLIST rectangle (perf-frame2; two
 * triangles under G4VK_DEBUG=norectclear) per rectangle with the internal
 * clear shaders.  The colour goes through push constants (raw dwords, so
 * integer formats clear exactly); depth is the vertex z with the identity
 * depth range and an ALWAYS test, stencil an ALWAYS/REPLACE pass.  The
 * copy, resolve and blit draws below keep two triangles.  The SNA hazard of
 * docs/research/07 F1 was seen with RECTLIST and SNA's own SF kernel;
 * emit_rect_draw has why the clears take the risk.
 * ------------------------------------------------------------------------ */

/* Draws @rect_count rectangles (framebuffer pixels of the current
 * rendering) at depth @z with the state of @proto, which supplies
 * everything but the topology, the vertex input and the draw.
 *
 * With @ds->rectlist (clears, perf-frame2): one RECTLIST rectangle of three
 * vertices in screen space (physical pixels, so scaled for 4x) instead of
 * two triangles in NDC, as blorp clears on Gen4 (crocus gen4_blorp_exec.h:
 * CLIP off, SF viewport transform off, the elk SF kernel of triangles).
 * The pixels written are the same: the edges lie on pixel boundaries and
 * every pixel centre is half a pixel inside, so no fill rule decides; the
 * scissor stays the framebuffer.  Two triangles cost a VS, CLIP and SF
 * thread more per rectangle and split every tile on the diagonal between
 * two primitives (the render cache writes those tiles twice).  The F1
 * hazard above was seen with SNA's own SF kernel; blorp's RECTLIST clears
 * have run on the GM45 under crocus since Gen4 blorp exists.
 * G4VK_DEBUG=norectclear: the triangles.
 */
static void
emit_rect_draw(struct g4vk_cmd_buffer *cmd, struct draw_state *ds,
               uint32_t rect_count, const VkRect2D *rects, float z)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;

   /* Vertex data: pos.xyzw, 6 vertices a rect (3 for a RECTLIST). */
   const uint32_t stride = 16;
   const uint32_t per_rect = ds->rectlist ? 3 : 6;
   const uint32_t vb_size = rect_count * per_rect * stride;
   if (!g4vk_cmd_buffer_state_reserve(cmd, vb_size + DRAW_STATE_BYTES))
      return;
   uint32_t vb_off;
   float *v = g4vk_cmd_buffer_state_alloc_raw(cmd, vb_size, 64, &vb_off);
   if (v == NULL)
      return;

   const float w = r->width, h = r->height;
   if (ds->rectlist) {
      const float sc = g4vk_rendering_scale(r);
      for (uint32_t i = 0; i < rect_count; i++) {
         const float x0 = (float)rects[i].offset.x * sc;
         const float y0 = (float)rects[i].offset.y * sc;
         const float x1 = ((float)rects[i].offset.x + rects[i].extent.width) *
                          sc;
         const float y1 = ((float)rects[i].offset.y + rects[i].extent.height) *
                          sc;
         /* blorp_emit_vertex_data's order: (x1,y1), (x0,y1), (x0,y0). */
         const float corners[3][2] = { { x1, y1 }, { x0, y1 }, { x0, y0 } };
         for (uint32_t k = 0; k < 3; k++) {
            float *vtx = v + (i * 3 + k) * 4;
            vtx[0] = corners[k][0];
            vtx[1] = corners[k][1];
            vtx[2] = z;
            vtx[3] = 1.0f;
         }
      }
   }
   for (uint32_t i = 0; !ds->rectlist && i < rect_count; i++) {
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
   ds->topology = ds->rectlist ? _3DPRIM_RECTLIST : _3DPRIM_TRILIST;
   /* The SF kernel of triangles either way (blorp: ELK_SF_PRIM_TRIANGLES). */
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
      .vertex_count = rect_count * per_rect,
      .instance_count = 1,
   };
   emit_internal_draw(cmd, ds, &draw);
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
            .rectlist = !(g4vk_debug & G4VK_DEBUG_NORECTCLEAR),
         };
         emit_rect_draw(cmd, &ds, rect_count, rects,
                        depth ? CLAMP(c->depth, 0.0f, 1.0f) : 0.0f);
         ds_todo = false;
      } while (todo);
   }
   set_layer_offset(cmd, 0);
}

/* ------------------------------------------------------------------------
 * Internal draws with a rendering of their own (resolves, blits, lowered
 * copies, depth/stencil copies): between meta_begin and meta_end the
 * attachments, size and samples of cmd->state.rendering are the draw's; the
 * application's are put back after it.  So these draws can be recorded in
 * the middle of a pass (the depth redirects, the shadow copies, the
 * resolves at its end) without their caller saving anything.  Early returns
 * belong before meta_begin; whatever leaves in between goes through
 * meta_end.
 *
 * What else an internal draw disturbs:
 * - state.fb_emitted: false after both.  The batch holds another depth
 *   buffer and drawing rectangle than the rendering in force.
 * - layer_offset, ds_redirect, ds_native_select: fields of the rendering,
 *   so the internal draw starts without them (it means the layer it names,
 *   never its redirected temporary) and the pass gets them back
 *   (ds_native_select is stale until the framebuffer is emitted again,
 *   which fb_emitted forces before anything reads it).
 * - state.dirty: G4VK_DIRTY_BATCH from emit_internal_draw, for the emitted
 *   copies.  Inside a pass also G4VK_DIRTY_ALL: a clear may emit the
 *   framebuffer before the next application draw looks at fb_emitted, as in
 *   rendering_begin (g4vk_cmd_draw.c).  It adds no work: with fb_emitted
 *   false that draw runs every group anyway.
 * - the application draw context (state.draw_ctx), the bound state (vs, fs,
 *   desc, push, vb, ib) and the dynamic state: not touched, internal draws
 *   have their own draw_state and draw_ctx.
 * - state.shadow_epoch: left alone here.  The barriers of a copy advance it,
 *   which costs a shadow copy at worst; shadow_copy, whose barriers must
 *   not, puts it back itself.
 *
 * Outside a pass nothing is copied and the rendering is left zeroed
 * (inactive), which is what the code testing rendering.active expects.
 * Clears (genX(cmd_buffer_clear)) do not use this: they draw into the
 * rendering in force, redirected depth layers included, and only move
 * layer_offset, back to 0 at their end.
 * ------------------------------------------------------------------------ */

struct meta_save {
   bool in_pass;
   struct g4vk_rendering rendering;   /* set if in_pass */
};

static void
meta_begin(struct g4vk_cmd_buffer *cmd, struct meta_save *save,
           const struct g4vk_rendering *r)
{
   save->in_pass = cmd->state.rendering.active;
   if (save->in_pass)
      save->rendering = cmd->state.rendering;
   cmd->state.rendering = *r;
   cmd->state.fb_emitted = false;
}

static void
meta_end(struct g4vk_cmd_buffer *cmd, const struct meta_save *save)
{
   if (save->in_pass) {
      cmd->state.rendering = save->rendering;
      cmd->state.dirty |= G4VK_DIRTY_ALL;
   } else {
      cmd->state.rendering = (struct g4vk_rendering) { 0 };
   }
   cmd->state.fb_emitted = false;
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
   const struct g4vk_rendering r = {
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
   struct meta_save save;
   meta_begin(cmd, &save, &r);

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

   meta_end(cmd, &save);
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
   const uint32_t w = temp->surf.logical_level0_px.width;
   const uint32_t h = temp->surf.logical_level0_px.height;

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, src, raw, level, layer);
   if (ss == 0)
      return;

   const struct g4vk_rendering r = {
      .active = true,
      .area = { { 0, 0 }, { w, h } },
      .width = w,
      .height = h,
      .color_count = 1,
      .color = { { .image = temp, .format = temp_format } },
   };
   struct meta_save save;
   meta_begin(cmd, &save, &r);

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
   emit_rect_draw(cmd, &ds, 1, &r.area, 0.0f);

   meta_end(cmd, &save);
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

   if (!g4vk_cmd_buffer_state_reserve(cmd, DRAW_STATE_BYTES + 1024))
      return;
   const uint32_t ss = copy_source_surface(cmd, temp, raw, 0, 0);
   if (ss == 0)
      return;

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   const struct g4vk_rendering r = {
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
   struct meta_save save;
   meta_begin(cmd, &save, &r);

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

   meta_end(cmd, &save);
}

void
genX(cmd_buffer_stencil_write)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_image *dst, uint32_t level,
                               uint32_t layer, VkRect2D rect,
                               const struct g4vk_image *temp)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   const VkExtent3D ext = vk_image_mip_level_extent(&dst->vk, level);
   uint32_t ox, oy;
   ds_write_origin(cmd, dst, level, layer, &ox, &oy);
   const struct g4vk_rendering r = {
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
   struct meta_save save;
   meta_begin(cmd, &save, &r);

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

   meta_end(cmd, &save);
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

      const struct g4vk_rendering r = {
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
      struct meta_save save;
      meta_begin(cmd, &save, &r);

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
      meta_end(cmd, &save);
   }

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
