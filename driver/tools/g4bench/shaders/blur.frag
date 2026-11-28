#version 450
// SPDX-FileCopyrightText: 2017 Collabora Ltd.
// SPDX-FileCopyrightText: 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: LGPL-2.1-or-later
// Derived from vkmark (https://github.com/vkmark/vkmark), Copyright ©
// 2017 Collabora Ltd., LGPL-2.1-or-later (LICENSES/LGPL-2.1-or-later.txt).
// A g4bench benchmark shader, not part of the driver library.
/* vkmark effect2d blur (5x3 kernel, steps from a UBO), with g4bench's
 * bindings: the steps are the first two floats of the set's UBO.
 */
layout(std140, set = 0, binding = 0) uniform block {
   float step_x;
   float step_y;
};
layout(set = 0, binding = 1) uniform sampler2D t0;
layout(location = 0) in vec2 vuv;
layout(location = 0) out vec4 color;
void main()
{
   vec4 r = vec4(0.0);
   for (int y = -1; y <= 1; y++)
      for (int x = -2; x <= 2; x++)
         r += texture(t0, vuv + vec2(float(x) * step_x, float(y) * step_y)) *
              0.066667;
   color = vec4(r.xyz, 1.0);
}
