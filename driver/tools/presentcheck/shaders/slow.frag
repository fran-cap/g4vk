#version 450
// Copyright © 2026 g4vk contributors
// SPDX-License-Identifier: MIT
/* The frame's colour after a loop of math-unit work per pixel: the loop
 * count and a zero the compiler cannot fold come from push constants, so
 * the frame takes GPU time and still writes exactly pc.colour.
 */
layout(push_constant) uniform PC {
   vec4 colour;
   float zero;
   int iters;
} pc;
layout(location = 0) out vec4 o;
void main()
{
   vec2 p = gl_FragCoord.xy * 0.001;
   float a = 0.0;
   for (int i = 0; i < pc.iters; i++)
      a = a * 0.5 + sin(p.x + float(i) * 0.01) * cos(p.y);
   o = pc.colour + vec4(a * pc.zero);
}
