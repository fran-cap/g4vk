/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0 (interfaces).  Parser for the syntax of .g4t test files
 * (tests/README.md, "File syntax"): entries "key[qualifier]: value" and
 * "key: |" blocks.  The meaning of the keys is up to the callers ("g4sim
 * eu", P1; g4sim_vkrun, P4).
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "g4sim_private.h"

static void PRINTFLIKE(4, 5)
set_err(char *err, size_t err_size, const char *name, const char *fmt, ...)
{
   if (err == NULL || err_size == 0)
      return;
   int n = snprintf(err, err_size, "%s: ", name);
   if (n < 0 || (size_t)n >= err_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(err + n, err_size - n, fmt, ap);
   va_end(ap);
}

static bool
is_key_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_' || c == '.';
}

static bool
is_blank_line(const char *s, size_t len)
{
   for (size_t i = 0; i < len; i++) {
      if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r')
         return false;
   }
   return true;
}

/* Line [s, s + len) without a trailing CR. */
static size_t
line_len(const char *s, const char *end)
{
   const char *nl = memchr(s, '\n', end - s);
   size_t len = nl ? (size_t)(nl - s) : (size_t)(end - s);
   if (len > 0 && s[len - 1] == '\r')
      len--;
   return len;
}

static const char *
next_line(const char *s, const char *end)
{
   const char *nl = memchr(s, '\n', end - s);
   return nl ? nl + 1 : end;
}

enum g4_status
g4t_parse_text(struct g4t_file *f, const char *name, const char *text,
               char *err, size_t err_size)
{
   memset(f, 0, sizeof(*f));
   snprintf(f->path, sizeof(f->path), "%s", name);

   const size_t len = strlen(text);
   /* Output strings: each input byte at most once, plus a NUL per entry
    * and a newline per block line (bounded by the input length).
    */
   char *pool = malloc(2 * len + 64);
   if (pool == NULL)
      return G4_ERR_NOMEM;
   f->text = pool;
   size_t used = 0;
   unsigned cap = 0;

   const char *end = text + len;
   unsigned lineno = 0;
   const char *s = text;
   while (s < end) {
      lineno++;
      const size_t l = line_len(s, end);
      const char *next = next_line(s, end);

      if (is_blank_line(s, l)) {
         s = next;
         continue;
      }
      size_t i = 0;
      while (i < l && (s[i] == ' ' || s[i] == '\t'))
         i++;
      if (s[i] == '#') {
         s = next;
         continue;
      }
      if (i > 0) {
         set_err(err, err_size, f->path,
                 "%u: indented line outside a block", lineno);
         goto fail;
      }

      /* key */
      size_t k = 0;
      while (k < l && is_key_char(s[k]))
         k++;
      if (k == 0) {
         set_err(err, err_size, f->path, "%u: expected 'key: value'",
                 lineno);
         goto fail;
      }
      size_t q0 = 0, q1 = 0, p = k;
      if (p < l && s[p] == '[') {
         q0 = p + 1;
         while (p < l && s[p] != ']')
            p++;
         if (p == l) {
            set_err(err, err_size, f->path, "%u: missing ']'", lineno);
            goto fail;
         }
         q1 = p;
         p++;
      }
      if (p >= l || s[p] != ':') {
         set_err(err, err_size, f->path, "%u: expected ':' after the key",
                 lineno);
         goto fail;
      }
      p++;

      if (f->num_entries == cap) {
         cap = cap ? 2 * cap : 16;
         struct g4t_entry *e = realloc(f->entry, cap * sizeof(*e));
         if (e == NULL) {
            g4t_free(f);
            return G4_ERR_NOMEM;
         }
         f->entry = e;
      }
      struct g4t_entry *e = &f->entry[f->num_entries++];
      memset(e, 0, sizeof(*e));
      e->line = lineno;
      e->key = pool + used;
      memcpy(pool + used, s, k);
      used += k;
      pool[used++] = '\0';
      if (q1 > q0) {
         e->qualifier = pool + used;
         memcpy(pool + used, s + q0, q1 - q0);
         used += q1 - q0;
         pool[used++] = '\0';
      }

      /* value, trimmed */
      while (p < l && (s[p] == ' ' || s[p] == '\t'))
         p++;
      size_t vend = l;
      while (vend > p && (s[vend - 1] == ' ' || s[vend - 1] == '\t'))
         vend--;

      if (vend - p == 1 && s[p] == '|') {
         /* Block: the following indented or blank lines. */
         e->is_block = true;
         e->value = pool + used;
         const char *b = next;
         size_t indent = 0;
         bool have_indent = false;
         size_t text_end = used;   /* end of the last non-blank line */
         unsigned bline = lineno;
         while (b < end) {
            const size_t bl = line_len(b, end);
            if (!is_blank_line(b, bl) && b[0] != ' ' && b[0] != '\t')
               break;
            bline++;
            if (is_blank_line(b, bl)) {
               if (have_indent)
                  pool[used++] = '\n';
            } else {
               size_t ind = 0;
               while (ind < bl && (b[ind] == ' ' || b[ind] == '\t'))
                  ind++;
               if (!have_indent) {
                  indent = ind;
                  have_indent = true;
               }
               if (ind < indent) {
                  set_err(err, err_size, f->path,
                          "%u: block line indented less than the first",
                          bline);
                  goto fail;
               }
               memcpy(pool + used, b + indent, bl - indent);
               used += bl - indent;
               pool[used++] = '\n';
               text_end = used;
            }
            b = next_line(b, end);
         }
         used = text_end;           /* drop trailing blank lines */
         pool[used++] = '\0';
         lineno = bline;
         s = b;
         continue;
      }

      e->value = pool + used;
      memcpy(pool + used, s + p, vend - p);
      used += vend - p;
      pool[used++] = '\0';
      s = next;
   }
   return G4_OK;

fail:
   g4t_free(f);
   return G4_ERR_INVALID;
}

enum g4_status
g4t_parse_file(struct g4t_file *f, const char *path, char *err,
               size_t err_size)
{
   memset(f, 0, sizeof(*f));
   FILE *fp = fopen(path, "rb");
   if (fp == NULL) {
      set_err(err, err_size, path, "cannot open");
      return G4_ERR_IO;
   }
   char *buf = NULL;
   size_t len = 0, cap = 0;
   for (;;) {
      if (len + 4096 + 1 > cap) {
         cap = cap ? 2 * cap : 8192;
         char *nb = realloc(buf, cap);
         if (nb == NULL) {
            free(buf);
            fclose(fp);
            return G4_ERR_NOMEM;
         }
         buf = nb;
      }
      size_t n = fread(buf + len, 1, 4096, fp);
      len += n;
      if (n < 4096)
         break;
   }
   const bool failed = ferror(fp);
   fclose(fp);
   if (failed) {
      free(buf);
      set_err(err, err_size, path, "read error");
      return G4_ERR_IO;
   }
   buf[len] = '\0';
   if (strlen(buf) != len) {
      free(buf);
      set_err(err, err_size, path, "NUL byte in a test file");
      return G4_ERR_INVALID;
   }
   enum g4_status s = g4t_parse_text(f, path, buf, err, err_size);
   free(buf);
   return s;
}

void
g4t_free(struct g4t_file *f)
{
   free(f->text);
   free(f->entry);
   memset(f, 0, sizeof(*f));
}

const struct g4t_entry *
g4t_get(const struct g4t_file *f, const char *key, unsigned n)
{
   for (unsigned i = 0; i < f->num_entries; i++) {
      if (strcmp(f->entry[i].key, key) == 0 && n-- == 0)
         return &f->entry[i];
   }
   return NULL;
}
