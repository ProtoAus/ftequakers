!!samps 1
#include "sys/defs.h"

// FTESurf Patch 3012: the finished frame, for an HDR10 window (vk/vk_hdr.inc). Full white is 1 in the picture and a normal
// monitor's 2.2 curve is on it. Up to white the light is what that says; above white it bends towards the monitor's limit,
// all three colours alike, so nothing changes hue.

layout(location=0) varying vec2 tc;
layout(location=1) flat varying vec4 vc;	//x how bright white is and y the most the monitor can do, in nits

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec3 light = pow(clamp(texelFetch(s_t0, ivec2(gl_FragCoord.xy), 0).rgb, 0.0, 64.0), vec3(2.2)) * vc.x;
	float most = max(max(light.r, light.g), light.b);
	float over = most - vc.x, room = max(vc.y - vc.x, 0.001);
	if (over > 0.0)
		light *= (vc.x + room * over / (over + room)) / most;

	//BT.709's primaries in BT.2020's
	light = vec3(
		dot(light, vec3(0.627404, 0.329283, 0.043313)),
		dot(light, vec3(0.069097, 0.919540, 0.011362)),
		dot(light, vec3(0.016391, 0.088013, 0.895595)));

	//SMPTE ST 2084
	vec3 p = pow(light / 10000.0, vec3(0.1593017578125));
	p = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), vec3(78.84375));

	//half a step of the window's 10 bits, still
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
	gl_FragColor = vec4(p + noise / 1023.0, 1.0);
}
#endif
