!!permu FOG
!!samps reflectcube
!!cvarf r_skyfog=0.5
!!cvar4f r_glsl_skybox_orientation=0 0 0 0
!!cvarf r_glsl_skybox_autorotate=1
#include "sys/defs.h"

// Match GL defaultskybox for a forced cubemap. The sky has no surface
// distance: apply the flat sky tint, not geometric distance fog.
layout(location=0) varying vec3 pos;
#ifdef VERTEX_SHADER
mat3 rotateAroundAxis(vec4 axis)
{
	float angle = axis.w * (3.14 / 180.0);
	if (cvar_r_glsl_skybox_autorotate != 0.0)
		angle *= e_time;
	axis.xyz = normalize(axis.xyz);
	float s = sin(angle), c = cos(angle), oc = 1.0 - c;
	return mat3(oc * axis.x * axis.x + c, oc * axis.x * axis.y - axis.z * s, oc * axis.z * axis.x + axis.y * s,
		oc * axis.x * axis.y + axis.z * s, oc * axis.y * axis.y + c, oc * axis.y * axis.z - axis.x * s,
		oc * axis.z * axis.x - axis.y * s, oc * axis.y * axis.z + axis.x * s, oc * axis.z * axis.z + c);
}

void main()
{
	pos = v_position.xyz - e_eyepos;
	if (any(notEqual(cvar_r_glsl_skybox_orientation.xyz, vec3(0.0))))
		pos *= rotateAroundAxis(cvar_r_glsl_skybox_orientation);
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 skybox = textureCube(s_reflectcube, pos);
	if (FOG)
		skybox.rgb = mix(skybox.rgb, w_fogcolours.rgb, cvar_r_skyfog * w_fogcolours.a);
	gl_FragColor = vec4(skybox.rgb * e_unlit_exposure, skybox.a);
}
#endif
