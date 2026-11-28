#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// Two colour outputs (toggle rtunused): the second render target is UNUSED
// in every other subpass, so the program's valid render-target mask changes.
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(location = 0) out vec4 color;
layout(location = 1) out vec4 color1;
void main() { color = vcol; color1 = vcol.gbra; }
