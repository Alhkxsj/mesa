/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_dvfs.h"

#include "pan_model.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "util/log.h"
#include "util/macros.h"
#include "util/os_misc.h"
#include "util/os_time.h"
#include "util/timespec.h"

#define KBASE_SYSFS_PATH_SIZE 512
#define KBASE_FREQUENCY_LIST_SIZE 2048

static bool
kbase_sysfs_read(const char *dir, const char *name, char *value,
                 size_t value_size)
{
   char path[1024];
   int path_len = snprintf(path, sizeof(path), "%s/%s", dir, name);
   if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
      errno = ENAMETOOLONG;
      return false;
   }

   int fd = open(path, O_RDONLY | O_CLOEXEC);
   if (fd < 0)
      return false;

   ssize_t len = read(fd, value, value_size - 1);
   int saved_errno = errno;
   close(fd);
   errno = saved_errno;
   if (len <= 0)
      return false;

   while (len > 0 && isspace((unsigned char)value[len - 1]))
      len--;
   value[len] = '\0';
   return true;
}

static bool
kbase_sysfs_write(const char *dir, const char *name, const char *value)
{
   char path[1024];
   int path_len = snprintf(path, sizeof(path), "%s/%s", dir, name);
   if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
      errno = ENAMETOOLONG;
      return false;
   }

   int fd = open(path, O_WRONLY | O_CLOEXEC);
   if (fd < 0)
      return false;

   size_t len = strlen(value);
   ssize_t written = write(fd, value, len);
   int saved_errno = errno;
   close(fd);
   errno = saved_errno;
   if (written == (ssize_t)len)
      return true;
   if (written >= 0)
      errno = EIO;
   return false;
}

static bool
kbase_sysfs_has_value(const char *values, const char *wanted)
{
   const size_t wanted_len = strlen(wanted);
   const char *start = values;

   while (*start) {
      while (*start && isspace((unsigned char)*start))
         start++;

      const char *end = start;
      while (*end && !isspace((unsigned char)*end))
         end++;

      if ((size_t)(end - start) == wanted_len &&
          !strncmp(start, wanted, wanted_len))
         return true;

      start = end;
   }

   return false;
}

static bool
kbase_parse_frequencies(const char *values, uint32_t requested,
                        uint32_t *min_freq, uint32_t *max_freq,
                        bool *requested_available)
{
   char frequencies[KBASE_FREQUENCY_LIST_SIZE];
   snprintf(frequencies, sizeof(frequencies), "%s", values);

   *min_freq = UINT32_MAX;
   *max_freq = 0;
   *requested_available = false;

   char *saveptr = NULL;
   for (char *token = strtok_r(frequencies, " \t\r\n", &saveptr); token;
        token = strtok_r(NULL, " \t\r\n", &saveptr)) {
      char *end = NULL;
      errno = 0;
      unsigned long freq = strtoul(token, &end, 10);
      if (errno || end == token || !end || *end || token[0] == '-' ||
          freq > UINT32_MAX)
         return false;

      if ((uint32_t)freq < *min_freq)
         *min_freq = (uint32_t)freq;
      if ((uint32_t)freq > *max_freq)
         *max_freq = (uint32_t)freq;
      *requested_available |= requested == freq;
   }

   return *max_freq != 0;
}

static bool
kbase_find_dvfs_sysfs(const char *device_path, char *sysfs,
                      char *available_frequencies)
{
   const char *device_name = strrchr(device_path, '/');
   device_name = device_name ? device_name + 1 : device_path;

   int len = snprintf(sysfs, KBASE_SYSFS_PATH_SIZE,
                      "/sys/class/devfreq/%s", device_name);
   if (len >= 0 && (size_t)len < KBASE_SYSFS_PATH_SIZE &&
       kbase_sysfs_read(sysfs, "available_frequencies", available_frequencies,
                        KBASE_FREQUENCY_LIST_SIZE))
      return true;

   len = snprintf(sysfs, KBASE_SYSFS_PATH_SIZE, "/sys/class/misc/%s/device",
                  device_name);
   if (len >= 0 && (size_t)len < KBASE_SYSFS_PATH_SIZE &&
       kbase_sysfs_read(sysfs, "available_frequencies", available_frequencies,
                        KBASE_FREQUENCY_LIST_SIZE))
      return true;

   char devfreq_dir[256];
   len = snprintf(devfreq_dir, sizeof(devfreq_dir),
                  "/sys/class/misc/%s/device/devfreq", device_name);
   if (len < 0 || (size_t)len >= sizeof(devfreq_dir))
      return false;

   DIR *dir = opendir(devfreq_dir);
   if (!dir)
      return false;

   struct dirent *entry;
   while ((entry = readdir(dir))) {
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
         continue;

      len = snprintf(sysfs, KBASE_SYSFS_PATH_SIZE, "/sys/class/devfreq/%s",
                     entry->d_name);
      if (len >= 0 && (size_t)len < KBASE_SYSFS_PATH_SIZE &&
          kbase_sysfs_read(sysfs, "available_frequencies",
                           available_frequencies,
                           KBASE_FREQUENCY_LIST_SIZE)) {
         closedir(dir);
         return true;
      }
   }

   closedir(dir);
   return false;
}

static bool
kbase_select_frequency_files(const char *sysfs, const char **min_name,
                             const char **max_name)
{
   char value[32];
   if (kbase_sysfs_read(sysfs, "scaling_min_freq", value, sizeof(value))) {
      *min_name = "scaling_min_freq";
      *max_name = "scaling_max_freq";
      return true;
   }

   if (kbase_sysfs_read(sysfs, "min_freq", value, sizeof(value))) {
      *min_name = "min_freq";
      *max_name = "max_freq";
      return true;
   }

   return false;
}

static bool
kbase_set_frequency_range(const char *sysfs, const char *min_name,
                          const char *max_name, uint32_t min_freq,
                          uint32_t max_freq)
{
   char min_value[32], max_value[32];
   snprintf(min_value, sizeof(min_value), "%u\n", min_freq);
   snprintf(max_value, sizeof(max_value), "%u\n", max_freq);

   char current_min_value[32];
   uint32_t current_min = 0;
   if (kbase_sysfs_read(sysfs, min_name, current_min_value,
                        sizeof(current_min_value)))
      current_min = strtoul(current_min_value, NULL, 10);

   if (max_freq < current_min) {
      return kbase_sysfs_write(sysfs, min_name, min_value) &&
             kbase_sysfs_write(sysfs, max_name, max_value);
   }

   return kbase_sysfs_write(sysfs, max_name, max_value) &&
          kbase_sysfs_write(sysfs, min_name, min_value);
}

void
panvk_kbase_configure_dvfs(const char *device_path)
{
   const char *option = os_get_option("PANVK_KBASE_DVFS");
   if (!option || !option[0] || !strcmp(option, "none"))
      return;

   char sysfs[KBASE_SYSFS_PATH_SIZE];
   char available_frequencies[KBASE_FREQUENCY_LIST_SIZE];
   if (!kbase_find_dvfs_sysfs(device_path, sysfs, available_frequencies)) {
      mesa_logd("kbase: PANVK_KBASE_DVFS=%s ignored: no readable GPU devfreq "
                "interface for %s",
                option, device_path);
      return;
   }

   bool auto_mode = !strcmp(option, "auto");
   bool default_mode = !strcmp(option, "default");
   bool max_mode = !strcmp(option, "max");
   uint32_t requested = 0;

   if (!auto_mode && !default_mode && !max_mode) {
      char *end = NULL;
      errno = 0;
      unsigned long parsed = strtoul(option, &end, 10);
      if (errno || end == option || !end || *end || option[0] == '-' ||
          parsed > UINT32_MAX)
         goto invalid_option;
      requested = parsed;
   }

   uint32_t min_freq, max_freq;
   bool requested_available;
   if (!kbase_parse_frequencies(available_frequencies, requested, &min_freq,
                                &max_freq, &requested_available)) {
      mesa_logw("kbase: cannot parse available GPU frequencies from %s",
                sysfs);
      return;
   }

   const char *min_name, *max_name;
   if (!kbase_select_frequency_files(sysfs, &min_name, &max_name)) {
      mesa_logw("kbase: PANVK_KBASE_DVFS=%s could not configure %s: %s",
                option, sysfs, strerror(errno));
      return;
   }

   if (max_mode) {
      requested = max_freq;
      requested_available = true;
   }

   if (auto_mode || default_mode) {
      const char *governor =
         default_mode ? "quickstep" : "quickstep_use_mcu";
      char available_governors[256];
      if (!kbase_sysfs_read(sysfs, "available_governors", available_governors,
                            sizeof(available_governors)))
         goto write_failed;

      if (auto_mode &&
          !kbase_sysfs_has_value(available_governors, governor))
         governor = "capacity_use_mcu";

      if (!kbase_sysfs_has_value(available_governors, governor)) {
         mesa_logw("kbase: requested DVFS governor is unavailable (%s)",
                   available_governors);
         return;
      }

      if (!kbase_set_frequency_range(sysfs, min_name, max_name, min_freq,
                                     max_freq))
         goto write_failed;

      char governor_value[64];
      snprintf(governor_value, sizeof(governor_value), "%s\n", governor);
      if (!kbase_sysfs_write(sysfs, "governor", governor_value))
         goto write_failed;

      mesa_logi("kbase: GPU DVFS governor %s, range %u-%u", governor,
                min_freq, max_freq);
      return;
   }

   if (!requested_available) {
      mesa_logw("kbase: requested GPU frequency %u is unavailable (%s)",
                requested, available_frequencies);
      return;
   }

   if (!kbase_set_frequency_range(sysfs, min_name, max_name, requested,
                                  requested))
      goto write_failed;

   mesa_logi("kbase: GPU frequency fixed at %u", requested);
   return;

invalid_option:
   mesa_logw("kbase: invalid PANVK_KBASE_DVFS value '%s' "
             "(expected auto, default, max, none, or a frequency)",
             option);
   return;

write_failed:
   mesa_logw("kbase: PANVK_KBASE_DVFS=%s could not configure %s: %s", option,
             sysfs, strerror(errno));
}

/* -----------------------------------------------------------------------
 * MediaTek Dimensity lazy GPU + DDR boost with two-lock flock(2)
 * multi-process anti-clobber & optional power_policy idle hysteresis.
 *
 * Enabled by default on Dimensity flagship Mali-G720 (9300+ / MT6989) and
 * Mali-G925 (9400 / 9400+ / MT6991); set PANVK_KBASE_MTK_BOOST=0 to disable.
 * Other GPUs keep upstream DVFS behavior unless PANVK_KBASE_MTK_BOOST=1.
 * ----------------------------------------------------------------------- */
#define KBASE_MTK_GED_BRIDGE_BOOST_GPU_FREQ  0xC0286703u
#define KBASE_MTK_GED_BRIDGE_GPU_HINT_TO_CPU 0xC028670Du
#define KBASE_MTK_GED_FALLBACK_IDLE_OPP      42u
#define KBASE_MTK_ANLAND_LOCK_DIR            "/run/anland-mobilegl"
#define KBASE_MTK_BOOST_LOCK_NAME            ".panvk_mtk_boost.lock"
#define KBASE_MTK_ACTIVE_LOCK_NAME           ".panvk_mtk_active.lock"
#define KBASE_MTK_BOOST_LOCK_FALLBACK        "/tmp/.panvk_mtk_boost.lock"
#define KBASE_MTK_ACTIVE_LOCK_FALLBACK       "/tmp/.panvk_mtk_active.lock"

struct kbase_ged_bridge_package {
   uint32_t ui32FunctionID;
   int32_t i32Size;
   uint64_t pvParamIn;
   int32_t i32InBufferSize;
   int32_t pad0;
   uint64_t pvParamOut;
   int32_t i32OutBufferSize;
   int32_t pad1;
};

struct panvk_kbase_dvfs_state {
   struct panvk_kbase_dvfs_state *next;
   pthread_mutex_t power_lock;
   pthread_cond_t power_cond;
   pthread_t power_thread;
   bool power_lock_init;
   bool power_thread_started;
   bool power_stop;
   bool power_always_on;
   bool mtk_boost_enabled;
   bool mtk_boost_applied;
   bool ged_boosted;
   bool dcs_mode_written;
   bool custom_boost_written;
   bool ddr_boost_enabled;
   bool ddr_boosted;
   bool boost_lock_held;
   bool active_lock_held;
   int boost_lock_fd;
   int active_lock_fd;
   uint32_t mtk_idle_opp_idx;
   uint64_t ddr_max_freq_hz;
   uint64_t boost_refresh_interval_ticks;
   uint64_t last_boost_refresh_ticks;
   int64_t last_active_ns;
   int64_t hysteresis_ns;
   char ddr_max_freq_str[32];
   char boost_lock_path[256];
   char active_lock_path[256];
   char orig_power_policy[64];
};

static pthread_mutex_t g_dvfs_list_lock = PTHREAD_MUTEX_INITIALIZER;
static struct panvk_kbase_dvfs_state *g_dvfs_list_head = NULL;

static void
kbase_dvfs_list_add(struct panvk_kbase_dvfs_state *state)
{
   pthread_mutex_lock(&g_dvfs_list_lock);
   state->next = g_dvfs_list_head;
   g_dvfs_list_head = state;
   pthread_mutex_unlock(&g_dvfs_list_lock);
}

static bool
kbase_dvfs_list_remove(struct panvk_kbase_dvfs_state *state)
{
   bool found = false;
   pthread_mutex_lock(&g_dvfs_list_lock);
   struct panvk_kbase_dvfs_state **pp = &g_dvfs_list_head;
   while (*pp) {
      if (*pp == state) {
         *pp = state->next;
         state->next = NULL;
         found = true;
         break;
      }
      pp = &(*pp)->next;
   }
   pthread_mutex_unlock(&g_dvfs_list_lock);
   return found;
}

static bool
kbase_ged_ioctl(int fd, uint32_t request, const void *in_buf, int32_t in_size,
                void *out_buf, int32_t out_size)
{
   STATIC_ASSERT(sizeof(struct kbase_ged_bridge_package) == 40);
   struct kbase_ged_bridge_package pkg = {
      .ui32FunctionID = request,
      .i32Size = (int32_t)sizeof(pkg),
      .pvParamIn = (uint64_t)(uintptr_t)in_buf,
      .i32InBufferSize = in_size,
      .pvParamOut = (uint64_t)(uintptr_t)out_buf,
      .i32OutBufferSize = out_size,
   };
   return ioctl(fd, (unsigned long)request, &pkg) == 0;
}

static uint32_t
kbase_mtk_detect_idle_opp_index(void)
{
   char buf[32];
   if (kbase_sysfs_read("/sys/kernel/ged/hal", "total_gpu_freq_level_count",
                        buf, sizeof(buf))) {
      char *end = NULL;
      errno = 0;
      unsigned long count = strtoul(buf, &end, 10);
      if (!errno && end != buf && end && !*end && count >= 2 && count <= 256)
         return (uint32_t)(count - 1);
   }
   return KBASE_MTK_GED_FALLBACK_IDLE_OPP;
}

static inline uint64_t
kbase_dvfs_now_ticks(void)
{
#if defined(__aarch64__)
   uint64_t cnt;
   __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
   return cnt;
#else
   return (uint64_t)os_time_get_nano();
#endif
}

static uint64_t
kbase_dvfs_ms_to_ticks(uint64_t ms)
{
   if (ms == 0)
      return 0;
#if defined(__aarch64__)
   uint64_t freq = 0;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
   if (freq > 0)
      return (freq * ms) / 1000ull;
#endif
   return ms * 1000000ull;
}

static bool
kbase_mtk_detect_ddr_max_freq(char *out, size_t out_size, uint64_t *out_hz)
{
   char buf[KBASE_FREQUENCY_LIST_SIZE];
   uint64_t best = 0;

   if (kbase_sysfs_read("/sys/class/devfreq/mtk-dvfsrc-devfreq", "max_freq",
                        buf, sizeof(buf))) {
      char *end = NULL;
      errno = 0;
      unsigned long long val = strtoull(buf, &end, 10);
      if (!errno && end != buf && end && !*end && val > 0)
         best = (uint64_t)val;
   }

   if (best == 0 &&
       kbase_sysfs_read("/sys/class/devfreq/mtk-dvfsrc-devfreq",
                        "available_frequencies", buf, sizeof(buf))) {
      char *saveptr = NULL;
      for (char *tok = strtok_r(buf, " \t\r\n", &saveptr); tok;
           tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
         char *end = NULL;
         errno = 0;
         unsigned long long val = strtoull(tok, &end, 10);
         if (!errno && end != tok && end && !*end && (uint64_t)val > best)
            best = (uint64_t)val;
      }
   }

   if (best == 0)
      return false;

   if (out_hz)
      *out_hz = best;

   int n = snprintf(out, out_size, "%" PRIu64 "\n", best);
   return n > 0 && (size_t)n < out_size;
}

static void
kbase_mtk_resolve_lock_paths(struct panvk_kbase_dvfs_state *state)
{
   const char *dir = getenv("PANVK_KBASE_LOCK_DIR");
   if (!dir || !dir[0]) {
      if (access(KBASE_MTK_ANLAND_LOCK_DIR, W_OK | X_OK) == 0)
         dir = KBASE_MTK_ANLAND_LOCK_DIR;
      else
         dir = "/tmp";
   }

   snprintf(state->boost_lock_path, sizeof(state->boost_lock_path), "%s/%s",
            dir, KBASE_MTK_BOOST_LOCK_NAME);
   snprintf(state->active_lock_path, sizeof(state->active_lock_path), "%s/%s",
            dir, KBASE_MTK_ACTIVE_LOCK_NAME);
}

static int
kbase_open_lockfile(const char *primary, const char *fallback)
{
   int fd = open(primary, O_RDONLY | O_CLOEXEC);
   if (fd >= 0)
      return fd;
   fd = open(primary, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
   if (fd >= 0)
      return fd;
   if (strcmp(primary, fallback) != 0) {
      fd = open(fallback, O_RDONLY | O_CLOEXEC);
      if (fd >= 0)
         return fd;
      return open(fallback, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
   }
   return -1;
}

static bool
kbase_lock_acquire_shared(const char *primary, const char *fallback,
                          int *fd_out, bool *held_out)
{
   if (*held_out)
      return true;

   int fd = kbase_open_lockfile(primary, fallback);
   if (fd < 0)
      return false;

   int rc;
   do {
      rc = flock(fd, LOCK_SH);
   } while (rc < 0 && errno == EINTR);

   if (rc < 0) {
      close(fd);
      return false;
   }

   *fd_out = fd;
   *held_out = true;
   return true;
}

static int
kbase_lock_release_and_probe_last(const char *primary, const char *fallback,
                                  int *fd_ptr, bool *held_ptr)
{
   if (*held_ptr) {
      if (*fd_ptr >= 0)
         close(*fd_ptr);
      *fd_ptr = -1;
      *held_ptr = false;
   }

   int probe = kbase_open_lockfile(primary, fallback);
   if (probe < 0)
      return -2;

   int rc;
   do {
      rc = flock(probe, LOCK_EX | LOCK_NB);
   } while (rc < 0 && errno == EINTR);

   if (rc == 0)
      return probe;

   close(probe);
   return -1;
}

static bool
kbase_read_active_power_policy(char *out, size_t out_size)
{
   char buf[128];
   if (!kbase_sysfs_read("/sys/class/misc/mali0/device", "power_policy",
                         buf, sizeof(buf)))
      return false;

   const char *lbr = strchr(buf, '[');
   const char *rbr = lbr ? strchr(lbr + 1, ']') : NULL;
   if (!lbr || !rbr || rbr <= lbr + 1)
      return false;

   size_t len = (size_t)(rbr - (lbr + 1));
   if (len >= out_size)
      len = out_size - 1;
   memcpy(out, lbr + 1, len);
   out[len] = '\0';
   return true;
}

static void
kbase_restore_power_policy_if_last(struct panvk_kbase_dvfs_state *state)
{
   int probe = kbase_lock_release_and_probe_last(
      state->active_lock_path, KBASE_MTK_ACTIVE_LOCK_FALLBACK,
      &state->active_lock_fd, &state->active_lock_held);

   if (probe == -1)
      return;

   char restore[72];
   snprintf(restore, sizeof(restore), "%s\n",
            state->orig_power_policy[0]
               ? state->orig_power_policy
               : "coarse_demand");
   kbase_sysfs_write("/sys/class/misc/mali0/device", "power_policy", restore);

   if (probe >= 0)
      close(probe);
}

static void
kbase_apply_mtk_boost_hw(struct panvk_kbase_dvfs_state *state)
{
   kbase_lock_acquire_shared(state->boost_lock_path,
                             KBASE_MTK_BOOST_LOCK_FALLBACK,
                             &state->boost_lock_fd,
                             &state->boost_lock_held);

   int ged_fd = open("/proc/ged", O_RDONLY | O_CLOEXEC);
   if (ged_fd >= 0) {
      int32_t hint_in[3] = { 0, (int32_t)getpid(), 2 };
      int32_t hint_out[3] = { 0, 0, 0 };
      kbase_ged_ioctl(ged_fd, KBASE_MTK_GED_BRIDGE_GPU_HINT_TO_CPU, hint_in,
                      (int32_t)sizeof(hint_in), hint_out,
                      (int32_t)sizeof(hint_out));

      uint32_t boost_level = state->mtk_idle_opp_idx;
      int32_t err_out = -1;
      if (kbase_ged_ioctl(ged_fd, KBASE_MTK_GED_BRIDGE_BOOST_GPU_FREQ,
                          &boost_level, (int32_t)sizeof(boost_level), &err_out,
                          (int32_t)sizeof(err_out)) &&
          err_out == 0) {
         state->ged_boosted = true;
      }

      close(ged_fd);
   }

   if (kbase_sysfs_write("/sys/kernel/ged/hal", "dcs_mode", "0\n")) {
      state->dcs_mode_written = true;
   } else if (errno != ENOENT) {
      mesa_logw("kbase: failed to disable GED dcs_mode: %s", strerror(errno));
   }

   if (kbase_sysfs_write("/sys/kernel/ged/hal", "custom_boost_gpu_freq",
                         "0\n")) {
      state->custom_boost_written = true;
   } else if (errno != ENOENT) {
      mesa_logw("kbase: failed to set GED custom_boost_gpu_freq: %s",
                strerror(errno));
   }

   if (state->ddr_boost_enabled && state->ddr_max_freq_str[0]) {
      if (kbase_sysfs_write("/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace",
                            "set_freq", state->ddr_max_freq_str)) {
         state->ddr_boosted = true;
      } else if (errno != ENOENT) {
         mesa_logw("kbase: failed to boost DDR freq via mtk-dvfsrc-devfreq "
                   "set_freq: %s",
                   strerror(errno));
      }
   }

   __atomic_store_n(&state->last_boost_refresh_ticks, kbase_dvfs_now_ticks(),
                    __ATOMIC_RELAXED);
   __atomic_store_n(&state->mtk_boost_applied, true, __ATOMIC_RELEASE);
}

static void
kbase_refresh_mtk_boost_if_clobbered(struct panvk_kbase_dvfs_state *state)
{
   /* Android vendor power daemons (e.g. OPlus urcc-service) periodically reset
    * DVFSRC set_freq and GED custom_boost_gpu_freq while a chroot/container
    * Vulkan app is actively rendering. Check the lightweight sysfs nodes at
    * low cadence and re-assert only when clobbered. */
   if (state->ddr_boosted && state->ddr_max_freq_str[0] &&
       state->ddr_max_freq_hz > 0) {
      char buf[64];
      if (kbase_sysfs_read("/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace",
                           "set_freq", buf, sizeof(buf))) {
         char *end = NULL;
         errno = 0;
         unsigned long long cur = strtoull(buf, &end, 10);
         if (errno || end == buf || cur < state->ddr_max_freq_hz) {
            kbase_sysfs_write("/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace",
                              "set_freq", state->ddr_max_freq_str);
         }
      }
   }

   if (state->custom_boost_written) {
      char buf[128];
      if (kbase_sysfs_read("/sys/kernel/ged/hal", "custom_boost_gpu_freq", buf,
                           sizeof(buf))) {
         char *end = NULL;
         errno = 0;
         unsigned long cur_opp = strtoul(buf, &end, 10);
         if (errno || end == buf || cur_opp != 0)
            kbase_sysfs_write("/sys/kernel/ged/hal", "custom_boost_gpu_freq",
                              "0\n");
      }
   }

   if (state->dcs_mode_written) {
      char buf[128];
      if (kbase_sysfs_read("/sys/kernel/ged/hal", "dcs_mode", buf,
                           sizeof(buf))) {
         if (!strstr(buf, "disabled"))
            kbase_sysfs_write("/sys/kernel/ged/hal", "dcs_mode", "0\n");
      }
   }
}

static void *
kbase_power_hysteresis_thread(void *arg)
{
   struct panvk_kbase_dvfs_state *state = arg;

   pthread_mutex_lock(&state->power_lock);
   while (!state->power_stop) {
      if (!state->power_always_on) {
         pthread_cond_wait(&state->power_cond, &state->power_lock);
         continue;
      }

      int64_t deadline_ns = state->last_active_ns + state->hysteresis_ns;
      int64_t now = os_time_get_nano();
      if (now >= deadline_ns) {
         state->power_always_on = false;
         kbase_restore_power_policy_if_last(state);
         continue;
      }

      struct timespec ts;
      timespec_from_nsec(&ts, (uint64_t)deadline_ns);
      pthread_cond_timedwait(&state->power_cond, &state->power_lock, &ts);
   }
   pthread_mutex_unlock(&state->power_lock);
   return NULL;
}

static bool
kbase_is_launcher_ui_process(void)
{
   char exe[512];
   ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
   if (len <= 0)
      return false;
   exe[len] = '\0';
   const char *base = strrchr(exe, '/');
   base = base ? base + 1 : exe;
   return !strcmp(base, "steam") ||
          !strcmp(base, "steamwebhelper") ||
          !strcmp(base, "gldriverquery") ||
          !strcmp(base, "vulkandriverquery") ||
          !strcmp(base, "lxqt-panel") ||
          !strcmp(base, "pcmanfm-qt") ||
          !strcmp(base, "qterminal") ||
          !strcmp(base, "xfce4-panel") ||
          !strcmp(base, "xfwm4") ||
          !strcmp(base, "openbox") ||
          !strcmp(base, "kwin_wayland") ||
          !strcmp(base, "plasmashell") ||
          !strcmp(base, "niri") ||
          !strcmp(base, "Xwayland") ||
          !strcmp(base, "Xorg");
}

struct panvk_kbase_dvfs_state *
panvk_kbase_dvfs_create(const char *device_path, uint32_t prod_id)
{
   panvk_kbase_configure_dvfs(device_path);

   const char *mtk_opt = getenv("PANVK_KBASE_MTK_BOOST");
   const char *dvfs_opt = os_get_option("PANVK_KBASE_DVFS");
   if ((mtk_opt && !strcmp(mtk_opt, "0")) ||
       (dvfs_opt && !strcmp(dvfs_opt, "none")))
      return NULL;

   const bool force_mtk_boost = (mtk_opt && !strcmp(mtk_opt, "1"));

   /* Enable MediaTek GED/DCS/DVFSRC lazy boost by default on Dimensity
    * flagship Mali-G720 (9300+ / MT6989) and Mali-G925 (9400 / 9400+ / MT6991).
    * Set PANVK_KBASE_MTK_BOOST=0 to disable. */
   const bool supported_mtk_gpu =
      prod_id == PAN_PROD_ID(12, 8, 0) ||
      prod_id == PAN_PROD_ID(13, 8, 0);
   if (!force_mtk_boost && !supported_mtk_gpu)
      return NULL;

   /* Keep Steam launcher UI / driver probes low-power unless explicitly forced. */
   if (!force_mtk_boost && kbase_is_launcher_ui_process())
      return NULL;

   if (access("/proc/ged", F_OK) != 0 &&
       access("/sys/kernel/ged/hal/custom_boost_gpu_freq", F_OK) != 0)
      return NULL;

   struct panvk_kbase_dvfs_state *state = calloc(1, sizeof(*state));
   if (!state)
      return NULL;

   state->boost_lock_fd = -1;
   state->active_lock_fd = -1;
   state->mtk_idle_opp_idx = kbase_mtk_detect_idle_opp_index();
   kbase_mtk_resolve_lock_paths(state);

   const char *ddr_opt = getenv("PANVK_KBASE_DDR_BOOST");
   state->ddr_boost_enabled = (!ddr_opt || strcmp(ddr_opt, "0") != 0);
   if (state->ddr_boost_enabled) {
      if (!kbase_mtk_detect_ddr_max_freq(state->ddr_max_freq_str,
                                         sizeof(state->ddr_max_freq_str),
                                         &state->ddr_max_freq_hz))
         state->ddr_boost_enabled = false;
   }

   /* Re-check sysfs every 500 ms on active submits to counter Android power
    * daemons clobbering DVFSRC/GED mid-workload (0 disables). */
   uint64_t refresh_ms = 500;
   const char *refresh_env = getenv("PANVK_KBASE_MTK_BOOST_REFRESH_MS");
   if (refresh_env && refresh_env[0]) {
      char *end = NULL;
      errno = 0;
      unsigned long parsed = strtoul(refresh_env, &end, 10);
      if (!errno && end != refresh_env && end && !*end && parsed <= 60000)
         refresh_ms = (uint64_t)parsed;
   }
   state->boost_refresh_interval_ticks = kbase_dvfs_ms_to_ticks(refresh_ms);

   const char *hyst_env = getenv("PANVK_KBASE_IDLE_HYSTERESIS_MS");
   /* Default 0 on r44 single-CSG: live power_policy writes race MCU eviction (CS_FAULT 0x69). */
   int64_t hyst_ms = 0;
   if (hyst_env && hyst_env[0]) {
      char *end = NULL;
      long parsed = strtol(hyst_env, &end, 10);
      if (end && *end == '\0' && parsed >= 0 && parsed <= 60000)
         hyst_ms = parsed;
   }
   state->hysteresis_ns = hyst_ms * 1000000ll;

   pthread_condattr_t cattr;
   if (pthread_mutex_init(&state->power_lock, NULL) == 0) {
      if (pthread_condattr_init(&cattr) == 0) {
         pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
         if (pthread_cond_init(&state->power_cond, &cattr) == 0)
            state->power_lock_init = true;
         else
            pthread_mutex_destroy(&state->power_lock);
         pthread_condattr_destroy(&cattr);
      } else {
         pthread_mutex_destroy(&state->power_lock);
      }
   }

   if (!state->power_lock_init) {
      free(state);
      return NULL;
   }

   state->mtk_boost_enabled = true;
   kbase_dvfs_list_add(state);
   return state;
}

void
panvk_kbase_dvfs_notify_active(struct panvk_kbase_dvfs_state *state)
{
   if (!state || !state->mtk_boost_enabled || !state->power_lock_init)
      return;

   /* Lock-free hot-path exit once lazy boost is applied and no power_policy
    * hysteresis timer needs refreshing. */
   if (likely(state->hysteresis_ns == 0 &&
              __atomic_load_n(&state->mtk_boost_applied, __ATOMIC_ACQUIRE))) {
      uint64_t interval = state->boost_refresh_interval_ticks;
      if (likely(interval == 0))
         return;

      uint64_t now_ticks = kbase_dvfs_now_ticks();
      uint64_t last_ticks =
         __atomic_load_n(&state->last_boost_refresh_ticks, __ATOMIC_RELAXED);
      if (likely((uint64_t)(now_ticks - last_ticks) < interval))
         return;

      if (!__atomic_compare_exchange_n(
             &state->last_boost_refresh_ticks, &last_ticks, now_ticks, false,
             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
         return;

      pthread_mutex_lock(&state->power_lock);
      if (!state->power_stop &&
          __atomic_load_n(&state->mtk_boost_applied, __ATOMIC_RELAXED))
         kbase_refresh_mtk_boost_if_clobbered(state);
      pthread_mutex_unlock(&state->power_lock);
      return;
   }

   int64_t now = state->hysteresis_ns > 0 ? os_time_get_nano() : 0;
   pthread_mutex_lock(&state->power_lock);
   if (state->power_stop) {
      pthread_mutex_unlock(&state->power_lock);
      return;
   }

   if (!__atomic_load_n(&state->mtk_boost_applied, __ATOMIC_RELAXED)) {
      kbase_apply_mtk_boost_hw(state);
   } else if (state->boost_refresh_interval_ticks > 0) {
      uint64_t now_ticks = kbase_dvfs_now_ticks();
      uint64_t last_ticks =
         __atomic_load_n(&state->last_boost_refresh_ticks, __ATOMIC_RELAXED);
      if ((uint64_t)(now_ticks - last_ticks) >=
          state->boost_refresh_interval_ticks) {
         __atomic_store_n(&state->last_boost_refresh_ticks, now_ticks,
                          __ATOMIC_RELAXED);
         kbase_refresh_mtk_boost_if_clobbered(state);
      }
   }

   if (state->hysteresis_ns > 0) {
      state->last_active_ns = now;

      if (!state->power_always_on) {
         kbase_lock_acquire_shared(state->active_lock_path,
                                   KBASE_MTK_ACTIVE_LOCK_FALLBACK,
                                   &state->active_lock_fd,
                                   &state->active_lock_held);

         char cur_policy[64];
         bool policy_ok = false;
         if (kbase_read_active_power_policy(cur_policy, sizeof(cur_policy))) {
            if (strcmp(cur_policy, "always_on") != 0) {
               snprintf(state->orig_power_policy,
                        sizeof(state->orig_power_policy), "%s", cur_policy);
               policy_ok = kbase_sysfs_write("/sys/class/misc/mali0/device",
                                             "power_policy", "always_on\n");
            } else {
               if (!state->orig_power_policy[0]) {
                  snprintf(state->orig_power_policy,
                           sizeof(state->orig_power_policy), "%s",
                           "coarse_demand");
               }
               policy_ok = true;
            }
         }

         if (policy_ok) {
            state->power_always_on = true;
            if (!state->power_thread_started) {
               if (pthread_create(&state->power_thread, NULL,
                                  kbase_power_hysteresis_thread, state) == 0) {
                  state->power_thread_started = true;
               } else {
                  state->power_always_on = false;
                  kbase_restore_power_policy_if_last(state);
               }
            } else {
               pthread_cond_signal(&state->power_cond);
            }
         } else if (state->active_lock_held) {
            close(state->active_lock_fd);
            state->active_lock_fd = -1;
            state->active_lock_held = false;
         }
      }
   }
   pthread_mutex_unlock(&state->power_lock);
}

static void
kbase_restore_mtk_boost_if_last(struct panvk_kbase_dvfs_state *state)
{
   state->mtk_boost_enabled = false;

   if (state->mtk_boost_applied || state->boost_lock_held) {
      __atomic_store_n(&state->mtk_boost_applied, false, __ATOMIC_RELEASE);

      int probe = kbase_lock_release_and_probe_last(
         state->boost_lock_path, KBASE_MTK_BOOST_LOCK_FALLBACK,
         &state->boost_lock_fd, &state->boost_lock_held);

      if (probe != -1) {
         if (state->ddr_boosted) {
            kbase_sysfs_write("/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace",
                              "set_freq", "0\n");
            state->ddr_boosted = false;
         }

         if (state->custom_boost_written) {
            char opp_str[16];
            snprintf(opp_str, sizeof(opp_str), "%u\n",
                     state->mtk_idle_opp_idx);
            kbase_sysfs_write("/sys/kernel/ged/hal", "custom_boost_gpu_freq",
                              opp_str);
            state->custom_boost_written = false;
         }

         if (state->dcs_mode_written) {
            kbase_sysfs_write("/sys/kernel/ged/hal", "dcs_mode", "1\n");
            state->dcs_mode_written = false;
         }

         if (state->ged_boosted) {
            int ged_fd = open("/proc/ged", O_RDONLY | O_CLOEXEC);
            if (ged_fd >= 0) {
               uint32_t level = 0;
               int32_t err_out = -1;
               kbase_ged_ioctl(ged_fd, KBASE_MTK_GED_BRIDGE_BOOST_GPU_FREQ,
                               &level, (int32_t)sizeof(level), &err_out,
                               (int32_t)sizeof(err_out));
               close(ged_fd);
            }
            state->ged_boosted = false;
         }

         if (probe >= 0)
            close(probe);
      }
   }
}

__attribute__((destructor)) static void
panvk_kbase_dvfs_process_cleanup(void)
{
   /* Safety net for applications (e.g. benchmarks/games) that exit without
    * calling vkDestroyInstance(), ensuring DCS/GED/DDR boost is restored when
    * the last process exits. */
   pthread_mutex_lock(&g_dvfs_list_lock);
   struct panvk_kbase_dvfs_state *head = g_dvfs_list_head;
   g_dvfs_list_head = NULL;
   pthread_mutex_unlock(&g_dvfs_list_lock);

   while (head) {
      struct panvk_kbase_dvfs_state *next = head->next;
      head->next = NULL;
      if (head->power_always_on || head->active_lock_held) {
         head->power_always_on = false;
         kbase_restore_power_policy_if_last(head);
      }
      kbase_restore_mtk_boost_if_last(head);
      head = next;
   }
}

void
panvk_kbase_dvfs_destroy(struct panvk_kbase_dvfs_state *state)
{
   if (!state)
      return;

   kbase_dvfs_list_remove(state);

   if (state->power_lock_init) {
      pthread_mutex_lock(&state->power_lock);
      state->power_stop = true;
      bool need_join = state->power_thread_started;
      pthread_cond_signal(&state->power_cond);
      pthread_mutex_unlock(&state->power_lock);

      if (need_join) {
         pthread_join(state->power_thread, NULL);
         state->power_thread_started = false;
      }

      if (state->power_always_on || state->active_lock_held) {
         state->power_always_on = false;
         kbase_restore_power_policy_if_last(state);
      }

      pthread_cond_destroy(&state->power_cond);
      pthread_mutex_destroy(&state->power_lock);
      state->power_lock_init = false;
   }

   kbase_restore_mtk_boost_if_last(state);
   free(state);
}
