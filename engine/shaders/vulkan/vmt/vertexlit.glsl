!!permu FOG
!!permu BUMP
!!permu FULLBRIGHT
!!permu REFLECTCUBEMASK
!!permu VC
!!permu SKELETAL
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
!!argb envdefault=0
!!argb bumpcube=0
!!argb ambientcube=0
!!argi tints=0

// Source VertexLitGeneric after GL plugins/hl2/glsl/vmt/vertexlit.glsl: diffuse,
// static instance bake (VC), directional light on the half-Lambert fold,
// per-pixel bump (P1763), ambient-cube relief (#BUMPCUBE, #AMBIENTCUBE, P268 C),
// Source's lighting state (e_srclight, P1919), $envmap (P268 B, P1811),
// self-illum, scroll, missing-image pattern, cutout, fog. The cascade live sun
// is the _propsun variant (P2845). GL-only: r_glsl_rtenvsphere; the rigid
// instanced variant has no per-prop cube, state or sun.
#define SOURCE_TINTS
#include "sys/defs.h"
#include "sys/source_tints.h"
#include "sys/source_cutout.h"
#include "sys/source_linearblend.h"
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
// P1919: unbumped, the linear light; bumped, the four lights' attenuation. Per vertex, as GL.
layout(location=14) varying vec4 src_v;
#endif
#ifdef SOURCE_PROP_SUN
layout(location=13) varying vec3 directed_v;	// the vertex light's directional term, which the live sun replaces
#endif
// P2200: Strata's baked direct sun share, the .vhv alpha (GL's light.a, P1780); 0 without a bake.
layout(location=15) varying float vhv_sun;

// Source's six-face cube by a unit normal (common_vertexlitgeneric_dx9.h AmbientLight).
vec3 SourceCube(vec4 face[6], vec3 n)
{
	vec3 n2 = n * n;
	return n2.x * ((n.x < 0.0) ? face[1].rgb : face[0].rgb) +
		n2.y * ((n.y < 0.0) ? face[3].rgb : face[2].rgb) +
		n2.z * ((n.z < 0.0) ? face[5].rgb : face[4].rgb);
}

// P1919, GL's SRCLIGHT helpers. A light at 6+4i: (rgb, type 0 point 1 spot 2 directional), (origin, spot exponent),
// (direction it shines, stopdot2), (constant, linear, quadratic attenuation, 1/(stopdot-stopdot2)).
bool SourceSrcOn()
{
	return !VC && !arg_ambientcube && e_srclight[0].w > 0.5;
}
vec3 SrcAmbient(vec3 n)
{
	return SourceCube(vec4[6](e_srclight[0], e_srclight[1], e_srclight[2], e_srclight[3], e_srclight[4], e_srclight[5]), n);
}
float SrcAtten(int i, vec3 wp)
{
	vec4 l0 = e_srclight[6+4*i], l1 = e_srclight[7+4*i], l2 = e_srclight[8+4*i], l3 = e_srclight[9+4*i];
	if (l0.w > 1.5)
		return 1.0;
	vec3 ld = l1.xyz - wp;
	float d2 = dot(ld, ld);
	float ood = inversesqrt(max(d2, 1e-8));
	float att = 1.0 / max(dot(l3.xyz, vec3(1.0, d2 * ood, d2)), 1e-6);
	if (l0.w > 0.5)
		att *= clamp(pow(max(0.0001, (dot(l2.xyz, -ld * ood) - l2.w) * l3.w), l1.w), 0.0, 1.0);
	return att;
}
vec3 SrcToLight(int i, vec3 wp)
{
	return (e_srclight[6+4*i].w > 1.5) ? -e_srclight[8+4*i].xyz : normalize(e_srclight[7+4*i].xyz - wp);
}
float SrcDiffuse(vec3 n, vec3 tl)
{
	float ndl = dot(n, tl);
	if (arg_halflambert)
	{
		ndl = clamp(ndl * 0.5 + 0.5, 0.0, 1.0);
		return ndl * ndl;
	}
	return max(ndl, 0.0);
}
// The four lights at world normal n and position wp, each scaled by att.
vec3 SrcLights(vec3 n, vec3 wp, vec4 att)
{
	return e_srclight[6].rgb * (att.x * SrcDiffuse(n, SrcToLight(0, wp))) +
		e_srclight[10].rgb * (att.y * SrcDiffuse(n, SrcToLight(1, wp))) +
		e_srclight[14].rgb * (att.z * SrcDiffuse(n, SrcToLight(2, wp))) +
		e_srclight[18].rgb * (att.w * SrcDiffuse(n, SrcToLight(3, wp)));
}
vec3 SrcEncode(vec3 l)	// linear to display, the sRGB curve
{
	l = max(l, vec3(0.0));
	return mix(l * 12.92, 1.055 * pow(l, vec3(1.0/2.4)) - 0.055, step(0.0031308, l));
}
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
#include "sys/skeletal.h"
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
	vec4 vertex_bake = unpackUnorm4x8(baked_rgba[prop.bake.x + gl_VertexIndex]);
	vec3 vertex_light = vertex_bake.rgb;
	vhv_sun = vertex_bake.a;
	vec3 ambient = prop.ambient.rgb, direction = prop.direction.rgb, direct = prop.direct.rgb;
	vec3 vpos = v_position, vnorm = v_normal, vsdir = v_svector, vtdir = v_tvector;
#else
	// FTESurf Patch 2487: a skinned prop (doors, ragdolls, player models) is posed here; else exactly ftetransform.
	vec3 vpos, vnorm, vsdir, vtdir;
	gl_Position = skeletaltransform_wnst(vpos, vnorm, vsdir, vtdir);
	// GL's VC (P259): only the entity's own bake, not whatever colours the draw has
	vec3 vertex_light = VC ? v_colour.rgb : vec3(1.0);
	vhv_sun = VC ? v_colour.a : 0.0;
	vec3 ambient = e_light_ambient, direction = e_light_dir, direct = e_light_mul;
#endif
	basetc = v_texcoord + e_time * arg_scroll;
	vec3 n = normalize(vnorm);
#ifdef SOURCE_PROP_SUN
	SourceSunVertexAt(vpos, n);
#endif
	mpos = vpos;
	mnorm = n;
	vec3 directed = SourcePropRamp(dot(n, direction)) * direct;
#ifdef SOURCE_PROP_SUN
	if (e_noshadowrecv < -0.5 && !arg_halflambert && !VC && !arg_ambientcube)
		directed = max(0.0, dot(n, direction)) * direct;	// P1917: folded without the sun, it is the map's lamps, by lambert
	directed_v = directed * vertex_light;
#endif
	lighting = max(vec3(0.0), ambient + directed) * vertex_light;
#ifndef SOURCE_RIGID_INSTANCING
	if (arg_ambientcube)
	{	// GL's #AMBIENTCUBE: the cube alone, by the model-space normal as GL takes it (its FIXME)
		directed = vec3(0.0);
		lighting = SourceCube(e_light_ambientcube, n) * vertex_light;
	}
	src_v = vec4(0.0);
	if (SourceSrcOn())
	{
		vec3 sw = (m_model * vec4(vpos, 1.0)).xyz;
		vec4 att = vec4(SrcAtten(0, sw), SrcAtten(1, sw), SrcAtten(2, sw), SrcAtten(3, sw));
		if (BUMP)
			src_v = att;
		else
		{
			vec3 sn = normalize((m_model * vec4(n, 0.0)).xyz);
			src_v.rgb = SrcAmbient(sn) + SrcLights(sn, sw, att);
		}
	}
#endif
	if (BUMP)
	{
		SourcePropFrame(n, vsdir, vtdir);
		ambient_v = ambient * vertex_light;
		direct_v = direct * vertex_light;
	}
#ifdef VMT_SOURCE_SHADOW
	shadowpos = SourceShadowPosition(vpos);
	directional = min(lighting, max(directed, vec3(0.0)) * vertex_light);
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
	vec3 tint = TINT_ENVTINT * (arg_envdefault ? source_envscale : 1.0);
	vec3 spec;
	if (arg_envsrcspec)
	{	// Source's order: mask, tint, contrast, saturation (Rec.601)
		spec = cube * mask * tint;
		spec = mix(spec, spec * spec, TINT_ENVCONTRAST);
		spec = mix(vec3(dot(spec, vec3(0.299, 0.587, 0.114))), spec, TINT_ENVSAT);
	}
	else	// FTE's older order: saturation (Rec.709), tint, mask
		spec = mix(vec3(dot(cube, vec3(0.2126, 0.7152, 0.0722))), cube, TINT_ENVSAT) * tint * mask;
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

	vec3 shaded = lighting, sun_relief = vec3(1.0);
	vec3 n_refl = normalize(mnorm), n_light = n_refl;
	if (BUMP)
	{
		vec3 n = n_refl, tn = normalize(texture2D(s_normalmap, basetc).rgb - 0.5);
		// GL lights from the texel as Source reads it (vertexlit.glsl:692) but
		// flips green for the reflection unless #BUMPGREENFIX (:461-463).
		n_light = normalize(tn.x * frame_s + tn.y * frame_t + tn.z * n);
		if (!arg_bumpgreenfix)
			n_refl = normalize(tn.x * frame_s - tn.y * frame_t + tn.z * n);
		else
			n_refl = n_light;
		// #BUMPCUBE (P268 C): cube(bumped normal) / cube(vertex normal) in linear light, to display with the
		// vertex light's 2.2. A flat normal or no cube (r_cubelight 0 sends zeros) gives exactly 1.
		vec3 relief = vec3(1.0);
#ifndef SOURCE_RIGID_INSTANCING
		if (arg_bumpcube)
		{
			vec3 nb = normalize((m_model * vec4(n_refl, 0.0)).xyz);	// GL's normal_f, green as above
			vec3 ng = normalize((m_model * vec4(n, 0.0)).xyz);
			relief = clamp(pow((SourceCube(e_light_ambientcube, nb) + vec3(0.0005)) /
				(SourceCube(e_light_ambientcube, ng) + vec3(0.0005)), vec3(1.0 / 2.2)), 0.0, 4.0);
			sun_relief = relief;
		}
#endif
		if (!VC && !arg_ambientcube)
		{	// P1763 (GL's BUMPSUN): the directional term per pixel over the relieved ambient part
			vec3 l = instance_lightdir * inversesqrt(max(dot(instance_lightdir, instance_lightdir), 1e-8));
			shaded = max(vec3(0.0), max(ambient_v, vec3(0.0)) * relief + SourcePropRamp(dot(n_light, l)) * direct_v);
		}
		else	// a bake or the cube alone: no directional term, the relief over all of it
			shaded = lighting * relief;
	}
#ifndef SOURCE_RIGID_INSTANCING
	if (SourceSrcOn())
	{	// P1919: Source's lighting state replaces the fold, its directional term and the relief
		vec3 src = src_v.rgb;
		if (BUMP)
		{
			vec3 snw = normalize((m_model * vec4(n_light, 0.0)).xyz);
			src = SrcAmbient(snw) + SrcLights(snw, (m_model * vec4(mpos, 1.0)).xyz, src_v);
		}
		shaded = SrcEncode(src);
	}
#endif
	float vhv_lit = 1.0;	// how much of the baked sun share lands
#ifdef SOURCE_PROP_SUN
	if (e_noshadowrecv < 0.5)
	{	// GL's order (vertexlit.glsl): the live sun in linear light over the light without it, else a shadow that takes
		// light away: down to the sky's share, or by shadow_control's colour
		float lit = PropSunVisibility();
		if (sun_props.w > 0.5 && !VC && !arg_ambientcube && (!SourceSrcOn() || e_srclight[1].w > 0.5))
		{
			if (!SourceSrcOn())
				shaded = max(lighting - (e_noshadowrecv > -0.5 ? directed_v : vec3(0.0)), vec3(0.0)) * sun_relief;
			float ndl = max(dot(normalize((m_model * vec4(n_light, 0.0)).xyz), sun_direct.xyz), 0.0);
			shaded = pow(pow(shaded, vec3(2.2)) + sun_props.rgb * pow(e_lmscale.rgb, vec3(2.2)) * (ndl * lit), vec3(1.0 / 2.2));
		}
		else
		{
			vec3 shfloor = sun_floor.rgb * e_lmscale.rgb;
			vhv_lit = lit;
			if (VC && dot(w_vhvsun.rgb, vec3(1.0)) > 0.0)
				;	// P1780: Strata's bake holds no sun, it is the share added below
			else if (dot(shfloor, vec3(1.0)) > 0.0)
			{	// P1774
				float shll = dot(shaded, vec3(0.2126, 0.7152, 0.0722)), shlf = dot(shfloor, vec3(0.2126, 0.7152, 0.0722));
				vec3 shdark = shaded;
				if (shll > shlf)
					shdark = mix(shaded * (shlf / shll), shfloor, (1.0 - shlf / shll) * 0.5);
				shaded = mix(shdark, shaded, lit);
			}
			else
				shaded *= mix(sun_shade.rgb, vec3(1.0), lit);
		}
	}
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
	// P2200, GL's P1780: Strata's baked direct sun (r_shadows_vhvsun per unit of the .vhv alpha), added in linear light
	// at the light's storage scale, where the cascades let it land (vhv_lit, GL's shsun).
	if (vhv_sun > 0.0 && dot(w_vhvsun.rgb, vec3(1.0)) > 0.0)
		shaded = pow(pow(max(shaded, vec3(0.0)), vec3(2.2)) + w_vhvsun.rgb * vhv_sun * vhv_lit * pow(e_lmscale.rgb, vec3(2.2)), vec3(1.0 / 2.2));

	// VertexLitGeneric authors its diffuse tint as a display-space multiplier.
	// Unlike LightmappedGeneric, this tint must not get another gamma conversion.
	vec3 albedo = base.rgb * TINT_COLOR;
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
