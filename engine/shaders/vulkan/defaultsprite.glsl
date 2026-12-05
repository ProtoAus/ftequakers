!!permu FOG
!!samps 1
!!argf MASK=0
!!argb twice=false	//one draw writing what GL's old double draw left (FTESurf Patch 658)
!!argb twicec=false
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false

//used by both particles and sprites.
//note the fog blending mode is all that differs from defaultadditivesprite

#include "sys/defs.h"
#include "sys/fog.h"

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
	vec4 col = texture2D(s_t0, tc);
	col.rgb *= e_vlscale.rgb;	// GL's e_vlscale: r_lightmap_scale and the exposure, 1 under nodlight
	if (arg_MASK!=0.0 && col.a < float(arg_MASK))
		discard;
	col = fog4blend(col * vc * e_colourident);
	if (arg_twice)
	{
		col.a = clamp(col.a, 0.0, 1.0);
		col.a *= 2.0 - col.a;
	}
	if (arg_twicec)
	{
		col.rgb = clamp(col.rgb, 0.0, 1.0);
		col.rgb *= 2.0 - col.rgb;
	}
	gl_FragColor = col;
}
#endif
