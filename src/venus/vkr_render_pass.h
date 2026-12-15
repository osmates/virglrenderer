/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_RENDER_PASS_H
#define VKR_RENDER_PASS_H

#include "vkr_common.h"

struct vkr_render_pass {
   struct vkr_object base;

   uint32_t attachment_count;
   uint32_t subpass_count;
};
VKR_DEFINE_OBJECT_CAST(render_pass, VK_OBJECT_TYPE_RENDER_PASS, VkRenderPass)

struct vkr_framebuffer {
   struct vkr_object base;

   /* 0 for an imageless one, whose attachments come with the render pass */
   uint32_t attachment_count;
};
VKR_DEFINE_OBJECT_CAST(framebuffer, VK_OBJECT_TYPE_FRAMEBUFFER, VkFramebuffer)

void
vkr_context_init_render_pass_dispatch(struct vkr_context *ctx);

void
vkr_context_init_framebuffer_dispatch(struct vkr_context *ctx);

#endif /* VKR_RENDER_PASS_H */
