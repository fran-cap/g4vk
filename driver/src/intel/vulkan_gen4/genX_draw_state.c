/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk genX_pipeline.c.
 *
 * The draw state of an application draw (struct draw_state) from the bound
 * and the dynamic state, the dirty tracking that decides which parts of it
 * and which groups of the draw are derived again ("Dirty tracking" below),
 * and its check, G4VK_DEBUG=checkdirty.
 */

#include "genX_draw_internal.h"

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
void
genX(save_binding_inputs)(struct g4vk_cmd_buffer *cmd, struct app_draw *a)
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
void ATTRIBUTE_NOINLINE
genX(check_draw)(struct g4vk_cmd_buffer *cmd, struct app_draw *a,
                 const struct g4vk_draw *draw)
{
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   /* Bindings that ran are compared with themselves. */
   if (a->c.ran & G_BIND)
      genX(save_binding_inputs)(cmd, a);

   struct draw_state fresh;
   if (!fill_app_state(cmd, &fresh, F_ALL))
      genX(dirty_check_failed)("draw state (now refused)");
   for (uint32_t i = 0; i < ARRAY_SIZE(ds_parts); i++) {
      if (memcmp((const char *)&fresh + ds_parts[i].start,
                 (const char *)&a->ds + ds_parts[i].start,
                 ds_parts[i].end - ds_parts[i].start) != 0)
         genX(dirty_check_failed)(ds_parts[i].name);
   }

   struct draw_state scaled;
   const struct draw_state *ds =
      scale_draw_state(&cmd->state.rendering, &fresh, &scaled);
   struct draw_programs p;
   if (!genX(draw_get_programs)(cmd, ds, &p))
      genX(dirty_check_failed)("programs (now refused)");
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
      genX(dirty_check_failed)("programs");
   }
   struct urb_layout urb;
   struct curbe_layout curbe;
   if (!genX(compute_layouts)(cmd, &p, &a->c.urb, &urb, &curbe) ||
       memcmp(&urb, &a->c.urb, sizeof(urb)) != 0 ||
       memcmp(&curbe, &a->c.curbe, sizeof(curbe)) != 0)
      genX(dirty_check_failed)("URB or CURBE layout");

   if (memcmp(&a->desc, &cmd->state.desc, sizeof(a->desc)) != 0 ||
       memcmp(a->desc_set_serial, cmd->state.desc_set_serial,
              sizeof(a->desc_set_serial)) != 0)
      genX(dirty_check_failed)("bindings: descriptor sets or dynamic offsets");
   if (memcmp(&a->rendering, &cmd->state.rendering,
              sizeof(a->rendering)) != 0)
      genX(dirty_check_failed)("bindings: rendering");

   genX(draw_check_emitted)(cmd, ds, &p, &urb, &curbe, &a->c, draw);
}

/* prepare_app_draw for a draw with something dirty (not inlined: the
 * draws that change nothing stay a short path in the draw entry points).
 */
uint32_t ATTRIBUTE_NOINLINE
genX(prepare_app_draw_groups)(struct g4vk_cmd_buffer *cmd, struct app_draw *a)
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
