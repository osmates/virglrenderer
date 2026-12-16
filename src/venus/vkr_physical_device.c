/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_physical_device.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "virgl_shm.h"
#include "vn_protocol_renderer_device.h"

#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_instance.h"

static bool vkr_shm_alloc_supported;

static void
vkr_shm_alloc_init_once(void)
{
   const size_t page_size = getpagesize();
   int fd = virgl_shm_create(page_size, "vkr-shm");
   if (fd < 0) {
      if (VKR_DEBUG(INIT))
         vkr_log("failed to create shm probe fd: %s", strerror(errno));
      return;
   }

#ifdef HAVE_MEMFD_CREATE
   if (fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW)) {
      if (VKR_DEBUG(INIT))
         vkr_log("failed to seal shm probe fd: %s", strerror(errno));
      close(fd);
      virgl_shm_release(page_size);
      return;
   }
#endif

   void *ptr = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (ptr == MAP_FAILED) {
      if (VKR_DEBUG(INIT))
         vkr_log("failed to map shm probe fd: %s", strerror(errno));
      close(fd);
      virgl_shm_release(page_size);
      return;
   }

   munmap(ptr, page_size);
   close(fd);
   virgl_shm_release(page_size);
   vkr_shm_alloc_supported = true;
}

static inline bool
vkr_physical_device_is_shm_alloc_supported(void)
{
   static once_flag shm_once_flag = ONCE_FLAG_INIT;
   call_once(&shm_once_flag, vkr_shm_alloc_init_once);
   return vkr_shm_alloc_supported;
}

#if defined(HAVE_LINUX_UDMABUF_H) && defined(HAVE_MEMFD_CREATE)
#include <linux/udmabuf.h>
#include <sys/ioctl.h>

static int udmabuf_dev_fd = -1;

static void
vkr_udmabuf_init_once(void)
{
   /* To be noted, there are 2 limits for udmabuf:
    * - list_limit: udmabuf_create_list->count limit. Default is 1024.
    * - size_limit_mb: Max size of a dmabuf, in megabytes. Default is 64.
    */
   int dev_fd = open("/dev/udmabuf", O_RDONLY | O_CLOEXEC);
   if (dev_fd < 0) {
      if (VKR_DEBUG(INIT))
         vkr_log("failed to open udmabuf device: %s", strerror(errno));
      return;
   }

   const size_t page_size = getpagesize();
   int memfd = memfd_create("vkr-udmabuf-probe", MFD_CLOEXEC | MFD_ALLOW_SEALING);
   if (memfd < 0) {
      if (VKR_DEBUG(INIT))
         vkr_log("memfd_create probe failed: %s", strerror(errno));
      close(dev_fd);
      return;
   }

   if (ftruncate(memfd, page_size) ||
       fcntl(memfd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW)) {
      if (VKR_DEBUG(INIT))
         vkr_log("memfd seal probe failed: %s", strerror(errno));
      close(memfd);
      close(dev_fd);
      return;
   }

   const struct udmabuf_create create = {
      .memfd = memfd,
      .flags = UDMABUF_FLAGS_CLOEXEC,
      .size = page_size,
   };
   int dmabuf_fd = ioctl(dev_fd, UDMABUF_CREATE, &create);
   if (dmabuf_fd < 0) {
      if (VKR_DEBUG(INIT))
         vkr_log("ioctl UDMABUF_CREATE probe failed: %s", strerror(errno));
      close(memfd);
      close(dev_fd);
      return;
   }

   close(memfd);
   close(dmabuf_fd);
   udmabuf_dev_fd = dev_fd;
}

static inline int
vkr_physical_device_get_udmabuf_dev_fd(void)
{
   static once_flag udmabuf_once_flag = ONCE_FLAG_INIT;
   call_once(&udmabuf_once_flag, vkr_udmabuf_init_once);
   return udmabuf_dev_fd;
}

#else /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

static inline int
vkr_physical_device_get_udmabuf_dev_fd(void)
{
   return -1;
}

#endif /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

#ifdef ENABLE_GBM_ALLOCATION
#include <gbm.h>
#ifdef MINIGBM
#include <minigbm/minigbm_helpers.h>
#else
#include "../vrend/vrend_winsys_gbm.h"
#endif /* MINIGBM */

static struct gbm_device *vkr_gbm_dev;

static void
vkr_gbm_device_init_once(void)
{
#ifdef MINIGBM
   UNUSED int gbm_fd;
   vkr_gbm_dev = minigbm_create_default_device(&gbm_fd);
#else
   struct virgl_gbm *gbm = virgl_gbm_init(-1);
   if (gbm)
      vkr_gbm_dev = gbm->device;
#endif /* MINIGBM */
   if (!vkr_gbm_dev && VKR_DEBUG(INIT))
      vkr_log("vkr_gbm_device_init_once failed");
}

static inline void *
vkr_physical_device_get_gbm_device(void)
{
   static once_flag gbm_once_flag = ONCE_FLAG_INIT;
   call_once(&gbm_once_flag, vkr_gbm_device_init_once);
   return (void *)vkr_gbm_dev;
}

#else

static inline void *
vkr_physical_device_get_gbm_device(void)
{
   return NULL;
}

#endif /* ENABLE_GBM_ALLOCATION */

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev)
{
   list_for_each_entry_safe (struct vkr_device, dev, &physical_dev->devices, base.track_head)
      vkr_device_destroy(ctx, dev, false);

   free(physical_dev->extensions);
   free(physical_dev->queue_family_properties);

   vkr_context_remove_object(ctx, &physical_dev->base);
}

static VkResult
vkr_instance_enumerate_physical_devices(struct vkr_instance *instance)
{
   if (instance->physical_device_count)
      return VK_SUCCESS;

   struct vn_instance_proc_table *vk = &instance->proc_table;
   uint32_t count;
   VkResult result =
      vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, NULL);
   if (result != VK_SUCCESS)
      return result;

   VkPhysicalDevice *handles = calloc(count, sizeof(*handles));
   struct vkr_physical_device **physical_devs = calloc(count, sizeof(*physical_devs));
   if (!handles || !physical_devs) {
      free(physical_devs);
      free(handles);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   result = vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, handles);
   if (result != VK_SUCCESS) {
      free(physical_devs);
      free(handles);
      return result;
   }

   instance->physical_device_count = count;
   instance->physical_device_handles = handles;
   instance->physical_devices = physical_devs;

   return VK_SUCCESS;
}

static struct vkr_physical_device *
vkr_instance_lookup_physical_device(struct vkr_instance *instance,
                                    VkPhysicalDevice handle)
{
   for (uint32_t i = 0; i < instance->physical_device_count; i++) {
      /* VkPhysicalDevice handles are fine to contain duplicates. Client side always
       * returns unique handles upon the first enumeration call (either physical deivces
       * or groups). The other enumeration call later can return duplicate handles based
       * on this lookup, which is fine since still matching the Vulkan driver.
       */
      if (instance->physical_device_handles[i] == handle)
         return instance->physical_devices[i];
   }
   return NULL;
}

bool
vkr_physical_device_offers_enum(const struct vkr_physical_device *physical_dev,
                                int32_t value)
{
   /* they start at 1000000000, with 1000 for each extension in order */
   const int32_t first = 1000000000;
   if (value < first)
      return false;

   const uint32_t number = (value - first) / 1000 + 1;
   for (uint32_t i = 0; i < physical_dev->extension_count; i++) {
      const int32_t index =
         vn_info_extension_index(physical_dev->extensions[i].extensionName);
      if (index >= 0 && vn_info_extension_get(index)->number == number)
         return true;
   }
   return false;
}

static void
vkr_physical_device_init_extra_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
   };

   physical_dev->id_properties = (VkPhysicalDeviceIDProperties){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
      .pNext = props2.pNext,
   };
   props2.pNext = &physical_dev->id_properties;

   if (physical_dev->EXT_external_memory_host) {
      physical_dev->host_ptr_props = (VkPhysicalDeviceExternalMemoryHostPropertiesEXT){
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
         .pNext = props2.pNext,
      };
      props2.pNext = &physical_dev->host_ptr_props;
   }

   VkPhysicalDevicePushDescriptorProperties push_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES,
      .pNext = props2.pNext,
   };
   VkPhysicalDeviceTransformFeedbackPropertiesEXT xfb_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT,
      .pNext = &push_props,
   };
   VkPhysicalDeviceSampleLocationsPropertiesEXT sample_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT,
      .pNext = &xfb_props,
   };
   props2.pNext = &sample_props;

   vk->GetPhysicalDeviceProperties2(handle, &props2);

   VkPhysicalDeviceFeatures features;
   vk->GetPhysicalDeviceFeatures(handle, &features);

   physical_dev->has_pipeline_statistics = features.pipelineStatisticsQuery;
   physical_dev->max_push_descriptors = push_props.maxPushDescriptors;
   physical_dev->max_transform_feedback_buffers = xfb_props.maxTransformFeedbackBuffers;
   physical_dev->max_transform_feedback_streams = xfb_props.maxTransformFeedbackStreams;
   physical_dev->max_sample_locations =
      sample_props.sampleLocationSampleCounts
         ? (1u << (util_last_bit(sample_props.sampleLocationSampleCounts) - 1)) *
              sample_props.maxSampleLocationGridSize.width *
              sample_props.maxSampleLocationGridSize.height
         : 0;
}

static void
vkr_physical_device_init_memory_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   vk->GetPhysicalDeviceMemoryProperties(handle, &physical_dev->memory_properties);

   for (uint32_t i = 0; i < physical_dev->memory_properties.memoryTypeCount; i++) {
      physical_dev->driver_mem_type_flags[i] =
         physical_dev->memory_properties.memoryTypes[i].propertyFlags;
   }

   if (!VKR_DEBUG(NO_MEM_TYPE_SPOOF)) {
      VkPhysicalDeviceMemoryProperties *p = &physical_dev->memory_properties;
      const VkMemoryPropertyFlags flags =
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      if ((p->memoryTypes[0].propertyFlags & flags) == flags) {
         p->memoryTypeCount = MIN2(p->memoryTypeCount, VK_MAX_MEMORY_TYPES - 1);
         memmove(&p->memoryTypes[1], &p->memoryTypes[0],
                 sizeof(p->memoryTypes[0]) * p->memoryTypeCount);
         p->memoryTypeCount++;
         p->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
         p->memoryTypes[1].propertyFlags &= ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
         physical_dev->mem_type_spoof = true;
      }
   }

   /* VKR_HEAP_MEMORY_PERCENT controls the Vulkan memory heap capacity exposed to the
    * driver side. To be noted, it doesn't enforce the maximium device memory alloc,
    * but serves as a hint to steer the system and app default behavior. To actually
    * restrict the device memory alloc from the venus driver side, one can configure
    * venus to the guest vram mode (virgl_renderer_capset_venus::use_guest_vram) with
    * a dedicated heap suballocated by drm mm and VMM.
    */
   if (vkr_heap_memory_percent > 0) {
      assert(vkr_heap_memory_percent <= 100);
      for (uint32_t i = 0; i < physical_dev->memory_properties.memoryHeapCount; i++) {
         physical_dev->memory_properties.memoryHeaps[i].size =
            physical_dev->memory_properties.memoryHeaps[i].size *
            vkr_heap_memory_percent / 100;
      }
   }
   if (vkr_memory_limit) {
      VkPhysicalDeviceMemoryProperties *p = &physical_dev->memory_properties;
      for (uint32_t i = 0; i < p->memoryHeapCount; i++)
         p->memoryHeaps[i].size = MIN2(p->memoryHeaps[i].size, vkr_memory_limit);
   }

   /* XXX When a VkMemoryType has VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, we
    * assume any VkDeviceMemory with the memory type can be made external and
    * be exportable.  That is incorrect but is what we have to live with with
    * the existing external memory extensions.
    *
    * The main reason is that the external memory extensions require us to use
    * vkGetPhysicalDeviceExternalBufferProperties or
    * vkGetPhysicalDeviceImageFormatProperties2 to determine if we can
    * allocate an exportable external VkDeviceMemory.  But we normally do not
    * have the info to make the queries during vkAllocateMemory.
    *
    * We only have VkMemoryAllocateInfo during vkAllocateMemory.  The only
    * useful info in the struct is the memory type.  What we need is thus an
    * extension that tells us that, given a memory type, if all VkDeviceMemory
    * with the memory type is exportable.  If we had the extension, we could
    * filter out VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT here if a memory type is
    * not always exportable.
    */

   /* XXX is_dma_buf_fd_export_supported and is_opaque_fd_export_supported
    * needs to be filled with a new extension which supports query fd export
    * against the raw memory types. Currently, we workaround by checking
    * external buffer properties before force-enabling either dma_buf or opaque
    * fd path of device memory allocation.
    */
   physical_dev->is_dma_buf_fd_export_supported = false;
   physical_dev->is_opaque_fd_export_supported = false;

   VkPhysicalDeviceExternalBufferInfo info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
   };
   VkExternalBufferProperties props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES,
   };

   if (physical_dev->EXT_external_memory_dma_buf) {
      info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      vk->GetPhysicalDeviceExternalBufferProperties(handle, &info, &props);
      physical_dev->is_dma_buf_fd_export_supported =
         (props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
         (props.externalMemoryProperties.exportFromImportedHandleTypes &
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
   }

   if (physical_dev->KHR_external_memory_fd) {
      info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
      vk->GetPhysicalDeviceExternalBufferProperties(handle, &info, &props);
      physical_dev->is_opaque_fd_export_supported =
         (props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
         (props.externalMemoryProperties.exportFromImportedHandleTypes &
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
   }

   physical_dev->udmabuf_dev_fd = -1;
   const uint32_t mappable_flags = VKR_DEBUG_UDMABUF | VKR_DEBUG_GBM | VKR_DEBUG_HOST_PTR;
   if (likely(!(vkr_debug_flags & mappable_flags))) {
#if defined(__ANDROID__) || defined(__APPLE__)
      /* prefer shm alloc with host ptr import */
      physical_dev->use_host_ptr_import = physical_dev->EXT_external_memory_host &&
                                          vkr_physical_device_is_shm_alloc_supported();

      /* fallback to prefer udmabuf alloc with dma-buf import */
      if (!physical_dev->use_host_ptr_import && physical_dev->EXT_external_memory_dma_buf)
         physical_dev->udmabuf_dev_fd = vkr_physical_device_get_udmabuf_dev_fd();
#else
      /* fallback to gbm allocation with dma-buf import */
      if (!physical_dev->is_dma_buf_fd_export_supported &&
          !physical_dev->is_opaque_fd_export_supported &&
          physical_dev->EXT_external_memory_dma_buf)
         physical_dev->gbm_device = vkr_physical_device_get_gbm_device();
#endif /* defined(__ANDROID__) || defined(__APPLE__) */
   } else {
      if (VKR_DEBUG(UDMABUF)) {
         if (!physical_dev->EXT_external_memory_dma_buf) {
            vkr_log("missing VK_EXT_external_memory_dma_buf for udmabuf import!");
         } else {
            physical_dev->udmabuf_dev_fd = vkr_physical_device_get_udmabuf_dev_fd();
            if (physical_dev->udmabuf_dev_fd < 0)
               vkr_log("udmabuf is not supported for udmabuf import!");
         }
      } else if (VKR_DEBUG(GBM)) {
         if (!physical_dev->EXT_external_memory_dma_buf) {
            vkr_log("missing VK_EXT_external_memory_dma_buf for gbm import!");
         } else {
            physical_dev->gbm_device = vkr_physical_device_get_gbm_device();
            if (!physical_dev->gbm_device)
               vkr_log("gbm is not supported for gbm import!");
         }
      } else if (VKR_DEBUG(HOST_PTR)) {
         if (!physical_dev->EXT_external_memory_host) {
            vkr_log("missing VK_EXT_external_memory_host for host ptr import!");
         } else {
            physical_dev->use_host_ptr_import =
               vkr_physical_device_is_shm_alloc_supported();
            if (!physical_dev->use_host_ptr_import)
               vkr_log("shm alloc is not supported for host ptr import!");
         }
      }
   }

   if (VKR_DEBUG(INIT)) {
      vkr_log("physical device %s: dma_buf_export=%d opaque_export=%d host_ptr=%d "
              "gbm=%d udmabuf=%d mem_type_spoof=%d",
              physical_dev->properties.deviceName,
              physical_dev->is_dma_buf_fd_export_supported,
              physical_dev->is_opaque_fd_export_supported,
              physical_dev->use_host_ptr_import, !!physical_dev->gbm_device,
              physical_dev->udmabuf_dev_fd >= 0, physical_dev->mem_type_spoof);
   }
}

static void
vkr_physical_device_init_extensions(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkExtensionProperties *exts;
   uint32_t count;
   VkResult result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, NULL);
   if (result != VK_SUCCESS)
      return;

   exts = malloc(sizeof(*exts) * count);
   if (!exts)
      return;

   result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, exts);
   if (result != VK_SUCCESS) {
      free(exts);
      return;
   }

   uint32_t advertised_count = 0;
   for (uint32_t i = 0; i < count; i++) {
      VkExtensionProperties *props = &exts[i];

      if (!strcmp(props->extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME))
         physical_dev->KHR_external_memory_fd = true;
      else if (!strcmp(props->extensionName,
                       VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME))
         physical_dev->EXT_external_memory_dma_buf = true;
      else if (!strcmp(props->extensionName, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME))
         physical_dev->KHR_external_fence_fd = true;
      else if (!strcmp(props->extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
         physical_dev->EXT_external_memory_host = true;
      else if (!strcmp(props->extensionName,
                       VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME))
         physical_dev->ANDROID_external_memory_android_hardware_buffer = true;
      else if (!strcmp(props->extensionName, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME))
         physical_dev->EXT_queue_family_foreign = true;
      else if (!strcmp(props->extensionName,
                       VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME))
         physical_dev->EXT_image_drm_format_modifier = true;
      else if (!strcmp(props->extensionName, VK_EXT_MESH_SHADER_EXTENSION_NAME))
         physical_dev->EXT_mesh_shader = true;
      else if (!strcmp(props->extensionName, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME))
         physical_dev->KHR_portability_subset = true;

      if (vkr_heap_memory_percent > 0 &&
          !strcmp(props->extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
         continue;

      const uint32_t spec_ver = vkr_extension_get_spec_version(props->extensionName);
      if (spec_ver) {
         if (props->specVersion > spec_ver)
            props->specVersion = spec_ver;
         exts[advertised_count++] = exts[i];
      }
   }

   if (physical_dev->KHR_external_fence_fd) {
      const VkPhysicalDeviceExternalFenceInfo fence_info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      VkExternalFenceProperties fence_props = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES,
      };
      vk->GetPhysicalDeviceExternalFenceProperties(handle, &fence_info, &fence_props);

      if (!(fence_props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT))
         physical_dev->KHR_external_fence_fd = false;
   }

   /* On macOS, VK_KHR_external_memory_fd is emulated with POSIX shm that is
    * imported as host memory. Neither MoltenVK nor KosmicKrisp supports
    * fd-based memory export natively.
    *
    * Inject it into the advertised list so the guest Venus driver accepts
    * the physical device (it's a hard requirement in vn_physical_device.c).
    * The guest never enables it in vkCreateDevice — Mesa's Venus driver
    * uses the advertised flag for capability detection only.
    *
    * Do NOT mark physical_dev->KHR_external_memory_fd = true here — that
    * flag tracks native MoltenVK support and gates the host-side
    * vkCreateDevice extension list (MoltenVK rejects it with -7).
    *
    * TODO: Remove after mesa!40478 has had sufficient distro uptake.
    */
   if (physical_dev->EXT_external_memory_host && !physical_dev->KHR_external_memory_fd &&
       !physical_dev->EXT_external_memory_dma_buf) {
      VkExtensionProperties *new_exts =
         realloc(exts, sizeof(*exts) * (advertised_count + 1));
      if (new_exts) {
         exts = new_exts;
         strcpy(new_exts[advertised_count].extensionName,
                VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
         new_exts[advertised_count].specVersion = 0;
         advertised_count++;
      } else {
         vkr_log("failed to inject VK_KHR_external_memory_fd");
      }
   }

   /* The modifier lays out images the guest shares; without shm images it
    * shares none.
    */
   const bool shm_images = vkr_physical_device_offers_shm_images(physical_dev);
   if (physical_dev->EXT_image_drm_format_modifier && !shm_images &&
       !physical_dev->EXT_external_memory_dma_buf) {
      uint32_t kept = 0;
      for (uint32_t i = 0; i < advertised_count; i++) {
         if (strcmp(exts[i].extensionName, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME))
            exts[kept++] = exts[i];
      }
      advertised_count = kept;
   }

   if (shm_images) {
      VkExtensionProperties *new_exts =
         realloc(exts, sizeof(*exts) * (advertised_count + 1));
      if (new_exts) {
         exts = new_exts;
         strcpy(new_exts[advertised_count].extensionName,
                VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
         new_exts[advertised_count].specVersion =
            vkr_extension_get_spec_version(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
         advertised_count++;
      } else {
         vkr_log("failed to add VK_EXT_external_memory_dma_buf");
      }
   }

   physical_dev->extensions = realloc(exts, sizeof(*exts) * advertised_count);
   physical_dev->extension_count = advertised_count;
}

static void
vkr_physical_device_init_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   vk->GetPhysicalDeviceProperties(handle, &physical_dev->properties);

   VkPhysicalDeviceProperties *props = &physical_dev->properties;
   props->apiVersion = vkr_api_version_cap_minor(props->apiVersion, VKR_MAX_API_VERSION);
}

static inline void
vkr_physical_device_init_proc_table(struct vkr_physical_device *physical_dev,
                                    struct vkr_instance *instance)
{
   vn_util_init_physical_device_proc_table(
      instance->base.handle.instance, instance->get_proc_addr, &physical_dev->proc_table);
}

static void
vkr_physical_device_init_queue_family_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkQueueFamilyProperties *props;
   uint32_t count;
   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, NULL);

   props = malloc(sizeof(*props) * count);
   if (!props)
      return;

   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, props);

   physical_dev->queue_family_property_count = count;
   physical_dev->queue_family_properties = props;
}

static void
vkr_dispatch_vkEnumeratePhysicalDevices(struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkEnumeratePhysicalDevices *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   uint32_t count = instance->physical_device_count;
   if (!args->pPhysicalDevices) {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
      return;
   }

   if (count > *args->pPhysicalDeviceCount) {
      count = *args->pPhysicalDeviceCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
   }

   uint32_t i;
   for (i = 0; i < count; i++) {
      struct vkr_physical_device *physical_dev = instance->physical_devices[i];
      const vkr_object_id id = vkr_cs_handle_load_id(
         (const void **)&args->pPhysicalDevices[i], VK_OBJECT_TYPE_PHYSICAL_DEVICE);

      if (physical_dev) {
         if (physical_dev->base.id != id) {
            vkr_context_set_fatal(ctx);
            break;
         }
         continue;
      }

      physical_dev =
         vkr_object_alloc(sizeof(*physical_dev), VK_OBJECT_TYPE_PHYSICAL_DEVICE, id);
      if (!physical_dev) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         break;
      }

      physical_dev->base.handle.physical_device = instance->physical_device_handles[i];

      vkr_physical_device_init_proc_table(physical_dev, instance);
      vkr_physical_device_init_properties(physical_dev);
      physical_dev->api_version =
         MIN2(physical_dev->properties.apiVersion, instance->api_version);
      vkr_physical_device_init_extensions(physical_dev);
      vkr_physical_device_init_memory_properties(physical_dev);
      vkr_physical_device_init_extra_properties(physical_dev);
      vkr_physical_device_init_queue_family_properties(physical_dev);

      list_inithead(&physical_dev->devices);

      instance->physical_devices[i] = physical_dev;

      vkr_context_add_object(ctx, &physical_dev->base);
   }
   /* remove all physical devices on errors */
   if (i < count) {
      for (i = 0; i < instance->physical_device_count; i++) {
         struct vkr_physical_device *physical_dev = instance->physical_devices[i];
         if (!physical_dev)
            break;
         free(physical_dev->extensions);
         free(physical_dev->queue_family_properties);
         vkr_context_remove_object(ctx, &physical_dev->base);
         instance->physical_devices[i] = NULL;
      }
   }
}

static void
vkr_dispatch_vkEnumeratePhysicalDeviceGroups(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumeratePhysicalDeviceGroups *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   VkPhysicalDeviceGroupProperties *orig_props = args->pPhysicalDeviceGroupProperties;
   if (orig_props) {
      args->pPhysicalDeviceGroupProperties =
         calloc(*args->pPhysicalDeviceGroupCount, sizeof(*orig_props));
      if (!args->pPhysicalDeviceGroupProperties) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }

      for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
         args->pPhysicalDeviceGroupProperties[i].sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
      }
   }

   struct vn_instance_proc_table *vk = &instance->proc_table;
   vn_replace_vkEnumeratePhysicalDeviceGroups_args_handle(args);
   args->ret =
      vk->EnumeratePhysicalDeviceGroups(args->instance, args->pPhysicalDeviceGroupCount,
                                        args->pPhysicalDeviceGroupProperties);
   if (args->ret != VK_SUCCESS)
      return;

   if (!orig_props)
      return;

   /* TODO avoid requiring venus driver to call vkEnumeratePhysicalDevices first */
   /* replace VkPhysicalDevice handles by object ids */
   for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
      const VkPhysicalDeviceGroupProperties *props =
         &args->pPhysicalDeviceGroupProperties[i];
      VkPhysicalDeviceGroupProperties *out = &orig_props[i];

      out->physicalDeviceCount = props->physicalDeviceCount;
      out->subsetAllocation = props->subsetAllocation;
      for (uint32_t j = 0; j < props->physicalDeviceCount; j++) {
         const struct vkr_physical_device *physical_dev =
            vkr_instance_lookup_physical_device(instance, props->physicalDevices[j]);
         if (!physical_dev) {
            vkr_log("venus driver is required to call vkEnumeratePhysicalDevices first");
            args->ret = VK_ERROR_INITIALIZATION_FAILED;
            if (orig_props)
               free(args->pPhysicalDeviceGroupProperties);
            return;
         }

         vkr_cs_handle_store_id((void **)&out->physicalDevices[j], physical_dev->base.id,
                                VK_OBJECT_TYPE_PHYSICAL_DEVICE);
      }
   }

   free(args->pPhysicalDeviceGroupProperties);
   args->pPhysicalDeviceGroupProperties = orig_props;
}

static void
vkr_dispatch_vkEnumerateDeviceExtensionProperties(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumerateDeviceExtensionProperties *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   if (args->pLayerName) {
      vkr_context_set_fatal(ctx);
      return;
   }

   if (!args->pProperties) {
      *args->pPropertyCount = physical_dev->extension_count;
      args->ret = VK_SUCCESS;
      return;
   }

   uint32_t count = physical_dev->extension_count;
   if (count > *args->pPropertyCount) {
      count = *args->pPropertyCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPropertyCount = count;
      args->ret = VK_SUCCESS;
   }

   memcpy(args->pProperties, physical_dev->extensions,
          sizeof(*args->pProperties) * count);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures_args_handle(args);
   vk->GetPhysicalDeviceFeatures(args->physicalDevice, args->pFeatures);
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);

   *args->pProperties = physical_dev->properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties(args->physicalDevice,
                                              args->pQueueFamilyPropertyCount,
                                              args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   *args->pMemoryProperties = physical_dev->memory_properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties(args->physicalDevice, args->format,
                                         args->pFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceImageFormatProperties_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->tiling, args->usage,
      args->flags, args->pImageFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->samples, args->usage,
      args->tiling, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures2_args_handle(args);
   vk->GetPhysicalDeviceFeatures2(args->physicalDevice, args->pFeatures);
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceProperties2_args_handle(args);
   vk->GetPhysicalDeviceProperties2(args->physicalDevice, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties2_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties2(args->physicalDevice,
                                               args->pQueueFamilyPropertyCount,
                                               args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   if (args->pMemoryProperties->pNext != NULL) {
      vn_replace_vkGetPhysicalDeviceMemoryProperties2_args_handle(args);
      vk->GetPhysicalDeviceMemoryProperties2(args->physicalDevice,
                                             args->pMemoryProperties);

      VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget =
         vkr_find_struct(args->pMemoryProperties->pNext,
                         VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
      if (budget && vkr_memory_limit) {
         uint64_t share;
         const bool shared = virgl_shm_get_share(&share);
         for (uint32_t i = 0; i < VK_MAX_MEMORY_HEAPS; i++) {
            uint64_t most = vkr_memory_limit;
            if (shared && share < most)
               most = MIN2(most, budget->heapUsage[i] + share);
            budget->heapBudget[i] = MIN2(budget->heapBudget[i], most);
         }
      }
   }

   /* VkPhysicalDeviceMemoryProperties is invariant. Always return the cached
    * (and potentially modified) properties.
    */
   args->pMemoryProperties->memoryProperties = physical_dev->memory_properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties2(args->physicalDevice, args->format,
                                          args->pFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDeviceExternalImageFormatInfo *external_info =
      vkr_find_struct(args->pImageFormatInfo->pNext,
                      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
   const bool shm = external_info &&
                    external_info->handleType ==
                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
                    vkr_physical_device_offers_shm_images(physical_dev);
   if (shm)
      external_info->handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;

   vn_replace_vkGetPhysicalDeviceImageFormatProperties2_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties2(
      args->physicalDevice, args->pImageFormatInfo, args->pImageFormatProperties);

   if (shm && args->ret == VK_SUCCESS) {
      VkExternalImageFormatProperties *external_props =
         vkr_find_struct(args->pImageFormatProperties->pNext,
                         VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
      if (external_props)
         vkr_physical_device_shm_memory_properties(
            &external_props->externalMemoryProperties);
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties2(
      args->physicalDevice, args->pFormatInfo, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalBufferProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDeviceExternalBufferInfo *info =
      (VkPhysicalDeviceExternalBufferInfo *)args->pExternalBufferInfo;
   const bool shm =
      info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
      vkr_physical_device_offers_shm_images(physical_dev);
   if (shm)
      info->handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;

   vn_replace_vkGetPhysicalDeviceExternalBufferProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalBufferProperties(
      args->physicalDevice, args->pExternalBufferInfo, args->pExternalBufferProperties);

   if (shm)
      vkr_physical_device_shm_memory_properties(
         &args->pExternalBufferProperties->externalMemoryProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalSemaphoreProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceExternalSemaphoreProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalSemaphoreProperties(args->physicalDevice,
                                                    args->pExternalSemaphoreInfo,
                                                    args->pExternalSemaphoreProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalFenceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceExternalFenceProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalFenceProperties(
      args->physicalDevice, args->pExternalFenceInfo, args->pExternalFenceProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCalibrateableTimeDomainsKHR(
      args->physicalDevice, args->pTimeDomainCount, args->pTimeDomains);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCooperativeMatrixPropertiesKHR(
      args->physicalDevice, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceFragmentShadingRatesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFragmentShadingRatesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceFragmentShadingRatesKHR(
      args->physicalDevice, args->pFragmentShadingRateCount, args->pFragmentShadingRates);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceMultisamplePropertiesEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceMultisamplePropertiesEXT_args_handle(args);
   vk->GetPhysicalDeviceMultisamplePropertiesEXT(args->physicalDevice, args->samples,
                                                 args->pMultisampleProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceDescriptorSizeEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceDescriptorSizeEXT_args_handle(args);
   args->ret =
      vk->GetPhysicalDeviceDescriptorSizeEXT(args->physicalDevice, args->descriptorType);
}

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkEnumeratePhysicalDevices =
      vkr_dispatch_vkEnumeratePhysicalDevices;
   dispatch->dispatch_vkEnumeratePhysicalDeviceGroups =
      vkr_dispatch_vkEnumeratePhysicalDeviceGroups;
   dispatch->dispatch_vkEnumerateDeviceExtensionProperties =
      vkr_dispatch_vkEnumerateDeviceExtensionProperties;
   dispatch->dispatch_vkEnumerateDeviceLayerProperties = NULL;

   dispatch->dispatch_vkGetPhysicalDeviceFeatures =
      vkr_dispatch_vkGetPhysicalDeviceFeatures;
   dispatch->dispatch_vkGetPhysicalDeviceProperties =
      vkr_dispatch_vkGetPhysicalDeviceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFeatures2 =
      vkr_dispatch_vkGetPhysicalDeviceFeatures2;
   dispatch->dispatch_vkGetPhysicalDeviceProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceExternalBufferProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties;
   dispatch->dispatch_vkGetMemoryFdKHR = NULL;
   dispatch->dispatch_vkGetMemoryFdPropertiesKHR = NULL;
   dispatch->dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties;
   dispatch->dispatch_vkGetPhysicalDeviceExternalFenceProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR =
      vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR;

   /* VK_KHR_cooperative_matrix */
   dispatch->dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR =
      vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR;

   /* VK_KHR_fragment_shading_rate */
   dispatch->dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR =
      vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR;

   /* VK_EXT_sample_locations */
   dispatch->dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT =
      vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT;

   /* VK_EXT_descriptor_heap */
   dispatch->dispatch_vkGetPhysicalDeviceDescriptorSizeEXT =
      vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT;
}
