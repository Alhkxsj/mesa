/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * Precompiled SPIR-V blobs for the PanVK GPU compute BC1–BC7 decoder.
 */

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#include "util/macros.h"
#include "panvk_bc_emu.h"

#ifdef PANVK_HAS_BC_EMU

static const uint32_t panvk_bc_decode_1d_spv[] = {
#include "panvk_bc_decode_1d_spv.h"
};

static const uint32_t panvk_bc_decode_2d_spv[] = {
#include "panvk_bc_decode_2d_spv.h"
};

static const uint32_t panvk_bc_decode_3d_spv[] = {
#include "panvk_bc_decode_3d_spv.h"
};

void
panvk_bc_decode_get_spv(VkImageType image_type, const uint32_t **code_out,
                        size_t *size_out)
{
   switch (image_type) {
   case VK_IMAGE_TYPE_1D:
      *code_out = panvk_bc_decode_1d_spv;
      *size_out = sizeof(panvk_bc_decode_1d_spv);
      break;
   case VK_IMAGE_TYPE_2D:
      *code_out = panvk_bc_decode_2d_spv;
      *size_out = sizeof(panvk_bc_decode_2d_spv);
      break;
   case VK_IMAGE_TYPE_3D:
      *code_out = panvk_bc_decode_3d_spv;
      *size_out = sizeof(panvk_bc_decode_3d_spv);
      break;
   default:
      UNREACHABLE("Invalid image type for BC decode");
   }
}

#endif /* PANVK_HAS_BC_EMU */
