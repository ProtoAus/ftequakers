!!samps img=0
#include "sys/defs.h"

// cl_emit.qc Emit_FlameShader (env_fire's SpriteCard $addself sheet) on Vulkan. Same maths.
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;
layout(location=2) varying float dist;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
	dist = gl_Position.w;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 t = texture2D(s_img, tc);
	float a = vc.r * clamp(vc.a * 4.0, 0.0, 1.0);
	float r = vc.b * 255.0;
	a *= clamp((dist - r / 0.525) / (r / 0.425 - r / 0.525), 0.0, 1.0);
	float pa = t.a * a;
	vec3 c = pow(t.rgb, vec3(2.2)) * (2.15 * pa * (1.0 + 2.15 * a)) * pow(vc.g, 2.2);
	float m = dot(c, vec3(0.3, 0.59, 0.11));
	float k = (pow(0.325 * (1.0 - pa) + m, 0.4545) - pow(m, 0.4545)) / 0.6;
	gl_FragColor = vec4(pow(c, vec3(0.4545)), 1.0 - k);
}
#endif
