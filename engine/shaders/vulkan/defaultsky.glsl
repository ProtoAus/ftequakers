!!permu FOG
!!samps 2
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarf r_skyfog=0.5
!!argb equi=false		//s_t0 is an equirectangular panorama

#include "sys/defs.h"
#include "sys/fog.h"

//regular sky shader for scrolling q1 skies
//the sky surfaces are thrown through this as-is.

layout(location=0) varying vec3 pos;

#ifdef VERTEX_SHADER
void main ()
{
	pos = v_position.xyz;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	vec2 tccoord;
	vec3 dir = pos - e_eyepos;
	vec3 sky;
	if (arg_equi)
	{
		const float PI = 3.1415926535897932384626433832795;
		dir = normalize(dir);
		tccoord.x = atan(dir.y,-dir.x) / (PI*2.0);
		tccoord.y = acos(dir.z) / PI;
		sky = vec3(texture2D(s_t0, tccoord));
	}
	else
	{
		dir.z *= 3.0;
		dir.xy /= 0.5*length(dir);
		tccoord = (dir.xy + e_time*0.03125);
		vec3 solid = vec3(texture2D(s_t0, tccoord));
		tccoord = (dir.xy + e_time*0.0625);
		vec4 clouds = texture2D(s_t1, tccoord);
		sky = (solid.rgb*(1.0-clouds.a)) + (clouds.a*clouds.rgb);
	}
	if (FOG)	//flat fog ignoring actual geometry, as GL
		sky = mix(sky, w_fogcolour, cvar_r_skyfog*w_fogalpha);
	gl_FragColor = vec4(sky, 1.0);
}
#endif
