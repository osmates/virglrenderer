/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_DESCRIPTOR_SET_H
#define VKR_DESCRIPTOR_SET_H

#include "vkr_common.h"

#include "vkr_context.h"

struct vkr_descriptor_binding {
   uint32_t binding;
   uint32_t count;
   /* the types a write may have, from vkr_descriptor_type_bit */
   uint32_t types;
   uint32_t plane_count;
};

/* Pipeline layouts and sets may outlive the VkDescriptorSetLayout. */
struct vkr_descriptor_layout {
   atomic_uint refcount;

   bool push;
   /* the last binding has the count its set was allocated with */
   bool variable;
   uint32_t dynamic_count;
   /* the descriptors outside a binding of a variable count */
   uint32_t fixed_count;

   /* sorted by binding */
   uint32_t binding_count;
   struct vkr_descriptor_binding bindings[];
};

struct vkr_descriptor_set_layout {
   struct vkr_object base;

   struct vkr_descriptor_layout *layout;
};
VKR_DEFINE_OBJECT_CAST(descriptor_set_layout,
                       VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
                       VkDescriptorSetLayout)

struct vkr_descriptor_pool {
   struct vkr_object base;

   VkDescriptorPoolCreateFlags flags;

   struct list_head descriptor_sets;
};
VKR_DEFINE_OBJECT_CAST(descriptor_pool, VK_OBJECT_TYPE_DESCRIPTOR_POOL, VkDescriptorPool)

struct vkr_descriptor_set {
   struct vkr_object base;

   struct vkr_device *device;

   struct vkr_descriptor_layout *layout;
   uint32_t variable_count;
};
VKR_DEFINE_OBJECT_CAST(descriptor_set, VK_OBJECT_TYPE_DESCRIPTOR_SET, VkDescriptorSet)

struct vkr_descriptor_update_template {
   struct vkr_object base;
};
VKR_DEFINE_OBJECT_CAST(descriptor_update_template,
                       VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE,
                       VkDescriptorUpdateTemplate)

void
vkr_context_init_descriptor_set_layout_dispatch(struct vkr_context *ctx);

void
vkr_context_init_descriptor_pool_dispatch(struct vkr_context *ctx);

void
vkr_context_init_descriptor_set_dispatch(struct vkr_context *ctx);

void
vkr_context_init_descriptor_update_template_dispatch(struct vkr_context *ctx);

static inline struct vkr_descriptor_layout *
vkr_descriptor_layout_ref(struct vkr_descriptor_layout *layout)
{
   if (layout)
      atomic_fetch_add(&layout->refcount, 1);
   return layout;
}

static inline void
vkr_descriptor_layout_unref(struct vkr_descriptor_layout *layout)
{
   if (layout && atomic_fetch_sub(&layout->refcount, 1) == 1)
      free(layout);
}

bool
vkr_descriptor_writes_fit(const struct vkr_descriptor_layout *layout,
                          const VkWriteDescriptorSet *writes,
                          uint32_t write_count);

static inline void
vkr_descriptor_sets_release(struct list_head *sets)
{
   list_for_each_entry (struct vkr_descriptor_set, set, sets, base.track_head)
      vkr_descriptor_layout_unref(set->layout);
}

static inline void
vkr_descriptor_pool_release(struct vkr_context *ctx, struct vkr_descriptor_pool *pool)
{
   vkr_descriptor_sets_release(&pool->descriptor_sets);
   vkr_context_remove_objects(ctx, &pool->descriptor_sets);
}

#endif /* VKR_DESCRIPTOR_SET_H */
