#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// A second flat fragment shader: no descriptors, like flat.frag, so the
// program cache's descriptor words cannot tell the two apart (toggle fsswap).
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(location = 0) out vec4 color;
void main() { color = vcol.bgra; }
