/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_wsi.c.
 *
 * Common WSI glue (pattern: src/intel/vulkan_hasvk/anv_wsi.c).  Swapchains
 * are the common code's: native images (same GPU as the X server) are
 * legacy scanout images exported as dma-bufs (g4vk_image.c,
 * g4vk_GetMemoryFdKHR), X-tiled with the kernel tiling set on their
 * dedicated BO (g4vk_AllocateMemory) when the kernel honours
 * I915_GEM_SET_TILING, linear otherwise; presentation synchronisation is
 * the kernel's implicit fencing of the BOs written by the render target
 * relocations.
 */

#include "g4vk_private.h"

#include "vk_instance.h"

static PFN_vkVoidFunction
g4vk_wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(g4vk_physical_device, pdevice, physicalDevice);
   return vk_instance_get_proc_addr_unchecked(&pdevice->instance->vk, pName);
}

VkResult
g4vk_init_wsi(struct g4vk_physical_device *pdevice)
{
   VkResult result =
      wsi_device_init(&pdevice->wsi_device,
                      g4vk_physical_device_to_handle(pdevice),
                      g4vk_wsi_proc_addr,
                      &pdevice->instance->vk.alloc,
                      -1 /* display_fd: no VK_KHR_display */,
                      NULL /* dri_options */,
                      &(struct wsi_device_options) {
                         .sw_device = false,
                      });
   if (result != VK_SUCCESS)
      return result;

   /* Modifiers are not exposed (no VK_EXT_image_drm_format_modifier), so
    * native images take the legacy scanout path (wsi_common_drm.c): one
    * dedicated allocation per image, tiling told to the X server through
    * the kernel's GET_TILING.
    */
   pdevice->wsi_device.supports_modifiers = false;

   /* Implicit sync by the kernel, as hasvk and anv on kernels without
    * dma-buf sync-file import/export (perf-frame3).  With SYNC_FD
    * semaphore export the common WSI emulates implicit sync itself
    * (wsi_drm_init_swapchain_implicit_sync): every present signals a
    * swapchain semaphore, exports it as a sync file and imports that into
    * the image's dma-buf (DMA_BUF_IOCTL_IMPORT_SYNC_FILE), and every
    * acquire exports the dma-buf's fences into a new syncobj; four to six
    * ioctls per frame for what i915 already does.  Without the bit in the
    * WSI's copy of the export types (the application still sees SYNC_FD
    * export), the WSI allocates the images with implicit_sync set and
    * leaves both to the kernel:
    *  - the X server or compositor never reads a frame before it is
    *    rendered: every execbuf that writes the image passes its BO with
    *    EXEC_OBJECT_WRITE (render target, copy and blit relocations;
    *    storage writes reach it through a GPU copy, g4vk_compute.c) and no
    *    BO is ever passed with EXEC_OBJECT_ASYNC, so i915 installs the
    *    request's fence as the BO's exclusive (write) fence in its
    *    reservation object; the X server's execbuf that reads it and a
    *    page flip of it wait for that fence;
    *  - acquire never hands back an image still being read or scanned
    *    out for GPU work: the X server gives an image back (IdleNotify and
    *    the image's xshmfence, wsi_common_x11.c) once it has queued its
    *    last read or flipped away from it, and the next execbuf that writes
    *    it (EXEC_OBJECT_WRITE, implicit) waits in the kernel for every fence
    *    in its reservation object, the X server's read included.  The CPU
    *    never writes a swapchain image.
    * The acquire semaphore and fence are then the runtime's dummy (already
    * signalled) sync.  G4VK_DEBUG=nowsiimplicit keeps the WSI's emulation.
    */
   if (!(g4vk_debug & G4VK_DEBUG_NOWSIIMPLICIT)) {
      pdevice->wsi_device.semaphore_export_handle_types &=
         ~VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
   }

   pdevice->vk.wsi_device = &pdevice->wsi_device;
   wsi_device_setup_syncobj_fd(&pdevice->wsi_device, pdevice->local_fd);

   return VK_SUCCESS;
}

void
g4vk_finish_wsi(struct g4vk_physical_device *pdevice)
{
   pdevice->vk.wsi_device = NULL;
   wsi_device_finish(&pdevice->wsi_device, &pdevice->instance->vk.alloc);
}
