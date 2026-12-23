!!samps scene=0
#include "sys/defs.h"

layout(location=0) varying float linearScene;
#ifdef VERTEX_SHADER
void main()
{
	linearScene = v_colour.r;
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

void main()
{
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	vec4 scene = texelFetch(s_scene, pixel, 0);
	vec3 sdr = proxy(scene.rgb);
#ifdef NR_RESTORE
	vec3 nr = clamp(texelFetch(s_enhanced, pixel, 0).rgb, 0.0, 1.0);
	if (linearScene > 0.5)
		nr = mix(nr / 12.92, pow((nr + 0.055) / 1.055, vec3(2.4)), greaterThan(nr, vec3(0.04045)));
	gl_FragColor = vec4(scene.rgb + (nr - sdr), scene.a);
#else
	if (linearScene > 0.5)
		sdr = mix(12.92 * sdr, 1.055 * pow(sdr, vec3(1.0/2.4)) - 0.055, greaterThan(sdr, vec3(0.0031308)));
	gl_FragColor = vec4(clamp(sdr, 0.0, 1.0), 1.0);
#endif
}
#endif
