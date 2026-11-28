#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// geom pc: position and colour from push constants only, the VS of the
// GL comparison program (artifacts/perf/g4bench/gldraws.c): no UBO, no
// texture coordinate.
layout(location = 0) in vec2 pos;
layout(push_constant) uniform PC { vec4 xf; vec4 tint; } pc;
layout(location = 1) out vec4 vcol;
void main()
{
   gl_Position = vec4(pos * pc.xf.xy + pc.xf.zw, 0.0, 1.0);
   vcol = pc.tint;
}
