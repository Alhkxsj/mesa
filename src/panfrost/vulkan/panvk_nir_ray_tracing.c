/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * Derived from lavapipe/nir/lvp_nir_ray_tracing.c (Copyright © 2021 Google / 2023 Valve)
 * SPDX-License-Identifier: MIT
 *
 * Pure GPU NIR BVH4 traversal with low-register streaming AoS slab testing,
 * 5-CAS sorting network, cull-flag / mask subtree pruning, watertight Woop
 * triangle intersection, and a 32-entry ring-buffer short stack with compact
 * 4-way parent-pointer underflow restart.
 */

#include "panvk_nir_ray_tracing.h"
#include "bvh/panvk_bvh_defines.h"

#include "compiler/spirv/spirv.h"

#include <float.h>
#include <math.h>

nir_def *
panvk_rt_mul_vec3_mat(nir_builder *b, nir_def *vec, nir_def *matrix[3],
                      bool translation)
{
   nir_def *result_components[3] = {
      nir_channel(b, matrix[0], 3),
      nir_channel(b, matrix[1], 3),
      nir_channel(b, matrix[2], 3),
   };
   for (unsigned i = 0; i < 3; ++i) {
      for (unsigned j = 0; j < 3; ++j) {
         nir_def *v = nir_fmul(b, nir_channel(b, vec, j),
                               nir_channel(b, matrix[i], j));
         result_components[i] =
            (translation || j) ? nir_fadd(b, result_components[i], v) : v;
      }
   }
   return nir_vec(b, result_components, 3);
}

void
panvk_rt_load_wto_matrix(nir_builder *b, nir_def *instance_addr,
                         nir_def *out[3])
{
   const uint32_t base = offsetof(struct panvk_bvh_instance_node, wto_matrix);
   for (unsigned i = 0; i < 3; ++i) {
      out[i] = nir_load_global(b, 4, 32,
                               nir_iadd_imm(b, instance_addr, base + i * 16),
                               .align_mul = 16);
   }
}

nir_def *
panvk_rt_load_vertex_position(nir_builder *b, nir_def *primitive_addr,
                              uint32_t index)
{
   return nir_load_global(
      b, 3, 32,
      nir_iadd_imm(b, primitive_addr,
                   offsetof(struct panvk_bvh_triangle_node, coords) +
                      index * 3 * sizeof(float)),
      .align_mul = 4);
}

static nir_def *
panvk_rt_compute_safe_inv_dir(nir_builder *b, nir_def *vec3ones, nir_def *dir)
{
   return nir_bcsel(b, nir_feq_imm(b, dir, 0.0f), nir_imm_float(b, FLT_MAX),
                    nir_fdiv(b, vec3ones, dir));
}

struct panvk_box_hit_result {
   nir_def *children[4];
};

static void
sort_pair(nir_builder *b, nir_def **ta, nir_def **tb, nir_def **ca,
          nir_def **cb)
{
   nir_def *swap = nir_flt(b, *tb, *ta);
   nir_def *nta = nir_bcsel(b, swap, *tb, *ta);
   nir_def *ntb = nir_bcsel(b, swap, *ta, *tb);
   nir_def *nca = nir_bcsel(b, swap, *cb, *ca);
   nir_def *ncb = nir_bcsel(b, swap, *ca, *cb);
   *ta = nta;
   *tb = ntb;
   *ca = nca;
   *cb = ncb;
}

static nir_def *
panvk_rt_compute_box_cull_mask(nir_builder *b,
                               const struct panvk_ray_traversal_args *args,
                               const struct panvk_ray_flags *ray_flags)
{
   nir_def *in_blas =
      nir_ine_imm(b, nir_load_deref(b, args->vars.stack_base),
                  PANVK_BVH_INVALID_NODE);
   nir_def *sbt_flags = nir_load_deref(b, args->vars.sbt_offset_and_flags);
   nir_def *inst_force_opaque =
      nir_test_mask(b, sbt_flags, PANVK_INSTANCE_FORCE_OPAQUE);
   nir_def *inst_no_force_not_opaque =
      nir_test_mask(b, sbt_flags, PANVK_INSTANCE_NO_FORCE_NOT_OPAQUE);

   nir_def *cull_only_opaque = nir_iand(
      b,
      nir_iand(b, nir_inot(b, ray_flags->no_cull_opaque),
               nir_inot(b, ray_flags->force_not_opaque)),
      nir_ior(b, nir_inot(b, in_blas), inst_no_force_not_opaque));

   nir_def *cull_no_opaque = nir_iand(
      b,
      nir_iand(b, nir_inot(b, ray_flags->no_cull_no_opaque),
               nir_inot(b, ray_flags->force_opaque)),
      nir_ior(b, nir_inot(b, in_blas), nir_inot(b, inst_force_opaque)));

   return nir_ior(
      b,
      nir_bcsel(b, cull_only_opaque,
                nir_imm_int(b, VK_BVH_BOX_FLAG_ONLY_OPAQUE), nir_imm_int(b, 0)),
      nir_bcsel(b, cull_no_opaque, nir_imm_int(b, VK_BVH_BOX_FLAG_NO_OPAQUE),
                nir_imm_int(b, 0)));
}

/* Evaluate slab test for one child given already-loaded bmin/bmax vec3s. */
static void
panvk_rt_slab_child(nir_builder *b, nir_def *child_id, nir_def *bmin,
                    nir_def *bmax, nir_def *shift_bits, nir_def *packed_opaque,
                    nir_def *packed_inv_mask, nir_def *ray_tmin,
                    nir_def *ray_tmax, nir_def *origin, nir_def *safe_inv_dir,
                    nir_def *box_cull_mask, nir_def *ray_cull_mask_8bit,
                    nir_def **out_hit, nir_def **out_hit_inf,
                    nir_def **out_tmin)
{
   nir_def *min_x = nir_channel(b, bmin, 0);
   nir_def *not_nan = nir_feq(b, min_x, min_x);
   nir_def *valid =
      nir_iand(b, not_nan, nir_ine_imm(b, child_id, PANVK_BVH_INVALID_NODE));

   /* Subtree opaque/non-opaque cull-flag pruning */
   nir_def *op_flags =
      nir_iand_imm(b, nir_ushr(b, packed_opaque, shift_bits), 0x3u);
   valid = nir_iand(b, valid,
                    nir_ieq_imm(b, nir_iand(b, op_flags, box_cull_mask), 0));

   /* Subtree TLAS instance cull-mask pruning (inv_mask is 0 in BLAS) */
   nir_def *inv_mask =
      nir_iand_imm(b, nir_ushr(b, packed_inv_mask, shift_bits), 0xFFu);
   nir_def *mask_pass = nir_ine_imm(
      b, nir_iand(b, ray_cull_mask_8bit, nir_inot(b, inv_mask)), 0);
   valid = nir_iand(b, valid, mask_pass);

   nir_def *b0 = nir_fmul(b, nir_fsub(b, bmin, origin), safe_inv_dir);
   nir_def *b1 = nir_fmul(b, nir_fsub(b, bmax, origin), safe_inv_dir);

   nir_def *tmin = nir_fmax(
      b,
      nir_fmax(b, nir_fmin(b, nir_channel(b, b0, 0), nir_channel(b, b1, 0)),
               nir_fmin(b, nir_channel(b, b0, 1), nir_channel(b, b1, 1))),
      nir_fmin(b, nir_channel(b, b0, 2), nir_channel(b, b1, 2)));

   nir_def *tmax = nir_fmin(
      b,
      nir_fmin(b, nir_fmax(b, nir_channel(b, b0, 0), nir_channel(b, b1, 0)),
               nir_fmax(b, nir_channel(b, b0, 1), nir_channel(b, b1, 1))),
      nir_fmax(b, nir_channel(b, b0, 2), nir_channel(b, b1, 2)));

   nir_def *hit_inf =
      nir_iand(b, valid, nir_fge(b, tmax, nir_fmax(b, ray_tmin, tmin)));
   *out_hit_inf = hit_inf;
   *out_hit = nir_iand(b, hit_inf, nir_flt(b, tmin, ray_tmax));
   *out_tmin = nir_bcsel(b, hit_inf, tmin, nir_imm_float(b, INFINITY));
}

/* Evaluate one child AABB of a BVH4 AoS box node at dynamic index (cold path). */
static void
panvk_rt_eval_box_child(nir_builder *b, nir_def *node_addr, nir_def *child_id,
                        nir_def *byte_off_bounds, nir_def *shift_bits,
                        nir_def *packed_opaque, nir_def *packed_inv_mask,
                        nir_def *ray_tmin, nir_def *ray_tmax, nir_def *origin,
                        nir_def *safe_inv_dir, nir_def *box_cull_mask,
                        nir_def *ray_cull_mask_8bit, nir_def **out_hit,
                        nir_def **out_hit_inf, nir_def **out_tmin)
{
   nir_def *aabb_addr = nir_iadd(b, node_addr, nir_u2u64(b, byte_off_bounds));
   nir_def *bmin = nir_load_global(b, 3, 32, aabb_addr, .align_mul = 4);
   nir_def *bmax =
      nir_load_global(b, 3, 32, nir_iadd_imm(b, aabb_addr, 12), .align_mul = 4);

   panvk_rt_slab_child(b, child_id, bmin, bmax, shift_bits, packed_opaque,
                       packed_inv_mask, ray_tmin, ray_tmax, origin,
                       safe_inv_dir, box_cull_mask, ray_cull_mask_8bit,
                       out_hit, out_hit_inf, out_tmin);
}

/* Pair-wise 128-bit (16B-aligned) streaming AoS BVH4 slab intersection:
 * - Loads children[0..3] + flags (2 x 128-bit/64-bit loads)
 * - Loads bounds[0..1] in 3 x 128-bit loads (48B) -> evaluates & frees them
 * - Skips bounds[2..3] loads entirely when children[2] == INVALID (2-child boxes)
 * - Sorts the 4 scalar (tmin, child) pairs via a 5-CAS Bose-Nelson network.
 */
static struct panvk_box_hit_result
panvk_rt_intersect_ray_box_ordered(nir_builder *b, nir_def *node_addr,
                                   nir_def *ray_tmin, nir_def *ray_tmax,
                                   nir_def *origin, nir_def *safe_inv_dir,
                                   nir_def *box_cull_mask,
                                   nir_def *ray_cull_mask_8bit)
{
   nir_def *children_vec = nir_load_global(
      b, 4, 32,
      nir_iadd_imm(b, node_addr, offsetof(struct panvk_bvh_box_node, children)),
      .align_mul = 16);
   nir_def *flags_vec = nir_load_global(
      b, 2, 32,
      nir_iadd_imm(b, node_addr,
                   offsetof(struct panvk_bvh_box_node, child_opaque_flags)),
      .align_mul = 4);
   nir_def *packed_opaque = nir_channel(b, flags_vec, 0);
   nir_def *packed_inv_mask = nir_channel(b, flags_vec, 1);

   nir_def *inv_node = nir_imm_int(b, PANVK_BVH_INVALID_NODE);
   nir_def *inf = nir_imm_float(b, INFINITY);

   nir_def *children[4];
   nir_def *child_tmin[4];

   /* Pair 0: bounds[0..1] packed into 3 x 128-bit loads at bytes 0..47. */
   {
      nir_def *v0 = nir_load_global(b, 4, 32, node_addr, .align_mul = 16);
      nir_def *v1 =
         nir_load_global(b, 4, 32, nir_iadd_imm(b, node_addr, 16), .align_mul = 16);
      nir_def *v2 =
         nir_load_global(b, 4, 32, nir_iadd_imm(b, node_addr, 32), .align_mul = 16);

      nir_def *bmin0 = nir_vec3(b, nir_channel(b, v0, 0), nir_channel(b, v0, 1),
                                nir_channel(b, v0, 2));
      nir_def *bmax0 = nir_vec3(b, nir_channel(b, v0, 3), nir_channel(b, v1, 0),
                                nir_channel(b, v1, 1));
      nir_def *bmin1 = nir_vec3(b, nir_channel(b, v1, 2), nir_channel(b, v1, 3),
                                nir_channel(b, v2, 0));
      nir_def *bmax1 = nir_vec3(b, nir_channel(b, v2, 1), nir_channel(b, v2, 2),
                                nir_channel(b, v2, 3));

      nir_def *cid0 = nir_channel(b, children_vec, 0);
      nir_def *hit0, *hinf0, *t0;
      panvk_rt_slab_child(b, cid0, bmin0, bmax0, nir_imm_int(b, 0),
                          packed_opaque, packed_inv_mask, ray_tmin, ray_tmax,
                          origin, safe_inv_dir, box_cull_mask,
                          ray_cull_mask_8bit, &hit0, &hinf0, &t0);
      children[0] = nir_bcsel(b, hit0, cid0, inv_node);
      child_tmin[0] = nir_bcsel(b, hit0, t0, inf);

      nir_def *cid1 = nir_channel(b, children_vec, 1);
      nir_def *hit1, *hinf1, *t1;
      panvk_rt_slab_child(b, cid1, bmin1, bmax1, nir_imm_int(b, 8),
                          packed_opaque, packed_inv_mask, ray_tmin, ray_tmax,
                          origin, safe_inv_dir, box_cull_mask,
                          ray_cull_mask_8bit, &hit1, &hinf1, &t1);
      children[1] = nir_bcsel(b, hit1, cid1, inv_node);
      child_tmin[1] = nir_bcsel(b, hit1, t1, inf);
   }

   /* Pair 1: bounds[2..3] packed into 3 x 128-bit loads at bytes 48..95.
    * Skip completely for 2-child boxes (valid children are packed in [0..n-1]).
    */
   nir_def *cid2 = nir_channel(b, children_vec, 2);
   nir_def *c2_out = inv_node, *c3_out = inv_node;
   nir_def *t2_out = inf, *t3_out = inf;
   nir_push_if(b, nir_ine_imm(b, cid2, PANVK_BVH_INVALID_NODE));
   {
      nir_def *v3 =
         nir_load_global(b, 4, 32, nir_iadd_imm(b, node_addr, 48), .align_mul = 16);
      nir_def *v4 =
         nir_load_global(b, 4, 32, nir_iadd_imm(b, node_addr, 64), .align_mul = 16);
      nir_def *v5 =
         nir_load_global(b, 4, 32, nir_iadd_imm(b, node_addr, 80), .align_mul = 16);

      nir_def *bmin2 = nir_vec3(b, nir_channel(b, v3, 0), nir_channel(b, v3, 1),
                                nir_channel(b, v3, 2));
      nir_def *bmax2 = nir_vec3(b, nir_channel(b, v3, 3), nir_channel(b, v4, 0),
                                nir_channel(b, v4, 1));
      nir_def *bmin3 = nir_vec3(b, nir_channel(b, v4, 2), nir_channel(b, v4, 3),
                                nir_channel(b, v5, 0));
      nir_def *bmax3 = nir_vec3(b, nir_channel(b, v5, 1), nir_channel(b, v5, 2),
                                nir_channel(b, v5, 3));

      nir_def *hit2, *hinf2, *t2;
      panvk_rt_slab_child(b, cid2, bmin2, bmax2, nir_imm_int(b, 16),
                          packed_opaque, packed_inv_mask, ray_tmin, ray_tmax,
                          origin, safe_inv_dir, box_cull_mask,
                          ray_cull_mask_8bit, &hit2, &hinf2, &t2);
      c2_out = nir_bcsel(b, hit2, cid2, inv_node);
      t2_out = nir_bcsel(b, hit2, t2, inf);

      nir_def *cid3 = nir_channel(b, children_vec, 3);
      nir_def *hit3, *hinf3, *t3;
      panvk_rt_slab_child(b, cid3, bmin3, bmax3, nir_imm_int(b, 24),
                          packed_opaque, packed_inv_mask, ray_tmin, ray_tmax,
                          origin, safe_inv_dir, box_cull_mask,
                          ray_cull_mask_8bit, &hit3, &hinf3, &t3);
      c3_out = nir_bcsel(b, hit3, cid3, inv_node);
      t3_out = nir_bcsel(b, hit3, t3, inf);
   }
   nir_pop_if(b, NULL);
   children[2] = nir_if_phi(b, c2_out, inv_node);
   children[3] = nir_if_phi(b, c3_out, inv_node);
   child_tmin[2] = nir_if_phi(b, t2_out, inf);
   child_tmin[3] = nir_if_phi(b, t3_out, inf);

   /* 6-CAS stable adjacent-swap sorting network for 4 (tmin, child) pairs.
    * Stability on equal tmin is required so underflow restart's (tmin, slot)
    * tie-breaking matches the primary traversal order exactly.
    */
   sort_pair(b, &child_tmin[0], &child_tmin[1], &children[0], &children[1]);
   sort_pair(b, &child_tmin[1], &child_tmin[2], &children[1], &children[2]);
   sort_pair(b, &child_tmin[2], &child_tmin[3], &children[2], &children[3]);
   sort_pair(b, &child_tmin[0], &child_tmin[1], &children[0], &children[1]);
   sort_pair(b, &child_tmin[1], &child_tmin[2], &children[1], &children[2]);
   sort_pair(b, &child_tmin[0], &child_tmin[1], &children[0], &children[1]);

   struct panvk_box_hit_result res;
   for (int i = 0; i < 4; i++)
      res.children[i] = children[i];
   return res;
}

/* Compact, zero-sorting-network sibling lookup for short-stack underflow
 * restart (cold path). Finds the next hitting child strictly after `child`
 * in deterministic ascending (tmin, slot_index) order using a 4-iter loop.
 */
static nir_def *
panvk_rt_find_next_sibling(nir_builder *b, nir_def *parent_addr, nir_def *child,
                           nir_def *ray_tmin, nir_def *ray_tmax,
                           nir_def *origin, nir_def *safe_inv_dir,
                           nir_def *box_cull_mask, nir_def *ray_cull_mask_8bit)
{
   nir_def *children_vec = nir_load_global(
      b, 4, 32,
      nir_iadd_imm(b, parent_addr, offsetof(struct panvk_bvh_box_node, children)),
      .align_mul = 16);
   nir_def *flags_vec = nir_load_global(
      b, 2, 32,
      nir_iadd_imm(b, parent_addr,
                   offsetof(struct panvk_bvh_box_node, child_opaque_flags)),
      .align_mul = 4);
   nir_def *packed_opaque = nir_channel(b, flags_vec, 0);
   nir_def *packed_inv_mask = nir_channel(b, flags_vec, 1);

   /* Locate `child`'s slot index (0..3) and evaluate its invariant sort key. */
   nir_def *child_idx = nir_bcsel(
      b, nir_ieq(b, child, nir_channel(b, children_vec, 0)), nir_imm_int(b, 0),
      nir_bcsel(b, nir_ieq(b, child, nir_channel(b, children_vec, 1)),
                nir_imm_int(b, 1),
                nir_bcsel(b, nir_ieq(b, child, nir_channel(b, children_vec, 2)),
                          nir_imm_int(b, 2), nir_imm_int(b, 3))));

   nir_def *dummy_hit, *dummy_inf, *child_t;
   panvk_rt_eval_box_child(
      b, parent_addr, child, nir_imul_imm(b, child_idx, 24),
      nir_ishl_imm(b, child_idx, 3), packed_opaque, packed_inv_mask, ray_tmin,
      ray_tmax, origin, safe_inv_dir, box_cull_mask, ray_cull_mask_8bit,
      &dummy_hit, &dummy_inf, &child_t);

   nir_variable *iter_var =
      nir_local_variable_create(b->impl, glsl_uint_type(), "sib_i");
   nir_variable *best_child =
      nir_local_variable_create(b->impl, glsl_uint_type(), "sib_best_c");
   nir_variable *best_t =
      nir_local_variable_create(b->impl, glsl_float_type(), "sib_best_t");
   nir_variable *best_idx =
      nir_local_variable_create(b->impl, glsl_uint_type(), "sib_best_i");

   nir_store_var(b, iter_var, nir_imm_int(b, 0), 0x1);
   nir_store_var(b, best_child, nir_imm_int(b, PANVK_BVH_INVALID_NODE), 0x1);
   nir_store_var(b, best_t, nir_imm_float(b, INFINITY), 0x1);
   nir_store_var(b, best_idx, nir_imm_int(b, 4), 0x1);

   nir_loop *sib_loop = nir_push_loop(b);
   {
      nir_def *i = nir_load_var(b, iter_var);
      nir_push_if(b, nir_uge_imm(b, i, 4));
      {
         nir_jump(b, nir_jump_break);
      }
      nir_pop_if(b, NULL);

      nir_def *cid = nir_vector_extract(b, children_vec, i);
      nir_def *hit, *hit_inf, *tmin;
      panvk_rt_eval_box_child(
         b, parent_addr, cid, nir_imul_imm(b, i, 24), nir_ishl_imm(b, i, 3),
         packed_opaque, packed_inv_mask, ray_tmin, ray_tmax, origin,
         safe_inv_dir, box_cull_mask, ray_cull_mask_8bit, &hit, &hit_inf,
         &tmin);

      /* Strictly after (child_t, child_idx) in ascending order */
      nir_def *after_child =
         nir_ior(b, nir_flt(b, child_t, tmin),
                 nir_iand(b, nir_feq(b, child_t, tmin),
                          nir_ult(b, child_idx, i)));

      /* Strictly better than current (best_t, best_idx) */
      nir_def *cur_bt = nir_load_var(b, best_t);
      nir_def *cur_bi = nir_load_var(b, best_idx);
      nir_def *better =
         nir_ior(b, nir_flt(b, tmin, cur_bt),
                 nir_iand(b, nir_feq(b, tmin, cur_bt), nir_ult(b, i, cur_bi)));

      nir_def *take = nir_iand(b, hit, nir_iand(b, after_child, better));
      nir_store_var(b, best_child,
                    nir_bcsel(b, take, cid, nir_load_var(b, best_child)), 0x1);
      nir_store_var(b, best_t, nir_bcsel(b, take, tmin, cur_bt), 0x1);
      nir_store_var(b, best_idx, nir_bcsel(b, take, i, cur_bi), 0x1);

      nir_store_var(b, iter_var, nir_iadd_imm(b, i, 1), 0x1);
   }
   nir_pop_loop(b, sib_loop);

   return nir_load_var(b, best_child);
}

static nir_def *
panvk_rt_load_parent(nir_builder *b, nir_def *bvh_base, nir_def *node_id)
{
   nir_def *node_type = nir_iand_imm(b, node_id, 3);
   nir_def *node_addr =
      nir_iadd(b, bvh_base, nir_u2u64(b, nir_iand_imm(b, node_id, ~3u)));

   nir_def *off_tri =
      nir_imm_int(b, offsetof(struct panvk_bvh_triangle_node, parent));
   nir_def *off_box =
      nir_imm_int(b, offsetof(struct panvk_bvh_box_node, parent));
   nir_def *off_inst =
      nir_imm_int(b, offsetof(struct panvk_bvh_instance_node, parent));
   nir_def *off_aabb =
      nir_imm_int(b, offsetof(struct panvk_bvh_aabb_node, parent));

   nir_def *off = nir_bcsel(
      b, nir_ieq_imm(b, node_type, PANVK_BVH_NODE_TRIANGLE), off_tri,
      nir_bcsel(
         b, nir_ieq_imm(b, node_type, PANVK_BVH_NODE_INTERNAL), off_box,
         nir_bcsel(b, nir_ieq_imm(b, node_type, PANVK_BVH_NODE_INSTANCE),
                   off_inst, off_aabb)));

   return nir_load_global(b, 1, 32, nir_iadd(b, node_addr, nir_u2u64(b, off)),
                          .align_mul = 4);
}

static nir_def *
panvk_build_intersect_edge(nir_builder *b, nir_def *v0_x, nir_def *v0_y,
                           nir_def *v1_x, nir_def *v1_y)
{
   nir_def *t_x = nir_fsub(b, v1_x, v0_x);
   nir_def *test_y = nir_feq_imm(b, t_x, 0.0f);
   nir_def *t_y = nir_fsub(b, v1_y, v0_y);

   return nir_bcsel(b, test_y, nir_flt_imm(b, t_y, 0.0f),
                    nir_flt_imm(b, t_x, 0.0f));
}

static nir_def *
panvk_build_intersect_vertex(nir_builder *b, nir_def *v0_x, nir_def *v1_x,
                             nir_def *v2_x)
{
   nir_def *edge0 = nir_fsub(b, v1_x, v0_x);
   nir_def *edge1 = nir_fsub(b, v2_x, v0_x);
   return nir_iand(b, nir_fle_imm(b, edge0, 0.0f), nir_fgt_imm(b, edge1, 0.0f));
}

static nir_def *
panvk_build_intersect_ray_tri(nir_builder *b, nir_def *tri_vecs[3],
                              nir_def *origin, nir_def *dir,
                              nir_def *ray_tmin, nir_def *ray_tmax)
{
   const struct glsl_type *vec4_type = glsl_vector_type(GLSL_TYPE_FLOAT, 4);

   nir_def *node_coords[3] = {
      nir_vec3(b, nir_channel(b, tri_vecs[0], 0), nir_channel(b, tri_vecs[0], 1),
               nir_channel(b, tri_vecs[0], 2)),
      nir_vec3(b, nir_channel(b, tri_vecs[0], 3), nir_channel(b, tri_vecs[1], 0),
               nir_channel(b, tri_vecs[1], 1)),
      nir_vec3(b, nir_channel(b, tri_vecs[1], 2), nir_channel(b, tri_vecs[1], 3),
               nir_channel(b, tri_vecs[2], 0)),
   };

   nir_variable *result =
      nir_local_variable_create(b->impl, vec4_type, "tri_result");
   nir_store_var(b, result, nir_imm_vec4(b, INFINITY, 1.0f, 0.0f, 0.0f), 0xf);

   /* Watertight Ray/Triangle intersection (Woop et al., JCGT 2013). */
   nir_def *abs_dir = nir_fabs(b, dir);
   nir_def *abs_dirs[3] = {
      nir_channel(b, abs_dir, 0),
      nir_channel(b, abs_dir, 1),
      nir_channel(b, abs_dir, 2),
   };

   nir_def *kz = nir_bcsel(
      b, nir_fge(b, abs_dirs[0], abs_dirs[1]),
      nir_bcsel(b, nir_fge(b, abs_dirs[0], abs_dirs[2]), nir_imm_int(b, 0),
                nir_imm_int(b, 2)),
      nir_bcsel(b, nir_fge(b, abs_dirs[1], abs_dirs[2]), nir_imm_int(b, 1),
                nir_imm_int(b, 2)));
   nir_def *kx = nir_umod_imm(b, nir_iadd_imm(b, kz, 1), 3);
   nir_def *ky = nir_umod_imm(b, nir_iadd_imm(b, kx, 1), 3);
   nir_def *k = nir_vec3(b, kx, ky, kz);

   unsigned swap_xy_swizzle[4] = {1, 0, 2, 3};
   k = nir_bcsel(b, nir_flt_imm(b, nir_vector_extract(b, dir, kz), 0.0f),
                 nir_swizzle(b, k, swap_xy_swizzle, 3), k);

   kx = nir_channel(b, k, 0);
   ky = nir_channel(b, k, 1);
   kz = nir_channel(b, k, 2);

   nir_def *sz = nir_frcp(b, nir_vector_extract(b, dir, kz));
   nir_def *sx = nir_fmul(b, nir_vector_extract(b, dir, kx), sz);
   nir_def *sy = nir_fmul(b, nir_vector_extract(b, dir, ky), sz);

   nir_def *v_a = nir_fsub(b, node_coords[0], origin);
   nir_def *v_b = nir_fsub(b, node_coords[1], origin);
   nir_def *v_c = nir_fsub(b, node_coords[2], origin);

   nir_def *ax = nir_fsub(b, nir_vector_extract(b, v_a, kx),
                          nir_fmul(b, sx, nir_vector_extract(b, v_a, kz)));
   nir_def *ay = nir_fsub(b, nir_vector_extract(b, v_a, ky),
                          nir_fmul(b, sy, nir_vector_extract(b, v_a, kz)));
   nir_def *bx = nir_fsub(b, nir_vector_extract(b, v_b, kx),
                          nir_fmul(b, sx, nir_vector_extract(b, v_b, kz)));
   nir_def *by = nir_fsub(b, nir_vector_extract(b, v_b, ky),
                          nir_fmul(b, sy, nir_vector_extract(b, v_b, kz)));
   nir_def *cx = nir_fsub(b, nir_vector_extract(b, v_c, kx),
                          nir_fmul(b, sx, nir_vector_extract(b, v_c, kz)));
   nir_def *cy = nir_fsub(b, nir_vector_extract(b, v_c, ky),
                          nir_fmul(b, sy, nir_vector_extract(b, v_c, kz)));

   nir_def *u = nir_fsub(b, nir_fmul(b, cx, by), nir_fmul(b, cy, bx));
   nir_def *v = nir_fsub(b, nir_fmul(b, ax, cy), nir_fmul(b, ay, cx));
   nir_def *w = nir_fsub(b, nir_fmul(b, bx, ay), nir_fmul(b, by, ax));

   nir_def *cond_back =
      nir_ior(b, nir_ior(b, nir_flt_imm(b, u, 0.0f), nir_flt_imm(b, v, 0.0f)),
              nir_flt_imm(b, w, 0.0f));
   nir_def *cond_front =
      nir_ior(b, nir_ior(b, nir_fgt_imm(b, u, 0.0f), nir_fgt_imm(b, v, 0.0f)),
              nir_fgt_imm(b, w, 0.0f));
   nir_def *cond = nir_inot(b, nir_iand(b, cond_back, cond_front));

   nir_def *is_edge_a = nir_feq_imm(b, u, 0.0f);
   nir_def *is_edge_b = nir_feq_imm(b, v, 0.0f);
   nir_def *is_edge_c = nir_feq_imm(b, w, 0.0f);
   nir_def *cond_edge = nir_ior(b, is_edge_a, nir_ior(b, is_edge_b, is_edge_c));
   nir_def *intersect_edge = cond;
   nir_push_if(b, cond_edge);
   {
      nir_def *intersect_edge_a =
         nir_iand(b, is_edge_a, panvk_build_intersect_edge(b, bx, by, cx, cy));
      nir_def *intersect_edge_b =
         nir_iand(b, is_edge_b, panvk_build_intersect_edge(b, cx, cy, ax, ay));
      nir_def *intersect_edge_c =
         nir_iand(b, is_edge_c, panvk_build_intersect_edge(b, ax, ay, bx, by));
      intersect_edge = nir_iand(
         b, intersect_edge,
         nir_ior(b, nir_ior(b, intersect_edge_a, intersect_edge_b),
                 intersect_edge_c));

      nir_def *is_vertex_a = nir_iand(b, is_edge_b, is_edge_c);
      nir_def *is_vertex_b = nir_iand(b, is_edge_a, is_edge_c);
      nir_def *is_vertex_c = nir_iand(b, is_edge_a, is_edge_b);
      nir_def *intersect_vertex_a =
         nir_iand(b, is_vertex_a, panvk_build_intersect_vertex(b, ax, bx, cx));
      nir_def *intersect_vertex_b =
         nir_iand(b, is_vertex_b, panvk_build_intersect_vertex(b, bx, cx, ax));
      nir_def *intersect_vertex_c =
         nir_iand(b, is_vertex_c, panvk_build_intersect_vertex(b, cx, ax, bx));
      nir_def *is_vertex =
         nir_ior(b, nir_ior(b, is_vertex_a, is_vertex_b), is_vertex_c);
      nir_def *intersect_vertex = nir_ior(
         b, nir_ior(b, intersect_vertex_a, intersect_vertex_b),
         intersect_vertex_c);
      intersect_vertex =
         nir_ior(b, nir_inot(b, is_vertex), intersect_vertex);
      intersect_edge = nir_iand(b, intersect_edge, intersect_vertex);
   }
   nir_pop_if(b, NULL);
   cond = nir_if_phi(b, intersect_edge, cond);

   nir_push_if(b, cond);
   {
      nir_def *det = nir_fadd(b, u, nir_fadd(b, v, w));

      nir_def *az = nir_fmul(b, sz, nir_vector_extract(b, v_a, kz));
      nir_def *bz = nir_fmul(b, sz, nir_vector_extract(b, v_b, kz));
      nir_def *cz = nir_fmul(b, sz, nir_vector_extract(b, v_c, kz));

      nir_def *t = nir_fadd(
         b, nir_fadd(b, nir_fmul(b, u, az), nir_fmul(b, v, bz)),
         nir_fmul(b, w, cz));

      nir_def *t_signed = nir_fmul(b, nir_fsign(b, det), t);
      nir_def *det_cond_front =
         nir_iand(b, nir_fneu_imm(b, det, 0.0f),
                  nir_inot(b, nir_flt_imm(b, t_signed, 0.0f)));

      nir_push_if(b, det_cond_front);
      {
         /* Single reciprocal + early t-range check avoids computing v/w for
          * out-of-range hits and replaces 3x FP32 fdiv with 1x rcp + muls.
          */
         nir_def *rcp_det = nir_fdiv(b, nir_imm_float(b, 1.0f), det);
         t = nir_fmul(b, t, rcp_det);

         nir_push_if(b, nir_iand(b, nir_flt(b, t, ray_tmax),
                                 nir_flt(b, ray_tmin, t)));
         {
            v = nir_fmul(b, v, rcp_det);
            w = nir_fmul(b, w, rcp_det);
            nir_store_var(b, result, nir_vec4(b, t, det, v, w), 0xf);
         }
         nir_pop_if(b, NULL);
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);

   return nir_load_var(b, result);
}

static nir_def *
panvk_build_hit_is_opaque(nir_builder *b, nir_def *sbt_offset_and_flags,
                          const struct panvk_ray_flags *ray_flags,
                          nir_def *geometry_id_and_flags)
{
   nir_def *opaque = nir_uge_imm(
      b, nir_ior(b, geometry_id_and_flags, sbt_offset_and_flags),
      PANVK_INSTANCE_FORCE_OPAQUE | PANVK_INSTANCE_NO_FORCE_NOT_OPAQUE);
   opaque = nir_bcsel(b, ray_flags->force_opaque, nir_imm_true(b), opaque);
   opaque = nir_bcsel(b, ray_flags->force_not_opaque, nir_imm_false(b), opaque);
   return opaque;
}

static void
panvk_build_triangle_case(nir_builder *b,
                          const struct panvk_ray_traversal_args *args,
                          const struct panvk_ray_flags *ray_flags,
                          nir_def *result, nir_def *node_addr,
                          nir_def *tri_vecs[3])
{
   if (!args->triangle_cb)
      return;

   struct panvk_triangle_intersection intersection;
   intersection.t = nir_channel(b, result, 0);
   intersection.barycentrics = nir_channels(b, result, 0xc);

   nir_push_if(b, nir_flt(b, intersection.t, nir_load_deref(b, args->vars.tmax)));
   {
      intersection.frontface = nir_fgt_imm(b, nir_channel(b, result, 1), 0.0f);
      nir_def *sbt_flags = nir_load_deref(b, args->vars.sbt_offset_and_flags);
      nir_def *switch_ccw =
         nir_test_mask(b, sbt_flags, PANVK_INSTANCE_TRIANGLE_FLIP_FACING);
      intersection.frontface = nir_ixor(b, intersection.frontface, switch_ccw);

      nir_def *not_cull = ray_flags->no_skip_triangles;
      nir_def *not_facing_cull =
         nir_bcsel(b, intersection.frontface, ray_flags->no_cull_front,
                   ray_flags->no_cull_back);

      not_cull = nir_iand(
         b, not_cull,
         nir_ior(b, not_facing_cull,
                 nir_test_mask(b, sbt_flags,
                               PANVK_INSTANCE_TRIANGLE_FACING_CULL_DISABLE)));

      nir_push_if(b, nir_iand(b, nir_flt(b, args->tmin, intersection.t),
                              not_cull));
      {
         intersection.base.node_addr = node_addr;
         intersection.base.primitive_id = nir_channel(b, tri_vecs[2], 2);
         intersection.base.geometry_id_and_flags =
            nir_channel(b, tri_vecs[2], 3);
         intersection.base.opaque = panvk_build_hit_is_opaque(
            b, sbt_flags, ray_flags, intersection.base.geometry_id_and_flags);

         not_cull = nir_bcsel(b, intersection.base.opaque,
                              ray_flags->no_cull_opaque,
                              ray_flags->no_cull_no_opaque);
         nir_push_if(b, not_cull);
         {
            args->triangle_cb(b, &intersection, args, ray_flags);
         }
         nir_pop_if(b, NULL);
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
}

static void
panvk_build_aabb_case(nir_builder *b,
                      const struct panvk_ray_traversal_args *args,
                      const struct panvk_ray_flags *ray_flags,
                      nir_def *node_addr)
{
   if (!args->aabb_cb)
      return;

   nir_def *aabb_info = nir_load_global(
      b, 2, 32,
      nir_iadd_imm(b, node_addr,
                   offsetof(struct panvk_bvh_aabb_node, primitive_id)),
      .align_mul = 4);

   struct panvk_leaf_intersection intersection = {
      .node_addr = node_addr,
      .primitive_id = nir_channel(b, aabb_info, 0),
      .geometry_id_and_flags = nir_channel(b, aabb_info, 1),
   };
   intersection.opaque = panvk_build_hit_is_opaque(
      b, nir_load_deref(b, args->vars.sbt_offset_and_flags), ray_flags,
      intersection.geometry_id_and_flags);

   nir_def *not_cull = nir_bcsel(b, intersection.opaque,
                                 ray_flags->no_cull_opaque,
                                 ray_flags->no_cull_no_opaque);
   not_cull = nir_iand(b, not_cull, ray_flags->no_skip_aabbs);
   nir_push_if(b, not_cull);
   {
      args->aabb_cb(b, &intersection, args, ray_flags);
   }
   nir_pop_if(b, NULL);
}

static void
panvk_build_push_stack(nir_builder *b,
                       const struct panvk_ray_traversal_args *args,
                       nir_def *node)
{
   nir_def *sp = nir_load_deref(b, args->vars.stack_ptr);
   nir_def *slot = nir_iand_imm(b, sp, PANVK_RT_STACK_SIZE - 1);
   nir_store_deref(b, nir_build_deref_array(b, args->vars.stack, slot), node,
                   0x1);
   nir_def *new_sp = nir_iadd_imm(b, sp, 1);
   nir_store_deref(b, args->vars.stack_ptr, new_sp, 0x1);

   /* Track evicted entries in the 32-entry ring buffer for underflow restart. */
   nir_def *evicted = nir_usub_sat(b, new_sp, nir_imm_int(b, PANVK_RT_STACK_SIZE));
   nir_store_deref(b, args->vars.cur_lwm,
                   nir_umax(b, nir_load_deref(b, args->vars.cur_lwm), evicted),
                   0x1);
   nir_store_deref(b, args->vars.tlas_lwm,
                   nir_umax(b, nir_load_deref(b, args->vars.tlas_lwm), evicted),
                   0x1);
}

static nir_def *
panvk_build_pop_stack(nir_builder *b,
                      const struct panvk_ray_traversal_args *args)
{
   nir_def *sp = nir_iadd_imm(b, nir_load_deref(b, args->vars.stack_ptr), -1);
   nir_store_deref(b, args->vars.stack_ptr, sp, 0x1);
   nir_def *slot = nir_iand_imm(b, sp, PANVK_RT_STACK_SIZE - 1);
   return nir_load_deref(b, nir_build_deref_array(b, args->vars.stack, slot));
}

static void
panvk_restore_tlas(nir_builder *b, const struct panvk_ray_traversal_args *args,
                   nir_def *vec3ones)
{
   nir_store_deref(b, args->vars.stack_ptr,
                   nir_load_deref(b, args->vars.stack_base), 0x1);
   nir_store_deref(b, args->vars.cur_lwm,
                   nir_load_deref(b, args->vars.tlas_lwm), 0x1);
   nir_store_deref(b, args->vars.stack_base,
                   nir_imm_int(b, PANVK_BVH_INVALID_NODE), 0x1);
   nir_store_deref(b, args->vars.prev_node,
                   nir_load_deref(b, args->vars.tlas_instance_node), 0x1);
   nir_store_deref(b, args->vars.bvh_base, args->root_bvh_base, 0x1);
   nir_store_deref(b, args->vars.origin, args->origin, 0x7);
   nir_store_deref(b, args->vars.dir, args->dir, 0x7);
   nir_store_deref(b, args->vars.inv_dir,
                   panvk_rt_compute_safe_inv_dir(b, vec3ones, args->dir), 0x7);
}

nir_def *
panvk_rt_build_ray_traversal(nir_builder *b,
                             const struct panvk_ray_traversal_args *args)
{
   nir_variable *incomplete =
      nir_local_variable_create(b->impl, glsl_bool_type(), "rt_incomplete");
   nir_store_var(b, incomplete, nir_imm_true(b), 0x1);

   nir_def *vec3ones = nir_imm_vec3(b, 1.0f, 1.0f, 1.0f);
   nir_def *ray_cull_mask_8bit = nir_ushr_imm(b, args->cull_mask, 24);

   struct panvk_ray_flags ray_flags = {
      .force_opaque = nir_test_mask(b, args->flags, SpvRayFlagsOpaqueKHRMask),
      .force_not_opaque =
         nir_test_mask(b, args->flags, SpvRayFlagsNoOpaqueKHRMask),
      .terminate_on_first_hit =
         nir_test_mask(b, args->flags, SpvRayFlagsTerminateOnFirstHitKHRMask),
      .no_cull_front = nir_ieq_imm(
         b,
         nir_iand_imm(b, args->flags,
                      SpvRayFlagsCullFrontFacingTrianglesKHRMask),
         0),
      .no_cull_back = nir_ieq_imm(
         b,
         nir_iand_imm(b, args->flags,
                      SpvRayFlagsCullBackFacingTrianglesKHRMask),
         0),
      .no_cull_opaque = nir_ieq_imm(
         b, nir_iand_imm(b, args->flags, SpvRayFlagsCullOpaqueKHRMask), 0),
      .no_cull_no_opaque = nir_ieq_imm(
         b, nir_iand_imm(b, args->flags, SpvRayFlagsCullNoOpaqueKHRMask), 0),
      .no_skip_triangles = nir_ieq_imm(
         b, nir_iand_imm(b, args->flags, SpvRayFlagsSkipTrianglesKHRMask), 0),
      .no_skip_aabbs = nir_ieq_imm(
         b, nir_iand_imm(b, args->flags, SpvRayFlagsSkipAABBsKHRMask), 0),
   };

   nir_loop *loop = nir_push_loop(b);
   {
      nir_loop_add_continue_construct(loop);

      nir_push_if(
         b, nir_ieq_imm(b, nir_load_deref(b, args->vars.current_node),
                        PANVK_BVH_INVALID_NODE));
      {
         nir_def *sp = nir_load_deref(b, args->vars.stack_ptr);
         nir_def *sbase = nir_load_deref(b, args->vars.stack_base);
         nir_def *in_blas = nir_ine_imm(b, sbase, PANVK_BVH_INVALID_NODE);

         /* Case B: finished BLAS cleanly at stack_base -> return to TLAS. */
         nir_push_if(b, nir_iand(b, in_blas, nir_ieq(b, sp, sbase)));
         {
            panvk_restore_tlas(b, args, vec3ones);
            nir_jump(b, nir_jump_continue);
         }
         nir_pop_if(b, NULL);

         /* Done with TLAS when stack_ptr == 0 and not in BLAS. */
         nir_push_if(b, nir_ieq_imm(b, sp, 0));
         {
            nir_store_var(b, incomplete, nir_imm_false(b), 0x1);
            nir_jump(b, nir_jump_break);
         }
         nir_pop_if(b, NULL);

         nir_def *lwm = nir_load_deref(b, args->vars.cur_lwm);
         nir_push_if(b, nir_ult(b, lwm, sp));
         {
            /* Case A: fast pop from the 32-entry ring buffer. */
            nir_store_deref(b, args->vars.current_node,
                            panvk_build_pop_stack(b, args), 0x1);
         }
         nir_push_else(b, NULL);
         {
            /* Case C: short-stack underflow -> walk up parent pointers to find
             * the next unvisited sibling in the current BVH4.
             */
            nir_variable *child_var =
               nir_local_variable_create(b->impl, glsl_uint_type(), "rt_child");
            nir_store_var(b, child_var,
                          nir_load_deref(b, args->vars.prev_node), 0x1);

            nir_def *up_cull_mask =
               panvk_rt_compute_box_cull_mask(b, args, &ray_flags);

            nir_loop *up_loop = nir_push_loop(b);
            {
               nir_def *child = nir_load_var(b, child_var);
               nir_push_if(b, nir_ieq_imm(b, child, PANVK_BVH_INVALID_NODE));
               {
                  nir_jump(b, nir_jump_break);
               }
               nir_pop_if(b, NULL);

               nir_def *cur_bvh = nir_load_deref(b, args->vars.bvh_base);
               nir_def *parent = panvk_rt_load_parent(b, cur_bvh, child);

               nir_push_if(b, nir_ieq_imm(b, parent, PANVK_BVH_INVALID_NODE));
               {
                  nir_push_if(b, in_blas);
                  {
                     panvk_restore_tlas(b, args, vec3ones);
                  }
                  nir_push_else(b, NULL);
                  {
                     nir_store_deref(b, args->vars.stack_ptr, nir_imm_int(b, 0),
                                     0x1);
                     nir_store_var(b, incomplete, nir_imm_false(b), 0x1);
                  }
                  nir_pop_if(b, NULL);
                  nir_jump(b, nir_jump_break);
               }
               nir_pop_if(b, NULL);

               nir_def *parent_addr = nir_iadd(
                  b, cur_bvh, nir_u2u64(b, nir_iand_imm(b, parent, ~3u)));
               nir_def *next_sib = panvk_rt_find_next_sibling(
                  b, parent_addr, child, args->tmin,
                  nir_load_deref(b, args->vars.tmax),
                  nir_load_deref(b, args->vars.origin),
                  nir_load_deref(b, args->vars.inv_dir), up_cull_mask,
                  ray_cull_mask_8bit);

               nir_push_if(b, nir_ine_imm(b, next_sib, PANVK_BVH_INVALID_NODE));
               {
                  nir_def *new_sp = nir_bcsel(
                     b, in_blas, nir_iadd_imm(b, sbase, 1), nir_imm_int(b, 1));
                  nir_store_deref(b, args->vars.stack_ptr, new_sp, 0x1);
                  nir_store_deref(b, args->vars.cur_lwm, new_sp, 0x1);
                  nir_push_if(b, nir_inot(b, in_blas));
                  {
                     nir_store_deref(b, args->vars.tlas_lwm, new_sp, 0x1);
                  }
                  nir_pop_if(b, NULL);
                  nir_store_deref(b, args->vars.current_node, next_sib, 0x1);
                  nir_jump(b, nir_jump_break);
               }
               nir_pop_if(b, NULL);

               nir_store_var(b, child_var, parent, 0x1);
            }
            nir_pop_loop(b, up_loop);

            nir_push_if(b, nir_inot(b, nir_load_var(b, incomplete)));
            {
               nir_jump(b, nir_jump_break);
            }
            nir_pop_if(b, NULL);

            nir_push_if(
               b, nir_ieq_imm(b, nir_load_deref(b, args->vars.current_node),
                              PANVK_BVH_INVALID_NODE));
            {
               nir_jump(b, nir_jump_continue);
            }
            nir_pop_if(b, NULL);
         }
         nir_pop_if(b, NULL);
      }
      nir_pop_if(b, NULL);

      nir_def *bvh_node = nir_load_deref(b, args->vars.current_node);
      nir_store_deref(b, args->vars.prev_node, bvh_node, 0x1);
      nir_store_deref(b, args->vars.current_node,
                      nir_imm_int(b, PANVK_BVH_INVALID_NODE), 0x1);

      nir_def *node_addr =
         nir_iadd(b, nir_load_deref(b, args->vars.bvh_base),
                  nir_u2u64(b, nir_iand_imm(b, bvh_node, ~3u)));
      nir_def *tmax = nir_load_deref(b, args->vars.tmax);
      nir_def *node_type = nir_iand_imm(b, bvh_node, 3);

      nir_push_if(b, nir_uge_imm(b, node_type, PANVK_BVH_NODE_INTERNAL));
      {
         nir_push_if(b, nir_uge_imm(b, node_type, PANVK_BVH_NODE_INSTANCE));
         {
            nir_push_if(b, nir_ieq_imm(b, node_type, PANVK_BVH_NODE_AABB));
            {
               panvk_build_aabb_case(b, args, &ray_flags, node_addr);
            }
            nir_push_else(b, NULL);
            {
               /* TLAS instance node */
               nir_def *inst_hdr =
                  nir_load_global(b, 4, 32, node_addr, .align_mul = 16);
               nir_def *instance_and_mask = nir_channel(b, inst_hdr, 2);

               nir_push_if(
                  b, nir_ult(b, nir_iand(b, instance_and_mask, args->cull_mask),
                             nir_imm_int(b, 1u << 24)));
               {
                  nir_jump(b, nir_jump_continue);
               }
               nir_pop_if(b, NULL);

               nir_def *blas_base = nir_pack_64_2x32_split(
                  b, nir_channel(b, inst_hdr, 0), nir_channel(b, inst_hdr, 1));
               nir_push_if(b, nir_ieq_imm(b, blas_base, 0));
               {
                  nir_jump(b, nir_jump_continue);
               }
               nir_pop_if(b, NULL);

               nir_def *blas_root = nir_load_global(
                  b, 1, 32,
                  nir_iadd_imm(b, blas_base,
                               offsetof(struct panvk_bvh_header, root_node)),
                  .align_mul = 4);
               nir_push_if(b, nir_ieq_imm(b, blas_root, PANVK_BVH_INVALID_NODE));
               {
                  nir_jump(b, nir_jump_continue);
               }
               nir_pop_if(b, NULL);

               nir_store_deref(b, args->vars.instance_addr, node_addr, 0x1);
               nir_store_deref(b, args->vars.sbt_offset_and_flags,
                               nir_channel(b, inst_hdr, 3), 0x1);
               nir_store_deref(b, args->vars.tlas_instance_node, bvh_node, 0x1);
               nir_store_deref(b, args->vars.bvh_base, blas_base, 0x1);

               nir_def *cur_sp = nir_load_deref(b, args->vars.stack_ptr);
               nir_store_deref(b, args->vars.stack_base, cur_sp, 0x1);
               nir_store_deref(b, args->vars.cur_lwm, cur_sp, 0x1);
               nir_store_deref(b, args->vars.current_node, blas_root, 0x1);

               nir_def *wto_matrix[3];
               panvk_rt_load_wto_matrix(b, node_addr, wto_matrix);

               nir_def *obj_origin =
                  panvk_rt_mul_vec3_mat(b, args->origin, wto_matrix, true);
               nir_def *obj_dir =
                  panvk_rt_mul_vec3_mat(b, args->dir, wto_matrix, false);
               nir_store_deref(b, args->vars.origin, obj_origin, 0x7);
               nir_store_deref(b, args->vars.dir, obj_dir, 0x7);
               nir_store_deref(
                  b, args->vars.inv_dir,
                  panvk_rt_compute_safe_inv_dir(b, vec3ones, obj_dir), 0x7);
            }
            nir_pop_if(b, NULL);
         }
         nir_push_else(b, NULL);
         {
            /* Internal BVH4 AoS box node (128 bytes) */
            nir_def *box_cull_mask =
               panvk_rt_compute_box_cull_mask(b, args, &ray_flags);

            struct panvk_box_hit_result bres =
               panvk_rt_intersect_ray_box_ordered(
                  b, node_addr, args->tmin, tmax,
                  nir_load_deref(b, args->vars.origin),
                  nir_load_deref(b, args->vars.inv_dir), box_cull_mask,
                  ray_cull_mask_8bit);

            /* Sorted hits pack tightly at [0..k-1]; missed slots are INVALID.
             * Visit [0] directly; nested checks let 0/1-hit boxes skip all
             * stack pushes in a single branch while preserving [3],[2],[1] order.
             */
            nir_store_deref(b, args->vars.current_node, bres.children[0], 0x1);

            nir_push_if(
               b, nir_ine_imm(b, bres.children[1], PANVK_BVH_INVALID_NODE));
            {
               nir_push_if(
                  b, nir_ine_imm(b, bres.children[2], PANVK_BVH_INVALID_NODE));
               {
                  nir_push_if(
                     b, nir_ine_imm(b, bres.children[3], PANVK_BVH_INVALID_NODE));
                  {
                     panvk_build_push_stack(b, args, bres.children[3]);
                  }
                  nir_pop_if(b, NULL);
                  panvk_build_push_stack(b, args, bres.children[2]);
               }
               nir_pop_if(b, NULL);
               panvk_build_push_stack(b, args, bres.children[1]);
            }
            nir_pop_if(b, NULL);
         }
         nir_pop_if(b, NULL);
      }
      nir_push_else(b, NULL);
      {
         /* Triangle leaf node (48 bytes = 3 x vec4) */
         nir_def *tri_vecs[3];
         for (unsigned i = 0; i < 3; ++i) {
            tri_vecs[i] = nir_load_global(
               b, 4, 32, nir_iadd_imm(b, node_addr, i * 16), .align_mul = 16);
         }

         nir_def *result = panvk_build_intersect_ray_tri(
            b, tri_vecs, nir_load_deref(b, args->vars.origin),
            nir_load_deref(b, args->vars.dir), args->tmin, tmax);

         panvk_build_triangle_case(b, args, &ray_flags, result, node_addr,
                                   tri_vecs);
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_loop(b, loop);

   return nir_load_var(b, incomplete);
}
