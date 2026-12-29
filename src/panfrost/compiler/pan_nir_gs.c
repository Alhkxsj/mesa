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

#include "pan_nir_gs.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_xfb_info.h"
#include "util/bitscan.h"

uint32_t
pan_gs_decomposed_prims_upper(enum mesa_prim prim, uint32_t vtx_count)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      return vtx_count;
   case MESA_PRIM_LINES:
      return vtx_count / 2u;
   case MESA_PRIM_LINE_STRIP:
      return vtx_count >= 2u ? vtx_count - 1u : 0u;
   case MESA_PRIM_TRIANGLES:
      return vtx_count / 3u;
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
      return vtx_count >= 3u ? vtx_count - 2u : 0u;
   case MESA_PRIM_LINES_ADJACENCY:
      return vtx_count / 4u;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return vtx_count >= 4u ? vtx_count - 3u : 0u;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return vtx_count / 6u;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return vtx_count >= 6u ? (vtx_count - 4u) / 2u : 0u;
   default:
      return 0u;
   }
}

uint32_t
pan_gs_build_xfb_copies(const nir_xfb_info *xfb_info, uint64_t outputs_mask,
                        unsigned stream_count, struct pan_gs_xfb_copy *copies)
{
   assert(stream_count <= PAN_GS_MAX_XFB_STREAMS);
   if (!xfb_info)
      return 0;

   uint32_t copy_count = 0;
   for (unsigned i = 0; i < xfb_info->output_count; i++) {
      const nir_xfb_output_info *out = &xfb_info->outputs[i];
      if (out->buffer >= PAN_GS_MAX_XFB_BUFFERS)
         continue;
      uint8_t stream = xfb_info->buffer_to_stream[out->buffer];
      if (stream >= stream_count)
         continue;
      if (!xfb_info->buffers[out->buffer].stride || !out->component_mask)
         continue;

      bool has_loc = out->location < 64 &&
                     (outputs_mask & BITFIELD64_BIT(out->location));
      uint32_t slot_off =
         has_loc ? pan_gs_slot_byte_offset(outputs_mask, out->location) : 0u;

      if (out->data_is_16bit) {
         u_foreach_bit(c, out->component_mask) {
            copies[copy_count++] = (struct pan_gs_xfb_copy){
               .src_off_B = has_loc
                  ? (uint16_t)(slot_off + c * 4u + (out->high_16bits ? 2u : 0u))
                  : 0xffffu,
               .dst_off_B =
                  (uint16_t)(out->offset + (c - out->component_offset) * 2u),
               .buffer = out->buffer,
               .size_B = 2,
               .stream = stream,
            };
         }
      } else {
         unsigned mask = out->component_mask;
         while (mask) {
            unsigned c_start = ffs(mask) - 1;
            unsigned run = 0;
            while ((c_start + run) < 4 && (mask & BITFIELD_BIT(c_start + run))) {
               mask &= ~BITFIELD_BIT(c_start + run);
               run++;
            }
            copies[copy_count++] = (struct pan_gs_xfb_copy){
               .src_off_B =
                  has_loc ? (uint16_t)(slot_off + c_start * 4u) : 0xffffu,
               .dst_off_B =
                  (uint16_t)(out->offset + (c_start - out->component_offset) * 4u),
               .buffer = out->buffer,
               .size_B = (uint8_t)(run * 4u),
               .stream = stream,
            };
         }
      }
   }
   return copy_count;
}

struct vs_gs_in_rewrite_ctx {
   nir_def *params_addr;
   nir_def *out_vtx_ptr;
   nir_def *vtx_id;
   nir_def *inst_idx;
   nir_def *draw_id;
   nir_def *view_idx;
   nir_def *per_inst_mask;
   uint64_t outputs_mask;
};

static bool
vs_gs_in_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                              void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_store_per_view_output)
      return false;

   uint64_t *mask = data;
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
   unsigned loc = sem.location + off;
   unsigned comp = nir_intrinsic_component(intr);
   unsigned ncomps = intr->src[0].ssa->num_components;
   unsigned bs = intr->src[0].ssa->bit_size;
   unsigned nslots = (bs == 64 && comp * 4u + ncomps * 8u > 16u) ? 2u : 1u;
   for (unsigned s = 0; s < nslots; s++) {
      if (loc + s < 64)
         *mask |= BITFIELD64_BIT(loc + s);
   }
   return false;
}

uint64_t
pan_nir_gs_collect_input_mask(nir_shader *nir)
{
   uint64_t outputs_mask = 0;
   nir_shader_intrinsics_pass(nir, vs_gs_in_collect_outputs_intr,
                              nir_metadata_all, &outputs_mask);
   outputs_mask |= VARYING_BIT_POS;
   return outputs_mask;
}

void
pan_nir_gs_store_slot(nir_builder *b, nir_def *slot_base, nir_def *src,
                      unsigned comp, unsigned write_mask, bool high_16bits)
{
   unsigned bs = src->bit_size;
   if (bs == 16) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = (comp + c) * 4u + (high_16bits ? 2u : 0u);
         if (byte_off + 2u > 16u)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 2);
      }
   } else if (bs == 32) {
      unsigned elem_bytes = 4u;
      if (write_mask == BITFIELD_MASK(src->num_components) &&
          comp * elem_bytes + src->num_components * elem_bytes <= 16u) {
         nir_store_global(b, src, nir_iadd_imm(b, slot_base, comp * elem_bytes),
                          .align_mul = 4);
      } else {
         for (unsigned c = 0; c < src->num_components; c++) {
            if (!(write_mask & BITFIELD_BIT(c)))
               continue;
            unsigned byte_off = (comp + c) * elem_bytes;
            if (byte_off + elem_bytes > 16u)
               continue;
            nir_store_global(b, nir_channel(b, src, c),
                             nir_iadd_imm(b, slot_base, byte_off),
                             .align_mul = 4);
         }
      }
   } else if (bs == 64) {
      for (unsigned c = 0; c < src->num_components; c++) {
         if (!(write_mask & BITFIELD_BIT(c)))
            continue;
         unsigned byte_off = comp * 4u + c * 8u;
         if (byte_off + 8u > 32u)
            continue;
         nir_store_global(b, nir_channel(b, src, c),
                          nir_iadd_imm(b, slot_base, byte_off),
                          .align_mul = 8);
      }
   }
}

static bool
vs_gs_in_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct vs_gs_in_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_raw_vertex_id:
   case nir_intrinsic_load_vertex_id:
      nir_def_replace(&intr->def, ctx->vtx_id);
      return true;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_vertex: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct pan_gs_vs_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, first_vtx);
      return true;
   }
   case nir_intrinsic_load_base_instance: {
      nir_def *base_inst = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct pan_gs_vs_params, base_instance)),
         .align_mul = 4);
      nir_def_replace(&intr->def, base_inst);
      return true;
   }
   case nir_intrinsic_load_vertex_id_zero_base: {
      nir_def *first_vtx = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, ctx->params_addr,
                      offsetof(struct pan_gs_vs_params, first_vertex)),
         .align_mul = 4);
      nir_def_replace(&intr->def, nir_isub(b, ctx->vtx_id, first_vtx));
      return true;
   }
   case nir_intrinsic_load_instance_id:
      nir_def_replace(&intr->def, ctx->inst_idx);
      return true;
   case nir_intrinsic_load_draw_id:
      nir_def_replace(&intr->def, ctx->draw_id);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_attr_pan: {
      if (!ctx->per_inst_mask)
         return false;

      /* On Valhall compute shaders, LD_ATTR_IMM with FREQUENCY_INSTANCE does
       * not index via src1; emit_vs_attrib uses FREQUENCY_VERTEX when GS is
       * bound, so route inst_idx into src0 for per-instance attributes. */
      nir_def *attr_idx = nir_iand_imm(b, intr->src[2].ssa, 0x1f);
      nir_def *is_per_inst = nir_ine_imm(
         b, nir_iand(b, ctx->per_inst_mask, nir_ishl(b, nir_imm_int(b, 1), attr_idx)),
         0);
      nir_def *idx0 = nir_bcsel(b, is_per_inst, ctx->inst_idx, ctx->vtx_id);
      nir_src_rewrite(&intr->src[0], idx0);
      nir_src_rewrite(&intr->src[1], ctx->inst_idx);
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->outputs_mask & BITFIELD64_BIT(loc))) {
         uint32_t slot_off = pan_gs_slot_byte_offset(ctx->outputs_mask, loc);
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
pan_nir_lower_vs_to_gs_in_cs(nir_shader *nir,
                             const struct pan_nir_gs_options *opts,
                             uint64_t *outputs_mask_out)
{
   NIR_PASS(_, nir, nir_lower_returns);

   uint64_t outputs_mask = pan_nir_gs_collect_input_mask(nir);
   *outputs_mask_out = outputs_mask;

   uint32_t out_stride_B = util_bitcount64(outputs_mask) * 16u;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   const struct pan_nir_gs_callbacks *callbacks = &opts->callbacks;
   nir_def *params_addr = callbacks->load_params_addr(&b, callbacks->data);
   nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *vpi = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, verts_per_inst)),
      .align_mul = 4);
   nir_def *inst_cnt = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, instance_count)),
      .align_mul = 4);
   nir_def *total_verts = nir_imul(&b, vpi, inst_cnt);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, gid, total_verts));

   nir_def *safe_vpi = nir_umax(&b, vpi, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, gid, safe_vpi);
   nir_def *v_in_inst = nir_umod(&b, gid, safe_vpi);

   nir_def *index_size = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, index_size)),
      .align_mul = 4);
   nir_def *first_index = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, first_index)),
      .align_mul = 4);
   nir_def *vertex_offset = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, vertex_offset)),
      .align_mul = 4);
   nir_def *first_vertex = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, first_vertex)),
      .align_mul = 4);
   nir_def *draw_id = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, draw_id)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, view_index)),
      .align_mul = 4);
   nir_def *restart_en = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, restart_enable)),
      .align_mul = 4);
   nir_def *per_inst_mask = NULL;
   if (opts->rewrite_per_instance_load_attr_pan) {
      per_inst_mask = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_vs_params, per_instance_attrib_mask)),
         .align_mul = 4);
   }
   nir_def *out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_vs_params, out_vtx_buf_addr)),
      .align_mul = 8);

   nir_def *vtx_id_indexed = NULL;
   nir_def *is_restart_indexed = NULL;
   nir_def *vtx_id_direct = NULL;
   nir_push_if(&b, nir_ine_imm(&b, index_size, 0));
   {
      nir_def *ib_addr = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_vs_params, index_buf_addr)),
         .align_mul = 8);
      nir_def *ib_size = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_vs_params, index_buf_size)),
         .align_mul = 4);
      nir_def *byte_off =
         nir_imul(&b, nir_iadd(&b, first_index, v_in_inst), index_size);
      nir_def *in_bounds = nir_ult(&b, byte_off, ib_size);

      nir_def *loaded_ok = NULL;
      nir_def *loaded_oob = NULL;
      nir_push_if(&b, in_bounds);
      {
         nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, byte_off));
         nir_def *idx32 = NULL, *idx_sm = NULL;
         nir_push_if(&b, nir_ieq_imm(&b, index_size, 4));
         {
            idx32 = nir_load_global(&b, 1, 32, ptr, .align_mul = 4);
         }
         nir_push_else(&b, NULL);
         {
            nir_def *idx16 = NULL, *idx8 = NULL;
            nir_push_if(&b, nir_ieq_imm(&b, index_size, 2));
            {
               idx16 = nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2));
            }
            nir_push_else(&b, NULL);
            {
               idx8 = nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1));
            }
            nir_pop_if(&b, NULL);
            idx_sm = nir_if_phi(&b, idx16, idx8);
         }
         nir_pop_if(&b, NULL);
         loaded_ok = nir_if_phi(&b, idx32, idx_sm);
      }
      nir_push_else(&b, NULL);
      {
         loaded_oob = nir_imm_int(&b, 0);
      }
      nir_pop_if(&b, NULL);
      nir_def *raw_idx = nir_if_phi(&b, loaded_ok, loaded_oob);

      nir_def *rst_val = nir_bcsel(
         &b, nir_ieq_imm(&b, index_size, 4), nir_imm_int(&b, 0xffffffffu),
         nir_bcsel(&b, nir_ieq_imm(&b, index_size, 2), nir_imm_int(&b, 0xffffu),
                   nir_imm_int(&b, 0xffu)));
      is_restart_indexed = nir_iand(&b, nir_ine_imm(&b, restart_en, 0),
                                    nir_ieq(&b, raw_idx, rst_val));
      vtx_id_indexed = nir_iadd(&b, raw_idx, vertex_offset);
   }
   nir_def *is_restart_direct = NULL;
   nir_push_else(&b, NULL);
   {
      vtx_id_direct = nir_iadd(&b, first_vertex, v_in_inst);
      is_restart_direct = nir_imm_false(&b);
   }
   nir_pop_if(&b, NULL);
   nir_def *vtx_id = nir_if_phi(&b, vtx_id_indexed, vtx_id_direct);
   nir_def *is_restart = nir_if_phi(&b, is_restart_indexed, is_restart_direct);

   nir_def *out_vtx_ptr = nir_iadd(
      &b, out_buf, nir_imul_imm(&b, nir_u2u64(&b, gid), out_stride_B));

   nir_if *not_restart_if = nir_push_if(&b, nir_inot(&b, is_restart));
   {
      uint32_t pos_off =
         pan_gs_slot_byte_offset(outputs_mask, VARYING_SLOT_POS);
      nir_store_global(&b,
                       nir_vec4(&b, nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 1.0f)),
                       nir_iadd_imm(&b, out_vtx_ptr, pos_off), .align_mul = 16);

      nir_cf_reinsert(&body, b.cursor);
   }
   nir_pop_if(&b, not_restart_if);
   nir_pop_if(&b, outer_if);

   nir_progress(true, impl, nir_metadata_none);

   struct vs_gs_in_rewrite_ctx ctx = {
      .params_addr = params_addr,
      .out_vtx_ptr = out_vtx_ptr,
      .vtx_id = vtx_id,
      .inst_idx = inst_idx,
      .draw_id = draw_id,
      .view_idx = view_idx,
      .per_inst_mask = per_inst_mask,
      .outputs_mask = outputs_mask,
   };
   nir_shader_intrinsics_pass(nir, vs_gs_in_rewrite_intr, nir_metadata_none,
                              &ctx);
   return true;
}

static bool
gs_collect_outputs_intr(UNUSED nir_builder *b, nir_intrinsic_instr *intr,
                        void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_store_per_view_output)
      return false;

   struct pan_gs_output_info *ctx = data;
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
   unsigned loc = sem.location + off;
   if (loc >= 64)
      return false;

   ctx->outputs_mask |= BITFIELD64_BIT(loc);

   unsigned comp = nir_intrinsic_component(intr);
   unsigned write_mask = nir_intrinsic_write_mask(intr);
   unsigned bs = intr->src[0].ssa->bit_size;
   nir_alu_type src_type = nir_intrinsic_src_type(intr);
   nir_alu_type base_type = nir_alu_type_get_base_type(src_type);
   unsigned h16 = sem.high_16bits ? 1 : 0;

   for (unsigned c = 0; c < intr->src[0].ssa->num_components; c++) {
      if (!(write_mask & BITFIELD_BIT(c)))
         continue;
      unsigned stream = (sem.gs_streams >> (c * 2)) & 0x3;
      if (ctx->rast_stream != UINT32_MAX && stream != ctx->rast_stream)
         continue;
      if (bs == 64) {
         /* 64-bit component spans two 32-bit components in the varying slot */
         unsigned dst_c = comp + c * 2;
         if (dst_c + 1 < 4 &&
             (stream == 0 || !ctx->rast[loc][0].comps[dst_c].written)) {
            ctx->rast[loc][0].comps[dst_c].written = true;
            ctx->rast[loc][0].comps[dst_c].bit_size = 32;
            ctx->rast[loc][0].comps[dst_c].base_type = nir_type_uint;
            ctx->rast[loc][0].comps[dst_c + 1].written = true;
            ctx->rast[loc][0].comps[dst_c + 1].bit_size = 32;
            ctx->rast[loc][0].comps[dst_c + 1].base_type = nir_type_uint;
         }
      } else {
         unsigned dst_c = comp + c;
         if (dst_c < 4 &&
             (stream == 0 || !ctx->rast[loc][h16].comps[dst_c].written)) {
            ctx->rast[loc][h16].comps[dst_c].written = true;
            ctx->rast[loc][h16].comps[dst_c].bit_size = bs;
            ctx->rast[loc][h16].comps[dst_c].base_type =
               base_type ? base_type : nir_type_uint;
         }
      }
   }
   return false;
}

void
pan_nir_gs_collect_outputs(nir_shader *nir, uint32_t rast_stream,
                           struct pan_gs_output_info *info)
{
   *info = (struct pan_gs_output_info){ .rast_stream = rast_stream };
   nir_shader_intrinsics_pass(nir, gs_collect_outputs_intr, nir_metadata_all,
                              info);
   info->outputs_mask |= VARYING_BIT_POS;
}

static nir_def *
gs_compute_input_vertex_in_inst(nir_builder *b, nir_def *topo, nir_def *prim,
                                nir_def *vert, nir_def *num_prims,
                                nir_def *flatshade_first)
{
   /* Default: LIST (POINTS, LINES, TRIANGLES, LINES_ADJ, TRIANGLES_ADJ) */
   nir_def *vpp = nir_imm_int(b, 1);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES), nir_imm_int(b, 2), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES), nir_imm_int(b, 3), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_LINES_ADJACENCY), nir_imm_int(b, 4), vpp);
   vpp = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLES_ADJACENCY), nir_imm_int(b, 6), vpp);
   nir_def *res = nir_iadd(b, nir_imul(b, prim, vpp), vert);

   /* LINE_STRIP / LINE_STRIP_ADJACENCY: prim + vert */
   nir_def *is_lstrip =
      nir_ior(b, nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP),
              nir_ieq_imm(b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY));
   res = nir_bcsel(b, is_lstrip, nir_iadd(b, prim, vert), res);

   /* TRIANGLE_STRIP */
   nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, prim, 1), 0);
   nir_def *fsf = nir_ine_imm(b, flatshade_first, 0);
   nir_def *pv = nir_bcsel(b, fsf, nir_imm_int(b, 0), nir_imm_int(b, 2));
   nir_def *ts_v = nir_bcsel(
      b, nir_ior(b, nir_inot(b, odd), nir_ieq(b, vert, pv)), vert,
      nir_isub(b, nir_isub(b, nir_imm_int(b, 3), pv), vert));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_STRIP),
                   nir_iadd(b, prim, ts_v), res);

   /* TRIANGLE_FAN */
   nir_def *tf_rot = nir_bcsel(
      b, fsf,
      nir_bcsel(b, nir_ieq_imm(b, vert, 2), nir_imm_int(b, 0),
                nir_iadd_imm(b, vert, 1)),
      vert);
   nir_def *tf_v = nir_bcsel(b, nir_ieq_imm(b, tf_rot, 0), nir_imm_int(b, 0),
                             nir_iadd(b, prim, tf_rot));
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_FAN), tf_v, res);

   /* TRIANGLE_STRIP_ADJACENCY */
   nir_def *first = nir_ieq_imm(b, prim, 0);
   nir_def *last = nir_ieq(b, prim, nir_iadd_imm(b, num_prims, -1));
   nir_def *even = nir_inot(b, odd);
   nir_def *even_or_first = nir_ior(b, even, first);
   nir_def *tsa_v = nir_bcsel(
      b, nir_iand(b, nir_inot(b, fsf), nir_inot(b, even_or_first)),
      nir_umod(b, nir_iadd_imm(b, vert, 4), nir_imm_int(b, 6)), vert);
   nir_def *o0 = nir_imm_int(b, 0);
   nir_def *o1 = nir_bcsel(b, first, nir_imm_int(b, 1),
                           nir_bcsel(b, even, nir_imm_int(b, -2),
                                     nir_imm_int(b, 3)));
   nir_def *o2 = nir_bcsel(b, even_or_first, nir_imm_int(b, 2),
                           nir_imm_int(b, 4));
   nir_def *o3 = nir_bcsel(b, last, nir_imm_int(b, 5), nir_imm_int(b, 6));
   nir_def *o4 = nir_bcsel(b, even_or_first, nir_imm_int(b, 4),
                           nir_imm_int(b, 2));
   nir_def *o5 = nir_bcsel(b, even_or_first, nir_imm_int(b, 3),
                           nir_imm_int(b, -2));
   nir_def *tsa_off = o0;
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 1), o1, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 2), o2, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 3), o3, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 4), o4, tsa_off);
   tsa_off = nir_bcsel(b, nir_ieq_imm(b, tsa_v, 5), o5, tsa_off);
   nir_def *tsa_idx = nir_iadd(b, nir_ishl_imm(b, prim, 1), tsa_off);
   res = nir_bcsel(b, nir_ieq_imm(b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                   tsa_idx, res);

   return res;
}

struct gs_cs_rewrite_ctx {
   nir_def *gid;
   nir_def *invocation_id;
   nir_def *prim_global;
   nir_def *inst_idx;
   nir_def *prim_id_in;
   nir_def *user_prim_id_in;
   nir_def *prims_per_inst;
   nir_def *verts_per_inst;
   nir_def *topo_mode;
   nir_def *has_restart_list;
   nir_def *flatshade_first;
   nir_def *view_idx;
   nir_def *in_vpp;
   nir_def *vs_out_buf;
   nir_def *vs_outputs_mask;
   nir_def *vs_out_stride_B;
   nir_def *in_prim_idx_addr;
   nir_def *gs_vtx_buf[PAN_GS_MAX_XFB_STREAMS];
   nir_def *gs_prim_idx_buf[PAN_GS_MAX_XFB_STREAMS];

   nir_variable *var_emitted_verts[PAN_GS_MAX_XFB_STREAMS];
   nir_variable *var_emitted_prims[PAN_GS_MAX_XFB_STREAMS];
   nir_variable *var_vtx_in_strip[PAN_GS_MAX_XFB_STREAMS];
   nir_variable *var_prev0[PAN_GS_MAX_XFB_STREAMS];
   nir_variable *var_prev1[PAN_GS_MAX_XFB_STREAMS];

   uint64_t gs_outputs_mask;
   uint32_t gs_out_stride_B;
   uint32_t max_vertices;
   uint32_t max_out_prims;
   uint8_t active_stream_mask;
   enum mesa_prim output_prim;
};

static bool
gs_cs_rewrite_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct gs_cs_rewrite_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_invocation_id:
      nir_def_replace(&intr->def, ctx->invocation_id);
      return true;
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&intr->def, ctx->user_prim_id_in);
      return true;
   case nir_intrinsic_load_view_index:
      nir_def_replace(&intr->def, ctx->view_idx);
      return true;
   case nir_intrinsic_load_per_vertex_input: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      nir_def *vtx_in_prim = intr->src[0].ssa;
      nir_def *off_slots = intr->src[1].ssa;
      nir_def *loc = nir_iadd_imm(b, off_slots, sem.location);

      /* Map (prim_global, vtx_in_prim) -> vs_out_buf slot index */
      nir_def *vs_slot_restart = NULL;
      nir_def *vs_slot_direct = NULL;
      nir_push_if(b, nir_ine_imm(b, ctx->has_restart_list, 0));
      {
         nir_def *idx_pos =
            nir_iadd(b, nir_imul(b, ctx->prim_global, ctx->in_vpp), vtx_in_prim);
         vs_slot_restart = nir_load_global(
            b, 1, 32,
            nir_iadd(b, ctx->in_prim_idx_addr,
                     nir_u2u64(b, nir_ishl_imm(b, idx_pos, 2))),
            .align_mul = 4);
      }
      nir_push_else(b, NULL);
      {
         nir_def *v_in_inst = gs_compute_input_vertex_in_inst(
            b, ctx->topo_mode, ctx->prim_id_in, vtx_in_prim,
            ctx->prims_per_inst, ctx->flatshade_first);
         vs_slot_direct =
            nir_iadd(b, nir_imul(b, ctx->inst_idx, ctx->verts_per_inst),
                     v_in_inst);
      }
      nir_pop_if(b, NULL);
      nir_def *vs_slot = nir_if_phi(b, vs_slot_restart, vs_slot_direct);

      /* Check if VS wrote this slot; compute compact slot index via bitcount */
      nir_def *loc_bit = nir_ishl(b, nir_imm_int64(b, 1), loc);
      nir_def *has_slot = nir_iand(
         b, nir_ult_imm(b, loc, 64),
         nir_ine_imm(b, nir_iand(b, ctx->vs_outputs_mask, loc_bit), 0));

      unsigned ncomps = intr->def.num_components;
      unsigned bs = intr->def.bit_size;
      unsigned comp = nir_intrinsic_component(intr);

      nir_def *val_present = NULL;
      nir_def *val_missing = NULL;
      nir_push_if(b, has_slot);
      {
         nir_def *below_mask =
            nir_iand(b, ctx->vs_outputs_mask, nir_iadd_imm(b, loc_bit, -1));
         nir_def *lo = nir_unpack_64_2x32_split_x(b, below_mask);
         nir_def *hi = nir_unpack_64_2x32_split_y(b, below_mask);
         nir_def *slot_idx =
            nir_iadd(b, nir_bit_count(b, lo), nir_bit_count(b, hi));
         nir_def *vtx_base = nir_iadd(
            b, ctx->vs_out_buf,
            nir_imul(b, nir_u2u64(b, vs_slot), nir_u2u64(b, ctx->vs_out_stride_B)));
         nir_def *slot_base =
            nir_iadd(b, vtx_base, nir_u2u64(b, nir_ishl_imm(b, slot_idx, 4)));

         if (bs == 16) {
            nir_def *chans[4];
            for (unsigned c = 0; c < ncomps; c++) {
               unsigned byte_off = (comp + c) * 4u + (sem.high_16bits ? 2u : 0u);
               chans[c] = nir_load_global(b, 1, 16,
                                          nir_iadd_imm(b, slot_base, byte_off),
                                          .align_mul = 2);
            }
            val_present = nir_vec(b, chans, ncomps);
         } else if (bs == 32) {
            val_present = nir_load_global(
               b, ncomps, 32, nir_iadd_imm(b, slot_base, comp * 4u),
               .align_mul = 4);
         } else {
            val_present = nir_load_global(
               b, ncomps, 64, nir_iadd_imm(b, slot_base, comp * 4u),
               .align_mul = 8);
         }
      }
      nir_push_else(b, NULL);
      {
         val_missing = nir_imm_zero(b, ncomps, bs);
      }
      nir_pop_if(b, NULL);
      nir_def *val = nir_if_phi(b, val_present, val_missing);
      nir_def_replace(&intr->def, val);
      return true;
   }
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
      unsigned off = nir_src_as_uint(*nir_get_io_offset_src(intr));
      unsigned loc = sem.location + off;
      if (loc < 64 && (ctx->gs_outputs_mask & BITFIELD64_BIT(loc))) {
         unsigned comp = nir_intrinsic_component(intr);
         unsigned wmask = nir_intrinsic_write_mask(intr);
         uint32_t slot_off = pan_gs_slot_byte_offset(ctx->gs_outputs_mask, loc);
         for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
            if (!(ctx->active_stream_mask & BITFIELD_BIT(s)))
               continue;
            unsigned smask = 0;
            u_foreach_bit(c, wmask) {
               unsigned cs = (sem.gs_streams >> (2u * c)) & 3u;
               if (cs == s)
                  smask |= BITFIELD_BIT(c);
            }
            if (!smask)
               continue;
            nir_def *ev = nir_load_var(b, ctx->var_emitted_verts[s]);
            nir_if *nif = nir_push_if(b, nir_ult_imm(b, ev, ctx->max_vertices));
            {
               nir_def *vtx_idx =
                  nir_iadd(b, nir_imul_imm(b, ctx->gid, ctx->max_vertices), ev);
               nir_def *slot_base = nir_iadd_imm(
                  b,
                  nir_iadd(b, ctx->gs_vtx_buf[s],
                           nir_imul_imm(b, nir_u2u64(b, vtx_idx),
                                        ctx->gs_out_stride_B)),
                  slot_off);
               pan_nir_gs_store_slot(b, slot_base, intr->src[0].ssa,
                                     comp, smask, sem.high_16bits);
            }
            nir_pop_if(b, nif);
         }
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_emit_vertex: {
      unsigned stream = nir_intrinsic_stream_id(intr);
      if (stream < PAN_GS_MAX_XFB_STREAMS &&
          (ctx->active_stream_mask & BITFIELD_BIT(stream)) &&
          ctx->max_vertices > 0 && ctx->max_out_prims > 0) {
         nir_def *ev = nir_load_var(b, ctx->var_emitted_verts[stream]);
         nir_if *nif = nir_push_if(b, nir_ult_imm(b, ev, ctx->max_vertices));
         {
            nir_def *cur_vtx =
               nir_iadd(b, nir_imul_imm(b, ctx->gid, ctx->max_vertices), ev);
            nir_def *vis = nir_load_var(b, ctx->var_vtx_in_strip[stream]);
            nir_def *ep = nir_load_var(b, ctx->var_emitted_prims[stream]);

            if (ctx->output_prim == MESA_PRIM_POINTS) {
               nir_def *p_slot = nir_iadd(
                  b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
               nir_store_global(
                  b, cur_vtx,
                  nir_iadd(b, ctx->gs_prim_idx_buf[stream],
                           nir_u2u64(b, nir_ishl_imm(b, p_slot, 2))),
                  .align_mul = 4);
               nir_store_var(b, ctx->var_emitted_prims[stream],
                             nir_iadd_imm(b, ep, 1), 0x1);
            } else if (ctx->output_prim == MESA_PRIM_LINE_STRIP) {
               nir_if *emit_if = nir_push_if(b, nir_uge_imm(b, vis, 1));
               {
                  nir_def *p0 = nir_load_var(b, ctx->var_prev0[stream]);
                  nir_def *p_slot = nir_iadd(
                     b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
                  nir_def *dst = nir_iadd(
                     b, ctx->gs_prim_idx_buf[stream],
                     nir_u2u64(b, nir_imul_imm(b, p_slot, 2u * sizeof(uint32_t))));
                  nir_store_global(b, nir_vec2(b, p0, cur_vtx), dst,
                                   .align_mul = 4);
                  nir_store_var(b, ctx->var_emitted_prims[stream],
                                nir_iadd_imm(b, ep, 1), 0x1);
               }
               nir_pop_if(b, emit_if);
               nir_store_var(b, ctx->var_prev0[stream], cur_vtx, 0x1);
            } else {
               /* MESA_PRIM_TRIANGLE_STRIP */
               nir_if *emit_if = nir_push_if(b, nir_uge_imm(b, vis, 2));
               {
                  nir_def *p0 = nir_load_var(b, ctx->var_prev0[stream]);
                  nir_def *p1 = nir_load_var(b, ctx->var_prev1[stream]);
                  nir_def *odd =
                     nir_ine_imm(b, nir_iand_imm(b, nir_iadd_imm(b, vis, -2), 1), 0);
                  nir_def *fsf = nir_ine_imm(b, ctx->flatshade_first, 0);
                  nir_def *v0 =
                     nir_bcsel(b, nir_iand(b, odd, nir_inot(b, fsf)), p1, p0);
                  nir_def *v1 =
                     nir_bcsel(b, odd, nir_bcsel(b, fsf, cur_vtx, p0), p1);
                  nir_def *v2 =
                     nir_bcsel(b, nir_iand(b, odd, fsf), p1, cur_vtx);
                  nir_def *p_slot = nir_iadd(
                     b, nir_imul_imm(b, ctx->gid, ctx->max_out_prims), ep);
                  nir_def *dst = nir_iadd(
                     b, ctx->gs_prim_idx_buf[stream],
                     nir_u2u64(b, nir_imul_imm(b, p_slot, 3u * sizeof(uint32_t))));
                  nir_store_global(b, nir_vec3(b, v0, v1, v2), dst,
                                   .align_mul = 4);
                  nir_store_var(b, ctx->var_emitted_prims[stream],
                                nir_iadd_imm(b, ep, 1), 0x1);
               }
               nir_pop_if(b, emit_if);
               nir_store_var(b, ctx->var_prev0[stream],
                             nir_load_var(b, ctx->var_prev1[stream]), 0x1);
               nir_store_var(b, ctx->var_prev1[stream], cur_vtx, 0x1);
            }

            nir_store_var(b, ctx->var_emitted_verts[stream],
                          nir_iadd_imm(b, ev, 1), 0x1);
            nir_store_var(b, ctx->var_vtx_in_strip[stream],
                          nir_iadd_imm(b, vis, 1), 0x1);
         }
         nir_pop_if(b, nif);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_end_primitive: {
      unsigned stream = nir_intrinsic_stream_id(intr);
      if (stream < PAN_GS_MAX_XFB_STREAMS &&
          (ctx->active_stream_mask & BITFIELD_BIT(stream)))
         nir_store_var(b, ctx->var_vtx_in_strip[stream], nir_imm_int(b, 0), 0x1);
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

bool
pan_nir_lower_gs_to_cs(nir_shader *nir, const struct pan_nir_gs_options *opts,
                       uint64_t gs_outputs_mask, uint32_t gs_out_stride_B,
                       uint32_t max_vertices, uint32_t max_out_prims,
                       enum mesa_prim output_prim, uint32_t invocations,
                       uint8_t active_stream_mask)
{
   NIR_PASS(_, nir, nir_lower_returns);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

   nir_builder b = nir_builder_at(nir_before_impl(impl));

   const struct glsl_type *u32_t = glsl_uint_type();
   nir_variable *var_ev[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_ep[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_vis[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_p0[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_variable *var_p1[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      var_ev[s] = nir_local_variable_create(impl, u32_t, "gs_ev");
      var_ep[s] = nir_local_variable_create(impl, u32_t, "gs_ep");
      var_vis[s] = nir_local_variable_create(impl, u32_t, "gs_vis");
      var_p0[s] = nir_local_variable_create(impl, u32_t, "gs_p0");
      var_p1[s] = nir_local_variable_create(impl, u32_t, "gs_p1");
   }

   const struct pan_nir_gs_callbacks *callbacks = &opts->callbacks;
   nir_def *params_addr = callbacks->load_params_addr(&b, callbacks->data);
   nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);

   nir_def *total_inv = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, total_invocations)),
      .align_mul = 4);

   nir_if *outer_if = nir_push_if(&b, nir_ult(&b, gid, total_inv));

   for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      nir_store_var(&b, var_ev[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_ep[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_vis[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_p0[s], nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_p1[s], nir_imm_int(&b, 0), 0x1);
   }

   nir_def *vs_out_buf = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, vs_out_buf_addr)),
      .align_mul = 8);
   nir_def *vs_outputs_mask = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, vs_outputs_mask)),
      .align_mul = 8);
   nir_def *in_prim_idx_addr = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, in_prim_idx_addr)),
      .align_mul = 8);
   nir_def *gs_vtx_buf_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, gs_vtx_buf_addr)),
      .align_mul = 8);
   nir_def *gs_prim_idx_buf_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, gs_prim_idx_addr)),
      .align_mul = 8);
   nir_def *gs_prim_counts_base = nir_load_global(
      &b, 1, 64,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, gs_prim_counts_addr)),
      .align_mul = 8);
   nir_def *gs_vtx_buf[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_def *gs_prim_idx_buf[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_def *gs_prim_counts_addr[PAN_GS_MAX_XFB_STREAMS] = { NULL };
   nir_def *stream_vtx_stride = NULL;
   nir_def *stream_pidx_stride = NULL;
   nir_def *stream_pcnt_stride = NULL;
   if (active_stream_mask & ~1u) {
      stream_vtx_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_exec_params, stream_vtx_stride_B)),
         .align_mul = 8);
      stream_pidx_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_exec_params, stream_pidx_stride_B)),
         .align_mul = 8);
      stream_pcnt_stride = nir_load_global(
         &b, 1, 64,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_exec_params, stream_pcnt_stride_B)),
         .align_mul = 8);
   }
   for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      if (s == 0) {
         gs_vtx_buf[s] = gs_vtx_buf_base;
         gs_prim_idx_buf[s] = gs_prim_idx_buf_base;
         gs_prim_counts_addr[s] = gs_prim_counts_base;
      } else {
         gs_vtx_buf[s] = nir_iadd(
            &b, gs_vtx_buf_base, nir_imul_imm(&b, stream_vtx_stride, s));
         gs_prim_idx_buf[s] = nir_iadd(
            &b, gs_prim_idx_buf_base, nir_imul_imm(&b, stream_pidx_stride, s));
         gs_prim_counts_addr[s] = nir_iadd(
            &b, gs_prim_counts_base, nir_imul_imm(&b, stream_pcnt_stride, s));
      }
   }
   nir_def *vs_out_stride_B = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, vs_out_stride_B)),
      .align_mul = 4);
   nir_def *prims_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, prims_per_inst)),
      .align_mul = 4);
   nir_def *topo_mode = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, topo_mode)),
      .align_mul = 4);
   nir_def *has_restart_list = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, has_restart_list)),
      .align_mul = 4);
   nir_def *flatshade_first = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, flatshade_first)),
      .align_mul = 4);
   nir_def *view_idx = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, view_index)),
      .align_mul = 4);
   nir_def *in_vpp = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, in_verts_per_prim)),
      .align_mul = 4);
   nir_def *verts_per_inst = nir_load_global(
      &b, 1, 32,
      nir_iadd_imm(&b, params_addr,
                   offsetof(struct pan_gs_exec_params, verts_per_inst)),
      .align_mul = 4);

   nir_def *invocation_id =
      invocations > 1 ? nir_umod_imm(&b, gid, invocations) : nir_imm_int(&b, 0);
   nir_def *prim_global =
      invocations > 1 ? nir_udiv_imm(&b, gid, invocations) : gid;
   nir_def *safe_ppi = nir_umax(&b, prims_per_inst, nir_imm_int(&b, 1));
   nir_def *inst_idx = nir_udiv(&b, prim_global, safe_ppi);
   nir_def *prim_id_in = nir_umod(&b, prim_global, safe_ppi);

   nir_def *user_prim_id_in = prim_id_in;
   if (opts->has_tessellation) {
      nir_def *tess_prim_id_mode = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, params_addr,
                      offsetof(struct pan_gs_exec_params, tess_prim_id_mode)),
         .align_mul = 4);
      nir_def *pid_tess = NULL, *pid_reg = NULL;
      nir_push_if(&b, nir_ine_imm(&b, tess_prim_id_mode, 0));
      {
         nir_def *tess_ib = nir_load_global(
            &b, 1, 64,
            nir_iadd_imm(&b, in_prim_idx_addr, opts->tess_index_buf_off_B),
            .align_mul = 8);
         nir_def *tess_ppi = nir_load_global(
            &b, 1, 32,
            nir_iadd_imm(&b, in_prim_idx_addr, opts->tess_patches_per_inst_off_B),
            .align_mul = 4);
         nir_def *v0 = nir_imul(&b, prim_id_in, in_vpp);
         nir_def *raw_id = nir_load_global(
            &b, 1, 32,
            nir_iadd(&b, tess_ib, nir_u2u64(&b, nir_ishl_imm(&b, v0, 2))),
            .align_mul = 4);
         nir_def *patch_global =
            nir_ushr_imm(&b, raw_id, opts->tess_prim_id_shift);
         nir_def *safe_tppi = nir_umax(&b, tess_ppi, nir_imm_int(&b, 1));
         pid_tess = nir_umod(&b, patch_global, safe_tppi);
      }
      nir_push_else(&b, NULL);
      {
         pid_reg = prim_id_in;
      }
      nir_pop_if(&b, NULL);
      user_prim_id_in = nir_if_phi(&b, pid_tess, pid_reg);
   }

   nir_cf_reinsert(&body, b.cursor);
   b.cursor = nir_after_cf_list(&outer_if->then_list);

   /* Store final emitted primitive count for each active stream */
   for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
      if (!(active_stream_mask & BITFIELD_BIT(s)))
         continue;
      nir_def *final_ep = nir_load_var(&b, var_ep[s]);
      nir_store_global(
         &b, final_ep,
         nir_iadd(&b, gs_prim_counts_addr[s],
                  nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
   }

   nir_pop_if(&b, outer_if);
   nir_progress(true, impl, nir_metadata_none);

   struct gs_cs_rewrite_ctx ctx = {
      .gid = gid,
      .invocation_id = invocation_id,
      .prim_global = prim_global,
      .inst_idx = inst_idx,
      .prim_id_in = prim_id_in,
      .user_prim_id_in = user_prim_id_in,
      .prims_per_inst = prims_per_inst,
      .verts_per_inst = verts_per_inst,
      .topo_mode = topo_mode,
      .has_restart_list = has_restart_list,
      .flatshade_first = flatshade_first,
      .view_idx = view_idx,
      .in_vpp = in_vpp,
      .vs_out_buf = vs_out_buf,
      .vs_outputs_mask = vs_outputs_mask,
      .vs_out_stride_B = vs_out_stride_B,
      .in_prim_idx_addr = in_prim_idx_addr,
      .gs_outputs_mask = gs_outputs_mask,
      .gs_out_stride_B = gs_out_stride_B,
      .max_vertices = max_vertices,
      .max_out_prims = max_out_prims,
      .active_stream_mask = active_stream_mask,
      .output_prim = output_prim,
   };
   for (unsigned s = 0; s < PAN_GS_MAX_XFB_STREAMS; s++) {
      ctx.gs_vtx_buf[s] = gs_vtx_buf[s];
      ctx.gs_prim_idx_buf[s] = gs_prim_idx_buf[s];
      ctx.var_emitted_verts[s] = var_ev[s];
      ctx.var_emitted_prims[s] = var_ep[s];
      ctx.var_vtx_in_strip[s] = var_vis[s];
      ctx.var_prev0[s] = var_p0[s];
      ctx.var_prev1[s] = var_p1[s];
   }
   nir_shader_intrinsics_pass(nir, gs_cs_rewrite_intr, nir_metadata_none, &ctx);
   return true;
}

nir_shader *
pan_nir_build_gs_rast_vs(const struct nir_shader_compiler_options *options,
                         const struct pan_nir_gs_callbacks *callbacks,
                         const char *name,
                         const struct pan_gs_output_info *collect,
                         uint32_t gs_out_stride_B, uint8_t clip_dist_count,
                         uint8_t cull_dist_count, bool writes_psiz,
                         bool writes_layer, bool writes_prim_id, bool multiview)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options,
                                                  "%s", name);
   nir_shader *nir = b.shader;
   nir->info.io_lowered = true;
   nir->info.clip_distance_array_size = clip_dist_count;
   nir->info.cull_distance_array_size = cull_dist_count;

   nir_def *vtx_idx = nir_load_vertex_id(&b);
   nir_def *gs_out_buf = callbacks->load_gs_out_buf_addr(&b, callbacks->data);
   nir_def *vtx_base = nir_iadd(
      &b, gs_out_buf, nir_imul_imm(&b, nir_u2u64(&b, vtx_idx), gs_out_stride_B));

   unsigned drv_loc = 0;

   /* Always emit VARYING_SLOT_POS */
   {
      nir_def *pos;
      if (collect->outputs_mask & VARYING_BIT_POS) {
         uint32_t off =
            pan_gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_POS);
         pos = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, vtx_base, off),
                               .align_mul = 16);
      } else {
         pos = nir_vec4(&b, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 0.0f),
                        nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
      }
      nir_io_semantics sem = {
         .location = VARYING_SLOT_POS,
         .num_slots = 1,
      };
      nir_store_output(&b, pos, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0xf,
                       .src_type = nir_type_float32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_POS;
   }

   if (writes_psiz && (collect->outputs_mask & VARYING_BIT_PSIZ)) {
      uint32_t off =
         pan_gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_PSIZ);
      nir_def *psiz = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                      .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_PSIZ,
         .num_slots = 1,
      };
      nir_store_output(&b, psiz, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_float32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_PSIZ;
   }

   if (multiview) {
      nir_def *gs_params = callbacks->load_params_addr(&b, callbacks->data);
      nir_def *layer = nir_load_global(
         &b, 1, 32,
         nir_iadd_imm(&b, gs_params,
                      offsetof(struct pan_gs_exec_params, view_index)),
         .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_LAYER,
         .num_slots = 1,
      };
      nir_store_output(&b, layer, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_LAYER;
   } else if (writes_layer && (collect->outputs_mask & VARYING_BIT_LAYER)) {
      uint32_t off =
         pan_gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_LAYER);
      nir_def *layer = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                       .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_LAYER,
         .num_slots = 1,
      };
      nir_store_output(&b, layer, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_LAYER;
   }

   if (writes_prim_id && (collect->outputs_mask & VARYING_BIT_PRIMITIVE_ID)) {
      uint32_t off =
         pan_gs_slot_byte_offset(collect->outputs_mask, VARYING_SLOT_PRIMITIVE_ID);
      nir_def *pid = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, vtx_base, off),
                                     .align_mul = 4);
      nir_io_semantics sem = {
         .location = VARYING_SLOT_PRIMITIVE_ID,
         .num_slots = 1,
      };
      nir_store_output(&b, pid, nir_imm_int(&b, 0),
                       .base = drv_loc++,
                       .write_mask = 0x1,
                       .src_type = nir_type_uint32,
                       .io_semantics = sem);
      nir->info.outputs_written |= VARYING_BIT_PRIMITIVE_ID;
   }

   /* Clip and cull distances (VARYING_SLOT_CLIP_DIST0/1, CULL_DIST0/1).
    * Emit all written components so FS can read both gl_ClipDistance and
    * gl_CullDistance (even when cull distances are packed into CLIP_DIST). */
   if (clip_dist_count > 0 || cull_dist_count > 0) {
      static const unsigned dist_locs[4] = {
         VARYING_SLOT_CLIP_DIST0,
         VARYING_SLOT_CLIP_DIST1,
         VARYING_SLOT_CULL_DIST0,
         VARYING_SLOT_CULL_DIST1,
      };
      for (unsigned di = 0; di < ARRAY_SIZE(dist_locs); di++) {
         unsigned loc = dist_locs[di];
         if (!(collect->outputs_mask & BITFIELD64_BIT(loc)))
            continue;
         uint8_t wmask = 0;
         for (unsigned c = 0; c < 4; c++) {
            if (collect->rast[loc][0].comps[c].written)
               wmask |= BITFIELD_BIT(c);
         }
         unsigned count = util_last_bit(wmask);
         if (!count)
            continue;
         uint32_t off = pan_gs_slot_byte_offset(collect->outputs_mask, loc);
         nir_def *val = nir_load_global(&b, count, 32,
                                        nir_iadd_imm(&b, vtx_base, off),
                                        .align_mul = 4);
         nir_io_semantics sem = {
            .location = loc,
            .num_slots = 1,
         };
         nir_store_output(&b, val, nir_imm_int(&b, 0),
                          .base = drv_loc++,
                          .write_mask = BITFIELD_MASK(count),
                          .src_type = nir_type_float32,
                          .io_semantics = sem);
         nir->info.outputs_written |= BITFIELD64_BIT(loc);
      }
   }

   /* Generic varyings (VARYING_SLOT_VAR0 .. VARYING_SLOT_VAR31) */
   for (unsigned loc = VARYING_SLOT_VAR0; loc < 64; loc++) {
      if (!(collect->outputs_mask & BITFIELD64_BIT(loc)))
         continue;
      uint32_t slot_off = pan_gs_slot_byte_offset(collect->outputs_mask, loc);
      nir_def *slot_base = nir_iadd_imm(&b, vtx_base, slot_off);
      bool emitted_any = false;
      unsigned slot_drv = drv_loc;

      for (unsigned h16 = 0; h16 < 2; h16++) {
         const struct pan_gs_output_slot *si = &collect->rast[loc][h16];
         unsigned c = 0;
         while (c < 4) {
            if (!si->comps[c].written) {
               c++;
               continue;
            }
            unsigned bs = si->comps[c].bit_size;
            nir_alu_type bt = si->comps[c].base_type;
            unsigned run = 1;
            while (c + run < 4 && si->comps[c + run].written &&
                   si->comps[c + run].bit_size == bs &&
                   si->comps[c + run].base_type == bt) {
               run++;
            }
            nir_def *val;
            if (bs == 16) {
               nir_def *chans[4];
               for (unsigned j = 0; j < run; j++) {
                  unsigned boff = (c + j) * 4u + (h16 ? 2u : 0u);
                  chans[j] = nir_load_global(&b, 1, 16,
                                             nir_iadd_imm(&b, slot_base, boff),
                                             .align_mul = 2);
               }
               val = nir_vec(&b, chans, run);
            } else {
               val = nir_load_global(&b, run, 32,
                                     nir_iadd_imm(&b, slot_base, c * 4u),
                                     .align_mul = 4);
            }
            nir_io_semantics sem = {
               .location = loc,
               .num_slots = 1,
               .high_16bits = h16 != 0,
            };
            nir_store_output(&b, val, nir_imm_int(&b, 0),
                             .base = slot_drv,
                             .component = c,
                             .write_mask = BITFIELD_MASK(run),
                             .src_type = bt | bs,
                             .io_semantics = sem);
            emitted_any = true;
            c += run;
         }
      }
      if (emitted_any) {
         drv_loc++;
         nir->info.outputs_written |= BITFIELD64_BIT(loc);
      }
   }

   nir->num_outputs = drv_loc;
   return nir;
}

static nir_def *
xfb_load_u32(nir_builder *b, nir_def *base, unsigned off)
{
   return nir_load_global(b, 1, 32, nir_iadd_imm(b, base, off), .align_mul = 4);
}

static nir_def *
xfb_load_u64(nir_builder *b, nir_def *base, unsigned off)
{
   return nir_load_global(b, 1, 64, nir_iadd_imm(b, base, off), .align_mul = 8);
}

static void
xfb_store_u32(nir_builder *b, nir_def *base, unsigned off, nir_def *val)
{
   nir_store_global(b, val, nir_iadd_imm(b, base, off), .align_mul = 4);
}

static void
xfb_store_u64(nir_builder *b, nir_def *base, unsigned off, nir_def *val)
{
   nir_store_global(b, val, nir_iadd_imm(b, base, off), .align_mul = 8);
}

nir_shader *
pan_nir_build_gs_prep_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options,
                                                  "%s", name);
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = callbacks->load_helper_args_addr(&b, callbacks->data);

   nir_def *ind_addr = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, indirect_draw_addr));
   nir_def *dc_addr = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, draw_count_addr));
   nir_def *ib_addr = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, index_buf_addr));
   nir_def *in_prim_idx = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, in_prim_idx_addr));
   nir_def *out_vs_p = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, out_vs_params_addr));
   nir_def *out_gs_p = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, out_gs_params_addr));
   nir_def *out_vs_d = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, out_vs_disp_addr));
   nir_def *out_gs_d = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, out_gs_disp_addr));
   nir_def *st_iav = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, stat_ia_verts_addr));
   nir_def *st_iap = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, stat_ia_prims_addr));
   nir_def *st_vsi = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, stat_vs_inv_addr));
   nir_def *st_gsi = xfb_load_u64(&b, args, offsetof(struct pan_gs_prep_args, stat_gs_inv_addr));

   nir_def *topo = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, topo));
   nir_def *idx_sz = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, index_size));
   nir_def *ib_sz = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, index_buf_size));
   nir_def *rst_en = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, restart_enable));
   nir_def *d_vcnt = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, direct_vtx_count));
   nir_def *d_icnt = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, direct_inst_count));
   nir_def *d_fidx = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, direct_first_index));
   nir_def *d_voff = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, direct_vtx_offset));
   nir_def *d_finst = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, direct_first_inst));
   nir_def *draw_id = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, draw_id));
   nir_def *gs_inv = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, gs_invocations));
   nir_def *fsf = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, flatshade_first));
   nir_def *max_vsv = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, max_vs_verts));
   nir_def *max_ip = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, max_in_prims));
   nir_def *in_vpp = xfb_load_u32(&b, args, offsetof(struct pan_gs_prep_args, in_verts_per_prim));

   nir_variable *var_vcnt = nir_local_variable_create(b.impl, glsl_uint_type(), "vcnt");
   nir_variable *var_icnt = nir_local_variable_create(b.impl, glsl_uint_type(), "icnt");
   nir_variable *var_fidx = nir_local_variable_create(b.impl, glsl_uint_type(), "fidx");
   nir_variable *var_voff = nir_local_variable_create(b.impl, glsl_uint_type(), "voff");
   nir_variable *var_finst = nir_local_variable_create(b.impl, glsl_uint_type(), "finst");

   nir_store_var(&b, var_vcnt, d_vcnt, 0x1);
   nir_store_var(&b, var_icnt, d_icnt, 0x1);
   nir_store_var(&b, var_fidx, d_fidx, 0x1);
   nir_store_var(&b, var_voff, d_voff, 0x1);
   nir_store_var(&b, var_finst, d_finst, 0x1);

   nir_push_if(&b, nir_ine_imm(&b, ind_addr, 0));
   {
      nir_def *active = nir_imm_true(&b);
      nir_push_if(&b, nir_ine_imm(&b, dc_addr, 0));
      {
         nir_def *dc = nir_load_global(&b, 1, 32, dc_addr, .align_mul = 4);
         nir_push_if(&b, nir_uge(&b, draw_id, dc));
         {
            nir_store_var(&b, var_vcnt, nir_imm_int(&b, 0), 0x1);
            nir_store_var(&b, var_icnt, nir_imm_int(&b, 0), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, var_vcnt, xfb_load_u32(&b, ind_addr, 0), 0x1);
            nir_store_var(&b, var_icnt, xfb_load_u32(&b, ind_addr, 4), 0x1);
            nir_store_var(&b, var_fidx, xfb_load_u32(&b, ind_addr, 8), 0x1);
            nir_push_if(&b, nir_ine_imm(&b, idx_sz, 0));
            {
               nir_store_var(&b, var_voff, xfb_load_u32(&b, ind_addr, 12), 0x1);
               nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 16), 0x1);
            }
            nir_push_else(&b, NULL);
            {
               nir_store_var(&b, var_voff, nir_imm_int(&b, 0), 0x1);
               nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 12), 0x1);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);
      }
      nir_push_else(&b, NULL);
      {
         (void)active;
         nir_store_var(&b, var_vcnt, xfb_load_u32(&b, ind_addr, 0), 0x1);
         nir_store_var(&b, var_icnt, xfb_load_u32(&b, ind_addr, 4), 0x1);
         nir_store_var(&b, var_fidx, xfb_load_u32(&b, ind_addr, 8), 0x1);
         nir_push_if(&b, nir_ine_imm(&b, idx_sz, 0));
         {
            nir_store_var(&b, var_voff, xfb_load_u32(&b, ind_addr, 12), 0x1);
            nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 16), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, var_voff, nir_imm_int(&b, 0), 0x1);
            nir_store_var(&b, var_finst, xfb_load_u32(&b, ind_addr, 12), 0x1);
         }
         nir_pop_if(&b, NULL);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   nir_def *vcnt = nir_load_var(&b, var_vcnt);
   nir_def *icnt = nir_load_var(&b, var_icnt);
   nir_def *fidx = nir_load_var(&b, var_fidx);
   nir_def *voff = nir_load_var(&b, var_voff);
   nir_def *finst = nir_load_var(&b, var_finst);

   /* Clamp total_vs_verts to max_vs_verts */
   nir_def *total_vsv = nir_imul(&b, vcnt, icnt);
   nir_push_if(&b, nir_ult(&b, max_vsv, total_vsv));
   {
      nir_def *safe_v = nir_umax(&b, vcnt, nir_imm_int(&b, 1));
      nir_def *clamped_i = nir_udiv(&b, max_vsv, safe_v);
      nir_push_if(&b, nir_ieq_imm(&b, clamped_i, 0));
      {
         nir_store_var(&b, var_vcnt, max_vsv, 0x1);
         nir_store_var(&b, var_icnt, nir_umin(&b, icnt, nir_imm_int(&b, 1)), 0x1);
      }
      nir_push_else(&b, NULL);
      {
         nir_store_var(&b, var_icnt, clamped_i, 0x1);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   vcnt = nir_load_var(&b, var_vcnt);
   icnt = nir_load_var(&b, var_icnt);
   total_vsv = nir_imul(&b, vcnt, icnt);

   /* Compute prims_per_inst & total_in_prims (and unroll restart if needed) */
   nir_variable *var_ppi = nir_local_variable_create(b.impl, glsl_uint_type(), "ppi");
   nir_variable *var_total_ip = nir_local_variable_create(b.impl, glsl_uint_type(), "tip");
   nir_variable *var_has_rst = nir_local_variable_create(b.impl, glsl_uint_type(), "hrst");
   nir_variable *var_ia_v = nir_local_variable_create(b.impl, glsl_uint_type(), "iav");
   nir_store_var(&b, var_ppi, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_total_ip, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_has_rst, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_ia_v, total_vsv, 0x1);

   nir_def *do_rst =
      nir_iand(&b, nir_ine_imm(&b, idx_sz, 0), nir_ine_imm(&b, rst_en, 0));
   nir_push_if(&b, nir_iand(&b, do_rst, nir_ine_imm(&b, total_vsv, 0)));
   {
      nir_store_var(&b, var_has_rst, nir_imm_int(&b, 1), 0x1);
      nir_def *rst_val = nir_bcsel(
         &b, nir_ieq_imm(&b, idx_sz, 4), nir_imm_int(&b, 0xffffffffu),
         nir_bcsel(&b, nir_ieq_imm(&b, idx_sz, 2), nir_imm_int(&b, 0xffffu),
                   nir_imm_int(&b, 0xffu)));

      /* Scan index buffer once to extract per-instance primitives into
       * in_prim_idx_addr, then replicate across instances. */
      nir_variable *v_i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
      nir_variable *v_run_start = nir_local_variable_create(b.impl, glsl_uint_type(), "rstart");
      nir_variable *v_run_len = nir_local_variable_create(b.impl, glsl_uint_type(), "rlen");
      nir_variable *v_non_rst = nir_local_variable_create(b.impl, glsl_uint_type(), "nrst");
      nir_store_var(&b, v_i, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_run_start, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_run_len, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, v_non_rst, nir_imm_int(&b, 0), 0x1);

      nir_loop *scan = nir_push_loop(&b);
      {
         nir_def *i = nir_load_var(&b, v_i);
         nir_def *at_end = nir_uge(&b, i, vcnt);
         nir_def *is_rst = at_end;

         nir_def *loaded_rst = NULL;
         nir_push_if(&b, nir_inot(&b, at_end));
         {
            nir_def *boff = nir_imul(&b, nir_iadd(&b, fidx, i), idx_sz);
            nir_def *inb = nir_ult(&b, boff, ib_sz);
            nir_def *raw = nir_imm_int(&b, 0);
            nir_def *r_ok = NULL, *r_oob = NULL;
            nir_push_if(&b, inb);
            {
               nir_def *ptr = nir_iadd(&b, ib_addr, nir_u2u64(&b, boff));
               nir_def *r32 = NULL, *rsm = NULL;
               nir_push_if(&b, nir_ieq_imm(&b, idx_sz, 4));
               r32 = nir_load_global(&b, 1, 32, ptr, .align_mul = 4);
               nir_push_else(&b, NULL);
               {
                  nir_def *r16 = NULL, *r8 = NULL;
                  nir_push_if(&b, nir_ieq_imm(&b, idx_sz, 2));
                  r16 = nir_u2u32(&b, nir_load_global(&b, 1, 16, ptr, .align_mul = 2));
                  nir_push_else(&b, NULL);
                  r8 = nir_u2u32(&b, nir_load_global(&b, 1, 8, ptr, .align_mul = 1));
                  nir_pop_if(&b, NULL);
                  rsm = nir_if_phi(&b, r16, r8);
               }
               nir_pop_if(&b, NULL);
               r_ok = nir_if_phi(&b, r32, rsm);
            }
            nir_push_else(&b, NULL);
            {
               r_oob = nir_imm_int(&b, 0);
            }
            nir_pop_if(&b, NULL);
            raw = nir_if_phi(&b, r_ok, r_oob);
            loaded_rst = nir_ieq(&b, raw, rst_val);
         }
         nir_def *else_rst = NULL;
         nir_push_else(&b, NULL);
         {
            else_rst = nir_imm_true(&b);
         }
         nir_pop_if(&b, NULL);
         is_rst = nir_if_phi(&b, loaded_rst, else_rst);

         nir_push_if(&b, is_rst);
         {
            /* Flush accumulated run [rstart .. rstart + rlen) */
            nir_def *rstart = nir_load_var(&b, v_run_start);
            nir_def *rlen = nir_load_var(&b, v_run_len);

            /* Closed-form prim count for this contiguous run */
            nir_def *rprims = nir_imm_int(&b, 0);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_POINTS), rlen, rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES),
                               nir_ushr_imm(&b, rlen, 1), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 2),
                                         nir_iadd_imm(&b, rlen, -1), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES),
                               nir_udiv_imm(&b, rlen, 3), rprims);
            rprims = nir_bcsel(&b,
                               nir_ior(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP),
                                       nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_FAN)),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 3),
                                         nir_iadd_imm(&b, rlen, -2), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES_ADJACENCY),
                               nir_ushr_imm(&b, rlen, 2), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 4),
                                         nir_iadd_imm(&b, rlen, -3), nir_imm_int(&b, 0)),
                               rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES_ADJACENCY),
                               nir_udiv_imm(&b, rlen, 6), rprims);
            rprims = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                               nir_bcsel(&b, nir_uge_imm(&b, rlen, 6),
                                         nir_ushr_imm(&b, nir_iadd_imm(&b, rlen, -4), 1),
                                         nir_imm_int(&b, 0)),
                               rprims);

            nir_variable *v_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
            nir_store_var(&b, v_p, nir_imm_int(&b, 0), 0x1);
            nir_loop *ploop = nir_push_loop(&b);
            {
               nir_def *p = nir_load_var(&b, v_p);
               nir_def *cur_ppi = nir_load_var(&b, var_ppi);
               nir_push_if(&b, nir_ior(&b, nir_uge(&b, p, rprims),
                                       nir_uge(&b, cur_ppi, max_ip)));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_variable *v_k = nir_local_variable_create(b.impl, glsl_uint_type(), "k");
               nir_store_var(&b, v_k, nir_imm_int(&b, 0), 0x1);
               nir_loop *kloop = nir_push_loop(&b);
               {
                  nir_def *k = nir_load_var(&b, v_k);
                  nir_push_if(&b, nir_uge(&b, k, in_vpp));
                  nir_jump(&b, nir_jump_break);
                  nir_pop_if(&b, NULL);

                  nir_def *rel_v = gs_compute_input_vertex_in_inst(
                     &b, topo, p, k, rprims, fsf);
                  nir_def *abs_v = nir_iadd(&b, rstart, rel_v);
                  nir_def *slot = nir_iadd(&b, nir_imul(&b, cur_ppi, in_vpp), k);
                  nir_store_global(
                     &b, abs_v,
                     nir_iadd(&b, in_prim_idx,
                              nir_u2u64(&b, nir_ishl_imm(&b, slot, 2))),
                     .align_mul = 4);
                  nir_store_var(&b, v_k, nir_iadd_imm(&b, k, 1), 0x1);
               }
               nir_pop_loop(&b, kloop);

               nir_store_var(&b, var_ppi, nir_iadd_imm(&b, cur_ppi, 1), 0x1);
               nir_store_var(&b, v_p, nir_iadd_imm(&b, p, 1), 0x1);
            }
            nir_pop_loop(&b, ploop);

            nir_push_if(&b, at_end);
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_store_var(&b, v_run_start, nir_iadd_imm(&b, i, 1), 0x1);
            nir_store_var(&b, v_run_len, nir_imm_int(&b, 0), 0x1);
         }
         nir_push_else(&b, NULL);
         {
            nir_store_var(&b, v_run_len,
                          nir_iadd_imm(&b, nir_load_var(&b, v_run_len), 1), 0x1);
            nir_store_var(&b, v_non_rst,
                          nir_iadd_imm(&b, nir_load_var(&b, v_non_rst), 1), 0x1);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, v_i, nir_iadd_imm(&b, i, 1), 0x1);
      }
      nir_pop_loop(&b, scan);

      nir_def *ppi = nir_load_var(&b, var_ppi);
      nir_def *tip = nir_umin(&b, nir_imul(&b, ppi, icnt), max_ip);
      nir_store_var(&b, var_total_ip, tip, 0x1);
      nir_store_var(&b, var_ia_v,
                    nir_imul(&b, nir_load_var(&b, v_non_rst), icnt), 0x1);

      /* Replicate instance 0's primitive index list to instances 1..icnt-1 */
      nir_push_if(&b, nir_iand(&b, nir_ugt_imm(&b, icnt, 1),
                               nir_ine_imm(&b, ppi, 0)));
      {
         nir_variable *v_inst = nir_local_variable_create(b.impl, glsl_uint_type(), "inst");
         nir_store_var(&b, v_inst, nir_imm_int(&b, 1), 0x1);
         nir_loop *iloop = nir_push_loop(&b);
         {
            nir_def *inst = nir_load_var(&b, v_inst);
            nir_push_if(&b, nir_uge(&b, inst, icnt));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_def *v_base = nir_imul(&b, inst, vcnt);
            nir_def *p_base = nir_imul(&b, inst, ppi);
            nir_variable *v_j = nir_local_variable_create(b.impl, glsl_uint_type(), "j");
            nir_store_var(&b, v_j, nir_imm_int(&b, 0), 0x1);
            nir_def *elems = nir_imul(&b, ppi, in_vpp);
            nir_loop *jloop = nir_push_loop(&b);
            {
               nir_def *j = nir_load_var(&b, v_j);
               nir_def *dst_elem = nir_iadd(&b, nir_imul(&b, p_base, in_vpp), j);
               nir_push_if(&b, nir_ior(&b, nir_uge(&b, j, elems),
                                       nir_uge(&b, dst_elem,
                                               nir_imul(&b, max_ip, in_vpp))));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_def *src_v = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b, in_prim_idx, nir_u2u64(&b, nir_ishl_imm(&b, j, 2))),
                  .align_mul = 4);
               nir_store_global(
                  &b, nir_iadd(&b, src_v, v_base),
                  nir_iadd(&b, in_prim_idx,
                           nir_u2u64(&b, nir_ishl_imm(&b, dst_elem, 2))),
                  .align_mul = 4);
               nir_store_var(&b, v_j, nir_iadd_imm(&b, j, 1), 0x1);
            }
            nir_pop_loop(&b, jloop);
            nir_store_var(&b, v_inst, nir_iadd_imm(&b, inst, 1), 0x1);
         }
         nir_pop_loop(&b, iloop);
      }
      nir_pop_if(&b, NULL);
   }
   nir_push_else(&b, NULL);
   {
      nir_def *ppi = nir_imm_int(&b, 0);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_POINTS), vcnt, ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES),
                      nir_ushr_imm(&b, vcnt, 1), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 2),
                                nir_iadd_imm(&b, vcnt, -1), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES),
                      nir_udiv_imm(&b, vcnt, 3), ppi);
      ppi = nir_bcsel(&b,
                      nir_ior(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP),
                              nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_FAN)),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 3),
                                nir_iadd_imm(&b, vcnt, -2), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINES_ADJACENCY),
                      nir_ushr_imm(&b, vcnt, 2), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_LINE_STRIP_ADJACENCY),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 4),
                                nir_iadd_imm(&b, vcnt, -3), nir_imm_int(&b, 0)),
                      ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLES_ADJACENCY),
                      nir_udiv_imm(&b, vcnt, 6), ppi);
      ppi = nir_bcsel(&b, nir_ieq_imm(&b, topo, MESA_PRIM_TRIANGLE_STRIP_ADJACENCY),
                      nir_bcsel(&b, nir_uge_imm(&b, vcnt, 6),
                                nir_ushr_imm(&b, nir_iadd_imm(&b, vcnt, -4), 1),
                                nir_imm_int(&b, 0)),
                      ppi);
      nir_store_var(&b, var_ppi, ppi, 0x1);
      nir_store_var(&b, var_total_ip,
                    nir_umin(&b, nir_imul(&b, ppi, icnt), max_ip), 0x1);
   }
   nir_pop_if(&b, NULL);

   nir_def *ppi = nir_load_var(&b, var_ppi);
   nir_def *tip = nir_load_var(&b, var_total_ip);
   nir_def *hrst = nir_load_var(&b, var_has_rst);
   nir_def *total_inv = nir_imul(&b, tip, gs_inv);
   nir_def *ia_v = nir_load_var(&b, var_ia_v);

   /* Populate out_vs_params (struct pan_gs_vs_params) */
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, verts_per_inst), vcnt);
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, instance_count), icnt);
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, first_index), fidx);
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, vertex_offset), voff);
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, first_vertex),
                 nir_bcsel(&b, nir_ine_imm(&b, idx_sz, 0), voff, fidx));
   xfb_store_u32(&b, out_vs_p, offsetof(struct pan_gs_vs_params, base_instance), finst);

   /* Populate out_gs_params (struct pan_gs_exec_params) */
   xfb_store_u32(&b, out_gs_p, offsetof(struct pan_gs_exec_params, prims_per_inst), ppi);
   xfb_store_u32(&b, out_gs_p, offsetof(struct pan_gs_exec_params, total_invocations), total_inv);
   xfb_store_u32(&b, out_gs_p, offsetof(struct pan_gs_exec_params, has_restart_list), hrst);
   xfb_store_u32(&b, out_gs_p, offsetof(struct pan_gs_exec_params, verts_per_inst), vcnt);

   /* Write indirect compute dispatch grids */
   nir_def *vs_wgs = nir_bcsel(&b, nir_ine_imm(&b, total_vsv, 0),
                               nir_ushr_imm(&b, nir_iadd_imm(&b, total_vsv, 63), 6),
                               nir_imm_int(&b, 0));
   nir_def *vs_y = nir_bcsel(&b, nir_ine_imm(&b, vs_wgs, 0), nir_imm_int(&b, 1), nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_vs_d, 0, vs_wgs);
   xfb_store_u32(&b, out_vs_d, 4, vs_y);
   xfb_store_u32(&b, out_vs_d, 8, vs_y);

   nir_def *gs_wgs = nir_bcsel(&b, nir_ine_imm(&b, total_inv, 0),
                               nir_ushr_imm(&b, nir_iadd_imm(&b, total_inv, 63), 6),
                               nir_imm_int(&b, 0));
   nir_def *gs_y = nir_bcsel(&b, nir_ine_imm(&b, gs_wgs, 0), nir_imm_int(&b, 1), nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_gs_d, 0, gs_wgs);
   xfb_store_u32(&b, out_gs_d, 4, gs_y);
   xfb_store_u32(&b, out_gs_d, 8, gs_y);

   /* Update pipeline statistics */
   nir_push_if(&b, nir_ine_imm(&b, st_iav, 0));
   nir_global_atomic(&b, 64, st_iav, nir_u2u64(&b, ia_v), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_iap, 0));
   nir_global_atomic(&b, 64, st_iap, nir_u2u64(&b, tip), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_vsi, 0));
   nir_global_atomic(&b, 64, st_vsi, nir_u2u64(&b, ia_v), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   nir_push_if(&b, nir_ine_imm(&b, st_gsi, 0));
   nir_global_atomic(&b, 64, st_gsi, nir_u2u64(&b, total_inv), .atomic_op = nir_atomic_op_iadd);
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;
   return b.shader;
}

static void
gs_copy_flat_vertex(nir_builder *b, nir_def *vtx_buf, nir_def *stride_B,
                    nir_def *flat_mask, nir_def *pv, nir_def *src, nir_def *dst)
{
   nir_def *pv_off = nir_imul(b, pv, stride_B);
   nir_def *src_off = nir_imul(b, src, stride_B);
   nir_def *dst_off = nir_imul(b, dst, stride_B);
   nir_variable *slot = nir_local_variable_create(b->impl, glsl_uint_type(), "slot");
   nir_store_var(b, slot, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   {
      nir_def *i = nir_load_var(b, slot);
      nir_def *off = nir_ishl_imm(b, i, 4);
      nir_push_if(b, nir_uge(b, off, stride_B));
      nir_jump(b, nir_jump_break);
      nir_pop_if(b, NULL);

      nir_def *bit = nir_ishl(b, nir_imm_int64(b, 1), i);
      nir_def *flat = nir_ine_imm(b, nir_iand(b, flat_mask, bit), 0);
      nir_def *from = nir_iadd(b, nir_bcsel(b, flat, pv_off, src_off), off);
      nir_def *to = nir_iadd(b, dst_off, off);
      nir_def *val = nir_load_global(b, 4, 32,
                                     nir_iadd(b, vtx_buf, nir_u2u64(b, from)),
                                     .align_mul = 16);
      nir_store_global(b, val, nir_iadd(b, vtx_buf, nir_u2u64(b, to)),
                       .align_mul = 16);
      nir_store_var(b, slot, nir_iadd_imm(b, i, 1), 1);
   }
   nir_pop_loop(b, loop);
}

static nir_shader *
build_gs_compact_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name, bool flat)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options,
                                                  "%s", name);
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = callbacks->load_helper_args_addr(&b, callbacks->data);

   nir_def *gs_p = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, gs_params_addr));
   nir_def *vtx_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, gs_vtx_buf_addr));
   nir_def *pidx_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, gs_prim_idx_addr));
   nir_def *pcnt_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, gs_prim_counts_addr));
   nir_def *out_ib = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, out_ib_addr));
   nir_def *out_ind = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, out_indirect_addr));
   nir_def *st_gsp = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, stat_gs_prims_addr));
   nir_def *st_ci = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, stat_clip_inv_addr));
   nir_def *st_cp = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, stat_clip_prims_addr));
   nir_def *st_pg = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, prims_gen_query_addr));

   nir_def *max_ppi = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, max_out_prims_per_inv));
   nir_def *out_vpp = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, out_vpp));
   nir_def *stride_B = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, gs_out_stride_B));
   nir_def *max_oix = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, max_out_indices));
   nir_def *pos_off = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, pos_slot_off_B));
   nir_def *cull_off = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, cull_slot_off_B));
   nir_def *cull_base = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, cull_clip_base));
   nir_def *cull_cnt = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, cull_dist_count));
   nir_def *vp_off = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, vp_slot_off_B));
   nir_def *flt_vp = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, filter_vp_enable));
   nir_def *tgt_vp = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, target_vp_idx));
   nir_def *vp_cnt = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, vp_count));
   nir_def *poly_mode = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, poly_mode));
   nir_def *do_fc = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, do_face_cull));
   nir_def *front_cw = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, front_cw));
   nir_def *cull_f = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, cull_front));
   nir_def *cull_b = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, cull_back));
   nir_def *vp_flip = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, vp_flip_sign));
   nir_def *prov_last = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, provoking_last));
   nir_def *wr_stats = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, write_stats));

   nir_variable *var_extra = NULL;
   nir_def *flat_mask = NULL, *extra_limit = NULL;
   if (flat) {
      flat_mask = xfb_load_u64(&b, args, offsetof(struct pan_gs_compact_args, flat_slot_mask));
      extra_limit = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, extra_vtx_limit));
      nir_def *base = xfb_load_u32(&b, args, offsetof(struct pan_gs_compact_args, extra_vtx_base));
      var_extra = nir_local_variable_create(b.impl, glsl_uint_type(), "extra");
      nir_store_var(&b, var_extra, base, 1);
   }

   nir_def *total_inv = xfb_load_u32(&b, gs_p, offsetof(struct pan_gs_exec_params, total_invocations));

   nir_variable *var_gid = nir_local_variable_create(b.impl, glsl_uint_type(), "gid");
   nir_variable *var_oc = nir_local_variable_create(b.impl, glsl_uint_type(), "oc");
   nir_variable *var_emitted = nir_local_variable_create(b.impl, glsl_uint_type(), "emitted");
   nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_oc, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_emitted, nir_imm_int(&b, 0), 0x1);

   nir_loop *gloop = nir_push_loop(&b);
   {
      nir_def *gid = nir_load_var(&b, var_gid);
      nir_push_if(&b, nir_uge(&b, gid, total_inv));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *cnt = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
      cnt = nir_umin(&b, cnt, max_ppi);
      nir_store_var(&b, var_emitted,
                    nir_iadd(&b, nir_load_var(&b, var_emitted), cnt), 0x1);

      nir_variable *var_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
      nir_store_var(&b, var_p, nir_imm_int(&b, 0), 0x1);
      nir_loop *ploop = nir_push_loop(&b);
      {
         nir_def *p = nir_load_var(&b, var_p);
         nir_push_if(&b, nir_uge(&b, p, cnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *p_slot = nir_iadd(&b, nir_imul(&b, gid, max_ppi), p);
         nir_def *src_ptr = nir_iadd(
            &b, pidx_buf,
            nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, p_slot, out_vpp), 4)));

         nir_def *v0 = nir_load_global(&b, 1, 32, src_ptr, .align_mul = 4);
         nir_def *v1_load = NULL;
         nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
         v1_load = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 4), .align_mul = 4);
         nir_pop_if(&b, NULL);
         nir_def *v1 = nir_if_phi(&b, v1_load, v0);

         nir_def *v2_load = NULL;
         nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
         v2_load = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 8), .align_mul = 4);
         nir_pop_if(&b, NULL);
         nir_def *v2 = nir_if_phi(&b, v2_load, v0);

         nir_variable *var_keep = nir_local_variable_create(b.impl, glsl_bool_type(), "keep");
         nir_store_var(&b, var_keep, nir_imm_true(&b), 0x1);

         /* Viewport filter */
         nir_push_if(&b, nir_ine_imm(&b, flt_vp, 0));
         {
            nir_def *pv_vtx = nir_bcsel(
               &b, nir_ine_imm(&b, prov_last, 0),
               nir_bcsel(&b, nir_ieq_imm(&b, out_vpp, 3), v2,
                         nir_bcsel(&b, nir_ieq_imm(&b, out_vpp, 2), v1, v0)),
               v0);
            nir_def *vp_ptr = nir_iadd(
               &b,
               nir_iadd(&b, vtx_buf,
                        nir_imul(&b, nir_u2u64(&b, pv_vtx), nir_u2u64(&b, stride_B))),
               nir_u2u64(&b, vp_off));
            nir_def *vp_val = nir_load_global(&b, 1, 32, vp_ptr, .align_mul = 4);
            vp_val = nir_bcsel(&b, nir_ult(&b, vp_val, vp_cnt), vp_val, nir_imm_int(&b, 0));
            nir_push_if(&b, nir_ine(&b, vp_val, tgt_vp));
            nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         /* CullDistance check */
         nir_push_if(&b, nir_iand(&b, nir_load_var(&b, var_keep),
                                  nir_ine_imm(&b, cull_cnt, 0)));
         {
            nir_variable *var_c = nir_local_variable_create(b.impl, glsl_uint_type(), "c");
            nir_store_var(&b, var_c, nir_imm_int(&b, 0), 0x1);
            nir_loop *cloop = nir_push_loop(&b);
            {
               nir_def *c = nir_load_var(&b, var_c);
               nir_push_if(&b, nir_uge(&b, c, cull_cnt));
               nir_jump(&b, nir_jump_break);
               nir_pop_if(&b, NULL);

               nir_def *comb = nir_iadd(&b, cull_base, c);
               nir_def *coff = nir_iadd(&b, cull_off, nir_ishl_imm(&b, comb, 2));
               nir_def *c0 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v0), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *c1 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v1), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *c2 = nir_load_global(
                  &b, 1, 32,
                  nir_iadd(&b,
                           nir_iadd(&b, vtx_buf,
                                    nir_imul(&b, nir_u2u64(&b, v2), nir_u2u64(&b, stride_B))),
                           nir_u2u64(&b, coff)),
                  .align_mul = 4);
               nir_def *n0 = nir_flt(&b, c0, nir_imm_float(&b, 0.0f));
               nir_def *n1 = nir_bcsel(&b, nir_uge_imm(&b, out_vpp, 2),
                                       nir_flt(&b, c1, nir_imm_float(&b, 0.0f)),
                                       nir_imm_true(&b));
               nir_def *n2 = nir_bcsel(&b, nir_uge_imm(&b, out_vpp, 3),
                                       nir_flt(&b, c2, nir_imm_float(&b, 0.0f)),
                                       nir_imm_true(&b));
               nir_push_if(&b, nir_iand(&b, nir_iand(&b, n0, n1), n2));
               {
                  nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
                  nir_jump(&b, nir_jump_break);
               }
               nir_pop_if(&b, NULL);
               nir_store_var(&b, var_c, nir_iadd_imm(&b, c, 1), 0x1);
            }
            nir_pop_loop(&b, cloop);
         }
         nir_pop_if(&b, NULL);

         /* Face culling for non-solid triangle polygonMode */
         nir_push_if(&b, nir_iand(&b, nir_load_var(&b, var_keep),
                                  nir_ine_imm(&b, do_fc, 0)));
         {
            nir_def *p0 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v0), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *p1 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v1), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *p2 = nir_load_global(
               &b, 4, 32,
               nir_iadd(&b,
                        nir_iadd(&b, vtx_buf,
                                 nir_imul(&b, nir_u2u64(&b, v2), nir_u2u64(&b, stride_B))),
                        nir_u2u64(&b, pos_off)),
               .align_mul = 16);
            nir_def *x0 = nir_channel(&b, p0, 0), *y0 = nir_channel(&b, p0, 1), *w0 = nir_channel(&b, p0, 3);
            nir_def *x1 = nir_channel(&b, p1, 0), *y1 = nir_channel(&b, p1, 1), *w1 = nir_channel(&b, p1, 3);
            nir_def *x2 = nir_channel(&b, p2, 0), *y2 = nir_channel(&b, p2, 1), *w2 = nir_channel(&b, p2, 3);
            nir_def *det = nir_fadd(
               &b,
               nir_fadd(&b,
                        nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x0, y1), nir_fmul(&b, x1, y0)), w2),
                        nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x1, y2), nir_fmul(&b, x2, y1)), w0)),
               nir_fmul(&b, nir_fsub(&b, nir_fmul(&b, x2, y0), nir_fmul(&b, x0, y2)), w1));
            det = nir_bcsel(&b, nir_ine_imm(&b, vp_flip, 0), nir_fneg(&b, det), det);
            nir_def *is_cw = nir_flt(&b, nir_imm_float(&b, 0.0f), det);
            nir_def *is_front = nir_bcsel(&b, nir_ine_imm(&b, front_cw, 0), is_cw, nir_inot(&b, is_cw));
            nir_def *culled = nir_bcsel(&b, is_front,
                                        nir_ine_imm(&b, cull_f, 0),
                                        nir_ine_imm(&b, cull_b, 0));
            nir_def *both = nir_iand(&b, nir_ine_imm(&b, cull_f, 0),
                                     nir_ine_imm(&b, cull_b, 0));
            nir_push_if(&b, nir_ior(&b, culled, both));
            nir_store_var(&b, var_keep, nir_imm_false(&b), 0x1);
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         /* Emit surviving primitive indices */
         nir_def *keep = nir_load_var(&b, var_keep);
         nir_def *extra = NULL, *next_extra = NULL;
         if (flat) {
            extra = nir_load_var(&b, var_extra);
            next_extra = nir_iadd(&b, extra, poly_mode);
            keep = nir_iand(&b, keep, nir_uge(&b, extra_limit, next_extra));
         }
         nir_push_if(&b, keep);
         {
            nir_def *oc = nir_load_var(&b, var_oc);
            nir_def *last = nir_ine_imm(&b, prov_last, 0);
            nir_def *pv = nir_bcsel(&b, last, v2, v0);
            if (flat) {
               gs_copy_flat_vertex(&b, vtx_buf, stride_B, flat_mask, pv, v1, extra);
               nir_store_var(&b, var_extra, next_extra, 1);
            }
            nir_push_if(&b, nir_ieq_imm(&b, poly_mode, 1));
            {
               /* LINE mode for triangles: 3 edges = 6 indices */
               nir_push_if(&b, nir_uge(&b, max_oix, nir_iadd_imm(&b, oc, 6)));
               {
                  nir_def *dst = nir_iadd(&b, out_ib, nir_u2u64(&b, nir_ishl_imm(&b, oc, 2)));
                  nir_def *end = flat ? nir_bcsel(&b, last, extra, v1) : v1;
                  nir_def *start = flat ? nir_bcsel(&b, last, v1, extra) : v1;
                  nir_def *closing = flat ? nir_vec2(&b, v0, v2) : nir_vec2(&b, v2, v0);
                  nir_store_global(&b, nir_vec2(&b, v0, end), dst, .align_mul = 4);
                  nir_store_global(&b, nir_vec2(&b, start, v2), nir_iadd_imm(&b, dst, 8), .align_mul = 4);
                  nir_store_global(&b, closing, nir_iadd_imm(&b, dst, 16), .align_mul = 4);
                  nir_store_var(&b, var_oc, nir_iadd_imm(&b, oc, 6), 0x1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_push_else(&b, NULL);
            {
               /* FILL (or POINT mode for triangles -> 3 points): emit out_vpp indices */
               nir_push_if(&b, nir_uge(&b, max_oix, nir_iadd(&b, oc, out_vpp)));
               {
                  nir_def *dst = nir_iadd(&b, out_ib, nir_u2u64(&b, nir_ishl_imm(&b, oc, 2)));
                  nir_def *idx0 = v0, *idx1 = v1, *idx2 = v2;
                  if (flat) {
                     nir_def *other = nir_bcsel(&b, last, v0, v2);
                     nir_def *copy = nir_iadd_imm(&b, extra, 1);
                     gs_copy_flat_vertex(&b, vtx_buf, stride_B, flat_mask, pv, other, copy);
                     idx0 = nir_bcsel(&b, last, copy, v0);
                     idx1 = extra;
                     idx2 = nir_bcsel(&b, last, v2, copy);
                  }
                  nir_store_global(&b, idx0, dst, .align_mul = 4);
                  nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
                  nir_store_global(&b, idx1, nir_iadd_imm(&b, dst, 4), .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
                  nir_store_global(&b, idx2, nir_iadd_imm(&b, dst, 8), .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_store_var(&b, var_oc, nir_iadd(&b, oc, out_vpp), 0x1);
               }
               nir_pop_if(&b, NULL);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, var_p, nir_iadd_imm(&b, p, 1), 0x1);
      }
      nir_pop_loop(&b, ploop);

      nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
   }
   nir_pop_loop(&b, gloop);

   nir_def *final_oc = nir_load_var(&b, var_oc);
   nir_def *total_emitted = nir_load_var(&b, var_emitted);

   xfb_store_u32(&b, out_ind, 0, final_oc);
   xfb_store_u32(&b, out_ind, 4,
                 nir_bcsel(&b, nir_ine_imm(&b, final_oc, 0),
                           nir_imm_int(&b, 1), nir_imm_int(&b, 0)));
   xfb_store_u32(&b, out_ind, 8, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind, 12, nir_imm_int(&b, 0));
   xfb_store_u32(&b, out_ind, 16, nir_imm_int(&b, 0));

   nir_push_if(&b, nir_ine_imm(&b, wr_stats, 0));
   {
      nir_push_if(&b, nir_ine_imm(&b, st_gsp, 0));
      nir_global_atomic(&b, 64, st_gsp, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_ci, 0));
      nir_global_atomic(&b, 64, st_ci, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_cp, 0));
      nir_global_atomic(&b, 64, st_cp, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);

      nir_push_if(&b, nir_ine_imm(&b, st_pg, 0));
      nir_global_atomic(&b, 64, st_pg, nir_u2u64(&b, total_emitted), .atomic_op = nir_atomic_op_iadd);
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;
   return b.shader;
}

nir_shader *
pan_nir_build_gs_compact_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   return build_gs_compact_shader(options, callbacks, name, false);
}

nir_shader *
pan_nir_build_gs_compact_flat_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   return build_gs_compact_shader(options, callbacks, name, true);
}

nir_shader *
pan_nir_build_gs_xfb_prep_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options,
                                                  "%s", name);
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = callbacks->load_helper_args_addr(&b, callbacks->data);

   nir_def *gs_p = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, gs_params_addr));
   nir_def *pidx_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, gs_prim_idx_addr));
   nir_def *pcnt_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, gs_prim_counts_addr));
   nir_def *counters_gpu = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, counters_gpu));
   nir_def *query_ptr = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, xfb_query_ptr));
   nir_def *out_vidx = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, out_vtx_idx_addr));
   nir_def *out_cargs = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, out_copy_args_addr));
   nir_def *out_disp = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, out_dispatch_addr));

   nir_def *bufs_written = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, buffers_written));
   nir_def *max_ppi = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, max_out_prims_per_inv));
   nir_def *out_vpp = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, out_vpp));
   nir_def *max_ov = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, max_out_verts));
   nir_def *pg_query_ptr = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, prims_gen_query_ptr));
   nir_def *stat_gs_prims = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, stat_gs_prims_addr));

   nir_def *total_inv = xfb_load_u32(&b, gs_p, offsetof(struct pan_gs_exec_params, total_invocations));

   /* Pass 1: count total emitted primitives across all GS invocations */
   nir_variable *var_gid = nir_local_variable_create(b.impl, glsl_uint_type(), "gid");
   nir_variable *var_emitted = nir_local_variable_create(b.impl, glsl_uint_type(), "emitted");
   nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
   nir_store_var(&b, var_emitted, nir_imm_int(&b, 0), 0x1);

   nir_loop *cnt_loop = nir_push_loop(&b);
   {
      nir_def *gid = nir_load_var(&b, var_gid);
      nir_push_if(&b, nir_uge(&b, gid, total_inv));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *cnt = nir_load_global(
         &b, 1, 32,
         nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
         .align_mul = 4);
      cnt = nir_umin(&b, cnt, max_ppi);
      nir_store_var(&b, var_emitted,
                    nir_iadd(&b, nir_load_var(&b, var_emitted), cnt), 0x1);
      nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
   }
   nir_pop_loop(&b, cnt_loop);

   nir_def *total_emitted = nir_load_var(&b, var_emitted);

   /* Compute how many complete primitives fit in all active XFB buffers */
   nir_variable *pw_v = nir_local_variable_create(b.impl, glsl_uint_type(), "pw");
   nir_variable *any_bound_v = nir_local_variable_create(b.impl, glsl_bool_type(), "any_bound");
   nir_store_var(&b, pw_v, total_emitted, 0x1);
   nir_store_var(&b, any_bound_v, nir_imm_false(&b), 0x1);

   nir_def *has_counters = nir_ine_imm(&b, counters_gpu, 0);
   nir_def *cur_offs[PAN_GS_MAX_XFB_BUFFERS];
   nir_def *baddrs[PAN_GS_MAX_XFB_BUFFERS];
   nir_def *bsizes[PAN_GS_MAX_XFB_BUFFERS];
   nir_def *bstrides[PAN_GS_MAX_XFB_BUFFERS];
   nir_def *bactive[PAN_GS_MAX_XFB_BUFFERS];

   for (unsigned i = 0; i < PAN_GS_MAX_XFB_BUFFERS; i++) {
      nir_def *co_load = NULL, *co_zero = NULL;
      nir_push_if(&b, has_counters);
      co_load = xfb_load_u32(&b, counters_gpu, i * 4);
      nir_push_else(&b, NULL);
      co_zero = nir_imm_int(&b, 0);
      nir_pop_if(&b, NULL);
      cur_offs[i] = nir_if_phi(&b, co_load, co_zero);

      baddrs[i] = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_prep_args, bound_addrs) + i * 8);
      bsizes[i] = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, bound_sizes) + i * 4);
      bstrides[i] = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_prep_args, strides) + i * 4);

      nir_def *is_written = nir_ine_imm(&b, nir_iand_imm(&b, bufs_written, BITFIELD_BIT(i)), 0);
      nir_def *has_buf = nir_ine_imm(&b, baddrs[i], 0);
      nir_def *has_stride = nir_ine_imm(&b, bstrides[i], 0);
      bactive[i] = nir_iand(&b, nir_iand(&b, is_written, has_buf),
                            nir_iand(&b, has_stride, has_counters));

      nir_push_if(&b, bactive[i]);
      {
         nir_store_var(&b, any_bound_v, nir_imm_true(&b), 0x1);
         nir_def *prim_bytes = nir_imul(&b, out_vpp, bstrides[i]);
         nir_def *avail = nir_bcsel(&b, nir_ult(&b, cur_offs[i], bsizes[i]),
                                    nir_isub(&b, bsizes[i], cur_offs[i]),
                                    nir_imm_int(&b, 0));
         nir_def *avail_prims = nir_udiv(&b, avail, prim_bytes);
         nir_store_var(&b, pw_v, nir_umin(&b, nir_load_var(&b, pw_v), avail_prims), 0x1);
      }
      nir_pop_if(&b, NULL);
   }

   nir_def *max_prims_cap = nir_udiv(&b, max_ov, out_vpp);
   nir_def *prims_written = nir_bcsel(
      &b, nir_load_var(&b, any_bound_v),
      nir_umin(&b, nir_load_var(&b, pw_v), max_prims_cap),
      nir_imm_int(&b, 0));
   nir_def *total_verts = nir_imul(&b, prims_written, out_vpp);

   /* Write effective buffer addresses into copy args and advance byte counters */
   for (unsigned i = 0; i < PAN_GS_MAX_XFB_BUFFERS; i++) {
      nir_def *eff_addr = nir_bcsel(
         &b, bactive[i],
         nir_iadd(&b, baddrs[i], nir_u2u64(&b, cur_offs[i])),
         nir_imm_int64(&b, 0));
      xfb_store_u64(&b, out_cargs,
                    offsetof(struct pan_gs_xfb_copy_args, eff_buf_addrs) + i * 8,
                    eff_addr);
      nir_push_if(&b, bactive[i]);
      {
         nir_def *new_off =
            nir_iadd(&b, cur_offs[i], nir_imul(&b, total_verts, bstrides[i]));
         xfb_store_u32(&b, counters_gpu, i * 4, new_off);
      }
      nir_pop_if(&b, NULL);
   }
   xfb_store_u32(&b, out_cargs, offsetof(struct pan_gs_xfb_copy_args, total_verts),
                 total_verts);

   /* Update transform feedback stream query (written, needed) */
   nir_push_if(&b, nir_ine_imm(&b, query_ptr, 0));
   {
      nir_def *old_w = xfb_load_u64(&b, query_ptr, 0);
      nir_def *old_n = xfb_load_u64(&b, query_ptr, 8);
      xfb_store_u64(&b, query_ptr, 0, nir_iadd(&b, old_w, nir_u2u64(&b, prims_written)));
      xfb_store_u64(&b, query_ptr, 8, nir_iadd(&b, old_n, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Update primitives generated query for non-rasterized streams */
   nir_push_if(&b, nir_ine_imm(&b, pg_query_ptr, 0));
   {
      nir_def *old_pg = xfb_load_u64(&b, pg_query_ptr, 0);
      xfb_store_u64(&b, pg_query_ptr, 0,
                    nir_iadd(&b, old_pg, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Update GS_PRIMITIVES pipeline statistic for non-rasterized streams */
   nir_push_if(&b, nir_ine_imm(&b, stat_gs_prims, 0));
   {
      nir_def *old_gp = xfb_load_u64(&b, stat_gs_prims, 0);
      xfb_store_u64(&b, stat_gs_prims, 0,
                    nir_iadd(&b, old_gp, nir_u2u64(&b, total_emitted)));
   }
   nir_pop_if(&b, NULL);

   /* Pass 2: flatten first prims_written primitives' vertex indices */
   nir_push_if(&b, nir_ine_imm(&b, prims_written, 0));
   {
      nir_variable *var_op = nir_local_variable_create(b.impl, glsl_uint_type(), "op");
      nir_store_var(&b, var_gid, nir_imm_int(&b, 0), 0x1);
      nir_store_var(&b, var_op, nir_imm_int(&b, 0), 0x1);

      nir_loop *gloop = nir_push_loop(&b);
      {
         nir_def *gid = nir_load_var(&b, var_gid);
         nir_def *op = nir_load_var(&b, var_op);
         nir_push_if(&b, nir_ior(&b, nir_uge(&b, gid, total_inv),
                                 nir_uge(&b, op, prims_written)));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *cnt = nir_load_global(
            &b, 1, 32,
            nir_iadd(&b, pcnt_buf, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2))),
            .align_mul = 4);
         cnt = nir_umin(&b, cnt, max_ppi);

         nir_variable *var_p = nir_local_variable_create(b.impl, glsl_uint_type(), "p");
         nir_store_var(&b, var_p, nir_imm_int(&b, 0), 0x1);
         nir_loop *ploop = nir_push_loop(&b);
         {
            nir_def *p = nir_load_var(&b, var_p);
            nir_def *cur_op = nir_load_var(&b, var_op);
            nir_push_if(&b, nir_ior(&b, nir_uge(&b, p, cnt),
                                    nir_uge(&b, cur_op, prims_written)));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, NULL);

            nir_def *p_slot = nir_iadd(&b, nir_imul(&b, gid, max_ppi), p);
            nir_def *src_ptr = nir_iadd(
               &b, pidx_buf,
               nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, p_slot, out_vpp), 4)));
            nir_def *dst_ptr = nir_iadd(
               &b, out_vidx,
               nir_u2u64(&b, nir_imul_imm(&b, nir_imul(&b, cur_op, out_vpp), 4)));

            nir_def *v0 = nir_load_global(&b, 1, 32, src_ptr, .align_mul = 4);
            nir_store_global(&b, v0, dst_ptr, .align_mul = 4);
            nir_push_if(&b, nir_uge_imm(&b, out_vpp, 2));
            {
               nir_def *v1 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 4), .align_mul = 4);
               nir_store_global(&b, v1, nir_iadd_imm(&b, dst_ptr, 4), .align_mul = 4);
            }
            nir_pop_if(&b, NULL);
            nir_push_if(&b, nir_uge_imm(&b, out_vpp, 3));
            {
               nir_def *v2 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, src_ptr, 8), .align_mul = 4);
               nir_store_global(&b, v2, nir_iadd_imm(&b, dst_ptr, 8), .align_mul = 4);
            }
            nir_pop_if(&b, NULL);

            nir_store_var(&b, var_op, nir_iadd_imm(&b, cur_op, 1), 0x1);
            nir_store_var(&b, var_p, nir_iadd_imm(&b, p, 1), 0x1);
         }
         nir_pop_loop(&b, ploop);

         nir_store_var(&b, var_gid, nir_iadd_imm(&b, gid, 1), 0x1);
      }
      nir_pop_loop(&b, gloop);
   }
   nir_pop_if(&b, NULL);

   /* Dispatch at least 1 workgroup (gs_xfb_copy checks tid < total_verts) */
   nir_def *wg_x = nir_umax(&b, nir_ushr_imm(&b, nir_iadd_imm(&b, total_verts, 63), 6),
                            nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 0, wg_x);
   xfb_store_u32(&b, out_disp, 4, nir_imm_int(&b, 1));
   xfb_store_u32(&b, out_disp, 8, nir_imm_int(&b, 1));

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;
   return b.shader;
}

nir_shader *
pan_nir_build_gs_xfb_copy_shader(
   const struct nir_shader_compiler_options *options,
   const struct pan_nir_gs_callbacks *callbacks, const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options,
                                                  "%s", name);
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *args = callbacks->load_helper_args_addr(&b, callbacks->data);
   nir_def *tid = nir_iadd(
      &b, nir_imul_imm(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), 64),
      nir_channel(&b, nir_load_local_invocation_id(&b), 0));
   nir_def *total_verts = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_copy_args, total_verts));

   nir_push_if(&b, nir_ult(&b, tid, total_verts));
   {
      nir_def *vtx_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_copy_args, gs_vtx_buf_addr));
      nir_def *vidx_buf = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_copy_args, vtx_idx_addr));
      nir_def *copies_addr = xfb_load_u64(&b, args, offsetof(struct pan_gs_xfb_copy_args, copies_addr));
      nir_def *gs_stride = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_copy_args, gs_out_stride_B));
      nir_def *copy_cnt = xfb_load_u32(&b, args, offsetof(struct pan_gs_xfb_copy_args, copy_count));

      nir_def *eff_addrs[PAN_GS_MAX_XFB_BUFFERS];
      nir_def *bstrides[PAN_GS_MAX_XFB_BUFFERS];
      for (unsigned i = 0; i < PAN_GS_MAX_XFB_BUFFERS; i++) {
         eff_addrs[i] = xfb_load_u64(
            &b, args, offsetof(struct pan_gs_xfb_copy_args, eff_buf_addrs) + i * 8);
         bstrides[i] = xfb_load_u32(
            &b, args, offsetof(struct pan_gs_xfb_copy_args, strides) + i * 4);
      }

      nir_def *vtx_idx = nir_load_global(
         &b, 1, 32, nir_iadd(&b, vidx_buf, nir_u2u64(&b, nir_ishl_imm(&b, tid, 2))),
         .align_mul = 4);
      nir_def *src_vtx = nir_iadd(
         &b, vtx_buf, nir_imul(&b, nir_u2u64(&b, vtx_idx), nir_u2u64(&b, gs_stride)));

      nir_variable *var_ci = nir_local_variable_create(b.impl, glsl_uint_type(), "ci");
      nir_store_var(&b, var_ci, nir_imm_int(&b, 0), 0x1);

      nir_loop *cloop = nir_push_loop(&b);
      {
         nir_def *ci = nir_load_var(&b, var_ci);
         nir_push_if(&b, nir_uge(&b, ci, copy_cnt));
         nir_jump(&b, nir_jump_break);
         nir_pop_if(&b, NULL);

         nir_def *entry_ptr =
            nir_iadd(&b, copies_addr, nir_u2u64(&b, nir_ishl_imm(&b, ci, 3)));
         nir_def *w0 = nir_load_global(&b, 1, 32, entry_ptr, .align_mul = 4);
         nir_def *w1 = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, entry_ptr, 4), .align_mul = 4);

         nir_def *src_off = nir_iand_imm(&b, w0, 0xffff);
         nir_def *dst_off = nir_ushr_imm(&b, w0, 16);
         nir_def *buf_idx = nir_iand_imm(&b, w1, 0xff);
         nir_def *size_B = nir_iand_imm(&b, nir_ushr_imm(&b, w1, 8), 0xff);

         nir_def *dst_base = eff_addrs[0];
         nir_def *dst_stride = bstrides[0];
         for (unsigned i = 1; i < PAN_GS_MAX_XFB_BUFFERS; i++) {
            nir_def *m = nir_ieq_imm(&b, buf_idx, i);
            dst_base = nir_bcsel(&b, m, eff_addrs[i], dst_base);
            dst_stride = nir_bcsel(&b, m, bstrides[i], dst_stride);
         }

         nir_push_if(&b, nir_ine_imm(&b, dst_base, 0));
         {
            nir_def *dst_ptr = nir_iadd(
               &b,
               nir_iadd(&b, dst_base,
                        nir_imul(&b, nir_u2u64(&b, tid), nir_u2u64(&b, dst_stride))),
               nir_u2u64(&b, dst_off));
            nir_def *is_zero = nir_ieq_imm(&b, src_off, 0xffff);

            nir_push_if(&b, nir_ieq_imm(&b, size_B, 2));
            {
               nir_def *val_z = NULL, *val_l = NULL;
               nir_push_if(&b, is_zero);
               val_z = nir_imm_intN_t(&b, 0, 16);
               nir_push_else(&b, NULL);
               val_l = nir_load_global(
                  &b, 1, 16, nir_iadd(&b, src_vtx, nir_u2u64(&b, src_off)),
                  .align_mul = 2);
               nir_pop_if(&b, NULL);
               nir_def *v16 = nir_if_phi(&b, val_z, val_l);
               nir_store_global(&b, v16, dst_ptr, .align_mul = 2);
            }
            nir_push_else(&b, NULL);
            {
               nir_def *nwords = nir_ushr_imm(&b, size_B, 2);
               nir_variable *var_w = nir_local_variable_create(b.impl, glsl_uint_type(), "w");
               nir_store_var(&b, var_w, nir_imm_int(&b, 0), 0x1);
               nir_loop *wloop = nir_push_loop(&b);
               {
                  nir_def *w = nir_load_var(&b, var_w);
                  nir_push_if(&b, nir_uge(&b, w, nwords));
                  nir_jump(&b, nir_jump_break);
                  nir_pop_if(&b, NULL);

                  nir_def *w_off = nir_ishl_imm(&b, w, 2);
                  nir_def *val_z = NULL, *val_l = NULL;
                  nir_push_if(&b, is_zero);
                  val_z = nir_imm_int(&b, 0);
                  nir_push_else(&b, NULL);
                  val_l = nir_load_global(
                     &b, 1, 32,
                     nir_iadd(&b, src_vtx, nir_u2u64(&b, nir_iadd(&b, src_off, w_off))),
                     .align_mul = 4);
                  nir_pop_if(&b, NULL);
                  nir_def *v32 = nir_if_phi(&b, val_z, val_l);
                  nir_store_global(&b, v32, nir_iadd(&b, dst_ptr, nir_u2u64(&b, w_off)),
                                   .align_mul = 4);

                  nir_store_var(&b, var_w, nir_iadd_imm(&b, w, 1), 0x1);
               }
               nir_pop_loop(&b, wloop);
            }
            nir_pop_if(&b, NULL);
         }
         nir_pop_if(&b, NULL);

         nir_store_var(&b, var_ci, nir_iadd_imm(&b, ci, 1), 0x1);
      }
      nir_pop_loop(&b, cloop);
   }
   nir_pop_if(&b, NULL);

   NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
   b.shader->info.writes_memory = true;
   return b.shader;
}
