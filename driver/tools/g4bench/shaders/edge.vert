#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// g4bench uboedge: one point per pixel; modes 1 and 2 read the buffer in
// the VS (dynamic index), the others pass the index to the FS.
#extension GL_EXT_scalar_block_layout : require
layout(push_constant) uniform PC { int row; int base; int mode; } pc;
layout(set = 0, binding = 0, std140) uniform U { vec4 v[2048]; } u;
// Scalar layout (not claimed by g4vk): v[i] at 4 + 16 i, so v[255] starts
// 12 bytes before the end of a 4096-byte range.
layout(set = 0, binding = 1, scalar) uniform S { float pad; vec4 v[1023]; } s;
layout(location = 0) flat out uvec4 o;
layout(location = 1) flat out int idx;
void main()
{
   int x = gl_VertexIndex;
   gl_Position = vec4((float(x) + 0.5) / 16.0 - 1.0,
                      (float(pc.row) + 0.5) / 32.0 - 1.0, 0.0, 1.0);
   gl_PointSize = 1.0;
   idx = pc.base + x;
   o = uvec4(0u);
   if (pc.mode == 1)
      o = floatBitsToUint(u.v[pc.base + x]);
   else if (pc.mode == 2)
      o = floatBitsToUint(s.v[pc.base + x]);
}
