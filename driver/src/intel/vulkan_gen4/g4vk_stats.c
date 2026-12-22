/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * G4VK_PERF counters and G4VK_DEBUG switches (see g4vk_stats.h).
 */

#include "g4vk_private.h"

#include <inttypes.h>
#include <stdio.h>

#include "util/os_time.h"
#include "util/u_call_once.h"
#include "util/u_debug.h"

int g4vk_perf;
uint64_t g4vk_debug;
unsigned g4vk_forced_flatten;

static const char *const stat_names[G4VK_STAT_COUNT] = {
#define G4VK_STAT_NAME(name) #name,
   G4VK_CMD_STATS(G4VK_STAT_NAME)
   G4VK_DEV_STATS(G4VK_STAT_NAME)
#undef G4VK_STAT_NAME
};

static const struct debug_control debug_control[] = {
   { "nostatecache", G4VK_DEBUG_NOSTATECACHE },
   { "noprogcache", G4VK_DEBUG_NOPROGCACHE },
   { "forcereloc", G4VK_DEBUG_FORCERELOC },
   { "linearscanout", G4VK_DEBUG_LINEARSCANOUT },
   { "nobindcache", G4VK_DEBUG_NOBINDCACHE },
   { "capture", G4VK_DEBUG_CAPTURE },
   { "noidivlower", G4VK_DEBUG_NOIDIVLOWER },
   { "nofpowlower", G4VK_DEBUG_NOFPOWLOWER },
   { "cubesoft", G4VK_DEBUG_CUBESOFT },
   { "nocubelayout", G4VK_DEBUG_NOCUBELAYOUT },
   { "nodirty", G4VK_DEBUG_NODIRTY },
   { "checkdirty", G4VK_DEBUG_CHECKDIRTY },
   { "nosamplershare", G4VK_DEBUG_NOSAMPLERSHARE },
   { "nodynskip", G4VK_DEBUG_NODYNSKIP },
   { "xflushdedup", G4VK_DEBUG_XFLUSHDEDUP },
   { "xfbflush", G4VK_DEBUG_XFBFLUSH },
   { "xsplitflush", G4VK_DEBUG_XSPLITFLUSH },
   { "xtailflush", G4VK_DEBUG_XTAILFLUSH },
   { "xsbatexinv", G4VK_DEBUG_XSBATEXINV },
   { "nourbopt", G4VK_DEBUG_NOURBOPT },
   { "novarylink", G4VK_DEBUG_NOVARYLINK },
   { "novaryflat", G4VK_DEBUG_NOVARYFLAT },
   { "noubopush", G4VK_DEBUG_NOUBOPUSH },
   { "flattencf", G4VK_DEBUG_FLATTENCF },
   { "xdepthlayer", G4VK_DEBUG_XDEPTHLAYER },
   { "checkrepack", G4VK_DEBUG_CHECKREPACK },
   { "cfnote", G4VK_DEBUG_CFNOTE },
   { "noubopushadapt", G4VK_DEBUG_NOUBOPUSHADAPT },
   { "nopcrewrite", G4VK_DEBUG_NOPCREWRITE },
   { "noclearmerge", G4VK_DEBUG_NOCLEARMERGE },
   { "xbltclear", G4VK_DEBUG_XBLTCLEAR },
   { "noprogkeep", G4VK_DEBUG_NOPROGKEEP },
   { "xbigkernel", G4VK_DEBUG_XBIGKERNEL },
   { "nosubmitimm", G4VK_DEBUG_NOSUBMITIMM },
   { "nobeginfast", G4VK_DEBUG_NOBEGINFAST },
   { "nocmdkeep", G4VK_DEBUG_NOCMDKEEP },
   { "nokernelheap", G4VK_DEBUG_NOKERNELHEAP },
   { "noappprogkeep", G4VK_DEBUG_NOAPPPROGKEEP },
   { "norectclear", G4VK_DEBUG_NORECTCLEAR },
   { "noflushtrim", G4VK_DEBUG_NOFLUSHTRIM },
   { "nostateraw", G4VK_DEBUG_NOSTATERAW },
   { "nowsicopy", G4VK_DEBUG_NOWSICOPY },
   { "nowsiimplicit", G4VK_DEBUG_NOWSIIMPLICIT },
   { "nopresubmitreset", G4VK_DEBUG_NOPRESUBMITRESET },
   { "nolazyreset", G4VK_DEBUG_NOLAZYRESET },
   { "nowaitspin", G4VK_DEBUG_NOWAITSPIN },
   { NULL, 0 },
};

static uint64_t
parse_debug(void)
{
   return parse_debug_string(os_get_option("G4VK_DEBUG"), debug_control);
}

/* The lowering switches of the first parse (g4vk_stats.h). */
static uint64_t lowering_bits;

static void
latch_lowering(void)
{
   lowering_bits = parse_debug() & G4VK_DEBUG_LOWERING_BITS;
   if (lowering_bits & G4VK_DEBUG_FLATTENCF) {
      g4vk_forced_flatten =
         CLAMP(debug_get_num_option("G4VK_FLATTEN", G4VK_FLATTEN_LEVELS),
               1, G4VK_FLATTEN_LEVELS);
   }
}

void
g4vk_stats_parse_env(void)
{
   /* The same values for every device: only ever written with what the
    * environment says, except that the lowering switches keep the value
    * of the first parse.
    */
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, latch_lowering);
   g4vk_perf = (int)CLAMP(debug_get_num_option("G4VK_PERF", 0), 0, 2);
   g4vk_debug = (parse_debug() & ~(uint64_t)G4VK_DEBUG_LOWERING_BITS) | lowering_bits;
}

void
g4vk_stats_device_init(struct g4vk_device *device)
{
   struct g4vk_device_stats *s = &device->stats;
   memset(s, 0, sizeof(*s));
   simple_mtx_init(&s->lock, mtx_plain);
   s->start_ns = s->last_ns = os_time_get_nano();
}

/* " name=value" for every counter whose @v is non-zero. */
static void
print_values(const char *prefix, double seconds, const uint64_t *v,
             uint64_t objects_max)
{
   char line[4096];
   int len = snprintf(line, sizeof(line), "g4vk perf%s: %s%.3fs", prefix,
                      prefix[0] ? "" : "+", seconds);
   for (uint32_t i = 0; i < G4VK_STAT_COUNT; i++) {
      const uint64_t x = i == G4VK_STAT_exec_objects_max ? objects_max : v[i];
      if (x == 0 || len >= (int)sizeof(line))
         continue;
      len += snprintf(line + len, sizeof(line) - len, " %s=%" PRIu64,
                      stat_names[i], x);
   }
   fprintf(stderr, "%s\n", line);
}

void
g4vk_stats_device_finish(struct g4vk_device *device)
{
   struct g4vk_device_stats *s = &device->stats;
   if (g4vk_perf) {
      const int64_t now = os_time_get_nano();
      uint64_t v[G4VK_STAT_COUNT];
      for (uint32_t i = 0; i < G4VK_STAT_COUNT; i++)
         v[i] = p_atomic_read(&s->v[i]);
      print_values(" total", (now - s->start_ns) * 1e-9, v,
                   v[G4VK_STAT_exec_objects_max]);
   }
   simple_mtx_destroy(&s->lock);
}

void
g4vk_stats_submit_cmd(struct g4vk_device *device, struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_device_stats *s = &device->stats;
   for (uint32_t i = 0; i < G4VK_STAT_CMD_COUNT; i++) {
      if (cmd->stats.v[i] != 0)
         p_atomic_add(&s->v[i], cmd->stats.v[i]);
   }
   p_atomic_inc(&s->v[G4VK_STAT_cmd_submits]);
   if (cmd->stats.submitted)
      p_atomic_inc(&s->v[G4VK_STAT_cmd_resubmits]);
   cmd->stats.submitted = true;
}

static void
atomic_max(uint64_t *p, uint64_t x)
{
   uint64_t old = p_atomic_read(p);
   while (old < x) {
      const uint64_t prev = p_atomic_cmpxchg(p, old, x);
      if (prev == old)
         break;
      old = prev;
   }
}

void
g4vk_stats_exec_objects(struct g4vk_device *device, uint32_t count)
{
   struct g4vk_device_stats *s = &device->stats;
   p_atomic_add(&s->v[G4VK_STAT_exec_objects], (uint64_t)count);
   atomic_max(&s->v[G4VK_STAT_exec_objects_max], count);
   atomic_max(&s->interval_objects_max, count);
}

void
g4vk_stats_tick(struct g4vk_device *device)
{
   struct g4vk_device_stats *s = &device->stats;
   const int64_t now = os_time_get_nano();
   if (now - p_atomic_read(&s->last_ns) < 1000000000ll)
      return;

   simple_mtx_lock(&s->lock);
   if (now - s->last_ns >= 1000000000ll) {
      uint64_t d[G4VK_STAT_COUNT];
      for (uint32_t i = 0; i < G4VK_STAT_COUNT; i++) {
         const uint64_t v = p_atomic_read(&s->v[i]);
         d[i] = v - s->last[i];
         s->last[i] = v;
      }
      const uint64_t objects_max = p_atomic_xchg(&s->interval_objects_max, 0);
      print_values("", (now - s->last_ns) * 1e-9, d, objects_max);
      p_atomic_set(&s->last_ns, now);
   }
   simple_mtx_unlock(&s->lock);
}
