/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * GPU Compute BC1–BC7 (S3TC / RGTC / BPTC) texture emulation helpers for PanVK.
 */

#ifndef PANVK_BC_EMU_H
#define PANVK_BC_EMU_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#include "vk_device.h"

#include "pan_props.h"
#include "panvk_image.h"
#include "panvk_physical_device.h"

#ifdef HAVE_PAN_KMOD_KBASE
#include "panvk_kbase_device.h"
#endif

/* Must stay in sync with BC_FMT_* constants in panvk_bc_decode.comp */
enum panvk_bc_decode_mode {
   PANVK_BC_DECODE_BC1 = 0,
   PANVK_BC_DECODE_BC2 = 1,
   PANVK_BC_DECODE_BC3 = 2,
   PANVK_BC_DECODE_BC4_UNORM = 3,
   PANVK_BC_DECODE_BC4_SNORM = 4,
   PANVK_BC_DECODE_BC5_UNORM = 5,
   PANVK_BC_DECODE_BC5_SNORM = 6,
   PANVK_BC_DECODE_BC6H_UFLOAT = 7,
   PANVK_BC_DECODE_BC6H_SFLOAT = 8,
   PANVK_BC_DECODE_BC7 = 9,
};

static inline bool
panvk_format_is_bc(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK:
   case VK_FORMAT_BC4_UNORM_BLOCK:
   case VK_FORMAT_BC4_SNORM_BLOCK:
   case VK_FORMAT_BC5_UNORM_BLOCK:
   case VK_FORMAT_BC5_SNORM_BLOCK:
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
   case VK_FORMAT_BC7_UNORM_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      return true;
   default:
      return false;
   }
}

static inline bool
panvk_pipe_format_is_bc(enum pipe_format pfmt)
{
   switch (pfmt) {
   case PIPE_FORMAT_DXT1_RGB:
   case PIPE_FORMAT_DXT1_RGBA:
   case PIPE_FORMAT_DXT1_SRGB:
   case PIPE_FORMAT_DXT1_SRGBA:
   case PIPE_FORMAT_DXT3_RGBA:
   case PIPE_FORMAT_DXT3_SRGBA:
   case PIPE_FORMAT_DXT5_RGBA:
   case PIPE_FORMAT_DXT5_SRGBA:
   case PIPE_FORMAT_RGTC1_UNORM:
   case PIPE_FORMAT_RGTC1_SNORM:
   case PIPE_FORMAT_RGTC2_UNORM:
   case PIPE_FORMAT_RGTC2_SNORM:
   case PIPE_FORMAT_BPTC_RGB_UFLOAT:
   case PIPE_FORMAT_BPTC_RGB_FLOAT:
   case PIPE_FORMAT_BPTC_RGBA_UNORM:
   case PIPE_FORMAT_BPTC_SRGBA:
      return true;
   default:
      return false;
   }
}

/* Sampled view format on Plane 1 (decoded uncompressed backing plane). */
static inline VkFormat
panvk_bc_emulation_format(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC7_UNORM_BLOCK:
      return VK_FORMAT_R8G8B8A8_UNORM;
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      return VK_FORMAT_R8G8B8A8_SRGB;
   case VK_FORMAT_BC4_UNORM_BLOCK:
      return VK_FORMAT_R16_UNORM;
   case VK_FORMAT_BC4_SNORM_BLOCK:
      return VK_FORMAT_R16_SNORM;
   case VK_FORMAT_BC5_UNORM_BLOCK:
      return VK_FORMAT_R16G16_UNORM;
   case VK_FORMAT_BC5_SNORM_BLOCK:
      return VK_FORMAT_R16G16_SNORM;
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
   default:
      return VK_FORMAT_UNDEFINED;
   }
}

/* Integer view format used to fetch raw compressed blocks from Plane 0. */
static inline VkFormat
panvk_bc_load_format(VkFormat format)
{
   return vk_format_get_blocksize(format) == 16 ? VK_FORMAT_R32G32B32A32_UINT
                                                : VK_FORMAT_R32G32_UINT;
}

/* Integer storage format used to store bit-exact decoded texels to Plane 1. */
static inline VkFormat
panvk_bc_store_format(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK:
   case VK_FORMAT_BC7_UNORM_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      return VK_FORMAT_R8G8B8A8_UINT;
   case VK_FORMAT_BC4_UNORM_BLOCK:
   case VK_FORMAT_BC4_SNORM_BLOCK:
      return VK_FORMAT_R16_UINT;
   case VK_FORMAT_BC5_UNORM_BLOCK:
   case VK_FORMAT_BC5_SNORM_BLOCK:
      return VK_FORMAT_R16G16_UINT;
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return VK_FORMAT_R16G16B16A16_UINT;
   default:
      return VK_FORMAT_UNDEFINED;
   }
}

static inline bool
panvk_bc_needs_rgb1_swizzle(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return true;
   default:
      return false;
   }
}

static inline enum panvk_bc_decode_mode
panvk_bc_decode_mode_from_format(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      return PANVK_BC_DECODE_BC1;
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
      return PANVK_BC_DECODE_BC2;
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK:
      return PANVK_BC_DECODE_BC3;
   case VK_FORMAT_BC4_UNORM_BLOCK:
      return PANVK_BC_DECODE_BC4_UNORM;
   case VK_FORMAT_BC4_SNORM_BLOCK:
      return PANVK_BC_DECODE_BC4_SNORM;
   case VK_FORMAT_BC5_UNORM_BLOCK:
      return PANVK_BC_DECODE_BC5_UNORM;
   case VK_FORMAT_BC5_SNORM_BLOCK:
      return PANVK_BC_DECODE_BC5_SNORM;
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
      return PANVK_BC_DECODE_BC6H_UFLOAT;
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return PANVK_BC_DECODE_BC6H_SFLOAT;
   case VK_FORMAT_BC7_UNORM_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      return PANVK_BC_DECODE_BC7;
   default:
      UNREACHABLE("Invalid BC format");
   }
}

static inline bool
panvk_physical_device_has_hw_bc(const struct panvk_physical_device *pdev)
{
   const uint32_t required =
      BITFIELD_BIT(MALI_BC1_UNORM) | BITFIELD_BIT(MALI_BC2_UNORM) |
      BITFIELD_BIT(MALI_BC3_UNORM) | BITFIELD_BIT(MALI_BC4_UNORM) |
      BITFIELD_BIT(MALI_BC4_SNORM) | BITFIELD_BIT(MALI_BC5_UNORM) |
      BITFIELD_BIT(MALI_BC5_SNORM) | BITFIELD_BIT(MALI_BC6H_SF16) |
      BITFIELD_BIT(MALI_BC6H_UF16) | BITFIELD_BIT(MALI_BC7_UNORM);
   uint32_t supported = pan_query_compressed_formats(&pdev->kmod.dev->props);
   return (supported & required) == required;
}

static inline bool
panvk_physical_device_emulates_bc(const struct panvk_physical_device *pdev)
{
#ifndef PANVK_HAS_BC_EMU
   return false;
#else
   if (!pdev || !pdev->kmod.dev)
      return false;

   if (pan_arch(pdev->kmod.dev->props.gpu_id) < 10)
      return false;

   if (panvk_physical_device_has_hw_bc(pdev))
      return false;

   static int env_cached = -1;
   int env_val = p_atomic_read_relaxed(&env_cached);
   if (unlikely(env_val < 0)) {
      const char *env = getenv("PANVK_EMULATE_BC");
      env_val = (env && !strcmp(env, "0")) ? 0 : 1;
      p_atomic_set(&env_cached, env_val);
   }
   if (!env_val)
      return false;

#ifdef HAVE_PAN_KMOD_KBASE
   if (panvk_physical_device_uses_kbase(pdev) &&
       !panvk_kbase_bc_emu_enabled())
      return false;
#endif

   return true;
#endif
}

static inline bool
panvk_image_is_emulated_bc(const struct panvk_image *image)
{
   if (!panvk_format_is_bc(image->vk.format))
      return false;

   const struct panvk_physical_device *pdev =
      to_panvk_physical_device(image->vk.base.device->physical);
   return panvk_physical_device_emulates_bc(pdev);
}

#ifdef PANVK_HAS_BC_EMU
void panvk_bc_decode_get_spv(VkImageType image_type, const uint32_t **code_out,
                             size_t *size_out);
#endif

#endif /* PANVK_BC_EMU_H */
