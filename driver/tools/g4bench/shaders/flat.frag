#version 450
layout(location = 0) in vec2 vuv;
layout(location = 1) in vec4 vcol;
layout(location = 0) out vec4 color;
void main() { color = vcol; }
