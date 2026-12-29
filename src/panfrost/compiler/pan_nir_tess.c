/*
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2019-2026 Google LLC
 *
 * Also derived from anv_pipeline.c which is
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "pan_nir_tess.h"
#include "pan_nir_gs.h"

#include "compiler/nir/nir_builder.h"
#include "util/bitscan.h"

static nir_def *
tess_emit_load_slot_val(nir_builder *b, nir_def *slot_base, unsigned ncomps,
                        unsigned bs, unsigned comp, bool high_16bits)
{
   if (bs == 16) {
      nir_def *chans[4];
      for (unsigned c = 0; c < ncomps; c++) {
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         chans[c] = nir_load_global(b, 1, 16,
                                    nir_iadd_imm(b, slot_base, byte_off),
                                    .align_mul = 2);
      }
      return nir_vec(b, chans, ncomps);
   } else if (bs == 32) {
      return nir_load_global(b, ncomps, 32,
                             nir_iadd_imm(b, slot_base, comp * 4u),
                             .align_mul = 4);
   } else {
      nir_def *chans[4];
      for (unsigned c = 0; c < ncomps; c++) {
         unsigned byte_off = comp * 4u + c * 8u;
         chans[c] = nir_load_global(b, 1, 64,
                                    nir_iadd_imm(b, slot_base, byte_off),
                                    .align_mul = 8);
      }
      return nir_vec(b, chans, ncomps);
   }
}

static void
tess_emit_store_slot_val_max(nir_builder *b, nir_def *slot_base, nir_def *src,
                             unsigned comp, unsigned write_mask,
                             bool high_16bits, unsigned max_bytes)
{
   unsigned bs = src->bit_size;
   if (bs == 16) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         if (byte_off + 2u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 2);
      }
   } else if (bs == 32) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u;
         if (byte_off + 4u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 4);
      }
   } else if (bs == 64) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = comp * 4u + c * 8u;
         if (byte_off + 8u > max_bytes)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 8);
      }
   }
}

static bool
tcs_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                         void *data)
{
   struct pan_tess_tcs_outputs *ctx = data;
   if (intr->intrinsic == nir_intrinsic_store_per_vertex_output ||
       intr->intrinsic == nir_intrinsic_load_per_vertex_output) {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_src *off_src = nir_get_io_offset_src(intr);
      unsigned comp = nir_intrinsic_component(intr);
      unsigned ncomps = intr->intrinsic == nir_intrinsic_store_per_vertex_output
                           ? intr->src[0].ssa->num_components
                           : intr->def.num_components;
      unsigned bs = intr->intrinsic == nir_intrinsic_store_per_vertex_output
                       ? intr->src[0].ssa->bit_size
                       : intr->def.bit_size;
      unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
      if (nir_src_is_const(*off_src)) {
         unsigned base_loc = sem.location + nir_src_as_uint(*off_src);
         for (unsigned s = 0; s < nslots; s++) {
            unsigned loc = base_loc + s;
            if (loc < 64 && loc != VARYING_SLOT_TESS_LEVEL_OUTER &&
                loc != VARYING_SLOT_TESS_LEVEL_INNER &&
                loc != VARYING_SLOT_BOUNDING_BOX0 &&
                loc != VARYING_SLOT_BOUNDING_BOX1)
               ctx->per_vtx_mask |= BITFIELD64_BIT(loc);
         }
      } else {
         unsigned total_slots = MAX2(sem.num_slots, nslots);
         for (unsigned s = 0; s < total_slots; s++) {
            unsigned loc = sem.location + s;
            if (loc < 64)
               ctx->per_vtx_mask |= BITFIELD64_BIT(loc);
         }
      }
   } else if (intr->intrinsic == nir_intrinsic_store_output ||
              intr->intrinsic == nir_intrinsic_load_output) {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_src *off_src = nir_get_io_offset_src(intr);
         unsigned comp = nir_intrinsic_component(intr);
         unsigned ncomps = intr->intrinsic == nir_intrinsic_store_output
                              ? intr->src[0].ssa->num_components
                              : intr->def.num_components;
         unsigned bs = intr->intrinsic == nir_intrinsic_store_output
                          ? intr->src[0].ssa->bit_size
                          : intr->def.bit_size;
         unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
         unsigned end_slot = nir_src_is_const(*off_src)
                                ? (sem.location - VARYING_SLOT_PATCH0 +
                                   nir_src_as_uint(*off_src) + nslots)
                                : (sem.location - VARYING_SLOT_PATCH0 +
                                   MAX2(sem.num_slots, nslots));
         ctx->nr_patch_out = MAX2(ctx->nr_patch_out, MIN2(end_slot, 32u));
      }
   }
   return false;
}

void
pan_nir_tess_collect_tcs_outputs(nir_shader *nir, struct pan_tess_tcs_outputs *out)
{
   out->per_vtx_mask = nir->info.outputs_written &
                       ~(VARYING_BIT_TESS_LEVEL_INNER | VARYING_BIT_TESS_LEVEL_OUTER);
   out->nr_patch_out = util_last_bit(nir->info.patch_outputs_written);
   nir_shader_intrinsics_pass(nir, tcs_collect_outputs_intr, nir_metadata_all, out);
   out->vtx_slots = util_bitcount64(out->per_vtx_mask);
}

struct tcs_cs_rewrite_ctx {
   nir_def *inv_id;
   nir_def *prim_id;
   nir_def *inst_idx;
   nir_def *in_patch_sz;
   nir_def *verts_per_inst;
   nir_def *view_idx;
   nir_def *vs_out_buf;
   nir_def *vs_outputs_mask;
   nir_def *vs_out_stride_B;
   nir_def *patch_out_base;
   uint64_t per_vtx_mask;
   uint32_t nr_patch_out;
   uint32_t vtx_slots;
};

static nir_def *
tcs_compute_per_vtx_slot_base(nir_builder *b, struct tcs_cs_rewrite_ctx *ctx,
                              nir_def *vtx_idx, nir_def *loc_ssa,
                              nir_def **in_mask_out)
{
   nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc_ssa);
   nir_def *mask64 = nir_imm_int64(b, ctx->per_vtx_mask);
   *in_mask_out = nir_iand(
      b, nir_ult_imm(b, loc_ssa, 64),
      nir_ine_imm(b, nir_iand(b, mask64, loc_bit), 0));

   nir_def *below = nir_iand(b, mask64, nir_iadd_imm(b, loc_bit, -1));
   nir_def *slot_idx =
      nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
               nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
   uint32_t vtx_base_B = (6u + 4u * ctx->nr_patch_out) * 4u;
   nir_def *slot_off_B = nir_ishl_imm(
      b, nir_iadd(b, nir_imul_imm(b, vtx_idx, ctx->vtx_slots), slot_idx), 4);
   return nir_iadd(b, nir_iadd_imm(b, ctx->patch_out_base, vtx_base_B),
                   nir_u2u64(b, slot_off_B));
}

static bool
tcs_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct tcs_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_invocation_id:
      nir_def_replace(&intr->def, ctx->inv_id);
      return true;
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->prim_id);
      return true;
   case nir_intrinsic_load_patch_vertices_in:
      nir_def_replace(&intr->def, ctx->in_patch_sz);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_tess_level_outer:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 4, 32, ctx->patch_out_base,
                                      .align_mul = 16));
      return true;
   case nir_intrinsic_load_tess_level_inner:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 2, 32,
                                      nir_iadd_imm(b, ctx->patch_out_base, 16),
                                      .align_mul = 4));
      return true;
   case nir_intrinsic_barrier: {
      nir_variable_mode modes = nir_intrinsic_memory_modes(intr);
      if (modes & nir_var_shader_out) {
         modes = (modes & ~nir_var_shader_out) | nir_var_mem_global;
         nir_intrinsic_set_memory_modes(intr, modes);
         if (nir_intrinsic_memory_scope(intr) < SCOPE_WORKGROUP)
            nir_intrinsic_set_memory_scope(intr, SCOPE_WORKGROUP);
         if (nir_intrinsic_memory_semantics(intr) == 0)
            nir_intrinsic_set_memory_semantics(
               intr, NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE);
         return true;
      }
      return false;
   }
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_in_patch = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *vs_slot = nir_iadd(
         b, nir_imul(b, ctx->inst_idx, ctx->verts_per_inst),
         nir_iadd(b, nir_imul(b, ctx->prim_id, ctx->in_patch_sz), vtx_in_patch));

      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->vs_outputs_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_present = NULL, *val_missing = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below =
            nir_iand(b, ctx->vs_outputs_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
                     nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
         nir_def *vtx_base = nir_iadd(
            b, ctx->vs_out_buf,
            nir_imul(b, nir_u2u64(b, vs_slot), nir_u2u64(b, ctx->vs_out_stride_B)));
         nir_def *slot_base =
            nir_iadd(b, vtx_base, nir_u2u64(b, nir_ishl_imm(b, slot_idx, 4)));
         val_present = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                               sem.high_16bits);
      }
      nir_push_else(b, NULL);
      {
         val_missing = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_present, val_missing));
      return true;
   }
   case nir_intrinsic_load_per_vertex_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *in_mask = NULL;
      nir_def *slot_base =
         tcs_compute_per_vtx_slot_base(b, ctx, vtx_idx, loc, &in_mask);
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);
      nir_def *val_ok = NULL, *val_z = NULL;
      nir_push_if(b, in_mask);
      val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                       sem.high_16bits);
      nir_push_else(b, NULL);
      val_z = nir_imm_zero(b, ncomps, bs);
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      return true;
   }
   case nir_intrinsic_store_per_vertex_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[1].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[2].ssa, sem.location);
      nir_def *in_mask = NULL;
      nir_def *slot_base =
         tcs_compute_per_vtx_slot_base(b, ctx, vtx_idx, loc, &in_mask);
      nir_push_if(b, in_mask);
      tess_emit_store_slot_val_max(b, slot_base, intr->src[0].ssa,
                                   nir_intrinsic_component(intr),
                                   nir_intrinsic_write_mask(intr),
                                   sem.high_16bits, 32u);
      nir_pop_if(b, NULL);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_load_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[0].ssa;
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);
      nir_def *slot_base = NULL;
      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         slot_base = ctx->patch_out_base;
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         slot_base = nir_iadd_imm(b, ctx->patch_out_base, 16u);
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         slot_base = nir_iadd(
            b, nir_iadd_imm(b, ctx->patch_out_base, 24u),
            nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
      }
      if (slot_base) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                                 sem.high_16bits));
      } else {
         nir_def_replace(&intr->def, nir_imm_zero(b, ncomps, bs));
      }
      return true;
   }
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[1].ssa;
      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         tess_emit_store_slot_val_max(b, ctx->patch_out_base, intr->src[0].ssa,
                                      nir_intrinsic_component(intr),
                                      nir_intrinsic_write_mask(intr),
                                      sem.high_16bits, 16u);
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         tess_emit_store_slot_val_max(
            b, nir_iadd_imm(b, ctx->patch_out_base, 16u), intr->src[0].ssa,
            nir_intrinsic_component(intr), nir_intrinsic_write_mask(intr),
            sem.high_16bits, 8u);
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         nir_push_if(b, nir_ult_imm(b, pidx, ctx->nr_patch_out));
         nir_def *slot_base = nir_iadd(
            b, nir_iadd_imm(b, ctx->patch_out_base, 24u),
            nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
         tess_emit_store_slot_val_max(b, slot_base, intr->src[0].ssa,
                                      nir_intrinsic_component(intr),
                                      nir_intrinsic_write_mask(intr),
                                      sem.high_16bits, 32u);
         nir_pop_if(b, NULL);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

bool
pan_nir_lower_tcs_to_cs(nir_shader *nir, const struct pan_nir_tess_options *opts,
                        uint64_t per_vtx_mask, uint32_t nr_patch_out,
                        uint32_t tcs_out_stride_el, uint32_t vertices_out)
{
   NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params_addr =
      opts->callbacks.load_params_addr(&b, opts->callbacks.data);
   nir_def *patch_global = nir_channel(&b, nir_load_workgroup_id(&b), 0);
   nir_def *inv_id = vertices_out <= 1
                        ? nir_imm_int(&b, 0)
                        : nir_channel(&b, nir_load_local_invocation_id(&b), 0);

   nir_def *nr_patches = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.nr_patches)),
      .align_mul = 4);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, patch_global, nr_patches));

   nir_def *vs_out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, vs_out_buf_addr)),
      .align_mul = 8);
   nir_def *vs_outputs_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, vs_outputs_mask)),
      .align_mul = 8);
   nir_def *vs_out_stride_B = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, vs_out_stride_B)),
      .align_mul = 4);
   nir_def *verts_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, verts_per_inst)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, view_index)),
      .align_mul = 4);
   nir_def *tcs_buffer = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.tcs_buffer)),
      .align_mul = 8);
   nir_def *in_patch_sz = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.input_patch_size)),
      .align_mul = 4);
   nir_def *patches_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.patches_per_instance)),
      .align_mul = 4);

   nir_def *safe_ppi = nir_umax(&b, patches_per_inst, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, patch_global, safe_ppi);
   nir_def *prim_id = nir_umod(&b, patch_global, safe_ppi);
   nir_def *patch_out_base = nir_iadd(
      &b, tcs_buffer,
      nir_imul_imm(&b, nir_u2u64(&b, patch_global),
                   (uint64_t)tcs_out_stride_el * 4u));

   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct tcs_cs_rewrite_ctx ctx = {
      .inv_id = inv_id,
      .prim_id = prim_id,
      .inst_idx = inst_idx,
      .in_patch_sz = in_patch_sz,
      .verts_per_inst = verts_per_inst,
      .view_idx = view_idx,
      .vs_out_buf = vs_out_buf,
      .vs_outputs_mask = vs_outputs_mask,
      .vs_out_stride_B = vs_out_stride_B,
      .patch_out_base = patch_out_base,
      .per_vtx_mask = per_vtx_mask,
      .nr_patch_out = nr_patch_out,
      .vtx_slots = util_bitcount64(per_vtx_mask),
   };
   nir_shader_intrinsics_pass(nir, tcs_cs_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

struct tes_rewrite_ctx {
   nir_def *params_addr;
   nir_def *patch_global;
   nir_def *vtx_in_patch;
   nir_def *prim_id;
   nir_def *out_patch_sz;
   nir_def *view_idx;
   nir_def *patch_base;
   nir_def *tcs_patch_consts;
   nir_def *tcs_vtx_mask;
   nir_def *tcs_vtx_slots;
   nir_def *out_vtx_ptr;
   uint64_t tes_outputs_mask;
   bool to_hw_vs;
};

static bool
tes_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct tes_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_tess_coord_xy: {
      nir_def *coord_allocs = nir_load_global(
         b, 1, 64,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct pan_tess_params, poly.coord_allocs)),
         .align_mul = 8);
      nir_def *coord_buf = nir_load_global(
         b, 1, 64,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct pan_tess_params, poly.patch_coord_buffer)),
         .align_mul = 8);
      nir_def *alloc_el = nir_load_global(
         b, 1, 32,
         nir_iadd(b, coord_allocs,
                  nir_u2u64(b, nir_ishl_imm(b, ctx->patch_global, 2))),
         .align_mul = 4);
      nir_def *pt_idx = nir_iadd(b, alloc_el, ctx->vtx_in_patch);
      nir_def *fixed = nir_load_global(
         b, 2, 32,
         nir_iadd(b, coord_buf, nir_u2u64(b, nir_ishl_imm(b, pt_idx, 3))),
         .align_mul = 8);
      nir_def *uv = nir_fmul_imm(b, nir_u2f32(b, fixed), 1.0f / 65536.0f);
      nir_def_replace(&intr->def, uv);
      return true;
   }
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->prim_id);
      return true;
   case nir_intrinsic_load_patch_vertices_in:
      nir_def_replace(&intr->def, ctx->out_patch_sz);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_tess_level_outer:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 4, 32, ctx->patch_base,
                                      .align_mul = 16));
      return true;
   case nir_intrinsic_load_tess_level_inner:
      nir_def_replace(&intr->def,
                      nir_load_global(b, 2, 32,
                                      nir_iadd_imm(b, ctx->patch_base, 16),
                                      .align_mul = 4));
      return true;
   case nir_intrinsic_load_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *off = intr->src[0].ssa;
      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      if (sem.location == VARYING_SLOT_TESS_LEVEL_OUTER) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(b, ctx->patch_base, ncomps, bs,
                                                 comp, sem.high_16bits));
      } else if (sem.location == VARYING_SLOT_TESS_LEVEL_INNER) {
         nir_def_replace(&intr->def,
                         tess_emit_load_slot_val(
                            b, nir_iadd_imm(b, ctx->patch_base, 16u), ncomps,
                            bs, comp, sem.high_16bits));
      } else if (sem.location >= VARYING_SLOT_PATCH0) {
         nir_def *pidx =
            nir_iadd_imm(b, off, sem.location - VARYING_SLOT_PATCH0);
         nir_def *val_ok = NULL, *val_z = NULL;
         nir_push_if(b, nir_ult(b, pidx, ctx->tcs_patch_consts));
         {
            nir_def *slot_base = nir_iadd(
               b, nir_iadd_imm(b, ctx->patch_base, 24u),
               nir_u2u64(b, nir_ishl_imm(b, pidx, 4)));
            val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                             sem.high_16bits);
         }
         nir_push_else(b, NULL);
         {
            val_z = nir_imm_zero(b, ncomps, bs);
         }
         nir_pop_if(b, NULL);
         nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      } else {
         nir_def_replace(&intr->def, nir_imm_zero(b, ncomps, bs));
      }
      return true;
   }
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_idx = intr->src[0].ssa;
      nir_def *loc = nir_iadd_imm(b, intr->src[1].ssa, sem.location);
      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->tcs_vtx_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_ok = NULL, *val_z = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below =
            nir_iand(b, ctx->tcs_vtx_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, nir_unpack_64_2x32_split_x(b, below)),
                     nir_bit_count(b, nir_unpack_64_2x32_split_y(b, below)));
         nir_def *vtx_base_B = nir_iadd_imm(
            b, nir_ishl_imm(b, ctx->tcs_patch_consts, 4), 24u);
         nir_def *slot_off_B = nir_ishl_imm(
            b, nir_iadd(b, nir_imul(b, vtx_idx, ctx->tcs_vtx_slots), slot_idx),
            4);
         nir_def *slot_base = nir_iadd(
            b, ctx->patch_base,
            nir_u2u64(b, nir_iadd(b, vtx_base_B, slot_off_B)));
         val_ok = tess_emit_load_slot_val(b, slot_base, ncomps, bs, comp,
                                          sem.high_16bits);
      }
      nir_push_else(b, NULL);
      {
         val_z = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def_replace(&intr->def, nir_if_phi(b, val_ok, val_z));
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      if (ctx->to_hw_vs)
         return false;
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->tes_outputs_mask & BITFIELD64_BIT(loc))) {
         uint32_t slot_off = pan_gs_slot_byte_offset(ctx->tes_outputs_mask, loc);
         nir_def *slot_base = nir_iadd_imm(b, ctx->out_vtx_ptr, slot_off);
         pan_nir_gs_store_slot(b, slot_base, intr->src[0].ssa,
                               nir_intrinsic_component(intr),
                               nir_intrinsic_write_mask(intr),
                               sem.high_16bits);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

bool
pan_nir_lower_tes(nir_shader *nir, const struct pan_nir_tess_options *opts,
                  bool to_hw_vs, enum tess_primitive_mode prim_mode,
                  uint64_t tes_outputs_mask, uint32_t tes_out_stride_B)
{
   NIR_PASS(_, nir, nir_lower_tess_coord_z,
            prim_mode == TESS_PRIMITIVE_TRIANGLES);

   /* Do not call nir_lower_default_point_size() here:
    * 1) Mali Valhall natively defaults point size to 1.0f when the shader
    *    does not write VARYING_SLOT_PSIZ (via IDVS.PRIMITIVE_SIZE on v10-v12
    *    and hardware default on v13+, matching regular VS and GS).
    * 2) nir_lower_default_point_size() emits a raw nir_store_output with
    *    base = 0 before nir_lower_io() lowers nir_var_shader_out, colliding
    *    with VARYING_SLOT_POS (base = 0) so nir_opt_combine_stores() deletes
    *    the gl_Position write completely.
    */

   if (!to_hw_vs)
      NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *params_addr =
      opts->callbacks.load_params_addr(&b, opts->callbacks.data);

   nir_if *outer_if = NULL;
   nir_def *raw_id = NULL;
   nir_def *out_vtx_ptr = NULL;

   if (to_hw_vs) {
      raw_id = nir_load_vertex_id(&b);
   } else {
      nir_def *tid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
      nir_def *total_indices = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_tess_params, total_indices)),
         .align_mul = 4);
      outer_if = nir_push_if(&b, nir_ult(&b, tid, total_indices));
      nir_def *index_buf = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_tess_params, poly.index_buffer)),
         .align_mul = 8);
      raw_id = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, index_buf, nir_u2u64(&b, nir_ishl_imm(&b, tid, 2))),
         .align_mul = 4);
      nir_def *tes_out_buf = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_tess_params, tes_out_buf_addr)),
         .align_mul = 8);
      out_vtx_ptr = nir_iadd(
         &b, tes_out_buf,
         nir_imul_imm(&b, nir_u2u64(&b, tid), tes_out_stride_B));
      if (tes_outputs_mask & VARYING_BIT_POS) {
         uint32_t pos_off =
            pan_gs_slot_byte_offset(tes_outputs_mask, VARYING_SLOT_POS);
         nir_store_global(&b,
                          nir_vec4(&b, nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 0.0f),
                                   nir_imm_float(&b, 1.0f)),
                          nir_iadd_imm(&b, out_vtx_ptr, pos_off), .align_mul = 16);
      }
   }

   nir_def *patch_global = nir_ushr_imm(&b, raw_id, opts->patch_id_shift);
   nir_def *vtx_in_patch =
      nir_iand_imm(&b, raw_id, (1u << opts->patch_id_shift) - 1u);

   nir_def *tcs_buffer = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.tcs_buffer)),
      .align_mul = 8);
   nir_def *tcs_stride_el = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.tcs_stride_el)),
      .align_mul = 4);
   nir_def *tcs_patch_consts = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.tcs_patch_constants)),
      .align_mul = 4);
   nir_def *tcs_vtx_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.tcs_per_vertex_outputs)),
      .align_mul = 8);
   nir_def *out_patch_sz = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.output_patch_size)),
      .align_mul = 4);
   nir_def *patches_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, poly.patches_per_instance)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_tess_params, view_index)),
      .align_mul = 4);

   nir_def *safe_ppi = nir_umax(&b, patches_per_inst, nir_imm_int(&b, 1));
   nir_def *prim_id = nir_umod(&b, patch_global, safe_ppi);
   nir_def *patch_base = nir_iadd(
      &b, tcs_buffer,
      nir_ishl_imm(&b,
                   nir_imul(&b, nir_u2u64(&b, patch_global),
                            nir_u2u64(&b, tcs_stride_el)),
                   2));
   nir_def *tcs_vtx_slots = nir_iadd(
      &b, nir_bit_count(&b, nir_unpack_64_2x32_split_x(&b, tcs_vtx_mask)),
      nir_bit_count(&b, nir_unpack_64_2x32_split_y(&b, tcs_vtx_mask)));

   nir_cf_reinsert(&body, b.cursor);
   if (outer_if)
      nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct tes_rewrite_ctx ctx = {
      .params_addr = params_addr,
      .patch_global = patch_global,
      .vtx_in_patch = vtx_in_patch,
      .prim_id = prim_id,
      .out_patch_sz = out_patch_sz,
      .view_idx = view_idx,
      .patch_base = patch_base,
      .tcs_patch_consts = tcs_patch_consts,
      .tcs_vtx_mask = tcs_vtx_mask,
      .tcs_vtx_slots = tcs_vtx_slots,
      .out_vtx_ptr = out_vtx_ptr,
      .tes_outputs_mask = tes_outputs_mask,
      .to_hw_vs = to_hw_vs,
   };
   nir_shader_intrinsics_pass(nir, tes_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

static bool
strip_vs_layer_intr(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location == VARYING_SLOT_LAYER) {
      nir_instr_remove(&intr->instr);
      return true;
   }
   return false;
}

bool
pan_nir_set_tes_multiview_layer(nir_shader *nir,
                                const struct pan_nir_tess_callbacks *callbacks)
{
   nir_shader_intrinsics_pass(nir, strip_vs_layer_intr,
                              nir_metadata_control_flow, NULL);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *params = callbacks->load_params_addr(&b, callbacks->data);
   nir_def *layer = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params, offsetof(struct pan_tess_params, view_index)),
      .align_mul = 4);
   nir_io_semantics sem = {
      .location = VARYING_SLOT_LAYER,
      .num_slots = 1,
   };
   nir_store_output(&b, layer, nir_imm_int(&b, 0),
                    .base = nir->num_outputs++,
                    .write_mask = 0x1,
                    .src_type = nir_type_uint32,
                    .io_semantics = sem);
   nir->info.outputs_written |= VARYING_BIT_LAYER;
   return nir_progress(true, impl, nir_metadata_control_flow);
}
