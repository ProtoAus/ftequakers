!!samps diffuse fullbright
#include "sys/defs.h"

//FTESurf Patch 1914: r_latewarp's composite, the Vulkan twin of glsl/latewarp.glsl: the same mesh (client/r_latewarp.c)
//and the same two textures. A Vulkan backend still has to provide the four redirects in client/r_latewarp.h, and must
//confirm its viewmodel depth range matches GL's [0, 1/3] before trusting VIEWMODEL_DEPTH.

layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 tc0;

#ifdef VERTEX_SHADER
void main ()
{
	tc = v_texcoord;
	tc0 = v_lmcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
#define VIEWMODEL_DEPTH 0.3333
void main ()
{
	vec2 c = tc;
	if (texture2D(s_fullbright, tc0).r < VIEWMODEL_DEPTH)
		c = tc0;
	else if (texture2D(s_fullbright, tc).r < VIEWMODEL_DEPTH)
		c = tc + (tc - tc0);
	gl_FragColor = vec4(texture2D(s_diffuse, c).rgb, 1.0);
}
#endif
