/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * Wire protocol between libvulkan_panfrost (client) and panvk-kbase-powerd
 * (the single MTK GPU/DDR power arbiter).
 *
 * Design: one SOCK_SEQPACKET connection == one power vote. The kernel closes
 * the connection on any client death (exit, SIGKILL, OOM, crash), so votes can
 * never leak. Clients only report demand signals; all policy and every write
 * to global GED / DCS / DVFSRC state lives in the arbiter.
 */

#ifndef PANVK_KBASE_POWER_PROTO_H
#define PANVK_KBASE_POWER_PROTO_H

#include <stdint.h>

/* Linux abstract-namespace socket name (leading NUL is added by users). The
 * kernel releases abstract names when the owner dies: no stale socket files,
 * and bind() doubles as a single-instance lock. */
#define PANVK_POWER_SOCKET_NAME "panvk-kbase-powerd"

#define PANVK_POWER_MAGIC   0x50574b50u /* "PKWP" */
#define PANVK_POWER_VERSION 3u

enum panvk_power_profile {
   PANVK_POWER_PROFILE_AUTO = 0,     /* continuous adaptive full OPP range */
   PANVK_POWER_PROFILE_BALANCED = 1, /* continuous adaptive, Energy-Model knee cap */
   PANVK_POWER_PROFILE_MAX = 2,      /* lock peak OPP + max DDR while active */
   PANVK_POWER_PROFILE_DESKTOP = 3,
};

enum panvk_power_flags {
   PANVK_POWER_FLAG_DDR = 1u << 0, /* client allows DDR (DVFSRC) votes */
};

/* Sent by the client on connect and then periodically while active. Counters
 * are cumulative so a lost/merged sample never corrupts the arbiter's deltas.
 */
struct panvk_power_sample {
   uint32_t magic;
   uint16_t version;
   uint16_t size;
   uint32_t pid;
   uint32_t profile;          /* enum panvk_power_profile */
   uint32_t flags;            /* enum panvk_power_flags */
   uint32_t pad;
   uint64_t submits;          /* cumulative queue submits */
   uint64_t presents;         /* cumulative vkQueuePresentKHR */
   uint64_t frame_us_ema;     /* present-to-present EMA, 0 if unknown */
   uint64_t idle_us;          /* time since the last submit */
   /* v2: client-measured hardware CSF busy accounting (panthor_devfreq style) */
   uint64_t gpu_busy_us;      /* cumulative on-chip GPU busy microseconds */
   uint64_t gpu_wall_us;      /* cumulative sampled wall microseconds */
};

#endif
