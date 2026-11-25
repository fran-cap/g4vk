/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  The golden execbuf: packed with genX_pack.h by g4t_builder,
 * read back here through the spec handles (an independent unpacking), so
 * that the builder, the field-handle list and the layout facts the rules
 * rely on agree.  `--write PATH` writes the golden execbuf as a .g4x file
 * (used by the build to feed `g4vk-batchcheck print`).
 */

#include <inttypes.h>
#include <string.h>

#include "util/ralloc.h"

#include "g4t_builder.h"

static int failures;

#define CHECK(cond, ...)                                                     \
   do {                                                                      \
      if (!(cond)) {                                                         \
         failures++;                                                         \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
         fprintf(stderr, __VA_ARGS__);                                       \
         fputc('\n', stderr);                                                \
      }                                                                      \
   } while (0)

#define F(group, ident) G4VAL_F(spec, group, ident)
#define EQ(dw, group, ident, expect)                                         \
   do {                                                                      \
      const uint64_t _v = g4val_get(dw, F(group, ident));                    \
      CHECK(_v == (uint64_t)(expect), #group "." #ident " = 0x%" PRIx64      \
            ", expected 0x%" PRIx64, _v, (uint64_t)(expect));                \
   } while (0)
#define ADDR(dw, group, ident, expect)                                       \
   do {                                                                      \
      const uint64_t _v = g4val_get_addr(dw, F(group, ident));               \
      CHECK(_v == (uint64_t)(expect), #group "." #ident " -> 0x%" PRIx64     \
            ", expected 0x%" PRIx64, _v, (uint64_t)(expect));                \
   } while (0)

static const enum g4val_cmd pkt_cmd[G4T_PKT_COUNT] = {
   [G4T_PKT_FLUSH_INVALIDATE] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_PIPELINE_SELECT] = G4VAL_CMD_PIPELINE_SELECT,
   [G4T_PKT_TEX_INVALIDATE_0] = G4VAL_CMD_PIPE_CONTROL,
   [G4T_PKT_STATE_SIP] = G4VAL_CMD_STATE_SIP,
   [G4T_PKT_AA_LINE] = G4VAL_CMD_3DSTATE_AA_LINE_PARAMETERS,
   [G4T_PKT_POLY_STIPPLE_OFFSET] = G4VAL_CMD_3DSTATE_POLY_STIPPLE_OFFSET,
   [G4T_PKT_VF_STATISTICS] = G4VAL_CMD_3DSTATE_VF_STATISTICS,
   [G4T_PKT_SBA] = G4VAL_CMD_STATE_BASE_ADDRESS,
   [G4T_PKT_TEX_INVALIDATE_1] = G4VAL_CMD_PIPE_CONTROL,
   [G4T_PKT_FLUSH_FB] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_DEPTH_BUFFER] = G4VAL_CMD_3DSTATE_DEPTH_BUFFER,
   [G4T_PKT_DRAWING_RECT] = G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE,
   [G4T_PKT_PIPELINED_POINTERS] = G4VAL_CMD_3DSTATE_PIPELINED_POINTERS,
   [G4T_PKT_BTP] = G4VAL_CMD_3DSTATE_BINDING_TABLE_POINTERS,
   [G4T_PKT_URB_FENCE] = G4VAL_CMD_URB_FENCE,
   [G4T_PKT_CS_URB] = G4VAL_CMD_CS_URB_STATE,
   [G4T_PKT_CONSTANT_BUFFER] = G4VAL_CMD_CONSTANT_BUFFER,
   [G4T_PKT_VERTEX_ELEMENTS] = G4VAL_CMD_3DSTATE_VERTEX_ELEMENTS,
   [G4T_PKT_VERTEX_BUFFERS] = G4VAL_CMD_3DSTATE_VERTEX_BUFFERS,
   [G4T_PKT_INDEX_BUFFER] = G4VAL_CMD_3DSTATE_INDEX_BUFFER,
   [G4T_PKT_PRIMITIVE] = G4VAL_CMD_3DPRIMITIVE,
   [G4T_PKT_FLUSH_DRAW] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_SRC_COPY_BLT] = G4VAL_CMD_XY_SRC_COPY_BLT,
   [G4T_PKT_FLUSH_BLT_0] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_COLOR_BLT] = G4VAL_CMD_XY_COLOR_BLT,
   [G4T_PKT_FLUSH_BLT_1] = G4VAL_CMD_MI_FLUSH,
   [G4T_PKT_BBE] = G4VAL_CMD_MI_BATCH_BUFFER_END,
};

static void
check_layout(const struct g4val_spec *spec, struct g4val_capture *cap,
             const struct g4t_golden_info *info)
{
   const uint32_t *o = info->obj;
   const uint64_t state = cap->bos[o[G4T_OBJ_STATE]].gtt;
#define GTT(obj) (cap->bos[o[obj]].gtt)
#define ST(s) (state + info->st_offset[s])

   /* Every packet decodes as the command the builder packed, with the
    * length it wrote.
    */
   for (unsigned p = 0; p < G4T_PKT_COUNT; p++) {
      const uint32_t *dw = g4t_pkt(cap, info, p);
      if (dw == NULL)
         continue;
      struct g4val_decoded d;
      g4val_spec_decode(spec, dw, info->pkt_dwords[p], &d);
      CHECK(d.cmd == pkt_cmd[p] && d.length == info->pkt_dwords[p],
            "packet %u: %s/%u, expected %s/%u", p, g4val_cmd_name(d.cmd),
            d.length, g4val_cmd_name(pkt_cmd[p]), info->pkt_dwords[p]);
   }

   const uint32_t *dw;
   dw = g4t_pkt(cap, info, G4T_PKT_FLUSH_INVALIDATE);
   EQ(dw, MI_FLUSH, STATE_ICACHE_INVALIDATE, 1);
   EQ(dw, MI_FLUSH, RENDER_CACHE_FLUSH_INHIBIT, 0);
   dw = g4t_pkt(cap, info, G4T_PKT_PIPELINE_SELECT);
   EQ(dw, PIPELINE_SELECT, SELECTION, 0);
   dw = g4t_pkt(cap, info, G4T_PKT_TEX_INVALIDATE_0);
   EQ(dw, PIPE_CONTROL, TEXTURE_CACHE_FLUSH, 1);
   EQ(dw, PIPE_CONTROL, POST_SYNC_OP, 0);

   dw = g4t_pkt(cap, info, G4T_PKT_SBA);
   EQ(dw, STATE_BASE_ADDRESS, GENERAL_MODIFY, 1);
   ADDR(dw, STATE_BASE_ADDRESS, GENERAL_BASE, 0);
   EQ(dw, STATE_BASE_ADDRESS, SURFACE_MODIFY, 1);
   ADDR(dw, STATE_BASE_ADDRESS, SURFACE_BASE, state);
   ADDR(dw, STATE_BASE_ADDRESS, GENERAL_BOUND, 0xfffff000u);

   dw = g4t_pkt(cap, info, G4T_PKT_DEPTH_BUFFER);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, SURFACE_TYPE, 1);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, FORMAT, 2);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, TILED, 1);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, TILE_WALK, 1);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, PITCH, 255);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, WIDTH, 63);
   EQ(dw, 3DSTATE_DEPTH_BUFFER, HEIGHT, 63);
   ADDR(dw, 3DSTATE_DEPTH_BUFFER, BASE, GTT(G4T_OBJ_DEPTH));

   dw = g4t_pkt(cap, info, G4T_PKT_DRAWING_RECT);
   EQ(dw, 3DSTATE_DRAWING_RECTANGLE, XMAX, 63);
   EQ(dw, 3DSTATE_DRAWING_RECTANGLE, YMAX, 63);

   dw = g4t_pkt(cap, info, G4T_PKT_PIPELINED_POINTERS);
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, VS, ST(G4T_ST_VS));
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, GS, ST(G4T_ST_GS));
   EQ(dw, 3DSTATE_PIPELINED_POINTERS, GS_ENABLE, 0);
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, CLIP, ST(G4T_ST_CLIP));
   EQ(dw, 3DSTATE_PIPELINED_POINTERS, CLIP_ENABLE, 1);
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, SF, ST(G4T_ST_SF));
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, WM, ST(G4T_ST_WM));
   ADDR(dw, 3DSTATE_PIPELINED_POINTERS, CC, ST(G4T_ST_CC));

   dw = g4t_pkt(cap, info, G4T_PKT_BTP);
   ADDR(dw, 3DSTATE_BINDING_TABLE_POINTERS, VS, 0);
   ADDR(dw, 3DSTATE_BINDING_TABLE_POINTERS, PS, info->st_offset[G4T_ST_BT_PS]);

   dw = g4t_pkt(cap, info, G4T_PKT_URB_FENCE);
   CHECK(g4t_pkt_gtt(cap, info, G4T_PKT_URB_FENCE) % 64 <= 64 - 12,
         "URB_FENCE crosses a cacheline");
   EQ(dw, URB_FENCE, VS_FENCE, 128);
   EQ(dw, URB_FENCE, GS_FENCE, 144);
   EQ(dw, URB_FENCE, CLIP_FENCE, 164);
   EQ(dw, URB_FENCE, SF_FENCE, 180);
   EQ(dw, URB_FENCE, CS_FENCE, 384);
   EQ(dw, URB_FENCE, CS_REALLOC, 1);

   dw = g4t_pkt(cap, info, G4T_PKT_CS_URB);
   EQ(dw, CS_URB_STATE, ENTRIES, 4);
   EQ(dw, CS_URB_STATE, ALLOC_SIZE, 1);

   dw = g4t_pkt(cap, info, G4T_PKT_CONSTANT_BUFFER);
   EQ(dw, CONSTANT_BUFFER, VALID, 1);
   EQ(dw, CONSTANT_BUFFER, LENGTH, 1);
   ADDR(dw, CONSTANT_BUFFER, ADDRESS, ST(G4T_ST_CURBE));

   dw = g4t_pkt(cap, info, G4T_PKT_VERTEX_ELEMENTS);
   EQ(dw, 3DSTATE_VERTEX_ELEMENTS, DWORD_LENGTH, 1);
   EQ(dw + 1, VERTEX_ELEMENT_STATE, VALID, 1);
   EQ(dw + 1, VERTEX_ELEMENT_STATE, VB_INDEX, 0);
   EQ(dw + 1, VERTEX_ELEMENT_STATE, COMP0, 1);
   EQ(dw + 1, VERTEX_ELEMENT_STATE, COMP3, 1);
   dw = g4t_pkt(cap, info, G4T_PKT_VERTEX_BUFFERS);
   EQ(dw, 3DSTATE_VERTEX_BUFFERS, DWORD_LENGTH, 3);
   EQ(dw + 1, VERTEX_BUFFER_STATE, PITCH, 16);
   EQ(dw + 1, VERTEX_BUFFER_STATE, MAX_INDEX, 2);
   ADDR(dw + 1, VERTEX_BUFFER_STATE, START, GTT(G4T_OBJ_VB));
   dw = g4t_pkt(cap, info, G4T_PKT_INDEX_BUFFER);
   EQ(dw, 3DSTATE_INDEX_BUFFER, FORMAT, 1);
   ADDR(dw, 3DSTATE_INDEX_BUFFER, START, GTT(G4T_OBJ_IB));
   ADDR(dw, 3DSTATE_INDEX_BUFFER, END, GTT(G4T_OBJ_IB) + 5);

   dw = g4t_pkt(cap, info, G4T_PKT_PRIMITIVE);
   EQ(dw, 3DPRIMITIVE, TOPOLOGY, 4);
   EQ(dw, 3DPRIMITIVE, ACCESS_TYPE, 1);
   EQ(dw, 3DPRIMITIVE, VERTEX_COUNT, 3);
   EQ(dw, 3DPRIMITIVE, INSTANCE_COUNT, 1);

   dw = g4t_pkt(cap, info, G4T_PKT_SRC_COPY_BLT);
   EQ(dw, XY_SRC_COPY_BLT, ROP, 0xCC);
   EQ(dw, XY_SRC_COPY_BLT, COLOR_DEPTH, 3);
   EQ(dw, XY_SRC_COPY_BLT, DST_PITCH, 64);
   EQ(dw, XY_SRC_COPY_BLT, DST_X2, 16);
   ADDR(dw, XY_SRC_COPY_BLT, DST_BASE, GTT(G4T_OBJ_BLT_DST));
   ADDR(dw, XY_SRC_COPY_BLT, SRC_BASE, GTT(G4T_OBJ_TEXTURE));
   dw = g4t_pkt(cap, info, G4T_PKT_COLOR_BLT);
   EQ(dw, XY_COLOR_BLT, ROP, 0xF0);
   EQ(dw, XY_COLOR_BLT, COLOR, 0xff00ff00u);
   ADDR(dw, XY_COLOR_BLT, DST_BASE, GTT(G4T_OBJ_BLT_DST));

   /* Indirect state. */
   dw = g4t_st(cap, info, G4T_ST_VS);
   ADDR(dw, VS_STATE, KSP, GTT(G4T_OBJ_KERNEL_VS));
   EQ(dw, VS_STATE, URB_ENTRIES, 64);
   EQ(dw, VS_STATE, URB_ALLOC_SIZE, 1);
   EQ(dw, VS_STATE, MAX_THREADS, 31);
   EQ(dw, VS_STATE, VUE_READ_LENGTH, 1);
   EQ(dw, VS_STATE, CURBE_READ_OFFSET, 2);
   EQ(dw, VS_STATE, CURBE_READ_LENGTH, 2);
   EQ(dw, VS_STATE, ENABLE, 1);
   dw = g4t_st(cap, info, G4T_ST_CLIP);
   ADDR(dw, CLIP_STATE, KSP, GTT(G4T_OBJ_KERNEL_CLIP));
   ADDR(dw, CLIP_STATE, VIEWPORT_POINTER, ST(G4T_ST_CLIP_VP));
   EQ(dw, CLIP_STATE, URB_ENTRIES, 10);
   EQ(dw, CLIP_STATE, MAX_THREADS, 1);
   EQ(dw, CLIP_STATE, NEGATIVE_W_CLIPTEST, 1);
   CHECK(g4val_get_float(dw, F(CLIP_STATE, SCREEN_XMIN)) == -1.0f,
         "CLIP Screen Space Viewport X Min");
   dw = g4t_st(cap, info, G4T_ST_SF);
   ADDR(dw, SF_STATE, KSP, GTT(G4T_OBJ_KERNEL_SF));
   ADDR(dw, SF_STATE, VIEWPORT_POINTER, ST(G4T_ST_SF_VP));
   EQ(dw, SF_STATE, URB_ENTRIES, 8);
   EQ(dw, SF_STATE, MAX_THREADS, 7);
   EQ(dw, SF_STATE, AA_LINE_DISTANCE_MODE, 1);
   EQ(dw, SF_STATE, CULL_MODE, 1);
   dw = g4t_st(cap, info, G4T_ST_WM);
   ADDR(dw, WM_STATE, KSP0, GTT(G4T_OBJ_KERNEL_WM));
   EQ(dw, WM_STATE, DISPATCH_8, 1);
   EQ(dw, WM_STATE, DISPATCH_16, 0);
   EQ(dw, WM_STATE, MAX_THREADS, 49);
   EQ(dw, WM_STATE, BT_ENTRY_COUNT, 2);
   EQ(dw, WM_STATE, SAMPLER_COUNT, 1);
   ADDR(dw, WM_STATE, SAMPLER_POINTER, ST(G4T_ST_SAMPLER));
   EQ(dw, WM_STATE, THREAD_DISPATCH, 1);
   EQ(dw, WM_STATE, SETUP_READ_LENGTH, 2);
   dw = g4t_st(cap, info, G4T_ST_CC);
   ADDR(dw, COLOR_CALC_STATE, CC_VIEWPORT_POINTER, ST(G4T_ST_CC_VP));
   EQ(dw, COLOR_CALC_STATE, DEPTH_TEST, 1);
   EQ(dw, COLOR_CALC_STATE, DEPTH_FUNC, 2);
   EQ(dw, COLOR_CALC_STATE, CLAMP_RANGE, 2);
   CHECK(info->st_offset[G4T_ST_CC] % 64 == 0, "CC not 64-byte aligned");

   dw = g4t_st(cap, info, G4T_ST_SF_VP);
   CHECK(g4val_get_float(dw, F(SF_VIEWPORT, M00)) == 32.0f, "SF_VIEWPORT m00");
   EQ(dw + F(SF_VIEWPORT, SCISSOR)->dword, SCISSOR_RECT, XMAX, 63);
   EQ(dw + F(SF_VIEWPORT, SCISSOR)->dword, SCISSOR_RECT, YMAX, 63);
   dw = g4t_st(cap, info, G4T_ST_CC_VP);
   CHECK(g4val_get_float(dw, F(CC_VIEWPORT, MAX_DEPTH)) == 1.0f, "CC_VIEWPORT");

   dw = g4t_st(cap, info, G4T_ST_SS_RT);
   EQ(dw, RENDER_SURFACE_STATE, SURFACE_TYPE, 1);
   EQ(dw, RENDER_SURFACE_STATE, FORMAT, 0x0C0);
   EQ(dw, RENDER_SURFACE_STATE, WIDTH, 63);
   EQ(dw, RENDER_SURFACE_STATE, HEIGHT, 63);
   EQ(dw, RENDER_SURFACE_STATE, PITCH, 511);
   EQ(dw, RENDER_SURFACE_STATE, TILED, 1);
   EQ(dw, RENDER_SURFACE_STATE, TILE_WALK, 0);
   ADDR(dw, RENDER_SURFACE_STATE, BASE, GTT(G4T_OBJ_RT));
   dw = g4t_st(cap, info, G4T_ST_SS_TEX);
   EQ(dw, RENDER_SURFACE_STATE, FORMAT, 0x0C7);
   ADDR(dw, RENDER_SURFACE_STATE, BASE, GTT(G4T_OBJ_TEXTURE));
   dw = g4t_st(cap, info, G4T_ST_BT_PS);
   CHECK(dw[0] == info->st_offset[G4T_ST_SS_RT] &&
         dw[1] == info->st_offset[G4T_ST_SS_TEX], "binding table entries");
   dw = g4t_st(cap, info, G4T_ST_SAMPLER);
   EQ(dw, SAMPLER_STATE, MIN_FILTER, 1);
   EQ(dw, SAMPLER_STATE, MAG_FILTER, 1);
   EQ(dw, SAMPLER_STATE, TCX_MODE, 2);
   ADDR(dw, SAMPLER_STATE, BORDER_COLOR_POINTER, ST(G4T_ST_BORDER));
   dw = g4t_st(cap, info, G4T_ST_BORDER);
   CHECK(g4val_get_float(dw, F(SAMPLER_BORDER_COLOR_STATE, ALPHA)) == 1.0f,
         "border alpha");
#undef GTT
#undef ST
}

/* Every relocated dword holds target + delta (the builder plays a kernel
 * that has already placed everything), and every relocation is listed.
 */
static void
check_relocs(const struct g4val_capture *cap)
{
   uint32_t total = 0;
   for (uint32_t i = 0; i < cap->bo_count; i++) {
      const struct g4val_bo *bo = &cap->bos[i];
      for (uint32_t r = 0; r < bo->reloc_count; r++) {
         const struct g4val_reloc *e = &bo->relocs[r];
         const struct g4val_bo *t = g4val_capture_bo(cap, e->target_index);
         const uint32_t *dw = g4val_capture_ptr(cap, i, e->offset, 4);
         CHECK(t != NULL && dw != NULL &&
               *dw == (uint32_t)(t->gtt + e->delta) &&
               e->presumed_in == t->gtt,
               "object %u reloc %u at 0x%x", i, r, e->offset);
         total++;
      }
   }
   /* SBA 1, PP 6, CB 1, VB 1, IB 2, depth 1, BLT 3; state: units 4 KSP +
    * WM sampler + 3 viewports, 2 surfaces, border colour.
    */
   CHECK(total == 15 + 11, "%u relocations", total);
}

/* The annotated packets tile the batch from 0 to the end of the stream. */
static void
check_annotation(const struct g4val_capture *cap,
                 const struct g4t_golden_info *info)
{
   const struct g4val_cap_ann *a = cap->ann;
   CHECK(a != NULL, "no annotation");
   if (a == NULL)
      return;
   uint32_t next = 0;
   for (uint32_t i = 0; i < a->packet_count; i++) {
      CHECK(a->packets[i].bo_index == 0 && a->packets[i].offset == next &&
            a->packets[i].site < cap->site_count,
            "annotated packet %u at 0x%x, expected 0x%x", i,
            a->packets[i].offset, next);
      next = a->packets[i].offset + a->packets[i].dwords * 4;
   }
   CHECK(next == info->batch_used, "packets end at 0x%x, stream at 0x%x",
         next, info->batch_used);
   CHECK(a->kernel_count == 4 && a->draw_count == 1 &&
         a->draws[0].offset == info->pkt_offset[G4T_PKT_PRIMITIVE] &&
         a->draws[0].rt_count == 1 && a->draws[0].pair_count == 1,
         "kernel/draw annotation");
   CHECK(a->alloc_count >= 14, "%u allocations", a->alloc_count);
   CHECK(cap->bos[0].role == G4VAL_ROLE_BATCH &&
         cap->bos[1].role == G4VAL_ROLE_STATE &&
         cap->bos[0].used == cap->batch_len, "roles / used");
}

int
main(int argc, char **argv)
{
   void *ctx = ralloc_context(NULL);
   struct g4t_golden_info info;
   struct g4val_capture *cap = g4t_build_golden(ctx, NULL, &info);
   if (cap == NULL) {
      fprintf(stderr, "golden execbuf not built\n");
      return 1;
   }

   if (argc == 3 && strcmp(argv[1], "--write") == 0) {
      const struct g4val_capture *one[1] = { cap };
      const int ret = g4val_capture_write_file(argv[2], one, 1, 0);
      if (ret != G4VAL_OK)
         fprintf(stderr, "%s: %s\n", argv[2], g4val_status_string(ret));
      ralloc_free(ctx);
      return ret != G4VAL_OK;
   }

   char err[256] = "";
   struct g4val_spec *spec = g4val_spec_load(cap->pci_id, err, sizeof(err));
   if (spec == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return 1;
   }

   check_layout(spec, cap, &info);
   check_relocs(cap);
   check_annotation(cap, &info);

   /* The printer walks it to MI_BATCH_BUFFER_END. */
   FILE *sink = tmpfile();
   if (sink != NULL) {
      CHECK(g4val_print_capture(spec, cap, sink,
                                G4VAL_PRINT_FIELDS | G4VAL_PRINT_OBJECTS) ==
            G4VAL_OK, "print did not reach MI_BATCH_BUFFER_END");
      fclose(sink);
   }

   /* The session runs; until P2 the walker reports "not implemented". */
   const char *const none[] = { NULL };
   const int r = g4t_expect_rules(cap, none, stderr);
   CHECK(r == 0 || r == 77, "golden execbuf has findings (%d)", r);

   /* The variant without depth, texture, index buffer and BLT builds too. */
   struct g4t_golden_opts opts;
   g4t_golden_opts_default(&opts);
   opts.depth = opts.texture = opts.indexed = opts.blt = false;
   struct g4t_golden_info info2;
   struct g4val_capture *small = g4t_build_golden(ctx, &opts, &info2);
   CHECK(small != NULL && info2.pkt_offset[G4T_PKT_INDEX_BUFFER] == G4VAL_NONE &&
         info2.obj[G4T_OBJ_DEPTH] == G4VAL_NONE, "minimal golden variant");
   if (small != NULL) {
      const uint32_t *dw = g4t_pkt(small, &info2, G4T_PKT_DEPTH_BUFFER);
      EQ(dw, 3DSTATE_DEPTH_BUFFER, SURFACE_TYPE, 7);
      dw = g4t_pkt(small, &info2, G4T_PKT_PRIMITIVE);
      EQ(dw, 3DPRIMITIVE, ACCESS_TYPE, 0);
   }

   /* Mutation helpers. */
   {
      struct g4val_capture *m = g4val_capture_clone(ctx, cap);
      g4t_set(m, &info, G4T_PKT_PRIMITIVE, -1, F(3DPRIMITIVE, INSTANCE_COUNT), 0);
      EQ(g4t_pkt(m, &info, G4T_PKT_PRIMITIVE), 3DPRIMITIVE, INSTANCE_COUNT, 0);
      g4t_nop_pkt(m, &info, G4T_PKT_CONSTANT_BUFFER);
      CHECK(g4t_pkt(m, &info, G4T_PKT_CONSTANT_BUFFER)[0] == 0, "nop_pkt");
      const uint32_t cb_dw1 = info.pkt_offset[G4T_PKT_CONSTANT_BUFFER] + 4;
      const uint32_t before = m->bos[0].reloc_count;
      CHECK(g4t_drop_reloc(m, 0, cb_dw1) && m->bos[0].reloc_count == before - 1,
            "drop_reloc");
      g4t_move_obj(m, info.obj[G4T_OBJ_VB], 0x7f000000, false);
      ADDR(g4t_pkt(m, &info, G4T_PKT_VERTEX_BUFFERS) + 1, VERTEX_BUFFER_STATE,
           START, 0x7f000000);
      CHECK(m->moved && !m->relocs_skipped, "move_obj flags");
   }

   g4val_spec_destroy(spec);
   ralloc_free(ctx);
   if (failures == 0)
      printf("g4val golden: all checks passed\n");
   return failures != 0;
}
