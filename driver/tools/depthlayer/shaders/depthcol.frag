#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* Computed depth and a colour output (the form that hung the G45 at
 * Minimum Array Element 1, STATUS item 16).
 */
layout(push_constant) uniform P { float scale; } pc;
layout(location = 0) out vec4 o;
void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy);
   gl_FragDepth = float((p.x * 7 + p.y * 13) & 1023) * pc.scale + 0.125;
   o = vec4(float(p.x & 255) / 255.0, float(p.y & 255) / 255.0, 0.5, 1.0);
}