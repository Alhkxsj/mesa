/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_DEVICE_H
#define PANVK_DEVICE_H

#include <stdint.h>

#include "vk_debug_utils.h"
#include "vk_device.h"
#include "vk_meta.h"

#include "panvk_blend.h"
#include "panvk_instance.h"
#include "panvk_macros.h"
#include "panvk_mempool.h"
#include "panvk_perf_knobs.h"
#include "panvk_physical_device.h"
#include "panvk_utrace_perfetto.h"

#include "kmod/pan_kmod.h"
#include "kmod/panthor_kmod.h"
#include "drm-uapi/panthor_drm.h"
#ifdef HAVE_PAN_KMOD_KBASE
#include "kmod/kbase_csf.h"
#include "kmod/kbase_kmod.h"
#include "util/cnd_monotonic.h"
#endif
#include "util/perf/u_trace.h"

#include "util/list.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"
#include "util/u_call_once.h"
#include "util/u_printf.h"
#include "util/vma.h"

/* 128 MiB */
#define PANVK_POLY_HEAP_SIZE (1 << 27)

struct panvk_precomp_cache;
struct panvk_device_draw_context;

enum panvk_queue_family {
   PANVK_QUEUE_FAMILY_GPU,
   PANVK_QUEUE_FAMILY_BIND,
   PANVK_QUEUE_FAMILY_COUNT,
};

enum panvk_va_heap_id {
   PANVK_INVALID_VA_HEAP = -1,
   PANVK_EXEC_VA_HEAP = 0,
   PANVK_NO_EXEC_VA_HEAP,
   PANVK_FIXED_VA_HEAP,
   PANVK_VA_HEAP_COUNT,
};

struct panvk_va_heap {
   struct util_vma_heap heap;
   uint64_t start;
   uint64_t end;
};

struct panvk_device {
   struct vk_device vk;

   struct {
      simple_mtx_t lock;
      struct panvk_va_heap heaps[PANVK_VA_HEAP_COUNT];
   } as;

   struct {
      struct pan_kmod_vm *vm;
      struct pan_kmod_dev *dev;
      struct pan_kmod_allocator allocator;
   } kmod;

#ifdef HAVE_PAN_KMOD_KBASE
   struct {
      struct kbase_csf_context *ctx;
      struct drm_panthor_csif_info csif_info;
      bool quarantined;
      bool tiler_heap_ops;
      bool tiler_heap_ops_no_frag;
      bool tiler_heap_ops_no_vt_end;
      bool heap_vt_start_lead;
      bool heap_vt_end_sync;
      bool dvs_enabled;
      bool dvs_disabled;
      uint8_t heap_vt_start_prepaid;

      /* Timeline payload BOs are recycled rather than unmapped.  A submitted
       * stream can still be polling a payload's device address after the
       * semaphore owning it is destroyed, so freeing the BO there would make
       * the GPU read unmapped memory.  Recycling also keeps a parked stale
       * wait from stalling the ring: the payload is set to UINT32_MAX before
       * it goes back to the pool, which satisfies any wait still on it. */
      util_once_flag timeline_payload_once;
      mtx_t timeline_payload_lock;
      struct list_head timeline_payload_free;
      bool timeline_payload_closed;

      util_once_flag timeline_watch_once;
      mtx_t timeline_watch_lock;
      struct u_cnd_monotonic timeline_watch_cond;
      struct list_head timeline_watches;
      struct list_head timeline_watch_free;
      uint64_t timeline_watch_gen;
      thrd_t timeline_watch_thread;
      bool timeline_watch_running;
      bool timeline_watch_stop;
      bool timeline_watch_idle;

      simple_mtx_t event_lock;
      struct list_head event_queues;
      bool event_scheduler_initialized;
      bool has_events;
   } kbase;
#endif

   struct panvk_priv_bo *tiler_heap;
   struct panvk_priv_bo *sample_positions;

   struct {
      simple_mtx_t lock;
      struct panvk_priv_mem mem;
      uint64_t dev_addr;
   } dummy_sampler;

   struct {
      struct panvk_priv_bo *handlers_bo;
      uint32_t handler_stride;
   } tiler_oom;

   struct vk_meta_device meta;

   struct {
      struct panvk_pool rw;
      struct panvk_pool rw_nc;
      struct panvk_pool exec;
   } mempools;

   bool slab_cache_enabled;
   struct panvk_slab_cache slab_cache[PANVK_SLAB_CACHE_COUNT];

   struct {
      util_once_flag blackhole_once;
      struct pan_kmod_bo *blackhole;
   } sparse_mem;

   /* For each subqueue, maximum size of the register dump region needed by
    * exception handlers or functions */
   uint32_t *dump_region_size;

   struct vk_device_dispatch_table cmd_dispatch;

   struct panvk_precomp_cache *precomp_cache;

   struct {
      struct u_trace_context utctx;
#ifdef HAVE_PERFETTO
      struct panvk_utrace_perfetto utp;
#endif
      /* Timestamp + indirect data storage */
      struct util_vma_heap copy_buf_heap;
      struct panvk_priv_bo *copy_buf_heap_bo;
      simple_mtx_t copy_buf_heap_lock;
   } utrace;

   struct panvk_device_draw_context* draw_ctx;

   struct {
      bool initialized;
      /* Only used on CSF, to synchronize initialization between multiple
       * threads */
      simple_mtx_t init_lock;

      /* Used to propagate errors from poly_heap initialization back to the
       * caller, since the call_once interface does not allow for a fallible
       * initialization function */
      VkResult init_result;

      struct panvk_priv_bo *buffer;

      /* 'struct poly_heap' allocation */
      struct panvk_priv_mem state;
   } poly_heap;

   struct {
      simple_mtx_t lock;
      struct vk_shader *prep_shader;
      struct vk_shader *byte_count_shader;
   } xfb;

   struct {
      simple_mtx_t lock;
      struct vk_shader *tri_extract_shader;
      struct vk_shader *cull_emit_shader;
   } poly;

   struct {
      simple_mtx_t lock;
      struct vk_shader *null_fs;
   } depth_bounds;

   struct {
      simple_mtx_t lock;
      struct vk_shader *prep_shader;
      struct vk_shader *compact_shader;
      struct vk_shader *xfb_prep_shader;
      struct vk_shader *xfb_copy_shader;
   } gs;

   struct {
      struct pandecode_context *decode_ctx;
   } debug;

   struct {
      struct u_printf_ctx ctx;
      struct panvk_priv_bo *bo;
      bool used;
   } printf;

   union {
      struct {
         struct {
            uint8_t count;
            uint8_t iter_count;
            uint16_t all_mask;
            uint16_t all_iters_mask;
         } sb;
      } csf;
   };

   int drm_fd;
};

VK_DEFINE_HANDLE_CASTS(panvk_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)

static inline struct panvk_device *
to_panvk_device(struct vk_device *dev)
{
   return container_of(dev, struct panvk_device, vk);
}

static inline bool
panvk_device_uses_kbase(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kmod.dev && dev->kmod.dev->ops == &kbase_kmod_ops;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_heap_ops(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.tiler_heap_ops;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_dvs_enabled(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.dvs_enabled;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_heap_ops_no_frag(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.tiler_heap_ops_no_frag;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_heap_ops_no_vt_end(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.tiler_heap_ops_no_vt_end;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_heap_vt_start_lead(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.heap_vt_start_lead;
#else
   return false;
#endif
}

static inline bool
panvk_device_kbase_heap_vt_end_sync(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   return dev->kbase.heap_vt_end_sync;
#else
   return false;
#endif
}

static inline void
panvk_device_kbase_heap_vt_start_prepaid_inc(struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   dev->kbase.heap_vt_start_prepaid++;
#endif
}

static inline bool
panvk_device_kbase_heap_vt_start_take(struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   if (dev->kbase.heap_vt_start_prepaid) {
      dev->kbase.heap_vt_start_prepaid--;
      return true;
   }
#endif
   return false;
}

static inline const struct drm_panthor_csif_info *
panvk_get_csif_props(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(dev))
      return &dev->kbase.csif_info;
#endif
   return panthor_kmod_get_csif_props(dev->kmod.dev);
}

static inline uint32_t
panvk_get_flush_id(const struct panvk_device *dev)
{
#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(dev))
      return kbase_csf_context_flush_id(dev->kbase.ctx);
#endif
   return panthor_kmod_get_flush_id(dev->kmod.dev);
}

static inline void
panvk_address_binding_report(struct panvk_device *dev,
                             struct vk_object_base *object, uint64_t base,
                             uint64_t size, VkDeviceAddressBindingTypeEXT type)
{
   vk_address_binding_report(dev->vk.physical->instance,
                             object ? object : &dev->vk.base, base, size, type);
}

static inline uint32_t
panvk_device_adjust_bo_flags(const struct panvk_device *device,
                             uint32_t bo_flags)
{
   struct panvk_physical_device *pdev =
      to_panvk_physical_device(device->vk.physical);

   /* Dumping of GPU buffers messes up with CPU caches by loading buffers
    * into cachelines which are sometimes assumed to be invalidated by the
    * rest of the code. We could explicitly invalidate after a dump, but
    * this is simpler to just disable cached-mappings when PANVK_DEBUG="dump".
    * Tracing has the same fundamental issue, but we'll take care of that
    * at the desc/CS pools level.
    */
   const bool allow_wb_mmap =
      (pdev->kmod.dev->props.supported_bo_flags & PAN_KMOD_BO_FLAG_WB_MMAP) &&
      !PANVK_DEBUG(DUMP) && !PANVK_DEBUG(NO_WB_MMAP);

   if (!allow_wb_mmap)
      bo_flags &= ~PAN_KMOD_BO_FLAG_WB_MMAP;

   if (PANVK_DEBUG(DUMP) || PANVK_DEBUG(TRACE))
      bo_flags &= ~PAN_KMOD_BO_FLAG_NO_MMAP;

   if (!(device->kmod.dev->props.supported_bo_flags &
         PAN_KMOD_BO_FLAG_GPU_UNCACHED))
      bo_flags &= ~PAN_KMOD_BO_FLAG_GPU_UNCACHED;

   return bo_flags;
}

static inline uint64_t
panvk_get_gpu_page_size(const struct panvk_device *device)
{
   return (uint64_t)1 << (ffsll(device->kmod.vm->pgsize_bitmap) - 1);
}

static inline enum panvk_va_heap_id
panvk_va_heap_fallback(enum panvk_va_heap_id heap)
{
   switch (heap) {
   /* Non-executable objects can live in the executable heap if there's no space
    * left in the non-executable one. */
   case PANVK_NO_EXEC_VA_HEAP:
      return PANVK_EXEC_VA_HEAP;

   case PANVK_FIXED_VA_HEAP:
   case PANVK_EXEC_VA_HEAP:
   default:
      return PANVK_INVALID_VA_HEAP;
   }
}

static inline uint64_t
panvk_as_alloc(struct panvk_device *device, enum panvk_va_heap_id heap,
               uint64_t size, uint64_t alignment)
{
   uint64_t address = 0;

   simple_mtx_lock(&device->as.lock);
   while (address == 0 && heap != PANVK_INVALID_VA_HEAP) {
      address =
         util_vma_heap_alloc(&device->as.heaps[heap].heap, size, alignment);
      heap = panvk_va_heap_fallback(heap);
   }
   simple_mtx_unlock(&device->as.lock);

   return address;
}

static inline uint64_t
panvk_as_alloc_fixed_address(struct panvk_device *device, uint64_t address,
                             uint64_t size)
{
   simple_mtx_lock(&device->as.lock);
   bool alloc_result = util_vma_heap_alloc_addr(
      &device->as.heaps[PANVK_FIXED_VA_HEAP].heap, address, size);
   simple_mtx_unlock(&device->as.lock);
   return alloc_result ? address : 0;
}

static inline void
panvk_as_free(struct panvk_device *device, uint64_t address, uint64_t size)
{
   struct panvk_va_heap *heap = NULL;

   for (uint32_t i = 0; i < ARRAY_SIZE(device->as.heaps); i++) {
      if (address >= device->as.heaps[i].start && address < device->as.heaps[i].end) {
         heap = &device->as.heaps[i];
         break;
      }
   }

   assert(heap);

   simple_mtx_lock(&device->as.lock);
   util_vma_heap_free(&heap->heap, address, size);
   simple_mtx_unlock(&device->as.lock);
}

struct vk_queue;
struct vk_queue_submit;

VkResult panvk_create_bind_queue(struct panvk_device *dev,
                                 const VkDeviceQueueCreateInfo *create_info,
                                 uint32_t queue_idx,
                                 struct vk_queue **out_queue);
void panvk_destroy_bind_queue(struct vk_queue *vk_queue);
VkResult panvk_bind_queue_submit(struct vk_queue *vk_queue,
                                 struct vk_queue_submit *vk_submit);
VkResult panvk_bind_queue_check_status(struct vk_queue *vk_queue);
VkResult panvk_queue_vm_bind(struct vk_queue *vk_queue,
                             struct vk_queue_submit *vk_submit,
                             uint32_t syncobj_handle);

#if PAN_ARCH
VkResult
panvk_per_arch(create_device)(struct panvk_physical_device *physical_device,
                              const VkDeviceCreateInfo *pCreateInfo,
                              const VkAllocationCallbacks *pAllocator,
                              VkDevice *pDevice);

void panvk_per_arch(destroy_device)(struct panvk_device *device,
                                    const VkAllocationCallbacks *pAllocator);

static inline VkResult
panvk_common_check_status(struct panvk_device *dev)
{
   if (PANVK_PERF(PRINTF_FAST_SKIP) && !p_atomic_read(&dev->printf.used))
      return VK_SUCCESS;
   return vk_check_printf_status(&dev->vk, &dev->printf.ctx);
}

VkResult panvk_per_arch(device_check_status)(struct vk_device *vk_dev);

#if PAN_ARCH >= 10
VkResult panvk_per_arch(init_tiler_oom)(struct panvk_device *device);
#endif

VkResult panvk_per_arch(device_init_poly_heap)(struct panvk_device *dev);
uint64_t panvk_per_arch(device_get_dummy_sampler_addr_slow)(
   struct panvk_device *dev);

static inline uint64_t
panvk_per_arch(device_get_dummy_sampler_addr)(struct panvk_device *dev)
{
   uint64_t addr = p_atomic_read(&dev->dummy_sampler.dev_addr);
   if (likely(addr))
      return addr;
   return panvk_per_arch(device_get_dummy_sampler_addr_slow)(dev);
}
#endif

#endif
