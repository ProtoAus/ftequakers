!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!argf alpha=-1			//negative = absent: opaque, as GL (Shader_DefaultBSPWater passes r_wateralpha as #ALPHA)
!!argb lit=false
!!argb flow=false		//Q2 SURF_FLOWING
!!arg2f flowv=0,0		//Q2 N64 scroll, texture units per second
!!samps diffuse lightmap

#include "sys/defs.h"

//this is the shader that's responsible for drawing default q1 turbulant water surfaces
//this is expected to be moderately fast.

#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 lmtc;

#ifdef VERTEX_SHADER
void main ()
{
	tc = v_texcoord.st + e_time * arg_flowv;
	if (arg_flow)
		tc.s += e_time * -0.5;
	lmtc = v_lmcoord.st;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	vec2 ntc = tc + sin(tc.ts+e_time)*0.125;
	vec3 ts = vec3(texture2D(s_diffuse, ntc));

	if (arg_lit)
		ts *= (texture2D(s_lightmap, lmtc) * e_lmscale).rgb;

	if (arg_alpha >= 0.0)
		gl_FragColor = fog4blend(vec4(ts, arg_alpha) * e_colourident);
	else
		gl_FragColor = fog4(vec4(ts, 1.0) * e_colourident);
}
#endif
