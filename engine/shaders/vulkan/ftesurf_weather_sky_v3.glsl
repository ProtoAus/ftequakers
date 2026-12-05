!!samps bolt=0 cloud=1
#include "sys/defs.h"

// P1327 storm sky (WOS ftesurf/glsl/ftesurf_weather_sky_v3.glsl). VK has no e_colour; the QC
// colormod (bolt axis) sets RF_FORCECOLOURMOD (pr_csqc.c), so e_colourident carries the same
// RGBA (vk_backend.c BEF_FORCECOLOURMOD branch); alpha is the flash envelope either way.

layout(location=0) varying vec3 cone;
layout(location=1) varying vec2 cloudtc;
#ifdef VERTEX_SHADER
void main()
{
	vec3 d = v_position.xyz - e_eyepos;
	vec3 ray = normalize(d);
	cloudtc = ray.xy * 1.7 + vec2(e_time * 0.004, e_time * 0.001);
	vec2 axis = e_colourident.xy * 2.0 - 1.0;
	axis = length(axis) > 0.01 ? normalize(axis) : vec2(1.0, 0.0);
	cone = vec3(dot(d.xy, vec2(-axis.y, axis.x)), d.z, dot(d.xy, axis));
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	float cloud = texture2D(s_cloud, cloudtc).r;
	cloud = cloud * 0.65 + texture2D(s_cloud, cloudtc * 2.1 - vec2(e_time * 0.002, 0.0)).r * 0.35;
	vec3 colour = mix(vec3(0.12, 0.16, 0.23), vec3(0.34, 0.40, 0.49), smoothstep(0.30, 0.72, cloud));
	float flash = clamp((e_colourident.a - 0.65) / 0.35, 0.0, 1.0);
	if (flash > 0.001)
	{
		vec2 tc = cone.xy / max(1.0, cone.z) * vec2(0.8, -0.8) + vec2(0.5, 0.9);
		float bolt = texture2D(s_bolt, tc).a * step(1.0, cone.z);
		colour += vec3(0.65 + bolt * 2.0) * flash;
	}
	gl_FragColor = vec4(colour, 0.72 + flash * 0.25);
}
#endif
