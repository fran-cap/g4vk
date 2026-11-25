/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0 (print, selftest, rules, check front end); P5 adds `diff`
 * behind g4val_diff_files().
 *
 *    g4vk-batchcheck print [--fields] [--objects] [--noops] FILE.g4x...
 *    g4vk-batchcheck selftest [--pci 0x2a42]
 *    g4vk-batchcheck rules [--markdown]
 *    g4vk-batchcheck check [--waivers F] [--rules SPEC] [--jsonl F]
 *                          [--workload NAME] [--every] [--brief]
 *                          [--summary] FILE.g4x...
 *                          (--every: one finding per occurrence, no
 *                          de-duplication; --brief: no text report;
 *                          --workload: the name "case:" waivers match)
 *    g4vk-batchcheck diff A.g4rec B.g4rec [--jsonl F]
 *    g4vk-batchcheck record [--debug STR] [--rules] OUT.g4rec FILE.g4x...
 *                          (P5: canonical records of shim captures, in
 *                          stream/execbuf order; --debug names the run's
 *                          G4VK_DEBUG in the header)
 *
 * Exit status: 0 success / gate passed, 1 findings above WARN (check) or
 * differences (diff), 2 usage or I/O error, 3 not implemented yet.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>

#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include "../g4val.h"
#include "../g4val_spec.h"

#define EXIT_FINDINGS 1
#define EXIT_USAGE 2
#define EXIT_NOT_IMPLEMENTED 3

static void
usage(FILE *out)
{
   fputs("usage:\n"
         "  g4vk-batchcheck print [--fields] [--objects] [--noops] FILE.g4x...\n"
         "  g4vk-batchcheck selftest [--pci ID]\n"
         "  g4vk-batchcheck rules [--markdown]\n"
         "  g4vk-batchcheck check [--waivers F] [--rules SPEC] [--jsonl F]\n"
         "                        [--workload NAME] [--every] [--brief]\n"
         "                        [--summary] FILE.g4x...\n"
         "  g4vk-batchcheck diff A.g4rec B.g4rec [--jsonl F]\n"
         "  g4vk-batchcheck record [--debug STR] [--rules] OUT.g4rec FILE.g4x...\n",
         out);
}

static bool
parse_u32(const char *s, uint32_t *out)
{
   char *end;
   errno = 0;
   const unsigned long v = strtoul(s, &end, 0);
   if (errno != 0 || end == s || *end != '\0' || v > UINT32_MAX)
      return false;
   *out = (uint32_t)v;
   return true;
}

static int
cmd_print(int argc, char **argv)
{
   unsigned flags = 0;
   int first = argc;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--fields") == 0) {
         flags |= G4VAL_PRINT_FIELDS;
      } else if (strcmp(argv[i], "--objects") == 0) {
         flags |= G4VAL_PRINT_OBJECTS;
      } else if (strcmp(argv[i], "--noops") == 0) {
         flags |= G4VAL_PRINT_NOOPS;
      } else if (argv[i][0] == '-') {
         usage(stderr);
         return EXIT_USAGE;
      } else {
         first = i;
         break;
      }
   }
   if (first >= argc) {
      usage(stderr);
      return EXIT_USAGE;
   }

   int status = 0;
   struct g4val_spec *spec = NULL;
   uint32_t spec_pci = 0;
   for (int i = first; i < argc; i++) {
      void *ctx = ralloc_context(NULL);
      struct g4val_capture **caps = NULL;
      uint32_t count = 0;
      const int ret = g4val_capture_read_file(argv[i], ctx, &caps, &count);
      if (ret != G4VAL_OK) {
         fprintf(stderr, "%s: %s\n", argv[i], g4val_status_string(ret));
         status = EXIT_USAGE;
      }
      for (uint32_t c = 0; c < count; c++) {
         if (spec == NULL || spec_pci != caps[c]->pci_id) {
            char err[256] = "";
            g4val_spec_destroy(spec);
            spec = g4val_spec_load(caps[c]->pci_id, err, sizeof(err));
            spec_pci = caps[c]->pci_id;
            if (spec == NULL) {
               fprintf(stderr, "%s: %s\n", argv[i], err);
               ralloc_free(ctx);
               return EXIT_USAGE;
            }
         }
         printf("== %s [%u/%u]\n", argv[i], c + 1, count);
         const int pr = g4val_print_capture(spec, caps[c], stdout, flags);
         if (pr != G4VAL_OK) {
            fprintf(stderr, "%s [%u]: %s\n", argv[i], c + 1,
                    g4val_status_string(pr));
            status = EXIT_USAGE;
         }
      }
      ralloc_free(ctx);
   }
   g4val_spec_destroy(spec);
   return status;
}

static int
cmd_selftest(int argc, char **argv)
{
   uint32_t pci = 0x2a42;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--pci") == 0 && i + 1 < argc &&
          parse_u32(argv[i + 1], &pci)) {
         i++;
      } else {
         usage(stderr);
         return EXIT_USAGE;
      }
   }
   char err[256] = "";
   struct g4val_spec *spec = g4val_spec_load(pci, err, sizeof(err));
   if (spec == NULL) {
      fprintf(stderr, "spec: %s\n", err);
      return EXIT_USAGE;
   }
   const int failures = g4val_spec_selftest(spec, stdout);
   printf("selftest: gen%u (0x%04x): %u field handles, %u rules, %d failures\n",
          spec->verx10, pci, (unsigned)G4VAL_FIELD_COUNT, g4val_rule_count(),
          failures);
   g4val_spec_destroy(spec);
   return failures == 0 ? 0 : EXIT_FINDINGS;
}

static int
cmd_rules(int argc, char **argv)
{
   bool markdown = false;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--markdown") == 0) {
         markdown = true;
      } else {
         usage(stderr);
         return EXIT_USAGE;
      }
   }
   g4val_rules_print(stdout, markdown);
   return 0;
}

static int
cmd_check(int argc, char **argv)
{
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.flags |= G4VAL_OPT_QUIET;
   const char *jsonl = NULL;
   bool summary = false, brief = false;
   int first = argc;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--waivers") == 0 && i + 1 < argc) {
         opts.waivers_path = argv[++i];
      } else if (strcmp(argv[i], "--rules") == 0 && i + 1 < argc) {
         opts.rules = argv[++i];
      } else if (strcmp(argv[i], "--jsonl") == 0 && i + 1 < argc) {
         jsonl = argv[++i];
      } else if (strcmp(argv[i], "--workload") == 0 && i + 1 < argc) {
         opts.workload = argv[++i];
      } else if (strcmp(argv[i], "--every") == 0) {
         opts.flags |= G4VAL_OPT_EVERY;
      } else if (strcmp(argv[i], "--brief") == 0) {
         brief = true;
      } else if (strcmp(argv[i], "--summary") == 0) {
         summary = true;
      } else if (argv[i][0] == '-') {
         usage(stderr);
         return EXIT_USAGE;
      } else {
         first = i;
         break;
      }
   }
   if (first >= argc) {
      usage(stderr);
      return EXIT_USAGE;
   }

   struct g4val *v = NULL;
   int status = 0;
   for (int i = first; i < argc && status != EXIT_USAGE; i++) {
      void *ctx = ralloc_context(NULL);
      struct g4val_capture **caps = NULL;
      uint32_t count = 0;
      int ret = g4val_capture_read_file(argv[i], ctx, &caps, &count);
      if (ret != G4VAL_OK) {
         fprintf(stderr, "%s: %s\n", argv[i], g4val_status_string(ret));
         status = EXIT_USAGE;
      }
      for (uint32_t c = 0; c < count && status != EXIT_USAGE; c++) {
         if (v == NULL) {
            char err[256] = "";
            opts.pci_id = caps[c]->pci_id;
            v = g4val_create(&opts, err, sizeof(err));
            if (v == NULL) {
               fprintf(stderr, "g4val: %s\n", err);
               status = EXIT_USAGE;
               break;
            }
         }
         ret = g4val_check_execbuf(v, caps[c], NULL);
         if (ret == G4VAL_ERR_NOT_IMPLEMENTED) {
            fprintf(stderr, "%s: the walker is not implemented yet (P2)\n",
                    argv[i]);
            status = EXIT_NOT_IMPLEMENTED;
            break;
         }
         if (ret != G4VAL_OK) {
            fprintf(stderr, "%s [%u]: %s\n", argv[i], c + 1,
                    g4val_status_string(ret));
            status = EXIT_USAGE;
         }
      }
      ralloc_free(ctx);
      if (status == EXIT_NOT_IMPLEMENTED)
         break;
   }
   if (v == NULL)
      return status ? status : EXIT_USAGE;

   if (!brief)
      g4val_report_text(v, stdout);
   if (summary)
      g4val_report_summary(v, stdout);
   if (jsonl != NULL) {
      FILE *f = fopen(jsonl, "w");
      if (f == NULL || g4val_report_jsonl(v, f) != G4VAL_OK) {
         fprintf(stderr, "%s: cannot write\n", jsonl);
         status = EXIT_USAGE;
      }
      if (f != NULL)
         fclose(f);
   }
   if (status == 0 && g4val_gate_failed(v))
      status = EXIT_FINDINGS;
   g4val_destroy(v);
   return status;
}

/* `record`: the canonical record of every execbuf in the files, in
 * (stream, execbuf) order whatever the order of the arguments (the shim
 * writes one file per execbuf, exec-<pid>-<stream>-<seq>.g4x).
 */
struct record_item {
   uint64_t stream, seq;
   const char *path;
   uint32_t index;
};

static int
cmp_record_item(const void *pa, const void *pb)
{
   const struct record_item *a = pa, *b = pb;
   if (a->stream != b->stream)
      return a->stream < b->stream ? -1 : 1;
   if (a->seq != b->seq)
      return a->seq < b->seq ? -1 : 1;
   return strcmp(a->path, b->path);
}

static int
cmd_record(int argc, char **argv)
{
   struct g4val_options opts;
   g4val_options_init(&opts);
   opts.flags |= G4VAL_OPT_QUIET | G4VAL_OPT_NO_RULES;
   const char *out = NULL;
   int first = argc;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--debug") == 0 && i + 1 < argc) {
         setenv("G4VAL_RECORD_DEBUG", argv[++i], 1);
      } else if (strcmp(argv[i], "--rules") == 0) {
         opts.flags &= ~G4VAL_OPT_NO_RULES;
      } else if (argv[i][0] == '-') {
         usage(stderr);
         return EXIT_USAGE;
      } else if (out == NULL) {
         out = argv[i];
      } else {
         first = i;
         break;
      }
   }
   if (out == NULL || first >= argc) {
      usage(stderr);
      return EXIT_USAGE;
   }

   /* A directory stands for the .g4x files in it (a shim capture
    * directory can hold more files than a command line).
    */
   void *names = ralloc_context(NULL);
   struct util_dynarray files;
   util_dynarray_init(&files, names);
   for (int i = first; i < argc; i++) {
      DIR *dir = opendir(argv[i]);
      if (dir == NULL) {
         util_dynarray_append(&files, (const char *)argv[i]);
         continue;
      }
      const size_t ext_len = strlen(G4VAL_CAPTURE_EXT);
      for (struct dirent *de; (de = readdir(dir)) != NULL;) {
         const size_t len = strlen(de->d_name);
         if (len > ext_len && strcmp(de->d_name + len - ext_len, G4VAL_CAPTURE_EXT) == 0) {
            const char *p = ralloc_asprintf(names, "%s/%s", argv[i], de->d_name);
            util_dynarray_append(&files, (const char *)p);
         }
      }
      closedir(dir);
   }

   /* Pass 1: the order. */
   const uint32_t max_items = 1u << 22;
   struct record_item *items = NULL;
   uint32_t count = 0, cap_items = 0;
   uint32_t pci = 0;
   util_dynarray_foreach(&files, const char *, fp) {
      const char *path = *fp;
      void *ctx = ralloc_context(NULL);
      struct g4val_capture **caps = NULL;
      uint32_t n = 0;
      const int ret = g4val_capture_read_file(path, ctx, &caps, &n);
      if (ret != G4VAL_OK) {
         fprintf(stderr, "%s: %s\n", path, g4val_status_string(ret));
         ralloc_free(ctx);
         ralloc_free(names);
         free(items);
         return EXIT_USAGE;
      }
      for (uint32_t c = 0; c < n && count < max_items; c++) {
         if (count == cap_items) {
            cap_items = cap_items ? cap_items * 2 : 256;
            struct record_item *grown = realloc(items, sizeof(*items) * cap_items);
            if (grown == NULL) {
               free(items);
               ralloc_free(ctx);
               ralloc_free(names);
               return EXIT_USAGE;
            }
            items = grown;
         }
         items[count++] = (struct record_item) {
            caps[c]->stream, caps[c]->seq, path, c,
         };
         if (pci == 0)
            pci = caps[c]->pci_id;
      }
      ralloc_free(ctx);
   }
   qsort(items, count, sizeof(*items), cmp_record_item);

   opts.pci_id = pci;
   opts.record_path = out;
   char err[256] = "";
   struct g4val *v = g4val_create(&opts, err, sizeof(err));
   if (v == NULL) {
      fprintf(stderr, "g4val: %s\n", err);
      free(items);
      ralloc_free(names);
      return EXIT_USAGE;
   }

   /* Pass 2: record in order (a file is read again for each of its
    * execbufs only when it holds several).
    */
   int status = 0;
   const char *loaded = NULL;
   void *ctx = NULL;
   struct g4val_capture **caps = NULL;
   uint32_t n = 0;
   for (uint32_t k = 0; k < count && status == 0; k++) {
      if (loaded != items[k].path) {
         ralloc_free(ctx);
         ctx = ralloc_context(NULL);
         if (g4val_capture_read_file(items[k].path, ctx, &caps, &n) != G4VAL_OK) {
            status = EXIT_USAGE;
            break;
         }
         loaded = items[k].path;
      }
      if (items[k].index >= n)
         continue;
      const int ret = g4val_check_execbuf(v, caps[items[k].index], NULL);
      if (ret != G4VAL_OK) {
         fprintf(stderr, "%s [%u]: %s\n", items[k].path, items[k].index + 1,
                 g4val_status_string(ret));
         status = EXIT_USAGE;
      }
   }
   ralloc_free(ctx);
   if (!(opts.flags & G4VAL_OPT_NO_RULES))
      g4val_report_text(v, stdout);
   fprintf(stderr, "record: %u execbufs -> %s\n", count, out);
   g4val_destroy(v);
   free(items);
   ralloc_free(names);
   return status;
}

static int
cmd_diff(int argc, char **argv)
{
   const char *paths[2] = { NULL, NULL };
   const char *jsonl = NULL;
   int n = 0;
   for (int i = 0; i < argc; i++) {
      if (strcmp(argv[i], "--jsonl") == 0 && i + 1 < argc) {
         jsonl = argv[++i];
      } else if (argv[i][0] != '-' && n < 2) {
         paths[n++] = argv[i];
      } else {
         usage(stderr);
         return EXIT_USAGE;
      }
   }
   if (n != 2) {
      usage(stderr);
      return EXIT_USAGE;
   }
   FILE *j = NULL;
   if (jsonl != NULL && (j = fopen(jsonl, "w")) == NULL) {
      fprintf(stderr, "%s: cannot write\n", jsonl);
      return EXIT_USAGE;
   }
   struct g4val_diff_summary sum;
   memset(&sum, 0, sizeof(sum));
   const int ret = g4val_diff_files(paths[0], paths[1], stdout, j, &sum);
   if (j != NULL)
      fclose(j);
   if (ret == G4VAL_ERR_NOT_IMPLEMENTED) {
      fprintf(stderr, "diff: not implemented yet (P5)\n");
      return EXIT_NOT_IMPLEMENTED;
   }
   if (ret < 0) {
      fprintf(stderr, "diff: %s\n", g4val_status_string(ret));
      return EXIT_USAGE;
   }
   return ret == 0 ? 0 : EXIT_FINDINGS;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      usage(stderr);
      return EXIT_USAGE;
   }
   const char *cmd = argv[1];
   argc -= 2;
   argv += 2;
   if (strcmp(cmd, "print") == 0)
      return cmd_print(argc, argv);
   if (strcmp(cmd, "selftest") == 0)
      return cmd_selftest(argc, argv);
   if (strcmp(cmd, "rules") == 0)
      return cmd_rules(argc, argv);
   if (strcmp(cmd, "check") == 0)
      return cmd_check(argc, argv);
   if (strcmp(cmd, "diff") == 0)
      return cmd_diff(argc, argv);
   if (strcmp(cmd, "record") == 0)
      return cmd_record(argc, argv);
   if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
      usage(stdout);
      return 0;
   }
   usage(stderr);
   return EXIT_USAGE;
}
