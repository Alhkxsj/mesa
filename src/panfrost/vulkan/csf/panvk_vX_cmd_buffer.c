/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2026 Arm Ltd.
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <string.h>

#include "drm-uapi/panthor_drm.h"

#include "genxml/gen_macros.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_pool.h"
#include "panvk_cmd_push_constant.h"
#include "panvk_cmd_ts.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_instance.h"
#include "panvk_instr.h"
#include "panvk_meta.h"
#include "panvk_physical_device.h"
#include "panvk_priv_bo.h"
#include "panvk_tracepoints.h"
#include "panvk_utrace.h"

#include "pan_desc.h"
#include "pan_encoder.h"
#include "pan_props.h"
#include "pan_samples.h"

#include "util/bitscan.h"
#include "poly/geometry.h"
#include "vk_descriptor_update_template.h"
#include "vk_format.h"
#include "vk_synchronization.h"

static void
emit_tls(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   unsigned core_id_range = pan_query_core_id_range(&phys_dev->kmod.dev->props);

   if (cmdbuf->state.tls.info.tls.size) {
      unsigned thread_tls_alloc =
         pan_query_thread_tls_alloc(&phys_dev->kmod.dev->props);
      unsigned size = pan_get_total_stack_size(cmdbuf->state.tls.info.tls.size,
                                               thread_tls_alloc, core_id_range);

      cmdbuf->state.tls.info.tls.ptr =
         panvk_cmd_alloc_dev_mem(cmdbuf, tls, size, 4096).gpu;
   }

   assert(!cmdbuf->state.tls.info.wls.size);

   if (cmdbuf->state.tls.desc.cpu) {
      GENX(pan_emit_tls)(&cmdbuf->state.tls.info, cmdbuf->state.tls.desc.cpu);
   }
}

/**
 * Write all sync point updates to seqno registers and reset the relative sync
 * points to 0.
 */
static void
flush_sync_points(struct panvk_cmd_buffer *cmdbuf, uint8_t subqueue_mask)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      if (!(subqueue_mask & BITFIELD_BIT(i)))
         continue;

      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);

      if (!cs_is_valid(b)) {
         fprintf(stderr, "CS_INVALID subqueue=%u root_size=%zu cur_pos=%zu\n",
                 i, (size_t)b->root_chunk.size, (size_t)b->cur_chunk.pos);
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }

      cs_update_progress_seqno(b) {
         for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            uint32_t rel_sync_point = cmdbuf->state.cs[j].relative_sync_point;

            if (!rel_sync_point)
               continue;

            cs_add_imm64(b, cs_progress_seqno_reg(b, j),
                         cs_progress_seqno_reg(b, j), rel_sync_point);
         }
      }
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cmdbuf->state.cs[i].relative_sync_point = 0;
}

static void
finish_cs(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue,
          bool skip_cache_clean)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, subqueue);

   cs_wait_slots(b, dev->csf.sb.all_mask);

   /* save CS error if non-zero (Panthor reads subq_ctx->last_error in
    * gpu_queue_check_status(); kbase checks kbase_csf_context_status_fast()
    * and ring cs_error_barrier(), never reading last_error, so skip the
    * blocking pointer-chased cs_flush_loads() stall on kbase). */
   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
       !panvk_device_uses_kbase(dev)) {
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index error = cs_scratch_reg32(b, 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_load32_to(b, error, sync_addr,
                   sizeof(struct panvk_cs_sync64) * subqueue +
                      offsetof(struct panvk_cs_sync64, error));
      cs_flush_loads(b);

      cs_if(b, MALI_CS_CONDITION_NEQUAL, error) {
         cs_store32(b, error, cs_subqueue_ctx_reg(b),
                    offsetof(struct panvk_cs_subqueue_context, last_error));
         cs_flush_stores(b);
      }
   }

   /* We need a clean because descriptor/CS memory can be returned to the
    * command pool where they get recycled. If we don't clean dirty cache lines,
    * those cache lines might get evicted asynchronously and their content
    * pushed back to main memory after the CPU has written new stuff there. */
   if (!skip_cache_clean) {
      struct cs_index flush_id = cs_scratch_reg32(b, 0);

      panvk_per_arch(panvk_instr_begin_work)(subqueue, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_FLUSH_CACHE);
      cs_move32_to(b, flush_id, 0);
      cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                      MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                      cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
      struct panvk_instr_end_args instr_info_flush = {
         .flush_cache = {
            .l2 = MALI_CS_FLUSH_MODE_CLEAN,
            .lsc = MALI_CS_FLUSH_MODE_CLEAN,
            .other = MALI_CS_OTHER_FLUSH_MODE_NONE,
         }};
      panvk_per_arch(panvk_instr_end_work)(
         subqueue, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE, &instr_info_flush);
   }

   /* If this is a secondary command buffer, we don't poison the reg file to
    * preserve the render pass context. We also don't poison the reg file if the
    * last render pass was suspended. In practice we could preserve only the
    * registers that matter, but this is a debug feature so let's keep things
    * simple with this all-or-nothing approach. */
   if (PANVK_DEBUG(CS) &&
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
       !cmdbuf->state.gfx.render.suspended) {
      static const reg_perm_cb_t ctx_reg_perms[PANVK_SUBQUEUE_COUNT] = {
         [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_ctx_reg_perm,
         [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_ctx_reg_perm,
         [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_ctx_reg_perm,
      };
      static const reg_perm_cb_t default_reg_perms[PANVK_SUBQUEUE_COUNT] = {
         [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_reg_perm,
         [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_reg_perm,
         [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_reg_perm,
      };
      const reg_perm_cb_t ctx_perm = ctx_reg_perms[subqueue];
      const reg_perm_cb_t default_perm = default_reg_perms[subqueue];

      cs_update_cmdbuf_regs(b) {
         /* Poison all cmdbuf registers to make sure we don't inherit state from
          * a previously executed cmdbuf. */
         for (uint32_t i = 0; i <= PANVK_CS_REG_SCRATCH_END; i++) {
            /* If the default or context access has the WR bit, we're good to
             * poison, otherwise we assume this is a RO register that's expected
             * to stay zero. */
             if ((default_perm(b, i) | ctx_perm(b, i)) & CS_REG_WR)
                cs_move32_to(b, cs_reg32(b, i), 0xdead | i << 24);
         }
      }
   }

   struct panvk_instr_end_args instr_info_cmdbuf = {.cmdbuf = {
                                                       .flags = cmdbuf->flags,
                                                    }};
   panvk_per_arch(panvk_instr_end_work)(
      subqueue, cmdbuf, PANVK_INSTR_WORK_TYPE_CMDBUF, &instr_info_cmdbuf);

   cs_end(&cmdbuf->state.cs[subqueue].builder);
}

static void
finish_queries(struct panvk_cmd_buffer *cmdbuf)
{
   enum panvk_subqueue_id signal_queue = PANVK_QUERY_TS_INFO_SUBQUEUE;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, signal_queue);
   struct cs_index next = cs_scratch_reg64(b, 6);
   struct cs_index syncobj = cs_scratch_reg64(b, 2);
   struct cs_index signal_val = cs_scratch_reg32(b, 4);

   cs_load64_to(
      b, next, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain.head));

   /* If there are queries to signal, wait for other subqueues before
    * signalling the syncobjs. */
   struct panvk_cs_deps deps = {0};
   deps.dst[signal_queue].wait_subqueue_mask =
      BITFIELD_MASK(PANVK_SUBQUEUE_COUNT) & ~BITFIELD_BIT(signal_queue);
   deps.dst[signal_queue].conditional = true;
   deps.dst[signal_queue].cond_value = next;
   deps.dst[signal_queue].cond = MALI_CS_CONDITION_NEQUAL;
   /* Wait for DEFERRED_SYNC in addition to LS so that we don't overtake the
    * deferred SYNC_ADDs added after frag jobs. */
   u_foreach_bit(i, deps.dst[signal_queue].wait_subqueue_mask)
      deps.src[i].wait_sb_mask = SB_MASK(LS) | SB_MASK(DEFERRED_SYNC);
   panvk_per_arch(emit_barrier)(cmdbuf, deps);

   cs_single_link_list_for_each_from(b, next, struct panvk_cs_timestamp_query,
                                     node) {
      cs_load64_to(b, syncobj, next,
                   offsetof(struct panvk_cs_timestamp_query, avail));

      cs_move32_to(b, signal_val, 1);
      cs_sync32_set(b, true, panvk_cs_signal_scope(cmdbuf), signal_val,
                    syncobj,
                    cs_defer(SB_IMM_MASK, SB_ID(DEFERRED_SYNC)));
   }

   cs_move64_to(b, next, 0);
   cs_store64(
      b, next, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain.head));
   cs_flush_stores(b);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(EndCommandBuffer)(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, NULL);

   const bool has_timestamp_queries =
      cmdbuf->state.contains_timestamp_queries;
#ifdef HAVE_PAN_KMOD_KBASE
   const bool kbase_compute = panvk_device_uses_kbase(
      to_panvk_device(cmdbuf->vk.base.device));
#else
   const bool kbase_compute = false;
#endif

   /* Finishing queries requires a barrier. We don't want to do that more
    * often than necessary. At the end of a primary is usually enough.
    * Additionally, simultaneous use secondaries also need to flush if they
    * contain timestamp query writes to avoid adding the same node more than
    * once into panvk_cs_subqueue_context::render.ts_chain. */
   const bool sim_use_sec_with_ts =
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
      (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
      cmdbuf->state.contains_timestamp_queries;
   if ((cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
        unlikely(sim_use_sec_with_ts)) &&
       (!kbase_compute || has_timestamp_queries))
      finish_queries(cmdbuf);

   emit_tls(cmdbuf);

   uint8_t work_subqueues = 0;
   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = &cmdbuf->state.cs[i].builder;
      if (b->root_chunk.size != 0 || b->cur_chunk.pos != 0)
         work_subqueues |= BITFIELD_BIT(i);
   }
   cmdbuf->state.work_subqueues = work_subqueues;
   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cmdbuf->state.final_sync_points[i] = cmdbuf->state.cs[i].relative_sync_point;

   const bool is_secondary =
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
   /* On primary kbase command buffers with at least one active subqueue, leave
    * completely idle subqueues (e.g. COMPUTE on pure-graphics frames) empty
    * instead of emitting register-only progress_seqno updates + ringing their
    * CSF doorbell. kbase_compute_submit_immediate() accumulates final_sync_points
    * on the CPU and flushes them in the ring prologue before the idle subqueue's
    * next real stream executes. */
   const bool defer_idle_subqueues =
      kbase_compute && !is_secondary && work_subqueues != 0 &&
      !PANVK_DEBUG(ALIAS_WRITEBACK) && !PANVK_DEBUG(ALIAS_GEOMETRY);

   flush_sync_points(cmdbuf,
                     defer_idle_subqueues
                        ? work_subqueues
                        : BITFIELD_MASK(PANVK_SUBQUEUE_COUNT));

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   /* Secondary command buffers run inline via cs_call inside a primary; never
    * drain L2+LSC mid-frame at secondary end. On kbase with submit batching,
    * cs_pool/desc_pool are ACE-Lite IO_COHERENT and a single submit-end CLEAN
    * is emitted in the ring epilogue right before seqno publication. */
   const bool defer_clean_to_submit =
      is_secondary || (kbase_compute && PANVK_PERF(KBASE_SUBMIT_BATCH));
   const bool skip_vt_clean =
      kbase_compute &&
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
      (work_subqueues & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) &&
      !cmdbuf->state.gfx.render.suspended &&
      !cmdbuf->state.vt_writes_global &&
      !cmdbuf->state.vt_has_unwaited_writes &&
      !cmdbuf->state.contains_timestamp_queries &&
      !cmdbuf->state.uses_poly_heap &&
      !u_trace_has_points(&cmdbuf->utrace.uts[PANVK_SUBQUEUE_VERTEX_TILER]) &&
      !PANVK_DEBUG(DUMP) &&
      !dev->vk.enabled_features.vertexPipelineStoresAndAtomics;
   cmdbuf->state.skip_vt_clean = skip_vt_clean;

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = &cmdbuf->state.cs[i].builder;

      if (!cs_is_valid(b)) {
         fprintf(stderr, "CS_INVALID_END subqueue=%u root_size=%zu cur_pos=%zu\n",
                 i, (size_t)b->root_chunk.size, (size_t)b->cur_chunk.pos);
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
      } else if (kbase_compute && !(work_subqueues & BITFIELD_BIT(i))) {
         if (defer_idle_subqueues) {
            /* Subqueue was 100% empty before flush_sync_points() and skipped
             * above: keep root_chunk empty so submit skips ringing its doorbell. */
            continue;
         }
         /* A subqueue with no work before flush_sync_points() either is
          * completely empty or contains only register-only progress_seqno
          * updates (ADD_IMM64), so it never needs a full L2+LSC cache clean.
          * Keep a trivial COMPUTE finish_cs when the entire command buffer is
          * empty so empty-cmdbuf submit tests still emit one stream. */
         if (work_subqueues != 0 || i != PANVK_SUBQUEUE_COMPUTE ||
             b->root_chunk.size != 0 || b->cur_chunk.pos != 0)
            cs_end(b);
         else
            finish_cs(cmdbuf, i, defer_clean_to_submit);
      } else {
         finish_cs(cmdbuf, i,
                   defer_clean_to_submit ||
                      (i == PANVK_SUBQUEUE_VERTEX_TILER && skip_vt_clean));
      }
   }

   panvk_pool_flush_maps(&cmdbuf->cs_pool);
   panvk_pool_flush_maps(&cmdbuf->desc_pool);

   return vk_command_buffer_end(&cmdbuf->vk);
}

static inline bool
panvk_skip_clean_rol1_enabled(void)
{
   static int cached = -1;
   int v = p_atomic_read_relaxed(&cached);
   if (unlikely(v < 0)) {
      const char *env = getenv("PANVK_SKIP_CLEAN_ROL1");
      v = (env && *env && strcmp(env, "0") == 0) ? 0 : 1;
      p_atomic_set(&cached, v);
   }
   return v != 0;
}

static inline bool
panvk_defer_clear_membar_enabled(void)
{
   static int cached = -1;
   int v = p_atomic_read_relaxed(&cached);
   if (unlikely(v < 0)) {
      const char *env = getenv("PANVK_DEFER_CLEAR_MEMBAR");
      v = (env && *env && strcmp(env, "0") == 0) ? 0 : 1;
      p_atomic_set(&cached, v);
   }
   return v != 0;
}

static void
panvk_cs_barrier_sync_activity(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const bool vt_can_write =
      dev->vk.enabled_features.vertexPipelineStoresAndAtomics;

   for (uint32_t s = 0; s < PANVK_SUBQUEUE_COUNT; s++) {
      struct panvk_cs_state *cs_state = &cmdbuf->state.cs[s];
      struct cs_builder *b = &cs_state->builder;

      if (b->cur_chunk.buffer.cpu != cs_state->last_barrier_chunk ||
          b->cur_chunk.pos != cs_state->last_barrier_pos ||
          b->blocks.stack != NULL) {
         const bool inline_copy_only =
            s == PANVK_SUBQUEUE_COMPUTE &&
            b->blocks.stack == NULL &&
            cs_state->last_inline_copy_chunk != NULL &&
            b->cur_chunk.buffer.cpu == cs_state->last_inline_copy_chunk &&
            b->cur_chunk.pos == cs_state->last_inline_copy_pos;

         for (uint32_t d = 0; d < PANVK_SUBQUEUE_COUNT; d++)
            cmdbuf->state.barrier_unsynced_src[d] |= BITFIELD_BIT(s);

         if (!inline_copy_only)
            cmdbuf->state.ro_l1_populated = true;

         if (s != PANVK_SUBQUEUE_VERTEX_TILER || vt_can_write) {
            if (cmdbuf->state.ro_l1_populated || !panvk_skip_clean_rol1_enabled())
               cmdbuf->state.barrier_ro_l1_dirty =
                  BITFIELD_MASK(PANVK_SUBQUEUE_COUNT);
            cmdbuf->state.barrier_push_ubo_dirty =
               BITFIELD_MASK(PANVK_SUBQUEUE_COUNT);
         }
      }
   }
}

static void
add_execution_dependency(uint32_t wait_masks[static PANVK_SUBQUEUE_COUNT],
                         uint32_t src_subqueues, uint32_t dst_subqueues,
                         VkPipelineStageFlags2 src_stages,
                         VkPipelineStageFlags2 dst_stages,
                         const uint8_t *unsynced_src,
                         uint32_t *waited_srcs_out)
{
   const bool dst_host = dst_stages & VK_PIPELINE_STAGE_2_HOST_BIT;

   /* nothing to wait */
   if (!src_subqueues || (!dst_subqueues && !dst_host)) {
      if (waited_srcs_out)
         *waited_srcs_out = 0;
      return;
   }

   uint32_t waited_srcs = dst_host ? src_subqueues : 0;

   u_foreach_bit(i, dst_subqueues) {
      /* each dst subqueue should wait for all src subqueues */
      uint32_t wait_mask = src_subqueues;
      if (unsynced_src)
         wait_mask &= unsynced_src[i];

      switch (i) {
      case PANVK_SUBQUEUE_VERTEX_TILER:
         /* Indirect draw buffers are read from the command stream, and
          * load/store operations are synchronized with the LS scoreboard
          * immediately after the read, so no need to wait in that case.
          */
         if ((src_stages & panvk_get_subqueue_stages(i)) ==
             VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT)
            wait_mask &= ~BITFIELD_BIT(i);
         break;
      case PANVK_SUBQUEUE_FRAGMENT:
         /* The fragment subqueue always waits for the tiler subqueue already.
          * Explicit waits can be skipped.
          */
         wait_mask &= ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
         break;
      default:
         break;
      }

      wait_masks[i] |= wait_mask;
      waited_srcs |= wait_mask;
   }

   /* Even though FRAGMENT skips an explicit sync_wait on VERTEX_TILER (due to
    * implicit tiler->fragment ordering per render pass), VERTEX_TILER must
    * still self-wait when it is a real producer so a prior pass's vertex/tiler
    * jobs finish before the next pass's tiler job begins.
    */
   uint32_t frag_src_mask = src_subqueues;
   if (unsynced_src)
      frag_src_mask &= unsynced_src[PANVK_SUBQUEUE_FRAGMENT];
   if ((dst_subqueues & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) &&
       (frag_src_mask & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) &&
       (src_stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER)) !=
          VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT)
      waited_srcs |= BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);

   /* The host does not wait for src subqueues; waited src subqueues self-wait
    * before signaling sync objects or completing for host visibility.
    */
   u_foreach_bit(i, waited_srcs)
      wait_masks[i] |= BITFIELD_BIT(i);

   if (waited_srcs_out)
      *waited_srcs_out = waited_srcs;
}

static void
collect_subqueue_cache_flushes(struct panvk_cmd_buffer *cmdbuf,
                               struct panvk_cs_deps *deps,
                               const uint32_t wait_masks[static PANVK_SUBQUEUE_COUNT],
                               uint32_t src_subqueues, uint32_t dst_subqueues,
                               struct panvk_sync_scope src,
                               struct panvk_sync_scope dst,
                               bool prune_idle)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   /* Note on the cache organization:
    *
    * - L2 cache is unified, so all changes to this cache are automatically
    *   visible to all GPU sub-components (shader cores, tiler, ...). This
    *   means we only need to flush when the host (AKA CPU) is involved.
    * - LS caches (which are basically just read-write L1 caches) are coherent
    *   with each other and with the L2 cache, so again, we only need to flush
    *   when the host is involved.
    * - Other read-only L1 caches (like the ones in front of the texture unit)
    *   are not coherent with the LS or L2 caches, and thus need to be
    *   invalidated any time a write happens.
    *
    * Translating to the Vulkan memory model:
    *
    * - The device domain is the L2 cache.
    * - An availability operation from device writes to the device domain is
    *   nop.
    * - A visibility operation from the device domain to device accesses that
    *   are coherent with L2/LS is nop.
    * - A visibility operation from the device domain to device accesses that
    *   are incoherent with L2/LS invalidates the other RO L1 caches on the
    *   participating subqueues only (avoiding redundant flushes and waking
    *   idle subqueues such as COMPUTE on pure graphics barriers).
    * - A host-to-device domain operation invalidates all caches on consuming
    *   dst subqueues.
    * - A device-to-host domain operation flushes L2/LS on producing src
    *   subqueues.
    */
   const VkAccessFlags2 ro_l1_access =
      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
      VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT;

   /* host-to-device domain op: only consuming GPU subqueues need invalidation */
   if ((src.access & VK_ACCESS_2_HOST_WRITE_BIT) && dst_subqueues) {
      u_foreach_bit(i, dst_subqueues) {
         deps->src[i].cache_flush.l2 |= MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE;
         deps->src[i].cache_flush.lsc |= MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE;
         deps->src[i].cache_flush.others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
      }
   }

   /* device-to-host domain op: only producing GPU subqueues need L2/LSC clean */
   if ((dst.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) &&
       src_subqueues) {
      u_foreach_bit(i, src_subqueues) {
         deps->src[i].cache_flush.l2 |= MALI_CS_FLUSH_MODE_CLEAN;
         deps->src[i].cache_flush.lsc |= MALI_CS_FLUSH_MODE_CLEAN;
      }
   }

   /* visibility op for non-coherent RO L1 caches: filter per consumer subqueue
    * against its actual dst stages rather than blindly across all subqueues.
    */
   if (dst.access & ro_l1_access) {
      uint32_t ro_dst_subqueues = 0;
      u_foreach_bit(i, dst_subqueues) {
         const VkPipelineStageFlags2 sq_dst_stages =
            dst.stages & panvk_get_subqueue_stages(i);
         const VkAccessFlags2 sq_dst_access =
            vk_filter_dst_access_flags2(sq_dst_stages, dst.access);
         if (sq_dst_access & ro_l1_access)
            ro_dst_subqueues |= BITFIELD_BIT(i);
      }

      if (prune_idle)
         ro_dst_subqueues &= cmdbuf->state.barrier_ro_l1_dirty;

      if (ro_dst_subqueues) {
         if (!src_subqueues) {
            u_foreach_bit(i, ro_dst_subqueues)
               deps->src[i].cache_flush.others |=
                  MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
         } else {
            uint32_t flush_src_subqueues = src_subqueues;
            /* When vertexPipelineStoresAndAtomics is disabled, VERTEX_TILER
             * never writes to Vulkan memory (XFB runs on COMPUTE). If another
             * producing subqueue already flushes RO L1 and every consuming
             * subqueue waits on it, omit the redundant flush on VERTEX_TILER. */
            if (!dev->vk.enabled_features.vertexPipelineStoresAndAtomics &&
                (flush_src_subqueues &
                 ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER))) {
               uint32_t writer_srcs =
                  flush_src_subqueues &
                  ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
               bool all_wait_on_writers = true;
               u_foreach_bit(d, ro_dst_subqueues) {
                  if ((wait_masks[d] & writer_srcs) != writer_srcs) {
                     all_wait_on_writers = false;
                     break;
                  }
               }
               if (all_wait_on_writers)
                  flush_src_subqueues = writer_srcs;
            }

            u_foreach_bit(s, flush_src_subqueues)
               deps->src[s].cache_flush.others |=
                  MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;

            /* If a consuming subqueue skips an explicit wait on any source
             * subqueue (e.g. BY_REGION intra-RP barrier or FRAGMENT omitting
             * explicit sync_wait on VERTEX_TILER), also invalidate on dst so
             * the visibility op is guaranteed to execute before dst reads.
             */
            u_foreach_bit(d, ro_dst_subqueues) {
               if ((wait_masks[d] & flush_src_subqueues) != flush_src_subqueues)
                  deps->src[d].cache_flush.others |=
                     MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
            }
         }
      }
   }
}

static void
collect_cs_deps_masked(struct panvk_cmd_buffer *cmdbuf,
                       const VkDependencyInfo *info,
                       struct panvk_sync_scope src, struct panvk_sync_scope dst,
                       uint32_t src_sq_mask, uint32_t dst_sq_mask,
                       struct panvk_cs_deps *deps, bool prune_idle)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_masks[PANVK_SUBQUEUE_COUNT] = {0};
   uint32_t src_subqueues = 0;
   uint32_t dst_subqueues = 0;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      const VkPipelineStageFlags2 sq_stages = panvk_get_subqueue_stages(i);
      if (src.stages & sq_stages)
         src_subqueues |= BITFIELD_BIT(i);
      if (dst.stages & sq_stages)
         dst_subqueues |= BITFIELD_BIT(i);
   }
   src_subqueues &= src_sq_mask;
   dst_subqueues &= dst_sq_mask;

   const bool has_host_op =
      (src.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
      (dst.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
      (src.access & VK_ACCESS_2_HOST_WRITE_BIT) ||
      (dst.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT));
   const bool can_prune = prune_idle && !has_host_op;

   uint32_t waited_srcs = 0;
   add_execution_dependency(wait_masks, src_subqueues, dst_subqueues,
                            src.stages, dst.stages,
                            can_prune ? cmdbuf->state.barrier_unsynced_src : NULL,
                            &waited_srcs);

   if (cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf)) {
      if (info->dependencyFlags & VK_DEPENDENCY_BY_REGION_BIT) {
         /* Instead of doing an actual fragment job dependency, use a FB
          * barrier instead.
          */
         deps->needs_fb_barrier = true;
         wait_masks[PANVK_SUBQUEUE_FRAGMENT] &=
            ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
      }

      /* From the Vulkan 1.4.335 spec:
       *
       *    VUID-vkCmdPipelineBarrier-dependencyFlags-07891
       *
       *    "If vkCmdPipelineBarrier is called within a render pass
       *    instance, and the source stage masks of any memory barriers
       *    include framebuffer-space stages, then dependencyFlags must
       *    include VK_DEPENDENCY_BY_REGION_BIT"
       */
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         assert(!(wait_masks[i] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)));

      /* skip the tiler subqueue self-wait because we use the same
       * scoreboard slot for the idvs jobs
       */
      wait_masks[PANVK_SUBQUEUE_VERTEX_TILER] &=
         ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (wait_masks[i] & BITFIELD_BIT(i)) {
         /* We need to self-wait for all previously submitted jobs, and given
          * the iterator scoreboard is a moving target, we just wait for the
          * whole dynamic scoreboard range.
          */
         deps->src[i].wait_sb_mask |= dev->csf.sb.all_iters_mask;
      }

      deps->dst[i].wait_subqueue_mask |= wait_masks[i];
   }

   const uint32_t effective_src_subqueues =
      can_prune ? waited_srcs : src_subqueues;

   collect_subqueue_cache_flushes(cmdbuf, deps, wait_masks,
                                  effective_src_subqueues, dst_subqueues,
                                  src, dst, can_prune);

   if (dst.access & VK_ACCESS_2_UNIFORM_READ_BIT) {
      if ((dst.stages & (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT)) &&
          (!can_prune ||
           (cmdbuf->state.barrier_push_ubo_dirty &
            BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER))))
         deps->dirty_vs_push_ubo = true;
      if ((dst.stages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) &&
          (!can_prune ||
           (cmdbuf->state.barrier_push_ubo_dirty &
            BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))))
         deps->dirty_fs_push_ubo = true;
      if ((dst.stages & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) &&
          (!can_prune ||
           (cmdbuf->state.barrier_push_ubo_dirty &
            BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE))))
         deps->dirty_cs_push_ubo = true;
   }
}

static void
collect_cs_deps(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                struct panvk_sync_scope src, struct panvk_sync_scope dst,
                struct panvk_cs_deps *deps, bool prune_idle)
{
   collect_cs_deps_masked(cmdbuf, info, src, dst, ~0u, ~0u, deps, prune_idle);
}

static inline uint32_t
buffer_barrier_subqueue_mask(const struct panvk_sync_scope *scope)
{
   /* Buffer TRANSFER_WRITE ops (CmdCopyBuffer, CmdUpdateBuffer, CmdFillBuffer,
    * CmdCopyImageToBuffer) execute strictly on COMPUTE, never FRAGMENT. Only
    * AFBC CmdCopyBufferToImage reads a buffer on FRAGMENT (TRANSFER_READ).
    * Stripping FRAGMENT on pure buffer TRANSFER_WRITE scopes avoids false
    * FRAGMENT -> VERTEX_TILER stalls that break TBDR overlap. */
   const VkPipelineStageFlags2 transfer_expanded =
      VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT |
      VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
   if (scope->stages && !(scope->stages & ~transfer_expanded) &&
       (scope->access & VK_ACCESS_2_TRANSFER_WRITE_BIT) &&
       !(scope->access & VK_ACCESS_2_TRANSFER_READ_BIT))
      return ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
   return ~0u;
}

static void
normalize_dependency(struct panvk_sync_scope *src,
                     struct panvk_sync_scope *dst,
                     uint32_t src_qfi, uint32_t dst_qfi)
{
   /* Perform queue family ownership transfer if src and dst are unequal. */
   if (src_qfi != dst_qfi) {
      /* queue family acquire operation */
      switch (src_qfi) {
      case VK_QUEUE_FAMILY_EXTERNAL:
         /* no execution dependency and no availability operation */
         *src = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_NONE,
                                          VK_ACCESS_2_NONE};
         break;
      case VK_QUEUE_FAMILY_FOREIGN_EXT:
         /* treat the foreign queue as the host */
         *src = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_HOST_BIT,
                                          VK_ACCESS_2_HOST_WRITE_BIT};
         break;
      default:
         break;
      }

      /* queue family release operation */
      switch (dst_qfi) {
      case VK_QUEUE_FAMILY_EXTERNAL:
         /* no execution dependency and no visibility operation */
         *dst = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_NONE,
                                          VK_ACCESS_2_NONE};
         break;
      case VK_QUEUE_FAMILY_FOREIGN_EXT:
         /* treat the foreign queue as the host */
         *dst = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_HOST_BIT,
                                          VK_ACCESS_2_HOST_WRITE_BIT};
         break;
      default:
         break;
      }
   }

   src->stages = vk_expand_src_stage_flags2(src->stages);
   src->access = vk_filter_src_access_flags2(src->stages, src->access);
   dst->stages = vk_expand_dst_stage_flags2(dst->stages);
   dst->access = vk_filter_dst_access_flags2(dst->stages, dst->access);
}

static void
add_cs_deps_ex(struct panvk_cmd_buffer *cmdbuf,
               const VkDependencyInfo *in,
               struct panvk_cs_deps *out,
               bool is_set_event,
               bool prune_idle)
{
   bool is_asymmetric_event =
      is_set_event &&
      in->dependencyFlags & VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR;

   /* As per Vulkan spec, this should look like a vkCmdSetEvent */
   assert(!is_asymmetric_event ||
          (in->memoryBarrierCount == 1 && in->bufferMemoryBarrierCount == 0 &&
           in->imageMemoryBarrierCount == 0));

   for (uint32_t i = 0; i < in->memoryBarrierCount; i++) {
      const VkMemoryBarrier2 *barrier = &in->pMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};

      /* In case of asymmetric event, we need to use the src stages mask just
       * like vkCmdSetEvent */
      if (is_asymmetric_event)
         dst.stages = src.stages;

      normalize_dependency(&src, &dst, VK_QUEUE_FAMILY_IGNORED,
                           VK_QUEUE_FAMILY_IGNORED);

      collect_cs_deps(cmdbuf, in, src, dst, out, prune_idle);
   }

   for (uint32_t i = 0; i < in->bufferMemoryBarrierCount; i++) {
      const VkBufferMemoryBarrier2 *barrier = &in->pBufferMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);

      collect_cs_deps_masked(cmdbuf, in, src, dst,
                             buffer_barrier_subqueue_mask(&src),
                             buffer_barrier_subqueue_mask(&dst),
                             out, prune_idle);
   }

   for (uint32_t i = 0; i < in->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *barrier = &in->pImageMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);

      collect_cs_deps(cmdbuf, in, src, dst, out, prune_idle);
   }
}

void
panvk_per_arch(add_cs_deps)(struct panvk_cmd_buffer *cmdbuf,
                            const VkDependencyInfo *in,
                            struct panvk_cs_deps *out,
                            bool is_set_event)
{
   add_cs_deps_ex(cmdbuf, in, out, is_set_event, false);
}

static void
emit_barrier_insert_waits(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf,
                          struct panvk_cs_deps *deps, enum panvk_subqueue_id i,
                          struct cs_index tmp_regs)
{
   assert(tmp_regs.size == 4);
   u_foreach_bit(j, deps->dst[i].wait_subqueue_mask) {
      struct panvk_cs_state *cs_state = &cmdbuf->state.cs[j];
      struct cs_index sync_addr = cs_reg64(b, tmp_regs.reg);
      struct cs_index wait_val = cs_reg64(b, tmp_regs.reg + 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_add_imm64(b, sync_addr, sync_addr, sizeof(struct panvk_cs_sync64) * j);

      cs_add_imm64(b, wait_val, cs_progress_seqno_reg(b, j),
                   cs_state->relative_sync_point);

      panvk_instr_sync64_wait(cmdbuf, i, false, MALI_CS_CONDITION_GREATER,
                              wait_val, sync_addr);
   }
}

static void
emit_barrier_csf(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_subqueue_mask = 0;
   uint32_t utrace_subqueue_mask = 0;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      /* no need to perform both types of waits on the same subqueue */
      if (deps.src[i].wait_sb_mask)
         deps.dst[i].wait_subqueue_mask &= ~BITFIELD_BIT(i);
      assert(!(deps.dst[i].wait_subqueue_mask & BITFIELD_BIT(i)));

      wait_subqueue_mask |= deps.dst[i].wait_subqueue_mask;

      if (deps.src[i].wait_sb_mask || deps.dst[i].wait_subqueue_mask ||
          !panvk_cache_flush_is_nop(&deps.src[i].cache_flush))
         utrace_subqueue_mask |= BITFIELD_BIT(i);
   }

   u_foreach_bit(i, utrace_subqueue_mask)
      panvk_per_arch(panvk_instr_begin_work)(i, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_BARRIER);

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);
      struct panvk_cs_state *cs_state = &cmdbuf->state.cs[i];

      if (deps.src[i].wait_sb_mask) {
         cs_wait_slots(b, deps.src[i].wait_sb_mask);

         if (i == PANVK_SUBQUEUE_FRAGMENT &&
             (deps.src[i].wait_sb_mask & dev->csf.sb.all_iters_mask) ==
                dev->csf.sb.all_iters_mask) {
            cmdbuf->state.gfx.frag_written =
               (struct panvk_frag_written){.valid = true};
         } else if (i == PANVK_SUBQUEUE_COMPUTE &&
                    (deps.src[i].wait_sb_mask & dev->csf.sb.all_iters_mask) ==
                       dev->csf.sb.all_iters_mask) {
            if (cmdbuf->state.compute.wls_cache.epoch < UINT32_MAX - 1)
               cmdbuf->state.compute.wls_cache.epoch++;
         }
      }

      struct panvk_cache_flush_info cache_flush = deps.src[i].cache_flush;
      if (!panvk_cache_flush_is_nop(&cache_flush)) {
         struct cs_index flush_id = cs_scratch_reg32(b, 0);

         panvk_per_arch(panvk_instr_begin_work)(
            i, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE);
         cs_move32_to(b, flush_id, 0);
         cs_flush_caches(b, cache_flush.l2, cache_flush.lsc, cache_flush.others,
                         flush_id, cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
         cs_wait_slot(b, SB_ID(IMM_FLUSH));
         struct panvk_instr_end_args instr_info_flush = {
            .flush_cache = {
               .l2 = cache_flush.l2,
               .lsc = cache_flush.lsc,
               .other = cache_flush.others,
            }};
         panvk_per_arch(panvk_instr_end_work)(
            i, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE, &instr_info_flush);
      }

      /* If no one waits on us, there's no point signaling the sync object. */
      if (wait_subqueue_mask & BITFIELD_BIT(i)) {
         struct cs_index sync_addr = cs_scratch_reg64(b, 0);
         struct cs_index add_val = cs_scratch_reg64(b, 2);

         assert(deps.src[i].wait_sb_mask);

         cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context, syncobjs));
         cs_add_imm64(b, sync_addr, sync_addr,
                      sizeof(struct panvk_cs_sync64) * i);
         cs_move64_to(b, add_val, 1);
         panvk_instr_sync64_add(cmdbuf, i, true, MALI_CS_SYNC_SCOPE_CSG,
                                add_val, sync_addr, cs_now());
         ++cs_state->relative_sync_point;
      }
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);
      struct cs_index tmp_regs = cs_scratch_reg_tuple(b, 0, 4);

      if (deps.dst[i].conditional) {
         assert(deps.dst[i].cond_value.reg >= tmp_regs.reg + tmp_regs.size ||
                deps.dst[i].cond_value.reg + deps.dst[i].cond_value.size <=
                   tmp_regs.reg);
         cs_if(b, deps.dst[i].cond, deps.dst[i].cond_value)
            emit_barrier_insert_waits(b, cmdbuf, &deps, i, tmp_regs);
      } else {
         emit_barrier_insert_waits(b, cmdbuf, &deps, i, tmp_regs);
      }
   }

   u_foreach_bit(i, utrace_subqueue_mask) {
      struct panvk_instr_end_args info = {
         .barrier = {
            .wait_sb_mask = deps.src[i].wait_sb_mask,
            .wait_subqueue_mask = deps.dst[i].wait_subqueue_mask,
         }};
      panvk_per_arch(panvk_instr_end_work)(
         i, cmdbuf, PANVK_INSTR_WORK_TYPE_BARRIER, &info);
   }

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
      const uint32_t all_iters = dev->csf.sb.all_iters_mask;
      const bool outside_rp =
         !cmdbuf->state.gfx.render.tiler && !inherits_render_ctx(cmdbuf);

      bool any_flushed_ro = false;
      for (uint32_t s = 0; s < PANVK_SUBQUEUE_COUNT; s++) {
         const bool drained =
            (deps.src[s].wait_sb_mask & all_iters) == all_iters;
         const bool flushed_ro =
            (deps.src[s].cache_flush.others &
             MALI_CS_OTHER_FLUSH_MODE_INVALIDATE) != 0;

         if (drained) {
            cmdbuf->state.barrier_unsynced_src[s] &= ~BITFIELD_BIT(s);
            if (s == PANVK_SUBQUEUE_VERTEX_TILER && outside_rp) {
               /* Outside a render pass, any subsequent FRAGMENT job belongs to
                * a future render pass whose tiler job runs after this VT wait. */
               cmdbuf->state.barrier_unsynced_src[PANVK_SUBQUEUE_FRAGMENT] &=
                  ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
            }
            for (uint32_t d = 0; d < PANVK_SUBQUEUE_COUNT; d++) {
               if (d != s && !deps.dst[d].conditional &&
                   (deps.dst[d].wait_subqueue_mask & BITFIELD_BIT(s))) {
                  cmdbuf->state.barrier_unsynced_src[d] &= ~BITFIELD_BIT(s);
               }
            }
         }

         if (flushed_ro) {
            any_flushed_ro = true;
            cmdbuf->state.barrier_ro_l1_dirty &= ~BITFIELD_BIT(s);
            for (uint32_t d = 0; d < PANVK_SUBQUEUE_COUNT; d++) {
               if (d != s && !deps.dst[d].conditional &&
                   (deps.dst[d].wait_subqueue_mask & BITFIELD_BIT(s))) {
                  cmdbuf->state.barrier_ro_l1_dirty &= ~BITFIELD_BIT(d);
               }
            }
         }
      }

      if (any_flushed_ro && outside_rp &&
          cmdbuf->state.barrier_ro_l1_dirty == 0) {
         bool all_quiescent = true;
         for (uint32_t s = 0; s < PANVK_SUBQUEUE_COUNT; s++) {
            if (cmdbuf->state.barrier_unsynced_src[s] & BITFIELD_BIT(s)) {
               all_quiescent = false;
               break;
            }
         }
         if (all_quiescent)
            cmdbuf->state.ro_l1_populated = false;
      }

      /* Snapshot cursors AFTER barrier instructions so barrier ops themselves
       * are not mistaken for new GPU work by subsequent barriers. */
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         struct panvk_cs_state *cs_state = &cmdbuf->state.cs[i];
         cs_state->last_barrier_chunk = cs_state->builder.cur_chunk.buffer.cpu;
         cs_state->last_barrier_pos = cs_state->builder.cur_chunk.pos;
         cs_state->last_inline_copy_chunk = NULL;
         cs_state->last_inline_copy_pos = 0;
      }
   }
}

void
panvk_per_arch(emit_barrier)(struct panvk_cmd_buffer *cmdbuf,
                             struct panvk_cs_deps deps)
{
   /* Only refresh CSF FAU-pushed UBOs when the barrier makes UBO backing
    * memory visible to the corresponding shader stage (UNIFORM_READ_BIT,
    * which vk_filter_dst_access_flags2 also expands from MEMORY_READ_BIT).
    */
   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
      if (deps.dirty_vs_push_ubo)
         gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      if (deps.dirty_fs_push_ubo)
         gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
      if (deps.dirty_cs_push_ubo)
         compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
   } else {
      if (deps.dirty_vs_push_ubo) {
         const struct panvk_shader_variant *vs = NULL;
         if (cmdbuf->state.gfx.gs.shader)
            vs = panvk_shader_gs_rast_variant(cmdbuf->state.gfx.gs.shader);
         else if (cmdbuf->state.gfx.tes.shader)
            vs = panvk_shader_tes_hw_variant(cmdbuf->state.gfx.tes.shader);
         else if (cmdbuf->state.gfx.vs.shader)
            vs = panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
         if (vs && vs->fau.push_ubo_count > 0)
            gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
         cmdbuf->state.barrier_push_ubo_dirty &=
            ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
      }

      if (deps.dirty_fs_push_ubo) {
         const struct panvk_shader *fs_sh = cmdbuf->state.gfx.fs.shader;
         if (fs_sh) {
            const struct panvk_shader_variant *fs = panvk_shader_hw_variant(fs_sh);
            if (fs && fs->fau.push_ubo_count > 0)
               gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);
         }
         cmdbuf->state.barrier_push_ubo_dirty &=
            ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
      }

      if (deps.dirty_cs_push_ubo) {
         if (cmdbuf->state.compute.shader) {
            const struct panvk_shader_variant *cs =
               panvk_shader_only_variant(cmdbuf->state.compute.shader);
            if (cs && cs->fau.push_ubo_count > 0)
               compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
         }
         cmdbuf->state.barrier_push_ubo_dirty &=
            ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
      }
   }

   /* Execute CRC invalidation after all source work and before releasing any
    * destination subqueue. One subqueue performs the state writes.
    */
   if (deps.crc.count) {
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
      uint32_t mask = deps.crc.dst_subqueue_mask;
      enum panvk_subqueue_id exec = panvk_crc_exec_subqueue(mask);

      u_foreach_bit(src, deps.crc.src_subqueue_mask) {
         deps.src[src].wait_sb_mask |= dev->csf.sb.all_iters_mask;

         if (src != exec) {
            deps.dst[exec].wait_subqueue_mask |= BITFIELD_BIT(src);
         }
      }

      struct panvk_cs_crc_deps crc = deps.crc;
      memset(&deps.crc, 0, sizeof(deps.crc));
      emit_barrier_csf(cmdbuf, deps);

      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, exec);
      for (uint32_t i = 0; i < crc.count; i++) {
         panvk_per_arch(cmd_invalidate_crc)(b, crc.addrs[i]);
      }

      uint32_t other_dst = crc.dst_subqueue_mask & ~BITFIELD_BIT(exec);
      if (exec == PANVK_SUBQUEUE_VERTEX_TILER &&
          !(other_dst & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))) {
         cmdbuf->state.vt_has_unwaited_writes = true;
      }
      if (other_dst) {
         struct panvk_cs_deps post = {0};
         post.src[exec].wait_sb_mask = SB_MASK(LS);

         u_foreach_bit(dst, other_dst) {
            post.dst[dst].wait_subqueue_mask = BITFIELD_BIT(exec);
         }

         emit_barrier_csf(cmdbuf, post);
      }

      return;
   }

   emit_barrier_csf(cmdbuf, deps);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdPipelineBarrier2)(VkCommandBuffer commandBuffer,
                                    const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   if (unlikely(cmdbuf->state.deferred_blit.active)) {
      const VkPipelineStageFlags2 xfer_stages =
         VK_PIPELINE_STAGE_2_TRANSFER_BIT |
         VK_PIPELINE_STAGE_2_BLIT_BIT |
         VK_PIPELINE_STAGE_2_COPY_BIT |
         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
         VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
      const VkAccessFlags2 xfer_access =
         VK_ACCESS_2_TRANSFER_READ_BIT |
         VK_ACCESS_2_TRANSFER_WRITE_BIT;
      bool can_defer =
         pDependencyInfo->dependencyFlags == 0 &&
         pDependencyInfo->memoryBarrierCount == 0 &&
         pDependencyInfo->bufferMemoryBarrierCount == 0 &&
         pDependencyInfo->imageMemoryBarrierCount > 0 &&
         cmdbuf->state.deferred_blit.barrier_count +
               pDependencyInfo->imageMemoryBarrierCount <=
            PANVK_MAX_DEFERRED_BLIT_BARRIERS;

      for (uint32_t i = 0; can_defer && i < pDependencyInfo->imageMemoryBarrierCount; i++) {
         const VkImageMemoryBarrier2 *ib = &pDependencyInfo->pImageMemoryBarriers[i];
         const bool valid_layout =
            ib->newLayout == VK_IMAGE_LAYOUT_GENERAL ||
            ib->newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
            ib->newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
         if (ib->pNext != NULL ||
             ib->image != cmdbuf->state.deferred_blit.info.dstImage ||
             ib->srcQueueFamilyIndex != ib->dstQueueFamilyIndex ||
             ib->oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED ||
             !valid_layout ||
             (ib->srcStageMask & ~xfer_stages) ||
             (ib->dstStageMask & ~xfer_stages) ||
             (ib->srcAccessMask & ~xfer_access) ||
             (ib->dstAccessMask & ~xfer_access))
            can_defer = false;
      }

      if (can_defer) {
         for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; i++) {
            cmdbuf->state.deferred_blit.barriers[cmdbuf->state.deferred_blit.barrier_count++] =
               pDependencyInfo->pImageMemoryBarriers[i];
         }
         return;
      }

      panvk_per_arch(flush_deferred_blit)(cmdbuf);
   }
   if (unlikely(cmdbuf->state.deferred_rp.active)) {
      const VkPipelineStageFlags2 att_stages =
         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
         VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
      const VkAccessFlags2 att_access =
         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      bool att_only = true;

      for (uint32_t i = 0; att_only && i < pDependencyInfo->memoryBarrierCount; i++) {
         const VkMemoryBarrier2 *mb = &pDependencyInfo->pMemoryBarriers[i];
         if ((mb->srcStageMask & ~att_stages) || (mb->dstStageMask & ~att_stages) ||
             (mb->srcAccessMask & ~att_access) || (mb->dstAccessMask & ~att_access))
            att_only = false;
      }
      if (pDependencyInfo->bufferMemoryBarrierCount > 0)
         att_only = false;
      for (uint32_t i = 0; att_only && i < pDependencyInfo->imageMemoryBarrierCount; i++) {
         const VkImageMemoryBarrier2 *ib = &pDependencyInfo->pImageMemoryBarriers[i];
         const bool layout_leaves_att =
            ib->oldLayout != ib->newLayout &&
            ib->newLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
            ib->newLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
            ib->newLayout != VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL &&
            ib->newLayout != VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL &&
            ib->newLayout != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL &&
            ib->newLayout != VK_IMAGE_LAYOUT_GENERAL;
         if (ib->srcQueueFamilyIndex != ib->dstQueueFamilyIndex ||
             ib->oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED ||
             layout_leaves_att ||
             (ib->srcStageMask & ~att_stages) || (ib->dstStageMask & ~att_stages) ||
             (ib->srcAccessMask & ~att_access) || (ib->dstAccessMask & ~att_access))
            att_only = false;
      }
      if (att_only && !cmdbuf->state.deferred_rp.has_pending_barrier)
         return;

      /* If the deferred RP only touched color/depth attachments in strict
       * attachment-only layouts and performed no global memory writes, a pure
       * device-scope global VkMemoryBarrier2 (e.g. ALL_COMMANDS/MEM_RW emitted
       * between consecutive dynamic rendering passes on the same FBO) can be
       * deferred and either elided on RP merge or replayed verbatim if the RP
       * ends up flushing. */
      if (!cmdbuf->state.deferred_rp.rp_writes_global &&
          cmdbuf->state.deferred_rp.strict_att_layouts &&
          pDependencyInfo->dependencyFlags == 0 &&
          pDependencyInfo->bufferMemoryBarrierCount == 0 &&
          pDependencyInfo->imageMemoryBarrierCount == 0 &&
          pDependencyInfo->memoryBarrierCount > 0) {
         panvk_cs_barrier_sync_activity(cmdbuf);
         const uint8_t comp_bit = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
         bool comp_pending = false;
         for (uint32_t d = 0; d < PANVK_SUBQUEUE_COUNT; d++) {
            if (cmdbuf->state.barrier_unsynced_src[d] & comp_bit)
               comp_pending = true;
         }

         bool can_defer = !comp_pending;
         for (uint32_t i = 0; can_defer && i < pDependencyInfo->memoryBarrierCount; i++) {
            const VkMemoryBarrier2 *mb = &pDependencyInfo->pMemoryBarriers[i];
            if (mb->pNext != NULL ||
                (mb->srcStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) ||
                (mb->dstStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) ||
                (mb->srcAccessMask &
                 (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
                (mb->dstAccessMask &
                 (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)))
               can_defer = false;
         }

         if (can_defer) {
            VkMemoryBarrier2 *dst = &cmdbuf->state.deferred_rp.pending_barrier;
            for (uint32_t i = 0; i < pDependencyInfo->memoryBarrierCount; i++) {
               const VkMemoryBarrier2 *mb = &pDependencyInfo->pMemoryBarriers[i];
               dst->srcStageMask |= mb->srcStageMask;
               dst->srcAccessMask |= mb->srcAccessMask;
               dst->dstStageMask |= mb->dstStageMask;
               dst->dstAccessMask |= mb->dstAccessMask;
            }
            cmdbuf->state.deferred_rp.has_pending_barrier = true;
            return;
         }
      }

      /* A pure COMPUTE-producer barrier (e.g. buffer upload/copy TRANSFER_WRITE
       * -> VERTEX_INPUT/UNIFORM_READ/FRAGMENT_SHADER) with no HOST op and no
       * image barrier touching deferred_rp attachments can emit directly
       * without flushing deferred_rp: VT waits between RP1 and RP2 draws, and
       * FRAG waits before the merged fragment job. */
      bool pure_compute_src =
         !cmdbuf->state.deferred_rp.has_pending_barrier &&
         pDependencyInfo->dependencyFlags == 0 &&
         (pDependencyInfo->memoryBarrierCount > 0 ||
          pDependencyInfo->bufferMemoryBarrierCount > 0 ||
          pDependencyInfo->imageMemoryBarrierCount > 0);
      for (uint32_t i = 0; pure_compute_src && i < pDependencyInfo->memoryBarrierCount; i++) {
         const VkMemoryBarrier2 *mb = &pDependencyInfo->pMemoryBarriers[i];
         struct panvk_sync_scope src = {mb->srcStageMask, mb->srcAccessMask};
         struct panvk_sync_scope dst = {mb->dstStageMask, mb->dstAccessMask};
         normalize_dependency(&src, &dst, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED);
         if ((src.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (dst.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (src.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (dst.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER)) ||
             (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_FRAGMENT)))
            pure_compute_src = false;
      }
      for (uint32_t i = 0; pure_compute_src && i < pDependencyInfo->bufferMemoryBarrierCount; i++) {
         const VkBufferMemoryBarrier2 *bb = &pDependencyInfo->pBufferMemoryBarriers[i];
         struct panvk_sync_scope src = {bb->srcStageMask, bb->srcAccessMask};
         struct panvk_sync_scope dst = {bb->dstStageMask, bb->dstAccessMask};
         normalize_dependency(&src, &dst, bb->srcQueueFamilyIndex,
                              bb->dstQueueFamilyIndex);
         uint32_t src_mask = buffer_barrier_subqueue_mask(&src);
         if ((src.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (dst.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (src.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (dst.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             ((src_mask & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) &&
              (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER))) ||
             ((src_mask & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) &&
              (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_FRAGMENT))))
            pure_compute_src = false;
      }
      for (uint32_t i = 0; pure_compute_src && i < pDependencyInfo->imageMemoryBarrierCount; i++) {
         const VkImageMemoryBarrier2 *ib = &pDependencyInfo->pImageMemoryBarriers[i];
         VK_FROM_HANDLE(panvk_image, img, ib->image);
         struct panvk_sync_scope src = {ib->srcStageMask, ib->srcAccessMask};
         struct panvk_sync_scope dst = {ib->dstStageMask, ib->dstAccessMask};
         normalize_dependency(&src, &dst, ib->srcQueueFamilyIndex,
                              ib->dstQueueFamilyIndex);
         if (panvk_deferred_rp_uses_image(&cmdbuf->state.deferred_rp, &img->vk) ||
             (src.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (dst.stages & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (src.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (dst.access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER)) ||
             (src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_FRAGMENT)))
            pure_compute_src = false;
      }

      if (!pure_compute_src)
         panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   }
   if (unlikely(cmdbuf->state.deferred_clear_count > 0 &&
                !cmdbuf->state.in_rendering)) {
      /* Global memory barriers with HOST involvement (or dependencyFlags) flush
       * immediately. Pure device-scope global memory barriers (e.g.
       * ALL_COMMANDS/MEM_RW emitted between CmdClear*Image and
       * CmdBeginRendering) set deferred_clear_saw_barrier so clears can still
       * be superseded or folded into LOAD_OP_CLEAR; if they end up flushing
       * without folding, flush_deferred_clears_for_image replays a full
       * device-scope barrier right after emitting the clear passes. */
      bool flush_all = pDependencyInfo->dependencyFlags != 0;
      bool saw_dev_membar = false;
      for (uint32_t i = 0; !flush_all && i < pDependencyInfo->memoryBarrierCount; i++) {
         const VkMemoryBarrier2 *mb = &pDependencyInfo->pMemoryBarriers[i];
         if (!panvk_defer_clear_membar_enabled() ||
             mb->pNext != NULL ||
             (mb->srcStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (mb->dstStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (mb->srcAccessMask &
              (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) ||
             (mb->dstAccessMask &
              (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT))) {
            flush_all = true;
            break;
         }
         saw_dev_membar = true;
      }
      for (uint32_t i = 0; !flush_all && i < pDependencyInfo->bufferMemoryBarrierCount; i++) {
         const VkBufferMemoryBarrier2 *bb = &pDependencyInfo->pBufferMemoryBarriers[i];
         if (bb->srcQueueFamilyIndex != bb->dstQueueFamilyIndex ||
             (bb->dstStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) ||
             (bb->dstAccessMask &
              (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT))) {
            flush_all = true;
            break;
         }
      }
      if (flush_all) {
         panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf, NULL);
      } else {
         if (saw_dev_membar)
            cmdbuf->state.deferred_clear_saw_barrier = true;
         const VkAccessFlags2 att_access =
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
         const VkPipelineStageFlags2 att_stages =
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
            VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT |
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
         for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; i++) {
            const VkImageMemoryBarrier2 *ib = &pDependencyInfo->pImageMemoryBarriers[i];
            const bool layout_leaves_att =
               ib->oldLayout != ib->newLayout &&
               ib->newLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
               ib->newLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
               ib->newLayout != VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL &&
               ib->newLayout != VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL &&
               ib->newLayout != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL &&
               ib->newLayout != VK_IMAGE_LAYOUT_GENERAL;
            const bool non_att_dst =
               (ib->dstAccessMask & ~att_access) != 0 ||
               (ib->dstStageMask & ~att_stages) != 0;
            if (ib->srcQueueFamilyIndex != ib->dstQueueFamilyIndex ||
                layout_leaves_att || non_att_dst) {
               VK_FROM_HANDLE(panvk_image, img, ib->image);
               panvk_per_arch(flush_deferred_clears_for_image)(cmdbuf, &img->vk);
            }
         }
      }
   }
   struct panvk_cs_deps deps = {0};

   const bool prune_idle =
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
      !cmdbuf->state.gfx.render.tiler &&
      !inherits_render_ctx(cmdbuf);

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY)
      panvk_cs_barrier_sync_activity(cmdbuf);

   add_cs_deps_ex(cmdbuf, pDependencyInfo, &deps, false, prune_idle);

   if (deps.needs_fb_barrier)
      panvk_per_arch(cmd_fb_barrier)(cmdbuf);

   uint32_t max_crc_count = pDependencyInfo->imageMemoryBarrierCount;
   STACK_ARRAY(uint64_t, crc_addrs, max_crc_count);

   if (!crc_addrs) {
      vk_command_buffer_set_error(&cmdbuf->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }

   panvk_per_arch(collect_crc_invalidation_deps)(pDependencyInfo, &deps,
                                                 crc_addrs);

   panvk_per_arch(emit_barrier)(cmdbuf, deps);

   STACK_ARRAY_FINISH(crc_addrs);
}

VkResult
panvk_per_arch(cmd_init_poly_heap)(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   /* The first time poly_heap is used in a primary command buffer, we need to
    * reset the heap bottom position.
    *
    * For secondary command buffers, the heap may already have been
    * initialized in the primary, so we don't want to reset it again. If not,
    * it will be initialized in the primary before executing the secondary. */
   if (cmdbuf->state.uses_poly_heap)
      return VK_SUCCESS;

   VkResult result = panvk_per_arch(device_init_poly_heap)(dev);
   if (result != VK_SUCCESS)
      return result;

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
      cmdbuf->state.uses_poly_heap = true;
      return VK_SUCCESS;
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index zero = cs_scratch_reg32(b, 2);

   cs_move64_to(b, addr, panvk_priv_mem_dev_addr(dev->poly_heap.state));
   cs_move32_to(b, zero, 0);
   cs_store32(b, zero, addr, offsetof(struct poly_heap, bottom));
   cs_flush_stores(b);

   cmdbuf->state.uses_poly_heap = true;

   return VK_SUCCESS;
}

static struct cs_buffer
alloc_cs_buffer(void *cookie)
{
   struct panvk_cmd_buffer *cmdbuf = cookie;
   const unsigned capacity = 64 * 1024 / sizeof(uint64_t);

   struct pan_ptr ptr = panvk_cmd_alloc_dev_mem(cmdbuf, cs, capacity * 8, 64);

   return (struct cs_buffer){
      .cpu = ptr.cpu,
      .gpu = ptr.gpu,
      .capacity = capacity,
   };
}

static enum cs_reg_perm
cs_reg_perm(struct cs_builder *b, unsigned reg)
{
   struct panvk_cs_state *cs_state =
      container_of(b, struct panvk_cs_state, builder);
   struct panvk_cs_reg_upd_context *upd_ctx;

   for (upd_ctx = cs_state->reg_access.upd_ctx_stack; upd_ctx;
        upd_ctx = upd_ctx->next) {
      if (upd_ctx->reg_perm(b, reg) == CS_REG_RW)
         return CS_REG_RW;
   }

   return cs_state->reg_access.base_perm(b, reg);
}

static void
init_cs_builders(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const reg_perm_cb_t base_reg_perms[PANVK_SUBQUEUE_COUNT] = {
      [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_reg_perm,
      [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_reg_perm,
      [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_reg_perm,
   };

   const struct drm_panthor_csif_info *csif_info =
      panvk_get_csif_props(dev);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = &cmdbuf->state.cs[i].builder;
      /* Lazy allocation of the root CS. */
      struct cs_buffer root_cs = {0};

      struct cs_builder_conf conf = {
         .nr_registers = csif_info->cs_reg_count,
         .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
         .compute_ep_limit =
            PAN_ARCH >= 12 ? phys_dev->kmod.dev->props.max_tasks_per_core : 0,
         .alloc_buffer = alloc_cs_buffer,
         .cookie = cmdbuf,
         .ls_sb_slot = SB_ID(LS),
      };

      if (PANVK_DEBUG(CS)) {
         cmdbuf->state.cs[i].reg_access.upd_ctx_stack = NULL;
         cmdbuf->state.cs[i].reg_access.base_perm = base_reg_perms[i];
         conf.reg_perm = cs_reg_perm;
      }

      cs_builder_init(b, &conf, root_cs);

      if (PANVK_DEBUG(TRACE)) {
         cmdbuf->state.cs[i].tracing = (struct cs_tracing_ctx){
            .enabled = true,
            .ctx_reg = cs_subqueue_ctx_reg(b),
            .tracebuf_addr_offset =
               offsetof(struct panvk_cs_subqueue_context, debug.tracebuf.cs),
         };
      }
   }
}

static void
panvk_reset_cmdbuf(struct vk_command_buffer *vk_cmdbuf,
                   VkCommandBufferResetFlags flags)
{
   struct panvk_cmd_buffer *cmdbuf =
      container_of(vk_cmdbuf, struct panvk_cmd_buffer, vk);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   vk_command_buffer_reset(&cmdbuf->vk);

   panvk_pool_reset(&cmdbuf->cs_pool);
   panvk_pool_reset(&cmdbuf->desc_pool);
   panvk_pool_reset(&cmdbuf->tls_pool);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++) {
      struct u_trace *ut = &cmdbuf->utrace.uts[i];
      if (unlikely(u_trace_enabled(&dev->utrace.utctx) || ut->events.size ||
                   ut->linear_alloc || ut->buffers[0].size ||
                   ut->buffers[1].size)) {
         u_trace_fini(ut);
         u_trace_init(ut, &dev->utrace.utctx);
      }
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cs_builder_fini(&cmdbuf->state.cs[i].builder);

   free(cmdbuf->state.events);
   memset(&cmdbuf->state, 0, sizeof(cmdbuf->state));
   init_cs_builders(cmdbuf);
}

static void
panvk_destroy_cmdbuf(struct vk_command_buffer *vk_cmdbuf)
{
   struct panvk_cmd_buffer *cmdbuf =
      container_of(vk_cmdbuf, struct panvk_cmd_buffer, vk);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++)
      u_trace_fini(&cmdbuf->utrace.uts[i]);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cs_builder_fini(&cmdbuf->state.cs[i].builder);

   free(cmdbuf->state.events);
   panvk_pool_cleanup(&cmdbuf->cs_pool);
   panvk_pool_cleanup(&cmdbuf->desc_pool);
   panvk_pool_cleanup(&cmdbuf->tls_pool);
   vk_command_buffer_finish(&cmdbuf->vk);
   vk_free(&dev->vk.alloc, cmdbuf);
}

static VkResult
panvk_create_cmdbuf(struct vk_command_pool *vk_pool, VkCommandBufferLevel level,
                    struct vk_command_buffer **cmdbuf_out)
{
   struct panvk_device *device =
      container_of(vk_pool->base.device, struct panvk_device, vk);
   struct panvk_cmd_pool *pool =
      container_of(vk_pool, struct panvk_cmd_pool, vk);
   struct panvk_cmd_buffer *cmdbuf;

   cmdbuf = vk_zalloc(&device->vk.alloc, sizeof(*cmdbuf), 8,
                      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmdbuf)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result = vk_command_buffer_init(
      &pool->vk, &cmdbuf->vk, &panvk_per_arch(cmd_buffer_ops), level);
   if (result != VK_SUCCESS) {
      vk_free(&device->vk.alloc, cmdbuf);
      return result;
   }

   cmdbuf->vk.dynamic_graphics_state.vi = &cmdbuf->state.gfx.dynamic.vi;
   cmdbuf->vk.dynamic_graphics_state.ms.sample_locations =
      &cmdbuf->state.gfx.dynamic.sl;

   struct panvk_pool_properties cs_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 256 * 1024,
      .label = "Command buffer CS pool",
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->cs_pool, device, &pool->cs_bo_pool, NULL, &cs_pool_props);

   struct panvk_pool_properties desc_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 256 * 1024,
      .label = "Command buffer descriptor pool",
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->desc_pool, device, &pool->desc_bo_pool, NULL,
                   &desc_pool_props);

   struct panvk_pool_properties tls_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_NO_MMAP),
      .slab_size = 64 * 1024,
      .label = "TLS pool",
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->tls_pool, device, &pool->tls_bo_pool, &pool->tls_big_bo_pool,
                   &tls_pool_props);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++)
      u_trace_init(&cmdbuf->utrace.uts[i], &device->utrace.utctx);

   init_cs_builders(cmdbuf);
   *cmdbuf_out = &cmdbuf->vk;
   return VK_SUCCESS;
}

const struct vk_command_buffer_ops panvk_per_arch(cmd_buffer_ops) = {
   .create = panvk_create_cmdbuf,
   .reset = panvk_reset_cmdbuf,
   .destroy = panvk_destroy_cmdbuf,
};

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(BeginCommandBuffer)(VkCommandBuffer commandBuffer,
                                   const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   vk_command_buffer_begin(&cmdbuf->vk, pBeginInfo);
   cmdbuf->flags = pBeginInfo->flags;

   if (PANVK_DEBUG(FORCE_SIMULTANEOUS)) {
      cmdbuf->flags |= VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
      cmdbuf->flags &= ~VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   }

   if (unlikely(cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY)) {
      panvk_per_arch(cmd_inherit_render_state)(cmdbuf, pBeginInfo);

      const VkCommandBufferInheritanceConditionalRenderingInfoEXT *cond_info =
         vk_find_struct_const(
            pBeginInfo->pInheritanceInfo->pNext,
            COMMAND_BUFFER_INHERITANCE_CONDITIONAL_RENDERING_INFO_EXT);

      if (cond_info && cond_info->conditionalRenderingEnable)
         cmdbuf->state.cond_render.inherited = true;

      if (pBeginInfo->pInheritanceInfo &&
          pBeginInfo->pInheritanceInfo->occlusionQueryEnable) {
         cmdbuf->state.gfx.occlusion_query.inherited = true;
         cmdbuf->state.gfx.occlusion_query.mode = MALI_OCCLUSION_MODE_COUNTER;
      }

      if (pBeginInfo->pInheritanceInfo &&
          pBeginInfo->pInheritanceInfo->pipelineStatistics) {
         cmdbuf->state.pipeline_stats.inherited = true;
         cmdbuf->state.pipeline_stats.mask =
            pBeginInfo->pInheritanceInfo->pipelineStatistics;
      }
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      panvk_per_arch(panvk_instr_begin_work)(i, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_CMDBUF);

   panvk_cs_barrier_state_reset_dirty(cmdbuf);

   return VK_SUCCESS;
}

static void
panvk_cmd_invalidate_state(struct panvk_cmd_buffer *cmdbuf)
{
   /* From the Vulkan 1.3.275 spec:
    *
    *    "...There is one exception to this rule - if the primary command
    *    buffer is inside a render pass instance, then the render pass and
    *    subpass state is not disturbed by executing secondary command
    *    buffers."
    *
    * We need to reset everything EXCEPT the render pass state.
    */
   struct panvk_rendering_state render_save = cmdbuf->state.gfx.render;
   struct panvk_occlusion_query_state oq_save = cmdbuf->state.gfx.occlusion_query;
   memset(&cmdbuf->state.gfx, 0, sizeof(cmdbuf->state.gfx));
   cmdbuf->state.gfx.render = render_save;
   cmdbuf->state.gfx.occlusion_query = oq_save;

   vk_dynamic_graphics_state_dirty_all(&cmdbuf->vk.dynamic_graphics_state);
   gfx_state_set_all_dirty(cmdbuf);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdExecuteCommands)(VkCommandBuffer commandBuffer,
                                   uint32_t commandBufferCount,
                                   const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, primary, commandBuffer);

   if (commandBufferCount == 0)
      return;

   panvk_per_arch(cmd_flush_deferred_rp_end)(primary);
   panvk_per_arch(cmd_flush_deferred_clears)(primary, NULL);

   /* Write out any pending seqno changes to registers before calling
    * secondary command buffers. */
   flush_sync_points(primary, BITFIELD_MASK(PANVK_SUBQUEUE_COUNT));

   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);

      for (uint32_t j = 0; j < secondary->state.event_count; j++) {
         const struct panvk_event_ref *ref = &secondary->state.events[j];
         VkResult result = panvk_per_arch(cmd_buffer_track_event)(
            primary, ref->event, ref->wait, ref->update);
         if (result != VK_SUCCESS) {
            vk_command_buffer_set_error(&primary->vk, result);
            return;
         }
      }

      if (secondary->state.uses_poly_heap) {
         VkResult result = panvk_per_arch(cmd_init_poly_heap)(primary);
         if (result != VK_SUCCESS) {
            vk_command_buffer_set_error(&primary->vk, result);
            break;
         }
      }

      /* make sure the CS context is setup properly
       * to inherit the primary command buffer state
       */
      primary->state.tls.info.tls.size =
         MAX2(primary->state.tls.info.tls.size,
              secondary->state.tls.info.tls.size);
      panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(primary, secondary);
      primary->state.draw_count += secondary->state.draw_count;
      primary->state.vt_writes_global |= secondary->state.vt_writes_global;
      primary->state.vt_has_unwaited_writes |= secondary->state.vt_has_unwaited_writes;
      primary->state.frag_lsc_dirty |= secondary->state.frag_lsc_dirty;

      /* Write the conditional rendering flag into the subqueue context
       * for inherited secondaries. The secondary's draws load from this
       * field and skip when it is zero.
       */
      if (secondary->state.cond_render.inherited) {
         for (uint32_t j = 0; j < ARRAY_SIZE(primary->state.cs); j++) {
            struct cs_builder *sec_b = panvk_get_cs_builder(secondary, j);
            if (cs_is_empty(sec_b))
               continue;

            struct cs_builder *prim_b = panvk_get_cs_builder(primary, j);
            struct cs_index flag_val = cs_scratch_reg32(prim_b, 0);

            /* When the caller itself inherited, the flag is already
             * in the subqueue context from our caller.
             */
            if (primary->state.cond_render.inherited)
               continue;

            if (primary->state.cond_render.enabled) {
               /* Primary has direct conditional rendering, evaluate
                * the predicate and normalize to a 0/non-zero flag.
                */
               struct cs_index pred_addr = cs_scratch_reg64(prim_b, 2);

               cs_move64_to(prim_b, pred_addr,
                            primary->state.cond_render.addr);
               cs_load32_to(prim_b, flag_val, pred_addr, 0);

               if (primary->state.cond_render.exec_cond ==
                   MALI_CS_CONDITION_EQUAL) {
                  /* Inverted: render when pred == 0, so flip. */
                  cs_if(prim_b, MALI_CS_CONDITION_NEQUAL, flag_val)
                     cs_move32_to(prim_b, flag_val, 0);
                  cs_else(prim_b)
                     cs_move32_to(prim_b, flag_val, 1);
               }
            } else {
               /* No conditional rendering active, always render. */
               cs_move32_to(prim_b, flag_val, 1);
            }

            cs_store32(prim_b, flag_val, cs_subqueue_ctx_reg(prim_b),
                       offsetof(struct panvk_cs_subqueue_context,
                                cond_render_flag));
            cs_flush_stores(prim_b);
         }
      }

      if (secondary->state.pipeline_stats.inherited &&
          !primary->state.pipeline_stats.inherited) {
         struct cs_builder *sec_comp =
            panvk_get_cs_builder(secondary, PANVK_SUBQUEUE_COMPUTE);
         if (!cs_is_empty(sec_comp)) {
            struct cs_builder *prim_comp =
               panvk_get_cs_builder(primary, PANVK_SUBQUEUE_COMPUTE);
            struct cs_index addr_reg = cs_scratch_reg64(prim_comp, 0);
            for (uint32_t s = 0; s < PANVK_PIPELINE_STAT_COUNT; s++) {
               uint64_t addr = primary->state.pipeline_stats.active
                                  ? primary->state.pipeline_stats.addrs[s]
                                  : 0;
               cs_move64_to(prim_comp, addr_reg, addr);
               cs_store64(prim_comp, addr_reg, cs_subqueue_ctx_reg(prim_comp),
                          offsetof(struct panvk_cs_subqueue_context,
                                   pipeline_stat_addrs[s]));
            }
            cs_flush_stores(prim_comp);
         }

         struct cs_builder *sec_vt =
            panvk_get_cs_builder(secondary, PANVK_SUBQUEUE_VERTEX_TILER);
         if (!cs_is_empty(sec_vt)) {
            struct cs_builder *prim_vt =
               panvk_get_cs_builder(primary, PANVK_SUBQUEUE_VERTEX_TILER);
            struct cs_index addr_reg = cs_scratch_reg64(prim_vt, 0);
            uint64_t fs_addr =
               primary->state.pipeline_stats.active
                  ? primary->state.pipeline_stats
                       .addrs[PANVK_PIPELINE_STAT_FS_INVOCATIONS]
                  : 0;
            cs_move64_to(prim_vt, addr_reg, fs_addr);
            cs_store64(prim_vt, addr_reg, cs_subqueue_ctx_reg(prim_vt),
                       offsetof(struct panvk_cs_subqueue_context,
                                pipeline_stat_addrs[PANVK_PIPELINE_STAT_FS_INVOCATIONS]));
            cs_flush_stores(prim_vt);
         }
      }

      for (uint32_t j = 0; j < ARRAY_SIZE(primary->state.cs); j++) {
         struct cs_builder *sec_b = panvk_get_cs_builder(secondary, j);
         assert(cs_is_valid(sec_b));
         if (!cs_is_empty(sec_b)) {
            struct cs_builder *prim_b = panvk_get_cs_builder(primary, j);
            struct cs_index addr = cs_scratch_reg64(prim_b, 0);
            struct cs_index size = cs_scratch_reg32(prim_b, 2);
            cs_move64_to(prim_b, addr, cs_root_chunk_gpu_addr(sec_b));
            cs_move32_to(prim_b, size, cs_root_chunk_size(sec_b));
            cs_call(prim_b, addr, size);
            prim_b->req_resource_mask |= sec_b->req_resource_mask;

            struct u_trace *prim_ut = &primary->utrace.uts[j];
            struct u_trace *sec_ut = &secondary->utrace.uts[j];
            u_trace_clone_append(u_trace_begin_iterator(sec_ut),
                                 u_trace_end_iterator(sec_ut), prim_ut, prim_b,
                                 panvk_per_arch(utrace_copy_buffer));
         }
      }

      for (uint32_t j = 0; j < secondary->state.event_count; j++) {
         VkResult event_result = panvk_per_arch(cmd_buffer_merge_event)(
            primary, &secondary->state.events[j]);
         if (event_result != VK_SUCCESS) {
            vk_command_buffer_set_error(&primary->vk, event_result);
            return;
         }
      }
      primary->state.contains_event_waits |=
         secondary->state.contains_event_waits;
      primary->state.contains_timestamp_queries |=
         secondary->state.contains_timestamp_queries;

      /* We need to propagate the suspending state of the secondary command
       * buffer if we want to avoid poisoning the reg file when the secondary
       * command buffer suspended the render pass. */
      primary->state.gfx.render.suspended =
         secondary->state.gfx.render.suspended;

      /* Inherit the occlusion query state so that if the secondary contains
       * begin/end, but the renderpass ends in the primary, the primary can
       * correctly detect that an oq has ended in EndRendering. Do not clobber
       * the primary's own active occlusion query when the secondary inherited
       * it without beginning a new query of its own. */
      if (secondary->state.gfx.render.oq.last)
         primary->state.gfx.render.oq = secondary->state.gfx.render.oq;
      else if (secondary->state.gfx.render.oq.chain)
         primary->state.gfx.render.oq.chain = secondary->state.gfx.render.oq.chain;

      /* If the render context we passed to the secondary command buffer got
       * invalidated, reset the FB/tiler descs and treat things as if we
       * suspended the render pass, since those descriptors have been
       * re-emitted by the secondary command buffer already. */
      if (secondary->state.gfx.render.invalidate_inherited_ctx) {
         memset(&primary->state.gfx.render.fbds, 0,
                sizeof(primary->state.gfx.render.fbds));
         primary->state.gfx.render.tiler = 0;
         primary->state.gfx.render.flags |= VK_RENDERING_RESUMING_BIT;
      }
   }

   /* From the Vulkan 1.3.275 spec:
    *
    *    "When secondary command buffer(s) are recorded to execute on a
    *    primary command buffer, the secondary command buffer inherits no
    *    state from the primary command buffer, and all state of the primary
    *    command buffer is undefined after an execute secondary command buffer
    *    command is recorded. There is one exception to this rule - if the
    *    primary command buffer is inside a render pass instance, then the
    *    render pass and subpass state is not disturbed by executing secondary
    *    command buffers. For state dependent commands (such as draws and
    *    dispatches), any state consumed by those commands must not be
    *    undefined."
    *
    * Therefore, it's the client's job to reset all the state in the primary
    * after the secondary executes.  However, if we're doing any internal
    * dirty tracking, we may miss the fact that a secondary has messed with
    * GPU state if we don't invalidate all our internal tracking.
    */
   panvk_cmd_invalidate_state(primary);
   panvk_cs_barrier_state_reset_dirty(primary);
}

static bool
image_barrier_invalidates_crc(const VkImageMemoryBarrier2 *barrier,
                              const struct panvk_image *image)
{
   if (barrier->oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED)
      return true;

   const bool external_acquire =
      barrier->srcQueueFamilyIndex != barrier->dstQueueFamilyIndex &&
      (barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL ||
       barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);

   if (!external_acquire)
      return false;

   if (image->crc_safe_external)
      return false;

   const VkExternalMemoryAcquireUnmodifiedEXT *unmodified =
      vk_find_struct_const(barrier->pNext,
                           EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT);

   return !unmodified || !unmodified->acquireUnmodifiedMemory;
}

static uint64_t
panvk_per_arch(image_barrier_crc_header_addr)(
   const VkImageMemoryBarrier2 *barrier)
{
   const VkImageSubresourceRange *range = &barrier->subresourceRange;
   if (range->baseMipLevel != 0)
      return 0;

   if (!(range->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT))
      return 0;

   VK_FROM_HANDLE(panvk_image, image, barrier->image);

   if (!image_barrier_invalidates_crc(barrier, image))
      return 0;

   return panvk_image_plane_crc_header_addr(image);
}

void
panvk_per_arch(collect_crc_invalidation_deps)(const VkDependencyInfo *info,
                                              struct panvk_cs_deps *deps,
                                              uint64_t *crc_addrs)
{
   assert(!deps->crc.addrs);
   assert(!deps->crc.count);

   deps->crc.addrs = crc_addrs;

   for (uint32_t i = 0; i < info->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *barrier = &info->pImageMemoryBarriers[i];
      uint64_t addr = panvk_per_arch(image_barrier_crc_header_addr)(barrier);

      if (!addr)
         continue;

      bool duplicate = false;
      for (uint32_t j = 0; j < deps->crc.count; j++) {
         duplicate |= crc_addrs[j] == addr;
      }

      if (!duplicate) {
         crc_addrs[deps->crc.count++] = addr;
      }

      struct panvk_sync_scope src = {
         barrier->srcStageMask,
         barrier->srcAccessMask,
      };
      struct panvk_sync_scope dst = {
         barrier->dstStageMask,
         barrier->dstAccessMask,
      };

      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);

      deps->crc.src_subqueue_mask |=
         vk_stages_to_subqueue_mask(src.stages, SYNC_SCOPE_FIRST);
      deps->crc.dst_subqueue_mask |=
         vk_stages_to_subqueue_mask(dst.stages, SYNC_SCOPE_SECOND);
   }
}

void
panvk_per_arch(cmd_invalidate_crc)(struct cs_builder *b,
                                   uint64_t crc_header_addr)
{
   if (!crc_header_addr)
      return;

#if PAN_ARCH == 10
   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index valid = cs_scratch_reg32(b, 2);

   cs_move64_to(b, addr, crc_header_addr);
   cs_move32_to(b, valid, 0);

   cs_store32(b, valid, addr, PAN_CRC_VALID_OFFSET);
#elif PAN_ARCH >= 11
   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index init = cs_scratch_reg32(b, 2);
   struct cs_index mask = cs_scratch_reg32(b, 3);

   cs_move64_to(b, addr, crc_header_addr);
   cs_load32_to(b, init, addr, PAN_CRC_INIT_OFFSET);

   cs_add_imm32(b, init, init, 1);

   cs_move32_to(b, mask, PAN_CRC_INIT_MASK);
   cs_and32(b, init, init, mask);

   cs_store32(b, init, addr, PAN_CRC_INIT_OFFSET);
#endif

   cs_flush_stores(b);
}
