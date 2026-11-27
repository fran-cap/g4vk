#version 450
// geom phong: the vkmark shading=phong FS (reconstructed from its NIR):
// one UBO vec4, a specular pow.
layout(location = 0) in vec3 vnormal;
layout(location = 1) in vec4 vposition;
layout(std140, set = 0, binding = 0) uniform U {
   mat4 mvp;
   mat4 normal_matrix;
   vec4 material_diffuse;
   mat4 modelview;
} u;
layout(location = 0) out vec4 color;
void main()
{
   const vec3 light = vec3(20.0, -20.0, 10.0);
   vec3 N = normalize(vnormal);
   vec3 L = normalize(light - vposition.xyz / vposition.w);
   vec3 E = normalize(-vposition.xyz);
   vec3 R = reflect(-L, N);
   float s = pow(max(dot(E, R), 0.0), 250.0);
   float d = max(dot(N, L), 0.0);
   color = vec4(0.0022, 0.0022, 0.0022, 1.0) +
           vec4(0.8 * u.material_diffuse.rgb, u.material_diffuse.w) * d +
           vec4(0.8, 0.8, 0.8, 1.0) * s;
}
