!!samps scene=0 depth=1
#include "sys/defs.h"
// FTESurf Patch 2575: glsl/ftesurf_speedblur.glsl with Vulkan's top-down image coordinates.
// This pass borrows the reprojection uniform slots, not the TAA history or its jittered matrix.
layout(location=0) varying vec2 tc;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
#define e_sourcesize (e_taasize.xy)
#define e_speedblur e_taaparams

float sceneDepth(vec2 uv)
{
#ifdef SPEEDBLUR_MSDEPTH
	ivec2 p = clamp(ivec2(uv * e_sourcesize), ivec2(0), ivec2(e_sourcesize) - 1);
	return texelFetch(s_depth, p, 0).r;
#else
	return texture2D(s_depth, uv).r;
#endif
}

void main()
{
	float d = sceneDepth(tc);
	gl_FragColor = vec4(texture2D(s_scene, tc).rgb, 1.0);
	if (d < e_speedblur.z)
		return;

	// Recede from the point rather than projecting past it. Use GL clip space
	// here, then convert the half-streak back to Vulkan's texture directions.
	vec4 c = vec4(2.0 * tc.x - 1.0, 1.0 - 2.0 * tc.y, 2.0 * d - 1.0, 1.0);
	vec4 back = m_taareproj * c;
	vec4 e = back.w >= 1.0 ? back : 2.0 * c - back;
	vec2 hs = (e.xy / e.w - c.xy) * vec2(0.5, -0.5) * e_sourcesize * e_speedblur.x;
	float len = length(hs);
	float capped = 0.0;
	if (len > e_speedblur.y)
	{
		hs *= e_speedblur.y / len;
		len = e_speedblur.y;
		capped = 1.0;
	}
	if (e_taasize.z == 1.0)
	{
		gl_FragColor.rgb = vec3(abs(hs) / max(e_speedblur.y, 1.0), capped);
		return;
	}
	if (len < 0.5)
		return;

	float n = clamp(ceil(len * (2.0 / 3.0)), 2.0, floor(e_speedblur.w));
	float j = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))) + fract(e_speedblur.w));
	vec2 du = hs / e_sourcesize;
	vec3 acc = vec3(0.0);
	float wsum = 0.0;
	for (float i = 0.0; i < n; i += 1.0)
	{
		vec2 uv = tc + du * (((i + j) / n) * 2.0 - 1.0);
		if (sceneDepth(uv) < e_speedblur.z)
			continue; // leave the viewmodel sharp, and don't drag its colours over the world
		vec3 colour = clamp(texture2D(s_scene, uv).rgb, 0.0, 65504.0);
		acc += colour / (1.0 + max(colour.r, max(colour.g, colour.b)));
		wsum += 1.0;
	}
	if (wsum > 0.0)
	{
		acc /= wsum;
		gl_FragColor.rgb = acc / max(1.0 - max(acc.r, max(acc.g, acc.b)), 1.0 / 64.0);
	}
}
#endif
