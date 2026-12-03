!!samps diffuse
!!argb masklt=false
!!argf mask=0.5

// Vulkan counterpart to the Source material's depthonly#ALPHASHADOW variant.
#include "sys/defs.h"

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	tc = v_texcoord;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	float opacity = texture2D(s_diffuse, tc).a;
	if (arg_masklt ? opacity < arg_mask : opacity >= arg_mask)
		discard;
}
#endif
