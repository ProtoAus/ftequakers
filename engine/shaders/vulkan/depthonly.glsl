!!samps diffuse
!!argb alphashadow=false	//GL's ALPHASHADOW: discard by MASK/MASKLT, else MASK is ignored as on GL
!!argf mask=-1.0		//negative = absent
!!argb masklt=false
//!!permu FRAMEBLEND
//!!permu SKELETAL

#include "sys/defs.h"

//standard shader used for drawing shadowmap depth.
//also used for masking off portals and other things that want depth and no colour.
//must support skeletal and 2-way vertex blending or Bad Things Will Happen.
//the vertex shader is responsible for calculating lighting values.

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main ()
{
	gl_Position = skeletaltransform();
	tc = v_texcoord;
}
#endif

#ifdef FRAGMENT_SHADER
void main ()
{
	if (arg_alphashadow && arg_mask >= 0.0)
	{
		float a = texture2D(s_diffuse, tc).a;
		if (arg_masklt ? a < arg_mask : a >= arg_mask)
			discard;
	}
	//must always draw something, supposedly. It might as well be black.
	//in gl anyway, vulkan doesn't need it. gl_FragColor = vec4(0, 0, 0, 1);
}
#endif

