/*
 * Copyright © 2026 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include "c11/threads.h"
#include <unistd.h>

#include "drm-uapi/mali_kbase_ioctl.h"
#include "drm-uapi/panthor_drm.h"
#include "kbase_csf.h"
#include "kbase_kmod.h"
#include "pan_kmod.h"
#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_atomic.h"
#ifdef HAVE_KBASE_VDRM
#include "virtio/kbase_virtio.h"
#endif

#define CSF_PAGE_SIZE 4096u
#define CSF_MAX_GROUPS 256u
#define CSF_MAX_STREAMS 65536u
#define CSF_MAX_RING_SIZE (1024u * 1024u)
#define CSF_MAX_PUBLISH 64u
#define CSF_SEQNO_SIZE 4096u
#define CSF_EVENT_SIZE 64u

struct kbase_csf_context {
   atomic_uint refs;
   atomic_bool cancelled;
   atomic_bool lost;
   /* Set once a group-create layout is rejected with ENOTTY, so later groups
    * skip it instead of re-probing on every creation. */
   atomic_bool csg_create_current_unsupported;
   atomic_bool csg_create_112_unsupported;
   atomic_bool csg_create_118_unsupported;
   atomic_uint_least64_t last_status_poll_ns;
   mtx_t lock;
   mtx_t reader_lock;
   struct pan_kmod_dev *dev;
   struct pan_kmod_vm *vm;
   void *reg_page;
   struct kbase_csf_caps caps;
};

/* A queue group shared by several command streams (single-CSG layout).
 * It does not own a context reference: every queue created in the group
 * holds both a group reference and its own context reference, so the last
 * group reference is always dropped while the context is still alive. */
struct kbase_csf_group {
   struct kbase_csf_context *ctx;
   atomic_uint refs;
   uint32_t stream_count;
   uint8_t handle;
#ifdef HAVE_KBASE_VDRM
   uint32_t virtio_csg_id;
#endif
};

struct kbase_csf_queue {
   atomic_uint refs;
   atomic_bool cancelled;
   struct kbase_csf_context *ctx;
#ifdef HAVE_KBASE_VDRM
   uint32_t virtio_queue_id;
   uint32_t virtio_owned_csg_id;
#endif
   /* Shared group this queue is bound to, or NULL when the queue owns its
    * own group (group_valid/group_handle below). */
   struct kbase_csf_group *group;
   struct pan_kmod_bo *ring;
   struct pan_kmod_bo *seqno;
   void *user_io;
   void *ring_map;
   void *seqno_map;
   volatile uint64_t *insert;
   volatile uint64_t *extract;
   volatile uint32_t *active;
   uint64_t ring_va;
   uint64_t seqno_va;
   uint64_t prepared_insert;
   uint64_t prepared_target;
   uint64_t published_insert;
   atomic_uint_least64_t published_target;
   uint8_t group_handle;
   uint8_t group_valid;
   uint8_t queue_registered;
   uint8_t quarantined;
   /* Read-only diagnostics (PANVK_KBASE_DIAG_CSF): last CPU write into the
    * ring and its timestamp, so publish can report the exact range it flushed. */
   uint64_t diag_write_off;
   uint64_t diag_write_size;
   uint64_t diag_write_ns;
   uint64_t diag_write_seq;
};

static void diag_ring_alloc(const struct kbase_csf_queue *q);
static void group_unref_locked(struct kbase_csf_group *group);

static bool
ctx_is_lost(struct kbase_csf_context *ctx)
{
   return atomic_load_explicit(&ctx->lost, memory_order_acquire) ||
          atomic_load_explicit(&ctx->cancelled, memory_order_acquire);
}

static void
ctx_mark_lost(struct kbase_csf_context *ctx)
{
   atomic_store_explicit(&ctx->lost, true, memory_order_release);
}

static int
csf_ioctl(struct kbase_csf_context *ctx, unsigned long request, void *arg)
{
   return ioctl(ctx->dev->fd, request, arg);
}

int
kbase_csf_event_signal(struct kbase_csf_context *ctx)
{
#ifdef HAVE_KBASE_VDRM
   if (ctx && ctx->dev) {
      struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
      if (vdev)
         return kbase_virtio_event_signal(vdev);
   }
#endif
   return csf_ioctl(ctx, KBASE_IOCTL_CS_EVENT_SIGNAL, NULL);
}

static void
context_destroy(struct kbase_csf_context *ctx)
{
   if (ctx->reg_page && ctx->reg_page != MAP_FAILED)
      munmap(ctx->reg_page, CSF_PAGE_SIZE);
   if (ctx->vm)
      pan_kmod_vm_destroy(ctx->vm);
   if (ctx->dev)
      pan_kmod_dev_destroy(ctx->dev);
   mtx_destroy(&ctx->reader_lock);
   mtx_destroy(&ctx->lock);
   free(ctx);
}

struct kbase_csf_context *
kbase_csf_context_create(struct pan_kmod_dev *dev)
{
   if (!dev || !kbase_kmod_is_csf(dev)) {
      errno = EINVAL;
      return NULL;
   }

   struct kbase_csf_context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return NULL;
   atomic_init(&ctx->refs, 1);
   atomic_init(&ctx->cancelled, false);
   atomic_init(&ctx->lost, false);
   atomic_init(&ctx->csg_create_current_unsupported, false);
   atomic_init(&ctx->csg_create_112_unsupported, false);
   atomic_init(&ctx->csg_create_118_unsupported, false);
   atomic_init(&ctx->last_status_poll_ns, 0);
   if (mtx_init(&ctx->lock, mtx_plain) != thrd_success) {
      free(ctx);
      errno = ENOMEM;
      return NULL;
   }
   if (mtx_init(&ctx->reader_lock, mtx_plain) != thrd_success) {
      mtx_destroy(&ctx->lock);
      free(ctx);
      errno = ENOMEM;
      return NULL;
   }
   ctx->dev = dev;

   ctx->vm = pan_kmod_vm_create(dev, PAN_KMOD_VM_FLAG_AUTO_VA, 0, 0);
   if (!ctx->vm)
      goto fail;

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(dev);
   if (vdev) {
      ctx->caps = (struct kbase_csf_caps){
         .version = vdev->csf_version,
         .features = vdev->csf_features,
         .group_count = vdev->csf_group_count,
         .streams_per_group = vdev->csf_streams_per_group,
         .stream_features = vdev->csf_stream_features,
         .instr_features = vdev->csf_instr_features,
      };
      return ctx;
   }
#endif

   union kbase_ioctl_cs_get_glb_iface req = {0};
   if (csf_ioctl(ctx, KBASE_IOCTL_CS_GET_GLB_IFACE, &req))
      goto fail;
   uint32_t groups = req.out.group_num;
   uint32_t total_streams = req.out.total_stream_num;
   if (!groups || groups > CSF_MAX_GROUPS || !total_streams ||
       total_streams > CSF_MAX_STREAMS) {
      errno = EPROTO;
      goto fail;
   }

   struct basep_cs_group_control *group_controls =
      calloc(groups, sizeof(*group_controls));
   struct basep_cs_stream_control *stream_controls =
      calloc(total_streams, sizeof(*stream_controls));
   if (!group_controls || !stream_controls) {
      free(group_controls);
      free(stream_controls);
      goto fail;
   }

   req = (union kbase_ioctl_cs_get_glb_iface){0};
   req.in.max_group_num = groups;
   req.in.max_total_stream_num = total_streams;
   req.in.groups_ptr = (uintptr_t)group_controls;
   req.in.streams_ptr = (uintptr_t)stream_controls;
   if (csf_ioctl(ctx, KBASE_IOCTL_CS_GET_GLB_IFACE, &req)) {
      free(group_controls);
      free(stream_controls);
      goto fail;
   }

   uint32_t returned_groups = req.out.group_num;
   uint32_t returned_streams = req.out.total_stream_num;
   bool valid = returned_groups == groups && returned_streams == total_streams;
   uint64_t stream_sum = 0;
   uint32_t max_streams = 0;
   for (uint32_t i = 0; valid && i < returned_groups; i++) {
      uint32_t n = group_controls[i].stream_num;
      if (!n || n > returned_streams || stream_sum + n > returned_streams) {
         valid = false;
         break;
      }
      stream_sum += n;
      max_streams = MAX2(max_streams, n);
   }
   if (stream_sum != returned_streams)
      valid = false;
   if (!valid) {
      free(group_controls);
      free(stream_controls);
      errno = EPROTO;
      goto fail;
   }

   uint32_t stream_features = stream_controls[0].features;
   for (uint32_t i = 1; i < returned_streams; i++) {
      if (stream_controls[i].features != stream_features) {
         free(group_controls);
         free(stream_controls);
         errno = ENOTSUP;
         goto fail;
      }
   }
   ctx->caps = (struct kbase_csf_caps){
      .version = req.out.glb_version,
      .features = req.out.features,
      .group_count = returned_groups,
      .streams_per_group = max_streams,
      .stream_features = stream_features,
      .instr_features = req.out.instr_features,
   };
   free(group_controls);
   free(stream_controls);

   ctx->reg_page = mmap(NULL, CSF_PAGE_SIZE, PROT_READ, MAP_SHARED, dev->fd,
                        BASEP_MEM_CSF_USER_REG_PAGE_HANDLE);
   if (ctx->reg_page == MAP_FAILED) {
      ctx->reg_page = NULL;
      goto fail;
   }
   return ctx;

fail: {
   int error = errno ? errno : EIO;
   ctx->dev = NULL;
   context_destroy(ctx);
   errno = error;
   return NULL;
}
}

void
kbase_csf_context_ref(struct kbase_csf_context *ctx)
{
   if (ctx)
      atomic_fetch_add_explicit(&ctx->refs, 1, memory_order_relaxed);
}

void
kbase_csf_context_unref(struct kbase_csf_context *ctx)
{
   if (ctx && atomic_fetch_sub_explicit(&ctx->refs, 1, memory_order_acq_rel) == 1)
      context_destroy(ctx);
}

void
kbase_csf_context_cancel(struct kbase_csf_context *ctx)
{
   if (ctx)
      atomic_store_explicit(&ctx->cancelled, true, memory_order_release);
}

const struct kbase_csf_caps *
kbase_csf_context_caps(struct kbase_csf_context *ctx)
{
   return ctx ? &ctx->caps : NULL;
}

uint32_t
kbase_csf_context_flush_id(struct kbase_csf_context *ctx)
{
#ifdef HAVE_KBASE_VDRM
   if (ctx && ctx->dev) {
      struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
      if (vdev)
         return 0;
   }
#endif
   return ctx && ctx->reg_page ?
      *(volatile uint32_t *)((uint8_t *)ctx->reg_page + CS_USER_REG_LATEST_FLUSH) : 0;
}

struct pan_kmod_dev *
kbase_csf_context_dev(struct kbase_csf_context *ctx)
{
   return ctx ? ctx->dev : NULL;
}

struct pan_kmod_vm *
kbase_csf_context_vm(struct kbase_csf_context *ctx)
{
   return ctx ? ctx->vm : NULL;
}

int
kbase_csf_context_get_csif(struct kbase_csf_context *ctx,
                           struct drm_panthor_csif_info *out)
{
   if (!ctx || !out) {
      errno = EINVAL;
      return -1;
   }

   uint32_t cs_slots = (ctx->caps.stream_features >> 8) & 0xff;

   if (!kbase_kmod_supports_panvk(ctx->dev) || cs_slots <= 3 || cs_slots > 16) {
      errno = ENOTSUP;
      return -1;
   }

   *out = (struct drm_panthor_csif_info){
      .csg_slot_count = ctx->caps.group_count,
      .cs_slot_count = ctx->caps.streams_per_group,
      .cs_reg_count = pan_arch(ctx->dev->props.gpu_id) >= 12 ? 128 : 96,
      .scoreboard_slot_count = cs_slots,
      .unpreserved_cs_reg_count = 4,
   };
   return 0;
}

static int check_notifications(struct kbase_csf_context *ctx);
static uint64_t monotonic_ns(void);

int
kbase_csf_context_status_fast(struct kbase_csf_context *ctx)
{
   if (!ctx) {
      errno = EINVAL;
      return -1;
   }
   if (atomic_load_explicit(&ctx->cancelled, memory_order_acquire)) {
      errno = ECANCELED;
      return -1;
   }
   if (atomic_load_explicit(&ctx->lost, memory_order_acquire)) {
      errno = EIO;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   if (kbase_kmod_dev_virtio(ctx->dev))
      return kbase_csf_context_status(ctx);
#endif
   uint64_t now = monotonic_ns();
   uint64_t last = atomic_load_explicit(&ctx->last_status_poll_ns,
                                        memory_order_relaxed);
   if (now && last && now - last < 5000000ull)
      return 0;
   atomic_store_explicit(&ctx->last_status_poll_ns, now, memory_order_relaxed);
   return kbase_csf_context_status(ctx);
}

int
kbase_csf_context_status(struct kbase_csf_context *ctx)
{
   if (!ctx) {
      errno = EINVAL;
      return -1;
   }
   if (atomic_load_explicit(&ctx->cancelled, memory_order_acquire)) {
      errno = ECANCELED;
      return -1;
   }
   if (atomic_load_explicit(&ctx->lost, memory_order_acquire)) {
      errno = EIO;
      return -1;
   }

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      if (kbase_virtio_context_status(vdev)) {
         ctx_mark_lost(ctx);
         return -1;
      }
      return 0;
   }
#endif

   if (mtx_trylock(&ctx->reader_lock) != thrd_success)
      return 0;

   struct pollfd pfd = {.fd = ctx->dev->fd, .events = POLLIN};
   int ret = ppoll(&pfd, 1, &(struct timespec){0}, NULL);
   if (ret < 0) {
      int error = errno;
      mtx_unlock(&ctx->reader_lock);
      if (error == EINTR)
         return 0;
      ctx_mark_lost(ctx);
      errno = error;
      return -1;
   }
   if (ret > 0) {
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
         mtx_unlock(&ctx->reader_lock);
         ctx_mark_lost(ctx);
         errno = EIO;
         return -1;
      }
      if (pfd.revents & POLLIN && check_notifications(ctx)) {
         int error = errno;
         mtx_unlock(&ctx->reader_lock);
         errno = error;
         return -1;
      }
   }
   mtx_unlock(&ctx->reader_lock);
   return 0;
}

static void
queue_release_storage(struct kbase_csf_queue *queue)
{
   if (queue->seqno_map)
      pan_kmod_bo_munmap(queue->seqno, queue->seqno_map, CSF_SEQNO_SIZE);
   if (queue->ring_map)
      pan_kmod_bo_munmap(queue->ring, queue->ring_map, queue->ring->size);
   if (queue->seqno)
      pan_kmod_bo_put(queue->seqno);
   if (queue->ring)
      pan_kmod_bo_put(queue->ring);
   queue->seqno = NULL;
   queue->ring = NULL;
}

static void
queue_destroy(struct kbase_csf_queue *queue)
{
   struct kbase_csf_context *ctx = queue->ctx;
   bool safe_to_release = !queue->quarantined;
   if (!safe_to_release) {
      queue->quarantined = 1;
      return;
   }
   if (kbase_csf_queue_stop(queue)) {
      queue->quarantined = 1;
      return;
   }
   if (queue->queue_registered || queue->group_valid || queue->user_io ||
       queue->group) {
      queue->quarantined = 1;
      return;
   }
   queue_release_storage(queue);
   kbase_csf_context_unref(ctx);
   free(queue);
}

void
kbase_csf_queue_ref(struct kbase_csf_queue *queue)
{
   if (queue)
      atomic_fetch_add_explicit(&queue->refs, 1, memory_order_relaxed);
}

void
kbase_csf_queue_unref(struct kbase_csf_queue *queue)
{
   if (queue && atomic_fetch_sub_explicit(&queue->refs, 1, memory_order_acq_rel) == 1)
      queue_destroy(queue);
}

void
kbase_csf_queue_cancel(struct kbase_csf_queue *queue)
{
   if (queue)
      atomic_store_explicit(&queue->cancelled, true, memory_order_release);
}

int
kbase_csf_queue_stop(struct kbase_csf_queue *queue)
{
   if (!queue) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_csf_context *ctx = queue->ctx;
   mtx_lock(&ctx->lock);
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      kbase_csf_queue_cancel(queue);
      /* Tear down in strict Host order: queue -> owned CSG -> shared group. */
      if (queue->virtio_queue_id) {
         if (kbase_virtio_queue_destroy(vdev, queue->virtio_queue_id))
            goto virtio_stop_failed;
         queue->virtio_queue_id = 0;
      }
      if (queue->virtio_owned_csg_id) {
         if (kbase_virtio_csg_destroy(vdev, queue->virtio_owned_csg_id))
            goto virtio_stop_failed;
         queue->virtio_owned_csg_id = 0;
      }
      if (queue->group) {
         struct kbase_csf_group *group = queue->group;
         queue->group = NULL;
         group_unref_locked(group);
      }
      mtx_unlock(&ctx->lock);
      return 0;

virtio_stop_failed:
      queue->quarantined = 1;
      ctx_mark_lost(ctx);
      mtx_unlock(&ctx->lock);
      errno = EIO;
      return -1;
   }
#endif
   if (!queue->queue_registered && !queue->group_valid && !queue->user_io &&
       !queue->group) {
      mtx_unlock(&ctx->lock);
      return 0;
   }
   if (queue->queue_registered) {
      struct kbase_ioctl_cs_queue_terminate term = {
         .buffer_gpu_addr = queue->ring_va,
      };
      if (csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_TERMINATE, &term)) {
         int error = errno;
         queue->quarantined = 1;
         ctx_mark_lost(ctx);
         mtx_unlock(&ctx->lock);
         errno = error;
         return -1;
      }
      queue->queue_registered = 0;
   }
   if (queue->group_valid) {
      struct kbase_ioctl_cs_queue_group_term term = {
         .group_handle = queue->group_handle,
      };
      if (csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &term)) {
         int error = errno;
         queue->quarantined = 1;
         ctx_mark_lost(ctx);
         mtx_unlock(&ctx->lock);
         errno = error;
         return -1;
      }
      queue->group_valid = 0;
   }
   if (queue->group) {
      /* Shared group: only terminate it once every stream is gone.  The
       * reference is dropped while this queue still owns its context
       * reference, so the group cannot outlive the context. */
      struct kbase_csf_group *group = queue->group;
      queue->group = NULL;
      group_unref_locked(group);
   }
   if (queue->user_io &&
       munmap(queue->user_io, BASEP_QUEUE_NR_MMAP_USER_PAGES * CSF_PAGE_SIZE)) {
      int error = errno;
      queue->quarantined = 1;
      ctx_mark_lost(ctx);
      mtx_unlock(&ctx->lock);
      errno = error;
      return -1;
   }
   queue->user_io = NULL;
   atomic_store_explicit(&queue->cancelled, true, memory_order_release);
   mtx_unlock(&ctx->lock);
   return 0;
}

static bool
power_of_two(uint32_t n)
{
   return n && !(n & (n - 1));
}

static int
kbase_csg_create(struct kbase_csf_context *ctx, uint32_t stream_count,
                 uint8_t priority, bool tiler_oom_handler, uint64_t dvs_buf,
                 bool prefer_1_18, uint8_t *group_handle)
{
   const struct pan_kmod_driver *driver = &ctx->dev->driver;
   const uint64_t core_mask =
      ctx->dev->props.shader_present ? ctx->dev->props.shader_present : UINT64_MAX;
   const uint8_t core_max =
      ctx->dev->props.shader_present
         ? (uint8_t)CLAMP(util_bitcount64(ctx->dev->props.shader_present), 1u, 64u)
         : 64;
   const uint8_t csi_handlers =
      tiler_oom_handler ? BASE_CSF_TILER_OOM_EXCEPTION_FLAG : 0;
   bool tried_118 = false;

   if (dvs_buf && !pan_kmod_driver_version_at_least(driver, 1, 19)) {
      errno = ENOTSUP;
      return -1;
   }
   if (tiler_oom_handler && !pan_kmod_driver_version_at_least(driver, 1, 12)) {
      errno = ENOTSUP;
      return -1;
   }

   if (prefer_1_18 && pan_kmod_driver_version_at_least(driver, 1, 18) &&
       !atomic_load_explicit(&ctx->csg_create_118_unsupported,
                             memory_order_relaxed)) {
      union kbase_ioctl_cs_queue_group_create_1_18 req = {
         .in = {
            .tiler_mask = 1,
            .fragment_mask = core_mask,
            .compute_mask = core_mask,
            .cs_min = stream_count,
            .priority = priority,
            .tiler_max = 1,
            .fragment_max = core_max,
            .compute_max = core_max,
            .csi_handlers = csi_handlers,
            .dvs_buf = dvs_buf,
         },
      };
      tried_118 = true;
      if (!csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &req)) {
         *group_handle = req.out.group_handle;
         return 0;
      }
      if (errno != ENOTTY)
         return -1;
      atomic_store_explicit(&ctx->csg_create_118_unsupported, true,
                            memory_order_relaxed);
   }
   if (pan_kmod_driver_version_at_least(driver, 1, 36) &&
       !atomic_load_explicit(&ctx->csg_create_current_unsupported,
                             memory_order_relaxed)) {
      union kbase_ioctl_cs_queue_group_create req = {
         .in = {
            .tiler_mask = 1,
            .fragment_mask = core_mask,
            .compute_mask = core_mask,
            .cs_min = stream_count,
            .priority = priority,
            .tiler_max = 1,
            .fragment_max = core_max,
            .compute_max = core_max,
            .csi_handlers = csi_handlers,
            .dvs_buf = dvs_buf,
         },
      };
      if (!csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &req)) {
         *group_handle = req.out.group_handle;
         return 0;
      }
      if (errno != ENOTTY)
         return -1;
      atomic_store_explicit(&ctx->csg_create_current_unsupported, true,
                            memory_order_relaxed);
   }
   if (pan_kmod_driver_version_at_least(driver, 1, 25) &&
       !atomic_load_explicit(&ctx->csg_create_112_unsupported,
                             memory_order_relaxed)) {
      union kbase_ioctl_cs_queue_group_create_1_35 req = {
         .in = {
            .tiler_mask = 1,
            .fragment_mask = core_mask,
            .compute_mask = core_mask,
            .cs_min = stream_count,
            .priority = priority,
            .tiler_max = 1,
            .fragment_max = core_max,
            .compute_max = core_max,
            .csi_handlers = csi_handlers,
            .dvs_buf = dvs_buf,
         },
      };
      if (!csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_35, &req)) {
         *group_handle = req.out.group_handle;
         if (getenv("PANVK_KBASE_DIAG_CSF"))
            fprintf(stderr,
                    "KBASE_CSF_GROUP_CREATE112 cs_min=%u csi_handlers=%u "
                    "dvs_buf=0x%llx handle=%u\n",
                    stream_count, req.in.csi_handlers,
                    (unsigned long long)dvs_buf, *group_handle);
         return 0;
      }
      if (errno != ENOTTY)
         return -1;
      atomic_store_explicit(&ctx->csg_create_112_unsupported, true,
                            memory_order_relaxed);
   }
   if (!tried_118 && pan_kmod_driver_version_at_least(driver, 1, 12) &&
       !atomic_load_explicit(&ctx->csg_create_118_unsupported,
                             memory_order_relaxed)) {
      union kbase_ioctl_cs_queue_group_create_1_18 req = {
         .in = {
            .tiler_mask = 1,
            .fragment_mask = core_mask,
            .compute_mask = core_mask,
            .cs_min = stream_count,
            .priority = priority,
            .tiler_max = 1,
            .fragment_max = core_max,
            .compute_max = core_max,
            .csi_handlers = csi_handlers,
            .dvs_buf = dvs_buf,
         },
      };
      if (!csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &req)) {
         *group_handle = req.out.group_handle;
         return 0;
      }
      if (errno != ENOTTY)
         return -1;
      atomic_store_explicit(&ctx->csg_create_118_unsupported, true,
                            memory_order_relaxed);
   }
   if (tiler_oom_handler || dvs_buf) {
      errno = ENOTSUP;
      return -1;
   }
   union kbase_ioctl_cs_queue_group_create_1_6 req = {
      .in = {
         .tiler_mask = 1,
         .fragment_mask = core_mask,
         .compute_mask = core_mask,
         .cs_min = stream_count,
         .priority = priority,
         .tiler_max = 1,
         .fragment_max = core_max,
         .compute_max = core_max,
      },
   };
   if (csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6, &req))
      return -1;
   *group_handle = req.out.group_handle;
   return 0;
}

struct kbase_csf_group *
kbase_csf_group_create(struct kbase_csf_context *ctx, uint32_t stream_count,
                       uint8_t priority, bool tiler_oom_handler,
                       uint64_t dvs_buf)
{
   if (!ctx || !stream_count || stream_count > 32 || priority > 3) {
      errno = EINVAL;
      return NULL;
   }
   if (ctx_is_lost(ctx)) {
      errno = ECANCELED;
      return NULL;
   }

   struct kbase_csf_group *group = calloc(1, sizeof(*group));
   if (!group)
      return NULL;
   atomic_init(&group->refs, 1);
   group->ctx = ctx;
   group->stream_count = stream_count;

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      uint64_t core_mask = ctx->dev->props.shader_present;
      uint8_t core_max = (uint8_t)util_bitcount64(core_mask);
      uint8_t csi_handlers = tiler_oom_handler ? BASE_CSF_TILER_OOM_EXCEPTION_FLAG : 0;
      if (kbase_virtio_csg_create(vdev, 1, core_mask, core_mask,
                                  (uint8_t)stream_count, priority,
                                  1, core_max, core_max, csi_handlers, dvs_buf,
                                  &group->virtio_csg_id, NULL) < 0) {
         int error = errno;
         free(group);
         errno = error;
         return NULL;
      }
      return group;
   }
#endif

   if (kbase_csg_create(ctx, stream_count, priority, tiler_oom_handler,
                        dvs_buf, false, &group->handle)) {
      int error = errno;
      free(group);
      errno = error;
      return NULL;
   }
   return group;
}

/* ctx->lock must be held. */
static void
group_release_locked(struct kbase_csf_group *group)
{
   struct kbase_csf_context *ctx = group->ctx;
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      if (group->virtio_csg_id && kbase_virtio_csg_destroy(vdev, group->virtio_csg_id))
         ctx_mark_lost(ctx);
      free(group);
      return;
   }
#endif
   struct kbase_ioctl_cs_queue_group_term term = {
      .group_handle = group->handle,
   };
   if (csf_ioctl(ctx, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &term))
      ctx_mark_lost(ctx);
   free(group);
}

/* ctx->lock must be held. */
static void
group_unref_locked(struct kbase_csf_group *group)
{
   if (atomic_fetch_sub_explicit(&group->refs, 1, memory_order_acq_rel) == 1)
      group_release_locked(group);
}

void
kbase_csf_group_unref(struct kbase_csf_group *group)
{
   if (!group)
      return;
   struct kbase_csf_context *ctx = group->ctx;
   mtx_lock(&ctx->lock);
   group_unref_locked(group);
   mtx_unlock(&ctx->lock);
}

static struct kbase_csf_queue *
queue_create_common(struct kbase_csf_context *ctx,
                    struct kbase_csf_group *group, uint32_t csi_index,
                    uint32_t ring_size, uint8_t priority)
{
   if (!ctx || ring_size < CSF_PAGE_SIZE || ring_size > CSF_MAX_RING_SIZE ||
       !power_of_two(ring_size) || priority > (group ? 15 : 3) ||
       (group && csi_index >= group->stream_count) || (!group && csi_index)) {
      errno = EINVAL;
      return NULL;
   }
   if (ctx_is_lost(ctx)) {
      errno = ECANCELED;
      return NULL;
   }
   struct kbase_csf_queue *queue = calloc(1, sizeof(*queue));
   if (!queue)
      return NULL;
   atomic_init(&queue->refs, 1);
   atomic_init(&queue->cancelled, false);
   atomic_init(&queue->published_target, 0);
   queue->ctx = ctx;
   kbase_csf_context_ref(ctx);

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      uint32_t csg_id = 0;
      if (group) {
         queue->group = group;
         csg_id = group->virtio_csg_id;
         atomic_fetch_add_explicit(&group->refs, 1, memory_order_relaxed);
      } else {
         uint64_t core_mask = ctx->dev->props.shader_present;
         uint8_t core_max = (uint8_t)util_bitcount64(core_mask);
         if (kbase_virtio_csg_create(vdev, 1, core_mask, core_mask,
                                     1, priority, 1, core_max, core_max, 0, 0,
                                     &queue->virtio_owned_csg_id, NULL) < 0)
            goto fail;
         csg_id = queue->virtio_owned_csg_id;
      }
      if (kbase_virtio_queue_create(vdev, csg_id, csi_index, ring_size, priority,
                                    &queue->virtio_queue_id,
                                    &queue->ring_va, &queue->seqno_va) < 0)
         goto fail;
      return queue;
   }
#endif

   const uint32_t io_coh =
      ctx->dev->props.supported_bo_flags & PAN_KMOD_BO_FLAG_IO_COHERENT;
   queue->ring = pan_kmod_bo_alloc(ctx->dev, ctx->vm, ring_size,
                                   PAN_KMOD_BO_FLAG_WB_MMAP | io_coh);
   queue->seqno = pan_kmod_bo_alloc(ctx->dev, ctx->vm, CSF_SEQNO_SIZE,
                                    PAN_KMOD_BO_FLAG_CSF_EVENT | io_coh);
   if (!queue->ring || !queue->seqno)
      goto fail;
   queue->ring_map = pan_kmod_bo_mmap(queue->ring, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, NULL);
   queue->seqno_map = pan_kmod_bo_mmap(queue->seqno, PROT_READ | PROT_WRITE,
                                       MAP_SHARED, NULL);
   if (queue->ring_map == MAP_FAILED || queue->seqno_map == MAP_FAILED) {
      if (queue->ring_map == MAP_FAILED)
         queue->ring_map = NULL;
      if (queue->seqno_map == MAP_FAILED)
         queue->seqno_map = NULL;
      goto fail;
   }
   queue->ring_va = kbase_kmod_bo_gpu_va(queue->ring);
   queue->seqno_va = kbase_kmod_bo_gpu_va(queue->seqno);
   if (!queue->ring_va || !queue->seqno_va || (queue->seqno_va & 15)) {
      errno = EINVAL;
      goto fail;
   }
   memset(queue->ring_map, 0, ring_size);
   memset(queue->seqno_map, 0, CSF_SEQNO_SIZE);
   if (!(queue->ring->flags & PAN_KMOD_BO_FLAG_IO_COHERENT) &&
       kbase_kmod_bo_sync(queue->ring, 0, ring_size,
                          PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH))
      goto fail;
   if (!(queue->seqno->flags & PAN_KMOD_BO_FLAG_IO_COHERENT) &&
       kbase_kmod_bo_sync(queue->seqno, 0, CSF_SEQNO_SIZE,
                          PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH))
      goto fail;
   diag_ring_alloc(queue);

   struct kbase_ioctl_cs_queue_register reg = {
      .buffer_gpu_addr = queue->ring_va,
      .buffer_size = ring_size,
      .priority = priority,
   };
   if (ioctl(ctx->dev->fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &reg))
      goto fail;
   queue->queue_registered = 1;

   if (group) {
      queue->group = group;
      queue->group_handle = group->handle;
      atomic_fetch_add_explicit(&group->refs, 1, memory_order_relaxed);
   } else {
      if (kbase_csg_create(ctx, 1, priority, false, 0, true,
                           &queue->group_handle))
         goto fail;
      queue->group_valid = 1;
   }

   union kbase_ioctl_cs_queue_bind bind = {0};
   bind.in.buffer_gpu_addr = queue->ring_va;
   bind.in.group_handle = queue->group_handle;
   bind.in.csi_index = csi_index;
   if (ioctl(ctx->dev->fd, KBASE_IOCTL_CS_QUEUE_BIND, &bind))
      goto fail;
   uint64_t cookie = bind.out.mmap_handle;
   if (!cookie || cookie > INT64_MAX || (cookie & (CSF_PAGE_SIZE - 1))) {
      errno = EINVAL;
      goto fail;
   }
   void *pages = mmap(NULL, BASEP_QUEUE_NR_MMAP_USER_PAGES * CSF_PAGE_SIZE,
                      PROT_READ | PROT_WRITE, MAP_SHARED, ctx->dev->fd, cookie);
   if (pages == MAP_FAILED)
      goto fail;
   queue->user_io = pages;
   uint32_t user_io_offset =
      pan_kmod_driver_version_at_least(&ctx->dev->driver, 1, 35)
         ? csi_index * CS_USER_INPUT_BLOCK_SIZE
         : 0;
   queue->insert = (volatile uint64_t *)((uint8_t *)pages + CSF_PAGE_SIZE +
                                          user_io_offset +
                                          CS_USER_IO_INPUT_CS_INSERT);
   queue->extract = (volatile uint64_t *)((uint8_t *)pages + 2 * CSF_PAGE_SIZE +
                                           user_io_offset +
                                           CS_USER_IO_OUTPUT_CS_EXTRACT);
   queue->active = (volatile uint32_t *)((uint8_t *)pages + 2 * CSF_PAGE_SIZE +
                                          user_io_offset +
                                          CS_USER_IO_OUTPUT_CS_ACTIVE);
   return queue;

fail: {
   int error = errno ? errno : EIO;
   queue_destroy(queue);
   errno = error;
   return NULL;
}
}

struct kbase_csf_queue *
kbase_csf_queue_create(struct kbase_csf_context *ctx, uint32_t ring_size,
                       uint8_t priority)
{
   return queue_create_common(ctx, NULL, 0, ring_size, priority);
}

struct kbase_csf_queue *
kbase_csf_queue_create_in_group(struct kbase_csf_context *ctx,
                                struct kbase_csf_group *group,
                                uint32_t csi_index, uint32_t ring_size,
                                uint8_t priority)
{
   if (!group) {
      errno = EINVAL;
      return NULL;
   }
   return queue_create_common(ctx, group, csi_index, ring_size, priority);
}

uint64_t
kbase_csf_queue_seqno_va(struct kbase_csf_queue *queue)
{
   return queue ? queue->seqno_va : 0;
}

/* Read-only view of the seqno cell, for diagnostics only.  The caller must
 * not use this instead of kbase_csf_wait(): reading without the cache sync
 * the wait loop performs can observe a stale value. */
const void *
kbase_csf_queue_seqno_map(struct kbase_csf_queue *queue)
{
   return queue ? queue->seqno_map : NULL;
}

uint64_t
kbase_csf_queue_published_target(struct kbase_csf_queue *queue)
{
   if (!queue)
      return 0;
   return atomic_load_explicit(&queue->published_target, memory_order_acquire);
}

/* Firmware progress counters, for diagnostics only.  CS_EXTRACT reports how
 * far the firmware has fetched the ring; CS_ACTIVE tells whether the queue is
 * currently scheduled.  Both are read without the surrounding cache sync the
 * wait loop performs, so a diagnostic must not draw completion conclusions
 * from them. */
uint64_t
kbase_csf_queue_extract(struct kbase_csf_queue *queue)
{
   return queue && queue->extract ? *queue->extract : 0;
}

uint32_t
kbase_csf_queue_active(struct kbase_csf_queue *queue)
{
   if (!queue || !queue->active)
      return 0;
   return *queue->active;
}

uint64_t
kbase_csf_queue_published_insert(struct kbase_csf_queue *queue)
{
   if (!queue)
      return 0;
   mtx_lock(&queue->ctx->lock);
   uint64_t insert = queue->published_insert;
   mtx_unlock(&queue->ctx->lock);
   return insert;
}

uint64_t
kbase_csf_queue_ring_va(struct kbase_csf_queue *queue)
{
   return queue ? queue->ring_va : 0;
}

const void *
kbase_csf_queue_ring_map(struct kbase_csf_queue *queue, uint64_t *size)
{
   if (!queue || !queue->ring_map || !queue->ring)
      return NULL;
   if (size)
      *size = queue->ring->size;
   return queue->ring_map;
}

static int
queue_check_live(struct kbase_csf_queue *queue)
{
   if (ctx_is_lost(queue->ctx)) {
      errno = atomic_load_explicit(&queue->ctx->cancelled, memory_order_acquire) ?
                 ECANCELED : EIO;
      return -1;
   }
   if (atomic_load_explicit(&queue->cancelled, memory_order_acquire)) {
      errno = ECANCELED;
      return -1;
   }
   return 0;
}

/* ---- Read-only CSF diagnostics -----------------------------------------
 *
 * PANVK_KBASE_DIAG_CSF=1 turns on one line per prepare, one per published
 * queue and one per queue per kbase_csf_wait() return.  The flag is read once
 * and nothing below feeds a decision, changes an error code or reorders a
 * store: every helper saves and restores errno around its fprintf.  This is
 * the instrumentation P0-1 needs to tell "firmware never consumed the ring
 * entry" apart from "the entry ran and its result is not visible".
 */
static atomic_int csf_diag_state = ATOMIC_VAR_INIT(-1);

static uint64_t monotonic_ns(void);

static bool
csf_diag(void)
{
   int state = atomic_load_explicit(&csf_diag_state, memory_order_relaxed);
   if (state < 0) {
      const char *value = getenv("PANVK_KBASE_DIAG_CSF");
      state = value && *value && strcmp(value, "0") != 0;
      atomic_store_explicit(&csf_diag_state, state, memory_order_relaxed);
   }
   return state != 0;
}

static inline uint64_t
diag_extract(const struct kbase_csf_queue *queue)
{
   return queue->extract ? *queue->extract : 0;
}

static inline uint32_t
diag_active(const struct kbase_csf_queue *queue)
{
   if (!queue->active)
      return 0;
   return *queue->active;
}

/* `stage` names the step that produced this line; `ret`/`error` report the
 * call that just returned (ret = -1 means error is meaningful). */
static void
diag_prepare(const struct kbase_csf_queue *queue, uint32_t size, int ret,
             int error)
{
   if (!csf_diag())
      return;
   int saved_errno = errno;
   fprintf(stderr,
           "KBASE_CSF_PREPARE q=%p ret=%d errno=%d size=%u"
           " prepared_insert=%" PRIu64 " prepared_target=%" PRIu64
           " published_insert=%" PRIu64 " published_target=%" PRIu64
           " extract=%" PRIu64 " active=%u\n",
           (const void *)queue, ret, ret ? error : 0, size,
           queue->prepared_insert, queue->prepared_target,
           queue->published_insert,
           (uint64_t)atomic_load_explicit(&queue->published_target,
                                          memory_order_relaxed),
           diag_extract(queue), diag_active(queue));
   errno = saved_errno;
}

static void
diag_publish(const struct kbase_csf_queue *queue, const char *path, int ret,
             int error)
{
   if (!csf_diag())
      return;
   int saved_errno = errno;
   fprintf(stderr,
           "KBASE_CSF_PUBLISH q=%p path=%s ret=%d errno=%d"
           " insert=%" PRIu64 " target=%" PRIu64
           " extract=%" PRIu64 " active=%u\n",
           (const void *)queue, path, ret, ret ? error : 0,
           queue->published_insert,
           (uint64_t)atomic_load_explicit(&queue->published_target,
                                          memory_order_relaxed),
           diag_extract(queue), diag_active(queue));
   errno = saved_errno;
}

static void
diag_wait(struct kbase_csf_queue *const *queues,
          const uint64_t *targets, const uint64_t *last_seqno,
          const uint64_t *first_done_ns, uint32_t count,
          int result, uint64_t start_ns, uint64_t abs_timeout_ns, int error)
{
   if (!csf_diag())
      return;
   int saved_errno = errno;
   uint64_t now = monotonic_ns();
   for (uint32_t i = 0; i < count; i++) {
      const struct kbase_csf_queue *queue = queues[i];
      uint64_t seqno = last_seqno[i];
      uint32_t seqno_error = 0;
      if (queue->seqno_map) {
         seqno = *(volatile uint64_t *)queue->seqno_map;
         seqno_error =
            *(volatile uint32_t *)((uint8_t *)queue->seqno_map + 8);
      }
      fprintf(stderr,
              "KBASE_CSF_WAIT idx=%u q=%p result=%d errno=%d target=%" PRIu64
              " seqno=%" PRIu64 " seqno_last_read=%" PRIu64
              " seqno_error=%u"
              " published_insert=%" PRIu64 " published_target=%" PRIu64
              " extract=%" PRIu64 " active=%u elapsed_us=%" PRIu64
              " first_done_us=%" PRIu64 " first_done_abs=%" PRIu64
              " budget_us=%" PRId64 "\n",
              i, (const void *)queue, result, result < 0 ? error : 0,
              targets[i], seqno, last_seqno[i], seqno_error,
              queue->published_insert,
              (uint64_t)atomic_load_explicit(&queue->published_target,
                                             memory_order_relaxed),
              diag_extract(queue), diag_active(queue),
              now > start_ns ? (now - start_ns) / 1000 : 0,
              first_done_ns[i] > start_ns ?
                 (first_done_ns[i] - start_ns) / 1000 : 0,
              first_done_ns[i],
              abs_timeout_ns > start_ns ?
                 (int64_t)((abs_timeout_ns - start_ns) / 1000) : 0);
   }
   errno = saved_errno;
}

static void
diag_ring_alloc(const struct kbase_csf_queue *q)
{
   if (!csf_diag())
      return;
   int saved_errno = errno;
   fprintf(stderr,
           "KBASE_DIAG_RING_ALLOC q=%p va=0x%" PRIx64 " size=%" PRIu64
           " flags=0x%x wb_mmap=%u gpu_uncached=%u io_coherent=%u"
           " host=%p ts_ns=%" PRIu64 "\n",
           (const void *)q, q->ring_va, q->ring->size, q->ring->flags,
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_WB_MMAP),
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED),
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_IO_COHERENT),
           q->ring_map, monotonic_ns());
   errno = saved_errno;
}

static void
diag_ring_pub(struct kbase_csf_queue *q, int flush_ret, const char *path)
{
   if (!csf_diag())
      return;
   int saved_errno = errno;
   fprintf(stderr,
           "KBASE_DIAG_RING_PUB q=%p path=%s flags=0x%x wb_mmap=%u"
           " gpu_uncached=%u io_coherent=%u ring_va=0x%" PRIx64
           " ring_size=%" PRIu64 " flush_off=0 flush_size=%" PRIu64
           " flush_ret=%d last_write_off=%" PRIu64
           " last_write_size=%" PRIu64 " last_write_dev=0x%" PRIx64
           " last_write_ts=%" PRIu64 " entry_va=0x%" PRIx64
           " insert=%" PRIu64 " target=%" PRIu64 " ts=%" PRIu64 "\n",
           (const void *)q, path, q->ring->flags,
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_WB_MMAP),
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED),
           !!(q->ring->flags & PAN_KMOD_BO_FLAG_IO_COHERENT),
           q->ring_va, q->ring->size, q->ring->size, flush_ret,
           q->diag_write_off, q->diag_write_size,
           q->ring_va + q->diag_write_off, q->diag_write_ns,
           q->ring_va + q->diag_write_off, q->published_insert,
           (uint64_t)atomic_load_explicit(&q->published_target,
                                          memory_order_relaxed),
           monotonic_ns());
   errno = saved_errno;
}

static int
queue_prepare_locked(struct kbase_csf_queue *queue, const void *commands,
                     uint32_t size, uint64_t target)
{
   struct kbase_csf_context *ctx = queue->ctx;
   if (queue_check_live(queue))
      return -1;
   if (!commands || !size || (size & 7)) {
      errno = EINVAL;
      return -1;
   }
   if (queue->prepared_target == UINT64_MAX ||
       target != queue->prepared_target + 1) {
      errno = EINVAL;
      return -1;
   }
   uint64_t extract = *queue->extract;
   if (extract > queue->published_insert || extract > queue->prepared_insert ||
       queue->prepared_insert - extract > queue->ring->size) {
      ctx_mark_lost(ctx);
      errno = EIO;
      return -1;
   }
   uint64_t used = queue->prepared_insert - extract;
   uint64_t padded = ALIGN_POT((uint64_t)size, 64);
   uint64_t offset = queue->prepared_insert & (queue->ring->size - 1);
   uint64_t remaining = queue->ring->size - offset;
   uint64_t wrap = padded > remaining ? remaining : 0;
   if (padded > queue->ring->size) {
      errno = EINVAL;
      return -1;
   }
   /* Mali CSF firmware prefetches ahead of CS_EXTRACT, so keep one page of
    * headroom on multi-page rings to avoid CS_FATAL (0x40) on high-rate wraps. */
   const uint64_t headroom =
      queue->ring->size > CSF_PAGE_SIZE ? CSF_PAGE_SIZE : 0;
   if (padded + wrap + headroom > queue->ring->size - used) {
      errno = EAGAIN;
      return -1;
   }
   if (queue->prepared_insert > UINT64_MAX - padded - wrap) {
      errno = EOVERFLOW;
      return -1;
   }
   if (wrap) {
      memset((uint8_t *)queue->ring_map + offset, 0, wrap);
      queue->prepared_insert += wrap;
      offset = 0;
   }
   memcpy((uint8_t *)queue->ring_map + offset, commands, size);
   memset((uint8_t *)queue->ring_map + offset + size, 0, padded - size);
   if (csf_diag()) {
      queue->diag_write_off = offset;
      queue->diag_write_size = padded;
      queue->diag_write_ns = monotonic_ns();
      queue->diag_write_seq++;
      fprintf(stderr,
              "KBASE_DIAG_RING_WRITE q=%p off=%" PRIu64 " size=%u end=%" PRIu64
              " dev=0x%" PRIx64 " host=%p ts_ns=%" PRIu64 " seq=%" PRIu64 "\n",
              (const void *)queue, offset, size, offset + size,
              queue->ring_va + offset,
              (void *)((uint8_t *)queue->ring_map + offset),
              queue->diag_write_ns, queue->diag_write_seq);
   }
   queue->prepared_insert += padded;
   queue->prepared_target = target;
   return 0;
}

int
kbase_csf_queue_prepare(struct kbase_csf_queue *queue, const void *commands,
                        uint32_t size, uint64_t target)
{
   if (!queue || (!commands && size) || !size || (size & 7)) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_csf_context *ctx = queue->ctx;
   mtx_lock(&ctx->lock);
   int ret = queue_prepare_locked(queue, commands, size, target);
   diag_prepare(queue, size, ret, errno);
   mtx_unlock(&ctx->lock);
   return ret;
}

static inline void
gpu_wmb(void)
{
#if defined(__aarch64__)
   /* The GPU is in the outer shareable domain, so the inner-shareable DMB
    * that __sync_synchronize() emits does not order the ring writes against
    * the firmware's read of them: they can still sit in the CPU write-combine
    * buffer when the firmware fetches the ring.  DSB SY drains them. */
   __asm__ volatile("dsb sy" ::: "memory");
#else
   __sync_synchronize();
#endif
}

#define CACHELINE_SIZE 64

static inline void
cache_clean_range_no_fence(const void *start, size_t size)
{
#if defined(__aarch64__)
   uintptr_t ptr = (uintptr_t)start & ~(uintptr_t)(CACHELINE_SIZE - 1);
   uintptr_t end = ((uintptr_t)start + size + CACHELINE_SIZE - 1) &
                   ~(uintptr_t)(CACHELINE_SIZE - 1);

   for (; ptr < end; ptr += CACHELINE_SIZE)
      __asm__ volatile("dc cvac, %0" : : "r"(ptr) : "memory");
#else
   (void)start;
   (void)size;
#endif
}

/* Bring a range written by the GPU into the CPU's view without an ioctl.
 * The wait loop polls this once per slice, so routing it through
 * KBASE_IOCTL_MEM_SYNC would contend with the scheduler on the same fd. */
static inline void
cache_invalidate_range(const void *start, size_t size)
{
#if defined(__aarch64__)
   uintptr_t ptr = (uintptr_t)start & ~(uintptr_t)(CACHELINE_SIZE - 1);
   uintptr_t end = ((uintptr_t)start + size + CACHELINE_SIZE - 1) &
                   ~(uintptr_t)(CACHELINE_SIZE - 1);

   for (; ptr < end; ptr += CACHELINE_SIZE)
      __asm__ volatile("dc civac, %0" : : "r"(ptr) : "memory");
#else
   (void)start;
   (void)size;
#endif
   gpu_wmb();
}

static inline void
seqno_invalidate(struct kbase_csf_queue *q)
{
   if (q->seqno->flags & PAN_KMOD_BO_FLAG_IO_COHERENT) {
#if defined(__aarch64__)
      __asm__ volatile("dmb ishld" ::: "memory");
#endif
      return;
   }
   cache_invalidate_range(q->seqno_map, CACHELINE_SIZE);
}

static inline void
read_seqno_pair(struct kbase_csf_queue *q, uint64_t *seqno_out,
                uint32_t *error_out)
{
   if (q->seqno->flags & PAN_KMOD_BO_FLAG_IO_COHERENT) {
      *seqno_out =
         __atomic_load_n((const uint64_t *)q->seqno_map, __ATOMIC_ACQUIRE);
      *error_out = __atomic_load_n(
         (const uint32_t *)((const uint8_t *)q->seqno_map + 8),
         __ATOMIC_ACQUIRE);
      return;
   }
   cache_invalidate_range(q->seqno_map, CACHELINE_SIZE);
   *seqno_out = *(volatile uint64_t *)q->seqno_map;
   *error_out = *(volatile uint32_t *)((uint8_t *)q->seqno_map + 8);
}

bool
kbase_csf_queue_is_busy(struct kbase_csf_queue *queue)
{
   if (!queue)
      return false;
   uint64_t target =
      atomic_load_explicit(&queue->published_target, memory_order_acquire);
   if (target == 0)
      return false;
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(queue->ctx->dev);
   if (vdev) {
      mtx_lock(&queue->ctx->lock);
      bool busy = queue_check_live(queue) || !queue->virtio_queue_id ||
                  kbase_virtio_context_status(vdev) ||
                  kbase_virtio_queue_completed(vdev, queue->virtio_queue_id) <
                     atomic_load_explicit(&queue->published_target, memory_order_acquire);
      mtx_unlock(&queue->ctx->lock);
      return busy;
   }
#endif
   if (!queue->seqno_map || !queue->seqno)
      return false;
   uint64_t seqno = 0;
   uint32_t error = 0;
   read_seqno_pair(queue, &seqno, &error);
   return seqno < target && error == 0;
}

static int
flush_ring_range(struct kbase_csf_context *ctx, struct kbase_csf_queue *q)
{
   if (q->ring->flags & PAN_KMOD_BO_FLAG_IO_COHERENT)
      return 0;

   const uint64_t ring_size = q->ring->size;
   const uint64_t written = q->prepared_insert - q->published_insert;
   const uint64_t len = MIN2(written, ring_size);
   const uint64_t start = q->published_insert & (ring_size - 1);
   const uint64_t first = MIN2(len, ring_size - start);
   const uint64_t second = len - first;

   if (pan_kmod_can_sync_bo_map_from_userland(ctx->dev)) {
      cache_clean_range_no_fence((const uint8_t *)q->ring_map + start, first);
      if (second)
         cache_clean_range_no_fence(q->ring_map, second);
      return 0;
   }

   if (kbase_kmod_bo_sync(q->ring, start, first,
                          PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH))
      return -1;
   if (second && kbase_kmod_bo_sync(q->ring, 0, second,
                                    PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH))
      return -1;
   return 0;
}

static int
publish_locked(struct kbase_csf_context *ctx,
               struct kbase_csf_queue *const *queues, uint32_t count,
               bool *inserted)
{
   *inserted = false;
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      if (queue_check_live(q)) {
         diag_publish(q, "check_live", -1, errno);
         return -1;
      }
      uint64_t published_target =
         atomic_load_explicit(&q->published_target, memory_order_relaxed);
      if (!q->prepared_target || q->prepared_target <= published_target ||
          q->prepared_insert <= q->published_insert) {
         errno = EINVAL;
         diag_publish(q, "target_invalid", -1, errno);
         return -1;
      }
   }
   int flush_ret[CSF_MAX_PUBLISH] = {0};
   bool all_rings_coherent = true;
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      if (!(q->ring->flags & PAN_KMOD_BO_FLAG_IO_COHERENT))
         all_rings_coherent = false;
      flush_ret[i] = flush_ring_range(ctx, q);
      if (flush_ret[i]) {
         diag_publish(q, "flush", -1, errno);
         return -1;
      }
   }

   /* Ensure CPU ring writes are visible before advancing *q->insert.
    * When all rings are ACE-Lite IO_COHERENT, an inner-shareable store
    * barrier suffices; non-coherent rings already ran cache_clean_range_no_fence
    * and need a full-system barrier to drain dc cvac before GPU fetch. */
   if (all_rings_coherent) {
#if defined(__aarch64__)
      __asm__ volatile("dmb ishst" ::: "memory");
#else
      atomic_thread_fence(memory_order_release);
#endif
   } else {
      gpu_wmb();
   }
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      *q->insert = q->prepared_insert;
      q->published_insert = q->prepared_insert;
      atomic_store_explicit(&q->published_target, q->prepared_target,
                            memory_order_release);
   }
   *inserted = true;
#if defined(__aarch64__)
   __asm__ volatile("dsb ishst" ::: "memory");
#else
   gpu_wmb();
#endif

   /* An active queue consumes a userspace doorbell without an ioctl.  Re-read
    * CS_ACTIVE after ringing it because a suspend can race the write; the
    * scheduler kick below safely resumes the group in that case.  Skipping
    * the ioctl when the doorbell was consumed keeps the hot path cheap. */
   bool rang_doorbell[CSF_MAX_PUBLISH] = {0};
   bool any_doorbell = false;
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      volatile uint32_t *active = q->active;
      if (*active) {
         *(volatile uint32_t *)q->user_io = 1;
         rang_doorbell[i] = true;
         any_doorbell = true;
      }
   }
   if (any_doorbell)
      gpu_wmb();
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      if (rang_doorbell[i]) {
         volatile uint32_t *active = q->active;
         if (*active) {
            diag_publish(q, "doorbell", 0, 0);
            diag_ring_pub(q, flush_ret[i], "doorbell");
            continue;
         }
      }
      struct kbase_ioctl_cs_queue_kick kick = {
         .buffer_gpu_addr = q->ring_va,
      };
      if (ioctl(ctx->dev->fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick)) {
         int error = errno;
         ctx_mark_lost(ctx);
         errno = error;
         diag_publish(q, "kick", -1, error);
         return -1;
      }
      diag_publish(q, "kick", 0, 0);
      diag_ring_pub(q, flush_ret[i], "kick");
   }
   return 0;
}

static int
validate_queues(struct kbase_csf_queue *const *queues, uint32_t count,
                struct kbase_csf_context **out_ctx)
{
   if (!queues || !count || count > CSF_MAX_PUBLISH) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_csf_context *ctx = queues[0] ? queues[0]->ctx : NULL;
   if (!ctx) {
      errno = EINVAL;
      return -1;
   }
   for (uint32_t i = 0; i < count; i++) {
      if (!queues[i] || queues[i]->ctx != ctx) {
         errno = EINVAL;
         return -1;
      }
      for (uint32_t j = 0; j < i; j++) {
         if (queues[j] == queues[i]) {
            errno = EINVAL;
            return -1;
         }
      }
   }
   *out_ctx = ctx;
   return 0;
}

int
kbase_csf_publish(struct kbase_csf_queue *const *queues, uint32_t count)
{
   struct kbase_csf_context *ctx;
   if (validate_queues(queues, count, &ctx))
      return -1;
   mtx_lock(&ctx->lock);
   bool inserted;
   int ret = publish_locked(ctx, queues, count, &inserted);
   mtx_unlock(&ctx->lock);
   return ret;
}

int
kbase_csf_submit(const struct kbase_csf_submit_entry *entries, uint32_t count)
{
   if (!entries || !count || count > CSF_MAX_PUBLISH) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_csf_queue *queues[CSF_MAX_PUBLISH];
   uint64_t old_insert[CSF_MAX_PUBLISH];
   uint64_t old_target[CSF_MAX_PUBLISH];
   struct kbase_csf_context *ctx;
   for (uint32_t i = 0; i < count; i++)
      queues[i] = entries[i].queue;
   if (validate_queues(queues, count, &ctx))
      return -1;

#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      struct vkbase_csf_submit_entry ventries[CSF_MAX_PUBLISH];
      const void *commands[CSF_MAX_PUBLISH];
      uint32_t off = 0;
      mtx_lock(&ctx->lock);
      for (uint32_t i = 0; i < count; i++) {
         if (queue_check_live(queues[i])) {
            mtx_unlock(&ctx->lock);
            return -1;
         }
         if (!entries[i].commands || !entries[i].size || (entries[i].size & 7) ||
             entries[i].size > 65536 || !entries[i].target) {
            mtx_unlock(&ctx->lock);
            errno = EINVAL;
            return -1;
         }
         if (!queues[i]->virtio_queue_id ||
             entries[i].target != queues[i]->prepared_target + 1) {
            mtx_unlock(&ctx->lock);
            errno = EIO;
            return -1;
         }
         ventries[i] = (struct vkbase_csf_submit_entry){
            .queue_id = queues[i]->virtio_queue_id,
            .cmd_offset = off,
            .cmd_size = entries[i].size,
            .target_seqno = entries[i].target,
         };
         commands[i] = entries[i].commands;
         off += entries[i].size;
      }
      int ret = kbase_virtio_csf_submit(vdev, ventries, count, commands,
                                        off, false, NULL);
      if (ret == 0) {
         for (uint32_t i = 0; i < count; i++) {
            entries[i].queue->prepared_target = entries[i].target;
            atomic_store_explicit(&entries[i].queue->published_target,
                                  entries[i].target, memory_order_release);
         }
      }
      if (ret && errno != EAGAIN)
         ctx_mark_lost(ctx);
      mtx_unlock(&ctx->lock);
      return ret;
   }
#endif

   mtx_lock(&ctx->lock);
   for (uint32_t i = 0; i < count; i++) {
      old_insert[i] = queues[i]->prepared_insert;
      old_target[i] = queues[i]->prepared_target;
   }
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      if (queue_check_live(q))
         goto rollback;
      if (q->prepared_target == UINT64_MAX ||
          entries[i].target != q->prepared_target + 1 ||
          !entries[i].commands || !entries[i].size || (entries[i].size & 7)) {
         errno = EINVAL;
         goto rollback;
      }
   }
   for (uint32_t i = 0; i < count; i++) {
      struct kbase_csf_queue *q = queues[i];
      if (entries[i].target != q->prepared_target + 1) {
         errno = EINVAL;
         goto rollback;
      }
      if (queue_prepare_locked(q, entries[i].commands, entries[i].size,
                               entries[i].target)) {
         diag_prepare(q, entries[i].size, -1, errno);
         goto rollback;
      }
      diag_prepare(q, entries[i].size, 0, 0);
   }
   {
      bool inserted;
      if (publish_locked(ctx, queues, count, &inserted)) {
         if (inserted) {
            mtx_unlock(&ctx->lock);
            errno = EIO;
            return -1;
         }
         goto rollback;
      }
   }
   mtx_unlock(&ctx->lock);
   return 0;

rollback: {
      int error = errno;
      for (uint32_t i = 0; i < count; i++) {
         queues[i]->prepared_insert = old_insert[i];
         queues[i]->prepared_target = old_target[i];
      }
      mtx_unlock(&ctx->lock);
      errno = error;
      return -1;
   }
}

static uint64_t
monotonic_ns(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts))
      return 0;
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int
check_notifications(struct kbase_csf_context *ctx)
{
   struct base_csf_notification notification;
   ssize_t got = read(ctx->dev->fd, &notification, sizeof(notification));
   if (got < 0 && errno == EINTR)
      return 0;
   if (got != sizeof(notification)) {
      if (got >= 0)
         errno = EIO;
      ctx_mark_lost(ctx);
      return -1;
   }
   switch (notification.type) {
   case BASE_CSF_NOTIFICATION_EVENT:
      return 0;
   case BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR:
      ctx_mark_lost(ctx);
      errno = EIO;
      return -1;
   case BASE_CSF_NOTIFICATION_CPU_QUEUE_DUMP:
      return 0;
   default:
      ctx_mark_lost(ctx);
      errno = EPROTO;
      return -1;
   }
}

int
kbase_csf_wait(struct kbase_csf_queue *const *queues, uint32_t count,
               const uint64_t *targets, uint64_t abs_timeout_ns)
{
   if (!queues || !targets || !count || count > CSF_MAX_PUBLISH) {
      errno = EINVAL;
      return -1;
   }
   struct kbase_csf_context *ctx = queues[0] ? queues[0]->ctx : NULL;
   if (!ctx) {
      errno = EINVAL;
      return -1;
   }
#ifdef HAVE_KBASE_VDRM
   struct kbase_virtio_dev *vdev = kbase_kmod_dev_virtio(ctx->dev);
   if (vdev) {
      for (uint32_t i = 0; i < count; i++) {
         if (!queues[i] || queues[i]->ctx != ctx) {
            errno = EINVAL;
            return -1;
         }
         mtx_lock(&ctx->lock);
         int ret = queue_check_live(queues[i]);
         if (!ret && targets[i] > atomic_load_explicit(&queues[i]->published_target,
                                                       memory_order_acquire)) {
            errno = EINVAL;
            ret = -1;
         }
         if (!ret && targets[i]) {
            uint64_t now = monotonic_ns();
            ret = kbase_virtio_queue_wait(vdev, queues[i]->virtio_queue_id, targets[i],
                                          abs_timeout_ns > now ? abs_timeout_ns - now : 0,
                                          NULL, &ctx->lock);
            if (!ret)
               ret = queue_check_live(queues[i]);
         }
         mtx_unlock(&ctx->lock);
         if (ret)
            return errno == ETIMEDOUT ? 0 : -1;
      }
      return 1;
   }
#endif
   for (uint32_t i = 0; i < count; i++) {
      if (!queues[i] || queues[i]->ctx != ctx) {
         errno = EINVAL;
         return -1;
      }
      for (uint32_t j = 0; j < i; j++) {
         if (queues[j] == queues[i]) {
            errno = EINVAL;
            return -1;
         }
      }
   }

   const bool diag = csf_diag();
   if (abs_timeout_ns == 0 && !diag) {
      if (ctx_is_lost(ctx)) {
         errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                    ECANCELED : EIO;
         return -1;
      }
      bool complete = true;
      for (uint32_t i = 0; i < count; i++) {
         struct kbase_csf_queue *q = queues[i];
         if (queue_check_live(q))
            return -1;
         if (!targets[i])
            continue;
         uint64_t published =
            atomic_load_explicit(&q->published_target, memory_order_acquire);
         if (targets[i] > published) {
            errno = EINVAL;
            return -1;
         }
         seqno_invalidate(q);
         uint64_t seqno = *(volatile uint64_t *)q->seqno_map;
         uint32_t error = *(volatile uint32_t *)((uint8_t *)q->seqno_map + 8);
         if (error) {
            ctx_mark_lost(ctx);
            errno = EIO;
            return -1;
         }
         if (seqno < targets[i])
            complete = false;
      }
      if (ctx_is_lost(ctx)) {
         errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                    ECANCELED : EIO;
         return -1;
      }
      return complete ? 1 : 0;
   }

   uint64_t start_ns = monotonic_ns();
   uint64_t last_kick = start_ns;
   uint64_t last_seen[CSF_MAX_PUBLISH] = {0};
   uint64_t first_done_ns[CSF_MAX_PUBLISH] = {0};
#define WAIT_RETURN(value)                                                    \
   do {                                                                       \
      int _ret = (value);                                                     \
      int _error = errno;                                                     \
      if (unlikely(diag))                                                     \
         diag_wait(queues, targets, last_seen, first_done_ns, count, _ret,   \
                   start_ns, abs_timeout_ns, _error);                         \
      return _ret;                                                            \
   } while (0)
   uint64_t rekick_ns = 500000000ull;
   bool rekick_loaded = false;
   static atomic_int wait_spin_us_state = ATOMIC_VAR_INIT(-1);
   int wait_spin_us = atomic_load_explicit(&wait_spin_us_state, memory_order_relaxed);
   if (wait_spin_us < 0) {
      const char *env = getenv("PANVK_KBASE_WAIT_SPIN_US");
      long def_spin = (pan_arch(ctx->dev->props.gpu_id) == 12) ? 600 : 250;
      long v = (env && *env) ? strtol(env, NULL, 0) : def_spin;
      wait_spin_us = (v >= 0 && v <= 5000) ? (int)v : (int)def_spin;
      atomic_store_explicit(&wait_spin_us_state, wait_spin_us, memory_order_relaxed);
   }
   uint64_t spin_until = start_ns;
   if (wait_spin_us > 0 && abs_timeout_ns > start_ns) {
      uint64_t max_spin = (uint64_t)wait_spin_us * 1000ull;
      uint64_t half_budget = (abs_timeout_ns - start_ns) / 2;
      spin_until = start_ns + MIN2(max_spin, half_budget);
   }

   static atomic_int wait_wfe_state = ATOMIC_VAR_INIT(-1);
   int use_wfe = atomic_load_explicit(&wait_wfe_state, memory_order_relaxed);
   if (use_wfe < 0) {
      const char *env = getenv("PANVK_KBASE_WAIT_WFE");
      use_wfe = (env && env[0] && strcmp(env, "0") != 0) ? 1 : 0;
      atomic_store_explicit(&wait_wfe_state, use_wfe, memory_order_relaxed);
   }

   uint64_t poll_slice_ns = 50000ull;
   uint64_t trylock_backoff_ns = 25000ull;
   bool first_outer_iter = true;

   for (;;) {
      if (ctx_is_lost(ctx)) {
         errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                    ECANCELED : EIO;
         WAIT_RETURN(-1);
      }
      bool complete = true;
      for (uint32_t i = 0; i < count; i++) {
         struct kbase_csf_queue *q = queues[i];
         if (queue_check_live(q))
            WAIT_RETURN(-1);
         if (!targets[i])
            continue;
         uint64_t published =
            atomic_load_explicit(&q->published_target, memory_order_acquire);
         if (targets[i] > published) {
            errno = EINVAL;
            WAIT_RETURN(-1);
         }
         uint64_t seqno;
         uint32_t error;
         read_seqno_pair(q, &seqno, &error);
         if (error) {
            ctx_mark_lost(ctx);
            errno = EIO;
            WAIT_RETURN(-1);
         }
         if (seqno < targets[i])
            complete = false;
         last_seen[i] = seqno;
         if (unlikely(diag) && seqno >= targets[i] && !first_done_ns[i])
            first_done_ns[i] = monotonic_ns();
      }
      if (ctx_is_lost(ctx)) {
         errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                    ECANCELED : EIO;
         WAIT_RETURN(-1);
      }
      if (complete)
         WAIT_RETURN(1);

      /* Brief lock-free userspace spin before entering ppoll: Mali frames
       * commonly retire in 20-200 us, whereas ppoll/reader_lock contention adds
       * 300-1000 us of scheduler wakeup latency.  seqno_map remains valid for
       * the lifetime of the caller's queue reference. */
#if defined(__aarch64__)
      uint64_t now = 0;
      if (wait_spin_us > 0 && abs_timeout_ns > start_ns) {
         uint64_t budget_ns = MIN2(spin_until, abs_timeout_ns);
         uint64_t cur_ns = first_outer_iter ? start_ns : monotonic_ns();
         now = cur_ns;
         if (cur_ns && cur_ns < budget_ns) {
            /* Convert spin budget to AArch64 generic timer ticks once before the
             * loop so spinning never calls vDSO __kernel_clock_gettime(). */
            uint64_t rem_ns = budget_ns - cur_ns;
            uint64_t frq = kbase_arch_cntfrq();
            uint64_t spin_ticks = ((__uint128_t)rem_ns * frq) / 1000000000ull;
            uint64_t wfe_min_ticks = (100ull * frq) / 1000000ull;
            uint64_t cur_ticks = kbase_arch_cntvct();
            uint64_t deadline_ticks = cur_ticks + (spin_ticks ? spin_ticks : 1ull);
            uint32_t spin_iter = 0;

            while (cur_ticks < deadline_ticks) {
               if ((spin_iter & 15u) == 0 && ctx_is_lost(ctx)) {
                  errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                             ECANCELED : EIO;
                  WAIT_RETURN(-1);
               }
               bool spin_complete = true;
               struct kbase_csf_queue *wfe_q = NULL;
               uint64_t wfe_target = 0;
               for (uint32_t i = 0; i < count; i++) {
                  struct kbase_csf_queue *q = queues[i];
                  if (atomic_load_explicit(&q->cancelled, memory_order_acquire)) {
                     errno = ECANCELED;
                     WAIT_RETURN(-1);
                  }
                  if (!targets[i] || last_seen[i] >= targets[i])
                     continue;
                  uint64_t seqno;
                  uint32_t error;
                  read_seqno_pair(q, &seqno, &error);
                  if (error) {
                     ctx_mark_lost(ctx);
                     errno = EIO;
                     WAIT_RETURN(-1);
                  }
                  last_seen[i] = seqno;
                  if (seqno < targets[i]) {
                     spin_complete = false;
                     if (!wfe_q && (q->seqno->flags & PAN_KMOD_BO_FLAG_IO_COHERENT)) {
                        wfe_q = q;
                        wfe_target = targets[i];
                     }
                  } else if (unlikely(diag) && !first_done_ns[i]) {
                     first_done_ns[i] = monotonic_ns();
                  }
               }
               if (spin_complete)
                  WAIT_RETURN(1);
               if (use_wfe && !wfe_q) {
                  /* Non-coherent BO cannot wake WFE via snoop; avoid burning
                   * CPU in a busy-spin fallback and sleep in ppoll instead. */
                  break;
               }
               if (use_wfe && wfe_q &&
                   (deadline_ticks - cur_ticks) >= wfe_min_ticks) {
                  /* Arm the exclusive monitor on the ACE-Lite coherent seqno line
                   * and enter low-power WFE until the GPU's SYNC_ADD64 snoop clears
                   * the monitor (or the kernel arch-timer event stream wakes us). */
                  uint64_t observed;
                  __asm__ volatile(
                     "sevl\n"
                     "wfe\n"
                     "ldaxr %0, [%1]\n"
                     : "=&r"(observed)
                     : "r"(wfe_q->seqno_map)
                     : "memory");
                  if (observed < wfe_target &&
                      !__atomic_load_n(
                         (const uint32_t *)((const uint8_t *)wfe_q->seqno_map + 8),
                         __ATOMIC_RELAXED)) {
                     __asm__ volatile("wfe" ::: "memory");
                  } else {
                     __asm__ volatile("clrex" ::: "memory");
                  }
                  cur_ticks = kbase_arch_cntvct();
               } else {
                  kbase_spin_backoff(spin_iter);
                  if ((++spin_iter & 7u) == 0)
                     cur_ticks = kbase_arch_cntvct();
               }
            }
            if (ctx_is_lost(ctx)) {
               errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                          ECANCELED : EIO;
               WAIT_RETURN(-1);
            }
            now = monotonic_ns();
         }
      } else {
         now = monotonic_ns();
      }
      first_outer_iter = false;
#else
      first_outer_iter = false;
      uint64_t now = monotonic_ns();
      uint32_t spin_iter = 0;
      while (now && now < spin_until && now < abs_timeout_ns) {
         if ((spin_iter & 15u) == 0 && ctx_is_lost(ctx)) {
            errno = atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ?
                       ECANCELED : EIO;
            WAIT_RETURN(-1);
         }
         bool spin_complete = true;
         for (uint32_t i = 0; i < count; i++) {
            struct kbase_csf_queue *q = queues[i];
            if (atomic_load_explicit(&q->cancelled, memory_order_acquire)) {
               errno = ECANCELED;
               WAIT_RETURN(-1);
            }
            if (!targets[i] || last_seen[i] >= targets[i])
               continue;
            uint64_t seqno;
            uint32_t error;
            read_seqno_pair(q, &seqno, &error);
            if (error) {
               ctx_mark_lost(ctx);
               errno = EIO;
               WAIT_RETURN(-1);
            }
            last_seen[i] = seqno;
            if (seqno < targets[i]) {
               spin_complete = false;
            } else if (unlikely(diag) && !first_done_ns[i]) {
               first_done_ns[i] = monotonic_ns();
            }
         }
         if (spin_complete)
            WAIT_RETURN(1);
         if ((++spin_iter & 15u) == 0)
            now = monotonic_ns();
      }
#endif

      if (!now) {
         errno = EIO;
         WAIT_RETURN(-1);
      }
      if (now >= abs_timeout_ns)
         WAIT_RETURN(0);
      /* Re-kick periodically.  A kick can race with an in-flight group
       * suspend and get dropped, and the queue then sits with published work
       * the firmware never resumes.  Only the queues still short of their
       * target are re-kicked; re-kicking a queue that already retired would
       * inject an unrelated scheduler event into its stream. */
      if (!rekick_loaded) {
         const char *rk = getenv("PANVK_KBASE_TEST_REKICK_MS");
         if (rk && *rk) {
            long long ms = strtoll(rk, NULL, 0);
            rekick_ns = ms <= 0 ? UINT64_MAX : (uint64_t)ms * 1000000ull;
         }
         rekick_loaded = true;
      }
      if (now - last_kick >= rekick_ns) {
         if (kbase_csf_event_signal(ctx)) {
            int error = errno;
            ctx_mark_lost(ctx);
            errno = error;
            WAIT_RETURN(-1);
         }
         for (uint32_t i = 0; i < count; i++) {
            if (!targets[i] || targets[i] <= last_seen[i])
               continue;
            struct kbase_ioctl_cs_queue_kick kick = {
               .buffer_gpu_addr = queues[i]->ring_va,
            };
            if (ioctl(ctx->dev->fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick)) {
               int error = errno;
               ctx_mark_lost(ctx);
               errno = error;
               WAIT_RETURN(-1);
            }
         }
         last_kick = now;
      }

      uint64_t remaining = abs_timeout_ns - now;
      uint64_t slice = MIN2(remaining, poll_slice_ns);
      if (mtx_trylock(&ctx->reader_lock) != thrd_success) {
         struct timespec delay = {.tv_sec = 0, .tv_nsec = MIN2(remaining, trylock_backoff_ns)};
         thrd_sleep(&delay, NULL);
         if (trylock_backoff_ns < 500000ull)
            trylock_backoff_ns = MIN2(trylock_backoff_ns * 2, 500000ull);
         continue;
      }
      trylock_backoff_ns = 25000ull;
      if (ctx_is_lost(ctx)) {
         mtx_unlock(&ctx->reader_lock);
         errno = ECANCELED;
         WAIT_RETURN(-1);
      }
      now = monotonic_ns();
      if (!now || now >= abs_timeout_ns) {
         mtx_unlock(&ctx->reader_lock);
         WAIT_RETURN(0);
      }
      slice = MIN2(abs_timeout_ns - now, poll_slice_ns);
      struct timespec timeout = {.tv_sec = 0, .tv_nsec = slice};
      struct pollfd pfd = {.fd = ctx->dev->fd, .events = POLLIN};
      int polled = ppoll(&pfd, 1, &timeout, NULL);
      if (polled == 0 && poll_slice_ns < 8000000ull)
         poll_slice_ns = MIN2(poll_slice_ns * 2, 8000000ull);
      if (polled < 0) {
         int error = errno;
         mtx_unlock(&ctx->reader_lock);
         if (error == EINTR)
            continue;
         ctx_mark_lost(ctx);
         errno = error;
         WAIT_RETURN(-1);
      }
      if (polled > 0) {
         if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            mtx_unlock(&ctx->reader_lock);
            ctx_mark_lost(ctx);
            errno = EIO;
            WAIT_RETURN(-1);
         }
         if (pfd.revents & POLLIN) {
            if (check_notifications(ctx)) {
               int error = errno;
               mtx_unlock(&ctx->reader_lock);
               errno = error;
               WAIT_RETURN(-1);
            }
         }
      }
      mtx_unlock(&ctx->reader_lock);
   }
#undef WAIT_RETURN
}

/* KCPU command queue.
 *
 * The kernel processes a KCPU queue with a dedicated worker. Commands are
 * copied out of userspace at enqueue time, so the staging array only needs to
 * live for the duration of the ioctl.
 *
 * The Base interface accepts exactly one command per enqueue; ordering across
 * commands is provided by the queue itself.
 */
struct kbase_csf_kcpu {
   struct kbase_csf_context *ctx;
   base_kcpu_queue_id id;
};

struct kbase_csf_kcpu *
kbase_csf_kcpu_create(struct kbase_csf_context *ctx)
{
   if (!ctx) {
      errno = EINVAL;
      return NULL;
   }
#ifdef HAVE_KBASE_VDRM
   if (kbase_kmod_dev_virtio(ctx->dev)) {
      errno = ENOTSUP;
      return NULL;
   }
#endif

   struct kbase_csf_kcpu *kcpu = calloc(1, sizeof(*kcpu));
   if (!kcpu)
      return NULL;

   struct kbase_ioctl_kcpu_queue_new req = {0};
   if (csf_ioctl(ctx, KBASE_IOCTL_KCPU_QUEUE_CREATE, &req)) {
      int error = errno;
      free(kcpu);
      errno = error;
      return NULL;
   }

   kcpu->ctx = ctx;
   kcpu->id = req.id;
   return kcpu;
}

void
kbase_csf_kcpu_destroy(struct kbase_csf_kcpu *kcpu)
{
   if (!kcpu)
      return;

   struct kbase_ioctl_kcpu_queue_delete req = {.id = kcpu->id};
   csf_ioctl(kcpu->ctx, KBASE_IOCTL_KCPU_QUEUE_DELETE, &req);
   free(kcpu);
}

int
kbase_csf_kcpu_enqueue(struct kbase_csf_kcpu *kcpu,
                       struct base_kcpu_command *command)
{
   if (!kcpu || !command) {
      errno = EINVAL;
      return -1;
   }

   struct kbase_ioctl_kcpu_queue_enqueue req = {
      .addr = (uint64_t)(uintptr_t)command,
      .nr_commands = 1,
      .id = kcpu->id,
   };

   return csf_ioctl(kcpu->ctx, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &req);
}

int
kbase_csf_kcpu_fence_signal(struct kbase_csf_kcpu *kcpu, int *fd)
{
   if (!kcpu || !fd) {
      errno = EINVAL;
      return -1;
   }

   struct base_fence fence = {.basep.fd = -1, .basep.stream_fd = -1};
   struct base_kcpu_command command = {
      .type = BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL,
      .info.fence.fence = (uint64_t)(uintptr_t)&fence,
   };

   if (kbase_csf_kcpu_enqueue(kcpu, &command))
      return -1;

   if (fence.basep.fd < 0) {
      errno = EPROTO;
      return -1;
   }

   *fd = fence.basep.fd;
   return 0;
}

int
kbase_csf_kcpu_cqs_wait(struct kbase_csf_kcpu *kcpu, uint64_t addr, uint32_t val)
{
   if (!kcpu) {
      errno = EINVAL;
      return -1;
   }

   struct base_cqs_wait_info wait = {.addr = addr, .val = val};
   struct base_kcpu_command command = {
      .type = BASE_KCPU_COMMAND_TYPE_CQS_WAIT,
      .info.cqs_wait = {
         .objs = (uint64_t)(uintptr_t)&wait,
         .nr_objs = 1,
      },
   };

   return kbase_csf_kcpu_enqueue(kcpu, &command);
}
