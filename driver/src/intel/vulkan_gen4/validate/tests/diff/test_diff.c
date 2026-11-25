/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5.  Records and the differential mode on the golden execbuf
 * (docs/design/batch-validator.md section 6, acceptance P5, and 11):
 *
 *    placement     the golden stream built at other addresses, object
 *                  spacing and state offsets records equal (annotated and
 *                  not)
 *    roundtrip     a record file reads back with the events and components
 *                  the canonicaliser wrote
 *    unit          one WM_STATE field changed: one DIFF, WM_STATE, decoded
 *    texture       the texture's SURFACE_STATE points at another object of
 *                  the same size and layout: DIFF on PS surface memory [1]
 *    sampler       one SAMPLER_STATE field: DIFF on PS sampler [0]
 *    curbe         one CURBE dword: DIFF on the CURBE
 *    dropped       a 3DPRIMITIVE replaced by MI_NOOPs: STRUCTURE, the next
 *                  execbuf still compared
 *    missing       an execbuf missing in B: STRUCTURE
 *    relevance     state the hardware does not read (GS_STATE with GS
 *                  disabled, a sampler slot the kernel does not address,
 *                  a VB no element reads) differs: no DIFF
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "util/ralloc.h"

#include "../g4t_builder.h"
#include "../../g4val_priv.h"
#include "../../g4val_record.h"

static int failures;
static const struct g4val_spec *spec;

#define CHECK(cond, ...)                                                     \
   do {                                                                      \
      if (!(cond)) {                                                         \
         failures++;                                                         \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
         fprintf(stderr, __VA_ARGS__);                                       \
         fputc('\n', stderr);                                                \
      }                                                                      \
   } while (0)

#define F(group, ident) G4VAL_F(spec, group, ident)

/* The golden WM kernel is a byte pattern; its first instruction becomes a
 * sampler SEND with an immediate descriptor naming sampler 0 and surface
 * 1, as elk emits it on Gen4, so that the canonicaliser sees which sampler
 * slots the kernel addresses.
 */
static void
make_sampling_kernel(struct g4val_capture *cap, const struct g4t_golden_info *info)
{
   uint8_t *k = g4val_capture_map_rw(cap, info->obj[G4T_OBJ_KERNEL_WM]);
   if (k == NULL)
      return;
   const uint32_t send[4] = {
      0x31,                      /* SEND */
      3u << 10,                  /* src1 register file: immediate */
      0,
      (2u << 24) | (0u << 8) | 1u,   /* msg_target sampler, sampler 0, BT 1 */
   };
   memcpy(k, send, sizeof(send));
}

static struct g4val_capture *
golden(void *mem, struct g4t_golden_info *info, bool annotate, uint64_t base,
       uint64_t stride, uint32_t bias, uint64_t seq)
{
   struct g4t_golden_opts o;
   g4t_golden_opts_default(&o);
   o.annotate = annotate;
   o.gtt_base = base;
   o.gtt_stride = stride;
   o.state_bias = bias;
   o.seq = seq;
   struct g4val_capture *cap = g4t_build_golden(mem, &o, info);
   if (cap != NULL)
      make_sampling_kernel(cap, info);
   return cap;
}

/* Records @n captures into @path (no rules: the walk and the record). */
static bool
record(const char *path, struct g4val_capture *const *caps, uint32_t n)
{
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.flags = G4VAL_OPT_QUIET | G4VAL_OPT_NO_RULES;
   opts.pci_id = caps[0]->pci_id;
   opts.record_path = path;
   char err[256];
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   if (v == NULL) {
      fprintf(stderr, "g4val_create: %s\n", err);
      return false;
   }
   bool ok = true;
   for (uint32_t i = 0; i < n; i++)
      ok &= g4val_check_execbuf(v, caps[i], NULL) == G4VAL_OK;
   g4val_destroy(v);
   return ok;
}

struct result {
   int ret;
   struct g4val_diff_summary sum;
   char *text, *json;
};

static struct result
diff(const char *name, struct g4val_capture *const *a, uint32_t na,
     struct g4val_capture *const *b, uint32_t nb)
{
   struct result r;
   memset(&r, 0, sizeof(r));
   char pa[256], pb[256];
   snprintf(pa, sizeof(pa), "diff-%s-a" G4VAL_RECORD_EXT, name);
   snprintf(pb, sizeof(pb), "diff-%s-b" G4VAL_RECORD_EXT, name);
   if (!record(pa, a, na) || !record(pb, b, nb)) {
      r.ret = -100;
      return r;
   }
   size_t tl = 0, jl = 0;
   FILE *t = open_memstream(&r.text, &tl);
   FILE *j = open_memstream(&r.json, &jl);
   r.ret = g4val_diff_files(pa, pb, t, j, &r.sum);
   fclose(t);
   fclose(j);
   return r;
}

static void
show(const char *name, const struct result *r)
{
   fprintf(stderr, "--- %s: ret %d, %u draws, %u DIFF, %u STRUCTURE\n%s", name, r->ret,
           r->sum.draws_compared, r->sum.diff_groups, r->sum.structure,
           r->text ? r->text : "");
}

static void
release(struct result *r)
{
   free(r->text);
   free(r->json);
}

/* The component of the first DIFF line of the JSON output, or "". */
static const char *
first_component(const struct result *r, char *buf, size_t n)
{
   buf[0] = '\0';
   const char *p = r->json ? strstr(r->json, "\"type\":\"DIFF\"") : NULL;
   p = p ? strstr(p, "\"component\":\"") : NULL;
   if (p == NULL)
      return buf;
   p += strlen("\"component\":\"");
   size_t i = 0;
   while (p[i] && p[i] != '"' && i + 1 < n) {
      buf[i] = p[i];
      i++;
   }
   buf[i] = '\0';
   return buf;
}

static int
first_sub(const struct result *r)
{
   const char *p = r->json ? strstr(r->json, "\"type\":\"DIFF\"") : NULL;
   p = p ? strstr(p, "\"sub\":") : NULL;
   return p ? atoi(p + 6) : -1;
}

/* ------------------------------------------------------------------------ */

static void
test_placement(void *mem)
{
   for (int annotate = 0; annotate < 2; annotate++) {
      struct g4t_golden_info ia, ib;
      struct g4val_capture *a[2] = {
         golden(mem, &ia, annotate, 0x00100000, 0x00100000, 0, 1),
         golden(mem, &ia, annotate, 0x00100000, 0x00100000, 0, 2),
      };
      struct g4val_capture *b[2] = {
         golden(mem, &ib, annotate, 0x23400000, 0x00340000, 0x3c0, 1),
         golden(mem, &ib, annotate, 0x01000000, 0x00080000, 0x1000, 2),
      };
      CHECK(a[0] && a[1] && b[0] && b[1], "golden build failed");
      if (!(a[0] && a[1] && b[0] && b[1]))
         return;
      CHECK(b[0]->bos[0].gtt != a[0]->bos[0].gtt, "placement did not change");
      struct result r = diff(annotate ? "placement-ann" : "placement", a, 2, b, 2);
      CHECK(r.ret == 0 && r.sum.diff_groups == 0 && r.sum.structure == 0,
            "placement (annotate %d): ret %d, %u DIFF, %u STRUCTURE", annotate, r.ret,
            r.sum.diff_groups, r.sum.structure);
      CHECK(r.sum.draws_compared == 2, "draws compared %u", r.sum.draws_compared);
      if (r.ret != 0)
         show("placement", &r);
      release(&r);
   }
}

static bool
has_comp(const struct g4val_rec_event *e, uint32_t component, uint32_t sub, uint32_t kind)
{
   for (uint32_t i = 0; i < e->hdr.comp_count; i++) {
      if (e->comps[i].component == component && e->comps[i].sub == sub)
         return kind == UINT32_MAX || e->comps[i].kind == kind;
   }
   return false;
}

static void
test_roundtrip(void *mem)
{
   struct g4t_golden_info info;
   struct g4val_capture *a[1] = { golden(mem, &info, true, 0, 0, 0, 1) };
   if (a[0] == NULL || !record("diff-roundtrip" G4VAL_RECORD_EXT, a, 1)) {
      CHECK(false, "record failed");
      return;
   }
   struct g4val_rec_file *f = NULL;
   const int ret = g4val_record_read_file("diff-roundtrip" G4VAL_RECORD_EXT, mem, &f);
   CHECK(ret == G4VAL_OK && f != NULL, "read: %s", g4val_status_string(ret));
   if (f == NULL)
      return;
   CHECK(f->exec_count == 1, "%u execbufs", f->exec_count);
   CHECK(f->draws == 1 && f->blts == 2, "%" PRIu64 " draws, %" PRIu64 " BLTs", f->draws, f->blts);
   if (f->exec_count != 1 || f->execs[0].event_count != 3)
      return;
   const struct g4val_rec_event *d = &f->execs[0].events[0];
   CHECK(d->hdr.type == G4VAL_REC_DRAW, "first event %u", d->hdr.type);
   CHECK(d->hdr.seq != UINT32_MAX && d->hdr.bo == 0, "prim location %u/%u", d->hdr.seq, d->hdr.bo);
   CHECK(has_comp(d, G4VAL_RC_PRIM, 0, G4VAL_RV_HASH), "PRIM");
   CHECK(has_comp(d, G4VAL_RC_UNIT_GS, 0, G4VAL_RV_NULL), "GS disabled -> NULL");
   CHECK(has_comp(d, G4VAL_RC_UNIT_CLIP, 0, G4VAL_RV_HASH), "CLIP");
   CHECK(has_comp(d, G4VAL_RC_KERNEL, G4VAL_UNIT_WM, G4VAL_RV_HASH), "WM kernel");
   CHECK(has_comp(d, G4VAL_RC_SAMPLER_PS, 0, G4VAL_RV_HASH), "PS sampler 0");
   CHECK(!has_comp(d, G4VAL_RC_SAMPLER_PS, 1, UINT32_MAX), "PS sampler 1 not addressed");
   CHECK(has_comp(d, G4VAL_RC_BT_PS, 0, G4VAL_RV_HASH) &&
         has_comp(d, G4VAL_RC_BT_PS, 1, G4VAL_RV_HASH), "PS binding table");
   CHECK(has_comp(d, G4VAL_RC_SURFACE_BO_PS, 0, G4VAL_RV_REF) &&
         has_comp(d, G4VAL_RC_SURFACE_BO_PS, 1, G4VAL_RV_REF), "PS surfaces by name");
   CHECK(has_comp(d, G4VAL_RC_CURBE, 0, G4VAL_RV_HASH), "CURBE");
   CHECK(has_comp(d, G4VAL_RC_DEPTH_BO, 0, G4VAL_RV_REF), "depth");
   CHECK(has_comp(d, G4VAL_RC_VB, 0, G4VAL_RV_HASH) && has_comp(d, G4VAL_RC_VB_BO, 0, G4VAL_RV_REF),
         "VB 0");
   CHECK(!has_comp(d, G4VAL_RC_VB, 1, UINT32_MAX), "VB 1 not read");
   CHECK(has_comp(d, G4VAL_RC_IB, 0, G4VAL_RV_HASH), "IB (RANDOM)");
   CHECK(!has_comp(d, G4VAL_RC_CONSTANT_COLOR, 0, UINT32_MAX), "no constant blend factor");
   CHECK(has_comp(d, G4VAL_RC_FLUSH_BITS, 0, G4VAL_RV_INLINE), "flush bits");
   const struct g4val_rec_event *b0 = &f->execs[0].events[1];
   CHECK(b0->hdr.type == G4VAL_REC_BLT && has_comp(b0, G4VAL_RC_BLT_SRC, 0, G4VAL_RV_REF) &&
         has_comp(b0, G4VAL_RC_BLT_DST, 0, G4VAL_RV_REF), "XY_SRC_COPY_BLT");
   /* Six objects named: RT, depth, texture, VB, IB, BLT destination. */
   CHECK(f->name_count == 6, "%u names", f->name_count);
   const struct g4val_rec_name *n = g4val_rec_name_get(f, 0);
   CHECK(n != NULL && n->content != 0, "name 0 carries a content hash");
}

static void
test_unit(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[1] = { golden(mem, &ia, true, 0, 0, 0, 1) };
   struct g4val_capture *b[1] = { golden(mem, &ib, true, 0x08000000, 0, 128, 1) };
   g4t_set(b[0], &ib, -1, G4T_ST_WM, F(WM_STATE, MAX_THREADS), 31);
   struct result r = diff("unit", a, 1, b, 1);
   char c[64];
   CHECK(r.ret == 1 && r.sum.diff_groups == 1 && r.sum.structure == 0,
         "unit: ret %d, %u DIFF, %u STRUCTURE", r.ret, r.sum.diff_groups, r.sum.structure);
   CHECK(strcmp(first_component(&r, c, sizeof(c)), "WM_STATE") == 0, "component %s", c);
   CHECK(r.text && strstr(r.text, "Maximum Number of Threads"), "field decode missing");
   show("unit", &r);
   release(&r);
}

static void
test_texture(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[1] = { golden(mem, &ia, true, 0, 0, 0, 1) };
   struct g4val_capture *b[1] = { golden(mem, &ib, true, 0x08000000, 0, 64, 1) };
   /* Same size, linear, same pitch: only the object differs. */
   g4t_set(b[0], &ib, -1, G4T_ST_SS_TEX, F(RENDER_SURFACE_STATE, BASE),
           b[0]->bos[ib.obj[G4T_OBJ_BLT_DST]].gtt >> F(RENDER_SURFACE_STATE, BASE)->lo);
   struct result r = diff("texture", a, 1, b, 1);
   char c[64];
   CHECK(r.ret == 1 && r.sum.diff_groups >= 1 && r.sum.structure == 0,
         "texture: ret %d, %u DIFF, %u STRUCTURE", r.ret, r.sum.diff_groups, r.sum.structure);
   CHECK(strcmp(first_component(&r, c, sizeof(c)), "PS surface memory") == 0 && first_sub(&r) == 1,
         "first component %s [%d]", c, first_sub(&r));
   show("texture", &r);
   release(&r);
}

static void
test_sampler(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[1] = { golden(mem, &ia, false, 0, 0, 0, 1) };
   struct g4val_capture *b[1] = { golden(mem, &ib, false, 0x08000000, 0, 32, 1) };
   g4t_set(b[0], &ib, -1, G4T_ST_SAMPLER, F(SAMPLER_STATE, MIN_FILTER), 0);
   struct result r = diff("sampler", a, 1, b, 1);
   char c[64];
   CHECK(r.ret == 1 && r.sum.diff_groups == 1, "sampler: ret %d, %u DIFF", r.ret, r.sum.diff_groups);
   CHECK(strcmp(first_component(&r, c, sizeof(c)), "PS sampler") == 0 && first_sub(&r) == 0,
         "component %s [%d]", c, first_sub(&r));
   CHECK(r.text && strstr(r.text, "Min Mode Filter"), "field decode missing");
   show("sampler", &r);
   release(&r);
}

static void
test_curbe(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[1] = { golden(mem, &ia, true, 0, 0, 0, 1) };
   struct g4val_capture *b[1] = { golden(mem, &ib, true, 0, 0x00200000, 0, 1) };
   uint32_t *curbe = g4t_st(b[0], &ib, G4T_ST_CURBE);
   if (curbe != NULL)
      curbe[5] ^= 0x00800000;
   struct result r = diff("curbe", a, 1, b, 1);
   char c[64];
   CHECK(r.ret == 1 && r.sum.diff_groups == 1, "curbe: ret %d, %u DIFF", r.ret, r.sum.diff_groups);
   CHECK(strcmp(first_component(&r, c, sizeof(c)), "CURBE (CONSTANT_BUFFER)") == 0,
         "component %s", c);
   show("curbe", &r);
   release(&r);
}

static void
test_dropped(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[2] = {
      golden(mem, &ia, false, 0, 0, 0, 1), golden(mem, &ia, false, 0, 0, 0, 2),
   };
   struct g4val_capture *b[2] = {
      golden(mem, &ib, false, 0x08000000, 0, 0, 1), golden(mem, &ib, false, 0x08000000, 0, 0, 2),
   };
   g4t_nop_pkt(b[0], &ib, G4T_PKT_PRIMITIVE);
   /* A real difference in the second execbuf is still found. */
   g4t_set(b[1], &ib, -1, G4T_ST_SF, F(SF_STATE, VIEWPORT_TRANSFORM), 0);
   struct result r = diff("dropped", a, 2, b, 2);
   char c[64];
   CHECK(r.ret == 1 && r.sum.structure == 1 && r.sum.diff_groups == 1,
         "dropped: ret %d, %u DIFF, %u STRUCTURE", r.ret, r.sum.diff_groups, r.sum.structure);
   CHECK(strcmp(first_component(&r, c, sizeof(c)), "SF_STATE") == 0, "component %s", c);
   CHECK(r.text && strstr(r.text, "STRUCTURE"), "no STRUCTURE text");
   show("dropped", &r);
   release(&r);
}

static void
test_missing(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[3] = {
      golden(mem, &ia, false, 0, 0, 0, 1), golden(mem, &ia, false, 0, 0, 0, 2),
      golden(mem, &ia, false, 0, 0, 0, 3),
   };
   /* Execbuf 2 is a BLT-only one in A; B lacks it. */
   g4t_nop_pkt(a[1], &ia, G4T_PKT_PRIMITIVE);
   struct g4val_capture *b[2] = {
      golden(mem, &ib, false, 0x08000000, 0, 0, 1), golden(mem, &ib, false, 0x08000000, 0, 0, 2),
   };
   struct result r = diff("missing", a, 3, b, 2);
   CHECK(r.ret == 1 && r.sum.structure == 1 && r.sum.diff_groups == 0,
         "missing: ret %d, %u DIFF, %u STRUCTURE", r.ret, r.sum.diff_groups, r.sum.structure);
   CHECK(r.text && strstr(r.text, "only in A"), "no 'only in A'");
   show("missing", &r);
   release(&r);
}

static void
test_relevance(void *mem)
{
   struct g4t_golden_info ia, ib;
   struct g4val_capture *a[1] = { golden(mem, &ia, false, 0, 0, 0, 1) };
   struct g4val_capture *b[1] = { golden(mem, &ib, false, 0, 0, 0, 1) };
   /* GS_STATE of a disabled GS. */
   g4t_set(b[0], &ib, -1, G4T_ST_GS, F(GS_STATE, MAX_THREADS), 1);
   /* Sampler slot 1: inside the prefetched group of four, not addressed by
    * the kernel; in the golden layout it is alignment padding before the
    * next allocation.
    */
   uint32_t *samp = g4t_st(b[0], &ib, G4T_ST_SAMPLER);
   uint32_t next = UINT32_MAX;
   for (unsigned s = 0; s < G4T_ST_COUNT; s++) {
      if (ib.st_offset[s] > ib.st_offset[G4T_ST_SAMPLER] && ib.st_offset[s] < next)
         next = ib.st_offset[s];
   }
   const bool slot1_free = next >= ib.st_offset[G4T_ST_SAMPLER] + 32;
   if (samp != NULL && slot1_free) {
      for (unsigned i = 4; i < 8; i++)
         samp[i] = 0xdeadbeef;
   } else {
      fprintf(stderr, "relevance: sampler slot 1 overlaps the next allocation, not mutated\n");
   }
   struct result r = diff("relevance", a, 1, b, 1);
   CHECK(r.ret == 0 && r.sum.diff_groups == 0, "relevance: ret %d, %u DIFF", r.ret,
         r.sum.diff_groups);
   if (r.ret != 0)
      show("relevance", &r);
   release(&r);
}

int
main(void)
{
   void *mem = ralloc_context(NULL);
   char err[256];
   struct g4val_spec *s = g4val_spec_load(0x2a42, err, sizeof(err));
   if (s == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return 1;
   }
   spec = s;

   test_placement(mem);
   test_roundtrip(mem);
   test_unit(mem);
   test_texture(mem);
   test_sampler(mem);
   test_curbe(mem);
   test_dropped(mem);
   test_missing(mem);
   test_relevance(mem);

   g4val_spec_destroy(s);
   ralloc_free(mem);
   if (failures)
      fprintf(stderr, "%d failure(s)\n", failures);
   else
      fprintf(stderr, "test_diff: all passed\n");
   return failures ? 1 : 0;
}
