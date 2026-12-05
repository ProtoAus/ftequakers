!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps noise=0
#include "sys/defs.h"
#include "sys/fog.h"

// P1302 mist wisps (WOS ftesurf/glsl/ftesurf_mist.glsl). VK has no m_modelview/m_projection, so
// the GL view-space billboard is done in clip space, as ftesurf_snow: the xyz lengths of the
// MVP's x/y rows are the projection's pixel scales times the entity's uniform scale, and GL's
// offset is (tc - 0.5) * scale * 0.6 view units, so the scale cancels. Assumes a symmetric frustum.

layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 noiseoff;
layout(location=2) varying float fade;
#ifdef VERTEX_SHADER
void main()
{
	float seed = dot(v_position.xyz, vec3(3.7, 5.1, 8.3));
	vec3 p = v_position.xyz;
	p.x += sin(e_time * 0.17 + seed) * 0.12;
	p.y += cos(e_time * 0.13 + seed) * 0.12;
	p.z += sin(e_time * 0.11 + seed) * 0.08;
	// GL's length(vp.xyz): e_eyepos is model space, so this is the world distance to the eye.
	float dist = length((m_model * vec4(p - e_eyepos, 0.0)).xyz);
	// Smoothly disappear before a puff can fill the lens. Never grow to screen size.
	fade = smoothstep(4.0, 32.0, dist);
	fade *= 1.0 - smoothstep(900.0, 1100.0, dist);
	tc = v_texcoord;
	noiseoff = vec2(seed * 0.13 + e_time * 0.012, seed * 0.27 - e_time * 0.009);
	vec4 c = m_modelviewproj * vec4(p, 1.0);
	vec2 axis = vec2(length(vec3(m_modelviewproj[0].x, m_modelviewproj[1].x, m_modelviewproj[2].x)),
	                 length(vec3(m_modelviewproj[0].y, m_modelviewproj[1].y, m_modelviewproj[2].y)));
	c.xy += axis * (v_texcoord - 0.5) * 0.6;
	c.y = -c.y;
	c.z = (c.z + c.w) * 0.5;
	gl_Position = c;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec2 q = (tc - 0.5) * 2.0;
	float edge = max(0.0, 1.0 - dot(q, q));
	float n = texture2D(s_noise, tc * 1.7 + noiseoff).r;
	n *= texture2D(s_noise, tc * 3.1 - noiseoff * 0.7).r;
	float a = edge * edge * smoothstep(0.12, 0.38, n) * fade * 0.22;
	gl_FragColor = fog4(vec4(e_colourident.rgb, a * e_colourident.a));
}
#endif
