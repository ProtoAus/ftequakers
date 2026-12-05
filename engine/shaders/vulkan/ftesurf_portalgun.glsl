!!argb OPEN=false
!!argb PROCEDURAL=false
!!argb RIMONLY=false
!!samps diffuse normalmap refract=0
#include "sys/defs.h"

// Portal-gun ring (WOS ftesurf/glsl/ftesurf_portalgun.glsl). GL's `!!samps =OPEN refract=0`
// is always declared here; closed variants bind pass 0 ($diffuse/$whiteimage) and never read it.

layout(location=0) varying vec4 clippos;
layout(location=1) varying vec2 uv;

#ifdef VERTEX_SHADER
void main(void)
{
	clippos = ftetransform();
	gl_Position = clippos;
	uv = v_texcoord;
}
#endif

#ifdef FRAGMENT_SHADER
void main(void)
{
	vec2 r = 2.0 * uv - 1.0;
	vec3 tint = e_colourident.rgb;
	float t = e_time;
	float radius = length(r);
	float angle0 = atan(r.y, r.x + 0.00001);
	vec2 noise;
	if (arg_PROCEDURAL)
		noise = 0.27 * sin(vec2(19.0 * r.x + 7.0 * r.y + 3.0 * t,
			11.0 * r.x - 17.0 * r.y - 2.5 * t));
	else
		noise = texture2D(s_normalmap, r * 0.92 + vec2(0.137, -0.173) * t).rg - 0.5;
	vec2 warp = (noise * 0.14 + normalize(r + vec2(0.00001)) * (0.034 * sin(angle0 * 8.0 - 5.0 * t)))
		* smoothstep(0.53, 0.92, radius);
	vec2 flow = r + warp;
	float rad = length(flow);
	float angle = atan(flow.y, flow.x + 0.00001);
	float streaks;
	if (arg_PROCEDURAL)
		streaks = 0.5 + 0.25 * sin(angle * 29.0 + rad * 21.0 - t * 9.0)
			+ 0.25 * sin(angle * 13.0 - rad * 15.0 + t * 6.0);
	else
		streaks = texture2D(s_normalmap, vec2(angle * 1.75 - 0.44 * t, rad * 3.2 + 0.19 * t)).r;
	float ringpos = rad + 0.028 * (streaks - 0.5);
	vec3 palette;
	if (arg_PROCEDURAL)
		palette = mix(tint * 0.8, vec3(1.0), smoothstep(0.90, 0.99, ringpos));
	else
		palette = texture2D(s_diffuse, vec2(clamp(ringpos, 0.01, 0.99), 0.5)).rgb;
	float corona = smoothstep(0.72, 0.99, ringpos);
	float filament = 1.0 - smoothstep(0.008, 0.06, abs(ringpos - 0.959));
	vec3 color = mix(tint, palette, 0.34);
	vec3 interior;
	if (arg_OPEN)
	{
		vec2 screen = 0.5 + 0.5 * clippos.xy / clippos.w;
		// Screen V runs down here (ftetransform flip); negate the warp's Y to bend as GL does.
		interior = texture2D(s_refract, clamp(screen + vec2(warp.x, -warp.y) * 0.18, 0.0, 1.0)).rgb;
	}
	else
	{
		float thread = 0.5 + 0.5 * sin(44.0 * rad + 5.0 * angle - 9.0 * t + streaks * 3.0);
		interior = color * (0.063 + 0.20 * thread * (0.69 + noise.x * 0.6));
	}
	// Emissive and additive over the scene; leave values above one for HDR
	// paths, while retaining a saturated shoulder on ordinary SDR displays.
	vec3 glow = color * corona * (0.92 + 0.73 * streaks);
	glow += (0.36 + color * 0.80) * filament * (0.53 + 0.51 * streaks);
	if (arg_RIMONLY)
		gl_FragColor = vec4(glow, smoothstep(0.66, 0.94, ringpos));
	else
		gl_FragColor = vec4(interior * (1.0 - 0.50 * corona) + glow, 1.0);
}
#endif
