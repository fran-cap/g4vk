#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* views: slice ((x + 32 y) * 37) & (depth - 1) of a 3D view, NEAREST. */
layout(push_constant) uniform PC { int depth; } pc;
layout(set = 0, binding = 2) uniform sampler3D t;
layout(location = 0) out vec4 o;
void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy);
   int z = ((p.x + 32 * p.y) * 37) & (pc.depth - 1);
   o = texture(t, vec3(0.5, 0.5, (float(z) + 0.5) / float(pc.depth)));
}
