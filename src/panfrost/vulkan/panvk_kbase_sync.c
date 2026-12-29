/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2026 Google LLC
 * Copyright © 2026 Arm Ltd.
 *
 * Derived from tu_device.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_sync.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/cnd_monotonic.h"
#include "util/os_file.h"
#include "util/os_time.h"
#include "util/timespec.h"
#include "vk_device.h"

#define KBASE_SYNC_WAIT_SLICE_NS  20000000ull
#define KBASE_SYNC_PAUSE_SLICE_NS 1000000ull
#define KBASE_SYNC_MAX_TARGETS 64
#define KBASE_COMPLETION_POOL_INLINE_TARGETS 4u
#define KBASE_COMPLETION_POOL_MAX_ENTRIES 64u

struct panvk_kbase_completion {
   struct panvk_kbase_completion_ops ops;
   void *data;
   struct panvk_kbase_completion *next_free;
   uint32_t refcount;
   uint32_t target_count;
   uint32_t capacity;
   bool resolving;
   VkResult result;
   uint64_t targets[];
};

struct panvk_kbase_sync {
   struct vk_sync base;
   struct panvk_kbase_completion *completion;
   uint64_t generation;
   bool signaled;
};

static struct {
   once_flag once;
   mtx_t mutex;
   struct u_cnd_monotonic cond;
   struct panvk_kbase_completion *free_pool;
   uint32_t free_pool_count;
   uint32_t waiters;
   uint64_t sequence;
   int status;
   bool log_syncs;
   bool pool_enabled;
} sync_domain = {
   .once = ONCE_FLAG_INIT,
   .status = thrd_error,
};

static void
kbase_sync_domain_init(void)
{
   int ret = mtx_init(&sync_domain.mutex, mtx_plain);
   if (ret != thrd_success)
      return;
   ret = u_cnd_monotonic_init(&sync_domain.cond);
   if (ret != thrd_success) {
      mtx_destroy(&sync_domain.mutex);
      return;
   }
   const char *log_env = getenv("PANVK_KBASE_LOG_SYNCS");
   sync_domain.log_syncs = log_env && !strcmp(log_env, "1");
   const char *pool_env = getenv("PANVK_KBASE_COMPLETION_POOL");
   sync_domain.pool_enabled = !(pool_env && !strcmp(pool_env, "0"));
   sync_domain.status = thrd_success;
}

static struct panvk_kbase_sync *
to_kbase_sync(struct vk_sync *sync)
{
   assert(sync->type == &panvk_kbase_sync_type);
   return container_of(sync, struct panvk_kbase_sync, base);
}

static void
kbase_sync_notify_locked(void)
{
   sync_domain.sequence++;
   if (sync_domain.waiters > 0)
      u_cnd_monotonic_broadcast(&sync_domain.cond);
}

static struct panvk_kbase_completion *
kbase_completion_unref_locked(struct panvk_kbase_completion *completion)
{
   if (!completion)
      return NULL;
   assert(completion->refcount > 0);
   return --completion->refcount == 0 ? completion : NULL;
}

static void
kbase_completion_free(struct panvk_kbase_completion *completion)
{
   if (!completion)
      return;
   completion->ops.release(completion->data);
   if (sync_domain.pool_enabled &&
       completion->capacity == KBASE_COMPLETION_POOL_INLINE_TARGETS) {
      mtx_lock(&sync_domain.mutex);
      if (sync_domain.free_pool_count < KBASE_COMPLETION_POOL_MAX_ENTRIES) {
         completion->next_free = sync_domain.free_pool;
         sync_domain.free_pool = completion;
         sync_domain.free_pool_count++;
         mtx_unlock(&sync_domain.mutex);
         return;
      }
      mtx_unlock(&sync_domain.mutex);
   }
   free(completion);
}

static VkResult
kbase_sync_init(UNUSED struct vk_device *device, struct vk_sync *sync,
                 uint64_t initial_value)
{
   call_once(&sync_domain.once, kbase_sync_domain_init);
   if (sync_domain.status != thrd_success)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct panvk_kbase_sync *ks = to_kbase_sync(sync);
   ks->completion = NULL;
   ks->generation = 0;
   ks->signaled = initial_value != 0;
   return VK_SUCCESS;
}

static void
kbase_sync_finish(UNUSED struct vk_device *device, struct vk_sync *sync)
{
   struct panvk_kbase_sync *ks = to_kbase_sync(sync);
   mtx_lock(&sync_domain.mutex);
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(ks->completion);
   ks->completion = NULL;
   ks->signaled = false;
   ks->generation++;
   kbase_sync_notify_locked();
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);
}

static VkResult
kbase_sync_replace(struct vk_sync *sync, bool signaled,
                     struct panvk_kbase_completion *completion)
{
   struct panvk_kbase_sync *ks = to_kbase_sync(sync);
   mtx_lock(&sync_domain.mutex);
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(ks->completion);
   ks->completion = completion;
   ks->signaled = signaled;
   ks->generation++;
   kbase_sync_notify_locked();
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);
   return VK_SUCCESS;
}

static VkResult
kbase_sync_signal(UNUSED struct vk_device *device, struct vk_sync *sync,
                   UNUSED uint64_t value)
{
   return kbase_sync_replace(sync, true, NULL);
}

static VkResult
kbase_sync_reset(UNUSED struct vk_device *device, struct vk_sync *sync)
{
   return kbase_sync_replace(sync, false, NULL);
}

VkResult
panvk_kbase_completion_prepare(const struct panvk_kbase_completion_ops *ops,
                                void *data, uint32_t target_count,
                                const uint64_t *targets,
                                struct panvk_kbase_completion **out)
{
   if (out)
      *out = NULL;
   if (!out || !ops || !ops->wait || !ops->retain || !ops->release || !targets ||
       target_count == 0 || target_count > KBASE_SYNC_MAX_TARGETS)
      return VK_ERROR_UNKNOWN;
   call_once(&sync_domain.once, kbase_sync_domain_init);
   if (sync_domain.status != thrd_success)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct panvk_kbase_completion *completion = NULL;
   uint32_t alloc_cap = target_count <= KBASE_COMPLETION_POOL_INLINE_TARGETS
                           ? KBASE_COMPLETION_POOL_INLINE_TARGETS
                           : target_count;
   if (sync_domain.pool_enabled &&
       alloc_cap == KBASE_COMPLETION_POOL_INLINE_TARGETS) {
      mtx_lock(&sync_domain.mutex);
      if (sync_domain.free_pool) {
         completion = sync_domain.free_pool;
         sync_domain.free_pool = completion->next_free;
         sync_domain.free_pool_count--;
      }
      mtx_unlock(&sync_domain.mutex);
   }
   if (!completion) {
      completion =
         calloc(1, sizeof(*completion) + alloc_cap * sizeof(*targets));
      if (!completion)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   } else {
      completion->next_free = NULL;
      completion->resolving = false;
   }
   completion->ops = *ops;
   completion->data = data;
   completion->refcount = 1;
   completion->target_count = target_count;
   completion->capacity = alloc_cap;
   completion->result = VK_NOT_READY;
   memcpy(completion->targets, targets, target_count * sizeof(*targets));
   completion->ops.retain(data);
   *out = completion;
   return VK_SUCCESS;
}

void
panvk_kbase_completion_ref(struct panvk_kbase_completion *completion)
{
   assert(completion);
   mtx_lock(&sync_domain.mutex);
   assert(completion->refcount > 0 && completion->refcount != UINT32_MAX);
   completion->refcount++;
   mtx_unlock(&sync_domain.mutex);
}

void
panvk_kbase_completion_unref(struct panvk_kbase_completion *completion)
{
   if (!completion)
      return;
   mtx_lock(&sync_domain.mutex);
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(completion);
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);
}

void
panvk_kbase_completion_commit_many(uint32_t count, struct vk_sync *const *syncs,
                                   struct panvk_kbase_completion **completions)
{
   assert(count <= KBASE_SYNC_MAX_TARGETS);
   struct panvk_kbase_completion *dead[KBASE_SYNC_MAX_TARGETS];
   mtx_lock(&sync_domain.mutex);
   for (uint32_t i = 0; i < count; i++) {
      assert(syncs[i] && syncs[i]->type == &panvk_kbase_sync_type);
      assert(completions[i]);
      for (uint32_t j = 0; j < i; j++)
         assert(syncs[j] != syncs[i]);
      struct panvk_kbase_sync *ks = to_kbase_sync(syncs[i]);
      dead[i] = kbase_completion_unref_locked(ks->completion);
      ks->completion = completions[i];
      ks->signaled = false;
      ks->generation++;
      completions[i] = NULL;
   }
   if (count)
      kbase_sync_notify_locked();
   mtx_unlock(&sync_domain.mutex);
   for (uint32_t i = 0; i < count; i++)
      kbase_completion_free(dead[i]);
}

VkResult
panvk_kbase_sync_set_pending(struct vk_sync *sync,
                              const struct panvk_kbase_completion_ops *ops,
                              void *data, uint32_t target_count,
                              const uint64_t *targets)
{
   if (!sync || sync->type != &panvk_kbase_sync_type)
      return VK_ERROR_UNKNOWN;
   struct panvk_kbase_completion *completion = NULL;
   VkResult result =
      panvk_kbase_completion_prepare(ops, data, target_count, targets, &completion);
   if (result != VK_SUCCESS)
      return result;
   panvk_kbase_completion_commit_many(1, &sync, &completion);
   return VK_SUCCESS;
}

static VkResult
kbase_sync_move(UNUSED struct vk_device *device, struct vk_sync *dst,
                 struct vk_sync *src)
{
   if (dst == src)
      return VK_SUCCESS;
   struct panvk_kbase_sync *to = to_kbase_sync(dst);
   struct panvk_kbase_sync *from = to_kbase_sync(src);
   mtx_lock(&sync_domain.mutex);
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(to->completion);
   to->completion = from->completion;
   to->signaled = from->signaled;
   to->generation++;
   from->completion = NULL;
   from->signaled = false;
   from->generation++;
   kbase_sync_notify_locked();
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);
   return VK_SUCCESS;
}

static uint64_t
kbase_sync_slice(uint64_t deadline)
{
   if (deadline == 0)
      return 0;
   uint64_t now = os_time_get_nano();
   uint64_t slice = now > UINT64_MAX - KBASE_SYNC_WAIT_SLICE_NS ? UINT64_MAX :
                       now + KBASE_SYNC_WAIT_SLICE_NS;
   return MIN2(deadline, slice);
}

static VkResult
kbase_sync_probe(struct vk_sync *sync, enum vk_sync_wait_flags flags,
                  uint64_t deadline, bool slice_deadline, bool retry_stale)
{
   struct panvk_kbase_sync *ks = to_kbase_sync(sync);
   mtx_lock(&sync_domain.mutex);
   struct panvk_kbase_completion *completion = ks->completion;
   if (ks->signaled) {
      mtx_unlock(&sync_domain.mutex);
      return VK_SUCCESS;
   }
   if (!completion) {
      mtx_unlock(&sync_domain.mutex);
      return VK_NOT_READY;
   }
   if (completion->result != VK_NOT_READY) {
      VkResult result = completion->result;
      mtx_unlock(&sync_domain.mutex);
      return result;
   }
   if (flags & VK_SYNC_WAIT_PENDING) {
      mtx_unlock(&sync_domain.mutex);
      return VK_SUCCESS;
   }
   if (completion->resolving) {
      mtx_unlock(&sync_domain.mutex);
      return VK_NOT_READY;
   }

   uint64_t generation = ks->generation;
   completion->refcount++;
   completion->resolving = true;
   mtx_unlock(&sync_domain.mutex);

   /* First perform a zero-timeout lockless probe so already-retired GPU work
    * completes with zero clock_gettime() calls; only compute the monotonic
    * wait slice if the completion is genuinely still in flight. */
   VkResult result = VK_TIMEOUT;
   if (deadline && completion->ops.describe) {
      result = completion->ops.wait(completion->data, completion->target_count,
                                    completion->targets, 0);
   }
   if (result == VK_TIMEOUT) {
      uint64_t wait_deadline =
         slice_deadline ? kbase_sync_slice(deadline) : deadline;
      result = completion->ops.wait(completion->data, completion->target_count,
                                    completion->targets, wait_deadline);
   }
   if (result != VK_SUCCESS && result != VK_TIMEOUT && result >= 0)
      result = VK_ERROR_UNKNOWN;

   mtx_lock(&sync_domain.mutex);
   completion->resolving = false;
   if (result != VK_TIMEOUT) {
      completion->result = result;
      kbase_sync_notify_locked();
   }
   bool stale = ks->completion != completion || ks->generation != generation;
   if (stale)
      result = VK_NOT_READY;
   else if (result == VK_TIMEOUT)
      result = VK_NOT_READY;
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(completion);
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);
   if (stale && retry_stale)
      return kbase_sync_probe(sync, flags, 0, false, false);
   return result;
}

/* A binary semaphore that a submit signalled carries the (queue, target) pairs
 * whose retirement makes it signaled.  Those targets are queue seqno cells, so
 * the same {address, value} pair the encoder already polls for a timeline
 * payload describes them too; see the header for the return contract.  The
 * generation check mirrors kbase_sync_probe: a completion that was replaced
 * while we read it would make the described targets meaningless, and a host
 * wait is always a safe answer. */
VkResult
panvk_kbase_sync_describe_wait(struct vk_sync *sync,
                                struct panvk_kbase_timeline_wait *out,
                                uint32_t cap, uint32_t *count)
{
   if (!sync || sync->type != &panvk_kbase_sync_type || !out || !cap || !count)
      return VK_ERROR_UNKNOWN;
   *count = 0;

   struct panvk_kbase_sync *ks = to_kbase_sync(sync);
   mtx_lock(&sync_domain.mutex);
   if (ks->signaled) {
      mtx_unlock(&sync_domain.mutex);
      return VK_SUCCESS;
   }
   struct panvk_kbase_completion *completion = ks->completion;
   if (completion && completion->result == VK_SUCCESS) {
      mtx_unlock(&sync_domain.mutex);
      return VK_SUCCESS;
   }
   uint64_t generation = ks->generation;
   if (completion)
      completion->refcount++;
   mtx_unlock(&sync_domain.mutex);

   if (!completion)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   uint32_t described = 0;
   bool ok = completion->ops.describe &&
             completion->ops.describe(completion->data, completion->target_count,
                                      completion->targets, out, cap, &described);

   mtx_lock(&sync_domain.mutex);
   bool stale = ks->completion != completion || ks->generation != generation;
   struct panvk_kbase_completion *dead =
      kbase_completion_unref_locked(completion);
   mtx_unlock(&sync_domain.mutex);
   kbase_completion_free(dead);

   if (!ok || stale || !described || described > cap)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   *count = described;
   return VK_SUCCESS;
}

static uint64_t
kbase_sync_sequence(void)
{
   mtx_lock(&sync_domain.mutex);
   uint64_t sequence = sync_domain.sequence;
   mtx_unlock(&sync_domain.mutex);
   return sequence;
}

static uint64_t
kbase_sync_pause_slice(uint64_t deadline)
{
   if (deadline == 0)
      return 0;
   uint64_t now = os_time_get_nano();
   uint64_t slice = now > UINT64_MAX - KBASE_SYNC_PAUSE_SLICE_NS ? UINT64_MAX :
                       now + KBASE_SYNC_PAUSE_SLICE_NS;
   return MIN2(deadline, slice);
}

static VkResult
kbase_sync_pause(uint64_t sequence, uint64_t deadline)
{
   mtx_lock(&sync_domain.mutex);
   if (sync_domain.sequence == sequence) {
      struct timespec timeout;
      timespec_from_nsec(&timeout, kbase_sync_pause_slice(deadline));
      sync_domain.waiters++;
      int ret = u_cnd_monotonic_timedwait(&sync_domain.cond,
                                          &sync_domain.mutex, &timeout);
      sync_domain.waiters--;
      if (ret != thrd_success && ret != thrd_timedout) {
         mtx_unlock(&sync_domain.mutex);
         return VK_ERROR_UNKNOWN;
      }
   }
   mtx_unlock(&sync_domain.mutex);
   return VK_SUCCESS;
}

static bool
kbase_sync_expired(uint64_t deadline)
{
   return deadline != UINT64_MAX &&
          (deadline == 0 || (uint64_t)os_time_get_nano() >= deadline);
}

static VkResult
kbase_sync_wait(struct vk_device *device, struct vk_sync *sync,
                 UNUSED uint64_t value, enum vk_sync_wait_flags flags,
                 uint64_t deadline)
{
   if (flags & ~(VK_SYNC_WAIT_PENDING | VK_SYNC_WAIT_ANY))
      return VK_ERROR_UNKNOWN;
   while (true) {
      if (device && vk_device_is_lost(device))
         return VK_ERROR_DEVICE_LOST;
      uint64_t sequence = kbase_sync_sequence();
      VkResult result =
         kbase_sync_probe(sync, flags, deadline, true, true);
      if (result != VK_NOT_READY)
         return result;
      if (kbase_sync_expired(deadline))
         return VK_TIMEOUT;
      result = kbase_sync_pause(sequence, deadline);
      if (result != VK_SUCCESS)
         return result;
   }
}

static VkResult
kbase_sync_wait_many(struct vk_device *device, uint32_t count,
                      const struct vk_sync_wait *waits,
                      enum vk_sync_wait_flags flags, uint64_t deadline)
{
   if (count == 0)
      return VK_SUCCESS;
   if (!waits || (flags & ~(VK_SYNC_WAIT_PENDING | VK_SYNC_WAIT_ANY)))
      return VK_ERROR_UNKNOWN;
   if (!(flags & VK_SYNC_WAIT_ANY)) {
      for (uint32_t i = 0; i < count; i++) {
         VkResult result = kbase_sync_wait(device, waits[i].sync,
                                            waits[i].wait_value, flags, deadline);
         if (result != VK_SUCCESS)
            return result;
      }
      return VK_SUCCESS;
   }

   while (true) {
      if (device && vk_device_is_lost(device))
         return VK_ERROR_DEVICE_LOST;
      uint64_t sequence = kbase_sync_sequence();
      for (uint32_t i = 0; i < count; i++) {
         VkResult result =
            kbase_sync_probe(waits[i].sync, flags, 0, false, true);
         if (result != VK_NOT_READY)
            return result;
      }
      if (kbase_sync_expired(deadline))
         return VK_TIMEOUT;
      VkResult result = kbase_sync_pause(sequence, deadline);
      if (result != VK_SUCCESS)
         return result;
   }
}

struct kbase_sync_file_waiter {
   int fd;
};

static int
kbase_sync_file_poll_timeout(uint64_t deadline)
{
   if (!deadline)
      return 0;
   if (deadline == UINT64_MAX)
      return -1;

   uint64_t now = os_time_get_nano();
   if (deadline <= now)
      return 0;

   uint64_t remaining = deadline - now;
   uint64_t timeout_ms = remaining / 1000000ull +
                         !!(remaining % 1000000ull);
   return timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms;
}

static VkResult
kbase_sync_file_wait(void *data, UNUSED uint32_t target_count,
                     UNUSED const uint64_t *targets, uint64_t deadline)
{
   struct kbase_sync_file_waiter *waiter = data;
   if (waiter->fd < 0)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   while (true) {
      struct pollfd pfd = {
         .fd = waiter->fd,
         .events = POLLIN | POLLERR | POLLHUP,
      };
      int ret = poll(&pfd, 1, kbase_sync_file_poll_timeout(deadline));
      if (ret > 0) {
         if (pfd.revents & POLLNVAL)
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
         if (pfd.revents & (POLLERR | POLLHUP))
            return VK_ERROR_DEVICE_LOST;
         if (pfd.revents & POLLIN)
            return VK_SUCCESS;
         return VK_ERROR_UNKNOWN;
      }
      if (!ret)
         return VK_TIMEOUT;
      if (errno != EINTR && errno != EAGAIN)
         return VK_ERROR_UNKNOWN;
   }
}

static void
kbase_sync_file_waiter_retain(UNUSED void *data)
{
}

static void
kbase_sync_file_waiter_release(void *data)
{
   struct kbase_sync_file_waiter *waiter = data;
   if (waiter->fd >= 0)
      close(waiter->fd);
   free(waiter);
}

static const struct panvk_kbase_completion_ops
kbase_sync_file_completion_ops = {
   .wait = kbase_sync_file_wait,
   .retain = kbase_sync_file_waiter_retain,
   .release = kbase_sync_file_waiter_release,
};

static VkResult
kbase_sync_import_sync_file(UNUSED struct vk_device *device,
                            struct vk_sync *sync, int sync_file)
{
   if (sync_file < 0)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   int fd = os_dupfd_cloexec(sync_file);
   if (fd < 0)
      return errno == EBADF ? VK_ERROR_INVALID_EXTERNAL_HANDLE :
                              VK_ERROR_OUT_OF_HOST_MEMORY;

   struct kbase_sync_file_waiter *waiter = malloc(sizeof(*waiter));
   if (!waiter) {
      close(fd);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   waiter->fd = fd;

   uint64_t target = 0;
   VkResult result = panvk_kbase_sync_set_pending(
      sync, &kbase_sync_file_completion_ops, waiter, 1, &target);
   if (result != VK_SUCCESS)
      kbase_sync_file_waiter_release(waiter);
   return result;
}

#if defined(HAVE_FUNC_ATTRIBUTE_WEAK) || defined(__GNUC__)
__attribute__((weak))
#endif
VkResult
panvk_kbase_sync_export_sync_file_kcpu(
   UNUSED struct vk_device *device,
   UNUSED const struct panvk_kbase_timeline_wait *waits,
   UNUSED uint32_t wait_count, int *sync_file)
{
   *sync_file = -1;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult
kbase_sync_export_sync_file(struct vk_device *device, struct vk_sync *sync,
                            int *sync_file)
{
   if (!sync_file)
      return VK_ERROR_UNKNOWN;
   *sync_file = -1;

   VkResult result =
      kbase_sync_probe(sync, VK_SYNC_WAIT_PENDING, 0, false, false);
   if (result == VK_NOT_READY)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (result != VK_SUCCESS)
      return result;

   struct panvk_kbase_timeline_wait waits[KBASE_SYNC_MAX_TARGETS];
   uint32_t wait_count = 0;
   result = panvk_kbase_sync_describe_wait(
      sync, waits, ARRAY_SIZE(waits), &wait_count);
   if (result != VK_SUCCESS)
      return result;

   uint32_t output_count = 0;
   for (uint32_t i = 0; i < wait_count; i++) {
      if (!waits[i].address || (waits[i].address & 15))
         return VK_ERROR_FEATURE_NOT_PRESENT;
      if (!waits[i].value)
         continue;
      waits[output_count++] = waits[i];
   }

   if (output_count > 0) {
      result = kbase_sync_probe(sync, VK_SYNC_WAIT_COMPLETE, 0, false, false);
      if (result == VK_SUCCESS)
         output_count = 0;
      else if (result != VK_NOT_READY)
         return result;
   }

   int fd = -1;
   result = panvk_kbase_sync_export_sync_file_kcpu(
      device, waits, output_count, &fd);
   if (result == VK_SUCCESS && fd < 0)
      result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (result != VK_SUCCESS) {
      if (fd >= 0)
         close(fd);
      return result;
   }

   *sync_file = fd;
   return VK_SUCCESS;
}

const struct vk_sync_type panvk_kbase_sync_type = {
   .size = sizeof(struct panvk_kbase_sync),
   .features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_WAIT_PENDING |
               VK_SYNC_FEATURE_WAIT_ANY,
   .init = kbase_sync_init,
   .finish = kbase_sync_finish,
   .signal = kbase_sync_signal,
   .reset = kbase_sync_reset,
   .move = kbase_sync_move,
   .wait = kbase_sync_wait,
   .wait_many = kbase_sync_wait_many,
   .import_sync_file = kbase_sync_import_sync_file,
   .export_sync_file = kbase_sync_export_sync_file,
};
