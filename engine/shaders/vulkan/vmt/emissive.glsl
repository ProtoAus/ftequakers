!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse lower fullbright upper
!!argb opaquebase=false
!!arg2f scroll=0.11 0.124
!!arg3f tint=1 1 1
!!argf strength=1
!!arg2f emisuvscale=1 1
#include "sys/defs.h"
#include "sys/fog.h"
#include "sys/surf_surfaces.h"
layout(location=0) varying vec2 tex_c;
layout(location=1) varying vec2 base_c;
layout(location=2) varying vec3 lit_c;
#ifdef VERTEX_SHADER
void main()
{
	tex_c = v_texcoord * arg_emisuvscale;
	base_c = v_texcoord;
	lit_c = e_light_ambient + max(0.0, dot(v_normal, e_light_dir)) * e_light_mul;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	// As GL: the material's scroll moves the place that is read, so the light drifts the other way.
	vec3 glow = surf_sign_glow(s_diffuse, s_lower, s_fullbright, tex_c, -arg_scroll, e_time, arg_tint * arg_strength);
	if (arg_opaquebase)
		gl_FragColor = fog4(vec4(texture2D(s_upper, base_c).rgb * lit_c + glow, 1.0));
	else
		gl_FragColor = fog4additive(vec4(glow, 0.0));
}
#endif
