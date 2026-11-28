// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* samplers: lookup k (0..56) of 16 separate samplers with 2D, 1D, cube,
 * NPOT cube and depth images in one shader: more (sampler, lookup class)
 * SAMPLER_STATE entries than the 16 of a Gen4 message's Sampler Index,
 * with the fetch-class entries of the texture emulation among them
 * (included by samp.frag and samp.vert; perfvfy.c samp_expect() has the
 * expected values).  Samplers 0..13 filter (LINEAR), 14 and 15 compare
 * (LESS and GREATER).
 *   k  0..13  2D   sampler k,      (1.75, 0.5): outside in U
 *   k 14..27  1D   sampler k - 14, 0.5: inside (V of a 1D image unused)
 *   k 28..41  cube sampler k - 28, centre of face (k - 28) mod 6 (8x8:
 *             the native cube layout)
 *   k 42..47  NPOT cube (7x7: the 2D-array layout, lowered) sampler
 *             k - 42, centre of face k - 42
 *   k 48      texelFetch of 2D level 2
 *   k 49..52  depth 2D array, compare: layers 0, 1 with samplers 14, 15
 *             (per-texel compare, fetch class)
 *   k 53..56  depth cube, compare: faces 1, 4 with samplers 14, 15
 * Explicit LOD 0: the sampler's minLod = maxLod selects the level.
 */
layout(set = 0, binding = 0) uniform sampler s[16];
layout(set = 0, binding = 1) uniform texture2D t2;
layout(set = 0, binding = 2) uniform texture1D t1;
layout(set = 0, binding = 3) uniform textureCube tc;
layout(set = 0, binding = 4) uniform textureCube tcn;
layout(set = 0, binding = 5) uniform texture2DArray td;
layout(set = 0, binding = 6) uniform textureCube tdc;

vec3 face_dir(int f)
{
   return vec3(f == 0 ? 1.0 : f == 1 ? -1.0 : 0.0,
               f == 2 ? 1.0 : f == 3 ? -1.0 : 0.0,
               f == 4 ? 1.0 : f == 5 ? -1.0 : 0.0);
}

#define L2(i) if (k == i) r = textureLod(sampler2D(t2, s[i]), vec2(1.75, 0.5), 0.0);
#define L1(i) if (k == 14 + i) r = textureLod(sampler1D(t1, s[i]), 0.5, 0.0);
#define LC(i) if (k == 28 + i) r = textureLod(samplerCube(tc, s[i]), face_dir(i % 6), 0.0);
#define LN(i) if (k == 42 + i) r = textureLod(samplerCube(tcn, s[i]), face_dir(i), 0.0);
#define ALL(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13)

float shadow(int k)
{
   const int j = k - 49;
   if (j < 4) {
      const vec4 c = vec4(0.5, 0.5, float(j & 1), 0.5);
      return (j & 2) == 0 ? texture(sampler2DArrayShadow(td, s[14]), c)
                          : texture(sampler2DArrayShadow(td, s[15]), c);
   }
   const vec4 c = vec4(face_dir((j & 1) != 0 ? 4 : 1), 0.5);
   return (j & 2) == 0 ? texture(samplerCubeShadow(tdc, s[14]), c)
                       : texture(samplerCubeShadow(tdc, s[15]), c);
}

vec4 lookup(int k)
{
   vec4 r = vec4(0.0, 0.0, 1.0, 1.0);
   ALL(L2)
   ALL(L1)
   ALL(LC)
   LN(0) LN(1) LN(2) LN(3) LN(4) LN(5)
   if (k == 48)
      r = texelFetch(t2, ivec2(0, 0), 2);
   if (k >= 49 && k <= 56) {
      const float v = shadow(k);
      r = vec4(v, v, v, 1.0);
   }
   return r;
}
