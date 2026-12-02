/*
 * Copyright 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>
#include "compiler/libcl/libcl.h"
#include "poly/tessellator.h"

#if defined(__OPENCL_VERSION__) || (defined(PAN_ARCH) && PAN_ARCH >= 10) || !defined(PAN_ARCH)

struct panlib_tess_params {
   struct poly_tess_params poly;     /* offset 0..135 (34 * 4 = 136 bytes) */
   uint64_t vs_out_buf_addr;         /* offset 136 */
   uint64_t vs_outputs_mask;         /* offset 144 */
   uint64_t tes_out_buf_addr;        /* offset 152 (CS path output vertex buffer) */
   uint32_t vs_out_stride_B;         /* offset 160 */
   uint32_t verts_per_inst;          /* offset 164 */
   uint32_t view_index;              /* offset 168 */
   uint32_t total_indices;           /* offset 172 */
   uint32_t tes_out_stride_B;        /* offset 176 (0 if HW VS, >0 if CS path) */
   uint32_t tes_inv_scratch;         /* offset 180 (32-bit atomic target for TES stats) */
   uint64_t stat_tes_inv_addr;       /* offset 184 (64-bit TES_INVOCATIONS counter) */
};
static_assert(sizeof(struct panlib_tess_params) == 192,
              "struct panlib_tess_params layout mismatch");

struct panlib_tess_prep_data {
   uint64_t tess_params_addr;        /* 0: struct panlib_tess_params * */
   uint64_t vs_params_addr;          /* 8: struct panvk_gs_vs_params * */
   uint64_t indirect_draw_addr;      /* 16 */
   uint64_t draw_count_addr;         /* 24 */
   uint64_t out_vs_disp_addr;        /* 32: VkDispatchIndirectCommand */
   uint64_t out_tcs_disp_addr;       /* 40: VkDispatchIndirectCommand */
   uint64_t out_tess_disp_addr;      /* 48: VkDispatchIndirectCommand */
   uint64_t stat_ia_verts_addr;      /* 56 */
   uint64_t stat_ia_prims_addr;      /* 64 */
   uint64_t stat_vs_inv_addr;        /* 72 */
   uint64_t stat_tcs_patches_addr;   /* 80 */
   uint32_t is_indexed;              /* 88 */
   uint32_t draw_id;                 /* 92 */
   uint32_t direct_vtx_count;        /* 96 */
   uint32_t direct_inst_count;       /* 100 */
   uint32_t direct_first_index;      /* 104 */
   int32_t  direct_vtx_offset;       /* 108 */
   int32_t  direct_first_inst;       /* 112 */
   uint32_t _pad;                    /* 116 */
};
static_assert(sizeof(struct panlib_tess_prep_data) == 120,
              "struct panlib_tess_prep_data layout mismatch");

struct panlib_tess_prefix_data {
   uint64_t tess_params_addr;        /* 0: struct panlib_tess_params * */
   uint64_t out_tes_disp_addr;       /* 8: optional CS TES dispatch grid */
   uint64_t stat_clip_inv_addr;      /* 16 */
   uint64_t stat_clip_prims_addr;    /* 24 */
   uint64_t prims_gen_query_addr;    /* 32 */
   uint32_t update_post_tess_stats;  /* 40 */
   uint32_t _pad;                    /* 44 */
};
static_assert(sizeof(struct panlib_tess_prefix_data) == 48,
              "struct panlib_tess_prefix_data layout mismatch");

struct panlib_tess_xfb_prep_data {
   uint64_t tess_params_addr;        /* 0 */
   uint64_t counters_gpu;            /* 8 */
   uint64_t bound_addrs[4];          /* 16..47 */
   uint64_t xfb_query_ptr;           /* 48 */
   uint64_t out_copy_args_addr;      /* 56: struct panvk_gs_xfb_copy_args * */
   uint64_t out_dispatch_addr;       /* 64 */
   uint32_t bound_sizes[4];          /* 72..87 */
   uint32_t strides[4];              /* 88..103 */
   uint32_t buffers_written;         /* 104 */
   uint32_t out_vpp;                 /* 108 */
};
static_assert(sizeof(struct panlib_tess_xfb_prep_data) == 112,
              "struct panlib_tess_xfb_prep_data layout mismatch");

struct panlib_tess_compact_data {
   uint64_t tess_params_addr;        /* 0 */
   uint64_t out_indirect_addr;       /* 8: VkDrawIndexedIndirectCommand * */
   uint32_t out_vpp;                 /* 16: 1, 2, or 3 */
   uint32_t tes_out_stride_B;        /* 20 */
   uint32_t pos_slot_off_B;          /* 24 */
   uint32_t cull_slot_off_B;         /* 28 */
   uint32_t cull_clip_base;          /* 32 */
   uint32_t cull_dist_count;         /* 36 */
   uint32_t vp_slot_off_B;           /* 40 */
   uint32_t filter_vp_enable;        /* 44 */
   uint32_t target_vp_idx;           /* 48 */
   uint32_t vp_count;                /* 52 */
   uint32_t poly_mode;               /* 56: 0=FILL, 1=LINE, 2=POINT */
   uint32_t do_face_cull;            /* 60 */
   uint32_t front_cw;                /* 64 */
   uint32_t cull_front;              /* 68 */
   uint32_t cull_back;               /* 72 */
   uint32_t vp_flip_sign;            /* 76 */
   uint32_t provoking_last;          /* 80 */
   uint32_t _pad;                    /* 84 */
};
static_assert(sizeof(struct panlib_tess_compact_data) == 88,
              "struct panlib_tess_compact_data layout mismatch");

#endif
