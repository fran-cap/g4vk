/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * Copyright © 2017 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_image.c; crocus crocus_resource.c.
 *
 * VkImage and VkImageView objects, laid out by ISL for Gen4.5: creation,
 * memory requirements, binding and the linear subresource layout.
 * Swapchain images come from the common WSI code: created here with
 * wsi_image_create_info::scanout and exported as dma-bufs, or for
 * vkCreateImage with VkImageSwapchainCreateInfoKHR, through
 * wsi_common_create_swapchain_image() with the same create info.  Without
 * modifiers the X server learns the tiling of such an image from the
 * kernel only, so they are X-tiled with I915_GEM_SET_TILING on their
 * dedicated BO (g4vk_AllocateMemory) when the kernel honours it
 * (g4vk_probe_set_tiling), and linear otherwise or with
 * G4VK_DEBUG=linearscanout.
 *
 * Tiling follows crocus on Gen4/5 (crocus_resource.c): colour surfaces are
 * linear or X-tiled, depth/stencil is Y-tiled (isl_gfx4.c enforces it),
 * stencil is packed with depth. */

#include "g4vk_private.h"

#include <inttypes.h>

#include "drm-uapi/i915_drm.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "util/streaming-load-memcpy.h"
#include "vk_enum_to_str.h"
#include "vk_format.h"
#include "vk_util.h"

static enum isl_surf_dim
vk_to_isl_surf_dim(VkImageType type)
{
   switch (type) {
   case VK_IMAGE_TYPE_1D: return ISL_SURF_DIM_1D;
   case VK_IMAGE_TYPE_2D: return ISL_SURF_DIM_2D;
   case VK_IMAGE_TYPE_3D: return ISL_SURF_DIM_3D;
   default: UNREACHABLE("invalid VkImageType");
   }
}

/* Whether @image (laid out from @info) is a block-compressed image that can
 * have block-texel views, and a level or layer of it starts at an X/Y
 * offset inside its tile that SURFACE_STATE cannot express (X Offset in
 * units of 4 texels, Y Offset in units of 2 rows). */
static bool
block_texel_needs_linear(const struct g4vk_image *image,
                         const struct isl_surf_init_info *info)
{
   const struct isl_surf *surf = &image->surf;
   if (!(image->vk.create_flags &
         VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) ||
       !isl_format_is_compressed(surf->format) ||
       surf->tiling == ISL_TILING_LINEAR ||
       g4vk_get_bc_emulated_format(image->vk.format) != ISL_FORMAT_UNSUPPORTED ||
       image->vk.image_type == VK_IMAGE_TYPE_3D ||
       !(info->tiling_flags & ISL_TILING_LINEAR_BIT))
      return false;
   for (uint32_t l = 0; l < image->vk.mip_levels; l++) {
      for (uint32_t a = 0; a < image->vk.array_layers; a++) {
         uint64_t offset_B;
         uint32_t x, y, z;
         isl_surf_get_image_offset_B_tile_el(surf, l, a, 0, &offset_B,
                                             &x, &y, &z);
         if (x % 4 != 0 || y % 2 != 0)
            return true;
      }
   }
   return false;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateImage(VkDevice _device,
                 const VkImageCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator,
                 VkImage *pImage)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   struct g4vk_physical_device *pdevice = device->physical;

   /* An image that aliases a swapchain image (VK_KHR_swapchain 1.1). */
   const VkImageSwapchainCreateInfoKHR *swapchain_info =
      vk_find_struct_const(pCreateInfo->pNext, IMAGE_SWAPCHAIN_CREATE_INFO_KHR);
   if (swapchain_info != NULL && swapchain_info->swapchain != VK_NULL_HANDLE) {
      return wsi_common_create_swapchain_image(&pdevice->wsi_device,
                                               pCreateInfo, pImage);
   }

   /* No sparse or protected memory (the features are not advertised), as
    * in g4vk_CreateBuffer.
    */
   if (pCreateInfo->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
                             VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                             VK_IMAGE_CREATE_SPARSE_ALIASED_BIT |
                             VK_IMAGE_CREATE_PROTECTED_BIT))
      return vk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);

   /* Only single-sampled images are reported (sampleCounts is 1 for
    * every format, an under-claim recorded in STATUS.md), so anything else
    * is invalid usage.  Modifiers are not exposed; the only external
    * memory is the dma-buf export of WSI images.
    */
   const VkExternalMemoryImageCreateInfo *ext_info =
      vk_find_struct_const(pCreateInfo->pNext,
                           EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   if ((pCreateInfo->samples != VK_SAMPLE_COUNT_1_BIT &&
        pCreateInfo->samples != VK_SAMPLE_COUNT_4_BIT) ||
       pCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ||
       (ext_info != NULL && (ext_info->handleTypes &
                             ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT))) {
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "g4vk: multisampled, modifier or external images "
                       "other than WSI dma-bufs are not supported");
   }

   const enum isl_format format = g4vk_get_surface_format(pCreateInfo->format);
   if (format == ISL_FORMAT_UNSUPPORTED) {
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "g4vk: unsupported image format %s",
                       vk_Format_to_str(pCreateInfo->format));
   }

   struct g4vk_image *image =
      vk_image_create(&device->vk, pCreateInfo, pAllocator, sizeof(*image));
   if (image == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   simple_mtx_init(&image->shadow_lock, mtx_plain);

   const VkImageUsageFlags usage = image->vk.usage | image->vk.stencil_usage;
   const bool is_ds = vk_format_is_depth_or_stencil(pCreateInfo->format);

   isl_surf_usage_flags_t isl_usage = 0;
   isl_tiling_flags_t tiling_flags;

   if (is_ds) {
      isl_usage |= ISL_SURF_USAGE_DEPTH_BIT;
      /* docs/research/07 D5: G4X has no working D24_UNORM_X8_UINT depth
       * buffer; every 24-bit depth surface is D24_UNORM_S8_UINT (the
       * STENCIL usage makes isl_surf_get_depth_format() pick it), whose
       * stencil an X8_D24 image never enables.
       */
      if (vk_format_has_stencil(pCreateInfo->format) ||
          pCreateInfo->format == VK_FORMAT_X8_D24_UNORM_PACK32)
         isl_usage |= ISL_SURF_USAGE_STENCIL_BIT;
      tiling_flags = ISL_TILING_Y0_BIT;
   } else {
      if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT))
         isl_usage |= ISL_SURF_USAGE_RENDER_TARGET_BIT;
      /* WSI scanout images: without modifiers the X server only learns
       * the tiling from the kernel, so X only where g4vk_AllocateMemory
       * can set it (I915_GEM_SET_TILING with ISL's row pitch, checked);
       * linear otherwise.  Rendering to a linear target costs about 3x
       * the fill rate of an X-tiled one.  ISL_SURF_USAGE_DISPLAY_BIT is
       * not needed (X is display-capable on Gen4) and would only change
       * the linear pitch alignment.
       */
      const bool scanout_x =
         pdevice->scanout_x_tiled &&
         !(g4vk_debug & G4VK_DEBUG_LINEARSCANOUT);
      if (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR ||
          (image->vk.wsi_legacy_scanout && !scanout_x))
         tiling_flags = ISL_TILING_LINEAR_BIT;
      else
         tiling_flags = ISL_TILING_LINEAR_BIT | ISL_TILING_X_BIT;
   }
   /* Storage images are read in VS/FS through a sampled view (txf). */
   if (usage & (VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_STORAGE_BIT))
      isl_usage |= ISL_SURF_USAGE_TEXTURE_BIT;
   /* The Gen4 cube layout (ISL_SURF_USAGE_CUBE_BIT, a 3D-like surface of
    * depth 6, docs/research/07 D8; isl_gfx4 asserts array_len == 6) only
    * where the hardware cube sampler is known to be right: six layers of
    * square power-of-two faces (the failing seamless filtering of
    * dEQP-VK.texture.filtering.cube.* is all on 63x63 and 7x7 faces), in a
    * colour format that is neither integer (VS lookups read texels with ld)
    * nor compressed (faces of a compressed cube-layout surface are not
    * addressable through the SURFACE_STATE X/Y offsets, measured:
    * dEQP-VK.image.sample_texture.64_bit_compressed_format_cubemap) and not
    * depth (a compare on it hangs the G45, artifacts/m5a/hangs/
    * shadow-cube-d24s8; depth compares are per texel with ld).  Full cube
    * views of it take one sampler message per lookup.  Every other
    * cube-compatible image has the 2D-array layout and its cube views are
    * sampled as 2D arrays with the face selected and the face edges
    * filtered in the shader (cube_view_as_array, g4vk_nir_tex.c); there any
    * layer and level range is a view.  G4VK_DEBUG=nocubelayout gives every
    * image the 2D-array layout.
    */
   if ((image->vk.create_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) &&
       image->vk.array_layers == 6 && !is_ds &&
       image->vk.extent.width == image->vk.extent.height &&
       util_is_power_of_two_nonzero(image->vk.extent.width) &&
       !isl_format_is_compressed(format) &&
       !isl_format_has_int_channel(format) &&
       g4vk_get_bc_emulated_format(pCreateInfo->format) ==
          ISL_FORMAT_UNSUPPORTED &&
       !(g4vk_debug & G4VK_DEBUG_NOCUBELAYOUT))
      isl_usage |= ISL_SURF_USAGE_CUBE_BIT;
   /* BC6H/BC7: the decoded surface is linear, written by the CPU decode
    * (g4vk_cmd_buffer_decode_bc), never rendered to; the blocks get their
    * own linear surface after it.
    */
   const enum isl_format block_format =
      g4vk_get_bc_emulated_format(pCreateInfo->format);
   if (block_format != ISL_FORMAT_UNSUPPORTED) {
      isl_usage &= ~ISL_SURF_USAGE_RENDER_TARGET_BIT;
      isl_usage |= ISL_SURF_USAGE_TEXTURE_BIT;
      tiling_flags = ISL_TILING_LINEAR_BIT;
   }

   const bool is_3d = pCreateInfo->imageType == VK_IMAGE_TYPE_3D;
   /* 4x multisampling: a single-sample surface of twice the width and
    * height; sample s of pixel (x, y) is texel (2x + (s & 1), 2y + (s >> 1))
    * (ordered grid, docs/design/m5b-cpu-compute-storage-msaa.md section 3).
    * Valid usage keeps such images 2D, optimal, one level, not cube.
    */
   const uint32_t ms_scale = g4vk_image_ms_scale(&image->vk);
   const struct isl_surf_init_info init_info = {
      .dim = vk_to_isl_surf_dim(pCreateInfo->imageType),
      .format = format,
      .width = image->vk.extent.width * ms_scale,
      .height = image->vk.extent.height * ms_scale,
      .depth = is_3d ? image->vk.extent.depth : 1,
      .levels = image->vk.mip_levels,
      .array_len = is_3d ? 1 : image->vk.array_layers,
      .samples = 1,
      .usage = isl_usage,
      .tiling_flags = tiling_flags,
   };
   if (!isl_surf_init_s(&pdevice->isl_dev, &image->surf, &init_info)) {
      vk_image_destroy(&device->vk, pAllocator, &image->vk);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "g4vk: ISL cannot lay out this image");
   }
   /* Uncompressed (block-texel) views of a block-compressed image sample
    * one level and layer as a single-image surface at its tile with the
    * SURFACE_STATE X/Y Offset, which counts 4 texels and 2 rows
    * (g4vk_image_view_fill_surface).  With X tiling the layers of a
    * multi-layer or multi-level image can start on an odd row or at an
    * unaligned column (the faces of the 80x80 BC1/BC3 cubes of
    * dEQP-VK.image.sample_texture.*two_samplers_cubemap were refused).
    * Such an image is laid out linear, where every subresource starts at a
    * byte address.  BC6H/BC7 keep their blocks in a linear surface already.
    */
   if (block_texel_needs_linear(image, &init_info)) {
      struct isl_surf_init_info linear_info = init_info;
      linear_info.tiling_flags = ISL_TILING_LINEAR_BIT;
      if (!isl_surf_init_s(&pdevice->isl_dev, &image->surf, &linear_info)) {
         vk_image_destroy(&device->vk, pAllocator, &image->vk);
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "g4vk: ISL cannot lay out this image");
      }
   }

   if (block_format != ISL_FORMAT_UNSUPPORTED) {
      struct isl_surf_init_info block_info = init_info;
      block_info.format = block_format;
      block_info.usage = ISL_SURF_USAGE_TEXTURE_BIT;
      block_info.tiling_flags = ISL_TILING_LINEAR_BIT;
      if (!isl_surf_init_s(&pdevice->isl_dev, &image->block_surf,
                           &block_info)) {
         vk_image_destroy(&device->vk, pAllocator, &image->vk);
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "g4vk: ISL cannot lay out this image's blocks");
      }
      image->bc_emulated = true;
      image->block_offset =
         align64(image->surf.size_B, MAX2(image->block_surf.alignment_B, 64));
   }

   /* Nothing larger than one allocation (maxMemoryAllocationSize, 1 GiB,
    * g4vk_AllocateMemory) can ever be bound, so such an image fails here as
    * buffers do.  maxResourceSize cannot say so: the spec requires it to be
    * at least 2^31.  "This failure may occur even when all image creation
    * parameters satisfy their valid usage requirements."  The size includes
    * the decoded shadow of emulated BC6H/BC7 images.
    */
   const uint64_t total_size = image->bc_emulated ?
      image->block_offset + image->block_surf.size_B : image->surf.size_B;
   if (total_size > (1ull << 30)) {
      vk_image_destroy(&device->vk, pAllocator, &image->vk);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "g4vk: image of %" PRIu64 " bytes exceeds the 1 GiB "
                       "allocation limit", total_size);
   }

   *pImage = g4vk_image_to_handle(image);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyImage(VkDevice _device, VkImage _image,
                  const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_image, image, _image);

   if (!image)
      return;

   if (image->shadow_bo != NULL)
      g4vk_bo_unref(device, image->shadow_bo);
   simple_mtx_destroy(&image->shadow_lock);
   vk_image_destroy(&device->vk, pAllocator, &image->vk);
}

/* The 2D-array shadow of a native cube image (struct g4vk_image), created
 * on first use: the same format, extent, levels and layers, X-tiled or
 * linear as the image (both are BLT surfaces).
 */
static VkResult
image_ensure_shadow(struct g4vk_device *device, struct g4vk_image *image)
{
   VkResult result = VK_SUCCESS;
   simple_mtx_lock(&image->shadow_lock);
   if (image->shadow_bo == NULL) {
      const struct isl_surf_init_info info = {
         .dim = ISL_SURF_DIM_2D,
         .format = image->surf.format,
         .width = image->vk.extent.width,
         .height = image->vk.extent.height,
         .depth = 1,
         .levels = image->vk.mip_levels,
         .array_len = image->vk.array_layers,
         .samples = 1,
         .usage = ISL_SURF_USAGE_TEXTURE_BIT,
         .tiling_flags = 1u << image->surf.tiling,
      };
      if (!isl_surf_init_s(&device->physical->isl_dev, &image->shadow_surf,
                           &info))
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      else
         result = g4vk_bo_create(device, image->shadow_surf.size_B,
                                 &image->shadow_bo);
   }
   simple_mtx_unlock(&image->shadow_lock);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetImageMemoryRequirements2(VkDevice _device,
                                 const VkImageMemoryRequirementsInfo2 *pInfo,
                                 VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_image, image, pInfo->image);
   const struct g4vk_physical_device *pdevice = device->physical;

   /* Every memory type is backed by the same kind of GEM BO; tiling lives
    * in surface state, so any type can hold any image.  (The exception,
    * the kernel tiling of X-tiled swapchain images, is set per dedicated
    * allocation, below.)
    */
   const uint32_t type_bits = BITFIELD_MASK(pdevice->memory.type_count);

   pMemoryRequirements->memoryRequirements = (VkMemoryRequirements) {
      .size = image->bc_emulated ?
              image->block_offset + image->block_surf.size_B :
              image->surf.size_B,
      /* Tiled surfaces start on a 4 KiB tile boundary. */
      .alignment = MAX2(image->surf.alignment_B, 4096),
      .memoryTypeBits = type_bits,
   };

   vk_foreach_struct(sType, ext, pMemoryRequirements->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS: {
         VkMemoryDedicatedRequirements *req = (void *)ext;
         /* The kernel tiling of a swapchain image is a property of its BO,
          * set by g4vk_AllocateMemory for the dedicated image (as hasvk,
          * anv_image.c).  Common WSI always allocates them dedicated.
          */
         req->prefersDedicatedAllocation = image->vk.wsi_legacy_scanout;
         req->requiresDedicatedAllocation = image->vk.wsi_legacy_scanout;
         break;
      }
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }
}

/* A legacy-scanout image laid out X-tiled is only valid on a BO whose kernel
 * tiling says so with the same stride: the X server reads the BO through
 * that tiling.  WSI binds such an image to its own dedicated allocation
 * (tiled by g4vk_AllocateMemory), and an image created with
 * VkImageSwapchainCreateInfoKHR to the memory of a swapchain image created
 * from the same create info, so this holds on every path the common code
 * takes.  Anything else (memory not allocated dedicated for a scanout
 * image) is refused rather than silently giving the X server a tiled
 * layout on an untiled BO: the layout is fixed at vkCreateImage and cannot
 * fall back to linear here.
 */
static bool
image_bo_tiling_ok(const struct g4vk_image *image, const struct g4vk_bo *bo)
{
   if (!image->vk.wsi_legacy_scanout)
      return true;
   if (image->surf.tiling != ISL_TILING_X)
      return bo->tiling == I915_TILING_NONE;
   return bo->tiling == I915_TILING_X &&
          bo->tiling_stride == image->surf.row_pitch_B;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetImageSparseMemoryRequirements2(
   VkDevice device,
   const VkImageSparseMemoryRequirementsInfo2 *pInfo,
   uint32_t *pSparseMemoryRequirementCount,
   VkSparseImageMemoryRequirements2 *pSparseMemoryRequirements)
{
   /* No sparse images can be created (vkCreateImage refuses the flags). */
   *pSparseMemoryRequirementCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_BindImageMemory2(VkDevice _device, uint32_t bindInfoCount,
                      const VkBindImageMemoryInfo *pBindInfos)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < bindInfoCount; i++) {
      VK_FROM_HANDLE(g4vk_device_memory, mem, pBindInfos[i].memory);
      VK_FROM_HANDLE(g4vk_image, image, pBindInfos[i].image);

      /* An image created with VkImageSwapchainCreateInfoKHR binds the
       * memory of one swapchain image.
       */
      const VkBindImageMemorySwapchainInfoKHR *swapchain_info =
         vk_find_struct_const(pBindInfos[i].pNext,
                              BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR);
      if (swapchain_info != NULL &&
          swapchain_info->swapchain != VK_NULL_HANDLE) {
         VkDeviceMemory wsi_mem =
            wsi_common_get_memory(swapchain_info->swapchain,
                                  swapchain_info->imageIndex);
         mem = g4vk_device_memory_from_handle(wsi_mem);
      }

      VkResult bind_result = VK_SUCCESS;
      if (!image_bo_tiling_ok(image, mem->bo)) {
         bind_result = g4vk_loud_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                                        "swapchain image (ISL tiling %d, "
                                        "pitch %u) bound to memory with "
                                        "kernel tiling %u, stride %u; "
                                        "it needs its own dedicated "
                                        "allocation",
                                        (int)image->surf.tiling,
                                        image->surf.row_pitch_B,
                                        mem->bo->tiling,
                                        mem->bo->tiling_stride);
         result = bind_result;
      } else if (swapchain_info != NULL &&
                 swapchain_info->swapchain != VK_NULL_HANDLE) {
         image->bo = mem->bo;
         image->offset = 0;
      } else {
         image->bo = mem->bo;
         image->offset = pBindInfos[i].memoryOffset;
      }
      /* UBO range push (g4vk_memory.c): the device writes images, and a
       * buffer may alias one.  From the offset to the end of the memory
       * (a superset of the image's bytes).
       */
      if (bind_result == VK_SUCCESS)
         g4vk_mem_mark_device_writable(device, mem, image->offset,
                                       mem->bo->size);

      const VkBindMemoryStatusKHR *status =
         vk_find_struct_const(pBindInfos[i].pNext, BIND_MEMORY_STATUS_KHR);
      if (status != NULL && status->pResult != NULL)
         *status->pResult = bind_result;
   }
   return result;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetImageSubresourceLayout2KHR(VkDevice _device, VkImage _image,
                                   const VkImageSubresource2KHR *pSubresource,
                                   VkSubresourceLayout2KHR *pLayout)
{
   VK_FROM_HANDLE(g4vk_image, image, _image);
   const VkImageSubresource *sub = &pSubresource->imageSubresource;
   const struct isl_surf *surf = &image->surf;

   /* Only meaningful for linear images, the only ones an application may
    * access through a mapping.  Common WSI also reads rowPitch of level 0
    * of a swapchain image, linear or X-tiled, as the pixmap stride it
    * passes to the X server; for X it is the tiled pitch, the stride the
    * BO's kernel tiling was set with.
    */
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   uint64_t offset_B;
   uint32_t x_sa, y_sa, z_sa;
   isl_surf_get_image_offset_B_tile_sa(surf, sub->mipLevel,
                                       is_3d ? 0 : sub->arrayLayer, 0,
                                       &offset_B, &x_sa, &y_sa, &z_sa);

   pLayout->subresourceLayout = (VkSubresourceLayout) {
      .offset = offset_B,
      .size = surf->size_B - offset_B,
      .rowPitch = surf->row_pitch_B,
      .arrayPitch = isl_surf_get_array_pitch(surf),
      .depthPitch = isl_surf_get_array_pitch(surf),
   };

   vk_foreach_struct(sType, ext, pLayout->pNext)
      vk_debug_ignored_stype(sType);
}

/* ------------------------------------------------------------------------
 * Image views: the common object plus what draws read from a view,
 * prepared once: the sampled and input-attachment SURFACE_STATEs
 * (struct g4vk_surface_template) and the variant key bits (struct
 * g4vk_view_key).  Everything here depends on the view and its image only,
 * and both are immutable once the view exists (the image's memory binding
 * included: vkBindImageMemory* binds once, before the view is created).
 * ------------------------------------------------------------------------ */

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

/* The bits genX_draw_programs.c texture_key() sets for a texture slot
 * reading @view: the key swizzle, and in the driver texture key the
 * integer and channel bits (always for integer formats) plus, for shaders
 * with emulated texture operations, the cube-as-array, channel and depth
 * bits.
 */
void
g4vk_image_view_compute_key(const struct g4vk_image_view *view,
                            struct g4vk_view_key *key)
{
   memset(key, 0, sizeof(*key));
   const enum isl_format format =
      g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
   /* (An unsupported format is refused by the surface packing.) */
   if (format == ISL_FORMAT_UNSUPPORTED)
      return;

   key->valid = true;
   key->swizzle = view_key_swizzle(view, format);
   const uint32_t channels =
      isl_format_get_num_channels(format) << G4VK_IB_TEX_CHANNELS_SHIFT;
   if (isl_format_has_int_channel(format)) {
      key->tex = G4VK_IB_TEX_INT | channels;
      key->tex_emu = G4VK_IB_TEX_INT | channels;
   } else {
      key->tex = 0;
      key->tex_emu = channels;
      if (vk_format_is_depth_or_stencil(view->vk.view_format))
         key->tex_emu |= G4VK_TX_DEPTH;
      if (vk_format_is_depth_or_stencil(view->vk.view_format) &&
          view->vk.view_format != VK_FORMAT_D32_SFLOAT &&
          view->vk.view_format != VK_FORMAT_D32_SFLOAT_S8_UINT)
         key->tex_emu |= G4VK_TX_DEPTH_UNORM;
   }
   /* A view that is not a power of two on an axis it addresses: wrapped
    * explicit-LOD lookups of it are filtered in the shader at the wrap
    * edges (g4vk_nir_tex.c lower_npot_wrap).
    */
   const VkExtent3D ext = view->vk.extent;
   const bool is_1d = view->vk.view_type == VK_IMAGE_VIEW_TYPE_1D ||
                      view->vk.view_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
   const bool is_3d = view->vk.view_type == VK_IMAGE_VIEW_TYPE_3D;
   if (!util_is_power_of_two_nonzero(ext.width) ||
       (!is_1d && !util_is_power_of_two_nonzero(ext.height)) ||
       (is_3d && !util_is_power_of_two_nonzero(ext.depth)))
      key->tex_emu |= G4VK_TX_NPOT;
   if (cube_view_as_array(view))
      key->tex_emu |= G4VK_TX_CUBE_ARRAY;
   else if ((view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
             view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
            (view->vk.base_mip_level > 0 ||
             view->vk.level_count < view->vk.image->mip_levels))
      /* A base level > 0 or fewer levels than the image: the hardware's
       * LINEAR filter across the face edges is wrong on both (measured:
       * texture.mipmap.cubemap.base_level.linear_* and
       * max_level.linear_nearest, 34 of 16384 pixels at face edges).
       */
      key->tex_emu |= G4VK_TX_CUBE_BASE;
}

const char *
g4vk_image_view_fill_surface(const struct isl_device *isl_dev, void *ss,
                             const struct g4vk_image_view *view,
                             bool input_attachment, uint32_t layer,
                             struct g4vk_bo **bo, uint32_t *delta)
{
   const struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   const enum isl_format format =
      g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
   if (format == ISL_FORMAT_UNSUPPORTED || image->bo == NULL)
      return "sampling this image view";
   /* Several faces or levels of a native cube image: its 2D-array shadow,
    * which the draw copies first (an input attachment reads one face at
    * one level, a surface of the image itself).
    */
   struct g4vk_image shadow;
   if (view->shadowed && !input_attachment) {
      g4vk_image_shadow_alias(image, &shadow);
      image = &shadow;
   }

   /* An uncompressed (block-texel) view of a block-compressed image: one
    * texel per block of the stored blocks (the block store of BC6H/BC7),
    * as a single-image surface in the view format at the level's tile and
    * X/Y Offset (isl_surf_get_uncompressed_surf; dEQP-VK.api.
    * copy_and_blit.reinterpret.2d.copy_bc*_sample_*).  One level and layer
    * per view (Vulkan 1.1, VkImageViewCreateInfo: "If image was created
    * with the VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT flag, the
    * levelCount and layerCount members of subresourceRange must both be
    * 1"), so an input attachment of such a view is that same surface:
    * the multiview layer offset can only be 0.  SURFACE_STATE X/Y offsets
    * need a tiled surface and 4/2-texel alignment.  3D views cannot occur
    * in valid usage: a 3D compressed image cannot be created with
    * VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT (g4vk_formats.c
    * get_image_format_properties); the check below stays as a guard.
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
          is_3d_view || (input_attachment && layer != 0) ||
          isl_format_get_layout(format)->bpb !=
             isl_format_get_layout(phys.surf.format)->bpb ||
          !isl_surf_get_uncompressed_surf(isl_dev, &phys.surf, &bview, &usurf,
                                          &uview, &uoff, &ux, &uy) ||
          ((ux != 0 || uy != 0) &&
           (usurf.tiling == ISL_TILING_LINEAR || ux % 4 != 0 || uy % 2 != 0)))
         return "this uncompressed view of a block-compressed image in a "
                "vertex or fragment shader";
      /* The address dword: what g4vk_cmd_buffer_reloc() returns for a
       * target at presumed offset 0 (the caller writes the real value).
       */
      *bo = phys.bo;
      *delta = phys.offset + uoff;
      isl_surf_fill_state(isl_dev, ss, .surf = &usurf, .view = &uview,
                          .address = *delta, .x_offset_sa = ux,
                          .y_offset_sa = uy, .mocs = 0);
      return NULL;
   }

   /* Cube views of the native cube layout (g4vk_CreateImage) are
    * SURFTYPE_CUBE; a base level is the Surface Min LOD, whose linear
    * filtering across the face edges is wrong (docs/research/07 D8,
    * dEQP-VK.texture.mipmap.cubemap.base_level.linear_*), and so is that
    * of a view with fewer levels than the image (max_level.linear_nearest),
    * so the shader filters those lookups itself (G4VK_TX_CUBE_BASE, g4vk_nir_tex.c
    * lower_cube_native).  Cube views of the 2D-array layout are 2D arrays
    * of their faces (cube_view_as_array), with any base level and layer
    * range.  An input attachment is read with a 2D fetch of one layer
    * (lower_tex_binding; Vulkan allows only 2D and 2D array views there,
    * SubpassData); a cube view reaching this path (invalid usage) is packed
    * as the 2D surface of its base face, never as a cube: one layer of a
    * SURFTYPE_CUBE has no Depth encoding (array_len / 6 - 1).
    */
   isl_surf_usage_flags_t usage = ISL_SURF_USAGE_TEXTURE_BIT;
   if (!input_attachment && g4vk_image_native_cube(image) &&
       (view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
        view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)) {
      /* (The image has six layers, a cube view all of them.) */
      assert(view->vk.base_array_layer == 0 && view->vk.layer_count == 6);
      usage |= ISL_SURF_USAGE_CUBE_BIT;
   }

   /* For SURFTYPE_3D isl writes array_len - 1 into Render Target View
    * Extent, a 9-bit field the sampler does not use (it takes the depth
    * from the surface's Depth field): a sampled 3D image deeper than 512
    * (maxImageDimension3D is 2048) would not pack.  Unchanged below that.
    */
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   struct isl_view iview = {
      .format = format,
      .base_level = view->vk.base_mip_level,
      .levels = view->vk.level_count,
      .base_array_layer = is_3d ? 0 : view->vk.base_array_layer,
      .array_len = is_3d ? MIN2(image->vk.extent.depth, 512) :
                           view->vk.layer_count,
      .swizzle = ISL_SWIZZLE_IDENTITY,
      .usage = usage,
   };
   if (input_attachment) {
      iview.levels = 1;
      iview.base_array_layer += layer;
      iview.array_len = 1;
   }
   /* A non-cube view of a native cube-layout image (face_image_surf): one
    * face at one level is a single-image surface with X/Y Offset
    * ([DevCTG+], tiled surfaces only).  Several faces or levels have no
    * surface on that layout: sampled views of them are shadowed (above;
    * g4vk_CreateImageView), so the refusal below is left for views
    * without SAMPLED usage (STATUS missing item 7).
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
                       face.tiling == ISL_TILING_LINEAR)))
         return "a non-cube view of several faces or levels of a "
                "power-of-two cube image (G4VK_DEBUG=nocubelayout)";
      if (is_face) {
         iview.base_level = 0;
         iview.base_array_layer = 0;
      }
   }
   *bo = image->bo;
   *delta = image->offset + offset_B;
   isl_surf_fill_state(isl_dev, ss,
                       .surf = is_face ? &face : &image->surf,
                       .view = &iview,
                       .address = *delta,
                       .x_offset_sa = x_sa,
                       .y_offset_sa = y_sa,
                       .mocs = 0);
   return NULL;
}

/* @t for @view (sampled, or as an input attachment without multiview) if
 * @usage allows that use; else left NONE, packed at draw time as before.
 * The input-attachment template only for the view types an input
 * attachment can have (2D, 2D array, not of a 3D image): a cube, 1D or 3D
 * view of an image with INPUT_ATTACHMENT usage is valid, its use as an
 * input attachment is not (dEQP-VK.image.sample_cubemap.write_face_0
 * creates cube views of such an image).  Such a use is packed at draw time.
 */
static void
init_view_template(const struct isl_device *isl_dev,
                   const struct g4vk_image_view *view, bool input_attachment,
                   struct g4vk_surface_template *t)
{
   memset(t, 0, sizeof(*t));
   const struct g4vk_image *image =
      container_of(view->vk.image, struct g4vk_image, vk);
   const VkImageUsageFlags2KHR need = input_attachment ?
      VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
   if (!(view->vk.usage & need) || image->bo == NULL ||
       isl_dev->ss.size > sizeof(t->dw))
      return;
   if (input_attachment &&
       ((view->vk.view_type != VK_IMAGE_VIEW_TYPE_2D &&
         view->vk.view_type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) ||
        image->vk.image_type == VK_IMAGE_TYPE_3D))
      return;
   /* isl asserts that a texture format can be sampled.  A view whose
    * format the 3D sampler cannot read (a compute-only use, for one) is
    * left to the draw that samples it, as before.
    */
   const enum isl_format format =
      g4vk_get_aspect_format(view->vk.view_format, view->vk.aspects);
   if (format != ISL_FORMAT_UNSUPPORTED &&
       !isl_format_supports_sampling(isl_dev->info, format))
      return;

   const char *refusal =
      g4vk_image_view_fill_surface(isl_dev, t->dw, view, input_attachment, 0,
                                   &t->bo, &t->delta);
   if (refusal != NULL) {
      memset(t->dw, 0, sizeof(t->dw));
      t->bo = NULL;
      t->delta = 0;
      t->refusal = refusal;
      t->state = G4VK_TEMPLATE_REFUSED;
   } else {
      t->state = G4VK_TEMPLATE_PACKED;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateImageView(VkDevice _device,
                     const VkImageViewCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkImageView *pView)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   struct g4vk_image_view *view =
      vk_image_view_create(&device->vk, pCreateInfo, pAllocator,
                           sizeof(*view));
   if (view == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* A non-cube view of several faces or levels of a native cube image
    * (Vulkan allows 2D views with any level range and 2D-array views of any
    * faces on a cube-compatible image) has no surface on the cube layout:
    * it samples the image's 2D-array shadow, copied by the draws that read
    * it (STATUS missing item 7).  Sampled views only (the shadow is read,
    * never written back); compute reads such views through its own staging
    * copy (g4vk_compute.c).
    */
   struct g4vk_image *image = container_of(view->vk.image, struct g4vk_image, vk);
   if (g4vk_image_native_cube(image) &&
       view->vk.view_type != VK_IMAGE_VIEW_TYPE_CUBE &&
       view->vk.view_type != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY &&
       (view->vk.level_count > 1 || view->vk.layer_count > 1) &&
       (view->vk.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && image->bo != NULL) {
      VkResult result = image_ensure_shadow(device, image);
      if (result != VK_SUCCESS) {
         vk_image_view_destroy(&device->vk, pAllocator, &view->vk);
         return vk_error(device, result);
      }
      view->shadowed = true;
      p_atomic_inc(&device->shadow_views);
   }

   init_view_template(isl_dev, view, false, &view->tex_ss);
   init_view_template(isl_dev, view, true, &view->ia_ss);
   g4vk_image_view_compute_key(view, &view->key);

   *pView = g4vk_image_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyImageView(VkDevice _device, VkImageView _view,
                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_image_view, view, _view);

   if (view == NULL)
      return;

   if (view->shadowed)
      p_atomic_dec(&device->shadow_views);
   vk_image_view_destroy(&device->vk, pAllocator, &view->vk);
}

/* ------------------------------------------------------------------------
 * BC6H/BC7 emulation: CPU decode of the blocks into the decoded surface
 * ------------------------------------------------------------------------ */

struct decode_bc_job {
   struct g4vk_bo *bo;           /* the image's memory, mapped */
   uint64_t surf_offset, block_offset;
   struct isl_surf surf, block_surf;
   enum pipe_format src_format, dst_format;
   bool is_3d;
   uint32_t level, layer, count;
};

static VkResult
decode_bc_execute(struct g4vk_device *device, void *data)
{
   const struct decode_bc_job *job = data;
   const uint32_t w = u_minify(job->surf.logical_level0_px.width, job->level);
   const uint32_t h = u_minify(job->surf.logical_level0_px.height, job->level);
   const uint32_t bw = DIV_ROUND_UP(w, 4), bh = DIV_ROUND_UP(h, 4);
   const uint32_t block_row = bw * 16;
   uint8_t *blocks = malloc((size_t)block_row * bh);
   if (blocks == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   uint8_t *map = job->bo->map;
   for (uint32_t i = 0; i < job->count; i++) {
      const uint32_t layer = job->is_3d ? 0 : job->layer + i;
      const uint32_t z = job->is_3d ? job->layer + i : 0;
      uint64_t src_B, dst_B;
      uint32_t x, y, zs;
      isl_surf_get_image_offset_B_tile_sa(&job->block_surf, job->level, layer,
                                          z, &src_B, &x, &y, &zs);
      isl_surf_get_image_offset_B_tile_sa(&job->surf, job->level, layer, z,
                                          &dst_B, &x, &y, &zs);
      /* The blocks are in write-combined memory: one streaming read. */
      const uint8_t *src = map + job->block_offset + src_B;
      for (uint32_t r = 0; r < bh; r++) {
         util_streaming_load_memcpy(blocks + (size_t)r * block_row,
                                    (void *)(src + (uint64_t)r *
                                             job->block_surf.row_pitch_B),
                                    block_row);
      }
      util_format_translate(job->dst_format,
                            map + job->surf_offset + dst_B,
                            job->surf.row_pitch_B, 0, 0,
                            job->src_format, blocks, block_row, 0, 0, w, h);
   }
   free(blocks);
#if defined(__i386__) || defined(__x86_64__)
   __builtin_ia32_sfence();
#endif
   return VK_SUCCESS;
}

static void
decode_bc_destroy(struct g4vk_device *device, void *data)
{
   struct decode_bc_job *job = data;
   g4vk_bo_unref(device, job->bo);
   free(job);
}

void
g4vk_cmd_buffer_decode_bc(struct g4vk_cmd_buffer *cmd,
                          struct g4vk_image *image, uint32_t level,
                          uint32_t layer, uint32_t count)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   assert(image->bc_emulated);
   if (image->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   if (is_3d) {
      /* The whole level: 2D <-> 3D copies count slices as layers. */
      layer = 0;
      count = u_minify(image->vk.extent.depth, level);
   }
   if (level >= image->vk.mip_levels || count == 0)
      return;
   VkResult result = g4vk_bo_map(device, image->bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }
   struct decode_bc_job *job = calloc(1, sizeof(*job));
   if (job == NULL) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   /* The sRGB variants decode to the same bytes; the decoded surface's
    * format applies the sRGB curve when sampled.
    */
   enum pipe_format src, dst;
   switch (image->block_surf.format) {
   case ISL_FORMAT_BC6H_UF16:
      src = PIPE_FORMAT_BPTC_RGB_UFLOAT;
      dst = PIPE_FORMAT_R16G16B16A16_FLOAT;
      break;
   case ISL_FORMAT_BC6H_SF16:
      src = PIPE_FORMAT_BPTC_RGB_FLOAT;
      dst = PIPE_FORMAT_R16G16B16A16_FLOAT;
      break;
   default:
      src = PIPE_FORMAT_BPTC_RGBA_UNORM;
      dst = PIPE_FORMAT_R8G8B8A8_UNORM;
      break;
   }
   *job = (struct decode_bc_job) {
      .bo = g4vk_bo_ref(image->bo),
      .surf_offset = image->offset,
      .block_offset = image->offset + image->block_offset,
      .surf = image->surf,
      .block_surf = image->block_surf,
      .src_format = src,
      .dst_format = dst,
      .is_3d = is_3d,
      .level = level,
      .layer = layer,
      .count = count,
   };
   const struct g4vk_cpu_job cpu_job = {
      .execute = decode_bc_execute,
      .destroy = decode_bc_destroy,
      .data = job,
   };
   g4vk_cmd_buffer_add_cpu_job(cmd, &cpu_job);
}
