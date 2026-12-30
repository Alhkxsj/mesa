/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>

#include "panvk_kbase_device.h"
#include "panvk_instance.h"
#include "panvk_physical_device.h"
#include "panvk_kbase_sync.h"
#include "panvk_kbase_timeline.h"
#include "kmod/kbase_kmod.h"
#include "util/bitscan.h"
#include "util/log.h"
#include "vk_alloc.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static bool
kbase_experiment(const char *name)
{
   const char *env = getenv("PANVK_KBASE_EXPERIMENT");
   if (!env || !*env)
      return false;

   const size_t name_len = strlen(name);
   for (const char *p = env; *p;) {
      const char *end = strchr(p, ',');
      const size_t len = end ? (size_t)(end - p) : strlen(p);
      if (len == name_len && !memcmp(p, name, len))
         return true;
      if (!end)
         break;
      p = end + 1;
   }
   return false;
}

static uint64_t
panvk_kbase_cntfrq(void)
{
#if defined(__aarch64__)
   uint64_t frequency;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
   return frequency;
#else
   return 0;
#endif
}

bool
panvk_kbase_tiler_heap_ops_enabled(void)
{
   /* P1-42 (single-csg-oom-20261113): the default submission model is one
    * persistent CSG per Vulkan queue with command-stream-driven tiler heap
    * maintenance.  The tiler-OOM exception handler and the scratch FBD are
    * wired in the same place, so the firmware recycles chunks instead of
    * userspace having to renew the whole heap.
    *
    * Rollback tokens:
    *   csgPerSubqueue  — restore the previous one-CSG-per-subqueue layout,
    *                     which also disables heap ops and re-enables the
    *                     whole-heap renewal workaround;
    *   noTilerHeapOps  — keep single-CSG but suppress heap ops, i.e. go back
    *                     to CPU-driven heap renewal inside the new layout.
    * `tilerHeapOps` is now a no-op because the behaviour is the default. */
   return !kbase_experiment("csgPerSubqueue") &&
          !kbase_experiment("noTilerHeapOps");
}

bool
panvk_kbase_tiler_heap_ops_no_frag_enabled(void)
{
   return kbase_experiment("tilerHeapOpsNoFrag");
}

bool
panvk_kbase_tiler_heap_ops_no_vt_end_enabled(void)
{
   return kbase_experiment("tilerHeapOpsNoVtEnd");
}

bool
panvk_kbase_heap_vt_start_lead_enabled(void)
{
   return kbase_experiment("heapVtStartLead");
}

bool
panvk_kbase_heap_vt_end_sync_enabled(void)
{
   return kbase_experiment("heapVtEndSync");
}

bool
panvk_kbase_heap_buf_desc_enabled(void)
{
   return kbase_experiment("heapBufDesc");
}

static bool
kbase_env_flag(const char *name)
{
   const char *option = getenv(name);
   return option && strcmp(option, "0") != 0;
}

enum panvk_kbase_wsi_mode
panvk_kbase_wsi_mode(void)
{
   /* Native dma-heap WSI is the default so physical-device WSI entry points
    * always stay in lock-step with the VK_KHR_surface extensions advertised at
    * instance level.  PANVK_KBASE_WSI_NATIVE=1 takes precedence over
    * PANVK_KBASE_WSI_SW=1; PANVK_KBASE_WSI_NATIVE=0 explicitly disables WSI
    * unless PANVK_KBASE_WSI_SW=1 is set. */
   if (kbase_env_flag("PANVK_KBASE_WSI_NATIVE"))
      return PANVK_KBASE_WSI_NATIVE;
   if (kbase_env_flag("PANVK_KBASE_WSI_SW"))
      return PANVK_KBASE_WSI_SW;
   if (getenv("PANVK_KBASE_WSI_NATIVE"))
      return PANVK_KBASE_WSI_DISABLED;
   return PANVK_KBASE_WSI_NATIVE;
}

static bool
valid_device_path(const char *path)
{
   static const char prefix[] = "/dev/mali";
   if (strncmp(path, prefix, sizeof(prefix) - 1) ||
       strlen(path) >= PANVK_KBASE_PATH_SIZE)
      return false;
   const char *suffix = path + sizeof(prefix) - 1;
   if (!*suffix)
      return false;
   for (; *suffix; suffix++)
      if (*suffix < '0' || *suffix > '9')
         return false;
   return true;
}

enum panvk_kbase_selection
panvk_kbase_select_device(const char *path, const char *restriction,
                          char selected[PANVK_KBASE_PATH_SIZE])
{
   selected[0] = '\0';
   if (!path)
      return PANVK_KBASE_SELECTION_DEFAULT;
   if (!restriction || strcmp(restriction, "kbase") || !valid_device_path(path))
      return PANVK_KBASE_SELECTION_INVALID;
   memcpy(selected, path, strlen(path) + 1);
   return PANVK_KBASE_SELECTION_EXPLICIT;
}

VkResult
panvk_kbase_open_device(const char *path, const struct pan_kmod_allocator *allocator,
                        struct pan_kmod_dev **out)
{
   *out = NULL;
   if (!path || !valid_device_path(path)) {
      mesa_logw("panvk/kbase: invalid device path '%s'", path ? path : "(null)");
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      mesa_logw("panvk/kbase: failed to open %s: %s", path, strerror(errno));
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   struct pan_kmod_dev *dev = kbase_kmod_ops.dev_create(
      fd, PAN_KMOD_DEV_FLAG_OWNS_FD, allocator);
   if (!dev) {
      int error = errno;
      close(fd);
      if (error != -ENOMEM)
         mesa_logw("panvk/kbase: kbase_kmod dev_create(%s) failed: %s", path,
                   strerror(error > 0 ? error : -error));
      errno = error;
      return panvk_catch_indirect_alloc_failure(VK_ERROR_INCOMPATIBLE_DRIVER);
   }
   if (!kbase_kmod_supports_panvk(dev)) {
      mesa_logw("panvk/kbase: rejecting %s (uapi=%u.%u gpu_id=%#" PRIx64
                " variant=%#x cores=%u shader_present=%#" PRIx64
                " gpu_features=%#" PRIx64 " va_bits=%u)",
                path, dev->driver.version.major, dev->driver.version.minor,
                dev->props.gpu_id, dev->props.gpu_variant,
                util_bitcount64(dev->props.shader_present),
                dev->props.shader_present, dev->props.gpu_features,
                MMU_FEATURES_VA_BITS(dev->props.mmu_features));
      pan_kmod_dev_destroy(dev);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   *out = dev;
   return VK_SUCCESS;
}

VkResult
panvk_kbase_enumerate_physical_device(struct panvk_instance *instance)
{
   if (instance->kbase.selection != PANVK_KBASE_SELECTION_EXPLICIT)
      return VK_SUCCESS;
   struct panvk_physical_device *device = vk_zalloc(
      &instance->vk.alloc, sizeof(*device), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!device)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkResult result = panvk_physical_device_init_kbase(device, instance,
                                                     instance->kbase.path);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, device);
      return result == VK_ERROR_INCOMPATIBLE_DRIVER ? VK_SUCCESS : result;
   }
   list_addtail(&device->vk.link, &instance->vk.physical_devices.list);
   return VK_SUCCESS;
}

void
panvk_kbase_physical_device_capabilities(struct vk_device_extension_table *extensions,
                                        struct vk_features *features)
{
   const bool rollback_1_0 = kbase_experiment("apiVersion1.0");
   const bool rollback_1_1 = !rollback_1_0 && kbase_experiment("apiVersion1.1");
   const bool rollback_1_2 = !rollback_1_0 && !rollback_1_1 &&
                             kbase_experiment("apiVersion1.2");
   const bool rollback_1_3 = !rollback_1_0 && !rollback_1_1 && !rollback_1_2 &&
                             kbase_experiment("apiVersion1.3");
   /* Batch 4 default surface: Vulkan 1.4 (with apiVersion1.0 / 1.1 / 1.2 / 1.3
    * explicit rollback tokens). */
   const bool api12 = !rollback_1_0 && !rollback_1_1;
   const bool api13 = api12 && !rollback_1_2;
   const bool api14 = api13 && !rollback_1_3;
   const bool wsi_enabled = panvk_kbase_wsi_mode() != PANVK_KBASE_WSI_DISABLED;

   if (extensions) {
      *extensions = (struct vk_device_extension_table){0};
      extensions->KHR_external_memory = true;
      extensions->KHR_external_memory_fd = true;
      extensions->EXT_external_memory_dma_buf = true;
      extensions->EXT_image_drm_format_modifier = api12;
      if (wsi_enabled) {
         extensions->KHR_swapchain = true;
         extensions->KHR_swapchain_mutable_format = api13;
         extensions->KHR_swapchain_maintenance1 = api14;
         extensions->EXT_swapchain_maintenance1 = api14;
         extensions->KHR_incremental_present = api13;
         extensions->KHR_present_id = api13;
         extensions->KHR_present_id2 = api14;
         extensions->KHR_present_wait = api13;
         extensions->KHR_present_wait2 = api14;
         extensions->EXT_hdr_metadata = api14;
         extensions->EXT_present_timing = api14;
      }

      /* Vulkan 1.1+ promoted & core extensions */
      extensions->KHR_driver_properties =
         !rollback_1_0 || kbase_experiment("VK_KHR_driver_properties");
      extensions->KHR_get_memory_requirements2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_get_memory_requirements2");
      extensions->KHR_bind_memory2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_bind_memory2");
      extensions->KHR_dedicated_allocation =
         !rollback_1_0 || kbase_experiment("VK_KHR_dedicated_allocation");
      extensions->KHR_maintenance1 =
         !rollback_1_0 || kbase_experiment("VK_KHR_maintenance1");
      extensions->KHR_maintenance2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_maintenance2");
      extensions->KHR_maintenance3 =
         !rollback_1_0 || kbase_experiment("VK_KHR_maintenance3");
      extensions->KHR_maintenance4 =
         !rollback_1_0 || kbase_experiment("VK_KHR_maintenance4");
      extensions->KHR_maintenance5 = api13;
      extensions->KHR_buffer_device_address = !rollback_1_0;
      extensions->KHR_copy_commands2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_copy_commands2");
      extensions->KHR_create_renderpass2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_create_renderpass2");
      extensions->KHR_map_memory2 =
         !rollback_1_0 || kbase_experiment("VK_KHR_map_memory2");
      extensions->KHR_relaxed_block_layout =
         !rollback_1_0 || kbase_experiment("VK_KHR_relaxed_block_layout");
      extensions->KHR_storage_buffer_storage_class =
         !rollback_1_0 || kbase_experiment("VK_KHR_storage_buffer_storage_class");
      extensions->KHR_synchronization2 =
         !rollback_1_0 || api13 || kbase_experiment("synchronization2");
      extensions->EXT_private_data =
         !rollback_1_0 || kbase_experiment("VK_EXT_private_data");
      extensions->KHR_shader_draw_parameters =
         !rollback_1_0 || kbase_experiment("shaderDrawParameters");
      extensions->KHR_16bit_storage =
         !rollback_1_0 || kbase_experiment("storageInputOutput16");
      extensions->KHR_multiview =
         !rollback_1_0 || kbase_experiment("multiview");
      extensions->KHR_sampler_ycbcr_conversion =
         !rollback_1_0 || kbase_experiment("samplerYcbcrConversion");
      extensions->KHR_variable_pointers =
         !rollback_1_0 || kbase_experiment("variablePointers") ||
         kbase_experiment("variablePointersStorageBuffer");
      extensions->KHR_timeline_semaphore =
         panvk_kbase_timeline_experiment_enabled();

      /* Vulkan 1.2 promoted extensions (Batch 2) */
      extensions->KHR_8bit_storage = api12;
      extensions->KHR_depth_stencil_resolve = api12;
      extensions->KHR_image_format_list =
         api12 || kbase_experiment("VK_KHR_image_format_list");
      extensions->KHR_shader_float_controls = api12;
      extensions->KHR_shader_float16_int8 = api12;
      extensions->KHR_shader_subgroup_extended_types = api12;
      extensions->KHR_spirv_1_4 = api12 || kbase_experiment("VK_KHR_spirv_1_4");
      extensions->KHR_uniform_buffer_standard_layout = api12;
      extensions->KHR_separate_depth_stencil_layouts = api12;
      extensions->KHR_imageless_framebuffer = api12;
      extensions->KHR_draw_indirect_count = api12;
      extensions->EXT_host_query_reset = api12;
      extensions->EXT_scalar_block_layout = api12;
      extensions->EXT_descriptor_indexing = api12;
      extensions->KHR_vulkan_memory_model = api12;

      /* Vulkan 1.3 promoted extensions (Batch 2) */
      extensions->KHR_dynamic_rendering = api13;
      extensions->KHR_format_feature_flags2 =
         api13 || kbase_experiment("VK_KHR_format_feature_flags2");
      extensions->KHR_shader_non_semantic_info =
         api13 || kbase_experiment("VK_KHR_shader_non_semantic_info");
      extensions->KHR_shader_terminate_invocation =
         api13 || kbase_experiment("shaderTerminateInvocation");
      extensions->KHR_shader_quad_control =
         api13 || kbase_experiment("shaderQuadControl");
      extensions->KHR_shader_maximal_reconvergence =
         api13 || kbase_experiment("shaderMaximalReconvergence");
      extensions->EXT_shader_demote_to_helper_invocation =
         api13 || kbase_experiment("shaderDemoteToHelperInvocation");
      extensions->EXT_inline_uniform_block =
         api13 || kbase_experiment("inlineUniformBlock");
      extensions->EXT_tooling_info =
         api13 || kbase_experiment("VK_EXT_tooling_info");
      extensions->EXT_texel_buffer_alignment = api13;
      extensions->KHR_zero_initialize_workgroup_memory = api13;
      extensions->EXT_subgroup_size_control = api13;
      extensions->KHR_shader_integer_dot_product = api13;
      extensions->EXT_pipeline_creation_cache_control = api13;

      /* Batch 3: core rendering, compression, atomics, and dynamic-state
       * ecosystem extensions verified on G925 hardware (ASTC_HDR remains off
       * until dedicated CTS/GPU decode evidence is recorded). */
      extensions->KHR_shader_atomic_int64 = api12;
      extensions->KHR_sampler_mirror_clamp_to_edge = api12;
      extensions->EXT_sampler_filter_minmax = api12;
      extensions->KHR_descriptor_update_template = api12;
      extensions->KHR_push_descriptor = api12;
      extensions->KHR_vertex_attribute_divisor = api12;
      extensions->EXT_vertex_attribute_divisor = api12;
      extensions->KHR_index_type_uint8 = api12;
      extensions->EXT_index_type_uint8 = api12;
      extensions->KHR_line_rasterization = api12;
      extensions->EXT_line_rasterization = api12;
      extensions->KHR_load_store_op_none = api12;
      extensions->EXT_load_store_op_none = api12;
      extensions->EXT_extended_dynamic_state = api13;
      extensions->EXT_extended_dynamic_state2 = api13;
      extensions->EXT_vertex_input_dynamic_state = api13;
      extensions->EXT_4444_formats = api13;
      extensions->EXT_color_write_enable = api13;
      extensions->EXT_custom_border_color = api13;
      extensions->EXT_depth_clip_enable = api13;

      /* Batch 4: Vulkan 1.4 core promotions & full PanVK Valhall/v13
       * userland/CSF extension ecosystem (DXVK/VKD3D/emulator & G925 HW). */
      extensions->KHR_device_group = api12;
      extensions->KHR_maintenance6 = api14;
      extensions->KHR_maintenance7 = api14;
      extensions->KHR_maintenance8 = api14;
      extensions->KHR_maintenance9 = api14;
      extensions->KHR_maintenance10 = api14;
      extensions->KHR_maintenance11 = api14;
      extensions->KHR_dynamic_rendering_local_read = api14;
      extensions->KHR_shader_float_controls2 = api14;
      extensions->KHR_shader_expect_assume = api14;
      extensions->KHR_shader_subgroup_rotate = api14;
      extensions->KHR_shader_fma = api14;
      extensions->EXT_host_image_copy = api14;
      extensions->EXT_pipeline_robustness = api14;
      extensions->KHR_global_priority = api14;
      extensions->EXT_global_priority = api14;
      extensions->EXT_global_priority_query = api14;
      extensions->KHR_internally_synchronized_queues = api14;

      extensions->EXT_extended_dynamic_state3 = api14;
      extensions->KHR_pipeline_library = api14;
      extensions->EXT_graphics_pipeline_library = api14;
      extensions->KHR_robustness2 = api14;
      extensions->EXT_robustness2 = api14 || kbase_experiment("nullDescriptor");
      extensions->EXT_mutable_descriptor_type = api14;
      extensions->VALVE_mutable_descriptor_type = api14;
      extensions->EXT_descriptor_buffer = api14;
      extensions->EXT_depth_bias_control = api14;
      extensions->EXT_depth_clamp_control = api14;
      extensions->EXT_depth_clip_control = api14;
      extensions->KHR_depth_clamp_zero_one = api14;
      extensions->EXT_depth_clamp_zero_one = api14;
      extensions->EXT_border_color_swizzle = api14;
      extensions->EXT_provoking_vertex = api14;
      extensions->EXT_primitive_topology_list_restart = api14;
      extensions->EXT_primitives_generated_query = api14;
      extensions->EXT_image_2d_view_of_3d = api14;
      extensions->EXT_image_sliced_view_of_3d = api14;
      extensions->EXT_image_view_min_lod = api14;
      extensions->EXT_non_seamless_cube_map = api14;
      extensions->EXT_separate_stencil_usage = api14;
      extensions->EXT_dynamic_rendering_unused_attachments = api14;
      extensions->EXT_attachment_feedback_loop_layout = api14;
      extensions->EXT_attachment_feedback_loop_dynamic_state = api14;
      extensions->EXT_conditional_rendering = api14;
      extensions->KHR_copy_memory_indirect = api14;
      extensions->EXT_nested_command_buffer = api14;
      extensions->KHR_unified_image_layouts = api14;
      extensions->EXT_legacy_dithering = api14;
      extensions->EXT_rgba10x6_formats = api14;
      extensions->EXT_ycbcr_2plane_444_formats = api14;
      extensions->EXT_ycbcr_image_arrays = api14;
      extensions->EXT_image_robustness = api13;
      extensions->EXT_image_compression_control = api14;
      extensions->EXT_zero_initialize_device_memory = api14;
      extensions->EXT_memory_budget = api14;
      extensions->EXT_texture_compression_astc_hdr = api13;
      extensions->EXT_texture_compression_astc_3d = api14;
      extensions->EXT_device_memory_report = api14;
      extensions->EXT_device_address_binding_report = api14;
      extensions->EXT_external_memory_acquire_unmodified = api14;
      extensions->EXT_queue_family_foreign = api14;

      extensions->KHR_cooperative_matrix = api14;
      extensions->KHR_fragment_shading_rate = api14;
      extensions->KHR_compute_shader_derivatives = api14;
      extensions->KHR_workgroup_memory_explicit_layout = api14;
      extensions->KHR_shader_subgroup_uniform_control_flow = api14;
      extensions->KHR_shader_untyped_pointers = api14;
      extensions->KHR_shader_constant_data = api14;
      extensions->KHR_shader_relaxed_extended_instruction = api14;
      extensions->EXT_shader_atomic_float = api14;
      extensions->EXT_shader_image_atomic_int64 = api14;
      extensions->EXT_shader_stencil_export = api14;
      extensions->EXT_shader_tile_image = api14;
      extensions->EXT_shader_subgroup_ballot = api14;
      extensions->EXT_shader_subgroup_vote = api14;
      extensions->EXT_shader_viewport_index_layer = api14;
      extensions->EXT_shader_replicated_composites = api14;
      extensions->EXT_shader_uniform_buffer_unsized_array = api14;
      extensions->KHR_shader_clock = api14;
      extensions->KHR_calibrated_timestamps = api14;
      extensions->EXT_calibrated_timestamps = api14;
      extensions->EXT_conservative_rasterization = api14;
      /* Disabled by default: older Zink versions set
       * VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT on
       * every single-sampled image when this extension is advertised, and
       * PanVK then allocates 2x/4x/8x/16x companion images for every
       * texture (a 16 MiB 2048x2048 texture grows to ~496 MiB).  Opt back
       * in with PANVK_KBASE_EXPERIMENT=msrtss once the client handles it. */
      extensions->EXT_multisampled_render_to_single_sampled =
         api14 && kbase_experiment("msrtss");
      extensions->EXT_rasterization_order_attachment_access = api14;
      extensions->ARM_rasterization_order_attachment_access = api14;
      extensions->KHR_pipeline_binary = api14;
      extensions->KHR_pipeline_executable_properties = api14;
      extensions->EXT_pipeline_creation_feedback = api14;
      extensions->EXT_shader_module_identifier = api14;
      extensions->EXT_astc_decode_mode = api14;
      extensions->EXT_buffer_device_address = api14;
      extensions->ARM_shader_core_builtins = api14;
      extensions->ARM_shader_core_properties = api14;
      extensions->ARM_scheduling_controls = api14;
      extensions->GOOGLE_decorate_string = api14;
      extensions->GOOGLE_hlsl_functionality1 = api14;
      extensions->GOOGLE_user_type = api14;
      extensions->INTEL_shader_integer_functions2 = api14;

      /* Stage C: G925 HW-native & verified sync/debug/WSI/draw extensions */
      extensions->EXT_debug_marker = api14 || kbase_experiment("VK_EXT_debug_marker");
      extensions->EXT_multi_draw = api14;
      extensions->EXT_transform_feedback = api14;
      extensions->KHR_external_fence = !rollback_1_0 || kbase_experiment("externalFence");
      extensions->KHR_external_fence_fd = !rollback_1_0 || kbase_experiment("externalFence");
      extensions->KHR_external_semaphore = !rollback_1_0 || kbase_experiment("externalFence");
      extensions->KHR_external_semaphore_fd = !rollback_1_0 || kbase_experiment("externalFence");
#ifdef PANVK_HAS_RT
      extensions->KHR_deferred_host_operations = api14;
      extensions->KHR_acceleration_structure = api14;
      extensions->KHR_ray_query = api14;
      extensions->KHR_ray_tracing_position_fetch = api14;
#endif
   }

   if (features) {
      *features = (struct vk_features){
         .samplerAnisotropy = true,
         .robustBufferAccess = true,
         .depthClamp = true,
         .depthBiasClamp = true,
         .independentBlend = true,
      };

      /* Vulkan 1.1 features */
      features->storageBuffer16BitAccess = !rollback_1_0;
      features->uniformAndStorageBuffer16BitAccess = !rollback_1_0;
      features->storagePushConstant16 = !rollback_1_0;
      features->storageInputOutput16 =
         !rollback_1_0 || kbase_experiment("storageInputOutput16");
      features->multiview = !rollback_1_0 || kbase_experiment("multiview");
      features->multiviewGeometryShader = api14;
      features->multiviewTessellationShader = api14;
      features->variablePointers =
         !rollback_1_0 || kbase_experiment("variablePointers");
      features->variablePointersStorageBuffer =
         !rollback_1_0 || kbase_experiment("variablePointersStorageBuffer");
      features->samplerYcbcrConversion =
         !rollback_1_0 || kbase_experiment("samplerYcbcrConversion");
      features->shaderDrawParameters =
         !rollback_1_0 || kbase_experiment("shaderDrawParameters");
      features->fragmentStoresAndAtomics =
         api12 || kbase_experiment("fragmentStoresAndAtomics");
      /* Batch 3: core 1.0 rendering & compression features (G925 HW native;
       * BC1–BC7 is emulated on GPU compute under api14 when HW lacks BC). */
      features->fullDrawIndexUint32 = api12;
      features->imageCubeArray = api12;
      features->sampleRateShading = api12;
      features->dualSrcBlend = api12;
      features->logicOp = api12;
      features->multiDrawIndirect = api12;
      features->drawIndirectFirstInstance = api12;
      features->wideLines = api12;
      features->largePoints = api12;
      features->alphaToOne = api14;
      features->textureCompressionETC2 = api12;
      features->textureCompressionASTC_LDR = api12;
      features->textureCompressionBC = api14 && panvk_kbase_bc_emu_enabled();
      features->occlusionQueryPrecise = api12;
      features->pipelineStatisticsQuery = api14;
      features->geometryShader = api14;
      features->tessellationShader = api14;
      features->shaderTessellationAndGeometryPointSize = api14;
      features->inheritedQueries = api14;
      features->fillModeNonSolid = api14;
      features->depthBounds = api14;
      features->multiViewport = api14;
      features->shaderImageGatherExtended = api12;
      features->shaderStorageImageExtendedFormats = api12;
      features->shaderStorageImageMultisample = api14;
      features->shaderStorageImageReadWithoutFormat = api12;
      features->shaderStorageImageWriteWithoutFormat = api12;
      features->shaderClipDistance = api12;
      features->shaderCullDistance = api14;
      features->shaderResourceMinLod = api14;
      features->variableMultisampleRate = api14;
      /* Vendor ICD on G925 also keeps vertexPipelineStoresAndAtomics=false;
       * CTS write_after_read.vert fails with it enabled. Keep opt-in only
       * (via driconf pan_enable_vertex_pipeline_stores_atomics or experiment). */
      features->vertexPipelineStoresAndAtomics =
         kbase_experiment("vertexPipelineStoresAndAtomics");
      features->privateData = !rollback_1_0 ||
                              kbase_experiment("VK_EXT_private_data");
      features->maintenance4 = !rollback_1_0 ||
                               kbase_experiment("VK_KHR_maintenance4");

      /* Vulkan 1.2 features (Batch 2) */
      features->shaderUniformBufferArrayDynamicIndexing = api12;
      features->shaderSampledImageArrayDynamicIndexing = api12;
      features->shaderStorageBufferArrayDynamicIndexing = api12;
      features->shaderStorageImageArrayDynamicIndexing = api12;
      features->shaderInputAttachmentArrayDynamicIndexing = api12;
      features->shaderUniformTexelBufferArrayDynamicIndexing = api12;
      features->shaderStorageTexelBufferArrayDynamicIndexing = api12;
      features->scalarBlockLayout = api12;
      features->uniformBufferStandardLayout = api12;
      features->storageBuffer8BitAccess = api12;
      features->uniformAndStorageBuffer8BitAccess = api12;
      features->storagePushConstant8 = api12;
      features->hostQueryReset = api12;
      features->imagelessFramebuffer = api12;
      features->separateDepthStencilLayouts = api12;
      features->drawIndirectCount = api12;
      features->subgroupBroadcastDynamicId = api12;

      features->descriptorIndexing = api12;
      features->runtimeDescriptorArray = api12;
      features->shaderUniformBufferArrayNonUniformIndexing = api12;
      features->shaderSampledImageArrayNonUniformIndexing = api12;
      features->shaderStorageImageArrayNonUniformIndexing = api12;
      features->shaderUniformTexelBufferArrayNonUniformIndexing = api12;
      features->shaderStorageTexelBufferArrayNonUniformIndexing = api12;
      features->shaderStorageBufferArrayNonUniformIndexing = api12;
      features->shaderInputAttachmentArrayNonUniformIndexing = api12;
      features->descriptorBindingUniformBufferUpdateAfterBind = api12;
      features->descriptorBindingSampledImageUpdateAfterBind = api12;
      features->descriptorBindingStorageImageUpdateAfterBind = api12;
      features->descriptorBindingStorageBufferUpdateAfterBind = api12;
      features->descriptorBindingUniformTexelBufferUpdateAfterBind = api12;
      features->descriptorBindingStorageTexelBufferUpdateAfterBind = api12;
      features->descriptorBindingUpdateUnusedWhilePending = api12;
      features->descriptorBindingPartiallyBound = api12;
      features->descriptorBindingVariableDescriptorCount = api12;

      features->bufferDeviceAddress = !rollback_1_0;
      features->bufferDeviceAddressCaptureReplay = false;
      features->bufferDeviceAddressMultiDevice = false;

      features->vulkanMemoryModel = api12;
      features->vulkanMemoryModelDeviceScope = api12;
      features->vulkanMemoryModelAvailabilityVisibilityChains = api12;

      features->shaderInt16 = api12 || (!rollback_1_0 && kbase_experiment("shaderInt16"));
      features->shaderInt64 = api12 || (!rollback_1_0 && kbase_experiment("shaderInt64"));
      features->shaderInt8 = api12;
      features->shaderFloat16 = api12;
      features->shaderSubgroupExtendedTypes = api12;
      features->timelineSemaphore = panvk_kbase_timeline_experiment_enabled();

      /* Vulkan 1.3 features (Batch 2) */
      features->dynamicRendering = api13;
      features->maintenance5 = api13;
      features->synchronization2 =
         !rollback_1_0 || api13 || kbase_experiment("synchronization2");
      features->shaderZeroInitializeWorkgroupMemory = api13;
      features->subgroupSizeControl = api13;
      features->computeFullSubgroups = api13;
      features->shaderIntegerDotProduct = api13;
      features->pipelineCreationCacheControl = api13;
      features->robustImageAccess = api13;
      features->texelBufferAlignment = api13;
      features->textureCompressionASTC_HDR = api13;
      features->textureCompressionASTC_3D = api14;
      /* Batch 3: 1.2/1.3 & ecosystem features */
      features->samplerMirrorClampToEdge = api12;
      features->samplerFilterMinmax = api12;
      features->shaderOutputLayer = api12;
      features->shaderOutputViewportIndex = api14;
      features->shaderBufferInt64Atomics = api12;
      features->shaderSharedInt64Atomics = api12;
      features->vertexAttributeInstanceRateDivisor = api12;
      features->vertexAttributeInstanceRateZeroDivisor = api12;
      features->indexTypeUint8 = api12;
      features->rectangularLines = api12;
      features->bresenhamLines = api12;
      features->pushDescriptor = api12;
      features->extendedDynamicState = api13;
      features->extendedDynamicState2 = api13;
      features->extendedDynamicState2LogicOp = api13;
      features->extendedDynamicState2PatchControlPoints = api14;
      features->vertexInputDynamicState = api13;
      features->formatA4R4G4B4 = api13;
      features->formatA4B4G4R4 = api13;
      features->colorWriteEnable = api13;
      features->customBorderColors = api13;
      features->depthClipEnable = api13;
      features->shaderTerminateInvocation =
         api13 || kbase_experiment("shaderTerminateInvocation");
      features->shaderQuadControl =
         api13 || kbase_experiment("shaderQuadControl");
      features->shaderMaximalReconvergence =
         api13 || kbase_experiment("shaderMaximalReconvergence");
      features->shaderDemoteToHelperInvocation =
         api13 || kbase_experiment("shaderDemoteToHelperInvocation");

      const bool inline_uniform_block = api13 || kbase_experiment("inlineUniformBlock");
      features->inlineUniformBlock = inline_uniform_block;
      features->descriptorBindingInlineUniformBlockUpdateAfterBind = api13;

      /* Batch 4: Vulkan 1.4 & ecosystem features (matching PanVK v13). */
      features->globalPriorityQuery = api14;
      features->shaderSubgroupRotate = api14;
      features->shaderSubgroupRotateClustered = api14;
      features->shaderFloatControls2 = api14;
      features->shaderExpectAssume = api14;
      features->dynamicRenderingLocalRead = api14;
      features->maintenance6 = api14;
      features->pipelineRobustness = api14;
      features->hostImageCopy = api14;
      features->maintenance7 = api14;
      features->maintenance8 = api14;
      features->maintenance9 = api14;
      features->maintenance10 = api14;
      features->maintenance11 = api14;
      features->internallySynchronizedQueues = api14;

      features->extendedDynamicState3TessellationDomainOrigin = api14;
      features->extendedDynamicState3DepthClampEnable = api14;
      features->extendedDynamicState3PolygonMode = api14;
      features->extendedDynamicState3RasterizationSamples = api14;
      features->extendedDynamicState3SampleMask = api14;
      features->extendedDynamicState3AlphaToCoverageEnable = api14;
      features->extendedDynamicState3AlphaToOneEnable = api14;
      features->extendedDynamicState3LogicOpEnable = api14;
      features->multiDraw = api14;
      features->extendedDynamicState3ColorBlendEnable = api14;
      features->extendedDynamicState3ColorBlendEquation = api14;
      features->extendedDynamicState3ColorWriteMask = api14;
      features->extendedDynamicState3RasterizationStream = api14;
      features->extendedDynamicState3ConservativeRasterizationMode = api14;
      features->extendedDynamicState3DepthClipEnable = api14;
      features->extendedDynamicState3DepthClipNegativeOneToOne = api14;
      features->extendedDynamicState3LineRasterizationMode = api14;
      features->graphicsPipelineLibrary = api14;
      features->robustBufferAccess2 = api14;
      features->robustImageAccess2 = api14;
      features->nullDescriptor = api14 || kbase_experiment("nullDescriptor");
      features->mutableDescriptorType = api14;
      features->depthBiasControl = api14;
      features->depthBiasExact = api14;
      features->depthClampControl = api14;
      features->depthClipControl = api14;
      features->depthClampZeroOne = api14;
      features->borderColorSwizzle = api14;
      features->borderColorSwizzleFromImage = api14;
      features->customBorderColorWithoutFormat = api14;
      features->provokingVertexLast = api14;
      features->transformFeedback = api14;
      features->geometryStreams = api14;
      features->transformFeedbackPreservesProvokingVertex = api14;
      features->primitiveTopologyListRestart = api14;
      features->primitiveTopologyPatchListRestart = api14;
      features->primitivesGeneratedQuery = api14;
      features->primitivesGeneratedQueryWithRasterizerDiscard = api14;
      features->primitivesGeneratedQueryWithNonZeroStreams = api14;
      features->image2DViewOf3D = api14;
      features->sampler2DViewOf3D = api14;
      features->imageSlicedViewOf3D = api14;
      features->minLod = api14;
      features->nonSeamlessCubeMap = api14;
      features->dynamicRenderingUnusedAttachments = api14;
      features->attachmentFeedbackLoopLayout = api14;
      features->attachmentFeedbackLoopDynamicState = api14;
      features->conditionalRendering = api14;
      features->inheritedConditionalRendering = api14;
      features->indirectMemoryCopy = api14;
      features->nestedCommandBuffer = api14;
      features->nestedCommandBufferRendering = api14;
      features->nestedCommandBufferSimultaneousUse = api14;
      features->unifiedImageLayouts = api14;
      features->legacyDithering = api14;
      features->formatRgba10x6WithoutYCbCrSampler = api14;
      features->ycbcr2plane444Formats = api14;
      features->ycbcrImageArrays = api14;
      features->imageCompressionControl = api14;
      features->zeroInitializeDeviceMemory = api14;
      features->deviceMemoryReport = api14;
      features->reportAddressBinding = api14;

      features->cooperativeMatrix = api14;
      features->cooperativeMatrixRobustBufferAccess = api14;
      features->pipelineFragmentShadingRate = api14;
      features->attachmentFragmentShadingRate = api14;
      features->computeDerivativeGroupQuads = api14;
      features->computeDerivativeGroupLinear = api14;
      features->workgroupMemoryExplicitLayout = api14;
      features->workgroupMemoryExplicitLayoutScalarBlockLayout = api14;
      features->workgroupMemoryExplicitLayout8BitAccess = api14;
      features->workgroupMemoryExplicitLayout16BitAccess = api14;
      features->shaderSubgroupUniformControlFlow = api14;
      features->shaderUntypedPointers = api14;
      features->shaderConstantData = api14;
      features->shaderRelaxedExtendedInstruction = api14;
      features->shaderBufferFloat32Atomics = api14;
      features->shaderSharedFloat32Atomics = api14;
      features->shaderImageFloat32Atomics = api14;
      features->shaderImageInt64Atomics = api14;
      features->shaderTileImageColorReadAccess = api14;
      features->shaderTileImageDepthReadAccess = api14;
      features->shaderTileImageStencilReadAccess = api14;
      features->shaderReplicatedComposites = api14;
      features->shaderUniformBufferUnsizedArray = api14;
      features->shaderSubgroupClock = api14;
      features->shaderDeviceClock = api14;
      features->shaderFmaFloat16 = api14;
      features->shaderFmaFloat32 = api14;
      features->multisampledRenderToSingleSampled =
         api14 && kbase_experiment("msrtss");
      features->rasterizationOrderColorAttachmentAccess = api14;
      features->rasterizationOrderDepthAttachmentAccess = api14;
      features->rasterizationOrderStencilAttachmentAccess = api14;
      features->pipelineBinaries = api14;
      features->pipelineExecutableInfo = api14;
      features->shaderModuleIdentifier = api14;
      features->shaderCoreBuiltins = api14;
      features->schedulingControls = api14;
      features->shaderIntegerFunctions2 = api14;
      features->descriptorBuffer = api14;
      features->descriptorBufferPushDescriptors = api14;
      features->descriptorBufferImageLayoutIgnored = api14;
#ifdef PANVK_HAS_RT
      features->accelerationStructure = api14;
      features->accelerationStructureCaptureReplay = false;
      features->accelerationStructureIndirectBuild = false;
      features->accelerationStructureHostCommands = false;
      features->descriptorBindingAccelerationStructureUpdateAfterBind = api14;
      features->rayQuery = api14;
      features->rayTracingPositionFetch = api14;
#endif

      if (wsi_enabled) {
         features->presentId = api13;
         features->presentId2 = api14;
         features->presentWait = api13;
         features->presentWait2 = api14;
         features->swapchainMaintenance1 = api14;
         features->presentTiming = api14;
         features->presentAtRelativeTime = api14;
      }
   }
}

void
panvk_kbase_physical_device_setup(struct panvk_physical_device *device)
{
   assert(panvk_physical_device_uses_kbase(device));
   memset(device->sync_types, 0, sizeof(device->sync_types));
   device->sync_types[0] = &panvk_kbase_sync_type;
   if (panvk_kbase_timeline_experiment_enabled())
      device->sync_types[1] = &panvk_kbase_timeline_sync_type;
   device->vk.supported_sync_types = device->sync_types;

   if (!kbase_experiment("apiVersion1.0")) {
      struct pan_kmod_dev_props *props = &device->kmod.dev->props;
      props->timestamp_frequency = panvk_kbase_cntfrq();
      props->timestamp_cycles_to_ns_factor =
         props->timestamp_frequency ? 1e9 / props->timestamp_frequency : 0;
      props->gpu_can_query_timestamp = props->timestamp_frequency != 0;
      props->timestamp_device_coherent = props->timestamp_frequency != 0;
   }
}

bool
panvk_kbase_bc_emu_enabled(void)
{
#ifndef PANVK_HAS_BC_EMU
   return false;
#else
   if (kbase_experiment("apiVersion1.0") ||
       kbase_experiment("apiVersion1.1") ||
       kbase_experiment("apiVersion1.2") ||
       kbase_experiment("apiVersion1.3"))
      return false;

   const char *env = getenv("PANVK_KBASE_BC_EMULATION");
   if (env && !strcmp(env, "0"))
      return false;

   return true;
#endif
}

void
panvk_kbase_physical_device_properties(struct vk_properties *properties)
{
   /* Default Vulkan 1.4 surface with explicit 1.3 / 1.2 / 1.1 / 1.0
    * rollback tokens. */
   properties->apiVersion = kbase_experiment("apiVersion1.0") ?
      VK_API_VERSION_1_0 :
      (kbase_experiment("apiVersion1.1") ? VK_API_VERSION_1_1 :
       (kbase_experiment("apiVersion1.2") ? VK_API_VERSION_1_2 :
        (kbase_experiment("apiVersion1.3") ? VK_API_VERSION_1_3 :
         VK_API_VERSION_1_4)));
   properties->conformanceVersion = (VkConformanceVersion){0};
   if (properties->apiVersion == VK_API_VERSION_1_0 ||
       !properties->timestampPeriod) {
      properties->timestampComputeAndGraphics = false;
      properties->timestampPeriod = 1.0f;
   }

   properties->maxTimelineSemaphoreValueDifference = UINT64_MAX;

   if (properties->apiVersion < VK_API_VERSION_1_4) {
      properties->polygonModePointSize = false;
      properties->maxCullDistances = 0;
      properties->maxViewports = 1;
      properties->storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT;
      properties->maxGeometryShaderInvocations = 0;
      properties->maxGeometryInputComponents = 0;
      properties->maxGeometryOutputComponents = 0;
      properties->maxGeometryOutputVertices = 0;
      properties->maxGeometryTotalOutputComponents = 0;
   }

   if (properties->apiVersion < VK_API_VERSION_1_2) {
      /* On apiVersion1.0/1.1 rollback surfaces, wideLines, largePoints and
       * shaderClipDistance are disabled; Vulkan requires [1.0, 1.0] ranges,
       * 0.0 granularities, and 0 clip distances. */
      properties->lineWidthRange[0] = 1.0f;
      properties->lineWidthRange[1] = 1.0f;
      properties->lineWidthGranularity = 0.0f;
      properties->pointSizeRange[0] = 1.0f;
      properties->pointSizeRange[1] = 1.0f;
      properties->pointSizeGranularity = 0.0f;
      properties->maxClipDistances = 0;
      properties->maxCombinedClipAndCullDistances = 0;
   } else if (properties->lineWidthRange[0] < (1.0f / 128.0f)) {
      properties->lineWidthRange[0] = (1.0f / 128.0f);
   }
}
