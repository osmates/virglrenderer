/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_descriptor_set.h"

#include "vkr_descriptor_set_gen.h"
#include "vkr_image.h"
#include "vkr_physical_device.h"

/* Drivers size a set in 32 bits, at up to 255 bytes a descriptor. */
#define VKR_MAX_SET_DESCRIPTORS (1u << 24)

/* Drivers keep an array up to the highest binding. */
#define VKR_MAX_SET_BINDINGS (1u << 20)

#define VKR_DYNAMIC_TYPE_BITS                                                            \
   ((1u << VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) |                                  \
    (1u << VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC))
#define VKR_INLINE_TYPE_BIT (1u << 11)
#define VKR_OTHER_TYPE_BIT (1u << 12)
#define VKR_MUTABLE_TYPE_BIT (1u << 13)
#define VKR_IMMUTABLE_SAMPLER_BIT (1u << 14)

static uint32_t
vkr_descriptor_type_bit(VkDescriptorType type)
{
   if ((uint32_t)type <= VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
      return 1u << type;
   if (type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
      return VKR_INLINE_TYPE_BIT;
   return VKR_OTHER_TYPE_BIT;
}

static bool
vkr_descriptor_type_is_offered(const struct vkr_physical_device *physical_dev,
                               VkDescriptorType type)
{
   return vkr_descriptor_type_bit(type) != VKR_OTHER_TYPE_BIT ||
          type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT ||
          vkr_physical_device_offers_enum(physical_dev, type);
}

static uint32_t
vkr_descriptor_binding_types(const struct vkr_physical_device *physical_dev,
                             const VkDescriptorSetLayoutBinding *binding,
                             const VkMutableDescriptorTypeCreateInfoEXT *mutable_info,
                             uint32_t index)
{
   uint32_t types = 0;

   if (binding->descriptorType != VK_DESCRIPTOR_TYPE_MUTABLE_EXT) {
      if (!vkr_descriptor_type_is_offered(physical_dev, binding->descriptorType))
         return 0;
      types = vkr_descriptor_type_bit(binding->descriptorType);
      if (binding->pImmutableSamplers &&
          (binding->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
           binding->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER))
         types |= VKR_IMMUTABLE_SAMPLER_BIT;
      return types;
   }

   if (!mutable_info || index >= mutable_info->mutableDescriptorTypeListCount)
      return 0;

   const VkMutableDescriptorTypeListEXT *list =
      &mutable_info->pMutableDescriptorTypeLists[index];
   for (uint32_t i = 0; i < list->descriptorTypeCount; i++) {
      if (list->pDescriptorTypes[i] == VK_DESCRIPTOR_TYPE_MUTABLE_EXT ||
          !vkr_descriptor_type_is_offered(physical_dev, list->pDescriptorTypes[i]))
         return 0;
      types |= vkr_descriptor_type_bit(list->pDescriptorTypes[i]);
   }
   if (types & (VKR_DYNAMIC_TYPE_BITS | VKR_INLINE_TYPE_BIT))
      return 0;

   return types | VKR_MUTABLE_TYPE_BIT;
}

/* a driver has room for this many images in each descriptor of the binding */
static uint32_t
vkr_descriptor_binding_planes(const VkDescriptorSetLayoutBinding *binding, uint32_t types)
{
   uint32_t plane_count = 1;
   if (types & VKR_IMMUTABLE_SAMPLER_BIT) {
      for (uint32_t i = 0; i < binding->descriptorCount; i++) {
         const struct vkr_sampler *sampler =
            vkr_sampler_from_handle(binding->pImmutableSamplers[i]);
         if (sampler)
            plane_count = MAX2(plane_count, sampler->plane_count);
      }
   }
   return plane_count;
}

static int
vkr_descriptor_binding_compare(const void *a, const void *b)
{
   const struct vkr_descriptor_binding *lhs = a;
   const struct vkr_descriptor_binding *rhs = b;
   return (lhs->binding > rhs->binding) - (lhs->binding < rhs->binding);
}

/* The driver reads an element of each of these for every binding. */
static bool
vkr_descriptor_layout_arrays_fit(const struct vkr_physical_device *physical_dev,
                                 const VkDescriptorSetLayoutCreateInfo *info)
{
   const VkDescriptorSetLayoutBindingFlagsCreateInfo *flags_info = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
   const VkMutableDescriptorTypeCreateInfoEXT *mutable_info = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);

   if (flags_info && flags_info->bindingCount &&
       flags_info->bindingCount != info->bindingCount)
      return false;

   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      if (!vkr_descriptor_type_is_offered(physical_dev, binding->descriptorType) ||
          (binding->descriptorCount &&
           !vkr_descriptor_binding_types(physical_dev, binding, mutable_info, i)))
         return false;
   }
   return true;
}

/* Drivers size the memory of pushed descriptors by the limit, without counting planes. */
static bool
vkr_descriptor_push_planes_fit(const struct vkr_physical_device *physical_dev,
                               const VkDescriptorSetLayoutCreateInfo *info)
{
   if (!(info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT))
      return true;

   uint64_t total = 0;
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      const uint32_t types = vkr_descriptor_binding_types(physical_dev, binding, NULL, i);
      total += (uint64_t)binding->descriptorCount *
               vkr_descriptor_binding_planes(binding, types);
   }
   return total <= physical_dev->max_push_descriptors;
}

/* NULL where the driver would lay out less memory than writes to the set reach */
static struct vkr_descriptor_layout *
vkr_descriptor_layout_create(const struct vkr_physical_device *physical_dev,
                             const VkDescriptorSetLayoutCreateInfo *info)
{
   const VkDescriptorSetLayoutBindingFlagsCreateInfo *flags_info = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
   const VkMutableDescriptorTypeCreateInfoEXT *mutable_info = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);

   if (!vkr_descriptor_layout_arrays_fit(physical_dev, info))
      return NULL;

   struct vkr_descriptor_layout *layout = calloc(
      1, sizeof(*layout) + (size_t)info->bindingCount * sizeof(layout->bindings[0]));
   if (!layout)
      return NULL;

   atomic_init(&layout->refcount, 1);
   layout->push = info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
   layout->binding_count = info->bindingCount;

   uint64_t total = 0;
   uint64_t dynamic_count = 0;
   uint32_t variable_binding = 0;
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      const uint32_t types =
         vkr_descriptor_binding_types(physical_dev, binding, mutable_info, i);

      layout->bindings[i] = (struct vkr_descriptor_binding){
         .binding = binding->binding,
         .count = binding->descriptorCount,
         .types = types,
         .plane_count = vkr_descriptor_binding_planes(binding, types),
      };

      if (types & VKR_DYNAMIC_TYPE_BITS)
         dynamic_count += binding->descriptorCount;

      if (binding->descriptorCount && flags_info && flags_info->bindingCount &&
          (flags_info->pBindingFlags[i] &
           VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)) {
         if (layout->variable || (types & VKR_DYNAMIC_TYPE_BITS))
            goto fail;
         layout->variable = true;
         variable_binding = binding->binding;
      } else {
         total += binding->descriptorCount;
      }
   }

   qsort(layout->bindings, layout->binding_count, sizeof(layout->bindings[0]),
         vkr_descriptor_binding_compare);
   for (uint32_t i = 1; i < layout->binding_count; i++) {
      if (layout->bindings[i].binding == layout->bindings[i - 1].binding)
         goto fail;
   }
   if (layout->variable &&
       layout->bindings[layout->binding_count - 1].binding != variable_binding)
      goto fail;

   if (total > VKR_MAX_SET_DESCRIPTORS ||
       dynamic_count > vkr_physical_device_max_dynamic_buffers(physical_dev) ||
       (layout->push && (total > physical_dev->max_push_descriptors || dynamic_count ||
                         layout->variable)))
      goto fail;

   layout->fixed_count = total;
   layout->dynamic_count = dynamic_count;
   return layout;

fail:
   free(layout);
   return NULL;
}

/* A range may go on into the bindings after its own, if they're of its kind. */
static bool
vkr_descriptor_range_fits(const struct vkr_descriptor_layout *layout,
                          uint32_t variable_count,
                          uint32_t binding,
                          uint32_t element,
                          uint32_t count,
                          struct vkr_descriptor_binding *out_binding)
{
   uint32_t low = 0;
   uint32_t high = layout->binding_count;
   while (low < high) {
      const uint32_t mid = low + (high - low) / 2;
      if (layout->bindings[mid].binding < binding)
         low = mid + 1;
      else
         high = mid;
   }
   if (low == layout->binding_count || layout->bindings[low].binding != binding)
      return false;

   const uint32_t types = layout->bindings[low].types;
   uint64_t end = (uint64_t)element + count;

   *out_binding = layout->bindings[low];
   for (uint32_t i = low; i < layout->binding_count; i++) {
      const bool is_variable = layout->variable && i == layout->binding_count - 1;
      const uint32_t size = is_variable ? variable_count : layout->bindings[i].count;

      if (!size && i != low)
         continue;
      if (layout->bindings[i].types != types ||
          layout->bindings[i].plane_count != out_binding->plane_count)
         return false;
      if (end <= size)
         return true;
      if (types & VKR_INLINE_TYPE_BIT)
         return false;
      end -= size;
   }

   return false;
}

static bool
vkr_descriptor_images_fit(const struct vkr_descriptor_binding *binding,
                          const VkWriteDescriptorSet *write)
{
   const bool has_sampler =
      write->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
      write->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   const bool immutable = binding->types & VKR_IMMUTABLE_SAMPLER_BIT;

   if (!write->pImageInfo)
      return immutable && write->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER;

   for (uint32_t i = 0; i < write->descriptorCount; i++) {
      const VkDescriptorImageInfo *info = &write->pImageInfo[i];

      if (write->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER &&
          write->descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
         const struct vkr_image_view *view = vkr_image_view_from_handle(info->imageView);
         if (view && view->plane_count > binding->plane_count)
            return false;
      }
      /* a sampler with a conversion has to be an immutable one */
      if (has_sampler && !immutable) {
         const struct vkr_sampler *sampler = vkr_sampler_from_handle(info->sampler);
         if (sampler && sampler->plane_count)
            return false;
      }
   }
   return true;
}

static bool
vkr_descriptor_write_fits(const struct vkr_descriptor_layout *layout,
                          uint32_t variable_count,
                          const VkWriteDescriptorSet *write)
{
   const uint32_t type = vkr_descriptor_type_bit(write->descriptorType);
   struct vkr_descriptor_binding binding;

   if (!write->descriptorCount)
      return true;
   if (!layout || !vkr_descriptor_range_fits(layout, variable_count, write->dstBinding,
                                             write->dstArrayElement,
                                             write->descriptorCount, &binding))
      return false;
   if (!(binding.types & type))
      return false;

   switch (write->descriptorType) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      return vkr_descriptor_images_fit(&binding, write);
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      return write->pTexelBufferView;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      return write->pBufferInfo;
   case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {
      const VkWriteDescriptorSetInlineUniformBlock *inline_info = vkr_find_struct(
         write->pNext, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
      return inline_info && inline_info->pData &&
             inline_info->dataSize == write->descriptorCount;
   }
   default:
      return true;
   }
}

bool
vkr_descriptor_writes_fit(const struct vkr_descriptor_layout *layout,
                          const VkWriteDescriptorSet *writes,
                          uint32_t write_count)
{
   for (uint32_t i = 0; i < write_count; i++) {
      if (!vkr_descriptor_write_fits(layout, 0, &writes[i]))
         return false;
   }
   return true;
}

static bool
vkr_descriptor_copy_fits(const VkCopyDescriptorSet *copy)
{
   const struct vkr_descriptor_set *src = vkr_descriptor_set_from_handle(copy->srcSet);
   const struct vkr_descriptor_set *dst = vkr_descriptor_set_from_handle(copy->dstSet);
   struct vkr_descriptor_binding src_binding;
   struct vkr_descriptor_binding dst_binding;

   if (!src || !dst || !src->layout || !dst->layout)
      return false;
   if (!copy->descriptorCount)
      return true;

   return vkr_descriptor_range_fits(src->layout, src->variable_count, copy->srcBinding,
                                    copy->srcArrayElement, copy->descriptorCount,
                                    &src_binding) &&
          vkr_descriptor_range_fits(dst->layout, dst->variable_count, copy->dstBinding,
                                    copy->dstArrayElement, copy->descriptorCount,
                                    &dst_binding) &&
          (src_binding.types & dst_binding.types & ~VKR_IMMUTABLE_SAMPLER_BIT) &&
          src_binding.plane_count <= dst_binding.plane_count;
}

static void
vkr_dispatch_vkGetDescriptorSetLayoutSupport(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDescriptorSetLayoutSupport *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   if (!vkr_descriptor_layout_arrays_fit(dev->physical_device, args->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   if (!vkr_descriptor_push_planes_fit(dev->physical_device, args->pCreateInfo)) {
      VkDescriptorSetVariableDescriptorCountLayoutSupport *variable = vkr_find_struct(
         args->pSupport->pNext,
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT);
      if (variable)
         variable->maxVariableDescriptorCount = 0;
      args->pSupport->supported = VK_FALSE;
      return;
   }

   vn_replace_vkGetDescriptorSetLayoutSupport_args_handle(args);
   vk->GetDescriptorSetLayoutSupport(args->device, args->pCreateInfo, args->pSupport);
}

static void
vkr_dispatch_vkCreateDescriptorSetLayout(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateDescriptorSetLayout *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   for (uint32_t i = 0; i < args->pCreateInfo->bindingCount; i++) {
      if (args->pCreateInfo->pBindings[i].binding >= VKR_MAX_SET_BINDINGS) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }
   }

   struct vkr_descriptor_layout *layout =
      vkr_descriptor_layout_create(dev->physical_device, args->pCreateInfo);
   if (!layout) {
      vkr_context_set_fatal(ctx);
      return;
   }
   if (!vkr_descriptor_push_planes_fit(dev->physical_device, args->pCreateInfo)) {
      vkr_descriptor_layout_unref(layout);
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }

   struct vkr_descriptor_set_layout *obj =
      vkr_descriptor_set_layout_create_and_add(ctx, args);
   if (obj)
      obj->layout = layout;
   else
      vkr_descriptor_layout_unref(layout);
}

static void
vkr_dispatch_vkDestroyDescriptorSetLayout(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkDestroyDescriptorSetLayout *args)
{
   struct vkr_descriptor_set_layout *obj =
      vkr_descriptor_set_layout_from_handle(args->descriptorSetLayout);
   if (obj)
      vkr_descriptor_layout_unref(obj->layout);

   vkr_descriptor_set_layout_destroy_and_remove(dispatch->data, args);
}

static bool
vkr_descriptor_pool_types_fit(const struct vkr_physical_device *physical_dev,
                              const VkDescriptorPoolCreateInfo *info)
{
   const VkMutableDescriptorTypeCreateInfoEXT *mutable_info = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);

   for (uint32_t i = 0; i < info->poolSizeCount; i++) {
      const VkDescriptorType type = info->pPoolSizes[i].type;
      if (!vkr_descriptor_type_is_offered(physical_dev, type))
         return false;
      if (type != VK_DESCRIPTOR_TYPE_MUTABLE_EXT || !mutable_info ||
          i >= mutable_info->mutableDescriptorTypeListCount)
         continue;

      const VkMutableDescriptorTypeListEXT *list =
         &mutable_info->pMutableDescriptorTypeLists[i];
      for (uint32_t j = 0; j < list->descriptorTypeCount; j++) {
         if (list->pDescriptorTypes[j] == VK_DESCRIPTOR_TYPE_MUTABLE_EXT ||
             !vkr_descriptor_type_is_offered(physical_dev, list->pDescriptorTypes[j]))
            return false;
      }
   }
   return true;
}

static void
vkr_dispatch_vkCreateDescriptorPool(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkCreateDescriptorPool *args)
{
   const struct vkr_device *dev = vkr_device_from_handle(args->device);

   if (!vkr_descriptor_pool_types_fit(dev->physical_device, args->pCreateInfo)) {
      vkr_context_set_fatal(dispatch->data);
      return;
   }

   struct vkr_descriptor_pool *pool =
      vkr_descriptor_pool_create_and_add(dispatch->data, args);
   if (!pool)
      return;

   pool->flags = args->pCreateInfo->flags;

   list_inithead(&pool->descriptor_sets);
}

static void
vkr_dispatch_vkDestroyDescriptorPool(struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkDestroyDescriptorPool *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_descriptor_pool *pool =
      vkr_descriptor_pool_from_handle(args->descriptorPool);

   if (!pool)
      return;

   vkr_descriptor_pool_release(ctx, pool);
   vkr_descriptor_pool_destroy_and_remove(ctx, args);
}

static void
vkr_dispatch_vkResetDescriptorPool(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkResetDescriptorPool *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_context *ctx = dispatch->data;

   struct vkr_descriptor_pool *pool =
      vkr_descriptor_pool_from_handle(args->descriptorPool);
   if (!pool) {
      vkr_context_set_fatal(ctx);
      return;
   }

   vn_replace_vkResetDescriptorPool_args_handle(args);
   args->ret = vk->ResetDescriptorPool(args->device, args->descriptorPool, args->flags);

   vkr_descriptor_pool_release(ctx, pool);
   list_inithead(&pool->descriptor_sets);
}

static void
vkr_dispatch_vkAllocateDescriptorSets(struct vn_dispatch_context *dispatch,
                                      struct vn_command_vkAllocateDescriptorSets *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vkr_descriptor_pool *pool =
      vkr_descriptor_pool_from_handle(args->pAllocateInfo->descriptorPool);
   struct object_array arr;
   VkResult result;

   if (!pool) {
      vkr_context_set_fatal(ctx);
      return;
   }

   const VkDescriptorSetAllocateInfo *info = args->pAllocateInfo;
   const VkDescriptorSetVariableDescriptorCountAllocateInfo *variable_info =
      vkr_find_struct(
         info->pNext,
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO);
   if (variable_info && !variable_info->descriptorSetCount)
      variable_info = NULL;
   if (variable_info && variable_info->descriptorSetCount != info->descriptorSetCount) {
      vkr_context_set_fatal(ctx);
      return;
   }

   /* the driver's handles replace the layouts in args */
   struct vkr_descriptor_layout **layouts =
      calloc(info->descriptorSetCount, sizeof(*layouts));
   if (!layouts && info->descriptorSetCount) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }
   for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
      const struct vkr_descriptor_set_layout *set_layout =
         vkr_descriptor_set_layout_from_handle(info->pSetLayouts[i]);
      const struct vkr_descriptor_layout *layout = set_layout ? set_layout->layout : NULL;
      if (!layout || layout->push ||
          (layout->variable && variable_info &&
           variable_info->pDescriptorCounts[i] >
              layout->bindings[layout->binding_count - 1].count)) {
         vkr_context_set_fatal(ctx);
         goto out;
      }
      if (layout->variable && variable_info &&
          variable_info->pDescriptorCounts[i] >
             VKR_MAX_SET_DESCRIPTORS - layout->fixed_count) {
         args->ret = VK_ERROR_OUT_OF_POOL_MEMORY;
         goto out;
      }
      layouts[i] = set_layout->layout;
   }

   result = vkr_descriptor_set_create_array(ctx, args, &arr);
   if (result != VK_SUCCESS) {
      if (!(pool->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT))
         vkr_log("Warning: vkAllocateDescriptorSets failed(%u)", result);
      goto out;
   }

   for (uint32_t i = 0; i < arr.count; i++) {
      struct vkr_descriptor_set *set = arr.objects[i];
      set->layout = vkr_descriptor_layout_ref(layouts[i]);
      set->variable_count = variable_info ? variable_info->pDescriptorCounts[i] : 0;
   }

   vkr_descriptor_set_add_array(ctx, dev, pool, &arr);

out:
   free(layouts);
}

static void
vkr_dispatch_vkFreeDescriptorSets(struct vn_dispatch_context *dispatch,
                                  struct vn_command_vkFreeDescriptorSets *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct list_head free_list;

   /* args->pDescriptorSets is marked noautovalidity="true" */
   if (args->descriptorSetCount && !args->pDescriptorSets) {
      vkr_context_set_fatal(ctx);
      return;
   }

   vkr_descriptor_set_destroy_driver_handles(ctx, args, &free_list);
   vkr_descriptor_sets_release(&free_list);
   vkr_context_remove_objects(ctx, &free_list);

   args->ret = VK_SUCCESS;
}

static void
vkr_dispatch_vkUpdateDescriptorSets(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkUpdateDescriptorSets *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   for (uint32_t i = 0; i < args->descriptorWriteCount; i++) {
      const VkWriteDescriptorSet *write = &args->pDescriptorWrites[i];
      const struct vkr_descriptor_set *set =
         vkr_descriptor_set_from_handle(write->dstSet);
      if (!set || !vkr_descriptor_write_fits(set->layout, set->variable_count, write)) {
         vkr_context_set_fatal(dispatch->data);
         return;
      }
   }
   for (uint32_t i = 0; i < args->descriptorCopyCount; i++) {
      if (!vkr_descriptor_copy_fits(&args->pDescriptorCopies[i])) {
         vkr_context_set_fatal(dispatch->data);
         return;
      }
   }

   vn_replace_vkUpdateDescriptorSets_args_handle(args);
   vk->UpdateDescriptorSets(args->device, args->descriptorWriteCount,
                            args->pDescriptorWrites, args->descriptorCopyCount,
                            args->pDescriptorCopies);
}

static void
vkr_dispatch_vkCreateDescriptorUpdateTemplate(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateDescriptorUpdateTemplate *args)
{
   vkr_descriptor_update_template_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyDescriptorUpdateTemplate(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkDestroyDescriptorUpdateTemplate *args)
{
   vkr_descriptor_update_template_destroy_and_remove(dispatch->data, args);
}

void
vkr_context_init_descriptor_set_layout_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkGetDescriptorSetLayoutSupport =
      vkr_dispatch_vkGetDescriptorSetLayoutSupport;
   dispatch->dispatch_vkCreateDescriptorSetLayout =
      vkr_dispatch_vkCreateDescriptorSetLayout;
   dispatch->dispatch_vkDestroyDescriptorSetLayout =
      vkr_dispatch_vkDestroyDescriptorSetLayout;
}

void
vkr_context_init_descriptor_pool_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateDescriptorPool = vkr_dispatch_vkCreateDescriptorPool;
   dispatch->dispatch_vkDestroyDescriptorPool = vkr_dispatch_vkDestroyDescriptorPool;
   dispatch->dispatch_vkResetDescriptorPool = vkr_dispatch_vkResetDescriptorPool;
}

void
vkr_context_init_descriptor_set_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkAllocateDescriptorSets = vkr_dispatch_vkAllocateDescriptorSets;
   dispatch->dispatch_vkFreeDescriptorSets = vkr_dispatch_vkFreeDescriptorSets;
   dispatch->dispatch_vkUpdateDescriptorSets = vkr_dispatch_vkUpdateDescriptorSets;
}

void
vkr_context_init_descriptor_update_template_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateDescriptorUpdateTemplate =
      vkr_dispatch_vkCreateDescriptorUpdateTemplate;
   dispatch->dispatch_vkDestroyDescriptorUpdateTemplate =
      vkr_dispatch_vkDestroyDescriptorUpdateTemplate;
   dispatch->dispatch_vkUpdateDescriptorSetWithTemplate = NULL;
}
