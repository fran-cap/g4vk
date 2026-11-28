#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// geom var8x1 / var8x8: eight interpolated vec4 outputs, each a function
// of the vertex (not draw-uniform), in separate variables so that a linker
// can drop the ones the FS does not read.
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
layout(push_constant) uniform PC { vec4 xf; vec4 tint; } pc;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
layout(location = 2) out vec4 o2;
layout(location = 3) out vec4 o3;
layout(location = 4) out vec4 o4;
layout(location = 5) out vec4 o5;
layout(location = 6) out vec4 o6;
layout(location = 7) out vec4 o7;
void main()
{
   gl_Position = vec4(pos * pc.xf.xy + pc.xf.zw, 0.0, 1.0);
   const vec4 a = vec4(uv, 1.0 - uv) * pc.tint;
   o0 = a;
   o1 = a.yzwx * 0.5;
   o2 = a.zwxy * 0.25;
   o3 = a.wxyz * 0.125;
   o4 = a * 0.0625;
   o5 = a.yzwx * 0.03125;
   o6 = a.zwxy * 0.015625;
   o7 = a.wxyz * 0.0078125;
}
