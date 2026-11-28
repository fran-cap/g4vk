#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// g4bench uboedge: modes 3-6 read the buffer in the FS.
#extension GL_EXT_scalar_block_layout : require
layout(push_constant) uniform PC { int row; int base; int mode; } pc;
layout(set = 0, binding = 0, std140) uniform U { vec4 v[2048]; } u;
layout(set = 0, binding = 1, scalar) uniform S { float pad; vec4 v[1023]; } s;
layout(set = 0, binding = 2, std430) readonly buffer B { float f[]; } b;
layout(location = 0) flat in uvec4 o;
layout(location = 1) flat in int idx;
layout(location = 0) out uvec4 c;
void main()
{
   if (pc.mode == 3)
      c = floatBitsToUint(u.v[idx]);                     // dynamic, std140
   else if (pc.mode == 4)
      c = floatBitsToUint(s.v[idx]);                     // dynamic, unaligned
   else if (pc.mode == 5)
      c = floatBitsToUint(u.v[300]);                     // constant, past the range
   else if (pc.mode == 6)
      c = uvec4(floatBitsToUint(b.f[idx]), 0u, 0u, 0u);  // storage buffer
   else
      c = o;
}
