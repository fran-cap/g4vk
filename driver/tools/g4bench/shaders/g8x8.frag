#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// geom var8x8: reads all eight of g8.vert's outputs.
layout(location = 0) in vec4 o0;
layout(location = 1) in vec4 o1;
layout(location = 2) in vec4 o2;
layout(location = 3) in vec4 o3;
layout(location = 4) in vec4 o4;
layout(location = 5) in vec4 o5;
layout(location = 6) in vec4 o6;
layout(location = 7) in vec4 o7;
layout(location = 0) out vec4 color;
void main()
{
   const vec4 s = o0 + o1 + o2 + o3 + o4 + o5 + o6 + o7;
   color = vec4(s.xyz * 0.5, 1.0);
}
