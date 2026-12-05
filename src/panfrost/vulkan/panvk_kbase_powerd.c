/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 *
 * panvk-kbase-powerd: single MediaTek GPU / DDR power arbiter for PanVK kbase.
 *
 *  - Votes are SOCK_SEQPACKET connections; the kernel tears them down on any
 *    client death, so a SIGKILLed game can never leave clocks pinned.
 *  - This process is the only writer of GED custom_boost_gpu_freq / dcs_mode,
 *    the GED boost ioctl and DVFSRC set_freq.
 *  - Clients report demand (frame time, submit/present counters, profile cap);
 *    the 7-tier core-first policy runs here per client, aggregated by max.
 *  - A guardian child restores the hardware baseline if this process dies.
 *  - Spawned on demand by the driver, exits after an idle grace period.
 */

#define _GNU_SOURCE

#include "panvk_kbase_power_proto.h"

#include <ctype.h>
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
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define GED_HAL        "/sys/kernel/ged/hal"
#define DVFSRC         "/sys/class/devfreq/mtk-dvfsrc-devfreq"
#define DVFSRC_USER    DVFSRC "/userspace"

#define GED_BRIDGE_BOOST_GPU_FREQ  0xC0286703u
#define GED_BRIDGE_GPU_HINT_TO_CPU 0xC028670Du
#define GED_FALLBACK_IDLE_OPP      42u

#define NUM_TIERS        7u
#define MAX_OPPS         64u
#define MAX_DDR_FREQS    32u
#define MAX_CLIENTS      64u
#define TICK_MS          80
#define IDLE_DECAY_US    250000ull
#define REFRESH_MS       500
#define EXIT_GRACE_MS    10000

struct tier {
   uint32_t opp_idx;
   bool dcs_enable; /* true: dcs_mode=1 (6/12 cores), false: 12/12 */
   uint64_t ddr_hz;
};

struct client {
   int fd;
   uint32_t pid;
   uint32_t profile;
   uint32_t flags;
   uint32_t max_tier;
   uint32_t tier;
   uint32_t cool_streak;
   bool have_sample;
   bool fresh;          /* new sample since last tick */
   uint64_t last_sample_ms;
   struct panvk_power_sample last;
   uint64_t prev_submits;
   uint64_t prev_presents;
};

static struct {
   struct tier tiers[NUM_TIERS];
   uint32_t idle_opp;
   uint64_t ddr_max_hz;
   bool have_ddr;
   bool have_ged_hal;

   /* What we last wrote (applied state). */
   uint32_t cur_tier;
   uint64_t cur_ddr_hz;
   bool ged_ioctl_boosted;

   struct client clients[MAX_CLIENTS];
   unsigned nclients;

   int guardian_fd;
   bool verbose;
} g = { .guardian_fd = -1 };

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
   if (errno || end == buf)
      return false;
   *out = v;
   return true;
}

static void
write_u64(const char *dir, const char *name, uint64_t v)
{
   char buf[32];
   snprintf(buf, sizeof(buf), "%" PRIu64 "\n", v);
   sysfs_write(dir, name, buf);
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
      g.ged_ioctl_boosted = enable;
   close(fd);
}

/* ------------------------------------------------------------- tiers */

static uint32_t
nearest_opp(const uint32_t *khz, uint32_t count, uint32_t target)
{
   uint32_t best = count - 1, best_diff = UINT32_MAX;
   for (uint32_t i = 0; i < count; i++) {
      if (!khz[i])
         continue;
      uint32_t d = khz[i] > target ? khz[i] - target : target - khz[i];
      if (d < best_diff) {
         best_diff = d;
         best = i;
      }
   }
   return best;
}

static uint64_t
nearest_ddr(const uint64_t *f, uint32_t count, uint64_t target)
{
   uint64_t best = f[count - 1], best_diff = UINT64_MAX;
   for (uint32_t i = 0; i < count; i++) {
      uint64_t d = f[i] > target ? f[i] - target : target - f[i];
      if (d < best_diff) {
         best_diff = d;
         best = f[i];
      }
   }
   return best;
}

static void
init_platform(void)
{
   uint64_t count = 0;
   g.have_ged_hal = access(GED_HAL "/custom_boost_gpu_freq", W_OK) == 0;
   g.idle_opp = GED_FALLBACK_IDLE_OPP;
   if (sysfs_read_u64(GED_HAL, "total_gpu_freq_level_count", &count) &&
       count >= 2 && count <= 256)
      g.idle_opp = (uint32_t)(count - 1);

   uint32_t opp_khz[MAX_OPPS] = { 0 };
   uint32_t opp_count = 0;
   FILE *f = fopen("/proc/gpufreqv2/stack_working_opp_table", "re");
   if (f) {
      char line[256];
      while (fgets(line, sizeof(line), f)) {
         unsigned idx, khz;
         if (sscanf(line, " [%u] freq: %u", &idx, &khz) == 2 &&
             idx < MAX_OPPS && khz) {
            opp_khz[idx] = khz;
            if (idx + 1 > opp_count)
               opp_count = idx + 1;
         }
      }
      fclose(f);
   }

   uint64_t ddr[MAX_DDR_FREQS];
   uint32_t ddr_count = 0;
   g.have_ddr = access(DVFSRC_USER "/set_freq", W_OK) == 0;
   if (g.have_ddr) {
      char buf[2048];
      if (sysfs_read(DVFSRC, "available_frequencies", buf, sizeof(buf))) {
         char *save = NULL;
         for (char *tok = strtok_r(buf, " \t\r\n", &save);
              tok && ddr_count < MAX_DDR_FREQS;
              tok = strtok_r(NULL, " \t\r\n", &save)) {
            unsigned long long v = strtoull(tok, NULL, 10);
            if (v) {
               ddr[ddr_count++] = v;
               if (v > g.ddr_max_hz)
                  g.ddr_max_hz = v;
            }
         }
      }
      uint64_t mx = 0;
      if (sysfs_read_u64(DVFSRC, "max_freq", &mx) && mx)
         g.ddr_max_hz = mx;
      if (!g.ddr_max_hz)
         g.have_ddr = false;
      else if (!ddr_count)
         ddr[ddr_count++] = g.ddr_max_hz;
   }

   /* Core-first efficiency ladder: enable 12/12 cores at mid-low voltage
    * (~728 MHz) before climbing the steep high-voltage OPP cliff. */
   static const uint32_t target_khz[NUM_TIERS] = {
      0, 442000, 572000, 728000, 1040000, 1430000, 1612000,
   };
   static const bool dcs[NUM_TIERS] = { true, true, true, false, false, false, false };
   static const uint64_t target_ddr[NUM_TIERS] = {
      0, 3094000000ull, 4212000000ull, 5460000000ull, 7488000000ull,
      8528000000ull, UINT64_MAX,
   };
   /* OPP fractions when the OPP table is unreadable (e.g. MT6989). */
   static const uint32_t fallback_pct[NUM_TIERS] = { 100, 88, 76, 60, 38, 12, 0 };

   for (uint32_t i = 0; i < NUM_TIERS; i++) {
      struct tier *t = &g.tiers[i];
      if (i == 0)
         t->opp_idx = g.idle_opp;
      else if (i == NUM_TIERS - 1)
         t->opp_idx = 0;
      else if (opp_count >= 4)
         t->opp_idx = nearest_opp(opp_khz, opp_count, target_khz[i]);
      else
         t->opp_idx = g.idle_opp * fallback_pct[i] / 100u;
      t->dcs_enable = dcs[i];
      if (!g.have_ddr || i == 0)
         t->ddr_hz = 0;
      else if (i == NUM_TIERS - 1)
         t->ddr_hz = g.ddr_max_hz;
      else
         t->ddr_hz = nearest_ddr(ddr, ddr_count, target_ddr[i]);
   }
}

/* Hardware baseline == what the platform does with no PanVK client. */
static void
restore_baseline(void)
{
   if (g.have_ddr)
      sysfs_write(DVFSRC_USER, "set_freq", "0\n");
   if (g.have_ged_hal) {
      write_u64(GED_HAL, "custom_boost_gpu_freq", g.idle_opp);
      sysfs_write(GED_HAL, "dcs_mode", "1\n");
   }
   ged_set_boost(false, 0);
   g.ged_ioctl_boosted = false;
   g.cur_tier = 0;
   g.cur_ddr_hz = 0;
}

static void
apply_tier(uint32_t tier, uint64_t ddr_hz, uint32_t pid)
{
   if (tier >= NUM_TIERS)
      tier = NUM_TIERS - 1;
   if (tier == 0) {
      if (g.cur_tier != 0)
         logmsg(LOG_INFO, "tier %u -> 0 (baseline)", g.cur_tier);
      restore_baseline();
      return;
   }
   const struct tier *t = &g.tiers[tier];
   const struct tier *c = &g.tiers[g.cur_tier];

   if (tier == NUM_TIERS - 1 && !g.ged_ioctl_boosted)
      ged_set_boost(true, pid);
   else if (tier != NUM_TIERS - 1 && g.ged_ioctl_boosted)
      ged_set_boost(false, pid);

   if (g.have_ged_hal) {
      if (g.cur_tier == 0 || t->dcs_enable != c->dcs_enable)
         sysfs_write(GED_HAL, "dcs_mode", t->dcs_enable ? "1\n" : "0\n");
      if (g.cur_tier == 0 || t->opp_idx != c->opp_idx)
         write_u64(GED_HAL, "custom_boost_gpu_freq", t->opp_idx);
   }
   if (g.have_ddr) {
      if (g.cur_tier == 0 || ddr_hz != g.cur_ddr_hz)
         write_u64(DVFSRC_USER, "set_freq", ddr_hz);
      g.cur_ddr_hz = ddr_hz;
   }
   logmsg(LOG_INFO, "tier %u -> %u (opp %u, dcs %d, ddr %" PRIu64 ")",
          g.cur_tier, tier, t->opp_idx, t->dcs_enable, g.cur_ddr_hz);
   g.cur_tier = tier;
}

/* Android vendor daemons (e.g. OPlus urcc-service) periodically reset these
 * nodes; re-assert only what was clobbered below the current tier. */
static void
refresh_if_clobbered(void)
{
   if (g.cur_tier == 0)
      return;
   const struct tier *t = &g.tiers[g.cur_tier];
   uint64_t v;
   if (g.have_ddr && g.cur_ddr_hz > 0 &&
       sysfs_read_u64(DVFSRC_USER, "set_freq", &v) && v < g.cur_ddr_hz)
      write_u64(DVFSRC_USER, "set_freq", g.cur_ddr_hz);
   if (g.have_ged_hal) {
      if (sysfs_read_u64(GED_HAL, "custom_boost_gpu_freq", &v) && v > t->opp_idx)
         write_u64(GED_HAL, "custom_boost_gpu_freq", t->opp_idx);
      char buf[128];
      if (!t->dcs_enable && sysfs_read(GED_HAL, "dcs_mode", buf, sizeof(buf)) &&
          !strstr(buf, "disabled"))
         sysfs_write(GED_HAL, "dcs_mode", "0\n");
   }
}

/* ------------------------------------------------------------ policy */

static int
read_gpu_loading(void)
{
   uint64_t v;
   if (!sysfs_read_u64("/sys/module/ged/parameters", "gpu_loading", &v) || v > 100)
      return -1;
   return (int)v;
}

static void
client_tick(struct client *c, int loading)
{
   if (!c->have_sample)
      return;
   const struct panvk_power_sample *s = &c->last;

   uint64_t sub_delta = c->fresh ? s->submits - c->prev_submits : 0;
   uint64_t pres_delta = c->fresh ? s->presents - c->prev_presents : 0;
   c->prev_submits = s->submits;
   c->prev_presents = s->presents;
   c->fresh = false;

   /* Idle decay: no submit for >= 250 ms releases this client's vote. Clients
    * stream samples every tick while busy, so silence for longer than the
    * decay window also means idle (or a wedged client thread). */
   if (s->idle_us >= IDLE_DECAY_US ||
       now_ms() - c->last_sample_ms >= IDLE_DECAY_US / 1000ull * 2) {
      c->tier = 0;
      c->cool_streak = 0;
      return;
   }

   if (c->tier == 0) {
      /* (Re)activation: max locks peak; adaptive profiles start at T3, the
       * first all-cores tier below the voltage cliff. */
      c->tier = c->profile == PANVK_POWER_PROFILE_MAX ? c->max_tier
                                                       : (c->max_tier < 3 ? c->max_tier : 3);
      c->cool_streak = 0;
      return;
   }
   if (c->profile == PANVK_POWER_PROFILE_MAX) {
      c->tier = c->max_tier;
      return;
   }

   uint64_t ema = s->frame_us_ema;
   uint32_t target = c->tier;
   bool paced = pres_delta > 0 && ema >= 6000;
   if (!paced) {
      /* Unthrottled / headless / compute: ramp fast. */
      if (loading >= 55 || (loading < 0 && sub_delta >= 4) || sub_delta >= 8) {
         target = c->tier + 2;
         c->cool_streak = 0;
      } else if (loading >= 0 && loading <= 30 && sub_delta <= 2) {
         if (++c->cool_streak >= 6) {
            target = c->tier > 1 ? c->tier - 1 : 1;
            c->cool_streak = 0;
         }
      } else {
         c->cool_streak = 0;
      }
   } else {
      /* Paced: ramp when missing 60 FPS, cool only when comfortably on time. */
      if (loading >= 85 || ema > 22000) {
         target = c->tier + 2;
         c->cool_streak = 0;
      } else if (loading >= 70 || ema > 17500) {
         target = c->tier + 1;
         c->cool_streak = 0;
      } else if (ema <= 17200 && (loading < 0 || loading <= 45) &&
                 sub_delta <= pres_delta * 3 + 2) {
         if (++c->cool_streak >= 6) {
            target = c->tier > 1 ? c->tier - 1 : 1;
            c->cool_streak = 0;
         }
      } else {
         c->cool_streak = 0;
      }
   }
   c->tier = target > c->max_tier ? c->max_tier : target;
}

static void
aggregate_and_apply(bool force)
{
   uint32_t tier = 0, ddr_tier = 0, pid = 0;
   for (unsigned i = 0; i < g.nclients; i++) {
      const struct client *c = &g.clients[i];
      if (c->tier > tier) {
         tier = c->tier;
         pid = c->pid;
      }
      if ((c->flags & PANVK_POWER_FLAG_DDR) && c->tier > ddr_tier)
         ddr_tier = c->tier;
   }
   uint64_t ddr_hz = (g.have_ddr && ddr_tier) ? g.tiers[ddr_tier].ddr_hz : 0;
   if (force || tier != g.cur_tier || (tier && ddr_hz != g.cur_ddr_hz))
      apply_tier(tier, ddr_hz, pid);
}

/* ------------------------------------------------------------ guardian */

/* A tiny child whose only job is to restore the baseline if the arbiter dies
 * by any means (including SIGKILL): it blocks on a pipe the arbiter holds;
 * EOF means the arbiter is gone. A clean arbiter exit writes 'q' first. */
static void
start_guardian(int listen_fd)
{
   int p[2];
   if (pipe2(p, O_CLOEXEC) < 0)
      return;
   pid_t pid = fork();
   if (pid < 0) {
      close(p[0]);
      close(p[1]);
      return;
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
   logmsg(LOG_INFO, "client pid %u disconnected (tier %u)", g.clients[i].pid,
          g.clients[i].tier);
   close(g.clients[i].fd);
   g.clients[i] = g.clients[--g.nclients];
}

static bool
read_client(struct client *c)
{
   struct panvk_power_sample s;
   ssize_t n = recv(c->fd, &s, sizeof(s), MSG_DONTWAIT);
   if (n == 0)
      return false;
   if (n < 0)
      return errno == EAGAIN || errno == EINTR;
   if ((size_t)n < sizeof(s) || s.magic != PANVK_POWER_MAGIC ||
       s.version != PANVK_POWER_VERSION)
      return false;

   if (!c->have_sample) {
      c->pid = s.pid;
      c->prev_submits = s.submits;
      c->prev_presents = s.presents;
      logmsg(LOG_INFO, "client pid %u connected (profile %u)", s.pid, s.profile);
   }
   c->profile = s.profile <= PANVK_POWER_PROFILE_MAX ? s.profile
                                                      : PANVK_POWER_PROFILE_AUTO;
   c->flags = s.flags;
   c->max_tier = c->profile == PANVK_POWER_PROFILE_BALANCED ? 4 : NUM_TIERS - 1;
   c->last = s;
   c->have_sample = true;
   c->fresh = true;
   c->last_sample_ms = now_ms();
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

   /* Spawned from an arbitrary application: drop every inherited fd. */
#ifdef __linux__
   if (close_range(3, ~0u, 0) < 0)
#endif
   {
      for (int fd = 3; fd < 1024; fd++)
         close(fd);
   }

   int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
   if (lfd < 0)
      return 1;
   const char *sock_name = getenv("PANVK_KBASE_POWERD_SOCKET");
   if (!sock_name || !sock_name[0])
      sock_name = PANVK_POWER_SOCKET_NAME;
   struct sockaddr_un addr = { .sun_family = AF_UNIX };
   size_t nlen = strlen(sock_name);
   if (nlen >= sizeof(addr.sun_path) - 1)
      nlen = sizeof(addr.sun_path) - 2;
   memcpy(addr.sun_path + 1, sock_name, nlen);
   socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
   if (bind(lfd, (struct sockaddr *)&addr, alen) < 0)
      return errno == EADDRINUSE ? 0 : 1; /* another arbiter owns the name */
   if (listen(lfd, 16) < 0)
      return 1;

   /* Detach from the spawning application so it never has to reap us. */
   if (!foreground) {
      pid_t pid = fork();
      if (pid < 0)
         return 1;
      if (pid > 0)
         _exit(0);
      setsid();
      int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0) {
         dup2(devnull, 0);
         dup2(devnull, 1);
         dup2(devnull, 2);
         if (devnull > 2)
            close(devnull);
      }
   }

   openlog("panvk-kbase-powerd", LOG_PID | (foreground ? LOG_PERROR : 0),
           LOG_DAEMON);
   signal(SIGPIPE, SIG_IGN);
   signal(SIGHUP, SIG_IGN);
   signal(SIGCHLD, SIG_IGN);
   struct sigaction sa = { .sa_handler = on_signal };
   sigaction(SIGTERM, &sa, NULL);
   sigaction(SIGINT, &sa, NULL);

   init_platform();
   if (!g.have_ged_hal && !g.have_ddr) {
      logmsg(LOG_NOTICE, "no writable MTK GED/DVFSRC nodes, exiting");
      return 0;
   }
   /* Never trust leftover state (e.g. a previous arbiter that was killed
    * together with its guardian). */
   restore_baseline();
   start_guardian(lfd);
   logmsg(LOG_INFO, "ready (idle opp %u, ddr max %" PRIu64 ")", g.idle_opp,
          g.ddr_max_hz);

   uint64_t last_tick = now_ms(), last_refresh = last_tick;
   uint64_t empty_since = last_tick;

   while (!g_stop) {
      struct pollfd pfd[MAX_CLIENTS + 1];
      pfd[0] = (struct pollfd){ .fd = lfd, .events = POLLIN };
      for (unsigned i = 0; i < g.nclients; i++)
         pfd[i + 1] = (struct pollfd){ .fd = g.clients[i].fd, .events = POLLIN };

      int timeout;
      uint64_t now = now_ms();
      if (g.cur_tier || g.nclients) {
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

      bool changed = false;
      if (r > 0) {
         /* Walk backwards so drop_client()'s swap-remove is safe. */
         for (unsigned i = g.nclients; i-- > 0;) {
            if (!pfd[i + 1].revents)
               continue;
            struct client *c = &g.clients[i];
            if (!read_client(c) ||
                (pfd[i + 1].revents & (POLLHUP | POLLERR))) {
               drop_client(i);
               changed = true;
            } else if ((c->tier == 0 && c->last.idle_us < IDLE_DECAY_US) ||
                       (c->tier > 0 && c->last.idle_us >= IDLE_DECAY_US)) {
               /* Immediate activation / idle release without waiting for the
                * next 80 ms policy tick. */
               client_tick(c, -1);
               changed = true;
            }
         }
         if (pfd[0].revents & POLLIN) {
            int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) {
               if (g.nclients < MAX_CLIENTS) {
                  g.clients[g.nclients++] = (struct client){ .fd = cfd };
               } else {
                  close(cfd);
               }
            }
         }
      }

      now = now_ms();
      if (now - last_tick >= TICK_MS) {
         last_tick = now;
         int loading = g.nclients ? read_gpu_loading() : -1;
         for (unsigned i = 0; i < g.nclients; i++)
            client_tick(&g.clients[i], loading);
         changed = true;
      }

      if (changed) {
         /* A disconnect takes effect immediately: votes die with the socket. */
         aggregate_and_apply(false);
      }
      if (g.cur_tier && now - last_refresh >= REFRESH_MS) {
         last_refresh = now;
         refresh_if_clobbered();
      }
      if (g.nclients)
         empty_since = now;
   }

   restore_baseline();
   stop_guardian();
   logmsg(LOG_INFO, "exit");
   return 0;
}
