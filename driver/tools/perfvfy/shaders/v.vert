#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(push_constant) uniform PC { vec2 cell; float grid; float pad; vec4 add; } pc;
layout(set = 0, binding = 0) uniform VU { vec4 v; } vu;
layout(location = 0) in vec2 pos;
layout(location = 1) in vec4 acol;
layout(location = 0) out vec4 vcol;
void main()
{
   vec2 p = (pc.cell + pos) / pc.grid * 2.0 - 1.0;
   gl_Position = vec4(p, 0.0, 1.0);
   vcol = vec4(vu.v.r, 0.0, 0.0, acol.a);
}
