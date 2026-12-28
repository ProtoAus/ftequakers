!!samps depth=0
!!permu SKELETAL
#include "sys/defs.h"

// FTESurf Patch 3014: a thing that moves by itself, over ftesurf_camera_motion's picture (vk/vk_object_motion.h).
// m_taareproj puts a point of the model where the last view saw it, m_taareprojfar where this one does, without the jitter.

layout(location=0) varying vec4 was;
layout(location=1) varying vec4 now;

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec4 p = vec4(skeletalposition(), 1.0);
	gl_Position = skeletaltransform();
	was = m_taareproj * p;
	now = m_taareprojfar * p;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	// Only where the scene shows it: the depth there is this surface's.
	float d = texelFetch(s_depth, ivec2(gl_FragCoord.xy), 0).r;
	float near = 1.5 * (abs(dFdx(gl_FragCoord.z)) + abs(dFdy(gl_FragCoord.z))) + 1e-6;
	if (abs(gl_FragCoord.z - d) > near || was.w <= 1e-5 || now.w <= 1e-5)
		discard;
	vec2 lastUV = vec2(was.x, -was.y) * (0.5 / was.w) + 0.5;
	vec2 uv = vec2(now.x, -now.y) * (0.5 / now.w) + 0.5;
	gl_FragColor = vec4((lastUV - uv) * e_taasize.xy, float(all(lessThanEqual(abs(was.xyz), vec3(was.w)))), 0);
}
#endif
