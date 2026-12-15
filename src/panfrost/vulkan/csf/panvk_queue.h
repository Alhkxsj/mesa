/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_QUEUE_H
#define PANVK_QUEUE_H

#ifndef PAN_ARCH
#error "PAN_ARCH must be defined"
#endif

#include "genxml/gen_macros.h"

#include <stdint.h>

#include "c11/threads.h"
#include "panvk_device.h"

#include "vk_queue.h"

enum panvk_subqueue_id {
   PANVK_SUBQUEUE_VERTEX_TILER = 0,
   PANVK_SUBQUEUE_FRAGMENT,
   PANVK_SUBQUEUE_COMPUTE,
   PANVK_SUBQUEUE_COUNT,
};

struct panvk_tiler_heap {
   uint32_t chunk_size;
   struct panvk_priv_mem desc;
   struct panvk_priv_mem oom_fbd;
   struct panvk_priv_mem oom_final_fbds;
   struct {
      uint32_t handle;
      uint64_t dev_addr;
   } context;
};

struct panvk_subqueue {
   struct panvk_priv_mem context;
   uint32_t *reg_file;

   /* Memory to save/restore CS registers in functions/exception handlers.
    * Because registers are dumped to a fixed address rather than a moving
    * stack pointer, nested function/exception handler calls are not supported.
    */
   struct panvk_priv_mem regs_save;


   struct {
      /* Mask of resources requested by this subqueue. */
      uint32_t mask;
      /* Address and size of the linear buffer containing REQ_RESOURCE. */
      uint32_t cs_buffer_size;
      uint64_t cs_buffer_addr;
      /* Allocation */
      struct panvk_priv_mem buf;
   } req_resource;

   struct {
      struct pan_kmod_bo *bo;
      uint64_t size;
      struct {
         uint64_t dev;
         void *host;
      } addr;
   } tracebuf;
};

struct panvk_desc_ringbuf {
   struct panvk_priv_mem syncobj;
   struct pan_kmod_bo *bo;
   uint64_t size;
   struct {
      uint64_t dev;
      void *host;
   } addr;
};

struct panvk_gpu_queue {
   struct vk_queue vk;

   uint32_t group_handle;
   uint32_t syncobj_handle;

   struct panvk_tiler_heap tiler_heap;
   struct panvk_desc_ringbuf render_desc_ringbuf;
   struct panvk_priv_mem syncobjs;

   struct {
      struct vk_sync *sync;
      uint64_t next_value;
   } utrace;

   struct panvk_subqueue subqueues[PANVK_SUBQUEUE_COUNT];
#if defined(HAVE_PAN_KMOD_KBASE)
   struct {
      struct kbase_csf_queue *queues[PANVK_SUBQUEUE_COUNT];
      struct panvk_priv_bo *init_stream;
      uint32_t init_size[PANVK_SUBQUEUE_COUNT];
      uint64_t targets[PANVK_SUBQUEUE_COUNT];
      uint64_t deferred_progress[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
      struct kbase_kmod_heap *heap;
      struct kbase_kmod_heap *retired_heap;
      struct kbase_kmod_alias *desc_alias;
      /* Deferred vertex shading work buffer (dvs_buf in group create).
       * Only allocated when the `dvs` experiment is enabled; the group owns
       * the GPU VA while the BO is kept alive until after the group dies. */
      struct panvk_priv_bo *dvs_bo;
      uint32_t tiler_submit_count;
      uint64_t tiler_draw_count;
      bool graphics_ready;
      /* 换新代价隐藏 B（heap-renewal-hiding-20261102）：旧堆销毁的后台线程。 */
      bool hide_retire_enabled;
      thrd_t retire_thread;
      bool retire_thread_valid;
      struct {
         bool initialized;
         bool registered;
         struct list_head device_link;
         struct list_head deferred;
         struct list_head states;
      } event;
   } kbase;
#endif
};

VK_DEFINE_HANDLE_CASTS(panvk_gpu_queue, vk.base, VkQueue, VK_OBJECT_TYPE_QUEUE)

struct panvk_event;

VkResult panvk_per_arch(create_gpu_queue)(
   struct panvk_device *dev, const VkDeviceQueueCreateInfo *create_info,
   uint32_t queue_idx, struct vk_queue **out_queue);
void panvk_per_arch(destroy_gpu_queue)(struct vk_queue *vk_queue);
VkResult panvk_per_arch(gpu_queue_submit)(struct vk_queue *vk_queue,
                                          struct vk_queue_submit *vk_submit);
VkResult panvk_per_arch(gpu_queue_check_status)(struct vk_queue *vk_queue);
VkResult panvk_per_arch(kbase_event_host_update)(struct panvk_device *dev,
                                                 struct panvk_event *event,
                                                 bool set);

#endif
