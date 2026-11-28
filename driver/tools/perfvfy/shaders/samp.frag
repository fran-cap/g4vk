#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
/* samplers (FS): lookup k = x of samp_lookups.glsl at pixel (x, 0). */
#include "samp_lookups.glsl"
layout(location = 0) out vec4 o;
void main()
{
   o = lookup(int(gl_FragCoord.x));
}
