/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2026 NXP
 *
 * Derived from tu_device.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "util/build_id.h"
#include "panvk_drirc.h"
#include "util/mesa-blake3.h"
#include "util/os_misc.h"
#include "util/u_call_once.h"

#include <stdlib.h>
#include <string.h>

#include "vk_alloc.h"
#include "vk_log.h"

#include "pan_trace.h"

#include "panvk_entrypoints.h"
#include "panvk_instance.h"
#include "panvk_macros.h"
#include "panvk_perf_knobs.h"
#include "panvk_physical_device.h"

#ifdef HAVE_VALGRIND
#include <memcheck.h>
#include <valgrind.h>
#define VG(x) x
#else
#define VG(x)
#endif

static const struct debug_control panvk_debug_options[] = {
   {"startup", PANVK_DEBUG_STARTUP},
   {"nir", PANVK_DEBUG_NIR},
   {"trace", PANVK_DEBUG_TRACE},
   {"sync", PANVK_DEBUG_SYNC},
   {"noafbc", PANVK_DEBUG_NO_AFBC},
   {"linear", PANVK_DEBUG_LINEAR},
   {"dump", PANVK_DEBUG_DUMP},
   {"cs", PANVK_DEBUG_CS},
   {"copy_gfx", PANVK_DEBUG_COPY_GFX},
   {"force_simultaneous", PANVK_DEBUG_FORCE_SIMULTANEOUS},
   {"implicit_others_inv", PANVK_DEBUG_IMPLICIT_OTHERS_INV},
   {"force_blackhole", PANVK_DEBUG_FORCE_BLACKHOLE},
   {"wsi_no_afbc", PANVK_DEBUG_WSI_NO_AFBC},
   {"no_wb_mmap", PANVK_DEBUG_NO_WB_MMAP},
   {"no_user_mmap_sync", PANVK_DEBUG_NO_USER_MMAP_SYNC},
   {"cached_before_coherent", PANVK_DEBUG_CACHED_BEFORE_COHERENT},
   {"no_extended_va_range", PANVK_DEBUG_NO_EXTENDED_VA_RANGE},
   {"hsr_prepass", PANVK_DEBUG_HSR_PREPASS},
   {"no_hsr_prepass", PANVK_DEBUG_NO_HSR_PREPASS},
   {"no_crc", PANVK_DEBUG_NO_CRC},
   {"alias_writeback", PANVK_DEBUG_ALIAS_WRITEBACK},
   {"first_frame", PANVK_DEBUG_FIRST_FRAME},
   {"alias_geometry", PANVK_DEBUG_ALIAS_GEOMETRY},
   {"kcpu_event", PANVK_DEBUG_KCPU_EVENT},
   {NULL, 0},
};

uint64_t panvk_debug;

uint32_t panvk_perf_knobs;

static const struct {
   const char *name;
   uint32_t knob;
} panvk_perf_knob_names[] = {
   {"PANVK_CSF_FS_IDLE_CLEAN", PANVK_PERF_FS_IDLE_CLEAN},
   {"PANVK_CSF_DESC_DIRTY", PANVK_PERF_CSF_DESC_DIRTY},
   {"PANVK_VB_DIRTY_CMP", PANVK_PERF_VB_DIRTY_CMP},
   {"PANVK_DESC_POOL_HINT", PANVK_PERF_DESC_POOL_HINT},
   {"PANVK_PRELOAD_BARRIER_TRACK", PANVK_PERF_PRELOAD_BARRIER_TRACK},
   {"PANVK_LOGICOP_FPK", PANVK_PERF_LOGICOP_FPK},
   {"PANVK_CMD_SLAB_CACHE", PANVK_PERF_CMD_SLAB_CACHE},
   {"PANVK_PRINTF_FAST_SKIP", PANVK_PERF_PRINTF_FAST_SKIP},
   {"PANVK_CSF_FAU_PUSH_UBO", PANVK_PERF_CSF_FAU_PUSH_UBO},
   {"PANVK_KBASE_SUBMIT_BATCH", PANVK_PERF_KBASE_SUBMIT_BATCH},
   {"PANVK_KBASE_DVS", PANVK_PERF_KBASE_DVS},
   {"PANVK_FS_LAZY_VARIANTS", PANVK_PERF_FS_LAZY_VARIANTS},
   {"PANVK_COMPRESSED_U_TILED", PANVK_PERF_COMPRESSED_U_TILED},
};

void
panvk_perf_knobs_init(void)
{
   uint32_t knobs = 0;

   for (unsigned i = 0; i < ARRAY_SIZE(panvk_perf_knob_names); i++) {
      const char *e = os_get_option(panvk_perf_knob_names[i].name);

      if (!(e && e[0] == '0'))
         knobs |= panvk_perf_knob_names[i].knob;
   }

   panvk_perf_knobs = knobs;
}

static void
panvk_debug_init_once(void)
{
   panvk_debug =
      parse_debug_string(os_get_option("PANVK_DEBUG"), panvk_debug_options);
   panvk_perf_knobs_init();
}

static void
panvk_debug_init(void)
{
   static once_flag once = ONCE_FLAG_INIT;
   call_once(&once, panvk_debug_init_once);

   /* log per VkInstance creation */
   if (PANVK_DEBUG(STARTUP)) {
      char debug_string[256];
      dump_debug_control_string(debug_string, sizeof(debug_string),
                                panvk_debug_options, panvk_debug);
      mesa_logi("panvk_debug: %s", debug_string);
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_EnumerateInstanceVersion(uint32_t *pApiVersion)
{
#ifdef HAVE_PAN_KMOD_KBASE
   if (os_get_option("PANVK_KBASE_DEVICE")) {
      const char *experiment = getenv("PANVK_KBASE_EXPERIMENT");
      bool rollback_1_0 = false;
      bool rollback_1_1 = false;
      bool rollback_1_2 = false;
      bool rollback_1_3 = false;

      /* Batch 4 default surface: Vulkan 1.4 (with explicit rollback tokens
       * for apiVersion1.3 / 1.2 / 1.1 / 1.0). */
      for (const char *p = experiment; p && *p;) {
         const char *end = strchr(p, ',');
         const size_t len = end ? (size_t)(end - p) : strlen(p);
         if (len == strlen("apiVersion1.0") &&
             !strncmp(p, "apiVersion1.0", len))
            rollback_1_0 = true;
         if (len == strlen("apiVersion1.1") &&
             !strncmp(p, "apiVersion1.1", len))
            rollback_1_1 = true;
         if (len == strlen("apiVersion1.2") &&
             !strncmp(p, "apiVersion1.2", len))
            rollback_1_2 = true;
         if (len == strlen("apiVersion1.3") &&
             !strncmp(p, "apiVersion1.3", len))
            rollback_1_3 = true;
         if (!end)
            break;
         p = end + 1;
      }

      *pApiVersion = rollback_1_0 ? VK_API_VERSION_1_0 :
                     (rollback_1_1 ? VK_API_VERSION_1_1 :
                      (rollback_1_2 ? VK_API_VERSION_1_2 :
                       (rollback_1_3 ? VK_API_VERSION_1_3 :
                        VK_API_VERSION_1_4)));
      return VK_SUCCESS;
   }
#endif
   uint32_t version_override = vk_get_version_override();
   *pApiVersion = version_override ? version_override :
      VK_MAKE_API_VERSION(0, 1, 4, VK_HEADER_VERSION);

   return VK_SUCCESS;
}

static const struct vk_instance_extension_table panvk_instance_extensions = {
   .KHR_device_group_creation = true,
   .KHR_external_memory_capabilities = true,
   .KHR_external_semaphore_capabilities = true,
   .KHR_external_fence_capabilities = true,
   .KHR_get_physical_device_properties2 = true,
#ifdef VK_USE_PLATFORM_DISPLAY_KHR
   .KHR_get_display_properties2 = true,
#endif
#ifdef PANVK_USE_WSI_PLATFORM
   .KHR_get_surface_capabilities2 = true,
   .KHR_surface = true,
   .KHR_surface_maintenance1 = true,
   .EXT_surface_maintenance1 = true,
   .EXT_swapchain_colorspace = true,
#endif
#ifdef VK_USE_PLATFORM_DISPLAY_KHR
   .KHR_display = true,
   .EXT_acquire_drm_display = true,
   .EXT_direct_mode_display = true,
   .EXT_display_surface_counter = true,
#endif
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
   .KHR_wayland_surface = true,
#endif
#ifdef VK_USE_PLATFORM_XCB_KHR
   .KHR_xcb_surface = true,
#endif
#ifdef VK_USE_PLATFORM_XLIB_KHR
   .KHR_xlib_surface = true,
#endif
#ifdef VK_USE_PLATFORM_XLIB_XRANDR_EXT
   .EXT_acquire_xlib_display = true,
#endif
   .EXT_debug_report = true,
   .EXT_debug_utils = true,
#ifndef VK_USE_PLATFORM_WIN32_KHR
   .EXT_headless_surface = true,
#endif
};

#ifdef HAVE_PAN_KMOD_KBASE
static const struct vk_instance_extension_table panvk_kbase_instance_extensions = {
   .KHR_device_group_creation = true,
   .KHR_get_physical_device_properties2 = true,
   .KHR_external_memory_capabilities = true,
   .KHR_external_semaphore_capabilities = true,
   .KHR_external_fence_capabilities = true,
   .EXT_debug_report = true,
   .EXT_debug_utils = true,
#ifndef VK_USE_PLATFORM_WIN32_KHR
   .EXT_headless_surface = true,
#endif
#ifdef PANVK_USE_WSI_PLATFORM
   /* WSI needs these at the instance level. */
   .KHR_surface = true,
   .KHR_surface_maintenance1 = true,
   .EXT_surface_maintenance1 = true,
   .EXT_swapchain_colorspace = true,
   .KHR_get_surface_capabilities2 = true,
#endif
#ifdef VK_USE_PLATFORM_XCB_KHR
   .KHR_xcb_surface = true,
#endif
#ifdef VK_USE_PLATFORM_XLIB_KHR
   .KHR_xlib_surface = true,
#endif
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
   .KHR_wayland_surface = true,
#endif
};

/* Surface-free instance table used when kbase WSI is explicitly disabled via
 * PANVK_KBASE_WSI_NATIVE=0, keeping instance surface extensions in lock-step
 * with physical-device WSI entry points. */
static const struct vk_instance_extension_table panvk_kbase_no_wsi_instance_extensions = {
   .KHR_device_group_creation = true,
   .KHR_get_physical_device_properties2 = true,
   .KHR_external_memory_capabilities = true,
   .KHR_external_semaphore_capabilities = true,
   .KHR_external_fence_capabilities = true,
   .EXT_debug_report = true,
   .EXT_debug_utils = true,
};

static const struct vk_instance_extension_table *
panvk_kbase_instance_extension_table(void)
{
   return panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_DISABLED
             ? &panvk_kbase_no_wsi_instance_extensions
             : &panvk_kbase_instance_extensions;
}
#endif

static VkResult
panvk_physical_device_try_create(struct vk_instance *vk_instance,
                                 struct _drmDevice *drm_device,
                                 struct vk_physical_device **out)
{
   struct panvk_instance *instance =
      container_of(vk_instance, struct panvk_instance, vk);

   struct panvk_physical_device *device =
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!device)
      return panvk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result = panvk_physical_device_init(device, instance, drm_device);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, device);
      return result;
   }

   *out = &device->vk;
   return VK_SUCCESS;
}

#ifdef HAVE_PAN_KMOD_KBASE
static VkResult
panvk_enumerate_kbase(struct vk_instance *vk_instance)
{
   return panvk_kbase_enumerate_physical_device(to_panvk_instance(vk_instance));
}
#endif

static void
panvk_destroy_physical_device(struct vk_physical_device *device)
{
   panvk_physical_device_finish((struct panvk_physical_device *)device);
   vk_free(&device->instance->alloc, device);
}

static void *
panvk_kmod_zalloc(const struct pan_kmod_allocator *allocator, size_t size,
                  bool transient)
{
   const VkAllocationCallbacks *vkalloc = allocator->priv;

   void *obj = vk_zalloc(vkalloc, size, 8,
                         transient ? VK_SYSTEM_ALLOCATION_SCOPE_COMMAND
                                   : VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);

   /* We force errno to -ENOMEM on host allocation failures so we can properly
    * report it back as VK_ERROR_OUT_OF_HOST_MEMORY. */
   if (!obj)
      errno = -ENOMEM;

   return obj;
}

static void
panvk_kmod_free(const struct pan_kmod_allocator *allocator, void *data)
{
   const VkAllocationCallbacks *vkalloc = allocator->priv;

   return vk_free(vkalloc, data);
}

static void
panvk_init_dri_options(struct panvk_instance *instance)
{
   panvk_parse_dri_options(&instance->drirc,
                           &(driConfigFileParseParams) {
                              .driverName = "panvk",
                              .applicationName = instance->vk.app_info.app_name,
                              .applicationVersion = instance->vk.app_info.app_version,
                              .engineName = instance->vk.app_info.engine_name,
                              .engineVersion = instance->vk.app_info.engine_version,
                           });
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkInstance *pInstance)
{
   struct panvk_instance *instance;
   VkResult result;

   assert(pCreateInfo->sType == VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);

   panvk_debug_init();
   pan_trace_init();

   const struct build_id_note *note =
      build_id_find_nhdr_for_addr(panvk_CreateInstance);
   if (!note) {
      return panvk_errorf(NULL, VK_ERROR_INITIALIZATION_FAILED,
                          "Failed to find build-id");
   }

   unsigned build_id_len = build_id_length(note);
   if (build_id_len < BUILD_ID_EXPECTED_HASH_LENGTH) {
      return panvk_errorf(NULL, VK_ERROR_INITIALIZATION_FAILED,
                          "build-id too short.  It needs to be a SHA");
   }

   pAllocator = pAllocator ?: vk_default_allocator();
   instance = vk_zalloc(pAllocator, sizeof(*instance), 8,
                        VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!instance)
      return panvk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_instance_dispatch_table dispatch_table;

   vk_instance_dispatch_table_from_entrypoints(
      &dispatch_table, &panvk_instance_entrypoints, true);
   vk_instance_dispatch_table_from_entrypoints(
      &dispatch_table, &wsi_instance_entrypoints, false);
   const struct vk_instance_extension_table *extensions = &panvk_instance_extensions;
#ifdef HAVE_PAN_KMOD_KBASE
   instance->kbase.selection = panvk_kbase_select_device(
      os_get_option("PANVK_KBASE_DEVICE"),
      os_get_option("PAN_KMOD_RESTRICT_TO_BACKENDS"), instance->kbase.path);
   if (instance->kbase.selection == PANVK_KBASE_SELECTION_INVALID) {
      vk_free(pAllocator, instance);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   if (instance->kbase.selection == PANVK_KBASE_SELECTION_EXPLICIT)
      extensions = panvk_kbase_instance_extension_table();
#endif
   result = vk_instance_init(&instance->vk, extensions,
                             &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free(pAllocator, instance);
      return panvk_error(NULL, result);
   }

   panvk_init_dri_options(instance);

   instance->kmod.allocator = (struct pan_kmod_allocator){
      .zalloc = panvk_kmod_zalloc,
      .free = panvk_kmod_free,
      .priv = &instance->vk.alloc,
   };

   instance->vk.physical_devices.try_create_for_drm =
      panvk_physical_device_try_create;
#ifdef HAVE_PAN_KMOD_KBASE
   if (instance->kbase.selection == PANVK_KBASE_SELECTION_EXPLICIT) {
      instance->vk.physical_devices.try_create_for_drm = NULL;
      instance->vk.physical_devices.enumerate = panvk_enumerate_kbase;
   }
#endif
   instance->vk.physical_devices.destroy = panvk_destroy_physical_device;

   if (PANVK_DEBUG(STARTUP))
      mesa_logi("Created an instance");

   VG(VALGRIND_CREATE_MEMPOOL(instance, 0, false));

   STATIC_ASSERT(sizeof(instance->driver_build_sha) == BLAKE3_KEY_LEN);
   copy_build_id_to_sha1(instance->driver_build_sha, note);

   *pInstance = panvk_instance_to_handle(instance);

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
panvk_DestroyInstance(VkInstance _instance,
                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_instance, instance, _instance);

   if (!instance)
      return;

   driDestroyOptionCache(&instance->drirc.options);
   driDestroyOptionInfo(&instance->drirc.available_options);

   vk_instance_finish(&instance->vk);
   vk_free(&instance->vk.alloc, instance);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_EnumerateInstanceLayerProperties(uint32_t *pPropertyCount,
                                       VkLayerProperties *pProperties)
{
   *pPropertyCount = 0;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_EnumerateInstanceExtensionProperties(const char *pLayerName,
                                           uint32_t *pPropertyCount,
                                           VkExtensionProperties *pProperties)
{
   if (pLayerName)
      return panvk_error(NULL, VK_ERROR_LAYER_NOT_PRESENT);

#ifdef HAVE_PAN_KMOD_KBASE
   if (os_get_option("PANVK_KBASE_DEVICE")) {
      return vk_enumerate_instance_extension_properties(
         panvk_kbase_instance_extension_table(), pPropertyCount, pProperties);
   }
#endif
   return vk_enumerate_instance_extension_properties(
      &panvk_instance_extensions, pPropertyCount, pProperties);
}

PFN_vkVoidFunction
panvk_GetInstanceProcAddr(VkInstance _instance, const char *pName)
{
   VK_FROM_HANDLE(panvk_instance, instance, _instance);
   return vk_instance_get_proc_addr(instance ? &instance->vk : NULL,
                                    &panvk_instance_entrypoints, pName);
}

/* The loader wants us to expose a second GetInstanceProcAddr function
 * to work around certain LD_PRELOAD issues seen in apps.
 */
PUBLIC
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
   return panvk_GetInstanceProcAddr(instance, pName);
}
