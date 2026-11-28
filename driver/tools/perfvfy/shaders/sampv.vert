#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
/* samplers (VS): point k at pixel (k, 0) of a 64x1 target, coloured with
 * lookup k of samp_lookups.glsl.
 */
#include "samp_lookups.glsl"
layout(location = 0) flat out vec4 c;
void main()
{
   const int k = gl_VertexIndex;
   gl_Position = vec4((float(k) + 0.5) / 32.0 - 1.0, 0.0, 0.0, 1.0);
   gl_PointSize = 1.0;
   c = lookup(k);
}
