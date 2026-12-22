/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4.  Rules S-* (surfaces) and M-* (samplers), design section
 * 3.2 and the P4 corrections (section 11), and the P4 helpers declared in
 * g4val_rules_p4.h (draw facts, format capabilities).
 *
 * S rules run per binding-table entry (SURFACE) or per draw (DRAW: S-07,
 * S-10, S-11); M rules per sampler entry (SAMPLER), with the surfaces the
 * sampler is used with taken from the draw facts.  A rule that needs the
 * render-target set or the sampler/surface pairing says nothing when the
 * facts do not provide it.
 */

#include "g4val_rules_p4.h"

#include <inttypes.h>

#include "dev/intel_device_info.h"
#include "isl/isl.h"
#include "util/ralloc.h"
#include "util/u_call_once.h"

#define F(group, ident) G4VAL_F(ctx->spec, group, ident)

/* ------------------------------------------------------------------------
 * Format capabilities
 * ------------------------------------------------------------------------ */

static struct intel_device_info g45_devinfo;
static util_once_flag g45_once = UTIL_ONCE_FLAG_INIT;

static void
g45_devinfo_init(void)
{
   if (!intel_get_device_info_from_pci_id(0x2a42, &g45_devinfo))
      memset(&g45_devinfo, 0, sizeof(g45_devinfo));
}

/* Where the G45 PRM's table (V4 s.4.7.2.1.1, PDF pp.130-135, read from the
 * PDF) and isl's table at verx10 45 disagree:
 *    - the PDF has no Alpha Blend Render Target for R16G16B16A16_UNORM
 *      (080h), R16G16_UNORM (0CCh), R16_UNORM (10Ah); isl has blending from
 *      G45.  isl applies (ruling P7): the hardware results decide, and the
 *      M6 and M7 sweeps ran 431 dEQP-VK.pipeline.monolithic.blend cases on
 *      these three formats on a GM45, all Pass, no GPU hang;
 *    - the PRM applies to the empty rows (no capability at all) for
 *      L8A8_UNORM_SRGB (118h),
 *      P8_UNORM_PALETTE0 (14Bh), L8_UNORM_SRGB (14Ch), the palette1 forms
 *      14Dh-14Fh, DXT1_RGB_SRGB (180h), P2_UNORM_PALETTE0/1 (184h, 185h)
 *      (isl: sampling and filtering).
 * The Chroma Key column also differs (140h); no rule reads it.
 */

static bool
pdf_empty_row(uint32_t f)
{
   return f == 0x118 || f == 0x14B || f == 0x14C || f == 0x14D ||
          f == 0x14E || f == 0x14F || f == 0x180 || f == 0x184 || f == 0x185;
}

void
p4_format(uint32_t format, struct p4_format *out)
{
   memset(out, 0, sizeof(*out));
   util_call_once(&g45_once, g45_devinfo_init);
   const enum isl_format f = (enum isl_format)format;
   if (format >= ISL_NUM_FORMATS || !isl_format_is_valid(f) ||
       g45_devinfo.verx10 == 0) {
      out->name = "?";
      return;
   }
   const struct isl_format_layout *l = isl_format_get_layout(f);
   out->known = true;
   out->name = isl_format_get_short_name(f);
   out->bpb = l->bpb;
   out->bw = MAX2(l->bw, 1);
   out->bh = MAX2(l->bh, 1);
   out->sample = isl_format_supports_sampling(&g45_devinfo, f) && !pdf_empty_row(format);
   out->filter = isl_format_supports_filtering(&g45_devinfo, f) && !pdf_empty_row(format);
   out->render = isl_format_supports_rendering(&g45_devinfo, f) && !pdf_empty_row(format);
   out->blend = isl_format_supports_alpha_blending(&g45_devinfo, f) &&
                !pdf_empty_row(format);
   out->integer = isl_format_has_int_channel(f);

   const struct isl_channel_layout *ch[] = {
      &l->channels.r, &l->channels.g, &l->channels.b, &l->channels.a,
      &l->channels.l, &l->channels.i, &l->channels.p,
   };
   bool any = false, all_unorm = true, all_unorm_float = true;
   for (unsigned i = 0; i < ARRAY_SIZE(ch); i++) {
      if (ch[i]->bits == 0)
         continue;
      any = true;
      if (ch[i]->type != ISL_UNORM)
         all_unorm = false;
      if (ch[i]->type != ISL_UNORM && ch[i]->type != ISL_SFLOAT &&
          ch[i]->type != ISL_UFLOAT)
         all_unorm_float = false;
   }
   out->unorm = any && all_unorm && l->colorspace != ISL_COLORSPACE_SRGB;
   out->unorm_or_float = any && all_unorm_float;
}

uint32_t
p4_format_cpp(uint32_t format)
{
   struct p4_format fmt;
   p4_format(format, &fmt);
   if (!fmt.known || fmt.bw != 1)
      return 0;
   switch (fmt.bpb) {
   case 8: case 16: case 32: case 64: case 128:
      return fmt.bpb / 8;
   default:
      return 0;
   }
}

/* ------------------------------------------------------------------------
 * Draw facts
 * ------------------------------------------------------------------------ */

#define EU_OPCODE_SEND 0x31
#define EU_REG_FILE_IMM 3
#define SFID_SAMPLER 2
#define SFID_DP_WRITE 5
#define DP_WRITE_RT 4
#define EXEC_SIZE_8 3
#define EXEC_SIZE_16 4

static void
add_pair(struct p4_facts *f, enum g4val_bt bt, uint32_t surface,
         uint32_t sampler, enum p4_msg kind)
{
   for (uint32_t i = 0; i < f->pair_count; i++) {
      const struct p4_pair *p = &f->pairs[i];
      if (p->bt == bt && p->surface == surface && p->sampler == sampler &&
          p->kind == kind)
         return;
   }
   if (f->pair_count == P4_MAX_PAIRS) {
      f->pairs_known = false;
      return;
   }
   f->pairs[f->pair_count++] = (struct p4_pair) {
      .bt = (uint8_t)bt, .surface = (uint8_t)surface,
      .sampler = (uint8_t)sampler, .kind = (uint8_t)kind,
   };
}

/* The G45 sampler message table (PRM V4 p.160): message type, length and
 * SIMD mode give the instruction.  Lengths below include a header when
 * there is one (+1): the VS (SIMD4x2) always sends one on Gen4
 * (elk_vec4_nir.cpp), the FS only for offsets and the like.
 */
static enum p4_msg
classify(bool vs, uint32_t type, uint32_t mlen, uint32_t exec_size)
{
   if (type == 3)
      return P4_MSG_LD;
   if (vs) {
      switch (type) {
      case 0:  return P4_MSG_COMPARE;                       /* sample_c 2 */
      case 1:  return mlen >= 4 ? P4_MSG_COMPARE : P4_MSG_SAMPLE;  /* l_c 3, l 2 */
      default: return mlen <= 3 ? P4_MSG_RESINFO : P4_MSG_SAMPLE;  /* resinfo 2, g 4 */
      }
   }
   if (exec_size == EXEC_SIZE_16) {
      if (type == 2)
         return mlen >= 9 ? P4_MSG_COMPARE : P4_MSG_RESINFO;  /* c 9, resinfo 3 */
      return P4_MSG_SAMPLE;
   }
   /* SIMD8: sample 4, killpix 4, sample_b_c 6, sample_l_c 6, sample_g 7/10. */
   if (type == 0 || type == 1)
      return mlen >= 6 ? P4_MSG_COMPARE : P4_MSG_SAMPLE;
   return P4_MSG_SAMPLE;
}

/* Decodes the SENDs of a kernel; false when the kernel could not be read
 * completely (no contents, no End Of Thread, or a SEND whose descriptor is
 * not an immediate).
 */
static bool
scan_kernel(const struct g4val_ref *k, bool vs, struct p4_facts *f)
{
   if (k->dw == NULL || k->size < 16)
      return false;
   bool complete = true;
   for (uint32_t p = 0; p + 16 <= k->size; p += 16) {
      const uint32_t *insn = k->dw + p / 4;
      if ((insn[0] & 0x7f) != EU_OPCODE_SEND)
         continue;
      if (((insn[1] >> 10) & 3) != EU_REG_FILE_IMM) {
         complete = false;
         continue;
      }
      const uint32_t d = insn[3];
      const uint32_t sfid = (d >> 24) & 0xf;
      const uint32_t mlen = (d >> 20) & 0xf;
      const uint32_t exec_size = (insn[0] >> 21) & 7;
      if (sfid == SFID_SAMPLER) {
         add_pair(f, vs ? G4VAL_BT_VS : G4VAL_BT_PS, d & 0xff, (d >> 8) & 0xf,
                  classify(vs, (d >> 12) & 0xf, mlen, exec_size));
      } else if (sfid == SFID_DP_WRITE && !vs && ((d >> 12) & 7) == DP_WRITE_RT) {
         const uint32_t bt = d & 0xff;
         f->rt_mask[bt / 32] |= 1u << (bt % 32);
         const uint32_t ctrl = (d >> 8) & 7;
         f->dual_src |= ctrl == 2 || ctrl == 3;
      }
      if (d >> 31)
         return complete;
   }
   return false;
}

static void
compute_facts(struct g4val_ctx *ctx, const struct g4val_draw *draw,
              struct p4_facts *f)
{
   const struct g4val_capture *cap = ctx->cap;
   if (cap->ann != NULL) {
      if (draw->ann_draw == G4VAL_NONE)
         return;   /* an annotated capture without this draw: unknown */
      const struct g4val_cap_ann_draw *ad = &cap->ann->draws[draw->ann_draw];
      f->rt_known = true;
      for (uint32_t i = 0; i < ad->rt_count; i++)
         f->rt_mask[i / 32] |= 1u << (i % 32);
      f->pairs_known = true;
      for (uint32_t i = 0; i < ad->pair_count; i++) {
         const struct g4val_ann_pair *p = &ad->pairs[i];
         if (p->stage != G4VAL_ANN_STAGE_VS && p->stage != G4VAL_ANN_STAGE_WM)
            continue;
         const enum p4_msg kind = (p->flags & G4VAL_ANN_PAIR_LD) ? P4_MSG_LD :
                                  (p->flags & G4VAL_ANN_PAIR_SHADOW) ? P4_MSG_COMPARE :
                                  P4_MSG_SAMPLE;
         add_pair(f, p->stage == G4VAL_ANN_STAGE_VS ? G4VAL_BT_VS : G4VAL_BT_PS,
                  p->surface, p->sampler, kind);
      }
      return;
   }

   /* Not annotated: the kernels.  The VS runs whenever VS Enable is set;
    * the WM kernel was resolved only with Thread Dispatch Enable.
    */
   f->from_kernel = true;
   const uint32_t *vs = draw->unit[G4VAL_UNIT_VS].dw;
   bool vs_ok = true;
   if (vs != NULL && g4val_get_bool(vs, F(VS_STATE, ENABLE)))
      vs_ok = scan_kernel(&draw->kernel[G4VAL_UNIT_VS], true, f);
   const bool wm_ok = scan_kernel(&draw->kernel[G4VAL_UNIT_WM], false, f);
   f->rt_known = wm_ok;
   f->dual_src_known = wm_ok;
   f->pairs_known = vs_ok && wm_ok && f->pair_count < P4_MAX_PAIRS;
   if (!wm_ok)
      memset(f->rt_mask, 0, sizeof(f->rt_mask));
}

/* Cached per draw in the scratch of S-07 (words 5-7): the draw's ordinal
 * + 1, its address, and the facts under ctx->draw_mem.
 */
const struct p4_facts *
p4_facts(struct g4val_ctx *ctx, const struct g4val_draw *draw)
{
   static const struct p4_facts unknown;
   uint64_t *s = ctx->rule_scratch[G4VAL_RULE_S_07];
   if (s[5] == draw->ordinal + 1ull && s[6] == (uintptr_t)draw && s[7] != 0)
      return (const struct p4_facts *)(uintptr_t)s[7];
   struct p4_facts *f = rzalloc(ctx->draw_mem, struct p4_facts);
   if (f == NULL)
      return &unknown;
   f->ordinal = draw->ordinal + 1;
   compute_facts(ctx, draw, f);
   s[5] = draw->ordinal + 1ull;
   s[6] = (uintptr_t)draw;
   s[7] = (uintptr_t)f;
   return f;
}

uint32_t
p4_rt_count(const struct p4_facts *f)
{
   uint32_t n = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(f->rt_mask); i++)
      n += util_bitcount(f->rt_mask[i]);
   return n;
}

/* ------------------------------------------------------------------------
 * Surface helpers
 * ------------------------------------------------------------------------ */

static const char *const surftype_names[8] = {
   "1D", "2D", "3D", "CUBE", "BUFFER", "5", "6", "NULL",
};

struct surf {
   uint32_t type, format, width, height, depth, lod, min_lod;
   uint32_t min_array, rt_extent;
   uint32_t pitch, x_offset, y_offset;
   bool tiled, ymajor, blend;
   uint32_t cube_faces;
};

static void
get_surf(const struct g4val_ctx *ctx, const uint32_t *ss, struct surf *s)
{
   s->type = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, SURFACE_TYPE));
   s->format = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, FORMAT));
   s->width = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, WIDTH)) + 1;
   s->height = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, HEIGHT)) + 1;
   s->depth = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, DEPTH)) + 1;
   s->lod = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, MIP_COUNT_LOD));
   s->min_lod = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, MIN_LOD));
   s->min_array = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, MIN_ARRAY_ELEMENT));
   s->rt_extent = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, RT_VIEW_EXTENT));
   s->pitch = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, PITCH)) + 1;
   /* X Offset is PixelOffset[8:2], Y Offset RowOffset[4:1]. */
   s->x_offset = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, X_OFFSET)) * 4;
   s->y_offset = (uint32_t)g4val_get(ss, F(RENDER_SURFACE_STATE, Y_OFFSET)) * 2;
   s->tiled = g4val_get_bool(ss, F(RENDER_SURFACE_STATE, TILED));
   s->ymajor = g4val_get_bool(ss, F(RENDER_SURFACE_STATE, TILE_WALK));
   s->blend = g4val_get_bool(ss, F(RENDER_SURFACE_STATE, BLEND_ENABLE));
   s->cube_faces =
      (uint32_t)(g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_NEG_X)) |
                 g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_POS_X)) << 1 |
                 g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_NEG_Y)) << 2 |
                 g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_POS_Y)) << 3 |
                 g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_NEG_Z)) << 4 |
                 g4val_get(ss, F(RENDER_SURFACE_STATE, CUBE_POS_Z)) << 5);
}

static const char *
bt_name(enum g4val_bt bt)
{
   return bt == G4VAL_BT_VS ? "VS" : "PS";
}

/* Whether the entry is a render target of the draw. */
static bool
surface_is_rt(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   if (ev->surf->bt != G4VAL_BT_PS)
      return false;
   return p4_is_rt(p4_facts(ctx, ev->draw), ev->surf->index);
}

/* ------------------------------------------------------------------------
 * S rules
 * ------------------------------------------------------------------------ */

/* S-01: BINDING_TABLE_STATE bits 4:0 are reserved MBZ: the Surface State
 * Pointer is SurfaceStateOffset[31:5] (PRM V4 s.4.7.1, PDF p.112).  The
 * table's own alignment is the field encoding of BINDING_TABLE_POINTERS;
 * that the state lies in the state object and in one allocation is K-05
 * and K-06.
 */
void
g4val_check_S_01(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->entry & 0x1f) {
      g4val_finding(ctx, G4VAL_RULE_S_01, ev->pkt, ctx->state.btp.seq,
                    "%s binding table entry %u is 0x%08x: bits 4:0 are not "
                    "zero (SURFACE_STATE not 32-byte aligned)",
                    bt_name(su->bt), su->index, su->entry);
   }
}

/* S-02 is subsumed: the relocation of Surface Base Address is K-04 and
 * EXEC_OBJECT_WRITE on render-target objects is K-08 (P3); g4vk sets no
 * relocation write domain, only the exec-object flag (g4vk_queue.c), so
 * the design's "relocation carries WRITE" does not apply (correction
 * 11.3).  K-08 can take the render-target set of a draw from p4_facts()
 * (g4val_rules_p4.h) on unannotated captures.  It stays a STUB.
 */
G4VAL_STUB_CHECK(S_02)

/* S-03: tiled surfaces: base 4 KiB aligned, pitch a multiple of the tile
 * width (512 B X, 128 B Y), SURFTYPE_BUFFER linear; every surface: one row
 * of the base level fits in the pitch (PRM V4 pp.121-126).
 */
void
g4val_check_S_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->null || su->ss.dw == NULL)
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   const char *bt = bt_name(su->bt);
   if (s.type == SURFTYPE_BUFFER) {
      if (s.tiled)
         g4val_finding(ctx, G4VAL_RULE_S_03, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: SURFTYPE_BUFFER is tiled", bt, su->index);
      return;
   }
   if (s.tiled) {
      const uint32_t tw = s.ymajor ? 128 : 512;
      if (su->base.addr % 4096)
         g4val_finding(ctx, G4VAL_RULE_S_03, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: tiled base 0x%08" PRIx64 " is not 4 KiB "
                       "aligned", bt, su->index, su->base.addr);
      if (s.pitch % tw)
         g4val_finding(ctx, G4VAL_RULE_S_03, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: %c-tiled pitch %u is not a multiple of %u",
                       bt, su->index, s.ymajor ? 'Y' : 'X', s.pitch, tw);
   }
   struct p4_format fmt;
   p4_format(s.format, &fmt);
   if (fmt.known && fmt.bpb >= 8) {
      const uint64_t row = (uint64_t)DIV_ROUND_UP(s.width, fmt.bw) * fmt.bpb / 8;
      if (row > s.pitch)
         g4val_finding(ctx, G4VAL_RULE_S_03, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: a row of %u %s pixels is %" PRIu64
                       " bytes, more than the pitch %u", bt, su->index,
                       s.width, fmt.name, row, s.pitch);
   }
}

/* S-04: TILEWALK_YMAJOR is UNDEFINED for render targets of 128 bits per
 * element (PRM V4 p.115, p.126).  The design's "g4vk policy: linear or X"
 * is not a hardware rule and is not checked (correction 11.3).
 */
void
g4val_check_S_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->null || su->ss.dw == NULL || !surface_is_rt(ctx, ev))
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   struct p4_format fmt;
   p4_format(s.format, &fmt);
   if (s.tiled && s.ymajor && fmt.bpb == 128)
      g4val_finding(ctx, G4VAL_RULE_S_04, ev->pkt, ctx->state.btp.seq,
                    "render target %u: Y-major tiled %s (128 bpe)", su->index,
                    fmt.name);
}

/* S-05: size limits per surface type; a cube has Width == Height and
 * Depth 0 (no cube arrays) (PRM V4 pp.122-125).
 */
void
g4val_check_S_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->null || su->ss.dw == NULL)
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   const char *bt = bt_name(su->bt);
   switch (s.type) {
   case SURFTYPE_1D:
      if (s.height != 1)
         g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: 1D with Height %u", bt, su->index, s.height);
      if (s.depth > 512)
         g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: 1D array of %u elements (max 512)", bt,
                       su->index, s.depth);
      break;
   case SURFTYPE_2D:
      if (s.depth > 512)
         g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: 2D array of %u elements (max 512)", bt,
                       su->index, s.depth);
      break;
   case SURFTYPE_3D:
      if (s.width > 2048 || s.height > 2048 || s.depth > 2048)
         g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: 3D %ux%ux%u exceeds 2048", bt, su->index,
                       s.width, s.height, s.depth);
      break;
   case SURFTYPE_CUBE:
      if (s.width != s.height || s.depth != 1)
         g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                       "%s surface %u: cube %ux%u with Depth %u (needs a square "
                       "face and Depth 0)", bt, su->index, s.width, s.height,
                       s.depth - 1);
      break;
   case SURFTYPE_BUFFER:
      break;
   default:
      g4val_finding(ctx, G4VAL_RULE_S_05, ev->pkt, ctx->state.btp.seq,
                    "%s surface %u: reserved Surface Type %u", bt, su->index,
                    s.type);
      break;
   }
}

/* S-06: X/Y Offset [DevCTG+] (PRM V4 pp.128-129): zero for linear
 * surfaces and for element sizes other than 8..128 bits; X within the
 * tile (X tiles [0, 512/Bpe - 4], Y tiles [0, 128/Bpe - 4]); Y within
 * [0, 6] (X) or [0, 30] (Y); Y zero for render targets whose array index
 * is not zero (Minimum Array Element).
 */
void
g4val_check_S_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->null || su->ss.dw == NULL)
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   if (s.x_offset == 0 && s.y_offset == 0)
      return;
   const char *bt = bt_name(su->bt);
   const uint32_t cpp = p4_format_cpp(s.format);
   if (!s.tiled || cpp == 0) {
      g4val_finding(ctx, G4VAL_RULE_S_06, ev->pkt, ctx->state.btp.seq,
                    "%s surface %u: X/Y Offset (%u, %u) on a %s surface",
                    bt, su->index, s.x_offset, s.y_offset,
                    !s.tiled ? "linear" : "non-power-of-two element");
      return;
   }
   const uint32_t xmax = (s.ymajor ? 128 : 512) / cpp - 4;
   const uint32_t ymax = s.ymajor ? 30 : 6;
   if (s.x_offset > xmax || s.y_offset > ymax)
      g4val_finding(ctx, G4VAL_RULE_S_06, ev->pkt, ctx->state.btp.seq,
                    "%s surface %u: X/Y Offset (%u, %u) outside the tile "
                    "(max %u, %u)", bt, su->index, s.x_offset, s.y_offset,
                    xmax, ymax);
   if (s.y_offset != 0 && s.min_array != 0 && surface_is_rt(ctx, ev))
      g4val_finding(ctx, G4VAL_RULE_S_06, ev->pkt, ctx->state.btp.seq,
                    "render target %u: Y Offset %u with Minimum Array Element %u",
                    su->index, s.y_offset, s.min_array);
}

/* S-07: the render targets of a draw agree with each other: Surface Type
 * (unless NULL), LOD, Depth, and Width/Height unless 1D/2D with Depth 0
 * and LOD 0 (PRM V4 pp.113, 122-125).  Depth buffer against render targets
 * is C-16; null render targets against the depth buffer are S-11.
 */
void
g4val_check_S_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *draw = ev->draw;
   const struct p4_facts *f = p4_facts(ctx, draw);
   if (!f->rt_known)
      return;
   const struct g4val_surface_use *first = NULL;
   struct surf a;
   for (uint32_t i = 0; i < draw->surface_count[G4VAL_BT_PS]; i++) {
      const struct g4val_surface_use *su = p4_surface(draw, G4VAL_BT_PS, i);
      if (su == NULL || !p4_is_rt(f, i) || su->null || su->ss.dw == NULL)
         continue;
      if (first == NULL) {
         first = su;
         get_surf(ctx, su->ss.dw, &a);
         continue;
      }
      struct surf b;
      get_surf(ctx, su->ss.dw, &b);
      const bool small = (a.type == SURFTYPE_1D || a.type == SURFTYPE_2D) &&
                         (b.type == SURFTYPE_1D || b.type == SURFTYPE_2D) &&
                         a.depth == 1 && b.depth == 1 && a.lod == 0 && b.lod == 0;
      if (a.type != b.type)
         g4val_finding(ctx, G4VAL_RULE_S_07, ev->pkt, ctx->state.btp.seq,
                       "render targets %u and %u: Surface Type %s and %s",
                       first->index, i, surftype_names[a.type & 7],
                       surftype_names[b.type & 7]);
      else if (a.lod != b.lod || a.depth != b.depth)
         g4val_finding(ctx, G4VAL_RULE_S_07, ev->pkt, ctx->state.btp.seq,
                       "render targets %u and %u: LOD %u/%u, Depth %u/%u",
                       first->index, i, a.lod, b.lod, a.depth - 1, b.depth - 1);
      else if (!small && (a.width != b.width || a.height != b.height))
         g4val_finding(ctx, G4VAL_RULE_S_07, ev->pkt, ctx->state.btp.seq,
                       "render targets %u and %u: %ux%u and %ux%u (only "
                       "non-array 1D/2D at LOD 0 may differ)", first->index, i,
                       a.width, a.height, b.width, b.height);
   }
}

/* S-08: a render target's format can be rendered to on G45, a surface with
 * Color Blend Enable is blendable, and integer formats never blend (PRM V4
 * pp.130-135, V2 p.324).
 */
void
g4val_check_S_08(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_surface_use *su = ev->surf;
   if (su->null || su->ss.dw == NULL || !surface_is_rt(ctx, ev))
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   struct p4_format fmt;
   p4_format(s.format, &fmt);
   if (!fmt.render)
      g4val_finding(ctx, G4VAL_RULE_S_08, ev->pkt, ctx->state.btp.seq,
                    "render target %u: format %s (%03xh) is not a render "
                    "target format on G45", su->index, fmt.name, s.format);
   else if (s.blend && (fmt.integer || !fmt.blend))
      g4val_finding(ctx, G4VAL_RULE_S_08, ev->pkt, ctx->state.btp.seq,
                    "render target %u: Color Blend Enable on %s, which G45 "
                    "cannot blend", su->index, fmt.name);
}

/* The surfaces sampler @sampler of stage @bt is used with (non-ld,
 * non-resinfo messages), as binding-table indices; returns their count.
 */
static uint32_t
sampled_with(const struct p4_facts *f, enum g4val_bt bt, uint32_t sampler,
             const struct p4_pair **out, uint32_t max)
{
   uint32_t n = 0;
   for (uint32_t i = 0; i < f->pair_count && n < max; i++) {
      const struct p4_pair *p = &f->pairs[i];
      if (p->bt == bt && p->sampler == sampler &&
          (p->kind == P4_MSG_SAMPLE || p->kind == P4_MSG_COMPARE))
         out[n++] = p;
   }
   return n;
}

/* S-09: a cube sampled with TEXCOORDMODE_CLAMP on any axis has all six
 * Cube Face Enables set (PRM V4 p.120).  Checked from the sampler side:
 * the SURFACE event does not know the sampler.
 */
void
g4val_check_S_09(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (sm->state.dw == NULL || g4val_get_bool(sm->state.dw, F(SAMPLER_STATE, DISABLE)))
      return;
   const uint32_t *st = sm->state.dw;
   const bool clamp = g4val_get(st, F(SAMPLER_STATE, TCX_MODE)) == 2 ||
                      g4val_get(st, F(SAMPLER_STATE, TCY_MODE)) == 2 ||
                      g4val_get(st, F(SAMPLER_STATE, TCZ_MODE)) == 2;
   if (!clamp)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   const struct p4_pair *pairs[16];
   const uint32_t n = sampled_with(f, sm->bt, sm->index, pairs, ARRAY_SIZE(pairs));
   for (uint32_t i = 0; i < n; i++) {
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, pairs[i]->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      struct surf s;
      get_surf(ctx, su->ss.dw, &s);
      if (s.type == SURFTYPE_CUBE && s.cube_faces != 0x3f)
         g4val_finding(ctx, G4VAL_RULE_S_09, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u (TEXCOORDMODE_CLAMP) on cube surface %u "
                       "with Cube Face Enables 0x%02x", bt_name(sm->bt), sm->index,
                       su->index, s.cube_faces);
   }
}

static void
xtile_rows(const struct g4val_surface_use *su, const struct surf *s,
           struct p4_xtile_rows *out)
{
   const uint32_t cpp = p4_format_cpp(s->format);
   if (s->type != SURFTYPE_2D || !s->tiled || s->ymajor || s->depth != 1 ||
       s->lod != 0 || s->min_lod != 0 || s->min_array != 0 || cpp == 0 ||
       s->pitch % 512 != 0 || su->base.offset % 4096 != 0)
      return;
   out->valid = true;
   out->tiles_per_row = s->pitch / 512;
   out->tile = su->base.offset / 4096;
   out->c0 = s->x_offset * cpp / 512;
   out->c1 = ((s->x_offset + s->width) * cpp - 1) / 512;
   out->y0 = s->y_offset;
   out->y1 = s->y_offset + s->height;
}

static void
subresources(const struct g4val_surface_use *su, const struct surf *s, bool rt,
             struct p4_subresources *out)
{
   struct p4_format fmt;
   p4_format(s->format, &fmt);
   if (s->type != SURFTYPE_2D || !fmt.known || s->x_offset != 0 ||
       s->y_offset != 0)
      return;
   *out = (struct p4_subresources) {
      .valid = true,
      .base = su->base.offset,
      .bpb = fmt.bpb,
      .bw = fmt.bw,
      .bh = fmt.bh,
      .width = s->width,
      .height = s->height,
      .pitch = s->pitch,
      .tiled = s->tiled,
      .ymajor = s->ymajor,
      .level0 = rt ? s->lod : s->min_lod,
      .levels = rt ? 1 : s->lod + 1,
      .layer0 = s->min_array,
      .layers = rt ? s->rt_extent + 1 : s->depth,
   };
}

void
p4_coverage(const struct g4val_ctx *ctx, const struct g4val_surface_use *su,
            bool rt, struct p4_coverage *out)
{
   memset(out, 0, sizeof(*out));
   if (su == NULL || su->null || su->ss.dw == NULL ||
       su->base.bo == G4VAL_NONE)
      return;
   struct surf s;
   get_surf(ctx, su->ss.dw, &s);
   xtile_rows(su, &s, &out->rows);
   subresources(su, &s, rt, &out->sub);
}

static bool
subresources_apart(const struct p4_subresources *a,
                   const struct p4_subresources *b)
{
   if (!a->valid || !b->valid || a->base != b->base || a->bpb != b->bpb ||
       a->bw != b->bw || a->bh != b->bh || a->width != b->width ||
       a->height != b->height || a->pitch != b->pitch ||
       a->tiled != b->tiled || a->ymajor != b->ymajor)
      return false;
   return a->level0 >= b->level0 + b->levels ||
          b->level0 >= a->level0 + a->levels ||
          a->layer0 >= b->layer0 + b->layers ||
          b->layer0 >= a->layer0 + a->layers;
}

static bool
xtile_rows_apart(const struct p4_xtile_rows *a,
                 const struct p4_xtile_rows *b)
{
   if (!a->valid || !b->valid || a->tiles_per_row != b->tiles_per_row)
      return false;
   const uint64_t t = a->tiles_per_row;
   const uint32_t ka0 = a->y0 / 8, ka1 = (a->y1 - 1) / 8;
   const uint32_t kb0 = b->y0 / 8, kb1 = (b->y1 - 1) / 8;
   /* Tile rows of both, pairwise; larger surfaces count as overlapping. */
   if ((uint64_t)(ka1 - ka0 + 1) * (kb1 - kb0 + 1) > 65536)
      return false;
   for (uint32_t ka = ka0; ka <= ka1; ka++) {
      const uint64_t at0 = a->tile + ka * t + a->c0;
      const uint64_t at1 = a->tile + ka * t + a->c1;
      /* Rows inside the tile row, [0, 8). */
      const uint32_t ar0 = MAX2(a->y0, ka * 8) - ka * 8;
      const uint32_t ar1 = MIN2(a->y1, ka * 8 + 8) - ka * 8;
      for (uint32_t kb = kb0; kb <= kb1; kb++) {
         const uint64_t bt0 = b->tile + kb * t + b->c0;
         const uint64_t bt1 = b->tile + kb * t + b->c1;
         if (at1 < bt0 || bt1 < at0)
            continue;
         const uint32_t br0 = MAX2(b->y0, kb * 8) - kb * 8;
         const uint32_t br1 = MIN2(b->y1, kb * 8 + 8) - kb * 8;
         if (ar0 < br1 && br0 < ar1)
            return false;
      }
   }
   return true;
}

bool
p4_coverage_apart(const struct p4_coverage *a, const struct p4_coverage *b)
{
   return xtile_rows_apart(&a->rows, &b->rows) ||
          subresources_apart(&a->sub, &b->sub);
}

/* Byte range of a resolved surface in its object. */
static bool
overlaps(const struct g4val_ref *a, const struct g4val_ref *b)
{
   return a->bo != G4VAL_NONE && a->bo == b->bo &&
          a->offset < b->offset + b->size && b->offset < a->offset + a->size;
}

/* S-10 (WARN): a surface the draw samples is not also one of its render
 * targets or its depth buffer (same object, overlapping bytes, and for a
 * render target no proof that they share no texel, p4_coverage_apart: a mip
 * generation samples one level while it renders to the next).
 */
void
g4val_check_S_10(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *draw = ev->draw;
   const struct p4_facts *f = p4_facts(ctx, draw);
   if (!f->rt_known || !f->pairs_known)
      return;
   for (uint32_t p = 0; p < f->pair_count; p++) {
      const struct p4_pair *pr = &f->pairs[p];
      const struct g4val_surface_use *src = p4_surface(draw, pr->bt, pr->surface);
      if (src == NULL || src->null || src->base.bo == G4VAL_NONE)
         continue;
      if (overlaps(&src->base, &draw->depth)) {
         g4val_finding(ctx, G4VAL_RULE_S_10, ev->pkt, ctx->state.depth.seq,
                       "%s surface %u is read while object %u is the depth buffer",
                       bt_name(pr->bt), pr->surface, draw->depth.bo);
      }
      for (uint32_t i = 0; i < draw->surface_count[G4VAL_BT_PS]; i++) {
         const struct g4val_surface_use *rt = p4_surface(draw, G4VAL_BT_PS, i);
         if (rt == NULL || !p4_is_rt(f, i) || rt->null || rt == src)
            continue;
         if (!overlaps(&src->base, &rt->base))
            continue;
         struct p4_coverage a, b;
         p4_coverage(ctx, src, false, &a);
         p4_coverage(ctx, rt, true, &b);
         if (!p4_coverage_apart(&a, &b))
            g4val_finding(ctx, G4VAL_RULE_S_10, ev->pkt, ctx->state.btp.seq,
                          "%s surface %u is read while render target %u writes "
                          "the same bytes of object %u", bt_name(pr->bt),
                          pr->surface, i, rt->base.bo);
      }
   }
}

/* S-11: every SURFTYPE_NULL render target of a draw with a depth buffer
 * has the depth buffer's Width, Height, LOD and Minimum Array Element.
 * Width/Height/LOD restate the PRM rule for all render targets (V4 p.113);
 * Minimum Array Element is the project finding recorded in
 * genX_draw_bindings.c emit_rt_surfaces (no STATUS entry).  When the
 * render-target set is unknown (no annotation and no dispatched WM
 * kernel), entry 0 is taken as a render target if it is NULL: g4vk puts
 * the render targets first.
 */
void
g4val_check_S_11(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_draw *draw = ev->draw;
   const struct g4val_state *st = &ctx->state;
   if (!st->depth.valid ||
       g4val_get(st->depth_dw, F(3DSTATE_DEPTH_BUFFER, SURFACE_TYPE)) == SURFTYPE_NULL)
      return;
   const uint32_t *db = st->depth_dw;
   const uint32_t dw = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, WIDTH)) + 1;
   const uint32_t dh = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, HEIGHT)) + 1;
   const uint32_t dlod = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, LOD));
   const uint32_t dmin = (uint32_t)g4val_get(db, F(3DSTATE_DEPTH_BUFFER, MIN_ARRAY_ELEMENT));
   const struct p4_facts *f = p4_facts(ctx, draw);
   for (uint32_t i = 0; i < draw->surface_count[G4VAL_BT_PS]; i++) {
      const struct g4val_surface_use *su = p4_surface(draw, G4VAL_BT_PS, i);
      if (su == NULL || su->ss.dw == NULL)
         continue;
      if (f->rt_known ? !p4_is_rt(f, i) : i != 0)
         continue;
      struct surf s;
      get_surf(ctx, su->ss.dw, &s);
      if (s.type != SURFTYPE_NULL)
         continue;
      if (s.width != dw || s.height != dh || s.lod != dlod || s.min_array != dmin)
         g4val_finding(ctx, G4VAL_RULE_S_11, ev->pkt, st->depth.seq,
                       "null render target %u: %ux%u LOD %u element %u, depth "
                       "buffer %ux%u LOD %u element %u", i, s.width, s.height,
                       s.lod, s.min_array, dw, dh, dlod, dmin);
   }
}

/* ------------------------------------------------------------------------
 * M rules
 * ------------------------------------------------------------------------ */

#define MAPFILTER_NEAREST 0
#define MAPFILTER_LINEAR 1
#define MAPFILTER_ANISOTROPIC 2
#define MIPFILTER_LINEAR 3
#define TCM_WRAP 0
#define TCM_CLAMP 2
#define TCM_CUBE 3

static bool
sampler_live(const struct g4val_ctx *ctx, const struct g4val_sampler_use *sm)
{
   return sm->state.dw != NULL &&
          !g4val_get_bool(sm->state.dw, F(SAMPLER_STATE, DISABLE));
}

/* M-01 is subsumed: the sampler table and border colour pointers are
 * 32-byte granular fields (Format GeneralStateOffset[31:5]), and their
 * resolution, relocation and allocation are K-03, K-04 and K-05
 * (correction 11.3).  It stays a STUB.
 */
G4VAL_STUB_CHECK(M_01)

/* M-02 (STATUS M5a hang table): no compare message (sample_c, sample_b_c,
 * sample_l_c) on a cube or array surface.  Array: a 1D/2D surface with
 * Depth > 0.
 */
void
g4val_check_M_02(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   for (uint32_t i = 0; i < f->pair_count; i++) {
      const struct p4_pair *p = &f->pairs[i];
      if (p->bt != sm->bt || p->sampler != sm->index || p->kind != P4_MSG_COMPARE)
         continue;
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, p->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      struct surf s;
      get_surf(ctx, su->ss.dw, &s);
      if (s.type == SURFTYPE_CUBE ||
          ((s.type == SURFTYPE_1D || s.type == SURFTYPE_2D) && s.depth > 1))
         g4val_finding(ctx, G4VAL_RULE_M_02, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u: shadow compare on %s surface %u%s",
                       bt_name(sm->bt), sm->index, surftype_names[s.type & 7],
                       p->surface, s.type == SURFTYPE_CUBE ? "" : " (array)");
   }
}

/* M-03: a cube surface is addressed with CUBE or CLAMP only, the same on
 * all three axes (PRM V4 p.146; STATUS M5a: REPEAT on a cube hung).
 */
void
g4val_check_M_03(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const uint32_t *st = sm->state.dw;
   const uint32_t x = (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCX_MODE));
   const uint32_t y = (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCY_MODE));
   const uint32_t z = (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCZ_MODE));
   if ((x == TCM_CUBE || x == TCM_CLAMP) && x == y && y == z)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   const struct p4_pair *pairs[16];
   const uint32_t n = sampled_with(f, sm->bt, sm->index, pairs, ARRAY_SIZE(pairs));
   for (uint32_t i = 0; i < n; i++) {
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, pairs[i]->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      if (g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, SURFACE_TYPE)) == SURFTYPE_CUBE)
         g4val_finding(ctx, G4VAL_RULE_M_03, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u: address modes %u/%u/%u on cube surface %u "
                       "(only CUBE or CLAMP, the same on all axes)",
                       bt_name(sm->bt), sm->index, x, y, z, pairs[i]->surface);
   }
}

/* M-04: only NEAREST and LINEAR min/mag filters for SURFTYPE_3D (PRM V4
 * pp.141-142).
 */
void
g4val_check_M_04(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const uint32_t min = (uint32_t)g4val_get(sm->state.dw, F(SAMPLER_STATE, MIN_FILTER));
   const uint32_t mag = (uint32_t)g4val_get(sm->state.dw, F(SAMPLER_STATE, MAG_FILTER));
   if (min <= MAPFILTER_LINEAR && mag <= MAPFILTER_LINEAR)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   const struct p4_pair *pairs[16];
   const uint32_t n = sampled_with(f, sm->bt, sm->index, pairs, ARRAY_SIZE(pairs));
   for (uint32_t i = 0; i < n; i++) {
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, pairs[i]->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      if (g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, SURFACE_TYPE)) == SURFTYPE_3D)
         g4val_finding(ctx, G4VAL_RULE_M_04, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u: min/mag filter %u/%u on 3D surface %u",
                       bt_name(sm->bt), sm->index, min, mag, pairs[i]->surface);
   }
}

/* M-05: no reserved encodings: Mip Mode Filter 2, Min/Mag Mode Filter 3-5
 * and 7, address modes 6-7 (PRM V4 pp.140-146; gen45.xml agrees).
 */
void
g4val_check_M_05(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const uint32_t *st = sm->state.dw;
   const uint32_t mip = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MIP_FILTER));
   const uint32_t min = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MIN_FILTER));
   const uint32_t mag = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MAG_FILTER));
   const uint32_t tc[3] = {
      (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCX_MODE)),
      (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCY_MODE)),
      (uint32_t)g4val_get(st, F(SAMPLER_STATE, TCZ_MODE)),
   };
   const bool bad_map = (min >= 3 && min <= 5) || min == 7 ||
                        (mag >= 3 && mag <= 5) || mag == 7;
   const bool bad_tc = tc[0] >= 6 || tc[1] >= 6 || tc[2] >= 6;
   if (mip == 2 || bad_map || bad_tc)
      g4val_finding(ctx, G4VAL_RULE_M_05, ev->pkt, ctx->state.pp.seq,
                    "%s sampler %u: reserved encoding (mip %u, min %u, mag %u, "
                    "address %u/%u/%u)", bt_name(sm->bt), sm->index, mip, min,
                    mag, tc[0], tc[1], tc[2]);
}

/* M-06: MIPFILTER_LINEAR and a min/mag filter other than NEAREST need a
 * format with "Sampling Engine Filtering", unless the message is a compare
 * (PRM V4 pp.140-142 with the format table, pp.130-135).
 */
void
g4val_check_M_06(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const uint32_t *st = sm->state.dw;
   const uint32_t mip = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MIP_FILTER));
   const uint32_t min = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MIN_FILTER));
   const uint32_t mag = (uint32_t)g4val_get(st, F(SAMPLER_STATE, MAG_FILTER));
   if (mip != MIPFILTER_LINEAR && min == MAPFILTER_NEAREST && mag == MAPFILTER_NEAREST)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   for (uint32_t i = 0; i < f->pair_count; i++) {
      const struct p4_pair *p = &f->pairs[i];
      if (p->bt != sm->bt || p->sampler != sm->index || p->kind != P4_MSG_SAMPLE)
         continue;
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, p->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      const uint32_t format = (uint32_t)g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, FORMAT));
      struct p4_format fmt;
      p4_format(format, &fmt);
      if (fmt.known && !fmt.filter)
         g4val_finding(ctx, G4VAL_RULE_M_06, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u: filters (min %u, mag %u, mip %u) on %s "
                       "surface %u, which G45 cannot filter", bt_name(sm->bt),
                       sm->index, min, mag, mip, fmt.name, p->surface);
   }
}

/* M-07 (WARN): a 1D surface is sampled with TCY = WRAP, as crocus forces
 * it (crocus_state.c SAMP_T_WRAP: the sampler reads the wrap of T on 1D).
 */
void
g4val_check_M_07(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const struct g4val_sampler_use *sm = ev->samp;
   if (!sampler_live(ctx, sm))
      return;
   const uint32_t y = (uint32_t)g4val_get(sm->state.dw, F(SAMPLER_STATE, TCY_MODE));
   if (y == TCM_WRAP)
      return;
   const struct p4_facts *f = p4_facts(ctx, ev->draw);
   const struct p4_pair *pairs[16];
   const uint32_t n = sampled_with(f, sm->bt, sm->index, pairs, ARRAY_SIZE(pairs));
   for (uint32_t i = 0; i < n; i++) {
      const struct g4val_surface_use *su = p4_surface(ev->draw, sm->bt, pairs[i]->surface);
      if (su == NULL || su->null || su->ss.dw == NULL)
         continue;
      if (g4val_get(su->ss.dw, F(RENDER_SURFACE_STATE, SURFACE_TYPE)) == SURFTYPE_1D)
         g4val_finding(ctx, G4VAL_RULE_M_07, ev->pkt, ctx->state.pp.seq,
                       "%s sampler %u: TCY address mode %u (not WRAP) on 1D "
                       "surface %u", bt_name(sm->bt), sm->index, y,
                       pairs[i]->surface);
   }
}
