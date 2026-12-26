/*
 * Copyright © 2026 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/dma-heap.h>

#include "drm-uapi/mali_kbase_ioctl.h"
#include "kbase_kmod.h"
#include "kbase_sync.h"
#include "pan_kmod_backend.h"
#include "pan_model.h"
#ifdef HAVE_KBASE_VDRM
#include "virtio/kbase_virtio.h"
#endif
#include "util/bitscan.h"
#include "util/cache_ops.h"
#include "util/list.h"
#include "util/os_time.h"
#include "util/u_atomic.h"

#define KBASE_PAGE_SIZE 4096ull
#define KBASE_MAX_PROPS_SIZE (1024 * 1024)
#define KBASE_VA_RESERVE 0x2000000ull

#define KBASE_BO_CACHE_MIN_BUCKET 12 /* 4 KiB */
#define KBASE_BO_CACHE_MAX_BUCKET 25 /* 32 MiB */
#define KBASE_BO_CACHE_BUCKETS                                                 \
   (KBASE_BO_CACHE_MAX_BUCKET - KBASE_BO_CACHE_MIN_BUCKET + 1)
#define KBASE_BO_CACHE_MAX_BO_SIZE (1ull << KBASE_BO_CACHE_MAX_BUCKET)
#define KBASE_BO_CACHE_DEFAULT_MAX_BYTES (128ull << 20)
#define KBASE_BO_CACHE_TTL_NS (2ull * 1000000000ull)

struct kbase_kmod_bo_cache {
   simple_mtx_t lock;
   struct list_head buckets[KBASE_BO_CACHE_BUCKETS];
   struct list_head lru;
   uint64_t bytes;
   uint64_t max_bytes;
};

struct kbase_kmod_dev {
   struct pan_kmod_dev base;
   void *tracking_page;
   uint32_t next_handle;
   simple_mtx_t jit_lock;
   uint64_t jit_va_pages;
   uint64_t jit_phys_pages;
   uint32_t jit_max_allocations;
   bool jit_initialized;
   bool is_csf;
   bool alias_cleanup_uncertain;
   atomic_int mem_alloc_ex_variant;
   atomic_int mem_import_variant;
   uint8_t gpu_mem_group;
   bool dma_heap_uncached;
   int dma_heap_fd;
   struct kbase_kmod_bo_cache bo_cache;
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *virtio;
   struct util_sparse_array prime_to_bo;
#endif
};

struct kbase_kmod_heap {
   struct kbase_kmod_dev *dev;
   uint64_t context;
   uint64_t first_chunk;
   struct pan_kmod_bo *buf_desc_bo;
#ifdef HAVE_KBASE_VDRM
   uint32_t virtio_heap_id;
#endif
};

struct kbase_kmod_alias {
   struct pan_kmod_bo *bo;
   uint64_t gpu_va;
   size_t size;
   void *mapping;
#ifdef HAVE_KBASE_VDRM
   struct pan_kmod_bo *virtio_bo;
   uint32_t virtio_alias_bo_id;
#endif
};

struct kbase_kmod_bo {
   struct pan_kmod_bo base;
   void *cpu_ptr;
   uint64_t gpu_va;
   uint64_t memory_flags;
   uint32_t req_flags;
   uint32_t actual_flags;
   bool same_va;
   bool cache_cleaned;
   /* dma-buf fd backing this BO, or -1.  Both dma-heap-allocated BOs and
    * externally imported BOs keep a dup here so bo_export() can hand out a
    * fresh fd without involving the kernel. */
   int dmabuf_fd;
   /* CPU mapping of dmabuf_fd, or NULL.  Kept separate from cpu_ptr: the
    * latter is the kbase placement mapping (PROT_NONE for imported cookies)
    * and cannot be used for CPU access. */
   void *dmabuf_cpu;
   struct list_head bucket_link;
   struct list_head lru_link;
   int64_t last_used_ns;
#ifdef HAVE_KBASE_VDRM
   uint32_t virtio_gem_handle;
   uint32_t virtio_res_id;
   uint32_t virtio_host_bo_id;
   bool virtio_shadow_cpu;
   bool virtio_is_wc;
   bool virtio_is_dma_heap;
#endif
};

static uint64_t
kbase_read_le(const uint8_t *data, unsigned size)
{
   uint64_t value = 0;
   for (unsigned i = 0; i < size; i++)
      value |= (uint64_t)data[i] << (i * 8);
   return value;
}

static uint64_t
kbase_cntfrq(void)
{
#if defined(__aarch64__)
   uint64_t frequency;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
   return frequency;
#else
   return 0;
#endif
}

static bool
kbase_gpuprop_find(const uint8_t *buf, size_t size, uint32_t key,
                   uint64_t *out)
{
   size_t offset = 0;
   while (offset < size) {
      uint32_t header = kbase_read_le(buf + offset, 4);
      unsigned value_size = 1u << (header & 3);
      offset += 4;
      if ((header >> 2) == key) {
         *out = kbase_read_le(buf + offset, value_size);
         return true;
      }
      offset += value_size;
   }
   return false;
}

static uint64_t
kbase_gpuprop_get(const uint8_t *buf, size_t size, uint32_t key)
{
   uint64_t value = 0;
   kbase_gpuprop_find(buf, size, key, &value);
   return value;
}

bool
kbase_kmod_parse_props(const uint8_t *buf, size_t size,
                       struct pan_kmod_dev_props *props)
{
   if (!buf || !props || !size || size > KBASE_MAX_PROPS_SIZE) {
      errno = EINVAL;
      return false;
   }

   size_t offset = 0;
   while (offset < size) {
      if (size - offset < 4) {
         errno = EINVAL;
         return false;
      }
      uint32_t header = kbase_read_le(buf + offset, 4);
      unsigned value_size = 1u << (header & 3);
      offset += 4;
      if (size - offset < value_size) {
         errno = EINVAL;
         return false;
      }
      offset += value_size;
   }

   struct pan_kmod_dev_props result = {0};
   result.gpu_id = kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_GPU_ID);
   if (!result.gpu_id) {
      uint64_t product = kbase_gpuprop_get(buf, size, KBASE_GPUPROP_PRODUCT_ID);
      uint64_t major = kbase_gpuprop_get(buf, size, KBASE_GPUPROP_MAJOR_REVISION);
      uint64_t minor = kbase_gpuprop_get(buf, size, KBASE_GPUPROP_MINOR_REVISION);
      uint64_t status = kbase_gpuprop_get(buf, size, KBASE_GPUPROP_VERSION_STATUS);
      if (product > UINT16_MAX || major > 15 || minor > 255 || status > 15) {
         errno = EINVAL;
         return false;
      }
      result.gpu_id = (product << 16) | (major << 12) | (minor << 4) | status;
   }

   result.gpu_variant =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_CORE_FEATURES) & 0xff;
   result.gpu_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_GPU_FEATURES);
   result.shader_present =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_SHADER_PRESENT);
   result.tiler_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_TILER_FEATURES);
   result.mem_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_MEM_FEATURES);
   result.mmu_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_MMU_FEATURES);
   result.l2_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_L2_FEATURES);
   for (unsigned i = 0; i < 3; i++)
      result.texture_features[i] =
         kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0 + i);
   result.texture_features[3] =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3);
   result.max_threads_per_core =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_THREAD_MAX_THREADS);
   result.max_threads_per_wg =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE);
   uint32_t thread_features =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_RAW_THREAD_FEATURES);
   result.max_tasks_per_core = MAX2(thread_features >> 24, 1);
   result.num_registers_per_core = thread_features & 0x3fffff;
   uint64_t coherency_mode = 31; /* COHERENCY_NONE */
   bool has_ace_lite = false;
   if (kbase_gpuprop_find(buf, size, KBASE_GPUPROP_RAW_COHERENCY_MODE,
                          &coherency_mode)) {
      const char *env = getenv("PANVK_KBASE_IO_COHERENT");
      const bool disabled = env && !strcmp(env, "0");
      /* COHERENCY_ACE_LITE (0) / COHERENCY_ACE (1) with coherent core group.
       * Advertise PAN_KMOD_BO_FLAG_IO_COHERENT as an opt-in BO flag for
       * driver-internal CPU-shared metadata (rings, seqnos, timelines, cmd/desc
       * pools) while keeping props.is_io_coherent false so large user
       * VkDeviceMemory allocations stay on high-bandwidth COHERENT_LOCAL + SLC
       * instead of routing through the slower ACP snoop filter. */
      has_ace_lite = !disabled && coherency_mode != 31 &&
                     (result.mem_features & 1);
   }
   result.max_tls_instance_per_core =
      kbase_gpuprop_get(buf, size, KBASE_GPUPROP_TLS_ALLOC);
   if (!result.max_tls_instance_per_core)
      result.max_tls_instance_per_core = result.max_threads_per_core;
   result.pgsize_bitmap = PAN_PGSIZE_4K;
   result.allowed_group_priorities_mask =
      PAN_KMOD_GROUP_ALLOW_PRIORITY_LOW |
      PAN_KMOD_GROUP_ALLOW_PRIORITY_MEDIUM;
   result.supported_bo_flags = PAN_KMOD_BO_FLAG_EXECUTABLE |
                               PAN_KMOD_BO_FLAG_NO_MMAP |
                               PAN_KMOD_BO_FLAG_WB_MMAP |
                               PAN_KMOD_BO_FLAG_GPU_UNCACHED |
                               PAN_KMOD_BO_FLAG_CSF_EVENT |
                               (has_ace_lite ? PAN_KMOD_BO_FLAG_IO_COHERENT : 0);

   unsigned va_bits = MMU_FEATURES_VA_BITS(result.mmu_features);
   if (!result.gpu_id || !result.shader_present || va_bits < 32 || va_bits > 48) {
      errno = EINVAL;
      return false;
   }
   *props = result;
   return true;
}

static uint8_t *
kbase_get_gpuprops(int fd, size_t *out_size)
{
   struct kbase_ioctl_get_gpuprops req = {0};
   int size = ioctl(fd, KBASE_IOCTL_GET_GPUPROPS, &req);
   if (size <= 0 || size > KBASE_MAX_PROPS_SIZE) {
      if (size >= 0)
         errno = EINVAL;
      return NULL;
   }

   uint8_t *buf = calloc(1, size);
   if (!buf)
      return NULL;
   req.buffer = (uintptr_t)buf;
   req.size = size;
   int ret = ioctl(fd, KBASE_IOCTL_GET_GPUPROPS, &req);
   if (ret < 0 || ret > size) {
      int error = ret < 0 ? errno : EINVAL;
      free(buf);
      errno = error;
      return NULL;
   }
   *out_size = ret ? ret : size;
   return buf;
}

static bool
kbase_is_mtk_platform(void)
{
   if (access("/sys/devices/platform/mgm", F_OK) == 0 ||
       access("/proc/ged", F_OK) == 0 ||
       access("/sys/kernel/ged", F_OK) == 0 ||
       access("/dev/dma_heap/mtk_mm", F_OK) == 0 ||
       access("/dev/dma_heap/mtk_slc", F_OK) == 0)
      return true;

   int fd = open("/proc/device-tree/compatible", O_RDONLY | O_CLOEXEC);
   if (fd < 0)
      return false;
   char compat[512];
   ssize_t n = read(fd, compat, sizeof(compat) - 1);
   close(fd);
   if (n <= 0)
      return false;
   compat[n] = '\0';
   for (ssize_t i = 0; i < n; ) {
      if (strstr(compat + i, "mediatek,"))
         return true;
      i += strlen(compat + i) + 1;
   }
   return false;
}

static struct pan_kmod_dev *
kbase_kmod_dev_create(int fd, uint32_t flags,
                       const struct pan_kmod_allocator *allocator)
{
   if (!allocator || (flags & ~(PAN_KMOD_DEV_FLAG_OWNS_FD |
                               PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL))) {
      errno = EINVAL;
      return NULL;
   }

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_virtio_connect(fd);
   if (vdev) {
      struct pan_kmod_dev_props props;
      if (!kbase_kmod_parse_props(vdev->gpuprops_blob, vdev->gpuprops_size, &props)) {
         kbase_virtio_disconnect(vdev);
         return NULL;
      }
      /* CRITICAL: Host Arena on MT6991/gzvm is NOT hardware IO-coherent
       * unless VKBASE_CAP_ARENA_IO_COHERENT is explicitly advertised.
       * Stripping PAN_KMOD_BO_FLAG_IO_COHERENT ensures PanVK mempools,
       * command streams, descriptors, and timelines perform dc cvac/civac! */
      if (!(vdev->caps & VKBASE_CAP_ARENA_IO_COHERENT)) {
         props.is_io_coherent = false;
         props.supported_bo_flags &= ~PAN_KMOD_BO_FLAG_IO_COHERENT;
      }
      props.timestamp_frequency = kbase_cntfrq();
      if (props.timestamp_frequency) {
         props.timestamp_cycles_to_ns_factor = 1e9 / props.timestamp_frequency;
         props.gpu_can_query_timestamp = true;
         props.timestamp_device_coherent = true;
      }
      struct kbase_kmod_dev *dev = pan_kmod_alloc(allocator, sizeof(*dev));
      if (!dev) {
         kbase_virtio_disconnect(vdev);
         errno = ENOMEM;
         return NULL;
      }
      dev->dma_heap_fd = -1;
      dev->virtio = vdev;
      dev->is_csf = (vdev->caps & VKBASE_CAP_CSF) != 0;
      dev->gpu_mem_group = (uint8_t)vdev->gpu_mem_group;
      dev->jit_initialized = true;
      atomic_init(&dev->mem_alloc_ex_variant, -1);
      atomic_init(&dev->mem_import_variant, -1);
      struct util_sync_provider *sync = kbase_sync_provider_create();
      if (!sync) {
         kbase_virtio_disconnect(vdev);
         pan_kmod_free(allocator, dev);
         return NULL;
      }
      simple_mtx_init(&dev->jit_lock, mtx_plain);
      simple_mtx_init(&dev->bo_cache.lock, mtx_plain);
      for (unsigned i = 0; i < KBASE_BO_CACHE_BUCKETS; i++)
         list_inithead(&dev->bo_cache.buckets[i]);
      list_inithead(&dev->bo_cache.lru);
      struct pan_kmod_driver driver = {
         .version = {
            .major = vdev->uapi_major,
            .minor = vdev->uapi_minor,
         },
      };
      /* Virtio executable BOs use a Guest shadow buffer that must upload
       * via kbase_kmod_bo_sync -> VKBASE_CCMD_BO_WRITE on flush. */
      flags |= PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL;
      if (pan_kmod_dev_init(&dev->base, fd, flags, &driver, allocator,
                            &kbase_kmod_ops, sync)) {
         sync->finalize(sync);
         kbase_virtio_disconnect(vdev);
         pan_kmod_free(allocator, dev);
         errno = ENOMEM;
         return NULL;
      }
      util_sparse_array_init(&dev->prime_to_bo, sizeof(struct pan_kmod_bo *), 512);
      dev->base.props = props;
      return &dev->base;
   }
#endif

   struct kbase_ioctl_version_check ver = {0};
   bool is_csf = ioctl(fd, KBASE_IOCTL_VERSION_CHECK_CSF, &ver) == 0;
   if (!is_csf) {
      ver = (struct kbase_ioctl_version_check){0};
      if (ioctl(fd, KBASE_IOCTL_VERSION_CHECK_JM, &ver))
         return NULL;
   }
   if ((is_csf && ver.major != 1) || (!is_csf && ver.major < 11)) {
      errno = ENOTSUP;
      return NULL;
   }

   struct kbase_ioctl_set_flags set_flags = {0};
   if (ioctl(fd, KBASE_IOCTL_SET_FLAGS, &set_flags))
      return NULL;
   void *tracking = mmap(NULL, KBASE_PAGE_SIZE, PROT_NONE, MAP_SHARED, fd,
                          BASE_MEM_MAP_TRACKING_HANDLE);
   if (tracking == MAP_FAILED)
      return NULL;

   size_t props_size = 0;
   uint8_t *props_buf = kbase_get_gpuprops(fd, &props_size);
   struct pan_kmod_dev_props props;
   if (!props_buf || !kbase_kmod_parse_props(props_buf, props_size, &props)) {
      int error = errno;
      free(props_buf);
      munmap(tracking, KBASE_PAGE_SIZE);
      errno = error;
      return NULL;
   }
   free(props_buf);

   props.timestamp_frequency = kbase_cntfrq();
   if (props.timestamp_frequency) {
      props.timestamp_cycles_to_ns_factor = 1e9 / props.timestamp_frequency;
      props.gpu_can_query_timestamp = true;
      props.timestamp_device_coherent = true;
   }

   struct kbase_kmod_dev *dev = pan_kmod_alloc(allocator, sizeof(*dev));
   if (!dev) {
      int error = ENOMEM;
      munmap(tracking, KBASE_PAGE_SIZE);
      errno = error;
      return NULL;
   }
   dev->dma_heap_fd = -1;
   atomic_init(&dev->mem_alloc_ex_variant, -1);
   atomic_init(&dev->mem_import_variant, -1);
   struct util_sync_provider *sync = kbase_sync_provider_create();
   if (!sync) {
      int error = errno;
      pan_kmod_free(allocator, dev);
      munmap(tracking, KBASE_PAGE_SIZE);
      errno = error;
      return NULL;
   }

   struct pan_kmod_driver driver = {
      .version = {.major = ver.major, .minor = ver.minor},
   };
   if (!is_csf || !pan_kmod_driver_version_at_least(&driver, 1, 9)) {
      struct kbase_ioctl_mem_exec_init exec_init = {.va_pages = 0x100000};
      if (ioctl(fd, KBASE_IOCTL_MEM_EXEC_INIT, &exec_init))
         props.supported_bo_flags &= ~PAN_KMOD_BO_FLAG_EXECUTABLE;
   }

   /* Non-imported kbase BOs use ARM64 userspace cache maintenance (dc cvac /
    * dc civac + dsb sy), matching kbase_do_syncset() without trapping through
    * KBASE_IOCTL_MEM_SYNC on every submit.  Imported dma-buf BOs do not set
    * PAN_KMOD_BO_FLAG_WB_MMAP and remain unaffected.
    * Set PANVK_KBASE_USER_CACHE_SYNC=0 to fall back to kernel MEM_SYNC. */
   const char *user_cache_sync = getenv("PANVK_KBASE_USER_CACHE_SYNC");
   if (user_cache_sync && !strcmp(user_cache_sync, "0"))
      flags |= PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL;
   if (pan_kmod_dev_init(&dev->base, fd, flags, &driver, allocator,
                         &kbase_kmod_ops, sync)) {
      sync->finalize(sync);
      pan_kmod_free(allocator, dev);
      munmap(tracking, KBASE_PAGE_SIZE);
      errno = ENOMEM;
      return NULL;
   }
   dev->base.props = props;
   if (!is_csf)
      dev->base.props.supported_bo_flags &= ~PAN_KMOD_BO_FLAG_CSF_EVENT;
   dev->tracking_page = tracking;
   simple_mtx_init(&dev->jit_lock, mtx_plain);
   simple_mtx_init(&dev->bo_cache.lock, mtx_plain);
   list_inithead(&dev->bo_cache.lru);
   for (unsigned i = 0; i < KBASE_BO_CACHE_BUCKETS; i++)
      list_inithead(&dev->bo_cache.buckets[i]);
   dev->bo_cache.bytes = 0;
   dev->bo_cache.max_bytes = KBASE_BO_CACHE_DEFAULT_MAX_BYTES;
   const char *bo_cache_env = getenv("PANVK_KBASE_BO_CACHE");
   if (bo_cache_env && !strcmp(bo_cache_env, "0")) {
      dev->bo_cache.max_bytes = 0;
   } else {
      const char *bo_cache_mb = getenv("PANVK_KBASE_BO_CACHE_MB");
      if (bo_cache_mb && *bo_cache_mb) {
         long mb = strtol(bo_cache_mb, NULL, 0);
         if (mb <= 0)
            dev->bo_cache.max_bytes = 0;
         else
            dev->bo_cache.max_bytes = (uint64_t)MIN2(mb, 512l) << 20;
      }
   }
   dev->is_csf = is_csf;
   /* MediaTek MT6991 (Dimensity 9400) / MT6989 (Dimensity 9300) map GPU memory
    * group 6 (GPU_ONLY_PBHA) to the SoC System Level Cache (SLC) via MediaTek
    * MGM.  Only auto-enable group 6 on MediaTek platforms so other Mali-G925 /
    * G720 SoCs (e.g. Xring O1) stay on the standard memory group 0 by default;
    * PANVK_KBASE_MEM_GROUP=0..15 overrides on any platform. */
   const char *mem_group_env = getenv("PANVK_KBASE_MEM_GROUP");
   if (mem_group_env && *mem_group_env) {
      long v = strtol(mem_group_env, NULL, 0);
      dev->gpu_mem_group = (v >= 0 && v <= 15) ? (uint8_t)v : 0;
   } else if (is_csf &&
              (pan_prod_id(props.gpu_id) == PAN_PROD_ID(13, 8, 0) ||
               pan_prod_id(props.gpu_id) == PAN_PROD_ID(12, 8, 0)) &&
              kbase_is_mtk_platform()) {
      if (access("/sys/devices/platform/mgm", F_OK) == 0) {
         dev->gpu_mem_group = 6;
      } else {
         struct stat st;
         if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode)) {
            union kbase_ioctl_mem_alloc probe = {
               .in = {
                  .va_pages = 1,
                  .commit_pages = 1,
                  .flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                           BASE_MEM_COHERENT_LOCAL | (6ull << 22),
               },
            };
            if (ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &probe) == 0) {
               struct kbase_ioctl_mem_free free_req = {
                  .gpu_addr = probe.out.gpu_va,
               };
               ioctl(fd, KBASE_IOCTL_MEM_FREE, &free_req);
               dev->gpu_mem_group = 6;
            } else {
               dev->gpu_mem_group = 0;
            }
         } else {
            dev->gpu_mem_group = 0;
         }
      }
   } else {
      dev->gpu_mem_group = 0;
   }

   /* dma-buf backing for WSI/export.  Without it, BOs are allocated through
    * MEM_ALLOC and cannot be exported (kbase has no dma-buf exporter), which
    * is exactly what breaks the native DRI3 path at vkGetMemoryFdKHR time.
    * The heap is opened lazily on the first exportable allocation (vm == NULL),
    * so ordinary allocations keep the old behaviour and never touch it.
    * PANVK_KBASE_DMA_HEAP=0 disables it, or names a different heap. */
   return &dev->base;
}

static int
kbase_kmod_open_dma_heap_internal(bool *is_uncached_out, bool log_error)
{
   const char *env = getenv("PANVK_KBASE_DMA_HEAP");
   if (env) {
      if (!env[0] || !strcmp(env, "0")) {
         if (is_uncached_out)
            *is_uncached_out = false;
         return -1;
      }
      int fd = open(env, O_RDONLY | O_CLOEXEC);
      if (fd < 0) {
         if (log_error)
            fprintf(stderr, "kbase: dma-heap %s unavailable: %s\n", env,
                    strerror(errno));
         return -1;
      }
      if (is_uncached_out)
         *is_uncached_out = strstr(env, "uncached") != NULL;
      return fd;
   }

   /* Prefer CPU-cached dma-heap on Gallium Panfrost: Termux:X11 DRI3 reads
    * presented pixmaps on the CPU after DMA_BUF_IOCTL_SYNC, where ARM64 NC/WC
    * uncached reads regress glmark2 by 8-19%. Fall back to uncached heaps only
    * if cached heaps are unavailable (or explicitly selected via env). */
   static const struct {
      const char *path;
      bool uncached;
   } candidates[] = {
      { "/dev/dma_heap/system", false },
      { "/dev/dma_heap/mtk_mm", false },
      { "/dev/dma_heap/system-uncached", true },
      { "/dev/dma_heap/mtk_mm-uncached", true },
   };
   int last_errno = ENOENT;
   for (unsigned i = 0; i < ARRAY_SIZE(candidates); i++) {
      int fd = open(candidates[i].path, O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
         if (is_uncached_out)
            *is_uncached_out = candidates[i].uncached;
         return fd;
      }
      last_errno = errno;
   }
   if (log_error)
      fprintf(stderr, "kbase: dma-heap /dev/dma_heap/system unavailable: %s\n",
              strerror(last_errno));
   if (is_uncached_out)
      *is_uncached_out = false;
   return -1;
}

static int
kbase_kmod_open_dma_heap(struct kbase_kmod_dev *dev)
{
   bool uncached = false;
   int fd = kbase_kmod_open_dma_heap_internal(&uncached, true);
   if (fd >= 0)
      dev->dma_heap_uncached = uncached;
   return fd;
}

static bool kbase_bo_cache_purge(struct kbase_kmod_dev *dev,
                                 const struct pan_kmod_vm *vm);

static void
kbase_kmod_dev_destroy(struct pan_kmod_dev *base)
{
   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
   const struct pan_kmod_allocator *allocator = base->allocator;
   kbase_bo_cache_purge(dev, NULL);
   simple_mtx_destroy(&dev->bo_cache.lock);
   if (dev->dma_heap_fd >= 0)
      close(dev->dma_heap_fd);
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio) {
      util_sparse_array_finish(&dev->prime_to_bo);
      kbase_virtio_disconnect(dev->virtio);
      dev->virtio = NULL;
   } else
#endif
   if (dev->tracking_page)
      munmap(dev->tracking_page, KBASE_PAGE_SIZE);
   pan_kmod_dev_cleanup(base);
   simple_mtx_destroy(&dev->jit_lock);
   pan_kmod_free(allocator, dev);
}

static struct pan_kmod_va_range
kbase_kmod_dev_query_user_va_range(const struct pan_kmod_dev *dev)
{
   unsigned bits = MMU_FEATURES_VA_BITS(dev->props.mmu_features);
   return (struct pan_kmod_va_range){
      .start = KBASE_VA_RESERVE,
      .size = (1ull << (bits - 1)) - KBASE_VA_RESERVE,
   };
}

static uint64_t
to_kbase_mem_flags(const struct pan_kmod_dev *dev, uint32_t flags)
{
   const struct kbase_kmod_dev *kdev =
      container_of(dev, const struct kbase_kmod_dev, base);
   /* Only use ACE-Lite system coherency (SHARE_BOTH) when explicitly requested
    * via PAN_KMOD_BO_FLAG_IO_COHERENT (driver-internal CPU-shared metadata and
    * CSF event/sync buffers).  User GPU allocations stay on
    * BASE_MEM_COHERENT_LOCAL + MTK SLC PBHA group for full SLC/DRAM bandwidth. */
   const bool io_coherent =
      (flags & PAN_KMOD_BO_FLAG_IO_COHERENT) &&
      !(flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED);
   uint64_t value = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                    BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                    (io_coherent ? BASE_MEM_COHERENT_SYSTEM
                                 : BASE_MEM_COHERENT_LOCAL);
   if (!io_coherent && kdev->gpu_mem_group &&
       !(flags & (PAN_KMOD_BO_FLAG_GPU_UNCACHED | PAN_KMOD_BO_FLAG_CSF_EVENT)))
      value |= ((uint64_t)kdev->gpu_mem_group << 22) & (0xfull << 22);
   if (flags & PAN_KMOD_BO_FLAG_EXECUTABLE) {
      value |= BASE_MEM_PROT_GPU_EX;
      value &= ~(BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA |
                 BASE_MEM_CACHED_CPU | BASE_MEM_COHERENT_LOCAL |
                 BASE_MEM_COHERENT_SYSTEM);
   } else {
      value |= BASE_MEM_SAME_VA;
      if (flags & PAN_KMOD_BO_FLAG_WB_MMAP)
         value |= BASE_MEM_CACHED_CPU;
   }
   if (flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED)
      value |= BASE_MEM_UNCACHED_GPU;
   if (flags & PAN_KMOD_BO_FLAG_CSF_EVENT) {
      value |= BASE_MEM_CSF_EVENT;
      if (io_coherent)
         value |= BASE_MEM_CACHED_CPU;
      else
         value &= ~BASE_MEM_COHERENT_LOCAL;
   }
   return value;
}

static struct pan_kmod_bo *kbase_kmod_bo_import(struct pan_kmod_dev *base,
                                                 int fd);

/* Allocate a BO from the dma-heap and import it into kbase.  The import keeps
 * a dup of the dma-buf fd, so bo_export() can hand the same buffer to a
 * compositor/WSI without a kernel-side dma-buf exporter. */
static struct pan_kmod_bo *
kbase_kmod_bo_alloc_dmabuf(struct pan_kmod_dev *base, uint64_t size,
                           uint32_t flags)
{
   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
   struct dma_heap_allocation_data alloc = {
      .len = size,
      .fd_flags = O_RDWR | O_CLOEXEC,
   };

   if (ioctl(dev->dma_heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc)) {
      fprintf(stderr, "kbase: DMA_HEAP_IOCTL_ALLOC(%llu) failed: %s\n",
              (unsigned long long)size, strerror(errno));
      return NULL;
   }

   struct pan_kmod_bo *bo = kbase_kmod_bo_import(base, alloc.fd);
   close(alloc.fd);
   if (bo) {
      if (dev->dma_heap_uncached)
         bo->flags &= ~PAN_KMOD_BO_FLAG_WB_MMAP;
      else
         bo->flags |= flags & PAN_KMOD_BO_FLAG_WB_MMAP;
   }
   return bo;
}

static inline unsigned
kbase_bo_cache_bucket_index(uint64_t size)
{
   unsigned idx = util_logbase2_64(size);
   idx = CLAMP(idx, KBASE_BO_CACHE_MIN_BUCKET, KBASE_BO_CACHE_MAX_BUCKET);
   return idx - KBASE_BO_CACHE_MIN_BUCKET;
}

static inline bool
kbase_bo_cache_eligible_flags(uint32_t flags)
{
   return !(flags & (PAN_KMOD_BO_FLAG_IMPORTED |
                     PAN_KMOD_BO_FLAG_EXECUTABLE |
                     PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT |
                     PAN_KMOD_BO_FLAG_CSF_EVENT));
}

static void
kbase_kmod_bo_clean_cpu_cache(struct kbase_kmod_bo *bo)
{
   struct pan_kmod_bo *base = &bo->base;
   if (bo->cache_cleaned)
      return;
   /* kbase's per-context memory pool recycles freed physical pages without
    * cleaning/invalidating CPU D-cache.  If a WB_MMAP BO still has dirty CPU
    * cachelines when returned to the pool or userspace cache, later CPU cache
    * eviction can overwrite a subsequent uncached/GPU-written allocation. */
   if ((base->flags & PAN_KMOD_BO_FLAG_WB_MMAP) &&
       !(base->flags & (PAN_KMOD_BO_FLAG_IO_COHERENT | PAN_KMOD_BO_FLAG_NO_MMAP)) &&
       base->size) {
      void *sync_ptr = bo->dmabuf_cpu ? bo->dmabuf_cpu : bo->cpu_ptr;
      if (sync_ptr) {
         if (pan_kmod_can_sync_bo_map_from_userland(base->dev)) {
            util_pre_flush_fence();
            util_flush_inval_range_no_fence(sync_ptr, base->size);
            util_post_flush_inval_fence();
         } else {
            kbase_kmod_bo_sync(base, 0, base->size,
                               PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE);
         }
      }
   }
   bo->cache_cleaned = true;
}

static void
kbase_kmod_bo_destroy_now(struct kbase_kmod_bo *bo)
{
   struct pan_kmod_bo *base = &bo->base;
   kbase_kmod_bo_clean_cpu_cache(bo);
   if (bo->dmabuf_cpu)
      munmap(bo->dmabuf_cpu, base->size);
   if (bo->cpu_ptr)
      munmap(bo->cpu_ptr, base->size);
   if (!bo->same_va) {
      struct kbase_ioctl_mem_free req = {.gpu_addr = bo->gpu_va};
      ioctl(base->dev->fd, KBASE_IOCTL_MEM_FREE, &req);
   }
   if (bo->dmabuf_fd >= 0)
      close(bo->dmabuf_fd);
   pan_kmod_dev_free(base->dev, bo);
}

static void
kbase_bo_cache_destroy_list(struct list_head *evict)
{
   list_for_each_entry_safe(struct kbase_kmod_bo, entry, evict, lru_link) {
      list_del(&entry->lru_link);
      kbase_kmod_bo_destroy_now(entry);
   }
}

static bool
kbase_bo_cache_purge(struct kbase_kmod_dev *dev, const struct pan_kmod_vm *vm)
{
   struct list_head evict;
   list_inithead(&evict);

   simple_mtx_lock(&dev->bo_cache.lock);
   list_for_each_entry_safe(struct kbase_kmod_bo, entry, &dev->bo_cache.lru,
                            lru_link) {
      if (vm && entry->base.exclusive_vm != vm)
         continue;
      list_del(&entry->bucket_link);
      list_del(&entry->lru_link);
      dev->bo_cache.bytes -= entry->base.size;
      list_addtail(&entry->lru_link, &evict);
   }
   simple_mtx_unlock(&dev->bo_cache.lock);

   bool purged = !list_is_empty(&evict);
   kbase_bo_cache_destroy_list(&evict);
   return purged;
}

static struct kbase_kmod_bo *
kbase_bo_cache_fetch(struct kbase_kmod_dev *dev, struct pan_kmod_vm *vm,
                     uint64_t size, uint32_t flags)
{
   if (!dev->bo_cache.max_bytes || !vm || size > KBASE_BO_CACHE_MAX_BO_SIZE ||
       !kbase_bo_cache_eligible_flags(flags))
      return NULL;

   struct kbase_kmod_bo *hit = NULL;
   unsigned bidx = kbase_bo_cache_bucket_index(size);

   simple_mtx_lock(&dev->bo_cache.lock);
   struct list_head *bucket = &dev->bo_cache.buckets[bidx];
   list_for_each_entry(struct kbase_kmod_bo, entry, bucket, bucket_link) {
      if (entry->base.size == size && entry->req_flags == flags &&
          entry->base.exclusive_vm == vm) {
         list_del(&entry->bucket_link);
         list_del(&entry->lru_link);
         dev->bo_cache.bytes -= entry->base.size;
         hit = entry;
         break;
      }
   }
   simple_mtx_unlock(&dev->bo_cache.lock);
   return hit;
}

static bool
kbase_bo_cache_put(struct kbase_kmod_dev *dev, struct kbase_kmod_bo *bo)
{
   if (!dev->bo_cache.max_bytes || !bo->same_va || !bo->base.exclusive_vm ||
       bo->dmabuf_fd >= 0 || bo->dmabuf_cpu != NULL ||
       bo->base.size < KBASE_PAGE_SIZE ||
       bo->base.size > KBASE_BO_CACHE_MAX_BO_SIZE ||
       bo->base.size > dev->bo_cache.max_bytes ||
       !kbase_bo_cache_eligible_flags(bo->req_flags))
      return false;

   int64_t now = os_time_get_nano();
   unsigned bidx = kbase_bo_cache_bucket_index(bo->base.size);
   struct list_head evict;
   list_inithead(&evict);

   simple_mtx_lock(&dev->bo_cache.lock);
   bo->last_used_ns = now;
   /* LIFO within bucket keeps hottest CPU/GPU TLB and L2/SLC pages first;
    * global LRU evicts coldest BOs first when over budget or past TTL. */
   list_add(&bo->bucket_link, &dev->bo_cache.buckets[bidx]);
   list_addtail(&bo->lru_link, &dev->bo_cache.lru);
   dev->bo_cache.bytes += bo->base.size;

   list_for_each_entry_safe(struct kbase_kmod_bo, entry, &dev->bo_cache.lru,
                            lru_link) {
      bool over_budget = dev->bo_cache.bytes > dev->bo_cache.max_bytes;
      bool expired = (now - entry->last_used_ns) >= (int64_t)KBASE_BO_CACHE_TTL_NS;
      if (!over_budget && !expired)
         break;
      list_del(&entry->bucket_link);
      list_del(&entry->lru_link);
      dev->bo_cache.bytes -= entry->base.size;
      list_addtail(&entry->lru_link, &evict);
   }
   simple_mtx_unlock(&dev->bo_cache.lock);

   kbase_bo_cache_destroy_list(&evict);
   return true;
}

static struct pan_kmod_bo *
kbase_kmod_bo_alloc(struct pan_kmod_dev *base, struct pan_kmod_vm *vm,
                     uint64_t size, uint32_t flags)
{
   if (!size || size > SIZE_MAX - (KBASE_PAGE_SIZE - 1) ||
       (flags & ~base->props.supported_bo_flags) ||
       ((flags & PAN_KMOD_BO_FLAG_CSF_EVENT) &&
        (flags & (PAN_KMOD_BO_FLAG_EXECUTABLE | PAN_KMOD_BO_FLAG_NO_MMAP |
                  PAN_KMOD_BO_FLAG_GPU_UNCACHED))) ||
       (vm && vm->dev != base)) {
      errno = EINVAL;
      return NULL;
   }
   size = ALIGN_POT(size, KBASE_PAGE_SIZE);
   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio) {
      uint32_t prev;
      do {
         prev = p_atomic_read(&dev->next_handle);
         if (prev == UINT32_MAX) {
            errno = ENOSPC;
            return NULL;
         }
      } while (p_atomic_cmpxchg(&dev->next_handle, prev, prev + 1) != prev);

      struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(base, sizeof(*bo));
      if (!bo) {
         errno = ENOMEM;
         return NULL;
      }
      bo->dmabuf_fd = -1;
      bo->req_flags = flags;
      bo->actual_flags = flags;
      bo->same_va = false;

      if (!vm && (flags & PAN_KMOD_BO_FLAG_NO_MMAP) &&
          !(flags & (PAN_KMOD_BO_FLAG_EXECUTABLE | PAN_KMOD_BO_FLAG_CSF_EVENT))) {
         const uint32_t zc_caps = VKBASE_CAP_DMA_HEAP_SCANOUT |
                                  VKBASE_CAP_DMA_HEAP_IMPORT;
         if ((dev->virtio->caps & zc_caps) == zc_caps &&
             kbase_virtio_alloc_dma_heap_shared(dev->virtio, size,
                                                &bo->virtio_gem_handle,
                                                &bo->virtio_res_id,
                                                &bo->virtio_host_bo_id,
                                                &bo->gpu_va) == 0) {
            bo->virtio_is_dma_heap = true;
            bo->cpu_ptr = NULL;
         } else {
            /* Fallback to Host-Visible Arena when dma_heap is unavailable. */
            flags &= ~PAN_KMOD_BO_FLAG_NO_MMAP;
            bo->actual_flags = flags;
            bool want_wc = !(flags & PAN_KMOD_BO_FLAG_WB_MMAP) &&
                           !(dev->virtio->caps & VKBASE_CAP_ARENA_IO_COHERENT);
            if (kbase_virtio_alloc_host_visible(dev->virtio, size, false,
                                                want_wc,
                                                &bo->virtio_gem_handle,
                                                &bo->virtio_res_id,
                                                &bo->cpu_ptr,
                                                &bo->gpu_va) < 0) {
               pan_kmod_dev_free(base, bo);
               return NULL;
            }
            bo->virtio_is_wc = want_wc;
         }
      } else if (flags & (PAN_KMOD_BO_FLAG_NO_MMAP | PAN_KMOD_BO_FLAG_EXECUTABLE |
                   PAN_KMOD_BO_FLAG_CSF_EVENT)) {
         uint32_t vflags = 0;
         if (flags & PAN_KMOD_BO_FLAG_EXECUTABLE)
            vflags |= VKBASE_BO_FLAG_GPU_EXEC;
         if (flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED)
            vflags |= VKBASE_BO_FLAG_UNCACHED_GPU;
         if (flags & PAN_KMOD_BO_FLAG_CSF_EVENT)
            vflags |= VKBASE_BO_FLAG_CSF_EVENT;
         if (kbase_virtio_alloc_gpu_only(dev->virtio, size, vflags,
                                         dev->gpu_mem_group,
                                         &bo->virtio_host_bo_id,
                                         &bo->gpu_va) < 0) {
            pan_kmod_dev_free(base, bo);
            return NULL;
         }
         if (!(flags & PAN_KMOD_BO_FLAG_NO_MMAP)) {
            bo->cpu_ptr = calloc(1, size);
            if (!bo->cpu_ptr) {
               kbase_virtio_free_gpu_only(dev->virtio, bo->virtio_host_bo_id,
                                          bo->gpu_va, size, vflags,
                                          dev->gpu_mem_group);
               pan_kmod_dev_free(base, bo);
               errno = ENOMEM;
               return NULL;
            }
            bo->virtio_shadow_cpu = true;
            flags = (flags | PAN_KMOD_BO_FLAG_WB_MMAP) & ~PAN_KMOD_BO_FLAG_IO_COHERENT;
            bo->actual_flags = flags;
         }
      } else {
         bool cacheable = (vm != NULL);
         bool want_wc = !(flags & PAN_KMOD_BO_FLAG_WB_MMAP) &&
                        !(dev->virtio->caps & VKBASE_CAP_ARENA_IO_COHERENT);
         if (kbase_virtio_alloc_host_visible(dev->virtio, size, cacheable,
                                             want_wc,
                                             &bo->virtio_gem_handle,
                                             &bo->virtio_res_id,
                                             &bo->cpu_ptr,
                                             &bo->gpu_va) < 0) {
            pan_kmod_dev_free(base, bo);
            return NULL;
         }
         bo->virtio_is_wc = want_wc;
      }
      pan_kmod_bo_init(&bo->base, base, vm, size, flags, prev + 1);
      if (bo->virtio_shadow_cpu)
         bo->base.flags = bo->actual_flags;
      return &bo->base;
   }
#endif
   if (!vm && !(flags & (PAN_KMOD_BO_FLAG_EXECUTABLE |
                        PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT |
                        PAN_KMOD_BO_FLAG_NO_MMAP |
                        PAN_KMOD_BO_FLAG_GPU_UNCACHED |
                        PAN_KMOD_BO_FLAG_CSF_EVENT))) {
      if (dev->dma_heap_fd < 0)
         dev->dma_heap_fd = kbase_kmod_open_dma_heap(dev);
      if (dev->dma_heap_fd >= 0)
         return kbase_kmod_bo_alloc_dmabuf(base, size, flags);
   }
   uint32_t previous;
   do {
      previous = p_atomic_read(&dev->next_handle);
      if (previous == UINT32_MAX) {
         errno = ENOSPC;
         return NULL;
      }
   } while (p_atomic_cmpxchg(&dev->next_handle, previous, previous + 1) != previous);

   struct kbase_kmod_bo *cached = kbase_bo_cache_fetch(dev, vm, size, flags);
   if (cached) {
      cached->cache_cleaned = false;
      pan_kmod_bo_init(&cached->base, base, vm, size, cached->actual_flags,
                       previous + 1);
      return &cached->base;
   }

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(base, sizeof(*bo));
   if (!bo) {
      errno = ENOMEM;
      return NULL;
   }
   bo->dmabuf_fd = -1;
   bo->dmabuf_cpu = NULL;
   bo->req_flags = flags;
   bo->cache_cleaned = false;
   uint64_t req_memory_flags = to_kbase_mem_flags(base, flags);
   uint64_t memory_flags = 0;
   uint64_t handle = 0;
   int alloc_variant =
      atomic_load_explicit(&dev->mem_alloc_ex_variant, memory_order_relaxed);
   if (alloc_variant < 0) {
      alloc_variant = dev->is_csf &&
                      pan_kmod_driver_version_at_least(&base->driver, 1, 9);
      atomic_store_explicit(&dev->mem_alloc_ex_variant, alloc_variant,
                            memory_order_relaxed);
   }
   int prot = (flags & PAN_KMOD_BO_FLAG_NO_MMAP) ? PROT_NONE :
                                                PROT_READ | PROT_WRITE;

   for (unsigned attempt = 0; attempt < 2; attempt++) {
      bool allocated = false;
      if (alloc_variant) {
         union kbase_ioctl_mem_alloc_ex req = {
            .in = {
               .va_pages = size / KBASE_PAGE_SIZE,
               .commit_pages = size / KBASE_PAGE_SIZE,
               .flags = req_memory_flags,
            },
         };
         if (ioctl(base->fd, KBASE_IOCTL_MEM_ALLOC_EX, &req)) {
            if (errno == ENOTTY) {
               alloc_variant = 0;
               atomic_store_explicit(&dev->mem_alloc_ex_variant, 0,
                                     memory_order_relaxed);
            } else if (attempt == 0 && errno == ENOMEM &&
                       kbase_bo_cache_purge(dev, NULL)) {
               continue;
            } else {
               goto error;
            }
         } else {
            memory_flags = req.out.flags;
            handle = req.out.gpu_va;
            allocated = true;
         }
      }
      if (!allocated) {
         union kbase_ioctl_mem_alloc req = {
            .in = {
               .va_pages = size / KBASE_PAGE_SIZE,
               .commit_pages = size / KBASE_PAGE_SIZE,
               .flags = req_memory_flags,
            },
         };
         if (ioctl(base->fd, KBASE_IOCTL_MEM_ALLOC, &req)) {
            if (attempt == 0 && errno == ENOMEM &&
                kbase_bo_cache_purge(dev, NULL))
               continue;
            goto error;
         }
         memory_flags = req.out.flags;
         handle = req.out.gpu_va;
      }

      bo->same_va = (memory_flags & BASE_MEM_SAME_VA) != 0;
      bo->memory_flags = memory_flags;
      if (!handle || handle > INT64_MAX || (handle & (KBASE_PAGE_SIZE - 1)) ||
          bo->same_va == !!(flags & PAN_KMOD_BO_FLAG_EXECUTABLE)) {
         errno = EINVAL;
         goto error_free_memory;
      }
      bo->cpu_ptr = mmap(NULL, size, prot, MAP_SHARED, base->fd, handle);
      if (bo->cpu_ptr == MAP_FAILED) {
         int err = errno;
         struct kbase_ioctl_mem_free free_req = {.gpu_addr = handle};
         ioctl(base->fd, KBASE_IOCTL_MEM_FREE, &free_req);
         if (attempt == 0 && err == ENOMEM &&
             kbase_bo_cache_purge(dev, NULL))
            continue;
         errno = err;
         goto error;
      }
      break;
   }

   bo->gpu_va = bo->same_va ? (uintptr_t)bo->cpu_ptr : handle;
   pan_kmod_bo_init(&bo->base, base, vm, size, flags, previous + 1);
   if (!(memory_flags & BASE_MEM_COHERENT_SYSTEM))
      bo->base.flags &= ~PAN_KMOD_BO_FLAG_IO_COHERENT;
   bo->actual_flags = bo->base.flags;
   return &bo->base;

error_free_memory: {
   int error = errno;
   struct kbase_ioctl_mem_free req = {.gpu_addr = handle};
   ioctl(base->fd, KBASE_IOCTL_MEM_FREE, &req);
   errno = error;
}
error: {
   int error = errno;
   pan_kmod_dev_free(base, bo);
   errno = error;
   return NULL;
}
}

static void
kbase_kmod_bo_free(struct pan_kmod_bo *base)
{
   struct kbase_kmod_bo *bo = container_of(base, struct kbase_kmod_bo, base);
   struct kbase_kmod_dev *dev =
      container_of(base->dev, struct kbase_kmod_dev, base);
   pan_kmod_bo_cleanup(base);
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio) {
      if (bo->virtio_shadow_cpu)
         free(bo->cpu_ptr);
      if (bo->virtio_is_dma_heap) {
         const bool shared = base->flags & (PAN_KMOD_BO_FLAG_EXPORTED |
                                            PAN_KMOD_BO_FLAG_IMPORTED);
         if (shared && bo->virtio_gem_handle) {
            struct pan_kmod_bo **slot =
               util_sparse_array_get(&dev->prime_to_bo, bo->virtio_gem_handle);
            assert(*slot == base);
            *slot = NULL;
         }
         kbase_virtio_free_dma_heap_shared(dev->virtio, bo->virtio_gem_handle,
                                           bo->virtio_host_bo_id);
         pan_kmod_dev_free(base->dev, bo);
         return;
      }
      if (bo->virtio_gem_handle) {
         const bool shared = base->flags & (PAN_KMOD_BO_FLAG_EXPORTED |
                                            PAN_KMOD_BO_FLAG_IMPORTED);
         if (shared) {
            struct pan_kmod_bo **slot =
               util_sparse_array_get(&dev->prime_to_bo, bo->virtio_gem_handle);
            assert(*slot == base);
            *slot = NULL;
         }
         bool cacheable = base->exclusive_vm != NULL && !shared;
         kbase_virtio_free_host_visible(dev->virtio, bo->virtio_gem_handle,
                                        bo->virtio_res_id, bo->cpu_ptr,
                                        bo->gpu_va, base->size, cacheable,
                                        bo->virtio_is_wc);
      }
      if (bo->virtio_host_bo_id) {
         uint32_t vflags = 0;
         if (bo->req_flags & PAN_KMOD_BO_FLAG_EXECUTABLE)
            vflags |= VKBASE_BO_FLAG_GPU_EXEC;
         if (bo->req_flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED)
            vflags |= VKBASE_BO_FLAG_UNCACHED_GPU;
         if (bo->req_flags & PAN_KMOD_BO_FLAG_CSF_EVENT)
            vflags |= VKBASE_BO_FLAG_CSF_EVENT;
         kbase_virtio_free_gpu_only(dev->virtio, bo->virtio_host_bo_id,
                                    bo->gpu_va, base->size, vflags,
                                    dev->gpu_mem_group);
      }
      pan_kmod_dev_free(base->dev, bo);
      return;
   }
#endif
   kbase_kmod_bo_clean_cpu_cache(bo);
   if (kbase_bo_cache_put(dev, bo))
      return;
   kbase_kmod_bo_destroy_now(bo);
}

static int
kbase_mem_import_ioctl(int fd, bool pbha, uint64_t flags, int *handle_fd,
                       uint64_t *out_flags, uint64_t *out_gpu_va,
                       uint64_t *out_pages)
{
   if (pbha) {
      union kbase_ioctl_mem_import_pbha req = {
         .in = {
            .flags = flags,
            .phandle = (uintptr_t)handle_fd,
            .type = BASE_MEM_IMPORT_TYPE_UMM,
         },
      };
      if (ioctl(fd, KBASE_IOCTL_MEM_IMPORT_PBHA, &req))
         return -1;
      *out_flags = req.out.flags;
      *out_gpu_va = req.out.gpu_va;
      *out_pages = req.out.va_pages;
      return 0;
   }
   union kbase_ioctl_mem_import req = {
      .in = {
         .flags = flags,
         .phandle = (uintptr_t)handle_fd,
         .type = BASE_MEM_IMPORT_TYPE_UMM,
      },
   };
   if (ioctl(fd, KBASE_IOCTL_MEM_IMPORT, &req))
      return -1;
   *out_flags = req.out.flags;
   *out_gpu_va = req.out.gpu_va;
   *out_pages = req.out.va_pages;
   return 0;
}

#ifdef HAVE_KBASE_VDRM
static struct pan_kmod_bo *
kbase_kmod_import_prime(struct kbase_kmod_dev *dev, int fd)
{
   struct pan_kmod_dev *base = &dev->base;
   struct vdrm_device *vdrm = dev->virtio->vdrm;
   uint32_t gem = vdrm_dmabuf_to_handle(vdrm, fd);
   if (!gem) {
      if (!errno)
         errno = EINVAL;
      return NULL;
   }

   struct pan_kmod_bo **prime = util_sparse_array_get(&dev->prime_to_bo, gem);
   if (!prime) {
      errno = ENOMEM;
      goto err_close;
   }
   if (*prime) {
      p_atomic_inc(&(*prime)->refcnt);
      return *prime;
   }

   uint32_t previous;
   do {
      previous = p_atomic_read(&dev->next_handle);
      if (previous == UINT32_MAX) {
         errno = ENOSPC;
         goto err_close;
      }
   } while (p_atomic_cmpxchg(&dev->next_handle, previous, previous + 1) != previous);

   struct pan_kmod_bo **slot =
      util_sparse_array_get(&base->handle_to_bo.array, previous + 1);
   if (!slot) {
      errno = ENOMEM;
      goto err_close;
   }
   assert(!*slot);

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(base, sizeof(*bo));
   if (!bo) {
      errno = ENOMEM;
      goto err_close;
   }
   uint64_t size;
   if (kbase_virtio_map_dmabuf(dev->virtio, fd, gem, &bo->virtio_res_id,
                                &bo->cpu_ptr, &bo->gpu_va, &size) < 0) {
      pan_kmod_dev_free(base, bo);
      goto err_close;
   }
   bo->dmabuf_fd = -1;
   bo->virtio_gem_handle = gem;
   bo->virtio_is_dma_heap = (bo->cpu_ptr == NULL);
   bo->req_flags = PAN_KMOD_BO_FLAG_IMPORTED |
                   (bo->virtio_is_dma_heap ? PAN_KMOD_BO_FLAG_NO_MMAP
                                           : PAN_KMOD_BO_FLAG_WB_MMAP);
   bo->actual_flags = bo->req_flags;
   pan_kmod_bo_init(&bo->base, base, NULL, size, bo->req_flags, previous + 1);
   *prime = *slot = &bo->base;
   return &bo->base;

err_close: {
   int error = errno;
   vdrm_bo_close(vdrm, gem);
   errno = error;
   return NULL;
   }
}
#endif

static struct pan_kmod_bo *
kbase_kmod_bo_import(struct pan_kmod_dev *base, int fd)
{
   if (!base->ops || base->ops != &kbase_kmod_ops || fd < 0) {
      errno = EINVAL;
      return NULL;
   }

   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio)
      return kbase_kmod_import_prime(dev, fd);
#endif
   uint32_t previous;
   do {
      previous = p_atomic_read(&dev->next_handle);
      if (previous == UINT32_MAX) {
         errno = ENOSPC;
         return NULL;
      }
   } while (p_atomic_cmpxchg(&dev->next_handle, previous, previous + 1) != previous);

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(base, sizeof(*bo));
   if (!bo) {
      errno = ENOMEM;
      return NULL;
   }
   bo->dmabuf_fd = -1;
   bo->dmabuf_cpu = NULL;

   int handle_fd = fd;
   /* Stage 1: import through UMM and request explicit cache maintenance at
    * map/unmap time.  The pan_kmod_bo_import() primitive has no flags
    * argument, so the kbase backend carries this flag itself.  UNCACHED_GPU
    * stays out of the default path; it is a stage-3 experiment.
    */
   /* Some vendor kbase kernels (other SoCs / gralloc stacks) reject
    * SYNC_ON_MAP_UNMAP or COHERENT_LOCAL on UMM imports with EINVAL.  Step
    * down to progressively plainer flag sets before giving up; any other
    * errno is a real failure. */
   static const uint64_t import_flag_sets[] = {
      BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_COHERENT_LOCAL |
         BASE_MEM_IMPORT_SYNC_ON_MAP_UNMAP,
      BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_COHERENT_LOCAL,
      BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR,
   };
   uint64_t import_out_flags = 0;
   uint64_t cookie = 0;
   uint64_t pages = 0;
   int import_ret = -1;
   int import_variant =
      atomic_load_explicit(&dev->mem_import_variant, memory_order_relaxed);
   if (import_variant < 0)
      import_variant = pan_kmod_driver_version_at_least(&base->driver, 1, 36);
   for (unsigned i = 0; i < ARRAY_SIZE(import_flag_sets); i++) {
      import_ret = -1;
      for (unsigned pass = 0; pass < 2; pass++) {
         bool pbha = pass ? !import_variant : import_variant;
         import_ret = kbase_mem_import_ioctl(base->fd, pbha,
                                              import_flag_sets[i], &handle_fd,
                                              &import_out_flags, &cookie, &pages);
         if (import_ret == 0 || errno != ENOTTY) {
            import_variant = pbha;
            if (atomic_load_explicit(&dev->mem_import_variant,
                                     memory_order_relaxed) != pbha)
               atomic_store_explicit(&dev->mem_import_variant, pbha,
                                     memory_order_relaxed);
            break;
         }
      }
      if (import_ret == 0 || errno != EINVAL)
         break;
   }
   if (import_ret)
      goto error;

   bool valid = cookie && cookie <= INT64_MAX &&
                !(cookie & (KBASE_PAGE_SIZE - 1)) &&
                pages && pages <= SIZE_MAX / KBASE_PAGE_SIZE &&
                !(import_out_flags & (BASE_MEM_UNCACHED_GPU | BASE_MEM_PROT_GPU_EX));
   if (!valid) {
      /* The output is unverified, so we cannot tell whether the cookie belongs
       * to this call.  Only local cleanup is safe.
       */
      errno = EINVAL;
      goto error;
   }

   uint64_t size = pages * KBASE_PAGE_SIZE;
   /* kbase_mem_import() has two shapes:
    *
    *  - NEED_MMAP/SAME_VA set: the returned value is a cookie, and the region
    *    only enters GPU VA space once it is mmap()ed.  For a 64-bit client
    *    this is the only shape that occurs, because kbase_mem_from_umm()
    *    forces NEED_MMAP.
    *  - otherwise the kernel reserved and mapped the region itself and the
    *    returned value is already a real GPU VA.
    */
   if (import_out_flags & (BASE_MEM_NEED_MMAP | BASE_MEM_SAME_VA)) {
      /* PROT_NONE is required, not merely preferable.  The mmap consistency
       * check is "CPU_RD || !VM_READ" and "CPU_WR || !VM_WRITE", so a mapping
       * with neither VM_READ nor VM_WRITE always passes, while asking for CPU
       * access would demand CPU_RD/CPU_WR import flags that are themselves
       * pointless here: the fault handler refuses CPU faults on imported UMM
       * mapped through a cookie ("Invalid CPU access to UMM memory").
       *
       * The mapping exists only to make the kernel place the region; it is
       * never handed to callers (PAN_KMOD_BO_FLAG_NO_MMAP below).  CPU access
       * has to go through the dma-buf fd.
       */
      void *mapping = mmap(NULL, size, PROT_NONE, MAP_SHARED, base->fd, cookie);
      if (mapping == MAP_FAILED)
         goto error_free_import;
      uintptr_t start = (uintptr_t)mapping;
      if (!start || start > UINTPTR_MAX - (size - 1) ||
          (start >> 32) != ((start + size - 1) >> 32)) {
         if (munmap(mapping, size)) {
            dev->alias_cleanup_uncertain = true;
            errno = EIO;
            goto error;
         }
         errno = EOVERFLOW;
         goto error;
      }
      bo->cpu_ptr = mapping;
      bo->gpu_va = start;
      bo->same_va = true;
   } else {
      /* Real GPU VA, no CPU mapping at all, and the region is not torn down by
       * munmap, so bo_free has to issue MEM_FREE.
       */
      bo->cpu_ptr = NULL;
      bo->gpu_va = cookie;
      bo->same_va = false;
   }

   bo->dmabuf_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
   if (bo->dmabuf_fd >= 0) {
      /* Keep a CPU mapping of the exporter's buffer.  External O_RDONLY
       * imports fail here and simply keep NO_MMAP; dma-heap BOs have an
       * O_RDWR fd and succeed. */
      void *cpu = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                       bo->dmabuf_fd, 0);
      if (cpu != MAP_FAILED)
         bo->dmabuf_cpu = cpu;
   }
   bo->memory_flags = import_out_flags;
   pan_kmod_bo_init(&bo->base, base, NULL, size,
                    PAN_KMOD_BO_FLAG_IMPORTED | PAN_KMOD_BO_FLAG_NO_MMAP,
                    previous + 1);
   if (!(import_out_flags & BASE_MEM_COHERENT_SYSTEM))
      bo->base.flags &= ~PAN_KMOD_BO_FLAG_IO_COHERENT;
   if (bo->dmabuf_cpu) {
      bo->base.flags &= ~PAN_KMOD_BO_FLAG_NO_MMAP;
      /* Linux dma-heap (e.g. /dev/dma_heap/system) CPU mappings are Write-Back
       * cached on ARM64; marking WB_MMAP ensures GetMemoryFdPropertiesKHR does
       * not falsely advertise HOST_COHERENT and ensures explicit flush/inval
       * performs CPU D-cache maintenance. */
      bo->base.flags |= PAN_KMOD_BO_FLAG_WB_MMAP;
   }
   return &bo->base;

error_free_import:
   /* Only reachable from the cookie branch: the region exists but was never
    * mapped, so MEM_FREE is the right way to release it.
    */
   {
      int error = errno;
      struct kbase_ioctl_mem_free free_req = {.gpu_addr = cookie};
      ioctl(base->fd, KBASE_IOCTL_MEM_FREE, &free_req);
      errno = error;
   }
error: {
   int error = errno;
   pan_kmod_dev_free(base, bo);
   errno = error;
   return NULL;
   }
}

static int
kbase_kmod_bo_export(struct pan_kmod_bo *base)
{
   struct kbase_kmod_bo *bo = container_of(base, struct kbase_kmod_bo, base);
#ifdef HAVE_KBASE_VDRM
   struct kbase_kmod_dev *dev =
      container_of(base->dev, struct kbase_kmod_dev, base);
   if (dev->virtio) {
      if (!bo->virtio_gem_handle) {
         errno = ENOTSUP;
         return -1;
      }
      simple_mtx_lock(&base->dev->handle_to_bo.lock);
      struct pan_kmod_bo **slot =
         util_sparse_array_get(&dev->prime_to_bo, bo->virtio_gem_handle);
      if (!slot || (*slot && *slot != base)) {
         simple_mtx_unlock(&base->dev->handle_to_bo.lock);
         errno = slot ? EIO : ENOMEM;
         return -1;
      }
      int fd = kbase_virtio_export_dmabuf(dev->virtio, bo->virtio_gem_handle);
      if (fd >= 0) {
         *slot = base;
         base->flags |= PAN_KMOD_BO_FLAG_EXPORTED;
      }
      simple_mtx_unlock(&base->dev->handle_to_bo.lock);
      return fd;
   }
#endif

   if (bo->dmabuf_fd < 0) {
      errno = ENOTSUP;
      return -1;
   }

   return fcntl(bo->dmabuf_fd, F_DUPFD_CLOEXEC, 3);
}

static void *
kbase_kmod_bo_mmap(struct pan_kmod_bo *base, int prot, int flags,
                    void *host_addr)
{
   struct kbase_kmod_bo *bo = container_of(base, struct kbase_kmod_bo, base);
   if (bo->dmabuf_cpu) {
      if ((host_addr && host_addr != bo->dmabuf_cpu) || flags != MAP_SHARED ||
          prot != (PROT_READ | PROT_WRITE)) {
         errno = ENOTSUP;
         return MAP_FAILED;
      }
      return bo->dmabuf_cpu;
   }
   if ((base->flags & PAN_KMOD_BO_FLAG_NO_MMAP) ||
       (host_addr && host_addr != bo->cpu_ptr) || flags != MAP_SHARED ||
       prot != (PROT_READ | PROT_WRITE)) {
      errno = ENOTSUP;
      return MAP_FAILED;
   }
   return bo->cpu_ptr;
}

static int
kbase_kmod_bo_munmap(struct pan_kmod_bo *base, void *host_addr, size_t size)
{
   struct kbase_kmod_bo *bo = container_of(base, struct kbase_kmod_bo, base);
   if (bo->dmabuf_cpu) {
      /* dma-buf backed BOs use the exporter's CPU mapping; sub-range unmaps
       * inside it are allowed, out-of-range ones are still rejected. */
      uintptr_t address = (uintptr_t)host_addr;
      uintptr_t start = (uintptr_t)bo->dmabuf_cpu;
      if (!size || address < start || address - start >= base->size ||
          size > base->size - (address - start)) {
         errno = EINVAL;
         return -1;
      }
      return 0;
   }
   uintptr_t address = (uintptr_t)host_addr;
   uintptr_t start = (uintptr_t)bo->cpu_ptr;
   if (!size || address < start || address - start >= base->size ||
       size > base->size - (address - start)) {
      errno = EINVAL;
      return -1;
   }
   return 0;
}

/* kbase has no per-BO completion object. Waiting on a BO in the DRM backends
 * means "is this buffer's GPU access finished", which they answer with a
 * reservation object. kbase tracks completion per CSF queue as a seqno cell
 * and has nothing BO-scoped to query, so this cannot be implemented without
 * inventing a mapping from BOs to whatever job happened to touch them.
 *
 * Unreachable today: the only caller is panfrost_bo_wait() in Gallium, and
 * panfrost_open_device() refuses kbase outright.
 */
static bool
kbase_kmod_bo_wait(UNUSED struct pan_kmod_bo *bo, UNUSED int64_t timeout_ns,
                    UNUSED bool for_read_only_access)
{
   errno = ENOTSUP;
   return false;
}

bool
kbase_kmod_is_csf(const struct pan_kmod_dev *dev)
{
   if (!dev || dev->ops != &kbase_kmod_ops)
      return false;
   const struct kbase_kmod_dev *kdev =
      container_of(dev, const struct kbase_kmod_dev, base);
   return kdev->is_csf;
}

uint8_t
kbase_kmod_dev_gpu_mem_group(const struct pan_kmod_dev *dev)
{
   if (!dev || dev->ops != &kbase_kmod_ops)
      return 0;
   const struct kbase_kmod_dev *kdev =
      container_of(dev, const struct kbase_kmod_dev, base);
   return kdev->gpu_mem_group;
}

void
kbase_kmod_dev_set_bo_cache_max_bytes(struct pan_kmod_dev *base,
                                      uint64_t max_bytes)
{
   if (!base || base->ops != &kbase_kmod_ops)
      return;
   struct kbase_kmod_dev *dev =
      container_of(base, struct kbase_kmod_dev, base);
   simple_mtx_lock(&dev->bo_cache.lock);
   dev->bo_cache.max_bytes = max_bytes;
   simple_mtx_unlock(&dev->bo_cache.lock);
   if (max_bytes == 0)
      kbase_bo_cache_purge(dev, NULL);
}

bool
kbase_kmod_dev_dma_heap_is_uncached(const struct pan_kmod_dev *dev)
{
   if (!dev || dev->ops != &kbase_kmod_ops)
      return false;
   const struct kbase_kmod_dev *kdev =
      container_of(dev, struct kbase_kmod_dev, base);
   if (kdev->dma_heap_fd >= 0)
      return kdev->dma_heap_uncached;

   /* Avoid opening /dev/dma_heap/ eagerly during physical-device init; probe
    * readability via access() using the same selection order as
    * kbase_kmod_open_dma_heap_internal(). */
   const char *env = getenv("PANVK_KBASE_DMA_HEAP");
   if (env) {
      if (!env[0] || !strcmp(env, "0"))
         return false;
      return access(env, R_OK) == 0 && strstr(env, "uncached") != NULL;
   }
   static const struct {
      const char *path;
      bool uncached;
   } candidates[] = {
      { "/dev/dma_heap/system", false },
      { "/dev/dma_heap/mtk_mm", false },
      { "/dev/dma_heap/system-uncached", true },
      { "/dev/dma_heap/mtk_mm-uncached", true },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(candidates); i++) {
      if (access(candidates[i].path, R_OK) == 0)
         return candidates[i].uncached;
   }
   return false;
}

bool
kbase_kmod_supports_panvk(const struct pan_kmod_dev *dev)
{
   if (!dev || !kbase_kmod_is_csf(dev))
      return false;
   if (dev->driver.version.major != 1 || dev->driver.version.minor < 12)
      return false;
   if (pan_arch(dev->props.gpu_id) < 10)
      return false;
   const unsigned core_count = util_bitcount64(dev->props.shader_present);
   if (!core_count)
      return false;
   const unsigned va_bits = MMU_FEATURES_VA_BITS(dev->props.mmu_features);
   if (va_bits < 40 || va_bits > 48)
      return false;
   return pan_get_model(dev->props.gpu_id, dev->props.gpu_variant,
                        core_count, dev->props.gpu_features) != NULL;
}

struct pan_kmod_dev *
kbase_kmod_dev_reopen(const struct pan_kmod_dev *physical, uint32_t flags,
                      const struct pan_kmod_allocator *allocator)
{
   if (!physical || physical->ops != &kbase_kmod_ops || !allocator ||
       (flags & ~(PAN_KMOD_DEV_FLAG_OWNS_FD |
                  PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL))) {
      errno = EINVAL;
      return NULL;
   }

   char path[64];
   int length = snprintf(path, sizeof(path), "/proc/self/fd/%d", physical->fd);
   if (length < 0 || (size_t)length >= sizeof(path)) {
      errno = EINVAL;
      return NULL;
   }

   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return NULL;

   flags |= physical->flags;
   flags &= ~PAN_KMOD_DEV_FLAG_OWNS_FD;
   flags |= PAN_KMOD_DEV_FLAG_OWNS_FD;
   struct pan_kmod_dev *dev = kbase_kmod_dev_create(fd, flags, allocator);
   if (!dev) {
      int error = errno;
      close(fd);
      errno = error;
   }
   return dev;
}

uint64_t
kbase_kmod_bo_gpu_va(struct pan_kmod_bo *bo)
{
   if (!bo || bo->dev->ops != &kbase_kmod_ops)
      return 0;
   return container_of(bo, struct kbase_kmod_bo, base)->gpu_va;
}

int
kbase_kmod_bo_dmabuf_fd(struct pan_kmod_bo *bo)
{
   if (!bo || bo->dev->ops != &kbase_kmod_ops)
      return -1;
   return container_of(bo, struct kbase_kmod_bo, base)->dmabuf_fd;
}

/* Cache maintenance on a BO.
 *
 * NO_MMAP normally means "no CPU mapping to touch", so syncing is pointless.
 * Imported dma-buf BOs are the exception: they are NO_MMAP because the kernel
 * refuses CPU faults on them, yet they still own a CPU mapping that the
 * exporter can maintain.  The kernel's MEM_SYNC takes the user address and
 * calls dma_buf_begin_cpu_access()/end_cpu_access() with it; it never
 * dereferences it.  Treat the imported case as syncable so callers can
 * invalidate the CPU cache before reading data the GPU wrote.
 */
int
kbase_kmod_bo_sync(struct pan_kmod_bo *bo, uint64_t offset, uint64_t size,
                    enum pan_kmod_bo_sync_type type)
{
   if (!bo || bo->dev->ops != &kbase_kmod_ops || !size ||
       offset > bo->size || size > bo->size - offset ||
       (type != PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH &&
        type != PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE)) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_kmod_bo *kbo = container_of(bo, struct kbase_kmod_bo, base);
   /* A NO_MMAP BO that is not imported has no mapping at all. */
   if ((bo->flags & PAN_KMOD_BO_FLAG_NO_MMAP) &&
       !(bo->flags & PAN_KMOD_BO_FLAG_IMPORTED)) {
      errno = EINVAL;
      return -1;
   }
   void *cpu_ptr = kbo->dmabuf_cpu ? kbo->dmabuf_cpu : kbo->cpu_ptr;
   if (!cpu_ptr) {
      errno = EINVAL;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   struct kbase_kmod_dev *dev =
      container_of(bo->dev, struct kbase_kmod_dev, base);
   if (dev->virtio) {
      if (kbo->virtio_shadow_cpu) {
         if (bo->flags & PAN_KMOD_BO_FLAG_CSF_EVENT)
            return kbase_virtio_event_io(dev->virtio, kbo->virtio_host_bo_id,
                                         offset, (uint8_t *)cpu_ptr + offset, size,
                                         type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
         return kbase_virtio_bo_write(dev->virtio, kbo->virtio_host_bo_id,
                                      offset, (uint8_t *)cpu_ptr + offset, size);
      }
      kbase_virtio_sync_cpu_range(dev->virtio, cpu_ptr, offset, size,
                                  type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
      return 0;
   }
#endif
   struct kbase_ioctl_mem_sync req = {
      .handle = kbo->gpu_va,
      .user_addr = (uintptr_t)cpu_ptr + offset,
      .size = size,
      .type = type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH ?
                 BASE_SYNCSET_OP_MSYNC : BASE_SYNCSET_OP_CSYNC,
   };
   return ioctl(bo->dev->fd, KBASE_IOCTL_MEM_SYNC, &req);
}

static int
kbase_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev)
{
#ifdef HAVE_KBASE_VDRM
   struct kbase_kmod_dev *kdev = container_of(dev, struct kbase_kmod_dev, base);
   if (kdev->virtio) {
      util_dynarray_foreach(&dev->pending_bo_syncs.array,
                            struct pan_kmod_deferred_bo_sync, sync) {
         struct kbase_kmod_bo *bo =
            container_of(sync->bo, struct kbase_kmod_bo, base);
         if (sync->start > sync->bo->size || sync->size > sync->bo->size - sync->start) {
            errno = EINVAL;
            return -1;
         }
         void *cpu_ptr = bo->dmabuf_cpu ? bo->dmabuf_cpu : bo->cpu_ptr;
         if (!cpu_ptr)
            continue;
         if (bo->virtio_shadow_cpu) {
            if (kbase_kmod_bo_sync(sync->bo, sync->start, sync->size, sync->type) < 0)
               return -1;
         } else {
            kbase_virtio_sync_cpu_range(kdev->virtio, cpu_ptr, sync->start, sync->size,
                                        sync->type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
         }
      }
      return 0;
   }
#endif
   util_dynarray_foreach(&dev->pending_bo_syncs.array,
                         struct pan_kmod_deferred_bo_sync, sync) {
      struct kbase_kmod_bo *bo =
         container_of(sync->bo, struct kbase_kmod_bo, base);
      if (sync->start > sync->bo->size || sync->size > sync->bo->size - sync->start) {
         errno = EINVAL;
         return -1;
      }
      struct kbase_ioctl_mem_sync req = {
         .handle = bo->gpu_va,
         .user_addr = (uintptr_t)(bo->dmabuf_cpu ? bo->dmabuf_cpu : bo->cpu_ptr) +
                      sync->start,
         .size = sync->size,
         .type = sync->type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH ?
                    BASE_SYNCSET_OP_MSYNC : BASE_SYNCSET_OP_CSYNC,
      };
      if (ioctl(dev->fd, KBASE_IOCTL_MEM_SYNC, &req))
         return -1;
   }
   return 0;
}

int
kbase_kmod_jit_init(struct pan_kmod_dev *base, uint64_t va_pages,
                    uint64_t phys_pages, uint32_t max_allocations)
{
   if (!base || base->ops != &kbase_kmod_ops || !va_pages || !phys_pages ||
       max_allocations < 1 || max_allocations > UINT8_MAX) {
      errno = EINVAL;
      return -1;
   }
   unsigned bits = MMU_FEATURES_VA_BITS(base->props.mmu_features);
   if (va_pages > ((1ull << bits) / KBASE_PAGE_SIZE) || phys_pages > va_pages) {
      errno = EINVAL;
      return -1;
   }

   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
   simple_mtx_lock(&dev->jit_lock);
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio) {
      /* Host vkbase_ctx_create already ran KBASE_IOCTL_MEM_JIT_INIT. */
      dev->jit_va_pages = va_pages;
      dev->jit_phys_pages = phys_pages;
      dev->jit_max_allocations = max_allocations;
      dev->jit_initialized = true;
      simple_mtx_unlock(&dev->jit_lock);
      return 0;
   }
#endif
   if (dev->jit_initialized) {
      bool identical = dev->jit_va_pages == va_pages &&
                       dev->jit_phys_pages == phys_pages &&
                       dev->jit_max_allocations == max_allocations;
      simple_mtx_unlock(&dev->jit_lock);
      if (!identical)
         errno = EINVAL;
      return identical ? 0 : -1;
   }

   struct kbase_ioctl_mem_jit_init req = {
      .va_pages = va_pages,
      .max_allocations = max_allocations,
      .group_id = 0,
      .trim_level = 0,
      .phys_pages = phys_pages,
   };
   if (ioctl(base->fd, KBASE_IOCTL_MEM_JIT_INIT, &req)) {
      simple_mtx_unlock(&dev->jit_lock);
      return -1;
   }
   dev->jit_va_pages = va_pages;
   dev->jit_phys_pages = phys_pages;
   dev->jit_max_allocations = max_allocations;
   dev->jit_initialized = true;
   simple_mtx_unlock(&dev->jit_lock);
   return 0;
}

struct kbase_kmod_heap *
kbase_kmod_heap_create(struct pan_kmod_dev *base, struct pan_kmod_vm *vm,
                       uint32_t chunk_size, uint32_t initial_chunks,
                       uint32_t max_chunks, uint32_t target_in_flight,
                       uint32_t memory_group, bool with_buf_desc)
{
   if (!base || base->ops != &kbase_kmod_ops || chunk_size < KBASE_PAGE_SIZE ||
       (chunk_size & (KBASE_PAGE_SIZE - 1)) || !initial_chunks || !max_chunks ||
       initial_chunks > max_chunks || !target_in_flight || target_in_flight > UINT16_MAX ||
       memory_group > UINT8_MAX || (uint64_t)chunk_size * max_chunks > UINT32_MAX) {
      errno = EINVAL;
      return NULL;
   }
   struct kbase_kmod_dev *dev = container_of(base, struct kbase_kmod_dev, base);
   if (!dev->jit_initialized) {
      errno = EINVAL;
      return NULL;
   }

   struct kbase_kmod_heap *heap = pan_kmod_dev_alloc(base, sizeof(*heap));
   if (!heap) {
      errno = ENOMEM;
      return NULL;
   }
#ifdef HAVE_KBASE_VDRM
   if (dev->virtio) {
      uint64_t buf_desc_va = 0;
      if (with_buf_desc) {
         heap->buf_desc_bo = kbase_kmod_bo_alloc(base, vm, 64 * 1024,
                                                 PAN_KMOD_BO_FLAG_WB_MMAP);
         if (!heap->buf_desc_bo) {
            pan_kmod_dev_free(base, heap);
            return NULL;
         }
         buf_desc_va = kbase_kmod_bo_gpu_va(heap->buf_desc_bo);
      }
      if (kbase_virtio_heap_create(dev->virtio, chunk_size, initial_chunks,
                                   max_chunks, target_in_flight, memory_group,
                                   with_buf_desc, buf_desc_va,
                                   &heap->virtio_heap_id,
                                   &heap->context, &heap->first_chunk) < 0) {
         if (heap->buf_desc_bo)
            pan_kmod_bo_put(heap->buf_desc_bo);
         pan_kmod_dev_free(base, heap);
         return NULL;
      }
      heap->dev = dev;
      return heap;
   }
#endif
   if (with_buf_desc) {
      /* 分块堆的缓冲描述符区域：固件往里写囤积分块、内核回收时读它
       * （kbasep_is_buffer_descriptor_region_suitable 要求：CPU_RD、非收缩、
       * 非 PF_GROW、NATIVE、全后备 —— 默认旗标 + WB_MMAP 即满足）。
       * 64 KiB 足够 552 块 × 32 B。 */
      heap->buf_desc_bo = kbase_kmod_bo_alloc(base, vm, 64 * 1024,
                                              PAN_KMOD_BO_FLAG_WB_MMAP);
      if (!heap->buf_desc_bo) {
         int error = errno;
         pan_kmod_dev_free(base, heap);
         errno = error;
         return NULL;
      }
   }
   uint64_t gpu_heap_va = 0, first_chunk_va = 0;
   if (with_buf_desc) {
      union kbase_ioctl_cs_tiler_heap_init_v2 req = {
         .in = {
            .chunk_size = chunk_size,
            .initial_chunks = initial_chunks,
            .max_chunks = max_chunks,
            .target_in_flight = target_in_flight,
            .group_id = memory_group,
            .buf_desc_va = kbase_kmod_bo_gpu_va(heap->buf_desc_bo),
         },
      };
      if (ioctl(base->fd, KBASE_IOCTL_CS_TILER_HEAP_INIT_V2, &req) == 0) {
         gpu_heap_va = req.out.gpu_heap_va;
         first_chunk_va = req.out.first_chunk_va;
      } else if (errno == ENOTTY) {
         pan_kmod_bo_put(heap->buf_desc_bo);
         heap->buf_desc_bo = NULL;
         with_buf_desc = false;
      } else {
         int error = errno;
         pan_kmod_bo_put(heap->buf_desc_bo);
         pan_kmod_dev_free(base, heap);
         errno = error;
         return NULL;
      }
   }
   if (!with_buf_desc) {
      union kbase_ioctl_cs_tiler_heap_init req = {
         .in = {
            .chunk_size = chunk_size,
            .initial_chunks = initial_chunks,
            .max_chunks = max_chunks,
            .target_in_flight = target_in_flight,
            .group_id = memory_group,
         },
      };
      if (ioctl(base->fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &req)) {
         int error = errno;
         pan_kmod_dev_free(base, heap);
         errno = error;
         return NULL;
      }
      gpu_heap_va = req.out.gpu_heap_va;
      first_chunk_va = req.out.first_chunk_va;
   }
   uint64_t context = gpu_heap_va;
   uint64_t first_chunk = first_chunk_va;
   /* The heap context VA is not page aligned and must not be required to be.
    * kbase hands out a slot inside a shared context pool, spaced by
    * HEAP_CTX_SIZE (32) rounded up to the GPU cache line, so the second and
    * later heaps in a context land on non-page offsets. Only the chunk
    * address, which is a real mapping, has to be page aligned.
    */
   if (!context || !first_chunk || (first_chunk & (KBASE_PAGE_SIZE - 1)) ||
       first_chunk > UINT64_MAX - chunk_size) {
      int error = EINVAL;
      struct kbase_ioctl_cs_tiler_heap_term term_req = {.gpu_heap_va = context};
      ioctl(base->fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &term_req);
      if (heap->buf_desc_bo)
         pan_kmod_bo_put(heap->buf_desc_bo);
      pan_kmod_dev_free(base, heap);
      errno = error;
      return NULL;
   }

   heap->dev = dev;
   heap->context = context;
   heap->first_chunk = first_chunk;
   return heap;
}

int
kbase_kmod_heap_destroy(struct kbase_kmod_heap *heap)
{
   if (!heap) {
      errno = EINVAL;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   if (heap->dev->virtio) {
      if (kbase_virtio_heap_destroy(heap->dev->virtio, heap->virtio_heap_id))
         return -1;
      if (heap->buf_desc_bo)
         pan_kmod_bo_put(heap->buf_desc_bo);
      pan_kmod_dev_free(&heap->dev->base, heap);
      return 0;
   }
#endif
   struct kbase_ioctl_cs_tiler_heap_term req = {.gpu_heap_va = heap->context};
   if (ioctl(heap->dev->base.fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &req))
      return -1;
   if (heap->buf_desc_bo)
      pan_kmod_bo_put(heap->buf_desc_bo);
   pan_kmod_dev_free(&heap->dev->base, heap);
   return 0;
}

uint64_t
kbase_kmod_heap_context(struct kbase_kmod_heap *heap)
{
   return heap ? heap->context : 0;
}

uint64_t
kbase_kmod_heap_first_chunk(struct kbase_kmod_heap *heap)
{
   return heap ? heap->first_chunk : 0;
}

struct kbase_kmod_alias *
kbase_kmod_alias_create(struct pan_kmod_bo *base, uint64_t size, uint32_t count)
{
   if (!base || base->dev->ops != &kbase_kmod_ops || !size ||
       (size & (KBASE_PAGE_SIZE - 1)) || !count || count > 4 ||
       size > base->size || size > (1ull << 32) / count || size > SIZE_MAX / count ||
       (base->flags & (PAN_KMOD_BO_FLAG_GPU_UNCACHED | PAN_KMOD_BO_FLAG_EXECUTABLE |
                       PAN_KMOD_BO_FLAG_CSF_EVENT | PAN_KMOD_BO_FLAG_NO_MMAP))) {
      errno = EINVAL;
      return NULL;
   }
#ifdef HAVE_KBASE_VDRM
   {
      struct kbase_kmod_dev *kdev =
         container_of(base->dev, struct kbase_kmod_dev, base);
      if (kdev->virtio) {
         struct kbase_kmod_alias *alias =
            pan_kmod_dev_alloc(base->dev, sizeof(*alias));
         if (!alias) {
            errno = ENOMEM;
            return NULL;
         }
         /* Prefer real Host KBASE_IOCTL_MEM_ALIAS so render_desc_ringbuf
          * wraparound aliases identical physical pages inside one 4 GiB window. */
         if (kdev->virtio->caps & VKBASE_CAP_MEM_ALIAS) {
            uint32_t alias_bo_id = 0;
            uint64_t alias_va = 0;
            if (kbase_virtio_bo_alias_create(kdev->virtio, size, count,
                                             kdev->gpu_mem_group,
                                             &alias_bo_id, &alias_va) == 0) {
               alias->bo = pan_kmod_bo_get(base);
               alias->virtio_bo = NULL;
               alias->virtio_alias_bo_id = alias_bo_id;
               alias->gpu_va = alias_va;
               alias->size = size * count;
               alias->mapping = NULL;
               return alias;
            }
         }
         int error = (kdev->virtio->caps & VKBASE_CAP_MEM_ALIAS) ? errno : ENOTSUP;
         pan_kmod_dev_free(base->dev, alias);
         errno = error;
         return NULL;
      }
   }
#endif
   struct kbase_kmod_bo *bo = container_of(base, struct kbase_kmod_bo, base);
   if (!(bo->memory_flags & BASE_MEM_SAME_VA)) {
      errno = EINVAL;
      return NULL;
   }
   struct kbase_kmod_alias *alias = pan_kmod_dev_alloc(base->dev, sizeof(*alias));
   if (!alias) {
      errno = ENOMEM;
      return NULL;
   }
   struct base_mem_aliasing_info entries[4] = {0};
   for (uint32_t i = 0; i < count; i++) {
      entries[i].handle = bo->gpu_va;
      entries[i].offset = 0;
      entries[i].length = size / KBASE_PAGE_SIZE;
   }
   size_t total = size * count;
   for (unsigned attempt = 0; attempt < 16; attempt++) {
      union kbase_ioctl_mem_alias req = {
         .in = {
            .flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                     BASE_MEM_PROT_CPU_RD |
                     ((bo->memory_flags & BASE_MEM_COHERENT_SYSTEM)
                         ? BASE_MEM_COHERENT_SYSTEM
                         : 0),
            .stride = size / KBASE_PAGE_SIZE,
            .nents = count,
            .aliasing_info = (uintptr_t)entries,
         },
      };
      if (ioctl(base->dev->fd, KBASE_IOCTL_MEM_ALIAS, &req))
         goto fail;
      uint64_t cookie = req.out.gpu_va;
      bool valid = cookie && cookie <= INT64_MAX &&
                   !(cookie & (KBASE_PAGE_SIZE - 1)) &&
                   req.out.va_pages == total / KBASE_PAGE_SIZE &&
                   (req.out.flags & BASE_MEM_NEED_MMAP) &&
                   !(req.out.flags & (BASE_MEM_UNCACHED_GPU | BASE_MEM_PROT_GPU_EX));
      if (!valid) {
         struct kbase_kmod_dev *kdev = container_of(base->dev, struct kbase_kmod_dev, base);
         kdev->alias_cleanup_uncertain = true;
         errno = EINVAL;
         goto fail;
      }
      void *mapping = mmap(NULL, total, PROT_READ, MAP_SHARED, base->dev->fd, cookie);
      if (mapping == MAP_FAILED) {
         int error = errno;
         struct kbase_ioctl_mem_free free_req = {.gpu_addr = cookie};
         ioctl(base->dev->fd, KBASE_IOCTL_MEM_FREE, &free_req);
         errno = error;
         goto fail;
      }
      uintptr_t start = (uintptr_t)mapping;
      if (start && start <= UINTPTR_MAX - (total - 1) &&
          (start >> 32) == ((start + total - 1) >> 32)) {
         alias->bo = pan_kmod_bo_get(base);
         alias->gpu_va = start;
         alias->size = total;
         alias->mapping = mapping;
         return alias;
      }
      if (munmap(mapping, total)) {
         struct kbase_kmod_dev *kdev = container_of(base->dev, struct kbase_kmod_dev, base);
         kdev->alias_cleanup_uncertain = true;
         errno = EIO;
         goto fail;
      }
   }
   errno = ENOSPC;
fail: {
      int error = errno;
      pan_kmod_dev_free(base->dev, alias);
      errno = error;
      return NULL;
   }
}

int
kbase_kmod_alias_destroy(struct kbase_kmod_alias *alias)
{
   if (!alias) {
      errno = EINVAL;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   if (alias->virtio_alias_bo_id || alias->virtio_bo) {
      struct pan_kmod_dev *dev = alias->bo->dev;
      struct kbase_kmod_dev *kdev =
         container_of(dev, struct kbase_kmod_dev, base);
      if (alias->virtio_alias_bo_id && kdev->virtio)
         kbase_virtio_bo_free_id(kdev->virtio, alias->virtio_alias_bo_id);
      if (alias->virtio_bo)
         pan_kmod_bo_put(alias->virtio_bo);
      pan_kmod_bo_put(alias->bo);
      pan_kmod_dev_free(dev, alias);
      return 0;
   }
#endif
   if (munmap(alias->mapping, alias->size))
      return -1;
   struct pan_kmod_dev *dev = alias->bo->dev;
   pan_kmod_bo_put(alias->bo);
   pan_kmod_dev_free(dev, alias);
   return 0;
}

int
kbase_kmod_get_timestamp(const struct pan_kmod_dev *dev, uint64_t *timestamp)
{
   if (!dev || dev->ops != &kbase_kmod_ops || !timestamp) {
      errno = EINVAL;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   const struct kbase_kmod_dev *kdev =
      container_of(dev, const struct kbase_kmod_dev, base);
   if (kdev->virtio) {
      int ret = kbase_virtio_get_timeinfo(kdev->virtio,
                                          BASE_TIMEINFO_TIMESTAMP_FLAG,
                                          NULL, NULL, timestamp, NULL);
      if (ret < 0) {
         errno = -ret;
         return -1;
      }
      return 0;
   }
#endif
   union kbase_ioctl_get_cpu_gpu_timeinfo ti = {
      .in.request_flags = BASE_TIMEINFO_TIMESTAMP_FLAG,
   };
   if (ioctl(dev->fd, KBASE_IOCTL_GET_CPU_GPU_TIMEINFO, &ti) != 0)
      return -1;
   *timestamp = ti.out.timestamp;
   return 0;
}

int
kbase_kmod_bind_scanout(struct pan_kmod_bo *bo,
                        uint32_t width, uint32_t height,
                        uint32_t stride, uint32_t fourcc,
                        uint64_t modifier)
{
   if (!bo || !bo->dev || bo->dev->ops != &kbase_kmod_ops)
      return 0;
#ifdef HAVE_KBASE_VDRM
   struct kbase_kmod_dev *kdev =
      container_of(bo->dev, struct kbase_kmod_dev, base);
   struct kbase_kmod_bo *kbo =
      container_of(bo, struct kbase_kmod_bo, base);
   if (kdev->virtio && kbo->virtio_is_dma_heap &&
       kbo->virtio_host_bo_id && kbo->virtio_res_id) {
      return kbase_virtio_scanout_bind(kdev->virtio, kbo->virtio_host_bo_id,
                                       kbo->virtio_res_id, width, height,
                                       stride, fourcc, modifier);
   }
#else
   (void)width;
   (void)height;
   (void)stride;
   (void)fourcc;
   (void)modifier;
#endif
   return 0;
}

uint64_t
kbase_kmod_alias_gpu_va(struct kbase_kmod_alias *alias)
{
   return alias ? alias->gpu_va : 0;
}

bool
kbase_kmod_alias_cleanup_uncertain(const struct pan_kmod_dev *dev)
{
   if (!dev || dev->ops != &kbase_kmod_ops)
      return false;
   const struct kbase_kmod_dev *kdev =
      container_of(dev, const struct kbase_kmod_dev, base);
   return kdev->alias_cleanup_uncertain;
}

static struct pan_kmod_vm *
kbase_kmod_vm_create(struct pan_kmod_dev *dev, uint32_t flags,
                      uint64_t va_start, uint64_t va_range)
{
   if (flags != PAN_KMOD_VM_FLAG_AUTO_VA || va_start || va_range) {
      errno = ENOTSUP;
      return NULL;
   }
   struct pan_kmod_vm *vm = pan_kmod_dev_alloc(dev, sizeof(*vm));
   if (!vm) {
      errno = ENOMEM;
      return NULL;
   }
   pan_kmod_vm_init(vm, dev, 0, flags);
   return vm;
}

static void
kbase_kmod_vm_destroy(struct pan_kmod_vm *vm)
{
   struct kbase_kmod_dev *dev =
      container_of(vm->dev, struct kbase_kmod_dev, base);
   kbase_bo_cache_purge(dev, vm);
   pan_kmod_vm_cleanup(vm);
   pan_kmod_dev_free(vm->dev, vm);
}

static int
kbase_kmod_vm_bind(struct pan_kmod_vm *vm, enum pan_kmod_vm_op_mode mode,
                    struct pan_kmod_vm_op *ops, uint32_t count)
{
   if (mode != PAN_KMOD_VM_OP_MODE_IMMEDIATE) {
      errno = ENOTSUP;
      return -1;
   }
   if (count && !ops) {
      errno = EINVAL;
      return -1;
   }
   for (unsigned i = 0; i < count; i++) {
      struct pan_kmod_vm_op *op = &ops[i];
      if (pan_kmod_vm_op_check(vm, mode, op) || op->signal.count ||
          op->wait.count || op->flags) {
         errno = ENOTSUP;
         return -1;
      }
      if (!op->va.size || (op->va.size & (KBASE_PAGE_SIZE - 1))) {
         errno = EINVAL;
         return -1;
      }
      if (op->type == PAN_KMOD_VM_OP_TYPE_MAP) {
         struct pan_kmod_bo *bo = op->map.bo;
         if (!bo || bo->dev != vm->dev ||
             (bo->exclusive_vm && bo->exclusive_vm != vm) ||
             op->map.bo_offset < 0 ||
             ((uint64_t)op->map.bo_offset & (KBASE_PAGE_SIZE - 1)) ||
             (uint64_t)op->map.bo_offset > bo->size ||
             op->va.size > bo->size - op->map.bo_offset) {
            errno = EINVAL;
            return -1;
         }
      } else if (op->type == PAN_KMOD_VM_OP_TYPE_UNMAP) {
         unsigned bits = MMU_FEATURES_VA_BITS(vm->dev->props.mmu_features);
         if (!op->va.start || (op->va.start & (KBASE_PAGE_SIZE - 1)) ||
             op->va.start >= (1ull << bits) ||
             op->va.size > (1ull << bits) - op->va.start) {
            errno = EINVAL;
            return -1;
         }
      } else {
         errno = ENOTSUP;
         return -1;
      }
   }
   for (unsigned i = 0; i < count; i++) {
      if (ops[i].type == PAN_KMOD_VM_OP_TYPE_MAP) {
         struct kbase_kmod_bo *bo =
            container_of(ops[i].map.bo, struct kbase_kmod_bo, base);
         ops[i].va.start = bo->gpu_va + ops[i].map.bo_offset;
      }
   }
   return 0;
}

static uint64_t
kbase_kmod_query_timestamp(UNUSED const struct pan_kmod_dev *dev)
{
#if defined(__aarch64__)
   uint64_t val = 0;
   __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(val));
   return val;
#else
   errno = ENOTSUP;
   return 0;
#endif
}

static struct pan_kmod_perf_session *
kbase_kmod_perf_create(UNUSED struct pan_kmod_dev *dev)
{
   errno = ENOTSUP;
   return NULL;
}

struct kbase_virtio_dev *
kbase_kmod_dev_virtio(const struct pan_kmod_dev *base)
{
#ifdef HAVE_KBASE_VDRM
   if (!base || base->ops != &kbase_kmod_ops)
      return NULL;
   const struct kbase_kmod_dev *dev =
      container_of(base, const struct kbase_kmod_dev, base);
   return dev->virtio;
#else
   (void)base;
   return NULL;
#endif
}

uint64_t
kbase_kmod_dev_virtio_arena_size(const struct pan_kmod_dev *base)
{
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(base);
   if (vdev)
      return vdev->arena_size;
#else
   (void)base;
#endif
   return 0;
}

uint64_t
kbase_kmod_dev_virtio_vram_size(const struct pan_kmod_dev *base)
{
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(base);
   if (vdev)
      return vdev->vram_size;
#else
   (void)base;
#endif
   return 0;
}

int
kbase_kmod_export_sync_file(const struct pan_kmod_dev *base,
                            const uint64_t *seqno_vas,
                            const uint64_t *targets,
                            uint32_t count,
                            int *out_fence_fd)
{
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(base);
   if (vdev)
      return kbase_virtio_export_sync_file(vdev, seqno_vas, targets, count,
                                           out_fence_fd);
#endif
   (void)base;
   (void)seqno_vas;
   (void)targets;
   (void)count;
   (void)out_fence_fd;
   errno = ENOTSUP;
   return -1;
}

const struct pan_kmod_ops kbase_kmod_ops = {
   .dev_create = kbase_kmod_dev_create,
   .dev_destroy = kbase_kmod_dev_destroy,
   .dev_query_user_va_range = kbase_kmod_dev_query_user_va_range,
   .bo_alloc = kbase_kmod_bo_alloc,
   .bo_free = kbase_kmod_bo_free,
   .bo_import = kbase_kmod_bo_import,
   .bo_export = kbase_kmod_bo_export,
   .bo_mmap = kbase_kmod_bo_mmap,
   .bo_munmap = kbase_kmod_bo_munmap,
   .flush_bo_map_syncs = kbase_kmod_flush_bo_map_syncs,
   .bo_wait = kbase_kmod_bo_wait,
   .vm_create = kbase_kmod_vm_create,
   .vm_destroy = kbase_kmod_vm_destroy,
   .vm_bind = kbase_kmod_vm_bind,
   .query_timestamp = kbase_kmod_query_timestamp,
   .perf_create = kbase_kmod_perf_create,
};
