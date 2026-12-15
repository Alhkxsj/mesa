/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_SHADER_H
#define PANVK_SHADER_H

#ifndef PAN_ARCH
#error "PAN_ARCH must be defined"
#endif

#include "compiler/pan_compiler.h"

#include "pan_desc.h"
#include "pan_earlyzs.h"

#include "panvk_cmd_push_constant.h"
#include "panvk_descriptor_set.h"
#include "panvk_macros.h"
#include "panvk_mempool.h"

#include "util/simple_mtx.h"
#include "vk_pipeline_layout.h"

#include "vk_shader.h"

extern const struct vk_device_shader_ops panvk_per_arch(device_shader_ops);

#define MAX_RTS 8
#define MAX_VS_ATTRIBS 16
#define PANVK_MAX_XFB_BUFFERS 4
#define PANVK_MAX_XFB_STREAMS 4

#if PAN_ARCH >= 10
struct panvk_xfb_draw_params {
   uint64_t buf_addrs[PANVK_MAX_XFB_BUFFERS]; /* offset 0 */
   uint64_t index_buf_addr;                   /* offset 32 */
   uint32_t prims_per_instance;               /* offset 40 */
   uint32_t total_prims_to_write;             /* offset 44 */
   uint32_t verts_per_prim;                   /* offset 48 */
   uint32_t topo_mode;                        /* offset 52 */
   uint32_t index_size;                       /* offset 56 */
   uint32_t first_index;                      /* offset 60 */
   int32_t vertex_offset;                     /* offset 64 */
   uint32_t draw_id;                          /* offset 68 */
   uint32_t index_buf_size;                   /* offset 72 */
   int32_t first_vertex;                      /* offset 76 */
   int32_t base_instance;                     /* offset 80 */
   uint32_t _pad;                             /* offset 84 */
};
static_assert(sizeof(struct panvk_xfb_draw_params) == 88,
              "struct panvk_xfb_draw_params layout mismatch");

struct panvk_poly_pos_params {
   uint64_t src_tri_idx_addr; /* offset 0: total_verts uint32 raw indices */
   uint64_t out_pos_addr;     /* offset 8: total_verts vec4 clip positions (0 if unused) */
   uint32_t total_verts;      /* offset 16 */
   int32_t vertex_offset;     /* offset 20 */
   int32_t first_vertex;      /* offset 24 */
   uint32_t instance_id;      /* offset 28 */
   int32_t base_instance;     /* offset 32 */
   uint32_t draw_id;          /* offset 36 */
   uint64_t out_cull_addr;    /* offset 40: total_verts * 8 float cull distances (0 if unused) */
   uint64_t out_vp_idx_addr;  /* offset 48: total_verts uint32 viewport indices (0 if unused) */
};
static_assert(sizeof(struct panvk_poly_pos_params) == 56,
              "struct panvk_poly_pos_params layout mismatch");

struct panvk_gs_vs_params {
   uint64_t index_buf_addr;   /* offset 0 */
   uint64_t out_vtx_buf_addr; /* offset 8: verts_per_inst * inst_count * vs_out_stride_B */
   uint32_t verts_per_inst;   /* offset 16 */
   uint32_t instance_count;   /* offset 20 */
   uint32_t index_size;       /* offset 24: 0=direct, 1/2/4=indexed */
   uint32_t index_buf_size;   /* offset 28 */
   uint32_t first_index;      /* offset 32 */
   int32_t vertex_offset;     /* offset 36 */
   int32_t first_vertex;      /* offset 40 */
   int32_t base_instance;     /* offset 44 */
   uint32_t draw_id;          /* offset 48 */
   uint32_t view_index;       /* offset 52 */
   uint32_t restart_enable;   /* offset 56 */
   uint32_t per_instance_attrib_mask; /* offset 60: bit i=1 if attrib i is per-instance */
};
static_assert(sizeof(struct panvk_gs_vs_params) == 64,
              "struct panvk_gs_vs_params layout mismatch");

struct panvk_gs_exec_params {
   uint64_t vs_out_buf_addr;     /* offset 0 */
   uint64_t vs_outputs_mask;     /* offset 8 */
   uint64_t in_prim_idx_addr;    /* offset 16: restart-unrolled input prim vertex indices */
   uint64_t gs_vtx_buf_addr;     /* offset 24: total_inv * max_verts * gs_out_stride_B */
   uint64_t gs_prim_idx_addr;    /* offset 32: total_inv * max_out_prims * out_vpp * 4 */
   uint64_t gs_prim_counts_addr; /* offset 40: total_inv uint32 emitted prim counts */
   uint32_t vs_out_stride_B;     /* offset 48 */
   uint32_t prims_per_inst;      /* offset 52 */
   uint32_t total_invocations;   /* offset 56: total_in_prims * gs_invocations */
   uint32_t topo_mode;           /* offset 60: enum mesa_prim input topology */
   uint32_t has_restart_list;    /* offset 64: 1=read from in_prim_idx_addr */
   uint32_t flatshade_first;     /* offset 68 */
   uint32_t view_index;          /* offset 72 */
   uint32_t in_verts_per_prim;   /* offset 76 */
   uint32_t verts_per_inst;      /* offset 80 */
   uint32_t tess_prim_id_mode;   /* offset 84: 1=in_prim_idx_addr points to panlib_tess_params */
   uint64_t stream_vtx_stride_B; /* offset 88: byte stride between streams in gs_vtx_buf */
   uint64_t stream_pidx_stride_B;/* offset 96: byte stride between streams in gs_prim_idx_buf */
   uint64_t stream_pcnt_stride_B;/* offset 104: byte stride between streams in gs_prim_counts_buf */
};
static_assert(sizeof(struct panvk_gs_exec_params) == 112,
              "struct panvk_gs_exec_params layout mismatch");

struct panvk_gs_xfb_copy {
   uint16_t src_off_B; /* byte offset in gs_vtx_buf vertex (0xffff = write 0) */
   uint16_t dst_off_B; /* byte offset in XFB buffer vertex */
   uint8_t buffer;     /* XFB buffer index 0..3 */
   uint8_t size_B;     /* 2, 4, 8, 12, or 16 */
   uint8_t stream;     /* XFB stream index 0..3 */
   uint8_t _pad;
};
static_assert(sizeof(struct panvk_gs_xfb_copy) == 8,
              "struct panvk_gs_xfb_copy layout mismatch");
#endif

#if PAN_ARCH < 9

/* We could theoretically use the MAX_PER_SET values here (except for UBOs
 * where we're really limited to 256 on the shader side), but on Bifrost we
 * have to copy some tables around, which comes at an extra memory/processing
 * cost, so let's pick something smaller. */
#define MAX_PER_STAGE_SAMPLED_IMAGES 256
#define MAX_PER_STAGE_SAMPLERS 128
#define MAX_PER_STAGE_UNIFORM_BUFFERS MAX_PER_SET_UNIFORM_BUFFERS
#define MAX_PER_STAGE_STORAGE_BUFFERS 64
#define MAX_PER_STAGE_STORAGE_IMAGES 32
#define MAX_PER_STAGE_INPUT_ATTACHMENTS MAX_PER_SET_INPUT_ATTACHMENTS

#else

#define MAX_PER_STAGE_SAMPLED_IMAGES MAX_PER_SET_SAMPLED_IMAGES
#define MAX_PER_STAGE_SAMPLERS MAX_PER_SET_SAMPLERS
#define MAX_PER_STAGE_UNIFORM_BUFFERS MAX_PER_SET_UNIFORM_BUFFERS
#define MAX_PER_STAGE_STORAGE_BUFFERS MAX_PER_SET_STORAGE_BUFFERS
#define MAX_PER_STAGE_STORAGE_IMAGES MAX_PER_SET_STORAGE_IMAGES
#define MAX_PER_STAGE_INPUT_ATTACHMENTS MAX_PER_SET_INPUT_ATTACHMENTS

#endif

#define MAX_PER_STAGE_RESOURCES (                                              \
   MAX_PER_STAGE_SAMPLED_IMAGES + MAX_PER_STAGE_SAMPLERS +                     \
   MAX_PER_STAGE_UNIFORM_BUFFERS + MAX_PER_STAGE_STORAGE_BUFFERS +             \
   MAX_PER_STAGE_STORAGE_IMAGES + MAX_PER_STAGE_INPUT_ATTACHMENTS)

struct nir_shader;
struct pan_blend_state;
struct panvk_device;

enum panvk_varying_buf_id {
   PANVK_VARY_BUF_GENERAL,
   PANVK_VARY_BUF_POSITION,
   PANVK_VARY_BUF_PSIZ,

   /* Keep last */
   PANVK_VARY_BUF_MAX,
};

#if PAN_ARCH < 9
enum panvk_desc_table_id {
   PANVK_DESC_TABLE_USER = 0,
   PANVK_DESC_TABLE_CS_DYN_SSBOS = MAX_SETS,
   PANVK_DESC_TABLE_COMPUTE_COUNT = PANVK_DESC_TABLE_CS_DYN_SSBOS + 1,
   PANVK_DESC_TABLE_VS_DYN_SSBOS = MAX_SETS,
   PANVK_DESC_TABLE_FS_DYN_SSBOS = MAX_SETS + 1,
   PANVK_DESC_TABLE_GFX_COUNT = PANVK_DESC_TABLE_FS_DYN_SSBOS + 1,
};
#endif

#define PANVK_COLOR_ATTACHMENT(x) (x)
#define PANVK_ZS_ATTACHMENT       255

struct panvk_input_attachment_info {
   uint32_t target;
   uint32_t conversion;
};

/* One attachment per color, one for depth, one for stencil, and the last one
 * for the attachment without an InputAttachmentIndex attribute. */
#define INPUT_ATTACHMENT_MAP_SIZE 11

#define FAU_WORD_SIZE sizeof(uint64_t)

#define aligned_u64 __attribute__((aligned(sizeof(uint64_t)))) uint64_t

/* System values which are common to both graphics and compute.  These are
 * always at the same offset in both graphics and compute allowing us to
 * compile the shader without knowing which queue it will be dispatched on.
 */
struct panvk_common_sysvals_inner {
   /* Address of sysval/push constant buffer used for indirect loads */
   aligned_u64 push_uniforms;

   /* Address of the printf buffer */
   aligned_u64 printf_buffer_address;

   /* Address of the shader constant data buffer */
   aligned_u64 constant_data;
} __attribute__((aligned(FAU_WORD_SIZE)));

struct panvk_common_sysvals {
   uint32_t _pad[4];
   struct panvk_common_sysvals_inner common;
} __attribute__((aligned(FAU_WORD_SIZE)));

static_assert((offsetof(struct panvk_common_sysvals, common) %
               FAU_WORD_SIZE) == 0,
              "struct panvk_graphics_sysvals_inner must be 8-byte aligned");
static_assert((sizeof(struct panvk_common_sysvals_inner) %
               FAU_WORD_SIZE) == 0,
              "struct panvk_graphics_sysvals_inner must be 8-byte aligned");

#define SYSVALS_COMMON_START \
   (offsetof(struct panvk_common_sysvals, common) / FAU_WORD_SIZE)

#define SYSVALS_COMMON_COUNT \
   (sizeof(struct panvk_common_sysvals_inner) / FAU_WORD_SIZE)

#define SYSVALS_COMMON_END (SYSVALS_COMMON_START + SYSVALS_COMMON_COUNT)

struct panvk_graphics_sysvals {
   /* Blend constants MUST come first because their position cannot depend on
    * the FAU packing of the fragment shader.
    */
   struct {
      float constants[4];
   } blend;

   /* This must be at the same offset for both compute and graphics */
   struct panvk_common_sysvals_inner common;

   struct {
      struct {
         float x, y, z;
      } scale, offset;
   } viewport;

   struct {
#if PAN_ARCH < 9
      int32_t raw_vertex_offset;
#endif
      int32_t first_vertex;
      int32_t base_instance;
      uint32_t noperspective_varyings;
#if PAN_ARCH >= 10
      uint32_t viewport_index;
      aligned_u64 xfb_params;
      aligned_u64 gs_out_buf;
#endif
   } vs;

   struct {
      aligned_u64 blend_descs[MAX_RTS];
#if PAN_ARCH >= 10
      float depth_bounds[2];
      aligned_u64 stat_invocations_ptr;
#endif
   } fs;

   struct panvk_input_attachment_info iam[INPUT_ATTACHMENT_MAP_SIZE];

#if PAN_ARCH < 9
   /* gl_Layer on Bifrost is a bit of hack. We have to issue one draw per
    * layer, and filter primitives at the VS level.
    */
   int32_t layer_id;

   struct {
      aligned_u64 sets[PANVK_DESC_TABLE_GFX_COUNT];
   } desc;
#endif
} __attribute__((aligned(FAU_WORD_SIZE)));

static_assert(offsetof(struct panvk_graphics_sysvals, blend) == 0,
              "panvk_graphics_sysvals::blend must be at the start");
static_assert(offsetof(struct panvk_graphics_sysvals, common) ==
                 offsetof(struct panvk_common_sysvals, common),
              "Common sysvals must be at the same offset everywhere");
static_assert((sizeof(struct panvk_graphics_sysvals) % FAU_WORD_SIZE) == 0,
              "struct panvk_graphics_sysvals must be 8-byte aligned");
#if PAN_ARCH < 9
static_assert((offsetof(struct panvk_graphics_sysvals, desc) % FAU_WORD_SIZE) ==
                 0,
              "panvk_graphics_sysvals::desc must be 8-byte aligned");
#endif

struct panvk_compute_sysvals {
   struct {
      uint32_t x, y, z;
   } base;

   uint32_t unaligned_invocations_x;

   /* This must be at the same offset for both compute and graphics */
   struct panvk_common_sysvals_inner common;

   struct {
      uint32_t x, y, z;
   } num_work_groups;
   struct {
      uint32_t x, y, z;
   } local_group_size;

#if PAN_ARCH < 9
   struct {
      aligned_u64 sets[PANVK_DESC_TABLE_COMPUTE_COUNT];
   } desc;
#endif
} __attribute__((aligned(FAU_WORD_SIZE)));

static_assert(offsetof(struct panvk_compute_sysvals, common) ==
                 offsetof(struct panvk_common_sysvals, common),
              "Common sysvals must be at the same offset everywhere");
static_assert((sizeof(struct panvk_compute_sysvals) % FAU_WORD_SIZE) == 0,
              "struct panvk_compute_sysvals must be 8-byte aligned");
#if PAN_ARCH < 9
static_assert((offsetof(struct panvk_compute_sysvals, desc) % FAU_WORD_SIZE) ==
                 0,
              "panvk_compute_sysvals::desc must be 8-byte aligned");
#endif

/* This is not the final offset in the push constant buffer (AKA FAU), but
 * just a magic offset we use before packing push constants so we can easily
 * identify the type of push constant (driver sysvals vs user push constants).
 */
#define SYSVALS_PUSH_CONST_BASE MAX_PUSH_CONSTANTS_SIZE

#define common_sysval_size(__name)                                             \
   sizeof(((struct panvk_common_sysvals *)NULL)->common.__name)

#define graphics_sysval_size(__name)                                           \
   sizeof(((struct panvk_graphics_sysvals *)NULL)->__name)

#define compute_sysval_size(__name)                                            \
   sizeof(((struct panvk_compute_sysvals *)NULL)->__name)

#define sysval_size(__ptype, __name) __ptype##_sysval_size(__name)

#define common_sysval_offset(__name)                                           \
   offsetof(struct panvk_common_sysvals, common.__name)

#define graphics_sysval_offset(__name)                                         \
   offsetof(struct panvk_graphics_sysvals, __name)

#define compute_sysval_offset(__name)                                          \
   offsetof(struct panvk_compute_sysvals, __name)

#define sysval_offset(__ptype, __name) __ptype##_sysval_offset(__name)

#define sysval_entry_size(__ptype, __name)                                     \
   sizeof(((struct panvk_##__ptype##_sysvals *)NULL)->__name[0])

#define sysval_entry_offset(__ptype, __name, __idx)                            \
   (sysval_offset(__ptype, __name) +                                           \
    (sysval_entry_size(__ptype, __name) * __idx))

#define sysval_fau_start(__ptype, __name)                                      \
   (sysval_offset(__ptype, __name) / FAU_WORD_SIZE)

#define sysval_fau_end(__ptype, __name)                                        \
   ((sysval_offset(__ptype, __name) + sysval_size(__ptype, __name) - 1) /      \
    FAU_WORD_SIZE)

#define sysval_fau_entry_start(__ptype, __name, __idx)                         \
   (sysval_entry_offset(__ptype, __name, __idx) / FAU_WORD_SIZE)

#define sysval_fau_entry_end(__ptype, __name, __idx)                           \
   ((sysval_entry_offset(__ptype, __name, __idx + 1) - 1) / FAU_WORD_SIZE)

#define shader_remapped_fau_offset(__shader, __kind, __offset)                 \
   ((FAU_WORD_SIZE * BITSET_PREFIX_SUM((__shader)->fau.used_##__kind,          \
                                       (__offset) / FAU_WORD_SIZE)) +          \
    ((__offset) % FAU_WORD_SIZE))

#define shader_remapped_sysval_offset(__shader, __offset)                      \
   shader_remapped_fau_offset(__shader, sysvals, __offset)

#define shader_remapped_push_const_offset(__shader, __offset)                  \
   (((__shader)->fau.sysval_count * FAU_WORD_SIZE) +                     \
    shader_remapped_fau_offset(__shader, push_consts, __offset))

#define shader_use_sysval(__shader, __ptype, __name)                           \
   BITSET_SET_RANGE((__shader)->fau.used_sysvals,                              \
                    sysval_fau_start(__ptype, __name),                         \
                    sysval_fau_end(__ptype, __name))

#define shader_uses_sysval(__shader, __ptype, __name)                          \
   BITSET_TEST_RANGE((__shader)->fau.used_sysvals,                             \
                     sysval_fau_start(__ptype, __name),                        \
                     sysval_fau_end(__ptype, __name))

#define shader_uses_sysval_entry(__shader, __ptype, __name, __idx)             \
   BITSET_TEST_RANGE((__shader)->fau.used_sysvals,                             \
                     sysval_fau_entry_start(__ptype, __name, __idx),           \
                     sysval_fau_entry_end(__ptype, __name, __idx))

#define shader_use_sysval_range(__shader, __base, __range)                     \
   BITSET_SET_RANGE((__shader)->fau.used_sysvals, (__base) / FAU_WORD_SIZE,    \
                    ((__base) + (__range) - 1) / FAU_WORD_SIZE)

#define shader_use_push_const_range(__shader, __base, __range)                 \
   BITSET_SET_RANGE((__shader)->fau.used_push_consts,                          \
                    (__base) / FAU_WORD_SIZE,                                  \
                    ((__base) + (__range) - 1) / FAU_WORD_SIZE)

#define load_sysval(__b, __ptype, __bitsz, __name)                             \
   nir_load_push_constant(                                                     \
      __b, sysval_size(__ptype, __name) / ((__bitsz) / 8), __bitsz,            \
      nir_imm_int(__b, sysval_offset(__ptype, __name)),                        \
      .base = SYSVALS_PUSH_CONST_BASE)

#define load_sysval_entry(__b, __ptype, __bitsz, __name, __dyn_idx)            \
   nir_load_push_constant(                                                     \
      __b, sysval_entry_size(__ptype, __name) / ((__bitsz) / 8), __bitsz,      \
      nir_imul_imm(__b, __dyn_idx, sysval_entry_size(__ptype, __name)),        \
      .base = SYSVALS_PUSH_CONST_BASE + sysval_offset(__ptype, __name),        \
      .range = sysval_size(__ptype, __name))

#if PAN_ARCH < 9
enum panvk_bifrost_desc_table_type {
   PANVK_BIFROST_DESC_TABLE_INVALID = -1,

   /* UBO is encoded on 8 bytes */
   PANVK_BIFROST_DESC_TABLE_UBO = 0,

   /* Images are using a <3DAttributeBuffer,Attribute> pair, each
    * of them being stored in a separate table. */
   PANVK_BIFROST_DESC_TABLE_IMG,

   /* Texture and sampler are encoded on 32 bytes */
   PANVK_BIFROST_DESC_TABLE_TEXTURE,
   PANVK_BIFROST_DESC_TABLE_SAMPLER,

   PANVK_BIFROST_DESC_TABLE_COUNT,
};
#endif

#define COPY_DESC_HANDLE(table, idx)           ((table << 28) | (idx))
#define COPY_DESC_HANDLE_EXTRACT_INDEX(handle) ((handle) & BITFIELD_MASK(28))
#define COPY_DESC_HANDLE_EXTRACT_TABLE(handle) ((handle) >> 28)

#define MAX_COMPUTE_SYSVAL_FAUS                                                \
   (sizeof(struct panvk_compute_sysvals) / FAU_WORD_SIZE)
#define MAX_GFX_SYSVAL_FAUS                                                    \
   (sizeof(struct panvk_graphics_sysvals) / FAU_WORD_SIZE)
#define MAX_SYSVAL_FAUS     MAX2(MAX_COMPUTE_SYSVAL_FAUS, MAX_GFX_SYSVAL_FAUS)
#define MAX_PUSH_CONST_FAUS (MAX_PUSH_CONSTANTS_SIZE / FAU_WORD_SIZE)

#define PANVK_MAX_FAU_PUSH_UBOS 4

struct panvk_fau_push_ubo {
   uint8_t set;          /* Vulkan descriptor set 0..MAX_SETS-1 */
   uint8_t fau_offset;   /* start 64-bit FAU slot in push_uniforms */
   uint8_t qword_count;  /* number of 64-bit words (8 bytes each) */
   uint8_t _pad;
   uint16_t desc_idx;    /* descriptor index inside set */
   uint16_t ubo_offset;  /* 8-byte aligned byte offset in UBO */
};

struct panvk_shader_fau_info {
   BITSET_DECLARE(used_sysvals, MAX_SYSVAL_FAUS);
   BITSET_DECLARE(used_push_consts, MAX_PUSH_CONST_FAUS);
   uint32_t sysval_count;
   uint32_t total_count;
#if PAN_ARCH >= 10
   struct panvk_fau_push_ubo push_ubos[PANVK_MAX_FAU_PUSH_UBOS];
   uint8_t push_ubo_count;
   uint8_t push_ubo_set_mask;
#endif
};

struct panvk_shader_desc_info {
   uint32_t used_set_mask;

#if PAN_ARCH < 9
   struct {
      uint32_t map[MAX_DYNAMIC_UNIFORM_BUFFERS];
      uint32_t count;
   } dyn_ubos;
   struct {
      uint32_t map[MAX_DYNAMIC_STORAGE_BUFFERS];
      uint32_t count;
   } dyn_ssbos;
   struct {
      struct panvk_priv_mem map;
      uint32_t count[PANVK_BIFROST_DESC_TABLE_COUNT];
   } others;
#else
   struct {
      uint32_t map[MAX_DYNAMIC_BUFFERS];
      uint32_t count;
   } dyn_bufs;
   uint32_t fs_varying_attr_desc_count;
#endif
};

struct panvk_shader_variant {
   struct pan_shader_info info;

   union {
      struct {
         struct pan_compute_dim local_size;
      } cs;

      struct {
         struct pan_earlyzs_lut earlyzs_lut;
         uint32_t input_attachment_read;
         uint32_t tile_image_color_read;
         bool tile_image_z_read;
         bool tile_image_s_read;
      } fs;
   };

   struct panvk_shader_fau_info fau;

   /* Pre-packed 64-bit FAU immediate template derived from info.fau so draw
    * hot paths can memcpy constants directly instead of scanning all FAU words. */
   struct {
      uint8_t start;
      uint8_t count;
      uint64_t values[PAN_MAX_PUSH / 2];
   } fau_imm;

   const void *bin_ptr;
   uint32_t bin_size;
   bool own_bin;

#if PAN_ARCH < 9
   const void *data_ptr;
   uint32_t data_size;
   struct panvk_priv_mem data_mem;
#endif

   struct panvk_priv_mem code_mem;

#if PAN_ARCH < 9
   struct panvk_priv_mem rsd;
#else
   union {
      struct panvk_priv_mem spd;
      struct {
#if PAN_ARCH < 12
         struct panvk_priv_mem pos_points;
         struct panvk_priv_mem pos_triangles;
         struct panvk_priv_mem var;
#else
         struct panvk_priv_mem all_points;
         struct panvk_priv_mem all_triangles;
#endif
      } spds;
   };
#endif

   const char *nir_str;
   const char *asm_str;
};

static inline void
panvk_shader_variant_init_fau_imm(struct panvk_shader_variant *shader)
{
   const struct pan_fau_layout *fau = &shader->info.fau;
   unsigned start = PAN_MAX_PUSH / 2;
   unsigned end = 0;

   pan_fau_foreach_imm(fau, i) {
      unsigned idx = i / 2;
      assert(idx < PAN_MAX_PUSH / 2);
      if (idx < start)
         start = idx;
      if (idx + 1 > end)
         end = idx + 1;
   }

   if (start >= end) {
      shader->fau_imm.start = 0;
      shader->fau_imm.count = 0;
      return;
   }

   unsigned count = end - start;
   memset(shader->fau_imm.values, 0, count * sizeof(uint64_t));
   pan_fau_foreach_imm(fau, i) {
      unsigned idx = i / 2 - start;
      bool hi = (i & 1) != 0;
      shader->fau_imm.values[idx] |= (uint64_t)fau->words[i].constant << (32 * hi);
   }

   shader->fau_imm.start = start;
   shader->fau_imm.count = count;
}

enum panvk_vs_variant {
   /* Hardware vertex shader, when next stage is fragment */
   PANVK_VS_VARIANT_HW,
#if PAN_ARCH >= 10
   /* Compute shader variant for VK_EXT_transform_feedback capture */
   PANVK_VS_VARIANT_XFB,
   /* Position-only compute shader variant for non-solid polygon face culling */
   PANVK_VS_VARIANT_POLY_POS,
   /* Compute shader variant feeding a geometry shader */
   PANVK_VS_VARIANT_GS_IN,
#endif

   PANVK_VS_VARIANTS,
};

#if PAN_ARCH >= 10
enum panvk_gs_variant {
   /* Hardware vertex shader variant for IDVS rasterization of GS output */
   PANVK_GS_VARIANT_RAST,
   /* Lowered compute shader executing the user geometry shader */
   PANVK_GS_VARIANT_CS,

   PANVK_GS_VARIANTS,
};

enum panvk_tes_variant {
   /* Hardware vertex shader variant for direct IDVS rasterization of TES */
   PANVK_TES_VARIANT_HW,
   /* Lowered compute shader variant feeding GS / XFB / non-solid poly */
   PANVK_TES_VARIANT_CS,

   PANVK_TES_VARIANTS,
};
#endif

enum panvk_fs_variant {
   /* Hardware fragment shader */
   PANVK_FS_VARIANT_HW,
#if PAN_ARCH >= 10
   /* Fragment shader variant with depth bounds test via tilebuffer depth load */
   PANVK_FS_VARIANT_DEPTH_BOUNDS,
   /* Fragment shader variant with pipeline statistics invocation counter */
   PANVK_FS_VARIANT_STATISTICS,
#endif

   PANVK_FS_VARIANTS,
};

#if PAN_ARCH >= 10
struct panvk_fs_lazy_state;
#endif

struct panvk_shader {
   struct vk_shader vk;

   struct panvk_shader_desc_info desc_info;

#if PAN_ARCH >= 10
   simple_mtx_t lazy_lock;
   uint32_t compiled_variant_mask;
   struct panvk_fs_lazy_state *fs_lazy;
   struct {
      uint8_t buffers_written;
      uint8_t stream_buffers[PANVK_MAX_XFB_STREAMS];
      uint16_t strides[PANVK_MAX_XFB_BUFFERS];
   } xfb;
   uint8_t clip_dist_count;
   uint8_t cull_dist_count;
   uint8_t writes_viewport;
   uint64_t vs_gs_outputs_mask;
   struct {
      uint64_t outputs_mask;
      uint32_t out_stride_B;
      uint16_t vertices_out;
      uint8_t invocations;
      uint8_t input_prim;
      uint8_t output_prim;
      uint8_t reduced_out_prim;
      uint8_t active_stream_mask;
      uint8_t writes_prim_id;
      uint8_t writes_layer;
      uint8_t writes_psiz;
      uint8_t pos_slot_off;
      uint8_t cull_slot_off;
      uint8_t cull_in_clip_slot;
      uint8_t vp_slot_off;
   } gs;
   struct {
      uint64_t per_vertex_outputs_mask;
      uint32_t nr_patch_outputs;
      uint32_t out_stride_el;
      uint8_t vertices_out;
      uint8_t _pad[3];
   } tcs;
   struct {
      uint64_t outputs_mask;
      uint32_t out_stride_B;
      uint8_t primitive_mode;
      uint8_t spacing;
      uint8_t ccw;
      uint8_t point_mode;
      uint8_t reduced_out_prim;
      uint8_t pos_slot_off;
      uint8_t cull_slot_off;
      uint8_t cull_in_clip_slot;
      uint8_t vp_slot_off;
      uint8_t _pad[3];
   } tes;
   uint32_t gs_xfb_copy_count;
   struct panvk_gs_xfb_copy *gs_xfb_copies;
#endif

   struct panvk_shader_variant variants[];
};

static inline unsigned
panvk_shader_num_variants(mesa_shader_stage stage)
{
   if (stage == MESA_SHADER_VERTEX)
      return PANVK_VS_VARIANTS;

#if PAN_ARCH >= 10
   if (stage == MESA_SHADER_GEOMETRY)
      return PANVK_GS_VARIANTS;
   if (stage == MESA_SHADER_TESS_EVAL)
      return PANVK_TES_VARIANTS;
#endif

   if (stage == MESA_SHADER_FRAGMENT)
      return PANVK_FS_VARIANTS;

   return 1;
}

static const char *panvk_vs_shader_variant_name[] = {
   [PANVK_VS_VARIANT_HW] = NULL,
#if PAN_ARCH >= 10
   [PANVK_VS_VARIANT_XFB] = "xfb",
   [PANVK_VS_VARIANT_POLY_POS] = "poly_pos",
   [PANVK_VS_VARIANT_GS_IN] = "gs_in",
#endif
};

#if PAN_ARCH >= 10
static const char *panvk_gs_shader_variant_name[] = {
   [PANVK_GS_VARIANT_RAST] = "gs_rast",
   [PANVK_GS_VARIANT_CS] = NULL,
};

static const char *panvk_tes_shader_variant_name[] = {
   [PANVK_TES_VARIANT_HW] = NULL,
   [PANVK_TES_VARIANT_CS] = "tes_cs",
};
#endif

static const char *panvk_fs_shader_variant_name[] = {
   [PANVK_FS_VARIANT_HW] = NULL,
#if PAN_ARCH >= 10
   [PANVK_FS_VARIANT_DEPTH_BOUNDS] = "depth_bounds",
   [PANVK_FS_VARIANT_STATISTICS] = "statistics",
#endif
};

static const char *
panvk_shader_variant_name(const struct panvk_shader *shader,
                          struct panvk_shader_variant *variant)
{
   unsigned i = variant - shader->variants;
   assert(i < panvk_shader_num_variants(shader->vk.stage));

   if (shader->vk.stage == MESA_SHADER_VERTEX) {
      assert(i < ARRAY_SIZE(panvk_vs_shader_variant_name));
      return panvk_vs_shader_variant_name[i];
   }

#if PAN_ARCH >= 10
   if (shader->vk.stage == MESA_SHADER_GEOMETRY) {
      assert(i < ARRAY_SIZE(panvk_gs_shader_variant_name));
      return panvk_gs_shader_variant_name[i];
   }
   if (shader->vk.stage == MESA_SHADER_TESS_EVAL) {
      assert(i < ARRAY_SIZE(panvk_tes_shader_variant_name));
      return panvk_tes_shader_variant_name[i];
   }
#endif

   if (shader->vk.stage == MESA_SHADER_FRAGMENT) {
      assert(i < ARRAY_SIZE(panvk_fs_shader_variant_name));
      return panvk_fs_shader_variant_name[i];
   }

   assert(panvk_shader_num_variants(shader->vk.stage) == 1);

   return NULL;
}

static const struct panvk_shader_variant *
panvk_shader_only_variant(const struct panvk_shader *shader)
{
   if (!shader)
      return NULL;

   assert(panvk_shader_num_variants(shader->vk.stage) == 1);
   return &shader->variants[0];
}

static const struct panvk_shader_variant *
panvk_shader_hw_variant(const struct panvk_shader *shader)
{
   if (!shader)
      return NULL;

   return &shader->variants[0];
}

#if PAN_ARCH >= 10
static inline const struct panvk_shader_variant *
panvk_shader_xfb_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_VERTEX)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_VS_VARIANT_XFB];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_poly_pos_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_VERTEX)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_VS_VARIANT_POLY_POS];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_gs_in_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_VERTEX)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_VS_VARIANT_GS_IN];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_gs_cs_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_GEOMETRY)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_GS_VARIANT_CS];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_gs_rast_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_GEOMETRY)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_GS_VARIANT_RAST];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_tcs_cs_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_TESS_CTRL)
      return NULL;

   const struct panvk_shader_variant *var = &shader->variants[0];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_tes_hw_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_TESS_EVAL)
      return NULL;

   /* Always compiled as the primary TES variant (like panvk_shader_hw_variant);
    * an empty TES followed by GS or rasterizer discard legitimately has
    * bin_size == 0 and must not drop the draw call.
    */
   return &shader->variants[PANVK_TES_VARIANT_HW];
}

static inline const struct panvk_shader_variant *
panvk_shader_tes_cs_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_TESS_EVAL)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_TES_VARIANT_CS];
   return var->bin_size ? var : NULL;
}

const struct panvk_shader_variant *
panvk_per_arch(shader_get_fs_variant_lazy)(struct panvk_device *dev,
                                           struct panvk_shader *shader,
                                           enum panvk_fs_variant vidx,
                                           VkResult *err_out);

static inline const struct panvk_shader_variant *
panvk_shader_depth_bounds_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_FRAGMENT)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_FS_VARIANT_DEPTH_BOUNDS];
   return var->bin_size ? var : NULL;
}

static inline const struct panvk_shader_variant *
panvk_shader_statistics_variant(const struct panvk_shader *shader)
{
   if (!shader || shader->vk.stage != MESA_SHADER_FRAGMENT)
      return NULL;

   const struct panvk_shader_variant *var =
      &shader->variants[PANVK_FS_VARIANT_STATISTICS];
   return var->bin_size ? var : NULL;
}

VkResult panvk_per_arch(create_depth_bounds_null_fs)(
   struct panvk_device *dev, struct vk_shader **shader_out);
#endif

static inline uint64_t
panvk_shader_variant_get_dev_addr(const struct panvk_shader_variant *shader)
{
   return shader != NULL ? panvk_priv_mem_dev_addr(shader->code_mem) : 0;
}

#define panvk_shader_foreach_variant(__shader, __var)                          \
   for (struct panvk_shader_variant *__var = (__shader)->variants;             \
        (__shader) && __var < (__shader)->variants +                           \
                   panvk_shader_num_variants((__shader)->vk.stage);            \
        ++__var)

#define panvk_shader_foreach_variant_const(__shader, __var)                    \
   for (const struct panvk_shader_variant *__var = (__shader)->variants;       \
        (__shader) && __var < (__shader)->variants +                           \
                   panvk_shader_num_variants((__shader)->vk.stage);            \
        ++__var)

#if PAN_ARCH < 9
struct panvk_shader_link {
   struct {
      struct panvk_priv_mem attribs;
   } vs, fs;
   unsigned buf_strides[PANVK_VARY_BUF_MAX];
};

VkResult panvk_per_arch(link_shaders)(struct panvk_pool *desc_pool,
                                      const struct panvk_shader_variant *vs,
                                      const struct panvk_shader_variant *fs,
                                      struct panvk_shader_link *link);

static inline void
panvk_shader_link_cleanup(struct panvk_shader_link *link)
{
   panvk_pool_free_mem(&link->vs.attribs);
   panvk_pool_free_mem(&link->fs.attribs);
}
#endif

bool panvk_per_arch(nir_lower_input_attachment_loads)(
   nir_shader *nir,
   const struct vk_graphics_pipeline_state *state,
   uint32_t *input_attachment_read_out);

void panvk_per_arch(nir_lower_descriptors)(
   nir_shader *nir, struct panvk_device *dev,
   const struct vk_pipeline_robustness_state *rs, uint32_t set_layout_count,
   struct vk_descriptor_set_layout *const *set_layouts,
   const struct vk_graphics_pipeline_state *state,
   struct panvk_shader_desc_info *desc_info);

/* This a stripped-down version of panvk_shader for internal shaders that
 * are managed by vk_meta (blend and preload shaders). Those don't need the
 * complexity inherent to user provided shaders as they're not exposed. */
struct panvk_internal_shader {
   struct vk_shader vk;
   struct pan_shader_info info;
   struct panvk_priv_mem code_mem;

#if PAN_ARCH < 9
   struct panvk_priv_mem rsd;
#else
   struct panvk_priv_mem spd;
#endif
};

VK_DEFINE_NONDISP_HANDLE_CASTS(panvk_internal_shader, vk.base, VkShaderEXT,
                               VK_OBJECT_TYPE_SHADER_EXT)

void panvk_per_arch(compiler_lock)(void);
void panvk_per_arch(compiler_unlock)(void);

VkResult panvk_per_arch(create_internal_shader)(
   struct panvk_device *dev, nir_shader *nir,
   struct pan_compile_inputs *compiler_inputs,
   struct panvk_internal_shader **shader_out);

VkResult panvk_per_arch(create_shader_from_binary)(
   struct panvk_device *dev, const struct pan_shader_info *info,
   struct pan_compute_dim local_size, const void *bin_ptr, size_t bin_size,
   struct panvk_shader **shader_out);

VkResult panvk_per_arch(create_shader)(
   struct panvk_device *dev, nir_shader *nir, struct panvk_shader **shader_out);

#endif
