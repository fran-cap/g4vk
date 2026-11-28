#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(set = 0, binding = 1) uniform texture2D t0;
layout(set = 0, binding = 2) uniform sampler s0;
layout(location = 0) out vec4 color;
void main() { color = vcol * texture(sampler2D(t0, s0), vuv); }
