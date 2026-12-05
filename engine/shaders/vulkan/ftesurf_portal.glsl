!!samps refract=0
#include "sys/defs.h"

// FTESurf Patch 210: linked_portal_door aperture (WOS ftesurf/glsl/ftesurf_portal.glsl).
// s_refract is $refraction: the far side of the link rendered with this view's projection,
// so the fragment's screen position is its texture coordinate. Vulkan's top-origin copy
// matches ftetransform's flipped clip Y, so the GL mapping holds unchanged (as vmt/refract).
// No fog (the recursed scene has it), opaque.

layout(location=0) varying vec4 tf;

#ifdef VERTEX_SHADER
void main (void)
{
	tf = ftetransform();
	gl_Position = tf;
}
#endif

#ifdef FRAGMENT_SHADER
void main (void)
{
	vec2 stc = clamp((1.0 + (tf.xy / tf.w)) * 0.5, 0.0, 1.0);
	gl_FragColor = vec4(texture2D(s_refract, stc).rgb, 1.0);
}
#endif
