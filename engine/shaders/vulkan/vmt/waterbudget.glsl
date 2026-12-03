!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps normalmap reflectcube
!!arg3f fogtint=0.10 0.21 0.25
!!arg3f tint_refl=1.0 1.0 1.0
!!argf alpha=0.65
!!argf txscale1=1.0
!!argb cheapopaque=false
#include "sys/defs.h"
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 eye;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord * arg_txscale1;
	eye = (m_model * vec4(e_eyepos-v_position, 0.0)).xyz;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec2 n0 = texture2D(s_normalmap, tc + e_time * vec2(0.04, 0.013)).rg * 2.0 - 1.0;
	vec2 n1 = texture2D(s_normalmap, tc.yx * 0.83 + e_time * vec2(-0.018, 0.035)).rg * 2.0 - 1.0;
	vec3 n = normalize(vec3((n0+n1)*0.35, 1.0));
	vec3 v = normalize(eye);
	if (v.z < 0.0)
		n = -n;
	float f = pow(1.0 - clamp(dot(n,v),0.0,1.0),5.0);
	vec3 cube = textureCube(s_reflectcube, reflect(-v,n)).rgb * arg_tint_refl;
	vec3 body = arg_fogtint * (0.87 + 0.25 * clamp(dot(n, normalize(vec3(0.5,-0.4,0.7))), 0.0, 1.0));
	gl_FragColor = fog4(vec4(mix(body,cube,0.55*f), arg_cheapopaque ? 1.0 : mix(arg_alpha, 0.90, f)));
}
#endif
