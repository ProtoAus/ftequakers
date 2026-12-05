!!permu FOG
!!samps reflectcube
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarf r_skyfog=0.5
!!cvar4f r_glsl_skybox_orientation=0 0 0 0
!!cvarf r_glsl_skybox_autorotate=1
#include "sys/defs.h"
#include "sys/fog.h"

//simple shader for simple skyboxes.

layout(location=0) varying vec3 pos;
#ifdef VERTEX_SHADER
mat3 rotateAroundAxis(vec4 axis) //xyz axis, with angle in w
{
	if (cvar_r_glsl_skybox_autorotate != 0.0)
		axis.w *= e_time;
	axis.w *= (3.14/180.0);
	axis.xyz = normalize(axis.xyz);
	float s = sin(axis.w);
	float c = cos(axis.w);
	float oc = 1.0 - c;

	return mat3(oc * axis.x * axis.x + c, oc * axis.x * axis.y - axis.z * s, oc * axis.z * axis.x + axis.y * s,
			oc * axis.x * axis.y + axis.z * s, oc * axis.y * axis.y + c, oc * axis.y * axis.z - axis.x * s,
			oc * axis.z * axis.x - axis.y * s, oc * axis.y * axis.z + axis.x * s, oc * axis.z * axis.z + c);
}
void main ()
{
	pos = v_position.xyz - e_eyepos;
	if (cvar_r_glsl_skybox_orientation.xyz != vec3(0.0))
		pos = pos*rotateAroundAxis(cvar_r_glsl_skybox_orientation);
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	vec4 skybox = textureCube(s_reflectcube, pos);
	if (FOG)	//flat fog ignoring actual geometry, as GL
		skybox.rgb = mix(skybox.rgb, w_fogcolour, cvar_r_skyfog*w_fogalpha);
	gl_FragColor = vec4(skybox.rgb * e_unlit_exposure, skybox.a);	//e_unlit_exposure = GL's r_autoexposure_sky
}
#endif
