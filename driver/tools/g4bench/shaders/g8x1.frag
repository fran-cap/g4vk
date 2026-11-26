#version 450
// geom var8x1: reads one of g8.vert's eight outputs.
layout(location = 0) in vec4 o0;
layout(location = 0) out vec4 color;
void main() { color = vec4(o0.xyz, 1.0); }
