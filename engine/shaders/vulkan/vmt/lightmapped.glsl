!!permu FOG
!!cvarb r_fog_exp2=1
!!cvarb r_fog_linear=0
!!cvarb hl2_fog_alphamul=0
!!samps diffuse lightmap sunvis
!!argb nofog=false
!!argb linearblend=0
!!argf seamless=0.0
!!argb masklt=false
!!argb cutoutcoverage=1
!!argf mask=0.5
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
!!argb vertexalpha=false
!!argb vertexcol=false

#include "sys/defs.h"
#include "sys/source_baked_light.h"
#include "sys/source_cutout.h"
#include "sys/source_linearblend.h"
#include "sys/source_seamless.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"

layout(location=0) varying vec2 basetc;
layout(location=1) varying vec2 lmtc;
layout(location=2) varying vec4 vertex;

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	SourceSeamlessVertex();
#ifdef SOURCE_PROP_SUN
	SourceSunVertex();
#endif
	basetc = v_texcoord;
	lmtc = v_lmcoord;
	vertex = v_colour;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec4 base = SourceBaseSample(s_diffuse, basetc);
	float coverage = arg_masklt ? SourceCutoutCoverage(base.a, arg_mask) : -1.0;
	if (arg_vertexcol)
		base.rgb *= vertex.rgb;
	if (arg_vertexalpha)
		base.a *= vertex.a;
	vec3 rgb = base.rgb * SourceBakedLight(lmtc) * e_colourident.rgb * pow(max(arg_color, vec3(0.0)), vec3(1.0 / 2.2));
#ifdef SOURCE_PROP_SUN
	rgb *= PropSunMultiplier();
#endif
	vec4 col = vec4(rgb, base.a * e_colourident.a * arg_alpha);
	if (!arg_nofog && cvar_hl2_fog_alphamul)
		col = fog4(col);
	if (coverage >= 0.0)
		col.a = coverage;
	col = SourceLinearBlend(col);
	if (!arg_nofog && !cvar_hl2_fog_alphamul)
		col.rgb = fog3(col.rgb);
	gl_FragColor = col;
}
#endif
