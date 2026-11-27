/* samplers: lookup k (0..48) of 16 separate samplers with a 2D, a 1D and a
 * cube image in one shader, 49 (sampler, image class) pairs plus a texel
 * fetch (included by samp.frag and samp.vert; perfvfy.c samp_expect() has
 * the expected values).
 *   k  0..15  2D   sampler k,      (1.75, 0.5): outside in U
 *   k 16..31  1D   sampler k - 16, 0.5: inside (V of a 1D image unused)
 *   k 32..47  cube sampler k - 32, centre of face (k - 32) mod 6
 *   k 48      texelFetch of 2D level 2
 * Explicit LOD 0: the sampler's minLod = maxLod selects the level.
 */
layout(set = 0, binding = 0) uniform sampler s[16];
layout(set = 0, binding = 1) uniform texture2D t2;
layout(set = 0, binding = 2) uniform texture1D t1;
layout(set = 0, binding = 3) uniform textureCube tc;

vec3 face_dir(int f)
{
   return vec3(f == 0 ? 1.0 : f == 1 ? -1.0 : 0.0,
               f == 2 ? 1.0 : f == 3 ? -1.0 : 0.0,
               f == 4 ? 1.0 : f == 5 ? -1.0 : 0.0);
}

#define L2(i) if (k == i) r = textureLod(sampler2D(t2, s[i]), vec2(1.75, 0.5), 0.0);
#define L1(i) if (k == 16 + i) r = textureLod(sampler1D(t1, s[i]), 0.5, 0.0);
#define LC(i) if (k == 32 + i) r = textureLod(samplerCube(tc, s[i]), face_dir(i % 6), 0.0);
#define ALL(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15)

vec4 lookup(int k)
{
   vec4 r = vec4(0.0, 0.0, 1.0, 1.0);
   ALL(L2)
   ALL(L1)
   ALL(LC)
   if (k == 48)
      r = texelFetch(t2, ivec2(0, 0), 2);
   return r;
}
