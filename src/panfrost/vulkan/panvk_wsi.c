/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 *
 * Derived from tu_wsi.c:
 * Copyright © 2016 Red Hat
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "panvk_wsi.h"
#include "panvk_instance.h"
#include "panvk_physical_device.h"
#include "panvk_kbase_device.h"

#include "vk_util.h"
#include "wsi_common.h"

#ifdef HAVE_PAN_KMOD_KBASE
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_kbase_dvfs.h"
#include "panvk_kbase_sync.h"
#include "kmod/kbase_csf.h"
#include "kmod/kbase_kmod.h"
#include "util/simple_mtx.h"
#include "vk_queue.h"
#endif

#ifdef HAVE_PAN_KMOD_KBASE
struct panvk_kbase_sync_file_device {
   struct vk_device *device;
   struct util_sync_provider *provider;
   void (*finalize)(struct util_sync_provider *provider);
   struct kbase_csf_context *ctx;
   struct kbase_csf_kcpu *pending_kcpu;
   struct kbase_csf_kcpu *immediate_kcpu;
   bool pending_failed;
   bool immediate_failed;
   struct panvk_kbase_sync_file_device *next;
};

static struct {
   simple_mtx_t lock;
   struct panvk_kbase_sync_file_device *devices;
} sync_file_devices = {
   .lock = SIMPLE_MTX_INITIALIZER,
};

static void
panvk_kbase_sync_file_device_finalize(struct util_sync_provider *provider)
{
   simple_mtx_lock(&sync_file_devices.lock);
   struct panvk_kbase_sync_file_device *state = NULL;
   struct panvk_kbase_sync_file_device **link = &sync_file_devices.devices;
   while (*link) {
      if ((*link)->provider == provider) {
         state = *link;
         *link = state->next;
         break;
      }
      link = &(*link)->next;
   }
   simple_mtx_unlock(&sync_file_devices.lock);
   assert(state);

   void (*finalize)(struct util_sync_provider *) = state->finalize;
   kbase_csf_kcpu_destroy(state->pending_kcpu);
   kbase_csf_kcpu_destroy(state->immediate_kcpu);
   kbase_csf_context_unref(state->ctx);
   free(state);
   finalize(provider);
}

static VkResult
panvk_kbase_sync_file_kcpu_error(void)
{
   return errno == ENOMEM ? VK_ERROR_OUT_OF_HOST_MEMORY :
                            VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult
panvk_kbase_sync_export_sync_file_kcpu(
   struct vk_device *device, const struct panvk_kbase_timeline_wait *waits,
   uint32_t wait_count, int *sync_file)
{
   if (!device || !sync_file || (wait_count && !waits))
      return VK_ERROR_UNKNOWN;
   *sync_file = -1;

   struct panvk_device *dev = to_panvk_device(device);
   if (!dev->kbase.ctx || !device->sync || !device->sync->finalize)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   if (kbase_kmod_dev_virtio(dev->kmod.dev) != NULL) {
      uint64_t addrs[16];
      uint64_t vals[16];
      if (wait_count > ARRAY_SIZE(addrs))
         return VK_ERROR_FEATURE_NOT_PRESENT;
      for (uint32_t i = 0; i < wait_count; i++) {
         addrs[i] = waits[i].address;
         vals[i] = waits[i].value;
      }
      int fd = -1;
      if (kbase_kmod_export_sync_file(dev->kmod.dev, addrs, vals, wait_count, &fd) < 0)
         return panvk_kbase_sync_file_kcpu_error();
      *sync_file = fd;
      return VK_SUCCESS;
   }

   simple_mtx_lock(&sync_file_devices.lock);
   struct panvk_kbase_sync_file_device *state = sync_file_devices.devices;
   while (state && state->device != device)
      state = state->next;

   if (!state) {
      state = calloc(1, sizeof(*state));
      if (!state) {
         simple_mtx_unlock(&sync_file_devices.lock);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      state->device = device;
      state->provider = device->sync;
      state->finalize = device->sync->finalize;
      state->ctx = dev->kbase.ctx;
      kbase_csf_context_ref(state->ctx);
      state->next = sync_file_devices.devices;
      sync_file_devices.devices = state;
      device->sync->finalize = panvk_kbase_sync_file_device_finalize;
   }

   struct kbase_csf_kcpu **kcpu = wait_count ? &state->pending_kcpu :
                                               &state->immediate_kcpu;
   bool *failed = wait_count ? &state->pending_failed :
                               &state->immediate_failed;
   if (*failed) {
      simple_mtx_unlock(&sync_file_devices.lock);
      return VK_ERROR_FEATURE_NOT_PRESENT;
   }
   if (!*kcpu) {
      *kcpu = kbase_csf_kcpu_create(state->ctx);
      if (!*kcpu) {
         *failed = true;
         simple_mtx_unlock(&sync_file_devices.lock);
         return panvk_kbase_sync_file_kcpu_error();
      }
   }

   /* Batch CQS waits into as few KCPU_QUEUE_ENQUEUE ioctls as possible
    * (kernel supports up to BASEP_KCPU_CQS_MAX_NUM_OBJS = 32 objs per command). */
   for (uint32_t i = 0; i < wait_count;) {
      struct base_cqs_wait_operation_info objs[32];
      uint32_t batch = MIN2(wait_count - i, (uint32_t)ARRAY_SIZE(objs));
      for (uint32_t j = 0; j < batch; j++) {
         const struct panvk_kbase_timeline_wait *w = &waits[i + j];
         if (!w->address || (w->address & 15) || !w->value) {
            simple_mtx_unlock(&sync_file_devices.lock);
            return VK_ERROR_FEATURE_NOT_PRESENT;
         }
         objs[j] = (struct base_cqs_wait_operation_info){
            .addr = w->address,
            .val = w->value - 1,
            .operation = BASEP_CQS_WAIT_OPERATION_GT,
            .data_type = BASEP_CQS_DATA_TYPE_U64,
         };
      }
      struct base_kcpu_command command = {
         .type = BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION,
         .info.cqs_wait_operation = {
            .objs = (uint64_t)(uintptr_t)objs,
            .nr_objs = batch,
         },
      };
      if (kbase_csf_kcpu_enqueue(*kcpu, &command)) {
         *failed = true;
         simple_mtx_unlock(&sync_file_devices.lock);
         return panvk_kbase_sync_file_kcpu_error();
      }
      i += batch;
   }

   int fd = -1;
   if (kbase_csf_kcpu_fence_signal(*kcpu, &fd)) {
      if (fd >= 0)
         close(fd);
      *failed = true;
      simple_mtx_unlock(&sync_file_devices.lock);
      return panvk_kbase_sync_file_kcpu_error();
   }

   simple_mtx_unlock(&sync_file_devices.lock);
   *sync_file = fd;
   return VK_SUCCESS;
}

static bool
panvk_wsi_kcpu_fences_enabled(struct panvk_physical_device *physical_device)
{
   /* Default on for native kbase WSI (uAPI >= 1.30): exports the submitted
    * image fence via KCPU sync_file and attaches it to the dma-buf on WSI
    * platforms without an async present thread (e.g. Wayland), falling back
    * to WaitForFences on the same fence if export/attach fails.  X11 sets
    * async_present_fence_wait and manages its own fence waits regardless of
    * PANVK_KBASE_DRI3=raw, so global Termux:X11 env vars do not disable
    * Wayland KCPU fences.  Set PANVK_KBASE_WSI_KCPU_FENCES=0 to force CPU
    * wait before present. */
   const char *option = getenv("PANVK_KBASE_WSI_KCPU_FENCES");
   const bool force_on = option && !strcmp(option, "1");
   if (kbase_kmod_dev_virtio(physical_device->kmod.dev))
      return false;
   return (!option || strcmp(option, "0")) &&
          panvk_physical_device_uses_kbase(physical_device) &&
          panvk_kbase_sync_type.export_sync_file &&
          (pan_kmod_driver_version_at_least(&physical_device->kmod.dev->driver,
                                            1, 30) ||
           (force_on &&
            pan_kmod_driver_version_at_least(&physical_device->kmod.dev->driver,
                                             1, 18)));
}
#else
static bool
panvk_wsi_kcpu_fences_enabled(
   UNUSED struct panvk_physical_device *physical_device)
{
   return false;
}
#endif

static VKAPI_PTR PFN_vkVoidFunction
panvk_wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(panvk_physical_device, pdevice, physicalDevice);
   struct panvk_instance *instance = to_panvk_instance(pdevice->vk.instance);

   return vk_instance_get_proc_addr_unchecked(&instance->vk, pName);
}

static bool
panvk_can_present_on_device(VkPhysicalDevice pdevice, int fd)
{
   VK_FROM_HANDLE(panvk_physical_device, phys_dev, pdevice);
   drmDevicePtr device;
   if (drmGetDevice2(fd, 0, &device) != 0)
      return false;
   /* Allow on-device presentation for all devices with bus type PLATFORM.
    * When running over virtio-kbase (virtio-gpu-kbase-pci), the Guest DRM
    * display device is on PCI. */
   bool match = device->bustype == DRM_BUS_PLATFORM;
#ifdef HAVE_PAN_KMOD_KBASE
   if (!match && device->bustype == DRM_BUS_PCI &&
       panvk_physical_device_uses_kbase(phys_dev) &&
       kbase_kmod_dev_virtio(phys_dev->kmod.dev) != NULL)
      match = true;
#endif

   drmFreeDevice(&device);

   return match;
}

VkResult
panvk_wsi_init(struct panvk_physical_device *physical_device)
{
   struct panvk_instance *instance =
      to_panvk_instance(physical_device->vk.instance);
   VkResult result;

   /* Software presentation is opt-in via PANVK_KBASE_WSI_SW=1; native dma-heap
    * WSI is the default on kbase (see panvk_kbase_wsi_mode()). */
   const bool sw_device =
      panvk_physical_device_uses_kbase(physical_device) &&
      panvk_kbase_wsi_mode() == PANVK_KBASE_WSI_SW;

   /* Termux:X11 and Winlator present raw dma-buf FDs through the DRI3
    * PixmapFromBuffers request with a private modifier (1274) and do not
    * support DRI3 fences on that path.  PANVK_KBASE_DRI3=raw/termux and the
    * WSI_X11_TERMUX=1 switch select it, matching the earlier mesa-mtk fork. */
   const char *dri3_option = getenv("PANVK_KBASE_DRI3");
   const char *termux_wsi = getenv("WSI_X11_TERMUX");
   const bool termux_raw_dri3 =
      !sw_device && !dri3_option && termux_wsi && strcmp(termux_wsi, "0") != 0;
   const bool raw_fd_dri3 =
      !sw_device &&
      (termux_raw_dri3 ||
       (dri3_option &&
        (!strcmp(dri3_option, "raw") || !strcmp(dri3_option, "termux"))));
   const bool is_virtio_kbase =
#ifdef HAVE_PAN_KMOD_KBASE
      panvk_physical_device_uses_kbase(physical_device) &&
      kbase_kmod_dev_virtio(physical_device->kmod.dev) != NULL;
#else
      false;
#endif
   const bool kcpu_fences =
      !sw_device && !is_virtio_kbase &&
      panvk_wsi_kcpu_fences_enabled(physical_device);
   const char *idle_fence_option = getenv("PANVK_KBASE_DRI3_IDLE_FENCE");
   const bool no_present_idle_fence =
      !sw_device && !raw_fd_dri3 &&
      panvk_physical_device_uses_kbase(physical_device) &&
      (!idle_fence_option || !strcmp(idle_fence_option, "0"));

   result = wsi_device_init(&physical_device->wsi_device,
                            panvk_physical_device_to_handle(physical_device),
                            panvk_wsi_proc_addr, &instance->vk.alloc, -1,
                            &instance->drirc.options,
                            &(struct wsi_device_options){
                               .sw_device = sw_device,
                               /* kbase cannot attach a GPU completion fence to
                                * the exported dma-buf, so wait for rendering
                                * before queueing the image for presentation. */
                                .wait_present_before_queue = !sw_device,
                               .x11_use_raw_fd_modifier = raw_fd_dri3,
                                .x11_no_present_idle_fence = no_present_idle_fence,
#ifdef HAVE_PAN_KMOD_KBASE
                                .x11_skip_dmabuf_sync =
                                   kbase_kmod_dev_dma_heap_is_uncached(physical_device->kmod.dev),
#endif
                            });
   if (result != VK_SUCCESS)
      return result;

    physical_device->wsi_device.export_present_fence = kcpu_fences;
    if (panvk_physical_device_uses_kbase(physical_device))
      p_atomic_set(
         &physical_device->wsi_device.cached_sync_file_import_export_result,
         VK_ERROR_FEATURE_NOT_PRESENT - 1);

   /* kbase sync state lives in userspace seqnos and cannot be copied as DRM
    * syncobj payloads. Keep even empty WSI submits on the real queue so
    * present fences are backed by the kbase submission timeline. */
   physical_device->wsi_device.disable_unordered_submits =
      panvk_physical_device_uses_kbase(physical_device);

   /* DRM format modifiers are negotiated on dma-buf based platforms (Wayland,
    * display, headless).  The X11 raw-FD / no-idle-fence paths (Termux:X11,
    * Winlator) consume only linear buffers, and wsi_common_x11.c keeps them
    * linear regardless of this flag.  PANVK_KBASE_WSI_NO_MODIFIERS=1 forces
    * the previous linear-only behaviour on every platform. */
   const char *no_mods = getenv("PANVK_KBASE_WSI_NO_MODIFIERS");
   physical_device->wsi_device.supports_modifiers =
      !is_virtio_kbase &&
      !(panvk_physical_device_uses_kbase(physical_device) && no_mods &&
        strcmp(no_mods, "0") != 0);
   physical_device->wsi_device.can_present_on_device =
      panvk_can_present_on_device;

   physical_device->vk.wsi_device = &physical_device->wsi_device;

   return VK_SUCCESS;
}

void
panvk_wsi_finish(struct panvk_physical_device *physical_device)
{
   struct panvk_instance *instance =
      to_panvk_instance(physical_device->vk.instance);

   physical_device->vk.wsi_device = NULL;
   wsi_device_finish(&physical_device->wsi_device, &instance->vk.alloc);
}

#ifdef HAVE_PAN_KMOD_KBASE
VKAPI_ATTR VkResult VKAPI_CALL
panvk_QueuePresentKHR(VkQueue _queue, const VkPresentInfoKHR *pPresentInfo)
{
   VK_FROM_HANDLE(vk_queue, queue, _queue);
   struct panvk_device *dev = to_panvk_device(queue->base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);

   if (phys_dev->kbase_dvfs)
      panvk_kbase_dvfs_notify_present(phys_dev->kbase_dvfs);

   return wsi_common_queue_present(&phys_dev->wsi_device, queue, pPresentInfo);
}
#endif
