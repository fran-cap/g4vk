/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Quirk registry access, the
 * G4SIM_QUIRKS / --quirk parser and "g4sim quirks".  The registry itself
 * is g4sim_quirks.def (design docs/design/eu-simulator.md section 5.1).
 */

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "g4sim_private.h"

static const struct g4_quirk_desc quirk_table[G4_QUIRK_COUNT] = {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) \
   { #name, def, G4_EV_##ev, G4_QM_##mode, ref, desc },
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
};

const struct g4_quirk_desc *
g4_quirk_info(enum g4_quirk q)
{
   return (unsigned)q < G4_QUIRK_COUNT ? &quirk_table[q] : NULL;
}

bool
g4_quirk_get(const struct g4_quirks *q, enum g4_quirk id)
{
   switch (id) {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) \
   case G4_QUIRK_##name:                            \
      return q->name;
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
   default:
      return false;
   }
}

void
g4_quirk_set(struct g4_quirks *q, enum g4_quirk id, bool on)
{
   switch (id) {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) \
   case G4_QUIRK_##name:                            \
      q->name = on;                                 \
      break;
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
   default:
      break;
   }
}

void
g4_quirks_set_defaults(struct g4_quirks *q)
{
   memset(q, 0, sizeof(*q));
   for (unsigned i = 0; i < G4_QUIRK_COUNT; i++)
      g4_quirk_set(q, (enum g4_quirk)i, quirk_table[i].default_on);
}

static enum g4_quirk
quirk_from_name(const char *name, size_t len)
{
   for (unsigned i = 0; i < G4_QUIRK_COUNT; i++) {
      if (strlen(quirk_table[i].name) == len &&
          strncmp(quirk_table[i].name, name, len) == 0)
         return (enum g4_quirk)i;
   }
   return G4_QUIRK_COUNT;
}

enum g4_status
g4_quirks_parse(struct g4_quirks *q, const char *spec, char *err,
                size_t err_size)
{
   if (spec == NULL)
      return G4_OK;

   /* Applied to a copy: *q stays unchanged on error. */
   struct g4_quirks tmp = *q;
   const char *p = spec;
   while (*p != '\0') {
      while (*p == ',' || isspace((unsigned char)*p))
         p++;
      if (*p == '\0')
         break;
      const char *end = p;
      while (*end != '\0' && *end != ',')
         end++;
      const char *last = end;
      while (last > p && isspace((unsigned char)last[-1]))
         last--;

      bool on = true;
      if (*p == '+' || *p == '-') {
         on = *p == '+';
         p++;
         while (p < last && isspace((unsigned char)*p))
            p++;
      }
      const enum g4_quirk id = quirk_from_name(p, (size_t)(last - p));
      if (id == G4_QUIRK_COUNT) {
         if (err != NULL && err_size > 0)
            snprintf(err, err_size, "unknown quirk '%.*s' (g4sim quirks lists them)",
                     (int)(last - p), p);
         return G4_ERR_INVALID;
      }
      g4_quirk_set(&tmp, id, on);
      p = end;
   }
   *q = tmp;
   return G4_OK;
}

enum g4_status
g4_quirks_from_env(struct g4_quirks *q, char *err, size_t err_size)
{
   return g4_quirks_parse(q, getenv("G4SIM_QUIRKS"), err, err_size);
}

static const char *
evidence_name(enum g4_quirk_evidence ev)
{
   switch (ev) {
   case G4_EV_PRM: return "PRM";
   case G4_EV_PRM_CONFLICT: return "PRM_CONFLICT";
   case G4_EV_MEASURED: return "MEASURED";
   case G4_EV_GUESS: return "GUESS";
   }
   return "?";
}

/* g4sim quirks [--quirk SPEC]...: the registry, its defaults and (with
 * G4SIM_QUIRKS or --quirk) the effective setting.
 */
int
g4sim_cmd_quirks(int argc, char **argv)
{
   struct g4_quirks q;
   char err[256];
   g4_quirks_set_defaults(&q);
   if (g4_quirks_from_env(&q, err, sizeof(err)) != G4_OK) {
      fprintf(stderr, "g4sim quirks: G4SIM_QUIRKS: %s\n", err);
      return 2;
   }
   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--quirk") == 0 && i + 1 < argc) {
         if (g4_quirks_parse(&q, argv[++i], err, sizeof(err)) != G4_OK) {
            fprintf(stderr, "g4sim quirks: %s\n", err);
            return 2;
         }
      } else {
         fprintf(stderr, "usage: g4sim quirks [--quirk SPEC]...\n");
         return 2;
      }
   }

   printf("%-26s %-7s %-3s %-12s %-6s %s\n", "name", "default", "now",
          "evidence", "mode", "description / reference");
   for (unsigned i = 0; i < G4_QUIRK_COUNT; i++) {
      const struct g4_quirk_desc *d = &quirk_table[i];
      printf("%-26s %-7s %-3s %-12s %-6s %s\n", d->name,
             d->default_on ? "on" : "off",
             g4_quirk_get(&q, (enum g4_quirk)i) ? "on" : "off",
             evidence_name(d->evidence),
             d->mode == G4_QM_POISON ? "POISON" : "MODEL", d->description);
      printf("%-26s %-7s %-3s %-12s %-6s   [%s]\n", "", "", "", "", "",
             d->reference);
   }
   return 0;
}
