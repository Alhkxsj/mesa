/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * GPU Compute BC1–BC7 (S3TC / RGTC / BPTC) decompression pass for PanVK.
 */

#include "panvk_bc_emu.h"
#include "panvk_cmd_buffer.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_image.h"
#include "panvk_meta.h"

#include "vk_command_buffer.h"
#include "vk_image.h"
#include "vk_meta.h"

#if PAN_ARCH >= 10 && defined(PANVK_HAS_BC_EMU)

struct bc_decode_layout_key {
   enum panvk_meta_object_key_type type;
};

struct bc_decode_pipeline_key {
   enum panvk_meta_object_key_type type;
   VkImageType image_type;
   enum panvk_bc_decode_mode mode;
};

struct bc_decode_push_constants {
   uint32_t dst_offset[4];
   uint32_t extent[4];
};

static VkImageViewType
bc_decode_view_type(VkImageType image_type)
{
   switch (image_type) {
   case VK_IMAGE_TYPE_1D:
      return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
   case VK_IMAGE_TYPE_2D:
      return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
   case VK_IMAGE_TYPE_3D:
      return VK_IMAGE_VIEW_TYPE_3D;
   default:
      UNREACHABLE("Invalid image type for BC decode");
   }
}

static VkResult
get_bc_decode_pipeline_layout(struct panvk_device *dev,
                              VkPipelineLayout *layout_out)
{
   const struct bc_decode_layout_key key = {
      .type = PANVK_META_OBJECT_KEY_BC_DECODE_LAYOUT,
   };

   const VkDescriptorSetLayoutBinding bindings[2] = {
      {
         .binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
      {
         .binding = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
   };

   const VkDescriptorSetLayoutCreateInfo desc_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
      .bindingCount = ARRAY_SIZE(bindings),
      .pBindings = bindings,
   };

   const VkPushConstantRange push_range = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(struct bc_decode_push_constants),
   };

   return vk_meta_get_pipeline_layout(&dev->vk, &dev->meta, &desc_info,
                                      &push_range, &key, sizeof(key),
                                      layout_out);
}

static VkResult
get_bc_decode_pipeline(struct panvk_device *dev, VkImageType image_type,
                       enum panvk_bc_decode_mode mode,
                       VkPipelineLayout layout, VkPipeline *pipeline_out)
{
   const struct bc_decode_pipeline_key key = {
      .type = PANVK_META_OBJECT_KEY_BC_DECODE_PIPELINE,
      .image_type = image_type,
      .mode = mode,
   };

   VkPipeline pipeline =
      vk_meta_lookup_pipeline(&dev->meta, &key, sizeof(key));
   if (pipeline != VK_NULL_HANDLE) {
      *pipeline_out = pipeline;
      return VK_SUCCESS;
   }

   const uint32_t *spv_code = NULL;
   size_t spv_size = 0;
   panvk_bc_decode_get_spv(image_type, &spv_code, &spv_size);

   const VkShaderModuleCreateInfo module_info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = spv_size,
      .pCode = spv_code,
   };

   const uint32_t bc_fmt = (uint32_t)mode;
   const VkSpecializationMapEntry spec_entry = {
      .constantID = 0,
      .offset = 0,
      .size = sizeof(bc_fmt),
   };
   const VkSpecializationInfo spec_info = {
      .mapEntryCount = 1,
      .pMapEntries = &spec_entry,
      .dataSize = sizeof(bc_fmt),
      .pData = &bc_fmt,
   };

   const VkComputePipelineCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &module_info,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .pName = "main",
         .pSpecializationInfo = &spec_info,
      },
      .layout = layout,
   };

   return vk_meta_create_compute_pipeline(&dev->vk, &dev->meta, &info,
                                          &key, sizeof(key), pipeline_out);
}

void
panvk_per_arch(meta_decode_bc_region)(
   struct panvk_cmd_buffer *cmdbuf, struct panvk_image *image,
   const VkImageSubresourceLayers *subresource, VkOffset3D offset,
   VkExtent3D extent)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct vk_device_dispatch_table *disp = &dev->vk.dispatch_table;
   VkCommandBuffer _cmd = panvk_cmd_buffer_to_handle(cmdbuf);

   offset = vk_image_sanitize_offset(&image->vk, offset);
   extent = vk_image_sanitize_extent(&image->vk, extent);

   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t layer_count =
      is_3d ? 1 : vk_image_subresource_layer_count(&image->vk, subresource);
   const uint32_t z_count = is_3d ? extent.depth : layer_count;
   const uint32_t z_offset = is_3d ? (uint32_t)offset.z : 0u;

   if (extent.width == 0 || extent.height == 0 || z_count == 0)
      return;

   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkResult result = get_bc_decode_pipeline_layout(dev, &layout);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   VkPipeline pipeline = VK_NULL_HANDLE;
   result = get_bc_decode_pipeline(
      dev, image->vk.image_type,
      panvk_bc_decode_mode_from_format(image->vk.format), layout, &pipeline);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   const VkImageViewType view_type = bc_decode_view_type(image->vk.image_type);
   const uint32_t base_layer = is_3d ? 0u : subresource->baseArrayLayer;

   const VkImageViewUsageCreateInfo src_usage = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
   };
   const VkImageViewCreateInfo src_view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = &src_usage,
      .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
      .image = panvk_image_to_handle(image),
      .viewType = view_type,
      .format = panvk_bc_load_format(image->vk.format),
      .subresourceRange = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .baseMipLevel = subresource->mipLevel,
         .levelCount = 1,
         .baseArrayLayer = base_layer,
         .layerCount = layer_count,
      },
   };

   VkImageView src_view = VK_NULL_HANDLE;
   result = vk_meta_create_image_view(&cmdbuf->vk, &dev->meta, &src_view_info,
                                      &src_view);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   const VkImageViewUsageCreateInfo dst_usage = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = VK_IMAGE_USAGE_STORAGE_BIT,
   };
   const VkImageViewCreateInfo dst_view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = &dst_usage,
      .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
      .image = panvk_image_to_handle(image),
      .viewType = view_type,
      .format = panvk_bc_store_format(image->vk.format),
      .subresourceRange = {
         .aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT,
         .baseMipLevel = subresource->mipLevel,
         .levelCount = 1,
         .baseArrayLayer = base_layer,
         .layerCount = layer_count,
      },
   };

   VkImageView dst_view = VK_NULL_HANDLE;
   result = vk_meta_create_image_view(&cmdbuf->vk, &dev->meta, &dst_view_info,
                                      &dst_view);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   const VkDescriptorImageInfo src_img_info = {
      .sampler = VK_NULL_HANDLE,
      .imageView = src_view,
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };
   const VkDescriptorImageInfo dst_img_info = {
      .sampler = VK_NULL_HANDLE,
      .imageView = dst_view,
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };
   const VkWriteDescriptorSet writes[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .pImageInfo = &src_img_info,
      },
      {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .pImageInfo = &dst_img_info,
      },
   };

   disp->CmdBindPipeline(_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   disp->CmdPushDescriptorSet(_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0,
                              ARRAY_SIZE(writes), writes);

   const struct bc_decode_push_constants pc = {
      .dst_offset = { (uint32_t)offset.x, (uint32_t)offset.y, z_offset, 0u },
      .extent = { extent.width, extent.height, z_count, 0u },
   };
   disp->CmdPushConstants(_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                          sizeof(pc), &pc);

   uint32_t wg_x, wg_y;
   if (image->vk.image_type == VK_IMAGE_TYPE_1D) {
      wg_x = DIV_ROUND_UP(extent.width, 64u);
      wg_y = 1u;
   } else {
      wg_x = DIV_ROUND_UP(extent.width, 8u);
      wg_y = DIV_ROUND_UP(extent.height, 8u);
   }
   disp->CmdDispatch(_cmd, wg_x, wg_y, z_count);
}

#endif /* PAN_ARCH >= 10 && defined(PANVK_HAS_BC_EMU) */
