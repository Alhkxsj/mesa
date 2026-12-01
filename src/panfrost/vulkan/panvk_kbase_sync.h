/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_KBASE_SYNC_H
#define PANVK_KBASE_SYNC_H

#include "panvk_kbase_timeline.h"
#include "vk_sync.h"

struct panvk_kbase_completion_ops {
   VkResult (*wait)(void *data, uint32_t target_count, const uint64_t *targets,
                    uint64_t abs_timeout_ns);
   /* Optional.  Enumerate the counter waits whose satisfaction retires this
    * completion's targets, as {address, value} pairs an encoder can poll.  The
    * pair type is shared with the timeline path because both are monotone
    * 64-bit counters; the encoder does not care which kind a pair describes.
    * Returning false, or leaving the count above cap, keeps the wait on the
    * host instead. */
   bool (*describe)(void *data, uint32_t target_count, const uint64_t *targets,
                    struct panvk_kbase_timeline_wait *out, uint32_t cap,
                    uint32_t *count);
   void (*retain)(void *data);
   void (*release)(void *data);
};

extern const struct vk_sync_type panvk_kbase_sync_type;

VKAPI_ATTR VkResult VKAPI_CALL
panvk_CreateSemaphore(VkDevice device,
                     const VkSemaphoreCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkSemaphore *pSemaphore);

struct panvk_kbase_completion;

VkResult panvk_kbase_completion_prepare(
   const struct panvk_kbase_completion_ops *ops, void *data,
   uint32_t target_count, const uint64_t *targets,
   struct panvk_kbase_completion **out);
void panvk_kbase_completion_ref(struct panvk_kbase_completion *completion);
void panvk_kbase_completion_unref(struct panvk_kbase_completion *completion);
void panvk_kbase_completion_commit_many(
   uint32_t count, struct vk_sync *const *syncs,
   struct panvk_kbase_completion **completions);

VkResult panvk_kbase_sync_set_pending(
   struct vk_sync *sync, const struct panvk_kbase_completion_ops *ops,
   void *data, uint32_t target_count, const uint64_t *targets);

/* Describe a pending binary wait as counter polls the CS can perform.  Return
 * contract: VK_SUCCESS with *count == 0 when the sync is already signaled and
 * there is nothing to wait for; VK_SUCCESS with *count > 0 when the wait was
 * described into out; VK_ERROR_FEATURE_NOT_PRESENT when the caller must keep
 * waiting on the host; VK_ERROR_UNKNOWN for bad arguments. */
VkResult panvk_kbase_sync_describe_wait(struct vk_sync *sync,
                                        struct panvk_kbase_timeline_wait *out,
                                        uint32_t cap, uint32_t *count);

VkResult panvk_kbase_sync_export_sync_file_kcpu(
   struct vk_device *device, const struct panvk_kbase_timeline_wait *waits,
   uint32_t wait_count, int *sync_file);

#endif
