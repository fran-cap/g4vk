#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* views: layer (x mod layers) of a 2D-array view, at its centre. */
layout(set = 0, binding = 1) uniform sampler2DArray t;
layout(location = 0) out vec4 o;
void main()
{
   int n = textureSize(t, 0).z;
   int l = int(gl_FragCoord.x) % n;
   o = texture(t, vec3(0.5, 0.5, float(l)));
}
