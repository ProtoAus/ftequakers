!!argb PREMUL=false
!!samps anim:2DArray=0
#include "sys/defs.h"

// default2d over a 2D array texture, cycling its layers at 10 fps (console image tooltips).

layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;

#ifdef VERTEX_SHADER
void main ()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	ivec3 sz = textureSize(s_anim, 0);
	// As GL, the last layer is never shown; max() only avoids mod by zero for one layer.
	float layer = mod(e_time*10.0, float(max(sz.z-1, 1)));

	vec4 f = vc;
	if (arg_PREMUL)
		f.rgb *= f.a;
	f *= texture(s_anim, vec3(tc, layer));
	gl_FragColor = f;
}
#endif
