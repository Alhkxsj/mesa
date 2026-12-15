/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_csf_encode.h"
#include "genxml/gen_macros.h"

#include <assert.h>
#include <string.h>

#define ENCODE_NAME_(arch) panvk_v##arch##_kbase_csf_encode
#define ENCODE_NAME(arch) ENCODE_NAME_(arch)

static uint64_t
test_reg64(const uint32_t *registers, unsigned index, unsigned count)
{
   assert(!(index & 1) && index + 1 < count);
   return registers[index] | ((uint64_t)registers[index + 1] << 32);
}

static void
test_timeline_u64(struct panvk_kbase_csf_encode_info info)
{
   static const struct {
      uint64_t previous;
      uint64_t value;
   } cases[] = {
      {UINT32_MAX - 1, (uint64_t)UINT32_MAX + 1},
      {0, UINT64_C(1) << 32},
      {UINT64_C(1) << 32, (UINT64_C(1) << 48) + 3},
      {(UINT64_C(1) << 63) - 1, (UINT64_C(1) << 63) + 1},
      {0, UINT64_MAX},
      {UINT64_MAX - 1, UINT64_MAX},
   };
   static const unsigned register_counts[] = {8, 96, 254};

   for (unsigned r = 0; r < sizeof(register_counts) / sizeof(register_counts[0]); r++) {
      info.register_count = register_counts[r];
      for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
         struct panvk_kbase_timeline_wait wait = {
            .address = 0x900000,
            .value = cases[c].value,
         };
         struct panvk_kbase_timeline_signal signal = {
            .address = 0xa00000,
            .previous_value = cases[c].previous,
            .value = cases[c].value,
            .add_value = cases[c].value - cases[c].previous,
         };
         info.timeline_waits = &wait;
         info.timeline_wait_count = 1;
         info.timeline_signals = &signal;
         info.timeline_signal_count = 1;

         uint64_t commands[256] = {0};
         uint32_t size = 0;
         assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
         uint32_t registers[256] = {0};
         unsigned waits = 0, signals = 0;
         unsigned wait_index = UINT32_MAX, call_index = UINT32_MAX;
         unsigned signal_index = UINT32_MAX;
         for (unsigned i = 0; i < size / 8; i++) {
            uint8_t opcode = commands[i] >> 56;
            if (opcode == MALI_CS_OPCODE_MOVE32) {
               struct MALI_CS_MOVE32 packet;
               MALI_CS_MOVE32_unpack(
                  (const struct mali_cs_move32_packed *)&commands[i], &packet);
               assert(packet.destination < info.register_count);
               registers[packet.destination] = packet.immediate;
            } else if (opcode == MALI_CS_OPCODE_MOVE48) {
               struct MALI_CS_MOVE48 packet;
               MALI_CS_MOVE48_unpack(
                  (const struct mali_cs_move48_packed *)&commands[i], &packet);
               assert(!(packet.destination & 1));
               assert(packet.destination + 1 < info.register_count);
               registers[packet.destination] = packet.immediate;
               registers[packet.destination + 1] = packet.immediate >> 32;
            } else if (opcode == MALI_CS_OPCODE_CALL) {
               call_index = i;
            } else if (opcode == MALI_CS_OPCODE_SYNC_WAIT64) {
               struct MALI_CS_SYNC_WAIT64 packet;
               MALI_CS_SYNC_WAIT64_unpack(
                  (const struct mali_cs_sync_wait64_packed *)&commands[i], &packet);
               assert(!packet.error_reject);
               assert(packet.condition == MALI_CS_CONDITION_GREATER);
               assert(test_reg64(registers, packet.address, info.register_count) ==
                      wait.address);
               uint64_t threshold = test_reg64(registers, packet.data,
                                                info.register_count);
               assert(threshold == wait.value - 1);
               assert(!(cases[c].previous > threshold));
               assert(wait.value > threshold);
               wait_index = i;
               waits++;
            } else if (opcode == MALI_CS_OPCODE_SYNC_ADD64) {
               struct MALI_CS_SYNC_ADD64 packet;
               MALI_CS_SYNC_ADD64_unpack(
                  (const struct mali_cs_sync_add64_packed *)&commands[i], &packet);
               uint64_t address = test_reg64(registers, packet.address,
                                              info.register_count);
               if (address != signal.address)
                  continue;
               assert(packet.error_propagate);
               assert(packet.scope == MALI_CS_SYNC_SCOPE_SYSTEM);
               uint64_t add = test_reg64(registers, packet.data,
                                          info.register_count);
               assert(add == signal.add_value);
               assert(signal.previous_value + add == signal.value);
               signal_index = i;
               signals++;
            } else {
               assert(opcode != MALI_CS_OPCODE_SYNC_ADD32);
            }
         }
         assert(waits == 1 && signals == 1);
         assert(wait_index < call_index && call_index < signal_index);

         uint32_t exact_size = size;
         assert(ENCODE_NAME(PAN_ARCH)(&info, commands, exact_size, &size));
         assert(size == exact_size);
         uint64_t before[256];
         memcpy(before, commands, sizeof(before));
         assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, exact_size - 8, &size));
         assert(size == 0 && memcmp(before, commands, sizeof(before)) == 0);

         wait.address += 4;
         assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
         wait.address -= 4;
         signal.address += 4;
         assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
      }
   }
}

int
main(void)
{
   struct panvk_kbase_csf_encode_info info = {
      .register_count = 96,
      .unpreserved_count = 4,
      .scoreboard_count = 8,
      .ls_slot = 0,
      .flush_slot = 2,
      .deferred_slot = 1,
      .iterator_slot = 3,
      .iterator_mask = 0xf8,
      .context_register = 0,
      .resource_mask = 1,
      .context_address = 0x100000,
      .heap_address = 0x200000,
      .stream_address = 0x300000,
      .stream_size = 256,
      .flush_id = 17,
      .seqno_address = 0x400000,
   };
   uint64_t commands[256];
   uint32_t size = 0;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   assert(size > 0 && size <= sizeof(commands) && !(size & 7));
   test_timeline_u64(info);
   unsigned flush_index = UINT32_MAX, call_index = UINT32_MAX;
   unsigned all_wait_index = UINT32_MAX, sync_index = UINT32_MAX;
   unsigned flush_wait_index = UINT32_MAX;
   unsigned state_count = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      uint8_t opcode = commands[i] >> 56;
#if PAN_ARCH >= 11
      if (opcode == MALI_CS_OPCODE_SET_STATE_IMM32) {
         struct MALI_CS_SET_STATE_IMM32 packet;
         MALI_CS_SET_STATE_IMM32_unpack(
            (const struct mali_cs_set_state_imm32_packed *)&commands[i], &packet);
         if (packet.state == MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT)
            assert(packet.value == (1u << info.iterator_slot));
         if (packet.state == MALI_CS_SET_STATE_TYPE_SB_MASK_STREAM)
            assert(packet.value == (info.iterator_mask & ~(1u << info.iterator_slot)));
         state_count++;
      }
#endif
      if (opcode == MALI_CS_OPCODE_FLUSH_CACHE2) {
         struct MALI_CS_FLUSH_CACHE2 packet;
         MALI_CS_FLUSH_CACHE2_unpack((const struct mali_cs_flush_cache2_packed *)&commands[i], &packet);
         assert(packet.wait_mask == 0 && packet.signal_slot == info.flush_slot);
         assert(packet.l2_flush_mode == MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE);
         assert(packet.lsc_flush_mode == MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE);
         assert(packet.other_flush_mode == MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
         assert(packet.latest_flush_id == 94);
         flush_index = i;
      }
      if (opcode == MALI_CS_OPCODE_CALL)
         call_index = i;
      if (opcode == MALI_CS_OPCODE_WAIT) {
         struct MALI_CS_WAIT packet;
         MALI_CS_WAIT_unpack((const struct mali_cs_wait_packed *)&commands[i], &packet);
         if (packet.wait_mask == 0xff)
            all_wait_index = i;
         if (packet.wait_mask == (1u << info.flush_slot))
            flush_wait_index = i;
      }
      if (opcode == MALI_CS_OPCODE_SYNC_ADD64) {
         struct MALI_CS_SYNC_ADD64 packet;
         MALI_CS_SYNC_ADD64_unpack((const struct mali_cs_sync_add64_packed *)&commands[i], &packet);
         assert(packet.error_propagate && packet.scope == MALI_CS_SYNC_SCOPE_SYSTEM);
         assert(packet.wait_mask == 0 && packet.signal_slot == 0);
         assert(packet.address == 92 && packet.data == 94);
         sync_index = i;
      }
   }
   assert(flush_index < flush_wait_index && flush_wait_index < call_index);
   assert(call_index < all_wait_index && all_wait_index < sync_index);
   assert(sync_index + 1 == size / 8 - 1);
   assert((commands[size / 8 - 1] >> 56) == MALI_CS_OPCODE_ERROR_BARRIER);
#if PAN_ARCH >= 11
   assert(state_count == 5);
#else
   assert(state_count == 0);
#endif
   memset(commands, 0xa5, sizeof(commands));
   uint64_t before[256];
   memcpy(before, commands, sizeof(before));
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, 8, &size) && size == 0);
   assert(memcmp(before, commands, sizeof(before)) == 0);
   info.deferred_slot = info.flush_slot;
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   info.deferred_slot = 1;
   info.context_register = UINT32_MAX;
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   info.context_register = 0;
   info.register_count = 95;
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   info.register_count = 96;
   info.stream_address = UINT64_C(0x1000000000030000);
   info.seqno_address = UINT64_C(0x1000000000040000);
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned baseline_size = size;

   /* Optional probe writeback: a second SYNC_ADD64 must be appended before the
    * error barrier, and the stream must still be well formed. */
   info.probe_address = UINT64_C(0x500000);
   info.probe_value = UINT64_C(0x1122334455667788);
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   assert(size > baseline_size);
   assert((commands[size / 8 - 1] >> 56) == MALI_CS_OPCODE_ERROR_BARRIER);

   unsigned add64_count = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      if ((commands[i] >> 56) != MALI_CS_OPCODE_SYNC_ADD64)
         continue;
      struct MALI_CS_SYNC_ADD64 packet;
      MALI_CS_SYNC_ADD64_unpack(
         (const struct mali_cs_sync_add64_packed *)&commands[i], &packet);
      assert(packet.error_propagate && packet.scope == MALI_CS_SYNC_SCOPE_SYSTEM);
      add64_count++;
   }
   assert(add64_count == 2);

   /* With the probe disabled again the stream must return to its baseline. */
   info.probe_address = 0;
   info.probe_value = 0;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   assert(size == baseline_size);

   const struct panvk_kbase_timeline_wait completion_wait = {
      .address = 0x700000,
      .value = 9,
   };
   const struct panvk_kbase_timeline_signal timeline_signal = {
      .address = 0x800000,
      .previous_value = 7,
      .value = 11,
      .add_value = 4,
   };
   info.completion_waits = &completion_wait;
   info.completion_wait_count = 1;
   info.timeline_signals = &timeline_signal;
   info.timeline_signal_count = 1;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned completion_wait_count = 0;
   unsigned timeline_add64_count = 0;
   unsigned timeline_call_index = UINT32_MAX;
   unsigned completion_wait_index = UINT32_MAX;
   for (unsigned i = 0; i < size / 8; i++) {
      uint8_t opcode = commands[i] >> 56;
      if (opcode == MALI_CS_OPCODE_CALL)
         timeline_call_index = i;
      if (opcode == MALI_CS_OPCODE_SYNC_WAIT64)
         completion_wait_count++;
      if (opcode == MALI_CS_OPCODE_SYNC_ADD64)
         timeline_add64_count++;
      if (opcode == MALI_CS_OPCODE_SYNC_WAIT64 &&
          timeline_call_index != UINT32_MAX)
         completion_wait_index = i;
   }
   assert(completion_wait_count == 1);
   assert(timeline_add64_count == 2);
   assert(timeline_call_index < completion_wait_index);

   /* GPU-side timeline waits: the wait is emitted before the call into the gated
    * stream so the CS blocks on the payload before any gated work can run.  The
    * captured vendor ring wait has exactly this shape: MOVE48 addr; MOVE32 lo;
    * MOVE32 hi; SYNC_WAIT64 with the threshold as value - 1, Condition =
    * Greater and no error reject. */
   info.completion_waits = NULL;
   info.completion_wait_count = 0;
   info.timeline_signals = NULL;
   info.timeline_signal_count = 0;
   const struct panvk_kbase_timeline_wait gating_wait = {
      .address = UINT64_C(0x910000),
      .value = 9,
   };
   info.timeline_waits = &gating_wait;
   info.timeline_wait_count = 1;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   uint64_t gating_regs[96] = {0};
   unsigned gating_flush_index = UINT32_MAX, gating_wait_index = UINT32_MAX;
   unsigned gating_call_index = UINT32_MAX, gating_wait64_count = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      uint8_t opcode = commands[i] >> 56;
      if (opcode == MALI_CS_OPCODE_MOVE32) {
         struct MALI_CS_MOVE32 packet;
         MALI_CS_MOVE32_unpack((const struct mali_cs_move32_packed *)&commands[i], &packet);
         assert(packet.destination < 96);
         gating_regs[packet.destination] = packet.immediate;
      } else if (opcode == MALI_CS_OPCODE_MOVE48) {
         struct MALI_CS_MOVE48 packet;
         MALI_CS_MOVE48_unpack((const struct mali_cs_move48_packed *)&commands[i], &packet);
         assert(packet.destination + 1 < 96);
         gating_regs[packet.destination] = packet.immediate;
         gating_regs[packet.destination + 1] = packet.immediate >> 32;
      } else if (opcode == MALI_CS_OPCODE_FLUSH_CACHE2) {
         gating_flush_index = i;
      } else if (opcode == MALI_CS_OPCODE_CALL) {
         gating_call_index = i;
      } else if (opcode == MALI_CS_OPCODE_SYNC_WAIT64) {
         struct MALI_CS_SYNC_WAIT64 packet;
         MALI_CS_SYNC_WAIT64_unpack((const struct mali_cs_sync_wait64_packed *)&commands[i], &packet);
         gating_wait64_count++;
         if (gating_wait_index != UINT32_MAX)
            continue;
         gating_wait_index = i;
         assert(!packet.error_reject);
         assert(packet.condition == MALI_CS_CONDITION_GREATER);
         /* The scratch pair: register_count is 96, so the address pair is
          * r92/r93 and the threshold pair r94/r95. */
         assert(packet.address == 92 && packet.data == 94);
         assert(gating_regs[packet.address] == gating_wait.address);
         assert(gating_regs[packet.address + 1] == 0);
         assert(gating_regs[packet.data] == gating_wait.value - 1);
         assert(gating_regs[packet.data + 1] == 0);
      }
   }
   assert(gating_wait64_count == 1);
   /* After the flush (so the load observes invalidated L2 state) and before the
    * call (so nothing gated can start early). */
   assert(gating_flush_index < gating_wait_index);
   assert(gating_wait_index < gating_call_index);

   info.timeline_waits = NULL;
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size) && size == 0);
   struct panvk_kbase_timeline_wait bad_wait = {
      .address = gating_wait.address + 2,
      .value = 9,
   };
   info.timeline_waits = &bad_wait;
   assert(!ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size) && size == 0);
   /* Value 0 is vacuously satisfied, so nothing is emitted for it. */
   bad_wait.address = gating_wait.address;
   bad_wait.value = 0;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned ungated_wait64_count = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      if ((commands[i] >> 56) == MALI_CS_OPCODE_SYNC_WAIT64)
         ungated_wait64_count++;
   }
   assert(ungated_wait64_count == 0);

   /* Register-only sync-point streams opt out of the pre-call cache flush. */
   info.timeline_waits = NULL;
   info.timeline_wait_count = 0;
   info.skip_pre_flush = true;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned skip_flush_count = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      if ((commands[i] >> 56) == MALI_CS_OPCODE_FLUSH_CACHE2)
         skip_flush_count++;
   }
   assert(skip_flush_count == 0);

   /* Multi-stream batching + submit-end post_clean (L2+LSC CLEAN, OTHER=NONE). */
   const struct panvk_kbase_csf_stream batch[3] = {
      { .address = 0x310000, .size = 64 },
      { .address = 0x320000, .size = 128 },
      { .address = 0x330000, .size = 256 },
   };
   info.skip_pre_flush = false;
   info.post_clean = true;
   info.stream_address = 0;
   info.stream_size = 0;
   info.streams = batch;
   info.stream_count = 3;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned batch_calls = 0;
   unsigned post_clean_count = 0;
   unsigned last_call_idx = 0;
   unsigned post_clean_idx = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      uint8_t opcode = commands[i] >> 56;
      if (opcode == MALI_CS_OPCODE_CALL) {
         batch_calls++;
         last_call_idx = i;
      } else if (opcode == MALI_CS_OPCODE_FLUSH_CACHE2) {
         struct MALI_CS_FLUSH_CACHE2 packet;
         MALI_CS_FLUSH_CACHE2_unpack(
            (const struct mali_cs_flush_cache2_packed *)&commands[i], &packet);
         if (packet.l2_flush_mode == MALI_CS_FLUSH_MODE_CLEAN &&
             packet.lsc_flush_mode == MALI_CS_FLUSH_MODE_CLEAN &&
             packet.other_flush_mode == MALI_CS_OTHER_FLUSH_MODE_NONE) {
            post_clean_count++;
            post_clean_idx = i;
         }
      }
   }
   assert(batch_calls == 3);
   assert(post_clean_count == 1);
   assert(post_clean_idx > last_call_idx);

   /* Pure tile-writeback FRAGMENT batches skip LSC clean (L2=CLEAN, LSC=NONE). */
   info.post_clean_skip_lsc = true;
   assert(ENCODE_NAME(PAN_ARCH)(&info, commands, sizeof(commands), &size));
   unsigned l2_only_clean_count = 0;
   unsigned l2_only_clean_idx = 0;
   last_call_idx = 0;
   for (unsigned i = 0; i < size / 8; i++) {
      uint8_t opcode = commands[i] >> 56;
      if (opcode == MALI_CS_OPCODE_CALL) {
         last_call_idx = i;
      } else if (opcode == MALI_CS_OPCODE_FLUSH_CACHE2) {
         struct MALI_CS_FLUSH_CACHE2 packet;
         MALI_CS_FLUSH_CACHE2_unpack(
            (const struct mali_cs_flush_cache2_packed *)&commands[i], &packet);
         if (packet.l2_flush_mode == MALI_CS_FLUSH_MODE_CLEAN &&
             packet.lsc_flush_mode == MALI_CS_FLUSH_MODE_NONE &&
             packet.other_flush_mode == MALI_CS_OTHER_FLUSH_MODE_NONE) {
            l2_only_clean_count++;
            l2_only_clean_idx = i;
         }
      }
   }
   assert(l2_only_clean_count == 1);
   assert(l2_only_clean_idx > last_call_idx);
   return 0;
}
