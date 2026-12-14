/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
 *
 * Derived from tu_image.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "drm-uapi/panthor_drm.h"
#if defined(HAVE_PAN_KMOD_KBASE)
#include "drm-uapi/mali_kbase_ioctl.h"
#include "kmod/kbase_csf.h"
#include "kmod/kbase_kmod.h"
#include "panvk_kbase_device.h"
#include "panvk_kbase_sync.h"
#include "panvk_kbase_timeline.h"
#include <sys/ioctl.h>
#endif
#include "vk_cmd_enqueue_entrypoints.h"
#include "vk_common_entrypoints.h"
#include "vk_drm_syncobj.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_acceleration_structure.h"
#include "panvk_cmd_buffer.h"
#include <stdlib.h>

#include "panvk_device.h"
#include "panvk_cmd_draw.h"
#include "panvk_entrypoints.h"
#include "panvk_instance.h"
#include "panvk_macros.h"
#include "panvk_perf_knobs.h"
#include "panvk_physical_device.h"
#include "panvk_precomp_cache.h"
#include "panvk_priv_bo.h"
#include "panvk_queue.h"
#include "panvk_utrace.h"
#include "panvk_utrace_perfetto.h"

#include "genxml/decode.h"
#include "genxml/gen_macros.h"

#include "kmod/pan_kmod.h"
#include "util/os_file.h"
#include "util/u_printf.h"
#include "pan_props.h"
#include "pan_samples.h"
#include "poly/geometry.h"

static void *
panvk_kmod_zalloc(const struct pan_kmod_allocator *allocator, size_t size,
                  bool transient)
{
   const VkAllocationCallbacks *vkalloc = allocator->priv;

   void *obj = vk_zalloc(vkalloc, size, 8,
                         transient ? VK_SYSTEM_ALLOCATION_SCOPE_COMMAND
                                   : VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);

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
panvk_device_init_mempools(struct panvk_device *dev)
{
   struct panvk_pool_properties rw_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 128 * 1024,
      .label = "Device RW cached memory pool",
      .owns_bos = false,
      .needs_locking = true,
      .prealloc = false,
   };

   panvk_pool_init(&dev->mempools.rw, dev, NULL, NULL, &rw_pool_props);

   struct panvk_pool_properties rw_nc_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_GPU_UNCACHED),
      .slab_size = 128 * 1024,
      .label = "Device RW uncached memory pool",
      .owns_bos = false,
      .needs_locking = true,
      .prealloc = false,
   };

   panvk_pool_init(&dev->mempools.rw_nc, dev, NULL, NULL, &rw_nc_pool_props);

   struct panvk_pool_properties exec_pool_props = {
      .create_flags = panvk_device_adjust_bo_flags(
         dev, PAN_KMOD_BO_FLAG_EXECUTABLE | PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 256 * 1024,
      .label = "Device executable memory pool (shaders)",
      .owns_bos = false,
      .needs_locking = true,
      .prealloc = false,
   };

   panvk_pool_init(&dev->mempools.exec, dev, NULL, NULL, &exec_pool_props);

   dev->slab_cache_enabled = PAN_ARCH >= 10 && PANVK_PERF(CMD_SLAB_CACHE);
   const uint64_t slab_cache_window_ns =
      CLAMP(debug_get_num_option("PANVK_CMD_SLAB_CACHE_MS", 2000), 100,
            600000) *
      1000000ull;
   for (unsigned i = 0; i < PANVK_SLAB_CACHE_COUNT; i++)
      panvk_slab_cache_init(&dev->slab_cache[i], slab_cache_window_ns);
   simple_mtx_init(&dev->dummy_sampler.lock, mtx_plain);
}

static void
panvk_device_cleanup_mempools(struct panvk_device *dev)
{
   panvk_pool_free_mem(&dev->dummy_sampler.mem);
   simple_mtx_destroy(&dev->dummy_sampler.lock);
   for (unsigned i = 0; i < PANVK_SLAB_CACHE_COUNT; i++)
      panvk_slab_cache_finish(&dev->slab_cache[i]);
   panvk_pool_cleanup(&dev->mempools.rw);
   panvk_pool_cleanup(&dev->mempools.rw_nc);
   panvk_pool_cleanup(&dev->mempools.exec);
}

uint64_t
panvk_per_arch(device_get_dummy_sampler_addr_slow)(struct panvk_device *dev)
{
   uint64_t addr = p_atomic_read(&dev->dummy_sampler.dev_addr);
   if (addr)
      return addr;

#if PAN_ARCH >= 10
   simple_mtx_lock(&dev->dummy_sampler.lock);
   addr = p_atomic_read(&dev->dummy_sampler.dev_addr);
   if (!addr) {
      struct panvk_pool_alloc_info dummy_sampler_alloc = {
         .size = PANVK_DESCRIPTOR_SIZE,
         .alignment = PANVK_DESCRIPTOR_SIZE,
      };
      struct panvk_priv_mem mem =
         panvk_pool_alloc_mem(&dev->mempools.rw, dummy_sampler_alloc);
      if (panvk_priv_mem_check_alloc(mem)) {
         panvk_priv_mem_write_desc(mem, 0, SAMPLER, cfg) {
            cfg.clamp_integer_array_indices = false;
         }
         dev->dummy_sampler.mem = mem;
         addr = panvk_priv_mem_dev_addr(mem);
         p_atomic_set(&dev->dummy_sampler.dev_addr, addr);
      }
   }
   simple_mtx_unlock(&dev->dummy_sampler.lock);
#endif
   return addr;
}

/* On JM, this is called during device initialization. On CSF, panthor doesn't
 * support alloc-on-fault, so we initialize the heap the first time it is used
 * in a command buffer to avoid wasting memory on the heap buffer on
 * applications that don't use it */
static VkResult
panvk_device_init_poly_heap_inner(struct panvk_device *dev)
{
#if PAN_ARCH >= 10
   uint32_t flags = PAN_KMOD_BO_FLAG_NO_MMAP;
#else
   uint32_t flags = PAN_KMOD_BO_FLAG_NO_MMAP | PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT;
#endif

   VkResult result = panvk_priv_bo_create(
      dev, PANVK_POLY_HEAP_SIZE, flags, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
      &dev->poly_heap.buffer);
   if (result != VK_SUCCESS) {
      return result;
   }

   struct panvk_pool_alloc_info alloc_info = {
      .size = sizeof(struct poly_heap),
      .alignment = 8,
   };
   dev->poly_heap.state = panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
   if (!panvk_priv_mem_check_alloc(dev->poly_heap.state)) {
      result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      panvk_priv_bo_unref(dev->poly_heap.buffer);
      dev->poly_heap.buffer = NULL;
      return result;
   }

   struct poly_heap *state_cpu = panvk_priv_mem_host_addr(dev->poly_heap.state);
   state_cpu->base = dev->poly_heap.buffer->addr.dev;
   state_cpu->bottom = 0;
   state_cpu->size = PANVK_POLY_HEAP_SIZE;
   panvk_priv_mem_flush(dev->poly_heap.state, 0, sizeof(struct poly_heap));

   return VK_SUCCESS;
}

VkResult
panvk_per_arch(device_init_poly_heap)(struct panvk_device *dev)
{
#if PAN_ARCH >= 10
   /* On CSF, we only try to initialize poly_heap the first time it is used
    * during command buffer recording. We can't use util_once_flag for this,
    * because it has no mechanism to handle failed initialization. So instead
    * we have to hand-roll something similar with a mutex and an atomic
    * flag. */
   if (unlikely(!p_atomic_read(&dev->poly_heap.initialized))) {
      simple_mtx_lock(&dev->poly_heap.init_lock);

      /* poly_heap was initialized successfully by another thread while we
       * waited to acquire the lock */
      if (p_atomic_read(&dev->poly_heap.initialized)) {
         simple_mtx_unlock(&dev->poly_heap.init_lock);
         return VK_SUCCESS;
      }

      VkResult result = panvk_device_init_poly_heap_inner(dev);
      /* Only set the flag if initialization was successful. If not, we want
       * to be able to try again */
      if (result == VK_SUCCESS)
         p_atomic_set(&dev->poly_heap.initialized, true);

      simple_mtx_unlock(&dev->poly_heap.init_lock);

      return result;
   }
   return VK_SUCCESS;
#else
   /* On JM, we only expect to call this function once, at device creation, so
    * there is no need for synchronization */
   assert(!dev->poly_heap.initialized);
   VkResult result = panvk_device_init_poly_heap_inner(dev);
   dev->poly_heap.initialized = true;
   return result;
#endif
}

static VkResult
panvk_meta_cmd_bind_map_buffer(struct vk_command_buffer *cmd,
                               struct vk_meta_device *meta, VkBuffer buf,
                               void **map_out)
{
   VK_FROM_HANDLE(panvk_buffer, buffer, buf);
   struct panvk_cmd_buffer *cmdbuf =
      container_of(cmd, struct panvk_cmd_buffer, vk);
   struct pan_ptr mem =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, buffer->vk.size, 64);

   if (!mem.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   assert(buffer->vk.device_address == 0);
   buffer->vk.device_address = mem.gpu;
   *map_out = mem.cpu;
   return VK_SUCCESS;
}

static VkResult
panvk_meta_init(struct panvk_device *device)
{
   const struct vk_physical_device *pdev = device->vk.physical;

   VkResult result = vk_meta_device_init(&device->vk, &device->meta);
   if (result != VK_SUCCESS)
      return result;

   device->meta.use_stencil_export = true;
   device->meta.use_rect_list_pipeline = true;
   device->meta.max_bind_map_buffer_size_B = 64 * 1024;
   device->meta.cmd_bind_map_buffer = panvk_meta_cmd_bind_map_buffer;
#if PAN_ARCH >= 10
   device->meta.cmd_draw_rects = panvk_per_arch(cmd_draw_rects);
   device->meta.cmd_draw_volume = panvk_per_arch(cmd_draw_volume);
#endif

   /* Assume a maximum of 1024 bytes per worgroup and choose the workgroup size
    * accordingly. */
   for (uint32_t i = 0;
        i < ARRAY_SIZE(device->meta.buffer_access.optimal_wg_size); i++) {
      device->meta.buffer_access.optimal_wg_size[i] =
         MIN2(1024 >> i, pdev->properties.maxComputeWorkGroupSize[0]);
   }

   return VK_SUCCESS;
}

static void
panvk_meta_cleanup(struct panvk_device *device)
{
   vk_meta_device_finish(&device->vk, &device->meta);
}

static VkResult
panvk_precomp_init(struct panvk_device *device)
{
   device->precomp_cache = panvk_per_arch(precomp_cache_init)(device);

   if (device->precomp_cache == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   return VK_SUCCESS;
}

static void
panvk_precomp_cleanup(struct panvk_device *device)
{
   panvk_per_arch(precomp_cache_cleanup)(device->precomp_cache);
}

/* Always reserve the lower 32MB. */
#define PANVK_VA_RESERVE_BOTTOM 0x2000000ull

static enum pan_kmod_group_allow_priority_flags
global_priority_to_group_allow_priority_flag(
   VkQueueGlobalPriorityKHR priority)
{
   switch (priority) {
   case VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR:
      return PAN_KMOD_GROUP_ALLOW_PRIORITY_LOW;
   case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR:
      return PAN_KMOD_GROUP_ALLOW_PRIORITY_MEDIUM;
   case VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR:
      return PAN_KMOD_GROUP_ALLOW_PRIORITY_HIGH;
   case VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR:
      return PAN_KMOD_GROUP_ALLOW_PRIORITY_REALTIME;
   default:
      UNREACHABLE("Invalid global priority");
   }
}

static VkResult
check_global_priority(const struct panvk_physical_device *phys_dev,
                      const VkDeviceQueueCreateInfo *create_info)
{
   const unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);
   const VkDeviceQueueGlobalPriorityCreateInfoKHR *priority_info =
      vk_find_struct_const(create_info->pNext,
                           DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR);
   const VkQueueGlobalPriorityKHR priority =
      priority_info ? priority_info->globalPriority
                    : VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;

   if (panvk_physical_device_uses_kbase(phys_dev)) {
      const bool queue_count_valid = create_info->queueCount == 1 ||
         (create_info->queueCount == 2 &&
          panvk_kbase_timeline_experiment_enabled());
      enum pan_kmod_group_allow_priority_flags requested_prio =
         global_priority_to_group_allow_priority_flag(priority);
      enum pan_kmod_group_allow_priority_flags allowed_prio_mask =
         phys_dev->kmod.dev->props.allowed_group_priorities_mask;
      return create_info->queueFamilyIndex == PANVK_QUEUE_FAMILY_GPU &&
                   queue_count_valid &&
                   (requested_prio & allowed_prio_mask) != 0
                ? VK_SUCCESS : VK_ERROR_NOT_PERMITTED_KHR;
   }

   switch (create_info->queueFamilyIndex) {
   case PANVK_QUEUE_FAMILY_GPU: {
      enum pan_kmod_group_allow_priority_flags requested_prio =
         global_priority_to_group_allow_priority_flag(priority);
      enum pan_kmod_group_allow_priority_flags allowed_prio_mask =
         phys_dev->kmod.dev->props.allowed_group_priorities_mask;

      /* Non-medium priority context is not hooked-up in the JM backend, even
       * though the panfrost kmod advertize it. Manually filter non-medium
       * priority for now.
       */
      if (arch < 10)
         allowed_prio_mask &= PAN_KMOD_GROUP_ALLOW_PRIORITY_MEDIUM;

      if (requested_prio & allowed_prio_mask)
         return VK_SUCCESS;

      return VK_ERROR_NOT_PERMITTED_KHR;
   }

   case PANVK_QUEUE_FAMILY_BIND: {
      if (priority == VK_QUEUE_GLOBAL_PRIORITY_MEDIUM)
         return VK_SUCCESS;

      return VK_ERROR_NOT_PERMITTED_KHR;
   }

   default:
      UNREACHABLE("Unknown queue family");
   }
}

static VkResult
panvk_queue_check_status(struct vk_queue *queue)
{
   switch (queue->queue_family_index) {
   case PANVK_QUEUE_FAMILY_GPU:
      return panvk_per_arch(gpu_queue_check_status)(queue);
   case PANVK_QUEUE_FAMILY_BIND:
      return panvk_bind_queue_check_status(queue);
   default:
      UNREACHABLE("Unknown queue family");
   }
}

static VkResult
panvk_device_check_status(struct vk_device *vk_dev)
{
   struct panvk_device *dev = to_panvk_device(vk_dev);
   VkResult result = panvk_common_check_status(dev);

   vk_foreach_queue(queue, vk_dev) {
      if (panvk_queue_check_status(queue) != VK_SUCCESS)
         result = VK_ERROR_DEVICE_LOST;
   }

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(dev) &&
       kbase_csf_context_status_fast(dev->kbase.ctx) != 0) {
      vk_device_set_lost(&dev->vk, "kbase context is not usable");
      result = VK_ERROR_DEVICE_LOST;
   }
#endif

   if (!panvk_device_uses_kbase(dev) &&
       pan_kmod_vm_query_state(dev->kmod.vm) != PAN_KMOD_VM_USABLE) {
      vk_device_set_lost(&dev->vk, "vm state: not usable");
      result = VK_ERROR_DEVICE_LOST;
   }

   return result;
}

static VkResult
panvk_device_get_timestamp(struct vk_device *vk_dev, uint64_t *timestamp)
{
#ifdef HAVE_PAN_KMOD_KBASE
   struct panvk_device *dev = to_panvk_device(vk_dev);
   if (panvk_device_uses_kbase(dev)) {
      union kbase_ioctl_get_cpu_gpu_timeinfo ti = {
         .in.request_flags = BASE_TIMEINFO_TIMESTAMP_FLAG,
      };
      if (ioctl(dev->kmod.dev->fd, KBASE_IOCTL_GET_CPU_GPU_TIMEINFO, &ti) != 0)
         return VK_ERROR_DEVICE_LOST;
      *timestamp = ti.out.timestamp;
      return VK_SUCCESS;
   }
#endif
   struct panvk_physical_device *pdev =
      to_panvk_physical_device(vk_dev->physical);

   *timestamp = pan_kmod_query_timestamp(pdev->kmod.dev);

   return VK_SUCCESS;
}

static VkResult
panvk_queue_create(struct panvk_device *dev,
                   const VkDeviceQueueCreateInfo *create_info,
                   uint32_t queue_idx,
                   struct vk_queue **out_queue)
{
   switch (create_info->queueFamilyIndex) {
   case PANVK_QUEUE_FAMILY_GPU:
      return panvk_per_arch(create_gpu_queue)(
         dev, create_info, queue_idx, out_queue);
   case PANVK_QUEUE_FAMILY_BIND:
      return panvk_create_bind_queue(dev, create_info, queue_idx, out_queue);
   default:
      return panvk_error(dev, VK_ERROR_INITIALIZATION_FAILED);
   }
}

static void
panvk_queue_destroy(struct vk_queue *queue)
{
   switch (queue->queue_family_index) {
   case PANVK_QUEUE_FAMILY_GPU:
      panvk_per_arch(destroy_gpu_queue)(queue);
      break;
   case PANVK_QUEUE_FAMILY_BIND:
      panvk_destroy_bind_queue(queue);
      break;
   default:
      UNREACHABLE("Unknown queue family");
   }
}

static void
init_va_heap(struct panvk_va_heap *heap, uint64_t start, uint64_t end)
{
   heap->start = start;
   heap->end = MAX2(end, start);
   util_vma_heap_init(&heap->heap, start, heap->end - heap->start);
}

static void
init_va_heaps(struct panvk_device *device, uint64_t user_va_start, uint64_t user_va_end)
{
   /* capture/replay requires a separate AS for fixed allocations. */
   init_va_heap(&device->as.heaps[PANVK_FIXED_VA_HEAP],
                device->vk.enabled_features.bufferDeviceAddressCaptureReplay
                   ? user_va_end / 2
                   : user_va_end,
                user_va_end);

   /* Non-executable heap starts at a 4G offset, and ends where the fixed heap
    * starts. If the fixed heap stars below the 4G boundary, then this heap
    * is empty. */
   init_va_heap(&device->as.heaps[PANVK_NO_EXEC_VA_HEAP], 1ull << 32,
                device->as.heaps[PANVK_FIXED_VA_HEAP].start);

   /* And Finally, we have the executable heap, which covers at most the
    * first 4G of the VA space. This is where we'll map all our executable
    * buffers, but non-executable buffers can also live here if there's no
    * space in the no-exec heap. */
   init_va_heap(&device->as.heaps[PANVK_EXEC_VA_HEAP], user_va_start,
                MIN3(user_va_end, device->as.heaps[PANVK_NO_EXEC_VA_HEAP].start,
                     device->as.heaps[PANVK_FIXED_VA_HEAP].start));
}

static void
cleanup_va_heaps(struct panvk_device *device)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(device->as.heaps); i++)
      util_vma_heap_finish(&device->as.heaps[i].heap);
}

VkResult
panvk_per_arch(create_device)(struct panvk_physical_device *physical_device,
                              const VkDeviceCreateInfo *pCreateInfo,
                              const VkAllocationCallbacks *pAllocator,
                              VkDevice *pDevice)
{
   struct panvk_instance *instance =
      to_panvk_instance(physical_device->vk.instance);
   VkResult result;
   struct panvk_device *device;

   device = vk_zalloc2(&instance->vk.alloc, pAllocator, sizeof(*device), 8,
                       VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device)
      return panvk_error(physical_device, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_device_dispatch_table dispatch_table;



   if (PAN_ARCH <= 9) {
      /* For secondary command buffer support, overwrite any command entrypoints
       * in the main device-level dispatch table with
       * vk_cmd_enqueue_unless_primary_Cmd*.
       */
      vk_device_dispatch_table_from_entrypoints(
         &dispatch_table, &vk_cmd_enqueue_unless_primary_device_entrypoints, true);

      /* Populate our primary cmd_dispatch table. */
      vk_device_dispatch_table_from_entrypoints(
         &device->cmd_dispatch, &panvk_per_arch(device_entrypoints), true);
      vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                                &panvk_device_entrypoints,
                                                false);
      vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
		                                &vk_common_device_entrypoints,
                                                false);
   }

   vk_device_dispatch_table_from_entrypoints(
      &dispatch_table, &panvk_per_arch(device_entrypoints), PAN_ARCH > 9);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &panvk_device_entrypoints, false);
   /* Swapchain entry points are only registered when WSI is actually set up;
    * for kbase that means the software presentation path. */
   if (!panvk_physical_device_uses_kbase(physical_device) ||
       getenv("PANVK_KBASE_WSI_SW") != NULL ||
       getenv("PANVK_KBASE_WSI_NATIVE") != NULL)
      vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                                &wsi_device_entrypoints, false);
#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_physical_device_uses_kbase(physical_device))
      dispatch_table.CreateSemaphore = panvk_CreateSemaphore;
#endif

   result = vk_device_init(&device->vk, &physical_device->vk, &dispatch_table,
                           pCreateInfo, pAllocator);
   if (result != VK_SUCCESS)
      goto err_free_dev;

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_physical_device_uses_kbase(physical_device)) {
      simple_mtx_init(&device->kbase.event_lock, mtx_plain);
      list_inithead(&device->kbase.event_queues);
      device->kbase.event_scheduler_initialized = true;
   }
   if (panvk_physical_device_uses_kbase(physical_device) &&
       device->vk.enabled_features.timelineSemaphore) {
      device->vk.dispatch_table.GetSemaphoreCounterValue =
         vk_common_GetSemaphoreCounterValue;
      device->vk.dispatch_table.GetSemaphoreCounterValueKHR =
         (PFN_vkGetSemaphoreCounterValueKHR)vk_common_GetSemaphoreCounterValue;
      device->vk.dispatch_table.WaitSemaphores = vk_common_WaitSemaphores;
      device->vk.dispatch_table.WaitSemaphoresKHR =
         (PFN_vkWaitSemaphoresKHR)vk_common_WaitSemaphores;
      device->vk.dispatch_table.SignalSemaphore = vk_common_SignalSemaphore;
      device->vk.dispatch_table.SignalSemaphoreKHR =
         (PFN_vkSignalSemaphoreKHR)vk_common_SignalSemaphore;
   }
   /* QueueSubmit2 is translated by the Vulkan runtime to the same submit
    * hook used by QueueSubmit.  The generated PanVK entrypoint remains a
    * weak stub; install the common implementation only after vk_device_init
    * has validated that the sync2 feature was explicitly enabled. */
   if (panvk_physical_device_uses_kbase(physical_device) &&
       device->vk.enabled_features.synchronization2) {
      device->vk.dispatch_table.QueueSubmit2 = vk_common_QueueSubmit2;
      device->vk.dispatch_table.QueueSubmit2KHR =
         (PFN_vkQueueSubmit2KHR)vk_common_QueueSubmit2;
      device->cmd_dispatch.CmdPipelineBarrier2KHR =
         (PFN_vkCmdPipelineBarrier2KHR)device->cmd_dispatch.CmdPipelineBarrier2;
   }
   if (panvk_physical_device_uses_kbase(physical_device) &&
       device->vk.enabled_features.dynamicRendering) {
      device->cmd_dispatch.CmdBeginRenderingKHR =
         (PFN_vkCmdBeginRenderingKHR)device->cmd_dispatch.CmdBeginRendering;
      device->cmd_dispatch.CmdEndRenderingKHR =
         (PFN_vkCmdEndRenderingKHR)device->cmd_dispatch.CmdEndRendering;
      device->cmd_dispatch.CmdEndRendering2EXT =
         (PFN_vkCmdEndRendering2EXT)device->cmd_dispatch.CmdEndRendering2KHR;
   }
#endif

   /* Must be done after vk_device_init() because this function memset(0) the
    * whole struct.
    */
   device->vk.command_dispatch_table = &device->cmd_dispatch;
   device->vk.command_buffer_ops = &panvk_per_arch(cmd_buffer_ops);
   device->vk.shader_ops = &panvk_per_arch(device_shader_ops);
   device->vk.check_status = panvk_device_check_status;
   device->vk.get_timestamp = panvk_device_get_timestamp;
   device->vk.copy_sync_payloads = vk_drm_syncobj_copy_payloads;
#ifdef HAVE_PAN_KMOD_KBASE
   if (physical_device->kmod.dev->ops == &kbase_kmod_ops)
      device->vk.copy_sync_payloads = NULL;
#endif

   device->kmod.allocator = (struct pan_kmod_allocator){
      .zalloc = panvk_kmod_zalloc,
      .free = panvk_kmod_free,
      .priv = &device->vk.alloc,
   };
#ifdef HAVE_PAN_KMOD_KBASE
   if (physical_device->kmod.dev->ops == &kbase_kmod_ops) {
      if (PAN_ARCH < 10 || PANVK_DEBUG(TRACE) || PANVK_DEBUG(DUMP)) {
         result = panvk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);
         goto err_finish_dev;
      }

      device->kmod.dev = kbase_kmod_dev_reopen(
         physical_device->kmod.dev, physical_device->kmod.dev->flags,
         &device->kmod.allocator);
      if (!device->kmod.dev) {
         result = panvk_error(device, VK_ERROR_INITIALIZATION_FAILED);
         goto err_finish_dev;
      }

      if (!kbase_kmod_supports_panvk(device->kmod.dev)) {
         result = panvk_error(device, VK_ERROR_INCOMPATIBLE_DRIVER);
         goto err_destroy_kdev;
      }

      device->kbase.ctx = kbase_csf_context_create(device->kmod.dev);
      if (!device->kbase.ctx) {
         result = panvk_error(device, VK_ERROR_INITIALIZATION_FAILED);
         goto err_destroy_kdev;
      }

      if (kbase_csf_context_get_csif(device->kbase.ctx,
                                    &device->kbase.csif_info) != 0) {
         result = panvk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);
         goto err_destroy_kdev;
      }

      device->kmod.dev = kbase_csf_context_dev(device->kbase.ctx);
      device->kmod.vm = kbase_csf_context_vm(device->kbase.ctx);
      if (!device->kmod.dev || !device->kmod.vm) {
         result = panvk_error(device, VK_ERROR_INITIALIZATION_FAILED);
         goto err_destroy_kdev;
      }
      if (kbase_kmod_jit_init(device->kmod.dev, 1ull << 25, 1ull << 25, 255)) {
         result = panvk_error(device, VK_ERROR_INITIALIZATION_FAILED);
         goto err_destroy_kdev;
      }
      device->kbase.tiler_heap_ops = panvk_kbase_tiler_heap_ops_enabled();
      device->kbase.tiler_heap_ops_no_frag =
         panvk_kbase_tiler_heap_ops_no_frag_enabled();
      device->kbase.tiler_heap_ops_no_vt_end =
         panvk_kbase_tiler_heap_ops_no_vt_end_enabled();
      device->kbase.heap_vt_start_lead =
         panvk_kbase_heap_vt_start_lead_enabled();
      device->kbase.heap_vt_end_sync = panvk_kbase_heap_vt_end_sync_enabled();
      device->kbase.heap_vt_start_prepaid = 0;
   } else
#endif
   {
      int fd = os_dupfd_cloexec(physical_device->kmod.dev->fd);
      if (fd < 0) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto err_finish_dev;
      }
      device->kmod.dev = pan_kmod_dev_create(
         fd, physical_device->kmod.dev->flags | PAN_KMOD_DEV_FLAG_OWNS_FD,
         &device->kmod.allocator);
      if (!device->kmod.dev)
         close(fd);
   }

   if (!device->kmod.dev) {
      result = panvk_errorf(instance, VK_ERROR_OUT_OF_HOST_MEMORY,
                            "cannot create device");
      goto err_finish_dev;
   }

#if PAN_ARCH >= 10
   if (panvk_device_uses_kbase(device) && PANVK_DEBUG(TRACE)) {
      result = panvk_error(device, VK_ERROR_FEATURE_NOT_PRESENT);
      goto err_destroy_kdev;
   }
#endif

   if (PANVK_DEBUG(TRACE) || PANVK_DEBUG(SYNC) || PANVK_DEBUG(DUMP)) {
      device->debug.decode_ctx = pandecode_create_context(false);
      pandecode_set_disassemble(device->debug.decode_ctx, pan_disassemble);
   }

   /* 48bit address space clamped by the physical device limits, with the lower
    * 32MB reserved. */
   uint64_t user_va_start = pan_clamp_to_usable_va_range(
      device->kmod.dev, PANVK_VA_RESERVE_BOTTOM);
   uint64_t user_va_end = physical_device->memory.max_supported_va;
   uint32_t vm_flags = PAN_ARCH < 10 ? PAN_KMOD_VM_FLAG_AUTO_VA : 0;

   if (!panvk_device_uses_kbase(device)) {
      device->kmod.vm =
         pan_kmod_vm_create(device->kmod.dev, vm_flags,
                            user_va_start, user_va_end - user_va_start);

      if (!device->kmod.vm) {
         result = panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
         goto err_destroy_kdev;
      }
   }

   init_va_heaps(device, user_va_start, user_va_end);

#if PAN_ARCH >= 10
   const struct drm_panthor_csif_info *csif_info =
      panvk_get_csif_props(device);

   assert(csif_info->scoreboard_slot_count <= 16);
   device->csf.sb.count = csif_info->scoreboard_slot_count;
   device->csf.sb.all_mask = (uint16_t)BITFIELD_MASK(csif_info->scoreboard_slot_count);

   assert(device->csf.sb.count > PANVK_SB_ITER_START);
   device->csf.sb.iter_count = device->csf.sb.count - PANVK_SB_ITER_START;

#if PAN_ARCH == 10
   device->csf.sb.iter_count =
      MIN2(device->csf.sb.iter_count, PANVK_SB_ITER_COUNT);
#endif

   device->csf.sb.all_iters_mask =
      BITFIELD_RANGE(PANVK_SB_ITER_START, device->csf.sb.iter_count);
#endif

   simple_mtx_init(&device->as.lock, mtx_plain);

   panvk_device_init_mempools(device);

#if PAN_ARCH >= 10
   /* The only reason this is a heap allocation is that PANVK_SUBQUEUE_COUNT
    * isn't available in the header */
   device->dump_region_size =
      vk_zalloc(&device->vk.alloc, PANVK_SUBQUEUE_COUNT * sizeof(uint32_t),
                alignof(uint32_t), VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device->dump_region_size) {
      result = panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto err_free_priv_bos;
   }
#endif

#if PAN_ARCH <= 9
   result = panvk_priv_bo_create(
      device, 128 * 1024 * 1024,
      PAN_KMOD_BO_FLAG_NO_MMAP | PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT,
      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &device->tiler_heap);
   if (result != VK_SUCCESS)
      goto err_free_priv_bos;
#endif

   result = panvk_priv_bo_create(
      device, pan_sample_positions_buffer_size(),
      panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP),
      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &device->sample_positions);
   if (result != VK_SUCCESS)
      goto err_free_priv_bos;

   pan_upload_sample_positions(device->sample_positions->addr.host);
   panvk_priv_bo_flush(device->sample_positions, 0,
                       pan_sample_positions_buffer_size());

#if PAN_ARCH >= 10
   simple_mtx_init(&device->poly_heap.init_lock, mtx_plain);
   simple_mtx_init(&device->xfb.lock, mtx_plain);
   simple_mtx_init(&device->poly.lock, mtx_plain);
   simple_mtx_init(&device->depth_bounds.lock, mtx_plain);
   simple_mtx_init(&device->gs.lock, mtx_plain);
#else
   result = panvk_per_arch(device_init_poly_heap)(device);
   if (result != VK_SUCCESS)
      goto err_free_priv_bos;
#endif

#if PAN_ARCH >= 10
   if (!panvk_device_uses_kbase(device)) {
      result = panvk_per_arch(init_tiler_oom)(device);
      if (result != VK_SUCCESS)
         goto err_free_priv_bos;
   }
#endif

   result = panvk_priv_bo_create(device, PAN_PRINTF_BUFFER_SIZE, 0,
                                 VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
                                 &device->printf.bo);
   if (result != VK_SUCCESS)
      goto err_free_priv_bos;

   u_printf_init(&device->printf.ctx, device->printf.bo,
                 device->printf.bo->addr.host);

   device->drm_fd = device->kmod.dev->fd;
   device->vk.sync = pan_kmod_sync_clone(device->kmod.dev);
   if (!device->vk.sync) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto err_free_priv_bos;
   }

   result = panvk_precomp_init(device);
   if (result != VK_SUCCESS)
      goto err_free_priv_bos;

   struct vk_pipeline_cache_create_info cache_info = {
      .weak_ref = true,
   };
   device->vk.mem_cache = vk_pipeline_cache_create(&device->vk, &cache_info, NULL);
   if (device->vk.mem_cache == NULL) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto err_free_precomp;
   }

#if PAN_ARCH >= 10 && PAN_ARCH < 14
   result = panvk_per_arch(device_draw_context_init)(device);
   if (result != VK_SUCCESS)
      goto err_free_mem_cache;
#endif

   result = panvk_meta_init(device);
   if (result != VK_SUCCESS)
      goto err_free_draw_ctx;

#if PAN_ARCH >= 10 && defined(PANVK_HAS_RT)
   panvk_per_arch(device_init_accel_struct_state)(device);
#endif

   for (unsigned i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      const VkDeviceQueueCreateInfo *queue_create =
         &pCreateInfo->pQueueCreateInfos[i];

      result = check_global_priority(physical_device, queue_create);
      if (result != VK_SUCCESS)
         goto err_finish_queues;

      for (unsigned q = 0; q < queue_create->queueCount; q++) {
         struct vk_queue *queue;
         result = panvk_queue_create(device, queue_create, q, &queue);
         if (result != VK_SUCCESS)
            goto err_finish_queues;
      }
   }

   if (!panvk_device_uses_kbase(device)) {
      result = panvk_per_arch(utrace_context_init)(device);
      if (result != VK_SUCCESS)
         goto err_finish_queues;

#if PAN_ARCH >= 10
      panvk_utrace_perfetto_init(device, PANVK_SUBQUEUE_COUNT);
#else
      panvk_utrace_perfetto_init(device, 2);
#endif
   }

   *pDevice = panvk_device_to_handle(device);
   return VK_SUCCESS;

err_finish_queues:
   vk_foreach_queue_safe(queue, &device->vk)
      panvk_queue_destroy(queue);

#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.quarantined)
      return result;
#endif

   panvk_meta_cleanup(device);

err_free_draw_ctx:
#if PAN_ARCH >= 10 && PAN_ARCH < 14
   panvk_per_arch(device_draw_context_cleanup)(device);
err_free_mem_cache:
#endif
   vk_pipeline_cache_destroy(device->vk.mem_cache, NULL);
err_free_precomp:
   panvk_precomp_cleanup(device);
err_free_priv_bos:
   if (device->printf.bo)
      u_printf_destroy(&device->printf.ctx);
   panvk_priv_bo_unref(device->printf.bo);
   panvk_priv_bo_unref(device->tiler_oom.handlers_bo);
   panvk_priv_bo_unref(device->sample_positions);
   panvk_pool_free_mem(&device->poly_heap.state);
   panvk_priv_bo_unref(device->poly_heap.buffer);
#if PAN_ARCH >= 10
   if (device->xfb.prep_shader)
      vk_shader_destroy(&device->vk, device->xfb.prep_shader, NULL);
   if (device->xfb.byte_count_shader)
      vk_shader_destroy(&device->vk, device->xfb.byte_count_shader, NULL);
   simple_mtx_destroy(&device->xfb.lock);
   if (device->poly.tri_extract_shader)
      vk_shader_destroy(&device->vk, device->poly.tri_extract_shader, NULL);
   if (device->poly.cull_emit_shader)
      vk_shader_destroy(&device->vk, device->poly.cull_emit_shader, NULL);
   simple_mtx_destroy(&device->poly.lock);
   if (device->depth_bounds.null_fs)
      vk_shader_destroy(&device->vk, device->depth_bounds.null_fs, NULL);
   simple_mtx_destroy(&device->depth_bounds.lock);
   if (device->gs.prep_shader)
      vk_shader_destroy(&device->vk, device->gs.prep_shader, NULL);
   if (device->gs.compact_shader)
      vk_shader_destroy(&device->vk, device->gs.compact_shader, NULL);
   if (device->gs.xfb_prep_shader)
      vk_shader_destroy(&device->vk, device->gs.xfb_prep_shader, NULL);
   if (device->gs.xfb_copy_shader)
      vk_shader_destroy(&device->vk, device->gs.xfb_copy_shader, NULL);
   simple_mtx_destroy(&device->gs.lock);
   simple_mtx_destroy(&device->poly_heap.init_lock);
#endif
   panvk_priv_bo_unref(device->tiler_heap);
   panvk_device_cleanup_mempools(device);
   vk_free(&device->vk.alloc, device->dump_region_size);
   if (!panvk_device_uses_kbase(device))
      pan_kmod_vm_destroy(device->kmod.vm);
   cleanup_va_heaps(device);
   simple_mtx_destroy(&device->as.lock);

err_destroy_kdev:
#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.ctx) {
      kbase_csf_context_unref(device->kbase.ctx);
      device->kbase.ctx = NULL;
      device->kmod.dev = NULL;
      device->kmod.vm = NULL;
   } else {
      pan_kmod_dev_destroy(device->kmod.dev);
   }
#else
   pan_kmod_dev_destroy(device->kmod.dev);
#endif
   if (device->debug.decode_ctx)
      pandecode_destroy_context(device->debug.decode_ctx);

err_finish_dev:
#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.event_scheduler_initialized) {
      simple_mtx_destroy(&device->kbase.event_lock);
      device->kbase.event_scheduler_initialized = false;
   }
#endif
   vk_device_finish(&device->vk);

err_free_dev:
   vk_free(&device->vk.alloc, device);
   return result;
}

void
panvk_per_arch(destroy_device)(struct panvk_device *device,
                               const VkAllocationCallbacks *pAllocator)
{
   if (!device)
      return;

   if (!panvk_device_uses_kbase(device))
      panvk_per_arch(utrace_context_fini)(device);

   vk_foreach_queue_safe(queue, &device->vk)
      panvk_queue_destroy(queue);

#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.quarantined)
      return;

   /* Queues are destroyed above, so no command stream can still be polling a
    * recycled timeline payload. */
   panvk_kbase_timeline_device_finish(device);
#endif

   panvk_precomp_cleanup(device);
#if PAN_ARCH >= 10 && PAN_ARCH < 14
   panvk_per_arch(device_draw_context_cleanup)(device);
#endif
   panvk_meta_cleanup(device);
   vk_pipeline_cache_destroy(device->vk.mem_cache, NULL);
   pan_kmod_bo_put(device->sparse_mem.blackhole);
   u_printf_destroy(&device->printf.ctx);
   panvk_priv_bo_unref(device->printf.bo);
   panvk_priv_bo_unref(device->tiler_oom.handlers_bo);
   panvk_pool_free_mem(&device->poly_heap.state);
   panvk_priv_bo_unref(device->poly_heap.buffer);
#if PAN_ARCH >= 10
   if (device->xfb.prep_shader)
      vk_shader_destroy(&device->vk, device->xfb.prep_shader, NULL);
   if (device->xfb.byte_count_shader)
      vk_shader_destroy(&device->vk, device->xfb.byte_count_shader, NULL);
   simple_mtx_destroy(&device->xfb.lock);
   if (device->poly.tri_extract_shader)
      vk_shader_destroy(&device->vk, device->poly.tri_extract_shader, NULL);
   if (device->poly.cull_emit_shader)
      vk_shader_destroy(&device->vk, device->poly.cull_emit_shader, NULL);
   simple_mtx_destroy(&device->poly.lock);
   if (device->depth_bounds.null_fs)
      vk_shader_destroy(&device->vk, device->depth_bounds.null_fs, NULL);
   simple_mtx_destroy(&device->depth_bounds.lock);
   if (device->gs.prep_shader)
      vk_shader_destroy(&device->vk, device->gs.prep_shader, NULL);
   if (device->gs.compact_shader)
      vk_shader_destroy(&device->vk, device->gs.compact_shader, NULL);
   if (device->gs.xfb_prep_shader)
      vk_shader_destroy(&device->vk, device->gs.xfb_prep_shader, NULL);
   if (device->gs.xfb_copy_shader)
      vk_shader_destroy(&device->vk, device->gs.xfb_copy_shader, NULL);
   simple_mtx_destroy(&device->gs.lock);
   simple_mtx_destroy(&device->poly_heap.init_lock);
#endif
   panvk_priv_bo_unref(device->tiler_heap);
   panvk_priv_bo_unref(device->sample_positions);
   panvk_device_cleanup_mempools(device);
   vk_free(&device->vk.alloc, device->dump_region_size);
   if (!panvk_device_uses_kbase(device))
      pan_kmod_vm_destroy(device->kmod.vm);
   cleanup_va_heaps(device);
   simple_mtx_destroy(&device->as.lock);

   if (device->debug.decode_ctx)
      pandecode_destroy_context(device->debug.decode_ctx);

#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.ctx) {
      kbase_csf_context_unref(device->kbase.ctx);
      device->kbase.ctx = NULL;
      device->kmod.dev = NULL;
   } else {
      pan_kmod_dev_destroy(device->kmod.dev);
   }
#else
   pan_kmod_dev_destroy(device->kmod.dev);
#endif
#ifdef HAVE_PAN_KMOD_KBASE
   if (device->kbase.event_scheduler_initialized) {
      simple_mtx_destroy(&device->kbase.event_lock);
      device->kbase.event_scheduler_initialized = false;
   }
#endif
   vk_device_finish(&device->vk);
   vk_free(&device->vk.alloc, device);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(GetRenderAreaGranularity)(VkDevice device,
                                         VkRenderPass renderPass,
                                         VkExtent2D *pGranularity)
{
   *pGranularity = (VkExtent2D){32, 32};
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(GetRenderingAreaGranularityKHR)(
   VkDevice _device, const VkRenderingAreaInfoKHR *pRenderingAreaInfo,
   VkExtent2D *pGranularity)
{
   *pGranularity = (VkExtent2D){32, 32};
}
