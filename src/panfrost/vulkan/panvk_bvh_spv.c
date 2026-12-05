/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * SPDX-License-Identifier: MIT
 *
 * Precompiled SPIR-V blobs for PanVK GPU compute BVH encode and copy shaders.
 */

#include <stddef.h>
#include <stdint.h>

#include "panvk_acceleration_structure.h"

#ifdef PANVK_HAS_RT

static const uint32_t panvk_bvh_encode_spv[] = {
#include "bvh/panvk_bvh_encode.spv.h"
};

static const uint32_t panvk_bvh_copy_spv[] = {
#include "bvh/panvk_bvh_copy.spv.h"
};

void
panvk_bvh_get_encode_spv(const uint32_t **code_out, size_t *size_out)
{
   *code_out = panvk_bvh_encode_spv;
   *size_out = sizeof(panvk_bvh_encode_spv);
}

void
panvk_bvh_get_copy_spv(const uint32_t **code_out, size_t *size_out)
{
   *code_out = panvk_bvh_copy_spv;
   *size_out = sizeof(panvk_bvh_copy_spv);
}

#endif /* PANVK_HAS_RT */
