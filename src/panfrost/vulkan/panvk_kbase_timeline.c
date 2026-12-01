/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_timeline.h"
#include "vk_sync.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "c11/threads.h"
#include "kmod/kbase_csf.h"
#include "kmod/pan_kmod.h"
#include "panvk_device.h"
#include "panvk_physical_device.h"
#include "panvk_priv_bo.h"
#include "util/cnd_monotonic.h"
#include "util/list.h"
#include "util/os_time.h"
#include "util/timespec.h"
#include "util/u_call_once.h"

struct panvk_kbase_timeline_waiter {
   struct list_head link;
   uint64_t value;
   int event_fd;
   bool pending;
   bool notified;
};

struct panvk_kbase_timeline_sync {
   struct vk_sync base;
   struct panvk_device *dev;
   struct panvk_priv_bo *payload_bo;
   mtx_t mutex;
   struct u_cnd_monotonic cond;
   struct list_head waiters;
   uint64_t current_value;
   uint64_t pending_value;
   uint64_t scheduled_value;
   uint32_t waiter_count;
   uint32_t watcher_count;
   VkResult error;
};

struct panvk_kbase_timeline_watch {
   struct panvk_kbase_timeline_sync *sync;
   uint32_t count;
   uint64_t value;
   struct kbase_csf_queue *queues[];
};

static struct panvk_kbase_timeline_sync *
to_timeline_sync(struct vk_sync *sync)
{
   assert(sync->type == &panvk_kbase_timeline_sync_type);
   return container_of(sync, struct panvk_kbase_timeline_sync, base);
}

bool
panvk_kbase_timeline_experiment_enabled(void)
{
   const char *env = getenv("PANVK_KBASE_EXPERIMENT");
   static const char rollback[] = "apiVersion1.0";
   if (!env || !*env)
      return true;

   for (const char *p = env; *p;) {
      const char *end = strchr(p, ',');
      size_t len = end ? (size_t)(end - p) : strlen(p);
      if (len == sizeof(rollback) - 1 && !memcmp(p, rollback, len))
         return false;
      if (!end)
         break;
      p = end + 1;
   }
   return true;
}

bool
panvk_kbase_timeline_is_sync(const struct vk_sync *sync)
{
   return sync && sync->type == &panvk_kbase_timeline_sync_type;
}

static VkResult
timeline_read_payload(struct panvk_kbase_timeline_sync *timeline,
                      uint64_t *value)
{
   if (!timeline->payload_bo || !timeline->payload_bo->addr.host)
      return VK_ERROR_DEVICE_LOST;

   panvk_priv_bo_invalidate(timeline->payload_bo, 0, sizeof(uint32_t));
   pan_kmod_flush_bo_map_syncs(timeline->dev->kmod.dev);

   *value = *(volatile uint32_t *)timeline->payload_bo->addr.host;
   return VK_SUCCESS;
}

static void
timeline_wake_waiters_locked(struct panvk_kbase_timeline_sync *timeline)
{
   list_for_each_entry(struct panvk_kbase_timeline_waiter, waiter,
                       &timeline->waiters, link) {
      bool ready = waiter->pending ?
         timeline->pending_value >= waiter->value ||
         timeline->current_value >= waiter->value :
         timeline->current_value >= waiter->value;
      if ((!ready && timeline->error != VK_SUCCESS) ||
          (ready && !waiter->notified)) {
         uint64_t one = 1;
         ssize_t written;
         do {
            written = write(waiter->event_fd, &one, sizeof(one));
         } while (written < 0 && errno == EINTR);
         if (written == sizeof(one))
            waiter->notified = true;
      }
   }
}

static void
timeline_payload_pool_init(const void *data)
{
   struct panvk_device *dev = (struct panvk_device *)data;
   mtx_init(&dev->kbase.timeline_payload_lock, mtx_plain);
   list_inithead(&dev->kbase.timeline_payload_free);
   dev->kbase.timeline_payload_closed = false;
}

static void
timeline_payload_pool_ready(struct panvk_device *dev)
{
   util_call_once_data(&dev->kbase.timeline_payload_once,
                       timeline_payload_pool_init, dev);
}

static VkResult
timeline_payload_acquire(struct panvk_device *dev, struct panvk_priv_bo **out)
{
   timeline_payload_pool_ready(dev);

   struct panvk_priv_bo *bo = NULL;
   mtx_lock(&dev->kbase.timeline_payload_lock);
   if (!list_is_empty(&dev->kbase.timeline_payload_free)) {
      bo = list_first_entry(&dev->kbase.timeline_payload_free,
                            struct panvk_priv_bo, node);
      list_del(&bo->node);
   }
   mtx_unlock(&dev->kbase.timeline_payload_lock);

   if (bo) {
      *out = bo;
      return VK_SUCCESS;
   }

   return panvk_priv_bo_create(dev, 4096, PAN_KMOD_BO_FLAG_CSF_EVENT,
                               VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, out);
}

/* Hand a payload back for reuse instead of unmapping it.  A stream that is
 * still polling this address must not be left waiting for a value this
 * timeline will never publish, so the payload is raised to UINT32_MAX, which
 * satisfies any wait the timeline could have encoded (values are capped at
 * UINT32_MAX). */
static void
timeline_payload_release(struct panvk_device *dev, struct panvk_priv_bo *bo)
{
   if (!bo)
      return;

   memset(bo->addr.host, 0, 64);
   *(uint64_t *)bo->addr.host = UINT32_MAX;
   panvk_priv_bo_flush(bo, 0, 64);
   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);

   timeline_payload_pool_ready(dev);
   mtx_lock(&dev->kbase.timeline_payload_lock);
   if (dev->kbase.timeline_payload_closed) {
      mtx_unlock(&dev->kbase.timeline_payload_lock);
      panvk_priv_bo_unref(bo);
      return;
   }
   list_addtail(&bo->node, &dev->kbase.timeline_payload_free);
   mtx_unlock(&dev->kbase.timeline_payload_lock);
}

void
panvk_kbase_timeline_device_finish(struct panvk_device *dev)
{
   if (!dev->kbase.timeline_payload_once.called)
      return;

   mtx_lock(&dev->kbase.timeline_payload_lock);
   dev->kbase.timeline_payload_closed = true;
   list_for_each_entry_safe(struct panvk_priv_bo, bo,
                            &dev->kbase.timeline_payload_free, node) {
      list_del(&bo->node);
      panvk_priv_bo_unref(bo);
   }
   mtx_unlock(&dev->kbase.timeline_payload_lock);
}

static VkResult
timeline_init(struct vk_device *device, struct vk_sync *sync,
              uint64_t initial_value)
{
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   struct panvk_physical_device *physical =
      to_panvk_physical_device(device->physical);
   if (!panvk_physical_device_uses_kbase(physical))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (initial_value > UINT32_MAX)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   timeline->dev = to_panvk_device(device);
   timeline->current_value = initial_value;
   timeline->pending_value = initial_value;
   timeline->scheduled_value = initial_value;
   timeline->error = VK_SUCCESS;
   list_inithead(&timeline->waiters);

   if (mtx_init(&timeline->mutex, mtx_plain) != thrd_success)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   if (u_cnd_monotonic_init(&timeline->cond) != thrd_success) {
      mtx_destroy(&timeline->mutex);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   VkResult result = timeline_payload_acquire(timeline->dev,
                                              &timeline->payload_bo);
   if (result != VK_SUCCESS) {
      u_cnd_monotonic_destroy(&timeline->cond);
      mtx_destroy(&timeline->mutex);
      return result;
   }

   /* kbase's per-context memory pool may hand back a recycled page with
    * non-zero data; SYNC_WAIT64 reads bytes [0..7] (value) and [8..11]
    * (error word, triggering CS_INHERIT_FAULT 0x4b if non-zero), so zero
    * the full 64-byte cacheline before writing initial_value. */
   memset(timeline->payload_bo->addr.host, 0, 64);
   *(uint64_t *)timeline->payload_bo->addr.host = initial_value;
   panvk_priv_bo_flush(timeline->payload_bo, 0, 64);
   pan_kmod_flush_bo_map_syncs(timeline->dev->kmod.dev);

   return VK_SUCCESS;
}

static void
timeline_finish(struct vk_device *device, struct vk_sync *sync)
{
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   mtx_lock(&timeline->mutex);
   if (timeline->error == VK_SUCCESS)
      timeline->error = VK_ERROR_DEVICE_LOST;
   timeline_wake_waiters_locked(timeline);
   while (timeline->watcher_count || timeline->waiter_count)
      u_cnd_monotonic_wait(&timeline->cond, &timeline->mutex);
   mtx_unlock(&timeline->mutex);

   timeline_payload_release(timeline->dev, timeline->payload_bo);
   timeline->payload_bo = NULL;
   u_cnd_monotonic_destroy(&timeline->cond);
   mtx_destroy(&timeline->mutex);
}

/* Wake command streams blocked on this timeline's payload.  The kernel
 * re-evaluates pending CSF sync-object waits as soon as a doorbell is rung,
 * which is exactly what the closed driver's completion callback does with a
 * no-argument KBASE_IOCTL_CS_EVENT_SIGNAL.  The env switch only exists so the
 * device oracle can show the wake is load-bearing; it is not a configuration
 * anyone should ship. */
static VkResult
timeline_notify_gpu(struct panvk_kbase_timeline_sync *timeline)
{
   const char *off = getenv("PANVK_KBASE_TIMELINE_NO_WAKE");
   if (off && *off && strcmp(off, "0") != 0)
      return VK_SUCCESS;

   if (kbase_csf_event_signal(timeline->dev->kbase.ctx)) {
      /* A stream left blocked forever would hang that queue, so report a lost
       * device instead of silently skipping the notification. */
      return VK_ERROR_DEVICE_LOST;
   }
   return VK_SUCCESS;
}

static VkResult
timeline_signal(UNUSED struct vk_device *device, struct vk_sync *sync,
                uint64_t value)
{
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   if (value > UINT32_MAX)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   mtx_lock(&timeline->mutex);
   while (timeline->watcher_count && timeline->error == VK_SUCCESS)
      u_cnd_monotonic_wait(&timeline->cond, &timeline->mutex);
   VkResult error = timeline->error;
   mtx_unlock(&timeline->mutex);
   if (error != VK_SUCCESS)
      return error;

   uint64_t payload;
   VkResult result = timeline_read_payload(timeline, &payload);
   if (result != VK_SUCCESS)
      return result;

   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS) {
      result = timeline->error;
      mtx_unlock(&timeline->mutex);
      return result;
   }
   timeline->current_value = MAX2(timeline->current_value, payload);
   if (value <= timeline->current_value || value <= timeline->scheduled_value) {
      mtx_unlock(&timeline->mutex);
      return VK_ERROR_UNKNOWN;
   }

   *(uint32_t *)timeline->payload_bo->addr.host = value;
   panvk_priv_bo_flush(timeline->payload_bo, 0, sizeof(uint32_t));
   pan_kmod_flush_bo_map_syncs(timeline->dev->kmod.dev);

   timeline->current_value = value;
   timeline->pending_value = value;
   timeline->scheduled_value = value;
   timeline_wake_waiters_locked(timeline);
   mtx_unlock(&timeline->mutex);

   /* A host signal has to wake command streams blocked on the payload as well:
    * the GPU never saw this write, so nothing else will. */
   VkResult wake = timeline_notify_gpu(timeline);
   if (wake != VK_SUCCESS) {
      mtx_lock(&timeline->mutex);
      timeline->error = wake;
      timeline_wake_waiters_locked(timeline);
      mtx_unlock(&timeline->mutex);
   }
   return wake;
}

static VkResult
timeline_get_value(struct vk_device *device, struct vk_sync *sync,
                   uint64_t *value)
{
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   uint64_t payload;
   VkResult result = timeline_read_payload(timeline, &payload);
   if (result != VK_SUCCESS)
      return result;

   mtx_lock(&timeline->mutex);
   if (payload > timeline->current_value) {
      timeline->current_value = payload;
      timeline_wake_waiters_locked(timeline);
   }
   *value = timeline->current_value;
   result = timeline->error;
   mtx_unlock(&timeline->mutex);
   return result;
}

static bool
timeline_wait_ready(struct panvk_kbase_timeline_sync *timeline,
                    uint64_t value, bool pending)
{
   return pending ? timeline->pending_value >= value ||
                    timeline->current_value >= value :
                    timeline->current_value >= value;
}

static VkResult
timeline_wait(struct vk_device *device, struct vk_sync *sync,
              uint64_t value, enum vk_sync_wait_flags flags,
              uint64_t abs_timeout_ns)
{
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   if (flags & ~(VK_SYNC_WAIT_PENDING | VK_SYNC_WAIT_ANY))
      return VK_ERROR_UNKNOWN;
   if (flags & VK_SYNC_WAIT_ANY)
      return VK_ERROR_UNKNOWN;
   if (value > UINT32_MAX)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (value == 0)
      return VK_SUCCESS;

   int event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
   if (event_fd < 0)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   struct panvk_kbase_timeline_waiter waiter = {
      .value = value,
      .event_fd = event_fd,
      .pending = flags & VK_SYNC_WAIT_PENDING,
   };
   list_inithead(&waiter.link);

   mtx_lock(&timeline->mutex);
   if (timeline_wait_ready(timeline, value, waiter.pending) ||
       timeline->error != VK_SUCCESS) {
      VkResult result = timeline->error != VK_SUCCESS ? timeline->error :
                                                        VK_SUCCESS;
      mtx_unlock(&timeline->mutex);
      close(event_fd);
      return result;
   }
   list_addtail(&waiter.link, &timeline->waiters);
   timeline->waiter_count++;
   mtx_unlock(&timeline->mutex);

   VkResult result = VK_TIMEOUT;
   for (;;) {
      struct timespec timeout;
      struct timespec *timeout_ptr = NULL;
      if (abs_timeout_ns != UINT64_MAX) {
         uint64_t now = os_time_get_nano();
         if (now >= abs_timeout_ns)
            break;
         timespec_from_nsec(&timeout, abs_timeout_ns - now);
         timeout_ptr = &timeout;
      }

      struct pollfd pfd = {.fd = event_fd, .events = POLLIN};
      int ret = ppoll(&pfd, 1, timeout_ptr, NULL);
      if (ret < 0 && errno == EINTR)
         continue;
      if (ret < 0) {
         result = VK_ERROR_UNKNOWN;
         break;
      }
      if (ret == 0)
         break;
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
         result = VK_ERROR_DEVICE_LOST;
         break;
      }

      uint64_t count;
      while (read(event_fd, &count, sizeof(count)) < 0 && errno == EINTR)
         ;
      mtx_lock(&timeline->mutex);
      if (timeline_wait_ready(timeline, value, waiter.pending)) {
         result = VK_SUCCESS;
         mtx_unlock(&timeline->mutex);
         break;
      }
      if (timeline->error != VK_SUCCESS) {
         result = timeline->error;
         mtx_unlock(&timeline->mutex);
         break;
      }
      waiter.notified = false;
      mtx_unlock(&timeline->mutex);
   }

   mtx_lock(&timeline->mutex);
   list_del(&waiter.link);
   assert(timeline->waiter_count > 0);
   timeline->waiter_count--;
   u_cnd_monotonic_broadcast(&timeline->cond);
   mtx_unlock(&timeline->mutex);
   close(event_fd);
   return result;
}

const struct vk_sync_type panvk_kbase_timeline_sync_type = {
   .size = sizeof(struct panvk_kbase_timeline_sync),
   .features = VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_WAIT_PENDING,
   .init = timeline_init,
   .finish = timeline_finish,
   .signal = timeline_signal,
   .get_value = timeline_get_value,
   .wait = timeline_wait,
};

VkResult
panvk_kbase_timeline_reserve_signal(struct vk_sync *sync, uint64_t value,
                                    struct panvk_kbase_timeline_signal *signal)
{
   if (!panvk_kbase_timeline_is_sync(sync) || !signal || !value)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (value > UINT32_MAX)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS || value <= timeline->scheduled_value) {
      VkResult result = timeline->error != VK_SUCCESS ? timeline->error :
                                                        VK_ERROR_UNKNOWN;
      mtx_unlock(&timeline->mutex);
      return result;
   }

   *signal = (struct panvk_kbase_timeline_signal){
      .sync = sync,
      .address = timeline->payload_bo->addr.dev,
      .previous_value = timeline->scheduled_value,
      .value = value,
      .add_value = value - timeline->scheduled_value,
   };
   timeline->scheduled_value = value;
   mtx_unlock(&timeline->mutex);
   return VK_SUCCESS;
}

VkResult
panvk_kbase_timeline_reserve_wait(struct vk_sync *sync, uint64_t value,
                                  struct panvk_kbase_timeline_wait *wait)
{
   if (!panvk_kbase_timeline_is_sync(sync) || !wait)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (value > UINT32_MAX)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS || !timeline->payload_bo) {
      VkResult result = timeline->error != VK_SUCCESS ? timeline->error :
                                                        VK_ERROR_DEVICE_LOST;
      mtx_unlock(&timeline->mutex);
      return result;
   }
   /* value 0 is vacuously satisfied; the encoder emits nothing for it. */
   *wait = (struct panvk_kbase_timeline_wait){
      .address = timeline->payload_bo->addr.dev,
      .value = value,
   };
   mtx_unlock(&timeline->mutex);
   return VK_SUCCESS;
}

void
panvk_kbase_timeline_fail_signal(struct vk_sync *sync)
{
   if (!panvk_kbase_timeline_is_sync(sync))
      return;
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   mtx_lock(&timeline->mutex);
   timeline->error = VK_ERROR_DEVICE_LOST;
   timeline_wake_waiters_locked(timeline);
   mtx_unlock(&timeline->mutex);
}

static void
timeline_watch_finish(struct panvk_kbase_timeline_watch *watch,
                      VkResult result)
{
   struct panvk_kbase_timeline_sync *timeline = watch->sync;
   if (result == VK_SUCCESS) {
      uint64_t payload;
      result = timeline_read_payload(timeline, &payload);
      if (result == VK_SUCCESS) {
         mtx_lock(&timeline->mutex);
         timeline->current_value = MAX2(timeline->current_value, payload);
         if (timeline->current_value < watch->value)
            result = VK_ERROR_DEVICE_LOST;
         if (result == VK_SUCCESS)
            timeline_wake_waiters_locked(timeline);
         else
            timeline->error = result;
         mtx_unlock(&timeline->mutex);
      }

      if (result == VK_SUCCESS) {
         VkResult wake = timeline_notify_gpu(timeline);
         if (wake != VK_SUCCESS)
            result = wake;
      }
   }

   mtx_lock(&timeline->mutex);
   if (result != VK_SUCCESS) {
      timeline->error = result;
      timeline_wake_waiters_locked(timeline);
   }
   assert(timeline->watcher_count > 0);
   timeline->watcher_count--;
   u_cnd_monotonic_broadcast(&timeline->cond);
   mtx_unlock(&timeline->mutex);

   for (uint32_t i = 0; i < watch->count; i++)
      kbase_csf_queue_unref(watch->queues[i]);
   free(watch);
}

static int
timeline_watch_thread(void *data)
{
   struct panvk_kbase_timeline_watch *watch = data;
   const uint64_t *stored_targets =
      (const uint64_t *)(watch->queues + watch->count);
   int ret = kbase_csf_wait(watch->queues, watch->count, stored_targets,
                            UINT64_MAX);
   timeline_watch_finish(watch, ret == 1 ? VK_SUCCESS : VK_ERROR_DEVICE_LOST);
   return 0;
}

VkResult
panvk_kbase_timeline_commit_signal(struct panvk_kbase_timeline_signal *signal,
                                   struct kbase_csf_queue *const *queues,
                                   uint32_t count, const uint64_t *targets)
{
   /* The signal stream has already waited on every subqueue target before it
    * performed SYNC_ADD64. The watcher therefore only needs the compute queue
    * target of that signal stream; keeping the wait narrow avoids concurrent
    * readers draining one kbase context's notification fd for unrelated
    * subqueues during QueueWaitIdle. */
   if (!signal || !panvk_kbase_timeline_is_sync(signal->sync) || !queues ||
       !targets || !count || count > 3)
      return VK_ERROR_UNKNOWN;

   size_t size = sizeof(struct panvk_kbase_timeline_watch) +
                 count * sizeof(*queues) + count * sizeof(*targets);
   struct panvk_kbase_timeline_watch *watch = calloc(1, size);
   if (!watch) {
      panvk_kbase_timeline_fail_signal(signal->sync);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   watch->sync = to_timeline_sync(signal->sync);
   watch->count = count;
   watch->value = signal->value;
   uint64_t *stored_targets = (uint64_t *)(watch->queues + count);
   for (uint32_t i = 0; i < count; i++) {
      watch->queues[i] = queues[i];
      kbase_csf_queue_ref(queues[i]);
      stored_targets[i] = targets[i];
   }

   struct panvk_kbase_timeline_sync *timeline = watch->sync;
   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS) {
      VkResult result = timeline->error;
      mtx_unlock(&timeline->mutex);
      for (uint32_t i = 0; i < count; i++)
         kbase_csf_queue_unref(watch->queues[i]);
      free(watch);
      return result;
   }
   timeline->pending_value = MAX2(timeline->pending_value, signal->value);
   timeline->watcher_count++;
   timeline_wake_waiters_locked(timeline);
   mtx_unlock(&timeline->mutex);

   thrd_t thread;
   if (thrd_create(&thread, timeline_watch_thread, watch) != thrd_success) {
      timeline_watch_finish(watch, VK_ERROR_OUT_OF_HOST_MEMORY);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   thrd_detach(thread);
   return VK_SUCCESS;
}
