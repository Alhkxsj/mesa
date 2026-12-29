/*
 * Copyright 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

/*
 * Copyright 2024 Valve Corporation
 * SPDX-License-Identifier: MIT
 */

#ifndef PAN_NIR_TESS_H
#define PAN_NIR_TESS_H

#include "compiler/nir/nir_defines.h"
#include "compiler/shader_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

struct pan_tess_poly_params {
   uint64_t heap;
   uint64_t patch_coord_buffer;
   uint64_t coord_allocs;
   uint64_t out_draws;
   uint64_t tcs_buffer;
   uint64_t counts;
   uint64_t index_buffer;
   uint64_t statistic;
   uint64_t tcs_per_vertex_outputs;
   float tess_level_outer_default[4];
   float tess_level_inner_default[2];
   uint32_t input_patch_size;
   uint32_t output_patch_size;
   uint32_t tcs_patch_constants;
   uint32_t patches_per_instance;
   uint32_t tcs_stride_el;
   uint32_t nr_patches;
   uint32_t partitioning;
   uint32_t points_mode;
   uint32_t isolines;
   uint32_t ccw;
};
static_assert(sizeof(struct pan_tess_poly_params) == 136,
              "struct pan_tess_poly_params layout mismatch");

struct pan_tess_params {
   struct pan_tess_poly_params poly;
   uint64_t vs_out_buf_addr;
   uint64_t vs_outputs_mask;
   uint64_t tes_out_buf_addr;
   uint32_t vs_out_stride_B;
   uint32_t verts_per_inst;
   uint32_t view_index;
   uint32_t total_indices;
   uint32_t tes_out_stride_B;
   uint32_t tes_inv_scratch;
   uint64_t stat_tes_inv_addr;
};
static_assert(sizeof(struct pan_tess_params) == 192,
              "struct pan_tess_params layout mismatch");

struct pan_tess_tcs_outputs {
   uint64_t per_vtx_mask;
   uint32_t nr_patch_out;
   uint32_t vtx_slots;
};

struct pan_nir_tess_callbacks {
   nir_def *(*load_params_addr)(nir_builder *b, void *data);
   void *data;
};

struct pan_nir_tess_options {
   struct pan_nir_tess_callbacks callbacks;
   uint8_t patch_id_shift;
};

void
pan_nir_tess_collect_tcs_outputs(nir_shader *nir, struct pan_tess_tcs_outputs *out);

bool
pan_nir_lower_tcs_to_cs(nir_shader *nir, const struct pan_nir_tess_options *opts,
                        uint64_t per_vtx_mask, uint32_t nr_patch_out,
                        uint32_t tcs_out_stride_el, uint32_t vertices_out);

bool
pan_nir_lower_tes(nir_shader *nir, const struct pan_nir_tess_options *opts,
                  bool to_hw_vs, enum tess_primitive_mode prim_mode,
                  uint64_t tes_outputs_mask, uint32_t tes_out_stride_B);

bool
pan_nir_set_tes_multiview_layer(nir_shader *nir,
                                const struct pan_nir_tess_callbacks *callbacks);

#ifdef __cplusplus
}
#endif

#endif
