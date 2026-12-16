/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_pipeline.h"

#ifdef __APPLE__
#include <CommonCrypto/CommonHMAC.h>
#endif

#include "vkr_physical_device.h"
#include "vkr_pipeline_gen.h"
#include "vkr_render_pass.h"

/* A pipeline cache a program saved comes back to the driver only with the
 * signature it left with, made with a key of the machine's, as drivers trust it
 * as their own serialized shaders. */
#define VKR_PIPELINE_CACHE_SIGNATURE_SIZE 32

static struct {
   bool keyed;
   uint8_t key[32];
} vkr_pipeline_cache_key;

static int
vkr_hex_digit(char c)
{
   if (c >= '0' && c <= '9')
      return c - '0';
   if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
   if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
   return -1;
}

void
vkr_pipeline_cache_init_key(void)
{
   const char *hex = getenv("VKR_PIPELINE_CACHE_KEY");
   if (!hex)
      return;

   bool keyed = strlen(hex) == 2 * sizeof(vkr_pipeline_cache_key.key);
   for (size_t i = 0; keyed && i < sizeof(vkr_pipeline_cache_key.key); i++) {
      const int high = vkr_hex_digit(hex[2 * i]);
      const int low = vkr_hex_digit(hex[2 * i + 1]);
      keyed = high >= 0 && low >= 0;
      vkr_pipeline_cache_key.key[i] = (uint8_t)(high << 4 | low);
   }
#ifndef __APPLE__
   keyed = false;
#endif
   vkr_pipeline_cache_key.keyed = keyed;
   unsetenv("VKR_PIPELINE_CACHE_KEY");
}

static void
vkr_pipeline_cache_sign(const void *data,
                        size_t size,
                        uint8_t signature[static VKR_PIPELINE_CACHE_SIGNATURE_SIZE])
{
#ifdef __APPLE__
   CCHmac(kCCHmacAlgSHA256, vkr_pipeline_cache_key.key, sizeof(vkr_pipeline_cache_key.key),
          data, size, signature);
#else
   (void)data;
   (void)size;
   memset(signature, 0, VKR_PIPELINE_CACHE_SIGNATURE_SIZE);
#endif
}

/* The size of the driver's data in a signed cache, 0 if it isn't. */
size_t
vkr_pipeline_cache_check(const void *data, size_t size)
{
   if (!vkr_pipeline_cache_key.keyed || !data || size <= VKR_PIPELINE_CACHE_SIGNATURE_SIZE)
      return 0;

   const size_t driver_size = size - VKR_PIPELINE_CACHE_SIGNATURE_SIZE;
   uint8_t signature[VKR_PIPELINE_CACHE_SIGNATURE_SIZE];
   vkr_pipeline_cache_sign(data, driver_size, signature);
   const uint8_t *given = (const uint8_t *)data + driver_size;
   uint8_t difference = 0;
   for (size_t i = 0; i < sizeof(signature); i++)
      difference |= signature[i] ^ given[i];
   return difference ? 0 : driver_size;
}

static bool
vkr_push_constant_ranges_fit(const VkPipelineLayoutCreateInfo *info)
{
   VkShaderStageFlags stages = 0;

   /* No stage may be in two ranges, which bounds how many a driver keeps. */
   for (uint32_t i = 0; i < info->pushConstantRangeCount; i++) {
      const VkShaderStageFlags range_stages = info->pPushConstantRanges[i].stageFlags;
      if (!range_stages || (stages & range_stages))
         return false;
      stages |= range_stages;
   }
   return info->pushConstantRangeCount <= VKR_MAX_PUSH_CONSTANT_RANGES;
}

static bool
vkr_specialization_fits(const VkSpecializationInfo *info)
{
   for (uint32_t i = 0; info && i < info->mapEntryCount; i++) {
      const VkSpecializationMapEntry *entry = &info->pMapEntries[i];
      if (!vkr_range_fits(entry->offset, entry->size, info->dataSize))
         return false;
   }
   return true;
}

static bool
vkr_vertex_input_fits(const VkPhysicalDeviceLimits *limits,
                      const VkPipelineVertexInputStateCreateInfo *info)
{
   for (uint32_t i = 0; i < info->vertexBindingDescriptionCount; i++) {
      if (info->pVertexBindingDescriptions[i].binding >= limits->maxVertexInputBindings)
         return false;
   }
   for (uint32_t i = 0; i < info->vertexAttributeDescriptionCount; i++) {
      const VkVertexInputAttributeDescription *desc =
         &info->pVertexAttributeDescriptions[i];
      if (desc->location >= limits->maxVertexInputAttributes ||
          desc->binding >= limits->maxVertexInputBindings)
         return false;
   }

   const VkPipelineVertexInputDivisorStateCreateInfo *divisors = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO);
   for (uint32_t i = 0; divisors && i < divisors->vertexBindingDivisorCount; i++) {
      if (divisors->pVertexBindingDivisors[i].binding >= limits->maxVertexInputBindings)
         return false;
   }
   return true;
}

static bool
vkr_blend_state_is_dynamic(const VkPipelineDynamicStateCreateInfo *info)
{
   bool enable = false;
   bool equation = false;
   bool mask = false;

   for (uint32_t i = 0; info && i < info->dynamicStateCount; i++) {
      enable |= info->pDynamicStates[i] == VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
      equation |= info->pDynamicStates[i] == VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
      mask |= info->pDynamicStates[i] == VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
   }
   return enable && equation && mask;
}

static bool
vkr_graphics_pipeline_is_library(const VkGraphicsPipelineCreateInfo *info)
{
   const VkPipelineCreateFlags2CreateInfo *flags_info =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO);
   const VkPipelineCreateFlags2 flags = flags_info ? flags_info->flags : info->flags;
   return flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR;
}

/* its own and those of its libraries */
static VkShaderStageFlags
vkr_graphics_pipeline_stages(const VkGraphicsPipelineCreateInfo *info)
{
   VkShaderStageFlags stages = 0;
   for (uint32_t i = 0; i < info->stageCount; i++)
      stages |= info->pStages[i].stage;

   const VkPipelineLibraryCreateInfoKHR *libraries =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   for (uint32_t i = 0; libraries && i < libraries->libraryCount; i++)
      stages |= vkr_pipeline_from_handle(libraries->pLibraries[i])->stages;

   return stages;
}

static bool
vkr_graphics_pipeline_info_fits(const struct vkr_physical_device *physical_dev,
                                const VkGraphicsPipelineCreateInfo *info)
{
   const VkPhysicalDeviceLimits *limits = &physical_dev->properties.limits;
   const VkShaderStageFlags graphics_stages = VK_SHADER_STAGE_ALL_GRAPHICS |
                                              VK_SHADER_STAGE_TASK_BIT_EXT |
                                              VK_SHADER_STAGE_MESH_BIT_EXT;

   if (info->stageCount && !info->pStages)
      return false;

   VkShaderStageFlags stages = 0;
   for (uint32_t i = 0; i < info->stageCount; i++) {
      const VkShaderStageFlags stage = info->pStages[i].stage;
      if (util_bitcount(stage) != 1 || !(stage & graphics_stages) || (stages & stage) ||
          !vkr_specialization_fits(info->pStages[i].pSpecializationInfo))
         return false;
      stages |= stage;
   }

   if (info->pVertexInputState && !vkr_vertex_input_fits(limits, info->pVertexInputState))
      return false;

   if (info->pViewportState &&
       (info->pViewportState->viewportCount > limits->maxViewports ||
        info->pViewportState->scissorCount > limits->maxViewports))
      return false;

   if (info->pMultisampleState) {
      VkPipelineSampleLocationsStateCreateInfoEXT *locations = vkr_find_struct(
         info->pMultisampleState->pNext,
         VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT);
      if (locations && !locations->sampleLocationsInfo.sampleLocationsCount) {
         /* drivers count the locations from these two */
         locations->sampleLocationsInfo.sampleLocationsPerPixel = 0;
         locations->sampleLocationsInfo.sampleLocationGridSize = (VkExtent2D){ 0 };
      } else if (locations && !vkr_sample_locations_fit(
                                 physical_dev, &locations->sampleLocationsInfo)) {
         return false;
      }
   }

   const VkPipelineColorBlendStateCreateInfo *blend = info->pColorBlendState;
   if (blend && blend->attachmentCount > limits->maxColorAttachments) {
      if (!vkr_blend_state_is_dynamic(info->pDynamicState))
         return false;
      /* the count is ignored then, but drivers may still copy that many */
      ((VkPipelineColorBlendStateCreateInfo *)blend)->attachmentCount =
         limits->maxColorAttachments;
   }

   const struct vkr_render_pass *pass = vkr_render_pass_from_handle(info->renderPass);
   if (pass && info->subpass >= pass->subpass_count)
      return false;

   const VkPipelineLibraryCreateInfoKHR *libraries =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   for (uint32_t i = 0; libraries && i < libraries->libraryCount; i++) {
      const struct vkr_pipeline *library =
         vkr_pipeline_from_handle(libraries->pLibraries[i]);
      if (!library || !library->graphics_library)
         return false;
   }

   /* drivers have room for the stages of one kind of pipeline */
   const VkShaderStageFlags mesh_stages =
      VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
   const VkShaderStageFlags all_stages = vkr_graphics_pipeline_stages(info);
   if ((all_stages & mesh_stages) &&
       (!physical_dev->EXT_mesh_shader ||
        (all_stages & ~(mesh_stages | VK_SHADER_STAGE_FRAGMENT_BIT))))
      return false;

   /* the driver writes one for every stage */
   const VkPipelineCreationFeedbackCreateInfo *feedback = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO);
   if (feedback && feedback->pipelineStageCreationFeedbackCount &&
       feedback->pipelineStageCreationFeedbackCount < info->stageCount)
      return false;

   const VkPipelineRenderingCreateInfo *rendering =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
   if (rendering && rendering->colorAttachmentCount > limits->maxColorAttachments)
      return false;

   return vkr_rendering_locations_fit(
             limits,
             vkr_find_struct(info->pNext,
                             VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO)) &&
          vkr_rendering_input_indices_fit(
             limits,
             vkr_find_struct(info->pNext,
                             VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO));
}

static void
vkr_dispatch_vkCreateShaderModule(struct vn_dispatch_context *dispatch,
                                  struct vn_command_vkCreateShaderModule *args)
{
   struct vkr_context *ctx = dispatch->data;

   /* Reject invalid codeSize.
    *
    * VkShaderModuleCreateInfo is unique in the Vulkan API (as of 2023-08-22).
    * Except in rare cases, (see the `altlen` attribute in vk.xml), for each
    * typed non-void array in Vulkan, the api specifies the array length as the
    * count of array elements. But VkShaderModuleCreateInfo has a typed array
    * (uint32_t *pCode) whose length (codeSize) is specified in bytes, not as
    * a count of uint32_t.
    *
    * Also, the Vulkan 1.3.261 spec seems confused about the size of `pCode`.
    * The spec says "codeSize is the size, in bytes, of the code pointed to by
    * pCode", and then later says "pCode must be a valid pointer to an array of
    * codeSize/4 uint32_t values".
    *
    * (FWIW, VkShaderCreateInfoEXT learned from this mistake and declared the
    * array to be typeless, `void *pCode`).
    *
    * The venus encoder/decoder believes the array size is `4 * (codeSize / 4)`
    * because the vk.xml says so. For example, if codeSize is 259, then venus
    * encodes/decodes only 256 bytes. But the native driver may try to read all
    * 259 bytes, leading to out-of-bound access. Prevent the oob access by
    * validating codeSize here.
    */
   if (args->pCreateInfo->codeSize % 4 != 0) {
      vkr_context_set_fatal(ctx);
      return;
   }

   vkr_shader_module_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyShaderModule(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkDestroyShaderModule *args)
{
   vkr_shader_module_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreatePipelineLayout(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkCreatePipelineLayout *args)
{
   struct vkr_context *ctx = dispatch->data;
   const struct vkr_device *dev = vkr_device_from_handle(args->device);
   const struct vkr_physical_device *physical_dev = dev->physical_device;
   const VkPipelineLayoutCreateInfo *info = args->pCreateInfo;
   const uint32_t set_count = info->setLayoutCount;

   if (set_count > physical_dev->properties.limits.maxBoundDescriptorSets ||
       !vkr_push_constant_ranges_fit(info)) {
      vkr_context_set_fatal(ctx);
      return;
   }

   struct vkr_pipeline_layout held = {
      .sets = calloc(set_count, sizeof(*held.sets)),
      .set_count = set_count,
   };
   if (!held.sets && set_count) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }

   uint64_t dynamic_count = 0;
   for (uint32_t i = 0; i < set_count; i++) {
      const struct vkr_descriptor_set_layout *set_layout =
         vkr_descriptor_set_layout_from_handle(info->pSetLayouts[i]);
      if (!set_layout)
         continue;
      held.sets[i] = vkr_descriptor_layout_ref(set_layout->layout);
      if (held.sets[i])
         dynamic_count += held.sets[i]->dynamic_count;
   }

   if (dynamic_count > vkr_physical_device_max_dynamic_buffers(physical_dev)) {
      vkr_context_set_fatal(ctx);
      vkr_pipeline_layout_release(&held);
      return;
   }

   struct vkr_pipeline_layout *layout = vkr_pipeline_layout_create_and_add(ctx, args);
   if (!layout) {
      vkr_pipeline_layout_release(&held);
      return;
   }

   layout->sets = held.sets;
   layout->set_count = held.set_count;
}

static void
vkr_dispatch_vkDestroyPipelineLayout(struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkDestroyPipelineLayout *args)
{
   struct vkr_pipeline_layout *layout =
      vkr_pipeline_layout_from_handle(args->pipelineLayout);
   if (layout)
      vkr_pipeline_layout_release(layout);

   vkr_pipeline_layout_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreatePipelineCache(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkCreatePipelineCache *args)
{
   VkPipelineCacheCreateInfo *info = (VkPipelineCacheCreateInfo *)args->pCreateInfo;

   info->initialDataSize = vkr_pipeline_cache_check(info->pInitialData, info->initialDataSize);
   if (!info->initialDataSize)
      info->pInitialData = NULL;

   vkr_pipeline_cache_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyPipelineCache(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkDestroyPipelineCache *args)
{
   vkr_pipeline_cache_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetPipelineCacheData(UNUSED struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkGetPipelineCacheData *args)
{
   TRACE_FUNC();
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetPipelineCacheData_args_handle(args);
   if (!vkr_pipeline_cache_key.keyed) {
      args->ret = vk->GetPipelineCacheData(args->device, args->pipelineCache,
                                           args->pDataSize, args->pData);
      return;
   }

   if (!args->pData) {
      args->ret = vk->GetPipelineCacheData(args->device, args->pipelineCache,
                                           args->pDataSize, NULL);
      if (args->ret == VK_SUCCESS)
         *args->pDataSize += VKR_PIPELINE_CACHE_SIGNATURE_SIZE;
      return;
   }

   /* what the driver writes is a valid cache also when it has no room for all */
   size_t size = *args->pDataSize > VKR_PIPELINE_CACHE_SIGNATURE_SIZE
                    ? *args->pDataSize - VKR_PIPELINE_CACHE_SIGNATURE_SIZE
                    : 0;
   args->ret = size ? vk->GetPipelineCacheData(args->device, args->pipelineCache, &size,
                                               args->pData)
                    : VK_INCOMPLETE;
   if ((args->ret != VK_SUCCESS && args->ret != VK_INCOMPLETE) || !size) {
      *args->pDataSize = 0;
      return;
   }
   vkr_pipeline_cache_sign(args->pData, size, (uint8_t *)args->pData + size);
   *args->pDataSize = size + VKR_PIPELINE_CACHE_SIGNATURE_SIZE;
}

static void
vkr_dispatch_vkMergePipelineCaches(UNUSED struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkMergePipelineCaches *args)
{
   TRACE_FUNC();
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkMergePipelineCaches_args_handle(args);
   args->ret = vk->MergePipelineCaches(args->device, args->dstCache, args->srcCacheCount,
                                       args->pSrcCaches);
}

static void
vkr_dispatch_vkCreateGraphicsPipelines(struct vn_dispatch_context *dispatch,
                                       struct vn_command_vkCreateGraphicsPipelines *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   for (uint32_t i = 0; i < args->createInfoCount; i++) {
      if (!vkr_graphics_pipeline_info_fits(dev->physical_device,
                                           &args->pCreateInfos[i])) {
         vkr_context_set_fatal(ctx);
         return;
      }
   }

   /* the libraries are the driver's handles after the call */
   VkShaderStageFlags *stages = calloc(args->createInfoCount, sizeof(*stages));
   if (!stages && args->createInfoCount) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }
   for (uint32_t i = 0; i < args->createInfoCount; i++)
      stages[i] = vkr_graphics_pipeline_stages(&args->pCreateInfos[i]);

   if (vkr_graphics_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS) {
      free(stages);
      return;
   }

   for (uint32_t i = 0; i < arr.count; i++) {
      struct vkr_pipeline *pipeline = arr.objects[i];
      pipeline->graphics_library =
         vkr_graphics_pipeline_is_library(&args->pCreateInfos[i]);
      pipeline->stages = stages[i];
   }
   free(stages);

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkCreateComputePipelines(struct vn_dispatch_context *dispatch,
                                      struct vn_command_vkCreateComputePipelines *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   for (uint32_t i = 0; i < args->createInfoCount; i++) {
      const VkPipelineShaderStageCreateInfo *stage = &args->pCreateInfos[i].stage;
      if (stage->stage != VK_SHADER_STAGE_COMPUTE_BIT ||
          !vkr_specialization_fits(stage->pSpecializationInfo)) {
         vkr_context_set_fatal(ctx);
         return;
      }
   }

   if (vkr_compute_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS)
      return;

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkDestroyPipeline(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkDestroyPipeline *args)
{
   vkr_pipeline_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateRayTracingPipelinesKHR(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateRayTracingPipelinesKHR *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   if (vkr_ray_tracing_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS)
      return;

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR_args_handle(args);
   args->ret = vk->GetRayTracingCaptureReplayShaderGroupHandlesKHR(
      args->device, args->pipeline, args->firstGroup, args->groupCount, args->dataSize,
      args->pData);
}

static void
vkr_dispatch_vkGetRayTracingShaderGroupHandlesKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingShaderGroupHandlesKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingShaderGroupHandlesKHR_args_handle(args);
   args->ret = vk->GetRayTracingShaderGroupHandlesKHR(args->device, args->pipeline,
                                                      args->firstGroup, args->groupCount,
                                                      args->dataSize, args->pData);
}

static void
vkr_dispatch_vkGetRayTracingShaderGroupStackSizeKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingShaderGroupStackSizeKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingShaderGroupStackSizeKHR_args_handle(args);
   args->ret = vk->GetRayTracingShaderGroupStackSizeKHR(args->device, args->pipeline,
                                                        args->group, args->groupShader);
}

void
vkr_context_init_shader_module_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateShaderModule = vkr_dispatch_vkCreateShaderModule;
   dispatch->dispatch_vkDestroyShaderModule = vkr_dispatch_vkDestroyShaderModule;
}

void
vkr_context_init_pipeline_layout_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreatePipelineLayout = vkr_dispatch_vkCreatePipelineLayout;
   dispatch->dispatch_vkDestroyPipelineLayout = vkr_dispatch_vkDestroyPipelineLayout;
}

void
vkr_context_init_pipeline_cache_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreatePipelineCache = vkr_dispatch_vkCreatePipelineCache;
   dispatch->dispatch_vkDestroyPipelineCache = vkr_dispatch_vkDestroyPipelineCache;
   dispatch->dispatch_vkGetPipelineCacheData = vkr_dispatch_vkGetPipelineCacheData;
   dispatch->dispatch_vkMergePipelineCaches = vkr_dispatch_vkMergePipelineCaches;
}

void
vkr_context_init_pipeline_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateGraphicsPipelines = vkr_dispatch_vkCreateGraphicsPipelines;
   dispatch->dispatch_vkCreateComputePipelines = vkr_dispatch_vkCreateComputePipelines;
   dispatch->dispatch_vkDestroyPipeline = vkr_dispatch_vkDestroyPipeline;

   /* VK_KHR_ray_tracing_pipeline */
   dispatch->dispatch_vkCreateRayTracingPipelinesKHR =
      vkr_dispatch_vkCreateRayTracingPipelinesKHR;
   dispatch->dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR =
      vkr_dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR;
   dispatch->dispatch_vkGetRayTracingShaderGroupHandlesKHR =
      vkr_dispatch_vkGetRayTracingShaderGroupHandlesKHR;
   dispatch->dispatch_vkGetRayTracingShaderGroupStackSizeKHR =
      vkr_dispatch_vkGetRayTracingShaderGroupStackSizeKHR;
}
