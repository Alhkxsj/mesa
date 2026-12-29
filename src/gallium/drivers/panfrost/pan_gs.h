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
   bool tes_as_cs;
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

struct panfrost_geom_draw {
   struct panfrost_compiled_shader *vs_cs;
   struct pan_gs_vs_params vs;
   struct pan_gs_prep_args prep;
};

typedef bool (*panfrost_geom_draw_func)(struct panfrost_batch *,
                                        const struct panfrost_geom_draw *);

struct panfrost_gs_query_counters {
   uint64_t prims_gen[PAN_GS_MAX_XFB_STREAMS];
   struct {
      uint64_t written, needed;
   } tf[PAN_GS_MAX_XFB_STREAMS];
   uint64_t stat_ia_verts, stat_ia_prims, stat_vs_inv;
   uint64_t stat_tcs_patches, stat_tes_inv;
   uint64_t stat_gs_prims, stat_clip_inv, stat_clip_prims;
};

bool panfrost_prepare_geom_queries(struct panfrost_batch *batch);
bool panfrost_gs_prepare_queries(struct panfrost_batch *batch,
                                 struct pan_gs_xfb_prep_args *xfb,
                                 struct pan_gs_compact_args *compact,
                                 unsigned rast_stream);

#if defined(PAN_ARCH) && PAN_ARCH >= 10
bool GENX(panfrost_gs_emit_raster_state)(struct panfrost_batch *batch);
bool GENX(panfrost_dispatch_stage)(struct panfrost_batch *batch,
                                   mesa_shader_stage stage,
                                   struct panfrost_compiled_shader *cs,
                                   uint64_t params_gpu, uint64_t indirect_addr,
                                   unsigned local_size);
bool GENX(panfrost_prepare_xfb_stream)(
   struct panfrost_batch *batch, const struct panfrost_gs_compiled *gs,
   unsigned stream, uint64_t *addrs, uint32_t *sizes, uint32_t *strides,
   uint32_t *buffers_written, struct pan_gs_xfb_copy_args *copy,
   struct pan_gs_xfb_copy *copies);
bool GENX(panfrost_dispatch_xfb_copy)(struct panfrost_batch *batch,
                                      uint64_t args_gpu, uint64_t indirect_addr);
void GENX(panfrost_foreach_geom_draw)(
   struct panfrost_batch *batch, const struct pipe_draw_info *info,
   unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
   const struct pipe_draw_start_count_bias *draws, unsigned num_draws,
   panfrost_geom_draw_func draw_one);
void GENX(panfrost_draw_gs)(struct panfrost_batch *batch,
                            const struct pipe_draw_info *info,
                            unsigned drawid_offset,
                            const struct pipe_draw_indirect_info *indirect,
                            const struct pipe_draw_start_count_bias *draws,
                            unsigned num_draws);
#endif

#endif
