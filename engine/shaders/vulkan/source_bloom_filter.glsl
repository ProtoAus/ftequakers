!!samps 1
#include "sys/defs.h"
// P2403: four bilinear samples cover each 4x4 block. Weight each by its
// brightness in linear light before averaging, not the averaged colour.
layout(location=0) varying vec2 uv;
#ifdef VERTEX_SHADER
void main()
{
	uv = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
vec3 extractGlow(vec2 offset)
{
	vec3 rgb = clamp(texture2D(s_t0, uv + offset).rgb, 0.0, 1.0);
	vec3 light = pow(rgb, vec3(2.2));
	return light * dot(light, vec3(0.30, 0.59, 0.11));
}
void main()
{
	vec2 d = e_glowmod.xy;
	vec2 other = vec2(d.x, -d.y);
	vec3 sum = extractGlow(d) + extractGlow(-d) + extractGlow(other) + extractGlow(-other);
	gl_FragColor = vec4(sum * 0.25, 1.0);
}
#endif
