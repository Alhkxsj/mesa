#include "compiler/nir/nir_builder.h"
#include "genxml/cs_builder.h"
#include "pan_cmdstream.h"
#include "pan_csf.h"
#include "pan_gs.h"
#include "pan_tess.h"
#include "pan_screen.h"
#include "pan_shader.h"
#include "util/u_memory.h"

uint64_t GENX(panfrost_gs_emit_cs_state)(struct panfrost_batch *batch,
                                         mesa_shader_stage stage,
                                         struct panfrost_compiled_shader *cs);

static nir_def *
load_helper_args_addr(nir_builder *b, UNUSED void *data)
{
   return nir_load_push_constant(b, 1, 64, nir_imm_int(b, 0));
}

typedef nir_shader *(*gs_builder)(const struct nir_shader_compiler_options *,
                                  const struct pan_nir_gs_callbacks *,
                                  const char *);

static struct panfrost_gs_internal_cs *
get_helper(struct panfrost_screen *screen, struct panfrost_gs_internal_cs **slot,
           gs_builder build, const char *name)
{
   struct panfrost_gs_internal_cs *cs = p_atomic_read(slot);
   if (cs)
      return cs;

   simple_mtx_lock(&screen->gs_helper_lock);
   cs = *slot;
   if (cs)
      goto out;

   static const struct pan_nir_gs_callbacks callbacks = {
      .load_helper_args_addr = load_helper_args_addr,
   };
   struct panfrost_device *dev = &screen->dev;
   struct pan_compile_inputs inputs = {
      .arch = PAN_ARCH,
      .model = dev->model,
      .fau.reserved = 2,
   };
   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   cs = CALLOC_STRUCT(panfrost_gs_internal_cs);
   if (!cs)
      goto out;

   nir_shader *nir = build(screen->base.nir_options[MESA_SHADER_COMPUTE],
                           &callbacks, name);
   if (!nir)
      goto fail;

   nir->info.internal = true;
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   pan_preprocess_nir(nir, PAN_ARCH);
   pan_postprocess_nir(nir, &inputs, &cs->info);
   pan_shader_compile(nir, &inputs, &binary, &cs->info);
   ralloc_free(nir);
   if (!binary.size)
      goto fail;

   cs->bin_bo = panfrost_bo_create(dev, binary.size, PAN_BO_EXECUTE, name);
   cs->spd_bo = panfrost_bo_create(dev, pan_size(SHADER_PROGRAM), 0, name);
   if (!cs->bin_bo || !cs->spd_bo)
      goto fail;

   memcpy(cs->bin_bo->ptr.cpu, binary.data, binary.size);
   pan_cast_and_pack(cs->spd_bo->ptr.cpu, SHADER_PROGRAM, cfg) {
      cfg.stage = pan_shader_stage(&cs->info);
      cfg.register_allocation = pan_register_allocation(cs->info.work_reg_count);
      cfg.binary = cs->bin_bo->ptr.gpu;
      cfg.preload.r48_r63 = cs->info.preload >> 48;
      cfg.flush_to_zero_mode =
         cs->info.ftz_fp16 ? MALI_FLUSH_TO_ZERO_MODE_ALWAYS :
         cs->info.ftz_fp32 ? MALI_FLUSH_TO_ZERO_MODE_DX11 :
                             MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   cs->spd_gpu = cs->spd_bo->ptr.gpu;
   panfrost_bo_kbase_cache_sync(cs->bin_bo, 0, binary.size,
                                PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
   panfrost_bo_kbase_cache_sync(cs->spd_bo, 0, pan_size(SHADER_PROGRAM),
                                PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
   p_atomic_set(slot, cs);
   util_dynarray_fini(&binary);
   goto out;

fail:
   util_dynarray_fini(&binary);
   panfrost_bo_unreference(cs->bin_bo);
   panfrost_bo_unreference(cs->spd_bo);
   FREE(cs);
   cs = NULL;
out:
   simple_mtx_unlock(&screen->gs_helper_lock);
   return cs;
}

static uint64_t
alloc_storage(struct panfrost_batch *batch, uint64_t size, const char *label)
{
   if (!size || size > SIZE_MAX / 2)
      return 0;

   struct panfrost_bo *bo =
      panfrost_batch_alloc_transient_bo(batch, size, PAN_BO_INVISIBLE, label);
   if (!bo)
      return 0;
   panfrost_batch_write_bo(batch, bo);
   return bo->ptr.gpu;
}

static uint64_t
prepare_storage(struct panfrost_batch *batch, const struct pan_shader_info *info,
                bool indirect, unsigned local_size)
{
   if (!info->wls_size) {
      batch->stack_size = MAX2(batch->stack_size, info->tls_size);
      return batch->tls.gpu;
   }

   struct panfrost_device *dev = pan_device(batch->ctx->base.screen);
   struct pan_compute_dim local = {local_size, 1, 1};
   struct pan_compute_dim grid = {1, 1, 1};
   struct pan_tls_info tls = {
      .tls.size = info->tls_size,
      .wls.size = info->wls_size,
      .wls.instances = pan_calc_wls_instances(
         &local, &dev->kmod.dev->props, indirect ? NULL : &grid),
   };
   if (tls.tls.size) {
      uint64_t size = pan_get_total_stack_size(tls.tls.size,
                                               dev->thread_tls_alloc, 1);
      tls.tls.ptr = alloc_storage(batch, size * dev->core_id_range, "GS TLS");
      if (!tls.tls.ptr)
         return 0;
   }

   uint64_t size = (uint64_t)pan_wls_adjust_size(tls.wls.size) *
                   tls.wls.instances * dev->core_id_range;
   tls.wls.ptr = alloc_storage(batch, size, "GS WLS");
   struct pan_ptr tsd = pan_pool_alloc_desc(&batch->pool.base, LOCAL_STORAGE);
   if (!tls.wls.ptr || !tsd.cpu)
      return 0;
   GENX(pan_emit_tls)(&tls, tsd.cpu);
   return tsd.gpu;
}

static bool
dispatch_cs(struct panfrost_batch *batch, const struct pan_shader_info *info,
            uint64_t spd, uint64_t resources, uint64_t fau, uint64_t indirect_addr,
            unsigned local_size)
{
   struct cs_builder *b = batch->csf.cs.builder;
   struct panfrost_device *dev = pan_device(batch->ctx->base.screen);
   uint64_t tsd = prepare_storage(batch, info, indirect_addr != 0, local_size);
   if (!tsd)
      return false;

   GENX(csf_select_endpoint_sb)(batch, PANFROST_SB_COMPUTE);
   cs_move64_to(b, cs_sr_reg64(b, COMPUTE, SRT_0), resources);
   cs_move64_to(b, cs_sr_reg64(b, COMPUTE, FAU_0), fau);
   cs_move64_to(b, cs_sr_reg64(b, COMPUTE, SPD_0), spd);
   cs_move64_to(b, cs_sr_reg64(b, COMPUTE, TSD_0), tsd);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);

   struct pan_compute_dim local = {local_size, 1, 1};
   struct mali_compute_size_workgroup_packed wg;
   pan_pack(&wg, COMPUTE_SIZE_WORKGROUP, cfg) {
      cfg.workgroup_size_x = local.x;
      cfg.workgroup_size_y = local.y;
      cfg.workgroup_size_z = local.z;
      cfg.allow_merging_workgroups = false;
   }
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE), wg.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_X), 0);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Y), 0);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0);

   if (indirect_addr) {
      struct cs_index addr = cs_reg64(b, 64);
      cs_move64_to(b, addr, indirect_addr);
      cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), addr,
                 BITFIELD_MASK(3), 0);
      cs_wait_slot(b, PANFROST_SB_LS);
      unsigned increment =
         pan_calc_workgroups_per_task(&local, &dev->kmod.dev->props);
      cs_if(b, MALI_CS_CONDITION_NEQUAL, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X)) {
         cs_run_compute(b, increment, MALI_TASK_AXIS_X,
                        cs_shader_res_sel(0, 0, 0, 0));
      }
   } else {
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), 1);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), 1);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), 1);
      cs_run_compute(b, 1, MALI_TASK_AXIS_X, cs_shader_res_sel(0, 0, 0, 0));
   }

   batch->csf.has_lsc_writes = true;
   batch->compute_count++;
   return true;
}

static bool
panfrost_gs_dispatch_internal_cs(struct panfrost_batch *batch,
                                 const struct panfrost_gs_internal_cs *cs,
                                 uint64_t args_gpu, uint64_t indirect_addr)
{
   uint64_t fau = pan_pool_upload_aligned(&batch->pool.base, &args_gpu,
                                           sizeof(args_gpu), 16);
   if (!fau)
      return false;

   panfrost_batch_add_bo(batch, cs->bin_bo);
   panfrost_batch_add_bo(batch, cs->spd_bo);
   uint64_t fau_count = DIV_ROUND_UP(cs->info.fau.count, 2);
   return dispatch_cs(batch, &cs->info, cs->spd_gpu, 0, fau | (fau_count << 56),
                      indirect_addr, indirect_addr ? 64 : 1);
}

bool
GENX(panfrost_dispatch_xfb_copy)(struct panfrost_batch *batch,
                                 uint64_t args_gpu, uint64_t indirect_addr)
{
   struct panfrost_screen *screen = pan_screen(batch->ctx->base.screen);
   struct panfrost_gs_internal_cs *cs =
      get_helper(screen, &screen->gs_xfb_copy, pan_nir_build_gs_xfb_copy_shader,
                 "GS XFB copy");
   return cs && panfrost_gs_dispatch_internal_cs(batch, cs, args_gpu, indirect_addr);
}

bool
GENX(panfrost_dispatch_stage)(struct panfrost_batch *batch, mesa_shader_stage stage,
                              struct panfrost_compiled_shader *cs,
                              uint64_t params_gpu, uint64_t indirect_addr,
                              unsigned local_size)
{
   batch->ctx->gs_params_gpu = params_gpu;
   uint64_t resources = GENX(panfrost_gs_emit_cs_state)(batch, stage, cs);
   if (!resources)
      return false;

   uint64_t count = DIV_ROUND_UP(batch->nr_push_uniforms[stage], 2);
   uint64_t fau = batch->push_uniforms[stage] | (count << 56);
   return dispatch_cs(batch, &cs->info, batch->rsd[stage], resources, fau,
                      indirect_addr, local_size);
}

struct gs_draw_data {
   struct pan_gs_vs_params vs;
   struct pan_gs_exec_params gs;
   struct pan_gs_prep_args prep;
   uint32_t vs_dispatch[4], gs_dispatch[4];
   struct pan_gs_xfb_prep_args xfb[PAN_GS_MAX_XFB_STREAMS];
   struct pan_gs_xfb_copy_args copy[PAN_GS_MAX_XFB_STREAMS];
   uint32_t xfb_dispatch[4];
   uint32_t draw[8];
   struct pan_gs_compact_args compact[PIPE_MAX_VIEWPORTS];
   struct pan_gs_xfb_copy copies[];
};

#define GS_ADDR(bo, field) ((bo)->ptr.gpu + offsetof(struct gs_draw_data, field))

static uint64_t
gs_flat_slot_mask(const struct panfrost_context *ctx, uint64_t outputs)
{
   const struct panfrost_compiled_shader *fs = ctx->prog[MESA_SHADER_FRAGMENT];
   if (!fs)
      return 0;

   uint64_t flat = fs->info.fs.reads_primitive_id ? VARYING_BIT_PRIMITIVE_ID : 0;
   if (fs->info.bifrost.uses_flat_shading) {
      const nir_shader *nir = ctx->uncompiled[MESA_SHADER_FRAGMENT]->nir;
      if (nir->info.io_lowered && nir->info.known_interpolation_qualifiers) {
         flat |= nir->info.inputs_read &
                 ~(nir->info.perspective_varyings | nir->info.linear_varyings);
      } else {
         nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (intr->intrinsic != nir_intrinsic_load_input)
                  continue;
               nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
               if (sem.location < 64)
                  flat |= BITFIELD64_RANGE(sem.location,
                                           MIN2(sem.num_slots, 64 - sem.location));
            }
         }
      }
   }

   uint64_t mask = 0;
   u_foreach_bit64(loc, flat & outputs & ~VARYING_BIT_POS) {
      unsigned slot = pan_gs_slot_byte_offset(outputs, loc) / 16;
      if (slot < 64)
         mask |= BITFIELD64_BIT(slot);
   }
   return mask;
}

static bool
prepare_buffers(struct panfrost_batch *batch, struct gs_draw_data *data,
                const struct panfrost_gs_compiled *gs,
                unsigned poly_mode,
                uint64_t flat_slot_mask)
{
   struct pan_gs_prep_args *prep = &data->prep;
   struct pan_gs_exec_params *exec = &data->gs;
   unsigned streams = util_last_bit(gs->active_stream_mask);
   unsigned vertices = MAX2(gs->vertices_out, 1u);
   unsigned stride = MAX2(gs->out_stride_B, 16u);
   unsigned invocations = MAX2(gs->invocations, 1u);
   unsigned out_vpp = mesa_vertices_per_prim(gs->reduced_out_prim);
   unsigned max_prims = pan_gs_decomposed_prims_upper(gs->output_prim,
                                                      gs->vertices_out);
   if (!streams || streams > PAN_GS_MAX_XFB_STREAMS)
      return false;

   uint64_t max_vs, max_input;
   if (prep->indirect_draw_addr) {
      max_vs = exec->tess_prim_id_mode ? 1 : 65536;
      uint64_t bytes_per_prim =
         (uint64_t)invocations * vertices * stride * streams;
      max_input = MIN3(exec->tess_prim_id_mode ? 65536u : 32768u,
                       (1u << 19) / invocations,
                       MAX2((64ull << 20) / bytes_per_prim, 1u));
   } else {
      uint64_t instances = prep->direct_inst_count;
      max_vs = instances * prep->direct_vtx_count;
      max_input = instances * pan_gs_decomposed_prims_upper(
                                prep->topo, prep->direct_vtx_count);
   }

   if (!max_vs || max_vs > UINT32_MAX / exec->vs_out_stride_B ||
       max_input > UINT32_MAX / invocations)
      return false;

   prep->max_vs_verts = max_vs;
   prep->max_in_prims = max_input;
   prep->gs_invocations = invocations;
   uint64_t total_inv = MAX2(max_input * invocations, 1u);
   uint64_t out_prims = total_inv * MAX2(max_prims, 1u);
   unsigned final_vpp = poly_mode == 1 ? 6 : out_vpp;
   uint64_t vtx_count = total_inv * vertices;
   if (vtx_count > UINT32_MAX / stride ||
       out_prims > UINT32_MAX / sizeof(uint32_t) / final_vpp)
      return false;

   if (poly_mode && flat_slot_mask) {
      uint64_t extra = out_prims * (poly_mode == 2 ? 2 : 1);
      if (extra > UINT32_MAX / stride - vtx_count)
         return false;

      data->compact[0].extra_vtx_base = vtx_count;
      vtx_count += extra;
      data->compact[0].extra_vtx_limit = vtx_count;
   }

   uint64_t vs_bytes = exec->tess_prim_id_mode ? 0 : max_vs * exec->vs_out_stride_B;
   uint64_t restart_bytes = prep->restart_enable
      ? max_input * prep->in_verts_per_prim * sizeof(uint32_t) : 0;
   if (restart_bytes > UINT32_MAX)
      return false;

   exec->stream_vtx_stride_B = vtx_count * stride;
   exec->stream_pidx_stride_B = ALIGN_POT(out_prims * out_vpp * 4, 16);
   exec->stream_pcnt_stride_B = ALIGN_POT(total_inv * 4, 16);
   uint64_t ib_bytes = MAX2(out_prims * final_vpp * sizeof(uint32_t), 16u);
   uint64_t size = vs_bytes + ALIGN_POT(restart_bytes, 16) + ib_bytes +
                   streams * (exec->stream_vtx_stride_B +
                              exec->stream_pidx_stride_B +
                              exec->stream_pcnt_stride_B);
   uint64_t gpu = alloc_storage(batch, size, "GS draw buffers");
   if (!gpu)
      return false;

   data->vs.out_vtx_buf_addr = exec->vs_out_buf_addr = gpu;
   gpu += vs_bytes;
   prep->in_prim_idx_addr = exec->in_prim_idx_addr = gpu;
   gpu += ALIGN_POT(restart_bytes, 16);
   exec->gs_vtx_buf_addr = gpu;
   gpu += streams * exec->stream_vtx_stride_B;
   exec->gs_prim_idx_addr = gpu;
   gpu += streams * exec->stream_pidx_stride_B;
   exec->gs_prim_counts_addr = gpu;
   gpu += streams * exec->stream_pcnt_stride_B;

   data->compact[0].out_ib_addr = gpu;
   data->compact[0].max_out_indices = out_prims * final_vpp;
   data->compact[0].max_out_prims_per_inv = max_prims;
   data->compact[0].out_vpp = out_vpp;
   data->compact[0].gs_out_stride_B = stride;
   return true;
}

static bool
prepare_indices(struct panfrost_batch *batch, struct panfrost_geom_draw *data,
                const struct pipe_draw_info *info,
                const struct pipe_draw_start_count_bias *draw)
{
   if (!info->index_size)
      return true;

   uint64_t addr;
   uint32_t size;
   if (info->has_user_indices) {
      uint64_t offset = (uint64_t)draw->start * info->index_size;
      uint64_t bytes = (uint64_t)draw->count * info->index_size;
      if (!info->index.user || bytes > UINT32_MAX || offset > SIZE_MAX - bytes)
         return false;

      const uint8_t *indices = info->index.user;
      addr = pan_pool_upload_aligned(&batch->pool.base, indices + offset,
                                     bytes, info->index_size);
      if (!addr)
         return false;
      size = bytes;
      data->prep.direct_first_index = 0;
   } else {
      struct panfrost_resource *ib = pan_resource(info->index.resource);
      panfrost_batch_read_rsrc(batch, ib);
      addr = ib->plane.base;
      size = ib->base.width0;
   }

   data->vs.index_buf_addr = data->prep.index_buf_addr = addr;
   data->vs.index_buf_size = data->prep.index_buf_size = size;
   data->vs.index_size = data->prep.index_size = info->index_size;
   data->vs.restart_enable = data->prep.restart_enable = info->primitive_restart;
   return true;
}

bool
GENX(panfrost_prepare_xfb_stream)(
   struct panfrost_batch *batch, const struct panfrost_gs_compiled *gs,
   unsigned s, uint64_t *addrs, uint32_t *sizes, uint32_t *strides,
   uint32_t *buffers_written, struct pan_gs_xfb_copy_args *copy,
   struct pan_gs_xfb_copy *copies)
{
   struct panfrost_streamout *so = &batch->ctx->streamout;
   u_foreach_bit(i, gs->xfb_stream_buffers[s]) {
      if (i >= so->num_targets || !so->targets[i] || !gs->xfb_strides[i])
         continue;

      struct pipe_stream_output_target *target = so->targets[i];
      struct panfrost_resource *res = pan_resource(target->buffer);
      if (target->buffer_offset > res->base.width0)
         return false;

      unsigned size = MIN2(target->buffer_size,
                           res->base.width0 - target->buffer_offset);
      panfrost_batch_write_rsrc(batch, res);
      util_range_add(&res->base, &res->valid_buffer_range,
                     target->buffer_offset, target->buffer_offset + size);
      addrs[i] = res->plane.base + target->buffer_offset;
      sizes[i] = size;
      strides[i] = copy->strides[i] = gs->xfb_strides[i];
      pan_so_target(target)->stride = gs->xfb_strides[i];
      *buffers_written |= BITFIELD_BIT(i);
   }

   for (unsigned i = 0; i < gs->xfb_copy_count; ++i) {
      const struct pan_gs_xfb_copy *entry = &gs->xfb_copies[i];
      if (entry->stream != s ||
          !(*buffers_written & BITFIELD_BIT(entry->buffer)))
         continue;
      copies[copy->copy_count++] = *entry;
   }
   return true;
}

static bool
prepare_xfb(struct panfrost_batch *batch, struct panfrost_bo *bo,
            const struct panfrost_gs_compiled *gs, unsigned rast_stream)
{
   struct gs_draw_data *data = bo->ptr.cpu;
   const struct pan_gs_exec_params *exec = &data->gs;
   const struct pan_gs_compact_args *compact = data->compact;
   uint32_t next_copy = 0;

   u_foreach_bit(s, gs->active_stream_mask) {
      struct pan_gs_xfb_prep_args *prep = &data->xfb[s];
      struct pan_gs_xfb_copy_args *copy = &data->copy[s];
      prep->gs_params_addr = GS_ADDR(bo, gs);
      prep->gs_prim_idx_addr =
         exec->gs_prim_idx_addr + s * exec->stream_pidx_stride_B;
      prep->gs_prim_counts_addr =
         exec->gs_prim_counts_addr + s * exec->stream_pcnt_stride_B;
      prep->out_vtx_idx_addr = compact->out_ib_addr;
      prep->out_copy_args_addr = GS_ADDR(bo, copy[s]);
      prep->out_dispatch_addr = GS_ADDR(bo, xfb_dispatch);
      prep->max_out_prims_per_inv = compact->max_out_prims_per_inv;
      prep->out_vpp = compact->out_vpp;
      prep->max_out_verts = compact->max_out_indices;

      copy->gs_vtx_buf_addr =
         exec->gs_vtx_buf_addr + s * exec->stream_vtx_stride_B;
      copy->vtx_idx_addr = prep->out_vtx_idx_addr;
      copy->gs_out_stride_B = compact->gs_out_stride_B;
      copy->copies_addr = GS_ADDR(bo, copies[next_copy]);

      if (!GENX(panfrost_prepare_xfb_stream)(
             batch, gs, s, prep->bound_addrs, prep->bound_sizes, prep->strides,
             &prep->buffers_written, copy, &data->copies[next_copy]))
         return false;
      next_copy += copy->copy_count;
   }

   return panfrost_gs_prepare_queries(batch, data->xfb, data->compact,
                                      rast_stream);
}

static void
prepare_compact(struct panfrost_batch *batch, struct panfrost_bo *bo,
                const struct panfrost_gs_compiled *gs, unsigned rast_stream,
                unsigned vp_iters, unsigned poly_mode, uint64_t flat_slot_mask)
{
   struct panfrost_context *ctx = batch->ctx;
   const struct pipe_rasterizer_state *rast = &ctx->rasterizer->base;
   struct gs_draw_data *data = bo->ptr.cpu;
   const struct pan_gs_exec_params *exec = &data->gs;
   struct pan_gs_compact_args *args = data->compact;
   args->gs_params_addr = GS_ADDR(bo, gs);
   args->gs_vtx_buf_addr =
      exec->gs_vtx_buf_addr + rast_stream * exec->stream_vtx_stride_B;
   args->gs_prim_idx_addr =
      exec->gs_prim_idx_addr + rast_stream * exec->stream_pidx_stride_B;
   args->gs_prim_counts_addr =
      exec->gs_prim_counts_addr + rast_stream * exec->stream_pcnt_stride_B;
   args->out_indirect_addr = GS_ADDR(bo, draw);
   args->pos_slot_off_B = gs->pos_slot_off * 16;
   if (gs->cull_dist_count && gs->cull_slot_off != UINT8_MAX) {
      args->cull_slot_off_B = gs->cull_slot_off * 16;
      args->cull_clip_base = gs->cull_in_clip_slot ? gs->clip_dist_count : 0;
      args->cull_dist_count = gs->cull_dist_count;
   }
   if (vp_iters > 1) {
      args->vp_slot_off_B = gs->vp_slot_off * 16;
      args->filter_vp_enable = true;
   }
   args->vp_count = vp_iters;
   args->poly_mode = poly_mode;
   args->flat_slot_mask = flat_slot_mask;
   args->do_face_cull = poly_mode && rast->cull_face;
   args->front_cw = !rast->front_ccw;
   args->cull_front = !!(rast->cull_face & PIPE_FACE_FRONT);
   args->cull_back = !!(rast->cull_face & PIPE_FACE_BACK);
   args->provoking_last = !rast->flatshade_first;

   for (unsigned k = 0; k < vp_iters; ++k) {
      const struct pipe_viewport_state *vp = &ctx->pipe_viewport[k];
      args[k] = args[0];
      args[k].target_vp_idx = k;
      args[k].vp_flip_sign = vp->scale[0] * vp->scale[1] < 0;
      args[k].write_stats = k == 0;
   }
}

static nir_shader *
build_tess_gs_link(const nir_shader_compiler_options *options,
                   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options,
                                                  "%s", name);
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   nir_def *args = callbacks->load_helper_args_addr(&b, callbacks->data);
#define PREP(field, bits) \
   nir_load_global(&b, 1, bits, nir_iadd_imm(&b, args, \
      offsetof(struct pan_gs_prep_args, field)), .align_mul = bits / 8)
   nir_def *draw = PREP(indirect_draw_addr, 64);
   nir_def *params = PREP(in_prim_idx_addr, 64);
   nir_def *gs = PREP(out_gs_params_addr, 64);
   nir_def *grid = PREP(out_gs_disp_addr, 64);
   nir_def *vpp = PREP(in_verts_per_prim, 32);
   nir_def *limit = PREP(max_in_prims, 32);
   nir_def *invocations = PREP(gs_invocations, 32);
#undef PREP
   nir_def *vertices = nir_load_global(&b, 1, 32, draw, .align_mul = 4);
   nir_def *prims = nir_umin(&b, nir_udiv(&b, vertices, vpp), limit);
   nir_def *total = nir_imul(&b, prims, invocations);
   nir_def *out = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params, offsetof(struct pan_tess_params, tes_out_buf_addr)),
      .align_mul = 8);
#define EXEC(field) nir_iadd_imm(&b, gs, offsetof(struct pan_gs_exec_params, field))
   nir_store_global(&b, out, EXEC(vs_out_buf_addr), .align_mul = 8);
   nir_store_global(&b, prims, EXEC(prims_per_inst), .align_mul = 4);
   nir_store_global(&b, total, EXEC(total_invocations), .align_mul = 4);
   nir_store_global(&b, vertices, EXEC(verts_per_inst), .align_mul = 4);
#undef EXEC
   nir_def *x = nir_ushr_imm(&b, nir_iadd_imm(&b, total, 63), 6);
   nir_def *one = nir_imm_int(&b, 1);
   nir_store_global(&b, nir_vec3(&b, x, one, one), grid, .align_mul = 4);
   return b.shader;
}

static bool
draw_gs_one(struct panfrost_batch *batch, const struct panfrost_geom_draw *draw,
            const struct pan_tess_to_gs_in *tess_in)
{
   struct panfrost_context *ctx = batch->ctx;
   struct panfrost_screen *screen = pan_screen(ctx->base.screen);
   const struct panfrost_gs_compiled *gs = panfrost_get_gs_compiled(ctx);
   if (!gs || !gs->gs_cs || !gs->gs_rast)
      return false;

   struct panfrost_gs_internal_cs *prep = tess_in
      ? get_helper(screen, &screen->tess_gs_link, build_tess_gs_link, "TES to GS")
      : get_helper(screen, &screen->gs_prep, pan_nir_build_gs_prep_shader,
                   "GS prepare");
   if (!prep ||
       !get_helper(screen, &screen->gs_xfb_prep, pan_nir_build_gs_xfb_prep_shader,
                   "GS XFB prepare"))
      return false;

   const struct pipe_rasterizer_state *rast = &ctx->rasterizer->base;
   unsigned rast_stream = rast->rasterization_stream;
   bool multi_vp = !rast->rasterizer_discard && gs->writes_viewport &&
                   gs->vp_slot_off != UINT8_MAX && PIPE_MAX_VIEWPORTS > 1;
   unsigned vp_iters = multi_vp ? PIPE_MAX_VIEWPORTS : 1;
   unsigned poly_mode = 0;
   if (!rast->rasterizer_discard && gs->reduced_out_prim == MESA_PRIM_TRIANGLES) {
      if (rast->fill_front == PIPE_POLYGON_MODE_LINE)
         poly_mode = 1;
      else if (rast->fill_front == PIPE_POLYGON_MODE_POINT)
         poly_mode = 2;
   }

   uint64_t flat_slot_mask = poly_mode ? gs_flat_slot_mask(ctx, gs->outputs_mask) : 0;
   struct panfrost_gs_internal_cs *compact_cs = flat_slot_mask
      ? get_helper(screen, &screen->gs_compact_flat,
                   pan_nir_build_gs_compact_flat_shader, "GS compact flat")
      : get_helper(screen, &screen->gs_compact,
                   pan_nir_build_gs_compact_shader, "GS compact");
   if (!compact_cs)
      return false;

   uint64_t data_size = sizeof(struct gs_draw_data) +
                        (uint64_t)gs->xfb_copy_count * sizeof(*gs->xfb_copies);
   if (data_size > SIZE_MAX / 2)
      return false;
   struct panfrost_bo *bo =
      panfrost_batch_alloc_transient_bo(batch, data_size, 0, "GS parameters");
   if (!bo)
      return false;
   panfrost_batch_write_bo(batch, bo);
   struct gs_draw_data *data = bo->ptr.cpu;
   memset(data, 0, data_size);

   data->vs = draw->vs;
   data->prep = draw->prep;
   data->prep.out_vs_params_addr = GS_ADDR(bo, vs);
   data->prep.out_gs_params_addr = GS_ADDR(bo, gs);
   data->prep.out_vs_disp_addr = GS_ADDR(bo, vs_dispatch);
   data->prep.out_gs_disp_addr = GS_ADDR(bo, gs_dispatch);
   data->prep.flatshade_first = rast->flatshade_first;
   data->prep.in_verts_per_prim = mesa_vertices_per_prim(data->prep.topo);

   uint64_t mask = tess_in ? tess_in->outputs_mask
                           : ctx->uncompiled[MESA_SHADER_VERTEX]->vs_gs_outputs_mask;
   data->gs.vs_outputs_mask = mask;
   data->gs.vs_out_stride_B = tess_in ? tess_in->out_stride_B
                                      : MAX2(util_bitcount64(mask), 1u) * 16;
   data->gs.topo_mode = data->prep.topo;
   data->gs.flatshade_first = rast->flatshade_first;
   data->gs.in_verts_per_prim = data->prep.in_verts_per_prim;
   data->gs.tess_prim_id_mode = tess_in != NULL;

   if (!prepare_buffers(batch, data, gs, poly_mode, flat_slot_mask) ||
       !prepare_xfb(batch, bo, gs, rast_stream))
      return false;

   if (tess_in) {
      data->gs.vs_out_buf_addr = 0;
      data->gs.in_prim_idx_addr = data->prep.in_prim_idx_addr =
         tess_in->tess_params_gpu;
   }
   prepare_compact(batch, bo, gs, rast_stream, vp_iters, poly_mode,
                   flat_slot_mask);
   panfrost_bo_kbase_cache_sync(bo, 0, data_size, PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);

   if (!panfrost_gs_dispatch_internal_cs(batch, prep, GS_ADDR(bo, prep), 0))
      return false;
   GENX(csf_emit_compute_to_compute_barrier)(batch);

   if (!tess_in) {
      if (!GENX(panfrost_dispatch_stage)(batch, MESA_SHADER_VERTEX, draw->vs_cs,
                                          GS_ADDR(bo, vs),
                                          GS_ADDR(bo, vs_dispatch), 64))
         return false;
      GENX(csf_emit_compute_to_compute_barrier)(batch);
   }

   if (!GENX(panfrost_dispatch_stage)(batch, MESA_SHADER_GEOMETRY, gs->gs_cs,
                                       GS_ADDR(bo, gs),
                                       GS_ADDR(bo, gs_dispatch), 64))
      return false;
   GENX(csf_emit_compute_to_compute_barrier)(batch);

   ctx->gs_query_dirty = true;
   u_foreach_bit(s, gs->active_stream_mask) {
      if (!panfrost_gs_dispatch_internal_cs(batch, screen->gs_xfb_prep,
                                            GS_ADDR(bo, xfb[s]), 0))
         return false;
      GENX(csf_emit_compute_to_compute_barrier)(batch);

      if (data->copy[s].copy_count) {
         if (!GENX(panfrost_dispatch_xfb_copy)(batch, GS_ADDR(bo, copy[s]),
                                                GS_ADDR(bo, xfb_dispatch)))
            return false;
         GENX(csf_emit_compute_to_compute_barrier)(batch);
      }
   }

   if (!(gs->active_stream_mask & BITFIELD_BIT(rast_stream))) {
      GENX(csf_emit_compute_to_render_barrier)(batch);
      return true;
   }

   struct pipe_draw_info draw_info = {
      .mode = poly_mode == 1 ? MESA_PRIM_LINES :
              poly_mode == 2 ? MESA_PRIM_POINTS : gs->reduced_out_prim,
      .index_size = sizeof(uint32_t),
      .instance_count = 1,
   };
   const struct pan_gs_compact_args *compact = data->compact;
   uint32_t ib_bytes = MAX2(compact->max_out_indices * sizeof(uint32_t), 16u);

   for (unsigned k = 0; k < vp_iters; ++k) {
      if (!panfrost_gs_dispatch_internal_cs(batch, compact_cs,
                                            GS_ADDR(bo, compact[k]), 0))
         return false;
      GENX(csf_emit_compute_to_render_barrier)(batch);
      if (rast->rasterizer_discard)
         break;

      panfrost_set_active_viewport(ctx, k);
      ctx->gs_out_buf_gpu = compact->gs_vtx_buf_addr;
      ctx->active_rast_vs = gs->gs_rast;
      ctx->prog[MESA_SHADER_VERTEX] = gs->gs_rast;
      if (!GENX(panfrost_gs_emit_raster_state)(batch))
         continue;

      GENX(csf_launch_draw_indirect_addr)(batch, &draw_info, GS_ADDR(bo, draw),
                                          compact->out_ib_addr, ib_bytes);
      batch->draw_count++;
      if (k + 1 < vp_iters)
         cs_wait_slot(batch->csf.cs.builder, PANFROST_SB_RENDER);
   }
   return true;
}

bool
GENX(panfrost_draw_tess_gs)(struct panfrost_batch *batch,
                            const struct pan_tess_to_gs_in *tess_in)
{
   struct panfrost_geom_draw draw = {
      .prep.indirect_draw_addr = tess_in->out_draw_gpu,
      .prep.topo = tess_in->in_prim,
   };
   return draw_gs_one(batch, &draw, tess_in);
}

static bool
draw_gs(struct panfrost_batch *batch, const struct panfrost_geom_draw *draw)
{
   return draw_gs_one(batch, draw, NULL);
}

void
GENX(panfrost_draw_gs)(struct panfrost_batch *batch,
                        const struct pipe_draw_info *info, unsigned drawid_offset,
                        const struct pipe_draw_indirect_info *indirect,
                        const struct pipe_draw_start_count_bias *draws,
                        unsigned num_draws)
{
   GENX(panfrost_foreach_geom_draw)(batch, info, drawid_offset, indirect,
                                     draws, num_draws, draw_gs);
}

void
GENX(panfrost_foreach_geom_draw)(
   struct panfrost_batch *batch, const struct pipe_draw_info *info,
   unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
   const struct pipe_draw_start_count_bias *draws, unsigned num_draws,
   panfrost_geom_draw_func draw_one)
{
   struct panfrost_context *ctx = batch->ctx;
   struct panfrost_compiled_shader *saved_vs = ctx->prog[MESA_SHADER_VERTEX];
   struct panfrost_compiled_shader *saved_rast = ctx->active_rast_vs;
   struct panfrost_compiled_shader *vs = panfrost_get_vs_gs_in(ctx);
   if (!vs || !num_draws)
      return;

   bool is_indirect = indirect && indirect->buffer;
   uint64_t addr = 0, count_addr = 0;
   unsigned stride = 0;
   if (is_indirect) {
      unsigned cmd_size = (info->index_size ? 5 : 4) * sizeof(uint32_t);
      if (info->has_user_indices ||
          (uint64_t)indirect->offset + cmd_size > indirect->buffer->width0)
         return;

      stride = indirect->stride ? indirect->stride : cmd_size;
      uint64_t available = indirect->buffer->width0 - indirect->offset;
      num_draws = MIN2(indirect->draw_count, 1 + (available - cmd_size) / stride);
      struct panfrost_resource *commands = pan_resource(indirect->buffer);
      panfrost_batch_read_rsrc(batch, commands);
      addr = commands->plane.base + indirect->offset;

      if (indirect->indirect_draw_count) {
         struct panfrost_resource *count =
            pan_resource(indirect->indirect_draw_count);
         unsigned offset = indirect->indirect_draw_count_offset;
         if ((uint64_t)offset + sizeof(uint32_t) > count->base.width0)
            return;
         panfrost_batch_read_rsrc(batch, count);
         count_addr = count->plane.base + offset;
      }
   }

   for (unsigned d = 0; d < num_draws; ++d) {
      const struct pipe_draw_start_count_bias *draw = is_indirect ? NULL : &draws[d];
      if (!is_indirect && (!draw->count || !info->instance_count))
         continue;

      unsigned drawid = drawid_offset +
         ((is_indirect || info->increment_draw_id) ? d : 0);
      struct panfrost_geom_draw data = {
         .vs_cs = vs,
         .vs.draw_id = drawid,
         .prep.indirect_draw_addr = addr,
         .prep.draw_count_addr = count_addr,
         .prep.topo = info->mode,
         .prep.draw_id = d,
      };
      for (unsigned i = 0; i < ctx->vertex->num_elements; ++i) {
         if (ctx->vertex->pipe[i].instance_divisor)
            data.vs.per_instance_attrib_mask |= BITFIELD_BIT(i);
      }
      if (!is_indirect) {
         data.prep.direct_vtx_count = draw->count;
         data.prep.direct_inst_count = info->instance_count;
         data.prep.direct_first_index = draw->start;
         data.prep.direct_vtx_offset = info->index_size ? draw->index_bias : 0;
         data.prep.direct_first_inst = info->start_instance;
      }
      if (!prepare_indices(batch, &data, info, draw))
         break;

      ctx->drawid = drawid;
      ctx->base_instance = data.prep.direct_first_inst;
      ctx->base_vertex = data.prep.direct_vtx_offset;
      ctx->offset_start = data.prep.direct_first_index;
      ctx->instance_count = data.prep.direct_inst_count;
      ctx->vertex_count = data.prep.direct_vtx_count;
      if (batch->draw_count && !ctx->uncompiled[MESA_SHADER_TESS_EVAL])
         cs_wait_slot(batch->csf.cs.builder, PANFROST_SB_RENDER);

      bool ok = draw_one(batch, &data);
      ctx->prog[MESA_SHADER_VERTEX] = saved_vs;
      ctx->active_rast_vs = saved_rast;
      ctx->gs_params_gpu = 0;
      ctx->gs_out_buf_gpu = 0;
      panfrost_set_active_viewport(ctx, 0);
      ctx->dirty |= PAN_DIRTY_VERTEX | PAN_DIRTY_PARAMS | PAN_DIRTY_DRAWID;
      ctx->dirty_shader[MESA_SHADER_VERTEX] = (enum pan_dirty_shader)~0;
      ctx->dirty_shader[MESA_SHADER_TESS_CTRL] = (enum pan_dirty_shader)~0;
      ctx->dirty_shader[MESA_SHADER_TESS_EVAL] = (enum pan_dirty_shader)~0;
      ctx->dirty_shader[MESA_SHADER_GEOMETRY] = (enum pan_dirty_shader)~0;
      ctx->dirty_shader[MESA_SHADER_FRAGMENT] |= PAN_DIRTY_STAGE_SHADER;
      if (!ok) {
         if (batch->csf.compute_sb_active)
            GENX(csf_emit_compute_to_render_barrier)(batch);
         break;
      }
      addr += stride;
   }
}
