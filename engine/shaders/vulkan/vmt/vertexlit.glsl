!!permu FOG
!!permu BUMP
!!permu FULLBRIGHT
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
!!cvarb hl2_lt_fold=1
// Five material samplers: bindings 2-6. SOURCE_RIGID_BAKE_BINDING below follows them.
!!samps diffuse normalmap fullbright reflectcube reflectmask
!!argb nofog=false
!!argb masklt=false
!!argb cutoutcoverage=1
!!argb linearblend=0
!!argf mask=0.5
!!argb halflambert=false
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
!!arg2f scroll=0.0 0.0
!!argf misspat=0.0
!!argb bumpgreenfix=0
!!arg3f envtint=1.0 1.0 1.0
!!argf envsat=1.0
!!argf envcontrast=0.0
!!argb envfrombase=0
!!argb envfrommask=0
!!argb envfromnorm=0
!!argb envsrcmask=0
!!argb envsrcspec=0
!!argb envsrcpost=0

// Source VertexLitGeneric after GL plugins/hl2/glsl/vmt/vertexlit.glsl: diffuse,
// static instance bake, directional light on the half-Lambert fold, per-pixel
// bump (P1763), $envmap (P268 B, P1811), self-illum, scroll, missing-image
// pattern, cutout, fog. GL-only inputs are not here: the ambient cube
// (#BUMPCUBE, AMBIENTCUBE), e_srclight (P1919), the GL cascade/live sun and
// the Strata .vhv sun share, r_glsl_rtenvsphere and GPU skinning.
#include "sys/defs.h"
#include "sys/source_cutout.h"
#include "sys/source_linearblend.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"

// Locations 3 and 6 belong to sys/source_propsun.h.
layout(location=0) varying vec2 basetc;
layout(location=1) varying vec3 lighting;
layout(location=7) varying vec3 mpos;	// model space
layout(location=8) varying vec3 mnorm;
layout(location=9) varying vec3 frame_s;
layout(location=10) varying vec3 frame_t;
layout(location=11) varying vec3 ambient_v;	// ambient * bake, for the per-pixel BUMP light
layout(location=12) varying vec3 direct_v;	// direct * bake
#ifdef SOURCE_RIGID_INSTANCING
// 2 + the five samplers: the packer and VK_FinishProg number the
// storage buffer after every sampler.
#define SOURCE_RIGID_BAKE_BINDING 7
layout(location=4) flat varying vec4 instance_colour;
layout(location=13) flat varying vec3 instance_lightdir;
#ifdef VERTEX_SHADER
struct RigidProp
{
	mat4 mvp;
	vec4 ambient;
	vec4 direction;
	vec4 direct;
	vec4 colour;
	uvec4 bake; // x: RGBA8 element offset in the resident slab
};
layout(std140, binding=1) uniform rigid_props { RigidProp props[32]; };
layout(std430, binding=SOURCE_RIGID_BAKE_BINDING) readonly buffer rigid_bake { uint baked_rgba[]; };
#endif
#else
#define instance_colour e_colourident
#define instance_lightdir e_light_dir
#endif
#ifdef VMT_SOURCE_SHADOW
#include "sys/sourceshadow.h"
layout(location=2) varying vec3 shadowpos;
layout(location=5) varying vec3 directional;
#endif

// The Source ambient-cube fold solves the unlit and lit endpoints for this
// ramp. Keep the material override for the legacy fold as on GL.
float SourcePropRamp(float d)
{
	return (arg_halflambert || cvar_hl2_lt_fold) ? max(d * 0.5 + 0.5, 0.0) : max(d, 0.0);
}

#ifdef VERTEX_SHADER
// GL uses the authored tangents (vertexlit.glsl:285-289). The VK pass-program
// and rigid draws bind constant fallback tangents, so orthonormalise against n:
// a bogus frame then only rotates the relief instead of skewing the light.
void SourcePropFrame(vec3 n, vec3 s, vec3 t)
{
	vec3 so = s - n * dot(n, s);
	if (!(dot(so, so) > 1e-8))
		so = cross(abs(n.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0), n);
	frame_s = normalize(so);
	frame_t = cross(n, frame_s);
	if (dot(frame_t, t) < 0.0)
		frame_t = -frame_t;
}

void main()
{
#ifdef SOURCE_RIGID_INSTANCING
	RigidProp prop = props[gl_InstanceIndex];
	vec4 clip = prop.mvp * vec4(v_position, 1.0);
	clip.y *= -1.0;
	clip.z = (clip.z + clip.w) * 0.5;
	gl_Position = clip;
	instance_colour = prop.colour;
	instance_lightdir = prop.direction.xyz;
	vec3 vertex_light = unpackUnorm4x8(baked_rgba[prop.bake.x + gl_VertexIndex]).rgb;
	vec3 ambient = prop.ambient.rgb, direction = prop.direction.rgb, direct = prop.direct.rgb;
#else
	gl_Position = ftetransform();
	vec3 vertex_light = v_colour.rgb;
	vec3 ambient = e_light_ambient, direction = e_light_dir, direct = e_light_mul;
#endif
#ifdef SOURCE_PROP_SUN
	SourceSunVertex();
#endif
	basetc = v_texcoord + e_time * arg_scroll;
	vec3 n = normalize(v_normal);
	mpos = v_position;
	mnorm = n;
	vec3 directed = SourcePropRamp(dot(n, direction)) * direct;
	lighting = max(vec3(0.0), ambient + directed) * vertex_light;
	if (BUMP)
	{
		SourcePropFrame(n, v_svector, v_tvector);
		ambient_v = ambient * vertex_light;
		direct_v = direct * vertex_light;
	}
#ifdef VMT_SOURCE_SHADOW
	shadowpos = SourceShadowPosition(v_position);
	directional = min(lighting, max(directed, vec3(0.0)) * v_colour.rgb);
#endif
}
#endif

#ifdef FRAGMENT_SHADER
// GL's refl macro (vertexlit.glsl:489-531). Under #ENVSRCMASK, Source's bumped
// helper drops $envmapmask and $basealphaenvmapmask; only the unbumped read them.
float SourcePropEnvMask(float basealpha)
{
	if (arg_envsrcmask)
	{
		if (arg_envfrommask && !BUMP)
			return texture2D(s_reflectmask, basetc).r;
		if (arg_envfrombase && !BUMP)
			return 1.0 - basealpha;
		return (arg_envfromnorm && BUMP) ? texture2D(s_normalmap, basetc).a : 1.0;
	}
	if (arg_envfrommask)
		return texture2D(s_reflectmask, basetc).r;
	if (arg_envfrombase || !BUMP)
		return 1.0 - basealpha;
	return arg_envfromnorm ? texture2D(s_normalmap, basetc).a : 1.0 - texture2D(s_normalmap, basetc).a;
}

// Linear-light reflection (vertexlit.glsl:548-578). GL reflects in tangent
// space and maps back; with an orthonormal frame that is this model-space
// reflection, which also leaves an unbumped prop independent of its tangents.
vec3 SourcePropEnvmap(vec3 n, float mask)
{
	vec3 dir = (m_model * vec4(reflect(mpos - e_eyepos, n), 0.0)).xyz;
	vec3 cube = pow(textureCube(s_reflectcube, dir).rgb, vec3(2.2));
	vec3 spec;
	if (arg_envsrcspec)
	{	// Source's order: mask, tint, contrast, saturation (Rec.601)
		spec = cube * mask * arg_envtint;
		spec = mix(spec, spec * spec, arg_envcontrast);
		spec = mix(vec3(dot(spec, vec3(0.299, 0.587, 0.114))), spec, arg_envsat);
	}
	else	// FTE's older order: saturation (Rec.709), tint, mask
		spec = mix(vec3(dot(cube, vec3(0.2126, 0.7152, 0.0722))), cube, arg_envsat) * arg_envtint * mask;
	return spec;
}

vec3 SourcePropAddLinear(vec3 rgb, vec3 spec)
{
	return pow(pow(max(rgb, vec3(0.0)), vec3(2.2)) + spec, vec3(1.0 / 2.2));
}

void main()
{
	vec4 base;
	if (arg_misspat > 0.0)
	{	// P1824: the missing image's relief, projected down the model axes and
		// weighted by the triangle's own normal (smoothed corners streak).
		vec3 p = mpos * arg_misspat;
		vec3 w = cross(dFdx(p), dFdy(p));
		w = pow(abs(normalize(dot(w, w) > 1e-20 ? w : mnorm)), vec3(4.0));
		w /= dot(w, vec3(1.0));
		base = w.x * texture2D(s_diffuse, p.zy) + w.y * texture2D(s_diffuse, p.xz) + w.z * texture2D(s_diffuse, p.xy);
	}
	else
		base = texture2D(s_diffuse, basetc);
	float coverage = arg_masklt ? SourceCutoutCoverage(base.a, arg_mask) : -1.0;

	vec3 shaded = lighting;
	vec3 n_refl = normalize(mnorm);
	if (BUMP)
	{
		vec3 n = n_refl, tn = normalize(texture2D(s_normalmap, basetc).rgb - 0.5);
		// GL lights from the texel as Source reads it (vertexlit.glsl:692) but
		// flips green for the reflection unless #BUMPGREENFIX (:461-463).
		vec3 n_light = normalize(tn.x * frame_s + tn.y * frame_t + tn.z * n);
		if (!arg_bumpgreenfix)
			n_refl = normalize(tn.x * frame_s - tn.y * frame_t + tn.z * n);
		else
			n_refl = n_light;
		// P1763: the directional term per pixel; a VRAD-baked prop has no
		// directional half, so this leaves its bake as it was.
		vec3 l = instance_lightdir * inversesqrt(max(dot(instance_lightdir, instance_lightdir), 1e-8));
		shaded = max(vec3(0.0), ambient_v + SourcePropRamp(dot(n_light, l)) * direct_v);
	}
#ifdef SOURCE_PROP_SUN
	shaded *= PropSunMultiplier();
#endif
#ifdef VMT_SOURCE_SHADOW
	if (w_source_shadow.x > 0.0)
	{
		float lit = SourceShadowVisibility(shadowpos);
		if (w_source_shadow.w != 0.0)
		{
			gl_FragColor = vec4(vec3(lit), coverage >= 0.0 ? coverage : base.a * e_colourident.a * arg_alpha);
			return;
		}
		// The currently folded directional term is not a dedicated sun
		// channel. Preserve the ambient floor; don't darken the full bake.
		shaded -= directional * (1.0 - lit);
	}
#endif

	// VertexLitGeneric authors its diffuse tint as a display-space multiplier.
	// Unlike LightmappedGeneric, this tint must not get another gamma conversion.
	vec3 albedo = base.rgb * arg_color;
	vec3 spec = vec3(0.0);
#ifndef SOURCE_RIGID_INSTANCING
	// The rigid variant has no per-prop m_model or e_eyepos.
	if (REFLECTCUBEMASK)
	{
		spec = SourcePropEnvmap(n_refl, SourcePropEnvMask(base.a));
		if (!arg_envsrcpost)	// GL's default: the prop's own light dims it
			albedo = SourcePropAddLinear(albedo, spec);
	}
#endif
	vec3 rgb = albedo * shaded * instance_colour.rgb;
#ifndef SOURCE_RIGID_INSTANCING
	// #ENVSRCPOST: Source adds the envmap after lighting, without colormod,
	// under the exposure (GL's cvar_r_autoexposure_sky; a VK !!cvar would be a
	// specialization constant, so read the per-draw copy).
	if (REFLECTCUBEMASK && arg_envsrcpost)
		rgb = SourcePropAddLinear(rgb, spec * pow(e_unlit_exposure, 2.2));
#endif
	if (FULLBRIGHT)
	{	// $selfillum: the mask is the self-illum map's alpha
		vec4 glow = texture2D(s_fullbright, basetc);
		rgb += glow.rgb * glow.a;
	}

	vec4 col = vec4(rgb, base.a * instance_colour.a * arg_alpha);
	// VertexLitGeneric blends with straight alpha. On opaque props the
	// base alpha can instead be a mask; it must not multiply the fogged RGB.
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
