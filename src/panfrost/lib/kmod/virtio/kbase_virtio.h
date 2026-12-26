/*
 * virtio-kbase Guest vdrm client for Mesa PanVK-kbase
 * SPDX-License-Identifier: MIT
 */

#ifndef KBASE_VIRTIO_H_
#define KBASE_VIRTIO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "c11/threads.h"
#include "vdrm.h"
#include "kbase_proto.h"

#define KBASE_VIRTIO_BO_CACHE_BUCKETS        14u  /* 4 KiB .. 32 MiB */
#define KBASE_VIRTIO_BO_CACHE_MAX_PER        32u
#define KBASE_VIRTIO_HV_CACHE_MAX_BO         (2ull * 1024ull * 1024ull)
#define KBASE_VIRTIO_HV_CACHE_MAX_BYTES      (8ull * 1024ull * 1024ull)
#define KBASE_VIRTIO_GPU_CACHE_MAX_BYTES     (64ull * 1024ull * 1024ull)

struct kbase_virtio_hv_cached_bo {
   uint32_t gem_handle;
   uint32_t res_id;
   void *cpu_ptr;
   uint64_t gpu_va;
   uint64_t alloc_size;
   bool is_wc;
};

struct kbase_virtio_gpu_cached_bo {
   uint32_t host_bo_id;
   uint32_t flags;
   uint32_t mem_group;
   uint64_t gpu_va;
   uint64_t alloc_size;
};

struct kbase_virtio_dev {
   struct vdrm_device *vdrm;
   int drm_fd;

   uint32_t caps;
   uint16_t uapi_major;
   uint16_t uapi_minor;
   uint64_t arena_gpu_va;
   uint64_t arena_size;
   uint64_t vram_size;
   uint32_t gpu_mem_group;

   /* CSF global interface info */
   uint32_t csf_version;
   uint32_t csf_features;
   uint32_t csf_group_count;
   uint32_t csf_streams_per_group;
   uint32_t csf_stream_features;
   uint32_t csf_instr_features;

   uint8_t *gpuprops_blob;
   size_t gpuprops_size;

   uint32_t next_blob_id;

   /* Active queue seqno GPU VAs & ring headroom for pipelined async submit */
   uint64_t queue_seqno_va[VKBASE_SHMEM_MAX_QUEUES];
   uint64_t queue_generation[VKBASE_SHMEM_MAX_QUEUES];
   uint32_t queue_ring_size[VKBASE_SHMEM_MAX_QUEUES];
   uint64_t queue_last_seqno[VKBASE_SHMEM_MAX_QUEUES];
   uint32_t queue_unacked_bytes[VKBASE_SHMEM_MAX_QUEUES];

   /* 14-bucket Guest BO Cache (Host-Visible Arena + GPU-Only) */
   mtx_t cache_lock;
   bool cache_lock_init;
   uint64_t hv_cache_bytes;
   uint32_t hv_cache_cnt[KBASE_VIRTIO_BO_CACHE_BUCKETS];
   struct kbase_virtio_hv_cached_bo
      hv_cache[KBASE_VIRTIO_BO_CACHE_BUCKETS][KBASE_VIRTIO_BO_CACHE_MAX_PER];

   uint64_t gpu_cache_bytes;
   uint32_t gpu_cache_cnt[KBASE_VIRTIO_BO_CACHE_BUCKETS];
   struct kbase_virtio_gpu_cached_bo
      gpu_cache[KBASE_VIRTIO_BO_CACHE_BUCKETS][KBASE_VIRTIO_BO_CACHE_MAX_PER];
};

struct kbase_virtio_dev *kbase_virtio_connect(int fd);
int kbase_virtio_context_status(struct kbase_virtio_dev *vdev);
void kbase_virtio_disconnect(struct kbase_virtio_dev *vdev);

int kbase_virtio_get_timeinfo(struct kbase_virtio_dev *vdev,
                              uint32_t request_flags,
                              uint64_t *sec, uint32_t *nsec,
                              uint64_t *timestamp, uint64_t *cycle_counter);

int kbase_virtio_alloc_host_visible(struct kbase_virtio_dev *vdev,
                                    uint64_t size,
                                    bool cacheable,
                                    bool want_wc,
                                    uint32_t *out_gem_handle,
                                    uint32_t *out_res_id,
                                    void **out_cpu_ptr,
                                    uint64_t *out_gpu_va);

int kbase_virtio_alloc_dma_heap_shared(struct kbase_virtio_dev *vdev,
                                       uint64_t size,
                                       uint32_t *out_gem_handle,
                                       uint32_t *out_res_id,
                                       uint32_t *out_host_bo_id,
                                       uint64_t *out_gpu_va);

void kbase_virtio_free_dma_heap_shared(struct kbase_virtio_dev *vdev,
                                       uint32_t gem_handle,
                                       uint32_t host_bo_id);

int kbase_virtio_export_dmabuf(struct kbase_virtio_dev *vdev,
                               uint32_t gem_handle);

int kbase_virtio_map_dmabuf(struct kbase_virtio_dev *vdev,
                            int fd,
                            uint32_t handle,
                            uint32_t *out_res_id,
                            void **out_cpu_ptr,
                            uint64_t *out_gpu_va,
                            uint64_t *out_size);

int kbase_virtio_alloc_gpu_only(struct kbase_virtio_dev *vdev,
                                uint64_t size,
                                uint32_t flags,
                                uint32_t mem_group,
                                uint32_t *out_host_bo_id,
                                uint64_t *out_gpu_va);

void kbase_virtio_free_host_visible(struct kbase_virtio_dev *vdev,
                                    uint32_t gem_handle,
                                    uint32_t res_id,
                                    void *cpu_ptr,
                                    uint64_t gpu_va,
                                    uint64_t size,
                                    bool cacheable,
                                    bool is_wc);

void kbase_virtio_free_gpu_only(struct kbase_virtio_dev *vdev,
                                uint32_t host_bo_id,
                                uint64_t gpu_va,
                                uint64_t size,
                                uint32_t flags,
                                uint32_t mem_group);

void kbase_virtio_sync_cpu_range(struct kbase_virtio_dev *vdev,
                                 const void *cpu_ptr,
                                 uint64_t offset,
                                 uint64_t size,
                                 bool to_device);

int kbase_virtio_event_io(struct kbase_virtio_dev *vdev, uint32_t id,
                          uint64_t offset, void *data, uint64_t size, bool write);

int kbase_virtio_bo_write(struct kbase_virtio_dev *vdev,
                          uint32_t host_bo_id,
                          uint64_t offset,
                          const void *data,
                          uint64_t size);

int kbase_virtio_bo_alias_create(struct kbase_virtio_dev *vdev,
                                 uint64_t stride_size,
                                 uint32_t count,
                                 uint32_t mem_group,
                                 uint32_t *out_host_bo_id,
                                 uint64_t *out_gpu_va);

void kbase_virtio_bo_free_id(struct kbase_virtio_dev *vdev,
                             uint32_t host_bo_id);

int kbase_virtio_heap_create(struct kbase_virtio_dev *vdev,
                             uint32_t chunk_size,
                             uint32_t initial_chunks,
                             uint32_t max_chunks,
                             uint16_t target_in_flight,
                             uint8_t group_id,
                             bool with_buf_desc,
                             uint64_t buf_desc_va,
                             uint32_t *out_heap_id,
                             uint64_t *out_gpu_heap_va,
                             uint64_t *out_first_chunk_va);

int kbase_virtio_heap_destroy(struct kbase_virtio_dev *vdev,
                              uint32_t heap_id);

int kbase_virtio_csg_create(struct kbase_virtio_dev *vdev,
                            uint64_t tiler_mask,
                            uint64_t fragment_mask,
                            uint64_t compute_mask,
                            uint8_t cs_min,
                            uint8_t priority,
                            uint8_t tiler_max,
                            uint8_t fragment_max,
                            uint8_t compute_max,
                            uint8_t csi_handlers,
                            uint64_t dvs_buf,
                            uint32_t *out_csg_id,
                            uint32_t *out_group_uid);

int kbase_virtio_csg_destroy(struct kbase_virtio_dev *vdev,
                             uint32_t csg_id);

int kbase_virtio_queue_create(struct kbase_virtio_dev *vdev,
                              uint32_t csg_id,
                              uint32_t csi_index,
                              uint32_t ring_size,
                              uint8_t priority,
                              uint32_t *out_queue_id,
                              uint64_t *out_ring_gpu_va,
                              uint64_t *out_seqno_gpu_va);

int kbase_virtio_queue_destroy(struct kbase_virtio_dev *vdev,
                               uint32_t queue_id);

int kbase_virtio_csf_submit(struct kbase_virtio_dev *vdev,
                            const struct vkbase_csf_submit_entry *entries,
                            uint32_t nr_entries,
                            const void *const *commands,
                            size_t payload_size,
                            bool needs_out_fence,
                            int *out_fence_fd);

int kbase_virtio_queue_wait(struct kbase_virtio_dev *vdev,
                            uint32_t queue_id,
                            uint64_t target_seqno,
                            uint64_t timeout_ns,
                            uint64_t *out_current_seqno, mtx_t *lock);

int kbase_virtio_queue_status(struct kbase_virtio_dev *vdev,
                              uint32_t queue_id,
                              struct vkbase_ccmd_queue_status_rsp *out);

int kbase_virtio_event_signal(struct kbase_virtio_dev *vdev);

int kbase_virtio_export_sync_file(struct kbase_virtio_dev *vdev,
                                  const uint64_t *seqno_vas,
                                  const uint64_t *targets,
                                  uint32_t count,
                                  int *out_fence_fd);

int kbase_virtio_scanout_bind(struct kbase_virtio_dev *vdev,
                              uint32_t host_bo_id,
                              uint32_t res_id,
                              uint32_t width,
                              uint32_t height,
                              uint32_t stride,
                              uint32_t fourcc,
                              uint64_t modifier);

uint64_t kbase_virtio_queue_completed(struct kbase_virtio_dev *vdev, uint32_t queue_id);

#endif /* KBASE_VIRTIO_H_ */
