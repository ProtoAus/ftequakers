!!permu FOG
!!permu BUMP
!!permu FULLBRIGHT
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=1
!!cvarb r_fog_linear=0
!!cvarb hl2_fog_alphamul=0
!!cvarb r_lightmap_bicubic_world=0
!!cvarf r_renderscale=1
!!samps diffuse lightmap sunvis
!!samps normalmap deluxemap fullbright reflectmask reflectcube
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
!!arg2f scroll=0.0 0.0
!!argb mipfade=false
!!argb ssbump=false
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
!!argi selfmix=0
!!arg3f selftint=1.0 1.0 1.0

// GL arguments not here: LIGHTSTYLED, which GL sets only for a batch with
// lightmap[1] (gl_backend.c); a Source BSP builds its batches with
// paintlightmaps (mod_vbsp.c), so Mod_Batches_AllocLightmaps gives one page
// and Surf_BuildLightMap mixes the styles into it. FAKESHADOWS
// (VK's live sun is the _propsun variant), DELUXE (inferred from the bound
// deluxemap, sys/source_world_bump.h). #ENVSAT=r,g,b: GL reads only r.

#define SOURCE_LM_BICUBIC
#define SOURCE_TINTS
#include "sys/defs.h"
#include "sys/source_tints.h"
#include "sys/source_baked_light.h"
#include "sys/source_ldrlight.h"
#include "sys/source_cutout.h"
#include "sys/source_linearblend.h"
#include "sys/source_seamless.h"
#include "sys/source_world_bump.h"
#include "sys/source_world_env.h"
#include "sys/source_floor_snow.h"
#include "sys/fog.h"

layout(location=0) varying vec2 basetc;
layout(location=1) varying vec2 lmtc;
layout(location=2) varying vec4 vertex;

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	SourceSeamlessVertex();
	SourceEnvVertex();
	SourceSnowVertex();
#ifdef SOURCE_PROP_SUN
	SourceSunVertex();
#endif
	basetc = v_texcoord + e_time * arg_scroll;
	lmtc = v_lmcoord;
	vertex = v_colour;
}
#endif

#ifdef FRAGMENT_SHADER
// P3073: the base texture in $selfillumtint takes the light's place as far as the mask says, in linear light.
vec3 SelfGlow(vec3 lit, vec2 tc, float keep)
{
	vec4 g = texture2D(s_fullbright, tc);
	vec3 mask = (arg_selfmix == 2 ? g.rgb : vec3(g.a)) * keep;
	if (arg_selfmix == 2)
		g.rgb = texture2D(s_diffuse, tc).rgb;
	g.rgb = pow(g.rgb * e_unlit_exposure, vec3(2.2)) * arg_selftint;
	return pow(mix(pow(max(lit, vec3(0.0)), vec3(2.2)), g.rgb, mask), vec3(1.0 / 2.2));
}
void main()
{
	vec4 snow = SourceFloorSnow();
	vec4 base;
	if (arg_mipfade)	// P1218: the mip r_renderscale 1 would pick (never with seamless)
		base = texture2D(s_diffuse, basetc, log2(max(abs(cvar_r_renderscale), 1.0)));
	else
		base = SourceBaseSample(s_diffuse, basetc);
	float coverage = arg_masklt ? SourceCutoutCoverage(base.a, arg_mask) : -1.0;
	if (arg_vertexcol)
		base.rgb *= vertex.rgb;
	if (arg_vertexalpha)
		base.a *= vertex.a;
	vec4 bump = BUMP ? SourceBaseSample(s_normalmap, basetc) : vec4(0.5, 0.5, 1.0, 1.0);
	float rnm = BUMP ? SourceRNMLinear(texture2D(s_deluxemap, lmtc).rgb, bump.rgb, arg_ssbump) : 1.0;
	vec3 indirect;
#ifdef SOURCE_PROP_SUN
	if (BUMP)
		source_sun_normal = normalize(mix(SourceBumpNormal(bump, true, arg_ssbump), vec3(0.0, 0.0, 1.0), snow.a));
#endif
	vec3 light = SourceBakedLight(lmtc, arg_ldrlight ? 1.0 : rnm, snow.a, indirect);	// P2883 takes rnm below
	vec3 tint = pow(max(TINT_COLOR, vec3(0.0)), vec3(1.0 / 2.2));
	vec3 rgb = base.rgb * light * e_colourident.rgb * tint;
	if (snow.a > 0.0)
		rgb = SourceSnowAlbedo(base.rgb * e_colourident.rgb * tint, snow, indirect) * light;
	if (arg_ldrlight)
	{
		rgb = base.rgb * e_colourident.rgb * tint;
		if (snow.a > 0.0)
			rgb = SourceSnowAlbedo(rgb, snow, indirect);
		rgb = SourceLDRLit(rgb, light, mix(rnm, 1.0, snow.a));
	}
#ifdef SOURCE_PROP_SUN
	rgb *= PropSunMultiplier();
#endif
	if (REFLECTCUBEMASK)
		rgb = SourceEnvAdd(rgb, SourceBumpNormal(bump, BUMP, arg_ssbump), SourceEnvMask(base.a, bump.a, basetc) * (1.0 - snow.a));
	if (FULLBRIGHT && arg_selfmix != 0)
		rgb = SelfGlow(rgb, basetc, 1.0 - snow.a);
	else if (FULLBRIGHT)
	{
		vec4 glow = texture2D(s_fullbright, basetc);
		rgb += glow.rgb * glow.a * (1.0 - snow.a);
	}
	// P844: under $basealphaenvmapmask the base alpha is the mask, so a faded
	// entity takes its renderamt alone.
	float alpha = (arg_envfrombase && e_colourident.a < 1.0) ? 1.0 : base.a;
	vec4 col = vec4(rgb, alpha * e_colourident.a * arg_alpha);
	if (!arg_nofog && cvar_hl2_fog_alphamul)
		col = fog4(col);
	if (coverage >= 0.0)
		col.a = coverage;
	col = SourceLinearBlend(col);
	if (!arg_nofog && !cvar_hl2_fog_alphamul)
		col.rgb = fog3(col.rgb);
	// GL overrides RGB last. Keep the material's fade, linear blend and cutout alpha.
	if (source_lightmap > 0.5)
		col.rgb = SourceLightmapView(lmtc);
	gl_FragColor = col;
}
#endif
