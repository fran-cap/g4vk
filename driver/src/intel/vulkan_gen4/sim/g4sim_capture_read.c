/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3 (capture hook).  Reader of .g4c captures
 * (g4sim_capture_format.h, written by ../g4vk_capture.c) and "g4sim info".
 *
 * g4c_open() validates the whole file before anything points into it: the
 * chunk sequence, HEAD first and once, the format major, each known
 * chunk's fixed structure inside its chunk, and every (offset, size) pair
 * and count of the structures this reader knows.  Chunks with an unknown
 * fourcc are kept in the chunk list and otherwise skipped; payload bytes
 * beyond a known structure are ignored.
 *
 * "g4sim info" prints every chunk and the disassembly of every kernel:
 * through P1's decoder (g4c_decode_kernel, g4_disasm_insn) when it is
 * available, else (P1 still a stub) through elk_disassemble_with_labels.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/elk/elk_disasm.h"
#include "g4sim_private.h"

/* ------------------------------------------------------------------------
 * Parsing
 * ------------------------------------------------------------------------ */

static enum g4_status
fail(struct g4c_file *f, char *err, size_t err_size, enum g4_status s,
     const char *fmt, ...) PRINTFLIKE(5, 6);

static enum g4_status
fail(struct g4c_file *f, char *err, size_t err_size, enum g4_status s,
     const char *fmt, ...)
{
   if (err != NULL && err_size > 0) {
      int n = snprintf(err, err_size, "%s: ", f->path[0] ? f->path : "<memory>");
      if (n < 0)
         n = 0;
      if ((size_t)n < err_size) {
         va_list ap;
         va_start(ap, fmt);
         vsnprintf(err + n, err_size - n, fmt, ap);
         va_end(ap);
      }
   }
   free(f->data);
   memset(f, 0, sizeof(*f));
   return s;
}

/* (offset, count * elem) lies inside a chunk of @size bytes, 4-aligned
 * unless @elem is 1.
 */
static bool
range_ok(uint32_t size, uint32_t offset, uint64_t count, uint32_t elem)
{
   const uint64_t bytes = count * elem;
   if (bytes == 0)
      return true;
   if (elem != 1 && (offset & 3) != 0)
      return false;
   return (uint64_t)offset + bytes <= size;
}

static const char *
check_kern(const struct g4c_kern *k, uint32_t size)
{
   if (k->stage >= G4C_NUM_STAGES)
      return "KERN stage out of range";
   if ((k->code_offset & 3) != 0 || !range_ok(size, k->code_offset, k->code_size, 1))
      return "KERN code outside the chunk";
   if (!range_ok(size, k->key_offset, k->key_size, 1))
      return "KERN key outside the chunk";
   if (!range_ok(size, k->param_offset, k->nr_params, 4))
      return "KERN params outside the chunk";
   if (!range_ok(size, k->urb_setup_offset, k->urb_setup_count, 4))
      return "KERN urb_setup outside the chunk";
   if (!range_ok(size, k->urb_setup_attribs_offset, k->urb_setup_attribs_count, 1))
      return "KERN urb_setup_attribs outside the chunk";
   if (!range_ok(size, k->vue_slot_to_varying_offset,
                 k->vue_slot_to_varying_count, 1) ||
       !range_ok(size, k->vue_varying_to_slot_offset,
                 k->vue_varying_to_slot_count, 1))
      return "KERN VUE map outside the chunk";
   if (k->stage == G4C_STAGE_FS && k->prog_offset_16 > k->code_size)
      return "KERN prog_offset_16 beyond the code";
   return NULL;
}

static const char *
check_vert(const uint8_t *payload, uint32_t size)
{
   const struct g4c_vert *v = (const void *)payload;
   if (!range_ok(size, v->elements_offset, v->num_elements,
                 sizeof(struct g4c_vertex_element)))
      return "VERT elements outside the chunk";
   if (!range_ok(size, v->buffers_offset, v->num_buffers,
                 sizeof(struct g4c_vertex_buffer)))
      return "VERT buffers outside the chunk";
   if (!range_ok(size, v->index_offset, v->index_data_size, 1))
      return "VERT index data outside the chunk";
   if (v->index_size != 0 && v->index_size != 1 && v->index_size != 2 &&
       v->index_size != 4)
      return "VERT index size";
   const struct g4c_vertex_buffer *b =
      (const void *)(payload + v->buffers_offset);
   for (uint32_t i = 0; i < v->num_buffers; i++) {
      if (!range_ok(size, b[i].data_offset, b[i].data_size, 1))
         return "VERT buffer data outside the chunk";
   }
   return NULL;
}

static enum g4_status
parse(struct g4c_file *f, char *err, size_t err_size)
{
   size_t pos = 0;
   while (pos < f->size) {
      if (f->size - pos < sizeof(struct g4c_chunk))
         return fail(f, err, err_size, G4_ERR_INVALID,
                     "truncated chunk header at %zu", pos);
      struct g4c_chunk h;
      memcpy(&h, f->data + pos, sizeof(h));
      pos += sizeof(h);
      if (h.size > f->size - pos)
         return fail(f, err, err_size, G4_ERR_INVALID,
                     "chunk %.4s at %zu: size %u beyond the end",
                     (const char *)&h.fourcc, pos - sizeof(h), h.size);
      const uint8_t *payload = f->data + pos;
      pos += h.size;
      pos += (4 - (h.size & 3)) & 3;
      if (pos > f->size)
         pos = f->size;

      if (f->num_chunks == 0 && h.fourcc != G4C_CHUNK_HEAD)
         return fail(f, err, err_size, G4_ERR_INVALID,
                     "the first chunk is not HEAD");
      if (f->num_chunks >= G4C_MAX_CHUNKS)
         return fail(f, err, err_size, G4_ERR_INVALID,
                     "more than %u chunks", G4C_MAX_CHUNKS);
      f->chunk[f->num_chunks++] = (struct g4c_chunk_ref) {
         h.fourcc, h.size, payload,
      };

#define NEED(type, name)                                                    \
   do {                                                                     \
      if (h.size < sizeof(type))                                            \
         return fail(f, err, err_size, G4_ERR_INVALID,                      \
                     "%s chunk of %u bytes, %zu expected", name, h.size,    \
                     sizeof(type));                                         \
   } while (0)

      switch (h.fourcc) {
      case G4C_CHUNK_HEAD: {
         if (f->head != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID, "second HEAD");
         NEED(struct g4c_head, "HEAD");
         const struct g4c_head *hd = (const void *)payload;
         if (hd->format_major != G4C_FORMAT_MAJOR)
            return fail(f, err, err_size, G4_ERR_VERSION,
                        "format %u.%u, this reader knows %u.%u",
                        hd->format_major, hd->format_minor,
                        G4C_FORMAT_MAJOR, G4C_FORMAT_MINOR);
         if (hd->build_id_size > sizeof(hd->build_id))
            return fail(f, err, err_size, G4_ERR_INVALID, "build id size");
         f->head = hd;
         break;
      }
      case G4C_CHUNK_KERN: {
         NEED(struct g4c_kern, "KERN");
         const struct g4c_kern *k = (const void *)payload;
         const char *why = check_kern(k, h.size);
         if (why != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID, "%s", why);
         if (f->kern[k->stage] != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID,
                        "second KERN for stage %u", k->stage);
         f->kern[k->stage] = k;
         break;
      }
      case G4C_CHUNK_UNIT: {
         NEED(struct g4c_unit, "UNIT");
         const struct g4c_unit *u = (const void *)payload;
         if (u->stage >= G4C_NUM_STAGES || f->unit[u->stage] != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID,
                        "UNIT stage %u out of range or repeated", u->stage);
         f->unit[u->stage] = u;
         break;
      }
      case G4C_CHUNK_CURB: {
         NEED(struct g4c_curb, "CURB");
         const struct g4c_curb *c = (const void *)payload;
         if (f->curb != NULL ||
             (c->data_offset & 3) != 0 ||
             !range_ok(h.size, c->data_offset, c->data_size, 1))
            return fail(f, err, err_size, G4_ERR_INVALID,
                        "CURB repeated or data outside the chunk");
         f->curb = c;
         break;
      }
      case G4C_CHUNK_VERT: {
         NEED(struct g4c_vert, "VERT");
         const char *why = check_vert(payload, h.size);
         if (f->vert != NULL || why != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID, "%s",
                        why != NULL ? why : "VERT repeated");
         f->vert = (const void *)payload;
         break;
      }
      case G4C_CHUNK_RAST: {
         NEED(struct g4c_rast, "RAST");
         const struct g4c_rast *r = (const void *)payload;
         if (f->rast != NULL || r->num_rt > G4C_MAX_RT)
            return fail(f, err, err_size, G4_ERR_INVALID,
                        "RAST repeated or too many render targets");
         f->rast = r;
         break;
      }
      case G4C_CHUNK_NOTE:
         if (f->note != NULL)
            return fail(f, err, err_size, G4_ERR_INVALID, "NOTE repeated");
         f->note = (const char *)payload;
         f->note_size = h.size;
         break;
      default:
         /* SURF, SAMP (tier 2) and unknown chunks: in the list only. */
         break;
      }
#undef NEED
   }
   if (f->head == NULL)
      return fail(f, err, err_size, G4_ERR_INVALID, "no HEAD chunk");
   return G4_OK;
}

static enum g4_status
open_owned(struct g4c_file *f, uint8_t *data, size_t size, char *err,
           size_t err_size)
{
   f->data = data;
   f->size = size;
   return parse(f, err, err_size);
}

enum g4_status
g4c_open(struct g4c_file *f, const char *path, char *err, size_t err_size)
{
   memset(f, 0, sizeof(*f));
   snprintf(f->path, sizeof(f->path), "%s", path);
   FILE *fp = fopen(path, "rb");
   if (fp == NULL)
      return fail(f, err, err_size, G4_ERR_IO, "%s", strerror(errno));
   uint8_t *data = NULL;
   size_t size = 0, cap = 0;
   for (;;) {
      if (size == cap) {
         cap = cap ? cap * 2 : 65536;
         uint8_t *n = realloc(data, cap);
         if (n == NULL) {
            free(data);
            fclose(fp);
            return fail(f, err, err_size, G4_ERR_NOMEM, "out of memory");
         }
         data = n;
      }
      const size_t got = fread(data + size, 1, cap - size, fp);
      size += got;
      if (got == 0)
         break;
   }
   const bool bad = ferror(fp);
   fclose(fp);
   if (bad) {
      free(data);
      return fail(f, err, err_size, G4_ERR_IO, "read error");
   }
   return open_owned(f, data, size, err, err_size);
}

enum g4_status
g4c_open_memory(struct g4c_file *f, const void *data, size_t size,
                char *err, size_t err_size)
{
   memset(f, 0, sizeof(*f));
   uint8_t *copy = malloc(size > 0 ? size : 1);
   if (copy == NULL)
      return fail(f, err, err_size, G4_ERR_NOMEM, "out of memory");
   if (size > 0)
      memcpy(copy, data, size);
   return open_owned(f, copy, size, err, err_size);
}

void
g4c_close(struct g4c_file *f)
{
   free(f->data);
   memset(f, 0, sizeof(*f));
}

const void *
g4c_range(const struct g4c_file *f, const void *fixed, uint32_t offset,
          uint32_t size)
{
   if (size == 0 || fixed == NULL)
      return NULL;
   const uint8_t *p = fixed;
   for (unsigned i = 0; i < f->num_chunks; i++) {
      const struct g4c_chunk_ref *c = &f->chunk[i];
      if (p >= c->payload && p < c->payload + c->size) {
         const uint64_t base = (uint64_t)(p - c->payload);
         if (base + offset + (uint64_t)size > c->size)
            return NULL;
         return p + offset;
      }
   }
   return NULL;
}

const struct g4c_chunk_ref *
g4c_find(const struct g4c_file *f, uint32_t fourcc, unsigned n)
{
   for (unsigned i = 0; i < f->num_chunks; i++) {
      if (f->chunk[i].fourcc == fourcc && n-- == 0)
         return &f->chunk[i];
   }
   return NULL;
}

enum g4_status
g4c_decode_kernel(const struct g4c_file *f, enum g4_stage stage,
                  const struct intel_device_info *devinfo,
                  const struct elk_isa_info *isa, struct g4_kernel *k)
{
   if ((unsigned)stage >= G4C_NUM_STAGES || f->kern[stage] == NULL)
      return G4_ERR_INVALID;
   const struct g4c_kern *kc = f->kern[stage];
   const void *code = g4c_range(f, kc, kc->code_offset, kc->code_size);
   if (code == NULL)
      return G4_ERR_INVALID;
   struct g4_kernel tmp;
   memset(&tmp, 0, sizeof(tmp));
   const enum g4_status s =
      g4_kernel_decode(&tmp, devinfo, isa, stage, code, kc->code_size);
   if (s != G4_OK)
      return s;
   if (f->unit[stage] != NULL)
      tmp.grf_count = f->unit[stage]->grf_count;
   *k = tmp;
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * g4sim info
 * ------------------------------------------------------------------------ */

static uint64_t
fnv1a64(const void *data, size_t size)
{
   const uint8_t *p = data;
   uint64_t h = 0xcbf29ce484222325ull;
   for (size_t i = 0; i < size; i++) {
      h ^= p[i];
      h *= 0x100000001b3ull;
   }
   return h;
}

static float
ufloat(uint32_t u)
{
   float f;
   memcpy(&f, &u, 4);
   return f;
}

static void
hexdump(const char *indent, const void *data, size_t size, size_t max)
{
   const uint8_t *p = data;
   const size_t n = size < max ? size : max;
   for (size_t i = 0; i < n; i += 16) {
      printf("%s%06zx:", indent, i);
      for (size_t j = i; j < i + 16 && j < n; j++)
         printf(" %02x", p[j]);
      printf("\n");
   }
   if (n < size)
      printf("%s... (%zu bytes)\n", indent, size);
}

static void
dwdump(const char *indent, const uint32_t *dw, size_t count)
{
   for (size_t i = 0; i < count; i += 8) {
      printf("%s%4zu:", indent, i);
      for (size_t j = i; j < i + 8 && j < count; j++)
         printf(" %08x", dw[j]);
      printf("\n");
   }
}

static void
print_flags(uint32_t flags, const char *const *names, unsigned count)
{
   bool any = false;
   for (unsigned i = 0; i < count; i++) {
      if (flags & (1u << i)) {
         printf("%s%s", any ? "," : "", names[i] ? names[i] : "?");
         any = true;
      }
   }
   if (flags >> count)
      printf("%s0x%x", any ? "," : "", flags & ~((1u << count) - 1));
   else if (!any)
      printf("-");
}

static const char *const draw_flag_names[] = {
   "internal", "refused", "truncated", "tiled-absent", "shim", "indexed",
   "indirect",
};
static const char *const kern_flag_names[] = {
   "dispatch8", "dispatch16", "kill", "src-depth", "src-w", "omask",
   "dual-src", "alt-mode", "vertexid", "instanceid", "firstvertex",
   "baseinstance", "drawid", "is-indexed", "ubo-pull", "spills",
};
static const char *const unit_flag_names[] = {
   "fp-alt", "spf", "enable", "wm8", "wm16", "wm32", "kill",
   "computed-depth", "src-depth", "early-depth", "depth-offset",
   "guardband", "vp-xy", "vp-z", "api-d3d", "neg-w", "vp-transform",
   "scissor", "front-ccw",
};
/* Bits 1 and 3 are switches of earlier builds. */
static const char *const debug_names[] = {
   "nostatecache", "noprogcache", "forcereloc", "nobindcache", NULL, NULL,
   NULL, NULL, "linearscanout", "capture", "noidivlower", "nofpowlower",
   "cubesoft", "nocubelayout",
};

static void
print_head(const struct g4c_head *h)
{
   printf("HEAD  format %u.%u  pci 0x%04x  verx10 %u  draw %u  view %u\n",
          h->format_major, h->format_minor, h->pci_id, h->verx10, h->seq,
          h->view);
   printf("      flags ");
   print_flags(h->draw_flags, draw_flag_names, ARRAY_SIZE(draw_flag_names));
   printf("  G4VK_DEBUG ");
   print_flags(h->g4vk_debug, debug_names, ARRAY_SIZE(debug_names));
   printf("\n      build-id ");
   for (uint32_t i = 0; i < h->build_id_size; i++)
      printf("%02x", h->build_id[i]);
   printf("  mesa %.*s\n", (int)sizeof(h->mesa_version), h->mesa_version);
}

static void
print_vue_map(const struct g4c_file *f, const struct g4c_kern *k)
{
   const int8_t *s2v = g4c_range(f, k, k->vue_slot_to_varying_offset,
                                 k->vue_slot_to_varying_count);
   printf("      vue map: slots_valid 0x%08x%08x layout %u num_slots %u:",
          k->vue_slots_valid_hi, k->vue_slots_valid_lo, k->vue_layout,
          k->vue_num_slots);
   for (uint32_t i = 0; s2v != NULL && i < k->vue_num_slots &&
                        i < k->vue_slot_to_varying_count; i++)
      printf(" %d", s2v[i]);
   printf("\n");
}

static void
print_kern(const struct g4c_file *f, const struct g4c_kern *k)
{
   const void *code = g4c_range(f, k, k->code_offset, k->code_size);
   const void *key = g4c_range(f, k, k->key_offset, k->key_size);
   printf("KERN  %s  code %u bytes (program_size %u) fnv1a64 %016" PRIx64
          "  key %u bytes fnv1a64 %016" PRIx64 "\n",
          g4_stage_name((enum g4_stage)k->stage), k->code_size,
          k->program_size, code ? fnv1a64(code, k->code_size) : 0,
          k->key_size, key ? fnv1a64(key, k->key_size) : 0);
   printf("      flags ");
   print_flags(k->flags, kern_flag_names, ARRAY_SIZE(kern_flag_names));
   printf("\n      grf_start %u curb_read_length %u urb_read_length %u "
          "total_grf %u scratch %u bt %u\n",
          k->dispatch_grf_start_reg, k->curb_read_length, k->urb_read_length,
          k->total_grf, k->total_scratch, k->binding_table_size);
   switch (k->stage) {
   case G4C_STAGE_FS: {
      printf("      grf_start_16 %u prog_offset_16 %u reg_blocks_8 %u "
             "reg_blocks_16 %u varyings %u computed_depth %u colors 0x%x\n"
             "      bary 0x%x flat 0x%x inputs 0x%08x%08x\n",
             k->dispatch_grf_start_reg_16, k->prog_offset_16, k->reg_blocks_8,
             k->reg_blocks_16, k->num_varying_inputs, k->computed_depth_mode,
             k->color_outputs_written, k->barycentric_interp_modes,
             k->flat_inputs, k->inputs_hi, k->inputs_lo);
      const int32_t *setup = g4c_range(f, k, k->urb_setup_offset,
                                       k->urb_setup_count * 4);
      printf("      urb_setup (slot:reg):");
      for (uint32_t i = 0; setup != NULL && i < k->urb_setup_count; i++) {
         if (setup[i] >= 0)
            printf(" %u:%d", i, setup[i]);
      }
      printf("\n");
      break;
   }
   case G4C_STAGE_VS:
      printf("      inputs_read 0x%08x%08x attr_slots %u clip 0x%x cull 0x%x "
             "urb_entry_size %u\n",
             k->inputs_read_hi, k->inputs_read_lo, k->nr_attribute_slots,
             k->clip_distance_mask, k->cull_distance_mask, k->urb_entry_size);
      break;
   case G4C_STAGE_CLIP:
      printf("      clip_mode %u\n", k->clip_mode);
      break;
   case G4C_STAGE_SF:
      printf("      urb_entry_size %u\n", k->urb_entry_size);
      break;
   }
   print_vue_map(f, k);
   const uint32_t *param = g4c_range(f, k, k->param_offset, k->nr_params * 4);
   if (param != NULL) {
      printf("      params (%u):\n", k->nr_params);
      dwdump("        ", param, k->nr_params);
   }
   if (key != NULL) {
      printf("      key:\n");
      hexdump("        ", key, k->key_size, 256);
   }
}

static void
print_unit(const struct g4c_unit *u)
{
   printf("UNIT  %s  flags ", g4_stage_name((enum g4_stage)u->stage));
   print_flags(u->flags, unit_flag_names, ARRAY_SIZE(unit_flag_names));
   printf("\n      grf %u grf_start %u curbe %u+%u urb %u+%u entries %u "
          "alloc %u threads %u bt %u samplers %u scratch %u\n",
          u->grf_count, u->dispatch_grf_start_reg, u->curbe_read_offset,
          u->curbe_read_length, u->urb_read_offset, u->urb_read_length,
          u->urb_entries, u->urb_entry_alloc_size, u->max_threads,
          u->binding_table_entries, u->sampler_count, u->scratch_per_thread);
   switch (u->stage) {
   case G4C_STAGE_FS:
      printf("      ksp0 SIMD%u depth_coef_offset %u iz_lookup 0x%x "
             "depth_offset %g/%g\n",
             u->ksp0_simd_width, u->depth_coef_urb_read_offset, u->iz_lookup,
             ufloat(u->depth_offset_constant), ufloat(u->depth_offset_scale));
      break;
   case G4C_STAGE_CLIP:
      printf("      clip_mode %u userclip 0x%x nr_userclip %u\n", u->clip_mode,
             u->userclip_enable_mask, u->nr_userclip);
      break;
   case G4C_STAGE_SF:
      printf("      cull %u provoking 0x%x line %g point %g bias %g,%g\n",
             u->cull_mode, u->provoking_vertex, ufloat(u->line_width),
             ufloat(u->point_width), ufloat(u->dest_origin_bias_x),
             ufloat(u->dest_origin_bias_y));
      break;
   }
}

static void
print_curb(const struct g4c_file *f, const struct g4c_curb *c)
{
   printf("CURB  %u registers: wm %u+%u clip %u+%u vs %u+%u\n", c->total_regs,
          c->wm_start, c->wm_regs, c->clip_start, c->clip_regs, c->vs_start,
          c->vs_regs);
   const uint32_t *d = g4c_range(f, c, c->data_offset, c->data_size);
   if (d != NULL)
      dwdump("      ", d, c->data_size / 4);
}

static void
print_vert(const struct g4c_file *f, const struct g4c_vert *v)
{
   printf("VERT  topology %u (hw 0x%x) vertices %u x %u instances, first %u, "
          "first instance %u, base %d, index size %u, restart %u\n",
          v->topology, v->hw_topology, v->vertex_count, v->instance_count,
          v->start_vertex, v->start_instance, v->base_vertex, v->index_size,
          v->primitive_restart);
   const struct g4c_vertex_element *e =
      g4c_range(f, v, v->elements_offset,
                v->num_elements * sizeof(struct g4c_vertex_element));
   for (uint32_t i = 0; e != NULL && i < v->num_elements; i++) {
      printf("      ve%u: vb %u valid %u isl %u pipe %u offset %u comp %u%u%u%u "
             "dst %u\n",
             i, e[i].buffer_index, e[i].valid, e[i].isl_format,
             e[i].pipe_format, e[i].source_offset, e[i].component[0],
             e[i].component[1], e[i].component[2], e[i].component[3],
             e[i].dest_offset);
   }
   const struct g4c_vertex_buffer *b =
      g4c_range(f, v, v->buffers_offset,
                v->num_buffers * sizeof(struct g4c_vertex_buffer));
   for (uint32_t i = 0; b != NULL && i < v->num_buffers; i++) {
      printf("      vb%u: pitch %u %s max_index %u data from byte %u, %u bytes\n",
             b[i].index, b[i].pitch, b[i].instanced ? "instance" : "vertex",
             b[i].max_index, b[i].base_offset, b[i].data_size);
      const void *d = g4c_range(f, v, b[i].data_offset, b[i].data_size);
      if (d != NULL)
         hexdump("        ", d, b[i].data_size, 64);
   }
   const void *idx = g4c_range(f, v, v->index_offset, v->index_data_size);
   if (idx != NULL) {
      printf("      indices (%u bytes):\n", v->index_data_size);
      hexdump("        ", idx, v->index_data_size, 64);
   }
}

static void
print_rast(const struct g4c_rast *r)
{
   printf("RAST  viewport %g,%g %gx%g depth %g..%g  scissor %d,%d %dx%d  "
          "drawrect %u,%u..%u,%u\n",
          ufloat(r->viewport[0]), ufloat(r->viewport[1]),
          ufloat(r->viewport[2]), ufloat(r->viewport[3]),
          ufloat(r->viewport[4]), ufloat(r->viewport[5]), r->scissor[0],
          r->scissor[1], r->scissor[2], r->scissor[3], r->draw_rect[0],
          r->draw_rect[1], r->draw_rect[2], r->draw_rect[3]);
   printf("      cull %u front %u polygon %u bias %u  depth test %u write %u "
          "op %u format %u  stencil %u  logic %u/%u  samples %u\n",
          r->cull_mode, r->front_face, r->polygon_mode, r->depth_bias_enable,
          r->depth_test, r->depth_write, r->depth_compare, r->depth_format,
          r->stencil_test, r->logic_op_enable, r->logic_op, r->samples);
   for (uint32_t i = 0; i < r->num_rt && i < G4C_MAX_RT; i++) {
      const struct g4c_rt *t = &r->rt[i];
      printf("      rt%u: vk format %u isl %u %ux%u samples %u mask 0x%x "
             "blend %u (%u,%u,%u / %u,%u,%u)\n",
             i, t->vk_format, t->isl_format, t->width, t->height, t->samples,
             t->write_mask, t->blend_enable, t->src_color, t->dst_color,
             t->color_op, t->src_alpha, t->dst_alpha, t->alpha_op);
   }
}

/* Disassembly of one program [start, end) of a kernel: P1's decoder if it
 * is there, else elk's.
 */
static void
disasm_range(const struct g4_kernel *k, bool decoded,
             const struct elk_isa_info *isa, const uint8_t *code,
             uint32_t start, uint32_t end)
{
   if (decoded) {
      for (unsigned i = 0; i < k->num_insns; i++) {
         const struct g4_insn *in = &k->insns[i];
         if (in->ip < start || in->ip >= end)
            continue;
         printf("        %04x: ", in->ip);
         fflush(stdout);
         if (g4_disasm_insn(stdout, k, i) < 0)
            printf("(undecodable)");
         printf("\n");
      }
      return;
   }
   fflush(stdout);
   elk_disassemble_with_labels(isa, code, (int)start, (int)end, stdout);
   fflush(stdout);
}

static void
print_disasm(const struct g4c_file *f, const struct g4c_kern *kc,
             const struct intel_device_info *devinfo,
             const struct elk_isa_info *isa)
{
   const uint8_t *code = g4c_range(f, kc, kc->code_offset, kc->code_size);
   if (code == NULL) {
      printf("      (no code)\n");
      return;
   }
   struct g4_kernel k;
   memset(&k, 0, sizeof(k));
   const enum g4_status s =
      g4c_decode_kernel(f, (enum g4_stage)kc->stage, devinfo, isa, &k);
   const bool decoded = s == G4_OK;
   printf("      disassembly (%s):\n",
          decoded ? "g4sim decoder" : "elk_disassemble_with_labels");
   /* The program proper (program_size), not the padding after it. */
   const uint32_t end = kc->program_size > 0 && kc->program_size <= kc->code_size ?
                        kc->program_size : kc->code_size;
   const bool two = kc->stage == G4C_STAGE_FS &&
                    (kc->flags & G4C_KERN_DISPATCH_16) &&
                    kc->prog_offset_16 > 0 && kc->prog_offset_16 < end;
   if (two) {
      printf("      SIMD8 program [0, 0x%x):\n", kc->prog_offset_16);
      disasm_range(&k, decoded, isa, code, 0, kc->prog_offset_16);
      printf("      SIMD16 program [0x%x, 0x%x):\n", kc->prog_offset_16, end);
      disasm_range(&k, decoded, isa, code, kc->prog_offset_16, end);
   } else {
      if (kc->stage == G4C_STAGE_FS)
         printf("      SIMD%u program:\n",
                (kc->flags & G4C_KERN_DISPATCH_8) ? 8 : 16);
      disasm_range(&k, decoded, isa, code, 0, end);
   }
   if (decoded)
      g4_kernel_finish(&k);
}

static int
info_one(const char *path, const struct intel_device_info *devinfo,
         const struct elk_isa_info *isa)
{
   struct g4c_file f;
   char err[640];
   const enum g4_status s = g4c_open(&f, path, err, sizeof(err));
   if (s != G4_OK) {
      fprintf(stderr, "g4sim info: %s (%s)\n", err, g4_status_name(s));
      return 2;
   }
   printf("== %s (%zu bytes, %u chunks)\n", path, f.size, f.num_chunks);
   print_head(f.head);
   for (unsigned st = 0; st < G4C_NUM_STAGES; st++) {
      if (f.unit[st] != NULL)
         print_unit(f.unit[st]);
   }
   if (f.curb != NULL)
      print_curb(&f, f.curb);
   if (f.vert != NULL)
      print_vert(&f, f.vert);
   else
      printf("VERT  absent%s\n",
             (f.head->draw_flags & G4C_DRAW_TRUNCATED) ? " (truncated)" : "");
   if (f.rast != NULL)
      print_rast(f.rast);
   if (f.note != NULL)
      printf("NOTE  %.*s\n", (int)f.note_size, f.note);
   for (unsigned i = 0; i < f.num_chunks; i++) {
      const uint32_t cc = f.chunk[i].fourcc;
      if (cc != G4C_CHUNK_HEAD && cc != G4C_CHUNK_KERN &&
          cc != G4C_CHUNK_UNIT && cc != G4C_CHUNK_CURB &&
          cc != G4C_CHUNK_VERT && cc != G4C_CHUNK_RAST &&
          cc != G4C_CHUNK_NOTE)
         printf("%.4s  %u bytes (not decoded)\n", (const char *)&cc,
                f.chunk[i].size);
   }
   for (unsigned st = 0; st < G4C_NUM_STAGES; st++) {
      if (f.kern[st] == NULL)
         continue;
      print_kern(&f, f.kern[st]);
      print_disasm(&f, f.kern[st], devinfo, isa);
   }
   g4c_close(&f);
   return 0;
}

int
g4sim_cmd_info(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: g4sim info <file.g4c>...\n");
      return 2;
   }
   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   if (g4_devinfo_init_g4x(&devinfo, &isa) != G4_OK) {
      fprintf(stderr, "g4sim info: no device info for 0x%x\n", G4SIM_PCI_ID);
      return 2;
   }
   int rc = 0;
   for (int i = 1; i < argc; i++) {
      const int r = info_one(argv[i], &devinfo, &isa);
      if (r > rc)
         rc = r;
   }
   return rc;
}
