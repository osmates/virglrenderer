/*
 * Copyright 2025 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_host_copy.h"

#include "vn_protocol_renderer_host_copy.h"

#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_image.h"

struct vkr_format_block {
   uint32_t size;
   uint32_t width;
   uint32_t height;
};

struct vkr_planar_format {
   VkFormat format;
   uint32_t component_size;
   uint32_t chroma_width_shift;
   uint32_t chroma_height_shift;
};

/* NULL for a format with one plane */
static const struct vkr_planar_format *
vkr_format_get_planar(VkFormat format)
{
   static const struct vkr_planar_format planar[] = {
      { VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM, 1, 1, 1 },
      { VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 1, 1, 1 },
      { VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM, 1, 1, 0 },
      { VK_FORMAT_G8_B8R8_2PLANE_422_UNORM, 1, 1, 0 },
      { VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM, 1, 0, 0 },
      { VK_FORMAT_G8_B8R8_2PLANE_444_UNORM, 1, 0, 0 },
      { VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16, 2, 1, 1 },
      { VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, 2, 1, 1 },
      { VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16, 2, 1, 0 },
      { VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16, 2, 1, 0 },
      { VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16, 2, 0, 0 },
      { VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16, 2, 0, 0 },
      { VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16, 2, 1, 1 },
      { VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16, 2, 1, 1 },
      { VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16, 2, 1, 0 },
      { VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16, 2, 1, 0 },
      { VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16, 2, 0, 0 },
      { VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16, 2, 0, 0 },
      { VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM, 2, 1, 1 },
      { VK_FORMAT_G16_B16R16_2PLANE_420_UNORM, 2, 1, 1 },
      { VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM, 2, 1, 0 },
      { VK_FORMAT_G16_B16R16_2PLANE_422_UNORM, 2, 1, 0 },
      { VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM, 2, 0, 0 },
      { VK_FORMAT_G16_B16R16_2PLANE_444_UNORM, 2, 0, 0 },
   };

   for (uint32_t i = 0; i < ARRAY_SIZE(planar); i++) {
      if (planar[i].format == format)
         return &planar[i];
   }
   return NULL;
}

/* size 0 for a format that can't be copied on the host */
static struct vkr_format_block
vkr_format_get_block(VkFormat format, VkImageAspectFlags aspect)
{
   static const struct {
      VkFormat last;
      uint32_t size;
   } texels[] = {
      { VK_FORMAT_UNDEFINED, 0 },
      { VK_FORMAT_R4G4_UNORM_PACK8, 1 },
      { VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2 },
      { VK_FORMAT_R8_SRGB, 1 },
      { VK_FORMAT_R8G8_SRGB, 2 },
      { VK_FORMAT_B8G8R8_SRGB, 3 },
      { VK_FORMAT_A2B10G10R10_SINT_PACK32, 4 },
      { VK_FORMAT_R16_SFLOAT, 2 },
      { VK_FORMAT_R16G16_SFLOAT, 4 },
      { VK_FORMAT_R16G16B16_SFLOAT, 6 },
      { VK_FORMAT_R16G16B16A16_SFLOAT, 8 },
      { VK_FORMAT_R32_SFLOAT, 4 },
      { VK_FORMAT_R32G32_SFLOAT, 8 },
      { VK_FORMAT_R32G32B32_SFLOAT, 12 },
      { VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
      { VK_FORMAT_R64_SFLOAT, 8 },
      { VK_FORMAT_R64G64_SFLOAT, 16 },
      { VK_FORMAT_R64G64B64_SFLOAT, 24 },
      { VK_FORMAT_R64G64B64A64_SFLOAT, 32 },
      { VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 4 },
      { VK_FORMAT_D16_UNORM, 2 },
      { VK_FORMAT_D32_SFLOAT, 4 },
      { VK_FORMAT_S8_UINT, 1 },
   };
   static const struct {
      VkFormat last;
      uint32_t size;
   } blocks_4x4[] = {
      { VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8 },
      { VK_FORMAT_BC3_SRGB_BLOCK, 16 },
      { VK_FORMAT_BC4_SNORM_BLOCK, 8 },
      { VK_FORMAT_BC7_SRGB_BLOCK, 16 },
      { VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, 8 },
      { VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, 16 },
      { VK_FORMAT_EAC_R11_SNORM_BLOCK, 8 },
      { VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 16 },
   };
   static const uint8_t astc[][2] = {
      { 4, 4 }, { 5, 4 },  { 5, 5 },  { 6, 5 },  { 6, 6 },   { 8, 5 },   { 8, 6 },
      { 8, 8 }, { 10, 5 }, { 10, 6 }, { 10, 8 }, { 10, 10 }, { 12, 10 }, { 12, 12 },
   };

   switch (format) {
   case VK_FORMAT_D16_UNORM_S8_UINT:
      return (struct vkr_format_block){ aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 2, 1,
                                        1 };
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return (struct vkr_format_block){ aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 4, 1,
                                        1 };
   case VK_FORMAT_A8_UNORM:
      return (struct vkr_format_block){ 1, 1, 1 };
   case VK_FORMAT_A4R4G4B4_UNORM_PACK16:
   case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
   case VK_FORMAT_A1B5G5R5_UNORM_PACK16:
      return (struct vkr_format_block){ 2, 1, 1 };
   default:
      break;
   }

   const struct vkr_planar_format *planar = vkr_format_get_planar(format);
   if (planar) {
      const bool two_components =
         aspect == VK_IMAGE_ASPECT_PLANE_1_BIT && vkr_format_get_plane_count(format) == 2;
      return (struct vkr_format_block){ planar->component_size << two_components, 1, 1 };
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(texels); i++) {
      if (format <= texels[i].last)
         return (struct vkr_format_block){ texels[i].size, 1, 1 };
   }
   if (format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK) {
      for (uint32_t i = 0; i < ARRAY_SIZE(blocks_4x4); i++) {
         if (format <= blocks_4x4[i].last)
            return (struct vkr_format_block){ blocks_4x4[i].size, 4, 4 };
      }
   }

   uint32_t index = UINT32_MAX;
   if (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK &&
       format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
      index = (format - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2;
   else if (format >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK &&
            format <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK)
      index = format - VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK;
   if (index < ARRAY_SIZE(astc))
      return (struct vkr_format_block){ 16, astc[index][0], astc[index][1] };

   return (struct vkr_format_block){ 0 };
}

static bool
vkr_image_region_fits(const struct vkr_image *img,
                      const VkImageSubresourceLayers *layers,
                      const VkOffset3D *offset,
                      const VkExtent3D *extent)
{
   /* depth and stencil have a texel size each */
   if (!vkr_image_layers_fit(img, layers) || util_bitcount(layers->aspectMask) != 1)
      return false;

   uint32_t width = img->extent.width;
   uint32_t height = img->extent.height;
   const struct vkr_planar_format *planar = vkr_format_get_planar(img->format);
   if (planar && layers->aspectMask != VK_IMAGE_ASPECT_PLANE_0_BIT) {
      width >>= planar->chroma_width_shift;
      height >>= planar->chroma_height_shift;
   }

   return offset->x >= 0 && offset->y >= 0 && offset->z >= 0 && extent->width &&
          extent->height && extent->depth &&
          vkr_range_fits(offset->x, extent->width, u_minify(width, layers->mipLevel)) &&
          vkr_range_fits(offset->y, extent->height, u_minify(height, layers->mipLevel)) &&
          vkr_range_fits(offset->z, extent->depth,
                         u_minify(img->extent.depth, layers->mipLevel));
}

static uint32_t
vkr_image_layer_count(const struct vkr_image *img, const VkImageSubresourceLayers *layers)
{
   return layers->layerCount == VK_REMAINING_ARRAY_LAYERS
             ? img->array_layers - layers->baseArrayLayer
             : layers->layerCount;
}

/* The images have to be alike, and a driver may go through memory it sizes by one. */
static bool
vkr_image_copies_fit(const VkCopyImageToImageInfo *info)
{
   const struct vkr_image *src = vkr_image_from_handle(info->srcImage);
   const struct vkr_image *dst = vkr_image_from_handle(info->dstImage);

   if (!src || !dst || src->format != dst->format || src->mip_levels != dst->mip_levels ||
       src->array_layers != dst->array_layers ||
       memcmp(&src->extent, &dst->extent, sizeof(src->extent)))
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageCopy2 *region = &info->pRegions[i];
      if (!vkr_image_region_fits(src, &region->srcSubresource, &region->srcOffset,
                                 &region->extent) ||
          !vkr_image_region_fits(dst, &region->dstSubresource, &region->dstOffset,
                                 &region->extent) ||
          vkr_image_layer_count(src, &region->srcSubresource) !=
             vkr_image_layer_count(dst, &region->dstSubresource) ||
          vkr_format_get_block(src->format, region->srcSubresource.aspectMask).size !=
             vkr_format_get_block(dst->format, region->dstSubresource.aspectMask).size)
         return false;
   }
   return true;
}

/* The guest sends only the bytes the copy touches, so the last row is short. */
static bool
vkr_host_copy_fits(VkImage image,
                   const VkImageSubresourceLayers *layers,
                   const VkOffset3D *offset,
                   const VkExtent3D *extent,
                   uint32_t row_length,
                   uint32_t image_height,
                   size_t data_size)
{
   const struct vkr_image *img = vkr_image_from_handle(image);
   if (!vkr_image_region_fits(img, layers, offset, extent))
      return false;

   const struct vkr_format_block block =
      vkr_format_get_block(img->format, layers->aspectMask);
   if (!block.size || (row_length && row_length < extent->width) ||
       (image_height && image_height < extent->height))
      return false;

   const uint32_t layer_count = vkr_image_layer_count(img, layers);
   const uint64_t row_size =
      DIV_ROUND_UP((uint64_t)extent->width, block.width) * block.size;
   const uint64_t rows = DIV_ROUND_UP((uint64_t)extent->height, block.height);
   const uint64_t slices = (uint64_t)layer_count * extent->depth;
   const uint64_t row_stride =
      DIV_ROUND_UP((uint64_t)(row_length ? row_length : extent->width), block.width) *
      block.size;
   const uint64_t stride_rows = DIV_ROUND_UP(
      (uint64_t)(image_height ? image_height : extent->height), block.height);

   /* drivers compute a slice in 32 bits */
   if (row_stride * stride_rows > UINT32_MAX)
      return false;

   const uint64_t slice_stride = row_stride * stride_rows;
   if (slices - 1 > data_size / slice_stride)
      return false;
   return (slices - 1) * slice_stride + (rows - 1) * row_stride + row_size <= data_size;
}

static void
vkr_dispatch_vkCopyImageToImage(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkCopyImageToImage *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_image_copies_fit(args->pCopyImageToImageInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkCopyImageToImage_args_handle(args);
   args->ret = vk->CopyImageToImage(args->device, args->pCopyImageToImageInfo);
}

static void
vkr_dispatch_vkTransitionImageLayout(UNUSED struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkTransitionImageLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkTransitionImageLayout_args_handle(args);
   args->ret =
      vk->TransitionImageLayout(args->device, args->transitionCount, args->pTransitions);
}

static void
vkr_dispatch_vkCopyImageToMemoryMESA(struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkCopyImageToMemoryMESA *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   const VkCopyImageToMemoryInfoMESA *info = args->pCopyImageToMemoryInfo;
   if (!vkr_host_copy_fits(info->srcImage, &info->imageSubresource, &info->imageOffset,
                           &info->imageExtent, info->memoryRowLength,
                           info->memoryImageHeight, args->dataSize)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   vn_replace_vkCopyImageToMemoryMESA_args_handle(args);

   const VkImageToMemoryCopy local_region = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
      .pHostPointer = args->pData,
      .memoryRowLength = info->memoryRowLength,
      .memoryImageHeight = info->memoryImageHeight,
      .imageSubresource = info->imageSubresource,
      .imageOffset = info->imageOffset,
      .imageExtent = info->imageExtent,
   };
   const VkCopyImageToMemoryInfo local_info = {
      .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
      .flags = info->flags,
      .srcImage = info->srcImage,
      .srcImageLayout = info->srcImageLayout,
      .regionCount = 1,
      .pRegions = &local_region,
   };
   args->ret = vk->CopyImageToMemory(args->device, &local_info);
}

static void
vkr_dispatch_vkCopyMemoryToImageMESA(struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkCopyMemoryToImageMESA *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   const VkCopyMemoryToImageInfoMESA *info = args->pCopyMemoryToImageInfo;
   const VkMemoryToImageCopyMESA *regions = info->pRegions;
   for (uint32_t i = 0; i < info->regionCount; i++) {
      if (!vkr_host_copy_fits(info->dstImage, &regions[i].imageSubresource,
                              &regions[i].imageOffset, &regions[i].imageExtent,
                              regions[i].memoryRowLength, regions[i].memoryImageHeight,
                              regions[i].dataSize)) {
         vkr_context_set_fatal(dispatch->data);
         return;
      }
   }

   vn_replace_vkCopyMemoryToImageMESA_args_handle(args);

   STACK_ARRAY(VkMemoryToImageCopy, local_regions, info->regionCount);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      local_regions[i] = (VkMemoryToImageCopy){
         .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
         .pHostPointer = regions[i].pData,
         .memoryRowLength = regions[i].memoryRowLength,
         .memoryImageHeight = regions[i].memoryImageHeight,
         .imageSubresource = regions[i].imageSubresource,
         .imageOffset = regions[i].imageOffset,
         .imageExtent = regions[i].imageExtent,
      };
   }

   const VkCopyMemoryToImageInfo local_info = {
      .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
      .flags = info->flags,
      .dstImage = info->dstImage,
      .dstImageLayout = info->dstImageLayout,
      .regionCount = info->regionCount,
      .pRegions = local_regions,
   };
   args->ret = vk->CopyMemoryToImage(args->device, &local_info);

   STACK_ARRAY_FINISH(local_regions);
}

void
vkr_context_init_host_copy_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCopyImageToImage = vkr_dispatch_vkCopyImageToImage;
   dispatch->dispatch_vkTransitionImageLayout = vkr_dispatch_vkTransitionImageLayout;
   dispatch->dispatch_vkCopyImageToMemoryMESA = vkr_dispatch_vkCopyImageToMemoryMESA;
   dispatch->dispatch_vkCopyMemoryToImageMESA = vkr_dispatch_vkCopyMemoryToImageMESA;
}
