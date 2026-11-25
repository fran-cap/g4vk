/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5.  Differential mode: compares two .g4rec files, one recorded
 * with the driver's caches on (A) and one with G4VK_DEBUG=nostatecache,
 * noprogcache,forcereloc,nobindcache (B) (docs/design/batch-validator.md
 * sections 4.4, 4.6 and 11).
 *
 * Matching: execbufs pair in file order when their event-type sequences
 * are equal (the key (stream, execbuf ordinal) is printed and must agree;
 * one execbuf per command-buffer segment in both runs, segments cut by
 * host operations only).  Within a pair, events pair by position, and the
 * components of two events by (component, sub).  A pair whose event
 * sequences differ is a STRUCTURE report; when the execbuf counts differ
 * the engine resynchronises on the nearest pair of execbufs with equal
 * event types and equal 3DPRIMITIVE dwords (within RESYNC_WINDOW) and
 * reports the execbufs it skipped as STRUCTURE.
 *
 * A DIFF names the component, both values (blobs decoded field by field
 * through the genxml tables; CURBE, kernels and stream data as a dword
 * diff), the packet that put the component in force in each run (packet
 * ordinal, exec object and offset, emitting site when annotated, the draw
 * ordinal at which it was emitted) and the flushes before the event.
 * Reports are grouped by (component, sub, site in A, site in B); the first
 * occurrence is printed in full with the number of occurrences.
 */

#include "g4val_priv.h"
#include "g4val_record.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "decoder/intel_decoder.h"
#include "util/hash_table.h"
#include "util/ralloc.h"

#define RESYNC_WINDOW 64
#define MAX_FIELD_LINES 24
#define MAX_HEX_LINES 8

struct diff_group {
   char *key;
   uint32_t count;
   uint64_t stream, seq_a, seq_b;
   uint32_t event_type, ordinal;
   uint32_t component, sub;
   struct g4val_rec_comp a, b;     /* kind ABSENT when missing */
   bool has_a, has_b;
   char *text;                     /* the full first report */
   uint64_t last_seq_a;
   uint32_t last_ordinal;
};

struct diff {
   void *mem;
   const struct g4val_rec_file *fa, *fb;
   struct g4val_spec *spec;
   FILE *out, *jsonl;
   struct g4val_diff_summary *sum;
   struct util_dynarray groups;     /* struct diff_group * */
   struct hash_table *by_key;
   struct hash_table_u64 *a2b, *b2a;   /* name + 1 */
   uint32_t structure;
   uint64_t occurrences;
   uint64_t events_compared;
   /* A's compared components by kind, and the unresolved ones by
    * component: an EQUAL that rests on INVALID components says little.
    */
   uint64_t kinds[G4VAL_RV_NULL + 1];
   uint64_t invalid_by_comp[G4VAL_RC_COUNT];
};

/* ------------------------------------------------------------------------
 * Text helpers
 * ------------------------------------------------------------------------ */

static void
json_str(FILE *f, const char *s)
{
   fputc('"', f);
   for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
      if (*p == '"' || *p == '\\')
         fprintf(f, "\\%c", *p);
      else if (*p == '\n')
         fputs("\\n", f);
      else if (*p < 0x20)
         fprintf(f, "\\u%04x", *p);
      else
         fputc(*p, f);
   }
   fputc('"', f);
}

static const char *
site_str(const struct g4val_rec_file *f, uint32_t site, char *buf, size_t n)
{
   if (site == UINT32_MAX || site >= f->site_count || f->sites[site].file == NULL)
      return NULL;
   snprintf(buf, n, "%s:%u %s", f->sites[site].file, f->sites[site].line,
            f->sites[site].func ? f->sites[site].func : "");
   return buf;
}

static const char *
kind_name(uint32_t kind)
{
   switch (kind) {
   case G4VAL_RV_ABSENT:  return "absent";
   case G4VAL_RV_INVALID: return "never sent / unresolved";
   case G4VAL_RV_HASH:    return "hash";
   case G4VAL_RV_REF:     return "object";
   case G4VAL_RV_INLINE:  return "value";
   case G4VAL_RV_NULL:    return "null / disabled";
   default:               return "?";
   }
}

static const char *
tiling_name(uint32_t t)
{
   return t == 1 ? "X" : t == 2 ? "Y" : "linear";
}

/* One line describing a component's value. */
static char *
value_str(void *mem, const struct g4val_rec_file *f, const struct g4val_rec_comp *c)
{
   char *s;
   switch (c->kind) {
   case G4VAL_RV_HASH: {
      const struct g4val_rec_blob_info *b = g4val_rec_blob(f, c->value);
      s = ralloc_asprintf(mem, "blob %016" PRIx64 " (%u bytes)", c->value, b ? b->len : 0);
      break;
   }
   case G4VAL_RV_REF: {
      const struct g4val_rec_name *n = g4val_rec_name_get(f, (uint32_t)c->value);
      if (n != NULL)
         s = ralloc_asprintf(mem, "object n%u + 0x%x (%" PRIu64 " bytes, %s, stride %u, "
                             "contents %016" PRIx64 ")", (uint32_t)c->value, c->offset,
                             n->size, tiling_name(n->tiling), n->stride, n->content);
      else
         s = ralloc_asprintf(mem, "object n%u + 0x%x", (uint32_t)c->value, c->offset);
      break;
   }
   case G4VAL_RV_INLINE:
      s = ralloc_asprintf(mem, "0x%" PRIx64, c->value);
      break;
   default:
      s = ralloc_strdup(mem, kind_name(c->kind));
      break;
   }
   if (c->flags & G4VAL_RC_F_UNSTORED)
      ralloc_strcat(&s, " [contents not captured]");
   if (c->flags & G4VAL_RC_F_PARTIAL)
      ralloc_strcat(&s, " [extent: lower bound]");
   return s;
}

static char *
where_str(void *mem, const struct g4val_rec_file *f, const struct g4val_rec_comp *c)
{
   if (c->seq == UINT32_MAX)
      return ralloc_strdup(mem, "no packet in this execbuf");
   char site[512];
   const char *st = site_str(f, c->site, site, sizeof(site));
   return ralloc_asprintf(mem, "packet %u (object %u + 0x%x), before draw %u%s%s", c->seq,
                          c->pkt_bo, c->pkt_offset, c->age, st ? ", " : "", st ? st : "");
}

/* ------------------------------------------------------------------------
 * Field decode
 * ------------------------------------------------------------------------ */

/* The genxml group a component's blob is laid out as (dwords from 0), and
 * where the next group starts (URB: URB_FENCE then CS_URB_STATE; samplers:
 * SAMPLER_STATE then the border colour hash).
 */
static const struct intel_group *
component_group(const struct g4val_spec *spec, uint32_t component,
                const uint32_t *dw, uint32_t ndw)
{
   switch (component) {
   case G4VAL_RC_PRIM:                return spec->cmd_group[G4VAL_CMD_3DPRIMITIVE];
   case G4VAL_RC_SIP:                 return spec->cmd_group[G4VAL_CMD_STATE_SIP];
   case G4VAL_RC_AA_LINE:             return spec->cmd_group[G4VAL_CMD_3DSTATE_AA_LINE_PARAMETERS];
   case G4VAL_RC_POLY_STIPPLE_OFFSET: return spec->cmd_group[G4VAL_CMD_3DSTATE_POLY_STIPPLE_OFFSET];
   case G4VAL_RC_VF_STATISTICS:       return spec->cmd_group[G4VAL_CMD_3DSTATE_VF_STATISTICS];
   case G4VAL_RC_URB:                 return spec->cmd_group[G4VAL_CMD_URB_FENCE];
   case G4VAL_RC_UNIT_VS:             return spec->struct_group[G4VAL_STRUCT_VS_STATE];
   case G4VAL_RC_UNIT_GS:             return spec->struct_group[G4VAL_STRUCT_GS_STATE];
   case G4VAL_RC_UNIT_CLIP:           return spec->struct_group[G4VAL_STRUCT_CLIP_STATE];
   case G4VAL_RC_UNIT_SF:             return spec->struct_group[G4VAL_STRUCT_SF_STATE];
   case G4VAL_RC_UNIT_WM:             return spec->struct_group[G4VAL_STRUCT_WM_STATE];
   case G4VAL_RC_UNIT_CC:             return spec->struct_group[G4VAL_STRUCT_COLOR_CALC_STATE];
   case G4VAL_RC_SAMPLER_VS:
   case G4VAL_RC_SAMPLER_PS:          return spec->struct_group[G4VAL_STRUCT_SAMPLER_STATE];
   case G4VAL_RC_SF_VIEWPORT:         return spec->struct_group[G4VAL_STRUCT_SF_VIEWPORT];
   case G4VAL_RC_CLIP_VIEWPORT:       return spec->struct_group[G4VAL_STRUCT_CLIP_VIEWPORT];
   case G4VAL_RC_CC_VIEWPORT:         return spec->struct_group[G4VAL_STRUCT_CC_VIEWPORT];
   case G4VAL_RC_BT_VS:
   case G4VAL_RC_BT_PS:               return spec->struct_group[G4VAL_STRUCT_RENDER_SURFACE_STATE];
   case G4VAL_RC_DEPTH_BUFFER:        return spec->cmd_group[G4VAL_CMD_3DSTATE_DEPTH_BUFFER];
   case G4VAL_RC_DRAWING_RECT:        return spec->cmd_group[G4VAL_CMD_3DSTATE_DRAWING_RECTANGLE];
   case G4VAL_RC_VE:                  return spec->struct_group[G4VAL_STRUCT_VERTEX_ELEMENT_STATE];
   case G4VAL_RC_VB:                  return spec->struct_group[G4VAL_STRUCT_VERTEX_BUFFER_STATE];
   case G4VAL_RC_IB:                  return spec->cmd_group[G4VAL_CMD_3DSTATE_INDEX_BUFFER];
   case G4VAL_RC_POSTSYNC_OP:         return spec->cmd_group[G4VAL_CMD_PIPE_CONTROL];
   case G4VAL_RC_BLT_OP: {
      if (ndw == 0)
         return NULL;
      struct g4val_decoded d;
      g4val_spec_decode(spec, dw, ndw, &d);
      return d.group;
   }
   default:
      return NULL;
   }
}

/* Prints the fields of @g at dword @at that differ between @a and @b;
 * returns the lines printed.
 */
static uint32_t
diff_fields(FILE *o, const struct intel_group *g, const uint32_t *a, const uint32_t *b,
            const char *prefix, uint32_t budget)
{
   /* Zero-padded copies: the iterator may read the whole group. */
   uint32_t pa[64] = { 0 }, pb[64] = { 0 };
   const uint32_t len = MIN2(MAX2(g->dw_length, 1), 64);
   memcpy(pa, a, 4 * len);
   memcpy(pb, b, 4 * len);
   struct intel_field_iterator ia, ib;
   intel_field_iterator_init(&ia, g, pa, 0, false);
   intel_field_iterator_init(&ib, g, pb, 0, false);
   uint32_t lines = 0;
   while (intel_field_iterator_next(&ia)) {
      if (!intel_field_iterator_next(&ib))
         break;
      if (strcmp(ia.value, ib.value) == 0 && ia.raw_value == ib.raw_value)
         continue;
      if (lines < budget)
         fprintf(o, "   %s%-36s %s | %s\n", prefix, ia.name, ia.value, ib.value);
      lines++;
   }
   return lines;
}

static void
diff_hex(FILE *o, const struct g4val_rec_blob_info *a, const struct g4val_rec_blob_info *b)
{
   if (a->len != b->len)
      fprintf(o, "   length %u | %u bytes\n", a->len, b->len);
   const uint32_t n = MIN2(a->len, b->len) / 4;
   uint32_t shown = 0, total = 0;
   for (uint32_t i = 0; i < n; i++) {
      uint32_t x, y;
      memcpy(&x, a->data + 4 * i, 4);
      memcpy(&y, b->data + 4 * i, 4);
      if (x == y)
         continue;
      total++;
      if (shown++ < MAX_HEX_LINES)
         fprintf(o, "   +0x%04x  %08x | %08x\n", 4 * i, x, y);
   }
   if (total > MAX_HEX_LINES)
      fprintf(o, "   ... %u differing dwords\n", total);
}

static void
decode_pair(struct diff *df, FILE *o, uint32_t component, const struct g4val_rec_comp *ca,
            const struct g4val_rec_comp *cb)
{
   if (ca == NULL || cb == NULL || ca->kind != G4VAL_RV_HASH || cb->kind != G4VAL_RV_HASH)
      return;
   const struct g4val_rec_blob_info *a = g4val_rec_blob(df->fa, ca->value);
   const struct g4val_rec_blob_info *b = g4val_rec_blob(df->fb, cb->value);
   if (a == NULL || b == NULL) {
      fprintf(o, "   (blob missing from a record file)\n");
      return;
   }
   if (component == G4VAL_RC_CONSTANT_COLOR && a->len == 16 && b->len == 16) {
      float x[4], y[4];
      memcpy(x, a->data, 16);
      memcpy(y, b->data, 16);
      fprintf(o, "   %-38s %g %g %g %g | %g %g %g %g\n", "Blend Constant Color RGBA",
              x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
      return;
   }
   const uint32_t *da = (const uint32_t *)a->data, *db = (const uint32_t *)b->data;
   const uint32_t na = a->len / 4, nb = b->len / 4;
   const struct intel_group *g = df->spec ? component_group(df->spec, component, da, na) : NULL;
   if (g == NULL || na != nb) {
      diff_hex(o, a, b);
      return;
   }
   const uint32_t glen = MAX2(g->dw_length, 1);
   uint32_t lines = 0;
   if (component == G4VAL_RC_VE || component == G4VAL_RC_VB) {
      /* Arrays of elements. */
      for (uint32_t at = 0; at + glen <= na; at += glen) {
         char prefix[32];
         snprintf(prefix, sizeof(prefix), "[%u] ", at / glen);
         lines += diff_fields(o, g, da + at, db + at, prefix, MAX_FIELD_LINES - MIN2(lines, MAX_FIELD_LINES));
      }
   } else {
      lines += diff_fields(o, g, da, db, "", MAX_FIELD_LINES);
   }
   if (component == G4VAL_RC_URB && na >= 5) {
      lines += diff_fields(o, df->spec->cmd_group[G4VAL_CMD_CS_URB_STATE], da + 3, db + 3,
                           "CS_URB_STATE ", MAX_FIELD_LINES);
   }
   if (component == G4VAL_RC_IB && na >= 4 && da[3] != db[3]) {
      fprintf(o, "   %-38s %u | %u\n", "Buffer length - 1 (bytes)", da[3], db[3]);
      lines++;
   }
   if ((component == G4VAL_RC_SAMPLER_VS || component == G4VAL_RC_SAMPLER_PS) && na >= 6) {
      const uint64_t ha = da[4] | (uint64_t)da[5] << 32, hb = db[4] | (uint64_t)db[5] << 32;
      if (ha != hb) {
         const struct g4val_rec_blob_info *ba = g4val_rec_blob(df->fa, ha);
         const struct g4val_rec_blob_info *bb = g4val_rec_blob(df->fb, hb);
         fprintf(o, "   %-38s %016" PRIx64 " | %016" PRIx64 "\n", "border colour", ha, hb);
         lines++;
         if (ba != NULL && bb != NULL && ba->len == bb->len)
            lines += diff_fields(o, df->spec->struct_group[G4VAL_STRUCT_SAMPLER_BORDER_COLOR_STATE],
                                 (const uint32_t *)ba->data, (const uint32_t *)bb->data,
                                 "border ", MAX_FIELD_LINES);
      }
   }
   if (lines > MAX_FIELD_LINES)
      fprintf(o, "   ... %u differing fields\n", lines);
   if (lines == 0)
      diff_hex(o, a, b);
}

/* ------------------------------------------------------------------------
 * Comparison
 * ------------------------------------------------------------------------ */

/* Object names are compared as a bijection built while comparing: the
 * first time A's name x meets B's name y they are paired if their
 * definitions agree (size, tiling, stride, contents at first reference),
 * and from then on x must always meet y.  Equal streams name objects
 * identically anyway; the bijection keeps one dropped or extra event from
 * shifting every later name.
 */
static bool
names_match(struct diff *df, uint32_t x, uint32_t y)
{
   void *bx = _mesa_hash_table_u64_search(df->a2b, x);
   void *ay = _mesa_hash_table_u64_search(df->b2a, y);
   if (bx != NULL || ay != NULL)
      return bx == (void *)(uintptr_t)(y + 1) && ay == (void *)(uintptr_t)(x + 1);
   const struct g4val_rec_name *na = g4val_rec_name_get(df->fa, x);
   const struct g4val_rec_name *nb = g4val_rec_name_get(df->fb, y);
   if (na == NULL || nb == NULL || na->size != nb->size || na->tiling != nb->tiling ||
       na->stride != nb->stride || na->content != nb->content)
      return false;
   _mesa_hash_table_u64_insert(df->a2b, x, (void *)(uintptr_t)(y + 1));
   _mesa_hash_table_u64_insert(df->b2a, y, (void *)(uintptr_t)(x + 1));
   return true;
}

static bool
comp_equal(struct diff *df, const struct g4val_rec_comp *a, const struct g4val_rec_comp *b)
{
   if (a->kind != b->kind)
      return false;
   switch (a->kind) {
   case G4VAL_RV_HASH:
   case G4VAL_RV_INLINE:
      return a->value == b->value;
   case G4VAL_RV_REF:
      return a->offset == b->offset &&
             names_match(df, (uint32_t)a->value, (uint32_t)b->value);
   default:
      return true;
   }
}

static const struct g4val_rec_comp *
find_comp(const struct g4val_rec_event *e, uint32_t component, uint32_t sub)
{
   for (uint32_t i = 0; i < e->hdr.comp_count; i++) {
      if (e->comps[i].component == component && e->comps[i].sub == sub)
         return &e->comps[i];
   }
   return NULL;
}

static const char *
flush_str(char *buf, size_t n, const struct g4val_rec_event *e)
{
   const struct g4val_rec_comp *c = find_comp(e, G4VAL_RC_FLUSH_BITS, 0);
   if (c == NULL) {
      snprintf(buf, n, "?");
      return buf;
   }
   snprintf(buf, n, "%s%s%s%s%s", c->value & 1 ? "render-flush " : "",
            c->value & 2 ? "texture-invalidate " : "", c->value & 4 ? "state-invalidate " : "",
            c->value & 8 ? "STATE_BASE_ADDRESS " : "", c->value ? "" : "none");
   return buf;
}

static void
event_location(char *buf, size_t n, const struct g4val_rec_file *f, const struct g4val_rec_event *e)
{
   char site[512];
   const char *st = site_str(f, e->hdr.site, site, sizeof(site));
   if (e->hdr.seq == UINT32_MAX)
      snprintf(buf, n, "skipped placeholder at object %u + 0x%x", e->hdr.bo, e->hdr.offset);
   else
      snprintf(buf, n, "packet %u (object %u + 0x%x)%s%s", e->hdr.seq, e->hdr.bo,
               e->hdr.offset, st ? " " : "", st ? st : "");
}

static void
report_diff(struct diff *df, const struct g4val_rec_execbuf *xa, const struct g4val_rec_execbuf *xb,
            const struct g4val_rec_event *ea, const struct g4val_rec_event *eb,
            uint32_t component, uint32_t sub, const struct g4val_rec_comp *ca,
            const struct g4val_rec_comp *cb)
{
   df->occurrences++;
   const uint32_t site_a = ca ? ca->site : UINT32_MAX, site_b = cb ? cb->site : UINT32_MAX;
   char sa[512] = "", sb[512] = "";
   site_str(df->fa, site_a, sa, sizeof(sa));
   site_str(df->fb, site_b, sb, sizeof(sb));
   char *key = ralloc_asprintf(df->mem, "%u|%u|%u|%s|%s", ea->hdr.type, component, sub, sa, sb);
   struct hash_entry *he = _mesa_hash_table_search(df->by_key, key);
   if (he != NULL) {
      struct diff_group *g = he->data;
      g->count++;
      g->last_seq_a = xa->hdr.seq;
      g->last_ordinal = ea->hdr.ordinal;
      ralloc_free(key);
      return;
   }
   struct diff_group *g = rzalloc(df->mem, struct diff_group);
   g->key = key;
   g->count = 1;
   g->stream = xa->hdr.stream;
   g->seq_a = g->last_seq_a = xa->hdr.seq;
   g->seq_b = xb->hdr.seq;
   g->event_type = ea->hdr.type;
   g->ordinal = g->last_ordinal = ea->hdr.ordinal;
   g->component = component;
   g->sub = sub;
   g->has_a = ca != NULL;
   g->has_b = cb != NULL;
   if (ca)
      g->a = *ca;
   if (cb)
      g->b = *cb;
   _mesa_hash_table_insert(df->by_key, key, g);
   util_dynarray_append(&df->groups, g);

   /* The full report of the first occurrence. */
   char *buf = NULL;
   size_t len = 0;
   FILE *o = open_memstream(&buf, &len);
   if (o == NULL)
      return;
   char la[640], lb[640], fa[96], fb[96];
   event_location(la, sizeof(la), df->fa, ea);
   event_location(lb, sizeof(lb), df->fb, eb);
   fprintf(o, "DIFF stream %" PRIu64 "  execbuf %" PRIu64 "  %s %u\n", xa->hdr.stream,
           xa->hdr.seq, g4val_rec_event_name(ea->hdr.type), ea->hdr.ordinal);
   if (xb->hdr.seq != xa->hdr.seq || xb->hdr.stream != xa->hdr.stream)
      fprintf(o, "  (B: stream %" PRIu64 " execbuf %" PRIu64 ")\n", xb->hdr.stream, xb->hdr.seq);
   fprintf(o, "  at         A %s\n             B %s\n", la, lb);
   if (sub != 0 || component == G4VAL_RC_BT_PS || component == G4VAL_RC_BT_VS ||
       component == G4VAL_RC_SAMPLER_PS || component == G4VAL_RC_SAMPLER_VS ||
       component == G4VAL_RC_VB || component == G4VAL_RC_VB_BO ||
       component == G4VAL_RC_SURFACE_BO_PS || component == G4VAL_RC_SURFACE_BO_VS ||
       component == G4VAL_RC_KERNEL || component == G4VAL_RC_SCRATCH)
      fprintf(o, "  component  %s [%u]\n", g4val_rec_component_name(component), sub);
   else
      fprintf(o, "  component  %s\n", g4val_rec_component_name(component));
   fprintf(o, "  A (cached)   %s\n", ca ? value_str(df->mem, df->fa, ca) : "not recorded (not relevant)");
   if (ca)
      fprintf(o, "               emitted by %s\n", where_str(df->mem, df->fa, ca));
   fprintf(o, "  B (uncached) %s\n", cb ? value_str(df->mem, df->fb, cb) : "not recorded (not relevant)");
   if (cb)
      fprintf(o, "               emitted by %s\n", where_str(df->mem, df->fb, cb));
   if (ea->hdr.sba_seq != UINT32_MAX || eb->hdr.sba_seq != UINT32_MAX)
      fprintf(o, "  STATE_BASE_ADDRESS in force: A packet %d, B packet %d\n",
              ea->hdr.sba_seq == UINT32_MAX ? -1 : (int)ea->hdr.sba_seq,
              eb->hdr.sba_seq == UINT32_MAX ? -1 : (int)eb->hdr.sba_seq);
   fprintf(o, "  flushes before the event: A %s| B %s\n", flush_str(fa, sizeof(fa), ea),
           flush_str(fb, sizeof(fb), eb));
   if (ca && cb && ca->kind == G4VAL_RV_HASH && cb->kind == G4VAL_RV_HASH) {
      fprintf(o, "  fields (A | B)\n");
      decode_pair(df, o, component, ca, cb);
   }
   fclose(o);
   g->text = ralloc_strdup(df->mem, buf);
   free(buf);
}

static void
report_structure(struct diff *df, const struct g4val_rec_execbuf *xa,
                 const struct g4val_rec_execbuf *xb, const char *why)
{
   df->structure++;
   char *sa = ralloc_strdup(df->mem, "");
   char *sb = ralloc_strdup(df->mem, "");
   for (int side = 0; side < 2; side++) {
      const struct g4val_rec_execbuf *x = side ? xb : xa;
      char **s = side ? &sb : &sa;
      if (x == NULL) {
         ralloc_strcat(s, "(none)");
         continue;
      }
      uint32_t run = 0, type = 0;
      for (uint32_t i = 0; i <= x->event_count; i++) {
         const uint32_t t = i < x->event_count ? x->events[i].hdr.type : 0;
         if (i < x->event_count && t == type) {
            run++;
            continue;
         }
         if (run > 0)
            ralloc_asprintf_append(s, "%s%s x%u", **s ? ", " : "", g4val_rec_event_name(type), run);
         type = t;
         run = 1;
      }
      if (x->event_count == 0)
         ralloc_strcat(s, "no events");
   }
   fprintf(df->out, "STRUCTURE %s\n", why);
   if (xa != NULL)
      fprintf(df->out, "  A stream %" PRIu64 " execbuf %" PRIu64 " (%u packets): %s\n",
              xa->hdr.stream, xa->hdr.seq, xa->hdr.packets, sa);
   else
      fprintf(df->out, "  A -\n");
   if (xb != NULL)
      fprintf(df->out, "  B stream %" PRIu64 " execbuf %" PRIu64 " (%u packets): %s\n",
              xb->hdr.stream, xb->hdr.seq, xb->hdr.packets, sb);
   else
      fprintf(df->out, "  B -\n");
   if (df->jsonl != NULL) {
      fprintf(df->jsonl, "{\"type\":\"STRUCTURE\",\"reason\":");
      json_str(df->jsonl, why);
      if (xa)
         fprintf(df->jsonl, ",\"stream\":%" PRIu64 ",\"execbuf_a\":%" PRIu64, xa->hdr.stream, xa->hdr.seq);
      if (xb)
         fprintf(df->jsonl, ",\"execbuf_b\":%" PRIu64, xb->hdr.seq);
      fprintf(df->jsonl, ",\"a\":");
      json_str(df->jsonl, sa);
      fprintf(df->jsonl, ",\"b\":");
      json_str(df->jsonl, sb);
      fprintf(df->jsonl, "}\n");
   }
}

static bool
same_types(const struct g4val_rec_execbuf *a, const struct g4val_rec_execbuf *b)
{
   if (a->event_count != b->event_count)
      return false;
   for (uint32_t i = 0; i < a->event_count; i++) {
      if (a->events[i].hdr.type != b->events[i].hdr.type)
         return false;
   }
   return true;
}

/* Resynchronisation signature: event types and 3DPRIMITIVE dwords. */
static bool
same_signature(const struct g4val_rec_execbuf *a, const struct g4val_rec_execbuf *b)
{
   if (!same_types(a, b))
      return false;
   for (uint32_t i = 0; i < a->event_count; i++) {
      const struct g4val_rec_comp *pa = find_comp(&a->events[i], G4VAL_RC_PRIM, 0);
      const struct g4val_rec_comp *pb = find_comp(&b->events[i], G4VAL_RC_PRIM, 0);
      if ((pa == NULL) != (pb == NULL))
         return false;
      if (pa != NULL && (pa->kind != pb->kind || pa->value != pb->value))
         return false;
   }
   return true;
}

static void
compare_exec(struct diff *df, const struct g4val_rec_execbuf *xa, const struct g4val_rec_execbuf *xb)
{
   for (uint32_t e = 0; e < xa->event_count; e++) {
      const struct g4val_rec_event *ea = &xa->events[e], *eb = &xb->events[e];
      df->events_compared++;
      if (ea->hdr.type == G4VAL_REC_DRAW)
         df->sum->draws_compared++;
      for (uint32_t i = 0; i < ea->hdr.comp_count; i++) {
         const struct g4val_rec_comp *ca = &ea->comps[i];
         if (ca->flags & G4VAL_RC_F_INFO)
            continue;
         if (ca->kind <= G4VAL_RV_NULL)
            df->kinds[ca->kind]++;
         if (ca->kind == G4VAL_RV_INVALID && ca->component < G4VAL_RC_COUNT)
            df->invalid_by_comp[ca->component]++;
         const struct g4val_rec_comp *cb = find_comp(eb, ca->component, ca->sub);
         if (cb == NULL || !comp_equal(df, ca, cb))
            report_diff(df, xa, xb, ea, eb, ca->component, ca->sub, ca, cb);
      }
      for (uint32_t i = 0; i < eb->hdr.comp_count; i++) {
         const struct g4val_rec_comp *cb = &eb->comps[i];
         if (cb->flags & G4VAL_RC_F_INFO)
            continue;
         if (find_comp(ea, cb->component, cb->sub) == NULL)
            report_diff(df, xa, xb, ea, eb, cb->component, cb->sub, NULL, cb);
      }
   }
}

static void
json_comp(FILE *j, const char *side, const struct g4val_rec_file *f, const struct g4val_rec_comp *c,
          bool has)
{
   fprintf(j, ",\"%s\":", side);
   if (!has) {
      fputs("null", j);
      return;
   }
   char site[512];
   const char *st = site_str(f, c->site, site, sizeof(site));
   fprintf(j, "{\"kind\":\"%s\",\"value\":\"0x%" PRIx64 "\",\"offset\":%u,\"seq\":%d,"
           "\"bo\":%d,\"pkt_offset\":%u,\"age\":%d,\"site\":",
           kind_name(c->kind), c->value, c->offset,
           c->seq == UINT32_MAX ? -1 : (int)c->seq, c->pkt_bo == UINT32_MAX ? -1 : (int)c->pkt_bo,
           c->pkt_offset, c->age == UINT32_MAX ? -1 : (int)c->age);
   if (st)
      json_str(j, st);
   else
      fputs("null", j);
   fputc('}', j);
}

int
g4val_diff_files(const char *path_a, const char *path_b, FILE *out,
                 FILE *jsonl, struct g4val_diff_summary *summary)
{
   struct g4val_diff_summary local;
   if (summary == NULL)
      summary = &local;
   memset(summary, 0, sizeof(*summary));

   void *mem = ralloc_context(NULL);
   struct g4val_rec_file *fa = NULL, *fb = NULL;
   int ret = g4val_record_read_file(path_a, mem, &fa);
   if (ret != G4VAL_OK) {
      fprintf(out, "diff: %s: %s\n", path_a, g4val_status_string(ret));
      ralloc_free(mem);
      return ret;
   }
   ret = g4val_record_read_file(path_b, mem, &fb);
   if (ret != G4VAL_OK) {
      fprintf(out, "diff: %s: %s\n", path_b, g4val_status_string(ret));
      ralloc_free(mem);
      return ret;
   }

   struct diff df = {
      .mem = mem, .fa = fa, .fb = fb, .out = out, .jsonl = jsonl, .sum = summary,
   };
   char err[256] = "";
   df.spec = g4val_spec_load(fa->pci_id, err, sizeof(err));
   if (df.spec == NULL)
      fprintf(out, "diff: no genxml for 0x%04x (%s): blobs shown as dwords\n", fa->pci_id, err);
   util_dynarray_init(&df.groups, mem);
   df.by_key = _mesa_hash_table_create(mem, _mesa_hash_string, _mesa_key_string_equal);
   df.a2b = _mesa_hash_table_u64_create(mem);
   df.b2a = _mesa_hash_table_u64_create(mem);

   summary->execbufs_a = fa->exec_count;
   summary->execbufs_b = fb->exec_count;
   fprintf(out, "diff: A %s (G4VK_DEBUG \"%s\"): %u execbufs, %" PRIu64 " draws, %" PRIu64
           " BLTs, %" PRIu64 " post-syncs\n", path_a, fa->debug, fa->exec_count, fa->draws,
           fa->blts, fa->postsyncs);
   fprintf(out, "diff: B %s (G4VK_DEBUG \"%s\"): %u execbufs, %" PRIu64 " draws, %" PRIu64
           " BLTs, %" PRIu64 " post-syncs\n", path_b, fb->debug, fb->exec_count, fb->draws,
           fb->blts, fb->postsyncs);

   uint32_t i = 0, j = 0;
   while (i < fa->exec_count && j < fb->exec_count) {
      const struct g4val_rec_execbuf *xa = &fa->execs[i], *xb = &fb->execs[j];
      if (same_types(xa, xb)) {
         /* Keys that differ after a resynchronisation are shown in each
          * DIFF header ("B: stream s execbuf q").
          */
         compare_exec(&df, xa, xb);
         i++;
         j++;
         continue;
      }
      /* Nearest pair with equal signatures, preferring one whose keys
       * (stream, execbuf ordinal) agree too: a workload that repeats
       * identical execbufs matches anywhere by content alone.
       */
      uint32_t best_i = UINT32_MAX, best_j = UINT32_MAX;
      for (int pass = 0; pass < 2 && best_i == UINT32_MAX; pass++) {
         for (uint32_t s = 1; s <= RESYNC_WINDOW && best_i == UINT32_MAX; s++) {
            for (uint32_t di = 0; di <= s; di++) {
               const uint32_t dj = s - di;
               if (i + di >= fa->exec_count || j + dj >= fb->exec_count)
                  continue;
               const struct g4val_rec_execbuf *ya = &fa->execs[i + di];
               const struct g4val_rec_execbuf *yb = &fb->execs[j + dj];
               if (pass == 0 && (ya->hdr.stream != yb->hdr.stream || ya->hdr.seq != yb->hdr.seq))
                  continue;
               if (same_signature(ya, yb)) {
                  best_i = i + di;
                  best_j = j + dj;
                  break;
               }
            }
         }
      }
      if (best_i == UINT32_MAX) {
         report_structure(&df, xa, xb, "event sequences differ");
         i++;
         j++;
         continue;
      }
      while (i < best_i && j < best_j) {
         report_structure(&df, &fa->execs[i], &fb->execs[j], "event sequences differ");
         i++;
         j++;
      }
      while (i < best_i)
         report_structure(&df, &fa->execs[i++], NULL, "execbuf only in A");
      while (j < best_j)
         report_structure(&df, NULL, &fb->execs[j++], "execbuf only in B");
   }
   while (i < fa->exec_count)
      report_structure(&df, &fa->execs[i++], NULL, "execbuf only in A");
   while (j < fb->exec_count)
      report_structure(&df, NULL, &fb->execs[j++], "execbuf only in B");

   /* DIFF groups in the order of their first occurrence. */
   util_dynarray_foreach(&df.groups, struct diff_group *, gp) {
      const struct diff_group *g = *gp;
      fputs(g->text ? g->text : "DIFF\n", out);
      if (g->count > 1)
         fprintf(out, "  %u occurrences with this component and these sites, the last "
                 "at execbuf %" PRIu64 " %s %u\n", g->count, g->last_seq_a,
                 g4val_rec_event_name(g->event_type), g->last_ordinal);
      if (jsonl != NULL) {
         fprintf(jsonl, "{\"type\":\"DIFF\",\"stream\":%" PRIu64 ",\"execbuf\":%" PRIu64
                 ",\"event\":\"%s\",\"ordinal\":%u,\"component\":", g->stream, g->seq_a,
                 g4val_rec_event_name(g->event_type), g->ordinal);
         json_str(jsonl, g4val_rec_component_name(g->component));
         fprintf(jsonl, ",\"sub\":%u,\"count\":%u", g->sub, g->count);
         json_comp(jsonl, "a", fa, &g->a, g->has_a);
         json_comp(jsonl, "b", fb, &g->b, g->has_b);
         fprintf(jsonl, "}\n");
      }
   }

   fprintf(out, "diff: A components compared: %" PRIu64 " hashed, %" PRIu64 " objects, %" PRIu64
           " values, %" PRIu64 " null/disabled, %" PRIu64 " never sent/unresolved",
           df.kinds[G4VAL_RV_HASH], df.kinds[G4VAL_RV_REF], df.kinds[G4VAL_RV_INLINE],
           df.kinds[G4VAL_RV_NULL], df.kinds[G4VAL_RV_INVALID]);
   const char *sep = " (";
   for (uint32_t c = 0; c < G4VAL_RC_COUNT; c++) {
      if (df.invalid_by_comp[c] == 0)
         continue;
      fprintf(out, "%s%s %" PRIu64, sep, g4val_rec_component_name(c), df.invalid_by_comp[c]);
      sep = ", ";
   }
   fprintf(out, "%s\n", sep[0] == ',' ? ")" : "");

   summary->diff_groups = util_dynarray_num_elements(&df.groups, struct diff_group *);
   summary->structure = df.structure;
   fprintf(out, "diff: %u draws and %" PRIu64 " events compared; %u DIFF group%s (%" PRIu64
           " occurrences), %u STRUCTURE\n", summary->draws_compared, df.events_compared,
           summary->diff_groups, summary->diff_groups == 1 ? "" : "s", df.occurrences,
           summary->structure);
   const int result = summary->diff_groups != 0 || summary->structure != 0 ? 1 : 0;
   g4val_spec_destroy(df.spec);
   ralloc_free(mem);
   return result;
}
