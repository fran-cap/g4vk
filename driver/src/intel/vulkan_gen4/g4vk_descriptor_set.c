/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * Copyright © 2019 Red Hat.
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_descriptor_set.c; lavapipe lvp_descriptor_set.c.
 *
 * Descriptor set layouts, pools, sets and updates, kept entirely on the
 * CPU: a set is an array of typed slots holding object pointers.  How the
 * slots become Gen4 binding tables, surface state and sampler state is
 * decided with the first pipeline that reads them (M3+).
 *
 * Immutable samplers are stored as pointers; M3 has to copy their state
 * when it packs SAMPLER_STATE. */

#include "g4vk_private.h"
#include "util/mesa-blake3.h"
#include "util/u_atomic.h"
#include "vk_alloc.h"
#include "vk_descriptor_update_template.h"
#include "vk_util.h"

/* ------------------------------------------------------------------------
 * Layouts
 * ------------------------------------------------------------------------ */

static uint32_t
layout_binding_count(const VkDescriptorSetLayoutCreateInfo *info)
{
   uint32_t count = 0;
   for (uint32_t i = 0; i < info->bindingCount; i++)
      count = MAX2(count, info->pBindings[i].binding + 1);
   return count;
}

static bool
binding_has_immutable_samplers(const VkDescriptorSetLayoutBinding *b)
{
   return (b->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
           b->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) &&
          b->pImmutableSamplers != NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateDescriptorSetLayout(VkDevice _device,
                               const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                               const VkAllocationCallbacks *pAllocator,
                               VkDescriptorSetLayout *pSetLayout)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   const uint32_t binding_count = layout_binding_count(pCreateInfo);
   uint32_t sampler_count = 0;
   for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++) {
      if (binding_has_immutable_samplers(&pCreateInfo->pBindings[i]))
         sampler_count += pCreateInfo->pBindings[i].descriptorCount;
   }

   VK_MULTIALLOC(ma);
   VK_MULTIALLOC_DECL(&ma, struct g4vk_descriptor_set_layout, layout, 1);
   VK_MULTIALLOC_DECL(&ma, struct g4vk_descriptor_set_binding_layout,
                      bindings, binding_count);
   VK_MULTIALLOC_DECL(&ma, struct g4vk_sampler *, samplers, sampler_count);

   if (!vk_descriptor_set_layout_multizalloc(&device->vk, &ma, pCreateInfo))
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   layout->binding_count = binding_count;
   layout->bindings = bindings;

   for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *b = &pCreateInfo->pBindings[i];
      struct g4vk_descriptor_set_binding_layout *bl = &bindings[b->binding];

      bl->type = b->descriptorType;
      bl->descriptor_count = b->descriptorCount;

      if (binding_has_immutable_samplers(b)) {
         bl->immutable_samplers = samplers;
         for (uint32_t s = 0; s < b->descriptorCount; s++)
            samplers[s] = g4vk_sampler_from_handle(b->pImmutableSamplers[s]);
         samplers += b->descriptorCount;
      }

      if (b->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
          b->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
         layout->vk.dynamic_descriptor_count += b->descriptorCount;
   }

   /* Slots in binding order, whatever order the bindings were given in;
    * dynamic buffers numbered in the same order (the order of
    * pDynamicOffsets in vkCmdBindDescriptorSets).
    */
   uint32_t dynamic_count = 0;
   for (uint32_t b = 0; b < binding_count; b++) {
      bindings[b].descriptor_index = layout->descriptor_count;
      layout->descriptor_count += bindings[b].descriptor_count;
      if (bindings[b].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
          bindings[b].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
         bindings[b].dynamic_index = dynamic_count;
         dynamic_count += bindings[b].descriptor_count;
      }
   }

   /* vk_descriptor_set_layout::blake3 is used by common pipeline caching. */
   struct mesa_blake3 ctx;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, &layout->vk.flags, sizeof(layout->vk.flags));
   for (uint32_t b = 0; b < binding_count; b++) {
      _mesa_blake3_update(&ctx, &bindings[b].type, sizeof(bindings[b].type));
      _mesa_blake3_update(&ctx, &bindings[b].descriptor_count,
                          sizeof(bindings[b].descriptor_count));
      const bool immutable = bindings[b].immutable_samplers != NULL;
      _mesa_blake3_update(&ctx, &immutable, sizeof(immutable));
   }
   _mesa_blake3_final(&ctx, layout->vk.blake3);

   *pSetLayout = g4vk_descriptor_set_layout_to_handle(layout);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetDescriptorSetLayoutSupport(VkDevice _device,
                                   const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                                   VkDescriptorSetLayoutSupport *pSupport)
{
   uint64_t total = 0;
   for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++)
      total += pCreateInfo->pBindings[i].descriptorCount;

   pSupport->supported = total <= G4VK_MAX_PER_SET_DESCRIPTORS;

   vk_foreach_struct(sType, ext, pSupport->pNext)
      vk_debug_ignored_stype(sType);
}

/* ------------------------------------------------------------------------
 * Pools and sets
 * ------------------------------------------------------------------------ */

/* g4vk_descriptor_set::serial: a value no set ever had, process-wide (a
 * set freed and another allocated at the same address must not compare
 * equal; sets of different devices never meet in one command buffer, so
 * one counter for all of them is enough).
 */
static uint64_t
descriptor_set_new_serial(void)
{
   static uint64_t serial;
   return p_atomic_inc_return(&serial);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateDescriptorPool(VkDevice _device,
                          const VkDescriptorPoolCreateInfo *pCreateInfo,
                          const VkAllocationCallbacks *pAllocator,
                          VkDescriptorPool *pDescriptorPool)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   struct g4vk_descriptor_pool *pool =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*pool),
                       VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (pool == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   pool->flags = pCreateInfo->flags;
   pool->max_sets = pCreateInfo->maxSets;
   for (uint32_t i = 0; i < pCreateInfo->poolSizeCount; i++)
      pool->max_descriptors += pCreateInfo->pPoolSizes[i].descriptorCount;
   list_inithead(&pool->sets);

   *pDescriptorPool = g4vk_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

static void
descriptor_set_free(struct g4vk_device *device,
                    struct g4vk_descriptor_set *set)
{
   struct g4vk_descriptor_pool *pool = set->pool;

   list_del(&set->pool_link);
   pool->set_count--;
   pool->descriptor_count -= set->descriptor_count;

   vk_descriptor_set_layout_unref(&device->vk, &set->layout->vk);
   vk_object_free(&device->vk, NULL, set);
}

static void
descriptor_pool_free_sets(struct g4vk_device *device,
                          struct g4vk_descriptor_pool *pool)
{
   list_for_each_entry_safe(struct g4vk_descriptor_set, set, &pool->sets,
                            pool_link)
      descriptor_set_free(device, set);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyDescriptorPool(VkDevice _device, VkDescriptorPool _pool,
                           const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_descriptor_pool, pool, _pool);

   if (pool == NULL)
      return;

   descriptor_pool_free_sets(device, pool);
   vk_object_free(&device->vk, pAllocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_ResetDescriptorPool(VkDevice _device, VkDescriptorPool _pool,
                         VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_descriptor_pool, pool, _pool);

   descriptor_pool_free_sets(device, pool);
   return VK_SUCCESS;
}

static VkResult
descriptor_set_create(struct g4vk_device *device,
                      struct g4vk_descriptor_pool *pool,
                      struct g4vk_descriptor_set_layout *layout,
                      struct g4vk_descriptor_set **set_out)
{
   if (pool->set_count >= pool->max_sets ||
       pool->descriptor_count + layout->descriptor_count > pool->max_descriptors)
      return VK_ERROR_OUT_OF_POOL_MEMORY;

   /* Allocated from the device: sets are owned by the pool, and
    * vkAllocateDescriptorSets takes no allocator.
    */
   struct g4vk_descriptor_set *set =
      vk_object_zalloc(&device->vk, NULL,
                       sizeof(*set) + layout->descriptor_count *
                                      sizeof(struct g4vk_descriptor),
                       VK_OBJECT_TYPE_DESCRIPTOR_SET);
   if (set == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   vk_descriptor_set_layout_ref(&layout->vk);
   set->layout = layout;
   set->pool = pool;
   set->descriptor_count = layout->descriptor_count;
   set->serial = descriptor_set_new_serial();

   for (uint32_t b = 0; b < layout->binding_count; b++) {
      const struct g4vk_descriptor_set_binding_layout *bl = &layout->bindings[b];
      for (uint32_t i = 0; i < bl->descriptor_count; i++) {
         struct g4vk_descriptor *d = &set->descriptors[bl->descriptor_index + i];
         d->type = bl->type;
         if (bl->immutable_samplers)
            d->image.sampler = bl->immutable_samplers[i];
      }
   }

   list_addtail(&set->pool_link, &pool->sets);
   pool->set_count++;
   pool->descriptor_count += layout->descriptor_count;

   *set_out = set;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_AllocateDescriptorSets(VkDevice _device,
                            const VkDescriptorSetAllocateInfo *pAllocateInfo,
                            VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_descriptor_pool, pool, pAllocateInfo->descriptorPool);
   VkResult result = VK_SUCCESS;
   uint32_t i;

   for (i = 0; i < pAllocateInfo->descriptorSetCount; i++) {
      VK_FROM_HANDLE(g4vk_descriptor_set_layout, layout,
                     pAllocateInfo->pSetLayouts[i]);
      struct g4vk_descriptor_set *set = NULL;
      result = descriptor_set_create(device, pool, layout, &set);
      if (result != VK_SUCCESS)
         break;
      pDescriptorSets[i] = g4vk_descriptor_set_to_handle(set);
   }

   if (result != VK_SUCCESS) {
      for (uint32_t j = 0; j < i; j++)
         descriptor_set_free(device,
                             g4vk_descriptor_set_from_handle(pDescriptorSets[j]));
      for (uint32_t j = 0; j < pAllocateInfo->descriptorSetCount; j++)
         pDescriptorSets[j] = VK_NULL_HANDLE;
   }
   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_FreeDescriptorSets(VkDevice _device, VkDescriptorPool descriptorPool,
                        uint32_t descriptorSetCount,
                        const VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   for (uint32_t i = 0; i < descriptorSetCount; i++) {
      VK_FROM_HANDLE(g4vk_descriptor_set, set, pDescriptorSets[i]);
      if (set != NULL)
         descriptor_set_free(device, set);
   }
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Updates
 * ------------------------------------------------------------------------ */

/* Slot for array element @element of @binding.  Updates that run past the
 * end of a binding continue in the next bindings ("consecutive binding
 * updates"), skipping empty ones.
 */
static struct g4vk_descriptor *
descriptor_slot(struct g4vk_descriptor_set *set, uint32_t binding,
                uint32_t element,
                const struct g4vk_descriptor_set_binding_layout **bl_out)
{
   const struct g4vk_descriptor_set_layout *layout = set->layout;

   while (binding < layout->binding_count &&
          element >= layout->bindings[binding].descriptor_count) {
      element -= layout->bindings[binding].descriptor_count;
      binding++;
   }
   assert(binding < layout->binding_count);

   if (bl_out != NULL)
      *bl_out = &layout->bindings[binding];
   return &set->descriptors[layout->bindings[binding].descriptor_index +
                            element];
}

static void
write_image(struct g4vk_descriptor *d,
            const struct g4vk_descriptor_set_binding_layout *bl,
            const VkDescriptorImageInfo *info)
{
   if (d->type != VK_DESCRIPTOR_TYPE_SAMPLER)
      d->image.image_view = g4vk_image_view_from_handle(info->imageView);
   d->image.layout = info->imageLayout;

   /* With immutable samplers the sampler in the write is ignored. */
   if ((d->type == VK_DESCRIPTOR_TYPE_SAMPLER ||
        d->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) &&
       bl->immutable_samplers == NULL)
      d->image.sampler = g4vk_sampler_from_handle(info->sampler);
}

static void
write_descriptor(struct g4vk_descriptor *d,
                 const struct g4vk_descriptor_set_binding_layout *bl,
                 VkDescriptorType type,
                 const VkDescriptorImageInfo *image,
                 const VkDescriptorBufferInfo *buffer,
                 const VkBufferView *texel)
{
   assert(d->type == type);

   switch (type) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      write_image(d, bl, image);
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      d->buffer.buffer = g4vk_buffer_from_handle(buffer->buffer);
      d->buffer.offset = buffer->offset;
      d->buffer.range = buffer->range;
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      d->buffer_view = g4vk_buffer_view_from_handle(*texel);
      break;

   default:
      UNREACHABLE("descriptor type not advertised");
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_UpdateDescriptorSets(VkDevice _device,
                          uint32_t descriptorWriteCount,
                          const VkWriteDescriptorSet *pDescriptorWrites,
                          uint32_t descriptorCopyCount,
                          const VkCopyDescriptorSet *pDescriptorCopies)
{
   /* Every write and copy gives the destination set a new serial: draws
    * recorded later see different contents (genX_draw_bindings.c).  A set
    * bound in a command buffer that is recording may not be updated (the
    * command buffer becomes invalid), but the serial makes such an update
    * behave as without the binding cache anyway.
    */
   for (uint32_t w = 0; w < descriptorWriteCount; w++) {
      const VkWriteDescriptorSet *write = &pDescriptorWrites[w];
      VK_FROM_HANDLE(g4vk_descriptor_set, set, write->dstSet);
      set->serial = descriptor_set_new_serial();

      for (uint32_t i = 0; i < write->descriptorCount; i++) {
         const struct g4vk_descriptor_set_binding_layout *bl;
         struct g4vk_descriptor *d =
            descriptor_slot(set, write->dstBinding, write->dstArrayElement + i,
                            &bl);
         write_descriptor(d, bl, write->descriptorType,
                          write->pImageInfo ? &write->pImageInfo[i] : NULL,
                          write->pBufferInfo ? &write->pBufferInfo[i] : NULL,
                          write->pTexelBufferView ?
                          &write->pTexelBufferView[i] : NULL);
      }
   }

   for (uint32_t c = 0; c < descriptorCopyCount; c++) {
      const VkCopyDescriptorSet *copy = &pDescriptorCopies[c];
      VK_FROM_HANDLE(g4vk_descriptor_set, src, copy->srcSet);
      VK_FROM_HANDLE(g4vk_descriptor_set, dst, copy->dstSet);
      dst->serial = descriptor_set_new_serial();

      for (uint32_t i = 0; i < copy->descriptorCount; i++) {
         const struct g4vk_descriptor *s =
            descriptor_slot(src, copy->srcBinding, copy->srcArrayElement + i,
                            NULL);
         struct g4vk_descriptor *d =
            descriptor_slot(dst, copy->dstBinding, copy->dstArrayElement + i,
                            NULL);
         *d = *s;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_UpdateDescriptorSetWithTemplate(VkDevice _device,
                                     VkDescriptorSet descriptorSet,
                                     VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                     const void *pData)
{
   VK_FROM_HANDLE(g4vk_descriptor_set, set, descriptorSet);
   VK_FROM_HANDLE(vk_descriptor_update_template, template,
                  descriptorUpdateTemplate);
   set->serial = descriptor_set_new_serial();

   for (uint32_t e = 0; e < template->entry_count; e++) {
      const struct vk_descriptor_template_entry *entry = &template->entries[e];

      for (uint32_t i = 0; i < entry->array_count; i++) {
         const void *src = (const char *)pData + entry->offset +
                           i * entry->stride;
         const struct g4vk_descriptor_set_binding_layout *bl;
         struct g4vk_descriptor *d =
            descriptor_slot(set, entry->binding, entry->array_element + i, &bl);
         write_descriptor(d, bl, entry->type, src, src, src);
      }
   }
}
