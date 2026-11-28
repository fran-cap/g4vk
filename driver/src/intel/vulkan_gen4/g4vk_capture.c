/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * G4VK_DEBUG=capture: one .g4c draw capture per executed draw for the
 * g4sim simulator (format: sim/g4sim_capture_format.h, design
 * docs/design/eu-simulator.md section 6.2).  Compiled per generation
 * (-DGFX_VERx10=45) because it reads the draw path's own structures
 * (genX_draw.h).
 *
 * Two steps:
 *
 *  - At record time (genX(capture_draw), called at the end of emit_draw
 *    when the bit is set) everything that is fixed once the draw is
 *    recorded is serialised: the four kernels as uploaded with their keys
 *    and the prog_data fields the payload builders need (KERN), the
 *    unit-state fields that shape the thread payloads, computed from the
 *    same inputs as the emit_*_unit functions use (UNIT), the CURBE
 *    contents as committed (CURB), the rasterisation and render-target
 *    description (RAST) and G4VK_CAPTURE_NOTE (NOTE).  The vertex elements
 *    are decoded from the packed 3DSTATE_VERTEX_ELEMENTS the draw left in
 *    the batch.  The kernel bytes are read through the kernel BO's
 *    write-combined map: written once by the CPU, never by the GPU.
 *
 *  - The vertex and index data are read at submit time, by a CPU job
 *    (g4vk_cmd_buffer_add_cpu_job) recorded right after the draw: the
 *    command buffer is split there, and the job runs once the segment
 *    holding the draw has executed (g4vk_queue.c waits for it, the same
 *    wait the indirect-draw parameter reads rely on), so buffers written
 *    by the GPU or by the host before the submission are read as the draw
 *    saw them.  Vertex buffers are not written by any graphics stage (no
 *    transform feedback, storage buffers are read-only in VS/FS), so the
 *    contents after the draw are the contents it read.  Indirect draws read
 *    their parameters there as well and write one file per command.  The
 *    job writes the file; a command buffer submitted N times writes N
 *    captures of the draw.
 *
 * Only the bytes the draw can reach are read, inside the bound range of
 * each buffer and inside its BO: vertices [first, first + count) or the
 * index range the index data selects (plus the base vertex), instances
 * [first instance, first instance + count), each up to the largest
 * attribute end of the binding.  Reads go through the WC maps (slow; this
 * is a debug path).
 *
 * Selection (environment, read once): G4VK_CAPTURE_FILTER app (default),
 * internal or all; G4VK_CAPTURE_RANGE "a-b", "a-" or "a" (draw numbers,
 * counted per process over the executed draws the filter selects, from
 * 0); G4VK_CAPTURE_MAX files at most; G4VK_CAPTURE_DIR the directory
 * (default "."); G4VK_CAPTURE_MAX_BYTES the cap on vertex and index data
 * per draw (default 16 MiB, TRUNCATED above it); G4VK_CAPTURE_NOTE free
 * text.  The file is draw-<pid>-<n>.g4c with n the draw number.  Nothing
 * identifying the machine or the user goes into the file: no paths, host
 * names or times; the HEAD chunk holds the driver's build id and version.
 *
 * Not captured (yet): binding tables, surfaces and samplers (SURF, SAMP:
 * tier 2, P7), draws the driver refuses (the command buffer is then never
 * submitted), and the second program of a dual-kernel WM setup (Gen4 uses
 * one KSP).  Writing a capture never fails the submission: a failure is
 * logged once and the draw is skipped.
 */

#include "genX_draw.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/build_id.h"
#include "util/u_atomic.h"
#include "util/u_call_once.h"
#include "util/u_dynarray.h"

#include "sim/g4sim_capture_format.h"

/* ------------------------------------------------------------------------
 * Environment
 * ------------------------------------------------------------------------ */

enum capture_filter { FILTER_APP, FILTER_INTERNAL, FILTER_ALL };

static struct {
   enum capture_filter filter;
   uint64_t range_first, range_last;   /* inclusive */
   uint64_t max_files;
   uint64_t max_bytes;
   char dir[512];
   char note[1024];
   uint32_t note_size;
   bool shim;
} capture_env;

/* Draw numbers handed out and files written, process-wide. */
static uint32_t capture_draws;
static uint32_t capture_files;
static bool capture_failed_logged;

static void
capture_env_init(void)
{
   const char *f = getenv("G4VK_CAPTURE_FILTER");
   capture_env.filter = f == NULL ? FILTER_APP :
                        strcmp(f, "internal") == 0 ? FILTER_INTERNAL :
                        strcmp(f, "all") == 0 ? FILTER_ALL : FILTER_APP;

   capture_env.range_first = 0;
   capture_env.range_last = UINT64_MAX;
   const char *r = getenv("G4VK_CAPTURE_RANGE");
   if (r != NULL && *r != '\0') {
      char *end;
      capture_env.range_first = strtoull(r, &end, 0);
      if (*end == '-')
         capture_env.range_last = end[1] ? strtoull(end + 1, NULL, 0) :
                                           UINT64_MAX;
      else
         capture_env.range_last = capture_env.range_first;
   }

   const char *m = getenv("G4VK_CAPTURE_MAX");
   capture_env.max_files = m != NULL && *m ? strtoull(m, NULL, 0) : UINT64_MAX;
   const char *b = getenv("G4VK_CAPTURE_MAX_BYTES");
   capture_env.max_bytes = b != NULL && *b ? strtoull(b, NULL, 0) :
                                             16ull << 20;

   const char *d = getenv("G4VK_CAPTURE_DIR");
   snprintf(capture_env.dir, sizeof(capture_env.dir), "%s",
            d != NULL && *d ? d : ".");
   const char *n = getenv("G4VK_CAPTURE_NOTE");
   if (n != NULL) {
      snprintf(capture_env.note, sizeof(capture_env.note), "%s", n);
      capture_env.note_size = strlen(capture_env.note);
   }
   /* The no-op DRM shim is selected through these (intel_noop_drm_shim.c);
    * a heuristic, recorded as G4C_DRAW_SHIM only.
    */
   capture_env.shim = getenv("INTEL_STUB_GPU_PLATFORM") != NULL ||
                      getenv("INTEL_STUB_GPU_DEVICE_ID") != NULL ||
                      getenv("INTEL_STUB_GPU_JSON") != NULL;
}

static void
capture_env_get(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, capture_env_init);
}

static void
capture_fail(const char *what)
{
   if (!p_atomic_xchg(&capture_failed_logged, true))
      mesa_loge("g4vk: capture: %s (further failures not logged)", what);
}

/* ------------------------------------------------------------------------
 * Chunk building.  A struct cbuf collects one chunk payload: the fixed
 * structure is reserved at offset 0 and copied in last, variable data is
 * appended after it at 4-byte aligned offsets.
 * ------------------------------------------------------------------------ */

struct cbuf {
   struct util_dynarray d;
   bool oom;
};

/* Appends @size bytes to @d; false when out of memory. */
static bool
dyn_append(struct util_dynarray *d, const void *data, size_t size)
{
   if (size == 0)
      return true;
   void *p = util_dynarray_grow_bytes(d, 1, size);
   if (p == NULL)
      return false;
   memcpy(p, data, size);
   return true;
}

static void
cbuf_init(struct cbuf *c, uint32_t fixed_size)
{
   util_dynarray_init(&c->d, NULL);
   c->oom = false;
   if (fixed_size == 0)
      return;
   void *p = util_dynarray_grow_bytes(&c->d, 1, fixed_size);
   if (p == NULL)
      c->oom = true;
   else
      memset(p, 0, fixed_size);
}

/* Appends @size bytes (zero-padded to 4); returns their offset. */
static uint32_t
cbuf_put(struct cbuf *c, const void *data, size_t size)
{
   const uint32_t off = c->d.size;
   const size_t padded = align64(size, 4);
   if (padded == 0 || c->oom)
      return off;
   uint8_t *p = util_dynarray_grow_bytes(&c->d, 1, padded);
   if (p == NULL) {
      c->oom = true;
      return off;
   }
   if (data != NULL)
      memcpy(p, data, size);
   else
      memset(p, 0, size);
   memset(p + size, 0, padded - size);
   return off;
}

/* The chunk header and the payload of @c (its fixed structure replaced by
 * @fixed) appended to @out; @c is freed.
 */
static void
cbuf_emit(struct util_dynarray *out, bool *oom, uint32_t fourcc,
          struct cbuf *c, const void *fixed, uint32_t fixed_size)
{
   if (!c->oom && fixed_size > 0)
      memcpy(c->d.data, fixed, fixed_size);
   const struct g4c_chunk h = { fourcc, c->d.size };
   if (c->oom ||
       !dyn_append(out, &h, sizeof(h)) ||
       (c->d.size > 0 && !dyn_append(out, c->d.data, c->d.size)))
      *oom = true;
   util_dynarray_fini(&c->d);
}

static inline uint32_t
fbits(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   return u;
}

/* ------------------------------------------------------------------------
 * KERN
 * ------------------------------------------------------------------------ */

/* The kernel, its variant key (struct g4vk_variant::key holds [size][kind]
 * [key bytes]; for VS and FS the key bytes are struct g4vk_vs_key /
 * g4vk_fs_key, which begin with elk's key) and the parameter list.
 */
static void
kern_common(struct cbuf *c, struct g4c_kern *k, const struct g4vk_variant *v,
            const uint32_t *param, uint32_t nr_params)
{
   k->program_size = v->program_size;
   if (v->bo != NULL && v->bo->map != NULL && v->offset < v->bo->size) {
      k->code_size = MIN2(v->program_size,
                          (uint32_t)(v->bo->size - v->offset));
      k->code_offset = cbuf_put(c, (const char *)v->bo->map + v->offset,
                                k->code_size);
   }
   const uint32_t *key = v->key;
   if (key != NULL && key[0] >= 4) {
      k->key_size = key[0] - 4;
      k->key_offset = cbuf_put(c, key + 2, k->key_size);
   }
   if (param != NULL && nr_params > 0) {
      k->nr_params = nr_params;
      k->param_offset = cbuf_put(c, param, nr_params * 4);
   }
}

static void
kern_vue_map(struct cbuf *c, struct g4c_kern *k, const struct intel_vue_map *m)
{
   k->vue_slots_valid_lo = (uint32_t)m->slots_valid;
   k->vue_slots_valid_hi = (uint32_t)(m->slots_valid >> 32);
   k->vue_layout = m->layout;
   k->vue_num_slots = m->num_slots;
   k->vue_slot_to_varying_count = ARRAY_SIZE(m->slot_to_varying);
   k->vue_slot_to_varying_offset =
      cbuf_put(c, m->slot_to_varying, sizeof(m->slot_to_varying));
   k->vue_varying_to_slot_count = ARRAY_SIZE(m->varying_to_slot);
   k->vue_varying_to_slot_offset =
      cbuf_put(c, m->varying_to_slot, sizeof(m->varying_to_slot));
}

static uint32_t
stage_flags(const struct elk_stage_prog_data *s)
{
   return (s->use_alt_mode ? G4C_KERN_USE_ALT_MODE : 0) |
          (s->has_ubo_pull ? G4C_KERN_HAS_UBO_PULL : 0) |
          (s->total_scratch > 0 ? G4C_KERN_SPILLS : 0);
}

static void
emit_kern_vs(struct util_dynarray *out, bool *oom, const struct draw_programs *p,
             const struct draw_bindings *b)
{
   const struct elk_vs_prog_data *vs = p->vs_pd;
   const struct elk_vue_prog_data *vue = &vs->base;
   struct g4c_kern k = { .stage = G4C_STAGE_VS };
   struct cbuf c;
   cbuf_init(&c, sizeof(k));
   kern_common(&c, &k, p->vs, p->vs->param, vue->base.nr_params);
   k.flags = stage_flags(&vue->base) |
             (vs->uses_vertexid ? G4C_KERN_USES_VERTEXID : 0) |
             (vs->uses_instanceid ? G4C_KERN_USES_INSTANCEID : 0) |
             (vs->uses_firstvertex ? G4C_KERN_USES_FIRSTVERTEX : 0) |
             (vs->uses_baseinstance ? G4C_KERN_USES_BASEINSTANCE : 0) |
             (vs->uses_drawid ? G4C_KERN_USES_DRAWID : 0) |
             (vs->uses_is_indexed_draw ? G4C_KERN_USES_IS_INDEXED : 0);
   k.dispatch_grf_start_reg = vue->base.dispatch_grf_start_reg;
   k.curb_read_length = vue->base.curb_read_length;
   k.urb_read_length = vue->urb_read_length;
   k.total_grf = vue->total_grf;
   k.total_scratch = vue->base.total_scratch;
   k.binding_table_size = b->vs_bt_count;
   k.inputs_read_lo = (uint32_t)vs->inputs_read;
   k.inputs_read_hi = (uint32_t)(vs->inputs_read >> 32);
   k.nr_attribute_slots = vs->nr_attribute_slots;
   k.clip_distance_mask = vue->clip_distance_mask;
   k.cull_distance_mask = vue->cull_distance_mask;
   k.urb_entry_size = vue->urb_entry_size;
   kern_vue_map(&c, &k, &vue->vue_map);
   cbuf_emit(out, oom, G4C_CHUNK_KERN, &c, &k, sizeof(k));
}

static void
emit_kern_fs(struct util_dynarray *out, bool *oom, const struct draw_programs *p,
             const struct draw_bindings *b)
{
   const struct elk_fs_prog_data *fs = p->fs_pd;
   struct g4c_kern k = { .stage = G4C_STAGE_FS };
   struct cbuf c;
   cbuf_init(&c, sizeof(k));
   kern_common(&c, &k, p->fs, p->fs->param, fs->base.nr_params);
   k.flags = stage_flags(&fs->base) |
             (fs->dispatch_8 ? G4C_KERN_DISPATCH_8 : 0) |
             (fs->dispatch_16 ? G4C_KERN_DISPATCH_16 : 0) |
             (fs->uses_kill ? G4C_KERN_USES_KILL : 0) |
             (fs->uses_src_depth ? G4C_KERN_USES_SRC_DEPTH : 0) |
             (fs->uses_src_w ? G4C_KERN_USES_SRC_W : 0) |
             (fs->uses_omask ? G4C_KERN_USES_OMASK : 0) |
             (fs->dual_src_blend ? G4C_KERN_DUAL_SRC_BLEND : 0);
   k.dispatch_grf_start_reg = fs->base.dispatch_grf_start_reg;
   k.curb_read_length = fs->base.curb_read_length;
   k.total_scratch = fs->base.total_scratch;
   k.binding_table_size = b->fs_bt_count;
   k.dispatch_grf_start_reg_16 = fs->dispatch_grf_start_reg_16;
   k.prog_offset_16 = fs->prog_offset_16;
   k.reg_blocks_8 = fs->reg_blocks_8;
   k.reg_blocks_16 = fs->reg_blocks_16;
   k.num_varying_inputs = fs->num_varying_inputs;
   k.computed_depth_mode = fs->computed_depth_mode;
   k.color_outputs_written = fs->color_outputs_written;
   k.barycentric_interp_modes = fs->barycentric_interp_modes;
   k.flat_inputs = fs->flat_inputs;
   k.inputs_lo = (uint32_t)fs->inputs;
   k.inputs_hi = (uint32_t)(fs->inputs >> 32);
   k.urb_setup_count = ARRAY_SIZE(fs->urb_setup);
   k.urb_setup_offset = cbuf_put(&c, fs->urb_setup, sizeof(fs->urb_setup));
   k.urb_setup_attribs_count = fs->urb_setup_attribs_count;
   k.urb_setup_attribs_offset =
      cbuf_put(&c, fs->urb_setup_attribs, fs->urb_setup_attribs_count);
   /* The VS output map the FS variant was compiled against
    * (genX_draw_programs.c).
    */
   kern_vue_map(&c, &k, &p->vs_pd->base.vue_map);
   cbuf_emit(out, oom, G4C_CHUNK_KERN, &c, &k, sizeof(k));
}

static void
emit_kern_clip(struct util_dynarray *out, bool *oom,
               const struct draw_programs *p)
{
   const struct elk_clip_prog_data *cl = p->clip_pd;
   struct g4c_kern k = { .stage = G4C_STAGE_CLIP };
   struct cbuf c;
   cbuf_init(&c, sizeof(k));
   kern_common(&c, &k, p->clip, NULL, 0);
   k.flags = G4C_KERN_USE_ALT_MODE;   /* CLIP_STATE: Alternate */
   k.dispatch_grf_start_reg = 1;
   k.curb_read_length = cl->curb_read_length;
   k.urb_read_length = cl->urb_read_length;
   k.total_grf = cl->total_grf;
   k.clip_mode = cl->clip_mode;
   kern_vue_map(&c, &k, &p->vs_pd->base.vue_map);
   cbuf_emit(out, oom, G4C_CHUNK_KERN, &c, &k, sizeof(k));
}

static void
emit_kern_sf(struct util_dynarray *out, bool *oom, const struct draw_programs *p)
{
   const struct elk_sf_prog_data *sf = p->sf_pd;
   struct g4c_kern k = { .stage = G4C_STAGE_SF };
   struct cbuf c;
   cbuf_init(&c, sizeof(k));
   kern_common(&c, &k, p->sf, NULL, 0);
   k.flags = G4C_KERN_USE_ALT_MODE;   /* SF_STATE: Alternate */
   k.dispatch_grf_start_reg = 3;
   k.urb_read_length = sf->urb_read_length;
   k.total_grf = sf->total_grf;
   k.urb_entry_size = sf->urb_entry_size;
   kern_vue_map(&c, &k, &p->vs_pd->base.vue_map);
   cbuf_emit(out, oom, G4C_CHUNK_KERN, &c, &k, sizeof(k));
}

/* ------------------------------------------------------------------------
 * UNIT: the values the emit_*_unit functions of genX_draw.c program, from
 * the same inputs.  A change there must be repeated here.
 * ------------------------------------------------------------------------ */

static void
emit_unit(struct util_dynarray *out, bool *oom, const struct g4c_unit *u)
{
   struct cbuf c;
   cbuf_init(&c, sizeof(*u));
   cbuf_emit(out, oom, G4C_CHUNK_UNIT, &c, u, sizeof(*u));
}

static void
emit_units(struct g4vk_cmd_buffer *cmd, struct util_dynarray *out, bool *oom,
           const struct draw_capture *dc)
{
   const struct intel_device_info *devinfo =
      &g4vk_cmd_buffer_device(cmd)->physical->info;
   const struct draw_state *ds = dc->ds;
   const struct draw_programs *p = dc->p;
   const struct urb_layout *urb = dc->urb;
   const struct curbe_layout *curbe = dc->curbe;
   const struct draw_bindings *b = dc->b;
   const uint32_t sc = g4vk_rendering_scale(&cmd->state.rendering);

   const struct elk_vue_prog_data *vue = &p->vs_pd->base;
   const struct g4c_unit vs = {
      .stage = G4C_STAGE_VS,
      .flags = G4C_UNIT_ENABLE |
               (vue->base.use_alt_mode ? G4C_UNIT_FP_ALT : 0),
      .grf_count = DIV_ROUND_UP(vue->total_grf, 16) * 16,
      .dispatch_grf_start_reg = vue->base.dispatch_grf_start_reg,
      .curbe_read_offset = curbe->vs_start * 2,
      .curbe_read_length = vue->base.curb_read_length,
      .urb_read_offset = 0,
      .urb_read_length = vue->urb_read_length,
      .urb_entries = urb->nr[URB_VS],
      .urb_entry_alloc_size = urb->vsize,
      .max_threads = CLAMP(urb->nr[URB_VS] / 2, 1, devinfo->max_vs_threads),
      .binding_table_entries = MIN2(b->vs_bt_count, 255),
      .sampler_count = 0,
      .scratch_per_thread = p->vs->scratch_bo != NULL ?
                            p->vs->scratch_per_thread : 0,
   };
   emit_unit(out, oom, &vs);

   const struct elk_fs_prog_data *fs = p->fs_pd;
   const uint32_t ksp0 = elk_fs_simd_width_for_ksp(0, fs->dispatch_8,
                                                   fs->dispatch_16,
                                                   fs->dispatch_32);
   const uint32_t blocks = ksp0 == 8 ? fs->reg_blocks_8 :
                           ksp0 == 16 ? fs->reg_blocks_16 :
                           fs->reg_blocks_32;
   const uint32_t *fs_key = p->fs->key;
   /* struct g4vk_fs_key begins with elk's key. */
   const struct elk_fs_prog_key *wm_key =
      fs_key != NULL && fs_key[0] >= 4 + sizeof(struct elk_fs_prog_key) ?
      (const struct elk_fs_prog_key *)(fs_key + 2) : NULL;
   const struct g4c_unit wm = {
      .stage = G4C_STAGE_FS,
      .flags = (dc->thread_dispatch ? G4C_UNIT_ENABLE : 0) |
               (fs->base.use_alt_mode ? G4C_UNIT_FP_ALT : 0) |
               (fs->dispatch_8 ? G4C_UNIT_WM_DISPATCH_8 : 0) |
               (fs->dispatch_16 ? G4C_UNIT_WM_DISPATCH_16 : 0) |
               (fs->dispatch_32 ? G4C_UNIT_WM_DISPATCH_32 : 0) |
               (fs->uses_kill ? G4C_UNIT_WM_KILL : 0) |
               (dc->writes_depth ? G4C_UNIT_WM_COMPUTED_DEPTH : 0) |
               (fs->uses_src_depth ? G4C_UNIT_WM_SRC_DEPTH : 0) |
               G4C_UNIT_WM_EARLY_DEPTH |
               (dc->depth_bias ? G4C_UNIT_WM_DEPTH_OFFSET : 0),
      .grf_count = ksp0 != 0 ? (blocks + 1) * 16 : 0,
      .dispatch_grf_start_reg = fs->base.dispatch_grf_start_reg,
      .curbe_read_offset = curbe->wm_start * 2,
      .curbe_read_length = fs->base.curb_read_length,
      .urb_read_offset = 0,
      .urb_read_length = fs->num_varying_inputs * 2,
      .max_threads = devinfo->max_wm_threads,
      .binding_table_entries = MIN2(b->fs_bt_count, 255),
      .sampler_count = DIV_ROUND_UP(MIN2(ds->fs->bind.sampler_count, 16), 4),
      .scratch_per_thread = p->fs->scratch_bo != NULL ?
                            p->fs->scratch_per_thread : 0,
      .ksp0_simd_width = ksp0,
      .depth_coef_urb_read_offset = 1,
      .iz_lookup = wm_key != NULL ? wm_key->iz_lookup : 0,
      .depth_offset_constant = dc->depth_bias ? fbits(ds->bias_constant) : 0,
      .depth_offset_scale = dc->depth_bias ? fbits(ds->bias_slope) : 0,
   };
   emit_unit(out, oom, &wm);

   const uint32_t *clip_key = p->clip->key;
   const struct elk_clip_prog_key *ck =
      clip_key != NULL && clip_key[0] >= 4 + sizeof(struct elk_clip_prog_key) ?
      (const struct elk_clip_prog_key *)(clip_key + 2) : NULL;
   const struct g4c_unit clip = {
      .stage = G4C_STAGE_CLIP,
      .flags = G4C_UNIT_ENABLE | G4C_UNIT_FP_ALT | G4C_UNIT_SPF |
               G4C_UNIT_CLIP_GUARDBAND | G4C_UNIT_CLIP_VP_XY |
               (ds->depth_clip ? G4C_UNIT_CLIP_VP_Z : 0) |
               G4C_UNIT_CLIP_API_D3D | G4C_UNIT_CLIP_NEG_W,
      .grf_count = DIV_ROUND_UP(p->clip_pd->total_grf, 16) * 16,
      .dispatch_grf_start_reg = 1,
      .curbe_read_offset = curbe->clip_start * 2,
      .curbe_read_length = p->clip_pd->curb_read_length,
      .urb_read_offset = 0,
      .urb_read_length = p->clip_pd->urb_read_length,
      .urb_entries = urb->nr[URB_CLP],
      .urb_entry_alloc_size = urb->vsize,
      .max_threads = urb->nr[URB_CLP] >= 10 ? 2 : 1,
      .clip_mode = p->clip_pd->clip_mode,
      .userclip_enable_mask = p->clip_test_mask,
      .nr_userclip = ck != NULL ? ck->nr_userclip : 0,
   };
   emit_unit(out, oom, &clip);

   const struct g4c_unit sf = {
      .stage = G4C_STAGE_SF,
      .flags = G4C_UNIT_ENABLE | G4C_UNIT_FP_ALT |
               G4C_UNIT_SF_VIEWPORT_TRANSFORM | G4C_UNIT_SF_SCISSOR |
               (ds->front_ccw ? G4C_UNIT_SF_FRONT_CCW : 0),
      .grf_count = DIV_ROUND_UP(p->sf_pd->total_grf, 16) * 16,
      .dispatch_grf_start_reg = 3,
      .urb_read_offset = ELK_SF_URB_ENTRY_READ_OFFSET,
      .urb_read_length = p->sf_pd->urb_read_length,
      .urb_entries = urb->nr[URB_SF],
      .urb_entry_alloc_size = urb->sfsize,
      .max_threads = MIN2(24, urb->nr[URB_SF]),
      .cull_mode = dc->sf_cull_mode,
      /* Triangle fan 1, strip/list 0, line 0. */
      .provoking_vertex = 1u << 2,
      .line_width = fbits(roundf(ds->line_width)),
      .point_width = fbits((float)sc),
      .dest_origin_bias_x = fbits(0.5f),
      .dest_origin_bias_y = fbits(0.5f),
   };
   emit_unit(out, oom, &sf);
}

/* ------------------------------------------------------------------------
 * CURB, RAST, NOTE
 * ------------------------------------------------------------------------ */

/* Returns where in @out the CURBE contents start. */
static size_t
emit_curb(struct g4vk_cmd_buffer *cmd, struct util_dynarray *out, bool *oom,
          const struct curbe_layout *curbe)
{
   const struct g4vk_gfx_emitted *e = &cmd->state.emitted;
   const uint32_t units = MIN2(curbe->total, 32);
   struct g4c_curb h = {
      .total_regs = units * 2,
      .wm_start = curbe->wm_start * 2,
      .clip_start = curbe->clip_start * 2,
      .vs_start = curbe->vs_start * 2,
      .wm_regs = (curbe->clip_start - curbe->wm_start) * 2,
      .clip_regs = (curbe->vs_start - curbe->clip_start) * 2,
      .vs_regs = (curbe->total - curbe->vs_start) * 2,
   };
   struct cbuf c;
   cbuf_init(&c, sizeof(h));
   /* emit_curbe left the contents of this draw's CURBE in curbe_data,
    * committed or equal to the committed copy.
    */
   h.data_size = units * 64;
   h.data_offset = cbuf_put(&c, e->curbe_data, h.data_size);
   const size_t pos = out->size + sizeof(struct g4c_chunk) + h.data_offset;
   cbuf_emit(out, oom, G4C_CHUNK_CURB, &c, &h, sizeof(h));
   return pos;
}

static void
fill_stencil(uint32_t out[7], const struct draw_stencil *s)
{
   out[0] = s->fail;
   out[1] = s->pass;
   out[2] = s->depth_fail;
   out[3] = s->compare;
   out[4] = s->compare_mask;
   out[5] = s->write_mask;
   out[6] = s->reference;
}

static void
emit_rast(struct g4vk_cmd_buffer *cmd, struct util_dynarray *out, bool *oom,
          const struct draw_state *ds)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   const uint32_t sc = g4vk_rendering_scale(r);
   struct g4c_rast h = {
      .viewport = {
         fbits(ds->viewport.x), fbits(ds->viewport.y),
         fbits(ds->viewport.width), fbits(ds->viewport.height),
         fbits(ds->viewport.minDepth), fbits(ds->viewport.maxDepth),
      },
      .scissor = {
         ds->scissor.offset.x, ds->scissor.offset.y,
         (int32_t)ds->scissor.extent.width, (int32_t)ds->scissor.extent.height,
      },
      /* emit_framebuffer's DRAWING_RECTANGLE. */
      .draw_rect = {
         r->origin_x, r->origin_y,
         r->origin_x + MAX2(r->width, 1) * sc - 1,
         r->origin_y + MAX2(r->height, 1) * sc - 1,
      },
      .cull_mode = ds->cull_mode,
      .front_face = ds->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE :
                                    VK_FRONT_FACE_CLOCKWISE,
      .polygon_mode = ds->polygon_mode,
      .depth_bias_enable = ds->depth_bias,
      .depth_bias = { fbits(ds->bias_constant), fbits(ds->bias_clamp),
                      fbits(ds->bias_slope) },
      .depth_test = ds->depth_test,
      .depth_write = ds->depth_write,
      .depth_compare = ds->depth_compare,
      .depth_format = (r->has_depth || r->has_stencil) && r->ds.image != NULL ?
                      (uint32_t)r->ds.format : 0,
      .stencil_test = ds->stencil_test,
      .logic_op_enable = ds->logic_op_enable,
      .logic_op = ds->logic_op,
      .blend_constants = {
         fbits(ds->blend_constants[0]), fbits(ds->blend_constants[1]),
         fbits(ds->blend_constants[2]), fbits(ds->blend_constants[3]),
      },
      .samples = ds->samples != 0 ? ds->samples : r->samples,
      .num_rt = MIN2(ds->rt_count, G4C_MAX_RT),
   };
   fill_stencil(h.stencil_front, &ds->front);
   fill_stencil(h.stencil_back, &ds->back);
   for (uint32_t i = 0; i < h.num_rt; i++) {
      struct g4c_rt *rt = &h.rt[i];
      const int src = ds->rt_src[i];
      rt->write_mask = ds->write_mask[i];
      rt->blend_enable = ds->blend_enable[i];
      rt->src_color = ds->src_rgb;
      rt->dst_color = ds->dst_rgb;
      rt->color_op = ds->op_rgb;
      rt->src_alpha = ds->src_a;
      rt->dst_alpha = ds->dst_a;
      rt->alpha_op = ds->op_a;
      if (src < 0 || (uint32_t)src >= r->color_count ||
          r->color[src].image == NULL)
         continue;
      const struct g4vk_attachment *a = &r->color[src];
      const struct g4vk_image *img = a->image;
      const uint32_t ms = g4vk_image_ms_scale(&img->vk);
      rt->vk_format = a->format;
      rt->isl_format = g4vk_get_surface_format(a->format);
      rt->width = u_minify(img->vk.extent.width, a->level) * ms;
      rt->height = u_minify(img->vk.extent.height, a->level) * ms;
      rt->samples = img->vk.samples;
   }
   struct cbuf c;
   cbuf_init(&c, sizeof(h));
   cbuf_emit(out, oom, G4C_CHUNK_RAST, &c, &h, sizeof(h));
}

/* ------------------------------------------------------------------------
 * The CPU job: vertex data and the file
 * ------------------------------------------------------------------------ */

/* At most 32 inputs plus the two system-value elements
 * (g4vk_gfx_emitted::ve_dw).
 */
#define CAPTURE_MAX_VE 34

struct capture_vb {
   struct g4vk_bo *bo;          /* NULL: the draw parameters (VB 16) */
   uint64_t offset, size;       /* the bound range */
   uint32_t index, stride, max_index;
   bool per_instance;
   uint32_t attr_end;           /* largest attribute end, bytes */
};

struct capture_job {
   /* KERN, UNIT, CURB, RAST, NOTE chunks, complete. */
   struct util_dynarray chunks;
   /* UBO range push: the CURBE holds tags at record time; the job takes
    * the contents from the allocation (@curb_size bytes at @curb_offset of
    * @curb_state), copied there before the segment ran, into the CURB
    * chunk at @curb_pos.  @curb_state NULL: as recorded.
    */
   const struct g4vk_batch_bo *curb_state;
   uint32_t curb_offset, curb_size;
   size_t curb_pos;
   struct g4c_head head;        /* without seq and the per-execution flags */
   const void *build_id;
   struct g4c_vertex_element ve[CAPTURE_MAX_VE];
   uint32_t num_ve;
   struct capture_vb vb[MESA_VK_MAX_VERTEX_BINDINGS + 1];
   uint32_t num_vb;
   struct g4vk_draw draw;
   uint32_t topology, hw_topology;
   bool restart;
   struct g4vk_ib_binding ib;
   /* Indirect (bo NULL: direct). */
   struct g4vk_bo *ind_bo;
   uint64_t ind_offset;
   uint32_t ind_count, ind_stride;
   struct g4vk_bo *count_bo;
   uint64_t count_offset;
};

static void
capture_job_destroy(struct g4vk_device *device, void *data)
{
   struct capture_job *j = data;
   util_dynarray_fini(&j->chunks);
   free(j);
}

/* Reads @size bytes at @offset of @bo into @dst, bounded by the BO. */
static uint32_t
read_bo(void *dst, const struct g4vk_bo *bo, uint64_t offset, uint64_t size)
{
   if (bo == NULL || bo->map == NULL || offset >= bo->size)
      return 0;
   size = MIN2(size, bo->size - offset);
   memcpy(dst, (const char *)bo->map + offset, size);
   return (uint32_t)size;
}

static uint32_t
index_at(const uint8_t *p, uint32_t isz, uint32_t i)
{
   if (isz == 1)
      return p[i];
   if (isz == 2) {
      uint16_t v;
      memcpy(&v, p + 2 * i, 2);
      return v;
   }
   uint32_t v;
   memcpy(&v, p + 4 * i, 4);
   return v;
}

static uint32_t
index_size(VkIndexType t)
{
   return t == VK_INDEX_TYPE_UINT8_KHR ? 1 : t == VK_INDEX_TYPE_UINT16 ? 2 : 4;
}

/* Builds the VERT chunk of one executed draw into @out.  Returns false
 * when the data exceed the cap (nothing appended, TRUNCATED).
 */
static bool
emit_vert(const struct capture_job *j, const struct g4vk_draw *draw,
          struct util_dynarray *out, bool *oom)
{
   const uint32_t isz = draw->indexed ? index_size(j->ib.type) : 0;

   /* Index data: count indices from first, inside the bound range. */
   uint8_t *indices = NULL;
   uint32_t index_bytes = 0;
   if (draw->indexed) {
      const uint64_t start = (uint64_t)draw->first * isz;
      const uint64_t want = (uint64_t)draw->vertex_count * isz;
      const uint64_t avail = start < j->ib.size ? j->ib.size - start : 0;
      const uint64_t n = MIN2(want, avail);
      if (n > capture_env.max_bytes)
         return false;
      if (n > 0) {
         indices = malloc(n);
         if (indices == NULL) {
            *oom = true;
            return false;
         }
         index_bytes = read_bo(indices, j->ib.bo, j->ib.offset + start, n);
      }
   }

   /* The vertex index range. */
   int64_t vmin = draw->first, vmax = (int64_t)draw->first + draw->vertex_count - 1;
   if (draw->indexed) {
      const uint32_t restart = isz == 1 ? 0xff : isz == 2 ? 0xffff : 0xffffffff;
      vmin = INT64_MAX;
      vmax = INT64_MIN;
      for (uint32_t i = 0; i < index_bytes / isz; i++) {
         const uint32_t v = index_at(indices, isz, i);
         if (j->restart && v == restart)
            continue;
         const int64_t x = (int64_t)v + draw->vertex_offset;
         vmin = MIN2(vmin, x);
         vmax = MAX2(vmax, x);
      }
      vmin = MAX2(vmin, 0);
   }
   const int64_t imin = draw->first_instance;
   const int64_t imax = (int64_t)draw->first_instance + draw->instance_count - 1;

   /* Byte ranges of each buffer. */
   uint64_t start[ARRAY_SIZE(j->vb)], len[ARRAY_SIZE(j->vb)];
   uint64_t total = index_bytes;
   for (uint32_t i = 0; i < j->num_vb; i++) {
      const struct capture_vb *vb = &j->vb[i];
      const int64_t lo = vb->per_instance ? imin : vmin;
      const int64_t hi = vb->per_instance ? imax : vmax;
      start[i] = len[i] = 0;
      if (vb->bo == NULL) {
         len[i] = 16;   /* the draw parameters */
      } else if (lo <= hi) {
         const uint64_t s = vb->stride * (uint64_t)lo;
         const uint64_t e = vb->stride * (uint64_t)hi + vb->attr_end;
         const uint64_t lim = MIN2(vb->size, vb->bo->size > vb->offset ?
                                             vb->bo->size - vb->offset : 0);
         if (s < lim) {
            start[i] = s;
            len[i] = MIN2(e, lim) - s;
         }
      }
      total += len[i];
   }
   if (total > capture_env.max_bytes) {
      free(indices);
      return false;
   }

   struct g4c_vert h = {
      .topology = j->topology,
      .hw_topology = j->hw_topology,
      .vertex_count = draw->vertex_count,
      .instance_count = draw->instance_count,
      .start_vertex = draw->first,
      .start_instance = draw->first_instance,
      .base_vertex = draw->indexed ? draw->vertex_offset : 0,
      .index_size = isz,
      .primitive_restart = j->restart,
      .restart_index = isz == 1 ? 0xff : isz == 2 ? 0xffff :
                       isz == 4 ? 0xffffffff : 0,
      .num_elements = j->num_ve,
      .num_buffers = j->num_vb,
   };
   struct cbuf c;
   cbuf_init(&c, sizeof(h));
   h.elements_offset = cbuf_put(&c, j->ve, j->num_ve * sizeof(j->ve[0]));
   struct g4c_vertex_buffer bufs[ARRAY_SIZE(j->vb)];
   memset(bufs, 0, sizeof(bufs));
   h.buffers_offset = cbuf_put(&c, NULL, j->num_vb * sizeof(bufs[0]));
   for (uint32_t i = 0; i < j->num_vb; i++) {
      const struct capture_vb *vb = &j->vb[i];
      struct g4c_vertex_buffer *o = &bufs[i];
      o->index = vb->index;
      o->pitch = vb->stride;
      o->instanced = vb->per_instance;
      o->step_rate = vb->per_instance ? 1 : 0;
      o->max_index = vb->max_index;
      o->base_offset = (uint32_t)start[i];
      if (vb->bo == NULL) {
         /* first vertex (or vertex offset), base instance, draw id,
          * is indexed (genX_draw.c alloc_draw_params).
          */
         const int32_t params[4] = {
            draw->indexed ? draw->vertex_offset : (int32_t)draw->first,
            (int32_t)draw->first_instance, 0, draw->indexed ? -1 : 0,
         };
         o->data_size = 16;
         o->data_offset = cbuf_put(&c, params, 16);
      } else if (len[i] > 0) {
         o->data_offset = cbuf_put(&c, NULL, len[i]);
         if (!c.oom) {
            o->data_size = read_bo((uint8_t *)c.d.data + o->data_offset,
                                   vb->bo, vb->offset + start[i], len[i]);
         }
      }
   }
   if (!c.oom)
      memcpy((uint8_t *)c.d.data + h.buffers_offset, bufs,
             j->num_vb * sizeof(bufs[0]));
   if (index_bytes > 0) {
      h.index_data_size = index_bytes;
      h.index_offset = cbuf_put(&c, indices, index_bytes);
   }
   free(indices);
   cbuf_emit(out, oom, G4C_CHUNK_VERT, &c, &h, sizeof(h));
   return true;
}

static void
write_capture(const struct capture_job *j, const struct g4vk_draw *draw,
              uint32_t extra_flags)
{
   if (p_atomic_read(&capture_files) >= capture_env.max_files)
      return;
   const uint32_t n = p_atomic_inc_return(&capture_draws) - 1;
   if (n < capture_env.range_first || n > capture_env.range_last)
      return;
   if (p_atomic_inc_return(&capture_files) > capture_env.max_files)
      return;

   struct util_dynarray file, vert;
   util_dynarray_init(&file, NULL);
   util_dynarray_init(&vert, NULL);
   bool oom = false;

   struct g4c_head head = j->head;
   head.seq = n;
   head.draw_flags |= extra_flags | (draw->indexed ? G4C_DRAW_INDEXED : 0);
   if (!emit_vert(j, draw, &vert, &oom))
      head.draw_flags |= G4C_DRAW_TRUNCATED;

   struct cbuf c;
   cbuf_init(&c, sizeof(head));
   cbuf_emit(&file, &oom, G4C_CHUNK_HEAD, &c, &head, sizeof(head));
   if (!dyn_append(&file, j->chunks.data, j->chunks.size) ||
       (vert.size > 0 &&
        !dyn_append(&file, vert.data, vert.size)))
      oom = true;
   util_dynarray_fini(&vert);

   if (oom) {
      capture_fail("out of memory");
   } else {
      char path[600];
      snprintf(path, sizeof(path), "%s/draw-%d-%u.g4c", capture_env.dir,
               (int)getpid(), n);
      FILE *f = fopen(path, "wb");
      if (f == NULL) {
         capture_fail(strerror(errno));
      } else {
         if (fwrite(file.data, 1, file.size, f) != file.size)
            capture_fail("short write");
         fclose(f);
      }
   }
   util_dynarray_fini(&file);
}

static VkResult
capture_job_execute(struct g4vk_device *device, void *data)
{
   struct capture_job *jw = data;
   if (jw->curb_state != NULL &&
       jw->curb_pos + jw->curb_size <= jw->chunks.size) {
      read_bo((char *)jw->chunks.data + jw->curb_pos, jw->curb_state->bo,
              jw->curb_offset, jw->curb_size);
   }
   const struct capture_job *j = jw;
   if (j->ind_bo == NULL) {
      write_capture(j, &j->draw, 0);
      return VK_SUCCESS;
   }

   /* Indirect: as genX(host_op_indirect_draw), one file per command. */
   uint32_t count = j->ind_count;
   if (j->count_bo != NULL) {
      uint32_t c = 0;
      if (read_bo(&c, j->count_bo, j->count_offset, 4) == 4)
         count = MIN2(count, c);
      else
         count = 0;
   }
   for (uint32_t i = 0; i < count; i++) {
      uint32_t v[5] = { 0 };
      const uint32_t n = j->draw.indexed ? 5 : 4;
      if (read_bo(v, j->ind_bo, j->ind_offset + (uint64_t)i * j->ind_stride,
                  n * 4) != n * 4)
         break;
      const struct g4vk_draw d = {
         .vertex_count = v[0],
         .instance_count = v[1],
         .first = v[2],
         .vertex_offset = j->draw.indexed ? (int32_t)v[3] : 0,
         .first_instance = j->draw.indexed ? v[4] : v[3],
         .indexed = j->draw.indexed,
      };
      if (d.vertex_count == 0 || d.instance_count == 0)
         continue;
      write_capture(j, &d, G4C_DRAW_INDIRECT);
   }
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Record time
 * ------------------------------------------------------------------------ */

/* VERTEX_ELEMENT_STATE fields (gen40.xml, unchanged on G45). */
static void
decode_vertex_elements(struct g4vk_cmd_buffer *cmd, const struct draw_state *ds,
                       const struct draw_programs *p, struct capture_job *j)
{
   const struct g4vk_gfx_emitted *em = &cmd->state.emitted;
   const bool app = ds->desc == &cmd->state.desc;
   const struct vk_vertex_input_state *vi = cmd->vk.dynamic_graphics_state.vi;
   const uint64_t inputs = p->vs_pd->inputs_read >> VERT_ATTRIB_GENERIC0;
   uint32_t locs[64];
   uint32_t nlocs = 0;
   u_foreach_bit64(loc, inputs) {
      if (nlocs < ARRAY_SIZE(locs))
         locs[nlocs++] = loc;
   }

   const uint32_t n = em->ve_len > 0 ? (em->ve_len - 1) / 2 : 0;
   j->num_ve = MIN2(n, CAPTURE_MAX_VE);
   for (uint32_t i = 0; i < j->num_ve; i++) {
      const uint32_t dw0 = em->ve_dw[1 + 2 * i], dw1 = em->ve_dw[2 + 2 * i];
      struct g4c_vertex_element *e = &j->ve[i];
      e->source_offset = dw0 & 0x7ff;
      e->isl_format = (dw0 >> 16) & 0x1ff;
      e->valid = (dw0 >> 26) & 1;
      e->buffer_index = dw0 >> 27;
      e->dest_offset = dw1 & 0xff;
      e->component[3] = (dw1 >> 16) & 7;
      e->component[2] = (dw1 >> 20) & 7;
      e->component[1] = (dw1 >> 24) & 7;
      e->component[0] = (dw1 >> 28) & 7;
      /* The element order of emit_vertex_elements: the VS inputs by
       * location, then the system-value elements (R32G32_UINT); an input-
       * less VS gets one constant R32G32B32A32_FLOAT element.
       */
      if (app && i < nlocs && vi != NULL)
         e->pipe_format = vk_format_to_pipe_format(vi->attributes[locs[i]].format);
      else if (i < nlocs || nlocs == 0)
         e->pipe_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
      else
         e->pipe_format = PIPE_FORMAT_R32G32_UINT;
   }
}

/* The vertex buffers the elements read, as emit_vertex_buffers programs
 * them (MaxIndex by the same rule).
 */
static void
collect_vertex_buffers(const struct draw_state *ds, uint32_t params_vb,
                       struct capture_job *j, struct g4vk_device *device)
{
   uint32_t used = 0;
   for (uint32_t i = 0; i < j->num_ve; i++) {
      const struct g4c_vertex_element *e = &j->ve[i];
      bool src = false;
      for (uint32_t c = 0; c < 4; c++)
         src |= e->component[c] == G4C_VE_COMPONENT_STORE_SRC;
      if (src && e->buffer_index < MESA_VK_MAX_VERTEX_BINDINGS)
         used |= BITFIELD_BIT(e->buffer_index);
   }
   u_foreach_bit(b, used) {
      const struct draw_vb *vb = &ds->vb[b];
      if (vb->bo == NULL)
         continue;
      uint32_t attr_end = 0;
      for (uint32_t i = 0; i < j->num_ve; i++) {
         if (j->ve[i].buffer_index == b) {
            attr_end = MAX2(attr_end, j->ve[i].source_offset +
                            isl_format_get_layout(j->ve[i].isl_format)->bpb / 8);
         }
      }
      uint32_t max_index = 0;
      if (vb->stride > 0 && vb->size >= MAX2(attr_end, vb->stride)) {
         const uint64_t n =
            (vb->size - MAX2(attr_end, vb->stride)) / vb->stride + 1;
         if (n >= 2)
            max_index = MIN2(n - 1, UINT32_MAX);
      }
      /* The CPU job reads through the WC map (as the indirect-draw path
       * maps its buffer at record time).
       */
      if (vb->bo->map == NULL)
         g4vk_bo_map(device, vb->bo);
      j->vb[j->num_vb++] = (struct capture_vb) {
         .bo = vb->bo,
         .offset = vb->offset,
         .size = vb->size,
         .index = b,
         .stride = vb->stride,
         .max_index = max_index,
         .per_instance = vb->per_instance,
         .attr_end = attr_end,
      };
   }
   if (params_vb != UINT32_MAX) {
      j->vb[j->num_vb++] = (struct capture_vb) {
         .index = params_vb,
         .stride = 0,
      };
   }
}

void
genX(capture_draw)(struct g4vk_cmd_buffer *cmd, const struct draw_capture *dc)
{
   capture_env_get();
   if (vk_command_buffer_has_error(&cmd->vk))
      return;
   const struct draw_state *ds = dc->ds;
   const bool internal = ds->desc != &cmd->state.desc;
   if ((internal && capture_env.filter == FILTER_APP) ||
       (!internal && capture_env.filter == FILTER_INTERNAL))
      return;
   /* G4VK_CAPTURE_MAX reached: no more jobs (and no more splits). */
   if (p_atomic_read(&capture_files) >= capture_env.max_files)
      return;

   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   const struct intel_device_info *devinfo = &device->physical->info;
   struct capture_job *j = calloc(1, sizeof(*j));
   if (j == NULL) {
      capture_fail("out of memory");
      return;
   }
   util_dynarray_init(&j->chunks, NULL);
   bool oom = false;

   const struct g4vk_rendering *r = &cmd->state.rendering;
   j->head = (struct g4c_head) {
      .format_major = G4C_FORMAT_MAJOR,
      .format_minor = G4C_FORMAT_MINOR,
      .pci_id = devinfo->pci_device_id,
      .verx10 = devinfo->verx10,
      .g4vk_debug = (uint32_t)g4vk_debug,   /* the low 32 bits */
      .draw_flags = (internal ? G4C_DRAW_INTERNAL : 0) |
                    (capture_env.shim ? G4C_DRAW_SHIM : 0),
      .view = r->view_mask ? r->layer_offset : 0,
   };
   const struct build_id_note *note =
      build_id_find_nhdr_for_addr(genX(capture_draw));
   if (note != NULL) {
      j->head.build_id_size = MIN2(build_id_length(note),
                                   sizeof(j->head.build_id));
      memcpy(j->head.build_id, build_id_data(note), j->head.build_id_size);
   }
#ifdef PACKAGE_VERSION
   snprintf(j->head.mesa_version, sizeof(j->head.mesa_version), "%s",
            PACKAGE_VERSION);
#endif

   emit_kern_vs(&j->chunks, &oom, dc->p, dc->b);
   emit_kern_fs(&j->chunks, &oom, dc->p, dc->b);
   emit_kern_clip(&j->chunks, &oom, dc->p);
   emit_kern_sf(&j->chunks, &oom, dc->p);
   emit_units(cmd, &j->chunks, &oom, dc);
   const size_t curb_pos = emit_curb(cmd, &j->chunks, &oom, dc->curbe);
   if (dc->ubo_pushed) {
      j->curb_state = cmd->state_bo;
      j->curb_offset = dc->curbe_offset;
      j->curb_size = MIN2(dc->curbe->total, 32) * 64;
      j->curb_pos = curb_pos;
   }
   emit_rast(cmd, &j->chunks, &oom, ds);
   if (capture_env.note_size > 0) {
      struct cbuf c;
      cbuf_init(&c, 0);
      cbuf_put(&c, capture_env.note, capture_env.note_size);
      c.d.size = c.oom ? c.d.size : capture_env.note_size;
      cbuf_emit(&j->chunks, &oom, G4C_CHUNK_NOTE, &c, NULL, 0);
      /* The chunk is padded to 4 bytes, outside its size. */
      static const uint8_t zero[4];
      const uint32_t pad = align(capture_env.note_size, 4) -
                           capture_env.note_size;
      if (pad > 0 && !dyn_append(&j->chunks, zero, pad))
         oom = true;
   }
   if (oom) {
      capture_fail("out of memory");
      capture_job_destroy(device, j);
      return;
   }

   decode_vertex_elements(cmd, ds, dc->p, j);
   collect_vertex_buffers(ds, dc->params_vb, j, device);
   j->draw = *dc->draw;
   j->hw_topology = ds->topology;
   j->topology = internal ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST :
                 cmd->vk.dynamic_graphics_state.ia.primitive_topology;
   j->restart = ds->primitive_restart;
   if (j->draw.indexed) {
      j->ib = cmd->state.ib;
      if (j->ib.bo != NULL && j->ib.bo->map == NULL)
         g4vk_bo_map(device, j->ib.bo);
   }
   j->ind_bo = dc->ind_bo;
   j->ind_offset = dc->ind_offset;
   j->ind_count = dc->ind_count;
   j->ind_stride = dc->ind_stride;
   j->count_bo = dc->count_bo;
   j->count_offset = dc->count_offset;

   const struct g4vk_cpu_job job = {
      .execute = capture_job_execute,
      .destroy = capture_job_destroy,
      .data = j,
   };
   /* On failure the job has been destroyed and the error is recorded. */
   g4vk_cmd_buffer_add_cpu_job(cmd, &job);
}
