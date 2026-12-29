#include "compiler/nir/nir.h"
#include "genxml/cs_builder.h"
#include "libpan/tess_helper.h"
#include "pan_cmdstream.h"
#include "pan_csf.h"
#include "pan_precomp.h"
#include "pan_screen.h"
#include "pan_shader.h"
#include "pan_tess.h"
#include "poly/geometry.h"

#define PAN_TESS_HEAP_SIZE (64u << 20)

struct tess_draw_data {
   struct panlib_tess_params params;
   struct pan_gs_vs_params vs;
   struct panlib_tess_prep_data prep;
   struct panlib_tess_prefix_data prefix;
   struct panlib_tess_xfb_prep_data xfb;
   struct pan_gs_xfb_copy_args copy;
   uint32_t vs_dispatch[4], tcs_dispatch[4], tess_dispatch[4];
   uint32_t tes_dispatch[4], xfb_dispatch[4];
   uint32_t draw[8], compact_draw[8];
   struct panlib_tess_compact_data compact[PIPE_MAX_VIEWPORTS];
   struct pan_gs_xfb_copy copies[];
};

#define TESS_ADDR(bo, field) ((bo)->ptr.gpu + offsetof(struct tess_draw_data, field))

static_assert(sizeof(struct panlib_tess_params) == sizeof(struct pan_tess_params),
              "Tessellation parameter size mismatch");
static_assert(offsetof(struct panlib_tess_params, tes_out_buf_addr) ==
              offsetof(struct pan_tess_params, tes_out_buf_addr),
              "TES output address mismatch");

static bool
prepare_heap(struct panfrost_batch *batch)
{
   struct panfrost_context *ctx = batch->ctx;
   if (!ctx->poly_heap.state) {
      struct panfrost_device *dev = pan_device(ctx->base.screen);
      struct panfrost_bo *buffer = panfrost_bo_create(
         dev, PAN_TESS_HEAP_SIZE, PAN_BO_INVISIBLE, "Tessellation heap");
      if (!buffer)
         return false;
      struct panfrost_bo *state = panfrost_bo_create(
         dev, sizeof(struct poly_heap), 0, "Tessellation heap state");
      if (!state) {
         panfrost_bo_unreference(buffer);
         return false;
      }

      struct poly_heap *heap = state->ptr.cpu;
      *heap = (struct poly_heap) {
         .base = buffer->ptr.gpu,
         .size = PAN_TESS_HEAP_SIZE,
      };
      panfrost_bo_kbase_cache_sync(state, 0, sizeof(*heap),
                                   PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
      ctx->poly_heap.buffer = buffer;
      ctx->poly_heap.state = state;
   }

   panfrost_batch_write_bo(batch, ctx->poly_heap.buffer);
   panfrost_batch_write_bo(batch, ctx->poly_heap.state);
   return true;
}

static void
reset_heap(struct panfrost_batch *batch)
{
   struct cs_builder *b = batch->csf.cs.builder;
   struct cs_index addr = cs_reg64(b, 64);
   struct cs_index zero = cs_reg32(b, 66);
   cs_wait_slot(b, PANFROST_SB_RENDER);
   cs_move64_to(b, addr, batch->ctx->poly_heap.state->ptr.gpu);
   cs_move32_to(b, zero, 0);
   cs_store32(b, zero, addr, offsetof(struct poly_heap, bottom));
   cs_flush_stores(b);
}

static enum poly_tess_partitioning
tess_partitioning(enum gl_tess_spacing spacing)
{
   switch (spacing) {
   case TESS_SPACING_FRACTIONAL_ODD:
      return POLY_TESS_PARTITIONING_FRACTIONAL_ODD;
   case TESS_SPACING_FRACTIONAL_EVEN:
      return POLY_TESS_PARTITIONING_FRACTIONAL_EVEN;
   default:
      return POLY_TESS_PARTITIONING_INTEGER;
   }
}

static void
dispatch_tessellator(struct panfrost_batch *batch, struct panfrost_bo *bo,
                     enum tess_primitive_mode prim, enum poly_tess_mode mode)
{
   struct cs_builder *b = batch->csf.cs.builder;
   struct cs_index addr = cs_reg64(b, 64);
   cs_move64_to(b, addr, TESS_ADDR(bo, tess_dispatch));
   cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), addr,
              BITFIELD_MASK(3), 0);
   cs_wait_slot(b, PANFROST_SB_LS);

   uint64_t params = TESS_ADDR(bo, params);
   cs_if(b, MALI_CS_CONDITION_NEQUAL, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X)) {
      switch (prim) {
      case TESS_PRIMITIVE_ISOLINES:
         panlib_tess_isoline(batch, panlib_dynamic_csf(), PANLIB_BARRIER_CSF_WAIT,
                             params, mode);
         break;
      case TESS_PRIMITIVE_TRIANGLES:
         panlib_tess_tri(batch, panlib_dynamic_csf(), PANLIB_BARRIER_CSF_WAIT,
                         params, mode);
         break;
      case TESS_PRIMITIVE_QUADS:
         panlib_tess_quad(batch, panlib_dynamic_csf(), PANLIB_BARRIER_CSF_WAIT,
                          params, mode);
         break;
      default:
         UNREACHABLE("Invalid tessellation domain");
      }
   }
   batch->compute_count++;
   GENX(csf_emit_compute_to_compute_barrier)(batch);
}

static void
prepare_queries(struct panfrost_context *ctx, struct panfrost_bo *bo, bool has_gs)
{
   if (!ctx->active_queries)
      return;

   struct tess_draw_data *data = bo->ptr.cpu;
   uint64_t base = ctx->gs_query_counters_bo->ptr.gpu;
#define COUNTER(field) (base + offsetof(struct panfrost_gs_query_counters, field))
   data->prep.stat_ia_verts_addr = COUNTER(stat_ia_verts);
   data->prep.stat_ia_prims_addr = COUNTER(stat_ia_prims);
   data->prep.stat_vs_inv_addr = COUNTER(stat_vs_inv);
   data->prep.stat_tcs_patches_addr = COUNTER(stat_tcs_patches);
   data->params.poly.statistic = TESS_ADDR(bo, params.tes_inv_scratch);
   data->params.stat_tes_inv_addr = COUNTER(stat_tes_inv);
   if (!has_gs) {
      data->prefix.update_post_tess_stats = true;
      data->prefix.prims_gen_query_addr = COUNTER(prims_gen[0]);
      if (!ctx->rasterizer->base.rasterizer_discard) {
         data->prefix.stat_clip_inv_addr = COUNTER(stat_clip_inv);
         data->prefix.stat_clip_prims_addr = COUNTER(stat_clip_prims);
      }
      if (data->xfb.buffers_written)
         data->xfb.xfb_query_ptr = COUNTER(tf[0]);
   }
#undef COUNTER
}

static bool
prepare_xfb(struct panfrost_batch *batch, struct panfrost_bo *bo,
            const struct panfrost_gs_compiled *tes)
{
   struct tess_draw_data *data = bo->ptr.cpu;
   struct panlib_tess_xfb_prep_data *xfb = &data->xfb;
   xfb->tess_params_addr = TESS_ADDR(bo, params);
   xfb->counters_gpu = batch->ctx->gs_xfb_counters_bo->ptr.gpu;
   xfb->out_copy_args_addr = TESS_ADDR(bo, copy);
   xfb->out_dispatch_addr = TESS_ADDR(bo, xfb_dispatch);
   xfb->out_vpp = mesa_vertices_per_prim(tes->reduced_out_prim);
   data->copy.copies_addr = TESS_ADDR(bo, copies);
   data->copy.gs_out_stride_B = tes->out_stride_B;
   return GENX(panfrost_prepare_xfb_stream)(
      batch, tes, 0, xfb->bound_addrs, xfb->bound_sizes, xfb->strides,
      &xfb->buffers_written, &data->copy, data->copies);
}

static void
prepare_compact(struct panfrost_context *ctx, struct panfrost_bo *bo,
                const struct panfrost_gs_compiled *tes, unsigned vp_iters)
{
   struct tess_draw_data *data = bo->ptr.cpu;
   const struct pipe_rasterizer_state *rast = &ctx->rasterizer->base;
   unsigned poly_mode = 0;
   if (tes->reduced_out_prim == MESA_PRIM_TRIANGLES) {
      if (rast->fill_front == PIPE_POLYGON_MODE_LINE)
         poly_mode = 1;
      else if (rast->fill_front == PIPE_POLYGON_MODE_POINT)
         poly_mode = 2;
   }

   for (unsigned k = 0; k < vp_iters; ++k) {
      const struct pipe_viewport_state *vp = &ctx->pipe_viewport[k];
      data->compact[k] = (struct panlib_tess_compact_data) {
         .tess_params_addr = TESS_ADDR(bo, params),
         .out_indirect_addr = TESS_ADDR(bo, compact_draw),
         .out_vpp = mesa_vertices_per_prim(tes->reduced_out_prim),
         .tes_out_stride_B = tes->out_stride_B,
         .pos_slot_off_B = tes->pos_slot_off * 16,
         .cull_slot_off_B = tes->cull_slot_off * 16,
         .cull_clip_base = tes->cull_in_clip_slot ? tes->clip_dist_count : 0,
         .cull_dist_count = tes->cull_slot_off != UINT8_MAX ? tes->cull_dist_count : 0,
         .vp_slot_off_B = tes->vp_slot_off * 16,
         .filter_vp_enable = vp_iters > 1,
         .target_vp_idx = k,
         .vp_count = vp_iters,
         .poly_mode = poly_mode,
         .do_face_cull = poly_mode && rast->cull_face,
         .front_cw = !rast->front_ccw,
         .cull_front = !!(rast->cull_face & PIPE_FACE_FRONT),
         .cull_back = !!(rast->cull_face & PIPE_FACE_BACK),
         .vp_flip_sign = vp->scale[0] * vp->scale[1] < 0,
         .provoking_last = !rast->flatshade_first,
         .dense_indices = true,
      };
   }
}

static bool
draw_tess_one(struct panfrost_batch *batch, const struct panfrost_geom_draw *draw)
{
   struct panfrost_context *ctx = batch->ctx;
   const struct panfrost_tcs_compiled *tcs = panfrost_get_tcs_compiled(ctx);
   const struct panfrost_gs_compiled *tes = panfrost_get_tes_compiled(ctx);
   if (!tcs || !tes || !panfrost_prepare_geom_queries(batch))
      return false;

   const shader_info *info = &ctx->uncompiled[MESA_SHADER_TESS_EVAL]->nir->info;
   enum tess_primitive_mode prim = info->tess._primitive_mode;
   const struct pipe_rasterizer_state *rast = &ctx->rasterizer->base;
   bool has_gs = ctx->uncompiled[MESA_SHADER_GEOMETRY] != NULL;
   bool xfb = !has_gs && ctx->streamout.num_targets && tes->xfb_copy_count;
   bool rasterize = !has_gs && !rast->rasterizer_discard && !rast->rasterization_stream;
   unsigned vp_iters = tes->writes_viewport ? PIPE_MAX_VIEWPORTS : 1;
   size_t size = sizeof(struct tess_draw_data) +
                 (xfb ? tes->xfb_copy_count * sizeof(*tes->xfb_copies) : 0);
   struct panfrost_bo *bo =
      panfrost_batch_alloc_transient_bo(batch, size, 0, "Tessellation parameters");
   if (!bo)
      return false;
   panfrost_batch_write_bo(batch, bo);
   struct tess_draw_data *data = bo->ptr.cpu;
   memset(data, 0, size);

   uint64_t params = TESS_ADDR(bo, params);
   uint64_t mask = ctx->uncompiled[MESA_SHADER_VERTEX]->vs_gs_outputs_mask;
   data->params = (struct panlib_tess_params) {
      .poly = {
         .heap = ctx->poly_heap.state->ptr.gpu,
         .out_draws = TESS_ADDR(bo, draw),
         .tcs_stride_el = tcs->stride_el,
         .tcs_per_vertex_outputs = tcs->outputs.per_vtx_mask,
         .tcs_patch_constants = tcs->outputs.nr_patch_out,
         .input_patch_size = ctx->patch_vertices,
         .output_patch_size = tcs->vertices_out,
         .partitioning = tess_partitioning(info->tess.spacing),
         .points_mode = info->tess.point_mode,
         .isolines = prim == TESS_PRIMITIVE_ISOLINES,
         .ccw = tes->reduced_out_prim == MESA_PRIM_TRIANGLES && !info->tess.ccw,
      },
      .vs_outputs_mask = mask,
      .vs_out_stride_B = MAX2(util_bitcount64(mask), 1u) * 16,
      .tes_out_stride_B = tes->tes_as_cs ? tes->out_stride_B : 0,
   };
   data->vs = draw->vs;
   data->prep = (struct panlib_tess_prep_data) {
      .tess_params_addr = params,
      .vs_params_addr = TESS_ADDR(bo, vs),
      .indirect_draw_addr = draw->prep.indirect_draw_addr,
      .draw_count_addr = draw->prep.draw_count_addr,
      .out_vs_disp_addr = TESS_ADDR(bo, vs_dispatch),
      .out_tcs_disp_addr = TESS_ADDR(bo, tcs_dispatch),
      .out_tess_disp_addr = TESS_ADDR(bo, tess_dispatch),
      .is_indexed = draw->prep.index_size != 0,
      .draw_id = draw->prep.draw_id,
      .direct_vtx_count = draw->prep.direct_vtx_count,
      .direct_inst_count = draw->prep.direct_inst_count,
      .direct_first_index = draw->prep.direct_first_index,
      .direct_vtx_offset = draw->prep.direct_vtx_offset,
      .direct_first_inst = draw->prep.direct_first_inst,
      .restart_enable = draw->prep.restart_enable,
   };
   data->prefix.tess_params_addr = params;
   if (tes->tes_as_cs)
      data->prefix.out_tes_disp_addr = TESS_ADDR(bo, tes_dispatch);
   if (xfb && !prepare_xfb(batch, bo, tes))
      return false;
   if (rasterize && tes->tes_as_cs)
      prepare_compact(ctx, bo, tes, vp_iters);
   prepare_queries(ctx, bo, has_gs);
   panfrost_bo_kbase_cache_sync(bo, 0, size, PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);

   reset_heap(batch);
   ctx->gs_query_dirty = true;
   panlib_tess_prep(batch, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                    TESS_ADDR(bo, prep));
   batch->compute_count++;
   GENX(csf_emit_compute_to_compute_barrier)(batch);

   if (!GENX(panfrost_dispatch_stage)(batch, MESA_SHADER_VERTEX, draw->vs_cs,
                                       TESS_ADDR(bo, vs),
                                       TESS_ADDR(bo, vs_dispatch), 64))
      return false;
   GENX(csf_emit_compute_to_compute_barrier)(batch);

   if (!GENX(panfrost_dispatch_stage)(batch, MESA_SHADER_TESS_CTRL, tcs->cs,
                                       params, TESS_ADDR(bo, tcs_dispatch),
                                       tcs->vertices_out))
      return false;
   GENX(csf_emit_compute_to_compute_barrier)(batch);

   dispatch_tessellator(batch, bo, prim, POLY_TESS_MODE_COUNT);
   panlib_tess_prefix_sum(batch, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                          TESS_ADDR(bo, prefix));
   batch->compute_count++;
   GENX(csf_emit_compute_to_compute_barrier)(batch);
   dispatch_tessellator(batch, bo, prim, POLY_TESS_MODE_WITH_COUNTS);

   if (ctx->active_queries) {
      panlib_tess_finish_stats(batch, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, params);
      batch->compute_count++;
      GENX(csf_emit_compute_to_compute_barrier)(batch);
   }

   if (tes->tes_as_cs) {
      if (!GENX(panfrost_dispatch_stage)(batch, MESA_SHADER_TESS_EVAL, tes->gs_cs,
                                          params, TESS_ADDR(bo, tes_dispatch), 64))
         return false;
      GENX(csf_emit_compute_to_compute_barrier)(batch);
   }

   if (has_gs) {
      struct pan_tess_to_gs_in tess_in = {
         .tess_params_gpu = params,
         .out_draw_gpu = TESS_ADDR(bo, draw),
         .outputs_mask = tes->outputs_mask,
         .out_stride_B = tes->out_stride_B,
         .in_prim = tes->reduced_out_prim,
      };
      return GENX(panfrost_draw_tess_gs)(batch, &tess_in);
   }

   if (xfb && data->copy.copy_count) {
      panlib_tess_xfb_prep(batch, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                           TESS_ADDR(bo, xfb));
      batch->compute_count++;
      GENX(csf_emit_compute_to_compute_barrier)(batch);
      if (!GENX(panfrost_dispatch_xfb_copy)(batch, TESS_ADDR(bo, copy),
                                             TESS_ADDR(bo, xfb_dispatch)))
         return false;
      GENX(csf_emit_compute_to_compute_barrier)(batch);
   }

   if (!rasterize) {
      GENX(csf_emit_compute_to_render_barrier)(batch);
      return true;
   }

   struct pipe_draw_info draw_info = {
      .mode = ctx->active_prim,
      .index_size = sizeof(uint32_t),
      .instance_count = 1,
   };
   ctx->gs_params_gpu = params;
   ctx->active_rast_vs = ctx->prog[MESA_SHADER_VERTEX] = tes->gs_rast;
   panfrost_update_shader_variant(ctx, MESA_SHADER_FRAGMENT);

   for (unsigned k = 0; k < vp_iters; ++k) {
      uint64_t indirect_addr = TESS_ADDR(bo, draw);
      if (tes->tes_as_cs) {
         panlib_tess_compact(batch, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                             TESS_ADDR(bo, compact[k]));
         batch->compute_count++;
         indirect_addr = TESS_ADDR(bo, compact_draw);
      }
      GENX(csf_emit_compute_to_render_barrier)(batch);
      panfrost_set_active_viewport(ctx, k);
      if (!GENX(panfrost_gs_emit_raster_state)(batch))
         continue;

      GENX(csf_launch_draw_indirect_addr)(batch, &draw_info, indirect_addr,
                                          ctx->poly_heap.buffer->ptr.gpu,
                                          PAN_TESS_HEAP_SIZE);
      batch->draw_count++;
      if (k + 1 < vp_iters)
         cs_wait_slot(batch->csf.cs.builder, PANFROST_SB_RENDER);
   }
   return true;
}

void
GENX(panfrost_draw_tess)(struct panfrost_batch *batch,
                          const struct pipe_draw_info *info, unsigned drawid_offset,
                          const struct pipe_draw_indirect_info *indirect,
                          const struct pipe_draw_start_count_bias *draws,
                          unsigned num_draws)
{
   if (!batch->ctx->patch_vertices || batch->ctx->patch_vertices > PAN_MAX_PATCH_VERTICES ||
       !prepare_heap(batch))
      return;

   GENX(panfrost_foreach_geom_draw)(batch, info, drawid_offset, indirect, draws,
                                     num_draws, draw_tess_one);
}
