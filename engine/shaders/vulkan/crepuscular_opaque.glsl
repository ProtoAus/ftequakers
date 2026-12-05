#include "sys/defs.h"

// Occluders drawn black into the crepuscular mask. No SKELETAL/FRAMEBLEND:
// Vulkan programs take CPU-skinned meshes (see depthonly.glsl).

#ifdef VERTEX_SHADER
void main ()
{
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
}
#endif
