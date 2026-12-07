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

#include <string.h>

#include "genxml/cs_builder.h"
#include "panvk_kbase_csf_encode.h"

#define KBASE_ENCODE_NAME_(arch) panvk_v##arch##_kbase_csf_encode
#define KBASE_ENCODE_NAME(arch) KBASE_ENCODE_NAME_(arch)

static void
kbase_move64_to(struct cs_builder *b, struct cs_index dest, uint64_t value)
{
   if (value < (1ull << 48)) {
      cs_move48_to(b, dest, value);
      return;
   }
   struct cs_index low = {.type = CS_INDEX_REGISTER, .size = 1, .reg = dest.reg};
   struct cs_index high = {.type = CS_INDEX_REGISTER, .size = 1, .reg = dest.reg + 1};
   cs_move32_to(b, low, value);
   cs_move32_to(b, high, value >> 32);
}

/* Emit "block until *address > value - 1", i.e. until the 64-bit counter at
 * address is at least value.  The captured vendor ring wait for the same
 * condition is MOVE48 addr; MOVE32 lo; MOVE32 hi; SYNC_WAIT64, with the
 * threshold in the low 48 bits and Condition=GREATER, so the threshold is
 * written as two explicit MOVE32s: that also zeroes the high half of the
 * register pair instead of leaving it undefined.  The two halves are addressed
 * as plain single-register indices rather than through cs_extract32(), because
 * the scratch pair sits at the top of the register file reserved for the
 * kernel, which the builder's tuple helper refuses to hand out. */
static void
kbase_sync64_wait(struct cs_builder *b, struct cs_index addr64,
                  struct cs_index value64, uint64_t address, uint64_t value)
{
   if (!value)
      return;

   struct cs_index value_lo = {
      .type = CS_INDEX_REGISTER,
      .size = 1,
      .reg = value64.reg,
   };
   struct cs_index value_hi = {
      .type = CS_INDEX_REGISTER,
      .size = 1,
      .reg = value64.reg + 1,
   };

   cs_move48_to(b, addr64, address);
   cs_move32_to(b, value_lo, value - 1);
   cs_move32_to(b, value_hi, (value - 1) >> 32);
   cs_sync64_wait(b, false, MALI_CS_CONDITION_GREATER, value64, addr64);
}

static void
kbase_add_u64_const(struct cs_builder *b, struct cs_index reg64, uint64_t delta)
{
   if (!delta)
      return;

   uint32_t lo = (uint32_t)delta;
   while (lo) {
      uint32_t step = MIN2(lo, (uint32_t)INT32_MAX);
      cs_add_imm64(b, reg64, reg64, (int32_t)step);
      lo -= step;
   }

   uint32_t hi = (uint32_t)(delta >> 32);
   if (hi) {
      struct cs_index reg_hi = {
         .type = CS_INDEX_REGISTER,
         .size = 1,
         .reg = reg64.reg + 1,
      };
      while (hi) {
         uint32_t step = MIN2(hi, (uint32_t)INT32_MAX);
         cs_add_imm32(b, reg_hi, reg_hi, (int32_t)step);
         hi -= step;
      }
   }
}

static void
kbase_clean_caches(struct cs_builder *b,
                   const struct panvk_kbase_csf_encode_info *info,
                   struct cs_index flush_id)
{
   /* Clean dirty L2 (and LSC when shaders may have dirtied LSC) without
    * invalidating L2/LSC or Texture L1 (OTHER=NONE), keeping caches warm
    * across submits while ensuring coherent visibility for CPU readback,
    * WSI scanout, and timeline signals. Pure tile-writeback FRAGMENT batches
    * bypass Shader Core LSC and only need L2 CLEAN. */
   enum mali_cs_flush_mode lsc_mode = info->post_clean_skip_lsc
      ? MALI_CS_FLUSH_MODE_NONE
      : MALI_CS_FLUSH_MODE_CLEAN;
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, lsc_mode,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(0, info->flush_slot));
   cs_wait_slot(b, info->flush_slot);
}

static bool
panvk_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *info,
                       uint64_t *commands, uint32_t capacity_bytes,
                       uint32_t *size_bytes)
{
   uint64_t temporary[512];

   if (size_bytes)
      *size_bytes = 0;

   if (!info || !commands || !size_bytes || capacity_bytes < sizeof(uint64_t) ||
       (capacity_bytes & (sizeof(uint64_t) - 1)) ||
       info->register_count < 8 || info->register_count > UINT8_MAX ||
       (info->register_count & 1) ||
       info->unpreserved_count < 4 ||
       info->unpreserved_count > info->register_count ||
       info->scoreboard_count < 4 || info->scoreboard_count > CS_MAX_SB_COUNT ||
       info->ls_slot >= info->scoreboard_count ||
       info->flush_slot >= info->scoreboard_count ||
       info->deferred_slot >= info->scoreboard_count ||
       info->iterator_slot >= info->scoreboard_count ||
       info->deferred_slot == info->ls_slot ||
       info->deferred_slot == info->flush_slot ||
       info->deferred_slot == info->iterator_slot ||
       info->iterator_slot == info->ls_slot ||
       info->iterator_slot == info->flush_slot ||
       !info->iterator_mask ||
       (info->iterator_mask & ((1u << info->ls_slot) |
                               (1u << info->flush_slot) |
                               (1u << info->deferred_slot))) ||
       (info->iterator_mask & ~((1u << info->scoreboard_count) - 1)) ||
       !(info->iterator_mask & (1u << info->iterator_slot)) ||
       (info->context_register & 1) ||
       info->context_register >
          info->register_count - info->unpreserved_count ||
       info->register_count - info->unpreserved_count - info->context_register < 2 ||
       !info->resource_mask || (info->resource_mask & ~0xfu) ||
       !info->context_address ||
       (info->context_address & 0xf) ||
       (info->heap_address && (info->heap_address & 0xf)) ||
       (info->stream_count ? !info->streams
                           : (!info->stream_address || (info->stream_address & 7) ||
                              !info->stream_size || (info->stream_size & 7))) ||
       !info->seqno_address || (info->seqno_address & 0xf) ||
       (info->timeline_wait_count && !info->timeline_waits) ||
       (info->completion_wait_count && !info->completion_waits) ||
       (info->timeline_signal_count && !info->timeline_signals))
      return false;

   for (uint32_t i = 0; i < info->stream_count; i++) {
      if (!info->streams[i].address || (info->streams[i].address & 7) ||
          !info->streams[i].size || (info->streams[i].size & 7))
         return false;
   }

   for (uint32_t i = 0; i < info->completion_wait_count; i++) {
      if (!info->completion_waits[i].address ||
          (info->completion_waits[i].address & 0xf))
         return false;
   }
   for (uint32_t i = 0; i < info->timeline_wait_count; i++) {
      const struct panvk_kbase_timeline_wait *wait = &info->timeline_waits[i];
      if (!wait->address || (wait->address & 3))
         return false;
   }
   for (uint32_t i = 0; i < info->timeline_signal_count; i++) {
      const struct panvk_kbase_timeline_signal *signal =
         &info->timeline_signals[i];
      if (!signal->address || (signal->address & 3) ||
          !signal->add_value || signal->add_value > UINT32_MAX ||
          signal->value <= signal->previous_value ||
          signal->add_value != signal->value - signal->previous_value)
         return false;
   }

   struct cs_buffer buffer = {
      .cpu = temporary,
      .gpu = 0,
      .capacity = ARRAY_SIZE(temporary),
   };
   struct cs_builder_conf conf = {
      .nr_registers = info->register_count,
      .nr_kernel_registers = MAX2(info->unpreserved_count, 4),
      .ls_sb_slot = info->ls_slot,
   };
   struct cs_builder b;
   cs_builder_init(&b, &conf, buffer);

#if PAN_ARCH >= 11
   /* These endpoints are local to the CS group.  A cross-group timeline wait
    * is emitted in the stream itself (see the timeline_waits loop below), and
    * the signal payload is emitted by a system-scope SYNC_ADD32. */
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_ENDPOINT,
                      info->iterator_slot);
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT,
                      1u << info->iterator_slot);
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_OTHER,
                      info->ls_slot);
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                      info->deferred_slot);
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_STREAM,
                      info->iterator_mask & ~(1u << info->iterator_slot));
#else
   cs_set_scoreboard_entry(&b, info->iterator_slot, info->ls_slot);
#endif

   cs_req_res(&b, info->resource_mask);
   kbase_move64_to(&b, cs_reg64(&b, info->context_register), info->context_address);

   uint8_t scratch_reg = info->register_count - 4;
   struct cs_index addr64 = {
      .type = CS_INDEX_REGISTER,
      .size = 2,
      .reg = scratch_reg,
   };
   struct cs_index val32 = {
      .type = CS_INDEX_REGISTER,
      .size = 1,
      .reg = scratch_reg + 2,
   };
   struct cs_index val64 = {
      .type = CS_INDEX_REGISTER,
      .size = 2,
      .reg = scratch_reg + 2,
   };

   if (info->heap_address) {
      kbase_move64_to(&b, addr64, info->heap_address);
      cs_heap_set(&b, addr64);
   }

   if (!info->skip_pre_flush) {
      cs_move32_to(&b, val32, info->flush_id);
      cs_flush_caches(&b, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                      MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE, val32,
                      cs_defer(0, info->flush_slot));
      cs_wait_slot(&b, info->flush_slot);
   }

   /* The caller's CALL-time waits gate this stream's work, so they are emitted
    * before the call into it: the CS blocks here until every counter passes its
    * value.  Timeline payloads and queue seqnos are the same kind of monotone
    * 64-bit counter, and the signal entry uses this slot for its own
    * previous-value gate.  They follow the flush so the wait's load observes
    * invalidated L2 state, and precede the call so no gated work can run early. */
   for (uint32_t i = 0; i < info->timeline_wait_count; i++) {
      const struct panvk_kbase_timeline_wait *wait = &info->timeline_waits[i];
      kbase_sync64_wait(&b, addr64, val64, wait->address, wait->value);
   }

   bool has_deferred_progress =
      info->deferred_progress[0] || info->deferred_progress[1] ||
      info->deferred_progress[2];
   if (has_deferred_progress) {
      if ((info->progress_seqno_base_reg & 1) ||
          info->progress_seqno_base_reg + 6 >
             info->register_count - info->unpreserved_count) {
         cs_builder_fini(&b);
         return false;
      }
      for (uint32_t i = 0; i < 3; i++) {
         if (info->deferred_progress[i]) {
            kbase_add_u64_const(&b,
                                cs_reg64(&b, info->progress_seqno_base_reg + i * 2),
                                info->deferred_progress[i]);
         }
      }
   }

   if (info->stream_count) {
      for (uint32_t i = 0; i < info->stream_count; i++) {
         kbase_move64_to(&b, addr64, info->streams[i].address);
         cs_move32_to(&b, val32, info->streams[i].size);
         cs_call(&b, addr64, val32);
      }
   } else {
      kbase_move64_to(&b, addr64, info->stream_address);
      cs_move32_to(&b, val32, info->stream_size);
      cs_call(&b, addr64, val32);
   }

   /* Drain PanVK's Endpoint/Index scoreboard before signalling the payload.
    * The vendor 0xfffc mask batches endpoint dependencies within a group. */
   cs_wait_slots(&b, (1u << info->scoreboard_count) - 1);

   for (uint32_t i = 0; i < info->completion_wait_count; i++) {
      const struct panvk_kbase_timeline_wait *wait =
         &info->completion_waits[i];
      kbase_sync64_wait(&b, addr64, val64, wait->address, wait->value);
   }

   if (info->post_clean || info->timeline_signal_count)
      kbase_clean_caches(&b, info, val32);

   if (info->timeline_signal_count) {
      for (uint32_t i = 0; i < info->timeline_signal_count; i++) {
         const struct panvk_kbase_timeline_signal *signal =
            &info->timeline_signals[i];
         kbase_move64_to(&b, addr64, signal->address);
         cs_move32_to(&b, val32, signal->add_value);
         cs_sync32_add(&b, true, MALI_CS_SYNC_SCOPE_SYSTEM, val32, addr64,
                       cs_defer(0, info->deferred_slot));
         cs_wait_slot(&b, info->deferred_slot);
      }
   }

   kbase_move64_to(&b, addr64, info->seqno_address);
   kbase_move64_to(&b, val64, 1);
   cs_sync64_add(&b, true, MALI_CS_SYNC_SCOPE_SYSTEM, val64, addr64,
                 cs_defer(0, info->deferred_slot));

   /* Optional probe writeback.  A plain SYNC_ADD64 has no condition and never
    * blocks, so this cannot hang the queue; if the address is not mapped the
    * MMU fault is reported through the usual error path.
    */
   if (info->probe_address) {
      kbase_move64_to(&b, addr64, info->probe_address);
      kbase_move64_to(&b, val64, info->probe_value);
      cs_sync64_add(&b, true, MALI_CS_SYNC_SCOPE_SYSTEM, val64, addr64,
                    cs_defer(0, info->deferred_slot));
   }

   cs_error_barrier(&b);
   cs_end(&b);

   bool valid = cs_is_valid(&b);
   uint32_t size = valid ? cs_root_chunk_size(&b) : 0;
   cs_builder_fini(&b);

   if (!valid || size > capacity_bytes || size > sizeof(temporary))
      return false;

   memcpy(commands, temporary, size);
   *size_bytes = size;
   return true;
}

bool
KBASE_ENCODE_NAME(PAN_ARCH)(const struct panvk_kbase_csf_encode_info *info,
                            uint64_t *commands, uint32_t capacity_bytes,
                            uint32_t *size_bytes)
{
   return panvk_kbase_csf_encode(info, commands, capacity_bytes, size_bytes);
}
