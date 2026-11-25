/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Spec self-test: every command, struct and field handle
 * resolves on gen45 (g4val_spec_selftest), decoding of non-whitelisted
 * and unknown headers.
 */

#include <string.h>

#include "g4t_builder.h"

static int failures;

#define CHECK(cond, ...)                                                     \
   do {                                                                      \
      if (!(cond)) {                                                         \
         failures++;                                                         \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
         fprintf(stderr, __VA_ARGS__);                                       \
         fputc('\n', stderr);                                                \
      }                                                                      \
   } while (0)

int
main(void)
{
   char err[256] = "";
   struct g4val_spec *spec = g4val_spec_load(0x2a42, err, sizeof(err));
   CHECK(spec != NULL, "g4val_spec_load: %s", err);
   if (spec == NULL)
      return 1;
   CHECK(spec->verx10 == 45, "verx10 %u", spec->verx10);

   const int selftest = g4val_spec_selftest(spec, stderr);
   CHECK(selftest == 0, "%d self-test failures", selftest);

   /* Every handle has a name and a group; print the count for the log. */
   unsigned resolved = 0;
   for (unsigned i = 0; i < G4VAL_FIELD_COUNT; i++)
      resolved += spec->field[i].name != NULL;
   CHECK(resolved == G4VAL_FIELD_COUNT, "%u of %u handles resolved", resolved,
         (unsigned)G4VAL_FIELD_COUNT);

   /* A genxml command outside the whitelist decodes by name, not as a
    * whitelisted command (C-01 reports it).
    */
   {
      const uint32_t lri[3] = { (0x22u << 23) | 1, 0x2000, 0 };
      struct g4val_decoded d;
      g4val_spec_decode(spec, lri, 3, &d);
      CHECK(d.cmd == G4VAL_CMD_UNKNOWN && !d.whitelisted && d.name != NULL &&
            strcmp(d.name, "MI_LOAD_REGISTER_IMM") == 0 && d.length == 3,
            "MI_LOAD_REGISTER_IMM: cmd %d name %s length %u", d.cmd,
            d.name ? d.name : "-", d.length);
   }
   /* A header genxml does not know. */
   {
      const uint32_t bad[2] = { 0x7fff0000u, 0 };
      struct g4val_decoded d;
      g4val_spec_decode(spec, bad, 2, &d);
      CHECK(d.cmd == G4VAL_CMD_UNKNOWN && d.group == NULL && !d.whitelisted,
            "0x7fff0000 decoded as %s", d.name ? d.name : "-");
   }
   /* MI_BATCH_BUFFER_START as g4vk writes it, and with a wrong length. */
   {
      const uint32_t bbs[2] = { G4VAL_MI_BBS, 0x00200000 };
      struct g4val_decoded d;
      g4val_spec_decode(spec, bbs, 2, &d);
      CHECK(d.cmd == G4VAL_CMD_MI_BATCH_BUFFER_START && d.length == 2,
            "BBS");
      const uint32_t bbs3[3] = { G4VAL_MI_BBS | 1, 0x00200000, 0 };
      g4val_spec_decode(spec, bbs3, 3, &d);
      CHECK(d.cmd == G4VAL_CMD_MI_BATCH_BUFFER_START && d.length == 3 &&
            d.expected_length == 2, "BBS with DWord Length 1");
   }
   /* Names. */
   CHECK(strcmp(g4val_cmd_name(G4VAL_CMD_3DPRIMITIVE), "3DPRIMITIVE") == 0,
         "cmd name");
   CHECK(strcmp(g4val_struct_name(G4VAL_STRUCT_WM_STATE), "WM_STATE") == 0,
         "struct name");

   printf("g4val spec: gen%u, %u commands, %u structs, %u field handles%s\n",
          spec->verx10, (unsigned)(G4VAL_CMD_COUNT - G4VAL_CMD_FIRST_GENXML),
          (unsigned)G4VAL_STRUCT_COUNT, (unsigned)G4VAL_FIELD_COUNT,
          failures ? "" : ", all resolved");
   g4val_spec_destroy(spec);
   return failures != 0;
}
