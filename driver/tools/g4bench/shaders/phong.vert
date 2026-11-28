#version 450
// SPDX-FileCopyrightText: 2017 Collabora Ltd.
// SPDX-FileCopyrightText: 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: LGPL-2.1-or-later
// Derived from vkmark (https://github.com/vkmark/vkmark), Copyright ©
// 2017 Collabora Ltd., LGPL-2.1-or-later (LICENSES/LGPL-2.1-or-later.txt).
// A g4bench benchmark shader, not part of the driver library.
// geom phong: the vkmark shading=phong VS (its NIR as g4vk compiles it,
// artifacts of the vkmark profile), the position and normal taken from
// the two vec2 attributes of g4bench's vertex so that no UBO load folds.
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
layout(std140, set = 0, binding = 0) uniform U {
   mat4 mvp;
   mat4 normal_matrix;
   vec4 material_diffuse;
   mat4 modelview;
} u;
layout(location = 0) out vec3 vnormal;
layout(location = 1) out vec4 vposition;
void main()
{
   vec4 p = vec4(pos, uv.x, 1.0);
   vec3 n = vec3(uv.y, pos.x, uv.x);
   vnormal = normalize((u.normal_matrix * vec4(n, 1.0)).xyz);
   vposition = u.modelview * p;
   gl_Position = u.mvp * p;
}
