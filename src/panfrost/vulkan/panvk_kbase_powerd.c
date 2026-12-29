/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * panvk-kbase-powerd: single MediaTek GPU / DDR continuous power arbiter.
 *
 * Architecture distilled from open-source Linux & Android governors:
 *  - Lifecycle & isolation (systemd-logind / Android PowerHAL):
 *      One SOCK_SEQPACKET connection == one client vote, peer-verified with
 *      SO_PEERCRED. Kernel tears down the socket on client death (including
 *      SIGKILL / OOM), and a pipe-watched guardian child restores hardware
 *      baseline if this arbiter ever dies unexpectedly.
 *  - Continuous full-OPP Energy-Model scaling (Linux devfreq simple_ondemand /
 *      panthor_devfreq / schedutil + drivers/opp Energy Model):
 *      Loads the full hardware OPP table (freq + volt, e.g. 52 OPPs on MT6991)
 *      and full DVFSRC DDR table (10 OPPs) rather than fixed preset tiers.
 *      Computes dynamic power P(f) ~ f * V(f)^2 to discover the core-first DCS
 *      voltage knee and balanced efficiency knee dynamically on any SoC.
 *  - Proportional closed-loop + ADPF-style frame-budget controller:
 *      Consumes real per-client hardware CSF GPU busy accounting
 *      (gpu_busy_us / gpu_wall_us from coherent seqno probes, combined with
 *      kernel GED telemetry when live) at 40 Hz (25 ms) and scales target
 *      frequency continuously via f_next = f_cur * (util / target_util) with
 *      asymmetric attack/decay EMA and refresh-rate-agnostic pacing detection.
 *  - Continuous thermal PID ceiling (ARM Linux IPA gov_power_allocator):
 *      Smoothly adjusts thermal_cap_khz around sustainable_temp (82 C) using
 *      proportional-derivative feedback instead of abrupt step cliffs.
 *  - Decoupled DDR bandwidth governor (msm_adreno / bwmon / icc):
 *      Scales across all available DVFSRC frequencies from GPU ratio plus real
 *      memory-stall pressure (gpu_block).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "panvk_kbase_power_proto.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define GED_HAL        "/sys/kernel/ged/hal"
#define GED_PARAMS     "/sys/module/ged/parameters"
#define DVFSRC         "/sys/class/devfreq/mtk-dvfsrc-devfreq"
#define DVFSRC_USER    DVFSRC "/userspace"

#define GED_BRIDGE_BOOST_GPU_FREQ  0xC0286703u
#define GED_BRIDGE_GPU_HINT_TO_CPU 0xC028670Du

#define MAX_OPPS             64u
#define MAX_OPP_TABLE_BYTES  (64u * 1024u)
#define MAX_GPU_KHZ          5000000u
#define MAX_GPU_VOLT         2000000u
#define MAX_DDR_HZ           100000000000ull
#define MAX_DDR_FREQS        32u
#define MAX_CLIENTS          64u
#define MAX_PER_PID          8u

/* 40 Hz control loop (25 ms) matches Linux devfreq / Android ADPF cadence. */
#define TICK_MS              25ull
#define THERMAL_TICK_MS      250ull
#define IDLE_DECAY_US        250000ull
#define REFRESH_MS           500ull
#define EXIT_GRACE_MS        10000ull

/* ARM IPA-inspired thermal PID parameters (millidegrees C). */
#define THERM_SWITCH_ON_MC   74000
#define THERM_TARGET_MC      82000
#define THERM_CRITICAL_MC    92000

struct opp_entry {
   uint32_t opp_idx;
   uint32_t freq_khz;
   uint32_t volt_uv;
   double rel_power; /* normalized f * V^2 / (f_max * V_max^2) */
};

struct hw_vote {
   const char *dir;
   const char *name;
   uint64_t original;
   uint64_t applied;
   uint64_t pending;
   bool writing;
   bool owned;
};

struct hw_state {
   struct hw_vote ged;
   struct hw_vote dcs;
   struct hw_vote ddr;
   bool ged_ioctl_boosted;
};

struct client {
   int fd;
   uint32_t pid;
   uint32_t profile;
   uint32_t flags;

   bool active;
   bool have_sample;
   bool fresh;
   bool ticked_now;

   uint32_t req_khz;
   uint64_t req_ddr_hz;
   bool req_all_cores;

   /* Continuous closed-loop state (schedutil / panthor_devfreq / ADPF). */
   double util_ema;
   double block_ema;
   int client_loading;
   bool has_client_loading;
   uint64_t prev_gpu_busy_us;
   uint64_t prev_gpu_wall_us;
   uint64_t prev_frame_us;
   uint32_t paced_streak;
   uint32_t hold_ticks;
   uint32_t ddr_cool_ticks;

   uint64_t last_sample_ms;
   uint64_t last_present_ms;
   struct panvk_power_sample last;
   uint64_t prev_submits;
   uint64_t prev_presents;
};

static struct {
   /* Hardware Energy-Model OPP table (sorted high-freq -> low-freq, idx 0..N-1). */
   struct opp_entry opps[MAX_OPPS];
   uint32_t opp_count;
   uint32_t idle_opp;
   uint32_t min_khz;
   uint32_t max_khz;
   uint32_t dcs_off_khz;      /* energy-model core-first knee (enable 12 cores) */
   uint32_t desktop_cap_khz;
   uint32_t balanced_cap_khz; /* energy-model efficiency knee (~55% peak dyn power) */
   const char *opp_source;

   /* Full sorted ascending DVFSRC DDR OPP table. */
   uint64_t ddr_freqs[MAX_DDR_FREQS];
   uint32_t ddr_count;
   uint64_t ddr_min_hz;
   uint64_t ddr_max_hz;

   bool have_ddr;
   bool have_ged_hal;
   uint32_t dcs_enable_code;
   char thermal_zone_dir[128];

   /* ARM IPA continuous thermal PID state. */
   uint32_t thermal_cap_khz;
   int prev_temp_mc;
   int last_temp_mc;

   /* Currently applied hardware state. */
   bool applied_active;
   bool retry_ged;
   uint32_t cur_opp;
   uint32_t cur_khz;
   bool cur_dcs_enable;
   uint64_t cur_ddr_hz;
   uint32_t cur_pid;
   int cur_util_pct;
   int hw_lock_fd;
   struct hw_state *hw;

   struct sockaddr_un sock_addr;
   socklen_t sock_alen;

   struct client clients[MAX_CLIENTS];
   unsigned nclients;

   int guardian_fd;
   bool verbose;
} g = { .guardian_fd = -1, .hw_lock_fd = -1 };

static volatile sig_atomic_t g_stop;

static void
logmsg(int prio, const char *fmt, ...)
{
   if (prio > LOG_NOTICE && !g.verbose)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsyslog(prio, fmt, ap);
   va_end(ap);
}

static uint64_t
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint32_t
clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
   if (v < lo)
      return lo;
   if (v > hi)
      return hi;
   return v;
}

/* ---------------------------------------------------------------- sysfs */

static bool
sysfs_read(const char *dir, const char *name, char *buf, size_t size)
{
   char path[512];
   snprintf(path, sizeof(path), "%s/%s", dir, name);
   int fd = open(path, O_RDONLY | O_CLOEXEC);
   if (fd < 0)
      return false;
   ssize_t len = read(fd, buf, size - 1);
   close(fd);
   if (len <= 0)
      return false;
   while (len > 0 && isspace((unsigned char)buf[len - 1]))
      len--;
   buf[len] = '\0';
   return true;
}

static bool
sysfs_write(const char *dir, const char *name, const char *value)
{
   char path[512];
   snprintf(path, sizeof(path), "%s/%s", dir, name);
   int fd = open(path, O_WRONLY | O_CLOEXEC);
   if (fd < 0)
      return false;
   size_t len = strlen(value);
   ssize_t n = write(fd, value, len);
   int err = errno;
   close(fd);
   if (n != (ssize_t)len) {
      logmsg(LOG_WARNING, "write %s/%s=%s failed: %s", dir, name, value,
             strerror(n < 0 ? err : EIO));
      return false;
   }
   return true;
}

static bool
sysfs_read_u64(const char *dir, const char *name, uint64_t *out)
{
   char buf[64];
   if (!sysfs_read(dir, name, buf, sizeof(buf)))
      return false;
   char *end = NULL;
   errno = 0;
   unsigned long long v = strtoull(buf, &end, 10);
   if (errno || !isdigit((unsigned char)buf[0]) || *end)
      return false;
   *out = v;
   return true;
}

static bool
write_u64(const char *dir, const char *name, uint64_t v)
{
   char buf[32];
   snprintf(buf, sizeof(buf), "%" PRIu64 "\n", v);
   return sysfs_write(dir, name, buf);
}

/* ---------------------------------------------------------- GED ioctl */

struct ged_bridge_package {
   uint32_t function_id;
   int32_t size;
   uint64_t param_in;
   int32_t in_size;
   int32_t pad0;
   uint64_t param_out;
   int32_t out_size;
   int32_t pad1;
};

static bool
ged_ioctl(int fd, uint32_t req, const void *in, int32_t in_size, void *out,
          int32_t out_size)
{
   _Static_assert(sizeof(struct ged_bridge_package) == 40, "GED ABI");
   struct ged_bridge_package pkg = {
      .function_id = req,
      .size = (int32_t)sizeof(pkg),
      .param_in = (uint64_t)(uintptr_t)in,
      .in_size = in_size,
      .param_out = (uint64_t)(uintptr_t)out,
      .out_size = out_size,
   };
   return ioctl(fd, (unsigned long)req, &pkg) == 0;
}

static void
ged_set_boost(bool enable, uint32_t pid)
{
   if (g.hw_lock_fd < 0 || (enable && (!g.hw->ged.owned || g.hw->ged.applied)) ||
       (!enable && !g.hw->ged_ioctl_boosted))
      return;
   int fd = open("/proc/ged", O_RDONLY | O_CLOEXEC);
   if (fd < 0)
      return;
   if (enable) {
      int32_t hint_in[3] = { 0, (int32_t)pid, 2 };
      int32_t hint_out[3] = { 0 };
      ged_ioctl(fd, GED_BRIDGE_GPU_HINT_TO_CPU, hint_in, sizeof(hint_in),
                hint_out, sizeof(hint_out));
   }
   uint32_t level = enable ? g.idle_opp : 0u;
   int32_t err_out = -1;
   if (ged_ioctl(fd, GED_BRIDGE_BOOST_GPU_FREQ, &level, sizeof(level),
                 &err_out, sizeof(err_out)) && err_out == 0)
      g.hw->ged_ioctl_boosted = enable;
   close(fd);
}

/* ------------------------------------------- OPP & Energy-Model tables */

static int
cmp_u64_asc(const void *a, const void *b)
{
   uint64_t x = *(const uint64_t *)a;
   uint64_t y = *(const uint64_t *)b;
   return (x > y) - (x < y);
}

static bool
consume_token(const char **cursor, const char *token)
{
   const char *s = *cursor + strspn(*cursor, " \t\r");
   size_t len = strlen(token);
   if (strncmp(s, token, len))
      return false;
   *cursor = s + len;
   return true;
}

static bool
parse_u32(const char **cursor, uint32_t max, uint32_t *out)
{
   const char *s = *cursor + strspn(*cursor, " \t\r");
   if (!isdigit((unsigned char)*s))
      return false;
   char *end;
   errno = 0;
   unsigned long value = strtoul(s, &end, 10);
   if (errno || value > max)
      return false;
   *out = (uint32_t)value;
   *cursor = end + strspn(end, " \t\r");
   return true;
}

static bool
parse_opp_table(char *data, uint32_t ged_count)
{
   struct opp_entry loaded[MAX_OPPS] = { 0 };
   uint32_t parsed = 0;
   char *line;
   while ((line = strsep(&data, "\n"))) {
      const char *s = line + strspn(line, " \t\r");
      if (!*s)
         continue;

      uint32_t idx, khz, volt;
      if (!consume_token(&s, "[") || !parse_u32(&s, MAX_OPPS - 1, &idx) ||
          idx != parsed || !consume_token(&s, "]") ||
          !consume_token(&s, "freq:") || !parse_u32(&s, MAX_GPU_KHZ, &khz) ||
          !khz || (idx && khz > loaded[idx - 1].freq_khz) ||
          !consume_token(&s, ",") || !consume_token(&s, "volt:") ||
          !parse_u32(&s, MAX_GPU_VOLT, &volt) || !volt)
         return false;

      while (*s) {
         uint32_t value;
         if (!consume_token(&s, ",") ||
             !(consume_token(&s, "vsram:") || consume_token(&s, "posdiv:") ||
               consume_token(&s, "margin:") || consume_token(&s, "power:")) ||
             !parse_u32(&s, UINT32_MAX, &value))
            return false;
      }
      loaded[parsed++] = (struct opp_entry){
         .opp_idx = idx, .freq_khz = khz, .volt_uv = volt,
      };
   }
   if (parsed < 2 || (ged_count && parsed != ged_count))
      return false;

   memcpy(g.opps, loaded, sizeof(loaded));
   g.opp_count = parsed;
   return true;
}

static bool
load_opp_table_file(const char *path, uint32_t ged_count)
{
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
   if (fd < 0)
      return false;

   struct stat st;
   char data[MAX_OPP_TABLE_BYTES + 1];
   size_t len = 0;
   bool ok = false;
   if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > MAX_OPP_TABLE_BYTES)
      goto out;

   while (len < sizeof(data)) {
      ssize_t n = read(fd, data + len, sizeof(data) - len);
      if (n < 0 && errno == EINTR)
         continue;
      if (n < 0 || memchr(data + len, '\0', n))
         goto out;
      if (!n) {
         data[len] = '\0';
         ok = parse_opp_table(data, ged_count);
         break;
      }
      len += n;
   }

out:
   close(fd);
   return ok;
}

static uint32_t
freq_to_opp(uint32_t target_khz)
{
   if (g.opp_count == 0)
      return target_khz ? 0u : g.idle_opp;
   if (target_khz <= g.min_khz)
      return g.opps[g.opp_count - 1].opp_idx;
   if (target_khz >= g.max_khz)
      return g.opps[0].opp_idx;

   /* Pick the lowest-power (largest opp_idx) entry whose freq >= target_khz. */
   uint32_t best = 0;
   for (uint32_t i = g.opp_count; i-- > 0;) {
      if (g.opps[i].freq_khz >= target_khz) {
         best = g.opps[i].opp_idx;
         break;
      }
   }
   return best;
}

static uint32_t
freq_to_opp_floor(uint32_t ceiling_khz)
{
   for (uint32_t i = 0; i < g.opp_count; i++) {
      if (g.opps[i].freq_khz <= ceiling_khz) {
         while (i + 1 < g.opp_count &&
                g.opps[i + 1].freq_khz == g.opps[i].freq_khz)
            i++;
         return g.opps[i].opp_idx;
      }
   }
   return g.idle_opp;
}

static uint32_t
opp_to_freq(uint32_t opp_idx)
{
   if (opp_idx < g.opp_count && g.opps[opp_idx].freq_khz)
      return g.opps[opp_idx].freq_khz;
   return g.min_khz;
}

static uint32_t
limit_khz(double khz, uint32_t ceiling)
{
   if (!(khz > g.min_khz))
      return g.min_khz;
   return khz >= ceiling ? ceiling : (uint32_t)khz;
}

static uint64_t
quantize_ddr_hz(uint64_t desired_hz)
{
   if (!g.have_ddr || g.ddr_count == 0)
      return 0;
   if (desired_hz == 0)
      return 0;
   for (uint32_t i = 0; i < g.ddr_count; i++) {
      if (g.ddr_freqs[i] >= desired_hz)
         return g.ddr_freqs[i];
   }
   return g.ddr_max_hz;
}

static bool
init_platform(void)
{
   uint64_t count = 0;
   g.have_ged_hal = access(GED_HAL "/custom_boost_gpu_freq", W_OK) == 0;
   g.dcs_enable_code = 1;
   if (sysfs_read_u64(GED_HAL, "total_gpu_freq_level_count", &count) &&
       (count < 2 || count > MAX_OPPS))
      return false;

   const char *tables[] = {
      getenv("PANVK_KBASE_OPP_TABLE"),
      "/proc/gpufreqv2/stack_working_opp_table",
      "/proc/gpufreqv2/gpu_working_opp_table",
      "/run/panvk-opp-table",
   };
   for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
      if (tables[i] && tables[i][0] &&
          load_opp_table_file(tables[i], (uint32_t)count)) {
         g.opp_source = tables[i];
         break;
      }
   }

   if (g.opp_count < 2) {
      if (!count)
         return false;
      /* Synthetic fallback OPP table when gpufreqv2 procfs is unavailable. */
      g.opp_count = (uint32_t)count;
      for (uint32_t i = 0; i < g.opp_count; i++) {
         double frac = 1.0 - (double)i / (double)(g.opp_count - 1);
         g.opps[i] = (struct opp_entry){
            .opp_idx = i,
            .freq_khz = (uint32_t)(300000.0 + frac * 1100000.0),
            .volt_uv = (uint32_t)(50000.0 + frac * 30000.0),
         };
      }
      g.opp_source = "synthetic";
   }

   g.max_khz = g.opps[0].freq_khz;
   g.min_khz = g.opps[g.opp_count - 1].freq_khz;
   g.idle_opp = g.opp_count - 1;

   /* Compute normalized dynamic power P(f) ~ f * V^2 per OPP (Linux Energy Model). */
   uint32_t min_volt = g.opps[g.opp_count - 1].volt_uv;
   uint32_t max_volt = g.opps[0].volt_uv;
   double peak_p = (double)g.max_khz * (double)max_volt * (double)max_volt;
   bool have_voltages = min_volt && max_volt >= min_volt;
   for (uint32_t i = 0; i < g.opp_count; i++)
      have_voltages &= g.opps[i].volt_uv > 0;

   for (uint32_t i = 0; i < g.opp_count; i++) {
      double p = (double)g.opps[i].freq_khz * (double)g.opps[i].volt_uv *
                 (double)g.opps[i].volt_uv;
      g.opps[i].rel_power = have_voltages
                               ? p / peak_p
                               : (double)g.opps[i].freq_khz / g.max_khz;
   }

   /* Core-first DCS knee: bring all 12 cores online once voltage rises ~18%
    * above minimum voltage (avoids running 6 cores at steep high voltage). */
   g.dcs_off_khz = g.min_khz + (g.max_khz - g.min_khz) * 25u / 100u;
   if (have_voltages && max_volt > min_volt) {
      uint32_t dcs_volt_thr = min_volt + (max_volt - min_volt) * 18u / 100u;
      for (uint32_t i = g.opp_count; i-- > 0;) {
         if (g.opps[i].volt_uv >= dcs_volt_thr) {
            if (g.opps[i].freq_khz < g.max_khz)
               g.dcs_off_khz = g.opps[i].freq_khz;
            break;
         }
      }
   }

   /* Balanced efficiency knee: highest frequency whose normalized dynamic
    * power stays within 55% of peak (typically ~72-76% of max clock!). */
   g.balanced_cap_khz = g.min_khz + (g.max_khz - g.min_khz) * 65u / 100u;
   for (uint32_t i = 0; i < g.opp_count; i++) {
      if (g.opps[i].rel_power <= 0.55) {
         g.balanced_cap_khz = g.opps[i].freq_khz;
         break;
      }
   }
   g.balanced_cap_khz = clamp_u32(g.balanced_cap_khz, g.dcs_off_khz, g.max_khz);
   g.balanced_cap_khz = opp_to_freq(freq_to_opp_floor(g.balanced_cap_khz));
   g.desktop_cap_khz = g.min_khz;
   for (uint32_t i = 0; i < g.opp_count; i++) {
      if (g.opps[i].rel_power <= 0.30) {
         g.desktop_cap_khz = g.opps[i].freq_khz;
         break;
      }
   }
   g.desktop_cap_khz = opp_to_freq(freq_to_opp_floor(
      clamp_u32(g.desktop_cap_khz, g.min_khz, g.balanced_cap_khz)));
   g.thermal_cap_khz = g.max_khz;
   g.prev_temp_mc = -1;
   g.last_temp_mc = -1;

   /* Load full sorted DVFSRC DDR frequency table. */
   g.have_ddr = access(DVFSRC_USER "/set_freq", W_OK) == 0;
   if (g.have_ddr) {
      char buf[2048];
      if (sysfs_read(DVFSRC, "available_frequencies", buf, sizeof(buf))) {
         char *save = NULL;
         for (char *tok = strtok_r(buf, " \t\r\n", &save);
              tok && g.ddr_count < MAX_DDR_FREQS;
              tok = strtok_r(NULL, " \t\r\n", &save)) {
            char *end;
            errno = 0;
            unsigned long long v = strtoull(tok, &end, 10);
            if (!errno && isdigit((unsigned char)*tok) && !*end && v &&
                v <= MAX_DDR_HZ)
               g.ddr_freqs[g.ddr_count++] = v;
         }
      }
      if (g.ddr_count > 1)
         qsort(g.ddr_freqs, g.ddr_count, sizeof(g.ddr_freqs[0]), cmp_u64_asc);
      uint64_t mx = 0;
      if (sysfs_read_u64(DVFSRC, "max_freq", &mx) && mx <= MAX_DDR_HZ)
         g.ddr_max_hz = mx;
      if (g.ddr_count > 0) {
         g.ddr_min_hz = g.ddr_freqs[0];
         if (g.ddr_freqs[g.ddr_count - 1] > g.ddr_max_hz)
            g.ddr_max_hz = g.ddr_freqs[g.ddr_count - 1];
      } else if (g.ddr_max_hz) {
         g.ddr_freqs[g.ddr_count++] = g.ddr_max_hz;
         g.ddr_min_hz = g.ddr_max_hz;
      } else {
         g.have_ddr = false;
      }
   }

   /* Discover readable SoC max thermal zone for IPA PID ceiling. */
   DIR *td = opendir("/sys/class/thermal");
   if (td) {
      struct dirent *de;
      while ((de = readdir(td)) != NULL) {
         if (strncmp(de->d_name, "thermal_zone", 12) != 0)
            continue;
         char zdir[128], ztype[64];
         snprintf(zdir, sizeof(zdir), "/sys/class/thermal/%s", de->d_name);
         if (sysfs_read(zdir, "type", ztype, sizeof(ztype)) &&
             !strcmp(ztype, "soc_max")) {
            snprintf(g.thermal_zone_dir, sizeof(g.thermal_zone_dir), "%s", zdir);
            break;
         }
      }
      closedir(td);
   }
   return g.have_ged_hal || g.have_ddr;
}

/* ----------------------------------------------------------- telemetry */

static int
read_soc_temp_mc(void)
{
   if (!g.thermal_zone_dir[0])
      return -1;
   char buf[32];
   if (!sysfs_read(g.thermal_zone_dir, "temp", buf, sizeof(buf)))
      return -1;
   char *end = NULL;
   errno = 0;
   long v = strtol(buf, &end, 10);
   if (errno || end == buf || *end || v <= 0 || v > 150000)
      return -1;
   return (int)v;
}

static int
read_ged_pct(const char *param)
{
   uint64_t v = 0;
   if (!sysfs_read_u64(GED_PARAMS, param, &v) || v > 100)
      return -1;
   return (int)v;
}

static void
read_ged_telemetry(int *loading_out, int *block_out)
{
   int loading = read_ged_pct("gpu_loading");
   int block = read_ged_pct("gpu_block");
   int idle = read_ged_pct("gpu_idle");
   /* Some MTK kernels expose 0/0/0 on legacy module parameters while keeping
    * live loading in root-only ged/hal. Ignore dead all-zero readings. */
   if (loading <= 0 && block <= 0 && idle <= 0) {
      *loading_out = -1;
      *block_out = -1;
      return;
   }
   *loading_out = loading;
   *block_out = block;
}

/* ARM IPA-style continuous PID thermal ceiling (runs every 250 ms). */
static void
thermal_pid_tick(int temp_mc)
{
   if (temp_mc <= 0)
      return;
   g.last_temp_mc = temp_mc;

   if (temp_mc < THERM_SWITCH_ON_MC) {
      /* Cool: release ceiling smoothly back to full max_khz. */
      uint32_t step = (g.max_khz - g.min_khz) / 8u;
      if (g.thermal_cap_khz + step >= g.max_khz)
         g.thermal_cap_khz = g.max_khz;
      else
         g.thermal_cap_khz += step;
      g.prev_temp_mc = temp_mc;
      return;
   }

   if (temp_mc >= THERM_CRITICAL_MC) {
      /* Critical thermal guard: pull down cleanly to the core-first knee. */
      g.thermal_cap_khz = g.dcs_off_khz;
      g.prev_temp_mc = temp_mc;
      return;
   }

   double err_c = (double)(THERM_TARGET_MC - temp_mc) / 1000.0;
   double dt_c =
      g.prev_temp_mc > 0 ? (double)(temp_mc - g.prev_temp_mc) / 1000.0 : 0.0;
   g.prev_temp_mc = temp_mc;

   /* Kp = 18 MHz/C, Kd = 26 MHz/C: trims gently by 1-2 OPPs per 250 ms above
    * 82 C and releases gently below 81 C — no abrupt step-cliff oscillations. */
   double delta_khz = 18000.0 * err_c - 26000.0 * dt_c;
   if (delta_khz > 52000.0)
      delta_khz = 52000.0;
   if (delta_khz < -78000.0)
      delta_khz = -78000.0;

   double next = (double)g.thermal_cap_khz + delta_khz;
   if (next < (double)g.dcs_off_khz)
      next = (double)g.dcs_off_khz;
   g.thermal_cap_khz = limit_khz(next, g.max_khz);
}

/* ----------------------------------------------------- hardware apply */

static int
open_hw_lock_path(const char *path)
{
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
   if (fd >= 0 || errno != ENOENT)
      return fd;
   fd = open(path, O_RDONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0644);
   if (fd >= 0 || errno != EEXIST)
      return fd;
   return open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
}

static bool
acquire_hardware(void)
{
   int fd = open_hw_lock_path("/run/panvk-kbase-powerd-hw.lock");
   if (fd < 0)
      fd = open_hw_lock_path("/tmp/panvk-kbase-powerd-hw.lock");
   if (fd < 0)
      return false;
   struct stat st;
   if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
       flock(fd, LOCK_EX | LOCK_NB)) {
      close(fd);
      return false;
   }

   struct hw_state *hw = mmap(NULL, sizeof(*hw), PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (hw == MAP_FAILED) {
      close(fd);
      return false;
   }
   *hw = (struct hw_state){
      .ged = { .dir = GED_HAL, .name = "custom_boost_gpu_freq" },
      .dcs = { .dir = GED_HAL, .name = "dcs_mode" },
      .ddr = { .dir = DVFSRC_USER, .name = "set_freq" },
   };
   g.hw_lock_fd = fd;
   g.hw = hw;
   return true;
}

static bool
read_vote(const struct hw_vote *vote, uint64_t *value)
{
   if (vote != &g.hw->dcs)
      return sysfs_read_u64(vote->dir, vote->name, value);

   char buf[1024];
   if (!sysfs_read(vote->dir, vote->name, buf, sizeof(buf)))
      return false;
   const char *s = buf;
   uint32_t code;
   if (parse_u32(&s, 1024, &code) && !*s) {
      *value = code;
   } else {
      const char *arrow = strstr(buf, "-->");
      char *nl = strchr(buf, '\n');
      if (nl)
         *nl = '\0';
      if (arrow) {
         s = arrow + 3;
         if (!parse_u32(&s, 1024, &code) || !code || (*s && *s != '\n'))
            return false;
         g.dcs_enable_code = code;
      }
      if (strstr(buf, "disable"))
         *value = 0;
      else if (strstr(buf, "enable") && arrow)
         *value = code;
      else
         return false;
   }
   if (*value)
      g.dcs_enable_code = (uint32_t)*value;
   return true;
}

static bool
set_vote(struct hw_vote *vote, uint64_t value)
{
   uint64_t current;
   if (g.hw_lock_fd < 0 || !read_vote(vote, &current))
      return false;
   if (vote == &g.hw->dcs && value)
      value = g.dcs_enable_code;
   if (vote->owned && current != vote->applied)
      vote->owned = false;
   if (current == value)
      return true;
   if (!vote->owned)
      vote->original = current;
   vote->pending = value;
   vote->writing = true;
   bool written = write_u64(vote->dir, vote->name, value);
   if (written) {
      vote->applied = value;
      vote->owned = value != vote->original;
   }
   vote->writing = false;
   return written;
}

static void
restore_vote(struct hw_vote *vote)
{
   uint64_t current;
   if (g.hw_lock_fd < 0 || (!vote->owned && !vote->writing) ||
       !read_vote(vote, &current))
      return;
   bool ours = (vote->owned && current == vote->applied) ||
               (vote->writing && current == vote->pending);
   if (ours && current != vote->original &&
       !write_u64(vote->dir, vote->name, vote->original))
      return;
   vote->owned = false;
   vote->writing = false;
}

static void
restore_baseline(void)
{
   if (g.hw_lock_fd < 0)
      return;
   ged_set_boost(false, 0);
   restore_vote(&g.hw->ddr);
   restore_vote(&g.hw->ged);
   restore_vote(&g.hw->dcs);
   g.applied_active = false;
   g.retry_ged = false;
   g.cur_opp = g.idle_opp;
   g.cur_khz = g.min_khz;
   g.cur_dcs_enable = true;
   g.cur_ddr_hz = 0;
   g.cur_pid = 0;
}

static void
apply_state(bool active, uint32_t opp_idx, bool dcs_enable, uint64_t ddr_hz,
            uint32_t pid)
{
   if (g.hw_lock_fd < 0)
      return;
   if (!active) {
      if (g.applied_active)
         logmsg(LOG_INFO, "idle -> baseline (opp %u)", g.idle_opp);
      restore_baseline();
      return;
   }

   if (opp_idx > g.idle_opp)
      opp_idx = g.idle_opp;
   uint32_t khz = opp_to_freq(opp_idx);

   if (opp_idx != 0)
      ged_set_boost(false, pid);

   if (g.have_ged_hal) {
      if (!g.applied_active || dcs_enable != g.cur_dcs_enable)
         set_vote(&g.hw->dcs, dcs_enable);
      if (!g.applied_active || opp_idx != g.cur_opp || g.retry_ged)
         g.retry_ged = !set_vote(&g.hw->ged, opp_idx);
      if (!opp_idx && !g.retry_ged && !g.hw->ged_ioctl_boosted)
         ged_set_boost(true, pid);
      if (opp_idx && g.hw->ged_ioctl_boosted)
         g.retry_ged = true;
   }
   if (g.have_ddr && (!g.applied_active || ddr_hz != g.cur_ddr_hz)) {
      if (ddr_hz)
         set_vote(&g.hw->ddr, ddr_hz);
      else
         restore_vote(&g.hw->ddr);
   }

   if (!g.applied_active || opp_idx != g.cur_opp ||
       dcs_enable != g.cur_dcs_enable || ddr_hz != g.cur_ddr_hz) {
      logmsg(LOG_INFO,
             "opp %u (%u MHz) util=%d%% dcs=%d ddr=%" PRIu64 " MHz therm_cap=%u MHz soc=%dC",
             opp_idx, khz / 1000u, g.cur_util_pct, dcs_enable,
             ddr_hz / 1000000ull, g.thermal_cap_khz / 1000u,
             g.last_temp_mc > 0 ? g.last_temp_mc / 1000 : -1);
   }

   g.applied_active = true;
   g.cur_opp = opp_idx;
   g.cur_khz = khz;
   g.cur_dcs_enable = dcs_enable;
   g.cur_ddr_hz = ddr_hz;
   g.cur_pid = pid;
}

static void
refresh_if_clobbered(void)
{
   if (g.hw_lock_fd < 0 || !g.applied_active)
      return;
   if (g.last_temp_mc >= THERM_TARGET_MC)
      return;
   uint64_t v = 0;
   if (g.have_ddr && g.cur_ddr_hz > 0 &&
       read_vote(&g.hw->ddr, &v) && v < g.cur_ddr_hz)
      set_vote(&g.hw->ddr, g.cur_ddr_hz);
   if (g.have_ged_hal) {
      if (read_vote(&g.hw->ged, &v) && v > g.cur_opp)
         set_vote(&g.hw->ged, g.cur_opp);
      if (g.cur_opp == 0)
         ged_set_boost(true, g.cur_pid);
      if (!g.cur_dcs_enable)
         set_vote(&g.hw->dcs, 0);
   }
}

/* ------------------------------------------- continuous governor policy */

static uint64_t
compute_client_ddr_hz(struct client *c, uint32_t req_khz, int loading,
                      int block_pct, bool paced_steady)
{
   if (c->profile == PANVK_POWER_PROFILE_DESKTOP)
      return 0;
   if (!g.have_ddr || !(c->flags & PANVK_POWER_FLAG_DDR))
      return 0;
   if (c->profile == PANVK_POWER_PROFILE_MAX)
      return g.ddr_max_hz;
   if (c->has_client_loading && loading == 0) {
      c->ddr_cool_ticks = 0;
      return 0;
   }

   /* Steady frame-paced workload running in the low-voltage GPU band with low
    * memory-stall pressure: release the userspace DVFSRC floor (0) so kernel
    * DVFSRC can drop DDR freely during light frames (matching Android GED). */
   if (paced_steady && req_khz <= g.dcs_off_khz &&
       c->block_ema < 10.0 && block_pct < 15) {
      if (c->req_ddr_hz == 0)
         return 0;
      if (++c->ddr_cool_ticks < 6)
         return c->req_ddr_hz;
      c->ddr_cool_ticks = 0;
      return 0;
   }

   /* Continuous DDR target from GPU frequency ratio + memory-stall pressure. */
   double span = (double)(g.max_khz > g.min_khz ? g.max_khz - g.min_khz : 1u);
   double gpu_frac = (double)(req_khz > g.min_khz ? req_khz - g.min_khz : 0u) / span;
   double stall_boost = c->block_ema / 45.0; /* gpu_block >= 45% -> full BW boost */
   double util_factor = loading >= 0 ? (0.45 + 0.65 * (c->util_ema / 100.0)) : 0.85;
   double ddr_frac = gpu_frac * util_factor + stall_boost;
   if (block_pct >= 25)
      ddr_frac += 0.25;
   if (ddr_frac < 0.0)
      ddr_frac = 0.0;
   if (ddr_frac > 1.0)
      ddr_frac = 1.0;

   uint64_t desired =
      g.ddr_min_hz + (uint64_t)(ddr_frac * (double)(g.ddr_max_hz - g.ddr_min_hz));
   uint64_t q = quantize_ddr_hz(desired);

   /* Asymmetric hysteresis: ramp up immediately, damp ramp-down over 6 ticks. */
   if (q >= c->req_ddr_hz || c->req_ddr_hz == 0) {
      c->ddr_cool_ticks = 0;
      return q;
   }
   if (++c->ddr_cool_ticks < 6)
      return c->req_ddr_hz;
   c->ddr_cool_ticks = 0;
   return q;
}

static void
client_tick(struct client *c, int ged_loading, int block_pct, uint64_t now)
{
   if (!c->have_sample)
      return;
   const struct panvk_power_sample *s = &c->last;

   uint64_t sub_delta =
      (c->fresh && s->submits >= c->prev_submits) ? (s->submits - c->prev_submits) : 0;
   uint64_t pres_delta =
      (c->fresh && s->presents >= c->prev_presents) ? (s->presents - c->prev_presents) : 0;
   c->prev_submits = s->submits;
   c->prev_presents = s->presents;
   c->fresh = false;

   uint64_t silence_us =
      (now > c->last_sample_ms) ? ((now - c->last_sample_ms) * 1000ull) : 0;
   if (silence_us >= IDLE_DECAY_US || s->idle_us >= IDLE_DECAY_US - silence_us) {
      c->active = false;
      c->req_khz = 0;
      c->req_ddr_hz = 0;
      c->req_all_cores = false;
      c->util_ema = 0.0;
      c->block_ema = 0.0;
      c->client_loading = 0;
      c->has_client_loading = false;
      c->prev_frame_us = 0;
      c->last_present_ms = 0;
      c->paced_streak = 0;
      c->hold_ticks = 0;
      c->ddr_cool_ticks = 0;
      return;
   }

   int loading = g.nclients > 1 ? -1 : ged_loading;
   if (c->has_client_loading)
      loading = s->idle_us + silence_us >= 80000ull ? 0 : c->client_loading;
   if (g.nclients > 1 || (c->has_client_loading && !loading)) {
      block_pct = -1;
      c->block_ema = 0.0;
   }

   bool desktop = c->profile == PANVK_POWER_PROFILE_DESKTOP;
   uint32_t profile_cap = desktop ? g.desktop_cap_khz :
      (c->profile == PANVK_POWER_PROFILE_BALANCED ? g.balanced_cap_khz : g.max_khz);

   if (c->profile == PANVK_POWER_PROFILE_MAX) {
      c->active = true;
      c->req_khz = g.max_khz;
      c->req_all_cores = true;
      c->util_ema = loading >= 0 ? (double)loading : 100.0;
      c->req_ddr_hz = (g.have_ddr && (c->flags & PANVK_POWER_FLAG_DDR)) ? g.ddr_max_hz : 0;
      return;
   }

   /* Cold activation: start smoothly at the core-first energy knee (all 12
    * cores online, low voltage) so we never stutter on frame 1 or jump to peak. */
   if (!c->active) {
      c->active = true;
      c->req_khz = clamp_u32(g.dcs_off_khz, g.min_khz, profile_cap);
      c->req_all_cores = true;
      c->util_ema = loading >= 0 ? (double)loading : 65.0;
      c->block_ema = block_pct >= 0 ? (double)block_pct : 0.0;
      c->prev_frame_us = s->frame_us_ema;
      c->hold_ticks = desktop ? 0 : 8;
      c->req_ddr_hz = desktop ? 0 :
         compute_client_ddr_hz(c, c->req_khz, loading, block_pct, false);
      return;
   }

   /* Update asymmetric attack/decay utilization EMA (fast attack, smooth decay). */
   if (loading >= 0) {
      double l = (double)loading;
      double alpha = l >= c->util_ema ? 0.55 : 0.22;
      c->util_ema += alpha * (l - c->util_ema);
   }
   if (block_pct >= 0) {
      double b = (double)block_pct;
      double alpha = b >= c->block_ema ? 0.50 : 0.20;
      c->block_ema += alpha * (b - c->block_ema);
   }

   /* Refresh-rate-agnostic frame-pacing detector (works for ANY VSync / cap:
    * 24, 30, 40, 45, 50, 60, 72, 90, 120, 144 Hz without hardcoded tables). */
   uint64_t ema = s->frame_us_ema;
   bool presenting = c->last_present_ms != 0 && now >= c->last_present_ms &&
                     (now - c->last_present_ms) <= 250ull && ema >= 5500ull;
   bool frame_spike = false;
   if (!presenting) {
      c->paced_streak = 0;
      c->prev_frame_us = 0;
   } else if (pres_delta && c->prev_frame_us) {
      uint64_t diff = ema > c->prev_frame_us ? ema - c->prev_frame_us
                                             : c->prev_frame_us - ema;
      /* < 7% inter-tick EMA drift indicates a locked/paced refresh cadence. */
      if (diff * 100ull <= ema * 7ull) {
         if (c->paced_streak < 20)
            c->paced_streak++;
      } else {
         c->paced_streak = 0;
      }
      frame_spike = ema > c->prev_frame_us + c->prev_frame_us / 10ull;
   }
   if (presenting && pres_delta)
      c->prev_frame_us = ema;
   bool frame_stable = c->paced_streak >= 4;

   /* Target utilization:
    * - Frame-paced steady app (FPSGO/GED-style): U_target = 84% so locked
    *   60/120/144 Hz apps ride the lowest voltage OPP without premature boost.
    * - Uncapped / compute / ray-tracing / frame-time spike: U_target = 70%
    *   (schedutil-style 1.4x headroom for maximum throughput). */
   bool paced_steady = presenting && frame_stable && !frame_spike;
   double u_target = paced_steady ? 84.0 : 70.0;
   double cur_f = (double)c->req_khz;
   double next_f = (double)c->req_khz;

   if (loading >= 0) {
      /* Instantaneous saturation boost: 94% when steady-frame paced (avoids
       * bumping off floor OPP on benign 85-90% steady load), 90% otherwise. */
      int sat_thr = paced_steady ? 94 : 90;
      bool gpu_bound_spike =
         frame_spike && loading > 0 && (loading >= 60 || c->util_ema >= 60.0);
      if (loading >= sat_thr || gpu_bound_spike) {
         if (paced_steady && c->req_khz <= g.min_khz && !c->req_all_cores &&
             !gpu_bound_spike) {
            /* True core-first scaling: when 6 cores (DCS) at floor OPP saturate,
             * bring all 12 cores online FIRST while holding minimum voltage
             * (e.g. 338 MHz @ 485 mV) instead of immediately climbing frequency. */
            c->req_all_cores = true;
            c->hold_ticks = 4;
         } else {
            double boost = cur_f * (loading >= 95 ? 1.32 : 1.22);
            if (boost > next_f)
               next_f = boost;
            c->hold_ticks = 6;
         }
      } else {
         double eff_u = (double)loading > c->util_ema ? (double)loading : c->util_ema;
         if (loading > 0 && eff_u > u_target + 4.0) {
            if (paced_steady && c->req_khz <= g.min_khz && !c->req_all_cores) {
               /* Core-first: double shader cores at floor voltage before
                * raising clock frequency (higher FPS/W at minimum MHz). */
               c->req_all_cores = true;
               c->hold_ticks = 4;
            } else {
               /* Proportional scale-up (Linux schedutil / panthor_devfreq law). */
               double prop = cur_f * (eff_u / u_target);
               double max_step = next_f * 1.28;
               next_f = prop < max_step ? prop : max_step;
               c->hold_ticks = 4;
            }
         } else if (c->util_ema < u_target - 10.0) {
            /* Deadband + damped smooth ramp-down (avoids ping-pong). */
            if (sub_delta > 0 && loading == 0 && c->hold_ticks > 0) {
               c->hold_ticks--;
            } else if (c->hold_ticks > 0) {
               c->hold_ticks--;
            } else {
               double prop = cur_f * (c->util_ema / u_target);
               double down_base = next_f < cur_f ? next_f : cur_f;
               double min_step = down_base * 0.94; /* <= 6% drop per 25 ms tick */
               next_f = prop > min_step ? prop : min_step;
            }
         } else {
            /* Inside [u_target - 10%, u_target + 4%] deadband: hold steady. */
            if (sub_delta > 0)
               c->hold_ticks = 2;
         }
      }
   } else {
      /* Fallback if kernel gpu_loading is unreadable: submit/frame rate model. */
      if (!presenting && sub_delta >= 2)
         next_f *= 1.20;
      else if (frame_spike || (presenting && !frame_stable && pres_delta == 0))
         next_f *= 1.12;
      else if (presenting && frame_stable && sub_delta <= 3)
         next_f *= 0.96;
   }

   uint32_t target_khz = limit_khz(next_f, profile_cap);
   if (desktop && target_khz > c->req_khz) {
      uint32_t ramp_cap = c->req_khz + c->req_khz / 10u;
      if (ramp_cap > profile_cap)
         ramp_cap = profile_cap;
      uint32_t ramp_khz = opp_to_freq(freq_to_opp_floor(ramp_cap));
      uint32_t step_khz = opp_to_freq(freq_to_opp(target_khz));
      target_khz = step_khz < ramp_khz ? step_khz : ramp_khz;
   }
   c->req_khz = target_khz;
   uint32_t selected_khz = opp_to_freq(freq_to_opp(c->req_khz));

   /* Core-first DCS policy with floor-OPP steady-frame exception:
    * - At floor OPP (min_khz, minimum voltage) with rock-solid frame pacing,
    *   keep DCS active (e.g. 6 cores / virtual half-clock) up to ~86% load
    *   for lowest static leakage, matching MTK Android GED behavior.
    * - Above floor OPP or when uncapped/spiking, bring all 12 cores online
    *   first before climbing the steeper voltage curve. */
   if (selected_khz >= g.dcs_off_khz || (!desktop && !presenting)) {
      c->req_all_cores = true;
   } else if (paced_steady && selected_khz <= g.min_khz) {
      if (c->util_ema >= 88.0 || loading >= 90)
         c->req_all_cores = true;
      else if (c->req_all_cores && c->hold_ticks == 0 && c->util_ema < 40.0)
         c->req_all_cores = false;
   } else {
      if (c->util_ema >= 55.0)
         c->req_all_cores = true;
      else if ((selected_khz < g.dcs_off_khz * 85u / 100u ||
                (desktop && !presenting)) && c->util_ema < 35.0)
         c->req_all_cores = false;
   }

   c->req_ddr_hz = compute_client_ddr_hz(c, selected_khz, loading, block_pct,
                                         paced_steady);
}

static void
aggregate_and_apply(bool force)
{
   bool any_active = false;
   bool any_max = false;
   bool all_cores = false;
   uint32_t agg_khz = 0;
   uint64_t agg_ddr_hz = 0;
   uint32_t pid = 0;
   double max_util = 0.0;

   for (unsigned i = 0; i < g.nclients; i++) {
      const struct client *c = &g.clients[i];
      if (!c->active)
         continue;
      any_active = true;
      if (c->profile == PANVK_POWER_PROFILE_MAX)
         any_max = true;
      if (c->req_khz > agg_khz) {
         agg_khz = c->req_khz;
         pid = c->pid;
      }
      if (c->util_ema > max_util)
         max_util = c->util_ema;
      if (c->req_all_cores)
         all_cores = true;
      if (c->req_ddr_hz > agg_ddr_hz)
         agg_ddr_hz = c->req_ddr_hz;
   }
   g.cur_util_pct = (int)(max_util + 0.5);

   if (!any_active) {
      if (force || g.applied_active)
         apply_state(false, g.idle_opp, true, 0, 0);
      return;
   }

   uint32_t opp_idx = freq_to_opp(agg_khz);
   if ((!any_max || g.last_temp_mc >= THERM_CRITICAL_MC) &&
       opp_to_freq(opp_idx) > g.thermal_cap_khz)
      opp_idx = freq_to_opp_floor(g.thermal_cap_khz);
   bool dcs_enable = !all_cores && opp_to_freq(opp_idx) < g.dcs_off_khz;
   uint64_t ddr_hz = g.have_ddr ? agg_ddr_hz : 0;

   if (force || !g.applied_active || g.retry_ged || opp_idx != g.cur_opp ||
       dcs_enable != g.cur_dcs_enable || ddr_hz != g.cur_ddr_hz) {
      apply_state(true, opp_idx, dcs_enable, ddr_hz, pid);
   }
}

/* ------------------------------------------------------------ guardian */

static bool
start_guardian(int listen_fd)
{
   int p[2];
   if (pipe2(p, O_CLOEXEC) < 0)
      return false;
   pid_t pid = fork();
   if (pid < 0) {
      close(p[0]);
      close(p[1]);
      return false;
   }
   if (pid == 0) {
      close(listen_fd);
      close(p[1]);
      prctl(PR_SET_NAME, "panvk-powerd-g");
      signal(SIGTERM, SIG_IGN);
      signal(SIGINT, SIG_IGN);
      signal(SIGHUP, SIG_IGN);
      char c = 0;
      ssize_t n;
      do {
         n = read(p[0], &c, 1);
      } while (n < 0 && errno == EINTR);
      if (n <= 0 || c != 'q') {
         logmsg(LOG_WARNING, "arbiter died unexpectedly, restoring baseline");
         restore_baseline();
      }
      _exit(0);
   }
   close(p[0]);
   g.guardian_fd = p[1];
   return true;
}

static void
stop_guardian(void)
{
   if (g.guardian_fd >= 0) {
      ssize_t r = write(g.guardian_fd, "q", 1);
      (void)r;
      close(g.guardian_fd);
      g.guardian_fd = -1;
   }
}

/* -------------------------------------------------------------- main */

static void
on_signal(int sig)
{
   (void)sig;
   g_stop = 1;
}

static void
drop_client(unsigned i)
{
   logmsg(LOG_INFO, "client pid %u disconnected (req %u MHz)", g.clients[i].pid,
          g.clients[i].req_khz / 1000u);
   close(g.clients[i].fd);
   g.clients[i] = g.clients[--g.nclients];
}

static bool
read_client(struct client *c, uint64_t now)
{
   const size_t v1_size = offsetof(struct panvk_power_sample, gpu_busy_us);

   for (;;) {
      struct panvk_power_sample s;
      memset(&s, 0, sizeof(s));
      ssize_t n = recv(c->fd, &s, sizeof(s), MSG_DONTWAIT | MSG_TRUNC);
      if (n == 0)
         return false;
      if (n < 0)
         return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
      bool has_busy = (size_t)n == sizeof(s) && s.size == sizeof(s) &&
                      (s.version == 2u || s.version == PANVK_POWER_VERSION);
      bool ok_v1 = (size_t)n == v1_size && s.size == v1_size && s.version == 1u;
      if (s.magic != PANVK_POWER_MAGIC || (!has_busy && !ok_v1) ||
          s.profile > PANVK_POWER_PROFILE_DESKTOP ||
          (s.profile == PANVK_POWER_PROFILE_DESKTOP &&
           s.version != PANVK_POWER_VERSION))
         return false;
      if (s.frame_us_ema > 250000ull)
         s.frame_us_ema = 0;

      if (!c->have_sample) {
         c->prev_submits = s.submits;
         c->prev_presents = s.presents;
         c->prev_gpu_busy_us = s.gpu_busy_us;
         c->prev_gpu_wall_us = s.gpu_wall_us;
         c->has_client_loading = false;
         if (s.presents > 0)
            c->last_present_ms = now;
         logmsg(LOG_INFO, "client pid %u connected (profile %u v%u)", c->pid,
                s.profile, s.version);
      } else {
         if (s.presents > c->last.presents)
            c->last_present_ms = now;
         if (has_busy && s.gpu_wall_us > c->prev_gpu_wall_us) {
            uint64_t dw = s.gpu_wall_us - c->prev_gpu_wall_us;
            uint64_t db = s.gpu_busy_us >= c->prev_gpu_busy_us
                             ? (s.gpu_busy_us - c->prev_gpu_busy_us)
                             : 0;
            if (db > dw)
               db = dw;
            if (dw >= 2000ull) {
               c->client_loading = (int)(100.0 * (double)db / (double)dw + 0.5);
               c->has_client_loading = true;
            }
            c->prev_gpu_busy_us = s.gpu_busy_us;
            c->prev_gpu_wall_us = s.gpu_wall_us;
         }
      }
      c->profile = s.profile;
      c->flags = s.profile == PANVK_POWER_PROFILE_DESKTOP ? 0 : s.flags;
      c->last = s;
      c->have_sample = true;
      c->fresh = true;
      c->last_sample_ms = now;
   }
}

static bool
accept_client(int lfd)
{
   int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
   if (cfd < 0)
      return false;

   struct ucred cred;
   socklen_t clen = sizeof(cred);
   if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
       (cred.uid != geteuid() && cred.uid != 0)) {
      close(cfd);
      return false;
   }

   unsigned same_pid = 0;
   for (unsigned i = 0; i < g.nclients; i++) {
      if (g.clients[i].pid == (uint32_t)cred.pid)
         same_pid++;
   }
   if (g.nclients >= MAX_CLIENTS || same_pid >= MAX_PER_PID) {
      close(cfd);
      return false;
   }

   g.clients[g.nclients++] = (struct client){
      .fd = cfd,
      .pid = (uint32_t)cred.pid,
   };
   return true;
}

int
main(int argc, char **argv)
{
   bool foreground = false;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--foreground"))
         foreground = true;
      else if (!strcmp(argv[i], "--verbose"))
         g.verbose = true;
   }
   if (getenv("PANVK_KBASE_POWERD_VERBOSE"))
      g.verbose = true;

#ifdef __linux__
   if (close_range(3, ~0u, 0) < 0)
#endif
   {
      for (int fd = 3; fd < 1024; fd++)
         close(fd);
   }

   if (!foreground) {
      int devnull = open("/dev/null", O_RDWR);
      if (devnull < 0)
         return 1;
      for (int i = 0; i < 3; i++) {
         if (dup2(devnull, i) < 0)
            return 1;
      }
      if (devnull > 2)
         close(devnull);
   }

   if (!init_platform())
      return 1;

   int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
   if (lfd < 0)
      return 1;
   const char *sock_name = getenv("PANVK_KBASE_POWERD_SOCKET");
   if (!sock_name || !sock_name[0])
      sock_name = PANVK_POWER_SOCKET_NAME;
   g.sock_addr = (struct sockaddr_un){ .sun_family = AF_UNIX };
   size_t nlen = strlen(sock_name);
   if (nlen >= sizeof(g.sock_addr.sun_path) - 1)
      nlen = sizeof(g.sock_addr.sun_path) - 2;
   memcpy(g.sock_addr.sun_path + 1, sock_name, nlen);
   g.sock_alen =
      (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
   if (bind(lfd, (struct sockaddr *)&g.sock_addr, g.sock_alen) < 0)
      return errno == EADDRINUSE ? 0 : 1;
   if (!acquire_hardware() || listen(lfd, 16) < 0)
      return 1;

   if (!foreground) {
      pid_t pid = fork();
      if (pid < 0)
         return 1;
      if (pid > 0)
         _exit(0);
      setsid();
   }

   openlog("panvk-kbase-powerd", LOG_PID | (foreground ? LOG_PERROR : 0),
           LOG_DAEMON);
   signal(SIGPIPE, SIG_IGN);
   signal(SIGHUP, SIG_IGN);
   signal(SIGCHLD, SIG_IGN);
   struct sigaction sa = { .sa_handler = on_signal };
   sigaction(SIGTERM, &sa, NULL);
   sigaction(SIGINT, &sa, NULL);

   if (!start_guardian(lfd))
      return 1;
   logmsg(LOG_INFO,
          "ready (opp_source=%s opp_count=%u max_khz=%u min_khz=%u dcs_off_khz=%u desktop_cap_khz=%u balanced_cap_khz=%u ddr=%u pts max=%" PRIu64 " MHz)",
          g.opp_source ? g.opp_source : "unknown", g.opp_count, g.max_khz,
          g.min_khz, g.dcs_off_khz, g.desktop_cap_khz, g.balanced_cap_khz,
          g.ddr_count,
          g.ddr_max_hz / 1000000ull);

   uint64_t last_tick = now_ms();
   uint64_t last_thermal = last_tick;
   uint64_t last_refresh = last_tick;
   uint64_t empty_since = last_tick;

   while (!g_stop) {
      struct pollfd pfd[MAX_CLIENTS + 1];
      pfd[0] = (struct pollfd){ .fd = lfd, .events = POLLIN };
      for (unsigned i = 0; i < g.nclients; i++)
         pfd[i + 1] = (struct pollfd){ .fd = g.clients[i].fd, .events = POLLIN };

      int timeout;
      uint64_t now = now_ms();
      bool was_active = (g.applied_active || g.nclients > 0);
      if (was_active) {
         uint64_t next = last_tick + TICK_MS;
         timeout = next > now ? (int)(next - now) : 0;
      } else {
         uint64_t deadline = empty_since + EXIT_GRACE_MS;
         if (now >= deadline)
            break;
         timeout = (int)(deadline - now);
      }

      int r = poll(pfd, g.nclients + 1, timeout);
      if (r < 0 && errno != EINTR)
         break;

      now = now_ms();
      if (!was_active) {
         last_tick = now;
         last_thermal = now;
      }

      bool changed = false;
      if (r > 0) {
         for (unsigned i = g.nclients; i-- > 0;) {
            if (!pfd[i + 1].revents)
               continue;
            struct client *c = &g.clients[i];
            if (!read_client(c, now) ||
                (pfd[i + 1].revents & (POLLHUP | POLLERR))) {
               drop_client(i);
               changed = true;
            } else if ((!c->active && c->last.idle_us < IDLE_DECAY_US) ||
                       (c->active && c->last.idle_us >= IDLE_DECAY_US)) {
               int loading = -1, block_pct = -1;
               read_ged_telemetry(&loading, &block_pct);
               client_tick(c, loading, block_pct, now);
               c->ticked_now = true;
               changed = true;
            }
         }
         if (pfd[0].revents & POLLIN)
            accept_client(lfd);
      }

      if (g.nclients > 0 &&
          (!was_active || now - last_thermal >= THERMAL_TICK_MS)) {
         last_thermal = now;
         thermal_pid_tick(read_soc_temp_mc());
         changed = true;
      }

      if (now - last_tick >= TICK_MS) {
         last_tick = now;
         int loading = -1, block_pct = -1;
         if (g.nclients)
            read_ged_telemetry(&loading, &block_pct);
         for (unsigned i = 0; i < g.nclients; i++) {
            if (g.clients[i].ticked_now) {
               g.clients[i].ticked_now = false;
               continue;
            }
            client_tick(&g.clients[i], loading, block_pct, now);
         }
         changed = true;
      } else {
         for (unsigned i = 0; i < g.nclients; i++)
            g.clients[i].ticked_now = false;
      }

      if (changed)
         aggregate_and_apply(false);

      if (g.applied_active && now - last_refresh >= REFRESH_MS) {
         last_refresh = now;
         refresh_if_clobbered();
      }
      if (g.nclients)
         empty_since = now;
   }

   restore_baseline();
   stop_guardian();
   close(g.hw_lock_fd);
   g.hw_lock_fd = -1;
   logmsg(LOG_INFO, "exit");
   return 0;
}
