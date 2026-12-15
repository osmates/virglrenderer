/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_IMAGE_H
#define VKR_IMAGE_H

#include "vkr_common.h"

struct vkr_image {
   struct vkr_object base;

   VkImageType type;
   VkFormat format;
   VkImageTiling tiling;
   VkExtent3D extent;
   uint32_t mip_levels;
   uint32_t array_layers;
};
VKR_DEFINE_OBJECT_CAST(image, VK_OBJECT_TYPE_IMAGE, VkImage)

uint32_t
vkr_format_get_plane_count(VkFormat format);

/* of a copy, a blit or a resolve */
bool
vkr_image_layers_fit(const struct vkr_image *img, const VkImageSubresourceLayers *layers);

/* of a clear */
bool
vkr_image_ranges_fit(const struct vkr_image *img,
                     const VkImageSubresourceRange *ranges,
                     uint32_t count);

struct vkr_image_view {
   struct vkr_object base;

   uint32_t plane_count;
};
VKR_DEFINE_OBJECT_CAST(image_view, VK_OBJECT_TYPE_IMAGE_VIEW, VkImageView)

struct vkr_sampler {
   struct vkr_object base;

   /* of its conversion's format, 0 without a conversion */
   uint32_t plane_count;
};
VKR_DEFINE_OBJECT_CAST(sampler, VK_OBJECT_TYPE_SAMPLER, VkSampler)

struct vkr_sampler_ycbcr_conversion {
   struct vkr_object base;

   uint32_t plane_count;
   VkFilter chroma_filter;
};
VKR_DEFINE_OBJECT_CAST(sampler_ycbcr_conversion,
                       VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION,
                       VkSamplerYcbcrConversion)

void
vkr_context_init_image_dispatch(struct vkr_context *ctx);

void
vkr_context_init_image_view_dispatch(struct vkr_context *ctx);

void
vkr_context_init_sampler_dispatch(struct vkr_context *ctx);

void
vkr_context_init_sampler_ycbcr_conversion_dispatch(struct vkr_context *ctx);

#endif /* VKR_IMAGE_H */
