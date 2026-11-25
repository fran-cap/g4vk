/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  .g4x round trip: write, read, compare; several execbufs per
 * file; unknown chunks; truncation and corruption; contents-less objects.
 */

#include <stdlib.h>
#include <string.h>

#include "util/ralloc.h"
#include "util/u_dynarray.h"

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

/* Serialises @caps into a heap buffer through a temporary FILE. */
static uint8_t *
write_mem(const struct g4val_capture *const *caps, uint32_t count,
          unsigned flags, size_t *size)
{
   FILE *f = tmpfile();
   if (f == NULL)
      return NULL;
   for (uint32_t i = 0; i < count; i++) {
      const int ret = g4val_capture_write(f, caps[i], flags);
      CHECK(ret == G4VAL_OK, "write: %s", g4val_status_string(ret));
   }
   const long len = ftell(f);
   uint8_t *buf = malloc(len > 0 ? (size_t)len : 1);
   rewind(f);
   if (buf != NULL && len > 0 && fread(buf, 1, (size_t)len, f) != (size_t)len) {
      free(buf);
      buf = NULL;
   }
   fclose(f);
   *size = len > 0 ? (size_t)len : 0;
   return buf;
}

static void
round_trip(void *ctx, const struct g4val_capture *cap, unsigned flags,
           const char *what)
{
   size_t size;
   uint8_t *buf = write_mem(&cap, 1, flags, &size);
   CHECK(buf != NULL && size > 16, "%s: nothing written", what);
   if (buf == NULL)
      return;
   struct g4val_capture **caps = NULL;
   uint32_t count = 0;
   const int ret = g4val_capture_read_mem(buf, size, ctx, &caps, &count);
   CHECK(ret == G4VAL_OK, "%s: read: %s", what, g4val_status_string(ret));
   CHECK(count == 1, "%s: %u captures read", what, count);
   if (ret == G4VAL_OK && count == 1) {
      char why[256] = "";
      CHECK(g4val_capture_equal(cap, caps[0], why, sizeof(why)),
            "%s: differs after round trip: %s", what, why);
   }
   free(buf);
}

int
main(void)
{
   void *ctx = ralloc_context(NULL);

   struct g4t_golden_opts opts;
   g4t_golden_opts_default(&opts);
   struct g4val_capture *golden = g4t_build_golden(ctx, &opts, NULL);
   CHECK(golden != NULL, "golden execbuf not built");
   if (golden == NULL)
      return 1;
   CHECK(golden->ann != NULL && golden->ann->packet_count > 20,
         "golden annotation missing");
   CHECK(golden->site_count > 0, "golden sites missing");

   /* 1. Round trip, compressed (zstd when built in) and raw. */
   round_trip(ctx, golden, 0, "default");
   round_trip(ctx, golden, G4VAL_WRITE_NO_COMPRESS, "raw");

   /* 2. A capture without annotation, label or relocations. */
   opts.annotate = false;
   opts.blt = false;
   opts.seq = 2;
   struct g4val_capture *plain = g4t_build_golden(ctx, &opts, NULL);
   CHECK(plain != NULL && plain->ann == NULL, "plain execbuf");
   if (plain != NULL)
      round_trip(ctx, plain, 0, "plain");

   /* 3. Several execbufs in one file, read back in order. */
   if (plain != NULL) {
      const struct g4val_capture *pair[2] = { golden, plain };
      size_t size;
      uint8_t *buf = write_mem(pair, 2, 0, &size);
      struct g4val_capture **caps = NULL;
      uint32_t count = 0;
      const int ret = g4val_capture_read_mem(buf, size, ctx, &caps, &count);
      CHECK(ret == G4VAL_OK && count == 2, "two execbufs: %s, %u",
            g4val_status_string(ret), count);
      char why[256] = "";
      if (ret == G4VAL_OK && count == 2) {
         CHECK(g4val_capture_equal(golden, caps[0], why, sizeof(why)),
               "first of two: %s", why);
         CHECK(g4val_capture_equal(plain, caps[1], why, sizeof(why)),
               "second of two: %s", why);
      }

      /* 4. Every truncation fails cleanly (no crash, an error). */
      for (size_t cut = 0; buf != NULL && cut < size; cut += (cut < 64 ? 1 : 97)) {
         struct g4val_capture **c = NULL;
         uint32_t n = 0;
         const int r = g4val_capture_read_mem(buf, cut, ctx, &c, &n);
         /* A cut at a chunk boundary after a complete execbuf (or right
          * after the header) is a valid, shorter file.
          */
         CHECK(cut >= 16 ? (r != G4VAL_OK || n < 2) : r != G4VAL_OK,
               "truncated at %zu accepted with %u", cut, n);
      }

      /* 5. A damaged magic is refused. */
      if (buf != NULL) {
         buf[0] ^= 0xff;
         struct g4val_capture **c = NULL;
         uint32_t n = 0;
         CHECK(g4val_capture_read_mem(buf, size, ctx, &c, &n) == G4VAL_ERR_FORMAT,
               "bad magic accepted");
         buf[0] ^= 0xff;
      }
      free(buf);
   }

   /* 6. An unknown chunk between the header and the first EXEC is
    * skipped.
    */
   {
      size_t size;
      uint8_t *buf = write_mem((const struct g4val_capture *const *)&golden, 1,
                               0, &size);
      const uint8_t unknown[24] = {
         'Z', 'Z', 'Z', 'Z', 0, 0, 0, 0,  3, 0, 0, 0, 0, 0, 0, 0,
         1, 2, 3, 0, 0, 0, 0, 0,
      };
      uint8_t *buf2 = malloc(size + sizeof(unknown));
      if (buf != NULL && buf2 != NULL) {
         memcpy(buf2, buf, 16);
         memcpy(buf2 + 16, unknown, sizeof(unknown));
         memcpy(buf2 + 16 + sizeof(unknown), buf + 16, size - 16);
         struct g4val_capture **c = NULL;
         uint32_t n = 0;
         const int r = g4val_capture_read_mem(buf2, size + sizeof(unknown), ctx,
                                              &c, &n);
         char why[256] = "";
         CHECK(r == G4VAL_OK && n == 1 &&
               g4val_capture_equal(golden, c[0], why, sizeof(why)),
               "unknown chunk: %s %s", g4val_status_string(r), why);
      }
      free(buf);
      free(buf2);
   }

   /* 7. Metadata only. */
   {
      size_t size;
      uint8_t *buf = write_mem((const struct g4val_capture *const *)&golden, 1,
                               G4VAL_WRITE_NO_CONTENTS, &size);
      struct g4val_capture **c = NULL;
      uint32_t n = 0;
      const int r = buf ? g4val_capture_read_mem(buf, size, ctx, &c, &n) : -1;
      CHECK(r == G4VAL_OK && n == 1, "metadata only: %s", g4val_status_string(r));
      if (r == G4VAL_OK && n == 1) {
         bool none = true;
         for (uint32_t i = 0; i < c[0]->bo_count; i++)
            none &= c[0]->bos[i].map == NULL;
         CHECK(none, "metadata-only capture has contents");
         CHECK(c[0]->bo_count == golden->bo_count &&
               c[0]->bos[0].reloc_count == golden->bos[0].reloc_count,
               "metadata-only capture lost objects or relocations");
      }
      free(buf);
   }

   /* 8. Clone, and a one-byte difference is seen. */
   {
      struct g4val_capture *copy = g4val_capture_clone(ctx, golden);
      char why[256] = "";
      CHECK(copy != NULL && g4val_capture_equal(golden, copy, why, sizeof(why)),
            "clone differs: %s", why);
      if (copy != NULL) {
         uint8_t *map = g4val_capture_map_rw(copy, 1);
         map[100] ^= 1;
         CHECK(!g4val_capture_equal(golden, copy, why, sizeof(why)),
               "changed contents compare equal");
      }
   }

   /* 9. File helpers. */
   {
      char path[] = "g4val-test-capture.g4x";
      const struct g4val_capture *one[1] = { golden };
      CHECK(g4val_capture_write_file(path, one, 1, 0) == G4VAL_OK, "write_file");
      struct g4val_capture **c = NULL;
      uint32_t n = 0;
      CHECK(g4val_capture_read_file(path, ctx, &c, &n) == G4VAL_OK && n == 1,
            "read_file");
      remove(path);
   }

   ralloc_free(ctx);
   if (failures == 0)
      printf("g4val capture: all checks passed\n");
   return failures != 0;
}
