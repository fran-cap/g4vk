/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Mutations for the rules U, S, M and B: one g4t_mutate_<ident>()
 * per P4 line of rule_tests.def.  Most change one field of the annotated
 * golden execbuf.  Rules that need the render-target set, the message
 * kinds or dual-source writes of a draw beyond what the annotation says
 * rebuild the golden execbuf without annotation and give the WM a small
 * kernel (SENDs decoded by p4_facts()).
 */

#include <string.h>

#include "util/ralloc.h"

#include "g4t_rules.h"

#define F(group, ident) G4VAL_F(m->spec, group, ident)

#define NOWHERE 0x7f000000ull

static void
set_addr(uint32_t *dw, const struct g4val_field *f, uint64_t addr)
{
   if (dw != NULL)
      g4val_set(dw, f, addr >> f->lo);
}

static void
st_set(struct g4t_mutation *m, enum g4t_st st, const struct g4val_field *f,
       uint64_t v)
{
   g4t_set(m->cap, &m->info, -1, st, f, v);
}

static void
pkt_set(struct g4t_mutation *m, enum g4t_pkt pkt, const struct g4val_field *f,
        uint64_t v)
{
   g4t_set(m->cap, &m->info, pkt, -1, f, v);
}

/* Points the relocation of the dword at @offset of object @bo at @target. */
static void
retarget(struct g4val_capture *cap, uint32_t bo, uint32_t offset, uint32_t target)
{
   struct g4val_bo *o = &cap->bos[bo];
   for (uint32_t i = 0; i < o->reloc_count; i++) {
      if (o->relocs[i].offset == offset) {
         struct g4val_reloc *r = (struct g4val_reloc *)&o->relocs[i];
         r->target_index = target;
         r->presumed_in = cap->bos[target].gtt;
      }
   }
}

static uint64_t
obj_gtt(const struct g4t_mutation *m, enum g4t_obj obj)
{
   return m->cap->bos[m->info.obj[obj]].gtt;
}

/* The golden execbuf again, without annotation. */
static void
unannotated(struct g4t_mutation *m)
{
   m->opts.annotate = false;
   m->cap = g4t_build_golden(m->mem_ctx, &m->opts, &m->info);
}

/* Gen4 SEND with an immediate descriptor (elk_inst.h bit positions). */
static void
eu_send(uint32_t *insn, uint32_t exec_size, uint32_t desc)
{
   insn[0] = 0x31 | exec_size << 21;
   insn[1] = 3u << 10;                 /* src1 register file: immediate */
   insn[2] = 0;
   insn[3] = desc;
}

#define SIMD8 3
#define RT_WRITE(bt, ctrl, eot) \
   ((uint32_t)(eot) << 31 | 5u << 24 | 4u << 20 | 4u << 12 | (uint32_t)(ctrl) << 8 | (bt))
#define SAMPLE(bt, sampler, type, mlen) \
   (2u << 24 | (uint32_t)(mlen) << 20 | 4u << 16 | (uint32_t)(type) << 12 | \
    (uint32_t)(sampler) << 8 | (bt))

/* Writes @n SEND descriptors as the WM kernel (SIMD8). */
static void
wm_kernel(struct g4t_mutation *m, const uint32_t *desc, unsigned n)
{
   uint8_t *map = g4val_capture_map_rw(m->cap, m->info.obj[G4T_OBJ_KERNEL_WM]);
   if (map == NULL)
      return;
   for (unsigned i = 0; i < n; i++)
      eu_send((uint32_t *)(map + 16 * i), SIMD8, desc[i]);
}

/* --- U ------------------------------------------------------------------ */

/* U-01: the WM kernel pointer names the VS kernel (relocation retargeted,
 * so the address is consistent).
 */
void
g4t_mutate_u01_wm_runs_vs_kernel(struct g4t_mutation *m)
{
   const struct g4val_field *f = F(WM_STATE, KSP0);
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_WM), f, obj_gtt(m, G4T_OBJ_KERNEL_VS));
   retarget(m->cap, m->info.obj[G4T_OBJ_STATE],
            m->info.st_offset[G4T_ST_WM] + 4 * f->dword,
            m->info.obj[G4T_OBJ_KERNEL_VS]);
}

void
g4t_mutate_u02_sf_reads_nothing(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SF, F(SF_STATE, VUE_READ_LENGTH), 0);
}

void
g4t_mutate_u03_sf_threads(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SF, F(SF_STATE, MAX_THREADS), 30);
}

void
g4t_mutate_u04_vs_entries(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_VS, F(VS_STATE, URB_ENTRIES), 20);
}

/* U-05: the WM reads CURBE rows 3..4 of 4. */
void
g4t_mutate_u05_wm_curbe_past_end(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, CURBE_READ_OFFSET), 3);
}

void
g4t_mutate_u06_wm_priority(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, THREAD_PRIORITY), 1);
}

/* U-07: 4 MiB of scratch per thread; the base lands nowhere (K-03). */
void
g4t_mutate_u07_wm_scratch_space(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, SCRATCH_SPACE), 12);
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_WM), F(WM_STATE, SCRATCH_BASE), NOWHERE);
   m->also[0] = "K-03";
}

/* U-08: 8- and 32-pixel dispatch (00101b is no row of Table 8-1). */
void
g4t_mutate_u08_wm_dispatch_8_32(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, DISPATCH_32), 1);
}

/* U-08: 8- and 16-pixel dispatch (valid) with a kernel that does not start
 * with a jump table.
 */
void
g4t_mutate_u08_wm_no_jump_table(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, DISPATCH_16), 1);
}

void
g4t_mutate_u09_alpha_test_no_kill(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, ALPHA_TEST), 1);
}

void
g4t_mutate_u10_wm_statistics(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_WM, F(WM_STATE, STATISTICS), 1);
}

void
g4t_mutate_u11_logic_op_and_blend(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, LOGIC_OP_ENABLE), 1);
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, BLEND_ENABLE), 1);
}

/* U-11: logic op on an R8G8B8A8_UINT render target. */
void
g4t_mutate_u11_logic_op_uint(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, LOGIC_OP_ENABLE), 1);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, FORMAT), 0xCB);
}

/* U-12: depth writes with a NULL depth buffer. */
void
g4t_mutate_u12_depth_write_no_depth(struct g4t_mutation *m)
{
   m->opts.depth = false;
   m->cap = g4t_build_golden(m->mem_ctx, &m->opts, &m->info);
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, DEPTH_WRITE), 1);
}

/* U-12: stencil test with a D16 depth buffer. */
void
g4t_mutate_u12_stencil_d16(struct g4t_mutation *m)
{
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, FORMAT), 5);
   st_set(m, G4T_ST_CC, F(COLOR_CALC_STATE, STENCIL_TEST), 1);
}

void
g4t_mutate_u13_aa_line_manhattan(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SF, F(SF_STATE, AA_LINE_DISTANCE_MODE), 0);
}

void
g4t_mutate_u14_clip_no_negative_w(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_CLIP, F(CLIP_STATE, NEGATIVE_W_CLIPTEST), 0);
}

/* U-15: unannotated; the WM kernel writes RT 0 dual-source, CC has no
 * blending.
 */
void
g4t_mutate_u15_dual_source_no_blend(struct g4t_mutation *m)
{
   unannotated(m);
   const uint32_t k[] = { RT_WRITE(0, 2, 1) };
   wm_kernel(m, k, 1);
}

/* U-16: computed depth into Minimum Array Element 1 of a 2-layer depth
 * buffer.  The depth view extent equals its Depth and the render target
 * has two layers as well, so that the geometry agrees (C-16).
 */
void
g4t_mutate_u16_computed_depth_layer1(struct g4t_mutation *m)
{
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, DEPTH), 1);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, RT_VIEW_EXTENT), 1);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, MIN_ARRAY_ELEMENT), 1);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, DEPTH), 1);
   st_set(m, G4T_ST_WM, F(WM_STATE, COMPUTED_DEPTH), 1);
}

/* Clean: the driver's fallback for STATUS item 16.  An application draw
 * computing depth into a layer or level other than 0 renders into a
 * single-layer, single-level temporary instead (genX_draw_workarounds.c
 * ds_redirect_begin), so the stream shows computed depth at Minimum Array
 * Element 0, LOD 0 of a one-layer depth buffer, and the copies in and out
 * are internal depth writes (draw:internal).  No U-16.
 */
void
g4t_mutate_u16_redirected_layer0(struct g4t_mutation *m)
{
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, MIN_ARRAY_ELEMENT), 0);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, LOD), 0);
   st_set(m, G4T_ST_WM, F(WM_STATE, COMPUTED_DEPTH), 1);
}

/* --- S ------------------------------------------------------------------ */

/* S-01: binding-table entry 1 is a copy of the texture's SURFACE_STATE at
 * a 4-byte offset in unused state memory (K-05: outside the written bytes),
 * with a relocation for the copy's Surface Base Address as the driver would
 * record one (K-04).
 */
void
g4t_mutate_s01_entry_misaligned(struct g4t_mutation *m)
{
   const uint32_t at = 0x3004;
   const uint32_t st = m->info.obj[G4T_OBJ_STATE];
   uint8_t *state = g4val_capture_map_rw(m->cap, st);
   uint32_t *bt = g4t_st(m->cap, &m->info, G4T_ST_BT_PS);
   if (state == NULL || bt == NULL)
      return;
   memcpy(state + at, state + m->info.st_offset[G4T_ST_SS_TEX], 24);
   bt[1] = at;
   const uint32_t base_dw = F(RENDER_SURFACE_STATE, BASE)->dword;
   struct g4val_bo *b = &m->cap->bos[st];
   for (uint32_t i = 0; i < b->reloc_count; i++) {
      if (b->relocs[i].offset != m->info.st_offset[G4T_ST_SS_TEX] + 4 * base_dw)
         continue;
      struct g4val_reloc *r = ralloc_array(m->cap, struct g4val_reloc, b->reloc_count + 1);
      if (r == NULL)
         return;
      memcpy(r, b->relocs, sizeof(*r) * b->reloc_count);
      r[b->reloc_count] = b->relocs[i];
      r[b->reloc_count].offset = at + 4 * base_dw;
      b->relocs = r;
      b->reloc_count++;
      break;
   }
   m->also[0] = "K-05";
}

/* S-03: X-tiled render target with a pitch of 384 bytes. */
void
g4t_mutate_s03_x_pitch(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, PITCH), 384 - 1);
}

/* S-04: Y-major R32G32B32A32_FLOAT render target (16 x 64, pitch 512),
 * drawn with a drawing rectangle that fits it (C-12).
 */
void
g4t_mutate_s04_y_128bpp(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, FORMAT), 0x000);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, TILE_WALK), 1);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, WIDTH), 16 - 1);
   pkt_set(m, G4T_PKT_DRAWING_RECT, F(3DSTATE_DRAWING_RECTANGLE, XMAX), 16 - 1);
}

/* S-05: a cube texture with Depth 1. */
void
g4t_mutate_s05_cube_depth(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, SURFACE_TYPE), 3);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, DEPTH), 1);
   const struct g4val_field *faces[] = {
      F(RENDER_SURFACE_STATE, CUBE_POS_X), F(RENDER_SURFACE_STATE, CUBE_NEG_X),
      F(RENDER_SURFACE_STATE, CUBE_POS_Y), F(RENDER_SURFACE_STATE, CUBE_NEG_Y),
      F(RENDER_SURFACE_STATE, CUBE_POS_Z), F(RENDER_SURFACE_STATE, CUBE_NEG_Z),
   };
   for (unsigned i = 0; i < 6; i++)
      st_set(m, G4T_ST_SS_TEX, faces[i], 1);
}

/* S-06: X Offset 4 on the linear texture. */
void
g4t_mutate_s06_offset_linear(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, X_OFFSET), 1);
}

/* S-07: unannotated; the WM kernel writes entries 0 and 1, entry 1 (the
 * texture's state, now a render target) at LOD 1.
 */
void
g4t_mutate_s07_rt_lod_differs(struct g4t_mutation *m)
{
   unannotated(m);
   const uint32_t k[] = { RT_WRITE(0, 4, 0), RT_WRITE(1, 4, 1) };
   wm_kernel(m, k, 2);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD), 1);
   m->cap->bos[m->info.obj[G4T_OBJ_TEXTURE]].exec_flags |= 1ull << 2;  /* EXEC_OBJECT_WRITE */
}

/* S-08: blending on R8G8B8A8_UINT (0CBh), which neither the G45 table nor
 * isl allows (integer formats never blend).  R16G16B16A16_UNORM, which only
 * the PDF table excludes, is blendable since the P7 ruling.
 */
void
g4t_mutate_s08_blend_rgba8_uint(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, FORMAT), 0x0CB);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, BLEND_ENABLE), 1);
}

/* S-09: a cube texture without face enables, sampled with CLAMP. */
void
g4t_mutate_s09_cube_no_faces(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, SURFACE_TYPE), 3);
}

/* S-10: the texture's state points at the render target's memory. */
void
g4t_mutate_s10_sample_render_target(struct g4t_mutation *m)
{
   const struct g4val_field *f = F(RENDER_SURFACE_STATE, BASE);
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_SS_TEX), f, obj_gtt(m, G4T_OBJ_RT));
   retarget(m->cap, m->info.obj[G4T_OBJ_STATE],
            m->info.st_offset[G4T_ST_SS_TEX] + 4 * f->dword,
            m->info.obj[G4T_OBJ_RT]);
}

/* The texture as a view of the render target's image (64 x 64 x 4 bytes, two
 * levels, two layers): @min_lod and @levels, @min_layer and @layers.  The
 * render target is @rt_lod and @rt_layer of it, as isl fills it.
 */
static void
views_of_rt(struct g4t_mutation *m, uint32_t rt_lod, uint32_t rt_layer,
            uint32_t min_lod, uint32_t levels, uint32_t min_layer,
            uint32_t layers)
{
   const struct g4val_field *f = F(RENDER_SURFACE_STATE, BASE);
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_SS_TEX), f, obj_gtt(m, G4T_OBJ_RT));
   retarget(m->cap, m->info.obj[G4T_OBJ_STATE],
            m->info.st_offset[G4T_ST_SS_TEX] + 4 * f->dword,
            m->info.obj[G4T_OBJ_RT]);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, WIDTH), 64 - 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, HEIGHT), 64 - 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, PITCH), 512 - 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, TILED), 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, MIN_LOD), min_lod);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD), levels - 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, MIN_ARRAY_ELEMENT), min_layer);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, DEPTH), layers - 1);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, MIN_LOD), rt_lod);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD), rt_lod);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, MIN_ARRAY_ELEMENT), rt_layer);
   /* Inside the level rendered to (C-12). */
   pkt_set(m, G4T_PKT_DRAWING_RECT, F(3DSTATE_DRAWING_RECTANGLE, XMAX),
           (64 >> rt_lod) - 1);
   pkt_set(m, G4T_PKT_DRAWING_RECT, F(3DSTATE_DRAWING_RECTANGLE, YMAX),
           (64 >> rt_lod) - 1);
}

/* The golden execbuf again without a depth buffer, which would have to be at
 * the render target's LOD (S-07).
 */
static void
no_depth(struct g4t_mutation *m)
{
   m->opts.depth = false;
   m->cap = g4t_build_golden(m->mem_ctx, &m->opts, &m->info);
}

/* S-10: level 1 is rendered to and among the levels sampled. */
void
g4t_mutate_s10_sample_rt_level(struct g4t_mutation *m)
{
   no_depth(m);
   views_of_rt(m, 1, 0, 0, 2, 0, 1);
}

/* S-10: layer 1 is rendered to and among the layers sampled. */
void
g4t_mutate_s10_sample_rt_layer(struct g4t_mutation *m)
{
   no_depth(m);
   views_of_rt(m, 0, 1, 0, 1, 0, 2);
}

/* S-10: other levels, but not of one layout (another LOD-0 width), so
 * nothing shows that they are apart.
 */
void
g4t_mutate_s10_other_layout(struct g4t_mutation *m)
{
   no_depth(m);
   views_of_rt(m, 1, 0, 0, 1, 0, 1);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, WIDTH), 32 - 1);
}

/* Clean: one step of a mip generation, level 0 to level 1 of layer 1. */
void
g4t_mutate_s10_mip_step(struct g4t_mutation *m)
{
   no_depth(m);
   views_of_rt(m, 1, 1, 0, 1, 1, 1);
}

/* Clean: layer 0 to layer 1 of one level. */
void
g4t_mutate_s10_layer_step(struct g4t_mutation *m)
{
   no_depth(m);
   views_of_rt(m, 0, 1, 0, 1, 0, 1);
}

/* S-11: a NULL render target at Minimum Array Element 0 with the depth
 * buffer at element 1 (both 64 x 64, two layers; the depth view extent
 * equals its Depth, C-16).
 */
void
g4t_mutate_s11_null_rt_element(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, SURFACE_TYPE), 7);
   st_set(m, G4T_ST_SS_RT, F(RENDER_SURFACE_STATE, DEPTH), 1);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, DEPTH), 1);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, RT_VIEW_EXTENT), 1);
   pkt_set(m, G4T_PKT_DEPTH_BUFFER, F(3DSTATE_DEPTH_BUFFER, MIN_ARRAY_ELEMENT), 1);
}

/* --- M ------------------------------------------------------------------ */

/* M-02: unannotated; the WM samples entry 1 with sample_b_c (SIMD8 type 0,
 * 6 registers) and the texture is a 2D array of two layers.
 */
void
g4t_mutate_m02_compare_on_array(struct g4t_mutation *m)
{
   unannotated(m);
   const uint32_t k[] = { SAMPLE(1, 0, 0, 6), RT_WRITE(0, 4, 1) };
   wm_kernel(m, k, 2);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, DEPTH), 1);
}

/* M-03: a cube texture (faces enabled) sampled with WRAP. */
void
g4t_mutate_m03_cube_wrap(struct g4t_mutation *m)
{
   g4t_mutate_s05_cube_depth(m);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, DEPTH), 0);
   st_set(m, G4T_ST_SAMPLER, F(SAMPLER_STATE, TCX_MODE), 0);
   st_set(m, G4T_ST_SAMPLER, F(SAMPLER_STATE, TCY_MODE), 0);
   st_set(m, G4T_ST_SAMPLER, F(SAMPLER_STATE, TCZ_MODE), 0);
}

/* M-04: anisotropic minification on a 3D texture. */
void
g4t_mutate_m04_3d_anisotropic(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, SURFACE_TYPE), 2);
   st_set(m, G4T_ST_SAMPLER, F(SAMPLER_STATE, MIN_FILTER), 2);
}

void
g4t_mutate_m05_mip_filter_reserved(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SAMPLER, F(SAMPLER_STATE, MIP_FILTER), 2);
}

/* M-06: linear filtering of an R8G8B8A8_UINT texture. */
void
g4t_mutate_m06_linear_uint(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, FORMAT), 0xCB);
}

/* M-07: a 1D texture with TCY CLAMP. */
void
g4t_mutate_m07_1d_tcy_clamp(struct g4t_mutation *m)
{
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, SURFACE_TYPE), 0);
   st_set(m, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, HEIGHT), 0);
}

/* --- B ------------------------------------------------------------------ */

/* B-01: the BLT destination object is Y-tiled by the kernel. */
void
g4t_mutate_b01_dst_y_tiled(struct g4t_mutation *m)
{
   struct g4val_bo *bo = &m->cap->bos[m->info.obj[G4T_OBJ_BLT_DST]];
   bo->tiling = 2;            /* I915_TILING_Y */
   bo->stride = 128;
}

void
g4t_mutate_b02_linear_pitch(struct g4t_mutation *m)
{
   pkt_set(m, G4T_PKT_SRC_COPY_BLT, F(XY_SRC_COPY_BLT, DST_PITCH), 66);
}

/* B-04: the copy reads its own destination 4 bytes further on, pitch 68. */
void
g4t_mutate_b04_overlap(struct g4t_mutation *m)
{
   const struct g4val_field *f = F(XY_SRC_COPY_BLT, SRC_BASE);
   uint32_t *p = g4t_pkt(m->cap, &m->info, G4T_PKT_SRC_COPY_BLT);
   set_addr(p, f, obj_gtt(m, G4T_OBJ_BLT_DST) + 4);
   pkt_set(m, G4T_PKT_SRC_COPY_BLT, F(XY_SRC_COPY_BLT, DST_PITCH), 68);
   pkt_set(m, G4T_PKT_SRC_COPY_BLT, F(XY_SRC_COPY_BLT, SRC_PITCH), 68);
   retarget(m->cap, m->info.obj[G4T_OBJ_BATCH],
            m->info.pkt_offset[G4T_PKT_SRC_COPY_BLT] + 4 * f->dword,
            m->info.obj[G4T_OBJ_BLT_DST]);
}

void
g4t_mutate_b05_blt_after_draw(struct g4t_mutation *m)
{
   g4t_nop_pkt(m->cap, &m->info, G4T_PKT_FLUSH_DRAW);
}

/* The draw once more after the last packet, without a texture-cache
 * invalidate between, and the golden MI_FLUSH after it (the execbuf ends
 * with a flush, O-15).
 */
static void
repeat_draw(struct g4t_mutation *m)
{
   uint8_t *batch = g4val_capture_map_rw(m->cap, m->info.obj[G4T_OBJ_BATCH]);
   if (batch == NULL)
      return;
   const uint32_t at = m->info.pkt_offset[G4T_PKT_BBE];
   const uint32_t prim = m->info.pkt_offset[G4T_PKT_PRIMITIVE];
   const uint32_t n = m->info.pkt_dwords[G4T_PKT_PRIMITIVE];
   const uint32_t flush = m->info.pkt_offset[G4T_PKT_FLUSH_DRAW];
   const uint32_t nf = m->info.pkt_dwords[G4T_PKT_FLUSH_DRAW];
   memcpy(batch + at, batch + prim, 4 * n);
   memcpy(batch + at + 4 * n, batch + flush, 4 * nf);
   const uint32_t end = at + 4 * (n + nf);
   const uint32_t bbe = G4VAL_MI_BBE;
   memcpy(batch + end, &bbe, 4);
   memset(batch + end + 4, 0, 4);
   m->cap->batch_len = (end + 4 + 7) & ~7u;
}

/* B-06: unannotated; XY_COLOR_BLT fills the texture, MI_FLUSH, then the
 * draw is repeated (no texture-cache invalidate between).
 */
void
g4t_mutate_b06_sample_after_blt(struct g4t_mutation *m)
{
   unannotated(m);
   const uint32_t k[] = { RT_WRITE(0, 4, 1) };
   wm_kernel(m, k, 1);

   const struct g4val_field *f = F(XY_COLOR_BLT, DST_BASE);
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_COLOR_BLT), f,
            obj_gtt(m, G4T_OBJ_TEXTURE));
   retarget(m->cap, m->info.obj[G4T_OBJ_BATCH],
            m->info.pkt_offset[G4T_PKT_COLOR_BLT] + 4 * f->dword,
            m->info.obj[G4T_OBJ_TEXTURE]);
   m->cap->bos[m->info.obj[G4T_OBJ_TEXTURE]].exec_flags |= 1ull << 2;  /* EXEC_OBJECT_WRITE */
   repeat_draw(m);
}

/* B-06 with the views of views_of_rt: unannotated (so that every texture
 * counts as sampled), and the draw repeated: the second samples what the
 * first wrote where the views share a level and layer.
 */
static void
repeat_draw_with_views(struct g4t_mutation *m, uint32_t rt_lod,
                       uint32_t rt_layer, uint32_t min_lod, uint32_t levels,
                       uint32_t min_layer, uint32_t layers)
{
   m->opts.annotate = false;
   no_depth(m);
   const uint32_t k[] = { RT_WRITE(0, 4, 1) };
   wm_kernel(m, k, 1);
   views_of_rt(m, rt_lod, rt_layer, min_lod, levels, min_layer, layers);
   repeat_draw(m);
}

/* B-06: the second draw samples levels 0 and 1, the first wrote level 1. */
void
g4t_mutate_b06_sample_written_level(struct g4t_mutation *m)
{
   repeat_draw_with_views(m, 1, 0, 0, 2, 0, 1);
}

/* B-06: the second draw samples layers 0 and 1, the first wrote layer 1. */
void
g4t_mutate_b06_sample_written_layer(struct g4t_mutation *m)
{
   repeat_draw_with_views(m, 0, 1, 0, 1, 0, 2);
}

/* Clean: what a layered mip generation does between its barriers: the
 * second draw samples level 0 of layer 1, the first wrote level 1 of layer 0.
 */
void
g4t_mutate_b06_mip_step(struct g4t_mutation *m)
{
   repeat_draw_with_views(m, 1, 0, 0, 1, 1, 1);
}
