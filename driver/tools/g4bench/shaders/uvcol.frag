#version 450
// Copyright © 2026 Yes_We_Vul-can_x200 contributors
// SPDX-License-Identifier: MIT
// Reads both varyings of b.vert and no descriptors (toggle fslink: the
// other FS of the cycle, flat.frag, reads vcol only, so the VS variant
// with and without vuv alternate).
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(location = 0) out vec4 color;
void main() { color = vcol * vec4(vuv, 1.0, 1.0); }
