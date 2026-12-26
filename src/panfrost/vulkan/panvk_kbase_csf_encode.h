/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_KBASE_CSF_ENCODE_H
#define PANVK_KBASE_CSF_ENCODE_H

#include <stdbool.h>
#include <stdint.h>

#include "panvk_kbase_timeline.h"

struct panvk_kbase_csf_stream {
   uint64_t address;
   uint32_t size;
};

struct panvk_kbase_csf_encode_info {
   uint32_t register_count;
   uint32_t unpreserved_count;
   uint32_t scoreboard_count;
   uint32_t ls_slot;
   uint32_t flush_slot;
   uint32_t deferred_slot;
   uint32_t iterator_slot;
   uint32_t iterator_mask;
   uint32_t context_register;
   uint32_t progress_seqno_base_reg;
   uint64_t deferred_progress[3];
   uint32_t resource_mask;
   uint64_t context_address;
   uint64_t heap_address;
   uint64_t stream_address;
   uint32_t stream_size;
   /* Optional batch of back-to-back streams called inside a single ring entry.
    * When stream_count > 0, streams[0..stream_count-1] overrides stream_address
    * / stream_size. */
   const struct panvk_kbase_csf_stream *streams;
   uint32_t stream_count;
   uint32_t flush_id;
   bool skip_pre_flush;
   /* Emit a single L2+LSC CLEAN (OTHER=NONE, keeping L2/LSC/Texture L1 warm)
    * after stream execution and completion waits, prior to timeline signals
    * and seqno publication. */
   bool post_clean;
   /* When post_clean is set (or timeline_signal_count > 0), omit Shader Core
    * LSC clean (emit L2=CLEAN, LSC=NONE, OTHER=NONE). Safe only for pure
    * tile-writeback FRAGMENT batches with no shader global stores, atomics,
    * or TLS spills. */
   bool post_clean_skip_lsc;
   /* When true (non-IO-coherent virtio Arena where timeline payload BOs are
    * GPU-cached in L2 instead of BASE_MEM_CSF_EVENT uncached/coherent),
    * clean+invalidate L2 after emitting timeline SYNC_ADD64 signals and before
    * signalling queue seqno so CPU readback never observes stale DRAM values. */
   bool post_clean_timeline_l2;
   uint64_t seqno_address;
   /* Waits that gate this stream's work: emitted before the call into the
    * gated stream so the CS blocks on them (the captured vendor ring wait). */
   const struct panvk_kbase_timeline_wait *timeline_waits;
   uint32_t timeline_wait_count;
   /* Waits that only gate the completion signal (per-subqueue seqno targets):
    * emitted after the gated stream has run. */
   const struct panvk_kbase_timeline_wait *completion_waits;
   uint32_t completion_wait_count;
   const struct panvk_kbase_timeline_signal *timeline_signals;
   uint32_t timeline_signal_count;
   /* Optional GPU writeback probe.  When probe_address is non-zero the stream
    * also performs a SYNC_ADD64 of probe_value at that address.  Used to make
    * the GPU prove it can reach a given address, in particular the aliased
    * ring window, which is not proven end to end yet.  Zero disables it and
    * leaves the production stream unchanged.
    */
   uint64_t probe_address;
   uint64_t probe_value;
};

typedef bool (*panvk_kbase_csf_encode_func)(
   const struct panvk_kbase_csf_encode_info *info,
   uint64_t *commands, uint32_t capacity_bytes, uint32_t *size_bytes);

bool panvk_v10_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *,
                               uint64_t *, uint32_t, uint32_t *);
bool panvk_v11_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *,
                               uint64_t *, uint32_t, uint32_t *);
bool panvk_v12_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *,
                               uint64_t *, uint32_t, uint32_t *);
bool panvk_v13_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *,
                               uint64_t *, uint32_t, uint32_t *);
bool panvk_v14_kbase_csf_encode(const struct panvk_kbase_csf_encode_info *,
                               uint64_t *, uint32_t, uint32_t *);

#endif
