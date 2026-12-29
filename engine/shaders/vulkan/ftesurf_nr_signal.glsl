!!samps scene=0
#include "sys/defs.h"

layout(location=0) varying float linearScene;
layout(location=1) varying float split;
#ifdef VERTEX_SHADER
void main()
{
	linearScene = v_colour.r;
	split = v_colour.g;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
// Keep the original scene for exposure, bloom and grading. Apply only the NR
// change to it, not a numerically unstable inverse around peak white.
vec3 proxy(vec3 rgb)
{
	vec3 c = max(rgb, vec3(0.0));
	float peak = max(c.r, max(c.g, c.b));
	if (peak <= 0.8)
		return c;
	float over = peak - 0.8;
	return c * ((0.8 + 0.2 * over / (0.2 + over)) / peak);
}

vec3 display(vec3 rgb)
{
	if (linearScene > 0.5)
		rgb = mix(12.92 * rgb, 1.055 * pow(rgb, vec3(1.0/2.4)) - 0.055, greaterThan(rgb, vec3(0.0031308)));
	return clamp(rgb, 0.0, 1.0);
}

void main()
{
#ifdef NR_CHANGE
	// P3004: 8x8 pixels spread over this texel's share of the picture, as shown: their average change left, the largest right
	vec2 cell = vec2(textureSize(s_scene, 0)) / vec2(32.0, 18.0);	// VK_DLSS_CHANGE_W, H
	vec2 spot = floor(gl_FragCoord.xy);
	bool largest = spot.x >= 32.0;
	if (largest)
		spot.x -= 32.0;
	float sum = 0.0, top = 0.0;
	for (int i = 0; i < 64; i++)
	{
		ivec2 at = ivec2((spot + (vec2(i & 7, i >> 3) + 0.5) / 8.0) * cell);
		vec3 d = abs(display(proxy(texelFetch(s_enhanced, at, 0).rgb)) - display(proxy(texelFetch(s_scene, at, 0).rgb)));
		float change = dot(d, vec3(1.0/3.0));
		sum += change;
		top = max(top, change);
	}
	gl_FragColor = vec4(largest ? top : sum / 64.0);
#else
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	vec4 scene = texelFetch(s_scene, pixel, 0);
	vec3 sdr = proxy(scene.rgb);
#ifdef NR_RESTORE
	vec3 nr = clamp(texelFetch(s_enhanced, pixel, 0).rgb, 0.0, 1.0);
	if (linearScene > 0.5)
		nr = mix(nr / 12.92, pow((nr + 0.055) / 1.055, vec3(2.4)), greaterThan(nr, vec3(0.04045)));
	gl_FragColor = vec4(scene.rgb + (nr - sdr), scene.a);
	if (split > 0.0)
	{	// P3004: the original left of the line, to compare
		float x = gl_FragCoord.x - split * float(textureSize(s_scene, 0).x);
		if (x < 1.0)
			gl_FragColor = x < -1.0 ? scene : vec4(1.0);
	}
#else
	gl_FragColor = vec4(display(sdr), 1.0);
#endif
#endif
}
#endif
