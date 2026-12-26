/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
 * Copyright © 2026 NXP
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "genxml/gen_macros.h"

#include "drm-uapi/panthor_drm.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_draw.h"
#include "panvk_cmd_frame_shaders.h"
#include "panvk_cmd_meta.h"
#include "panvk_cmd_precomp.h"
#include "panvk_cmd_ts.h"
#include "panvk_device.h"
#include "panvk_device_memory.h"
#include "panvk_entrypoints.h"
#include "panvk_image.h"
#include "panvk_image_view.h"
#include "panvk_instance.h"
#include "panvk_instr.h"
#include "panvk_priv_bo.h"
#include "panvk_query_pool.h"
#include "panvk_shader.h"
#include "panvk_tracepoints.h"

#include "pan_desc.h"
#include "pan_earlyzs.h"
#include "libpan/tess_helper.h"
#include "pan_encoder.h"
#include "pan_format.h"
#include "pan_jc.h"
#include "pan_props.h"
#include "pan_samples.h"
#include "pan_shader.h"

#include "util/bitscan.h"
#include "nir_builder.h"
#include "vk_android.h"
#include "vk_format.h"
#include "vk_meta.h"
#include "vk_pipeline_layout.h"
#include "vk_render_pass.h"
#include "poly/geometry.h"

static inline bool
cmdbuf_skips_gpu_heap_ops(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return panvk_device_uses_kbase(dev);
}

static inline bool
cmdbuf_emits_gpu_heap_ops(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return !cmdbuf_skips_gpu_heap_ops(cmdbuf) ||
          panvk_device_kbase_heap_ops(dev);
}

/* 单变量探针（heap-ops-dynamic-20261102）：在全量堆操作基础上单独抑制某一侧。 */
static inline bool
cmdbuf_emits_gpu_vt_end(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return cmdbuf_emits_gpu_heap_ops(cmdbuf) &&
          !panvk_device_kbase_heap_ops_no_vt_end(dev);
}

static inline bool
cmdbuf_emits_gpu_finish_fragment(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return cmdbuf_emits_gpu_heap_ops(cmdbuf) &&
          !panvk_device_kbase_heap_ops_no_frag(dev);
}

/* 单变量探针（heap-op-timing-20261102）：堆操作发射时序的两个开关。 */
static inline bool
cmdbuf_emits_gpu_vt_start_lead(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return cmdbuf_emits_gpu_vt_end(cmdbuf) &&
          panvk_device_kbase_heap_vt_start_lead(dev);
}

static inline bool
cmdbuf_uses_gpu_vt_end_sync(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   return cmdbuf_emits_gpu_vt_end(cmdbuf) &&
          panvk_device_kbase_heap_vt_end_sync(dev);
}

static bool
render_needs_zs_crc_ext(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct pan_fb_desc_info info = {
      .fb = &render->fb.layout,
      .store = &render->fb.store,
   };
   if (GENX(pan_fb_needs_zs_crc_ext)(&info))
      return true;
   if (cmdbuf_skips_gpu_heap_ops(cmdbuf))
      return false;

   struct pan_fb_desc_info info_spill = {
      .fb = &render->fb.layout,
      .store = &render->fb.spill.store,
   };

   return GENX(pan_fb_needs_zs_crc_ext)(&info_spill);
}

static bool
render_get_crc_info(struct panvk_cmd_buffer *cmdbuf,
                    struct pan_fb_crc_rt_info *crc_info)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct pan_fb_desc_info fbd_info = {
      .fb = &render->fb.layout,
      .store = &render->fb.store,
   };
   return GENX(pan_fb_get_crc_rt_info)(&fbd_info, crc_info);
}

static bool
render_needs_crc_patch(struct panvk_cmd_buffer *cmdbuf)
{
   struct pan_fb_crc_rt_info crc_info;
   return render_get_crc_info(cmdbuf, &crc_info);
}

#if PAN_ARCH < 14
static enum cs_reg_perm
provoking_vertex_fn_reg_perm_cb(struct cs_builder *b, unsigned reg)
{
   return CS_REG_RW;
}

#define PROVOKING_VERTEX_FN_MAX_SIZE 512

static size_t
generate_fn_set_fbds_provoking_vertex(struct panvk_device *dev,
                                      struct cs_buffer fn_mem, bool has_zs_ext,
                                      uint32_t rt_count,
                                      uint32_t *dump_region_size)
{
   const struct drm_panthor_csif_info *csif_info =
      panvk_get_csif_props(dev);

   struct cs_builder b;
   struct cs_builder_conf conf = {
      .nr_registers = csif_info->cs_reg_count,
      .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
      .reg_perm = provoking_vertex_fn_reg_perm_cb,
      .ls_sb_slot = SB_ID(LS),
   };
   cs_builder_init(&b, &conf, fn_mem);

   struct cs_function function;
   struct cs_function_ctx function_ctx = {
      .ctx_reg = cs_subqueue_ctx_reg(&b),
      .dump_addr_offset =
         offsetof(struct panvk_cs_subqueue_context, reg_dump_addr),
   };

   cs_function_def(&b, &function, function_ctx) {
      uint32_t fbd_sz = get_fbd_size(has_zs_ext, rt_count);

      /* argument passed in by the caller */
      struct cs_index fbd_count = cs_scratch_reg32(&b, 0);

      /* normal scratch regs */
      struct cs_index scratch_reg = cs_scratch_reg32(&b, 1);
      struct cs_index fbd_addr = cs_scratch_reg64(&b, 2);

      cs_add_imm64(&b, fbd_addr, cs_sr_reg64(&b, FRAGMENT, FBD_POINTER), 0);

      cs_while(&b, MALI_CS_CONDITION_GREATER, fbd_count) {
         /* provoking_vertex flag is bit 14 of word 11 */
         unsigned offset = 11 * 4;
         cs_load32_to(&b, scratch_reg, fbd_addr, offset);
         cs_flush_loads(&b);
         cs_add_imm32(&b, scratch_reg, scratch_reg, -(1 << 14));
         cs_store32(&b, scratch_reg, fbd_addr, offset);
         cs_flush_stores(&b);

         cs_add_imm32(&b, fbd_count, fbd_count, -1);
         cs_add_imm64(&b, fbd_addr, fbd_addr, fbd_sz);
      }
   }

   assert(cs_is_valid(&b));
   cs_end(&b);
   cs_builder_fini(&b);

   *dump_region_size = function.dump_size;

   return function.length * sizeof(uint64_t);
}

static uint32_t
get_fn_set_fbds_provoking_vertex_idx(bool has_zs_ext, uint32_t rt_count)
{
   assert(rt_count >= 1 && rt_count <= MAX_RTS);
   uint32_t idx = has_zs_ext * MAX_RTS + (rt_count - 1);
   assert(idx < 2 * MAX_RTS);
   return idx;
}

static uint32_t
calc_fn_set_fbds_provoking_vertex_idx(struct panvk_cmd_buffer *cmdbuf)
{
   const bool has_zs_ext = render_needs_zs_crc_ext(cmdbuf);
   return get_fn_set_fbds_provoking_vertex_idx(
      has_zs_ext, cmdbuf->state.gfx.render.fb.layout.rt_count);
}

VkResult
panvk_per_arch(device_draw_context_init)(struct panvk_device *dev)
{
   dev->draw_ctx = vk_zalloc(&dev->vk.alloc,
            sizeof(struct panvk_device_draw_context),
            _Alignof(struct panvk_device_draw_context),
            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (dev->draw_ctx == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   uint32_t fns_bo_size = PROVOKING_VERTEX_FN_MAX_SIZE * 2 * MAX_RTS;

   VkResult result = panvk_priv_bo_create(
      dev, fns_bo_size,
      panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_WB_MMAP),
      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &dev->draw_ctx->fns_bo);
   if (result != VK_SUCCESS)
      goto free_draw_ctx;

   for (uint32_t has_zs_ext = 0; has_zs_ext <= 1; has_zs_ext++) {
      for (uint32_t rt_count = 1; rt_count <= MAX_RTS; rt_count++) {
         uint32_t idx =
            get_fn_set_fbds_provoking_vertex_idx(has_zs_ext, rt_count);
         /* Check that we have calculated a fn_stride if we need it to offset
          * addresses. */
         assert(idx == 0 ||
                dev->draw_ctx->fn_set_fbds_provoking_vertex_stride != 0);
         size_t offset =
            idx * dev->draw_ctx->fn_set_fbds_provoking_vertex_stride;

         struct cs_buffer fn_mem = {
            .cpu = dev->draw_ctx->fns_bo->addr.host + offset,
            .gpu = dev->draw_ctx->fns_bo->addr.dev + offset,
            .capacity = PROVOKING_VERTEX_FN_MAX_SIZE / sizeof(uint64_t),
         };

         uint32_t dump_region_size;
         size_t fn_length =
            generate_fn_set_fbds_provoking_vertex(dev, fn_mem, has_zs_ext,
                                                  rt_count, &dump_region_size);

         /* All functions must have the same length */
         assert(idx == 0 ||
                fn_length == dev->draw_ctx->fn_set_fbds_provoking_vertex_stride);
         dev->draw_ctx->fn_set_fbds_provoking_vertex_stride = fn_length;
         dev->dump_region_size[PANVK_SUBQUEUE_FRAGMENT] =
            MAX2(dev->dump_region_size[PANVK_SUBQUEUE_FRAGMENT],
                 dump_region_size);
      }
   }

   panvk_priv_bo_flush(dev->draw_ctx->fns_bo, 0, fns_bo_size);

   return VK_SUCCESS;

free_draw_ctx:
   vk_free(&dev->vk.alloc, dev->draw_ctx);
   return result;
}

void
panvk_per_arch(device_draw_context_cleanup)(struct panvk_device *dev)
{
   panvk_priv_bo_unref(dev->draw_ctx->fns_bo);
   vk_free(&dev->vk.alloc, dev->draw_ctx);
}
#endif /* PAN_ARCH < 14 */

static void
prepare_vi(struct panvk_cmd_buffer *cmdbuf)
{
   if (!dyn_gfx_state_dirty(cmdbuf, VI) &&
       !dyn_gfx_state_dirty(cmdbuf, VI_BINDINGS_VALID))
      return;

   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;

   cmdbuf->state.gfx.vi.attribs_changing_on_base_instance = 0;
   u_foreach_bit(i, vi->attributes_valid) {
      const struct vk_vertex_binding_state *binding =
         &vi->bindings[vi->attributes[i].binding];
      const uint32_t stride =
         dyns->vi_binding_strides[vi->attributes[i].binding];

      if (binding->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE && stride != 0) {
         cmdbuf->state.gfx.vi.attribs_changing_on_base_instance |=
            BITFIELD_BIT(i);
      }
   }
}

static void
emit_vs_attrib(struct panvk_cmd_buffer *cmdbuf,
               uint32_t attrib_idx, uint32_t vb_desc_offset,
               struct mali_attribute_packed *desc)
{
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;
   const struct vk_vertex_attribute_state *attrib_info =
      &vi->attributes[attrib_idx];
   const struct vk_vertex_binding_state *buf_info =
      &vi->bindings[attrib_info->binding];
   const uint32_t stride = dyns->vi_binding_strides[attrib_info->binding];
   bool per_instance = buf_info->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE;
   enum pipe_format f = vk_format_to_pipe_format(attrib_info->format);
   unsigned buf_idx = vb_desc_offset + attrib_info->binding;

   pan_pack(desc, ATTRIBUTE, cfg) {
      cfg.offset = attrib_info->offset;

      if (per_instance)
         cfg.offset += cmdbuf->state.gfx.vi.base_instance * stride;

      cfg.format = GENX(pan_format_from_pipe_format)(f)->hw;
      cfg.table = 0;
      cfg.buffer_index = buf_idx;
      cfg.stride = stride;
      const enum mali_attribute_frequency inst_freq =
         (cmdbuf->state.gfx.gs.shader || cmdbuf->state.gfx.tcs.shader)
            ? MALI_ATTRIBUTE_FREQUENCY_VERTEX
            : MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
      if (!per_instance) {
         /* Per-vertex */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset_enable = true;
      } else if (buf_info->divisor == 1) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         cfg.frequency = inst_freq;
      } else if (buf_info->divisor == 0) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         /* HW doesn't support a zero divisor, but we can achieve the same by
          * not using a divisor and setting the stride to zero */
         cfg.frequency = inst_freq;
         cfg.stride = 0;
      } else if (util_is_power_of_two_or_zero(buf_info->divisor)) {
         /* Per-instance, POT divisor */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D_POT_DIVISOR;
         cfg.frequency = inst_freq;
         cfg.divisor_r = __builtin_ctz(buf_info->divisor);
      } else {
         /* Per-instance, NPOT divisor */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D_NPOT_DIVISOR;
         cfg.frequency = inst_freq;
         cfg.divisor_d = pan_compute_npot_divisor(
            buf_info->divisor, &cfg.divisor_r, &cfg.divisor_e);
      }
   }
}

static VkResult
prepare_vs_driver_set(struct panvk_cmd_buffer *cmdbuf, uint32_t repeat_count)
{
   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   struct panvk_shader_desc_state *vs_desc_state = &cmdbuf->state.gfx.vs.desc;
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;

   uint32_t vb_count = 0;
   u_foreach_bit(i, vi->attributes_valid)
      vb_count = MAX2(vi->attributes[i].binding + 1, vb_count);

   uint32_t vb_offset = vs_desc_info->dyn_bufs.count + MAX_VS_ATTRIBS + 1;
   uint32_t desc_count = vb_offset + vb_count;

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, repeat_count * desc_count * PANVK_DESCRIPTOR_SIZE,
      PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (!driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct mali_attribute_packed oob_attrib_desc;
   struct mali_sampler_packed dummy_sampler_desc;
   STATIC_ASSERT(sizeof(oob_attrib_desc) == sizeof(*descs));
   STATIC_ASSERT(sizeof(dummy_sampler_desc) == sizeof(*descs));

   /* Write a specialized AttributeDescriptor and rely on OOB behavior */
   pan_pack(&oob_attrib_desc, ATTRIBUTE, cfg) {
      cfg.table = 17; /* Invalid table, ensuring OOB access */
      cfg.format = (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
   }
   pan_pack(&dummy_sampler_desc, SAMPLER, cfg) {
      cfg.clamp_integer_array_indices = false;
   }

   for (uint32_t r = 0; r < repeat_count; r++) {
      for (uint32_t i = 0; i < MAX_VS_ATTRIBS; i++) {
         if (vi->attributes_valid & BITFIELD_BIT(i)) {
            emit_vs_attrib(cmdbuf, i, vb_offset,
                           (struct mali_attribute_packed *)(&descs[i]));
         } else {
            memcpy(&descs[i], &oob_attrib_desc, sizeof(oob_attrib_desc));
         }
      }

      /* Dummy sampler always comes right after the vertex attribs. */
      memcpy(&descs[MAX_VS_ATTRIBS], &dummy_sampler_desc,
             sizeof(dummy_sampler_desc));

      panvk_per_arch(cmd_fill_dyn_bufs)(
         desc_state, vs_desc_info,
         (struct mali_buffer_packed *)(&descs[MAX_VS_ATTRIBS + 1]));

      for (uint32_t i = 0; i < vb_count; i++) {
         const struct panvk_attrib_buf *vb = &cmdbuf->state.gfx.vb.bufs[i];
         const bool nulldesc = (vb->address == 0 && vb->size == 0);

         if ((vi->bindings_valid & BITFIELD_BIT(i)) && !nulldesc) {
            pan_cast_and_pack(&descs[vb_offset + i], BUFFER, cfg) {
               cfg.address = vb->address;
               cfg.size = vb->size;
            }
         } else {
            /* Write a NullDescriptor and rely on OOB behavior */
            pan_cast_and_pack(&descs[vb_offset + i], NULL_DESCRIPTOR, cfg)
               ;
         }
      }

      descs += desc_count;
   }

   vs_desc_state->driver_set.dev_addr = driver_set.gpu;
   vs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   if (!PANVK_PERF(CSF_DESC_DIRTY))
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
   return VK_SUCCESS;
}

static bool
gfx_sets_dirty(const struct panvk_cmd_buffer *cmdbuf, uint32_t used_set_mask)
{
   if (!gfx_state_dirty(cmdbuf, DESC_STATE))
      return false;

   if (!PANVK_PERF(CSF_DESC_DIRTY) || !cmdbuf->state.gfx.csf_dirty_sets_valid)
      return true;

   return (cmdbuf->state.gfx.csf_dirty_sets & used_set_mask) != 0;
}

/* Only valid to call after prepare_vi() */
static bool
vs_driver_set_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   /* If any of the attributes change on base instance and the base instance
    * has changed, we need to re-emit regardless of what API state is dirty.
    * prepare_draw() ensures that BASE_INSTANCE is always dirty for indirect
    * draws.
    */
   if (cmdbuf->state.gfx.vi.attribs_changing_on_base_instance &&
       gfx_state_dirty(cmdbuf, BASE_INSTANCE))
      return true;

   if (cmdbuf->state.gfx.vs.desc_repeat_count != 0 ||
       !cmdbuf->state.gfx.vs.desc.driver_set.dev_addr)
      return true;

   if (dyn_gfx_state_dirty(cmdbuf, VI) ||
       dyn_gfx_state_dirty(cmdbuf, VI_BINDINGS_VALID) ||
       dyn_gfx_state_dirty(cmdbuf, VI_BINDING_STRIDES) ||
       gfx_state_dirty(cmdbuf, VB) || gfx_state_dirty(cmdbuf, VS) ||
       gfx_state_dirty(cmdbuf, TCS) || gfx_state_dirty(cmdbuf, TES) ||
       gfx_state_dirty(cmdbuf, GS))
      return true;

   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   if (vs_desc_info->dyn_bufs.count &&
       gfx_sets_dirty(cmdbuf, vs_desc_info->used_set_mask))
      return true;

   return false;
}

static bool
vs_desc_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   if (vs_driver_set_dirty(cmdbuf))
      return true;

   uint32_t used_set_mask = cmdbuf->state.gfx.vs.shader->desc_info.used_set_mask;
   if (!cmdbuf->state.gfx.gs.shader && cmdbuf->state.gfx.tes.shader)
      used_set_mask |= cmdbuf->state.gfx.tes.shader->desc_info.used_set_mask;

   return gfx_sets_dirty(cmdbuf, used_set_mask) ||
          !cmdbuf->state.gfx.vs.desc.res_table;
}

static VkResult
prepare_vs_desc(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_draw_info *draw)
{
   prepare_vi(cmdbuf);

   bool driver_set_dirty = vs_driver_set_dirty(cmdbuf);
   if (!driver_set_dirty && !vs_desc_dirty(cmdbuf))
      return VK_SUCCESS;

   cmdbuf->state.gfx.vs.desc_repeat_count = 0;
   if (draw->indirect.buffer_dev_addr) {
      /* BASE_INSTANCE is always dirty for indirect draws so it's safe to look
       * at the draw info here.
       */
      assert(gfx_state_dirty(cmdbuf, BASE_INSTANCE));
      if (cmdbuf->state.gfx.vi.attribs_changing_on_base_instance) {
         cmdbuf->state.gfx.vs.desc_repeat_count = draw->indirect.draw_count;
         driver_set_dirty = true;
      }
   }

   const uint32_t repeat_count =
      MAX2(cmdbuf->state.gfx.vs.desc_repeat_count, 1);

   VkResult result;
   if (driver_set_dirty) {
      result = prepare_vs_driver_set(cmdbuf, repeat_count);
      if (result != VK_SUCCESS)
         return result;
   }

   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   struct panvk_shader_desc_state *vs_desc_state = &cmdbuf->state.gfx.vs.desc;

   result = panvk_per_arch(cmd_prepare_shader_res_table)(
      cmdbuf, desc_state, vs_desc_info, vs_desc_state, repeat_count);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static const struct panvk_shader_variant *
get_depth_bounds_null_fs(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct vk_shader *vk_sh = p_atomic_read(&dev->depth_bounds.null_fs);
   if (likely(vk_sh))
      return panvk_shader_depth_bounds_variant(
         container_of(vk_sh, struct panvk_shader, vk));

   simple_mtx_lock(&dev->depth_bounds.lock);
   vk_sh = dev->depth_bounds.null_fs;
   if (!vk_sh) {
      VkResult res =
         panvk_per_arch(create_depth_bounds_null_fs)(dev, &vk_sh);
      if (res == VK_SUCCESS)
         p_atomic_set(&dev->depth_bounds.null_fs, vk_sh);
      else
         vk_command_buffer_set_error(&cmdbuf->vk, res);
   }
   simple_mtx_unlock(&dev->depth_bounds.lock);

   return vk_sh ? panvk_shader_depth_bounds_variant(
                     container_of(vk_sh, struct panvk_shader, vk))
                : NULL;
}

static inline bool
panvk_fs_stats_active(const struct panvk_cmd_buffer *cmdbuf)
{
   return cmdbuf->state.pipeline_stats.meta_depth == 0 &&
          !cmdbuf->state.gfx.vk_meta &&
          !panvk_rasterizer_discard(&cmdbuf->state.gfx,
                                    &cmdbuf->vk.dynamic_graphics_state) &&
          cmdbuf->state.gfx.fs.shader != NULL &&
          (cmdbuf->state.pipeline_stats.mask &
           VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT) != 0;
}

static const struct panvk_shader_variant *
get_fs_variant_slow(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_shader *shader =
      (struct panvk_shader *)cmdbuf->state.gfx.fs.shader;
   if (panvk_depth_bounds_active(&cmdbuf->state.gfx,
                                 &cmdbuf->vk.dynamic_graphics_state)) {
      if (shader) {
         VkResult err = VK_SUCCESS;
         const struct panvk_shader_variant *db =
            panvk_per_arch(shader_get_fs_variant_lazy)(
               dev, shader, PANVK_FS_VARIANT_DEPTH_BOUNDS, &err);
         if (!db && err != VK_SUCCESS)
            vk_command_buffer_set_error(&cmdbuf->vk, err);
         return db;
      }
      return get_depth_bounds_null_fs(cmdbuf);
   }

   if (cmdbuf->state.gfx.fs.stats_active && shader) {
      VkResult err = VK_SUCCESS;
      const struct panvk_shader_variant *stats =
         panvk_per_arch(shader_get_fs_variant_lazy)(
            dev, shader, PANVK_FS_VARIANT_STATISTICS, &err);
      if (!stats && err != VK_SUCCESS)
         vk_command_buffer_set_error(&cmdbuf->vk, err);
      return stats;
   }

   return shader ? panvk_shader_hw_variant(shader) : NULL;
}

static inline const struct panvk_shader_variant *
get_fs_variant(struct panvk_cmd_buffer *cmdbuf)
{
   if (unlikely(!cached_fs_required(&cmdbuf->state.gfx,
                                    &cmdbuf->vk.dynamic_graphics_state,
                                    cmdbuf->state.gfx.fs.required)))
      return NULL;

   if (unlikely(cmdbuf->vk.dynamic_graphics_state.ds.depth.bounds_test.enable ||
                cmdbuf->state.gfx.fs.stats_active))
      return get_fs_variant_slow(cmdbuf);

   const struct panvk_shader *shader = cmdbuf->state.gfx.fs.shader;
   return shader ? panvk_shader_hw_variant(shader) : NULL;
}

static inline const struct panvk_shader_variant *
get_rast_vs(const struct panvk_cmd_buffer *cmdbuf)
{
   if (cmdbuf->state.gfx.gs.shader)
      return panvk_shader_gs_rast_variant(cmdbuf->state.gfx.gs.shader);
   if (cmdbuf->state.gfx.tes.shader)
      return panvk_shader_tes_hw_variant(cmdbuf->state.gfx.tes.shader);
   return panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
}

static void
emit_varying_descs(const struct panvk_cmd_buffer *cmdbuf,
                   struct mali_attribute_packed *descs)
{
   const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);
   const struct panvk_shader_variant *fs =
      panvk_shader_hw_variant(get_fs(cmdbuf));

   const struct pan_varying_layout *vs_layout = &vs->info.varyings.formats;
   const struct pan_varying_layout *fs_format = &fs->info.varyings.formats;
   pan_varying_layout_require_layout(vs_layout);
   pan_varying_layout_require_format(fs_format);

   for (uint32_t i = 0; i < fs_format->count; i++) {
      const struct pan_varying_slot *fs_slot =
         pan_varying_layout_slot_at(fs_format, i);

      /* Skip empty slots and special varyings. */
      if (!fs_slot || fs_slot->section != PAN_VARYING_SECTION_GENERIC)
         continue;

      unsigned offset = 0;
      enum pipe_format format = PIPE_FORMAT_NONE;

      const struct pan_varying_slot *vs_slot =
         pan_varying_layout_find_slot(vs_layout, fs_slot->location);
      if (vs_slot) {
         nir_alu_type base_type = nir_alu_type_get_base_type(fs_slot->alu_type);
         nir_alu_type bit_size = nir_alu_type_get_type_size(vs_slot->alu_type);

         offset = vs_slot->offset;
         format = pan_varying_format(base_type | bit_size, vs_slot->ncomps);
      }

      pan_pack(&descs[i], ATTRIBUTE, cfg) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_VERTEX_PACKET;
         cfg.offset_enable = false;
         cfg.format = GENX(pan_format_from_pipe_format)(format)->hw;
         cfg.table = 61;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset = 1024 + offset;
         /* On v12+, the hardware-controlled buffer is at index 1 for varyings */
         cfg.buffer_index = PAN_ARCH >= 12 ? 1 : 0;
         cfg.attribute_stride = vs_layout->generic_size_B;
         cfg.packet_stride = vs_layout->generic_size_B + 16;
      }
   }
}

static VkResult
prepare_fs_driver_set(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader_desc_info *fs_desc_info =
      &cmdbuf->state.gfx.fs.shader->desc_info;
   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   /* If the shader is using LD_VAR_BUF[_IMM], we do not have to set up
    * Attribute Descriptors for varying loads. */
   const uint32_t desc_count =
      fs_desc_info->fs_varying_attr_desc_count +
      fs_desc_info->dyn_bufs.count + 1;

   /* Common Valhall path: driver set holds only the constant dummy sampler. */
   if (desc_count == 1) {
      uint64_t dummy_addr = panvk_per_arch(device_get_dummy_sampler_addr)(dev);
      if (dummy_addr) {
         fs_desc_state->driver_set.dev_addr = dummy_addr;
         fs_desc_state->driver_set.size = PANVK_DESCRIPTOR_SIZE;
         if (!PANVK_PERF(CSF_DESC_DIRTY))
            gfx_state_set_dirty(cmdbuf, DESC_STATE);
         return VK_SUCCESS;
      }
   }

   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE, PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (desc_count && !driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (fs_desc_info->fs_varying_attr_desc_count > 0)
      emit_varying_descs(cmdbuf, (struct mali_attribute_packed *)(&descs[0]));

   /* Dummy sampler always comes right after the varyings. */
   const uint32_t sampler_idx = fs_desc_info->fs_varying_attr_desc_count;
   pan_cast_and_pack(&descs[sampler_idx], SAMPLER, cfg) {
      cfg.clamp_integer_array_indices = false;
   }

   panvk_per_arch(cmd_fill_dyn_bufs)(
      desc_state, fs_desc_info,
      (struct mali_buffer_packed *)(&descs[sampler_idx + 1]));

   fs_desc_state->driver_set.dev_addr = driver_set.gpu;
   fs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   if (!PANVK_PERF(CSF_DESC_DIRTY))
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
   return VK_SUCCESS;
}

static bool
fs_driver_set_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_shader *fs = get_fs(cmdbuf);
   if (!fs)
      return fs_user_dirty(cmdbuf);

   const struct panvk_shader_desc_info *fs_desc_info = &fs->desc_info;
   if (!cmdbuf->state.gfx.fs.desc.driver_set.dev_addr)
      return true;

   if (fs_user_dirty(cmdbuf))
      return true;

   if (fs_desc_info->fs_varying_attr_desc_count > 0 &&
       (gfx_state_dirty(cmdbuf, VS) || gfx_state_dirty(cmdbuf, TES) ||
        gfx_state_dirty(cmdbuf, GS)))
      return true;

   if (fs_desc_info->dyn_bufs.count > 0 &&
       gfx_sets_dirty(cmdbuf, fs_desc_info->used_set_mask))
      return true;

   return false;
}

static bool
fs_desc_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_shader *fs = get_fs(cmdbuf);
   if (!fs)
      return fs_user_dirty(cmdbuf);

   return fs_driver_set_dirty(cmdbuf) ||
          !cmdbuf->state.gfx.fs.desc.res_table ||
          gfx_sets_dirty(cmdbuf, fs->desc_info.used_set_mask);
}

static VkResult
prepare_fs_desc(struct panvk_cmd_buffer *cmdbuf)
{
   const bool driver_set_dirty = fs_driver_set_dirty(cmdbuf);
   if (!driver_set_dirty && !fs_desc_dirty(cmdbuf))
      return VK_SUCCESS;

   const struct panvk_shader *fs = get_fs(cmdbuf);
   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;

   if (!fs) {
      memset(fs_desc_state, 0, sizeof(*fs_desc_state));
      return VK_SUCCESS;
   }

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;

   VkResult result;
   if (driver_set_dirty) {
      result = prepare_fs_driver_set(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
   }

   result = panvk_per_arch(cmd_prepare_shader_res_table)(
      cmdbuf, desc_state, &fs->desc_info, fs_desc_state, 1);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static VkResult
prepare_stage_desc(struct panvk_cmd_buffer *cmdbuf,
                   const struct panvk_shader *shader,
                   struct panvk_shader_desc_state *stage_desc_state,
                   bool stage_dirty)
{
   if (!shader) {
      memset(stage_desc_state, 0, sizeof(*stage_desc_state));
      return VK_SUCCESS;
   }

   if (!stage_dirty &&
       !gfx_sets_dirty(cmdbuf, shader->desc_info.used_set_mask) &&
       stage_desc_state->res_table != 0)
      return VK_SUCCESS;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader_desc_info *stage_desc_info = &shader->desc_info;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   const uint32_t desc_count = stage_desc_info->dyn_bufs.count + 1;

   uint64_t dummy_addr =
      desc_count == 1 ? panvk_per_arch(device_get_dummy_sampler_addr)(dev) : 0;
   if (dummy_addr) {
      stage_desc_state->driver_set.dev_addr = dummy_addr;
      stage_desc_state->driver_set.size = PANVK_DESCRIPTOR_SIZE;
   } else {
      struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE,
         PANVK_DESCRIPTOR_SIZE);
      if (!driver_set.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      struct panvk_opaque_desc *descs = driver_set.cpu;
      pan_cast_and_pack(&descs[0], SAMPLER, cfg) {
         cfg.clamp_integer_array_indices = false;
      }
      panvk_per_arch(cmd_fill_dyn_bufs)(
         desc_state, stage_desc_info, (struct mali_buffer_packed *)(&descs[1]));

      stage_desc_state->driver_set.dev_addr = driver_set.gpu;
      stage_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   }

   return panvk_per_arch(cmd_prepare_shader_res_table)(
      cmdbuf, desc_state, stage_desc_info, stage_desc_state, 1);
}

static VkResult
prepare_descs(struct panvk_cmd_buffer *cmdbuf,
              const struct panvk_draw_info *draw)
{
   const struct panvk_shader *tcs = cmdbuf->state.gfx.tcs.shader;
   const struct panvk_shader *tes = cmdbuf->state.gfx.tes.shader;
   const struct panvk_shader *gs = cmdbuf->state.gfx.gs.shader;
   struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   VkResult result;

   desc_state->push_set.consumed = true;

   result = prepare_vs_desc(cmdbuf, draw);
   if (result != VK_SUCCESS)
      return result;

   result = prepare_stage_desc(cmdbuf, tcs, &cmdbuf->state.gfx.tcs.desc,
                               gfx_state_dirty(cmdbuf, TCS));
   if (result != VK_SUCCESS)
      return result;

   result = prepare_stage_desc(cmdbuf, tes, &cmdbuf->state.gfx.tes.desc,
                               gfx_state_dirty(cmdbuf, TES));
   if (result != VK_SUCCESS)
      return result;

   result = prepare_stage_desc(cmdbuf, gs, &cmdbuf->state.gfx.gs.desc,
                               gfx_state_dirty(cmdbuf, GS));
   if (result != VK_SUCCESS)
      return result;

   result = prepare_fs_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static bool
has_depth_att(struct panvk_cmd_buffer *cmdbuf)
{
   return (cmdbuf->state.gfx.render.bound_attachments &
           MESA_VK_RP_ATTACHMENT_DEPTH_BIT) != 0;
}

static bool
has_stencil_att(struct panvk_cmd_buffer *cmdbuf)
{
   return (cmdbuf->state.gfx.render.bound_attachments &
           MESA_VK_RP_ATTACHMENT_STENCIL_BIT) != 0;
}

static bool
writes_depth(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   return has_depth_att(cmdbuf) && ds->depth.test_enable &&
          ds->depth.write_enable && ds->depth.compare_op != VK_COMPARE_OP_NEVER;
}

static bool
writes_stencil(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   return has_stencil_att(cmdbuf) && ds->stencil.test_enable &&
          ((ds->stencil.front.write_mask &&
            (ds->stencil.front.op.fail != VK_STENCIL_OP_KEEP ||
             ds->stencil.front.op.pass != VK_STENCIL_OP_KEEP ||
             ds->stencil.front.op.depth_fail != VK_STENCIL_OP_KEEP)) ||
           (ds->stencil.back.write_mask &&
            (ds->stencil.back.op.fail != VK_STENCIL_OP_KEEP ||
             ds->stencil.back.op.pass != VK_STENCIL_OP_KEEP ||
             ds->stencil.back.op.depth_fail != VK_STENCIL_OP_KEEP)));
}

static bool
ds_test_always_passes(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   if (!has_depth_att(cmdbuf))
      return true;

   if (ds->depth.bounds_test.enable)
      return false;

   if (ds->depth.test_enable && ds->depth.compare_op != VK_COMPARE_OP_ALWAYS)
      return false;

   if (ds->stencil.test_enable &&
       (ds->stencil.front.op.compare != VK_COMPARE_OP_ALWAYS ||
        ds->stencil.back.op.compare != VK_COMPARE_OP_ALWAYS))
      return false;

   return true;
}

static inline enum mali_func
translate_compare_func(VkCompareOp comp)
{
   STATIC_ASSERT(VK_COMPARE_OP_NEVER == (VkCompareOp)MALI_FUNC_NEVER);
   STATIC_ASSERT(VK_COMPARE_OP_LESS == (VkCompareOp)MALI_FUNC_LESS);
   STATIC_ASSERT(VK_COMPARE_OP_EQUAL == (VkCompareOp)MALI_FUNC_EQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_LESS_OR_EQUAL == (VkCompareOp)MALI_FUNC_LEQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_GREATER == (VkCompareOp)MALI_FUNC_GREATER);
   STATIC_ASSERT(VK_COMPARE_OP_NOT_EQUAL == (VkCompareOp)MALI_FUNC_NOT_EQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_GREATER_OR_EQUAL ==
                 (VkCompareOp)MALI_FUNC_GEQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_ALWAYS == (VkCompareOp)MALI_FUNC_ALWAYS);

   return (enum mali_func)comp;
}

static enum mali_stencil_op
translate_stencil_op(VkStencilOp in)
{
   switch (in) {
   case VK_STENCIL_OP_KEEP:
      return MALI_STENCIL_OP_KEEP;
   case VK_STENCIL_OP_ZERO:
      return MALI_STENCIL_OP_ZERO;
   case VK_STENCIL_OP_REPLACE:
      return MALI_STENCIL_OP_REPLACE;
   case VK_STENCIL_OP_INCREMENT_AND_CLAMP:
      return MALI_STENCIL_OP_INCR_SAT;
   case VK_STENCIL_OP_DECREMENT_AND_CLAMP:
      return MALI_STENCIL_OP_DECR_SAT;
   case VK_STENCIL_OP_INCREMENT_AND_WRAP:
      return MALI_STENCIL_OP_INCR_WRAP;
   case VK_STENCIL_OP_DECREMENT_AND_WRAP:
      return MALI_STENCIL_OP_DECR_WRAP;
   case VK_STENCIL_OP_INVERT:
      return MALI_STENCIL_OP_INVERT;
   default:
      UNREACHABLE("Invalid stencil op");
   }
}

static enum mali_draw_mode
translate_prim(enum mesa_prim prim)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      return MALI_DRAW_MODE_POINTS;
   case MESA_PRIM_LINES:
      return MALI_DRAW_MODE_LINES;
   case MESA_PRIM_LINE_STRIP:
      return MALI_DRAW_MODE_LINE_STRIP;
   case MESA_PRIM_TRIANGLES:
      return MALI_DRAW_MODE_TRIANGLES;
   case MESA_PRIM_TRIANGLE_STRIP:
      return MALI_DRAW_MODE_TRIANGLE_STRIP;
   case MESA_PRIM_TRIANGLE_FAN:
      return MALI_DRAW_MODE_TRIANGLE_FAN;
   case MESA_PRIM_LINES_ADJACENCY:
      return MALI_DRAW_MODE_LINES_ADJACENCY;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return MALI_DRAW_MODE_LINE_STRIP_ADJACENCY;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return MALI_DRAW_MODE_TRIANGLES_ADJACENCY;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return MALI_DRAW_MODE_TRIANGLE_STRIP_ADJACENCY;
   default:
      UNREACHABLE("Invalid primitive type");
   }
}

static VkResult
update_tls(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_tls_state *state = &cmdbuf->state.tls;
   const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!cmdbuf->state.gfx.tsd) {
      if (!state->desc.gpu) {
         state->desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
         if (!state->desc.gpu)
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }

      cmdbuf->state.gfx.tsd = state->desc.gpu;

      cs_update_vt_ctx(b) {
#if PAN_ARCH >= 12
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_TSD),
                      state->desc.gpu);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_TSD),
                      state->desc.gpu);
#else
         cs_move64_to(b, cs_sr_reg64(b, IDVS, TSD_0), state->desc.gpu);
#endif
      }
   }

   state->info.tls.size =
      MAX3(vs->info.tls_size, fs ? fs->info.tls_size : 0, state->info.tls.size);
   if (cmdbuf->state.gfx.gs.shader || cmdbuf->state.gfx.tcs.shader) {
      const struct panvk_shader_variant *vs_gs_in =
         panvk_shader_gs_in_variant(cmdbuf->state.gfx.vs.shader);
      if (vs_gs_in)
         state->info.tls.size = MAX2(state->info.tls.size, vs_gs_in->info.tls_size);
   }
   if (cmdbuf->state.gfx.tcs.shader) {
      const struct panvk_shader_variant *tcs_cs =
         panvk_shader_tcs_cs_variant(cmdbuf->state.gfx.tcs.shader);
      if (tcs_cs)
         state->info.tls.size = MAX2(state->info.tls.size, tcs_cs->info.tls_size);
   }
   if (cmdbuf->state.gfx.tes.shader) {
      const struct panvk_shader_variant *tes_cs =
         panvk_shader_tes_cs_variant(cmdbuf->state.gfx.tes.shader);
      if (tes_cs)
         state->info.tls.size = MAX2(state->info.tls.size, tes_cs->info.tls_size);
   }
   if (cmdbuf->state.gfx.gs.shader) {
      const struct panvk_shader_variant *gs_cs =
         panvk_shader_gs_cs_variant(cmdbuf->state.gfx.gs.shader);
      if (gs_cs)
         state->info.tls.size = MAX2(state->info.tls.size, gs_cs->info.tls_size);
   }
   return VK_SUCCESS;
}

static enum mali_index_type
index_size_to_index_type(uint32_t size)
{
   switch (size) {
   case 0:
      return MALI_INDEX_TYPE_NONE;
   case 1:
      return MALI_INDEX_TYPE_UINT8;
   case 2:
      return MALI_INDEX_TYPE_UINT16;
   case 4:
      return MALI_INDEX_TYPE_UINT32;
   default:
      assert(!"Invalid index size");
      return MALI_INDEX_TYPE_NONE;
   }
}

static VkResult
build_blend(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_shader_variant *fs, uint64_t *bds_gpu)
{
   uint32_t bd_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
   struct pan_ptr ptr = panvk_cmd_alloc_desc_array(cmdbuf, bd_count, BLEND);
   struct mali_blend_packed *bds = ptr.cpu;

   if (bd_count && !ptr.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (fs) {
      VkResult result = panvk_per_arch(blend_emit_descs)(cmdbuf, fs, bds);
      if (result != VK_SUCCESS)
         return result;
   } else {
      for (unsigned i = 0; i < bd_count; i++) {
         pan_pack(&bds[i], BLEND, cfg) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
         }
      }
   }

   *bds_gpu = ptr.gpu;

   return VK_SUCCESS;
}

static VkResult
prepare_blend(struct panvk_cmd_buffer *cmdbuf)
{
   const bool cb_dirty =
      dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_ONE_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP) ||
      dyn_gfx_state_dirty(cmdbuf, CB_ATTACHMENT_COUNT) ||
      dyn_gfx_state_dirty(cmdbuf, CB_COLOR_WRITE_ENABLES) ||
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
      dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS) ||
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_CONSTANTS) ||
      dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP) ||
      gfx_state_dirty(cmdbuf, RENDER_STATE);

   if (!cb_dirty && !fs_user_dirty(cmdbuf))
      return VK_SUCCESS;

   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   const bool has_fs = fs != NULL;
   const uint32_t rt_outputs =
      has_fs ? ((fs->info.outputs_written >> FRAG_RESULT_DATA0) &
                BITFIELD_MASK(MAX_RTS))
             : 0;

   /* On Valhall (PAN_ARCH >= 10), fixed-function blend descriptors depend only
    * on blend/RT state and the FS color output mask (never on fs_code or FS
    * register types). Skip re-packing and descriptor allocation on FS switches
    * that preserve the output mask when no blend shader was needed. */
   if (!cb_dirty && cmdbuf->state.gfx.cb.emitted &&
       !cmdbuf->state.gfx.cb.info.needs_shader &&
       cmdbuf->state.gfx.cb.emitted_has_fs == has_fs &&
       cmdbuf->state.gfx.cb.emitted_rt_outputs == rt_outputs)
      return VK_SUCCESS;

   uint64_t bds_gpu;
   uint32_t bd_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
   VkResult result = build_blend(cmdbuf, fs, &bds_gpu);
   if (result != VK_SUCCESS)
      return result;

   cmdbuf->state.gfx.cb.emitted = true;
   cmdbuf->state.gfx.cb.emitted_has_fs = has_fs;
   cmdbuf->state.gfx.cb.emitted_rt_outputs = rt_outputs;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_update_vt_ctx(b)
      cs_move64_to(b, cs_sr_reg64(b, IDVS, BLEND_DESC), bds_gpu | bd_count);

   return VK_SUCCESS;
}

#if PAN_ARCH >= 12
static void
prepare_vp(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   const struct vk_viewport_state *vp = &cmdbuf->vk.dynamic_graphics_state.vp;
   uint32_t vp_idx =
      cmdbuf->state.gfx.active_vp_idx < vp->viewport_count
         ? cmdbuf->state.gfx.active_vp_idx
         : 0;
   uint32_t sc_idx =
      cmdbuf->state.gfx.active_vp_idx < vp->scissor_count
         ? cmdbuf->state.gfx.active_vp_idx
         : 0;
   const VkViewport *viewport = &vp->viewports[vp_idx];
   const VkRect2D *scissor = &vp->scissors[sc_idx];

   /* XXX: Switch scissor_array_enable to true and use array based variant
    * for future proofness */

   if (dyn_gfx_state_dirty(cmdbuf, VP_SCISSORS)) {
      struct mali_scissor_packed scissor_box;
      pan_pack(&scissor_box, SCISSOR, cfg) {
         assert(scissor->offset.x >= 0 && scissor->offset.y >= 0);

         int minx = scissor->offset.x;
         int miny = scissor->offset.y;
         int maxx = scissor->offset.x + scissor->extent.width;
         int maxy = scissor->offset.y + scissor->extent.height;

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         /* Clamp scissor to valid range */
         cfg.scissor_minimum_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.scissor_minimum_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.scissor_maximum_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.scissor_maximum_y = CLAMP(maxy, 0, UINT16_MAX);
      }

      struct mali_scissor_packed *scissor_box_ptr = &scissor_box;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   *((uint64_t *)scissor_box_ptr));
   }

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLAMP_RANGE)) {
      struct mali_viewport_packed mali_viewport;
      pan_pack(&mali_viewport, VIEWPORT, cfg) {
         /* The spec says "width must be greater than 0.0" */
         assert(viewport->width >= 0);
         int minx = (int)viewport->x;
         int maxx = (int)(viewport->x + viewport->width);

         /* Viewport height can be negative */
         int miny =
            MIN2((int)viewport->y, (int)(viewport->y + viewport->height));
         int maxy =
            MAX2((int)viewport->y, (int)(viewport->y + viewport->height));

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         /* Clamp viewport to valid range */
         cfg.min_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.min_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.max_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.max_y = CLAMP(maxy, 0, UINT16_MAX);

         float z_min, z_max;
         panvk_depth_range(&cmdbuf->state.gfx,
                           &cmdbuf->vk.dynamic_graphics_state.vp,
                           &z_min, &z_max);
         cfg.min_depth = z_min;
         cfg.max_depth = z_max;
      }

      uint64_t *mali_viewport_ptr = (uint64_t *)&mali_viewport;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, VIEWPORT_HIGH),
                   mali_viewport_ptr[0]);
      cs_move64_to(b, cs_sr_reg64(b, IDVS, VIEWPORT_LOW),
                   mali_viewport_ptr[1]);
   }
}
#else
static void
prepare_vp(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   const struct vk_viewport_state *vp = &cmdbuf->vk.dynamic_graphics_state.vp;
   uint32_t vp_idx =
      cmdbuf->state.gfx.active_vp_idx < vp->viewport_count
         ? cmdbuf->state.gfx.active_vp_idx
         : 0;
   uint32_t sc_idx =
      cmdbuf->state.gfx.active_vp_idx < vp->scissor_count
         ? cmdbuf->state.gfx.active_vp_idx
         : 0;
   const VkViewport *viewport = &vp->viewports[vp_idx];
   const VkRect2D *scissor = &vp->scissors[sc_idx];

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_SCISSORS)) {
      struct mali_scissor_packed scissor_box;
      pan_pack(&scissor_box, SCISSOR, cfg) {

         /* The spec says "width must be greater than 0.0" */
         assert(viewport->width >= 0);
         int minx = (int)viewport->x;
         int maxx = (int)(viewport->x + viewport->width);

         /* Viewport height can be negative */
         int miny =
            MIN2((int)viewport->y, (int)(viewport->y + viewport->height));
         int maxy =
            MAX2((int)viewport->y, (int)(viewport->y + viewport->height));

         assert(scissor->offset.x >= 0 && scissor->offset.y >= 0);
         minx = MAX2(scissor->offset.x, minx);
         miny = MAX2(scissor->offset.y, miny);
         maxx = MIN2(scissor->offset.x + scissor->extent.width, maxx);
         maxy = MIN2(scissor->offset.y + scissor->extent.height, maxy);

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         /* Clamp viewport scissor to valid range */
         cfg.scissor_minimum_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.scissor_minimum_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.scissor_maximum_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.scissor_maximum_y = CLAMP(maxy, 0, UINT16_MAX);
      }

      struct mali_scissor_packed *scissor_box_ptr = &scissor_box;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   *((uint64_t *)scissor_box_ptr));
   }

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLAMP_RANGE)) {
      float z_min, z_max;
      panvk_depth_range(&cmdbuf->state.gfx,
                        &cmdbuf->vk.dynamic_graphics_state.vp, &z_min, &z_max);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, LOW_DEPTH_CLAMP), fui(z_min));
      cs_move32_to(b, cs_sr_reg32(b, IDVS, HIGH_DEPTH_CLAMP), fui(z_max));
   }
}
#endif

static void
prepare_tiler_primitive_size(struct panvk_cmd_buffer *cmdbuf,
                             const struct panvk_draw_info *draw)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   float primitive_size;

   if (!dyn_gfx_state_dirty(cmdbuf, RS_LINE_WIDTH) &&
       !gfx_state_dirty(cmdbuf, VS) &&
       !gfx_state_dirty(cmdbuf, IDVS))
      return;

   switch (u_reduced_prim(cmdbuf->state.gfx.idvs.prim)) {
   /* From the Vulkan spec 1.3.293:
    *
    *    "If maintenance5 is enabled and a value is not written to a variable
    *    decorated with PointSize, a value of 1.0 is used as the size of
    *    points."
    *
    * If no point size is written, ensure that the size is always 1.0f.
    * On v13+, the point size default to 1.0f.
    */
#if PAN_ARCH < 13
   case MESA_PRIM_POINTS: {
      const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);

      if (vs->info.vs.writes_point_size)
         return;

      primitive_size = 1.0f;
      break;
   }
#endif
   case MESA_PRIM_LINES:
      primitive_size = cmdbuf->vk.dynamic_graphics_state.rs.line.width;
      break;
   default:
      return;
   }

#if PAN_ARCH >= 13
   cs_move32_to(b, cs_sr_reg32(b, IDVS, LINE_WIDTH),
                fui(primitive_size));
#else
   cs_move32_to(b, cs_sr_reg32(b, IDVS, PRIMITIVE_SIZE),
                fui(primitive_size));
#endif
}

static uint32_t
calc_enabled_layer_count(struct panvk_cmd_buffer *cmdbuf)
{
   return cmdbuf->state.gfx.render.view_mask ?
      util_bitcount(cmdbuf->state.gfx.render.view_mask) :
      cmdbuf->state.gfx.render.layer_count;
}

static uint32_t
calc_fbd_size(struct panvk_cmd_buffer *cmdbuf)
{
   const bool has_zs_ext = render_needs_zs_crc_ext(cmdbuf);
   return get_fbd_size(has_zs_ext, cmdbuf->state.gfx.render.fb.layout.rt_count);
}

static uint32_t
calc_render_descs_size(struct panvk_cmd_buffer *cmdbuf)
{
   uint32_t fbd_count = calc_enabled_layer_count(cmdbuf);
   uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                    MAX_LAYERS_PER_TILER_DESC);

   /* v14+ supports a maximum of one tiler descriptor.
    * This should be enough since the driver reports maxFramebufferLayers
    * and maxMultiviewViewCount lower or equal to MAX_LAYERS_PER_TILER_DESC. */
   assert(PAN_ARCH < 14 || td_count <= 1);
   static_assert(
      PAN_ARCH < 14 || MAX_FRAMEBUFFER_LAYERS <= MAX_LAYERS_PER_TILER_DESC,
      "MAX_FRAMEBUFFER_LAYERS must be <= max amount of layers a Tiler descriptor can index");
   assert(pan_max_multiview_view_count(PAN_ARCH) <= MAX_LAYERS_PER_TILER_DESC);

   return (calc_fbd_size(cmdbuf) * fbd_count) +
          (td_count * pan_size(TILER_CONTEXT));
}

static void
cs_render_desc_ringbuf_reserve(struct cs_builder *b, uint32_t size)
{
   /* Make sure we don't allocate more than the ringbuf size. */
   assert(size <= RENDER_DESC_RINGBUF_SIZE);

   /* Make sure the allocation is 64-byte aligned. */
   assert(util_is_aligned(size, 64));

   struct cs_index ringbuf_sync = cs_scratch_reg64(b, 0);
   struct cs_index sz_reg = cs_scratch_reg32(b, 2);

   cs_load64_to(
      b, ringbuf_sync, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.syncobj));

   /* Wait for the other end to release memory. */
   cs_move32_to(b, sz_reg, size - 1);
   cs_sync32_wait(b, false, MALI_CS_CONDITION_GREATER, sz_reg, ringbuf_sync);

   /* Decrement the syncobj to reflect the fact we're reserving memory. */
   cs_move32_to(b, sz_reg, -size);
   cs_sync32_add(b, false, MALI_CS_SYNC_SCOPE_CSG, sz_reg, ringbuf_sync,
                 cs_now());
}

static void
cs_render_desc_ringbuf_move_ptr(struct cs_builder *b, uint32_t size,
                                bool wrap_around)
{
   struct cs_index scratch_reg = cs_scratch_reg32(b, 0);
   struct cs_index ptr_lo = cs_scratch_reg32(b, 2);
   struct cs_index pos = cs_scratch_reg32(b, 4);

   cs_load_to(
      b, cs_scratch_reg_tuple(b, 2, 3), cs_subqueue_ctx_reg(b),
      BITFIELD_MASK(3),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.ptr));

   /* Update the relative position and absolute address. */
   cs_add_imm32(b, ptr_lo, ptr_lo, size);
   cs_add_imm32(b, pos, pos, size);

   /* Wrap-around. */
   if (likely(wrap_around)) {
      cs_add_imm32(b, scratch_reg, pos, -RENDER_DESC_RINGBUF_SIZE);

      cs_if(b, MALI_CS_CONDITION_GEQUAL, scratch_reg) {
         cs_add_imm32(b, ptr_lo, ptr_lo, -RENDER_DESC_RINGBUF_SIZE);
         cs_add_imm32(b, pos, pos, -RENDER_DESC_RINGBUF_SIZE);
      }
   }

   cs_store(
      b, cs_scratch_reg_tuple(b, 2, 3), cs_subqueue_ctx_reg(b),
      BITFIELD_MASK(3),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.ptr));
   cs_flush_stores(b);
}

static bool get_first_provoking_vertex(struct panvk_cmd_buffer *cmdbuf);

/* Write layer count information to the subqueue ctx so that it can be read by
 * secondary cmdbufs */
static void
prepare_layer_count_inherited_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   /* If multiview is enabled, then the view mask is included in
    * VkCommandBufferInheritanceRenderingInfo, so the layer count will be
    * known at record-time in the secondary cmdbuf */
   if (cmdbuf->state.gfx.render.view_mask)
      return;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   uint32_t layer_count = cmdbuf->state.gfx.render.layer_count;

#if PAN_ARCH >= 14
   struct cs_index layer_count_reg = cs_scratch_reg32(b, 0);
   cs_move32_to(b, layer_count_reg, layer_count);
   cs_store32(b, layer_count_reg, cs_subqueue_ctx_reg(b),
              offsetof(struct panvk_cs_subqueue_context, render.layer_count));
#else
   uint32_t td_count = DIV_ROUND_UP(layer_count, MAX_LAYERS_PER_TILER_DESC);
   uint32_t last_td_layers =
      layer_count - (td_count - 1) * MAX_LAYERS_PER_TILER_DESC;
   uint32_t last_td_view_mask = BITFIELD_RANGE(0, last_td_layers);

   /* For RUN_FULLSCREEN, HW expects 0 for all flags. Only scissor_array_enable
    * and the layer selection fields can be set to other values. */
   struct mali_primitive_flags_packed last_td_tiler_flags = {0};
   pan_pack(&last_td_tiler_flags, PRIMITIVE_FLAGS, cfg) {
      /* These default to non-zero */
      cfg.low_depth_cull = false;
      cfg.high_depth_cull = false;
      cfg.view_mask = last_td_view_mask;
   }

   /* The two fields are adjacent, so we can issue a single * write */
   STATIC_ASSERT(
      offsetof(struct panvk_cs_subqueue_context, render.last_td_fullscreen_tiler_flags) ==
      offsetof(struct panvk_cs_subqueue_context, render.td_count) + 4);

   struct cs_index values = cs_scratch_reg64(b, 0);
   struct cs_index td_count_reg = cs_extract32(b, values, 0);
   struct cs_index last_td_tiler_flags_reg = cs_extract32(b, values, 1);

   cs_move32_to(b, td_count_reg, td_count);
   cs_move32_to(b, last_td_tiler_flags_reg, last_td_tiler_flags.opaque[0]);

   cs_store64(b, values, cs_subqueue_ctx_reg(b),
              offsetof(struct panvk_cs_subqueue_context, render.td_count));
#endif
}

static VkResult
get_tiler_desc(struct panvk_cmd_buffer *cmdbuf)
{
   assert(cmdbuf->state.gfx.render.invalidate_inherited_ctx ||
          !inherits_render_ctx(cmdbuf));

   if (cmdbuf->state.gfx.render.tiler)
      return VK_SUCCESS;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   const bool tracing_enabled = PANVK_DEBUG(TRACE);
   struct pan_tiler_features tiler_features =
      pan_query_tiler_features(&phys_dev->kmod.dev->props);
   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
   struct pan_ptr tiler_desc = {0};
   struct mali_tiler_context_packed tiler_tmpl;
   uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                    MAX_LAYERS_PER_TILER_DESC);

   if (!simul_use) {
      tiler_desc = panvk_cmd_alloc_desc_array(cmdbuf, td_count, TILER_CONTEXT);
      if (!tiler_desc.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;

   /* At this point, we should know sample count and the tile size should have
    * been calculated */
   assert(fb->sample_count > 0 && fb->tile_size_px > 0);

   pan_pack(&tiler_tmpl, TILER_CONTEXT, cfg) {
      ASSERTED unsigned max_levels = tiler_features.max_levels;
      assert(max_levels >= 2);

      /* The tiler chunk start with a header of 64 bytes */
      cfg.hierarchy_mask = panvk_select_tiler_hierarchy_mask(
         phys_dev, &cmdbuf->state.gfx, phys_dev->csf.tiler.chunk_size - 64);
      cfg.fb_width = fb->width_px;
      cfg.fb_height = fb->height_px;

#if PAN_ARCH >= 12
      cfg.effective_tile_size = fb->tile_size_px;
#endif

      cfg.sample_pattern = pan_sample_pattern(fb->sample_count);

      cfg.first_provoking_vertex = get_first_provoking_vertex(cmdbuf);

      /* This will be overloaded. */
      cfg.layer_count = 1;

#if PAN_ARCH < 14
      cfg.layer_offset = 0;
#endif
   }

   /* When simul_use=true, the tiler descriptors are allocated from the
    * descriptor ringbuf. We set state.gfx.render.tiler to a non-NULL
    * value to satisfy the is_tiler_desc_allocated() tests, but we want
    * it to point to a faulty address so that we can easily detect if it's
    * used in the command stream/framebuffer descriptors. */
   cmdbuf->state.gfx.render.tiler =
      simul_use ? 0xdeadbeefdeadbeefull : tiler_desc.gpu;

   struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

   if (simul_use) {
      uint32_t descs_sz = calc_render_descs_size(cmdbuf);

      cs_render_desc_ringbuf_reserve(b, descs_sz);

      /* Reserve ringbuf mem. */
      cs_update_vt_ctx(b) {
         cs_load64_to(b, tiler_ctx_addr, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context,
                               render.desc_ringbuf.ptr));
      }

      cs_render_desc_ringbuf_move_ptr(b, descs_sz, !tracing_enabled);
   } else {
      cs_update_vt_ctx(b) {
         cs_move64_to(b, tiler_ctx_addr, tiler_desc.gpu);
      }
   }

   /* Reset the polygon list. */
   cs_move64_to(b, cs_scratch_reg64(b, 0), 0);

   /* Lay out words 2, 3 and 5, so they can be stored along the other updates.
    * Word 4 contains layer information and will be updated in the loop. */
   cs_move64_to(b, cs_scratch_reg64(b, 2),
                tiler_tmpl.opaque[2] | (uint64_t)tiler_tmpl.opaque[3] << 32);
   cs_move32_to(b, cs_scratch_reg32(b, 5), tiler_tmpl.opaque[5]);

   /* Load the tiler_heap and geom_buf from the context. */
   cs_load_to(b, cs_scratch_reg_tuple(b, 6, 4), cs_subqueue_ctx_reg(b),
              BITFIELD_MASK(4),
              offsetof(struct panvk_cs_subqueue_context, render.tiler_heap));

   /* If we don't know what provoking vertex mode the application wants yet,
    * leave space to patch it later */
   if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
      cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_tds_provoking_vertex)
         /* provoking_vertex flag is bit 18 of word 2 */
         cs_add_imm32(b, cs_scratch_reg32(b, 2), cs_scratch_reg32(b, 2),
                      -(1 << 18));
   }

   /* Fill extra fields with zeroes so we can reset the completed
    * top/bottom and private states. */
   cs_move64_to(b, cs_scratch_reg64(b, 10), 0);
   cs_move64_to(b, cs_scratch_reg64(b, 12), 0);
   cs_move64_to(b, cs_scratch_reg64(b, 14), 0);

   /* Take care of the tiler desc with layer_offset=0 outside of the loop. */
   cs_move32_to(b, cs_scratch_reg32(b, 4),
                MIN2(cmdbuf->state.gfx.render.layer_count - 1,
                     MAX_LAYERS_PER_TILER_DESC - 1));

   /* Replace words 0:13 and 24:31. */
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_MASK(16), 0);
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

   uint32_t remaining_layers =
      td_count > 1
         ? cmdbuf->state.gfx.render.layer_count % MAX_LAYERS_PER_TILER_DESC
         : 0;
   uint32_t full_td_count =
      cmdbuf->state.gfx.render.layer_count / MAX_LAYERS_PER_TILER_DESC;

   if (remaining_layers) {
      int32_t layer_offset =
         -(cmdbuf->state.gfx.render.layer_count - remaining_layers) &
         BITFIELD_MASK(9);

      /* If the last tiler descriptor is not full, we emit it outside of the
       * loop to pass the right layer count. All this would be a lot simpler
       * if we had OR/AND instructions, but here we are. */
      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      pan_size(TILER_CONTEXT) * full_td_count);
      cs_move32_to(b, cs_scratch_reg32(b, 4),
                   (layer_offset << 8) | (remaining_layers - 1));
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_MASK(16), 0);
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      -pan_size(TILER_CONTEXT));
   } else if (full_td_count > 1) {
      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      pan_size(TILER_CONTEXT) * (full_td_count - 1));
   }

   if (full_td_count > 1) {
      struct cs_index counter_reg = cs_scratch_reg32(b, 17);
      uint32_t layer_offset =
         (-MAX_LAYERS_PER_TILER_DESC * (full_td_count - 1)) & BITFIELD_MASK(9);

      cs_move32_to(b, counter_reg, full_td_count - 1);
      cs_move32_to(b, cs_scratch_reg32(b, 4),
                   (layer_offset << 8) | (MAX_LAYERS_PER_TILER_DESC - 1));

      /* We iterate the remaining full tiler descriptors in reverse order, so we
       * can start from the smallest layer offset, and increment it by
       * MAX_LAYERS_PER_TILER_DESC << 8 at each iteration. Again, the split is
       * mostly due to the lack of AND instructions, and the fact layer_offset
       * is a 9-bit signed integer inside a 32-bit word, which ADD32 can't deal
       * with unless the number we add is positive.
       */
      cs_while(b, MALI_CS_CONDITION_GREATER, counter_reg) {
         /* Replace words 0:13 and 24:31. */
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_MASK(16), 0);
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

         cs_add_imm32(b, cs_scratch_reg32(b, 4), cs_scratch_reg32(b, 4),
                      MAX_LAYERS_PER_TILER_DESC << 8);

         cs_add_imm32(b, counter_reg, counter_reg, -1);
         cs_update_vt_ctx(b)
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                         -pan_size(TILER_CONTEXT));
      }
   }

   prepare_layer_count_inherited_ctx(cmdbuf);

   /* Flush all stores to tiler_ctx_addr. */
   cs_flush_stores(b);

   cs_next_iter_sb(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER,
                   cs_scratch_reg_tuple(b, 0, 2));

   if (!cmdbuf_emits_gpu_vt_start_lead(cmdbuf) ||
       !panvk_device_kbase_heap_vt_start_take(
          to_panvk_device(cmdbuf->vk.base.device)))
      cs_vt_start(b, cs_now());
   return VK_SUCCESS;
}

static struct pan_tiler_context
get_tiler_context(struct panvk_cmd_buffer *cmdbuf, uint32_t layer)
{
   struct pan_tiler_context tiler_ctx = {
      .valhall.layer_offset = layer - (layer % MAX_LAYERS_PER_TILER_DESC),
   };

   if (!(cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
       (cmdbuf->state.gfx.render.tiler != 0)) {
      uint32_t td_idx = layer / MAX_LAYERS_PER_TILER_DESC;

      tiler_ctx.valhall.desc =
         cmdbuf->state.gfx.render.tiler + (td_idx * pan_size(TILER_CONTEXT));
   }

   return tiler_ctx;
}

#if PAN_ARCH >= 14
static void
init_layer_fragment_state(const struct pan_fb_desc_info *info,
                          const struct pan_ptr fbd, const bool has_zs_crc_ext)
{
   const struct pan_fb_layout *fb = info->fb;
   const struct pan_fb_load *load = info->load;
   const struct pan_fb_store *store = info->store;
   const struct pan_fb_clean_tile ct = GENX(pan_fb_get_clean_tile)(info);

   struct panvk_fb_layer_state fbd_data = {0};
   fbd_data.tiler = info->tiler_ctx->valhall.desc;

   /* layer_index in flags0 is used to select the right primitive list in
    * the tiler context, and frame_arg is the value that's passed to the
    * fragment shader through r62-r63, which we use to pass gl_Layer. Since
    * the layer_idx only takes 8-bits, we might use the extra 56-bits we
    * have in frame_argument to pass other information to the fragment
    * shader at some point.
    */
   fbd_data.frame_argument = info->layer;

   /* Layer offset is unused on v14+. */
   assert(info->tiler_ctx->valhall.layer_offset == 0);

   struct pan_fb_crc_rt_info crc_info;
   const bool has_crc = GENX(pan_fb_get_crc_rt_info)(info, &crc_info);
   pan_pack(&fbd_data.flags0, FRAGMENT_FLAGS_0, cfg) {
      const bool force_clean_tile = ct.rts || ct.zs || ct.s || has_crc;
      cfg.pre_frame_0 = pan_fix_frame_shader_mode(info->frame_shaders.modes[0],
                                                  force_clean_tile);
      cfg.pre_frame_1 = pan_fix_frame_shader_mode(info->frame_shaders.modes[1],
                                                  force_clean_tile);
      cfg.post_frame = info->frame_shaders.modes[2];

      /* Enabling prepass without pipelineing is generally not good for
       * performance, so disable HSR in that case.
       */
      cfg.hsr_prepass_enable =
         info->allow_hsr_prepass && pan_fb_can_pipeline_zs(fb);
      cfg.hsr_prepass_interleaving_enable = pan_fb_can_pipeline_zs(fb);
      cfg.hsr_prepass_filter_enable = true;
      cfg.hsr_hierarchical_optimizations_enable = true;

      cfg.internal_layer_index = info->layer;
   }

   pan_pack(&fbd_data.flags2, FRAGMENT_FLAGS_2, cfg) {
      if (fb->s_format != PIPE_FORMAT_NONE) {
         cfg.s_clear =
            load && pan_target_has_clear(&load->s) ? load->s.clear.stencil : 0;
         cfg.s_write_enable = store && store->s.store;
      }

      if (fb->z_format != PIPE_FORMAT_NONE) {
         cfg.z_internal_format = pan_get_z_internal_format(fb->z_format);
         cfg.z_write_enable = store && store->zs.store;
      } else {
         cfg.z_internal_format = MALI_Z_INTERNAL_FORMAT_D24;
         assert(!store || !store->zs.store);
      }

      if (has_crc) {
         cfg.crc_read_enable = true;
         cfg.crc_write_enable = true;
         cfg.empty_tile_write_enable = true;
         cfg.empty_tile_read_enable = fb->rt_count == 1;
      }
   }

   fbd_data.z_clear =
      util_bitpack_float(fb->z_format != PIPE_FORMAT_NONE && load && load &&
                               pan_target_has_clear(&load->z)
                            ? load->z.clear.depth
                            : 0);

   fbd_data.dcd_pointer = info->frame_shaders.dcd_pointer;

   /* Set the DBD and RTD pointers. Both must be 64-bytes aligned. */
   {
      uint64_t out_gpu_addr =
         fbd.gpu + ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64);

      if (has_zs_crc_ext) {
         fbd_data.dbd_pointer = out_gpu_addr;
         assert(fbd_data.dbd_pointer % 64 == 0);
         out_gpu_addr += pan_size(ZS_CRC_EXTENSION);
      }

      fbd_data.rtd_pointer = out_gpu_addr;
      assert(fbd_data.rtd_pointer % 64 == 0);
   }

   memcpy(fbd.cpu, &fbd_data, sizeof(fbd_data));
}
#endif /* PAN_ARCH >= 14 */

#if PAN_ARCH == 10
static void
patch_crc_valid(struct cs_builder *b, const struct pan_fb_crc_rt_info *crc_info,
                uint32_t crc_fbd_flags, uint32_t crc_rtd_flags,
                struct cs_index fbd_ptr_reg, uint64_t fb_size,
                uint32_t fbd_stride, uint32_t enabled_layer_count)
{
   if (crc_info->rt == -1 || !crc_info->header_addr)
      return;

   /* Patch FBD with CRC state immediately before use. Invalid state uses
    * write-only initialization; valid state enables TE. */
   struct cs_index header_addr_reg = cs_scratch_reg64(b, 2);
   struct cs_index fbd_flags = cs_scratch_reg32(b, 4);
   struct cs_index rtd_flags = cs_scratch_reg32(b, 5);
   struct cs_index valid = cs_scratch_reg32(b, 6);

   const int flags_offset = 12 * sizeof(uint32_t);
   const int crc_rt_flags_offset = fb_size + pan_size(ZS_CRC_EXTENSION) +
                                   crc_info->rt * pan_size(RENDER_TARGET) +
                                   sizeof(uint32_t);

   const uint32_t valid_fbd_flags = crc_fbd_flags;
   const uint32_t invalid_fbd_flags = (valid_fbd_flags & BITFIELD_MASK(28)) |
                                      BITFIELD_BIT(29) | /* ETE write */
                                      BITFIELD_BIT(31);  /* CRC write */

   const uint32_t valid_rtd_flags = crc_rtd_flags;
   const uint32_t invalid_rtd_flags =
      valid_rtd_flags | BITFIELD_BIT(31); /* Clean-tile write */

   cs_move64_to(b, header_addr_reg, crc_info->header_addr);
   cs_load32_to(b, valid, header_addr_reg, PAN_CRC_VALID_OFFSET);

   /* Invalid: initialize CRC and ETE by setting write only. */
   cs_move32_to(b, fbd_flags, invalid_fbd_flags);
   cs_move32_to(b, rtd_flags, invalid_rtd_flags);
   /* Valid: enable both read and write. */
   cs_if(b, MALI_CS_CONDITION_NEQUAL, valid) {
      cs_move32_to(b, fbd_flags, valid_fbd_flags);
      cs_move32_to(b, rtd_flags, valid_rtd_flags);
   }

   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      /* Store new CRC/ETE read/write flags to the FBD. */
      cs_store32(b, fbd_flags, fbd_ptr_reg, flags_offset);
      cs_store32(b, rtd_flags, fbd_ptr_reg, crc_rt_flags_offset);

      if (i + 1 < enabled_layer_count)
         cs_add_imm64(b, fbd_ptr_reg, fbd_ptr_reg, fbd_stride);
   }
}

static void
mark_crc_valid_after_fragment(struct cs_builder *b,
                              struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct pan_fb_crc_rt_info crc_info;
   if (!pan_fb_is_fully_covered(&cmdbuf->state.gfx.render.fb.layout) ||
       !render_get_crc_info(cmdbuf, &crc_info))
      return;

   struct cs_index state_addr_reg = cs_scratch_reg64(b, 0);
   struct cs_index valid = cs_scratch_reg32(b, 3);
   cs_move64_to(b, state_addr_reg, crc_info.header_addr);
   cs_load32_to(b, valid, state_addr_reg, PAN_CRC_VALID_OFFSET);

   cs_if(b, MALI_CS_CONDITION_EQUAL, valid) {
      cs_wait_slots(b, dev->csf.sb.all_iters_mask);

      struct cs_index counter_reg = cs_scratch_reg32(b, 4);
      cs_load32_to(b, counter_reg, cs_subqueue_ctx_reg(b),
                   TILER_OOM_CTX_FIELD_OFFSET(counter));

      cs_if(b, MALI_CS_CONDITION_EQUAL, counter_reg) {
         cs_move32_to(b, valid, 1);
         cs_store32(b, valid, state_addr_reg, PAN_CRC_VALID_OFFSET);
      }

      cs_flush_stores(b);
   }
}
#endif /* PAN_ARCH == 10 */

#if PAN_ARCH >= 11
static void
patch_crc_init(struct cs_builder *b, struct pan_fb_desc_info *fbd_info,
               uint32_t crc_clear_color_lo, struct cs_index fbd_ptr_reg,
               uint64_t fb_size, uint32_t fbd_stride,
               uint32_t enabled_layer_count)
{
   struct pan_fb_crc_rt_info crc_info;
   if (!GENX(pan_fb_get_crc_rt_info)(fbd_info, &crc_info))
      return;

   struct cs_index header_addr = cs_scratch_reg64(b, 2);
   struct cs_index crc_init = cs_scratch_reg32(b, 4);
   struct cs_index mask = cs_scratch_reg32(b, 5);
   struct cs_index clear_color_lo = cs_scratch_reg32(b, 6);

   const int crc_clear_color_lo_offset = fb_size + 2 * sizeof(uint32_t);
   const uint32_t clear_color_lo_base = crc_clear_color_lo & ~PAN_CRC_INIT_MASK;

   cs_move64_to(b, header_addr, crc_info.header_addr);
   cs_load32_to(b, crc_init, header_addr, PAN_CRC_INIT_OFFSET);

   cs_move32_to(b, mask, PAN_CRC_INIT_MASK);
   cs_and32(b, crc_init, crc_init, mask);
   cs_move32_to(b, clear_color_lo, clear_color_lo_base);
   cs_or32(b, clear_color_lo, clear_color_lo, crc_init);

   /* CRC reads and writes stay enabled; changing crc_init invalidates
    * previously generated CRC values. Using the CPU-known base avoids a
    * redundant per-layer GPU load + SB_ID(LS) stall on the freshly emitted FBD.
    */
   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      cs_store32(b, clear_color_lo, fbd_ptr_reg, crc_clear_color_lo_offset);

      if (i + 1 < enabled_layer_count)
         cs_add_imm64(b, fbd_ptr_reg, fbd_ptr_reg, fbd_stride);
   }
}
#endif /* PAN_ARCH >= 11 */

static void
invalidate_unselected_crc_rts(struct cs_builder *b,
                              const struct pan_fb_desc_info *info)
{
   struct pan_fb_crc_rt_info crc_info;
   bool has_crc_rt = GENX(pan_fb_get_crc_rt_info)(info, &crc_info);

   for (uint32_t i = 0; i < info->fb->rt_count; i++) {
      const struct pan_fb_store_target *rt = &info->store->rts[i];

      if (!rt->store || !rt->crc_header_addr)
         continue;

      if (has_crc_rt && crc_info.rt == i)
         continue;

      panvk_per_arch(cmd_invalidate_crc)(b, rt->crc_header_addr);
   }
}

#if PAN_ARCH >= 11 && PAN_ARCH <= 13
static enum mali_vrs_image_rate
translate_vrs_image_rate(VkExtent2D texel_size)
{
   switch (texel_size.width) {
   case 8:
      return MALI_VRS_IMAGE_RATE_GRANULE_8X8;
   case 16:
      return MALI_VRS_IMAGE_RATE_GRANULE_16X16;
   case 32:
      return MALI_VRS_IMAGE_RATE_GRANULE_32X32;
   default:
      return MALI_VRS_IMAGE_RATE_GRANULE_16X16;
   }
}
#endif

static VkResult
get_fb_descs(struct panvk_cmd_buffer *cmdbuf)
{
   assert(cmdbuf->state.gfx.render.invalidate_inherited_ctx ||
          !inherits_render_ctx(cmdbuf));

   if (cmdbuf->state.gfx.render.fbds.gpu ||
       !cmdbuf->state.gfx.render.layer_count)
      return VK_SUCCESS;

   uint32_t view_mask_temp = cmdbuf->state.gfx.render.view_mask;
   uint32_t enabled_layer_count = calc_enabled_layer_count(cmdbuf);
   uint32_t fbd_sz = calc_fbd_size(cmdbuf);
   uint32_t fbds_sz = enabled_layer_count * fbd_sz;

#if PAN_ARCH >= 14
   const unsigned fbds_alignment = alignof(struct panvk_fb_layer_state);
#else
   const unsigned fbds_alignment = pan_alignment(FRAMEBUFFER);
#endif
   cmdbuf->state.gfx.render.fbds =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, fbds_sz, fbds_alignment);
   if (!cmdbuf->state.gfx.render.fbds.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   /* At this point, we should know sample count and the tile size should have
    * been calculated */
   assert(render->fb.layout.sample_count > 0);
   assert(render->fb.layout.tile_size_px > 0);
   const uint8_t sample_count = render->fb.layout.sample_count;

   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;

   /* The only bit we patch in FBDs is the tiler pointer and CRC. If tiler
    * is not involved (clear job) with no CRC, or if the update can happen in
    * place (not simultaneous use of the command buffer), we can avoid the copy.
    *
    * According to VUID-VkSubmitInfo2KHR-commandBuffer-06192 and
    * VUID-VkSubmitInfo2KHR-commandBuffer-06010, suspend/resume operations
    * can't cross the vkQueueSubmit2() boundary, so no need to dynamically
    * allocate descriptors in that case:
    * "
    *   If any commandBuffer member of an element of pCommandBufferInfos
    *   contains any suspended render pass instances, they must be resumed by a
    *   render pass instance later in submission order within
    *   pCommandBufferInfos.
    *
    *   If any commandBuffer member of an element of pCommandBufferInfos
    *   contains any resumed render pass instances, they must be suspended by a
    *   render pass instance earlier in submission order within
    *   pCommandBufferInfos.
    * "
    */
#if PAN_ARCH == 10
   struct pan_fb_crc_rt_info crc_info;
   const bool has_crc_patch = render_get_crc_info(cmdbuf, &crc_info);
   uint32_t crc_fbd_flags = 0;
   uint32_t crc_rtd_flags = 0;
#elif PAN_ARCH >= 11
   const bool has_crc_patch = render_needs_crc_patch(cmdbuf);
   uint32_t crc_clear_color_lo = 0;
#endif
   const bool copy_fbds =
      simul_use && (cmdbuf->state.gfx.render.tiler || has_crc_patch);
   const bool has_zs_crc_ext = render_needs_zs_crc_ext(cmdbuf);
   struct pan_ptr fbds = cmdbuf->state.gfx.render.fbds;
   uint32_t fbd_flags = 0;

   /* We prepare all FB descriptors upfront. For multiview, only create FBDs
    * for enabled views. */
   bool multiview = cmdbuf->state.gfx.render.view_mask;

   struct pan_tiler_context tiler_ctx;
   struct pan_fb_desc_info fbd_info = {
      .fb = &render->fb.layout,
      .load = &render->fb.load,
      .store = &render->fb.store,
      .force_zs_crc_ext = has_zs_crc_ext,
      .sample_pos_array_pointer = dev->sample_positions->addr.dev +
         pan_sample_positions_offset(pan_sample_pattern(sample_count)),
      .provoking_vertex_first = get_first_provoking_vertex(cmdbuf),
      .allow_hsr_prepass = PAN_ARCH >= 13 && !PANVK_DEBUG(NO_HSR_PREPASS),
      .tiler_ctx = &tiler_ctx,
   };

   VkResult result = panvk_per_arch(cmd_get_frame_shaders)(
      cmdbuf, fbd_info.fb, fbd_info.load, &render->fb.resolve,
      &fbd_info.frame_shaders);
   if (result != VK_SUCCESS)
      return result;

#if PAN_ARCH >= 14
   const unsigned fb_sz = ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64);
#else
   const unsigned fb_sz = pan_size(FRAMEBUFFER);
#endif
#if PAN_ARCH >= 11 && PAN_ARCH <= 13
   struct pan_ptr vrs_planes = {0};
   bool vrs_layered = false;
   if (render->vrs_attachment.iview) {
      const struct panvk_image_view *vrs_iview = render->vrs_attachment.iview;
      vrs_layered = vrs_iview->vk.layer_count > 1;
      uint32_t vrs_plane_count = vrs_layered ? enabled_layer_count : 1;
      vrs_planes = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, vrs_plane_count * pan_size(GENERIC_PLANE),
         pan_alignment(GENERIC_PLANE));
      if (!vrs_planes.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      const struct pan_image_plane_ref pref =
         pan_image_view_get_first_plane(&vrs_iview->pview);
      uint32_t vrs_vm = cmdbuf->state.gfx.render.view_mask;
      for (uint32_t i = 0; i < vrs_plane_count; i++) {
         uint32_t layer_idx = multiview ? u_bit_scan(&vrs_vm) : i;
         uint32_t vrs_layer = vrs_iview->pview.first_layer_or_z_slice +
                              (vrs_layered ? layer_idx : 0);
         void *plane_cpu = (uint8_t *)vrs_planes.cpu + i * pan_size(GENERIC_PLANE);
         pref.image->mod_handler->emit_tex_payload_entry(
            &vrs_iview->pview, vrs_iview->pview.first_level, vrs_layer, 0,
            &plane_cpu);
      }
      fbd_info.vrs_image_rate =
         translate_vrs_image_rate(render->vrs_attachment.texel_size);
   }
#endif
   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      uint32_t layer_idx = multiview ? u_bit_scan(&view_mask_temp) : i;

      fbd_info.layer = layer_idx;
#if PAN_ARCH >= 11 && PAN_ARCH <= 13
      if (vrs_planes.gpu) {
         fbd_info.vrs_image_plane =
            vrs_planes.gpu + (vrs_layered ? i * pan_size(GENERIC_PLANE) : 0);
      }
#endif
      tiler_ctx = get_tiler_context(cmdbuf, layer_idx);

      const struct pan_ptr fbd = pan_ptr_offset(fbds, fbd_sz * i);
      const struct pan_fb_descs fb_descs = {
#if PAN_ARCH <= 13
         .fbd = fbd.cpu,
#endif
         .zs_crc = has_zs_crc_ext ? fbd.cpu + fb_sz : NULL,
         .rts = has_zs_crc_ext ? fbd.cpu + fb_sz + pan_size(ZS_CRC_EXTENSION)
                               : fbd.cpu + fb_sz,
      };
      uint32_t new_fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
#if PAN_ARCH >= 14
      init_layer_fragment_state(&fbd_info, fbd, has_zs_crc_ext);
#endif

      /* Make sure all FBDs have the same flags. */
      assert(i == 0 || new_fbd_flags == fbd_flags);
      fbd_flags = new_fbd_flags;
#if PAN_ARCH == 10
      if (has_crc_patch) {
         uint32_t fbd_word = fb_descs.fbd->opaque[12];
         uint32_t rtd_word = fb_descs.rts[crc_info.rt].opaque[1];

         assert(i == 0 || fbd_word == crc_fbd_flags);
         assert(i == 0 || rtd_word == crc_rtd_flags);

         crc_fbd_flags = fbd_word;
         crc_rtd_flags = rtd_word;
      }
#elif PAN_ARCH >= 11
      if (has_crc_patch) {
         assert(has_zs_crc_ext);
         uint32_t word = fb_descs.zs_crc->opaque[2];

         assert(i == 0 || word == crc_clear_color_lo);
         crc_clear_color_lo = word;
      }
#endif
   }

#if PAN_ARCH >= 14
   /* fbd_flags is unused on v14+. */
   assert(!fbd_flags);
#endif

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   invalidate_unselected_crc_rts(b, &fbd_info);

   static_assert(ARRAY_SIZE(cmdbuf->state.gfx.render.ir.fbds) == PANVK_IR_PASS_COUNT,
                 "ir.fbds array size must match PANVK_IR_PASS_COUNT");
   if (cmdbuf_skips_gpu_heap_ops(cmdbuf)) {
      /* Tiler OOM incremental rendering is inactive on kbase; skip allocating
       * 3x dead FBD arrays and compiling unused spill preload frame shaders. */
      memset(cmdbuf->state.gfx.render.ir.fbds, 0,
             sizeof(cmdbuf->state.gfx.render.ir.fbds));
   } else {
      for (uint32_t ir_pass = 0; ir_pass < PANVK_IR_PASS_COUNT; ir_pass++) {
         struct pan_ptr ir_fbds =
            panvk_cmd_alloc_dev_mem(cmdbuf, desc, fbds_sz, fbds_alignment);

         if (!ir_fbds.gpu)
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;

         uint32_t ir_view_mask_temp = cmdbuf->state.gfx.render.view_mask;
         const struct pan_fb_store *ir_store = ir_pass == PANVK_IR_LAST_PASS
                                                  ? &render->fb.store
                                                  : &render->fb.spill.store;
#if PAN_ARCH == 10
         /* IR processes only part of the original render and cannot maintain
          * the full-frame CRC table, so disable CRC and ETE in copied FBDs.
          */
         struct pan_fb_store ir_store_without_crc = *ir_store;

         for (uint32_t rt = 0; rt < fbd_info.fb->rt_count; rt++)
            ir_store_without_crc.rts[rt].crc_header_addr = 0;

         ir_store = &ir_store_without_crc;
#endif
         for (uint32_t i = 0; i < enabled_layer_count; i++) {
            uint32_t layer_idx = multiview ? u_bit_scan(&ir_view_mask_temp) : i;

            fbd_info.layer = layer_idx;
#if PAN_ARCH >= 11 && PAN_ARCH <= 13
            if (vrs_planes.gpu) {
               fbd_info.vrs_image_plane =
                  vrs_planes.gpu + (vrs_layered ? i * pan_size(GENERIC_PLANE) : 0);
            }
#endif
            tiler_ctx = get_tiler_context(cmdbuf, layer_idx);
            fbd_info.load = ir_pass == PANVK_IR_FIRST_PASS
                               ? &render->fb.load
                               : &render->fb.spill.load;
            fbd_info.store = ir_store;

            VkResult result = panvk_per_arch(cmd_get_frame_shaders)(
               cmdbuf, fbd_info.fb, fbd_info.load,
               ir_pass == PANVK_IR_LAST_PASS ? &render->fb.resolve : NULL,
               &fbd_info.frame_shaders);
            if (result != VK_SUCCESS)
               return result;

            const struct pan_ptr fbd = pan_ptr_offset(ir_fbds, fbd_sz * i);
            const struct pan_fb_descs fb_descs = {
#if PAN_ARCH <= 13
               .fbd = fbd.cpu,
#endif
               .zs_crc = has_zs_crc_ext ? fbd.cpu + fb_sz : NULL,
               .rts = has_zs_crc_ext ? fbd.cpu + fb_sz + pan_size(ZS_CRC_EXTENSION)
                                     : fbd.cpu + fb_sz,
            };
            ASSERTED uint32_t new_fbd_flags =
               GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
#if PAN_ARCH >= 14
            init_layer_fragment_state(&fbd_info, fbd, has_zs_crc_ext);
#endif

            /* Make sure all FBDs have the same flags. */
            assert(new_fbd_flags == fbd_flags);
         }

         cmdbuf->state.gfx.render.ir.fbds[ir_pass] = ir_fbds.gpu;
      }

      /* Incremental-rendering loop might set fbd_info.load/store to spill nodes.
       * Set it back to the regular nodes here for CRC patching later. */
      fbd_info.load = &render->fb.load;
      fbd_info.store = &render->fb.store;
   }

   /* Wait for IR info push to complete */
   if (!cmdbuf_skips_gpu_heap_ops(cmdbuf))
      cs_wait_slot(b, SB_ID(LS));

   if (copy_fbds) {
      struct cs_index cur_tiler = cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR);
      struct cs_index dst_fbd_ptr = cs_sr_reg64(b, FRAGMENT, FBD_POINTER);
      struct cs_index fbd_idx = cs_reg32(b, 60);
      struct cs_index src_fbd_ptr = cs_reg64(b, 64);
      struct cs_index remaining_layers_in_td = cs_reg32(b, 61);
      uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                       MAX_LAYERS_PER_TILER_DESC);

      cs_update_frag_ctx(b) {
         cs_load64_to(b, cur_tiler, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context,
                               render.desc_ringbuf.ptr));
         cs_add_imm64(b, dst_fbd_ptr, cur_tiler,
                      pan_size(TILER_CONTEXT) * td_count);
      }

      cs_move64_to(b, src_fbd_ptr, fbds.gpu);

      /* Copy FBDs for layer regular pass */
      cs_move32_to(b, remaining_layers_in_td, MAX_LAYERS_PER_TILER_DESC);
      cs_move32_to(b, fbd_idx, enabled_layer_count);
      cs_while(b, MALI_CS_CONDITION_GREATER, fbd_idx) {
         cs_add_imm32(b, fbd_idx, fbd_idx, -1);

         /* Our loop is copying 64-bytes at a time, so make sure the
          * framebuffer size is aligned on 64-bytes. */
         assert(fbd_sz == ALIGN_POT(fbd_sz, 64));

#if PAN_ARCH >= 14
         for (uint32_t fbd_off = 0; fbd_off < fbd_sz; fbd_off += 64) {
            cs_load_to(b, cs_scratch_reg_tuple(b, 0, 16), src_fbd_ptr,
                       BITFIELD_MASK(16), fbd_off);

            /* Point the copied layer state at its copied tiler, DBD, and RTDs. */
            if (fbd_off == 0) {
               const unsigned dbd_reg =
                  offsetof(struct panvk_fb_layer_state, dbd_pointer) /
                  sizeof(uint32_t);
               const unsigned rtd_reg =
                  offsetof(struct panvk_fb_layer_state, rtd_pointer) /
                  sizeof(uint32_t);

               cs_add_imm64(b, cs_scratch_reg64(b, 0), cur_tiler, 0);

               if (has_zs_crc_ext) {
                  cs_add_imm64(b, cs_scratch_reg64(b, dbd_reg), dst_fbd_ptr,
                               fb_sz);
               } else {
                  cs_move64_to(b, cs_scratch_reg64(b, dbd_reg), 0);
               }

               cs_add_imm64(
                  b, cs_scratch_reg64(b, rtd_reg), dst_fbd_ptr,
                  fb_sz + (has_zs_crc_ext ? pan_size(ZS_CRC_EXTENSION) : 0));
            }

            cs_store(b, cs_scratch_reg_tuple(b, 0, 16), dst_fbd_ptr,
                     BITFIELD_MASK(16), fbd_off);
         }
#else
         bool unset_provoking_vertex =
            cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET;
         for (uint32_t fbd_off = 0; fbd_off < fbd_sz; fbd_off += 64) {
            if (fbd_off == 0) {
               cs_load_to(b, cs_scratch_reg_tuple(b, 0, 14), src_fbd_ptr,
                          BITFIELD_MASK(14), fbd_off);

               /* Patch the Tiler pointer. */
               cs_add_imm64(b, cs_scratch_reg64(b, 14), cur_tiler, 0);

               /* If we don't know what provoking vertex mode the
                * application wants yet, leave space to patch it later. */
               if (unset_provoking_vertex) {
                  /* Provoking_vertex flag is bit 14 of word 11 */
                  struct cs_index word = cs_scratch_reg32(b, 11);
                  cs_maybe(
                     b,
                     &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
                     cs_add_imm32(b, word, word, -(1 << 14));
               }
            } else {
               cs_load_to(b, cs_scratch_reg_tuple(b, 0, 16), src_fbd_ptr,
                          BITFIELD_MASK(16), fbd_off);
            }
            cs_store(b, cs_scratch_reg_tuple(b, 0, 16), dst_fbd_ptr,
                     BITFIELD_MASK(16), fbd_off);
         }
#endif

         /* Finish stores to pass_dst_fbd_ptr. */
         cs_flush_stores(b);

         if (has_crc_patch) {
            struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 0);
            cs_move_reg64(b, fbd_ptr_reg, dst_fbd_ptr);
#if PAN_ARCH == 10
            /* Patch CRC read/write flags based on valid state. */
            patch_crc_valid(b, &crc_info, crc_fbd_flags, crc_rtd_flags,
                            fbd_ptr_reg, fb_sz, fbd_sz, 1);
#elif PAN_ARCH >= 11
            /* Patch CRC init for the copied descriptor. */
            patch_crc_init(b, &fbd_info, crc_clear_color_lo, fbd_ptr_reg,
                           fb_sz, fbd_sz, 1);
#endif
            cs_flush_stores(b);
         }

         cs_add_imm64(b, src_fbd_ptr, src_fbd_ptr, fbd_sz);
         cs_update_frag_ctx(b)
            cs_add_imm64(b, dst_fbd_ptr, dst_fbd_ptr, fbd_sz);

         cs_add_imm32(b, remaining_layers_in_td, remaining_layers_in_td, -1);
         cs_if(b, MALI_CS_CONDITION_LEQUAL, remaining_layers_in_td) {
            cs_update_frag_ctx(b)
               cs_add_imm64(b, cur_tiler, cur_tiler, pan_size(TILER_CONTEXT));
            cs_move32_to(b, remaining_layers_in_td,
                         MAX_LAYERS_PER_TILER_DESC);
         }
      }

      cs_update_frag_ctx(b) {
         uint32_t full_td_count =
            cmdbuf->state.gfx.render.layer_count / MAX_LAYERS_PER_TILER_DESC;

         /* If the last tiler descriptor is not full, cur_tiler points to the
          * last tiler descriptor, not the FBD that follows. */
         if (full_td_count < td_count)
            cs_add_imm64(b, dst_fbd_ptr, cur_tiler,
                         fbd_flags + pan_size(TILER_CONTEXT));
         else
            cs_add_imm64(b, dst_fbd_ptr, cur_tiler, fbd_flags);

         cs_add_imm64(b, cur_tiler, cur_tiler,
                      -(full_td_count * pan_size(TILER_CONTEXT)));
      }
   } else {
      if (has_crc_patch) {
         struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 0);
         cs_move64_to(b, fbd_ptr_reg, fbds.gpu);
#if PAN_ARCH == 10
         patch_crc_valid(b, &crc_info, crc_fbd_flags, crc_rtd_flags,
                         fbd_ptr_reg, fb_sz, fbd_sz, enabled_layer_count);
#elif PAN_ARCH >= 11
         patch_crc_init(b, &fbd_info, crc_clear_color_lo, fbd_ptr_reg, fb_sz,
                        fbd_sz, enabled_layer_count);
#endif
         cs_flush_stores(b);
      }

      cs_update_frag_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER),
                      fbds.gpu | fbd_flags);
         cs_move64_to(b, cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR),
                      cmdbuf->state.gfx.render.tiler);
      }

#if PAN_ARCH < 14
      /* If we don't know what provoking vertex mode the application wants yet,
       * leave space to patch it later */
      if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
         uint32_t fbd_count = calc_enabled_layer_count(cmdbuf);
         /* passed to fn_set_fbds_provoking_vertex */
         struct cs_index fbd_count_reg = cs_scratch_reg32(b, 0);
         cs_move32_to(b, fbd_count_reg, fbd_count);

         struct cs_index length_reg = cs_scratch_reg32(b, 1);
         struct cs_index addr_reg = cs_scratch_reg64(b, 2);
         uint32_t fn_idx = calc_fn_set_fbds_provoking_vertex_idx(cmdbuf);
         uint32_t fn_stride =
            dev->draw_ctx->fn_set_fbds_provoking_vertex_stride;
         uint64_t fn_addr =
            dev->draw_ctx->fns_bo->addr.dev + fn_idx * fn_stride;
         cs_move64_to(b, addr_reg, fn_addr);
         cs_move32_to(b, length_reg, fn_stride);

         cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
            cs_call(b, addr_reg, length_reg);
      }
#endif
   }

   return VK_SUCCESS;
}

static bool
get_first_provoking_vertex(struct panvk_cmd_buffer *cmdbuf)
{
   switch (cmdbuf->state.gfx.render.first_provoking_vertex) {
      case U_TRISTATE_NO:
         return false;
      case U_TRISTATE_YES:
         return true;
      /* If we don't know the provoking vertex mode yet, guess that it will
       * be PROVOKING_VERTEX_MODE_FIRST. This is the vulkan default, and so
       * likely to be right more often. */
      case U_TRISTATE_UNSET:
         return true;
      default:
         UNREACHABLE("Invalid u_tristate");
   }
}

static void
set_provoking_vertex_mode(struct panvk_cmd_buffer *cmdbuf,
                          enum u_tristate first_provoking_vertex)
{
   struct panvk_cmd_graphics_state *state = &cmdbuf->state.gfx;

   if (first_provoking_vertex != U_TRISTATE_UNSET) {
      /* If this is not the first draw, first_provoking_vertex should match
       * the one from the previous draws. Unfortunately, we can't check it
       * when the render pass is inherited. */
      assert(state->render.first_provoking_vertex == U_TRISTATE_UNSET ||
             state->render.first_provoking_vertex == first_provoking_vertex);
      state->render.first_provoking_vertex = first_provoking_vertex;
   }

   /* If the application uses PROVOKING_VERTEX_MODE_LAST after we previously
    * emitted FBDs/TDs with the wrong mode set, patch the CS to flip the
    * provoking vertex mode bits. */
   if (state->render.first_provoking_vertex == U_TRISTATE_NO &&
       state->render.maybe_set_tds_provoking_vertex)
   {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
      cs_patch_maybe(b, state->render.maybe_set_tds_provoking_vertex);
      state->render.maybe_set_tds_provoking_vertex = NULL;
   }
   if (state->render.first_provoking_vertex == U_TRISTATE_NO &&
       state->render.maybe_set_fbds_provoking_vertex) {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
      cs_patch_maybe(b, state->render.maybe_set_fbds_provoking_vertex);
      state->render.maybe_set_fbds_provoking_vertex = NULL;
   }
}

static void
panvk_deferred_clear_build_ri_multi(const struct panvk_deferred_clear *dcs,
                                    uint32_t count, VkRenderingInfo *ri)
{
   assert(count > 0 && count <= 2);
   *ri = (VkRenderingInfo){
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = dcs[0].render_area,
      .layerCount = 1,
   };
   for (uint32_t i = 0; i < count; i++) {
      if (!dcs[i].is_depth) {
         ri->colorAttachmentCount = 1;
         ri->pColorAttachments = &dcs[i].att;
      } else {
         ri->pDepthAttachment = &dcs[i].att;
         if (dcs[i].has_stencil)
            ri->pStencilAttachment = &dcs[i].s_att;
      }
   }
}

static void
panvk_deferred_clear_build_ri(const struct panvk_deferred_clear *dc,
                              VkRenderingInfo *ri)
{
   panvk_deferred_clear_build_ri_multi(dc, 1, ri);
}

static inline bool
panvk_defer_clear_enabled(void)
{
   static int cached = -1;
   int v = p_atomic_read_relaxed(&cached);
   if (unlikely(v < 0)) {
      const char *env = getenv("PANVK_DEFER_CLEAR");
      v = (env && *env && strcmp(env, "0") == 0) ? 0 : 1;
      p_atomic_set(&cached, v);
   }
   return v != 0;
}

static VkResult
get_render_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   if (likely(cmdbuf->state.active_clear_candidate_count == 0 &&
              cmdbuf->state.gfx.render.fb.layout.sample_count != 0 &&
              cmdbuf->state.gfx.render.tiler != 0 &&
              (cmdbuf->state.gfx.render.fbds.gpu != 0 ||
               !cmdbuf->state.gfx.render.layer_count))) {
      assert(cmdbuf->state.gfx.render.fb.layout.sample_count ==
             cmdbuf->state.gfx.render.fb.nr_samples);
      return VK_SUCCESS;
   }

   if (unlikely(cmdbuf->state.active_clear_candidate_count > 0)) {
      uint32_t cur_count = cmdbuf->state.active_clear_candidate_count;
      struct panvk_deferred_clear cur[2];
      memcpy(cur, cmdbuf->state.active_clear_candidates,
             cur_count * sizeof(cur[0]));
      cmdbuf->state.active_clear_candidate_count = 0;
      if (cmdbuf->state.deferred_clear_count > 0 &&
          cmdbuf->state.deferred_clear_saw_barrier) {
         cmdbuf->state.in_rendering = false;
         panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf, NULL);
         VkRenderingInfo ri;
         panvk_deferred_clear_build_ri_multi(cur, cur_count, &ri);
         panvk_per_arch(cmd_init_render_state)(cmdbuf, &ri);
         cmdbuf->state.in_rendering = true;
      }
   }

   panvk_per_arch(cmd_select_tile_size)(cmdbuf);

   VkResult result = get_tiler_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   return get_fb_descs(cmdbuf);
}

static void
prepare_vs(struct panvk_cmd_buffer *cmdbuf,
           const struct panvk_shader_variant *vs)
{
   struct panvk_shader_desc_state *vs_desc_state =
      (!cmdbuf->state.gfx.gs.shader && cmdbuf->state.gfx.tes.shader)
         ? &cmdbuf->state.gfx.tes.desc
         : &cmdbuf->state.gfx.vs.desc;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   cs_update_vt_ctx(b) {
      if (vs_desc_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_SRT),
                      vs_desc_state->res_table);

#if PAN_ARCH >= 12
      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, TES) ||
          gfx_state_dirty(cmdbuf, GS) ||
          gfx_state_dirty(cmdbuf, IDVS)) {
         const uint64_t spd_addr =
            cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS
            ? panvk_priv_mem_dev_addr(vs->spds.all_points)
            : panvk_priv_mem_dev_addr(vs->spds.all_triangles);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_SPD), spd_addr);
      }
#else
      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, TES) ||
          gfx_state_dirty(cmdbuf, GS) ||
          gfx_state_dirty(cmdbuf, IDVS)) {
         const uint64_t pos_spd_addr =
            cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS
            ? panvk_priv_mem_dev_addr(vs->spds.pos_points)
            : panvk_priv_mem_dev_addr(vs->spds.pos_triangles);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_POS_SPD), pos_spd_addr);
      }

      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, TES) ||
          gfx_state_dirty(cmdbuf, GS))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_VARY_SPD),
                      panvk_priv_mem_dev_addr(vs->spds.var));
#endif
   }
}

static void
prepare_fs(struct panvk_cmd_buffer *cmdbuf,
           const struct panvk_shader_variant *fs)
{
   if (fs && (fs->info.writes_global || fs->info.tls_size > 0))
      cmdbuf->state.frag_lsc_dirty = true;

   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   cs_update_vt_ctx(b) {
      if (fs_desc_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SRT),
                      fs ? fs_desc_state->res_table : 0);
      if (fs_user_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SPD),
                      fs ? panvk_priv_mem_dev_addr(fs->spd) : 0);
   }
}

#if PAN_ARCH >= 11
static inline const uint32_t *
fau_push_ubo_host_desc(const struct panvk_descriptor_state *desc_state,
                       const struct panvk_fau_push_ubo *pu)
{
   const struct panvk_descriptor_table *tbl =
      &desc_state->user_descriptor_tables[pu->set];
   if (!tbl->dev_addr || pu->desc_idx >= tbl->desc_count)
      return NULL;

   if (desc_state->push_set.mem.gpu &&
       desc_state->push_set.slot == pu->set &&
       desc_state->push_set.mem.gpu == tbl->dev_addr &&
       desc_state->push_set.mem.cpu) {
      return (const uint32_t *)((const uint8_t *)desc_state->push_set.mem.cpu +
                                (size_t)pu->desc_idx * PANVK_DESCRIPTOR_SIZE);
   }

   if (desc_state->active_model == PANVK_DESCRIPTOR_MODEL_SETS) {
      const struct panvk_descriptor_set *set = desc_state->sets[pu->set];
      if (set && set->descs.dev == tbl->dev_addr && set->descs.host &&
          !(set->layout->flags &
            VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT)) {
         return (const uint32_t *)((const uint8_t *)set->descs.host +
                                   (size_t)pu->desc_idx * PANVK_DESCRIPTOR_SIZE);
      }
   }

   return NULL;
}

static void
emit_fau_push_ubo_burst_copy(struct cs_builder *b,
                             struct cs_index ubo_ptr,
                             struct cs_index fau_dst,
                             uint64_t push_uniforms_gpu,
                             uint32_t ubo_offset,
                             uint32_t dst_base,
                             uint32_t copy_bytes,
                             uint32_t repeat_count,
                             uint32_t repeat_stride,
                             bool wide_repeat)
{
   /* On v12+ (50 scratch regs), copy in 64-byte (16-reg) cacheline bursts
    * using scratch regs 16..31 (non-overlapping with 0..13) to halve CSF
    * LOAD_MULTIPLE/STORE_MULTIPLE instructions and LS waits. */
#if PAN_ARCH >= 12
   STATIC_ASSERT(CS_REG_SCRATCH_COUNT >= 48);
   const uint32_t burst_bytes = 64u;
   const uint32_t burst_reg_base = 16u;
#else
   const uint32_t burst_bytes = 32u;
   const uint32_t burst_reg_base = 8u;
#endif

   for (uint32_t off = 0; off < copy_bytes; ) {
#if PAN_ARCH >= 12
      /* On v12+ (50 scratch regs: 0..13 bookkeeping, 16..31 burst0,
       * 32..47 burst1), pipeline two back-to-back 64B cacheline loads
       * behind one cs_flush_loads() to halve LS stall latency on >64B UBOs. */
      if (off + burst_bytes < copy_bytes) {
         const uint32_t c0 = burst_bytes;
         const uint32_t w0 = c0 / 4;
         const uint32_t c1 = MIN2(burst_bytes, copy_bytes - (off + burst_bytes));
         const uint32_t w1 = c1 / 4;
         struct cs_index d0 = cs_scratch_reg_tuple(b, burst_reg_base, w0);
         struct cs_index d1 = cs_scratch_reg_tuple(b, burst_reg_base + 16u, w1);
         cs_load_to(b, d0, ubo_ptr, BITFIELD_MASK(w0), ubo_offset + off);
         cs_load_to(b, d1, ubo_ptr, BITFIELD_MASK(w1),
                    ubo_offset + off + burst_bytes);
         cs_flush_loads(b);
         if (!wide_repeat) {
            for (uint32_t r = 0; r < repeat_count; r++) {
               int32_t roff = (int32_t)(r * repeat_stride + dst_base + off);
               cs_store(b, d0, fau_dst, BITFIELD_MASK(w0), roff);
               cs_store(b, d1, fau_dst, BITFIELD_MASK(w1),
                        roff + (int32_t)burst_bytes);
            }
         } else {
            for (uint32_t r = 0; r < repeat_count; r++) {
               cs_store(b, d0, fau_dst, BITFIELD_MASK(w0),
                        (int32_t)(dst_base + off));
               cs_store(b, d1, fau_dst, BITFIELD_MASK(w1),
                        (int32_t)(dst_base + off + burst_bytes));
               if (r + 1 < repeat_count)
                  cs_add_imm64(b, fau_dst, fau_dst, (int32_t)repeat_stride);
            }
            cs_move64_to(b, fau_dst, push_uniforms_gpu);
         }
         off += c0 + c1;
         continue;
      }
#endif
      uint32_t chunk = MIN2(burst_bytes, copy_bytes - off);
      uint32_t nwords = chunk / 4;
      struct cs_index data =
         cs_scratch_reg_tuple(b, burst_reg_base, nwords);
      cs_load_to(b, data, ubo_ptr, BITFIELD_MASK(nwords), ubo_offset + off);
      cs_flush_loads(b);
      if (!wide_repeat) {
         for (uint32_t r = 0; r < repeat_count; r++)
            cs_store(b, data, fau_dst, BITFIELD_MASK(nwords),
                     (int32_t)(r * repeat_stride + dst_base + off));
      } else {
         for (uint32_t r = 0; r < repeat_count; r++) {
            cs_store(b, data, fau_dst, BITFIELD_MASK(nwords),
                     (int32_t)(dst_base + off));
            if (r + 1 < repeat_count)
               cs_add_imm64(b, fau_dst, fau_dst, (int32_t)repeat_stride);
         }
         cs_move64_to(b, fau_dst, push_uniforms_gpu);
      }
      off += chunk;
   }
}

static bool
cmd_emit_fau_push_ubos_impl(
   struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_variant *shader, uint64_t push_uniforms_gpu,
   uint32_t repeat_count, bool can_inherit_srt, bool is_fs)
{
   if (!shader->fau.push_ubo_count || !push_uniforms_gpu)
      return false;

   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const uint32_t repeat_stride = shader->fau.total_count * sizeof(uint64_t);

   struct cs_index desc_addr = cs_scratch_reg64(b, 0);
   struct cs_index desc_addr_hi = cs_scratch_reg32(b, 1);
   /* Contiguous r2..r5 match the 16-byte buffer descriptor layout:
    * [0..3]=type, [4..7]=size, [8..15]=address, fetched in one 128-bit load. */
   struct cs_index desc_words = cs_scratch_reg_tuple(b, 2, 4);
   struct cs_index desc_type = cs_scratch_reg32(b, 2);
   struct cs_index buf_size = cs_scratch_reg32(b, 3);
   struct cs_index ubo_ptr = cs_scratch_reg64(b, 4);
   struct cs_index fau_dst = cs_scratch_reg64(b, 6);
   struct cs_index tmp_mask = cs_scratch_reg32(b, 12);
   struct cs_index rem_size = cs_scratch_reg32(b, 13);
   bool fau_dst_loaded = false;
   bool ubo_ptr_valid = false;
   uint64_t cached_ubo_addr = 0;
   bool gpu_desc_loaded = false;
   uint8_t cached_gpu_set = 0;
   uint16_t cached_gpu_desc_idx = 0;

   for (uint32_t u = 0; u < shader->fau.push_ubo_count; u++) {
      const struct panvk_fau_push_ubo *pu = &shader->fau.push_ubos[u];
      const uint32_t total_bytes = (uint32_t)pu->qword_count * 8u;
      const uint32_t end_bytes = (uint32_t)pu->ubo_offset + total_bytes;
      const uint32_t dst_base = (uint32_t)pu->fau_offset * 8u;
      const bool wide_repeat =
         repeat_count > 1 &&
         ((uint64_t)(repeat_count - 1) * repeat_stride + dst_base +
          total_bytes) > 32767ull;

      /* Fast path for host-visible, immutable descriptors (PushDescriptor and
       * non-UPDATE_AFTER_BIND VkDescriptorSet): resolve type/size/address on
       * the CPU to eliminate the GPU descriptor load, flush stall, and all
       * CSF bounds-check branches. */
      const uint32_t *host_desc = fau_push_ubo_host_desc(desc_state, pu);
      if (host_desc) {
         if ((host_desc[0] & 0xfu) != MALI_DESCRIPTOR_TYPE_BUFFER)
            continue;

         const uint32_t size = host_desc[1];
         uint32_t copy_bytes = 0;
         if (size >= end_bytes) {
            copy_bytes = total_bytes;
         } else if (dev->vk.enabled_features.robustBufferAccess &&
                    size >= (uint32_t)pu->ubo_offset + 16u) {
            copy_bytes = ((size - (uint32_t)pu->ubo_offset) / 16u) * 16u;
         } else {
            continue;
         }

         const uint64_t addr =
            (uint64_t)host_desc[2] | ((uint64_t)host_desc[3] << 32);
         if (!fau_dst_loaded) {
            cs_move64_to(b, fau_dst, push_uniforms_gpu);
            fau_dst_loaded = true;
         }
         if (!ubo_ptr_valid || cached_ubo_addr != addr) {
            cs_move64_to(b, ubo_ptr, addr);
            cached_ubo_addr = addr;
            ubo_ptr_valid = true;
         }
         gpu_desc_loaded = false;
         emit_fau_push_ubo_burst_copy(b, ubo_ptr, fau_dst, push_uniforms_gpu,
                                      pu->ubo_offset, dst_base, copy_bytes,
                                      repeat_count, repeat_stride, wide_repeat);
         continue;
      }

      ubo_ptr_valid = false;

      const bool reuse_gpu_desc =
         gpu_desc_loaded &&
         cached_gpu_set == pu->set &&
         cached_gpu_desc_idx == pu->desc_idx;

      if (!reuse_gpu_desc) {
         uint64_t desc_gpu = 0;
         uint64_t base = desc_state->user_descriptor_tables[pu->set].dev_addr;
         if (base)
            desc_gpu = base + (uint64_t)pu->desc_idx * PANVK_DESCRIPTOR_SIZE;

         if (desc_gpu) {
            cs_move64_to(b, desc_addr, desc_gpu);
         } else if (can_inherit_srt &&
                    cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
            /* Inherited secondary command buffer: resolve set address from SRT. */
            struct cs_index srt = is_fs ? cs_sr_reg64(b, IDVS, FRAGMENT_SRT)
                                        : cs_sr_reg64(b, IDVS, VERTEX_SRT);
            cs_move_reg64(b, desc_addr, srt);
            cs_move32_to(b, tmp_mask, 0x00ffffffu);
            cs_and32(b, desc_addr_hi, desc_addr_hi, tmp_mask);
            cs_load64_to(b, desc_addr, desc_addr, (pu->set + 1) * 16);
            cs_flush_loads(b);
            cs_and32(b, desc_addr_hi, desc_addr_hi, tmp_mask);
            if (pu->desc_idx)
               cs_add_imm64(b, desc_addr, desc_addr,
                            (int32_t)((uint32_t)pu->desc_idx *
                                      PANVK_DESCRIPTOR_SIZE));
         } else {
            continue;
         }

         if (!fau_dst_loaded) {
            cs_move64_to(b, fau_dst, push_uniforms_gpu);
            fau_dst_loaded = true;
         }

         cs_load_to(b, desc_words, desc_addr, BITFIELD_MASK(4), 0);
         cs_flush_loads(b);

         /* Branchlessly clamp buf_size >= 2 GiB to INT32_MAX so signed 32-bit
          * GEQUAL range checks stay exact without a cs_if block. */
         cs_move32_to(b, tmp_mask, 0x7fffffffu);
         cs_umin32(b, buf_size, buf_size, tmp_mask);

         /* Verify MALI_DESCRIPTOR_TYPE_BUFFER (low 4 bits == 1). */
         cs_move32_to(b, tmp_mask, 0xfu);
         cs_and32(b, desc_type, desc_type, tmp_mask);
         cs_add_imm32(b, desc_type, desc_type,
                      -(int32_t)MALI_DESCRIPTOR_TYPE_BUFFER);
         cached_gpu_set = pu->set;
         cached_gpu_desc_idx = pu->desc_idx;
         gpu_desc_loaded = true;
      }

      const bool emit_oob =
         dev->vk.enabled_features.robustBufferAccess && total_bytes >= 16u;
      const uint32_t burst_instrs =
         DIV_ROUND_UP(total_bytes, 32u) * (5u + 3u * repeat_count) + 6u;
      const uint32_t oob_instrs = emit_oob ? (18u + 2u * repeat_count) : 0u;
      const uint32_t max_flat_instrs = 6u + burst_instrs + oob_instrs;

      cs_flush_pending_if(b);
      if (likely(cs_cur_block(b) == NULL &&
                 cs_is_valid(b) &&
                 b->cur_chunk.buffer.cpu != NULL &&
                 max_flat_instrs + JUMP_SEQ_INSTR_COUNT <=
                    b->cur_chunk.buffer.capacity &&
                 cs_reserve_instrs(b, max_flat_instrs))) {
         uint64_t *chunk_cpu = b->cur_chunk.buffer.cpu;
         const uint32_t br_type_pos = b->cur_chunk.pos;
         cs_branch(b, 0, MALI_CS_CONDITION_NEQUAL, desc_type);

         /* Fast path: entire pushed span fits inside the bound UBO range. */
         cs_add_imm32(b, rem_size, buf_size, -(int32_t)end_bytes);
         const uint32_t br_size_pos = b->cur_chunk.pos;
         cs_branch(b, 0, MALI_CS_CONDITION_LESS, rem_size);

         emit_fau_push_ubo_burst_copy(b, ubo_ptr, fau_dst, push_uniforms_gpu,
                                      pu->ubo_offset, dst_base, total_bytes,
                                      repeat_count, repeat_stride, wide_repeat);

         if (emit_oob) {
            const bool fast_pending_stores = b->cur_ls_tracker->pending_stores;
            const uint32_t br_done_pos = b->cur_chunk.pos;
            cs_emit(b, BRANCH, I) {
               I.offset = 0;
               I.condition = MALI_CS_CONDITION_ALWAYS;
               I.value = 0;
            }

            const uint32_t oob_pos = b->cur_chunk.pos;
            chunk_cpu[br_size_pos] =
               (chunk_cpu[br_size_pos] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(oob_pos - br_size_pos - 1);

            struct cs_index dst_cur = cs_scratch_reg64(b, 0);
            struct cs_index src_cur = cs_scratch_reg64(b, 14);
            if (pu->ubo_offset)
               cs_add_imm64(b, src_cur, ubo_ptr, (int32_t)pu->ubo_offset);
            else
               cs_move_reg64(b, src_cur, ubo_ptr);
            cs_move64_to(b, dst_cur, push_uniforms_gpu + dst_base);
            cs_add_imm32(b, rem_size, buf_size,
                         -(int32_t)((uint32_t)pu->ubo_offset + 16u));

            const uint32_t loop_top = b->cur_chunk.pos;
            const uint32_t br_loop_exit = b->cur_chunk.pos;
            cs_branch(b, 0, MALI_CS_CONDITION_LESS, rem_size);

            struct cs_index data = cs_scratch_reg_tuple(b, 8, 4);
            cs_load_to(b, data, src_cur, BITFIELD_MASK(4), 0);
            cs_flush_loads(b);
            if (repeat_count == 1) {
               cs_store(b, data, dst_cur, BITFIELD_MASK(4), 0);
            } else if (!wide_repeat) {
               for (uint32_t r = 0; r < repeat_count; r++)
                  cs_store(b, data, dst_cur, BITFIELD_MASK(4),
                           (int32_t)(r * repeat_stride));
            } else {
               cs_move_reg64(b, fau_dst, dst_cur);
               for (uint32_t r = 0; r < repeat_count; r++) {
                  cs_store(b, data, fau_dst, BITFIELD_MASK(4), 0);
                  if (r + 1 < repeat_count)
                     cs_add_imm64(b, fau_dst, fau_dst,
                                  (int32_t)repeat_stride);
               }
            }
            cs_flush_stores(b);
            cs_add_imm64(b, src_cur, src_cur, 16);
            cs_add_imm64(b, dst_cur, dst_cur, 16);
            cs_add_imm32(b, rem_size, rem_size, -16);

            const int32_t back_off =
               (int32_t)loop_top - (int32_t)b->cur_chunk.pos - 1;
            cs_emit(b, BRANCH, I) {
               I.offset = back_off;
               I.condition = MALI_CS_CONDITION_ALWAYS;
               I.value = 0;
            }

            const uint32_t loop_end = b->cur_chunk.pos;
            chunk_cpu[br_loop_exit] =
               (chunk_cpu[br_loop_exit] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(loop_end - br_loop_exit - 1);

            if (wide_repeat)
               cs_move64_to(b, fau_dst, push_uniforms_gpu);

            const uint32_t done_pos = b->cur_chunk.pos;
            chunk_cpu[br_done_pos] =
               (chunk_cpu[br_done_pos] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(done_pos - br_done_pos - 1);
            chunk_cpu[br_type_pos] =
               (chunk_cpu[br_type_pos] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(done_pos - br_type_pos - 1);
            b->cur_ls_tracker->pending_stores |= fast_pending_stores;
         } else {
            const uint32_t done_pos = b->cur_chunk.pos;
            chunk_cpu[br_size_pos] =
               (chunk_cpu[br_size_pos] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(done_pos - br_size_pos - 1);
            chunk_cpu[br_type_pos] =
               (chunk_cpu[br_type_pos] & ~BITFIELD64_MASK(16)) |
               (uint16_t)(int16_t)(done_pos - br_type_pos - 1);
         }
         assert(b->cur_chunk.buffer.cpu == chunk_cpu);
         continue;
      }

      cs_if(b, MALI_CS_CONDITION_EQUAL, desc_type) {
         /* Fast path: entire pushed span fits inside the bound UBO range. */
         cs_add_imm32(b, rem_size, buf_size, -(int32_t)end_bytes);
         cs_if(b, MALI_CS_CONDITION_GEQUAL, rem_size) {
            emit_fau_push_ubo_burst_copy(b, ubo_ptr, fau_dst, push_uniforms_gpu,
                                         pu->ubo_offset, dst_base, total_bytes,
                                         repeat_count, repeat_stride, wide_repeat);
         }
         if (emit_oob) {
            cs_else(b) {
               /* Partial-OOB robustness fallback: because buf_size <
                * ubo_offset + total_bytes here, every in-bounds 16B chunk is
                * guaranteed to stay within total_bytes. Preserve ubo_ptr
                * (r4:r5) in src_cur (r14:r15) so subsequent slices from the
                * same UBO can reuse the loaded descriptor. */
               struct cs_index dst_cur = cs_scratch_reg64(b, 0);
               struct cs_index src_cur = cs_scratch_reg64(b, 14);
               if (pu->ubo_offset)
                  cs_add_imm64(b, src_cur, ubo_ptr, (int32_t)pu->ubo_offset);
               else
                  cs_move_reg64(b, src_cur, ubo_ptr);
               cs_move64_to(b, dst_cur, push_uniforms_gpu + dst_base);
               cs_add_imm32(b, rem_size, buf_size,
                            -(int32_t)((uint32_t)pu->ubo_offset + 16u));
               cs_while(b, MALI_CS_CONDITION_GEQUAL, rem_size) {
                  struct cs_index data = cs_scratch_reg_tuple(b, 8, 4);
                  cs_load_to(b, data, src_cur, BITFIELD_MASK(4), 0);
                  cs_flush_loads(b);
                  if (repeat_count == 1) {
                     cs_store(b, data, dst_cur, BITFIELD_MASK(4), 0);
                  } else if (!wide_repeat) {
                     for (uint32_t r = 0; r < repeat_count; r++)
                        cs_store(b, data, dst_cur, BITFIELD_MASK(4),
                                 (int32_t)(r * repeat_stride));
                  } else {
                     cs_move_reg64(b, fau_dst, dst_cur);
                     for (uint32_t r = 0; r < repeat_count; r++) {
                        cs_store(b, data, fau_dst, BITFIELD_MASK(4), 0);
                        if (r + 1 < repeat_count)
                           cs_add_imm64(b, fau_dst, fau_dst,
                                        (int32_t)repeat_stride);
                     }
                  }
                  cs_flush_stores(b);
                  cs_add_imm64(b, src_cur, src_cur, 16);
                  cs_add_imm64(b, dst_cur, dst_cur, 16);
                  cs_add_imm32(b, rem_size, rem_size, -16);
               }
               if (wide_repeat)
                  cs_move64_to(b, fau_dst, push_uniforms_gpu);
            }
         } else {
            /* Nested cs_if ends right at the outer cs_if boundary; flush the
             * pending_if label/block before the enclosing cs_if_end() runs. */
            cs_flush_pending_if(b);
         }
      }
   }

   return fau_dst_loaded;
}
#endif

void
panvk_per_arch(cmd_emit_fau_push_ubos)(
   struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
   const struct panvk_descriptor_state *desc_state,
   const struct panvk_shader_variant *shader, uint64_t push_uniforms_gpu,
   uint32_t repeat_count, bool can_inherit_srt, bool is_fs)
{
#if PAN_ARCH >= 11
   if (cmd_emit_fau_push_ubos_impl(cmdbuf, b, desc_state, shader,
                                   push_uniforms_gpu, repeat_count,
                                   can_inherit_srt, is_fs))
      cs_flush_stores(b);
#endif
}

static bool
gfx_push_ubos_sets_dirty(const struct panvk_cmd_buffer *cmdbuf,
                         const struct panvk_shader_variant *shader)
{
   if (!gfx_sets_dirty(cmdbuf, shader->fau.push_ubo_set_mask))
      return false;

   if (!PANVK_PERF(CSF_DESC_DIRTY) ||
       !cmdbuf->state.gfx.csf_dirty_sets_valid ||
       !cmdbuf->state.gfx.csf_push_set_dirty_valid)
      return true;

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   const uint32_t push_slot = desc_state->push_set.slot;
   if (!desc_state->push_set.mem.gpu ||
       desc_state->push_set.mem.gpu !=
          desc_state->user_descriptor_tables[push_slot].dev_addr)
      return true;

   const uint32_t dirty_non_push =
      cmdbuf->state.gfx.csf_dirty_sets & ~BITFIELD_BIT(push_slot);
   if (dirty_non_push & shader->fau.push_ubo_set_mask)
      return true;

   const uint64_t dirty_descs = cmdbuf->state.gfx.csf_push_set_dirty_descs;
   for (uint32_t u = 0; u < shader->fau.push_ubo_count; u++) {
      const struct panvk_fau_push_ubo *pu = &shader->fau.push_ubos[u];
      if (pu->set == push_slot &&
          (pu->desc_idx >= 64 || (dirty_descs & BITFIELD64_BIT(pu->desc_idx))))
         return true;
   }

   return false;
}

static bool
vs_push_ubos_dirty(const struct panvk_cmd_buffer *cmdbuf,
                   const struct panvk_shader_variant *vs)
{
   if (!vs->fau.push_ubo_count)
      return false;

   return gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, TES) ||
          gfx_state_dirty(cmdbuf, GS) ||
          gfx_push_ubos_sets_dirty(cmdbuf, vs);
}

static bool
fs_push_ubos_dirty(const struct panvk_cmd_buffer *cmdbuf,
                   const struct panvk_shader_variant *fs)
{
   if (!fs || !fs->fau.push_ubo_count)
      return false;

   return fs_user_dirty(cmdbuf) ||
          gfx_push_ubos_sets_dirty(cmdbuf, fs);
}

static VkResult
prepare_push_uniforms(struct panvk_cmd_buffer *cmdbuf,
                      const struct panvk_draw_info *draw,
                      const struct panvk_shader_variant *vs,
                      const struct panvk_shader_variant *fs)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   VkResult result;
   bool need_flush_stores = false;

   if (vs_push_ubos_dirty(cmdbuf, vs))
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   if (fs_push_ubos_dirty(cmdbuf, fs))
      gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);

   uint32_t vs_repeat_count = 1;
   if (draw->indirect.buffer_dev_addr) {
      /* For indirect draws, VS_PUSH_UNIFORMS are always dirty so it's safe to
       * look at the draw info here.
       */
      assert(gfx_state_dirty(cmdbuf, VS_PUSH_UNIFORMS));
      if (shader_uses_sysval(vs, graphics, vs.first_vertex) ||
          shader_uses_sysval(vs, graphics, vs.base_instance))
         vs_repeat_count = draw->indirect.draw_count;
   }

   if (gfx_state_dirty(cmdbuf, VS_PUSH_UNIFORMS)) {
      struct pan_ptr push_uniforms;
      result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
         cmdbuf, vs, &push_uniforms, vs_repeat_count);
      if (result != VK_SUCCESS)
         return result;
      cmdbuf->state.gfx.vs.push_uniforms = push_uniforms.gpu;

#if PAN_ARCH >= 11
      if (vs->fau.push_ubo_count)
         need_flush_stores |= cmd_emit_fau_push_ubos_impl(
            cmdbuf, b, &cmdbuf->state.gfx.desc_state, vs, push_uniforms.gpu,
            vs_repeat_count, true, false);
#endif

      cs_update_vt_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_FAU),
                      cmdbuf->state.gfx.vs.push_uniforms |
                         ((uint64_t)vs->fau.total_count << 56));
      }
   }

   if (fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, FS_PUSH_UNIFORMS)) {
      uint64_t fau_ptr = 0;

      if (fs) {
         struct pan_ptr push_uniforms;
         result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
            cmdbuf, fs, &push_uniforms, 1);
         if (result != VK_SUCCESS)
            return result;
         cmdbuf->state.gfx.fs.push_uniforms = push_uniforms.gpu;

#if PAN_ARCH >= 11
         if (fs->fau.push_ubo_count)
            need_flush_stores |= cmd_emit_fau_push_ubos_impl(
               cmdbuf, b, &cmdbuf->state.gfx.desc_state, fs, push_uniforms.gpu,
               1, true, true);
#endif

         if (cmdbuf->state.gfx.fs.stats_active &&
             cmdbuf->state.pipeline_stats.inherited &&
             shader_uses_sysval(fs, graphics, fs.stat_invocations_ptr)) {
            struct cs_index stat_addr = cs_scratch_reg64(b, 0);
            struct cs_index dst = cs_scratch_reg64(b, 2);
            cs_load64_to(
               b, stat_addr, cs_subqueue_ctx_reg(b),
               offsetof(struct panvk_cs_subqueue_context,
                        pipeline_stat_addrs[PANVK_PIPELINE_STAT_FS_INVOCATIONS]));
            cs_move64_to(b, dst, push_uniforms.gpu);
            cs_store64(b, stat_addr, dst,
                       shader_remapped_sysval_offset(
                          fs, sysval_offset(graphics, fs.stat_invocations_ptr)));
            need_flush_stores = true;
         }

         fau_ptr = cmdbuf->state.gfx.fs.push_uniforms |
                   ((uint64_t)fs->fau.total_count << 56);
      }

      cs_update_vt_ctx(b)
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_FAU), fau_ptr);
   }

   if (need_flush_stores)
      cs_flush_stores(b);

   return VK_SUCCESS;
}

static VkResult
build_zsd(struct panvk_cmd_buffer *cmdbuf, struct pan_earlyzs_state earlyzs,
          const struct vk_rasterization_state *rs, uint64_t *zsd_gpu,
          bool *unchanged)
{
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_depth_stencil_state *ds = &dyns->ds;
   const bool rast_discard =
      panvk_rasterizer_discard(&cmdbuf->state.gfx, dyns);
   bool test_s = !rast_discard && has_stencil_att(cmdbuf) && ds->stencil.test_enable;
   bool test_z = !rast_discard && has_depth_att(cmdbuf) && ds->depth.test_enable;
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);

   struct mali_depth_stencil_packed packed;
   pan_pack(&packed, DEPTH_STENCIL, cfg) {
      cfg.stencil_test_enable = test_s;
      if (test_s) {
         cfg.front_compare_function =
            translate_compare_func(ds->stencil.front.op.compare);
         cfg.front_stencil_fail =
            translate_stencil_op(ds->stencil.front.op.fail);
         cfg.front_depth_fail =
            translate_stencil_op(ds->stencil.front.op.depth_fail);
         cfg.front_depth_pass = translate_stencil_op(ds->stencil.front.op.pass);
         cfg.back_compare_function =
            translate_compare_func(ds->stencil.back.op.compare);
         cfg.back_stencil_fail = translate_stencil_op(ds->stencil.back.op.fail);
         cfg.back_depth_fail =
            translate_stencil_op(ds->stencil.back.op.depth_fail);
         cfg.back_depth_pass = translate_stencil_op(ds->stencil.back.op.pass);
      }

      cfg.stencil_from_shader = fs ? fs->info.fs.writes_stencil : 0;
      cfg.front_write_mask = ds->stencil.front.write_mask;
      cfg.back_write_mask = ds->stencil.back.write_mask;
      cfg.front_value_mask = ds->stencil.front.compare_mask;
      cfg.back_value_mask = ds->stencil.back.compare_mask;
      cfg.front_reference_value = ds->stencil.front.reference;
      cfg.back_reference_value = ds->stencil.back.reference;

      cfg.depth_cull_enable = vk_rasterization_state_depth_clip_enable(rs);
      if (rs->depth_clamp_enable)
         cfg.depth_clamp_mode = MALI_DEPTH_CLAMP_MODE_BOUNDS;

      if (fs) {
#if PAN_ARCH == 10
         cfg.shader_read_only_z_s = earlyzs.shader_readonly_zs;
#elif PAN_ARCH == 11
         cfg.separated_dependency_tracking = true;
#endif
         cfg.depth_source = pan_depth_source(&fs->info);
      }

      cfg.depth_write_enable = test_z && ds->depth.write_enable;
      cfg.depth_bias_enable = rs->depth_bias.enable;
      cfg.depth_function = test_z ? translate_compare_func(ds->depth.compare_op)
                                  : MALI_FUNC_ALWAYS;
      cfg.depth_units = rs->depth_bias.constant_factor;
      cfg.depth_factor = rs->depth_bias.slope_factor;
      cfg.depth_bias_clamp = rs->depth_bias.clamp;
   }

   if (unchanged && cmdbuf->state.gfx.zsd_cache.valid &&
       memcmp(&cmdbuf->state.gfx.zsd_cache.packed, &packed, sizeof(packed)) == 0) {
      *zsd_gpu = cmdbuf->state.gfx.zsd_cache.gpu;
      *unchanged = true;
      return VK_SUCCESS;
   }

   struct pan_ptr zsd = panvk_cmd_alloc_desc(cmdbuf, DEPTH_STENCIL);
   if (!zsd.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   memcpy(zsd.cpu, &packed, sizeof(packed));
   if (unchanged) {
      cmdbuf->state.gfx.zsd_cache.packed = packed;
      cmdbuf->state.gfx.zsd_cache.gpu = zsd.gpu;
      cmdbuf->state.gfx.zsd_cache.valid = true;
      *unchanged = false;
   }
   *zsd_gpu = zsd.gpu;

   return VK_SUCCESS;
}

static VkResult
prepare_ds(struct panvk_cmd_buffer *cmdbuf, struct pan_earlyzs_state earlyzs)
{
   bool dirty = dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_COMPARE_MASK) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_REFERENCE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_BIAS_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_BIAS_FACTORS) ||
                dyn_gfx_state_dirty(cmdbuf, RS_RASTERIZER_DISCARD_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_RASTERIZATION_STREAM) ||
#if PAN_ARCH == 10
                dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
                gfx_state_dirty(cmdbuf, OQ) ||
#endif
                fs_user_dirty(cmdbuf);

   if (!dirty)
      return VK_SUCCESS;

   uint64_t zsd_gpu;
   bool unchanged = false;
   const struct vk_rasterization_state *rs =
      &cmdbuf->vk.dynamic_graphics_state.rs;
   VkResult result = build_zsd(cmdbuf, earlyzs, rs, &zsd_gpu, &unchanged);
   if (result != VK_SUCCESS)
      return result;

   if (unchanged)
      return VK_SUCCESS;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_update_vt_ctx(b)
      cs_move64_to(b, cs_sr_reg64(b, IDVS, ZSD), zsd_gpu);

   return VK_SUCCESS;
}

static VkResult
wrap_prev_oq(struct panvk_cmd_buffer *cmdbuf)
{
   uint64_t last_syncobj = cmdbuf->state.gfx.render.oq.last;

   if (!last_syncobj)
      return VK_SUCCESS;

   /* We need to signal n_views consecutive queries for multiview. */
   const uint32_t n_views =
      MAX2(1, util_bitcount(cmdbuf->state.gfx.render.view_mask));

   for (uint32_t view_idx = 0; view_idx < n_views; ++view_idx) {
      struct pan_ptr new_oq_node = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_cs_occlusion_query), 8);


      if (!new_oq_node.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      cmdbuf->state.gfx.render.oq.chain = new_oq_node.gpu;

      struct panvk_cs_occlusion_query *oq = new_oq_node.cpu;

      *oq = (struct panvk_cs_occlusion_query){
         .node = {.next = 0},
         .syncobj = last_syncobj + view_idx * sizeof(struct panvk_query_available_obj),
      };

      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
      struct cs_index new_node_ptr = cs_scratch_reg64(b, 0);
      cs_move64_to(b, new_node_ptr, new_oq_node.gpu);
      cs_single_link_list_add_tail(
         b, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.oq_chain), new_node_ptr,
         offsetof(struct panvk_cs_occlusion_query, node),
         cs_scratch_reg_tuple(b, 10, 4));
   }

   return VK_SUCCESS;
}

static VkResult
prepare_oq(struct panvk_cmd_buffer *cmdbuf)
{
   if (cmdbuf->state.gfx.occlusion_query.inherited ||
       !gfx_state_dirty(cmdbuf, OQ) ||
       cmdbuf->state.gfx.occlusion_query.mode == MALI_OCCLUSION_MODE_DISABLED)
      return VK_SUCCESS;

   if (cmdbuf->state.gfx.occlusion_query.syncobj !=
       cmdbuf->state.gfx.render.oq.last) {
      VkResult result = wrap_prev_oq(cmdbuf);
      if (result)
         return result;

      cmdbuf->state.gfx.render.oq.last =
         cmdbuf->state.gfx.occlusion_query.syncobj;
   }

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_move64_to(b, cs_sr_reg64(b, IDVS, OQ),
                cmdbuf->state.gfx.occlusion_query.ptr);

   return VK_SUCCESS;
}

struct panvk_dcd_flags {
   struct mali_dcd_flags_0_packed flags_0;
   struct mali_dcd_flags_1_packed flags_1;
   struct mali_dcd_flags_2_packed flags_2;
   struct pan_earlyzs_state earlyzs;
   uint8_t rt_written;
   uint8_t rt_read;
};

static void
build_dcd_flags(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_shader_variant *fs,
                struct panvk_dcd_flags *out)
{
   memset(out, 0, sizeof(*out));
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs =
      &cmdbuf->vk.dynamic_graphics_state.rs;

   bool alpha_to_coverage = dyns->ms.alpha_to_coverage_enable;
   bool writes_z = writes_depth(cmdbuf);
   bool writes_s = writes_stencil(cmdbuf);
   bool shader_modifies_coverage = false;
   uint8_t rt_mask = cmdbuf->state.gfx.render.bound_attachments &
                     MESA_VK_RP_ATTACHMENT_ANY_COLOR_BITS;

   if (fs) {
      out->rt_written = color_attachment_written_mask(fs, &dyns->cal);
      out->rt_read = color_attachment_read_mask(fs, &dyns->ial, rt_mask);
      shader_modifies_coverage = fs->info.fs.writes_coverage ||
                                 fs->info.fs.can_discard || alpha_to_coverage;
   }

   bool msaa = dyns->ms.rasterization_samples > 1;
   enum mesa_prim prim = cmdbuf->state.gfx.idvs.prim;
   enum mesa_prim reduced_prim = u_reduced_prim(prim);
   if (reduced_prim == MESA_PRIM_TRIANGLES && !cmdbuf->state.gfx.gs.shader) {
      if (rs->polygon_mode == VK_POLYGON_MODE_LINE)
         reduced_prim = MESA_PRIM_LINES;
      else if (rs->polygon_mode == VK_POLYGON_MODE_POINT)
         reduced_prim = MESA_PRIM_POINTS;
   }
   if (reduced_prim == MESA_PRIM_LINES &&
       rs->line.mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM) {
      /* we need to disable MSAA when rendering bresenham lines.
       *
       * From the Vulkan spec:
       *   "When Bresenham lines are being rasterized, sample locations may
       *    all be treated as being at the pixel center (this may affect
       *    attribute and depth interpolation).""
       */
      msaa = false;
   }

   pan_pack(&out->flags_0, DCD_FLAGS_0, cfg) {
      if (fs) {
         enum pan_earlyzs_zs_tilebuf_read zs_read =
            PAN_EARLYZS_ZS_TILEBUF_NOT_READ;

         if (z_attachment_read(fs, &dyns->ial) ||
             s_attachment_read(fs, &dyns->ial)) {
            if (writes_z || writes_s || PAN_ARCH != 10)
               zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_NO_OPT;
            else
               zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_OPT;
         }

         bool roa_color =
            cmdbuf->vk.dynamic_graphics_state.rasterization_order_access &
            VK_IMAGE_ASPECT_COLOR_BIT;

         cfg.allow_forward_pixel_to_kill =
            fs->info.fs.can_fpk && !(rt_mask & ~out->rt_written) &&
            !(out->rt_read & out->rt_written) && !alpha_to_coverage &&
            !cmdbuf->state.gfx.cb.info.any_dest_read && !roa_color;

         cfg.allow_forward_pixel_to_be_killed = !fs->info.writes_global;

         bool writes_zs = writes_z || writes_s;
         bool zs_always_passes = ds_test_always_passes(cmdbuf);
         bool oq = cmdbuf->state.gfx.occlusion_query.mode !=
                   MALI_OCCLUSION_MODE_DISABLED;

         bool roa_zs =
            cmdbuf->vk.dynamic_graphics_state.rasterization_order_access &
            (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);

         if (roa_zs)
            zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_NO_OPT;

         out->earlyzs =
            pan_earlyzs_get(fs->fs.earlyzs_lut, writes_zs || oq,
                            alpha_to_coverage, zs_always_passes, zs_read);

         cfg.pixel_kill_operation = (enum mali_pixel_kill)out->earlyzs.kill;
         cfg.zs_update_operation = (enum mali_pixel_kill)out->earlyzs.update;

         /* Use per-sample shading if required by API. Also use it when a
          * blend shader is used with multisampling, as this is handled by a
          * single ST_TILE in the blend shader with the current sample ID,
          * requiring per-sample shading.
          */
         cfg.evaluate_per_sample = (fs->info.fs.sample_shading ||
                                    cmdbuf->state.gfx.cb.info.needs_shader) &&
                                   (dyns->ms.rasterization_samples > 1);

         cfg.shader_modifies_coverage = shader_modifies_coverage;
      } else {
         cfg.allow_forward_pixel_to_kill = true;
         cfg.allow_forward_pixel_to_be_killed = true;
         cfg.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.overdraw_alpha0 = true;
         cfg.overdraw_alpha1 = true;
      }

      if (rs->line.mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM)
         cfg.aligned_line_ends = true;

      cfg.front_face_ccw = rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;

      /*
       * Vulkan face culling is polygon-facing state.  Points and lines do
       * not have polygon winding, and FrontFacing is defined as true for
       * non-polygon primitives.
       *
       * Do not let the Mali DCD front/back face cull bits discard point/line
       * primitives before rasterization.
       */
      const bool non_polygon = reduced_prim != MESA_PRIM_TRIANGLES;

      cfg.cull_front_face =
         !non_polygon && (rs->cull_mode & VK_CULL_MODE_FRONT_BIT) != 0;
      cfg.cull_back_face =
         !non_polygon && (rs->cull_mode & VK_CULL_MODE_BACK_BIT) != 0;

      cfg.multisample_enable = msaa;
      cfg.occlusion_query =
         panvk_rasterizer_discard(&cmdbuf->state.gfx, dyns)
            ? MALI_OCCLUSION_MODE_DISABLED
            : cmdbuf->state.gfx.occlusion_query.mode;
      cfg.alpha_to_coverage = alpha_to_coverage;
      cfg.scissor_to_bounding_box = true;
#if PAN_ARCH >= 11
      cfg.conservative_rast_mode =
         rs->conservative_mode ==
               VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
            ? MALI_CONSERVATIVE_RAST_MODE_OVER_ESTIMATE
            : MALI_CONSERVATIVE_RAST_MODE_DISABLED;
#if PAN_ARCH >= 12
      cfg.disable_vrs_clamp_2x2 = dyns->ms.rasterization_samples == 1;
#endif
#if PAN_ARCH < 14
      cfg.cull_zero_area = true;
#endif
#endif
   }

   pan_pack(&out->flags_1, DCD_FLAGS_1, cfg) {
      cfg.sample_mask = dyns->ms.sample_mask;
      cfg.render_target_mask = out->rt_written;
   }

   pan_pack(&out->flags_2, DCD_FLAGS_2, cfg) {
      cfg.read_mask = out->rt_read;
      cfg.write_mask = out->rt_written;
#if PAN_ARCH >= 11
      if (fs) {
         cfg.no_shader_depth_read = !z_attachment_read(fs, &dyns->ial);
         cfg.no_shader_stencil_read = !s_attachment_read(fs, &dyns->ial);
      }
#endif
#if PAN_ARCH >= 13
      if (fs) {
         /* HSR can cull */
         cfg.hsr_can_cull = !fs->info.fs.hsr.ld_tile && out->rt_written &&
                              !(out->rt_read & out->rt_written) &&
                              !cmdbuf->state.gfx.cb.info.any_dest_read;

         /* Whether depth is written or stencil is used (must be computed
          * before hsr_can_be_culled reads it). */
         const struct vk_depth_stencil_state *ds =
            &cmdbuf->vk.dynamic_graphics_state.ds;
         cfg.z_write_or_stencil =
            writes_z || (has_stencil_att(cmdbuf) && ds->stencil.test_enable);

         /* HSR can_be_culled
            * - FUTURE: We could allow write-only side effects.
            * - Allow LD_TILE unless the shader also performs quad-wide
            *   CLPER / derivative / implicit-LOD texture ops. */
         bool late_zs = out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE;
         cfg.hsr_can_be_culled =
            !fs->info.fs.sidefx &&
            !fs->info.fs.hsr.wait_or_tile_access_before_atest_zsemit &&
            !fs->info.fs.hsr.rasterizer_coverage_read &&
            !fs->info.fs.hsr.ld_tile_quad_op &&
            !fs->info.fs.hsr.centroid_interpolation &&
            (!shader_modifies_coverage || !cfg.z_write_or_stencil ||
               late_zs);

         /* Late HSR update */
         cfg.hsr_update_operation = shader_modifies_coverage || late_zs
                                       ? MALI_HSR_UPDATE_LATE
                                       : MALI_HSR_UPDATE_EARLY;

         /* Since we do not allow side effects for HSR, we can always have
            * the HSR kill op follow HSR update. */
         cfg.hsr_prepass_kill_operation =
            MALI_HSR_PREPASS_KILL_FOLLOW_HSR_UPDATE;

         /* Whether prepass must run varyings. */
         cfg.enable_varying_shading_in_pre_pass =
            fs->info.fs.hsr.varying_before_atest_zsemit &&
            (cfg.hsr_update_operation == MALI_HSR_UPDATE_LATE ||
             cfg.hsr_prepass_kill_operation == MALI_HSR_PREPASS_KILL_LATE ||
             out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE ||
             out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_LATE);
      } else {
         cfg.hsr_can_cull = false;
         cfg.hsr_can_be_culled = false;
         cfg.z_write_or_stencil = false;
         cfg.enable_varying_shading_in_pre_pass = false;
         cfg.hsr_update_operation = MALI_HSR_UPDATE_EARLY;
         cfg.hsr_prepass_kill_operation =
            MALI_HSR_PREPASS_KILL_FOLLOW_HSR_UPDATE;
      }
#endif
   }
}

static void
prepare_dcd(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_shader_variant *fs,
            struct pan_earlyzs_state *earlyzs)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   bool dcd2_dirty = fs_user_dirty(cmdbuf) ||
                     dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
                     dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP);
#if PAN_ARCH >= 13
   dcd2_dirty |= gfx_state_dirty(cmdbuf, OQ) ||
                 dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP);
#endif
   bool dcd0_dirty =
      dyn_gfx_state_dirty(cmdbuf, RS_RASTERIZER_DISCARD_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_RASTERIZATION_STREAM) ||
      dyn_gfx_state_dirty(cmdbuf, RS_POLYGON_MODE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_CULL_MODE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_LINE_MODE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_FRONT_FACE) ||
#if PAN_ARCH >= 11
      dyn_gfx_state_dirty(cmdbuf, RS_CONSERVATIVE_MODE) ||
#endif
      dyn_gfx_state_dirty(cmdbuf, MS_RASTERIZATION_SAMPLES) ||
      dyn_gfx_state_dirty(cmdbuf, MS_SAMPLE_MASK) ||
      dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_ONE_ENABLE) ||
      /* writes_depth() uses vk_depth_stencil_state */
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
      /* writes_stencil() uses vk_depth_stencil_state */
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
      /* fpk enablement depends on vk_color_blend_attachment_state */
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
      dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS) ||
      dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP) ||
      /* line mode needs primitive topology */
      dyn_gfx_state_dirty(cmdbuf, IA_PRIMITIVE_TOPOLOGY) ||
      dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
      fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, RENDER_STATE) ||
      gfx_state_dirty(cmdbuf, IDVS) ||
      gfx_state_dirty(cmdbuf, OQ) || dcd2_dirty;
   bool dcd1_dirty = dyn_gfx_state_dirty(cmdbuf, MS_RASTERIZATION_SAMPLES) ||
                     dyn_gfx_state_dirty(cmdbuf, MS_SAMPLE_MASK) ||
                     /* line mode needs primitive topology */
                     dyn_gfx_state_dirty(cmdbuf, RS_LINE_MODE) ||
                     dyn_gfx_state_dirty(cmdbuf, IA_PRIMITIVE_TOPOLOGY) ||
                     dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP) ||
                     fs_user_dirty(cmdbuf) ||
                     gfx_state_dirty(cmdbuf, IDVS) ||
                     gfx_state_dirty(cmdbuf, RENDER_STATE);

   if (!dcd0_dirty && !dcd1_dirty && !dcd2_dirty)
      return;

   struct panvk_dcd_flags dcd_flags;
   build_dcd_flags(cmdbuf, fs, &dcd_flags);
   *earlyzs = dcd_flags.earlyzs;

   if (dcd0_dirty) {
      uint32_t v0 = dcd_flags.flags_0.opaque[0];
      if (!(cmdbuf->state.gfx.dcd_cache.valid_mask & 1u) ||
          cmdbuf->state.gfx.dcd_cache.vals[0] != v0) {
         cs_update_vt_ctx(b)
            cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), v0);
         cmdbuf->state.gfx.dcd_cache.vals[0] = v0;
         cmdbuf->state.gfx.dcd_cache.valid_mask |= 1u;
      }
   }
   if (dcd1_dirty) {
      uint32_t v1 = dcd_flags.flags_1.opaque[0];
      if (!(cmdbuf->state.gfx.dcd_cache.valid_mask & 2u) ||
          cmdbuf->state.gfx.dcd_cache.vals[1] != v1) {
         cs_update_vt_ctx(b)
            cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD1), v1);
         cmdbuf->state.gfx.dcd_cache.vals[1] = v1;
         cmdbuf->state.gfx.dcd_cache.valid_mask |= 2u;
      }
   }
   if (dcd2_dirty) {
      uint32_t v2 = dcd_flags.flags_2.opaque[0];
      if (!(cmdbuf->state.gfx.dcd_cache.valid_mask & 4u) ||
          cmdbuf->state.gfx.dcd_cache.vals[2] != v2) {
         cs_update_vt_ctx(b)
            cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), v2);
         cmdbuf->state.gfx.dcd_cache.vals[2] = v2;
         cmdbuf->state.gfx.dcd_cache.valid_mask |= 4u;
      }
   }
}

static void
prepare_index_buffer(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                     const struct panvk_draw_info *draw)
{
   if (draw->index.index_size) {
      if (!cmdbuf->state.gfx.ib.emitted_valid ||
          cmdbuf->state.gfx.ib.emitted_addr != draw->index.buffer_dev_addr ||
          cmdbuf->state.gfx.ib.emitted_size != draw->index.buffer_size) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_BUFFER_SIZE),
                      draw->index.buffer_size);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, INDEX_BUFFER),
                      draw->index.buffer_dev_addr);
         cmdbuf->state.gfx.ib.emitted_addr = draw->index.buffer_dev_addr;
         cmdbuf->state.gfx.ib.emitted_size = draw->index.buffer_size;
         cmdbuf->state.gfx.ib.emitted_valid = true;
      }
   }
}

#if PAN_ARCH >= 11
static enum mali_vrs_draw_rate
translate_vrs_draw_rate(VkExtent2D size)
{
   uint32_t w = util_logbase2(CLAMP(size.width, 1u, 4u));
   uint32_t h = util_logbase2(CLAMP(size.height, 1u, 4u));
   return (enum mali_vrs_draw_rate)((w << 2) | h);
}

static enum mali_vrs_combiner
translate_vrs_combiner(VkFragmentShadingRateCombinerOpKHR op)
{
   switch (op) {
   case VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR:
      return MALI_VRS_COMBINER_KEEP;
   case VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR:
      return MALI_VRS_COMBINER_REPLACE;
   case VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MIN_KHR:
      return MALI_VRS_COMBINER_MIN;
   case VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MAX_KHR:
      return MALI_VRS_COMBINER_MAX;
   case VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MUL_KHR:
      return MALI_VRS_COMBINER_MUL;
   default:
      UNREACHABLE("Invalid VRS combiner op");
   }
}
#endif

static void
set_tiler_idvs_flags(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw)
{
   const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs = &dyns->rs;
   struct mali_primitive_flags_packed tiler_idvs_flags;

   /* When drawing non-point primitives, we use the no_psiz variant which has
    * point size writes patched out */
   bool writes_point_size =
      vs->info.vs.writes_point_size &&
      cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS;
   bool writes_layer = vs->info.outputs_written & VARYING_BIT_LAYER;
   bool extended_fifo = writes_point_size || vs->info.vs.needs_extended_fifo;
   bool writes_prim_id = vs->info.outputs_written & VARYING_BIT_PRIMITIVE_ID;
   bool fs_reads_prim_id = fs ? fs->info.fs.reads_primitive_id : false;

   bool dirty = gfx_state_dirty(cmdbuf, VS) || gfx_state_dirty(cmdbuf, GS) ||
                fs_user_dirty(cmdbuf) ||
                gfx_state_dirty(cmdbuf, IDVS) ||
                gfx_state_dirty(cmdbuf, RENDER_STATE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, FSR);

   if (dirty) {
      uint32_t eff_view_mask = draw->use_layer_for_multiview ?
         0 : cmdbuf->state.gfx.render.view_mask;

      pan_pack(&tiler_idvs_flags, PRIMITIVE_FLAGS, cfg) {
         cfg.draw_mode = translate_prim(cmdbuf->state.gfx.idvs.prim);
         cfg.primitive_index_enable = fs_reads_prim_id;
         cfg.primitive_index_override = writes_prim_id && fs_reads_prim_id;

#if PAN_ARCH < 13
         cfg.point_size_array_format = writes_point_size
            ? MALI_POINT_SIZE_ARRAY_FORMAT_FP16
            : MALI_POINT_SIZE_ARRAY_FORMAT_NONE;
#endif

         /* When rendering to a single-layer framebuffer (layer_count == 1),
          * keep layer indexing disabled so out-of-range gl_Layer values route
          * to layer 0 instead of being discarded by the tiler (matches
          * RADV/ANV/Turnip and satisfies OpenGL/Zink non-layered FBO rules;
          * preserve layer_count == 0 for inherited secondary cmdbufs). */
         cfg.layer_index_enable = writes_layer && !eff_view_mask &&
                                  cmdbuf->state.gfx.render.layer_count != 1;

         cfg.position_fifo_format = extended_fifo
            ? MALI_FIFO_FORMAT_EXTENDED
            : MALI_FIFO_FORMAT_BASIC;

         cfg.low_depth_cull = cfg.high_depth_cull =
            vk_rasterization_state_depth_clip_enable(rs);

         cfg.secondary_shader = vs->info.vs.secondary_enable && fs != NULL;
         cfg.primitive_restart = cmdbuf->state.gfx.idvs.restart;
#if PAN_ARCH < 14
         cfg.view_mask = eff_view_mask;
#endif
      }

      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tiler_idvs_flags.opaque[0]);
#if PAN_ARCH >= 11
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
         if (!(fs && fs->info.fs.sample_shading)) {
            cfg.vrs_draw_rate = translate_vrs_draw_rate(dyns->fsr.fragment_size);
            cfg.vrs_combiner_0 = translate_vrs_combiner(dyns->fsr.combiner_ops[0]);
            cfg.vrs_combiner_1 = translate_vrs_combiner(dyns->fsr.combiner_ops[1]);
         }
#if PAN_ARCH >= 14
         cfg.view_mask = eff_view_mask;
#endif
      }
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
#endif
   }
}

static struct mali_primitive_flags_packed
get_tiler_flags_override(const struct panvk_draw_info *draw)
{
   struct mali_primitive_flags_packed flags_override;
   /* Pack with nodefaults so only explicitly set override fields affect the
    * previously set register values */
   pan_pack_nodefaults(&flags_override, PRIMITIVE_FLAGS, cfg) {
      cfg.index_type = index_size_to_index_type(draw->index.index_size);
   };

   return flags_override;
}

static void flush_tiling(struct panvk_cmd_buffer *cmdbuf);
static VkResult issue_fragment_jobs(struct panvk_cmd_buffer *cmdbuf);

static VkResult
flush_attachmentless_render_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   assert(!cmdbuf->state.gfx.render.bound_attachments);

   if (cmdbuf->state.gfx.render.oq.last !=
       cmdbuf->state.gfx.occlusion_query.syncobj) {
      VkResult result = wrap_prev_oq(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
      cmdbuf->state.gfx.render.oq.last = 0;
   }

   if (cmdbuf->state.gfx.render.fbds.gpu || inherits_render_ctx(cmdbuf)) {
      flush_tiling(cmdbuf);
      VkResult result = issue_fragment_jobs(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
      cmdbuf->state.gfx.render.oq.chain = 0;
   }

   memset(&cmdbuf->state.gfx.render.fbds, 0,
          sizeof(cmdbuf->state.gfx.render.fbds));
   cmdbuf->state.gfx.render.tiler = 0;
   cmdbuf->state.gfx.render.maybe_set_tds_provoking_vertex = NULL;
   cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex = NULL;
   cmdbuf->state.gfx.render.fb.layout.sample_count = 0;
   cmdbuf->state.gfx.render.fb.layout.tile_size_px = 0;
   cmdbuf->state.gfx.render.flags &= ~VK_RENDERING_RESUMING_BIT;
   return VK_SUCCESS;
}

static VkResult
prepare_draw(struct panvk_cmd_buffer *cmdbuf,
             const struct panvk_draw_info *draw)
{
   const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   ASSERTED bool idvs = vs->info.vs.idvs;

   if (vs->info.writes_global || vs->info.tls_size > 0)
      cmdbuf->state.vt_writes_global = true;
   if (vs->info.writes_global || (fs && fs->info.writes_global) ||
       cmdbuf->state.gfx.tcs.shader || cmdbuf->state.gfx.tes.shader ||
       cmdbuf->state.gfx.gs.shader || cmdbuf->state.pipeline_stats.active)
      cmdbuf->state.deferred_rp.rp_writes_global = true;
   VkResult result;

   assert(vs);

   /* FIXME: support non-IDVS. */
   assert(idvs);

   if (cmdbuf->state.gfx.idvs.prim != draw->prim ||
       cmdbuf->state.gfx.idvs.restart != draw->index.restart_enable) {
      cmdbuf->state.gfx.idvs.prim = draw->prim;
      cmdbuf->state.gfx.idvs.restart = draw->index.restart_enable;
      gfx_state_set_dirty(cmdbuf, IDVS);
   }

   if (cmdbuf->state.gfx.vk_meta) {
      /* vk_meta doesn't care about the provoking vertex mode, we should use
       * the same mode that the application uses. */
      set_provoking_vertex_mode(cmdbuf, U_TRISTATE_UNSET);
   } else {
      enum u_tristate first_provoking_vertex = u_tristate_make(
         cmdbuf->vk.dynamic_graphics_state.rs.provoking_vertex ==
         VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
      set_provoking_vertex_mode(cmdbuf, first_provoking_vertex);
   }

   if (unlikely(!cmdbuf->state.gfx.tsd ||
                vs->info.tls_size > cmdbuf->state.tls.info.tls.size ||
                (fs && fs->info.tls_size > cmdbuf->state.tls.info.tls.size) ||
                cmdbuf->state.gfx.gs.shader || cmdbuf->state.gfx.tcs.shader ||
                cmdbuf->state.gfx.tes.shader)) {
      result = update_tls(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
   }

   if (!panvk_rasterizer_discard(&cmdbuf->state.gfx,
                                 &cmdbuf->vk.dynamic_graphics_state)) {
      const struct pan_fb_layout *fb =
         &cmdbuf->state.gfx.render.fb.layout;
      uint32_t *nr_samples = &cmdbuf->state.gfx.render.fb.nr_samples;
      uint32_t rasterization_samples =
         cmdbuf->vk.dynamic_graphics_state.ms.rasterization_samples;

      /* If there's no attachment, we support variableMultisampleRate by
       * flushing the current attachment-less render context whenever the
       * sample count changes (or when a primary command buffer resumes an
       * attachment-less pass with an unknown prior sample count). */
      if (!cmdbuf->state.gfx.render.bound_attachments) {
         assert(rasterization_samples > 0);
         if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
             ((fb->sample_count != 0 &&
               fb->sample_count != rasterization_samples) ||
              (cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT))) {
            result = flush_attachmentless_render_ctx(cmdbuf);
            if (result != VK_SUCCESS)
               return result;
         }
         *nr_samples = rasterization_samples;
      } else {
         assert(rasterization_samples == *nr_samples);
      }

      if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
          cmdbuf->state.gfx.render.bound_attachments) {
         assert(fb->sample_count == 0 ||
                fb->sample_count == cmdbuf->state.gfx.render.fb.nr_samples);
      }
   }

   if (!inherits_render_ctx(cmdbuf)) {
      result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
   }

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   result = prepare_blend(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, draw, fs);

   result = prepare_push_uniforms(cmdbuf, draw, vs, fs);
   if (result != VK_SUCCESS)
      return result;

   prepare_vs(cmdbuf, vs);
   prepare_fs(cmdbuf, fs);

   cs_update_vt_ctx(b) {
      prepare_index_buffer(cmdbuf, b, draw);

      set_tiler_idvs_flags(b, cmdbuf, draw);

      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, TES) ||
          gfx_state_dirty(cmdbuf, GS)) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, VARY_SIZE),
                      vs->info.varyings.formats.generic_size_B);
      }

      struct pan_earlyzs_state earlyzs = {0};

      prepare_dcd(cmdbuf, fs, &earlyzs);

      result = prepare_ds(cmdbuf, earlyzs);
      if (result == VK_SUCCESS)
         result = prepare_oq(cmdbuf);

      if (result == VK_SUCCESS) {
         prepare_vp(cmdbuf);
         prepare_tiler_primitive_size(cmdbuf, draw);
      }
   }

   if (result != VK_SUCCESS)
      return result;

   clear_dirty_after_draw(cmdbuf);
   return VK_SUCCESS;
}

static void
update_prims_generated_query(struct panvk_cmd_buffer *cmdbuf,
                             const struct panvk_draw_info *draw)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct vk_input_assembly_state *ia = &cmdbuf->vk.dynamic_graphics_state.ia;
   struct panvk_prims_generated_query_state *state =
      &cmdbuf->state.gfx.prims_generated_query[0];

   if (!state->ptr)
      return;

   uint32_t view_count = cmdbuf->state.gfx.render.view_mask ?
      util_bitcount(cmdbuf->state.gfx.render.view_mask) : 1;

   if (draw->index.index_size && ia->primitive_restart_enable) {
      struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);
      uint64_t cmd_addr = draw->indirect.buffer_dev_addr;
      uint32_t cmd_stride = draw->indirect.stride;
      uint32_t draw_count = draw->indirect.draw_count;

      if (!cmd_addr) {
         struct pan_ptr tmp = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 4);
         if (!tmp.gpu)
            return;
         VkDrawIndexedIndirectCommand direct_cmd = {
            .indexCount = draw->vertex.count,
            .instanceCount = draw->instance.count,
            .firstIndex = draw->index.offset,
            .vertexOffset = draw->vertex.base,
            .firstInstance = draw->instance.base,
         };
         memcpy(tmp.cpu, &direct_cmd, sizeof(direct_cmd));
         cmd_addr = tmp.gpu;
         cmd_stride = 0;
         draw_count = 1;
      }

      struct panlib_update_prims_generated_query_restart_args args = {
         .prims_generated = state->ptr,
         .index_buffer = cmdbuf->state.gfx.ib.dev_addr,
         .index_buffer_size_el = cmdbuf->state.gfx.ib.size /
                                 draw->index.index_size,
         .cmd_stride = cmd_stride,
         .cmd = cmd_addr,
         .view_count = view_count,
      };

      struct panlib_precomp_grid grid;
      if (draw->indirect.count_buffer_dev_addr) {
         struct cs_index addr = cs_scratch_reg64(b, 0);
         struct cs_index max_draw_count = cs_scratch_reg32(b, 2);

         cs_update_compute_ctx(b) {
            cs_move64_to(b, addr, draw->indirect.count_buffer_dev_addr);
            cs_load32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), addr, 0);

            cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), 1);
            cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), 1);

            cs_move32_to(b, max_draw_count, draw_count);
            cs_umin32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                      cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), max_draw_count);
         }

         grid = panlib_dynamic_csf();
      } else {
         grid = panlib_1d(draw_count);
      }

      /* We need to WAIT in order to avoid overlapping the (non-atomic) direct
       * draw counter updates with indirect draws. TODO: we could avoid that
       * by having separate direct/indirect counters and adding them on read */
      panlib_update_prims_generated_query_restart_struct(
         &precomp_ctx, grid, PANLIB_BARRIER_CSF_WAIT, args,
         poly_compact_prim(cmdbuf->state.gfx.idvs.prim),
         util_logbase2(draw->index.index_size));
   } else if (draw->indirect.buffer_dev_addr) {
      struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);

      struct panlib_update_prims_generated_query_indirect_args args = {
         .prims_generated = state->ptr,
         .draw_count_buffer = draw->indirect.count_buffer_dev_addr,
         .max_draw_count = draw->indirect.draw_count,
         .cmd_stride = draw->indirect.stride,
         .cmd = draw->indirect.buffer_dev_addr,
         .view_count = view_count,
      };

      /* We need to WAIT in order to avoid overlapping the (non-atomic) direct
       * draw counter updates with indirect draws. TODO: we could avoid that
       * by having separate direct/indirect counters and adding them on read */
      panlib_update_prims_generated_query_indirect_struct(
         &precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args,
         poly_compact_prim(cmdbuf->state.gfx.idvs.prim));
   } else {
      uint32_t prims_per_instance = u_decomposed_prims_for_vertices(
         cmdbuf->state.gfx.idvs.prim, draw->vertex.count);
      uint32_t prims_generated =
         prims_per_instance * draw->instance.count * view_count;

      struct cs_index addr = cs_scratch_reg64(b, 0);
      struct cs_index value = cs_scratch_reg32(b, 2);

      cs_move64_to(b, addr, state->ptr);
      cs_load32_to(b, value, addr, 0);
      cs_add_imm32(b, value, value, prims_generated);
      cs_store32(b, value, addr, 0);
      cs_flush_stores(b);
   }
}

static void
update_pipeline_stats_draw(struct panvk_cmd_buffer *cmdbuf,
                           const struct panvk_draw_info *draw)
{
   const struct panvk_pipeline_stats_state *ps = &cmdbuf->state.pipeline_stats;
   if (ps->meta_depth > 0 || cmdbuf->state.gfx.vk_meta)
      return;

   const VkQueryPipelineStatisticFlags gfx_mask =
      VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT;

   if (!(ps->mask & gfx_mask))
      return;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   const struct vk_input_assembly_state *ia =
      &cmdbuf->vk.dynamic_graphics_state.ia;
   const bool rasterizer_discard =
      panvk_rasterizer_discard(&cmdbuf->state.gfx,
                               &cmdbuf->vk.dynamic_graphics_state);
   const uint32_t view_count =
      cmdbuf->state.gfx.render.view_mask
         ? util_bitcount(cmdbuf->state.gfx.render.view_mask)
         : 1;
   const enum mesa_prim prim = cmdbuf->state.gfx.idvs.prim;
   const bool has_restart =
      draw->index.index_size && ia->primitive_restart_enable;

   struct pan_ptr addrs_mem = {0};
   if (has_restart || draw->indirect.buffer_dev_addr) {
      addrs_mem =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, 5 * sizeof(uint64_t), 8);
      if (!addrs_mem.gpu) {
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }
      if (!ps->inherited) {
         uint64_t *dst = addrs_mem.cpu;
         for (uint32_t s = 0; s < 5; s++)
            dst[s] = ps->addrs[s];
      }
   }

   panvk_cond_render(cmdbuf, b) {
      if (has_restart || draw->indirect.buffer_dev_addr) {
         if (ps->inherited) {
            struct cs_index dst = cs_scratch_reg64(b, 0);
            struct cs_index tmp = cs_scratch_reg64(b, 2);
            cs_move64_to(b, dst, addrs_mem.gpu);
            for (uint32_t s = 0; s < 5; s++) {
               cs_load64_to(b, tmp, cs_subqueue_ctx_reg(b),
                            offsetof(struct panvk_cs_subqueue_context,
                                     pipeline_stat_addrs[s]));
               cs_store64(b, tmp, dst, s * sizeof(uint64_t));
            }
            cs_flush_stores(b);
         }

         struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);
         if (has_restart) {
            struct panlib_update_pipeline_stats_restart_args args = {
               .stat_addrs = addrs_mem.gpu,
               .index_buffer = cmdbuf->state.gfx.ib.dev_addr,
               .index_buffer_size_el =
                  cmdbuf->state.gfx.ib.size / draw->index.index_size,
               .draw_count_buffer = draw->indirect.count_buffer_dev_addr,
               .max_draw_count = draw->indirect.draw_count,
               .cmd_stride = draw->indirect.stride,
               .cmd = draw->indirect.buffer_dev_addr,
               .direct_index_count = draw->vertex.count,
               .direct_instance_count = draw->instance.count,
               .direct_first_index = draw->index.offset,
               .view_count = view_count,
               .prim_u32 = prim,
               .index_bytes = draw->index.index_size,
               .rasterizer_discard = rasterizer_discard ? 1u : 0u,
            };
            panlib_update_pipeline_stats_restart_struct(
               &precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
         } else {
            struct panlib_update_pipeline_stats_indirect_args args = {
               .stat_addrs = addrs_mem.gpu,
               .draw_count_buffer = draw->indirect.count_buffer_dev_addr,
               .max_draw_count = draw->indirect.draw_count,
               .cmd_stride = draw->indirect.stride,
               .cmd = draw->indirect.buffer_dev_addr,
               .view_count = view_count,
               .prim_u32 = prim,
               .rasterizer_discard = rasterizer_discard ? 1u : 0u,
            };
            panlib_update_pipeline_stats_indirect_struct(
               &precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
         }
      } else {
         uint64_t verts =
            (uint64_t)draw->vertex.count * draw->instance.count * view_count;
         uint64_t prims =
            (uint64_t)u_decomposed_prims_for_vertices(prim, draw->vertex.count) *
            draw->instance.count * view_count;
         uint64_t deltas[5] = {
            [PANVK_PIPELINE_STAT_IA_VERTICES] = verts,
            [PANVK_PIPELINE_STAT_IA_PRIMITIVES] = prims,
            [PANVK_PIPELINE_STAT_VS_INVOCATIONS] = verts,
            [PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS] =
               rasterizer_discard ? 0 : prims,
            [PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES] =
               rasterizer_discard ? 0 : prims,
         };
         static const VkQueryPipelineStatisticFlags stat_bits[5] = {
            [PANVK_PIPELINE_STAT_IA_VERTICES] =
               VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT,
            [PANVK_PIPELINE_STAT_IA_PRIMITIVES] =
               VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT,
            [PANVK_PIPELINE_STAT_VS_INVOCATIONS] =
               VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT,
            [PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS] =
               VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT,
            [PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES] =
               VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT,
         };

         struct cs_index addr = cs_scratch_reg64(b, 0);
         struct cs_index val = cs_scratch_reg64(b, 2);
         struct cs_index scratch = cs_scratch_reg64(b, 4);

         for (uint32_t s = 0; s < 5; s++) {
            if (!(ps->mask & stat_bits[s]) || deltas[s] == 0)
               continue;

            if (ps->inherited) {
               cs_load64_to(b, addr, cs_subqueue_ctx_reg(b),
                            offsetof(struct panvk_cs_subqueue_context,
                                     pipeline_stat_addrs[s]));
               cs_if(b, MALI_CS_CONDITION_NEQUAL, addr) {
                  cs_load64_to(b, val, addr, 0);
                  cs_flush_loads(b);
                  panvk_cs_add_u64_const(b, val, deltas[s], scratch);
                  cs_store64(b, val, addr, 0);
               }
            } else if (ps->addrs[s]) {
               cs_move64_to(b, addr, ps->addrs[s]);
               cs_load64_to(b, val, addr, 0);
               cs_flush_loads(b);
               panvk_cs_add_u64_const(b, val, deltas[s], scratch);
               cs_store64(b, val, addr, 0);
            }
         }
         cs_flush_stores(b);
      }
   }
}

static void
launch_gfx_cs(struct panvk_cmd_buffer *cmdbuf,
              const struct panvk_shader_variant *cs,
              const struct panvk_shader_desc_state *cs_desc_state,
              uint64_t push_uniforms,
              const struct panvk_dispatch_info *info)
{
   /* For GFX compute shaders, we re-emit push_uniforms every time because it
    * massively simplifies the interface.  Also, they basically always contain
    * draw info which changes every draw anyway so dirty checks won't actually
    * save us anything.
    */
   if (!push_uniforms) {
      struct pan_ptr push_uniforms_ptr;
      VkResult result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
         cmdbuf, cs, &push_uniforms_ptr, 1);
      if (result != VK_SUCCESS)
         return;
      push_uniforms = push_uniforms_ptr.gpu;
   }

   /* Dirty everything */
   cmdbuf->state.compute.csf_dirty_sets_valid = false;
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   panvk_per_arch(cmd_dispatch_shader)(cmdbuf, cs, cs_desc_state,
                                       push_uniforms, cmdbuf->state.gfx.tsd,
                                       info);

   /* Dirty everything */
   cmdbuf->state.compute.csf_dirty_sets_valid = false;
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
}

struct panvk_xfb_prep_args {
   uint64_t counters_gpu;                       /* 0 */
   uint64_t bound_addrs[PANVK_MAX_XFB_BUFFERS]; /* 8..39 */
   uint64_t index_buf_addr;                     /* 40 */
   uint64_t expanded_idx_addr;                  /* 48 */
   uint64_t indirect_draw_addr;                 /* 56 */
   uint64_t draw_count_addr;                    /* 64 */
   uint64_t xfb_query_ptr;                      /* 72 */
   uint64_t out_params_addr;                    /* 80 */
   uint64_t out_dispatch_addr;                  /* 88 */
   uint32_t bound_sizes[PANVK_MAX_XFB_BUFFERS]; /* 96..111 */
   uint32_t strides[PANVK_MAX_XFB_BUFFERS];     /* 112..127 */
   uint32_t buffers_written;                    /* 128 */
   uint32_t verts_per_prim;                     /* 132 */
   uint32_t topo_mode;                          /* 136 */
   uint32_t index_size;                         /* 140 */
   uint32_t index_buf_size;                     /* 144 */
   uint32_t direct_vertex_count;                /* 148 */
   uint32_t direct_instance_count;              /* 152 */
   uint32_t direct_first_index;                 /* 156 */
   int32_t direct_vertex_offset;                /* 160 */
   int32_t direct_base_instance;                /* 164 */
   uint32_t draw_id;                            /* 168 */
   uint32_t expanded_max_verts;                 /* 172 */
   uint32_t is_indexed;                         /* 176 */
   uint32_t _pad;                               /* 180 */
};

struct panvk_xfb_byte_count_args {
   uint64_t counter_addr;
   uint64_t out_indirect_addr;
   uint32_t counter_offset;
   uint32_t vertex_stride;
   uint32_t instance_count;
   uint32_t first_instance;
};

static nir_def *
xfb_load_u32(nir_builder *b, nir_def *base, unsigned off)
{
   return nir_load_global(b, 1, 32, nir_iadd_imm(b, base, off), .align_mul = 4);
}

static nir_def *
xfb_load_u64(nir_builder *b, nir_def *base, unsigned off)
{
   return nir_load_global(b, 1, 64, nir_iadd_imm(b, base, off), .align_mul = 8);
}

static void
xfb_store_u32(nir_builder *b, nir_def *base, unsigned off, nir_def *val)
{
   nir_store_global(b, val, nir_iadd_imm(b, base, off), .align_mul = 4);
}

static void
xfb_store_u64(nir_builder *b, nir_def *base, unsigned off, nir_def *val)
{
   nir_store_global(b, val, nir_iadd_imm(b, base, off), .align_mul = 8);
}

static void
xfb_emit_expanded_tri(nir_builder *b, nir_def *dst_base, nir_variable *out_prims_v,
                      nir_def *max_verts, nir_def *v0, nir_def *v1, nir_def *v2)
{
   nir_def *p = nir_load_var(b, out_prims_v);
   nir_def *base_idx = nir_imul_imm(b, p, 3);
   nir_push_if(b, nir_uge(b, max_verts, nir_iadd_imm(b, base_idx, 3)));
   {
      nir_def *ptr = nir_iadd(b, dst_base, nir_u2u64(b, nir_imul_imm(b, base_idx, 4)));
      xfb_store_u32(b, ptr, 0, v0);
      xfb_store_u32(b, ptr, 4, v1);
      xfb_store_u32(b, ptr, 8, v2);
      nir_store_var(b, out_prims_v, nir_iadd_imm(b, p, 1), 1);
   }
   nir_pop_if(b, NULL);
}

static void
xfb_emit_expanded_line(nir_builder *b, nir_def *dst_base, nir_variable *out_prims_v,
                       nir_def *max_verts, nir_def *v0, nir_def *v1)
{
   nir_def *p = nir_load_var(b, out_prims_v);
   nir_def *base_idx = nir_imul_imm(b, p, 2);
   nir_push_if(b, nir_uge(b, max_verts, nir_iadd_imm(b, base_idx, 2)));
   {
      nir_def *ptr = nir_iadd(b, dst_base, nir_u2u64(b, nir_imul_imm(b, base_idx, 4)));
      xfb_store_u32(b, ptr, 0, v0);
      xfb_store_u32(b, ptr, 4, v1);
      nir_store_var(b, out_prims_v, nir_iadd_imm(b, p, 1), 1);
   }
   nir_pop_if(b, NULL);
}

static const struct panvk_shader_variant *
get_xfb_prep_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->xfb.prep_shader)))
      return panvk_shader_only_variant(
         container_of(dev->xfb.prep_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->xfb.lock);
   if (dev->xfb.prep_shader) {
      simple_mtx_unlock(&dev->xfb.lock);
      return panvk_shader_only_variant(
         container_of(dev->xfb.prep_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_xfb_prep");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0),
                                          .base = 0, .range = 8);

   nir_def *counters_gpu = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, counters_gpu));
   nir_def *ib_addr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, index_buf_addr));
   nir_def *exp_addr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, expanded_idx_addr));
   nir_def *ind_addr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, indirect_draw_addr));
   nir_def *dcnt_addr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, draw_count_addr));
   nir_def *query_ptr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, xfb_query_ptr));
   nir_def *out_params = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, out_params_addr));
   nir_def *out_disp = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, out_dispatch_addr));

   nir_def *bufs_written = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, buffers_written));
   nir_def *vpp = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, verts_per_prim));
   nir_def *topo_mode = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, topo_mode));
   nir_def *idx_size = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, index_size));
   nir_def *ib_size = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, index_buf_size));
   nir_def *draw_id = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, draw_id));
   nir_def *exp_max = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, expanded_max_verts));
   nir_def *is_indexed = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, is_indexed));

   nir_variable *vtx_cnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "vtx_cnt");
   nir_variable *inst_cnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "inst_cnt");
   nir_variable *first_idx_v = nir_local_variable_create(b.impl, glsl_uint_type(), "first_idx");
   nir_variable *vtx_off_v = nir_local_variable_create(b.impl, glsl_uint_type(), "vtx_off");
   nir_variable *base_inst_v = nir_local_variable_create(b.impl, glsl_uint_type(), "base_inst");

   nir_push_if(&b, nir_ine_imm(&b, ind_addr, 0));
   {
      nir_def *w0 = xfb_load_u32(&b, ind_addr, 0);
      nir_def *w1 = xfb_load_u32(&b, ind_addr, 4);
      nir_def *w2 = xfb_load_u32(&b, ind_addr, 8);
      nir_def *w3 = xfb_load_u32(&b, ind_addr, 12);
      nir_store_var(&b, vtx_cnt_v, w0, 1);
      nir_store_var(&b, inst_cnt_v, w1, 1);

      nir_push_if(&b, nir_ine_imm(&b, is_indexed, 0));
      {
         nir_def *w4 = xfb_load_u32(&b, ind_addr, 16);
         nir_store_var(&b, first_idx_v, w2, 1);
         nir_store_var(&b, vtx_off_v, w3, 1);
         nir_store_var(&b, base_inst_v, w4, 1);
      }
      nir_push_else(&b, NULL);
      {
         nir_store_var(&b, first_idx_v, nir_imm_int(&b, 0), 1);
         nir_store_var(&b, vtx_off_v, w2, 1);
         nir_store_var(&b, base_inst_v, w3, 1);
      }
      nir_pop_if(&b, NULL);

      /* Indirect draw count clamping */
      nir_push_if(&b, nir_ine_imm(&b, dcnt_addr, 0));
      {
         nir_def *dcnt = xfb_load_u32(&b, dcnt_addr, 0);
         nir_push_if(&b, nir_uge(&b, draw_id, dcnt));
         {
            nir_store_var(&b, vtx_cnt_v, nir_imm_int(&b, 0), 1);
            nir_store_var(&b, inst_cnt_v, nir_imm_int(&b, 0), 1);
         }
         nir_pop_if(&b, NULL);
      }
      nir_pop_if(&b, NULL);
   }
   nir_push_else(&b, NULL);
   {
      nir_store_var(&b, vtx_cnt_v, xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, direct_vertex_count)), 1);
      nir_store_var(&b, inst_cnt_v, xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, direct_instance_count)), 1);
      nir_store_var(&b, first_idx_v, xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, direct_first_index)), 1);
      nir_store_var(&b, vtx_off_v, xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, direct_vertex_offset)), 1);
      nir_store_var(&b, base_inst_v, xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, direct_base_instance)), 1);
   }
   nir_pop_if(&b, NULL);

   nir_def *vtx_cnt = nir_load_var(&b, vtx_cnt_v);
   nir_def *inst_cnt = nir_load_var(&b, inst_cnt_v);
   nir_def *first_idx = nir_load_var(&b, first_idx_v);
   nir_def *vtx_off = nir_load_var(&b, vtx_off_v);
   nir_def *base_inst = nir_load_var(&b, base_inst_v);

   nir_variable *ppi_v = nir_local_variable_create(b.impl, glsl_uint_type(), "ppi");
   nir_variable *eff_topo_v = nir_local_variable_create(b.impl, glsl_uint_type(), "eff_topo");
   nir_variable *eff_isize_v = nir_local_variable_create(b.impl, glsl_uint_type(), "eff_isize");
   nir_variable *eff_fidx_v = nir_local_variable_create(b.impl, glsl_uint_type(), "eff_fidx");
   nir_variable *eff_ibsz_v = nir_local_variable_create(b.impl, glsl_uint_type(), "eff_ibsz");
   nir_variable *eff_ib_v = nir_local_variable_create(b.impl, glsl_uint64_t_type(), "eff_ib");

   /* Primitive restart index expansion on GPU when needed */
   nir_push_if(&b, nir_ine_imm(&b, exp_addr, 0));
   {
      nir_def *sentinel = nir_bcsel(&b, nir_ieq_imm(&b, idx_size, 4),
                                    nir_imm_int(&b, 0xFFFFFFFFu),
                                    nir_bcsel(&b, nir_ieq_imm(&b, idx_size, 2),
                                              nir_imm_int(&b, 0xFFFFu),
                                              nir_imm_int(&b, 0xFFu)));
      nir_variable *i_v = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
      nir_variable *slen_v = nir_local_variable_create(b.impl, glsl_uint_type(), "slen");
      nir_variable *fv_v = nir_local_variable_create(b.impl, glsl_uint_type(), "fv");
      nir_variable *p0_v = nir_local_variable_create(b.impl, glsl_uint_type(), "p0");
      nir_variable *p1_v = nir_local_variable_create(b.impl, glsl_uint_type(), "p1");
      nir_variable *op_v = nir_local_variable_create(b.impl, glsl_uint_type(), "op");
      nir_store_var(&b, i_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, slen_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, fv_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, p0_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, p1_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, op_v, nir_imm_int(&b, 0), 1);

      nir_loop *loop = nir_push_loop(&b);
      {
         nir_def *i = nir_load_var(&b, i_v);
         nir_push_if(&b, nir_uge(&b, i, vtx_cnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);
         nir_store_var(&b, i_v, nir_iadd_imm(&b, i, 1), 1);

         nir_def *byte_off = nir_imul(&b, nir_iadd(&b, first_idx, i), idx_size);
         nir_variable *idx_v = nir_local_variable_create(b.impl, glsl_uint_type(), "idx");
         nir_store_var(&b, idx_v, nir_imm_int(&b, 0), 1);
         nir_push_if(&b, nir_ult(&b, byte_off, ib_size));
         {
            nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, byte_off));
            nir_push_if(&b, nir_ieq_imm(&b, idx_size, 4));
            nir_store_var(&b, idx_v, nir_load_global(&b, 1, 32, ptr, .align_mul = 4), 1);
            nir_push_else(&b, NULL);
            nir_push_if(&b, nir_ieq_imm(&b, idx_size, 2));
            nir_store_var(&b, idx_v, nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2)), 1);
            nir_push_else(&b, NULL);
            nir_store_var(&b, idx_v, nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1)), 1);
            nir_pop_if(&b, NULL);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         nir_def *idx = nir_load_var(&b, idx_v);
         nir_push_if(&b, nir_ieq(&b, idx, sentinel));
         {
            nir_store_var(&b, slen_v, nir_imm_int(&b, 0), 1);
         }
         nir_push_else(&b, NULL);
         {
            nir_def *slen = nir_load_var(&b, slen_v);
            nir_push_if(&b, nir_ieq_imm(&b, vpp, 1));
            {
               nir_def *op = nir_load_var(&b, op_v);
               nir_push_if(&b, nir_ult(&b, op, exp_max));
               {
                  xfb_store_u32(&b, nir_iadd(&b, exp_addr, nir_u2u64(&b, nir_imul_imm(&b, op, 4))), 0, idx);
                  nir_store_var(&b, op_v, nir_iadd_imm(&b, op, 1), 1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_push_else(&b, NULL);
            nir_push_if(&b, nir_ieq_imm(&b, vpp, 2));
            {
               nir_push_if(&b, nir_ieq_imm(&b, slen, 0));
               {
                  nir_store_var(&b, p0_v, idx, 1);
                  nir_store_var(&b, slen_v, nir_imm_int(&b, 1), 1);
               }
               nir_push_else(&b, NULL);
               {
                  xfb_emit_expanded_line(&b, exp_addr, op_v, exp_max, nir_load_var(&b, p0_v), idx);
                  nir_push_if(&b, nir_ieq_imm(&b, topo_mode, 0));
                  nir_store_var(&b, slen_v, nir_imm_int(&b, 0), 1);
                  nir_push_else(&b, NULL);
                  nir_store_var(&b, p0_v, idx, 1);
                  nir_pop_if(&b, NULL);
               }
               nir_pop_if(&b, NULL);
            }
            nir_push_else(&b, NULL);
            {
               /* vpp == 3: TRI_LIST (0), TRI_STRIP (2, 3), TRI_FAN (4, 5) */
               nir_push_if(&b, nir_ieq_imm(&b, slen, 0));
               {
                  nir_store_var(&b, fv_v, idx, 1);
                  nir_store_var(&b, p0_v, idx, 1);
                  nir_store_var(&b, slen_v, nir_imm_int(&b, 1), 1);
               }
               nir_push_else(&b, NULL);
               nir_push_if(&b, nir_ieq_imm(&b, slen, 1));
               {
                  nir_store_var(&b, p1_v, idx, 1);
                  nir_store_var(&b, slen_v, nir_imm_int(&b, 2), 1);
               }
               nir_push_else(&b, NULL);
               {
                  nir_def *p0 = nir_load_var(&b, p0_v);
                  nir_def *p1 = nir_load_var(&b, p1_v);
                  nir_def *fv = nir_load_var(&b, fv_v);
                  nir_push_if(&b, nir_ieq_imm(&b, topo_mode, 0));
                  {
                     xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, p0, p1, idx);
                     nir_store_var(&b, slen_v, nir_imm_int(&b, 0), 1);
                  }
                  nir_push_else(&b, NULL);
                  nir_push_if(&b, nir_ult_imm(&b, topo_mode, 4));
                  {
                     /* TRIANGLE_STRIP (2 = first, 3 = last) */
                     nir_def *odd = nir_ine_imm(&b, nir_iand_imm(&b, slen, 1), 0);
                     nir_push_if(&b, odd);
                     {
                        nir_push_if(&b, nir_ieq_imm(&b, topo_mode, 2));
                        xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, p0, idx, p1);
                        nir_push_else(&b, NULL);
                        xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, p1, p0, idx);
                        nir_pop_if(&b, NULL);
                     }
                     nir_push_else(&b, NULL);
                     {
                        xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, p0, p1, idx);
                     }
                     nir_pop_if(&b, NULL);
                     nir_store_var(&b, p0_v, p1, 1);
                     nir_store_var(&b, p1_v, idx, 1);
                     nir_store_var(&b, slen_v, nir_iadd_imm(&b, slen, 1), 1);
                  }
                  nir_push_else(&b, NULL);
                  {
                     /* TRIANGLE_FAN (4 = first, 5 = last) */
                     nir_push_if(&b, nir_ieq_imm(&b, topo_mode, 4));
                     xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, p1, idx, fv);
                     nir_push_else(&b, NULL);
                     xfb_emit_expanded_tri(&b, exp_addr, op_v, exp_max, fv, p1, idx);
                     nir_pop_if(&b, NULL);
                     nir_store_var(&b, p1_v, idx, 1);
                     nir_store_var(&b, slen_v, nir_iadd_imm(&b, slen, 1), 1);
                  }
                  nir_pop_if(&b, NULL);
                  nir_pop_if(&b, NULL);
               }
               nir_pop_if(&b, NULL);
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);
      }
      nir_pop_loop(&b, loop);

      nir_def *op = nir_load_var(&b, op_v);
      nir_store_var(&b, ppi_v, op, 1);
      nir_store_var(&b, eff_topo_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, eff_isize_v, nir_imm_int(&b, 4), 1);
      nir_store_var(&b, eff_fidx_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, eff_ibsz_v, nir_imul_imm(&b, nir_imul(&b, op, vpp), 4), 1);
      nir_store_var(&b, eff_ib_v, exp_addr, 1);
   }
   nir_push_else(&b, NULL);
   {
      nir_def *p_list = nir_udiv(&b, vtx_cnt, vpp);
      nir_def *p_lstrip = nir_bcsel(&b, nir_uge_imm(&b, vtx_cnt, 2),
                                    nir_iadd_imm(&b, vtx_cnt, -1), nir_imm_int(&b, 0));
      nir_def *p_tstrip = nir_bcsel(&b, nir_uge_imm(&b, vtx_cnt, 3),
                                    nir_iadd_imm(&b, vtx_cnt, -2), nir_imm_int(&b, 0));
      nir_def *ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 0), p_list,
                               nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 1), p_lstrip, p_tstrip));
      /* Adjacency topologies (6..9) */
      nir_def *p_ll_adj = nir_udiv_imm(&b, vtx_cnt, 4);
      nir_def *p_ls_adj = nir_bcsel(&b, nir_uge_imm(&b, vtx_cnt, 4),
                                    nir_iadd_imm(&b, vtx_cnt, -3), nir_imm_int(&b, 0));
      nir_def *p_tl_adj = nir_udiv_imm(&b, vtx_cnt, 6);
      nir_def *p_ts_adj = nir_bcsel(&b, nir_uge_imm(&b, vtx_cnt, 6),
                                    nir_udiv_imm(&b, nir_iadd_imm(&b, vtx_cnt, -4), 2),
                                    nir_imm_int(&b, 0));
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 6), p_ll_adj, ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 7), p_ls_adj, ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 8), p_tl_adj, ppi);
      ppi = nir_bcsel(&b, nir_uge_imm(&b, topo_mode, 9), p_ts_adj, ppi);
      nir_store_var(&b, ppi_v, ppi, 1);
      nir_store_var(&b, eff_topo_v, topo_mode, 1);
      nir_store_var(&b, eff_isize_v, idx_size, 1);
      nir_store_var(&b, eff_fidx_v, first_idx, 1);
      nir_store_var(&b, eff_ibsz_v, ib_size, 1);
      nir_store_var(&b, eff_ib_v, ib_addr, 1);
   }
   nir_pop_if(&b, NULL);

   nir_def *ppi = nir_load_var(&b, ppi_v);
   nir_def *prims_needed = nir_imul(&b, ppi, inst_cnt);

   nir_variable *pw_v = nir_local_variable_create(b.impl, glsl_uint_type(), "pw");
   nir_variable *any_bound_v = nir_local_variable_create(b.impl, glsl_bool_type(), "any_bound");
   nir_store_var(&b, pw_v, prims_needed, 1);
   nir_store_var(&b, any_bound_v, nir_imm_false(&b), 1);

   nir_def *cur_offs[PANVK_MAX_XFB_BUFFERS];
   nir_def *baddrs[PANVK_MAX_XFB_BUFFERS];
   nir_def *bsizes[PANVK_MAX_XFB_BUFFERS];
   nir_def *bstrides[PANVK_MAX_XFB_BUFFERS];
   nir_def *bactive[PANVK_MAX_XFB_BUFFERS];

   for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      cur_offs[i] = xfb_load_u32(&b, counters_gpu, i * 4);
      baddrs[i] = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_prep_args, bound_addrs) + i * 8);
      bsizes[i] = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, bound_sizes) + i * 4);
      bstrides[i] = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_prep_args, strides) + i * 4);

      nir_def *is_written = nir_ine_imm(&b, nir_iand_imm(&b, bufs_written, BITFIELD_BIT(i)), 0);
      nir_def *has_buf = nir_ine_imm(&b, baddrs[i], 0);
      nir_def *has_stride = nir_ine_imm(&b, bstrides[i], 0);
      bactive[i] = nir_iand(&b, nir_iand(&b, is_written, has_buf), has_stride);

      nir_push_if(&b, bactive[i]);
      {
         nir_store_var(&b, any_bound_v, nir_imm_true(&b), 1);
         nir_def *prim_bytes = nir_imul(&b, vpp, bstrides[i]);
         nir_def *avail = nir_bcsel(&b, nir_ult(&b, cur_offs[i], bsizes[i]),
                                    nir_isub(&b, bsizes[i], cur_offs[i]),
                                    nir_imm_int(&b, 0));
         nir_def *avail_prims = nir_udiv(&b, avail, prim_bytes);
         nir_store_var(&b, pw_v, nir_umin(&b, nir_load_var(&b, pw_v), avail_prims), 1);
      }
      nir_pop_if(&b, NULL);
   }

   nir_def *prims_written = nir_bcsel(&b, nir_load_var(&b, any_bound_v),
                                      nir_load_var(&b, pw_v),
                                      nir_imm_int(&b, 0));
   nir_def *total_verts = nir_imul(&b, prims_written, vpp);

   for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      nir_def *eff_addr = nir_bcsel(&b, bactive[i],
                                    nir_iadd(&b, baddrs[i], nir_u2u64(&b, cur_offs[i])),
                                    nir_imm_int64(&b, 0));
      xfb_store_u64(&b, out_params,
                    offsetof(struct panvk_xfb_draw_params, buf_addrs) + i * 8,
                    eff_addr);
      nir_push_if(&b, bactive[i]);
      {
         nir_def *new_off = nir_iadd(&b, cur_offs[i], nir_imul(&b, total_verts, bstrides[i]));
         xfb_store_u32(&b, counters_gpu, i * 4, new_off);
      }
      nir_pop_if(&b, NULL);
   }

   nir_push_if(&b, nir_ine_imm(&b, query_ptr, 0));
   {
      nir_def *old_w = xfb_load_u64(&b, query_ptr, 0);
      nir_def *old_n = xfb_load_u64(&b, query_ptr, 8);
      xfb_store_u64(&b, query_ptr, 0, nir_iadd(&b, old_w, nir_u2u64(&b, prims_written)));
      xfb_store_u64(&b, query_ptr, 8, nir_iadd(&b, old_n, nir_u2u64(&b, prims_needed)));
   }
   nir_pop_if(&b, NULL);

   xfb_store_u64(&b, out_params, offsetof(struct panvk_xfb_draw_params, index_buf_addr), nir_load_var(&b, eff_ib_v));
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, prims_per_instance), ppi);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, total_prims_to_write), prims_written);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, verts_per_prim), vpp);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, topo_mode), nir_load_var(&b, eff_topo_v));
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, index_size), nir_load_var(&b, eff_isize_v));
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, first_index), nir_load_var(&b, eff_fidx_v));
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, vertex_offset), vtx_off);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, draw_id), draw_id);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, index_buf_size), nir_load_var(&b, eff_ibsz_v));
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, first_vertex), vtx_off);
   xfb_store_u32(&b, out_params, offsetof(struct panvk_xfb_draw_params, base_instance), base_inst);

   /* Dispatch at least 1 workgroup (outer_if skips all threads if total_verts == 0) */
   nir_def *wg_x = nir_umax(&b, nir_ushr_imm(&b, nir_iadd_imm(&b, total_verts, 63), 6),
                            nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 0, wg_x);
   xfb_store_u32(&b, out_disp, 4, nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 8, nir_imm_int(&b, 1));

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->xfb.prep_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->xfb.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static const struct panvk_shader_variant *
get_xfb_byte_count_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->xfb.byte_count_shader)))
      return panvk_shader_only_variant(
         container_of(dev->xfb.byte_count_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->xfb.lock);
   if (dev->xfb.byte_count_shader) {
      simple_mtx_unlock(&dev->xfb.lock);
      return panvk_shader_only_variant(
         container_of(dev->xfb.byte_count_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_xfb_byte_count");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0),
                                          .base = 0, .range = 8);
   nir_def *counter_addr = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_byte_count_args, counter_addr));
   nir_def *out_ind = xfb_load_u64(&b, args, offsetof(struct panvk_xfb_byte_count_args, out_indirect_addr));
   nir_def *counter_off = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_byte_count_args, counter_offset));
   nir_def *vtx_stride = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_byte_count_args, vertex_stride));
   nir_def *inst_cnt = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_byte_count_args, instance_count));
   nir_def *first_inst = xfb_load_u32(&b, args, offsetof(struct panvk_xfb_byte_count_args, first_instance));

   nir_def *byte_cnt = xfb_load_u32(&b, counter_addr, 0);
   nir_def *valid = nir_iand(&b, nir_ult(&b, counter_off, byte_cnt),
                             nir_ine_imm(&b, vtx_stride, 0));
   nir_def *diff = nir_isub(&b, byte_cnt, counter_off);
   nir_def *safe_stride = nir_umax(&b, vtx_stride, nir_imm_int(&b, 1));
   nir_def *vtx_cnt = nir_bcsel(&b, valid, nir_udiv(&b, diff, safe_stride),
                                nir_imm_int(&b, 0));

   xfb_store_u32(&b, out_ind, 0, vtx_cnt);
   xfb_store_u32(&b, out_ind, 4, inst_cnt);
   xfb_store_u32(&b, out_ind, 8, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind, 12, first_inst);

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->xfb.byte_count_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->xfb.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static void
dispatch_xfb_internal_cs_ex(struct panvk_cmd_buffer *cmdbuf,
                            const struct panvk_shader_variant *cs,
                            uint64_t args_gpu,
                            uint64_t indirect_disp_gpu)
{
   struct pan_ptr fau = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, cs->fau.total_count * sizeof(uint64_t), sizeof(uint64_t));
   if (!fau.gpu)
      return;

   uint64_t *faus = fau.cpu;
   memset(faus, 0, cs->fau.total_count * sizeof(uint64_t));
   faus[0] = args_gpu;
   if (cs->fau_imm.count)
      memcpy(&faus[cs->fau_imm.start], cs->fau_imm.values,
             cs->fau_imm.count * sizeof(uint64_t));

   struct pan_compute_dim dim = {.x = 1, .y = 1, .z = 1};
   uint64_t tsd = panvk_per_arch(cmd_dispatch_prepare_tls)(
      cmdbuf, cs, &dim, indirect_disp_gpu != 0);
   if (!tsd)
      return;

   if (cs->info.tls_size && tsd != cmdbuf->state.tls.desc.gpu) {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      cs_move64_to(b, cs_scratch_reg64(b, 0), cmdbuf->state.tls.desc.gpu);
      cs_load32_to(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_load64_to(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_move64_to(b, cs_scratch_reg64(b, 0), tsd);
      cs_store32(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_store64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_flush_stores(b);
   }

   struct panvk_shader_desc_state empty_desc = {0};
   struct panvk_dispatch_info info = {
      .barrier = PANVK_CSF_BARRIER_WAIT,
   };
   if (indirect_disp_gpu) {
      info.indirect.buffer_dev_addr = indirect_disp_gpu;
   } else {
      info.direct.wg_count.x = 1;
      info.direct.wg_count.y = 1;
      info.direct.wg_count.z = 1;
   }

   cmdbuf->state.compute.csf_dirty_sets_valid = false;
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   panvk_per_arch(cmd_dispatch_shader)(cmdbuf, cs, &empty_desc, fau.gpu, tsd, &info);

   cmdbuf->state.compute.csf_dirty_sets_valid = false;
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
}

static void
dispatch_xfb_internal_cs(struct panvk_cmd_buffer *cmdbuf,
                         const struct panvk_shader_variant *cs,
                         uint64_t args_gpu)
{
   dispatch_xfb_internal_cs_ex(cmdbuf, cs, args_gpu, 0);
}

static void
xfb_prim_info(enum mesa_prim prim, bool flatshade_first,
              uint32_t *verts_per_prim, uint32_t *topo_mode)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      *verts_per_prim = 1;
      *topo_mode = 0;
      break;
   case MESA_PRIM_LINES:
      *verts_per_prim = 2;
      *topo_mode = 0;
      break;
   case MESA_PRIM_LINE_STRIP:
      *verts_per_prim = 2;
      *topo_mode = 1;
      break;
   case MESA_PRIM_TRIANGLES:
      *verts_per_prim = 3;
      *topo_mode = 0;
      break;
   case MESA_PRIM_TRIANGLE_STRIP:
      *verts_per_prim = 3;
      *topo_mode = flatshade_first ? 2 : 3;
      break;
   case MESA_PRIM_TRIANGLE_FAN:
      *verts_per_prim = 3;
      *topo_mode = flatshade_first ? 4 : 5;
      break;
   case MESA_PRIM_LINES_ADJACENCY:
      *verts_per_prim = 2;
      *topo_mode = 6;
      break;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      *verts_per_prim = 2;
      *topo_mode = 7;
      break;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      *verts_per_prim = 3;
      *topo_mode = 8;
      break;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      *verts_per_prim = 3;
      *topo_mode = flatshade_first ? 9 : 10;
      break;
   default:
      *verts_per_prim = 3;
      *topo_mode = 0;
      break;
   }
}

static void
launch_xfb_draw_one(struct panvk_cmd_buffer *cmdbuf,
                    const struct panvk_draw_info *draw,
                    uint64_t indirect_draw_addr,
                    uint32_t draw_idx,
                    uint64_t vs_res_table)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader *vs_shader = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader_variant *xfb_cs = panvk_shader_xfb_variant(vs_shader);
   if (!xfb_cs && !cmdbuf->state.gfx.xfb_query.ptr[0])
      return;

   const struct panvk_shader_variant *prep_cs = get_xfb_prep_shader(dev);
   if (!prep_cs)
      return;

   bool flatshade_first =
      cmdbuf->vk.dynamic_graphics_state.rs.provoking_vertex !=
      VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
   uint32_t verts_per_prim = 3, topo_mode = 0;
   xfb_prim_info(draw->prim, flatshade_first, &verts_per_prim, &topo_mode);

   struct pan_ptr params_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panvk_xfb_draw_params), 16);
   struct pan_ptr disp_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, 3 * sizeof(uint32_t), 16);
   struct pan_ptr args_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panvk_xfb_prep_args), 16);
   if (!params_mem.gpu || !disp_mem.gpu || !args_mem.gpu)
      return;

   uint64_t expanded_idx_addr = 0;
   uint32_t expanded_max_verts = 0;
   /* TODO: restart expansion only handles non-adjacency topologies (0..5). */
   if (draw->index.index_size && draw->index.restart_enable && topo_mode <= 5) {
      uint32_t max_in = indirect_draw_addr
         ? (uint32_t)MIN2(draw->index.buffer_size / draw->index.index_size, 65536u)
         : draw->vertex.count;
      uint32_t max_prims = u_decomposed_prims_for_vertices(draw->prim, max_in);
      expanded_max_verts = max_prims * verts_per_prim;
      if (expanded_max_verts > 0) {
         struct pan_ptr exp_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, (size_t)expanded_max_verts * sizeof(uint32_t), 16);
         if (!exp_mem.gpu)
            return;
         expanded_idx_addr = exp_mem.gpu;
      }
   }

   struct panvk_xfb_prep_args *args = args_mem.cpu;
   memset(args, 0, sizeof(*args));
   args->counters_gpu = cmdbuf->state.gfx.xfb.counters_gpu;
   for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      args->bound_addrs[i] = cmdbuf->state.gfx.xfb.bufs[i].addr;
      args->bound_sizes[i] = cmdbuf->state.gfx.xfb.bufs[i].size;
      args->strides[i] = vs_shader->xfb.strides[i];
   }
   args->index_buf_addr = draw->index.buffer_dev_addr;
   args->expanded_idx_addr = expanded_idx_addr;
   args->indirect_draw_addr = indirect_draw_addr;
   args->draw_count_addr = draw->indirect.count_buffer_dev_addr;
   args->xfb_query_ptr = cmdbuf->state.gfx.xfb_query.ptr[0];
   args->out_params_addr = params_mem.gpu;
   args->out_dispatch_addr = disp_mem.gpu;
   args->buffers_written = xfb_cs ? vs_shader->xfb.buffers_written : 0;
   args->verts_per_prim = verts_per_prim;
   args->topo_mode = topo_mode;
   args->index_size = draw->index.index_size;
   args->index_buf_size = (uint32_t)MIN2(draw->index.buffer_size, UINT32_MAX);
   args->direct_vertex_count = draw->vertex.count;
   args->direct_instance_count = draw->instance.count;
   args->direct_first_index = draw->index.offset;
   args->direct_vertex_offset = draw->vertex.base;
   args->direct_base_instance = draw->instance.base;
   args->draw_id = indirect_draw_addr ? draw_idx : draw->draw_id;
   args->expanded_max_verts = expanded_max_verts;
   args->is_indexed = draw->index.index_size != 0 ? 1 : 0;

   /* Run 1-thread GPU prep: computes prims_written, updates counters & queries,
    * expands restart indices if needed, writes panvk_xfb_draw_params & grid. */
   dispatch_xfb_internal_cs(cmdbuf, prep_cs, args_mem.gpu);

   if (!xfb_cs)
      return;

   cmdbuf->state.gfx.sysvals.vs.xfb_params = params_mem.gpu;
   struct panvk_shader_desc_state xfb_desc = cmdbuf->state.gfx.vs.desc;
   xfb_desc.res_table = vs_res_table;

   struct panvk_dispatch_info disp_info = {
      .indirect.buffer_dev_addr = disp_mem.gpu,
      .barrier = PANVK_CSF_BARRIER_WAIT,
   };
   launch_gfx_cs(cmdbuf, xfb_cs, &xfb_desc, 0, &disp_info);
}

static void
emit_vt_to_cs_barrier(struct panvk_cmd_buffer *cmdbuf)
{
   /* Compute-emulated VS/XFB/GS/Tess draws run on PANVK_SUBQUEUE_COMPUTE,
    * whereas standard barriers targeting VERTEX_SHADER_BIT / VERTEX_INPUT
    * synchronize PANVK_SUBQUEUE_VERTEX_TILER. Bridge VT -> COMPUTE so prior
    * FRAGMENT/COPY/VT barriers and RO L1 invalidations complete before the
    * compute-emulated vertex stages read resources.
    */
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .dstAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
   };
   const VkDependencyInfo dep = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf), &dep);
}

static void
launch_xfb_draw(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_draw_info *draw)
{
   if (!cmdbuf->state.gfx.xfb.active)
      return;

   emit_vt_to_cs_barrier(cmdbuf);

   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&cmdbuf->state.gfx.vs.desc) *
      pan_size(RESOURCE);

   if (draw->indirect.buffer_dev_addr) {
      for (uint32_t d = 0; d < draw->indirect.draw_count; d++) {
         uint64_t srt = cmdbuf->state.gfx.vs.desc.res_table;
         if (cmdbuf->state.gfx.vs.desc_repeat_count)
            srt += (uint64_t)d * vs_res_table_size;
         launch_xfb_draw_one(
            cmdbuf, draw,
            draw->indirect.buffer_dev_addr + (uint64_t)d * draw->indirect.stride,
            d, srt);
      }
   } else {
      launch_xfb_draw_one(cmdbuf, draw, 0, draw->draw_id,
                          cmdbuf->state.gfx.vs.desc.res_table);
   }
}

struct panvk_poly_tri_extract_args {
   uint64_t index_buf_addr;      /* 0 */
   uint64_t indirect_draw_addr;  /* 8 */
   uint64_t draw_count_addr;     /* 16 */
   uint64_t out_idx_addr;        /* 24 */
   uint64_t out_indirect_addr;   /* 32 */
   uint64_t out_pos_params_addr; /* 40 */
   uint64_t out_pos_buf_addr;    /* 48 */
   uint64_t out_cull_buf_addr;   /* 56 */
   uint64_t out_vp_buf_addr;     /* 64 */
   uint64_t out_dispatch_addr;   /* 72 */
   uint64_t out_cull_meta_addr;  /* 80 */
   uint32_t topo;                /* 88: 0=TRI,1=TSTRIP,2=TFAN,3=PTS,4=LINES,5=LSTRIP */
   uint32_t mode;                /* 92: 0=POINT, 1=LINE, 2=EXTRACT_FOR_CULL */
   uint32_t index_size;          /* 96: 0=direct, 1/2/4=indexed */
   uint32_t index_buf_size;      /* 100 */
   uint32_t restart_enable;      /* 104 */
   uint32_t direct_vtx_count;    /* 108 */
   uint32_t direct_inst_count;   /* 112 */
   uint32_t direct_first_index;  /* 116 */
   int32_t direct_vtx_offset;    /* 120 */
   int32_t direct_first_inst;    /* 124 */
   uint32_t draw_id;             /* 128 */
   uint32_t max_prims;           /* 132 */
   uint32_t inst_override;       /* 136 */
   uint32_t flatshade_first;     /* 140 */
};

struct panvk_poly_cull_emit_args {
   uint64_t tri_idx_addr;      /* 0 */
   uint64_t pos_buf_addr;      /* 8 */
   uint64_t cull_buf_addr;     /* 16 */
   uint64_t vp_buf_addr;       /* 24 */
   uint64_t cull_meta_addr;    /* 32 */
   uint64_t out_ib_addr;       /* 40 */
   uint64_t out_indirect_addr; /* 48 */
   uint32_t is_line;           /* 56 */
   uint32_t front_cw;          /* 60 */
   uint32_t cull_front;        /* 64 */
   uint32_t cull_back;         /* 68 */
   uint32_t vp_flip_sign;      /* 72 */
   uint32_t inst_offset;       /* 76 */
   uint32_t verts_per_prim;    /* 80 */
   uint32_t cull_dist_count;   /* 84 */
   uint32_t do_face_cull;      /* 88 */
   uint32_t filter_vp_enable;  /* 92 */
   uint32_t target_vp_idx;     /* 96 */
   uint32_t vp_count;          /* 100 */
   uint32_t provoking_last;    /* 104 */
   uint32_t _pad;              /* 108 */
};

static void
poly_emit_tri_indices(nir_builder *b, nir_def *out_idx_addr, nir_def *mode,
                      nir_def *max_tris, nir_variable *tri_cnt_v,
                      nir_def *t0, nir_def *t1, nir_def *t2)
{
   nir_def *tc = nir_load_var(b, tri_cnt_v);
   nir_push_if(b, nir_ult(b, tc, max_tris));
   {
      nir_push_if(b, nir_ieq_imm(b, mode, 1));
      {
         nir_def *base = nir_iadd(b, out_idx_addr,
                                  nir_u2u64(b, nir_imul_imm(b, tc, 24)));
         xfb_store_u32(b, base, 0, t0);
         xfb_store_u32(b, base, 4, t1);
         xfb_store_u32(b, base, 8, t1);
         xfb_store_u32(b, base, 12, t2);
         xfb_store_u32(b, base, 16, t2);
         xfb_store_u32(b, base, 20, t0);
      }
      nir_push_else(b, NULL);
      {
         nir_def *base = nir_iadd(b, out_idx_addr,
                                  nir_u2u64(b, nir_imul_imm(b, tc, 12)));
         xfb_store_u32(b, base, 0, t0);
         xfb_store_u32(b, base, 4, t1);
         xfb_store_u32(b, base, 8, t2);
      }
      nir_pop_if(b, NULL);
      nir_store_var(b, tri_cnt_v, nir_iadd_imm(b, tc, 1), 1);
   }
   nir_pop_if(b, NULL);
}

static const struct panvk_shader_variant *
get_poly_tri_extract_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->poly.tri_extract_shader)))
      return panvk_shader_only_variant(
         container_of(dev->poly.tri_extract_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->poly.lock);
   if (dev->poly.tri_extract_shader) {
      simple_mtx_unlock(&dev->poly.lock);
      return panvk_shader_only_variant(
         container_of(dev->poly.tri_extract_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_poly_tri_extract");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0),
                                          .base = 0, .range = 8);
   nir_def *ib_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, index_buf_addr));
   nir_def *ind_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, indirect_draw_addr));
   nir_def *dc_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, draw_count_addr));
   nir_def *out_idx = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_idx_addr));
   nir_def *out_ind = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_indirect_addr));
   nir_def *out_pos_p = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_pos_params_addr));
   nir_def *out_pos_b = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_pos_buf_addr));
   nir_def *out_cull_b = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_cull_buf_addr));
   nir_def *out_vp_b = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_vp_buf_addr));
   nir_def *out_disp = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_dispatch_addr));
   nir_def *out_meta = xfb_load_u64(&b, args, offsetof(struct panvk_poly_tri_extract_args, out_cull_meta_addr));

   nir_def *topo = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, topo));
   nir_def *mode = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, mode));
   nir_def *idx_size = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, index_size));
   nir_def *ib_size = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, index_buf_size));
   nir_def *restart_en = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, restart_enable));
   nir_def *d_vcnt = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, direct_vtx_count));
   nir_def *d_icnt = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, direct_inst_count));
   nir_def *d_fidx = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, direct_first_index));
   nir_def *d_voff = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, direct_vtx_offset));
   nir_def *d_finst = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, direct_first_inst));
   nir_def *draw_id = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, draw_id));
   nir_def *max_tris = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, max_prims));
   nir_def *inst_ov = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, inst_override));
   nir_def *flat_first = xfb_load_u32(&b, args, offsetof(struct panvk_poly_tri_extract_args, flatshade_first));

   nir_variable *vcnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "vcnt");
   nir_variable *icnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "icnt");
   nir_variable *fidx_v = nir_local_variable_create(b.impl, glsl_uint_type(), "fidx");
   nir_variable *voff_v = nir_local_variable_create(b.impl, glsl_uint_type(), "voff");
   nir_variable *finst_v = nir_local_variable_create(b.impl, glsl_uint_type(), "finst");

   nir_store_var(&b, vcnt_v, d_vcnt, 1);
   nir_store_var(&b, icnt_v, d_icnt, 1);
   nir_store_var(&b, fidx_v, d_fidx, 1);
   nir_store_var(&b, voff_v, d_voff, 1);
   nir_store_var(&b, finst_v, d_finst, 1);

   nir_push_if(&b, nir_ine_imm(&b, ind_addr, 0));
   {
      nir_def *active = nir_imm_true(&b);
      nir_variable *act_v = nir_local_variable_create(b.impl, glsl_bool_type(), "act");
      nir_store_var(&b, act_v, active, 1);
      nir_push_if(&b, nir_ine_imm(&b, dc_addr, 0));
      {
         nir_def *dc = xfb_load_u32(&b, dc_addr, 0);
         nir_store_var(&b, act_v, nir_ult(&b, draw_id, dc), 1);
      }
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_load_var(&b, act_v));
      {
         nir_store_var(&b, vcnt_v, xfb_load_u32(&b, ind_addr, 0), 1);
         nir_store_var(&b, icnt_v, xfb_load_u32(&b, ind_addr, 4), 1);
         nir_push_if(&b, nir_ine_imm(&b, idx_size, 0));
         {
            nir_store_var(&b, fidx_v, xfb_load_u32(&b, ind_addr, 8), 1);
            nir_store_var(&b, voff_v, xfb_load_u32(&b, ind_addr, 12), 1);
            nir_store_var(&b, finst_v, xfb_load_u32(&b, ind_addr, 16), 1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, fidx_v, nir_imm_int(&b, 0), 1);
            nir_store_var(&b, voff_v, xfb_load_u32(&b, ind_addr, 8), 1);
            nir_store_var(&b, finst_v, xfb_load_u32(&b, ind_addr, 12), 1);
         }
         nir_pop_if(&b, NULL);
      }
      nir_push_else(&b, NULL);
      {
         nir_store_var(&b, vcnt_v, nir_imm_int(&b, 0), 1);
         nir_store_var(&b, icnt_v, nir_imm_int(&b, 0), 1);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   nir_def *vcnt = nir_load_var(&b, vcnt_v);
   nir_def *icnt = nir_load_var(&b, icnt_v);
   nir_def *fidx = nir_load_var(&b, fidx_v);
   nir_def *voff = nir_load_var(&b, voff_v);
   nir_def *finst = nir_load_var(&b, finst_v);

   nir_def *vpp = nir_bcsel(
      &b, nir_ieq_imm(&b, topo, 3), nir_imm_int(&b, 1),
      nir_bcsel(&b, nir_uge_imm(&b, topo, 4), nir_imm_int(&b, 2),
                nir_imm_int(&b, 3)));

   nir_variable *tri_cnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "tri_cnt");
   nir_store_var(&b, tri_cnt_v, nir_imm_int(&b, 0), 1);

   nir_push_if(&b, nir_iand(&b, nir_ine_imm(&b, icnt, 0),
                            nir_uge(&b, vcnt, vpp)));
   {
      nir_def *restart_val = nir_bcsel(
         &b, nir_ieq_imm(&b, idx_size, 4), nir_imm_int(&b, 0xFFFFFFFFu),
         nir_bcsel(&b, nir_ieq_imm(&b, idx_size, 2), nir_imm_int(&b, 0xFFFFu),
                   nir_imm_int(&b, 0xFFu)));

      nir_variable *i_v = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
      nir_variable *lcnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "lcnt");
      nir_variable *va_v = nir_local_variable_create(b.impl, glsl_uint_type(), "va");
      nir_variable *vb_v = nir_local_variable_create(b.impl, glsl_uint_type(), "vb");
      nir_store_var(&b, i_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, lcnt_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, va_v, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, vb_v, nir_imm_int(&b, 0), 1);

      nir_loop *loop = nir_push_loop(&b);
      {
         nir_def *i = nir_load_var(&b, i_v);
         nir_push_if(&b, nir_uge(&b, i, vcnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_variable *cur_v = nir_local_variable_create(b.impl, glsl_uint_type(), "cur");
         nir_variable *is_rst_v = nir_local_variable_create(b.impl, glsl_bool_type(), "is_rst");
         nir_store_var(&b, is_rst_v, nir_imm_false(&b), 1);

         nir_push_if(&b, nir_ine_imm(&b, idx_size, 0));
         {
            nir_def *boff = nir_imul(&b, nir_iadd(&b, fidx, i), idx_size);
            nir_variable *loaded_v = nir_local_variable_create(b.impl, glsl_uint_type(), "ld");
            nir_store_var(&b, loaded_v, nir_imm_int(&b, 0), 1);
            nir_push_if(&b, nir_ult(&b, boff, ib_size));
            {
               nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, boff));
               nir_push_if(&b, nir_ieq_imm(&b, idx_size, 4));
               {
                  nir_store_var(&b, loaded_v,
                                nir_load_global(&b, 1, 32, ptr, .align_mul = 4), 1);
               }
               nir_push_else(&b, NULL);
               {
                  nir_push_if(&b, nir_ieq_imm(&b, idx_size, 2));
                  {
                     nir_store_var(&b, loaded_v,
                                   nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2)), 1);
                  }
                  nir_push_else(&b, NULL);
                  {
                     nir_store_var(&b, loaded_v,
                                   nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1)), 1);
                  }
                  nir_pop_if(&b, NULL);
               }
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);

            nir_def *val = nir_load_var(&b, loaded_v);
            nir_store_var(&b, cur_v, val, 1);
            nir_store_var(&b, is_rst_v,
                          nir_iand(&b, nir_ine_imm(&b, restart_en, 0),
                                   nir_ieq(&b, val, restart_val)), 1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, cur_v, i, 1);
         }
         nir_pop_if(&b, NULL);

         nir_push_if(&b, nir_load_var(&b, is_rst_v));
         {
            nir_store_var(&b, lcnt_v, nir_imm_int(&b, 0), 1);
         }
         nir_push_else(&b, NULL);
         {
            nir_def *cur = nir_load_var(&b, cur_v);
            nir_def *lc = nir_load_var(&b, lcnt_v);

            nir_push_if(&b, nir_ieq_imm(&b, topo, 0));
            {
               /* TRIANGLES */
               nir_def *rem = nir_umod_imm(&b, lc, 3);
               nir_push_if(&b, nir_ieq_imm(&b, rem, 0));
               {
                  nir_store_var(&b, va_v, cur, 1);
               }
               nir_push_else(&b, NULL);
               {
                  nir_push_if(&b, nir_ieq_imm(&b, rem, 1));
                  {
                     nir_store_var(&b, vb_v, cur, 1);
                  }
                  nir_push_else(&b, NULL);
                  {
                     poly_emit_tri_indices(&b, out_idx, mode, max_tris,
                                           tri_cnt_v, nir_load_var(&b, va_v),
                                           nir_load_var(&b, vb_v), cur);
                  }
                  nir_pop_if(&b, NULL);
               }
               nir_pop_if(&b, NULL);
            }
            nir_push_else(&b, NULL);
            {
               nir_push_if(&b, nir_ieq_imm(&b, topo, 1));
               {
                  /* TRIANGLE_STRIP */
                  nir_push_if(&b, nir_ieq_imm(&b, lc, 0));
                  {
                     nir_store_var(&b, va_v, cur, 1);
                  }
                  nir_push_else(&b, NULL);
                  {
                     nir_push_if(&b, nir_ieq_imm(&b, lc, 1));
                     {
                        nir_store_var(&b, vb_v, cur, 1);
                     }
                     nir_push_else(&b, NULL);
                     {
                        nir_def *va = nir_load_var(&b, va_v);
                        nir_def *vb = nir_load_var(&b, vb_v);
                        nir_def *odd = nir_ine_imm(&b, nir_iand_imm(&b, nir_isub(&b, lc, nir_imm_int(&b, 2)), 1), 0);
                        nir_def *ff = nir_ine_imm(&b, flat_first, 0);
                        nir_def *o0 = nir_bcsel(&b, ff, va, vb);
                        nir_def *o1 = nir_bcsel(&b, ff, cur, va);
                        nir_def *o2 = nir_bcsel(&b, ff, vb, cur);
                        nir_def *t0 = nir_bcsel(&b, odd, o0, va);
                        nir_def *t1 = nir_bcsel(&b, odd, o1, vb);
                        nir_def *t2 = nir_bcsel(&b, odd, o2, cur);
                        poly_emit_tri_indices(&b, out_idx, mode, max_tris,
                                              tri_cnt_v, t0, t1, t2);
                        nir_store_var(&b, va_v, vb, 1);
                        nir_store_var(&b, vb_v, cur, 1);
                     }
                     nir_pop_if(&b, NULL);
                  }
                  nir_pop_if(&b, NULL);
               }
               nir_push_else(&b, NULL);
               {
                  nir_push_if(&b, nir_ieq_imm(&b, topo, 2));
                  {
                     /* TRIANGLE_FAN */
                     nir_push_if(&b, nir_ieq_imm(&b, lc, 0));
                     {
                        nir_store_var(&b, va_v, cur, 1);
                     }
                     nir_push_else(&b, NULL);
                     {
                        nir_push_if(&b, nir_ieq_imm(&b, lc, 1));
                        {
                           nir_store_var(&b, vb_v, cur, 1);
                        }
                        nir_push_else(&b, NULL);
                        {
                           nir_def *va = nir_load_var(&b, va_v);
                           nir_def *vb = nir_load_var(&b, vb_v);
                           nir_def *ff = nir_ine_imm(&b, flat_first, 0);
                           nir_def *t0 = nir_bcsel(&b, ff, vb, va);
                           nir_def *t1 = nir_bcsel(&b, ff, cur, vb);
                           nir_def *t2 = nir_bcsel(&b, ff, va, cur);
                           poly_emit_tri_indices(&b, out_idx, mode, max_tris,
                                                 tri_cnt_v, t0, t1, t2);
                           nir_store_var(&b, vb_v, cur, 1);
                        }
                        nir_pop_if(&b, NULL);
                     }
                     nir_pop_if(&b, NULL);
                  }
                  nir_push_else(&b, NULL);
                  {
                     nir_push_if(&b, nir_ieq_imm(&b, topo, 3));
                     {
                        /* POINTS */
                        nir_def *pc = nir_load_var(&b, tri_cnt_v);
                        nir_push_if(&b, nir_ult(&b, pc, max_tris));
                        {
                           nir_def *dst = nir_iadd(&b, out_idx,
                                                   nir_u2u64(&b, nir_imul_imm(&b, pc, 4)));
                           xfb_store_u32(&b, dst, 0, cur);
                           nir_store_var(&b, tri_cnt_v, nir_iadd_imm(&b, pc, 1), 1);
                        }
                        nir_pop_if(&b, NULL);
                     }
                     nir_push_else(&b, NULL);
                     {
                        nir_push_if(&b, nir_ieq_imm(&b, topo, 4));
                        {
                           /* LINES */
                           nir_push_if(&b, nir_ieq_imm(&b, nir_iand_imm(&b, lc, 1), 0));
                           {
                              nir_store_var(&b, va_v, cur, 1);
                           }
                           nir_push_else(&b, NULL);
                           {
                              nir_def *pc = nir_load_var(&b, tri_cnt_v);
                              nir_push_if(&b, nir_ult(&b, pc, max_tris));
                              {
                                 nir_def *dst = nir_iadd(&b, out_idx,
                                                         nir_u2u64(&b, nir_imul_imm(&b, pc, 8)));
                                 xfb_store_u32(&b, dst, 0, nir_load_var(&b, va_v));
                                 xfb_store_u32(&b, dst, 4, cur);
                                 nir_store_var(&b, tri_cnt_v, nir_iadd_imm(&b, pc, 1), 1);
                              }
                              nir_pop_if(&b, NULL);
                           }
                           nir_pop_if(&b, NULL);
                        }
                        nir_push_else(&b, NULL);
                        {
                           /* LINE_STRIP */
                           nir_push_if(&b, nir_ieq_imm(&b, lc, 0));
                           {
                              nir_store_var(&b, va_v, cur, 1);
                           }
                           nir_push_else(&b, NULL);
                           {
                              nir_def *pc = nir_load_var(&b, tri_cnt_v);
                              nir_push_if(&b, nir_ult(&b, pc, max_tris));
                              {
                                 nir_def *dst = nir_iadd(&b, out_idx,
                                                         nir_u2u64(&b, nir_imul_imm(&b, pc, 8)));
                                 xfb_store_u32(&b, dst, 0, nir_load_var(&b, va_v));
                                 xfb_store_u32(&b, dst, 4, cur);
                                 nir_store_var(&b, tri_cnt_v, nir_iadd_imm(&b, pc, 1), 1);
                              }
                              nir_pop_if(&b, NULL);
                              nir_store_var(&b, va_v, cur, 1);
                           }
                           nir_pop_if(&b, NULL);
                        }
                        nir_pop_if(&b, NULL);
                     }
                     nir_pop_if(&b, NULL);
                  }
                  nir_pop_if(&b, NULL);
               }
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);

            nir_store_var(&b, lcnt_v, nir_iadd_imm(&b, lc, 1), 1);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, i_v, nir_iadd_imm(&b, i, 1), 1);
      }
      nir_pop_loop(&b, loop);
   }
   nir_pop_if(&b, NULL);

   nir_def *tri_cnt = nir_load_var(&b, tri_cnt_v);

   nir_push_if(&b, nir_ieq_imm(&b, mode, 2));
   {
      /* EXTRACT_FOR_CULL: populate poly_pos_params, dispatch grid, cull_meta */
      nir_def *total_verts = nir_imul(&b, tri_cnt, vpp);
      xfb_store_u64(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, src_tri_idx_addr), out_idx);
      xfb_store_u64(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, out_pos_addr), out_pos_b);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, total_verts), total_verts);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, vertex_offset), voff);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, first_vertex), voff);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, instance_id), inst_ov);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, base_instance), finst);
      xfb_store_u32(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, draw_id), draw_id);
      xfb_store_u64(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, out_cull_addr), out_cull_b);
      xfb_store_u64(&b, out_pos_p, offsetof(struct panvk_poly_pos_params, out_vp_idx_addr), out_vp_b);

      nir_def *wg_x = nir_umax(&b, nir_ushr_imm(&b, nir_iadd_imm(&b, total_verts, 63), 6),
                               nir_imm_int(&b, 1));
      xfb_store_u32(&b, out_disp, 0, wg_x);
      xfb_store_u32(&b, out_disp, 4, nir_imm_int(&b, 1));
      xfb_store_u32(&b, out_disp, 8, nir_imm_int(&b, 1));

      xfb_store_u32(&b, out_meta, 0, tri_cnt);
      xfb_store_u32(&b, out_meta, 4, icnt);
      xfb_store_u32(&b, out_meta, 8, voff);
      xfb_store_u32(&b, out_meta, 12, finst);
   }
   nir_push_else(&b, NULL);
   {
      /* NO_CULL_POINT (0) or NO_CULL_LINE (1) */
      nir_def *mult = nir_bcsel(&b, nir_ieq_imm(&b, mode, 1),
                                nir_imm_int(&b, 6), nir_imm_int(&b, 3));
      nir_def *out_icnt = nir_imul(&b, tri_cnt, mult);
      xfb_store_u32(&b, out_ind, 0, out_icnt);
      xfb_store_u32(&b, out_ind, 4, icnt);
      xfb_store_u32(&b, out_ind, 8, nir_imm_int(&b, 0));
      xfb_store_u32(&b, out_ind, 12, voff);
      xfb_store_u32(&b, out_ind, 16, finst);
   }
   nir_pop_if(&b, NULL);

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->poly.tri_extract_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->poly.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static const struct panvk_shader_variant *
get_poly_cull_emit_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->poly.cull_emit_shader)))
      return panvk_shader_only_variant(
         container_of(dev->poly.cull_emit_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->poly.lock);
   if (dev->poly.cull_emit_shader) {
      simple_mtx_unlock(&dev->poly.lock);
      return panvk_shader_only_variant(
         container_of(dev->poly.cull_emit_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_poly_cull_emit");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0),
                                          .base = 0, .range = 8);
   nir_def *tri_idx_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, tri_idx_addr));
   nir_def *pos_buf_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, pos_buf_addr));
   nir_def *cull_buf_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, cull_buf_addr));
   nir_def *vp_buf_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, vp_buf_addr));
   nir_def *meta_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, cull_meta_addr));
   nir_def *out_ib_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, out_ib_addr));
   nir_def *out_ind_addr = xfb_load_u64(&b, args, offsetof(struct panvk_poly_cull_emit_args, out_indirect_addr));

   nir_def *is_line = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, is_line));
   nir_def *front_cw = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, front_cw));
   nir_def *cull_front = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, cull_front));
   nir_def *cull_back = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, cull_back));
   nir_def *vp_flip = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, vp_flip_sign));
   nir_def *inst_off = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, inst_offset));
   nir_def *vpp = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, verts_per_prim));
   nir_def *cull_dcnt = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, cull_dist_count));
   nir_def *do_fcull = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, do_face_cull));
   nir_def *flt_vp = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, filter_vp_enable));
   nir_def *tgt_vp = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, target_vp_idx));
   nir_def *vp_cnt = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, vp_count));
   nir_def *prov_last = xfb_load_u32(&b, args, offsetof(struct panvk_poly_cull_emit_args, provoking_last));

   nir_def *tri_cnt = xfb_load_u32(&b, meta_addr, 0);
   nir_def *inst_cnt = xfb_load_u32(&b, meta_addr, 4);
   nir_def *vtx_off = xfb_load_u32(&b, meta_addr, 8);
   nir_def *first_inst = xfb_load_u32(&b, meta_addr, 12);

   nir_def *inst_active = nir_ult(&b, inst_off, inst_cnt);
   nir_def *eff_tri_cnt = nir_bcsel(&b, inst_active, tri_cnt, nir_imm_int(&b, 0));

   nir_variable *t_v = nir_local_variable_create(b.impl, glsl_uint_type(), "t");
   nir_variable *out_cnt_v = nir_local_variable_create(b.impl, glsl_uint_type(), "out_cnt");
   nir_store_var(&b, t_v, nir_imm_int(&b, 0), 1);
   nir_store_var(&b, out_cnt_v, nir_imm_int(&b, 0), 1);

   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *t = nir_load_var(&b, t_v);
      nir_push_if(&b, nir_uge(&b, t, eff_tri_cnt));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *zero_f = nir_imm_float(&b, 0.0f);
      nir_variable *culled_v = nir_local_variable_create(b.impl, glsl_bool_type(), "culled");
      nir_store_var(&b, culled_v, nir_imm_false(&b), 1);

      /* Viewport index filter: read provoking vertex's gl_ViewportIndex */
      nir_push_if(&b, nir_ine_imm(&b, flt_vp, 0));
      {
         nir_def *prov_c = nir_bcsel(&b, nir_ine_imm(&b, prov_last, 0),
                                     nir_isub(&b, vpp, nir_imm_int(&b, 1)),
                                     nir_imm_int(&b, 0));
         nir_def *vp_vidx = nir_iadd(&b, nir_imul(&b, t, vpp), prov_c);
         nir_def *raw_vp = xfb_load_u32(&b, nir_iadd(&b, vp_buf_addr,
                                                     nir_u2u64(&b, nir_imul_imm(&b, vp_vidx, 4))), 0);
         nir_def *eff_vp = nir_bcsel(&b, nir_ult(&b, raw_vp, vp_cnt),
                                     raw_vp, nir_imm_int(&b, 0));
         nir_store_var(&b, culled_v, nir_ine(&b, eff_vp, tgt_vp), 1);
      }
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_iand(&b, nir_inot(&b, nir_load_var(&b, culled_v)),
                               nir_ine_imm(&b, do_fcull, 0)));
      {
         nir_def *p_base = nir_iadd(&b, pos_buf_addr,
                                    nir_u2u64(&b, nir_imul_imm(&b, t, 3 * 16)));
         nir_def *p0 = nir_load_global(&b, 4, 32, p_base, .align_mul = 16);
         nir_def *p1 = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, p_base, 16), .align_mul = 16);
         nir_def *p2 = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, p_base, 32), .align_mul = 16);

         nir_def *x0 = nir_channel(&b, p0, 0), *y0 = nir_channel(&b, p0, 1), *w0 = nir_channel(&b, p0, 3);
         nir_def *x1 = nir_channel(&b, p1, 0), *y1 = nir_channel(&b, p1, 1), *w1 = nir_channel(&b, p1, 3);
         nir_def *x2 = nir_channel(&b, p2, 0), *y2 = nir_channel(&b, p2, 1), *w2 = nir_channel(&b, p2, 3);

         /* Homogeneous signed area determinant D = det([x0 x1 x2; y0 y1 y2; w0 w1 w2]) */
         nir_def *m0 = nir_fsub(&b, nir_fmul(&b, y1, w2), nir_fmul(&b, y2, w1));
         nir_def *m1 = nir_fsub(&b, nir_fmul(&b, y0, w2), nir_fmul(&b, y2, w0));
         nir_def *m2 = nir_fsub(&b, nir_fmul(&b, y0, w1), nir_fmul(&b, y1, w0));
         nir_def *det = nir_fadd(&b, nir_fsub(&b, nir_fmul(&b, x0, m0), nir_fmul(&b, x1, m1)),
                                 nir_fmul(&b, x2, m2));
         nir_def *area = nir_bcsel(&b, nir_ine_imm(&b, vp_flip, 0), nir_fneg(&b, det), det);

         nir_def *all_behind = nir_iand(&b, nir_iand(&b, nir_fge(&b, zero_f, w0),
                                                     nir_fge(&b, zero_f, w1)),
                                        nir_fge(&b, zero_f, w2));

         nir_def *cw = nir_ine_imm(&b, front_cw, 0);
         nir_def *is_front = nir_bcsel(&b, cw, nir_flt(&b, zero_f, area),
                                       nir_flt(&b, area, zero_f));
         nir_def *is_back = nir_bcsel(&b, cw, nir_fge(&b, zero_f, area),
                                      nir_fge(&b, area, zero_f));

         nir_def *fc = nir_ior(
            &b, all_behind,
            nir_ior(&b, nir_iand(&b, nir_ine_imm(&b, cull_front, 0), is_front),
                    nir_iand(&b, nir_ine_imm(&b, cull_back, 0), is_back)));
         nir_store_var(&b, culled_v, fc, 1);
      }
      nir_pop_if(&b, NULL);

      /* Per-primitive gl_CullDistance test: cull if ANY plane k in [0..cull_dcnt)
       * has gl_CullDistance[k] < 0.0 for ALL vertices of the primitive. */
      nir_push_if(&b, nir_iand(&b, nir_inot(&b, nir_load_var(&b, culled_v)),
                               nir_ine_imm(&b, cull_dcnt, 0)));
      {
         nir_def *c_prim_base = nir_iadd(
            &b, cull_buf_addr,
            nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, t, vpp), 32)));
         nir_variable *k_v = nir_local_variable_create(b.impl, glsl_uint_type(), "k");
         nir_store_var(&b, k_v, nir_imm_int(&b, 0), 1);

         nir_loop *kloop = nir_push_loop(&b);
         {
            nir_def *k = nir_load_var(&b, k_v);
            nir_push_if(&b, nir_uge(&b, k, cull_dcnt));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_variable *all_neg_v = nir_local_variable_create(b.impl, glsl_bool_type(), "all_neg");
            nir_store_var(&b, all_neg_v, nir_imm_true(&b), 1);
            nir_variable *vv = nir_local_variable_create(b.impl, glsl_uint_type(), "v");
            nir_store_var(&b, vv, nir_imm_int(&b, 0), 1);

            nir_loop *vloop = nir_push_loop(&b);
            {
               nir_def *v = nir_load_var(&b, vv);
               nir_push_if(&b, nir_uge(&b, v, vpp));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_def *off = nir_iadd(&b, nir_imul_imm(&b, v, 32),
                                       nir_imul_imm(&b, k, 4));
               nir_def *cval = nir_load_global(
                  &b, 1, 32, nir_iadd(&b, c_prim_base, nir_u2u64(&b, off)),
                  .align_mul = 4);
               nir_store_var(&b, all_neg_v,
                             nir_iand(&b, nir_load_var(&b, all_neg_v),
                                      nir_flt(&b, cval, zero_f)), 1);
               nir_store_var(&b, vv, nir_iadd_imm(&b, v, 1), 1);
            }
            nir_pop_loop(&b, vloop);

            nir_push_if(&b, nir_load_var(&b, all_neg_v));
            {
               nir_store_var(&b, culled_v, nir_imm_true(&b), 1);
               nir_jump(&b, nir_jump_break);
            }
            nir_pop_if(&b, NULL);

            nir_store_var(&b, k_v, nir_iadd_imm(&b, k, 1), 1);
         }
         nir_pop_loop(&b, kloop);
      }
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_inot(&b, nir_load_var(&b, culled_v)));
      {
         nir_def *i_base = nir_iadd(
            &b, tri_idx_addr,
            nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, t, vpp), 4)));
         nir_def *oc = nir_load_var(&b, out_cnt_v);
         nir_def *dst = nir_iadd(&b, out_ib_addr,
                                 nir_u2u64(&b, nir_imul_imm(&b, oc, 4)));

         nir_push_if(&b, nir_ieq_imm(&b, vpp, 1));
         {
            xfb_store_u32(&b, dst, 0, xfb_load_u32(&b, i_base, 0));
            nir_store_var(&b, out_cnt_v, nir_iadd_imm(&b, oc, 1), 1);
         }
         nir_push_else(&b, NULL);
         {
            nir_push_if(&b, nir_ieq_imm(&b, vpp, 2));
            {
               xfb_store_u32(&b, dst, 0, xfb_load_u32(&b, i_base, 0));
               xfb_store_u32(&b, dst, 4, xfb_load_u32(&b, i_base, 4));
               nir_store_var(&b, out_cnt_v, nir_iadd_imm(&b, oc, 2), 1);
            }
            nir_push_else(&b, NULL);
            {
               nir_def *v0 = xfb_load_u32(&b, i_base, 0);
               nir_def *v1 = xfb_load_u32(&b, i_base, 4);
               nir_def *v2 = xfb_load_u32(&b, i_base, 8);
               nir_push_if(&b, nir_ine_imm(&b, is_line, 0));
               {
                  xfb_store_u32(&b, dst, 0, v0);
                  xfb_store_u32(&b, dst, 4, v1);
                  xfb_store_u32(&b, dst, 8, v1);
                  xfb_store_u32(&b, dst, 12, v2);
                  xfb_store_u32(&b, dst, 16, v2);
                  xfb_store_u32(&b, dst, 20, v0);
                  nir_store_var(&b, out_cnt_v, nir_iadd_imm(&b, oc, 6), 1);
               }
               nir_push_else(&b, NULL);
               {
                  xfb_store_u32(&b, dst, 0, v0);
                  xfb_store_u32(&b, dst, 4, v1);
                  xfb_store_u32(&b, dst, 8, v2);
                  nir_store_var(&b, out_cnt_v, nir_iadd_imm(&b, oc, 3), 1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);
      }
      nir_pop_if(&b, NULL);

      nir_store_var(&b, t_v, nir_iadd_imm(&b, t, 1), 1);
   }
   nir_pop_loop(&b, loop);

   nir_def *final_icnt = nir_load_var(&b, out_cnt_v);
   nir_def *emit_inst = nir_bcsel(&b, inst_active, nir_imm_int(&b, 1), nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind_addr, 0, final_icnt);
   xfb_store_u32(&b, out_ind_addr, 4, emit_inst);
   xfb_store_u32(&b, out_ind_addr, 8, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind_addr, 12, vtx_off);
   xfb_store_u32(&b, out_ind_addr, 16, nir_iadd(&b, first_inst, inst_off));

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->poly.cull_emit_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->poly.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static void
poly_emit_cs_barrier(struct panvk_cmd_buffer *cmdbuf,
                     VkPipelineStageFlags2 dst_stage,
                     VkAccessFlags2 dst_access)
{
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
      .dstStageMask = dst_stage,
      .dstAccessMask = dst_access,
   };
   const VkDependencyInfo dep = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf), &dep);
}

static void
patch_vs_attribs(struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_draw_info *draw);

static void
launch_indirect_draw(struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw);

static void
launch_non_solid_poly_draw_one(struct panvk_cmd_buffer *cmdbuf,
                               const struct panvk_draw_info *draw,
                               uint64_t indirect_draw_addr,
                               uint32_t draw_idx,
                               struct panvk_shader_desc_state orig_vs_desc,
                               bool non_solid_tri,
                               bool has_cull_dist,
                               bool has_multi_vp)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs = &dyns->rs;

   if (non_solid_tri && rs->cull_mode == VK_CULL_MODE_FRONT_AND_BACK)
      return;

   const struct panvk_shader_variant *extract_cs =
      get_poly_tri_extract_shader(dev);
   if (!extract_cs)
      return;

   const bool is_line = non_solid_tri && rs->polygon_mode == VK_POLYGON_MODE_LINE;
   const bool do_face_cull = non_solid_tri && rs->cull_mode != VK_CULL_MODE_NONE;
   const bool need_eval_cs = do_face_cull || has_cull_dist || has_multi_vp;
   const bool flatshade_first =
      rs->provoking_vertex != VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;

   uint32_t topo = 0, vpp = 3;
   switch (draw->prim) {
   case MESA_PRIM_POINTS:
      topo = 3;
      vpp = 1;
      break;
   case MESA_PRIM_LINES:
      topo = 4;
      vpp = 2;
      break;
   case MESA_PRIM_LINE_STRIP:
      topo = 5;
      vpp = 2;
      break;
   case MESA_PRIM_TRIANGLE_STRIP:
      topo = 1;
      vpp = 3;
      break;
   case MESA_PRIM_TRIANGLE_FAN:
      topo = 2;
      vpp = 3;
      break;
   default:
      topo = 0;
      vpp = 3;
      break;
   }

   uint32_t max_in = indirect_draw_addr
      ? (draw->index.index_size
            ? (uint32_t)MIN2(draw->index.buffer_size / draw->index.index_size, 65536u)
            : 65536u)
      : draw->vertex.count;
   uint32_t max_prims = u_decomposed_prims_for_vertices(draw->prim, max_in);
   if (max_prims == 0)
      return;

   enum mesa_prim out_prim =
      non_solid_tri ? (is_line ? MESA_PRIM_LINES : MESA_PRIM_POINTS)
                    : u_reduced_prim(draw->prim);
   uint32_t out_indices_per_prim = is_line ? 6 : vpp;
   size_t out_ib_bytes = (size_t)max_prims * out_indices_per_prim * sizeof(uint32_t);
   uint32_t orig_draw_id = indirect_draw_addr ? draw_idx : draw->draw_id;

   if (!need_eval_cs) {
      struct pan_ptr out_ib =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, out_ib_bytes, 16);
      struct pan_ptr out_ind = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 16);
      struct pan_ptr args_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_poly_tri_extract_args), 16);
      if (!out_ib.gpu || !out_ind.gpu || !args_mem.gpu)
         return;

      struct panvk_poly_tri_extract_args *args = args_mem.cpu;
      memset(args, 0, sizeof(*args));
      args->index_buf_addr = draw->index.buffer_dev_addr;
      args->indirect_draw_addr = indirect_draw_addr;
      args->draw_count_addr = draw->indirect.count_buffer_dev_addr;
      args->out_idx_addr = out_ib.gpu;
      args->out_indirect_addr = out_ind.gpu;
      args->topo = topo;
      args->mode = is_line ? 1 : 0;
      args->index_size = draw->index.index_size;
      args->index_buf_size = (uint32_t)MIN2(draw->index.buffer_size, UINT32_MAX);
      args->restart_enable = draw->index.restart_enable ? 1 : 0;
      args->direct_vtx_count = draw->vertex.count;
      args->direct_inst_count = draw->instance.count;
      args->direct_first_index = draw->index.offset;
      args->direct_vtx_offset = draw->vertex.base;
      args->direct_first_inst = draw->instance.base;
      args->draw_id = orig_draw_id;
      args->max_prims = max_prims;
      args->flatshade_first = flatshade_first ? 1 : 0;

      dispatch_xfb_internal_cs(cmdbuf, extract_cs, args_mem.gpu);

      poly_emit_cs_barrier(
         cmdbuf,
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
            VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
            VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
            VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

      struct panvk_draw_info poly_draw = {
         .index = {
            .buffer_dev_addr = out_ib.gpu,
            .buffer_size = out_ib_bytes,
            .index_size = sizeof(uint32_t),
            .offset = 0,
            .restart_enable = false,
         },
         .indirect = {
            .buffer_dev_addr = out_ind.gpu,
            .draw_count = 1,
            .stride = sizeof(VkDrawIndexedIndirectCommand),
         },
         .prim = out_prim,
         .draw_id = orig_draw_id,
      };

      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      if (prepare_descs(cmdbuf, &poly_draw) != VK_SUCCESS)
         return;
      patch_vs_attribs(cmdbuf, &poly_draw);
      if (prepare_draw(cmdbuf, &poly_draw) != VK_SUCCESS)
         return;
      launch_indirect_draw(cmdbuf, &poly_draw);
      return;
   }

   /* GPU primitive evaluation & culling path (non-solid face culling and/or
    * per-primitive gl_CullDistance). */
   const struct panvk_shader *vs_shader = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader_variant *poly_pos_cs =
      panvk_shader_poly_pos_variant(vs_shader);
   const struct panvk_shader_variant *cull_cs = get_poly_cull_emit_shader(dev);
   if (!poly_pos_cs || !cull_cs)
      return;

   uint32_t inst_iters = indirect_draw_addr ? 1 : draw->instance.count;
   uint32_t cull_dcnt = has_cull_dist ? vs_shader->cull_dist_count : 0;
   uint32_t vp_iters = has_multi_vp ? MAX2(dyns->vp.viewport_count, 1) : 1;

   for (uint32_t inst = 0; inst < inst_iters; inst++) {
      struct pan_ptr tri_idx_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, (size_t)max_prims * vpp * sizeof(uint32_t), 16);
      struct pan_ptr pos_buf_mem = {0};
      if (do_face_cull) {
         pos_buf_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, (size_t)max_prims * vpp * 4 * sizeof(float), 16);
         if (!pos_buf_mem.gpu)
            return;
      }
      struct pan_ptr cull_buf_mem = {0};
      if (has_cull_dist) {
         cull_buf_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, (size_t)max_prims * vpp * 8 * sizeof(float), 16);
         if (!cull_buf_mem.gpu)
            return;
      }
      struct pan_ptr vp_buf_mem = {0};
      if (has_multi_vp) {
         vp_buf_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, (size_t)max_prims * vpp * sizeof(uint32_t), 16);
         if (!vp_buf_mem.gpu)
            return;
      }
      struct pan_ptr pos_params_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_poly_pos_params), 16);
      struct pan_ptr disp_mem =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, 3 * sizeof(uint32_t), 16);
      struct pan_ptr meta_mem =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, 4 * sizeof(uint32_t), 16);
      struct pan_ptr ext_args_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_poly_tri_extract_args), 16);
      if (!tri_idx_mem.gpu || !pos_params_mem.gpu || !disp_mem.gpu ||
          !meta_mem.gpu || !ext_args_mem.gpu)
         return;

      struct panvk_poly_tri_extract_args *eargs = ext_args_mem.cpu;
      memset(eargs, 0, sizeof(*eargs));
      eargs->index_buf_addr = draw->index.buffer_dev_addr;
      eargs->indirect_draw_addr = indirect_draw_addr;
      eargs->draw_count_addr = draw->indirect.count_buffer_dev_addr;
      eargs->out_idx_addr = tri_idx_mem.gpu;
      eargs->out_pos_params_addr = pos_params_mem.gpu;
      eargs->out_pos_buf_addr = pos_buf_mem.gpu;
      eargs->out_cull_buf_addr = cull_buf_mem.gpu;
      eargs->out_vp_buf_addr = vp_buf_mem.gpu;
      eargs->out_dispatch_addr = disp_mem.gpu;
      eargs->out_cull_meta_addr = meta_mem.gpu;
      eargs->topo = topo;
      eargs->mode = 2; /* EXTRACT_FOR_CULL */
      eargs->index_size = draw->index.index_size;
      eargs->index_buf_size = (uint32_t)MIN2(draw->index.buffer_size, UINT32_MAX);
      eargs->restart_enable = draw->index.restart_enable ? 1 : 0;
      eargs->direct_vtx_count = draw->vertex.count;
      eargs->direct_inst_count = draw->instance.count;
      eargs->direct_first_index = draw->index.offset;
      eargs->direct_vtx_offset = draw->vertex.base;
      eargs->direct_first_inst = draw->instance.base;
      eargs->draw_id = orig_draw_id;
      eargs->max_prims = max_prims;
      eargs->inst_override = inst;
      eargs->flatshade_first = flatshade_first ? 1 : 0;

      dispatch_xfb_internal_cs(cmdbuf, extract_cs, ext_args_mem.gpu);

      poly_emit_cs_barrier(
         cmdbuf,
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

      cmdbuf->state.gfx.sysvals.vs.xfb_params = pos_params_mem.gpu;

      struct panvk_dispatch_info disp_info = {
         .indirect.buffer_dev_addr = disp_mem.gpu,
         .barrier = PANVK_CSF_BARRIER_WAIT,
      };
      launch_gfx_cs(cmdbuf, poly_pos_cs, &orig_vs_desc, 0, &disp_info);

      poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT);

      for (uint32_t k = 0; k < vp_iters; k++) {
         struct pan_ptr out_ib =
            panvk_cmd_alloc_dev_mem(cmdbuf, desc, out_ib_bytes, 16);
         struct pan_ptr out_ind = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 16);
         struct pan_ptr cull_args_mem = panvk_cmd_alloc_dev_mem(
            cmdbuf, desc, sizeof(struct panvk_poly_cull_emit_args), 16);
         if (!out_ib.gpu || !out_ind.gpu || !cull_args_mem.gpu)
            return;

         const VkViewport *vp =
            &dyns->vp.viewports[k < dyns->vp.viewport_count ? k : 0];
         bool vp_flip_sign = (vp->width * vp->height) < 0.0f;

         struct panvk_poly_cull_emit_args *cargs = cull_args_mem.cpu;
         memset(cargs, 0, sizeof(*cargs));
         cargs->tri_idx_addr = tri_idx_mem.gpu;
         cargs->pos_buf_addr = pos_buf_mem.gpu;
         cargs->cull_buf_addr = cull_buf_mem.gpu;
         cargs->vp_buf_addr = vp_buf_mem.gpu;
         cargs->cull_meta_addr = meta_mem.gpu;
         cargs->out_ib_addr = out_ib.gpu;
         cargs->out_indirect_addr = out_ind.gpu;
         cargs->is_line = is_line ? 1 : 0;
         cargs->front_cw = rs->front_face == VK_FRONT_FACE_CLOCKWISE ? 1 : 0;
         cargs->cull_front = (rs->cull_mode & VK_CULL_MODE_FRONT_BIT) ? 1 : 0;
         cargs->cull_back = (rs->cull_mode & VK_CULL_MODE_BACK_BIT) ? 1 : 0;
         cargs->vp_flip_sign = vp_flip_sign ? 1 : 0;
         cargs->inst_offset = inst;
         cargs->verts_per_prim = vpp;
         cargs->cull_dist_count = cull_dcnt;
         cargs->do_face_cull = do_face_cull ? 1 : 0;
         cargs->filter_vp_enable = has_multi_vp ? 1 : 0;
         cargs->target_vp_idx = k;
         cargs->vp_count = vp_iters;
         cargs->provoking_last = flatshade_first ? 0 : 1;

         dispatch_xfb_internal_cs(cmdbuf, cull_cs, cull_args_mem.gpu);

         poly_emit_cs_barrier(
            cmdbuf,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
               VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
               VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
               VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
               VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

         if (has_multi_vp) {
            cmdbuf->state.gfx.active_vp_idx = k;
            BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                       MESA_VK_DYNAMIC_VP_VIEWPORTS);
            BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                       MESA_VK_DYNAMIC_VP_SCISSORS);
            gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
         }

         struct panvk_draw_info poly_draw = {
            .index = {
               .buffer_dev_addr = out_ib.gpu,
               .buffer_size = out_ib_bytes,
               .index_size = sizeof(uint32_t),
               .offset = 0,
               .restart_enable = false,
            },
            .indirect = {
               .buffer_dev_addr = out_ind.gpu,
               .draw_count = 1,
               .stride = sizeof(VkDrawIndexedIndirectCommand),
            },
            .prim = out_prim,
            .draw_id = orig_draw_id,
         };

         gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
         gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
         if (prepare_descs(cmdbuf, &poly_draw) != VK_SUCCESS)
            return;
         patch_vs_attribs(cmdbuf, &poly_draw);
         if (prepare_draw(cmdbuf, &poly_draw) != VK_SUCCESS)
            return;
         launch_indirect_draw(cmdbuf, &poly_draw);
      }
   }

   if (has_multi_vp) {
      cmdbuf->state.gfx.active_vp_idx = 0;
      BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                 MESA_VK_DYNAMIC_VP_VIEWPORTS);
      BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                 MESA_VK_DYNAMIC_VP_SCISSORS);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
   }
}

static void
launch_non_solid_poly_draw(struct panvk_cmd_buffer *cmdbuf,
                           const struct panvk_draw_info *draw,
                           bool non_solid_tri,
                           bool has_cull_dist,
                           bool has_multi_vp)
{
   struct panvk_shader_desc_state base_desc = cmdbuf->state.gfx.vs.desc;
   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&base_desc) * pan_size(RESOURCE);
   bool has_repeat = cmdbuf->state.gfx.vs.desc_repeat_count != 0;

   if (draw->indirect.buffer_dev_addr) {
      for (uint32_t d = 0; d < draw->indirect.draw_count; d++) {
         struct panvk_shader_desc_state d_desc = base_desc;
         if (has_repeat)
            d_desc.res_table += (uint64_t)d * vs_res_table_size;
         launch_non_solid_poly_draw_one(
            cmdbuf, draw,
            draw->indirect.buffer_dev_addr + (uint64_t)d * draw->indirect.stride,
            d, d_desc, non_solid_tri, has_cull_dist, has_multi_vp);
      }
   } else {
      launch_non_solid_poly_draw_one(cmdbuf, draw, 0, draw->draw_id, base_desc,
                                     non_solid_tri, has_cull_dist, has_multi_vp);
   }
}

#if PAN_ARCH >= 12
static enum mali_idvs_shading_mode
get_idvs_shading_mode(struct panvk_cmd_buffer *cmdbuf,
                      const struct panvk_shader_variant *vs)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   if (panvk_device_kbase_dvs_enabled(dev) &&
       vs && fs &&
       vs->info.vs.idvs &&
       vs->info.vs.secondary_enable &&
       !vs->info.writes_global &&
       !panvk_rasterizer_discard(&cmdbuf->state.gfx,
                                 &cmdbuf->vk.dynamic_graphics_state))
      return MALI_IDVS_SHADING_MODE_DEFERRED;
   return MALI_IDVS_SHADING_MODE_EARLY;
}
#endif

static void
launch_draw(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_draw_info *draw)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct cs_index tracing_scratch_regs = cs_scratch_reg_tuple(b, 0, 4);

   cs_update_vt_ctx(b) {
      cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_COUNT), draw->vertex.count);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_COUNT),
                   draw->instance.count);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_OFFSET), draw->index.offset);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), draw->vertex.base);
      /* NIR expects zero-based instance ID, but even if it did have an
       * intrinsic to load the absolute instance ID, we'd want to keep it
       * zero-based to work around Mali's limitation on non-zero firstInstance
       * when a instance divisor is used.
       */
      cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);
   }

   struct mali_primitive_flags_packed flags_override =
      get_tiler_flags_override(draw);

   uint32_t idvs_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                      MAX_LAYERS_PER_TILER_DESC);
   bool dynamic_idvs_count = false;

   if (idvs_count == 0 && inherits_render_ctx(cmdbuf)) {
      /* The layer count is not part of inherited render state */
#if PAN_ARCH >= 14
      /* All layers always fit in one TD on v14+ */
      idvs_count = 1;
#else
      dynamic_idvs_count = true;
#endif
   }

   struct cs_index draw_id_reg = cs_undef();
   if (draw->draw_id != 0) {
      draw_id_reg = cs_scratch_reg32(b, 5);
      cs_move32_to(b, draw_id_reg, draw->draw_id);
   }

   panvk_cond_render(cmdbuf, b)
   {
      if (idvs_count > 1 || dynamic_idvs_count) {
         struct cs_index counter_reg = cs_scratch_reg32(b, 4);
         struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);
         struct cs_index tiler_ctx_addr_tmp = cs_scratch_reg64(b, 6);

         if (dynamic_idvs_count) {
#if PAN_ARCH < 14
            cs_load32_to(b, counter_reg, cs_subqueue_ctx_reg(b),
                        offsetof(struct panvk_cs_subqueue_context,
                                 render.td_count));
            cs_add_imm64(b, tiler_ctx_addr_tmp, tiler_ctx_addr, 0);
#else
            UNREACHABLE("IDVS count is always static on v14+");
#endif
         } else {
            cs_move32_to(b, counter_reg, idvs_count);
         }

         cs_while(b, MALI_CS_CONDITION_GREATER, counter_reg) {
#if PAN_ARCH >= 12
            cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                               flags_override.opaque[0], true, draw_id_reg,
                               get_idvs_shading_mode(cmdbuf, get_rast_vs(cmdbuf)));
#else
            cs_trace_run_idvs(b, tracing_ctx, tracing_scratch_regs,
                              flags_override.opaque[0], true,
                              cs_shader_res_sel(0, 0, 1, 0),
                              cs_shader_res_sel(2, 2, 2, 0), draw_id_reg);
#endif

            cs_add_imm32(b, counter_reg, counter_reg, -1);
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            pan_size(TILER_CONTEXT));
            }
         }

         cs_update_vt_ctx(b) {
            if (dynamic_idvs_count)
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr_tmp, 0);
            else
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            -(idvs_count * pan_size(TILER_CONTEXT)));
         }
      } else {
#if PAN_ARCH >= 12
         cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                            flags_override.opaque[0], true, draw_id_reg,
                            get_idvs_shading_mode(cmdbuf, get_rast_vs(cmdbuf)));
#else
         cs_trace_run_idvs(b, tracing_ctx, tracing_scratch_regs,
                           flags_override.opaque[0], true,
                           cs_shader_res_sel(0, 0, 1, 0),
                           cs_shader_res_sel(2, 2, 2, 0), draw_id_reg);
#endif
      }
   }
}

static inline bool
panvk_fast_indirect_patch_enabled(void)
{
   static int cached = -1;
   int v = p_atomic_read_relaxed(&cached);
   if (unlikely(v < 0)) {
      const char *env = getenv("PANVK_FAST_INDIRECT_PATCH");
      v = (env && *env && strcmp(env, "0") == 0) ? 0 : 1;
      p_atomic_set(&cached, v);
   }
   return v != 0;
}

static void
patch_vs_attribs(struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_draw_info *draw)
{
   uint32_t patch_attribs =
      cmdbuf->state.gfx.vi.attribs_changing_on_base_instance;

   if (!patch_attribs)
      return;

   /* We had better not have thought our descriptors were re-usable */
   assert(cmdbuf->state.gfx.vs.desc_repeat_count);

   struct panvk_shader_desc_state *vs_desc_state =
      &cmdbuf->state.gfx.vs.desc;
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct cs_index draw_params = cs_scratch_reg64(b, 0);
   struct cs_index vs_drv_set = cs_scratch_reg64(b, 2);
   struct cs_index first_instance = cs_scratch_reg32(b, 4);
   struct cs_index attrib_offset = cs_scratch_reg32(b, 5);
   struct cs_index multiplicand = cs_scratch_reg32(b, 6);
   struct cs_index draw_count = cs_scratch_reg32(b, 7);
   struct cs_index max_draw_count = cs_scratch_reg32(b, 8);
   struct cs_index tmp_term = cs_scratch_reg32(b, 9);

   if (draw->indirect.count_buffer_dev_addr) {
      cs_move32_to(b, max_draw_count, draw->indirect.draw_count);
      cs_move64_to(b, draw_params, draw->indirect.count_buffer_dev_addr);
      cs_load32_to(b, draw_count, draw_params, 0);
      cs_umin32(b, draw_count, draw_count, max_draw_count);
   } else {
      cs_move32_to(b, draw_count, draw->indirect.draw_count);
   }

   cs_move64_to(b, vs_drv_set, vs_desc_state->driver_set.dev_addr);
   cs_move64_to(b, draw_params, draw->indirect.buffer_dev_addr);

   if (panvk_fast_indirect_patch_enabled()) {
      uint32_t binding_mask = 0;
      u_foreach_bit(i, patch_attribs)
         binding_mask |= BITFIELD_BIT(vi->attributes[i].binding);

      cs_while(b, MALI_CS_CONDITION_GREATER, draw_count) {
         cs_load32_to(b, first_instance, draw_params,
                      draw->index.index_size ? 16 : 12);

         /* If firstInstance=0, skip the offset adjustment. */
         cs_if(b, MALI_CS_CONDITION_NEQUAL, first_instance) {
            u_foreach_bit(b_idx, binding_mask) {
               const uint32_t stride = dyns->vi_binding_strides[b_idx];
               struct cs_index byte_offset = multiplicand;

#if PAN_ARCH >= 13
               if (util_is_power_of_two_nonzero(stride)) {
                  unsigned shift = __builtin_ctz(stride);
                  if (shift == 0)
                     byte_offset = first_instance;
                  else
                     cs_lshift_imm32(b, byte_offset, first_instance, shift);
               } else {
                  bool first_bit = true;
                  uint32_t rem = stride;
                  u_foreach_bit(bit, rem) {
                     if (first_bit) {
                        if (bit == 0)
                           cs_move_reg32(b, byte_offset, first_instance);
                        else
                           cs_lshift_imm32(b, byte_offset, first_instance, bit);
                        first_bit = false;
                     } else {
                        cs_lshift_imm32(b, tmp_term, first_instance, bit);
                        cs_add32(b, byte_offset, byte_offset, tmp_term);
                     }
                  }
               }
#else
               cs_move32_to(b, byte_offset, 0);
               cs_move_reg32(b, tmp_term, first_instance);
               for (uint32_t bit = 31; bit > 0; bit--) {
                  uint32_t add = stride << bit;
                  if (bit < 31)
                     cs_add_imm32(b, tmp_term, tmp_term, -(1 << bit));
                  if (add) {
                     cs_if(b, MALI_CS_CONDITION_LESS, tmp_term)
                        cs_add_imm32(b, tmp_term, tmp_term, 1 << bit);
                     cs_else(b)
                        cs_add_imm32(b, byte_offset, byte_offset, add);
                  } else {
                     cs_if(b, MALI_CS_CONDITION_LESS, tmp_term)
                        cs_add_imm32(b, tmp_term, tmp_term, 1 << bit);
                  }
               }
               cs_if(b, MALI_CS_CONDITION_NEQUAL, tmp_term)
                  cs_add_imm32(b, byte_offset, byte_offset, stride);
#endif

               u_foreach_bit(i, patch_attribs) {
                  const struct vk_vertex_attribute_state *attrib_info =
                     &vi->attributes[i];
                  if (attrib_info->binding != b_idx)
                     continue;

                  const uint32_t base_offset =
                     attrib_info->offset +
                     cmdbuf->state.gfx.vi.base_instance * stride;
                  if (base_offset == 0) {
                     cs_store32(b, byte_offset, vs_drv_set,
                                pan_size(ATTRIBUTE) * i +
                                   (2 * sizeof(uint32_t)));
                  } else {
                     cs_add_imm32(b, attrib_offset, byte_offset,
                                  (int32_t)base_offset);
                     cs_store32(b, attrib_offset, vs_drv_set,
                                pan_size(ATTRIBUTE) * i +
                                   (2 * sizeof(uint32_t)));
                  }
               }
            }
         }

         cs_add_imm32(b, draw_count, draw_count, -1);
         cs_add_imm64(b, draw_params, draw_params, draw->indirect.stride);
         cs_add_imm64(b, vs_drv_set, vs_drv_set,
                      vs_desc_state->driver_set.size);
      }

      cs_flush_stores(b);
      return;
   }

   cs_while(b, MALI_CS_CONDITION_GREATER, draw_count) {
      cs_load32_to(b, first_instance, draw_params,
                   draw->index.index_size ? 16 : 12);

      /* If firstInstance=0, skip the offset adjustment. */
      cs_if(b, MALI_CS_CONDITION_NEQUAL, first_instance) {
         u_foreach_bit(i, patch_attribs) {
            const struct vk_vertex_attribute_state *attrib_info =
               &vi->attributes[i];
            const uint32_t stride =
               dyns->vi_binding_strides[attrib_info->binding];

            cs_load32_to(b, attrib_offset, vs_drv_set,
                         pan_size(ATTRIBUTE) * i + (2 * sizeof(uint32_t)));

            /* Emulated immediate multiply: we walk the bits in
             * base_instance, and accumulate (stride << bit_pos) if the bit
             * is present. This is sub-optimal, but it's simple :-). */
            cs_move_reg32(b, multiplicand, first_instance);

            /* Flush the loads here so that we don't get automatic flushes
             * over and over again due to the divergent nature of the if/else
             * in the loop below. */
            cs_flush_loads(b);
            for (uint32_t i = 31; i > 0; i--) {
               uint32_t add = stride << i;

               /* bit31 is the sign bit, so we don't need to subtract to
                * check the presence of the bit. */
               if (i < 31)
                  cs_add_imm32(b, multiplicand, multiplicand, -(1 << i));

               if (add) {
                  cs_if(b, MALI_CS_CONDITION_LESS, multiplicand)
                     cs_add_imm32(b, multiplicand, multiplicand, 1 << i);
                  cs_else(b)
                     cs_add_imm32(b, attrib_offset, attrib_offset, add);
               } else {
                  cs_if(b, MALI_CS_CONDITION_LESS, multiplicand)
                     cs_add_imm32(b, multiplicand, multiplicand, 1 << i);
               }
            }

            cs_if(b, MALI_CS_CONDITION_NEQUAL, multiplicand)
               cs_add_imm32(b, attrib_offset, attrib_offset, stride);

            cs_store32(b, attrib_offset, vs_drv_set,
                       pan_size(ATTRIBUTE) * i + (2 * sizeof(uint32_t)));
            cs_flush_stores(b);
         }
      }

      cs_add_imm32(b, draw_count, draw_count, -1);
      cs_add_imm64(b, draw_params, draw_params, draw->indirect.stride);
      cs_add_imm64(b, vs_drv_set, vs_drv_set, vs_desc_state->driver_set.size);
   }
}

static void
launch_indirect_draw(struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   const struct panvk_shader_variant *vs = get_rast_vs(cmdbuf);
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct mali_primitive_flags_packed flags_override =
      get_tiler_flags_override(draw);

   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&cmdbuf->state.gfx.vs.desc) *
      pan_size(RESOURCE);
   bool patch_faus = shader_uses_sysval(vs, graphics, vs.first_vertex) ||
                     shader_uses_sysval(vs, graphics, vs.base_instance);
   struct cs_index draw_params_addr = cs_scratch_reg64(b, 0);
   struct cs_index draw_count = cs_scratch_reg32(b, 6);
   struct cs_index max_draw_count = cs_scratch_reg32(b, 7);
   struct cs_index draw_id = cs_scratch_reg32(b, 7);
   struct cs_index idvs_count_reg = cs_scratch_reg32(b, 8);
   struct cs_index idvs_count_reg_tmp = cs_scratch_reg32(b, 9);
   struct cs_index vs_fau_addr = cs_scratch_reg64(b, 10);
   struct cs_index tiler_ctx_addr_tmp = cs_scratch_reg64(b, 12);
   struct cs_index tracing_scratch_regs = cs_scratch_reg_tuple(b, 14, 4);
   struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);
   uint32_t vs_fau_count = vs->fau.total_count;

   uint32_t idvs_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                      MAX_LAYERS_PER_TILER_DESC);
   bool dynamic_idvs_count = false;

   if (idvs_count == 0 && inherits_render_ctx(cmdbuf)) {
      /* The layer count is not part of inherited render state */
#if PAN_ARCH >= 14
      /* All layers always fit in one TD on v14+ */
      idvs_count = 1;
#else
      dynamic_idvs_count = true;
      cs_add_imm64(b, tiler_ctx_addr_tmp, tiler_ctx_addr, 0);
      cs_load32_to(b, idvs_count_reg_tmp, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.td_count));
#endif
   }

   if (draw->indirect.count_buffer_dev_addr) {
      cs_move32_to(b, max_draw_count, draw->indirect.draw_count);
      cs_move64_to(b, draw_params_addr, draw->indirect.count_buffer_dev_addr);
      cs_load32_to(b, draw_count, draw_params_addr, 0);
      cs_umin32(b, draw_count, draw_count, max_draw_count);
   } else {
      cs_move32_to(b, draw_count, draw->indirect.draw_count);
   }

   if (patch_faus)
      cs_move64_to(b, vs_fau_addr, cmdbuf->state.gfx.vs.push_uniforms);

   cs_move64_to(b, draw_params_addr, draw->indirect.buffer_dev_addr);
   cs_move32_to(b, draw_id, draw->draw_id);

   panvk_cond_render(cmdbuf, b)
      cs_while(b, MALI_CS_CONDITION_GREATER, draw_count)
   {
      cs_update_vt_ctx(b) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
         /* Load SR33-37 from indirect buffer. */
         unsigned reg_mask = draw->index.index_size ? 0b11111 : 0b11011;
         cs_load_to(b, cs_sr_reg_tuple(b, IDVS, INDEX_COUNT, 5),
                    draw_params_addr, reg_mask, 0);
      }

      if (patch_faus) {
         if (shader_uses_sysval(vs, graphics, vs.first_vertex)) {
            cs_store32(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), vs_fau_addr,
                       shader_remapped_sysval_offset(
                          vs, sysval_offset(graphics, vs.first_vertex)));
         }

         if (shader_uses_sysval(vs, graphics, vs.base_instance)) {
            cs_store32(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), vs_fau_addr,
                       shader_remapped_sysval_offset(
                          vs, sysval_offset(graphics, vs.base_instance)));
         }

         cs_flush_stores(b);
      }

      /* NIR expects zero-based instance ID, but even if it did have an
       * intrinsic to load the absolute instance ID, we'd want to keep it
       * zero-based to work around Mali's limitation on non-zero firstInstance
       * when a instance divisor is used.
       */
      cs_update_vt_ctx(b)
         cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);

      if (idvs_count > 1 || dynamic_idvs_count) {
         if (dynamic_idvs_count) {
            cs_add_imm32(b, idvs_count_reg, idvs_count_reg_tmp, 0);
         } else {
            cs_move32_to(b, idvs_count_reg, idvs_count);
         }

         cs_while(b, MALI_CS_CONDITION_GREATER, idvs_count_reg) {
#if PAN_ARCH >= 12
            cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                               flags_override.opaque[0], true, draw_id,
                               get_idvs_shading_mode(cmdbuf, vs));
#else
            cs_trace_run_idvs(
               b, tracing_ctx, tracing_scratch_regs, flags_override.opaque[0],
               true, cs_shader_res_sel(0, 0, 1, 0),
               cs_shader_res_sel(2, 2, 2, 0), draw_id);
#endif

            cs_add_imm32(b, idvs_count_reg, idvs_count_reg, -1);
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            pan_size(TILER_CONTEXT));
            }
         }

         cs_update_vt_ctx(b) {
            if (dynamic_idvs_count)
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr_tmp, 0);
            else
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            -(idvs_count * pan_size(TILER_CONTEXT)));
         }
      } else {
#if PAN_ARCH >= 12
         cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                            flags_override.opaque[0], true, draw_id,
                            get_idvs_shading_mode(cmdbuf, vs));
#else
         cs_trace_run_idvs(
            b, tracing_ctx, tracing_scratch_regs, flags_override.opaque[0],
            true, cs_shader_res_sel(0, 0, 1, 0),
            cs_shader_res_sel(2, 2, 2, 0), draw_id);
#endif
      }

      cs_add_imm32(b, draw_count, draw_count, -1);
      cs_add_imm32(b, draw_id, draw_id, 1);
      cs_add_imm64(b, draw_params_addr, draw_params_addr,
                   draw->indirect.stride);

      if (patch_faus) {
         cs_add_imm64(b, vs_fau_addr, vs_fau_addr,
                      vs_fau_count * sizeof(uint64_t));
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, cs_sr_reg64(b, IDVS, VERTEX_FAU),
                         cs_sr_reg64(b, IDVS, VERTEX_FAU),
                         vs_fau_count * sizeof(uint64_t));
         }

      }

      /* If we patched the VS attributes, we need to re-emit them per-draw */
      if (cmdbuf->state.gfx.vs.desc_repeat_count) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, cs_sr_reg64(b, IDVS, VERTEX_SRT),
                         cs_sr_reg64(b, IDVS, VERTEX_SRT), vs_res_table_size);
         }
      }
   }
}

/* ============================================================================
 * Valhall CSF Geometry Shader Draw Pipeline (PAN_ARCH >= 10)
 * ============================================================================ */

struct panvk_gs_prep_args {
   uint64_t indirect_draw_addr;  /* 0: 0 for direct draw */
   uint64_t draw_count_addr;     /* 8: 0 unless indirect-count */
   uint64_t index_buf_addr;      /* 16 */
   uint64_t in_prim_idx_addr;    /* 24: restart-unrolled input prim indices */
   uint64_t out_vs_params_addr;  /* 32: struct panvk_gs_vs_params */
   uint64_t out_gs_params_addr;  /* 40: struct panvk_gs_exec_params */
   uint64_t out_vs_disp_addr;    /* 48: VkDispatchIndirectCommand */
   uint64_t out_gs_disp_addr;    /* 56: VkDispatchIndirectCommand */
   uint64_t stat_ia_verts_addr;  /* 64 */
   uint64_t stat_ia_prims_addr;  /* 72 */
   uint64_t stat_vs_inv_addr;    /* 80 */
   uint64_t stat_gs_inv_addr;    /* 88 */
   uint32_t topo;                /* 96: enum mesa_prim */
   uint32_t index_size;          /* 100: 0=direct, 1/2/4=indexed */
   uint32_t index_buf_size;      /* 104 */
   uint32_t restart_enable;      /* 108 */
   uint32_t direct_vtx_count;    /* 112 */
   uint32_t direct_inst_count;   /* 116 */
   uint32_t direct_first_index;  /* 120 */
   int32_t direct_vtx_offset;    /* 124 */
   int32_t direct_first_inst;    /* 128 */
   uint32_t draw_id;             /* 132 */
   uint32_t gs_invocations;      /* 136 */
   uint32_t flatshade_first;     /* 140 */
   uint32_t max_vs_verts;        /* 144 */
   uint32_t max_in_prims;        /* 148 */
   uint32_t in_verts_per_prim;   /* 152 */
   uint32_t _pad;                /* 156 */
};

struct panvk_gs_compact_args {
   uint64_t gs_params_addr;      /* 0: reads total_invocations */
   uint64_t gs_vtx_buf_addr;     /* 8 */
   uint64_t gs_prim_idx_addr;    /* 16 */
   uint64_t gs_prim_counts_addr; /* 24 */
   uint64_t out_ib_addr;         /* 32 */
   uint64_t out_indirect_addr;   /* 40 */
   uint64_t stat_gs_prims_addr;  /* 48 */
   uint64_t stat_clip_inv_addr;  /* 56 */
   uint64_t stat_clip_prims_addr;/* 64 */
   uint64_t prims_gen_query_addr;/* 72 */
   uint32_t max_out_prims_per_inv;/* 80 */
   uint32_t out_vpp;             /* 84: 1, 2, or 3 */
   uint32_t gs_out_stride_B;     /* 88 */
   uint32_t max_out_indices;     /* 92 */
   uint32_t pos_slot_off_B;      /* 96 */
   uint32_t cull_slot_off_B;     /* 100 */
   uint32_t cull_clip_base;      /* 104: clip_dist_count if cull packed in clip */
   uint32_t cull_dist_count;     /* 108 */
   uint32_t vp_slot_off_B;       /* 112 */
   uint32_t filter_vp_enable;    /* 116 */
   uint32_t target_vp_idx;       /* 120 */
   uint32_t vp_count;            /* 124 */
   uint32_t poly_mode;           /* 128: 0=FILL, 1=LINE, 2=POINT */
   uint32_t do_face_cull;        /* 132 */
   uint32_t front_cw;            /* 136 */
   uint32_t cull_front;          /* 140 */
   uint32_t cull_back;           /* 144 */
   uint32_t vp_flip_sign;        /* 148 */
   uint32_t provoking_last;      /* 152 */
   uint32_t write_stats;         /* 156 */
};

struct panvk_gs_xfb_prep_args {
   uint64_t gs_params_addr;                       /* 0 */
   uint64_t gs_prim_idx_addr;                     /* 8 */
   uint64_t gs_prim_counts_addr;                  /* 16 */
   uint64_t counters_gpu;                         /* 24 */
   uint64_t bound_addrs[PANVK_MAX_XFB_BUFFERS];   /* 32..63 */
   uint64_t xfb_query_ptr;                        /* 64 */
   uint64_t out_vtx_idx_addr;                     /* 72 */
   uint64_t out_copy_args_addr;                   /* 80 */
   uint64_t out_dispatch_addr;                    /* 88 */
   uint32_t bound_sizes[PANVK_MAX_XFB_BUFFERS];   /* 96..111 */
   uint32_t strides[PANVK_MAX_XFB_BUFFERS];       /* 112..127 */
   uint32_t buffers_written;                      /* 128 */
   uint32_t max_out_prims_per_inv;                /* 132 */
   uint32_t out_vpp;                              /* 136 */
   uint32_t max_out_verts;                        /* 140 */
   uint64_t prims_gen_query_ptr;                  /* 144 */
   uint64_t stat_gs_prims_addr;                   /* 152 */
};

struct panvk_gs_xfb_copy_args {
   uint64_t gs_vtx_buf_addr;                      /* 0 */
   uint64_t vtx_idx_addr;                         /* 8 */
   uint64_t copies_addr;                          /* 16 */
   uint64_t eff_buf_addrs[PANVK_MAX_XFB_BUFFERS]; /* 24..55 */
   uint32_t strides[PANVK_MAX_XFB_BUFFERS];       /* 56..71 */
   uint32_t gs_out_stride_B;                      /* 72 */
   uint32_t copy_count;                           /* 76 */
   uint32_t total_verts;                          /* 80 */
   uint32_t _pad;                                 /* 84 */
};

static nir_def *
gs_prep_input_vertex_in_inst(nir_builder *b, nir_def *topo, nir_def *prim,
                             nir_def *vert, nir_def *num_prims,
                             nir_def *flatshade_first)
{
   nir_def *vpp = nir_imm_int(b, 1);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES), nir_imm_int(b, 2), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES), nir_imm_int(b, 3), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES_ADJACENCY), nir_imm_int(b, 4), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES_ADJACENCY), nir_imm_int(b, 6), vpp);
   nir_def *res = nir_iadd(b, nir_imul(b, prim, vpp), vert);

   nir_def *is_lstrip =
      nir_ior(b, nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP),
              nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY));
   res = nir_bcsel(b, is_lstrip, nir_iadd(b, prim, vert), res);

   nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, prim, 1), 0);
   nir_def *fsf = nir_ine_imm(b, flatshade_first, 0);
   nir_def *pv = nir_bcsel(b, fsf, nir_imm_int(b, 0), nir_imm_int(b, 2));
   nir_def *ts_v = nir_bcsel(
      b, nir_ior(b, nir_inot(b, odd), nir_ieq(b, vert, pv)), vert,
      nir_isub(b, nir_isub(b, nir_imm_int(b, 3), pv), vert));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_STRIP),
                   nir_iadd(b, prim, ts_v), res);

   nir_def *tf_rot = nir_bcsel(
      b, fsf,
      nir_bcsel(b, nir_ieq_imm(b, vert, 2), nir_imm_int(b, 0),
                nir_iadd_imm(b, vert, 1)),
      vert);
   nir_def *tf_v = nir_bcsel(b, nir_ieq_imm(b, tf_rot, 0), nir_imm_int(b, 0),
                             nir_iadd(b, prim, tf_rot));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_FAN), tf_v, res);

   nir_def *first = nir_ieq_imm(b, prim, 0);
   nir_def *last = nir_ieq(b, prim, nir_iadd_imm(b, num_prims, -1));
   nir_def *even = nir_inot(b, odd);
   nir_def *even_or_first = nir_ior(b, even, first);
   nir_def *tsa_v = nir_bcsel(
      b, nir_iand(b, nir_inot(b, fsf), nir_inot(b, even_or_first)),
      nir_umod(b, nir_iadd_imm(b, vert, 4), nir_imm_int(b, 6)), vert);
   nir_def *o0 = nir_imm_int(b, 0);
   nir_def *o1 = nir_bcsel(b, first, nir_imm_int(b, 1),
                           nir_bcsel(b, even, nir_imm_int(b, -2),
                                     nir_imm_int(b, 3)));
   nir_def *o2 = nir_bcsel(b, even_or_first, nir_imm_int(b, 2),
                           nir_imm_int(b, 4));
   nir_def *o3 = nir_bcsel(b, last, nir_imm_int(b, 5), nir_imm_int(b, 6));
   nir_def *o4 = nir_bcsel(b, even_or_first, nir_imm_int(b, 4),
                           nir_imm_int(b, 2));
   nir_def *o5 = nir_bcsel(b, even_or_first, nir_imm_int(b, 3),
                           nir_imm_int(b, -2));
   nir_def *tsa_off = o0;
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 1), o1, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 2), o2, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 3), o3, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 4), o4, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 5), o5, tsa_off);
   nir_def *tsa_idx = nir_iadd(b, nir_ishl_imm(b, prim, 1), tsa_off);
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                   tsa_idx, res);

   return res;
}

static const struct panvk_shader_variant *
get_gs_prep_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->gs.prep_shader)))
      return panvk_shader_only_variant(
         container_of(dev->gs.prep_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->gs.lock);
   if (dev->gs.prep_shader) {
      simple_mtx_unlock(&dev->gs.lock);
      return panvk_shader_only_variant(
         container_of(dev->gs.prep_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_gs_prep");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0));

   nir_def *ind_addr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, indirect_draw_addr));
   nir_def *dc_addr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, draw_count_addr));
   nir_def *ib_addr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, index_buf_addr));
   nir_def *in_prim_idx = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, in_prim_idx_addr));
   nir_def *out_vs_p = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, out_vs_params_addr));
   nir_def *out_gs_p = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, out_gs_params_addr));
   nir_def *out_vs_d = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, out_vs_disp_addr));
   nir_def *out_gs_d = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, out_gs_disp_addr));
   nir_def *st_iav = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, stat_ia_verts_addr));
   nir_def *st_iap = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, stat_ia_prims_addr));
   nir_def *st_vsi = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, stat_vs_inv_addr));
   nir_def *st_gsi = xfb_load_u64(&b, args, offsetof(struct panvk_gs_prep_args, stat_gs_inv_addr));

   nir_def *topo = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, topo));
   nir_def *idx_sz = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, index_size));
   nir_def *ib_sz = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, index_buf_size));
   nir_def *rst_en = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, restart_enable));
   nir_def *d_vcnt = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, direct_vtx_count));
   nir_def *d_icnt = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, direct_inst_count));
   nir_def *d_fidx = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, direct_first_index));
   nir_def *d_voff = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, direct_vtx_offset));
   nir_def *d_finst = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, direct_first_inst));
   nir_def *draw_id = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, draw_id));
   nir_def *gs_inv = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, gs_invocations));
   nir_def *fsf = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, flatshade_first));
   nir_def *max_vsv = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, max_vs_verts));
   nir_def *max_ip = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, max_in_prims));
   nir_def *in_vpp = xfb_load_u32(&b, args, offsetof(struct panvk_gs_prep_args, in_verts_per_prim));

   nir_variable *var_vcnt = nir_local_variable_create(b.impl, glsl_uint_type(), "vcnt");
   nir_variable *var_icnt = nir_local_variable_create(b.impl, glsl_uint_type(), "icnt");
   nir_variable *var_fidx = nir_local_variable_create(b.impl, glsl_uint_type(), "fidx");
   nir_variable *var_voff = nir_local_variable_create(b.impl, glsl_uint_type(), "voff");
   nir_variable *var_finst = nir_local_variable_create(b.impl, glsl_uint_type(), "finst");

   nir_store_var(&b, var_vcnt, d_vcnt, 0x1);
   nir_store_var(&b, var_icnt, d_icnt, 0x1);
   nir_store_var(&b, var_fidx, d_fidx, 0x1);
   nir_store_var(&b, var_voff, d_voff, 0x1);
   nir_store_var(&b, var_finst, d_finst, 0x1);

   nir_push_if(&b, nir_ine_imm(&b, ind_addr, 0));
   {
      nir_def *active = nir_imm_true(&b);
      nir_push_if(&b, nir_ine_imm(&b, dc_addr, 0));
      {
         nir_def *dc = nir_load_global(&b, 1, 32, dc_addr, .align_mul = 4);
         nir_push_if(&b, nir_uge(&b, draw_id, dc));
         {
            nir_store_var(&b, var_vcnt, nir_imm_int(&b, 0), 0x1);
            nir_store_var(&b, var_icnt, nir_imm_int(&b, 0), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, var_vcnt, xfb_load_u32(&b, ind_addr, 0), 0x1);
            nir_store_var(&b, var_icnt, xfb_load_u32(&b, ind_addr, 4), 0x1);
            nir_store_var(&b, var_fidx, xfb_load_u32(&b, ind_addr, 8), 0x1);
            nir_push_if(&b, nir_ine_imm(&b, idx_sz, 0));
            {
               nir_store_var(&b, var_voff, xfb_load_u32(&b, ind_addr, 12), 0x1);
               nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 16), 0x1);
            }
            nir_push_else(&b, NULL);
            {
               nir_store_var(&b, var_voff, nir_imm_int(&b, 0), 0x1);
               nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 12), 0x1);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);
      }
      nir_push_else(&b, NULL);
      {
         (void)active;
         nir_store_var(&b, var_vcnt, xfb_load_u32(&b, ind_addr, 0), 0x1);
         nir_store_var(&b, var_icnt, xfb_load_u32(&b, ind_addr, 4), 0x1);
         nir_store_var(&b, var_fidx, xfb_load_u32(&b, ind_addr, 8), 0x1);
         nir_push_if(&b, nir_ine_imm(&b, idx_sz, 0));
         {
            nir_store_var(&b, var_voff, xfb_load_u32(&b, ind_addr, 12), 0x1);
            nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 16), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, var_voff, nir_imm_int(&b, 0), 0x1);
            nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 12), 0x1);
         }
         nir_pop_if(&b, NULL);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   nir_def *vcnt = nir_load_var(&b, var_vcnt);
   nir_def *icnt = nir_load_var(&b, var_icnt);
   nir_def *fidx = nir_load_var(&b, var_fidx);
   nir_def *voff = nir_load_var(&b, var_voff);
   nir_def *finst = nir_load_var(&b, var_finst);

   /* Clamp total_vs_verts to max_vs_verts */
   nir_def *total_vsv = nir_imul(&b, vcnt, icnt);
   nir_push_if(&b, nir_ult(&b, max_vsv, total_vsv));
   {
      nir_def *safe_v = nir_umax(&b, vcnt, nir_imm_int(&b, 1));
      nir_def *clamped_i = nir_udiv(&b, max_vsv, safe_v);
      nir_push_if(&b, nir_ieq_imm(&b, clamped_i, 0));
      {
         nir_store_var(&b, var_vcnt, max_vsv, 0x1);
         nir_store_var(&b, var_icnt, nir_umin(&b, icnt, nir_imm_int(&b, 1)), 0x1);
      }
      nir_push_else(&b, NULL);
      {
         nir_store_var(&b, var_icnt, clamped_i, 0x1);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   vcnt = nir_load_var(&b, var_vcnt);
   icnt = nir_load_var(&b, var_icnt);
   total_vsv = nir_imul(&b, vcnt, icnt);

   /* Compute prims_per_inst & total_in_prims (and unroll restart if needed) */
   nir_variable *var_ppi = nir_local_variable_create(b.impl, glsl_uint_type(), "ppi");
   nir_variable *var_total_ip = nir_local_variable_create(b.impl, glsl_uint_type(), "tip");
   nir_variable *var_has_rst = nir_local_variable_create(b.impl, glsl_uint_type(), "hrst");
   nir_variable *var_ia_v = nir_local_variable_create(b.impl, glsl_uint_type(), "iav");
   nir_store_var(&b, var_ppi, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_total_ip, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_has_rst, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_ia_v, total_vsv, 0x1);

   nir_def *do_rst =
      nir_iand(&b, nir_ine_imm(&b, idx_sz, 0), nir_ine_imm(&b, rst_en, 0));
   nir_push_if(&b, nir_iand(&b, do_rst, nir_ine_imm(&b, total_vsv, 0)));
   {
      nir_store_var(&b, var_has_rst, nir_imm_int(&b, 1), 0x1);
      nir_def *rst_val = nir_bcsel(
         &b, nir_ieq_imm(&b, idx_sz, 4), nir_imm_int(&b, 0xffffffffu),
         nir_bcsel(&b, nir_ieq_imm(&b, idx_sz, 2), nir_imm_int(&b, 0xffffu),
                   nir_imm_int(&b, 0xffu)));

      /* Scan index buffer once to extract per-instance primitives into
       * in_prim_idx_addr, then replicate across instances. */
      nir_variable *v_i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
      nir_variable *v_run_start = nir_local_variable_create(b.impl, glsl_uint_type(), "rstart");
      nir_variable *v_run_len = nir_local_variable_create(b.impl, glsl_uint_type(), "rlen");
      nir_variable *v_non_rst = nir_local_variable_create(b.impl, glsl_uint_type(), "nrst");
      nir_store_var(&b, v_i, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_run_start, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_run_len, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_non_rst, nir_imm_int(&b, 0), 0x1);

      nir_loop *scan = nir_push_loop(&b);
      {
         nir_def *i = nir_load_var(&b, v_i);
         nir_def *at_end = nir_uge(&b, i, vcnt);
         nir_def *is_rst = at_end;

         nir_def *loaded_rst = NULL;
         nir_push_if(&b, nir_inot(&b, at_end));
         {
            nir_def *boff = nir_imul(&b, nir_iadd(&b, fidx, i), idx_sz);
            nir_def *inb = nir_ult(&b, boff, ib_sz);
            nir_def *raw = nir_imm_int(&b, 0);
            nir_def *r_ok = NULL, *r_oob = NULL;
            nir_push_if(&b, inb);
            {
               nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, boff));
               nir_def *r32 = NULL, *rsm = NULL;
               nir_push_if(&b, nir_ieq_imm(&b, idx_sz, 4));
               r32 = nir_load_global(&b, 1, 32, ptr, .align_mul = 4);
               nir_push_else(&b, NULL);
               {
                  nir_def *r16 = NULL, *r8 = NULL;
                  nir_push_if(&b, nir_ieq_imm(&b, idx_sz, 2));
                  r16 = nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2));
                  nir_push_else(&b, NULL);
                  r8 = nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1));
                  nir_pop_if(&b, NULL);
                  rsm = nir_if_phi(&b, r16, r8);
               }
               nir_pop_if(&b, NULL);
               r_ok = nir_if_phi(&b, r32, rsm);
            }
            nir_push_else(&b, NULL);
            {
               r_oob = nir_imm_int(&b, 0);
            }
            nir_pop_if(&b, NULL);
            raw = nir_if_phi(&b, r_ok, r_oob);
            loaded_rst = nir_ieq(&b, raw, rst_val);
         }
         nir_def *else_rst = NULL;
         nir_push_else(&b, NULL);
         {
            else_rst = nir_imm_true(&b);
         }
         nir_pop_if(&b, NULL);
         is_rst = nir_if_phi(&b, loaded_rst, else_rst);

         nir_push_if(&b, is_rst);
         {
            /* Flush accumulated run [rstart .. rstart + rlen) */
            nir_def *rstart = nir_load_var(&b, v_run_start);
            nir_def *rlen = nir_load_var(&b, v_run_len);

            /* Closed-form prim count for this contiguous run */
            nir_def *rprims = nir_imm_int(&b, 0);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_POINTS), rlen, rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES),
                               nir_ushr_imm(&b, rlen, 1), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 2),
                                         nir_iadd_imm(&b, rlen, -1), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES),
                               nir_udiv_imm(&b, rlen, 3), rprims);
            rprims = nir_bcsel(&b,
                               nir_ior(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP),
                                       nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_FAN)),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 3),
                                         nir_iadd_imm(&b, rlen, -2), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES_ADJACENCY),
                               nir_ushr_imm(&b, rlen, 2), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 4),
                                         nir_iadd_imm(&b, rlen, -3), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES_ADJACENCY),
                               nir_udiv_imm(&b, rlen, 6), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 6),
                                         nir_ushr_imm(&b, nir_iadd_imm(&b, rlen, -4), 1),
                                         nir_imm_int(&b, 0)),
                               rprims);

            nir_variable *v_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
            nir_store_var(&b, v_p, nir_imm_int(&b, 0), 0x1);
            nir_loop *ploop = nir_push_loop(&b);
            {
               nir_def *p = nir_load_var(&b, v_p);
               nir_def *cur_ppi = nir_load_var(&b, var_ppi);
               nir_push_if(&b, nir_ior(&b, nir_uge(&b, p, rprims),
                                       nir_uge(&b, cur_ppi, max_ip)));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_variable *v_k = nir_local_variable_create(b.impl, glsl_uint_type(), "k");
               nir_store_var(&b, v_k, nir_imm_int(&b, 0), 0x1);
               nir_loop *kloop = nir_push_loop(&b);
               {
                  nir_def *k = nir_load_var(&b, v_k);
                  nir_push_if(&b, nir_uge(&b, k, in_vpp));
                  nir_jump(&b, nir_jump_break);
                  nir_pop_if(&b, NULL);

                  nir_def *rel_v = gs_prep_input_vertex_in_inst(
                     &b, topo, p, k, rprims, fsf);
                  nir_def *abs_v = nir_iadd(&b, rstart, rel_v);
                  nir_def *slot = nir_iadd(&b, nir_imul(&b, cur_ppi, in_vpp), k);
                  nir_store_global(
                     &b, abs_v,
                     nir_iadd(&b, in_prim_idx,
                              nir_u2u64(&b, nir_ishl_imm(&b, slot, 2))),
                     .align_mul = 4);
                  nir_store_var(&b, v_k, nir_iadd_imm(&b, k, 1), 0x1);
               }
               nir_pop_loop(&b, kloop);

               nir_store_var(&b, var_ppi, nir_iadd_imm(&b, cur_ppi, 1), 0x1);
               nir_store_var(&b, v_p, nir_iadd_imm(&b, p, 1), 0x1);
            }
            nir_pop_loop(&b, ploop);

            nir_push_if(&b, at_end);
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_store_var(&b, v_run_start, nir_iadd_imm(&b, i, 1), 0x1);
            nir_store_var(&b, v_run_len, nir_imm_int(&b, 0), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, v_run_len,
                          nir_iadd_imm(&b, nir_load_var(&b, v_run_len), 1), 0x1);
            nir_store_var(&b, v_non_rst,
                          nir_iadd_imm(&b, nir_load_var(&b, v_non_rst), 1), 0x1);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, v_i, nir_iadd_imm(&b, i, 1), 0x1);
      }
      nir_pop_loop(&b, scan);

      nir_def *ppi = nir_load_var(&b, var_ppi);
      nir_def *tip = nir_umin(&b, nir_imul(&b, ppi, icnt), max_ip);
      nir_store_var(&b, var_total_ip, tip, 0x1);
      nir_store_var(&b, var_ia_v,
                    nir_imul(&b, nir_load_var(&b, v_non_rst), icnt), 0x1);

      /* Replicate instance 0's primitive index list to instances 1..icnt-1 */
      nir_push_if(&b, nir_iand(&b, nir_ugt_imm(&b, icnt, 1),
                               nir_ine_imm(&b, ppi, 0)));
      {
         nir_variable *v_inst = nir_local_variable_create(b.impl, glsl_uint_type(), "inst");
         nir_store_var(&b, v_inst, nir_imm_int(&b, 1), 0x1);
         nir_loop *iloop = nir_push_loop(&b);
         {
            nir_def *inst = nir_load_var(&b, v_inst);
            nir_push_if(&b, nir_uge(&b, inst, icnt));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_def *v_base = nir_imul(&b, inst, vcnt);
            nir_def *p_base = nir_imul(&b, inst, ppi);
            nir_variable *v_j = nir_local_variable_create(b.impl, glsl_uint_type(), "j");
            nir_store_var(&b, v_j, nir_imm_int(&b, 0), 0x1);
            nir_def *elems = nir_imul(&b, ppi, in_vpp);
            nir_loop *jloop = nir_push_loop(&b);
            {
               nir_def *j = nir_load_var(&b, v_j);
               nir_def *dst_elem = nir_iadd(&b, nir_imul(&b, p_base, in_vpp), j);
               nir_push_if(&b, nir_ior(&b, nir_uge(&b, j, elems),
                                       nir_uge(&b, dst_elem,
                                               nir_imul(&b, max_ip, in_vpp))));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_def *src_v = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b, in_prim_idx, nir_u2u64(&b, nir_ishl_imm(&b, j, 2))),
                  .align_mul = 4);
               nir_store_global(
                  &b, nir_iadd(&b, src_v, v_base),
                  nir_iadd(&b, in_prim_idx,
                           nir_u2u64(&b, nir_ishl_imm(&b, dst_elem, 2))),
                  .align_mul = 4);
               nir_store_var(&b, v_j, nir_iadd_imm(&b, j, 1), 0x1);
            }
            nir_pop_loop(&b, jloop);
            nir_store_var(&b, v_inst, nir_iadd_imm(&b, inst, 1), 0x1);
         }
         nir_pop_loop(&b, iloop);
      }
      nir_pop_if(&b, NULL);
   }
   nir_push_else(&b, NULL);
   {
      nir_def *ppi = nir_imm_int(&b, 0);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_POINTS), vcnt, ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES),
                      nir_ushr_imm(&b, vcnt, 1), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 2),
                                nir_iadd_imm(&b, vcnt, -1), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES),
                      nir_udiv_imm(&b, vcnt, 3), ppi);
      ppi = nir_bcsel(&b,
                      nir_ior(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP),
                              nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_FAN)),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 3),
                                nir_iadd_imm(&b, vcnt, -2), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES_ADJACENCY),
                      nir_ushr_imm(&b, vcnt, 2), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 4),
                                nir_iadd_imm(&b, vcnt, -3), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES_ADJACENCY),
                      nir_udiv_imm(&b, vcnt, 6), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 6),
                                nir_ushr_imm(&b, nir_iadd_imm(&b, vcnt, -4), 1),
                                nir_imm_int(&b, 0)),
                      ppi);
      nir_store_var(&b, var_ppi, ppi, 0x1);
      nir_store_var(&b, var_total_ip,
                    nir_umin(&b, nir_imul(&b, ppi, icnt), max_ip), 0x1);
   }
   nir_pop_if(&b, NULL);

   nir_def *ppi = nir_load_var(&b, var_ppi);
   nir_def *tip = nir_load_var(&b, var_total_ip);
   nir_def *hrst = nir_load_var(&b, var_has_rst);
   nir_def *total_inv = nir_imul(&b, tip, gs_inv);
   nir_def *ia_v = nir_load_var(&b, var_ia_v);

   /* Populate out_vs_params (struct panvk_gs_vs_params) */
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, verts_per_inst), vcnt);
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, instance_count), icnt);
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, first_index), fidx);
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, vertex_offset), voff);
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, first_vertex),
                 nir_bcsel(&b, nir_ine_imm(&b, idx_sz, 0), voff, fidx));
   xfb_store_u32(&b, out_vs_p, offsetof(struct panvk_gs_vs_params, base_instance), finst);

   /* Populate out_gs_params (struct panvk_gs_exec_params) */
   xfb_store_u32(&b, out_gs_p, offsetof(struct panvk_gs_exec_params, prims_per_inst), ppi);
   xfb_store_u32(&b, out_gs_p, offsetof(struct panvk_gs_exec_params, total_invocations), total_inv);
   xfb_store_u32(&b, out_gs_p, offsetof(struct panvk_gs_exec_params, has_restart_list), hrst);
   xfb_store_u32(&b, out_gs_p, offsetof(struct panvk_gs_exec_params, verts_per_inst), vcnt);

   /* Write indirect compute dispatch grids */
   nir_def *vs_wgs = nir_bcsel(&b, nir_ine_imm(&b, total_vsv, 0),
                               nir_ushr_imm(&b, nir_iadd_imm(&b, total_vsv, 63), 6),
                               nir_imm_int(&b, 0));
   nir_def *vs_y = nir_bcsel(&b, nir_ine_imm(&b, vs_wgs, 0), nir_imm_int(&b, 1), nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_vs_d, 0, vs_wgs);
   xfb_store_u32(&b, out_vs_d, 4, vs_y);
   xfb_store_u32(&b, out_vs_d, 8, vs_y);

   nir_def *gs_wgs = nir_bcsel(&b, nir_ine_imm(&b, total_inv, 0),
                               nir_ushr_imm(&b, nir_iadd_imm(&b, total_inv, 63), 6),
                               nir_imm_int(&b, 0));
   nir_def *gs_y = nir_bcsel(&b, nir_ine_imm(&b, gs_wgs, 0), nir_imm_int(&b, 1), nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_gs_d, 0, gs_wgs);
   xfb_store_u32(&b, out_gs_d, 4, gs_y);
   xfb_store_u32(&b, out_gs_d, 8, gs_y);

   /* Update pipeline statistics */
   nir_push_if(&b, nir_ine_imm(&b, st_iav, 0));
   nir_global_atomic(&b, 64, st_iav, nir_u2u64(&b, ia_v), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_iap, 0));
   nir_global_atomic(&b, 64, st_iap, nir_u2u64(&b, tip), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_vsi, 0));
   nir_global_atomic(&b, 64, st_vsi, nir_u2u64(&b, ia_v), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_gsi, 0));
   nir_global_atomic(&b, 64, st_gsi, nir_u2u64(&b, total_inv), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->gs.prep_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->gs.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static const struct panvk_shader_variant *
get_gs_compact_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->gs.compact_shader)))
      return panvk_shader_only_variant(
         container_of(dev->gs.compact_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->gs.lock);
   if (dev->gs.compact_shader) {
      simple_mtx_unlock(&dev->gs.lock);
      return panvk_shader_only_variant(
         container_of(dev->gs.compact_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_gs_compact");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0));

   nir_def *gs_p = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, gs_params_addr));
   nir_def *vtx_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, gs_vtx_buf_addr));
   nir_def *pidx_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, gs_prim_idx_addr));
   nir_def *pcnt_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, gs_prim_counts_addr));
   nir_def *out_ib = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, out_ib_addr));
   nir_def *out_ind = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, out_indirect_addr));
   nir_def *st_gsp = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, stat_gs_prims_addr));
   nir_def *st_ci = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, stat_clip_inv_addr));
   nir_def *st_cp = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, stat_clip_prims_addr));
   nir_def *st_pg = xfb_load_u64(&b, args, offsetof(struct panvk_gs_compact_args, prims_gen_query_addr));

   nir_def *max_ppi = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, max_out_prims_per_inv));
   nir_def *out_vpp = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, out_vpp));
   nir_def *stride_B = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, gs_out_stride_B));
   nir_def *max_oix = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, max_out_indices));
   nir_def *pos_off = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, pos_slot_off_B));
   nir_def *cull_off = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, cull_slot_off_B));
   nir_def *cull_base = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, cull_clip_base));
   nir_def *cull_cnt = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, cull_dist_count));
   nir_def *vp_off = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, vp_slot_off_B));
   nir_def *flt_vp = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, filter_vp_enable));
   nir_def *tgt_vp = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, target_vp_idx));
   nir_def *vp_cnt = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, vp_count));
   nir_def *poly_mode = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, poly_mode));
   nir_def *do_fc = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, do_face_cull));
   nir_def *front_cw = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, front_cw));
   nir_def *cull_f = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, cull_front));
   nir_def *cull_b = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, cull_back));
   nir_def *vp_flip = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, vp_flip_sign));
   nir_def *prov_last = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, provoking_last));
   nir_def *wr_stats = xfb_load_u32(&b, args, offsetof(struct panvk_gs_compact_args, write_stats));

   nir_def *total_inv = xfb_load_u32(&b, gs_p, offsetof(struct panvk_gs_exec_params, total_invocations));

   nir_variable *var_gid = nir_local_variable_create(b.impl, glsl_uint_type(), "gid");
   nir_variable *var_oc = nir_local_variable_create(b.impl, glsl_uint_type(), "oc");
   nir_variable *var_emitted = nir_local_variable_create(b.impl, glsl_uint_type(), "emitted");
   nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_oc, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_emitted, nir_imm_int(&b, 0), 0x1);

   nir_loop *gloop = nir_push_loop(&b);
   {
      nir_def *gid = nir_load_var(&b, var_gid);
      nir_push_if(&b, nir_uge(&b, gid, total_inv));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *cnt = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
      cnt = nir_umin(&b, cnt, max_ppi);
      nir_store_var(&b, var_emitted,
                    nir_iadd(&b, nir_load_var(&b, var_emitted), cnt), 0x1);

      nir_variable *var_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
      nir_store_var(&b, var_p, nir_imm_int(&b, 0), 0x1);
      nir_loop *ploop = nir_push_loop(&b);
      {
         nir_def *p = nir_load_var(&b, var_p);
         nir_push_if(&b, nir_uge(&b, p, cnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *p_slot = nir_iadd(&b, nir_imul(&b, gid, max_ppi), p);
         nir_def *src_ptr = nir_iadd(
            &b, pidx_buf,
            nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, p_slot, out_vpp), 4)));

         nir_def *v0 = nir_load_global(&b, 1, 32, src_ptr, .align_mul = 4);
         nir_def *v1_load = NULL;
         nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
         v1_load = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 4), .align_mul = 4);
         nir_pop_if(&b, NULL);
         nir_def *v1 = nir_if_phi(&b, v1_load, v0);

         nir_def *v2_load = NULL;
         nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
         v2_load = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 8), .align_mul = 4);
         nir_pop_if(&b, NULL);
         nir_def *v2 = nir_if_phi(&b, v2_load, v0);

         nir_variable *var_keep = nir_local_variable_create(b.impl, glsl_bool_type(), "keep");
         nir_store_var(&b, var_keep, nir_imm_true(&b), 0x1);

         /* Viewport filter */
         nir_push_if(&b, nir_ine_imm(&b, flt_vp, 0));
         {
            nir_def *pv_vtx = nir_bcsel(
               &b, nir_ine_imm(&b, prov_last, 0),
               nir_bcsel(&b, nir_ieq_imm(&b, out_vpp, 3), v2,
                         nir_bcsel(&b, nir_ieq_imm(&b, out_vpp, 2), v1, v0)),
               v0);
            nir_def *vp_ptr = nir_iadd(
               &b,
               nir_iadd(&b, vtx_buf,
                        nir_imul(&b, nir_u2u64(&b, pv_vtx), nir_u2u64(&b, stride_B))),
               nir_u2u64(&b, vp_off));
            nir_def *vp_val = nir_load_global(&b, 1, 32, vp_ptr, .align_mul = 4);
            vp_val = nir_bcsel(&b, nir_ult(&b, vp_val, vp_cnt), vp_val, nir_imm_int(&b, 0));
            nir_push_if(&b, nir_ine(&b, vp_val, tgt_vp));
            nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         /* CullDistance check */
         nir_push_if(&b, nir_iand(&b, nir_load_var(&b, var_keep),
                                  nir_ine_imm(&b, cull_cnt, 0)));
         {
            nir_variable *var_c = nir_local_variable_create(b.impl, glsl_uint_type(), "c");
            nir_store_var(&b, var_c, nir_imm_int(&b, 0), 0x1);
            nir_loop *cloop = nir_push_loop(&b);
            {
               nir_def *c = nir_load_var(&b, var_c);
               nir_push_if(&b, nir_uge(&b, c, cull_cnt));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_def *comb = nir_iadd(&b, cull_base, c);
               nir_def *coff = nir_iadd(&b, cull_off, nir_ishl_imm(&b, comb, 2));
               nir_def *c0 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v0), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *c1 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v1), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *c2 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v2), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *n0 = nir_flt(&b, c0, nir_imm_float(&b, 0.0f));
               nir_def *n1 = nir_bcsel(&b, nir_uge_imm(&b, out_vpp, 2),
                                       nir_flt(&b, c1, nir_imm_float(&b, 0.0f)),
                                       nir_imm_true(&b));
               nir_def *n2 = nir_bcsel(&b, nir_uge_imm(&b, out_vpp, 3),
                                       nir_flt(&b, c2, nir_imm_float(&b, 0.0f)),
                                       nir_imm_true(&b));
               nir_push_if(&b, nir_iand(&b, nir_iand(&b, n0, n1), n2));
               {
                  nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
                  nir_jump(&b, nir_jump_break);
               }
               nir_pop_if(&b, NULL);
               nir_store_var(&b, var_c, nir_iadd_imm(&b, c, 1), 0x1);
            }
            nir_pop_loop(&b, cloop);
         }
         nir_pop_if(&b, NULL);

         /* Face culling for non-solid triangle polygonMode */
         nir_push_if(&b, nir_iand(&b, nir_load_var(&b, var_keep),
                                  nir_ine_imm(&b, do_fc, 0)));
         {
            nir_def *p0 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v0), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *p1 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v1), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *p2 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v2), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *x0 = nir_channel(&b, p0, 0), *y0 = nir_channel(&b, p0, 1), *w0 = nir_channel(&b, p0, 3);
            nir_def *x1 = nir_channel(&b, p1, 0), *y1 = nir_channel(&b, p1, 1), *w1 = nir_channel(&b, p1, 3);
            nir_def *x2 = nir_channel(&b, p2, 0), *y2 = nir_channel(&b, p2, 1), *w2 = nir_channel(&b, p2, 3);
            nir_def *det = nir_fadd(
               &b,
               nir_fadd(&b,
                        nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x0, y1), nir_fmul(&b, x1, y0)), w2),
                        nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x1, y2), nir_fmul(&b, x2, y1)), w0)),
               nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x2, y0), nir_fmul(&b, x0, y2)), w1));
            det = nir_bcsel(&b, nir_ine_imm(&b, vp_flip, 0), nir_fneg(&b, det), det);
            nir_def *is_cw = nir_flt(&b, nir_imm_float(&b, 0.0f), det);
            nir_def *is_front = nir_bcsel(&b, nir_ine_imm(&b, front_cw, 0), is_cw, nir_inot(&b, is_cw));
            nir_def *culled = nir_bcsel(&b, is_front,
                                        nir_ine_imm(&b, cull_f, 0),
                                        nir_ine_imm(&b, cull_b, 0));
            nir_def *both = nir_iand(&b, nir_ine_imm(&b, cull_f, 0),
                                     nir_ine_imm(&b, cull_b, 0));
            nir_push_if(&b, nir_ior(&b, culled, both));
            nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         /* Emit surviving primitive indices */
         nir_push_if(&b, nir_load_var(&b, var_keep));
         {
            nir_def *oc = nir_load_var(&b, var_oc);
            nir_push_if(&b, nir_ieq_imm(&b, poly_mode, 1));
            {
               /* LINE mode for triangles: 3 edges = 6 indices */
               nir_push_if(&b, nir_uge(&b, max_oix, nir_iadd_imm(&b, oc, 6)));
               {
                  nir_def *dst = nir_iadd(&b, out_ib, nir_u2u64(&b, nir_ishl_imm(&b, oc, 2)));
                  nir_store_global(&b, nir_vec2(&b, v0, v1), dst, .align_mul = 4);
                  nir_store_global(&b, nir_vec2(&b, v1, v2), nir_iadd_imm(&b, dst, 8), .align_mul = 4);
                  nir_store_global(&b, nir_vec2(&b, v2, v0), nir_iadd_imm(&b, dst, 16), .align_mul = 4);
                  nir_store_var(&b, var_oc, nir_iadd_imm(&b, oc, 6), 0x1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_push_else(&b, NULL);
            {
               /* FILL (or POINT mode for triangles -> 3 points): emit out_vpp indices */
               nir_push_if(&b, nir_uge(&b, max_oix, nir_iadd(&b, oc, out_vpp)));
               {
                  nir_def *dst = nir_iadd(&b, out_ib, nir_u2u64(&b, nir_ishl_imm(&b, oc, 2)));
                  nir_store_global(&b, v0, dst, .align_mul = 4);
                  nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
                  nir_store_global(&b, v1, nir_iadd_imm(&b, dst, 4), .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
                  nir_store_global(&b, v2, nir_iadd_imm(&b, dst, 8), .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_store_var(&b, var_oc, nir_iadd(&b, oc, out_vpp), 0x1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, var_p, nir_iadd_imm(&b, p, 1), 0x1);
      }
      nir_pop_loop(&b, ploop);

      nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
   }
   nir_pop_loop(&b, gloop);

   nir_def *final_oc = nir_load_var(&b, var_oc);
   nir_def *total_emitted = nir_load_var(&b, var_emitted);

   /* Write VkDrawIndexedIndirectCommand */
   xfb_store_u32(&b, out_ind, 0, final_oc);
   xfb_store_u32(&b, out_ind, 4,
                 nir_bcsel(&b, nir_ine_imm(&b, final_oc, 0),
                           nir_imm_int(&b, 1), nir_imm_int(&b, 0)));
   xfb_store_u32(&b, out_ind, 8, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind, 12, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind, 16, nir_imm_int(&b, 0));

   nir_push_if(&b, nir_ine_imm(&b, wr_stats, 0));
   {
      nir_push_if(&b, nir_ine_imm(&b, st_gsp, 0));
      nir_global_atomic(&b, 64, st_gsp, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_ci, 0));
      nir_global_atomic(&b, 64, st_ci, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_cp, 0));
      nir_global_atomic(&b, 64, st_cp, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_pg, 0));
      nir_global_atomic(&b, 64, st_pg, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->gs.compact_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->gs.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static const struct panvk_shader_variant *
get_gs_xfb_prep_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->gs.xfb_prep_shader)))
      return panvk_shader_only_variant(
         container_of(dev->gs.xfb_prep_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->gs.lock);
   if (dev->gs.xfb_prep_shader) {
      simple_mtx_unlock(&dev->gs.lock);
      return panvk_shader_only_variant(
         container_of(dev->gs.xfb_prep_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_gs_xfb_prep");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0));

   nir_def *gs_p = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, gs_params_addr));
   nir_def *pidx_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, gs_prim_idx_addr));
   nir_def *pcnt_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, gs_prim_counts_addr));
   nir_def *counters_gpu = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, counters_gpu));
   nir_def *query_ptr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, xfb_query_ptr));
   nir_def *out_vidx = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, out_vtx_idx_addr));
   nir_def *out_cargs = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, out_copy_args_addr));
   nir_def *out_disp = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, out_dispatch_addr));

   nir_def *bufs_written = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, buffers_written));
   nir_def *max_ppi = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, max_out_prims_per_inv));
   nir_def *out_vpp = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, out_vpp));
   nir_def *max_ov = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, max_out_verts));
   nir_def *pg_query_ptr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, prims_gen_query_ptr));
   nir_def *stat_gs_prims = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, stat_gs_prims_addr));

   nir_def *total_inv = xfb_load_u32(&b, gs_p, offsetof(struct panvk_gs_exec_params, total_invocations));

   /* Pass 1: count total emitted primitives across all GS invocations */
   nir_variable *var_gid = nir_local_variable_create(b.impl, glsl_uint_type(), "gid");
   nir_variable *var_emitted = nir_local_variable_create(b.impl, glsl_uint_type(), "emitted");
   nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_emitted, nir_imm_int(&b, 0), 0x1);

   nir_loop *cnt_loop = nir_push_loop(&b);
   {
      nir_def *gid = nir_load_var(&b, var_gid);
      nir_push_if(&b, nir_uge(&b, gid, total_inv));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *cnt = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
      cnt = nir_umin(&b, cnt, max_ppi);
      nir_store_var(&b, var_emitted,
                    nir_iadd(&b, nir_load_var(&b, var_emitted), cnt), 0x1);
      nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
   }
   nir_pop_loop(&b, cnt_loop);

   nir_def *total_emitted = nir_load_var(&b, var_emitted);

   /* Compute how many complete primitives fit in all active XFB buffers */
   nir_variable *pw_v = nir_local_variable_create(b.impl, glsl_uint_type(), "pw");
   nir_variable *any_bound_v = nir_local_variable_create(b.impl, glsl_bool_type(), "any_bound");
   nir_store_var(&b, pw_v, total_emitted, 0x1);
   nir_store_var(&b, any_bound_v, nir_imm_false(&b), 0x1);

   nir_def *has_counters = nir_ine_imm(&b, counters_gpu, 0);
   nir_def *cur_offs[PANVK_MAX_XFB_BUFFERS];
   nir_def *baddrs[PANVK_MAX_XFB_BUFFERS];
   nir_def *bsizes[PANVK_MAX_XFB_BUFFERS];
   nir_def *bstrides[PANVK_MAX_XFB_BUFFERS];
   nir_def *bactive[PANVK_MAX_XFB_BUFFERS];

   for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      nir_def *co_load = NULL, *co_zero = NULL;
      nir_push_if(&b, has_counters);
      co_load = xfb_load_u32(&b, counters_gpu, i * 4);
      nir_push_else(&b, NULL);
      co_zero = nir_imm_int(&b, 0);
      nir_pop_if(&b, NULL);
      cur_offs[i] = nir_if_phi(&b, co_load, co_zero);

      baddrs[i] = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_prep_args, bound_addrs) + i * 8);
      bsizes[i] = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, bound_sizes) + i * 4);
      bstrides[i] = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_prep_args, strides) + i * 4);

      nir_def *is_written = nir_ine_imm(&b, nir_iand_imm(&b, bufs_written, BITFIELD_BIT(i)), 0);
      nir_def *has_buf = nir_ine_imm(&b, baddrs[i], 0);
      nir_def *has_stride = nir_ine_imm(&b, bstrides[i], 0);
      bactive[i] = nir_iand(&b, nir_iand(&b, is_written, has_buf),
                            nir_iand(&b, has_stride, has_counters));

      nir_push_if(&b, bactive[i]);
      {
         nir_store_var(&b, any_bound_v, nir_imm_true(&b), 0x1);
         nir_def *prim_bytes = nir_imul(&b, out_vpp, bstrides[i]);
         nir_def *avail = nir_bcsel(&b, nir_ult(&b, cur_offs[i], bsizes[i]),
                                    nir_isub(&b, bsizes[i], cur_offs[i]),
                                    nir_imm_int(&b, 0));
         nir_def *avail_prims = nir_udiv(&b, avail, prim_bytes);
         nir_store_var(&b, pw_v, nir_umin(&b, nir_load_var(&b, pw_v), avail_prims), 0x1);
      }
      nir_pop_if(&b, NULL);
   }

   nir_def *max_prims_cap = nir_udiv(&b, max_ov, out_vpp);
   nir_def *prims_written = nir_bcsel(
      &b, nir_load_var(&b, any_bound_v),
      nir_umin(&b, nir_load_var(&b, pw_v), max_prims_cap),
      nir_imm_int(&b, 0));
   nir_def *total_verts = nir_imul(&b, prims_written, out_vpp);

   /* Write effective buffer addresses into copy args and advance byte counters */
   for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      nir_def *eff_addr = nir_bcsel(
         &b, bactive[i],
         nir_iadd(&b, baddrs[i], nir_u2u64(&b, cur_offs[i])),
         nir_imm_int64(&b, 0));
      xfb_store_u64(&b, out_cargs,
                    offsetof(struct panvk_gs_xfb_copy_args, eff_buf_addrs) + i * 8,
                    eff_addr);
      nir_push_if(&b, bactive[i]);
      {
         nir_def *new_off =
            nir_iadd(&b, cur_offs[i], nir_imul(&b, total_verts, bstrides[i]));
         xfb_store_u32(&b, counters_gpu, i * 4, new_off);
      }
      nir_pop_if(&b, NULL);
   }
   xfb_store_u32(&b, out_cargs, offsetof(struct panvk_gs_xfb_copy_args, total_verts),
                 total_verts);

   /* Update transform feedback stream query (written, needed) */
   nir_push_if(&b, nir_ine_imm(&b, query_ptr, 0));
   {
      nir_def *old_w = xfb_load_u64(&b, query_ptr, 0);
      nir_def *old_n = xfb_load_u64(&b, query_ptr, 8);
      xfb_store_u64(&b, query_ptr, 0, nir_iadd(&b, old_w, nir_u2u64(&b, prims_written)));
      xfb_store_u64(&b, query_ptr, 8, nir_iadd(&b, old_n, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Update primitives generated query for non-rasterized streams */
   nir_push_if(&b, nir_ine_imm(&b, pg_query_ptr, 0));
   {
      nir_def *old_pg = xfb_load_u64(&b, pg_query_ptr, 0);
      xfb_store_u64(&b, pg_query_ptr, 0,
                    nir_iadd(&b, old_pg, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Update GS_PRIMITIVES pipeline statistic for non-rasterized streams */
   nir_push_if(&b, nir_ine_imm(&b, stat_gs_prims, 0));
   {
      nir_def *old_gp = xfb_load_u64(&b, stat_gs_prims, 0);
      xfb_store_u64(&b, stat_gs_prims, 0,
                    nir_iadd(&b, old_gp, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Pass 2: flatten first prims_written primitives' vertex indices */
   nir_push_if(&b, nir_ine_imm(&b, prims_written, 0));
   {
      nir_variable *var_op = nir_local_variable_create(b.impl, glsl_uint_type(), "op");
      nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_op, nir_imm_int(&b, 0), 0x1);

      nir_loop *gloop = nir_push_loop(&b);
      {
         nir_def *gid = nir_load_var(&b, var_gid);
         nir_def *op = nir_load_var(&b, var_op);
         nir_push_if(&b, nir_ior(&b, nir_uge(&b, gid, total_inv),
                                 nir_uge(&b, op, prims_written)));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *cnt = nir_load_global(
            &b, 1, 32,
            nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
            .align_mul = 4);
         cnt = nir_umin(&b, cnt, max_ppi);

         nir_variable *var_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
         nir_store_var(&b, var_p, nir_imm_int(&b, 0), 0x1);
         nir_loop *ploop = nir_push_loop(&b);
         {
            nir_def *p = nir_load_var(&b, var_p);
            nir_def *cur_op = nir_load_var(&b, var_op);
            nir_push_if(&b, nir_ior(&b, nir_uge(&b, p, cnt),
                                    nir_uge(&b, cur_op, prims_written)));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_def *p_slot = nir_iadd(&b, nir_imul(&b, gid, max_ppi), p);
            nir_def *src_ptr = nir_iadd(
               &b, pidx_buf,
               nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, p_slot, out_vpp), 4)));
            nir_def *dst_ptr = nir_iadd(
               &b, out_vidx,
               nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, cur_op, out_vpp), 4)));

            nir_def *v0 = nir_load_global(&b, 1, 32, src_ptr, .align_mul = 4);
            nir_store_global(&b, v0, dst_ptr, .align_mul = 4);
            nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
            {
               nir_def *v1 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 4), .align_mul = 4);
               nir_store_global(&b, v1, nir_iadd_imm(&b, dst_ptr, 4), .align_mul = 4);
            }
            nir_pop_if(&b, NULL);
            nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
            {
               nir_def *v2 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 8), .align_mul = 4);
               nir_store_global(&b, v2, nir_iadd_imm(&b, dst_ptr, 8), .align_mul = 4);
            }
            nir_pop_if(&b, NULL);

            nir_store_var(&b, var_op, nir_iadd_imm(&b, cur_op, 1), 0x1);
            nir_store_var(&b, var_p, nir_iadd_imm(&b, p, 1), 0x1);
         }
         nir_pop_loop(&b, ploop);

         nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
      }
      nir_pop_loop(&b, gloop);
   }
   nir_pop_if(&b, NULL);

   /* Dispatch at least 1 workgroup (gs_xfb_copy checks tid < total_verts) */
   nir_def *wg_x = nir_umax(&b, nir_ushr_imm(&b, nir_iadd_imm(&b, total_verts, 63), 6),
                            nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 0, wg_x);
   xfb_store_u32(&b, out_disp, 4, nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 8, nir_imm_int(&b, 1));

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->gs.xfb_prep_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->gs.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static const struct panvk_shader_variant *
get_gs_xfb_copy_shader(struct panvk_device *dev)
{
   if (likely(p_atomic_read(&dev->gs.xfb_copy_shader)))
      return panvk_shader_only_variant(
         container_of(dev->gs.xfb_copy_shader, struct panvk_shader, vk));

   simple_mtx_lock(&dev->gs.lock);
   if (dev->gs.xfb_copy_shader) {
      simple_mtx_unlock(&dev->gs.lock);
      return panvk_shader_only_variant(
         container_of(dev->gs.xfb_copy_shader, struct panvk_shader, vk));
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_gs_xfb_copy");
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0));
   nir_def *tid = nir_iadd(
      &b, nir_imul_imm(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), 64),
      nir_channel(&b, nir_load_local_invocation_id(&b), 0));
   nir_def *total_verts = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_copy_args, total_verts));

   nir_push_if(&b, nir_ult(&b, tid, total_verts));
   {
      nir_def *vtx_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_copy_args, gs_vtx_buf_addr));
      nir_def *vidx_buf = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_copy_args, vtx_idx_addr));
      nir_def *copies_addr = xfb_load_u64(&b, args, offsetof(struct panvk_gs_xfb_copy_args, copies_addr));
      nir_def *gs_stride = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_copy_args, gs_out_stride_B));
      nir_def *copy_cnt = xfb_load_u32(&b, args, offsetof(struct panvk_gs_xfb_copy_args, copy_count));

      nir_def *eff_addrs[PANVK_MAX_XFB_BUFFERS];
      nir_def *bstrides[PANVK_MAX_XFB_BUFFERS];
      for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
         eff_addrs[i] = xfb_load_u64(
            &b, args, offsetof(struct panvk_gs_xfb_copy_args, eff_buf_addrs) + i * 8);
         bstrides[i] = xfb_load_u32(
            &b, args, offsetof(struct panvk_gs_xfb_copy_args, strides) + i * 4);
      }

      nir_def *vtx_idx = nir_load_global(
         &b, 1, 32, nir_iadd(&b, vidx_buf, nir_u2u64(&b, nir_ishl_imm(&b, tid, 2))),
         .align_mul = 4);
      nir_def *src_vtx = nir_iadd(
         &b, vtx_buf, nir_imul(&b, nir_u2u64(&b, vtx_idx), nir_u2u64(&b, gs_stride)));

      nir_variable *var_ci = nir_local_variable_create(b.impl, glsl_uint_type(), "ci");
      nir_store_var(&b, var_ci, nir_imm_int(&b, 0), 0x1);

      nir_loop *cloop = nir_push_loop(&b);
      {
         nir_def *ci = nir_load_var(&b, var_ci);
         nir_push_if(&b, nir_uge(&b, ci, copy_cnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *entry_ptr =
            nir_iadd(&b, copies_addr, nir_u2u64(&b, nir_ishl_imm(&b, ci, 3)));
         nir_def *w0 = nir_load_global(&b, 1, 32, entry_ptr, .align_mul = 4);
         nir_def *w1 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, entry_ptr, 4), .align_mul = 4);

         nir_def *src_off = nir_iand_imm(&b, w0, 0xffff);
         nir_def *dst_off = nir_ushr_imm(&b, w0, 16);
         nir_def *buf_idx = nir_iand_imm(&b, w1, 0xff);
         nir_def *size_B = nir_iand_imm(&b, nir_ushr_imm(&b, w1, 8), 0xff);

         nir_def *dst_base = eff_addrs[0];
         nir_def *dst_stride = bstrides[0];
         for (unsigned i = 1; i < PANVK_MAX_XFB_BUFFERS; i++) {
            nir_def *m = nir_ieq_imm(&b, buf_idx, i);
            dst_base = nir_bcsel(&b, m, eff_addrs[i], dst_base);
            dst_stride = nir_bcsel(&b, m, bstrides[i], dst_stride);
         }

         nir_push_if(&b, nir_ine_imm(&b, dst_base, 0));
         {
            nir_def *dst_ptr = nir_iadd(
               &b,
               nir_iadd(&b, dst_base,
                        nir_imul(&b, nir_u2u64(&b, tid), nir_u2u64(&b, dst_stride))),
               nir_u2u64(&b, dst_off));
            nir_def *is_zero = nir_ieq_imm(&b, src_off, 0xffff);

            nir_push_if(&b, nir_ieq_imm(&b, size_B, 2));
            {
               nir_def *val_z = NULL, *val_l = NULL;
               nir_push_if(&b, is_zero);
               val_z = nir_imm_intN_t(&b, 0, 16);
               nir_push_else(&b, NULL);
               val_l = nir_load_global(
                  &b, 1, 16, nir_iadd(&b, src_vtx, nir_u2u64(&b, src_off)),
                  .align_mul = 2);
               nir_pop_if(&b, NULL);
               nir_def *v16 = nir_if_phi(&b, val_z, val_l);
               nir_store_global(&b, v16, dst_ptr, .align_mul = 2);
            }
            nir_push_else(&b, NULL);
            {
               nir_def *nwords = nir_ushr_imm(&b, size_B, 2);
               nir_variable *var_w = nir_local_variable_create(b.impl, glsl_uint_type(), "w");
               nir_store_var(&b, var_w, nir_imm_int(&b, 0), 0x1);
               nir_loop *wloop = nir_push_loop(&b);
               {
                  nir_def *w = nir_load_var(&b, var_w);
                  nir_push_if(&b, nir_uge(&b, w, nwords));
                  nir_jump(&b, nir_jump_break);
                  nir_pop_if(&b, NULL);

                  nir_def *w_off = nir_ishl_imm(&b, w, 2);
                  nir_def *val_z = NULL, *val_l = NULL;
                  nir_push_if(&b, is_zero);
                  val_z = nir_imm_int(&b, 0);
                  nir_push_else(&b, NULL);
                  val_l = nir_load_global(
                     &b, 1, 32,
                     nir_iadd(&b, src_vtx, nir_u2u64(&b, nir_iadd(&b, src_off, w_off))),
                     .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_def *v32 = nir_if_phi(&b, val_z, val_l);
                  nir_store_global(&b, v32, nir_iadd(&b, dst_ptr, nir_u2u64(&b, w_off)),
                                   .align_mul = 4);

                  nir_store_var(&b, var_w, nir_iadd_imm(&b, w, 1), 0x1);
               }
               nir_pop_loop(&b, wloop);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, var_ci, nir_iadd_imm(&b, ci, 1), 0x1);
      }
      nir_pop_loop(&b, cloop);
   }
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;

   struct panvk_shader *shader = NULL;
   VkResult res = panvk_per_arch(create_shader)(dev, b.shader, &shader);
   ralloc_free(b.shader);
   if (res == VK_SUCCESS) {
      assert(shader->variants[0].fau.sysval_count == 0 &&
             BITSET_TEST(shader->variants[0].fau.used_push_consts, 0));
      p_atomic_set(&dev->gs.xfb_copy_shader, &shader->vk);
   }
   simple_mtx_unlock(&dev->gs.lock);

   return shader ? panvk_shader_only_variant(shader) : NULL;
}

static uint32_t
gs_decomposed_prims_upper(enum mesa_prim prim, uint32_t vtx_count)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      return vtx_count;
   case MESA_PRIM_LINES:
      return vtx_count / 2u;
   case MESA_PRIM_LINE_STRIP:
      return vtx_count >= 2u ? vtx_count - 1u : 0u;
   case MESA_PRIM_TRIANGLES:
      return vtx_count / 3u;
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
      return vtx_count >= 3u ? vtx_count - 2u : 0u;
   case MESA_PRIM_LINES_ADJACENCY:
      return vtx_count / 4u;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return vtx_count >= 4u ? vtx_count - 3u : 0u;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return vtx_count / 6u;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return vtx_count >= 6u ? (vtx_count - 4u) / 2u : 0u;
   default:
      return 0u;
   }
}

struct panvk_tess_to_gs_in {
   uint64_t tess_params_gpu;
   uint64_t out_draw_gpu;
   uint64_t outputs_mask;
   uint32_t out_stride_B;
   enum mesa_prim in_prim;
};

static void
launch_gs_draw_one_ex(struct panvk_cmd_buffer *cmdbuf,
                      const struct panvk_draw_info *draw,
                      uint64_t indirect_addr,
                      uint32_t draw_id,
                      uint32_t view_idx,
                      struct panvk_shader_desc_state orig_vs_desc,
                      struct panvk_shader_desc_state orig_gs_desc,
                      const struct panvk_tess_to_gs_in *tess_in)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader *vs_shader = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader *gs_shader = cmdbuf->state.gfx.gs.shader;
   const struct panvk_shader_variant *vs_gs_in =
      tess_in ? NULL : panvk_shader_gs_in_variant(vs_shader);
   const struct panvk_shader_variant *gs_cs =
      panvk_shader_gs_cs_variant(gs_shader);
   const struct panvk_shader_variant *prep_cs = get_gs_prep_shader(dev);
   const struct panvk_shader_variant *compact_cs = get_gs_compact_shader(dev);
   if ((!tess_in && !vs_gs_in) || !gs_cs || !prep_cs || !compact_cs)
      return;

   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs = &dyns->rs;
   const bool flatshade_first =
      rs->provoking_vertex == VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;

   const enum mesa_prim in_prim = tess_in ? tess_in->in_prim : draw->prim;
   const uint32_t in_vpp = mesa_vertices_per_prim(in_prim);
   const enum mesa_prim out_prim_base =
      (enum mesa_prim)gs_shader->gs.reduced_out_prim;
   const uint32_t out_vpp = mesa_vertices_per_prim(out_prim_base);
   const uint32_t max_verts_per_inv = MAX2(gs_shader->gs.vertices_out, 1u);
   const uint32_t max_out_prims_per_inv =
      gs_shader->gs.vertices_out >= out_vpp
         ? (uint32_t)(gs_shader->gs.vertices_out - out_vpp + 1u)
         : 0u;
   const uint32_t gs_invocations = MAX2(gs_shader->gs.invocations, 1u);
   const uint64_t vs_outputs_mask =
      tess_in ? tess_in->outputs_mask : vs_shader->vs_gs_outputs_mask;
   const uint32_t vs_out_stride_B =
      tess_in ? MAX2(tess_in->out_stride_B, 16u)
              : MAX2(util_bitcount64(vs_shader->vs_gs_outputs_mask), 1u) * 16u;
   const uint32_t gs_out_stride_B = MAX2(gs_shader->gs.out_stride_B, 16u);
   const uint8_t active_stream_mask = gs_shader->gs.active_stream_mask ?: 1u;
   const uint32_t rast_stream =
      rs->rasterization_stream < PANVK_MAX_XFB_STREAMS
         ? rs->rasterization_stream
         : 0u;
   const bool rast_stream_active =
      (active_stream_mask & BITFIELD_BIT(rast_stream)) != 0;
   const uint32_t num_streams = MAX2(util_last_bit(active_stream_mask), 1u);

   if (tess_in)
      indirect_addr = tess_in->out_draw_gpu;

   const bool is_indirect = indirect_addr != 0;
   uint32_t max_vs_verts, max_in_prims;
   if (!is_indirect) {
      uint32_t vcnt = draw->vertex.count;
      uint32_t icnt = draw->instance.count;
      if (vcnt == 0 || icnt == 0)
         return;
      uint64_t total_v64 = (uint64_t)vcnt * icnt;
      uint32_t ppi = gs_decomposed_prims_upper(in_prim, vcnt);
      uint64_t total_p64 = (uint64_t)ppi * icnt;
      max_vs_verts = (uint32_t)MIN2(total_v64, 1u << 20);
      max_in_prims = (uint32_t)MAX2(MIN2(total_p64, 1u << 19), 1u);
   } else if (tess_in) {
      max_vs_verts = 131072;
      max_in_prims = 65536;
   } else {
      max_vs_verts = 65536;
      max_in_prims = 32768;
   }

   uint64_t max_total_inv64 = (uint64_t)max_in_prims * gs_invocations;
   if (max_total_inv64 > (1u << 19)) {
      max_in_prims = MAX2((1u << 19) / gs_invocations, 1u);
      max_total_inv64 = (uint64_t)max_in_prims * gs_invocations;
   }
   uint32_t max_total_inv = (uint32_t)MAX2(max_total_inv64, 1u);
   uint64_t max_gs_verts64 = (uint64_t)max_total_inv * max_verts_per_inv;
   /* Cap GS output vertex buffer to 64 MiB per draw across all active streams */
   if (max_gs_verts64 * gs_out_stride_B * num_streams > (64ull << 20)) {
      uint32_t cap_inv =
         (uint32_t)MAX2((64ull << 20) / ((uint64_t)max_verts_per_inv * gs_out_stride_B * num_streams), 1u);
      max_total_inv = MIN2(max_total_inv, cap_inv);
      max_in_prims = MAX2(max_total_inv / gs_invocations, 1u);
      max_total_inv = max_in_prims * gs_invocations;
      max_gs_verts64 = (uint64_t)max_total_inv * max_verts_per_inv;
   }

   const bool non_solid_tri =
      !rs->rasterizer_discard_enable &&
      rs->polygon_mode != VK_POLYGON_MODE_FILL &&
      out_prim_base == MESA_PRIM_TRIANGLES;
   const uint32_t poly_mode =
      !non_solid_tri ? 0u
                     : (rs->polygon_mode == VK_POLYGON_MODE_LINE ? 1u : 2u);
   const enum mesa_prim final_prim =
      poly_mode == 1u ? MESA_PRIM_LINES
                      : (poly_mode == 2u ? MESA_PRIM_POINTS : out_prim_base);
   const uint32_t final_vpp = poly_mode == 1u ? 6u : out_vpp;

   const bool has_multi_vp =
      !rs->rasterizer_discard_enable &&
      gs_shader->writes_viewport &&
      gs_shader->gs.vp_slot_off != 0xff &&
      dyns->vp.viewport_count > 1;
   const uint32_t vp_iters = has_multi_vp ? dyns->vp.viewport_count : 1u;

   uint64_t vs_out_bytes =
      tess_in ? 16u : ((uint64_t)max_vs_verts * vs_out_stride_B);
   uint64_t gs_vtx_bytes = ALIGN_POT(MAX2(max_gs_verts64 * gs_out_stride_B, 16u), 16u);
   uint64_t max_out_prims_total =
      (uint64_t)max_total_inv * MAX2(max_out_prims_per_inv, 1u);
   uint64_t gs_pidx_bytes =
      ALIGN_POT(MAX2(max_out_prims_total * out_vpp * sizeof(uint32_t), 16u), 16u);
   uint64_t gs_pcnt_bytes =
      ALIGN_POT(MAX2((uint64_t)max_total_inv * sizeof(uint32_t), 16u), 16u);
   uint64_t final_ib_bytes = max_out_prims_total * final_vpp * sizeof(uint32_t);
   const bool need_rst_buf =
      !tess_in && draw->index.index_size && draw->index.restart_enable;
   uint64_t in_pidx_bytes =
      need_rst_buf ? ((uint64_t)max_in_prims * in_vpp * sizeof(uint32_t)) : 16u;

   struct pan_ptr vs_out_mem = panvk_cmd_alloc_dev_mem(cmdbuf, desc, vs_out_bytes, 16);
   struct pan_ptr gs_vtx_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, gs_vtx_bytes * num_streams, 16);
   struct pan_ptr gs_pidx_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, gs_pidx_bytes * num_streams, 16);
   struct pan_ptr gs_pcnt_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, gs_pcnt_bytes * num_streams, 16);
   struct pan_ptr in_pidx_mem = panvk_cmd_alloc_dev_mem(cmdbuf, desc, in_pidx_bytes, 16);
   struct pan_ptr vs_params_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(struct panvk_gs_vs_params), 16);
   struct pan_ptr gs_params_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(struct panvk_gs_exec_params), 16);
   struct pan_ptr vs_disp_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
   struct pan_ptr gs_disp_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
   struct pan_ptr prep_args_mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(struct panvk_gs_prep_args), 16);

   if (!vs_out_mem.gpu || !gs_vtx_mem.gpu || !gs_pidx_mem.gpu ||
       !gs_pcnt_mem.gpu || !in_pidx_mem.gpu || !vs_params_mem.gpu ||
       !gs_params_mem.gpu || !vs_disp_mem.gpu || !gs_disp_mem.gpu ||
       !prep_args_mem.gpu)
      return;

   /* Initialize static fields of panvk_gs_vs_params */
   struct panvk_gs_vs_params *vsp = vs_params_mem.cpu;
   memset(vsp, 0, sizeof(*vsp));
   if (!tess_in) {
      vsp->index_buf_addr = draw->index.buffer_dev_addr;
      vsp->out_vtx_buf_addr = vs_out_mem.gpu;
      vsp->index_size = draw->index.index_size;
      vsp->index_buf_size = draw->index.buffer_size;
      vsp->draw_id = draw_id;
      vsp->view_index = view_idx;
      vsp->restart_enable = draw->index.restart_enable ? 1u : 0u;
      uint32_t per_inst_mask = 0;
      const struct vk_vertex_input_state *vi = dyns->vi;
      u_foreach_bit(i, vi->attributes_valid) {
         if (vi->bindings[vi->attributes[i].binding].input_rate ==
             VK_VERTEX_INPUT_RATE_INSTANCE)
            per_inst_mask |= BITFIELD_BIT(i);
      }
      vsp->per_instance_attrib_mask = per_inst_mask;
   }

   /* Initialize static fields of panvk_gs_exec_params */
   struct panvk_gs_exec_params *gsp = gs_params_mem.cpu;
   memset(gsp, 0, sizeof(*gsp));
   gsp->vs_out_buf_addr = vs_out_mem.gpu;
   gsp->vs_outputs_mask = vs_outputs_mask;
   gsp->in_prim_idx_addr = tess_in ? tess_in->tess_params_gpu : in_pidx_mem.gpu;
   gsp->gs_vtx_buf_addr = gs_vtx_mem.gpu;
   gsp->gs_prim_idx_addr = gs_pidx_mem.gpu;
   gsp->gs_prim_counts_addr = gs_pcnt_mem.gpu;
   gsp->vs_out_stride_B = vs_out_stride_B;
   gsp->topo_mode = (uint32_t)in_prim;
   gsp->flatshade_first = flatshade_first ? 1u : 0u;
   gsp->view_index = view_idx;
   gsp->in_verts_per_prim = in_vpp;
   gsp->tess_prim_id_mode = tess_in ? 1u : 0u;
   gsp->stream_vtx_stride_B = gs_vtx_bytes;
   gsp->stream_pidx_stride_B = gs_pidx_bytes;
   gsp->stream_pcnt_stride_B = gs_pcnt_bytes;

   const bool stats_on =
      cmdbuf->state.pipeline_stats.meta_depth == 0 &&
      !cmdbuf->state.gfx.vk_meta &&
      (cmdbuf->state.pipeline_stats.active ||
       cmdbuf->state.pipeline_stats.inherited);

   struct panvk_gs_prep_args *pargs = prep_args_mem.cpu;
   memset(pargs, 0, sizeof(*pargs));
   pargs->indirect_draw_addr = indirect_addr;
   pargs->draw_count_addr = tess_in ? 0 : draw->indirect.count_buffer_dev_addr;
   pargs->index_buf_addr = tess_in ? 0 : draw->index.buffer_dev_addr;
   pargs->in_prim_idx_addr = in_pidx_mem.gpu;
   pargs->out_vs_params_addr = vs_params_mem.gpu;
   pargs->out_gs_params_addr = gs_params_mem.gpu;
   pargs->out_vs_disp_addr = vs_disp_mem.gpu;
   pargs->out_gs_disp_addr = gs_disp_mem.gpu;
   if (stats_on && !cmdbuf->state.pipeline_stats.inherited) {
      if (!tess_in) {
         pargs->stat_ia_verts_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_IA_VERTICES];
         pargs->stat_ia_prims_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_IA_PRIMITIVES];
         pargs->stat_vs_inv_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_VS_INVOCATIONS];
      }
      pargs->stat_gs_inv_addr =
         cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_GS_INVOCATIONS];
   }
   pargs->topo = (uint32_t)in_prim;
   pargs->index_size = tess_in ? 0 : draw->index.index_size;
   pargs->index_buf_size = tess_in ? 0 : draw->index.buffer_size;
   pargs->restart_enable = need_rst_buf ? 1u : 0u;
   pargs->direct_vtx_count = draw->vertex.count;
   pargs->direct_inst_count = draw->instance.count;
   pargs->direct_first_index =
      draw->index.index_size ? draw->index.offset : (uint32_t)draw->vertex.base;
   pargs->direct_vtx_offset = draw->index.index_size ? draw->vertex.base : 0;
   pargs->direct_first_inst = draw->instance.base;
   pargs->draw_id = draw_id;
   pargs->gs_invocations = gs_invocations;
   pargs->flatshade_first = flatshade_first ? 1u : 0u;
   pargs->max_vs_verts = max_vs_verts;
   pargs->max_in_prims = max_in_prims;
   pargs->in_verts_per_prim = in_vpp;

   if (stats_on && cmdbuf->state.pipeline_stats.inherited) {
      struct cs_builder *cb =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      struct cs_index dst = cs_scratch_reg64(cb, 0);
      struct cs_index tmp = cs_scratch_reg64(cb, 2);
      cs_move64_to(cb, dst, prep_args_mem.gpu);
      static const struct {
         uint32_t stat;
         uint32_t off;
      } prep_stats[] = {
         { PANVK_PIPELINE_STAT_IA_VERTICES,
           offsetof(struct panvk_gs_prep_args, stat_ia_verts_addr) },
         { PANVK_PIPELINE_STAT_IA_PRIMITIVES,
           offsetof(struct panvk_gs_prep_args, stat_ia_prims_addr) },
         { PANVK_PIPELINE_STAT_VS_INVOCATIONS,
           offsetof(struct panvk_gs_prep_args, stat_vs_inv_addr) },
         { PANVK_PIPELINE_STAT_GS_INVOCATIONS,
           offsetof(struct panvk_gs_prep_args, stat_gs_inv_addr) },
      };
      unsigned start_si = tess_in ? 3u : 0u;
      for (unsigned si = start_si; si < ARRAY_SIZE(prep_stats); si++) {
         cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                      offsetof(struct panvk_cs_subqueue_context,
                               pipeline_stat_addrs[prep_stats[si].stat]));
         cs_store64(cb, tmp, dst, prep_stats[si].off);
      }
      cs_flush_stores(cb);
   }

   /* Pass 1: gs_prep */
   dispatch_xfb_internal_cs(cmdbuf, prep_cs, prep_args_mem.gpu);
   poly_emit_cs_barrier(
      cmdbuf,
      VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 2: VS compute shader (or link TES CS output buffer) */
   uint64_t saved_xfb_params = cmdbuf->state.gfx.sysvals.vs.xfb_params;
   if (tess_in) {
      struct cs_builder *cb =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      struct cs_index src = cs_scratch_reg64(cb, 0);
      struct cs_index dst = cs_scratch_reg64(cb, 2);
      struct cs_index val = cs_scratch_reg64(cb, 4);
      cs_move64_to(cb, src, tess_in->tess_params_gpu);
      cs_load64_to(cb, val, src,
                   offsetof(struct panlib_tess_params, tes_out_buf_addr));
      cs_move64_to(cb, dst, gs_params_mem.gpu);
      cs_store64(cb, val, dst,
                 offsetof(struct panvk_gs_exec_params, vs_out_buf_addr));
      cs_flush_stores(cb);
   } else if (panvk_priv_mem_check_alloc(vs_gs_in->spd)) {
      cmdbuf->state.gfx.sysvals.vs.xfb_params = vs_params_mem.gpu;
      struct panvk_dispatch_info vs_disp_info = {
         .indirect.buffer_dev_addr = vs_disp_mem.gpu,
         .barrier = PANVK_CSF_BARRIER_WAIT,
      };
      launch_gfx_cs(cmdbuf, vs_gs_in, &orig_vs_desc, 0, &vs_disp_info);
      poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT);
   }

   /* Pass 3: GS compute shader (PANVK_GS_VARIANT_CS) */
   cmdbuf->state.gfx.sysvals.vs.xfb_params = gs_params_mem.gpu;
   struct panvk_dispatch_info gs_disp_info = {
      .indirect.buffer_dev_addr = gs_disp_mem.gpu,
      .barrier = PANVK_CSF_BARRIER_WAIT,
   };
   launch_gfx_cs(cmdbuf, gs_cs, &orig_gs_desc, 0, &gs_disp_info);
   poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 3b: Per-stream GS Transform Feedback capture & queries (before culling/discard) */
   const bool xfb_active = cmdbuf->state.gfx.xfb.active;
   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;

      uint32_t s_copy_count = 0;
      if (xfb_active && gs_shader->xfb.stream_buffers[s] &&
          gs_shader->gs_xfb_copy_count > 0) {
         for (uint32_t ci = 0; ci < gs_shader->gs_xfb_copy_count; ci++) {
            if (gs_shader->gs_xfb_copies[ci].stream == s)
               s_copy_count++;
         }
      }

      const bool s_xfb_writes = s_copy_count > 0;
      const bool handled_by_compact = (s == rast_stream && rast_stream_active);
      const uint64_t s_xfb_query_ptr = cmdbuf->state.gfx.xfb_query.ptr[s];
      const uint64_t s_pg_query_ptr =
         !handled_by_compact ? cmdbuf->state.gfx.prims_generated_query[s].ptr : 0;
      const bool s_gs_prim_stat = !handled_by_compact && stats_on;

      if (!s_xfb_writes && !s_xfb_query_ptr && !s_pg_query_ptr && !s_gs_prim_stat)
         continue;

      const struct panvk_shader_variant *xfb_prep_cs =
         get_gs_xfb_prep_shader(dev);
      const struct panvk_shader_variant *xfb_copy_cs =
         s_xfb_writes ? get_gs_xfb_copy_shader(dev) : NULL;
      if (!xfb_prep_cs)
         continue;

      uint64_t s_vtx_addr = gs_vtx_mem.gpu + s * gs_vtx_bytes;
      uint64_t s_pidx_addr = gs_pidx_mem.gpu + s * gs_pidx_bytes;
      uint64_t s_pcnt_addr = gs_pcnt_mem.gpu + s * gs_pcnt_bytes;

      uint64_t xfb_max_verts64 = max_out_prims_total * out_vpp;
      uint32_t xfb_max_verts =
         (uint32_t)MIN2(MAX2(xfb_max_verts64, 1u), UINT32_MAX);
      uint64_t xfb_vidx_bytes =
         s_xfb_writes ? ((uint64_t)xfb_max_verts * sizeof(uint32_t)) : 16u;
      struct pan_ptr xfb_vidx_mem =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, xfb_vidx_bytes, 16);
      struct pan_ptr xfb_pargs_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_gs_xfb_prep_args), 16);
      struct pan_ptr xfb_cargs_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_gs_xfb_copy_args), 16);
      struct pan_ptr xfb_disp_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
      struct pan_ptr xfb_copies_mem = {0};
      if (s_xfb_writes) {
         size_t copies_sz =
            (size_t)s_copy_count * sizeof(struct panvk_gs_xfb_copy);
         xfb_copies_mem = panvk_cmd_alloc_dev_mem(cmdbuf, desc, copies_sz, 16);
         if (xfb_copies_mem.cpu) {
            struct panvk_gs_xfb_copy *dst = xfb_copies_mem.cpu;
            uint32_t di = 0;
            for (uint32_t ci = 0; ci < gs_shader->gs_xfb_copy_count; ci++) {
               if (gs_shader->gs_xfb_copies[ci].stream == s)
                  dst[di++] = gs_shader->gs_xfb_copies[ci];
            }
         }
      }

      if (xfb_vidx_mem.gpu && xfb_pargs_mem.gpu && xfb_cargs_mem.gpu &&
          xfb_disp_mem.gpu && (!s_xfb_writes || xfb_copies_mem.gpu)) {
         struct panvk_gs_xfb_copy_args *xcargs = xfb_cargs_mem.cpu;
         memset(xcargs, 0, sizeof(*xcargs));
         xcargs->gs_vtx_buf_addr = s_vtx_addr;
         xcargs->vtx_idx_addr = xfb_vidx_mem.gpu;
         xcargs->copies_addr = xfb_copies_mem.gpu;
         for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++)
            xcargs->strides[i] = gs_shader->xfb.strides[i];
         xcargs->gs_out_stride_B = gs_out_stride_B;
         xcargs->copy_count = s_copy_count;

         struct panvk_gs_xfb_prep_args *xpargs = xfb_pargs_mem.cpu;
         memset(xpargs, 0, sizeof(*xpargs));
         xpargs->gs_params_addr = gs_params_mem.gpu;
         xpargs->gs_prim_idx_addr = s_pidx_addr;
         xpargs->gs_prim_counts_addr = s_pcnt_addr;
         xpargs->counters_gpu = cmdbuf->state.gfx.xfb.counters_gpu;
         for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
            xpargs->bound_addrs[i] = cmdbuf->state.gfx.xfb.bufs[i].addr;
            xpargs->bound_sizes[i] = cmdbuf->state.gfx.xfb.bufs[i].size;
            xpargs->strides[i] = gs_shader->xfb.strides[i];
         }
         xpargs->xfb_query_ptr = s_xfb_query_ptr;
         xpargs->out_vtx_idx_addr = xfb_vidx_mem.gpu;
         xpargs->out_copy_args_addr = xfb_cargs_mem.gpu;
         xpargs->out_dispatch_addr = xfb_disp_mem.gpu;
         xpargs->buffers_written =
            s_xfb_writes ? gs_shader->xfb.stream_buffers[s] : 0u;
         xpargs->max_out_prims_per_inv = max_out_prims_per_inv;
         xpargs->out_vpp = out_vpp;
         xpargs->max_out_verts = xfb_max_verts;
         xpargs->prims_gen_query_ptr = s_pg_query_ptr;
         if (s_gs_prim_stat && !cmdbuf->state.pipeline_stats.inherited) {
            xpargs->stat_gs_prims_addr =
               cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_GS_PRIMITIVES];
         }

         if (s_gs_prim_stat && cmdbuf->state.pipeline_stats.inherited) {
            struct cs_builder *cb =
               panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
            struct cs_index dst = cs_scratch_reg64(cb, 0);
            struct cs_index tmp = cs_scratch_reg64(cb, 2);
            cs_move64_to(cb, dst, xfb_pargs_mem.gpu);
            cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                         offsetof(struct panvk_cs_subqueue_context,
                                  pipeline_stat_addrs[PANVK_PIPELINE_STAT_GS_PRIMITIVES]));
            cs_store64(cb, tmp, dst,
                       offsetof(struct panvk_gs_xfb_prep_args, stat_gs_prims_addr));
            cs_flush_stores(cb);
         }

         dispatch_xfb_internal_cs(cmdbuf, xfb_prep_cs, xfb_pargs_mem.gpu);

         if (s_xfb_writes && xfb_copy_cs) {
            poly_emit_cs_barrier(
               cmdbuf,
               VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                  VK_ACCESS_2_SHADER_READ_BIT);
            dispatch_xfb_internal_cs_ex(cmdbuf, xfb_copy_cs,
                                        xfb_cargs_mem.gpu,
                                        xfb_disp_mem.gpu);
         }
      }
   }

   /* Pass 4 + 5: Compact + IDVS rasterize (per-viewport if multi-viewport) */
   uint64_t saved_gs_out_buf = cmdbuf->state.gfx.sysvals.vs.gs_out_buf;
   const uint64_t rast_vtx_addr = gs_vtx_mem.gpu + rast_stream * gs_vtx_bytes;
   const uint64_t rast_pidx_addr = gs_pidx_mem.gpu + rast_stream * gs_pidx_bytes;
   const uint64_t rast_pcnt_addr = gs_pcnt_mem.gpu + rast_stream * gs_pcnt_bytes;
   cmdbuf->state.gfx.sysvals.vs.gs_out_buf = rast_vtx_addr;

   const bool has_cull =
      gs_shader->cull_dist_count > 0 && gs_shader->gs.cull_slot_off != 0xff;
   const bool do_face_cull =
      non_solid_tri && rs->cull_mode != VK_CULL_MODE_NONE;

   for (uint32_t k = 0; rast_stream_active && k < vp_iters; k++) {
      struct pan_ptr out_ib =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, MAX2(final_ib_bytes, 16u), 16);
      struct pan_ptr out_ind = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 16);
      struct pan_ptr cargs_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_gs_compact_args), 16);
      if (!out_ib.gpu || !out_ind.gpu || !cargs_mem.gpu)
         break;

      const VkViewport *vp =
         &dyns->vp.viewports[k < dyns->vp.viewport_count ? k : 0];
      bool vp_flip_sign = (vp->width * vp->height) < 0.0f;

      struct panvk_gs_compact_args *cargs = cargs_mem.cpu;
      memset(cargs, 0, sizeof(*cargs));
      cargs->gs_params_addr = gs_params_mem.gpu;
      cargs->gs_vtx_buf_addr = rast_vtx_addr;
      cargs->gs_prim_idx_addr = rast_pidx_addr;
      cargs->gs_prim_counts_addr = rast_pcnt_addr;
      cargs->out_ib_addr = out_ib.gpu;
      cargs->out_indirect_addr = out_ind.gpu;
      if (k == 0 &&
          (stats_on ||
           cmdbuf->state.gfx.prims_generated_query[rast_stream].ptr != 0)) {
         if (stats_on && !cmdbuf->state.pipeline_stats.inherited) {
            cargs->stat_gs_prims_addr =
               cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_GS_PRIMITIVES];
            if (!rs->rasterizer_discard_enable) {
               cargs->stat_clip_inv_addr =
                  cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS];
               cargs->stat_clip_prims_addr =
                  cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES];
            }
         }
         cargs->prims_gen_query_addr =
            cmdbuf->state.gfx.prims_generated_query[rast_stream].ptr;
         cargs->write_stats = 1u;
      }
      cargs->max_out_prims_per_inv = max_out_prims_per_inv;
      cargs->out_vpp = out_vpp;
      cargs->gs_out_stride_B = gs_out_stride_B;
      cargs->max_out_indices = (uint32_t)MIN2(max_out_prims_total * final_vpp, UINT32_MAX);
      cargs->pos_slot_off_B = (uint32_t)gs_shader->gs.pos_slot_off * 16u;
      cargs->cull_slot_off_B =
         has_cull ? (uint32_t)gs_shader->gs.cull_slot_off * 16u : 0u;
      cargs->cull_clip_base =
         (has_cull && gs_shader->gs.cull_in_clip_slot) ? gs_shader->clip_dist_count : 0u;
      cargs->cull_dist_count = has_cull ? gs_shader->cull_dist_count : 0u;
      cargs->vp_slot_off_B =
         has_multi_vp ? (uint32_t)gs_shader->gs.vp_slot_off * 16u : 0u;
      cargs->filter_vp_enable = has_multi_vp ? 1u : 0u;
      cargs->target_vp_idx = k;
      cargs->vp_count = vp_iters;
      cargs->poly_mode = poly_mode;
      cargs->do_face_cull = do_face_cull ? 1u : 0u;
      cargs->front_cw = rs->front_face == VK_FRONT_FACE_CLOCKWISE ? 1u : 0u;
      cargs->cull_front = (rs->cull_mode & VK_CULL_MODE_FRONT_BIT) ? 1u : 0u;
      cargs->cull_back = (rs->cull_mode & VK_CULL_MODE_BACK_BIT) ? 1u : 0u;
      cargs->vp_flip_sign = vp_flip_sign ? 1u : 0u;
      cargs->provoking_last = flatshade_first ? 0u : 1u;

      if (k == 0 && stats_on && cmdbuf->state.pipeline_stats.inherited) {
         struct cs_builder *cb =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
         struct cs_index dst = cs_scratch_reg64(cb, 0);
         struct cs_index tmp = cs_scratch_reg64(cb, 2);
         cs_move64_to(cb, dst, cargs_mem.gpu);
         cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                      offsetof(struct panvk_cs_subqueue_context,
                               pipeline_stat_addrs[PANVK_PIPELINE_STAT_GS_PRIMITIVES]));
         cs_store64(cb, tmp, dst,
                    offsetof(struct panvk_gs_compact_args, stat_gs_prims_addr));
         if (!rs->rasterizer_discard_enable) {
            cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                         offsetof(struct panvk_cs_subqueue_context,
                                  pipeline_stat_addrs[PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS]));
            cs_store64(cb, tmp, dst,
                       offsetof(struct panvk_gs_compact_args, stat_clip_inv_addr));
            cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                         offsetof(struct panvk_cs_subqueue_context,
                                  pipeline_stat_addrs[PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES]));
            cs_store64(cb, tmp, dst,
                       offsetof(struct panvk_gs_compact_args, stat_clip_prims_addr));
         }
         cs_flush_stores(cb);
      }

      dispatch_xfb_internal_cs(cmdbuf, compact_cs, cargs_mem.gpu);

      if (rs->rasterizer_discard_enable)
         break;

      poly_emit_cs_barrier(
         cmdbuf,
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
            VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
            VK_ACCESS_2_SHADER_READ_BIT);

      if (has_multi_vp) {
         cmdbuf->state.gfx.active_vp_idx = k;
         BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                    MESA_VK_DYNAMIC_VP_VIEWPORTS);
         BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                    MESA_VK_DYNAMIC_VP_SCISSORS);
         gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
      }

      struct panvk_draw_info rast_draw = {
         .index = {
            .buffer_dev_addr = out_ib.gpu,
            .buffer_size = (uint32_t)MIN2(MAX2(final_ib_bytes, 16u), UINT32_MAX),
            .index_size = sizeof(uint32_t),
            .offset = 0,
            .restart_enable = false,
         },
         .indirect = {
            .buffer_dev_addr = out_ind.gpu,
            .draw_count = 1,
            .stride = sizeof(VkDrawIndexedIndirectCommand),
         },
         .prim = final_prim,
         .draw_id = draw_id,
         .use_layer_for_multiview = cmdbuf->state.gfx.render.view_mask != 0,
      };

      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      if (rast_draw.use_layer_for_multiview)
         gfx_state_set_dirty(cmdbuf, IDVS);
      if (prepare_descs(cmdbuf, &rast_draw) != VK_SUCCESS)
         break;
      if (prepare_draw(cmdbuf, &rast_draw) != VK_SUCCESS)
         break;
      launch_indirect_draw(cmdbuf, &rast_draw);
   }

   if (cmdbuf->state.gfx.render.view_mask)
      gfx_state_set_dirty(cmdbuf, IDVS);

   cmdbuf->state.gfx.sysvals.vs.xfb_params = saved_xfb_params;
   cmdbuf->state.gfx.sysvals.vs.gs_out_buf = saved_gs_out_buf;

   if (rast_stream_active && has_multi_vp) {
      cmdbuf->state.gfx.active_vp_idx = 0;
      BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                 MESA_VK_DYNAMIC_VP_VIEWPORTS);
      BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                 MESA_VK_DYNAMIC_VP_SCISSORS);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
   }
}

static void
launch_gs_draw_one(struct panvk_cmd_buffer *cmdbuf,
                   const struct panvk_draw_info *draw,
                   uint64_t indirect_addr,
                   uint32_t draw_id,
                   uint32_t view_idx,
                   struct panvk_shader_desc_state orig_vs_desc,
                   struct panvk_shader_desc_state orig_gs_desc)
{
   launch_gs_draw_one_ex(cmdbuf, draw, indirect_addr, draw_id, view_idx,
                         orig_vs_desc, orig_gs_desc, NULL);
}

static void
launch_gs_draw(struct panvk_cmd_buffer *cmdbuf,
               const struct panvk_draw_info *draw)
{
   if (update_tls(cmdbuf) != VK_SUCCESS)
      return;

   struct panvk_shader_desc_state base_vs_desc = cmdbuf->state.gfx.vs.desc;
   struct panvk_shader_desc_state base_gs_desc = cmdbuf->state.gfx.gs.desc;
   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&base_vs_desc) * pan_size(RESOURCE);
   bool has_repeat = cmdbuf->state.gfx.vs.desc_repeat_count != 0;

   uint32_t view_mask = cmdbuf->state.gfx.render.view_mask;
   uint32_t views = view_mask ? view_mask : 1u;

   u_foreach_bit(view, views) {
      uint32_t view_idx = view_mask ? view : 0u;
      if (draw->indirect.buffer_dev_addr) {
         for (uint32_t d = 0; d < draw->indirect.draw_count; d++) {
            struct panvk_shader_desc_state d_vs_desc = base_vs_desc;
            if (has_repeat)
               d_vs_desc.res_table += (uint64_t)d * vs_res_table_size;
            launch_gs_draw_one(
               cmdbuf, draw,
               draw->indirect.buffer_dev_addr + (uint64_t)d * draw->indirect.stride,
               d, view_idx, d_vs_desc, base_gs_desc);
         }
      } else {
         launch_gs_draw_one(cmdbuf, draw, 0, draw->draw_id, view_idx,
                            base_vs_desc, base_gs_desc);
      }
   }
}

static void
tess_dispatch_fixed_func(struct panvk_cmd_buffer *cmdbuf,
                         uint64_t tess_disp_gpu,
                         uint64_t tess_params_gpu,
                         uint8_t prim_mode,
                         enum poly_tess_mode mode)
{
   struct cs_builder *cb =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index addr = cs_scratch_reg64(cb, 0);
   cs_update_compute_ctx(cb) {
      cs_move64_to(cb, addr, tess_disp_gpu);
      cs_load_to(cb, cs_sr_reg_tuple(cb, COMPUTE, JOB_SIZE_X, 3), addr,
                 BITFIELD_MASK(3), 0);
   }

   struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   if (prim_mode == TESS_PRIMITIVE_ISOLINES) {
      panlib_tess_isoline(&precomp_ctx, panlib_dynamic_csf(),
                          PANLIB_BARRIER_CSF_WAIT, tess_params_gpu, mode);
   } else if (prim_mode == TESS_PRIMITIVE_TRIANGLES) {
      panlib_tess_tri(&precomp_ctx, panlib_dynamic_csf(),
                      PANLIB_BARRIER_CSF_WAIT, tess_params_gpu, mode);
   } else {
      panlib_tess_quad(&precomp_ctx, panlib_dynamic_csf(),
                       PANLIB_BARRIER_CSF_WAIT, tess_params_gpu, mode);
   }
}

static void
launch_tess_draw_one(struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw,
                     uint64_t indirect_addr,
                     uint32_t draw_id,
                     uint32_t view_idx,
                     struct panvk_shader_desc_state orig_vs_desc,
                     struct panvk_shader_desc_state orig_tcs_desc,
                     struct panvk_shader_desc_state orig_tes_desc,
                     struct panvk_shader_desc_state orig_gs_desc)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader *vs_shader = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader *tcs_shader = cmdbuf->state.gfx.tcs.shader;
   const struct panvk_shader *tes_shader = cmdbuf->state.gfx.tes.shader;
   const struct panvk_shader *gs_shader = cmdbuf->state.gfx.gs.shader;
   const struct panvk_shader_variant *vs_gs_in =
      panvk_shader_gs_in_variant(vs_shader);
   const struct panvk_shader_variant *tcs_cs =
      panvk_shader_tcs_cs_variant(tcs_shader);
   const struct panvk_shader_variant *tes_hw =
      panvk_shader_tes_hw_variant(tes_shader);
   const struct panvk_shader_variant *tes_cs =
      panvk_shader_tes_cs_variant(tes_shader);
   if (!vs_gs_in || !tcs_cs || !tes_hw)
      return;

   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs = &dyns->rs;
   const bool flatshade_first =
      rs->provoking_vertex == VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;

   const bool has_gs = gs_shader != NULL;
   const enum mesa_prim tes_prim =
      (enum mesa_prim)tes_shader->tes.reduced_out_prim;
   const uint32_t out_vpp = mesa_vertices_per_prim(tes_prim);
   const bool has_tes_xfb_writes =
      !has_gs && cmdbuf->state.gfx.xfb.active &&
      tes_shader->xfb.buffers_written && tes_shader->gs_xfb_copy_count > 0;
   const bool has_tes_xfb =
      !has_gs && (has_tes_xfb_writes || cmdbuf->state.gfx.xfb_query.ptr[0] != 0);
   const bool tes_rast_discard =
      rs->rasterizer_discard_enable || (!has_gs && rs->rasterization_stream != 0);
   const bool non_solid_tri =
      !has_gs && !tes_rast_discard &&
      rs->polygon_mode != VK_POLYGON_MODE_FILL &&
      tes_prim == MESA_PRIM_TRIANGLES;
   const bool has_cull =
      !has_gs && !tes_rast_discard &&
      tes_shader->cull_dist_count > 0 && tes_shader->tes.cull_slot_off != 0xff;
   const bool has_multi_vp =
      !has_gs && !tes_rast_discard &&
      tes_shader->writes_viewport && tes_shader->tes.vp_slot_off != 0xff &&
      dyns->vp.viewport_count > 1;
   const bool need_compact = non_solid_tri || has_cull || has_multi_vp;
   const bool use_tes_cs =
      (has_gs || has_tes_xfb_writes || need_compact ||
       (tes_rast_discard && tes_hw->info.writes_global)) &&
      tes_cs != NULL && panvk_priv_mem_check_alloc(tes_cs->spd);

   const uint32_t vs_out_stride_B =
      MAX2(util_bitcount64(vs_shader->vs_gs_outputs_mask), 1u) * 16u;
   const uint32_t tes_out_stride_B =
      use_tes_cs ? MAX2(tes_shader->tes.out_stride_B, 16u) : 0u;

   struct pan_ptr tess_params_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panlib_tess_params), 16);
   struct pan_ptr vs_params_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panvk_gs_vs_params), 16);
   struct pan_ptr prep_data_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panlib_tess_prep_data), 16);
   struct pan_ptr prefix_data_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panlib_tess_prefix_data), 16);
   struct pan_ptr out_draw_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 16);
   struct pan_ptr vs_disp_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
   struct pan_ptr tcs_disp_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
   struct pan_ptr tess_disp_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
   struct pan_ptr tes_disp_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);

   if (!tess_params_mem.gpu || !vs_params_mem.gpu || !prep_data_mem.gpu ||
       !prefix_data_mem.gpu || !out_draw_mem.gpu || !vs_disp_mem.gpu ||
       !tcs_disp_mem.gpu || !tess_disp_mem.gpu || !tes_disp_mem.gpu)
      return;

   memset(out_draw_mem.cpu, 0, sizeof(VkDrawIndexedIndirectCommand));
   memset(vs_disp_mem.cpu, 0, sizeof(VkDispatchIndirectCommand));
   memset(tcs_disp_mem.cpu, 0, sizeof(VkDispatchIndirectCommand));
   memset(tess_disp_mem.cpu, 0, sizeof(VkDispatchIndirectCommand));
   memset(tes_disp_mem.cpu, 0, sizeof(VkDispatchIndirectCommand));

   const bool stats_on =
      cmdbuf->state.pipeline_stats.meta_depth == 0 &&
      !cmdbuf->state.gfx.vk_meta &&
      (cmdbuf->state.pipeline_stats.active ||
       cmdbuf->state.pipeline_stats.inherited);

   enum poly_tess_partitioning partitioning = POLY_TESS_PARTITIONING_INTEGER;
   if (tes_shader->tes.spacing == TESS_SPACING_FRACTIONAL_ODD)
      partitioning = POLY_TESS_PARTITIONING_FRACTIONAL_ODD;
   else if (tes_shader->tes.spacing == TESS_SPACING_FRACTIONAL_EVEN)
      partitioning = POLY_TESS_PARTITIONING_FRACTIONAL_EVEN;

   struct panlib_tess_params *tp = tess_params_mem.cpu;
   memset(tp, 0, sizeof(*tp));
   tp->poly.heap = panvk_priv_mem_dev_addr(dev->poly_heap.state);
   tp->poly.out_draws = out_draw_mem.gpu;
   tp->poly.tcs_stride_el = tcs_shader->tcs.out_stride_el;
   tp->poly.tcs_per_vertex_outputs = tcs_shader->tcs.per_vertex_outputs_mask;
   tp->poly.tcs_patch_constants = tcs_shader->tcs.nr_patch_outputs;
   tp->poly.input_patch_size = MAX2(dyns->ts.patch_control_points, 1u);
   tp->poly.output_patch_size = MAX2(tcs_shader->tcs.vertices_out, 1u);
   tp->poly.partitioning = partitioning;
   tp->poly.points_mode = tes_shader->tes.point_mode ? 1u : 0u;
   tp->poly.isolines =
      (tes_shader->tes.primitive_mode == TESS_PRIMITIVE_ISOLINES) ? 1u : 0u;
   if (!tes_shader->tes.point_mode &&
       tes_shader->tes.primitive_mode != TESS_PRIMITIVE_ISOLINES) {
      bool eff_ccw = (tes_shader->tes.ccw != 0) ^
         (dyns->ts.domain_origin == VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT);
      tp->poly.ccw = eff_ccw ? 1u : 0u;
   }
   if (stats_on) {
      tp->poly.statistic =
         tess_params_mem.gpu + offsetof(struct panlib_tess_params, tes_inv_scratch);
      if (!cmdbuf->state.pipeline_stats.inherited) {
         tp->stat_tes_inv_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_TES_INVOCATIONS];
      }
   }
   tp->vs_outputs_mask = vs_shader->vs_gs_outputs_mask;
   tp->vs_out_stride_B = vs_out_stride_B;
   tp->view_index = view_idx;
   tp->tes_out_stride_B = tes_out_stride_B;

   /* Static fields of panvk_gs_vs_params (dynamic fields filled by panlib_tess_prep) */
   struct panvk_gs_vs_params *vsp = vs_params_mem.cpu;
   memset(vsp, 0, sizeof(*vsp));
   vsp->index_buf_addr = draw->index.buffer_dev_addr;
   vsp->index_size = draw->index.index_size;
   vsp->index_buf_size = draw->index.buffer_size;
   vsp->draw_id = draw_id;
   vsp->view_index = view_idx;
   vsp->restart_enable = 0u;
   {
      uint32_t per_inst_mask = 0;
      const struct vk_vertex_input_state *vi = dyns->vi;
      u_foreach_bit(i, vi->attributes_valid) {
         if (vi->bindings[vi->attributes[i].binding].input_rate ==
             VK_VERTEX_INPUT_RATE_INSTANCE)
            per_inst_mask |= BITFIELD_BIT(i);
      }
      vsp->per_instance_attrib_mask = per_inst_mask;
   }

   struct panlib_tess_prep_data *pdata = prep_data_mem.cpu;
   memset(pdata, 0, sizeof(*pdata));
   pdata->tess_params_addr = tess_params_mem.gpu;
   pdata->vs_params_addr = vs_params_mem.gpu;
   pdata->indirect_draw_addr = indirect_addr;
   pdata->draw_count_addr = draw->indirect.count_buffer_dev_addr;
   pdata->out_vs_disp_addr = vs_disp_mem.gpu;
   pdata->out_tcs_disp_addr = tcs_disp_mem.gpu;
   pdata->out_tess_disp_addr = tess_disp_mem.gpu;
   if (stats_on && !cmdbuf->state.pipeline_stats.inherited) {
      pdata->stat_ia_verts_addr =
         cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_IA_VERTICES];
      pdata->stat_ia_prims_addr =
         cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_IA_PRIMITIVES];
      pdata->stat_vs_inv_addr =
         cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_VS_INVOCATIONS];
      pdata->stat_tcs_patches_addr =
         cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_TCS_PATCHES];
   }
   pdata->is_indexed = draw->index.index_size ? 1u : 0u;
   pdata->draw_id = draw_id;
   pdata->direct_vtx_count = draw->vertex.count;
   pdata->direct_inst_count = draw->instance.count;
   pdata->direct_first_index =
      draw->index.index_size ? draw->index.offset : (uint32_t)draw->vertex.base;
   pdata->direct_vtx_offset = draw->index.index_size ? draw->vertex.base : 0;
   pdata->direct_first_inst = draw->instance.base;
   pdata->restart_enable = draw->index.restart_enable ? 1u : 0u;

   struct panlib_tess_prefix_data *psdata = prefix_data_mem.cpu;
   memset(psdata, 0, sizeof(*psdata));
   psdata->tess_params_addr = tess_params_mem.gpu;
   psdata->out_tes_disp_addr = use_tes_cs ? tes_disp_mem.gpu : 0;
   if (!has_gs &&
       (stats_on || cmdbuf->state.gfx.prims_generated_query[0].ptr != 0)) {
      if (stats_on && !cmdbuf->state.pipeline_stats.inherited &&
          !tes_rast_discard) {
         psdata->stat_clip_inv_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS];
         psdata->stat_clip_prims_addr =
            cmdbuf->state.pipeline_stats.addrs[PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES];
      }
      psdata->prims_gen_query_addr = cmdbuf->state.gfx.prims_generated_query[0].ptr;
      psdata->update_post_tess_stats = 1u;
   }

   if (stats_on && cmdbuf->state.pipeline_stats.inherited) {
      struct cs_builder *cb =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      struct cs_index dst = cs_scratch_reg64(cb, 0);
      struct cs_index tmp = cs_scratch_reg64(cb, 2);
      cs_move64_to(cb, dst, prep_data_mem.gpu);
      static const struct {
         uint32_t stat;
         uint32_t off;
      } tprep_stats[] = {
         { PANVK_PIPELINE_STAT_IA_VERTICES,
           offsetof(struct panlib_tess_prep_data, stat_ia_verts_addr) },
         { PANVK_PIPELINE_STAT_IA_PRIMITIVES,
           offsetof(struct panlib_tess_prep_data, stat_ia_prims_addr) },
         { PANVK_PIPELINE_STAT_VS_INVOCATIONS,
           offsetof(struct panlib_tess_prep_data, stat_vs_inv_addr) },
         { PANVK_PIPELINE_STAT_TCS_PATCHES,
           offsetof(struct panlib_tess_prep_data, stat_tcs_patches_addr) },
      };
      for (unsigned si = 0; si < ARRAY_SIZE(tprep_stats); si++) {
         cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                      offsetof(struct panvk_cs_subqueue_context,
                               pipeline_stat_addrs[tprep_stats[si].stat]));
         cs_store64(cb, tmp, dst, tprep_stats[si].off);
      }
      cs_move64_to(cb, dst, tess_params_mem.gpu);
      cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                   offsetof(struct panvk_cs_subqueue_context,
                            pipeline_stat_addrs[PANVK_PIPELINE_STAT_TES_INVOCATIONS]));
      cs_store64(cb, tmp, dst,
                 offsetof(struct panlib_tess_params, stat_tes_inv_addr));
      if (!has_gs && !tes_rast_discard) {
         cs_move64_to(cb, dst, prefix_data_mem.gpu);
         cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                      offsetof(struct panvk_cs_subqueue_context,
                               pipeline_stat_addrs[PANVK_PIPELINE_STAT_CLIPPING_INVOCATIONS]));
         cs_store64(cb, tmp, dst,
                    offsetof(struct panlib_tess_prefix_data, stat_clip_inv_addr));
         cs_load64_to(cb, tmp, cs_subqueue_ctx_reg(cb),
                      offsetof(struct panvk_cs_subqueue_context,
                               pipeline_stat_addrs[PANVK_PIPELINE_STAT_CLIPPING_PRIMITIVES]));
         cs_store64(cb, tmp, dst,
                    offsetof(struct panlib_tess_prefix_data, stat_clip_prims_addr));
      }
      cs_flush_stores(cb);
   }

   struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   /* Pass 1: panlib_tess_prep */
   panlib_tess_prep(&precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                    prep_data_mem.gpu);
   poly_emit_cs_barrier(
      cmdbuf,
      VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 2: VS compute shader (PANVK_VS_VARIANT_GS_IN) */
   uint64_t saved_xfb_params = cmdbuf->state.gfx.sysvals.vs.xfb_params;
   if (panvk_priv_mem_check_alloc(vs_gs_in->spd)) {
      cmdbuf->state.gfx.sysvals.vs.xfb_params = vs_params_mem.gpu;
      struct panvk_dispatch_info vs_disp_info = {
         .indirect.buffer_dev_addr = vs_disp_mem.gpu,
         .barrier = PANVK_CSF_BARRIER_WAIT,
      };
      launch_gfx_cs(cmdbuf, vs_gs_in, &orig_vs_desc, 0, &vs_disp_info);
      poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT);
   }

   /* Pass 3: TCS compute shader */
   cmdbuf->state.gfx.sysvals.vs.xfb_params = tess_params_mem.gpu;
   struct panvk_dispatch_info tcs_disp_info = {
      .indirect.buffer_dev_addr = tcs_disp_mem.gpu,
      .barrier = PANVK_CSF_BARRIER_WAIT,
   };
   launch_gfx_cs(cmdbuf, tcs_cs, &orig_tcs_desc, 0, &tcs_disp_info);
   poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 4a: Fixed-function GPU tessellator (COUNT pass) */
   tess_dispatch_fixed_func(cmdbuf, tess_disp_mem.gpu, tess_params_mem.gpu,
                            tes_shader->tes.primitive_mode,
                            POLY_TESS_MODE_COUNT);
   poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 4b: Prefix sum + index_buffer / tes_out_buf allocation */
   panlib_tess_prefix_sum(&precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                          prefix_data_mem.gpu);
   poly_emit_cs_barrier(
      cmdbuf,
      VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

   /* Pass 4c: Fixed-function GPU tessellator (WITH_COUNTS + winding flip) */
   tess_dispatch_fixed_func(cmdbuf, tess_disp_mem.gpu, tess_params_mem.gpu,
                            tes_shader->tes.primitive_mode,
                            POLY_TESS_MODE_WITH_COUNTS);

   /* Pass 4d: Flush 32-bit tes_inv_scratch -> 64-bit TES_INVOCATIONS stat */
   if (stats_on) {
      poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT);
      panlib_tess_finish_stats(&precomp_ctx, panlib_1d(1),
                               PANLIB_BARRIER_CSF_WAIT, tess_params_mem.gpu);
   }

   /* Pass 5a: Optional TES compute shader (GS / XFB writes / compact) */
   if (use_tes_cs) {
      poly_emit_cs_barrier(
         cmdbuf,
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
      cmdbuf->state.gfx.sysvals.vs.xfb_params = tess_params_mem.gpu;
      struct panvk_dispatch_info tes_disp_info = {
         .indirect.buffer_dev_addr = tes_disp_mem.gpu,
         .barrier = PANVK_CSF_BARRIER_WAIT,
      };
      launch_gfx_cs(cmdbuf, tes_cs, &orig_tes_desc, 0, &tes_disp_info);
      poly_emit_cs_barrier(
         cmdbuf,
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
   }

   /* Pass 5b: Hand off to GS if geometry shader is bound */
   if (has_gs) {
      cmdbuf->state.gfx.sysvals.vs.xfb_params = saved_xfb_params;
      struct panvk_tess_to_gs_in tess_in = {
         .tess_params_gpu = tess_params_mem.gpu,
         .out_draw_gpu = out_draw_mem.gpu,
         .outputs_mask = tes_shader->tes.outputs_mask,
         .out_stride_B = tes_out_stride_B,
         .in_prim = tes_prim,
      };
      launch_gs_draw_one_ex(cmdbuf, draw, out_draw_mem.gpu, draw_id, view_idx,
                            orig_vs_desc, orig_gs_desc, &tess_in);
      return;
   }

   /* Pass 5c: TES Transform Feedback capture & XFB query (no GS) */
   if (has_tes_xfb) {
      if (!use_tes_cs) {
         poly_emit_cs_barrier(cmdbuf, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_READ_BIT);
      }
      const struct panvk_shader_variant *xfb_copy_cs =
         has_tes_xfb_writes ? get_gs_xfb_copy_shader(dev) : NULL;
      struct pan_ptr xfb_prep_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panlib_tess_xfb_prep_data), 16);
      struct pan_ptr xfb_cargs_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_gs_xfb_copy_args), 16);
      struct pan_ptr xfb_disp_mem = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(VkDispatchIndirectCommand), 16);
      struct pan_ptr xfb_copies_mem = {0};
      if (has_tes_xfb_writes) {
         size_t copies_sz = (size_t)tes_shader->gs_xfb_copy_count *
                            sizeof(struct panvk_gs_xfb_copy);
         xfb_copies_mem = panvk_cmd_alloc_dev_mem(cmdbuf, desc, copies_sz, 16);
         if (xfb_copies_mem.cpu)
            memcpy(xfb_copies_mem.cpu, tes_shader->gs_xfb_copies, copies_sz);
      }
      if (xfb_prep_mem.gpu && xfb_cargs_mem.gpu && xfb_disp_mem.gpu &&
          (!has_tes_xfb_writes || xfb_copies_mem.gpu)) {
         struct panvk_gs_xfb_copy_args *xcargs = xfb_cargs_mem.cpu;
         memset(xcargs, 0, sizeof(*xcargs));
         xcargs->copies_addr = xfb_copies_mem.gpu;
         for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++)
            xcargs->strides[i] = tes_shader->xfb.strides[i];
         xcargs->gs_out_stride_B = tes_out_stride_B;
         xcargs->copy_count = tes_shader->gs_xfb_copy_count;

         struct panlib_tess_xfb_prep_data *xpdata = xfb_prep_mem.cpu;
         memset(xpdata, 0, sizeof(*xpdata));
         xpdata->tess_params_addr = tess_params_mem.gpu;
         xpdata->counters_gpu = cmdbuf->state.gfx.xfb.counters_gpu;
         for (unsigned i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
            xpdata->bound_addrs[i] = cmdbuf->state.gfx.xfb.bufs[i].addr;
            xpdata->bound_sizes[i] = cmdbuf->state.gfx.xfb.bufs[i].size;
            xpdata->strides[i] = tes_shader->xfb.strides[i];
         }
         xpdata->xfb_query_ptr = cmdbuf->state.gfx.xfb_query.ptr[0];
         xpdata->out_copy_args_addr = xfb_cargs_mem.gpu;
         xpdata->out_dispatch_addr = xfb_disp_mem.gpu;
         xpdata->buffers_written =
            has_tes_xfb_writes ? tes_shader->xfb.buffers_written : 0u;
         xpdata->out_vpp = out_vpp;

         panlib_tess_xfb_prep(&precomp_ctx, panlib_1d(1),
                              PANLIB_BARRIER_CSF_WAIT, xfb_prep_mem.gpu);
         if (has_tes_xfb_writes && xfb_copy_cs) {
            poly_emit_cs_barrier(
               cmdbuf,
               VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                  VK_ACCESS_2_SHADER_READ_BIT);
            dispatch_xfb_internal_cs_ex(cmdbuf, xfb_copy_cs,
                                        xfb_cargs_mem.gpu, xfb_disp_mem.gpu);
         }
      }
   }

   /* Pass 5d: Rasterize via PANVK_TES_VARIANT_HW (native IDVS VS) */
   if (!tes_rast_discard) {
      cmdbuf->state.gfx.sysvals.vs.xfb_params = tess_params_mem.gpu;

      if (need_compact && use_tes_cs) {
         const uint32_t poly_mode =
            !non_solid_tri ? 0u
                           : (rs->polygon_mode == VK_POLYGON_MODE_LINE ? 1u : 2u);
         const enum mesa_prim final_prim =
            poly_mode == 1u ? MESA_PRIM_LINES
                            : (poly_mode == 2u ? MESA_PRIM_POINTS : tes_prim);
         const bool do_face_cull =
            non_solid_tri && rs->cull_mode != VK_CULL_MODE_NONE;
         const uint32_t vp_iters = has_multi_vp ? dyns->vp.viewport_count : 1u;

         for (uint32_t k = 0; k < vp_iters; k++) {
            struct pan_ptr out_ind = panvk_cmd_alloc_dev_mem(
               cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 16);
            struct pan_ptr cmp_mem = panvk_cmd_alloc_dev_mem(
               cmdbuf, desc, sizeof(struct panlib_tess_compact_data), 16);
            if (!out_ind.gpu || !cmp_mem.gpu)
               break;

            const VkViewport *vp =
               &dyns->vp.viewports[k < dyns->vp.viewport_count ? k : 0];
            bool vp_flip_sign = (vp->width * vp->height) < 0.0f;

            struct panlib_tess_compact_data *cd = cmp_mem.cpu;
            memset(cd, 0, sizeof(*cd));
            cd->tess_params_addr = tess_params_mem.gpu;
            cd->out_indirect_addr = out_ind.gpu;
            cd->out_vpp = out_vpp;
            cd->tes_out_stride_B = tes_out_stride_B;
            cd->pos_slot_off_B = (uint32_t)tes_shader->tes.pos_slot_off * 16u;
            cd->cull_slot_off_B =
               has_cull ? (uint32_t)tes_shader->tes.cull_slot_off * 16u : 0u;
            cd->cull_clip_base =
               (has_cull && tes_shader->tes.cull_in_clip_slot)
                  ? tes_shader->clip_dist_count
                  : 0u;
            cd->cull_dist_count = has_cull ? tes_shader->cull_dist_count : 0u;
            cd->vp_slot_off_B =
               has_multi_vp ? (uint32_t)tes_shader->tes.vp_slot_off * 16u : 0u;
            cd->filter_vp_enable = has_multi_vp ? 1u : 0u;
            cd->target_vp_idx = k;
            cd->vp_count = vp_iters;
            cd->poly_mode = poly_mode;
            cd->do_face_cull = do_face_cull ? 1u : 0u;
            cd->front_cw =
               rs->front_face == VK_FRONT_FACE_CLOCKWISE ? 1u : 0u;
            cd->cull_front =
               (rs->cull_mode & VK_CULL_MODE_FRONT_BIT) ? 1u : 0u;
            cd->cull_back =
               (rs->cull_mode & VK_CULL_MODE_BACK_BIT) ? 1u : 0u;
            cd->vp_flip_sign = vp_flip_sign ? 1u : 0u;
            cd->provoking_last = flatshade_first ? 0u : 1u;

            panlib_tess_compact(&precomp_ctx, panlib_1d(1),
                                PANLIB_BARRIER_CSF_WAIT, cmp_mem.gpu);
            poly_emit_cs_barrier(
               cmdbuf,
               VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
                  VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                  VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
               VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                  VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

            if (has_multi_vp) {
               cmdbuf->state.gfx.active_vp_idx = k;
               BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                          MESA_VK_DYNAMIC_VP_VIEWPORTS);
               BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                          MESA_VK_DYNAMIC_VP_SCISSORS);
               gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
            }

            struct panvk_draw_info rast_draw = {
               .index = {
                  .buffer_dev_addr = dev->poly_heap.buffer->addr.dev,
                  .buffer_size = PANVK_POLY_HEAP_SIZE,
                  .index_size = sizeof(uint32_t),
                  .offset = 0,
                  .restart_enable = false,
               },
               .indirect = {
                  .buffer_dev_addr = out_ind.gpu,
                  .draw_count = 1,
                  .stride = sizeof(VkDrawIndexedIndirectCommand),
               },
               .prim = final_prim,
               .draw_id = draw_id,
               .use_layer_for_multiview = cmdbuf->state.gfx.render.view_mask != 0,
            };

            gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
            gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
            if (rast_draw.use_layer_for_multiview)
               gfx_state_set_dirty(cmdbuf, IDVS);
            if (prepare_descs(cmdbuf, &rast_draw) != VK_SUCCESS)
               break;
            if (prepare_draw(cmdbuf, &rast_draw) != VK_SUCCESS)
               break;
            launch_indirect_draw(cmdbuf, &rast_draw);
         }

         if (cmdbuf->state.gfx.render.view_mask)
            gfx_state_set_dirty(cmdbuf, IDVS);

         if (has_multi_vp) {
            cmdbuf->state.gfx.active_vp_idx = 0;
            BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                       MESA_VK_DYNAMIC_VP_VIEWPORTS);
            BITSET_SET(cmdbuf->vk.dynamic_graphics_state.dirty,
                       MESA_VK_DYNAMIC_VP_SCISSORS);
            gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
            gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
         }
      } else {
         poly_emit_cs_barrier(
            cmdbuf,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
               VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
               VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
               VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);

         struct panvk_draw_info rast_draw = {
            .index = {
               .buffer_dev_addr = dev->poly_heap.buffer->addr.dev,
               .buffer_size = PANVK_POLY_HEAP_SIZE,
               .index_size = sizeof(uint32_t),
               .offset = 0,
               .restart_enable = false,
            },
            .indirect = {
               .buffer_dev_addr = out_draw_mem.gpu,
               .draw_count = 1,
               .stride = sizeof(VkDrawIndexedIndirectCommand),
            },
            .prim = tes_prim,
            .draw_id = draw_id,
            .use_layer_for_multiview = cmdbuf->state.gfx.render.view_mask != 0,
         };

         gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
         gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
         if (rast_draw.use_layer_for_multiview)
            gfx_state_set_dirty(cmdbuf, IDVS);
         if (prepare_descs(cmdbuf, &rast_draw) == VK_SUCCESS &&
             prepare_draw(cmdbuf, &rast_draw) == VK_SUCCESS) {
            launch_indirect_draw(cmdbuf, &rast_draw);
         }
         if (cmdbuf->state.gfx.render.view_mask)
            gfx_state_set_dirty(cmdbuf, IDVS);
      }
   }

   cmdbuf->state.gfx.sysvals.vs.xfb_params = saved_xfb_params;
}

static void
launch_tess_draw(struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_draw_info *draw)
{
   if (update_tls(cmdbuf) != VK_SUCCESS)
      return;

   if (panvk_per_arch(cmd_init_poly_heap)(cmdbuf) != VK_SUCCESS)
      return;

   struct panvk_shader_desc_state base_vs_desc = cmdbuf->state.gfx.vs.desc;
   struct panvk_shader_desc_state base_tcs_desc = cmdbuf->state.gfx.tcs.desc;
   struct panvk_shader_desc_state base_tes_desc = cmdbuf->state.gfx.tes.desc;
   struct panvk_shader_desc_state base_gs_desc = cmdbuf->state.gfx.gs.desc;
   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&base_vs_desc) * pan_size(RESOURCE);
   bool has_repeat = cmdbuf->state.gfx.vs.desc_repeat_count != 0;

   uint32_t view_mask = cmdbuf->state.gfx.render.view_mask;
   uint32_t views = view_mask ? view_mask : 1u;

   u_foreach_bit(view, views) {
      uint32_t view_idx = view_mask ? view : 0u;
      if (draw->indirect.buffer_dev_addr) {
         for (uint32_t d = 0; d < draw->indirect.draw_count; d++) {
            struct panvk_shader_desc_state d_vs_desc = base_vs_desc;
            if (has_repeat)
               d_vs_desc.res_table += (uint64_t)d * vs_res_table_size;
            launch_tess_draw_one(
               cmdbuf, draw,
               draw->indirect.buffer_dev_addr + (uint64_t)d * draw->indirect.stride,
               d, view_idx, d_vs_desc, base_tcs_desc, base_tes_desc, base_gs_desc);
         }
      } else {
         launch_tess_draw_one(cmdbuf, draw, 0, draw->draw_id, view_idx,
                              base_vs_desc, base_tcs_desc, base_tes_desc,
                              base_gs_desc);
      }
   }
}

static void
panvk_cmd_draw(struct panvk_cmd_buffer *cmdbuf,
               const struct panvk_draw_info *draw)
{
   const struct panvk_shader_variant *vs =
      panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
   VkResult result;

   /* Counted for the kbase per-generation tiler-heap budget; an indirect draw
    * is charged its upper bound and skipped draws are charged too, so the
    * estimate can only overshoot (renewing earlier, never later). */
   cmdbuf->state.draw_count++;
   if (unlikely(draw->indirect.buffer_dev_addr))
      cmdbuf->state.draw_count += draw->indirect.draw_count;

   /* If there's no vertex shader (and no tessellation/geometry shader generating
    * primitives), we can skip the draw. */
   if (unlikely(!cmdbuf->state.gfx.gs.shader && !cmdbuf->state.gfx.tcs.shader &&
                !panvk_priv_mem_check_alloc(vs->spd)))
      return;

   /* Needs to be done before get_fs() is called because it depends on
    * fs.required being initialized. */
   cmdbuf->state.gfx.fs.stats_active = panvk_fs_stats_active(cmdbuf);
   cmdbuf->state.gfx.fs.required =
      fs_required(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state);

   if (unlikely(cmdbuf->state.gfx.fs.unused && cmdbuf->state.gfx.fs.required)) {
      cmdbuf->state.gfx.fs.unused = false;
      gfx_state_set_dirty(cmdbuf, FS);
      gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
   }

   if (cmdbuf->state.gfx.vi.base_instance != draw->instance.base) {
      cmdbuf->state.gfx.vi.base_instance = draw->instance.base;
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
   }

   /* Force new descriptors and push uniform blocks to be allocated because
    * we're going to patch the descriptors and copy from the indirect buffer
    * into the uniform block.
    */
   if (unlikely(draw->indirect.buffer_dev_addr)) {
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   }

   result = prepare_descs(cmdbuf, draw);
   if (unlikely(result != VK_SUCCESS))
      return;

   /* For indirect draws, we need to patch the descriptors we just emitted */
   if (unlikely(draw->indirect.buffer_dev_addr))
      patch_vs_attribs(cmdbuf, draw);

   if (unlikely(cmdbuf->state.gfx.tcs.shader != NULL &&
                cmdbuf->state.gfx.tes.shader != NULL)) {
      emit_vt_to_cs_barrier(cmdbuf);
      launch_tess_draw(cmdbuf, draw);
      return;
   }

   if (unlikely(cmdbuf->state.gfx.gs.shader != NULL)) {
      emit_vt_to_cs_barrier(cmdbuf);
      launch_gs_draw(cmdbuf, draw);
      return;
   }

   result = prepare_draw(cmdbuf, draw);
   if (unlikely(result != VK_SUCCESS))
      return;

   if (unlikely(cmdbuf->state.gfx.prims_generated_query[0].ptr))
      update_prims_generated_query(cmdbuf, draw);
   if (unlikely(cmdbuf->state.pipeline_stats.mask))
      update_pipeline_stats_draw(cmdbuf, draw);
   if (unlikely(cmdbuf->state.gfx.xfb.active))
      launch_xfb_draw(cmdbuf, draw);

   const struct vk_rasterization_state *rs =
      &cmdbuf->vk.dynamic_graphics_state.rs;
   const bool rast_discard =
      panvk_rasterizer_discard(&cmdbuf->state.gfx,
                               &cmdbuf->vk.dynamic_graphics_state);
   const bool non_solid_tri =
      !rast_discard &&
      rs->polygon_mode != VK_POLYGON_MODE_FILL &&
      u_reduced_prim(draw->prim) == MESA_PRIM_TRIANGLES;
   const bool has_cull_dist =
      !rast_discard &&
      cmdbuf->state.gfx.vs.shader->cull_dist_count > 0;
   const bool has_multi_vp =
      !rast_discard &&
      cmdbuf->state.gfx.vs.shader->writes_viewport &&
      cmdbuf->vk.dynamic_graphics_state.vp.viewport_count > 1;
   if (unlikely(non_solid_tri || has_cull_dist || has_multi_vp)) {
      emit_vt_to_cs_barrier(cmdbuf);
      launch_non_solid_poly_draw(cmdbuf, draw, non_solid_tri, has_cull_dist,
                                 has_multi_vp);
      return;
   }

   if (unlikely(draw->indirect.buffer_dev_addr))
      launch_indirect_draw(cmdbuf, draw);
   else
      launch_draw(cmdbuf, draw);
}

VkResult
panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(
   struct panvk_cmd_buffer *primary,
   struct panvk_cmd_buffer *secondary)
{
   if (!(secondary->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
      return VK_SUCCESS;

   if (!primary->state.gfx.render.bound_attachments &&
       secondary->state.gfx.render.fb.nr_samples > 0) {
      uint32_t sec_samples = secondary->state.gfx.render.fb.nr_samples;
      if (primary->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
          ((primary->state.gfx.render.fb.layout.sample_count != 0 &&
            primary->state.gfx.render.fb.layout.sample_count != sec_samples) ||
           (primary->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT))) {
         VkResult result = flush_attachmentless_render_ctx(primary);
         if (result != VK_SUCCESS)
            return result;
      }
      primary->state.gfx.render.fb.nr_samples = sec_samples;
   }

   if (!inherits_render_ctx(primary)) {
      enum u_tristate first_provoking_vertex =
         secondary->state.gfx.render.first_provoking_vertex;
      set_provoking_vertex_mode(primary, first_provoking_vertex);
      VkResult result  = get_render_ctx(primary);
      if (result != VK_SUCCESS)
         return result;
   }

   if (primary->state.gfx.occlusion_query.mode != MALI_OCCLUSION_MODE_DISABLED)
      return prepare_oq(primary);

   if (secondary->state.gfx.occlusion_query.inherited) {
      struct cs_builder *b =
         panvk_get_cs_builder(primary, PANVK_SUBQUEUE_VERTEX_TILER);
      cs_add_imm64(b, cs_sr_reg64(b, IDVS, OQ), cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, render.dummy_oq));
      gfx_state_set_dirty(primary, OQ);
   }

   return VK_SUCCESS;
}

/* Read-only command/resource diagnostics, enabled only with
 * PANVK_KBASE_DIAG_RES=1.  Nothing here feeds a decision. */
static bool
panvk_diag_res(void)
{
   static int state = -1;
   if (state < 0) {
      const char *v = getenv("PANVK_KBASE_DIAG_RES");
      state = v && *v && strcmp(v, "0") != 0;
   }
   return state != 0;
}

static void
panvk_diag_cmd_draw(uint32_t vertexCount, uint32_t instanceCount)
{
   if (!panvk_diag_res())
      return;
   fprintf(stderr, "KBASE_DIAG_CMD draw verts=%u inst=%u\n",
           vertexCount, instanceCount);
}

static void
panvk_diag_render_target(const VkRenderingInfo *ri)
{
   if (!panvk_diag_res() || !ri)
      return;
   for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
      VkImageView iv = ri->pColorAttachments[i].imageView;
      if (iv == VK_NULL_HANDLE)
         continue;
      VK_FROM_HANDLE(panvk_image_view, view, iv);
      struct panvk_image *img = (struct panvk_image *)view->vk.image;
      struct panvk_device_memory *mem = img->planes[0].mem;
      fprintf(stderr,
              "KBASE_DIAG_RT idx=%u loadOp=%d dev=0x%" PRIx64
              " mem_host=%p mem_off=%" PRIu64 "\n",
              i, (int)ri->pColorAttachments[i].loadOp,
              mem ? mem->addr.dev : 0, mem ? mem->addr.host : NULL,
              img->planes[0].mem_offset);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDraw)(VkCommandBuffer commandBuffer, uint32_t vertexCount,
                        uint32_t instanceCount, uint32_t firstVertex,
                        uint32_t firstInstance)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   panvk_diag_cmd_draw(vertexCount, instanceCount);

   if (instanceCount == 0 || vertexCount == 0)
      return;

   /* gl_BaseVertexARB is a signed integer, and it should expose the value of
    * firstVertex in a non-indexed draw. */
   assert(firstVertex < INT32_MAX);

   /* gl_BaseInstance is a signed integer, and it should expose the value of
    * firstInstnace. */
   assert(firstInstance < INT32_MAX);

   struct panvk_draw_info draw = {
      .vertex.base = firstVertex,
      .vertex.count = vertexCount,
      .instance.base = firstInstance,
      .instance.count = instanceCount,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexed)(VkCommandBuffer commandBuffer,
                               uint32_t indexCount, uint32_t instanceCount,
                               uint32_t firstIndex, int32_t vertexOffset,
                               uint32_t firstInstance)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (instanceCount == 0 || indexCount == 0)
      return;

   /* gl_BaseInstance is a signed integer, and it should expose the value of
    * firstInstnace. */
   assert(firstInstance < INT32_MAX);

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, firstIndex),
      .vertex.base = vertexOffset,
      .vertex.count = indexCount,
      .instance.count = instanceCount,
      .instance.base = firstInstance,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBindTransformFeedbackBuffersEXT)(
   VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
   const VkBuffer *pBuffers, const VkDeviceSize *pOffsets,
   const VkDeviceSize *pSizes)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   for (uint32_t i = 0; i < bindingCount; i++) {
      uint32_t slot = firstBinding + i;
      if (slot >= PANVK_MAX_XFB_BUFFERS)
         continue;

      if (pBuffers[i] == VK_NULL_HANDLE) {
         cmdbuf->state.gfx.xfb.bufs[slot].addr = 0;
         cmdbuf->state.gfx.xfb.bufs[slot].size = 0;
         continue;
      }

      VK_FROM_HANDLE(panvk_buffer, buf, pBuffers[i]);
      uint64_t offset = pOffsets[i];
      uint64_t range = pSizes ? vk_buffer_range(&buf->vk, offset, pSizes[i])
                              : (buf->vk.size - offset);
      cmdbuf->state.gfx.xfb.bufs[slot].addr = panvk_buffer_gpu_ptr(buf, offset);
      cmdbuf->state.gfx.xfb.bufs[slot].size = (uint32_t)MIN2(range, UINT32_MAX);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBeginTransformFeedbackEXT)(
   VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
   uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
   const VkDeviceSize *pCounterBufferOffsets)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   struct pan_ptr counters = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, PANVK_MAX_XFB_BUFFERS * sizeof(uint32_t), 16);
   if (!counters.gpu)
      return;

   cmdbuf->state.gfx.xfb.counters_gpu = counters.gpu;
   cmdbuf->state.gfx.xfb.active = true;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index dst_addr = cs_scratch_reg64(b, 0);
   struct cs_index src_addr = cs_scratch_reg64(b, 2);
   struct cs_index val = cs_scratch_reg32(b, 4);

   cs_move64_to(b, dst_addr, counters.gpu);

   for (uint32_t i = 0; i < PANVK_MAX_XFB_BUFFERS; i++) {
      bool has_counter =
         pCounterBuffers && i >= firstCounterBuffer &&
         i < firstCounterBuffer + counterBufferCount &&
         pCounterBuffers[i - firstCounterBuffer] != VK_NULL_HANDLE;

      if (has_counter) {
         uint32_t cidx = i - firstCounterBuffer;
         VK_FROM_HANDLE(panvk_buffer, cbuf, pCounterBuffers[cidx]);
         uint64_t coff = pCounterBufferOffsets ? pCounterBufferOffsets[cidx] : 0;
         cs_move64_to(b, src_addr, panvk_buffer_gpu_ptr(cbuf, coff));
         cs_load32_to(b, val, src_addr, 0);
         cs_flush_loads(b);
      } else {
         cs_move32_to(b, val, 0);
      }
      cs_store32(b, val, dst_addr, i * sizeof(uint32_t));
   }
   cs_flush_stores(b);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdEndTransformFeedbackEXT)(
   VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
   uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
   const VkDeviceSize *pCounterBufferOffsets)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (pCounterBuffers && cmdbuf->state.gfx.xfb.counters_gpu) {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      struct cs_index src_addr = cs_scratch_reg64(b, 0);
      struct cs_index dst_addr = cs_scratch_reg64(b, 2);
      struct cs_index val = cs_scratch_reg32(b, 4);

      cs_move64_to(b, src_addr, cmdbuf->state.gfx.xfb.counters_gpu);
      for (uint32_t i = 0; i < counterBufferCount; i++) {
         uint32_t slot = firstCounterBuffer + i;
         if (slot >= PANVK_MAX_XFB_BUFFERS || pCounterBuffers[i] == VK_NULL_HANDLE)
            continue;

         VK_FROM_HANDLE(panvk_buffer, cbuf, pCounterBuffers[i]);
         uint64_t coff = pCounterBufferOffsets ? pCounterBufferOffsets[i] : 0;
         cs_load32_to(b, val, src_addr, slot * sizeof(uint32_t));
         cs_flush_loads(b);
         cs_move64_to(b, dst_addr, panvk_buffer_gpu_ptr(cbuf, coff));
         cs_store32(b, val, dst_addr, 0);
      }
      cs_flush_stores(b);
   }

   cmdbuf->state.gfx.xfb.active = false;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirectByteCountEXT)(
   VkCommandBuffer commandBuffer, uint32_t instanceCount,
   uint32_t firstInstance, VkBuffer counterBuffer,
   VkDeviceSize counterBufferOffset, uint32_t counterOffset,
   uint32_t vertexStride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, cbuf, counterBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   if (instanceCount == 0)
      return;

   const struct panvk_shader_variant *bc_cs = get_xfb_byte_count_shader(dev);
   if (!bc_cs)
      return;

   struct pan_ptr out_ind = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(VkDrawIndirectCommand), 16);
   struct pan_ptr args_mem = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, sizeof(struct panvk_xfb_byte_count_args), 16);
   if (!out_ind.gpu || !args_mem.gpu)
      return;

   struct panvk_xfb_byte_count_args *args = args_mem.cpu;
   args->counter_addr = panvk_buffer_gpu_ptr(cbuf, counterBufferOffset);
   args->out_indirect_addr = out_ind.gpu;
   args->counter_offset = counterOffset;
   args->vertex_stride = vertexStride;
   args->instance_count = instanceCount;
   args->first_instance = firstInstance;

   dispatch_xfb_internal_cs(cmdbuf, bc_cs, args_mem.gpu);

   /* Ensure VERTEX_TILER waits for COMPUTE to finish writing out_ind before
    * launch_indirect_draw reads the VkDrawIndirectCommand. */
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                       VK_ACCESS_2_SHADER_READ_BIT,
   };
   const VkDependencyInfo dep = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep);

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = out_ind.gpu,
      .indirect.draw_count = 1,
      .indirect.stride = sizeof(VkDrawIndirectCommand),
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawMultiEXT)(VkCommandBuffer commandBuffer,
                                uint32_t drawCount,
                                const VkMultiDrawInfoEXT *pVertexInfo,
                                uint32_t instanceCount,
                                uint32_t firstInstance,
                                uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (drawCount == 0 || instanceCount == 0)
      return;

   assert(firstInstance < INT32_MAX);

   const enum mesa_prim prim = panvk_get_client_prim(cmdbuf);
   uint32_t i = 0;
   vk_foreach_multi_draw(info, i, pVertexInfo, drawCount, stride) {
      if (info->vertexCount == 0)
         continue;
      assert(info->firstVertex < INT32_MAX);
      struct panvk_draw_info draw = {
         .vertex.base = info->firstVertex,
         .vertex.count = info->vertexCount,
         .instance.base = firstInstance,
         .instance.count = instanceCount,
         .prim = prim,
         .draw_id = i,
      };
      panvk_cmd_draw(cmdbuf, &draw);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawMultiIndexedEXT)(VkCommandBuffer commandBuffer,
                                       uint32_t drawCount,
                                       const VkMultiDrawIndexedInfoEXT *pIndexInfo,
                                       uint32_t instanceCount,
                                       uint32_t firstInstance,
                                       uint32_t stride,
                                       const int32_t *pVertexOffset)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (drawCount == 0 || instanceCount == 0)
      return;

   assert(firstInstance < INT32_MAX);

   const enum mesa_prim prim = panvk_get_client_prim(cmdbuf);
   uint32_t i = 0;
   vk_foreach_multi_draw_indexed(info, i, pIndexInfo, drawCount, stride) {
      if (info->indexCount == 0)
         continue;
      struct panvk_draw_info draw = {
         .index = panvk_draw_info_index(cmdbuf, info->firstIndex),
         .vertex.base = pVertexOffset ? *pVertexOffset : info->vertexOffset,
         .vertex.count = info->indexCount,
         .instance.count = instanceCount,
         .instance.base = firstInstance,
         .prim = prim,
         .draw_id = i,
      };
      panvk_cmd_draw(cmdbuf, &draw);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirect)(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                                VkDeviceSize offset, uint32_t drawCount,
                                uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);

   if (drawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.draw_count = drawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexedIndirect)(VkCommandBuffer commandBuffer,
                                       VkBuffer _buffer, VkDeviceSize offset,
                                       uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);

   if (drawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, 0),
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.draw_count = drawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirectCount)(VkCommandBuffer commandBuffer,
                                     VkBuffer _buffer,
                                     VkDeviceSize offset,
                                     VkBuffer countBuffer,
                                     VkDeviceSize countBufferOffset,
                                     uint32_t maxDrawCount,
                                     uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(panvk_buffer, count_buffer, countBuffer);

   if (maxDrawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.count_buffer_dev_addr =
         panvk_buffer_gpu_ptr(count_buffer, countBufferOffset),
      .indirect.draw_count = maxDrawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexedIndirectCount)(VkCommandBuffer commandBuffer,
                                            VkBuffer _buffer,
                                            VkDeviceSize offset,
                                            VkBuffer countBuffer,
                                            VkDeviceSize countBufferOffset,
                                            uint32_t maxDrawCount,
                                            uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(panvk_buffer, count_buffer, countBuffer);

   if (maxDrawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, 0),
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.count_buffer_dev_addr =
         panvk_buffer_gpu_ptr(count_buffer, countBufferOffset),
      .indirect.draw_count = maxDrawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, &draw);
}

void
panvk_per_arch(cmd_inherit_render_state)(
   struct panvk_cmd_buffer *cmdbuf,
   const VkCommandBufferBeginInfo *pBeginInfo)
{
   if (cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY ||
       !(pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
      return;

   assert(pBeginInfo->pInheritanceInfo);
   char gcbiar_data[VK_GCBIARR_DATA_SIZE(MAX_RTS)];
   const VkRenderingInfo *resume_info =
      vk_get_command_buffer_inheritance_as_rendering_resume(cmdbuf->vk.level,
                                                            pBeginInfo,
                                                            gcbiar_data);
   if (resume_info) {
      panvk_per_arch(cmd_init_render_state)(cmdbuf, resume_info);
      return;
   }

   const VkCommandBufferInheritanceRenderingInfo *inheritance_info =
      vk_get_command_buffer_inheritance_rendering_info(cmdbuf->vk.level,
                                                       pBeginInfo);
   assert(inheritance_info);

   /* patch inheritance rendering info in-place for Android efr support */
   VkCommandBufferInheritanceRenderingInfo local_inheritance_info;
   VkFormat local_color_format;
   if (vk_android_is_efr_inheritance_rendering_info(
          pBeginInfo->pInheritanceInfo, inheritance_info)) {
      inheritance_info = vk_android_get_efr_inheritance_rendering_info(
         pBeginInfo->pInheritanceInfo, inheritance_info,
         &local_inheritance_info, &local_color_format);
   }

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   render->first_provoking_vertex = U_TRISTATE_UNSET;
   render->maybe_set_tds_provoking_vertex = NULL;
   render->maybe_set_fbds_provoking_vertex = NULL;
   render->suspended = false;
   render->flags = inheritance_info->flags;

   gfx_state_set_dirty(cmdbuf, RENDER_STATE);
   memset(&render->color_attachments, 0, sizeof(render->color_attachments));
   memset(&render->z_attachment, 0, sizeof(render->z_attachment));
   memset(&render->s_attachment, 0, sizeof(render->s_attachment));
   cmdbuf->state.gfx.render.bound_attachments = 0;

   render->view_mask = inheritance_info->viewMask;
   render->layer_count = inheritance_info->viewMask ?
      util_last_bit(inheritance_info->viewMask) : 0;

   /* If a draw was performed, the inherited sample count should match our current sample count */
   const uint32_t sample_count = inheritance_info->rasterizationSamples;
   assert(render->fb.layout.sample_count == 0 ||
          render->fb.layout.sample_count == sample_count);
   render->fb.layout = (struct pan_fb_layout) {
      .sample_count = sample_count,
      .rt_count = MAX2(inheritance_info->colorAttachmentCount, 1),

      .tile_size_px = render->fb.layout.tile_size_px,
      .tile_rt_alloc_B = render->fb.layout.tile_rt_alloc_B,
      .tile_rt_budget_B =
         pan_query_optimal_tib_size(PAN_ARCH, phys_dev->model),
      .tile_z_budget_B =
         pan_query_optimal_z_tib_size(PAN_ARCH, phys_dev->model),
   };
   render->fb.nr_samples = sample_count;

   assert(inheritance_info->colorAttachmentCount <= PAN_MAX_RTS);

   for (uint32_t i = 0; i < inheritance_info->colorAttachmentCount; i++) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_COLOR_BIT(i);
      render->color_attachments.fmts[i] =
         inheritance_info->pColorAttachmentFormats[i];
      render->color_attachments.samples[i] =
         inheritance_info->rasterizationSamples;
      render->fb.layout.rt_formats[i] =
         vk_format_to_pipe_format(inheritance_info->pColorAttachmentFormats[i]);
   }

   if (inheritance_info->depthAttachmentFormat) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_DEPTH_BIT;
      render->z_attachment.fmt = inheritance_info->depthAttachmentFormat;
      render->fb.layout.z_format =
         vk_format_to_pipe_format(inheritance_info->depthAttachmentFormat);
   }

   if (inheritance_info->stencilAttachmentFormat) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_STENCIL_BIT;
      render->s_attachment.fmt = inheritance_info->stencilAttachmentFormat;
      render->fb.layout.s_format =
         vk_format_to_pipe_format(inheritance_info->stencilAttachmentFormat);
   }

   const VkRenderingAttachmentLocationInfoKHR att_loc_info_default = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR,
      .colorAttachmentCount = inheritance_info->colorAttachmentCount,
   };
   const VkRenderingAttachmentLocationInfoKHR *att_loc_info =
      vk_get_command_buffer_rendering_attachment_location_info(
         cmdbuf->vk.level, pBeginInfo);
   if (att_loc_info == NULL)
      att_loc_info = &att_loc_info_default;

   vk_cmd_set_rendering_attachment_locations(&cmdbuf->vk, att_loc_info);
   vk_cmd_set_cb_attachment_count(&cmdbuf->vk,
                                  inheritance_info->colorAttachmentCount);
}

static void
invalidate_initial_attachment_crcs(struct panvk_cmd_buffer *cmdbuf,
                                   const VkRenderingInfo *rendering)
{
   if (rendering->flags & VK_RENDERING_RESUMING_BIT)
      return;

   uint64_t addrs[PAN_MAX_RTS];
   uint32_t addr_count = 0;

   for (uint32_t i = 0; i < rendering->colorAttachmentCount; i++) {
      const VkRenderingAttachmentInfo *att = &rendering->pColorAttachments[i];

      const VkRenderingAttachmentInitialLayoutInfoMESA *initial =
         vk_find_struct_const(att->pNext,
                              RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA);

      if (!initial || initial->initialLayout != VK_IMAGE_LAYOUT_PREINITIALIZED)
         continue;

      VK_FROM_HANDLE(panvk_image_view, iview, att->imageView);
      if (!iview || iview->pview.first_level != 0)
         continue;

      struct panvk_image *image =
         container_of(iview->vk.image, struct panvk_image, vk);
      uint64_t header_addr = panvk_image_plane_crc_header_addr(image);

      if (!header_addr)
         continue;

      bool duplicate = false;
      for (uint32_t j = 0; j < addr_count; j++) {
         duplicate |= addrs[j] == header_addr;
      }

      if (!duplicate) {
         addrs[addr_count++] = header_addr;
      }
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);

   for (uint32_t i = 0; i < addr_count; i++) {
      panvk_per_arch(cmd_invalidate_crc)(b, addrs[i]);
   }
}

static inline bool
panvk_rect2d_equal(VkRect2D a, VkRect2D b)
{
   return a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
          a.extent.width == b.extent.width && a.extent.height == b.extent.height;
}

static uint32_t
panvk_extract_clear_candidate(struct panvk_cmd_buffer *cmdbuf,
                              const VkRenderingInfo *ri,
                              struct panvk_deferred_clear out[2])
{
   if (!panvk_defer_clear_enabled() ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) ||
       cmdbuf->state.cond_render.enabled ||
       cmdbuf->state.contains_timestamp_queries ||
       cmdbuf->state.gfx.occlusion_query.syncobj ||
       cmdbuf->state.gfx.render.oq.last ||
       PANVK_DEBUG(TRACE) ||
       ri->flags != 0 || ri->viewMask != 0 || ri->layerCount != 1)
      return 0;

   if (vk_find_struct_const(ri->pNext,
                            MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT) ||
       vk_find_struct_const(ri->pNext,
                            RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR))
      return 0;

   uint32_t active_color_idx = UINT32_MAX;
   for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
      if (ri->pColorAttachments[i].imageView != VK_NULL_HANDLE) {
         if (active_color_idx != UINT32_MAX)
            return 0;
         active_color_idx = i;
      }
   }

   const VkRenderingAttachmentInfo *z_att =
      (ri->pDepthAttachment && ri->pDepthAttachment->imageView != VK_NULL_HANDLE)
         ? ri->pDepthAttachment
         : NULL;
   const VkRenderingAttachmentInfo *s_att =
      (ri->pStencilAttachment &&
       ri->pStencilAttachment->imageView != VK_NULL_HANDLE)
         ? ri->pStencilAttachment
         : NULL;

   /* Allow single color clear, depth(/stencil) clear, or combined color+DS. */
   if (active_color_idx == UINT32_MAX && !z_att)
      return 0;
   if (!z_att && s_att)
      return 0;

   uint32_t count = 0;
   if (active_color_idx != UINT32_MAX) {
      const VkRenderingAttachmentInfo *ca =
         &ri->pColorAttachments[active_color_idx];
      if (ca->pNext != NULL ||
          ca->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
          ca->storeOp != VK_ATTACHMENT_STORE_OP_STORE ||
          ca->resolveMode != VK_RESOLVE_MODE_NONE)
         return 0;
      VK_FROM_HANDLE(panvk_image_view, iview, ca->imageView);
      if (iview->vk.level_count != 1 || iview->vk.layer_count != 1 ||
          ri->renderArea.offset.x != 0 || ri->renderArea.offset.y != 0 ||
          ri->renderArea.extent.width != iview->vk.extent.width ||
          ri->renderArea.extent.height != iview->vk.extent.height)
         return 0;
      out[count] = (struct panvk_deferred_clear){
         .valid = true,
         .is_depth = false,
         .has_stencil = false,
         .image = iview->vk.image,
         .format = iview->vk.format,
         .mip_level = iview->vk.base_mip_level,
         .array_layer = iview->vk.base_array_layer,
         .render_area = ri->renderArea,
         .att = *ca,
      };
      out[count].att.pNext = NULL;
      count++;
   }

   if (z_att) {
      if (z_att->pNext != NULL ||
          z_att->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
          z_att->storeOp != VK_ATTACHMENT_STORE_OP_STORE ||
          z_att->resolveMode != VK_RESOLVE_MODE_NONE)
         return 0;
      if (s_att &&
          (s_att->pNext != NULL ||
           s_att->imageView != z_att->imageView ||
           s_att->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
           s_att->storeOp != VK_ATTACHMENT_STORE_OP_STORE ||
           s_att->resolveMode != VK_RESOLVE_MODE_NONE))
         return 0;

      VK_FROM_HANDLE(panvk_image_view, zview, z_att->imageView);
      if (zview->vk.level_count != 1 || zview->vk.layer_count != 1 ||
          ri->renderArea.offset.x != 0 || ri->renderArea.offset.y != 0 ||
          ri->renderArea.extent.width != zview->vk.extent.width ||
          ri->renderArea.extent.height != zview->vk.extent.height)
         return 0;

      out[count] = (struct panvk_deferred_clear){
         .valid = true,
         .is_depth = true,
         .has_stencil = s_att != NULL,
         .image = zview->vk.image,
         .format = zview->vk.format,
         .mip_level = zview->vk.base_mip_level,
         .array_layer = zview->vk.base_array_layer,
         .render_area = ri->renderArea,
         .att = *z_att,
      };
      out[count].att.pNext = NULL;
      if (s_att) {
         out[count].s_att = *s_att;
         out[count].s_att.pNext = NULL;
      }
      count++;
   }

   return count;
}

static bool
panvk_merge_rp_enabled(void)
{
   static int enabled = -1;
   if (unlikely(enabled < 0)) {
      const char *env = getenv("PANVK_MERGE_RP");
      enabled = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   return enabled != 0;
}

static bool
panvk_layout_is_strict_attachment(VkImageLayout layout, bool is_color)
{
   if (is_color) {
      return layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
             layout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
   }
   return layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
          layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
          layout == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
          layout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
}

static bool
panvk_extract_rp_att(const VkRenderingAttachmentInfo *att, bool is_color,
                     struct panvk_deferred_rp_att *out, bool *has_att,
                     bool *strict_layouts)
{
   if (!att || att->imageView == VK_NULL_HANDLE) {
      *has_att = false;
      memset(out, 0, sizeof(*out));
      return true;
   }
   if (att->resolveMode != VK_RESOLVE_MODE_NONE ||
       att->resolveImageView != VK_NULL_HANDLE)
      return false;

   const VkRenderingAttachmentInitialLayoutInfoMESA *init_layout =
      vk_find_struct_const(att->pNext,
                           RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA);
   if (init_layout && init_layout->initialLayout == VK_IMAGE_LAYOUT_PREINITIALIZED)
      return false;

   VK_FROM_HANDLE(panvk_image_view, iv, att->imageView);
   if (iv->vk.level_count != 1 || iv->vk.layer_count != 1)
      return false;

   if (!panvk_layout_is_strict_attachment(att->imageLayout, is_color))
      *strict_layouts = false;

   *has_att = true;
   *out = (struct panvk_deferred_rp_att){
      .image = iv->vk.image,
      .format = iv->vk.format,
      .mip_level = iv->vk.base_mip_level,
      .array_layer = iv->vk.base_array_layer,
      .store_op = att->storeOp,
   };
   return true;
}

static bool
panvk_rp_att_equal(const struct panvk_deferred_rp_att *a,
                   const struct panvk_deferred_rp_att *b)
{
   return a->image == b->image && a->format == b->format &&
          a->mip_level == b->mip_level && a->array_layer == b->array_layer &&
          a->store_op == b->store_op;
}

static bool
panvk_extract_mergeable_rp(const struct panvk_cmd_buffer *cmdbuf,
                           const VkRenderingInfo *ri,
                           struct panvk_deferred_rp *out)
{
   memset(out, 0, sizeof(*out));
   if (!panvk_merge_rp_enabled() ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) ||
       ri->flags != 0 || ri->pNext != NULL ||
       ri->viewMask != 0 || ri->layerCount != 1 ||
       ri->colorAttachmentCount > PAN_MAX_RTS)
      return false;

   bool any_att = false;
   bool strict_layouts = true;
   out->color_att_count = ri->colorAttachmentCount;
   out->render_area = ri->renderArea;

   for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
      bool has = false;
      if (!panvk_extract_rp_att(&ri->pColorAttachments[i], true,
                                &out->colors[i], &has, &strict_layouts))
         return false;
      any_att |= has;
   }
   if (!panvk_extract_rp_att(ri->pDepthAttachment, false, &out->depth,
                             &out->has_depth, &strict_layouts))
      return false;
   if (!panvk_extract_rp_att(ri->pStencilAttachment, false, &out->stencil,
                             &out->has_stencil, &strict_layouts))
      return false;
   any_att |= out->has_depth || out->has_stencil;
   if (!any_att)
      return false;

   out->strict_att_layouts = strict_layouts;
   out->mergeable = true;
   return true;
}

static bool
panvk_can_merge_into_deferred_rp(const struct panvk_cmd_buffer *cmdbuf,
                                 const VkRenderingInfo *ri)
{
   const struct panvk_deferred_rp *prev = &cmdbuf->state.deferred_rp;
   struct panvk_deferred_rp next;
   if (!prev->active || !panvk_extract_mergeable_rp(cmdbuf, ri, &next))
      return false;

   if (prev->has_pending_barrier &&
       (!prev->strict_att_layouts || !next.strict_att_layouts ||
        prev->rp_writes_global))
      return false;

   if (next.color_att_count != prev->color_att_count ||
       next.has_depth != prev->has_depth ||
       next.has_stencil != prev->has_stencil ||
       !panvk_rect2d_equal(next.render_area, prev->render_area))
      return false;

   for (uint32_t i = 0; i < next.color_att_count; i++) {
      if (!panvk_rp_att_equal(&prev->colors[i], &next.colors[i]))
         return false;
      if (next.colors[i].image &&
          ri->pColorAttachments[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
         return false;
   }
   if (next.has_depth) {
      if (!panvk_rp_att_equal(&prev->depth, &next.depth) ||
          ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
         return false;
   }
   if (next.has_stencil) {
      if (!panvk_rp_att_equal(&prev->stencil, &next.stencil) ||
          ri->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
         return false;
   }
   return true;
}

static void
panvk_remove_deferred_clear(struct panvk_cmd_buffer *cmdbuf, uint32_t idx)
{
   assert(idx < cmdbuf->state.deferred_clear_count);
   uint32_t last = --cmdbuf->state.deferred_clear_count;
   if (idx != last)
      cmdbuf->state.deferred_clears[idx] = cmdbuf->state.deferred_clears[last];
   if (cmdbuf->state.deferred_clear_count == 0)
      cmdbuf->state.deferred_clear_saw_barrier = false;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBeginRendering)(VkCommandBuffer commandBuffer,
                                  const VkRenderingInfo *pRenderingInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   panvk_diag_render_target(pRenderingInfo);
   ASSERTED struct panvk_cmd_graphics_state *state = &cmdbuf->state.gfx;

   panvk_per_arch(cmd_flush_deferred_blit)(cmdbuf);

   /* patch rendering info in-place for Android efr support */
   VkRenderingInfo local_rendering_info;
   VkRenderingAttachmentInfo local_color_att;
   if (vk_android_is_efr_rendering_info(pRenderingInfo)) {
      pRenderingInfo = vk_android_get_efr_rendering_info(
         pRenderingInfo, &local_rendering_info, &local_color_att);
   }

   if (unlikely(cmdbuf->state.deferred_rp.active)) {
      if (panvk_can_merge_into_deferred_rp(cmdbuf, pRenderingInfo)) {
         cmdbuf->state.deferred_rp.active = false;
         cmdbuf->state.deferred_rp.has_pending_barrier = false;
         cmdbuf->state.deferred_rp.pending_barrier = (VkMemoryBarrier2){0};
         cmdbuf->state.in_rendering = true;
         cmdbuf->state.active_clear_candidate_count = 0;
         return;
      }
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   }

   /* Fold any matching deferred clear-only render passes into LOAD_OP_CLEAR
    * on this render pass, eliminating redundant clear tile-writeback + reload. */
   VkRenderingInfo dc_ri;
   VkRenderingAttachmentInfo dc_colors[PAN_MAX_RTS];
   VkRenderingAttachmentInfo dc_z_att, dc_s_att;
   if (unlikely(cmdbuf->state.deferred_clear_count > 0)) {
      bool patched = false;
      dc_ri = *pRenderingInfo;
      if (!(pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT) &&
          pRenderingInfo->viewMask == 0 && pRenderingInfo->layerCount == 1 &&
          pRenderingInfo->colorAttachmentCount <= PAN_MAX_RTS) {
         if (pRenderingInfo->colorAttachmentCount) {
            memcpy(dc_colors, pRenderingInfo->pColorAttachments,
                   pRenderingInfo->colorAttachmentCount * sizeof(dc_colors[0]));
            dc_ri.pColorAttachments = dc_colors;
         }
         if (pRenderingInfo->pDepthAttachment) {
            dc_z_att = *pRenderingInfo->pDepthAttachment;
            dc_ri.pDepthAttachment = &dc_z_att;
         }
         if (pRenderingInfo->pStencilAttachment) {
            dc_s_att = *pRenderingInfo->pStencilAttachment;
            dc_ri.pStencilAttachment = &dc_s_att;
         }

         for (uint32_t i = 0; i < pRenderingInfo->colorAttachmentCount; i++) {
            VkRenderingAttachmentInfo *ca = &dc_colors[i];
            if (ca->imageView == VK_NULL_HANDLE)
               continue;
            VK_FROM_HANDLE(panvk_image_view, iv, ca->imageView);
            if (iv->vk.level_count != 1 || iv->vk.layer_count != 1)
               continue;
            for (uint32_t d = 0; d < cmdbuf->state.deferred_clear_count; d++) {
               const struct panvk_deferred_clear *dc =
                  &cmdbuf->state.deferred_clears[d];
               if (dc->is_depth || dc->image != iv->vk.image ||
                   dc->format != iv->vk.format ||
                   dc->mip_level != iv->vk.base_mip_level ||
                   dc->array_layer != iv->vk.base_array_layer ||
                   !panvk_rect2d_equal(dc->render_area, pRenderingInfo->renderArea))
                  continue;
               if (ca->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                  ca->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                  ca->clearValue = dc->att.clearValue;
                  patched = true;
               }
               panvk_remove_deferred_clear(cmdbuf, d);
               break;
            }
         }

         if (pRenderingInfo->pDepthAttachment &&
             dc_z_att.imageView != VK_NULL_HANDLE) {
            VK_FROM_HANDLE(panvk_image_view, zv, dc_z_att.imageView);
            if (zv->vk.level_count == 1 && zv->vk.layer_count == 1) {
               const bool has_s = pRenderingInfo->pStencilAttachment &&
                                  dc_s_att.imageView != VK_NULL_HANDLE;
               const struct panvk_image_view *sv = NULL;
               if (has_s) {
                  VK_FROM_HANDLE(panvk_image_view, sv_tmp, dc_s_att.imageView);
                  sv = sv_tmp;
               }
               for (uint32_t d = 0; d < cmdbuf->state.deferred_clear_count; d++) {
                  const struct panvk_deferred_clear *dc =
                     &cmdbuf->state.deferred_clears[d];
                  if (!dc->is_depth || dc->image != zv->vk.image ||
                      dc->format != zv->vk.format ||
                      dc->mip_level != zv->vk.base_mip_level ||
                      dc->array_layer != zv->vk.base_array_layer ||
                      !panvk_rect2d_equal(dc->render_area,
                                          pRenderingInfo->renderArea))
                     continue;
                  if (dc->has_stencil &&
                      (!sv || sv->vk.image != dc->image ||
                       sv->vk.base_mip_level != dc->mip_level ||
                       sv->vk.base_array_layer != dc->array_layer ||
                       sv->vk.level_count != 1 || sv->vk.layer_count != 1))
                     continue;
                  if (dc_z_att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                     dc_z_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                     dc_z_att.clearValue = dc->att.clearValue;
                     patched = true;
                  }
                  if (dc->has_stencil &&
                      dc_s_att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                     dc_s_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                     dc_s_att.clearValue = dc->s_att.clearValue;
                     patched = true;
                  }
                  panvk_remove_deferred_clear(cmdbuf, d);
                  break;
               }
            }
         }
      }
      if (patched)
         pRenderingInfo = &dc_ri;
   }

   struct panvk_deferred_clear candidates[2] = {{0}, {0}};
   uint32_t candidate_count =
      panvk_extract_clear_candidate(cmdbuf, pRenderingInfo, candidates);

   if (unlikely(cmdbuf->state.deferred_clear_count > 0)) {
      if ((cmdbuf->state.deferred_clear_saw_barrier && candidate_count == 0) ||
          cmdbuf->state.deferred_clear_count + candidate_count >
             PANVK_MAX_DEFERRED_CLEARS) {
         panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf, NULL);
      } else {
         /* Flush only deferred clears whose image overlaps an attachment of
          * this render pass (and wasn't already folded/superseded above). */
         for (uint32_t i = 0; i < pRenderingInfo->colorAttachmentCount; i++) {
            const VkRenderingAttachmentInfo *ca =
               &pRenderingInfo->pColorAttachments[i];
            if (ca->imageView != VK_NULL_HANDLE) {
               VK_FROM_HANDLE(panvk_image_view, iv, ca->imageView);
               panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf,
                                                               iv->vk.image);
            }
            if (ca->resolveImageView != VK_NULL_HANDLE) {
               VK_FROM_HANDLE(panvk_image_view, riv, ca->resolveImageView);
               panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf,
                                                               riv->vk.image);
            }
         }
         if (pRenderingInfo->pDepthAttachment &&
             pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE) {
            VK_FROM_HANDLE(panvk_image_view, zv,
                           pRenderingInfo->pDepthAttachment->imageView);
            panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf,
                                                            zv->vk.image);
         }
         if (pRenderingInfo->pStencilAttachment &&
             pRenderingInfo->pStencilAttachment->imageView != VK_NULL_HANDLE) {
            VK_FROM_HANDLE(panvk_image_view, sv,
                           pRenderingInfo->pStencilAttachment->imageView);
            panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf,
                                                            sv->vk.image);
         }
      }
   }

   cmdbuf->state.active_clear_candidate_count = candidate_count;
   if (candidate_count > 0) {
      memcpy(cmdbuf->state.active_clear_candidates, candidates,
             candidate_count * sizeof(candidates[0]));
   }
   VkRenderingInfo ds_ri;
   VkRenderingAttachmentInfo ds_colors[2];
   bool is_downscale_rp = false;
   if (unlikely(cmdbuf->state.meta_downscale_dst_view != VK_NULL_HANDLE)) {
      assert(pRenderingInfo->colorAttachmentCount == 1);
      ds_ri = *pRenderingInfo;
      ds_colors[0] = pRenderingInfo->pColorAttachments[0];
      ds_colors[1] = (VkRenderingAttachmentInfo){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = cmdbuf->state.meta_downscale_dst_view,
         .imageLayout = cmdbuf->state.meta_downscale_dst_layout,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      };
      ds_ri.colorAttachmentCount = 2;
      ds_ri.pColorAttachments = ds_colors;
      pRenderingInfo = &ds_ri;
      cmdbuf->state.meta_downscale_dst_view = VK_NULL_HANDLE;
      is_downscale_rp = true;
   }

   if (!is_downscale_rp) {
      panvk_extract_mergeable_rp(cmdbuf, pRenderingInfo,
                                 &cmdbuf->state.deferred_rp);
   } else {
      cmdbuf->state.deferred_rp.mergeable = false;
   }
   cmdbuf->state.in_rendering = true;

   bool resuming = pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT;
   if (resuming)
      cmdbuf->state.frag_lsc_dirty = true;

   cmdbuf->state.meta_downscale_active = is_downscale_rp;
   panvk_per_arch(cmd_init_render_state)(cmdbuf, pRenderingInfo);
   cmdbuf->state.meta_downscale_active = false;

   /* Renderpass lowering can fold an initial layout transition into
    * CmdBeginRendering() and report the old layout through
    * VkRenderingAttachmentInitialLayoutInfoMESA instead of an image barrier.
    *
    * If the previous image content could have been modified by the host
    * (PREINITIALIZED), we need to invalidate CRC.
    */
   invalidate_initial_attachment_crcs(cmdbuf, pRenderingInfo);

   /* If we're not resuming, the FBD should be NULL. */
   assert(!state->render.fbds.gpu || resuming);

   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_RENDER);
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_FRAGMENT, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_RENDER);
}

static void
set_run_fullscreen_tiler_flags(struct cs_builder *b, uint32_t layer_index,
                               uint32_t view_mask)
{
   /* For RUN_FULLSCREEN, HW expects 0 for all flags. Only scissor_array_enable
    * and the layer selection fields can be set to other values. */
   struct mali_primitive_flags_packed tiler_flags = {0};
   pan_pack(&tiler_flags, PRIMITIVE_FLAGS, cfg) {
      /* These default to non-zero */
      cfg.low_depth_cull = false;
      cfg.high_depth_cull = false;
#if PAN_ARCH < 14
      cfg.view_mask = view_mask;
#else
      cfg.layer_index = layer_index;
#endif
   }

   cs_update_vt_ctx(b)
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tiler_flags.opaque[0]);

#if PAN_ARCH >= 14
   struct mali_primitive_flags_2_packed tiler_flags_2;
   pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
      cfg.view_mask = view_mask;
   }

   cs_update_vt_ctx(b)
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
#endif
}

/* If layer_count is 0, then reads the layer count dynamically from the
 * subqueue context and clears all layers. */
static void
cmd_run_fullscreen(struct panvk_cmd_buffer *cmdbuf, uint64_t dcd,
                   bool ignore_scissor, uint32_t base_layer,
                   uint32_t layer_count)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!inherits_render_ctx(cmdbuf)) {
      VkResult result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   struct cs_index draw_ptr = cs_scratch_reg64(b, 0);
   struct cs_index tf_tmp = cs_scratch_reg32(b, 2);
#if PAN_ARCH >= 11
   struct cs_index tf2_tmp = cs_scratch_reg32(b, 3);
#endif
#if PAN_ARCH >= 13
   struct cs_index dcd0_tmp = cs_scratch_reg32(b, 4);
   struct cs_index dcd1_tmp = cs_scratch_reg32(b, 5);
   struct cs_index dcd2_tmp = cs_scratch_reg32(b, 6);
#endif
   struct cs_index scissor_tmp = cs_scratch_reg64(b, 8);
#if PAN_ARCH >= 14
   struct cs_index layer = cs_scratch_reg32(b, 10);
#else
   struct cs_index render_ctx_values = cs_scratch_reg64(b, 10);
   struct cs_index tiler_ctx_tmp = cs_scratch_reg64(b, 12);
#endif
   struct cs_index trace_regs = cs_scratch_reg_tuple(b, 14, 4);

   cs_move64_to(b, draw_ptr, dcd);

   /* We need to set our own tiler flags so save them off */
   cs_move_reg32(b, tf_tmp, cs_sr_reg32(b, IDVS, TILER_FLAGS));

#if PAN_ARCH >= 11
   cs_move_reg32(b, tf2_tmp, cs_sr_reg32(b, IDVS, TILER_FLAGS2));
   cs_update_vt_ctx(b) {
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
      }
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
   }
#endif

   /* Starting with v13, the DCD flag registers have to match the flag fields
    * in the DrawCallDescriptor we provide in memory so we have to save them
    * off.
    */
#if PAN_ARCH >= 13
   cs_move_reg32(b, dcd0_tmp, cs_sr_reg32(b, IDVS, DCD0));
   cs_move_reg32(b, dcd1_tmp, cs_sr_reg32(b, IDVS, DCD1));
   cs_move_reg32(b, dcd2_tmp, cs_sr_reg32(b, IDVS, DCD2));

   cs_update_vt_ctx(b) {
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD0), draw_ptr, 0);
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD1), draw_ptr, 1 * 4);
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD2), draw_ptr, 5 * 4);
   }
#endif

   /* RUN_FULLSCREEN respects scissors but for some things like barrier draws,
    * we want to ignore the scissor so we have to save off the old one and use
    * a default.
    */
   if (ignore_scissor) {
      struct mali_scissor_packed scissor;
      pan_pack(&scissor, SCISSOR, cfg) {
         cfg.scissor_minimum_x = 0;
         cfg.scissor_minimum_y = 0;
         cfg.scissor_maximum_x = UINT16_MAX;
         cfg.scissor_maximum_y = UINT16_MAX;
      }

      cs_move_reg64(b, scissor_tmp, cs_sr_reg64(b, IDVS, SCISSOR_BOX));

      cs_update_vt_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                      scissor.opaque[0] | (uint64_t)scissor.opaque[1] << 32);
      }
   }

   uint32_t render_view_mask = cmdbuf->state.gfx.render.view_mask;
   uint32_t render_layer_count = cmdbuf->state.gfx.render.layer_count;

   /* If render_layer_count is known (non-zero), assert that base_layer and
    * layer_count stay in bounds so we don't select an invalid tiler descriptor
    * or view mask.
    */
   assert(base_layer <= render_layer_count || render_layer_count == 0);
   assert(layer_count <= render_layer_count - base_layer ||
          render_layer_count == 0);

   if (layer_count == 0) {
      assert(base_layer == 0);

#if PAN_ARCH >= 14
      cs_load32_to(b, layer, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.layer_count));

      /* view_mask is always 0, so we can set TILER_FLAGS2 outside of the
       * loop */
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
         cfg.view_mask = 0;
      }
      cs_update_vt_ctx(b) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                      tiler_flags_2.opaque[0]);
      }

      cs_while(b, MALI_CS_CONDITION_GREATER, layer) {
         cs_add_imm32(b, layer, layer, -1);

         /* Dynamic set_run_fullscreen_tiler_flags(b, layer, 0)
          *
          * The only field that needs to be set in TILER_FLAGS is layer_index,
          * bits 24 to 32 */
         cs_update_vt_ctx(b) {
            cs_lshift_imm32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), layer, 24);
         }

         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
#else
      struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

      /* The two fields we want to read are adjacent, so we can issue a single
       * read */
      STATIC_ASSERT(
         offsetof(struct panvk_cs_subqueue_context, render.last_td_fullscreen_tiler_flags) ==
         offsetof(struct panvk_cs_subqueue_context, render.td_count) + 4);
      struct cs_index td_count = cs_extract32(b, render_ctx_values, 0);
      struct cs_index last_td_tiler_flags =
         cs_extract32(b, render_ctx_values, 1);

      cs_load64_to(b, render_ctx_values, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, render.td_count));

      cs_add_imm64(b, tiler_ctx_tmp, tiler_ctx_addr, 0);

      set_run_fullscreen_tiler_flags(b, 0,
                                     BITFIELD_MASK(MAX_LAYERS_PER_TILER_DESC));

      cs_while(b, MALI_CS_CONDITION_GREATER, td_count) {
         cs_add_imm32(b, td_count, td_count, -1);

         cs_if(b, MALI_CS_CONDITION_EQUAL, td_count) {
            /* Last TD gets alternate tiler flags which may have a partial
             * view mask */
            cs_update_vt_ctx(b) {
                cs_add_imm32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS),
                            last_td_tiler_flags, 0);
            }
         }

         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);

         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                         pan_size(TILER_CONTEXT));
         }
      }

      cs_update_vt_ctx(b) {
        cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_tmp, 0);
      }
#endif
   } else if (render_view_mask) {
      /* Multiview always fits inside a single tiler context */
      uint32_t view_mask =
         BITFIELD_RANGE(base_layer, layer_count) & render_view_mask;

      if (view_mask != 0) {
         set_run_fullscreen_tiler_flags(b, 0, view_mask);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
   } else {
#if PAN_ARCH >= 14
      for (uint32_t l = base_layer; l < base_layer + layer_count; l++) {
         set_run_fullscreen_tiler_flags(b, l, 0);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
#else
      /* RUN_FULLSCREEN uses IDVS.TILER_CTX and a view mask that is relative to
       * the tiler descriptor. */
      uint32_t first_td = base_layer / MAX_LAYERS_PER_TILER_DESC;
      uint32_t last_td =
         (base_layer + layer_count - 1) / MAX_LAYERS_PER_TILER_DESC;
      struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

      if (first_td) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                     first_td * pan_size(TILER_CONTEXT));
         }
      }

      for (uint32_t td = first_td; td <= last_td; td++) {
         uint32_t td_base = td * MAX_LAYERS_PER_TILER_DESC;
         uint32_t first = MAX2(base_layer, td_base);
         uint32_t last =
            MIN2(base_layer + layer_count, td_base + MAX_LAYERS_PER_TILER_DESC);
         uint32_t view_mask = BITFIELD_RANGE(first - td_base, last - first);

         set_run_fullscreen_tiler_flags(b, 0, view_mask);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);

         if (td != last_td) {
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                        pan_size(TILER_CONTEXT));
            }
         }
      }

      if (last_td) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                     -(last_td * pan_size(TILER_CONTEXT)));
         }
      }
#endif
   }

   cs_update_vt_ctx(b) {
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tf_tmp);
#if PAN_ARCH >= 11
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2), tf2_tmp);
#endif
#if PAN_ARCH >= 13
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD0), dcd0_tmp);
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD1), dcd1_tmp);
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD2), dcd2_tmp);
#endif
      if (ignore_scissor)
         cs_move_reg64(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX), scissor_tmp);
   }
}

void
panvk_per_arch(cmd_fb_barrier)(struct panvk_cmd_buffer *cmdbuf)
{
   /* For inherited secondary cmdbufs, we fetch the layer count dynamically */
   if (cmdbuf->state.gfx.render.layer_count == 0 &&
       !inherits_render_ctx(cmdbuf))
      return;

   struct pan_ptr zsd = panvk_cmd_alloc_desc(cmdbuf, DEPTH_STENCIL);
   if (!zsd.gpu)
      return;

   pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
      cfg.stencil_test_enable = false;
      cfg.depth_write_enable = false;
      cfg.depth_function = MALI_FUNC_ALWAYS;
   };

   struct pan_ptr dcd = panvk_cmd_alloc_desc(cmdbuf, DRAW);
   if (!dcd.gpu)
      return;

   pan_cast_and_pack(dcd.cpu, DRAW, cfg) {
      cfg.flags_0.allow_forward_pixel_to_kill = false;
      cfg.flags_0.allow_forward_pixel_to_be_killed = false;
      cfg.flags_0.primitive_barrier = true;
      cfg.flags_0.occlusion_query = MALI_OCCLUSION_MODE_DISABLED;

      cfg.flags_2.read_mask = 0;
      cfg.flags_2.write_mask = 0;
#if PAN_ARCH >= 11
      cfg.flags_2.no_shader_depth_read = true;
      cfg.flags_2.no_shader_stencil_read = true;
#endif

      cfg.depth_stencil = zsd.gpu;
   };

   cmd_run_fullscreen(cmdbuf, dcd.gpu, true, 0,
                      cmdbuf->state.gfx.render.layer_count);
}

static void
flush_tiling(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!cmdbuf->state.gfx.render.tiler && !inherits_render_ctx(cmdbuf))
      return;

   /* Flush the tiling operations and signal the internal sync object. */
   cs_finish_tiling(b);

   /* We're relying on PANVK_SUBQUEUE_VERTEX_TILER being the first queue to
    * skip an ADD operation on the syncobjs pointer. */
   STATIC_ASSERT(PANVK_SUBQUEUE_VERTEX_TILER == 0);

#if PAN_ARCH >= 11
   /* Drain the current VT endpoint scoreboard slot before signaling the
    * fragment subqueue. On v13 (Mali-G925), SYNC_ADD64 with DEFER_INDIRECT
    * alone can wake RUN_FRAGMENT before heavy spilling IDVS jobs finish
    * writing varyings, causing intermittent corruption/zero reads. */
   cs_wait_indirect(b);

   struct cs_index sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index add_val = cs_scratch_reg64(b, 2);

   cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                offsetof(struct panvk_cs_subqueue_context, syncobjs));

   cs_move64_to(b, add_val, 1);
   if (cmdbuf_emits_gpu_vt_end(cmdbuf))
      cs_vt_end(b, cmdbuf_uses_gpu_vt_end_sync(cmdbuf) ? cs_now()
                                                       : cs_defer_indirect());
   if (cmdbuf_emits_gpu_vt_start_lead(cmdbuf)) {
      /* 探针：预发下一 renderpass 的 VT_STARTED，压掉 E(r)→S(r+1) 的
       * vt_end == vt_start 非法窗口。 */
      cs_vt_start(b, cs_now());
      panvk_device_kbase_heap_vt_start_prepaid_inc(
         to_panvk_device(cmdbuf->vk.base.device));
   }
   panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, true,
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

   cs_move64_to(b, add_val, 1);

   cs_match_iter_sb(b, x, iter_sb, cmp_scratch) {
      if (cmdbuf_emits_gpu_vt_end(cmdbuf))
         cs_vt_end(b, cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                             cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
   }
#endif

   /* Update the vertex seqno. */
   ++cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].relative_sync_point;
}

static void
wait_finish_tiling(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   struct cs_index vt_sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index vt_sync_point = cs_scratch_reg64(b, 2);
   uint64_t rel_vt_sync_point =
      cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].relative_sync_point;

   cs_load64_to(b, vt_sync_addr, cs_subqueue_ctx_reg(b),
                offsetof(struct panvk_cs_subqueue_context, syncobjs));

   cs_add_imm64(b, vt_sync_point,
                cs_progress_seqno_reg(b, PANVK_SUBQUEUE_VERTEX_TILER),
                rel_vt_sync_point);

   panvk_instr_sync64_wait(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, false,
                           MALI_CS_CONDITION_GREATER, vt_sync_point,
                           vt_sync_addr);
}

static void
setup_tiler_oom_ctx(struct panvk_cmd_buffer *cmdbuf, uint32_t fbd_tag)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   /* Multiview FBD arrays contain only the enabled views. */
   uint32_t layer_count = calc_enabled_layer_count(cmdbuf);
   uint32_t td_count = DIV_ROUND_UP(layer_count, MAX_LAYERS_PER_TILER_DESC);

   struct cs_index counter = cs_scratch_reg32(b, 1);
   cs_move32_to(b, counter, 0);
   cs_store32(b, counter, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(counter));

   struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 6);
   cs_add_imm64(b, fbd_ptr_reg, cs_sr_reg64(b, FRAGMENT, FBD_POINTER),
                -(int32_t)fbd_tag);

   /* The OOM handler may use both spill and final stores. Preserve every
    * possible CRC state address so the first IR invocation can invalidate them
    * all.
    */
   uint64_t crc_addrs[PAN_MAX_RTS * 2] = {};
   uint32_t crc_addr_count = 0;

   const struct pan_fb_store *stores[] = {
      &render->fb.spill.store,
      &render->fb.store,
   };

   for (uint32_t s = 0; s < ARRAY_SIZE(stores); s++) {
      for (uint32_t rt = 0; rt < render->fb.layout.rt_count; rt++) {
         const struct pan_fb_store_target *target = &stores[s]->rts[rt];
         uint64_t addr = target->store ? target->crc_header_addr : 0;

         if (!addr)
            continue;

         bool duplicate = false;
         for (uint32_t i = 0; i < crc_addr_count; i++) {
            if (crc_addrs[i] == addr) {
               duplicate = true;
               break;
            }
         }

         if (!duplicate)
            crc_addrs[crc_addr_count++] = addr;
      }
   }

   assert(crc_addr_count <= ARRAY_SIZE(crc_addrs));

   cs_move32_to(b, counter, crc_addr_count);
   cs_store32(b, counter, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(crc_header_addr_count));

   static_assert(ARRAY_SIZE(crc_addrs) % 4 == 0,
                 "crc_addrs must be a multiple of four");
   struct cs_index addr_regs = cs_scratch_reg_tuple(b, 8, 8);

   for (uint32_t base = 0; base < ARRAY_SIZE(crc_addrs); base += 4) {
      for (uint32_t i = 0; i < 4; i++) {
         cs_move64_to(b, cs_extract64(b, addr_regs, i * 2),
                      crc_addrs[base + i]);
      }

      cs_store(b, addr_regs, cs_subqueue_ctx_reg(b), BITFIELD_MASK(8),
               TILER_OOM_CTX_FIELD_OFFSET(crc_header_addrs) +
                  base * sizeof(crc_addrs[0]));
   }

   cs_store64(b, fbd_ptr_reg, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(layer_fbd_ptr));

   for (uint32_t ir_pass = 0; ir_pass < PANVK_IR_PASS_COUNT; ir_pass++) {
      const uint32_t ir_descs_offset =
         TILER_OOM_CTX_FIELD_OFFSET(ir_descs) + (sizeof(uint64_t) * ir_pass);
      struct cs_index ir_fbds_reg = cs_scratch_reg64(b, 2);

      cs_move64_to(b, ir_fbds_reg, render->ir.fbds[ir_pass]);
      cs_store64(b, ir_fbds_reg, cs_subqueue_ctx_reg(b), ir_descs_offset);
   }

   struct cs_index td_count_reg = cs_scratch_reg32(b, 4);
   cs_move32_to(b, td_count_reg, td_count);
   cs_store32(b, td_count_reg, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(td_count));

   struct cs_index layer_count_index = cs_scratch_reg32(b, 5);
   cs_move32_to(b, layer_count_index, layer_count);
   cs_store32(b, layer_count_index, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(layer_count));

   cs_flush_stores(b);
}

static uint32_t
pack_32_2x16(uint16_t lo, uint16_t hi)
{
   return (((uint32_t)hi) << 16) | (uint32_t)lo;
}

#if PAN_ARCH >= 14
static void
cs_emit_static_fragment_state(struct cs_builder *b,
                              struct panvk_cmd_buffer *cmdbuf)
{
   /* Emit the static fragment staging registers. These don't change per-layer. */

   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_layout *fb = &render->fb.layout;

   const uint8_t sample_count = render->fb.layout.sample_count;

   const struct pan_fb_bbox fb_area_px =
      pan_fb_bbox_from_xywh(0, 0, fb->width_px, fb->height_px);
   const struct pan_fb_bbox bbox_px =
      pan_fb_bbox_clamp(fb->tiling_area_px, fb_area_px);

   assert(pan_fb_bbox_is_valid(fb->tiling_area_px));

   struct mali_fragment_bounding_box_packed bbox;
   pan_pack(&bbox, FRAGMENT_BOUNDING_BOX, cfg) {
      cfg.bound_min_x = bbox_px.min_x;
      cfg.bound_min_y = bbox_px.min_y;
      cfg.bound_max_x = bbox_px.max_x;
      cfg.bound_max_y = bbox_px.max_y;
   }

   struct mali_frame_size_packed frame_size;
   pan_pack(&frame_size, FRAME_SIZE, cfg) {
      cfg.width = fb->width_px;
      cfg.height = fb->height_px;
   }

   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                bbox.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                bbox.opaque[1]);
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, FRAME_SIZE), frame_size.opaque[0]);
   cs_move64_to(
      b, cs_sr_reg64(b, FRAGMENT, SAMPLE_POSITION_ARRAY_POINTER),
      dev->sample_positions->addr.dev +
         pan_sample_positions_offset(pan_sample_pattern(sample_count)));

   /* Flags 1 */
   struct mali_fragment_flags_1_packed flags1;
   pan_pack(&flags1, FRAGMENT_FLAGS_1, cfg) {
      cfg.sample_count = fb->sample_count;
      cfg.sample_pattern = pan_sample_pattern(fb->sample_count);
      cfg.effective_tile_size = fb->tile_size_px;
      cfg.point_sprite_coord_origin_max_y = false;
      cfg.first_provoking_vertex = get_first_provoking_vertex(cmdbuf);

      assert(fb->rt_count > 0);
      cfg.render_target_count = fb->rt_count;
      cfg.color_buffer_allocation = fb->tile_rt_alloc_B;
   }
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, FLAGS_1), flags1.opaque[0]);

   /* If we don't know what provoking vertex mode the application wants yet,
    * leave space to patch it later */
   if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
      cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
      {
         /* provoking_vertex flag is bit 14 of Fragment Flags 1. */
         cs_add_imm32(b, cs_sr_reg32(b, FRAGMENT, FLAGS_1),
                      cs_sr_reg32(b, FRAGMENT, FLAGS_1), -(1 << 14));
      }
   }

   /* Leave the remaining RUN_FRAGMENT2 staging registers as zero. */
}
#endif /* PAN_ARCH >= 14 */

static VkResult
issue_fragment_jobs(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_FRAGMENT].tracing;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   bool has_oq_chain =
      cmdbuf->state.gfx.render.oq.chain != 0 ||
      (cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT);

   panvk_per_arch(cmd_track_frag_writes)(cmdbuf);
   if (inherits_render_ctx(cmdbuf))
      cmdbuf->state.gfx.frag_written.overflow = true;

   /* Now initialize the fragment bits. */
   cs_update_frag_ctx(b) {
#if PAN_ARCH >= 14
      cs_emit_static_fragment_state(b, cmdbuf);
#else
      const struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;
      cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                   pack_32_2x16(fb->tiling_area_px.min_x,
                                fb->tiling_area_px.min_y));
      cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                   pack_32_2x16(fb->tiling_area_px.max_x,
                                fb->tiling_area_px.max_y));
#endif
   }

   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;

   /* The only bit we patch in FBDs is the tiler pointer. If tiler is not
    * involved (clear job) or if the update can happen in place (not
    * simultaneous use of the command buffer), we can avoid the
    * copy. */
   bool needs_tiling =
      cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf);

   /* If the command buffer can run in parallel on different queues, we need
    * to make sure each instance has its own descriptors, unless tiling is
    * not needed (AKA RUN_FRAGMENT used for clears), because then the FBD
    * descriptors are constant (no need to patch them at runtime). */
   bool free_render_descs = simul_use && needs_tiling;
   const bool has_zs_ext = render_needs_zs_crc_ext(cmdbuf);
   const uint32_t rt_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
   const uint32_t fbd_sz = get_fbd_size(has_zs_ext, rt_count);
   const uint32_t fbd_tag = get_fbd_tag(has_zs_ext, rt_count);
   uint32_t td_count = 0;
   if (needs_tiling) {
      td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                              MAX_LAYERS_PER_TILER_DESC);
   }

   struct cs_index addr_reg = cs_scratch_reg64(b, 0);
   struct cs_index length_reg = cs_scratch_reg32(b, 2);
   if (!cmdbuf_skips_gpu_heap_ops(cmdbuf)) {
      /* Update the Tiler OOM context */
      setup_tiler_oom_ctx(cmdbuf, fbd_tag);

      /* Enable the oom handler before waiting for the vertex/tiler work.
       * At this point, the tiler oom context has been set up with the correct
       * state for this renderpass, so it's safe to enable. */
      uint32_t handler_idx = get_tiler_oom_handler_idx(has_zs_ext, rt_count);
      uint64_t handler_addr = dev->tiler_oom.handlers_bo->addr.dev +
                              handler_idx * dev->tiler_oom.handler_stride;
      cs_move64_to(b, addr_reg, handler_addr);
      cs_move32_to(b, length_reg, dev->tiler_oom.handler_stride);
      cs_set_exception_handler(b, MALI_CS_EXCEPTION_TYPE_TILER_OOM, addr_reg,
                               length_reg);
   }

   /* Wait for the tiling to be done before submitting the fragment job. */
   wait_finish_tiling(cmdbuf);

   /* Disable the oom handler once the vertex/tiler work has finished.
    * We need to disable the handler at this point as the vertex/tiler subqueue
    * might continue on to the next renderpass and hit an out-of-memory
    * exception prior to the fragment subqueue setting up the tiler oom context
    * for the next renderpass.
    * By disabling the handler here, any exception will be left pending until a
    * new hander is registered, at which point the correct state has been set
    * up. */
   if (!cmdbuf_skips_gpu_heap_ops(cmdbuf)) {
      cs_move64_to(b, addr_reg, 0);
      cs_move32_to(b, length_reg, 0);
      cs_set_exception_handler(b, MALI_CS_EXCEPTION_TYPE_TILER_OOM, addr_reg,
                               length_reg);
   }

   /* Applications tend to forget to describe subpass dependencies, especially
    * when it comes to write -> read dependencies on attachments. The
    * proprietary driver forces "others" invalidation as a workaround, and this
    * invalidation even became implicit (done as part of the RUN_FRAGMENT) on
    * v13+. We don't do that in panvk, but we provide a debug flag to help
    * identify those issues. */
   if (PANVK_DEBUG(IMPLICIT_OTHERS_INV)) {
      cs_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE, length_reg,
                      cs_defer(0x0, SB_ID(IMM_FLUSH)));
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
   }

   struct cs_index fbd_pointer = cs_sr_reg64(b, FRAGMENT, FBD_POINTER);

   if (cmdbuf->state.gfx.render.layer_count <= 1) {
#if PAN_ARCH >= 14
      cs_update_frag_ctx(b)
         cs_emit_layer_fragment_state(b, fbd_pointer);
      cs_trace_run_fragment2(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                             false, MALI_TILE_RENDER_ORDER_Z_ORDER);
#else
      cs_trace_run_fragment(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                            false, MALI_TILE_RENDER_ORDER_Z_ORDER);
#endif
   } else {
      struct cs_index run_fragment_regs = cs_scratch_reg_tuple(b, 0, 4);
      struct cs_index remaining_layers = cs_scratch_reg32(b, 4);

      cs_move32_to(b, remaining_layers, calc_enabled_layer_count(cmdbuf));
      cs_while(b, MALI_CS_CONDITION_GREATER, remaining_layers) {
         cs_add_imm32(b, remaining_layers, remaining_layers, -1);

#if PAN_ARCH >= 14
         cs_update_frag_ctx(b)
            cs_emit_layer_fragment_state(b, fbd_pointer);
         cs_trace_run_fragment2(b, tracing_ctx, run_fragment_regs, false,
                                MALI_TILE_RENDER_ORDER_Z_ORDER);
#else
         cs_trace_run_fragment(b, tracing_ctx, run_fragment_regs, false,
                               MALI_TILE_RENDER_ORDER_Z_ORDER);
#endif

         cs_update_frag_ctx(b)
            cs_add_imm64(b, fbd_pointer, fbd_pointer, fbd_sz);
      }
   }

#if PAN_ARCH == 10
   /* CRC becomes valid only after full-frame fragment completion without IR. */
   mark_crc_valid_after_fragment(b, cmdbuf);
#endif

   struct cs_index sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index sb_update_scratch_regs = cs_scratch_reg_tuple(b, 2, 2);
   struct cs_index add_val = cs_scratch_reg64(b, 4);
   struct cs_index add_val_lo = cs_scratch_reg32(b, 4);
   struct cs_index ringbuf_sync_addr = cs_scratch_reg64(b, 6);
   struct cs_index release_sz = cs_scratch_reg32(b, 8);

   struct cs_index completed = cs_scratch_reg_tuple(b, 10, 4);
   struct cs_index completed_top = cs_scratch_reg64(b, 10);
   struct cs_index completed_bottom = cs_scratch_reg64(b, 12);
   struct cs_index cur_tiler = cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR);
   struct cs_index tiler_count = cs_reg32(b, 60);
   struct cs_index oq_chain = cs_scratch_reg64(b, 10);
   struct cs_index oq_chain_lo = cs_scratch_reg32(b, 10);
   struct cs_index oq_syncobj = cs_scratch_reg64(b, 12);

   cs_move64_to(b, add_val, 1);

   if (free_render_descs) {
      cs_move32_to(b, release_sz, calc_render_descs_size(cmdbuf));
      cs_load64_to(b, ringbuf_sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.desc_ringbuf.syncobj));
   }

   cs_move32_to(b, tiler_count, td_count);

   cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                offsetof(struct panvk_cs_subqueue_context, syncobjs));
   cs_add_imm64(b, sync_addr, sync_addr,
                PANVK_SUBQUEUE_FRAGMENT * sizeof(struct panvk_cs_sync64));

   cs_iter_sb_update(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, sb_update_scratch_regs,
                     sb_upd_ctx) {
      /* We wait on the current iter, but we signal the next one, so that
       * the next FINISH_FRAGMENT can't start until this one is done (required
       * to guarantee that used heap chunks won't be released prematurely).
       * No need to wait for sb_upd_ctx.next_sb, this is taken care of in
       * the cs_iter_sb_update() preamble.
       */
#if PAN_ARCH >= 11
      const struct cs_async_op async = cs_defer_indirect();

      cs_set_state(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                   sb_upd_ctx.regs.next_sb);
#else
      struct cs_async_op async =
         cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ITER(sb_upd_ctx.next_sb));
#endif

      if (cmdbuf_emits_gpu_finish_fragment(cmdbuf) && td_count == 1) {
         cs_load_to(b, completed, cur_tiler, BITFIELD_MASK(4), 40);
         cs_finish_fragment(b, true, completed_top, completed_bottom, async);
      } else if (cmdbuf_emits_gpu_finish_fragment(cmdbuf) && td_count > 1) {
         cs_while(b, MALI_CS_CONDITION_GREATER, tiler_count) {
            cs_load_to(b, completed, cur_tiler, BITFIELD_MASK(4), 40);
            cs_finish_fragment(b, false, completed_top, completed_bottom,
                               async);
            cs_update_frag_ctx(b)
               cs_add_imm64(b, cur_tiler, cur_tiler, pan_size(TILER_CONTEXT));
            cs_add_imm32(b, tiler_count, tiler_count, -1);
         }
         cs_frag_end(b, async);
      }

#if PAN_ARCH >= 11
      cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                         SB_ID(DEFERRED_SYNC));
#else
      async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_SYNC));
#endif

      if (free_render_descs) {
         cs_sync32_add(b, true, panvk_cs_signal_scope(cmdbuf), release_sz,
                       ringbuf_sync_addr, async);
      }

      if (has_oq_chain) {
         struct cs_index flush_id = oq_chain_lo;
         cs_move32_to(b, flush_id, 0);

#if PAN_ARCH >= 11
         /* FLUSH_CACHE2 is part of the deferred group so we need to
          * temporarily set DEFERRED_FLUSH here to use the right scoreboard in
          * indirect mode */
         cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                            SB_ID(DEFERRED_FLUSH));
#else
         async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_FLUSH));
#endif
         cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                         MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id, async);
#if PAN_ARCH >= 11
         cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                            SB_ID(DEFERRED_SYNC));
#else
         async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_SYNC));
#endif

         cs_load64_to(b, oq_chain, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context, render.oq_chain));

         /* For WAR dependency on subqueue_context.render.oq_chain. */
         cs_flush_loads(b);

         /* We use oq_syncobj as a placeholder to reset the oq_chain. */
         cs_move64_to(b, oq_syncobj, 0);
         cs_store64(b, oq_syncobj, cs_subqueue_ctx_reg(b),
                    offsetof(struct panvk_cs_subqueue_context, render.oq_chain));
         cs_flush_stores(b);

         cs_single_link_list_for_each_from(b, oq_chain,
                                           struct panvk_cs_occlusion_query, node) {
            cs_load64_to(b, oq_syncobj, oq_chain,
                         offsetof(struct panvk_cs_occlusion_query, syncobj));
            cs_sync32_set(b, true, panvk_cs_signal_scope(cmdbuf), add_val_lo,
                          oq_syncobj,
                          cs_defer(SB_MASK(DEFERRED_FLUSH), SB_ID(DEFERRED_SYNC)));
         }
      }

      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr, async);
   }

   /* Update the ring buffer position. */
   if (free_render_descs) {
      cs_render_desc_ringbuf_move_ptr(b, calc_render_descs_size(cmdbuf),
                                      !tracing_ctx->enabled);
   }

   /* Update the frag seqno. */
   ++cmdbuf->state.cs[PANVK_SUBQUEUE_FRAGMENT].relative_sync_point;


   return VK_SUCCESS;
}

static void
handle_deferred_queries(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   for (uint32_t sq = 0; sq < PANVK_SUBQUEUE_COUNT; ++sq) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, sq);
      struct cs_index current = cs_scratch_reg64(b, 0);
      struct cs_index reports = cs_scratch_reg64(b, 2);
      struct cs_index next = cs_scratch_reg64(b, 4);
      int offset = sizeof(uint64_t) * sq;

      cs_load64_to(
         b, current, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.ts_chain.head));

      cs_while(b, MALI_CS_CONDITION_NEQUAL, current) {

         cs_load64_to(b, reports, current,
                      offsetof(struct panvk_cs_timestamp_query, reports));

         cs_if(b, MALI_CS_CONDITION_NEQUAL, reports)
            cs_store_state(b, reports, offset, MALI_CS_STATE_TIMESTAMP,
                           cs_defer(dev->csf.sb.all_iters_mask, SB_ID(LS)));

         cs_load64_to(b, next, current,
                      offsetof(struct panvk_cs_timestamp_query, node.next));

         if (sq == PANVK_QUERY_TS_INFO_SUBQUEUE) {
            /* WAR on panvk_cs_timestamp_query::next. */
            cs_flush_loads(b);
            struct cs_index tmp = cs_scratch_reg64(b, 6);
            cs_move64_to(b, tmp, 0);
            cs_store64(b, tmp, current,
                       offsetof(struct panvk_cs_timestamp_query, node.next));

            cs_single_link_list_add_tail(
               b, cs_subqueue_ctx_reg(b),
               offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain),
               current, offsetof(struct panvk_cs_timestamp_query, node),
               cs_scratch_reg_tuple(b, 10, 4));
         }

         cs_add_imm64(b, current, next, 0);
      }

      cs_move64_to(b, current, 0);
      cs_store64(
         b, current, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.ts_chain.head));
      cs_flush_stores(b);
   }
}

void
panvk_per_arch(flush_deferred_clears_for_image)(struct panvk_cmd_buffer *cmdbuf,
                                                const struct vk_image *image)
{
   if (!cmdbuf->state.deferred_clear_count)
      return;

   struct panvk_deferred_clear to_flush[PANVK_MAX_DEFERRED_CLEARS];
   uint32_t flush_count = 0;
   uint32_t keep_count = 0;

   for (uint32_t i = 0; i < cmdbuf->state.deferred_clear_count; i++) {
      struct panvk_deferred_clear *dc = &cmdbuf->state.deferred_clears[i];
      if (!image || dc->image == image) {
         to_flush[flush_count++] = *dc;
      } else {
         if (keep_count != i)
            cmdbuf->state.deferred_clears[keep_count] = *dc;
         keep_count++;
      }
   }

   if (!flush_count)
      return;

   const bool saw_barrier = cmdbuf->state.deferred_clear_saw_barrier;
   cmdbuf->state.deferred_clear_count = keep_count;
   if (keep_count == 0)
      cmdbuf->state.deferred_clear_saw_barrier = false;

   const bool was_in_rendering = cmdbuf->state.in_rendering;
   cmdbuf->state.in_rendering = true;
   for (uint32_t i = 0; i < flush_count; i++) {
      VkRenderingInfo ri;
      panvk_deferred_clear_build_ri(&to_flush[i], &ri);
      panvk_per_arch(cmd_init_render_state)(cmdbuf, &ri);
      panvk_per_arch(cmd_select_tile_size)(cmdbuf);
      if (get_fb_descs(cmdbuf) == VK_SUCCESS) {
         flush_tiling(cmdbuf);
         issue_fragment_jobs(cmdbuf);
      }
      memset(&cmdbuf->state.gfx.render.fbds, 0,
             sizeof(cmdbuf->state.gfx.render.fbds));
      memset(&cmdbuf->state.gfx.render.oq, 0,
             sizeof(cmdbuf->state.gfx.render.oq));
      cmdbuf->state.gfx.render.tiler = 0;
      cmdbuf->state.gfx.render.flags = 0;
      cmdbuf->state.gfx.render.suspended = false;
   }
   cmdbuf->state.in_rendering = was_in_rendering;

   if (saw_barrier) {
      const VkMemoryBarrier2 mb = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
         .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT |
                          VK_ACCESS_2_MEMORY_WRITE_BIT,
      };
      const VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mb,
      };
      uint32_t saved_count = cmdbuf->state.deferred_clear_count;
      cmdbuf->state.deferred_clear_count = 0;
      panvk_per_arch(CmdPipelineBarrier2)(
         panvk_cmd_buffer_to_handle(cmdbuf), &dep);
      cmdbuf->state.deferred_clear_count = saved_count;
   }
}

void
panvk_per_arch(flush_deferred_rp_end)(struct panvk_cmd_buffer *cmdbuf)
{
   if (!cmdbuf->state.deferred_rp.active)
      return;

   const bool replay_barrier = cmdbuf->state.deferred_rp.has_pending_barrier;
   VkMemoryBarrier2 pending_mb = cmdbuf->state.deferred_rp.pending_barrier;

   cmdbuf->state.deferred_rp.active = false;
   cmdbuf->state.deferred_rp.mergeable = false;
   cmdbuf->state.deferred_rp.has_pending_barrier = false;
   cmdbuf->state.deferred_rp.pending_barrier = (VkMemoryBarrier2){0};

   if (cmdbuf->state.gfx.render.fbds.gpu || inherits_render_ctx(cmdbuf)) {
      if (panvk_diag_res())
         fprintf(stderr, "KBASE_DIAG_FLUSH_TILING\n");
      flush_tiling(cmdbuf);
      issue_fragment_jobs(cmdbuf);
   }

   memset(&cmdbuf->state.gfx.render.fbds, 0,
          sizeof(cmdbuf->state.gfx.render.fbds));
   memset(&cmdbuf->state.gfx.render.oq, 0, sizeof(cmdbuf->state.gfx.render.oq));
   cmdbuf->state.gfx.render.tiler = 0;
   cmdbuf->state.gfx.render.flags = 0;
   cmdbuf->state.gfx.render.suspended = false;

   struct panvk_instr_end_args instr_info = {
      .render = {
         .flags = 0,
         .fb = &cmdbuf->state.gfx.render.fb.layout,
      }};
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_FRAGMENT, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));

   if (replay_barrier) {
      pending_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
      pending_mb.pNext = NULL;
      const VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &pending_mb,
      };
      panvk_per_arch(CmdPipelineBarrier2)(
         panvk_cmd_buffer_to_handle(cmdbuf), &dep);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdEndRendering2KHR)(
   VkCommandBuffer commandBuffer,
   UNUSED const VkRenderingEndInfoKHR *pRenderingEndInfo)
{
   if (panvk_diag_res())
      fprintf(stderr, "KBASE_DIAG_END_RENDERING\n");
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   bool suspending = cmdbuf->state.gfx.render.flags & VK_RENDERING_SUSPENDING_BIT;
   VkResult result;

   uint32_t cand_count = cmdbuf->state.active_clear_candidate_count;
   struct panvk_deferred_clear candidates[2];
   if (cand_count > 0)
      memcpy(candidates, cmdbuf->state.active_clear_candidates,
             cand_count * sizeof(candidates[0]));
   cmdbuf->state.active_clear_candidate_count = 0;
   cmdbuf->state.in_rendering = false;

   if (cand_count > 0 && !suspending && !inherits_render_ctx(cmdbuf) &&
       !cmdbuf->state.gfx.render.fbds.gpu && !cmdbuf->state.gfx.render.tiler &&
       !cmdbuf->state.gfx.render.oq.last &&
       !cmdbuf->state.gfx.occlusion_query.syncobj &&
       !cmdbuf->state.contains_timestamp_queries &&
       cmdbuf->state.deferred_clear_count + cand_count <=
          PANVK_MAX_DEFERRED_CLEARS) {
      for (uint32_t c = 0; c < cand_count; c++) {
         cmdbuf->state.deferred_clears[cmdbuf->state.deferred_clear_count++] =
            candidates[c];
      }
      memset(&cmdbuf->state.gfx.render.fbds, 0,
             sizeof(cmdbuf->state.gfx.render.fbds));
      memset(&cmdbuf->state.gfx.render.oq, 0,
             sizeof(cmdbuf->state.gfx.render.oq));
      cmdbuf->state.gfx.render.tiler = 0;
      cmdbuf->state.gfx.render.flags = 0;
      cmdbuf->state.gfx.render.suspended = false;
      return;
   }

   if (!suspending) {
      /* If no draw was performed, we should ensure sample count is valid and that we emit tile size */
      panvk_per_arch(cmd_select_tile_size)(cmdbuf);

      const struct pan_fb_load *fb_load = &cmdbuf->state.gfx.render.fb.load;
      bool clear = fb_load->z.in_bounds_load == PAN_FB_LOAD_CLEAR ||
                   fb_load->s.in_bounds_load == PAN_FB_LOAD_CLEAR;
      for (unsigned rt = 0; rt < PAN_MAX_RTS; rt++) {
         if (fb_load->rts[rt].in_bounds_load == PAN_FB_LOAD_CLEAR)
            clear = true;
      }

      if (clear && !inherits_render_ctx(cmdbuf)) {
         bool needs_crc_tiler =
            (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
            render_needs_crc_patch(cmdbuf);
         result =
            needs_crc_tiler ? get_render_ctx(cmdbuf) : get_fb_descs(cmdbuf);

         if (result != VK_SUCCESS)
            return;
      }

      /* Flush the last occlusion query before ending the render pass if
       * this query has ended while we were inside the render pass. */
      if (cmdbuf->state.gfx.render.oq.last !=
          cmdbuf->state.gfx.occlusion_query.syncobj) {
         result = wrap_prev_oq(cmdbuf);
         if (result != VK_SUCCESS)
            return;
      }

      if (cmdbuf->state.gfx.render.fbds.gpu || inherits_render_ctx(cmdbuf)) {
         if (cmdbuf->state.deferred_rp.mergeable &&
             !inherits_render_ctx(cmdbuf) &&
             cmdbuf->state.gfx.render.fbds.gpu &&
             cmdbuf->state.gfx.render.tiler &&
             !cmdbuf->state.gfx.render.oq.last &&
             !cmdbuf->state.gfx.occlusion_query.syncobj &&
             !cmdbuf->state.contains_timestamp_queries &&
             !(cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT) &&
             cmdbuf->state.deferred_clear_count == 0) {
            cmdbuf->state.deferred_rp.active = true;
            return;
         }
         if (panvk_diag_res())
            fprintf(stderr, "KBASE_DIAG_FLUSH_TILING\n");
         flush_tiling(cmdbuf);
         issue_fragment_jobs(cmdbuf);

         if (cmdbuf->state.contains_timestamp_queries ||
             (cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT))
            handle_deferred_queries(cmdbuf);
      }
   } else if (!inherits_render_ctx(cmdbuf)) {
      /* If we're suspending the render pass and we didn't inherit the render
       * context, we need to emit it now, so it's available when the render pass
       * is resumed. */
      VkResult result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   cmdbuf->state.deferred_rp.mergeable = false;

   memset(&cmdbuf->state.gfx.render.fbds, 0,
          sizeof(cmdbuf->state.gfx.render.fbds));
   memset(&cmdbuf->state.gfx.render.oq, 0, sizeof(cmdbuf->state.gfx.render.oq));
   cmdbuf->state.gfx.render.tiler = 0;

   /* If we're finished with this render pass, make sure we reset the flags
    * so any barrier encountered after EndRendering() doesn't try to flush
    * draws. */
   cmdbuf->state.gfx.render.flags = 0;
   cmdbuf->state.gfx.render.suspended = suspending;

   /* If we're not suspending, we need to resolve attachments. */
   if (!suspending)
      panvk_per_arch(cmd_meta_resolve_attachments)(cmdbuf);

   struct panvk_instr_end_args instr_info = {
      .render = {
         .flags = cmdbuf->state.gfx.render.flags,
         .fb = &cmdbuf->state.gfx.render.fb.layout,
      }};
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_FRAGMENT, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
}

static void
emit_scissor_box(struct panvk_cmd_buffer *cmdbuf, struct vk_meta_rect rect)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct mali_scissor_packed scissor;
   pan_pack(&scissor, SCISSOR, cfg) {
      cfg.scissor_minimum_x = CLAMP(rect.x0, 0, UINT16_MAX);
      cfg.scissor_minimum_y = CLAMP(rect.y0, 0, UINT16_MAX);
      cfg.scissor_maximum_x = CLAMP(rect.x1 - 1, 0, UINT16_MAX);
      cfg.scissor_maximum_y = CLAMP(rect.y1 - 1, 0, UINT16_MAX);
   }

   cs_update_vt_ctx(b) {
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   scissor.opaque[0] | ((uint64_t)scissor.opaque[1] << 32));
   }
}

static void
panvk_per_arch(cmd_draw_fullscreen)(struct vk_command_buffer *cmd,
                                    struct vk_meta_device *meta,
                                    uint32_t rect_count,
                                    const struct vk_meta_rect *rects,
                                    uint32_t layer_count)
{
   VkResult result;
   uint64_t bds_gpu, zsd_gpu;
   struct panvk_dcd_flags dcd_flags;
   float z = rects[0].z;
   struct panvk_draw_info draw = {0};
   struct panvk_cmd_buffer *cmdbuf =
      container_of(cmd, struct panvk_cmd_buffer, vk);
   cmdbuf->state.gfx.fs.stats_active = false;
   cmdbuf->state.gfx.fs.required =
      fs_required(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state);
   struct vk_rasterization_state rs = cmdbuf->vk.dynamic_graphics_state.rs;
   const struct panvk_shader_variant *vs =
      panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
   const struct panvk_shader_variant *fs = get_fs_variant(cmdbuf);
   const bool depth_write_enable =
      cmdbuf->vk.dynamic_graphics_state.ds.depth.write_enable;
   const bool fixed_func_depth_write =
      depth_write_enable && !(fs && fs->info.fs.writes_depth);
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   set_provoking_vertex_mode(cmdbuf, U_TRISTATE_UNSET);
   result = update_tls(cmdbuf);
   if (result != VK_SUCCESS)
      return;

   if (!inherits_render_ctx(cmdbuf)) {
      result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   struct panvk_descriptor_state *desc_state = &cmdbuf->state.gfx.desc_state;
   desc_state->push_set.consumed = true;

   result = prepare_fs_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return;

   result = build_blend(cmdbuf, fs, &bds_gpu);
   if (result != VK_SUCCESS)
      return;

   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, &draw, fs);

   result = prepare_push_uniforms(cmdbuf, &draw, vs, fs);
   if (result != VK_SUCCESS)
      return;

   prepare_fs(cmdbuf, fs);

   build_dcd_flags(cmdbuf, fs, &dcd_flags);

   if (fixed_func_depth_write) {
      rs.depth_clamp_enable = true;
      rs.depth_clip_enable = VK_MESA_DEPTH_CLIP_ENABLE_FALSE;
      rs.depth_bias.enable = rects[0].z != 0.0f;
      rs.depth_bias.constant_factor = INFINITY;
      rs.depth_bias.slope_factor = 0.0f;
      rs.depth_bias.clamp = rects[0].z;
   }

   result = build_zsd(cmdbuf, dcd_flags.earlyzs, &rs, &zsd_gpu, NULL);
   if (result != VK_SUCCESS)
      return;

   for (uint32_t i = 0; i < rect_count; i++) {
      struct vk_meta_rect rect = rects[i];
      if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0)
         continue;

      struct pan_ptr dcd = panvk_cmd_alloc_desc(cmdbuf, DRAW);
      if (!dcd.gpu)
         return;

      if (fixed_func_depth_write && z != rect.z) {
         z = rect.z;
         rs.depth_bias.enable = rect.z != 0.0f;
         rs.depth_bias.clamp = rect.z;
         result = build_zsd(cmdbuf, dcd_flags.earlyzs, &rs, &zsd_gpu, NULL);
         if (result != VK_SUCCESS)
            return;
      }

      pan_cast_and_pack(dcd.cpu, DRAW, cfg) {
         cfg.blend = bds_gpu;
         cfg.blend_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
         cfg.depth_stencil = zsd_gpu;
#if PAN_ARCH >= 12
         if (fs) {
            cfg.fragment_resources = cmdbuf->state.gfx.fs.desc.res_table;
            cfg.fragment_shader = panvk_priv_mem_dev_addr(fs->spd);
            cfg.thread_storage = cmdbuf->state.gfx.tsd;
            cfg.fragment_fau.pointer = cmdbuf->state.gfx.fs.push_uniforms;
            cfg.fragment_fau.count = fs->fau.total_count;
         }
#else
         cfg.minimum_z = fixed_func_depth_write ? rect.z : 0.0f;
         cfg.maximum_z = fixed_func_depth_write ? rect.z : 1.0f;
         if (fs) {
            cfg.shader.resources = cmdbuf->state.gfx.fs.desc.res_table;
            cfg.shader.shader = panvk_priv_mem_dev_addr(fs->spd);
            cfg.shader.thread_storage = cmdbuf->state.gfx.tsd;
            cfg.shader.fau = cmdbuf->state.gfx.fs.push_uniforms;
            cfg.shader.fau_count = fs->fau.total_count;
         }
#endif
      };

      struct mali_draw_packed *packed_dcd = dcd.cpu;
      packed_dcd->opaque[0] = dcd_flags.flags_0.opaque[0];
      packed_dcd->opaque[1] = dcd_flags.flags_1.opaque[0];
      packed_dcd->opaque[5] = dcd_flags.flags_2.opaque[0];

      panvk_cond_render(cmdbuf, b) {
         emit_scissor_box(cmdbuf, rect);
         cmd_run_fullscreen(cmdbuf, dcd.gpu, false, rect.layer, layer_count);
      }
   }
}

void
panvk_per_arch(cmd_draw_rects)(struct vk_command_buffer *cmd,
                               struct vk_meta_device *meta, uint32_t rect_count,
                               const struct vk_meta_rect *rects)
{
   if (rect_count == 0)
      return;
   panvk_per_arch(cmd_draw_fullscreen)(cmd, meta, rect_count, rects, 1);
}

void
panvk_per_arch(cmd_draw_volume)(struct vk_command_buffer *cmd,
                                struct vk_meta_device *meta,
                                const struct vk_meta_rect *rect,
                                uint32_t layer_count)
{
   if (layer_count == 0)
      return;
   panvk_per_arch(cmd_draw_fullscreen)(cmd, meta, 1, rect, layer_count);
}
