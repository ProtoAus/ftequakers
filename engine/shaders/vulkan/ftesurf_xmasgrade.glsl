!!cvarf r_xmas_grade=1
!!samps screen=0

// P2287's Christmas colour grade (ftesurf/glsl/ftesurf_xmasgrade.glsl) for Vulkan's colour-correction
// stage. Same maths; Vulkan's post targets are not flipped, so no texcoord flip.
#include "sys/defs.h"

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec4 scene = texture2D(s_screen, tc);
	vec3 c = clamp(scene.rgb, 0.0, 1.0);
	vec3 lw = vec3(0.2126, 0.7152, 0.0722);
	float l = dot(c, lw);
	vec3 g = c * mix(vec3(0.90, 0.96, 1.07), vec3(1.04, 1.0, 0.95), smoothstep(0.45, 0.95, l));
	g = mix(vec3(dot(g, lw)), g, 0.9);
	g += (1.0 - g) * vec3(0.025, 0.03, 0.04);
	gl_FragColor = vec4(mix(c, clamp(g, 0.0, 1.0), clamp(cvar_r_xmas_grade, 0.0, 1.0)), scene.a);
}
#endif
