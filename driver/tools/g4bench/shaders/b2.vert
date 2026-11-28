#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// b.vert with the colour channels rotated: the same interface and
// descriptors, a different program (toggle vsswap).
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
layout(push_constant) uniform PC { vec4 xf; vec4 tint; } pc;
layout(set = 0, binding = 0) uniform U { vec4 color; vec4 off; } u;
layout(location = 0) out vec2 vuv;
layout(location = 1) out vec4 vcol;
void main()
{
   gl_Position = vec4(pos * pc.xf.xy + pc.xf.zw + u.off.xy, 0.0, 1.0);
   vuv = uv * u.off.zw;
   vcol = (u.color * pc.tint).gbra;
}
