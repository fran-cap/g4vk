#version 450
/* samplers (VS): the colour of samp.vert. */
layout(location = 0) flat in vec4 c;
layout(location = 0) out vec4 o;
void main()
{
   o = c;
}
