/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  The rule table built from g4val_rules.def, event dispatch,
 * and `rules --list`.
 */

#include "g4val_priv.h"

#include <string.h>

#define HANG      G4VAL_SEV_HANG
#define UNDEFINED G4VAL_SEV_UNDEFINED
#define RENDER    G4VAL_SEV_RENDER
#define ABI       G4VAL_SEV_ABI
#define WARN      G4VAL_SEV_WARN
#define STUB      G4VAL_STATUS_STUB
#define ACTIVE    G4VAL_STATUS_ACTIVE

const struct g4val_rule g4val_rules[G4VAL_RULE_COUNT] = {
#define G4VAL_RULE(ident, id_, alias_, sev_, hooks_, owner_, status_, name_, \
                   source_)                                                  \
   [G4VAL_RULE_##ident] = {                                                  \
      .info = {                                                              \
         .rule = G4VAL_RULE_##ident,                                         \
         .id = id_,                                                          \
         .alias = alias_,                                                    \
         .name = name_,                                                      \
         .sev = sev_,                                                        \
         .owner = owner_,                                                    \
         .status = status_,                                                  \
         .source = source_,                                                  \
         .hooks = hooks_,                                                    \
      },                                                                     \
      .check = g4val_check_##ident,                                          \
   },
#include "g4val_rules.def"
#undef G4VAL_RULE
};

#undef HANG
#undef UNDEFINED
#undef RENDER
#undef ABI
#undef WARN
#undef STUB
#undef ACTIVE

const char *
g4val_sev_name(enum g4val_sev sev)
{
   static const char *const names[G4VAL_SEV_COUNT] = {
      "HANG", "UNDEFINED", "RENDER", "ABI", "WARN",
   };
   return (unsigned)sev < G4VAL_SEV_COUNT ? names[sev] : "?";
}

char
g4val_sev_letter(enum g4val_sev sev)
{
   return (unsigned)sev < G4VAL_SEV_COUNT ? "HURAW"[sev] : '?';
}

uint32_t
g4val_rule_count(void)
{
   return G4VAL_RULE_COUNT;
}

const struct g4val_rule_info *
g4val_rule_info(enum g4val_rule_id rule)
{
   return (unsigned)rule < G4VAL_RULE_COUNT ? &g4val_rules[rule].info : NULL;
}

const struct g4val_rule_info *
g4val_rule_find(const char *id)
{
   for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++) {
      const struct g4val_rule_info *r = &g4val_rules[i].info;
      if (strcmp(r->id, id) == 0 || (r->alias[0] && strcmp(r->alias, id) == 0))
         return r;
   }
   return NULL;
}

void
g4val_dispatch(struct g4val_ctx *ctx, const struct g4val_event *ev)
{
   const uint32_t bit = 1u << ev->type;
   for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++) {
      const struct g4val_rule *r = &g4val_rules[i];
      if (r->info.status != G4VAL_STATUS_ACTIVE || !(r->info.hooks & bit) ||
          !ctx->v->rule_enabled[i])
         continue;
      r->check(ctx, ev);
   }
}

static void
print_hooks(FILE *out, uint32_t hooks)
{
   static const char *const names[G4VAL_HOOK_COUNT] = {
      "exec_begin", "packet", "draw", "surface", "sampler", "blt", "deref",
      "exec_end",
   };
   bool first = true;
   for (unsigned h = 0; h < G4VAL_HOOK_COUNT; h++) {
      if (hooks & (1u << h)) {
         fprintf(out, "%s%s", first ? "" : ",", names[h]);
         first = false;
      }
   }
}

void
g4val_rules_print(FILE *out, bool markdown)
{
   if (markdown) {
      fprintf(out, "| Id | Sev | Owner | Status | Rule | Source |\n"
                   "|---|---|---|---|---|---|\n");
   }
   for (unsigned i = 0; i < G4VAL_RULE_COUNT; i++) {
      const struct g4val_rule_info *r = &g4val_rules[i].info;
      const char *status = r->status == G4VAL_STATUS_ACTIVE ? "active" : "stub";
      if (markdown) {
         fprintf(out, "| %s%s%s%s | %c | %s | %s | %s | %s |\n", r->id,
                 r->alias[0] ? " `" : "", r->alias, r->alias[0] ? "`" : "",
                 g4val_sev_letter(r->sev), r->owner, status, r->name,
                 r->source);
      } else {
         fprintf(out, "%-5s %c %-3s %-6s ", r->id, g4val_sev_letter(r->sev),
                 r->owner, status);
         print_hooks(out, r->hooks);
         fprintf(out, "  %s%s%s%s\n", r->name, r->alias[0] ? " [" : "",
                 r->alias, r->alias[0] ? "]" : "");
      }
   }
}
