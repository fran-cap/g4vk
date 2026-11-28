#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
layout(push_constant) uniform PC { vec2 cell; float grid; float pad; vec4 add; } pc;
layout(set = 1, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 o;
void main()
{
   o = texelFetch(tex, ivec2(gl_FragCoord.xy), 0) + pc.add;
}
