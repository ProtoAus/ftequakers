!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse upper
!!arg2f scroll=0 0
!!arg2f scroll2=0 0
!!arg3f color=1 1 1
!!argf alpha=1
!!argf proxbase=1
!!argf proxfade=0
!!argb additive=false
!!argb nofog=false
#include "sys/defs.h"
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying float eyedist;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	eyedist = length(v_position - e_eyepos);
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 c = texture2D(s_diffuse, tc + e_time * arg_scroll) * texture2D(s_upper, tc + e_time * arg_scroll2);
	c.rgb *= e_colourident.rgb * arg_color;
	float coverage = arg_alpha * clamp(arg_proxbase - arg_proxfade * eyedist, 0.0, 1.0);
	if (arg_additive)
	{
		c.rgb = pow(max(c.rgb, vec3(0.0)), vec3(2.2)) * coverage;
		gl_FragColor = arg_nofog ? c : fog4additive(c);
	}
	else
	{
		c.a *= coverage * e_colourident.a;
		gl_FragColor = vec4(arg_nofog ? c.rgb : fog3(c.rgb), c.a);
	}
}
#endif
