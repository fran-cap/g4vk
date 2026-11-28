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
