#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* samplers (VS): the colour of samp.vert. */
layout(location = 0) flat in vec4 c;
layout(location = 0) out vec4 o;
void main()
{
   o = c;
}
