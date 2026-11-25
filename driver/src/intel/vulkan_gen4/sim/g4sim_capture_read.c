/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3 (capture hook).  Reader of .g4c captures (g4sim_capture_format.h); "g4sim info".
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P3 (capture hook) implements it.  The contract is
 * in g4sim_private.h sections 3 and 6.
 */

#include <string.h>

#include "g4sim_private.h"

enum g4_status
g4c_open(struct g4c_file *f, const char *path, char *err, size_t err_size)
{
   (void)path;
   (void)err;
   (void)err_size;
   memset(f, 0, sizeof(*f));
   return G4_ERR_STUB;
}

enum g4_status
g4c_open_memory(struct g4c_file *f, const void *data, size_t size,
                char *err, size_t err_size)
{
   (void)data;
   (void)size;
   (void)err;
   (void)err_size;
   memset(f, 0, sizeof(*f));
   return G4_ERR_STUB;
}

void
g4c_close(struct g4c_file *f)
{
   (void)f;
}

const void *
g4c_range(const struct g4c_file *f, const void *fixed, uint32_t offset,
          uint32_t size)
{
   (void)f;
   (void)fixed;
   (void)offset;
   (void)size;
   return NULL;
}

const struct g4c_chunk_ref *
g4c_find(const struct g4c_file *f, uint32_t fourcc, unsigned n)
{
   (void)f;
   (void)fourcc;
   (void)n;
   return NULL;
}

enum g4_status
g4c_decode_kernel(const struct g4c_file *f, enum g4_stage stage,
                  const struct intel_device_info *devinfo,
                  const struct elk_isa_info *isa, struct g4_kernel *k)
{
   (void)f;
   (void)stage;
   (void)devinfo;
   (void)isa;
   (void)k;
   return G4_ERR_STUB;
}

int
g4sim_cmd_info(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim info: not implemented (P3)\n");
   return 3;
}
