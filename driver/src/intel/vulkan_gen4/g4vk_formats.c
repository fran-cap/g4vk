/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_formats.c.
 *
 * Format capability queries for Gen4.5, derived from ISL's per-generation
 * format table (src/intel/isl/isl_format.c) for this devinfo.
 *
 * The VkFormat -> isl_format mapping follows the idea of hasvk's
 * anv_formats.c, with two Gen4-specific rules:
 *
 *  - Only identity mappings, plus the format swizzles of
 *    g4vk_format_swizzle(), applied in the shader key (Gen4 has no shader
 *    channel select in SURFACE_STATE).
 *  - No non-power-of-two (24/48/96 bpp) image formats: hasvk turns those into
 *    RGBX/RGBA behind the application's back with blorp uploads, which this
 *    driver does not have.  They are still reported for vertex fetch.
 *
 * Nothing here over-claims beyond ISL: in particular 32-bit float and
 * 24/32-bit depth formats get no linear filtering because ISL says that
 * needs verx10 >= 50 (crocus deliberately lies about this for GL, see
 * docs/research/07-gen4-workarounds-catalogue.md).
 */

#include "g4vk_private.h"

#include "util/macros.h"
#include "vk_enum_defines.h"
#include "vk_format.h"
#include "vk_util.h"

struct g4vk_format {
   enum isl_format color;   /* colour formats */
   enum isl_format depth;   /* sampled view of the depth aspect */
   bool has_stencil;
   /* Sampled through a swizzle of @color: Vulkan channel c is ISL channel
    * swz[c] (0-3) or zero/one (4/5).  Not renderable, no texel buffers.
    */
   bool has_swizzle;
   uint8_t swz[4];
   /* BC6H/BC7: @color is the decoded format the sampler reads; the blocks
    * are kept in @block (see struct g4vk_image).
    */
   bool emulated;
   enum isl_format block;
};

#define fmt(vk, isl) [vk] = { .color = ISL_FORMAT_##isl }
#define sfmt(vk, isl, r, g, b, a) \
   [vk] = { .color = ISL_FORMAT_##isl, .has_swizzle = true, \
            .swz = { r, g, b, a } }
#define efmt(vk, isl, blk)    [vk] = { .color = ISL_FORMAT_##isl, .emulated = true,             .block = ISL_FORMAT_##blk }
#define dfmt(vk, isl) [vk] = { .depth = ISL_FORMAT_##isl }
#define dsfmt(vk, isl) [vk] = { .depth = ISL_FORMAT_##isl, .has_stencil = true }

/* Core (non-extension) VkFormats only.  Zero-initialised entries mean "not
 * claimed" (ISL_FORMAT_R32G32B32A32_FLOAT is 0, so .color is only trusted
 * when the entry was written; see g4vk_get_format()).
 */
static const struct g4vk_format g4vk_formats[] = {
   fmt(VK_FORMAT_R5G6B5_UNORM_PACK16,         B5G6R5_UNORM),
   /* VK B4G4R4A4: A in bits 0-3, R 4-7, G 8-11, B 12-15; ISL B4G4R4A4
    * has B, G, R, A from bit 0 up.
    */
   sfmt(VK_FORMAT_B4G4R4A4_UNORM_PACK16,      B4G4R4A4_UNORM, 1, 0, 3, 2),
   fmt(VK_FORMAT_A1R5G5B5_UNORM_PACK16,       B5G5R5A1_UNORM),

   fmt(VK_FORMAT_R8_UNORM,                    R8_UNORM),
   fmt(VK_FORMAT_R8_SNORM,                    R8_SNORM),
   fmt(VK_FORMAT_R8_USCALED,                  R8_USCALED),
   fmt(VK_FORMAT_R8_SSCALED,                  R8_SSCALED),
   fmt(VK_FORMAT_R8_UINT,                     R8_UINT),
   fmt(VK_FORMAT_R8_SINT,                     R8_SINT),

   fmt(VK_FORMAT_R8G8_UNORM,                  R8G8_UNORM),
   fmt(VK_FORMAT_R8G8_SNORM,                  R8G8_SNORM),
   fmt(VK_FORMAT_R8G8_USCALED,                R8G8_USCALED),
   fmt(VK_FORMAT_R8G8_SSCALED,                R8G8_SSCALED),
   fmt(VK_FORMAT_R8G8_UINT,                   R8G8_UINT),
   fmt(VK_FORMAT_R8G8_SINT,                   R8G8_SINT),

   fmt(VK_FORMAT_R8G8B8_UNORM,                R8G8B8_UNORM),
   fmt(VK_FORMAT_R8G8B8_SNORM,                R8G8B8_SNORM),
   fmt(VK_FORMAT_R8G8B8_USCALED,              R8G8B8_USCALED),
   fmt(VK_FORMAT_R8G8B8_SSCALED,              R8G8B8_SSCALED),
   fmt(VK_FORMAT_R8G8B8_UINT,                 R8G8B8_UINT),
   fmt(VK_FORMAT_R8G8B8_SINT,                 R8G8B8_SINT),
   fmt(VK_FORMAT_R8G8B8_SRGB,                 R8G8B8_UNORM_SRGB),

   fmt(VK_FORMAT_R8G8B8A8_UNORM,              R8G8B8A8_UNORM),
   fmt(VK_FORMAT_R8G8B8A8_SNORM,              R8G8B8A8_SNORM),
   fmt(VK_FORMAT_R8G8B8A8_USCALED,            R8G8B8A8_USCALED),
   fmt(VK_FORMAT_R8G8B8A8_SSCALED,            R8G8B8A8_SSCALED),
   fmt(VK_FORMAT_R8G8B8A8_UINT,               R8G8B8A8_UINT),
   fmt(VK_FORMAT_R8G8B8A8_SINT,               R8G8B8A8_SINT),
   fmt(VK_FORMAT_R8G8B8A8_SRGB,               R8G8B8A8_UNORM_SRGB),
   fmt(VK_FORMAT_A8B8G8R8_UNORM_PACK32,       R8G8B8A8_UNORM),
   fmt(VK_FORMAT_A8B8G8R8_SNORM_PACK32,       R8G8B8A8_SNORM),
   fmt(VK_FORMAT_A8B8G8R8_USCALED_PACK32,     R8G8B8A8_USCALED),
   fmt(VK_FORMAT_A8B8G8R8_SSCALED_PACK32,     R8G8B8A8_SSCALED),
   fmt(VK_FORMAT_A8B8G8R8_UINT_PACK32,        R8G8B8A8_UINT),
   fmt(VK_FORMAT_A8B8G8R8_SINT_PACK32,        R8G8B8A8_SINT),
   fmt(VK_FORMAT_A8B8G8R8_SRGB_PACK32,        R8G8B8A8_UNORM_SRGB),

   fmt(VK_FORMAT_A2R10G10B10_UNORM_PACK32,    B10G10R10A2_UNORM),
   fmt(VK_FORMAT_A2R10G10B10_SNORM_PACK32,    B10G10R10A2_SNORM),
   fmt(VK_FORMAT_A2R10G10B10_USCALED_PACK32,  B10G10R10A2_USCALED),
   fmt(VK_FORMAT_A2R10G10B10_SSCALED_PACK32,  B10G10R10A2_SSCALED),
   fmt(VK_FORMAT_A2R10G10B10_UINT_PACK32,     B10G10R10A2_UINT),
   fmt(VK_FORMAT_A2R10G10B10_SINT_PACK32,     B10G10R10A2_SINT),
   fmt(VK_FORMAT_A2B10G10R10_UNORM_PACK32,    R10G10B10A2_UNORM),
   fmt(VK_FORMAT_A2B10G10R10_SNORM_PACK32,    R10G10B10A2_SNORM),
   fmt(VK_FORMAT_A2B10G10R10_USCALED_PACK32,  R10G10B10A2_USCALED),
   fmt(VK_FORMAT_A2B10G10R10_SSCALED_PACK32,  R10G10B10A2_SSCALED),
   fmt(VK_FORMAT_A2B10G10R10_UINT_PACK32,     R10G10B10A2_UINT),
   fmt(VK_FORMAT_A2B10G10R10_SINT_PACK32,     R10G10B10A2_SINT),

   fmt(VK_FORMAT_R16_UNORM,                   R16_UNORM),
   fmt(VK_FORMAT_R16_SNORM,                   R16_SNORM),
   fmt(VK_FORMAT_R16_USCALED,                 R16_USCALED),
   fmt(VK_FORMAT_R16_SSCALED,                 R16_SSCALED),
   fmt(VK_FORMAT_R16_UINT,                    R16_UINT),
   fmt(VK_FORMAT_R16_SINT,                    R16_SINT),
   fmt(VK_FORMAT_R16_SFLOAT,                  R16_FLOAT),
   fmt(VK_FORMAT_R16G16_UNORM,                R16G16_UNORM),
   fmt(VK_FORMAT_R16G16_SNORM,                R16G16_SNORM),
   fmt(VK_FORMAT_R16G16_USCALED,              R16G16_USCALED),
   fmt(VK_FORMAT_R16G16_SSCALED,              R16G16_SSCALED),
   fmt(VK_FORMAT_R16G16_UINT,                 R16G16_UINT),
   fmt(VK_FORMAT_R16G16_SINT,                 R16G16_SINT),
   fmt(VK_FORMAT_R16G16_SFLOAT,               R16G16_FLOAT),
   fmt(VK_FORMAT_R16G16B16_UNORM,             R16G16B16_UNORM),
   fmt(VK_FORMAT_R16G16B16_SNORM,             R16G16B16_SNORM),
   fmt(VK_FORMAT_R16G16B16_USCALED,           R16G16B16_USCALED),
   fmt(VK_FORMAT_R16G16B16_SSCALED,           R16G16B16_SSCALED),
   fmt(VK_FORMAT_R16G16B16_UINT,              R16G16B16_UINT),
   fmt(VK_FORMAT_R16G16B16_SINT,              R16G16B16_SINT),
   fmt(VK_FORMAT_R16G16B16_SFLOAT,            R16G16B16_FLOAT),
   fmt(VK_FORMAT_R16G16B16A16_UNORM,          R16G16B16A16_UNORM),
   fmt(VK_FORMAT_R16G16B16A16_SNORM,          R16G16B16A16_SNORM),
   fmt(VK_FORMAT_R16G16B16A16_USCALED,        R16G16B16A16_USCALED),
   fmt(VK_FORMAT_R16G16B16A16_SSCALED,        R16G16B16A16_SSCALED),
   fmt(VK_FORMAT_R16G16B16A16_UINT,           R16G16B16A16_UINT),
   fmt(VK_FORMAT_R16G16B16A16_SINT,           R16G16B16A16_SINT),
   fmt(VK_FORMAT_R16G16B16A16_SFLOAT,         R16G16B16A16_FLOAT),

   fmt(VK_FORMAT_R32_UINT,                    R32_UINT),
   fmt(VK_FORMAT_R32_SINT,                    R32_SINT),
   fmt(VK_FORMAT_R32_SFLOAT,                  R32_FLOAT),
   fmt(VK_FORMAT_R32G32_UINT,                 R32G32_UINT),
   fmt(VK_FORMAT_R32G32_SINT,                 R32G32_SINT),
   fmt(VK_FORMAT_R32G32_SFLOAT,               R32G32_FLOAT),
   fmt(VK_FORMAT_R32G32B32_UINT,              R32G32B32_UINT),
   fmt(VK_FORMAT_R32G32B32_SINT,              R32G32B32_SINT),
   fmt(VK_FORMAT_R32G32B32_SFLOAT,            R32G32B32_FLOAT),
   fmt(VK_FORMAT_R32G32B32A32_UINT,           R32G32B32A32_UINT),
   fmt(VK_FORMAT_R32G32B32A32_SINT,           R32G32B32A32_SINT),
   fmt(VK_FORMAT_R32G32B32A32_SFLOAT,         R32G32B32A32_FLOAT),

   fmt(VK_FORMAT_B10G11R11_UFLOAT_PACK32,     R11G11B10_FLOAT),
   fmt(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,      R9G9B9E5_SHAREDEXP),

   /* Depth: 3DSTATE_DEPTH_BUFFER on gen45 has D16, D24X8, D24S8, D32F and
    * D32F_S8X24.  Stencil is always packed with depth (no separate
    * stencil, isl_gfx4.c), so S8_UINT is not claimed; of the two packed
    * depth/stencil formats only D24S8 is claimed (Vulkan needs one).
    */
   dfmt(VK_FORMAT_D16_UNORM,                  R16_UNORM),
   dfmt(VK_FORMAT_X8_D24_UNORM_PACK32,        R24_UNORM_X8_TYPELESS),
   dfmt(VK_FORMAT_D32_SFLOAT,                 R32_FLOAT),
   dsfmt(VK_FORMAT_D24_UNORM_S8_UINT,         R24_UNORM_X8_TYPELESS),

   /* BC1-BC5 sample natively, BC1_RGB with alpha forced to one (a
    * swizzle); BC6H/BC7 are Gen7+.
    */
   fmt(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,        BC1_UNORM),
   fmt(VK_FORMAT_BC1_RGBA_SRGB_BLOCK,         BC1_UNORM_SRGB),
   sfmt(VK_FORMAT_BC1_RGB_UNORM_BLOCK,        BC1_UNORM, 0, 1, 2, 5),
   sfmt(VK_FORMAT_BC1_RGB_SRGB_BLOCK,         BC1_UNORM_SRGB, 0, 1, 2, 5),
   fmt(VK_FORMAT_BC2_UNORM_BLOCK,             BC2_UNORM),
   fmt(VK_FORMAT_BC2_SRGB_BLOCK,              BC2_UNORM_SRGB),
   fmt(VK_FORMAT_BC3_UNORM_BLOCK,             BC3_UNORM),
   fmt(VK_FORMAT_BC3_SRGB_BLOCK,              BC3_UNORM_SRGB),
   fmt(VK_FORMAT_BC4_UNORM_BLOCK,             BC4_UNORM),
   fmt(VK_FORMAT_BC4_SNORM_BLOCK,             BC4_SNORM),
   fmt(VK_FORMAT_BC5_UNORM_BLOCK,             BC5_UNORM),
   fmt(VK_FORMAT_BC5_SNORM_BLOCK,             BC5_SNORM),
   /* BC6H/BC7: decoded on the CPU after every write of the blocks
    * (g4vk_cmd_buffer_decode_bc), sampled as RGBA16F / RGBA8.
    */
   efmt(VK_FORMAT_BC6H_UFLOAT_BLOCK,          R16G16B16A16_FLOAT, BC6H_UF16),
   efmt(VK_FORMAT_BC6H_SFLOAT_BLOCK,          R16G16B16A16_FLOAT, BC6H_SF16),
   efmt(VK_FORMAT_BC7_UNORM_BLOCK,            R8G8B8A8_UNORM, BC7_UNORM),
   efmt(VK_FORMAT_BC7_SRGB_BLOCK,             R8G8B8A8_UNORM_SRGB, BC7_UNORM_SRGB),

   fmt(VK_FORMAT_B8G8R8A8_UNORM,              B8G8R8A8_UNORM),
   fmt(VK_FORMAT_B8G8R8A8_SRGB,               B8G8R8A8_UNORM_SRGB),
};

#undef fmt
#undef sfmt
#undef efmt
#undef dfmt
#undef dsfmt

/* Returns NULL for formats the driver does not know about. */
static const struct g4vk_format *
g4vk_get_format(VkFormat vk_format)
{
   if ((uint32_t)vk_format >= ARRAY_SIZE(g4vk_formats) ||
       vk_format == VK_FORMAT_UNDEFINED)
      return NULL;

   const struct g4vk_format *f = &g4vk_formats[vk_format];
   /* An all-zero entry was never written (designated initialisers). */
   if (f->color == 0 && f->depth == 0 && !f->has_stencil &&
       vk_format != VK_FORMAT_R32G32B32A32_SFLOAT)
      return NULL;

   return f;
}

const uint8_t *
g4vk_format_swizzle(VkFormat vk_format)
{
   const struct g4vk_format *f = g4vk_get_format(vk_format);
   return f != NULL && f->has_swizzle ? f->swz : NULL;
}

enum isl_format
g4vk_get_surface_format(VkFormat vk_format)
{
   const struct g4vk_format *f = g4vk_get_format(vk_format);
   if (f == NULL)
      return ISL_FORMAT_UNSUPPORTED;

   return vk_format_is_depth_or_stencil(vk_format) ? f->depth : f->color;
}

enum isl_format
g4vk_get_bc_emulated_format(VkFormat vk_format)
{
   const struct g4vk_format *f = g4vk_get_format(vk_format);
   return f != NULL && f->emulated ? f->block : ISL_FORMAT_UNSUPPORTED;
}

enum isl_format
g4vk_get_aspect_format(VkFormat vk_format, VkImageAspectFlags aspect)
{
   /* A stencil-only view of a D24S8 image has view format S8_UINT
    * (vk_image_view_init): the stencil byte of the packed surface.
    */
   if (vk_format == VK_FORMAT_S8_UINT && (aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
      return ISL_FORMAT_X24_TYPELESS_G8_UINT;

   const struct g4vk_format *f = g4vk_get_format(vk_format);
   if (f == NULL)
      return ISL_FORMAT_UNSUPPORTED;

   if (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
      /* Stencil of the packed D24S8 surface, as the sampler sees it. */
      return f->has_stencil ? ISL_FORMAT_X24_TYPELESS_G8_UINT
                            : ISL_FORMAT_UNSUPPORTED;
   }
   return vk_format_is_depth_or_stencil(vk_format) ? f->depth : f->color;
}

/* Storage images and storage texel buffers: compute only (llvmpipe, through
 * GPU-made linear copies, g4vk_compute.c); VS/FS have no storage access.
 * Exactly the Vulkan 1.1 mandatory set (shaderStorageImageExtendedFormats
 * is off), R32 integer atomics included.
 */
static VkFormatFeatureFlags2
storage_features(VkFormat vk_format)
{
   switch (vk_format) {
   case VK_FORMAT_R32_UINT:
   case VK_FORMAT_R32_SINT:
      return VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
             VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT;
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SNORM:
   case VK_FORMAT_R8G8B8A8_UINT:
   case VK_FORMAT_R8G8B8A8_SINT:
   case VK_FORMAT_R16G16B16A16_UINT:
   case VK_FORMAT_R16G16B16A16_SINT:
   case VK_FORMAT_R16G16B16A16_SFLOAT:
   case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R32G32_UINT:
   case VK_FORMAT_R32G32_SINT:
   case VK_FORMAT_R32G32_SFLOAT:
   case VK_FORMAT_R32G32B32A32_UINT:
   case VK_FORMAT_R32G32B32A32_SINT:
   case VK_FORMAT_R32G32B32A32_SFLOAT:
      return VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT;
   default:
      return 0;
   }
}

static bool
is_power_of_two_format(enum isl_format format)
{
   return util_is_power_of_two_nonzero(isl_format_get_layout(format)->bpb);
}

static VkFormatFeatureFlags2
get_image_format_features2(const struct intel_device_info *devinfo,
                           VkFormat vk_format, VkImageTiling tiling)
{
   const struct g4vk_format *f = g4vk_get_format(vk_format);
   if (f == NULL)
      return 0;

   const VkImageAspectFlags aspects = vk_format_aspects(vk_format);
   VkFormatFeatureFlags2 flags = 0;

   if (f->emulated) {
      /* BC6H/BC7: what a compressed format offers, through the decoded
       * surface; optimal tiling only, like the native BC formats.
       */
      if (tiling != VK_IMAGE_TILING_OPTIMAL ||
          !isl_format_supports_sampling(devinfo, f->color))
         return 0;
      flags = VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
              VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
              VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
              VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
      if (isl_format_supports_filtering(devinfo, f->color))
         flags |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      return flags;
   }

   if (aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
      /* Depth buffers must be Y-tiled on Gen4 (isl_gfx4.c). */
      if (tiling != VK_IMAGE_TILING_OPTIMAL)
         return 0;

      flags |= VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
               VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
               VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;

      if (isl_format_supports_sampling(devinfo, f->depth)) {
         flags |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                  VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                  VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT;
         if (isl_format_supports_filtering(devinfo, f->depth))
            flags |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      }
      return flags;
   }

   const enum isl_format isl = f->color;

   /* No RGB -> RGBX substitution (see the header comment). */
   if (!is_power_of_two_format(isl))
      return 0;

   if (isl_format_supports_sampling(devinfo, isl)) {
      /* No 1D/linear compressed surfaces; reported per image type in
       * get_image_format_properties().
       */
      flags |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT;
      if (isl_format_supports_filtering(devinfo, isl))
         flags |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   }

   /* A swizzled format would be written with the ISL channel order. */
   if (isl_format_supports_rendering(devinfo, isl) && !f->has_swizzle) {
      flags |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT;
      if (isl_format_supports_alpha_blending(devinfo, isl))
         flags |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT;
   }

   /* No typed surface reads/writes before Gen7: storage is on the CPU. */
   flags |= storage_features(vk_format);

   if (isl_format_is_compressed(isl)) {
      /* Compressed formats: optimal tiling only, no rendering. */
      if (tiling != VK_IMAGE_TILING_OPTIMAL)
         return 0;
   }

   if (flags) {
      flags |= VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
               VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
      if (flags & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT)
         flags |= VK_FORMAT_FEATURE_2_BLIT_SRC_BIT;
      if (flags & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT)
         flags |= VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
   }

   return flags;
}

static VkFormatFeatureFlags2
get_buffer_format_features2(const struct intel_device_info *devinfo,
                            VkFormat vk_format)
{
   const struct g4vk_format *f = g4vk_get_format(vk_format);
   if (f == NULL || vk_format_is_depth_or_stencil(vk_format) || f->emulated)
      return 0;

   const enum isl_format isl = f->color;
   VkFormatFeatureFlags2 flags = 0;

   if (f->has_swizzle)
      return 0;

   if (isl_format_supports_vertex_fetch(devinfo, isl))
      flags |= VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;

   /* Uniform texel buffers: `ld` on SURFTYPE_BUFFER (PRM V4 s.4.8.1.4,
    * genX_draw_bindings.c fill_texel_buffer_surface), for the power-of-two
    * sampleable formats.  Not sRGB: those views fail
    * dEQP-VK.texture.texel_buffer.uniform.srgb.* on G45 (measured; sRGB is
    * not mandatory for texel buffers).
    */
   if (isl_format_supports_sampling(devinfo, isl) &&
       !isl_format_is_compressed(isl) && is_power_of_two_format(isl) &&
       !isl_format_is_srgb(isl))
      flags |= VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT;

   /* The A8B8G8R8 *_PACK32 formats are the R8G8B8A8 bytes on a
    * little-endian CPU (the same pipe format); storage texel buffers of
    * them are mandatory, storage images are not.
    */
   VkFormat storage_format = vk_format;
   switch (vk_format) {
   case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
      storage_format = VK_FORMAT_R8G8B8A8_UNORM;
      break;
   case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
      storage_format = VK_FORMAT_R8G8B8A8_SNORM;
      break;
   case VK_FORMAT_A8B8G8R8_UINT_PACK32:
      storage_format = VK_FORMAT_R8G8B8A8_UINT;
      break;
   case VK_FORMAT_A8B8G8R8_SINT_PACK32:
      storage_format = VK_FORMAT_R8G8B8A8_SINT;
      break;
   default:
      break;
   }
   if (storage_features(storage_format) & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT)
      flags |= VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT;
   if (storage_features(storage_format) &
       VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT)
      flags |= VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_ATOMIC_BIT;

   return flags;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice,
                                        VkFormat format,
                                        VkFormatProperties2 *pFormatProperties)
{
   VK_FROM_HANDLE(g4vk_physical_device, pdevice, physicalDevice);
   const struct intel_device_info *devinfo = &pdevice->info;

   VkFormatFeatureFlags2 linear =
      get_image_format_features2(devinfo, format, VK_IMAGE_TILING_LINEAR);
   VkFormatFeatureFlags2 optimal =
      get_image_format_features2(devinfo, format, VK_IMAGE_TILING_OPTIMAL);
   VkFormatFeatureFlags2 buffer =
      get_buffer_format_features2(devinfo, format);

   pFormatProperties->formatProperties = (VkFormatProperties) {
      .linearTilingFeatures = vk_format_features2_to_features(linear),
      .optimalTilingFeatures = vk_format_features2_to_features(optimal),
      .bufferFeatures = vk_format_features2_to_features(buffer),
   };

   vk_foreach_struct(sType, ext, pFormatProperties->pNext) {
      switch ((unsigned)sType) {
      case VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3: {
         VkFormatProperties3 *props = (VkFormatProperties3 *)ext;
         props->linearTilingFeatures = linear;
         props->optimalTilingFeatures = optimal;
         props->bufferFeatures = buffer;
         break;
      }
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }
}

static VkResult
get_image_format_properties(struct g4vk_physical_device *pdevice,
                            const VkPhysicalDeviceImageFormatInfo2 *info,
                            VkImageFormatProperties *props)
{
   const struct intel_device_info *devinfo = &pdevice->info;
   const struct g4vk_format *f = g4vk_get_format(info->format);

   if (f == NULL)
      goto unsupported;

   VkFormatFeatureFlags2 features =
      get_image_format_features2(devinfo, info->format, info->tiling);
   if (features == 0)
      goto unsupported;

   /* No sparse, no protected memory, no multi-planar formats. */
   if (info->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
                      VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                      VK_IMAGE_CREATE_SPARSE_ALIASED_BIT |
                      VK_IMAGE_CREATE_PROTECTED_BIT |
                      VK_IMAGE_CREATE_DISJOINT_BIT))
      goto unsupported;

   const bool compressed = f->emulated ||
                           (f->color != 0 && isl_format_is_compressed(f->color));
   VkExtent3D max_extent;
   uint32_t max_mips, max_layers;

   switch (info->type) {
   case VK_IMAGE_TYPE_1D:
      /* SURFTYPE_1D cannot be compressed. */
      if (compressed || vk_format_is_depth_or_stencil(info->format))
         goto unsupported;
      max_extent = (VkExtent3D) { 8192, 1, 1 };
      max_mips = 14;
      max_layers = 512;
      break;
   case VK_IMAGE_TYPE_2D:
      max_extent = (VkExtent3D) { 8192, 8192, 1 };
      max_mips = 14;   /* "up to 14 mipmap levels ... 8192 x 8192" */
      max_layers = 512;
      break;
   case VK_IMAGE_TYPE_3D:
      if (vk_format_is_depth_or_stencil(info->format))
         goto unsupported;
      /* Uncompressed (block-texel) views of a 3D compressed image: not
       * supported.  The view of one level would be a 3D surface of that
       * level's blocks, but the Gen4 3D layout places the slices of a
       * level after level 0 side by side (ISL_DIM_LAYOUT_GFX4_3D), which
       * no single-level SURFACE_STATE describes, so the VS and FS could
       * not sample it.  Vulkan 1.1 makes the combination of format, type,
       * tiling, usage and flags the query's to support or not (33.1
       * "Image Format Properties"; the mandatory BC support for 3D images
       * is a format-feature requirement, met without this flag), and a
       * superset of flags may be more restricted.
       */
      if (compressed &&
          (info->flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT))
         goto unsupported;
      max_extent = (VkExtent3D) { 2048, 2048, 2048 };
      max_mips = 12;
      max_layers = 1;
      break;
   default:
      goto unsupported;
   }

   /* Linear images: one 2D level, one layer.  Enough for staging and WSI;
    * the Gen4 linear miptree layout is not something VkSubresourceLayout can
    * describe for every case.
    */
   if (info->tiling == VK_IMAGE_TILING_LINEAR) {
      if (info->type != VK_IMAGE_TYPE_2D)
         goto unsupported;
      max_mips = 1;
      max_layers = 1;
   } else if (info->tiling != VK_IMAGE_TILING_OPTIMAL) {
      /* VK_EXT_image_drm_format_modifier is not exposed. */
      goto unsupported;
   }

   VkImageUsageFlags usage = info->usage;
   if (info->flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)
      usage = 0;

   if ((usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
       !(features & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT))
      goto unsupported;
   if ((usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) &&
       !(features & (VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                     VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT)))
      goto unsupported;

   /* Attachment images are not limited to maxFramebufferWidth/Height or
    * maxFramebufferLayers: a framebuffer covers part of them (the render
    * target's Minimum Array Element and the drawing rectangle select it),
    * and the CTS requires maxExtent >= maxImageDimension1D/2D and
    * maxArrayLayers >= maxImageArrayLayers for attachment usages
    * (api.info.image_format_properties).
    */
   /* 4x (a 2W x 2H single-sample surface, g4vk_image.c) for what valid
    * usage allows to be multisampled: optimal 2D, not cube, an attachment
    * format.  Storage images are single-sample (storageImageSampleCounts).
    * Such images are limited to 4096 so that the surface fits in 8192.
    */
   VkSampleCountFlags sample_counts = VK_SAMPLE_COUNT_1_BIT;
   if (info->tiling == VK_IMAGE_TILING_OPTIMAL &&
       info->type == VK_IMAGE_TYPE_2D &&
       !(info->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) &&
       !(usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
       (features & (VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT))) {
      sample_counts |= VK_SAMPLE_COUNT_4_BIT;
      max_extent.width = MIN2(max_extent.width, 4096);
      max_extent.height = MIN2(max_extent.height, 4096);
      max_mips = MIN2(max_mips, 13);
   }

   *props = (VkImageFormatProperties) {
      .maxExtent = max_extent,
      .maxMipLevels = max_mips,
      .maxArrayLayers = max_layers,
      .sampleCounts = sample_counts,
      /* Pre-Gen9 surfaces are limited to 2 GiB; the 2 GiB GTT is the
       * practical limit anyway.  2^31 is also the minimum the spec
       * allows, so the tighter real bound (one allocation, 1 GiB) is
       * enforced by vkCreateImage failing with OUT_OF_DEVICE_MEMORY
       * instead (g4vk_CreateImage).
       */
      .maxResourceSize = 1ull << 31,
   };
   return VK_SUCCESS;

unsupported:
   *props = (VkImageFormatProperties) { 0 };
   return VK_ERROR_FORMAT_NOT_SUPPORTED;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_GetPhysicalDeviceImageFormatProperties2(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo,
   VkImageFormatProperties2 *pImageFormatProperties)
{
   VK_FROM_HANDLE(g4vk_physical_device, pdevice, physicalDevice);
   const VkPhysicalDeviceExternalImageFormatInfo *external_info = NULL;
   VkExternalImageFormatProperties *external_props = NULL;
   VkSamplerYcbcrConversionImageFormatProperties *ycbcr_props = NULL;

   vk_foreach_struct_const(sType, s, pImageFormatInfo->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO:
         external_info = (const void *)s;
         break;
      case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
      case VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO:
         /* Nothing narrows further: every view format must be in the same
          * table anyway.
          */
         break;
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }

   vk_foreach_struct(sType, s, pImageFormatProperties->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES:
         external_props = (void *)s;
         break;
      case VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES:
         ycbcr_props = (void *)s;
         break;
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }

   VkResult result =
      get_image_format_properties(pdevice, pImageFormatInfo,
                                  &pImageFormatProperties->imageFormatProperties);
   if (result != VK_SUCCESS)
      return result;

   /* No external memory handle types are supported yet.  handleType == 0
    * means "no external memory" and is allowed.
    */
   if (external_info && external_info->handleType != 0) {
      pImageFormatProperties->imageFormatProperties =
         (VkImageFormatProperties) { 0 };
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   if (external_props) {
      external_props->externalMemoryProperties =
         (VkExternalMemoryProperties) { 0 };
   }

   if (ycbcr_props)
      ycbcr_props->combinedImageSamplerDescriptorCount = 1;

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetPhysicalDeviceSparseImageFormatProperties2(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceSparseImageFormatInfo2 *pFormatInfo,
   uint32_t *pPropertyCount,
   VkSparseImageFormatProperties2 *pProperties)
{
   /* Sparse resources are not supported. */
   *pPropertyCount = 0;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetPhysicalDeviceExternalBufferProperties(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceExternalBufferInfo *pExternalBufferInfo,
   VkExternalBufferProperties *pExternalBufferProperties)
{
   /* No external memory handle types yet.  "compatibleHandleTypes must
    * include at least handleType" (Vulkan 1.1).
    */
   pExternalBufferProperties->externalMemoryProperties =
      (VkExternalMemoryProperties) {
         .compatibleHandleTypes = pExternalBufferInfo->handleType,
      };
}
