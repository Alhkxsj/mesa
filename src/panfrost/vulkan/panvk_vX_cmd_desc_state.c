/*
 * Copyright © 2024 Collabora Ltd.
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "genxml/gen_macros.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_entrypoints.h"
#include "panvk_perf_knobs.h"
#include "panvk_sampler.h"

#include "pan_pool.h"

#include "util/rounding.h"

#include "vk_alloc.h"
#include "vk_command_buffer.h"
#include "vk_command_pool.h"

static uint32_t
cmd_desc_state_bind_sets(struct panvk_descriptor_state *desc_state,
                         const VkBindDescriptorSetsInfoKHR *info)
{
   uint32_t changed = 0;
   unsigned dynoffset_idx = 0;
   desc_state->active_model = PANVK_DESCRIPTOR_MODEL_SETS;

   for (unsigned i = 0; i < info->descriptorSetCount; ++i) {
      unsigned set_idx = i + info->firstSet;
      VK_FROM_HANDLE(panvk_descriptor_set, set, info->pDescriptorSets[i]);
      bool set_changed = desc_state->sets[set_idx] != set;

      /* Invalidate the push set. */
      if (desc_state->push_set.mem.gpu && desc_state->push_set.slot == set_idx) {
         desc_state->push_set = (struct panvk_push_set){0};
         set_changed = true;
      }

      desc_state->sets[set_idx] = set;

      if (set) {
         if (desc_state->user_descriptor_tables[set_idx].dev_addr !=
                set->descs.dev ||
             desc_state->user_descriptor_tables[set_idx].desc_count !=
                set->desc_count) {
            desc_state->user_descriptor_tables[set_idx].dev_addr =
               set->descs.dev;
            desc_state->user_descriptor_tables[set_idx].desc_count =
               set->desc_count;
            set_changed = true;
         }

         for (unsigned b = 0; b < set->layout->dyn_buf_count; b++) {
            uint32_t off = info->pDynamicOffsets[dynoffset_idx++];
            if (desc_state->dyn_buf_offsets[set_idx][b] != off) {
               desc_state->dyn_buf_offsets[set_idx][b] = off;
               set_changed = true;
            }
         }
         desc_state->dyn_ssbos[set_idx] = set->layout->dyn_ssbos;
      }

      if (set_changed)
         changed |= BITFIELD_BIT(set_idx);
   }

   assert(dynoffset_idx == info->dynamicOffsetCount);
   return changed;
}

#if PAN_ARCH >= 10
static void
csf_gfx_desc_dirty_sets(struct panvk_cmd_buffer *cmdbuf, uint32_t sets)
{
   if (!PANVK_PERF(CSF_DESC_DIRTY)) {
      cmdbuf->state.gfx.csf_dirty_sets_valid = false;
      cmdbuf->state.gfx.csf_push_set_dirty_valid = false;
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
      return;
   }

   if (!sets)
      return;

   if (!gfx_state_dirty(cmdbuf, DESC_STATE)) {
      cmdbuf->state.gfx.csf_dirty_sets = 0;
      cmdbuf->state.gfx.csf_dirty_sets_valid = true;
      cmdbuf->state.gfx.csf_push_set_dirty_descs = 0;
      cmdbuf->state.gfx.csf_push_set_dirty_valid = false;
   } else if (cmdbuf->state.gfx.csf_push_set_dirty_valid &&
              (sets & BITFIELD_BIT(cmdbuf->state.gfx.desc_state.push_set.slot))) {
      cmdbuf->state.gfx.csf_push_set_dirty_valid = false;
   }
   cmdbuf->state.gfx.csf_dirty_sets |= sets;
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
}

static void
csf_gfx_desc_dirty_push_set(struct panvk_cmd_buffer *cmdbuf, uint32_t slot,
                            uint64_t dirty_descs)
{
   if (!PANVK_PERF(CSF_DESC_DIRTY)) {
      cmdbuf->state.gfx.csf_dirty_sets_valid = false;
      cmdbuf->state.gfx.csf_push_set_dirty_valid = false;
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
      return;
   }

   if (!dirty_descs)
      return;

   const uint32_t set_bit = BITFIELD_BIT(slot);
   if (!gfx_state_dirty(cmdbuf, DESC_STATE)) {
      cmdbuf->state.gfx.csf_dirty_sets = set_bit;
      cmdbuf->state.gfx.csf_dirty_sets_valid = true;
      cmdbuf->state.gfx.csf_push_set_dirty_descs = dirty_descs;
      cmdbuf->state.gfx.csf_push_set_dirty_valid = true;
   } else if (cmdbuf->state.gfx.csf_dirty_sets_valid) {
      if (!(cmdbuf->state.gfx.csf_dirty_sets & set_bit)) {
         cmdbuf->state.gfx.csf_push_set_dirty_descs = dirty_descs;
         cmdbuf->state.gfx.csf_push_set_dirty_valid = true;
      } else if (cmdbuf->state.gfx.csf_push_set_dirty_valid) {
         cmdbuf->state.gfx.csf_push_set_dirty_descs |= dirty_descs;
      }
      cmdbuf->state.gfx.csf_dirty_sets |= set_bit;
   }
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
}

static void
csf_compute_desc_dirty_sets(struct panvk_cmd_buffer *cmdbuf, uint32_t sets)
{
   if (!PANVK_PERF(CSF_DESC_DIRTY)) {
      cmdbuf->state.compute.csf_dirty_sets_valid = false;
      cmdbuf->state.compute.csf_push_set_dirty_valid = false;
      compute_state_set_dirty(cmdbuf, DESC_STATE);
      return;
   }

   if (!sets)
      return;

   if (!compute_state_dirty(cmdbuf, DESC_STATE)) {
      cmdbuf->state.compute.csf_dirty_sets = 0;
      cmdbuf->state.compute.csf_dirty_sets_valid = true;
      cmdbuf->state.compute.csf_push_set_dirty_descs = 0;
      cmdbuf->state.compute.csf_push_set_dirty_valid = false;
   } else if (cmdbuf->state.compute.csf_push_set_dirty_valid &&
              (sets & BITFIELD_BIT(cmdbuf->state.compute.desc_state.push_set.slot))) {
      cmdbuf->state.compute.csf_push_set_dirty_valid = false;
   }
   cmdbuf->state.compute.csf_dirty_sets |= sets;
   compute_state_set_dirty(cmdbuf, DESC_STATE);
}

static void
csf_compute_desc_dirty_push_set(struct panvk_cmd_buffer *cmdbuf, uint32_t slot,
                                uint64_t dirty_descs)
{
   if (!PANVK_PERF(CSF_DESC_DIRTY)) {
      cmdbuf->state.compute.csf_dirty_sets_valid = false;
      cmdbuf->state.compute.csf_push_set_dirty_valid = false;
      compute_state_set_dirty(cmdbuf, DESC_STATE);
      return;
   }

   if (!dirty_descs)
      return;

   const uint32_t set_bit = BITFIELD_BIT(slot);
   if (!compute_state_dirty(cmdbuf, DESC_STATE)) {
      cmdbuf->state.compute.csf_dirty_sets = set_bit;
      cmdbuf->state.compute.csf_dirty_sets_valid = true;
      cmdbuf->state.compute.csf_push_set_dirty_descs = dirty_descs;
      cmdbuf->state.compute.csf_push_set_dirty_valid = true;
   } else if (cmdbuf->state.compute.csf_dirty_sets_valid) {
      if (!(cmdbuf->state.compute.csf_dirty_sets & set_bit)) {
         cmdbuf->state.compute.csf_push_set_dirty_descs = dirty_descs;
         cmdbuf->state.compute.csf_push_set_dirty_valid = true;
      } else if (cmdbuf->state.compute.csf_push_set_dirty_valid) {
         cmdbuf->state.compute.csf_push_set_dirty_descs |= dirty_descs;
      }
      cmdbuf->state.compute.csf_dirty_sets |= set_bit;
   }
   compute_state_set_dirty(cmdbuf, DESC_STATE);
}
#endif

#if PAN_ARCH < 9
VkResult
panvk_per_arch(cmd_prepare_dyn_ssbos)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_desc_info *desc_info,
   struct panvk_shader_desc_state *shader_desc_state)
{
   shader_desc_state->dyn_ssbos = 0;

   if (!desc_info->dyn_ssbos.count)
      return VK_SUCCESS;

   struct pan_ptr ptr = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, desc_info->dyn_ssbos.count * PANVK_DESCRIPTOR_SIZE,
      PANVK_DESCRIPTOR_SIZE);
   if (!ptr.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct panvk_ssbo_addr *ssbos = ptr.cpu;
   for (uint32_t i = 0; i < desc_info->dyn_ssbos.count; i++) {
      uint32_t src_handle = desc_info->dyn_ssbos.map[i];
      uint32_t set_idx = COPY_DESC_HANDLE_EXTRACT_TABLE(src_handle);
      uint32_t dyn_buf_idx = COPY_DESC_HANDLE_EXTRACT_INDEX(src_handle);
      const struct panvk_descriptor_set *set = desc_state->sets[set_idx];
      const uint32_t dyn_buf_offset =
         desc_state->dyn_buf_offsets[set_idx][dyn_buf_idx];

      assert(set_idx < MAX_SETS);
      assert(set);

      ssbos[i] = (struct panvk_ssbo_addr){
         .base_addr = set->dyn_bufs[dyn_buf_idx].dev_addr + dyn_buf_offset,
         .size = set->dyn_bufs[dyn_buf_idx].size,
      };
   }

   shader_desc_state->dyn_ssbos = ptr.gpu;
   return VK_SUCCESS;
}

static void
panvk_cmd_fill_dyn_ubos(const struct panvk_descriptor_state *desc_state,
                        const struct panvk_shader_desc_info *desc_info,
                        struct mali_uniform_buffer_packed *ubos,
                        uint32_t ubo_count)
{
   for (uint32_t i = 0; i < desc_info->dyn_ubos.count; i++) {
      uint32_t src_handle = desc_info->dyn_ubos.map[i];
      uint32_t set_idx = COPY_DESC_HANDLE_EXTRACT_TABLE(src_handle);
      uint32_t dyn_buf_idx = COPY_DESC_HANDLE_EXTRACT_INDEX(src_handle);
      uint32_t ubo_idx =
         i + desc_info->others.count[PANVK_BIFROST_DESC_TABLE_UBO];
      const struct panvk_descriptor_set *set = desc_state->sets[set_idx];
      const uint32_t dyn_buf_offset =
         desc_state->dyn_buf_offsets[set_idx][dyn_buf_idx];

      assert(set_idx < MAX_SETS);
      assert(set);
      assert(ubo_idx < ubo_count);

      pan_pack(&ubos[ubo_idx], UNIFORM_BUFFER, cfg) {
         cfg.pointer = set->dyn_bufs[dyn_buf_idx].dev_addr + dyn_buf_offset;
         cfg.entries = DIV_ROUND_UP(set->dyn_bufs[dyn_buf_idx].size, 16);
      }
   }
}

VkResult
panvk_per_arch(cmd_prepare_shader_desc_tables)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_desc_info *desc_info,
   bool fill_image_table,
   struct panvk_shader_desc_state *shader_desc_state)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(desc_info->others.count); i++) {
      uint32_t desc_count =
         desc_info->others.count[i] +
         (i == PANVK_BIFROST_DESC_TABLE_UBO ? desc_info->dyn_ubos.count : 0);
      uint32_t desc_size =
         i == PANVK_BIFROST_DESC_TABLE_UBO ? 8 : PANVK_DESCRIPTOR_SIZE;

      if (!desc_count)
         continue;

      struct pan_ptr ptr = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, desc_count * desc_size, PANVK_DESCRIPTOR_SIZE);
      if (!ptr.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      shader_desc_state->tables[i] = ptr.gpu;

      if (i == PANVK_BIFROST_DESC_TABLE_UBO)
         panvk_cmd_fill_dyn_ubos(desc_state, desc_info, ptr.cpu, desc_count);

      /* The image table being actually the attribute table, this is handled
       * separately for vertex shaders. */
      if (i == PANVK_BIFROST_DESC_TABLE_IMG && fill_image_table) {
         ptr = panvk_cmd_alloc_desc_array(cmdbuf, desc_count, ATTRIBUTE);
         if (!ptr.gpu)
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;

         shader_desc_state->img_attrib_table = ptr.gpu;
      }
   }

   uint32_t tex_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_TEXTURE];
   uint32_t sampler_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_SAMPLER];

   if (tex_count && !sampler_count) {
      struct pan_ptr sampler = panvk_cmd_alloc_desc(cmdbuf, SAMPLER);
      if (!sampler.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      /* Emit a dummy sampler if we have to. */
      pan_cast_and_pack(sampler.cpu, SAMPLER, cfg) {
         cfg.clamp_integer_array_indices = false;
      }

      shader_desc_state->tables[PANVK_BIFROST_DESC_TABLE_SAMPLER] = sampler.gpu;
   }

   return VK_SUCCESS;
}
#else
void
panvk_per_arch(cmd_fill_dyn_bufs)(
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_desc_info *desc_info,
   struct mali_buffer_packed *buffers)
{
   for (uint32_t i = 0; i < desc_info->dyn_bufs.count; i++) {
      uint32_t src_handle = desc_info->dyn_bufs.map[i];
      uint32_t set_idx = COPY_DESC_HANDLE_EXTRACT_TABLE(src_handle);
      uint32_t dyn_buf_idx = COPY_DESC_HANDLE_EXTRACT_INDEX(src_handle);
      const struct panvk_descriptor_set *set = desc_state->sets[set_idx];
      const uint32_t dyn_buf_offset =
         desc_state->dyn_buf_offsets[set_idx][dyn_buf_idx];
      const bool is_ssbo =
         desc_state->dyn_ssbos[set_idx] & BITFIELD_BIT(dyn_buf_idx);

      assert(set_idx < MAX_SETS);
      assert(set);

      pan_pack(&buffers[i], BUFFER, cfg) {
         cfg.size = align(set->dyn_bufs[dyn_buf_idx].size, is_ssbo ? 4 : 16);
         cfg.address = set->dyn_bufs[dyn_buf_idx].dev_addr + dyn_buf_offset;
      }
   }
}

VkResult
panvk_per_arch(cmd_prepare_shader_res_table)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_desc_info *desc_info,
   struct panvk_shader_desc_state *shader_desc_state, uint32_t repeat_count)
{
   uint32_t first_unused_set = util_last_bit(desc_info->used_set_mask);
   uint32_t res_count =
      ALIGN_POT(1 + first_unused_set, MALI_RESOURCE_TABLE_SIZE_ALIGNMENT);
   struct pan_ptr ptr =
      panvk_cmd_alloc_desc_array(cmdbuf, res_count * repeat_count, RESOURCE);
   if (!ptr.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct mali_resource_packed *res_table = ptr.cpu;

   for (uint32_t r = 0; r < repeat_count; r++) {
      uint64_t drv_set_addr = shader_desc_state->driver_set.dev_addr +
                              (r * shader_desc_state->driver_set.size);
      /* First entry is the driver set table, where we store the vertex
       * attributes, the dummy sampler, the dynamic buffers and the vertex
       * buffers. */
      pan_pack(&res_table[0], RESOURCE, cfg) {
         cfg.address = drv_set_addr;
         cfg.size = shader_desc_state->driver_set.size;
         cfg.contains_descriptors = cfg.size > 0;
      }

      for (uint32_t i = 0; i < first_unused_set; i++) {
         const struct panvk_descriptor_table *table =
            &desc_state->user_descriptor_tables[i];

         pan_pack(&res_table[i + 1], RESOURCE, cfg) {
            if (desc_info->used_set_mask & BITFIELD_BIT(i)) {
               cfg.address = table->dev_addr;
               cfg.contains_descriptors = true;
               cfg.size = table->desc_count * PANVK_DESCRIPTOR_SIZE;
            } else {
               cfg.address = 0;
               cfg.contains_descriptors = false;
               cfg.size = 0;
            }
         }
      }
      for (uint32_t i = first_unused_set + 1; i < res_count; i++) {
         pan_pack(&res_table[i], RESOURCE, cfg) {
            cfg.address = 0;
            cfg.contains_descriptors = false;
            cfg.size = 0;
         }
      }

      res_table += res_count;
   }

   shader_desc_state->res_table = ptr.gpu | res_count;
   return VK_SUCCESS;
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBindDescriptorSets2KHR)(
   VkCommandBuffer commandBuffer,
   const VkBindDescriptorSetsInfoKHR *pBindDescriptorSetsInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) {
      uint32_t changed = cmd_desc_state_bind_sets(&cmdbuf->state.gfx.desc_state,
                                                  pBindDescriptorSetsInfo);

#if PAN_ARCH >= 10
      csf_gfx_desc_dirty_sets(cmdbuf, changed);
#else
      (void)changed;
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }

   if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      uint32_t changed = cmd_desc_state_bind_sets(&cmdbuf->state.compute.desc_state,
                                                  pBindDescriptorSetsInfo);

#if PAN_ARCH >= 10
      csf_compute_desc_dirty_sets(cmdbuf, changed);
#else
      (void)changed;
      compute_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }
}

static VkResult
push_desc_set_manage_mem_and_bind(
   struct panvk_cmd_buffer *cmd, struct panvk_descriptor_state *desc,
   const struct panvk_descriptor_set_layout *set_layout, uint32_t slot)
{
   struct panvk_push_set *push_set = &desc->push_set;

   const bool same_slot_and_count =
      push_set->slot == slot &&
      set_layout->desc_count == desc->user_descriptor_tables[slot].desc_count;
   const bool push_set_valid =
      same_slot_and_count && push_set->mem.gpu != 0 && !push_set->consumed;
   if (push_set_valid)
      return VK_SUCCESS;

   struct pan_ptr new_mem = panvk_cmd_alloc_dev_mem(
      cmd, desc, set_layout->desc_count * PANVK_DESCRIPTOR_SIZE,
      PANVK_DESCRIPTOR_SIZE);

   if (!new_mem.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   /* copy old set if this is a rebind-after-use */
   if (push_set->mem.cpu && push_set->consumed && same_slot_and_count)
      memcpy(new_mem.cpu, push_set->mem.cpu,
             set_layout->desc_count * PANVK_DESCRIPTOR_SIZE);

   push_set->mem = new_mem;

   desc->push_set.consumed = false;
   desc->push_set.slot = slot;

   desc->user_descriptor_tables[slot].dev_addr = desc->push_set.mem.gpu;
   desc->user_descriptor_tables[slot].desc_count = set_layout->desc_count;

   return VK_SUCCESS;
}

static uint64_t
push_desc_set_diff_descs(const void *a, const void *b, uint32_t desc_count)
{
   const uint64_t *pa = a;
   const uint64_t *pb = b;
   uint64_t dirty = 0;
   STATIC_ASSERT(PANVK_DESCRIPTOR_SIZE == 4 * sizeof(uint64_t));

   for (uint32_t d = 0; d < desc_count; d++) {
      uint64_t diff = (pa[0] ^ pb[0]) | (pa[1] ^ pb[1]) |
                      (pa[2] ^ pb[2]) | (pa[3] ^ pb[3]);
      if (diff)
         dirty |= BITFIELD64_BIT(d);
      pa += 4;
      pb += 4;
   }
   return dirty;
}

static uint64_t
push_desc_set_write(struct panvk_cmd_buffer *cmd,
                    struct panvk_descriptor_state *desc,
                    const VkPushDescriptorSetInfoKHR *info)
{
   VK_FROM_HANDLE(vk_pipeline_layout, playout, info->layout);

   const struct panvk_descriptor_set_layout *set_layout =
      to_panvk_descriptor_set_layout(playout->set_layouts[info->set]);
   struct panvk_push_set *push_set = &desc->push_set;
   const uint32_t desc_count = set_layout->desc_count;
   const bool same_slot_and_count =
      push_set->slot == info->set &&
      desc_count == desc->user_descriptor_tables[info->set].desc_count;

   if (same_slot_and_count && push_set->mem.gpu && push_set->mem.cpu &&
       desc_count <= MAX_PUSH_DESCS) {
      const size_t bytes = desc_count * PANVK_DESCRIPTOR_SIZE;
      uint8_t staged[MAX_PUSH_DESCS * PANVK_DESCRIPTOR_SIZE]
         __attribute__((aligned(8)));
      memcpy(staged, push_set->mem.cpu, bytes);

      struct panvk_descriptor_set push_set_impostor = {
         .layout = set_layout,
         .descs.host = push_set->consumed ? (void *)staged : push_set->mem.cpu,
      };

      for (uint32_t i = 0; i < info->descriptorWriteCount; i++)
         panvk_per_arch(descriptor_set_write)(&push_set_impostor,
                                              &info->pDescriptorWrites[i], true);

      uint64_t dirty = push_desc_set_diff_descs(staged, push_set->mem.cpu,
                                                desc_count);
      if (!dirty)
         return 0;

      if (push_set->consumed) {
         struct pan_ptr new_mem = panvk_cmd_alloc_dev_mem(
            cmd, desc, bytes, PANVK_DESCRIPTOR_SIZE);
         if (!new_mem.gpu) {
            vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            return 0;
         }
         memcpy(new_mem.cpu, staged, bytes);
         push_set->mem = new_mem;
         push_set->consumed = false;
         desc->user_descriptor_tables[info->set].dev_addr = new_mem.gpu;
      }

      return dirty;
   }

   VkResult result =
      push_desc_set_manage_mem_and_bind(cmd, desc, set_layout, info->set);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return 0;
   }

   /* descriptor writers expect a descriptor set so pretend to be one. */
   struct panvk_descriptor_set push_set_impostor = {
      .layout = set_layout,
      .descs.host = desc->push_set.mem.cpu,
   };

   for (uint32_t i = 0; i < info->descriptorWriteCount; i++)
      panvk_per_arch(descriptor_set_write)(&push_set_impostor,
                                           &info->pDescriptorWrites[i], true);

   return ~0ull;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdPushDescriptorSet2KHR)(
   VkCommandBuffer commandBuffer,
   const VkPushDescriptorSetInfoKHR *pPushDescriptorSetInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) {
      uint64_t dirty_descs =
         push_desc_set_write(cmdbuf, &cmdbuf->state.gfx.desc_state,
                             pPushDescriptorSetInfo);

#if PAN_ARCH >= 10
      csf_gfx_desc_dirty_push_set(cmdbuf, pPushDescriptorSetInfo->set,
                                  dirty_descs);
#else
      if (dirty_descs)
         gfx_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }

   if (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      uint64_t dirty_descs =
         push_desc_set_write(cmdbuf, &cmdbuf->state.compute.desc_state,
                             pPushDescriptorSetInfo);

#if PAN_ARCH >= 10
      csf_compute_desc_dirty_push_set(cmdbuf, pPushDescriptorSetInfo->set,
                                      dirty_descs);
#else
      if (dirty_descs)
         compute_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdPushDescriptorSetWithTemplate2KHR)(
   VkCommandBuffer commandBuffer, const VkPushDescriptorSetWithTemplateInfoKHR
                                     *pPushDescriptorSetWithTemplateInfo)
{
   VK_FROM_HANDLE(vk_descriptor_update_template, template,
                  pPushDescriptorSetWithTemplateInfo->descriptorUpdateTemplate);
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(vk_pipeline_layout, playout,
                  pPushDescriptorSetWithTemplateInfo->layout);
   const uint32_t set = pPushDescriptorSetWithTemplateInfo->set;
   const struct panvk_descriptor_set_layout *set_layout =
      to_panvk_descriptor_set_layout(playout->set_layouts[set]);
   struct panvk_descriptor_state *desc_state =
      panvk_cmd_get_desc_state(cmdbuf, template->bind_point);
   struct panvk_push_set *push_set = &desc_state->push_set;
   const uint32_t desc_count = set_layout->desc_count;
   const bool same_slot_and_count =
      push_set->slot == set &&
      desc_count == desc_state->user_descriptor_tables[set].desc_count;
   uint64_t dirty_descs = ~0ull;

   if (same_slot_and_count && push_set->mem.gpu && push_set->mem.cpu &&
       desc_count <= MAX_PUSH_DESCS) {
      const size_t bytes = desc_count * PANVK_DESCRIPTOR_SIZE;
      uint8_t staged[MAX_PUSH_DESCS * PANVK_DESCRIPTOR_SIZE]
         __attribute__((aligned(8)));
      memcpy(staged, push_set->mem.cpu, bytes);

      struct panvk_descriptor_set push_set_impostor = {
         .layout = set_layout,
         .descs.host = push_set->consumed ? (void *)staged : push_set->mem.cpu,
      };

      panvk_per_arch(descriptor_set_write_template)(
         &push_set_impostor, template,
         pPushDescriptorSetWithTemplateInfo->pData, true);

      dirty_descs = push_desc_set_diff_descs(staged, push_set->mem.cpu,
                                             desc_count);
      if (!dirty_descs)
         return;

      if (push_set->consumed) {
         struct pan_ptr new_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, bytes, PANVK_DESCRIPTOR_SIZE);
         if (!new_mem.gpu) {
            vk_command_buffer_set_error(&cmdbuf->vk,
                                        VK_ERROR_OUT_OF_DEVICE_MEMORY);
            return;
         }
         memcpy(new_mem.cpu, staged, bytes);
         push_set->mem = new_mem;
         push_set->consumed = false;
         desc_state->user_descriptor_tables[set].dev_addr = new_mem.gpu;
      }
   } else {
      VkResult result =
         push_desc_set_manage_mem_and_bind(cmdbuf, desc_state, set_layout, set);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return;
      }

      /* descriptor writers expect a descriptor set so pretend to be one. */
      struct panvk_descriptor_set push_set_impostor = {
         .layout = set_layout,
         .descs.host = desc_state->push_set.mem.cpu,
      };

      panvk_per_arch(descriptor_set_write_template)(
         &push_set_impostor, template,
         pPushDescriptorSetWithTemplateInfo->pData, true);
   }

   if (template->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
#if PAN_ARCH >= 10
      csf_gfx_desc_dirty_push_set(cmdbuf, set, dirty_descs);
#else
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   else
#if PAN_ARCH >= 10
      csf_compute_desc_dirty_push_set(cmdbuf, set, dirty_descs);
#else
      compute_state_set_dirty(cmdbuf, DESC_STATE);
#endif
}

static void
panvk_set_descriptor_buffer_offset(
   struct panvk_cmd_buffer *cmdbuf,
   const VkSetDescriptorBufferOffsetsInfoEXT *info,
   VkPipelineBindPoint bind_point)
{
   struct vk_pipeline_layout *vk_layout =
      vk_pipeline_layout_from_handle(info->layout);
   struct panvk_descriptor_state *desc_state =
      panvk_cmd_get_desc_state(cmdbuf, bind_point);
   uint32_t changed = 0;

   for (unsigned i = 0; i < info->setCount; ++i) {
      unsigned set_idx = i + info->firstSet;
      const struct panvk_descriptor_set_layout *layout =
         to_panvk_descriptor_set_layout(vk_layout->set_layouts[set_idx]);
      const uint32_t buffer_idx = info->pBufferIndices[i];
      const uint64_t offset = info->pOffsets[i];
      const uint64_t dev_addr =
         cmdbuf->state.descriptor_buffers[buffer_idx] + offset;
      bool set_changed =
         desc_state->user_descriptor_tables[set_idx].dev_addr != dev_addr ||
         desc_state->user_descriptor_tables[set_idx].desc_count !=
            layout->desc_count;

      /* Invalidate the push set. */
      if (desc_state->push_set.mem.gpu && desc_state->push_set.slot == set_idx) {
         desc_state->push_set = (struct panvk_push_set){0};
         set_changed = true;
      }

      desc_state->user_descriptor_tables[set_idx].dev_addr = dev_addr;
      desc_state->user_descriptor_tables[set_idx].desc_count =
         layout->desc_count;

      if (set_changed)
         changed |= BITFIELD_BIT(set_idx);
   }

   desc_state->active_model = PANVK_DESCRIPTOR_MODEL_BUFFERS;

   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
#if PAN_ARCH >= 10
      csf_gfx_desc_dirty_sets(cmdbuf, changed);
#else
      (void)changed;
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   } else if (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE) {
#if PAN_ARCH >= 10
      csf_compute_desc_dirty_sets(cmdbuf, changed);
#else
      (void)changed;
      compute_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdSetDescriptorBufferOffsets2EXT)(
   VkCommandBuffer commandBuffer,
   const VkSetDescriptorBufferOffsetsInfoEXT *pSetDescriptorBufferOffsetsInfo)
{
   /* don't be fooled by the name of this function, this is where you're
    * supposed to bind buffers as sets! */
   VK_FROM_HANDLE(panvk_cmd_buffer, cmd_buffer, commandBuffer);

   if (pSetDescriptorBufferOffsetsInfo->stageFlags &
       VK_SHADER_STAGE_COMPUTE_BIT)
      panvk_set_descriptor_buffer_offset(cmd_buffer,
                                         pSetDescriptorBufferOffsetsInfo,
                                         VK_PIPELINE_BIND_POINT_COMPUTE);

   if (pSetDescriptorBufferOffsetsInfo->stageFlags &
       VK_SHADER_STAGE_ALL_GRAPHICS)
      panvk_set_descriptor_buffer_offset(cmd_buffer,
                                         pSetDescriptorBufferOffsetsInfo,
                                         VK_PIPELINE_BIND_POINT_GRAPHICS);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBindDescriptorBuffersEXT)(
   VkCommandBuffer commandBuffer, uint32_t bufferCount,
   const VkDescriptorBufferBindingInfoEXT *pBindingInfos)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmd_buffer, commandBuffer);

   for (uint32_t i = 0; i < bufferCount; i++) {
      cmd_buffer->state.descriptor_buffers[i] = pBindingInfos[i].address;
   }
}

static VkResult
write_embedded_samplers_as_db(struct panvk_cmd_buffer *cmdbuf,
                              VkPipelineBindPoint bind_point,
                              const struct panvk_descriptor_set_layout *layout,
                              uint32_t set)
{
   /* TODO: heaps will require a different way of handling embedded samplers.
    * avoid allocations here by piggybacking off of that. */

   struct panvk_descriptor_state *desc_state =
      panvk_cmd_get_desc_state(cmdbuf, bind_point);

   struct pan_ptr ptr = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, layout->binding_count * PANVK_DESCRIPTOR_SIZE,
      PANVK_DESCRIPTOR_SIZE);
   if (!ptr.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct mali_sampler_packed *as_sampler = ptr.cpu;
   for (uint32_t binding = 0; binding < layout->binding_count; binding++) {
      const struct panvk_descriptor_set_binding_layout *binding_layout =
         &layout->bindings[binding];

      if (binding_layout->immutable_samplers == NULL)
         continue;

      /* separate-reconstruction ycbcr is not allowed with embedded samplers. */
      assert(binding_layout->samplers_per_desc == 1);
      /* spec disallows arrays of embedded immutable samplers with DB. */
      assert(binding_layout->desc_count == 1);
      as_sampler[binding_layout->desc_idx] =
         binding_layout->immutable_samplers[0]->descs[0];
   }

   /* Invalidate the push set. */
   if (desc_state->push_set.mem.gpu && desc_state->push_set.slot == set)
      desc_state->push_set = (struct panvk_push_set){0};

   desc_state->user_descriptor_tables[set].dev_addr = ptr.gpu;
   desc_state->user_descriptor_tables[set].desc_count = layout->desc_count;
   desc_state->active_model = PANVK_DESCRIPTOR_MODEL_BUFFERS;

   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
#if PAN_ARCH >= 10
      csf_gfx_desc_dirty_sets(cmdbuf, BITFIELD_BIT(set));
#else
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   } else if (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE) {
#if PAN_ARCH >= 10
      csf_compute_desc_dirty_sets(cmdbuf, BITFIELD_BIT(set));
#else
      compute_state_set_dirty(cmdbuf, DESC_STATE);
#endif
   }

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBindDescriptorBufferEmbeddedSamplers2EXT)(
   VkCommandBuffer commandBuffer,
   const VkBindDescriptorBufferEmbeddedSamplersInfoEXT
      *pBindDescriptorBufferEmbeddedSamplersInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout,
                  pBindDescriptorBufferEmbeddedSamplersInfo->layout);
   const uint32_t set = pBindDescriptorBufferEmbeddedSamplersInfo->set;
   const struct panvk_descriptor_set_layout *layout =
      to_panvk_descriptor_set_layout(pipeline_layout->set_layouts[set]);

   if (pBindDescriptorBufferEmbeddedSamplersInfo->stageFlags &
       VK_SHADER_STAGE_COMPUTE_BIT) {
      VkResult result = write_embedded_samplers_as_db(
         cmdbuf, VK_PIPELINE_BIND_POINT_COMPUTE, layout,
         pBindDescriptorBufferEmbeddedSamplersInfo->set);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return;
      }
   }

   if (pBindDescriptorBufferEmbeddedSamplersInfo->stageFlags &
       VK_SHADER_STAGE_ALL_GRAPHICS) {
      VkResult result = write_embedded_samplers_as_db(
         cmdbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
         pBindDescriptorBufferEmbeddedSamplersInfo->set);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return;
      }
   }
}
