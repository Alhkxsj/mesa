#include <stdio.h>
/*
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2019-2026 Google LLC
 *
 * Also derived from anv_pipeline.c which is
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

/* [termux-bionic] clang treats _Alignof(expression) as a GNU extension and
 * Mesa's warning set escalates it to an error on this toolchain. The construct
 * is intentional upstream; keep it, silence the diagnostic locally. */
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wgnu-alignof-expression"
#endif

#include "genxml/gen_macros.h"

#include "panvk_cmd_buffer.h"
#include "panvk_descriptor_set_layout.h"
#include "panvk_device.h"
#include "panvk_instance.h"
#include "panvk_mempool.h"
#include "panvk_nir.h"
#include "panvk_perf_knobs.h"
#ifdef PANVK_HAS_RT
#include "panvk_nir_ray_tracing.h"
#endif
#include "panvk_physical_device.h"
#include "panvk_sampler.h"
#include "panvk_shader.h"

#include "spirv/nir_spirv.h"
#include "util/memstream.h"
#include "util/mesa-blake3.h"
#include "util/shader_stats.h"
#include "util/u_dynarray.h"
#include "util/u_hexdump.h"
#include "util/u_memory.h"
#include "nir_builder.h"
#include "nir_conversion_builder.h"
#include "nir_deref.h"
#include "nir_serialize.h"
#include "nir_xfb_info.h"

#include "shader_enums.h"
#include "vk_graphics_state.h"
#include "vk_internal_exts.h"
#include "vk_nir_convert_ycbcr.h"
#include "vk_shader_module.h"
#include "vk_ycbcr_conversion.h"

#include "compiler/bifrost/bifrost_nir.h"
#include "compiler/bifrost/bifrost_compile.h"
#include "compiler/pan_compiler.h"
#include "compiler/pan_nir.h"
#if PAN_ARCH >= 10
#include "libpan/tess_helper.h"
#include "poly/geometry.h"
#endif
#include "pan_shader.h"

#include "vk_log.h"
#include "vk_pipeline.h"
#include "vk_pipeline_layout.h"
#include "vk_shader.h"
#include "vk_util.h"

#define FAU_WORD_COUNT 64

#if PAN_ARCH >= 10
struct panvk_fs_lazy_state {
   struct pan_compile_inputs inputs;
   struct pan_varying_layout varying_layout;
   bool has_varying_layout;
   VkShaderCreateFlagsEXT shader_flags;
   uint32_t view_mask;
   bool has_ial;
   struct vk_input_attachment_location_state ial;
   bool needs_stats_in_db;
   bool has_clip_demote;
   uint32_t hw_input_attachment_read;
   uint32_t hw_tile_image_color_read;
   bool hw_tile_image_z_read;
   bool hw_tile_image_s_read;
   uint32_t nir_blob_size;
   void *nir_blob;
};
#endif

struct panvk_lower_sysvals_context {
   struct panvk_shader_variant *shader;
   const struct vk_graphics_pipeline_state *state;
};

static bool
panvk_lower_sysvals(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   const struct panvk_lower_sysvals_context *ctx = data;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   unsigned bit_size = intr->def.bit_size;
   nir_def *val = NULL;
   b->cursor = nir_before_instr(instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_base_workgroup_id:
      val = load_sysval(b, compute, bit_size, base);
      break;
   case nir_intrinsic_load_num_workgroups:
      val = load_sysval(b, compute, bit_size, num_work_groups);
      break;
   case nir_intrinsic_load_workgroup_size:
      val = load_sysval(b, compute, bit_size, local_group_size);
      break;
   case nir_intrinsic_load_viewport_scale:
      val = load_sysval(b, graphics, bit_size, viewport.scale);
      break;
   case nir_intrinsic_load_viewport_offset:
      val = load_sysval(b, graphics, bit_size, viewport.offset);
      break;
   case nir_intrinsic_load_first_vertex:
      val = load_sysval(b, graphics, bit_size, vs.first_vertex);
      break;
   case nir_intrinsic_load_base_instance:
      val = load_sysval(b, graphics, bit_size, vs.base_instance);
      break;
   case nir_intrinsic_load_noperspective_varyings_pan:
      /* TODO: use a VS epilog specialized on constant noperspective_varyings
       * with VK_EXT_graphics_pipeline_libraries and VK_EXT_shader_object */
      assert(b->shader->info.stage == MESA_SHADER_VERTEX);
      val = load_sysval(b, graphics, bit_size, vs.noperspective_varyings);
      break;

#if PAN_ARCH < 9
   case nir_intrinsic_load_raw_vertex_offset:
      val = load_sysval(b, graphics, bit_size, vs.raw_vertex_offset);
      break;
   case nir_intrinsic_load_layer_id:
      assert(b->shader->info.stage == MESA_SHADER_FRAGMENT);
      val = load_sysval(b, graphics, bit_size, layer_id);
      break;
   case nir_intrinsic_load_view_index:
      assert(b->shader->info.stage != MESA_SHADER_COMPUTE);
      if (ctx->state->mv->view_mask == 0)
         val = nir_imm_zero(b, 1, 32);
      else
         val = load_sysval(b, graphics, bit_size, layer_id);
      break;
#else
   case nir_intrinsic_load_view_index:
      if (ctx->state->mv->view_mask == 0) {
         val = nir_imm_zero(b, 1, 32);
         break;
      } else if (b->shader->info.stage == MESA_SHADER_VERTEX) {
         /* On v14+ we have real multiview and view_index comes from a preload
          * in the vertex stage.  On earlier generations, view_index in vertex
          * shaders gets lowered away by nir_lower_multiview() so we should
          * never see it here.
          */
         assert(PAN_ARCH >= 14);
         return false;
      }

      /* For fragment shaders, it's the same as layer_id */
      assert(b->shader->info.stage == MESA_SHADER_FRAGMENT);
      FALLTHROUGH;

   case nir_intrinsic_load_layer_id:
      val = nir_load_frame_arg_pan(b);
      val = nir_extract_u8_imm(b, nir_u2u32(b, val), 0);
      break;
#endif

   case nir_intrinsic_load_draw_id:
      /* Multidraw is supported on v10. */
      if (PAN_ARCH >= 10)
         return false;

      /* TODO: We only implement single-draw direct and indirect draws, so this
       * is sufficient. We'll revisit this when we get around to implementing
       * multidraw. */
      assert(b->shader->info.stage == MESA_SHADER_VERTEX);
      val = nir_imm_int(b, 0);
      break;

   case nir_intrinsic_load_printf_buffer_address:
      val = load_sysval(b, common, bit_size, printf_buffer_address);
      break;

   case nir_intrinsic_load_blend_descriptor_pan: {
      uint32_t loc = nir_intrinsic_base(intr);
      val = load_sysval(b, graphics, bit_size, fs.blend_descs[loc]);
      break;
   }

   case nir_intrinsic_load_input_attachment_target_pan: {
      const struct vk_input_attachment_location_state *ial =
         ctx->state ? ctx->state->ial : NULL;

      if (ial && nir_src_is_const(intr->src[0])) {
         uint32_t index = nir_src_as_uint(intr->src[0]);
         uint32_t depth_idx = ial->depth_att == MESA_VK_ATTACHMENT_NO_INDEX
                                 ? 0
                                 : ial->depth_att + 1;
         uint32_t stencil_idx = ial->stencil_att == MESA_VK_ATTACHMENT_NO_INDEX
                                   ? 0
                                   : ial->stencil_att + 1;
         uint32_t target = ~0;

         if (depth_idx == index || stencil_idx == index) {
            target = PANVK_ZS_ATTACHMENT;
         } else {
            for (unsigned i = 0; i < ial->color_attachment_count; i++) {
               if (ial->color_map[i] == MESA_VK_ATTACHMENT_UNUSED)
                  continue;

               if (ial->color_map[i] + 1 == index) {
                  target = PANVK_COLOR_ATTACHMENT(i);
                  break;
               }
            }
         }

         val = nir_imm_int(b, target);
      } else {
         nir_def *ia_info =
            load_sysval_entry(b, graphics, bit_size, iam, intr->src[0].ssa);

         val = nir_channel(b, ia_info, 0);
      }
      break;
   }

   case nir_intrinsic_load_input_attachment_conv_pan: {
      nir_def *ia_info =
         load_sysval_entry(b, graphics, bit_size, iam, intr->src[0].ssa);

      val = nir_channel(b, ia_info, 1);
      break;
   }

   case nir_intrinsic_load_ro_sink_address_poly:
      val = nir_imm_int64(b, PAN_SHADER_OOB_ADDRESS);
      break;

   default:
      return false;
   }

   assert(val->num_components == intr->def.num_components);

   b->cursor = nir_after_instr(instr);
   nir_def_rewrite_uses(&intr->def, val);
   return true;
}

#if PAN_ARCH < 9
static bool
lower_gl_pos_layer_writes(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   if (intr->intrinsic != nir_intrinsic_copy_deref)
      return false;

   nir_variable *dst_var = nir_intrinsic_get_var(intr, 0);
   nir_variable *src_var = nir_intrinsic_get_var(intr, 1);

   if (!dst_var || dst_var->data.mode != nir_var_shader_out || !src_var ||
       src_var->data.mode != nir_var_shader_temp)
      return false;

   if (dst_var->data.location == VARYING_SLOT_LAYER) {
      /* We don't really write the layer, we just make sure primitives are
       * discarded if gl_Layer doesn't match the layer passed to the draw.
       */
      b->cursor = nir_instr_remove(instr);
      return true;
   }

   if (dst_var->data.location == VARYING_SLOT_POS) {
      nir_variable *temp_layer_var = data;
      nir_variable *temp_pos_var = src_var;

      b->cursor = nir_before_instr(instr);
      nir_def *layer = nir_load_var(b, temp_layer_var);
      nir_def *pos = nir_load_var(b, temp_pos_var);
      nir_def *inf_pos = nir_imm_vec4(b, INFINITY, INFINITY, INFINITY, 1.0f);
      nir_def *ref_layer = load_sysval(b, graphics, 32, layer_id);

      nir_store_var(b, temp_pos_var,
                    nir_bcsel(b, nir_ieq(b, layer, ref_layer), pos, inf_pos),
                    0xf);
      return true;
   }

   return false;
}

static bool
lower_layer_writes(nir_shader *nir)
{
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      return false;

   nir_variable *temp_layer_var = NULL;
   bool has_layer_var = false;

   nir_foreach_variable_with_modes(var, nir,
                                   nir_var_shader_out | nir_var_shader_temp) {
      if (var->data.mode == nir_var_shader_out &&
          var->data.location == VARYING_SLOT_LAYER)
         has_layer_var = true;

      if (var->data.mode == nir_var_shader_temp &&
          var->data.location == VARYING_SLOT_LAYER)
         temp_layer_var = var;
   }

   if (!has_layer_var)
      return false;

   assert(temp_layer_var);

   return nir_shader_instructions_pass(nir, lower_gl_pos_layer_writes,
                                       nir_metadata_control_flow,
                                       temp_layer_var);
}
#endif

#if PAN_ARCH >= 10
static bool
mark_all_access_non_uniform(nir_builder *b, nir_instr *instr, void *data)
{
   switch (instr->type) {
   case nir_instr_type_tex: {
      nir_tex_instr *tex = nir_instr_as_tex(instr);

      for (unsigned i = 0; i < tex->num_srcs; i++) {
         switch (tex->src[i].src_type) {
         case nir_tex_src_texture_offset:
         case nir_tex_src_texture_handle:
            tex->texture_non_uniform = true;
            break;

         case nir_tex_src_sampler_offset:
         case nir_tex_src_sampler_handle:
            tex->sampler_non_uniform = true;
            break;

         default:
            break;
         }
      }

      return true;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);

      switch (intrin->intrinsic) {
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_load_ssbo:
      case nir_intrinsic_store_ssbo:
      case nir_intrinsic_ssbo_atomic:
      case nir_intrinsic_ssbo_atomic_swap:
      case nir_intrinsic_image_load:
      case nir_intrinsic_image_sparse_load:
      case nir_intrinsic_image_store:
      case nir_intrinsic_image_atomic:
      case nir_intrinsic_image_atomic_swap:
      case nir_intrinsic_image_size:
      case nir_intrinsic_image_samples:
      case nir_intrinsic_image_deref_load:
      case nir_intrinsic_image_deref_sparse_load:
      case nir_intrinsic_image_deref_store:
      case nir_intrinsic_image_deref_atomic:
      case nir_intrinsic_image_deref_atomic_swap:
      case nir_intrinsic_image_deref_levels:
      case nir_intrinsic_image_deref_size:
      case nir_intrinsic_image_deref_samples:
      case nir_intrinsic_image_deref_samples_identical:
         nir_intrinsic_set_access(
            intrin, nir_intrinsic_access(intrin) | ACCESS_NON_UNIFORM);
         return true;
      default:
         return false;
      }
   }
   default:
      return false;
   }
}
#endif

static void
shared_type_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   assert(glsl_type_is_vector_or_scalar(type));

   uint32_t comp_size =
      glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   unsigned length = glsl_get_vector_elements(type);
   *size = comp_size * length, *align = comp_size * (length == 3 ? 4 : length);
}

static inline nir_address_format
panvk_buffer_ubo_addr_format(VkPipelineRobustnessBufferBehaviorEXT robustness)
{
   switch (robustness) {
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2_EXT:
      return PAN_ARCH < 9 ? nir_address_format_32bit_index_offset
                           : nir_address_format_vec2_index_32bit_offset;
   default:
      UNREACHABLE("Invalid robust buffer access behavior");
   }
}

static inline nir_address_format
panvk_buffer_ssbo_addr_format(VkPipelineRobustnessBufferBehaviorEXT robustness)
{
   switch (robustness) {
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT:
      return PAN_ARCH < 9 ? nir_address_format_64bit_global_32bit_offset
                           : nir_address_format_vec2_index_32bit_offset;
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2_EXT:
      return PAN_ARCH < 9 ? nir_address_format_64bit_bounded_global
                           : nir_address_format_vec2_index_32bit_offset;
   default:
      UNREACHABLE("Invalid robust buffer access behavior");
   }
}

static const nir_shader_compiler_options *
panvk_get_nir_options(UNUSED struct vk_physical_device *vk_pdev,
                      mesa_shader_stage stage,
                      UNUSED const struct vk_pipeline_robustness_state *rs)
{
   return pan_get_nir_shader_compiler_options(PAN_ARCH, stage, false);
}

static struct spirv_to_nir_options
panvk_get_spirv_options(struct vk_physical_device *vk_pdev,
                        UNUSED mesa_shader_stage stage,
                        const struct vk_pipeline_robustness_state *rs)
{
   const struct panvk_instance *instance =
      to_panvk_instance(vk_pdev->instance);
   return (struct spirv_to_nir_options){
      .ubo_addr_format = panvk_buffer_ubo_addr_format(rs->uniform_buffers),
      .ssbo_addr_format = panvk_buffer_ssbo_addr_format(rs->storage_buffers),
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 16,
      .min_ssbo_alignment = 16,
      .debug_info = pan_want_debug_info(PAN_ARCH),
      .workarounds = {
         .lower_terminate_to_discard =
            instance->drirc.debug.lower_terminate_to_discard,
      },
   };
}

static void
panvk_preprocess_nir(struct vk_physical_device *vk_pdev,
                     nir_shader *nir,
                     UNUSED const struct vk_pipeline_robustness_state *rs)
{
   struct panvk_physical_device *pdev = to_panvk_physical_device(vk_pdev);

   /* Lower mediump temporary vars before NIR has the chance to screw it up
    * and delete the mediump information.  On the old back-end, this might be
    * a performance regression because of all the extra f2f it may insert but
    * Kraid is good enough at fusing float conversions into other ALU ops that
    * it doesn't really matter.
    */
   if (pan_use_kraid(PAN_ARCH, nir->info.stage, nir->info.internal)) {
      NIR_PASS(_, nir, nir_lower_mediump_vars,
               nir_var_shader_temp | nir_var_function_temp);
   }

   /* Ensure to regroup output variables at the same location */
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_opt_vectorize_io_vars, nir_var_shader_out);

   if (nir->info.stage != MESA_SHADER_TESS_CTRL)
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
               nir_shader_get_entrypoint(nir), nir_var_shader_out);

#if PAN_ARCH < 9
   /* This needs to be done just after the io_to_temporaries pass, because we
    * rely on out temporaries to collect the final layer_id value.
    */
   NIR_PASS(_, nir, lower_layer_writes);
#endif

   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);

   /* Move large constant tables into constant data before copy_prop_vars so
    * huge SPIR-V LUTs (and BC decoder tables) do not trigger quadratic deref
    * tracking through the optimization loop. Small tables remain for the
    * post-unroll pass in panvk_lower_nir().
    */
   NIR_PASS(_, nir, nir_opt_large_constants, NULL, 256);

   NIR_PASS(_, nir, nir_opt_copy_prop_vars);
   NIR_PASS(_, nir, nir_opt_combine_stores, nir_var_all);
   NIR_PASS(_, nir, nir_opt_loop);

   NIR_PASS(_, nir, nir_opt_barrier_modes);
   NIR_PASS(_, nir, nir_opt_acquire_release_barriers, SCOPE_DEVICE);

   /* Do texture lowering here. We need to lower texture stuff
    * now, before we call panvk_per_arch(nir_lower_descriptors)() because some
    * of the texture lowering generates nir_texop_txs which we handle as part
    * of descriptor lowering.
    *
    * TODO: We really should be doing this in common code, not duplicated in
    * panvk. In order to do that, we need to rework the panfrost compile
    * flow to look more like the Intel flow:
    *
    *  1. Compile SPIR-V to NIR and maybe do a tiny bit of lowering that needs
    *     to be done really early.
    *
    *  2. pan_preprocess_nir: Does common lowering and runs the optimization
    *     loop.  Nothing here should be API-specific.
    *
    *  3. Do additional lowering in panvk
    *
    *  4. pan_postprocess_nir: Does final lowering and runs the optimization
    *     loop again.  This can happen as part of the final compile.
    *
    * This would give us a better place to do panvk-specific lowering.
    */
   NIR_PASS(_, nir, nir_lower_system_values);

   nir_lower_compute_system_values_options options = {
      .has_base_workgroup_id = true,
      .shuffle_local_ids_for_quad_derivatives = true,
   };

   NIR_PASS(_, nir, nir_lower_compute_system_values, &options);

   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_lower_wpos_center);

   assert(pdev->kmod.dev->props.shader_present != 0);
   uint64_t core_max_id =
      util_last_bit64(pdev->kmod.dev->props.shader_present) - 1;
   NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_core_max_id_arm,
            core_max_id);

   pan_preprocess_nir(nir, PAN_ARCH);
}

static uint8_t
panvk_fs_valid_color_outputs(const struct vk_graphics_pipeline_state *state)
{
   if (!state || !state->rp ||
       !vk_render_pass_state_has_attachment_info(state->rp) || !state->cal ||
       BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_COLOR_ATTACHMENT_MAP) ||
       BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RP_ATTACHMENTS))
      return BITFIELD_MASK(8);

   uint8_t valid = 0;
   const uint32_t att_count = MIN2(state->rp->color_attachment_count, 8u);
   for (uint32_t a = 0; a < att_count; a++) {
      if (state->rp->color_attachment_formats[a] == VK_FORMAT_UNDEFINED)
         continue;
      const uint8_t loc = state->cal->color_map[a];
      if (loc < 8u)
         valid |= BITFIELD_BIT(loc);
   }

   /* Alpha-to-coverage reads location 0's alpha even if RT0 is unused. */
   if (!state->ms || state->ms->alpha_to_coverage_enable ||
       BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_MS_ALPHA_TO_COVERAGE_ENABLE))
      valid |= BITFIELD_BIT(0);

   return valid;
}

static bool
prune_fs_color_output_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                           void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   const uint8_t valid_mask = *(const uint8_t *)data;
   const nir_io_semantics io = nir_intrinsic_io_semantics(intr);
   if (io.location < FRAG_RESULT_DATA0 || io.location > FRAG_RESULT_DATA7)
      return false;

   if (!nir_src_is_const(intr->src[1]))
      return false;

   const unsigned rt =
      io.location - FRAG_RESULT_DATA0 + nir_src_as_uint(intr->src[1]);
   if (rt >= 8u || (valid_mask & BITFIELD_BIT(rt)))
      return false;

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
panvk_nir_prune_fs_color_outputs(nir_shader *nir, uint8_t valid_mask)
{
   if (valid_mask == BITFIELD_MASK(8))
      return false;

   bool progress = nir_shader_intrinsics_pass(
      nir, prune_fs_color_output_intr, nir_metadata_control_flow, &valid_mask);
   if (progress) {
      nir->info.outputs_written &=
         ~((uint64_t)(~valid_mask & BITFIELD_MASK(8)) << FRAG_RESULT_DATA0);
   }
   return progress;
}

static void
panvk_hash_state(struct vk_physical_device *device,
                 const struct vk_graphics_pipeline_state *state,
                 const struct vk_features *enabled_features,
                 VkShaderStageFlags stages, blake3_hash blake3_out)
{
   struct mesa_blake3 blake3_ctx;
   _mesa_blake3_init(&blake3_ctx);

   if (state != NULL) {
      /* This doesn't impact the shader compile but it does go in the
       * panvk_shader and gets [de]serialized along with the binary so
       * we need to hash it.
       */
      bool sample_shading_enable =
         state->ms && state->ms->sample_shading_enable;
      _mesa_blake3_update(&blake3_ctx, &sample_shading_enable,
                          sizeof(sample_shading_enable));

      _mesa_blake3_update(&blake3_ctx, &state->mv->view_mask,
                          sizeof(state->mv->view_mask));

      if (state->ial)
         _mesa_blake3_update(&blake3_ctx, state->ial, sizeof(*state->ial));

      if (stages & VK_SHADER_STAGE_FRAGMENT_BIT) {
         uint8_t valid_color_outputs = panvk_fs_valid_color_outputs(state);
         _mesa_blake3_update(&blake3_ctx, &valid_color_outputs,
                             sizeof(valid_color_outputs));
      }

#if PAN_ARCH >= 10
      bool needs_poly_pos =
         !state->rs || state->rs->polygon_mode != VK_POLYGON_MODE_FILL ||
         BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RS_POLYGON_MODE);
      _mesa_blake3_update(&blake3_ctx, &needs_poly_pos, sizeof(needs_poly_pos));
      uint32_t rast_stream =
         (!state->rs ||
          BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RS_RASTERIZATION_STREAM))
            ? UINT32_MAX
            : state->rs->rasterization_stream;
      _mesa_blake3_update(&blake3_ctx, &rast_stream, sizeof(rast_stream));
#endif
   }

   _mesa_blake3_final(&blake3_ctx, blake3_out);
}

#if PAN_ARCH >= 9
static bool
valhall_pack_buf_idx(nir_builder *b, nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
   unsigned index_src;

   switch (intrin->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      index_src = 0;
      break;

   case nir_intrinsic_store_ssbo:
      index_src = 1;
      break;

   default:
      return false;
   }

   nir_def *index = intrin->src[index_src].ssa;

   /* The descriptor lowering pass can add UBO loads, and those already have the
    * right index format. */
   if (index->num_components == 1)
      return false;

   b->cursor = nir_before_instr(&intrin->instr);

   /* The valhall backend expects nir_address_format_32bit_index_offset,
    * but address mode is nir_address_format_vec2_index_32bit_offset to allow
    * us to store the array size, set and index without losing information
    * while walking the descriptor deref chain (needed to do a bound check on
    * the array index when we reach the end of the chain).
    * Turn it back to nir_address_format_32bit_index_offset after IOs
    * have been lowered. */
   nir_def *packed_index =
      nir_iadd(b, nir_channel(b, index, 0), nir_channel(b, index, 1));
   nir_src_rewrite(&intrin->src[index_src], packed_index);
   return true;
}
#endif

static bool
is_robust_ssbo_intr(const nir_intrinsic_instr *intr, UNUSED const void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      return true;
   default:
      return false;
   }
}

static bool
valhall_lower_get_ssbo_size(struct nir_builder *b,
                            nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_get_ssbo_size)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *res_handle = nir_channel(b, intr->src[0].ssa, 0);
   nir_def *table_idx = nir_ushr_imm(b, res_handle, 24);
   nir_def *res_idx = nir_iand_imm(b, res_handle, BITFIELD_MASK(24));
   nir_def *res_table = nir_ior_imm(b, table_idx, pan_res_handle(62, 0));
   nir_def *buf_idx = nir_iadd(b, res_idx, nir_channel(b, intr->src[0].ssa, 1));
   nir_def *desc_offset = nir_imul_imm(b, buf_idx, PANVK_DESCRIPTOR_SIZE);
   nir_def *size = nir_load_ubo(
      b, 1, 32, res_table, nir_iadd_imm(b, desc_offset, 4), .range = ~0u,
      .align_mul = PANVK_DESCRIPTOR_SIZE, .align_offset = 4);

   nir_def_replace(&intr->def, size);
   return true;
}

static bool
valhall_lower_robust_store_ssbo(struct nir_builder *b,
                                nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_ssbo)
      return false;

   const VkPipelineRobustnessBufferBehaviorEXT *storage_buffers = data;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *value = intr->src[0].ssa;
   nir_def *index = intr->src[1].ssa;
   nir_def *offset = intr->src[2].ssa;

   nir_def *size = nir_get_ssbo_size(b, 32, index);
   nir_def *bound = size;

   if (*storage_buffers ==
       VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2_EXT) {
      unsigned bytes = value->num_components * value->bit_size / 8;
      nir_def *valid = nir_ult(b, nir_iadd_imm(b, offset, bytes - 1), size);

      bound = nir_bcsel(b, valid, size, nir_imm_int(b, 0));
   }

   nir_def *packed_index =
      nir_iadd(b, nir_channel(b, index, 0), nir_channel(b, index, 1));
   nir_def *base =
      nir_load_ssbo_address(b, 1, 64, packed_index, nir_imm_int(b, 0));

   nir_store_global_bounded(b, value, base, offset, bound,
                            .write_mask = nir_intrinsic_write_mask(intr),
                            .access = nir_intrinsic_access(intr),
                            .align_mul = nir_intrinsic_align_mul(intr),
                            .align_offset = nir_intrinsic_align_offset(intr));

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
collect_push_constant(struct nir_builder *b, nir_intrinsic_instr *intr,
                      void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_push_constant)
      return false;

   struct panvk_shader_variant *shader = data;
   uint32_t base = nir_intrinsic_base(intr);
   bool is_sysval = base >= SYSVALS_PUSH_CONST_BASE;
   uint32_t offset, size;

   if (is_sysval)
      base -= SYSVALS_PUSH_CONST_BASE;

   /* If the offset is dynamic, we need to flag [base:base+range] as used, to
    * allow global mem access. */
   if (!nir_src_is_const(intr->src[0])) {
      offset = base;
      size = nir_intrinsic_range(intr);

      /* Flag the push_uniforms sysval as needed if we have an indirect offset.
       */
      shader_use_sysval(shader, common, push_uniforms);
   } else {
      offset = base + nir_src_as_uint(intr->src[0]);
      size = (intr->def.bit_size / 8) * intr->def.num_components;
   }

   if (is_sysval)
      shader_use_sysval_range(shader, offset, size);
   else
      shader_use_push_const_range(shader, offset, size);

   return true;
}

static bool
move_push_constant(struct nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_push_constant)
      return false;

   struct panvk_shader_variant *shader = data;
   unsigned base = nir_intrinsic_base(intr);
   bool is_sysval = base >= SYSVALS_PUSH_CONST_BASE;

   if (is_sysval)
      base -= SYSVALS_PUSH_CONST_BASE;

   b->cursor = nir_before_instr(&intr->instr);

   if (nir_src_is_const(intr->src[0])) {
      unsigned offset = base + nir_src_as_uint(intr->src[0]);

      /* We place the sysvals first, and then comes the user push constants.
       * We do that so we always have the blend constants at offset 0 for
       * blend shaders. */
      if (is_sysval)
         offset = shader_remapped_sysval_offset(shader, offset);
      else
         offset = shader_remapped_push_const_offset(shader, offset);

      nir_src_rewrite(&intr->src[0], nir_imm_int(b, offset));

      /* We always set the range/base to zero, to make sure no pass is using it
       * after that point. */
      nir_intrinsic_set_base(intr, 0);
      nir_intrinsic_set_range(intr, 0);
   } else {
      /* We don't use load_sysval() on purpose, because it would set
       * .base=SYSVALS_PUSH_CONST_BASE, and we're supposed to force a base of
       * zero in this pass. */
      unsigned push_const_buf_offset = shader_remapped_sysval_offset(
         shader, sysval_offset(common, push_uniforms));
      nir_def *push_const_buf = nir_load_push_constant(
         b, 1, 64, nir_imm_int(b, push_const_buf_offset));
      unsigned push_const_offset = is_sysval ?
         shader_remapped_sysval_offset(shader, base) :
         shader_remapped_push_const_offset(shader, base);
      nir_def *offset = nir_iadd_imm(b, intr->src[0].ssa, push_const_offset);
      unsigned align = nir_combined_align(nir_intrinsic_align_mul(intr),
                                          nir_intrinsic_align_offset(intr));

      /* We assume an alignment of 64-bit max for packed push-constants. */
      align = MIN2(align, FAU_WORD_SIZE);
      nir_def *value = nir_load_global(
         b, intr->def.num_components, intr->def.bit_size,
         nir_iadd(b, push_const_buf, nir_u2u64(b, offset)), .align_mul = align);

      nir_def_replace(&intr->def, value);
   }

   return true;
}

static void
lower_load_push_consts(nir_shader *nir, struct panvk_shader_variant *shader)
{
   /* Before we lower load_push_constant()s with a dynamic offset to global
    * loads, we want to run a few optimization passes to get rid of offset
    * calculation involving only constant values. */
   bool progress = false;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_remove_phis);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);

      nir_opt_peephole_select_options peephole_select_options = {
         .limit = PAN_ARCH >= 9 ? 8 : 64,
         .expensive_alu_ok = PAN_ARCH < 9,
      };
      NIR_PASS(progress, nir, nir_opt_peephole_select, &peephole_select_options);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
   } while (progress);

   /* We always reserve the 4 blend constant words for fragment shaders,
    * because we don't know the blend configuration at this point, and
    * we might end up with a blend shader reading those blend constants. */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* We rely on blend constants being placed first and covering 4 words. */
      STATIC_ASSERT(
         offsetof(struct panvk_graphics_sysvals, blend.constants) == 0 &&
         sizeof(((struct panvk_graphics_sysvals *)NULL)->blend.constants) ==
            16);

      shader_use_sysval(shader, graphics, blend.constants);
   }

   progress = false;
   NIR_PASS(progress, nir, nir_shader_intrinsics_pass, collect_push_constant,
            nir_metadata_all, shader);

   /* Some load_push_constant instructions might be eliminated after
    * scalarization+dead-code-elimination. Since these pass happen in
    * bifrost_compile(), we can't run the push_constant packing after the
    * optimization took place, so let's just have our own FAU count instead
    * of using info.fau.end to make it consistent with the
    * used_{sysvals,push_consts} bitmaps, even if it sometimes implies loading
    * more than we really need. Doing that also takes into account the fact
    * blend constants are never loaded from the fragment shader, but might be
    * needed in the blend shader. */
   shader->fau.sysval_count = BITSET_COUNT(shader->fau.used_sysvals);
   /* 32 FAUs (256 bytes) are reserved for API push constants */
   assert(shader->fau.sysval_count <= FAU_WORD_COUNT - 32 &&
          "too many sysval FAUs");
   shader->fau.total_count =
      shader->fau.sysval_count + BITSET_COUNT(shader->fau.used_push_consts);
   assert(shader->fau.total_count <= FAU_WORD_COUNT &&
          "asking for more FAUs than the hardware has to offer");

   if (!progress)
      return;

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, move_push_constant,
            nir_metadata_control_flow, shader);
}

#if PAN_ARCH >= 10
struct fau_push_ubo_cand {
   uint8_t set;
   uint16_t desc_idx;
   uint16_t min_qw;
   uint16_t max_qw;
   uint32_t load_count;
};

struct fau_push_ubo_collect {
   struct fau_push_ubo_cand cands[16];
   uint32_t count;
};

static bool
collect_fau_push_ubo(struct nir_builder *b, nir_intrinsic_instr *intr,
                     void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo)
      return false;

   if (!nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1]))
      return false;

   if (intr->def.bit_size < 32)
      return false;

   uint32_t handle = nir_src_as_uint(intr->src[0]);
   uint32_t table = handle >> 24;
   uint32_t desc_idx = handle & 0xffffffu;

   /* Only standard user descriptor sets (tables 1..MAX_SETS).
    * Table 0 holds dynamic buffers; table 62 holds IUBs/resource tables. */
   if (table < 1 || table > MAX_SETS || desc_idx > UINT16_MAX)
      return false;

   uint32_t offset = nir_src_as_uint(intr->src[1]);
   uint32_t bytes = (intr->def.bit_size / 8) * intr->def.num_components;
   /* Keep ubo_offset + 352B max span comfortably inside CSF LOAD_MULTIPLE's
    * signed 16-bit byte offset range ([-32768, 32767]). */
   if ((offset & 3u) != 0 || bytes == 0 || offset + bytes > 16384)
      return false;

   uint8_t set = (uint8_t)(table - 1);
   uint16_t min_qw = (uint16_t)(offset / 8);
   uint16_t max_qw = (uint16_t)DIV_ROUND_UP(offset + bytes, 8);
   if (ALIGN_POT(max_qw, 2) - (min_qw & ~1u) > 44)
      return false;

   struct fau_push_ubo_collect *c = data;
   for (uint32_t i = 0; i < c->count; i++) {
      if (c->cands[i].set == set && c->cands[i].desc_idx == desc_idx) {
         uint16_t merged_min = MIN2(c->cands[i].min_qw, min_qw);
         uint16_t merged_max = MAX2(c->cands[i].max_qw, max_qw);
         uint16_t merged_start = merged_min & ~1u;
         uint16_t merged_end = ALIGN_POT(merged_max, 2);
         if (merged_end - merged_start <= 44) {
            c->cands[i].min_qw = merged_min;
            c->cands[i].max_qw = merged_max;
            c->cands[i].load_count++;
            return false;
         }
      }
   }

   if (c->count < ARRAY_SIZE(c->cands)) {
      c->cands[c->count++] = (struct fau_push_ubo_cand){
         .set = set,
         .desc_idx = (uint16_t)desc_idx,
         .min_qw = min_qw,
         .max_qw = max_qw,
         .load_count = 1,
      };
   }
   return false;
}

static bool
rewrite_fau_push_ubo(struct nir_builder *b, nir_intrinsic_instr *intr,
                     void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo)
      return false;

   if (!nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1]))
      return false;

   if (intr->def.bit_size < 32)
      return false;

   uint32_t handle = nir_src_as_uint(intr->src[0]);
   uint32_t table = handle >> 24;
   uint32_t desc_idx = handle & 0xffffffu;
   if (table < 1 || table > MAX_SETS || desc_idx > UINT16_MAX)
      return false;

   uint32_t offset = nir_src_as_uint(intr->src[1]);
   uint32_t bytes = (intr->def.bit_size / 8) * intr->def.num_components;
   if ((offset & 3u) != 0 || bytes == 0 || offset + bytes > 16384)
      return false;

   uint8_t set = (uint8_t)(table - 1);
   const struct panvk_shader_variant *shader = data;

   for (uint32_t i = 0; i < shader->fau.push_ubo_count; i++) {
      const struct panvk_fau_push_ubo *pu = &shader->fau.push_ubos[i];
      uint32_t pu_end = (uint32_t)pu->ubo_offset + (uint32_t)pu->qword_count * 8u;
      if (pu->set == set && pu->desc_idx == desc_idx &&
          offset >= pu->ubo_offset && offset + bytes <= pu_end) {
         uint32_t fau_byte_off =
            (uint32_t)pu->fau_offset * FAU_WORD_SIZE + (offset - pu->ubo_offset);
         b->cursor = nir_before_instr(&intr->instr);
         nir_def *val = nir_load_push_constant(
            b, intr->def.num_components, intr->def.bit_size,
            nir_imm_int(b, fau_byte_off), .base = 0, .range = 0);
         nir_def_replace(&intr->def, val);
         return true;
      }
   }

   return false;
}

static void
lower_fau_push_ubos(nir_shader *nir, struct panvk_shader_variant *shader,
                    bool allow_cs)
{
#if PAN_ARCH < 11
   return;
#endif
   if (!PANVK_PERF(CSF_FAU_PUSH_UBO))
      return;

   if (nir->info.stage != MESA_SHADER_VERTEX &&
       nir->info.stage != MESA_SHADER_FRAGMENT &&
       !(nir->info.stage == MESA_SHADER_COMPUTE && allow_cs))
      return;

   /* Reserve 8 FAU slots (16 32-bit words) for compiler-promoted immediates. */
   const uint32_t max_fau = FAU_WORD_COUNT - 8;
   if (shader->fau.total_count >= max_fau)
      return;

   struct fau_push_ubo_collect col = {0};
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, collect_fau_push_ubo,
            nir_metadata_all, &col);
   if (col.count == 0)
      return;

   /* Prioritize candidates by load_count descending (tie-break smaller span)
    * so the limited FAU budget eliminates the most load_ubo instructions. */
   for (uint32_t i = 1; i < col.count; i++) {
      struct fau_push_ubo_cand key = col.cands[i];
      uint32_t key_qw = ALIGN_POT(key.max_qw, 2) - (key.min_qw & ~1u);
      uint32_t j = i;
      while (j > 0) {
         const struct fau_push_ubo_cand *prev = &col.cands[j - 1];
         uint32_t prev_qw = ALIGN_POT(prev->max_qw, 2) - (prev->min_qw & ~1u);
         if (prev->load_count > key.load_count ||
             (prev->load_count == key.load_count && prev_qw <= key_qw))
            break;
         col.cands[j] = col.cands[j - 1];
         j--;
      }
      col.cands[j] = key;
   }

   for (uint32_t i = 0;
        i < col.count && shader->fau.push_ubo_count < PANVK_MAX_FAU_PUSH_UBOS;
        i++) {
      const struct fau_push_ubo_cand *cand = &col.cands[i];
      /* Align start down to 16 bytes (2 qwords) and end up to 16 bytes so
       * UBO size (which is always 16-byte aligned in MALI_BUFFER) aligns with
       * CSF 16-byte chunk copies for exact robustBufferAccess behavior. */
      uint16_t start_qw = cand->min_qw & ~1u;
      uint16_t end_qw = ALIGN_POT(cand->max_qw, 2);
      uint32_t qwords = end_qw - start_qw;
      if (qwords == 0 || qwords > 44)
         continue;
      if (shader->fau.total_count + qwords > max_fau)
         continue;

      /* Skip if this range overlaps a higher-priority selected range from the
       * same UBO descriptor so no FAU slots are duplicated. */
      uint32_t start_byte = (uint32_t)start_qw * 8u;
      uint32_t end_byte = (uint32_t)end_qw * 8u;
      bool overlaps = false;
      for (uint32_t k = 0; k < shader->fau.push_ubo_count; k++) {
         const struct panvk_fau_push_ubo *ex = &shader->fau.push_ubos[k];
         if (ex->set == cand->set && ex->desc_idx == cand->desc_idx) {
            uint32_t ex_end = (uint32_t)ex->ubo_offset + (uint32_t)ex->qword_count * 8u;
            if (start_byte < ex_end && end_byte > ex->ubo_offset) {
               overlaps = true;
               break;
            }
         }
      }
      if (overlaps)
         continue;

      struct panvk_fau_push_ubo *pu =
         &shader->fau.push_ubos[shader->fau.push_ubo_count++];
      *pu = (struct panvk_fau_push_ubo){
         .set = cand->set,
         .fau_offset = (uint8_t)shader->fau.total_count,
         .qword_count = (uint8_t)qwords,
         .desc_idx = cand->desc_idx,
         .ubo_offset = (uint16_t)start_byte,
      };
      shader->fau.push_ubo_set_mask |= (uint8_t)BITFIELD_BIT(cand->set);
      shader->fau.total_count += qwords;
   }

   if (shader->fau.push_ubo_count > 0) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, rewrite_fau_push_ubo,
               nir_metadata_control_flow, shader);
   }
}
#endif

struct lower_ycbcr_state {
   uint32_t set_layout_count;
   struct vk_descriptor_set_layout *const *set_layouts;
};

static const struct vk_ycbcr_conversion_state *
lookup_ycbcr_conversion(const void *_state, uint32_t set,
                        uint32_t binding, uint32_t array_index)
{
   const struct lower_ycbcr_state *state = _state;
   assert(set < state->set_layout_count);
   assert(state->set_layouts[set] != NULL);
   const struct panvk_descriptor_set_layout *set_layout =
      to_panvk_descriptor_set_layout(state->set_layouts[set]);
   assert(binding < set_layout->binding_count);

   const struct panvk_descriptor_set_binding_layout *bind_layout =
      &set_layout->bindings[binding];

   if (bind_layout->immutable_samplers == NULL)
      return NULL;

   array_index = MIN2(array_index, bind_layout->desc_count - 1);

   const struct panvk_sampler *sampler =
      bind_layout->immutable_samplers[array_index];

   if (!sampler || !sampler->vk.ycbcr_conversion)
      return NULL;

   const struct vk_ycbcr_conversion_state *conversion =
      &sampler->vk.ycbcr_conversion->state;
   if (panvk_image_use_yuv_tex(PAN_ARCH, conversion->format))
      return NULL;

   return conversion;
}

static unsigned
glsl_type_size(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static void
panvk_lower_nir(struct panvk_device *dev, nir_shader *nir,
                uint32_t set_layout_count,
                struct vk_descriptor_set_layout *const *set_layouts,
                const struct vk_pipeline_robustness_state *rs,
                const struct vk_graphics_pipeline_state *state,
                struct panvk_shader_desc_info *desc_info,
                bool allow_merging_workgroups)
{
   mesa_shader_stage stage = nir->info.stage;

   NIR_PASS(_, nir, nir_opt_large_constants, NULL, 32);

   /* Run before descriptor and explicit-IO lowering so the memory derefs this
    * pass emits get lowered by them.
    */
   NIR_PASS(_, nir, panvk_nir_lower_cooperative_matrix,
            pan_subgroup_size(PAN_ARCH));

   const nir_opt_access_options access_options = {
      .is_vulkan = true,
   };
   NIR_PASS(_, nir, nir_opt_access, &access_options);

   const struct lower_ycbcr_state ycbcr_state = {
      .set_layout_count = set_layout_count,
      .set_layouts = set_layouts,
   };
   NIR_PASS(_, nir, nir_vk_lower_ycbcr_tex, lookup_ycbcr_conversion,
            &ycbcr_state);

   /* We need to do this before nir_lower_descriptors so any image_deref_size
    * intrinsics generated can be lowered there.
    */
   if (PAN_ARCH < 9)
      NIR_PASS(_, nir, pan_nir_lower_image_ms);

   panvk_per_arch(nir_lower_descriptors)(nir, dev, rs, set_layout_count,
                                         set_layouts, state, desc_info);

#if PAN_ARCH >= 10 && defined(PANVK_HAS_RT)
   NIR_PASS(_, nir, panvk_nir_lower_ray_queries);
#endif

   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_memcpy);

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo,
            panvk_buffer_ubo_addr_format(rs->uniform_buffers));
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ssbo,
            panvk_buffer_ssbo_addr_format(rs->storage_buffers));
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);

   /* nir_lower_ssbo lowers SSBO writes to unbounded store_global, so the
    * descriptor-level bounds check Mali HW does for native buffer
    * loads/stores is bypassed. Insert software bounds checks here for SSBO
    * accesses when robust storage buffer access is requested.
    *
    * If the backend has store_global_bounded, stores are turned into that
    * first. The bounds check is then part of the instruction, and only
    * atomics are left for the software checks. */
   if (rs->storage_buffers != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT) {
      if (nir->options->has_store_global_bounded)
         NIR_PASS(_, nir, nir_shader_intrinsics_pass,
                  valhall_lower_robust_store_ssbo, nir_metadata_control_flow,
                  (void *)&rs->storage_buffers);

      NIR_PASS(_, nir, nir_lower_robust_access, is_robust_ssbo_intr, NULL);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_opt_dce);
   }

#if PAN_ARCH >= 10
   if (allow_merging_workgroups) {
      /* Accesses that were uniform in the source shader may now be
       * nonuniform. To handle this, we just flag everything as nonuniform and
       * then let nir_opt_non_uniform_access figure out which ones can really
       * be nonuniform based on divergence analysis */
      NIR_PASS(_, nir, nir_shader_instructions_pass,
               mark_all_access_non_uniform, nir_metadata_all, NULL);
   }
#endif

   /* nir_lower_non_uniform_access needs to run after lowering UBO and SSBO
    * IO. This means we run it after nir_lower_descriptors, which reads the
    * array indices, but it's okay because lower_descriptors treats all
    * dynamic indices the same. */
   enum nir_lower_non_uniform_access_type lower_non_uniform_access_types =
      nir_lower_non_uniform_ubo_access |
      nir_lower_non_uniform_ssbo_access |
      nir_lower_non_uniform_texture_access |
      nir_lower_non_uniform_texture_query |
      nir_lower_non_uniform_image_access |
      nir_lower_non_uniform_image_query |
      nir_lower_non_uniform_get_ssbo_size;
#if PAN_ARCH < 9
   lower_non_uniform_access_types |=
      nir_lower_non_uniform_texture_offset_access;
#endif

   /* In practice, most shaders do not have non-uniform-qualified accesses
    * thus a cheaper and likely to fail check is run first. */
   if (allow_merging_workgroups ||
       nir_has_non_uniform_access(nir, lower_non_uniform_access_types)) {
      NIR_PASS(_, nir, nir_opt_non_uniform_access);
      struct nir_lower_non_uniform_access_options opts = {
         .types = lower_non_uniform_access_types,
      };
      NIR_PASS(_, nir, nir_lower_non_uniform_access, &opts);
   }

#if PAN_ARCH >= 9
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, valhall_lower_get_ssbo_size,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_instructions_pass, valhall_pack_buf_idx,
            nir_metadata_control_flow, NULL);
#endif

   if (mesa_shader_stage_uses_workgroup(stage)) {
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
               shared_type_info);

      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
               nir_address_format_32bit_offset);
   }

   if (nir->info.zero_initialize_shared_memory && nir->info.shared_size > 0) {
      /* Align everything up to 16 bytes to take advantage of load store
       * vectorization. */
      nir->info.shared_size = align(nir->info.shared_size, 16);
      NIR_PASS(_, nir, nir_zero_initialize_shared_memory, nir->info.shared_size,
               16);

      /* We need to call lower_compute_system_values again because
       * nir_zero_initialize_shared_memory generates load_invocation_id which
       * has to be lowered to load_invocation_index.
       */
      NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
   }

   /* Needed to turn shader_temp into function_temp since the backend only
    * handles the latter for now.
    */
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   if (PANVK_DEBUG(NIR)) {
      mesa_logi("translated nir:");
      nir_log_shaderi(nir);
   }
}

static void
panvk_lower_nir_io(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            glsl_type_size, nir_lower_io_use_interpolated_input_intrinsics);

   /* nir_lower_io just computes offsets based on the original deref and
    * lower_indirect_derefs ensures that the array derefs have a constant
    * index.  Constant-fold to get us actual constants in in load/store
    * instructions.
    */
   NIR_PASS(_, nir, nir_opt_constant_folding);

   pan_nir_lower_mediump_io(nir);
}

static VkResult
panvk_compile_nir_ex(struct panvk_device *dev, nir_shader *nir,
                     VkShaderCreateFlagsEXT shader_flags,
                     const struct pan_compile_inputs *compile_input,
                     const struct vk_graphics_pipeline_state *state,
                     const uint32_t *noperspective_varyings,
                     struct panvk_shader_desc_info *desc_info,
                     struct panvk_shader_variant *shader,
                     bool allow_cs_fau_push_ubo)
{
   const bool dump_asm =
      shader_flags & VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA;

   /* We're going to modify this so make our own copy to be nicer to callers */
   struct pan_compile_inputs input = *compile_input;

   pan_postprocess_nir(nir, &input, &shader->info);

   if (noperspective_varyings && nir->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, nir, nir_inline_sysval,
               nir_intrinsic_load_noperspective_varyings_pan,
               *noperspective_varyings);
   }

   struct panvk_lower_sysvals_context lower_sysvals_ctx = {
      .shader = shader,
      .state = state,
   };

   NIR_PASS(_, nir, nir_shader_instructions_pass, panvk_lower_sysvals,
            nir_metadata_control_flow, &lower_sysvals_ctx);

   lower_load_push_consts(nir, shader);
#if PAN_ARCH >= 10
   lower_fau_push_ubos(nir, shader, allow_cs_fau_push_ubo);
#endif

   /* Reserve sysvals/push-const, the compiler may fill the remaining space with
    * promoted constants. */
   input.fau.reserved = shader->fau.total_count * 2;
   input.fau.promote_immediates = true;

   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   pan_shader_compile(nir, &input, &binary, &shader->info);

   /* Propagate potential additional FAU values into the panvk info struct. */
   /* FAU consts are pushed as 32bit values, but total_count is for 64bit
    * ones. */
   shader->fau.total_count = DIV_ROUND_UP(shader->info.fau.count, 2);

   void *bin_ptr = util_dynarray_element(&binary, uint8_t, 0);
   unsigned bin_size = util_dynarray_num_elements(&binary, uint8_t);

   shader->bin_size = 0;
   shader->bin_ptr = NULL;

   if (bin_size) {
      void *data = malloc(bin_size);

      if (data == NULL)
         return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

      memcpy(data, bin_ptr, bin_size);
      shader->bin_size = bin_size;
      shader->bin_ptr = data;
   }
   util_dynarray_fini(&binary);

#if PAN_ARCH < 9
   if (nir->constant_data_size) {
      shader->data_ptr = mem_dup(nir->constant_data, nir->constant_data_size);

      if (shader->data_ptr == NULL)
         return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

      shader->data_size = nir->constant_data_size;
   }
#endif

   if (dump_asm) {
      shader->nir_str = nir_shader_as_str(nir, NULL);

      char *data = NULL;
      size_t disasm_size = 0;

      if (shader->bin_size) {
         struct u_memstream mem;
         if (u_memstream_open(&mem, &data, &disasm_size)) {
            FILE *const stream = u_memstream_get(&mem);
            struct panvk_physical_device *phys_dev =
               to_panvk_physical_device(dev->vk.physical);
            pan_disassemble(stream, shader->bin_ptr, shader->bin_size,
                            phys_dev->kmod.dev->props.gpu_id, false);
            if (nir->constant_data_size) {
               fprintf(stream, "constant data (%u bytes):\n",
                       nir->constant_data_size);
               u_hexdump_words(stream, nir->constant_data, nir->constant_data_size);
            }
            u_memstream_close(&mem);
         }
      }

      char *asm_str = malloc(disasm_size + 1);
      memcpy(asm_str, data, disasm_size);
      asm_str[disasm_size] = '\0';
      free(data);

      shader->asm_str = asm_str;
   }

   /* Pad the total to the 64-bit-aligned FAU count; it's used to initialize the
    * RSD in pan_shader_prepare_rsd().
    */
   shader->info.fau.count = shader->fau.total_count * 2;
   panvk_shader_variant_init_fau_imm(shader);

#if PAN_ARCH < 9
   /* Patch the descriptor count */
   shader->info.ubo_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_UBO] +
      desc_info->dyn_ubos.count;
   shader->info.texture_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_TEXTURE];
   shader->info.sampler_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_SAMPLER];

   /* Dummy sampler. */
   if (!shader->info.sampler_count && shader->info.texture_count)
      shader->info.sampler_count++;

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* We leave holes in the attribute locations, but pan_shader.c assumes the
       * opposite. Patch attribute_count accordingly, so
       * pan_shader_prepare_rsd() does what we expect.
       */
      uint32_t gen_attribs =
         (shader->info.attributes_read & VERT_BIT_GENERIC_ALL) >>
         VERT_ATTRIB_GENERIC0;

      shader->info.attribute_count = util_last_bit(gen_attribs);

      /* NULL IDVS shaders are not allowed. */
      if (!bin_size)
         shader->info.vs.idvs = false;
   }

   /* Image attributes start at MAX_VS_ATTRIBS in the VS attribute table,
    * and zero in other stages.
    */
   if (desc_info->others.count[PANVK_BIFROST_DESC_TABLE_IMG] > 0)
      shader->info.attribute_count =
         desc_info->others.count[PANVK_BIFROST_DESC_TABLE_IMG] +
         (nir->info.stage == MESA_SHADER_VERTEX ? MAX_VS_ATTRIBS : 0);
#endif

   switch (nir->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      shader->cs.local_size.x = nir->info.workgroup_size[0];
      shader->cs.local_size.y = nir->info.workgroup_size[1];
      shader->cs.local_size.z = nir->info.workgroup_size[2];
      break;

   case MESA_SHADER_FRAGMENT:
      shader->fs.earlyzs_lut = pan_earlyzs_analyze(&shader->info, PAN_ARCH);
      break;

   default:
      break;
   }

   return VK_SUCCESS;
}

static VkResult
panvk_compile_nir(struct panvk_device *dev, nir_shader *nir,
                  VkShaderCreateFlagsEXT shader_flags,
                  const struct pan_compile_inputs *compile_input,
                  const struct vk_graphics_pipeline_state *state,
                  const uint32_t *noperspective_varyings,
                  struct panvk_shader_desc_info *desc_info,
                  struct panvk_shader_variant *shader)
{
   return panvk_compile_nir_ex(dev, nir, shader_flags, compile_input, state,
                               noperspective_varyings, desc_info, shader,
                               false);
}

#if PAN_ARCH >= 9
static enum mali_flush_to_zero_mode
shader_ftz_mode(struct panvk_shader_variant *shader)
{
   if (shader->info.ftz_fp32) {
      if (shader->info.ftz_fp16)
         return MALI_FLUSH_TO_ZERO_MODE_ALWAYS;
      else
         return MALI_FLUSH_TO_ZERO_MODE_DX11;
   } else {
      /* We don't have a "flush FP16, preserve FP32" mode, but APIs
       * should not be able to generate that.
       */
      assert(!shader->info.ftz_fp16 && !shader->info.ftz_fp32);
      return MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
}
#endif

static VkResult
panvk_shader_upload(struct panvk_device *dev,
                    struct panvk_shader_variant *shader,
                    const VkAllocationCallbacks *pAllocator)
{
   shader->code_mem = (struct panvk_priv_mem){0};

#if PAN_ARCH < 9
   shader->data_mem = (struct panvk_priv_mem){0};
   shader->rsd = (struct panvk_priv_mem){0};
#else
   shader->spd = (struct panvk_priv_mem){0};
#endif

   if (!shader->bin_size)
      return VK_SUCCESS;

   const unsigned printf_fau_idx =
      offsetof(struct panvk_common_sysvals, common.printf_buffer_address) /
      FAU_WORD_SIZE;
   if (BITSET_TEST(shader->fau.used_sysvals, printf_fau_idx))
      p_atomic_set(&dev->printf.used, true);

   shader->code_mem = panvk_pool_upload_aligned(
      &dev->mempools.exec, shader->bin_ptr, shader->bin_size, 128);

   if (!panvk_priv_mem_check_alloc(shader->code_mem)) {

      return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

#if PAN_ARCH >= 9
   /* The inline constant pool is addressed as PC plus a 32-bit offset */
   ASSERTED uint64_t code_dev_addr = panvk_priv_mem_dev_addr(shader->code_mem);
   assert(code_dev_addr >> 32 == (code_dev_addr + shader->bin_size - 1) >> 32);
#endif

#if PAN_ARCH < 9
   if (shader->data_size) {
      shader->data_mem = panvk_pool_upload_aligned(
         &dev->mempools.rw, shader->data_ptr, shader->data_size, 64);
      if (!panvk_priv_mem_check_alloc(shader->data_mem))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   if (shader->info.stage == MESA_SHADER_FRAGMENT)
      return VK_SUCCESS;

   shader->rsd = panvk_pool_alloc_desc(&dev->mempools.rw, RENDERER_STATE);
   if (!panvk_priv_mem_check_alloc(shader->rsd))
      return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   panvk_priv_mem_write_desc(shader->rsd, 0, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(&shader->info,
                             panvk_shader_variant_get_dev_addr(shader), &cfg);
   }
#else
   if (shader->info.stage != MESA_SHADER_VERTEX) {
      shader->spd = panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spd)) {

         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }

      panvk_priv_mem_write_desc(shader->spd, 0, SHADER_PROGRAM, cfg) {
         cfg.stage = pan_shader_stage(&shader->info);

         if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT)
            cfg.fragment_coverage_bitmask_type = MALI_COVERAGE_BITMASK_TYPE_GL;
#if PAN_ARCH < 12
         else if (cfg.stage == MALI_SHADER_STAGE_VERTEX)
            cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
#endif

         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> 48);
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);

         if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT)
            cfg.requires_helper_threads = shader->info.contains_barrier;
      }
   } else {
#if PAN_ARCH >= 12
      shader->spds.all_points =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.all_points))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.all_points, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> 48);
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      shader->spds.all_triangles =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.all_triangles))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.all_triangles, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                      shader->info.vs.no_psiz_offset;
         cfg.preload.r48_r63 = (shader->info.preload >> 48);
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }
#else
      shader->spds.pos_points =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.pos_points))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.pos_points, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> 48);
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      shader->spds.pos_triangles =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.pos_triangles))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.pos_triangles, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                      shader->info.vs.no_psiz_offset;
         cfg.preload.r48_r63 = (shader->info.preload >> 48);
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      if (shader->info.vs.secondary_enable) {
         shader->spds.var =
            panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
         if (!panvk_priv_mem_check_alloc(shader->spds.var))
            return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

         panvk_priv_mem_write_desc(shader->spds.var, 0, SHADER_PROGRAM, cfg) {
            unsigned work_count = shader->info.vs.secondary_work_reg_count;

            cfg.stage = pan_shader_stage(&shader->info);
            cfg.vertex_warp_limit = MALI_WARP_LIMIT_FULL;
            cfg.register_allocation = pan_register_allocation(work_count);
            cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                         shader->info.vs.secondary_offset;
            cfg.preload.r48_r63 = (shader->info.vs.secondary_preload >> 48);
            cfg.flush_to_zero_mode = shader_ftz_mode(shader);
         }
      }
#endif
   }
#endif

   return VK_SUCCESS;
}

static void
panvk_shader_variant_destroy(struct panvk_shader_variant *shader)
{
   free((void *)shader->asm_str);
   ralloc_free((void *)shader->nir_str);

   panvk_pool_free_mem(&shader->code_mem);

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->data_mem);
   panvk_pool_free_mem(&shader->rsd);
#else
   if (shader->info.stage != MESA_SHADER_VERTEX) {
      panvk_pool_free_mem(&shader->spd);
   } else {
#if PAN_ARCH >= 12
      panvk_pool_free_mem(&shader->spds.all_points);
      panvk_pool_free_mem(&shader->spds.all_triangles);
#else
      panvk_pool_free_mem(&shader->spds.var);
      panvk_pool_free_mem(&shader->spds.pos_points);
      panvk_pool_free_mem(&shader->spds.pos_triangles);
#endif
   }
#endif

#if PAN_ARCH < 9
   free((void *)shader->data_ptr);
#endif

   if (shader->own_bin)
      free((void *)shader->bin_ptr);
}

static void
panvk_shader_destroy(struct vk_device *vk_dev, struct vk_shader *vk_shader,
                     const VkAllocationCallbacks *pAllocator)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   panvk_shader_foreach_variant(shader, variant) {
      panvk_shader_variant_destroy(variant);
   }

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->desc_info.others.map);
#elif PAN_ARCH >= 10
   if (shader->fs_lazy) {
      free(shader->fs_lazy->nir_blob);
      free(shader->fs_lazy);
      shader->fs_lazy = NULL;
   }
   simple_mtx_destroy(&shader->lazy_lock);
   vk_free2(&vk_dev->alloc, pAllocator, shader->gs_xfb_copies);
#endif

   vk_shader_free(vk_dev, pAllocator, &shader->vk);
}

static const struct vk_shader_ops panvk_shader_ops;

#if PAN_ARCH >= 9
static uint8_t
varying_layout_clip_dist_mask(const struct pan_varying_layout *layout)
{
   if (!layout)
      return 0;

   uint8_t mask = 0;
   const struct pan_varying_slot *slot0 =
      pan_varying_layout_find_slot(layout, VARYING_SLOT_CLIP_DIST0);
   if (slot0)
      mask |= BITFIELD_MASK(MIN2(slot0->ncomps, 4));

   const struct pan_varying_slot *slot1 =
      pan_varying_layout_find_slot(layout, VARYING_SLOT_CLIP_DIST1);
   if (slot1)
      mask |= BITFIELD_MASK(MIN2(slot1->ncomps, 4)) << 4;

   return mask;
}

static bool
panvk_nir_lower_clip_fs(nir_shader *nir, uint8_t clip_dist_mask)
{
   if (!clip_dist_mask)
      return false;

   unsigned max_plane = util_last_bit(clip_dist_mask);
   nir_variable *var = NULL;
   nir_foreach_shader_in_variable(v, nir) {
      if (v->data.location == VARYING_SLOT_CLIP_DIST0 &&
          v->data.location_frac == 0) {
         var = v;
         break;
      }
   }
   if (var) {
      assert(var->data.compact);
      if (glsl_get_length(var->type) < max_plane) {
         var->type =
            glsl_array_type(glsl_float_type(), max_plane, sizeof(float));
         nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_deref)
                  continue;
               nir_deref_instr *d = nir_instr_as_deref(instr);
               if (d->deref_type == nir_deref_type_var && d->var == var)
                  d->type = var->type;
            }
         }
      }
   } else {
      var = nir_variable_create(
         nir, nir_var_shader_in,
         glsl_array_type(glsl_float_type(), max_plane, sizeof(float)),
         "gl_ClipDistance");
      var->data.location = VARYING_SLOT_CLIP_DIST0;
      var->data.location_frac = 0;
      var->data.compact = true;
      var->data.interpolation = INTERP_MODE_SMOOTH;
   }

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_deref_instr *var_deref = nir_build_deref_var(&b, var);
   nir_def *cond = NULL;

   u_foreach_bit(p, clip_dist_mask) {
      nir_def *val =
         nir_load_deref(&b, nir_build_deref_array_imm(&b, var_deref, p));
      nir_def *lt0 = nir_flt_imm(&b, val, 0.0f);
      cond = cond ? nir_ior(&b, cond, lt0) : lt0;
   }

   if (cond) {
      nir_demote_if(&b, cond);
      nir->info.fs.uses_discard = true;
   }

   nir->info.clip_distance_array_size =
      MAX2(nir->info.clip_distance_array_size, max_plane);

   return nir_progress(true, impl, nir_metadata_control_flow);
}
#endif

#if PAN_ARCH >= 10
struct xfb_cs_rewrite_ctx {
   const nir_xfb_info *xfb_info;
   nir_def *params_addr;
   nir_def *global_id;
   nir_def *vtx_id;
   nir_def *inst_idx;
   nir_def *draw_id;
};

static bool
xfb_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct xfb_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_raw_vertex_id:
   case nir_intrinsic_load_vertex_id:
      nir_def_replace(&intr->def, ctx->vtx_id);
      return true;
   case nir_intrinsic_load_first_vertex: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_xfb_draw_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, first_vtx);
      return true;
   }
   case nir_intrinsic_load_base_instance: {
      nir_def *base_inst = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_xfb_draw_params, base_instance)),
         .align_mul = 4);
      nir_def_replace(&intr->def, base_inst);
      return true;
   }
   case nir_intrinsic_load_vertex_id_zero_base: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_xfb_draw_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, nir_isub(b, ctx->vtx_id, first_vtx));
      return true;
   }
   case nir_intrinsic_load_instance_id:
      nir_def_replace(&intr->def, ctx->inst_idx);
      return true;
   case nir_intrinsic_load_draw_id:
      nir_def_replace(&intr->def, ctx->draw_id);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, nir_imm_int(b, 0));
      return true;
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off_slots = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off_slots;
      unsigned comp = nir_intrinsic_component(intr);
      unsigned write_mask = nir_intrinsic_write_mask(intr);
      nir_def *src = intr->src[0].ssa;
      unsigned bit_size = src->bit_size;

      for (unsigned i = 0; i < ctx->xfb_info->output_count; i++) {
         const nir_xfb_output_info *out = &ctx->xfb_info->outputs[i];
         if (out->location != loc)
            continue;
         if (out->buffer >= PANVK_MAX_XFB_BUFFERS)
            continue;

         uint32_t stride = ctx->xfb_info->buffers[out->buffer].stride;
         if (!stride)
            continue;

         nir_def *buf_addr = nir_load_global(
            b, 1, 64,
            nir_iadd_imm(b, ctx->params_addr,
                         offsetof(struct panvk_xfb_draw_params, buf_addrs) +
                            out->buffer * sizeof(uint64_t)),
            .align_mul = 8);
         nir_def *base_off = nir_iadd_imm(
            b, nir_imul_imm(b, ctx->global_id, stride), out->offset);

         if (bit_size == 32) {
            uint8_t match_mask = 0;
            for (unsigned c = 0; c < src->num_components; c++) {
               if (!(write_mask & BITFIELD_BIT(c)))
                  continue;
               unsigned slot_c = comp + c;
               if (out->component_mask & BITFIELD_BIT(slot_c))
                  match_mask |= BITFIELD_BIT(c);
            }
            if (!match_mask)
               continue;

            nir_if *nif = nir_push_if(b, nir_ine_imm(b, buf_addr, 0));
            u_foreach_bit(c, match_mask) {
               unsigned slot_c = comp + c;
               unsigned comp_off_bytes =
                  (slot_c - out->component_offset) * sizeof(uint32_t);
               nir_def *addr = nir_iadd(
                  b, buf_addr,
                  nir_u2u64(b, nir_iadd_imm(b, base_off, comp_off_bytes)));
               nir_store_global(b, nir_channel(b, src, c), addr,
                                .align_mul = 4);
            }
            nir_pop_if(b, nif);
         } else if (bit_size == 64) {
            uint8_t match_mask = 0;
            for (unsigned c = 0; c < src->num_components; c++) {
               if (!(write_mask & BITFIELD_BIT(c)))
                  continue;
               unsigned slot_c = comp + c * 2;
               if (slot_c + 1 < 4 &&
                   (out->component_mask & (3u << slot_c)) == (3u << slot_c))
                  match_mask |= BITFIELD_BIT(c);
            }
            if (!match_mask)
               continue;

            nir_if *nif = nir_push_if(b, nir_ine_imm(b, buf_addr, 0));
            u_foreach_bit(c, match_mask) {
               unsigned slot_c = comp + c * 2;
               unsigned comp_off_bytes =
                  (slot_c - out->component_offset) * sizeof(uint32_t);
               nir_def *addr = nir_iadd(
                  b, buf_addr,
                  nir_u2u64(b, nir_iadd_imm(b, base_off, comp_off_bytes)));
               nir_store_global(b, nir_channel(b, src, c), addr,
                                .align_mul = 4);
            }
            nir_pop_if(b, nif);
         } else if (bit_size == 16) {
            uint8_t match_mask = 0;
            for (unsigned c = 0; c < src->num_components; c++) {
               if (!(write_mask & BITFIELD_BIT(c)))
                  continue;
               unsigned slot_c = comp + c;
               if (out->component_mask & BITFIELD_BIT(slot_c))
                  match_mask |= BITFIELD_BIT(c);
            }
            if (!match_mask)
               continue;

            nir_if *nif = nir_push_if(b, nir_ine_imm(b, buf_addr, 0));
            u_foreach_bit(c, match_mask) {
               unsigned slot_c = comp + c;
               unsigned comp_off_bytes =
                  (slot_c - out->component_offset) * sizeof(uint16_t);
               nir_def *addr = nir_iadd(
                  b, buf_addr,
                  nir_u2u64(b, nir_iadd_imm(b, base_off, comp_off_bytes)));
               nir_store_global(b, nir_channel(b, src, c), addr,
                                .align_mul = 2);
            }
            nir_pop_if(b, nif);
         }
      }

      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_vs_to_xfb_cs(nir_shader *nir, const nir_xfb_info *xfb_info)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);

   /* Extract the entire VS body so we can guard it by global_id < total_verts
    * and provide dominating vtx_id / inst_idx / draw_id values. */
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *global_id =
      nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *prims_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, prims_per_instance)),
      .align_mul = 4);
   nir_def *total_prims = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, total_prims_to_write)),
      .align_mul = 4);
   nir_def *verts_per_prim = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, verts_per_prim)),
      .align_mul = 4);
   nir_def *total_verts = nir_imul(&b, total_prims, verts_per_prim);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, global_id, total_verts));

   nir_def *topo_mode = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, topo_mode)),
      .align_mul = 4);
   nir_def *index_size = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, index_size)),
      .align_mul = 4);
   nir_def *first_index = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, first_index)),
      .align_mul = 4);
   nir_def *vertex_offset = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, vertex_offset)),
      .align_mul = 4);
   nir_def *draw_id = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_xfb_draw_params, draw_id)),
      .align_mul = 4);

   nir_def *prim_idx = nir_udiv(&b, global_id, verts_per_prim);
   nir_def *corner = nir_umod(&b, global_id, verts_per_prim);
   nir_def *safe_ppi = nir_umax(&b, prims_per_inst, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, prim_idx, safe_ppi);
   nir_def *local_prim = nir_umod(&b, prim_idx, safe_ppi);

   /* Map (topo_mode, local_prim, corner) -> input vertex index in_v:
    *   0 = LIST (POINT_LIST / LINE_LIST / TRIANGLE_LIST / expanded restart)
    *   1 = LINE_STRIP
    *   2 = TRIANGLE_STRIP (flatshade_first)
    *   3 = TRIANGLE_STRIP (flatshade_last)
    *   4 = TRIANGLE_FAN (flatshade_first)
    *   5 = TRIANGLE_FAN (flatshade_last)
    */
   nir_def *in_v_list =
      nir_iadd(&b, nir_imul(&b, local_prim, verts_per_prim), corner);
   nir_def *in_v_lstrip = nir_iadd(&b, local_prim, corner);

   nir_def *odd_prim = nir_ine_imm(&b, nir_iand_imm(&b, local_prim, 1), 0);
   nir_def *c_ts_first = nir_bcsel(
      &b, nir_iand(&b, odd_prim, nir_ine_imm(&b, corner, 0)),
      nir_isub(&b, nir_imm_int(&b, 3), corner), corner);
   nir_def *in_v_ts_first = nir_iadd(&b, local_prim, c_ts_first);

   nir_def *c_ts_last = nir_bcsel(
      &b, nir_iand(&b, odd_prim, nir_ine_imm(&b, corner, 2)),
      nir_isub(&b, nir_imm_int(&b, 1), corner), corner);
   nir_def *in_v_ts_last = nir_iadd(&b, local_prim, c_ts_last);

   nir_def *in_v_tf_first = nir_bcsel(
      &b, nir_ieq_imm(&b, corner, 2), nir_imm_int(&b, 0),
      nir_iadd(&b, local_prim, nir_iadd_imm(&b, corner, 1)));
   nir_def *in_v_tf_last = nir_bcsel(
      &b, nir_ieq_imm(&b, corner, 0), nir_imm_int(&b, 0),
      nir_iadd(&b, local_prim, corner));

   nir_def *in_v = in_v_list;
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 1), in_v_lstrip, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 2), in_v_ts_first, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 3), in_v_ts_last, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 4), in_v_tf_first, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 5), in_v_tf_last, in_v);

   /* Adjacency topologies without a geometry shader: adjacent vertices are
    * dropped (Vulkan spec "Transform Feedback" vertex order table):
    *   6 = LINE_LIST_WITH_ADJACENCY:      4i+1, 4i+2
    *   7 = LINE_STRIP_WITH_ADJACENCY:     i+1, i+2
    *   8 = TRIANGLE_LIST_WITH_ADJACENCY:  6i, 6i+2, 6i+4
    *   9 = TRIANGLE_STRIP_WITH_ADJACENCY (flatshade_first):
    *       even i: 2i, 2i+2, 2i+4; odd i: 2i, 2i+4, 2i+2
    *  10 = TRIANGLE_STRIP_WITH_ADJACENCY (flatshade_last):
    *       even i: 2i, 2i+2, 2i+4; odd i: 2i+2, 2i, 2i+4
    */
   nir_def *in_v_ll_adj =
      nir_iadd(&b, nir_imul_imm(&b, local_prim, 4), nir_iadd_imm(&b, corner, 1));
   nir_def *in_v_ls_adj = nir_iadd(&b, local_prim, nir_iadd_imm(&b, corner, 1));
   nir_def *in_v_tl_adj =
      nir_iadd(&b, nir_imul_imm(&b, local_prim, 6), nir_imul_imm(&b, corner, 2));
   nir_def *c_tsa_first = nir_bcsel(
      &b, odd_prim,
      nir_bcsel(&b, nir_ieq_imm(&b, corner, 0), nir_imm_int(&b, 0),
                nir_bcsel(&b, nir_ieq_imm(&b, corner, 1), nir_imm_int(&b, 4),
                          nir_imm_int(&b, 2))),
      nir_imul_imm(&b, corner, 2));
   nir_def *c_tsa_last = nir_bcsel(
      &b, odd_prim,
      nir_bcsel(&b, nir_ieq_imm(&b, corner, 0), nir_imm_int(&b, 2),
                nir_bcsel(&b, nir_ieq_imm(&b, corner, 1), nir_imm_int(&b, 0),
                          nir_imm_int(&b, 4))),
      nir_imul_imm(&b, corner, 2));
   nir_def *in_v_ts_adj_first =
      nir_iadd(&b, nir_imul_imm(&b, local_prim, 2), c_tsa_first);
   nir_def *in_v_ts_adj_last =
      nir_iadd(&b, nir_imul_imm(&b, local_prim, 2), c_tsa_last);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 6), in_v_ll_adj, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 7), in_v_ls_adj, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 8), in_v_tl_adj, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 9), in_v_ts_adj_first, in_v);
   in_v = nir_bcsel(&b, nir_ieq_imm(&b, topo_mode, 10), in_v_ts_adj_last, in_v);

   /* Fetch raw vertex index (non-indexed vs uint8/uint16/uint32 index buf) */
   nir_def *raw_idx_indexed = NULL;
   nir_def *raw_idx_direct = NULL;
   nir_push_if(&b, nir_ine_imm(&b, index_size, 0));
   {
      nir_def *ib_addr = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_xfb_draw_params, index_buf_addr)),
         .align_mul = 8);
      nir_def *ib_size = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_xfb_draw_params, index_buf_size)),
         .align_mul = 4);
      nir_def *idx_byte_off =
         nir_imul(&b, nir_iadd(&b, first_index, in_v), index_size);
      nir_def *in_bounds = nir_ult(&b, idx_byte_off, ib_size);

      nir_def *loaded_in_bounds = NULL;
      nir_def *loaded_oob = NULL;
      nir_push_if(&b, in_bounds);
      {
         nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, idx_byte_off));
         nir_def *idx32 = NULL;
         nir_def *idx_small = NULL;
         nir_push_if(&b, nir_ieq_imm(&b, index_size, 4));
         {
            idx32 = nir_load_global(&b, 1, 32, ptr, .align_mul = 4);
         }
         nir_push_else(&b, NULL);
         {
            nir_def *idx16 = NULL;
            nir_def *idx8 = NULL;
            nir_push_if(&b, nir_ieq_imm(&b, index_size, 2));
            {
               idx16 =
                  nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2));
            }
            nir_push_else(&b, NULL);
            {
               idx8 =
                  nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1));
            }
            nir_pop_if(&b, NULL);
            idx_small = nir_if_phi(&b, idx16, idx8);
         }
         nir_pop_if(&b, NULL);
         loaded_in_bounds = nir_if_phi(&b, idx32, idx_small);
      }
      nir_push_else(&b, NULL);
      {
         loaded_oob = nir_imm_int(&b, 0);
      }
      nir_pop_if(&b, NULL);
      raw_idx_indexed = nir_if_phi(&b, loaded_in_bounds, loaded_oob);
   }
   nir_push_else(&b, NULL);
   {
      raw_idx_direct = in_v;
   }
   nir_pop_if(&b, NULL);
   nir_def *raw_idx = nir_if_phi(&b, raw_idx_indexed, raw_idx_direct);

   nir_def *vtx_id = nir_iadd(&b, raw_idx, vertex_offset);

   /* Reinsert original VS body inside the active-thread guard */
   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, outer_if);

   nir_progress(true, impl, nir_metadata_none);

   struct xfb_cs_rewrite_ctx ctx = {
      .xfb_info = xfb_info,
      .params_addr = params_addr,
      .global_id = global_id,
      .vtx_id = vtx_id,
      .inst_idx = inst_idx,
      .draw_id = draw_id,
   };
   nir_shader_intrinsics_pass(nir, xfb_cs_rewrite_intr, nir_metadata_none,
                              &ctx);

   return true;
}

struct poly_pos_cs_rewrite_ctx {
   nir_def *params_addr;
   nir_def *out_pos_base;
   nir_def *out_pos_ptr;
   nir_def *out_cull_base;
   nir_def *out_cull_ptr;
   nir_def *out_vp_base;
   nir_def *out_vp_ptr;
   nir_def *vtx_id;
   nir_def *inst_idx;
   nir_def *draw_id;
   uint8_t clip_dist_count;
   uint8_t cull_dist_count;
};

static bool
poly_pos_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct poly_pos_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_raw_vertex_id:
   case nir_intrinsic_load_vertex_id:
      nir_def_replace(&intr->def, ctx->vtx_id);
      return true;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_vertex: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_poly_pos_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, first_vtx);
      return true;
   }
   case nir_intrinsic_load_base_instance: {
      nir_def *base_inst = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_poly_pos_params, base_instance)),
         .align_mul = 4);
      nir_def_replace(&intr->def, base_inst);
      return true;
   }
   case nir_intrinsic_load_vertex_id_zero_base: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_poly_pos_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, nir_isub(b, ctx->vtx_id, first_vtx));
      return true;
   }
   case nir_intrinsic_load_instance_id:
      nir_def_replace(&intr->def, ctx->inst_idx);
      return true;
   case nir_intrinsic_load_draw_id:
      nir_def_replace(&intr->def, ctx->draw_id);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, nir_imm_int(b, 0));
      return true;
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off_slots = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off_slots;
      if (loc == VARYING_SLOT_POS) {
         unsigned comp = nir_intrinsic_component(intr);
         unsigned write_mask = nir_intrinsic_write_mask(intr);
         nir_def *src = intr->src[0].ssa;
         if (src->bit_size == 32) {
            nir_if *nif = nir_push_if(b, nir_ine_imm(b, ctx->out_pos_base, 0));
            for (unsigned c = 0; c < src->num_components; c++) {
               if (!(write_mask & BITFIELD_BIT(c)))
                  continue;
               unsigned dst_c = comp + c;
               if (dst_c >= 4)
                  continue;
               nir_store_global(
                  b, nir_channel(b, src, c),
                  nir_iadd_imm(b, ctx->out_pos_ptr, dst_c * sizeof(float)),
                  .align_mul = 4);
            }
            nir_pop_if(b, nif);
         }
      } else if (loc == VARYING_SLOT_CLIP_DIST0 ||
                 loc == VARYING_SLOT_CLIP_DIST1) {
         if (ctx->cull_dist_count > 0) {
            unsigned base_plane = (loc == VARYING_SLOT_CLIP_DIST1) ? 4 : 0;
            unsigned comp = nir_intrinsic_component(intr);
            unsigned write_mask = nir_intrinsic_write_mask(intr);
            nir_def *src = intr->src[0].ssa;
            if (src->bit_size == 32) {
               nir_if *nif = nir_push_if(b, nir_ine_imm(b, ctx->out_cull_base, 0));
               for (unsigned c = 0; c < src->num_components; c++) {
                  if (!(write_mask & BITFIELD_BIT(c)))
                     continue;
                  unsigned combined = base_plane + comp + c;
                  if (combined < ctx->clip_dist_count ||
                      combined >= ctx->clip_dist_count + ctx->cull_dist_count)
                     continue;
                  unsigned cull_idx = combined - ctx->clip_dist_count;
                  if (cull_idx >= 8)
                     continue;
                  nir_store_global(
                     b, nir_channel(b, src, c),
                     nir_iadd_imm(b, ctx->out_cull_ptr, cull_idx * sizeof(float)),
                     .align_mul = 4);
               }
               nir_pop_if(b, nif);
            }
         }
      } else if (loc == VARYING_SLOT_VIEWPORT) {
         nir_def *src = intr->src[0].ssa;
         nir_def *vp_val = src->num_components > 1 ? nir_channel(b, src, 0) : src;
         if (vp_val->bit_size != 32)
            vp_val = nir_u2u32(b, vp_val);
         nir_if *nif = nir_push_if(b, nir_ine_imm(b, ctx->out_vp_base, 0));
         nir_store_global(b, vp_val, ctx->out_vp_ptr, .align_mul = 4);
         nir_pop_if(b, nif);
      } else if (loc == VARYING_SLOT_CULL_DIST0 ||
                 loc == VARYING_SLOT_CULL_DIST1) {
         unsigned base_plane = (loc == VARYING_SLOT_CULL_DIST1) ? 4 : 0;
         unsigned comp = nir_intrinsic_component(intr);
         unsigned write_mask = nir_intrinsic_write_mask(intr);
         nir_def *src = intr->src[0].ssa;
         if (src->bit_size == 32) {
            nir_if *nif = nir_push_if(b, nir_ine_imm(b, ctx->out_cull_base, 0));
            for (unsigned c = 0; c < src->num_components; c++) {
               if (!(write_mask & BITFIELD_BIT(c)))
                  continue;
               unsigned plane = base_plane + comp + c;
               if (plane >= 8)
                  continue;
               nir_store_global(
                  b, nir_channel(b, src, c),
                  nir_iadd_imm(b, ctx->out_cull_ptr, plane * sizeof(float)),
                  .align_mul = 4);
            }
            nir_pop_if(b, nif);
         }
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_vs_to_poly_pos_cs(nir_shader *nir, uint8_t clip_dist_count,
                                  uint8_t cull_dist_count)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);

   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *global_id =
      nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *total_verts = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, total_verts)),
      .align_mul = 4);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, global_id, total_verts));

   nir_def *src_idx_addr = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, src_tri_idx_addr)),
      .align_mul = 8);
   nir_def *out_pos_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, out_pos_addr)),
      .align_mul = 8);
   nir_def *out_cull_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, out_cull_addr)),
      .align_mul = 8);
   nir_def *out_vp_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, out_vp_idx_addr)),
      .align_mul = 8);
   nir_def *vertex_offset = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, vertex_offset)),
      .align_mul = 4);
   nir_def *inst_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, instance_id)),
      .align_mul = 4);
   nir_def *draw_id = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_poly_pos_params, draw_id)),
      .align_mul = 4);

   nir_def *raw_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd(&b, src_idx_addr,
               nir_u2u64(&b, nir_imul_imm(&b, global_id, sizeof(uint32_t)))),
      .align_mul = 4);
   nir_def *vtx_id = nir_iadd(&b, raw_idx, vertex_offset);

   nir_def *out_pos_ptr = nir_iadd(
      &b, out_pos_base,
      nir_u2u64(&b, nir_imul_imm(&b, global_id, 4 * sizeof(float))));
   nir_def *out_cull_ptr = nir_iadd(
      &b, out_cull_base,
      nir_u2u64(&b, nir_imul_imm(&b, global_id, 8 * sizeof(float))));
   nir_def *out_vp_ptr = nir_iadd(
      &b, out_vp_base,
      nir_u2u64(&b, nir_imul_imm(&b, global_id, sizeof(uint32_t))));

   /* Default gl_Position to (0, 0, 0, 1) and gl_CullDistance[0..7] to 0.0 */
   nir_push_if(&b, nir_ine_imm(&b, out_pos_base, 0));
   nir_store_global(&b,
                    nir_vec4(&b, nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 1.0f)),
                    out_pos_ptr, .align_mul = 16);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, out_cull_base, 0));
   {
      nir_def *z4 = nir_vec4(&b, nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 0.0f),
                             nir_imm_float(&b, 0.0f));
      nir_store_global(&b, z4, out_cull_ptr, .align_mul = 16);
      nir_store_global(&b, z4, nir_iadd_imm(&b, out_cull_ptr, 16),
                       .align_mul = 16);
   }
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, out_vp_base, 0));
   nir_store_global(&b, nir_imm_int(&b, 0), out_vp_ptr, .align_mul = 4);
   nir_pop_if(&b, NULL);

   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, outer_if);

   nir_progress(true, impl, nir_metadata_none);

   struct poly_pos_cs_rewrite_ctx ctx = {
      .params_addr = params_addr,
      .out_pos_base = out_pos_base,
      .out_pos_ptr = out_pos_ptr,
      .out_cull_base = out_cull_base,
      .out_cull_ptr = out_cull_ptr,
      .out_vp_base = out_vp_base,
      .out_vp_ptr = out_vp_ptr,
      .vtx_id = vtx_id,
      .inst_idx = inst_idx,
      .draw_id = draw_id,
      .clip_dist_count = clip_dist_count,
      .cull_dist_count = cull_dist_count,
   };
   nir_shader_intrinsics_pass(nir, poly_pos_cs_rewrite_intr, nir_metadata_none,
                              &ctx);

   return true;
}

/* ============================================================================
 * Valhall CSF Geometry Shader Compute Frontend (PAN_ARCH >= 10)
 *
 * 1. PANVK_VS_VARIANT_GS_IN: lowers VS -> CS storing all written varyings in
 *    compact 16-byte-per-slot layout indexed by (outputs_mask).
 * 2. PANVK_GS_VARIANT_CS: lowers GS -> CS reading VS outputs from vs_out_buf,
 *    running EmitVertex/EndPrimitive with exact strip-to-list winding and
 *    provoking vertex, storing emitted vertices to gs_vtx_buf and primitive
 *    index tuples to gs_prim_idx_buf.
 * 3. PANVK_GS_VARIANT_RAST: hardware MESA_SHADER_VERTEX reading gs_vtx_buf
 *    by gl_VertexIndex and feeding native Valhall IDVS + FS.
 * ============================================================================ */

static uint32_t
gs_slot_byte_offset(uint64_t mask, unsigned loc)
{
   assert(loc < 64 && (mask & BITFIELD64_BIT(loc)));
   return util_bitcount64(mask & BITFIELD64_MASK(loc)) * 16u;
}

struct vs_gs_in_rewrite_ctx {
   nir_def *params_addr;
   nir_def *out_vtx_ptr;
   nir_def *vtx_id;
   nir_def *inst_idx;
   nir_def *draw_id;
   nir_def *view_idx;
   nir_def *per_inst_mask;
   uint64_t outputs_mask;
};

static bool
vs_gs_in_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                              void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_store_per_view_output)
      return false;

   uint64_t *mask = data;
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
   unsigned loc = sem.location + off;
   unsigned comp = nir_intrinsic_component(intr);
   unsigned ncomps = intr->src[0].ssa->num_components;
   unsigned bs = intr->src[0].ssa->bit_size;
   unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
   for (unsigned s = 0; s < nslots; s++) {
      if (loc + s < 64)
         *mask |= BITFIELD64_BIT(loc + s);
   }
   return false;
}

static void
gs_emit_store_slot_val(nir_builder *b, nir_def *slot_base, nir_def *src,
                       unsigned comp, unsigned write_mask, bool high_16bits)
{
   unsigned bs = src->bit_size;
   if (bs == 16) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         if (byte_off + 2u > 16u)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 2);
      }
   } else if (bs == 32) {
      unsigned elem_bytes = 4u;
      if (write_mask == BITFIELD_MASK(src->num_components) &&
          comp * elem_bytes + src->num_components * elem_bytes <= 16u) {
         nir_store_global(b, src, nir_iadd_imm(b, slot_base, comp * elem_bytes),
                          .align_mul = 4);
      } else {
         for (unsigned c = 0; c < src->num_components; c++) {
            if (!(write_mask & BITFIELD_BIT(c)))
               continue;
            unsigned byte_off = (comp + c) * elem_bytes;
            if (byte_off + elem_bytes > 16u)
               continue;
            nir_store_global(b, nir_channel(b, src, c),
                             nir_iadd_imm(b, slot_base, byte_off),
                             .align_mul = 4);
         }
      }
   } else if (bs == 64) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = comp * 4u + c * 8u;
         if (byte_off + 8u > 32u)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 8);
      }
   }
}

static bool
vs_gs_in_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct vs_gs_in_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_raw_vertex_id:
   case nir_intrinsic_load_vertex_id:
      nir_def_replace(&intr->def, ctx->vtx_id);
      return true;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_vertex: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_gs_vs_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, first_vtx);
      return true;
   }
   case nir_intrinsic_load_base_instance: {
      nir_def *base_inst = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_gs_vs_params, base_instance)),
         .align_mul = 4);
      nir_def_replace(&intr->def, base_inst);
      return true;
   }
   case nir_intrinsic_load_vertex_id_zero_base: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panvk_gs_vs_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, nir_isub(b, ctx->vtx_id, first_vtx));
      return true;
   }
   case nir_intrinsic_load_instance_id:
      nir_def_replace(&intr->def, ctx->inst_idx);
      return true;
   case nir_intrinsic_load_draw_id:
      nir_def_replace(&intr->def, ctx->draw_id);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_attr_pan: {
      /* On Valhall compute shaders, LD_ATTR_IMM with FREQUENCY_INSTANCE does
       * not index via src1; emit_vs_attrib uses FREQUENCY_VERTEX when GS is
       * bound, so route inst_idx into src0 for per-instance attributes. */
      nir_def *attr_idx = nir_iand_imm(b, intr->src[2].ssa, 0x1f);
      nir_def *is_per_inst = nir_ine_imm(
         b, nir_iand(b, ctx->per_inst_mask, nir_ishl(b, nir_imm_int(b, 1), attr_idx)),
         0);
      nir_def *idx0 = nir_bcsel(b, is_per_inst, ctx->inst_idx, ctx->vtx_id);
      nir_src_rewrite(&intr->src[0], idx0);
      nir_src_rewrite(&intr->src[1], ctx->inst_idx);
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->outputs_mask & BITFIELD64_BIT(loc))) {
         uint32_t slot_off = gs_slot_byte_offset(ctx->outputs_mask, loc);
         nir_def *slot_base = nir_iadd_imm(b, ctx->out_vtx_ptr, slot_off);
         gs_emit_store_slot_val(b, slot_base, intr->src[0].ssa,
                                nir_intrinsic_component(intr),
                                nir_intrinsic_write_mask(intr),
                                sem.high_16bits);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_vs_to_gs_in_cs(nir_shader *nir, uint64_t *outputs_mask_out)
{
   NIR_PASS(_, nir, nir_lower_returns);

   uint64_t outputs_mask = 0;
   nir_shader_intrinsics_pass(nir, vs_gs_in_collect_outputs_intr,
                              nir_metadata_all, &outputs_mask);
   outputs_mask |= VARYING_BIT_POS;
   *outputs_mask_out = outputs_mask;

   uint32_t out_stride_B = util_bitcount64(outputs_mask) * 16u;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *vpi = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, verts_per_inst)),
      .align_mul = 4);
   nir_def *inst_cnt = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, instance_count)),
      .align_mul = 4);
   nir_def *total_verts = nir_imul(&b, vpi, inst_cnt);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, gid, total_verts));

   nir_def *safe_vpi = nir_umax(&b, vpi, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, gid, safe_vpi);
   nir_def *v_in_inst = nir_umod(&b, gid, safe_vpi);

   nir_def *index_size = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, index_size)),
      .align_mul = 4);
   nir_def *first_index = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, first_index)),
      .align_mul = 4);
   nir_def *vertex_offset = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, vertex_offset)),
      .align_mul = 4);
   nir_def *first_vertex = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, first_vertex)),
      .align_mul = 4);
   nir_def *draw_id = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, draw_id)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, view_index)),
      .align_mul = 4);
   nir_def *restart_en = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, restart_enable)),
      .align_mul = 4);
   nir_def *per_inst_mask = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, per_instance_attrib_mask)),
      .align_mul = 4);
   nir_def *out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_vs_params, out_vtx_buf_addr)),
      .align_mul = 8);

   nir_def *vtx_id_indexed = NULL;
   nir_def *is_restart_indexed = NULL;
   nir_def *vtx_id_direct = NULL;
   nir_push_if(&b, nir_ine_imm(&b, index_size, 0));
   {
      nir_def *ib_addr = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_gs_vs_params, index_buf_addr)),
         .align_mul = 8);
      nir_def *ib_size = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_gs_vs_params, index_buf_size)),
         .align_mul = 4);
      nir_def *byte_off =
         nir_imul(&b, nir_iadd(&b, first_index, v_in_inst), index_size);
      nir_def *in_bounds = nir_ult(&b, byte_off, ib_size);

      nir_def *loaded_ok = NULL;
      nir_def *loaded_oob = NULL;
      nir_push_if(&b, in_bounds);
      {
         nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, byte_off));
         nir_def *idx32 = NULL, *idx_sm = NULL;
         nir_push_if(&b, nir_ieq_imm(&b, index_size, 4));
         {
            idx32 = nir_load_global(&b, 1, 32, ptr, .align_mul = 4);
         }
         nir_push_else(&b, NULL);
         {
            nir_def *idx16 = NULL, *idx8 = NULL;
            nir_push_if(&b, nir_ieq_imm(&b, index_size, 2));
            {
               idx16 = nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2));
            }
            nir_push_else(&b, NULL);
            {
               idx8 = nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1));
            }
            nir_pop_if(&b, NULL);
            idx_sm = nir_if_phi(&b, idx16, idx8);
         }
         nir_pop_if(&b, NULL);
         loaded_ok = nir_if_phi(&b, idx32, idx_sm);
      }
      nir_push_else(&b, NULL);
      {
         loaded_oob = nir_imm_int(&b, 0);
      }
      nir_pop_if(&b, NULL);
      nir_def *raw_idx = nir_if_phi(&b, loaded_ok, loaded_oob);

      nir_def *rst_val = nir_bcsel(
         &b, nir_ieq_imm(&b, index_size, 4), nir_imm_int(&b, 0xffffffffu),
         nir_bcsel(&b, nir_ieq_imm(&b, index_size, 2), nir_imm_int(&b, 0xffffu),
                   nir_imm_int(&b, 0xffu)));
      is_restart_indexed = nir_iand(&b, nir_ine_imm(&b, restart_en, 0),
                                    nir_ieq(&b, raw_idx, rst_val));
      vtx_id_indexed = nir_iadd(&b, raw_idx, vertex_offset);
   }
   nir_def *is_restart_direct = NULL;
   nir_push_else(&b, NULL);
   {
      vtx_id_direct = nir_iadd(&b, first_vertex, v_in_inst);
      is_restart_direct = nir_imm_false(&b);
   }
   nir_pop_if(&b, NULL);
   nir_def *vtx_id = nir_if_phi(&b, vtx_id_indexed, vtx_id_direct);
   nir_def *is_restart = nir_if_phi(&b, is_restart_indexed, is_restart_direct);

   nir_def *out_vtx_ptr = nir_iadd(
      &b, out_buf, nir_imul_imm(&b, nir_u2u64(&b, gid), out_stride_B));

   nir_if *not_restart_if = nir_push_if(&b, nir_inot(&b, is_restart));
   {
      uint32_t pos_off = gs_slot_byte_offset(outputs_mask, VARYING_SLOT_POS);
      nir_store_global(&b,
                       nir_vec4(&b, nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 1.0f)),
                       nir_iadd_imm(&b, out_vtx_ptr, pos_off), .align_mul = 16);

      nir_cf_reinsert(&body, b.cursor);
   }
   nir_pop_if(&b, not_restart_if);
   nir_pop_if(&b, outer_if);

   nir_progress(true, impl, nir_metadata_none);

   struct vs_gs_in_rewrite_ctx ctx = {
      .params_addr = params_addr,
      .out_vtx_ptr = out_vtx_ptr,
      .vtx_id = vtx_id,
      .inst_idx = inst_idx,
      .draw_id = draw_id,
      .view_idx = view_idx,
      .per_inst_mask = per_inst_mask,
      .outputs_mask = outputs_mask,
   };
   nir_shader_intrinsics_pass(nir, vs_gs_in_rewrite_intr, nir_metadata_none,
                              &ctx);
   return true;
}

struct gs_rast_comp_info {
   uint8_t bit_size;
   nir_alu_type base_type;
   bool written;
};

struct gs_rast_slot_info {
   struct gs_rast_comp_info comps[4];
   bool per_primitive;
};

struct gs_output_collect_ctx {
   uint64_t outputs_mask;
   uint32_t rast_stream;
   struct gs_rast_slot_info rast[64][2];
};

static bool
gs_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                        void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_store_per_view_output)
      return false;

   struct gs_output_collect_ctx *ctx = data;
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
   unsigned loc = sem.location + off;
   if (loc >= 64)
      return false;

   ctx->outputs_mask |= BITFIELD64_BIT(loc);

   unsigned comp = nir_intrinsic_component(intr);
   unsigned write_mask = nir_intrinsic_write_mask(intr);
   unsigned bs = intr->src[0].ssa->bit_size;
   nir_alu_type src_type = nir_intrinsic_src_type(intr);
   nir_alu_type base_type = nir_alu_type_get_base_type(src_type);
   unsigned h16 = sem.high_16bits ? 1 : 0;

   for (unsigned c = 0; c < intr->src[0].ssa->num_components; c++) {
      if (!(write_mask & BITFIELD_BIT(c)))
         continue;
      unsigned stream = (sem.gs_streams >> (c * 2)) & 0x3;
      if (ctx->rast_stream != UINT32_MAX && stream != ctx->rast_stream)
         continue;
      if (bs == 64) {
         /* 64-bit component spans two 32-bit components in the varying slot */
         unsigned dst_c = comp + c * 2;
         if (dst_c + 1 < 4 &&
             (stream == 0 || !ctx->rast[loc][0].comps[dst_c].written)) {
            ctx->rast[loc][0].comps[dst_c].written = true;
            ctx->rast[loc][0].comps[dst_c].bit_size = 32;
            ctx->rast[loc][0].comps[dst_c].base_type = nir_type_uint;
            ctx->rast[loc][0].comps[dst_c + 1].written = true;
            ctx->rast[loc][0].comps[dst_c + 1].bit_size = 32;
            ctx->rast[loc][0].comps[dst_c + 1].base_type = nir_type_uint;
         }
      } else {
         unsigned dst_c = comp + c;
         if (dst_c < 4 &&
             (stream == 0 || !ctx->rast[loc][h16].comps[dst_c].written)) {
            ctx->rast[loc][h16].comps[dst_c].written = true;
            ctx->rast[loc][h16].comps[dst_c].bit_size = bs;
            ctx->rast[loc][h16].comps[dst_c].base_type =
               base_type ? base_type : nir_type_uint;
         }
      }
   }
   return false;
}

static nir_def *
gs_compute_input_vertex_in_inst(nir_builder *b, nir_def *topo, nir_def *prim,
                                nir_def *vert, nir_def *num_prims,
                                nir_def *flatshade_first)
{
   /* Default: LIST (POINTS, LINES, TRIANGLES, LINES_ADJ, TRIANGLES_ADJ) */
   nir_def *vpp = nir_imm_int(b, 1);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES), nir_imm_int(b, 2), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES), nir_imm_int(b, 3), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES_ADJACENCY), nir_imm_int(b, 4), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES_ADJACENCY), nir_imm_int(b, 6), vpp);
   nir_def *res = nir_iadd(b, nir_imul(b, prim, vpp), vert);

   /* LINE_STRIP / LINE_STRIP_ADJACENCY: prim + vert */
   nir_def *is_lstrip =
      nir_ior(b, nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP),
              nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY));
   res = nir_bcsel(b, is_lstrip, nir_iadd(b, prim, vert), res);

   /* TRIANGLE_STRIP */
   nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, prim, 1), 0);
   nir_def *fsf = nir_ine_imm(b, flatshade_first, 0);
   nir_def *pv = nir_bcsel(b, fsf, nir_imm_int(b, 0), nir_imm_int(b, 2));
   nir_def *ts_v = nir_bcsel(
      b, nir_ior(b, nir_inot(b, odd), nir_ieq(b, vert, pv)), vert,
      nir_isub(b, nir_isub(b, nir_imm_int(b, 3), pv), vert));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_STRIP),
                   nir_iadd(b, prim, ts_v), res);

   /* TRIANGLE_FAN */
   nir_def *tf_rot = nir_bcsel(
      b, fsf,
      nir_bcsel(b, nir_ieq_imm(b, vert, 2), nir_imm_int(b, 0),
                nir_iadd_imm(b, vert, 1)),
      vert);
   nir_def *tf_v = nir_bcsel(b, nir_ieq_imm(b, tf_rot, 0), nir_imm_int(b, 0),
                             nir_iadd(b, prim, tf_rot));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_FAN), tf_v, res);

   /* TRIANGLE_STRIP_ADJACENCY (Vulkan spec §20.1.11 / poly/prim.h) */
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

struct gs_cs_rewrite_ctx {
   nir_def *gid;
   nir_def *invocation_id;
   nir_def *prim_global;
   nir_def *inst_idx;
   nir_def *prim_id_in;
   nir_def *user_prim_id_in;
   nir_def *prims_per_inst;
   nir_def *verts_per_inst;
   nir_def *topo_mode;
   nir_def *has_restart_list;
   nir_def *flatshade_first;
   nir_def *view_idx;
   nir_def *in_vpp;
   nir_def *vs_out_buf;
   nir_def *vs_outputs_mask;
   nir_def *vs_out_stride_B;
   nir_def *in_prim_idx_addr;
   nir_def *gs_vtx_buf[PANVK_MAX_XFB_STREAMS];
   nir_def *gs_prim_idx_buf[PANVK_MAX_XFB_STREAMS];

   nir_variable *var_emitted_verts[PANVK_MAX_XFB_STREAMS];
   nir_variable *var_emitted_prims[PANVK_MAX_XFB_STREAMS];
   nir_variable *var_vtx_in_strip[PANVK_MAX_XFB_STREAMS];
   nir_variable *var_prev0[PANVK_MAX_XFB_STREAMS];
   nir_variable *var_prev1[PANVK_MAX_XFB_STREAMS];

   uint64_t gs_outputs_mask;
   uint32_t gs_out_stride_B;
   uint32_t max_vertices;
   uint32_t max_out_prims;
   uint8_t active_stream_mask;
   enum mesa_prim output_prim;
};

static bool
gs_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct gs_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_invocation_id:
      nir_def_replace(&intr->def, ctx->invocation_id);
      return true;
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->user_prim_id_in);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_in_prim = intr->src[0].ssa;
      nir_def *off_slots = intr->src[1].ssa;
      nir_def *loc = nir_iadd_imm(b, off_slots, sem.location);

      /* Map (prim_global, vtx_in_prim) -> vs_out_buf slot index */
      nir_def *vs_slot_restart = NULL;
      nir_def *vs_slot_direct = NULL;
      nir_push_if(b, nir_ine_imm(b, ctx->has_restart_list, 0));
      {
         nir_def *idx_pos =
            nir_iadd(b, nir_imul(b, ctx->prim_global, ctx->in_vpp), vtx_in_prim);
         vs_slot_restart = nir_load_global(
            b, 1, 32,
            nir_iadd(b, ctx->in_prim_idx_addr,
                     nir_u2u64(b, nir_ishl_imm(b, idx_pos, 2))),
            .align_mul = 4);
      }
      nir_push_else(b, NULL);
      {
         nir_def *v_in_inst = gs_compute_input_vertex_in_inst(
            b, ctx->topo_mode, ctx->prim_id_in, vtx_in_prim,
            ctx->prims_per_inst, ctx->flatshade_first);
         vs_slot_direct =
            nir_iadd(b, nir_imul(b, ctx->inst_idx, ctx->verts_per_inst),
                     v_in_inst);
      }
      nir_pop_if(b, NULL);
      nir_def *vs_slot = nir_if_phi(b, vs_slot_restart, vs_slot_direct);

      /* Check if VS wrote this slot; compute compact slot index via bitcount */
      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->vs_outputs_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_present = NULL;
      nir_def *val_missing = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below_mask =
            nir_iand(b, ctx->vs_outputs_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *lo = nir_unpack_64_2x32_split_x(b, below_mask);
         nir_def *hi = nir_unpack_64_2x32_split_y(b, below_mask);
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, lo), nir_bit_count(b, hi));
         nir_def *vtx_base = nir_iadd(
            b, ctx->vs_out_buf,
            nir_imul(b, nir_u2u64(b, vs_slot), nir_u2u64(b, ctx->vs_out_stride_B)));
         nir_def *slot_base =
            nir_iadd(b, vtx_base, nir_u2u64(b, nir_ishl_imm(b, slot_idx, 4)));

         if (bs == 16) {
            nir_def *chans[4];
            for (unsigned c = 0; c < ncomps; c++) {
               unsigned byte_off = (comp + c) * 4u + (sem.high_16bits ? 2u : 0u);
               chans[c] = nir_load_global(b, 1, 16,
                                          nir_iadd_imm(b, slot_base, byte_off),
                                          .align_mul = 2);
            }
            val_present = nir_vec(b, chans, ncomps);
         } else if (bs == 32) {
            val_present = nir_load_global(
               b, ncomps, 32, nir_iadd_imm(b, slot_base, comp * 4u),
               .align_mul = 4);
         } else {
            val_present = nir_load_global(
               b, ncomps, 64, nir_iadd_imm(b, slot_base, comp * 4u),
               .align_mul = 8);
         }
      }
      nir_push_else(b, NULL);
      {
         val_missing = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def *val = nir_if_phi(b, val_present, val_missing);
      nir_def_replace(&intr->def, val);
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->gs_outputs_mask & BITFIELD64_BIT(loc))) {
         unsigned comp = nir_intrinsic_component(intr);
         unsigned wmask = nir_intrinsic_write_mask(intr);
         uint32_t slot_off = gs_slot_byte_offset(ctx->gs_outputs_mask, loc);
         for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
            if (!(ctx->active_stream_mask & BITFIELD_BIT(s)))
               continue;
            unsigned smask = 0;
            u_foreach_bit(c, wmask) {
               unsigned cs = (sem.gs_streams >> (2u * c)) & 3u;
               if (cs == s)
                  smask |= BITFIELD_BIT(c);
            }
            if (!smask)
               continue;
            nir_def *ev = nir_load_var(b, ctx->var_emitted_verts[s]);
            nir_if *nif = nir_push_if(b, nir_ult_imm(b, ev, ctx->max_vertices));
            {
               nir_def *vtx_idx =
                  nir_iadd(b, nir_imul_imm(b, ctx->gid, ctx->max_vertices), ev);
               nir_def *slot_base = nir_iadd_imm(
                  b,
                  nir_iadd(b, ctx->gs_vtx_buf[s],
                           nir_imul_imm(b, nir_u2u64(b, vtx_idx),
                                        ctx->gs_out_stride_B)),
                  slot_off);
               gs_emit_store_slot_val(b, slot_base, intr->src[0].ssa,
                                      comp, smask, sem.high_16bits);
            }
            nir_pop_if(b, nif);
         }
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_emit_vertex: {
      unsigned stream = nir_intrinsic_stream_id(intr);
      if (stream < PANVK_MAX_XFB_STREAMS &&
          (ctx->active_stream_mask & BITFIELD_BIT(stream)) &&
          ctx->max_vertices > 0 && ctx->max_out_prims > 0) {
         nir_def *ev = nir_load_var(b, ctx->var_emitted_verts[stream]);
         nir_if *nif = nir_push_if(b, nir_ult_imm(b, ev, ctx->max_vertices));
         {
            nir_def *cur_vtx =
               nir_iadd(b, nir_imul_imm(b, ctx->gid, ctx->max_vertices), ev);
            nir_def *vis = nir_load_var(b, ctx->var_vtx_in_strip[stream]);
            nir_def *ep = nir_load_var(b, ctx->var_emitted_prims[stream]);

            if (ctx->output_prim == MESA_PRIM_POINTS) {
               nir_def *p_slot = nir_iadd(
                  b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
               nir_store_global(
                  b, cur_vtx,
                  nir_iadd(b, ctx->gs_prim_idx_buf[stream],
                           nir_u2u64(b, nir_ishl_imm(b, p_slot, 2))),
                  .align_mul = 4);
               nir_store_var(b, ctx->var_emitted_prims[stream],
                             nir_iadd_imm(b, ep, 1), 0x1);
            } else if (ctx->output_prim == MESA_PRIM_LINE_STRIP) {
               nir_if *emit_if = nir_push_if(b, nir_uge_imm(b, vis, 1));
               {
                  nir_def *p0 = nir_load_var(b, ctx->var_prev0[stream]);
                  nir_def *p_slot = nir_iadd(
                     b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
                  nir_def *dst = nir_iadd(
                     b, ctx->gs_prim_idx_buf[stream],
                     nir_u2u64(b, nir_imul_imm(b, p_slot, 2u * sizeof(uint32_t))));
                  nir_store_global(b, nir_vec2(b, p0, cur_vtx), dst,
                                   .align_mul = 4);
                  nir_store_var(b, ctx->var_emitted_prims[stream],
                                nir_iadd_imm(b, ep, 1), 0x1);
               }
               nir_pop_if(b, emit_if);
               nir_store_var(b, ctx->var_prev0[stream], cur_vtx, 0x1);
            } else {
               /* MESA_PRIM_TRIANGLE_STRIP */
               nir_if *emit_if = nir_push_if(b, nir_uge_imm(b, vis, 2));
               {
                  nir_def *p0 = nir_load_var(b, ctx->var_prev0[stream]);
                  nir_def *p1 = nir_load_var(b, ctx->var_prev1[stream]);
                  nir_def *odd =
                     nir_ine_imm(b, nir_iand_imm(b, nir_iadd_imm(b, vis, -2), 1), 0);
                  nir_def *fsf = nir_ine_imm(b, ctx->flatshade_first, 0);
                  nir_def *v0 =
                     nir_bcsel(b, nir_iand(b, odd, nir_inot(b, fsf)), p1, p0);
                  nir_def *v1 =
                     nir_bcsel(b, odd, nir_bcsel(b, fsf, cur_vtx, p0), p1);
                  nir_def *v2 =
                     nir_bcsel(b, nir_iand(b, odd, fsf), p1, cur_vtx);
                  nir_def *p_slot = nir_iadd(
                     b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
                  nir_def *dst = nir_iadd(
                     b, ctx->gs_prim_idx_buf[stream],
                     nir_u2u64(b, nir_imul_imm(b, p_slot, 3u * sizeof(uint32_t))));
                  nir_store_global(b, nir_vec3(b, v0, v1, v2), dst,
                                   .align_mul = 4);
                  nir_store_var(b, ctx->var_emitted_prims[stream],
                                nir_iadd_imm(b, ep, 1), 0x1);
               }
               nir_pop_if(b, emit_if);
               nir_store_var(b, ctx->var_prev0[stream],
                             nir_load_var(b, ctx->var_prev1[stream]), 0x1);
               nir_store_var(b, ctx->var_prev1[stream], cur_vtx, 0x1);
            }

            nir_store_var(b, ctx->var_emitted_verts[stream],
                          nir_iadd_imm(b, ev, 1), 0x1);
            nir_store_var(b, ctx->var_vtx_in_strip[stream],
                          nir_iadd_imm(b, vis, 1), 0x1);
         }
         nir_pop_if(b, nif);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_end_primitive: {
      unsigned stream = nir_intrinsic_stream_id(intr);
      if (stream < PANVK_MAX_XFB_STREAMS &&
          (ctx->active_stream_mask & BITFIELD_BIT(stream)))
         nir_store_var(b, ctx->var_vtx_in_strip[stream], nir_imm_int(b, 0), 0x1);
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_gs_to_cs(nir_shader *nir, uint64_t gs_outputs_mask,
                         uint32_t gs_out_stride_B, uint32_t max_vertices,
                         uint32_t max_out_prims, enum mesa_prim output_prim,
                         uint32_t invocations, uint8_t active_stream_mask)
{
   NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   const struct glsl_type *u32_t = glsl_uint_type();
   nir_variable *var_ev[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_ep[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_vis[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_p0[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_p1[PANVK_MAX_XFB_STREAMS] = { NULL };
   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      var_ev[s] = nir_local_variable_create(impl, u32_t, "gs_ev");
      var_ep[s] = nir_local_variable_create(impl, u32_t, "gs_ep");
      var_vis[s] = nir_local_variable_create(impl, u32_t, "gs_vis");
      var_p0[s] = nir_local_variable_create(impl, u32_t, "gs_p0");
      var_p1[s] = nir_local_variable_create(impl, u32_t, "gs_p1");
   }

   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *total_inv = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, total_invocations)),
      .align_mul = 4);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, gid, total_inv));

   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      nir_store_var(&b, var_ev[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_ep[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_vis[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_p0[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_p1[s], nir_imm_int(&b, 0), 0x1);
   }

   nir_def *vs_out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, vs_out_buf_addr)),
      .align_mul = 8);
   nir_def *vs_outputs_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, vs_outputs_mask)),
      .align_mul = 8);
   nir_def *in_prim_idx_addr = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, in_prim_idx_addr)),
      .align_mul = 8);
   nir_def *gs_vtx_buf_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, gs_vtx_buf_addr)),
      .align_mul = 8);
   nir_def *gs_prim_idx_buf_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, gs_prim_idx_addr)),
      .align_mul = 8);
   nir_def *gs_prim_counts_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, gs_prim_counts_addr)),
      .align_mul = 8);
   nir_def *gs_vtx_buf[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_def *gs_prim_idx_buf[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_def *gs_prim_counts_addr[PANVK_MAX_XFB_STREAMS] = { NULL };
   nir_def *stream_vtx_stride = NULL;
   nir_def *stream_pidx_stride = NULL;
   nir_def *stream_pcnt_stride = NULL;
   if (active_stream_mask & ~1u) {
      stream_vtx_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_gs_exec_params, stream_vtx_stride_B)),
         .align_mul = 8);
      stream_pidx_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_gs_exec_params, stream_pidx_stride_B)),
         .align_mul = 8);
      stream_pcnt_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panvk_gs_exec_params, stream_pcnt_stride_B)),
         .align_mul = 8);
   }
   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      if (s == 0) {
         gs_vtx_buf[s] = gs_vtx_buf_base;
         gs_prim_idx_buf[s] = gs_prim_idx_buf_base;
         gs_prim_counts_addr[s] = gs_prim_counts_base;
      } else {
         gs_vtx_buf[s] = nir_iadd(
            &b, gs_vtx_buf_base, nir_imul_imm(&b, stream_vtx_stride, s));
         gs_prim_idx_buf[s] = nir_iadd(
            &b, gs_prim_idx_buf_base, nir_imul_imm(&b, stream_pidx_stride, s));
         gs_prim_counts_addr[s] = nir_iadd(
            &b, gs_prim_counts_base, nir_imul_imm(&b, stream_pcnt_stride, s));
      }
   }
   nir_def *vs_out_stride_B = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, vs_out_stride_B)),
      .align_mul = 4);
   nir_def *prims_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, prims_per_inst)),
      .align_mul = 4);
   nir_def *topo_mode = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, topo_mode)),
      .align_mul = 4);
   nir_def *has_restart_list = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, has_restart_list)),
      .align_mul = 4);
   nir_def *flatshade_first = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, flatshade_first)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, view_index)),
      .align_mul = 4);
   nir_def *in_vpp = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, in_verts_per_prim)),
      .align_mul = 4);
   nir_def *verts_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, verts_per_inst)),
      .align_mul = 4);

   nir_def *invocation_id =
      invocations > 1 ? nir_umod_imm(&b, gid, invocations) : nir_imm_int(&b, 0);
   nir_def *prim_global =
      invocations > 1 ? nir_udiv_imm(&b, gid, invocations) : gid;
   nir_def *safe_ppi = nir_umax(&b, prims_per_inst, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, prim_global, safe_ppi);
   nir_def *prim_id_in = nir_umod(&b, prim_global, safe_ppi);

   nir_def *tess_prim_id_mode = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panvk_gs_exec_params, tess_prim_id_mode)),
      .align_mul = 4);
   nir_def *pid_tess = NULL, *pid_reg = NULL;
   nir_push_if(&b, nir_ine_imm(&b, tess_prim_id_mode, 0));
   {
      nir_def *tess_ib = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, in_prim_idx_addr,
                      offsetof(struct panlib_tess_params, poly.index_buffer)),
         .align_mul = 8);
      nir_def *tess_ppi = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, in_prim_idx_addr,
                      offsetof(struct panlib_tess_params, poly.patches_per_instance)),
         .align_mul = 4);
      nir_def *v0 = nir_imul(&b, prim_id_in, in_vpp);
      nir_def *raw_id = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, tess_ib, nir_u2u64(&b, nir_ishl_imm(&b, v0, 2))),
         .align_mul = 4);
      nir_def *patch_global = nir_ushr_imm(&b, raw_id, 13);
      nir_def *safe_tppi = nir_umax(&b, tess_ppi, nir_imm_int(&b, 1));
      pid_tess = nir_umod(&b, patch_global, safe_tppi);
   }
   nir_push_else(&b, NULL);
   {
      pid_reg = prim_id_in;
   }
   nir_pop_if(&b, NULL);
   nir_def *user_prim_id_in = nir_if_phi(&b, pid_tess, pid_reg);

   nir_cf_reinsert(&body, b.cursor);
   b.cursor = nir_after_cf_list(&outer_if->then_list);

   /* Store final emitted primitive count for each active stream */
   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      nir_def *final_ep = nir_load_var(&b, var_ep[s]);
      nir_store_global(
         &b, final_ep,
         nir_iadd(&b, gs_prim_counts_addr[s],
                  nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
   }

   nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct gs_cs_rewrite_ctx ctx = {
      .gid = gid,
      .invocation_id = invocation_id,
      .prim_global = prim_global,
      .inst_idx = inst_idx,
      .prim_id_in = prim_id_in,
      .user_prim_id_in = user_prim_id_in,
      .prims_per_inst = prims_per_inst,
      .verts_per_inst = verts_per_inst,
      .topo_mode = topo_mode,
      .has_restart_list = has_restart_list,
      .flatshade_first = flatshade_first,
      .view_idx = view_idx,
      .in_vpp = in_vpp,
      .vs_out_buf = vs_out_buf,
      .vs_outputs_mask = vs_outputs_mask,
      .vs_out_stride_B = vs_out_stride_B,
      .in_prim_idx_addr = in_prim_idx_addr,
      .gs_outputs_mask = gs_outputs_mask,
      .gs_out_stride_B = gs_out_stride_B,
      .max_vertices = max_vertices,
      .max_out_prims = max_out_prims,
      .active_stream_mask = active_stream_mask,
      .output_prim = output_prim,
   };
   for (unsigned s = 0; s < PANVK_MAX_XFB_STREAMS; s++) {
      ctx.gs_vtx_buf[s] = gs_vtx_buf[s];
      ctx.gs_prim_idx_buf[s] = gs_prim_idx_buf[s];
      ctx.var_emitted_verts[s] = var_ev[s];
      ctx.var_emitted_prims[s] = var_ep[s];
      ctx.var_vtx_in_strip[s] = var_vis[s];
      ctx.var_prev0[s] = var_p0[s];
      ctx.var_prev1[s] = var_p1[s];
   }
   nir_shader_intrinsics_pass(nir, gs_cs_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

static nir_shader *
panvk_build_gs_rast_vs(const struct gs_output_collect_ctx *collect,
                       uint32_t gs_out_stride_B, uint8_t clip_dist_count,
                       uint8_t cull_dist_count, bool writes_psiz,
                       bool writes_layer, bool writes_prim_id,
                       bool multiview)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_VERTEX, false),
      "panvk_gs_rast_vs");
   nir_shader *nir = b.shader;
   nir->info.io_lowered = true;
   nir->info.clip_distance_array_size = clip_dist_count;
   nir->info.cull_distance_array_size = cull_dist_count;

   nir_def *vtx_idx = nir_load_vertex_id(&b);
   nir_def *gs_out_buf = load_sysval(&b, graphics, 64, vs.gs_out_buf);
   nir_def *vtx_base = nir_iadd(
      &b, gs_out_buf, nir_imul_imm(&b, nir_u2u64(&b, vtx_idx), gs_out_stride_B));

   unsigned drv_loc = 0;

   /* Always emit VARYING_SLOT_POS */
   {
      nir_def *pos;
      if (collect->outputs_mask & VARYING_BIT_POS) {
         uint32_t off = gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_POS);
         pos = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, vtx_base, off),
                               .align_mul = 16);
      } else {
         pos = nir_vec4(&b, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 0.0f),
                        nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
      }
      nir_io_semantics sem = {
         .location = VARYING_SLOT_POS,
         .num_slots = 1,
      };
      nir_store_output(&b, pos, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0xf,
                       .src_type = nir_type_float32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_POS;
   }

   if (writes_psiz && (collect->outputs_mask & VARYING_BIT_PSIZ)) {
      uint32_t off = gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_PSIZ);
      nir_def *psiz = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                      .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_PSIZ,
         .num_slots = 1,
      };
      nir_store_output(&b, psiz, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_float32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_PSIZ;
   }

   if (multiview) {
      nir_def *gs_params = load_sysval(&b, graphics, 64, vs.xfb_params);
      nir_def *layer = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, gs_params,
                      offsetof(struct panvk_gs_exec_params, view_index)),
         .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_LAYER,
         .num_slots = 1,
      };
      nir_store_output(&b, layer, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_LAYER;
   } else if (writes_layer && (collect->outputs_mask & VARYING_BIT_LAYER)) {
      uint32_t off = gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_LAYER);
      nir_def *layer = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                       .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_LAYER,
         .num_slots = 1,
      };
      nir_store_output(&b, layer, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_LAYER;
   }

   if (writes_prim_id && (collect->outputs_mask & VARYING_BIT_PRIMITIVE_ID)) {
      uint32_t off =
         gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_PRIMITIVE_ID);
      nir_def *pid = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                     .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_PRIMITIVE_ID,
         .num_slots = 1,
      };
      nir_store_output(&b, pid, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_PRIMITIVE_ID;
   }

   /* Clip and cull distances (VARYING_SLOT_CLIP_DIST0/1, CULL_DIST0/1).
    * Emit all written components so FS can read both gl_ClipDistance and
    * gl_CullDistance (even when cull distances are packed into CLIP_DIST). */
   if (clip_dist_count > 0 || cull_dist_count > 0) {
      static const unsigned dist_locs[4] = {
         VARYING_SLOT_CLIP_DIST0,
         VARYING_SLOT_CLIP_DIST1,
         VARYING_SLOT_CULL_DIST0,
         VARYING_SLOT_CULL_DIST1,
      };
      for (unsigned di = 0; di < ARRAY_SIZE(dist_locs); di++) {
         unsigned loc = dist_locs[di];
         if (!(collect->outputs_mask & BITFIELD64_BIT(loc)))
            continue;
         uint8_t wmask = 0;
         for (unsigned c = 0; c < 4; c++) {
            if (collect->rast[loc][0].comps[c].written)
               wmask |= BITFIELD_BIT(c);
         }
         unsigned count = util_last_bit(wmask);
         if (!count)
            continue;
         uint32_t off = gs_slot_byte_offset(collect->outputs_mask, loc);
         nir_def *val = nir_load_global(&b, count, 32,
                                        nir_iadd_imm(&b, vtx_base, off),
                                        .align_mul = 4);
         nir_io_semantics sem = {
            .location = loc,
            .num_slots = 1,
         };
         nir_store_output(&b, val, nir_imm_int(&b, 0),
                          .base = drv_loc++,
                          .write_mask = BITFIELD_MASK(count),
                          .src_type = nir_type_float32,
                          .io_semantics = sem);
         nir->info.outputs_written |= BITFIELD64_BIT(loc);
      }
   }

   /* Generic varyings (VARYING_SLOT_VAR0 .. VARYING_SLOT_VAR31) */
   for (unsigned loc = VARYING_SLOT_VAR0; loc < 64; loc++) {
      if (!(collect->outputs_mask & BITFIELD64_BIT(loc)))
         continue;
      uint32_t slot_off = gs_slot_byte_offset(collect->outputs_mask, loc);
      nir_def *slot_base = nir_iadd_imm(&b, vtx_base, slot_off);
      bool emitted_any = false;
      unsigned slot_drv = drv_loc;

      for (unsigned h16 = 0; h16 < 2; h16++) {
         const struct gs_rast_slot_info *si = &collect->rast[loc][h16];
         unsigned c = 0;
         while (c < 4) {
            if (!si->comps[c].written) {
               c++;
               continue;
            }
            unsigned bs = si->comps[c].bit_size;
            nir_alu_type bt = si->comps[c].base_type;
            unsigned run = 1;
            while (c + run < 4 && si->comps[c + run].written &&
                   si->comps[c + run].bit_size == bs &&
                   si->comps[c + run].base_type == bt) {
               run++;
            }
            nir_def *val;
            if (bs == 16) {
               nir_def *chans[4];
               for (unsigned j = 0; j < run; j++) {
                  unsigned boff = (c + j) * 4u + (h16 ? 2u : 0u);
                  chans[j] = nir_load_global(&b, 1, 16,
                                             nir_iadd_imm(&b, slot_base, boff),
                                             .align_mul = 2);
               }
               val = nir_vec(&b, chans, run);
            } else {
               val = nir_load_global(&b, run, 32,
                                     nir_iadd_imm(&b, slot_base, c * 4u),
                                     .align_mul = 4);
            }
            nir_io_semantics sem = {
               .location = loc,
               .num_slots = 1,
               .high_16bits = h16 != 0,
            };
            nir_store_output(&b, val, nir_imm_int(&b, 0),
                             .base = slot_drv,
                             .component = c,
                             .write_mask = BITFIELD_MASK(run),
                             .src_type = bt | bs,
                             .io_semantics = sem);
            emitted_any = true;
            c += run;
         }
      }
      if (emitted_any) {
         drv_loc++;
         nir->info.outputs_written |= BITFIELD64_BIT(loc);
      }
   }

   nir->num_outputs = drv_loc;
   return nir;
}

static nir_def *
tess_emit_load_slot_val(nir_builder *b, nir_def *slot_base, unsigned ncomps,
                        unsigned bs, unsigned comp, bool high_16bits)
{
   if (bs == 16) {
      nir_def *chans[4];
      for (unsigned c = 0; c < ncomps; c++) {
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         chans[c] = nir_load_global(b, 1, 16,
                                    nir_iadd_imm(b, slot_base, byte_off),
                                    .align_mul = 2);
      }
      return nir_vec(b, chans, ncomps);
   } else if (bs == 32) {
      return nir_load_global(b, ncomps, 32,
                             nir_iadd_imm(b, slot_base, comp * 4u),
                             .align_mul = 4);
   } else {
      nir_def *chans[4];
      for (unsigned c = 0; c < ncomps; c++) {
         unsigned byte_off = comp * 4u + c * 8u;
         chans[c] = nir_load_global(b, 1, 64,
                                    nir_iadd_imm(b, slot_base, byte_off),
                                    .align_mul = 8);
      }
      return nir_vec(b, chans, ncomps);
   }
}

static void
tess_emit_store_slot_val_max(nir_builder *b, nir_def *slot_base, nir_def *src,
                             unsigned comp, unsigned write_mask,
                             bool high_16bits, unsigned max_bytes)
{
   unsigned bs = src->bit_size;
   if (bs == 16) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         if (byte_off + 2u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 2);
      }
   } else if (bs == 32) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u;
         if (byte_off + 4u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 4);
      }
   } else if (bs == 64) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = comp * 4u + c * 8u;
         if (byte_off + 8u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 8);
      }
   }
}

struct tcs_output_collect_ctx {
   uint64_t per_vtx_mask;
   uint32_t nr_patch_out;
};

static bool
tcs_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                         void *data)
{
   struct tcs_output_collect_ctx *ctx = data;
   if (intr->intrinsic == nir_intrinsic_store_per_vertex_output ||
       intr->intrinsic == nir_intrinsic_load_per_vertex_output) {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_src *off_src = nir_get_io_offset_src(intr);
      unsigned comp = nir_intrinsic_component(intr);
      unsigned ncomps = intr->intrinsic == nir_intrinsic_store_per_vertex_output
                           ? intr->src[0].ssa->num_components
                           : intr->def.num_components;
      unsigned bs = intr->intrinsic == nir_intrinsic_store_per_vertex_output
                       ? intr->src[0].ssa->bit_size
                       : intr->def.bit_size;
      unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
      if (nir_src_is_const(*off_src)) {
         unsigned base_loc = sem.location + nir_src_as_uint(*off_src);
         for (unsigned s = 0; s < nslots; s++) {
            unsigned loc = base_loc + s;
            if (loc < 64 && loc != VARYING_SLOT_TESS_LEVEL_OUTER &&
                loc != VARYING_SLOT_TESS_LEVEL_INNER &&
                loc != VARYING_SLOT_BOUNDING_BOX0 &&
                loc != VARYING_SLOT_BOUNDING_BOX1)
               ctx->per_vtx_mask |= BITFIELD64_BIT(loc);
         }
      } else {
         unsigned total_slots = MAX2(sem.num_slots, nslots);
         for (unsigned s = 0; s < total_slots; s++) {
            unsigned loc = sem.location + s;
            if (loc < 64)
               ctx->per_vtx_mask |= BITFIELD64_BIT(loc);
         }
      }
   } else if (intr->intrinsic == nir_intrinsic_store_output ||
              intr->intrinsic == nir_intrinsic_load_output) {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_src *off_src = nir_get_io_offset_src(intr);
         unsigned comp = nir_intrinsic_component(intr);
         unsigned ncomps = intr->intrinsic == nir_intrinsic_store_output
                              ? intr->src[0].ssa->num_components
                              : intr->def.num_components;
         unsigned bs = intr->intrinsic == nir_intrinsic_store_output
                          ? intr->src[0].ssa->bit_size
                          : intr->def.bit_size;
         unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
         unsigned end_slot = nir_src_is_const(*off_src)
                                ? (sem.location - VARYING_SLOT_PATCH0 +
                                   nir_src_as_uint(*off_src) + nslots)
                                : (sem.location - VARYING_SLOT_PATCH0 +
                                   MAX2(sem.num_slots, nslots));
         ctx->nr_patch_out = MAX2(ctx->nr_patch_out, MIN2(end_slot, 32u));
      }
   }
   return false;
}

struct tcs_cs_rewrite_ctx {
   nir_def *inv_id;
   nir_def *prim_id;
   nir_def *inst_idx;
   nir_def *in_patch_sz;
   nir_def *verts_per_inst;
   nir_def *view_idx;
   nir_def *vs_out_buf;
   nir_def *vs_outputs_mask;
   nir_def *vs_out_stride_B;
   nir_def *patch_out_base;
   uint64_t per_vtx_mask;
   uint32_t nr_patch_out;
   uint32_t vtx_slots;
};

static nir_def *
tcs_compute_per_vtx_slot_base(nir_builder *b, struct tcs_cs_rewrite_ctx *ctx,
                              nir_def *vtx_idx, nir_def *loc_ssa,
                              nir_def **in_mask_out)
{
   nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc_ssa);
   nir_def *mask64 = nir_imm_int64(b, ctx->per_vtx_mask);
   *in_mask_out = nir_iand(
      b, nir_ult_imm(b, loc_ssa, 64),
      nir_ine_imm(b, nir_iand(b, mask64, loc_bit), 0));

   nir_def *below = nir_iand(b, mask64, nir_iadd_imm(b, loc_bit, -1));
   nir_def *slot_idx =
      nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
               nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
   uint32_t vtx_base_B = (6u + 4u * ctx->nr_patch_out) * 4u;
   nir_def *slot_off_B = nir_ishl_imm(
      b, nir_iadd(b, nir_imul_imm(b, vtx_idx, ctx->vtx_slots), slot_idx), 4);
   return nir_iadd(b, nir_iadd_imm(b, ctx->patch_out_base, vtx_base_B),
                   nir_u2u64(b, slot_off_B));
}

static bool
tcs_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct tcs_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_invocation_id:
      nir_def_replace(&intr->def, ctx->inv_id);
      return true;
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->prim_id);
      return true;
   case nir_intrinsic_load_patch_vertices_in:
      nir_def_replace(&intr->def, ctx->in_patch_sz);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_tess_level_outer:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 4, 32, ctx->patch_out_base,
                                      .align_mul = 16));
      return true;
   case nir_intrinsic_load_tess_level_inner:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 2, 32,
                                      nir_iadd_imm(b, ctx->patch_out_base, 16),
                                      .align_mul = 4));
      return true;
   case nir_intrinsic_barrier: {
      nir_variable_mode modes = nir_intrinsic_memory_modes(intr);
      if (modes & nir_var_shader_out) {
         modes = (modes & ~nir_var_shader_out) | nir_var_mem_global;
         nir_intrinsic_set_memory_modes(intr, modes);
         if (nir_intrinsic_memory_scope(intr) < SCOPE_WORKGROUP)
            nir_intrinsic_set_memory_scope(intr, SCOPE_WORKGROUP);
         if (nir_intrinsic_memory_semantics(intr) == 0)
            nir_intrinsic_set_memory_semantics(
               intr, NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE);
         return true;
      }
      return false;
   }
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_in_patch = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *vs_slot = nir_iadd(
         b, nir_imul(b, ctx->inst_idx, ctx->verts_per_inst),
         nir_iadd(b, nir_imul(b, ctx->prim_id, ctx->in_patch_sz), vtx_in_patch));

      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->vs_outputs_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_present = NULL, *val_missing = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below =
            nir_iand(b, ctx->vs_outputs_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
                     nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
         nir_def *vtx_base = nir_iadd(
            b, ctx->vs_out_buf,
            nir_imul(b, nir_u2u64(b, vs_slot), nir_u2u64(b, ctx->vs_out_stride_B)));
         nir_def *slot_base =
            nir_iadd(b, vtx_base, nir_u2u64(b, nir_ishl_imm(b, slot_idx, 4)));
         val_present = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                               sem.high_16bits);
      }
      nir_push_else(b, NULL);
      {
         val_missing = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_present, val_missing));
      return true;
   }
   case nir_intrinsic_load_per_vertex_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *in_mask = NULL;
      nir_def *slot_base =
         tcs_compute_per_vtx_slot_base(b, ctx, vtx_idx, loc, &in_mask);
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);
      nir_def *val_ok = NULL, *val_z = NULL;
      nir_push_if(b, in_mask);
      val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                       sem.high_16bits);
      nir_push_else(b, NULL);
      val_z = nir_imm_zero(b, ncomps, bs);
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      return true;
   }
   case nir_intrinsic_store_per_vertex_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[1].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[2].ssa, sem.location);
      nir_def *in_mask = NULL;
      nir_def *slot_base =
         tcs_compute_per_vtx_slot_base(b, ctx, vtx_idx, loc, &in_mask);
      nir_push_if(b, in_mask);
      tess_emit_store_slot_val_max(b, slot_base, intr->src[0].ssa,
                                   nir_intrinsic_component(intr),
                                   nir_intrinsic_write_mask(intr),
                                   sem.high_16bits, 32u);
      nir_pop_if(b, NULL);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_load_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[0].ssa;
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);
      nir_def *slot_base = NULL;
      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         slot_base = ctx->patch_out_base;
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         slot_base = nir_iadd_imm(b, ctx->patch_out_base, 16u);
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         slot_base = nir_iadd(
            b, nir_iadd_imm(b, ctx->patch_out_base, 24u),
            nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
      }
      if (slot_base) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                                 sem.high_16bits));
      } else {
         nir_def_replace(&intr->def, nir_imm_zero(b, ncomps, bs));
      }
      return true;
   }
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[1].ssa;
      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         tess_emit_store_slot_val_max(b, ctx->patch_out_base, intr->src[0].ssa,
                                      nir_intrinsic_component(intr),
                                      nir_intrinsic_write_mask(intr),
                                      sem.high_16bits, 16u);
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         tess_emit_store_slot_val_max(
            b, nir_iadd_imm(b, ctx->patch_out_base, 16u), intr->src[0].ssa,
            nir_intrinsic_component(intr), nir_intrinsic_write_mask(intr),
            sem.high_16bits, 8u);
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         nir_push_if(b, nir_ult_imm(b, pidx, ctx->nr_patch_out));
         nir_def *slot_base = nir_iadd(
            b, nir_iadd_imm(b, ctx->patch_out_base, 24u),
            nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
         tess_emit_store_slot_val_max(b, slot_base, intr->src[0].ssa,
                                      nir_intrinsic_component(intr),
                                      nir_intrinsic_write_mask(intr),
                                      sem.high_16bits, 32u);
         nir_pop_if(b, NULL);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_tcs_to_cs(nir_shader *nir, uint64_t per_vtx_mask,
                          uint32_t nr_patch_out, uint32_t tcs_out_stride_el,
                          uint32_t vertices_out)
{
   NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *patch_global = nir_channel(&b, nir_load_workgroup_id(&b), 0);
   nir_def *inv_id = vertices_out <= 1
                        ? nir_imm_int(&b, 0)
                        : nir_channel(&b, nir_load_local_invocation_id(&b), 0);

   nir_def *nr_patches = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.nr_patches)),
      .align_mul = 4);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, patch_global, nr_patches));

   nir_def *vs_out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, vs_out_buf_addr)),
      .align_mul = 8);
   nir_def *vs_outputs_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, vs_outputs_mask)),
      .align_mul = 8);
   nir_def *vs_out_stride_B = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, vs_out_stride_B)),
      .align_mul = 4);
   nir_def *verts_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, verts_per_inst)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, view_index)),
      .align_mul = 4);
   nir_def *tcs_buffer = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.tcs_buffer)),
      .align_mul = 8);
   nir_def *in_patch_sz = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.input_patch_size)),
      .align_mul = 4);
   nir_def *patches_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.patches_per_instance)),
      .align_mul = 4);

   nir_def *safe_ppi = nir_umax(&b, patches_per_inst, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, patch_global, safe_ppi);
   nir_def *prim_id = nir_umod(&b, patch_global, safe_ppi);
   nir_def *patch_out_base = nir_iadd(
      &b, tcs_buffer,
      nir_imul_imm(&b, nir_u2u64(&b, patch_global),
                   (uint64_t)tcs_out_stride_el * 4u));

   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct tcs_cs_rewrite_ctx ctx = {
      .inv_id = inv_id,
      .prim_id = prim_id,
      .inst_idx = inst_idx,
      .in_patch_sz = in_patch_sz,
      .verts_per_inst = verts_per_inst,
      .view_idx = view_idx,
      .vs_out_buf = vs_out_buf,
      .vs_outputs_mask = vs_outputs_mask,
      .vs_out_stride_B = vs_out_stride_B,
      .patch_out_base = patch_out_base,
      .per_vtx_mask = per_vtx_mask,
      .nr_patch_out = nr_patch_out,
      .vtx_slots = util_bitcount64(per_vtx_mask),
   };
   nir_shader_intrinsics_pass(nir, tcs_cs_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

struct tes_rewrite_ctx {
   nir_def *params_addr;
   nir_def *patch_global;
   nir_def *vtx_in_patch;
   nir_def *prim_id;
   nir_def *out_patch_sz;
   nir_def *view_idx;
   nir_def *patch_base;
   nir_def *tcs_patch_consts;
   nir_def *tcs_vtx_mask;
   nir_def *tcs_vtx_slots;
   nir_def *out_vtx_ptr;
   uint64_t tes_outputs_mask;
   bool to_hw_vs;
};

static bool
tes_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct tes_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_tess_coord_xy: {
      nir_def *coord_allocs = nir_load_global(
         b, 1, 64,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panlib_tess_params, poly.coord_allocs)),
         .align_mul = 8);
      nir_def *coord_buf = nir_load_global(
         b, 1, 64,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct panlib_tess_params, poly.patch_coord_buffer)),
         .align_mul = 8);
      nir_def *alloc_el = nir_load_global(
         b, 1, 32,
         nir_iadd(b, coord_allocs,
                  nir_u2u64(b, nir_ishl_imm(b, ctx->patch_global, 2))),
         .align_mul = 4);
      nir_def *pt_idx = nir_iadd(b, alloc_el, ctx->vtx_in_patch);
      nir_def *fixed = nir_load_global(
         b, 2, 32,
         nir_iadd(b, coord_buf, nir_u2u64(b, nir_ishl_imm(b, pt_idx, 3))),
         .align_mul = 8);
      nir_def *uv = nir_fmul_imm(b, nir_u2f32(b, fixed), 1.0f / 65536.0f);
      nir_def_replace(&intr->def, uv);
      return true;
   }
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->prim_id);
      return true;
   case nir_intrinsic_load_patch_vertices_in:
      nir_def_replace(&intr->def, ctx->out_patch_sz);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_tess_level_outer:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 4, 32, ctx->patch_base,
                                      .align_mul = 16));
      return true;
   case nir_intrinsic_load_tess_level_inner:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 2, 32,
                                      nir_iadd_imm(b, ctx->patch_base, 16),
                                      .align_mul = 4));
      return true;
   case nir_intrinsic_load_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[0].ssa;
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(b, ctx->patch_base, ncomps, bs,
                                                 comp, sem.high_16bits));
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(
                            b, nir_iadd_imm(b, ctx->patch_base, 16u), ncomps,
                            bs, comp, sem.high_16bits));
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         nir_def *val_ok = NULL, *val_z = NULL;
         nir_push_if(b, nir_ult(b, pidx, ctx->tcs_patch_consts));
         {
            nir_def *slot_base = nir_iadd(
               b, nir_iadd_imm(b, ctx->patch_base, 24u),
               nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
            val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                             sem.high_16bits);
         }
         nir_push_else(b, NULL);
         {
            val_z = nir_imm_zero(b, ncomps, bs);
         }
         nir_pop_if(b, NULL);
         nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      } else {
         nir_def_replace(&intr->def, nir_imm_zero(b, ncomps, bs));
      }
      return true;
   }
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->tcs_vtx_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_ok = NULL, *val_z = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below =
            nir_iand(b, ctx->tcs_vtx_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
                     nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
         nir_def *vtx_base_B = nir_iadd_imm(
            b, nir_ishl_imm(b, ctx->tcs_patch_consts, 4), 24u);
         nir_def *slot_off_B = nir_ishl_imm(
            b, nir_iadd(b, nir_imul(b, vtx_idx, ctx->tcs_vtx_slots), slot_idx),
            4);
         nir_def *slot_base = nir_iadd(
            b, ctx->patch_base,
            nir_u2u64(b, nir_iadd(b, vtx_base_B, slot_off_B)));
         val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                          sem.high_16bits);
      }
      nir_push_else(b, NULL);
      {
         val_z = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      if (ctx->to_hw_vs)
         return false;
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->tes_outputs_mask & BITFIELD64_BIT(loc))) {
         uint32_t slot_off = gs_slot_byte_offset(ctx->tes_outputs_mask, loc);
         nir_def *slot_base = nir_iadd_imm(b, ctx->out_vtx_ptr, slot_off);
         gs_emit_store_slot_val(b, slot_base, intr->src[0].ssa,
                                nir_intrinsic_component(intr),
                                nir_intrinsic_write_mask(intr),
                                sem.high_16bits);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
panvk_nir_lower_tes(nir_shader *nir, bool to_hw_vs,
                    enum tess_primitive_mode prim_mode,
                    uint64_t tes_outputs_mask, uint32_t tes_out_stride_B)
{
   NIR_PASS(_, nir, nir_lower_tess_coord_z,
            prim_mode == TESS_PRIMITIVE_TRIANGLES);

   /* Do not call nir_lower_default_point_size() here:
    * 1) Mali Valhall natively defaults point size to 1.0f when the shader
    *    does not write VARYING_SLOT_PSIZ (via IDVS.PRIMITIVE_SIZE on v10-v12
    *    and hardware default on v13+, matching regular VS and GS).
    * 2) nir_lower_default_point_size() emits a raw nir_store_output with
    *    base = 0 before nir_lower_io() lowers nir_var_shader_out, colliding
    *    with VARYING_SLOT_POS (base = 0) so nir_opt_combine_stores() deletes
    *    the gl_Position write completely.
    */

   if (!to_hw_vs)
      NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *params_addr = load_sysval(&b, graphics, 64, vs.xfb_params);

   nir_if *outer_if = NULL;
   nir_def *raw_id = NULL;
   nir_def *out_vtx_ptr = NULL;

   if (to_hw_vs) {
      raw_id = nir_load_vertex_id(&b);
   } else {
      nir_def *tid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
      nir_def *total_indices = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panlib_tess_params, total_indices)),
         .align_mul = 4);
      outer_if = nir_push_if(&b, nir_ult(&b, tid, total_indices));
      nir_def *index_buf = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panlib_tess_params, poly.index_buffer)),
         .align_mul = 8);
      raw_id = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, index_buf, nir_u2u64(&b, nir_ishl_imm(&b, tid, 2))),
         .align_mul = 4);
      nir_def *tes_out_buf = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct panlib_tess_params, tes_out_buf_addr)),
         .align_mul = 8);
      out_vtx_ptr = nir_iadd(
         &b, tes_out_buf,
         nir_imul_imm(&b, nir_u2u64(&b, tid), tes_out_stride_B));
      if (tes_outputs_mask & VARYING_BIT_POS) {
         uint32_t pos_off = gs_slot_byte_offset(tes_outputs_mask, VARYING_SLOT_POS);
         nir_store_global(&b,
                          nir_vec4(&b, nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 1.0f)),
                          nir_iadd_imm(&b, out_vtx_ptr, pos_off), .align_mul = 16);
      }
   }

   nir_def *patch_global = nir_ushr_imm(&b, raw_id, 13);
   nir_def *vtx_in_patch = nir_iand_imm(&b, raw_id, POLY_TES_PATCH_ID_STRIDE - 1);

   nir_def *tcs_buffer = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.tcs_buffer)),
      .align_mul = 8);
   nir_def *tcs_stride_el = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.tcs_stride_el)),
      .align_mul = 4);
   nir_def *tcs_patch_consts = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.tcs_patch_constants)),
      .align_mul = 4);
   nir_def *tcs_vtx_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.tcs_per_vertex_outputs)),
      .align_mul = 8);
   nir_def *out_patch_sz = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.output_patch_size)),
      .align_mul = 4);
   nir_def *patches_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, poly.patches_per_instance)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct panlib_tess_params, view_index)),
      .align_mul = 4);

   nir_def *safe_ppi = nir_umax(&b, patches_per_inst, nir_imm_int(&b, 1));
   nir_def *prim_id = nir_umod(&b, patch_global, safe_ppi);
   nir_def *patch_base = nir_iadd(
      &b, tcs_buffer,
      nir_ishl_imm(&b,
                   nir_imul(&b, nir_u2u64(&b, patch_global),
                            nir_u2u64(&b, tcs_stride_el)),
                   2));
   nir_def *tcs_vtx_slots = nir_iadd(
      &b, nir_bit_count(&b, nir_unpack_64_2x32_split_x(&b, tcs_vtx_mask)),
      nir_bit_count(&b, nir_unpack_64_2x32_split_y(&b, tcs_vtx_mask)));

   nir_cf_reinsert(&body, b.cursor);
   if (outer_if)
      nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct tes_rewrite_ctx ctx = {
      .params_addr = params_addr,
      .patch_global = patch_global,
      .vtx_in_patch = vtx_in_patch,
      .prim_id = prim_id,
      .out_patch_sz = out_patch_sz,
      .view_idx = view_idx,
      .patch_base = patch_base,
      .tcs_patch_consts = tcs_patch_consts,
      .tcs_vtx_mask = tcs_vtx_mask,
      .tcs_vtx_slots = tcs_vtx_slots,
      .out_vtx_ptr = out_vtx_ptr,
      .tes_outputs_mask = tes_outputs_mask,
      .to_hw_vs = to_hw_vs,
   };
   nir_shader_intrinsics_pass(nir, tes_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

static VkResult
panvk_extract_xfb_copies(struct panvk_device *dev,
                         const VkAllocationCallbacks *pAllocator,
                         const nir_xfb_info *xfb_info,
                         uint64_t outputs_mask,
                         struct panvk_shader *shader)
{
   if (!xfb_info || xfb_info->output_count == 0)
      return VK_SUCCESS;

   shader->xfb.buffers_written = xfb_info->buffers_written;
   for (unsigned b = 0; b < PANVK_MAX_XFB_BUFFERS; b++)
      shader->xfb.strides[b] = xfb_info->buffers[b].stride;

   uint32_t max_copies = (uint32_t)xfb_info->output_count * 4u;
   struct panvk_gs_xfb_copy *copies = vk_zalloc2(
      &dev->vk.alloc, pAllocator, max_copies * sizeof(*copies),
      alignof(*copies), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!copies)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint32_t copy_count = 0;
   for (unsigned i = 0; i < xfb_info->output_count; i++) {
      const nir_xfb_output_info *out = &xfb_info->outputs[i];
      if (out->buffer >= PANVK_MAX_XFB_BUFFERS)
         continue;
      if (xfb_info->buffer_to_stream[out->buffer] != 0)
         continue;
      if (!xfb_info->buffers[out->buffer].stride || !out->component_mask)
         continue;

      bool has_loc = out->location < 64 &&
                     (outputs_mask & BITFIELD64_BIT(out->location));
      uint32_t slot_off =
         has_loc ? gs_slot_byte_offset(outputs_mask, out->location) : 0u;

      if (out->data_is_16bit) {
         u_foreach_bit(c, out->component_mask) {
            copies[copy_count++] = (struct panvk_gs_xfb_copy){
               .src_off_B = has_loc
                  ? (uint16_t)(slot_off + c * 4u + (out->high_16bits ? 2u : 0u))
                  : 0xffffu,
               .dst_off_B =
                  (uint16_t)(out->offset + (c - out->component_offset) * 2u),
               .buffer = out->buffer,
               .size_B = 2,
            };
         }
      } else {
         unsigned mask = out->component_mask;
         while (mask) {
            unsigned c_start = ffs(mask) - 1;
            unsigned run = 0;
            while ((c_start + run) < 4 && (mask & BITFIELD_BIT(c_start + run))) {
               mask &= ~BITFIELD_BIT(c_start + run);
               run++;
            }
            copies[copy_count++] = (struct panvk_gs_xfb_copy){
               .src_off_B =
                  has_loc ? (uint16_t)(slot_off + c_start * 4u) : 0xffffu,
               .dst_off_B =
                  (uint16_t)(out->offset + (c_start - out->component_offset) * 4u),
               .buffer = out->buffer,
               .size_B = (uint8_t)(run * 4u),
            };
         }
      }
   }
   shader->gs_xfb_copies = copies;
   shader->gs_xfb_copy_count = copy_count;
   return VK_SUCCESS;
}

static bool
strip_vs_viewport_intr(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_store_per_view_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location == VARYING_SLOT_VIEWPORT) {
      nir_instr_remove(&intr->instr);
      return true;
   }
   return false;
}

static bool
panvk_nir_strip_vs_viewport_output(nir_shader *nir)
{
   bool progress = nir_shader_intrinsics_pass(
      nir, strip_vs_viewport_intr, nir_metadata_control_flow, NULL);
   nir->info.outputs_written &= ~VARYING_BIT_VIEWPORT;
   return progress;
}

static bool
strip_vs_layer_intr(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location == VARYING_SLOT_LAYER) {
      nir_instr_remove(&intr->instr);
      return true;
   }
   return false;
}

static bool
panvk_nir_set_tes_multiview_layer(nir_shader *nir)
{
   nir_shader_intrinsics_pass(nir, strip_vs_layer_intr,
                              nir_metadata_control_flow, NULL);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params = load_sysval(&b, graphics, 64, vs.xfb_params);
   nir_def *layer = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params, offsetof(struct panlib_tess_params, view_index)),
      .align_mul = 4);
   nir_io_semantics sem = {
      .location = VARYING_SLOT_LAYER,
      .num_slots = 1,
   };
   nir_store_output(&b, layer, nir_imm_int(&b, 0),
                    .base = nir->num_outputs++,
                    .write_mask = 0x1,
                    .src_type = nir_type_uint32,
                    .io_semantics = sem);
   nir->info.outputs_written |= VARYING_BIT_LAYER;
   return nir_progress(true, impl, nir_metadata_control_flow);
}

static bool
lower_fs_viewport_intr(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_input &&
       intr->intrinsic != nir_intrinsic_load_interpolated_input)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location != VARYING_SLOT_VIEWPORT)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *vp = load_sysval(b, graphics, 32, vs.viewport_index);
   if (intr->def.bit_size != 32)
      vp = nir_u2uN(b, vp, intr->def.bit_size);
   nir_def_replace(&intr->def, vp);
   return true;
}

static bool
panvk_nir_lower_viewport_index_fs(nir_shader *nir)
{
   bool progress = nir_shader_intrinsics_pass(
      nir, lower_fs_viewport_intr, nir_metadata_control_flow, NULL);
   nir->info.inputs_read &= ~VARYING_BIT_VIEWPORT;
   return progress;
}

static bool
panvk_nir_lower_depth_bounds_fs(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *bounds = load_sysval(&b, graphics, 32, fs.depth_bounds);
   nir_def *z_min = nir_channel(&b, bounds, 0);
   nir_def *z_max = nir_channel(&b, bounds, 1);
   nir_def *sample = nir_load_sample_id(&b);

   nir_io_semantics sem = {
      .location = FRAG_RESULT_DEPTH,
      .num_slots = 1,
   };
   nir_def *z = nir_load_tile_image(&b, 1, 32, nir_imm_int(&b, 0), sample,
                                    .dest_type = nir_type_float32,
                                    .io_semantics = sem,
                                    .access = ACCESS_COHERENT);

   nir_def *in_bounds =
      nir_iand(&b, nir_fge(&b, z, z_min), nir_fge(&b, z_max, z));
   nir_demote_if(&b, nir_inot(&b, in_bounds));

   nir->info.fs.uses_sample_shading = true;
   nir->info.fs.early_fragment_tests = false;

   return nir_progress(true, impl, nir_metadata_none);
}

static bool
panvk_nir_lower_fs_statistics_at(nir_shader *nir, bool after_clip_demote)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cursor cursor = nir_before_impl(impl);

   if (after_clip_demote) {
      nir_block *start = nir_start_block(impl);
      nir_foreach_instr(instr, start) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_demote_if) {
            cursor = nir_after_instr(instr);
            break;
         }
      }
   }

   nir_builder b = nir_builder_at(cursor);

   nir_def *active = nir_inot(&b, nir_is_helper_invocation(&b, 1));
   nir_if *nif_active = nir_push_if(&b, active);
   {
      nir_def *ballot = nir_ballot(&b, 1, 32, nir_imm_true(&b));
      nir_def *count = nir_bit_count(&b, ballot);
      nir_def *elected = nir_elect(&b, 1);

      nir_if *nif_elect = nir_push_if(&b, elected);
      {
         nir_def *addr = load_sysval(&b, graphics, 64, fs.stat_invocations_ptr);
         nir_if *nif_addr = nir_push_if(&b, nir_ine_imm(&b, addr, 0));
         {
            nir_global_atomic(&b, 64, addr, nir_u2u64(&b, count),
                              .atomic_op = nir_atomic_op_iadd);
         }
         nir_pop_if(&b, nif_addr);
      }
      nir_pop_if(&b, nif_elect);
   }
   nir_pop_if(&b, nif_active);

   nir->info.writes_memory = true;

   return nir_progress(true, impl, nir_metadata_none);
}

static bool
panvk_nir_lower_fs_statistics(nir_shader *nir)
{
   return panvk_nir_lower_fs_statistics_at(nir, false);
}
#endif

static VkResult
panvk_compile_shader(struct panvk_device *dev,
                     struct vk_shader_compile_info *info,
                     const struct vk_graphics_pipeline_state *state,
                     const struct pan_varying_layout *vs_varying_layout,
                     int vs_clip_dist_count,
                     const uint32_t *noperspective_varyings,
                     const VkAllocationCallbacks *pAllocator,
                     struct vk_shader **shader_out)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);

   struct panvk_shader *shader;
   VkResult result;

   size_t size =
      sizeof(struct panvk_shader) + sizeof(struct panvk_shader_variant) *
                                       panvk_shader_num_variants(info->stage);
   shader = vk_shader_zalloc(&dev->vk, &panvk_shader_ops, info->stage,
                             pAllocator, size);
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
#if PAN_ARCH >= 10
   simple_mtx_init(&shader->lazy_lock, mtx_plain);
#endif

   nir_variable_mode robust_modes = 0;
   if (info->robustness->uniform_buffers != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT)
      robust_modes |= nir_var_mem_ubo;
   if (info->robustness->storage_buffers != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT)
      robust_modes |= nir_var_mem_ssbo;

   struct pan_compile_inputs inputs = {
      .arch = PAN_ARCH,
      .model = phys_dev->model,
      .view_mask = (state && state->rp) ? state->mv->view_mask : 0,
      .robust_modes = robust_modes,
      .robust_descriptors = dev->vk.enabled_features.nullDescriptor,
   };

   switch (info->stage) {
   case MESA_SHADER_VERTEX: {
#if PAN_ARCH >= 10
      const bool has_xfb =
         info->nir->xfb_info != NULL && info->nir->xfb_info->output_count > 0;
      const nir_xfb_info *xfb_info = has_xfb ? info->nir->xfb_info : NULL;
      nir_shader *xfb_nir = has_xfb ? nir_shader_clone(NULL, info->nir) : NULL;

      uint8_t clip_dist_count = MIN2(info->nir->info.clip_distance_array_size, 8);
      uint8_t cull_dist_count = MIN2(info->nir->info.cull_distance_array_size, 8);
      bool writes_viewport =
         (info->nir->info.outputs_written & VARYING_BIT_VIEWPORT) != 0;
      nir_foreach_shader_out_variable(var, info->nir) {
         if (var->data.location == VARYING_SLOT_CULL_DIST0 &&
             glsl_type_is_array(var->type)) {
            cull_dist_count =
               MAX2(cull_dist_count, (uint8_t)MIN2(glsl_get_length(var->type), 8));
         }
         if (var->data.location == VARYING_SLOT_VIEWPORT)
            writes_viewport = true;
      }
      shader->clip_dist_count = clip_dist_count;
      shader->cull_dist_count = cull_dist_count;
      shader->writes_viewport = writes_viewport ? 1 : 0;

      const bool needs_poly_pos =
         writes_viewport || cull_dist_count > 0 || !state || !state->rs ||
         state->rs->polygon_mode != VK_POLYGON_MODE_FILL ||
         BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RS_POLYGON_MODE);
      nir_shader *poly_pos_nir =
         needs_poly_pos ? nir_shader_clone(NULL, info->nir) : NULL;

      const bool needs_gs_in =
         (dev->vk.enabled_features.geometryShader ||
          dev->vk.enabled_features.tessellationShader) &&
         ((info->next_stage_mask &
           (VK_SHADER_STAGE_GEOMETRY_BIT |
            VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT)) ||
          !info->next_stage_mask || !state);
      nir_shader *gs_in_nir =
         needs_gs_in ? nir_shader_clone(NULL, info->nir) : NULL;

      if (has_xfb) {
         shader->xfb.buffers_written = xfb_info->buffers_written;
         for (unsigned b = 0; b < PANVK_MAX_XFB_BUFFERS; b++)
            shader->xfb.strides[b] = xfb_info->buffers[b].stride;
      }
#endif

      const enum panvk_vs_variant last_variant = PANVK_VS_VARIANT_HW;
      for (enum panvk_vs_variant v = 0; v <= last_variant; v++) {
         struct panvk_shader_variant *variant = &shader->variants[v];

         /* Each variant gets its own NIR. To save an extra clone, we use the
          * original NIR for the last stage.
          */
         const bool clone_nir = (v != last_variant);
         nir_shader *nir =
            clone_nir ? nir_shader_clone(NULL, info->nir) : info->nir;

         panvk_lower_nir(dev, nir, info->set_layout_count,
                         info->set_layouts, info->robustness,
                         state, &shader->desc_info, false);

#if PAN_ARCH >= 10 && PAN_ARCH < 14
         if (inputs.view_mask) {
            nir_lower_multiview_options options = {
               .view_mask = inputs.view_mask,
               .allowed_per_view_outputs = ~0
            };

            /* The only case where this should fail is with memory/image
             * writes, which we don't support in vertex shaders
             */
            assert(nir_can_lower_multiview(nir, options));
            NIR_PASS(_, nir, nir_lower_multiview, options);

            /* Pull output writes out of the loop and give them constant
             * offsets for pan_lower_store_components
             */
            NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
                     nir_shader_get_entrypoint(nir), nir_var_shader_out);
            NIR_PASS(_, nir, nir_lower_global_vars_to_local);
            NIR_PASS(_, nir, nir_split_var_copies);
         }
#endif

         /* We need the driver_location to match the vertex attribute
          * location, so we can use the attribute layout described by
          * vk_vertex_input_state where there are holes in the attribute
          * locations.
          */
         nir_foreach_shader_in_variable(var, nir) {
            assert(var->data.location >= VERT_ATTRIB_GENERIC0 &&
                   var->data.location <= VERT_ATTRIB_GENERIC15);
            var->data.driver_location =
               var->data.location - VERT_ATTRIB_GENERIC0;
         }
         nir_assign_io_var_locations(nir, nir_var_shader_out);
         panvk_lower_nir_io(nir);
         /* This somehow folds the location for multi-slot nir_load/nir_store */
         NIR_PASS(_, nir, nir_opt_constant_folding);

#if PAN_ARCH >= 10
         if (v == PANVK_VS_VARIANT_HW && writes_viewport) {
            NIR_PASS(_, nir, panvk_nir_strip_vs_viewport_output);
            NIR_PASS(_, nir, nir_opt_dce);
         }
#endif

         struct pan_varying_layout varying_layout;
         if (v == PANVK_VS_VARIANT_HW) {
            pan_varying_collect_formats(&varying_layout, nir, PAN_ARCH);
            pan_build_varying_layout_compact(&varying_layout, nir, PAN_ARCH);
            inputs.varying_layout = &varying_layout;
         }

         variant->own_bin = true;

         result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                    noperspective_varyings,
                                    &shader->desc_info, variant);

         /* If we cloned, it's our job to clean up */
         if (clone_nir)
            ralloc_free(nir);

         if (result != VK_SUCCESS) {
#if PAN_ARCH >= 10
            ralloc_free(xfb_nir);
            ralloc_free(poly_pos_nir);
            ralloc_free(gs_in_nir);
#endif
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }

#if PAN_ARCH >= 10
      if (has_xfb) {
         struct panvk_shader_variant *xfb_variant =
            &shader->variants[PANVK_VS_VARIANT_XFB];
         struct panvk_shader_desc_info xfb_desc_info = {0};

         panvk_lower_nir(dev, xfb_nir, info->set_layout_count,
                         info->set_layouts, info->robustness,
                         state, &xfb_desc_info, false);

         nir_foreach_shader_in_variable(var, xfb_nir) {
            assert(var->data.location >= VERT_ATTRIB_GENERIC0 &&
                   var->data.location <= VERT_ATTRIB_GENERIC15);
            var->data.driver_location =
               var->data.location - VERT_ATTRIB_GENERIC0;
         }
         nir_assign_io_var_locations(xfb_nir, nir_var_shader_out);
         NIR_PASS(_, xfb_nir, nir_lower_var_copies);
         NIR_PASS(_, xfb_nir, nir_lower_indirect_derefs_to_if_else_trees,
                  nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
         NIR_PASS(_, xfb_nir, nir_lower_io,
                  nir_var_shader_in | nir_var_shader_out, glsl_type_size,
                  nir_lower_io_use_interpolated_input_intrinsics);
         NIR_PASS(_, xfb_nir, nir_opt_constant_folding);
         NIR_PASS(_, xfb_nir, pan_nir_lower_vs_inputs);
         NIR_PASS(_, xfb_nir, nir_opt_dce);
         NIR_PASS(_, xfb_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);

         xfb_nir->info.stage = MESA_SHADER_COMPUTE;
         xfb_nir->info.workgroup_size[0] = 64;
         xfb_nir->info.workgroup_size[1] = 1;
         xfb_nir->info.workgroup_size[2] = 1;
         xfb_nir->info.workgroup_size_variable = false;
         xfb_nir->info.has_transform_feedback_varyings = false;
         xfb_nir->info.inputs_read = 0;
         xfb_nir->info.outputs_written = 0;
         ralloc_free(xfb_nir->xfb_info);
         xfb_nir->xfb_info = NULL;
         xfb_nir->options = pan_get_nir_shader_compiler_options(
            PAN_ARCH, MESA_SHADER_COMPUTE, false);

         NIR_PASS(_, xfb_nir, panvk_nir_lower_vs_to_xfb_cs, xfb_info);

         nir_lower_compute_system_values_options cs_opts = {
            .has_base_workgroup_id = false,
         };
         NIR_PASS(_, xfb_nir, nir_lower_compute_system_values, &cs_opts);
         NIR_PASS(_, xfb_nir, nir_opt_dce);
         NIR_PASS(_, xfb_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);
         NIR_PASS(_, xfb_nir, nir_opt_constant_folding);
         xfb_nir->info.writes_memory = true;

         struct pan_compile_inputs xfb_inputs = inputs;
         xfb_inputs.varying_layout = NULL;
         xfb_inputs.view_mask = 0;

         xfb_variant->own_bin = true;
         result = panvk_compile_nir(dev, xfb_nir, info->flags, &xfb_inputs,
                                    state, NULL, &shader->desc_info,
                                    xfb_variant);
         ralloc_free(xfb_nir);

         if (result != VK_SUCCESS) {
            ralloc_free(poly_pos_nir);
            ralloc_free(gs_in_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }

      if (needs_poly_pos) {
         struct panvk_shader_variant *poly_variant =
            &shader->variants[PANVK_VS_VARIANT_POLY_POS];
         struct panvk_shader_desc_info poly_desc_info = {0};

         panvk_lower_nir(dev, poly_pos_nir, info->set_layout_count,
                         info->set_layouts, info->robustness,
                         state, &poly_desc_info, false);

         nir_foreach_shader_in_variable(var, poly_pos_nir) {
            assert(var->data.location >= VERT_ATTRIB_GENERIC0 &&
                   var->data.location <= VERT_ATTRIB_GENERIC15);
            var->data.driver_location =
               var->data.location - VERT_ATTRIB_GENERIC0;
         }
         nir_assign_io_var_locations(poly_pos_nir, nir_var_shader_out);
         NIR_PASS(_, poly_pos_nir, nir_lower_var_copies);
         NIR_PASS(_, poly_pos_nir, nir_lower_indirect_derefs_to_if_else_trees,
                  nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
         NIR_PASS(_, poly_pos_nir, nir_lower_io,
                  nir_var_shader_in | nir_var_shader_out, glsl_type_size,
                  nir_lower_io_use_interpolated_input_intrinsics);
         NIR_PASS(_, poly_pos_nir, nir_opt_constant_folding);
         NIR_PASS(_, poly_pos_nir, pan_nir_lower_vs_inputs);
         NIR_PASS(_, poly_pos_nir, nir_opt_dce);
         NIR_PASS(_, poly_pos_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);

         poly_pos_nir->info.stage = MESA_SHADER_COMPUTE;
         poly_pos_nir->info.workgroup_size[0] = 64;
         poly_pos_nir->info.workgroup_size[1] = 1;
         poly_pos_nir->info.workgroup_size[2] = 1;
         poly_pos_nir->info.workgroup_size_variable = false;
         poly_pos_nir->info.has_transform_feedback_varyings = false;
         poly_pos_nir->info.inputs_read = 0;
         poly_pos_nir->info.outputs_written = 0;
         ralloc_free(poly_pos_nir->xfb_info);
         poly_pos_nir->xfb_info = NULL;
         poly_pos_nir->options = pan_get_nir_shader_compiler_options(
            PAN_ARCH, MESA_SHADER_COMPUTE, false);

         NIR_PASS(_, poly_pos_nir, panvk_nir_lower_vs_to_poly_pos_cs,
                  clip_dist_count, cull_dist_count);

         nir_lower_compute_system_values_options cs_opts = {
            .has_base_workgroup_id = false,
         };
         NIR_PASS(_, poly_pos_nir, nir_lower_compute_system_values, &cs_opts);
         NIR_PASS(_, poly_pos_nir, nir_opt_dce);
         NIR_PASS(_, poly_pos_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);
         NIR_PASS(_, poly_pos_nir, nir_opt_constant_folding);
         poly_pos_nir->info.writes_memory = true;

         struct pan_compile_inputs poly_inputs = inputs;
         poly_inputs.varying_layout = NULL;
         poly_inputs.view_mask = 0;

         poly_variant->own_bin = true;
         result = panvk_compile_nir(dev, poly_pos_nir, info->flags, &poly_inputs,
                                    state, NULL, &shader->desc_info,
                                    poly_variant);
         ralloc_free(poly_pos_nir);

         if (result != VK_SUCCESS) {
            ralloc_free(gs_in_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }

      if (needs_gs_in) {
         struct panvk_shader_variant *gs_in_variant =
            &shader->variants[PANVK_VS_VARIANT_GS_IN];
         struct panvk_shader_desc_info gs_in_desc_info = {0};

         panvk_lower_nir(dev, gs_in_nir, info->set_layout_count,
                         info->set_layouts, info->robustness,
                         state, &gs_in_desc_info, false);

         nir_foreach_shader_in_variable(var, gs_in_nir) {
            assert(var->data.location >= VERT_ATTRIB_GENERIC0 &&
                   var->data.location <= VERT_ATTRIB_GENERIC15);
            var->data.driver_location =
               var->data.location - VERT_ATTRIB_GENERIC0;
         }
         nir_assign_io_var_locations(gs_in_nir, nir_var_shader_out);
         NIR_PASS(_, gs_in_nir, nir_lower_var_copies);
         NIR_PASS(_, gs_in_nir, nir_lower_indirect_derefs_to_if_else_trees,
                  nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
         NIR_PASS(_, gs_in_nir, nir_lower_io,
                  nir_var_shader_in | nir_var_shader_out, glsl_type_size,
                  nir_lower_io_use_interpolated_input_intrinsics);
         NIR_PASS(_, gs_in_nir, nir_opt_constant_folding);
         NIR_PASS(_, gs_in_nir, pan_nir_lower_vs_inputs);
         NIR_PASS(_, gs_in_nir, nir_opt_dce);
         NIR_PASS(_, gs_in_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);

         gs_in_nir->info.stage = MESA_SHADER_COMPUTE;
         gs_in_nir->info.workgroup_size[0] = 64;
         gs_in_nir->info.workgroup_size[1] = 1;
         gs_in_nir->info.workgroup_size[2] = 1;
         gs_in_nir->info.workgroup_size_variable = false;
         gs_in_nir->info.has_transform_feedback_varyings = false;
         gs_in_nir->info.inputs_read = 0;
         gs_in_nir->info.outputs_written = 0;
         ralloc_free(gs_in_nir->xfb_info);
         gs_in_nir->xfb_info = NULL;
         gs_in_nir->options = pan_get_nir_shader_compiler_options(
            PAN_ARCH, MESA_SHADER_COMPUTE, false);

         NIR_PASS(_, gs_in_nir, panvk_nir_lower_vs_to_gs_in_cs,
                  &shader->vs_gs_outputs_mask);

         nir_lower_compute_system_values_options cs_opts = {
            .has_base_workgroup_id = false,
         };
         NIR_PASS(_, gs_in_nir, nir_lower_compute_system_values, &cs_opts);
         NIR_PASS(_, gs_in_nir, nir_opt_dce);
         NIR_PASS(_, gs_in_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);
         NIR_PASS(_, gs_in_nir, nir_opt_constant_folding);
         gs_in_nir->info.writes_memory = true;

         struct pan_compile_inputs gs_in_inputs = inputs;
         gs_in_inputs.varying_layout = NULL;
         gs_in_inputs.view_mask = 0;

         gs_in_variant->own_bin = true;
         result = panvk_compile_nir(dev, gs_in_nir, info->flags, &gs_in_inputs,
                                    state, NULL, &shader->desc_info,
                                    gs_in_variant);
         ralloc_free(gs_in_nir);

         if (result != VK_SUCCESS) {
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }
#endif
      break;
   }

#if PAN_ARCH >= 10
   case MESA_SHADER_TESS_CTRL: {
      nir_shader *tcs_nir = info->nir;
      uint8_t vertices_out = MAX2(tcs_nir->info.tess.tcs_vertices_out, 1u);

      panvk_lower_nir(dev, tcs_nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      nir_assign_io_var_locations(tcs_nir, nir_var_shader_in);
      nir_assign_io_var_locations(tcs_nir, nir_var_shader_out);
      NIR_PASS(_, tcs_nir, nir_lower_var_copies);
      NIR_PASS(_, tcs_nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, tcs_nir, nir_lower_io,
               nir_var_shader_in | nir_var_shader_out, glsl_type_size, 0);
      NIR_PASS(_, tcs_nir, nir_opt_constant_folding);

      struct tcs_output_collect_ctx collect = {
         .per_vtx_mask = tcs_nir->info.outputs_written &
                         ~(VARYING_BIT_TESS_LEVEL_INNER |
                           VARYING_BIT_TESS_LEVEL_OUTER),
         .nr_patch_out = util_last_bit(tcs_nir->info.patch_outputs_written),
      };
      nir_shader_intrinsics_pass(tcs_nir, tcs_collect_outputs_intr,
                                 nir_metadata_all, &collect);

      uint32_t tcs_out_stride_el = poly_tcs_out_stride_el(
         collect.nr_patch_out, vertices_out, collect.per_vtx_mask);

      shader->tcs.per_vertex_outputs_mask = collect.per_vtx_mask;
      shader->tcs.nr_patch_outputs = collect.nr_patch_out;
      shader->tcs.out_stride_el = tcs_out_stride_el;
      shader->tcs.vertices_out = vertices_out;

      NIR_PASS(_, tcs_nir, nir_opt_dce);
      NIR_PASS(_, tcs_nir, nir_remove_dead_variables,
               nir_var_shader_in | nir_var_shader_out, NULL);

      tcs_nir->info.stage = MESA_SHADER_COMPUTE;
      tcs_nir->info.workgroup_size[0] = vertices_out;
      tcs_nir->info.workgroup_size[1] = 1;
      tcs_nir->info.workgroup_size[2] = 1;
      tcs_nir->info.workgroup_size_variable = false;
      tcs_nir->info.inputs_read = 0;
      tcs_nir->info.outputs_written = 0;
      tcs_nir->info.patch_outputs_written = 0;
      tcs_nir->options = pan_get_nir_shader_compiler_options(
         PAN_ARCH, MESA_SHADER_COMPUTE, false);

      NIR_PASS(_, tcs_nir, panvk_nir_lower_tcs_to_cs, collect.per_vtx_mask,
               collect.nr_patch_out, tcs_out_stride_el, vertices_out);
      NIR_PASS(_, tcs_nir, nir_lower_vars_to_ssa);

      nir_lower_compute_system_values_options tcs_cs_opts = {
         .has_base_workgroup_id = false,
      };
      NIR_PASS(_, tcs_nir, nir_lower_compute_system_values, &tcs_cs_opts);
      NIR_PASS(_, tcs_nir, nir_opt_dce);
      NIR_PASS(_, tcs_nir, nir_remove_dead_variables,
               nir_var_shader_in | nir_var_shader_out | nir_var_function_temp,
               NULL);
      NIR_PASS(_, tcs_nir, nir_opt_constant_folding);
      tcs_nir->info.writes_memory = true;

      struct pan_compile_inputs tcs_inputs = inputs;
      tcs_inputs.varying_layout = NULL;
      tcs_inputs.view_mask = 0;

      struct panvk_shader_variant *tcs_variant = &shader->variants[0];
      tcs_variant->own_bin = true;
      result = panvk_compile_nir(dev, tcs_nir, info->flags, &tcs_inputs,
                                 state, NULL, &shader->desc_info, tcs_variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
   }

   case MESA_SHADER_TESS_EVAL: {
      nir_shader *tes_hw_nir = info->nir;

      enum tess_primitive_mode prim_mode = tes_hw_nir->info.tess._primitive_mode;
      enum gl_tess_spacing spacing = tes_hw_nir->info.tess.spacing;
      bool ccw = tes_hw_nir->info.tess.ccw;
      bool point_mode = tes_hw_nir->info.tess.point_mode;
      enum mesa_prim reduced_out_prim =
         point_mode                                ? MESA_PRIM_POINTS
         : (prim_mode == TESS_PRIMITIVE_ISOLINES)  ? MESA_PRIM_LINES
                                                   : MESA_PRIM_TRIANGLES;

      uint8_t clip_dist_count = MIN2(tes_hw_nir->info.clip_distance_array_size, 8);
      uint8_t cull_dist_count = MIN2(tes_hw_nir->info.cull_distance_array_size, 8);
      bool writes_viewport =
         (tes_hw_nir->info.outputs_written & VARYING_BIT_VIEWPORT) != 0;
      nir_foreach_shader_out_variable(var, tes_hw_nir) {
         if (var->data.location == VARYING_SLOT_CULL_DIST0 &&
             glsl_type_is_array(var->type)) {
            cull_dist_count =
               MAX2(cull_dist_count, (uint8_t)MIN2(glsl_get_length(var->type), 8));
         }
         if (var->data.location == VARYING_SLOT_VIEWPORT)
            writes_viewport = true;
      }
      shader->clip_dist_count = clip_dist_count;
      shader->cull_dist_count = cull_dist_count;
      shader->writes_viewport = writes_viewport ? 1 : 0;
      shader->tes.primitive_mode = (uint8_t)prim_mode;
      shader->tes.spacing = (uint8_t)spacing;
      shader->tes.ccw = ccw ? 1 : 0;
      shader->tes.point_mode = point_mode ? 1 : 0;
      shader->tes.reduced_out_prim = (uint8_t)reduced_out_prim;
      shader->tes.vp_slot_off = 0xff;
      shader->tes.cull_slot_off = 0xff;

      const bool has_xfb =
         tes_hw_nir->xfb_info != NULL && tes_hw_nir->xfb_info->output_count > 0;
      const bool needs_tes_cs =
         has_xfb || cull_dist_count > 0 || writes_viewport ||
         (info->next_stage_mask & VK_SHADER_STAGE_GEOMETRY_BIT) ||
         !info->next_stage_mask || !state || !state->rs ||
         state->rs->polygon_mode != VK_POLYGON_MODE_FILL ||
         BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RS_POLYGON_MODE);
      nir_shader *tes_cs_nir =
         needs_tes_cs ? nir_shader_clone(NULL, tes_hw_nir) : NULL;

      /* 1. Compile PANVK_TES_VARIANT_HW (hardware IDVS VS) */
      panvk_lower_nir(dev, tes_hw_nir, info->set_layout_count,
                      info->set_layouts, info->robustness, state,
                      &shader->desc_info, false);

      nir_assign_io_var_locations(tes_hw_nir, nir_var_shader_in);
      NIR_PASS(_, tes_hw_nir, nir_lower_var_copies);
      NIR_PASS(_, tes_hw_nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in, UINT32_MAX);
      NIR_PASS(_, tes_hw_nir, nir_lower_io, nir_var_shader_in, glsl_type_size, 0);
      NIR_PASS(_, tes_hw_nir, nir_opt_constant_folding);
      NIR_PASS(_, tes_hw_nir, nir_opt_dce);
      NIR_PASS(_, tes_hw_nir, nir_remove_dead_variables, nir_var_shader_in, NULL);

      NIR_PASS(_, tes_hw_nir, panvk_nir_lower_tes, true, prim_mode, 0, 0);
      tes_hw_nir->info.stage = MESA_SHADER_VERTEX;
      tes_hw_nir->info.inputs_read = 0;
      tes_hw_nir->info.patch_inputs_read = 0;
      ralloc_free(tes_hw_nir->xfb_info);
      tes_hw_nir->xfb_info = NULL;
      tes_hw_nir->info.has_transform_feedback_varyings = false;
      tes_hw_nir->options = pan_get_nir_shader_compiler_options(
         PAN_ARCH, MESA_SHADER_VERTEX, false);

      nir_assign_io_var_locations(tes_hw_nir, nir_var_shader_out);
      NIR_PASS(_, tes_hw_nir, nir_lower_var_copies);
      NIR_PASS(_, tes_hw_nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, tes_hw_nir, nir_lower_io, nir_var_shader_out, glsl_type_size, 0);
      NIR_PASS(_, tes_hw_nir, nir_opt_constant_folding);
      pan_nir_lower_mediump_io(tes_hw_nir);
      if (inputs.view_mask)
         NIR_PASS(_, tes_hw_nir, panvk_nir_set_tes_multiview_layer);
      if (writes_viewport) {
         NIR_PASS(_, tes_hw_nir, panvk_nir_strip_vs_viewport_output);
         NIR_PASS(_, tes_hw_nir, nir_opt_dce);
      }
      NIR_PASS(_, tes_hw_nir, nir_remove_dead_variables, nir_var_shader_out, NULL);

      struct pan_varying_layout tes_varying_layout;
      pan_varying_collect_formats(&tes_varying_layout, tes_hw_nir, PAN_ARCH);
      pan_build_varying_layout_compact(&tes_varying_layout, tes_hw_nir, PAN_ARCH);

      struct pan_compile_inputs tes_hw_inputs = inputs;
      tes_hw_inputs.varying_layout = &tes_varying_layout;
      tes_hw_inputs.view_mask = 0;

      struct panvk_shader_variant *tes_hw_variant =
         &shader->variants[PANVK_TES_VARIANT_HW];
      tes_hw_variant->own_bin = true;
      result = panvk_compile_nir(dev, tes_hw_nir, info->flags, &tes_hw_inputs,
                                 state, noperspective_varyings,
                                 &shader->desc_info, tes_hw_variant);
      if (result != VK_SUCCESS) {
         ralloc_free(tes_cs_nir);
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }

      /* 2. Compile PANVK_TES_VARIANT_CS (compute variant for GS / XFB / poly) */
      if (tes_cs_nir) {
         struct panvk_shader_desc_info tes_cs_desc_info = {0};
         panvk_lower_nir(dev, tes_cs_nir, info->set_layout_count,
                         info->set_layouts, info->robustness, state,
                         &tes_cs_desc_info, false);

         nir_assign_io_var_locations(tes_cs_nir, nir_var_shader_in);
         nir_assign_io_var_locations(tes_cs_nir, nir_var_shader_out);
         NIR_PASS(_, tes_cs_nir, nir_lower_var_copies);
         NIR_PASS(_, tes_cs_nir, nir_lower_indirect_derefs_to_if_else_trees,
                  nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
         NIR_PASS(_, tes_cs_nir, nir_lower_io,
                  nir_var_shader_in | nir_var_shader_out, glsl_type_size, 0);
         NIR_PASS(_, tes_cs_nir, nir_opt_constant_folding);

         uint64_t tes_outputs_mask = 0;
         nir_shader_intrinsics_pass(tes_cs_nir, vs_gs_in_collect_outputs_intr,
                                    nir_metadata_all, &tes_outputs_mask);
         tes_outputs_mask |= VARYING_BIT_POS;
         uint32_t tes_out_stride_B = util_bitcount64(tes_outputs_mask) * 16u;

         shader->tes.outputs_mask = tes_outputs_mask;
         shader->tes.out_stride_B = tes_out_stride_B;
         shader->tes.pos_slot_off =
            (uint8_t)(gs_slot_byte_offset(tes_outputs_mask, VARYING_SLOT_POS) / 16u);
         if (writes_viewport && (tes_outputs_mask & VARYING_BIT_VIEWPORT)) {
            shader->tes.vp_slot_off =
               (uint8_t)(gs_slot_byte_offset(tes_outputs_mask,
                                             VARYING_SLOT_VIEWPORT) / 16u);
         }
         if (cull_dist_count > 0) {
            if (tes_outputs_mask & VARYING_BIT_CULL_DIST0) {
               shader->tes.cull_slot_off =
                  (uint8_t)(gs_slot_byte_offset(tes_outputs_mask,
                                                VARYING_SLOT_CULL_DIST0) / 16u);
               shader->tes.cull_in_clip_slot = 0;
            } else if (tes_outputs_mask & VARYING_BIT_CLIP_DIST0) {
               shader->tes.cull_slot_off =
                  (uint8_t)(gs_slot_byte_offset(tes_outputs_mask,
                                                VARYING_SLOT_CLIP_DIST0) / 16u);
               shader->tes.cull_in_clip_slot = 1;
            }
         }

         result = panvk_extract_xfb_copies(dev, pAllocator, tes_cs_nir->xfb_info,
                                           tes_outputs_mask, shader);
         if (result != VK_SUCCESS) {
            ralloc_free(tes_cs_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }

         NIR_PASS(_, tes_cs_nir, nir_opt_dce);
         NIR_PASS(_, tes_cs_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out, NULL);

         tes_cs_nir->info.stage = MESA_SHADER_COMPUTE;
         tes_cs_nir->info.workgroup_size[0] = 64;
         tes_cs_nir->info.workgroup_size[1] = 1;
         tes_cs_nir->info.workgroup_size[2] = 1;
         tes_cs_nir->info.workgroup_size_variable = false;
         tes_cs_nir->info.has_transform_feedback_varyings = false;
         tes_cs_nir->info.inputs_read = 0;
         tes_cs_nir->info.outputs_written = 0;
         tes_cs_nir->info.patch_inputs_read = 0;
         ralloc_free(tes_cs_nir->xfb_info);
         tes_cs_nir->xfb_info = NULL;
         tes_cs_nir->options = pan_get_nir_shader_compiler_options(
            PAN_ARCH, MESA_SHADER_COMPUTE, false);

         NIR_PASS(_, tes_cs_nir, panvk_nir_lower_tes, false, prim_mode,
                  tes_outputs_mask, tes_out_stride_B);
         NIR_PASS(_, tes_cs_nir, nir_lower_vars_to_ssa);

         nir_lower_compute_system_values_options tes_cs_opts = {
            .has_base_workgroup_id = false,
         };
         NIR_PASS(_, tes_cs_nir, nir_lower_compute_system_values, &tes_cs_opts);
         NIR_PASS(_, tes_cs_nir, nir_opt_dce);
         NIR_PASS(_, tes_cs_nir, nir_remove_dead_variables,
                  nir_var_shader_in | nir_var_shader_out | nir_var_function_temp,
                  NULL);
         NIR_PASS(_, tes_cs_nir, nir_opt_constant_folding);
         tes_cs_nir->info.writes_memory = true;

         struct pan_compile_inputs tes_cs_inputs = inputs;
         tes_cs_inputs.varying_layout = NULL;
         tes_cs_inputs.view_mask = 0;

         struct panvk_shader_variant *tes_cs_variant =
            &shader->variants[PANVK_TES_VARIANT_CS];
         tes_cs_variant->own_bin = true;
         result = panvk_compile_nir(dev, tes_cs_nir, info->flags, &tes_cs_inputs,
                                    state, NULL, &shader->desc_info,
                                    tes_cs_variant);
         ralloc_free(tes_cs_nir);
         if (result != VK_SUCCESS) {
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }
      break;
   }

   case MESA_SHADER_GEOMETRY: {
      nir_shader *gs_nir = info->nir;
      nir_shader_gather_info(gs_nir, nir_shader_get_entrypoint(gs_nir));

      uint8_t clip_dist_count = MIN2(gs_nir->info.clip_distance_array_size, 8);
      uint8_t cull_dist_count = MIN2(gs_nir->info.cull_distance_array_size, 8);
      bool writes_viewport =
         (gs_nir->info.outputs_written & VARYING_BIT_VIEWPORT) != 0;
      bool writes_layer =
         (gs_nir->info.outputs_written & VARYING_BIT_LAYER) != 0;
      bool writes_prim_id =
         (gs_nir->info.outputs_written & VARYING_BIT_PRIMITIVE_ID) != 0;
      bool writes_psiz =
         (gs_nir->info.outputs_written & VARYING_BIT_PSIZ) != 0;
      nir_foreach_shader_out_variable(var, gs_nir) {
         if (var->data.location == VARYING_SLOT_CULL_DIST0 &&
             glsl_type_is_array(var->type)) {
            cull_dist_count =
               MAX2(cull_dist_count, (uint8_t)MIN2(glsl_get_length(var->type), 8));
         }
         if (var->data.location == VARYING_SLOT_VIEWPORT)
            writes_viewport = true;
         if (var->data.location == VARYING_SLOT_LAYER)
            writes_layer = true;
         if (var->data.location == VARYING_SLOT_PRIMITIVE_ID)
            writes_prim_id = true;
         if (var->data.location == VARYING_SLOT_PSIZ)
            writes_psiz = true;
      }

      uint16_t vertices_out = gs_nir->info.gs.vertices_out;
      uint8_t invocations = MAX2(gs_nir->info.gs.invocations, 1u);
      enum mesa_prim input_prim = gs_nir->info.gs.input_primitive;
      enum mesa_prim output_prim = gs_nir->info.gs.output_primitive;
      enum mesa_prim reduced_out_prim = u_reduced_prim(output_prim);
      uint8_t active_stream_mask = gs_nir->info.gs.active_stream_mask ?: 1;
      unsigned out_vpp = mesa_vertices_per_prim(reduced_out_prim);
      uint32_t max_out_prims =
         vertices_out >= out_vpp ? (uint32_t)(vertices_out - out_vpp + 1u) : 0u;

      shader->clip_dist_count = clip_dist_count;
      shader->cull_dist_count = cull_dist_count;
      shader->writes_viewport = writes_viewport ? 1 : 0;
      shader->gs.vertices_out = vertices_out;
      shader->gs.invocations = invocations;
      shader->gs.input_prim = (uint8_t)input_prim;
      shader->gs.output_prim = (uint8_t)output_prim;
      shader->gs.reduced_out_prim = (uint8_t)reduced_out_prim;
      shader->gs.active_stream_mask = active_stream_mask;
      shader->gs.writes_prim_id = writes_prim_id ? 1 : 0;
      shader->gs.writes_layer = writes_layer ? 1 : 0;
      shader->gs.writes_psiz = writes_psiz ? 1 : 0;

      /* Lower user descriptors, UBOs, SSBOs, textures, images */
      panvk_lower_nir(dev, gs_nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      nir_assign_io_var_locations(gs_nir, nir_var_shader_in);
      nir_assign_io_var_locations(gs_nir, nir_var_shader_out);
      NIR_PASS(_, gs_nir, nir_lower_var_copies);
      NIR_PASS(_, gs_nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, gs_nir, nir_lower_io,
               nir_var_shader_in | nir_var_shader_out, glsl_type_size, 0);
      NIR_PASS(_, gs_nir, nir_opt_constant_folding);

      struct gs_output_collect_ctx collect = {
         .rast_stream =
            (!state || !state->rs ||
             BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_RS_RASTERIZATION_STREAM))
               ? UINT32_MAX
               : state->rs->rasterization_stream,
      };
      nir_shader_intrinsics_pass(gs_nir, gs_collect_outputs_intr,
                                 nir_metadata_all, &collect);
      collect.outputs_mask |= VARYING_BIT_POS;
      uint32_t gs_out_stride_B = util_bitcount64(collect.outputs_mask) * 16u;

      shader->gs.outputs_mask = collect.outputs_mask;
      shader->gs.out_stride_B = gs_out_stride_B;
      shader->gs.pos_slot_off =
         (uint8_t)(gs_slot_byte_offset(collect.outputs_mask, VARYING_SLOT_POS) / 16u);
      if (writes_viewport && (collect.outputs_mask & VARYING_BIT_VIEWPORT)) {
         shader->gs.vp_slot_off =
            (uint8_t)(gs_slot_byte_offset(collect.outputs_mask,
                                          VARYING_SLOT_VIEWPORT) / 16u);
      } else {
         shader->gs.vp_slot_off = 0xff;
      }
      if (cull_dist_count > 0) {
         if (collect.outputs_mask & VARYING_BIT_CULL_DIST0) {
            shader->gs.cull_slot_off =
               (uint8_t)(gs_slot_byte_offset(collect.outputs_mask,
                                             VARYING_SLOT_CULL_DIST0) / 16u);
            shader->gs.cull_in_clip_slot = 0;
         } else if (collect.outputs_mask & VARYING_BIT_CLIP_DIST0) {
            shader->gs.cull_slot_off =
               (uint8_t)(gs_slot_byte_offset(collect.outputs_mask,
                                             VARYING_SLOT_CLIP_DIST0) / 16u);
            shader->gs.cull_in_clip_slot = 1;
         } else {
            shader->gs.cull_slot_off = 0xff;
         }
      } else {
         shader->gs.cull_slot_off = 0xff;
      }

      /* 1. Synthesize and compile PANVK_GS_VARIANT_RAST (hardware IDVS VS) */
      nir_shader *rast_nir = panvk_build_gs_rast_vs(
         &collect, gs_out_stride_B, clip_dist_count, cull_dist_count,
         writes_psiz, writes_layer, writes_prim_id, inputs.view_mask != 0);
      pan_nir_lower_mediump_io(rast_nir);

      struct pan_varying_layout rast_varying_layout;
      pan_varying_collect_formats(&rast_varying_layout, rast_nir, PAN_ARCH);
      pan_build_varying_layout_compact(&rast_varying_layout, rast_nir, PAN_ARCH);

      struct pan_compile_inputs rast_inputs = inputs;
      rast_inputs.varying_layout = &rast_varying_layout;
      rast_inputs.view_mask = 0;

      struct panvk_shader_variant *rast_variant =
         &shader->variants[PANVK_GS_VARIANT_RAST];
      struct panvk_shader_desc_info rast_desc_info = {0};
      rast_variant->own_bin = true;
      result = panvk_compile_nir(dev, rast_nir, info->flags, &rast_inputs,
                                 state, noperspective_varyings,
                                 &rast_desc_info, rast_variant);
      ralloc_free(rast_nir);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }

      /* 2. Lower user GS -> Compute Shader (PANVK_GS_VARIANT_CS) */
      if (gs_nir->xfb_info && gs_nir->xfb_info->output_count > 0) {
         const nir_xfb_info *xfb_info = gs_nir->xfb_info;
         shader->xfb.buffers_written = xfb_info->buffers_written;
         for (unsigned b = 0; b < PANVK_MAX_XFB_BUFFERS; b++) {
            shader->xfb.strides[b] = xfb_info->buffers[b].stride;
            if ((xfb_info->buffers_written & BITFIELD_BIT(b)) &&
                xfb_info->buffer_to_stream[b] < PANVK_MAX_XFB_STREAMS) {
               shader->xfb.stream_buffers[xfb_info->buffer_to_stream[b]] |=
                  BITFIELD_BIT(b);
            }
         }

         /* Count copy entries (at most 4 entries per nir_xfb_output_info) */
         uint32_t max_copies = (uint32_t)xfb_info->output_count * 4u;
         struct panvk_gs_xfb_copy *copies = vk_zalloc2(
            &dev->vk.alloc, pAllocator, max_copies * sizeof(*copies),
            alignof(*copies), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
         if (!copies) {
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         }

         uint32_t copy_count = 0;
         for (unsigned i = 0; i < xfb_info->output_count; i++) {
            const nir_xfb_output_info *out = &xfb_info->outputs[i];
            if (out->buffer >= PANVK_MAX_XFB_BUFFERS)
               continue;
            uint8_t stream = xfb_info->buffer_to_stream[out->buffer];
            if (stream >= PANVK_MAX_XFB_STREAMS)
               continue;
            if (!xfb_info->buffers[out->buffer].stride || !out->component_mask)
               continue;

            bool has_loc = out->location < 64 &&
                           (collect.outputs_mask & BITFIELD64_BIT(out->location));
            uint32_t slot_off =
               has_loc ? gs_slot_byte_offset(collect.outputs_mask, out->location)
                       : 0u;

            if (out->data_is_16bit) {
               u_foreach_bit(c, out->component_mask) {
                  copies[copy_count++] = (struct panvk_gs_xfb_copy){
                     .src_off_B = has_loc
                        ? (uint16_t)(slot_off + c * 4u + (out->high_16bits ? 2u : 0u))
                        : 0xffffu,
                     .dst_off_B =
                        (uint16_t)(out->offset + (c - out->component_offset) * 2u),
                     .buffer = out->buffer,
                     .size_B = 2,
                     .stream = stream,
                  };
               }
            } else {
               unsigned mask = out->component_mask;
               while (mask) {
                  unsigned c_start = ffs(mask) - 1;
                  unsigned run = 0;
                  while ((c_start + run) < 4 && (mask & BITFIELD_BIT(c_start + run))) {
                     mask &= ~BITFIELD_BIT(c_start + run);
                     run++;
                  }
                  copies[copy_count++] = (struct panvk_gs_xfb_copy){
                     .src_off_B =
                        has_loc ? (uint16_t)(slot_off + c_start * 4u) : 0xffffu,
                     .dst_off_B =
                        (uint16_t)(out->offset + (c_start - out->component_offset) * 4u),
                     .buffer = out->buffer,
                     .size_B = (uint8_t)(run * 4u),
                     .stream = stream,
                  };
               }
            }
         }
         shader->gs_xfb_copies = copies;
         shader->gs_xfb_copy_count = copy_count;
      }

      NIR_PASS(_, gs_nir, nir_opt_dce);
      NIR_PASS(_, gs_nir, nir_remove_dead_variables,
               nir_var_shader_in | nir_var_shader_out, NULL);

      gs_nir->info.stage = MESA_SHADER_COMPUTE;
      gs_nir->info.workgroup_size[0] = 64;
      gs_nir->info.workgroup_size[1] = 1;
      gs_nir->info.workgroup_size[2] = 1;
      gs_nir->info.workgroup_size_variable = false;
      gs_nir->info.has_transform_feedback_varyings = false;
      gs_nir->info.inputs_read = 0;
      gs_nir->info.outputs_written = 0;
      ralloc_free(gs_nir->xfb_info);
      gs_nir->xfb_info = NULL;
      gs_nir->options = pan_get_nir_shader_compiler_options(
         PAN_ARCH, MESA_SHADER_COMPUTE, false);

      NIR_PASS(_, gs_nir, panvk_nir_lower_gs_to_cs, collect.outputs_mask,
               gs_out_stride_B, vertices_out, max_out_prims, output_prim,
               invocations, active_stream_mask);
      NIR_PASS(_, gs_nir, nir_lower_vars_to_ssa);

      nir_lower_compute_system_values_options gs_cs_opts = {
         .has_base_workgroup_id = false,
      };
      NIR_PASS(_, gs_nir, nir_lower_compute_system_values, &gs_cs_opts);
      NIR_PASS(_, gs_nir, nir_opt_dce);
      NIR_PASS(_, gs_nir, nir_remove_dead_variables,
               nir_var_shader_in | nir_var_shader_out | nir_var_function_temp,
               NULL);
      NIR_PASS(_, gs_nir, nir_opt_constant_folding);
      gs_nir->info.writes_memory = true;

      struct pan_compile_inputs gs_cs_inputs = inputs;
      gs_cs_inputs.varying_layout = NULL;
      gs_cs_inputs.view_mask = 0;

      struct panvk_shader_variant *gs_cs_variant =
         &shader->variants[PANVK_GS_VARIANT_CS];
      gs_cs_variant->own_bin = true;
      result = panvk_compile_nir(dev, gs_nir, info->flags, &gs_cs_inputs,
                                 state, NULL, &shader->desc_info,
                                 gs_cs_variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
   }
#endif

   case MESA_SHADER_FRAGMENT: {
      struct panvk_shader_variant *variant =
         &shader->variants[PANVK_FS_VARIANT_HW];

      nir_shader *nir = info->nir;

#if PAN_ARCH >= 10
      const bool static_depth_bounds =
         state && state->ds &&
         state->ds->depth.bounds_test.enable &&
         !BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_DS_DEPTH_BOUNDS_TEST_ENABLE);
      const bool needs_depth_bounds =
         !state || !state->ds ||
         state->ds->depth.bounds_test.enable ||
         BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_DS_DEPTH_BOUNDS_TEST_ENABLE);
      const bool needs_stats =
         dev->vk.enabled_features.pipelineStatisticsQuery;
      const bool use_lazy = PANVK_PERF(FS_LAZY_VARIANTS);
      const bool eager_db =
         needs_depth_bounds && (!use_lazy || static_depth_bounds);
      const bool eager_stats = needs_stats && !use_lazy;
      const bool defer_db = needs_depth_bounds && !eager_db;
      const bool defer_stats = needs_stats && !eager_stats;
      nir_shader *db_nir =
         eager_db ? nir_shader_clone(NULL, info->nir) : NULL;
      nir_shader *stats_nir =
         eager_stats ? nir_shader_clone(NULL, info->nir) : NULL;
      bool has_clip_demote = false;
#endif

      if (state && state->ms && state->ms->sample_shading_enable)
         nir->info.fs.uses_sample_shading = true;

      /* We need to lower input attachments before we lower descriptors */
      NIR_PASS(_, nir, panvk_per_arch(nir_lower_input_attachment_loads),
               state, &variant->fs.input_attachment_read);

      NIR_PASS(_, nir, panvk_nir_lower_tile_image,
               &variant->fs.tile_image_color_read,
               &variant->fs.tile_image_z_read,
               &variant->fs.tile_image_s_read);

#if PAN_ARCH >= 9
      {
         uint8_t clip_dist_mask = 0;
         if (vs_clip_dist_count >= 0) {
            clip_dist_mask = BITFIELD_MASK(MIN2(vs_clip_dist_count, 8));
         } else if (vs_varying_layout) {
            clip_dist_mask = varying_layout_clip_dist_mask(vs_varying_layout);
         } else if (nir->info.clip_distance_array_size > 0) {
            clip_dist_mask =
               BITFIELD_MASK(MIN2(nir->info.clip_distance_array_size, 8));
         }
         if (clip_dist_mask) {
            NIR_PASS(_, nir, panvk_nir_lower_clip_fs, clip_dist_mask);
#if PAN_ARCH >= 10
            has_clip_demote = true;
#endif
         }
      }
#endif

      /* Lower input intrinsics for fragment shaders early to get the max
       * number of varying loads, as this number is required during descriptor
       * lowering for v9+.
       */
      nir_assign_io_var_locations(nir, nir_var_shader_in);

      /* VS (if known) decides the memory layout */
      inputs.varying_layout = vs_varying_layout;

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      nir_assign_io_var_locations(nir, nir_var_shader_out);
      panvk_lower_nir_io(nir);

      const uint8_t valid_color_outputs = panvk_fs_valid_color_outputs(state);
      bool pruned = false;
      NIR_PASS(pruned, nir, panvk_nir_prune_fs_color_outputs,
               valid_color_outputs);
      if (pruned)
         NIR_PASS(_, nir, nir_opt_dce);

#if PAN_ARCH >= 10
      NIR_PASS(_, nir, panvk_nir_lower_viewport_index_fs);

      /* Snapshot the descriptor-lowered NIR (before pan_nir_lower_fs_outputs)
       * so DEPTH_BOUNDS / STATISTICS variants can be compiled lazily on first
       * draw that actually activates them, avoiding 3x compile overhead. */
      if (defer_db || defer_stats) {
         struct panvk_fs_lazy_state *lazy = calloc(1, sizeof(*lazy));
         if (!lazy) {
            ralloc_free(db_nir);
            ralloc_free(stats_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         }
         struct blob nir_blob;
         blob_init(&nir_blob);
         nir_serialize(&nir_blob, nir, false);
         if (nir_blob.out_of_memory || nir_blob.size == 0) {
            blob_finish(&nir_blob);
            free(lazy);
            ralloc_free(db_nir);
            ralloc_free(stats_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         }
         lazy->nir_blob = malloc(nir_blob.size);
         if (!lazy->nir_blob) {
            blob_finish(&nir_blob);
            free(lazy);
            ralloc_free(db_nir);
            ralloc_free(stats_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         }
         memcpy(lazy->nir_blob, nir_blob.data, nir_blob.size);
         lazy->nir_blob_size = (uint32_t)nir_blob.size;
         blob_finish(&nir_blob);

         lazy->inputs = inputs;
         lazy->inputs.varying_layout = NULL;
         if (vs_varying_layout) {
            lazy->varying_layout = *vs_varying_layout;
            lazy->has_varying_layout = true;
         }
         lazy->shader_flags = info->flags;
         lazy->view_mask = (state && state->mv) ? state->mv->view_mask : 0;
         if (state && state->ial) {
            lazy->has_ial = true;
            lazy->ial = *state->ial;
         }
         lazy->needs_stats_in_db = needs_stats;
         lazy->has_clip_demote = has_clip_demote;
         lazy->hw_input_attachment_read = variant->fs.input_attachment_read;
         lazy->hw_tile_image_color_read = variant->fs.tile_image_color_read;
         lazy->hw_tile_image_z_read = variant->fs.tile_image_z_read;
         lazy->hw_tile_image_s_read = variant->fs.tile_image_s_read;
         shader->fs_lazy = lazy;
      }
#endif

      /* Lower FS outputs now so that we can lower load_blend_descriptor_pan
       * to a driver-provided FAU instead of using the blend descriptors
       * uploaded by the hardware.  See panvk_vX_blend.c for details.
       */
      NIR_PASS(_, nir, pan_nir_lower_fs_outputs, false,
               0 /* fragcolor_nr_cbufs */);

      variant->own_bin = true;

      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings,
                                 &shader->desc_info, variant);
      if (result != VK_SUCCESS) {
#if PAN_ARCH >= 10
         ralloc_free(db_nir);
         ralloc_free(stats_nir);
#endif
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }

      #if PAN_ARCH >= 9
      /* LD_VAR_BUF[_IMM] has a fixed-size offset, when shaders overflow
       * that they fall back to LD_VAR[_IMM] and require descriptors.
       * TODO: We could only emit descriptors that overflow the offset,
       *       saving a bit of space.
       */
      shader->desc_info.fs_varying_attr_desc_count =
         variant->info.bifrost.uses_ld_var ? nir->num_inputs : 0;
      #endif

#if PAN_ARCH >= 10
      if (eager_db) {
         struct panvk_shader_variant *db_variant =
            &shader->variants[PANVK_FS_VARIANT_DEPTH_BOUNDS];
         struct panvk_shader_desc_info db_desc_info = {0};

         if (state && state->ms && state->ms->sample_shading_enable)
            db_nir->info.fs.uses_sample_shading = true;

         /* Insert statistics counter first so depth_bounds and clip_fs
          * prepend their demote_if checks ahead of it. */
         if (needs_stats)
            NIR_PASS(_, db_nir, panvk_nir_lower_fs_statistics);

         NIR_PASS(_, db_nir, panvk_nir_lower_depth_bounds_fs);

         NIR_PASS(_, db_nir, panvk_per_arch(nir_lower_input_attachment_loads),
                  state, &db_variant->fs.input_attachment_read);

         NIR_PASS(_, db_nir, panvk_nir_lower_tile_image,
                  &db_variant->fs.tile_image_color_read,
                  &db_variant->fs.tile_image_z_read,
                  &db_variant->fs.tile_image_s_read);

         {
            uint8_t clip_dist_mask = 0;
            if (vs_clip_dist_count >= 0) {
               clip_dist_mask = BITFIELD_MASK(MIN2(vs_clip_dist_count, 8));
            } else if (vs_varying_layout) {
               clip_dist_mask = varying_layout_clip_dist_mask(vs_varying_layout);
            } else if (db_nir->info.clip_distance_array_size > 0) {
               clip_dist_mask =
                  BITFIELD_MASK(MIN2(db_nir->info.clip_distance_array_size, 8));
            }
            if (clip_dist_mask)
               NIR_PASS(_, db_nir, panvk_nir_lower_clip_fs, clip_dist_mask);
         }

         nir_assign_io_var_locations(db_nir, nir_var_shader_in);

         panvk_lower_nir(dev, db_nir, info->set_layout_count, info->set_layouts,
                         info->robustness, state, &db_desc_info, false);

         nir_assign_io_var_locations(db_nir, nir_var_shader_out);
         panvk_lower_nir_io(db_nir);
         bool db_pruned = false;
         NIR_PASS(db_pruned, db_nir, panvk_nir_prune_fs_color_outputs,
                  valid_color_outputs);
         if (db_pruned)
            NIR_PASS(_, db_nir, nir_opt_dce);
         NIR_PASS(_, db_nir, panvk_nir_lower_viewport_index_fs);
         NIR_PASS(_, db_nir, pan_nir_lower_fs_outputs, false, 0);

         db_variant->own_bin = true;
         result = panvk_compile_nir(dev, db_nir, info->flags, &inputs, state,
                                    noperspective_varyings, &shader->desc_info,
                                    db_variant);
         if (result == VK_SUCCESS && db_variant->info.bifrost.uses_ld_var) {
            shader->desc_info.fs_varying_attr_desc_count =
               MAX2(shader->desc_info.fs_varying_attr_desc_count,
                    db_nir->num_inputs);
         }
         ralloc_free(db_nir);
         if (result != VK_SUCCESS) {
            ralloc_free(stats_nir);
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }

      if (eager_stats) {
         struct panvk_shader_variant *stats_variant =
            &shader->variants[PANVK_FS_VARIANT_STATISTICS];
         struct panvk_shader_desc_info stats_desc_info = {0};

         if (state && state->ms && state->ms->sample_shading_enable)
            stats_nir->info.fs.uses_sample_shading = true;

         /* Insert statistics counter before clip_fs so clip_fs prepends its
          * demote_if check ahead of it. */
         NIR_PASS(_, stats_nir, panvk_nir_lower_fs_statistics);

         NIR_PASS(_, stats_nir, panvk_per_arch(nir_lower_input_attachment_loads),
                  state, &stats_variant->fs.input_attachment_read);

         NIR_PASS(_, stats_nir, panvk_nir_lower_tile_image,
                  &stats_variant->fs.tile_image_color_read,
                  &stats_variant->fs.tile_image_z_read,
                  &stats_variant->fs.tile_image_s_read);

         {
            uint8_t clip_dist_mask = 0;
            if (vs_clip_dist_count >= 0) {
               clip_dist_mask = BITFIELD_MASK(MIN2(vs_clip_dist_count, 8));
            } else if (vs_varying_layout) {
               clip_dist_mask = varying_layout_clip_dist_mask(vs_varying_layout);
            } else if (stats_nir->info.clip_distance_array_size > 0) {
               clip_dist_mask =
                  BITFIELD_MASK(MIN2(stats_nir->info.clip_distance_array_size, 8));
            }
            if (clip_dist_mask)
               NIR_PASS(_, stats_nir, panvk_nir_lower_clip_fs, clip_dist_mask);
         }

         nir_assign_io_var_locations(stats_nir, nir_var_shader_in);

         panvk_lower_nir(dev, stats_nir, info->set_layout_count,
                         info->set_layouts, info->robustness, state,
                         &stats_desc_info, false);

         nir_assign_io_var_locations(stats_nir, nir_var_shader_out);
         panvk_lower_nir_io(stats_nir);
         bool stats_pruned = false;
         NIR_PASS(stats_pruned, stats_nir, panvk_nir_prune_fs_color_outputs,
                  valid_color_outputs);
         if (stats_pruned)
            NIR_PASS(_, stats_nir, nir_opt_dce);
         NIR_PASS(_, stats_nir, panvk_nir_lower_viewport_index_fs);
         NIR_PASS(_, stats_nir, pan_nir_lower_fs_outputs, false, 0);

         stats_variant->own_bin = true;
         result = panvk_compile_nir(dev, stats_nir, info->flags, &inputs, state,
                                    noperspective_varyings, &shader->desc_info,
                                    stats_variant);
         if (result == VK_SUCCESS && stats_variant->info.bifrost.uses_ld_var) {
            shader->desc_info.fs_varying_attr_desc_count =
               MAX2(shader->desc_info.fs_varying_attr_desc_count,
                    stats_nir->num_inputs);
         }
         ralloc_free(stats_nir);
         if (result != VK_SUCCESS) {
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }
#endif

      break;
   }

   case MESA_SHADER_COMPUTE: {
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);

      nir_shader *nir = info->nir;

#if PAN_ARCH >= 10 && defined(PANVK_HAS_RT)
      if (info->flags & VK_SHADER_CREATE_UNALIGNED_DISPATCH_BIT_MESA) {
         nir_function_impl *impl = nir_shader_get_entrypoint(nir);
         nir_builder ub = nir_builder_at(nir_before_impl(impl));
         nir_def *global_x =
            nir_channel(&ub, nir_load_global_invocation_id(&ub, 32), 0);
         nir_def *max_x =
            load_sysval(&ub, compute, 32, unaligned_invocations_x);
         nir_push_if(&ub, nir_uge(&ub, global_x, max_x));
         nir_jump(&ub, nir_jump_return);
         nir_pop_if(&ub, NULL);
         nir_progress(true, impl, nir_metadata_none);

         NIR_PASS(_, nir, nir_lower_returns);
         nir_lower_compute_system_values_options csv_opts = {
            .has_base_workgroup_id = true,
         };
         NIR_PASS(_, nir, nir_lower_compute_system_values, &csv_opts);
      }
#endif

#if PAN_ARCH >= 9
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      variant->info.cs.allow_merging_workgroups =
         !(info->flags & VK_SHADER_CREATE_UNALIGNED_DISPATCH_BIT_MESA) &&
         valhall_can_merge_workgroups(nir);

      /* With merged workgroups, we need to use different divergence analysis
       * options to take into account that threads from different workgroups
       * may be in the same subgroup */
      if (variant->info.cs.allow_merging_workgroups) {
         nir->options = pan_get_nir_shader_compiler_options(
            PAN_ARCH, MESA_SHADER_COMPUTE, true);
         /* Invalidate the old divergence analysis */
         nir_foreach_function_impl(impl, nir)
            nir_progress(true, impl, ~nir_metadata_divergence);
      }
#endif

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info,
                      variant->info.cs.allow_merging_workgroups);

      variant->own_bin = true;

      result = panvk_compile_nir_ex(dev, nir, info->flags, &inputs, state,
                                    noperspective_varyings,
                                    &shader->desc_info, variant, true);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
   }

   default:
      UNREACHABLE("Unknown shader stage");
   }

   panvk_shader_foreach_variant(shader, variant) {
      result = panvk_shader_upload(dev, variant, pAllocator);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
#if PAN_ARCH >= 10
      if (variant->bin_size) {
         unsigned vidx = variant - shader->variants;
         shader->compiled_variant_mask |= BITFIELD_BIT(vidx);
      }
#endif
   }

   *shader_out = &shader->vk;

   return result;
}

#if PAN_ARCH >= 10
const struct panvk_shader_variant *
panvk_per_arch(shader_get_fs_variant_lazy)(struct panvk_device *dev,
                                           struct panvk_shader *shader,
                                           enum panvk_fs_variant vidx,
                                           VkResult *err_out)
{
   assert(shader && shader->vk.stage == MESA_SHADER_FRAGMENT);
   assert(vidx == PANVK_FS_VARIANT_DEPTH_BOUNDS ||
          vidx == PANVK_FS_VARIANT_STATISTICS);

   const uint32_t bit = BITFIELD_BIT(vidx);
   if (likely(__atomic_load_n(&shader->compiled_variant_mask, __ATOMIC_ACQUIRE) & bit))
      return &shader->variants[vidx];

   simple_mtx_lock(&shader->lazy_lock);
   if (__atomic_load_n(&shader->compiled_variant_mask, __ATOMIC_ACQUIRE) & bit) {
      simple_mtx_unlock(&shader->lazy_lock);
      return &shader->variants[vidx];
   }

   const struct panvk_fs_lazy_state *lazy = shader->fs_lazy;
   if (!lazy || !lazy->nir_blob || !lazy->nir_blob_size) {
      simple_mtx_unlock(&shader->lazy_lock);
      return NULL;
   }

   struct blob_reader reader;
   blob_reader_init(&reader, lazy->nir_blob, lazy->nir_blob_size);
   nir_shader *nir = nir_deserialize(
      NULL, pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_FRAGMENT, false),
      &reader);
   if (!nir) {
      if (err_out)
         *err_out = panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      simple_mtx_unlock(&shader->lazy_lock);
      return NULL;
   }

   struct panvk_shader_variant *var = &shader->variants[vidx];
   memset(var, 0, sizeof(*var));
   var->fs.input_attachment_read = lazy->hw_input_attachment_read;
   var->fs.tile_image_color_read = lazy->hw_tile_image_color_read;
   var->fs.tile_image_z_read = lazy->hw_tile_image_z_read;
   var->fs.tile_image_s_read = lazy->hw_tile_image_s_read;

   if (vidx == PANVK_FS_VARIANT_STATISTICS) {
      NIR_PASS(_, nir, panvk_nir_lower_fs_statistics_at, lazy->has_clip_demote);
   } else {
      /* DEPTH_BOUNDS: insert statistics first (after clip demote if present),
       * then prepend depth_bounds demote_if ahead of it. */
      if (lazy->needs_stats_in_db)
         NIR_PASS(_, nir, panvk_nir_lower_fs_statistics_at, lazy->has_clip_demote);
      NIR_PASS(_, nir, panvk_nir_lower_depth_bounds_fs);

      uint32_t db_color_read = 0;
      bool db_z_read = false, db_s_read = false;
      NIR_PASS(_, nir, panvk_nir_lower_tile_image, &db_color_read, &db_z_read,
               &db_s_read);
      var->fs.tile_image_color_read |= db_color_read;
      var->fs.tile_image_z_read |= db_z_read;
      var->fs.tile_image_s_read |= db_s_read;
   }

   NIR_PASS(_, nir, pan_nir_lower_fs_outputs, false, 0);

   struct pan_compile_inputs inputs = lazy->inputs;
   if (lazy->has_varying_layout)
      inputs.varying_layout = &lazy->varying_layout;

   struct vk_multiview_state mv_state = {
      .view_mask = lazy->view_mask,
   };
   struct vk_graphics_pipeline_state st = {
      .mv = &mv_state,
      .ial = lazy->has_ial ? &lazy->ial : NULL,
   };

   var->own_bin = true;
   panvk_per_arch(compiler_lock)();
   VkResult res = panvk_compile_nir(dev, nir, lazy->shader_flags, &inputs, &st,
                                    NULL, &shader->desc_info, var);
   panvk_per_arch(compiler_unlock)();
   ralloc_free(nir);

   if (res == VK_SUCCESS)
      res = panvk_shader_upload(dev, var, &dev->vk.alloc);

   if (res != VK_SUCCESS) {
      panvk_shader_variant_destroy(var);
      memset(var, 0, sizeof(*var));
      if (err_out)
         *err_out = res;
      simple_mtx_unlock(&shader->lazy_lock);
      return NULL;
   }

   __atomic_store_n(&shader->compiled_variant_mask,
                    shader->compiled_variant_mask | bit, __ATOMIC_RELEASE);
   simple_mtx_unlock(&shader->lazy_lock);
   return var;
}
#endif

#if PAN_ARCH >= 10
VkResult
panvk_per_arch(create_depth_bounds_null_fs)(struct panvk_device *dev,
                                            struct vk_shader **shader_out)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_FRAGMENT, false),
      "panvk_depth_bounds_null_fs");

   struct vk_depth_stencil_state ds = {
      .depth.bounds_test.enable = true,
   };
   struct vk_graphics_pipeline_state state = {
      .ds = &ds,
   };
   struct vk_pipeline_robustness_state robustness = {0};
   struct vk_shader_compile_info info = {
      .stage = MESA_SHADER_FRAGMENT,
      .nir = b.shader,
      .robustness = &robustness,
   };

   VkResult result = panvk_compile_shader(dev, &info, &state, NULL, -1, NULL,
                                          NULL, shader_out);
   ralloc_free(b.shader);
   return result;
}
#endif

VkResult
panvk_per_arch(create_shader_from_binary)(struct panvk_device *dev,
                                          const struct pan_shader_info *info,
                                          struct pan_compute_dim local_size,
                                          const void *bin_ptr, size_t bin_size,
                                          struct panvk_shader **shader_out)
{
   struct panvk_shader *shader;
   VkResult result;

   size_t size =
      sizeof(struct panvk_shader) + sizeof(struct panvk_shader_variant) *
                                       panvk_shader_num_variants(info->stage);
   shader = vk_shader_zalloc(&dev->vk, &panvk_shader_ops, info->stage,
                             &dev->vk.alloc, size);
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
#if PAN_ARCH >= 10
   simple_mtx_init(&shader->lazy_lock, mtx_plain);
#endif

   assert(panvk_shader_num_variants(info->stage) == 1);

   struct panvk_shader_variant *variant = &shader->variants[0];
   variant->info = *info;
   variant->cs.local_size = local_size;
   variant->bin_ptr = bin_ptr;
   variant->bin_size = bin_size;
   variant->own_bin = false;
   variant->nir_str = NULL;
   variant->asm_str = NULL;

   result = panvk_shader_upload(dev, variant, &dev->vk.alloc);

   if (result != VK_SUCCESS) {
      panvk_shader_destroy(&dev->vk, &shader->vk, &dev->vk.alloc);
      return result;
   }

   *shader_out = shader;

   return result;
}

static VkResult
compile_shaders(struct vk_device *vk_dev, uint32_t shader_count,
                struct vk_shader_compile_info *infos,
                const struct vk_graphics_pipeline_state *state,
                const struct vk_features *enabled_features,
                const VkAllocationCallbacks *pAllocator,
                struct vk_shader **shaders_out)
{
   struct panvk_device *dev = to_panvk_device(vk_dev);
   bool use_static_noperspective = false;
   uint32_t noperspective_varyings = 0;
   VkResult result;
   int32_t i;

   /* If we are linking VS and FS, we can use the static interpolation
    * qualifiers from the FS in the VS.  Vulkan runtime passes us shaders in
    * stage order, so the FS will always be last if it exists.
    */
   if (infos[shader_count - 1].nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir_shader *nir = infos[shader_count - 1].nir;
      noperspective_varyings = pan_nir_collect_noperspective_varyings_fs(nir);
      use_static_noperspective = true;
   }

   /* Vulkan runtime passes us shaders in stage order */
   for (i = 0; i < shader_count; i++) {
      const uint32_t *noperspective_varyings_ptr =
         use_static_noperspective ? &noperspective_varyings : NULL;

      /* For fragment shaders, Look at the previous stage to see if we can
       * find a varying layout we can use instead of making up our own.
       */
      const struct pan_varying_layout *vs_varying_layout = NULL;
      int vs_clip_dist_count = -1;
      if (infos[i].stage == MESA_SHADER_FRAGMENT && i > 0 &&
          infos[i - 1].next_stage_mask == VK_SHADER_STAGE_FRAGMENT_BIT) {
         struct panvk_shader *prev_shader =
            container_of(shaders_out[i - 1], struct panvk_shader, vk);
#if PAN_ARCH >= 10
         vs_clip_dist_count = prev_shader->clip_dist_count;
#endif

         /* The last geometry stage before the FS will always have a HW vertex
          * shader variant.
          */
         panvk_shader_foreach_variant(prev_shader, variant) {
            if (variant->info.stage == MESA_SHADER_VERTEX) {
               vs_varying_layout = &variant->info.varyings.formats;
               pan_varying_layout_require_layout(vs_varying_layout);
               break;
            }
         }
      }

      result = panvk_compile_shader(dev, &infos[i], state, vs_varying_layout,
                                    vs_clip_dist_count,
                                    noperspective_varyings_ptr, pAllocator,
                                    &shaders_out[i]);

      if (result != VK_SUCCESS)
         goto err_cleanup;

      /* Clean up NIR for the current shader */
      ralloc_free(infos[i].nir);
   }

   /* TODO: If we get multiple shaders here, we can perform part of the link
    * logic at compile time. */

   return VK_SUCCESS;

err_cleanup:
   /* Clean up all the shaders before this point */
   for (int32_t j = 0; j < i; j++)
      panvk_shader_destroy(&dev->vk, shaders_out[j], pAllocator);

   /* Clean up all the NIR from this point */
   for (int32_t j = i; j < shader_count; j++)
      ralloc_free(infos[j].nir);

   /* Memset the output array */
   memset(shaders_out, 0, shader_count * sizeof(*shaders_out));

   return result;
}

static simple_mtx_t compiler_mutex = SIMPLE_MTX_INITIALIZER;

void
panvk_per_arch(compiler_lock)(void)
{
   if (pan_will_dump_shaders(PAN_ARCH) || PANVK_DEBUG(NIR))
      simple_mtx_lock(&compiler_mutex);
}

void
panvk_per_arch(compiler_unlock)(void)
{
   if (pan_will_dump_shaders(PAN_ARCH) || PANVK_DEBUG(NIR))
      simple_mtx_unlock(&compiler_mutex);
}

static VkResult
panvk_compile_shaders(struct vk_device *vk_dev, uint32_t shader_count,
                      struct vk_shader_compile_info *infos,
                      const struct vk_graphics_pipeline_state *state,
                      const struct vk_features *enabled_features,
                      const VkAllocationCallbacks *pAllocator,
                      struct vk_shader **shaders_out)
{
   panvk_per_arch(compiler_lock)();

   VkResult result = compile_shaders(vk_dev, shader_count, infos, state,
                                     enabled_features, pAllocator,
                                     shaders_out);

   panvk_per_arch(compiler_unlock)();

   return result;
}

static VkResult
shader_desc_info_deserialize(struct panvk_device *dev,
                             struct blob_reader *blob,
                             struct panvk_shader *shader)
{
   shader->desc_info.used_set_mask = blob_read_uint32(blob);

#if PAN_ARCH < 9
   shader->desc_info.dyn_ubos.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_ubos.count >
       ARRAY_SIZE(shader->desc_info.dyn_ubos.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_ubos.map,
                   sizeof(*shader->desc_info.dyn_ubos.map) *
                      shader->desc_info.dyn_ubos.count);
   shader->desc_info.dyn_ssbos.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_ssbos.count >
       ARRAY_SIZE(shader->desc_info.dyn_ssbos.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_ssbos.map,
                   sizeof(*shader->desc_info.dyn_ssbos.map) *
                      shader->desc_info.dyn_ssbos.count);

   uint32_t others_count = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(shader->desc_info.others.count); i++) {
      shader->desc_info.others.count[i] = blob_read_uint32(blob);
      if (shader->desc_info.others.count[i] > UINT32_MAX - others_count)
         return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
      others_count += shader->desc_info.others.count[i];
   }

   if (others_count) {
      struct panvk_pool_alloc_info alloc_info = {
         .size = others_count * sizeof(uint32_t),
         .alignment = sizeof(uint32_t),
      };
      shader->desc_info.others.map =
         panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
      if (!panvk_priv_mem_check_alloc(shader->desc_info.others.map))
         return panvk_error(shader, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_array(shader->desc_info.others.map, 0, uint32_t,
                                 others_count, copy_table) {
         blob_copy_bytes(blob, copy_table, others_count * sizeof(*copy_table));
      }
   }
#else
   shader->desc_info.dyn_bufs.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_bufs.count >
       ARRAY_SIZE(shader->desc_info.dyn_bufs.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_bufs.map,
                   sizeof(*shader->desc_info.dyn_bufs.map) *
                      shader->desc_info.dyn_bufs.count);
   shader->desc_info.fs_varying_attr_desc_count = blob_read_uint32(blob);
#endif

   return VK_SUCCESS;
}

static VkResult
panvk_deserialize_shader_variant(struct vk_device *vk_dev,
                                 struct blob_reader *blob,
                                 const VkAllocationCallbacks *pAllocator,
                                 struct panvk_shader_variant *shader)
{
   struct panvk_device *device = to_panvk_device(vk_dev);
   struct pan_shader_info info;
   VkResult result;

   blob_copy_bytes(blob, &info, sizeof(info));
   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   shader->info = info;
   blob_copy_bytes(blob, &shader->fau, sizeof(shader->fau));
   panvk_shader_variant_init_fau_imm(shader);

   switch (shader->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      blob_copy_bytes(blob, &shader->cs.local_size,
                      sizeof(shader->cs.local_size));
      break;

   case MESA_SHADER_FRAGMENT:
      shader->fs.earlyzs_lut = pan_earlyzs_analyze(&shader->info, PAN_ARCH);
      blob_copy_bytes(blob, &shader->fs.input_attachment_read,
                      sizeof(shader->fs.input_attachment_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_color_read,
                      sizeof(shader->fs.tile_image_color_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_z_read,
                      sizeof(shader->fs.tile_image_z_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_s_read,
                      sizeof(shader->fs.tile_image_s_read));
      break;

   default:
      break;
   }

   shader->bin_size = blob_read_uint32(blob);

   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   if (shader->bin_size) {
      shader->bin_ptr = malloc(shader->bin_size);
      if (shader->bin_ptr == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

      shader->own_bin = true;
      blob_copy_bytes(blob, (void *)shader->bin_ptr, shader->bin_size);
   }

#if PAN_ARCH < 9
   shader->data_size = blob_read_uint32(blob);

   if (shader->data_size) {
      shader->data_ptr = malloc(shader->data_size);

      if (shader->data_ptr == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

      blob_copy_bytes(blob, (void *)shader->data_ptr, shader->data_size);
   }
#endif

   uint32_t nir_str_size = blob_read_uint32(blob);
   uint32_t asm_str_size = blob_read_uint32(blob);
   const char *nir_str = blob_read_bytes(blob, nir_str_size);
   const char *asm_str = blob_read_bytes(blob, asm_str_size);

   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   if (nir_str_size > 0) {
      shader->nir_str = ralloc_strndup(NULL, nir_str, nir_str_size);
      if (shader->nir_str == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (asm_str_size > 0) {
      shader->asm_str = strndup(asm_str, asm_str_size);
      if (shader->asm_str == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   result = panvk_shader_upload(device, shader, pAllocator);

   if (result != VK_SUCCESS)
      return result;

   return result;
}

static VkResult
panvk_deserialize_shader(struct vk_device *vk_dev, struct blob_reader *blob,
                         uint32_t binary_version,
                         const VkAllocationCallbacks *pAllocator,
                         struct vk_shader **shader_out)
{
   struct panvk_device *device = to_panvk_device(vk_dev);
   struct panvk_shader *shader;
   VkResult result;

   mesa_shader_stage stage = blob_read_uint8(blob);
   if (blob->overrun)
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   size_t size =
      sizeof(struct panvk_shader) +
      sizeof(struct panvk_shader_variant) * panvk_shader_num_variants(stage);
   shader =
      vk_shader_zalloc(vk_dev, &panvk_shader_ops, stage, pAllocator, size);
   if (shader == NULL)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
#if PAN_ARCH >= 10
   simple_mtx_init(&shader->lazy_lock, mtx_plain);
#endif

   result = shader_desc_info_deserialize(device, blob, shader);
   if (result != VK_SUCCESS) {
      panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
      return result;
   }

#if PAN_ARCH >= 10
   blob_copy_bytes(blob, &shader->xfb, sizeof(shader->xfb));
   shader->clip_dist_count = blob_read_uint8(blob);
   shader->cull_dist_count = blob_read_uint8(blob);
   shader->writes_viewport = blob_read_uint8(blob);
   shader->vs_gs_outputs_mask = blob_read_uint64(blob);
   blob_copy_bytes(blob, &shader->gs, sizeof(shader->gs));
   blob_copy_bytes(blob, &shader->tcs, sizeof(shader->tcs));
   blob_copy_bytes(blob, &shader->tes, sizeof(shader->tes));
   shader->gs_xfb_copy_count = blob_read_uint32(blob);
   if (blob->overrun) {
      panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }
   if (shader->gs_xfb_copy_count > 0) {
      size_t copies_sz =
         (size_t)shader->gs_xfb_copy_count * sizeof(*shader->gs_xfb_copies);
      shader->gs_xfb_copies = vk_alloc2(
         &vk_dev->alloc, pAllocator, copies_sz, alignof(*shader->gs_xfb_copies),
         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (!shader->gs_xfb_copies) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      blob_copy_bytes(blob, shader->gs_xfb_copies, copies_sz);
      if (blob->overrun) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
      }
   }
#endif

   panvk_shader_foreach_variant(shader, variant) {
      result = panvk_deserialize_shader_variant(vk_dev, blob, pAllocator,
                                                variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return result;
      }
#if PAN_ARCH >= 10
      if (variant->bin_size) {
         unsigned vidx = variant - shader->variants;
         shader->compiled_variant_mask |= BITFIELD_BIT(vidx);
      }
#endif
   }

#if PAN_ARCH >= 10
   uint8_t has_fs_lazy = blob_read_uint8(blob);
   if (blob->overrun) {
      panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }
   if (has_fs_lazy) {
      struct panvk_physical_device *phys_dev =
         to_panvk_physical_device(device->vk.physical);
      struct panvk_fs_lazy_state *lazy = calloc(1, sizeof(*lazy));
      if (!lazy) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      lazy->inputs.arch = blob_read_uint32(blob);
      lazy->inputs.model = phys_dev->model;
      lazy->inputs.view_mask = blob_read_uint32(blob);
      lazy->inputs.robust_modes = blob_read_uint32(blob);
      lazy->inputs.robust_descriptors = blob_read_uint8(blob) != 0;
      lazy->has_varying_layout = blob_read_uint8(blob) != 0;
      if (lazy->has_varying_layout)
         blob_copy_bytes(blob, &lazy->varying_layout, sizeof(lazy->varying_layout));
      lazy->shader_flags = blob_read_uint32(blob);
      lazy->view_mask = blob_read_uint32(blob);
      lazy->has_ial = blob_read_uint8(blob) != 0;
      if (lazy->has_ial)
         blob_copy_bytes(blob, &lazy->ial, sizeof(lazy->ial));
      lazy->needs_stats_in_db = blob_read_uint8(blob) != 0;
      lazy->has_clip_demote = blob_read_uint8(blob) != 0;
      lazy->hw_input_attachment_read = blob_read_uint32(blob);
      lazy->hw_tile_image_color_read = blob_read_uint32(blob);
      lazy->hw_tile_image_z_read = blob_read_uint8(blob) != 0;
      lazy->hw_tile_image_s_read = blob_read_uint8(blob) != 0;
      lazy->nir_blob_size = blob_read_uint32(blob);
      if (blob->overrun || !lazy->nir_blob_size) {
         free(lazy);
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
      }
      lazy->nir_blob = malloc(lazy->nir_blob_size);
      if (!lazy->nir_blob) {
         free(lazy);
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      blob_copy_bytes(blob, lazy->nir_blob, lazy->nir_blob_size);
      shader->fs_lazy = lazy;
      if (blob->overrun) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
      }
   }
#endif

   *shader_out = &shader->vk;

   return VK_SUCCESS;
}

static void
shader_desc_info_serialize(struct blob *blob,
                           const struct panvk_shader *shader)
{
   blob_write_uint32(blob, shader->desc_info.used_set_mask);

#if PAN_ARCH < 9
   blob_write_uint32(blob, shader->desc_info.dyn_ubos.count);
   blob_write_bytes(blob, shader->desc_info.dyn_ubos.map,
                    sizeof(*shader->desc_info.dyn_ubos.map) *
                       shader->desc_info.dyn_ubos.count);
   blob_write_uint32(blob, shader->desc_info.dyn_ssbos.count);
   blob_write_bytes(blob, shader->desc_info.dyn_ssbos.map,
                    sizeof(*shader->desc_info.dyn_ssbos.map) *
                       shader->desc_info.dyn_ssbos.count);

   unsigned others_count = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(shader->desc_info.others.count); i++) {
      blob_write_uint32(blob, shader->desc_info.others.count[i]);
      others_count += shader->desc_info.others.count[i];
   }

   /* No need to wrap this one in panvk_priv_mem_readback(), because the
    * GPU is not supposed to touch it. */
   blob_write_bytes(blob,
                    panvk_priv_mem_host_addr(shader->desc_info.others.map),
                    sizeof(uint32_t) * others_count);
#else
   blob_write_uint32(blob, shader->desc_info.dyn_bufs.count);
   blob_write_bytes(blob, shader->desc_info.dyn_bufs.map,
                    sizeof(*shader->desc_info.dyn_bufs.map) *
                       shader->desc_info.dyn_bufs.count);
   blob_write_uint32(blob, shader->desc_info.fs_varying_attr_desc_count);
#endif
}

static bool
panvk_shader_serialize_variant(struct vk_device *vk_dev,
                               const struct panvk_shader_variant *shader,
                               struct blob *blob)
{
   blob_write_bytes(blob, &shader->info, sizeof(shader->info));
   blob_write_bytes(blob, &shader->fau, sizeof(shader->fau));

   switch (shader->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      blob_write_bytes(blob, &shader->cs.local_size,
                       sizeof(shader->cs.local_size));
      break;

   case MESA_SHADER_FRAGMENT:
      blob_write_bytes(blob, &shader->fs.input_attachment_read,
                       sizeof(shader->fs.input_attachment_read));
      blob_write_bytes(blob, &shader->fs.tile_image_color_read,
                       sizeof(shader->fs.tile_image_color_read));
      blob_write_bytes(blob, &shader->fs.tile_image_z_read,
                       sizeof(shader->fs.tile_image_z_read));
      blob_write_bytes(blob, &shader->fs.tile_image_s_read,
                       sizeof(shader->fs.tile_image_s_read));
      break;

   default:
      break;
   }

   blob_write_uint32(blob, shader->bin_size);
   blob_write_bytes(blob, shader->bin_ptr, shader->bin_size);

#if PAN_ARCH < 9
   blob_write_uint32(blob, shader->data_size);
   blob_write_bytes(blob, shader->data_ptr, shader->data_size);
#endif

   /* Include the terminating NULL in the serialization */
   uint32_t nir_str_size = shader->nir_str ? strlen(shader->nir_str) + 1 : 0;
   uint32_t asm_str_size = shader->asm_str ? strlen(shader->asm_str) + 1 : 0;
   blob_write_uint32(blob, nir_str_size);
   blob_write_uint32(blob, asm_str_size);
   blob_write_bytes(blob, shader->nir_str, nir_str_size);
   blob_write_bytes(blob, shader->asm_str, asm_str_size);

   return !blob->out_of_memory;
}

static bool
panvk_shader_serialize(struct vk_device *vk_dev,
                       const struct vk_shader *vk_shader, struct blob *blob)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   blob_write_uint8(blob, vk_shader->stage);

   shader_desc_info_serialize(blob, shader);

#if PAN_ARCH >= 10
   blob_write_bytes(blob, &shader->xfb, sizeof(shader->xfb));
   blob_write_uint8(blob, shader->clip_dist_count);
   blob_write_uint8(blob, shader->cull_dist_count);
   blob_write_uint8(blob, shader->writes_viewport);
   blob_write_uint64(blob, shader->vs_gs_outputs_mask);
   blob_write_bytes(blob, &shader->gs, sizeof(shader->gs));
   blob_write_bytes(blob, &shader->tcs, sizeof(shader->tcs));
   blob_write_bytes(blob, &shader->tes, sizeof(shader->tes));
   blob_write_uint32(blob, shader->gs_xfb_copy_count);
   if (shader->gs_xfb_copy_count > 0) {
      blob_write_bytes(blob, shader->gs_xfb_copies,
                       (size_t)shader->gs_xfb_copy_count *
                          sizeof(*shader->gs_xfb_copies));
   }
#endif

#if PAN_ARCH >= 10
   simple_mtx_lock(&shader->lazy_lock);
#endif
   panvk_shader_foreach_variant(shader, variant) {
      panvk_shader_serialize_variant(vk_dev, variant, blob);
   }

#if PAN_ARCH >= 10
   const struct panvk_fs_lazy_state *lazy = shader->fs_lazy;
   blob_write_uint8(blob, lazy != NULL ? 1 : 0);
   if (lazy) {
      blob_write_uint32(blob, lazy->inputs.arch);
      blob_write_uint32(blob, lazy->inputs.view_mask);
      blob_write_uint32(blob, lazy->inputs.robust_modes);
      blob_write_uint8(blob, lazy->inputs.robust_descriptors ? 1 : 0);
      blob_write_uint8(blob, lazy->has_varying_layout ? 1 : 0);
      if (lazy->has_varying_layout)
         blob_write_bytes(blob, &lazy->varying_layout, sizeof(lazy->varying_layout));
      blob_write_uint32(blob, lazy->shader_flags);
      blob_write_uint32(blob, lazy->view_mask);
      blob_write_uint8(blob, lazy->has_ial ? 1 : 0);
      if (lazy->has_ial)
         blob_write_bytes(blob, &lazy->ial, sizeof(lazy->ial));
      blob_write_uint8(blob, lazy->needs_stats_in_db ? 1 : 0);
      blob_write_uint8(blob, lazy->has_clip_demote ? 1 : 0);
      blob_write_uint32(blob, lazy->hw_input_attachment_read);
      blob_write_uint32(blob, lazy->hw_tile_image_color_read);
      blob_write_uint8(blob, lazy->hw_tile_image_z_read ? 1 : 0);
      blob_write_uint8(blob, lazy->hw_tile_image_s_read ? 1 : 0);
      blob_write_uint32(blob, lazy->nir_blob_size);
      blob_write_bytes(blob, lazy->nir_blob, lazy->nir_blob_size);
   }
   simple_mtx_unlock(&shader->lazy_lock);
#endif

   return !blob->out_of_memory;
}

static VkResult
panvk_shader_get_executable_properties(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t *executable_count, VkPipelineExecutablePropertiesKHR *properties)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutablePropertiesKHR, out, properties,
                          executable_count);

   panvk_shader_foreach_variant(shader, variant) {
      /* Ignore absent variants */
      if (variant->bin_size == 0)
         continue;

      const char *variant_name = panvk_shader_variant_name(shader, variant);
      const char *stage_name = _mesa_shader_stage_to_string(shader->vk.stage);

      vk_outarray_append_typed(VkPipelineExecutablePropertiesKHR, &out, props)
      {
         props->stages = mesa_to_vk_shader_stage(shader->vk.stage);
         props->subgroupSize = pan_subgroup_size(PAN_ARCH);

         if (variant_name != NULL) {
            VK_PRINT_STR(props->name, "%s %s", variant_name, stage_name);
            VK_PRINT_STR(props->description, "%s %s shader", variant_name,
                         stage_name);
         } else {
            VK_COPY_STR(props->name, stage_name);
            VK_PRINT_STR(props->description, "%s shader", stage_name);
         }
      }

      if (variant->info.stage == MESA_SHADER_VERTEX &&
          variant->info.vs.secondary_offset) {
         vk_outarray_append_typed(VkPipelineExecutablePropertiesKHR, &out,
                                  props)
         {
            props->stages = mesa_to_vk_shader_stage(shader->vk.stage);
            props->subgroupSize = pan_subgroup_size(PAN_ARCH);

            if (variant_name != NULL) {
               VK_PRINT_STR(props->name, "%s %s varying", variant_name,
                            stage_name);
               VK_PRINT_STR(props->description, "%s %s varying shader",
                            variant_name, stage_name);
            } else {
               VK_PRINT_STR(props->name, "%s varying", stage_name);
               VK_PRINT_STR(props->description, "%s varying shader",
                            stage_name);
            }
         }
      }
   }

   return vk_outarray_status(&out);
}

static const struct panvk_shader_variant *
get_variant_from_executable_index(struct panvk_shader *shader,
                                  uint32_t executable_index,
                                  bool *idvs_varying)
{
   *idvs_varying = false;
   uint32_t i = 0;

   panvk_shader_foreach_variant(shader, variant) {
      /* Ignore absent variants */
      if (variant->bin_size == 0)
         continue;

      if (i == executable_index)
         return variant;

      i++;

      /* VS variants that have a separate IDVS varying shader get two indices,
       * the first for the position shader and the second for the varying
       * shader
       */
      if (variant->info.stage == MESA_SHADER_VERTEX &&
          variant->info.vs.secondary_offset) {
         if (i == executable_index) {
            *idvs_varying = true;
            return variant;
         }

         i++;
      }
   }

   return NULL;
}

static VkResult
panvk_shader_get_executable_statistics(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t executable_index, uint32_t *statistic_count,
   VkPipelineExecutableStatisticKHR *statistics)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   bool needs_vary = false;

   const struct panvk_shader_variant *variant =
      get_variant_from_executable_index(shader, executable_index, &needs_vary);
   assert(variant != NULL);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutableStatisticKHR, out, statistics,
                          statistic_count);

   const struct pan_stats *stats =
      needs_vary ? &variant->info.stats_idvs_varying : &variant->info.stats;

   vk_add_pan_stats(out, stats);
   return vk_outarray_status(&out);
}

static bool
write_ir_text(VkPipelineExecutableInternalRepresentationKHR *ir,
              const char *data)
{
   ir->isText = VK_TRUE;

   size_t data_len = strlen(data) + 1;

   if (ir->pData == NULL) {
      ir->dataSize = data_len;
      return true;
   }

   strncpy(ir->pData, data, ir->dataSize);
   if (ir->dataSize < data_len)
      return false;

   ir->dataSize = data_len;
   return true;
}

static VkResult
panvk_shader_get_executable_internal_representations(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t executable_index, uint32_t *internal_representation_count,
   VkPipelineExecutableInternalRepresentationKHR *internal_representations)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutableInternalRepresentationKHR, out,
                          internal_representations,
                          internal_representation_count);

   bool needs_vary = false;

   const struct panvk_shader_variant *variant =
      get_variant_from_executable_index(shader, executable_index, &needs_vary);
   assert(variant != NULL);

   /* XXX: Varying shader assembly */
   if (needs_vary)
      return vk_outarray_status(&out);

   bool incomplete_text = false;

   if (variant->nir_str != NULL) {
      vk_outarray_append_typed(VkPipelineExecutableInternalRepresentationKHR,
                               &out, ir)
      {
         VK_COPY_STR(ir->name, "NIR shader");
         VK_COPY_STR(ir->description,
                     "NIR shader before sending to the back-end compiler");
         if (!write_ir_text(ir, variant->nir_str))
            incomplete_text = true;
      }
   }

   if (variant->asm_str != NULL) {
      vk_outarray_append_typed(VkPipelineExecutableInternalRepresentationKHR,
                               &out, ir)
      {
         VK_COPY_STR(ir->name, "Assembly");
         VK_COPY_STR(ir->description, "Final Assembly");
         if (!write_ir_text(ir, variant->asm_str))
            incomplete_text = true;
      }
   }

   return incomplete_text ? VK_INCOMPLETE : vk_outarray_status(&out);
}

#if PAN_ARCH < 9
static mali_pixel_format
get_varying_format(mesa_shader_stage stage, gl_varying_slot loc,
                   enum pipe_format pfmt)
{
   switch (loc) {
   case VARYING_SLOT_PNTC:
   case VARYING_SLOT_PSIZ:
#if PAN_ARCH <= 6
      return (MALI_R16F << 12) | pan_get_default_swizzle(1);
#else
      return (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_R000;
#endif
   case VARYING_SLOT_POS:
#if PAN_ARCH <= 6
      return (MALI_SNAP_4 << 12) | pan_get_default_swizzle(4);
#else
      return (MALI_SNAP_4 << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
#endif
   default:
      assert(pfmt != PIPE_FORMAT_NONE);
      return GENX(pan_format_from_pipe_format)(pfmt)->hw;
   }
}

static inline enum panvk_varying_buf_id
varying_buf_id(gl_varying_slot loc)
{
   switch (loc) {
   case VARYING_SLOT_POS:
      return PANVK_VARY_BUF_POSITION;
   case VARYING_SLOT_PSIZ:
      return PANVK_VARY_BUF_PSIZ;
   default:
      return PANVK_VARY_BUF_GENERAL;
   }
}

static mali_pixel_format
varying_format(gl_varying_slot loc, enum pipe_format pfmt)
{
   switch (loc) {
   case VARYING_SLOT_PNTC:
   case VARYING_SLOT_PSIZ:
#if PAN_ARCH <= 6
      return (MALI_R16F << 12) | pan_get_default_swizzle(1);
#else
      return (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_R000;
#endif
   case VARYING_SLOT_POS:
#if PAN_ARCH <= 6
      return (MALI_SNAP_4 << 12) | pan_get_default_swizzle(4);
#else
      return (MALI_SNAP_4 << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
#endif
   default:
      return GENX(pan_format_from_pipe_format)(pfmt)->hw;
   }
}

static VkResult
emit_varying_attrs(struct panvk_pool *desc_pool,
                   const struct pan_varying_layout *varyings,
                   const unsigned *bit_sizes, const unsigned *buf_offsets,
                   struct panvk_priv_mem *mem)
{
   const unsigned varying_count = varyings->count;
   if (!varying_count) {
      *mem = (struct panvk_priv_mem){0};
      return VK_SUCCESS;
   }

   *mem = panvk_pool_alloc_desc_array(desc_pool, varying_count, ATTRIBUTE);
   if (!panvk_priv_mem_check_alloc(*mem))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   panvk_priv_mem_write_array(*mem, 0, struct mali_attribute_packed,
                              varying_count, attrs) {
      unsigned attr_idx = 0;

      for (unsigned i = 0; i < varying_count; i++) {
         pan_pack(&attrs[attr_idx++], ATTRIBUTE, cfg) {
            const struct pan_varying_slot *slot =
               pan_varying_layout_slot_at(varyings, i);
            if (!slot)
               continue;

            gl_varying_slot loc = slot->location;

            enum pipe_format pfmt = PIPE_FORMAT_NONE;
            bool is_hw = loc < VARYING_SLOT_VAR0;
            bool is_present = is_hw || bit_sizes[loc] != 0;

            if (is_present && !is_hw) {
               nir_alu_type base_type =
                  nir_alu_type_get_base_type(slot->alu_type);
               pfmt =
                  pan_varying_format(base_type | bit_sizes[loc], slot->ncomps);
            }

            if (!is_present) {
#if PAN_ARCH >= 7
               cfg.format =
                  (MALI_CONSTANT << 12) | MALI_RGB_COMPONENT_ORDER_0000;
#else
               cfg.format = (MALI_CONSTANT << 12) | PAN_V6_SWIZZLE(0, 0, 0, 0);
#endif
            } else {
               cfg.buffer_index = varying_buf_id(loc);
               cfg.offset = buf_offsets[loc];
               cfg.format = varying_format(loc, pfmt);
            }
            cfg.offset_enable = false;
         }
      }
   }

   return VK_SUCCESS;
}

VkResult
panvk_per_arch(link_shaders)(struct panvk_pool *desc_pool,
                             const struct panvk_shader_variant *vs,
                             const struct panvk_shader_variant *fs,
                             struct panvk_shader_link *link)
{
   unsigned buf_strides[PANVK_VARY_BUF_MAX] = {0};
   unsigned buf_offsets[VARYING_SLOT_MAX] = {0};
   unsigned buf_sizes[VARYING_SLOT_MAX] = {0};

   assert(vs && vs->info.stage == MESA_SHADER_VERTEX);
   assert(!fs || fs->info.stage == MESA_SHADER_FRAGMENT);
   const struct pan_varying_layout *vs_layout = &vs->info.varyings.formats;
   pan_varying_layout_require_layout(vs_layout);

   /* Handle the position and point size buffers explicitly, as they are
    * passed through separate buffer pointers to the tiler job.
    */
   const struct pan_varying_slot *vs_pos_slot =
      pan_varying_layout_find_slot(vs_layout, VARYING_SLOT_POS);
   const struct pan_varying_slot *vs_psiz_slot =
      pan_varying_layout_find_slot(vs_layout, VARYING_SLOT_PSIZ);

   if (vs_pos_slot) {
      buf_strides[PANVK_VARY_BUF_POSITION] = sizeof(uint32_t) * 4;
      buf_sizes[VARYING_SLOT_POS] =
         nir_alu_type_get_type_size(vs_pos_slot->alu_type);
   }
   if (vs_psiz_slot) {
      buf_strides[PANVK_VARY_BUF_PSIZ] = sizeof(uint16_t);
      buf_sizes[VARYING_SLOT_PSIZ] =
         nir_alu_type_get_type_size(vs_psiz_slot->alu_type);
   }
   buf_strides[PANVK_VARY_BUF_GENERAL] = vs_layout->generic_size_B;

   /* When no fragment shader is present we can just ignore all
    * generic varyings writes.
    */
   const uint32_t fs_var_count = fs ? fs->info.varyings.formats.count : 0;
   for (uint32_t i = 0; i < fs_var_count; i++) {
      const struct pan_varying_slot *fs_var =
         pan_varying_layout_slot_at(&fs->info.varyings.formats, i);
      if (!fs_var)
         continue;

      const gl_varying_slot pos = fs_var->location;
      /* Skip special varyings. */
      if (pos < VARYING_SLOT_VAR0)
         continue;

      /* Special buffers are handled explicitly before this loop, everything
       * else should be laid out in the general varying buffer.
       */
      assert(varying_buf_id(pos) == PANVK_VARY_BUF_GENERAL);

      const struct pan_varying_slot *vs_slot =
         pan_varying_layout_find_slot(vs_layout, fs_var->location);
      if (vs_slot) {
         buf_offsets[pos] = vs_slot->offset;
         buf_sizes[pos] = nir_alu_type_get_type_size(vs_slot->alu_type);
      }
   }

   panvk_shader_link_cleanup(link);
   VkResult result = emit_varying_attrs(desc_pool, vs_layout, buf_sizes,
                                        buf_offsets, &link->vs.attribs);
   if (result != VK_SUCCESS)
      return result;

   if (fs) {
      pan_varying_layout_require_format(&fs->info.varyings.formats);
      result = emit_varying_attrs(desc_pool, &fs->info.varyings.formats,
                                  buf_sizes, buf_offsets, &link->fs.attribs);
      if (result != VK_SUCCESS)
         return result;
   }

   memcpy(link->buf_strides, buf_strides, sizeof(link->buf_strides));
   return VK_SUCCESS;
}
#endif

static const struct vk_shader_ops panvk_shader_ops = {
   .destroy = panvk_shader_destroy,
   .serialize = panvk_shader_serialize,
   .get_executable_properties = panvk_shader_get_executable_properties,
   .get_executable_statistics = panvk_shader_get_executable_statistics,
   .get_executable_internal_representations =
      panvk_shader_get_executable_internal_representations,
};

static void
panvk_cmd_bind_shader(struct panvk_cmd_buffer *cmd, const mesa_shader_stage stage,
                      struct panvk_shader *shader)
{
   switch (stage) {
   case MESA_SHADER_COMPUTE:
      if (cmd->state.compute.shader != shader) {
         cmd->state.compute.shader = shader;
         compute_state_set_dirty(cmd, CS);
         compute_state_set_dirty(cmd, PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_VERTEX:
      if (cmd->state.gfx.vs.shader != shader) {
         cmd->state.gfx.vs.shader = shader;
         gfx_state_set_dirty(cmd, VS);
         gfx_state_set_dirty(cmd, VS_PUSH_UNIFORMS);
      }
      break;
#if PAN_ARCH >= 10
   case MESA_SHADER_TESS_CTRL:
      if (cmd->state.gfx.tcs.shader != shader) {
         cmd->state.gfx.tcs.shader = shader;
         gfx_state_set_dirty(cmd, TCS);
         gfx_state_set_dirty(cmd, TCS_PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_TESS_EVAL:
      if (cmd->state.gfx.tes.shader != shader) {
         cmd->state.gfx.tes.shader = shader;
         gfx_state_set_dirty(cmd, TES);
         gfx_state_set_dirty(cmd, TES_PUSH_UNIFORMS);
         gfx_state_set_dirty(cmd, VS);
         gfx_state_set_dirty(cmd, VS_PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_GEOMETRY:
      if (cmd->state.gfx.gs.shader != shader) {
         cmd->state.gfx.gs.shader = shader;
         gfx_state_set_dirty(cmd, GS);
         gfx_state_set_dirty(cmd, GS_PUSH_UNIFORMS);
         gfx_state_set_dirty(cmd, VS);
         gfx_state_set_dirty(cmd, VS_PUSH_UNIFORMS);
      }
      break;
#endif
   case MESA_SHADER_FRAGMENT:
      if (cmd->state.gfx.fs.shader != shader) {
         cmd->state.gfx.fs.shader = shader;
         gfx_state_set_dirty(cmd, FS);
         gfx_state_set_dirty(cmd, FS_PUSH_UNIFORMS);
      }
      break;
   default:
      assert(!"Unsupported stage");
      break;
   }
}

static void
panvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd, uint32_t stage_count,
                       const mesa_shader_stage *stages,
                       struct vk_shader **const shaders)
{
   struct panvk_cmd_buffer *cmd =
      container_of(vk_cmd, struct panvk_cmd_buffer, vk);

   for (uint32_t i = 0; i < stage_count; i++) {
      struct panvk_shader *shader =
         container_of(shaders[i], struct panvk_shader, vk);

      panvk_cmd_bind_shader(cmd, stages[i], shader);
   }
}

const struct vk_device_shader_ops panvk_per_arch(device_shader_ops) = {
   .get_nir_options = panvk_get_nir_options,
   .get_spirv_options = panvk_get_spirv_options,
   .preprocess_nir = panvk_preprocess_nir,
   .hash_state = panvk_hash_state,
   .compile = panvk_compile_shaders,
   .deserialize = panvk_deserialize_shader,
   .cmd_set_dynamic_graphics_state = vk_cmd_set_dynamic_graphics_state,
   .cmd_bind_shaders = panvk_cmd_bind_shaders,
};

static void
panvk_internal_shader_destroy(struct vk_device *vk_dev,
                              struct vk_shader *vk_shader,
                              const VkAllocationCallbacks *pAllocator)
{
   struct panvk_device *dev = to_panvk_device(vk_dev);
   struct panvk_internal_shader *shader =
      container_of(vk_shader, struct panvk_internal_shader, vk);

   panvk_pool_free_mem(&shader->code_mem);

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->rsd);
#else
   panvk_pool_free_mem(&shader->spd);
#endif

   vk_shader_free(&dev->vk, pAllocator, &shader->vk);
}

static const struct vk_shader_ops panvk_internal_shader_ops = {
   .destroy = panvk_internal_shader_destroy,
};

VkResult
panvk_per_arch(create_internal_shader)(
   struct panvk_device *dev, nir_shader *nir,
   struct pan_compile_inputs *compiler_inputs,
   struct panvk_internal_shader **shader_out)
{
   struct panvk_internal_shader *shader =
      vk_shader_zalloc(&dev->vk, &panvk_internal_shader_ops, nir->info.stage,
                       NULL, sizeof(*shader));
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result;
   struct util_dynarray binary;

   panvk_per_arch(compiler_lock)();

   pan_postprocess_nir(nir, compiler_inputs, &shader->info);

   util_dynarray_init(&binary, nir);
   pan_shader_compile(nir, compiler_inputs, &binary, &shader->info);

   panvk_per_arch(compiler_unlock)();

   unsigned bin_size = util_dynarray_num_elements(&binary, uint8_t);
   if (bin_size) {
      shader->code_mem = panvk_pool_upload_aligned(&dev->mempools.exec,
                                                   binary.data, bin_size, 128);
      if (!panvk_priv_mem_check_alloc(shader->code_mem)) {
         result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_free_shader;
      }
   }

   *shader_out = shader;
   return VK_SUCCESS;

err_free_shader:
   vk_shader_free(&dev->vk, NULL, &shader->vk);
   return result;
}

VkResult panvk_per_arch(create_shader)(
   struct panvk_device *dev, nir_shader *nir, struct panvk_shader **shader_out)
{
   const struct vk_pipeline_robustness_state rs = {
      .images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED_EXT,
      .storage_buffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
      .uniform_buffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
      .vertex_inputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
   };

   struct vk_shader_compile_info info = {
      .stage = nir->info.stage,
      .nir = nir,
      .robustness = &rs,
   };

   panvk_preprocess_nir(dev->vk.physical, nir, &rs);

   struct vk_shader *vk_shader;
   VkResult result = panvk_compile_shader(dev, &info, NULL, NULL, -1, NULL, NULL,
                                          &vk_shader);
   if (result != VK_SUCCESS)
      return result;

   *shader_out = container_of(vk_shader, struct panvk_shader, vk);

   return VK_SUCCESS;
}
