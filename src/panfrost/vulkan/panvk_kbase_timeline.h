/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_KBASE_TIMELINE_H
#define PANVK_KBASE_TIMELINE_H

#include <stdbool.h>
#include <vulkan/vulkan_core.h>

struct kbase_csf_queue;
struct panvk_device;
struct vk_sync;
struct vk_sync_type;

struct panvk_kbase_timeline_wait {
   uint64_t address;
   uint64_t value;
};

struct panvk_kbase_timeline_signal {
   struct vk_sync *sync;
   struct kbase_csf_queue *previous_queue;
   uint64_t address;
   uint64_t previous_value;
   uint64_t value;
   uint64_t add_value;
   bool previous_done;
};

extern const struct vk_sync_type panvk_kbase_timeline_sync_type;

bool panvk_kbase_timeline_experiment_enabled(void);
bool panvk_kbase_timeline_is_sync(const struct vk_sync *sync);
VkResult panvk_kbase_timeline_reserve_signal(
   struct vk_sync *sync, uint64_t value,
   struct panvk_kbase_timeline_signal *signal);
/* Describe a GPU-side wait for `value` on this timeline: the payload address
 * the submitted stream must poll and the value it must reach.  The wait is
 * emitted by the caller's encoder, never resolved on the host. */
VkResult panvk_kbase_timeline_reserve_wait(
   struct vk_sync *sync, uint64_t value,
   struct panvk_kbase_timeline_wait *wait);
VkResult panvk_kbase_timeline_commit_signal(
   struct panvk_kbase_timeline_signal *signal,
   struct kbase_csf_queue *const *queues, uint32_t count,
   const uint64_t *targets);
void panvk_kbase_timeline_fail_signal(struct vk_sync *sync);

/* Release the recycled payload BOs of a device.  Runs at device teardown, after
 * the queues are gone, so nothing can still be polling one of them. */
void panvk_kbase_timeline_device_finish(struct panvk_device *dev);

#endif
