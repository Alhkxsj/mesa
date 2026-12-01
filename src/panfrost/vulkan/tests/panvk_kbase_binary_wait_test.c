/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

/* Binary semaphore, in-submit wait: host-block and gating probe.
 *
 * The timeline probes show a GPU-side wait gating GPU work.  This one asks the
 * same question for a *binary* semaphore, and additionally measures the thread
 * that submits:
 *
 *   producer submit (queue 0): render the round's pattern, signal binary S,
 *                              fence f_producer
 *   consumer submit (queue 1): wait S (binary), copy image -> host buffer,
 *                              fence f_consumer
 *   host: time the consumer's vkQueueSubmit call, then classify the buffer word
 *
 * Only signal-before-wait is exercised: a binary wait can be described only
 * after the signalling submission has armed the completion, which is the shape
 * this stage covers (stage README, criteria revision 1).
 *
 * The pattern changes every round and the host buffer is filled with SENTINEL
 * before each round, so a copy that escapes the wait reads either SENTINEL or
 * the previous round's pattern -- never this round's -- and is a hard failure.
 *
 * Why the wall clock: with MESA_VK_ENABLE_SUBMIT_THREAD=0 the submission runs on
 * the calling thread, so if the wait is resolved on the host the consumer's
 * vkQueueSubmit cannot return before the producer's work retires.  The producer
 * length is calibrated at run time to the target so the two outcomes differ by
 * orders of magnitude instead of by noise.  The calibration submission carries
 * no semaphore, so it cannot leave S signalled.  `fence_us` is recorded as well:
 * it runs from the consumer submit's return to its fence, so it shows the wait
 * even if some configuration moves the blocking off the calling thread.
 *
 * The producer is lengthened by stacking command buffers in one submission, not
 * by drawing more inside one: measured 2026-11-01, a single entry of ~262144
 * draws (~230 ms) fails the queue with VK_ERROR_DEVICE_LOST, while ~131072
 * (~115 ms) completes on both builds.
 *
 * argv: [rounds] [target_us]                 (defaults 2, 15000)
 *
 * Exit status: 0 when every round classified as this round's pattern; 2 on a
 * bounded fence timeout; 3 when the producer could not be calibrated to the
 * target; 1 on anything else.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   fprintf(stderr, "FAIL %s = %d (%s:%d)\n", #x, (int)_r, __FILE__, __LINE__); \
   return 1; } } while (0)

#define W 64
#define H 64
#define SENTINEL 0xFFFF00FFu
#define WAIT_TIMEOUT_NS 20000000000ull /* 20 s per bounded wait */

/* Already-built fullscreen-triangle + constant-colour pair; the runner
 * compiles them to these paths, exactly as the A-E arm does. */
#define VS_PATH "/tmp/abc/b.vert.spv"
#define FS_PATH "/tmp/abc/b.frag.spv"

/* Producer length ladder: `k` command buffers of PRODUCER_DRAWS draws each,
 * submitted together, so the calibration moves in entry-count steps.
 *
 * Measured 2026-11-01: this device drops the queue with VK_ERROR_DEVICE_LOST
 * under sustained heavy submission load, on the unmodified build as well as on
 * the change under test (stage README, revision 5), so the probe keeps both the
 * ladder and the judged rounds small -- a light run still separates a blocked
 * submit from a free one by two orders of magnitude, without accumulating the
 * load that seems to bring the fault on.  The cap refuses to judge above
 * PRODUCER_CAP_US, and the step budget bounds the calibration's own load. */
#define PRODUCER_DRAWS 2048
#define PRODUCER_K0 8
#define PRODUCER_MAX_STEPS 5
#define PRODUCER_MAX_CB 256
#define PRODUCER_CAP_US 100000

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
   VkCommandBuffer cb_producer[PRODUCER_MAX_CB], cb_consumer;
   VkFence f_producer, f_consumer;
};

static uint64_t
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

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
 * pattern keeps B = 0 so it can never collide with SENTINEL. */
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

static bool
alloc_cb_batch(const struct ctx *c, unsigned n, VkCommandBuffer *out)
{
   VkCommandBufferAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = c->cpool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = n,
   };
   return vkAllocateCommandBuffers(c->dev, &info, out) == VK_SUCCESS;
}

static int
setup(struct ctx *c)
{
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "PanVK kbase binary wait probe",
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
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &features13,
   };
   vkGetPhysicalDeviceFeatures2(c->phys, &features);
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

   /* No device extension: the wait under test is a plain core binary semaphore,
    * and the describe branch this probe exercises is not token-gated (see the
    * classification loop in csf/panvk_kbase_compute_queue.inc).  The second
    * queue, however, is only advertised while the timelineSemaphore experiment
    * is set, so the runner sets that token: it is about the queue, not about
    * the wait. */
   const float priorities[] = {1.0f, 1.0f};
   VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = c->family,
      .queueCount = 2,
      .pQueuePriorities = priorities,
   };
   features13.dynamicRendering = VK_TRUE;
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
   };
   CK(vkCreateDevice(c->phys, &device_info, NULL, &c->dev));
   vkGetDeviceQueue(c->dev, c->family, 0, &c->producer);
   vkGetDeviceQueue(c->dev, c->family, 1, &c->consumer);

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
   if (!alloc_cb_batch(c, PRODUCER_MAX_CB, c->cb_producer))
      return 1;
   c->cb_consumer = alloc_cb(c);
   if (!c->cb_consumer)
      return 1;
   VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CK(vkCreateFence(c->dev, &fence_info, NULL, &c->f_producer));
   CK(vkCreateFence(c->dev, &fence_info, NULL, &c->f_consumer));
   return 0;
}

/* Producer stream: `k` command buffers, each clearing the pass to SENTINEL and
 * drawing the pattern PRODUCER_DRAWS times, submitted together so one signal
 * covers them all.  A submission with no semaphore leaves the binary semaphore
 * untouched, which is what the calibration needs. */
static bool
record_producer(struct ctx *c, const float *pattern, unsigned k, VkSemaphore sem)
{
   if (k == 0 || k > PRODUCER_MAX_CB)
      return false;
   VkCommandBufferBeginInfo bi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = 0,
   };
   for (unsigned i = 0; i < k; i++) {
      VkCommandBuffer cb = c->cb_producer[i];
      if (vkResetCommandBuffer(cb, 0) != VK_SUCCESS)
         return false;
      if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS)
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
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           NULL, 0, NULL, 1, &to_att);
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
      vkCmdBeginRendering(cb, &ri);
      vkCmdSetViewport(cb, 0, 1, &(VkViewport){0, 0, W, H, 0.0f, 1.0f});
      vkCmdSetScissor(cb, 0, 1, &(VkRect2D){{0, 0}, {W, H}});
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pipe);
      vkCmdPushConstants(cb, c->pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pattern);
      for (unsigned d = 0; d < PRODUCER_DRAWS; d++)
         vkCmdDraw(cb, 3, 1, 0, 0);
      vkCmdEndRendering(cb);
      if (vkEndCommandBuffer(cb) != VK_SUCCESS)
         return false;
   }

   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = k,
      .pCommandBuffers = c->cb_producer,
   };
   if (sem) {
      submit.signalSemaphoreCount = 1;
      submit.pSignalSemaphores = &sem;
   }
   return vkQueueSubmit(c->producer, 1, &submit, c->f_producer) == VK_SUCCESS;
}

/* Consumer stream: copy the image to the host buffer.  The binary wait and the
 * submit itself are timed by the caller, so this only records the commands. */
static bool
record_consumer_cb(struct ctx *c)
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
   return vkEndCommandBuffer(c->cb_consumer) == VK_SUCCESS;
}

/* Time one producer-only submission: the producer's own wall clock length, used
 * by the runner as the floor a blocked consumer submit must exceed. */
static int
measure_producer(struct ctx *c, unsigned k, uint64_t *us_out)
{
   const float pattern[4] = {0.5f, 0.0f, 0.0f, 1.0f};
   if (!record_producer(c, pattern, k, VK_NULL_HANDLE))
      return 1;
   uint64_t t0 = now_us();
   if (vkWaitForFences(c->dev, 1, &c->f_producer, VK_TRUE, WAIT_TIMEOUT_NS) !=
       VK_SUCCESS) {
      fprintf(stderr, "CALIBRATION_TIMEOUT k=%u\n", k);
      return 2;
   }
   uint64_t t1 = now_us();
   if (vkResetFences(c->dev, 1, &c->f_producer) != VK_SUCCESS)
      return 1;
   *us_out = t1 - t0;
   return 0;
}

static void
teardown(struct ctx *c)
{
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
   int rounds = argc > 1 ? atoi(argv[1]) : 2;
   uint64_t target_us = argc > 2 ? (uint64_t)strtoull(argv[2], NULL, 10) : 15000;
   if (rounds <= 0 || target_us == 0) {
      fprintf(stderr, "rounds and target_us must be positive\n");
      return 1;
   }

   struct ctx c;
   memset(&c, 0, sizeof(c));
   if (setup(&c)) {
      fprintf(stderr, "SETUP_FAILED\n");
      return 1;
   }
   printf("BINARY_WAIT_SETUP family=%u rounds=%d target_us=%llu draws=%u\n",
          c.family, rounds, (unsigned long long)target_us, PRODUCER_DRAWS);
   fflush(stdout);

   /* Calibration: stack command buffers until one producer submission takes at
    * least the target, so "blocked" and "not blocked" differ by orders of
    * magnitude.  The ladder stays inside the entry-count domain on purpose: a
    * single entry long enough to reach the target on its own faults the queue. */
   unsigned k = PRODUCER_K0;
   uint64_t producer_us = 0;
   bool calibrated = false;
   for (unsigned step = 0; step < PRODUCER_MAX_STEPS && k <= PRODUCER_MAX_CB;
        step++) {
      int mr = measure_producer(&c, k, &producer_us);
      if (mr == 1) {
         fprintf(stderr, "CALIBRATION_FAILED k=%u\n", k);
         teardown(&c);
         return 1;
      }
      printf("BINARY_WAIT_CALIBRATION k=%u producer_us=%llu\n", k,
             (unsigned long long)producer_us);
      fflush(stdout);
      if (mr == 2) {
         teardown(&c);
         return 2;
      }
      if (producer_us > PRODUCER_CAP_US) {
         fprintf(stderr, "CALIBRATION_CAPPED k=%u producer_us=%llu cap_us=%u\n", k,
                 (unsigned long long)producer_us, PRODUCER_CAP_US);
         teardown(&c);
         return 3;
      }
      if (producer_us >= target_us) {
         calibrated = true;
         break;
      }
      unsigned next = k + k / 4;
      k = next > k ? next : k + 1;
   }
   if (!calibrated)
      k = PRODUCER_K0;
   printf("BINARY_WAIT_CALIBRATED k=%u producer_us=%llu target_us=%llu ok=%d\n",
          k, (unsigned long long)producer_us,
          (unsigned long long)target_us, calibrated ? 1 : 0);
   fflush(stdout);

   VkSemaphoreCreateInfo semaphore_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
   };
   VkSemaphore s = VK_NULL_HANDLE;
   CK(vkCreateSemaphore(c.dev, &semaphore_info, NULL, &s));

   unsigned pass = 0, ungated = 0, other = 0, timeouts = 0;
   uint64_t submit_min = UINT64_MAX, submit_max = 0, fence_max = 0;
   uint32_t last_raw = 0;
   int rc = 0;
   for (int r = 0; r < rounds; r++) {
      float pattern[4] = {
         (float)(r & 0xff) / 255.0f,
         (float)((r >> 8) & 0xff) / 255.0f,
         0.0f,
         1.0f,
      };
      const uint32_t want = col(pattern);

      fill_sentinel(c.bmap, W * H * 4);
      if (!record_producer(&c, pattern, k, s)) {
         fprintf(stderr, "SUBMIT_FAILED round=%d stream=producer\n", r);
         rc = 1;
         goto done;
      }
      if (!record_consumer_cb(&c)) {
         fprintf(stderr, "SUBMIT_FAILED round=%d stream=consumer\n", r);
         rc = 1;
         goto done;
      }

      /* The measurement under test: how long the calling thread spends inside
       * the consumer's vkQueueSubmit. */
      const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkSubmitInfo submit = {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &s,
         .pWaitDstStageMask = &wait_stage,
         .commandBufferCount = 1,
         .pCommandBuffers = &c.cb_consumer,
      };
      uint64_t t0 = now_us();
      VkResult submitted = vkQueueSubmit(c.consumer, 1, &submit, c.f_consumer);
      uint64_t submit_us = now_us() - t0;
      if (submitted != VK_SUCCESS) {
         fprintf(stderr, "CONSUMER_SUBMIT_FAILED round=%d VkResult=%d\n", r,
                 (int)submitted);
         rc = 1;
         goto done;
      }
      if (submit_us < submit_min)
         submit_min = submit_us;
      if (submit_us > submit_max)
         submit_max = submit_us;

      uint64_t t1 = now_us();
      VkFence fences[2] = {c.f_producer, c.f_consumer};
      VkResult fw = vkWaitForFences(c.dev, 2, fences, VK_TRUE, WAIT_TIMEOUT_NS);
      uint64_t fence_us = now_us() - t1;
      if (fence_us > fence_max)
         fence_max = fence_us;
      if (fw != VK_SUCCESS) {
         timeouts++;
         fprintf(stderr, "BINARY_WAIT_FENCE_TIMEOUT round=%d VkResult=%d\n", r,
                 (int)fw);
         printf("BINARY_WAIT_SUMMARY rounds=%d pass=%u ungated=%u other=%u timeouts=%u k=%u producer_us=%llu submit_us_min=%llu submit_us_max=%llu fence_us_max=%llu\n",
                rounds, pass, ungated, other, timeouts, k,
                (unsigned long long)producer_us,
                (unsigned long long)(submit_min == UINT64_MAX ? 0 : submit_min),
                (unsigned long long)submit_max, (unsigned long long)fence_max);
         fflush(NULL);
         _exit(2);
      }
      if (vkResetFences(c.dev, 2, fences) != VK_SUCCESS) {
         rc = 1;
         goto done;
      }

      uint32_t raw = 0;
      memcpy(&raw, c.bmap, sizeof(raw));
      last_raw = raw;
      if (raw == want) {
         pass++;
         printf("BINARY_WAIT_ROUND round=%d submit_us=%llu fence_us=%llu marker=0x%08x want=0x%08x PASS\n",
                r, (unsigned long long)submit_us, (unsigned long long)fence_us,
                raw, want);
      } else if (raw == SENTINEL) {
         ungated++;
         fprintf(stderr,
                 "BINARY_WAIT_ROUND round=%d submit_us=%llu fence_us=%llu marker=0x%08x want=0x%08x UNGATED\n",
                 r, (unsigned long long)submit_us, (unsigned long long)fence_us,
                 raw, want);
      } else {
         other++;
         fprintf(stderr,
                 "BINARY_WAIT_ROUND round=%d submit_us=%llu fence_us=%llu marker=0x%08x want=0x%08x OTHER\n",
                 r, (unsigned long long)submit_us, (unsigned long long)fence_us,
                 raw, want);
      }
      fflush(stdout);
   }

   printf("BINARY_WAIT_SUMMARY rounds=%d pass=%u ungated=%u other=%u timeouts=%u k=%u producer_us=%llu submit_us_min=%llu submit_us_max=%llu fence_us_max=%llu last=0x%08x\n",
          rounds, pass, ungated, other, timeouts, k,
          (unsigned long long)producer_us,
          (unsigned long long)(submit_min == UINT64_MAX ? 0 : submit_min),
          (unsigned long long)submit_max, (unsigned long long)fence_max, last_raw);
   fflush(stdout);

   if (!calibrated) {
      printf("BINARY_WAIT_INCONCLUSIVE k=%u producer_us=%llu target_us=%llu\n", k,
             (unsigned long long)producer_us, (unsigned long long)target_us);
      fflush(stdout);
      rc = 3;
      goto done;
   }
   if (ungated || other || pass != (unsigned)rounds) {
      rc = 1;
      goto done;
   }

   printf("BINARY_WAIT_MARKER_PASS rounds=%d markers=%u k=%u producer_us=%llu submit_us_max=%llu fence_us_max=%llu\n",
          rounds, pass, k, (unsigned long long)producer_us,
          (unsigned long long)submit_max, (unsigned long long)fence_max);
   fflush(stdout);
   rc = 0;

done:
   if (s)
      vkDestroySemaphore(c.dev, s, NULL);
   teardown(&c);
   return rc;
}
