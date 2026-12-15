/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_render_pass.h"

#include "vkr_physical_device.h"
#include "vkr_render_pass_gen.h"

static bool
vkr_attachment_fits(uint32_t attachment, uint32_t attachment_count)
{
   return attachment < attachment_count || attachment == VK_ATTACHMENT_UNUSED;
}

static bool
vkr_subpass_dependency_fits(uint32_t src_subpass,
                            uint32_t dst_subpass,
                            VkDependencyFlags flags,
                            uint32_t subpass_count)
{
   const bool external = !(flags & VK_DEPENDENCY_VIEW_LOCAL_BIT);
   return (src_subpass < subpass_count ||
           (external && src_subpass == VK_SUBPASS_EXTERNAL)) &&
          (dst_subpass < subpass_count ||
           (external && dst_subpass == VK_SUBPASS_EXTERNAL));
}

static bool
vkr_render_pass_info_fits(const struct vkr_device *dev,
                          const VkRenderPassCreateInfo *info)
{
   const uint32_t max_colors =
      dev->physical_device->properties.limits.maxColorAttachments;

   for (uint32_t i = 0; i < info->subpassCount; i++) {
      const VkSubpassDescription *subpass = &info->pSubpasses[i];
      if (subpass->colorAttachmentCount > max_colors)
         return false;
      for (uint32_t j = 0; j < subpass->inputAttachmentCount; j++) {
         if (!vkr_attachment_fits(subpass->pInputAttachments[j].attachment,
                                  info->attachmentCount))
            return false;
      }
   }

   for (uint32_t i = 0; i < info->dependencyCount; i++) {
      const VkSubpassDependency *dep = &info->pDependencies[i];
      if (!vkr_subpass_dependency_fits(dep->srcSubpass, dep->dstSubpass,
                                       dep->dependencyFlags, info->subpassCount))
         return false;
   }

   const VkRenderPassMultiviewCreateInfo *multiview =
      vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO);
   if (multiview) {
      if (multiview->subpassCount && multiview->subpassCount != info->subpassCount)
         return false;
      if (multiview->dependencyCount &&
          multiview->dependencyCount != info->dependencyCount)
         return false;
   }

   const VkRenderPassInputAttachmentAspectCreateInfo *aspects = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO);
   for (uint32_t i = 0; aspects && i < aspects->aspectReferenceCount; i++) {
      const VkInputAttachmentAspectReference *ref = &aspects->pAspectReferences[i];
      if (ref->subpass >= info->subpassCount ||
          ref->inputAttachmentIndex >=
             info->pSubpasses[ref->subpass].inputAttachmentCount)
         return false;
   }

   return info->subpassCount;
}

static bool
vkr_render_pass_info2_fits(const struct vkr_device *dev,
                           const VkRenderPassCreateInfo2 *info)
{
   const uint32_t max_colors =
      dev->physical_device->properties.limits.maxColorAttachments;

   for (uint32_t i = 0; i < info->subpassCount; i++) {
      const VkSubpassDescription2 *subpass = &info->pSubpasses[i];
      if (subpass->colorAttachmentCount > max_colors)
         return false;
      for (uint32_t j = 0; j < subpass->inputAttachmentCount; j++) {
         if (!vkr_attachment_fits(subpass->pInputAttachments[j].attachment,
                                  info->attachmentCount))
            return false;
      }
   }

   for (uint32_t i = 0; i < info->dependencyCount; i++) {
      const VkSubpassDependency2 *dep = &info->pDependencies[i];
      if (!vkr_subpass_dependency_fits(dep->srcSubpass, dep->dstSubpass,
                                       dep->dependencyFlags, info->subpassCount))
         return false;
   }

   return info->subpassCount;
}

static void
vkr_dispatch_vkCreateRenderPass(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkCreateRenderPass *args)
{
   const struct vkr_device *dev = vkr_device_from_handle(args->device);

   if (!vkr_render_pass_info_fits(dev, args->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   struct vkr_render_pass *pass = vkr_render_pass_create_and_add(dispatch->data, args);
   if (!pass)
      return;

   pass->attachment_count = args->pCreateInfo->attachmentCount;
   pass->subpass_count = args->pCreateInfo->subpassCount;
}

static void
vkr_dispatch_vkCreateRenderPass2(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkCreateRenderPass2 *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_render_pass_info2_fits(dev, args->pCreateInfo)) {
      vkr_context_set_fatal(ctx);
      return;
   }

   struct vkr_render_pass *pass = vkr_context_alloc_object(
      ctx, sizeof(*pass), VK_OBJECT_TYPE_RENDER_PASS, args->pRenderPass);
   if (!pass) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }

   vn_replace_vkCreateRenderPass2_args_handle(args);
   args->ret = vk->CreateRenderPass2(args->device, args->pCreateInfo, NULL,
                                     &pass->base.handle.render_pass);
   if (args->ret != VK_SUCCESS) {
      free(pass);
      return;
   }

   pass->attachment_count = args->pCreateInfo->attachmentCount;
   pass->subpass_count = args->pCreateInfo->subpassCount;

   vkr_device_add_object(ctx, dev, &pass->base);
}

static void
vkr_dispatch_vkDestroyRenderPass(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkDestroyRenderPass *args)
{
   vkr_render_pass_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetRenderAreaGranularity(UNUSED struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkGetRenderAreaGranularity *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRenderAreaGranularity_args_handle(args);
   vk->GetRenderAreaGranularity(args->device, args->renderPass, args->pGranularity);
}

static void
vkr_dispatch_vkGetRenderingAreaGranularity(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRenderingAreaGranularity *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRenderingAreaGranularity_args_handle(args);
   vk->GetRenderingAreaGranularity(args->device, args->pRenderingAreaInfo,
                                   args->pGranularity);
}

static void
vkr_dispatch_vkCreateFramebuffer(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkCreateFramebuffer *args)
{
   const VkFramebufferCreateInfo *info = args->pCreateInfo;
   const bool imageless = info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT;

   if (!imageless && info->attachmentCount && !info->pAttachments) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   struct vkr_framebuffer *fb = vkr_framebuffer_create_and_add(dispatch->data, args);
   if (fb && !imageless)
      fb->attachment_count = info->attachmentCount;
}

static void
vkr_dispatch_vkDestroyFramebuffer(struct vn_dispatch_context *dispatch,
                                  struct vn_command_vkDestroyFramebuffer *args)
{
   vkr_framebuffer_destroy_and_remove(dispatch->data, args);
}

void
vkr_context_init_render_pass_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateRenderPass = vkr_dispatch_vkCreateRenderPass;
   dispatch->dispatch_vkCreateRenderPass2 = vkr_dispatch_vkCreateRenderPass2;
   dispatch->dispatch_vkDestroyRenderPass = vkr_dispatch_vkDestroyRenderPass;
   dispatch->dispatch_vkGetRenderAreaGranularity =
      vkr_dispatch_vkGetRenderAreaGranularity;
   dispatch->dispatch_vkGetRenderingAreaGranularity =
      vkr_dispatch_vkGetRenderingAreaGranularity;
}

void
vkr_context_init_framebuffer_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateFramebuffer = vkr_dispatch_vkCreateFramebuffer;
   dispatch->dispatch_vkDestroyFramebuffer = vkr_dispatch_vkDestroyFramebuffer;
}
