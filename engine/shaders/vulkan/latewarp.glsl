!!samps diffuse fullbright
#include "sys/defs.h"

//FTESurf Patch 1914, ported by Patch 2657: r_latewarp's composite, the Vulkan twin of glsl/latewarp.glsl -- the same mesh
//(client/r_latewarp.c), the same two textures and the same choice of source. GL's e_latewarp uniform comes as the
//mesh's vertex colour here: x the viewmodel's depth limit (0 holds nothing), yzw the denominator in tc0's coordinates.

layout(location=0) varying vec2 numerator;
layout(location=1) varying vec2 tc0;
layout(location=2) flat varying vec4 params;

#ifdef VERTEX_SHADER
void main ()
{
	numerator = v_texcoord;
	tc0 = v_lmcoord;
	params = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	float z = dot(params.yzw, vec3(tc0, 1.0));
	vec2 tc = z > 0.001 ? clamp(numerator / z, 0.0, 1.0) : tc0;
	vec2 c = tc;
	if (textureLod(s_fullbright, tc0, 0.0).r < params.x)
		c = tc0;
	else if (textureLod(s_fullbright, tc, 0.0).r < params.x)
	{
		vec2 f = tc + (tc - tc0);
		c = (textureLod(s_fullbright, f, 0.0).r < params.x) ? tc0 : f;
	}
	gl_FragColor = vec4(textureLod(s_diffuse, c, 0.0).rgb, 1.0);
}
#endif
