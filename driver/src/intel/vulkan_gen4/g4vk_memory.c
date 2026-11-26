/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * VkDeviceMemory (one GEM BO per allocation), VkBuffer and VkBufferView.
 * The objects themselves come from the common runtime (vk_device_memory,
 * vk_buffer, vk_buffer_view).
 */

#include "g4vk_private.h"

#include <fcntl.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/i915_drm.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_util.h"

/* ------------------------------------------------------------------------
 * Device memory
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_AllocateMemory(VkDevice _device,
                    const VkMemoryAllocateInfo *pAllocateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkDeviceMemory *pMem)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   struct g4vk_physical_device *pdevice = device->physical;

   assert(pAllocateInfo->memoryTypeIndex < pdevice->memory.type_count);

   /* maxMemoryAllocationSize (VkPhysicalDeviceMaintenance3Properties). */
   if (pAllocateInfo->allocationSize > (1ull << 30))
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   /* GEM_CREATE is lazy and never fails for lack of memory, so the heap is
    * accounted here (as anv_AllocateMemory does): without it an
    * application that allocates past the heap gets SIGBUS, an OOM kill or a
    * failed execbuf instead of an error.  Counted in BO pages, the size
    * g4vk_bo_create() rounds to.  A cheap early check first, the
    * authoritative one after the BO exists.
    */
   const uint32_t heap_index =
      pdevice->memory.types[pAllocateInfo->memoryTypeIndex].heap_index;
   uint64_t *heap_used = &pdevice->memory.heap_used[heap_index];
   const uint64_t heap_size = pdevice->memory.heaps[heap_index].size;
   const uint64_t bo_size = align64(MAX2(pAllocateInfo->allocationSize, 1),
                                    4096);
   if (p_atomic_read(heap_used) + bo_size > heap_size)
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   struct g4vk_device_memory *mem =
      vk_device_memory_create(&device->vk, pAllocateInfo, pAllocator,
                              sizeof(*mem));
   if (mem == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* Nothing can legally be imported (no import handle type is reported);
    * export is the dma-buf of WSI images (g4vk_GetMemoryFdKHR).
    */
   if (mem->vk.import_handle_type != 0 || mem->vk.host_ptr != NULL) {
      vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }

   VkResult result = g4vk_bo_create(device, MAX2(mem->vk.size, 1), &mem->bo);
   if (result != VK_SUCCESS) {
      vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
      return result;
   }

   /* The dedicated memory of an X-tiled swapchain image carries the kernel
    * tiling, with ISL's row pitch, for the X server's dma-buf import
    * (crocus reads it with GET_TILING).  Set here, before WSI exports the
    * BO (g4vk_GetMemoryFdKHR) or binds the image, as hasvk does in
    * anv_AllocateMemory; g4vk_BindImageMemory2 refuses any other memory for
    * such an image.  The allocation fails if the kernel does not return
    * X with that stride.
    */
   const VkMemoryDedicatedAllocateInfo *dedicated_info =
      vk_find_struct_const(pAllocateInfo->pNext,
                           MEMORY_DEDICATED_ALLOCATE_INFO);
   if (dedicated_info != NULL && dedicated_info->image != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(g4vk_image, image, dedicated_info->image);
      if (image->vk.wsi_legacy_scanout &&
          image->surf.tiling == ISL_TILING_X) {
         result = g4vk_bo_set_tiling(device, mem->bo, I915_TILING_X,
                                     image->surf.row_pitch_B);
         if (result != VK_SUCCESS) {
            g4vk_bo_unref(device, mem->bo);
            vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
            return result;
         }
      }
   }

   if (p_atomic_add_return(heap_used, mem->bo->size) > heap_size) {
      p_atomic_add(heap_used, -mem->bo->size);
      g4vk_bo_unref(device, mem->bo);
      vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   *pMem = g4vk_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

/* dma-buf export of an allocation, for the common WSI code (X11 DRI3).
 * VK_KHR_external_memory_fd is not advertised; WSI reaches this through
 * the unchecked dispatch.
 */
VKAPI_ATTR VkResult VKAPI_CALL
g4vk_GetMemoryFdKHR(VkDevice _device, const VkMemoryGetFdInfoKHR *pGetFdInfo,
                    int *pFd)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_device_memory, mem, pGetFdInfo->memory);

   if (pGetFdInfo->handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
       pGetFdInfo->handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   int fd;
   if (drmPrimeHandleToFD(device->fd, mem->bo->gem_handle,
                          DRM_CLOEXEC | DRM_RDWR, &fd) != 0)
      return vk_errorf(device, VK_ERROR_TOO_MANY_OBJECTS,
                       "g4vk: PRIME export failed: %m");
   *pFd = fd;
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_FreeMemory(VkDevice _device, VkDeviceMemory _mem,
                const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_device_memory, mem, _mem);

   if (mem == NULL)
      return;

   struct g4vk_physical_device *pdevice = device->physical;
   const uint32_t heap_index =
      pdevice->memory.types[mem->vk.memory_type_index].heap_index;
   p_atomic_add(&pdevice->memory.heap_used[heap_index], -mem->bo->size);

   g4vk_bo_unref(device, mem->bo);
   vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_MapMemory2KHR(VkDevice _device, const VkMemoryMapInfoKHR *pMemoryMapInfo,
                   void **ppData)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_device_memory, mem, pMemoryMapInfo->memory);
   const struct g4vk_memory_type *type =
      &device->physical->memory.types[mem->vk.memory_type_index];

   if (!(type->property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
      return vk_error(device, VK_ERROR_MEMORY_MAP_FAILED);

   /* The whole BO is mapped write-combined once and kept until the memory
    * is freed; vkUnmapMemory only drops the application's pointer.
    */
   VkResult result = g4vk_bo_map(device, mem->bo);
   if (result != VK_SUCCESS)
      return result;

   *ppData = (char *)mem->bo->map + pMemoryMapInfo->offset;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_UnmapMemory2KHR(VkDevice _device,
                     const VkMemoryUnmapInfoKHR *pMemoryUnmapInfo)
{
   return VK_SUCCESS;
}

/* The only host-visible type is HOST_COHERENT (write-combined, uncached on
 * the GPU side; the WC buffers are drained before every execbuf), so there
 * is nothing to flush or invalidate.
 */
VKAPI_ATTR VkResult VKAPI_CALL
g4vk_FlushMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                             const VkMappedMemoryRange *pMemoryRanges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_InvalidateMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                                  const VkMappedMemoryRange *pMemoryRanges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory _mem,
                               VkDeviceSize *pCommittedMemoryInBytes)
{
   VK_FROM_HANDLE(g4vk_device_memory, mem, _mem);

   /* No LAZILY_ALLOCATED type; the whole allocation is committed. */
   *pCommittedMemoryInBytes = mem->vk.size;
}

/* ------------------------------------------------------------------------
 * Buffers
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateBuffer(VkDevice _device, const VkBufferCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   if (pCreateInfo->flags & (VK_BUFFER_CREATE_SPARSE_BINDING_BIT |
                             VK_BUFFER_CREATE_PROTECTED_BIT))
      return vk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);

   /* Nothing larger than one allocation can ever be bound. */
   if (pCreateInfo->size > (1ull << 30))
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   struct g4vk_buffer *buffer =
      vk_buffer_create(&device->vk, pCreateInfo, pAllocator, sizeof(*buffer));
   if (buffer == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   *pBuffer = g4vk_buffer_to_handle(buffer);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyBuffer(VkDevice _device, VkBuffer _buffer,
                   const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_buffer, buffer, _buffer);

   if (buffer == NULL)
      return;

   vk_buffer_destroy(&device->vk, pAllocator, &buffer->vk);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetBufferMemoryRequirements2(VkDevice _device,
                                  const VkBufferMemoryRequirementsInfo2 *pInfo,
                                  VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_buffer, buffer, pInfo->buffer);

   /* The largest of the min*OffsetAlignment limits, so that any offset the
    * application derives from them stays valid inside the allocation.
    */
   const uint64_t alignment = 64;

   /* Whole 16-byte blocks: the VS and FS read buffers in aligned 16-byte
    * entries (g4vk_nir_lower.c align_ubo_load, genX_draw_bindings.c
    * emit_ubo_surface), and the bytes of the last partial block are then
    * memory bound to this buffer (robustBufferAccess: an out-of-bounds read
    * may return values from the memory bound to the buffer).  With the
    * 64-byte alignment no other resource starts in that block.
    */
   pMemoryRequirements->memoryRequirements = (VkMemoryRequirements) {
      .size = align64(buffer->vk.size, 16),
      .alignment = alignment,
      .memoryTypeBits = BITFIELD_MASK(device->physical->memory.type_count),
   };

   vk_foreach_struct(sType, ext, pMemoryRequirements->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS: {
         VkMemoryDedicatedRequirements *req = (void *)ext;
         req->prefersDedicatedAllocation = false;
         req->requiresDedicatedAllocation = false;
         break;
      }
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_BindBufferMemory2(VkDevice _device, uint32_t bindInfoCount,
                       const VkBindBufferMemoryInfo *pBindInfos)
{
   for (uint32_t i = 0; i < bindInfoCount; i++) {
      VK_FROM_HANDLE(g4vk_device_memory, mem, pBindInfos[i].memory);
      VK_FROM_HANDLE(g4vk_buffer, buffer, pBindInfos[i].buffer);

      buffer->bo = mem->bo;
      buffer->offset = pBindInfos[i].memoryOffset;

      const VkBindMemoryStatusKHR *status =
         vk_find_struct_const(pBindInfos[i].pNext, BIND_MEMORY_STATUS_KHR);
      if (status != NULL && status->pResult != NULL)
         *status->pResult = VK_SUCCESS;
   }
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Buffer views
 * ------------------------------------------------------------------------ */

const char *
g4vk_buffer_view_fill_surface(const struct isl_device *isl_dev, void *ss,
                              const struct g4vk_buffer_view *view,
                              struct g4vk_bo **bo, uint32_t *delta)
{
   const struct g4vk_buffer *buffer =
      container_of(view->vk.buffer, struct g4vk_buffer, vk);
   const enum isl_format format = g4vk_get_surface_format(view->vk.format);
   if (buffer->bo == NULL || format == ISL_FORMAT_UNSUPPORTED)
      return "this texel buffer view";
   const uint32_t stride = isl_format_get_layout(format)->bpb / 8;
   /* The address dword as for a target at presumed offset 0; the caller
    * writes the relocated value.
    */
   *bo = buffer->bo;
   *delta = buffer->offset + view->vk.offset;
   isl_buffer_fill_state(isl_dev, ss,
                         .address = *delta,
                         .size_B = (uint64_t)view->vk.elements * stride,
                         .format = format,
                         .swizzle = ISL_SWIZZLE_IDENTITY,
                         .stride_B = stride,
                         .mocs = 0);
   return NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateBufferView(VkDevice _device,
                      const VkBufferViewCreateInfo *pCreateInfo,
                      const VkAllocationCallbacks *pAllocator,
                      VkBufferView *pView)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   const struct isl_device *isl_dev = &device->physical->isl_dev;

   /* The format is valid by the API's rules (texel-buffer feature from the
    * format queries).
    */
   struct g4vk_buffer_view *view =
      vk_buffer_view_create(&device->vk, pCreateInfo, pAllocator,
                            sizeof(*view));
   if (view == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* The SURFACE_STATE of a uniform texel buffer, packed now (struct
    * g4vk_surface_template): the buffer is bound (valid usage of
    * vkCreateBufferView for a non-sparse buffer) and the view immutable.
    * Other uses are packed by the draws that read them.
    */
   struct g4vk_surface_template *t = &view->ss;
   memset(t, 0, sizeof(*t));
   const struct g4vk_buffer *buffer =
      container_of(view->vk.buffer, struct g4vk_buffer, vk);
   if ((buffer->vk.usage & VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT) &&
       buffer->bo != NULL && isl_dev->ss.size <= sizeof(t->dw)) {
      const char *refusal =
         g4vk_buffer_view_fill_surface(isl_dev, t->dw, view, &t->bo,
                                       &t->delta);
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

   *pView = g4vk_buffer_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyBufferView(VkDevice _device, VkBufferView _view,
                       const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_buffer_view, view, _view);

   if (view == NULL)
      return;

   vk_buffer_view_destroy(&device->vk, pAllocator, &view->vk);
}
