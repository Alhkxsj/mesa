/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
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
#include "panvk_cmd_meta.h"
#include "panvk_cmd_precomp.h"
#include "panvk_cmd_push_constant.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_instr.h"
#include "panvk_macros.h"
#include "panvk_meta.h"
#include "panvk_perf_knobs.h"
#include "panvk_physical_device.h"
#include "panvk_tracepoints.h"

#include "pan_desc.h"
#include "pan_encoder.h"
#include "pan_props.h"

#include <vulkan/vulkan_core.h>

void panvk_per_arch(cmd_signal_barrier)(
   struct panvk_cmd_buffer *cmdbuf, enum panvk_csf_barrier barrier)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   switch (barrier) {
   case PANVK_CSF_BARRIER_SYNC : {
#if PAN_ARCH >= 11
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index add_val = cs_scratch_reg64(b, 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));

      cs_add_imm64(b, sync_addr, sync_addr,
               PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync64));
      cs_move64_to(b, add_val, 1);
      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_COMPUTE, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                             cs_defer_indirect());
#else
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index iter_sb = cs_scratch_reg32(b, 2);
      struct cs_index cmp_scratch = cs_scratch_reg32(b, 3);
      struct cs_index add_val = cs_scratch_reg64(b, 4);

      cs_load_to(b, cs_scratch_reg_tuple(b, 0, 3), cs_subqueue_ctx_reg(b),
                 BITFIELD_MASK(3),
                 offsetof(struct panvk_cs_subqueue_context, syncobjs));

      cs_add_imm64(b, sync_addr, sync_addr,
               PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync64));
      cs_move64_to(b, add_val, 1);

      cs_match_iter_sb(b, x, iter_sb, cmp_scratch) {
         panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_COMPUTE, true,
                                MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                                cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
      }
#endif

      ++cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].relative_sync_point;

      break;
   }

   case PANVK_CSF_BARRIER_WAIT: {
#if PAN_ARCH >= 11
      cs_wait_indirect(b);
#else
      struct cs_index iter_sb = cs_scratch_reg32(b, 0);
      struct cs_index cmp_scratch = cs_scratch_reg32(b, 1);

      cs_load32_to(b, iter_sb, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, iter_sb));

      cs_match_iter_sb(b, x, iter_sb, cmp_scratch)
         cs_wait_slot(b, SB_ITER(x));
#endif

      break;
   }

   default:
      UNREACHABLE("invalid CSF barrier type");
   }
}

static bool
compute_sets_dirty(const struct panvk_cmd_buffer *cmdbuf,
                   uint32_t used_set_mask)
{
   if (!compute_state_dirty(cmdbuf, DESC_STATE))
      return false;

   if (!PANVK_PERF(CSF_DESC_DIRTY) ||
       !cmdbuf->state.compute.csf_dirty_sets_valid)
      return true;

   return (cmdbuf->state.compute.csf_dirty_sets & used_set_mask) != 0;
}

static VkResult
prepare_driver_set(struct panvk_cmd_buffer *cmdbuf, bool *updated)
{
   const struct panvk_shader_desc_info *cs_desc_info =
      &cmdbuf->state.compute.shader->desc_info;
   struct panvk_shader_desc_state *cs_desc_state =
      &cmdbuf->state.compute.cs.desc;

   bool dirty =
      !cs_desc_state->driver_set.dev_addr ||
      compute_state_dirty(cmdbuf, CS) ||
      (cs_desc_info->dyn_bufs.count &&
       compute_sets_dirty(cmdbuf, cs_desc_info->used_set_mask));
   if (!dirty) {
      *updated = false;
      return VK_SUCCESS;
   }

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.compute.desc_state;
   uint32_t desc_count = cs_desc_info->dyn_bufs.count + 1;

   uint64_t dummy_addr =
      desc_count == 1 ? panvk_per_arch(device_get_dummy_sampler_addr)(dev) : 0;
   if (dummy_addr) {
      cs_desc_state->driver_set.dev_addr = dummy_addr;
      cs_desc_state->driver_set.size = PANVK_DESCRIPTOR_SIZE;
   } else {
      struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE,
         PANVK_DESCRIPTOR_SIZE);
      struct panvk_opaque_desc *descs = driver_set.cpu;

      if (!driver_set.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      /* Dummy sampler always comes first. */
      pan_cast_and_pack(&descs[0], SAMPLER, cfg) {
         cfg.clamp_integer_array_indices = false;
      }

      panvk_per_arch(cmd_fill_dyn_bufs)(
         desc_state, cs_desc_info, (struct mali_buffer_packed *)(&descs[1]));

      cs_desc_state->driver_set.dev_addr = driver_set.gpu;
      cs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   }
   if (!PANVK_PERF(CSF_DESC_DIRTY))
      compute_state_set_dirty(cmdbuf, DESC_STATE);
   *updated = true;
   return VK_SUCCESS;
}

uint64_t
panvk_per_arch(cmd_dispatch_prepare_tls)(
   struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *cs,
   const struct pan_compute_dim *dim, bool indirect)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);

   cmdbuf->state.tls.info.tls.size =
      MAX2(cs->info.tls_size, cmdbuf->state.tls.info.tls.size);

   /* Fast path: when no WLS is needed, share the command buffer's single
    * LOCAL_STORAGE descriptor directly (avoiding per-dispatch descriptor
    * allocation and CS TLS pointer copy instructions). */
   if (!cs->info.wls_size) {
      if (!cmdbuf->state.tls.desc.gpu) {
         cmdbuf->state.tls.desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
         if (!cmdbuf->state.tls.desc.gpu)
            return 0;
      }
      return cmdbuf->state.tls.desc.gpu;
   }

   if (cs->info.tls_size && !cmdbuf->state.tls.desc.gpu) {
      cmdbuf->state.tls.desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
      if (!cmdbuf->state.tls.desc.gpu)
         return 0;
   }

   struct pan_tls_info tlsinfo = {
      .tls.size = cs->info.tls_size,
      .wls.size = cs->info.wls_size,
   };

   unsigned core_id_range =
      pan_query_core_id_range(&phys_dev->kmod.dev->props);

   tlsinfo.wls.instances = pan_calc_wls_instances(
      &cs->cs.local_size, &phys_dev->kmod.dev->props, indirect ? NULL : dim);

   unsigned wls_total_size = pan_calc_total_wls_size(
      tlsinfo.wls.size, tlsinfo.wls.instances, core_id_range);

   /* Reuse a previously allocated WLS buffer only if all dispatches from its
    * epoch have been drained by a full compute scoreboard wait barrier. */
   struct panvk_wls_cache_entry *best = NULL;
   struct panvk_wls_cache_entry *evict = NULL;
   uint32_t epoch = cmdbuf->state.compute.wls_cache.epoch;
   for (uint8_t i = 0; i < cmdbuf->state.compute.wls_cache.count; i++) {
      struct panvk_wls_cache_entry *e =
         &cmdbuf->state.compute.wls_cache.entries[i];
      if (e->last_used_epoch > epoch)
         continue;
      if (!evict || e->size < evict->size)
         evict = e;
      if (e->size < wls_total_size)
         continue;
      if (!best || e->size < best->size ||
          (e->size == best->size && !cs->info.tls_size && e->tsd_gpu &&
           e->wls_size == tlsinfo.wls.size &&
           e->wls_instances == tlsinfo.wls.instances)) {
         best = e;
      }
   }

   if (best) {
      best->last_used_epoch = epoch + 1;
      if (!cs->info.tls_size && best->tsd_gpu &&
          best->wls_size == tlsinfo.wls.size &&
          best->wls_instances == tlsinfo.wls.instances) {
         return best->tsd_gpu;
      }
      tlsinfo.wls.ptr = best->gpu;
   } else {
      tlsinfo.wls.ptr =
         panvk_cmd_alloc_dev_mem(cmdbuf, tls, wls_total_size, 4096).gpu;
      if (!tlsinfo.wls.ptr)
         return 0;
   }

   struct pan_ptr tsd = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
   if (!tsd.gpu)
      return 0;

   GENX(pan_emit_tls)(&tlsinfo, tsd.cpu);

   if (best) {
      if (!cs->info.tls_size) {
         best->tsd_gpu = tsd.gpu;
         best->wls_size = tlsinfo.wls.size;
         best->wls_instances = tlsinfo.wls.instances;
      }
   } else {
      struct panvk_wls_cache_entry *slot = NULL;
      if (cmdbuf->state.compute.wls_cache.count < PANVK_WLS_CACHE_MAX) {
         slot = &cmdbuf->state.compute.wls_cache
                    .entries[cmdbuf->state.compute.wls_cache.count++];
      } else if (evict) {
         slot = evict;
      }
      if (slot) {
         *slot = (struct panvk_wls_cache_entry){
            .gpu = tlsinfo.wls.ptr,
            .tsd_gpu = cs->info.tls_size ? 0 : tsd.gpu,
            .size = wls_total_size,
            .wls_size = tlsinfo.wls.size,
            .wls_instances = tlsinfo.wls.instances,
            .last_used_epoch = epoch + 1,
         };
      }
   }

   return tsd.gpu;
}

void
panvk_per_arch(cmd_dispatch_shader)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_shader_variant *cs,
   const struct panvk_shader_desc_state *cs_desc_state,
   uint64_t push_uniforms, uint64_t tsd,
   const struct panvk_dispatch_info *info)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].tracing;

   struct pan_compute_dim dim = {
      info->direct.wg_count.x,
      info->direct.wg_count.y,
      info->direct.wg_count.z,
   };
   bool indirect = info->indirect.buffer_dev_addr != 0;

   /* Only used for indirect dispatch */
   unsigned wg_per_task = 0;
   if (indirect)
      wg_per_task = pan_calc_workgroups_per_task(&cs->cs.local_size,
                                                 &phys_dev->kmod.dev->props);

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   cs_update_compute_ctx(b) {
      if (compute_state_dirty(cmdbuf, CS) ||
          compute_state_dirty(cmdbuf, DESC_STATE))
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_SRT),
                      cs_desc_state->res_table);

      if (compute_state_dirty(cmdbuf, PUSH_UNIFORMS)) {
         uint64_t fau_ptr = push_uniforms |
                            ((uint64_t)cs->fau.total_count << 56);
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_FAU), fau_ptr);
      }

      if (compute_state_dirty(cmdbuf, CS))
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_SPD),
                      panvk_priv_mem_dev_addr(cs->spd));

      cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_TSD), tsd);

      /* Global attribute offset, WG_SIZE, and JOB_OFFSET_* are shared with
       * precomp dispatches (panvk_vX_cmd_precomp.c) which do not dirty CS. */
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);

      struct mali_compute_size_workgroup_packed wg_size;
      pan_pack(&wg_size, COMPUTE_SIZE_WORKGROUP, cfg) {
         cfg.workgroup_size_x = cs->cs.local_size.x;
         cfg.workgroup_size_y = cs->cs.local_size.y;
         cfg.workgroup_size_z = cs->cs.local_size.z;
         cfg.allow_merging_workgroups = cs->info.cs.allow_merging_workgroups;
      }
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE), wg_size.opaque[0]);

      /* global_id and wg_id in NIR are expected to have base_workgroup_id added.
       * Because job offset doesn't apply to wg_id on Mali, we set this to 0.
       * XXX: We could teach nir_lower_system_values how to handle Mali weird
       * case. */
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_X), 0);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Y), 0);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0);

      if (indirect) {
         /* Load parameters from indirect buffer and update workgroup count
          * registers and sysvals */
         cs_move64_to(b, cs_scratch_reg64(b, 0),
                      info->indirect.buffer_dev_addr);
         cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3),
                    cs_scratch_reg64(b, 0), BITFIELD_MASK(3), 0);
         cs_move64_to(b, cs_scratch_reg64(b, 0), push_uniforms);

         if (shader_uses_sysval(cs, compute, num_work_groups.x)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.x)));
         }

         if (shader_uses_sysval(cs, compute, num_work_groups.y)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.y)));
         }

         if (shader_uses_sysval(cs, compute, num_work_groups.z)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.z)));
         }

         cs_flush_stores(b);
      } else {
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                      info->direct.wg_count.x);
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y),
                      info->direct.wg_count.y);
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z),
                      info->direct.wg_count.z);
      }
   }

   cs_next_iter_sb(cmdbuf, PANVK_SUBQUEUE_COMPUTE,
                   cs_scratch_reg_tuple(b, 0, 2));

   panvk_cond_render(cmdbuf, b)
   {
      if (indirect) {
         /* Use run_compute with a set task axis instead of
          * run_compute_indirect as run_compute_indirect has been found to
          * cause intermittent hangs. This is safe, as the task increment
          * will be clamped by the job size along the specified axis.
          * The chosen task axis is potentially suboptimal, as choosing good
          * increment/axis parameters requires knowledge of job dimensions,
          * but this is somewhat offset by run_compute being a native
          * instruction. */
         unsigned task_axis = MALI_TASK_AXIS_X;
         cs_trace_run_compute(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                              wg_per_task, task_axis,
                              PANVK_COMPUTE_RES_SEL);
      } else {
         unsigned task_axis = MALI_TASK_AXIS_X;
         unsigned task_increment = 0;
         panvk_per_arch(calculate_task_axis_and_increment)(
            cs, phys_dev, &dim, &task_axis, &task_increment);
         cs_trace_run_compute(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                              task_increment, task_axis,
                              PANVK_COMPUTE_RES_SEL);
      }
   }

   panvk_per_arch(cmd_signal_barrier)(cmdbuf, info->barrier);

   clear_dirty_after_dispatch(cmdbuf);
}

static void
update_pipeline_stats_dispatch(struct panvk_cmd_buffer *cmdbuf,
                               const struct panvk_shader_variant *cs,
                               const struct panvk_dispatch_info *info)
{
   const struct panvk_pipeline_stats_state *ps = &cmdbuf->state.pipeline_stats;
   if (ps->meta_depth > 0)
      return;

   if (!(ps->mask & VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT))
      return;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   const uint32_t local_size_total =
      cs->cs.local_size.x * cs->cs.local_size.y * cs->cs.local_size.z;
   const bool indirect = info->indirect.buffer_dev_addr != 0;

   struct pan_ptr addr_mem = {0};
   if (indirect) {
      addr_mem = panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(uint64_t), 8);
      if (!addr_mem.gpu) {
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }
      if (!ps->inherited)
         *((uint64_t *)addr_mem.cpu) =
            ps->addrs[PANVK_PIPELINE_STAT_CS_INVOCATIONS];
   }

   panvk_cond_render(cmdbuf, b) {
      if (indirect) {
         if (ps->inherited) {
            struct cs_index dst = cs_scratch_reg64(b, 0);
            struct cs_index tmp = cs_scratch_reg64(b, 2);
            cs_move64_to(b, dst, addr_mem.gpu);
            cs_load64_to(
               b, tmp, cs_subqueue_ctx_reg(b),
               offsetof(struct panvk_cs_subqueue_context,
                        pipeline_stat_addrs[PANVK_PIPELINE_STAT_CS_INVOCATIONS]));
            cs_store64(b, tmp, dst, 0);
            cs_flush_stores(b);
         }

         struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);
         struct panlib_update_pipeline_stats_dispatch_indirect_args args = {
            .stat_addr_ptr = addr_mem.gpu,
            .cmd = info->indirect.buffer_dev_addr,
            .local_size_total = local_size_total,
         };
         panlib_update_pipeline_stats_dispatch_indirect_struct(
            &precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
      } else {
         uint64_t groups = (uint64_t)info->direct.wg_count.x *
                           (uint64_t)info->direct.wg_count.y *
                           (uint64_t)info->direct.wg_count.z;
         uint64_t invocations = groups * (uint64_t)local_size_total;
         if (invocations == 0)
            continue;

         struct cs_index addr = cs_scratch_reg64(b, 0);
         struct cs_index val = cs_scratch_reg64(b, 2);
         struct cs_index scratch = cs_scratch_reg64(b, 4);

         if (ps->inherited) {
            cs_load64_to(
               b, addr, cs_subqueue_ctx_reg(b),
               offsetof(struct panvk_cs_subqueue_context,
                        pipeline_stat_addrs[PANVK_PIPELINE_STAT_CS_INVOCATIONS]));
            cs_if(b, MALI_CS_CONDITION_NEQUAL, addr) {
               cs_load64_to(b, val, addr, 0);
               cs_flush_loads(b);
               panvk_cs_add_u64_const(b, val, invocations, scratch);
               cs_store64(b, val, addr, 0);
            }
         } else if (ps->addrs[PANVK_PIPELINE_STAT_CS_INVOCATIONS]) {
            cs_move64_to(b, addr,
                         ps->addrs[PANVK_PIPELINE_STAT_CS_INVOCATIONS]);
            cs_load64_to(b, val, addr, 0);
            cs_flush_loads(b);
            panvk_cs_add_u64_const(b, val, invocations, scratch);
            cs_store64(b, val, addr, 0);
         }
         cs_flush_stores(b);
      }
   }
}

static bool
compute_push_ubos_sets_dirty(const struct panvk_cmd_buffer *cmdbuf,
                             const struct panvk_shader_variant *cs)
{
   if (!compute_sets_dirty(cmdbuf, cs->fau.push_ubo_set_mask))
      return false;

   if (!PANVK_PERF(CSF_DESC_DIRTY) ||
       !cmdbuf->state.compute.csf_dirty_sets_valid ||
       !cmdbuf->state.compute.csf_push_set_dirty_valid)
      return true;

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.compute.desc_state;
   const uint32_t push_slot = desc_state->push_set.slot;
   if (!desc_state->push_set.mem.gpu ||
       desc_state->push_set.mem.gpu !=
          desc_state->user_descriptor_tables[push_slot].dev_addr)
      return true;

   const uint32_t dirty_non_push =
      cmdbuf->state.compute.csf_dirty_sets & ~BITFIELD_BIT(push_slot);
   if (dirty_non_push & cs->fau.push_ubo_set_mask)
      return true;

   const uint64_t dirty_descs = cmdbuf->state.compute.csf_push_set_dirty_descs;
   for (uint32_t u = 0; u < cs->fau.push_ubo_count; u++) {
      const struct panvk_fau_push_ubo *pu = &cs->fau.push_ubos[u];
      if (pu->set == push_slot &&
          (pu->desc_idx >= 64 || (dirty_descs & BITFIELD64_BIT(pu->desc_idx))))
         return true;
   }

   return false;
}

static bool
cs_push_ubos_dirty(const struct panvk_cmd_buffer *cmdbuf,
                   const struct panvk_shader_variant *cs)
{
   if (!cs->fau.push_ubo_count)
      return false;

   return compute_state_dirty(cmdbuf, CS) ||
          compute_push_ubos_sets_dirty(cmdbuf, cs);
}

static void
cmd_dispatch(struct panvk_cmd_buffer *cmdbuf, struct panvk_dispatch_info *info)
{
   const struct panvk_shader_variant *cs =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);
   VkResult result;

   /* If there's no compute shader, we can skip the dispatch. */
   if (!panvk_priv_mem_check_alloc(cs->spd))
      return;

   const struct panvk_shader_desc_info *cs_desc_info =
      &cmdbuf->state.compute.shader->desc_info;
   struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.compute.desc_state;
   struct panvk_shader_desc_state *cs_desc_state =
      &cmdbuf->state.compute.cs.desc;

   struct pan_compute_dim dim = {
      info->direct.wg_count.x,
      info->direct.wg_count.y,
      info->direct.wg_count.z,
   };
   bool indirect = info->indirect.buffer_dev_addr != 0;

   uint64_t tsd =
      panvk_per_arch(cmd_dispatch_prepare_tls)(cmdbuf, cs, &dim, indirect);
   if (!tsd)
      return;

   desc_state->push_set.consumed = true;

   panvk_per_arch(cmd_prepare_dispatch_sysvals)(cmdbuf, info);

   bool driver_set_updated = false;
   result = prepare_driver_set(cmdbuf, &driver_set_updated);
   if (result != VK_SUCCESS)
      return;

   const bool indirect_patches_nwg =
      info->indirect.buffer_dev_addr != 0 &&
      (shader_uses_sysval(cs, compute, num_work_groups.x) ||
       shader_uses_sysval(cs, compute, num_work_groups.y) ||
       shader_uses_sysval(cs, compute, num_work_groups.z));
   if (cs_push_ubos_dirty(cmdbuf, cs))
      compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   uint64_t push_uniforms_gpu = cmdbuf->state.compute.push_uniforms;
   if (compute_state_dirty(cmdbuf, PUSH_UNIFORMS) ||
       !push_uniforms_gpu || indirect_patches_nwg) {
      struct pan_ptr push_uniforms;
      result = panvk_per_arch(cmd_prepare_compute_push_uniforms)(
         cmdbuf, cs, &push_uniforms);
      if (result != VK_SUCCESS)
         return;
      push_uniforms_gpu = push_uniforms.gpu;
      if (cs->fau.push_ubo_count) {
         struct cs_builder *cb =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
         panvk_per_arch(cmd_emit_fau_push_ubos)(
            cmdbuf, cb, desc_state, cs, push_uniforms.gpu, 1, false, false);
      }
      /* Indirect dispatch patches num_work_groups directly in GPU memory, so
       * never cache that FAU buffer for reuse by a later direct dispatch. */
      cmdbuf->state.compute.push_uniforms =
         indirect_patches_nwg ? 0 : push_uniforms.gpu;
      compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
   }

   if (driver_set_updated || !cs_desc_state->res_table ||
       compute_state_dirty(cmdbuf, CS) ||
       compute_sets_dirty(cmdbuf, cs_desc_info->used_set_mask)) {
      result = panvk_per_arch(cmd_prepare_shader_res_table)(
         cmdbuf, desc_state, cs_desc_info, cs_desc_state, 1);
      if (result != VK_SUCCESS)
         return;
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   /* Copy the global TLS pointer and size to the per-job TSD. */
   if (cs->info.tls_size && tsd != cmdbuf->state.tls.desc.gpu) {
      cs_move64_to(b, cs_scratch_reg64(b, 0), cmdbuf->state.tls.desc.gpu);
      cs_load32_to(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_load64_to(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_move64_to(b, cs_scratch_reg64(b, 0), tsd);
      cs_store32(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_store64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_flush_stores(b);
   }

   panvk_per_arch(cmd_dispatch_shader)(cmdbuf, cs, cs_desc_state,
                                       push_uniforms_gpu, tsd, info);
   update_pipeline_stats_dispatch(cmdbuf, cs, info);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDispatchBase)(VkCommandBuffer commandBuffer,
                                uint32_t baseGroupX, uint32_t baseGroupY,
                                uint32_t baseGroupZ, uint32_t groupCountX,
                                uint32_t groupCountY, uint32_t groupCountZ)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
   if (cmdbuf->state.pipeline_stats.meta_depth == 0)
      panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, NULL);
   const struct panvk_shader_variant *shader =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);
   struct panvk_dispatch_info info = {
      .wg_base = {baseGroupX, baseGroupY, baseGroupZ},
      .direct.wg_count = {groupCountX, groupCountY, groupCountZ},
      .barrier = PANVK_CSF_BARRIER_SYNC,
   };

   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_COMPUTE, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_DISPATCH);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_instr_end_args instr_info = {
      .dispatch = {
         .base_group_x = baseGroupX,
         .base_group_y = baseGroupY,
         .base_group_z = baseGroupZ,
         .group_count_x = groupCountX,
         .group_count_y = groupCountY,
         .group_count_z = groupCountZ,
         .group_size_x = shader->cs.local_size.x,
         .group_size_y = shader->cs.local_size.y,
         .group_size_z = shader->cs.local_size.z,
      }};
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
}

void
panvk_per_arch(cmd_dispatch_indirect_addr)(struct panvk_cmd_buffer *cmdbuf,
                                           uint64_t buffer_dev_addr)
{
   /* Use PANVK_CSF_BARRIER_WAIT (not SYNC) so callers inside GPU-driven
    * variable-iteration cs_while/cs_if blocks never desynchronize the CPU
    * relative_sync_point from GPU sync64_add counts.
    */
   struct panvk_dispatch_info info = {
      .indirect.buffer_dev_addr = buffer_dev_addr,
      .barrier = PANVK_CSF_BARRIER_WAIT,
   };

   cmd_dispatch(cmdbuf, &info);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDispatchIndirect)(VkCommandBuffer commandBuffer,
                                    VkBuffer _buffer, VkDeviceSize offset)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
   if (cmdbuf->state.pipeline_stats.meta_depth == 0)
      panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, NULL);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   uint64_t buffer_gpu = panvk_buffer_gpu_ptr(buffer, offset);
   struct panvk_dispatch_info info = {
      .indirect.buffer_dev_addr = buffer_gpu,
      .barrier = PANVK_CSF_BARRIER_SYNC,
   };

   panvk_per_arch(panvk_instr_begin_work)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_instr_end_args instr_info = {.dispatch_indirect = {
                                                .buffer_gpu = buffer_gpu,
                                             }};
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
}
