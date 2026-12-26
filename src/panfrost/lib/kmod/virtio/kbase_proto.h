/*
 * virtio-kbase: Shared Guest/Host ccmd protocol for Mali kbase Native Context
 *
 * Wire-compatible with Mesa's vdrm (vdrm_ccmd_req / vdrm_ccmd_rsp / vdrm_shmem).
 * SPDX-License-Identifier: MIT
 */

#ifndef VIRTIO_KBASE_PROTO_H_
#define VIRTIO_KBASE_PROTO_H_

#include <stdalign.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Context type ID inside struct virgl_renderer_capset_drm.context_type.
 * 1=MSM, 2=AMDGPU, 3=I915, 5=PANFROST, 6=KBASE (ours). */
#ifndef VIRTGPU_DRM_CONTEXT_KBASE
#define VIRTGPU_DRM_CONTEXT_KBASE     6u
#endif
#define VIRTIO_KBASE_PROTO_VERSION    1u

#ifndef DRM_HW_H_
/* Binary-identical fallback definitions when compiled outside Mesa. */
struct vdrm_shmem {
   uint32_t seqno;
   uint32_t rsp_mem_offset;
};

struct vdrm_ccmd_req {
   uint32_t cmd;
   uint32_t len;
   uint32_t seqno;
   uint32_t rsp_off;
};

struct vdrm_ccmd_rsp {
   uint32_t len;
};
#endif /* DRM_HW_H_ */

#define KBASE_PROTO_STATIC_ASSERT(t)                                           \
   _Static_assert(sizeof(struct t) % 8 == 0,                                   \
                  "sizeof(struct " #t ") must be a multiple of 8");            \
   _Static_assert(alignof(struct t) <= 8,                                      \
                  "alignof(struct " #t ") must be <= 8");

/* Capability bits returned in capset / GET_PROPS */
#define VKBASE_CAP_CSF                (1u << 0)
#define VKBASE_CAP_ARENA_IO_COHERENT  (1u << 1)
#define VKBASE_CAP_DMA_HEAP_SCANOUT   (1u << 2)
#define VKBASE_CAP_EXEC_VA            (1u << 3)
#define VKBASE_CAP_TILER_HEAP_V2      (1u << 4)
#define VKBASE_CAP_MEM_ALIAS          (1u << 5)
#define VKBASE_CAP_SUBMIT_ACK         (1u << 6)
#define VKBASE_CAP_EVENT_IO           (1u << 7)
#define VKBASE_CAP_DMA_HEAP_IMPORT    (1u << 8)
#define VKBASE_CAP_FAST_RING          (1u << 9)
#define VKBASE_REQUIRED_CAPS (VKBASE_CAP_CSF | VKBASE_CAP_ARENA_IO_COHERENT | VKBASE_CAP_EXEC_VA | VKBASE_CAP_MEM_ALIAS | VKBASE_CAP_SUBMIT_ACK | VKBASE_CAP_EVENT_IO)

/* High bit of virtio-gpu blob_id requests Write-Combining (Normal-NC) Guest
 * mapping via VIRTIO_GPU_MAP_CACHE_WC instead of VIRTIO_GPU_MAP_CACHE_CACHED.
 * Used for HOST_COHERENT (non-cached) user allocations, CSF event/timeline
 * payloads, and exported scanout buffers when Arena is not IO-coherent.
 * Bit 62 marks a Host dma_heap-backed shareable blob whose low 32 bits carry
 * the creating context's host_bo_id (zero Arena consumption, zero-copy scanout
 * and cross-context Mali UMM import). */
#define VKBASE_BLOB_ID_CACHE_WC       (1ull << 63)
#define VKBASE_BLOB_ID_DMA_HEAP       (1ull << 62)

/* Extended shmem header placed at offset 0 of the context shmem buffer. */
#define VKBASE_SHMEM_MAX_QUEUES       64u
#define VKBASE_FAST_RING_SIZE         8192u /* power-of-2 bytes */
#define VKBASE_FAST_RING_MASK         (VKBASE_FAST_RING_SIZE - 1u)

struct vkbase_fast_submit_hdr {
   uint32_t total_len;   /* 8-byte aligned record bytes (including hdr), 0 = wrap pad */
   uint32_t nr_entries;  /* 1..VKBASE_SHMEM_MAX_QUEUES */
   /* Followed by nr_entries * struct vkbase_csf_submit_entry, then payload bytes */
};
KBASE_PROTO_STATIC_ASSERT(vkbase_fast_submit_hdr)

struct vkbase_shmem {
   struct vdrm_shmem base;
   uint32_t latest_flush;
   uint32_t context_status;
   /* Per-queue latest observed seqno (index = queue_id - 1), updated in real
    * time by Host worker for zero-VM-exit polling in Guest queue_wait(). */
   uint64_t queue_seqno[VKBASE_SHMEM_MAX_QUEUES];
   /* Lock-free Guest->Host fast CSF submit ring (SPSC: Guest advances
    * fast_head, Host advances fast_tail and maintains host_awake). */
   uint32_t fast_head;
   uint32_t fast_tail;
   uint32_t host_awake;  /* 1 = Host worker actively polling, 0 = parked */
   uint32_t fast_pad;
   uint8_t  fast_ring[VKBASE_FAST_RING_SIZE];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_shmem)

/* Capset payload embedded in virgl_renderer_capset_drm.u */
struct vkbase_capset {
   uint32_t proto_version;
   uint32_t caps;
   uint16_t uapi_major;
   uint16_t uapi_minor;
   uint32_t gpu_id;
   uint64_t arena_size;
   uint64_t vram_size;
   uint32_t max_gpuprops_size;
   uint32_t gpu_mem_group;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_capset)

enum vkbase_ccmd {
   VKBASE_CCMD_NOP = 0,
   VKBASE_CCMD_GET_PROPS = 1,
   VKBASE_CCMD_GET_TIMEINFO = 2,

   /* Host-Visible single-slot memfd Arena allocations */
   VKBASE_CCMD_ARENA_ALLOC = 3,
   VKBASE_CCMD_ARENA_FREE = 4,

   /* GPU-only or Host-only scanout BO allocations */
   VKBASE_CCMD_BO_ALLOC = 5,
   VKBASE_CCMD_BO_FREE = 6,
   VKBASE_CCMD_BO_SYNC = 7,

   /* CSF Tiler Heap */
   VKBASE_CCMD_HEAP_CREATE = 8,
   VKBASE_CCMD_HEAP_DESTROY = 9,

   /* CSF Queue Group & Queue */
   VKBASE_CCMD_CSG_CREATE = 10,
   VKBASE_CCMD_CSG_DESTROY = 11,
   VKBASE_CCMD_QUEUE_CREATE = 12,
   VKBASE_CCMD_QUEUE_DESTROY = 13,

   /* CSF Submission & Synchronization */
   VKBASE_CCMD_CSF_SUBMIT = 14,
   VKBASE_CCMD_QUEUE_WAIT = 15,
   VKBASE_CCMD_QUEUE_STATUS = 16,

   /* Scanout metadata binding for zero-copy display */
   VKBASE_CCMD_SCANOUT_BIND = 17,

   /* Resolve GPU VA for a virtio-gpu hostmem-mapped blob resource */
   VKBASE_CCMD_RES_GET_GPU_VA = 18,

   /* Upload data into a Host-allocated GPU BO (e.g. EXEC_VA shader binaries) */
   VKBASE_CCMD_BO_WRITE = 19,

   /* True KBASE_IOCTL_MEM_ALIAS ring-wrap alias BO (e.g. render_desc_ringbuf) */
   VKBASE_CCMD_BO_ALIAS_CREATE = 20,

   /* Wake CSF queues blocked on timeline/event waits (KBASE_IOCTL_CS_EVENT_SIGNAL) */
   VKBASE_CCMD_EVENT_SIGNAL = 21,

   VKBASE_CCMD_EVENT_IO = 22,

   VKBASE_CCMD_MAX
};

struct vkbase_ccmd_event_io_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t write;
   uint64_t offset;
   uint64_t size;
   uint64_t words[8];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_event_io_req)

struct vkbase_ccmd_event_io_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint64_t words[8];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_event_io_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_GET_PROPS
 * Returns raw kbase GET_GPUPROPS blob + CSF glb_iface + context arena_gpu_va.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_get_props_req {
   struct vdrm_ccmd_req hdr;
   uint32_t max_blob_size;
   uint32_t guest_caps;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_get_props_req)

struct vkbase_ccmd_get_props_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;

   uint32_t caps;
   uint16_t uapi_major;
   uint16_t uapi_minor;

   uint64_t arena_gpu_va;
   uint64_t arena_size;
   uint64_t vram_size;

   /* CSF global interface capabilities */
   uint32_t csf_version;
   uint32_t csf_features;
   uint32_t csf_group_count;
   uint32_t csf_streams_per_group;
   uint32_t csf_stream_features;
   uint32_t csf_instr_features;

   uint32_t gpu_mem_group;
   uint32_t blob_size;
   /* Followed by blob_size bytes of raw KBASE_IOCTL_GET_GPUPROPS data
    * (padded to 8-byte boundary). */
   uint8_t blob[];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_get_props_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_GET_TIMEINFO
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_get_timeinfo_req {
   struct vdrm_ccmd_req hdr;
   uint32_t request_flags;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_get_timeinfo_req)

struct vkbase_ccmd_get_timeinfo_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint64_t sec;
   uint32_t nsec;
   uint32_t pad;
   uint64_t timestamp;
   uint64_t cycle_counter;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_get_timeinfo_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_ARENA_ALLOC / VKBASE_CCMD_ARENA_FREE
 * Sub-allocates a page-aligned slice from the single Host-Visible memfd Arena.
 * Inside this context, GPU VA == ctx->arena_gpu_va + arena_offset.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_arena_alloc_req {
   struct vdrm_ccmd_req hdr;
   uint64_t size;
   uint32_t align; /* 0 or power-of-2 >= 4096 */
   uint32_t flags;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_arena_alloc_req)

struct vkbase_ccmd_arena_alloc_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t bo_id;
   uint32_t pad;
   uint64_t arena_offset;
   uint64_t gpu_va;
   uint64_t size;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_arena_alloc_rsp)

struct vkbase_ccmd_arena_free_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_arena_free_req)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_BO_ALLOC / VKBASE_CCMD_BO_FREE / VKBASE_CCMD_BO_SYNC
 * GPU-only BOs (KBASE_IOCTL_MEM_ALLOC_EX) or Host-only scanout dma_heap BOs.
 * ------------------------------------------------------------------------- */
#define VKBASE_BO_FLAG_GPU_EXEC        (1u << 0)
#define VKBASE_BO_FLAG_SAME_4GB        (1u << 1)
#define VKBASE_BO_FLAG_CSF_EVENT       (1u << 2)
#define VKBASE_BO_FLAG_SCANOUT_DMAHEAP (1u << 3)
#define VKBASE_BO_FLAG_UNCACHED_GPU    (1u << 4)
#define VKBASE_BO_FLAG_GPU_RO          (1u << 5)

struct vkbase_ccmd_bo_alloc_req {
   struct vdrm_ccmd_req hdr;
   uint64_t size;
   uint32_t flags;
   uint32_t mem_group; /* 0 = default, 6 = MTK SLC group */
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_alloc_req)

struct vkbase_ccmd_bo_alloc_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t bo_id;
   uint32_t pad;
   uint64_t gpu_va;
   uint64_t size;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_alloc_rsp)

struct vkbase_ccmd_bo_free_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_free_req)

#define VKBASE_SYNC_TO_DEVICE   1u /* clean CPU cache to PoC */
#define VKBASE_SYNC_FROM_DEVICE 2u /* invalidate CPU cache */

struct vkbase_ccmd_bo_sync_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t op;
   uint64_t offset;
   uint64_t size;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_sync_req)

struct vkbase_ccmd_bo_sync_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_sync_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_HEAP_CREATE / VKBASE_CCMD_HEAP_DESTROY
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_heap_create_req {
   struct vdrm_ccmd_req hdr;
   uint32_t chunk_size;
   uint32_t initial_chunks;
   uint32_t max_chunks;
   uint16_t target_in_flight;
   uint8_t group_id;
   uint8_t flags; /* bit 0: use v2 with buf_desc_va */
   uint64_t buf_desc_va;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_heap_create_req)

struct vkbase_ccmd_heap_create_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t heap_id;
   uint32_t pad;
   uint64_t gpu_heap_va;
   uint64_t first_chunk_va;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_heap_create_rsp)

struct vkbase_ccmd_heap_destroy_req {
   struct vdrm_ccmd_req hdr;
   uint32_t heap_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_heap_destroy_req)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_CSG_CREATE / VKBASE_CCMD_CSG_DESTROY
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_csg_create_req {
   struct vdrm_ccmd_req hdr;
   uint64_t tiler_mask;
   uint64_t fragment_mask;
   uint64_t compute_mask;
   uint64_t dvs_buf;
   uint8_t cs_min;
   uint8_t priority;
   uint8_t tiler_max;
   uint8_t fragment_max;
   uint8_t compute_max;
   uint8_t csi_handlers;
   uint8_t pad[2];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_csg_create_req)

struct vkbase_ccmd_csg_create_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t csg_id;
   uint32_t group_uid;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_csg_create_rsp)

struct vkbase_ccmd_csg_destroy_req {
   struct vdrm_ccmd_req hdr;
   uint32_t csg_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_csg_destroy_req)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_QUEUE_CREATE / VKBASE_CCMD_QUEUE_DESTROY
 * Host allocates ring buffer + seqno event BO, registers & binds to CSG.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_queue_create_req {
   struct vdrm_ccmd_req hdr;
   uint32_t csg_id;
   uint32_t csi_index;
   uint32_t ring_size;
   uint8_t priority;
   uint8_t pad[3];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_create_req)

struct vkbase_ccmd_queue_create_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t queue_id;
   uint32_t pad;
   uint64_t ring_gpu_va;
   uint64_t seqno_gpu_va;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_create_rsp)

struct vkbase_ccmd_queue_destroy_req {
   struct vdrm_ccmd_req hdr;
   uint32_t queue_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_destroy_req)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_CSF_SUBMIT
 * Copies CSF command streams into Host ring buffers, updates CS_INSERT,
 * kicks the queues, and optionally arms KCPU CQS_WAIT + FENCE_SIGNAL.
 * ------------------------------------------------------------------------- */
/* Optional response slot acknowledges acceptance, not GPU completion. */
#define VKBASE_SUBMIT_FLAG_ACK         (1u << 1)
#define VKBASE_SUBMIT_FLAG_OUT_FENCE   (1u << 0)

struct vkbase_csf_submit_entry {
   uint32_t queue_id;
   uint32_t cmd_offset; /* byte offset into payload[] */
   uint32_t cmd_size;   /* bytes, must be multiple of 8 */
   uint32_t pad;
   uint64_t target_seqno;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_csf_submit_entry)

struct vkbase_ccmd_csf_submit_req {
   struct vdrm_ccmd_req hdr;
   uint32_t flags;
   uint32_t nr_entries;
   /* Followed by:
    *   struct vkbase_csf_submit_entry entries[nr_entries];
    *   uint8_t payload[]; (CSF instructions referenced by cmd_offset/cmd_size)
    */
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_csf_submit_req)

struct vkbase_ccmd_csf_submit_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_csf_submit_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_QUEUE_WAIT / VKBASE_CCMD_QUEUE_STATUS
 * ------------------------------------------------------------------------- */
/* When set in vkbase_ccmd_queue_wait_req.flags, Host never blocks the VMM
 * main thread and does not write shmem rsp_mem; instead it arms a KCPU
 * sync_file out-fence on the VirtIO-GPU SUBMIT_3D command. */
#define VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE (1u << 0)

struct vkbase_ccmd_queue_wait_req {
   struct vdrm_ccmd_req hdr;
   uint32_t queue_id;
   uint32_t flags;
   uint64_t target_seqno;
   uint64_t timeout_ns; /* relative timeout in ns */
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_wait_req)

struct vkbase_ccmd_queue_wait_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint64_t current_seqno;
   uint64_t cs_extract;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_wait_rsp)

struct vkbase_ccmd_queue_status_req {
   struct vdrm_ccmd_req hdr;
   uint32_t queue_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_status_req)

struct vkbase_ccmd_queue_status_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint64_t current_seqno;
   uint64_t cs_insert;
   uint64_t cs_extract;
   uint32_t cs_active;
   uint32_t latest_flush;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_queue_status_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_SCANOUT_BIND
 * Associates a SCANOUT_DMAHEAP BO with a VirtIO-GPU resource_id for agl.c.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_scanout_bind_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t res_id;
   uint32_t width;
   uint32_t height;
   uint32_t stride;
   uint32_t fourcc;
   uint64_t modifier;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_scanout_bind_req)

struct vkbase_ccmd_scanout_bind_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_scanout_bind_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_RES_GET_GPU_VA
 * Returns the context GPU VA & Arena offset for a mapped virtio-gpu blob.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_res_get_gpu_va_req {
   struct vdrm_ccmd_req hdr;
   uint32_t res_id;
   uint32_t pad;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_res_get_gpu_va_req)

struct vkbase_ccmd_res_get_gpu_va_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint64_t arena_offset; /* UINT64_MAX when backed by Host dma_heap */
   uint64_t gpu_va;
   uint64_t size;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_res_get_gpu_va_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_BO_WRITE
 * Writes CPU data into a Host-allocated GPU BO (e.g. EXEC_VA shader pool).
 * Payload bytes follow immediately after the header; hdr.len is 8B-aligned.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_bo_write_req {
   struct vdrm_ccmd_req hdr;
   uint32_t bo_id;
   uint32_t data_size;
   uint64_t offset;
   uint8_t data[];
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_write_req)

struct vkbase_ccmd_bo_write_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_write_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_BO_ALIAS_CREATE
 * Allocates a backing SAME_VA GPU BO of `stride_size` bytes and maps it
 * `count` times consecutively via KBASE_IOCTL_MEM_ALIAS inside a single
 * 4 GiB VA range (required by PanVK CSF render_desc_ringbuf wraparound).
 * Freed via standard VKBASE_CCMD_BO_FREE(bo_id).
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_bo_alias_create_req {
   struct vdrm_ccmd_req hdr;
   uint64_t stride_size; /* page-aligned single copy size */
   uint32_t count;       /* 1..4 consecutive aliases */
   uint32_t mem_group;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_alias_create_req)

struct vkbase_ccmd_bo_alias_create_rsp {
   struct vdrm_ccmd_rsp hdr;
   int32_t ret;
   uint32_t bo_id;
   uint32_t pad;
   uint64_t gpu_va;
   uint64_t total_size;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_bo_alias_create_rsp)

/* -------------------------------------------------------------------------
 * VKBASE_CCMD_EVENT_SIGNAL
 * Fire-and-forget wake for CSF streams blocked on timeline/event SYNC_WAIT.
 * ------------------------------------------------------------------------- */
struct vkbase_ccmd_event_signal_req {
   struct vdrm_ccmd_req hdr;
};
KBASE_PROTO_STATIC_ASSERT(vkbase_ccmd_event_signal_req)

#ifdef __cplusplus
}
#endif

#endif /* VIRTIO_KBASE_PROTO_H_ */
