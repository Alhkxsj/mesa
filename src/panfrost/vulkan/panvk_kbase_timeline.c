/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_timeline.h"
#include "vk_sync.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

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
#include "util/u_atomic.h"
#include "util/u_call_once.h"
#include "util/u_thread.h"

struct panvk_kbase_timeline_sync {
   struct vk_sync base;
   struct panvk_device *dev;
   struct panvk_priv_bo *payload_bo;
   mtx_t mutex;
   struct u_cnd_monotonic cond;
   uint64_t current_value;
   uint64_t pending_value;
   uint64_t scheduled_value;
   uint32_t waiter_count;
   uint32_t watcher_count;
   struct kbase_csf_queue *last_signal_queue;
   bool has_gpu_wait;
   VkResult error;
};

struct panvk_kbase_timeline_watch {
   struct list_head link;
   struct panvk_kbase_timeline_sync *sync;
   uint32_t count;
   uint64_t value;
   uint64_t last_rekick_ns;
   VkResult result;
   struct kbase_csf_queue *queues[3];
   uint64_t targets[3];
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

   const bool is_virtio =
      kbase_kmod_dev_virtio(timeline->dev->kmod.dev) != NULL;
   if (is_virtio) {
      if (kbase_kmod_bo_sync(timeline->payload_bo->bo, 0, 16,
                             PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE))
         return VK_ERROR_DEVICE_LOST;
   } else if (!timeline->payload_bo->bo ||
              !(timeline->payload_bo->bo->flags & PAN_KMOD_BO_FLAG_IO_COHERENT)) {
#if defined(__aarch64__)
      if (!(timeline->dev->kmod.dev->flags &
            PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL)) {
         uintptr_t line =
            (uintptr_t)timeline->payload_bo->addr.host & ~(uintptr_t)63u;
         __asm__ volatile("dc civac, %0\n\tdsb sy\n\t" :: "r"(line) : "memory");
      } else
#endif
      {
         panvk_priv_bo_invalidate(timeline->payload_bo, 0, 16);
         pan_kmod_flush_bo_map_syncs(timeline->dev->kmod.dev);
      }
   }

   *value = __atomic_load_n((const uint64_t *)timeline->payload_bo->addr.host,
                           __ATOMIC_ACQUIRE);
   uint32_t error = __atomic_load_n(
      (const uint32_t *)((const uint8_t *)timeline->payload_bo->addr.host + 8),
      __ATOMIC_ACQUIRE);
   return error ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

static void
timeline_wake_waiters_locked(struct panvk_kbase_timeline_sync *timeline)
{
   if (timeline->waiter_count)
      u_cnd_monotonic_broadcast(&timeline->cond);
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

static void
timeline_payload_release(struct panvk_device *dev, struct panvk_priv_bo *bo)
{
   if (!bo)
      return;

   memset(bo->addr.host, 0, 64);
   __atomic_store_n((uint64_t *)bo->addr.host, UINT64_MAX, __ATOMIC_RELEASE);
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

static void
timeline_watcher_init(const void *data)
{
   struct panvk_device *dev = (struct panvk_device *)data;
   mtx_init(&dev->kbase.timeline_watch_lock, mtx_plain);
   u_cnd_monotonic_init(&dev->kbase.timeline_watch_cond);
   list_inithead(&dev->kbase.timeline_watches);
   list_inithead(&dev->kbase.timeline_watch_free);
   dev->kbase.timeline_watch_running = false;
   dev->kbase.timeline_watch_stop = false;
}

static void
timeline_watcher_ready(struct panvk_device *dev)
{
   util_call_once_data(&dev->kbase.timeline_watch_once,
                       timeline_watcher_init, dev);
}

void
panvk_kbase_timeline_device_finish(struct panvk_device *dev)
{
   if (dev->kbase.timeline_watch_once.called) {
      bool running = false;
      mtx_lock(&dev->kbase.timeline_watch_lock);
      dev->kbase.timeline_watch_stop = true;
      p_atomic_inc(&dev->kbase.timeline_watch_gen);
      running = dev->kbase.timeline_watch_running;
      u_cnd_monotonic_broadcast(&dev->kbase.timeline_watch_cond);
      mtx_unlock(&dev->kbase.timeline_watch_lock);

      if (running)
         thrd_join(dev->kbase.timeline_watch_thread, NULL);

      mtx_lock(&dev->kbase.timeline_watch_lock);
      dev->kbase.timeline_watch_running = false;
      list_for_each_entry_safe(struct panvk_kbase_timeline_watch, watch,
                               &dev->kbase.timeline_watch_free, link) {
         list_del(&watch->link);
         free(watch);
      }
      mtx_unlock(&dev->kbase.timeline_watch_lock);
      u_cnd_monotonic_destroy(&dev->kbase.timeline_watch_cond);
      mtx_destroy(&dev->kbase.timeline_watch_lock);
   }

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
   timeline->dev = to_panvk_device(device);
   timeline->current_value = initial_value;
   timeline->pending_value = initial_value;
   timeline->scheduled_value = initial_value;
   timeline->last_signal_queue = NULL;
   timeline->has_gpu_wait = false;
   timeline->error = VK_SUCCESS;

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
   __atomic_store_n((uint64_t *)timeline->payload_bo->addr.host, initial_value,
                    __ATOMIC_RELEASE);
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
      __atomic_store_n(&timeline->error, VK_ERROR_DEVICE_LOST, __ATOMIC_RELEASE);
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

   __atomic_store_n((uint64_t *)timeline->payload_bo->addr.host, value,
                    __ATOMIC_RELEASE);
   panvk_priv_bo_flush(timeline->payload_bo, 0, sizeof(uint64_t));
   pan_kmod_flush_bo_map_syncs(timeline->dev->kmod.dev);

   timeline->current_value = value;
   timeline->pending_value = value;
   timeline->scheduled_value = value;
   timeline->last_signal_queue = NULL;
   timeline_wake_waiters_locked(timeline);
   mtx_unlock(&timeline->mutex);

   /* A host signal has to wake command streams blocked on the payload as well:
    * the GPU never saw this write, so nothing else will. */
   VkResult wake = timeline_notify_gpu(timeline);
   if (wake != VK_SUCCESS) {
      mtx_lock(&timeline->mutex);
      __atomic_store_n(&timeline->error, wake, __ATOMIC_RELEASE);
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
   if (value == 0)
      return VK_SUCCESS;

   const bool pending = (flags & VK_SYNC_WAIT_PENDING) != 0;

   /* Fast path: check live GPU-written payload before sleeping or blocking. */
   uint64_t payload = 0;
   VkResult read_result = timeline_read_payload(timeline, &payload);
   if (read_result != VK_SUCCESS)
      return read_result;
   if (payload >= value) {
      mtx_lock(&timeline->mutex);
      if (payload > timeline->current_value) {
         timeline->current_value = payload;
         timeline_wake_waiters_locked(timeline);
      }
      VkResult result = timeline->error != VK_SUCCESS ? timeline->error :
                                                        VK_SUCCESS;
      mtx_unlock(&timeline->mutex);
      return result;
   }

   /* Non-blocking poll fast path: vk_common_WaitSemaphores(timeout=0) converts
    * timeout=0 to abs_timeout_ns = os_time_get_nano() rather than 0.  Return
    * VK_TIMEOUT lock-free when already expired so high-frequency polls (e.g.
    * Zink batch checks, app frame-pacing polls) never contend on mutexes or
    * wake panvk:tlwatch into busy-spinning. */
   if (!pending &&
       (abs_timeout_ns == 0 ||
        (abs_timeout_ns != UINT64_MAX && os_time_get_nano() >= abs_timeout_ns)) &&
       __atomic_load_n(&timeline->error, __ATOMIC_ACQUIRE) == VK_SUCCESS)
      return VK_TIMEOUT;

   mtx_lock(&timeline->mutex);
   if (payload > timeline->current_value)
      timeline->current_value = payload;
   if (timeline->error != VK_SUCCESS) {
      VkResult result = timeline->error;
      mtx_unlock(&timeline->mutex);
      return result;
   }
   if (timeline_wait_ready(timeline, value, pending)) {
      mtx_unlock(&timeline->mutex);
      return VK_SUCCESS;
   }
   if (abs_timeout_ns == 0 ||
       (abs_timeout_ns != UINT64_MAX && os_time_get_nano() >= abs_timeout_ns)) {
      mtx_unlock(&timeline->mutex);
      return VK_TIMEOUT;
   }

   /* Low-power wait when the target signal is already submitted to the GPU:
    * on AArch64 with ACE-Lite IO_COHERENT payload BOs, arm the exclusive
    * monitor with ldaxr+wfe for up to 2 ms so the CPU sleeps at near-zero
    * power and wakes in < 1 us on the GPU's SYNC_ADD64 cache snoop, avoiding
    * the ~1 ms condvar/timer-slack cliff of the background watcher. */
   if (!pending && timeline->pending_value >= value) {
      static int wfe_disabled_cached = -1;
      int wfe_disabled = p_atomic_read_relaxed(&wfe_disabled_cached);
      if (wfe_disabled < 0) {
         const char *env = getenv("PANVK_KBASE_NO_WFE");
         wfe_disabled = (env && *env && strcmp(env, "0") != 0) ? 1 : 0;
         p_atomic_set(&wfe_disabled_cached, wfe_disabled);
      }
      const bool is_virtio_wfe =
         kbase_kmod_dev_virtio(timeline->dev->kmod.dev) != NULL;
      const bool use_wfe =
         !is_virtio_wfe && !wfe_disabled && timeline->payload_bo &&
         timeline->payload_bo->bo &&
         (timeline->payload_bo->bo->flags & PAN_KMOD_BO_FLAG_IO_COHERENT);
      const void *payload_host = timeline->payload_bo ? timeline->payload_bo->addr.host : NULL;
      mtx_unlock(&timeline->mutex);
      if (is_virtio_wfe) {
         /* On virtio-kbase, timeline_read_payload() performs a synchronous
          * EVENT_IO VM-exit; do one fast check and immediately hand off to
          * the event-driven Host KCPU sync_file watcher instead of spinning. */
         read_result = timeline_read_payload(timeline, &payload);
         if (read_result != VK_SUCCESS)
            return read_result;
         if (payload >= value) {
            mtx_lock(&timeline->mutex);
            if (payload > timeline->current_value) {
               timeline->current_value = payload;
               timeline_wake_waiters_locked(timeline);
            }
            VkResult res = timeline->error != VK_SUCCESS ? timeline->error :
                                                           VK_SUCCESS;
            mtx_unlock(&timeline->mutex);
            return res;
         }
         goto virtio_after_spin;
      }
      uint64_t spin_start = os_time_get_nano();
      uint64_t spin_budget_ns = use_wfe ? 2000000ull : 150000ull;
      uint64_t spin_limit = spin_start + spin_budget_ns;
      if (abs_timeout_ns < spin_limit)
         spin_limit = abs_timeout_ns;
      uint32_t spin_iter = 0;
#if defined(__aarch64__)
      if (spin_start && spin_start < spin_limit) {
         uint64_t rem_ns = spin_limit - spin_start;
         uint64_t frq = kbase_arch_cntfrq();
         uint64_t spin_ticks = ((__uint128_t)rem_ns * frq) / 1000000000ull;
         uint64_t wfe_min_ticks = (100ull * frq) / 1000000ull;
         uint64_t cur_ticks = kbase_arch_cntvct();
         uint64_t deadline_ticks = cur_ticks + (spin_ticks ? spin_ticks : 1ull);
         while (cur_ticks < deadline_ticks) {
            read_result = timeline_read_payload(timeline, &payload);
            if (read_result != VK_SUCCESS)
               return read_result;
            if (payload >= value) {
               mtx_lock(&timeline->mutex);
               if (payload > timeline->current_value) {
                  timeline->current_value = payload;
                  timeline_wake_waiters_locked(timeline);
               }
               VkResult res = timeline->error != VK_SUCCESS ? timeline->error :
                                                              VK_SUCCESS;
               mtx_unlock(&timeline->mutex);
               return res;
            }
            if (use_wfe && payload_host &&
                (deadline_ticks - cur_ticks) >= wfe_min_ticks) {
               uint64_t observed;
               __asm__ volatile(
                  "sevl\n"
                  "wfe\n"
                  "ldaxr %0, [%1]\n"
                  : "=&r"(observed)
                  : "r"(payload_host)
                  : "memory");
               if (observed < value &&
                   !__atomic_load_n(
                      (const uint32_t *)((const uint8_t *)payload_host + 8),
                      __ATOMIC_RELAXED)) {
                  __asm__ volatile("wfe" ::: "memory");
               } else {
                  __asm__ volatile("clrex" ::: "memory");
               }
               cur_ticks = kbase_arch_cntvct();
            } else {
               kbase_spin_backoff(spin_iter);
               if ((++spin_iter & 7u) == 0)
                  cur_ticks = kbase_arch_cntvct();
            }
         }
      }
#else
      uint64_t now = spin_start;
      while (spin_start && now && now < spin_limit) {
         read_result = timeline_read_payload(timeline, &payload);
         if (read_result != VK_SUCCESS)
            return read_result;
         if (payload >= value) {
            mtx_lock(&timeline->mutex);
            if (payload > timeline->current_value) {
               timeline->current_value = payload;
               timeline_wake_waiters_locked(timeline);
            }
            VkResult res = timeline->error != VK_SUCCESS ? timeline->error :
                                                           VK_SUCCESS;
            mtx_unlock(&timeline->mutex);
            return res;
         }
         thrd_yield();
         if ((++spin_iter & 15u) == 0)
            now = os_time_get_nano();
      }
#endif
   virtio_after_spin:
      mtx_lock(&timeline->mutex);
      if (timeline->error != VK_SUCCESS) {
         VkResult res = timeline->error;
         mtx_unlock(&timeline->mutex);
         return res;
      }
      if (timeline_wait_ready(timeline, value, pending)) {
         mtx_unlock(&timeline->mutex);
         return VK_SUCCESS;
      }
      if (abs_timeout_ns != UINT64_MAX && os_time_get_nano() >= abs_timeout_ns) {
         mtx_unlock(&timeline->mutex);
         return VK_TIMEOUT;
      }
   }

   p_atomic_inc(&timeline->waiter_count);
   if (timeline->watcher_count) {
      /* Wake the watcher immediately if it went into low-CPU idle sleep while
       * no waiters were present. */
      struct panvk_device *dev = timeline->dev;
      mtx_unlock(&timeline->mutex);
      mtx_lock(&dev->kbase.timeline_watch_lock);
      p_atomic_inc(&dev->kbase.timeline_watch_gen);
      u_cnd_monotonic_signal(&dev->kbase.timeline_watch_cond);
      mtx_unlock(&dev->kbase.timeline_watch_lock);
      mtx_lock(&timeline->mutex);
   }
   VkResult result = VK_TIMEOUT;
   for (;;) {
      if (timeline->error != VK_SUCCESS) {
         result = timeline->error;
         break;
      }
      if (timeline_wait_ready(timeline, value, pending)) {
         result = VK_SUCCESS;
         break;
      }
      if (abs_timeout_ns == UINT64_MAX) {
         u_cnd_monotonic_wait(&timeline->cond, &timeline->mutex);
         continue;
      }

      uint64_t now = os_time_get_nano();
      if (now >= abs_timeout_ns) {
         result = VK_TIMEOUT;
         break;
      }

      uint64_t wait_until = abs_timeout_ns;
      if (wait_until > (uint64_t)INT64_MAX)
         wait_until = (uint64_t)INT64_MAX;
      struct timespec abs_ts;
      timespec_from_nsec(&abs_ts, wait_until);
      int ret = u_cnd_monotonic_timedwait(&timeline->cond, &timeline->mutex,
                                          &abs_ts);
      if (ret == thrd_timedout) {
         if (timeline->error != VK_SUCCESS)
            result = timeline->error;
         else if (timeline_wait_ready(timeline, value, pending))
            result = VK_SUCCESS;
         else if (os_time_get_nano() >= abs_timeout_ns)
            result = VK_TIMEOUT;
         else
            continue;
         break;
      }
   }

   assert(p_atomic_read(&timeline->waiter_count) > 0);
   if (p_atomic_dec_zero(&timeline->waiter_count))
      u_cnd_monotonic_broadcast(&timeline->cond);
   mtx_unlock(&timeline->mutex);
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
      .previous_queue = timeline->last_signal_queue,
      .address = timeline->payload_bo->addr.dev,
      .previous_value = timeline->scheduled_value,
      .value = value,
      .add_value = value - timeline->scheduled_value,
      .previous_done = timeline->current_value >= timeline->scheduled_value,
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
   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(sync);
   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS || !timeline->payload_bo) {
      VkResult result = timeline->error != VK_SUCCESS ? timeline->error :
                                                        VK_ERROR_DEVICE_LOST;
      mtx_unlock(&timeline->mutex);
      return result;
   }
   timeline->has_gpu_wait = true;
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
   __atomic_store_n(&timeline->error, VK_ERROR_DEVICE_LOST, __ATOMIC_RELEASE);
   timeline_wake_waiters_locked(timeline);
   mtx_unlock(&timeline->mutex);
}

static void
timeline_watch_recycle(struct panvk_device *dev,
                       struct panvk_kbase_timeline_watch *watch)
{
   mtx_lock(&dev->kbase.timeline_watch_lock);
   if (dev->kbase.timeline_watch_stop) {
      mtx_unlock(&dev->kbase.timeline_watch_lock);
      free(watch);
      return;
   }
   list_addtail(&watch->link, &dev->kbase.timeline_watch_free);
   mtx_unlock(&dev->kbase.timeline_watch_lock);
}

static void
timeline_watch_finish(struct panvk_kbase_timeline_watch *watch,
                      VkResult result)
{
   struct panvk_kbase_timeline_sync *timeline = watch->sync;
   struct panvk_device *dev = timeline->dev;
   bool need_gpu_wake = false;

   if (result == VK_SUCCESS) {
      uint64_t payload;
      result = timeline_read_payload(timeline, &payload);
      if (result == VK_SUCCESS) {
         mtx_lock(&timeline->mutex);
         timeline->current_value = MAX2(timeline->current_value, payload);
         need_gpu_wake = timeline->has_gpu_wait;
         if (timeline->current_value < watch->value)
            result = VK_ERROR_DEVICE_LOST;
         if (result == VK_SUCCESS)
            timeline_wake_waiters_locked(timeline);
         else
            __atomic_store_n(&timeline->error, result, __ATOMIC_RELEASE);
         mtx_unlock(&timeline->mutex);
      }

      if (result == VK_SUCCESS && need_gpu_wake) {
         VkResult wake = timeline_notify_gpu(timeline);
         if (wake != VK_SUCCESS)
            result = wake;
      }
   }

   mtx_lock(&timeline->mutex);
   if (result != VK_SUCCESS) {
      __atomic_store_n(&timeline->error, result, __ATOMIC_RELEASE);
      timeline_wake_waiters_locked(timeline);
   }
   assert(timeline->watcher_count > 0);
   timeline->watcher_count--;
   if (timeline->watcher_count == 0)
      timeline->last_signal_queue = NULL;
   u_cnd_monotonic_broadcast(&timeline->cond);
   mtx_unlock(&timeline->mutex);

   for (uint32_t i = 0; i < watch->count; i++)
      kbase_csf_queue_unref(watch->queues[i]);
   timeline_watch_recycle(dev, watch);
}

static int
timeline_watcher_main(void *data)
{
   struct panvk_device *dev = data;
   u_thread_setname("panvk:tlwatch");

   struct list_head pending;
   struct list_head done;
   list_inithead(&pending);
   list_inithead(&done);

   const bool is_virtio =
      kbase_kmod_dev_virtio(dev->kmod.dev) != NULL;
   uint64_t seen_gen = 0;
   uint64_t spin_start_ns = 0;
   uint64_t sleep_ns = is_virtio ? 250000ull : 50000ull;
   uint64_t now = 0;
   uint32_t spin_iter = 0;

   for (;;) {
      if (list_is_empty(&pending) ||
          p_atomic_read(&dev->kbase.timeline_watch_gen) != seen_gen) {
         mtx_lock(&dev->kbase.timeline_watch_lock);
         while (list_is_empty(&pending) &&
                list_is_empty(&dev->kbase.timeline_watches) &&
                !dev->kbase.timeline_watch_stop) {
            spin_start_ns = 0;
            sleep_ns = 50000ull;
            dev->kbase.timeline_watch_idle = true;
            u_cnd_monotonic_wait(&dev->kbase.timeline_watch_cond,
                                 &dev->kbase.timeline_watch_lock);
            dev->kbase.timeline_watch_idle = false;
         }
         if (list_is_empty(&pending) &&
             list_is_empty(&dev->kbase.timeline_watches) &&
             dev->kbase.timeline_watch_stop) {
            mtx_unlock(&dev->kbase.timeline_watch_lock);
            return 0;
         }
         if (!list_is_empty(&dev->kbase.timeline_watches)) {
            list_splicetail(&dev->kbase.timeline_watches, &pending);
            list_inithead(&dev->kbase.timeline_watches);
            spin_start_ns = 0;
            sleep_ns = 50000ull;
            spin_iter = 0;
         }
         seen_gen = p_atomic_read(&dev->kbase.timeline_watch_gen);
         mtx_unlock(&dev->kbase.timeline_watch_lock);
         now = os_time_get_nano();
      }

      bool needs_fast_spin = false;
      list_for_each_entry_safe(struct panvk_kbase_timeline_watch, watch,
                               &pending, link) {
         uint64_t timeout = 0;
         /* Preserve kbase_csf_wait's 500ms stalled-kick recovery safety net on
          * native kbase; on virtio-kbase, short timeouts must not arm Host KCPU
          * fences repeatedly. */
         if (!is_virtio && now && watch->last_rekick_ns &&
             now - watch->last_rekick_ns >= 500000000ull) {
            timeout = now + 1000000ull;
            watch->last_rekick_ns = now;
         } else if (is_virtio &&
                    (p_atomic_read(&watch->sync->waiter_count) > 0 ||
                     p_atomic_read(&watch->sync->has_gpu_wait)) &&
                    pending.next == &watch->link &&
                    pending.prev == &watch->link) {
            /* Single active waited watch on virtio-kbase: use event-driven
             * Host KCPU sync_file fence (5 ms chunk) instead of 250 us
             * timer-slack polling. */
            uint64_t tnow = os_time_get_nano();
            if (tnow)
               timeout = tnow + 5000000ull;
         }
         int ret = kbase_csf_wait(watch->queues, watch->count, watch->targets,
                                  timeout);
         if (ret != 0) {
            list_del(&watch->link);
            watch->result = ret == 1 ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
            list_addtail(&watch->link, &done);
         } else if (p_atomic_read(&watch->sync->waiter_count) > 0 ||
                    p_atomic_read(&watch->sync->has_gpu_wait)) {
            needs_fast_spin = true;
         }
      }

      bool made_progress = !list_is_empty(&done);
      list_for_each_entry_safe(struct panvk_kbase_timeline_watch, watch,
                               &done, link) {
         list_del(&watch->link);
         timeline_watch_finish(watch, watch->result);
      }

      if (list_is_empty(&pending)) {
         spin_start_ns = 0;
         sleep_ns = 50000ull;
         spin_iter = 0;
         continue;
      }

      if (made_progress && needs_fast_spin) {
         spin_start_ns = 0;
         sleep_ns = 50000ull;
         spin_iter = 0;
         continue;
      }

      if (needs_fast_spin && !is_virtio) {
         if (!spin_start_ns) {
            now = os_time_get_nano();
            spin_start_ns = now;
            spin_iter = 0;
         } else if ((++spin_iter & 15u) == 0) {
            now = os_time_get_nano();
         }

         if (now && now - spin_start_ns < 200000ull) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#else
            thrd_yield();
#endif
            continue;
         }
      }

      /* Long-running, host-blocked, or no-waiter stream: sleep on condvar so
       * we don't burn a big CPU core or thrash seqno_map cachelines while the
       * app thread submits frames.  Waiters or teardown wake us immediately. */
      mtx_lock(&dev->kbase.timeline_watch_lock);
      if (p_atomic_read(&dev->kbase.timeline_watch_gen) != seen_gen &&
          needs_fast_spin) {
         spin_start_ns = 0;
         sleep_ns = 50000ull;
         spin_iter = 0;
      } else if (!dev->kbase.timeline_watch_stop) {
         uint64_t wait_dur = needs_fast_spin
            ? (is_virtio ? 250000ull : sleep_ns)
            : 500000ull;
         now = os_time_get_nano();
         uint64_t wakeup_ns = now + wait_dur;
         struct timespec abs_ts;
         timespec_from_nsec(&abs_ts, wakeup_ns);
         u_cnd_monotonic_timedwait(&dev->kbase.timeline_watch_cond,
                                   &dev->kbase.timeline_watch_lock, &abs_ts);
         if (needs_fast_spin && sleep_ns < 100000ull)
            sleep_ns = MIN2(sleep_ns * 2, 100000ull);
         now = os_time_get_nano();
      }
      mtx_unlock(&dev->kbase.timeline_watch_lock);
   }
}

static VkResult
timeline_watcher_ensure_started(struct panvk_device *dev)
{
   timeline_watcher_ready(dev);

   mtx_lock(&dev->kbase.timeline_watch_lock);
   if (dev->kbase.timeline_watch_stop) {
      mtx_unlock(&dev->kbase.timeline_watch_lock);
      return VK_ERROR_DEVICE_LOST;
   }
   if (!dev->kbase.timeline_watch_running) {
      if (thrd_create(&dev->kbase.timeline_watch_thread, timeline_watcher_main,
                      dev) != thrd_success) {
         mtx_unlock(&dev->kbase.timeline_watch_lock);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      dev->kbase.timeline_watch_running = true;
   }
   mtx_unlock(&dev->kbase.timeline_watch_lock);
   return VK_SUCCESS;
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

   struct panvk_kbase_timeline_sync *timeline = to_timeline_sync(signal->sync);
   struct panvk_device *dev = timeline->dev;

   VkResult start_res = timeline_watcher_ensure_started(dev);
   if (start_res != VK_SUCCESS) {
      panvk_kbase_timeline_fail_signal(signal->sync);
      return start_res;
   }

   struct panvk_kbase_timeline_watch *watch = NULL;
   mtx_lock(&dev->kbase.timeline_watch_lock);
   if (!list_is_empty(&dev->kbase.timeline_watch_free)) {
      watch = list_first_entry(&dev->kbase.timeline_watch_free,
                               struct panvk_kbase_timeline_watch, link);
      list_del(&watch->link);
   }
   mtx_unlock(&dev->kbase.timeline_watch_lock);

   if (!watch) {
      watch = calloc(1, sizeof(*watch));
      if (!watch) {
         panvk_kbase_timeline_fail_signal(signal->sync);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
   }

   list_inithead(&watch->link);
   watch->sync = timeline;
   watch->count = count;
   watch->value = signal->value;
   watch->last_rekick_ns = os_time_get_nano();
   watch->result = VK_SUCCESS;
   for (uint32_t i = 0; i < count; i++) {
      watch->queues[i] = queues[i];
      kbase_csf_queue_ref(queues[i]);
      watch->targets[i] = targets[i];
   }

   mtx_lock(&timeline->mutex);
   if (timeline->error != VK_SUCCESS) {
      VkResult result = timeline->error;
      mtx_unlock(&timeline->mutex);
      for (uint32_t i = 0; i < count; i++)
         kbase_csf_queue_unref(watch->queues[i]);
      timeline_watch_recycle(dev, watch);
      return result;
   }
   timeline->pending_value = MAX2(timeline->pending_value, signal->value);
   timeline->last_signal_queue = count == 1 ? queues[0] : NULL;
   timeline->watcher_count++;
   timeline_wake_waiters_locked(timeline);
   bool urgent = p_atomic_read(&timeline->waiter_count) > 0 ||
                 p_atomic_read(&timeline->has_gpu_wait);
   mtx_unlock(&timeline->mutex);

   mtx_lock(&dev->kbase.timeline_watch_lock);
   list_addtail(&watch->link, &dev->kbase.timeline_watches);
   p_atomic_inc(&dev->kbase.timeline_watch_gen);
   if (dev->kbase.timeline_watch_idle || urgent)
      u_cnd_monotonic_signal(&dev->kbase.timeline_watch_cond);
   mtx_unlock(&dev->kbase.timeline_watch_lock);
   return VK_SUCCESS;
}
