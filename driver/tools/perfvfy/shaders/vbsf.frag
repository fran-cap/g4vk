#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(location = 0) flat in vec4 vcol;
layout(location = 0) out vec4 o;
void main()
{
   o = vcol;
}