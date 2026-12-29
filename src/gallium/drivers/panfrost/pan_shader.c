/*
 * Copyright (C) 2025 Arm Ltd.
 * Copyright (c) 2022 Amazon.com, Inc. or its affiliates.
 * Copyright (C) 2019-2022 Collabora, Ltd.
 * Copyright (C) 2019 Red Hat Inc.
 * Copyright (C) 2018 Alyssa Rosenzweig
 * SPDX-License-Identifier: MIT
 */

#include "pan_shader.h"
#include "nir/tgsi_to_nir.h"
#include "util/u_memory.h"
#include "util/u_prim.h"
#include "nir_builder.h"
#include "nir_control_flow.h"
#include "nir_serialize.h"
#include "nir_xfb_info.h"
#include "pan_bo.h"
#include "pan_context.h"
#include "pan_compiler.h"
#include "pan_gs.h"
#include "pan_tess.h"
#include "poly/geometry.h"
#include "pan_nir.h"
#include "pan_trace.h"
#include "compiler/bifrost/bifrost_compile.h"
#include "panfrost/compiler/midgard/midgard_quirks.h"
#include "shader_enums.h"

static struct panfrost_uncompiled_shader *
panfrost_alloc_shader(const nir_shader *nir)
{
   struct panfrost_uncompiled_shader *so =
      rzalloc(NULL, struct panfrost_uncompiled_shader);

   simple_mtx_init(&so->lock, mtx_plain);
   util_dynarray_init(&so->variants, so);

   so->nir = nir;

   /* Serialize the NIR to a binary blob that we can hash for the disk
    * cache. Drop unnecessary information (like variable names) so the
    * serialized NIR is smaller, and also to let us detect more isomorphic
    * shaders when hashing, increasing cache hits.
    */
   struct blob blob;
   blob_init(&blob);
   nir_serialize(&blob, nir, true);
   _mesa_blake3_compute(blob.data, blob.size, so->nir_blake3);
   blob_finish(&blob);

   return so;
}

static struct panfrost_compiled_shader *
panfrost_alloc_variant(struct panfrost_uncompiled_shader *so)
{
   return util_dynarray_grow(&so->variants, struct panfrost_compiled_shader, 1);
}

static bool
lower_load_poly_line_smooth_enabled(nir_builder *b, nir_intrinsic_instr *intrin,
                                    void *data)
{
   if (intrin->intrinsic != nir_intrinsic_load_poly_line_smooth_enabled)
      return false;

   b->cursor = nir_before_instr(&intrin->instr);
   nir_def_replace(&intrin->def, nir_imm_true(b));
   return true;
}

/* From the OpenGL 4.6 spec 14.3.1:
 *
 *    If MULTISAMPLE is disabled, multisample rasterization of all primitives
 *    is equivalent to single-sample (fragment-center) rasterization, except
 *    that the fragment coverage value is set to full coverage.
 *
 * So always use the original sample mask when multisample is disabled */
static bool
lower_sample_mask_writes(nir_builder *b, nir_intrinsic_instr *intrin,
                         void *data)
{
   if (intrin->intrinsic != nir_intrinsic_store_output)
      return false;

   if (nir_intrinsic_io_semantics(intrin).location != FRAG_RESULT_SAMPLE_MASK)
      return false;

   b->cursor = nir_before_instr(&intrin->instr);

   nir_def *orig = nir_load_sample_mask(b);
   nir_def *new =
      nir_bcsel_pan(b, nir_load_multisampled_pan(b), intrin->src[0].ssa, orig);
   nir_src_rewrite(&intrin->src[0], new);

   return true;
}

/*
 * Lower ARB_cull_distance without requiring a compute geometry pre-pass.
 *
 * Adapted from Asahi's zero-plane cull lowering for Valhall/Bifrost:
 *   VS emits v_i = (gl_CullDistance[i] < 0.0 ? 0.0 : 1.0) into generic slots
 *   VARYING_SLOT_CULL_DIST0/1 (leaving VARYING_SLOT_CLIP_DIST0/1 intact for
 *   any FS reads or transform feedback).
 *   Under perspective-correct smooth interpolation with w > 0, v_i is
 *   identically 0 across a primitive iff gl_CullDistance[i] < 0 at every
 *   vertex, which holds iff val == 0 && dFdx(val) == 0 && dFdy(val) == 0.
 */
struct cull_dist_vs_ctx {
   unsigned clip_size;
   unsigned cull_size;
   unsigned base0;
};

static bool
lower_cull_distance_vs_store(nir_builder *b, nir_intrinsic_instr *intr,
                             void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location != VARYING_SLOT_CLIP_DIST0 &&
       sem.location != VARYING_SLOT_CLIP_DIST1)
      return false;

   if (!nir_src_is_const(intr->src[1]))
      return false;

   const struct cull_dist_vs_ctx *ctx = data;
   unsigned loc = sem.location + nir_src_as_uint(intr->src[1]);
   unsigned base_comp =
      (loc - VARYING_SLOT_CLIP_DIST0) * 4 + nir_intrinsic_component(intr);
   unsigned ncomps = nir_src_num_components(intr->src[0]);
   unsigned wmask = nir_intrinsic_write_mask(intr);
   bool progress = false;

   for (unsigned c = 0; c < ncomps; c++) {
      if (!(wmask & BITFIELD_BIT(c)))
         continue;

      unsigned total_comp = base_comp + c;
      if (total_comp < ctx->clip_size ||
          total_comp >= ctx->clip_size + ctx->cull_size)
         continue;

      unsigned cull_idx = total_comp - ctx->clip_size;
      unsigned slot = cull_idx / 4;

      b->cursor = nir_before_instr(&intr->instr);
      nir_def *elem = nir_channel(b, intr->src[0].ssa, c);
      nir_def *keep = nir_b2f32(b, nir_inot(b, nir_flt_imm(b, elem, 0.0f)));

      nir_store_output(b, keep, nir_imm_int(b, 0),
                       .base = ctx->base0 + slot,
                       .component = cull_idx & 3,
                       .write_mask = 1,
                       .src_type = nir_type_float32,
                       .io_semantics.location = VARYING_SLOT_CULL_DIST0 + slot,
                       .io_semantics.num_slots = 1);
      progress = true;
   }

   return progress;
}

static bool
panfrost_nir_lower_cull_distance_vs(nir_shader *s)
{
   unsigned cull_size = MIN2(s->info.cull_distance_array_size, 8);
   if (!cull_size)
      return false;

   unsigned num_slots = DIV_ROUND_UP(cull_size, 4);
   struct cull_dist_vs_ctx ctx = {
      .clip_size = s->info.clip_distance_array_size,
      .cull_size = cull_size,
      .base0 = s->num_outputs,
   };
   s->num_outputs += num_slots;

   bool progress = nir_shader_intrinsics_pass(
      s, lower_cull_distance_vs_store, nir_metadata_control_flow, &ctx);
   if (progress) {
      s->info.outputs_written |=
         BITFIELD64_RANGE(VARYING_SLOT_CULL_DIST0, num_slots);
   }
   return progress;
}

static bool
panfrost_nir_lower_cull_distance_fs(nir_shader *s, uint8_t nr_distances)
{
   if (!nr_distances)
      return false;

   unsigned num_slots = DIV_ROUND_UP(nr_distances, 4);
   unsigned base0 = s->num_inputs;
   s->num_inputs += num_slots;

   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *bary =
      nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
   nir_def *culled = nir_imm_false(&b);

   for (unsigned i = 0; i < nr_distances; ++i) {
      unsigned slot = i / 4;
      nir_def *val = nir_load_interpolated_input(
         &b, 1, 32, bary, nir_imm_int(&b, 0),
         .base = base0 + slot,
         .component = i & 3,
         .dest_type = nir_type_float32,
         .io_semantics.location = VARYING_SLOT_CULL_DIST0 + slot,
         .io_semantics.num_slots = 1);
      nir_def *dx = nir_ddx(&b, val);
      nir_def *dy = nir_ddy(&b, val);
      nir_def *zero_plane = nir_iand(
         &b, nir_feq_imm(&b, val, 0.0f),
         nir_iand(&b, nir_feq_imm(&b, dx, 0.0f), nir_feq_imm(&b, dy, 0.0f)));
      culled = nir_ior(&b, culled, zero_plane);
   }

   nir_demote_if(&b, culled);

   s->info.inputs_read |= BITFIELD64_RANGE(VARYING_SLOT_CULL_DIST0, num_slots);
   s->info.fs.uses_discard = true;

   return nir_progress(true, impl, nir_metadata_control_flow);
}

static bool
panfrost_nir_lower_xfb_indexed_inputs(nir_shader *s, struct panfrost_sysvals *sv)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   bool has_load_attr = false;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic ==
                nir_intrinsic_load_attr_pan) {
            has_load_attr = true;
            break;
         }
      }
      if (has_load_attr)
         break;
   }
   if (!has_load_attr)
      return false;

   int id = -1;
   for (unsigned i = 0; i < sv->sysval_count; i++) {
      if (sv->sysvals[i] == PAN_SYSVAL_XFB_INDEX) {
         id = (int)i;
         break;
      }
   }
   if (id < 0) {
      assert(sv->sysval_count < MAX_SYSVAL_COUNT);
      id = (int)sv->sysval_count++;
      sv->sysvals[id] = PAN_SYSVAL_XFB_INDEX;
   }

   unsigned ubo_off = (unsigned)id * 16u;
   s->info.num_ubos = MAX2(s->info.num_ubos, PAN_UBO_SYSVALS + 1);

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *ib_addr = nir_load_ubo(&b, 1, 64, nir_imm_int(&b, PAN_UBO_SYSVALS),
                                   nir_imm_int(&b, ubo_off),
                                   .align_mul = 16, .align_offset = 0,
                                   .range_base = ubo_off, .range = 8);
   nir_def *idx_size = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PAN_UBO_SYSVALS),
                                    nir_imm_int(&b, ubo_off + 8),
                                    .align_mul = 16, .align_offset = 8,
                                    .range_base = ubo_off + 8, .range = 4);
   nir_def *idx_bias = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PAN_UBO_SYSVALS),
                                    nir_imm_int(&b, ubo_off + 12),
                                    .align_mul = 16, .align_offset = 12,
                                    .range_base = ubo_off + 12, .range = 4);
   nir_def *raw_vid = nir_load_raw_vertex_id(&b);
   nir_def *is_indexed = nir_ine_imm(&b, idx_size, 0);
   nir_def *resolved_vid;
   nir_push_if(&b, is_indexed);
   {
      nir_def *byte_off = nir_u2u64(&b, nir_imul(&b, raw_vid, idx_size));
      nir_def *addr = nir_iadd(&b, ib_addr, byte_off);
      nir_def *idx32, *idx_other, *fetched;
      nir_push_if(&b, nir_ieq_imm(&b, idx_size, 4));
      {
         idx32 = nir_load_global(&b, 1, 32, addr, .align_mul = 4);
      }
      nir_push_else(&b, NULL);
      {
         nir_def *idx16, *idx8;
         nir_push_if(&b, nir_ieq_imm(&b, idx_size, 2));
         {
            idx16 = nir_u2u32(&b, nir_load_global(&b, 1, 16, addr, .align_mul = 2));
         }
         nir_push_else(&b, NULL);
         {
            idx8 = nir_u2u32(&b, nir_load_global(&b, 1, 8, addr, .align_mul = 1));
         }
         nir_pop_if(&b, NULL);
         idx_other = nir_if_phi(&b, idx16, idx8);
      }
      nir_pop_if(&b, NULL);
      fetched = nir_if_phi(&b, idx32, idx_other);
      resolved_vid = nir_iadd(&b, fetched, idx_bias);
   }
   nir_pop_if(&b, NULL);
   nir_def *attr_vid = nir_if_phi(&b, resolved_vid, raw_vid);

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_attr_pan)
            nir_src_rewrite(&intr->src[0], attr_vid);
      }
   }

   return nir_progress(true, impl, nir_metadata_none);
}

static bool
panfrost_nir_guard_xfb_bounds(nir_shader *s, const struct panfrost_sysvals *sv)
{
   int num_verts_id = -1;
   for (unsigned i = 0; i < sv->sysval_count; i++) {
      if (sv->sysvals[i] == PAN_SYSVAL_NUM_VERTICES) {
         num_verts_id = (int)i;
         break;
      }
   }
   if (num_verts_id < 0)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   unsigned ubo_off = (unsigned)num_verts_id * 16u;
   nir_def *num_verts = nir_load_ubo(
      &b, 1, 32, nir_imm_int(&b, PAN_UBO_SYSVALS), nir_imm_int(&b, ubo_off),
      .align_mul = 16, .align_offset = 0, .range_base = ubo_off, .range = 4);
   nir_def *max_verts = nir_load_ubo(
      &b, 1, 32, nir_imm_int(&b, PAN_UBO_SYSVALS), nir_imm_int(&b, ubo_off + 4),
      .align_mul = 16, .align_offset = 4, .range_base = ubo_off + 4, .range = 4);
   nir_def *vtx_idx = nir_iadd(
      &b, nir_imul(&b, nir_load_instance_id(&b), num_verts),
      nir_load_raw_vertex_id(&b));
   nir_def *in_bounds = nir_ult(&b, vtx_idx, max_verts);

   nir_push_if(&b, in_bounds);
   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, NULL);

   return nir_progress(true, impl, nir_metadata_none);
}

static void
panfrost_shader_compile(struct panfrost_screen *screen, nir_shader *s,
                        struct util_debug_callback *dbg,
                        const struct pan_varying_layout *varying_layout,
                        struct panfrost_shader_key *key, unsigned req_local_mem,
                        bool res_indices_lowered,
                        struct panfrost_shader_binary *out)
{
   PAN_TRACE_FUNC(PAN_TRACE_GL_SHADER);

   struct panfrost_device *dev = pan_device(&screen->base);

   /* While graphics shaders are preprocessed at CSO create time, compute
    * kernels are not preprocessed until they're cloned since the driver does
    * not get ownership of the NIR from compute CSOs. Do this preprocessing now.
    * Compute CSOs call this function during create time, so preprocessing
    * happens at CSO create time regardless.
    */
   if (mesa_shader_stage_is_compute(s->info.stage) && !res_indices_lowered) {
      pan_preprocess_nir(s, dev->arch);
   }

   struct pan_compile_inputs inputs = {
      .arch = dev->arch,
      .model = dev->model,
   };

   /* Lower this early so the backends don't have to worry about it */
   if (s->info.stage == MESA_SHADER_VERTEX) {
      /* No IDVS for internal XFB shaders */
      inputs.no_idvs = s->info.has_transform_feedback_varyings;

      if (s->info.has_transform_feedback_varyings) {
         static const nir_lower_xfb_to_stores_options xfb_options = {
            .address_format = nir_address_format_64bit_global,
         };

         NIR_PASS(_, s, nir_opt_constant_folding);
         NIR_PASS(_, s, nir_io_add_intrinsic_xfb_info);
         NIR_PASS(_, s, nir_lower_xfb_to_stores, &xfb_options);
      }
   }

   inputs.varying_layout = varying_layout;

   if (s->info.stage == MESA_SHADER_FRAGMENT) {
      inputs.fragcolor_nr_cbufs = key->fs.nr_cbufs_for_fragcolor;

      if (key->fs.sprite_coord_enable) {
         NIR_PASS(_, s, nir_lower_texcoord_replace_late,
                  key->fs.sprite_coord_enable,
                  true /* point coord is sysval */);
         /* Lower load_point_coord if present */
         NIR_PASS(_, s, pan_nir_lower_var_special_pan);
      }

      if (key->fs.cull_distance_size) {
         NIR_PASS(_, s, panfrost_nir_lower_cull_distance_fs,
                  key->fs.cull_distance_size);
      }

      if (key->fs.clip_plane_enable) {
         NIR_PASS(_, s, nir_lower_clip_fs, key->fs.clip_plane_enable,
                  false, true);
      }

      if (key->fs.line_smooth) {
         NIR_PASS(_, s, nir_lower_poly_line_smooth, 16);
         NIR_PASS(_, s, nir_shader_intrinsics_pass,
                  lower_load_poly_line_smooth_enabled,
                  nir_metadata_control_flow, key);
         NIR_PASS(_, s, nir_lower_alu);
      }
   }

   if (dev->arch <= 5 && s->info.stage == MESA_SHADER_FRAGMENT) {
      if (key->fs.nr_cbufs_for_fragcolor) {
         NIR_PASS(_, s, panfrost_nir_remove_fragcolor_stores,
                  key->fs.nr_cbufs_for_fragcolor);
      }

      NIR_PASS(_, s, pan_nir_lower_framebuffer, key->fs.rt_formats,
               pan_raw_format_mask_midgard(key->fs.rt_formats), 0,
               midgard_get_quirks(dev->model->gpu_prod_id) & MIDGARD_BROKEN_BLEND_LOADS);
   }

   if (s->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, s, panfrost_nir_lower_fs_viewport, &out->sysvals);

   /* Lower resource indices */
   if (!res_indices_lowered)
      NIR_PASS(_, s, panfrost_nir_lower_res_indices, dev->arch);

   pan_postprocess_nir(s, &inputs, &out->info);

   if (s->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, s, nir_inline_sysval,
               nir_intrinsic_load_noperspective_varyings_pan,
               key->vs.noperspective_varyings);
   }

   if (dev->arch >= 9 && mesa_shader_stage_is_compute(s->info.stage)) {
      out->info.cs.allow_merging_workgroups = valhall_can_merge_workgroups(s);

      const struct pan_kmod_dev_props *props = &dev->kmod.dev->props;
      uint64_t wg_threads =
         s->info.workgroup_size_variable
            ? props->max_threads_per_wg
            : (uint64_t)s->info.workgroup_size[0] *
              s->info.workgroup_size[1] * s->info.workgroup_size[2];
      if (wg_threads > pan_compute_max_threads_per_core(props, 64))
         inputs.force_half_regs = true;
   }

   NIR_PASS(_, s, panfrost_nir_lower_sysvals, dev->arch, &out->sysvals);

   if (dev->arch >= 10 && s->info.stage == MESA_SHADER_VERTEX &&
       s->info.has_transform_feedback_varyings) {
      NIR_PASS(_, s, panfrost_nir_lower_xfb_indexed_inputs, &out->sysvals);
   }

   if (s->info.stage == MESA_SHADER_VERTEX &&
       s->info.has_transform_feedback_varyings) {
      NIR_PASS(_, s, panfrost_nir_guard_xfb_bounds, &out->sysvals);
   }

   /* For now, we only allow pushing the default UBO 0, and the sysval UBO (if
    * present). Both of these are mapped on the CPU, but other UBOs are not.
    * When we switch to pushing UBOs with a compute kernel (or CSF instructions)
    * we can relax this. */
   assert(s->info.first_ubo_is_default_ubo);
   inputs.fau.pushable_ubos = BITFIELD_BIT(0);

   if (out->sysvals.sysval_count != 0) {
      inputs.fau.pushable_ubos |= BITFIELD_BIT(PAN_UBO_SYSVALS);
   }

   inputs.fau.promote_immediates = true;

   if (dev->arch >= 9) {
      /* Always enable this for GL, it avoids crashes when using unbound
       * resources. */
      inputs.robust_descriptors = true;
   }

   out->binary = UTIL_DYNARRAY_INIT;
   screen->vtbl.compile_shader(s, &inputs, &out->binary, &out->info);

   /* Report stats only if we really got the shader compiled */
   if (out->binary.size > 0) {
      if (s->info.stage == MESA_SHADER_VERTEX &&
          out->info.vs.secondary_offset) {
         pan_stats_util_debug(dbg, "MESA_SHADER_POSITION",
                              &out->info.stats);
         pan_stats_util_debug(dbg, "MESA_SHADER_VERTEX",
                              &out->info.stats_idvs_varying);
      } else {
         pan_stats_util_debug(dbg, mesa_shader_stage_name(s->info.stage),
                              &out->info.stats);
      }
   }

   assert(req_local_mem >= out->info.wls_size);
   out->info.wls_size = req_local_mem;

   /* In both clone and tgsi_to_nir paths, the shader is ralloc'd against
    * a NULL context
    */
   ralloc_free(s);
}

static void
panfrost_shader_upload(struct panfrost_screen *screen,
                       struct panfrost_pool *shader_pool,
                       struct panfrost_pool *desc_pool,
                       struct panfrost_compiled_shader *state,
                       struct panfrost_shader_binary *res)
{
   state->info = res->info;
   state->sysvals = res->sysvals;

   if (res->binary.size) {
      state->bin = panfrost_pool_take_ref(
         shader_pool,
         pan_pool_upload_aligned(&shader_pool->base, res->binary.data,
                                 res->binary.size, 128));
   }

   util_dynarray_fini(&res->binary);

   /* Don't upload RSD for fragment shaders since they need draw-time
    * merging for e.g. depth/stencil/alpha. RSDs are replaced by simpler
    * shader program descriptors on Valhall, which can be preuploaded even
    * for fragment shaders. */
   bool upload =
      state->info.stage != MESA_SHADER_FRAGMENT || screen->dev.arch > 7;
   screen->vtbl.prepare_shader(state, desc_pool, upload);

   panfrost_analyze_sysvals(state);
}

static void
panfrost_shader_get(struct pipe_screen *pscreen,
                    struct panfrost_pool *shader_pool,
                    struct panfrost_pool *desc_pool,
                    struct panfrost_uncompiled_shader *uncompiled,
                    struct util_debug_callback *dbg,
                    struct panfrost_compiled_shader *state,
                    unsigned req_local_mem)
{
   struct panfrost_screen *screen = pan_screen(pscreen);

   struct panfrost_shader_binary res = {0};

   /* Try to retrieve the variant from the disk cache. If that fails,
    * compile a new variant and store in the disk cache for later reuse.
    */
   if (!panfrost_disk_cache_retrieve(screen->disk_cache, uncompiled,
                                     &state->key, &res)) {

      /* Only use the varying_layout for FS if the key agrees */
      const struct pan_varying_layout *layout = &uncompiled->vs_varying_layout;
      if (uncompiled->nir->info.stage == MESA_SHADER_FRAGMENT) {
         layout = &state->key.fs.vs_varying_layout;
         if (!layout->known)
            layout = NULL;
      }
      panfrost_shader_compile(screen, nir_shader_clone(NULL, uncompiled->nir),
                              dbg, layout, &state->key, req_local_mem, false,
                              &res);

      panfrost_disk_cache_store(screen->disk_cache, uncompiled, &state->key,
                                &res);
   }

   panfrost_shader_upload(screen, shader_pool, desc_pool, state, &res);
}

static nir_def *
load_gs_params_addr(nir_builder *b, void *data)
{
   return nir_load_push_constant(b, 1, 64, nir_imm_int(b, 0),
                                 .base = PAN_GS_SYSVAL_PARAMS_BASE,
                                 .range = 8);
}

static nir_def *
load_gs_out_buf_addr(nir_builder *b, void *data)
{
   return nir_load_push_constant(b, 1, 64, nir_imm_int(b, 0),
                                 .base = PAN_GS_SYSVAL_OUT_BUF_BASE,
                                 .range = 8);
}

#define PAN_TESS_PATCH_SHIFT 13
static_assert(POLY_TES_PATCH_ID_STRIDE == (1u << PAN_TESS_PATCH_SHIFT),
              "Tessellation patch ID mismatch");

static const struct pan_nir_tess_options tess_options = {
   .callbacks.load_params_addr = load_gs_params_addr,
   .patch_id_shift = PAN_TESS_PATCH_SHIFT,
};

static const struct pan_nir_gs_options gs_options = {
   .callbacks = {
      .load_params_addr = load_gs_params_addr,
      .load_gs_out_buf_addr = load_gs_out_buf_addr,
   },
   .has_tessellation = true,
   .tess_index_buf_off_B = offsetof(struct pan_tess_params, poly.index_buffer),
   .tess_patches_per_inst_off_B =
      offsetof(struct pan_tess_params, poly.patches_per_instance),
   .tess_prim_id_shift = PAN_TESS_PATCH_SHIFT,
};

static void
panfrost_compile_gs_cs(struct panfrost_context *ctx, nir_shader *nir,
                       struct panfrost_compiled_shader *prog)
{
   struct panfrost_screen *screen = pan_screen(ctx->base.screen);
   bool from_vs = nir->info.stage == MESA_SHADER_VERTEX;
   uint64_t attributes = from_vs ? nir->info.inputs_read : 0;
   unsigned local_size = nir->info.stage == MESA_SHADER_TESS_CTRL
                            ? nir->info.tess.tcs_vertices_out : 64;

   nir->info.stage = MESA_SHADER_COMPUTE;
   nir->info.next_stage = MESA_SHADER_NONE;
   nir->options = screen->base.nir_options[MESA_SHADER_COMPUTE];
   memset(&nir->info.cs, 0, sizeof(nir->info.cs));
   nir->info.workgroup_size[0] = local_size;
   nir->info.workgroup_size[1] = 1;
   nir->info.workgroup_size[2] = 1;
   nir->info.workgroup_size_variable = false;
   if (!nir->info.num_ubos)
      nir->info.first_ubo_is_default_ubo = true;
   BITSET_SET(nir->info.system_values_read, SYSTEM_VALUE_GLOBAL_INVOCATION_ID);
   nir->info.inputs_read = 0;
   nir->info.outputs_written = 0;
   nir->info.outputs_read = 0;
   nir->info.patch_inputs_read = 0;
   nir->info.patch_outputs_written = 0;
   nir->info.inputs_read_indirectly = 0;
   nir->info.outputs_written_indirectly = 0;
   nir->info.clip_distance_array_size = 0;
   nir->info.cull_distance_array_size = 0;
   nir->info.writes_memory = true;
   nir->info.has_transform_feedback_varyings = false;
   memset(nir->info.xfb_stride, 0, sizeof(nir->info.xfb_stride));
   ralloc_free(nir->xfb_info);
   nir->xfb_info = NULL;
   nir->num_inputs = nir->num_outputs = 0;

   const nir_lower_compute_system_values_options opts = {0};
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_lower_compute_system_values, &opts);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_in | nir_var_shader_out | nir_var_function_temp,
            NULL);
   NIR_PASS(_, nir, nir_opt_constant_folding);

   struct panfrost_shader_binary res = {0};
   panfrost_shader_compile(screen, nir, &ctx->base.debug, NULL, &prog->key, 0,
                           from_vs, &res);
   if (from_vs) {
      res.info.attributes_read = attributes;
      res.info.attributes_read_count = util_bitcount64(attributes);
      res.info.attribute_count += res.info.attributes_read_count;
   }
   panfrost_shader_upload(screen, &ctx->shaders, &ctx->descs, prog, &res);
}

struct panfrost_compiled_shader *
panfrost_get_vs_gs_in(struct panfrost_context *ctx)
{
   struct panfrost_uncompiled_shader *vs = ctx->uncompiled[MESA_SHADER_VERTEX];
   if (!vs)
      return NULL;

   simple_mtx_lock(&vs->lock);
   if (!vs->vs_gs_in) {
      struct panfrost_device *dev = pan_device(ctx->base.screen);
      struct pan_nir_gs_options opts = gs_options;
      opts.rewrite_per_instance_load_attr_pan = dev->arch >= 10;

      nir_shader *nir = nir_shader_clone(NULL, vs->nir);
      NIR_PASS(_, nir, panfrost_nir_lower_res_indices, dev->arch);
      NIR_PASS(_, nir, pan_nir_lower_vs_inputs);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, pan_nir_lower_vs_to_gs_in_cs, &opts,
               &vs->vs_gs_outputs_mask);

      vs->vs_gs_in = rzalloc(vs, struct panfrost_compiled_shader);
      panfrost_compile_gs_cs(ctx, nir, vs->vs_gs_in);
   }
   struct panfrost_compiled_shader *prog = vs->vs_gs_in;
   simple_mtx_unlock(&vs->lock);
   return prog;
}

static nir_shader *
build_passthrough_tcs(struct panfrost_context *ctx, uint64_t mask,
                      unsigned vertices)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_TESS_CTRL, ctx->base.screen->nir_options[MESA_SHADER_TESS_CTRL],
      "Panfrost passthrough TCS");
   b.shader->info.io_lowered = true;
   b.shader->info.tess.tcs_vertices_out = vertices;
   nir_def *id = nir_load_invocation_id(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   u_foreach_bit64(loc, mask) {
      nir_io_semantics sem = {.location = loc, .num_slots = 1};
      nir_def *v = nir_load_per_vertex_input(
         &b, 4, 32, id, zero, .base = b.shader->num_inputs++,
         .dest_type = nir_type_uint32, .io_semantics = sem);
      nir_store_per_vertex_output(&b, v, id, zero,
                                  .base = b.shader->num_outputs++,
                                  .src_type = nir_type_uint32,
                                  .io_semantics = sem, .write_mask = 0xf);
   }

   nir_push_if(&b, nir_ieq_imm(&b, id, 0));
   nir_store_output(&b, nir_load_tess_level_outer_default(&b), zero,
                    .base = b.shader->num_outputs++, .write_mask = 0xf,
                    .src_type = nir_type_float32,
                    .io_semantics.location = VARYING_SLOT_TESS_LEVEL_OUTER);
   nir_store_output(&b, nir_load_tess_level_inner_default(&b), zero,
                    .base = b.shader->num_outputs++, .write_mask = 3,
                    .src_type = nir_type_float32,
                    .io_semantics.location = VARYING_SLOT_TESS_LEVEL_INNER);
   nir_pop_if(&b, NULL);
   return b.shader;
}

struct panfrost_tcs_compiled *
panfrost_get_tcs_compiled(struct panfrost_context *ctx)
{
   struct panfrost_uncompiled_shader *tcs = ctx->uncompiled[MESA_SHADER_TESS_CTRL];
   struct panfrost_uncompiled_shader *so = tcs ?: ctx->uncompiled[MESA_SHADER_VERTEX];
   unsigned vertices = tcs ? tcs->nir->info.tess.tcs_vertices_out
                           : ctx->patch_vertices;
   if (!so || !vertices || vertices > PAN_MAX_PATCH_VERTICES)
      return NULL;

   simple_mtx_lock(&so->lock);
   struct panfrost_tcs_compiled *prog = so->tcs_compiled;
   while (prog && prog->vertices_out != vertices)
      prog = prog->next;
   if (!prog) {
      nir_shader *nir = tcs ? nir_shader_clone(NULL, so->nir)
         : build_passthrough_tcs(ctx, so->vs_gs_outputs_mask, vertices);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      prog = rzalloc(so, struct panfrost_tcs_compiled);
      prog->vertices_out = vertices;
      pan_nir_tess_collect_tcs_outputs(nir, &prog->outputs);
      prog->stride_el = ALIGN_POT(poly_tcs_out_stride_el(
         prog->outputs.nr_patch_out, vertices, prog->outputs.per_vtx_mask), 4);
      NIR_PASS(_, nir, pan_nir_lower_tcs_to_cs, &tess_options,
               prog->outputs.per_vtx_mask, prog->outputs.nr_patch_out,
               prog->stride_el, vertices);
      prog->cs = rzalloc(prog, struct panfrost_compiled_shader);
      panfrost_compile_gs_cs(ctx, nir, prog->cs);
      prog->next = so->tcs_compiled;
      so->tcs_compiled = prog;
   }
   simple_mtx_unlock(&so->lock);
   return prog;
}

static void
panfrost_gs_collect_xfb(struct panfrost_gs_compiled *gs,
                        const nir_xfb_info *xfb)
{
   if (!xfb)
      return;

   gs->xfb_buffers_written = xfb->buffers_written;
   for (unsigned i = 0; i < PAN_GS_MAX_XFB_BUFFERS; i++) {
      unsigned stream = xfb->buffer_to_stream[i];
      if ((xfb->buffers_written & BITFIELD_BIT(i)) &&
          stream < PAN_GS_MAX_XFB_STREAMS)
         gs->xfb_stream_buffers[stream] |= BITFIELD_BIT(i);
      gs->xfb_strides[i] = xfb->buffers[i].stride;
   }

   if (!xfb->output_count)
      return;

   unsigned max_copies = xfb->output_count * PAN_GS_MAX_XFB_COPIES_PER_OUTPUT;
   gs->xfb_copies = rzalloc_array(gs, struct pan_gs_xfb_copy, max_copies);
   gs->xfb_copy_count = pan_gs_build_xfb_copies(
      xfb, gs->outputs_mask, PAN_GS_MAX_XFB_STREAMS, gs->xfb_copies);
}

static void
panfrost_gs_collect_info(struct panfrost_gs_compiled *gs, nir_shader *nir)
{
   pan_nir_gs_collect_outputs(nir, 0, &gs->out_info);
   const uint64_t mask = gs->out_info.outputs_mask;
   gs->outputs_mask = mask;
   gs->out_stride_B = util_bitcount64(mask) * 16;
   if (nir->info.stage == MESA_SHADER_GEOMETRY) {
      gs->vertices_out = nir->info.gs.vertices_out;
      gs->invocations = MAX2(nir->info.gs.invocations, 1);
      gs->input_prim = nir->info.gs.input_primitive;
      gs->output_prim = nir->info.gs.output_primitive;
      gs->reduced_out_prim = u_reduced_prim(gs->output_prim);
      gs->active_stream_mask = nir->info.gs.active_stream_mask ?: 1;
   } else {
      gs->reduced_out_prim = nir->info.tess.point_mode ? MESA_PRIM_POINTS :
         nir->info.tess._primitive_mode == TESS_PRIMITIVE_ISOLINES
            ? MESA_PRIM_LINES : MESA_PRIM_TRIANGLES;
   }
   gs->clip_dist_count = MIN2(nir->info.clip_distance_array_size, 8);
   gs->cull_dist_count = MIN2(nir->info.cull_distance_array_size, 8);
   gs->writes_viewport = mask & VARYING_BIT_VIEWPORT;
   gs->writes_layer = mask & VARYING_BIT_LAYER;
   gs->writes_psiz = mask & VARYING_BIT_PSIZ;
   gs->writes_prim_id = mask & VARYING_BIT_PRIMITIVE_ID;

   gs->pos_slot_off = pan_gs_slot_byte_offset(mask, VARYING_SLOT_POS) / 16;
   gs->vp_slot_off = UINT8_MAX;
   if (gs->writes_viewport)
      gs->vp_slot_off =
         pan_gs_slot_byte_offset(mask, VARYING_SLOT_VIEWPORT) / 16;

   gs->cull_slot_off = UINT8_MAX;
   if (gs->cull_dist_count) {
      if (mask & VARYING_BIT_CULL_DIST0) {
         gs->cull_slot_off =
            pan_gs_slot_byte_offset(mask, VARYING_SLOT_CULL_DIST0) / 16;
      } else if (mask & VARYING_BIT_CLIP_DIST0) {
         gs->cull_slot_off =
            pan_gs_slot_byte_offset(mask, VARYING_SLOT_CLIP_DIST0) / 16;
         gs->cull_in_clip_slot = true;
      }
   }

   panfrost_gs_collect_xfb(gs, nir->xfb_info);
}

static nir_def *
load_tes_out_buf_addr(nir_builder *b, void *data)
{
   nir_def *params = load_gs_params_addr(b, data);
   return nir_load_global(
      b, 1, 64,
      nir_iadd_imm(b, params, offsetof(struct pan_tess_params, tes_out_buf_addr)),
      .align_mul = 8);
}

static void
panfrost_compile_rast_vs(struct panfrost_context *ctx,
                         struct panfrost_gs_compiled *gs, nir_shader *nir,
                         uint32_t noperspective_varyings)
{
   struct panfrost_screen *screen = pan_screen(ctx->base.screen);
   nir->info.first_ubo_is_default_ubo = true;
   NIR_PASS(_, nir, panfrost_nir_lower_cull_distance_vs);
   pan_varying_collect_formats(&gs->rast_varying_layout, nir, screen->dev.arch);
   pan_build_varying_layout_compact(&gs->rast_varying_layout, nir,
                                    screen->dev.arch);

   gs->gs_rast = rzalloc(gs, struct panfrost_compiled_shader);
   gs->gs_rast->key.vs.noperspective_varyings = noperspective_varyings;
   struct panfrost_shader_binary res = {0};
   panfrost_shader_compile(screen, nir, &ctx->base.debug,
                           &gs->rast_varying_layout, &gs->gs_rast->key, 0,
                           false, &res);
   panfrost_shader_upload(screen, &ctx->shaders, &ctx->descs, gs->gs_rast,
                          &res);
}

static void
panfrost_compile_gs_rast(struct panfrost_context *ctx,
                         struct panfrost_gs_compiled *gs,
                         uint32_t noperspective_varyings)
{
   struct panfrost_screen *screen = pan_screen(ctx->base.screen);
   struct pan_nir_gs_callbacks callbacks = gs_options.callbacks;
   if (gs->tes_as_cs)
      callbacks.load_gs_out_buf_addr = load_tes_out_buf_addr;
   nir_shader *nir = pan_nir_build_gs_rast_vs(
      screen->base.nir_options[MESA_SHADER_VERTEX], &callbacks,
      "panfrost_gs_rast_vs", &gs->out_info, gs->out_stride_B,
      gs->clip_dist_count, gs->cull_dist_count, gs->writes_psiz,
      gs->writes_layer, gs->writes_prim_id, false);
   pan_preprocess_nir(nir, screen->dev.arch);
   panfrost_compile_rast_vs(ctx, gs, nir, noperspective_varyings);
}

static struct panfrost_gs_compiled *
panfrost_get_gs_for_shader(struct panfrost_context *ctx,
                           struct panfrost_uncompiled_shader *so,
                           const struct panfrost_uncompiled_shader *fs)
{
   if (!so)
      return NULL;

   uint32_t noperspective = fs ? fs->noperspective_varyings : 0;
   simple_mtx_lock(&so->lock);
   struct panfrost_gs_compiled *gs = so->gs_compiled;
   if (!gs) {
      gs = rzalloc(so, struct panfrost_gs_compiled);
      nir_shader *nir = nir_shader_clone(NULL, so->nir);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      panfrost_gs_collect_info(gs, nir);
      unsigned max_prims =
         pan_gs_decomposed_prims_upper(gs->output_prim, gs->vertices_out);
      NIR_PASS(_, nir, pan_nir_lower_gs_to_cs, &gs_options, gs->outputs_mask,
               gs->out_stride_B, gs->vertices_out, max_prims, gs->output_prim,
               gs->invocations, gs->active_stream_mask);
      gs->gs_cs = rzalloc(gs, struct panfrost_compiled_shader);
      gs->gs_cs->stream_output = so->stream_output;
      panfrost_compile_gs_cs(ctx, nir, gs->gs_cs);
      panfrost_compile_gs_rast(ctx, gs, noperspective);
      so->gs_compiled = gs;
   } else {
      while (gs->gs_rast->key.vs.noperspective_varyings != noperspective) {
         if (!gs->next) {
            gs->next = ralloc_memdup(so, gs, sizeof(*gs));
            panfrost_compile_gs_rast(ctx, gs->next, noperspective);
         }
         gs = gs->next;
      }
   }
   simple_mtx_unlock(&so->lock);
   return gs;
}

struct panfrost_gs_compiled *
panfrost_get_gs_compiled(struct panfrost_context *ctx)
{
   return panfrost_get_gs_for_shader(ctx, ctx->uncompiled[MESA_SHADER_GEOMETRY],
                                     ctx->uncompiled[MESA_SHADER_FRAGMENT]);
}

struct panfrost_gs_compiled *
panfrost_get_tes_compiled(struct panfrost_context *ctx)
{
   struct panfrost_uncompiled_shader *so = ctx->uncompiled[MESA_SHADER_TESS_EVAL];
   if (!so)
      return NULL;

   const struct panfrost_uncompiled_shader *fs = ctx->uncompiled[MESA_SHADER_FRAGMENT];
   uint32_t noperspective = fs ? fs->noperspective_varyings : 0;
   const struct pipe_rasterizer_state *rast = (void *)ctx->rasterizer;
   const shader_info *info = &so->nir->info;
   simple_mtx_lock(&so->lock);
   if (!so->gs_compiled) {
      nir_shader *nir = nir_shader_clone(NULL, so->nir);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      so->gs_compiled = rzalloc(so, struct panfrost_gs_compiled);
      panfrost_gs_collect_info(so->gs_compiled, nir);
      ralloc_free(nir);
   }

   struct panfrost_gs_compiled *first = so->gs_compiled;
   bool discard = rast->rasterizer_discard || rast->rasterization_stream;
   bool compact = !discard &&
      (first->writes_viewport || first->cull_dist_count ||
       (first->reduced_out_prim == MESA_PRIM_TRIANGLES &&
        rast->fill_front != PIPE_POLYGON_MODE_FILL));
   bool use_tes_cs = ctx->uncompiled[MESA_SHADER_GEOMETRY] || compact ||
                     (ctx->streamout.num_targets && first->xfb_copy_count) ||
                     ((discard || first->reduced_out_prim == MESA_PRIM_POINTS) &&
                      info->writes_memory);
   enum tess_primitive_mode mode = info->tess._primitive_mode;
   if (use_tes_cs && !first->gs_cs) {
      nir_shader *nir = nir_shader_clone(NULL, so->nir);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, pan_nir_lower_tes, &tess_options, false, mode,
               first->outputs_mask, first->out_stride_B);
      first->gs_cs = rzalloc(first, struct panfrost_compiled_shader);
      first->gs_cs->stream_output = so->stream_output;
      panfrost_compile_gs_cs(ctx, nir, first->gs_cs);
   }

   struct panfrost_gs_compiled *tes = first;
   while (tes->gs_rast &&
          (tes->gs_rast->key.vs.noperspective_varyings != noperspective ||
           tes->tes_as_cs != use_tes_cs)) {
      if (!tes->next) {
         tes->next = ralloc_memdup(so, first, sizeof(*first));
         tes->next->next = NULL;
         tes->next->gs_rast = NULL;
         memset(&tes->next->rast_varying_layout, 0,
                sizeof(tes->next->rast_varying_layout));
      }
      tes = tes->next;
   }
   if (!tes->gs_rast) {
      tes->tes_as_cs = use_tes_cs;
      if (use_tes_cs) {
         panfrost_compile_gs_rast(ctx, tes, noperspective);
      } else {
         nir_shader *nir = nir_shader_clone(NULL, so->nir);
         NIR_PASS(_, nir, nir_opt_constant_folding);
         NIR_PASS(_, nir, pan_nir_remove_xfb);
         NIR_PASS(_, nir, pan_nir_lower_tes, &tess_options, true, mode, 0, 0);
         nir->info.stage = MESA_SHADER_VERTEX;
         nir->info.next_stage = MESA_SHADER_FRAGMENT;
         nir->options = ctx->base.screen->nir_options[MESA_SHADER_VERTEX];
         memset(&nir->info.vs, 0, sizeof(nir->info.vs));
         nir->info.inputs_read = nir->info.inputs_read_indirectly = 0;
         nir->info.patch_inputs_read = 0;
         nir->num_inputs = 0;
         NIR_PASS(_, nir, nir_opt_dce);
         nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
         panfrost_compile_rast_vs(ctx, tes, nir, noperspective);
      }
   }
   simple_mtx_unlock(&so->lock);
   return tes;
}

static void
panfrost_build_vs_key(struct panfrost_context *ctx,
                      struct panfrost_vs_key *key,
                      struct panfrost_uncompiled_shader *uncompiled)
{
   struct panfrost_uncompiled_shader *fs = ctx->uncompiled[MESA_SHADER_FRAGMENT];

   assert(fs != NULL && "too early");
   key->noperspective_varyings = fs->noperspective_varyings;
}

static void
panfrost_build_fs_key(struct panfrost_context *ctx,
                      struct panfrost_fs_key *key,
                      struct panfrost_uncompiled_shader *uncompiled)
{
   const nir_shader *nir = uncompiled->nir;

   struct panfrost_device *dev = pan_device(ctx->base.screen);
   struct pipe_framebuffer_state *fb = &ctx->pipe_framebuffer;
   struct pipe_rasterizer_state *rast = (void *)ctx->rasterizer;
   struct panfrost_gs_compiled *gs = panfrost_get_gs_compiled(ctx);
   enum mesa_prim prim = gs ? gs->reduced_out_prim : ctx->active_prim;

   /* gl_FragColor lowering needs the number of colour buffers */
   if (uncompiled->fragcolor_lowered) {
      key->nr_cbufs_for_fragcolor = fb->nr_cbufs;
   }

   /* Point sprite lowering needed on Bifrost and newer */
   if (dev->arch >= 6 && rast && prim == MESA_PRIM_POINTS) {
      key->sprite_coord_enable = rast->sprite_coord_enable;
   }

   /* User clip plane & cull distance lowering */
   if (rast) {
      key->clip_plane_enable = rast->clip_plane_enable;

      if (u_reduced_prim(prim) == MESA_PRIM_LINES)
         key->line_smooth = rast->line_smooth;
   }

   if (!gs && ctx->uncompiled[MESA_SHADER_TESS_EVAL] && ctx->active_rast_vs) {
      key->vs_varying_layout = ctx->active_rast_vs->info.varyings.formats;
   } else if (gs) {
      key->cull_distance_size = gs->cull_dist_count;
      key->vs_varying_layout = gs->rast_varying_layout;
   } else {
      if (dev->arch >= 6 && ctx->uncompiled[MESA_SHADER_VERTEX])
         key->cull_distance_size =
            ctx->uncompiled[MESA_SHADER_VERTEX]->cull_distance_size;

      if (!key->clip_plane_enable && !key->cull_distance_size)
         key->vs_varying_layout = uncompiled->vs_varying_layout;
   }

   if (dev->arch <= 5) {
      u_foreach_bit(i, (nir->info.outputs_read >> FRAG_RESULT_DATA0)) {
         enum pipe_format fmt = PIPE_FORMAT_R8G8B8A8_UNORM;

         if ((fb->nr_cbufs > i) && fb->cbufs[i].texture)
            fmt = fb->cbufs[i].format;

         if (pan_blendable_formats_v6[fmt].internal)
            fmt = PIPE_FORMAT_NONE;

         key->rt_formats[i] = fmt;
      }
   }
}

static void
panfrost_build_key(struct panfrost_context *ctx,
                   struct panfrost_shader_key *key,
                   struct panfrost_uncompiled_shader *uncompiled)
{
   const nir_shader *nir = uncompiled->nir;

   switch (nir->info.stage) {
   case MESA_SHADER_VERTEX:
      panfrost_build_vs_key(ctx, &key->vs, uncompiled);
      break;
   case MESA_SHADER_FRAGMENT:
      panfrost_build_fs_key(ctx, &key->fs, uncompiled);
      break;
   default:
      break;
   }
}

static struct panfrost_compiled_shader *
panfrost_new_variant_locked(struct panfrost_context *ctx,
                            struct panfrost_uncompiled_shader *uncompiled,
                            struct panfrost_shader_key *key)
{
   struct panfrost_device *dev = pan_device(ctx->base.screen);
   struct panfrost_compiled_shader *prog = panfrost_alloc_variant(uncompiled);

   *prog = (struct panfrost_compiled_shader){
      .key = *key,
      .stream_output = uncompiled->stream_output,
   };

   panfrost_shader_get(ctx->base.screen, &ctx->shaders, &ctx->descs, uncompiled,
                       &ctx->base.debug, prog, 0);

   prog->earlyzs = pan_earlyzs_analyze(&prog->info, dev->arch);

   return prog;
}

static void
panfrost_bind_shader_state(struct pipe_context *pctx, void *hwcso,
                           mesa_shader_stage type)
{
   struct panfrost_context *ctx = pan_context(pctx);
   ctx->uncompiled[type] = hwcso;
   ctx->prog[type] = NULL;

   ctx->dirty |= PAN_DIRTY_TLS_SIZE;
   ctx->dirty_shader[type] |= PAN_DIRTY_STAGE_SHADER;

   if (hwcso)
      panfrost_update_shader_variant(ctx, type);
}

static bool
panfrost_defer_shader_variant(const nir_shader *nir)
{
   return nir->info.stage == MESA_SHADER_TESS_CTRL ||
          nir->info.stage == MESA_SHADER_TESS_EVAL ||
          (nir->info.stage == MESA_SHADER_VERTEX &&
           (nir->info.next_stage == MESA_SHADER_TESS_CTRL ||
            nir->info.next_stage == MESA_SHADER_TESS_EVAL ||
            nir->info.next_stage == MESA_SHADER_GEOMETRY));
}

void
panfrost_update_shader_variant(struct panfrost_context *ctx,
                               mesa_shader_stage type)
{
   /* No shader variants for compute */
   if (type == MESA_SHADER_COMPUTE)
      return;

   /* We need linking information, defer this */
   if ((type == MESA_SHADER_FRAGMENT && !ctx->uncompiled[MESA_SHADER_VERTEX]) ||
       (type == MESA_SHADER_VERTEX && !ctx->uncompiled[MESA_SHADER_FRAGMENT]))
      return;

   /* Also defer, happens with GALLIUM_HUD */
   if (!ctx->uncompiled[type])
      return;

   if (panfrost_defer_shader_variant(ctx->uncompiled[type]->nir))
      return;

   if (type == MESA_SHADER_GEOMETRY) {
      struct panfrost_gs_compiled *gs = panfrost_get_gs_compiled(ctx);
      if (ctx->prog[type] != gs->gs_rast) {
         ctx->prog[type] = gs->gs_rast;
         ctx->dirty_shader[type] |= PAN_DIRTY_STAGE_SHADER;
         ctx->dirty_shader[MESA_SHADER_VERTEX] |= PAN_DIRTY_STAGE_SHADER;
         ctx->dirty |= PAN_DIRTY_TLS_SIZE;
      }
      return;
   }

   /* Match the appropriate variant */
   struct panfrost_uncompiled_shader *uncompiled = ctx->uncompiled[type];
   struct panfrost_compiled_shader *compiled = NULL;

   simple_mtx_lock(&uncompiled->lock);

   struct panfrost_shader_key key = {0};
   panfrost_build_key(ctx, &key, uncompiled);

   util_dynarray_foreach(&uncompiled->variants, struct panfrost_compiled_shader,
                         so) {
      if (memcmp(&key, &so->key, sizeof(key)) == 0) {
         compiled = so;
         break;
      }
   }

   if (compiled == NULL)
      compiled = panfrost_new_variant_locked(ctx, uncompiled, &key);

   if (ctx->prog[type] != compiled) {
      ctx->prog[type] = compiled;
      ctx->dirty_shader[type] |= PAN_DIRTY_STAGE_SHADER;
      ctx->dirty |= PAN_DIRTY_TLS_SIZE;
   }

   simple_mtx_unlock(&uncompiled->lock);
}

static void
panfrost_bind_vs_state(struct pipe_context *pctx, void *hwcso)
{
   panfrost_bind_shader_state(pctx, hwcso, MESA_SHADER_VERTEX);

   /* Fragment shaders are linked with vertex shaders */
   struct panfrost_context *ctx = pan_context(pctx);
   panfrost_update_shader_variant(ctx, MESA_SHADER_FRAGMENT);
}

static void
panfrost_bind_tcs_state(struct pipe_context *pctx, void *hwcso)
{
   panfrost_bind_shader_state(pctx, hwcso, MESA_SHADER_TESS_CTRL);
}

static void
panfrost_bind_tes_state(struct pipe_context *pctx, void *hwcso)
{
   panfrost_bind_shader_state(pctx, hwcso, MESA_SHADER_TESS_EVAL);
   struct panfrost_context *ctx = pan_context(pctx);
   ctx->dirty_shader[MESA_SHADER_VERTEX] |= PAN_DIRTY_STAGE_SHADER;
   ctx->dirty_shader[MESA_SHADER_FRAGMENT] |= PAN_DIRTY_STAGE_SHADER;
   ctx->dirty |= PAN_DIRTY_RASTERIZER;
}

static void
panfrost_bind_gs_state(struct pipe_context *pctx, void *hwcso)
{
   struct panfrost_context *ctx = pan_context(pctx);

   if (ctx->uncompiled[MESA_SHADER_GEOMETRY] == hwcso)
      return;

   panfrost_bind_shader_state(pctx, hwcso, MESA_SHADER_GEOMETRY);
   ctx->dirty_shader[MESA_SHADER_FRAGMENT] |= PAN_DIRTY_STAGE_SHADER;
   ctx->dirty_shader[MESA_SHADER_VERTEX] |= PAN_DIRTY_STAGE_SHADER;
   panfrost_update_shader_variant(ctx, MESA_SHADER_FRAGMENT);
}

static void
panfrost_bind_fs_state(struct pipe_context *pctx, void *hwcso)
{
   panfrost_bind_shader_state(pctx, hwcso, MESA_SHADER_FRAGMENT);

   /* Vertex shaders are linked with fragment shaders */
   struct panfrost_context *ctx = pan_context(pctx);
   panfrost_update_shader_variant(ctx, MESA_SHADER_VERTEX);
   panfrost_update_shader_variant(ctx, MESA_SHADER_GEOMETRY);
}

static unsigned
glsl_type_size(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static struct panfrost_shader_key
panfrost_default_shader_key(struct panfrost_uncompiled_shader *so)
{
   struct panfrost_shader_key key = {0};

   if (so->nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* gl_FragColor lowering needs the number of colour buffers on desktop
      * GL, where it acts as an implicit broadcast to all colour buffers.
      *
      * However, gl_FragColor is a legacy feature, so assume that if
      * gl_FragColor is used, there is only a single render target. The
      * implicit broadcast is neither especially useful nor required by GLES.
      */
      if (so->fragcolor_lowered)
         key.fs.nr_cbufs_for_fragcolor = 1;

      key.fs.vs_varying_layout = so->vs_varying_layout;
   }

   return key;
}

static void *
panfrost_create_shader_state(struct pipe_context *pctx,
                             const struct pipe_shader_state *cso)
{
   PAN_TRACE_FUNC(PAN_TRACE_GL_SHADER);

   nir_shader *nir = (cso->type == PIPE_SHADER_IR_TGSI)
                        ? tgsi_to_nir(cso->tokens, pctx->screen, false)
                        : cso->ir.nir;

   if (pctx->screen->caps.glsl_feature_level >= 410 &&
       !nir_is_denorm_preserve(nir->info.float_controls_execution_mode, 32))
      nir->info.float_controls_execution_mode |=
         FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO_FP32;

   struct panfrost_uncompiled_shader *so = panfrost_alloc_shader(nir);

   /* The driver gets ownership of the nir_shader for graphics. The NIR is
    * ralloc'd. Free the NIR when we free the uncompiled shader.
    */
   ralloc_steal(so, nir);

   so->stream_output = cso->stream_output;
   so->nir = nir;

   /* PLS lowering is not taken care of by glsl_to_nir(), so do it here. */
   if (nir->info.stage == MESA_SHADER_FRAGMENT &&
       nir->info.fs.accesses_pixel_local_storage) {
      /* Try to optimize the case where inout PLS vars are never
       * read/written to. Needs to be called before
       * nir_lower_io_vars_to_temporaries() because the copy_derefs
       * inserted there prevent us from detecting PLS usage.
       */
      NIR_PASS(_, nir, nir_downgrade_pls_vars);

      /* Lower PLS vars to temporaries before we lower IOs. */
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
               nir_shader_get_entrypoint(nir), nir_var_any_pixel_local);

      /* We need to lower all the copy_deref's introduced by lower_io_to-
       * _temporaries before calling nir_lower_io.
       */
      NIR_PASS(_, nir, nir_split_var_copies);
      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);

      /* Lower all PLS IOs. */
      NIR_PASS(_, nir, nir_lower_io, nir_var_any_pixel_local, glsl_type_size,
               0);

      /* Lower and remove dead derefs and variables to clean up the IR. */
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);

      /* Re-run gather_info() to get the latest accesses_pixel_local_storage
       * state.
       */
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   }

   struct panfrost_device *dev = pan_device(pctx->screen);

   if (nir->info.stage == MESA_SHADER_FRAGMENT &&
       nir->info.outputs_written & BITFIELD_BIT(FRAG_RESULT_COLOR)) {
      /* Bifrost and newer handle gl_FragColor in the backend, but Midgard
       * still needs the frontend lowering.  Must happen before IO lowering
       */
      if (dev->arch <= 5) {
         assert(!nir->info.io_lowered);
         NIR_PASS(_, nir, nir_lower_fragcolor,
                  nir->info.fs.color_is_dual_source ? 1 : 8);
      }
      so->fragcolor_lowered = true;
   }

   /* Then run the suite of lowering and optimization, including I/O lowering */
   pan_preprocess_nir(nir, dev->arch);

   /* Usually IO is lowered by gallium, but TTN doesn't */
   if (!nir->info.io_lowered) {
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               glsl_type_size,
               nir_lower_io_lower_64bit_to_32 |
                  nir_lower_io_use_interpolated_input_intrinsics);
      /* nir_lower_io just computes offsets based on the original deref and
       * lower_indirect_derefs ensures that the array derefs have a constant
       * index.  Constant-fold to get us actual constants in in load/store
       * instructions.
       */
      NIR_PASS(_, nir, nir_opt_constant_folding);
   }

   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      so->noperspective_varyings =
         pan_nir_collect_noperspective_varyings_fs(nir);

      NIR_PASS(_, nir, nir_shader_intrinsics_pass,
               lower_sample_mask_writes, nir_metadata_control_flow, NULL);

      if (nir->info.fs.accesses_pixel_local_storage)
         NIR_PASS(_, nir, panfrost_nir_lower_pls, pan_screen(pctx->screen));
   }

   if (nir->info.stage == MESA_SHADER_TESS_EVAL &&
       !(nir->info.outputs_written & VARYING_BIT_PRIMITIVE_ID)) {
      nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));
      nir_store_output(&b, nir_load_primitive_id(&b), nir_imm_int(&b, 0),
                       .base = nir->num_outputs++, .write_mask = 1,
                       .src_type = nir_type_uint32,
                       .io_semantics.location = VARYING_SLOT_PRIMITIVE_ID);
      nir->info.outputs_written |= VARYING_BIT_PRIMITIVE_ID;
   }

   if (panfrost_defer_shader_variant(nir))
      return so;

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      if (dev->arch >= 6 && nir->info.cull_distance_array_size > 0) {
         so->cull_distance_size = MIN2(nir->info.cull_distance_array_size, 8);
         NIR_PASS(_, nir, panfrost_nir_lower_cull_distance_vs);
      }

      struct pan_varying_layout *varying_layout = &so->vs_varying_layout;
      pan_varying_collect_formats(varying_layout, nir, dev->arch);
      pan_build_varying_layout_compact(varying_layout, nir, dev->arch);
   }

   /* If this shader uses transform feedback, compile the transform
    * feedback program. This is a special shader variant.
    */
   struct panfrost_context *ctx = pan_context(pctx);

   if (so->nir->xfb_info && nir->info.stage == MESA_SHADER_VERTEX) {
      so->xfb = calloc(1, sizeof(struct panfrost_compiled_shader));
      so->xfb->key.vs.is_xfb = true;

      panfrost_shader_get(ctx->base.screen, &ctx->shaders, &ctx->descs, so,
                          &ctx->base.debug, so->xfb, 0);

      /* Since transform feedback is handled via the transform
       * feedback program, the original program no longer uses XFB
       */
      pan_nir_remove_xfb(nir);
   }

   if (nir->info.stage == MESA_SHADER_GEOMETRY)
      return so;

   /* If we're not using separate shaders, the FS can use VS varying_layout to
    * optimize loads (LD_VAR_BUF instead of LD_VAR).  Gallium won't provide us
    * with the VS directly, so we need to delay the default variant compilation
    * until link time
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && !nir->info.separate_shader)
      return so;

   /* Compile the program. We don't use vertex shader keys, so there will
    * be no further vertex shader variants. We do have fragment shader
    * keys, but we can still compile with a default key that will work most
    * of the time.
    */
   struct panfrost_shader_key key = panfrost_default_shader_key(so);

   /* Creating a CSO is single-threaded, so it's ok to use the
    * locked function without explicitly taking the lock. Creating a
    * default variant acts as a precompile.
    */
   panfrost_new_variant_locked(ctx, so, &key);

   return so;
}

static void
panfrost_release_shader_bos(struct panfrost_compiled_shader *prog)
{
   if (!prog)
      return;

   panfrost_bo_unreference(prog->bin.bo);
   panfrost_bo_unreference(prog->state.bo);
   panfrost_bo_unreference(prog->linkage.bo);
}

static void
panfrost_delete_shader_state(struct pipe_context *pctx, void *so)
{
   struct panfrost_uncompiled_shader *cso =
      (struct panfrost_uncompiled_shader *)so;

   util_dynarray_foreach(&cso->variants, struct panfrost_compiled_shader, prog)
      panfrost_release_shader_bos(prog);

   panfrost_release_shader_bos(cso->xfb);
   free(cso->xfb);
   panfrost_release_shader_bos(cso->vs_gs_in);
   for (struct panfrost_tcs_compiled *tcs = cso->tcs_compiled; tcs;
        tcs = tcs->next)
      panfrost_release_shader_bos(tcs->cs);
   if (cso->gs_compiled) {
      panfrost_release_shader_bos(cso->gs_compiled->gs_cs);
      for (struct panfrost_gs_compiled *gs = cso->gs_compiled; gs;
           gs = gs->next)
         panfrost_release_shader_bos(gs->gs_rast);
   }

   simple_mtx_destroy(&cso->lock);

   ralloc_free(so);
}

static void
panfrost_link_shader(struct pipe_context *pctx, void** handles)
{
   struct panfrost_context *ctx = pan_context(pctx);
   struct panfrost_uncompiled_shader *vs = handles[MESA_SHADER_VERTEX];
   struct panfrost_uncompiled_shader *fs = handles[MESA_SHADER_FRAGMENT];

   if (!fs || fs->nir->info.separate_shader ||
       handles[MESA_SHADER_TESS_CTRL] || handles[MESA_SHADER_TESS_EVAL])
      return;

   for (unsigned i = 0; i < MESA_SHADER_MESH_STAGES; i++) {
      if (i != MESA_SHADER_VERTEX && i != MESA_SHADER_GEOMETRY &&
          i != MESA_SHADER_FRAGMENT)
         assert(handles[i] == NULL);
   }

   struct panfrost_gs_compiled *gs =
      panfrost_get_gs_for_shader(ctx, handles[MESA_SHADER_GEOMETRY], fs);

   simple_mtx_lock(&fs->lock);

   if (vs && !gs)
      fs->vs_varying_layout = vs->vs_varying_layout;

   struct panfrost_shader_key key = panfrost_default_shader_key(fs);
   if (gs) {
      key.fs.vs_varying_layout = gs->rast_varying_layout;
      key.fs.cull_distance_size = gs->cull_dist_count;
   }
   panfrost_new_variant_locked(ctx, fs, &key);

   simple_mtx_unlock(&fs->lock);
}

/*
 * Create a compute CSO. As compute kernels do not require variants, they are
 * precompiled, creating both the uncompiled and compiled shaders now.
 */
static void *
panfrost_create_compute_state(struct pipe_context *pctx,
                              const struct pipe_compute_state *cso)
{
   struct panfrost_context *ctx = pan_context(pctx);
   struct panfrost_uncompiled_shader *so = panfrost_alloc_shader(cso->prog);
   struct panfrost_compiled_shader *v = panfrost_alloc_variant(so);
   memset(v, 0, sizeof *v);

   assert(cso->ir_type == PIPE_SHADER_IR_NIR && "TGSI kernels unsupported");

   panfrost_shader_get(pctx->screen, &ctx->shaders, &ctx->descs, so,
                       &ctx->base.debug, v, cso->static_shared_mem);

   /* The NIR becomes invalid after this. For compute kernels, we never
    * need to access it again. Don't keep a dangling pointer around.
    */
   ralloc_free((void *)so->nir);
   so->nir = NULL;

   return so;
}

static void
panfrost_bind_compute_state(struct pipe_context *pipe, void *cso)
{
   struct panfrost_context *ctx = pan_context(pipe);
   struct panfrost_uncompiled_shader *uncompiled = cso;

   ctx->uncompiled[MESA_SHADER_COMPUTE] = uncompiled;

   ctx->prog[MESA_SHADER_COMPUTE] =
      uncompiled ? util_dynarray_begin(&uncompiled->variants) : NULL;
}

static void
panfrost_get_compute_state_info(struct pipe_context *pipe, void *cso,
                                struct pipe_compute_state_object_info *info)
{
   struct panfrost_device *dev = pan_device(pipe->screen);
   struct panfrost_uncompiled_shader *uncompiled = cso;
   struct panfrost_compiled_shader *cs =
      util_dynarray_begin(&uncompiled->variants);

   struct pan_kmod_dev_props *props = &dev->kmod.dev->props;

   unsigned threads_per_core =
      pan_compute_max_threads_per_core(props, cs->info.work_reg_count);
   /* max_threads is "per-block", don't exceed the workgroup size */
   info->max_threads = MIN2(props->max_threads_per_wg, threads_per_core);

   info->private_memory = cs->info.tls_size;
   info->simd_sizes = pan_subgroup_size(dev->arch);
   info->preferred_simd_size = info->simd_sizes;
}

void
panfrost_shader_context_init(struct pipe_context *pctx)
{
   pctx->create_vs_state = panfrost_create_shader_state;
   pctx->delete_vs_state = panfrost_delete_shader_state;
   pctx->bind_vs_state = panfrost_bind_vs_state;

   pctx->create_tcs_state = panfrost_create_shader_state;
   pctx->delete_tcs_state = panfrost_delete_shader_state;
   pctx->bind_tcs_state = panfrost_bind_tcs_state;

   pctx->create_tes_state = panfrost_create_shader_state;
   pctx->delete_tes_state = panfrost_delete_shader_state;
   pctx->bind_tes_state = panfrost_bind_tes_state;

   pctx->create_gs_state = panfrost_create_shader_state;
   pctx->delete_gs_state = panfrost_delete_shader_state;
   pctx->bind_gs_state = panfrost_bind_gs_state;

   pctx->create_fs_state = panfrost_create_shader_state;
   pctx->delete_fs_state = panfrost_delete_shader_state;
   pctx->bind_fs_state = panfrost_bind_fs_state;

   pctx->link_shader = panfrost_link_shader;

   pctx->create_compute_state = panfrost_create_compute_state;
   pctx->bind_compute_state = panfrost_bind_compute_state;
   pctx->get_compute_state_info = panfrost_get_compute_state_info;
   pctx->delete_compute_state = panfrost_delete_shader_state;
}
