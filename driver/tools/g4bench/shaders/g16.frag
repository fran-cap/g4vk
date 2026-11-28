#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// geom vue6 / vue6line: reads all sixteen of g16c.vert's outputs.
layout(location = 0) in vec4 o[16];
layout(location = 0) out vec4 color;
void main()
{
   vec4 s = vec4(0.0);
   for (int i = 0; i < 16; i++)
      s += o[i];
   color = vec4(s.xyz * 0.25, 1.0);
}
