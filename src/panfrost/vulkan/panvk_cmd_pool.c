/*
 * Copyright © 2021 Collabora Ltd.
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "panvk_cmd_pool.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "vk_common_entrypoints.h"

#include "vk_alloc.h"
#include "vk_log.h"

#define PANVK_CMD_POOL_CACHE_KEEP 8

static void
panvk_cmd_pool_give_to_caches(struct panvk_cmd_pool *pool, unsigned keep)
{
   struct panvk_bo_pool *cached[] = {
      &pool->cs_bo_pool,
      &pool->desc_bo_pool,
      &pool->tls_bo_pool,
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cached); i++) {
      if (cached[i]->cache)
         panvk_bo_pool_give_to_cache(cached[i], keep);
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_CreateCommandPool(VkDevice _device,
                        const VkCommandPoolCreateInfo *pCreateInfo,
                        const VkAllocationCallbacks *pAllocator,
                        VkCommandPool *pCmdPool)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   struct panvk_cmd_pool *pool;

   pool = vk_alloc2(&device->vk.alloc, pAllocator, sizeof(*pool), 8,
                    VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (pool == NULL)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result =
      vk_command_pool_init(&device->vk, &pool->vk, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free2(&device->vk.alloc, pAllocator, pool);
      return result;
   }

   panvk_bo_pool_init(&pool->cs_bo_pool);
   panvk_bo_pool_init(&pool->desc_bo_pool);
   panvk_bo_pool_init(&pool->varying_bo_pool);
   panvk_bo_pool_init(&pool->tls_bo_pool);
   panvk_bo_pool_init(&pool->tls_big_bo_pool);
   if (device->slab_cache_enabled) {
      pool->cs_bo_pool.cache = &device->slab_cache[PANVK_SLAB_CACHE_CS];
      pool->desc_bo_pool.cache = &device->slab_cache[PANVK_SLAB_CACHE_DESC];
      pool->tls_bo_pool.cache = &device->slab_cache[PANVK_SLAB_CACHE_TLS];
   }
   *pCmdPool = panvk_cmd_pool_to_handle(pool);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
panvk_DestroyCommandPool(VkDevice _device, VkCommandPool commandPool,
                         const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_cmd_pool, pool, commandPool);

   if (!pool)
      return;

   vk_command_pool_finish(&pool->vk);

   panvk_cmd_pool_give_to_caches(pool, 0);

   panvk_bo_pool_cleanup(&pool->cs_bo_pool);
   panvk_bo_pool_cleanup(&pool->desc_bo_pool);
   panvk_bo_pool_cleanup(&pool->varying_bo_pool);
   panvk_bo_pool_cleanup(&pool->tls_bo_pool);
   panvk_bo_pool_cleanup(&pool->tls_big_bo_pool);

   vk_free2(&device->vk.alloc, pAllocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_ResetCommandPool(VkDevice _device, VkCommandPool commandPool,
                       VkCommandPoolResetFlags flags)
{
   VK_FROM_HANDLE(panvk_cmd_pool, pool, commandPool);

   const bool release_resources =
      (flags & VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT) != 0;
   static int trim_tls = -1;
   if (trim_tls < 0) {
      const char *env = getenv("PANVK_KBASE_TRIM_TLS");
      trim_tls = (env && !strcmp(env, "1")) ? 1 : 0;
   }
   if (release_resources || trim_tls) {
      panvk_bo_pool_cleanup(&pool->tls_big_bo_pool);
   }

   VkResult result = vk_common_ResetCommandPool(_device, commandPool, flags);
   if (result == VK_SUCCESS && !release_resources)
      panvk_cmd_pool_give_to_caches(pool, PANVK_CMD_POOL_CACHE_KEEP);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
panvk_TrimCommandPool(VkDevice _device, VkCommandPool commandPool,
                      VkCommandPoolTrimFlags flags)
{
   VK_FROM_HANDLE(panvk_cmd_pool, pool, commandPool);

   panvk_cmd_pool_give_to_caches(pool, 0);
   panvk_bo_pool_cleanup(&pool->tls_big_bo_pool);
   vk_common_TrimCommandPool(_device, commandPool, flags);
}
