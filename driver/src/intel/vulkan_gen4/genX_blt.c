/* Copyright © 2026 g4vk contributors
 * Copyright © 2018 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: crocus crocus_blt.c.
 *
 * Transfer commands on the BLT commands of the render ring, as crocus does
 * on Gen4/5 (crocus_blt.c): XY_SRC_COPY_BLT for copies, XY_COLOR_BLT for
 * fills.  Rules taken from there and from docs/research/07 D10:
 *
 *  - 8, 16 or 32 bits per pixel only (8bit / 565 / 32bit colour depth; the
 *    16-bit mode copies raw 16-bit values).  Other texel sizes (24, 48, 64,
 *    96, 128 bits) are copied as several 32/16/8-bit units per texel: a
 *    copy is raw bytes and X tiling is byte-addressed within a row, so
 *    scaling X coordinates and widths gives the same bytes;
 *  - pitch dword aligned, in bytes for linear and in dwords for tiled
 *    surfaces, and below 32768 of those units (signed 16-bit field).  A
 *    buffer whose row pitch or offset breaks that is copied one row at a
 *    time in 8-bit units (the pitch of a one-row blit is never used);
 *  - addresses naturally aligned to the pixel size;
 *  - coordinates are 16-bit: rectangles are split into 16384-pixel chunks;
 *  - no Y tiling ("gen4/5 can't handle Y tiled blits"): depth/stencil
 *    images (always Y-tiled) are copied through a linear temporary that a
 *    draw fills from, or writes into, the depth surface (genX_draw.c
 *    cmd_buffer_ds_read/ds_write);
 *  - MI_FLUSH around BLT use, so that the 3D pipeline's render cache and
 *    the blitter see each other's writes.
 *
 * Buffers are linear surfaces.  Whatever cannot be expressed puts the
 * command buffer in the error state with VK_ERROR_FEATURE_NOT_PRESENT
 * (listed in STATUS.md). */

#include <string.h>

#include "isl/isl.h"
#include "util/u_math.h"
#include "vk_format.h"

#include "genX_emit.h"

#define BLT_CHUNK 16384

static void
refuse(struct g4vk_cmd_buffer *cmd, const char *what)
{
   mesa_loge("g4vk: %s is not supported by the BLT copy path", what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

static uint32_t
color_depth_for_cpp(uint32_t cpp)
{
   switch (cpp) {
   case 4: return COLOR_DEPTH_32bit;
   case 2: return COLOR_DEPTH_565;
   case 1: return COLOR_DEPTH_8bit;
   default: UNREACHABLE("unsupported cpp");
   }
}

/* One side of a blit: a linear or X-tiled 2D surface at @bo + @offset. */
struct blt_surf {
   struct g4vk_bo *bo;
   uint64_t offset;
   uint32_t pitch_B;
   bool tiled;
};

static bool
blt_surf_ok(const struct blt_surf *s, uint32_t cpp)
{
   const uint32_t pitch = s->tiled ? s->pitch_B / 4 : s->pitch_B;
   return s->pitch_B % 4 == 0 && pitch > 0 && pitch < 32768 &&
          s->offset % cpp == 0 && s->offset <= UINT32_MAX;
}

static void
emit_copy_blt(struct g4vk_cmd_buffer *cmd, uint32_t cpp,
              const struct blt_surf *src, uint32_t src_x, uint32_t src_y,
              const struct blt_surf *dst, uint32_t dst_x, uint32_t dst_y,
              uint32_t w, uint32_t h)
{
   for (uint32_t cy = 0; cy < h; cy += BLT_CHUNK) {
      for (uint32_t cx = 0; cx < w; cx += BLT_CHUNK) {
         const uint32_t cw = MIN2(BLT_CHUNK, w - cx);
         const uint32_t ch = MIN2(BLT_CHUNK, h - cy);

         g4vk_emit(cmd, GENX(XY_SRC_COPY_BLT), blt) {
            blt.RasterOperation = 0xCC;
            blt.DestinationTilingEnable = dst->tiled;
            blt.SourceTilingEnable = src->tiled;
            blt.ColorDepth = color_depth_for_cpp(cpp);
            blt._32bppByteMask = cpp == 4 ? 0x3 : 0x1;
            blt.DestinationPitch = dst->tiled ? dst->pitch_B / 4 : dst->pitch_B;
            blt.SourcePitch = src->tiled ? src->pitch_B / 4 : src->pitch_B;
            blt.DestinationBaseAddress = g4vk_rw(dst->bo, dst->offset);
            blt.SourceBaseAddress = g4vk_ro(src->bo, src->offset);
            blt.DestinationX1Coordinate = dst_x + cx;
            blt.DestinationY1Coordinate = dst_y + cy;
            blt.DestinationX2Coordinate = dst_x + cx + cw;
            blt.DestinationY2Coordinate = dst_y + cy + ch;
            blt.SourceX1Coordinate = src_x + cx;
            blt.SourceY1Coordinate = src_y + cy;
         }
         /* crocus_blt.c: MI_FLUSH after every blit. */
         g4vk_emit_mi_flush(cmd, false);
      }
   }
}

/* A w x h (BLT units of @cpp bytes) copy between any two surfaces.  A
 * linear side whose pitch or offset is outside the BLT limits is copied a
 * row at a time, each row a one-row surface in strips of at most 32764
 * bytes (the pitch then only has to hold one strip); a tiled side has to
 * fit as it is.
 */
static bool
copy_rect(struct g4vk_cmd_buffer *cmd, uint32_t cpp,
          const struct blt_surf *src, uint32_t sx, uint32_t sy,
          const struct blt_surf *dst, uint32_t dx, uint32_t dy,
          uint32_t w, uint32_t h)
{
   const bool src_ok = blt_surf_ok(src, cpp);
   const bool dst_ok = blt_surf_ok(dst, cpp);
   if (src_ok && dst_ok) {
      emit_copy_blt(cmd, cpp, src, sx, sy, dst, dx, dy, w, h);
      return true;
   }
   if ((!src_ok && src->tiled) || (!dst_ok && dst->tiled) || w == 0) {
      refuse(cmd, "a pitch or offset outside the BLT limits");
      return false;
   }

   const uint32_t strip = 32764 / cpp;
   for (uint32_t row = 0; row < h; row++) {
      for (uint32_t c0 = 0; c0 < w; c0 += strip) {
         const uint32_t cw = MIN2(strip, w - c0);
         struct blt_surf s1 = *src, d1 = *dst;
         uint32_t x1 = sx + c0, y1 = sy + row, x2 = dx + c0, y2 = dy + row;
         if (!src_ok) {
            s1 = (struct blt_surf) {
               .bo = src->bo,
               .offset = src->offset + (uint64_t)y1 * src->pitch_B +
                         (uint64_t)x1 * cpp,
               .pitch_B = align(cw * cpp, 4),
            };
            x1 = y1 = 0;
         }
         if (!dst_ok) {
            d1 = (struct blt_surf) {
               .bo = dst->bo,
               .offset = dst->offset + (uint64_t)y2 * dst->pitch_B +
                         (uint64_t)x2 * cpp,
               .pitch_B = align(cw * cpp, 4),
            };
            x2 = y2 = 0;
         }
         /* XY_SRC_COPY_BLT coordinates are signed 16-bit (the exclusive
          * X2/Y2 included).
          */
         if (!blt_surf_ok(&s1, cpp) || !blt_surf_ok(&d1, cpp) ||
             x1 + cw > INT16_MAX || x2 + cw > INT16_MAX ||
             y1 + 1 > INT16_MAX || y2 + 1 > INT16_MAX) {
            refuse(cmd, "a pitch or offset outside the BLT limits");
            return false;
         }
         emit_copy_blt(cmd, cpp, &s1, x1, y1, &d1, x2, y2, cw, 1);
      }
   }
   return true;
}

static bool
copy_buffer_rect(struct g4vk_cmd_buffer *cmd, uint32_t cpp,
                 const struct blt_surf *buf, const struct blt_surf *img,
                 uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                 bool buf_to_img)
{
   if (buf_to_img)
      return copy_rect(cmd, cpp, buf, 0, 0, img, x, y, w, h);
   else
      return copy_rect(cmd, cpp, img, x, y, buf, 0, 0, w, h);
}

/* A linear range copy as rows of BLT_CHUNK bytes. */
void
genX(cmd_buffer_copy_buffer)(struct g4vk_cmd_buffer *cmd,
                             struct g4vk_bo *src, uint64_t src_offset,
                             struct g4vk_bo *dst, uint64_t dst_offset,
                             uint64_t size)
{
   if (size == 0)
      return;

   uint32_t cpp = 1;
   if ((src_offset | dst_offset | size) % 4 == 0)
      cpp = 4;
   else if ((src_offset | dst_offset | size) % 2 == 0)
      cpp = 2;

   if (src_offset + size > UINT32_MAX || dst_offset + size > UINT32_MAX) {
      refuse(cmd, "a copy beyond 4 GiB");
      return;
   }

   const uint32_t row_B = BLT_CHUNK;
   const uint32_t row_px = row_B / cpp;
   const uint64_t units = size / cpp;
   const uint64_t rows = units / row_px;
   const uint32_t rest = units % row_px;

   g4vk_emit_mi_flush(cmd, false);

   /* Full rows, at most 8192 per blit (Y coordinates are 16-bit). */
   for (uint64_t r = 0; r < rows; r += 8192) {
      const uint32_t h = MIN2(8192, rows - r);
      const struct blt_surf s = {
         .bo = src, .offset = src_offset + r * row_B, .pitch_B = row_B,
      };
      const struct blt_surf d = {
         .bo = dst, .offset = dst_offset + r * row_B, .pitch_B = row_B,
      };
      emit_copy_blt(cmd, cpp, &s, 0, 0, &d, 0, 0, row_px, h);
   }

   if (rest > 0) {
      const struct blt_surf s = {
         .bo = src, .offset = src_offset + rows * row_B, .pitch_B = row_B,
      };
      const struct blt_surf d = {
         .bo = dst, .offset = dst_offset + rows * row_B, .pitch_B = row_B,
      };
      emit_copy_blt(cmd, cpp, &s, 0, 0, &d, 0, 0, rest, 1);
   }
}

static void
emit_color_blt(struct g4vk_cmd_buffer *cmd, struct g4vk_bo *dst,
               uint64_t offset, uint32_t pitch_B, uint32_t w, uint32_t h,
               uint32_t color)
{
   g4vk_emit(cmd, GENX(XY_COLOR_BLT), blt) {
      blt.TilingEnable = false;
      blt.ColorDepth = COLOR_DEPTH_32bit;
      blt.RasterOperation = 0xF0;
      blt._32bppByteMask = 0x3;
      blt.DestinationPitch = pitch_B;
      blt.DestinationBaseAddress = g4vk_rw(dst, offset);
      blt.DestinationX1Coordinate = 0;
      blt.DestinationY1Coordinate = 0;
      blt.DestinationX2Coordinate = w;
      blt.DestinationY2Coordinate = h;
      blt.SolidPatternColor = color;
   }
   g4vk_emit_mi_flush(cmd, false);
}

/* @offset and @size are multiples of 4 (vkCmdFillBuffer rules). */
void
genX(cmd_buffer_fill_buffer)(struct g4vk_cmd_buffer *cmd,
                             struct g4vk_bo *dst, uint64_t offset,
                             uint64_t size, uint32_t data)
{
   if (size == 0)
      return;
   if (offset + size > UINT32_MAX) {
      refuse(cmd, "a fill beyond 4 GiB");
      return;
   }

   const uint32_t row_B = BLT_CHUNK;
   const uint32_t row_px = row_B / 4;
   const uint64_t units = size / 4;
   const uint64_t rows = units / row_px;
   const uint32_t rest = units % row_px;

   g4vk_emit_mi_flush(cmd, false);

   for (uint64_t r = 0; r < rows; r += 8192) {
      const uint32_t h = MIN2(8192, rows - r);
      emit_color_blt(cmd, dst, offset + r * row_B, row_B, row_px, h, data);
   }
   if (rest > 0)
      emit_color_blt(cmd, dst, offset + rows * row_B, row_B, rest, 1, data);
}

void
genX(cmd_buffer_update_buffer)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_bo *dst, uint64_t offset,
                               uint64_t size, const void *data)
{
   /* The data goes into the state stream (at most 65536 bytes, spec
    * limit) and is copied from there.
    */
   if (!g4vk_cmd_buffer_state_reserve(cmd, size))
      return;
   uint32_t src_offset;
   void *map = g4vk_cmd_buffer_state_alloc(cmd, size, 64, &src_offset);
   if (map == NULL)
      return;
   memcpy(map, data, size);

   genX(cmd_buffer_copy_buffer)(cmd, cmd->state_bo->bo, src_offset,
                                dst, offset, size);
}

/* The BLT view of one 2D slice of an image: base address of the tile that
 * contains the slice, plus the intra-tile offset of the slice origin.
 */
static bool
image_slice(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
            uint32_t level, uint32_t layer, uint32_t z, uint32_t cpp,
            struct blt_surf *out, uint32_t *x, uint32_t *y)
{
   const struct isl_surf *surf = &image->surf;

   if (surf->tiling != ISL_TILING_LINEAR && surf->tiling != ISL_TILING_X) {
      refuse(cmd, "a Y-tiled image (docs/research/07 D10)");
      return false;
   }

   uint64_t offset_B;
   uint32_t x_el, y_el, z_el;
   isl_surf_get_image_offset_B_tile_el(surf, level, layer, z, &offset_B,
                                       &x_el, &y_el, &z_el);
   assert(z_el == 0);

   *out = (struct blt_surf) {
      .bo = image->bo,
      .offset = image->offset + offset_B,
      .pitch_B = surf->row_pitch_B,
      .tiled = surf->tiling == ISL_TILING_X,
   };
   *x = x_el;
   *y = y_el;

   /* A linear pitch outside the BLT limits is handled by copy_rect. */
   if (out->offset % cpp != 0 || (out->tiled && !blt_surf_ok(out, cpp))) {
      refuse(cmd, "an image pitch or offset outside the BLT limits");
      return false;
   }
   return true;
}

/* vkCmdClearColorImage of a colour format the render path cannot write
 * (E5B9G9R9, and the formats sampled through a swizzle): the colour is
 * packed on the CPU (isl_color_value_pack, after the format swizzle) and
 * every level/layer/slice of @range is filled with XY_COLOR_BLT.  These
 * formats are 16 or 32 bits per texel (g4vk_formats.c).
 */
void
genX(cmd_buffer_clear_color_blt)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_image *image,
                                 const VkClearColorValue *color,
                                 const VkImageSubresourceRange *range)
{
   const enum isl_format format = g4vk_get_surface_format(image->vk.format);
   const uint32_t cpp = isl_format_get_layout(format)->bpb / 8;
   if (format == ISL_FORMAT_UNSUPPORTED || (cpp != 2 && cpp != 4)) {
      refuse(cmd, "a clear of this format");
      return;
   }

   /* Vulkan channel c is ISL channel swz[c] for the swizzled formats. */
   union isl_color_value value = { .u32 = { 0, 0, 0, 0 } };
   const uint8_t *swz = g4vk_format_swizzle(image->vk.format);
   for (uint32_t c = 0; c < 4; c++) {
      const uint32_t to = swz != NULL ? swz[c] : c;
      if (to < 4)
         value.u32[to] = color->uint32[c];
   }
   uint32_t packed[4] = { 0 };
   isl_color_value_pack(&value, format, packed);

   const uint32_t level_count = vk_image_subresource_level_count(&image->vk,
                                                                 range);
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk,
                                                                 range);
   g4vk_emit_mi_flush(cmd, false);
   for (uint32_t l = 0; l < level_count; l++) {
      const uint32_t level = range->baseMipLevel + l;
      const VkExtent3D ext = vk_image_mip_level_extent(&image->vk, level);
      const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
      const uint32_t slices = is_3d ? ext.depth : layer_count;
      for (uint32_t s = 0; s < slices; s++) {
         struct blt_surf dst;
         uint32_t x, y;
         if (!image_slice(cmd, image, level,
                          is_3d ? 0 : range->baseArrayLayer + s,
                          is_3d ? s : 0, cpp, &dst, &x, &y))
            return;
         if (!blt_surf_ok(&dst, cpp)) {
            refuse(cmd, "an image pitch or offset outside the BLT limits");
            return;
         }
         g4vk_emit(cmd, GENX(XY_COLOR_BLT), blt) {
            blt.TilingEnable = dst.tiled;
            blt.ColorDepth = color_depth_for_cpp(cpp);
            blt.RasterOperation = 0xF0;
            blt._32bppByteMask = cpp == 4 ? 0x3 : 0x1;
            blt.DestinationPitch = dst.tiled ? dst.pitch_B / 4 : dst.pitch_B;
            blt.DestinationBaseAddress = g4vk_rw(dst.bo, dst.offset);
            blt.DestinationX1Coordinate = x;
            blt.DestinationY1Coordinate = y;
            blt.DestinationX2Coordinate = x + ext.width;
            blt.DestinationY2Coordinate = y + ext.height;
            blt.SolidPatternColor = packed[0];
         }
         g4vk_emit_mi_flush(cmd, false);
      }
   }
}

/* G4VK_DEBUG=xbltclear (experiment, off by default; perf-small): a
 * load-op clear of a whole level of a single-sampled colour attachment as
 * XY_COLOR_BLT fills instead of a clear draw, as SNA fills on Gen4.  The
 * colour is packed on the CPU as for vkCmdClearColorImage of a
 * non-renderable format (isl_color_value_pack after the format swizzle);
 * sRGB formats (the linear-to-sRGB conversion of the render path) and
 * views whose texel size differs from the surface's are left to the draw.
 * Every check comes before the first command, so a false return has
 * emitted nothing.  The render cache and the blitter see each other's
 * writes through the MI_FLUSH before the first fill (rendering earlier in
 * the batch) and after each one (crocus_blt.c; validator rule B-05).
 */
bool
genX(cmd_buffer_clear_attachment_blt)(struct g4vk_cmd_buffer *cmd,
                                      struct g4vk_image *image,
                                      VkFormat vk_format, uint32_t level,
                                      uint32_t layer, uint32_t layer_count,
                                      const VkClearColorValue *color)
{
   const struct intel_device_info *devinfo =
      &g4vk_cmd_buffer_device(cmd)->physical->info;
   const struct isl_surf *surf = &image->surf;
   const enum isl_format format = g4vk_get_surface_format(vk_format);
   if (format == ISL_FORMAT_UNSUPPORTED || image->bo == NULL ||
       image->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       isl_format_is_srgb(format) ||
       !isl_format_supports_rendering(devinfo, format) ||
       (surf->tiling != ISL_TILING_LINEAR && surf->tiling != ISL_TILING_X))
      return false;
   const uint32_t bpb = isl_format_get_layout(format)->bpb;
   const uint32_t cpp = bpb / 8;
   /* 16 and 32 bits per texel, as the vkCmdClearColorImage fill. */
   if ((cpp != 2 && cpp != 4) ||
       isl_format_get_layout(surf->format)->bpb != bpb)
      return false;

   const VkExtent3D ext = vk_image_mip_level_extent(&image->vk, level);
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   struct blt_surf dst[8];
   uint32_t dx[8], dy[8];
   if (layer_count == 0 || layer_count > ARRAY_SIZE(dst))
      return false;
   for (uint32_t l = 0; l < layer_count; l++) {
      uint64_t offset_B;
      uint32_t x_el, y_el, z_el;
      isl_surf_get_image_offset_B_tile_el(surf, level,
                                          is_3d ? 0 : layer + l,
                                          is_3d ? layer + l : 0,
                                          &offset_B, &x_el, &y_el, &z_el);
      if (z_el != 0)
         return false;
      dst[l] = (struct blt_surf) {
         .bo = image->bo,
         .offset = image->offset + offset_B,
         .pitch_B = surf->row_pitch_B,
         .tiled = surf->tiling == ISL_TILING_X,
      };
      dx[l] = x_el;
      dy[l] = y_el;
      /* Coordinates are signed 16-bit, the exclusive X2/Y2 included. */
      if (!blt_surf_ok(&dst[l], cpp) || x_el + ext.width > INT16_MAX ||
          y_el + ext.height > INT16_MAX)
         return false;
   }

   /* Vulkan channel c is ISL channel swz[c] for the swizzled formats. */
   union isl_color_value value = { .u32 = { 0, 0, 0, 0 } };
   const uint8_t *swz = g4vk_format_swizzle(vk_format);
   for (uint32_t c = 0; c < 4; c++) {
      const uint32_t to = swz != NULL ? swz[c] : c;
      if (to < 4)
         value.u32[to] = color->uint32[c];
   }
   uint32_t packed[4] = { 0 };
   isl_color_value_pack(&value, format, packed);
   /* The fill pattern is the low cpp bytes of the colour register. */
   const uint32_t pattern = cpp == 2 ? packed[0] & 0xffff : packed[0];

   g4vk_emit_mi_flush(cmd, false);
   for (uint32_t l = 0; l < layer_count; l++) {
      g4vk_emit(cmd, GENX(XY_COLOR_BLT), blt) {
         blt.TilingEnable = dst[l].tiled;
         blt.ColorDepth = color_depth_for_cpp(cpp);
         blt.RasterOperation = 0xF0;
         blt._32bppByteMask = cpp == 4 ? 0x3 : 0x1;
         blt.DestinationPitch = dst[l].tiled ? dst[l].pitch_B / 4 :
                                               dst[l].pitch_B;
         blt.DestinationBaseAddress = g4vk_rw(dst[l].bo, dst[l].offset);
         blt.DestinationX1Coordinate = dx[l];
         blt.DestinationY1Coordinate = dy[l];
         blt.DestinationX2Coordinate = dx[l] + ext.width;
         blt.DestinationY2Coordinate = dy[l] + ext.height;
         blt.SolidPatternColor = pattern;
      }
      g4vk_emit_mi_flush(cmd, false);
   }
   g4vk_stat_cmd(cmd, blt_clears, 1);
   return true;
}

/* BLT unit size (bytes) of an image and the number of units per texel
 * (per block of a compressed format: the copies work in blocks; @bw/@bh
 * is the block size in texels).
 */
static bool
image_cpp(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image,
          uint32_t *cpp, uint32_t *scale, uint32_t *bw, uint32_t *bh)
{
   const struct isl_format_layout *fmtl =
      isl_format_get_layout(image->surf.format);

   if (fmtl->bd != 1) {
      refuse(cmd, "a 3D-block compressed image");
      return false;
   }
   *bw = fmtl->bw;
   *bh = fmtl->bh;
   if (image->vk.samples != VK_SAMPLE_COUNT_1_BIT) {
      refuse(cmd, "a multisampled image");
      return false;
   }
   const uint32_t texel_B = fmtl->bpb / 8;
   *cpp = texel_B % 4 == 0 ? 4 : texel_B % 2 == 0 ? 2 : 1;
   *scale = texel_B / *cpp;
   return true;
}

/* Slices (array layers or 3D depth slices) of a subresource region. */
static void
region_slices(const struct g4vk_image *image,
              const VkImageSubresourceLayers *sub, int32_t z,
              uint32_t depth, uint32_t *first_layer, uint32_t *first_z,
              uint32_t *count)
{
   if (image->vk.image_type == VK_IMAGE_TYPE_3D) {
      *first_layer = 0;
      *first_z = z;
      *count = depth;
   } else {
      *first_layer = sub->baseArrayLayer;
      *first_z = 0;
      *count = vk_image_subresource_layer_count(&image->vk, sub);
   }
}

/* How one aspect of a depth/stencil format travels through the
 * temporary: the raw texel format the surface is read/written as, the
 * temporary's (and buffer's) format and size, and the bits of the texel.
 */
struct ds_aspect {
   enum isl_format raw;
   VkFormat temp_format;
   uint32_t cpp;
   uint32_t mask, shift;
   float scale;          /* unorm depth: 1 / (2^bits - 1) */
   bool bitcast;         /* D32_SFLOAT: the bits are the float */
};

static bool
ds_aspect_info(VkFormat format, VkImageAspectFlags aspect,
               struct ds_aspect *a)
{
   if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
      if (format != VK_FORMAT_D24_UNORM_S8_UINT)
         return false;
      *a = (struct ds_aspect) {
         .raw = ISL_FORMAT_R32_UINT, .temp_format = VK_FORMAT_R8_UINT,
         .cpp = 1, .mask = 0xff, .shift = 24,
      };
      return true;
   }
   if (aspect != VK_IMAGE_ASPECT_DEPTH_BIT)
      return false;

   switch (format) {
   case VK_FORMAT_D16_UNORM:
      *a = (struct ds_aspect) {
         .raw = ISL_FORMAT_R16_UINT, .temp_format = VK_FORMAT_R16_UINT,
         .cpp = 2, .mask = 0xffff, .scale = 1.0f / 65535.0f,
      };
      return true;
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D24_UNORM_S8_UINT:
      /* Buffer layout of the depth aspect: X8_D24, depth in bits 0-23. */
      *a = (struct ds_aspect) {
         .raw = ISL_FORMAT_R32_UINT, .temp_format = VK_FORMAT_R32_UINT,
         .cpp = 4, .mask = 0xffffff, .scale = 1.0f / 16777215.0f,
      };
      return true;
   case VK_FORMAT_D32_SFLOAT:
      *a = (struct ds_aspect) {
         .raw = ISL_FORMAT_R32_UINT, .temp_format = VK_FORMAT_R32_UINT,
         .cpp = 4, .mask = 0xffffffff, .bitcast = true,
      };
      return true;
   default:
      return false;
   }
}

/* A linear w x h image of @format in a temporary BO (struct g4vk_image
 * with only surf/bo/offset set, enough for the copy draws and the BLT).
 */
static bool
make_temp_image(struct g4vk_cmd_buffer *cmd, VkFormat format, uint32_t w,
                uint32_t h, struct g4vk_image *temp)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   memset(temp, 0, sizeof(*temp));
   const enum isl_format isl_format = g4vk_get_surface_format(format);
   const uint32_t cpp = isl_format_get_layout(isl_format)->bpb / 8;
   const struct isl_surf_init_info info = {
      .dim = ISL_SURF_DIM_2D,
      .format = isl_format,
      /* A multiple of 4 bytes, as XY_SRC_COPY_BLT needs (blt_surf_ok). */
      .row_pitch_B = align(w * cpp, 64),
      .width = w,
      .height = h,
      .depth = 1,
      .levels = 1,
      .array_len = 1,
      .samples = 1,
      .usage = ISL_SURF_USAGE_RENDER_TARGET_BIT | ISL_SURF_USAGE_TEXTURE_BIT,
      .tiling_flags = ISL_TILING_LINEAR_BIT,
   };
   if (!isl_surf_init_s(&device->physical->isl_dev, &temp->surf, &info)) {
      refuse(cmd, "a depth/stencil copy temporary ISL cannot lay out");
      return false;
   }
   temp->bo = g4vk_cmd_buffer_temp_bo(cmd, temp->surf.size_B);
   temp->offset = 0;
   /* What the draw-based copies read of an image. */
   temp->vk.image_type = VK_IMAGE_TYPE_2D;
   temp->vk.format = format;
   temp->vk.extent = (VkExtent3D) { w, h, 1 };
   temp->vk.mip_levels = 1;
   temp->vk.array_layers = 1;
   temp->vk.samples = VK_SAMPLE_COUNT_1_BIT;
   return temp->bo != NULL;
}

static void
copy_ds_buffer_image(struct g4vk_cmd_buffer *cmd, struct g4vk_bo *buffer_bo,
                     uint64_t buffer_offset, struct g4vk_image *image,
                     const VkBufferImageCopy2 *region, bool to_image)
{
   const VkImageSubresourceLayers *sub = &region->imageSubresource;
   struct ds_aspect a;
   if (!ds_aspect_info(image->vk.format, sub->aspectMask, &a)) {
      refuse(cmd, "this depth/stencil aspect");
      return;
   }

   const VkExtent3D ext = region->imageExtent;
   const uint32_t row_length =
      region->bufferRowLength ? region->bufferRowLength : ext.width;
   const uint32_t image_height =
      region->bufferImageHeight ? region->bufferImageHeight : ext.height;
   const uint64_t slice_B = (uint64_t)row_length * image_height * a.cpp;
   const uint32_t layers = vk_image_subresource_layer_count(&image->vk, sub);

   /* Column strips of at most 16 KiB per temporary row, so that its pitch
    * stays inside the BLT's signed 16-bit limit for any image width.
    */
   const uint32_t chunk = 16384 / a.cpp;
   for (uint32_t s = 0; s < layers; s++) {
      const uint32_t layer = sub->baseArrayLayer + s;
      for (uint32_t x0 = 0; x0 < ext.width; x0 += chunk) {
         const uint32_t w = MIN2(chunk, ext.width - x0);

         struct g4vk_image temp;
         if (!make_temp_image(cmd, a.temp_format, w, ext.height, &temp))
            return;
         const struct blt_surf tmp = {
            .bo = temp.bo,
            .pitch_B = temp.surf.row_pitch_B,
         };
         const struct blt_surf buf = {
            .bo = buffer_bo,
            .offset = buffer_offset + s * slice_B + (uint64_t)x0 * a.cpp,
            .pitch_B = row_length * a.cpp,
         };
         if (!blt_surf_ok(&tmp, a.cpp)) {
            refuse(cmd, "a depth/stencil temporary outside the BLT limits");
            return;
         }

         if (to_image) {
            g4vk_emit_mi_flush(cmd, false);
            if (!copy_buffer_rect(cmd, a.cpp, &buf, &tmp, 0, 0, w,
                                  ext.height, true))
               return;
            /* The BLT result reaches memory, the texture cache forgets
             * the temporary (MI_FLUSH alone does not on the G45).
             */
            genX(cmd_buffer_emit_barrier)(cmd);
            const VkRect2D rect = {
               { region->imageOffset.x + x0, region->imageOffset.y },
               { w, ext.height },
            };
            if (sub->aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT) {
               genX(cmd_buffer_stencil_write)(cmd, image, sub->mipLevel,
                                              layer, rect, &temp);
            } else {
               genX(cmd_buffer_ds_write)(cmd, image, sub->mipLevel, layer,
                                         rect, &temp, a.raw, a.mask,
                                         a.scale, a.bitcast);
            }
         } else {
            const VkOffset2D offset = {
               region->imageOffset.x + x0, region->imageOffset.y,
            };
            genX(cmd_buffer_ds_read)(cmd, image, a.raw, sub->mipLevel, layer,
                                     offset, a.mask, a.shift, &temp,
                                     a.temp_format);
            /* Render cache to memory before the blitter reads it. */
            g4vk_emit_mi_flush(cmd, false);
            if (!copy_buffer_rect(cmd, a.cpp, &buf, &tmp, 0, 0, w,
                                  ext.height, false))
               return;
         }
      }
   }
}

void
genX(cmd_buffer_copy_buffer_image)(struct g4vk_cmd_buffer *cmd,
                                   struct g4vk_bo *buffer_bo,
                                   uint64_t buffer_offset,
                                   struct g4vk_image *image_in,
                                   const VkBufferImageCopy2 *region,
                                   bool to_image)
{
   /* A BC-emulated image: its blocks (decoded by the caller). */
   struct g4vk_image phys;
   g4vk_image_physical_alias(image_in, &phys);
   struct g4vk_image *image = &phys;

   if (image->surf.tiling == ISL_TILING_Y0) {
      copy_ds_buffer_image(cmd, buffer_bo, buffer_offset, image, region,
                           to_image);
      return;
   }

   uint32_t cpp, scale, bw, bh;
   if (!image_cpp(cmd, image, &cpp, &scale, &bw, &bh))
      return;
   if (region->imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT) {
      refuse(cmd, "a depth or stencil aspect");
      return;
   }

   /* In blocks (texels of uncompressed formats). */
   const VkExtent3D ext = region->imageExtent;
   const uint32_t row_length = DIV_ROUND_UP(
      region->bufferRowLength ? region->bufferRowLength : ext.width, bw);
   const uint32_t image_height = DIV_ROUND_UP(
      region->bufferImageHeight ? region->bufferImageHeight : ext.height, bh);
   const uint32_t w = DIV_ROUND_UP(ext.width, bw);
   const uint32_t h = DIV_ROUND_UP(ext.height, bh);
   const uint64_t slice_B =
      (uint64_t)row_length * image_height * cpp * scale;

   uint32_t first_layer, first_z, count;
   region_slices(image, &region->imageSubresource, region->imageOffset.z,
                 ext.depth, &first_layer, &first_z, &count);

   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;

   g4vk_emit_mi_flush(cmd, false);

   /* An X-tiled pitch the BLT cannot program (>= 128 KiB): through a
    * linear temporary, which copy_rect handles row by row, and a draw.
    */
   const bool too_wide = image->surf.tiling == ISL_TILING_X &&
                         image->surf.row_pitch_B / 4 >= 32768;

   for (uint32_t s = 0; s < count; s++) {
      struct blt_surf img;
      uint32_t x, y;
      struct g4vk_image temp;
      const VkImageCopy2 tcopy = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = to_image ?
            (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 } :
            (VkImageSubresourceLayers) {
               VK_IMAGE_ASPECT_COLOR_BIT, region->imageSubresource.mipLevel,
               is_3d ? 0 : first_layer + s, 1 },
         .srcOffset = to_image ? (VkOffset3D) { 0, 0, 0 } :
            (VkOffset3D) { region->imageOffset.x, region->imageOffset.y,
                           is_3d ? (int32_t)(first_z + s) : 0 },
         .dstSubresource = to_image ?
            (VkImageSubresourceLayers) {
               VK_IMAGE_ASPECT_COLOR_BIT, region->imageSubresource.mipLevel,
               is_3d ? 0 : first_layer + s, 1 } :
            (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
         .dstOffset = to_image ?
            (VkOffset3D) { region->imageOffset.x, region->imageOffset.y,
                           is_3d ? (int32_t)(first_z + s) : 0 } :
            (VkOffset3D) { 0, 0, 0 },
         .extent = { ext.width, ext.height, 1 },
      };
      if (too_wide) {
         if (bw != 1 || bh != 1 ||
             !make_temp_image(cmd, image->vk.format, ext.width, ext.height,
                              &temp)) {
            refuse(cmd, "an image pitch outside the BLT limits");
            return;
         }
         if (!to_image) {
            if (!genX(cmd_buffer_copy_image_draw)(cmd, image, &temp, &tcopy)) {
               refuse(cmd, "an image pitch outside the BLT limits");
               return;
            }
            g4vk_emit_mi_flush(cmd, false);
         }
         img = (struct blt_surf) {
            .bo = temp.bo, .pitch_B = temp.surf.row_pitch_B,
         };
         x = y = 0;
      } else if (!image_slice(cmd, image, region->imageSubresource.mipLevel,
                              is_3d ? 0 : first_layer + s,
                              is_3d ? first_z + s : 0, cpp, &img, &x, &y)) {
         return;
      }

      const struct blt_surf buf = {
         .bo = buffer_bo,
         .offset = buffer_offset + s * slice_B,
         .pitch_B = row_length * cpp * scale,
      };

      if (!too_wide) {
         x = (x + region->imageOffset.x / bw) * scale;
         y += region->imageOffset.y / bh;
      }
      if (!copy_buffer_rect(cmd, cpp, &buf, &img, x, y, w * scale, h,
                            to_image))
         return;
      if (too_wide && to_image) {
         /* BLT to the temporary, then sampled: barrier sequence. */
         genX(cmd_buffer_emit_barrier)(cmd);
         if (!genX(cmd_buffer_copy_image_draw)(cmd, &temp, image, &tcopy)) {
            refuse(cmd, "an image pitch outside the BLT limits");
            return;
         }
      }
   }
}

/* Depth/stencil image to image (same format): each aspect through an
 * uncompressed temporary, read with the copy read FS and written with the
 * depth or stencil write passes, in strips as copy_ds_buffer_image.
 */
static void
copy_ds_image(struct g4vk_cmd_buffer *cmd, struct g4vk_image *src,
              struct g4vk_image *dst, const VkImageCopy2 *region)
{
   const VkImageSubresourceLayers *ssub = &region->srcSubresource;
   const VkImageSubresourceLayers *dsub = &region->dstSubresource;
   const VkExtent3D ext = region->extent;
   const uint32_t layers = vk_image_subresource_layer_count(&src->vk, ssub);

   u_foreach_bit(bit, ssub->aspectMask) {
      const VkImageAspectFlags aspect = 1u << bit;
      struct ds_aspect a;
      if (!ds_aspect_info(src->vk.format, aspect, &a)) {
         refuse(cmd, "this depth/stencil aspect");
         return;
      }
      const uint32_t chunk = 16384 / a.cpp;
      for (uint32_t s = 0; s < layers; s++) {
         for (uint32_t x0 = 0; x0 < ext.width; x0 += chunk) {
            const uint32_t w = MIN2(chunk, ext.width - x0);
            struct g4vk_image temp;
            if (!make_temp_image(cmd, a.temp_format, w, ext.height, &temp))
               return;
            const VkOffset2D from = {
               region->srcOffset.x + x0, region->srcOffset.y,
            };
            genX(cmd_buffer_ds_read)(cmd, src, a.raw, ssub->mipLevel,
                                     ssub->baseArrayLayer + s, from, a.mask,
                                     a.shift, &temp, a.temp_format);
            /* Render cache to memory, texture cache invalidated (MI_FLUSH
             * plus PIPE_CONTROL: the barrier sequence).
             */
            genX(cmd_buffer_emit_barrier)(cmd);
            const VkRect2D rect = {
               { region->dstOffset.x + x0, region->dstOffset.y },
               { w, ext.height },
            };
            const uint32_t layer = dsub->baseArrayLayer + s;
            if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
               genX(cmd_buffer_stencil_write)(cmd, dst, dsub->mipLevel,
                                              layer, rect, &temp);
            } else {
               genX(cmd_buffer_ds_write)(cmd, dst, dsub->mipLevel, layer,
                                         rect, &temp, a.raw, a.mask,
                                         a.scale, a.bitcast);
            }
            /* The next strip's read may sample what this one wrote (a
             * copy within one image): barrier sequence.
             */
            genX(cmd_buffer_emit_barrier)(cmd);
            if (vk_command_buffer_has_error(&cmd->vk))
               return;
         }
      }
   }
}

void
genX(cmd_buffer_copy_image)(struct g4vk_cmd_buffer *cmd,
                            struct g4vk_image *src_in,
                            struct g4vk_image *dst_in,
                            const VkImageCopy2 *region_in)
{
   /* 4-sample images (both, by valid usage): every sample is copied, the
    * 2W x 2H surfaces with the region scaled.
    */
   struct g4vk_image src_phys, dst_phys;
   g4vk_image_physical_alias(src_in, &src_phys);
   g4vk_image_physical_alias(dst_in, &dst_phys);
   struct g4vk_image *src = &src_phys, *dst = &dst_phys;
   VkImageCopy2 scaled = *region_in;
   const uint32_t k = g4vk_image_ms_scale(&src_in->vk);
   if (k != g4vk_image_ms_scale(&dst_in->vk)) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   scaled.srcOffset.x *= k;
   scaled.srcOffset.y *= k;
   scaled.dstOffset.x *= k;
   scaled.dstOffset.y *= k;
   scaled.extent.width *= k;
   scaled.extent.height *= k;
   const VkImageCopy2 *region = &scaled;

   if (src->surf.tiling == ISL_TILING_Y0 &&
       (region->srcSubresource.aspectMask &
        (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
      if (dst->vk.format != src->vk.format) {
         refuse(cmd, "a depth/stencil copy between different formats");
         return;
      }
      copy_ds_image(cmd, src, dst, region);
      return;
   }

   /* X-tiled pitches the BLT cannot program (>= 128 KiB): draw instead. */
   const bool too_wide =
      (src->surf.tiling == ISL_TILING_X && src->surf.row_pitch_B / 4 >= 32768) ||
      (dst->surf.tiling == ISL_TILING_X && dst->surf.row_pitch_B / 4 >= 32768);
   if (too_wide && genX(cmd_buffer_copy_image_draw)(cmd, src, dst, region))
      return;

   uint32_t src_cpp, dst_cpp, src_scale, dst_scale, sbw, sbh, dbw, dbh;
   if (!image_cpp(cmd, src, &src_cpp, &src_scale, &sbw, &sbh) ||
       !image_cpp(cmd, dst, &dst_cpp, &dst_scale, &dbw, &dbh))
      return;
   if (src_cpp != dst_cpp || src_scale != dst_scale) {
      refuse(cmd, "a copy between formats of different sizes");
      return;
   }
   if (region->srcSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       region->dstSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT) {
      refuse(cmd, "a depth or stencil aspect");
      return;
   }

   uint32_t src_layer, src_z, src_count;
   uint32_t dst_layer, dst_z, dst_count;
   region_slices(src, &region->srcSubresource, region->srcOffset.z,
                 region->extent.depth, &src_layer, &src_z, &src_count);
   region_slices(dst, &region->dstSubresource, region->dstOffset.z,
                 region->extent.depth, &dst_layer, &dst_z, &dst_count);
   const uint32_t count = MIN2(src_count, dst_count);
   const bool src_3d = src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_3d = dst->vk.image_type == VK_IMAGE_TYPE_3D;

   g4vk_emit_mi_flush(cmd, false);

   for (uint32_t s = 0; s < count; s++) {
      struct blt_surf ss, ds;
      uint32_t sx, sy, dx, dy;
      if (!image_slice(cmd, src, region->srcSubresource.mipLevel,
                       src_3d ? 0 : src_layer + s, src_3d ? src_z + s : 0,
                       src_cpp, &ss, &sx, &sy) ||
          !image_slice(cmd, dst, region->dstSubresource.mipLevel,
                       dst_3d ? 0 : dst_layer + s, dst_3d ? dst_z + s : 0,
                       dst_cpp, &ds, &dx, &dy))
         return;

      /* In blocks: the extent is in source texels, and a compressed /
       * uncompressed pair maps one block to one texel.
       */
      const uint32_t k = src_scale;
      if (!copy_rect(cmd, src_cpp,
                     &ss, (sx + region->srcOffset.x / sbw) * k,
                     sy + region->srcOffset.y / sbh,
                     &ds, (dx + region->dstOffset.x / dbw) * k,
                     dy + region->dstOffset.y / dbh,
                     DIV_ROUND_UP(region->extent.width, sbw) * k,
                     DIV_ROUND_UP(region->extent.height, sbh)))
         return;
   }
}
