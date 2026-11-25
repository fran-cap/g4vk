/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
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
 * stencil is packed with depth.
 */

#include "g4vk_private.h"

#include <inttypes.h>

#include "drm-uapi/i915_drm.h"
#include "util/format/u_format.h"
#include "util/macros.h"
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
   /* Gen4 stores a cube map like a 3D surface of depth 6 (docs/research/07
    * D8; isl_gfx4 asserts array_len == 6), so only a cube-compatible image
    * with exactly six layers gets that layout.  One with more layers is laid
    * out as a 2D array; a cube view of it cannot be sampled as such and
    * needs a copy (M3+, see STATUS.md).
    */
   /* Compressed images keep the 2D-array layout: faces of a compressed
    * cube-layout surface are not addressable through the SURFACE_STATE
    * X/Y offsets (measured: a face view of a 6-layer BC1 cube image read
    * the wrong rows past the first tile row,
    * dEQP-VK.image.sample_texture.64_bit_compressed_format_cubemap), and
    * cube views of the 2D-array layout are emulated (cube_view_as_array).
    */
   if ((image->vk.create_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) &&
       image->vk.array_layers == 6 && !isl_format_is_compressed(format) &&
       g4vk_get_bc_emulated_format(pCreateInfo->format) ==
          ISL_FORMAT_UNSUPPORTED)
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

   vk_image_destroy(&device->vk, pAllocator, &image->vk);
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
 * Image views: the common object only.  The Gen4 surface state is built
 * when the view is first used by the GPU (M3+).
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateImageView(VkDevice _device,
                     const VkImageViewCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkImageView *pView)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   struct g4vk_image_view *view =
      vk_image_view_create(&device->vk, pCreateInfo, pAllocator,
                           sizeof(*view));
   if (view == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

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
