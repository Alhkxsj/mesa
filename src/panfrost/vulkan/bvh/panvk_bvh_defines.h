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

/* 64 bytes (16B aligned); bounds at offset 0 for vk_bvh leaf.comp */
struct panvk_bvh_header {
   vk_aabb aabb;                    /* 0..23 */
   uint32_t root_node;              /* 24 */
   uint32_t leaf_nodes_offset;      /* 28 */
   uint64_t compacted_size;         /* 32..39 */
   uint64_t serialization_size;     /* 40..47 */
   uint32_t instance_count;         /* 48 */
   uint32_t copy_dispatch_size[3];  /* 52..63 */
};

/* 64 bytes (16B aligned) */
struct panvk_bvh_box_node {
   vk_aabb bounds[2];               /* 0..47 */
   uint32_t children[2];            /* 48..55 */
   uint32_t parent;                 /* 56 */
   uint32_t _pad;                   /* 60 */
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

struct panvk_bvh_encode_args {
   uint64_t intermediate_bvh;
   uint64_t output_bvh;
   uint64_t ir_header;
   uint32_t leaf_node_count;
   uint32_t geometry_type;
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
#else
static_assert(sizeof(struct panvk_bvh_header) == 64, "panvk_bvh_header size");
static_assert(sizeof(struct panvk_bvh_box_node) == 64, "panvk_bvh_box_node size");
static_assert(sizeof(struct panvk_bvh_triangle_node) == 48, "panvk_bvh_triangle_node size");
static_assert(sizeof(struct panvk_bvh_aabb_node) == 48, "panvk_bvh_aabb_node size");
static_assert(sizeof(struct panvk_bvh_instance_node) == 128, "panvk_bvh_instance_node size");
#endif

#endif /* PANVK_BVH_DEFINES_H */
