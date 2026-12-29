#ifndef PANFROST_TESS_H
#define PANFROST_TESS_H

#include "pan_gs.h"
#include "pan_nir_tess.h"

#define PAN_MAX_PATCH_VERTICES 32

struct panfrost_tcs_compiled {
   struct panfrost_compiled_shader *cs;
   struct pan_tess_tcs_outputs outputs;
   unsigned vertices_out, stride_el;
   struct panfrost_tcs_compiled *next;
};

struct pan_tess_to_gs_in {
   uint64_t tess_params_gpu, out_draw_gpu;
   uint64_t outputs_mask;
   uint32_t out_stride_B;
   enum mesa_prim in_prim;
};

struct panfrost_tcs_compiled *
panfrost_get_tcs_compiled(struct panfrost_context *ctx);

struct panfrost_gs_compiled *
panfrost_get_tes_compiled(struct panfrost_context *ctx);

#if defined(PAN_ARCH) && PAN_ARCH >= 10
bool GENX(panfrost_draw_tess_gs)(struct panfrost_batch *batch,
                                const struct pan_tess_to_gs_in *tess_in);

void GENX(panfrost_draw_tess)(struct panfrost_batch *batch,
                              const struct pipe_draw_info *info,
                              unsigned drawid_offset,
                              const struct pipe_draw_indirect_info *indirect,
                              const struct pipe_draw_start_count_bias *draws,
                              unsigned num_draws);
#endif

#endif
