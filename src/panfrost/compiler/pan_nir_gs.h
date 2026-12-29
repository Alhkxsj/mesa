/*
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2019-2026 Google LLC
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
 * Copyright © 2026 NXP
 *
 * Also derived from anv_pipeline.c which is
 * Copyright © 2015 Intel Corporation
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PAN_NIR_GS_H
#define PAN_NIR_GS_H

#include "compiler/nir/nir_defines.h"
#include "compiler/shader_enums.h"
#include "util/bitscan.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PAN_GS_MAX_XFB_BUFFERS 4
#define PAN_GS_MAX_XFB_STREAMS 4
#define PAN_GS_MAX_XFB_COPIES_PER_OUTPUT 4

struct pan_gs_vs_params {
   uint64_t index_buf_addr;   /* offset 0 */
   uint64_t out_vtx_buf_addr; /* offset 8: verts_per_inst * inst_count * vs_out_stride_B */
   uint32_t verts_per_inst;   /* offset 16 */
   uint32_t instance_count;   /* offset 20 */
   uint32_t index_size;       /* offset 24: 0=direct, 1/2/4=indexed */
   uint32_t index_buf_size;   /* offset 28 */
   uint32_t first_index;      /* offset 32 */
   int32_t vertex_offset;     /* offset 36 */
   int32_t first_vertex;      /* offset 40 */
   int32_t base_instance;     /* offset 44 */
   uint32_t draw_id;          /* offset 48 */
   uint32_t view_index;       /* offset 52 */
   uint32_t restart_enable;   /* offset 56 */
   uint32_t per_instance_attrib_mask; /* offset 60: bit i=1 if attrib i is per-instance */
};
static_assert(sizeof(struct pan_gs_vs_params) == 64,
              "struct pan_gs_vs_params layout mismatch");

struct pan_gs_exec_params {
   uint64_t vs_out_buf_addr;     /* offset 0 */
   uint64_t vs_outputs_mask;     /* offset 8 */
   uint64_t in_prim_idx_addr;    /* offset 16: restart-unrolled input prim vertex indices */
   uint64_t gs_vtx_buf_addr;     /* offset 24: total_inv * max_verts * gs_out_stride_B */
   uint64_t gs_prim_idx_addr;    /* offset 32: total_inv * max_out_prims * out_vpp * 4 */
   uint64_t gs_prim_counts_addr; /* offset 40: total_inv uint32 emitted prim counts */
   uint32_t vs_out_stride_B;     /* offset 48 */
   uint32_t prims_per_inst;      /* offset 52 */
   uint32_t total_invocations;   /* offset 56: total_in_prims * gs_invocations */
   uint32_t topo_mode;           /* offset 60: enum mesa_prim input topology */
   uint32_t has_restart_list;    /* offset 64: 1=read from in_prim_idx_addr */
   uint32_t flatshade_first;     /* offset 68 */
   uint32_t view_index;          /* offset 72 */
   uint32_t in_verts_per_prim;   /* offset 76 */
   uint32_t verts_per_inst;      /* offset 80 */
   uint32_t tess_prim_id_mode;   /* offset 84 */
   uint64_t stream_vtx_stride_B; /* offset 88: byte stride between streams in gs_vtx_buf */
   uint64_t stream_pidx_stride_B;/* offset 96: byte stride between streams in gs_prim_idx_buf */
   uint64_t stream_pcnt_stride_B;/* offset 104: byte stride between streams in gs_prim_counts_buf */
};
static_assert(sizeof(struct pan_gs_exec_params) == 112,
              "struct pan_gs_exec_params layout mismatch");

struct pan_gs_xfb_copy {
   uint16_t src_off_B; /* byte offset in gs_vtx_buf vertex (0xffff = write 0) */
   uint16_t dst_off_B; /* byte offset in XFB buffer vertex */
   uint8_t buffer;     /* XFB buffer index 0..3 */
   uint8_t size_B;     /* 2, 4, 8, 12, or 16 */
   uint8_t stream;     /* XFB stream index 0..3 */
   uint8_t _pad;
};
static_assert(sizeof(struct pan_gs_xfb_copy) == 8,
              "struct pan_gs_xfb_copy layout mismatch");

struct pan_gs_prep_args {
   uint64_t indirect_draw_addr;  /* 0: 0 for direct draw */
   uint64_t draw_count_addr;     /* 8: 0 unless indirect-count */
   uint64_t index_buf_addr;      /* 16 */
   uint64_t in_prim_idx_addr;    /* 24: restart-unrolled input prim indices */
   uint64_t out_vs_params_addr;  /* 32: struct pan_gs_vs_params */
   uint64_t out_gs_params_addr;  /* 40: struct pan_gs_exec_params */
   uint64_t out_vs_disp_addr;    /* 48 */
   uint64_t out_gs_disp_addr;    /* 56 */
   uint64_t stat_ia_verts_addr;  /* 64 */
   uint64_t stat_ia_prims_addr;  /* 72 */
   uint64_t stat_vs_inv_addr;    /* 80 */
   uint64_t stat_gs_inv_addr;    /* 88 */
   uint32_t topo;                /* 96: enum mesa_prim */
   uint32_t index_size;          /* 100: 0=direct, 1/2/4=indexed */
   uint32_t index_buf_size;      /* 104 */
   uint32_t restart_enable;      /* 108 */
   uint32_t direct_vtx_count;    /* 112 */
   uint32_t direct_inst_count;   /* 116 */
   uint32_t direct_first_index;  /* 120 */
   int32_t direct_vtx_offset;    /* 124 */
   int32_t direct_first_inst;    /* 128 */
   uint32_t draw_id;             /* 132 */
   uint32_t gs_invocations;      /* 136 */
   uint32_t flatshade_first;     /* 140 */
   uint32_t max_vs_verts;        /* 144 */
   uint32_t max_in_prims;        /* 148 */
   uint32_t in_verts_per_prim;   /* 152 */
   uint32_t _pad;                /* 156 */
};
static_assert(sizeof(struct pan_gs_prep_args) == 160,
              "struct pan_gs_prep_args layout mismatch");

struct pan_gs_compact_args {
   uint64_t gs_params_addr;      /* 0: reads total_invocations */
   uint64_t gs_vtx_buf_addr;     /* 8 */
   uint64_t gs_prim_idx_addr;    /* 16 */
   uint64_t gs_prim_counts_addr; /* 24 */
   uint64_t out_ib_addr;         /* 32 */
   uint64_t out_indirect_addr;   /* 40 */
   uint64_t stat_gs_prims_addr;  /* 48 */
   uint64_t stat_clip_inv_addr;  /* 56 */
   uint64_t stat_clip_prims_addr;/* 64 */
   uint64_t prims_gen_query_addr;/* 72 */
   uint32_t max_out_prims_per_inv;/* 80 */
   uint32_t out_vpp;             /* 84: 1, 2, or 3 */
   uint32_t gs_out_stride_B;     /* 88 */
   uint32_t max_out_indices;     /* 92 */
   uint32_t pos_slot_off_B;      /* 96 */
   uint32_t cull_slot_off_B;     /* 100 */
   uint32_t cull_clip_base;      /* 104: clip_dist_count if cull packed in clip */
   uint32_t cull_dist_count;     /* 108 */
   uint32_t vp_slot_off_B;       /* 112 */
   uint32_t filter_vp_enable;    /* 116 */
   uint32_t target_vp_idx;       /* 120 */
   uint32_t vp_count;            /* 124 */
   uint32_t poly_mode;           /* 128: 0=FILL, 1=LINE, 2=POINT */
   uint32_t do_face_cull;        /* 132 */
   uint32_t front_cw;            /* 136 */
   uint32_t cull_front;          /* 140 */
   uint32_t cull_back;           /* 144 */
   uint32_t vp_flip_sign;        /* 148 */
   uint32_t provoking_last;      /* 152 */
   uint32_t write_stats;         /* 156 */
   uint64_t flat_slot_mask;
   uint32_t extra_vtx_base;
   uint32_t extra_vtx_limit;
};
static_assert(sizeof(struct pan_gs_compact_args) == 176,
              "struct pan_gs_compact_args layout mismatch");

struct pan_gs_xfb_prep_args {
   uint64_t gs_params_addr;                       /* 0 */
   uint64_t gs_prim_idx_addr;                     /* 8 */
   uint64_t gs_prim_counts_addr;                  /* 16 */
   uint64_t counters_gpu;                         /* 24 */
   uint64_t bound_addrs[PAN_GS_MAX_XFB_BUFFERS];  /* 32..63 */
   uint64_t xfb_query_ptr;                        /* 64 */
   uint64_t out_vtx_idx_addr;                     /* 72 */
   uint64_t out_copy_args_addr;                   /* 80 */
   uint64_t out_dispatch_addr;                    /* 88 */
   uint32_t bound_sizes[PAN_GS_MAX_XFB_BUFFERS];  /* 96..111 */
   uint32_t strides[PAN_GS_MAX_XFB_BUFFERS];      /* 112..127 */
   uint32_t buffers_written;                      /* 128 */
   uint32_t max_out_prims_per_inv;                /* 132 */
   uint32_t out_vpp;                              /* 136 */
   uint32_t max_out_verts;                        /* 140 */
   uint64_t prims_gen_query_ptr;                  /* 144 */
   uint64_t stat_gs_prims_addr;                   /* 152 */
};
static_assert(sizeof(struct pan_gs_xfb_prep_args) == 160,
              "struct pan_gs_xfb_prep_args layout mismatch");

struct pan_gs_xfb_copy_args {
   uint64_t gs_vtx_buf_addr;                      /* 0 */
   uint64_t vtx_idx_addr;                         /* 8 */
   uint64_t copies_addr;                          /* 16 */
   uint64_t eff_buf_addrs[PAN_GS_MAX_XFB_BUFFERS]; /* 24..55 */
   uint32_t strides[PAN_GS_MAX_XFB_BUFFERS];      /* 56..71 */
   uint32_t gs_out_stride_B;                      /* 72 */
   uint32_t copy_count;                           /* 76 */
   uint32_t total_verts;                          /* 80 */
   uint32_t _pad;                                 /* 84 */
};
static_assert(sizeof(struct pan_gs_xfb_copy_args) == 88,
              "struct pan_gs_xfb_copy_args layout mismatch");

struct pan_gs_output_component {
   uint8_t bit_size;
   nir_alu_type base_type;
   bool written;
};

struct pan_gs_output_slot {
   struct pan_gs_output_component comps[4];
   bool per_primitive;
};

struct pan_gs_output_info {
   uint64_t outputs_mask;
   uint32_t rast_stream;
   struct pan_gs_output_slot rast[64][2];
};

struct pan_nir_gs_callbacks {
   nir_def *(*load_params_addr)(nir_builder *b, void *data);
   nir_def *(*load_gs_out_buf_addr)(nir_builder *b, void *data);
   nir_def *(*load_helper_args_addr)(nir_builder *b, void *data);
   void *data;
};

struct pan_nir_gs_options {
   struct pan_nir_gs_callbacks callbacks;
   bool rewrite_per_instance_load_attr_pan;
   bool has_tessellation;
   uint32_t tess_index_buf_off_B;
   uint32_t tess_patches_per_inst_off_B;
   uint8_t tess_prim_id_shift;
};

static inline uint32_t
pan_gs_slot_byte_offset(uint64_t mask, unsigned loc)
{
   assert(loc < 64 && (mask & BITFIELD64_BIT(loc)));
   return util_bitcount64(mask & BITFIELD64_MASK(loc)) * 16u;
}

uint32_t
pan_gs_decomposed_prims_upper(enum mesa_prim prim, uint32_t vtx_count);

uint32_t
pan_gs_build_xfb_copies(const nir_xfb_info *xfb_info, uint64_t outputs_mask,
                        unsigned stream_count, struct pan_gs_xfb_copy *copies);

uint64_t
pan_nir_gs_collect_input_mask(nir_shader *nir);

void
pan_nir_gs_store_slot(nir_builder *b, nir_def *slot_base, nir_def *src,
                      unsigned comp, unsigned write_mask, bool high_16bits);

void
pan_nir_gs_collect_outputs(nir_shader *nir, uint32_t rast_stream,
                           struct pan_gs_output_info *info);

bool
pan_nir_lower_vs_to_gs_in_cs(nir_shader *nir,
                             const struct pan_nir_gs_options *opts,
                             uint64_t *outputs_mask_out);

bool
pan_nir_lower_gs_to_cs(nir_shader *nir, const struct pan_nir_gs_options *opts,
                       uint64_t gs_outputs_mask, uint32_t gs_out_stride_B,
                       uint32_t max_vertices, uint32_t max_out_prims,
                       enum mesa_prim output_prim, uint32_t invocations,
                       uint8_t active_stream_mask);

nir_shader *
pan_nir_build_gs_rast_vs(const struct nir_shader_compiler_options *options,
                         const struct pan_nir_gs_callbacks *callbacks,
                         const char *name,
                         const struct pan_gs_output_info *collect,
                         uint32_t gs_out_stride_B, uint8_t clip_dist_count,
                         uint8_t cull_dist_count, bool writes_psiz,
                         bool writes_layer, bool writes_prim_id, bool multiview);

nir_shader *
pan_nir_build_gs_prep_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name);

nir_shader *
pan_nir_build_gs_compact_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name);

nir_shader *
pan_nir_build_gs_compact_flat_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name);

nir_shader *
pan_nir_build_gs_xfb_prep_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name);

nir_shader *
pan_nir_build_gs_xfb_copy_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name);

#ifdef __cplusplus
}
#endif

#endif
