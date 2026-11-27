#version 450
// geom vue5: reads all fifteen of g15c.vert's outputs.
layout(location = 0) in vec4 o[15];
layout(location = 0) out vec4 color;
void main()
{
   vec4 s = vec4(0.0);
   for (int i = 0; i < 15; i++)
      s += o[i];
   color = vec4(s.xyz * 0.25, 1.0);
}
