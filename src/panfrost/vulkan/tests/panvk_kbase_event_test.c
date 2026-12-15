/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "drm-uapi/panthor_drm.h"
#include "genxml/cs_builder.h"
#include "kmod/kbase_csf.h"
#include "kmod/pan_kmod.h"
#include "panvk_cmd_buffer.h"
#include "panvk_device.h"
#include "panvk_event.h"
#include "panvk_physical_device.h"
#include "panvk_priv_bo.h"
#include "panvk_utrace.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "../csf/panvk_vX_event.c"
#include "../csf/panvk_vX_cmd_event.c"

#define TEST_ALLOCATION_COUNT 16
#define TEST_ALLOCATION_SIZE 4096
#define TEST_COMMAND_WORDS 512

struct test_allocation {
   struct panvk_priv_bo priv;
   struct pan_kmod_bo kbo;
   uint8_t host[TEST_ALLOCATION_SIZE];
   bool live;
};

static struct {
   struct panvk_device device;
   struct panvk_physical_device physical;
   struct pan_kmod_dev kdev;
   struct test_allocation allocations[TEST_ALLOCATION_COUNT];
   unsigned allocation_count;
   unsigned direct_calls;
   unsigned pool_calls;
   unsigned unref_calls;
   unsigned object_allocs;
   unsigned object_frees;
   unsigned flush_calls;
   unsigned queue_flush_calls;
   unsigned notify_calls;
   int notify_result;
   bool fail_direct;
   struct panvk_event *notify_event;
} fixture;

uint64_t panvk_debug;
const struct pan_kmod_ops kbase_kmod_ops;
static const struct pan_kmod_ops panthor_test_ops;

struct recorded_cmd {
   struct panvk_cmd_buffer cmd;
   uint64_t commands[PANVK_SUBQUEUE_COUNT][TEST_COMMAND_WORDS];
   bool ended;
};

struct decoded_wait {
   uint64_t address;
   uint32_t value;
   enum mali_cs_condition condition;
   bool error_reject;
};

static void *
test_alloc(void *user_data, size_t size, size_t alignment,
           VkSystemAllocationScope scope)
{
   assert(size && alignment <= 16);
   fixture.object_allocs++;
   return calloc(1, size);
}

static void *
test_realloc(void *user_data, void *original, size_t size, size_t alignment,
             VkSystemAllocationScope scope)
{
   assert(alignment <= 16);
   if (!size) {
      free(original);
      return NULL;
   }
   return realloc(original, size);
}

static void
test_free(void *user_data, void *memory)
{
   if (memory)
      fixture.object_frees++;
   free(memory);
}

static void
test_internal_notification(void *user_data, size_t size,
                           VkInternalAllocationType allocation_type,
                           VkSystemAllocationScope allocation_scope)
{
}

static const VkAllocationCallbacks test_allocator = {
   .pfnAllocation = test_alloc,
   .pfnReallocation = test_realloc,
   .pfnFree = test_free,
   .pfnInternalAllocation = test_internal_notification,
   .pfnInternalFree = test_internal_notification,
};

static struct test_allocation *
test_allocation_create(uint64_t size, uint32_t flags)
{
   assert(size <= TEST_ALLOCATION_SIZE);
   assert(fixture.allocation_count < TEST_ALLOCATION_COUNT);
   unsigned index = fixture.allocation_count++;
   struct test_allocation *alloc = &fixture.allocations[index];
   alloc->live = true;
   alloc->priv = (struct panvk_priv_bo){
      .dev = &fixture.device,
      .bo = &alloc->kbo,
      .addr = {
         .dev = 0x100000 + index * 0x10000,
         .host = alloc->host,
      },
      .refcnt = 1,
   };
   alloc->kbo = (struct pan_kmod_bo){
      .dev = &fixture.kdev,
      .size = size,
      .flags = flags,
   };
   memset(alloc->host, 0xa5, size);
   return alloc;
}

VkResult
panvk_priv_bo_create(struct panvk_device *dev, uint64_t size, uint32_t flags,
                     VkSystemAllocationScope scope, struct panvk_priv_bo **out)
{
   assert(dev == &fixture.device);
   fixture.direct_calls++;
   if (fixture.fail_direct)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   assert(size == sizeof(struct panvk_cs_sync32) * PANVK_SUBQUEUE_COUNT);
   assert(flags == PAN_KMOD_BO_FLAG_CSF_EVENT);
   assert(scope == VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   struct test_allocation *alloc = test_allocation_create(size, flags);
   *out = &alloc->priv;
   return VK_SUCCESS;
}

struct panvk_priv_mem
panvk_pool_alloc_mem(struct panvk_pool *pool,
                     struct panvk_pool_alloc_info info)
{
   assert(pool == &fixture.device.mempools.rw_nc);
   fixture.pool_calls++;
   assert(info.size == sizeof(struct panvk_cs_sync32) * PANVK_SUBQUEUE_COUNT);
   assert(info.alignment == 64);
   struct test_allocation *alloc =
      test_allocation_create(info.size, PAN_KMOD_BO_FLAG_GPU_UNCACHED);
   return (struct panvk_priv_mem){
      .bo = (uintptr_t)&alloc->priv | PANVK_PRIV_MEM_OWNED_BY_POOL,
   };
}

void
panvk_priv_bo_unref(struct panvk_priv_bo *bo)
{
   struct test_allocation *alloc = container_of(bo, struct test_allocation, priv);
   assert(alloc->live);
   alloc->live = false;
   fixture.unref_calls++;
}

void __wrap_pan_kmod_queue_bo_map_sync(
   struct pan_kmod_bo *bo, uint64_t offset, void *ptr, uint64_t size,
   enum pan_kmod_bo_sync_type type);
void __wrap_pan_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev);

void
__wrap_pan_kmod_queue_bo_map_sync(struct pan_kmod_bo *bo, uint64_t offset,
                                  void *ptr, uint64_t size,
                                  enum pan_kmod_bo_sync_type type)
{
   fixture.queue_flush_calls++;
}

void
__wrap_pan_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev)
{
   assert(dev == &fixture.kdev);
   fixture.flush_calls++;
}

VkResult __wrap___vk_errorf(const void *obj, VkResult error, const char *file,
                            int line, const char *format, ...);

VkResult
__wrap___vk_errorf(const void *obj, VkResult error, const char *file, int line,
                   const char *format, ...)
{
   return error;
}

VkResult
panvk_per_arch(kbase_event_host_update)(struct panvk_device *dev,
                                        struct panvk_event *event, bool set)
{
   return VK_SUCCESS;
}

int
kbase_csf_event_signal(struct kbase_csf_context *ctx)
{
   assert(ctx == fixture.device.kbase.ctx);
   assert(fixture.notify_event);
   assert(fixture.flush_calls == fixture.notify_calls + 1);
   const struct panvk_cs_sync32 *cells =
      panvk_priv_mem_host_addr(fixture.notify_event->syncobjs);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      assert(cells[i].seqno == 1);
   fixture.notify_calls++;
   return fixture.notify_result;
}

void
panvk_per_arch(panvk_instr_begin_work_slow)(enum panvk_subqueue_id id,
                                            struct panvk_cmd_buffer *cmdbuf,
                                            enum panvk_instr_work_type work_type)
{
}

void
panvk_per_arch(panvk_instr_end_work_slow)(
   enum panvk_subqueue_id id, struct panvk_cmd_buffer *cmdbuf,
   enum panvk_instr_work_type work_type,
   const struct panvk_instr_end_args *const args)
{
}

void
panvk_per_arch(flush_deferred_clears_for_image)(
   struct panvk_cmd_buffer *cmdbuf, const struct vk_image *image)
{
}

void
panvk_per_arch(flush_deferred_rp_end)(struct panvk_cmd_buffer *cmdbuf)
{
}

void
panvk_per_arch(flush_deferred_blit)(struct panvk_cmd_buffer *cmdbuf)
{
}

void
panvk_per_arch(panvk_instr_end_work_async_slow)(enum panvk_subqueue_id id,
                                           struct panvk_cmd_buffer *cmdbuf,
                                           enum panvk_instr_work_type work_type,
                                           const struct panvk_instr_end_args *const args,
                                           struct cs_async_op ts_async_op)
{
}

VkResult
panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(struct panvk_cmd_buffer *primary,
                                               struct panvk_cmd_buffer *secondary)
{
   return VK_SUCCESS;
}

VkResult
panvk_per_arch(device_init_poly_heap)(struct panvk_device *dev)
{
   return VK_SUCCESS;
}

void
panvk_per_arch(cmd_fb_barrier)(struct panvk_cmd_buffer *cmdbuf)
{
   (void)cmdbuf;
}

void
panvk_per_arch(utrace_copy_buffer)(struct u_trace_context *utctx, void *cmdstream,
                                   void *ts_from, uint64_t from_offset,
                                   void *ts_to, uint64_t to_offset,
                                   uint64_t size_B)
{
   assert(false);
}

static void
fixture_init(bool kbase)
{
   memset(&fixture, 0, sizeof(fixture));
   fixture.kdev.ops = kbase ? &kbase_kmod_ops : &panthor_test_ops;
   fixture.device.kmod.dev = &fixture.kdev;
   fixture.device.kbase.ctx = (struct kbase_csf_context *)(uintptr_t)0x1000;
   fixture.device.vk.base.type = VK_OBJECT_TYPE_DEVICE;
   fixture.device.vk.base.device = &fixture.device.vk;
   fixture.device.vk.physical = &fixture.physical.vk;
   fixture.device.csf.sb.count = 8;
   fixture.device.csf.sb.all_mask = 0xff;
   fixture.device.csf.sb.all_iters_mask = 0xf8;
   fixture.physical.kmod.dev = &fixture.kdev;
}

static struct panvk_event *
create_event(void)
{
   const VkEventCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO,
   };
   VkEvent handle = VK_NULL_HANDLE;
   VkResult result = panvk_per_arch(CreateEvent)(
      panvk_device_to_handle(&fixture.device), &info, &test_allocator, &handle);
   assert(result == VK_SUCCESS);
   assert(handle != VK_NULL_HANDLE);
   return panvk_event_from_handle(handle);
}

static void
destroy_event(struct panvk_event *event)
{
   panvk_per_arch(DestroyEvent)(panvk_device_to_handle(&fixture.device),
                                panvk_event_to_handle(event), &test_allocator);
}

static void
assert_cells_zero(struct panvk_event *event)
{
   const struct panvk_cs_sync32 *cells = panvk_priv_mem_host_addr(event->syncobjs);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      assert(cells[i].seqno == 0);
      assert(cells[i].error == 0);
   }
}

static void
recorded_init(struct recorded_cmd *recorded, VkCommandBufferLevel level,
              unsigned serial)
{
   memset(recorded, 0, sizeof(*recorded));
   recorded->cmd.vk.base.type = VK_OBJECT_TYPE_COMMAND_BUFFER;
   recorded->cmd.vk.base.device = &fixture.device.vk;
   recorded->cmd.vk.level = level;
   recorded->cmd.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
   const struct cs_builder_conf conf = {
      .nr_registers = 128,
      .nr_kernel_registers = 4,
      .ls_sb_slot = SB_ID(LS),
   };
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      const struct cs_buffer buffer = {
         .cpu = recorded->commands[i],
         .gpu = 0x400000 + serial * 0x100000 + i * 0x10000,
         .capacity = TEST_COMMAND_WORDS,
      };
      cs_builder_init(&recorded->cmd.state.cs[i].builder, &conf, buffer);
   }
   panvk_cs_barrier_state_reset_dirty(&recorded->cmd);
}

static void
recorded_finish(struct recorded_cmd *recorded)
{
   if (recorded->ended)
      return;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      cs_end(&recorded->cmd.state.cs[i].builder);
   recorded->ended = true;
}

static void
recorded_fini(struct recorded_cmd *recorded)
{
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      cs_builder_fini(&recorded->cmd.state.cs[i].builder);
   free(recorded->cmd.state.events);
   recorded->cmd.state.events = NULL;
}

static unsigned
decode_waits(struct recorded_cmd *recorded, unsigned subqueue,
             struct decoded_wait *waits, unsigned capacity)
{
   recorded_finish(recorded);
   struct cs_builder *b = &recorded->cmd.state.cs[subqueue].builder;
   const uint64_t *commands = b->root_chunk.buffer.cpu;
   unsigned command_count = cs_root_chunk_size(b) / sizeof(*commands);
   uint32_t regs[128] = {0};
   unsigned count = 0;
   for (unsigned i = 0; i < command_count; i++) {
      switch (commands[i] >> 56) {
      case MALI_CS_OPCODE_MOVE32: {
         struct MALI_CS_MOVE32 packet;
         MALI_CS_MOVE32_unpack(
            (const struct mali_cs_move32_packed *)&commands[i], &packet);
         assert(packet.destination < ARRAY_SIZE(regs));
         regs[packet.destination] = packet.immediate;
         break;
      }
      case MALI_CS_OPCODE_MOVE48: {
         struct MALI_CS_MOVE48 packet;
         MALI_CS_MOVE48_unpack(
            (const struct mali_cs_move48_packed *)&commands[i], &packet);
         assert(packet.destination + 1 < ARRAY_SIZE(regs));
         regs[packet.destination] = packet.immediate;
         regs[packet.destination + 1] = packet.immediate >> 32;
         break;
      }
      case MALI_CS_OPCODE_SYNC_WAIT32: {
         struct MALI_CS_SYNC_WAIT32 packet;
         MALI_CS_SYNC_WAIT32_unpack(
            (const struct mali_cs_sync_wait32_packed *)&commands[i], &packet);
         assert(packet.address + 1 < ARRAY_SIZE(regs));
         assert(packet.data < ARRAY_SIZE(regs));
         assert(count < capacity);
         waits[count++] = (struct decoded_wait){
            .address = regs[packet.address] |
                       ((uint64_t)regs[packet.address + 1] << 32),
            .value = regs[packet.data],
            .condition = packet.condition,
            .error_reject = packet.error_reject,
         };
         break;
      }
      default:
         break;
      }
   }
   return count;
}

static unsigned
count_opcode(struct recorded_cmd *recorded, unsigned subqueue,
             enum mali_cs_opcode opcode)
{
   recorded_finish(recorded);
   struct cs_builder *b = &recorded->cmd.state.cs[subqueue].builder;
   const uint64_t *commands = b->root_chunk.buffer.cpu;
   unsigned command_count = cs_root_chunk_size(b) / sizeof(*commands);
   unsigned count = 0;
   for (unsigned i = 0; i < command_count; i++)
      count += (commands[i] >> 56) == opcode;
   return count;
}

static void
assert_no_waits(struct recorded_cmd *recorded)
{
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct decoded_wait waits[1];
      assert(decode_waits(recorded, i, waits, ARRAY_SIZE(waits)) == 0);
   }
}

static void
assert_waits(struct recorded_cmd *recorded, unsigned subqueue,
             const uint64_t *addresses, unsigned address_count)
{
   struct decoded_wait waits[8];
   assert(decode_waits(recorded, subqueue, waits, ARRAY_SIZE(waits)) ==
          address_count);
   for (unsigned i = 0; i < address_count; i++) {
      assert(waits[i].address == addresses[i]);
      assert(waits[i].value == 0);
      assert(waits[i].condition == MALI_CS_CONDITION_GREATER);
      assert(!waits[i].error_reject);
   }
}

static void
record_wait(struct recorded_cmd *recorded, struct panvk_event *event,
            VkPipelineStageFlags2 src, VkPipelineStageFlags2 dst)
{
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = src,
      .dstStageMask = dst,
   };
   const VkDependencyInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   VkEvent handle = panvk_event_to_handle(event);
   panvk_per_arch(CmdWaitEvents2)(panvk_cmd_buffer_to_handle(&recorded->cmd),
                                  1, &handle, &info);
   assert(recorded->cmd.state.contains_event_waits);
   recorded_finish(recorded);
}

static void
test_native_allocation_and_host_set(void)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   assert(fixture.direct_calls == 1 && fixture.pool_calls == 0);
   assert(fixture.allocation_count == 1);
   assert(fixture.allocations[0].kbo.flags == PAN_KMOD_BO_FLAG_CSF_EVENT);
   assert(event->syncobjs.bo == (uintptr_t)&fixture.allocations[0].priv);
   assert_cells_zero(event);
   assert(panvk_per_arch(GetEventStatus)(panvk_device_to_handle(&fixture.device),
                                         panvk_event_to_handle(event)) ==
          VK_EVENT_RESET);

   fixture.notify_event = event;
   assert(panvk_per_arch(SetEvent)(panvk_device_to_handle(&fixture.device),
                                   panvk_event_to_handle(event)) == VK_SUCCESS);
   assert(fixture.flush_calls == 1 && fixture.notify_calls == 1);
   assert(panvk_per_arch(GetEventStatus)(panvk_device_to_handle(&fixture.device),
                                         panvk_event_to_handle(event)) ==
          VK_EVENT_SET);

   assert(panvk_per_arch(ResetEvent)(panvk_device_to_handle(&fixture.device),
                                     panvk_event_to_handle(event)) == VK_SUCCESS);
   assert_cells_zero(event);
   assert(fixture.flush_calls == 1 && fixture.notify_calls == 1);

   fixture.notify_result = -EIO;
   assert(panvk_per_arch(SetEvent)(panvk_device_to_handle(&fixture.device),
                                   panvk_event_to_handle(event)) ==
          VK_ERROR_DEVICE_LOST);
   assert(fixture.flush_calls == 2 && fixture.notify_calls == 2);
   destroy_event(event);
   assert(fixture.unref_calls == 1);
   assert(fixture.object_allocs == fixture.object_frees);

   fixture.fail_direct = true;
   const VkEventCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO,
   };
   VkEvent handle = VK_NULL_HANDLE;
   assert(panvk_per_arch(CreateEvent)(panvk_device_to_handle(&fixture.device),
                                      &info, &test_allocator, &handle) ==
          VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(handle == VK_NULL_HANDLE);
   assert(fixture.direct_calls == 2 && fixture.pool_calls == 0);
   assert(fixture.object_allocs == fixture.object_frees);
}

static void
test_panthor_allocation_unchanged(void)
{
   fixture_init(false);
   struct panvk_event *event = create_event();
   assert(fixture.direct_calls == 0 && fixture.pool_calls == 1);
   assert(fixture.allocations[0].kbo.flags == PAN_KMOD_BO_FLAG_GPU_UNCACHED);
   assert_cells_zero(event);
   fixture.notify_event = event;
   assert(panvk_per_arch(SetEvent)(panvk_device_to_handle(&fixture.device),
                                   panvk_event_to_handle(event)) == VK_SUCCESS);
   assert(fixture.flush_calls == 0 && fixture.notify_calls == 0);
   destroy_event(event);
   assert(fixture.unref_calls == 0);
   assert(fixture.object_allocs == fixture.object_frees);
}

static void
test_fallback_for_stages(VkPipelineStageFlags2 src, VkPipelineStageFlags2 dst,
                         unsigned expected_subqueue)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1);
   record_wait(&recorded, event, src, dst);
   uint64_t address = panvk_priv_mem_dev_addr(event->syncobjs) +
                      expected_subqueue * sizeof(struct panvk_cs_sync32);
   assert_waits(&recorded, expected_subqueue, &address, 1);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i != expected_subqueue) {
         struct decoded_wait waits[1];
         assert(decode_waits(&recorded, i, waits, ARRAY_SIZE(waits)) == 0);
      }
   }
   recorded_fini(&recorded);
   destroy_event(event);
}

static void
test_none_to_none_is_wait_free(void)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2);
   record_wait(&recorded, event, VK_PIPELINE_STAGE_2_NONE,
               VK_PIPELINE_STAGE_2_NONE);
   assert_no_waits(&recorded);
   recorded_fini(&recorded);
   destroy_event(event);
}

static void
test_all_destinations_get_fallback(void)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 3);
   record_wait(&recorded, event, VK_PIPELINE_STAGE_2_HOST_BIT,
               VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      uint64_t address = panvk_priv_mem_dev_addr(event->syncobjs) +
                         i * sizeof(struct panvk_cs_sync32);
      assert_waits(&recorded, i, &address, 1);
   }
   recorded_fini(&recorded);
   destroy_event(event);
}

static void
test_source_specific_waits(VkPipelineStageFlags2 src,
                           VkPipelineStageFlags2 dst,
                           unsigned source_subqueue,
                           unsigned destination_subqueue)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 4);
   record_wait(&recorded, event, src, dst);
   uint64_t address = panvk_priv_mem_dev_addr(event->syncobjs) +
                      source_subqueue * sizeof(struct panvk_cs_sync32);
   assert_waits(&recorded, source_subqueue, &address, 1);
   if (destination_subqueue != source_subqueue)
      assert_waits(&recorded, destination_subqueue, &address, 1);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i != source_subqueue && i != destination_subqueue) {
         struct decoded_wait waits[1];
         assert(decode_waits(&recorded, i, waits, ARRAY_SIZE(waits)) == 0);
      }
   }
   recorded_fini(&recorded);
   destroy_event(event);
}

static void
test_two_events_are_all_waited(void)
{
   fixture_init(true);
   struct panvk_event *events[2] = {create_event(), create_event()};
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 5);
   VkMemoryBarrier2 barriers[2];
   VkDependencyInfo infos[2];
   VkEvent handles[2];
   for (unsigned i = 0; i < 2; i++) {
      barriers[i] = (VkMemoryBarrier2){
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      };
      infos[i] = (VkDependencyInfo){
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &barriers[i],
      };
      handles[i] = panvk_event_to_handle(events[i]);
   }
   panvk_per_arch(CmdWaitEvents2)(panvk_cmd_buffer_to_handle(&recorded.cmd),
                                  2, handles, infos);
   recorded_finish(&recorded);
   uint64_t addresses[2];
   for (unsigned i = 0; i < 2; i++) {
      addresses[i] = panvk_priv_mem_dev_addr(events[i]->syncobjs) +
                     PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync32);
   }
   assert_waits(&recorded, PANVK_SUBQUEUE_COMPUTE, addresses, 2);
   struct decoded_wait waits[1];
   assert(decode_waits(&recorded, PANVK_SUBQUEUE_VERTEX_TILER, waits, 1) == 0);
   assert(decode_waits(&recorded, PANVK_SUBQUEUE_FRAGMENT, waits, 1) == 0);
   recorded_fini(&recorded);
   for (unsigned i = 0; i < 2; i++)
      destroy_event(events[i]);
}

static void
test_secondary_propagation_without_hoisting(void)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd secondary;
   struct recorded_cmd primary;
   recorded_init(&secondary, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 6);
   record_wait(&secondary, event, VK_PIPELINE_STAGE_2_NONE,
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
   recorded_init(&primary, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 7);
   VkCommandBuffer secondary_handle = panvk_cmd_buffer_to_handle(&secondary.cmd);
   panvk_per_arch(CmdExecuteCommands)(panvk_cmd_buffer_to_handle(&primary.cmd),
                                      1, &secondary_handle);
   recorded_finish(&primary);
   assert(primary.cmd.state.contains_event_waits);
   uint64_t address = panvk_priv_mem_dev_addr(event->syncobjs) +
                      PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync32);
   assert_waits(&secondary, PANVK_SUBQUEUE_COMPUTE, &address, 1);
   assert_no_waits(&primary);
   assert(count_opcode(&primary, PANVK_SUBQUEUE_COMPUTE,
                       MALI_CS_OPCODE_CALL) == 1);
   recorded_fini(&primary);
   recorded_fini(&secondary);
   destroy_event(event);
}

static void
test_device_set_does_not_notify_host(void)
{
   fixture_init(true);
   struct panvk_event *event = create_event();
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 8);
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_NONE,
   };
   const VkDependencyInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   fixture.notify_event = event;
   panvk_per_arch(CmdSetEvent2)(panvk_cmd_buffer_to_handle(&recorded.cmd),
                                panvk_event_to_handle(event), &info);
   recorded_finish(&recorded);
   assert(fixture.notify_calls == 0 && fixture.flush_calls == 0);
   assert_cells_zero(event);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_COMPUTE,
                       MALI_CS_OPCODE_SYNC_SET32) == 1);
   recorded_fini(&recorded);
   destroy_event(event);
}

static void
test_barrier_back_to_back_all_commands_pruned(void)
{
   fixture_init(true);
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 9);
   const VkMemoryBarrier2 mb = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .srcAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .dstAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
   };
   const VkDependencyInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mb,
   };
   VkCommandBuffer cmd = panvk_cmd_buffer_to_handle(&recorded.cmd);
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &info);
   uint32_t pos_after_first[PANVK_SUBQUEUE_COUNT];
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      pos_after_first[i] = recorded.cmd.state.cs[i].builder.cur_chunk.pos;

   /* Back-to-back identical ALL_COMMANDS barrier with no intervening work
    * must be a complete no-op on every subqueue. */
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &info);
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      assert(recorded.cmd.state.cs[i].builder.cur_chunk.pos ==
             pos_after_first[i]);

   recorded_finish(&recorded);
   /* First barrier omits redundant RO L1 flush on read-only VERTEX_TILER. */
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_VERTEX_TILER,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 0);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_FRAGMENT,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 1);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_COMPUTE,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 1);
   recorded_fini(&recorded);
}

static void
test_barrier_compute_only_activity_skips_idle_vt_frag(void)
{
   fixture_init(true);
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 10);
   const VkMemoryBarrier2 mb = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .srcAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .dstAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
   };
   const VkDependencyInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mb,
   };
   VkCommandBuffer cmd = panvk_cmd_buffer_to_handle(&recorded.cmd);
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &info);

   /* Emit work on COMPUTE only, leaving VT and FRAG idle. */
   struct cs_builder *comp_b = &recorded.cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder;
   cs_move32_to(comp_b, cs_scratch_reg32(comp_b, 0), 1);
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &info);

   recorded_finish(&recorded);
   /* Barrier 1: VT=0, FRAG=1, COMP=1 FLUSH_CACHE2; VT=1, FRAG=1, COMP=1 SYNC_ADD64.
    * Barrier 2 (COMPUTE-only activity): only COMPUTE flushes and signals! */
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_VERTEX_TILER,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 0);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_FRAGMENT,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 1);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_COMPUTE,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 2);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_VERTEX_TILER,
                       MALI_CS_OPCODE_SYNC_ADD64) == 1);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_FRAGMENT,
                       MALI_CS_OPCODE_SYNC_ADD64) == 1);
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_COMPUTE,
                       MALI_CS_OPCODE_SYNC_ADD64) == 2);
   recorded_fini(&recorded);
}

static void
test_barrier_split_exec_then_ro_l1_preserves_flush(void)
{
   fixture_init(true);
   struct recorded_cmd recorded;
   recorded_init(&recorded, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 11);
   VkCommandBuffer cmd = panvk_cmd_buffer_to_handle(&recorded.cmd);

   const VkMemoryBarrier2 drain = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .srcAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .dstAccessMask =
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
   };
   const VkDependencyInfo drain_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &drain,
   };
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &drain_info);

   /* Emit work on COMPUTE, then synchronize execution-only (no RO L1 access)
    * with VERTEX_SHADER, then immediately issue an RO L1 visibility barrier. */
   struct cs_builder *comp_b = &recorded.cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder;
   cs_move32_to(comp_b, cs_scratch_reg32(comp_b, 0), 1);

   const VkMemoryBarrier2 exec_only = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
      .dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
   };
   const VkDependencyInfo exec_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &exec_only,
   };
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &exec_info);

   const VkMemoryBarrier2 ro_vis = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
   };
   const VkDependencyInfo ro_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &ro_vis,
   };
   panvk_per_arch(CmdPipelineBarrier2)(cmd, &ro_info);

   recorded_finish(&recorded);
   /* Even though COMPUTE->VT execution was already synced by exec_only,
    * ro_vis MUST still flush RO L1 on VERTEX_TILER! */
   assert(count_opcode(&recorded, PANVK_SUBQUEUE_VERTEX_TILER,
                       MALI_CS_OPCODE_FLUSH_CACHE2) == 1);
   recorded_fini(&recorded);
}

int
main(void)
{
   test_native_allocation_and_host_set();
   test_panthor_allocation_unchanged();
   test_fallback_for_stages(VK_PIPELINE_STAGE_2_NONE,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            PANVK_SUBQUEUE_COMPUTE);
   test_fallback_for_stages(VK_PIPELINE_STAGE_2_HOST_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                            PANVK_SUBQUEUE_VERTEX_TILER);
   test_fallback_for_stages(VK_PIPELINE_STAGE_2_HOST_BIT,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            PANVK_SUBQUEUE_FRAGMENT);
   test_none_to_none_is_wait_free();
   test_all_destinations_get_fallback();
   test_source_specific_waits(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              PANVK_SUBQUEUE_COMPUTE,
                              PANVK_SUBQUEUE_FRAGMENT);
   test_source_specific_waits(VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              PANVK_SUBQUEUE_VERTEX_TILER,
                              PANVK_SUBQUEUE_COMPUTE);
   test_source_specific_waits(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              PANVK_SUBQUEUE_FRAGMENT,
                              PANVK_SUBQUEUE_COMPUTE);
   test_two_events_are_all_waited();
   test_secondary_propagation_without_hoisting();
   test_device_set_does_not_notify_host();
   test_barrier_back_to_back_all_commands_pruned();
   test_barrier_compute_only_activity_skips_idle_vt_frag();
   test_barrier_split_exec_then_ro_l1_preserves_flush();
   return 0;
}
