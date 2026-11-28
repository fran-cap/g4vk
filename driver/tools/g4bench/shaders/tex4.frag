#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(set = 0, binding = 1) uniform sampler2D t0;
layout(set = 0, binding = 2) uniform sampler2D t1;
layout(set = 0, binding = 3) uniform sampler2D t2;
layout(set = 0, binding = 4) uniform sampler2D t3;
layout(location = 0) out vec4 color;
void main()
{
   color = vcol * 0.25 * (texture(t0, vuv) + texture(t1, vuv * 1.5) +
                          texture(t2, vuv.yx) + texture(t3, vuv * 0.75 + 0.1));
}
