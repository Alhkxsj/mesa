/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_KBASE_DVFS_H
#define PANVK_KBASE_DVFS_H

#include <stdint.h>

struct panvk_kbase_dvfs_state;

void panvk_kbase_configure_dvfs(const char *device_path);
struct panvk_kbase_dvfs_state *panvk_kbase_dvfs_create(const char *device_path,
                                                       uint32_t prod_id);
void panvk_kbase_dvfs_notify_active(struct panvk_kbase_dvfs_state *state);
void panvk_kbase_dvfs_notify_present(struct panvk_kbase_dvfs_state *state);
void panvk_kbase_dvfs_destroy(struct panvk_kbase_dvfs_state *state);

#endif
