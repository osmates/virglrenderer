/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_image.h"

#include "vkr_image_gen.h"
#include "vkr_physical_device.h"

static void
vkr_image_fix_external_info(const struct vkr_device *dev, const VkImageCreateInfo *info)
{
   VkExternalMemoryImageCreateInfo *external_info =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   if (external_info)
      external_info->handleTypes = vkr_physical_device_host_handle_types(
         dev->physical_device, external_info->handleTypes);
}

/* Drivers keep an array of mip levels that fits their largest image. */
static bool
vkr_image_info_fits(const struct vkr_device *dev, const VkImageCreateInfo *info)
{
   const VkPhysicalDeviceLimits *limits = &dev->physical_device->properties.limits;
   const uint32_t max_size =
      MAX3(limits->maxImageDimension1D, limits->maxImageDimension2D,
           MAX2(limits->maxImageDimension3D, limits->maxImageDimensionCube));
   const uint32_t size =
      MAX3(info->extent.width, info->extent.height, info->extent.depth);
   return size <= max_size && info->mipLevels <= util_last_bit(size);
}

/* Host pointer import backs the guest's host-visible memory types, and drivers bind only
 * linear images to a host pointer.
 */
static void
vkr_image_fix_memory_types(const struct vkr_device *dev,
                           VkImageTiling tiling,
                           uint32_t *mem_type_bits)
{
   const struct vkr_physical_device *physical_dev = dev->physical_device;
   const VkPhysicalDeviceMemoryProperties *props = &physical_dev->memory_properties;

   vkr_physical_device_mem_type_spoof(physical_dev, mem_type_bits);
   if (!physical_dev->use_host_ptr_import || tiling != VK_IMAGE_TILING_OPTIMAL)
      return;

   uint32_t imported = 0;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      if (props->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
         imported |= 1u << i;
   }
   if (*mem_type_bits & ~imported)
      *mem_type_bits &= ~imported;
}

static void
vkr_dispatch_vkCreateImage(struct vn_dispatch_context *dispatch,
                           struct vn_command_vkCreateImage *args)
{
   /* XXX If VkExternalMemoryImageCreateInfo is chained by the app, all is
    * good.  If it is not chained, we might still bind an external memory to
    * the image, because vkr_dispatch_vkAllocateMemory makes any HOST_VISIBLE
    * memory external.  That is a spec violation.
    *
    * The discussions in vkr_dispatch_vkCreateBuffer are applicable to both
    * buffers and images.  Additionally, drivers usually use
    * VkExternalMemoryImageCreateInfo to pick a well-defined image layout for
    * interoperability with foreign queues.  However, a well-defined layout
    * might not exist for some images.  When it does, it might still require a
    * dedicated allocation or might have a degraded performance.
    *
    * On the other hand, binding an external memory to an image created
    * without VkExternalMemoryImageCreateInfo usually works.  Yes, it will
    * explode if the external memory is accessed by foreign queues due to the
    * lack of a well-defined image layout.  But we never end up in that
    * situation because the app does not consider the memory external.
    */

   struct vkr_device *dev = vkr_device_from_handle(args->device);
   const VkImageCreateInfo *info = args->pCreateInfo;

   if (!vkr_image_info_fits(dev, info)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vkr_image_fix_external_info(dev, info);

   struct vkr_image *img = vkr_image_create_and_add(dispatch->data, args);
   if (!img)
      return;

   img->type = info->imageType;
   img->format = info->format;
   img->tiling = info->tiling;
   img->extent = info->extent;
   img->mip_levels = info->mipLevels;
   img->array_layers = info->arrayLayers;
}

static void
vkr_dispatch_vkDestroyImage(struct vn_dispatch_context *dispatch,
                            struct vn_command_vkDestroyImage *args)
{
   vkr_image_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetImageMemoryRequirements(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
   const struct vkr_image *img = vkr_image_from_handle(args->image);
   if (!img) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkGetImageMemoryRequirements_args_handle(args);
   vk->GetImageMemoryRequirements(args->device, args->image, args->pMemoryRequirements);
   vkr_image_fix_memory_types(dev, img->tiling,
                              &args->pMemoryRequirements->memoryTypeBits);
}

static void
vkr_dispatch_vkGetImageMemoryRequirements2(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
   const struct vkr_image *img = vkr_image_from_handle(args->pInfo->image);
   if (!img) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkGetImageMemoryRequirements2_args_handle(args);
   vk->GetImageMemoryRequirements2(args->device, args->pInfo, args->pMemoryRequirements);
   vkr_image_fix_memory_types(
      dev, img->tiling, &args->pMemoryRequirements->memoryRequirements.memoryTypeBits);
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements_args_handle(args);
   vk->GetImageSparseMemoryRequirements(args->device, args->image,
                                        args->pSparseMemoryRequirementCount,
                                        args->pSparseMemoryRequirements);
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements2_args_handle(args);
   vk->GetImageSparseMemoryRequirements2(args->device, args->pInfo,
                                         args->pSparseMemoryRequirementCount,
                                         args->pSparseMemoryRequirements);
}

static void
vkr_dispatch_vkBindImageMemory(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkBindImageMemory *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkBindImageMemory_args_handle(args);
   args->ret =
      vk->BindImageMemory(args->device, args->image, args->memory, args->memoryOffset);

   /* the guest doesn't wait for the result, and would use the image */
   if (args->ret != VK_SUCCESS)
      vkr_context_set_fatal(dispatch->data);
}

static void
vkr_dispatch_vkBindImageMemory2(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkBindImageMemory2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkBindImageMemory2_args_handle(args);
   args->ret = vk->BindImageMemory2(args->device, args->bindInfoCount, args->pBindInfos);

   if (args->ret != VK_SUCCESS)
      vkr_context_set_fatal(dispatch->data);
}

static void
vkr_dispatch_vkGetImageSubresourceLayout(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSubresourceLayout_args_handle(args);
   vk->GetImageSubresourceLayout(args->device, args->image, args->pSubresource,
                                 args->pLayout);
}

static void
vkr_dispatch_vkGetImageSubresourceLayout2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSubresourceLayout2_args_handle(args);
   vk->GetImageSubresourceLayout2(args->device, args->image, args->pSubresource,
                                  args->pLayout);
}

static void
vkr_dispatch_vkGetDeviceImageSubresourceLayout(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_image_info_fits(dev, args->pInfo->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkGetDeviceImageSubresourceLayout_args_handle(args);
   vk->GetDeviceImageSubresourceLayout(args->device, args->pInfo, args->pLayout);
}

static void
vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageDrmFormatModifierPropertiesEXT *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageDrmFormatModifierPropertiesEXT_args_handle(args);
   args->ret = vk->GetImageDrmFormatModifierPropertiesEXT(args->device, args->image,
                                                          args->pProperties);
}

static uint32_t
vkr_format_get_plane_count(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
   case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM:
   case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM:
   case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16:
   case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
   case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
   case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM:
   case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM:
   case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM:
      return 3;
   case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
   case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM:
   case VK_FORMAT_G8_B8R8_2PLANE_444_UNORM:
   case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
   case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
   case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16:
   case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16:
   case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM:
   case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM:
   case VK_FORMAT_G16_B16R16_2PLANE_444_UNORM:
      return 2;
   default:
      return 1;
   }
}

static VkImageAspectFlags
vkr_format_get_aspects(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D32_SFLOAT:
      return VK_IMAGE_ASPECT_DEPTH_BIT;
   case VK_FORMAT_S8_UINT:
      return VK_IMAGE_ASPECT_STENCIL_BIT;
   case VK_FORMAT_D16_UNORM_S8_UINT:
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   default:
      break;
   }

   switch (vkr_format_get_plane_count(format)) {
   case 3:
      return VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT |
             VK_IMAGE_ASPECT_PLANE_2_BIT;
   case 2:
      return VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT;
   default:
      return VK_IMAGE_ASPECT_COLOR_BIT;
   }
}

/* Drivers keep an array entry for each bit. */
static bool
vkr_image_aspects_fit(const struct vkr_image *img, VkImageAspectFlags aspects)
{
   return aspects && !(aspects & ~vkr_format_get_aspects(img->format)) &&
          (util_bitcount(aspects) == 1 ||
           aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
}

/* 0 for a view whose aspects or format the image doesn't have */
static uint32_t
vkr_image_view_planes(const struct vkr_image *img, const VkImageViewCreateInfo *info)
{
   const VkImageAspectFlags aspects = info->subresourceRange.aspectMask;
   const uint32_t image_planes = vkr_format_get_plane_count(img->format);

   if (image_planes > 1 && aspects == VK_IMAGE_ASPECT_COLOR_BIT)
      return info->format == img->format ? image_planes : 0;
   if (!vkr_image_aspects_fit(img, aspects) ||
       vkr_format_get_plane_count(info->format) != 1)
      return 0;
   if ((aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) &&
       info->format != img->format)
      return 0;
   return 1;
}

static bool
vkr_subresources_fit(uint32_t first, uint32_t count, uint32_t size)
{
   STATIC_ASSERT(VK_REMAINING_MIP_LEVELS == VK_REMAINING_ARRAY_LAYERS);
   return count == VK_REMAINING_MIP_LEVELS ? first < size
                                           : count && vkr_range_fits(first, count, size);
}

bool
vkr_image_layers_fit(const struct vkr_image *img, const VkImageSubresourceLayers *layers)
{
   return img && vkr_image_aspects_fit(img, layers->aspectMask) &&
          layers->mipLevel < img->mip_levels &&
          vkr_subresources_fit(layers->baseArrayLayer, layers->layerCount,
                               img->array_layers);
}

bool
vkr_image_ranges_fit(const struct vkr_image *img,
                     const VkImageSubresourceRange *ranges,
                     uint32_t count)
{
   if (!img)
      return false;

   for (uint32_t i = 0; i < count; i++) {
      if (!vkr_image_aspects_fit(img, ranges[i].aspectMask) ||
          !vkr_subresources_fit(ranges[i].baseMipLevel, ranges[i].levelCount,
                                img->mip_levels) ||
          !vkr_subresources_fit(ranges[i].baseArrayLayer, ranges[i].layerCount,
                                img->array_layers))
         return false;
   }
   return true;
}

static bool
vkr_image_view_range_fits(const struct vkr_image *img, const VkImageViewCreateInfo *info)
{
   const VkImageSubresourceRange *range = &info->subresourceRange;
   const bool slices =
      img->type == VK_IMAGE_TYPE_3D && (info->viewType == VK_IMAGE_VIEW_TYPE_2D ||
                                        info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY);

   if (!vkr_subresources_fit(range->baseMipLevel, range->levelCount, img->mip_levels))
      return false;
   return vkr_subresources_fit(
      range->baseArrayLayer, range->layerCount,
      slices ? u_minify(img->extent.depth, range->baseMipLevel) : img->array_layers);
}

static void
vkr_dispatch_vkCreateImageView(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkCreateImageView *args)
{
   const VkImageViewCreateInfo *info = args->pCreateInfo;
   const struct vkr_image *img = vkr_image_from_handle(info->image);
   const uint32_t plane_count = img ? vkr_image_view_planes(img, info) : 0;

   if (!plane_count || !vkr_image_view_range_fits(img, info)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   struct vkr_image_view *view = vkr_image_view_create_and_add(dispatch->data, args);
   if (view)
      view->plane_count = plane_count;
}

static void
vkr_dispatch_vkDestroyImageView(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkDestroyImageView *args)
{
   vkr_image_view_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSampler(struct vn_dispatch_context *dispatch,
                             struct vn_command_vkCreateSampler *args)
{
   const VkSamplerYcbcrConversionInfo *conversion_info = vkr_find_struct(
      args->pCreateInfo->pNext, VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO);
   const struct vkr_sampler_ycbcr_conversion *conversion =
      conversion_info
         ? vkr_sampler_ycbcr_conversion_from_handle(conversion_info->conversion)
         : NULL;

   /* Only a format with several planes may filter chroma in its own way, and drivers have
    * no room for the second filter of another.
    */
   if (conversion && conversion->plane_count == 1 &&
       (args->pCreateInfo->magFilter != conversion->chroma_filter ||
        args->pCreateInfo->minFilter != conversion->chroma_filter)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   struct vkr_sampler *sampler = vkr_sampler_create_and_add(dispatch->data, args);
   if (sampler && conversion)
      sampler->plane_count = conversion->plane_count;
}

static void
vkr_dispatch_vkDestroySampler(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkDestroySampler *args)
{
   vkr_sampler_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateSamplerYcbcrConversion *args)
{
   const VkSamplerYcbcrConversionCreateInfo *info = args->pCreateInfo;

   struct vkr_sampler_ycbcr_conversion *conversion =
      vkr_sampler_ycbcr_conversion_create_and_add(dispatch->data, args);
   if (!conversion)
      return;

   conversion->plane_count = vkr_format_get_plane_count(info->format);
   conversion->chroma_filter = info->chromaFilter;
}

static void
vkr_dispatch_vkDestroySamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkDestroySamplerYcbcrConversion *args)
{
   vkr_sampler_ycbcr_conversion_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetDeviceImageMemoryRequirements(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_image_info_fits(dev, args->pInfo->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vkr_image_fix_external_info(dev, args->pInfo->pCreateInfo);
   vn_replace_vkGetDeviceImageMemoryRequirements_args_handle(args);
   vk->GetDeviceImageMemoryRequirements(args->device, args->pInfo,
                                        args->pMemoryRequirements);
   vkr_image_fix_memory_types(
      dev, args->pInfo->pCreateInfo->tiling,
      &args->pMemoryRequirements->memoryRequirements.memoryTypeBits);
}

static void
vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_image_info_fits(dev, args->pInfo->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkGetDeviceImageSparseMemoryRequirements_args_handle(args);
   vk->GetDeviceImageSparseMemoryRequirements(args->device, args->pInfo,
                                              args->pSparseMemoryRequirementCount,
                                              args->pSparseMemoryRequirements);
}

void
vkr_context_init_image_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImage = vkr_dispatch_vkCreateImage;
   dispatch->dispatch_vkDestroyImage = vkr_dispatch_vkDestroyImage;
   dispatch->dispatch_vkGetImageMemoryRequirements =
      vkr_dispatch_vkGetImageMemoryRequirements;
   dispatch->dispatch_vkGetImageMemoryRequirements2 =
      vkr_dispatch_vkGetImageMemoryRequirements2;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements =
      vkr_dispatch_vkGetImageSparseMemoryRequirements;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements2 =
      vkr_dispatch_vkGetImageSparseMemoryRequirements2;
   dispatch->dispatch_vkBindImageMemory = vkr_dispatch_vkBindImageMemory;
   dispatch->dispatch_vkBindImageMemory2 = vkr_dispatch_vkBindImageMemory2;
   dispatch->dispatch_vkGetImageSubresourceLayout =
      vkr_dispatch_vkGetImageSubresourceLayout;
   dispatch->dispatch_vkGetImageSubresourceLayout2 =
      vkr_dispatch_vkGetImageSubresourceLayout2;
   dispatch->dispatch_vkGetDeviceImageSubresourceLayout =
      vkr_dispatch_vkGetDeviceImageSubresourceLayout;

   dispatch->dispatch_vkGetImageDrmFormatModifierPropertiesEXT =
      vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT;
   dispatch->dispatch_vkGetDeviceImageMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageMemoryRequirements;
   dispatch->dispatch_vkGetDeviceImageSparseMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements;
}

void
vkr_context_init_image_view_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImageView = vkr_dispatch_vkCreateImageView;
   dispatch->dispatch_vkDestroyImageView = vkr_dispatch_vkDestroyImageView;
}

void
vkr_context_init_sampler_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSampler = vkr_dispatch_vkCreateSampler;
   dispatch->dispatch_vkDestroySampler = vkr_dispatch_vkDestroySampler;
}

void
vkr_context_init_sampler_ycbcr_conversion_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSamplerYcbcrConversion =
      vkr_dispatch_vkCreateSamplerYcbcrConversion;
   dispatch->dispatch_vkDestroySamplerYcbcrConversion =
      vkr_dispatch_vkDestroySamplerYcbcrConversion;
}
