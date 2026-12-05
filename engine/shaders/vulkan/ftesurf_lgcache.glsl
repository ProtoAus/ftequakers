!!samps k=0 w=1
#include "sys/defs.h"

// FTESurf Patch 837: the HUD line graph's cached still layer (WOS ftesurf/glsl/ftesurf_lgcache.glsl).
// k was drawn over black and w over white; output is premultiplied. Reached only once Vulkan
// renders $rt 2D targets (cl_linegraph.qc gates the cache on Milk_Supported).

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec3 k = texture2D(s_k, tc).rgb;
	vec3 w = texture2D(s_w, tc).rgb;
	gl_FragColor = vec4(k, 1.0 - clamp(dot(w - k, vec3(1.0 / 3.0)), 0.0, 1.0));
}
#endif
