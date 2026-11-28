#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
/* vbstride: attributes from bindings of stride 2048 (per vertex and per
 * instance, one at the end of the stride) and one of stride 16.
 */
layout(location = 0) in vec2 pos;    /* binding 0, offset 0 */
layout(location = 1) in vec4 col;    /* binding 0, offset 2044, RGBA8 */
layout(location = 2) in vec2 ioff;   /* binding 1 (instance), offset 8 */
layout(location = 3) in vec4 ia;     /* binding 1, offset 1020, RGBA8 */
layout(location = 4) in vec4 extra;  /* binding 2 (stride 16), RGBA8 */
layout(location = 0) flat out vec4 vcol;
void main()
{
   gl_Position = vec4(pos + ioff, 0.0, 1.0);
   vcol = vec4(col.r, col.g, extra.b, ia.a);
}