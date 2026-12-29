/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#ifndef KBASE_CSF_H
#define KBASE_CSF_H

#include "pan_kmod.h"
#include "drm-uapi/mali_kbase_ioctl.h"
#include "util/u_atomic.h"

#if defined(__aarch64__)
static inline uint64_t
kbase_arch_cntvct(void)
{
   uint64_t v;
   __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
   return v;
}

static inline uint64_t
kbase_arch_cntfrq(void)
{
   static uint64_t cached_frq;
   uint64_t f = p_atomic_read_relaxed(&cached_frq);
   if (unlikely(!f)) {
      __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
      if (!f)
         f = 13000000ull;
      p_atomic_set(&cached_frq, f);
   }
   return f;
}

/* Adaptive ISB spin backoff for Cortex-X/A cores where YIELD is a NOP:
 * keep the first 16 probes ultra-responsive (1x ISB) for sub-us jobs,
 * then step up to 4x/8x ISB to reduce issue rate and cache-snoop traffic. */
static inline void
kbase_spin_backoff(uint32_t iter)
{
   if (iter < 16u) {
      __asm__ volatile("isb" ::: "memory");
   } else if (iter < 64u) {
      __asm__ volatile("isb; isb; isb; isb" ::: "memory");
   } else {
      __asm__ volatile("isb; isb; isb; isb; isb; isb; isb; isb" ::: "memory");
   }
}
#endif

struct drm_panthor_csif_info;

struct kbase_csf_context;
struct kbase_csf_queue;

struct kbase_csf_submit_entry {
   struct kbase_csf_queue *queue;
   const void *commands;
   uint32_t size;
   uint64_t target;
};

struct kbase_csf_caps {
   uint32_t version;
   uint32_t features;
   uint32_t group_count;
   uint32_t streams_per_group;
   uint32_t stream_features;
   uint32_t instr_features;
};

struct kbase_csf_context *kbase_csf_context_create(struct pan_kmod_dev *dev);
void kbase_csf_context_ref(struct kbase_csf_context *ctx);
void kbase_csf_context_unref(struct kbase_csf_context *ctx);
void kbase_csf_context_cancel(struct kbase_csf_context *ctx);
const struct kbase_csf_caps *kbase_csf_context_caps(struct kbase_csf_context *ctx);
uint32_t kbase_csf_context_flush_id(struct kbase_csf_context *ctx);
struct pan_kmod_dev *kbase_csf_context_dev(struct kbase_csf_context *ctx);
struct pan_kmod_vm *kbase_csf_context_vm(struct kbase_csf_context *ctx);
int kbase_csf_context_get_csif(struct kbase_csf_context *ctx,
                               struct drm_panthor_csif_info *out);
int kbase_csf_context_status(struct kbase_csf_context *ctx);
int kbase_csf_context_status_fast(struct kbase_csf_context *ctx);
int kbase_csf_event_signal(struct kbase_csf_context *ctx);

struct kbase_csf_queue *kbase_csf_queue_create(struct kbase_csf_context *ctx,
                                               uint32_t ring_size,
                                               uint8_t priority);

/* Shared queue group (single-CSG submission layout).
 *
 * The default kbase_csf_queue_create() gives every subqueue its own queue
 * group with csi_index 0.  The alternative layout mirrors panthor: one
 * persistent group per Vulkan queue with one command stream per subqueue, so
 * cross-subqueue waits, tiler heap statistics and firmware scheduling stay
 * inside a single group.  A group is created with one reference for the
 * caller; each queue created in it takes another reference, and the group is
 * terminated when the last reference goes away (i.e. after every stream has
 * been terminated).
 *
 * tiler_oom_handler registers the tiler-OOM exception handler on the whole
 * group (BASE_CSF_TILER_OOM_EXCEPTION_FLAG): when the firmware runs out of
 * tiler heap chunks it raises the exception instead of killing the group.
 * It requires uAPI >= 1.18 and the incremental-rendering scratch FBD to be
 * wired into the fragment subqueue context by the caller. */
struct kbase_csf_group;
struct kbase_csf_group *kbase_csf_group_create(struct kbase_csf_context *ctx,
                                               uint32_t stream_count,
                                               uint8_t priority,
                                               bool tiler_oom_handler,
                                               uint64_t dvs_buf);
void kbase_csf_group_unref(struct kbase_csf_group *group);
struct kbase_csf_queue *kbase_csf_queue_create_in_group(struct kbase_csf_context *ctx,
                                                        struct kbase_csf_group *group,
                                                        uint32_t csi_index,
                                                        uint32_t ring_size,
                                                        uint8_t priority);
void kbase_csf_queue_ref(struct kbase_csf_queue *queue);
void kbase_csf_queue_unref(struct kbase_csf_queue *queue);
void kbase_csf_queue_cancel(struct kbase_csf_queue *queue);
int kbase_csf_queue_stop(struct kbase_csf_queue *queue);
uint64_t kbase_csf_queue_seqno_va(struct kbase_csf_queue *queue);
const void *kbase_csf_queue_seqno_map(struct kbase_csf_queue *queue);
uint64_t kbase_csf_queue_published_target(struct kbase_csf_queue *queue);
bool kbase_csf_queue_is_busy(struct kbase_csf_queue *queue);
uint64_t kbase_csf_queue_extract(struct kbase_csf_queue *queue);
uint32_t kbase_csf_queue_active(struct kbase_csf_queue *queue);
uint64_t kbase_csf_queue_published_insert(struct kbase_csf_queue *queue);
const void *kbase_csf_queue_ring_map(struct kbase_csf_queue *queue,
                                     uint64_t *size);
uint64_t kbase_csf_queue_ring_va(struct kbase_csf_queue *queue);
int kbase_csf_queue_prepare(struct kbase_csf_queue *queue, const void *commands,
                            uint32_t size, uint64_t target);
int kbase_csf_publish(struct kbase_csf_queue *const *queues, uint32_t count);
int kbase_csf_submit(const struct kbase_csf_submit_entry *entries, uint32_t count);
int kbase_csf_rekick_queues(struct kbase_csf_queue *const *queues, uint32_t count,
                            const uint64_t *targets);
int kbase_csf_wait(struct kbase_csf_queue *const *queues, uint32_t count,
                   const uint64_t *targets, uint64_t abs_timeout_ns);

/* KCPU command queue.
 *
 * A KCPU queue is a separate kernel-side worker that executes commands
 * submitted from userspace: signalling a fence, waiting on a location, and
 * so on. It is independent of the CS queues above; nothing is enqueued until
 * kbase_csf_kcpu_enqueue() is called.
 */
struct kbase_csf_kcpu;

struct kbase_csf_kcpu *kbase_csf_kcpu_create(struct kbase_csf_context *ctx);
void kbase_csf_kcpu_destroy(struct kbase_csf_kcpu *kcpu);

int kbase_csf_kcpu_enqueue(struct kbase_csf_kcpu *kcpu,
                           struct base_kcpu_command *command);

int kbase_csf_kcpu_enqueue_many(struct kbase_csf_kcpu *kcpu,
                                struct base_kcpu_command *commands,
                                uint32_t nr_commands);

/* Enqueue a fence-signal command. On success *fd receives a sync_file
 * descriptor that becomes readable once the command is executed. */
int kbase_csf_kcpu_fence_signal(struct kbase_csf_kcpu *kcpu, int *fd);

/* Batch a CQS_WAIT_OPERATION command and a FENCE_SIGNAL command into a single
 * KBASE_IOCTL_KCPU_QUEUE_ENQUEUE ioctl, falling back to two ioctls if the
 * kernel rejects the batch with EINVAL. */
int kbase_csf_kcpu_wait_and_fence_signal(
   struct kbase_csf_kcpu *kcpu,
   const struct base_cqs_wait_operation_info *objs, uint32_t nr_objs, int *fd);

/* Enqueue a CQS wait: block the queue until *(uint32_t *)addr > val.
 * addr must be the GPU VA of a CSF event BO. */
int kbase_csf_kcpu_cqs_wait(struct kbase_csf_kcpu *kcpu, uint64_t addr,
                            uint32_t val);

#endif
