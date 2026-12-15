/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_PHYSICAL_DEVICE_H
#define VKR_PHYSICAL_DEVICE_H

#include "vkr_common.h"

#include "vn_protocol_renderer_util.h"

struct vkr_physical_device {
   struct vkr_object base;

   struct vn_physical_device_proc_table proc_table;

   VkPhysicalDeviceProperties properties;
   uint32_t api_version;

   VkExtensionProperties *extensions;
   uint32_t extension_count;

   bool KHR_external_memory_fd;
   bool EXT_external_memory_dma_buf;
   bool KHR_portability_subset;

   bool KHR_external_fence_fd;
   bool KHR_external_semaphore_fd;

   bool EXT_external_memory_host;
   bool EXT_image_drm_format_modifier;
   bool EXT_mesh_shader;

   bool ANDROID_external_memory_android_hardware_buffer;
   bool EXT_queue_family_foreign;

   VkPhysicalDeviceMemoryProperties memory_properties;
   bool mem_type_spoof;
   /* the driver's own flags of each memory type, before the spoof */
   VkMemoryPropertyFlags driver_mem_type_flags[VK_MAX_MEMORY_TYPES];
   VkPhysicalDeviceIDProperties id_properties;
   VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_ptr_props;
   uint32_t max_push_descriptors;
   uint32_t max_transform_feedback_buffers;
   uint32_t max_transform_feedback_streams;
   uint32_t max_sample_locations;
   bool has_pipeline_statistics;
   bool is_dma_buf_fd_export_supported;
   bool is_opaque_fd_export_supported;
   bool use_host_ptr_import;
   void *gbm_device;
   int udmabuf_dev_fd;

   VkQueueFamilyProperties *queue_family_properties;
   uint32_t queue_family_property_count;

   struct list_head devices;
};
VKR_DEFINE_OBJECT_CAST(physical_device, VK_OBJECT_TYPE_PHYSICAL_DEVICE, VkPhysicalDevice)

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx);

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev);

/* For a value that an extension adds to one of Vulkan's enums. */
bool
vkr_physical_device_offers_enum(const struct vkr_physical_device *physical_dev,
                                int32_t value);

static inline uint32_t
vkr_physical_device_max_dynamic_buffers(const struct vkr_physical_device *physical_dev)
{
   const VkPhysicalDeviceLimits *limits = &physical_dev->properties.limits;
   return limits->maxDescriptorSetUniformBuffersDynamic +
          limits->maxDescriptorSetStorageBuffersDynamic;
}

static inline bool
vkr_sample_locations_fit(const struct vkr_physical_device *physical_dev,
                         const VkSampleLocationsInfoEXT *info)
{
   const uint64_t grid =
      (uint64_t)info->sampleLocationGridSize.width * info->sampleLocationGridSize.height;
   return info->sampleLocationsCount &&
          info->sampleLocationsCount <= physical_dev->max_sample_locations &&
          grid <= info->sampleLocationsCount &&
          grid * info->sampleLocationsPerPixel == info->sampleLocationsCount;
}

static inline bool
vkr_rendering_locations_fit(const VkPhysicalDeviceLimits *limits,
                            const VkRenderingAttachmentLocationInfo *info)
{
   if (!info)
      return true;
   if (info->colorAttachmentCount > limits->maxColorAttachments)
      return false;
   for (uint32_t i = 0; info->pColorAttachmentLocations && i < info->colorAttachmentCount;
        i++) {
      const uint32_t location = info->pColorAttachmentLocations[i];
      if (location >= limits->maxColorAttachments && location != VK_ATTACHMENT_UNUSED)
         return false;
   }
   return true;
}

static inline bool
vkr_rendering_input_indices_fit(const VkPhysicalDeviceLimits *limits,
                                const VkRenderingInputAttachmentIndexInfo *info)
{
   return !info || info->colorAttachmentCount <= limits->maxColorAttachments;
}

/* With VKR_RENDERER_SHM_IMAGES, on a host that shares memory as shm imported
 * as host memory: the guest learns of external memory as dma-buf, which here
 * means a resource of shm, and of the linear DRM format modifier, which lays
 * out an image in it. Without it the guest gets neither, as before.
 */
static inline bool
vkr_physical_device_offers_shm_images(const struct vkr_physical_device *physical_dev)
{
#ifdef __APPLE__
   return vkr_shm_images && physical_dev->EXT_external_memory_host &&
          physical_dev->EXT_image_drm_format_modifier &&
          !physical_dev->EXT_external_memory_dma_buf;
#else
   (void)physical_dev;
   return false;
#endif
}

/* The handle types the driver takes for those the guest names. */
static inline VkExternalMemoryHandleTypeFlags
vkr_physical_device_host_handle_types(const struct vkr_physical_device *physical_dev,
                                      VkExternalMemoryHandleTypeFlags types)
{
   if ((types & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) &&
       vkr_physical_device_offers_shm_images(physical_dev)) {
      types &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      types |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
   }
   return types;
}

/* What the guest may do with dma-buf memory, from what the driver does with
 * host memory: vkr exports any memory it allocates for export as shm, and an
 * import of shm exports nothing again.
 */
static inline void
vkr_physical_device_shm_memory_properties(VkExternalMemoryProperties *props)
{
   if (props->externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
      props->externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
   else
      props->externalMemoryFeatures = 0;
   props->exportFromImportedHandleTypes = 0;
   props->compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
}

static inline void
vkr_physical_device_mem_type_spoof(const struct vkr_physical_device *physical_dev,
                                   uint32_t *mem_type_bits)
{
   if (physical_dev->mem_type_spoof)
      *mem_type_bits = (*mem_type_bits << 1) | (*mem_type_bits & 1u);
}

#endif /* VKR_PHYSICAL_DEVICE_H */
