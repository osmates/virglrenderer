/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_QUERY_POOL_H
#define VKR_QUERY_POOL_H

#include "vkr_common.h"

struct vkr_query_pool {
   struct vkr_object base;

   VkQueryType type;
   uint32_t query_count;
   uint32_t values_per_query;
};
VKR_DEFINE_OBJECT_CAST(query_pool, VK_OBJECT_TYPE_QUERY_POOL, VkQueryPool)

static inline bool
vkr_queries_fit(VkQueryPool handle, uint32_t first, uint32_t count)
{
   const struct vkr_query_pool *pool = vkr_query_pool_from_handle(handle);
   return pool && vkr_range_fits(first, count, pool->query_count);
}

static inline bool
vkr_timestamp_fits(VkQueryPool handle, uint32_t query)
{
   return vkr_queries_fit(handle, query, 1) &&
          vkr_query_pool_from_handle(handle)->type == VK_QUERY_TYPE_TIMESTAMP;
}

static inline bool
vkr_begun_query_fits(VkQueryPool handle, uint32_t query)
{
   return vkr_queries_fit(handle, query, 1) &&
          vkr_query_pool_from_handle(handle)->type != VK_QUERY_TYPE_TIMESTAMP;
}

void
vkr_context_init_query_pool_dispatch(struct vkr_context *ctx);

#endif /* VKR_QUERY_POOL_H */
