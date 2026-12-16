/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_PIPELINE_H
#define VKR_PIPELINE_H

#include "vkr_common.h"

#include "vkr_descriptor_set.h"

/* what Mesa's drivers have room for, above the number of stages they offer */
#define VKR_MAX_PUSH_CONSTANT_RANGES 13

struct vkr_shader_module {
   struct vkr_object base;
};
VKR_DEFINE_OBJECT_CAST(shader_module, VK_OBJECT_TYPE_SHADER_MODULE, VkShaderModule)

struct vkr_pipeline_layout {
   struct vkr_object base;

   /* NULL at a set without a layout */
   struct vkr_descriptor_layout **sets;
   uint32_t set_count;
};
VKR_DEFINE_OBJECT_CAST(pipeline_layout, VK_OBJECT_TYPE_PIPELINE_LAYOUT, VkPipelineLayout)

struct vkr_pipeline_cache {
   struct vkr_object base;
};
VKR_DEFINE_OBJECT_CAST(pipeline_cache, VK_OBJECT_TYPE_PIPELINE_CACHE, VkPipelineCache)

struct vkr_pipeline {
   struct vkr_object base;

   bool graphics_library;
   VkShaderStageFlags stages;
};
VKR_DEFINE_OBJECT_CAST(pipeline, VK_OBJECT_TYPE_PIPELINE, VkPipeline)

static inline void
vkr_pipeline_layout_release(struct vkr_pipeline_layout *layout)
{
   for (uint32_t i = 0; i < layout->set_count; i++)
      vkr_descriptor_layout_unref(layout->sets[i]);
   free(layout->sets);
}

void
vkr_context_init_shader_module_dispatch(struct vkr_context *ctx);

void
vkr_context_init_pipeline_layout_dispatch(struct vkr_context *ctx);

void
vkr_context_init_pipeline_cache_dispatch(struct vkr_context *ctx);

void
vkr_context_init_pipeline_dispatch(struct vkr_context *ctx);

/* From VKR_PIPELINE_CACHE_KEY, 64 hex digits; without it caches start empty. */
void
vkr_pipeline_cache_init_key(void);

size_t
vkr_pipeline_cache_check(const void *data, size_t size);

#endif /* VKR_PIPELINE_H */
