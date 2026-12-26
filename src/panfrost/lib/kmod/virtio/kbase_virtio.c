/*
 * virtio-kbase Guest vdrm client implementation for Mesa PanVK-kbase
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/virtgpu_drm.h"
#include "util/libsync.h"
#include "util/u_atomic.h"
#include "util/u_math.h"

#include "kbase_virtio.h"

static inline uint64_t
virtio_cntfrq(void)
{
#if defined(__aarch64__)
   uint64_t f;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
   return f;
#else
   return 0;
#endif
}

static inline uint64_t
virtio_cntvct(void)
{
#if defined(__aarch64__)
   uint64_t v;
   __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
   return v;
#else
   return 0;
#endif
}

static inline bool
virtio_seqno_before(uint32_t a, uint32_t b)
{
   return (int32_t)(a - b) < 0;
}

static int
virtio_create_signaled_sync_file(int drm_fd)
{
   if (drm_fd < 0)
      return -1;
   struct drm_syncobj_create create = {
      .flags = DRM_SYNCOBJ_CREATE_SIGNALED,
   };
   if (ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &create) != 0)
      return -1;
   struct drm_syncobj_handle exp = {
      .handle = create.handle,
      .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
      .fd = -1,
   };
   int ret = ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exp);
   struct drm_syncobj_destroy destroy = { .handle = create.handle };
   (void)ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
   if (ret != 0 || exp.fd < 0)
      return -1;
   return exp.fd;
}

static uint64_t
virtio_monotonic_ns(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0;
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline int
bo_cache_bucket(uint64_t size, uint64_t *out_alloc_size)
{
   uint64_t aligned = align64(size ? size : 4096ull, 4096ull);
   uint64_t max_bucket_sz = 4096ull << (KBASE_VIRTIO_BO_CACHE_BUCKETS - 1u);
   if (aligned > max_bucket_sz) {
      *out_alloc_size = aligned;
      return -1;
   }
   uint32_t b = 0;
   uint64_t bsz = 4096ull;
   while (bsz < aligned && b + 1u < KBASE_VIRTIO_BO_CACHE_BUCKETS) {
      bsz <<= 1;
      b++;
   }
   *out_alloc_size = bsz;
   return (int)b;
}

static void
send_bo_free_async(struct kbase_virtio_dev *vdev, uint32_t host_bo_id)
{
   if (!host_bo_id)
      return;
   struct vkbase_ccmd_bo_free_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_FREE, .len = sizeof(req) },
      .bo_id = host_bo_id,
   };
   if (vdrm_send_req(vdev->vdrm, &req.hdr, false))
      __atomic_store_n(&vdev->vdrm->transport_failed, true, __ATOMIC_RELEASE);
}

static int
check_status(struct vdrm_device *vdrm)
{
   if (!vdrm || __atomic_load_n(&vdrm->transport_failed, __ATOMIC_ACQUIRE)) {
      errno = EIO;
      return -1;
   }
   uint32_t st = vdrm->context_status
      ? __atomic_load_n(vdrm->context_status, __ATOMIC_ACQUIRE)
      : 0;
   if (st) {
      errno = (st <= 4095u) ? (int)st : EIO;
      return -1;
   }
   return 0;
}

int
kbase_virtio_context_status(struct kbase_virtio_dev *vdev)
{
   return check_status(vdev ? vdev->vdrm : NULL);
}

static int
send_barrier(struct vdrm_device *vdrm, struct vdrm_ccmd_req *req)
{
   if (check_status(vdrm))
      return -1;
   int ret = vdrm_send_req(vdrm, req, true);
   if (ret) {
      __atomic_store_n(&vdrm->transport_failed, true, __ATOMIC_RELEASE);
      errno = EIO;
      return -1;
   }
   return check_status(vdrm);
}

static int
send_sync_req(struct vdrm_device *vdrm, struct vdrm_ccmd_req *req,
              void *out_rsp, uint32_t rsp_size)
{
   if (check_status(vdrm))
      return -1;
   if (!vdrm->rsp_mem || rsp_size > vdrm->rsp_mem_len ||
       rsp_size < sizeof(struct vdrm_ccmd_rsp)) {
      errno = EPROTO;
      return -1;
   }
   simple_mtx_lock(&vdrm->rsp_lock);
   req->rsp_off = 0;
   struct vdrm_ccmd_rsp *rsp = (void *)vdrm->rsp_mem;
   rsp->len = rsp_size;
   int ret = send_barrier(vdrm, req);
   if (!ret) {
      uint32_t len = rsp->len;
      if (len > rsp_size ||
          (req->cmd == VKBASE_CCMD_GET_PROPS ?
             len < sizeof(struct vkbase_ccmd_get_props_rsp) : len != rsp_size)) {
         errno = EPROTO;
         ret = -1;
      } else {
         memcpy(out_rsp, rsp, len);
      }
   }
   simple_mtx_unlock(&vdrm->rsp_lock);
   return ret;
}

struct kbase_virtio_dev *
kbase_virtio_connect(int fd)
{
   struct vdrm_device *vdrm = vdrm_device_connect(fd, VIRTGPU_DRM_CONTEXT_KBASE);
   if (!vdrm)
      return NULL;

   struct kbase_virtio_dev *vdev = calloc(1, sizeof(*vdev));
   if (!vdev) {
      vdrm_device_close(vdrm);
      return NULL;
   }

   if (!vdrm->shmem || vdrm->shmem->rsp_mem_offset < sizeof(struct vkbase_shmem)) {
      vdrm_device_close(vdrm);
      free(vdev);
      errno = EPROTO;
      return NULL;
   }
   vdrm->context_status = &((struct vkbase_shmem *)vdrm->shmem)->context_status;
   vdev->vdrm = vdrm;
   vdev->drm_fd = fd;
   vdev->next_blob_id = 1;
   if (mtx_init(&vdev->cache_lock, mtx_plain) != thrd_success) {
      kbase_virtio_disconnect(vdev);
      errno = ENOMEM;
      return NULL;
   }
   vdev->cache_lock_init = true;

   enum { max_blob = 4096 };
   struct vkbase_ccmd_get_props_req req = {
      .hdr = {
         .cmd = VKBASE_CCMD_GET_PROPS,
         .len = sizeof(req),
      },
      .max_blob_size = max_blob,
      .guest_caps = VKBASE_REQUIRED_CAPS,
   };
   uint32_t rsp_sz = sizeof(struct vkbase_ccmd_get_props_rsp) + max_blob;
   _Alignas(8) uint8_t storage[sizeof(struct vkbase_ccmd_get_props_rsp) + max_blob];
   struct vkbase_ccmd_get_props_rsp *rsp = (void *)storage;
   if (send_sync_req(vdrm, &req.hdr, rsp, rsp_sz) < 0) {
      kbase_virtio_disconnect(vdev);
      return NULL;
   }

   if (rsp->ret < 0 || rsp->blob_size == 0 || rsp->blob_size > max_blob ||
       rsp->blob_size > rsp->hdr.len - sizeof(*rsp)) {
      fprintf(stderr, "kbase_virtio_connect: bad GET_PROPS rsp: ret=%d blob_size=%u shmem_seqno=%u rsp_off=%u\n",
              rsp->ret, rsp->blob_size,
              vdrm->shmem ? vdrm->shmem->seqno : 0,
              vdrm->shmem ? vdrm->shmem->rsp_mem_offset : 0);
      kbase_virtio_disconnect(vdev);
      return NULL;
   }

   vdev->gpuprops_blob = malloc(rsp->blob_size);
   if (!vdev->gpuprops_blob) {
      kbase_virtio_disconnect(vdev);
      return NULL;
   }
   memcpy(vdev->gpuprops_blob, rsp->blob, rsp->blob_size);
   vdev->gpuprops_size = rsp->blob_size;

   const unsigned required = VKBASE_REQUIRED_CAPS;
   if ((rsp->caps & required) != required || !rsp->arena_gpu_va ||
       !rsp->arena_size || rsp->arena_size > UINT64_MAX - rsp->arena_gpu_va) {
      kbase_virtio_disconnect(vdev);
      errno = EPROTO;
      return NULL;
   }
   vdev->caps = rsp->caps;
   vdev->uapi_major = rsp->uapi_major;
   vdev->uapi_minor = rsp->uapi_minor;
   vdev->arena_gpu_va = rsp->arena_gpu_va;
   vdev->arena_size = rsp->arena_size;
   vdev->vram_size = rsp->vram_size;
   vdev->gpu_mem_group = rsp->gpu_mem_group;

   vdev->csf_version = rsp->csf_version;
   vdev->csf_features = rsp->csf_features;
   vdev->csf_group_count = rsp->csf_group_count;
   vdev->csf_streams_per_group = rsp->csf_streams_per_group;
   vdev->csf_stream_features = rsp->csf_stream_features;
   vdev->csf_instr_features = rsp->csf_instr_features;

   return vdev;
}

void
kbase_virtio_disconnect(struct kbase_virtio_dev *vdev)
{
   if (!vdev)
      return;
   if (vdev->cache_lock_init) {
      mtx_lock(&vdev->cache_lock);
      for (uint32_t b = 0; b < KBASE_VIRTIO_BO_CACHE_BUCKETS; b++) {
         for (uint32_t i = 0; i < vdev->hv_cache_cnt[b]; i++) {
            struct kbase_virtio_hv_cached_bo *e = &vdev->hv_cache[b][i];
            if (e->cpu_ptr && e->cpu_ptr != MAP_FAILED)
               munmap(e->cpu_ptr, e->alloc_size);
            if (e->gem_handle && vdev->vdrm)
               vdrm_bo_close(vdev->vdrm, e->gem_handle);
         }
         vdev->hv_cache_cnt[b] = 0;
         for (uint32_t i = 0; i < vdev->gpu_cache_cnt[b]; i++) {
            if (vdev->vdrm)
               send_bo_free_async(vdev, vdev->gpu_cache[b][i].host_bo_id);
         }
         vdev->gpu_cache_cnt[b] = 0;
      }
      vdev->hv_cache_bytes = 0;
      vdev->gpu_cache_bytes = 0;
      mtx_unlock(&vdev->cache_lock);
      mtx_destroy(&vdev->cache_lock);
      vdev->cache_lock_init = false;
   }
   free(vdev->gpuprops_blob);
   if (vdev->vdrm)
      vdrm_device_close(vdev->vdrm);
   free(vdev);
}

int
kbase_virtio_get_timeinfo(struct kbase_virtio_dev *vdev,
                          uint32_t request_flags,
                          uint64_t *sec, uint32_t *nsec,
                          uint64_t *timestamp, uint64_t *cycle_counter)
{
   struct vkbase_ccmd_get_timeinfo_req req = {
      .hdr = { .cmd = VKBASE_CCMD_GET_TIMEINFO, .len = sizeof(req) },
      .request_flags = request_flags,
   };
   struct vkbase_ccmd_get_timeinfo_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_get_timeinfo_rsp)) < 0)
      return -1;

   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   if (sec) *sec = rsp->sec;
   if (nsec) *nsec = rsp->nsec;
   if (timestamp) *timestamp = rsp->timestamp;
   if (cycle_counter) *cycle_counter = rsp->cycle_counter;
   return 0;
}

static void
purge_hv_cache_locked(struct kbase_virtio_dev *vdev)
{
   for (uint32_t b = 0; b < KBASE_VIRTIO_BO_CACHE_BUCKETS; b++) {
      for (uint32_t i = 0; i < vdev->hv_cache_cnt[b]; i++) {
         struct kbase_virtio_hv_cached_bo *e = &vdev->hv_cache[b][i];
         if (e->cpu_ptr && e->cpu_ptr != MAP_FAILED)
            munmap(e->cpu_ptr, e->alloc_size);
         if (e->gem_handle && vdev->vdrm)
            vdrm_bo_close(vdev->vdrm, e->gem_handle);
      }
      vdev->hv_cache_cnt[b] = 0;
   }
   vdev->hv_cache_bytes = 0;
}

int
kbase_virtio_alloc_host_visible(struct kbase_virtio_dev *vdev,
                                uint64_t size,
                                bool cacheable,
                                bool want_wc,
                                uint32_t *out_gem_handle,
                                uint32_t *out_res_id,
                                void **out_cpu_ptr,
                                uint64_t *out_gpu_va)
{
   uint64_t alloc_size = size;
   int bucket = (cacheable && size <= KBASE_VIRTIO_HV_CACHE_MAX_BO)
                   ? bo_cache_bucket(size, &alloc_size)
                   : -1;
   if (bucket < 0)
      alloc_size = align64(size ? size : 4096ull, 4096ull);

   if (bucket >= 0 && vdev->cache_lock_init) {
      mtx_lock(&vdev->cache_lock);
      uint32_t cnt = vdev->hv_cache_cnt[bucket];
      for (uint32_t i = cnt; i > 0; i--) {
         struct kbase_virtio_hv_cached_bo *e = &vdev->hv_cache[bucket][i - 1];
         if (e->is_wc == want_wc) {
            struct kbase_virtio_hv_cached_bo hit = *e;
            if (i - 1 != cnt - 1)
               *e = vdev->hv_cache[bucket][cnt - 1];
            vdev->hv_cache_cnt[bucket] = cnt - 1;
            vdev->hv_cache_bytes -= hit.alloc_size;
            mtx_unlock(&vdev->cache_lock);
            *out_gem_handle = hit.gem_handle;
            *out_res_id = hit.res_id;
            *out_cpu_ptr = hit.cpu_ptr;
            *out_gpu_va = hit.gpu_va;
            return 0;
         }
      }
      mtx_unlock(&vdev->cache_lock);
   }

   uint32_t handle = 0;
   void *cpu = MAP_FAILED;
   for (int attempt = 0; attempt < 2; attempt++) {
      uint64_t blob_id = (uint64_t)p_atomic_inc_return(&vdev->next_blob_id);
      if (want_wc)
         blob_id |= VKBASE_BLOB_ID_CACHE_WC;
      struct vdrm_ccmd_req nop_req = {
         .cmd = VKBASE_CCMD_NOP,
         .len = sizeof(nop_req),
      };
      handle = vdrm_bo_create(vdev->vdrm, alloc_size,
                              VIRTGPU_BLOB_FLAG_USE_MAPPABLE,
                              blob_id, 0, &nop_req);
      if (handle) {
         cpu = vdrm_bo_map(vdev->vdrm, handle, alloc_size, NULL);
         if (cpu && cpu != MAP_FAILED)
            break;
         vdrm_bo_close(vdev->vdrm, handle);
         handle = 0;
      }
      /* Reclaim any cached Arena BOs held by this process and retry once. */
      if (attempt == 0 && vdev->cache_lock_init) {
         bool had_cached = false;
         mtx_lock(&vdev->cache_lock);
         if (vdev->hv_cache_bytes > 0) {
            purge_hv_cache_locked(vdev);
            had_cached = true;
         }
         mtx_unlock(&vdev->cache_lock);
         if (had_cached)
            continue;
      }
      errno = ENOMEM;
      return -1;
   }

   uint32_t res_id = vdrm_handle_to_res_id(vdev->vdrm, handle);
   struct vkbase_ccmd_res_get_gpu_va_req req = {
      .hdr = { .cmd = VKBASE_CCMD_RES_GET_GPU_VA, .len = sizeof(req) },
      .res_id = res_id,
   };
   struct vkbase_ccmd_res_get_gpu_va_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_res_get_gpu_va_rsp)) < 0) {
      munmap(cpu, alloc_size);
      vdrm_bo_close(vdev->vdrm, handle);
      return -1;
   }

   if (rsp->ret < 0 || !rsp->gpu_va ||
       rsp->arena_offset > vdev->arena_size ||
       rsp->size > vdev->arena_size - rsp->arena_offset ||
       rsp->size < alloc_size || rsp->gpu_va != vdev->arena_gpu_va + rsp->arena_offset) {
      int err = rsp->ret < 0 ? -rsp->ret : EFAULT;
      munmap(cpu, alloc_size);
      vdrm_bo_close(vdev->vdrm, handle);
      errno = err;
      return -1;
   }

   *out_gem_handle = handle;
   *out_res_id = res_id;
   *out_cpu_ptr = cpu;
   *out_gpu_va = rsp->gpu_va;
   return 0;
}

int
kbase_virtio_alloc_dma_heap_shared(struct kbase_virtio_dev *vdev,
                                   uint64_t size,
                                   uint32_t *out_gem_handle,
                                   uint32_t *out_res_id,
                                   uint32_t *out_host_bo_id,
                                   uint64_t *out_gpu_va)
{
   uint64_t alloc_size = align64(size ? size : 4096ull, 4096ull);

   struct vkbase_ccmd_bo_alloc_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_ALLOC, .len = sizeof(req) },
      .size = alloc_size,
      .flags = VKBASE_BO_FLAG_SCANOUT_DMAHEAP,
      .mem_group = 0,
   };
   struct vkbase_ccmd_bo_alloc_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_bo_alloc_rsp)) < 0)
      return -1;
   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   if (!rsp->bo_id || !rsp->gpu_va || rsp->size < alloc_size ||
       rsp->size > UINT64_MAX - rsp->gpu_va) {
      if (rsp->bo_id)
         send_bo_free_async(vdev, rsp->bo_id);
      errno = EPROTO;
      return -1;
   }

   /* Create a non-mappable shareable virtio-gpu blob carrying host_bo_id in
    * blob_id (uses 0 bytes of the Host-Visible Arena BAR). */
   uint64_t blob_id = VKBASE_BLOB_ID_DMA_HEAP | (uint64_t)rsp->bo_id;
   struct vdrm_ccmd_req nop_req = {
      .cmd = VKBASE_CCMD_NOP,
      .len = sizeof(nop_req),
   };
   uint32_t handle = vdrm_bo_create(vdev->vdrm, alloc_size,
                                    VIRTGPU_BLOB_FLAG_USE_SHAREABLE,
                                    blob_id, 0, &nop_req);
   if (!handle) {
      send_bo_free_async(vdev, rsp->bo_id);
      errno = ENOMEM;
      return -1;
   }

   uint32_t res_id = vdrm_handle_to_res_id(vdev->vdrm, handle);
   if (!res_id) {
      vdrm_bo_close(vdev->vdrm, handle);
      send_bo_free_async(vdev, rsp->bo_id);
      errno = EINVAL;
      return -1;
   }

   *out_gem_handle = handle;
   *out_res_id = res_id;
   *out_host_bo_id = rsp->bo_id;
   *out_gpu_va = rsp->gpu_va;
   return 0;
}

void
kbase_virtio_free_dma_heap_shared(struct kbase_virtio_dev *vdev,
                                  uint32_t gem_handle,
                                  uint32_t host_bo_id)
{
   if (gem_handle && vdev && vdev->vdrm)
      vdrm_bo_close(vdev->vdrm, gem_handle);
   if (host_bo_id && vdev && vdev->vdrm)
      send_bo_free_async(vdev, host_bo_id);
}

int
kbase_virtio_export_dmabuf(struct kbase_virtio_dev *vdev,
                           uint32_t gem_handle)
{
   if (!vdev || !vdev->vdrm || !gem_handle) {
      errno = EINVAL;
      return -1;
   }
   int fd = vdrm_bo_export_dmabuf(vdev->vdrm, gem_handle);
   if (fd < 0 && !errno)
      errno = ENOTSUP;
   return fd;
}

int
kbase_virtio_map_dmabuf(struct kbase_virtio_dev *vdev,
                        int fd,
                        uint32_t handle,
                        uint32_t *out_res_id,
                        void **out_cpu_ptr,
                        uint64_t *out_gpu_va,
                        uint64_t *out_size)
{
   if (!vdev || !vdev->vdrm || !handle || fd < 0) {
      errno = EINVAL;
      return -1;
   }
   off_t len = lseek(fd, 0, SEEK_END);
   if (len <= 0) {
      errno = EINVAL;
      return -1;
   }
   uint64_t size = (uint64_t)len;

   uint32_t res_id = vdrm_handle_to_res_id(vdev->vdrm, handle);
   if (!res_id) {
      errno = EINVAL;
      return -1;
   }

   struct vkbase_ccmd_res_get_gpu_va_req req = {
      .hdr = { .cmd = VKBASE_CCMD_RES_GET_GPU_VA, .len = sizeof(req) },
      .res_id = res_id,
   };
   struct vkbase_ccmd_res_get_gpu_va_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_res_get_gpu_va_rsp)) < 0) {
      return -1;
   }

   if (rsp->ret < 0 || !rsp->gpu_va || rsp->size < size) {
      errno = rsp->ret < 0 ? -rsp->ret : EFAULT;
      return -1;
   }

   if (rsp->arena_offset == UINT64_MAX) {
      /* Host dma_heap zero-copy resource: GPU-accessible via UMM import,
       * no Arena CPU mapping required. */
      *out_res_id = res_id;
      *out_cpu_ptr = NULL;
      *out_gpu_va = rsp->gpu_va;
      *out_size = size;
      return 0;
   }

   if (rsp->arena_offset > vdev->arena_size ||
       rsp->size > vdev->arena_size - rsp->arena_offset ||
       rsp->gpu_va != vdev->arena_gpu_va + rsp->arena_offset) {
      errno = EFAULT;
      return -1;
   }

   void *cpu = vdrm_bo_map(vdev->vdrm, handle, size, NULL);
   if (!cpu || cpu == MAP_FAILED) {
      errno = ENOMEM;
      return -1;
   }

   *out_res_id = res_id;
   *out_cpu_ptr = cpu;
   *out_gpu_va = rsp->gpu_va;
   *out_size = size;
   return 0;
}

int
kbase_virtio_alloc_gpu_only(struct kbase_virtio_dev *vdev,
                            uint64_t size,
                            uint32_t flags,
                            uint32_t mem_group,
                            uint32_t *out_host_bo_id,
                            uint64_t *out_gpu_va)
{
   uint64_t alloc_size = 0;
   int bucket = bo_cache_bucket(size, &alloc_size);

   if (bucket >= 0 && !(flags & (VKBASE_BO_FLAG_GPU_EXEC | VKBASE_BO_FLAG_CSF_EVENT)) &&
       vdev->cache_lock_init) {
      mtx_lock(&vdev->cache_lock);
      uint32_t cnt = vdev->gpu_cache_cnt[bucket];
      for (uint32_t i = cnt; i > 0; i--) {
         struct kbase_virtio_gpu_cached_bo *e = &vdev->gpu_cache[bucket][i - 1];
         if (e->flags == flags && e->mem_group == mem_group) {
            uint32_t bid = e->host_bo_id;
            uint64_t gva = e->gpu_va;
            uint64_t asz = e->alloc_size;
            if (i - 1 != cnt - 1)
               *e = vdev->gpu_cache[bucket][cnt - 1];
            vdev->gpu_cache_cnt[bucket] = cnt - 1;
            vdev->gpu_cache_bytes -= asz;
            mtx_unlock(&vdev->cache_lock);
            *out_host_bo_id = bid;
            *out_gpu_va = gva;
            return 0;
         }
      }
      mtx_unlock(&vdev->cache_lock);
   }

   struct vkbase_ccmd_bo_alloc_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_ALLOC, .len = sizeof(req) },
      .size = (flags & VKBASE_BO_FLAG_GPU_EXEC) ? size : alloc_size,
      .flags = flags,
      .mem_group = mem_group,
   };
   struct vkbase_ccmd_bo_alloc_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_bo_alloc_rsp)) < 0)
      return -1;

   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   if (!rsp->bo_id || !rsp->gpu_va || rsp->size < req.size ||
       rsp->size > UINT64_MAX - rsp->gpu_va) {
      errno = EPROTO;
      return -1;
   }
   *out_host_bo_id = rsp->bo_id;
   *out_gpu_va = rsp->gpu_va;
   return 0;
}

void
kbase_virtio_free_host_visible(struct kbase_virtio_dev *vdev,
                               uint32_t gem_handle,
                               uint32_t res_id,
                               void *cpu_ptr,
                               uint64_t gpu_va,
                               uint64_t size,
                               bool cacheable,
                               bool is_wc)
{
   uint64_t alloc_size = size;
   int bucket = (cacheable && size <= KBASE_VIRTIO_HV_CACHE_MAX_BO)
                   ? bo_cache_bucket(size, &alloc_size)
                   : -1;
   if (bucket < 0)
      alloc_size = align64(size ? size : 4096ull, 4096ull);

   if (bucket >= 0 && gem_handle && res_id && cpu_ptr &&
       cpu_ptr != MAP_FAILED && gpu_va && vdev->cache_lock_init) {
      /* Scrub dirty CPU cache lines for cached mappings before recycling into
       * Guest BO cache so stale evictions cannot corrupt GPU-written uses. */
      if (!is_wc)
         kbase_virtio_sync_cpu_range(vdev, cpu_ptr, 0, alloc_size, false);
      mtx_lock(&vdev->cache_lock);
      if (vdev->hv_cache_cnt[bucket] < KBASE_VIRTIO_BO_CACHE_MAX_PER &&
          vdev->hv_cache_bytes + alloc_size <= KBASE_VIRTIO_HV_CACHE_MAX_BYTES) {
         uint32_t idx = vdev->hv_cache_cnt[bucket]++;
         vdev->hv_cache[bucket][idx] = (struct kbase_virtio_hv_cached_bo){
            .gem_handle = gem_handle,
            .res_id = res_id,
            .cpu_ptr = cpu_ptr,
            .gpu_va = gpu_va,
            .alloc_size = alloc_size,
            .is_wc = is_wc,
         };
         vdev->hv_cache_bytes += alloc_size;
         mtx_unlock(&vdev->cache_lock);
         return;
      }
      mtx_unlock(&vdev->cache_lock);
   }

   if (cpu_ptr && cpu_ptr != MAP_FAILED)
      munmap(cpu_ptr, alloc_size);
   if (gem_handle)
      vdrm_bo_close(vdev->vdrm, gem_handle);
}

void
kbase_virtio_free_gpu_only(struct kbase_virtio_dev *vdev,
                           uint32_t host_bo_id,
                           uint64_t gpu_va,
                           uint64_t size,
                           uint32_t flags,
                           uint32_t mem_group)
{
   if (!host_bo_id)
      return;

   uint64_t alloc_size = 0;
   int bucket = bo_cache_bucket(size, &alloc_size);

   if (bucket >= 0 && !(flags & (VKBASE_BO_FLAG_GPU_EXEC | VKBASE_BO_FLAG_CSF_EVENT)) &&
       gpu_va && vdev->cache_lock_init) {
      mtx_lock(&vdev->cache_lock);
      if (vdev->gpu_cache_cnt[bucket] < KBASE_VIRTIO_BO_CACHE_MAX_PER &&
          vdev->gpu_cache_bytes + alloc_size <= KBASE_VIRTIO_GPU_CACHE_MAX_BYTES) {
         uint32_t idx = vdev->gpu_cache_cnt[bucket]++;
         vdev->gpu_cache[bucket][idx] = (struct kbase_virtio_gpu_cached_bo){
            .host_bo_id = host_bo_id,
            .flags = flags,
            .mem_group = mem_group,
            .gpu_va = gpu_va,
            .alloc_size = alloc_size,
         };
         vdev->gpu_cache_bytes += alloc_size;
         mtx_unlock(&vdev->cache_lock);
         return;
      }
      mtx_unlock(&vdev->cache_lock);
   }

   send_bo_free_async(vdev, host_bo_id);
}

static int
transfer_failed(struct kbase_virtio_dev *vdev, int err)
{
   __atomic_store_n(&vdev->vdrm->transport_failed, true, __ATOMIC_RELEASE);
   errno = err;
   return -1;
}

int
kbase_virtio_event_io(struct kbase_virtio_dev *vdev, uint32_t id,
                      uint64_t offset, void *data, uint64_t size, bool write)
{
   if (kbase_virtio_context_status(vdev))
      return -1;
   if (!id || !data || !size || ((size | offset) & 7) || size > UINT64_MAX - offset)
      return transfer_failed(vdev, EINVAL);
   for (uint64_t done = 0; done < size;) {
      struct vkbase_ccmd_event_io_req req = {
         .hdr = { .cmd = VKBASE_CCMD_EVENT_IO, .len = sizeof(req) },
         .bo_id = id, .write = write, .offset = offset + done,
         .size = MIN2(size - done, sizeof(req.words)),
      };
      struct vkbase_ccmd_event_io_rsp rsp;
      if (write)
         memcpy(req.words, (uint8_t *)data + done, req.size);
      if (send_sync_req(vdev->vdrm, &req.hdr, &rsp, sizeof(rsp)) || rsp.ret)
         return transfer_failed(vdev, EIO);
      if (!write)
         memcpy((uint8_t *)data + done, rsp.words, req.size);
      done += req.size;
   }
   return 0;
}

int
kbase_virtio_bo_write(struct kbase_virtio_dev *vdev,
                      uint32_t host_bo_id,
                      uint64_t offset,
                      const void *data,
                      uint64_t size)
{
   if (kbase_virtio_context_status(vdev))
      return -1;
   if (!host_bo_id || !data || !size || size > UINT64_MAX - offset)
      return transfer_failed(vdev, EINVAL);

   const uint8_t *src = (const uint8_t *)data;
   const uint32_t max_chunk = 16000u; /* Fits comfortably in vdrm 16KB reqbuf */
   uint8_t *buf = malloc(sizeof(struct vkbase_ccmd_bo_write_req) + max_chunk);
   if (!buf)
      return transfer_failed(vdev, ENOMEM);

   uint64_t done = 0;
   while (done < size) {
      uint32_t chunk = (size - done > max_chunk) ? max_chunk : (uint32_t)(size - done);
      uint32_t req_len = align(sizeof(struct vkbase_ccmd_bo_write_req) + chunk, 8);
      struct vkbase_ccmd_bo_write_req *req = (struct vkbase_ccmd_bo_write_req *)buf;
      memset(req, 0, sizeof(*req));
      memset(buf + sizeof(*req) + chunk, 0, req_len - sizeof(*req) - chunk);
      req->hdr.cmd = VKBASE_CCMD_BO_WRITE;
      req->hdr.len = req_len;
      req->bo_id = host_bo_id;
      req->data_size = chunk;
      req->offset = offset + done;
      memcpy(req->data, src + done, chunk);

      /* Fire-and-forget async ccmd batching; flushed before next CSF submit. */
      int ret = vdrm_send_req(vdev->vdrm, &req->hdr, false);
      if (ret) {
         free(buf);
         return transfer_failed(vdev, EIO);
      }
      done += chunk;
   }

   free(buf);
   return 0;
}

int
kbase_virtio_bo_alias_create(struct kbase_virtio_dev *vdev,
                             uint64_t stride_size,
                             uint32_t count,
                             uint32_t mem_group,
                             uint32_t *out_host_bo_id,
                             uint64_t *out_gpu_va)
{
   struct vkbase_ccmd_bo_alias_create_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_ALIAS_CREATE, .len = sizeof(req) },
      .stride_size = stride_size,
      .count = count,
      .mem_group = mem_group,
   };
   struct vkbase_ccmd_bo_alias_create_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_bo_alias_create_rsp)) < 0)
      return -1;

   if (rsp->ret < 0 || !rsp->gpu_va) {
      errno = rsp->ret < 0 ? -rsp->ret : EFAULT;
      return -1;
   }
   *out_host_bo_id = rsp->bo_id;
   *out_gpu_va = rsp->gpu_va;
   return 0;
}

void
kbase_virtio_bo_free_id(struct kbase_virtio_dev *vdev, uint32_t host_bo_id)
{
   if (vdev && host_bo_id)
      send_bo_free_async(vdev, host_bo_id);
}

void
kbase_virtio_sync_cpu_range(struct kbase_virtio_dev *vdev,
                            const void *cpu_ptr,
                            uint64_t offset,
                            uint64_t size,
                            bool to_device)
{
   if (!cpu_ptr || !size)
      return;
   /* Hardware-coherent ACE-Lite Arena skips explicit cache maintenance */
   if (vdev->caps & VKBASE_CAP_ARENA_IO_COHERENT)
      return;

#if defined(__aarch64__)
   uint64_t ctr = 0;
   __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
   uintptr_t line = (uintptr_t)4u << ((ctr >> 16) & 0xfu);
   if (line < 16)
      line = 64;
   uintptr_t start = ((uintptr_t)cpu_ptr + offset) & ~(line - 1);
   uintptr_t end = (uintptr_t)cpu_ptr + offset + size;
   if (to_device) {
      for (uintptr_t p = start; p < end; p += line)
         __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
   } else {
      for (uintptr_t p = start; p < end; p += line)
         __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
   }
   __asm__ volatile("dsb sy" ::: "memory");
#else
   (void)offset;
   (void)to_device;
#endif
}

int
kbase_virtio_heap_create(struct kbase_virtio_dev *vdev,
                         uint32_t chunk_size,
                         uint32_t initial_chunks,
                         uint32_t max_chunks,
                         uint16_t target_in_flight,
                         uint8_t group_id,
                         bool with_buf_desc,
                         uint64_t buf_desc_va,
                         uint32_t *out_heap_id,
                         uint64_t *out_gpu_heap_va,
                         uint64_t *out_first_chunk_va)
{
   struct vkbase_ccmd_heap_create_req req = {
      .hdr = { .cmd = VKBASE_CCMD_HEAP_CREATE, .len = sizeof(req) },
      .chunk_size = chunk_size,
      .initial_chunks = initial_chunks,
      .max_chunks = max_chunks,
      .target_in_flight = target_in_flight,
      .group_id = group_id,
      .flags = with_buf_desc ? 1u : 0u,
      .buf_desc_va = buf_desc_va,
   };
   struct vkbase_ccmd_heap_create_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_heap_create_rsp)) < 0)
      return -1;

   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   *out_heap_id = rsp->heap_id;
   *out_gpu_heap_va = rsp->gpu_heap_va;
   *out_first_chunk_va = rsp->first_chunk_va;
   return 0;
}

int
kbase_virtio_heap_destroy(struct kbase_virtio_dev *vdev, uint32_t heap_id)
{
   struct vkbase_ccmd_heap_destroy_req req = {
      .hdr = { .cmd = VKBASE_CCMD_HEAP_DESTROY, .len = sizeof(req) },
      .heap_id = heap_id,
   };
   return send_barrier(vdev->vdrm, &req.hdr);
}

int
kbase_virtio_csg_create(struct kbase_virtio_dev *vdev,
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
                        uint32_t *out_group_uid)
{
   struct vkbase_ccmd_csg_create_req req = {
      .hdr = { .cmd = VKBASE_CCMD_CSG_CREATE, .len = sizeof(req) },
      .tiler_mask = tiler_mask,
      .fragment_mask = fragment_mask,
      .compute_mask = compute_mask,
      .dvs_buf = dvs_buf,
      .cs_min = cs_min,
      .priority = priority,
      .tiler_max = tiler_max,
      .fragment_max = fragment_max,
      .compute_max = compute_max,
      .csi_handlers = csi_handlers,
   };
   struct vkbase_ccmd_csg_create_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_csg_create_rsp)) < 0)
      return -1;

   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   *out_csg_id = rsp->csg_id;
   if (out_group_uid)
      *out_group_uid = rsp->group_uid;
   return 0;
}

int
kbase_virtio_csg_destroy(struct kbase_virtio_dev *vdev, uint32_t csg_id)
{
   struct vkbase_ccmd_csg_destroy_req req = {
      .hdr = { .cmd = VKBASE_CCMD_CSG_DESTROY, .len = sizeof(req) },
      .csg_id = csg_id,
   };
   return send_barrier(vdev->vdrm, &req.hdr);
}

int
kbase_virtio_queue_create(struct kbase_virtio_dev *vdev,
                          uint32_t csg_id,
                          uint32_t csi_index,
                          uint32_t ring_size,
                          uint8_t priority,
                          uint32_t *out_queue_id,
                          uint64_t *out_ring_gpu_va,
                          uint64_t *out_seqno_gpu_va)
{
   struct vkbase_ccmd_queue_create_req req = {
      .hdr = { .cmd = VKBASE_CCMD_QUEUE_CREATE, .len = sizeof(req) },
      .csg_id = csg_id,
      .csi_index = csi_index,
      .ring_size = ring_size,
      .priority = priority,
   };
   struct vkbase_ccmd_queue_create_rsp storage, *rsp = &storage;
   if (send_sync_req(vdev->vdrm, &req.hdr, rsp,
                     sizeof(struct vkbase_ccmd_queue_create_rsp)) < 0)
      return -1;

   if (rsp->ret < 0) {
      errno = -rsp->ret;
      return -1;
   }
   if (!rsp->queue_id || rsp->queue_id > VKBASE_SHMEM_MAX_QUEUES ||
       !rsp->ring_gpu_va || !rsp->seqno_gpu_va || (rsp->seqno_gpu_va & 15)) {
      errno = EPROTO;
      return -1;
   }
   *out_queue_id = rsp->queue_id;
   *out_ring_gpu_va = rsp->ring_gpu_va;
   *out_seqno_gpu_va = rsp->seqno_gpu_va;
   if (rsp->queue_id > 0 && rsp->queue_id <= VKBASE_SHMEM_MAX_QUEUES) {
      if (vdev->cache_lock_init)
         mtx_lock(&vdev->cache_lock);
      vdev->queue_seqno_va[rsp->queue_id - 1] = rsp->seqno_gpu_va;
      vdev->queue_ring_size[rsp->queue_id - 1] = ring_size;
      vdev->queue_last_seqno[rsp->queue_id - 1] = 0;
      vdev->queue_unacked_bytes[rsp->queue_id - 1] = 0;
      if (vdev->cache_lock_init)
         mtx_unlock(&vdev->cache_lock);
   }
   return 0;
}

int
kbase_virtio_queue_destroy(struct kbase_virtio_dev *vdev, uint32_t queue_id)
{
   if (queue_id > 0 && queue_id <= VKBASE_SHMEM_MAX_QUEUES) {
      if (vdev->cache_lock_init)
         mtx_lock(&vdev->cache_lock);
      vdev->queue_seqno_va[queue_id - 1] = 0;
      vdev->queue_ring_size[queue_id - 1] = 0;
      vdev->queue_last_seqno[queue_id - 1] = 0;
      vdev->queue_unacked_bytes[queue_id - 1] = 0;
      __atomic_add_fetch(&vdev->queue_generation[queue_id - 1], 1, __ATOMIC_RELEASE);
      if (vdev->cache_lock_init)
         mtx_unlock(&vdev->cache_lock);
   }
   struct vkbase_ccmd_queue_destroy_req req = {
      .hdr = { .cmd = VKBASE_CCMD_QUEUE_DESTROY, .len = sizeof(req) },
      .queue_id = queue_id,
   };
   return send_barrier(vdev->vdrm, &req.hdr);
}

int
kbase_virtio_csf_submit(struct kbase_virtio_dev *vdev,
                        const struct vkbase_csf_submit_entry *entries,
                        uint32_t nr_entries,
                        const void *const *commands,
                        size_t payload_size,
                        bool needs_out_fence,
                        int *out_fence_fd)
{
   if (kbase_virtio_context_status(vdev))
      return -1;
   if (!nr_entries || nr_entries > VKBASE_SHMEM_MAX_QUEUES || !entries ||
       !payload_size || !commands || payload_size > (1u << 22)) {
      errno = EINVAL;
      return -1;
   }
   size_t bytes = 0;
   for (uint32_t i = 0; i < nr_entries; i++) {
      if (!commands[i] || entries[i].cmd_offset != bytes ||
          !entries[i].cmd_size || entries[i].cmd_size > payload_size - bytes) {
         errno = EINVAL;
         return -1;
      }
      bytes += entries[i].cmd_size;
   }
   if (bytes != payload_size) {
      errno = EINVAL;
      return -1;
   }
   size_t entries_bytes = nr_entries * sizeof(*entries);

   /* Ultra-low-latency zero-VM-exit fast-ring submit path:
    * When no out-fence is needed, no prior vdrm control ccmds (e.g. BO_WRITE)
    * are in flight, and the submit record fits in sh->fast_ring, publish
    * directly to shared RAM in <0.5 us. If Host worker is parked, send a
    * single async NOP to wake it (Dekker seq_cst barrier guarantees zero
    * lost wakeups). */
   if (!needs_out_fence && (vdev->caps & VKBASE_CAP_FAST_RING) &&
       vdev->vdrm->shmem && vdev->cache_lock_init) {
      size_t rec_len = align(sizeof(struct vkbase_fast_submit_hdr) +
                             entries_bytes + payload_size, 8);
      if (rec_len <= 4096u) {
         struct vkbase_shmem *sh = (struct vkbase_shmem *)vdev->vdrm->shmem;
         bool vdrm_clean = false;
         simple_mtx_lock(&vdev->vdrm->eb_lock);
         vdrm_clean = (vdev->vdrm->reqbuf_len == 0) &&
                      !virtio_seqno_before(
                         __atomic_load_n(&sh->base.seqno, __ATOMIC_ACQUIRE),
                         vdev->vdrm->next_seqno);
         simple_mtx_unlock(&vdev->vdrm->eb_lock);

         if (vdrm_clean) {
            bool queued = false;
            bool need_wake = false;
            mtx_lock(&vdev->cache_lock);
            uint32_t head = __atomic_load_n(&sh->fast_head, __ATOMIC_RELAXED);
            uint32_t tail = __atomic_load_n(&sh->fast_tail, __ATOMIC_ACQUIRE);
            uint32_t used = head - tail;
            uint32_t pos = head & VKBASE_FAST_RING_MASK;
            uint32_t rem = VKBASE_FAST_RING_SIZE - pos;
            uint32_t skip = (rec_len > rem) ? rem : 0u;
            if (used <= VKBASE_FAST_RING_SIZE &&
                used + skip + rec_len <= VKBASE_FAST_RING_SIZE - 64u) {
               if (skip) {
                  if (rem >= sizeof(struct vkbase_fast_submit_hdr)) {
                     struct vkbase_fast_submit_hdr wrap = { 0, 0 };
                     memcpy(sh->fast_ring + pos, &wrap, sizeof(wrap));
                  }
                  head += skip;
                  pos = 0;
               }
               struct vkbase_fast_submit_hdr fhdr = {
                  .total_len = (uint32_t)rec_len,
                  .nr_entries = nr_entries,
               };
               uint8_t *dst = sh->fast_ring + pos;
               memcpy(dst, &fhdr, sizeof(fhdr));
               memcpy(dst + sizeof(fhdr), entries, entries_bytes);
               uint8_t *payload = dst + sizeof(fhdr) + entries_bytes;
               for (uint32_t i = 0; i < nr_entries; i++)
                  memcpy(payload + entries[i].cmd_offset, commands[i], entries[i].cmd_size);
               size_t raw = sizeof(fhdr) + entries_bytes + payload_size;
               if (rec_len > raw)
                  memset(dst + raw, 0, rec_len - raw);
               __atomic_store_n(&sh->fast_head, head + (uint32_t)rec_len,
                                __ATOMIC_RELEASE);
               __atomic_thread_fence(__ATOMIC_SEQ_CST);
               need_wake = (__atomic_load_n(&sh->host_awake, __ATOMIC_ACQUIRE) == 0u);
               for (uint32_t i = 0; i < nr_entries; i++) {
                  uint32_t qid = entries[i].queue_id;
                  if (qid && qid <= VKBASE_SHMEM_MAX_QUEUES)
                     vdev->queue_last_seqno[qid - 1u] = entries[i].target_seqno;
               }
               queued = true;
            }
            mtx_unlock(&vdev->cache_lock);

            if (queued) {
               if (need_wake) {
                  struct vdrm_ccmd_req wake_req = {
                     .cmd = VKBASE_CCMD_NOP,
                     .len = sizeof(wake_req),
                  };
                  if (vdrm_send_req(vdev->vdrm, &wake_req, false) ||
                      vdrm_flush(vdev->vdrm)) {
                     __atomic_store_n(&vdev->vdrm->transport_failed, true,
                                      __ATOMIC_RELEASE);
                     errno = EIO;
                     return -1;
                  }
               }
               if (out_fence_fd)
                  *out_fence_fd = -1;
               return 0;
            }
         }
      }
   }

   size_t total = sizeof(struct vkbase_ccmd_csf_submit_req) +
                  entries_bytes + align(payload_size, 8);
   uint8_t stack_buf[2048];
   struct vkbase_ccmd_csf_submit_req *req =
      (total <= sizeof(stack_buf))
         ? (struct vkbase_ccmd_csf_submit_req *)memset(stack_buf, 0, total)
         : calloc(1, total);
   if (!req) {
      errno = ENOMEM;
      return -1;
   }

   req->hdr.cmd = VKBASE_CCMD_CSF_SUBMIT;
   req->hdr.len = (uint32_t)total;
   req->flags = needs_out_fence ? VKBASE_SUBMIT_FLAG_OUT_FENCE : 0u;
   req->nr_entries = nr_entries;
   memcpy(req + 1, entries, entries_bytes);
   uint8_t *payload = (uint8_t *)(req + 1) + entries_bytes;
   for (uint32_t i = 0; i < nr_entries; i++)
      memcpy(payload + entries[i].cmd_offset, commands[i], entries[i].cmd_size);

   if (!needs_out_fence && (vdev->caps & VKBASE_CAP_SUBMIT_ACK)) {
      if (total > sizeof(vdev->vdrm->reqbuf)) {
         if ((uint8_t *)req != stack_buf)
            free(req);
         errno = E2BIG;
         return -1;
      }

      /* Fast pipelined async submit path (KI-010):
       * When Host ring headroom is guaranteed >= 50% free based on Host-updated
       * shmem queue_seqno[], submit fire-and-forget + vdrm_flush() to eliminate
       * the ~350 us synchronous fence round-trip stall on the Guest CPU.
       * Fall back to synchronous VKBASE_SUBMIT_FLAG_ACK when approaching ring
       * capacity so -EAGAIN backpressure and retry remain 100% lossless. */
      bool can_async = vdev->cache_lock_init;
      if (can_async) {
         mtx_lock(&vdev->cache_lock);
         for (uint32_t i = 0; i < nr_entries; i++) {
            uint32_t qid = entries[i].queue_id;
            if (!qid || qid > VKBASE_SHMEM_MAX_QUEUES) {
               can_async = false;
               break;
            }
            uint32_t qi = qid - 1u;
            uint32_t rsz = vdev->queue_ring_size[qi];
            uint64_t done = kbase_virtio_queue_completed(vdev, qid);
            if (done >= vdev->queue_last_seqno[qi])
               vdev->queue_unacked_bytes[qi] = 0;
            /* Account for 64B alignment + potential wrap-around padding. */
            uint32_t need = ((entries[i].cmd_size + 63u) & ~63u) * 2u;
            if (rsz < 32768u || need > rsz / 4u ||
                vdev->queue_unacked_bytes[qi] + need > rsz / 2u) {
               can_async = false;
               break;
            }
         }
         if (can_async) {
            for (uint32_t i = 0; i < nr_entries; i++) {
               uint32_t qi = entries[i].queue_id - 1u;
               uint32_t need = ((entries[i].cmd_size + 63u) & ~63u) * 2u;
               vdev->queue_last_seqno[qi] = entries[i].target_seqno;
               vdev->queue_unacked_bytes[qi] += need;
            }
         }
         mtx_unlock(&vdev->cache_lock);
      }

      if (can_async) {
         req->flags = 0u;
         int ret = vdrm_send_req(vdev->vdrm, &req->hdr, false);
         if (!ret)
            ret = vdrm_flush(vdev->vdrm);
         if ((uint8_t *)req != stack_buf)
            free(req);
         if (ret) {
            __atomic_store_n(&vdev->vdrm->transport_failed, true, __ATOMIC_RELEASE);
            errno = EIO;
            return -1;
         }
         if (out_fence_fd)
            *out_fence_fd = -1;
         return 0;
      }

      req->flags = VKBASE_SUBMIT_FLAG_ACK;
      struct vkbase_ccmd_csf_submit_rsp reply;
      int ret = send_sync_req(vdev->vdrm, &req->hdr, &reply,
                              sizeof(struct vkbase_ccmd_csf_submit_rsp));
      if ((uint8_t *)req != stack_buf)
         free(req);
      if (ret)
         return -1;
      int status = reply.ret;
      if (status) {
         errno = status < 0 && status >= -4095 ? -status : EIO;
         return -1;
      }
      if (vdev->cache_lock_init) {
         mtx_lock(&vdev->cache_lock);
         for (uint32_t i = 0; i < nr_entries; i++) {
            uint32_t qid = entries[i].queue_id;
            if (qid && qid <= VKBASE_SHMEM_MAX_QUEUES) {
               uint32_t qi = qid - 1u;
               uint64_t done = kbase_virtio_queue_completed(vdev, qid);
               uint32_t need = ((entries[i].cmd_size + 63u) & ~63u) * 2u;
               vdev->queue_last_seqno[qi] = entries[i].target_seqno;
               vdev->queue_unacked_bytes[qi] =
                  (done >= entries[i].target_seqno) ? 0u : need;
            }
         }
         mtx_unlock(&vdev->cache_lock);
      }
      if (out_fence_fd)
         *out_fence_fd = -1;
      return 0;
   }

   struct vdrm_execbuf_params p = {
      .ring_idx = 0,
      .req = &req->hdr,
      .needs_out_fence_fd = needs_out_fence,
      .fence_fd = -1,
   };
   int ret = vdrm_execbuf(vdev->vdrm, &p);
   if ((uint8_t *)req != stack_buf)
      free(req);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   if (out_fence_fd)
      *out_fence_fd = p.fence_fd;
   return 0;
}

uint64_t
kbase_virtio_queue_completed(struct kbase_virtio_dev *vdev, uint32_t queue_id)
{
   if (vdev->vdrm && vdev->vdrm->shmem &&
       queue_id > 0 && queue_id <= VKBASE_SHMEM_MAX_QUEUES) {
      struct vkbase_shmem *sh = (struct vkbase_shmem *)vdev->vdrm->shmem;
      return __atomic_load_n(&sh->queue_seqno[queue_id - 1], __ATOMIC_ACQUIRE);
   }
   return 0;
}

int
kbase_virtio_queue_wait(struct kbase_virtio_dev *vdev,
                        uint32_t queue_id,
                        uint64_t target_seqno,
                        uint64_t timeout_ns,
                        uint64_t *out_current_seqno, mtx_t *lock)
{
   if (!queue_id || queue_id > VKBASE_SHMEM_MAX_QUEUES || !lock) {
      errno = EINVAL;
      return -1;
   }
   if (kbase_virtio_context_status(vdev))
      return -1;
   const uint64_t generation =
      __atomic_load_n(&vdev->queue_generation[queue_id - 1], __ATOMIC_ACQUIRE);
   /* 1) Zero-VM-exit fast path: check Host-published shmem seqno first. */
   uint64_t cur = kbase_virtio_queue_completed(vdev, queue_id);
   if (cur >= target_seqno) {
      if (out_current_seqno)
         *out_current_seqno = cur;
      return 0;
   }

   uint64_t now = timeout_ns && timeout_ns != UINT64_MAX ? virtio_monotonic_ns() : 0;
   uint64_t deadline = timeout_ns > UINT64_MAX - now ? UINT64_MAX : now + timeout_ns;
   struct vkbase_shmem *sh = vdev->vdrm->shmem
      ? (struct vkbase_shmem *)vdev->vdrm->shmem
      : NULL;

   /* 1b) Zero-VM-exit userspace spin when Host worker is mirroring queue_seqno
    *     in real time (<1 us latency for typical 20-300 us frames, zero ioctls). */
   if (timeout_ns > 0 && sh && (vdev->caps & VKBASE_CAP_FAST_RING)) {
      uint64_t spin_ns = MIN2(timeout_ns, 600000ull);
      uint64_t frq = virtio_cntfrq();
      uint64_t spin_start = frq ? virtio_cntvct() : virtio_monotonic_ns();
      uint64_t spin_ticks = frq
         ? (uint64_t)(((__uint128_t)spin_ns * frq) / 1000000000ull)
         : spin_ns;
      uint64_t spin_end = spin_start + (spin_ticks ? spin_ticks : 1ull);
      uint32_t iter = 0;

      mtx_unlock(lock);
      for (;;) {
         cur = kbase_virtio_queue_completed(vdev, queue_id);
         if (cur >= target_seqno)
            break;
         if ((iter & 15u) == 0) {
            if (kbase_virtio_context_status(vdev) ||
                generation != __atomic_load_n(&vdev->queue_generation[queue_id - 1],
                                              __ATOMIC_ACQUIRE))
               break;
            if (!__atomic_load_n(&sh->host_awake, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&sh->fast_head, __ATOMIC_ACQUIRE) ==
                   __atomic_load_n(&sh->fast_tail, __ATOMIC_ACQUIRE))
               break;
            uint64_t now_t = frq ? virtio_cntvct() : virtio_monotonic_ns();
            if (now_t >= spin_end)
               break;
         }
         iter++;
#if defined(__aarch64__)
         __asm__ volatile("yield" ::: "memory");
#else
         sched_yield();
#endif
      }
      mtx_lock(lock);
      if (generation != __atomic_load_n(&vdev->queue_generation[queue_id - 1],
                                        __ATOMIC_ACQUIRE)) {
         errno = ECANCELED;
         return -1;
      }
      if (kbase_virtio_context_status(vdev))
         return -1;
      cur = kbase_virtio_queue_completed(vdev, queue_id);
      if (cur >= target_seqno) {
         if (out_current_seqno)
            *out_current_seqno = cur;
         return 0;
      }
      if (deadline != UINT64_MAX)
         now = virtio_monotonic_ns();
      if (now >= deadline) {
         if (out_current_seqno)
            *out_current_seqno = cur;
         errno = ETIMEDOUT;
         return -1;
      }
   }

   /* 2) Non-blocking poll (timeout_ns == 0): never arm a Host KCPU fence.
    *    When Host worker is awake, shmem seqno is already live (0 VM-exit). */
   if (timeout_ns == 0) {
      if (sh && (vdev->caps & VKBASE_CAP_FAST_RING) &&
          __atomic_load_n(&sh->host_awake, __ATOMIC_ACQUIRE)) {
         if (out_current_seqno)
            *out_current_seqno = cur;
         errno = ETIMEDOUT;
         return -1;
      }
      struct vkbase_ccmd_queue_status_rsp st = {0};
      if (kbase_virtio_queue_status(vdev, queue_id, &st) < 0)
         return -1;
      if (out_current_seqno)
         *out_current_seqno = st.current_seqno;
      if (st.current_seqno >= target_seqno)
         return 0;
      errno = ETIMEDOUT;
      return -1;
   }

   /* 3) Non-blocking Host async KCPU fence wait:
    *    Use a dedicated per-queue VirtIO-GPU ring_idx (1..63) so async GPU
    *    fences never collide with synchronous control ccmds on ring_idx 0. */
   uint32_t fence_ring = (queue_id > 0 && queue_id < 64)
                            ? queue_id
                            : ((queue_id % 63u) + 1u);

   for (;;) {
      struct vkbase_ccmd_queue_wait_req req = {
         .hdr = { .cmd = VKBASE_CCMD_QUEUE_WAIT, .len = sizeof(req) },
         .queue_id = queue_id,
         .flags = VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE,
         .target_seqno = target_seqno,
         .timeout_ns = deadline - now,
      };
      struct vdrm_execbuf_params p = {
         .ring_idx = fence_ring,
         .req = &req.hdr,
         .needs_out_fence_fd = true,
         .fence_fd = -1,
      };
      int ret = vdrm_execbuf(vdev->vdrm, &p);
      if (ret < 0) {
         errno = -ret;
         return -1;
      }

      if (p.fence_fd < 0) {
         errno = EIO;
         return -1;
      }
      {
         int wret, werr;
         do {
            now = virtio_monotonic_ns();
            uint64_t remaining = deadline > now ? deadline - now : 0;
            struct timespec ts = { .tv_nsec = MIN2(remaining, 50000000ull) };
            mtx_unlock(lock);
            struct pollfd fd = { .fd = p.fence_fd, .events = POLLIN };
            int rc = ppoll(&fd, 1, &ts, NULL);
            wret = rc > 0 && (fd.revents & POLLIN) &&
                   !(fd.revents & (POLLERR | POLLNVAL)) ? 0 : -1;
            werr = rc < 0 ? errno : rc == 0 ? ETIME : EIO;
            mtx_lock(lock);
            if (generation != __atomic_load_n(&vdev->queue_generation[queue_id - 1],
                                              __ATOMIC_ACQUIRE)) {
               close(p.fence_fd);
               errno = ECANCELED;
               return -1;
            }
            if (wret < 0 && (werr == EINTR || werr == EAGAIN))
               werr = ETIME;
         } while (wret < 0 && werr == ETIME && virtio_monotonic_ns() < deadline &&
                  !kbase_virtio_context_status(vdev));
         close(p.fence_fd);
         if (kbase_virtio_context_status(vdev))
            return -1;
         if (wret < 0 && werr != ETIME) {
            errno = werr;
            return -1;
         }

         cur = kbase_virtio_queue_completed(vdev, queue_id);
         if (cur >= target_seqno) {
            if (out_current_seqno)
               *out_current_seqno = cur;
            return 0;
         }
         if (wret < 0 && werr == ETIME) {
            /* Final non-blocking status check before declaring timeout */
            struct vkbase_ccmd_queue_status_rsp st = {0};
            if (kbase_virtio_queue_status(vdev, queue_id, &st) < 0)
               return -1;
            if (out_current_seqno)
               *out_current_seqno = st.current_seqno;
            if (st.current_seqno >= target_seqno)
               return 0;
            errno = ETIMEDOUT;
            return -1;
         }
      }

      /* Confirm status via non-blocking query in case shmem wasn't refreshed */
      struct vkbase_ccmd_queue_status_rsp st = {0};
      if (kbase_virtio_queue_status(vdev, queue_id, &st) < 0)
         return -1;
      if (out_current_seqno)
         *out_current_seqno = st.current_seqno;
      if (st.current_seqno >= target_seqno)
         return 0;

      now = virtio_monotonic_ns();
      if (now >= deadline) {
         errno = ETIMEDOUT;
         return -1;
      }
      struct timespec pause = { .tv_nsec = MIN2(deadline - now, 200000ull) };
      mtx_unlock(lock);
      nanosleep(&pause, NULL);
      mtx_lock(lock);
      if (generation != __atomic_load_n(&vdev->queue_generation[queue_id - 1],
                                        __ATOMIC_ACQUIRE)) {
         errno = ECANCELED;
         return -1;
      }
      if (kbase_virtio_context_status(vdev))
         return -1;
      cur = kbase_virtio_queue_completed(vdev, queue_id);
      if (out_current_seqno)
         *out_current_seqno = cur;
      if (cur >= target_seqno)
         return 0;
      now = virtio_monotonic_ns();
      if (now >= deadline) {
         errno = ETIMEDOUT;
         return -1;
      }
   }
}

int
kbase_virtio_queue_status(struct kbase_virtio_dev *vdev,
                          uint32_t queue_id,
                          struct vkbase_ccmd_queue_status_rsp *out)
{
   struct vkbase_ccmd_queue_status_req req = {
      .hdr = { .cmd = VKBASE_CCMD_QUEUE_STATUS, .len = sizeof(req) },
      .queue_id = queue_id,
   };
   if (send_sync_req(vdev->vdrm, &req.hdr, out, sizeof(*out)) < 0)
      return -1;
   if (out->ret < 0) {
      errno = -out->ret;
      return -1;
   }
   return 0;
}

int
kbase_virtio_event_signal(struct kbase_virtio_dev *vdev)
{
   if (!vdev || !vdev->vdrm) {
      errno = EINVAL;
      return -1;
   }
   struct vkbase_ccmd_event_signal_req req = {
      .hdr = { .cmd = VKBASE_CCMD_EVENT_SIGNAL, .len = sizeof(req) },
   };
   return send_barrier(vdev->vdrm, &req.hdr);
}

static int
export_locked(struct kbase_virtio_dev *vdev,
                              const uint64_t *seqno_vas,
                              const uint64_t *targets,
                              uint32_t count,
                              int *out_fence_fd)
{
   if (!vdev || !vdev->vdrm || !out_fence_fd || (count && (!seqno_vas || !targets))) {
      errno = EINVAL;
      return -1;
   }
   *out_fence_fd = -1;
   if (kbase_virtio_context_status(vdev))
      return -1;

   uint32_t qids[16];
   uint64_t generation[16];
   if (count > ARRAY_SIZE(qids)) {
      errno = ENOTSUP;
      return -1;
   }

   if (count > 0) {
      for (uint32_t i = 0; i < count; i++) {
         uint32_t found = 0;
         for (uint32_t q = 0; q < VKBASE_SHMEM_MAX_QUEUES; q++) {
            if (seqno_vas[i] && vdev->queue_seqno_va[q] == seqno_vas[i]) {
               found = q + 1;
               break;
            }
         }
         if (!found) {
            errno = ENOTSUP;
            return -1;
         }
         qids[i] = found;
         generation[i] = vdev->queue_generation[found - 1];
      }

      /* If multiple subqueues are referenced, wait for any earlier pending
       * subqueues and arm the hardware KCPU fence on the final subqueue. */
      for (uint32_t i = 0; i + 1 < count; i++) {
         if (kbase_virtio_queue_completed(vdev, qids[i]) < targets[i]) {
            if (kbase_virtio_queue_wait(vdev, qids[i], targets[i],
                                        5000000000ull, NULL, &vdev->cache_lock) < 0)
               return -1;
            for (uint32_t j = 0; j < count; j++) {
               if (generation[j] != vdev->queue_generation[qids[j] - 1]) {
                  errno = ECANCELED;
                  return -1;
               }
            }
         }
      }

      uint32_t last_q = qids[count - 1];
      uint64_t last_target = targets[count - 1];
      /* Briefly spin on live shmem seqno (up to 60 us) when Host fast-ring
       * mirror is active: catches fast frames without a virtio-gpu VM-exit. */
      if ((vdev->caps & VKBASE_CAP_FAST_RING) &&
          kbase_virtio_queue_completed(vdev, last_q) < last_target) {
         uint64_t frq = virtio_cntfrq();
         uint64_t t0 = frq ? virtio_cntvct() : virtio_monotonic_ns();
         uint64_t dt = frq ? (uint64_t)((60000ull * frq) / 1000000000ull) : 60000ull;
         while (kbase_virtio_queue_completed(vdev, last_q) < last_target) {
            uint64_t now_t = frq ? virtio_cntvct() : virtio_monotonic_ns();
            if (now_t - t0 >= dt)
               break;
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
         }
      }
      if (kbase_virtio_queue_completed(vdev, last_q) < last_target) {
         uint32_t fence_ring = (last_q > 0 && last_q < 64)
                                  ? last_q
                                  : ((last_q % 63u) + 1u);
         struct vkbase_ccmd_queue_wait_req req = {
            .hdr = { .cmd = VKBASE_CCMD_QUEUE_WAIT, .len = sizeof(req) },
            .queue_id = last_q,
            .flags = VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE,
            .target_seqno = last_target,
            .timeout_ns = 0,
         };
         struct vdrm_execbuf_params p = {
            .ring_idx = fence_ring,
            .req = &req.hdr,
            .needs_out_fence_fd = true,
            .fence_fd = -1,
         };
         int ret = vdrm_execbuf(vdev->vdrm, &p);
         if (ret < 0 || p.fence_fd < 0) {
            errno = ret < 0 ? -ret : EIO;
            return -1;
         }
         *out_fence_fd = p.fence_fd;
         return 0;
      }
   }

   /* Already signaled (or wait_count == 0): create a local already-signaled
    * Linux sync_file fd via DRM_IOCTL_SYNCOBJ_* (zero VM-exits, ~2 us);
    * fall back to a 0-wait fenced NOP only if syncobj ioctls are unavailable. */
   int local_fd = virtio_create_signaled_sync_file(vdev->drm_fd);
   if (local_fd >= 0) {
      *out_fence_fd = local_fd;
      return 0;
   }

   struct vdrm_ccmd_req nop = {
      .cmd = VKBASE_CCMD_NOP,
      .len = sizeof(nop),
   };
   struct vdrm_execbuf_params p = {
      .ring_idx = 0,
      .req = &nop,
      .needs_out_fence_fd = true,
      .fence_fd = -1,
   };
   int ret = vdrm_execbuf(vdev->vdrm, &p);
   if (ret < 0 || p.fence_fd < 0) {
      errno = ret < 0 ? -ret : EIO;
      return -1;
   }
   *out_fence_fd = p.fence_fd;
   return 0;
}

int
kbase_virtio_export_sync_file(struct kbase_virtio_dev *vdev,
                              const uint64_t *seqno_vas,
                              const uint64_t *targets,
                              uint32_t count,
                              int *out_fence_fd)
{
   if (out_fence_fd)
      *out_fence_fd = -1;
   if (kbase_virtio_context_status(vdev) || !vdev->cache_lock_init)
      return -1;
   mtx_lock(&vdev->cache_lock);
   int ret = export_locked(vdev, seqno_vas, targets, count, out_fence_fd);
   mtx_unlock(&vdev->cache_lock);
   return ret;
}

int
kbase_virtio_scanout_bind(struct kbase_virtio_dev *vdev,
                          uint32_t host_bo_id,
                          uint32_t res_id,
                          uint32_t width,
                          uint32_t height,
                          uint32_t stride,
                          uint32_t fourcc,
                          uint64_t modifier)
{
   if (!vdev || !vdev->vdrm || !host_bo_id || !res_id) {
      errno = EINVAL;
      return -1;
   }
   if (kbase_virtio_context_status(vdev))
      return -1;

   struct vkbase_ccmd_scanout_bind_req req = {
      .hdr = { .cmd = VKBASE_CCMD_SCANOUT_BIND, .len = sizeof(req) },
      .bo_id = host_bo_id,
      .res_id = res_id,
      .width = width,
      .height = height,
      .stride = stride,
      .fourcc = fourcc,
      .modifier = modifier,
   };
   struct vkbase_ccmd_scanout_bind_rsp rsp;
   if (send_sync_req(vdev->vdrm, &req.hdr, &rsp, sizeof(rsp)) < 0)
      return -1;
   if (rsp.ret < 0) {
      errno = -rsp.ret;
      return -1;
   }
   return 0;
}
