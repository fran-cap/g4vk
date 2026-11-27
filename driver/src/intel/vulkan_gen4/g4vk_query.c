/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Occlusion queries, as crocus does them on Gen4/5 (crocus_query.c): a
 * PIPE_CONTROL with the PS_DEPTH_COUNT post-sync write (and a depth stall)
 * at vkCmdBeginQuery and at vkCmdEndQuery, the result being the
 * difference; a PIPE_CONTROL immediate write then marks the query
 * available.  While a query is active the draws enable the WM and CC
 * statistics and the FS key's stats_wm (genX_draw.c; the windower
 * workaround of docs/research/07 B3).  Each query is a 32-byte slot
 * { u64 begin, u64 end, u64 available, u64 pad } of the pool's BO.
 *
 * Timestamp queries: vkCmdWriteTimestamp is a PIPE_CONTROL with the
 * TIMESTAMP post-sync write into the slot's second word, then the
 * availability write.  On the G4X (DevCTG) bits 63:20 of the register
 * count quarter nanoseconds and bits 19:0 are zero (PRM G45 Vol. 1a
 * 8.16.11; i915 g4x_read_clock_frequency), so the result is the register
 * shifted right by 20: timestampValidBits 44, timestampPeriod 0.25.
 *
 * vkCmdCopyQueryPoolResults is a CPU job: it runs once everything recorded
 * before it has executed.  Pipeline statistics queries are not offered
 * (pipelineStatisticsQuery off): their pools are objects only and their
 * commands are refused.
 */

#include "g4vk_private.h"

#include "common/intel_gem.h"
#include "drm-uapi/i915_drm.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "vk_query_pool.h"

/* 64-bit, so that slot offsets and sizes are computed without wrapping. */
#define QUERY_SLOT_SIZE ((uint64_t)32)

/* Larger pools are refused: 32 MiB of slots, far beyond any real use, and
 * every slot offset fits the 32-bit offsets of the PIPE_CONTROL writes.
 */
#define MAX_QUERY_COUNT (1u << 20)

static uint64_t *
query_slot(const struct g4vk_query_pool *pool, uint32_t query)
{
   return (uint64_t *)((uint8_t *)pool->bo->map + query * QUERY_SLOT_SIZE);
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateQueryPool(VkDevice _device,
                     const VkQueryPoolCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkQueryPool *pQueryPool)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   if (pCreateInfo->queryCount > MAX_QUERY_COUNT) {
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "g4vk: query pool of %u queries exceeds the limit "
                       "of %u", pCreateInfo->queryCount, MAX_QUERY_COUNT);
   }

   struct g4vk_query_pool *pool =
      vk_query_pool_create(&device->vk, pCreateInfo, pAllocator, sizeof(*pool));
   if (pool == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   if (pCreateInfo->queryType == VK_QUERY_TYPE_OCCLUSION ||
       pCreateInfo->queryType == VK_QUERY_TYPE_TIMESTAMP) {
      VkResult result =
         g4vk_bo_create(device, (uint64_t)pCreateInfo->queryCount *
                                QUERY_SLOT_SIZE, &pool->bo);
      if (result == VK_SUCCESS)
         result = g4vk_bo_map(device, pool->bo);
      if (result != VK_SUCCESS) {
         g4vk_bo_unref(device, pool->bo);
         vk_query_pool_destroy(&device->vk, pAllocator, &pool->vk);
         return vk_error(device, result);
      }
      /* Not available until reset and written. */
      memset(pool->bo->map, 0, pCreateInfo->queryCount * QUERY_SLOT_SIZE);
   }

   *pQueryPool = g4vk_query_pool_to_handle(pool);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyQueryPool(VkDevice _device, VkQueryPool _pool,
                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_query_pool, pool, _pool);

   if (pool == NULL)
      return;

   g4vk_bo_unref(device, pool->bo);
   vk_query_pool_destroy(&device->vk, pAllocator, &pool->vk);
}

static bool
cmd_check_pool(struct g4vk_cmd_buffer *cmd, const struct g4vk_query_pool *pool)
{
   if (pool->bo != NULL)
      return true;
   mesa_loge("g4vk: pipeline statistics queries are not implemented");
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
   return false;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                       uint32_t firstQuery, uint32_t queryCount)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   if (!cmd_check_pool(cmd, pool))
      return;
   for (uint32_t q = firstQuery; q < firstQuery + queryCount; q++) {
      gfx45_cmd_buffer_query_write(cmd, pool->bo, q * QUERY_SLOT_SIZE + 16,
                                   false, 0);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_ResetQueryPool(VkDevice _device, VkQueryPool queryPool,
                    uint32_t firstQuery, uint32_t queryCount)
{
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   if (pool->bo == NULL)
      return;
   /* The queries are not in use by the GPU (valid usage). */
   memset(query_slot(pool, firstQuery), 0, queryCount * QUERY_SLOT_SIZE);
#if defined(__i386__) || defined(__x86_64__)
   __builtin_ia32_sfence();
#endif
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdBeginQueryIndexedEXT(VkCommandBuffer commandBuffer,
                             VkQueryPool queryPool, uint32_t query,
                             VkQueryControlFlags flags, uint32_t index)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   if (!cmd_check_pool(cmd, pool))
      return;
   /* PS_DEPTH_COUNT counts exactly: PRECISE needs nothing more. */
   gfx45_cmd_buffer_query_write(cmd, pool->bo, query * QUERY_SLOT_SIZE,
                                true, 0);
   /* Statistics on: the draws' WM/CC state and FS key (genX_draw.c). */
   if (cmd->state.occlusion_active++ == 0)
      cmd->state.dirty |= G4VK_DIRTY_STATS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer,
                           VkQueryPool queryPool, uint32_t query,
                           uint32_t index)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   if (!cmd_check_pool(cmd, pool))
      return;
   assert(cmd->state.occlusion_active > 0);
   if (--cmd->state.occlusion_active == 0)
      cmd->state.dirty |= G4VK_DIRTY_STATS;
   gfx45_cmd_buffer_query_write(cmd, pool->bo, query * QUERY_SLOT_SIZE + 8,
                                true, 0);
   gfx45_cmd_buffer_query_write(cmd, pool->bo, query * QUERY_SLOT_SIZE + 16,
                                false, 1);
   /* Multiview: the query uses one index per view; the views are replayed
    * inside the first one, so the others count zero.
    */
   const uint32_t views = util_bitcount(cmd->state.rendering.view_mask);
   for (uint32_t v = 1; v < views && query + v < pool->vk.query_count; v++) {
      const uint32_t base = (query + v) * QUERY_SLOT_SIZE;
      gfx45_cmd_buffer_query_write(cmd, pool->bo, base, false, 0);
      gfx45_cmd_buffer_query_write(cmd, pool->bo, base + 8, false, 0);
      gfx45_cmd_buffer_query_write(cmd, pool->bo, base + 16, false, 1);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdWriteTimestamp2(VkCommandBuffer commandBuffer,
                        VkPipelineStageFlags2 stage, VkQueryPool queryPool,
                        uint32_t query)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   if (!cmd_check_pool(cmd, pool))
      return;
   /* TOP_OF_PIPE may latch at once; every later stage waits for the work
    * recorded before it, BLT copies included.
    */
   const bool flush = (stage & ~VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT) != 0;
   const uint32_t base = query * QUERY_SLOT_SIZE;
   gfx45_cmd_buffer_query_timestamp(cmd, pool->bo, base + 8, flush);
   gfx45_cmd_buffer_query_write(cmd, pool->bo, base + 16, false, 1);
   /* Multiview: one query per view of the subpass; the first holds the
    * timestamp and the others zero (the first of the two behaviours the
    * spec allows for vkCmdWriteTimestamp in a multiview render pass).
    */
   const uint32_t views = util_bitcount(cmd->state.rendering.view_mask);
   for (uint32_t v = 1; v < views && query + v < pool->vk.query_count; v++) {
      const uint32_t b = (query + v) * QUERY_SLOT_SIZE;
      gfx45_cmd_buffer_query_write(cmd, pool->bo, b + 8, false, 0);
      gfx45_cmd_buffer_query_write(cmd, pool->bo, b + 16, false, 1);
   }
}

/* Writes query @q's result (and availability) at @dst per @flags.
 * Returns whether it was available.
 */
static bool
write_result(const struct g4vk_query_pool *pool, uint32_t q, void *dst,
             VkQueryResultFlags flags)
{
   const uint64_t *slot = query_slot(pool, q);
   const bool available = slot[2] != 0;
   const uint64_t value = pool->vk.query_type == VK_QUERY_TYPE_TIMESTAMP ?
                          slot[1] >> 20 : slot[1] - slot[0];
   const bool write = available || (flags & VK_QUERY_RESULT_PARTIAL_BIT);
   if (flags & VK_QUERY_RESULT_64_BIT) {
      uint64_t *d = dst;
      if (write)
         d[0] = available ? value : 0;
      if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)
         d[1] = available;
   } else {
      uint32_t *d = dst;
      if (write)
         d[0] = available ? (uint32_t)value : 0;
      if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)
         d[1] = available;
   }
   return available;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_GetQueryPoolResults(VkDevice _device, VkQueryPool queryPool,
                         uint32_t firstQuery, uint32_t queryCount,
                         size_t dataSize, void *pData, VkDeviceSize stride,
                         VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);

   if (vk_device_is_lost(&device->vk))
      return VK_ERROR_DEVICE_LOST;
   if (pool->bo == NULL)
      return vk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);

   VkResult status = VK_SUCCESS;
   for (uint32_t i = 0; i < queryCount; i++) {
      const uint32_t q = firstQuery + i;
      if (flags & VK_QUERY_RESULT_WAIT_BIT) {
         /* The availability write is the last command touching the slot;
          * wait for the BO, then poll in case the query's command buffer
          * has not been submitted yet.  A query that stays unavailable
          * while the GPU no longer uses the pool for 10 s was never issued
          * (or the GPU executes nothing, as under the noop shim): the spec
          * allows VK_ERROR_DEVICE_LOST for a wait that cannot end.
          */
         int64_t idle_since = 0;
         while (!p_atomic_read(&query_slot(pool, q)[2])) {
            struct drm_i915_gem_wait wait = {
               .bo_handle = pool->bo->gem_handle,
               .timeout_ns = 100000000,
            };
            const bool idle =
               intel_ioctl(device->fd, DRM_IOCTL_I915_GEM_WAIT, &wait) == 0;
            if (vk_device_is_lost(&device->vk))
               return VK_ERROR_DEVICE_LOST;
            if (p_atomic_read(&query_slot(pool, q)[2]))
               break;
            const int64_t now = os_time_get_nano();
            if (!idle) {
               idle_since = 0;
            } else if (idle_since == 0) {
               idle_since = now;
            } else if (now - idle_since > 10ll * 1000 * 1000 * 1000) {
               return vk_device_set_lost(&device->vk,
                                         "query %u never became available",
                                         q);
            }
            os_time_sleep(1000);
         }
      }
      if (!write_result(pool, q, (uint8_t *)pData + i * stride, flags))
         status = VK_NOT_READY;
   }
   return status;
}

struct copy_job {
   struct g4vk_query_pool *pool;
   struct g4vk_bo *pool_bo, *dst_bo;
   uint64_t dst_offset, stride;
   uint32_t first, count;
   VkQueryResultFlags flags;
};

static VkResult
copy_job_execute(struct g4vk_device *device, void *data)
{
   const struct copy_job *job = data;
   /* Everything recorded before ran to completion: a query ended there is
    * available (WAIT is satisfied).
    */
   for (uint32_t i = 0; i < job->count; i++) {
      write_result(job->pool, job->first + i,
                   (uint8_t *)job->dst_bo->map + job->dst_offset +
                   i * job->stride, job->flags);
   }
#if defined(__i386__) || defined(__x86_64__)
   __builtin_ia32_sfence();
#endif
   return VK_SUCCESS;
}

static void
copy_job_destroy(struct g4vk_device *device, void *data)
{
   struct copy_job *job = data;
   g4vk_bo_unref(device, job->pool_bo);
   g4vk_bo_unref(device, job->dst_bo);
   free(job);
}

VKAPI_ATTR void VKAPI_CALL
g4vk_CmdCopyQueryPoolResults(VkCommandBuffer commandBuffer,
                             VkQueryPool queryPool, uint32_t firstQuery,
                             uint32_t queryCount, VkBuffer dstBuffer,
                             VkDeviceSize dstOffset, VkDeviceSize stride,
                             VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(g4vk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(g4vk_query_pool, pool, queryPool);
   VK_FROM_HANDLE(g4vk_buffer, dst, dstBuffer);
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);

   if (vk_command_buffer_has_error(&cmd->vk) || !cmd_check_pool(cmd, pool))
      return;
   if (dst->bo == NULL) {
      g4vk_cmd_invalid(cmd);
      return;
   }
   VkResult result = g4vk_bo_map(device, dst->bo);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }
   struct copy_job *job = calloc(1, sizeof(*job));
   if (job == NULL) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   *job = (struct copy_job) {
      .pool = pool,
      .pool_bo = g4vk_bo_ref(pool->bo),
      .dst_bo = g4vk_bo_ref(dst->bo),
      .dst_offset = dst->offset + dstOffset,
      .stride = stride,
      .first = firstQuery,
      .count = queryCount,
      .flags = flags,
   };
   const struct g4vk_cpu_job cpu_job = {
      .execute = copy_job_execute,
      .destroy = copy_job_destroy,
      .data = job,
   };
   g4vk_cmd_buffer_add_cpu_job(cmd, &cpu_job);
}
