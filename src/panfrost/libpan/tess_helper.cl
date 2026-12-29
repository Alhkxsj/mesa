/*
 * Copyright 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "compiler/libcl/libcl.h"
#include "compiler/libcl/libcl_vk.h"
#include "genxml/gen_macros.h"
#include "poly/cl/tessellator.h"
#include "tess_helper.h"

#if PAN_ARCH >= 10

#define PANLIB_TESS_SG_SIZE 16u
#define PANLIB_TESS_PS_WG   (PANLIB_TESS_SG_SIZE * PANLIB_TESS_SG_SIZE)

static inline void
panlib_tess_stat_add64(uint64_t addr, uint64_t delta)
{
   if (addr && delta)
      *((global uint64_t *)(uintptr_t)addr) += delta;
}

static inline uint32_t
panlib_align16(uint32_t v)
{
   return (v + 15u) & ~15u;
}

static inline bool
panlib_tess_heap_fits(global const struct poly_heap *heap, uint64_t bytes)
{
   return (uint64_t)heap->bottom + bytes < heap->size;
}

static inline void
panlib_tess_zero_dispatch(uint64_t addr)
{
   global uint32_t *grid = (global uint32_t *)(uintptr_t)addr;
   grid[0] = grid[1] = grid[2] = 0;
}

KERNEL(1)
panlib_tess_prep(uint64_t args_addr)
{
   global const struct panlib_tess_prep_data *a =
      (global const struct panlib_tess_prep_data *)(uintptr_t)args_addr;
   global struct panlib_tess_params *p =
      (global struct panlib_tess_params *)(uintptr_t)a->tess_params_addr;

   uint32_t vcnt = a->direct_vtx_count;
   uint32_t icnt = a->direct_inst_count;
   uint32_t fidx = a->direct_first_index;
   int32_t voff = a->direct_vtx_offset;
   int32_t finst = a->direct_first_inst;

   if (a->indirect_draw_addr) {
      bool active = true;
      if (a->draw_count_addr) {
         uint32_t dcnt =
            *((global const uint32_t *)(uintptr_t)a->draw_count_addr);
         if (a->draw_id >= dcnt)
            active = false;
      }
      if (active) {
         global const uint32_t *ind =
            (global const uint32_t *)(uintptr_t)a->indirect_draw_addr;
         vcnt = ind[0];
         icnt = ind[1];
         fidx = ind[2];
         if (a->is_indexed) {
            voff = (int32_t)ind[3];
            finst = (int32_t)ind[4];
         } else {
            voff = 0;
            finst = (int32_t)ind[3];
         }
      } else {
         vcnt = 0;
         icnt = 0;
         fidx = 0;
         voff = 0;
         finst = 0;
      }
   }

   uint32_t in_patch_sz = max(p->poly.input_patch_size, 1u);
   uint32_t eff_vcnt = vcnt;
   uint32_t eff_fidx = fidx;
   uint32_t in_patches = vcnt / in_patch_sz;

   global uint32_t *vsp32 =
      (global uint32_t *)(uintptr_t)a->vs_params_addr;
   uint64_t orig_ib_addr = *((global const uint64_t *)(uintptr_t)a->vs_params_addr);
   uint32_t orig_idx_sz = vsp32[6];
   uint32_t orig_ib_sz = vsp32[7];

   if (a->restart_enable && a->is_indexed && vcnt > 0u && orig_ib_addr && orig_idx_sz) {
      uint32_t restart_val =
         orig_idx_sz == 1u ? 0xffu : (orig_idx_sz == 2u ? 0xffffu : 0xffffffffu);
      if (!panlib_tess_heap_fits(p->poly.heap, (uint64_t)vcnt * 4u + 31u))
         goto overflow;
      uint32_t ib_bytes = panlib_align16(max(vcnt * 4u, 16u));
      global uint32_t *dst_ib =
         (global uint32_t *)poly_heap_alloc(p->poly.heap, ib_bytes, 16);
      uint32_t out_patches = 0u;
      uint32_t cur = 0u;
      for (uint32_t i = 0u; i < vcnt; i++) {
         uint64_t byte_off = (uint64_t)(fidx + i) * (uint64_t)orig_idx_sz;
         uint32_t idx = 0u;
         if (byte_off + (uint64_t)orig_idx_sz <= (uint64_t)orig_ib_sz) {
            if (orig_idx_sz == 1u)
               idx = *((global const uchar *)(uintptr_t)(orig_ib_addr + byte_off));
            else if (orig_idx_sz == 2u)
               idx = *((global const ushort *)(uintptr_t)(orig_ib_addr + byte_off));
            else
               idx = *((global const uint32_t *)(uintptr_t)(orig_ib_addr + byte_off));
         }
         if (idx == restart_val) {
            cur = 0u;
            continue;
         }
         dst_ib[out_patches * in_patch_sz + cur] = idx;
         cur++;
         if (cur == in_patch_sz) {
            out_patches++;
            cur = 0u;
         }
      }
      in_patches = out_patches;
      eff_vcnt = out_patches * in_patch_sz;
      eff_fidx = 0u;
      *((global uint64_t *)(uintptr_t)a->vs_params_addr) =
         (uint64_t)(uintptr_t)dst_ib;
      vsp32[6] = 4u;
      vsp32[7] = max(eff_vcnt * 4u, 4u);
   }

   uint64_t patches = (uint64_t)in_patches * icnt;
   uint64_t vertices = (uint64_t)eff_vcnt * icnt;
   if (patches > (1u << 19) || vertices > p->poly.heap->size / 16u ||
       !panlib_tess_heap_fits(p->poly.heap,
          vertices * p->vs_out_stride_B +
          patches * (p->poly.tcs_stride_el * 4u + 8u) + 80u))
      goto overflow;
   uint32_t unrolled_patches = patches;
   uint32_t total_vs_verts = vertices;

   uint32_t vs_out_bytes =
      panlib_align16(max(total_vs_verts * p->vs_out_stride_B, 16u));
   uint32_t tcs_buf_bytes =
      panlib_align16(max(unrolled_patches * p->poly.tcs_stride_el * 4u, 16u));
   uint32_t coord_allocs_bytes =
      panlib_align16(max(unrolled_patches * 4u, 16u));
   uint32_t counts_bytes =
      panlib_align16(max(unrolled_patches * 4u, 16u));

   uint32_t total_alloc =
      vs_out_bytes + tcs_buf_bytes + coord_allocs_bytes + counts_bytes;
   global uchar *blob = poly_heap_alloc(p->poly.heap, total_alloc, 16);

   uint64_t vs_out_va = (uint64_t)(uintptr_t)blob;
   uint64_t tcs_buf_va = vs_out_va + vs_out_bytes;
   uint64_t coord_allocs_va = tcs_buf_va + tcs_buf_bytes;
   uint64_t counts_va = coord_allocs_va + coord_allocs_bytes;

   p->vs_out_buf_addr = vs_out_va;
   p->poly.tcs_buffer = (global float *)(uintptr_t)tcs_buf_va;
   p->poly.coord_allocs = (global uint32_t *)(uintptr_t)coord_allocs_va;
   p->poly.counts = (global uint32_t *)(uintptr_t)counts_va;
   p->poly.patch_coord_buffer =
      (global struct poly_tess_point *)(uintptr_t)p->poly.heap->base;
   p->poly.patches_per_instance = in_patches;
   p->poly.nr_patches = unrolled_patches;
   p->verts_per_inst = eff_vcnt;
   p->total_indices = 0;
   p->tes_inv_scratch = 0;

   /* Populate dynamic fields of struct panvk_gs_vs_params */
   *((global uint64_t *)(uintptr_t)(a->vs_params_addr + 8u)) = vs_out_va;
   vsp32[4] = eff_vcnt;                                  /* offset 16: verts_per_inst */
   vsp32[5] = icnt;                                      /* offset 20: instance_count */
   vsp32[8] = eff_fidx;                                  /* offset 32: first_index */
   vsp32[9] = (uint32_t)voff;                            /* offset 36: vertex_offset */
   vsp32[10] = a->is_indexed ? (uint32_t)voff : eff_fidx; /* offset 40: first_vertex */
   vsp32[11] = (uint32_t)finst;                          /* offset 44: base_instance */

   /* Write indirect compute dispatch grids */
   global uint32_t *vs_d = (global uint32_t *)(uintptr_t)a->out_vs_disp_addr;
   uint32_t vs_wgs = total_vs_verts ? ((total_vs_verts + 63u) >> 6) : 0u;
   vs_d[0] = vs_wgs;
   vs_d[1] = vs_wgs ? 1u : 0u;
   vs_d[2] = vs_wgs ? 1u : 0u;

   global uint32_t *tcs_d = (global uint32_t *)(uintptr_t)a->out_tcs_disp_addr;
   tcs_d[0] = unrolled_patches;
   tcs_d[1] = unrolled_patches ? 1u : 0u;
   tcs_d[2] = unrolled_patches ? 1u : 0u;

   global uint32_t *tess_d =
      (global uint32_t *)(uintptr_t)a->out_tess_disp_addr;
   uint32_t tess_wgs = unrolled_patches ? ((unrolled_patches + 63u) >> 6) : 0u;
   tess_d[0] = tess_wgs;
   tess_d[1] = tess_wgs ? 1u : 0u;
   tess_d[2] = tess_wgs ? 1u : 0u;

   /* Pipeline statistics */
   panlib_tess_stat_add64(a->stat_ia_verts_addr, (uint64_t)total_vs_verts);
   panlib_tess_stat_add64(a->stat_ia_prims_addr, (uint64_t)unrolled_patches);
   panlib_tess_stat_add64(a->stat_vs_inv_addr, (uint64_t)total_vs_verts);
   panlib_tess_stat_add64(a->stat_tcs_patches_addr, (uint64_t)unrolled_patches);
   return;

overflow:
   p->poly.nr_patches = 0;
   p->total_indices = 0;
   panlib_tess_zero_dispatch(a->out_vs_disp_addr);
   panlib_tess_zero_dispatch(a->out_tcs_disp_addr);
   panlib_tess_zero_dispatch(a->out_tess_disp_addr);
}

static inline void
panlib_flip_tri_winding(constant struct poly_tess_params *p, uint patch)
{
   if (p->points_mode || !p->ccw)
      return;

   uint start = patch == 0 ? 0u : p->counts[patch - 1u];
   uint end = p->counts[patch];
   for (uint i = start; i + 2u < end; i += 3u) {
      uint tmp = p->index_buffer[i + 1u];
      p->index_buffer[i + 1u] = p->index_buffer[i + 2u];
      p->index_buffer[i + 2u] = tmp;
   }
}

KERNEL(64)
panlib_tess_isoline(uint64_t tess_params_addr, uint32_t mode__2)
{
   constant struct poly_tess_params *p =
      (constant struct poly_tess_params *)(uintptr_t)tess_params_addr;
   uint patch = cl_global_id.x;
   if (patch >= p->nr_patches)
      return;
   poly_tess_isoline_process(p, patch, (enum poly_tess_mode)mode__2);
}

KERNEL(64)
panlib_tess_tri(uint64_t tess_params_addr, uint32_t mode__2)
{
   constant struct poly_tess_params *p =
      (constant struct poly_tess_params *)(uintptr_t)tess_params_addr;
   uint patch = cl_global_id.x;
   if (patch >= p->nr_patches)
      return;
   poly_tess_tri_process(p, patch, (enum poly_tess_mode)mode__2);
   if (mode__2 == POLY_TESS_MODE_WITH_COUNTS)
      panlib_flip_tri_winding(p, patch);
}

KERNEL(64)
panlib_tess_quad(uint64_t tess_params_addr, uint32_t mode__2)
{
   constant struct poly_tess_params *p =
      (constant struct poly_tess_params *)(uintptr_t)tess_params_addr;
   uint patch = cl_global_id.x;
   if (patch >= p->nr_patches)
      return;
   poly_tess_quad_process(p, patch, (enum poly_tess_mode)mode__2);
   if (mode__2 == POLY_TESS_MODE_WITH_COUNTS)
      panlib_flip_tri_winding(p, patch);
}

static inline uint2
panlib_wg_scan_inclusive_add16(uint x, local uint *scratch)
{
   uint sg_id = get_sub_group_id();
   uint sg = sub_group_scan_inclusive_add(x);
   uint sg_sum = sub_group_broadcast(sg, PANLIB_TESS_SG_SIZE - 1u);

   barrier(CLK_LOCAL_MEM_FENCE);
   scratch[sg_id] = sg_sum;
   barrier(CLK_LOCAL_MEM_FENCE);

   uint other_sum = scratch[get_sub_group_local_id()];
   uint other_sums = sub_group_scan_exclusive_add(other_sum);
   uint base = sub_group_broadcast(other_sums, sg_id);
   uint prefix = base + sg;
   uint reduction =
      sub_group_broadcast(other_sums + other_sum, PANLIB_TESS_SG_SIZE - 1u);
   return (uint2)(prefix, reduction);
}

KERNEL(PANLIB_TESS_PS_WG)
panlib_tess_prefix_sum(uint64_t args_addr)
{
   global const struct panlib_tess_prefix_data *a =
      (global const struct panlib_tess_prefix_data *)(uintptr_t)args_addr;
   global struct panlib_tess_params *p =
      (global struct panlib_tess_params *)(uintptr_t)a->tess_params_addr;

   local uint scratch[PANLIB_TESS_SG_SIZE];
   uint tid = cl_local_id.x;
   uint len = p->poly.nr_patches;
   global uint *buf = p->poly.counts;

   uint count = 0u;
   uint rem = len % PANLIB_TESS_PS_WG;
   uint full = len - rem;
   uint i;
   for (i = tid; i < full; i += PANLIB_TESS_PS_WG) {
      uint val = buf[i];
      uint2 sums = panlib_wg_scan_inclusive_add16(val, scratch);
      buf[i] = count + sums.x;
      count = min(count + sums.y, p->poly.heap->size);
   }

   uint val = (tid < rem) ? buf[i] : 0u;
   uint2 tail = panlib_wg_scan_inclusive_add16(val, scratch);
   if (tid < rem)
      buf[i] = count + tail.x;

   if (tid != 0u)
      return;

   uint total = count + tail.y;
   uint64_t point_bytes = (uint64_t)total * sizeof(struct poly_tess_point) +
                          (uint64_t)len * 16u;
   uint64_t output_bytes = (uint64_t)total * (4u + p->tes_out_stride_B);
   if (!total || !panlib_tess_heap_fits(p->poly.heap,
                                         point_bytes + output_bytes + 64u)) {
      p->poly.nr_patches = 0;
      p->total_indices = 0;
      global uint32_t *draw = p->poly.out_draws;
      draw[0] = draw[1] = draw[2] = draw[3] = draw[4] = 0;
      if (a->out_tes_disp_addr)
         panlib_tess_zero_dispatch(a->out_tes_disp_addr);
      return;
   }
   p->total_indices = total;

   uint size_B = panlib_align16(max(total * 4u, 16u));
   uint alloc_B = poly_heap_alloc_offs(p->poly.heap, size_B, 16u);
   p->poly.index_buffer =
      (global uint32_t *)(((uintptr_t)p->poly.heap->base) + alloc_B);

   if (p->tes_out_stride_B > 0u) {
      uint out_B = panlib_align16(max(total * p->tes_out_stride_B, 16u));
      p->tes_out_buf_addr =
         (uint64_t)(uintptr_t)poly_heap_alloc(p->poly.heap, out_B, 16u);
   } else {
      p->tes_out_buf_addr = 0;
   }

   global uint32_t *desc = p->poly.out_draws;
   desc[0] = total;
   desc[1] = total > 0u ? 1u : 0u;
   desc[2] = alloc_B / 4u;
   desc[3] = 0u;
   desc[4] = 0u;

   if (a->out_tes_disp_addr) {
      global uint32_t *td =
         (global uint32_t *)(uintptr_t)a->out_tes_disp_addr;
      uint wgs = total ? ((total + 63u) >> 6) : 0u;
      td[0] = wgs;
      td[1] = wgs ? 1u : 0u;
      td[2] = wgs ? 1u : 0u;
   }

   if (a->update_post_tess_stats) {
      uint prims = p->poly.points_mode ? total
                   : p->poly.isolines  ? (total / 2u)
                                       : (total / 3u);
      panlib_tess_stat_add64(a->stat_clip_inv_addr, (uint64_t)prims);
      panlib_tess_stat_add64(a->stat_clip_prims_addr, (uint64_t)prims);
      panlib_tess_stat_add64(a->prims_gen_query_addr, (uint64_t)prims);
   }
}

KERNEL(1)
panlib_tess_finish_stats(uint64_t tess_params_addr)
{
   global const struct panlib_tess_params *p =
      (global const struct panlib_tess_params *)(uintptr_t)tess_params_addr;
   panlib_tess_stat_add64(p->stat_tes_inv_addr, (uint64_t)p->tes_inv_scratch);
}

KERNEL(1)
panlib_tess_xfb_prep(uint64_t args_addr)
{
   global const struct panlib_tess_xfb_prep_data *a =
      (global const struct panlib_tess_xfb_prep_data *)(uintptr_t)args_addr;
   global struct panlib_tess_params *p =
      (global struct panlib_tess_params *)(uintptr_t)a->tess_params_addr;

   uint32_t out_vpp = max(a->out_vpp, 1u);
   uint32_t total_emitted = p->total_indices / out_vpp;
   uint32_t pw = total_emitted;
   bool any_bound = false;
   bool has_counters = a->counters_gpu != 0;
   uint32_t cur_offs[4];
   bool bactive[4];

   for (uint i = 0; i < 4; i++) {
      cur_offs[i] = has_counters
         ? *((global const uint32_t *)(uintptr_t)(a->counters_gpu + i * 4u))
         : 0u;
      bool is_written = (a->buffers_written & (1u << i)) != 0;
      bactive[i] = is_written && (a->bound_addrs[i] != 0) &&
                   (a->strides[i] != 0) && has_counters;
      if (bactive[i]) {
         any_bound = true;
         uint32_t prim_bytes = out_vpp * a->strides[i];
         uint32_t avail =
            (cur_offs[i] < a->bound_sizes[i]) ? (a->bound_sizes[i] - cur_offs[i]) : 0u;
         uint32_t avail_prims = avail / prim_bytes;
         pw = min(pw, avail_prims);
      }
   }

   uint32_t prims_written = any_bound ? pw : 0u;
   uint32_t total_verts = prims_written * out_vpp;

   /* Allocate trivial identity index buffer [0..total_verts-1] from poly_heap */
   uint32_t vidx_bytes = panlib_align16(max(total_verts * 4u, 16u));
   if (!panlib_tess_heap_fits(p->poly.heap, vidx_bytes + 16u)) {
      panlib_tess_zero_dispatch(a->out_dispatch_addr);
      return;
   }
   global uint32_t *vidx =
      (global uint32_t *)poly_heap_alloc(p->poly.heap, vidx_bytes, 16u);
   for (uint32_t i = 0; i < total_verts; i++)
      vidx[i] = i;

   /* Populate struct panvk_gs_xfb_copy_args (offsets: 0=vtx_buf, 8=vidx,
    * 24..55=eff_buf_addrs[4], 80=total_verts) */
   *((global uint64_t *)(uintptr_t)(a->out_copy_args_addr + 0u)) = p->tes_out_buf_addr;
   *((global uint64_t *)(uintptr_t)(a->out_copy_args_addr + 8u)) = (uint64_t)(uintptr_t)vidx;
   for (uint i = 0; i < 4; i++) {
      uint64_t eff_addr = bactive[i] ? (a->bound_addrs[i] + (uint64_t)cur_offs[i]) : 0;
      *((global uint64_t *)(uintptr_t)(a->out_copy_args_addr + 24u + i * 8u)) = eff_addr;
      if (bactive[i]) {
         uint32_t new_off = cur_offs[i] + total_verts * a->strides[i];
         *((global uint32_t *)(uintptr_t)(a->counters_gpu + i * 4u)) = new_off;
      }
   }
   *((global uint32_t *)(uintptr_t)(a->out_copy_args_addr + 80u)) = total_verts;

   if (a->xfb_query_ptr) {
      global uint64_t *qp = (global uint64_t *)(uintptr_t)a->xfb_query_ptr;
      qp[0] += (uint64_t)prims_written;
      qp[1] += (uint64_t)total_emitted;
   }

   global uint32_t *disp = (global uint32_t *)(uintptr_t)a->out_dispatch_addr;
   uint32_t wg_x = max((total_verts + 63u) >> 6, 1u);
   disp[0] = wg_x;
   disp[1] = 1u;
   disp[2] = 1u;
}

KERNEL(1)
panlib_tess_compact(uint64_t args_addr)
{
   global const struct panlib_tess_compact_data *a =
      (global const struct panlib_tess_compact_data *)(uintptr_t)args_addr;
   global struct panlib_tess_params *p =
      (global struct panlib_tess_params *)(uintptr_t)a->tess_params_addr;

   uint32_t out_vpp = max(a->out_vpp, 1u);
   uint32_t num_prims = p->total_indices / out_vpp;
   uint32_t final_vpp = (a->poly_mode == 1u) ? 6u : out_vpp;
   uint32_t max_indices = num_prims * final_vpp;
   uint32_t ib_bytes = panlib_align16(max(max_indices * 4u, 16u));
   if (!panlib_tess_heap_fits(p->poly.heap, ib_bytes + 16u)) {
      global uint32_t *draw = (global uint32_t *)(uintptr_t)a->out_indirect_addr;
      draw[0] = draw[1] = draw[2] = draw[3] = draw[4] = 0;
      return;
   }
   uint32_t alloc_B = poly_heap_alloc_offs(p->poly.heap, ib_bytes, 16u);
   global uint32_t *out_ib =
      (global uint32_t *)(((uintptr_t)p->poly.heap->base) + alloc_B);
   global const uint32_t *src_ib = p->poly.index_buffer;
   uint64_t vtx_buf = p->tes_out_buf_addr;
   uint64_t stride_B = (uint64_t)a->tes_out_stride_B;

   uint32_t oc = 0u;
   for (uint32_t pi = 0u; pi < num_prims; pi++) {
      uint32_t i0 = pi * out_vpp;
      uint32_t i1 = (out_vpp >= 2u) ? (i0 + 1u) : i0;
      uint32_t i2 = (out_vpp >= 3u) ? (i0 + 2u) : i0;
      bool keep = true;

      if (a->filter_vp_enable) {
         uint32_t pv = a->provoking_last
            ? ((out_vpp == 3u) ? i2 : ((out_vpp == 2u) ? i1 : i0))
            : i0;
         uint32_t vp_val = *((global const uint32_t *)(uintptr_t)(
            vtx_buf + (uint64_t)pv * stride_B + a->vp_slot_off_B));
         if (vp_val >= a->vp_count)
            vp_val = 0u;
         if (vp_val != a->target_vp_idx)
            keep = false;
      }

      if (keep && a->cull_dist_count) {
         for (uint32_t c = 0u; c < a->cull_dist_count; c++) {
            uint32_t coff = a->cull_slot_off_B + ((a->cull_clip_base + c) << 2);
            float c0 = *((global const float *)(uintptr_t)(vtx_buf + (uint64_t)i0 * stride_B + coff));
            bool n0 = c0 < 0.0f;
            bool n1 = (out_vpp >= 2u)
               ? (*((global const float *)(uintptr_t)(vtx_buf + (uint64_t)i1 * stride_B + coff)) < 0.0f)
               : true;
            bool n2 = (out_vpp >= 3u)
               ? (*((global const float *)(uintptr_t)(vtx_buf + (uint64_t)i2 * stride_B + coff)) < 0.0f)
               : true;
            if (n0 && n1 && n2) {
               keep = false;
               break;
            }
         }
      }

      if (keep && a->do_face_cull) {
         global const float *p0 = (global const float *)(uintptr_t)(vtx_buf + (uint64_t)i0 * stride_B + a->pos_slot_off_B);
         global const float *p1 = (global const float *)(uintptr_t)(vtx_buf + (uint64_t)i1 * stride_B + a->pos_slot_off_B);
         global const float *p2 = (global const float *)(uintptr_t)(vtx_buf + (uint64_t)i2 * stride_B + a->pos_slot_off_B);
         float det = (p0[0] * p1[1] - p1[0] * p0[1]) * p2[3] +
                     (p1[0] * p2[1] - p2[0] * p1[1]) * p0[3] +
                     (p2[0] * p0[1] - p0[0] * p2[1]) * p1[3];
         if (a->vp_flip_sign)
            det = -det;
         bool is_cw = det > 0.0f;
         bool is_front = a->front_cw ? is_cw : !is_cw;
         bool culled = is_front ? (a->cull_front != 0u) : (a->cull_back != 0u);
         if (culled || (a->cull_front && a->cull_back))
            keep = false;
      }

      if (keep) {
         uint32_t r0 = a->dense_indices ? i0 : src_ib[i0];
         uint32_t r1 = a->dense_indices ? i1 : src_ib[i1];
         uint32_t r2 = a->dense_indices ? i2 : src_ib[i2];
         if (a->poly_mode == 1u) {
            out_ib[oc++] = r0; out_ib[oc++] = r1;
            out_ib[oc++] = r1; out_ib[oc++] = r2;
            out_ib[oc++] = r2; out_ib[oc++] = r0;
         } else {
            out_ib[oc++] = r0;
            if (out_vpp >= 2u) out_ib[oc++] = r1;
            if (out_vpp >= 3u) out_ib[oc++] = r2;
         }
      }
   }

   global uint32_t *desc = (global uint32_t *)(uintptr_t)a->out_indirect_addr;
   desc[0] = oc;
   desc[1] = oc ? 1u : 0u;
   desc[2] = alloc_B / 4u;
   desc[3] = 0u;
   desc[4] = 0u;
}

#endif
