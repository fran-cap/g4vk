/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Session (options, create/destroy, g4val_check_execbuf),
 * findings with de-duplication and waivers, and the reports (text, JSON
 * lines, summary).
 */

#include "g4val_priv.h"

#include <ctype.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/hash_table.h"
#include "util/ralloc.h"

/* ------------------------------------------------------------------------
 * Options
 * ------------------------------------------------------------------------ */

void
g4val_options_init(struct g4val_options *opts)
{
   memset(opts, 0, sizeof(*opts));
}

static bool
env_true(const char *name)
{
   const char *s = getenv(name);
   return s != NULL && s[0] != '\0' && strcmp(s, "0") != 0;
}

void
g4val_options_from_env(struct g4val_options *opts)
{
   const char *s;
   if (env_true("G4VAL_ABORT"))
      opts->flags |= G4VAL_OPT_ABORT;
   if (env_true("G4VAL_QUIET"))
      opts->flags |= G4VAL_OPT_QUIET;
   if ((s = getenv("G4VAL_FINDINGS")) != NULL && s[0])
      opts->findings_path = s;
   if ((s = getenv("G4VAL_WAIVERS")) != NULL && s[0])
      opts->waivers_path = s;
   if ((s = getenv("G4VAL_RECORD")) != NULL && s[0])
      opts->record_path = s;
   if ((s = getenv("G4VAL_CAPTURE")) != NULL && s[0])
      opts->capture_dir = s;
   if ((s = getenv("G4VAL_RULES")) != NULL && s[0])
      opts->rules = s;
   if ((s = getenv("G4VAL_ONLY")) != NULL && s[0])
      opts->only = s;
   if ((s = getenv("G4VAL_APERTURE")) != NULL && s[0])
      opts->aperture_limit = strtoull(s, NULL, 0) << 20;
   if ((s = getenv("G4VAL_WORKLOAD")) != NULL && s[0])
      opts->workload = s;
}

char *
g4val_expand_path(void *mem_ctx, const char *path)
{
   char *out = ralloc_strdup(mem_ctx, "");
   for (const char *p = path; *p; p++) {
      if (p[0] == '%' && p[1] == 'p') {
         ralloc_asprintf_append(&out, "%ld", (long)getpid());
         p++;
      } else {
         ralloc_strncat(&out, p, 1);
      }
   }
   return out;
}

/* G4VAL_RULES: "-ID" disables, "+ID" enables, a bare "ID" selects only the
 * listed rules (the first bare id disables all others).
 */
static bool
parse_rules(struct g4val *v, const char *spec, char *err, size_t err_size)
{
   char *copy = ralloc_strdup(v->mem_ctx, spec);
   bool only = false;
   for (char *save = NULL, *tok = strtok_r(copy, ",", &save); tok != NULL;
        tok = strtok_r(NULL, ",", &save)) {
      while (isspace((unsigned char)*tok))
         tok++;
      const char mode = (*tok == '-' || *tok == '+') ? *tok++ : 0;
      const struct g4val_rule_info *r = g4val_rule_find(tok);
      if (r == NULL) {
         snprintf(err, err_size, "G4VAL_RULES: unknown rule \"%s\"", tok);
         return false;
      }
      if (mode == 0 && !only) {
         only = true;
         for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++)
            v->rule_enabled[i] = false;
      }
      v->rule_enabled[r->rule] = mode != '-';
   }
   return true;
}

/* G4VAL_ONLY: "stream:seq" or "stream:first-last". */
static bool
parse_only(struct g4val *v, const char *s, char *err, size_t err_size)
{
   char *end;
   v->only_stream = strtoull(s, &end, 0);
   if (*end != ':')
      goto bad;
   v->only_seq_first = strtoull(end + 1, &end, 0);
   v->only_seq_last = v->only_seq_first;
   if (*end == '-')
      v->only_seq_last = strtoull(end + 1, &end, 0);
   if (*end != '\0')
      goto bad;
   v->only_set = true;
   return true;
bad:
   snprintf(err, err_size, "G4VAL_ONLY: expected stream:seq[-seq], got \"%s\"", s);
   return false;
}

/* ------------------------------------------------------------------------
 * Session
 * ------------------------------------------------------------------------ */

struct g4val *
g4val_create(const struct g4val_options *opts, char *err, size_t err_size)
{
   void *mem_ctx = ralloc_context(NULL);
   struct g4val *v = rzalloc(mem_ctx, struct g4val);
   if (v == NULL) {
      ralloc_free(mem_ctx);
      snprintf(err, err_size, "out of memory");
      return NULL;
   }
   v->mem_ctx = mem_ctx;
   v->opts = *opts;
#define COPY(field) \
   if (opts->field != NULL) v->opts.field = ralloc_strdup(mem_ctx, opts->field)
   COPY(findings_path);
   COPY(waivers_path);
   COPY(record_path);
   COPY(capture_dir);
   COPY(rules);
   COPY(only);
   COPY(workload);
#undef COPY
   if (v->opts.aperture_limit == 0)
      v->opts.aperture_limit = 256ull << 20;
   simple_mtx_init(&v->lock, mtx_plain);
   util_dynarray_init(&v->findings, mem_ctx);
   util_dynarray_init(&v->waivers, mem_ctx);
   v->dedupe = _mesa_hash_table_create(mem_ctx, _mesa_hash_string,
                                       _mesa_key_string_equal);
   for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++)
      v->rule_enabled[i] = true;

   v->spec = g4val_spec_load(opts->pci_id, err, err_size);
   if (v->spec == NULL || v->dedupe == NULL)
      goto fail;
   if (v->opts.rules != NULL && !parse_rules(v, v->opts.rules, err, err_size))
      goto fail;
   if (v->opts.only != NULL && !parse_only(v, v->opts.only, err, err_size))
      goto fail;
   if (v->opts.waivers_path != NULL &&
       g4val_waivers_load(v, v->opts.waivers_path, err, err_size) != G4VAL_OK)
      goto fail;
   if (v->opts.record_path != NULL) {
      char *path = g4val_expand_path(mem_ctx, v->opts.record_path);
      const int ret = g4val_record_open(v, path, &v->record);
      if (ret != G4VAL_OK) {
         snprintf(err, err_size, "G4VAL_RECORD %s: %s", path,
                  g4val_status_string(ret));
         goto fail;
      }
   }
   return v;

fail:
   g4val_spec_destroy(v->spec);
   simple_mtx_destroy(&v->lock);
   ralloc_free(mem_ctx);
   return NULL;
}

void
g4val_destroy(struct g4val *v)
{
   if (v == NULL)
      return;
   if (v->opts.findings_path != NULL) {
      char *path = g4val_expand_path(v->mem_ctx, v->opts.findings_path);
      FILE *f = fopen(path, "w");
      if (f != NULL) {
         g4val_report_jsonl(v, f);
         fclose(f);
      } else {
         fprintf(stderr, "g4val: cannot write %s: %s\n", path, strerror(errno));
      }
   }
   if (v->record != NULL)
      g4val_record_close(v->record);
   g4val_spec_destroy(v->spec);
   simple_mtx_destroy(&v->lock);
   ralloc_free(v->mem_ctx);
}

const struct g4val_spec *
g4val_get_spec(const struct g4val *v)
{
   return v->spec;
}

int
g4val_check_execbuf(struct g4val *v, const struct g4val_capture *cap,
                    struct g4val_exec_result *res)
{
   struct g4val_exec_result local;
   if (res == NULL)
      res = &local;
   memset(res, 0, sizeof(*res));

   if (v->only_set && (cap->stream != v->only_stream ||
                       cap->seq < v->only_seq_first ||
                       cap->seq > v->only_seq_last)) {
      res->skipped = true;
      return G4VAL_OK;
   }

   simple_mtx_lock(&v->lock);

   void *tmp = ralloc_context(NULL);
   struct g4val_ctx *ctx = rzalloc(tmp, struct g4val_ctx);
   int ret = G4VAL_ERR_NOMEM;
   if (ctx != NULL) {
      ctx->v = v;
      ctx->spec = v->spec;
      ctx->cap = cap;
      ctx->res = res;
      ctx->walk_abort_seq = G4VAL_NONE;
      ctx->draw_mem = tmp;
      util_dynarray_init(&ctx->packets, tmp);
      g4val_state_reset(&ctx->state);

      if (v->record != NULL)
         g4val_record_exec_begin(ctx);
      ret = g4val_walk(ctx);
      if (v->record != NULL)
         g4val_record_exec_end(ctx);

      res->walk_complete = ctx->walk_complete;
      res->packets = ctx->state.packets;
      res->draws = ctx->state.draws;
      res->blts = ctx->state.blts;
      v->execbufs++;
      v->packets += ctx->state.packets;
      v->draws += ctx->state.draws;
   }
   ralloc_free(tmp);

   simple_mtx_unlock(&v->lock);
   res->status = ret;
   return ret;
}

/* ------------------------------------------------------------------------
 * Findings
 * ------------------------------------------------------------------------ */

const char *
g4val_packet_site(struct g4val_ctx *ctx, uint32_t seq, char *buf, size_t size)
{
   const uint32_t n = util_dynarray_num_elements(&ctx->packets,
                                                 struct g4val_packet_info);
   if (seq >= n)
      return NULL;
   const struct g4val_packet_info *p =
      util_dynarray_element(&ctx->packets, struct g4val_packet_info, seq);
   if (p->site == G4VAL_NONE || p->site >= ctx->cap->site_count)
      return NULL;
   return g4val_capture_site_string(ctx->cap, p->site, buf, size);
}

/* Whether the draw being checked is annotated as a driver-internal draw. */
static bool
internal_draw(const struct g4val_ctx *ctx)
{
   const struct g4val_cap_ann *ann = ctx->cap->ann;
   return ctx->draw != NULL && ann != NULL && ctx->draw->ann_draw != G4VAL_NONE &&
          ctx->draw->ann_draw < ann->draw_count &&
          (ann->draws[ctx->draw->ann_draw].flags & G4VAL_ANN_DRAW_INTERNAL);
}

static const struct g4val_waiver *
find_waiver(struct g4val *v, const struct g4val_ctx *ctx,
            enum g4val_rule_id rule, const char *site)
{
   util_dynarray_foreach(&v->waivers, struct g4val_waiver, w) {
      if (w->rule != rule)
         continue;
      bool match = false;
      switch (w->kind) {
      case G4VAL_WAIVE_SITE:
         match = fnmatch(w->pattern, site ? site : "?", 0) == 0;
         break;
      case G4VAL_WAIVE_INTERNAL_DRAW:
         match = internal_draw(ctx);
         break;
      case G4VAL_WAIVE_CASE:
         match = (v->opts.workload != NULL &&
                  fnmatch(w->pattern, v->opts.workload, 0) == 0) ||
                 (ctx->cap->label != NULL &&
                  fnmatch(w->pattern, ctx->cap->label, 0) == 0);
         break;
      }
      if (match) {
         w->hits++;
         return w;
      }
   }
   return NULL;
}

void
g4val_finding(struct g4val_ctx *ctx, enum g4val_rule_id rule,
              const struct g4val_packet *at, uint32_t conflict_seq,
              const char *fmt, ...)
{
   struct g4val *v = ctx->v;
   const struct g4val_rule_info *info = g4val_rule_info(rule);
   if (info == NULL)
      return;
   if (at == NULL)
      at = ctx->pkt;

   char site_buf[512], conflict_buf[512];
   const char *site = NULL;
   if (at != NULL && at->site != G4VAL_NONE && at->site < ctx->cap->site_count)
      site = g4val_capture_site_string(ctx->cap, at->site, site_buf,
                                       sizeof(site_buf));
   const char *conflict = conflict_seq != G4VAL_NONE ?
      g4val_packet_site(ctx, conflict_seq, conflict_buf, sizeof(conflict_buf)) :
      NULL;

   va_list args;
   va_start(args, fmt);
   char *message = ralloc_vasprintf(v->mem_ctx, fmt, args);
   va_end(args);

   /* Internal and application draws are kept apart: a waiver can take one
    * and not the other although both are emitted from the same site.
    */
   char *key = ralloc_asprintf(v->mem_ctx, "%s|%s|%s|%s|%d", info->id,
                               site ? site : "", conflict ? conflict : "",
                               site ? "" : message, internal_draw(ctx));
   if (v->opts.flags & G4VAL_OPT_EVERY)
      ralloc_asprintf_append(&key, "|%u", g4val_finding_count(v));
   struct hash_entry *e = _mesa_hash_table_search(v->dedupe, key);
   struct g4val_finding *f;
   bool is_new = false;
   if (e != NULL) {
      f = util_dynarray_element(&v->findings, struct g4val_finding,
                                (uintptr_t)e->data - 1);
      f->count++;
      ralloc_free(key);
      ralloc_free(message);
   } else {
      f = util_dynarray_grow(&v->findings, struct g4val_finding, 1);
      if (f == NULL)
         return;
      memset(f, 0, sizeof(*f));
      f->rule = rule;
      f->sev = info->sev;
      f->stream = ctx->cap->stream;
      f->seq = ctx->cap->seq;
      f->gtt = at ? at->gtt : 0;
      f->bo_index = at ? at->bo_index : G4VAL_NONE;
      f->offset = at ? at->offset : 0;
      f->packet = at ? at->seq : G4VAL_NONE;
      f->draw = ctx->draw ? ctx->draw->ordinal : G4VAL_NONE;
      f->site = site ? ralloc_strdup(v->mem_ctx, site) : NULL;
      f->conflict_site = conflict ? ralloc_strdup(v->mem_ctx, conflict) : NULL;
      f->message = message;
      f->label = ctx->cap->label ? ralloc_strdup(v->mem_ctx, ctx->cap->label)
                                 : NULL;
      f->count = 1;
      const struct g4val_waiver *w = find_waiver(v, ctx, rule, f->site);
      f->waived = w != NULL;
      f->waiver_reason = w ? w->reason : NULL;
      const uintptr_t index =
         util_dynarray_num_elements(&v->findings, struct g4val_finding);
      _mesa_hash_table_insert(v->dedupe, key, (void *)index);
      is_new = true;
   }

   struct g4val_exec_result *res = ctx->res;
   const bool gate = !f->waived && f->sev != G4VAL_SEV_WARN;
   if (res != NULL) {
      res->findings++;
      res->by_sev[f->sev]++;
      if (gate)
         res->unwaived_above_warn++;
   }
   if (is_new && !(v->opts.flags & G4VAL_OPT_QUIET)) {
      fprintf(stderr, "g4val: %s %c%s execbuf %llu:%llu packet %u%s%s: %s\n",
              info->id, g4val_sev_letter(f->sev), f->waived ? " (waived)" : "",
              (unsigned long long)f->stream, (unsigned long long)f->seq,
              f->packet, f->site ? " at " : "", f->site ? f->site : "",
              f->message);
   }
   if (gate && (v->opts.flags & G4VAL_OPT_ABORT)) {
      fprintf(stderr, "g4val: G4VAL_ABORT set, aborting at %s\n", info->id);
      abort();
   }
}

uint32_t
g4val_finding_count(const struct g4val *v)
{
   return util_dynarray_num_elements(&v->findings, struct g4val_finding);
}

const struct g4val_finding *
g4val_finding_get(const struct g4val *v, uint32_t index)
{
   if (index >= g4val_finding_count(v))
      return NULL;
   return util_dynarray_element(&v->findings, struct g4val_finding, index);
}

bool
g4val_gate_failed(const struct g4val *v)
{
   util_dynarray_foreach(&v->findings, struct g4val_finding, f) {
      if (!f->waived && f->sev != G4VAL_SEV_WARN)
         return true;
   }
   return false;
}

/* ------------------------------------------------------------------------
 * Waivers
 * ------------------------------------------------------------------------ */

int
g4val_waivers_load(struct g4val *v, const char *path, char *err,
                   size_t err_size)
{
   FILE *f = fopen(path, "r");
   if (f == NULL) {
      snprintf(err, err_size, "%s: %s", path, strerror(errno));
      return G4VAL_ERR_IO;
   }
   char line[1024];
   unsigned lineno = 0;
   int ret = G4VAL_OK;
   while (fgets(line, sizeof(line), f) != NULL) {
      lineno++;
      char *p = line;
      while (isspace((unsigned char)*p))
         p++;
      if (*p == '\0' || *p == '#')
         continue;
      char *save = NULL;
      char *id = strtok_r(p, " \t\r\n", &save);
      char *glob = strtok_r(NULL, " \t\r\n", &save);
      char *reason = save;
      while (reason != NULL && isspace((unsigned char)*reason))
         reason++;
      if (reason != NULL) {
         char *end = reason + strlen(reason);
         while (end > reason && isspace((unsigned char)end[-1]))
            *--end = '\0';
      }
      const struct g4val_rule_info *r = id ? g4val_rule_find(id) : NULL;
      if (r == NULL || glob == NULL || reason == NULL || *reason == '\0') {
         snprintf(err, err_size, "%s:%u: expected \"rule-id selector reason\"",
                  path, lineno);
         ret = G4VAL_ERR_FORMAT;
         break;
      }
      enum g4val_waiver_kind kind = G4VAL_WAIVE_SITE;
      const char *pattern = glob;
      if (strncmp(glob, "draw:", 5) == 0) {
         if (strcmp(glob + 5, "internal") != 0) {
            snprintf(err, err_size, "%s:%u: unknown selector \"%s\" (draw:internal)",
                     path, lineno, glob);
            ret = G4VAL_ERR_FORMAT;
            break;
         }
         kind = G4VAL_WAIVE_INTERNAL_DRAW;
      } else if (strncmp(glob, "case:", 5) == 0 && glob[5] != '\0') {
         kind = G4VAL_WAIVE_CASE;
         pattern = glob + 5;
      }
      struct g4val_waiver *w = util_dynarray_grow(&v->waivers,
                                                  struct g4val_waiver, 1);
      if (w == NULL) {
         ret = G4VAL_ERR_NOMEM;
         break;
      }
      w->rule = r->rule;
      w->kind = kind;
      w->glob = ralloc_strdup(v->mem_ctx, glob);
      w->pattern = w->glob + (pattern - glob);
      w->reason = ralloc_strdup(v->mem_ctx, reason);
      w->hits = 0;
   }
   fclose(f);
   return ret;
}

/* ------------------------------------------------------------------------
 * Reports
 * ------------------------------------------------------------------------ */

/* Finding indices, worst severity first, then rule, then first seen. */
static uint32_t *
sorted_findings(const struct g4val *v, void *mem_ctx, uint32_t *count)
{
   const uint32_t n = g4val_finding_count(v);
   uint32_t *idx = ralloc_array(mem_ctx, uint32_t, MAX2(n, 1));
   if (idx == NULL) {
      *count = 0;
      return NULL;
   }
   for (uint32_t i = 0; i < n; i++)
      idx[i] = i;
   for (uint32_t i = 1; i < n; i++) {
      const uint32_t x = idx[i];
      const struct g4val_finding *fx = g4val_finding_get(v, x);
      uint32_t j = i;
      while (j > 0) {
         const struct g4val_finding *fy = g4val_finding_get(v, idx[j - 1]);
         if (fy->sev < fx->sev || (fy->sev == fx->sev && fy->rule <= fx->rule))
            break;
         idx[j] = idx[j - 1];
         j--;
      }
      idx[j] = x;
   }
   *count = n;
   return idx;
}

int
g4val_report_text(const struct g4val *v, FILE *out)
{
   void *tmp = ralloc_context(NULL);
   uint32_t n;
   uint32_t *idx = sorted_findings(v, tmp, &n);
   for (uint32_t i = 0; i < n; i++) {
      const struct g4val_finding *f = g4val_finding_get(v, idx[i]);
      const struct g4val_rule_info *r = g4val_rule_info(f->rule);
      fprintf(out, "%s %s%s x%u  %s\n", r->id, g4val_sev_name(f->sev),
              f->waived ? " (waived)" : "", f->count, r->name);
      fprintf(out, "   execbuf %llu:%llu", (unsigned long long)f->stream,
              (unsigned long long)f->seq);
      if (f->packet != G4VAL_NONE)
         fprintf(out, " packet %u at 0x%08llx (object %u + 0x%x)", f->packet,
                 (unsigned long long)f->gtt, f->bo_index, f->offset);
      if (f->draw != G4VAL_NONE)
         fprintf(out, " draw %u", f->draw);
      fputc('\n', out);
      if (f->site)
         fprintf(out, "   site      %s\n", f->site);
      if (f->conflict_site)
         fprintf(out, "   conflict  %s\n", f->conflict_site);
      if (f->label)
         fprintf(out, "   label     %s\n", f->label);
      fprintf(out, "   %s\n", f->message);
      if (f->waived)
         fprintf(out, "   waived: %s\n", f->waiver_reason);
      fprintf(out, "   source: %s\n", r->source);
   }
   ralloc_free(tmp);
   return G4VAL_OK;
}

static void
json_string(FILE *out, const char *s)
{
   if (s == NULL) {
      fputs("null", out);
      return;
   }
   fputc('"', out);
   for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      switch (*p) {
      case '"':  fputs("\\\"", out); break;
      case '\\': fputs("\\\\", out); break;
      case '\n': fputs("\\n", out); break;
      case '\t': fputs("\\t", out); break;
      case '\r': fputs("\\r", out); break;
      default:
         if (*p < 0x20)
            fprintf(out, "\\u%04x", *p);
         else
            fputc(*p, out);
      }
   }
   fputc('"', out);
}

int
g4val_report_jsonl(const struct g4val *v, FILE *out)
{
   util_dynarray_foreach(&v->findings, struct g4val_finding, f) {
      const struct g4val_rule_info *r = g4val_rule_info(f->rule);
      fprintf(out, "{\"rule\":");
      json_string(out, r->id);
      fprintf(out, ",\"sev\":");
      json_string(out, g4val_sev_name(f->sev));
      fprintf(out, ",\"count\":%u,\"stream\":%llu,\"seq\":%llu", f->count,
              (unsigned long long)f->stream, (unsigned long long)f->seq);
      if (f->packet != G4VAL_NONE)
         fprintf(out, ",\"packet\":%u,\"gtt\":%llu,\"bo\":%u,\"offset\":%u",
                 f->packet, (unsigned long long)f->gtt, f->bo_index, f->offset);
      if (f->draw != G4VAL_NONE)
         fprintf(out, ",\"draw\":%u", f->draw);
      fprintf(out, ",\"site\":");
      json_string(out, f->site);
      fprintf(out, ",\"conflict_site\":");
      json_string(out, f->conflict_site);
      fprintf(out, ",\"label\":");
      json_string(out, f->label);
      fprintf(out, ",\"message\":");
      json_string(out, f->message);
      fprintf(out, ",\"waived\":%s", f->waived ? "true" : "false");
      if (f->waived) {
         fprintf(out, ",\"waiver\":");
         json_string(out, f->waiver_reason);
      }
      fprintf(out, "}\n");
   }
   return G4VAL_OK;
}

int
g4val_report_summary(const struct g4val *v, FILE *out)
{
   uint32_t per_rule[G4VAL_RULE_COUNT] = { 0 };
   uint32_t per_sev[G4VAL_SEV_COUNT] = { 0 };
   uint32_t waived = 0;
   util_dynarray_foreach(&v->findings, struct g4val_finding, f) {
      per_rule[f->rule] += f->count;
      if (f->waived)
         waived += f->count;
      else
         per_sev[f->sev] += f->count;
   }
   fprintf(out, "g4val: %llu execbufs, %llu packets, %llu draws, %u findings\n",
           (unsigned long long)v->execbufs, (unsigned long long)v->packets,
           (unsigned long long)v->draws, g4val_finding_count(v));
   fprintf(out, "unwaived occurrences:");
   for (unsigned s = 0; s < G4VAL_SEV_COUNT; s++)
      fprintf(out, " %s %u", g4val_sev_name(s), per_sev[s]);
   fprintf(out, "; waived %u\n", waived);
   for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++) {
      if (per_rule[i] > 0)
         fprintf(out, "  %-5s %c %6u  %s\n", g4val_rules[i].info.id,
                 g4val_sev_letter(g4val_rules[i].info.sev), per_rule[i],
                 g4val_rules[i].info.name);
   }
   util_dynarray_foreach(&v->waivers, struct g4val_waiver, w) {
      fprintf(out, "  waiver %s %s: %u finding%s (%s)\n",
              g4val_rules[w->rule].info.id, w->glob, w->hits,
              w->hits == 1 ? "" : "s", w->reason);
   }
   fprintf(out, "gate: %s\n", g4val_gate_failed(v) ? "FAIL" : "pass");
   return G4VAL_OK;
}
