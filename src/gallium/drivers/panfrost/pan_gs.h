#ifndef PANFROST_GS_H
#define PANFROST_GS_H

#include "pan_compiler.h"
#include "pan_nir_gs.h"

#if defined(PAN_ARCH) && PAN_ARCH >= 10
#include "genxml/gen_macros.h"
#endif

#define PAN_GS_SYSVAL_PARAMS_BASE  0x40000000u
#define PAN_GS_SYSVAL_OUT_BUF_BASE 0x40000010u

struct panfrost_batch;
struct panfrost_bo;
struct panfrost_compiled_shader;
struct panfrost_context;
struct panfrost_screen;
struct pipe_draw_info;
struct pipe_draw_indirect_info;
struct pipe_draw_start_count_bias;

struct panfrost_gs_internal_cs {
   struct pan_shader_info info;
   struct panfrost_bo *bin_bo;
   uint64_t spd_gpu;
   struct panfrost_bo *spd_bo;
};

struct panfrost_gs_compiled {
   struct panfrost_compiled_shader *gs_cs;
   struct panfrost_compiled_shader *gs_rast;
   struct pan_varying_layout rast_varying_layout;
   struct pan_gs_output_info out_info;
   uint64_t outputs_mask;
   uint32_t out_stride_B, vertices_out, invocations;
   enum mesa_prim input_prim, output_prim, reduced_out_prim;
   uint8_t active_stream_mask, pos_slot_off, vp_slot_off, cull_slot_off;
   uint8_t clip_dist_count, cull_dist_count;
   bool cull_in_clip_slot, writes_viewport, writes_layer, writes_psiz;
   bool writes_prim_id;
   struct pan_gs_xfb_copy *xfb_copies;
   uint32_t xfb_copy_count;
   uint8_t xfb_stream_buffers[PAN_GS_MAX_XFB_STREAMS];
   uint32_t xfb_strides[PAN_GS_MAX_XFB_BUFFERS];
   uint8_t xfb_buffers_written;
   struct panfrost_gs_compiled *next;
};

void panfrost_gs_destroy_screen_helpers(struct panfrost_screen *screen);

struct panfrost_compiled_shader *
panfrost_get_vs_gs_in(struct panfrost_context *ctx);

struct panfrost_gs_compiled *
panfrost_get_gs_compiled(struct panfrost_context *ctx);

void panfrost_gs_sync_queries(struct panfrost_context *ctx);

#if defined(PAN_ARCH) && PAN_ARCH >= 10
void GENX(panfrost_draw_gs)(struct panfrost_batch *batch,
                            const struct pipe_draw_info *info,
                            unsigned drawid_offset,
                            const struct pipe_draw_indirect_info *indirect,
                            const struct pipe_draw_start_count_bias *draws,
                            unsigned num_draws);
#endif

#endif
