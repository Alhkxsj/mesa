/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "drm-uapi/panthor_drm.h"
#include "genxml/cs_builder.h"
#include "genxml/decode.h"
#include "panvk_cmd_buffer.h"
#include "panvk_device_memory.h"
#include "panvk_macros.h"
#include "panvk_queue.h"
#include "kmod/kbase_csf.h"
#include "panvk_kbase_sync.h"
#include "panvk_kbase_timeline.h"
#include "panvk_kbase_csf_encode.h"
#include "kmod/pan_kmod.h"
#include "vk_sync.h"
#include "vk_queue.h"

#include <assert.h>
#include <errno.h>
#include <string.h>

static uint32_t
get_resource_mask(uint32_t subqueue)
{
   return subqueue == PANVK_SUBQUEUE_COMPUTE ? CS_COMPUTE_RES :
          subqueue == PANVK_SUBQUEUE_FRAGMENT ? CS_FRAG_RES : CS_IDVS_RES | CS_TILER_RES;
}

#include "../csf/panvk_kbase_compute_queue.inc"

void
panvk_kbase_dvfs_notify_active(struct panvk_kbase_dvfs_state *state)
{
   (void)state;
}

static unsigned wait_many_calls;
static uint32_t last_wait_many_count;
static VkResult wait_many_result = VK_SUCCESS;
static unsigned transport_calls;
static unsigned completion_calls;
/* Model of the published per-subqueue state: queue->kbase.targets as last
 * submitted.  A wait may cover any subset (the ring-reclaim path) or all three
 * subqueues (the completion object), and it may happen before the next submit,
 * so the invariant is per subqueue rather than "same count as the last submit". */
static uint64_t model_targets[PANVK_SUBQUEUE_COUNT];
static struct kbase_csf_queue *model_queues[PANVK_SUBQUEUE_COUNT];
static unsigned last_count;
static unsigned heap_create_calls;
static unsigned heap_destroy_calls;
static struct kbase_kmod_heap *initial_heap;
static bool saw_rearm;
static struct kbase_kmod_heap *fail_destroy_heap;
static bool fail_rearm_wait;
static unsigned lost_calls;
static struct vk_sync *expected_signal;
static uint64_t rearm_stream;
static uint64_t recorded_stream_base = 0x300000;
static bool last_was_rearm;
static bool event_stream_log_active;
static uint64_t event_stream_log[64];
static unsigned event_stream_count;
static uint64_t event_decoded_stream;
static bool cleanup_active;
static unsigned cleanup_stop_calls;
static unsigned cleanup_queue_unref_calls;
static unsigned cleanup_alias_destroy_calls;
static unsigned cleanup_bo_unref_calls;
static unsigned cleanup_backing_put_calls;
static struct kbase_csf_queue *fail_stop_queue;
/* Fake timeline sync: the submit path only asks is_sync() and reserve_wait(),
 * so a stack object plus an explicit switch is enough to drive the GPU-wait
 * path without pulling in the real timeline implementation. */
static struct vk_sync fake_timeline_sync;
static bool fake_timeline_active;
static unsigned reserve_wait_calls;
static VkResult reserve_wait_result = VK_SUCCESS;
static struct panvk_kbase_timeline_wait last_reserved_wait;

bool
panvk_kbase_timeline_is_sync(const struct vk_sync *sync)
{
   return fake_timeline_active && sync == &fake_timeline_sync;
}

VkResult
panvk_kbase_timeline_reserve_wait(struct vk_sync *sync, uint64_t value,
                                  struct panvk_kbase_timeline_wait *wait)
{
   assert(sync == &fake_timeline_sync && wait);
   if (reserve_wait_result != VK_SUCCESS)
      return reserve_wait_result;
   reserve_wait_calls++;
   *wait = (struct panvk_kbase_timeline_wait){
      .address = 0xab0000,
      .value = value,
   };
   last_reserved_wait = *wait;
   return VK_SUCCESS;
}

/* What the encoded gating entry carried, captured by the submit wrapper. */
static bool expect_timeline_wait_entry;
static bool saw_timeline_wait_before_call;
static unsigned expect_chained_calls;
static uint64_t expected_chain_streams[4];
static bool track_chain_flush;
static unsigned observed_chain_pre_flushes;
static unsigned observed_chain_calls_total;
static unsigned observed_chain_waves;
static uint64_t decoded_wait_address;
static uint64_t decoded_wait_threshold;
/* Ring-reclaim observation: how much of its budget the execute path actually
 * handed to kbase_csf_wait, and a one-shot way to make the ring look full. */
static bool record_reclaim_deadline;
static uint64_t last_reclaim_budget_ns;
static unsigned submit_eagain_count;

VkResult
panvk_kbase_timeline_reserve_signal(
   struct vk_sync *sync, uint64_t value,
   struct panvk_kbase_timeline_signal *signal)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult
panvk_kbase_timeline_commit_signal(
   struct panvk_kbase_timeline_signal *signal,
   struct kbase_csf_queue *const *queues, uint32_t count,
   const uint64_t *targets)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

void
panvk_kbase_timeline_fail_signal(struct vk_sync *sync)
{
}

void
pan_kmod_bo_put(struct pan_kmod_bo *bo)
{
   assert(cleanup_active && bo && cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   assert(cleanup_alias_destroy_calls == 1);
   assert(cleanup_queue_unref_calls == PANVK_SUBQUEUE_COUNT);
   cleanup_backing_put_calls++;
}

int
kbase_csf_queue_stop(struct kbase_csf_queue *queue)
{
   assert(cleanup_active && queue);
   cleanup_stop_calls++;
   return queue == fail_stop_queue ? -1 : 0;
}

void
kbase_csf_queue_unref(struct kbase_csf_queue *queue)
{
   assert(cleanup_active && queue && cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   cleanup_queue_unref_calls++;
}

int
kbase_kmod_alias_destroy(struct kbase_kmod_alias *alias)
{
   assert(cleanup_active && alias && cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   cleanup_alias_destroy_calls++;
   return 0;
}

void
panvk_priv_bo_unref(struct panvk_priv_bo *bo)
{
   assert(cleanup_active && bo && cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   cleanup_bo_unref_calls++;
}

VkResult __wrap__vk_queue_set_lost(struct vk_queue *queue,
                                 const char *file, int line,
                                 const char *msg, ...);

VkResult
__wrap__vk_queue_set_lost(struct vk_queue *queue, const char *file, int line,
                        const char *msg, ...)
{
   lost_calls++;
   return VK_ERROR_DEVICE_LOST;
}

uint64_t panvk_debug;
const struct pan_kmod_ops kbase_kmod_ops = {0};

bool
panvk_per_arch(event_is_set)(struct panvk_event *event)
{
   const struct panvk_cs_sync32 *cells =
      panvk_priv_mem_host_addr(event->syncobjs);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (!cells[i].seqno)
         return false;
   }
   return true;
}

void
panvk_per_arch(event_unref)(struct panvk_device *dev,
                            struct panvk_event *event)
{
   assert(p_atomic_read(&event->refcnt) > 0);
   p_atomic_dec(&event->refcnt);
}

struct kbase_kmod_heap {
   uint64_t context;
   uint64_t chunk;
};

struct kbase_kmod_heap *
kbase_kmod_heap_create(struct pan_kmod_dev *dev, struct pan_kmod_vm *vm,
                       uint32_t chunk, uint32_t initial, uint32_t max,
                       uint32_t inflight, uint32_t group, bool with_buf_desc)
{
   (void)vm;
   (void)with_buf_desc;
   struct kbase_kmod_heap *heap = calloc(1, sizeof(*heap));
   assert(heap && chunk == 2 * 1024 * 1024 && initial <= max);
   heap->context = 0x800000 + (++heap_create_calls) * 4096;
   heap->chunk = 0x1000000 + heap_create_calls * 1024 * 1024;
   return heap;
}

bool
panvk_kbase_heap_buf_desc_enabled(void)
{
   return false;
}

int
kbase_kmod_heap_destroy(struct kbase_kmod_heap *heap)
{
   if (cleanup_active)
      assert(cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   if (heap == fail_destroy_heap)
      return -1;
   if (heap == initial_heap)
      assert(saw_rearm);
   heap_destroy_calls++;
   free(heap);
   return 0;
}

uint64_t
kbase_kmod_heap_context(struct kbase_kmod_heap *heap)
{
   return heap ? heap->context : 0;
}

uint64_t
kbase_kmod_heap_first_chunk(struct kbase_kmod_heap *heap)
{
   return heap ? heap->chunk : 0;
}

void
pan_kmod_queue_bo_map_sync(struct pan_kmod_bo *bo, uint64_t offset,
                            void *ptr, uint64_t size,
                            enum pan_kmod_bo_sync_type type)
{
}


const struct drm_panthor_csif_info *
panthor_kmod_get_csif_props(const struct pan_kmod_dev *dev)
{
   assert(!"unexpected panthor accessor");
   return NULL;
}

uint32_t
panthor_kmod_get_flush_id(const struct pan_kmod_dev *dev)
{
   assert(!"unexpected panthor flush accessor");
   return 0;
}

uint32_t
kbase_csf_context_flush_id(struct kbase_csf_context *ctx)
{
   return 17;
}

uint64_t
kbase_csf_queue_seqno_va(struct kbase_csf_queue *queue)
{
   return 0x400000;
}

const void *
kbase_csf_queue_seqno_map(struct kbase_csf_queue *queue)
{
   return NULL;
}

uint64_t
kbase_csf_queue_published_target(struct kbase_csf_queue *queue)
{
   return 0;
}

uint64_t
kbase_csf_queue_published_insert(struct kbase_csf_queue *queue)
{
   return 0;
}

uint64_t
kbase_csf_queue_extract(struct kbase_csf_queue *queue)
{
   return 0;
}

uint32_t
kbase_csf_queue_active(struct kbase_csf_queue *queue)
{
   return 0;
}

const void *
kbase_csf_queue_ring_map(struct kbase_csf_queue *queue, uint64_t *size)
{
   return NULL;
}

void
pan_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev)
{
}


VkResult __wrap_vk_sync_wait_many(struct vk_device *device, uint32_t wait_count,
                                  const struct vk_sync_wait *waits,
                                  enum vk_sync_wait_flags flags,
                                  uint64_t abs_timeout_ns);

VkResult
__wrap_vk_sync_wait_many(struct vk_device *device, uint32_t wait_count,
                  const struct vk_sync_wait *waits, enum vk_sync_wait_flags flags,
                  uint64_t abs_timeout_ns)
{
   (void)device;
   (void)waits;
   (void)flags;
   (void)abs_timeout_ns;
   last_wait_many_count = wait_count;
   wait_many_calls++;
   return wait_many_result;
}

static bool
check_submit_wrapper(const struct kbase_csf_submit_entry *entry, uint32_t subqueue)
{
   const uint64_t *commands = entry->commands;
   uint32_t regs[128] = {0};
   uint64_t heap = 0, stream = 0;
   uint64_t call_streams[4] = {0};
   uint32_t stream_size = 0;
   unsigned heaps = 0, calls = 0;
   unsigned wait64_index = UINT32_MAX, call_index = UINT32_MAX;
   for (unsigned i = 0; i < entry->size / sizeof(*commands); i++) {
      switch (commands[i] >> 56) {
      case MALI_CS_OPCODE_MOVE32: {
         struct MALI_CS_MOVE32 packet;
         MALI_CS_MOVE32_unpack((const struct mali_cs_move32_packed *)&commands[i], &packet);
         assert(packet.destination < ARRAY_SIZE(regs));
         regs[packet.destination] = packet.immediate;
         break;
      }
      case MALI_CS_OPCODE_MOVE48: {
         struct MALI_CS_MOVE48 packet;
         MALI_CS_MOVE48_unpack((const struct mali_cs_move48_packed *)&commands[i], &packet);
         assert(packet.destination + 1 < ARRAY_SIZE(regs));
         regs[packet.destination] = packet.immediate;
         regs[packet.destination + 1] = packet.immediate >> 32;
         break;
      }
      case MALI_CS_OPCODE_HEAP_SET: {
         struct MALI_CS_HEAP_SET packet;
         MALI_CS_HEAP_SET_unpack((const struct mali_cs_heap_set_packed *)&commands[i], &packet);
         assert(packet.address + 1 < ARRAY_SIZE(regs) && !calls);
         heap = regs[packet.address] | ((uint64_t)regs[packet.address + 1] << 32);
         heaps++;
         break;
      }
      case MALI_CS_OPCODE_CALL: {
         struct MALI_CS_CALL packet;
         MALI_CS_CALL_unpack((const struct mali_cs_call_packed *)&commands[i], &packet);
         assert(packet.address + 1 < ARRAY_SIZE(regs) &&
                packet.length < ARRAY_SIZE(regs));
         stream = regs[packet.address] | ((uint64_t)regs[packet.address + 1] << 32);
         stream_size = regs[packet.length];
         if (calls < ARRAY_SIZE(call_streams))
            call_streams[calls] = stream;
         calls++;
         call_index = i;
         break;
      }
      case MALI_CS_OPCODE_SYNC_WAIT64: {
         struct MALI_CS_SYNC_WAIT64 packet;
         MALI_CS_SYNC_WAIT64_unpack(
            (const struct mali_cs_sync_wait64_packed *)&commands[i], &packet);
         assert(!packet.error_reject &&
                packet.condition == MALI_CS_CONDITION_GREATER);
         assert(packet.address + 1 < ARRAY_SIZE(regs) &&
                packet.data + 1 < ARRAY_SIZE(regs));
         decoded_wait_address = regs[packet.address] |
                                ((uint64_t)regs[packet.address + 1] << 32);
         decoded_wait_threshold = regs[packet.data] |
                                  ((uint64_t)regs[packet.data + 1] << 32);
         wait64_index = i;
         break;
      }
      default:
         break;
      }
   }
   if (track_chain_flush) {
      unsigned pre_flushes = 0;
      for (unsigned i = 0; i < entry->size / sizeof(uint64_t); i++) {
         uint8_t op = commands[i] >> 56;
         if (op == MALI_CS_OPCODE_CALL)
            break;
         if (op == MALI_CS_OPCODE_FLUSH_CACHE2)
            pre_flushes++;
      }
      observed_chain_pre_flushes += pre_flushes;
      observed_chain_calls_total += calls;
      observed_chain_waves++;
   }
   if (expect_chained_calls) {
      assert(calls == expect_chained_calls && stream_size);
      for (unsigned c = 0; c < expect_chained_calls; c++)
         assert(call_streams[c] == expected_chain_streams[c]);
      return false;
   }
   if (track_chain_flush) {
      assert(calls >= 1 && stream_size);
      return false;
   }
   assert(calls == 1 && stream_size);
   if (expect_timeline_wait_entry) {
      /* A pure gating submission: the noop stream carries the wait, the wait
       * has to precede the call into that stream, and nothing about it may
       * depend on the host having waited first. */
      assert(subqueue == PANVK_SUBQUEUE_COMPUTE && heaps == 0);
      assert(stream == rearm_stream && stream_size == sizeof(uint64_t));
      assert(wait64_index != UINT32_MAX && call_index != UINT32_MAX);
      assert(wait64_index < call_index);
      saw_timeline_wait_before_call = true;
      return false;
   }
   if (subqueue == PANVK_SUBQUEUE_COMPUTE)
      assert(heaps == 0);
   else
      assert(heaps == 1 && heap == 0x800000 + heap_create_calls * 4096);
   if (rearm_stream && stream == rearm_stream) {
      assert(subqueue != PANVK_SUBQUEUE_COMPUTE && stream_size == sizeof(uint64_t));
      return true;
   }
   if (event_stream_log_active)
      event_decoded_stream = stream;
   else
      assert(stream == recorded_stream_base + subqueue * 4096);
   return false;
}

int
kbase_csf_submit(const struct kbase_csf_submit_entry *entries, uint32_t count)
{
   assert(entries && count > 0 && count <= PANVK_SUBQUEUE_COUNT);
   if (expected_signal)
      assert(vk_sync_wait(NULL, expected_signal, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_TIMEOUT);
   last_count = count;
   last_was_rearm = false;
   if (submit_eagain_count) {
      /* Model a full userspace ring so the reclaim path runs. */
      submit_eagain_count--;
      errno = EAGAIN;
      return -1;
   }
   for (unsigned i = 0; i < count; i++) {
      assert(entries[i].commands && entries[i].size > 0);
      uint32_t subqueue = ((uintptr_t)entries[i].queue - 0x2000) / 16;
      assert(subqueue < PANVK_SUBQUEUE_COUNT);
      bool rearm = check_submit_wrapper(&entries[i], subqueue);
      if (i)
         assert(rearm == last_was_rearm);
      last_was_rearm = rearm;
      assert(model_queues[subqueue] == entries[i].queue);
      model_targets[subqueue] = entries[i].target;
   }
   if (last_was_rearm)
      assert(count == 2);
   if (event_stream_log_active) {
      assert(count == 1 && event_stream_count < ARRAY_SIZE(event_stream_log));
      event_stream_log[event_stream_count++] = event_decoded_stream;
   }
   transport_calls++;
   return 0;
}

int
kbase_csf_wait(struct kbase_csf_queue *const *queues, uint32_t count,
               const uint64_t *targets, uint64_t deadline)
{
   assert(queues && count > 0 && count <= PANVK_SUBQUEUE_COUNT && targets);
   for (unsigned i = 0; i < count; i++) {
      assert(queues[i]);
      unsigned subqueue = ((uintptr_t)queues[i] - 0x2000) / 16;
      assert(subqueue < PANVK_SUBQUEUE_COUNT);
      assert(queues[i] == model_queues[subqueue]);
      assert(targets[i] == model_targets[subqueue]);
      for (unsigned j = 0; j < i; j++)
         assert(queues[j] != queues[i]);
   }
   if (expected_signal)
      assert(vk_sync_wait(NULL, expected_signal, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_TIMEOUT);
   if (last_was_rearm && fail_rearm_wait)
      return 0;
   if (last_was_rearm)
      saw_rearm = true;
   if (record_reclaim_deadline)
      last_reclaim_budget_ns = deadline - os_time_get_nano();
   completion_calls++;
   return 1;
}

struct event_test_event {
   struct panvk_event event;
   struct panvk_priv_bo bo;
   struct panvk_cs_sync32 cells[PANVK_SUBQUEUE_COUNT];
};

struct event_test_cmd {
   struct panvk_cmd_buffer cmd;
   struct panvk_event_ref refs[2];
   uint64_t commands[16];
};

static void
event_test_event_init(struct event_test_event *event)
{
   memset(event, 0, sizeof(*event));
   event->event.refcnt = 1;
   event->event.syncobjs.bo = (uintptr_t)&event->bo;
   event->bo.addr.host = event->cells;
}

static void
event_test_cmd_init(struct event_test_cmd *recorded, uint64_t stream,
                    struct panvk_event **events, uint32_t event_count,
                    bool wait, enum panvk_event_update update)
{
   memset(recorded, 0, sizeof(*recorded));
   assert(event_count && event_count <= ARRAY_SIZE(recorded->refs));
   const struct cs_builder_conf conf = {
      .nr_registers = 128,
      .nr_kernel_registers = 4,
      .ls_sb_slot = SB_ID(LS),
   };
   const struct cs_buffer buffer = {
      .cpu = recorded->commands,
      .gpu = stream + PANVK_SUBQUEUE_COMPUTE * 4096,
      .capacity = ARRAY_SIZE(recorded->commands),
   };
   cs_builder_init(&recorded->cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder,
                   &conf, buffer);
   cs_req_res(&recorded->cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder,
              CS_COMPUTE_RES);
   cs_end(&recorded->cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   recorded->cmd.state.events = recorded->refs;
   recorded->cmd.state.event_count = event_count;
   recorded->cmd.state.event_capacity = event_count;
   recorded->cmd.state.contains_event_waits = wait;
   for (uint32_t i = 0; i < event_count; i++) {
      recorded->refs[i] = (struct panvk_event_ref){
         .event = events[i],
         .update = update,
         .wait = wait,
         .has_uncovered_wait = wait && update != PANVK_EVENT_UPDATE_SET,
      };
   }
}

static void
event_test_cmd_fini(struct event_test_cmd *recorded)
{
   cs_builder_fini(&recorded->cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
}

static VkResult
event_test_submit(struct panvk_gpu_queue *queue, struct event_test_cmd *recorded,
                  struct vk_sync *fence)
{
   struct vk_command_buffer *command_buffer = &recorded->cmd.vk;
   struct vk_sync_signal signal = {.sync = fence};
   struct vk_queue_submit submit = {
      .command_buffer_count = 1,
      .command_buffers = &command_buffer,
      .signal_count = fence != NULL,
      .signals = fence ? &signal : NULL,
   };
   return kbase_compute_submit(queue, &submit);
}

static struct vk_sync *
event_test_fence(void)
{
   struct vk_sync *fence = calloc(1, panvk_kbase_sync_type.size);
   assert(fence);
   assert(vk_sync_init(NULL, fence, &panvk_kbase_sync_type, 0, 0) == VK_SUCCESS);
   return fence;
}

static void
event_test_fence_destroy(struct vk_sync *fence)
{
   vk_sync_finish(NULL, fence);
   free(fence);
}

static bool
event_test_pending(struct vk_sync *fence)
{
   return vk_sync_wait(NULL, fence, 0, VK_SYNC_WAIT_COMPLETE, 0) == VK_TIMEOUT;
}

int
main(void)
{
   /* This test covers the renewal path itself, so force it on the first
    * graphics submission instead of waiting for the production interval. */
   setenv("PANVK_KBASE_TEST_HEAP_INTERVAL", "1", 1);
   struct panvk_device device = {0};
   struct panvk_physical_device phys_dev = {0};
   phys_dev.csf.tiler.chunk_size = 2 * 1024 * 1024;
   phys_dev.csf.tiler.initial_chunks = 1;
   phys_dev.csf.tiler.max_chunks = 552;
   struct panvk_gpu_queue queue = {0};
   struct pan_kmod_dev kdev = {.ops = &kbase_kmod_ops};
   device.kmod.dev = &kdev;
   device.kbase.ctx = (void *)0x1000;
   device.kbase.csif_info = (struct drm_panthor_csif_info){
      .cs_reg_count = 128, .unpreserved_cs_reg_count = 4,
      .scoreboard_slot_count = 8,
   };
   device.csf.sb.count = 8;
   device.csf.sb.all_mask = 0xff;
   device.csf.sb.all_iters_mask = 0xf8;
   queue.kbase.queues[PANVK_SUBQUEUE_COMPUTE] = (void *)0x2000;
   struct panvk_priv_bo context_bo = {.addr.dev = 0x100000};
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      queue.kbase.queues[i] = (void *)(uintptr_t)(0x2000 + i * 16);
      queue.subqueues[i].context = (struct panvk_priv_mem){.bo = (uintptr_t)&context_bo};
   }
   device.vk.physical = &phys_dev.vk;
   queue.vk.base.device = &device.vk;
   queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] = 17;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      model_queues[i] = queue.kbase.queues[i];
      model_targets[i] = queue.kbase.targets[i];
   }

   struct vk_queue_submit submit = {0};
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == 17);
   assert(wait_many_calls == 1);

   submit.buffer_bind_count = 1;
   assert(kbase_compute_submit(&queue, &submit) ==
          VK_ERROR_FEATURE_NOT_PRESENT);
   assert(wait_many_calls == 1);
   submit.buffer_bind_count = 0;

   struct vk_sync wrong_sync = {0};
   struct vk_sync_wait wait = {
      .sync = &wrong_sync,
      .wait_value = 0,
   };
   submit.wait_count = 1;
   submit.waits = &wait;
   assert(kbase_compute_submit(&queue, &submit) ==
          VK_ERROR_FEATURE_NOT_PRESENT);
   assert(wait_many_calls == 1);

   struct vk_sync kbase_sync = {0};
   kbase_sync.type = &panvk_kbase_sync_type;
   wait.sync = &kbase_sync;
   wait.wait_value = 1;
   assert(kbase_compute_submit(&queue, &submit) ==
          VK_ERROR_FEATURE_NOT_PRESENT);
   assert(wait_many_calls == 1);
   struct vk_sync *consumed = calloc(1, panvk_kbase_sync_type.size);
   assert(consumed && vk_sync_init(NULL, consumed, &panvk_kbase_sync_type, 0, 1) == VK_SUCCESS);
   wait.sync = consumed;
   wait.wait_value = 0;
   wait_many_result = VK_ERROR_DEVICE_LOST;
   assert(kbase_compute_submit(&queue, &submit) == VK_ERROR_DEVICE_LOST);
   assert(vk_sync_wait(NULL, consumed, 0, VK_SYNC_WAIT_COMPLETE, 0) == VK_SUCCESS);
   wait_many_result = VK_SUCCESS;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(vk_sync_wait(NULL, consumed, 0, VK_SYNC_WAIT_COMPLETE, 0) == VK_TIMEOUT);
   assert(vk_sync_signal(NULL, consumed, 0) == VK_SUCCESS);
   struct vk_sync_signal reused = {.sync = consumed};
   submit.signal_count = 1;
   submit.signals = &reused;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(vk_sync_wait(NULL, consumed, 0, VK_SYNC_WAIT_COMPLETE, 0) == VK_SUCCESS);
   vk_sync_finish(NULL, consumed);
   free(consumed);
   submit.signal_count = 0;
   submit.signals = NULL;
   submit.wait_count = 0;
   struct panvk_cmd_buffer cmdbuf = {0};
   uint64_t buffers[PANVK_SUBQUEUE_COUNT][16];
   struct cs_builder_conf conf = {
      .nr_registers = 128, .nr_kernel_registers = 4, .ls_sb_slot = SB_ID(LS),
   };
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_buffer buffer = {.cpu = buffers[i], .gpu = 0x300000 + i * 4096,
                                  .capacity = 16};
      cs_builder_init(&cmdbuf.state.cs[i].builder, &conf, buffer);
      if (i == PANVK_SUBQUEUE_COMPUTE)
         cs_req_res(&cmdbuf.state.cs[i].builder, CS_COMPUTE_RES);
      cs_end(&cmdbuf.state.cs[i].builder);
   }
   struct vk_command_buffer *recorded = &cmdbuf.vk;
   submit.command_buffer_count = 1;
   submit.command_buffers = &recorded;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(transport_calls == 1 && completion_calls == 1 && queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == 18);
   assert(unsetenv("PANVK_KBASE_EXPERIMENT") == 0);
   cmdbuf.state.contains_event_waits = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(transport_calls == 2 && completion_calls == 1 &&
          queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == 19);
   unsigned transports_before_event_gate = transport_calls;
   unsigned completions_before_event_gate = completion_calls;
   unsigned wait_many_before_event_gate = wait_many_calls;
   uint64_t target_before_event_gate = queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE];
   assert(setenv("PANVK_KBASE_EXPERIMENT", "apiVersion1.0,eventWaitNative", 1) == 0);
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(transport_calls == transports_before_event_gate + 1);
   assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == target_before_event_gate + 1);
   assert(unsetenv("PANVK_KBASE_EXPERIMENT") == 0);
   transport_calls = transports_before_event_gate;
   completion_calls = completions_before_event_gate;
   wait_many_calls = wait_many_before_event_gate;
   queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] = target_before_event_gate;
   model_targets[PANVK_SUBQUEUE_COMPUTE] = target_before_event_gate;
   cmdbuf.state.contains_event_waits = false;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      cs_builder_fini(&cmdbuf.state.cs[i].builder);
   struct panvk_cmd_buffer graphics = {0};
   uint64_t gfx_buffers[PANVK_SUBQUEUE_COUNT][16];
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_buffer buffer = {.cpu = gfx_buffers[i], .gpu = 0x500000 + i * 4096,
                                 .capacity = 16};
      cs_builder_init(&graphics.state.cs[i].builder, &conf, buffer);
      cs_req_res(&graphics.state.cs[i].builder, get_resource_mask(i));
      cs_end(&graphics.state.cs[i].builder);
   }
   recorded_stream_base = 0x500000;
   recorded = &graphics.vk;
   graphics.state.draw_count = 12345;
   assert(kbase_compute_submit(&queue, &submit) == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(transport_calls == 2);
   /* A rejected submission must not have charged the heap budget. */
   assert(queue.kbase.tiler_submit_count == 0 && queue.kbase.tiler_draw_count == 0);
   queue.kbase.graphics_ready = true;
   queue.kbase.heap = kbase_kmod_heap_create(&kdev, NULL, 2 * 1024 * 1024, 1, 552, 65535, 0, false);
   initial_heap = queue.kbase.heap;
   uint64_t heap_storage[512] = {0};
   struct pan_kmod_bo heap_kbo = {.dev = &kdev, .size = 4096};
   struct panvk_priv_bo heap_desc = {
      .addr = {.dev = 0x600000, .host = heap_storage}, .bo = &heap_kbo,
   };
   queue.tiler_heap.desc = (struct panvk_priv_mem){.bo = (uintptr_t)&heap_desc};
   uint64_t noop = 0;
   struct panvk_priv_bo init_stream = {.addr = {.dev = 0x700000, .host = &noop}};
   queue.kbase.init_stream = &init_stream;
   rearm_stream = init_stream.addr.dev + PANVK_SUBQUEUE_COUNT * 4096;
   for (unsigned i = 0; i < 2; i++)
      queue.kbase.init_size[i] = sizeof(uint64_t);
   expected_signal = calloc(1, panvk_kbase_sync_type.size);
   assert(expected_signal);
   assert(vk_sync_init(NULL, expected_signal, &panvk_kbase_sync_type, 0, 0) ==
          VK_SUCCESS);
   struct vk_sync_signal signal = {.sync = expected_signal};
   submit.signal_count = 1;
   submit.signals = &signal;
   /* The first-frame report must describe the fixture as it actually is, and
    * must not invent readiness.  It is read-only scaffolding: calling it does
    * not submit, encode or allocate.
    */
   {
      unsigned transport_before = transport_calls;
      struct kbase_first_frame_report report =
         kbase_first_frame_probe(&queue, &submit);
      assert(transport_calls == transport_before);
      assert(report.graphics_ready == queue.kbase.graphics_ready);
      assert(report.has_tiler_heap == (queue.kbase.heap != NULL));
      assert(report.desc_alias_present == (queue.kbase.desc_alias != NULL));
      assert(report.tiler_heap_context == queue.tiler_heap.context.dev_addr);
      assert(report.has_graphics_chunk);
      assert(report.graphics_subqueues ==
             ((1u << 0) | (1u << 1)));
   }
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(vk_sync_wait(NULL, expected_signal, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
          VK_SUCCESS);
   assert(saw_rearm && heap_create_calls == 2 && heap_destroy_calls == 1);
   assert(queue.kbase.retired_heap == NULL);
   /* The renewal above reset both generation counters. */
   assert(queue.kbase.tiler_submit_count == 0 && queue.kbase.tiler_draw_count == 0);
   /* The draw budget decides renewal on its own (submit interval out of the
    * way), and a zero budget disables the draw trigger entirely. */
   assert(!kbase_heap_renew_due(1, 0, 128, 458752));
   assert(kbase_heap_renew_due(128, 0, 128, 458752));
   assert(!kbase_heap_renew_due(1, 458751, 1000000, 458752));
   assert(kbase_heap_renew_due(1, 458752, 1000000, 458752));
   assert(!kbase_heap_renew_due(1, UINT64_MAX, 1000000, 0));
   assert(kbase_heap_renew_due(1000000, 0, 1000000, 0));
   assert(transport_calls == 4 && completion_calls == 3 && last_count == 3);
   assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == 20);
   assert(queue.kbase.targets[0] == 2 && queue.kbase.targets[1] == 2);
   struct kbase_kmod_heap *old_heap = queue.kbase.heap;
   unsigned destroyed_before_failure = heap_destroy_calls;
   assert(vk_sync_reset(NULL, expected_signal) == VK_SUCCESS);
   saw_rearm = false;
   fail_rearm_wait = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_ERROR_DEVICE_LOST);
   assert(lost_calls == 1 && queue.kbase.retired_heap == old_heap);
   assert(queue.kbase.heap != old_heap);
   assert(heap_destroy_calls == destroyed_before_failure && !saw_rearm);
   assert(transport_calls == 5 && completion_calls == 3);
   assert(queue.kbase.targets[0] == 3 && queue.kbase.targets[1] == 3);
   assert(vk_sync_wait(NULL, expected_signal, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
          VK_TIMEOUT);
   fail_rearm_wait = false;

   struct panvk_gpu_queue retire_queue = queue;
   retire_queue.kbase.retired_heap = NULL;
   retire_queue.kbase.heap = kbase_kmod_heap_create(&kdev, NULL, 2 * 1024 * 1024, 1,
                                                  552, 65535, 0, false);
   fail_destroy_heap = retire_queue.kbase.heap;
   unsigned transports_before_retirement = transport_calls;
   unsigned completions_before_retirement = completion_calls;
   assert(kbase_compute_submit(&retire_queue, &submit) == VK_ERROR_DEVICE_LOST);
   assert(lost_calls == 2 && device.kbase.quarantined);
   assert(retire_queue.kbase.retired_heap == fail_destroy_heap);
   assert(retire_queue.kbase.heap != fail_destroy_heap && saw_rearm);
   assert(heap_destroy_calls == destroyed_before_failure);
   assert(transport_calls == transports_before_retirement + 1);
   assert(completion_calls == completions_before_retirement + 1);
   assert(vk_sync_wait(NULL, expected_signal, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
          VK_TIMEOUT);
   fail_destroy_heap = NULL;
   assert(kbase_kmod_heap_destroy(retire_queue.kbase.retired_heap) == 0);
   assert(kbase_kmod_heap_destroy(retire_queue.kbase.heap) == 0);

   /* Timeline waits are resolved by the GPU, not by the submitting thread.  A
    * pure gating submission therefore has to reach the ring with the wait
    * encoded ahead of the gated stream, and must never block the host on the
    * value first. */
   fake_timeline_active = true;
   struct vk_sync_wait timeline_submit_wait = {
      .sync = &fake_timeline_sync,
      .wait_value = 9,
   };
   submit.signal_count = 0;
   submit.signals = NULL;
   submit.command_buffer_count = 0;
   submit.command_buffers = NULL;
   submit.wait_count = 1;
   submit.waits = &timeline_submit_wait;
   uint64_t compute_target_before = queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE];
   unsigned wait_many_before = wait_many_calls;
   unsigned transports_before_gating = transport_calls;
   expect_timeline_wait_entry = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   expect_timeline_wait_entry = false;
   assert(reserve_wait_calls == 1);
   assert(last_reserved_wait.address == 0xab0000 && last_reserved_wait.value == 9);
   /* The gating wait is never handed to the host.  vk_sync_wait_many is called
    * unconditionally by the submit path, so the call count still advances, but
    * it carries nothing: no timeline value is resolved on this thread. */
   assert(wait_many_calls == wait_many_before + 1);
   assert(last_wait_many_count == 0);
   assert(transport_calls == transports_before_gating + 1);
   assert(saw_timeline_wait_before_call);
   assert(decoded_wait_address == 0xab0000);
   assert(decoded_wait_threshold == 8);
   assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == compute_target_before + 1);

   /* A wait the implementation refuses is reported, and nothing is submitted. */
   unsigned wait_many_gated = wait_many_calls;
   reserve_wait_result = VK_ERROR_DEVICE_LOST;
   assert(kbase_compute_submit(&queue, &submit) == VK_ERROR_DEVICE_LOST);
   assert(lost_calls == 2 && wait_many_calls == wait_many_gated);
   assert(last_wait_many_count == 0);
   assert(transport_calls == transports_before_gating + 1);
   reserve_wait_result = VK_SUCCESS;

   /* The ring-reclaim window has to cover a gating wait instead of calling the
    * queue lost after the default slice, and the override is honored. */
   submit_eagain_count = 1;
   record_reclaim_deadline = true;
   assert(setenv("PANVK_KBASE_TEST_RECLAIM_NS", "100000000", 1) == 0);
   expect_timeline_wait_entry = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   expect_timeline_wait_entry = false;
   assert(last_reclaim_budget_ns > 50000000ull &&
          last_reclaim_budget_ns <= 100000000ull);
   assert(unsetenv("PANVK_KBASE_TEST_RECLAIM_NS") == 0);
   submit_eagain_count = 1;
   expect_timeline_wait_entry = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   expect_timeline_wait_entry = false;
   assert(last_reclaim_budget_ns > 5000000000ull);
   record_reclaim_deadline = false;
   fake_timeline_active = false;
   submit.wait_count = 0;
   submit.waits = NULL;

   /* A binary semaphore already dominated by this same queue's targets skips
    * submitting a redundant noop compute job, while a semaphore carrying a
    * target not yet covered by this queue still emits the GPU wait into the
    * ring instead of blocking this thread. */
   struct vk_sync *binary = calloc(1, panvk_kbase_sync_type.size);
   assert(binary &&
          vk_sync_init(NULL, binary, &panvk_kbase_sync_type, 0, 0) == VK_SUCCESS);
   assert(panvk_kbase_sync_set_pending(binary, &kbase_completion_ops, &queue,
                                       PANVK_SUBQUEUE_COUNT,
                                       queue.kbase.targets) == VK_SUCCESS);
   struct vk_sync_wait binary_submit_wait = {
      .sync = binary,
      .wait_value = 0,
   };
   submit.wait_count = 1;
   submit.waits = &binary_submit_wait;
   unsigned transports_before_same_q = transport_calls;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   assert(transport_calls == transports_before_same_q);

   uint64_t higher_targets[PANVK_SUBQUEUE_COUNT] = {0};
   uint64_t binary_target = model_targets[PANVK_SUBQUEUE_COMPUTE] + 1;
   higher_targets[PANVK_SUBQUEUE_COMPUTE] = binary_target;
   assert(panvk_kbase_sync_set_pending(binary, &kbase_completion_ops, &queue,
                                       PANVK_SUBQUEUE_COUNT,
                                       higher_targets) == VK_SUCCESS);
   unsigned wait_many_before_binary = wait_many_calls;
   expect_timeline_wait_entry = true;
   assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
   expect_timeline_wait_entry = false;
   assert(wait_many_calls == wait_many_before_binary + 1);
   assert(last_wait_many_count == 0);
   assert(saw_timeline_wait_before_call);
   assert(decoded_wait_address == 0x400000);
   assert(decoded_wait_threshold == binary_target - 1);
   submit.wait_count = 0;
   submit.waits = NULL;
   vk_sync_finish(NULL, binary);
   free(binary);

   /* Multi-command-buffer chaining: two compute cmdbufs in one submit must
    * coalesce into a single transport call (one CSF wave) with 2 CALLs and
    * a single seqno increment. */
   {
      struct panvk_cmd_buffer chain0 = {0}, chain1 = {0};
      uint64_t cbuf0[16], cbuf1[16];
      struct cs_buffer b0 = {.cpu = cbuf0, .gpu = 0x910000, .capacity = 16};
      struct cs_buffer b1 = {.cpu = cbuf1, .gpu = 0x920000, .capacity = 16};
      cs_builder_init(&chain0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, &conf, b0);
      cs_req_res(&chain0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, CS_COMPUTE_RES);
      cs_end(&chain0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      chain0.state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
      cs_builder_init(&chain1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, &conf, b1);
      cs_req_res(&chain1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, CS_COMPUTE_RES);
      cs_end(&chain1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      chain1.state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
      struct vk_command_buffer *pair[2] = {&chain0.vk, &chain1.vk};
      submit.command_buffer_count = 2;
      submit.command_buffers = pair;
      unsigned transports_before_chain = transport_calls;
      uint64_t target_before_chain = queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE];
      expect_chained_calls = 2;
      expected_chain_streams[0] = 0x910000;
      expected_chain_streams[1] = 0x920000;
      assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
      expect_chained_calls = 0;
      assert(transport_calls == transports_before_chain + 1);
      assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == target_before_chain + 1);
      submit.command_buffer_count = 0;
      submit.command_buffers = NULL;
      cs_builder_fini(&chain0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      cs_builder_fini(&chain1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   }

   /* Mixed work_subqueues invariant: chaining a VT-only cmdbuf (no compute
    * work) with a compute-work cmdbuf on PANVK_SUBQUEUE_COMPUTE MUST preserve
    * the pre-submit FLUSH_CACHE2; conversely, chaining two VT-only cmdbufs on
    * COMPUTE may skip it. */
   {
      struct panvk_cmd_buffer m0 = {0}, m1 = {0};
      uint64_t mbuf0[16], mbuf1[16];
      struct cs_buffer b0 = {.cpu = mbuf0, .gpu = 0x930000, .capacity = 16};
      struct cs_buffer b1 = {.cpu = mbuf1, .gpu = 0x940000, .capacity = 16};
      cs_builder_init(&m0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, &conf, b0);
      cs_req_res(&m0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, CS_COMPUTE_RES);
      cs_end(&m0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      m0.state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
      cs_builder_init(&m1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, &conf, b1);
      cs_req_res(&m1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder, CS_COMPUTE_RES);
      cs_end(&m1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      m1.state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
      struct vk_command_buffer *pair[2] = {&m0.vk, &m1.vk};
      submit.command_buffer_count = 2;
      submit.command_buffers = pair;
      track_chain_flush = true;
      observed_chain_pre_flushes = 0;
      observed_chain_calls_total = 0;
      observed_chain_waves = 0;
      expect_chained_calls = 2;
      expected_chain_streams[0] = 0x930000;
      expected_chain_streams[1] = 0x940000;
      assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
      assert(observed_chain_pre_flushes == 1);
      assert(observed_chain_waves == 1 && observed_chain_calls_total == 2);

      /* Now both cmdbufs have only VT work -> COMPUTE pre-flush can be skipped. */
      m1.state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
      observed_chain_pre_flushes = 0;
      observed_chain_calls_total = 0;
      observed_chain_waves = 0;
      assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
      assert(observed_chain_pre_flushes == 0);
      assert(observed_chain_waves == 1 && observed_chain_calls_total == 2);

      expect_chained_calls = 0;
      track_chain_flush = false;
      submit.command_buffer_count = 0;
      submit.command_buffers = NULL;
      cs_builder_fini(&m0.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
      cs_builder_fini(&m1.state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   }

   /* Multi-wave splitting: 35 compute cmdbufs exceed KBASE_CHAIN_MAX_STREAMS
    * (32) and must split cleanly across 2 CSF waves (32 + 3) without failing. */
   {
      enum { SPLIT_COUNT = 35 };
      struct panvk_cmd_buffer cmds[SPLIT_COUNT];
      uint64_t bufs[SPLIT_COUNT][16];
      struct vk_command_buffer *ptrs[SPLIT_COUNT];
      memset(cmds, 0, sizeof(cmds));
      for (unsigned i = 0; i < SPLIT_COUNT; i++) {
         struct cs_buffer cb = {
            .cpu = bufs[i],
            .gpu = 0x950000 + (uint64_t)i * 0x1000,
            .capacity = 16,
         };
         cs_builder_init(&cmds[i].state.cs[PANVK_SUBQUEUE_COMPUTE].builder, &conf, cb);
         cs_req_res(&cmds[i].state.cs[PANVK_SUBQUEUE_COMPUTE].builder, CS_COMPUTE_RES);
         cs_end(&cmds[i].state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
         cmds[i].state.work_subqueues = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
         ptrs[i] = &cmds[i].vk;
      }
      submit.command_buffer_count = SPLIT_COUNT;
      submit.command_buffers = ptrs;
      unsigned transports_before_split = transport_calls;
      uint64_t target_before_split = queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE];
      track_chain_flush = true;
      observed_chain_pre_flushes = 0;
      observed_chain_calls_total = 0;
      observed_chain_waves = 0;
      assert(kbase_compute_submit(&queue, &submit) == VK_SUCCESS);
      track_chain_flush = false;
      assert(observed_chain_waves == 2);
      assert(observed_chain_calls_total == SPLIT_COUNT);
      assert(observed_chain_pre_flushes == 2);
      assert(transport_calls == transports_before_split + 2);
      assert(queue.kbase.targets[PANVK_SUBQUEUE_COMPUTE] == target_before_split + 2);
      submit.command_buffer_count = 0;
      submit.command_buffers = NULL;
      for (unsigned i = 0; i < SPLIT_COUNT; i++)
         cs_builder_fini(&cmds[i].state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   }

   vk_sync_finish(NULL, expected_signal);
   free(expected_signal);
   expected_signal = NULL;

   {
      memcpy(model_targets, queue.kbase.targets, sizeof(model_targets));
      simple_mtx_init(&device.kbase.event_lock, mtx_plain);
      list_inithead(&device.kbase.event_queues);
      device.kbase.event_scheduler_initialized = true;
      list_addtail(&queue.kbase.event.device_link, &device.kbase.event_queues);
      queue.kbase.event.registered = true;
      assert(setenv("PANVK_KBASE_EXPERIMENT",
                    "apiVersion1.0,eventWaitNative", 1) == 0);

      struct event_test_event event_a, event_b, event_c;
      event_test_event_init(&event_a);
      event_test_event_init(&event_b);
      event_test_event_init(&event_c);
      struct panvk_event *a = &event_a.event;
      struct panvk_event *b = &event_b.event;
      struct panvk_event *c = &event_c.event;
      struct panvk_event *ab[] = {a, b};
      struct event_test_cmd wait_a, wait_b, wait_ab;
      struct event_test_cmd set_a, set_b, set_c, reset_b;
      event_test_cmd_init(&wait_a, 0x1000000, &a, 1, true,
                          PANVK_EVENT_UPDATE_NONE);
      event_test_cmd_init(&wait_b, 0x1100000, &b, 1, true,
                          PANVK_EVENT_UPDATE_NONE);
      event_test_cmd_init(&wait_ab, 0x1200000, ab, 2, true,
                          PANVK_EVENT_UPDATE_NONE);
      event_test_cmd_init(&set_a, 0x1300000, &a, 1, false,
                          PANVK_EVENT_UPDATE_SET);
      event_test_cmd_init(&set_b, 0x1400000, &b, 1, false,
                          PANVK_EVENT_UPDATE_SET);
      event_test_cmd_init(&set_c, 0x1500000, &c, 1, false,
                          PANVK_EVENT_UPDATE_SET);
      event_test_cmd_init(&reset_b, 0x1600000, &b, 1, false,
                          PANVK_EVENT_UPDATE_RESET);
      const uint64_t compute_offset = PANVK_SUBQUEUE_COMPUTE * 4096;
      event_stream_log_active = true;
      event_stream_count = 0;

      struct vk_sync *signal_first = event_test_fence();
      assert(event_test_submit(&queue, &set_a, NULL) == VK_SUCCESS);
      assert(event_test_submit(&queue, &wait_a, signal_first) == VK_SUCCESS);
      assert(event_stream_count == 2);
      assert(event_stream_log[0] == 0x1300000 + compute_offset);
      assert(event_stream_log[1] == 0x1000000 + compute_offset);
      assert(list_is_empty(&queue.kbase.event.deferred));
      assert(vk_sync_wait(NULL, signal_first, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_SUCCESS);
      event_test_fence_destroy(signal_first);
      assert(panvk_per_arch(kbase_event_host_update)(&device, a, false) ==
             VK_SUCCESS);

      event_stream_count = 0;
      struct vk_sync *multi = event_test_fence();
      unsigned transports_before_defer = transport_calls;
      assert(event_test_submit(&queue, &wait_ab, multi) == VK_SUCCESS);
      assert(transport_calls == transports_before_defer);
      assert(event_stream_count == 0 && event_test_pending(multi));
      assert(!list_is_empty(&queue.kbase.event.deferred));
      assert(event_test_submit(&queue, &set_c, NULL) == VK_SUCCESS);
      assert(event_stream_count == 1 && event_test_pending(multi));
      assert(event_test_submit(&queue, &set_a, NULL) == VK_SUCCESS);
      assert(event_stream_count == 2 && event_test_pending(multi));
      assert(event_test_submit(&queue, &set_b, NULL) == VK_SUCCESS);
      assert(event_stream_count == 4);
      assert(event_stream_log[0] == 0x1500000 + compute_offset);
      assert(event_stream_log[1] == 0x1300000 + compute_offset);
      assert(event_stream_log[2] == 0x1400000 + compute_offset);
      assert(event_stream_log[3] == 0x1200000 + compute_offset);
      assert(vk_sync_wait(NULL, multi, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_SUCCESS);
      assert(list_is_empty(&queue.kbase.event.deferred));
      event_test_fence_destroy(multi);
      assert(panvk_per_arch(kbase_event_host_update)(&device, a, false) ==
             VK_SUCCESS);
      assert(panvk_per_arch(kbase_event_host_update)(&device, b, false) ==
             VK_SUCCESS);
      assert(panvk_per_arch(kbase_event_host_update)(&device, c, false) ==
             VK_SUCCESS);

      event_stream_count = 0;
      struct vk_sync *first = event_test_fence();
      struct vk_sync *second = event_test_fence();
      assert(event_test_submit(&queue, &wait_a, first) == VK_SUCCESS);
      assert(event_test_submit(&queue, &wait_b, second) == VK_SUCCESS);
      assert(event_stream_count == 0);
      assert(event_test_pending(first) && event_test_pending(second));
      assert(event_test_submit(&queue, &set_b, NULL) == VK_SUCCESS);
      assert(event_stream_count == 1);
      assert(event_test_pending(first) && event_test_pending(second));
      assert(event_test_submit(&queue, &reset_b, NULL) == VK_SUCCESS);
      assert(event_stream_count == 2);
      assert(event_test_pending(first) && event_test_pending(second));
      assert(event_test_submit(&queue, &set_a, NULL) == VK_SUCCESS);
      assert(event_stream_count == 4);
      assert(event_stream_log[2] == 0x1300000 + compute_offset);
      assert(event_stream_log[3] == 0x1000000 + compute_offset);
      assert(vk_sync_wait(NULL, first, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_SUCCESS);
      assert(event_test_pending(second));
      assert(event_test_submit(&queue, &set_b, NULL) == VK_SUCCESS);
      assert(event_stream_count == 6);
      assert(event_stream_log[4] == 0x1400000 + compute_offset);
      assert(event_stream_log[5] == 0x1100000 + compute_offset);
      assert(vk_sync_wait(NULL, second, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_SUCCESS);
      event_test_fence_destroy(first);
      event_test_fence_destroy(second);
      assert(panvk_per_arch(kbase_event_host_update)(&device, a, false) ==
             VK_SUCCESS);
      assert(panvk_per_arch(kbase_event_host_update)(&device, b, false) ==
             VK_SUCCESS);

      event_stream_count = 0;
      struct vk_sync *host = event_test_fence();
      assert(event_test_submit(&queue, &wait_ab, host) == VK_SUCCESS);
      assert(event_stream_count == 0 && event_test_pending(host));
      for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         event_a.cells[i].seqno = 1;
         event_b.cells[i].seqno = 1;
      }
      assert(panvk_per_arch(kbase_event_host_update)(&device, a, true) ==
             VK_SUCCESS);
      assert(event_stream_count == 0 && event_test_pending(host));
      assert(panvk_per_arch(kbase_event_host_update)(&device, b, true) ==
             VK_SUCCESS);
      assert(event_stream_count == 1);
      assert(event_stream_log[0] == 0x1200000 + compute_offset);
      assert(vk_sync_wait(NULL, host, 0, VK_SYNC_WAIT_COMPLETE, 0) ==
             VK_SUCCESS);
      event_test_fence_destroy(host);
      for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         event_a.cells[i].seqno = 0;
      assert(panvk_per_arch(kbase_event_host_update)(&device, a, false) ==
             VK_SUCCESS);

      event_stream_count = 0;
      struct vk_sync *teardown = event_test_fence();
      assert(event_test_submit(&queue, &wait_a, teardown) == VK_SUCCESS);
      assert(event_stream_count == 0 && event_test_pending(teardown));
      kbase_event_queue_cleanup(&queue);
      assert(event_test_pending(teardown));
      event_test_fence_destroy(teardown);

      list_del(&queue.kbase.event.device_link);
      queue.kbase.event.registered = false;
      device.kbase.event_scheduler_initialized = false;
      simple_mtx_destroy(&device.kbase.event_lock);
      event_stream_log_active = false;
      assert(unsetenv("PANVK_KBASE_EXPERIMENT") == 0);
      event_test_cmd_fini(&wait_a);
      event_test_cmd_fini(&wait_b);
      event_test_cmd_fini(&wait_ab);
      event_test_cmd_fini(&set_a);
      event_test_cmd_fini(&set_b);
      event_test_cmd_fini(&set_c);
      event_test_cmd_fini(&reset_b);
   }

   queue.kbase.desc_alias = (void *)0x9000;
   struct pan_kmod_bo ring_bo = {.dev = &kdev};
   queue.render_desc_ringbuf.bo = &ring_bo;
   cleanup_active = true;
   fail_stop_queue = queue.kbase.queues[PANVK_SUBQUEUE_VERTEX_TILER];
   unsigned destroyed_before_stop = heap_destroy_calls;
   assert(!kbase_compute_cleanup(&queue));
   assert(device.kbase.quarantined);
   assert(cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   assert(cleanup_queue_unref_calls == 0 && cleanup_alias_destroy_calls == 0);
   assert(cleanup_bo_unref_calls == 0 && cleanup_backing_put_calls == 0);
   assert(heap_destroy_calls == destroyed_before_stop);
   assert(queue.kbase.heap && queue.kbase.retired_heap && queue.kbase.desc_alias);
   assert(queue.kbase.init_stream == &init_stream);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      assert(queue.kbase.queues[i] && queue.subqueues[i].context.bo);
   cleanup_stop_calls = 0;
   fail_stop_queue = NULL;
   initial_heap = NULL;
   assert(kbase_compute_cleanup(&queue));
   assert(cleanup_stop_calls == PANVK_SUBQUEUE_COUNT);
   assert(cleanup_queue_unref_calls == PANVK_SUBQUEUE_COUNT);
   assert(cleanup_alias_destroy_calls == 1 && cleanup_backing_put_calls == 1);
   assert(cleanup_bo_unref_calls == PANVK_SUBQUEUE_COUNT + 2);
   assert(heap_destroy_calls == destroyed_before_stop + 2);
   assert(!queue.kbase.heap && !queue.kbase.retired_heap && !queue.kbase.desc_alias);
   assert(!queue.kbase.init_stream && !queue.tiler_heap.desc.bo);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      assert(!queue.kbase.queues[i] && !queue.subqueues[i].context.bo);
      cs_builder_fini(&graphics.state.cs[i].builder);
   }

   return 0;
}

/* KCPU probe stubs.  The probe is off unless PANVK_DEBUG=kcpu_event, but the
 * submit path still references these, so the test needs definitions. */
struct kbase_csf_kcpu { int unused; };
struct kbase_csf_kcpu *
kbase_csf_kcpu_create(struct kbase_csf_context *ctx)
{
   return NULL;
}

void
kbase_csf_kcpu_destroy(struct kbase_csf_kcpu *kcpu)
{
}

int
kbase_csf_kcpu_cqs_wait(struct kbase_csf_kcpu *kcpu, uint64_t addr, uint32_t val)
{
   return -1;
}

int
kbase_csf_kcpu_fence_signal(struct kbase_csf_kcpu *kcpu, int *fd)
{
   return -1;
}
