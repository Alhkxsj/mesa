/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_dvfs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/log.h"
#include "util/os_misc.h"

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
