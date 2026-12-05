!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
// _rt_Camera monitors: the pass's `map $rt:base`, a custom slot named s_diffuse as in GL rt.glsl.
!!samps diffuse=0
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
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
	vec4 c = texture2D(s_diffuse, fract(tc));
	if (cvar_hl2_fog_alphamul)
		gl_FragColor = fog4(c);
	else
		gl_FragColor = vec4(fog3(c.rgb), c.a);
}
#endif
