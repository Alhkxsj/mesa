/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_ACCELERATION_STRUCTURE_H
#define PANVK_ACCELERATION_STRUCTURE_H

#include <stddef.h>
#include <stdint.h>

#include "panvk_macros.h"

struct panvk_device;

#ifdef PANVK_HAS_RT
void panvk_bvh_get_encode_init_spv(const uint32_t **code_out, size_t *size_out);
void panvk_bvh_get_encode_level_spv(const uint32_t **code_out, size_t *size_out);
void panvk_bvh_get_encode_finalize_spv(const uint32_t **code_out, size_t *size_out);
void panvk_bvh_get_update_spv(const uint32_t **code_out, size_t *size_out);
void panvk_bvh_get_copy_spv(const uint32_t **code_out, size_t *size_out);

#ifdef PAN_ARCH
#if PAN_ARCH >= 10
void panvk_per_arch(device_init_accel_struct_state)(struct panvk_device *dev);
#endif
#endif
#endif /* PANVK_HAS_RT */

#endif /* PANVK_ACCELERATION_STRUCTURE_H */
