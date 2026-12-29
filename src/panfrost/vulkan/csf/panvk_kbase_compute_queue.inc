/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#if defined(HAVE_PAN_KMOD_KBASE)

#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include "pan_model.h"
#include "panvk_perf_knobs.h"

#include "c11/threads.h"
#include "util/os_time.h"

#include "panvk_kbase_device.h"
#include "panvk_kbase_dvfs.h"
#include "panvk_event.h"

#include "vk_sync_timeline.h"

static void kbase_event_queue_cleanup(struct panvk_gpu_queue *queue);

/* 换新代价隐藏（heap-renewal-hiding-20261102）P-1 计时探针：只打印、不改行为。 */
static bool
kbase_hide_timing_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = getenv("PANVK_KBASE_HIDE_TIMING") != NULL;
   return enabled;
}

/* ts-query-promote-20261104：含 timestamp 写入的命令缓冲在 kbase 提交路径上已验证可用
 * （E1 oracle + CTS 32 例），故该项默认不再参与守卫拒绝；设回滚 token 可恢复旧行为。 */
static bool
kbase_ts_query_reject(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = getenv("PANVK_KBASE_TS_QUERY_REJECT") != NULL;
   return enabled;
}

/* 换新代价隐藏 B（heap-renewal-hiding-20261102）：旧堆的销毁（TERM 归还整代分块页，
 * 实测 p50 ≈ 104 ms，见阶段 README §5.1）从提交路径挪到后台线程；线程句柄由队列持有，
 * `kbase_compute_cleanup()` 时 join。销毁失败只落 stderr。 */
static int
kbase_heap_retire_thread(void *arg)
{
   struct kbase_kmod_heap *heap = arg;
   const uint64_t t0 = kbase_hide_timing_enabled() ? os_time_get_nano() : 0;
   const int err = kbase_kmod_heap_destroy(heap);
   if (kbase_hide_timing_enabled())
      fprintf(stderr, "KBASE_HIDE_TIMING destroy_thread_us=%llu\n",
              (unsigned long long)((os_time_get_nano() - t0) / 1000));
   if (err)
      fprintf(stderr, "KBASE_HIDE_RETIRE_FAIL errno=%d (%s)\n", errno,
              strerror(errno));
   return 0;
}

static bool
kbase_retire_heap_async(struct panvk_gpu_queue *queue,
                        struct kbase_kmod_heap *heap)
{
   /* 上一次的销毁线程未收 ⇒ 先 join（销毁间隔 ≥ 一个世代，正常为已完成）。 */
   if (queue->kbase.retire_thread_valid) {
      const uint64_t join_t0 =
         kbase_hide_timing_enabled() ? os_time_get_nano() : 0;
      thrd_join(queue->kbase.retire_thread, NULL);
      if (kbase_hide_timing_enabled())
         fprintf(stderr, "KBASE_HIDE_TIMING join_us=%llu\n",
                 (unsigned long long)((os_time_get_nano() - join_t0) / 1000));
      queue->kbase.retire_thread_valid = false;
   }
   if (thrd_create(&queue->kbase.retire_thread, kbase_heap_retire_thread,
                   heap) != thrd_success)
      return false;
   queue->kbase.retire_thread_valid = true;
   return true;
}

#define KBASE_TIMELINE_MAX_SUBMIT_SYNCS 16
/* The CALL-time GPU wait list carries both timeline payload waits and the
 * counter waits a binary semaphore's armed completion describes, so it is
 * larger than the number of timeline syncs a submission may name. */
#define KBASE_MAX_SUBMIT_GPU_WAITS 32
/* Maximum command-buffer streams batched into one ring entry (<= 128 qwords
 * of cs_call instructions, well within the 512-qword ring-entry buffer). */
#define KBASE_MAX_BATCH_STREAMS 32

struct kbase_compute_entry {
   uint64_t commands[512];
   uint32_t size;
   uint32_t subqueue;
   uint64_t target;
   uint64_t stream;
   uint32_t stream_size;
   const uint64_t *stream_cpu;
   /* GPU-side waits that gate this stream's work, and (for the signal entry)
    * the payload value that has to be in place before its add. */
   const struct panvk_kbase_timeline_wait *timeline_waits;
   uint32_t timeline_wait_count;
   const struct panvk_kbase_timeline_wait *completion_waits;
   uint32_t completion_wait_count;
   const struct panvk_kbase_timeline_signal *timeline_signals;
   uint32_t timeline_signal_count;
   /* Set when the encoded stream blocks on a timeline wait: the ring reclaim
    * path must not call the queue lost while it is legitimately blocked. */
   bool gpu_timeline_wait;
};

/* PANVK_KBASE_EXPERIMENT token match, kept local so this file has no extra
 * link dependency. */
static bool
kbase_experiment_enabled(const char *name)
{
   const char *env = getenv("PANVK_KBASE_EXPERIMENT");
   if (!env || !*env)
      return false;

   const size_t name_len = strlen(name);
   for (const char *p = env; *p;) {
      const char *end = strchr(p, ',');
      const size_t len = end ? (size_t)(end - p) : strlen(p);
      if (len == name_len && !memcmp(p, name, len))
         return true;
      if (!end)
         break;
      p = end + 1;
   }
   return false;
}

static bool
kbase_compute_encode_streams(struct panvk_gpu_queue *queue, uint32_t subqueue,
                             const struct panvk_kbase_csf_stream *streams,
                             uint32_t stream_count, uint64_t heap,
                             uint32_t flush_id, bool skip_pre_flush,
                             bool post_clean, bool post_clean_skip_lsc,
                             const uint64_t deferred_progress[PANVK_SUBQUEUE_COUNT],
                             const struct panvk_kbase_timeline_wait *timeline_waits,
                             uint32_t timeline_wait_count,
                             const struct panvk_kbase_timeline_wait *completion_waits,
                             uint32_t completion_wait_count,
                             const struct panvk_kbase_timeline_signal *timeline_signals,
                             uint32_t timeline_signal_count,
                             struct kbase_compute_entry *entry)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct drm_panthor_csif_info *csif = panvk_get_csif_props(dev);
   struct panvk_kbase_csf_encode_info info = {
      .register_count = csif->cs_reg_count,
      .unpreserved_count = csif->unpreserved_cs_reg_count,
      .scoreboard_count = dev->csf.sb.count,
      .ls_slot = SB_ID(LS),
      .flush_slot = SB_ID(IMM_FLUSH),
      .deferred_slot = SB_ID(DEFERRED_SYNC),
      .iterator_slot = SB_ITER(0),
      .iterator_mask = dev->csf.sb.all_iters_mask,
      .context_register = PANVK_CS_REG_SUBQUEUE_CTX_START,
      .progress_seqno_base_reg = PANVK_CS_REG_PROGRESS_SEQNO_START,
      .deferred_progress = {
         deferred_progress ? deferred_progress[0] : 0,
         deferred_progress ? deferred_progress[1] : 0,
         deferred_progress ? deferred_progress[2] : 0,
      },
      .resource_mask = get_resource_mask(subqueue),
      .context_address = panvk_priv_mem_dev_addr(queue->subqueues[subqueue].context),
      .heap_address = subqueue == PANVK_SUBQUEUE_COMPUTE ? 0 : heap,
      .stream_address = stream_count == 1 ? streams[0].address : 0,
      .stream_size = stream_count == 1 ? streams[0].size : 0,
      .streams = stream_count > 1 ? streams : NULL,
      .stream_count = stream_count > 1 ? stream_count : 0,
      .flush_id = flush_id,
      .skip_pre_flush = skip_pre_flush,
      .post_clean = post_clean,
      .post_clean_skip_lsc = post_clean_skip_lsc,
      .seqno_address = kbase_csf_queue_seqno_va(queue->kbase.queues[subqueue]),
      .timeline_waits = timeline_waits,
      .timeline_wait_count = timeline_wait_count,
      .completion_waits = completion_waits,
      .completion_wait_count = completion_wait_count,
      .timeline_signals = timeline_signals,
      .timeline_signal_count = timeline_signal_count,
   };
   /* Probe writeback: opt-in through PANVK_DEBUG=alias_writeback so the
    * production stream is byte-identical unless someone asks for it.
    * addr.dev is the aliased ring window base, so +RENDER_DESC_RINGBUF_SIZE
    * lands in the second alias entry, which is the extent no GPU access has
    * exercised yet.
    */
   if (PANVK_DEBUG(ALIAS_WRITEBACK) && queue->render_desc_ringbuf.addr.dev &&
       subqueue == PANVK_SUBQUEUE_COMPUTE) {
      info.probe_address = queue->render_desc_ringbuf.addr.dev +
                           RENDER_DESC_RINGBUF_SIZE;
      info.probe_value = 0x1122334455667788ull;
   }
   /* Geometry probe: same write, but aimed at the LAST alias entry, so the
    * entry walk is exercised for counts other than the production 2.  The
    * write lands at (entry_count-1)*stride into the repeated backing BO, which
    * for count N is offset ((N-1)*stride) mod stride == 0 in the backing page,
    * so the readback address stays the backing base.
    */
   if (PANVK_DEBUG(ALIAS_GEOMETRY) && queue->render_desc_ringbuf.addr.dev &&
       subqueue == PANVK_SUBQUEUE_COMPUTE) {
      const char *n = getenv("PANVK_KBASE_ALIAS_ENTRIES");
      long entries = (n && *n) ? strtol(n, NULL, 0) : 2;
      if (entries < 2 || entries > 4)
         entries = 2;
      info.probe_address = queue->render_desc_ringbuf.addr.dev +
                           (uint64_t)(entries - 1) * RENDER_DESC_RINGBUF_SIZE;
      info.probe_value = 0x1122334455667788ull;
   }
   entry->subqueue = subqueue;
   entry->stream = stream_count ? streams[0].address : 0;
   entry->stream_size = stream_count ? streams[0].size : 0;
   entry->timeline_waits = timeline_waits;
   entry->timeline_wait_count = timeline_wait_count;
   entry->gpu_timeline_wait = timeline_wait_count != 0;
   return panvk_per_arch(kbase_csf_encode)(&info, entry->commands,
                                           sizeof(entry->commands), &entry->size);
}

static bool
kbase_compute_encode_ex(struct panvk_gpu_queue *queue, uint32_t subqueue,
                          uint64_t stream, uint32_t stream_size, uint64_t heap,
                          uint32_t flush_id, bool skip_pre_flush,
                          const struct panvk_kbase_timeline_wait *timeline_waits,
                          uint32_t timeline_wait_count,
                          const struct panvk_kbase_timeline_wait *completion_waits,
                          uint32_t completion_wait_count,
                          const struct panvk_kbase_timeline_signal *timeline_signals,
                          uint32_t timeline_signal_count,
                          struct kbase_compute_entry *entry)
{
   const struct panvk_kbase_csf_stream single = {
      .address = stream,
      .size = stream_size,
   };
   return kbase_compute_encode_streams(queue, subqueue, &single, 1, heap,
                                       flush_id, skip_pre_flush, false, false, NULL,
                                       timeline_waits, timeline_wait_count,
                                       completion_waits, completion_wait_count,
                                       timeline_signals, timeline_signal_count,
                                       entry);
}

static bool
kbase_compute_encode(struct panvk_gpu_queue *queue, uint32_t subqueue,
                       uint64_t stream, uint32_t stream_size, uint64_t heap,
                       const struct panvk_kbase_timeline_wait *timeline_waits,
                       uint32_t timeline_wait_count,
                       const struct panvk_kbase_timeline_wait *completion_waits,
                       uint32_t completion_wait_count,
                       const struct panvk_kbase_timeline_signal *timeline_signals,
                       uint32_t timeline_signal_count,
                       struct kbase_compute_entry *entry)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   return kbase_compute_encode_ex(queue, subqueue, stream, stream_size, heap,
                                  panvk_get_flush_id(dev), false,
                                  timeline_waits, timeline_wait_count,
                                  completion_waits, completion_wait_count,
                                  timeline_signals, timeline_signal_count,
                                  entry);
}

static VkResult
kbase_compute_execute(struct panvk_gpu_queue *queue,
                        const struct kbase_compute_entry *const *entries, uint32_t count,
                        bool wait_for_completion)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct kbase_csf_submit_entry submit[PANVK_SUBQUEUE_COUNT];
   struct kbase_csf_queue *queues[PANVK_SUBQUEUE_COUNT];
   uint64_t targets[PANVK_SUBQUEUE_COUNT];
   if (!count || count > PANVK_SUBQUEUE_COUNT)
      return VK_ERROR_UNKNOWN;
   static int diag_res = -1;
   if (diag_res < 0)
      diag_res = getenv("PANVK_KBASE_DIAG_RES") != NULL;
   if (diag_res) {
      fprintf(stderr, "KBASE_DIAG_SUBMIT count=%u", count);
      for (uint32_t di = 0; di < count; di++)
         fprintf(stderr, " %u:%" PRIu64, entries[di]->subqueue,
                 entries[di]->target);
      fprintf(stderr, "\n");
   }
   for (uint32_t i = 0; i < count; i++) {
      uint32_t sq = entries[i]->subqueue;
      queues[i] = queue->kbase.queues[sq];
      targets[i] = entries[i]->target;
      submit[i] = (struct kbase_csf_submit_entry){
         .queue = queues[i], .commands = entries[i]->commands,
         .size = entries[i]->size, .target = targets[i],
      };
   }
   /* KCPU completion probe.
    *
    * The compute stream already ends with SYNC_ADD64 of +1 at the queue's
    * seqno address, and kbase_csf_wait() below polls that same word from the
    * CPU.  Parking a KCPU CQS wait on it asks the kernel's own event path the
    * same question, which is the mechanism a real completion signal needs.
    *
    * The wait and the fence signal go on a separate KCPU queue from the
    * submission: a CQS wait cannot be released by anything queued behind it.
    */
   struct kbase_csf_kcpu *kcpu_probe = NULL;
   int kcpu_probe_fd = -1;
   if (PANVK_DEBUG(KCPU_EVENT) && count == 1 &&
       entries[0]->subqueue == PANVK_SUBQUEUE_COMPUTE) {
      uint64_t seqno_va = kbase_csf_queue_seqno_va(queues[0]);
      uint64_t expect = targets[0] - 1;
      kcpu_probe = kbase_csf_kcpu_create(dev->kbase.ctx);
      if (!kcpu_probe) {
         fprintf(stderr, "KBASE_KCPU_EVENT_RESULT stage=create_failed errno=%d\n",
                 errno);
      } else if (kbase_csf_kcpu_cqs_wait(kcpu_probe, seqno_va, expect)) {
         fprintf(stderr, "KBASE_KCPU_EVENT_RESULT stage=wait_failed errno=%d\n",
                 errno);
         kbase_csf_kcpu_destroy(kcpu_probe);
         kcpu_probe = NULL;
      } else if (kbase_csf_kcpu_fence_signal(kcpu_probe, &kcpu_probe_fd)) {
         fprintf(stderr, "KBASE_KCPU_EVENT_RESULT stage=signal_failed errno=%d\n",
                 errno);
         kbase_csf_kcpu_destroy(kcpu_probe);
         kcpu_probe = NULL;
      } else {
         fprintf(stderr, "KBASE_KCPU_EVENT_ARMED seqno=0x%016" PRIx64
                         " expect=%" PRIu64 " fd=%d\n",
                 seqno_va, expect, kcpu_probe_fd);
      }
   }

   {
      struct panvk_physical_device *phys_dev =
         to_panvk_physical_device(dev->vk.physical);
      if (phys_dev->kbase_dvfs)
         panvk_kbase_dvfs_notify_active(phys_dev->kbase_dvfs);
   }

   while (kbase_csf_submit(submit, count)) {
      /* The userspace ring is smaller than the amount of work an
       * asynchronous submit can leave queued, so drain the queue's current
       * target and retry instead of failing the submission. */
      if (errno != EAGAIN) {
         if (kcpu_probe)
            kbase_csf_kcpu_destroy(kcpu_probe);
         return vk_queue_set_lost(&queue->vk, "kbase submission failed");
      }
      uint64_t reclaim_ns = 5000000000ull;
      for (uint32_t i = 0; i < count; i++) {
         if (entries[i]->gpu_timeline_wait) {
            reclaim_ns = 60000000000ull;
            break;
         }
      }
      const char *reclaim_env = getenv("PANVK_KBASE_TEST_RECLAIM_NS");
      if (reclaim_env && *reclaim_env) {
         long long v = strtoll(reclaim_env, NULL, 0);
         if (v > 0)
            reclaim_ns = (uint64_t)v;
      }
      uint64_t pending[PANVK_SUBQUEUE_COUNT];
      bool any = false;
      for (uint32_t i = 0; i < count; i++) {
         pending[i] = queue->kbase.targets[entries[i]->subqueue];
         any |= pending[i] != 0;
      }
      if (!any ||
          kbase_csf_wait(queues, count, pending,
                         os_time_get_nano() + reclaim_ns) != 1) {
         if (kcpu_probe)
            kbase_csf_kcpu_destroy(kcpu_probe);
         return vk_queue_set_lost(&queue->vk, "kbase ring reclaim failed");
      }
   }
   for (uint32_t i = 0; i < count; i++)
      queue->kbase.targets[entries[i]->subqueue] = targets[i];
   if (!wait_for_completion)
      return VK_SUCCESS;
   static bool wait_ns_loaded;
   static uint64_t cached_wait_ns = 5000000000ull;
   if (unlikely(!wait_ns_loaded)) {
      const char *wt = getenv("PANVK_KBASE_TEST_WAIT_NS");
      if (wt && *wt) {
         long long v = strtoll(wt, NULL, 0);
         if (v > 0)
            cached_wait_ns = (uint64_t)v;
      }
      wait_ns_loaded = true;
   }
   uint64_t deadline = os_time_get_nano() + cached_wait_ns;
   int waited = kbase_csf_wait(queues, count, targets, deadline);
   if (waited != 1) {
      if (getenv("PANVK_KBASE_TEST_SYNCOBJS")) {
         /* Temporary diagnostic: the subqueue sync cells are written by the
          * GPU, so invalidate before reading.  Default off. */
         panvk_priv_mem_invalidate(
            queue->syncobjs, 0, 64);
         pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
         const uint8_t *cells = panvk_priv_mem_host_addr(queue->syncobjs);
         uint64_t wanted[PANVK_SUBQUEUE_COUNT] = {0};
         for (uint32_t i = 0; i < count; i++)
            wanted[entries[i]->subqueue] = targets[i];
         if (!cells) {
            fprintf(stderr, "KBASE_TEST_SYNCOBJS cpu_ptr=null\n");
         } else {
            uint64_t cell[PANVK_SUBQUEUE_COUNT] = {0};
            for (unsigned k = 0; k < PANVK_SUBQUEUE_COUNT; k++)
               memcpy(&cell[k],
                      cells + k * sizeof(struct panvk_cs_sync64),
                      sizeof(uint64_t));
            fprintf(stderr,
                    "KBASE_TEST_SYNCOBJS cell0=%" PRIu64 " cell1=%" PRIu64
                    " cell2=%" PRIu64 " vt_target=%" PRIu64
                    " frag_target=%" PRIu64 " compute_target=%" PRIu64 "\n",
                    cell[0], cell[1], cell[2], wanted[0], wanted[1],
                    wanted[2]);
         }
         fflush(stderr);
      }
      if (getenv("PANVK_KBASE_TEST_WAIT_TRACE")) {
         int wait_errno = errno;
         fprintf(stderr, "KBASE_TEST_WAIT_RESULT ret=%d errno=%d (%s)\n",
                 waited, wait_errno, strerror(wait_errno));
         uint32_t subqueues = 0;
         uint64_t wanted[PANVK_SUBQUEUE_COUNT] = {0};
         for (uint32_t i = 0; i < count; i++) {
            subqueues |= BITFIELD_BIT(entries[i]->subqueue);
            wanted[entries[i]->subqueue] = targets[i];
         }
         fprintf(stderr,
                 "KBASE_TEST_WAIT first=%u count=%u subqueues=0x%x "
                 "vt_target=%" PRIu64 " frag_target=%" PRIu64
                 " vt_current=%" PRIu64 " frag_current=%" PRIu64 "\n",
                 entries[0]->subqueue, count, subqueues, wanted[0], wanted[1],
                 queue->kbase.targets[0], queue->kbase.targets[1]);
         for (uint32_t i = 0; i < count; i++) {
            struct kbase_csf_queue *q = queues[i];
            const uint64_t *map = kbase_csf_queue_seqno_map(q);
            fprintf(stderr,
                    "KBASE_TEST_QUEUE idx=%u subqueue=%u target=%" PRIu64
                    " seqno_va=0x%" PRIx64 " published=%" PRIu64
                    " seqno_now=%" PRIu64 " err=%u"
                    " insert=%" PRIu64 " extract=%" PRIu64 " active=%u\n",
                    i, entries[i]->subqueue, targets[i],
                    kbase_csf_queue_seqno_va(q),
                    kbase_csf_queue_published_target(q),
                    map ? map[0] : 0,
                    map ? *(uint32_t *)((uint8_t *)map + 8) : 0,
                    kbase_csf_queue_published_insert(q),
                    kbase_csf_queue_extract(q), kbase_csf_queue_active(q));
            if (entries[i]->stream_cpu && entries[i]->stream_size) {
               uint64_t words = entries[i]->stream_size / 8;
               if (words > 96)
                  words = 96;
               fprintf(stderr, "KBASE_TEST_STREAM idx=%u words=%" PRIu64 "\n",
                       i, words);
               for (uint64_t w = 0; w < words; w += 8) {
                  fprintf(stderr, "  +%03" PRIu64 ":", w * 8);
                  for (uint64_t k = 0; k < 8 && w + k < words; k++)
                     fprintf(stderr, " %016" PRIx64, entries[i]->stream_cpu[w + k]);
                  fprintf(stderr, "\n");
               }
            }
            uint64_t ring_size = 0;
            const uint8_t *ring = kbase_csf_queue_ring_map(q, &ring_size);
            if (ring && ring_size) {
               uint64_t at = kbase_csf_queue_extract(q);
               for (uint32_t c = 0; c < 5; c++) {
                  uint64_t line = (at - 128 + c * 64) & (ring_size - 1);
                  fprintf(stderr, "KBASE_TEST_RING idx=%u off=%" PRIu64
                                  " (extract=%" PRIu64 "):", i, line, at);
                  for (uint32_t w = 0; w < 8; w++) {
                     uint64_t off = (line + w * 8) & (ring_size - 1);
                     uint64_t val;
                     memcpy(&val, ring + off, sizeof(val));
                     fprintf(stderr, " %016" PRIx64, val);
                  }
                  fprintf(stderr, "\n");
               }
            }
         }
         fflush(stderr);
      }
      if (kcpu_probe)
         kbase_csf_kcpu_destroy(kcpu_probe);
      return vk_queue_set_lost(&queue->vk, "kbase completion failed");
   }

   if (kcpu_probe) {
      struct pollfd pfd = {.fd = kcpu_probe_fd, .events = POLLIN};
      int ready = poll(&pfd, 1, 2000);
      fprintf(stderr, "KBASE_KCPU_EVENT_RESULT ready=%d revents=0x%x "
                      "target=%" PRIu64 "\n",
              ready, ready > 0 ? pfd.revents : 0, targets[0]);
      close(kcpu_probe_fd);
      kcpu_probe_fd = -1;
      kbase_csf_kcpu_destroy(kcpu_probe);
   }

   /* Probe readback: with PANVK_DEBUG=alias_writeback the compute stream also
    * wrote a known value into the second alias entry.  The alias repeats one
    * backing BO, so that write lands at the start of the backing mapping, and
    * addr.host points exactly there.  A match proves the GPU resolved the
    * second entry to the expected physical page.
    *
    * The same execute path also runs the queue's init stream, which carries no
    * probe write, so the first observation legitimately reads zero.  Report
    * each one and let the last submission be the one that must match.
    */
   if ((PANVK_DEBUG(ALIAS_WRITEBACK) || PANVK_DEBUG(ALIAS_GEOMETRY)) &&
       queue->render_desc_ringbuf.addr.host) {
      const uint64_t expected = 0x1122334455667788ull;
      const uint64_t observed =
         *(volatile uint64_t *)queue->render_desc_ringbuf.addr.host;
      fprintf(stderr, "KBASE_ALIAS_WRITEBACK_RESULT expected=0x%016" PRIx64
                      " observed=0x%016" PRIx64 " match=%u\n",
              expected, observed, observed == expected);
      fflush(stderr);
   }
   return VK_SUCCESS;
}

static VkResult kbase_compute_init_with_priority(struct panvk_gpu_queue *queue,
                                                 uint8_t priority);

static inline VkResult
kbase_compute_init(struct panvk_gpu_queue *queue)
{
   return kbase_compute_init_with_priority(queue, 1);
}

static bool
kbase_queue_is_gpu_busy(void *ctx)
{
   struct panvk_gpu_queue *queue = ctx;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct kbase_csf_queue *q = queue->kbase.queues[i];
      if (q && kbase_csf_queue_is_busy(q))
         return true;
   }
   return false;
}

static bool
kbase_compute_cleanup(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   if (phys_dev && phys_dev->kbase_dvfs)
      panvk_kbase_dvfs_unregister_queue(phys_dev->kbase_dvfs, queue);
   kbase_event_queue_cleanup(queue);
   bool stopped = true;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (queue->kbase.queues[i] && kbase_csf_queue_stop(queue->kbase.queues[i]))
         stopped = false;
   }
   if (!stopped) {
      dev->kbase.quarantined = true;
      return false;
   }
   /* 隐藏模式：等后台销毁线程收尾，再拆堆。 */
   if (queue->kbase.retire_thread_valid) {
      thrd_join(queue->kbase.retire_thread, NULL);
      queue->kbase.retire_thread_valid = false;
   }
   if (queue->kbase.retired_heap && kbase_kmod_heap_destroy(queue->kbase.retired_heap)) {
      dev->kbase.quarantined = true;
      return false;
   }
   queue->kbase.retired_heap = NULL;
   if (queue->kbase.heap && kbase_kmod_heap_destroy(queue->kbase.heap)) {
      dev->kbase.quarantined = true;
      return false;
   }
   queue->kbase.heap = NULL;
   if (queue->kbase.desc_alias && kbase_kmod_alias_destroy(queue->kbase.desc_alias)) {
      dev->kbase.quarantined = true;
      return false;
   }
   queue->kbase.desc_alias = NULL;
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (queue->kbase.queues[i]) {
         kbase_csf_queue_unref(queue->kbase.queues[i]);
         queue->kbase.queues[i] = NULL;
      }
      panvk_pool_free_mem(&queue->subqueues[i].context);
      panvk_pool_free_mem(&queue->subqueues[i].regs_save);
   }
   panvk_pool_free_mem(&queue->syncobjs);
   panvk_pool_free_mem(&queue->render_desc_ringbuf.syncobj);
   if (queue->render_desc_ringbuf.bo) {
      pan_kmod_bo_put(queue->render_desc_ringbuf.bo);
      queue->render_desc_ringbuf.bo = NULL;
   }
   /* addr.host is a borrowed view of the backing mapping, not an owned one:
    * bo_free() and kbase_kmod_alias_destroy() already released it.  Clear it
    * so nothing downstream tries to unmap through it.
    */
   queue->render_desc_ringbuf.addr.host = NULL;
   panvk_pool_free_mem(&queue->tiler_heap.desc);
   panvk_pool_free_mem(&queue->tiler_heap.oom_fbd);
   panvk_pool_free_mem(&queue->tiler_heap.oom_final_fbds);
   if (queue->kbase.init_stream) {
      panvk_priv_bo_unref(queue->kbase.init_stream);
      queue->kbase.init_stream = NULL;
   }
   if (queue->kbase.dvs_bo) {
      /* The DVS buffer must outlive the group: it is unrefed only after all
       * streams (and therefore the shared group) are gone. */
      panvk_priv_bo_unref(queue->kbase.dvs_bo);
      queue->kbase.dvs_bo = NULL;
   }
   return true;
}

#define KBASE_VERTEX_STORES_INITIAL_CHUNKS 32

static struct kbase_kmod_heap *
kbase_graphics_heap_create(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   uint32_t initial_chunks = MIN2(MAX2(phys_dev->csf.tiler.initial_chunks, 4u),
                                  phys_dev->csf.tiler.max_chunks);
   const char *init_chunks_env = getenv("PANVK_KBASE_TILER_INITIAL_CHUNKS");
   if (init_chunks_env && *init_chunks_env) {
      long v = strtol(init_chunks_env, NULL, 0);
      if (v >= 1 && v <= (long)phys_dev->csf.tiler.max_chunks)
         initial_chunks = (uint32_t)v;
   }

   /* A tiler-heap OOM in the middle of a render pass makes the firmware
    * retry the interrupted vertex batch, so a side-effecting vertex shader
    * runs twice for those vertices.  Pre-sizing to 32 chunks (64 MiB) covers
    * the 28-chunk Vulkan memory-model vertex passes (improving full
    * dEQP-VK.memory_model.*.vert* from ~100 fails to 637/640 and
    * atomic_operations.*vert* to 66/66), while leaving the default
    * configuration (vertexPipelineStoresAndAtomics=false) at 1 chunk.
    * Even at 64 chunks a ~0.35% 256-invocation atomicrmw.vert failure remains
    * on Mali-G925, so the feature stays opt-in only. */
   if (dev->vk.enabled_features.vertexPipelineStoresAndAtomics)
      initial_chunks = MAX2(initial_chunks, KBASE_VERTEX_STORES_INITIAL_CHUNKS);

   /* Reuse the device-level MTK SLC memory group determined once at kbase
    * device init (pan_prod_id + /sys/devices/platform/mgm + PANVK_KBASE_MEM_GROUP
    * override) so polygon lists stay in SLC between VT tiling and fragment
    * binning without redundant sysfs probes. Fall back to group 0 only if the
    * kernel MGM rejects the group (not on genuine OOM). */
   const uint8_t slc_group = kbase_kmod_dev_gpu_mem_group(dev->kmod.dev);
   if (slc_group != 0) {
      struct kbase_kmod_heap *slc_heap = kbase_kmod_heap_create(
         dev->kmod.dev, dev->kmod.vm, phys_dev->csf.tiler.chunk_size,
         initial_chunks, phys_dev->csf.tiler.max_chunks, UINT16_MAX, slc_group,
         panvk_kbase_heap_buf_desc_enabled());
      if (slc_heap)
         return slc_heap;
      if (errno == ENOMEM)
         return NULL;
   }

   return kbase_kmod_heap_create(dev->kmod.dev, dev->kmod.vm,
                                 phys_dev->csf.tiler.chunk_size,
                                 initial_chunks,
                                 phys_dev->csf.tiler.max_chunks,
                                 UINT16_MAX, 0,
                                 panvk_kbase_heap_buf_desc_enabled());
}

static void
kbase_graphics_heap_desc(struct panvk_gpu_queue *queue, struct kbase_kmod_heap *heap)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   queue->tiler_heap.context.dev_addr = kbase_kmod_heap_context(heap);
   queue->tiler_heap.chunk_size = phys_dev->csf.tiler.chunk_size;
   panvk_priv_mem_write_desc(queue->tiler_heap.desc, 0, TILER_HEAP, cfg) {
      cfg.size = queue->tiler_heap.chunk_size;
      cfg.base = kbase_kmod_heap_first_chunk(heap);
      cfg.bottom = cfg.base + 64;
      cfg.top = cfg.base + cfg.size;
   }
}

static VkResult
kbase_graphics_resources(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   if (kbase_kmod_jit_init(dev->kmod.dev, 1ull << 25, 1ull << 25, 255))
      return VK_ERROR_INITIALIZATION_FAILED;
   queue->kbase.heap = kbase_graphics_heap_create(queue);
   if (!queue->kbase.heap)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct panvk_pool_alloc_info alloc = {.size = 4096 + 65536, .alignment = 4096};
   queue->tiler_heap.desc = panvk_pool_alloc_mem(&dev->mempools.rw, alloc);
   if (!panvk_priv_mem_check_alloc(queue->tiler_heap.desc))
      return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);
   kbase_graphics_heap_desc(queue, queue->kbase.heap);
   struct panvk_desc_ringbuf *ring = &queue->render_desc_ringbuf;
   ring->size = RENDER_DESC_RINGBUF_SIZE;
   ring->bo = pan_kmod_bo_alloc(dev->kmod.dev, dev->kmod.vm, ring->size, 0);
   if (!ring->bo)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   /* Entry count is fixed at 2 in production (a double-buffered window).  The
    * alias geometry probe overrides it to check that GPU resolution of the
    * later entries holds for other counts; see PANVK_DEBUG=alias_geometry.
    */
   uint32_t alias_entries = 2;
   if (PANVK_DEBUG(ALIAS_GEOMETRY)) {
      const char *n = getenv("PANVK_KBASE_ALIAS_ENTRIES");
      if (n && *n) {
         long v = strtol(n, NULL, 0);
         if (v >= 2 && v <= 4)
            alias_entries = (uint32_t)v;
      }
   }
   queue->kbase.desc_alias =
      kbase_kmod_alias_create(ring->bo, ring->size, alias_entries);
   if (!queue->kbase.desc_alias)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   ring->addr.dev = kbase_kmod_alias_gpu_va(queue->kbase.desc_alias);
   /* SAME_VA makes the backing BO's CPU mapping address equal to its GPU
    * address.  Record it so the window can be inspected from the driver, and
    * so a debug probe has something to compare against.
    *
    * Read-only by contract: the backing mapping is owned by bo_free and the
    * alias mapping is owned by kbase_kmod_alias_destroy(), both of which
    * munmap it themselves.  kbase_compute_cleanup() therefore clears this
    * field instead of unmapping through it, which would double-munmap.
    */
   ring->addr.host = kbase_kmod_bo_gpu_va(ring->bo) ?
                        (void *)(uintptr_t)kbase_kmod_bo_gpu_va(ring->bo) :
                        NULL;
   alloc = (struct panvk_pool_alloc_info){.size = sizeof(struct panvk_cs_sync32),
                                          .alignment = 64};
   ring->syncobj = panvk_pool_alloc_mem(&dev->mempools.rw, alloc);
   if (!panvk_priv_mem_check_alloc(ring->syncobj))
      return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);
   panvk_priv_mem_write(ring->syncobj, 0, struct panvk_cs_sync32, syncobj) {
      *syncobj = (struct panvk_cs_sync32){.seqno = RENDER_DESC_RINGBUF_SIZE};
   }
   queue->kbase.graphics_ready = true;
   return VK_SUCCESS;
}

#define PANVK_DVS_PAGES_PER_CORE 6

/* Deferred vertex shading work buffer (dvs_buf in group create).  The low 12
 * bits of the VA carry the page count per core, matching the vendor layout
 * (base | PANVK_DVS_PAGES_PER_CORE).  Only allocated for the `dvs` experiment;
 * 0 keeps the group in early-vertex-shading mode. */
static uint64_t
kbase_alloc_dvs_buf(struct panvk_gpu_queue *queue)
{
#if PAN_ARCH < 12
   return 0;
#else
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   if (!phys_dev->kmod.dev)
      return 0;
   const uint32_t cores =
      MAX2(util_last_bit64(phys_dev->kmod.dev->props.shader_present), 1);
   const uint64_t size =
      (uint64_t)(PANVK_DVS_PAGES_PER_CORE * cores + 1) * 4096;
   if (panvk_priv_bo_create(dev, size, PAN_KMOD_BO_FLAG_NO_MMAP,
                            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
                            &queue->kbase.dvs_bo) != VK_SUCCESS) {
      queue->kbase.dvs_bo = NULL;
      return 0;
   }
   assert(!(queue->kbase.dvs_bo->addr.dev & 0xfff));
   return queue->kbase.dvs_bo->addr.dev | PANVK_DVS_PAGES_PER_CORE;
#endif
}

static VkResult
kbase_compute_init_with_priority(struct panvk_gpu_queue *queue,
                                 uint8_t priority)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   if (PANVK_DEBUG(TRACE))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   if (kbase_kmod_jit_init(dev->kmod.dev, 1ull << 25, 1ull << 25, 255))
      return VK_ERROR_INITIALIZATION_FAILED;
   /* Single-CSG experiment: one persistent group per Vulkan queue holding one
    * command stream per subqueue (CSI0 = vertex/tiler, CSI1 = fragment,
    * CSI2 = compute), instead of one group per subqueue with csi_index 0.
    * Only the layout changes; heap ops, OOM handling and heap renewal keep
    * their existing token-controlled behaviour. */
   /* P1-42 promotion: single-CSG is the default layout.  csgPerSubqueue rolls
    * back to the previous one-group-per-subqueue behaviour (which also turns
    * heap ops off and re-enables whole-heap renewal). */
   const bool single_csg = !kbase_experiment_enabled("csgPerSubqueue");
   /* The tiler-OOM exception handler is only meaningful when every subqueue
    * shares one group: the firmware accounts heap chunks and in-flight
    * fragment work per group, and the exception is registered on the
    * fragment stream of that same group.  On the multi-CSG layout this is
    * deliberately off (the legacy per-queue groups never set csi_handlers). */
   bool oom_handler =
      single_csg && panvk_device_kbase_heap_ops(dev);
   struct kbase_csf_group *single_group = NULL;
   if (single_csg) {
      /* 5th-Gen Valhall (arch >= 12) Deferred Vertex Shading (DVS): enabled by
       * default via PANVK_KBASE_DVS (opt-out with PANVK_KBASE_DVS=0 or
       * PANVK_KBASE_EXPERIMENT=noDvs). */
      const bool want_dvs =
         (PANVK_PERF(KBASE_DVS) || kbase_experiment_enabled("dvs")) &&
         !kbase_experiment_enabled("noDvs");
      const uint64_t dvs_buf = want_dvs ? kbase_alloc_dvs_buf(queue) : 0;
      single_group = kbase_csf_group_create(dev->kbase.ctx,
                                            PANVK_SUBQUEUE_COUNT, priority,
                                            oom_handler, dvs_buf);
      if (!single_group && dvs_buf && (errno == ENOTSUP || errno == EINVAL)) {
         /* Graceful fallback if an older kbase UAPI (< 1.18) lacks dvs_buf. */
         if (queue->kbase.dvs_bo) {
            panvk_priv_bo_unref(queue->kbase.dvs_bo);
            queue->kbase.dvs_bo = NULL;
         }
         single_group = kbase_csf_group_create(dev->kbase.ctx,
                                               PANVK_SUBQUEUE_COUNT, priority,
                                               oom_handler, 0);
         dev->kbase.dvs_enabled = false;
         dev->kbase.dvs_disabled = true;
      } else if (single_group && dvs_buf) {
         if (!dev->kbase.dvs_disabled)
            dev->kbase.dvs_enabled = true;
      } else {
         dev->kbase.dvs_enabled = false;
         dev->kbase.dvs_disabled = true;
      }
      /* Some kernels report UAPI >= 1.18 but do not implement the 40-byte
       * CS_QUEUE_GROUP_CREATE_1_18 ioctl (ioctl nr 58); for example the
       * MediaTek MT6983 (Mali-G710) kernel reports UAPI 1.18 and only accepts
       * the 32-byte 1.6 layout, which cannot carry csi_handlers.  kbase then
       * rejects a group created with the tiler-OOM exception handler (ENOTSUP).
       * Retry without the handler and fall back to CPU-driven tiler heap
       * renewal so device creation succeeds on those kernels. */
      if (!single_group && oom_handler && errno == ENOTSUP) {
         oom_handler = false;
         dev->kbase.tiler_heap_ops = false;
         single_group = kbase_csf_group_create(dev->kbase.ctx,
                                               PANVK_SUBQUEUE_COUNT, priority,
                                               false, 0);
         if (single_group)
            mesa_logw("panvk/kbase: kernel has no CS exception-handler CSG "
                      "layout (UAPI 1.18 without ioctl 58); using the 1.6 "
                      "layout and CPU tiler-heap renewal\n");
      }
      if (!single_group) {
         mesa_loge("panvk/kbase: kbase_csf_group_create failed: %s\n",
                   strerror(errno));
         return VK_ERROR_INITIALIZATION_FAILED;
      }
   } else {
      dev->kbase.dvs_enabled = false;
      dev->kbase.dvs_disabled = true;
   }
   /* CS_QUEUE_REGISTER uses a 0..15 queue priority scale (distinct from
    * CS_QUEUE_GROUP_CREATE's 0..3 CSG priority).  Use 8 (medium-high) for
    * normal queues instead of 1/15 starvation. */
   const uint8_t reg_priority =
      (priority == 0) ? 4 : (priority == 1 ? 8 : (priority == 2 ? 12 : 15));
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      queue->kbase.queues[i] =
         single_csg
            ? kbase_csf_queue_create_in_group(dev->kbase.ctx, single_group, i,
                                              65536, reg_priority)
            : kbase_csf_queue_create(dev->kbase.ctx, 65536, priority);
      if (!queue->kbase.queues[i]) {
         if (single_group)
            kbase_csf_group_unref(single_group);
         return VK_ERROR_INITIALIZATION_FAILED;
      }
   }
   if (single_group)
      kbase_csf_group_unref(single_group);
   VkResult result = kbase_graphics_resources(queue);
   if (result != VK_SUCCESS)
      return result;
   if (oom_handler) {
      /* Incremental rendering needs a scratch FBD for the tiler-OOM exception
       * handler.  The multi-CSG/default paths never allocate it. */
      struct panvk_pool_alloc_info oom_alloc = {
         .size = get_fbd_size(true, MAX_RTS),
#if PAN_ARCH >= 14
         .alignment = alignof(struct panvk_fb_layer_state),
#else
         .alignment = pan_alignment(FRAMEBUFFER),
#endif
      };
      queue->tiler_heap.oom_fbd =
         panvk_pool_alloc_mem(&dev->mempools.rw, oom_alloc);
      if (!panvk_priv_mem_check_alloc(queue->tiler_heap.oom_fbd))
         return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);

      oom_alloc.size *= MAX_FRAMEBUFFER_LAYERS;
      queue->tiler_heap.oom_final_fbds =
         panvk_pool_alloc_mem(&dev->mempools.rw, oom_alloc);
      if (!panvk_priv_mem_check_alloc(queue->tiler_heap.oom_final_fbds))
         return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   queue->kbase.hide_retire_enabled = kbase_experiment_enabled("heapHideRetire");
   struct panvk_pool_alloc_info alloc = {
      .size = ALIGN_POT(sizeof(struct panvk_cs_sync64), 64) * PANVK_SUBQUEUE_COUNT,
      .alignment = 64,
   };
   /* Cross-group waits require a BASE_MEM_CSF_EVENT allocation.  A cached
    * rw-pool slice does not wake the waiting command stream, and the old
    * seqno-16 workaround permanently hides missed dependencies.  Refuse
    * initialization when the native event protocol is unavailable instead of
    * silently selecting an incorrect synchronization mode. */
   if (kbase_experiment_enabled("syncCellLegacy") ||
       kbase_experiment_enabled("syncCellMitigation") ||
       !(dev->kmod.dev->props.supported_bo_flags & PAN_KMOD_BO_FLAG_CSF_EVENT))
      return VK_ERROR_FEATURE_NOT_PRESENT;

   struct panvk_priv_bo *sync_bo;
   result = panvk_priv_bo_create(dev, alloc.size,
                                 PAN_KMOD_BO_FLAG_CSF_EVENT,
                                 VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &sync_bo);
   if (result != VK_SUCCESS)
      return result;
   queue->syncobjs = (struct panvk_priv_mem){
      .bo = (uintptr_t)sync_bo,
      .offset = 0,
   };
   if (!panvk_priv_mem_check_alloc(queue->syncobjs))
      return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);

   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      panvk_priv_mem_write(queue->syncobjs, i * sizeof(struct panvk_cs_sync64),
                           struct panvk_cs_sync64, cell) {
         *cell = (struct panvk_cs_sync64){.seqno = 1};
      }
   }
   result = panvk_priv_bo_create(dev, 4096 * (PANVK_SUBQUEUE_COUNT + 1),
                                 PAN_KMOD_BO_FLAG_WB_MMAP,
                                 VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
                                 &queue->kbase.init_stream);
   if (result != VK_SUCCESS)
      return result;
   const struct drm_panthor_csif_info *csif = panvk_get_csif_props(dev);
   struct kbase_compute_entry init_entries[PANVK_SUBQUEUE_COUNT];
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct panvk_subqueue *subq = &queue->subqueues[i];
      if (dev->dump_region_size[i]) {
         alloc.size = dev->dump_region_size[i];
         subq->regs_save = panvk_pool_alloc_mem(&dev->mempools.rw, alloc);
         if (!panvk_priv_mem_check_alloc(subq->regs_save))
            return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }
      alloc.size = sizeof(struct panvk_cs_subqueue_context);
      subq->context = panvk_pool_alloc_mem(&dev->mempools.rw, alloc);
      if (!panvk_priv_mem_check_alloc(subq->context))
         return panvk_catch_indirect_alloc_failure(VK_ERROR_OUT_OF_DEVICE_MEMORY);
      panvk_priv_mem_write(subq->context, 0, struct panvk_cs_subqueue_context, ctx) {
         *ctx = (struct panvk_cs_subqueue_context){
            .syncobjs = panvk_priv_mem_dev_addr(queue->syncobjs),
            .reg_dump_addr = panvk_priv_mem_dev_addr(subq->regs_save),
#if PAN_ARCH == 10
            .iter_sb = SB_ITER(0),
#endif
         };
         if (i != PANVK_SUBQUEUE_COMPUTE) {
            ctx->render.tiler_heap = panvk_priv_mem_dev_addr(queue->tiler_heap.desc);
            ctx->render.geom_buf = (ctx->render.tiler_heap + 4096) | 16;
            ctx->render.desc_ringbuf = (struct panvk_cs_desc_ringbuf){
               .syncobj = panvk_priv_mem_dev_addr(queue->render_desc_ringbuf.syncobj),
               .ptr = queue->render_desc_ringbuf.addr.dev,
            };
         }
         if (oom_handler && i == PANVK_SUBQUEUE_FRAGMENT) {
            /* The tiler-OOM exception handler is registered on the fragment
             * stream, so only that subqueue gets the scratch FBD (same
             * contract as the panthor path). */
            ctx->tiler_oom_ctx.ir_scratch_fbd_ptr =
               panvk_priv_mem_dev_addr(queue->tiler_heap.oom_fbd);
            ctx->tiler_oom_ctx.ir_final_fbds =
               panvk_priv_mem_dev_addr(queue->tiler_heap.oom_final_fbds);
         }
      }
      struct cs_builder_conf conf = {.nr_registers = csif->cs_reg_count,
                                     .nr_kernel_registers = csif->unpreserved_cs_reg_count,
                                     .ls_sb_slot = SB_ID(LS)};
      struct cs_buffer buffer = {
         .cpu = (uint64_t *)((uint8_t *)queue->kbase.init_stream->addr.host + i * 4096),
         .gpu = queue->kbase.init_stream->addr.dev + i * 4096,
         .capacity = 4096 / sizeof(uint64_t),
      };
      struct cs_builder b;
      cs_builder_init(&b, &conf, buffer);
      cs_move64_to(&b, cs_subqueue_ctx_reg(&b), panvk_priv_mem_dev_addr(subq->context));
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++)
         cs_move64_to(&b, cs_progress_seqno_reg(&b, j), 0);
      cs_end(&b);
      queue->kbase.init_size[i] = cs_is_valid(&b) ? cs_root_chunk_size(&b) : 0;
      cs_builder_fini(&b);
      if (!queue->kbase.init_size[i])
         return VK_ERROR_INITIALIZATION_FAILED;
      panvk_priv_bo_flush(queue->kbase.init_stream, i * 4096, queue->kbase.init_size[i]);
      init_entries[i].target = 1;
      if (!kbase_compute_encode(queue, i, buffer.gpu, queue->kbase.init_size[i],
                                 queue->tiler_heap.context.dev_addr,
                                 NULL, 0, NULL, 0, NULL, 0, &init_entries[i]))
         return VK_ERROR_INITIALIZATION_FAILED;
   }
   memset((uint8_t *)queue->kbase.init_stream->addr.host +
             PANVK_SUBQUEUE_COUNT * 4096, 0, sizeof(uint64_t));
   panvk_priv_bo_flush(queue->kbase.init_stream, PANVK_SUBQUEUE_COUNT * 4096,
                        sizeof(uint64_t));
   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
   const struct kbase_compute_entry *init_ptrs[PANVK_SUBQUEUE_COUNT];
   for (unsigned i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      init_ptrs[i] = &init_entries[i];
   result = kbase_compute_execute(queue, init_ptrs, PANVK_SUBQUEUE_COUNT,
                                  true);
   if (result == VK_SUCCESS) {
      struct panvk_physical_device *phys_dev =
         to_panvk_physical_device(dev->vk.physical);
      if (phys_dev && phys_dev->kbase_dvfs)
         panvk_kbase_dvfs_register_queue(phys_dev->kbase_dvfs, queue,
                                         kbase_queue_is_gpu_busy);
   }
   return result;
}

/* First-frame readiness report.
 *
 * Static scaffolding only: it describes what a graphics submission would do
 * and refuses nothing.  It exists so the first-frame experiment has a single
 * place to assert its preconditions, and so the assumptions written down in
 * first-frame-prep-20261018/EXPERIMENT-CARD.md have a counterpart in code.
 *
 * Deliberately does not submit, encode, or touch the heap.  Enabling it
 * changes no behaviour beyond a debug line.
 */
struct kbase_first_frame_report {
   bool graphics_ready;
   bool has_graphics_chunk;
   bool has_tiler_heap;
   bool desc_alias_present;
   unsigned graphics_subqueues;
   uint64_t tiler_heap_context;
};

static struct kbase_first_frame_report
kbase_first_frame_probe(struct panvk_gpu_queue *queue,
                        const struct vk_queue_submit *submit)
{
   struct kbase_first_frame_report report = {
      .graphics_ready = queue->kbase.graphics_ready,
      .has_tiler_heap = queue->kbase.heap != NULL,
      .desc_alias_present = queue->kbase.desc_alias != NULL,
      .tiler_heap_context = queue->tiler_heap.context.dev_addr,
   };
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         if (!cs_root_chunk_size(b))
            continue;
         if (j != PANVK_SUBQUEUE_COMPUTE) {
            report.has_graphics_chunk = true;
            report.graphics_subqueues |= 1u << j;
         }
      }
   }
   return report;
}

/* Completion object for an asynchronous submission: the signal is not
 * satisfied by the CPU, only by the GPU seqnos the submit published. */
static VkResult
kbase_completion_wait(void *data, uint32_t target_count,
                      const uint64_t *targets, uint64_t abs_timeout_ns)
{
   struct panvk_gpu_queue *queue = data;
   struct kbase_csf_queue *queues[PANVK_SUBQUEUE_COUNT];
   if (target_count > PANVK_SUBQUEUE_COUNT)
      return VK_ERROR_UNKNOWN;
   for (uint32_t i = 0; i < target_count; i++)
      queues[i] = queue->kbase.queues[i];
   int waited = kbase_csf_wait(queues, target_count, targets, abs_timeout_ns);
   if (waited == 1)
      return VK_SUCCESS;
   /* The sync layer hands out short absolute slices and retries, so an
    * expired slice is a timeout rather than a lost device. */
   if (waited == 0)
      return VK_TIMEOUT;
   return vk_queue_set_lost(&queue->vk, "kbase completion failed");
}

static void
kbase_completion_retain(void *data)
{
}

static void
kbase_completion_release(void *data)
{
}

/* The (queue, target) pairs a signal submission armed: waiting until those
 * targets retire is exactly waiting for that submission's work, and the
 * targets are queue seqno cells, so each pair becomes a counter wait the
 * encoder can poll.  A queue with no seqno address, or a count that does not
 * fit the caller's room, leaves the wait on the host instead. */
static bool
kbase_completion_describe(void *data, uint32_t count, const uint64_t *targets,
                          struct panvk_kbase_timeline_wait *out, uint32_t cap,
                          uint32_t *described)
{
   struct panvk_gpu_queue *queue = data;
   if (count == 0 || count > cap)
      return false;
   for (uint32_t i = 0; i < count; i++) {
      uint64_t address = kbase_csf_queue_seqno_va(queue->kbase.queues[i]);
      if (!address)
         return false;
      out[i] = (struct panvk_kbase_timeline_wait){
         .address = address,
         .value = targets[i],
      };
   }
   *described = count;
   return true;
}

static const struct panvk_kbase_completion_ops kbase_completion_ops = {
   .wait = kbase_completion_wait,
   .describe = kbase_completion_describe,
   .retain = kbase_completion_retain,
   .release = kbase_completion_release,
};

/* Per-generation tiler-heap budget, in draws.  Half the smallest generation
 * capacity measured on the reference device (917,504 draws, see
 * mesa-port-backups/heap-capacity-shape-20261101), leaving room for the load
 * dimensions that have not been measured yet. */
#define KBASE_TILER_DRAW_BUDGET 458752u

struct kbase_batch_meta {
   uint8_t active_mask;
   uint64_t sync_points[PANVK_SUBQUEUE_COUNT];
};

static inline uint8_t
kbase_cmdbuf_active_mask(struct panvk_cmd_buffer *cmdbuf)
{
   uint8_t mask = 0;
   for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
      if (cs_root_chunk_size(panvk_get_cs_builder(cmdbuf, j)))
         mask |= BITFIELD_BIT(j);
   }
   return mask;
}

static uint32_t
kbase_next_batch_end(const struct vk_queue_submit *submit, uint32_t start,
                     uint32_t limit)
{
   const uint32_t max_end = MIN2(start + limit, submit->command_buffer_count);
   struct panvk_cmd_buffer *first =
      container_of(submit->command_buffers[start], struct panvk_cmd_buffer, vk);
   const uint8_t mask = kbase_cmdbuf_active_mask(first);
   uint32_t end = start + 1;
   while (end < max_end) {
      struct panvk_cmd_buffer *cb =
         container_of(submit->command_buffers[end], struct panvk_cmd_buffer, vk);
      if (kbase_cmdbuf_active_mask(cb) != mask)
         break;
      end++;
   }
   return end;
}

static bool
kbase_heap_renew_due(uint32_t submits, uint64_t draws, uint32_t submit_interval,
                     uint64_t draw_budget)
{
   if (submits >= submit_interval)
      return true;

   return draw_budget && draws >= draw_budget;
}

static VkResult
kbase_compute_submit_immediate(struct panvk_gpu_queue *queue,
                               struct vk_queue_submit *submit)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   static int async_submit_state = -1;
   if (async_submit_state < 0) {
      const char *async_env = getenv("PANVK_KBASE_ASYNC_SUBMIT");
      async_submit_state = async_env == NULL || strcmp(async_env, "0") != 0;
   }
   const bool async_submit = async_submit_state != 0;
   if (PANVK_DEBUG(FIRST_FRAME)) {
      struct kbase_first_frame_report r = kbase_first_frame_probe(queue, submit);
      fprintf(stderr,
              "KBASE_FIRST_FRAME graphics_ready=%u graphics_chunk=%u "
              "graphics_subqueues=0x%x tiler_heap=%u heap_ctx=0x%llx "
              "desc_alias=%u\n",
              r.graphics_ready, r.has_graphics_chunk, r.graphics_subqueues,
              r.has_tiler_heap, (unsigned long long)r.tiler_heap_context,
              r.desc_alias_present);
      fflush(stderr);
   }
   if (vk_queue_submit_has_bind(submit) || PANVK_DEBUG(TRACE))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   struct vk_sync_wait cpu_waits_stack[16];
   struct vk_sync_wait *cpu_waits = NULL;
   bool cpu_waits_heap = false;
   if (submit->wait_count) {
      if (submit->wait_count <= ARRAY_SIZE(cpu_waits_stack)) {
         cpu_waits = cpu_waits_stack;
      } else {
         cpu_waits = calloc(submit->wait_count, sizeof(*cpu_waits));
         if (!cpu_waits)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         cpu_waits_heap = true;
      }
   }
   uint32_t cpu_wait_count = 0;
   struct vk_sync_wait timeline_waits_src[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   uint32_t timeline_wait_count = 0;
   /* Length of the CALL-time GPU wait list the encoder receives: the binary
    * waits described below plus the timeline waits reserved further down. */
   uint32_t gpu_wait_count = 0;
   /* Gating waits as the encoder needs them: the payload address each stream
    * must poll and the value it must reach.  Filled once `result` exists. */
   struct panvk_kbase_timeline_wait timeline_waits[KBASE_MAX_SUBMIT_GPU_WAITS];
   struct vk_sync *timeline_signal_syncs[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   uint64_t timeline_signal_values[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   struct panvk_kbase_timeline_signal timeline_signals[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   uint32_t timeline_signal_count = 0;
   bool timeline_signal_reserved[KBASE_TIMELINE_MAX_SUBMIT_SYNCS] = {0};
   for (uint32_t i = 0; i < submit->wait_count; i++) {
      if (panvk_kbase_timeline_is_sync(submit->waits[i].sync)) {
         bool merged = false;
         for (uint32_t j = 0; j < timeline_wait_count; j++) {
            if (timeline_waits_src[j].sync == submit->waits[i].sync) {
               if (submit->waits[i].wait_value > timeline_waits_src[j].wait_value)
                  timeline_waits_src[j].wait_value = submit->waits[i].wait_value;
               merged = true;
               break;
            }
         }
         if (merged)
            continue;
         if (timeline_wait_count == KBASE_TIMELINE_MAX_SUBMIT_SYNCS) {
            if (cpu_waits_heap)
               free(cpu_waits);
            return VK_ERROR_FEATURE_NOT_PRESENT;
         }
         timeline_waits_src[timeline_wait_count] = submit->waits[i];
         timeline_wait_count++;
      } else if (submit->waits[i].sync->type == &panvk_kbase_sync_type &&
                 submit->waits[i].wait_value == 0) {
         /* A binary semaphore that a submission signalled carries the (queue,
          * target) pairs whose retirement makes it signaled, so the CS can poll
          * them instead of this thread.  Everything else stays on the host, and
          * so does an already-signaled semaphore: its wait is a no-op, but the
          * reset that consumes it still has to happen. */
         uint32_t described = 0;
         if (gpu_wait_count < KBASE_MAX_SUBMIT_GPU_WAITS &&
             panvk_kbase_sync_describe_wait(
                submit->waits[i].sync, &timeline_waits[gpu_wait_count],
                KBASE_MAX_SUBMIT_GPU_WAITS - gpu_wait_count,
                &described) == VK_SUCCESS &&
             described)
            gpu_wait_count += described;
         else
            cpu_waits[cpu_wait_count++] = submit->waits[i];
      } else {
         if (cpu_waits_heap)
            free(cpu_waits);
         return VK_ERROR_FEATURE_NOT_PRESENT;
      }
   }
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      if (panvk_kbase_timeline_is_sync(submit->signals[i].sync)) {
         bool merged = false;
         for (uint32_t j = 0; j < timeline_signal_count; j++) {
            if (timeline_signal_syncs[j] == submit->signals[i].sync) {
               if (submit->signals[i].signal_value > timeline_signal_values[j])
                  timeline_signal_values[j] = submit->signals[i].signal_value;
               merged = true;
               break;
            }
         }
         if (merged)
            continue;
         if (timeline_signal_count == KBASE_TIMELINE_MAX_SUBMIT_SYNCS) {
            if (cpu_waits_heap)
               free(cpu_waits);
            return VK_ERROR_FEATURE_NOT_PRESENT;
         }
         timeline_signal_syncs[timeline_signal_count] = submit->signals[i].sync;
         timeline_signal_values[timeline_signal_count] =
            submit->signals[i].signal_value;
         timeline_signal_count++;
      } else if (submit->signals[i].sync->type != &panvk_kbase_sync_type ||
                 submit->signals[i].signal_value != 0) {
         if (cpu_waits_heap)
            free(cpu_waits);
         return VK_ERROR_FEATURE_NOT_PRESENT;
      }
   }
   if (submit->command_buffer_count > SIZE_MAX / (PANVK_SUBQUEUE_COUNT * sizeof(struct kbase_compute_entry))) {
      if (cpu_waits_heap)
         free(cpu_waits);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   bool graphics = false;
   uint64_t next_targets[PANVK_SUBQUEUE_COUNT];
   memcpy(next_targets, queue->kbase.targets, sizeof(next_targets));
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf = container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      if (cmdbuf->state.contains_timestamp_queries && kbase_ts_query_reject())
         return VK_ERROR_FEATURE_NOT_PRESENT;
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         if (!cs_is_valid(b))
            return VK_ERROR_UNKNOWN;
         if (!cs_root_chunk_size(b))
            continue;
         if (next_targets[j] == UINT64_MAX)
            return VK_ERROR_UNKNOWN;
         next_targets[j]++;
         graphics |= j != PANVK_SUBQUEUE_COMPUTE;
      }
   }
   if (graphics && !queue->kbase.graphics_ready)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   /* The fragment stream carries no FRAGMENT_COMPLETED heap op on kbase, so
    * the heap only grows between renewals.  Renewing on every frame keeps
    * the accounting trivial, but the replacement races the previous heap
    * generation still in flight often enough to strand the fragment seqno;
    * amortize renewal over several submissions the way the reference
    * implementation does. */
   bool renew_heap = false;
   const struct panvk_device *heap_ops_dev =
      to_panvk_device(queue->vk.base.device);
   const bool heap_ops_mode = panvk_device_kbase_heap_ops(heap_ops_dev);
   if (graphics && !heap_ops_mode) {
      static bool knobs_loaded;
      static uint32_t renew_interval;
      static uint64_t renew_draws;
      if (!knobs_loaded) {
         const char *iv = getenv("PANVK_KBASE_TEST_HEAP_INTERVAL");
         long v = (iv && *iv) ? strtol(iv, NULL, 0) : 128;
         renew_interval = (v > 0 && v <= UINT32_MAX) ? (uint32_t)v : 1;
         const char *dv = getenv("PANVK_KBASE_TEST_HEAP_DRAWS");
         long long d = (dv && *dv) ? strtoll(dv, NULL, 0) : KBASE_TILER_DRAW_BUDGET;
         renew_draws = (d > 0) ? (uint64_t)d : 0;
         knobs_loaded = true;
      }
      uint64_t draws = 0;
      for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
         struct panvk_cmd_buffer *cmdbuf = container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
         draws += cmdbuf->state.draw_count;
      }
      queue->kbase.tiler_submit_count++;
      queue->kbase.tiler_draw_count += draws;
      renew_heap = kbase_heap_renew_due(queue->kbase.tiler_submit_count,
                                        queue->kbase.tiler_draw_count,
                                        renew_interval, renew_draws);
   }
   struct kbase_kmod_heap *replacement = NULL;
   if (renew_heap) {
      const uint64_t create_t0 =
         kbase_hide_timing_enabled() ? os_time_get_nano() : 0;
      replacement = kbase_graphics_heap_create(queue);
      if (kbase_hide_timing_enabled())
         fprintf(stderr, "KBASE_HIDE_TIMING create_us=%llu\n",
                 (unsigned long long)((os_time_get_nano() - create_t0) / 1000));
      if (!replacement) {
         if (PANVK_DEBUG(FIRST_FRAME))
            fprintf(stderr, "KBASE_FIRST_FRAME_HEAP_FAIL errno=%d (%s)\n",
                    errno, strerror(errno));
         if (cpu_waits_heap)
            free(cpu_waits);
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
      queue->kbase.tiler_submit_count = 0;
      queue->kbase.tiler_draw_count = 0;
   }
   const uint32_t cmdbuf_count = submit->command_buffer_count;
   struct kbase_compute_entry entries_stack[PANVK_SUBQUEUE_COUNT];
   struct kbase_compute_entry *entries = NULL;
   struct kbase_batch_meta batch_meta_stack[1];
   struct kbase_batch_meta *batch_meta = NULL;
   bool entries_heap = false;
   struct kbase_compute_entry rearm[2];
   uint64_t planned[PANVK_SUBQUEUE_COUNT];
   memcpy(planned, queue->kbase.targets, sizeof(planned));
   uint64_t planned_deferred[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
   memcpy(planned_deferred, queue->kbase.deferred_progress,
          sizeof(planned_deferred));
   uint64_t heap = renew_heap ? kbase_kmod_heap_context(replacement) :
                                kbase_kmod_heap_context(queue->kbase.heap);
   VkResult result = VK_SUCCESS;
   /* Resolve every timeline wait into a GPU-side wait description.  This is
    * the only place a wait is turned into something the GPU polls: the host
    * never waits for these values, so a wait whose signal has not been
    * submitted yet simply leaves the stream blocked in the CS. */
   for (uint32_t i = 0; i < timeline_wait_count; i++) {
      if (gpu_wait_count == KBASE_MAX_SUBMIT_GPU_WAITS) {
         result = VK_ERROR_FEATURE_NOT_PRESENT;
         goto out;
      }
      result = panvk_kbase_timeline_reserve_wait(timeline_waits_src[i].sync,
                                                timeline_waits_src[i].wait_value,
                                                &timeline_waits[gpu_wait_count]);
      if (result != VK_SUCCESS)
         goto out;
      gpu_wait_count++;
   }
   /* Size each batched wave safely against the 512-word ring entry budget,
    * reserving words for fixed prologue/epilogue, first-batch GPU waits, and
    * fused completion waits + timeline signals on the final batch. */
   enum {
      KBASE_RING_ENTRY_WORDS = 512,
      KBASE_RING_FIXED_WORDS = 72,
      KBASE_RING_WORDS_PER_WAIT = 8,
      KBASE_RING_WORDS_PER_SIGNAL = 8,
      KBASE_RING_WORDS_PER_CALL = 5,
   };
   const bool batch_enabled = PANVK_PERF(KBASE_SUBMIT_BATCH);
   const uint32_t tail_signal_words =
      timeline_signal_count
         ? (PANVK_SUBQUEUE_COUNT - 1u) * KBASE_RING_WORDS_PER_WAIT +
              timeline_signal_count * KBASE_RING_WORDS_PER_SIGNAL
         : 0u;
   const uint32_t first_wait_words = gpu_wait_count * KBASE_RING_WORDS_PER_WAIT;
   const uint32_t first_reserved =
      KBASE_RING_FIXED_WORDS + first_wait_words + tail_signal_words;
   const uint32_t first_avail =
      KBASE_RING_ENTRY_WORDS > first_reserved
         ? (KBASE_RING_ENTRY_WORDS - first_reserved)
         : KBASE_RING_WORDS_PER_CALL;
   /* Reserve first_wait_words on every wave as well, because a subqueue that
    * was idle in wave 0 may first become active in a later wave and must still
    * fit all submit-level GPU waits inside its 512-word ring entry. */
   const uint32_t rest_reserved = first_reserved;
   const uint32_t rest_avail =
      KBASE_RING_ENTRY_WORDS > rest_reserved
         ? (KBASE_RING_ENTRY_WORDS - rest_reserved)
         : KBASE_RING_WORDS_PER_CALL;
   const uint32_t first_batch_limit =
      batch_enabled ? CLAMP(first_avail / KBASE_RING_WORDS_PER_CALL, 1u,
                            (uint32_t)KBASE_MAX_BATCH_STREAMS)
                    : 1u;
   const uint32_t rest_batch_limit =
      batch_enabled ? CLAMP(rest_avail / KBASE_RING_WORDS_PER_CALL, 1u,
                            (uint32_t)KBASE_MAX_BATCH_STREAMS)
                    : 1u;
   uint8_t submit_work_subqueues = 0;
   bool submit_vt_needs_clean = false;
   bool submit_frag_lsc_dirty =
      p_atomic_read(&dev->printf.used) != 0 || PANVK_DEBUG(DUMP);
   for (uint32_t i = 0; i < cmdbuf_count; i++) {
      struct panvk_cmd_buffer *cb =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      submit_work_subqueues |= cb->state.work_subqueues;
      if ((cb->state.work_subqueues & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) &&
          !cb->state.skip_vt_clean)
         submit_vt_needs_clean = true;
      if (cb->state.frag_lsc_dirty || cb->state.tls.info.tls.size > 0)
         submit_frag_lsc_dirty = true;
   }
   if (!(submit_work_subqueues & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)))
      submit_vt_needs_clean = true;

   uint32_t planned_batches = 0;
   uint32_t last_active_wave[PANVK_SUBQUEUE_COUNT] = {0, 0, 0};
   for (uint32_t start = 0; start < cmdbuf_count; ) {
      const uint32_t limit = (start == 0) ? first_batch_limit : rest_batch_limit;
      uint32_t next_end = kbase_next_batch_end(submit, start, limit);
      struct panvk_cmd_buffer *first_cb =
         container_of(submit->command_buffers[start], struct panvk_cmd_buffer, vk);
      uint8_t mask = kbase_cmdbuf_active_mask(first_cb);
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         if (mask & BITFIELD_BIT(j))
            last_active_wave[j] = planned_batches;
      }
      start = next_end;
      planned_batches++;
   }
   if (planned_batches == 1) {
      entries = entries_stack;
      batch_meta = batch_meta_stack;
      memset(batch_meta, 0, sizeof(batch_meta_stack));
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         entries[j].size = 0;
         entries[j].stream_cpu = NULL;
         entries[j].gpu_timeline_wait = false;
      }
   } else if (planned_batches > 1) {
      entries = calloc((size_t)planned_batches * PANVK_SUBQUEUE_COUNT, sizeof(*entries));
      batch_meta = calloc(planned_batches, sizeof(*batch_meta));
      if (!entries || !batch_meta) {
         free(entries);
         free(batch_meta);
         entries = NULL;
         batch_meta = NULL;
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto out;
      }
      entries_heap = true;
   }
   if (renew_heap) {
      for (unsigned j = 0; j < 2; j++) {
         if (planned[j] == UINT64_MAX) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         rearm[j].target = ++planned[j];
         uint64_t noop_stream = queue->kbase.init_stream->addr.dev +
                                PANVK_SUBQUEUE_COUNT * 4096;
         /* The rearm streams only drain prior work; keep them on the current
          * heap so the shared heap descriptor still matches what in-flight
          * frames read until they have retired. */
         uint64_t rearm_heap = renew_heap ?
            kbase_kmod_heap_context(queue->kbase.heap) : heap;
         if (!kbase_compute_encode(queue, j, noop_stream, sizeof(uint64_t),
                                   rearm_heap,
                                   NULL, 0, NULL, 0, NULL, 0, &rearm[j])) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
      }
   }
   uint32_t batch_count = 0;
   uint32_t last_wave_flush_id = 0;
   bool last_compute_skip_pre_flush = false;
   bool last_compute_post_clean = false;
   uint32_t last_compute_wait_count = 0;
   struct panvk_kbase_csf_stream last_compute_streams[KBASE_MAX_BATCH_STREAMS];
   uint64_t last_compute_deferred[PANVK_SUBQUEUE_COUNT] = {0};
   uint32_t last_compute_stream_count = 0;
   bool last_frag_skip_pre_flush = false;
   bool last_frag_post_clean = false;
   bool last_frag_post_clean_skip_lsc = false;
   uint32_t last_frag_wait_count = 0;
   struct panvk_kbase_csf_stream last_frag_streams[KBASE_MAX_BATCH_STREAMS];
   uint64_t last_frag_deferred[PANVK_SUBQUEUE_COUNT] = {0};
   uint32_t last_frag_stream_count = 0;
   const uint64_t *last_frag_first_cpu = NULL;
   const uint64_t *last_compute_first_cpu = NULL;
   bool last_frag_deferred_encode = false;
   bool last_compute_deferred_encode = false;
   uint8_t subqueue_waited_mask = 0;
   for (uint32_t start = 0; start < cmdbuf_count; ) {
      const bool is_first_batch = (start == 0);
      const uint32_t limit = is_first_batch ? first_batch_limit : rest_batch_limit;
      uint32_t end = kbase_next_batch_end(submit, start, limit);
      const bool is_last_batch = (end == cmdbuf_count);
      const uint32_t b_idx = batch_count++;
      uint32_t wave_flush_id = panvk_get_flush_id(dev);

      uint8_t batch_work_subqueues = 0;
      uint64_t wave_sync_points[PANVK_SUBQUEUE_COUNT] = {0};
      for (uint32_t i = start; i < end; i++) {
         struct panvk_cmd_buffer *cmdbuf =
            container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
         batch_work_subqueues |= cmdbuf->state.work_subqueues;
         for (unsigned s = 0; s < PANVK_SUBQUEUE_COUNT; s++)
            wave_sync_points[s] += cmdbuf->state.final_sync_points[s];
      }

      uint8_t wave_active_mask = 0;
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct panvk_kbase_csf_stream streams[KBASE_MAX_BATCH_STREAMS];
         uint32_t stream_count = 0;
         const uint64_t *first_cpu = NULL;
         for (uint32_t i = start; i < end; i++) {
            struct panvk_cmd_buffer *cmdbuf =
               container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
            struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
            uint32_t sz = cs_root_chunk_size(b);
            if (!sz)
               continue;
            if (!first_cpu)
               first_cpu = b->root_chunk.buffer.cpu;
            streams[stream_count++] = (struct panvk_kbase_csf_stream){
               .address = cs_root_chunk_gpu_addr(b),
               .size = sz,
            };
         }
         if (!stream_count) {
            for (unsigned s = 0; s < PANVK_SUBQUEUE_COUNT; s++)
               planned_deferred[j][s] += wave_sync_points[s];
            continue;
         }
         wave_active_mask |= BITFIELD_BIT(j);

         struct kbase_compute_entry *entry =
            &entries[b_idx * PANVK_SUBQUEUE_COUNT + j];
         if (planned[j] == UINT64_MAX) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         entry->target = ++planned[j];
         /* Attach submit-level GPU waits on each subqueue's first active wave
          * so multi-wave active-mask transitions (e.g. [gfx, compute]) never
          * drop semaphore waits on a subqueue that was idle in wave 0. */
         const uint32_t entry_wait_count =
            (!batch_enabled || !(subqueue_waited_mask & BITFIELD_BIT(j)))
               ? gpu_wait_count
               : 0;
         subqueue_waited_mask |= BITFIELD_BIT(j);
         const bool subqueue_has_work =
            (batch_work_subqueues & BITFIELD_BIT(j)) != 0;
         const bool skip_pre_flush =
            batch_work_subqueues != 0 && !subqueue_has_work && !entry_wait_count;
         /* When batching defers finish_cs() clean to submit end, emit a single
          * CLEAN (OTHER=NONE) on each active subqueue's final active wave in
          * this submit. Honor skip_vt_clean on VERTEX_TILER (tiler output stays
          * hot in L2 for FRAGMENT, which cleans at submit end) and skip LSC
          * clean on pure tile-writeback FRAGMENT submits with no shader stores
          * or TLS spills. */
         const bool is_sq_last_wave = (b_idx == last_active_wave[j]);
         const bool submit_sq_has_work =
            (submit_work_subqueues & BITFIELD_BIT(j)) != 0;
         const bool sq_needs_post_clean =
            j == PANVK_SUBQUEUE_VERTEX_TILER
               ? (submit_sq_has_work && submit_vt_needs_clean)
               : (submit_sq_has_work ||
                  (submit_work_subqueues == 0 && j == PANVK_SUBQUEUE_COMPUTE));
         const bool post_clean =
            batch_enabled && is_sq_last_wave && sq_needs_post_clean;
         const bool post_clean_skip_lsc =
            j == PANVK_SUBQUEUE_FRAGMENT && !submit_frag_lsc_dirty;
         uint64_t entry_deferred[PANVK_SUBQUEUE_COUNT];
         memcpy(entry_deferred, planned_deferred[j], sizeof(entry_deferred));
         memset(planned_deferred[j], 0, sizeof(planned_deferred[j]));
         const bool last_batch_has_compute =
            is_last_batch &&
            (last_active_wave[PANVK_SUBQUEUE_COMPUTE] == b_idx);
         bool defer_encode = false;
         if (is_last_batch && j == PANVK_SUBQUEUE_COMPUTE) {
            last_wave_flush_id = wave_flush_id;
            last_compute_skip_pre_flush = skip_pre_flush;
            last_compute_post_clean = post_clean;
            last_compute_wait_count = entry_wait_count;
            memcpy(last_compute_streams, streams,
                   stream_count * sizeof(streams[0]));
            memcpy(last_compute_deferred, entry_deferred,
                   sizeof(last_compute_deferred));
            last_compute_stream_count = stream_count;
            last_compute_first_cpu = first_cpu;
            if (timeline_signal_count > 0) {
               last_compute_deferred_encode = true;
               defer_encode = true;
            }
         } else if (is_last_batch && j == PANVK_SUBQUEUE_FRAGMENT) {
            last_wave_flush_id = wave_flush_id;
            last_frag_skip_pre_flush = skip_pre_flush;
            last_frag_post_clean = post_clean;
            last_frag_post_clean_skip_lsc = post_clean_skip_lsc;
            last_frag_wait_count = entry_wait_count;
            memcpy(last_frag_streams, streams,
                   stream_count * sizeof(streams[0]));
            memcpy(last_frag_deferred, entry_deferred,
                   sizeof(last_frag_deferred));
            last_frag_stream_count = stream_count;
            last_frag_first_cpu = first_cpu;
            if (timeline_signal_count > 0 && !last_batch_has_compute) {
               last_frag_deferred_encode = true;
               defer_encode = true;
            }
         }
         if (!defer_encode) {
            if (!kbase_compute_encode_streams(queue, j, streams, stream_count,
                                              heap, wave_flush_id,
                                              skip_pre_flush, post_clean,
                                              post_clean_skip_lsc,
                                              entry_deferred, timeline_waits,
                                              entry_wait_count, NULL, 0, NULL,
                                              0, entry)) {
               result = VK_ERROR_UNKNOWN;
               goto out;
            }
            entry->stream_cpu = first_cpu;
         }
      }
      batch_meta[b_idx].active_mask = wave_active_mask;
      memcpy(batch_meta[b_idx].sync_points, wave_sync_points,
             sizeof(wave_sync_points));
      start = end;
   }
   if (cpu_wait_count) {
      result = vk_sync_wait_many(&dev->vk, cpu_wait_count, cpu_waits,
                                 VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
      if (result != VK_SUCCESS)
         goto out;
   }
   for (uint32_t i = 0; i < cpu_wait_count; i++) {
      result = vk_sync_reset(&dev->vk, cpu_waits[i].sync);
      if (result != VK_SUCCESS) {
         result = vk_queue_set_lost(&queue->vk, "kbase wait consumption failed");
         goto out;
      }
   }
   if (renew_heap) {
      struct kbase_kmod_heap *old = queue->kbase.heap;
      /* Drain all previously submitted VT/FRAG work before rewriting the
       * shared tiler-heap descriptor.  In-flight frames dereference
       * queue->tiler_heap.desc while running; with async submission (and
       * without the CS exception-handler CSG layout) the previous frames can
       * still be executing here, and overwriting base/bottom/top underneath
       * them corrupts the heap and kills the queue group.  The rearm streams
       * are encoded with the old heap and run after every prior entry on
       * those queues, so waiting for them guarantees the descriptor is idle. */
      const struct kbase_compute_entry *rearm_ptrs[2] = {&rearm[0], &rearm[1]};
      result = kbase_compute_execute(queue, rearm_ptrs, 2, true);
      if (result != VK_SUCCESS)
         goto out;
      queue->kbase.retired_heap = old;
      queue->kbase.heap = replacement;
      replacement = NULL;
      kbase_graphics_heap_desc(queue, queue->kbase.heap);
      pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
      if (!queue->kbase.hide_retire_enabled ||
          !kbase_retire_heap_async(queue, old)) {
         const uint64_t destroy_t0 =
            kbase_hide_timing_enabled() ? os_time_get_nano() : 0;
         const int destroy_err = kbase_kmod_heap_destroy(old);
         if (kbase_hide_timing_enabled())
            fprintf(stderr, "KBASE_HIDE_TIMING destroy_us=%llu\n",
                    (unsigned long long)((os_time_get_nano() - destroy_t0) / 1000));
         if (destroy_err) {
            dev->kbase.quarantined = true;
            result = vk_queue_set_lost(&queue->vk, "kbase old heap retirement failed");
            goto out;
         }
      }
      queue->kbase.retired_heap = NULL;
   }
   /* Waits the signal entry itself has to respect: its add may only run once
    * the previous value is in place, and that gate belongs in the stream too,
    * not on the submitting host thread.  When the previous signal is already
    * complete or ordered ahead of us on this same compute ring, FIFO order
    * guarantees it without an extra GPU wait or CS_EVENT_SIGNAL wake. */
   /* Reserve every timeline signal once, checking whether all previous values
    * are already FIFO-ordered on FRAGMENT (for pure-graphics fusion without
    * waking idle COMPUTE) or on COMPUTE. */
   const bool can_try_frag_signal =
      timeline_signal_count && batch_count > 0 &&
      last_compute_stream_count == 0 && last_frag_stream_count > 0;
   struct kbase_csf_queue *frag_queue = queue->kbase.queues[PANVK_SUBQUEUE_FRAGMENT];
   struct kbase_csf_queue *compute_queue = queue->kbase.queues[PANVK_SUBQUEUE_COMPUTE];

   struct panvk_kbase_timeline_wait signal_waits[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   uint32_t signal_wait_count = 0;
   struct panvk_kbase_timeline_wait frag_signal_waits[KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
   uint32_t frag_signal_wait_count = 0;
   bool frag_can_fuse = can_try_frag_signal;
   for (uint32_t i = 0; i < timeline_signal_count; i++) {
      result = panvk_kbase_timeline_reserve_signal(
         timeline_signal_syncs[i], timeline_signal_values[i],
         &timeline_signals[i]);
      if (result != VK_SUCCESS)
         goto out;
      timeline_signal_reserved[i] = true;
      if (frag_can_fuse) {
         bool ordered_on_frag =
            timeline_signals[i].previous_value == 0 ||
            timeline_signals[i].previous_done ||
            timeline_signals[i].previous_queue == frag_queue;
         if (!ordered_on_frag) {
            if (frag_signal_wait_count == KBASE_TIMELINE_MAX_SUBMIT_SYNCS) {
               frag_can_fuse = false;
            } else {
               result = panvk_kbase_timeline_reserve_wait(
                  timeline_signal_syncs[i], timeline_signals[i].previous_value,
                  &frag_signal_waits[frag_signal_wait_count]);
               if (result != VK_SUCCESS)
                  goto out;
               frag_signal_wait_count++;
            }
         }
      }
   }

   /* Fuse timeline signal emission onto the last batch's active FRAGMENT slot
    * on pure-graphics batches (e.g. Zink) when COMPUTE is idle, carrying any
    * cross-queue signal waits directly in completion_waits so pure-graphics
    * frames stay 2-queue instead of waking the idle COMPUTE ring. */
   bool fused_timeline_signal = false;
   uint32_t timeline_signal_sq = PANVK_SUBQUEUE_COMPUTE;
   if (frag_can_fuse) {
      struct kbase_compute_entry *last_frag =
         &entries[(batch_count - 1) * PANVK_SUBQUEUE_COUNT + PANVK_SUBQUEUE_FRAGMENT];
      if (last_frag_deferred_encode || last_frag->size) {
         struct panvk_kbase_timeline_wait
            completion_waits[PANVK_SUBQUEUE_COUNT + KBASE_TIMELINE_MAX_SUBMIT_SYNCS];
         uint32_t completion_wait_count = 0;
         for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            if (j == PANVK_SUBQUEUE_FRAGMENT || !planned[j] ||
                (planned[j] == queue->kbase.targets[j] &&
                 !kbase_csf_queue_is_busy(queue->kbase.queues[j])))
               continue;
            completion_waits[completion_wait_count++] =
               (struct panvk_kbase_timeline_wait){
                  .address = kbase_csf_queue_seqno_va(queue->kbase.queues[j]),
                  .value = planned[j],
               };
         }
         for (uint32_t w = 0; w < frag_signal_wait_count; w++)
            completion_waits[completion_wait_count++] = frag_signal_waits[w];

         if (kbase_compute_encode_streams(queue, PANVK_SUBQUEUE_FRAGMENT,
                                          last_frag_streams,
                                          last_frag_stream_count, heap,
                                          last_wave_flush_id,
                                          last_frag_skip_pre_flush,
                                          last_frag_post_clean,
                                          last_frag_post_clean_skip_lsc,
                                          last_frag_deferred,
                                          timeline_waits,
                                          last_frag_wait_count,
                                          completion_waits,
                                          completion_wait_count,
                                          timeline_signals,
                                          timeline_signal_count, last_frag)) {
            last_frag->stream_cpu = last_frag_first_cpu;
            last_frag_deferred_encode = false;
            fused_timeline_signal = true;
            timeline_signal_sq = PANVK_SUBQUEUE_FRAGMENT;
         }
      }
   }
   if (last_frag_deferred_encode) {
      struct kbase_compute_entry *last_frag =
         &entries[(batch_count - 1) * PANVK_SUBQUEUE_COUNT + PANVK_SUBQUEUE_FRAGMENT];
      if (!kbase_compute_encode_streams(queue, PANVK_SUBQUEUE_FRAGMENT,
                                        last_frag_streams,
                                        last_frag_stream_count, heap,
                                        last_wave_flush_id,
                                        last_frag_skip_pre_flush,
                                        last_frag_post_clean,
                                        last_frag_post_clean_skip_lsc,
                                        last_frag_deferred,
                                        timeline_waits,
                                        last_frag_wait_count,
                                        NULL, 0, NULL, 0, last_frag)) {
         result = VK_ERROR_UNKNOWN;
         goto out;
      }
      last_frag->stream_cpu = last_frag_first_cpu;
      last_frag_deferred_encode = false;
   }

   if (!fused_timeline_signal) {
      for (uint32_t i = 0; i < timeline_signal_count; i++) {
         bool already_ordered =
            timeline_signals[i].previous_value == 0 ||
            timeline_signals[i].previous_done ||
            timeline_signals[i].previous_queue == compute_queue;
         if (!already_ordered) {
            if (signal_wait_count == KBASE_TIMELINE_MAX_SUBMIT_SYNCS) {
               result = VK_ERROR_FEATURE_NOT_PRESENT;
               goto out;
            }
            result = panvk_kbase_timeline_reserve_wait(
               timeline_signal_syncs[i], timeline_signals[i].previous_value,
               &signal_waits[signal_wait_count]);
            if (result != VK_SUCCESS)
               goto out;
            signal_wait_count++;
         }
      }
   }

   /* Otherwise fuse onto the last batch's COMPUTE slot when possible. */
   if (!fused_timeline_signal && timeline_signal_count && batch_count > 0) {
      struct kbase_compute_entry *last_compute =
         &entries[(batch_count - 1) * PANVK_SUBQUEUE_COUNT + PANVK_SUBQUEUE_COMPUTE];
      struct panvk_kbase_timeline_wait completion_waits[PANVK_SUBQUEUE_COUNT];
      uint32_t completion_wait_count = 0;
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         if (j == PANVK_SUBQUEUE_COMPUTE || !planned[j] ||
             (planned[j] == queue->kbase.targets[j] &&
              !kbase_csf_queue_is_busy(queue->kbase.queues[j])))
            continue;
         completion_waits[completion_wait_count++] =
            (struct panvk_kbase_timeline_wait){
               .address = kbase_csf_queue_seqno_va(queue->kbase.queues[j]),
               .value = planned[j],
            };
      }
      if (!signal_wait_count && last_compute_stream_count > 0 &&
          (last_compute_deferred_encode || last_compute->size)) {
         if (kbase_compute_encode_streams(queue, PANVK_SUBQUEUE_COMPUTE,
                                          last_compute_streams,
                                          last_compute_stream_count, heap,
                                          last_wave_flush_id,
                                          last_compute_skip_pre_flush,
                                          last_compute_post_clean,
                                          false,
                                          last_compute_deferred,
                                          timeline_waits,
                                          last_compute_wait_count,
                                          completion_waits,
                                          completion_wait_count,
                                          timeline_signals,
                                          timeline_signal_count, last_compute)) {
            last_compute->stream_cpu = last_compute_first_cpu;
            last_compute_deferred_encode = false;
            fused_timeline_signal = true;
            timeline_signal_sq = PANVK_SUBQUEUE_COMPUTE;
         }
      } else if (last_compute_stream_count == 0 && !last_compute->size &&
                 planned[PANVK_SUBQUEUE_COMPUTE] < UINT64_MAX) {
         struct kbase_compute_entry fused = {0};
         uint64_t noop_stream = queue->kbase.init_stream->addr.dev +
                                PANVK_SUBQUEUE_COUNT * 4096;
         fused.target = planned[PANVK_SUBQUEUE_COMPUTE] + 1;
         if (kbase_compute_encode_ex(queue, PANVK_SUBQUEUE_COMPUTE,
                                     noop_stream, sizeof(uint64_t), heap,
                                     panvk_get_flush_id(dev), true,
                                     signal_waits, signal_wait_count,
                                     completion_waits, completion_wait_count,
                                     timeline_signals, timeline_signal_count,
                                     &fused)) {
            planned[PANVK_SUBQUEUE_COMPUTE] = fused.target;
            *last_compute = fused;
            fused_timeline_signal = true;
            timeline_signal_sq = PANVK_SUBQUEUE_COMPUTE;
         }
      }
   }
   if (last_compute_deferred_encode) {
      struct kbase_compute_entry *last_compute =
         &entries[(batch_count - 1) * PANVK_SUBQUEUE_COUNT + PANVK_SUBQUEUE_COMPUTE];
      if (!kbase_compute_encode_streams(queue, PANVK_SUBQUEUE_COMPUTE,
                                        last_compute_streams,
                                        last_compute_stream_count, heap,
                                        last_wave_flush_id,
                                        last_compute_skip_pre_flush,
                                        last_compute_post_clean,
                                        false,
                                        last_compute_deferred,
                                        timeline_waits,
                                        last_compute_wait_count,
                                        NULL, 0, NULL, 0, last_compute)) {
         result = VK_ERROR_UNKNOWN;
         goto out;
      }
      last_compute->stream_cpu = last_compute_first_cpu;
      last_compute_deferred_encode = false;
   }
   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
   bool submitted_any_work = false;
   for (uint32_t i = 0; i < batch_count; i++) {
      const struct kbase_compute_entry *wave[PANVK_SUBQUEUE_COUNT];
      uint32_t count = 0;
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct kbase_compute_entry *entry = &entries[i * PANVK_SUBQUEUE_COUNT + j];
         if (entry->size)
            wave[count++] = entry;
      }
      if (!count)
         continue;
      submitted_any_work = true;
      result = kbase_compute_execute(queue, wave, count, !async_submit);
      if (result != VK_SUCCESS)
         goto out;
      for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         if (batch_meta[i].active_mask & BITFIELD_BIT(j)) {
            memset(queue->kbase.deferred_progress[j], 0,
                   sizeof(queue->kbase.deferred_progress[j]));
         } else {
            for (unsigned s = 0; s < PANVK_SUBQUEUE_COUNT; s++)
               queue->kbase.deferred_progress[j][s] += batch_meta[i].sync_points[s];
         }
      }
   }
   if (gpu_wait_count && !submitted_any_work) {
      /* Empty submit waiting only on binary semaphores already armed on this
       * same queue (e.g. WSI vkQueuePresentKHR forwarding render_done ->
       * swapchain_fence): queue->kbase.targets already dominates every wait,
       * so skip submitting a redundant noop compute GPU job + L2 flush. */
      bool all_dominated_by_self = async_submit && !timeline_wait_count;
      for (uint32_t w = 0; all_dominated_by_self && w < gpu_wait_count; w++) {
         bool matched = false;
         for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            if (timeline_waits[w].address ==
                   kbase_csf_queue_seqno_va(queue->kbase.queues[j]) &&
                timeline_waits[w].value <= queue->kbase.targets[j]) {
               matched = true;
               break;
            }
         }
         if (!matched)
            all_dominated_by_self = false;
      }
      if (!all_dominated_by_self) {
         struct kbase_compute_entry wait_entry = {0};
         uint64_t noop_stream = queue->kbase.init_stream->addr.dev +
                                PANVK_SUBQUEUE_COUNT * 4096;
         if (queue->kbase.targets[PANVK_SUBQUEUE_COMPUTE] == UINT64_MAX) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         wait_entry.target = queue->kbase.targets[PANVK_SUBQUEUE_COMPUTE] + 1;
         if (!kbase_compute_encode(queue, PANVK_SUBQUEUE_COMPUTE, noop_stream,
                                   sizeof(uint64_t), heap,
                                   timeline_waits, gpu_wait_count,
                                   NULL, 0, NULL, 0,
                                   &wait_entry)) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         const struct kbase_compute_entry *wait_ptr = &wait_entry;
         result = kbase_compute_execute(queue, &wait_ptr, 1, !async_submit);
         if (result != VK_SUCCESS)
            goto out;
      }
   }
   if (timeline_signal_count) {
      if (!fused_timeline_signal) {
         struct panvk_kbase_timeline_wait completion_waits[PANVK_SUBQUEUE_COUNT];
         uint32_t completion_wait_count = 0;
         for (unsigned j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            if (j == PANVK_SUBQUEUE_COMPUTE || !queue->kbase.targets[j])
               continue;
            completion_waits[completion_wait_count++] =
               (struct panvk_kbase_timeline_wait){
                  .address = kbase_csf_queue_seqno_va(queue->kbase.queues[j]),
                  .value = queue->kbase.targets[j],
               };
         }
         struct kbase_compute_entry signal_entry = {0};
         uint64_t noop_stream = queue->kbase.init_stream->addr.dev +
                                PANVK_SUBQUEUE_COUNT * 4096;
         if (queue->kbase.targets[PANVK_SUBQUEUE_COMPUTE] == UINT64_MAX) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         signal_entry.target = queue->kbase.targets[PANVK_SUBQUEUE_COMPUTE] + 1;
         if (!signal_entry.target ||
             !kbase_compute_encode_ex(queue, PANVK_SUBQUEUE_COMPUTE, noop_stream,
                                      sizeof(uint64_t), heap,
                                      panvk_get_flush_id(dev), true,
                                      signal_waits, signal_wait_count,
                                      completion_waits, completion_wait_count,
                                      timeline_signals, timeline_signal_count,
                                      &signal_entry)) {
            result = VK_ERROR_UNKNOWN;
            goto out;
         }
         const struct kbase_compute_entry *sig_ptr = &signal_entry;
         result = kbase_compute_execute(queue, &sig_ptr, 1, !async_submit);
         if (result != VK_SUCCESS)
            goto out;
      }
      for (uint32_t i = 0; i < timeline_signal_count; i++) {
         result = panvk_kbase_timeline_commit_signal(
            &timeline_signals[i],
            &queue->kbase.queues[timeline_signal_sq], 1,
            &queue->kbase.targets[timeline_signal_sq]);
         timeline_signal_reserved[i] = false;
         if (result != VK_SUCCESS)
            goto out;
      }
   }
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      if (panvk_kbase_timeline_is_sync(submit->signals[i].sync))
         continue;
      if (async_submit) {
         result = panvk_kbase_sync_set_pending(
            submit->signals[i].sync, &kbase_completion_ops, queue,
            PANVK_SUBQUEUE_COUNT, queue->kbase.targets);
      } else {
         result = vk_sync_signal(&dev->vk, submit->signals[i].sync, 0);
      }
      if (result != VK_SUCCESS) {
         result = vk_queue_set_lost(&queue->vk, "kbase signal failed");
         break;
      }
   }
out:
   for (uint32_t i = 0; i < timeline_signal_count; i++) {
      if (timeline_signal_reserved[i])
         panvk_kbase_timeline_fail_signal(timeline_signals[i].sync);
   }
   if (cpu_waits_heap)
      free(cpu_waits);
   if (entries_heap) {
      free(entries);
      free(batch_meta);
   }
   if (replacement && kbase_kmod_heap_destroy(replacement)) {
      queue->kbase.retired_heap = replacement;
      dev->kbase.quarantined = true;
   }
   return result;
}

struct kbase_event_state {
   struct list_head link;
   struct panvk_event *event;
   bool set_submitted;
};

struct kbase_deferred_submit {
   struct list_head link;
   struct vk_queue_submit submit;
   struct panvk_event **events;
   bool *ready;
   enum panvk_event_update *last_update;
   uint32_t event_count;
   bool owns_sync;
};

static void
kbase_event_queue_init(struct panvk_gpu_queue *queue)
{
   if (queue->kbase.event.initialized)
      return;

   list_inithead(&queue->kbase.event.deferred);
   list_inithead(&queue->kbase.event.states);
   queue->kbase.event.initialized = true;
}

static struct kbase_event_state *
kbase_event_state_find(struct panvk_gpu_queue *queue,
                       struct panvk_event *event)
{
   list_for_each_entry(struct kbase_event_state, state,
                       &queue->kbase.event.states, link) {
      if (state->event == event)
         return state;
   }
   return NULL;
}

static VkResult
kbase_event_state_reserve(struct panvk_gpu_queue *queue,
                          struct panvk_event *event)
{
   if (kbase_event_state_find(queue, event))
      return VK_SUCCESS;

   struct kbase_event_state *state = calloc(1, sizeof(*state));
   if (!state)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   state->event = panvk_event_ref(event);
   list_addtail(&state->link, &queue->kbase.event.states);
   return VK_SUCCESS;
}

static VkResult
kbase_submission_reserve_events(struct panvk_gpu_queue *queue,
                                const struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         VkResult result = kbase_event_state_reserve(
            queue, cmdbuf->state.events[j].event);
         if (result != VK_SUCCESS)
            return result;
      }
   }
   return VK_SUCCESS;
}

static bool
kbase_event_ready(struct panvk_gpu_queue *queue, struct panvk_event *event)
{
   struct kbase_event_state *state = kbase_event_state_find(queue, event);
   assert(state);
   if (state->set_submitted)
      return true;
   if (!panvk_per_arch(event_is_set)(event))
      return false;
   state->set_submitted = true;
   return true;
}

static bool
kbase_submission_has_waits(const struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         if (cmdbuf->state.events[j].wait)
            return true;
      }
   }
   return false;
}

static bool
kbase_submission_waits_ready(struct panvk_gpu_queue *queue,
                             const struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         const struct panvk_event_ref *ref = &cmdbuf->state.events[j];
         if (ref->wait && !kbase_event_ready(queue, ref->event))
            return false;
      }
   }
   return true;
}

static void
kbase_deferred_destroy(struct panvk_gpu_queue *queue,
                       struct kbase_deferred_submit *deferred)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct vk_queue_submit *submit = &deferred->submit;

   if (deferred->owns_sync) {
      if (submit->_wait_temps) {
         for (uint32_t i = 0; i < submit->wait_count; i++) {
            if (submit->_wait_temps[i])
               vk_sync_destroy(&dev->vk, submit->_wait_temps[i]);
         }
      }
      if (submit->_wait_points) {
         for (uint32_t i = 0; i < submit->wait_count; i++) {
            if (submit->_wait_points[i])
               vk_sync_timeline_point_unref(&dev->vk,
                                            submit->_wait_points[i]);
         }
      }
   }

   for (uint32_t i = 0; i < deferred->event_count; i++)
      panvk_per_arch(event_unref)(dev, deferred->events[i]);

   free(deferred->events);
   free(deferred->ready);
   free(deferred->last_update);
   free(submit->waits);
   free(submit->command_buffers);
   free(submit->signals);
   free(submit->buffer_binds);
   free(submit->image_opaque_binds);
   free(submit->image_binds);
   free(submit->_bind_entries);
   free(submit->_image_bind_entries);
   free(submit->_wait_temps);
   free(submit->_wait_points);
   free(deferred);
}

static VkResult
kbase_deferred_create(struct panvk_gpu_queue *queue,
                      struct vk_queue_submit *source,
                      struct kbase_deferred_submit **out)
{
   struct kbase_deferred_submit *deferred = calloc(1, sizeof(*deferred));
   if (!deferred)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   deferred->submit = *source;
   deferred->submit.waits = NULL;
   deferred->submit.command_buffers = NULL;
   deferred->submit.signals = NULL;
   deferred->submit.buffer_binds = NULL;
   deferred->submit.image_opaque_binds = NULL;
   deferred->submit.image_binds = NULL;
   deferred->submit._bind_entries = NULL;
   deferred->submit._image_bind_entries = NULL;
   deferred->submit._wait_temps = NULL;
   deferred->submit._wait_points = NULL;
   deferred->submit._signal_points = NULL;

   struct vk_queue_submit *submit = &deferred->submit;
   if (submit->wait_count) {
      submit->waits = calloc(submit->wait_count, sizeof(*submit->waits));
      if (!submit->waits)
         goto fail;
      typed_memcpy(submit->waits, source->waits, submit->wait_count);
   }
   if (submit->command_buffer_count) {
      submit->command_buffers =
         calloc(submit->command_buffer_count, sizeof(*submit->command_buffers));
      if (!submit->command_buffers)
         goto fail;
      typed_memcpy(submit->command_buffers, source->command_buffers,
                   submit->command_buffer_count);
   }
   if (submit->signal_count) {
      submit->signals = calloc(submit->signal_count, sizeof(*submit->signals));
      if (!submit->signals)
         goto fail;
      typed_memcpy(submit->signals, source->signals, submit->signal_count);
   }
   if (source->_wait_temps && submit->wait_count) {
      submit->_wait_temps =
         calloc(submit->wait_count, sizeof(*submit->_wait_temps));
      if (!submit->_wait_temps)
         goto fail;
      typed_memcpy(submit->_wait_temps, source->_wait_temps,
                   submit->wait_count);
   }
   if (source->_wait_points && submit->wait_count) {
      submit->_wait_points =
         calloc(submit->wait_count, sizeof(*submit->_wait_points));
      if (!submit->_wait_points)
         goto fail;
      typed_memcpy(submit->_wait_points, source->_wait_points,
                   submit->wait_count);
   }

   if (submit->buffer_bind_count) {
      submit->buffer_binds =
         calloc(submit->buffer_bind_count, sizeof(*submit->buffer_binds));
      if (!submit->buffer_binds)
         goto fail;
      typed_memcpy(submit->buffer_binds, source->buffer_binds,
                   submit->buffer_bind_count);
   }
   if (submit->image_opaque_bind_count) {
      submit->image_opaque_binds =
         calloc(submit->image_opaque_bind_count,
                sizeof(*submit->image_opaque_binds));
      if (!submit->image_opaque_binds)
         goto fail;
      typed_memcpy(submit->image_opaque_binds, source->image_opaque_binds,
                   submit->image_opaque_bind_count);
   }
   if (submit->image_bind_count) {
      submit->image_binds =
         calloc(submit->image_bind_count, sizeof(*submit->image_binds));
      if (!submit->image_binds)
         goto fail;
      typed_memcpy(submit->image_binds, source->image_binds,
                   submit->image_bind_count);
   }

   uint32_t bind_entry_count = 0;
   for (uint32_t i = 0; i < submit->buffer_bind_count; i++) {
      if (UINT32_MAX - bind_entry_count < submit->buffer_binds[i].bindCount)
         goto fail;
      bind_entry_count += submit->buffer_binds[i].bindCount;
   }
   for (uint32_t i = 0; i < submit->image_opaque_bind_count; i++) {
      if (UINT32_MAX - bind_entry_count <
          submit->image_opaque_binds[i].bindCount)
         goto fail;
      bind_entry_count += submit->image_opaque_binds[i].bindCount;
   }
   if (bind_entry_count) {
      submit->_bind_entries =
         calloc(bind_entry_count, sizeof(*submit->_bind_entries));
      if (!submit->_bind_entries)
         goto fail;
   }
   uint32_t bind_offset = 0;
   for (uint32_t i = 0; i < submit->buffer_bind_count; i++) {
      uint32_t count = submit->buffer_binds[i].bindCount;
      if (count) {
         memcpy(submit->_bind_entries + bind_offset,
                source->buffer_binds[i].pBinds,
                count * sizeof(*submit->_bind_entries));
         submit->buffer_binds[i].pBinds = submit->_bind_entries + bind_offset;
         bind_offset += count;
      } else {
         submit->buffer_binds[i].pBinds = NULL;
      }
   }
   for (uint32_t i = 0; i < submit->image_opaque_bind_count; i++) {
      uint32_t count = submit->image_opaque_binds[i].bindCount;
      if (count) {
         memcpy(submit->_bind_entries + bind_offset,
                source->image_opaque_binds[i].pBinds,
                count * sizeof(*submit->_bind_entries));
         submit->image_opaque_binds[i].pBinds =
            submit->_bind_entries + bind_offset;
         bind_offset += count;
      } else {
         submit->image_opaque_binds[i].pBinds = NULL;
      }
   }
   submit->_bind_entry_count = bind_offset;

   uint32_t image_entry_count = 0;
   for (uint32_t i = 0; i < submit->image_bind_count; i++) {
      if (UINT32_MAX - image_entry_count < submit->image_binds[i].bindCount)
         goto fail;
      image_entry_count += submit->image_binds[i].bindCount;
   }
   if (image_entry_count) {
      submit->_image_bind_entries =
         calloc(image_entry_count, sizeof(*submit->_image_bind_entries));
      if (!submit->_image_bind_entries)
         goto fail;
   }
   uint32_t image_offset = 0;
   for (uint32_t i = 0; i < submit->image_bind_count; i++) {
      uint32_t count = submit->image_binds[i].bindCount;
      if (count) {
         memcpy(submit->_image_bind_entries + image_offset,
                source->image_binds[i].pBinds,
                count * sizeof(*submit->_image_bind_entries));
         submit->image_binds[i].pBinds =
            submit->_image_bind_entries + image_offset;
         image_offset += count;
      } else {
         submit->image_binds[i].pBinds = NULL;
      }
   }
   submit->_image_bind_entry_count = image_offset;

   uint32_t required_capacity = 0;
   for (uint32_t i = 0; i < source->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(source->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         if (!cmdbuf->state.events[j].wait)
            continue;
         if (required_capacity == UINT32_MAX)
            goto fail;
         required_capacity++;
      }
   }
   if (required_capacity) {
      deferred->events = calloc(required_capacity, sizeof(*deferred->events));
      deferred->ready = calloc(required_capacity, sizeof(*deferred->ready));
      deferred->last_update = calloc(required_capacity,
                                     sizeof(*deferred->last_update));
      if (!deferred->events || !deferred->ready || !deferred->last_update)
         goto fail;
   }

   for (uint32_t i = 0; i < source->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(source->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         struct panvk_event *event = cmdbuf->state.events[j].event;
         if (!cmdbuf->state.events[j].wait)
            continue;
         uint32_t k = 0;
         while (k < deferred->event_count && deferred->events[k] != event)
            k++;
         if (k < deferred->event_count)
            continue;
         assert(deferred->event_count < required_capacity);
         deferred->events[k] = panvk_event_ref(event);
         deferred->ready[k] = kbase_event_ready(queue, event);
         deferred->event_count++;
      }
   }

   for (uint32_t i = 0; i < source->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(source->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         const struct panvk_event_ref *ref = &cmdbuf->state.events[j];
         struct panvk_event *event = ref->event;
         uint32_t k = 0;
         while (k < deferred->event_count && deferred->events[k] != event)
            k++;
         assert(k < deferred->event_count);
         const bool uncovered = ref->has_uncovered_wait &&
                                deferred->last_update[k] != PANVK_EVENT_UPDATE_SET;
         const bool set_after = ref->set_after_wait ||
                                (uncovered && ref->update == PANVK_EVENT_UPDATE_SET);
         if (uncovered && !set_after)
            deferred->ready[k] = false;
         else
            deferred->ready[k] = true;
         if (ref->update != PANVK_EVENT_UPDATE_NONE)
            deferred->last_update[k] = ref->update;
      }
   }

   *out = deferred;
   return VK_SUCCESS;

fail:
   kbase_deferred_destroy(queue, deferred);
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static bool
kbase_deferred_ready(const struct kbase_deferred_submit *deferred)
{
   for (uint32_t i = 0; i < deferred->event_count; i++) {
      if (!deferred->ready[i])
         return false;
   }
   return true;
}

static void
kbase_event_apply(struct panvk_gpu_queue *queue, struct panvk_event *event,
                  bool set)
{
   struct kbase_event_state *state = kbase_event_state_find(queue, event);
   if (state)
      state->set_submitted = set;

   list_for_each_entry(struct kbase_deferred_submit, deferred,
                       &queue->kbase.event.deferred, link) {
      for (uint32_t i = 0; i < deferred->event_count; i++) {
         if (deferred->events[i] == event)
            deferred->ready[i] = set;
      }
   }
}

static void
kbase_submission_apply_events(struct panvk_gpu_queue *queue,
                              const struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < cmdbuf->state.event_count; j++) {
         const struct panvk_event_ref *ref = &cmdbuf->state.events[j];
         if (ref->update == PANVK_EVENT_UPDATE_SET)
            kbase_event_apply(queue, ref->event, true);
         else if (ref->update == PANVK_EVENT_UPDATE_RESET)
            kbase_event_apply(queue, ref->event, false);
      }
   }
}

static VkResult
kbase_release_deferred(struct panvk_gpu_queue *queue)
{
   while (!list_is_empty(&queue->kbase.event.deferred)) {
      struct kbase_deferred_submit *deferred =
         list_first_entry(&queue->kbase.event.deferred,
                          struct kbase_deferred_submit, link);
      if (!kbase_deferred_ready(deferred))
         break;

      list_del(&deferred->link);
      VkResult result =
         kbase_compute_submit_immediate(queue, &deferred->submit);
      if (result == VK_SUCCESS)
         kbase_submission_apply_events(queue, &deferred->submit);
      kbase_deferred_destroy(queue, deferred);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

static void
kbase_deferred_adopt(struct panvk_gpu_queue *queue,
                     struct kbase_deferred_submit *deferred,
                     struct vk_queue_submit *source)
{
   deferred->owns_sync = true;
   if (source->_signal_points) {
      struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
      for (uint32_t i = 0; i < source->signal_count; i++) {
         if (!source->_signal_points[i])
            continue;
         vk_sync_timeline_point_install(&dev->vk, source->_signal_points[i]);
         source->_signal_points[i] = NULL;
      }
   }
   source->wait_count = 0;
   list_addtail(&deferred->link, &queue->kbase.event.deferred);
}

static void
kbase_event_queue_cleanup(struct panvk_gpu_queue *queue)
{
   if (!queue->kbase.event.initialized)
      return;

   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   list_for_each_entry_safe(struct kbase_deferred_submit, deferred,
                            &queue->kbase.event.deferred, link) {
      list_del(&deferred->link);
      kbase_deferred_destroy(queue, deferred);
   }
   list_for_each_entry_safe(struct kbase_event_state, state,
                            &queue->kbase.event.states, link) {
      list_del(&state->link);
      panvk_per_arch(event_unref)(dev, state->event);
      free(state);
   }
   queue->kbase.event.initialized = false;
}

static VkResult
kbase_compute_submit(struct panvk_gpu_queue *queue,
                     struct vk_queue_submit *submit)
{
   kbase_event_queue_init(queue);
   VkResult result = kbase_submission_reserve_events(queue, submit);
   if (result != VK_SUCCESS)
      return result;

   bool has_waits = kbase_submission_has_waits(submit);
   bool defer = has_waits &&
                (!list_is_empty(&queue->kbase.event.deferred) ||
                 !kbase_submission_waits_ready(queue, submit));
   if (defer) {
      struct kbase_deferred_submit *deferred;
      result = kbase_deferred_create(queue, submit, &deferred);
      if (result != VK_SUCCESS)
         return result;
      kbase_deferred_adopt(queue, deferred, submit);
      return kbase_release_deferred(queue);
   }

   result = kbase_compute_submit_immediate(queue, submit);
   if (result != VK_SUCCESS)
      return result;
   kbase_submission_apply_events(queue, submit);
   return kbase_release_deferred(queue);
}

VkResult
panvk_per_arch(kbase_event_host_update)(struct panvk_device *dev,
                                        struct panvk_event *event, bool set)
{
   if (!dev->kbase.event_scheduler_initialized)
      return VK_SUCCESS;

   list_for_each_entry(struct panvk_gpu_queue, queue, &dev->kbase.event_queues,
                       kbase.event.device_link) {
      kbase_event_queue_init(queue);
      kbase_event_apply(queue, event, set);
      if (set) {
         VkResult result = kbase_release_deferred(queue);
         if (result != VK_SUCCESS)
            return result;
      }
   }
   return VK_SUCCESS;
}
#endif
