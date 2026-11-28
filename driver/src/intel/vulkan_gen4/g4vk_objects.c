/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Objects that need no GPU work: samplers (common runtime objects) and
 * events (host-side state only).  Query pools are in g4vk_query.c.
 */

#include "g4vk_private.h"

#include <string.h>

#include "util/u_atomic.h"
#include "vk_alloc.h"

/* ------------------------------------------------------------------------
 * Samplers
 * ------------------------------------------------------------------------ */

/* The bits genX_draw_programs.c texture_key() sets for a sampler slot
 * using @s (struct g4vk_sampler_key): unnormalized coordinates; for
 * shaders with emulated texture operations the filter, compare and
 * address-mode bits and the LOD parameters; and the integer border colour
 * substitution of CLAMP_TO_BORDER axes.
 */
void
g4vk_sampler_compute_key(const struct g4vk_sampler *s,
                         struct g4vk_sampler_key *key)
{
   memset(key, 0, sizeof(*key));
   key->unnormalized = s->unnormalized_coordinates;
   key->ts = G4VK_TS_VALID |
      (s->mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ?
       G4VK_TS_MIP_LINEAR : 0) |
      (s->mag_filter == VK_FILTER_LINEAR ? G4VK_TS_MAG_LINEAR : 0) |
      (s->min_filter == VK_FILTER_LINEAR ? G4VK_TS_MIN_LINEAR : 0) |
      (s->compare_enable ? (uint32_t)s->compare_op :
                           VK_COMPARE_OP_ALWAYS) << G4VK_TS_CMP_OP_SHIFT |
      (uint32_t)s->vk.address_mode_u << G4VK_TS_WRAP_SHIFT |
      (uint32_t)s->vk.address_mode_v << (G4VK_TS_WRAP_SHIFT + 3) |
      (uint32_t)s->vk.address_mode_w << (G4VK_TS_WRAP_SHIFT + 6);
   key->lod[0] = s->mip_lod_bias;
   /* Finite (measured: a min() with an infinite maxLod returned the
    * infinity in the Gen4 shader).
    */
   key->lod[1] = CLAMP(s->min_lod, -1000.0f, 1000.0f);
   key->lod[2] = CLAMP(s->max_lod, -1000.0f, 1000.0f);

   /* Border colours of integer textures are substituted in the shader: the
    * sampler's border path is undefined for UINT/SINT surfaces (the G45
    * PRM allows only ld on them; measured, 8/16-bit and one- or two-channel
    * 32-bit integer formats return zero or other dwords of the border
    * state).
    */
   const uint32_t axes =
      (s->vk.address_mode_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) |
      (s->vk.address_mode_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 1 |
      (s->vk.address_mode_w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) << 2;
   if (axes != 0) {
      uint32_t kind;
      switch (s->vk.border_color) {
      case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
      case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
         kind = 1;
         break;
      case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
      case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
         kind = 2;
         break;
      default:   /* transparent black (custom colours are not exposed) */
         kind = 0;
         break;
      }
      key->ib = G4VK_IB_SAMPLER_VALID | axes | kind << G4VK_IB_SAMPLER_KIND_SHIFT;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateSampler(VkDevice _device, const VkSamplerCreateInfo *pCreateInfo,
                   const VkAllocationCallbacks *pAllocator,
                   VkSampler *pSampler)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   /* SAMPLER_STATE is packed per draw (genX_draw_bindings.c
    * emit_samplers()); the variant key bits are computed once here.
    */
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
   g4vk_sampler_compute_key(sampler, &sampler->key);
   sampler->serial = p_atomic_inc_return(&device->object_serial);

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

