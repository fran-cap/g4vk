#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(set = 0, binding = 1) uniform FU { vec4 f; } fu;
layout(set = 1, binding = 0) uniform sampler2D tex;
layout(set = 1, binding = 1) uniform samplerBuffer tb;
layout(location = 0) in vec4 vcol;
layout(location = 0) out vec4 o;
void main()
{
   o = vec4(texelFetch(tb, 1).r, fu.f.g, texture(tex, vec2(1.25, 0.5)).b, vcol.a);
}
