/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_query_pool.h"

#include "vkr_physical_device.h"
#include "vkr_query_pool_gen.h"

/* Drivers size a pool in 32 bits, at up to 24 bytes a query. */
#define VKR_MAX_QUERIES (1u << 27)

static bool
vkr_query_type_is_offered(const struct vkr_physical_device *physical_dev,
                          VkQueryType type)
{
   switch (type) {
   case VK_QUERY_TYPE_OCCLUSION:
   case VK_QUERY_TYPE_TIMESTAMP:
      return true;
   case VK_QUERY_TYPE_PIPELINE_STATISTICS:
      return physical_dev->has_pipeline_statistics;
   default:
      return vkr_physical_device_offers_enum(physical_dev, type);
   }
}

static uint32_t
vkr_query_pool_values_per_query(const VkQueryPoolCreateInfo *info)
{
   switch (info->queryType) {
   case VK_QUERY_TYPE_PIPELINE_STATISTICS:
      return util_bitcount(info->pipelineStatistics);
   case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT:
      return 2;
   default:
      return 1;
   }
}

static bool
vkr_query_results_fit(const struct vn_command_vkGetQueryPoolResults *args)
{
   if (!vkr_queries_fit(args->queryPool, args->firstQuery, args->queryCount))
      return false;
   if (!args->queryCount)
      return true;

   const struct vkr_query_pool *pool = vkr_query_pool_from_handle(args->queryPool);
   uint32_t values = pool->values_per_query;
   if (args->flags &
       (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR))
      values++;

   const size_t size = (size_t)values * (args->flags & VK_QUERY_RESULT_64_BIT ? 8 : 4);
   if (!args->pData || args->dataSize < size)
      return false;
   return args->queryCount == 1 ||
          args->stride <= (args->dataSize - size) / (args->queryCount - 1);
}

static void
vkr_dispatch_vkCreateQueryPool(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkCreateQueryPool *args)
{
   const struct vkr_device *dev = vkr_device_from_handle(args->device);
   const VkQueryPoolCreateInfo *info = args->pCreateInfo;

   if (!vkr_query_type_is_offered(dev->physical_device, info->queryType)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }
   if (info->queryCount > VKR_MAX_QUERIES) {
      args->ret = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      return;
   }

   struct vkr_query_pool *pool = vkr_query_pool_create_and_add(dispatch->data, args);
   if (!pool)
      return;

   pool->type = info->queryType;
   pool->values_per_query = vkr_query_pool_values_per_query(info);
   pool->query_count = info->queryCount;
}

static void
vkr_dispatch_vkDestroyQueryPool(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkDestroyQueryPool *args)
{
   vkr_query_pool_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetQueryPoolResults(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkGetQueryPoolResults *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_query_results_fit(args)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkGetQueryPoolResults_args_handle(args);
   args->ret = vk->GetQueryPoolResults(args->device, args->queryPool, args->firstQuery,
                                       args->queryCount, args->dataSize, args->pData,
                                       args->stride, args->flags);
}

static void
vkr_dispatch_vkResetQueryPool(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkResetQueryPool *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_queries_fit(args->queryPool, args->firstQuery, args->queryCount)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkResetQueryPool_args_handle(args);
   vk->ResetQueryPool(args->device, args->queryPool, args->firstQuery, args->queryCount);
}

void
vkr_context_init_query_pool_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateQueryPool = vkr_dispatch_vkCreateQueryPool;
   dispatch->dispatch_vkDestroyQueryPool = vkr_dispatch_vkDestroyQueryPool;
   dispatch->dispatch_vkGetQueryPoolResults = vkr_dispatch_vkGetQueryPoolResults;
   dispatch->dispatch_vkResetQueryPool = vkr_dispatch_vkResetQueryPool;
}
