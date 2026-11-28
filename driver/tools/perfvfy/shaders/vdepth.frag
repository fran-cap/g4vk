#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* depthfilter: an 8x8 0/1 column pattern (odd columns 1).  R and G: the
 * plain 2D-array and cube lookups at u = 4/8 (texel boundary), 3.5/8 (a
 * 1-texel centre), 4.5/8 (a 0-texel centre), 3.75/8 (bilinear: 0.75) for
 * x mod 4 = 0..3; B and A: the shadow lookups (LESS_OR_EQUAL) at the
 * boundary with reference (floor(x / 4) + 0.5) / 10.
 */
layout(set = 0, binding = 0) uniform sampler2DArray d;
layout(set = 0, binding = 1) uniform samplerCube cd;
layout(set = 0, binding = 2) uniform sampler2DArrayShadow s;
layout(set = 0, binding = 3) uniform samplerCubeShadow cs;
layout(location = 0) out vec4 o;
void main()
{
   int k = int(mod(floor(gl_FragCoord.x), 4.0));
   float u = k == 0 ? 0.5 : k == 1 ? 3.5 / 8.0 : k == 2 ? 4.5 / 8.0 : 3.75 / 8.0;
   float ref = (floor(gl_FragCoord.x / 4.0) + 0.5) / 10.0;
   o = vec4(texture(d, vec3(u, 0.5, 1.0)).r,
            texture(cd, vec3(2.0 * u - 1.0, 0.0, 1.0)).r,
            texture(s, vec4(0.5, 0.5, 1.0, ref)),
            texture(cs, vec4(0.0, 0.0, 1.0, ref)));
}
