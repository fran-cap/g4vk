#version 450
// Copyright © 2026 g4vk contributors
// SPDX-License-Identifier: MIT
// geom var8x1: reads one of g8.vert's eight outputs.
layout(location = 0) in vec4 o0;
layout(location = 0) out vec4 color;
void main() { color = vec4(o0.xyz, 1.0); }
