!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse upper lower lightmap
!!argb noblend=false
!!argb blendmod=false
!!argb masklt=false
!!argf mask=0.5
!!arg3f color=1.0 1.0 1.0
!!argb vertexcol=false
!!argb vertexalpha=false
!!argf alpha=1.0
#include "sys/defs.h"
#include "sys/fog.h"

layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 lm;
layout(location=2) varying vec4 vertex;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	lm = v_lmcoord;
	vertex = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 base = texture2D(s_diffuse, tc);
	if (!arg_noblend)
	{
		float blend = vertex.a;
		if (arg_blendmod)
		{
			vec2 shape = texture2D(s_lower, tc).rg;
			float lo = clamp(shape.g-shape.r, 0.0, 1.0);
			float hi = clamp(shape.g+shape.r, 0.0, 1.0);
			blend = hi > lo ? smoothstep(lo, hi, blend) : step(lo, blend);
		}
		base = mix(base, texture2D(s_upper, tc), blend);
	}
	if (arg_masklt && base.a < arg_mask)
		discard;
	base.rgb *= e_colourident.rgb * texture2D(s_lightmap, lm).rgb * e_lmscale.rgb * pow(arg_color, vec3(1.0/2.2));
	if (arg_vertexcol)
		base.rgb *= vertex.rgb;
	if (arg_vertexalpha)
		base.a *= vertex.a;
	gl_FragColor = fog4(vec4(base.rgb, base.a * e_colourident.a * arg_alpha));
}
#endif
