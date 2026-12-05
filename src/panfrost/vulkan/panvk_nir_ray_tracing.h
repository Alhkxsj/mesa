/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * Derived from lavapipe/nir/lvp_nir.h (Copyright © 2021 Google / 2023 Valve)
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_NIR_RAY_TRACING_H
#define PANVK_NIR_RAY_TRACING_H

#include "nir.h"
#include "nir_builder.h"

#define PANVK_RT_STACK_SIZE 32u

struct panvk_ray_flags {
   nir_def *force_opaque;
   nir_def *force_not_opaque;
   nir_def *terminate_on_first_hit;
   nir_def *no_cull_front;
   nir_def *no_cull_back;
   nir_def *no_cull_opaque;
   nir_def *no_cull_no_opaque;
   nir_def *no_skip_triangles;
   nir_def *no_skip_aabbs;
};

struct panvk_leaf_intersection {
   nir_def *node_addr;
   nir_def *primitive_id;
   nir_def *geometry_id_and_flags;
   nir_def *opaque;
};

struct panvk_triangle_intersection {
   struct panvk_leaf_intersection base;
   nir_def *t;
   nir_def *barycentrics;
   nir_def *frontface;
};

struct panvk_ray_traversal_vars {
   nir_deref_instr *tmax;
   nir_deref_instr *origin;
   nir_deref_instr *dir;
   nir_deref_instr *inv_dir;
   nir_deref_instr *bvh_base;
   nir_deref_instr *current_node;
   nir_deref_instr *prev_node;
   nir_deref_instr *tlas_instance_node;
   nir_deref_instr *stack_ptr;
   nir_deref_instr *stack_base;
   nir_deref_instr *cur_lwm;
   nir_deref_instr *tlas_lwm;
   nir_deref_instr *stack;
   nir_deref_instr *instance_addr;
   nir_deref_instr *sbt_offset_and_flags;
};

struct panvk_ray_traversal_args;

typedef void (*panvk_aabb_intersection_cb)(
   nir_builder *b, struct panvk_leaf_intersection *intersection,
   const struct panvk_ray_traversal_args *args,
   const struct panvk_ray_flags *ray_flags);

typedef void (*panvk_triangle_intersection_cb)(
   nir_builder *b, struct panvk_triangle_intersection *intersection,
   const struct panvk_ray_traversal_args *args,
   const struct panvk_ray_flags *ray_flags);

struct panvk_ray_traversal_args {
   nir_def *root_bvh_base;
   nir_def *flags;
   nir_def *cull_mask;
   nir_def *origin;
   nir_def *tmin;
   nir_def *dir;
   struct panvk_ray_traversal_vars vars;
   panvk_aabb_intersection_cb aabb_cb;
   panvk_triangle_intersection_cb triangle_cb;
   void *data;
};

nir_def *panvk_rt_mul_vec3_mat(nir_builder *b, nir_def *vec,
                               nir_def *matrix[3], bool translation);

void panvk_rt_load_wto_matrix(nir_builder *b, nir_def *instance_addr,
                              nir_def *out[3]);

nir_def *panvk_rt_load_vertex_position(nir_builder *b, nir_def *primitive_addr,
                                       uint32_t index);

nir_def *panvk_rt_build_ray_traversal(nir_builder *b,
                                      const struct panvk_ray_traversal_args *args);

bool panvk_nir_lower_ray_queries(nir_shader *shader);

#endif /* PANVK_NIR_RAY_TRACING_H */
