/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_device.h"
#include "panvk_instance.h"
#include "panvk_physical_device.h"
#include "panvk_kbase_sync.h"
#include "panvk_kbase_timeline.h"
#include "vk_alloc.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static struct pan_kmod_dev fake_dev;
static unsigned opens, closes, creates, destroys, initializes;
static bool fail_open, fail_create, host_oom, supported = true;
static VkResult init_result;
static char last_path[PANVK_KBASE_PATH_SIZE];
static const struct pan_kmod_allocator allocator = {0};

int __wrap_open(const char *path, int flags, ...);
int __wrap_open64(const char *path, int flags, ...);
int __wrap_close(int fd);

int
__wrap_open(const char *path, int flags, ...)
{
   assert(flags == (O_RDWR | O_CLOEXEC));
   assert(strlen(path) < sizeof(last_path));
   strcpy(last_path, path);
   opens++;
   if (fail_open) {
      errno = ENOENT;
      return -1;
   }
   return 123;
}

int
__wrap_open64(const char *path, int flags, ...)
{
   return __wrap_open(path, flags);
}

int
__wrap_close(int fd)
{
   assert(fd == 123);
   closes++;
   return 0;
}

static struct pan_kmod_dev *
create_device(int fd, uint32_t flags, const struct pan_kmod_allocator *alloc)
{
   assert(fd == 123 && flags == PAN_KMOD_DEV_FLAG_OWNS_FD && alloc == &allocator);
   creates++;
   if (fail_create) {
      errno = host_oom ? -ENOMEM : EINVAL;
      return NULL;
   }
   fake_dev = (struct pan_kmod_dev){.fd = fd, .flags = flags, .ops = &kbase_kmod_ops};
   return &fake_dev;
}

const struct pan_kmod_ops kbase_kmod_ops = {.dev_create = create_device};

bool
kbase_kmod_supports_panvk(const struct pan_kmod_dev *dev)
{
   assert(dev == &fake_dev);
   return supported;
}

void
pan_kmod_dev_destroy(struct pan_kmod_dev *dev)
{
   assert(dev == &fake_dev);
   destroys++;
   __wrap_close(dev->fd);
}

VkResult
panvk_physical_device_init_kbase(struct panvk_physical_device *device,
                                 struct panvk_instance *instance, const char *path)
{
   initializes++;
   assert(instance->kbase.selection == PANVK_KBASE_SELECTION_EXPLICIT);
   assert(!strcmp(path, instance->kbase.path));
   if (init_result != VK_SUCCESS)
      return init_result;
   device->vk.instance = &instance->vk;
   device->kmod.dev = &fake_dev;
   return VK_SUCCESS;
}

static void
reset(void)
{
   opens = closes = creates = destroys = initializes = 0;
   fail_open = fail_create = host_oom = false;
   supported = true;
   init_result = VK_SUCCESS;
   last_path[0] = 0;
}

static void
test_selection(void)
{
   char selected[PANVK_KBASE_PATH_SIZE];
   assert(panvk_kbase_select_device(NULL, NULL, selected) == PANVK_KBASE_SELECTION_DEFAULT);
   assert(!selected[0]);
   assert(panvk_kbase_select_device(NULL, "kbase", selected) == PANVK_KBASE_SELECTION_DEFAULT);
   const char *bad_paths[] = {"", "mali0", "/dev/mali", "/dev/mali-1", "/dev/mali0/../mem", "/dev/mali0x", "/home/zl/mali0"};
   for (unsigned i = 0; i < ARRAY_SIZE(bad_paths); i++) {
      assert(panvk_kbase_select_device(bad_paths[i], "kbase", selected) == PANVK_KBASE_SELECTION_INVALID);
      assert(!selected[0]);
   }
   const char *bad_restrictions[] = {NULL, "", "all", "kbase,panthor", " kbase"};
   for (unsigned i = 0; i < ARRAY_SIZE(bad_restrictions); i++)
      assert(panvk_kbase_select_device("/dev/mali0", bad_restrictions[i], selected) == PANVK_KBASE_SELECTION_INVALID);
   assert(panvk_kbase_select_device("/dev/mali0", "kbase", selected) == PANVK_KBASE_SELECTION_EXPLICIT);
   assert(!strcmp(selected, "/dev/mali0") && !opens);
}

static void
test_open(void)
{
   reset();
   struct pan_kmod_dev *out = (void *)1;
   assert(panvk_kbase_open_device("/home/zl/invalid", &allocator, &out) == VK_ERROR_INCOMPATIBLE_DRIVER);
   assert(!out && !opens);
   fail_open = true;
   assert(panvk_kbase_open_device("/dev/mali0", &allocator, &out) == VK_ERROR_INCOMPATIBLE_DRIVER);
   assert(!out && opens == 1 && creates == 0 && !closes);
   fail_open = false;
   fail_create = true;
   assert(panvk_kbase_open_device("/dev/mali0", &allocator, &out) == VK_ERROR_INCOMPATIBLE_DRIVER);
   assert(!out && creates == 1 && closes == 1);
   host_oom = true;
   assert(panvk_kbase_open_device("/dev/mali0", &allocator, &out) == VK_ERROR_OUT_OF_HOST_MEMORY);
   assert(errno == 0 && !out && closes == 2);
   fail_create = false;
   supported = false;
   assert(panvk_kbase_open_device("/dev/mali0", &allocator, &out) == VK_ERROR_INCOMPATIBLE_DRIVER);
   assert(!out && destroys == 1 && closes == 3);
   supported = true;
   assert(panvk_kbase_open_device("/dev/mali0", &allocator, &out) == VK_SUCCESS);
   assert(out == &fake_dev && closes == 3 && !strcmp(last_path, "/dev/mali0"));
   pan_kmod_dev_destroy(out);
   assert(closes == 4 && destroys == 2);
}

static void
test_enumerate(void)
{
   reset();
   struct panvk_instance instance = {0};
   instance.vk.alloc = *vk_default_allocator();
   list_inithead(&instance.vk.physical_devices.list);
   assert(panvk_kbase_enumerate_physical_device(&instance) == VK_SUCCESS);
   assert(!initializes && list_is_empty(&instance.vk.physical_devices.list));
   char path[] = "/dev/mali0";
   instance.kbase.selection = panvk_kbase_select_device(path, "kbase", instance.kbase.path);
   strcpy(path, "/dev/mali1");
   assert(!strcmp(instance.kbase.path, "/dev/mali0"));
   struct panvk_instance snapshot = {0};
   snapshot.kbase.selection = panvk_kbase_select_device("/dev/mali0", "kbase", snapshot.kbase.path);
   instance.kbase.selection = panvk_kbase_select_device("/dev/mali1", "kbase", instance.kbase.path);
   assert(!strcmp(snapshot.kbase.path, "/dev/mali0"));
   assert(!strcmp(instance.kbase.path, "/dev/mali1"));
   init_result = VK_ERROR_INCOMPATIBLE_DRIVER;
   assert(panvk_kbase_enumerate_physical_device(&instance) == VK_SUCCESS);
   assert(initializes == 1 && list_is_empty(&instance.vk.physical_devices.list));
   init_result = VK_ERROR_OUT_OF_HOST_MEMORY;
   assert(panvk_kbase_enumerate_physical_device(&instance) == VK_ERROR_OUT_OF_HOST_MEMORY);
   assert(initializes == 2 && list_is_empty(&instance.vk.physical_devices.list));
   init_result = VK_SUCCESS;
   assert(panvk_kbase_enumerate_physical_device(&instance) == VK_SUCCESS);
   assert(initializes == 3 && !list_is_empty(&instance.vk.physical_devices.list));
   struct vk_physical_device *vk = list_first_entry(&instance.vk.physical_devices.list, struct vk_physical_device, link);
   list_del(&vk->link);
   vk_free(&instance.vk.alloc, to_panvk_physical_device(vk));
}

static void
test_policy(void)
{
   struct panvk_physical_device device = {0};
   device.kmod.dev = &fake_dev;
   fake_dev.ops = &kbase_kmod_ops;
   panvk_kbase_physical_device_setup(&device);
   assert(device.vk.supported_sync_types == device.sync_types);
   assert(device.sync_types[0] == &panvk_kbase_sync_type &&
          device.sync_types[1] == &panvk_kbase_timeline_sync_type &&
          !device.sync_types[2]);
   assert((device.sync_types[0]->features & VK_SYNC_FEATURE_GPU_WAIT) &&
          !(device.sync_types[0]->features & VK_SYNC_FEATURE_TIMELINE));
   struct vk_device_extension_table ext;
   struct vk_features features;
   memset(&ext, 0xff, sizeof(ext));
   memset(&features, 0xff, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   /* Default Batch 2 Vulkan 1.3 capability surface; swapchain still requires WSI
    * and unverified/excluded features remain false. */
   const struct vk_device_extension_table expected_ext = {
      .KHR_external_memory = true,
      .KHR_external_memory_fd = true,
      .EXT_external_memory_dma_buf = true,
      .KHR_driver_properties = true,
      .KHR_get_memory_requirements2 = true,
      .KHR_bind_memory2 = true,
      .KHR_dedicated_allocation = true,
      .KHR_maintenance1 = true,
      .KHR_maintenance2 = true,
      .KHR_maintenance3 = true,
      .KHR_maintenance4 = true,
      .KHR_maintenance5 = true,
      .KHR_copy_commands2 = true,
      .KHR_create_renderpass2 = true,
      .KHR_map_memory2 = true,
      .KHR_relaxed_block_layout = true,
      .KHR_storage_buffer_storage_class = true,
      .EXT_private_data = true,
      .KHR_shader_draw_parameters = true,
      .KHR_16bit_storage = true,
      .KHR_multiview = true,
      .KHR_sampler_ycbcr_conversion = true,
      .KHR_variable_pointers = true,
      .KHR_buffer_device_address = true,
      .KHR_timeline_semaphore = true,
      .KHR_synchronization2 = true,
      .KHR_8bit_storage = true,
      .KHR_depth_stencil_resolve = true,
      .KHR_image_format_list = true,
      .KHR_shader_float_controls = true,
      .KHR_shader_float16_int8 = true,
      .KHR_shader_subgroup_extended_types = true,
      .KHR_spirv_1_4 = true,
      .KHR_uniform_buffer_standard_layout = true,
      .KHR_separate_depth_stencil_layouts = true,
      .KHR_imageless_framebuffer = true,
      .KHR_draw_indirect_count = true,
      .EXT_host_query_reset = true,
      .EXT_scalar_block_layout = true,
      .EXT_descriptor_indexing = true,
      .KHR_vulkan_memory_model = true,
      .KHR_dynamic_rendering = true,
      .KHR_format_feature_flags2 = true,
      .KHR_shader_non_semantic_info = true,
      .KHR_shader_terminate_invocation = true,
      .KHR_shader_quad_control = true,
      .KHR_shader_maximal_reconvergence = true,
      .EXT_shader_demote_to_helper_invocation = true,
      .EXT_inline_uniform_block = true,
      .EXT_tooling_info = true,
      .EXT_texel_buffer_alignment = true,
      .KHR_zero_initialize_workgroup_memory = true,
      .EXT_subgroup_size_control = true,
      .KHR_shader_integer_dot_product = true,
      .EXT_pipeline_creation_cache_control = true,
      .KHR_shader_atomic_int64 = true,
      .KHR_sampler_mirror_clamp_to_edge = true,
      .EXT_sampler_filter_minmax = true,
      .KHR_descriptor_update_template = true,
      .KHR_push_descriptor = true,
      .KHR_vertex_attribute_divisor = true,
      .EXT_vertex_attribute_divisor = true,
      .KHR_index_type_uint8 = true,
      .EXT_index_type_uint8 = true,
      .KHR_line_rasterization = true,
      .EXT_line_rasterization = true,
      .KHR_load_store_op_none = true,
      .EXT_load_store_op_none = true,
      .EXT_extended_dynamic_state = true,
      .EXT_extended_dynamic_state2 = true,
      .EXT_vertex_input_dynamic_state = true,
      .EXT_4444_formats = true,
      .EXT_color_write_enable = true,
      .EXT_custom_border_color = true,
      .EXT_depth_clip_enable = true,
      .KHR_device_group = true,
      .KHR_maintenance6 = true,
      .KHR_maintenance7 = true,
      .KHR_maintenance8 = true,
      .KHR_maintenance9 = true,
      .KHR_maintenance10 = true,
      .KHR_maintenance11 = true,
      .KHR_dynamic_rendering_local_read = true,
      .KHR_shader_float_controls2 = true,
      .KHR_shader_expect_assume = true,
      .KHR_shader_subgroup_rotate = true,
      .KHR_shader_fma = true,
      .EXT_host_image_copy = true,
      .EXT_pipeline_robustness = true,
      .KHR_global_priority = true,
      .EXT_global_priority = true,
      .EXT_global_priority_query = true,
      .KHR_internally_synchronized_queues = true,
      .EXT_extended_dynamic_state3 = true,
      .KHR_pipeline_library = true,
      .EXT_graphics_pipeline_library = true,
      .KHR_robustness2 = true,
      .EXT_robustness2 = true,
      .EXT_mutable_descriptor_type = true,
      .VALVE_mutable_descriptor_type = true,
      .EXT_descriptor_buffer = true,
      .EXT_depth_bias_control = true,
      .EXT_depth_clamp_control = true,
      .EXT_depth_clip_control = true,
      .KHR_depth_clamp_zero_one = true,
      .EXT_depth_clamp_zero_one = true,
      .EXT_border_color_swizzle = true,
      .EXT_provoking_vertex = true,
      .EXT_primitive_topology_list_restart = true,
      .EXT_primitives_generated_query = true,
      .EXT_image_2d_view_of_3d = true,
      .EXT_image_sliced_view_of_3d = true,
      .EXT_image_view_min_lod = true,
      .EXT_non_seamless_cube_map = true,
      .EXT_separate_stencil_usage = true,
      .EXT_dynamic_rendering_unused_attachments = true,
      .EXT_attachment_feedback_loop_layout = true,
      .EXT_attachment_feedback_loop_dynamic_state = true,
      .EXT_conditional_rendering = true,
      .KHR_copy_memory_indirect = true,
      .EXT_nested_command_buffer = true,
      .KHR_unified_image_layouts = true,
      .EXT_legacy_dithering = true,
      .EXT_rgba10x6_formats = true,
      .EXT_ycbcr_2plane_444_formats = true,
      .EXT_ycbcr_image_arrays = true,
      .EXT_image_robustness = true,
      .EXT_image_compression_control = true,
      .EXT_zero_initialize_device_memory = true,
      .EXT_memory_budget = true,
      .EXT_texture_compression_astc_hdr = true,
      .EXT_texture_compression_astc_3d = true,
      .EXT_device_memory_report = true,
      .EXT_device_address_binding_report = true,
      .EXT_external_memory_acquire_unmodified = true,
      .EXT_queue_family_foreign = true,
      .KHR_cooperative_matrix = true,
      .KHR_fragment_shading_rate = true,
      .KHR_compute_shader_derivatives = true,
      .KHR_workgroup_memory_explicit_layout = true,
      .KHR_shader_subgroup_uniform_control_flow = true,
      .KHR_shader_untyped_pointers = true,
      .KHR_shader_constant_data = true,
      .KHR_shader_relaxed_extended_instruction = true,
      .EXT_shader_atomic_float = true,
      .EXT_shader_image_atomic_int64 = true,
      .EXT_shader_stencil_export = true,
      .EXT_shader_tile_image = true,
      .EXT_shader_subgroup_ballot = true,
      .EXT_shader_subgroup_vote = true,
      .EXT_shader_viewport_index_layer = true,
      .EXT_shader_replicated_composites = true,
      .EXT_shader_uniform_buffer_unsized_array = true,
      .KHR_shader_clock = true,
      .KHR_calibrated_timestamps = true,
      .EXT_calibrated_timestamps = true,
      .EXT_conservative_rasterization = true,
      .EXT_multisampled_render_to_single_sampled = false,
      .EXT_rasterization_order_attachment_access = true,
      .ARM_rasterization_order_attachment_access = true,
      .KHR_pipeline_binary = true,
      .KHR_pipeline_executable_properties = true,
      .EXT_pipeline_creation_feedback = true,
      .EXT_shader_module_identifier = true,
      .EXT_astc_decode_mode = true,
      .EXT_buffer_device_address = true,
      .ARM_shader_core_builtins = true,
      .ARM_shader_core_properties = true,
      .ARM_scheduling_controls = true,
      .GOOGLE_decorate_string = true,
      .GOOGLE_hlsl_functionality1 = true,
      .GOOGLE_user_type = true,
      .INTEL_shader_integer_functions2 = true,
      .EXT_debug_marker = true,
      .EXT_multi_draw = true,
      .EXT_transform_feedback = true,
      .EXT_image_drm_format_modifier = true,
      .KHR_swapchain = true,
      .KHR_swapchain_mutable_format = true,
      .KHR_swapchain_maintenance1 = true,
      .EXT_swapchain_maintenance1 = true,
      .KHR_incremental_present = true,
      .KHR_present_id = true,
      .KHR_present_id2 = true,
      .KHR_present_wait = true,
      .KHR_present_wait2 = true,
      .EXT_hdr_metadata = true,
      .EXT_present_timing = true,
      .KHR_external_fence = true,
      .KHR_external_fence_fd = true,
      .KHR_external_semaphore = true,
      .KHR_external_semaphore_fd = true,
#ifdef PANVK_HAS_RT
      .KHR_deferred_host_operations = true,
      .KHR_acceleration_structure = true,
      .KHR_ray_query = true,
      .KHR_ray_tracing_position_fetch = true,
#endif
   };
   assert(!memcmp(&ext, &expected_ext, sizeof(ext)));
   const struct vk_features kbase_features = {
      .samplerAnisotropy = true,
      .robustBufferAccess = true,
      .depthClamp = true,
      .depthBiasClamp = true,
      .independentBlend = true,
      .storageBuffer16BitAccess = true,
      .uniformAndStorageBuffer16BitAccess = true,
      .storagePushConstant16 = true,
      .storageInputOutput16 = true,
      .multiview = true,
      .variablePointers = true,
      .variablePointersStorageBuffer = true,
      .samplerYcbcrConversion = true,
      .shaderDrawParameters = true,
      .fragmentStoresAndAtomics = true,
      .fullDrawIndexUint32 = true,
      .imageCubeArray = true,
      .sampleRateShading = true,
      .dualSrcBlend = true,
      .logicOp = true,
      .multiDrawIndirect = true,
      .drawIndirectFirstInstance = true,
      .wideLines = true,
      .largePoints = true,
      .alphaToOne = true,
      .textureCompressionETC2 = true,
      .textureCompressionASTC_LDR = true,
#ifdef PANVK_HAS_BC_EMU
      .textureCompressionBC = true,
#endif
      .occlusionQueryPrecise = true,
      .pipelineStatisticsQuery = true,
      .multiviewGeometryShader = true,
      .multiviewTessellationShader = true,
      .geometryShader = true,
      .tessellationShader = true,
      .shaderTessellationAndGeometryPointSize = true,
      .inheritedQueries = true,
      .fillModeNonSolid = true,
      .depthBounds = true,
      .multiViewport = true,
      .shaderImageGatherExtended = true,
      .shaderStorageImageExtendedFormats = true,
      .shaderStorageImageMultisample = true,
      .shaderStorageImageReadWithoutFormat = true,
      .shaderStorageImageWriteWithoutFormat = true,
      .shaderClipDistance = true,
      .shaderCullDistance = true,
      .shaderResourceMinLod = true,
      .variableMultisampleRate = true,
      .bufferDeviceAddress = true,
      .timelineSemaphore = true,
      .synchronization2 = true,
      .privateData = true,
      .maintenance4 = true,
      .shaderUniformBufferArrayDynamicIndexing = true,
      .shaderSampledImageArrayDynamicIndexing = true,
      .shaderStorageBufferArrayDynamicIndexing = true,
      .shaderStorageImageArrayDynamicIndexing = true,
      .shaderInputAttachmentArrayDynamicIndexing = true,
      .shaderUniformTexelBufferArrayDynamicIndexing = true,
      .shaderStorageTexelBufferArrayDynamicIndexing = true,
      .scalarBlockLayout = true,
      .uniformBufferStandardLayout = true,
      .storageBuffer8BitAccess = true,
      .uniformAndStorageBuffer8BitAccess = true,
      .storagePushConstant8 = true,
      .hostQueryReset = true,
      .imagelessFramebuffer = true,
      .separateDepthStencilLayouts = true,
      .drawIndirectCount = true,
      .subgroupBroadcastDynamicId = true,
      .descriptorIndexing = true,
      .runtimeDescriptorArray = true,
      .shaderUniformBufferArrayNonUniformIndexing = true,
      .shaderSampledImageArrayNonUniformIndexing = true,
      .shaderStorageImageArrayNonUniformIndexing = true,
      .shaderUniformTexelBufferArrayNonUniformIndexing = true,
      .shaderStorageTexelBufferArrayNonUniformIndexing = true,
      .shaderStorageBufferArrayNonUniformIndexing = true,
      .shaderInputAttachmentArrayNonUniformIndexing = true,
      .descriptorBindingUniformBufferUpdateAfterBind = true,
      .descriptorBindingSampledImageUpdateAfterBind = true,
      .descriptorBindingStorageImageUpdateAfterBind = true,
      .descriptorBindingStorageBufferUpdateAfterBind = true,
      .descriptorBindingUniformTexelBufferUpdateAfterBind = true,
      .descriptorBindingStorageTexelBufferUpdateAfterBind = true,
      .descriptorBindingUpdateUnusedWhilePending = true,
      .descriptorBindingPartiallyBound = true,
      .descriptorBindingVariableDescriptorCount = true,
      .vulkanMemoryModel = true,
      .vulkanMemoryModelDeviceScope = true,
      .vulkanMemoryModelAvailabilityVisibilityChains = true,
      .shaderInt16 = true,
      .shaderInt64 = true,
      .shaderInt8 = true,
      .shaderFloat16 = true,
      .shaderSubgroupExtendedTypes = true,
      .dynamicRendering = true,
      .maintenance5 = true,
      .shaderZeroInitializeWorkgroupMemory = true,
      .subgroupSizeControl = true,
      .computeFullSubgroups = true,
      .shaderIntegerDotProduct = true,
      .pipelineCreationCacheControl = true,
      .robustImageAccess = true,
      .texelBufferAlignment = true,
      .textureCompressionASTC_HDR = true,
      .textureCompressionASTC_3D = true,
      .samplerMirrorClampToEdge = true,
      .samplerFilterMinmax = true,
      .shaderOutputLayer = true,
      .shaderOutputViewportIndex = true,
      .shaderBufferInt64Atomics = true,
      .shaderSharedInt64Atomics = true,
      .vertexAttributeInstanceRateDivisor = true,
      .vertexAttributeInstanceRateZeroDivisor = true,
      .indexTypeUint8 = true,
      .rectangularLines = true,
      .bresenhamLines = true,
      .pushDescriptor = true,
      .extendedDynamicState = true,
      .extendedDynamicState2 = true,
      .extendedDynamicState2LogicOp = true,
      .extendedDynamicState2PatchControlPoints = true,
      .vertexInputDynamicState = true,
      .formatA4R4G4B4 = true,
      .formatA4B4G4R4 = true,
      .colorWriteEnable = true,
      .customBorderColors = true,
      .depthClipEnable = true,
      .shaderTerminateInvocation = true,
      .shaderQuadControl = true,
      .shaderMaximalReconvergence = true,
      .shaderDemoteToHelperInvocation = true,
      .inlineUniformBlock = true,
      .descriptorBindingInlineUniformBlockUpdateAfterBind = true,
      .globalPriorityQuery = true,
      .shaderSubgroupRotate = true,
      .shaderSubgroupRotateClustered = true,
      .shaderFloatControls2 = true,
      .shaderExpectAssume = true,
      .dynamicRenderingLocalRead = true,
      .maintenance6 = true,
      .pipelineRobustness = true,
      .hostImageCopy = true,
      .maintenance7 = true,
      .maintenance8 = true,
      .maintenance9 = true,
      .maintenance10 = true,
      .maintenance11 = true,
      .internallySynchronizedQueues = true,
      .extendedDynamicState3TessellationDomainOrigin = true,
      .extendedDynamicState3DepthClampEnable = true,
      .extendedDynamicState3PolygonMode = true,
      .extendedDynamicState3RasterizationSamples = true,
      .extendedDynamicState3SampleMask = true,
      .extendedDynamicState3AlphaToCoverageEnable = true,
      .extendedDynamicState3AlphaToOneEnable = true,
      .extendedDynamicState3LogicOpEnable = true,
      .multiDraw = true,
      .extendedDynamicState3ColorBlendEnable = true,
      .extendedDynamicState3ColorBlendEquation = true,
      .extendedDynamicState3ColorWriteMask = true,
      .extendedDynamicState3RasterizationStream = true,
      .extendedDynamicState3ConservativeRasterizationMode = true,
      .extendedDynamicState3DepthClipEnable = true,
      .extendedDynamicState3DepthClipNegativeOneToOne = true,
      .extendedDynamicState3LineRasterizationMode = true,
      .graphicsPipelineLibrary = true,
      .robustBufferAccess2 = true,
      .robustImageAccess2 = true,
      .nullDescriptor = true,
      .mutableDescriptorType = true,
      .depthBiasControl = true,
      .depthBiasExact = true,
      .depthClampControl = true,
      .depthClipControl = true,
      .depthClampZeroOne = true,
      .borderColorSwizzle = true,
      .borderColorSwizzleFromImage = true,
      .customBorderColorWithoutFormat = true,
      .provokingVertexLast = true,
      .transformFeedback = true,
      .geometryStreams = true,
      .transformFeedbackPreservesProvokingVertex = true,
      .primitiveTopologyListRestart = true,
      .primitiveTopologyPatchListRestart = true,
      .primitivesGeneratedQuery = true,
      .primitivesGeneratedQueryWithRasterizerDiscard = true,
      .primitivesGeneratedQueryWithNonZeroStreams = true,
      .image2DViewOf3D = true,
      .sampler2DViewOf3D = true,
      .imageSlicedViewOf3D = true,
      .minLod = true,
      .nonSeamlessCubeMap = true,
      .dynamicRenderingUnusedAttachments = true,
      .attachmentFeedbackLoopLayout = true,
      .attachmentFeedbackLoopDynamicState = true,
      .conditionalRendering = true,
      .inheritedConditionalRendering = true,
      .indirectMemoryCopy = true,
      .nestedCommandBuffer = true,
      .nestedCommandBufferRendering = true,
      .nestedCommandBufferSimultaneousUse = true,
      .unifiedImageLayouts = true,
      .legacyDithering = true,
      .formatRgba10x6WithoutYCbCrSampler = true,
      .ycbcr2plane444Formats = true,
      .ycbcrImageArrays = true,
      .imageCompressionControl = true,
      .zeroInitializeDeviceMemory = true,
      .deviceMemoryReport = true,
      .reportAddressBinding = true,
      .cooperativeMatrix = true,
      .cooperativeMatrixRobustBufferAccess = true,
      .pipelineFragmentShadingRate = true,
      .attachmentFragmentShadingRate = true,
      .computeDerivativeGroupQuads = true,
      .computeDerivativeGroupLinear = true,
      .workgroupMemoryExplicitLayout = true,
      .workgroupMemoryExplicitLayoutScalarBlockLayout = true,
      .workgroupMemoryExplicitLayout8BitAccess = true,
      .workgroupMemoryExplicitLayout16BitAccess = true,
      .shaderSubgroupUniformControlFlow = true,
      .shaderUntypedPointers = true,
      .shaderConstantData = true,
      .shaderRelaxedExtendedInstruction = true,
      .shaderBufferFloat32Atomics = true,
      .shaderSharedFloat32Atomics = true,
      .shaderImageFloat32Atomics = true,
      .shaderImageInt64Atomics = true,
      .shaderTileImageColorReadAccess = true,
      .shaderTileImageDepthReadAccess = true,
      .shaderTileImageStencilReadAccess = true,
      .shaderReplicatedComposites = true,
      .shaderUniformBufferUnsizedArray = true,
      .shaderSubgroupClock = true,
      .shaderDeviceClock = true,
      .shaderFmaFloat16 = true,
      .shaderFmaFloat32 = true,
      .multisampledRenderToSingleSampled = false,
      .rasterizationOrderColorAttachmentAccess = true,
      .rasterizationOrderDepthAttachmentAccess = true,
      .rasterizationOrderStencilAttachmentAccess = true,
      .pipelineBinaries = true,
      .descriptorBuffer = true,
      .descriptorBufferPushDescriptors = true,
      .descriptorBufferImageLayoutIgnored = true,
#ifdef PANVK_HAS_RT
      .accelerationStructure = true,
      .descriptorBindingAccelerationStructureUpdateAfterBind = true,
      .rayQuery = true,
      .rayTracingPositionFetch = true,
#endif
      .pipelineExecutableInfo = true,
      .shaderModuleIdentifier = true,
      .shaderCoreBuiltins = true,
      .schedulingControls = true,
      .shaderIntegerFunctions2 = true,
      .presentId = true,
      .presentId2 = true,
      .presentWait = true,
      .presentWait2 = true,
      .swapchainMaintenance1 = true,
      .presentTiming = true,
      .presentAtRelativeTime = true,
   };
   assert(!memcmp(&features, &kbase_features, sizeof(features)));
   assert(!features.vertexPipelineStoresAndAtomics &&
#ifndef PANVK_HAS_BC_EMU
          !features.textureCompressionBC &&
#endif
          !features.bufferDeviceAddressCaptureReplay &&
          !features.bufferDeviceAddressMultiDevice &&
          !features.sparseBinding);
   struct vk_properties props = {.apiVersion = VK_API_VERSION_1_4,
      .timestampComputeAndGraphics = true, .timestampPeriod = 10,
      .conformanceVersion = {1, 4, 1, 2},
      .lineWidthRange = {0.0f, 7.9921875f},
      .lineWidthGranularity = 1.0f / 128.0f,
      .pointSizeRange = {1.0f, 1024.0f},
      .pointSizeGranularity = 1.0f / 16.0f,
      .maxClipDistances = 8,
      .maxCombinedClipAndCullDistances = 8};
   panvk_kbase_physical_device_properties(&props);
   assert(props.apiVersion == VK_API_VERSION_1_4 && props.timestampComputeAndGraphics);
   assert(props.timestampPeriod == 10.0f && !props.conformanceVersion.major);
   assert(props.maxTimelineSemaphoreValueDifference == UINT64_MAX);
   assert(props.maxClipDistances == 8 && props.maxCombinedClipAndCullDistances == 8);
   assert(props.lineWidthRange[0] == (1.0f / 128.0f) &&
          props.lineWidthRange[1] == 7.9921875f &&
          props.lineWidthGranularity == (1.0f / 128.0f) &&
          props.pointSizeRange[0] == 1.0f && props.pointSizeRange[1] == 1024.0f &&
          props.pointSizeGranularity == (1.0f / 16.0f));

   const float measured_period = (float)(1e9 / 13000000.0);
   setenv("PANVK_KBASE_EXPERIMENT", "tsAdvert", 1);
   props = (struct vk_properties){
      .timestampComputeAndGraphics = true,
      .timestampPeriod = measured_period,
   };
   panvk_kbase_physical_device_properties(&props);
   assert(props.timestampComputeAndGraphics &&
          props.timestampPeriod == measured_period);
   props = (struct vk_properties){.timestampComputeAndGraphics = true};
   panvk_kbase_physical_device_properties(&props);
   assert(!props.timestampComputeAndGraphics && props.timestampPeriod == 1.0f);
   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.0,tsAdvert", 1);
   props = (struct vk_properties){
      .timestampComputeAndGraphics = true,
      .timestampPeriod = measured_period,
   };
   panvk_kbase_physical_device_properties(&props);
   assert(props.apiVersion == VK_API_VERSION_1_0 &&
          !props.timestampComputeAndGraphics && props.timestampPeriod == 1.0f);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* apiVersion1.3 rollback drops Vulkan 1.4 features while retaining 1.3. */
   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.3", 1);
   props = (struct vk_properties){.apiVersion = VK_API_VERSION_1_4};
   panvk_kbase_physical_device_properties(&props);
   assert(props.apiVersion == VK_API_VERSION_1_3);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(features.dynamicRendering && features.maintenance5 &&
          !ext.KHR_maintenance6 && !features.maintenance6 &&
          !features.hostImageCopy && !features.cooperativeMatrix);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* apiVersion1.2 rollback drops Vulkan 1.3 features while retaining 1.2. */
   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.2", 1);
   props = (struct vk_properties){.apiVersion = VK_API_VERSION_1_4};
   panvk_kbase_physical_device_properties(&props);
   assert(props.apiVersion == VK_API_VERSION_1_2);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(features.vulkanMemoryModel && features.descriptorIndexing &&
          features.subgroupBroadcastDynamicId && features.timelineSemaphore);
   assert(!ext.KHR_dynamic_rendering && !features.dynamicRendering &&
          !features.maintenance5 && !features.shaderIntegerDotProduct &&
          !features.shaderZeroInitializeWorkgroupMemory &&
          !features.robustImageAccess);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* apiVersion1.1 rollback drops Vulkan 1.2/1.3 features. */
   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.1", 1);
   props = (struct vk_properties){.apiVersion = VK_API_VERSION_1_4};
   panvk_kbase_physical_device_properties(&props);
   assert(props.apiVersion == VK_API_VERSION_1_1);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(!features.scalarBlockLayout && !features.uniformBufferStandardLayout &&
          !features.imagelessFramebuffer && !features.separateDepthStencilLayouts &&
          !features.descriptorIndexing && !features.vulkanMemoryModel &&
          !features.dynamicRendering && !features.inlineUniformBlock &&
          !features.maintenance5);
   assert(features.bufferDeviceAddress && features.timelineSemaphore &&
          features.synchronization2 && features.multiview);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* Default 1.4 exposes KHR/EXT_robustness2 + robustBufferAccess2 +
    * robustImageAccess2 + nullDescriptor. Under apiVersion1.3 rollback,
    * nullDescriptor remains opt-in via PANVK_KBASE_EXPERIMENT=apiVersion1.3,nullDescriptor. */
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(ext.KHR_robustness2 && ext.EXT_robustness2 &&
          features.nullDescriptor && features.robustBufferAccess2 &&
          features.robustImageAccess2);

   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.3", 1);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(!ext.EXT_robustness2 && !features.nullDescriptor);

   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.3,nullDescriptor", 1);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(ext.EXT_robustness2 && features.nullDescriptor);
   assert(!features.robustBufferAccess2 && !features.robustImageAccess2);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* MSRTSS is off by default because Zink inflates every single-sampled
    * texture with 2x..16x companion images; opt back in with the msrtss
    * experiment token. */
   assert(!ext.EXT_multisampled_render_to_single_sampled &&
          !features.multisampledRenderToSingleSampled);
   setenv("PANVK_KBASE_EXPERIMENT", "msrtss", 1);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(ext.EXT_multisampled_render_to_single_sampled &&
          features.multisampledRenderToSingleSampled);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* The apiVersion1.0 rollback still restores the 1.0 surface. */
   setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.0", 1);
   props = (struct vk_properties){.apiVersion = VK_API_VERSION_1_4};
   panvk_kbase_physical_device_properties(&props);
   struct vk_device_extension_table ext10;
   struct vk_features features10;
   panvk_kbase_physical_device_capabilities(&ext10, &features10);
   assert(props.apiVersion == VK_API_VERSION_1_0);
   assert(props.maxTimelineSemaphoreValueDifference == UINT64_MAX);
   assert(ext10.KHR_external_memory_fd && !ext10.KHR_maintenance3 &&
          !ext10.EXT_private_data);
   assert(!ext10.KHR_shader_draw_parameters && !ext10.KHR_16bit_storage &&
          !ext10.KHR_multiview && !ext10.KHR_sampler_ycbcr_conversion &&
          !ext10.KHR_variable_pointers && !ext10.KHR_buffer_device_address &&
          !ext10.KHR_timeline_semaphore && !ext10.KHR_synchronization2 &&
          !ext10.KHR_dynamic_rendering && !ext10.KHR_vulkan_memory_model);
   assert(!features10.shaderDrawParameters && !features10.storageInputOutput16 &&
          !features10.multiview && !features10.variablePointers &&
          !features10.variablePointersStorageBuffer &&
          !features10.samplerYcbcrConversion &&
          !features10.bufferDeviceAddress && !features10.timelineSemaphore &&
          !features10.synchronization2 && !features10.dynamicRendering &&
          !features10.vulkanMemoryModel && !features10.descriptorIndexing);
   unsetenv("PANVK_KBASE_EXPERIMENT");

   /* WSI mode toggles: native is default; PANVK_KBASE_WSI_NATIVE=0 withdraws
    * swapchain extensions and features; PANVK_KBASE_WSI_SW=1 opts into SW. */
   assert(panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_NATIVE);
   setenv("PANVK_KBASE_WSI_NATIVE", "0", 1);
   assert(panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_DISABLED);
   memset(&ext, 0, sizeof(ext));
   memset(&features, 0, sizeof(features));
   panvk_kbase_physical_device_capabilities(&ext, &features);
   assert(!ext.KHR_swapchain && !ext.KHR_swapchain_maintenance1 &&
          !ext.KHR_present_id && !features.presentId &&
          !features.swapchainMaintenance1);
   setenv("PANVK_KBASE_WSI_SW", "1", 1);
   assert(panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_SW);
   setenv("PANVK_KBASE_WSI_NATIVE", "1", 1);
   assert(panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_NATIVE);
   unsetenv("PANVK_KBASE_WSI_SW");
   unsetenv("PANVK_KBASE_WSI_NATIVE");
}

int
main(void)
{
   unsetenv("PANVK_KBASE_WSI_NATIVE");
   unsetenv("PANVK_KBASE_WSI_SW");
   unsetenv("PANVK_KBASE_EXPERIMENT");
   test_selection();
   test_open();
   test_enumerate();
   test_policy();
   return 0;
}
