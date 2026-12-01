/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>

#define VK_CHECK(call) do {                                                    \
   VkResult result_ = (call);                                                  \
   if (result_ != VK_SUCCESS) {                                                \
      fprintf(stderr, #call " failed: VkResult %d\n", result_);              \
      return 1;                                                                \
   }                                                                           \
} while (0)

/* Diagnostic bisect switch: PROBE_CASES=<n> stops after case <n>.  The queue
 * group error the new submit path can raise only surfaces while the queue is
 * being drained, so an early exit has to wait for idle exactly like the normal
 * end of the probe does -- otherwise the switch would hide the symptom it is
 * meant to isolate. */
static int
stop_after_case(int which, VkDevice device)
{
   const char *cases = getenv("PROBE_CASES");
   if (!cases || *cases == '\0' || atoi(cases) <= 0 || atoi(cases) > which)
      return 0;
   vkDeviceWaitIdle(device);
   return 1;
}

/* Staged teardown switch: PROBE_TEARDOWN=<n> performs only the first n steps of
 * the sequence the probe normally ends with (0 = none, 7 = all of it).  The
 * failures this probe shows leave every PASS line behind and only then exit
 * non-zero, so the step that owns one has to be found by widening the teardown
 * from the front; stopping earlier in the case list cannot reach it. */
static uint32_t
teardown_steps(void)
{
   const char *steps = getenv("PROBE_TEARDOWN");
   if (!steps || *steps == '\0')
      return 7;
   long value = strtol(steps, NULL, 0);
   if (value < 0 || value > 7)
      return 7;
   return (uint32_t)value;
}

int
main(void)
{
   /* Unbuffered stdout keeps the log's line order equal to program order.  With
    * the default block buffering a failing run's stderr lines land ahead of the
    * PASS lines they actually followed, which makes the log read as if an
    * earlier case had failed. */
   setvbuf(stdout, NULL, _IONBF, 0);

   VkApplicationInfo app_info = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "PanVK kbase timeline probe",
      .apiVersion = VK_API_VERSION_1_1,
   };
   VkInstanceCreateInfo instance_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app_info,
   };
   VkInstance instance = VK_NULL_HANDLE;
   VK_CHECK(vkCreateInstance(&instance_info, NULL, &instance));

   uint32_t physical_count = 0;
   VK_CHECK(vkEnumeratePhysicalDevices(instance, &physical_count, NULL));
   if (!physical_count) {
      fprintf(stderr, "no Vulkan physical device\n");
      return 1;
   }
   VkPhysicalDevice *physical_devices =
      calloc(physical_count, sizeof(*physical_devices));
   if (!physical_devices)
      return 1;
   VK_CHECK(vkEnumeratePhysicalDevices(instance, &physical_count,
                                       physical_devices));
   VkPhysicalDevice physical = physical_devices[0];
   free(physical_devices);

   VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
   };
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &timeline_features,
   };
   vkGetPhysicalDeviceFeatures2(physical, &features);
   if (!timeline_features.timelineSemaphore) {
      fprintf(stderr, "timelineSemaphore feature is not advertised\n");
      return 1;
   }

   uint32_t family_count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, NULL);
   VkQueueFamilyProperties *families =
      calloc(family_count, sizeof(*families));
   if (!families)
      return 1;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
   uint32_t family = UINT32_MAX;
   for (uint32_t i = 0; i < family_count; i++) {
      if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
             (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) &&
          families[i].queueCount >= 2) {
         family = i;
         break;
      }
   }
   free(families);
   if (family == UINT32_MAX) {
      fprintf(stderr, "no graphics/compute family with two queues\n");
      return 1;
   }

   const char *extensions[] = {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME};
   const float priorities[] = {1.0f, 1.0f};
   VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family,
      .queueCount = 2,
      .pQueuePriorities = priorities,
   };
   timeline_features.timelineSemaphore = VK_TRUE;
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &timeline_features,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = extensions,
   };
   VkDevice device = VK_NULL_HANDLE;
   VK_CHECK(vkCreateDevice(physical, &device_info, NULL, &device));

   VkQueue producer = VK_NULL_HANDLE, consumer = VK_NULL_HANDLE;
   vkGetDeviceQueue(device, family, 0, &producer);
   vkGetDeviceQueue(device, family, 1, &consumer);

   VkSemaphoreTypeCreateInfo timeline_type = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
      .initialValue = 0,
   };
   VkSemaphoreCreateInfo semaphore_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &timeline_type,
   };
   VkSemaphore first = VK_NULL_HANDLE, second = VK_NULL_HANDLE;
   VK_CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &first));
   VK_CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &second));

   const uint64_t first_signal_value = 1;
   VkTimelineSemaphoreSubmitInfo first_timeline_info = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &first_signal_value,
   };
   VkSubmitInfo first_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &first_timeline_info,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &first,
   };
   VK_CHECK(vkQueueSubmit(producer, 1, &first_submit, VK_NULL_HANDLE));

   const uint64_t wait_value = 1;
   const uint64_t second_signal_value = 2;
   const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   VkTimelineSemaphoreSubmitInfo second_timeline_info = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .waitSemaphoreValueCount = 1,
      .pWaitSemaphoreValues = &wait_value,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &second_signal_value,
   };
   VkSubmitInfo second_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &second_timeline_info,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &first,
      .pWaitDstStageMask = &wait_stage,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &second,
   };
   VK_CHECK(vkQueueSubmit(consumer, 1, &second_submit, VK_NULL_HANDLE));

   const uint64_t wait_second_value = 2;
   VkSemaphoreWaitInfo wait_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
      .semaphoreCount = 1,
      .pSemaphores = &second,
      .pValues = &wait_second_value,
   };
   PFN_vkWaitSemaphoresKHR wait_semaphores =
      (PFN_vkWaitSemaphoresKHR)vkGetDeviceProcAddr(device,
                                                   "vkWaitSemaphoresKHR");
   PFN_vkGetSemaphoreCounterValueKHR get_counter_value =
      (PFN_vkGetSemaphoreCounterValueKHR)vkGetDeviceProcAddr(
         device, "vkGetSemaphoreCounterValueKHR");
   PFN_vkSignalSemaphoreKHR signal_semaphore =
      (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(device,
                                                    "vkSignalSemaphoreKHR");
   if (!wait_semaphores || !get_counter_value || !signal_semaphore) {
      fprintf(stderr, "timeline KHR device entrypoints are missing\n");
      return 1;
   }
   VK_CHECK(wait_semaphores(device, &wait_info, 10000000000ull));

   uint64_t value = 0;
   VK_CHECK(get_counter_value(device, second, &value));
   if (value < wait_second_value) {
      fprintf(stderr, "timeline payload %llu < expected %llu\n",
              (unsigned long long)value,
              (unsigned long long)wait_second_value);
      return 1;
   }
   printf("TIMELINE_CROSS_QUEUE_PASS family=%u value=%llu\n", family,
          (unsigned long long)value);
   if (stop_after_case(1, device))
      return 0;

   VkSemaphoreSignalInfo host_signal = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
      .semaphore = second,
      .value = 3,
   };
   VK_CHECK(signal_semaphore(device, &host_signal));
   VK_CHECK(get_counter_value(device, second, &value));
   if (value != 3) {
      fprintf(stderr, "host signal counter %llu != 3\n",
              (unsigned long long)value);
      return 1;
   }
   printf("TIMELINE_HOST_SIGNAL_PASS value=%llu\n", (unsigned long long)value);
   if (stop_after_case(2, device))
      return 0;

   VkSemaphore parallel_signals[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
   for (uint32_t i = 0; i < 2; i++)
      VK_CHECK(vkCreateSemaphore(device, &semaphore_info, NULL,
                                 &parallel_signals[i]));

   const uint64_t parallel_values[2] = {4, 6};
   VkTimelineSemaphoreSubmitInfo parallel_timeline_infos[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
         .signalSemaphoreValueCount = 1,
         .pSignalSemaphoreValues = &parallel_values[0],
      },
      {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
         .signalSemaphoreValueCount = 1,
         .pSignalSemaphoreValues = &parallel_values[1],
      },
   };
   VkSubmitInfo parallel_submits[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &parallel_timeline_infos[0],
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &parallel_signals[0],
      },
      {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &parallel_timeline_infos[1],
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &parallel_signals[1],
      },
   };
   VK_CHECK(vkQueueSubmit(producer, 1, &parallel_submits[0], VK_NULL_HANDLE));
   VK_CHECK(vkQueueSubmit(consumer, 1, &parallel_submits[1], VK_NULL_HANDLE));

   VkSemaphoreWaitInfo parallel_wait = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
      .semaphoreCount = 2,
      .pSemaphores = parallel_signals,
      .pValues = parallel_values,
   };
   VK_CHECK(wait_semaphores(device, &parallel_wait, 10000000000ull));
   for (uint32_t i = 0; i < 2; i++) {
      VK_CHECK(get_counter_value(device, parallel_signals[i], &value));
      if (value != parallel_values[i]) {
         fprintf(stderr, "parallel timeline payload[%u] %llu != %llu\n", i,
                 (unsigned long long)value,
                 (unsigned long long)parallel_values[i]);
         return 1;
      }
   }
   printf("TIMELINE_MULTI_QUEUE_SIGNALS_PASS values=%llu,%llu\n",
          (unsigned long long)parallel_values[0],
          (unsigned long long)parallel_values[1]);
   if (stop_after_case(3, device))
      return 0;

   VkSemaphore ordered = VK_NULL_HANDLE;
   VK_CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &ordered));
   const uint64_t ordered_values[2] = {4, 6};
   VkTimelineSemaphoreSubmitInfo ordered_first_timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &ordered_values[0],
   };
   VkSubmitInfo ordered_first_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &ordered_first_timeline,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &ordered,
   };
   VK_CHECK(vkQueueSubmit(producer, 1, &ordered_first_submit,
                          VK_NULL_HANDLE));

   VkTimelineSemaphoreSubmitInfo ordered_second_timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &ordered_values[1],
   };
   VkSubmitInfo ordered_second_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &ordered_second_timeline,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &ordered,
   };
   VK_CHECK(vkQueueSubmit(consumer, 1, &ordered_second_submit,
                          VK_NULL_HANDLE));

   VkSemaphoreWaitInfo ordered_wait = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
      .semaphoreCount = 1,
      .pSemaphores = &ordered,
      .pValues = &ordered_values[1],
   };
   VK_CHECK(wait_semaphores(device, &ordered_wait, 10000000000ull));
   VK_CHECK(get_counter_value(device, ordered, &value));
   if (value != ordered_values[1]) {
      fprintf(stderr, "ordered timeline payload %llu != %llu\n",
              (unsigned long long)value,
              (unsigned long long)ordered_values[1]);
      return 1;
   }
   printf("TIMELINE_ORDERED_SIGNAL_PASS values=%llu,%llu\n",
          (unsigned long long)ordered_values[0],
          (unsigned long long)ordered_values[1]);
   if (stop_after_case(4, device))
      return 0;

   VkSemaphore reverse = VK_NULL_HANDLE;
   VkSemaphoreTypeCreateInfo reverse_type = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
      .initialValue = 0,
   };
   VkSemaphoreCreateInfo reverse_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &reverse_type,
   };
   VK_CHECK(vkCreateSemaphore(device, &reverse_info, NULL, &reverse));

   /* Submit the consumer wait before the producer signal. The assisted queue
    * worker waits for the producer's eventfd completion before publishing the
    * consumer stream, so this also checks Vulkan wait-before-signal ordering. */
   const uint64_t reverse_wait_value = 1;
   const uint64_t reverse_signal_value = 1;
   VkTimelineSemaphoreSubmitInfo reverse_wait_timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .waitSemaphoreValueCount = 1,
      .pWaitSemaphoreValues = &reverse_wait_value,
   };
   VkSubmitInfo reverse_wait_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &reverse_wait_timeline,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &reverse,
      .pWaitDstStageMask = &wait_stage,
   };
   VK_CHECK(vkQueueSubmit(consumer, 1, &reverse_wait_submit, VK_NULL_HANDLE));

   VkTimelineSemaphoreSubmitInfo reverse_signal_timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = &reverse_signal_value,
   };
   VkSubmitInfo reverse_signal_submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &reverse_signal_timeline,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &reverse,
   };
   VK_CHECK(vkQueueSubmit(producer, 1, &reverse_signal_submit,
                          VK_NULL_HANDLE));
   VkSemaphoreWaitInfo reverse_cpu_wait = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
      .semaphoreCount = 1,
      .pSemaphores = &reverse,
      .pValues = &reverse_wait_value,
   };
   VK_CHECK(wait_semaphores(device, &reverse_cpu_wait, 10000000000ull));
   VK_CHECK(get_counter_value(device, reverse, &value));
   if (value != reverse_wait_value) {
      fprintf(stderr, "reverse timeline counter %llu != 1\n",
              (unsigned long long)value);
      return 1;
   }
   printf("TIMELINE_WAIT_BEFORE_SIGNAL_PASS value=%llu\n",
          (unsigned long long)value);
   if (stop_after_case(5, device))
      return 0;
   const uint32_t steps = teardown_steps();
   if (steps < 1)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 1 destroy(reverse)\n");
   vkDestroySemaphore(device, reverse, NULL);

   if (steps < 2)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 2 deviceWaitIdle\n");
   VK_CHECK(vkDeviceWaitIdle(device));

   if (steps < 3)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 3 destroy(ordered)\n");
   vkDestroySemaphore(device, ordered, NULL);

   if (steps < 4)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 4 destroy(parallel x2)\n");
   for (uint32_t i = 0; i < 2; i++)
      vkDestroySemaphore(device, parallel_signals[i], NULL);

   if (steps < 5)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 5 destroy(second,first)\n");
   vkDestroySemaphore(device, second, NULL);
   vkDestroySemaphore(device, first, NULL);

   if (steps < 6)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 6 destroyDevice\n");
   vkDestroyDevice(device, NULL);

   if (steps < 7)
      return 0;
   fprintf(stderr, "TEARDOWN_STEP 7 destroyInstance\n");
   vkDestroyInstance(instance, NULL);
   return 0;
}
