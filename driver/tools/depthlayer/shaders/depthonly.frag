#version 450
/* Computed depth without a colour output (the form of the driver's
 * internal depth write, which does not hang).
 */
layout(push_constant) uniform P { float scale; } pc;
void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy);
   gl_FragDepth = float((p.x * 7 + p.y * 13) & 1023) * pc.scale + 0.125;
}