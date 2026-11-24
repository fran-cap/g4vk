/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Objects that need no GPU work: samplers (common runtime objects) and
 * events (host-side state only).  Query pools are in g4vk_query.c.
 */

#include "g4vk_private.h"

#include "util/u_atomic.h"
#include "vk_alloc.h"

/* ------------------------------------------------------------------------
 * Samplers
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateSampler(VkDevice _device, const VkSamplerCreateInfo *pCreateInfo,
                   const VkAllocationCallbacks *pAllocator,
                   VkSampler *pSampler)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   /* SAMPLER_STATE is packed per draw (genX_draw.c emit_samplers()). */
   struct g4vk_sampler *sampler =
      vk_sampler_create(&device->vk, pCreateInfo, pAllocator, sizeof(*sampler));
   if (sampler == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   sampler->mag_filter = pCreateInfo->magFilter;
   sampler->min_filter = pCreateInfo->minFilter;
   sampler->mipmap_mode = pCreateInfo->mipmapMode;
   sampler->mip_lod_bias = pCreateInfo->mipLodBias;
   sampler->min_lod = pCreateInfo->minLod;
   sampler->max_lod = pCreateInfo->maxLod;
   sampler->anisotropy_enable = pCreateInfo->anisotropyEnable;
   sampler->max_anisotropy = pCreateInfo->maxAnisotropy;
   sampler->compare_enable = pCreateInfo->compareEnable;
   sampler->compare_op = pCreateInfo->compareOp;
   sampler->unnormalized_coordinates = pCreateInfo->unnormalizedCoordinates;

   *pSampler = g4vk_sampler_to_handle(sampler);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroySampler(VkDevice _device, VkSampler _sampler,
                    const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_sampler, sampler, _sampler);

   if (sampler == NULL)
      return;

   vk_sampler_destroy(&device->vk, pAllocator, &sampler->vk);
}

/* ------------------------------------------------------------------------
 * Events: vkSetEvent / vkResetEvent / vkGetEventStatus work on the host
 * state; the device-side commands are CPU jobs on the same state
 * (g4vk_cmd_buffer.c, "Events"), so the GPU never touches an event.
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateEvent(VkDevice _device, const VkEventCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkEvent *pEvent)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   struct g4vk_event *event =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*event),
                       VK_OBJECT_TYPE_EVENT);
   if (event == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   event->state = VK_EVENT_RESET;
   *pEvent = g4vk_event_to_handle(event);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyEvent(VkDevice _device, VkEvent _event,
                  const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_event, event, _event);

   if (event == NULL)
      return;

   vk_object_free(&device->vk, pAllocator, event);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_GetEventStatus(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_event, event, _event);

   if (vk_device_is_lost(&device->vk))
      return VK_ERROR_DEVICE_LOST;

   return p_atomic_read(&event->state);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_SetEvent(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(g4vk_event, event, _event);
   p_atomic_set(&event->state, VK_EVENT_SET);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_ResetEvent(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(g4vk_event, event, _event);
   p_atomic_set(&event->state, VK_EVENT_RESET);
   return VK_SUCCESS;
}

