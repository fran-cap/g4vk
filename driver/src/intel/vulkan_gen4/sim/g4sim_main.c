/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0 (interfaces); P5 may extend.  The g4sim command line:
 * dispatches "g4sim <cmd> ..." to g4sim_cmd_<cmd>() in the owning
 * package's file (g4sim_private.h, section 6), plus --version and the P0
 * self-test.
 */

#include <stdlib.h>
#include <string.h>

#include "compiler/elk/elk_disasm.h"
#include "g4sim_private.h"

static int
usage(FILE *out)
{
   fprintf(out,
           "usage: g4sim <command> [args]\n"
           "  --version            print the version\n"
           "  selftest [f.g4t]...  interface and linkage self-test (P0);\n"
           "                       also parses the test files given\n"
           "  eu <test.g4t>...     instruction-level tests (P1)\n"
           "  lint <file.g4c>...   tier-0 static checks (P2)\n"
           "  checks               the checker table (P2)\n"
           "  quirks               the quirk registry (P2)\n"
           "  info <file.g4c>...   capture contents and disassembly (P3)\n"
           "  replay <file.g4c>    replay one draw (P5)\n"
           "  cmp <a.g4i> <b.g4i>  compare two images (P5)\n"
           "exit status: 0 pass, 1 fail/check, 2 usage or input error,\n"
           "             3 not implemented\n");
   return 2;
}

static int failures;

static void
expect(bool ok, const char *what)
{
   printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
   if (!ok)
      failures++;
}

/* The first instruction of elk's tests/gen4.5/mov.asm and its
 * mov.expected bytes: "mov(8) m2<1>UD g1<8,8,1>UD { align1 nomask };".
 */
static const uint8_t mov_bytes[16] = {
   0x01, 0x02, 0x60, 0x00, 0x22, 0x00, 0x40, 0x20,
   0x20, 0x00, 0x8d, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const char testfile_text[] =
   "# comment\n"
   "name: selftest\n"
   "expect[+flag_write_all]: f0.0 = 0x00ff\n"
   "asm: |\n"
   "  mov(8) g2<1>UD g1<8,8,1>UD { align1 };\n"
   "\n"
   "    nop;\n"
   "\n"
   "fs: |\n"
   "  #version 450\n"
   "  void main() {}\n"
   "expect: pass\n";

static int
selftest(int nfiles, char **files)
{
   printf("g4sim %s self-test\n", G4SIM_VERSION_STRING);

   /* Linkage to libintel_dev and libintel_compiler_elk. */
   struct intel_device_info devinfo;
   struct elk_isa_info isa;
   const bool dev_ok = g4_devinfo_init_g4x(&devinfo, &isa) == G4_OK;
   expect(dev_ok, "devinfo for 8086:2a42 is g4x (verx10 45)");
   if (dev_ok) {
      elk_inst inst;
      memcpy(&inst, mov_bytes, sizeof(inst));
      expect(elk_inst_opcode(&isa, &inst) == ELK_OPCODE_MOV,
             "elk decodes the hardware opcode 0x01 as mov");
      expect(elk_inst_exec_size(&devinfo, &inst) == ELK_EXECUTE_8,
             "exec size field = 8 channels");
      expect(elk_inst_dst_reg_file(&devinfo, &inst) ==
                ELK_MESSAGE_REGISTER_FILE &&
             elk_inst_dst_da_reg_nr(&devinfo, &inst) == 2,
             "destination m2");
      expect(elk_inst_mask_control(&devinfo, &inst) == ELK_MASK_DISABLE,
             "nomask");
      printf("       ");
      elk_disassemble_inst(stdout, &isa, &inst, false, 0, NULL);
   }

   /* Tables. */
   bool unique = true;
   static const char *const check_names[] = {
#define G4SIM_CHECK(id, sev, tier, by, desc) #id,
#include "g4sim_checks.def"
#undef G4SIM_CHECK
   };
   for (unsigned i = 0; i < G4_CHECK_COUNT; i++)
      for (unsigned j = i + 1; j < G4_CHECK_COUNT; j++)
         unique &= strcmp(check_names[i], check_names[j]) != 0;
   expect(unique && G4_CHECK_COUNT == ARRAY_SIZE(check_names),
          "checker names unique");
   static const struct { const char *name; bool def; int ev; } quirks[] = {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) { #name, def, G4_EV_##ev },
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
   };
   bool guess_off = true;
   for (unsigned i = 0; i < ARRAY_SIZE(quirks); i++)
      guess_off &= !(quirks[i].ev == G4_EV_GUESS && quirks[i].def);
   expect(ARRAY_SIZE(quirks) == G4_QUIRK_COUNT &&
          sizeof(struct g4_quirks) == G4_QUIRK_COUNT * sizeof(bool),
          "quirk registry and struct g4_quirks agree");
   expect(guess_off, "no GUESS quirk defaults to on");

   /* Capture format. */
   expect(sizeof(struct g4c_head) == 88 && sizeof(struct g4c_kern) % 4 == 0 &&
          sizeof(struct g4c_unit) % 4 == 0 && sizeof(struct g4c_rast) % 4 == 0,
          "capture structures are 4-byte multiples");
   expect(G4C_STAGE_FS == G4_STAGE_FS && G4C_STAGE_SF == G4_STAGE_SF &&
          G4C_NUM_STAGES == G4_STAGE_COUNT,
          "capture stage numbers equal enum g4_stage");

   /* Test-file syntax. */
   struct g4t_file tf;
   char err[256] = "";
   const bool parsed =
      g4t_parse_text(&tf, "selftest", testfile_text, err, sizeof(err)) ==
      G4_OK;
   expect(parsed, parsed ? "test file parses" : err);
   if (parsed) {
      const struct g4t_entry *e = g4t_get(&tf, "expect", 0);
      expect(tf.num_entries == 5 && e != NULL && e->qualifier != NULL &&
             strcmp(e->qualifier, "+flag_write_all") == 0 &&
             strcmp(e->value, "f0.0 = 0x00ff") == 0,
             "entries, qualifier and inline value");
      e = g4t_get(&tf, "asm", 0);
      expect(e != NULL && e->is_block &&
             strcmp(e->value, "mov(8) g2<1>UD g1<8,8,1>UD { align1 };\n"
                              "\n  nop;\n") == 0,
             "block: indentation removed, inner blank line kept, trailing dropped");
      e = g4t_get(&tf, "fs", 0);
      expect(e != NULL && strncmp(e->value, "#version 450\n", 13) == 0,
             "'#' inside a block is content");
      g4t_free(&tf);
   }
   const bool bad =
      g4t_parse_text(&tf, "bad", "  indented: 1\n", err, sizeof(err)) ==
      G4_ERR_INVALID;
   expect(bad, "indented line outside a block is an error");

   /* Test files named on the command line: syntax and common keys. */
   for (int i = 0; i < nfiles; i++) {
      char what[600];
      const enum g4_status s = g4t_parse_file(&tf, files[i], err, sizeof(err));
      if (s != G4_OK) {
         expect(false, err);
         continue;
      }
      const bool keys = g4t_get(&tf, "name", 0) && g4t_get(&tf, "kind", 0) &&
                        g4t_get(&tf, "origin", 0) && g4t_get(&tf, "expect", 0);
      snprintf(what, sizeof(what), "%s parses, has name/kind/origin/expect",
               files[i]);
      expect(keys, what);
      g4t_free(&tf);
   }

   printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}

int
main(int argc, char **argv)
{
   if (argc < 2)
      return usage(stderr);
   const char *cmd = argv[1];
   if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "version") == 0) {
      printf("g4sim %s (contract %d, capture format %d.%d)\n",
             G4SIM_VERSION_STRING, G4SIM_VERSION_MAJOR, G4C_FORMAT_MAJOR,
             G4C_FORMAT_MINOR);
      return 0;
   }
   if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
      usage(stdout);
      return 0;
   }
   if (strcmp(cmd, "selftest") == 0)
      return selftest(argc - 2, argv + 2);

   static const struct {
      const char *name;
      int (*fn)(int, char **);
   } cmds[] = {
      { "eu", g4sim_cmd_eu },
      { "lint", g4sim_cmd_lint },
      { "checks", g4sim_cmd_checks },
      { "quirks", g4sim_cmd_quirks },
      { "info", g4sim_cmd_info },
      { "replay", g4sim_cmd_replay },
      { "cmp", g4sim_cmd_cmp },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cmds); i++) {
      if (strcmp(cmd, cmds[i].name) == 0)
         return cmds[i].fn(argc - 1, argv + 1);
   }
   fprintf(stderr, "g4sim: unknown command '%s'\n", cmd);
   return usage(stderr);
}
