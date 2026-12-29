/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>

#include "kmod/kbase_csf.h"
#include "kmod/pan_kmod.h"
#include "panvk_device.h"
#include "panvk_priv_bo.h"

VkResult
panvk_priv_bo_create(struct panvk_device *dev, uint64_t size,
                     uint32_t flags, VkSystemAllocationScope scope,
                     struct panvk_priv_bo **out)
{
   struct panvk_priv_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   bo->addr.host = calloc(1, size);
   if (!bo->addr.host) {
      free(bo);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   bo->addr.dev = (uintptr_t)bo->addr.host;
   bo->dev = dev;
   bo->refcnt = 1;
   *out = bo;
   return VK_SUCCESS;
}

void
panvk_priv_bo_flush(struct panvk_priv_bo *bo, size_t offset, size_t size)
{
}

void
panvk_priv_bo_invalidate(struct panvk_priv_bo *bo, size_t offset, size_t size)
{
}

void
panvk_priv_bo_unref(struct panvk_priv_bo *bo)
{
   if (!bo)
      return;
   free(bo->addr.host);
   free(bo);
}

#ifndef PANVK_KBASE_TIMELINE_TEST_USE_REAL_KMOD_FLUSH
void
pan_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev)
{
}
#endif

void
kbase_csf_queue_ref(struct kbase_csf_queue *queue)
{
}

void
kbase_csf_queue_unref(struct kbase_csf_queue *queue)
{
}

/* Hooks the timeline tests use to observe the GPU wake and the watcher's kbase
 * wait.  The defaults keep the stub inert: the wake succeeds and the wait
 * fails, which is what the previous unconditional stub returned. */
int panvk_kbase_timeline_test_wake_result;
unsigned panvk_kbase_timeline_test_wake_calls;
int panvk_kbase_timeline_test_wait_result = -1;

int
kbase_csf_rekick_queues(struct kbase_csf_queue *const *queues, uint32_t count,
                        const uint64_t *targets)
{
   return panvk_kbase_timeline_test_wait_result;
}

int
kbase_csf_wait(struct kbase_csf_queue *const *queues, uint32_t count,
               const uint64_t *targets, uint64_t abs_timeout_ns)
{
   return panvk_kbase_timeline_test_wait_result;
}

int
kbase_csf_event_signal(struct kbase_csf_context *ctx)
{
   panvk_kbase_timeline_test_wake_calls++;
   return panvk_kbase_timeline_test_wake_result;
}
