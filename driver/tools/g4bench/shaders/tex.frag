#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(set = 0, binding = 1) uniform sampler2D t0;
layout(location = 0) out vec4 color;
void main() { color = vcol * texture(t0, vuv); }
