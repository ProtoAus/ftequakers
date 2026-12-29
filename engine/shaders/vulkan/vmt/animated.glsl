!!permu FOG
!!permu VC
!!cvarb hl2_lt_fold=1
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps anim:2DArray=0 lightmap
!!argf animrate=10.0
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
!!arg2f scroll=0.0 0.0
!!cvarb hl2_fog_alphamul=false
!!argb unlit=false
!!argb modellit=false
!!argb additive=false
!!argb nofog=false
!!argb masklt=false
!!argb cutoutcoverage=1
!!argf mask=0.5
!!argb vertexalpha=false
!!argb vertexcol=false
!!argb ldrlight=false
#include "sys/defs.h"
#include "sys/source_ldrlight.h"
#include "sys/source_cutout.h"
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 lm;
layout(location=2) varying vec4 vertex;
layout(location=3) varying vec3 modellight;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord + e_time * arg_scroll;
	lm = v_lmcoord;
	vertex = v_colour;
	modellight = vec3(1.0);
	if (arg_modellit)
	{
		float d = dot(v_normal, e_light_dir);
		modellight = e_light_ambient + max(cvar_hl2_lt_fold ? d * 0.5 + 0.5 : d, 0.0) * e_light_mul;
		if (VC) modellight *= v_colour.rgb;
	}
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	// Pass the fractional layer like GL; array sampling rounds and clamps it.
	float frame = mod(e_time * arg_animrate, float(max(textureSize(s_anim, 0).z, 1)));
	vec4 c = texture(s_anim, vec3(tc, frame));
	if (arg_modellit) c.rgb *= modellight;
	else if (arg_vertexcol) c.rgb *= vertex.rgb;
	if (arg_vertexalpha)
	{
		c.a *= vertex.a;
		// Match Source's painted additive coverage, including ONE/ONE passes
		// where the hardware blender does not use the alpha channel.
		if (arg_additive) c.rgb *= vertex.a;
	}
	float coverage = arg_masklt ? SourceCutoutCoverage(c.a, arg_mask) : -1.0;
	if (!arg_unlit && !arg_modellit)
	{
		if (arg_ldrlight)
			c.rgb = SourceLDRLit(c.rgb * pow(max(arg_color, vec3(0.0)), vec3(1.0 / 2.2)), texture2D(s_lightmap, lm).rgb * e_lmscale.rgb, 1.0);
		else
		{
			c.rgb *= texture2D(s_lightmap, lm).rgb * e_lmscale.rgb;
			c.rgb *= pow(max(arg_color, vec3(0.0)), vec3(1.0 / 2.2));
		}
	}
	else
		c.rgb *= arg_color;
	if (arg_unlit && !arg_modellit)
		c.rgb *= e_unlit_exposure;
	c.rgb *= e_colourident.rgb;
	c.a *= arg_alpha * e_colourident.a;
	if (arg_nofog)
		gl_FragColor = c;
	else if (arg_additive)
		gl_FragColor = fog4additive(c);
	else
		gl_FragColor = cvar_hl2_fog_alphamul ? fog4(c) : vec4(fog3(c.rgb), c.a);
	if (coverage >= 0.0)
		gl_FragColor.a = coverage;
}
#endif
