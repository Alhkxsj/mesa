/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

/* Timeline semaphore, GPU-side gating probe.
 *
 * The sibling probe (panvk_kbase_timeline_live_test.c) shows the timeline
 * payload advances with exact values, but every submit in it is empty, so it
 * cannot show that a *wait* actually gates GPU work.  This probe does: the
 * consumer's copy of the rendered image is the only thing that can turn the
 * host-visible buffer into the round's pattern, and the host reads it only
 * after the consumer's own timeline signal arrives.
 *
 *   producer submit (queue 0): render the round's pattern into the image,
 *                              signal timeline value 2r+1
 *   consumer submit (queue 1): wait  value 2r+1, copy image -> host buffer,
 *                              signal 2r+2
 *   host: wait 2r+2 (bounded), then classify the buffer word
 *
 * Classification of the read-back word (the host fills the buffer with
 * SENTINEL before every round; the producer's render pass clears the image to
 * SENTINEL and then draws the round's pattern over it):
 *   pattern  -> the copy observed the render: the wait gated the GPU work
 *   SENTINEL -> the copy ran inside the pass before its draw, or before the
 *               pass: the image was never the pattern
 *   other    -> reported raw (e.g. the previous round's pattern), never
 *               silently accepted
 * All three outcomes other than the exact pattern are hard failures, so a copy
 * that escapes the wait can never be read as a PASS.
 *
 * Both orders are required to pass:
 *   signal-first : producer submitted, then consumer
 *   wait-first   : consumer submitted, then producer (the shape that needs the
 *                  doorbell to release a stream the firmware has already
 *                  parked on the payload)
 *
 * The device is created as API 1.3 with both the timeline-semaphore and the
 * dynamic-rendering features enabled (and the corresponding experiment tokens
 * set by the runner), because the render is recorded with dynamic rendering.
 *
 * argv: [rounds] [signal-first|wait-first]      (defaults 40 signal-first)
 *
 * Exit status: 0 only when every round classified as the pattern; 2 on a
 * bounded wait timeout (the expected outcome when the GPU wake is disabled);
 * 1 on anything else.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   fprintf(stderr, "FAIL %s = %d (%s:%d)\n", #x, (int)_r, __FILE__, __LINE__); \
   return 1; } } while (0)

#define W 64
#define H 64
#define SENTINEL 0xFFFF00FFu          /* magenta: image/host buffer as prepared */
#define WAIT_TIMEOUT_NS 10000000000ull /* 10 s per round */

/* Shaders are the already-built fullscreen-triangle + constant-colour pair the
 * A-E regression arm uses; the runner compiles them to these paths. */
#define VS_PATH "/tmp/abc/b.vert.spv"
#define FS_PATH "/tmp/abc/b.frag.spv"

struct ctx {
   VkInstance instance;
   VkPhysicalDevice phys;
   uint32_t family;
   VkDevice dev;
   VkQueue producer;
   VkQueue consumer;
   VkFormat fmt;
   VkImage img;
   VkDeviceMemory imem;
   VkImageView view;
   VkBuffer buf;
   VkDeviceMemory bmem;
   void *bmap;
   VkShaderModule vs, fs;
   VkPipelineLayout pl;
   VkPipeline pipe;
   VkCommandPool cpool;
   VkCommandBuffer cb_producer, cb_consumer;
   VkFence f_producer, f_consumer;
   PFN_vkWaitSemaphoresKHR wait_semaphores;
   PFN_vkGetSemaphoreCounterValueKHR get_counter_value;
};

static uint32_t
find_mem(const struct ctx *c, uint32_t bits, VkMemoryPropertyFlags want)
{
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(c->phys, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return UINT32_MAX;
}

/* R8G8B8A8_UNORM little-endian word: A | B<<8 | G<<16 | R<<24.  The round
 * pattern keeps B = 0 so it can never be confused with SENTINEL. */
static uint32_t
col(const float *v)
{
   return ((uint32_t)(v[3] * 255.0f + 0.5f) << 24) |
          ((uint32_t)(v[2] * 255.0f + 0.5f) << 16) |
          ((uint32_t)(v[1] * 255.0f + 0.5f) << 8) |
           (uint32_t)(v[0] * 255.0f + 0.5f);
}

static void
fill_sentinel(void *p, size_t n)
{
   uint32_t *q = p;
   for (size_t i = 0; i < n / 4; i++)
      q[i] = SENTINEL;
}

static void *
load_file(const char *path, long *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
   long n = ftell(f);
   if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
   void *data = malloc((size_t)n);
   if (!data) { fclose(f); return NULL; }
   if (fread(data, 1, (size_t)n, f) != (size_t)n) {
      fclose(f);
      free(data);
      return NULL;
   }
   fclose(f);
   *size = n;
   return data;
}

static VkShaderModule
load_shader(VkDevice dev, const char *path)
{
   long size = 0;
   void *code = load_file(path, &size);
   if (!code)
      return VK_NULL_HANDLE;
   VkShaderModuleCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)size,
      .pCode = code,
   };
   VkShaderModule mod = VK_NULL_HANDLE;
   VkResult result = vkCreateShaderModule(dev, &info, NULL, &mod);
   free(code);
   return result == VK_SUCCESS ? mod : VK_NULL_HANDLE;
}

static VkCommandBuffer
alloc_cb(const struct ctx *c)
{
   VkCommandBufferAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = c->cpool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cb = VK_NULL_HANDLE;
   if (vkAllocateCommandBuffers(c->dev, &info, &cb) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return cb;
}

static int
setup(struct ctx *c)
{
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "PanVK kbase timeline gating probe",
      .apiVersion = VK_API_VERSION_1_3,
   };
   VkInstanceCreateInfo instance_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   CK(vkCreateInstance(&instance_info, NULL, &c->instance));

   uint32_t count = 0;
   CK(vkEnumeratePhysicalDevices(c->instance, &count, NULL));
   if (!count) {
      fprintf(stderr, "no Vulkan physical device\n");
      return 1;
   }
   CK(vkEnumeratePhysicalDevices(c->instance, &count, &c->phys));

   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
   };
   VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
      .pNext = &features13,
   };
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &timeline_features,
   };
   vkGetPhysicalDeviceFeatures2(c->phys, &features);
   if (!timeline_features.timelineSemaphore) {
      fprintf(stderr, "timelineSemaphore feature is not advertised\n");
      return 1;
   }
   if (!features13.dynamicRendering) {
      fprintf(stderr, "dynamicRendering feature is not advertised\n");
      return 1;
   }

   uint32_t family_count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &family_count, NULL);
   VkQueueFamilyProperties *families = calloc(family_count, sizeof(*families));
   if (!families)
      return 1;
   vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &family_count, families);
   c->family = UINT32_MAX;
   for (uint32_t i = 0; i < family_count; i++) {
      if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
             (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) &&
          families[i].queueCount >= 2) {
         c->family = i;
         break;
      }
   }
   free(families);
   if (c->family == UINT32_MAX) {
      fprintf(stderr, "no graphics/compute family with two queues\n");
      return 1;
   }

   const char *extensions[] = {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME};
   const float priorities[] = {1.0f, 1.0f};
   VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = c->family,
      .queueCount = 2,
      .pQueuePriorities = priorities,
   };
   timeline_features.timelineSemaphore = VK_TRUE;
   features13.dynamicRendering = VK_TRUE;
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &timeline_features,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = extensions,
   };
   CK(vkCreateDevice(c->phys, &device_info, NULL, &c->dev));
   vkGetDeviceQueue(c->dev, c->family, 0, &c->producer);
   vkGetDeviceQueue(c->dev, c->family, 1, &c->consumer);

   c->wait_semaphores = (PFN_vkWaitSemaphoresKHR)
      vkGetDeviceProcAddr(c->dev, "vkWaitSemaphoresKHR");
   c->get_counter_value = (PFN_vkGetSemaphoreCounterValueKHR)
      vkGetDeviceProcAddr(c->dev, "vkGetSemaphoreCounterValueKHR");
   if (!c->wait_semaphores || !c->get_counter_value) {
      fprintf(stderr, "timeline KHR device entrypoints are missing\n");
      return 1;
   }

   c->fmt = VK_FORMAT_R8G8B8A8_UNORM;
   VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = c->fmt,
      .extent = {W, H, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   CK(vkCreateImage(c->dev, &image_info, NULL, &c->img));
   VkMemoryRequirements ireq;
   vkGetImageMemoryRequirements(c->dev, c->img, &ireq);
   uint32_t imt = find_mem(c, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (imt == UINT32_MAX)
      return 1;
   VkMemoryAllocateInfo imai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = ireq.size,
      .memoryTypeIndex = imt,
   };
   CK(vkAllocateMemory(c->dev, &imai, NULL, &c->imem));
   CK(vkBindImageMemory(c->dev, c->img, c->imem, 0));
   VkImageViewCreateInfo view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = c->img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = c->fmt,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   CK(vkCreateImageView(c->dev, &view_info, NULL, &c->view));

   VkBufferCreateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = W * H * 4,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CK(vkCreateBuffer(c->dev, &buffer_info, NULL, &c->buf));
   VkMemoryRequirements breq;
   vkGetBufferMemoryRequirements(c->dev, c->buf, &breq);
   uint32_t bmt = find_mem(c, breq.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (bmt == UINT32_MAX)
      return 1;
   VkMemoryAllocateInfo bmai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = breq.size,
      .memoryTypeIndex = bmt,
   };
   CK(vkAllocateMemory(c->dev, &bmai, NULL, &c->bmem));
   CK(vkBindBufferMemory(c->dev, c->buf, c->bmem, 0));
   CK(vkMapMemory(c->dev, c->bmem, 0, VK_WHOLE_SIZE, 0, &c->bmap));

   c->vs = load_shader(c->dev, VS_PATH);
   c->fs = load_shader(c->dev, FS_PATH);
   if (!c->vs || !c->fs) {
      fprintf(stderr, "SHADER_LOAD_FAILED %s %s\n", VS_PATH, FS_PATH);
      return 1;
   }
   VkPushConstantRange range = {
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = 16,
   };
   VkPipelineLayoutCreateInfo plci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
   };
   CK(vkCreatePipelineLayout(c->dev, &plci, NULL, &c->pl));

   VkPipelineShaderStageCreateInfo stages[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = c->vs,
         .pName = "main",
      },
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = c->fs,
         .pName = "main",
      },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
   VkRect2D sc = {{0, 0}, {W, H}};
   VkPipelineViewportStateCreateInfo vps = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .pViewports = &vp,
      .scissorCount = 1,
      .pScissors = &sc,
   };
   VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
   };
   VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   VkPipelineColorBlendAttachmentState cba = {
      .blendEnable = VK_FALSE,
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
   };
   VkPipelineColorBlendStateCreateInfo cbs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   VkPipelineRenderingCreateInfo prci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &c->fmt,
   };
   VkGraphicsPipelineCreateInfo gpci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &prci,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vps,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cbs,
      .layout = c->pl,
      .renderPass = VK_NULL_HANDLE,
   };
   CK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &c->pipe));

   VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = c->family,
   };
   CK(vkCreateCommandPool(c->dev, &pool_info, NULL, &c->cpool));
   c->cb_producer = alloc_cb(c);
   c->cb_consumer = alloc_cb(c);
   if (!c->cb_producer || !c->cb_consumer)
      return 1;
   VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CK(vkCreateFence(c->dev, &fence_info, NULL, &c->f_producer));
   CK(vkCreateFence(c->dev, &fence_info, NULL, &c->f_consumer));
   return 0;
}

/* Record the producer stream: render the pattern, then signal `value`. */
static bool
record_producer(struct ctx *c, const float *pattern, VkSemaphore sem,
                uint64_t value)
{
   if (vkResetCommandBuffer(c->cb_producer, 0) != VK_SUCCESS)
      return false;
   VkCommandBufferBeginInfo bi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   if (vkBeginCommandBuffer(c->cb_producer, &bi) != VK_SUCCESS)
      return false;
   VkImageMemoryBarrier to_att = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = c->img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   vkCmdPipelineBarrier(c->cb_producer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                        NULL, 0, NULL, 1, &to_att);
   /* loadOp CLEAR with SENTINEL, then a full-coverage draw of the pattern: the
    * pass can only ever leave the pattern behind, so a copy that escapes the
    * wait reads either SENTINEL (inside the pass, before its draw) or some
    * other stale word -- never the pattern it is judged on. */
   VkClearValue sentinel_clear = {.color = {.float32 = {1.0f, 0.0f, 1.0f, 1.0f}}};
   VkRenderingAttachmentInfo att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = c->view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue = sentinel_clear,
   };
   VkRenderingInfo ri = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {W, H}},
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &att,
   };
   vkCmdBeginRendering(c->cb_producer, &ri);
   vkCmdSetViewport(c->cb_producer, 0, 1, &(VkViewport){0, 0, W, H, 0.0f, 1.0f});
   vkCmdSetScissor(c->cb_producer, 0, 1, &(VkRect2D){{0, 0}, {W, H}});
   vkCmdBindPipeline(c->cb_producer, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pipe);
   vkCmdPushConstants(c->cb_producer, c->pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16,
                      pattern);
   vkCmdDraw(c->cb_producer, 3, 1, 0, 0);
   vkCmdEndRendering(c->cb_producer);
   if (vkEndCommandBuffer(c->cb_producer) != VK_SUCCESS)
      return false;

   const uint64_t signal_value = value;
   VkTimelineSemaphoreSubmitInfo timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &signal_value,
   };
   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &timeline,
      .commandBufferCount = 1,
      .pCommandBuffers = &c->cb_producer,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &sem,
   };
   return vkQueueSubmit(c->producer, 1, &submit, c->f_producer) == VK_SUCCESS;
}

/* Record the consumer stream: wait `value`, copy the image to the host buffer,
 * then signal `signal_value`. */
static bool
record_consumer(struct ctx *c, VkSemaphore sem, uint64_t value,
                uint64_t signal_value)
{
   if (vkResetCommandBuffer(c->cb_consumer, 0) != VK_SUCCESS)
      return false;
   VkCommandBufferBeginInfo bi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   if (vkBeginCommandBuffer(c->cb_consumer, &bi) != VK_SUCCESS)
      return false;
   VkImageMemoryBarrier to_src = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = c->img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   vkCmdPipelineBarrier(c->cb_consumer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                        &to_src);
   VkBufferImageCopy region = {
      .bufferOffset = 0,
      .bufferRowLength = 0,
      .bufferImageHeight = 0,
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageOffset = {0, 0, 0},
      .imageExtent = {W, H, 1},
   };
   vkCmdCopyImageToBuffer(c->cb_consumer, c->img,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->buf, 1,
                          &region);
   if (vkEndCommandBuffer(c->cb_consumer) != VK_SUCCESS)
      return false;

   const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const uint64_t wait_values = value;
   const uint64_t signal_values = signal_value;
   VkTimelineSemaphoreSubmitInfo timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .waitSemaphoreValueCount = 1,
      .pWaitSemaphoreValues = &wait_values,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &signal_values,
   };
   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &timeline,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &sem,
      .pWaitDstStageMask = &wait_stage,
      .commandBufferCount = 1,
      .pCommandBuffers = &c->cb_consumer,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &sem,
   };
   return vkQueueSubmit(c->consumer, 1, &submit, c->f_consumer) == VK_SUCCESS;
}

/* Release everything in reverse creation order.  The pipeline has to go before
 * the device: panvk's pipeline cache asserts that nothing cached is still
 * referenced when the device takes the cache down. */
static void
teardown(struct ctx *c, VkSemaphore chain)
{
   if (chain)
      vkDestroySemaphore(c->dev, chain, NULL);
   if (c->f_producer)
      vkDestroyFence(c->dev, c->f_producer, NULL);
   if (c->f_consumer)
      vkDestroyFence(c->dev, c->f_consumer, NULL);
   if (c->cpool)
      vkDestroyCommandPool(c->dev, c->cpool, NULL);
   if (c->pipe)
      vkDestroyPipeline(c->dev, c->pipe, NULL);
   if (c->pl)
      vkDestroyPipelineLayout(c->dev, c->pl, NULL);
   if (c->vs)
      vkDestroyShaderModule(c->dev, c->vs, NULL);
   if (c->fs)
      vkDestroyShaderModule(c->dev, c->fs, NULL);
   if (c->view)
      vkDestroyImageView(c->dev, c->view, NULL);
   if (c->img)
      vkDestroyImage(c->dev, c->img, NULL);
   if (c->imem)
      vkFreeMemory(c->dev, c->imem, NULL);
   if (c->buf)
      vkDestroyBuffer(c->dev, c->buf, NULL);
   if (c->bmem) {
      if (c->bmap) {
         vkUnmapMemory(c->dev, c->bmem);
         c->bmap = NULL;
      }
      vkFreeMemory(c->dev, c->bmem, NULL);
   }
   if (c->dev)
      vkDestroyDevice(c->dev, NULL);
   if (c->instance)
      vkDestroyInstance(c->instance, NULL);
}

int
main(int argc, char **argv)
{
   int rounds = argc > 1 ? atoi(argv[1]) : 40;
   bool wait_first = argc > 2 && !strcmp(argv[2], "wait-first");
   if (rounds <= 0) {
      fprintf(stderr, "rounds must be positive\n");
      return 1;
   }

   struct ctx c;
   memset(&c, 0, sizeof(c));
   if (setup(&c)) {
      fprintf(stderr, "SETUP_FAILED\n");
      return 1;
   }
   printf("GATED_SETUP family=%u rounds=%d order=%s\n", c.family, rounds,
          wait_first ? "wait-first" : "signal-first");
   fflush(stdout);

   VkSemaphoreTypeCreateInfo timeline_type = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
      .initialValue = 0,
   };
   VkSemaphoreCreateInfo semaphore_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &timeline_type,
   };
   VkSemaphore chain = VK_NULL_HANDLE;
   CK(vkCreateSemaphore(c.dev, &semaphore_info, NULL, &chain));

   unsigned pass = 0, ungated = 0, other = 0, timeouts = 0;
   uint32_t last_raw = 0;
   int rc = 0;
   for (int r = 0; r < rounds; r++) {
      float pattern[4] = {
         (float)(r & 0xff) / 255.0f,
         (float)((r >> 8) & 0xff) / 255.0f,
         0.0f,
         1.0f,
      };
      /* The pattern is the only source of these three words: B stays 0, while
       * SENTINEL has B = 0xff, so the classification cannot collide. */
      const uint32_t want = col(pattern);
      const uint64_t producer_value = 2ull * (uint64_t)r + 1;
      const uint64_t consumer_value = 2ull * (uint64_t)r + 2;

      fill_sentinel(c.bmap, W * H * 4);
      const bool submitted = wait_first ?
         (record_consumer(&c, chain, producer_value, consumer_value) &&
          record_producer(&c, pattern, chain, producer_value)) :
         (record_producer(&c, pattern, chain, producer_value) &&
          record_consumer(&c, chain, producer_value, consumer_value));
      if (!submitted) {
         fprintf(stderr, "SUBMIT_FAILED round=%d order=%s\n", r,
                 wait_first ? "wait-first" : "signal-first");
         rc = 1;
         goto done;
      }

      VkSemaphoreWaitInfo wait_info = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
         .semaphoreCount = 1,
         .pSemaphores = &chain,
         .pValues = &consumer_value,
      };
      VkResult waited = c.wait_semaphores(c.dev, &wait_info, WAIT_TIMEOUT_NS);
      if (waited == VK_TIMEOUT) {
         timeouts++;
         fprintf(stderr, "TIMELINE_GATED_WAIT_TIMEOUT round=%d order=%s value=%llu\n",
                 r, wait_first ? "wait-first" : "signal-first",
                 (unsigned long long)consumer_value);
         /* The consumer stream is parked on a payload nothing advances, so the
          * queue cannot be drained: report and leave, instead of blocking forever
          * in vkDeviceWaitIdle()/vkDestroyDevice() on a stream no one can retire. */
         printf("GATED_SUMMARY rounds=%d order=%s pass=%u ungated=%u other=%u timeouts=%u last=0x%08x\n",
                rounds, wait_first ? "wait-first" : "signal-first", pass,
                ungated, other, timeouts, last_raw);
         fflush(NULL);
         _exit(2);
      }
      if (waited != VK_SUCCESS) {
         fprintf(stderr, "WAIT_SEMAPHORES_FAILED round=%d VkResult=%d\n", r,
                 (int)waited);
         rc = 1;
         goto done;
      }

      uint32_t raw = 0;
      memcpy(&raw, c.bmap, sizeof(raw));
      last_raw = raw;
      if (raw == want) {
         pass++;
         printf("TIMELINE_GATED_MARKER round=%d marker=0x%08x want=0x%08x PASS\n",
                r, raw, want);
      } else if (raw == SENTINEL) {
         ungated++;
         fprintf(stderr,
                 "TIMELINE_GATED_MARKER round=%d marker=0x%08x want=0x%08x UNGATED\n",
                 r, raw, want);
      } else {
         other++;
         fprintf(stderr,
                 "TIMELINE_GATED_MARKER round=%d marker=0x%08x want=0x%08x OTHER\n",
                 r, raw, want);
      }
      fflush(stdout);

      /* Bookkeeping only: the ordering point above is the timeline value. */
      VkFence fences[2] = {c.f_producer, c.f_consumer};
      if (vkWaitForFences(c.dev, 2, fences, VK_TRUE, WAIT_TIMEOUT_NS) != VK_SUCCESS) {
         fprintf(stderr, "FENCE_WAIT_FAILED round=%d\n", r);
         rc = 1;
         goto done;
      }
      if (vkResetFences(c.dev, 2, fences) != VK_SUCCESS) {
         rc = 1;
         goto done;
      }
   }

   printf("GATED_SUMMARY rounds=%d order=%s pass=%u ungated=%u other=%u timeouts=%u last=0x%08x\n",
          rounds, wait_first ? "wait-first" : "signal-first", pass, ungated,
          other, timeouts, last_raw);
   fflush(stdout);

   if (ungated || other || pass != (unsigned)rounds) {
      rc = 1;
      goto done;
   }

   printf("TIMELINE_GATED_MARKER_PASS rounds=%d order=%s markers=%u\n", rounds,
          wait_first ? "wait-first" : "signal-first", pass);
   fflush(stdout);
   rc = 0;

done:
   teardown(&c, chain);
   return rc;
}
