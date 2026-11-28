#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// geom vue5: fifteen vec4 outputs
// plus eight clip distances.  With the 3-slot Gen4 VUE header that is 20
// slots: a 5-unit VUE, the largest the VS/CLIP limit takes
// (genX_draw.c urb_limits).  gl_ClipDistance[0] clips the left
// quarter of every triangle's u range.
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
layout(push_constant) uniform PC { vec4 xf; vec4 tint; } pc;
layout(location = 0) out vec4 o[15];
out float gl_ClipDistance[8];
void main()
{
   gl_Position = vec4(pos * pc.xf.xy + pc.xf.zw, 0.0, 1.0);
   const vec4 a = vec4(uv, 1.0 - uv) * pc.tint;
   for (int i = 0; i < 15; i++)
      o[i] = a.yzwx * (1.0 / float(16 << (i & 3))) + vec4(float(i) / 256.0);
   gl_ClipDistance[0] = uv.x - 0.25;
   for (int i = 1; i < 8; i++)
      gl_ClipDistance[i] = 1.0 + float(i);
}
