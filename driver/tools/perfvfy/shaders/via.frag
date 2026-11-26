#version 450
/* views: the input attachment, unchanged. */
layout(input_attachment_index = 0, set = 0, binding = 0) uniform subpassInput ia;
layout(location = 0) out vec4 o;
void main()
{
   o = subpassLoad(ia);
}
