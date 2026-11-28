#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* views: face (x mod 6) of a cube view, at its centre. */
layout(set = 0, binding = 1) uniform samplerCube t;
layout(location = 0) out vec4 o;
void main()
{
   int f = int(mod(floor(gl_FragCoord.x), 6.0));
   vec3 d = vec3(f == 0 ? 1.0 : f == 1 ? -1.0 : 0.0,
                 f == 2 ? 1.0 : f == 3 ? -1.0 : 0.0,
                 f == 4 ? 1.0 : f == 5 ? -1.0 : 0.0);
   o = texture(t, d);
}
