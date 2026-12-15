/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * SPDX-License-Identifier: MIT
 *
 * 100% GPU-compute VK_KHR_acceleration_structure backend for PanVK (Valhall/CSF).
 * Features lock-free HPLOC/LBVH with 64-bit Morton keys, CSF-driven lock-free
 * BVH4 collapse, cull-flag propagation, and bottom-up lock-free BLAS refit.
 */

#if PAN_ARCH >= 10 && defined(PANVK_HAS_RT)

#include "panvk_acceleration_structure.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_dispatch.h"
#include "panvk_cmd_meta.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "csf/panvk_instr.h"
#include "panvk_meta.h"
#include "panvk_physical_device.h"
#include "panvk_query_pool.h"
#include "panvk_shader.h"

#include "bvh/panvk_bvh_defines.h"

#include "vk_acceleration_structure.h"
#include "vk_log.h"

static const uint8_t panvk_as_compat_uuid[VK_UUID_SIZE] = "panvk-bvh-v2\0\0\0";

static const struct vk_acceleration_structure_build_args panvk_as_build_args = {
   .subgroup_size = 16,
   .bvh_bounds_offset = offsetof(struct panvk_bvh_header, aabb),
   .root_flags_offset = offsetof(struct panvk_bvh_header, root_flags),
   .morton_sort_workgroup_size = 256,
   .morton_sort_kvs_per_thread = 2,
   .propagate_cull_flags = true,
   .emit_markers = false,
   .has_update = true,
};

#define PANVK_ENCODE_BUILD_FLAGS                                               \
   (VK_BUILD_FLAG_ALWAYS_ACTIVE | VK_BUILD_FLAG_PROPAGATE_CULL_FLAGS)

static uint32_t
panvk_bvh_leaf_node_size(VkGeometryTypeKHR geom_type)
{
   switch (geom_type) {
   case VK_GEOMETRY_TYPE_TRIANGLES_KHR:
      return sizeof(struct panvk_bvh_triangle_node);
   case VK_GEOMETRY_TYPE_AABBS_KHR:
      return sizeof(struct panvk_bvh_aabb_node);
   case VK_GEOMETRY_TYPE_INSTANCES_KHR:
      return sizeof(struct panvk_bvh_instance_node);
   default:
      UNREACHABLE("Invalid acceleration structure geometry type");
   }
}

/* Tight worst-case upper bound on BVH4 internal box nodes collapsed from any
 * full binary tree with leaf_count leaves: floor((2 * L - 1) / 3) <= (2*L)/3.
 */
static uint32_t
panvk_max_bvh4_boxes(uint32_t leaf_count)
{
   return MAX2((2u * leaf_count) / 3u, 1u);
}

static void
panvk_get_build_config(VkDevice _device,
                       struct vk_acceleration_structure_build_state *state)
{
   const VkAccelerationStructureBuildGeometryInfoKHR *info = state->build_info;
   bool prefer_fast_build =
      (info->flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR) != 0;

   /* Use 64-bit Morton keys (21 bits/axis) for large meshes (>4096 leaves) and
    * non-fast TLAS builds; small meshes use compact 32-bit Morton radix sort to
    * avoid 64-bit sort shader bloat and register spills.
    */
   state->config.u64_keys =
      state->leaf_node_count > 4096 ||
      (info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR &&
       !prefer_fast_build);
   state->config.late_pair_compression = false;

   if (state->config.internal_type == VK_INTERNAL_BUILD_TYPE_UPDATE)
      return;

   /* Use lock-free HPLOC for high-SAH trees unless FAST_BUILD is requested or
    * leaf count is tiny (<= 4 fits in a single BVH4 root box). Never use PLOC
    * because its inter-workgroup spinlocks can deadlock on Mali CSF.
    */
   state->config.internal_type =
      (!prefer_fast_build && state->leaf_node_count > 4)
         ? VK_INTERNAL_BUILD_TYPE_HPLOC
         : VK_INTERNAL_BUILD_TYPE_LBVH;
}

static VkDeviceSize
panvk_get_as_size(VkDevice _device,
                  const struct vk_acceleration_structure_build_state *state)
{
   VkGeometryTypeKHR geom_type = vk_get_as_geometry_type(state->build_info);
   uint32_t leaf_size = panvk_bvh_leaf_node_size(geom_type);
   uint32_t max_boxes = panvk_max_bvh4_boxes(state->leaf_node_count);

   uint64_t size = sizeof(struct panvk_bvh_header) +
                   (uint64_t)max_boxes * sizeof(struct panvk_bvh_box_node) +
                   (uint64_t)state->leaf_node_count * leaf_size;
   return align64(size, 64);
}

static VkDeviceSize
panvk_get_encode_scratch_size(
   VkDevice _device, const struct vk_acceleration_structure_build_state *state)
{
   uint64_t max_tasks = MAX2(state->internal_node_count, 1u);
   /* Aliased with sort buffers by vk_acceleration_structure_build_state_init. */
   return 16ull + sizeof(struct panvk_bvh4_encode_ctrl) +
          2ull * max_tasks * sizeof(struct panvk_bvh4_task);
}

static VkDeviceSize
panvk_get_update_scratch_size(
   VkDevice _device, const struct vk_acceleration_structure_build_state *state)
{
   uint64_t max_boxes = panvk_max_bvh4_boxes(state->leaf_node_count);
   return align64(max_boxes * sizeof(uint32_t), 64);
}

static void
panvk_init_update_scratch(VkCommandBuffer commandBuffer,
                          const struct vk_acceleration_structure_build_state *states,
                          uint32_t build_count)
{
   for (uint32_t i = 0; i < build_count; i++) {
      if (states[i].config.internal_type != VK_INTERNAL_BUILD_TYPE_UPDATE)
         continue;

      uint32_t max_boxes = panvk_max_bvh4_boxes(states[i].leaf_node_count);
      panvk_per_arch(cmd_fill_buffer_addr)(
         commandBuffer, states[i].build_info->scratchData.deviceAddress,
         max_boxes * sizeof(uint32_t), 0u);
   }
}

static void
panvk_write_buffer_cp(VkCommandBuffer commandBuffer, VkDeviceAddress addr,
                      void *data, uint32_t size)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   const uint32_t *words = data;

   assert((size & 3u) == 0);
   cs_move64_to(b, cs_scratch_reg64(b, 0), addr);
   for (uint32_t off = 0; off < size; off += 4) {
      cs_move32_to(b, cs_scratch_reg32(b, 2), words[off / 4]);
      cs_store32(b, cs_scratch_reg32(b, 2), cs_scratch_reg64(b, 0), off);
   }
}

static void
panvk_flush_buffer_write_cp(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index flush_id = cs_scratch_reg32(b, 0);

   cs_flush_stores(b);
   /* Invalidate LSC so shader cores observe fresh CSF-written scratch headers
    * even when the application reuses a scratch buffer across AS builds.
    */
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                   MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cs_wait_slot(b, SB_ID(IMM_FLUSH));
}

static void
panvk_csf_wait_and_flush_compute(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index flush_id = cs_scratch_reg32(b, 0);

   cs_wait_slots(b, dev->csf.sb.all_iters_mask);
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                   MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cs_wait_slot(b, SB_ID(IMM_FLUSH));
}

static void
panvk_cmd_dispatch_unaligned(VkCommandBuffer commandBuffer,
                             uint32_t invocations_x, uint32_t invocations_y,
                             uint32_t invocations_z)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (invocations_x == 0 || invocations_y == 0 || invocations_z == 0)
      return;

   const struct panvk_shader_variant *cs =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);

   uint32_t wg_x = DIV_ROUND_UP(invocations_x, cs->cs.local_size.x);
   uint32_t wg_y = DIV_ROUND_UP(invocations_y, cs->cs.local_size.y);
   uint32_t wg_z = DIV_ROUND_UP(invocations_z, cs->cs.local_size.z);

   cmdbuf->state.compute.unaligned_invocations_x = invocations_x;
   panvk_per_arch(CmdDispatchBase)(commandBuffer, 0, 0, 0, wg_x, wg_y, wg_z);
}

static void
panvk_cmd_copy_as(struct panvk_cmd_buffer *cmdbuf, uint64_t src_addr,
                  uint64_t dst_addr, uint32_t mode);

static void
panvk_update_blas(VkCommandBuffer commandBuffer, struct vk_device *device,
                  struct vk_meta_device *meta,
                  const struct vk_acceleration_structure_build_args *args,
                  struct vk_acceleration_structure_build_state *states,
                  uint32_t build_count,
                  bool flushed_compute_after_init_update_scratch)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   const struct vk_device_dispatch_table *disp = &device->dispatch_table;

   if (!flushed_compute_after_init_update_scratch) {
      vk_bvh_build_barrier_transfer_to_compute(commandBuffer);
      vk_bvh_build_barrier_compute_to_compute(commandBuffer, false);
   }

   const uint32_t *code = NULL;
   size_t code_size = 0;
   panvk_bvh_get_update_spv(&code, &code_size);

   VkPipeline pipeline = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkResult result = vk_get_bvh_build_pipeline_spv(
      device, meta,
      (enum vk_meta_object_key_type)PANVK_META_OBJECT_KEY_BVH_UPDATE, code,
      code_size, sizeof(struct panvk_bvh_update_args), args, 0, &pipeline,
      false /* unaligned_dispatch */);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   result = vk_get_bvh_build_pipeline_layout(
      device, meta, sizeof(struct panvk_bvh_update_args), &layout);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                         pipeline);

   for (uint32_t i = 0; i < build_count; i++) {
      if (states[i].config.internal_type != VK_INTERNAL_BUILD_TYPE_UPDATE)
         continue;

      const VkAccelerationStructureBuildGeometryInfoKHR *info =
         states[i].build_info;
      VK_FROM_HANDLE(vk_acceleration_structure, src_as,
                     info->srcAccelerationStructure);
      VK_FROM_HANDLE(vk_acceleration_structure, dst_as,
                     info->dstAccelerationStructure);
      uint64_t src_va = vk_acceleration_structure_get_va(src_as);
      uint64_t dst_va = vk_acceleration_structure_get_va(dst_as);

      if (states[i].leaf_node_count == 0) {
         if (src_va != dst_va) {
            panvk_cmd_copy_as(cmdbuf, src_va, dst_va, PANVK_COPY_MODE_COPY);
            disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  pipeline);
         }
         continue;
      }

      uint32_t flags = (src_va == dst_va) ? PANVK_UPDATE_FLAG_IN_PLACE : 0u;
      uint32_t first_id = 0;

      for (uint32_t g = 0; g < info->geometryCount; g++) {
         const VkAccelerationStructureGeometryKHR *geom =
            info->pGeometries ? &info->pGeometries[g] : info->ppGeometries[g];
         const VkAccelerationStructureBuildRangeInfoKHR *range =
            &states[i].build_range_infos[g];
         uint32_t prim_count = range->primitiveCount;
         if (prim_count == 0)
            continue;

         struct panvk_bvh_update_args update_args = {
            .src_bvh = src_va,
            .dst_bvh = dst_va,
            .internal_ready_count = info->scratchData.deviceAddress,
            .leaf_node_count = prim_count,
            .flags = flags,
            .geom_data = vk_fill_geometry_data(info->type, first_id, g, geom,
                                               range),
         };

         disp->CmdPushConstants(commandBuffer, layout,
                                VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                sizeof(update_args), &update_args);
         disp->CmdDispatch(commandBuffer, DIV_ROUND_UP(prim_count, 64u), 1, 1);
         first_id += prim_count;
      }
   }
}

static void
panvk_encode(VkCommandBuffer commandBuffer, struct vk_device *device,
             struct vk_meta_device *meta,
             const struct vk_acceleration_structure_build_args *args,
             struct vk_acceleration_structure_build_state *states,
             uint32_t build_count, bool flushed_compute_after_init_update_scratch)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   const struct vk_device_dispatch_table *disp = &device->dispatch_table;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   bool any_update = false;
   bool any_build = false;
   for (uint32_t i = 0; i < build_count; i++) {
      if (states[i].config.internal_type == VK_INTERNAL_BUILD_TYPE_UPDATE)
         any_update = true;
      else
         any_build = true;
   }

   if (any_update) {
      panvk_update_blas(commandBuffer, device, meta, args, states, build_count,
                        flushed_compute_after_init_update_scratch);
   }

   if (!any_build)
      return;

   vk_bvh_build_barrier_compute_to_compute(commandBuffer, false);

   const uint32_t *init_code = NULL, *level_code = NULL, *fin_code = NULL;
   size_t init_size = 0, level_size = 0, fin_size = 0;
   panvk_bvh_get_encode_init_spv(&init_code, &init_size);
   panvk_bvh_get_encode_level_spv(&level_code, &level_size);
   panvk_bvh_get_encode_finalize_spv(&fin_code, &fin_size);

   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkResult result = vk_get_bvh_build_pipeline_layout(
      device, meta, sizeof(struct panvk_bvh_encode_args), &layout);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   VkPipeline fin_pipeline = VK_NULL_HANDLE;
   result = vk_get_bvh_build_pipeline_spv(
      device, meta,
      (enum vk_meta_object_key_type)PANVK_META_OBJECT_KEY_BVH_ENCODE_FINALIZE,
      fin_code, fin_size, sizeof(struct panvk_bvh_encode_args), args, 0,
      &fin_pipeline, false /* unaligned_dispatch */);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   for (uint32_t i = 0; i < build_count; i++) {
      if (states[i].config.internal_type == VK_INTERNAL_BUILD_TYPE_UPDATE)
         continue;

      uint32_t enc_flags = states[i].config.build_flags & PANVK_ENCODE_BUILD_FLAGS;
      VkPipeline init_pipeline = VK_NULL_HANDLE;
      VkPipeline level_pipeline = VK_NULL_HANDLE;

      result = vk_get_bvh_build_pipeline_spv(
         device, meta,
         (enum vk_meta_object_key_type)PANVK_META_OBJECT_KEY_BVH_ENCODE_INIT,
         init_code, init_size, sizeof(struct panvk_bvh_encode_args), args,
         enc_flags, &init_pipeline, false /* unaligned_dispatch */);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return;
      }

      result = vk_get_bvh_build_pipeline_spv(
         device, meta,
         (enum vk_meta_object_key_type)PANVK_META_OBJECT_KEY_BVH_ENCODE_LEVEL,
         level_code, level_size, sizeof(struct panvk_bvh_encode_args), args,
         enc_flags, &level_pipeline, false /* unaligned_dispatch */);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return;
      }

      VK_FROM_HANDLE(vk_acceleration_structure, dst_as,
                     states[i].build_info->dstAccelerationStructure);
      uint64_t scratch_addr = states[i].build_info->scratchData.deviceAddress;
      uint64_t ctrl_addr =
         align64(scratch_addr + states[i].scratch.sort_buffer_offset[0], 16);
      uint32_t max_tasks = MAX2(states[i].internal_node_count, 1u);

      struct panvk_bvh_encode_args encode_args = {
         .intermediate_bvh = scratch_addr + states[i].scratch.ir_offset,
         .output_bvh = vk_acceleration_structure_get_va(dst_as),
         .ir_header = scratch_addr + states[i].scratch.header_offset,
         .encode_scratch = ctrl_addr,
         .leaf_node_count = states[i].leaf_node_count,
         .geometry_type = vk_get_as_geometry_type(states[i].build_info),
         .max_tasks = max_tasks,
         .parity = 0u,
      };

      /* Pass 0: initialize header & seed queue 0 with the root IR task. */
      disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            init_pipeline);
      disp->CmdPushConstants(commandBuffer, layout, VK_SHADER_STAGE_COMPUTE_BIT,
                             0, sizeof(encode_args), &encode_args);
      disp->CmdDispatch(commandBuffer, 1, 1, 1);

      panvk_csf_wait_and_flush_compute(cmdbuf);

      /* Bind level collapse shader once; CSF drives ping-pong iterations until
       * the frontier queue empties (zero shader spinlocks, arbitrary depth).
       */
      disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            level_pipeline);

      struct cs_index count_reg = cs_scratch_reg32(b, 0);
      struct cs_index zero_reg = cs_scratch_reg32(b, 1);
      struct cs_index addr_reg = cs_scratch_reg64(b, 2);

      cs_move64_to(b, addr_reg, ctrl_addr);
      cs_load32_to(b, count_reg, addr_reg,
                   offsetof(struct panvk_bvh4_encode_ctrl, item_count0));
      cs_flush_loads(b);

      cs_while(b, MALI_CS_CONDITION_GREATER, count_reg) {
         /* Half-step 0: consume queue 0, produce queue 1. */
         encode_args.parity = 0u;
         compute_state_set_dirty(cmdbuf, CS);
         compute_state_set_dirty(cmdbuf, DESC_STATE);
         compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
         disp->CmdPushConstants(commandBuffer, layout,
                                VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                sizeof(encode_args), &encode_args);
         panvk_per_arch(cmd_dispatch_indirect_addr)(
            cmdbuf, ctrl_addr + offsetof(struct panvk_bvh4_encode_ctrl, wg0));

         panvk_csf_wait_and_flush_compute(cmdbuf);

         cs_move64_to(b, addr_reg, ctrl_addr);
         cs_move32_to(b, zero_reg, 0);
         cs_store32(b, zero_reg, addr_reg,
                    offsetof(struct panvk_bvh4_encode_ctrl, wg0[0]));
         cs_store32(b, zero_reg, addr_reg,
                    offsetof(struct panvk_bvh4_encode_ctrl, item_count0));
         panvk_flush_buffer_write_cp(commandBuffer);

         cs_move64_to(b, addr_reg, ctrl_addr);
         cs_load32_to(b, count_reg, addr_reg,
                      offsetof(struct panvk_bvh4_encode_ctrl, item_count1));
         cs_flush_loads(b);

         /* Half-step 1: only run if queue 1 is non-empty; otherwise count_reg
          * stays 0 and cs_while exits cleanly without needing cs_break.
          */
         cs_if(b, MALI_CS_CONDITION_GREATER, count_reg) {
            encode_args.parity = 1u;
            compute_state_set_dirty(cmdbuf, CS);
            compute_state_set_dirty(cmdbuf, DESC_STATE);
            compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
            disp->CmdPushConstants(commandBuffer, layout,
                                   VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                   sizeof(encode_args), &encode_args);
            panvk_per_arch(cmd_dispatch_indirect_addr)(
               cmdbuf, ctrl_addr + offsetof(struct panvk_bvh4_encode_ctrl, wg1));

            panvk_csf_wait_and_flush_compute(cmdbuf);

            cs_move64_to(b, addr_reg, ctrl_addr);
            cs_move32_to(b, zero_reg, 0);
            cs_store32(b, zero_reg, addr_reg,
                       offsetof(struct panvk_bvh4_encode_ctrl, wg1[0]));
            cs_store32(b, zero_reg, addr_reg,
                       offsetof(struct panvk_bvh4_encode_ctrl, item_count1));
            panvk_flush_buffer_write_cp(commandBuffer);

            cs_move64_to(b, addr_reg, ctrl_addr);
            cs_load32_to(b, count_reg, addr_reg,
                         offsetof(struct panvk_bvh4_encode_ctrl, item_count0));
            cs_flush_loads(b);
         }
      }

      /* Finalize pass: write exact compacted_size and serialization_size. */
      encode_args.parity = 0u;
      disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            fin_pipeline);
      disp->CmdPushConstants(commandBuffer, layout, VK_SHADER_STAGE_COMPUTE_BIT,
                             0, sizeof(encode_args), &encode_args);
      disp->CmdDispatch(commandBuffer, 1, 1, 1);
   }
}

static const struct vk_acceleration_structure_build_ops panvk_as_build_ops = {
   .get_build_config = panvk_get_build_config,
   .get_as_size = panvk_get_as_size,
   .get_encode_scratch_size = panvk_get_encode_scratch_size,
   .get_update_scratch_size = panvk_get_update_scratch_size,
   .init_update_scratch = panvk_init_update_scratch,
   .encode = panvk_encode,
};

void
panvk_per_arch(device_init_accel_struct_state)(struct panvk_device *dev)
{
   dev->vk.as_build_ops = &panvk_as_build_ops;
   dev->vk.write_buffer_cp = panvk_write_buffer_cp;
   dev->vk.flush_buffer_write_cp = panvk_flush_buffer_write_cp;
   dev->vk.cmd_dispatch_unaligned = panvk_cmd_dispatch_unaligned;
   dev->vk.cmd_fill_buffer_addr = panvk_per_arch(cmd_fill_buffer_addr);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(GetAccelerationStructureBuildSizesKHR)(
   VkDevice _device, VkAccelerationStructureBuildTypeKHR buildType,
   const VkAccelerationStructureBuildGeometryInfoKHR *pBuildInfo,
   const uint32_t *pMaxPrimitiveCounts,
   VkAccelerationStructureBuildSizesInfoKHR *pSizeInfo)
{
   vk_get_as_build_sizes(_device, buildType, pBuildInfo, pMaxPrimitiveCounts,
                         pSizeInfo, &panvk_as_build_args);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(GetDeviceAccelerationStructureCompatibilityKHR)(
   VkDevice _device, const VkAccelerationStructureVersionInfoKHR *pVersionInfo,
   VkAccelerationStructureCompatibilityKHR *pCompatibility)
{
   VK_FROM_HANDLE(panvk_device, dev, _device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   const struct vk_accel_struct_serialization_header *hdr =
      (const struct vk_accel_struct_serialization_header *)
         pVersionInfo->pVersionData;

   bool compat =
      memcmp(hdr->driver_uuid, phys_dev->vk.properties.driverUUID,
             VK_UUID_SIZE) == 0 &&
      memcmp(hdr->accel_struct_compat, panvk_as_compat_uuid, VK_UUID_SIZE) == 0;

   *pCompatibility =
      compat ? VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR
             : VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBuildAccelerationStructuresKHR)(
   VkCommandBuffer commandBuffer, uint32_t infoCount,
   const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
   const VkAccelerationStructureBuildRangeInfoKHR *const *ppBuildRangeInfos)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   if (infoCount == 0)
      return;

   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
   panvk_per_arch(meta_compute_start)(cmdbuf, &save);
   cs_wait_slots(panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE),
                 dev->csf.sb.all_iters_mask);
   vk_cmd_build_acceleration_structures(commandBuffer, &dev->vk, &dev->meta,
                                        infoCount, pInfos, ppBuildRangeInfos,
                                        &panvk_as_build_args);
   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

static void
panvk_cmd_copy_as(struct panvk_cmd_buffer *cmdbuf, uint64_t src_addr,
                  uint64_t dst_addr, uint32_t mode)
{
   VkCommandBuffer commandBuffer = panvk_cmd_buffer_to_handle(cmdbuf);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   const struct vk_device_dispatch_table *disp = &dev->vk.dispatch_table;
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   const uint32_t *code = NULL;
   size_t code_size = 0;
   panvk_bvh_get_copy_spv(&code, &code_size);

   VkPipeline pipeline = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkResult result = vk_get_bvh_build_pipeline_spv(
      &dev->vk, &dev->meta,
      (enum vk_meta_object_key_type)PANVK_META_OBJECT_KEY_BVH_COPY, code,
      code_size, sizeof(struct panvk_bvh_copy_args), &panvk_as_build_args, 0,
      &pipeline, false /* unaligned_dispatch */);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   result = vk_get_bvh_build_pipeline_layout(
      &dev->vk, &dev->meta, sizeof(struct panvk_bvh_copy_args), &layout);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

   struct panvk_bvh_copy_args copy_args = {
      .src_addr = src_addr,
      .dst_addr = dst_addr,
      .mode = mode,
   };
   memcpy(copy_args.driver_uuid, phys_dev->vk.properties.driverUUID,
          VK_UUID_SIZE);
   memcpy(copy_args.accel_struct_compat, panvk_as_compat_uuid, VK_UUID_SIZE);

   panvk_per_arch(meta_compute_start)(cmdbuf, &save);
   disp->CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                         pipeline);
   disp->CmdPushConstants(commandBuffer, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                          sizeof(copy_args), &copy_args);
   disp->CmdDispatch(commandBuffer, 64, 1, 1);
   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyAccelerationStructureKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyAccelerationStructureInfoKHR *pInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(vk_acceleration_structure, src, pInfo->src);
   VK_FROM_HANDLE(vk_acceleration_structure, dst, pInfo->dst);

   /* Both CLONE and COMPACT copy the compacted_size bytes directly. */
   panvk_cmd_copy_as(cmdbuf, vk_acceleration_structure_get_va(src),
                     vk_acceleration_structure_get_va(dst),
                     PANVK_COPY_MODE_COPY);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyAccelerationStructureToMemoryKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyAccelerationStructureToMemoryInfoKHR *pInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(vk_acceleration_structure, src, pInfo->src);

   panvk_cmd_copy_as(cmdbuf, vk_acceleration_structure_get_va(src),
                     pInfo->dst.deviceAddress, PANVK_COPY_MODE_SERIALIZE);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryToAccelerationStructureKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryToAccelerationStructureInfoKHR *pInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(vk_acceleration_structure, dst, pInfo->dst);

   panvk_cmd_copy_as(cmdbuf, pInfo->src.deviceAddress,
                     vk_acceleration_structure_get_va(dst),
                     PANVK_COPY_MODE_DESERIALIZE);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdWriteAccelerationStructuresPropertiesKHR)(
   VkCommandBuffer commandBuffer, uint32_t accelerationStructureCount,
   const VkAccelerationStructureKHR *pAccelerationStructures,
   VkQueryType queryType, VkQueryPool queryPool, uint32_t firstQuery)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_query_pool, pool, queryPool);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   if (accelerationStructureCount == 0)
      return;

   uint32_t field_offset;
   switch (queryType) {
   case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR:
      field_offset = offsetof(struct panvk_bvh_header, compacted_size);
      break;
   case VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR:
      field_offset = offsetof(struct panvk_bvh_header, serialization_size);
      break;
   default:
      UNREACHABLE("Unsupported acceleration structure query type");
   }

   /* Ensure all compute jobs (AS builds/copies) have landed in L2 before CSF
    * loads the BVH header fields.
    */
   cs_wait_slots(b, dev->csf.sb.all_iters_mask);
   struct cs_index flush_id = cs_scratch_reg32(b, 0);
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cs_wait_slot(b, SB_ID(IMM_FLUSH));

   struct cs_index src_addr = cs_scratch_reg64(b, 0);
   struct cs_index dst_addr = cs_scratch_reg64(b, 2);
   struct cs_index val64 = cs_scratch_reg64(b, 4);

   for (uint32_t i = 0; i < accelerationStructureCount; i++) {
      VK_FROM_HANDLE(vk_acceleration_structure, as, pAccelerationStructures[i]);
      uint64_t as_va = vk_acceleration_structure_get_va(as);

      cs_move64_to(b, src_addr, as_va + field_offset);
      cs_load64_to(b, val64, src_addr, 0);
      cs_flush_loads(b);

      cs_move64_to(b, dst_addr, panvk_query_report_dev_addr(pool, firstQuery + i));
      cs_store64(b, val64, dst_addr, 0);
   }
   cs_flush_stores(b);

   /* Clean L2/LSC so host GetQueryPoolResults observes written reports. */
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(DEFERRED_FLUSH)));

   struct cs_index avail_addr = cs_scratch_reg64(b, 0);
   struct cs_index one = cs_scratch_reg32(b, 2);
   cs_move32_to(b, one, 1);

   for (uint32_t i = 0; i < accelerationStructureCount; i++) {
      cs_move64_to(b, avail_addr,
                   panvk_query_available_dev_addr(pool, firstQuery + i));
      cs_sync32_set(b, true, panvk_cs_signal_scope(cmdbuf), one, avail_addr,
                    cs_defer(SB_MASK(DEFERRED_FLUSH), SB_ID(DEFERRED_SYNC)));
   }
}

#endif /* PAN_ARCH >= 10 && defined(PANVK_HAS_RT) */
