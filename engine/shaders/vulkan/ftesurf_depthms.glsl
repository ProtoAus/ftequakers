!!samps depth:2DMS=0
#include "sys/defs.h"

// FTESurf Patch 2489: r_scenedepth under vid_multisample (vk_init.c VK_SceneDepthResolve). Sample 0 of the multisampled
// scene depth -- what GL's depth blit resolve keeps, and what ftesurf_taa_ms reads -- into rt/$lastgameviewdepth's red,
// a 32-bit float target the same size, so a CSQC pass that texelFetches the scene's depth reads the same window depth.

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main(void)
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main(void)
{
	ivec2 size = textureSize(s_depth);
	ivec2 p = clamp(ivec2(tc * vec2(size)), ivec2(0), size - 1);
	gl_FragColor = vec4(texelFetch(s_depth, p, 0).r, 0.0, 0.0, 1.0);
}
#endif
