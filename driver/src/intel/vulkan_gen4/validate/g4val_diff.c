/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (differential mode).  Stub from P0: g4val_diff_files()
 * reports "not implemented".
 *
 * To implement (design sections 4.4 and 4.6): read two .g4rec files
 * (g4val_record.h), match execbufs and draws on (stream, exec_seq,
 * draw_ordinal), report DIFF and STRUCTURE groups to @out and @jsonl.
 * Callable: the record reader P5 adds to g4val_record.c, the spec (field
 * decode of blobs), intel_disassemble for kernels.
 */

#include "g4val_priv.h"
#include "g4val_record.h"

int
g4val_diff_files(const char *path_a, const char *path_b, FILE *out,
                 FILE *jsonl, struct g4val_diff_summary *summary)
{
   (void)path_a;
   (void)path_b;
   (void)out;
   (void)jsonl;
   if (summary != NULL)
      memset(summary, 0, sizeof(*summary));
   return G4VAL_ERR_NOT_IMPLEMENTED;
}
