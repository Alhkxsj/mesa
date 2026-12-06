/*
 * Copyright © 2026 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_PERF_KNOBS_H
#define PANVK_PERF_KNOBS_H

#include <stdint.h>

#include "util/macros.h"

/* Runtime kill-switches for PanVK performance optimizations.
 * Each knob defaults to enabled unless "<NAME>=0" is set in the environment.
 * Resolved once at instance init so hot paths only test a bitmask.
 */
enum panvk_perf_knob {
   /* Leave FS state clean across consecutive draws that do not run the FS. */
   PANVK_PERF_FS_IDLE_CLEAN = 1 << 0,
   /* CSF descriptor binds/pushes dirty only stages using changed sets. */
   PANVK_PERF_CSF_DESC_DIRTY = 1 << 1,
   /* CmdBindVertexBuffers2 dirties VB only when address/size/count changes. */
   PANVK_PERF_VB_DIRTY_CMP = 1 << 2,
   /* Descriptor pool free-set search starts at lowest possible word hint. */
   PANVK_PERF_DESC_POOL_HINT = 1 << 3,
   /* Skip CSF preload fragment-queue drain when loaded images were untouched. */
   PANVK_PERF_PRELOAD_BARRIER_TRACK = 1 << 4,
   /* Destination-ignoring logic ops keep forward pixel kill enabled. */
   PANVK_PERF_LOGICOP_FPK = 1 << 5,
   /* Device-wide command buffer CS/descriptor/TLS slab cache. */
   PANVK_PERF_CMD_SLAB_CACHE = 1 << 6,
   /* Skip vk_check_printf_status/u_printf drain when no shader uses printf. */
   PANVK_PERF_PRINTF_FAST_SKIP = 1 << 7,
   /* Promote small static Valhall CSF UBO loads into unused FAU slots. */
   PANVK_PERF_CSF_FAU_PUSH_UBO = 1 << 8,
   /* Batch multi-cmdbuf kbase CSF submits and move L2+LSC clean to submit end. */
   PANVK_PERF_KBASE_SUBMIT_BATCH = 1 << 9,
   /* Enable 5th-Gen Valhall (arch >= 12) Deferred Vertex Shading (DVS). */
   PANVK_PERF_KBASE_DVS = 1 << 10,
   /* Lazily compile auxiliary FS variants (DEPTH_BOUNDS / STATISTICS). */
   PANVK_PERF_FS_LAZY_VARIANTS = 1 << 11,
   /* Use U_INTERLEAVED + direct GPU copy for ASTC/ETC2 compressed images. */
   PANVK_PERF_COMPRESSED_U_TILED = 1 << 12,
};

extern uint32_t panvk_perf_knobs;

#define PANVK_PERF(knob) likely(panvk_perf_knobs & PANVK_PERF_##knob)

void panvk_perf_knobs_init(void);

#endif /* PANVK_PERF_KNOBS_H */
