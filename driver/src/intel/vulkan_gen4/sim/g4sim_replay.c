/* Copyright © 2026 g4vk contributors
 * Copyright © 2006-2022 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: elk elk_fs_thread_payload.cpp.
 *
 * Owner: P5 (shared functions, payload, replay).  Replay of one capture
 * (tier 1, design 7.3) and the subcommands "g4sim replay" and "g4sim cmp".
 *
 * Steps of a replay:
 *   1. refuse what tier 1 does not model (stderr "unsupported: <reason>",
 *      G4_ERR_UNIMPLEMENTED): blending, depth/stencil tests, logic ops,
 *      multisampling, polygon modes other than fill, topologies other than
 *      triangle lists/strips/fans, clipping (a vertex with w <= 0 or a depth
 *      outside the view volume), a drawing-rectangle origin other than 0;
 *   2. vertex fetch from the VERT chunk (util_format unpack, component
 *      control including the vertex/instance id elements);
 *   3. VS threads, two vertices each (SIMD4x2, DMask 0x00ff / 0x000f), URB
 *      writes into VUEs (g4sim_sf_urb.c); URB_PROTOCOL per vertex;
 *   4. primitive assembly, viewport transform from the NDC slot the VS
 *      wrote, destination origin bias, cull per Vulkan's facing rule;
 *   5. setup in C (g4sim_setup.c) and rasterisation (g4sim_rast.c);
 *   6. FS threads per enabled dispatch width: the lit subspans of one
 *      triangle in scan order, two per SIMD8 thread and four per SIMD16
 *      thread (the windower dispatches subspans of one object only; their
 *      order within a thread does not matter to the kernel, design 3.9);
 *      render-target writes into float/integer buffers (g4sim_sf_dp.c);
 *   7. differentials: SIMD8 against SIMD16 (SIMD_MISMATCH), and a second
 *      run with noise in the opaque r0 fields and in every undefined
 *      register (NOISE_MISMATCH); optionally PRM_CONFLICT quirks flipped
 *      (QUIRK_MISMATCH);
 *   8. the image of colour attachment 0 as .g4i (conversion to the
 *      attachment format here).
 */

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan_core.h>

#include "compiler/elk/elk_compiler.h"
#include "compiler/elk/elk_eu_defines.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "g4sim_p5.h"

/* ========================================================================
 * Formats of the colour attachments (the set g4sim_vkrun supports)
 * ======================================================================== */

enum fmt_kind { K_F32, K_U32, K_S32, K_F16, K_UNORM, K_SNORM, K_UINT, K_SINT };

struct fmt {
   VkFormat vk;
   unsigned comps;
   unsigned bits;              /* per component */
   enum fmt_kind kind;
   bool bgra;
};

static const struct fmt formats[] = {
   { VK_FORMAT_R32G32B32A32_SFLOAT, 4, 32, K_F32, false },
   { VK_FORMAT_R32G32B32A32_UINT, 4, 32, K_U32, false },
   { VK_FORMAT_R32G32B32A32_SINT, 4, 32, K_S32, false },
   { VK_FORMAT_R32G32_SFLOAT, 2, 32, K_F32, false },
   { VK_FORMAT_R32G32_UINT, 2, 32, K_U32, false },
   { VK_FORMAT_R32G32_SINT, 2, 32, K_S32, false },
   { VK_FORMAT_R32_SFLOAT, 1, 32, K_F32, false },
   { VK_FORMAT_R32_UINT, 1, 32, K_U32, false },
   { VK_FORMAT_R32_SINT, 1, 32, K_S32, false },
   { VK_FORMAT_R16G16B16A16_SFLOAT, 4, 16, K_F16, false },
   { VK_FORMAT_R16G16B16A16_UNORM, 4, 16, K_UNORM, false },
   { VK_FORMAT_R16G16B16A16_UINT, 4, 16, K_UINT, false },
   { VK_FORMAT_R16G16B16A16_SINT, 4, 16, K_SINT, false },
   { VK_FORMAT_R16_SFLOAT, 1, 16, K_F16, false },
   { VK_FORMAT_R8G8B8A8_UNORM, 4, 8, K_UNORM, false },
   { VK_FORMAT_R8G8B8A8_SNORM, 4, 8, K_SNORM, false },
   { VK_FORMAT_R8G8B8A8_UINT, 4, 8, K_UINT, false },
   { VK_FORMAT_R8G8B8A8_SINT, 4, 8, K_SINT, false },
   { VK_FORMAT_B8G8R8A8_UNORM, 4, 8, K_UNORM, true },
   { VK_FORMAT_R8_UNORM, 1, 8, K_UNORM, false },
   { VK_FORMAT_R8_UINT, 1, 8, K_UINT, false },
};

static const struct fmt *
find_fmt(uint32_t vk)
{
   for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
      if ((uint32_t)formats[i].vk == vk)
         return &formats[i];
   }
   return NULL;
}

static unsigned
fmt_texel_size(const struct fmt *f)
{
   return f->comps * f->bits / 8;
}

/* One component of a render-target write as the attachment stores it.
 * The RT write carries 32-bit values; the conversion is the render cache's
 * (behaviour choices, see the P5 notes): float to UNORM/SNORM clamps and
 * rounds to nearest even, NaN to 0; integers to a narrower integer format
 * clamp to its range.
 */
static uint32_t
convert_component(const struct fmt *f, uint32_t raw)
{
   const float v = g4_bitsf(raw);
   switch (f->kind) {
   case K_F32:
   case K_U32:
   case K_S32:
      return raw;
   case K_F16:
      return _mesa_float_to_half(v);
   case K_UNORM: {
      const float max = (float)((1u << f->bits) - 1);
      if (!(v > 0.0f))
         return 0;
      if (v >= 1.0f)
         return (uint32_t)max;
      return (uint32_t)lrintf(v * max);
   }
   case K_SNORM: {
      const float max = (float)((1u << (f->bits - 1)) - 1);
      float c = isnan(v) ? 0.0f : v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
      return (uint32_t)(int32_t)lrintf(c * max) & ((1u << f->bits) - 1);
   }
   case K_UINT: {
      const uint32_t max = (1u << f->bits) - 1;
      return raw > max ? max : raw;
   }
   case K_SINT: {
      const int32_t max = (int32_t)((1u << (f->bits - 1)) - 1), min = -max - 1;
      int32_t s = (int32_t)raw;
      s = s > max ? max : s < min ? min : s;
      return (uint32_t)s & ((1u << f->bits) - 1);
   }
   }
   return raw;
}

/* Decoded component of a texel (for cmp): *fv for float-like formats, *iv
 * for integers.
 */
static void
decode_component(const struct fmt *f, const uint8_t *texel, unsigned c,
                 double *fv, int64_t *iv, bool *is_int)
{
   const unsigned cc = f->bgra && c < 3 ? 2 - c : c;
   uint32_t raw = 0;
   memcpy(&raw, texel + cc * f->bits / 8, f->bits / 8);
   *is_int = f->kind == K_U32 || f->kind == K_S32 || f->kind == K_UINT || f->kind == K_SINT;
   *fv = 0.0;
   *iv = 0;
   switch (f->kind) {
   case K_F32: *fv = g4_bitsf(raw); break;
   case K_F16: *fv = _mesa_half_to_float((uint16_t)raw); break;
   case K_UNORM: *fv = raw / (double)((1u << f->bits) - 1); break;
   case K_SNORM: {
      const int32_t s = (int32_t)(raw << (32 - f->bits)) >> (32 - f->bits);
      const double m = (double)((1u << (f->bits - 1)) - 1);
      *fv = s / m < -1.0 ? -1.0 : s / m;
      break;
   }
   case K_U32: case K_UINT: *iv = raw; break;
   case K_S32: *iv = (int32_t)raw; break;
   case K_SINT: *iv = (int32_t)(raw << (32 - f->bits)) >> (32 - f->bits); break;
   }
}

/* ========================================================================
 * Images (.g4i, g4sim_private.h section 7)
 * ======================================================================== */

static int
write_g4i(const char *path, const struct g4_rt_buffer *rt)
{
   const struct fmt *f = find_fmt(rt->vk_format);
   if (f == NULL)
      return -1;
   FILE *out = fopen(path, "wb");
   if (out == NULL)
      return -1;
   struct g4i_header h = {
      .magic = G4I_MAGIC, .width = rt->width, .height = rt->height,
      .vk_format = rt->vk_format, .texel_size = fmt_texel_size(f),
      .has_coverage = 1,
   };
   bool ok = fwrite(&h, sizeof(h), 1, out) == 1;
   uint8_t texel[16];
   for (size_t p = 0; ok && p < (size_t)rt->width * rt->height; p++) {
      memset(texel, 0, sizeof(texel));
      for (unsigned c = 0; c < f->comps; c++) {
         const unsigned src = f->bgra && c < 3 ? 2 - c : c;
         const uint32_t v = convert_component(f, rt->texel[4 * p + src]);
         memcpy(texel + c * f->bits / 8, &v, f->bits / 8);
      }
      ok = fwrite(texel, h.texel_size, 1, out) == 1;
   }
   if (ok)
      ok = fwrite(rt->covered, 1, (size_t)rt->width * rt->height, out) ==
           (size_t)rt->width * rt->height;
   ok &= fclose(out) == 0;
   return ok ? 0 : -1;
}

struct image {
   struct g4i_header h;
   const struct fmt *f;
   uint8_t *data;
   const uint8_t *cov;           /* NULL without coverage */
};

static int
read_g4i(const char *path, struct image *img, char *err, size_t err_size)
{
   memset(img, 0, sizeof(*img));
   FILE *in = fopen(path, "rb");
   if (in == NULL) {
      snprintf(err, err_size, "%s: %s", path, strerror(errno));
      return -1;
   }
   if (fread(&img->h, sizeof(img->h), 1, in) != 1 || img->h.magic != G4I_MAGIC) {
      snprintf(err, err_size, "%s: not a .g4i image", path);
      fclose(in);
      return -1;
   }
   img->f = find_fmt(img->h.vk_format);
   if (img->f == NULL || img->h.texel_size != fmt_texel_size(img->f) ||
       img->h.width == 0 || img->h.height == 0 || img->h.width > 16384 ||
       img->h.height > 16384) {
      snprintf(err, err_size, "%s: unsupported format %u or size %ux%u", path,
               img->h.vk_format, img->h.width, img->h.height);
      fclose(in);
      return -1;
   }
   const size_t n = (size_t)img->h.width * img->h.height;
   const size_t bytes = n * img->h.texel_size + (img->h.has_coverage ? n : 0);
   img->data = malloc(bytes);
   if (img->data == NULL || fread(img->data, 1, bytes, in) != bytes) {
      snprintf(err, err_size, "%s: short file", path);
      free(img->data);
      img->data = NULL;
      fclose(in);
      return -1;
   }
   fclose(in);
   img->cov = img->h.has_coverage ? img->data + n * img->h.texel_size : NULL;
   return 0;
}

/* ========================================================================
 * The replay
 * ======================================================================== */

/* Per-stage numbers the replay prints. */
struct replay_stats {
   unsigned vs_threads, triangles, culled;
   unsigned fs_threads[2];       /* SIMD8, SIMD16 */
};

/* First thread with an ERROR or FATAL event (for the trace pass). */
struct first_error {
   bool set;
   enum g4_stage stage;
   int thread;
   unsigned width;
};

struct replay {
   const struct g4c_file *f;
   struct g4_env *env;
   const struct g4_replay_options *opt;
   struct g4_replay_ctx ctx;
   struct replay_stats stats;
   const struct intel_device_info *devinfo;
   const struct elk_isa_info *isa;

   const struct g4c_kern *kvs, *kfs, *ksf;
   const struct g4c_unit *uvs, *ufs, *usf, *uclip;
   const struct g4c_rast *rast;
   struct g4_kernel vs_kernel, fs_kernel;
   bool vs_decoded, fs_decoded;

   /* Draw */
   unsigned num_vertices;        /* VS invocations */
   struct g4_svertex *sv;        /* per invocation, after the viewport */
   uint32_t *tri;                /* 3 per triangle: invocation indices */
   unsigned num_tri;
   uint8_t *tri_back;            /* back facing */
   uint8_t *tri_provoking;       /* index 0..2 of the provoking vertex */

   /* FS */
   const struct elk_fs_prog_key *fs_key;
   const struct elk_sf_prog_key *sf_key;
   bool sd_present, ds_present, dd_present, aa_reg, aa_in_msg;
   const g4_reg *curbe;
   unsigned hw_topology;

   /* Threads */
   struct g4_thread *thread;
   uint8_t prev_istack[16], prev_lstack[16], prev_imsd, prev_lmsd;
   bool have_prev_stack;

   /* Trace pass */
   FILE *trace;
   enum g4_stage trace_stage;
   int trace_thread;
   unsigned trace_width;
   unsigned current_width;
   struct first_error first_error;
   bool quiet;                   /* noise / differential runs: no printing */

   /* the sink chained behind our own */
   void (*user_report)(struct g4_env *, const struct g4_report_event *);
};

static void
unsupported_msg(const char *fmt, ...) PRINTFLIKE(1, 2);

static void
unsupported_msg(const char *fmt, ...)
{
   va_list ap;
   fprintf(stderr, "g4sim replay: unsupported: ");
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fprintf(stderr, "\n");
}

/* The replay's report sink: remembers the first failing thread, prints
 * through the caller's sink unless quiet.
 */
static struct replay *sink_replay;

static void
replay_sink(struct g4_env *env, const struct g4_report_event *ev)
{
   struct replay *r = sink_replay;
   if (r == NULL)
      return;
   if (ev->severity != G4_SEV_WARN && !r->first_error.set && ev->thread >= 0) {
      r->first_error.set = true;
      r->first_error.stage = ev->stage;
      r->first_error.thread = ev->thread;
      r->first_error.width = r->current_width;
   }
   if (!r->quiet && r->user_report != NULL)
      r->user_report(env, ev);
}

static void
start_thread(struct replay *r, struct g4_thread *t)
{
   if (r->env->quirks.maskstack_persist && r->have_prev_stack) {
      memcpy(t->istack, r->prev_istack, sizeof(t->istack));
      memcpy(t->lstack, r->prev_lstack, sizeof(t->lstack));
      t->imsd = r->prev_imsd;
      t->lmsd = r->prev_lmsd;
   }
   r->env->trace = (r->trace != NULL && t->stage == r->trace_stage &&
                    t->index == r->trace_thread &&
                    (t->stage != G4_STAGE_FS || r->current_width == r->trace_width))
                      ? r->trace : NULL;
   if (r->env->trace != NULL)
      fprintf(r->env->trace, "trace: %s thread %d%s%s\n", g4_stage_name(t->stage),
              t->index, t->stage == G4_STAGE_FS ? ", SIMD" : "",
              t->stage == G4_STAGE_FS ? (r->current_width == 8 ? "8" : "16") : "");
}

static void
end_thread(struct replay *r, const struct g4_thread *t)
{
   memcpy(r->prev_istack, t->istack, sizeof(r->prev_istack));
   memcpy(r->prev_lstack, t->lstack, sizeof(r->prev_lstack));
   r->prev_imsd = t->imsd;
   r->prev_lmsd = t->lmsd;
   r->have_prev_stack = true;
   r->env->trace = NULL;
}

/* Maps a thread status to the replay's: G4_OK continues; HANG, NO_EOT and
 * CHECK stop the stage (the event is reported); UNIMPLEMENTED stops the
 * replay.
 */
static enum g4_status
thread_status(enum g4_status st)
{
   return st;
}

/* The stored value of one component as a float (UNORM/SNORM/F16 after
 * the attachment's quantisation).
 */
static float
stored_float(const struct fmt *f, uint32_t raw)
{
   const uint32_t v = convert_component(f, raw);
   switch (f->kind) {
   case K_F16:
      return _mesa_half_to_float((uint16_t)v);
   case K_UNORM:
      return v / (float)((1u << f->bits) - 1);
   case K_SNORM: {
      const int32_t s = (int32_t)(v << (32 - f->bits)) >> (32 - f->bits);
      const float m = (float)((1u << (f->bits - 1)) - 1);
      return MAX2(s / m, -1.0f);
   }
   default:
      return g4_bitsf(v);
   }
}

/* Colour attachment 0 as the .g4i; a 4-sample attachment (a surface of
 * twice the size) resolved as the driver's resolve does: the average of
 * the 2x2 texels of a pixel, sample s at (2x + (s & 1), 2y + (s >> 1)).
 */
static int
write_rt0(const struct replay *r, const char *path)
{
   const struct g4_rt_buffer *rt = &r->ctx.rt[0];
   if (r->rast->rt[0].samples != 4)
      return write_g4i(path, rt);
   const struct fmt *f = find_fmt(rt->vk_format);
   struct g4_rt_buffer res = *rt;
   res.width = rt->width / 2;
   res.height = rt->height / 2;
   const size_t n = (size_t)res.width * res.height;
   res.texel = calloc(n * 4, sizeof(uint32_t));
   res.covered = calloc(n, 1);
   res.poison = NULL;
   int ret = -1;
   if (f != NULL && res.texel != NULL && res.covered != NULL) {
      for (unsigned y = 0; y < res.height; y++) {
         for (unsigned x = 0; x < res.width; x++) {
            const size_t p = (size_t)y * res.width + x;
            for (unsigned c = 0; c < 4; c++) {
               float sum = 0.0f;
               for (unsigned s = 0; s < 4; s++) {
                  const size_t q = (size_t)(2 * y + (s >> 1)) * rt->width +
                                   2 * x + (s & 1);
                  sum += stored_float(f, rt->texel[4 * q + c]);
                  res.covered[p] |= rt->covered[q];
               }
               res.texel[4 * p + c] = g4_fbits(sum * 0.25f);
            }
         }
      }
      ret = write_g4i(path, &res);
   }
   free(res.texel);
   free(res.covered);
   return ret;
}

/* ---- capture access ---------------------------------------------------- */

static const struct g4c_unit *
unit_of(const struct g4c_file *f, enum g4_stage s)
{
   return f->unit[s];
}

static const int8_t *
vue_slot_to_varying(const struct g4c_file *f, const struct g4c_kern *k)
{
   return g4c_range(f, k, k->vue_slot_to_varying_offset, k->vue_slot_to_varying_count);
}

static int
vue_varying_to_slot(const struct g4c_file *f, const struct g4c_kern *k,
                    unsigned varying)
{
   const int8_t *m = g4c_range(f, k, k->vue_varying_to_slot_offset,
                               k->vue_varying_to_slot_count);
   if (m == NULL || varying >= k->vue_varying_to_slot_count)
      return -1;
   return m[varying];
}

/* ---- step 1: what tier 1 refuses ---------------------------------------- */

static bool
check_supported(struct replay *r)
{
   const struct g4c_file *f = r->f;
   const struct g4c_head *h = f->head;
   if (h->draw_flags & G4C_DRAW_REFUSED) {
      unsupported_msg("the driver refused the draw (%.*s)", (int)f->note_size,
                      f->note ? f->note : "");
      return false;
   }
   if (h->draw_flags & G4C_DRAW_TRUNCATED) {
      unsupported_msg("vertex data over the capture cap (TRUNCATED)");
      return false;
   }
   if (r->kvs == NULL || r->kfs == NULL || r->uvs == NULL || r->ufs == NULL ||
       r->rast == NULL || f->vert == NULL) {
      unsupported_msg("the capture lacks a VS or FS kernel, unit state, RAST or VERT");
      return false;
   }
   if (!(r->ufs->flags & G4C_UNIT_ENABLE)) {
      unsupported_msg("WM thread dispatch disabled (no FS threads)");
      return false;
   }
   const struct g4c_rast *rs = r->rast;
   if (rs->num_rt == 0) {
      unsupported_msg("no colour attachment");
      return false;
   }
   for (unsigned i = 0; i < rs->num_rt; i++) {
      if (rs->rt[i].blend_enable) {
         unsupported_msg("needs-blend: blending on colour attachment %u (tier 3a)", i);
         return false;
      }
      if (find_fmt(rs->rt[i].vk_format) == NULL) {
         unsupported_msg("colour attachment %u format %u", i, rs->rt[i].vk_format);
         return false;
      }
   }
   if (rs->logic_op_enable) {
      unsupported_msg("logic op (tier 3a)");
      return false;
   }
   if (rs->depth_format != 0 && (rs->depth_test || rs->stencil_test)) {
      unsupported_msg("needs-depth: depth or stencil test (tier 3a)");
      return false;
   }
   /* 4 samples: the driver draws a single-sample surface of twice the
    * size (STATUS "Multisampling"), and the capture holds that surface and
    * the scaled viewport and scissor, so the replay draws it as it is and
    * resolves the image it writes (write_rt0).  Only float and normalized
    * colour attachments, which the resolve averages.
    */
   if (rs->samples > 1 || rs->rt[0].samples > 1) {
      bool ok = rs->samples == 4;
      for (unsigned i = 0; ok && i < rs->num_rt; i++) {
         const struct fmt *f = find_fmt(rs->rt[i].vk_format);
         ok = rs->rt[i].samples == 4 && (rs->rt[i].width & 1) == 0 &&
              (rs->rt[i].height & 1) == 0 && f != NULL &&
              (f->kind == K_F32 || f->kind == K_F16 || f->kind == K_UNORM ||
               f->kind == K_SNORM);
      }
      if (!ok) {
         unsupported_msg("multisampling (%u samples) other than 4 samples on float or "
                         "normalized attachments", rs->samples);
         return false;
      }
   }
   if (rs->polygon_mode != VK_POLYGON_MODE_FILL) {
      unsupported_msg("polygon mode %u (tier 3a)", rs->polygon_mode);
      return false;
   }
   if (rs->draw_rect[0] != 0 || rs->draw_rect[1] != 0) {
      unsupported_msg("drawing rectangle origin %u,%u", rs->draw_rect[0], rs->draw_rect[1]);
      return false;
   }
   const uint32_t topo = f->vert->topology;
   if (topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST &&
       topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP &&
       topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) {
      unsupported_msg("topology %u: tier 1 draws triangle lists, strips and fans", topo);
      return false;
   }
   if (r->ksf != NULL && r->ksf->key_size >= sizeof(struct elk_sf_prog_key)) {
      r->sf_key = g4c_range(f, r->ksf, r->ksf->key_offset, sizeof(struct elk_sf_prog_key));
      if (r->sf_key != NULL && r->sf_key->do_twoside_color) {
         unsupported_msg("two-sided colour in the SF key");
         return false;
      }
      if (r->sf_key != NULL && r->sf_key->primitive != ELK_SF_PRIM_TRIANGLES) {
         unsupported_msg("SF key primitive %u (tier 1: filled triangles)",
                         (unsigned)r->sf_key->primitive);
         return false;
      }
   } else {
      unsupported_msg("no SF kernel key in the capture (interpolation modes unknown)");
      return false;
   }
   if (r->kfs->key_size >= sizeof(struct elk_fs_prog_key))
      r->fs_key = g4c_range(f, r->kfs, r->kfs->key_offset, sizeof(struct elk_fs_prog_key));
   if (r->fs_key == NULL) {
      unsupported_msg("no FS key in the capture");
      return false;
   }
   if (r->kfs->computed_depth_mode != 0 || (r->ufs->flags & G4C_UNIT_WM_COMPUTED_DEPTH)) {
      /* Computed depth goes to a depth buffer tier 1 does not have; the
       * colour is still checked, the depth phase of the message ignored.
       */
   }
   return true;
}

/* ---- step 2: vertex fetch ------------------------------------------------ */

struct vertex_in {
   uint32_t d[G4_MAX_VUE_SLOTS][4];
   uint8_t def[G4_MAX_VUE_SLOTS];
};

static bool
read_index(const struct g4c_file *f, unsigned i, uint32_t *out)
{
   const struct g4c_vert *v = f->vert;
   const uint8_t *ib = g4c_range(f, v, v->index_offset, v->index_data_size);
   const unsigned sz = v->index_size;
   if (ib == NULL || (uint64_t)(i + 1) * sz > v->index_data_size)
      return false;
   uint32_t x = 0;
   memcpy(&x, ib + (size_t)i * sz, sz);
   *out = x;
   return true;
}

static bool
fetch_vertex(struct replay *r, uint32_t vertex_index, uint32_t vid,
             uint32_t instance, struct vertex_in *out)
{
   const struct g4c_file *f = r->f;
   const struct g4c_vert *v = f->vert;
   const struct g4c_vertex_element *ve =
      g4c_range(f, v, v->elements_offset, v->num_elements * sizeof(*ve));
   const struct g4c_vertex_buffer *vb =
      g4c_range(f, v, v->buffers_offset, v->num_buffers * sizeof(*vb));
   memset(out, 0, sizeof(*out));
   for (unsigned e = 0; e < v->num_elements; e++) {
      if (!ve[e].valid)
         continue;
      const unsigned slot = ve[e].dest_offset / 4;
      if (slot >= G4_MAX_VUE_SLOTS || (ve[e].dest_offset & 3)) {
         unsupported_msg("vertex element %u at destination offset %u", e, ve[e].dest_offset);
         return false;
      }
      uint32_t src[4] = { 0, 0, 0, 0 };
      bool need_src = false;
      for (unsigned c = 0; c < 4; c++)
         need_src |= ve[e].component[c] == G4C_VE_COMPONENT_STORE_SRC;
      bool is_int = false;
      if (need_src) {
         const struct g4c_vertex_buffer *b = NULL;
         for (unsigned i = 0; i < v->num_buffers; i++) {
            if (vb[i].index == ve[e].buffer_index)
               b = &vb[i];
         }
         if (b == NULL) {
            unsupported_msg("vertex element %u reads buffer %u, not in the capture",
                            e, ve[e].buffer_index);
            return false;
         }
         const uint32_t idx = b->instanced
                                 ? v->start_instance + (b->step_rate ? instance / b->step_rate : 0)
                                 : vertex_index;
         const enum pipe_format pf = (enum pipe_format)ve[e].pipe_format;
         const unsigned size = util_format_get_blocksize(pf);
         const uint64_t off = (uint64_t)idx * b->pitch + ve[e].source_offset;
         const uint8_t *data = g4c_range(f, v, b->data_offset, b->data_size);
         if (size == 0 || pf == PIPE_FORMAT_NONE) {
            unsupported_msg("vertex element %u format (pipe_format %u)", e, ve[e].pipe_format);
            return false;
         }
         if (data == NULL || off < b->base_offset ||
             off - b->base_offset + size > b->data_size) {
            unsupported_msg("vertex %u of buffer %u lies outside the captured data",
                            idx, b->index);
            return false;
         }
         util_format_unpack_rgba(pf, src, data + (off - b->base_offset), 1);
         is_int = util_format_is_pure_integer(pf);
      }
      for (unsigned c = 0; c < 4; c++) {
         uint32_t val;
         switch (ve[e].component[c]) {
         case G4C_VE_COMPONENT_NOSTORE: continue;
         case G4C_VE_COMPONENT_STORE_SRC: val = src[c]; break;
         case G4C_VE_COMPONENT_STORE_0: val = 0; break;
         case G4C_VE_COMPONENT_STORE_1_FP: val = 0x3f800000u; break;
         case G4C_VE_COMPONENT_STORE_1_INT: val = 1; break;
         case G4C_VE_COMPONENT_STORE_VID: val = vid; break;
         case G4C_VE_COMPONENT_STORE_IID: val = instance; break;
         default:
            unsupported_msg("vertex element %u component control %u", e, ve[e].component[c]);
            return false;
         }
         (void)is_int;
         out->d[slot][c] = val;
         out->def[slot] |= (uint8_t)(1u << c);
      }
   }
   return true;
}

/* ---- step 3: VS ---------------------------------------------------------- */

static enum g4_status
run_vs(struct replay *r, const struct vertex_in *in, unsigned n)
{
   struct g4_env *env = r->env;
   const struct g4c_unit *u = r->uvs;
   const unsigned attrs = 2 * u->urb_read_length;
   const g4_reg *curbe = NULL;
   unsigned curbe_regs = r->kvs->curb_read_length;
   if (curbe_regs) {
      if (r->curbe == NULL || r->f->curb == NULL ||
          u->curbe_read_offset + curbe_regs > r->f->curb->total_regs) {
         unsupported_msg("VS CURBE read beyond the captured constant buffer");
         return G4_ERR_UNIMPLEMENTED;
      }
      curbe = r->curbe + u->curbe_read_offset;
   }
   r->ctx.vue_alloc_slots = u->urb_entry_alloc_size * 4; /* 512-bit rows: 4 slots */
   if (r->ctx.vue_alloc_slots > G4_MAX_VUE_SLOTS)
      r->ctx.vue_alloc_slots = G4_MAX_VUE_SLOTS;
   if (attrs > G4_MAX_VUE_SLOTS) {
      unsupported_msg("VS reads %u attribute slots", attrs);
      return G4_ERR_UNIMPLEMENTED;
   }
   const bool fp_alt = (u->flags & G4C_UNIT_FP_ALT) != 0;
   r->have_prev_stack = false;

   for (unsigned v0 = 0; v0 < n; v0 += 2) {
      const unsigned nv = n - v0 >= 2 ? 2 : 1;
      struct g4_thread *t = r->thread;
      g4_thread_init(t, &r->vs_kernel, env, 0, nv == 2 ? 0x00ff : 0x000f, fp_alt, false);
      t->index = (int)(v0 / 2);
      struct g4_vs_dispatch d = {
         .num_vertices = nv,
         .urb_handle = { G4_URB_HANDLE_BASE + v0, G4_URB_HANDLE_BASE + v0 + 1 },
         .curbe = curbe,
         .curbe_regs = curbe_regs,
         .attr = { (const uint32_t (*)[4])in[v0].d,
                   nv == 2 ? (const uint32_t (*)[4])in[v0 + 1].d : NULL },
         .num_attrs = attrs,
         .grf_start = r->kvs->dispatch_grf_start_reg,
         .noise_seed = env->seed,
      };
      g4_build_vs_payload(t, &d);
      /* Attribute slots no vertex element wrote are undefined. */
      for (unsigned a = 0; a < attrs; a++) {
         const unsigned nr = d.grf_start + curbe_regs + a;
         if (nr >= G4_NUM_GRF)
            break;
         uint32_t def = 0;
         for (unsigned v = 0; v < nv; v++) {
            for (unsigned c = 0; c < 4; c++) {
               if (in[v0 + v].def[a] & (1u << c))
                  def |= g4_dword_bytes(4 * v + c, 1);
            }
         }
         t->grf_def[nr] = def;
      }
      r->ctx.vs_vertices = nv;
      r->ctx.vs_handle[0] = G4_URB_HANDLE_BASE + v0;
      r->ctx.vs_handle[1] = G4_URB_HANDLE_BASE + v0 + 1;
      start_thread(r, t);
      enum g4_status st = g4_thread_run(t);
      end_thread(r, t);
      r->stats.vs_threads++;
      if (st != G4_OK)
         return thread_status(st);
      for (unsigned v = 0; v < nv; v++) {
         const struct g4_vue *vue = &r->ctx.vue[v0 + v];
         if (!vue->complete || !vue->used) {
            if (g4_report(env, G4_CHECK_URB_PROTOCOL, t, t->kernel, UINT32_MAX, -1,
                          "vertex %u: the VS thread ended without a complete+used URB write",
                          v0 + v))
               return G4_ERR_CHECK;
         }
      }
   }
   return G4_OK;
}

/* ---- step 4: primitives and the viewport -------------------------------- */

static bool
build_vertices(struct replay *r)
{
   const struct g4c_rast *rs = r->rast;
   const int ndc = vue_varying_to_slot(r->f, r->kvs, ELK_VARYING_SLOT_NDC);
   const int pos = vue_varying_to_slot(r->f, r->kvs, VARYING_SLOT_POS);
   if (ndc < 0 || pos < 0 || ndc >= G4_MAX_VUE_SLOTS || pos >= G4_MAX_VUE_SLOTS) {
      unsupported_msg("the VS VUE map has no NDC or position slot");
      return false;
   }
   const float vx = g4_bitsf(rs->viewport[0]), vy = g4_bitsf(rs->viewport[1]);
   const float vw = g4_bitsf(rs->viewport[2]), vh = g4_bitsf(rs->viewport[3]);
   const float zmin = g4_bitsf(rs->viewport[4]), zmax = g4_bitsf(rs->viewport[5]);
   const float bx = r->usf ? g4_bitsf(r->usf->dest_origin_bias_x) : 0.5f;
   const float by = r->usf ? g4_bitsf(r->usf->dest_origin_bias_y) : 0.5f;
   const bool depth_clip = r->uclip == NULL || (r->uclip->flags & G4C_UNIT_CLIP_VP_Z);

   for (unsigned i = 0; i < r->num_vertices; i++) {
      const struct g4_vue *vue = &r->ctx.vue[i];
      struct g4_svertex *s = &r->sv[i];
      s->vue = vue;
      if ((vue->def[ndc] & 0xf) != 0xf || (vue->def[pos] & 0xf) != 0xf) {
         if (g4_report(r->env, G4_CHECK_URB_PROTOCOL, NULL, NULL, UINT32_MAX, -1,
                       "vertex %u: the VS left the position or NDC slot undefined", i))
            return false;
      }
      const float w = g4_bitsf(vue->d[pos][3]);
      const float cz = g4_bitsf(vue->d[pos][2]);
      if (!(w > 0.0f) || (depth_clip && (cz < 0.0f || cz > w))) {
         unsupported_msg("needs-clip: vertex %u has clip w %g, z %g (tier 1 draws "
                         "primitives inside the view volume only)", i, w, cz);
         return false;
      }
      const float nx = g4_bitsf(vue->d[ndc][0]), ny = g4_bitsf(vue->d[ndc][1]);
      const float nz = g4_bitsf(vue->d[ndc][2]);
      s->inv_w = g4_bitsf(vue->d[ndc][3]);
      /* Vulkan 1.1 section 24.5 with the SF unit's destination origin bias. */
      s->x = vx + vw * 0.5f * (nx + 1.0f) - bx;
      s->y = vy + vh * 0.5f * (ny + 1.0f) - by;
      s->z = zmin + (zmax - zmin) * nz;
   }
   return true;
}

static bool
assemble(struct replay *r, const uint32_t *restart_before)
{
   const uint32_t topo = r->f->vert->topology;
   const unsigned n = r->num_vertices;
   r->tri = malloc(sizeof(uint32_t) * 3 * (n ? n : 1));
   r->tri_back = malloc(n ? n : 1);
   r->tri_provoking = malloc(n ? n : 1);
   if (r->tri == NULL || r->tri_back == NULL || r->tri_provoking == NULL)
      return false;
   const unsigned per_inst = r->f->vert->vertex_count;
   for (unsigned inst = 0; per_inst && inst < n / per_inst; inst++) {
      const unsigned base = inst * per_inst;
      unsigned run = 0; /* vertices since the start or a restart */
      for (unsigned i = 0; i < per_inst; i++) {
         if (restart_before != NULL && restart_before[base + i]) {
            run = 0;
            continue;
         }
         run++;
         uint32_t a, b, c;
         unsigned pv = 0;
         if (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
            if (run % 3 != 0)
               continue;
            a = base + i - 2; b = base + i - 1; c = base + i;
         } else if (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) {
            if (run < 3)
               continue;
            const unsigned k = run - 3; /* triangle number in the strip */
            if (k % 2 == 0) { a = base + i - 2; b = base + i - 1; }
            else { a = base + i - 1; b = base + i - 2; pv = 1; }
            c = base + i;
         } else { /* fan */
            if (run < 3)
               continue;
            a = base + i - 1; b = base + i; c = base + i - run + 1;
            /* Vulkan: vertices (i+1, i+2, 0) with provoking vertex i+1. */
         }
         (void)pv;
         r->tri[3 * r->num_tri + 0] = a;
         r->tri[3 * r->num_tri + 1] = b;
         r->tri[3 * r->num_tri + 2] = c;
         /* Vulkan's provoking vertex (first vertex convention): the
          * strip's odd triangles are listed (i+1, i, i+2) above, so the
          * provoking vertex i is the second entry; lists and fans: the first.
          */
         r->tri_provoking[r->num_tri] = topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP &&
                                        ((run - 3) & 1) ? 1 : 0;
         r->num_tri++;
      }
   }
   return true;
}

/* Vulkan 1.1 section 25.7.1: a = -1/2 sum(x_i y_{i+1} - x_{i+1} y_i) in
 * framebuffer coordinates; positive with VK_FRONT_FACE_COUNTER_CLOCKWISE is
 * front facing.
 */
static double
signed_area(const struct g4_svertex *const v[3])
{
   double a = 0;
   for (unsigned i = 0; i < 3; i++) {
      const struct g4_svertex *p = v[i], *q = v[(i + 1) % 3];
      a += (double)p->x * q->y - (double)q->x * p->y;
   }
   return -0.5 * a;
}

/* ---- step 6: FS ---------------------------------------------------------- */

/* wm_iz_table of elk_fs_thread_payload.cpp (pinned commit), the presence
 * bits only: sd_present, sd_to_rt, dd_present, ds_present per
 * ELK_WM_IZ_* lookup value, plus whether the mode is "promoted" (P).
 */
static const uint8_t iz_table[64][5] = {
   /* mode, sd_present, sd_to_rt, dd_present, ds_present */
   {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{2,1,1,0,0},{2,0,1,0,0},{2,0,1,0,0},
   {0,0,0,0,0},{0,0,0,0,0},{1,0,1,1,0},{1,0,1,1,0},{0,0,0,0,0},{2,1,1,0,0},{1,0,1,1,0},{1,0,1,1,0},
   {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{2,1,1,0,0},{2,0,1,0,0},{2,0,1,0,0},
   {0,0,0,0,0},{0,0,0,0,0},{1,0,1,1,0},{1,0,1,1,0},{0,0,0,0,0},{2,1,1,0,0},{1,0,1,1,0},{1,0,1,1,0},
   {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{2,1,1,0,1},{2,0,1,0,1},{2,0,1,0,1},
   {0,0,0,0,0},{0,0,0,0,0},{1,0,1,1,1},{1,0,1,1,1},{0,0,0,0,0},{2,1,1,0,1},{1,0,1,1,1},{1,0,1,1,1},
   {0,0,0,0,0},{1,0,0,0,1},{0,0,0,0,0},{1,0,1,0,1},{0,0,0,0,0},{1,1,1,0,1},{1,0,1,0,1},{1,0,1,0,1},
   {0,0,0,0,0},{1,1,1,1,1},{1,0,1,1,1},{1,0,1,1,1},{0,0,0,0,0},{1,1,1,1,1},{1,0,1,1,1},{1,0,1,1,1},
};

static bool
fs_payload_layout(struct replay *r)
{
   const struct elk_fs_prog_key *key = r->fs_key;
   const unsigned lookup = key->iz_lookup & 63;
   const bool kill_stats = key->stats_wm && (lookup & ELK_WM_IZ_PS_KILL_ALPHATEST_BIT) &&
                           iz_table[lookup][0] == 0;
   r->sd_present = iz_table[lookup][1] || (r->kfs->flags & G4C_KERN_USES_SRC_DEPTH) || kill_stats;
   r->ds_present = iz_table[lookup][4];
   r->dd_present = iz_table[lookup][3];
   r->aa_reg = r->ds_present || key->line_aa != ELK_NEVER;
   /* The AA register travels in the render-target write when the payload
    * has destination stencil, or always with line AA; with line AA
    * "sometimes" the kernel tests r1.6 bit 26 at run time, which is 0 here
    * (triangles), and sends the message without it.
    */
   r->aa_in_msg = r->ds_present || key->line_aa == ELK_ALWAYS;
   return true;
}

/* One FS thread over subspans ss[0..n) of a triangle; a slot whose
 * covered mask is 0 is an empty slot (not dispatched, EMask bits clear).
 */
static enum g4_status
run_fs_thread(struct replay *r, unsigned width, const struct g4_setup *su,
              const struct g4_subspan *ss, unsigned n, int index)
{
   struct g4_env *env = r->env;
   struct g4_thread *t = r->thread;
   const struct g4c_kern *k = r->kfs;
   const uint32_t entry = width == 8 ? 0 : k->prog_offset_16;
   const unsigned grf_start = width == 8 ? k->dispatch_grf_start_reg
                                         : k->dispatch_grf_start_reg_16;
   uint16_t pixel_mask = 0, dispatch_mask = 0;
   struct g4_fs_dispatch d;
   memset(&d, 0, sizeof(d));
   d.width = width;
   float depth[16];
   for (unsigned i = 0; i < n; i++) {
      d.subspan_x[i] = ss[i].x;
      d.subspan_y[i] = ss[i].y;
      pixel_mask |= (uint16_t)(ss[i].covered << (4 * i));
      if (ss[i].covered != 0)
         dispatch_mask |= (uint16_t)(0xfu << (4 * i));
      for (unsigned p = 0; p < 4; p++) {
         const float px = (float)(ss[i].x + (p & 1)), py = (float)(ss[i].y + (p >> 1));
         depth[4 * i + p] = su->z0 + su->dzdx * (px - su->xstart) + su->dzdy * (py - su->ystart);
      }
   }
   for (unsigned i = 4 * n; i < 16; i++)
      depth[i] = 0.0f;
   d.pixel_mask = pixel_mask;
   d.dispatch_mask = dispatch_mask;
   d.back_facing = su->back_facing;
   d.start_x = su->xstart;
   d.start_y = su->ystart;
   d.src_depth = depth;
   d.src_depth_present = r->sd_present;
   d.aa_present = r->aa_reg;
   d.dst_depth_present = r->dd_present;
   d.curbe_regs = k->curb_read_length;
   d.curbe = d.curbe_regs ? r->curbe + r->ufs->curbe_read_offset : NULL;
   d.setup = su->reg;
   d.setup_regs = su->num_regs;
   d.grf_start = grf_start;
   d.noise_seed = env->seed;

   g4_thread_init(t, &r->fs_kernel, env, entry, dispatch_mask,
                  (r->ufs->flags & G4C_UNIT_FP_ALT) != 0, false);
   t->index = index;
   t->dispatch_width = width;
   g4_build_fs_payload(t, &d);
   t->grf[1].ud[6] |= r->hw_topology & 0x1f;
   for (unsigned i = 0; i < su->num_regs; i++) {
      const unsigned nr = grf_start + d.curbe_regs + i;
      if (nr >= G4_NUM_GRF)
         break;
      t->grf_def[nr] = su->def[i];
      t->grf_poison[nr] = su->poison[i];
   }

   struct g4_fs_thread_info *fs = &r->ctx.fs;
   memset(fs, 0, sizeof(*fs));
   fs->width = width;
   memcpy(fs->subspan_x, d.subspan_x, sizeof(fs->subspan_x));
   memcpy(fs->subspan_y, d.subspan_y, sizeof(fs->subspan_y));
   fs->pixel_mask = pixel_mask;
   fs->dispatch_mask = dispatch_mask;
   fs->aa_in_payload = r->aa_in_msg;
   if (r->ctx.scratch_size) {
      memset(r->ctx.scratch, 0, r->ctx.scratch_size);
      memset(r->ctx.scratch_def, 0, r->ctx.scratch_size);
   }

   start_thread(r, t);
   enum g4_status st = g4_thread_run(t);
   end_thread(r, t);
   r->stats.fs_threads[width == 16]++;
   if (st != G4_OK)
      return thread_status(st);
   if (!fs->rt_last_seen &&
       g4_report(env, G4_CHECK_RT_NOT_LAST, t, t->kernel, UINT32_MAX, -1,
                 "the thread ended without a render-target write with last-RT select"))
      return G4_ERR_CHECK;
   return G4_OK;
}

static void
clear_rts(struct replay *r)
{
   for (unsigned i = 0; i < r->ctx.num_rt; i++) {
      struct g4_rt_buffer *rt = &r->ctx.rt[i];
      const size_t n = (size_t)rt->width * rt->height;
      memset(rt->texel, 0, n * 16);
      memset(rt->covered, 0, n);
      memset(rt->poison, 0, n);
   }
}

static enum g4_status
run_fs(struct replay *r, unsigned width, const struct g4_setup_params *sp)
{
   r->current_width = width;
   r->have_prev_stack = false;
   clear_rts(r);
   const struct g4c_rast *rs = r->rast;
   const struct g4_rt_buffer *rt0 = &r->ctx.rt[0];
   struct g4_raster_params rp = {
      .clip_x0 = 0, .clip_y0 = 0,
      .clip_x1 = (int32_t)rt0->width, .clip_y1 = (int32_t)rt0->height,
   };
   if (rs->scissor[2] > 0 && rs->scissor[3] > 0) {
      rp.clip_x0 = MAX2(rp.clip_x0, rs->scissor[0]);
      rp.clip_y0 = MAX2(rp.clip_y0, rs->scissor[1]);
      rp.clip_x1 = MIN2(rp.clip_x1, rs->scissor[0] + rs->scissor[2]);
      rp.clip_y1 = MIN2(rp.clip_y1, rs->scissor[1] + rs->scissor[3]);
   }
   rp.clip_x1 = MIN2(rp.clip_x1, (int32_t)rs->draw_rect[2] + 1);
   rp.clip_y1 = MIN2(rp.clip_y1, (int32_t)rs->draw_rect[3] + 1);

   struct g4_subspan *ss = NULL;
   unsigned cap = 0;
   int index = 0;
   enum g4_status st = G4_OK;
   struct g4_setup *su = malloc(sizeof(*su));
   if (su == NULL)
      return G4_ERR_NOMEM;
   const unsigned per_thread = width / 4;
   /* Per width the same triangles: count them once (the last width). */
   r->stats.triangles = r->stats.culled = 0;

   for (unsigned tri = 0; tri < r->num_tri && st == G4_OK; tri++) {
      const struct g4_svertex *v[3] = {
         &r->sv[r->tri[3 * tri]], &r->sv[r->tri[3 * tri + 1]], &r->sv[r->tri[3 * tri + 2]],
      };
      const double a = signed_area(v);
      const bool ccw_front = rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
      const bool front = ccw_front ? a > 0 : a < 0;
      if (a == 0 ||
          (front && (rs->cull_mode & VK_CULL_MODE_FRONT_BIT)) ||
          (!front && (rs->cull_mode & VK_CULL_MODE_BACK_BIT))) {
         r->stats.culled++;
         continue;
      }
      r->stats.triangles++;
      st = g4_setup_triangle(r->env, sp, v, r->tri_provoking[tri], !front, su);
      if (st != G4_OK)
         break;
      unsigned count = 0;
      if (!g4_rasterize_triangle(&rp, v, &ss, &count, &cap)) {
         st = G4_ERR_NOMEM;
         break;
      }
      if (width == 8) {
         /* SIMD8: the subspans of one aligned 4x2 block share a thread,
          * the left one in channels 0-3 and the right one in 4-7; a
          * block with one lit subspan leaves the other slot empty
          * (measured: hand kernels hw-k-loop7/8 and hw-k-iff12..16 on
          * the X200s write the channel index; driver/STATUS.md "g4sim").
          */
         for (unsigned i = 0; i < count && st == G4_OK;) {
            struct g4_subspan pair[2];
            const unsigned slot = (unsigned)(ss[i].x >> 1) & 1;
            pair[slot] = ss[i];
            pair[slot ^ 1] = ss[i];
            pair[slot ^ 1].x = slot ? ss[i].x - 2 : ss[i].x + 2;
            pair[slot ^ 1].covered = 0;
            unsigned used = 1;
            if (slot == 0 && i + 1 < count && ss[i + 1].y == ss[i].y &&
                ss[i + 1].x == ss[i].x + 2) {
               pair[1] = ss[i + 1];
               used = 2;
            }
            st = run_fs_thread(r, width, su, pair, 2, index++);
            i += used;
         }
         continue;
      }
      /* SIMD16: four subspans in scan order (not measured). */
      for (unsigned i = 0; i < count && st == G4_OK; i += per_thread) {
         const unsigned n = MIN2(per_thread, count - i);
         st = run_fs_thread(r, width, su, ss + i, n, index++);
      }
   }
   free(ss);
   free(su);
   return st;
}

/* ---- differentials -------------------------------------------------------- */

struct rt_snapshot {
   uint32_t *texel;
   uint8_t *covered;
};

static bool
snapshot_rt0(const struct replay *r, struct rt_snapshot *s)
{
   const struct g4_rt_buffer *rt = &r->ctx.rt[0];
   const size_t n = (size_t)rt->width * rt->height;
   s->texel = malloc(n * 16);
   s->covered = malloc(n);
   if (s->texel == NULL || s->covered == NULL)
      return false;
   memcpy(s->texel, rt->texel, n * 16);
   memcpy(s->covered, rt->covered, n);
   return true;
}

static void
free_snapshot(struct rt_snapshot *s)
{
   free(s->texel);
   free(s->covered);
   s->texel = NULL;
   s->covered = NULL;
}

/* Reports `id` at the first pixel where the snapshot and the current RT 0
 * differ (written components only).  Returns true if the run must stop.
 */
static bool
compare_rt0(struct replay *r, const struct rt_snapshot *s, enum g4_check id,
            const char *what)
{
   const struct g4_rt_buffer *rt = &r->ctx.rt[0];
   unsigned diff = 0, first_x = 0, first_y = 0, first_c = 0;
   uint32_t a = 0, b = 0;
   for (unsigned y = 0; y < rt->height; y++) {
      for (unsigned x = 0; x < rt->width; x++) {
         const size_t p = (size_t)y * rt->width + x;
         bool d = s->covered[p] != rt->covered[p];
         unsigned dc = 0;
         for (unsigned c = 0; c < 4 && !d; c++) {
            if (s->texel[4 * p + c] != rt->texel[4 * p + c]) {
               d = true;
               dc = c;
            }
         }
         if (d && diff++ == 0) {
            first_x = x;
            first_y = y;
            first_c = dc;
            a = s->texel[4 * p + dc];
            b = rt->texel[4 * p + dc];
         }
      }
   }
   if (diff == 0)
      return false;
   return g4_report(r->env, id, NULL, NULL, UINT32_MAX, -1,
                    "%s: %u pixel(s) differ, first at %u,%u component %u: 0x%08x against 0x%08x",
                    what, diff, first_x, first_y, first_c, a, b);
}

/* ---- the whole replay ------------------------------------------------------ */

static enum g4_status
replay_once(struct replay *r, unsigned widths, bool record)
{
   struct g4_env *env = r->env;
   const struct g4c_file *f = r->f;
   const struct g4c_vert *vert = f->vert;
   enum g4_status st = G4_OK;
   memset(&r->stats, 0, sizeof(r->stats));

   /* Step 2: vertex fetch. */
   const unsigned per_inst = vert->vertex_count;
   const unsigned insts = vert->instance_count ? vert->instance_count : 1;
   const uint64_t total = (uint64_t)per_inst * insts;
   if (total > 1u << 20) {
      unsupported_msg("%llu vertices", (unsigned long long)total);
      return G4_ERR_UNIMPLEMENTED;
   }
   r->num_vertices = (unsigned)total;
   struct vertex_in *in = calloc(total ? total : 1, sizeof(*in));
   uint32_t *restart = calloc(total ? total : 1, sizeof(*restart));
   free(r->ctx.vue);
   r->ctx.vue = calloc(total ? total : 1, sizeof(*r->ctx.vue));
   r->ctx.num_vue = (unsigned)total;
   free(r->sv);
   r->sv = calloc(total ? total : 1, sizeof(*r->sv));
   if (in == NULL || restart == NULL || r->ctx.vue == NULL || r->sv == NULL) {
      free(in);
      free(restart);
      return G4_ERR_NOMEM;
   }
   for (unsigned inst = 0; inst < insts && st == G4_OK; inst++) {
      for (unsigned i = 0; i < per_inst; i++) {
         uint32_t vertex_index, vid;
         if (vert->index_size) {
            uint32_t idx;
            if (!read_index(f, i, &idx)) {
               unsupported_msg("index %u outside the captured index data", i);
               st = G4_ERR_UNIMPLEMENTED;
               break;
            }
            if (vert->primitive_restart && idx == vert->restart_index) {
               restart[inst * per_inst + i] = 1;
               continue;
            }
            vertex_index = (uint32_t)((int64_t)idx + vert->base_vertex);
            vid = idx;
         } else {
            vertex_index = vert->start_vertex + i;
            vid = vertex_index;
         }
         if (!fetch_vertex(r, vertex_index, vid, inst, &in[inst * per_inst + i]))
            st = G4_ERR_UNIMPLEMENTED;
      }
   }

   /* Step 3: VS. */
   if (st == G4_OK)
      st = run_vs(r, in, r->num_vertices);
   free(in);

   /* Step 4. */
   free(r->tri);
   free(r->tri_back);
   free(r->tri_provoking);
   r->tri = NULL;
   r->tri_back = r->tri_provoking = NULL;
   r->num_tri = 0;
   if (st == G4_OK && !build_vertices(r))
      st = G4_ERR_UNIMPLEMENTED;
   if (st == G4_OK && !assemble(r, restart))
      st = G4_ERR_NOMEM;
   free(restart);
   if (st != G4_OK)
      return st;

   /* Step 5/6. */
   const int8_t *s2v = vue_slot_to_varying(f, r->kvs);
   struct g4_setup_params sp = {
      .fs_kern = r->kfs,
      .file = f,
      .sf_interp_mode = r->sf_key->interp_mode,
      .sf_contains_flat = r->sf_key->contains_flat_varying,
      .vue_num_slots = r->kvs->vue_num_slots,
      .slot_to_varying = s2v,
      .slot_to_varying_count = r->kvs->vue_slot_to_varying_count,
      .wm_setup_regs = r->ufs->urb_read_length,
   };
   if (record && g4_setup_check_inputs(env, &sp))
      return G4_ERR_CHECK;

   struct rt_snapshot simd8 = { 0 };
   bool have8 = false;
   for (unsigned w = 0; w < 2 && st == G4_OK; w++) {
      if (!(widths & (1u << w)))
         continue;
      const unsigned width = w ? 16 : 8;
      st = run_fs(r, width, &sp);
      if (st != G4_OK)
         break;
      if (width == 8 && (widths & 2)) {
         if (!snapshot_rt0(r, &simd8)) {
            st = G4_ERR_NOMEM;
            break;
         }
         have8 = true;
      }
      if (width == 16 && have8 && record &&
          compare_rt0(r, &simd8, G4_CHECK_SIMD_MISMATCH, "SIMD8 and SIMD16 images"))
         st = G4_ERR_CHECK;
   }
   free_snapshot(&simd8);
   return st;
}

static bool
setup_targets(struct replay *r)
{
   const struct g4c_rast *rs = r->rast;
   r->ctx.num_rt = rs->num_rt;
   for (unsigned i = 0; i < rs->num_rt; i++) {
      struct g4_rt_buffer *rt = &r->ctx.rt[i];
      rt->width = rs->rt[i].width;
      rt->height = rs->rt[i].height;
      rt->vk_format = rs->rt[i].vk_format;
      rt->write_mask = rs->rt[i].write_mask;
      if (rt->width == 0 || rt->height == 0 || rt->width > 8192 || rt->height > 8192) {
         unsupported_msg("colour attachment %u of %ux%u", i, rt->width, rt->height);
         return false;
      }
      const size_t n = (size_t)rt->width * rt->height;
      rt->texel = calloc(n, 16);
      rt->covered = calloc(n, 1);
      rt->poison = calloc(n, 1);
      if (rt->texel == NULL || rt->covered == NULL || rt->poison == NULL)
         return false;
   }
   return true;
}

static void
free_replay(struct replay *r)
{
   for (unsigned i = 0; i < G4C_MAX_RT; i++) {
      free(r->ctx.rt[i].texel);
      free(r->ctx.rt[i].covered);
      free(r->ctx.rt[i].poison);
   }
   free(r->ctx.vue);
   free(r->ctx.scratch);
   free(r->ctx.scratch_def);
   free(r->sv);
   free(r->tri);
   free(r->tri_back);
   free(r->tri_provoking);
   free(r->thread);
   if (r->vs_decoded)
      g4_kernel_finish(&r->vs_kernel);
   if (r->fs_decoded)
      g4_kernel_finish(&r->fs_kernel);
}

/* Runs with the given quirks/seed and the sink muted; compares RT 0 with
 * the reference snapshot.
 */
static enum g4_status
differential_run(struct replay *r, unsigned widths, const struct rt_snapshot *ref,
                 enum g4_check id, const char *what)
{
   struct g4_env *env = r->env;
   unsigned saved_count[G4_CHECK_COUNT], saved_allowed[G4_CHECK_COUNT];
   memcpy(saved_count, env->count, sizeof(saved_count));
   memcpy(saved_allowed, env->allowed, sizeof(saved_allowed));
   const struct first_error fe = r->first_error;
   r->quiet = true;
   /* Only the last enabled width is compared against the reference. */
   const unsigned last = (widths & 2) ? 2 : 1;
   const enum g4_status st = replay_once(r, last, false);
   r->quiet = false;
   memcpy(env->count, saved_count, sizeof(saved_count));
   memcpy(env->allowed, saved_allowed, sizeof(saved_allowed));
   r->first_error = fe;
   if (st != G4_OK)
      return G4_OK; /* the base run decides about failures */
   if (compare_rt0(r, ref, id, what))
      return G4_ERR_CHECK;
   return G4_OK;
}

enum g4_status
g4_replay(const struct g4c_file *f, struct g4_env *env,
          const struct g4_replay_options *opt)
{
   struct replay *r = calloc(1, sizeof(*r));
   if (r == NULL)
      return G4_ERR_NOMEM;
   static struct intel_device_info devinfo;
   static struct elk_isa_info isa;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      free(r);
      return G4_ERR_INVALID;
   }
   r->f = f;
   r->env = env;
   r->opt = opt;
   r->devinfo = &devinfo;
   r->isa = &isa;
   r->kvs = f->kern[G4_STAGE_VS];
   r->kfs = f->kern[G4_STAGE_FS];
   r->ksf = f->kern[G4_STAGE_SF];
   r->uvs = unit_of(f, G4_STAGE_VS);
   r->ufs = unit_of(f, G4_STAGE_FS);
   r->usf = unit_of(f, G4_STAGE_SF);
   r->uclip = unit_of(f, G4_STAGE_CLIP);
   r->rast = f->rast;
   r->ctx.env = env;
   r->trace_thread = -1;

   enum g4_status st = G4_OK;
   void *saved_user = env->user;
   void (*saved_report)(struct g4_env *, const struct g4_report_event *) = env->report;

   if (!check_supported(r)) {
      st = G4_ERR_UNIMPLEMENTED;
      goto out;
   }
   if (r->f->curb != NULL) {
      r->curbe = g4c_range(f, f->curb, f->curb->data_offset, f->curb->data_size);
      if (r->curbe == NULL && f->curb->data_size) {
         st = G4_ERR_INVALID;
         goto out;
      }
   }
   if (r->kfs->curb_read_length &&
       (r->curbe == NULL ||
        r->ufs->curbe_read_offset + r->kfs->curb_read_length > f->curb->total_regs)) {
      unsupported_msg("FS CURBE read beyond the captured constant buffer");
      st = G4_ERR_UNIMPLEMENTED;
      goto out;
   }
   fs_payload_layout(r);
   r->hw_topology = f->vert->hw_topology;

   unsigned widths = opt->widths ? opt->widths : 3;
   unsigned have = 0;
   if (r->kfs->flags & G4C_KERN_DISPATCH_8)
      have |= 1;
   if (r->kfs->flags & G4C_KERN_DISPATCH_16)
      have |= 2;
   if ((widths & have) == 0) {
      fprintf(stderr, "g4sim replay: the FS has no SIMD%s program; replaying SIMD%s\n",
              widths == 1 ? "8" : "16", have == 1 ? "8" : "16");
      widths = have;
   }
   widths &= have;
   if (widths == 0) {
      unsupported_msg("the FS kernel has neither a SIMD8 nor a SIMD16 program");
      st = G4_ERR_UNIMPLEMENTED;
      goto out;
   }

   if (!setup_targets(r)) {
      st = G4_ERR_NOMEM;
      goto out;
   }
   r->thread = malloc(sizeof(*r->thread));
   if (r->thread == NULL) {
      st = G4_ERR_NOMEM;
      goto out;
   }
   st = g4c_decode_kernel(f, G4_STAGE_VS, &devinfo, &isa, &r->vs_kernel);
   if (st != G4_OK)
      goto out;
   r->vs_decoded = true;
   st = g4c_decode_kernel(f, G4_STAGE_FS, &devinfo, &isa, &r->fs_kernel);
   if (st != G4_OK)
      goto out;
   r->fs_decoded = true;

   {
      const uint32_t scratch = MAX2(r->kfs->total_scratch, r->ufs->scratch_per_thread);
      const uint32_t vs_scratch = MAX2(r->kvs->total_scratch, r->uvs->scratch_per_thread);
      r->ctx.scratch_size = MAX2(scratch, vs_scratch);
      if (r->ctx.scratch_size) {
         r->ctx.scratch = calloc(r->ctx.scratch_size, 1);
         r->ctx.scratch_def = calloc(r->ctx.scratch_size, 1);
         if (r->ctx.scratch == NULL || r->ctx.scratch_def == NULL) {
            st = G4_ERR_NOMEM;
            goto out;
         }
      }
   }

   env->user = &r->ctx;
   sink_replay = r;
   r->user_report = saved_report;
   env->report = replay_sink;

   const uint64_t seed = env->seed;
   env->seed = 0;
   st = replay_once(r, widths, true);
   const struct replay_stats base_stats = r->stats;
   if (st == G4_OK && opt->out_path != NULL &&
       write_rt0(r, opt->out_path) != 0) {
      fprintf(stderr, "g4sim replay: cannot write %s\n", opt->out_path);
      st = G4_ERR_IO;
   }

   /* Differentials on the image of the last enabled width. */
   if (st == G4_OK && (opt->noise || opt->quirk_differential)) {
      struct rt_snapshot ref = { 0 };
      if (!snapshot_rt0(r, &ref)) {
         st = G4_ERR_NOMEM;
      } else {
         if (opt->noise) {
            env->seed = seed ? seed : 1;
            if (differential_run(r, widths, &ref, G4_CHECK_NOISE_MISMATCH,
                                 "runs with and without payload noise") != G4_OK)
               st = G4_ERR_CHECK;
            env->seed = 0;
         }
         if (st == G4_OK && opt->quirk_differential) {
            const struct g4_quirks saved = env->quirks;
            for (unsigned q = 0; q < G4_QUIRK_COUNT; q++) {
               if (g4_quirk_info((enum g4_quirk)q)->evidence == G4_EV_PRM_CONFLICT)
                  g4_quirk_set(&env->quirks, (enum g4_quirk)q,
                               !g4_quirk_get(&env->quirks, (enum g4_quirk)q));
            }
            if (differential_run(r, widths, &ref, G4_CHECK_QUIRK_MISMATCH,
                                 "runs with the PRM_CONFLICT quirks flipped") != G4_OK)
               st = G4_ERR_CHECK;
            env->quirks = saved;
         }
         free_snapshot(&ref);
      }
   }

   /* Trace of the first failing thread. */
   if (opt->trace != NULL && r->first_error.set) {
      unsigned saved_count[G4_CHECK_COUNT], saved_allowed[G4_CHECK_COUNT];
      memcpy(saved_count, env->count, sizeof(saved_count));
      memcpy(saved_allowed, env->allowed, sizeof(saved_allowed));
      r->trace = opt->trace;
      r->trace_stage = r->first_error.stage;
      r->trace_thread = r->first_error.thread;
      r->trace_width = r->first_error.width;
      r->quiet = true;
      replay_once(r, r->first_error.stage == G4_STAGE_FS ? (r->trace_width == 16 ? 2 : 1)
                                                         : (widths & 1 ? 1 : 2), false);
      r->quiet = false;
      r->trace = NULL;
      memcpy(env->count, saved_count, sizeof(saved_count));
      memcpy(env->allowed, saved_allowed, sizeof(saved_allowed));
   }
   env->seed = seed;

   printf("g4sim replay: %u vertices, %u VS threads, %u triangles (%u culled), "
          "FS threads SIMD8 %u, SIMD16 %u\n",
          r->num_vertices, base_stats.vs_threads, base_stats.triangles, base_stats.culled,
          base_stats.fs_threads[0], base_stats.fs_threads[1]);

out:
   env->user = saved_user;
   env->report = saved_report;
   env->trace = NULL;
   sink_replay = NULL;
   free_replay(r);
   free(r);
   return st;
}

/* ========================================================================
 * g4sim replay
 * ======================================================================== */

static int
replay_usage(void)
{
   fprintf(stderr,
           "usage: g4sim replay file.g4c [--out img.g4i] [--width 8|16|both]\n"
           "                    [--quirk SPEC] [--allow SPEC]... [--trace FILE]\n"
           "                    [--no-noise] [--quirk-diff] [--seed N]\n");
   return 2;
}

int
g4sim_cmd_replay(int argc, char **argv)
{
   const char *path = NULL, *out = NULL, *trace_path = NULL;
   struct g4_replay_options opt = { .widths = 3, .noise = true };
   struct g4_env env;
   g4_env_init(&env);
   char err[512] = "";
   if (g4_quirks_from_env(&env.quirks, err, sizeof(err)) != G4_OK) {
      fprintf(stderr, "g4sim replay: G4SIM_QUIRKS: %s\n", err);
      return 2;
   }
   env.report = g4_report_to_stderr;
   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      const bool has_val = i + 1 < argc;
      if (strcmp(a, "--out") == 0 && has_val) {
         out = argv[++i];
      } else if (strcmp(a, "--width") == 0 && has_val) {
         const char *w = argv[++i];
         opt.widths = strcmp(w, "8") == 0 ? 1 : strcmp(w, "16") == 0 ? 2
                    : strcmp(w, "both") == 0 ? 3 : 0;
         if (opt.widths == 0)
            return replay_usage();
      } else if (strcmp(a, "--quirk") == 0 && has_val) {
         if (g4_quirks_parse(&env.quirks, argv[++i], err, sizeof(err)) != G4_OK) {
            fprintf(stderr, "g4sim replay: --quirk: %s\n", err);
            return 2;
         }
      } else if (strcmp(a, "--allow") == 0 && has_val) {
         if (g4_allow_parse(&env, argv[++i]) != G4_OK) {
            fprintf(stderr, "g4sim replay: bad --allow '%s'\n", argv[i]);
            return 2;
         }
      } else if (strcmp(a, "--trace") == 0 && has_val) {
         trace_path = argv[++i];
      } else if (strcmp(a, "--seed") == 0 && has_val) {
         env.seed = strtoull(argv[++i], NULL, 0);
      } else if (strcmp(a, "--step-limit") == 0 && has_val) {
         env.step_limit = strtoull(argv[++i], NULL, 0);
         if (env.step_limit == 0)
            return replay_usage();
      } else if (strcmp(a, "--no-noise") == 0) {
         opt.noise = false;
      } else if (strcmp(a, "--quirk-diff") == 0) {
         opt.quirk_differential = true;
      } else if (a[0] == '-' || path != NULL) {
         return replay_usage();
      } else {
         path = a;
      }
   }
   if (path == NULL)
      return replay_usage();

   struct g4c_file f;
   enum g4_status s = g4c_open(&f, path, err, sizeof(err));
   if (s != G4_OK) {
      fprintf(stderr, "g4sim replay: %s: %s %s\n", path, g4_status_name(s), err);
      return 2;
   }
   FILE *trace = NULL;
   if (trace_path != NULL) {
      trace = strcmp(trace_path, "-") == 0 ? stdout : fopen(trace_path, "w");
      if (trace == NULL) {
         fprintf(stderr, "g4sim replay: %s: %s\n", trace_path, strerror(errno));
         g4c_close(&f);
         return 2;
      }
   }
   opt.out_path = out;
   opt.trace = trace;
   s = g4_replay(&f, &env, &opt);
   if (trace != NULL && trace != stdout)
      fclose(trace);
   g4c_close(&f);

   unsigned errors = 0, warnings = 0;
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++) {
      if (g4_check_info((enum g4_check)i)->severity == G4_SEV_WARN)
         warnings += env.count[i];
      else
         errors += env.count[i];
   }
   switch (s) {
   case G4_OK:
   case G4_ERR_CHECK:
   case G4_ERR_HANG:
   case G4_ERR_NO_EOT:
      printf("g4sim replay: %u error(s), %u warning(s)\n", errors, warnings);
      return errors ? 1 : (s == G4_OK ? 0 : 1);
   case G4_ERR_UNIMPLEMENTED:
      fprintf(stderr, "g4sim replay: unsupported (outside the tier-1 model, see above)\n");
      return 3;
   case G4_ERR_STUB:
      fprintf(stderr, "g4sim replay: a function is a stub\n");
      return 3;
   default:
      fprintf(stderr, "g4sim replay: %s\n", g4_status_name(s));
      return 2;
   }
}

/* ========================================================================
 * g4sim cmp
 * ======================================================================== */

enum tol_kind { TOL_EXACT, TOL_UNORM, TOL_ABS, TOL_REL, TOL_ULP };

static bool
parse_number(const char *s, double *out)
{
   char *end;
   if (strncmp(s, "2^", 2) == 0) {
      const long e = strtol(s + 2, &end, 10);
      if (*end != '\0')
         return false;
      *out = ldexp(1.0, (int)e);
      return true;
   }
   *out = strtod(s, &end);
   return end != s && *end == '\0';
}

static bool
parse_tol(const char *spec, enum tol_kind *k, double *x)
{
   char kind[16];
   char num[64] = "";
   if (sscanf(spec, "%15s %63s", kind, num) < 1)
      return false;
   *x = 0;
   if (strcmp(kind, "exact") == 0) {
      *k = TOL_EXACT;
      return true;
   }
   if (strcmp(kind, "unorm") == 0) *k = TOL_UNORM;
   else if (strcmp(kind, "abs") == 0) *k = TOL_ABS;
   else if (strcmp(kind, "rel") == 0) *k = TOL_REL;
   else if (strcmp(kind, "ulp") == 0) *k = TOL_ULP;
   else return false;
   return parse_number(num, x);
}

static bool
value_ok(const struct fmt *f, double got, double want, enum tol_kind k, double x)
{
   if (isnan(want) || isnan(got))
      return isnan(want) && isnan(got);
   switch (k) {
   case TOL_EXACT:
      return got == want && signbit(got) == signbit(want);
   case TOL_ABS:
      return fabs(got - want) <= x;
   case TOL_REL:
      return got == want || fabs(got - want) <= x * fmax(fabs(got), fabs(want));
   case TOL_UNORM: {
      const double m = (double)((1u << (f->kind == K_SNORM ? f->bits - 1 : f->bits)) - 1);
      return fabs(got - want) * m <= x + 1e-6;
   }
   case TOL_ULP: {
      const int64_t a = (int32_t)g4_fbits((float)got), b = (int32_t)g4_fbits((float)want);
      return llabs(a - b) <= (int64_t)x;
   }
   }
   return false;
}

int
g4sim_cmd_cmp(int argc, char **argv)
{
   const char *pa = NULL, *pb = NULL, *tol = NULL;
   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--tol") == 0 && i + 1 < argc)
         tol = argv[++i];
      else if (argv[i][0] == '-' && argv[i][1] != '\0')
         goto usage;
      else if (pa == NULL)
         pa = argv[i];
      else if (pb == NULL)
         pb = argv[i];
      else
         goto usage;
   }
   if (pa == NULL || pb == NULL)
      goto usage;

   char err[600];
   struct image a, b;
   if (read_g4i(pa, &a, err, sizeof(err)) != 0) {
      fprintf(stderr, "g4sim cmp: %s\n", err);
      return 2;
   }
   if (read_g4i(pb, &b, err, sizeof(err)) != 0) {
      fprintf(stderr, "g4sim cmp: %s\n", err);
      free(a.data);
      return 2;
   }
   int rc = 0;
   if (a.h.width != b.h.width || a.h.height != b.h.height || a.h.vk_format != b.h.vk_format) {
      printf("g4sim cmp: images differ in size or format: %ux%u format %u against %ux%u format %u\n",
             a.h.width, a.h.height, a.h.vk_format, b.h.width, b.h.height, b.h.vk_format);
      rc = 1;
      goto done;
   }
   enum tol_kind tk;
   double tx;
   /* "fbits <tol>": the components of an integer image hold float bit
    * patterns (the hardware probes of tests/hw write floatBitsToUint());
    * compared as floats with <tol>, NaN bit-exact.
    */
   bool fbits = false;
   if (tol != NULL && strncmp(tol, "fbits ", 6) == 0) {
      fbits = true;
      tol += 6;
   }
   {
      const bool is_int = a.f->kind == K_U32 || a.f->kind == K_S32 ||
                          a.f->kind == K_UINT || a.f->kind == K_SINT;
      const char *def = is_int ? "exact"
                      : (a.f->kind == K_UNORM || a.f->kind == K_SNORM) ? "unorm 1"
                      : "rel 2^-18";
      if (!parse_tol(tol ? tol : def, &tk, &tx)) {
         fprintf(stderr, "g4sim cmp: bad tolerance '%s'\n", tol);
         rc = 2;
         goto done;
      }
   }
   {
      const unsigned w = a.h.width, h = a.h.height;
      unsigned bad = 0, compared = 0, parity[2][2] = { { 0, 0 }, { 0, 0 } };
      unsigned subspan_pos[4] = { 0, 0, 0, 0 };
      int fx = -1, fy = -1, fc = -1;
      double fa = 0, fb = 0;
      unsigned cov_a_only = 0, cov_b_only = 0;
      for (unsigned y = 0; y < h; y++) {
         for (unsigned x = 0; x < w; x++) {
            const size_t p = (size_t)y * w + x;
            if (a.cov && b.cov) {
               if (a.cov[p] && !b.cov[p]) cov_a_only++;
               if (!a.cov[p] && b.cov[p]) cov_b_only++;
            }
            compared++;
            const uint8_t *ta = a.data + p * a.h.texel_size;
            const uint8_t *tb = b.data + p * b.h.texel_size;
            bool pix_bad = false;
            for (unsigned c = 0; c < a.f->comps; c++) {
               double fva, fvb;
               int64_t iva, ivb;
               bool ia, ib;
               decode_component(a.f, ta, c, &fva, &iva, &ia);
               decode_component(b.f, tb, c, &fvb, &ivb, &ib);
               bool ok;
            if (ia && fbits) {
               const uint32_t ba = (uint32_t)iva, bb = (uint32_t)ivb;
               float xa, xb;
               memcpy(&xa, &ba, 4);
               memcpy(&xb, &bb, 4);
               ok = (isnan(xa) || isnan(xb)) ? ba == bb
                                             : value_ok(a.f, xb, xa, tk, tx);
            } else {
               ok = ia ? iva == ivb : value_ok(a.f, fvb, fva, tk, tx);
            }
               if (!ok) {
                  if (!pix_bad && bad == 0) {
                     fx = (int)x;
                     fy = (int)y;
                     fc = (int)c;
                     fa = ia ? (double)iva : fva;
                     fb = ia ? (double)ivb : fvb;
                  }
                  pix_bad = true;
               }
            }
            if (pix_bad) {
               bad++;
               parity[x & 1][y & 1]++;
               subspan_pos[(x & 1) | ((y & 1) << 1)]++;
            }
         }
      }
      if (bad == 0) {
         printf("g4sim cmp: %u pixels match (%s)\n", compared, tol ? tol : "default tolerance");
      } else {
         printf("g4sim cmp: %u of %u pixels differ (%s); first at %d,%d component %d: "
                "%s %.9g, %s %.9g\n",
                bad, compared, tol ? tol : "default tolerance", fx, fy, fc, pa, fa, pb, fb);
         printf("g4sim cmp: by position in the 2x2 subspan: UL %u, UR %u, LL %u, LR %u "
                "(odd x %u, even x %u)\n",
                subspan_pos[0], subspan_pos[1], subspan_pos[2], subspan_pos[3],
                parity[1][0] + parity[1][1], parity[0][0] + parity[0][1]);
         rc = 1;
      }
      if (cov_a_only || cov_b_only)
         printf("g4sim cmp: coverage differs: %u pixel(s) only in %s, %u only in %s\n",
                cov_a_only, pa, cov_b_only, pb);
   }
done:
   free(a.data);
   free(b.data);
   return rc;

usage:
   fprintf(stderr, "usage: g4sim cmp a.g4i b.g4i [--tol [fbits ]exact|unorm N|abs X|rel X|ulp N]\n");
   return 2;
}
