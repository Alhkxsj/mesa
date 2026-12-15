/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "panvk_bc_emu.h"
#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_meta.h"
#include "panvk_entrypoints.h"
#include "panvk_meta.h"
#include "panvk_tracepoints.h"
#if PAN_ARCH >= 10
#include "csf/panvk_instr.h"
#include "nir_builder.h"
#include "vk_internal_exts.h"
#endif

#include "panvk_cmd_precomp.h"
#include "libpan.h"
#include "libpan_copy.h"
#include "libpan_dgc.h"

static bool
copy_to_image_use_gfx_pipeline(struct panvk_image *dst_img)
{
   /* Don't force gfx-based copies if the format is bigger than 32-bit. */
   if (PANVK_DEBUG(COPY_GFX) &&
       vk_format_get_blocksize(dst_img->vk.format) <= 4)
      return true;

   /* Writes to AFBC images must go through the graphics pipeline. */
   if (drm_is_afbc(dst_img->vk.drm_format_mod))
      return true;

   return false;
}

#if PAN_ARCH >= 10
/* Compute copies bypass framebuffer CRC tracking, so writes touching the
 * mip-0 CRC region must invalidate its state explicitly.
 */
static bool
copy_buffer_to_image_touches_crc(const struct panvk_image *dst_img,
                                 const VkCopyDeviceMemoryImageInfoKHR *info)
{
   if (!panvk_image_plane_crc_header_addr(dst_img))
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageSubresourceLayers *dst = &info->pRegions[i].imageSubresource;

      if (dst->mipLevel == 0 &&
          panvk_plane_index(dst_img, dst->aspectMask) == 0)
         return true;
   }

   return false;
}

static bool
copy_image_touches_crc(const struct panvk_image *dst_img,
                       const VkCopyImageInfo2 *info)
{
   if (!panvk_image_plane_crc_header_addr(dst_img))
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageSubresourceLayers *dst = &info->pRegions[i].dstSubresource;

      if (dst->mipLevel == 0 &&
          panvk_plane_index(dst_img, dst->aspectMask) == 0)
         return true;
   }

   return false;
}

/* Direct GPU compute copy for compressed U_INTERLEAVED (4x4 block tiled)
 * ASTC/ETC2 images without needing BLOCK_TEXEL_VIEW_COMPATIBLE / 64K tiles. */
struct panvk_u_tiled_copy_layout_key {
   enum panvk_meta_object_key_type type;
};

struct panvk_u_tiled_copy_pipeline_key {
   enum panvk_meta_object_key_type type;
   uint8_t src_shift; /* 0 = linear, 2 = 4x4 compressed U-tiled, 4 = 16x16 U-tiled */
   uint8_t dst_shift;
   uint8_t blk_sz;    /* 8 or 16 bytes per element/block */
   uint8_t _pad;
};

struct panvk_u_tiled_copy_params {
   uint64_t src_addr;
   uint64_t dst_addr;
   uint64_t src_surf_stride;
   uint64_t dst_surf_stride;
   uint32_t src_row_stride;
   uint32_t dst_row_stride;
   uint32_t src_off_x;
   uint32_t src_off_y;
   uint32_t dst_off_x;
   uint32_t dst_off_y;
   uint32_t extent_x;
   uint32_t extent_y;
   uint32_t extent_z;
   uint32_t _pad;
};

static bool
is_u_tiled_compressed_image(const struct panvk_image *img)
{
   if (!vk_format_is_compressed(img->vk.format) ||
       panvk_image_is_emulated_bc(img) ||
       img->vk.drm_format_mod != DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED)
      return false;

   unsigned blk_sz = vk_format_get_blocksize(img->vk.format);
   return blk_sz == 8 || blk_sz == 16;
}

static int
image_copy_tile_shift(const struct panvk_image *img)
{
   if (img->vk.drm_format_mod == DRM_FORMAT_MOD_LINEAR)
      return 0;
   if (img->vk.drm_format_mod == DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED)
      return vk_format_is_compressed(img->vk.format) ? 2 : 4;
   return -1;
}

static nir_def *
emit_u_tiled_elem_addr(nir_builder *b, nir_def *base_addr, nir_def *row_stride,
                       nir_def *surf_stride, nir_def *ex, nir_def *ey,
                       nir_def *z, uint8_t tile_shift, uint8_t blk_sz)
{
   nir_def *slice_addr =
      nir_iadd(b, base_addr, nir_imul(b, nir_u2u64(b, z), surf_stride));
   nir_def *off;

   if (tile_shift == 0) {
      nir_def *row_off = nir_imul(b, nir_u2u64(b, ey), nir_u2u64(b, row_stride));
      nir_def *col_off = nir_imul_imm(b, nir_u2u64(b, ex), blk_sz);
      off = nir_iadd(b, row_off, col_off);
   } else if (tile_shift == 2) {
      nir_def *tx = nir_ushr_imm(b, ex, 2);
      nir_def *ty = nir_ushr_imm(b, ey, 2);
      nir_def *lx = nir_iand_imm(b, ex, 3);
      nir_def *ly = nir_iand_imm(b, ey, 3);
      nir_def *dup_y =
         nir_ior(b, nir_imul_imm(b, nir_iand_imm(b, ly, 2), 6),
                 nir_imul_imm(b, nir_iand_imm(b, ly, 1), 3));
      nir_def *spc_x =
         nir_ior(b, nir_ishl_imm(b, nir_iand_imm(b, lx, 2), 1),
                 nir_iand_imm(b, lx, 1));
      nir_def *idx = nir_ixor(b, dup_y, spc_x);
      nir_def *elem = nir_ior(b, nir_ishl_imm(b, tx, 4), idx);
      off = nir_iadd(b, nir_imul(b, nir_u2u64(b, ty), nir_u2u64(b, row_stride)),
                     nir_imul_imm(b, nir_u2u64(b, elem), blk_sz));
   } else {
      assert(tile_shift == 4);
      nir_def *tx = nir_ushr_imm(b, ex, 4);
      nir_def *ty = nir_ushr_imm(b, ey, 4);
      nir_def *lx = nir_iand_imm(b, ex, 15);
      nir_def *ly = nir_iand_imm(b, ey, 15);
      nir_def *sy = nir_iand_imm(b, nir_ior(b, ly, nir_ishl_imm(b, ly, 2)), 0x33);
      sy = nir_iand_imm(b, nir_ior(b, sy, nir_ishl_imm(b, sy, 1)), 0x55);
      nir_def *dup_y = nir_imul_imm(b, sy, 3);
      nir_def *sx = nir_iand_imm(b, nir_ior(b, lx, nir_ishl_imm(b, lx, 2)), 0x33);
      nir_def *spc_x =
         nir_iand_imm(b, nir_ior(b, sx, nir_ishl_imm(b, sx, 1)), 0x55);
      nir_def *idx = nir_ixor(b, dup_y, spc_x);
      nir_def *elem = nir_ior(b, nir_ishl_imm(b, tx, 8), idx);
      off = nir_iadd(b, nir_imul(b, nir_u2u64(b, ty), nir_u2u64(b, row_stride)),
                     nir_imul_imm(b, nir_u2u64(b, elem), blk_sz));
   }

   return nir_iadd(b, slice_addr, off);
}

static nir_shader *
build_u_tiled_copy_nir(const struct panvk_u_tiled_copy_pipeline_key *key)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE,
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, false),
      "panvk_u_tiled_copy_%u_%u_%uB", key->src_shift, key->dst_shift,
      key->blk_sz);

   b.shader->info.workgroup_size[0] = 8;
   b.shader->info.workgroup_size[1] = 8;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *gx = nir_channel(&b, gid, 0);
   nir_def *gy = nir_channel(&b, gid, 1);
   nir_def *gz = nir_channel(&b, gid, 2);

   nir_def *ext = nir_load_push_constant(
      &b, 3, 32, nir_imm_int(&b, 0),
      .base = offsetof(struct panvk_u_tiled_copy_params, extent_x),
      .range = 12);
   nir_def *in_bounds = nir_iand(
      &b,
      nir_iand(&b, nir_ult(&b, gx, nir_channel(&b, ext, 0)),
               nir_ult(&b, gy, nir_channel(&b, ext, 1))),
      nir_ult(&b, gz, nir_channel(&b, ext, 2)));

   nir_push_if(&b, in_bounds);
   {
      nir_def *addrs = nir_load_push_constant(
         &b, 4, 64, nir_imm_int(&b, 0),
         .base = offsetof(struct panvk_u_tiled_copy_params, src_addr),
         .range = 32);
      nir_def *src_addr = nir_channel(&b, addrs, 0);
      nir_def *dst_addr = nir_channel(&b, addrs, 1);
      nir_def *src_surf_stride = nir_channel(&b, addrs, 2);
      nir_def *dst_surf_stride = nir_channel(&b, addrs, 3);

      nir_def *strides = nir_load_push_constant(
         &b, 2, 32, nir_imm_int(&b, 0),
         .base = offsetof(struct panvk_u_tiled_copy_params, src_row_stride),
         .range = 8);
      nir_def *src_row_stride = nir_channel(&b, strides, 0);
      nir_def *dst_row_stride = nir_channel(&b, strides, 1);

      nir_def *offs = nir_load_push_constant(
         &b, 4, 32, nir_imm_int(&b, 0),
         .base = offsetof(struct panvk_u_tiled_copy_params, src_off_x),
         .range = 16);
      nir_def *src_x = nir_iadd(&b, gx, nir_channel(&b, offs, 0));
      nir_def *src_y = nir_iadd(&b, gy, nir_channel(&b, offs, 1));
      nir_def *dst_x = nir_iadd(&b, gx, nir_channel(&b, offs, 2));
      nir_def *dst_y = nir_iadd(&b, gy, nir_channel(&b, offs, 3));

      nir_def *src_ptr = emit_u_tiled_elem_addr(
         &b, src_addr, src_row_stride, src_surf_stride, src_x, src_y, gz,
         key->src_shift, key->blk_sz);
      nir_def *dst_ptr = emit_u_tiled_elem_addr(
         &b, dst_addr, dst_row_stride, dst_surf_stride, dst_x, dst_y, gz,
         key->dst_shift, key->blk_sz);

      unsigned comps = key->blk_sz / 4;
      nir_def *val = nir_load_global(&b, comps, 32, src_ptr, .align_mul = 4);
      nir_store_global(&b, val, dst_ptr, .align_mul = 4);
   }
   nir_pop_if(&b, NULL);

   return b.shader;
}

static VkResult
get_u_tiled_copy_pipeline(struct panvk_device *dev, uint8_t src_shift,
                          uint8_t dst_shift, uint8_t blk_sz,
                          VkPipelineLayout *layout_out,
                          VkPipeline *pipeline_out)
{
   const struct panvk_u_tiled_copy_layout_key lkey = {
      .type = PANVK_META_OBJECT_KEY_COMPRESSED_COPY_LAYOUT,
   };
   const VkPushConstantRange push_range = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(struct panvk_u_tiled_copy_params),
   };
   VkResult res = vk_meta_get_pipeline_layout(
      &dev->vk, &dev->meta, NULL, &push_range, &lkey, sizeof(lkey), layout_out);
   if (res != VK_SUCCESS)
      return res;

   const struct panvk_u_tiled_copy_pipeline_key pkey = {
      .type = PANVK_META_OBJECT_KEY_COMPRESSED_COPY_PIPELINE,
      .src_shift = src_shift,
      .dst_shift = dst_shift,
      .blk_sz = blk_sz,
   };
   VkPipeline pipe = vk_meta_lookup_pipeline(&dev->meta, &pkey, sizeof(pkey));
   if (pipe != VK_NULL_HANDLE) {
      *pipeline_out = pipe;
      return VK_SUCCESS;
   }

   const VkPipelineShaderStageNirCreateInfoMESA cs_nir_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
      .nir = build_u_tiled_copy_nir(&pkey),
   };
   const VkComputePipelineCreateInfo pinfo = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &cs_nir_info,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .pName = "main",
      },
      .layout = *layout_out,
   };
   res = vk_meta_create_compute_pipeline(&dev->vk, &dev->meta, &pinfo, &pkey,
                                         sizeof(pkey), pipeline_out);
   ralloc_free(cs_nir_info.nir);
   return res;
}

static void
dispatch_u_tiled_copy(struct panvk_cmd_buffer *cmdbuf, uint8_t src_shift,
                      uint8_t dst_shift, uint8_t blk_sz,
                      const struct panvk_u_tiled_copy_params *params)
{
   if (params->extent_x == 0 || params->extent_y == 0 || params->extent_z == 0)
      return;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct vk_device_dispatch_table *disp = &dev->vk.dispatch_table;
   VkCommandBuffer _cmd = panvk_cmd_buffer_to_handle(cmdbuf);

   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkResult res = get_u_tiled_copy_pipeline(dev, src_shift, dst_shift, blk_sz,
                                            &layout, &pipeline);
   if (res != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, res);
      return;
   }

   disp->CmdBindPipeline(_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   disp->CmdPushConstants(_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                          sizeof(*params), params);
   disp->CmdDispatch(_cmd, DIV_ROUND_UP(params->extent_x, 8),
                     DIV_ROUND_UP(params->extent_y, 8), params->extent_z);
}

static void
get_image_slice_copy_desc(const struct panvk_image *img,
                          const VkImageSubresourceLayers *subres,
                          uint32_t z_elem_off, uint64_t *addr_out,
                          uint32_t *row_stride_out, uint64_t *surf_stride_out)
{
   const struct pan_image_plane *plane = &img->planes[0].plane;
   const struct pan_image_layout *layout = &plane->layout;
   const struct pan_image_slice_layout *slayout =
      &layout->slices[subres->mipLevel];

   *row_stride_out = slayout->tiled_or_linear.row_stride_B;
   if (img->vk.image_type == VK_IMAGE_TYPE_3D) {
      *surf_stride_out = slayout->tiled_or_linear.surface_stride_B;
      *addr_out = plane->base + slayout->offset_B +
                  (uint64_t)z_elem_off * (*surf_stride_out);
   } else {
      *surf_stride_out = layout->array_stride_B;
      *addr_out = plane->base + slayout->offset_B +
                  (uint64_t)subres->baseArrayLayer * (*surf_stride_out);
   }
}

static void
copy_u_tiled_compressed_mem_image(struct panvk_cmd_buffer *cmdbuf,
                                  const VkCopyDeviceMemoryImageInfoKHR *info,
                                  bool mem_to_image)
{
   VK_FROM_HANDLE(panvk_image, img, info->image);
   const enum pipe_format pfmt = vk_format_to_pipe_format(img->vk.format);
   const uint32_t blk_w = util_format_get_blockwidth(pfmt);
   const uint32_t blk_h = util_format_get_blockheight(pfmt);
   const uint32_t blk_d = util_format_get_blockdepth(pfmt);
   const uint8_t blk_sz = (uint8_t)util_format_get_blocksize(pfmt);
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;

   struct panvk_cmd_meta_compute_save_ctx save = {0};
   panvk_per_arch(meta_compute_start)(cmdbuf, &save);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkDeviceMemoryImageCopyKHR *r = &info->pRegions[i];
      VkOffset3D off = vk_image_sanitize_offset(&img->vk, r->imageOffset);
      VkExtent3D ext = vk_image_sanitize_extent(&img->vk, r->imageExtent);

      const uint32_t ext_x = DIV_ROUND_UP(ext.width, blk_w);
      const uint32_t ext_y = DIV_ROUND_UP(ext.height, blk_h);
      const uint32_t ext_z =
         is_3d ? DIV_ROUND_UP(ext.depth, blk_d)
               : vk_image_subresource_layer_count(&img->vk, &r->imageSubresource);
      const uint32_t img_off_x = (uint32_t)off.x / blk_w;
      const uint32_t img_off_y = (uint32_t)off.y / blk_h;
      const uint32_t img_off_z = is_3d ? ((uint32_t)off.z / blk_d) : 0u;

      const uint32_t row_el =
         r->addressRowLength ? DIV_ROUND_UP(r->addressRowLength, blk_w) : ext_x;
      const uint32_t img_h_el =
         r->addressImageHeight ? DIV_ROUND_UP(r->addressImageHeight, blk_h) : ext_y;
      const uint32_t buf_row_stride = row_el * blk_sz;
      const uint64_t buf_surf_stride = (uint64_t)img_h_el * buf_row_stride;

      uint64_t img_addr = 0, img_surf_stride = 0;
      uint32_t img_row_stride = 0;
      get_image_slice_copy_desc(img, &r->imageSubresource, img_off_z, &img_addr,
                                &img_row_stride, &img_surf_stride);

      struct panvk_u_tiled_copy_params params = {
         .extent_x = ext_x,
         .extent_y = ext_y,
         .extent_z = ext_z,
      };
      if (mem_to_image) {
         params.src_addr = r->addressRange.address;
         params.src_row_stride = buf_row_stride;
         params.src_surf_stride = buf_surf_stride;
         params.dst_addr = img_addr;
         params.dst_row_stride = img_row_stride;
         params.dst_surf_stride = img_surf_stride;
         params.dst_off_x = img_off_x;
         params.dst_off_y = img_off_y;
         dispatch_u_tiled_copy(cmdbuf, 0, 2, blk_sz, &params);
      } else {
         params.src_addr = img_addr;
         params.src_row_stride = img_row_stride;
         params.src_surf_stride = img_surf_stride;
         params.src_off_x = img_off_x;
         params.src_off_y = img_off_y;
         params.dst_addr = r->addressRange.address;
         params.dst_row_stride = buf_row_stride;
         params.dst_surf_stride = buf_surf_stride;
         dispatch_u_tiled_copy(cmdbuf, 2, 0, blk_sz, &params);
      }
   }

   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

static void
copy_u_tiled_compressed_image_to_image(struct panvk_cmd_buffer *cmdbuf,
                                       const VkCopyImageInfo2 *info)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VkCommandBuffer _cmd = panvk_cmd_buffer_to_handle(cmdbuf);
   VK_FROM_HANDLE(panvk_image, src_img, info->srcImage);
   VK_FROM_HANDLE(panvk_image, dst_img, info->dstImage);

   const enum pipe_format src_pfmt = vk_format_to_pipe_format(src_img->vk.format);
   const enum pipe_format dst_pfmt = vk_format_to_pipe_format(dst_img->vk.format);
   const uint32_t src_blk_w = util_format_get_blockwidth(src_pfmt);
   const uint32_t src_blk_h = util_format_get_blockheight(src_pfmt);
   const uint32_t src_blk_d = util_format_get_blockdepth(src_pfmt);
   const uint32_t dst_blk_w = util_format_get_blockwidth(dst_pfmt);
   const uint32_t dst_blk_h = util_format_get_blockheight(dst_pfmt);
   const uint32_t dst_blk_d = util_format_get_blockdepth(dst_pfmt);
   const uint8_t blk_sz = (uint8_t)util_format_get_blocksize(src_pfmt);
   assert(blk_sz == util_format_get_blocksize(dst_pfmt));

   const int src_shift = image_copy_tile_shift(src_img);
   const int dst_shift = image_copy_tile_shift(dst_img);
   const bool src_is_3d = src_img->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dst_is_3d = dst_img->vk.image_type == VK_IMAGE_TYPE_3D;

   if (src_shift >= 0 && dst_shift >= 0) {
      struct panvk_cmd_meta_compute_save_ctx save = {0};
      panvk_per_arch(meta_compute_start)(cmdbuf, &save);
      if (copy_image_touches_crc(dst_img, info)) {
         struct cs_builder *b =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
         panvk_per_arch(cmd_invalidate_crc)(
            b, panvk_image_plane_crc_header_addr(dst_img));
      }

      for (uint32_t i = 0; i < info->regionCount; i++) {
         const VkImageCopy2 *r = &info->pRegions[i];
         VkOffset3D src_off = vk_image_sanitize_offset(&src_img->vk, r->srcOffset);
         VkOffset3D dst_off = vk_image_sanitize_offset(&dst_img->vk, r->dstOffset);
         VkExtent3D ext = vk_image_sanitize_extent(&src_img->vk, r->extent);

         const uint32_t ext_x = DIV_ROUND_UP(ext.width, src_blk_w);
         const uint32_t ext_y = DIV_ROUND_UP(ext.height, src_blk_h);
         const uint32_t ext_z =
            src_is_3d ? DIV_ROUND_UP(ext.depth, src_blk_d)
                      : vk_image_subresource_layer_count(&src_img->vk,
                                                         &r->srcSubresource);

         uint64_t src_addr = 0, src_surf_stride = 0;
         uint32_t src_row_stride = 0;
         get_image_slice_copy_desc(src_img, &r->srcSubresource,
                                   src_is_3d ? ((uint32_t)src_off.z / src_blk_d) : 0u,
                                   &src_addr, &src_row_stride, &src_surf_stride);

         uint64_t dst_addr = 0, dst_surf_stride = 0;
         uint32_t dst_row_stride = 0;
         get_image_slice_copy_desc(dst_img, &r->dstSubresource,
                                   dst_is_3d ? ((uint32_t)dst_off.z / dst_blk_d) : 0u,
                                   &dst_addr, &dst_row_stride, &dst_surf_stride);

         struct panvk_u_tiled_copy_params params = {
            .src_addr = src_addr,
            .dst_addr = dst_addr,
            .src_surf_stride = src_surf_stride,
            .dst_surf_stride = dst_surf_stride,
            .src_row_stride = src_row_stride,
            .dst_row_stride = dst_row_stride,
            .src_off_x = (uint32_t)src_off.x / src_blk_w,
            .src_off_y = (uint32_t)src_off.y / src_blk_h,
            .dst_off_x = (uint32_t)dst_off.x / dst_blk_w,
            .dst_off_y = (uint32_t)dst_off.y / dst_blk_h,
            .extent_x = ext_x,
            .extent_y = ext_y,
            .extent_z = ext_z,
         };
         dispatch_u_tiled_copy(cmdbuf, (uint8_t)src_shift, (uint8_t)dst_shift,
                               blk_sz, &params);
      }

      panvk_per_arch(meta_compute_end)(cmdbuf, &save);
      return;
   }

   /* Rare cross-modifier copy (e.g. AFBC / INTERLEAVED_64K <-> compressed
    * U_INTERLEAVED): stage each region through linear cmdbuf scratch memory. */
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageCopy2 *r = &info->pRegions[i];
      VkExtent3D src_ext = vk_image_sanitize_extent(&src_img->vk, r->extent);
      const uint32_t ext_x = DIV_ROUND_UP(src_ext.width, src_blk_w);
      const uint32_t ext_y = DIV_ROUND_UP(src_ext.height, src_blk_h);
      const uint32_t ext_z =
         src_is_3d ? DIV_ROUND_UP(src_ext.depth, src_blk_d)
                   : vk_image_subresource_layer_count(&src_img->vk,
                                                      &r->srcSubresource);
      const uint64_t scratch_sz =
         (uint64_t)ext_x * ext_y * ext_z * blk_sz;
      if (!scratch_sz)
         continue;

      struct pan_ptr scratch =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, scratch_sz, 64);
      if (!scratch.gpu) {
         vk_command_buffer_set_error(&cmdbuf->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }

      const VkDeviceMemoryImageCopyKHR src_mem_region = {
         .sType = VK_STRUCTURE_TYPE_DEVICE_MEMORY_IMAGE_COPY_KHR,
         .addressRange = { .address = scratch.gpu, .size = scratch_sz },
         .imageSubresource = r->srcSubresource,
         .imageLayout = info->srcImageLayout,
         .imageOffset = r->srcOffset,
         .imageExtent = src_ext,
      };
      const VkCopyDeviceMemoryImageInfoKHR src_mem_info = {
         .sType = VK_STRUCTURE_TYPE_COPY_DEVICE_MEMORY_IMAGE_INFO_KHR,
         .image = info->srcImage,
         .regionCount = 1,
         .pRegions = &src_mem_region,
      };
      panvk_per_arch(CmdCopyImageToMemoryKHR)(_cmd, &src_mem_info);

      const VkMemoryBarrier2 mem_barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_COPY_BIT,
         .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT |
                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_COPY_BIT,
         .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT |
                          VK_ACCESS_2_TRANSFER_READ_BIT,
      };
      const VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mem_barrier,
      };
      panvk_per_arch(CmdPipelineBarrier2)(_cmd, &dep);

      const VkExtent3D dst_ext = {
         .width = MIN2(ext_x * dst_blk_w,
                       u_minify(dst_img->vk.extent.width,
                                r->dstSubresource.mipLevel) -
                          (uint32_t)r->dstOffset.x),
         .height = MIN2(ext_y * dst_blk_h,
                        u_minify(dst_img->vk.extent.height,
                                 r->dstSubresource.mipLevel) -
                           (uint32_t)r->dstOffset.y),
         .depth = dst_is_3d
                     ? MIN2(ext_z * dst_blk_d,
                            u_minify(dst_img->vk.extent.depth,
                                     r->dstSubresource.mipLevel) -
                               (uint32_t)r->dstOffset.z)
                     : 1u,
      };
      const VkDeviceMemoryImageCopyKHR dst_mem_region = {
         .sType = VK_STRUCTURE_TYPE_DEVICE_MEMORY_IMAGE_COPY_KHR,
         .addressRange = { .address = scratch.gpu, .size = scratch_sz },
         .imageSubresource = r->dstSubresource,
         .imageLayout = info->dstImageLayout,
         .imageOffset = r->dstOffset,
         .imageExtent = dst_ext,
      };
      const VkCopyDeviceMemoryImageInfoKHR dst_mem_info = {
         .sType = VK_STRUCTURE_TYPE_COPY_DEVICE_MEMORY_IMAGE_INFO_KHR,
         .image = info->dstImage,
         .regionCount = 1,
         .pRegions = &dst_mem_region,
      };
      panvk_per_arch(CmdCopyMemoryToImageKHR)(_cmd, &dst_mem_info);
      (void)dev;
   }
}
#endif /* PAN_ARCH >= 10 */

void
panvk_per_arch(meta_compute_start)(
   struct panvk_cmd_buffer *cmdbuf,
   struct panvk_cmd_meta_compute_save_ctx *save_ctx)
{
   save_ctx->table0 =
      cmdbuf->state.compute.desc_state.user_descriptor_tables[0];
   save_ctx->descriptor_model = cmdbuf->state.compute.desc_state.active_model;
   save_ctx->push_set = cmdbuf->state.compute.desc_state.push_set;
   /* we invalidate the existing push set here to request a new alloc for meta */
   cmdbuf->state.compute.desc_state.push_set = (struct panvk_push_set){0};

   save_ctx->push_constants = cmdbuf->state.push_constants;
   save_ctx->cs.shader = cmdbuf->state.compute.shader;
   save_ctx->cs.desc = cmdbuf->state.compute.cs.desc;
#if PAN_ARCH >= 10
   save_ctx->cond_render_enabled = cmdbuf->state.cond_render.enabled;
   save_ctx->cond_render_inherited = cmdbuf->state.cond_render.inherited;
   cmdbuf->state.cond_render.enabled = false;
   cmdbuf->state.cond_render.inherited = false;
   cmdbuf->state.pipeline_stats.meta_depth++;
#endif

#if PAN_ARCH >= 10
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_COMPUTE, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
#endif
}

void
panvk_per_arch(meta_compute_end)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_cmd_meta_compute_save_ctx *save_ctx)
{
#if PAN_ARCH >= 10
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
#endif

   cmdbuf->state.compute.desc_state.user_descriptor_tables[0] =
      save_ctx->table0;
   cmdbuf->state.compute.desc_state.active_model = save_ctx->descriptor_model;
   cmdbuf->state.compute.desc_state.push_set = save_ctx->push_set;

   cmdbuf->state.push_constants = save_ctx->push_constants;
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   cmdbuf->state.compute.shader = save_ctx->cs.shader;
   cmdbuf->state.compute.cs.desc = save_ctx->cs.desc;
#if PAN_ARCH >= 10
   cmdbuf->state.cond_render.enabled = save_ctx->cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save_ctx->cond_render_inherited;
   cmdbuf->state.pipeline_stats.meta_depth--;
   cmdbuf->state.compute.csf_dirty_sets_valid = false;
#endif
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
}

static void
meta_gfx_start(struct panvk_cmd_buffer *cmdbuf,
               struct panvk_cmd_meta_graphics_save_ctx *save_ctx)
{
   save_ctx->table0 = cmdbuf->state.gfx.desc_state.user_descriptor_tables[0];
   save_ctx->descriptor_model = cmdbuf->state.gfx.desc_state.active_model;
   save_ctx->push_set = cmdbuf->state.gfx.desc_state.push_set;
   /* we invalidate the existing push set here to request a new alloc for meta */
   cmdbuf->state.gfx.desc_state.push_set = (struct panvk_push_set){0};

   save_ctx->push_constants = cmdbuf->state.push_constants;
   save_ctx->fs.shader = cmdbuf->state.gfx.fs.shader;
   save_ctx->fs.desc = cmdbuf->state.gfx.fs.desc;
   save_ctx->vs.shader = cmdbuf->state.gfx.vs.shader;
   save_ctx->vs.desc = cmdbuf->state.gfx.vs.desc;
#if PAN_ARCH >= 10
   save_ctx->tcs.shader = cmdbuf->state.gfx.tcs.shader;
   save_ctx->tcs.desc = cmdbuf->state.gfx.tcs.desc;
   if (cmdbuf->state.gfx.tcs.shader) {
      cmdbuf->state.gfx.tcs.shader = NULL;
      gfx_state_set_dirty(cmdbuf, TCS);
      gfx_state_set_dirty(cmdbuf, VS);
   }
   save_ctx->tes.shader = cmdbuf->state.gfx.tes.shader;
   save_ctx->tes.desc = cmdbuf->state.gfx.tes.desc;
   if (cmdbuf->state.gfx.tes.shader) {
      cmdbuf->state.gfx.tes.shader = NULL;
      gfx_state_set_dirty(cmdbuf, TES);
      gfx_state_set_dirty(cmdbuf, VS);
   }
   save_ctx->gs.shader = cmdbuf->state.gfx.gs.shader;
   save_ctx->gs.desc = cmdbuf->state.gfx.gs.desc;
   if (cmdbuf->state.gfx.gs.shader) {
      cmdbuf->state.gfx.gs.shader = NULL;
      gfx_state_set_dirty(cmdbuf, GS);
      gfx_state_set_dirty(cmdbuf, VS);
   }
#endif
   save_ctx->vb0 = cmdbuf->state.gfx.vb.bufs[0];

   save_ctx->dyn_state.all = cmdbuf->vk.dynamic_graphics_state;
   save_ctx->dyn_state.vi = cmdbuf->state.gfx.dynamic.vi;
   save_ctx->dyn_state.sl = cmdbuf->state.gfx.dynamic.sl;
   save_ctx->occlusion_query = cmdbuf->state.gfx.occlusion_query;

   /* Ensure occlusion queries are disabled */
   cmdbuf->state.gfx.occlusion_query.ptr = 0;
   cmdbuf->state.gfx.occlusion_query.mode = MALI_OCCLUSION_MODE_DISABLED;
   gfx_state_set_dirty(cmdbuf, OQ);

   cmdbuf->state.gfx.vk_meta = true;
#if PAN_ARCH >= 10
   save_ctx->cond_render_enabled = cmdbuf->state.cond_render.enabled;
   save_ctx->cond_render_inherited = cmdbuf->state.cond_render.inherited;
   cmdbuf->state.cond_render.enabled = false;
   cmdbuf->state.cond_render.inherited = false;
   cmdbuf->state.pipeline_stats.meta_depth++;
#endif

#if PAN_ARCH >= 10
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_FRAGMENT, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
#endif
}

static void
meta_gfx_end(struct panvk_cmd_buffer *cmdbuf,
             const struct panvk_cmd_meta_graphics_save_ctx *save_ctx)
{
#if PAN_ARCH >= 10
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_FRAGMENT, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
#endif

   cmdbuf->state.gfx.desc_state.user_descriptor_tables[0] = save_ctx->table0;
   cmdbuf->state.gfx.desc_state.active_model = save_ctx->descriptor_model;
   cmdbuf->state.gfx.desc_state.push_set = save_ctx->push_set;

   cmdbuf->state.push_constants = save_ctx->push_constants;
   gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);

   cmdbuf->state.gfx.fs.shader = save_ctx->fs.shader;
   cmdbuf->state.gfx.fs.desc = save_ctx->fs.desc;
   cmdbuf->state.gfx.vs.shader = save_ctx->vs.shader;
   cmdbuf->state.gfx.vs.desc = save_ctx->vs.desc;
#if PAN_ARCH >= 10
   cmdbuf->state.gfx.tcs.shader = save_ctx->tcs.shader;
   cmdbuf->state.gfx.tcs.desc = save_ctx->tcs.desc;
   cmdbuf->state.gfx.tcs.desc.res_table = 0;
   gfx_state_set_dirty(cmdbuf, TCS);
   gfx_state_set_dirty(cmdbuf, TCS_PUSH_UNIFORMS);
   cmdbuf->state.gfx.tes.shader = save_ctx->tes.shader;
   cmdbuf->state.gfx.tes.desc = save_ctx->tes.desc;
   cmdbuf->state.gfx.tes.desc.res_table = 0;
   gfx_state_set_dirty(cmdbuf, TES);
   gfx_state_set_dirty(cmdbuf, TES_PUSH_UNIFORMS);
   cmdbuf->state.gfx.gs.shader = save_ctx->gs.shader;
   cmdbuf->state.gfx.gs.desc = save_ctx->gs.desc;
   cmdbuf->state.gfx.gs.desc.res_table = 0;
   gfx_state_set_dirty(cmdbuf, GS);
   gfx_state_set_dirty(cmdbuf, GS_PUSH_UNIFORMS);
#endif
   cmdbuf->state.gfx.vb.bufs[0] = save_ctx->vb0;

#if PAN_ARCH < 9
   cmdbuf->state.gfx.vs.attribs = 0;
   cmdbuf->state.gfx.vs.attrib_bufs = 0;
   cmdbuf->state.gfx.vs.indirect_attribs_infos = 0;
   cmdbuf->state.gfx.vs.indirect_attrib_bufs_infos = 0;
   cmdbuf->state.gfx.fs.rsd = 0;
#else
   cmdbuf->state.gfx.fs.desc.res_table = 0;
   cmdbuf->state.gfx.vs.desc.res_table = 0;
#endif

   cmdbuf->vk.dynamic_graphics_state = save_ctx->dyn_state.all;
   cmdbuf->state.gfx.dynamic.vi = save_ctx->dyn_state.vi;
   cmdbuf->state.gfx.dynamic.sl = save_ctx->dyn_state.sl;
   cmdbuf->state.gfx.occlusion_query = save_ctx->occlusion_query;
   memcpy(cmdbuf->vk.dynamic_graphics_state.dirty,
          cmdbuf->vk.dynamic_graphics_state.set,
          sizeof(cmdbuf->vk.dynamic_graphics_state.set));
   gfx_state_set_dirty(cmdbuf, VS);
   gfx_state_set_dirty(cmdbuf, FS);
   gfx_state_set_dirty(cmdbuf, VB);
   gfx_state_set_dirty(cmdbuf, OQ);
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
   gfx_state_set_dirty(cmdbuf, RENDER_STATE);

   cmdbuf->state.gfx.vk_meta = false;
#if PAN_ARCH >= 10
   cmdbuf->state.gfx.csf_dirty_sets_valid = false;
   cmdbuf->state.gfx.zsd_cache.valid = false;
   cmdbuf->state.gfx.dcd_cache.valid_mask = 0;
   cmdbuf->state.gfx.fs.unused = false;
   cmdbuf->state.cond_render.enabled = save_ctx->cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save_ctx->cond_render_inherited;
   cmdbuf->state.pipeline_stats.meta_depth--;
#endif
}

#if PAN_ARCH >= 10
static bool
panvk_blit_downscale_2x_enabled(void)
{
   static int enabled = -1;
   if (unlikely(enabled < 0)) {
      const char *env = getenv("PANVK_BLIT_DOWNSCALE_2X");
      enabled = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   return enabled != 0;
}

static void
emit_single_blit2(struct panvk_cmd_buffer *cmdbuf,
                  const VkBlitImageInfo2 *pBlitImageInfo)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_blit_image2(&cmdbuf->vk, &dev->meta, pBlitImageInfo);
   meta_gfx_end(cmdbuf, &save);
}

static void
emit_downscale_blit2(struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_deferred_blit *b1,
                     const VkBlitImageInfo2 *b2)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, img, b1->info.dstImage);
   const VkImageBlit2 *r2 = &b2->pRegions[0];
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   const VkImageViewUsageCreateInfo dst2_view_usage = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
   };
   const VkImageViewCreateInfo dst2_view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = &dst2_view_usage,
      .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
      .image = b1->info.dstImage,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = img->vk.format,
      .subresourceRange = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .baseMipLevel = r2->dstSubresource.mipLevel,
         .levelCount = 1,
         .baseArrayLayer = r2->dstSubresource.baseArrayLayer,
         .layerCount = 1,
      },
   };

   VkImageView dst2_view = VK_NULL_HANDLE;
   VkResult result = vk_meta_create_image_view(&cmdbuf->vk, &dev->meta,
                                               &dst2_view_info, &dst2_view);
   if (unlikely(result != VK_SUCCESS)) {
      emit_single_blit2(cmdbuf, &b1->info);
      if (b1->barrier_count > 0) {
         const VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = b1->barrier_count,
            .pImageMemoryBarriers = b1->barriers,
         };
         panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf),
                                             &dep);
      }
      emit_single_blit2(cmdbuf, b2);
      return;
   }

   meta_gfx_start(cmdbuf, &save);
   cmdbuf->state.meta_downscale_dst_view = dst2_view;
   cmdbuf->state.meta_downscale_dst_layout = b2->dstImageLayout;
   vk_meta_blit_image2(&cmdbuf->vk, &dev->meta, &b1->info);
   cmdbuf->state.meta_downscale_dst_view = VK_NULL_HANDLE;
   meta_gfx_end(cmdbuf, &save);
}

static bool
blit_can_defer_downscale_2x(struct panvk_cmd_buffer *cmdbuf,
                            const VkBlitImageInfo2 *info)
{
   if (!panvk_blit_downscale_2x_enabled() ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       cmdbuf->state.cond_render.enabled ||
       cmdbuf->state.in_rendering ||
       info->pNext != NULL ||
       info->regionCount != 1 ||
       info->filter != VK_FILTER_LINEAR ||
       info->srcImage != info->dstImage)
      return false;

   const VkImageBlit2 *r = &info->pRegions[0];
   if (r->pNext != NULL ||
       r->srcSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       r->dstSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       r->srcSubresource.layerCount != 1 ||
       r->dstSubresource.layerCount != 1 ||
       r->srcSubresource.baseArrayLayer != r->dstSubresource.baseArrayLayer ||
       r->dstSubresource.mipLevel != r->srcSubresource.mipLevel + 1)
      return false;

   VK_FROM_HANDLE(panvk_image, img, info->dstImage);
   if (img->vk.image_type != VK_IMAGE_TYPE_2D ||
       img->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       img->plane_count != 1 ||
       r->dstSubresource.mipLevel + 1 >= img->vk.mip_levels)
      return false;

   const enum pipe_format pipe_fmt = vk_format_to_pipe_format(img->vk.format);
   if (util_format_is_srgb(pipe_fmt) ||
       !img->planes[0].image.mod_handler->supports_msaa_average(pipe_fmt))
      return false;

   const VkExtent3D dst1_ext =
      vk_image_mip_level_extent(&img->vk, r->dstSubresource.mipLevel);
   if (r->dstOffsets[0].x != 0 || r->dstOffsets[0].y != 0 ||
       r->dstOffsets[0].z != 0 ||
       r->dstOffsets[1].x != (int32_t)dst1_ext.width ||
       r->dstOffsets[1].y != (int32_t)dst1_ext.height ||
       r->dstOffsets[1].z != 1)
      return false;

   if (dst1_ext.width < 2 || dst1_ext.height < 2)
      return false;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   struct pan_fb_layout test_fb = {
      .sample_count = 1,
      .downscale_rts = true,
      .rt_count = 2,
      .rt_formats = { pipe_fmt, pipe_fmt },
      .tile_rt_budget_B = pan_query_optimal_tib_size(PAN_ARCH, phys_dev->model),
      .tile_z_budget_B = pan_query_optimal_z_tib_size(PAN_ARCH, phys_dev->model),
   };
   GENX(pan_select_fb_tile_size)(&test_fb);

   return test_fb.tile_size_px == 32 * 32 ||
          (PAN_ARCH >= 12 && test_fb.tile_size_px == 64 * 64);
}

static bool
blits_can_coalesce_downscale_2x(const struct panvk_deferred_blit *b1,
                                const VkBlitImageInfo2 *b2)
{
   if (b2->pNext != NULL ||
       b2->regionCount != 1 ||
       b2->filter != VK_FILTER_LINEAR ||
       b2->srcImage != b1->info.dstImage ||
       b2->dstImage != b1->info.dstImage)
      return false;

   const VkImageBlit2 *r1 = &b1->region;
   const VkImageBlit2 *r2 = &b2->pRegions[0];
   if (r2->pNext != NULL ||
       r2->srcSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       r2->dstSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       r2->srcSubresource.mipLevel != r1->dstSubresource.mipLevel ||
       r2->dstSubresource.mipLevel != r1->dstSubresource.mipLevel + 1 ||
       r2->srcSubresource.baseArrayLayer != r1->dstSubresource.baseArrayLayer ||
       r2->dstSubresource.baseArrayLayer != r1->dstSubresource.baseArrayLayer ||
       r2->srcSubresource.layerCount != 1 ||
       r2->dstSubresource.layerCount != 1)
      return false;

   VK_FROM_HANDLE(panvk_image, img, b2->dstImage);
   const VkExtent3D dst2_ext =
      vk_image_mip_level_extent(&img->vk, r2->dstSubresource.mipLevel);

   /* Hardware MALI_RT_DOWNSCALE_2X computes an exact 2x2 box average of RT0
    * pixels [0..2*W-1, 0..2*H-1]. Require the blit source rect to match
    * [0,0]->[2*W,2*H] and dst rect to cover full [0,0]->[W,H] so the hardware
    * result is bit-exact with VK_FILTER_LINEAR. */
   if (r2->srcOffsets[0].x != 0 || r2->srcOffsets[0].y != 0 ||
       r2->srcOffsets[0].z != 0 ||
       r2->srcOffsets[1].x != (int32_t)(dst2_ext.width * 2) ||
       r2->srcOffsets[1].y != (int32_t)(dst2_ext.height * 2) ||
       r2->srcOffsets[1].z != 1 ||
       r2->dstOffsets[0].x != 0 || r2->dstOffsets[0].y != 0 ||
       r2->dstOffsets[0].z != 0 ||
       r2->dstOffsets[1].x != (int32_t)dst2_ext.width ||
       r2->dstOffsets[1].y != (int32_t)dst2_ext.height ||
       r2->dstOffsets[1].z != 1)
      return false;

   return true;
}

void
panvk_per_arch(flush_deferred_blit)(struct panvk_cmd_buffer *cmdbuf)
{
   if (!cmdbuf->state.deferred_blit.active)
      return;

   struct panvk_deferred_blit db = cmdbuf->state.deferred_blit;
   db.info.pRegions = &db.region;
   cmdbuf->state.deferred_blit.active = false;
   cmdbuf->state.deferred_blit.barrier_count = 0;

   emit_single_blit2(cmdbuf, &db.info);

   if (db.barrier_count > 0) {
      const VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .imageMemoryBarrierCount = db.barrier_count,
         .pImageMemoryBarriers = db.barriers,
      };
      panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf),
                                          &dep);
   }
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBlitImage2)(VkCommandBuffer commandBuffer,
                              const VkBlitImageInfo2 *pBlitImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH >= 10
   if (unlikely(cmdbuf->state.deferred_blit.active)) {
      if (blits_can_coalesce_downscale_2x(&cmdbuf->state.deferred_blit,
                                          pBlitImageInfo)) {
         struct panvk_deferred_blit db = cmdbuf->state.deferred_blit;
         db.info.pRegions = &db.region;
         cmdbuf->state.deferred_blit.active = false;
         cmdbuf->state.deferred_blit.barrier_count = 0;
         emit_downscale_blit2(cmdbuf, &db, pBlitImageInfo);
         return;
      }
      panvk_per_arch(flush_deferred_blit)(cmdbuf);
   }

   VK_FROM_HANDLE(panvk_image, src_img, pBlitImageInfo->srcImage);
   VK_FROM_HANDLE(panvk_image, dst_img, pBlitImageInfo->dstImage);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &src_img->vk);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &dst_img->vk);
   if (unlikely(cmdbuf->state.deferred_rp.active))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);

   if (blit_can_defer_downscale_2x(cmdbuf, pBlitImageInfo)) {
      cmdbuf->state.deferred_blit.active = true;
      cmdbuf->state.deferred_blit.info = *pBlitImageInfo;
      cmdbuf->state.deferred_blit.region = pBlitImageInfo->pRegions[0];
      cmdbuf->state.deferred_blit.info.pRegions =
         &cmdbuf->state.deferred_blit.region;
      cmdbuf->state.deferred_blit.barrier_count = 0;
      return;
   }

   emit_single_blit2(cmdbuf, pBlitImageInfo);
#else
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_blit_image2(&cmdbuf->vk, &dev->meta, pBlitImageInfo);
   meta_gfx_end(cmdbuf, &save);
#endif
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdResolveImage2)(VkCommandBuffer commandBuffer,
                                 const VkResolveImageInfo2 *pResolveImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH >= 10
   VK_FROM_HANDLE(panvk_image, src_img, pResolveImageInfo->srcImage);
   VK_FROM_HANDLE(panvk_image, dst_img, pResolveImageInfo->dstImage);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &src_img->vk);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &dst_img->vk);
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
#endif
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_resolve_image2(&cmdbuf->vk, &dev->meta, pResolveImageInfo);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearAttachments)(VkCommandBuffer commandBuffer,
                                    uint32_t attachmentCount,
                                    const VkClearAttachment *pAttachments,
                                    uint32_t rectCount,
                                    const VkClearRect *pRects)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};
   struct vk_meta_rendering_info render = {
      .view_mask = cmdbuf->state.gfx.render.view_mask,
      .samples = cmdbuf->state.gfx.render.fb.nr_samples,
      .depth_attachment_format = cmdbuf->state.gfx.render.z_attachment.fmt,
      .stencil_attachment_format = cmdbuf->state.gfx.render.s_attachment.fmt,
   };
   for (uint32_t i = 0; i < MAX_RTS; i++) {
      if (!(cmdbuf->state.gfx.render.bound_attachments &
            MESA_VK_RP_ATTACHMENT_COLOR_BIT(i)))
         continue;

      render.color_attachment_count =
         MAX2(render.color_attachment_count, i + 1);
      render.color_attachment_formats[i] =
         cmdbuf->state.gfx.render.color_attachments.fmts[i];
      render.color_attachment_write_masks[i] =
         VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
   }

   meta_gfx_start(cmdbuf, &save);
#if PAN_ARCH >= 10
   /* CmdClearAttachments IS affected by conditional rendering, so restore
    * the state that meta_gfx_start disabled.
    */
   cmdbuf->state.cond_render.enabled = save.cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save.cond_render_inherited;
#endif
   vk_meta_clear_attachments(&cmdbuf->vk, &dev->meta, &render, attachmentCount,
                             pAttachments, rectCount, pRects);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearDepthStencilImage)(
   VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
   const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount,
   const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH >= 10
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
#endif
   VK_FROM_HANDLE(panvk_image, img, image);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_clear_depth_stencil_image(&cmdbuf->vk, &dev->meta, &img->vk,
                                     imageLayout, pDepthStencil, rangeCount,
                                     pRanges);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearColorImage)(VkCommandBuffer commandBuffer, VkImage image,
                                   VkImageLayout imageLayout,
                                   const VkClearColorValue *pColor,
                                   uint32_t rangeCount,
                                   const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH >= 10
   panvk_per_arch(cmd_flush_deferred_rp_end)(cmdbuf);
#endif
   VK_FROM_HANDLE(panvk_image, img, image);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   /* Mali cannot render to R64; alias as RG32UI for vk_meta. */
   VkFormat view_format = img->vk.format;
   if (img->vk.format == VK_FORMAT_R64_UINT ||
       img->vk.format == VK_FORMAT_R64_SINT)
      view_format = VK_FORMAT_R32G32_UINT;

   meta_gfx_start(cmdbuf, &save);
   vk_meta_clear_color_image(&cmdbuf->vk, &dev->meta, &img->vk, imageLayout,
                             view_format, pColor, rangeCount, pRanges);
   meta_gfx_end(cmdbuf, &save);
}

#if PAN_ARCH >= 10
static bool
panvk_csf_inline_copy_enabled(void)
{
   static int enabled = -1;
   if (unlikely(enabled < 0)) {
      const char *env = getenv("PANVK_CSF_INLINE_COPY");
      enabled = (!env || strcmp(env, "0") != 0) ? 1 : 0;
   }
   return enabled != 0;
}

static bool
csf_try_copy_memory_inline(struct panvk_cmd_buffer *cmdbuf,
                           const VkCopyDeviceMemoryInfoKHR *info)
{
   if (!panvk_csf_inline_copy_enabled() || !info->regionCount)
      return false;

   uint64_t total_bytes = 0;
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkDeviceMemoryCopyKHR *r = &info->pRegions[i];
      const uint64_t size = r->srcRange.size;
      if (!size)
         continue;
      if (size > 4096 ||
          ((r->srcRange.address | r->dstRange.address | size) & 3ULL))
         return false;
      total_bytes += size;
      if (total_bytes > 8192)
         return false;
   }

   if (!total_bytes)
      return true;

   struct panvk_cs_state *cs_state = &cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE];
   struct cs_builder *b = &cs_state->builder;
   const bool was_inline_only =
      b->blocks.stack == NULL &&
      ((b->cur_chunk.buffer.cpu == cs_state->last_barrier_chunk &&
        b->cur_chunk.pos == cs_state->last_barrier_pos) ||
       (cs_state->last_inline_copy_chunk != NULL &&
        b->cur_chunk.buffer.cpu == cs_state->last_inline_copy_chunk &&
        b->cur_chunk.pos == cs_state->last_inline_copy_pos));
   struct cs_index src_ptr = cs_scratch_reg64(b, 0);
   struct cs_index dst_ptr = cs_scratch_reg64(b, 2);

#if PAN_ARCH >= 12
   STATIC_ASSERT(CS_REG_SCRATCH_COUNT >= 38);
   const uint32_t burst_bytes = 64u;
   const uint32_t step_bytes = 128u;
#else
   STATIC_ASSERT(CS_REG_SCRATCH_COUNT >= 14);
   const uint32_t burst_bytes = 32u;
   const uint32_t step_bytes = 32u;
#endif

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkDeviceMemoryCopyKHR *r = &info->pRegions[i];
      const uint32_t size = (uint32_t)r->srcRange.size;
      if (!size)
         continue;

      cs_move64_to(b, src_ptr, r->srcRange.address);
      cs_move64_to(b, dst_ptr, r->dstRange.address);

      uint32_t rem_bytes = size;
      if (size > 256u) {
         const uint32_t iters = size / step_bytes;
         struct cs_index cnt = cs_scratch_reg32(b, 4);
         cs_move32_to(b, cnt, iters);
         cs_while(b, MALI_CS_CONDITION_GREATER, cnt) {
#if PAN_ARCH >= 12
            struct cs_index d0 = cs_scratch_reg_tuple(b, 6, 16);
            struct cs_index d1 = cs_scratch_reg_tuple(b, 22, 16);
            cs_load_to(b, d0, src_ptr, BITFIELD_MASK(16), 0);
            cs_load_to(b, d1, src_ptr, BITFIELD_MASK(16), 64);
            cs_flush_loads(b);
            cs_store(b, d0, dst_ptr, BITFIELD_MASK(16), 0);
            cs_store(b, d1, dst_ptr, BITFIELD_MASK(16), 64);
            cs_flush_stores(b);
#else
            struct cs_index d0 = cs_scratch_reg_tuple(b, 6, 8);
            cs_load_to(b, d0, src_ptr, BITFIELD_MASK(8), 0);
            cs_flush_loads(b);
            cs_store(b, d0, dst_ptr, BITFIELD_MASK(8), 0);
            cs_flush_stores(b);
#endif
            cs_add_imm64(b, src_ptr, src_ptr, (int32_t)step_bytes);
            cs_add_imm64(b, dst_ptr, dst_ptr, (int32_t)step_bytes);
            cs_add_imm32(b, cnt, cnt, -1);
         }
         rem_bytes = size - iters * step_bytes;
      }

      for (uint32_t off = 0; off < rem_bytes; ) {
#if PAN_ARCH >= 12
         if (off + burst_bytes < rem_bytes) {
            const uint32_t c0 = burst_bytes;
            const uint32_t w0 = c0 / 4u;
            const uint32_t c1 = MIN2(burst_bytes, rem_bytes - (off + burst_bytes));
            const uint32_t w1 = c1 / 4u;
            struct cs_index d0 = cs_scratch_reg_tuple(b, 4, w0);
            struct cs_index d1 = cs_scratch_reg_tuple(b, 20, w1);

            cs_load_to(b, d0, src_ptr, BITFIELD_MASK(w0), (int32_t)off);
            cs_load_to(b, d1, src_ptr, BITFIELD_MASK(w1),
                       (int32_t)(off + burst_bytes));
            cs_flush_loads(b);
            cs_store(b, d0, dst_ptr, BITFIELD_MASK(w0), (int32_t)off);
            cs_store(b, d1, dst_ptr, BITFIELD_MASK(w1),
                     (int32_t)(off + burst_bytes));
            cs_flush_stores(b);
            off += c0 + c1;
            continue;
         }
#endif
         const uint32_t c0 = MIN2(burst_bytes, rem_bytes - off);
         const uint32_t w0 = c0 / 4u;
         struct cs_index d0 = cs_scratch_reg_tuple(b, 4, w0);

         cs_load_to(b, d0, src_ptr, BITFIELD_MASK(w0), (int32_t)off);
         cs_flush_loads(b);
         cs_store(b, d0, dst_ptr, BITFIELD_MASK(w0), (int32_t)off);
         cs_flush_stores(b);
         off += c0;
      }
   }

   if (was_inline_only && b->blocks.stack == NULL) {
      cs_state->last_inline_copy_chunk = b->cur_chunk.buffer.cpu;
      cs_state->last_inline_copy_pos = b->cur_chunk.pos;
   } else {
      cs_state->last_inline_copy_chunk = NULL;
      cs_state->last_inline_copy_pos = 0;
   }

   return true;
}

static bool
csf_try_fill_buffer_inline(struct panvk_cmd_buffer *cmdbuf,
                           uint64_t addr, uint64_t range, uint32_t data)
{
   if (!panvk_csf_inline_copy_enabled() || !range || range > 512 ||
       ((addr | range) & 3ULL))
      return false;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index dst_ptr = cs_scratch_reg64(b, 0);

#if PAN_ARCH >= 12
   const uint32_t max_words = 16u;
#else
   const uint32_t max_words = 8u;
#endif
   const uint32_t total_words = (uint32_t)(range / 4u);
   const uint32_t init_words = MIN2(total_words, max_words);

   cs_move64_to(b, dst_ptr, addr);
   for (uint32_t w = 0; w < init_words; w++)
      cs_move32_to(b, cs_scratch_reg32(b, 2 + w), data);

   for (uint32_t off = 0; off < (uint32_t)range; ) {
      const uint32_t chunk_words = MIN2(max_words, ((uint32_t)range - off) / 4u);
      struct cs_index d0 = cs_scratch_reg_tuple(b, 2, chunk_words);
      cs_store(b, d0, dst_ptr, BITFIELD_MASK(chunk_words), (int32_t)off);
      off += chunk_words * 4u;
   }
   cs_flush_stores(b);

   return true;
}

static bool
csf_try_update_buffer_inline(struct panvk_cmd_buffer *cmdbuf,
                             uint64_t addr, VkDeviceSize dataSize,
                             const void *pData)
{
   if (!panvk_csf_inline_copy_enabled() || !dataSize || dataSize > 256 ||
       ((addr | dataSize) & 3ULL))
      return false;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index dst_ptr = cs_scratch_reg64(b, 0);

#if PAN_ARCH >= 12
   const uint32_t max_words = 16u;
#else
   const uint32_t max_words = 8u;
#endif
   const uint32_t *words = (const uint32_t *)pData;
   const uint32_t total_words = (uint32_t)(dataSize / 4u);

   cs_move64_to(b, dst_ptr, addr);
   for (uint32_t w_off = 0; w_off < total_words; ) {
      const uint32_t n = MIN2(max_words, total_words - w_off);
      for (uint32_t i = 0; i < n; i++)
         cs_move32_to(b, cs_scratch_reg32(b, 2 + i), words[w_off + i]);
      struct cs_index d0 = cs_scratch_reg_tuple(b, 2, n);
      cs_store(b, d0, dst_ptr, BITFIELD_MASK(n), (int32_t)(w_off * 4u));
      cs_flush_stores(b);
      w_off += n;
   }

   return true;
}
#endif /* PAN_ARCH >= 10 */

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryKHR)(VkCommandBuffer commandBuffer,
                                 const VkCopyDeviceMemoryInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
#if PAN_ARCH >= 10
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                cmdbuf->state.deferred_rp.has_pending_barrier))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   if (csf_try_copy_memory_inline(cmdbuf, pCopyMemoryInfo))
      return;
#endif
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   panvk_per_arch(meta_compute_start)(cmdbuf, &save);
   vk_meta_copy_memory(&cmdbuf->vk, &dev->meta, pCopyMemoryInfo);
   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

static bool
lower_copy_memory_to_image(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyMemoryInfo->image);

   const VkImageAspectFlags zs_mask =
      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   /* Only required for interleaved depth stencil that are not multi-planar */
   if (vk_format_aspects(dst_img->vk.format) != zs_mask ||
       dst_img->plane_count > 1)
      return false;

   uint32_t num_depth_regions = 0, num_stencil_regions = 0;
   for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyMemoryInfo->pRegions[i].imageSubresource.aspectMask;
      assert((aspect_mask & ~zs_mask) == 0);
      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         num_depth_regions++;
      else
         num_stencil_regions++;
   }

   /* If we have both depth and stencil writes to an interleaved depth stencil
    * image, we must split the writes per aspect with a barrier between them to
    * avoid a write-after-write race. */
   const bool lowering_needed = (num_depth_regions && num_stencil_regions);
   if (!lowering_needed)
      return false;

   VkCopyDeviceMemoryImageInfoKHR adjusted_info = *pCopyMemoryInfo;
   STACK_ARRAY(VkDeviceMemoryImageCopyKHR, depth_regions, num_depth_regions);
   STACK_ARRAY(VkDeviceMemoryImageCopyKHR, stencil_regions, num_stencil_regions);

   uint32_t depth_idx = 0, stencil_idx = 0;
   for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyMemoryInfo->pRegions[i].imageSubresource.aspectMask;

      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         depth_regions[depth_idx++] = pCopyMemoryInfo->pRegions[i];
      else
         stencil_regions[stencil_idx++] = pCopyMemoryInfo->pRegions[i];
   }

   adjusted_info.regionCount = num_depth_regions;
   adjusted_info.pRegions = depth_regions;
   panvk_per_arch(CmdCopyMemoryToImageKHR)(commandBuffer, &adjusted_info);

   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

   adjusted_info.regionCount = num_stencil_regions;
   adjusted_info.pRegions = stencil_regions;
   panvk_per_arch(CmdCopyMemoryToImageKHR)(commandBuffer, &adjusted_info);

   STACK_ARRAY_FINISH(depth_regions);
   STACK_ARRAY_FINISH(stencil_regions);

   return true;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryToImageKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, img, pCopyMemoryInfo->image);
#if PAN_ARCH >= 10
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &img->vk);
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                (cmdbuf->state.deferred_rp.has_pending_barrier ||
                 copy_to_image_use_gfx_pipeline(img) ||
                 panvk_deferred_rp_uses_image(&cmdbuf->state.deferred_rp,
                                              &img->vk))))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
#endif

   /* Early out if this operation was lowered. */
   if (lower_copy_memory_to_image(commandBuffer, pCopyMemoryInfo))
      return;

#if PAN_ARCH >= 10
   if (is_u_tiled_compressed_image(img)) {
      copy_u_tiled_compressed_mem_image(cmdbuf, pCopyMemoryInfo, true);
      return;
   }
#endif

   const bool use_gfx_pipeline = copy_to_image_use_gfx_pipeline(img);
   struct vk_meta_copy_image_properties img_props =
      panvk_meta_copy_get_image_properties(img, use_gfx_pipeline, true);

   if (use_gfx_pipeline) {
      struct panvk_cmd_meta_graphics_save_ctx save = {0};

      meta_gfx_start(cmdbuf, &save);
      vk_meta_copy_memory_to_image(&cmdbuf->vk, &dev->meta,
                                   pCopyMemoryInfo, &img_props,
                                   VK_PIPELINE_BIND_POINT_GRAPHICS);
      meta_gfx_end(cmdbuf, &save);
   } else {
      struct panvk_cmd_meta_compute_save_ctx save = {0};

      panvk_per_arch(meta_compute_start)(cmdbuf, &save);
#if PAN_ARCH >= 10
      if (copy_buffer_to_image_touches_crc(img, pCopyMemoryInfo)) {
         struct cs_builder *b =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

         panvk_per_arch(cmd_invalidate_crc)(
            b, panvk_image_plane_crc_header_addr(img));
      }
#endif
      vk_meta_copy_memory_to_image(&cmdbuf->vk, &dev->meta,
                                   pCopyMemoryInfo, &img_props,
                                   VK_PIPELINE_BIND_POINT_COMPUTE);
      panvk_per_arch(meta_compute_end)(cmdbuf, &save);
   }

#if PAN_ARCH >= 10 && defined(PANVK_HAS_BC_EMU)
   if (panvk_image_is_emulated_bc(img)) {
      const VkMemoryBarrier2 mem_barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT |
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT |
                          VK_ACCESS_2_SHADER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
      };
      const VkDependencyInfo dep_info = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mem_barrier,
      };
      panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

      struct panvk_cmd_meta_compute_save_ctx decode_save = {0};
      panvk_per_arch(meta_compute_start)(cmdbuf, &decode_save);
      for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount; i++) {
         const VkDeviceMemoryImageCopyKHR *r = &pCopyMemoryInfo->pRegions[i];
         panvk_per_arch(meta_decode_bc_region)(
            cmdbuf, img, &r->imageSubresource, r->imageOffset, r->imageExtent);
      }
      panvk_per_arch(meta_compute_end)(cmdbuf, &decode_save);
   }
#endif
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyImageToMemoryKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, img, pCopyMemoryInfo->image);
#if PAN_ARCH >= 10
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &img->vk);
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                (cmdbuf->state.deferred_rp.has_pending_barrier ||
                 panvk_deferred_rp_uses_image(&cmdbuf->state.deferred_rp,
                                              &img->vk))))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   if (is_u_tiled_compressed_image(img)) {
      copy_u_tiled_compressed_mem_image(cmdbuf, pCopyMemoryInfo, false);
      return;
   }
#endif
   struct vk_meta_copy_image_properties img_props =
      panvk_meta_copy_get_image_properties(img, false, false);
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   panvk_per_arch(meta_compute_start)(cmdbuf, &save);
   vk_meta_copy_image_to_memory(&cmdbuf->vk, &dev->meta, pCopyMemoryInfo,
                                &img_props);
   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

void
panvk_per_arch(cmd_fill_buffer_addr)(VkCommandBuffer commandBuffer,
                                     VkDeviceAddress devAddr,
                                     VkDeviceSize size, uint32_t data)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);

   uint64_t addr = devAddr;
   uint64_t range = size & ~3ULL;
   if (!range)
      return;

#if PAN_ARCH >= 10
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                cmdbuf->state.deferred_rp.has_pending_barrier))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   if (csf_try_fill_buffer_inline(cmdbuf, addr, range, data))
      return;
#endif

   const uint32_t max_wg = phys_dev->vk.properties.maxComputeWorkGroupCount[0];
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   const bool uint4_path =
      util_is_aligned(addr, 16) && util_is_aligned(range, 16);
   const uint32_t elem_size = uint4_path ? 16 : 4;
   const uint32_t wg_bytes = 32 * elem_size;

   while (range >= wg_bytes) {
      const uint32_t wgs = MIN2(range / wg_bytes, max_wg);
      const uint64_t bulk = (uint64_t)wgs * wg_bytes;

      if (uint4_path) {
         panlib_fill_uint4(&ctx, panlib_1d(wgs), PANLIB_BARRIER_NONE, addr,
                           data, data, data, data);
      } else {
         panlib_fill(&ctx, panlib_1d(wgs), PANLIB_BARRIER_NONE, addr, data);
      }

      addr += bulk;
      range -= bulk;
   }

   if (range) {
      const uint32_t tail = range / elem_size;

      if (uint4_path) {
         panlib_fill_uint4_scalar(&ctx, panlib_1d(tail), PANLIB_BARRIER_NONE,
                                  addr, data, data, data, data);
      } else {
         panlib_fill_scalar(&ctx, panlib_1d(tail), PANLIB_BARRIER_NONE, addr,
                            data);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdFillBuffer)(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                              VkDeviceSize dstOffset, VkDeviceSize fillSize,
                              uint32_t data)
{
   VK_FROM_HANDLE(panvk_buffer, buffer, dstBuffer);

   uint64_t addr = panvk_buffer_gpu_ptr(buffer, dstOffset);
   uint64_t range = panvk_buffer_range(buffer, dstOffset, fillSize);
   panvk_per_arch(cmd_fill_buffer_addr)(commandBuffer, addr, range, data);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdUpdateBuffer)(VkCommandBuffer commandBuffer,
                                VkBuffer dstBuffer, VkDeviceSize dstOffset,
                                VkDeviceSize dataSize, const void *pData)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
#if PAN_ARCH >= 10
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                cmdbuf->state.deferred_rp.has_pending_barrier))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
   VK_FROM_HANDLE(panvk_buffer, buffer, dstBuffer);
   if (csf_try_update_buffer_inline(
          cmdbuf, panvk_buffer_gpu_ptr(buffer, dstOffset), dataSize, pData))
      return;
#endif
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   panvk_per_arch(meta_compute_start)(cmdbuf, &save);
   vk_meta_update_buffer(&cmdbuf->vk, &dev->meta, dstBuffer, dstOffset,
                         dataSize, pData);
   panvk_per_arch(meta_compute_end)(cmdbuf, &save);
}

static bool
lower_copy_image(VkCommandBuffer commandBuffer,
                 const VkCopyImageInfo2 *pCopyImageInfo)
{
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyImageInfo->dstImage);

   const VkImageAspectFlags zs_mask =
      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   /* Only required for interleaved depth stencil that are not multi-planar */
   if (vk_format_aspects(dst_img->vk.format) != zs_mask ||
       dst_img->plane_count > 1)
      return false;

   uint32_t num_depth_regions = 0, num_stencil_regions = 0;
   for (uint32_t i = 0; i < pCopyImageInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyImageInfo->pRegions[i].dstSubresource.aspectMask;
      assert((aspect_mask & ~zs_mask) == 0);
      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         num_depth_regions++;
      else
         num_stencil_regions++;
   }

   /* If we have both depth and stencil writes to an interleaved depth stencil
    * image, we must split the writes per aspect with a barrier between them to
    * avoid a write-after-write race. */
   const bool lowering_needed = (num_depth_regions && num_stencil_regions);
   if (!lowering_needed)
      return false;

   VkCopyImageInfo2 adjusted_info = *pCopyImageInfo;
   STACK_ARRAY(VkImageCopy2, depth_regions, num_depth_regions);
   STACK_ARRAY(VkImageCopy2, stencil_regions, num_stencil_regions);

   uint32_t depth_idx = 0, stencil_idx = 0;
   for (uint32_t i = 0; i < pCopyImageInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyImageInfo->pRegions[i].dstSubresource.aspectMask;

      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         depth_regions[depth_idx++] = pCopyImageInfo->pRegions[i];
      else
         stencil_regions[stencil_idx++] = pCopyImageInfo->pRegions[i];
   }

   adjusted_info.regionCount = num_depth_regions;
   adjusted_info.pRegions = depth_regions;
   panvk_per_arch(CmdCopyImage2)(commandBuffer, &adjusted_info);

   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

   adjusted_info.regionCount = num_stencil_regions;
   adjusted_info.pRegions = stencil_regions;
   panvk_per_arch(CmdCopyImage2)(commandBuffer, &adjusted_info);

   STACK_ARRAY_FINISH(depth_regions);
   STACK_ARRAY_FINISH(stencil_regions);

   return true;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyImage2)(VkCommandBuffer commandBuffer,
                              const VkCopyImageInfo2 *pCopyImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, src_img, pCopyImageInfo->srcImage);
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyImageInfo->dstImage);
#if PAN_ARCH >= 10
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &src_img->vk);
   panvk_per_arch(cmd_flush_deferred_clears)(cmdbuf, &dst_img->vk);
   if (unlikely(cmdbuf->state.deferred_rp.active &&
                (cmdbuf->state.deferred_rp.has_pending_barrier ||
                 copy_to_image_use_gfx_pipeline(dst_img) ||
                 panvk_deferred_rp_uses_image(&cmdbuf->state.deferred_rp,
                                              &src_img->vk) ||
                 panvk_deferred_rp_uses_image(&cmdbuf->state.deferred_rp,
                                              &dst_img->vk))))
      panvk_per_arch(flush_deferred_rp_end)(cmdbuf);
#endif

   /* Early out if this operation was lowered. */
   if (lower_copy_image(commandBuffer, pCopyImageInfo))
      return;

#if PAN_ARCH >= 10
   if (is_u_tiled_compressed_image(src_img) ||
       is_u_tiled_compressed_image(dst_img)) {
      copy_u_tiled_compressed_image_to_image(cmdbuf, pCopyImageInfo);
      return;
   }
#endif

   const bool use_gfx_pipeline = copy_to_image_use_gfx_pipeline(dst_img);
   struct vk_meta_copy_image_properties dst_img_props =
      panvk_meta_copy_get_image_properties(dst_img, use_gfx_pipeline, true);
   struct vk_meta_copy_image_properties src_img_props =
      panvk_meta_copy_get_image_properties(src_img, use_gfx_pipeline, false);

   if (use_gfx_pipeline) {
      struct panvk_cmd_meta_graphics_save_ctx save = {0};

      meta_gfx_start(cmdbuf, &save);
      vk_meta_copy_image(&cmdbuf->vk, &dev->meta, pCopyImageInfo,
                         &src_img_props, &dst_img_props,
                         VK_PIPELINE_BIND_POINT_GRAPHICS);
      meta_gfx_end(cmdbuf, &save);
   } else {
      struct panvk_cmd_meta_compute_save_ctx save = {0};

      panvk_per_arch(meta_compute_start)(cmdbuf, &save);
#if PAN_ARCH >= 10
      if (copy_image_touches_crc(dst_img, pCopyImageInfo)) {
         struct cs_builder *b =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

         panvk_per_arch(cmd_invalidate_crc)(
            b, panvk_image_plane_crc_header_addr(dst_img));
      }
#endif
      vk_meta_copy_image(&cmdbuf->vk, &dev->meta, pCopyImageInfo,
                         &src_img_props, &dst_img_props,
                         VK_PIPELINE_BIND_POINT_COMPUTE);
      panvk_per_arch(meta_compute_end)(cmdbuf, &save);
   }

#if PAN_ARCH >= 10 && defined(PANVK_HAS_BC_EMU)
   if (panvk_image_is_emulated_bc(dst_img)) {
      const VkMemoryBarrier2 mem_barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT |
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT |
                          VK_ACCESS_2_SHADER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
      };
      const VkDependencyInfo dep_info = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mem_barrier,
      };
      panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

      struct panvk_cmd_meta_compute_save_ctx decode_save = {0};
      panvk_per_arch(meta_compute_start)(cmdbuf, &decode_save);
      for (uint32_t i = 0; i < pCopyImageInfo->regionCount; i++) {
         const VkImageCopy2 *r = &pCopyImageInfo->pRegions[i];
         VkExtent3D dst_extent = r->extent;
         if (!vk_format_is_compressed(src_img->vk.format)) {
            VkExtent3D mip_ext = vk_image_mip_level_extent(
               &dst_img->vk, r->dstSubresource.mipLevel);
            dst_extent.width =
               MIN2(dst_extent.width * 4u, mip_ext.width - (uint32_t)r->dstOffset.x);
            dst_extent.height =
               MIN2(dst_extent.height * 4u, mip_ext.height - (uint32_t)r->dstOffset.y);
         }
         panvk_per_arch(meta_decode_bc_region)(
            cmdbuf, dst_img, &r->dstSubresource, r->dstOffset, dst_extent);
      }
      panvk_per_arch(meta_compute_end)(cmdbuf, &decode_save);
   }
#endif
}

void
panvk_per_arch(cmd_meta_resolve_attachments)(struct panvk_cmd_buffer *cmdbuf)
{
   struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;
   bool needs_resolve = false;

   unsigned bound_atts = cmdbuf->state.gfx.render.bound_attachments;
   unsigned color_att_count =
      util_last_bit(bound_atts & MESA_VK_RP_ATTACHMENT_ANY_COLOR_BITS);
   VkRenderingAttachmentInfo color_atts[MAX_RTS];
   VkRenderingAttachmentFlagsInfoKHR color_att_flags[MAX_RTS];
   for (uint32_t i = 0; i < color_att_count; i++) {

      const struct panvk_resolve_attachment *resolve_info =
         &cmdbuf->state.gfx.render.color_attachments.resolve[i];
      struct panvk_image_view *src_iview =
         cmdbuf->state.gfx.render.color_attachments.iviews[i];

      color_att_flags[i] = (VkRenderingAttachmentFlagsInfoKHR){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR,
         .flags = resolve_info->flags,
      };

      color_atts[i] = (VkRenderingAttachmentInfo){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .pNext = &color_att_flags[i],
         .imageView = panvk_image_view_to_handle(src_iview),
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .resolveMode = resolve_info->mode,
         .resolveImageView =
            panvk_image_view_to_handle(resolve_info->dst_iview),
         .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
      };

      if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
         needs_resolve = true;

      if (resolve_info->mode != VK_RESOLVE_MODE_NONE) {
         assert(src_iview->pview.nr_samples > 1);
         assert(resolve_info->dst_iview->pview.nr_samples == 1);
      }
   }

   const struct panvk_resolve_attachment *resolve_info =
      &cmdbuf->state.gfx.render.z_attachment.resolve;
   struct panvk_image_view *src_iview =
      cmdbuf->state.gfx.render.z_attachment.iview;
   VkRenderingAttachmentInfo z_att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = panvk_image_view_to_handle(src_iview),
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .resolveMode = resolve_info->mode,
      .resolveImageView = panvk_image_view_to_handle(resolve_info->dst_iview),
      .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };

   if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
      needs_resolve = true;

   resolve_info = &cmdbuf->state.gfx.render.s_attachment.resolve;
   src_iview = cmdbuf->state.gfx.render.s_attachment.iview;

   VkRenderingAttachmentInfo s_att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = panvk_image_view_to_handle(src_iview),
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .resolveMode = resolve_info->mode,
      .resolveImageView = panvk_image_view_to_handle(resolve_info->dst_iview),
      .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };

   if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
      needs_resolve = true;

   if (!needs_resolve)
      return;

#if PAN_ARCH >= 10
   /* insert a barrier for resolve */
   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
   };
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf),
                                       &dep_info);
#endif

   const VkRenderingInfo render_info = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea =
         {
            .offset.x = fb->render_area_px.min_x,
            .offset.y = fb->render_area_px.min_y,
            .extent.width =
               fb->render_area_px.max_x - fb->render_area_px.min_x + 1,
            .extent.height =
               fb->render_area_px.max_y - fb->render_area_px.min_y + 1,
         },
      .layerCount = cmdbuf->state.gfx.render.layer_count,
      .viewMask = cmdbuf->state.gfx.render.view_mask,
      .colorAttachmentCount = color_att_count,
      .pColorAttachments = color_atts,
      .pDepthAttachment = &z_att,
      .pStencilAttachment = &s_att,
   };

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_resolve_rendering(&cmdbuf->vk, &dev->meta, &render_info);
   meta_gfx_end(cmdbuf, &save);
}

#if PAN_ARCH >= 10

#define COPY_MEM_INDIRECT_MAX_WG 16
#define COPY_MEM_INDIRECT_WG_BYTES                                            \
   (PANLIB_COPY_MEM_WG_SIZE * PANLIB_COPY_MEM_CHUNK_SIZE)

/* Turn the 64-bit byte size at size_addr into a workgroup count in
 * JOB_SIZE_X, capped at COPY_MEM_INDIRECT_MAX_WG. Pre-v13 archs have no CS
 * shift instructions, so the count is only approximated with
 * min(size, cap). The result is never too small, the kernel loops when the
 * dispatch does not cover the whole size.
 */
static void
emit_copy_mem_indirect_wg_count(struct panvk_cmd_buffer *cmdbuf,
                                uint64_t size_addr)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   cs_update_compute_ctx(b) {
      cs_move64_to(b, cs_scratch_reg64(b, 0), size_addr);
      cs_load_to(b, cs_scratch_reg_tuple(b, 2, 2), cs_scratch_reg64(b, 0),
                 BITFIELD_MASK(2), 0);
      cs_flush_loads(b);
#if PAN_ARCH >= 13
      /* wg_count = DIV_ROUND_UP(size, COPY_MEM_INDIRECT_WG_BYTES) */
      cs_add_imm64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 2),
                   COPY_MEM_INDIRECT_WG_BYTES - 1);
      cs_rshift_imm_u64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 2),
                        util_logbase2(COPY_MEM_INDIRECT_WG_BYTES));
#endif
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                   COPY_MEM_INDIRECT_MAX_WG);
      cs_umin32(b, cs_scratch_reg32(b, 2), cs_scratch_reg32(b, 2),
                cs_sr_reg32(b, COMPUTE, JOB_SIZE_X));
      /* Keep the cap if the size exceeds 32 bits. */
      cs_if(b, MALI_CS_CONDITION_EQUAL, cs_scratch_reg32(b, 3)) {
         cs_move_reg32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                       cs_scratch_reg32(b, 2));
      }
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), 1);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), 1);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryIndirectKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryIndirectInfoKHR *pCopyMemoryIndirectInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   for (uint32_t i = 0; i < pCopyMemoryIndirectInfo->copyCount; i++) {
      uint64_t cmd_addr = pCopyMemoryIndirectInfo->copyAddressRange.address +
                          i * pCopyMemoryIndirectInfo->copyAddressRange.stride;

      emit_copy_mem_indirect_wg_count(
         cmdbuf, cmd_addr + offsetof(VkCopyMemoryIndirectCommandKHR, size));
      panlib_copy_mem_indirect(&ctx, panlib_dynamic_csf(),
                               PANLIB_BARRIER_CSF_SYNC, cmd_addr);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryToImageIndirectKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryToImageIndirectInfoKHR *pCopyMemoryToImageIndirectInfo)
{
   assert(!"indirectMemoryToImageCopy is not supported");
}

#endif /* PAN_ARCH >= 10 */
