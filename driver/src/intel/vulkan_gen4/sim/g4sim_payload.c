/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Thread payload builders
 * (design 3.9, 7.3) for the FS (WM) and VS threads.  SF and CLIP payloads
 * belong to tier 3a.
 *
 * The register layout follows what elk's kernels expect, which is what
 * has run on the hardware:
 *
 * FS (elk_fs_thread_payload.cpp setup_fs_payload_gfx4,
 *     elk_fs_visitor.cpp emit_interpolation_setup_gfx4, assign_urb_setup):
 *   r0      r0.0[15:0] pixel mask copy (the kill mask elk starts from),
 *           r0.0[31:16] pixel mask; the other dwords are pointers and
 *           thread ids the kernel only copies into message headers
 *   r1      r1.0/r1.1 Xstart/Ystart (float), r1.2..r1.5 subspan origins
 *           (X in 15:0, Y in 31:16; elk reads them as words 4, 6, 8, 10 and
 *           5, 7, 9, 11), r1.6 bit 31 back facing and bits 4:0 the
 *           primitive topology (elk_fs_nir.cpp emit_frontfacing), r1.7 0
 *   r2..    source depth (2 registers), AA/stencil (1), destination depth
 *           (2), each only when present; in SIMD8 the second register of a
 *           pair holds no valid data (PRM V2 L15640-15642)
 *   grf_start (= dispatch_grf_start_reg[_16]) CURBE, curb_read_length
 *           registers
 *   then    setup data: two registers per FS input slot, dwords
 *           {Cx, Cy, -, C0} per component (g4sim_setup.c)
 *
 * VS (elk_vec4_vs_visitor setup_payload: r0, uniforms, attributes):
 *   r0      URB handles of vertex 0 and 1 in r0.0 and r0.1
 *   grf_start CURBE
 *   then    one register per attribute slot, vertex 0 in dwords 3:0,
 *           vertex 1 in dwords 7:4
 *
 * Only these registers are marked defined; everything else is undefined
 * (GRF_UNINIT on a read).  With a noise seed the opaque r0 fields and the
 * contents of every undefined register are filled from the seed, so that
 * two runs with different seeds differ exactly where a kernel depends on
 * data it must not depend on (NOISE_MISMATCH, design 6.3).
 */

#include <string.h>

#include "g4sim_p5.h"

static uint64_t
splitmix(uint64_t *s)
{
   uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
   z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
   z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
   return z ^ (z >> 31);
}

/* Fills every register's contents with the noise pattern of the seed
 * (contents only: definedness stays clear).
 */
static void
fill_noise(struct g4_thread *t, uint64_t seed)
{
   if (seed == 0)
      return;
   const uint32_t pattern = (seed & 1) ? 0x5a5a5a5au : 0xa5a5a5a5u;
   for (unsigned r = 0; r < G4_NUM_GRF; r++)
      for (unsigned d = 0; d < 8; d++)
         t->grf[r].ud[d] = pattern ^ (uint32_t)(r * 0x01010101u);
   for (unsigned r = 0; r < G4_NUM_MRF; r++)
      for (unsigned d = 0; d < 8; d++)
         t->mrf[r].ud[d] = pattern;
}

static void
define_reg(struct g4_thread *t, unsigned nr, uint32_t bytes)
{
   if (nr < G4_NUM_GRF)
      t->grf_def[nr] |= bytes;
}

static void
copy_regs(struct g4_thread *t, unsigned first, const g4_reg *src, unsigned n)
{
   for (unsigned i = 0; i < n && first + i < G4_NUM_GRF; i++) {
      t->grf[first + i] = src[i];
      t->grf_def[first + i] = 0xffffffffu;
   }
}

/* The opaque r0 dwords 1..7 (pointers, scratch space, thread ids). */
static void
fill_r0_opaque(struct g4_thread *t, uint64_t seed, unsigned first_dword)
{
   uint64_t s = seed;
   for (unsigned d = first_dword; d < 8; d++)
      t->grf[0].ud[d] = seed ? (uint32_t)splitmix(&s) & ~0x1fu : 0;
}

void
g4_build_fs_payload(struct g4_thread *t, const struct g4_fs_dispatch *d)
{
   fill_noise(t, d->noise_seed);

   /* r0 */
   t->grf[0].ud[0] = (uint32_t)d->pixel_mask | ((uint32_t)d->pixel_mask << 16);
   fill_r0_opaque(t, d->noise_seed, 1);
   t->grf_def[0] = 0xffffffffu;

   /* r1.  Bits of r1.6 other than back facing and the topology (depth,
    * stencil and AA "present" flags) are left 0: tier 1 delivers none of
    * that data except source depth, whose presence the kernel knows from
    * its key (elk never reads those flags; the runtime AA check reads bit
    * 26, which is 0 for triangles).
    */
   memset(&t->grf[1], 0, sizeof(t->grf[1]));
   t->grf[1].f[0] = d->start_x;
   t->grf[1].f[1] = d->start_y;
   for (unsigned ss = 0; ss < 4; ss++) {
      if (ss < d->width / 4)
         t->grf[1].ud[2 + ss] = (uint32_t)d->subspan_x[ss] |
                                ((uint32_t)d->subspan_y[ss] << 16);
   }
   /* Bits 4:0 (topology) are filled in by the replay, which knows the
    * draw (struct g4_fs_dispatch has no field for it).
    */
   t->grf[1].ud[6] = d->back_facing ? 1u << 31 : 0;
   t->grf_def[1] = 0xffffffffu;

   unsigned reg = 2;
   if (d->src_depth_present) {
      for (unsigned i = 0; i < 2 && reg + i < G4_NUM_GRF; i++) {
         if (i * 8 >= d->width)
            break; /* SIMD8: the second register carries no valid data */
         for (unsigned c = 0; c < 8; c++)
            t->grf[reg + i].f[c] = d->src_depth ? d->src_depth[i * 8 + c] : 0.0f;
         define_reg(t, reg + i, 0xffffffffu);
      }
      reg += 2;
   }
   if (d->aa_present)
      reg += 1;   /* AA alpha / stencil: no data in tier 1 (undefined) */
   if (d->dst_depth_present)
      reg += 2;   /* destination depth: no depth buffer in tier 1 (undefined) */
   (void)reg;    /* the CURBE starts at grf_start, which the caller checked */

   if (d->curbe != NULL)
      copy_regs(t, d->grf_start, d->curbe, d->curbe_regs);
   /* Setup data, all bytes defined; the replay then clears the definedness
    * of the bytes its setup step did not deliver (struct g4_setup.def),
    * since struct g4_fs_dispatch carries values only.
    */
   if (d->setup != NULL)
      copy_regs(t, d->grf_start + d->curbe_regs, d->setup, d->setup_regs);
}

void
g4_build_vs_payload(struct g4_thread *t, const struct g4_vs_dispatch *d)
{
   fill_noise(t, d->noise_seed);

   t->grf[0].ud[0] = d->urb_handle[0];
   t->grf[0].ud[1] = d->num_vertices > 1 ? d->urb_handle[1] : 0;
   fill_r0_opaque(t, d->noise_seed, 2);
   t->grf_def[0] = 0xffffffffu;

   if (d->curbe != NULL)
      copy_regs(t, d->grf_start, d->curbe, d->curbe_regs);
   const unsigned base = d->grf_start + d->curbe_regs;
   for (unsigned a = 0; a < d->num_attrs && base + a < G4_NUM_GRF; a++) {
      g4_reg *r = &t->grf[base + a];
      uint32_t def = 0;
      for (unsigned v = 0; v < 2; v++) {
         if (v >= d->num_vertices || d->attr[v] == NULL)
            continue;
         for (unsigned c = 0; c < 4; c++)
            r->ud[4 * v + c] = d->attr[v][a][c];
         def |= g4_dword_bytes(4 * v, 4);
      }
      t->grf_def[base + a] = def;
   }
}
