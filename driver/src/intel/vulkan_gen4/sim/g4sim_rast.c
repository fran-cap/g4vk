/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Minimal rasteriser
 * (design 7.3 step 5): triangles only, edge functions on 8 subpixel bits,
 * the top-left rule, 2x2 subspans in scan order.
 *
 * Coordinates are the hardware's screen space: the Vulkan framebuffer
 * coordinates minus the destination origin bias of SF_STATE (0.5, 0.5 as
 * the driver programs it), so that pixel (x, y) is sampled at the integer
 * point (x, y) (PRM V2 7.3.3: with a bias of 0.5 "pixels are sampled on a
 * half integer grid", the OpenGL/Vulkan pixel centre).  The rule is the
 * upper-left one (RASTRULE_UPPER_LEFT, PRM V2 7.3.4 figure 7-9), which is
 * also Vulkan's top-left convention for a framebuffer with Y down: a sample
 * exactly on an edge belongs to the triangle when the edge is a top edge
 * (horizontal, the triangle below it) or a left edge.
 *
 * Subpixel precision: vertex positions are snapped to 1/256 pixel
 * (round to nearest), the value design 7.3 names; lavapipe snaps to 8 bits
 * as well (llvmpipe FIXED_ORDER 8).  The GM45's own precision for
 * triangle setup is not in the local PRM text (behaviour choice, listed in
 * the P5 notes).
 */

#include <math.h>
#include <stdlib.h>

#include "g4sim_p5.h"

#define SUBPIXEL_BITS 8
#define ONE (1 << SUBPIXEL_BITS)

struct fixed_vertex {
   int64_t x, y;
};

/* cross(b - a, p - a): positive inside for a positively oriented triangle. */
static int64_t
edge(const struct fixed_vertex *a, const struct fixed_vertex *b, int64_t px,
     int64_t py)
{
   return (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
}

/* Top or left edge of a positively oriented triangle (Y down). */
static bool
top_left(const struct fixed_vertex *a, const struct fixed_vertex *b)
{
   const int64_t dx = b->x - a->x, dy = b->y - a->y;
   return (dy == 0 && dx > 0) || dy < 0;
}

static bool
inside(const struct fixed_vertex v[3], const bool tl[3], int64_t px, int64_t py)
{
   for (unsigned e = 0; e < 3; e++) {
      const int64_t d = edge(&v[e], &v[(e + 1) % 3], px, py);
      if (d < 0 || (d == 0 && !tl[e]))
         return false;
   }
   return true;
}

bool
g4_rasterize_triangle(const struct g4_raster_params *p,
                      const struct g4_svertex *const sv[3],
                      struct g4_subspan **out, unsigned *count,
                      unsigned *capacity)
{
   struct fixed_vertex v[3];
   for (unsigned i = 0; i < 3; i++) {
      v[i].x = (int64_t)llround((double)sv[i]->x * ONE);
      v[i].y = (int64_t)llround((double)sv[i]->y * ONE);
   }
   int64_t area = edge(&v[0], &v[1], v[2].x, v[2].y);
   if (area == 0)
      return true; /* degenerate: removed by the SF unit */
   if (area < 0) {
      const struct fixed_vertex tmp = v[1];
      v[1] = v[2];
      v[2] = tmp;
   }
   bool tl[3];
   for (unsigned e = 0; e < 3; e++)
      tl[e] = top_left(&v[e], &v[(e + 1) % 3]);

   int64_t minx = v[0].x, maxx = v[0].x, miny = v[0].y, maxy = v[0].y;
   for (unsigned i = 1; i < 3; i++) {
      minx = v[i].x < minx ? v[i].x : minx;
      maxx = v[i].x > maxx ? v[i].x : maxx;
      miny = v[i].y < miny ? v[i].y : miny;
      maxy = v[i].y > maxy ? v[i].y : maxy;
   }
   /* Pixels whose sample point (integer) lies in the bounding box. */
   int64_t x0 = (minx + ONE - 1) >> SUBPIXEL_BITS, x1 = (maxx >> SUBPIXEL_BITS) + 1;
   int64_t y0 = (miny + ONE - 1) >> SUBPIXEL_BITS, y1 = (maxy >> SUBPIXEL_BITS) + 1;
   if (x0 < p->clip_x0) x0 = p->clip_x0;
   if (y0 < p->clip_y0) y0 = p->clip_y0;
   if (x1 > p->clip_x1) x1 = p->clip_x1;
   if (y1 > p->clip_y1) y1 = p->clip_y1;
   if (x0 >= x1 || y0 >= y1)
      return true;

   for (int64_t sy = y0 & ~1ll; sy < y1; sy += 2) {
      for (int64_t sx = x0 & ~1ll; sx < x1; sx += 2) {
         uint8_t covered = 0;
         for (unsigned i = 0; i < 4; i++) {
            const int64_t px = sx + (i & 1), py = sy + (i >> 1);
            if (px < x0 || px >= x1 || py < y0 || py >= y1)
               continue;
            if (inside(v, tl, px * ONE, py * ONE))
               covered |= (uint8_t)(1u << i);
         }
         if (!covered)
            continue;
         if (*count == *capacity) {
            const unsigned ncap = *capacity ? *capacity * 2 : 256;
            struct g4_subspan *n = realloc(*out, ncap * sizeof(**out));
            if (n == NULL)
               return false;
            *out = n;
            *capacity = ncap;
         }
         (*out)[(*count)++] = (struct g4_subspan){
            .x = (uint16_t)sx, .y = (uint16_t)sy, .covered = covered,
         };
      }
   }
   return true;
}
