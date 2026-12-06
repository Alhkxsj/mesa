/*
 * Copyright © 2024 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "panvk_cmd_buffer.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_event.h"
#include "panvk_mempool.h"

#include "vk_log.h"

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(CreateEvent)(VkDevice _device,
                            const VkEventCreateInfo *pCreateInfo,
                            const VkAllocationCallbacks *pAllocator,
                            VkEvent *pEvent)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   struct panvk_event *event = vk_object_zalloc(
      &device->vk, pAllocator, sizeof(*event), VK_OBJECT_TYPE_EVENT);
   if (!event)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   event->refcnt = 1;
   if (pAllocator) {
      event->allocator = *pAllocator;
      event->has_allocator = true;
   }

   struct panvk_pool_alloc_info info = {
      .size = sizeof(struct panvk_cs_sync32) * PANVK_SUBQUEUE_COUNT,
      .alignment = 64,
   };

   if (panvk_device_uses_kbase(device)) {
      __atomic_store_n(&device->kbase.has_events, true, __ATOMIC_RELEASE);
      struct panvk_priv_bo *sync_bo;
      VkResult result = panvk_priv_bo_create(
         device, info.size, PAN_KMOD_BO_FLAG_CSF_EVENT,
         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, &sync_bo);
      if (result != VK_SUCCESS) {
         vk_object_free(&device->vk, pAllocator, event);
         return result;
      }
      event->syncobjs = (struct panvk_priv_mem){
         .bo = (uintptr_t)sync_bo,
      };
   } else {
      event->syncobjs = panvk_pool_alloc_mem(&device->mempools.rw_nc, info);
      if (!panvk_priv_mem_check_alloc(event->syncobjs)) {
         vk_object_free(&device->vk, pAllocator, event);
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
   }

   panvk_priv_mem_write_array(event->syncobjs, 0, struct panvk_cs_sync32,
                              PANVK_SUBQUEUE_COUNT, sobjs) {
      memset(sobjs, 0, sizeof(struct panvk_cs_sync32) * PANVK_SUBQUEUE_COUNT);
   }

   *pEvent = panvk_event_to_handle(event);
   return VK_SUCCESS;
}

void
panvk_per_arch(event_unref)(struct panvk_device *device,
                            struct panvk_event *event)
{
   if (p_atomic_dec_return(&event->refcnt))
      return;

   panvk_pool_free_mem(&event->syncobjs);
   vk_object_free(&device->vk,
                  event->has_allocator ? &event->allocator : NULL, event);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(DestroyEvent)(VkDevice _device, VkEvent _event,
                             const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_event, event, _event);

   if (!event)
      return;

   panvk_per_arch(event_unref)(device, event);
}

bool
panvk_per_arch(event_is_set)(struct panvk_event *event)
{
   bool set = true;

   panvk_priv_mem_readback_array(event->syncobjs, 0, struct panvk_cs_sync32,
                                 PANVK_SUBQUEUE_COUNT, syncobjs) {
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         if (!syncobjs[i].seqno)
            set = false;
      }
   }

   return set;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(GetEventStatus)(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(panvk_event, event, _event);

   return panvk_per_arch(event_is_set)(event) ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(SetEvent)(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_event, event, _event);
   VkResult result = VK_SUCCESS;
   bool locked = false;

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(device) &&
       device->kbase.event_scheduler_initialized) {
      simple_mtx_lock(&device->kbase.event_lock);
      locked = true;
   }
#endif

   panvk_priv_mem_write_array(event->syncobjs, 0, struct panvk_cs_sync32,
                              PANVK_SUBQUEUE_COUNT, syncobjs) {
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         syncobjs[i].seqno = 1;
   }

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(device)) {
      pan_kmod_flush_bo_map_syncs(device->kmod.dev);
      if (kbase_csf_event_signal(device->kbase.ctx)) {
         result = panvk_error(device, VK_ERROR_DEVICE_LOST);
         goto out;
      }
      result = panvk_per_arch(kbase_event_host_update)(device, event, true);
   }
out:
   if (locked)
      simple_mtx_unlock(&device->kbase.event_lock);
#endif

   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(ResetEvent)(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_event, event, _event);
   bool locked = false;

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(device) &&
       device->kbase.event_scheduler_initialized) {
      simple_mtx_lock(&device->kbase.event_lock);
      locked = true;
   }
#endif

   panvk_priv_mem_write_array(event->syncobjs, 0, struct panvk_cs_sync32,
                              PANVK_SUBQUEUE_COUNT, syncobjs) {
      memset(syncobjs, 0, sizeof(*syncobjs) * PANVK_SUBQUEUE_COUNT);
   }

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_device_uses_kbase(device))
      panvk_per_arch(kbase_event_host_update)(device, event, false);
   if (locked)
      simple_mtx_unlock(&device->kbase.event_lock);
#endif

   return VK_SUCCESS;
}
