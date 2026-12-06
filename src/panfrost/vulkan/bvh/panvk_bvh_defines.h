/*
 * Copyright © 2026 Alhkxsj / PanVK contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_BVH_DEFINES_H
#define PANVK_BVH_DEFINES_H

#include "vk_bvh_defines.h"

#define PANVK_GEOMETRY_OPAQUE (1u << 31)

#define PANVK_INSTANCE_FORCE_OPAQUE                 (1u << 31)
#define PANVK_INSTANCE_NO_FORCE_NOT_OPAQUE          (1u << 30)
#define PANVK_INSTANCE_TRIANGLE_FACING_CULL_DISABLE (1u << 29)
#define PANVK_INSTANCE_TRIANGLE_FLIP_FACING         (1u << 28)

#define PANVK_BVH_NODE_TRIANGLE 0u
#define PANVK_BVH_NODE_INTERNAL 1u
#define PANVK_BVH_NODE_INSTANCE 2u
#define PANVK_BVH_NODE_AABB     3u

#define PANVK_BVH_INVALID_NODE 0xFFFFFFFFu

#define PANVK_COPY_MODE_COPY        0u
#define PANVK_COPY_MODE_SERIALIZE   1u
#define PANVK_COPY_MODE_DESERIALIZE 2u

#define PANVK_UPDATE_FLAG_IN_PLACE (1u << 0)

/* 64 bytes (16B aligned); bounds at offset 0 for vk_bvh leaf.comp.
 * Layout in AS memory:
 *   [0 .. 64)                      panvk_bvh_header
 *   [64 .. 192)                    root panvk_bvh_box_node (BVH4)
 *   [192 .. non_root_boxes_offset) compacted or deterministic leaf nodes
 *   [non_root_boxes_offset .. end) non-root panvk_bvh_box_node[box_node_count - 1]
 */
struct panvk_bvh_header {
   vk_aabb aabb;                    /* 0..23 */
   uint32_t root_node;              /* 24 */
   uint32_t leaf_nodes_offset;      /* 28 */
   uint64_t compacted_size;         /* 32..39 */
   uint64_t serialization_size;     /* 40..47 */
   uint32_t instance_count;         /* 48 */
   uint32_t root_flags;             /* 52: propagated VK_BVH_BOX_FLAG_* */
   uint32_t non_root_boxes_offset;  /* 56 */
   uint32_t box_node_count;         /* 60 */
};

/* 128 bytes (16B aligned, 2 cache lines) — 4-wide AoS BVH4 box node.
 * AoS bounds let scalar SIMT GPUs (Mali Valhall) stream-test one child AABB
 * at a time with minimal live register pressure.
 */
struct panvk_bvh_box_node {
   vk_aabb bounds[4];               /* 0..95   (4 x 24B) */
   uint32_t children[4];            /* 96..111 (1 x vec4) */
   uint32_t parent;                 /* 112 */
   /* 4 x 8-bit child opaque flags (VK_BVH_BOX_FLAG_ONLY_OPAQUE / NO_OPAQUE) */
   uint32_t child_opaque_flags;     /* 116 */
   /* 4 x 8-bit child inverted cull masks (TLAS only; 0 in BLAS) */
   uint32_t child_inv_cull_mask;    /* 120 */
   uint32_t _pad;                   /* 124 */
};

/* 48 bytes (16B aligned) */
struct panvk_bvh_triangle_node {
   float coords[3][3];              /* 0..35 */
   uint32_t parent;                 /* 36 */
   uint32_t primitive_id;           /* 40 */
   uint32_t geometry_id_and_flags;  /* 44 */
};

/* 48 bytes (16B aligned) */
struct panvk_bvh_aabb_node {
   vk_aabb bounds;                  /* 0..23 */
   uint32_t parent;                 /* 24 */
   uint32_t primitive_id;           /* 28 */
   uint32_t geometry_id_and_flags;  /* 32 */
   uint32_t _pad[3];                /* 36..47 */
};

/* 128 bytes (16B aligned) */
struct panvk_bvh_instance_node {
   uint64_t bvh_ptr;                /* 0..7 */
   /* lower 24 bits: custom instance index, upper 8 bits: visibility mask */
   uint32_t custom_instance_and_mask; /* 8 */
   /* lower 24 bits: sbt offset, upper 8 bits: packed PANVK_INSTANCE_* flags */
   uint32_t sbt_offset_and_flags;   /* 12 */
   mat3x4 wto_matrix;               /* 16..63 */
   uint32_t instance_id;            /* 64 */
   uint32_t parent;                 /* 68 */
   uint32_t _pad[2];                /* 72..79 */
   mat3x4 otw_matrix;               /* 80..127 */
};

/* Frontier worklist entry for lock-free level-by-level BVH4 collapse */
struct panvk_bvh4_task {
   uint32_t ir_node_off;            /* byte offset in intermediate_bvh */
   uint32_t dst_box_idx;            /* 0 = root (offset 64), >=1 = non-root */
};

/* 64 bytes (16B aligned) control header at start of encode_scratch */
struct panvk_bvh4_encode_ctrl {
   uint32_t wg0[3];                 /* 0..11:  indirect dispatch for queue 0 */
   uint32_t item_count0;            /* 12:     active tasks in queue 0 */
   uint32_t wg1[3];                 /* 16..27: indirect dispatch for queue 1 */
   uint32_t item_count1;            /* 28:     active tasks in queue 1 */
   uint32_t alloc_box_count;        /* 32:     total BVH4 boxes allocated */
   uint32_t alloc_leaf_count;       /* 36:     total compacted leaves allocated */
   uint32_t _pad[6];                /* 40..63 */
};

struct panvk_bvh_encode_args {
   uint64_t intermediate_bvh;
   uint64_t output_bvh;
   uint64_t ir_header;
   uint64_t encode_scratch;
   uint32_t leaf_node_count;
   uint32_t geometry_type;
   uint32_t max_tasks;
   uint32_t parity;
};

struct panvk_bvh_update_args {
   uint64_t src_bvh;
   uint64_t dst_bvh;
   uint64_t internal_ready_count;
   uint32_t leaf_node_count;
   uint32_t flags;
   vk_bvh_geometry_data geom_data;
};

struct panvk_bvh_copy_args {
   uint64_t src_addr;
   uint64_t dst_addr;
   uint32_t mode;
   uint32_t _pad;
   uint8_t driver_uuid[VK_UUID_SIZE];
   uint8_t accel_struct_compat[VK_UUID_SIZE];
};

#ifdef VULKAN
TYPE(panvk_bvh_header, 8);
TYPE(panvk_bvh_box_node, 8);
TYPE(panvk_bvh_triangle_node, 8);
TYPE(panvk_bvh_aabb_node, 8);
TYPE(panvk_bvh_instance_node, 8);
TYPE(panvk_bvh4_task, 8);
TYPE(panvk_bvh4_encode_ctrl, 8);
#else
static_assert(sizeof(struct panvk_bvh_header) == 64, "panvk_bvh_header size");
static_assert(sizeof(struct panvk_bvh_box_node) == 128, "panvk_bvh_box_node size");
static_assert(sizeof(struct panvk_bvh_triangle_node) == 48, "panvk_bvh_triangle_node size");
static_assert(sizeof(struct panvk_bvh_aabb_node) == 48, "panvk_bvh_aabb_node size");
static_assert(sizeof(struct panvk_bvh_instance_node) == 128, "panvk_bvh_instance_node size");
static_assert(sizeof(struct panvk_bvh4_task) == 8, "panvk_bvh4_task size");
static_assert(sizeof(struct panvk_bvh4_encode_ctrl) == 64, "panvk_bvh4_encode_ctrl size");
#endif

#endif /* PANVK_BVH_DEFINES_H */
