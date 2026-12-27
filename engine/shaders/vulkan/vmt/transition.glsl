!!permu FOG
!!permu BUMP
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=0
!!cvarb r_lightmap_bicubic_world=0
!!samps diffuse upper lower lightmap sunvis
!!samps normalmap specular reflectmask reflectcube
!!argb noblend=false
!!argb blendmod=false
!!argb nofog=0
!!argf seamless=0.0
!!argb masklt=false
!!argb cutoutcoverage=1
!!argf mask=0.5
!!arg3f color=1.0 1.0 1.0
!!argb vertexcol=false
!!argb vertexalpha=false
!!argf alpha=1.0
!!arg2f scroll=0.0 0.0
!!argb bump2=false
!!arg3f envtint=1.0 1.0 1.0
!!argf envsat=1.0
!!argf envcontrast=0.0
!!argb envfrombase=false
!!argb envfrommask=false
!!argb envfromnorm=false
!!argb envsrcmask=false
!!argb envsrcspec=false
!!argb envdefault=false
!!argb nosnow=false
!!argb ldrlight=false
!!argb additive=false
!!argi tints=0

// $bumpmap2 rides s_specular, as in GL. Not here: LIGHTSTYLED (never set for a
// Source BSP) and FAKESHADOWS (see lightmapped.glsl); GL's transition has no
// radiosity normal mapping.

#define SOURCE_LM_BICUBIC
#define SOURCE_TINTS
#include "sys/defs.h"
#include "sys/source_tints.h"
#include "sys/source_baked_light.h"
#include "sys/source_ldrlight.h"
#include "sys/source_cutout.h"
#include "sys/source_seamless.h"
#include "sys/source_world_bump.h"
#include "sys/source_world_env.h"
#include "sys/source_floor_snow.h"
#include "sys/fog.h"

layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 lm;
layout(location=2) varying vec4 vertex;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord + e_time * arg_scroll;
	lm = v_lmcoord;
	vertex = v_colour;
	gl_Position = ftetransform();
	SourceSeamlessVertex();
	SourceEnvVertex();
	SourceSnowVertex();
#ifdef SOURCE_PROP_SUN
	SourceSunVertex();
#endif
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 snow = SourceFloorSnow();
	vec4 base = SourceBaseSample(s_diffuse, tc);
	float blend = 0.0;
	if (!arg_noblend)
	{
		blend = vertex.a;
		if (arg_blendmod)
		{
			vec2 shape = texture2D(s_lower, tc).rg;
			float lo = clamp(shape.g-shape.r, 0.0, 1.0);
			float hi = clamp(shape.g+shape.r, 0.0, 1.0);
			blend = hi > lo ? smoothstep(lo, hi, blend) : step(lo, blend);
		}
		base = mix(base, SourceBaseSample(s_upper, tc), blend);
	}
	float coverage = arg_masklt ? SourceCutoutCoverage(base.a, arg_mask) : -1.0;
	vec4 bump = vec4(0.5, 0.5, 1.0, 1.0);
#ifdef SOURCE_PROP_SUN
	if (BUMP)
#else
	if (BUMP && REFLECTCUBEMASK)
#endif
	{
		bump = SourceBaseSample(s_normalmap, tc);
		// P251: lerp the texels by the diffuse's (reshaped) blend before
		// unpacking, as lightmappedgeneric_ps2_3_x.h:378-382.
		if (arg_bump2 && !arg_noblend)
			bump = mix(bump, SourceBaseSample(s_specular, tc), blend);
	}
#ifdef SOURCE_PROP_SUN
	if (BUMP)
		source_sun_normal = normalize(mix(SourceBumpNormal(bump, true, false), vec3(0.0, 0.0, 1.0), snow.a));
#endif
	vec3 indirect;
	vec3 light = SourceBakedLight(lm, 1.0, snow.a, indirect);
	vec3 tint = pow(max(TINT_COLOR, vec3(0.0)), vec3(1.0 / 2.2));
	if (snow.a > 0.0)
	{
		if (arg_vertexcol)
			base.rgb *= vertex.rgb;
		base.rgb = SourceSnowAlbedo(base.rgb * e_colourident.rgb * tint, snow, indirect);
		base.rgb = arg_ldrlight ? SourceLDRLit(base.rgb, light, 1.0) : base.rgb * light;
	}
	else if (arg_ldrlight)
	{
		if (arg_vertexcol)
			base.rgb *= vertex.rgb;
		base.rgb = SourceLDRLit(base.rgb * e_colourident.rgb * tint, light, 1.0);
	}
	else
	{
		base.rgb *= e_colourident.rgb * light * tint;
		if (arg_vertexcol)
			base.rgb *= vertex.rgb;
	}
	if (arg_vertexalpha)
		base.a *= vertex.a;
#ifdef SOURCE_PROP_SUN
	base.rgb *= PropSunMultiplier();
#endif
	if (REFLECTCUBEMASK)
		base.rgb = SourceEnvAdd(base.rgb, SourceBumpNormal(bump, BUMP, false), SourceEnvMask(base.a, bump.a, tc) * (1.0 - snow.a));
	vec4 col = vec4(base.rgb, base.a * e_colourident.a * arg_alpha);
	// GL's transition shader keeps fog on the lightmap view and preserves material alpha.
	if (source_lightmap > 0.5)
		col.rgb = SourceLightmapView(lm);
	// Source uses straight alpha; only the legacy fog mode premultiplies.
	if (!arg_nofog)
		col = cvar_hl2_fog_alphamul ? fog4(col) : vec4(fog3(col.rgb), col.a);
	if (coverage >= 0.0)
		col.a = coverage;
	gl_FragColor = col;
}
#endif
