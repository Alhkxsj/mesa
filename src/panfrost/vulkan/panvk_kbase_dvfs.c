/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include "panvk_kbase_dvfs.h"
#include "panvk_kbase_power_proto.h"

#include "pan_model.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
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
 * MediaTek Dimensity GPU / DDR power: client side of panvk-kbase-powerd.
 *
 * The driver never writes global GED / DCS / DVFSRC state itself. Each
 * process holds one SOCK_SEQPACKET connection to the arbiter (the connection
 * *is* the vote, so the kernel revokes it on any death, including SIGKILL)
 * and streams demand samples (submit/present counters, frame-time EMA,
 * profile cap). If the arbiter cannot be reached the driver falls back to
 * the platform's own DVFS rather than writing sysfs unsupervised.
 *
 * Enabled by default on Dimensity flagship Mali-G720 (MT6989) and Mali-G925
 * (MT6991); PANVK_KBASE_MTK_PROFILE=off or PANVK_KBASE_MTK_BOOST=0 disables.
 * ----------------------------------------------------------------------- */
#define KBASE_MTK_ANLAND_LOCK_DIR       "/run/anland-mobilegl"
#define KBASE_MTK_ACTIVE_LOCK_NAME      ".panvk_mtk_active.lock"
#define KBASE_MTK_ACTIVE_LOCK_FALLBACK  "/tmp/.panvk_mtk_active.lock"

#define KBASE_POWER_POLL_MS             4u
#define KBASE_POWER_SEND_MS             24u
#define KBASE_POWER_DESKTOP_POLL_MS     16u
#define KBASE_POWER_DESKTOP_SEND_MS     48u
#define KBASE_POWER_IDLE_PARK_US        250000ull
#define KBASE_POWER_CONNECT_TRIES       50
#define KBASE_POWER_MAX_RESPAWNS        3
#define KBASE_POWERD_NAME               "panvk-kbase-powerd"
#define KBASE_DVFS_MAX_QUEUE_PROBES     16u

struct panvk_kbase_dvfs_state {
   struct panvk_kbase_dvfs_state *next;
   pthread_mutex_t power_lock;
   pthread_cond_t power_cond;
   bool power_lock_init;
   bool power_stop;

   /* Registered CSF queue probes for real hardware busy accounting. */
   pthread_mutex_t probe_lock;
   bool probe_lock_init;
   struct {
      void *ctx;
      panvk_kbase_dvfs_busy_fn is_busy;
   } probes[KBASE_DVFS_MAX_QUEUE_PROBES];
   unsigned nprobes;
   uint64_t gpu_busy_us;
   uint64_t gpu_wall_us;

   /* Power arbiter client. */
   bool arbiter_enabled;
   pthread_t client_thread;
   bool client_thread_started;
   bool client_parked;        /* atomic: thread sleeps until next submit */
   int sock;
   unsigned respawns;
   uint32_t profile;          /* enum panvk_power_profile */
   uint32_t flags;            /* enum panvk_power_flags */
   uint64_t submit_counter;   /* atomic */
   uint64_t present_counter;  /* atomic */
   uint64_t last_submit_ticks;
   uint64_t last_present_ticks;
   uint64_t ema_frame_us;
   uint64_t notify_coalesce_ticks;

   /* Optional mali power_policy=always_on idle hysteresis (default off). */
   pthread_t power_thread;
   bool power_thread_started;
   bool power_always_on;
   bool active_lock_held;
   int active_lock_fd;
   int64_t last_active_ns;
   int64_t hysteresis_ns;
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

static void
kbase_dvfs_list_remove(struct panvk_kbase_dvfs_state *state)
{
   pthread_mutex_lock(&g_dvfs_list_lock);
   for (struct panvk_kbase_dvfs_state **pp = &g_dvfs_list_head; *pp;
        pp = &(*pp)->next) {
      if (*pp == state) {
         *pp = state->next;
         state->next = NULL;
         break;
      }
   }
   pthread_mutex_unlock(&g_dvfs_list_lock);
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
kbase_dvfs_ticks_to_us(uint64_t ticks)
{
#if defined(__aarch64__)
   uint64_t freq = 0;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
   if (freq > 0)
      return (uint64_t)(((__uint128_t)ticks * 1000000ull) / freq);
#endif
   return ticks / 1000ull;
}

static uint64_t
kbase_dvfs_us_to_ticks(uint64_t us)
{
#if defined(__aarch64__)
   uint64_t freq = 0;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
   if (freq > 0)
      return (uint64_t)(((__uint128_t)us * freq) / 1000000ull);
#endif
   return us * 1000ull;
}

/* ------------------------------------------------ arbiter connection */

static int
kbase_powerd_connect(void)
{
   int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
   if (fd < 0)
      return -1;
   struct sockaddr_un addr = { .sun_family = AF_UNIX };
   const char *sock_name = getenv("PANVK_KBASE_POWERD_SOCKET");
   if (!sock_name || !sock_name[0])
      sock_name = PANVK_POWER_SOCKET_NAME;
   size_t nlen = strlen(sock_name);
   if (nlen >= sizeof(addr.sun_path) - 1)
      nlen = sizeof(addr.sun_path) - 2;
   memcpy(addr.sun_path + 1, sock_name, nlen);
   socklen_t alen =
      (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
   if (connect(fd, (struct sockaddr *)&addr, alen) < 0) {
      close(fd);
      return -1;
   }
   return fd;
}

/* The arbiter ships next to the ICD (build tree and package alike);
 * PANVK_KBASE_POWERD overrides the path. */
static bool
kbase_powerd_path(char *out, size_t size)
{
   const char *env = getenv("PANVK_KBASE_POWERD");
   if (env && env[0]) {
      int n = snprintf(out, size, "%s", env);
      return n > 0 && (size_t)n < size && access(out, X_OK) == 0;
   }

   Dl_info info;
   if (dladdr((void *)kbase_powerd_path, &info) && info.dli_fname) {
      const char *slash = strrchr(info.dli_fname, '/');
      if (slash) {
         int n = snprintf(out, size, "%.*s/%s", (int)(slash - info.dli_fname),
                          info.dli_fname, KBASE_POWERD_NAME);
         if (n > 0 && (size_t)n < size && access(out, X_OK) == 0)
            return true;
      }
   }

   /* Fallback for standalone copied ICDs (e.g. validation release/current). */
   static const char *const fallbacks[] = {
      "/usr/lib/aarch64-linux-gnu/" KBASE_POWERD_NAME,
      "/usr/local/lib/aarch64-linux-gnu/" KBASE_POWERD_NAME,
      "/usr/libexec/" KBASE_POWERD_NAME,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(fallbacks); i++) {
      if (access(fallbacks[i], X_OK) == 0) {
         snprintf(out, size, "%s", fallbacks[i]);
         return true;
      }
   }
   return false;
}

static bool
kbase_powerd_wait(pid_t pid)
{
   int64_t deadline = os_time_get_nano() + 500000000ll;
   bool timed_out = false;
   for (;;) {
      int status;
      pid_t w = waitpid(pid, &status, WNOHANG);
      if (w == pid)
         return !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
      if (w < 0 && errno != EINTR)
         return !timed_out && errno == ECHILD;

      if (os_time_get_nano() >= deadline) {
         if (timed_out || w < 0 || kill(pid, SIGKILL) < 0)
            return false;
         timed_out = true;
         deadline = os_time_get_nano() + 50000000ll;
      }
      usleep(5000);
   }
}

static bool
kbase_powerd_spawn(void)
{
   char path[PATH_MAX];
   if (!kbase_powerd_path(path, sizeof(path))) {
      mesa_logw("kbase: %s not found; leaving GPU/DDR DVFS to the platform",
                KBASE_POWERD_NAME);
      return false;
   }

   /* Clean environment: the arbiter is shared by every client and must not
    * inherit LD_PRELOAD or other per-application state. */
   const char *verbose = getenv("PANVK_KBASE_POWERD_VERBOSE");
   const char *sock_name = getenv("PANVK_KBASE_POWERD_SOCKET");
   const char *opp_table = getenv("PANVK_KBASE_OPP_TABLE");
   char sock_env[160];
   char opp_env[PATH_MAX + 32];
   char *envp[5];
   unsigned ei = 0;
   envp[ei++] = (char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin";
   if (verbose && verbose[0])
      envp[ei++] = (char *)"PANVK_KBASE_POWERD_VERBOSE=1";
   if (sock_name && sock_name[0]) {
      int n = snprintf(sock_env, sizeof(sock_env), "PANVK_KBASE_POWERD_SOCKET=%s",
                       sock_name);
      if (n < 0 || (size_t)n >= sizeof(sock_env))
         return false;
      envp[ei++] = sock_env;
   }
   if (opp_table && opp_table[0]) {
      int n = snprintf(opp_env, sizeof(opp_env), "PANVK_KBASE_OPP_TABLE=%s",
                       opp_table);
      if (n < 0 || (size_t)n >= sizeof(opp_env) || strlen(opp_table) >= PATH_MAX)
         return false;
      envp[ei++] = opp_env;
   }
   envp[ei] = NULL;
   char *argv[] = { path, NULL };

   posix_spawn_file_actions_t fa;
   posix_spawnattr_t attr;
   posix_spawn_file_actions_init(&fa);
   posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
   posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
   posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
   posix_spawnattr_init(&attr);
#ifdef POSIX_SPAWN_SETSID
   posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
#endif

   pid_t pid;
   int rc = posix_spawn(&pid, path, &fa, &attr, argv, envp);
   posix_spawnattr_destroy(&attr);
   posix_spawn_file_actions_destroy(&fa);
   return rc == 0 && kbase_powerd_wait(pid);
}

static bool
kbase_powerd_ensure(struct panvk_kbase_dvfs_state *state)
{
   if (state->sock >= 0)
      return true;

   state->sock = kbase_powerd_connect();
   if (state->sock >= 0)
      return true;

   if (state->respawns >= KBASE_POWER_MAX_RESPAWNS) {
      /* Fail safe: never fall back to unsupervised sysfs writes. */
      __atomic_store_n(&state->arbiter_enabled, false, __ATOMIC_RELEASE);
      return false;
   }
   state->respawns++;
   if (!kbase_powerd_spawn()) {
      __atomic_store_n(&state->arbiter_enabled, false, __ATOMIC_RELEASE);
      return false;
   }
   for (int i = 0; i < KBASE_POWER_CONNECT_TRIES; i++) {
      state->sock = kbase_powerd_connect();
      if (state->sock >= 0)
         return true;
      usleep(10000);
   }
   return false;
}

static bool
kbase_dvfs_poll_queues(struct panvk_kbase_dvfs_state *state, bool *has_probes)
{
   bool busy = false;
   pthread_mutex_lock(&state->probe_lock);
   *has_probes = state->nprobes > 0;
   for (unsigned i = 0; i < state->nprobes; i++) {
      if (state->probes[i].is_busy(state->probes[i].ctx)) {
         busy = true;
         break;
      }
   }
   pthread_mutex_unlock(&state->probe_lock);
   return busy;
}

static bool
kbase_powerd_send(struct panvk_kbase_dvfs_state *state, uint64_t idle_us)
{
   if (!kbase_powerd_ensure(state))
      return false;

   struct panvk_power_sample s = {
      .magic = PANVK_POWER_MAGIC,
      .version = PANVK_POWER_VERSION,
      .size = sizeof(s),
      .pid = (uint32_t)getpid(),
      .profile = state->profile,
      .flags = state->profile == PANVK_POWER_PROFILE_DESKTOP
                  ? state->flags & ~PANVK_POWER_FLAG_DDR : state->flags,
      .submits = __atomic_load_n(&state->submit_counter, __ATOMIC_RELAXED),
      .presents = __atomic_load_n(&state->present_counter, __ATOMIC_RELAXED),
      .frame_us_ema = __atomic_load_n(&state->ema_frame_us, __ATOMIC_RELAXED),
      .idle_us = idle_us,
      .gpu_busy_us = state->gpu_busy_us,
      .gpu_wall_us = state->gpu_wall_us,
   };
   ssize_t sent = send(state->sock, &s, sizeof(s), MSG_NOSIGNAL | MSG_DONTWAIT);
   if (sent == (ssize_t)sizeof(s))
      return true;
   if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
      return false;

   /* Arbiter went away (its guardian restored the baseline). Reconnect, and
    * respawn if needed, on the next sample. */
   close(state->sock);
   state->sock = -1;
   return false;
}

static void *
kbase_power_client_thread(void *arg)
{
   struct panvk_kbase_dvfs_state *state = arg;
   const bool desktop = state->profile == PANVK_POWER_PROFILE_DESKTOP;
   const uint64_t poll_ns =
      (desktop ? KBASE_POWER_DESKTOP_POLL_MS : KBASE_POWER_POLL_MS) * 1000000ull;
   const uint64_t send_us =
      (desktop ? KBASE_POWER_DESKTOP_SEND_MS : KBASE_POWER_SEND_MS) * 1000ull;
   uint64_t prev_poll_ticks = 0;
   uint64_t last_send_ticks = 0;
   uint64_t prev_submits = 0;
   bool was_busy = false;

   pthread_mutex_lock(&state->power_lock);
   while (!state->power_stop &&
          __atomic_load_n(&state->arbiter_enabled, __ATOMIC_ACQUIRE)) {
      if (__atomic_load_n(&state->client_parked, __ATOMIC_ACQUIRE)) {
         prev_poll_ticks = 0;
         last_send_ticks = 0;
         was_busy = true;
         pthread_cond_wait(&state->power_cond, &state->power_lock);
         continue;
      }
      pthread_mutex_unlock(&state->power_lock);

      uint64_t last = __atomic_load_n(&state->last_submit_ticks, __ATOMIC_RELAXED);
      uint64_t cur_submits =
         __atomic_load_n(&state->submit_counter, __ATOMIC_RELAXED);
      uint64_t now_t = kbase_dvfs_now_ticks();
      uint64_t idle_us =
         (last != 0 && now_t > last) ? kbase_dvfs_ticks_to_us(now_t - last) : 0;

      bool has_probes = false;
      bool hw_busy = kbase_dvfs_poll_queues(state, &has_probes);
      if (has_probes && prev_poll_ticks != 0 && now_t > prev_poll_ticks) {
         uint64_t dt_us = kbase_dvfs_ticks_to_us(now_t - prev_poll_ticks);
         if (dt_us > 100000ull)
            dt_us = 100000ull;
         state->gpu_wall_us += dt_us;
         if (hw_busy) {
            if (was_busy) {
               state->gpu_busy_us += dt_us;
            } else if (last > prev_poll_ticks && last < now_t) {
               uint64_t active_us = kbase_dvfs_ticks_to_us(now_t - last);
               state->gpu_busy_us += active_us < dt_us ? active_us : dt_us;
            } else {
               state->gpu_busy_us += dt_us / 2ull;
            }
         } else if (was_busy) {
            state->gpu_busy_us += dt_us / 2ull;
         } else if (cur_submits > prev_submits && last > prev_poll_ticks &&
                    last <= now_t) {
            uint64_t burst_us = kbase_dvfs_ticks_to_us(now_t - last) / 2ull;
            state->gpu_busy_us += burst_us < dt_us ? burst_us : dt_us;
         }
      }
      prev_poll_ticks = now_t;
      prev_submits = cur_submits;
      was_busy = hw_busy;

      /* Long single compute/RT dispatches keep hardware busy without new submits. */
      uint64_t report_idle_us = hw_busy ? 0 : idle_us;
      bool need_send =
         (last_send_ticks == 0) ||
         (report_idle_us >= KBASE_POWER_IDLE_PARK_US) ||
         (now_t > last_send_ticks &&
          kbase_dvfs_ticks_to_us(now_t - last_send_ticks) >= send_us);
      bool sent = false;
      if (need_send) {
         sent = kbase_powerd_send(state, report_idle_us);
         if (sent)
            last_send_ticks = now_t;
      }

      pthread_mutex_lock(&state->power_lock);
      if (sent && !hw_busy && report_idle_us >= KBASE_POWER_IDLE_PARK_US) {
         /* The arbiter has dropped our vote; sleep until the next submit
          * instead of waking every tick. Use SEQ_CST Dekker ordering against
          * notify_active() so ARM64 cannot reorder store-parked past load-submit. */
         __atomic_store_n(&state->client_parked, true, __ATOMIC_SEQ_CST);
         last = __atomic_load_n(&state->last_submit_ticks, __ATOMIC_SEQ_CST);
         now_t = kbase_dvfs_now_ticks();
         uint64_t recheck_us =
            (last != 0 && now_t > last) ? kbase_dvfs_ticks_to_us(now_t - last) : 0;
         if (recheck_us < KBASE_POWER_IDLE_PARK_US)
            __atomic_store_n(&state->client_parked, false, __ATOMIC_SEQ_CST);
         continue;
      }

      struct timespec ts;
      timespec_from_nsec(&ts, (uint64_t)os_time_get_nano() + poll_ns);
      pthread_cond_timedwait(&state->power_cond, &state->power_lock, &ts);
   }
   pthread_mutex_unlock(&state->power_lock);
   return NULL;
}

/* ------------------------------------ power_policy hysteresis (opt-in) */

static void
kbase_resolve_active_lock_path(struct panvk_kbase_dvfs_state *state)
{
   const char *dir = getenv("PANVK_KBASE_LOCK_DIR");
   if (!dir || !dir[0]) {
      if (access(KBASE_MTK_ANLAND_LOCK_DIR, W_OK | X_OK) == 0)
         dir = KBASE_MTK_ANLAND_LOCK_DIR;
      else
         dir = "/tmp";
   }
   int n = snprintf(state->active_lock_path, sizeof(state->active_lock_path),
                    "%s/%s", dir, KBASE_MTK_ACTIVE_LOCK_NAME);
   if (n < 0 || (size_t)n >= sizeof(state->active_lock_path))
      state->active_lock_path[0] = '\0';
}

static int
kbase_open_lockfile(const char *primary, const char *fallback)
{
   int flags = O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
   int fd = primary[0] ? open(primary, flags, 0600) : -1;
   if (fd < 0 && strcmp(primary, fallback))
      fd = open(fallback, flags, 0600);
   if (fd < 0)
      return -1;
   struct stat st;
   if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
       st.st_nlink != 1 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
      close(fd);
      return -1;
   }
   return fd;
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
      return false;
   memcpy(out, lbr + 1, len);
   out[len] = '\0';
   return true;
}

static void
kbase_restore_power_policy_if_last(struct panvk_kbase_dvfs_state *state)
{
   if (!state->active_lock_held)
      return;

   int fd = state->active_lock_fd;
   char current[64];
   if (state->orig_power_policy[0] && flock(fd, LOCK_EX | LOCK_NB) == 0 &&
       kbase_read_active_power_policy(current, sizeof(current)) &&
       !strcmp(current, "always_on")) {
      char restore[sizeof(state->orig_power_policy) + 1];
      snprintf(restore, sizeof(restore), "%s\n", state->orig_power_policy);
      kbase_sysfs_write("/sys/class/misc/mali0/device", "power_policy", restore);
   }
   close(fd);
   state->active_lock_fd = -1;
   state->active_lock_held = false;
   state->orig_power_policy[0] = '\0';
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

static void
kbase_power_policy_touch(struct panvk_kbase_dvfs_state *state, int64_t now)
{
   state->last_active_ns = now;
   if (state->power_always_on)
      return;

   int fd = kbase_open_lockfile(state->active_lock_path,
                                KBASE_MTK_ACTIVE_LOCK_FALLBACK);
   if (fd < 0)
      return;

   char *original = state->orig_power_policy;
   const size_t size = sizeof(state->orig_power_policy);
   memset(original, 0, size);
   if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
      if (!kbase_read_active_power_policy(original, size))
         goto fail;
      if (!strcmp(original, "always_on"))
         original[0] = '\0';
      if (pwrite(fd, original, size, 0) != (ssize_t)size)
         goto fail;
      if (flock(fd, LOCK_SH | LOCK_NB) < 0)
         goto fail;
      if (original[0] &&
          !kbase_sysfs_write("/sys/class/misc/mali0/device", "power_policy",
                             "always_on\n"))
         goto fail;
   } else {
      if (errno != EWOULDBLOCK || flock(fd, LOCK_SH | LOCK_NB) < 0 ||
          pread(fd, original, size, 0) != (ssize_t)size || original[size - 1])
         goto fail;
   }

   state->active_lock_fd = fd;
   state->active_lock_held = true;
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
      pthread_cond_broadcast(&state->power_cond);
   }
   return;

fail:
   close(fd);
   original[0] = '\0';
}

/* --------------------------------------------------------- public API */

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
   static const char *const names[] = {
      "steam", "steamwebhelper", "gldriverquery", "vulkandriverquery",
      "lxqt-panel", "pcmanfm-qt", "qterminal", "xfce4-panel", "xfwm4",
      "openbox", "kwin_wayland", "plasmashell", "niri", "Xwayland", "Xorg",
   };
   for (unsigned i = 0; i < ARRAY_SIZE(names); i++)
      if (!strcmp(base, names[i]))
         return true;
   return false;
}

struct panvk_kbase_dvfs_state *
panvk_kbase_dvfs_create(const char *device_path, uint32_t prod_id)
{
   panvk_kbase_configure_dvfs(device_path);

   const char *mtk_opt = getenv("PANVK_KBASE_MTK_BOOST");
   const char *prof_opt = getenv("PANVK_KBASE_MTK_PROFILE");
   const char *dvfs_opt = os_get_option("PANVK_KBASE_DVFS");
   const bool profile_desktop = prof_opt && !strcasecmp(prof_opt, "desktop");
   if ((mtk_opt && !strcmp(mtk_opt, "0")) ||
       (prof_opt && !strcmp(prof_opt, "off")) ||
       (dvfs_opt && !strcmp(dvfs_opt, "none")))
      return NULL;

   const bool forced =
      (mtk_opt && !strcmp(mtk_opt, "1")) ||
      (prof_opt && (!strcmp(prof_opt, "auto") || !strcmp(prof_opt, "balanced") ||
                    !strcmp(prof_opt, "max")));
   const bool supported_gpu =
      prod_id == PAN_PROD_ID(12, 8, 0) || prod_id == PAN_PROD_ID(13, 8, 0);
   if (!forced && !supported_gpu)
      return NULL;

   /* Keep launcher UI / compositors / driver probes on platform DVFS. */
   if (!forced && !profile_desktop && kbase_is_launcher_ui_process())
      return NULL;

   if (access("/proc/ged", F_OK) != 0 &&
       access("/sys/kernel/ged/hal/custom_boost_gpu_freq", F_OK) != 0)
      return NULL;

   struct panvk_kbase_dvfs_state *state = calloc(1, sizeof(*state));
   if (!state)
      return NULL;

   state->sock = -1;
   state->active_lock_fd = -1;
   kbase_resolve_active_lock_path(state);

   state->profile = PANVK_POWER_PROFILE_AUTO;
   if (profile_desktop)
      state->profile = PANVK_POWER_PROFILE_DESKTOP;
   else if (prof_opt && !strcmp(prof_opt, "max"))
      state->profile = PANVK_POWER_PROFILE_MAX;
   else if (prof_opt && !strcmp(prof_opt, "balanced"))
      state->profile = PANVK_POWER_PROFILE_BALANCED;

   const char *ddr_opt = getenv("PANVK_KBASE_DDR_BOOST");
   if (!profile_desktop && (!ddr_opt || strcmp(ddr_opt, "0") != 0))
      state->flags |= PANVK_POWER_FLAG_DDR;

   const char *hyst_env = getenv("PANVK_KBASE_IDLE_HYSTERESIS_MS");
   /* Default 0 on r44 single-CSG: live power_policy writes race MCU eviction
    * (CS_FAULT 0x69). */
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
   if (pthread_mutex_init(&state->probe_lock, NULL) != 0) {
      pthread_cond_destroy(&state->power_cond);
      pthread_mutex_destroy(&state->power_lock);
      free(state);
      return NULL;
   }
   state->probe_lock_init = true;

   state->arbiter_enabled = true;
   state->client_parked = true;
   state->notify_coalesce_ticks = kbase_dvfs_us_to_ticks(250ull);
   kbase_dvfs_list_add(state);
   return state;
}

void
panvk_kbase_dvfs_register_queue(struct panvk_kbase_dvfs_state *state,
                                void *queue_ctx,
                                panvk_kbase_dvfs_busy_fn is_busy)
{
   if (!state || !queue_ctx || !is_busy || !state->probe_lock_init)
      return;
   pthread_mutex_lock(&state->probe_lock);
   for (unsigned i = 0; i < state->nprobes; i++) {
      if (state->probes[i].ctx == queue_ctx) {
         state->probes[i].is_busy = is_busy;
         pthread_mutex_unlock(&state->probe_lock);
         return;
      }
   }
   if (state->nprobes < KBASE_DVFS_MAX_QUEUE_PROBES) {
      state->probes[state->nprobes].ctx = queue_ctx;
      state->probes[state->nprobes].is_busy = is_busy;
      state->nprobes++;
   }
   pthread_mutex_unlock(&state->probe_lock);
}

void
panvk_kbase_dvfs_unregister_queue(struct panvk_kbase_dvfs_state *state,
                                  void *queue_ctx)
{
   if (!state || !queue_ctx || !state->probe_lock_init)
      return;
   pthread_mutex_lock(&state->probe_lock);
   for (unsigned i = 0; i < state->nprobes; i++) {
      if (state->probes[i].ctx == queue_ctx) {
         state->probes[i] = state->probes[--state->nprobes];
         break;
      }
   }
   pthread_mutex_unlock(&state->probe_lock);
}

void
panvk_kbase_dvfs_notify_present(struct panvk_kbase_dvfs_state *state)
{
   if (!state)
      return;

   uint64_t now = kbase_dvfs_now_ticks();
   uint64_t prev =
      __atomic_exchange_n(&state->last_present_ticks, now, __ATOMIC_RELAXED);
   __atomic_fetch_add(&state->present_counter, 1, __ATOMIC_RELAXED);
   if (prev != 0 && now > prev) {
      uint64_t dt_us = kbase_dvfs_ticks_to_us(now - prev);
      if (dt_us >= 500ull && dt_us <= 250000ull) {
         uint64_t old = __atomic_load_n(&state->ema_frame_us, __ATOMIC_RELAXED);
         uint64_t ema = old == 0 ? dt_us : (old * 7ull + dt_us) / 8ull;
         __atomic_store_n(&state->ema_frame_us, ema, __ATOMIC_RELAXED);
      }
   }
}

void
panvk_kbase_dvfs_notify_active(struct panvk_kbase_dvfs_state *state)
{
   if (!state)
      return;

   __atomic_fetch_add(&state->submit_counter, 1, __ATOMIC_RELAXED);
   uint64_t now = kbase_dvfs_now_ticks();
   uint64_t prev = __atomic_load_n(&state->last_submit_ticks, __ATOMIC_RELAXED);
   /* Coalesce ARM64 SEQ_CST Dekker barriers when already active and unparked.
    * 250 us is 1/1000th of KBASE_POWER_IDLE_PARK_US (250 ms), so the client
    * thread cannot transition to parked while last_submit_ticks is this fresh. */
   if (likely(state->hysteresis_ns == 0 &&
              !__atomic_load_n(&state->client_parked, __ATOMIC_RELAXED) &&
              prev != 0 && now >= prev &&
              (now - prev) < state->notify_coalesce_ticks))
      return;

   __atomic_store_n(&state->last_submit_ticks, now, __ATOMIC_SEQ_CST);

   /* Hot path: SEQ_CST pair prevents missed wakeup on ARM64 when client_thread
    * transitions to parked concurrently. */
   bool wake = __atomic_load_n(&state->arbiter_enabled, __ATOMIC_RELAXED) &&
               __atomic_load_n(&state->client_parked, __ATOMIC_SEQ_CST);
   if (likely(!wake && state->hysteresis_ns == 0))
      return;

   pthread_mutex_lock(&state->power_lock);
   if (!state->power_stop) {
      if (wake) {
         __atomic_store_n(&state->client_parked, false, __ATOMIC_RELEASE);
         if (!state->client_thread_started) {
            if (pthread_create(&state->client_thread, NULL,
                               kbase_power_client_thread, state) == 0)
               state->client_thread_started = true;
            else
               __atomic_store_n(&state->arbiter_enabled, false,
                                __ATOMIC_RELEASE);
         } else {
            pthread_cond_broadcast(&state->power_cond);
         }
      }
      if (state->hysteresis_ns > 0)
         kbase_power_policy_touch(state, os_time_get_nano());
   }
   pthread_mutex_unlock(&state->power_lock);
}

static void
kbase_dvfs_stop(struct panvk_kbase_dvfs_state *state, bool join)
{
   if (!state->power_lock_init)
      return;

   bool locked = join ? pthread_mutex_lock(&state->power_lock) == 0
                      : pthread_mutex_trylock(&state->power_lock) == 0;
   if (locked) {
      state->power_stop = true;
      pthread_cond_broadcast(&state->power_cond);
   }
   bool join_client = state->client_thread_started;
   bool join_power = state->power_thread_started;
   if (locked)
      pthread_mutex_unlock(&state->power_lock);

   if (join) {
      if (join_client)
         pthread_join(state->client_thread, NULL);
      if (join_power)
         pthread_join(state->power_thread, NULL);
      state->client_thread_started = false;
      state->power_thread_started = false;
   }

   if ((join || locked) && (state->power_always_on || state->active_lock_held)) {
      state->power_always_on = false;
      kbase_restore_power_policy_if_last(state);
   }

   /* Closing the connection revokes our vote; the arbiter re-aggregates
    * immediately. A process that dies without reaching this point gets the
    * same effect from the kernel closing the socket. */
   if (join && state->sock >= 0) {
      close(state->sock);
      state->sock = -1;
   }
}

__attribute__((destructor)) static void
panvk_kbase_dvfs_process_cleanup(void)
{
   /* Apps that exit without vkDestroyInstance(): only the opt-in
    * power_policy needs explicit cleanup, arbiter votes die with the
    * process. Never block in exit(). */
   pthread_mutex_lock(&g_dvfs_list_lock);
   struct panvk_kbase_dvfs_state *head = g_dvfs_list_head;
   g_dvfs_list_head = NULL;
   pthread_mutex_unlock(&g_dvfs_list_lock);

   for (; head; head = head->next)
      kbase_dvfs_stop(head, false);
}

void
panvk_kbase_dvfs_destroy(struct panvk_kbase_dvfs_state *state)
{
   if (!state)
      return;

   kbase_dvfs_list_remove(state);
   kbase_dvfs_stop(state, true);
   if (state->probe_lock_init)
      pthread_mutex_destroy(&state->probe_lock);
   if (state->power_lock_init) {
      pthread_cond_destroy(&state->power_cond);
      pthread_mutex_destroy(&state->power_lock);
   }
   if (state->sock >= 0)
      close(state->sock);
   free(state);
}
