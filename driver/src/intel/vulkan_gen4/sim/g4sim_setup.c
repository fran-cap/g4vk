/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Triangle setup in C
 * (design 7.3 step 4): the plane coefficients the WM delivers to the FS,
 * computed the way elk_compile_sf.c's triangle program computes them, and
 * placed where its URB write with transpose puts them.  In tier 3a the real
 * SF kernel runs as well and the two are compared.
 *
 * What the SF kernel does (elk_compile_sf.c elk_emit_tri_setup, at the
 * pinned commit):
 *   - vertex registers start at VUE slot 2 * ELK_SF_URB_ENTRY_READ_OFFSET
 *     (= 2); setup register i holds VUE slots 2i + 2 and 2i + 3;
 *     nr_setup_regs = (num_slots + 1) / 2 - 1;
 *   - copy_z_inv_w: dwords 2 and 3 of the first vertex register (slot 2,
 *     components z and w) are replaced by the fixed-function screen Z and
 *     1/W of the vertex;
 *   - flat slots (key interp_mode FLAT) take the provoking vertex's value
 *     in all three vertices;
 *   - SMOOTH slots are multiplied by 1/W of each vertex (perspective);
 *     SMOOTH and NOPERSPECTIVE slots get Cx = dA/dx, Cy = dA/dy:
 *       Cx = ((a1 - a0) * dy2 - (a2 - a0) * dy0) / det
 *       Cy = ((a2 - a0) * dx0 - (a1 - a0) * dx2) / det
 *     with dx0 = X1 - X0, dx2 = X2 - X0, dy0 = Y1 - Y0, dy2 = Y2 - Y0 from
 *     the fixed-function r1 (det: see below); other modes (FLAT, NONE)
 *     leave Cx/Cy unwritten (the MRF keeps the previous register's values:
 *     modelled as undefined);
 *   - C0 = a0 for every slot;
 *   - one URB write per setup register with transpose at offset 4i: WM
 *     registers 4i..4i+3 = {Cx, Cy, 0, C0} of slot 2i+2 components x,y |
 *     z,w, then slot 2i+3 x,y | z,w.
 * The FS reads its input slot n from WM registers 2n and 2n + 1
 * (elk_fs.cpp assign_urb_setup), i.e. VUE slot n + 2.
 *
 * Hardware values the SF kernel takes from the fixed function, modelled
 * here (choices listed in the P5 notes): V0 is the top-most vertex, the
 * left-most of those on a tie (PRM V2 7.5.1.1), V1 the next one clockwise;
 * det = dx0 * dy2 - dx2 * dy0; Xstart/Ystart = V0 in screen space after
 * the destination origin bias; Z after the viewport transform; 1/W from
 * the NDC slot the VS wrote.  Arithmetic in float as the kernel does
 * (multiply-accumulate in double, the accumulator being wider; 1/det as a
 * float division, the math function's INV being exact to 1 ULP).
 */

#include <math.h>
#include <string.h>

#include "compiler/elk/elk_compiler.h"
#include "g4sim_p5.h"

/* INTERP_MODE_* of enum glsl_interp_mode (compiler/shader_enums.h). */
#define MODE_NONE    INTERP_MODE_NONE
#define MODE_SMOOTH  INTERP_MODE_SMOOTH
#define MODE_FLAT    INTERP_MODE_FLAT
#define MODE_NOPERSP INTERP_MODE_NOPERSPECTIVE

static int
varying_of_slot(const struct g4_setup_params *p, unsigned slot)
{
   if (p->slot_to_varying == NULL || slot >= p->slot_to_varying_count)
      return ELK_VARYING_SLOT_PAD;
   return p->slot_to_varying[slot];
}

bool
g4_setup_check_inputs(struct g4_env *env, const struct g4_setup_params *p)
{
   const struct g4c_kern *fs = p->fs_kern;
   const int32_t *urb_setup =
      g4c_range(p->file, fs, fs->urb_setup_offset, fs->urb_setup_count * 4);
   if (urb_setup == NULL)
      return false;
   bool stop = false;
   for (unsigned v = 0; v < fs->urb_setup_count; v++) {
      const int32_t n = urb_setup[v];
      if (n < 0)
         continue;
      const unsigned slot = (unsigned)n + 2 * ELK_SF_URB_ENTRY_READ_OFFSET;
      const int have = varying_of_slot(p, slot);
      if (slot >= p->vue_num_slots) {
         stop |= g4_report(env, G4_CHECK_SETUP_SLOT_UNSET, NULL, NULL, UINT32_MAX, -1,
                           "the FS reads varying %u from setup slot %d (VUE slot %u); "
                           "the VS output has %u slots", v, n, slot, p->vue_num_slots);
      } else if (have != (int)v) {
         stop |= g4_report(env, G4_CHECK_SETUP_SLOT_UNSET, NULL, NULL, UINT32_MAX, -1,
                           "the FS reads varying %u from setup slot %d; the SF delivers "
                           "VUE slot %u there, which holds varying %d", v, n, slot, have);
      }
      if (2u * (unsigned)n + 1 >= p->wm_setup_regs) {
         stop |= g4_report(env, G4_CHECK_SETUP_SLOT_UNSET, NULL, NULL, UINT32_MAX, -1,
                           "the FS reads setup slot %d; the WM unit reads %u setup registers",
                           n, p->wm_setup_regs);
      }
   }
   return stop;
}

/* Value of component c of VUE slot s of vertex v as the SF kernel sees it
 * (after copy_z_inv_w), with definedness and poison.
 */
static float
vertex_value(const struct g4_svertex *v, unsigned s, unsigned c, bool *def,
             bool *poison)
{
   if (s == 2 * ELK_SF_URB_ENTRY_READ_OFFSET && c >= 2) {
      *def = true;
      *poison = false;
      return c == 2 ? v->z : v->inv_w;
   }
   if (s >= G4_MAX_VUE_SLOTS) {
      *def = false;
      *poison = false;
      return 0.0f;
   }
   *def = (v->vue->def[s] >> c) & 1;
   *poison = (v->vue->poison[s] >> c) & 1;
   return g4_bitsf(v->vue->d[s][c]);
}

enum g4_status
g4_setup_triangle(struct g4_env *env, const struct g4_setup_params *p,
                  const struct g4_svertex *const v[3], unsigned provoking,
                  bool back_facing, struct g4_setup *out)
{
   (void)env;
   memset(out, 0, sizeof(*out));
   out->back_facing = back_facing;

   /* SF vertex order: V0 top-most (least Y), left-most on a tie; then
    * clockwise on the screen (Y down), which is a positive
    * (X1 - X0) * (Y2 - Y0) - (X2 - X0) * (Y1 - Y0).
    */
   unsigned i0 = 0;
   for (unsigned i = 1; i < 3; i++) {
      if (v[i]->y < v[i0]->y || (v[i]->y == v[i0]->y && v[i]->x < v[i0]->x))
         i0 = i;
   }
   unsigned i1 = (i0 + 1) % 3, i2 = (i0 + 2) % 3;
   {
      const double cr = ((double)v[i1]->x - v[i0]->x) * ((double)v[i2]->y - v[i0]->y) -
                        ((double)v[i2]->x - v[i0]->x) * ((double)v[i1]->y - v[i0]->y);
      if (cr < 0) {
         const unsigned tmp = i1;
         i1 = i2;
         i2 = tmp;
      }
   }
   const struct g4_svertex *V[3] = { v[i0], v[i1], v[i2] };

   const float dx0 = V[1]->x - V[0]->x, dx2 = V[2]->x - V[0]->x;
   const float dy0 = V[1]->y - V[0]->y, dy2 = V[2]->y - V[0]->y;
   const float det = (float)((double)dx0 * dy2 - (double)dx2 * dy0);
   const float inv_det = 1.0f / det;

   out->xstart = V[0]->x;
   out->ystart = V[0]->y;
   {
      const float a1a0 = V[1]->z - V[0]->z, a2a0 = V[2]->z - V[0]->z;
      out->z0 = V[0]->z;
      out->dzdx = (float)((double)a1a0 * dy2 - (double)a2a0 * dy0) * inv_det;
      out->dzdy = (float)((double)a2a0 * dx0 - (double)a1a0 * dx2) * inv_det;
   }

   const unsigned read_off = ELK_SF_URB_ENTRY_READ_OFFSET;
   const unsigned nr_setup = p->vue_num_slots >= 2 * read_off
                                ? (p->vue_num_slots + 1) / 2 - read_off : 0;
   out->num_regs = p->wm_setup_regs < G4_MAX_SETUP_REGS ? p->wm_setup_regs
                                                        : G4_MAX_SETUP_REGS;

   for (unsigned i = 0; i < nr_setup; i++) {
      for (unsigned h = 0; h < 2; h++) {
         const unsigned s = (i + read_off) * 2 + h;
         const unsigned mode = p->sf_interp_mode != NULL && s < 65
                                  ? p->sf_interp_mode[s] : MODE_NONE;
         const bool persp = mode == MODE_SMOOTH;
         const bool linear = mode == MODE_SMOOTH || mode == MODE_NOPERSP;
         for (unsigned c = 0; c < 4; c++) {
            float a[3];
            bool def = true, poison = false;
            for (unsigned k = 0; k < 3; k++) {
               /* Flat shading copies the provoking vertex first. */
               const struct g4_svertex *src =
                  p->sf_contains_flat && mode == MODE_FLAT ? v[provoking] : V[k];
               bool d, pz;
               a[k] = vertex_value(src, s, c, &d, &pz);
               def &= d;
               poison |= pz;
               if (persp)
                  a[k] = a[k] * V[k]->inv_w;
            }
            float cx = 0.0f, cy = 0.0f;
            if (linear) {
               const float a1a0 = a[1] - a[0], a2a0 = a[2] - a[0];
               cx = (float)((double)a1a0 * dy2 - (double)a2a0 * dy0) * inv_det;
               cy = (float)((double)a2a0 * dx0 - (double)a1a0 * dx2) * inv_det;
            }
            /* attribute index within the setup register: h * 4 + c; WM
             * register 4i + (h * 4 + c) / 2, half (c & 1).
             */
            const unsigned wm = 4 * i + (h * 4 + c) / 2;
            if (wm >= G4_MAX_SETUP_REGS)
               continue;
            const unsigned d0 = (c & 1) * 4;
            g4_reg *r = &out->reg[wm];
            r->f[d0 + 0] = cx;
            r->f[d0 + 1] = cy;
            r->f[d0 + 2] = 0.0f;
            r->f[d0 + 3] = a[0];
            uint32_t bytes = g4_dword_bytes(d0 + 2, 1);
            if (def)
               bytes |= g4_dword_bytes(d0 + 3, 1) | (linear ? g4_dword_bytes(d0, 2) : 0);
            out->def[wm] |= bytes;
            if (poison)
               out->poison[wm] |= g4_dword_bytes(d0, 4) & bytes;
         }
      }
   }
   return G4_OK;
}
