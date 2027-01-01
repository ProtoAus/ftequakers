!!ver 110 150
!!permu FOG
!!permu BUMP
!!permu LIGHTSTYLED
!!permu FULLBRIGHT
!!permu REFLECTCUBEMASK
!!permu NOFOG
!!samps diffuse

!!samps lightmap
!!samps =LIGHTSTYLED lightmap1 lightmap2 lightmap3

!!samps =BUMP normalmap
!!samps =DELUXE deluxemap
!!samps =FULLBRIGHT fullbright

// envmaps only
!!samps =REFLECTCUBEMASK reflectmask reflectcube

!!permu FAKESHADOWS
!!cvardf r_glsl_pcf
!!cvardf r_lightmap_bicubic_world=0
!!cvarf r_renderscale
!!samps =FAKESHADOWS shadowmap
!!samps sunvis
!!cvar3f r_shadows_color=0.5 0.5 0.5
!!cvar3f r_shadows_sunfloor=0 0 0
!!cvar3f r_shadows_sunlm=0 0 0
!!cvarf hl2_sungate=8
!!cvar3f r_shadows_sundir=0 0 -1
!!cvarf gl_overbright
!!cvarf r_autoexposure_sky=1
!!cvarf r_lightmap=0
!!cvarf hl2_envmap_unbuilt=0.25
!!cvarf hl2_cubemaps_unbuilt=0
!!cvarf r_shadows_bias=0.5
!!cvarf r_shadows_worldbias=0
!!cvarf r_snowcover=0
!!cvar3f r_snowcover_slope=0.73 0.78

#ifndef ENVTINT
#define ENVTINT 1.0,1.0,1.0
#endif

#ifndef ENVSAT
#define ENVSAT 1.0,1.0,1.0
#endif

//FTESurf Patch 268 B: $envmapcontrast; 0.0, no contrast, is what a material without the key gets.
#ifndef ENVCONTRAST
#define ENVCONTRAST 0.0
#endif

#include "sys/defs.h"
#ifdef FTE_MATERIAL_RAYS
varying vec3 rayOrigin;
#endif

#if !defined(NOSNOW) && !defined(ADDITIVE)
	#define SNOWCOVER	//FTESurf Patch 2287: floor snow, r_snowcover (mat_vmt.c sets NOSNOW on decals and see-through materials)
#endif

//ftesurf (P187): $alpha as a compile-time constant.  e_colourident cannot carry
//it -- that is the entity's alpha, one value per entity -- and these materials
//emit a top-level `program` with no pass, so `alphagen const` has nowhere to
//go.  Applied LAST, after any envmap block, because $basealphaenvmapmask reads
//the texture's own alpha and not the material's opacity.
#ifndef ALPHA
#define ALPHA 1.0
#endif


//ftesurf (P189): the TextureScroll proxy, as a constant velocity in texture
//units per second.  Same idiom as defaultwall.glsl's FLOWV.
#ifndef SCROLL
#define SCROLL 0.0,0.0
#endif


//ftesurf (P251): $seamless_scale -- a picture laid on from three sides.
//
//The material stops using its UVs at all and projects the base texture three
//times, down each world axis, blending by the surface normal.  That is what lets
//a mapper drape one cliff texture over a displacement without a seam anywhere.
//
//surf_three_sides (P3044, sys/surf_surfaces.h) reads and blends the three.  Which coordinate pair goes with which
//axis is fixed by the existing maps: zy, xz, xy.  Getting that wrong is invisible on a wall facing an axis and only
//shows up on a slope, which is the only place this material type is ever used.
//
//WORLD space, via m_model, not model space: a brush entity's texture stays put when the brush moves rather than
//travelling with it.  On the world model m_model is identity and the multiply folds away.
//
//$vertexcolor still counts on these materials (the VERTEXCOL multiply below).
//
//Declared inside the guard: every lightmapped world surface in the game compiles
//this file, and an unguarded pair of varyings would spend two interpolators and a
//matrix multiply on all of them to carry something only four maps ask for.
#ifdef SEAMLESS
varying vec3 seam_c;	//world position * $seamless_scale
varying vec3 seam_n;	//world normal: how much of each of the three
#endif


//ftesurf (P188): $color / $color2, the per-material tint.  Source multiplies the
//albedo by it; e_colourident cannot carry it because that is the entity's
//colormod, one value for a whole entity, and this is per-material.  Not clamped
//-- values above 1 are authored deliberately.
#ifndef COLOR
#define COLOR 1.0,1.0,1.0
#endif


varying vec2 tex_c;
#ifdef SNOWCOVER
varying vec4 snoww;	//world position, world normal's z
#endif

//ftesurf (P232): $vertexcolor / $vertexalpha.  Declared INSIDE the guard, not
//unconditionally, because this shader draws every lightmapped world surface in the
//game and only a displacement painted by the mapper has anything to say here -- an
//always-on varying would spend an interpolator on all of them to carry white.
#if defined(VERTEXCOL) || defined(VERTEXALPHA)
varying vec4 vex_color;
#endif

varying vec2 lm0;

//FTESurf Patch 2171: Strata's specular-only lights summed here, as vertexlit.glsl sums them (the same terms), instead of in
//light passes.  gl_backend.c GLBE_BindLamps sets e_lampfill only for an opaque main-view draw of the world.
#if __VERSION__ >= 140 && !defined(GL_ES) && !defined(BUMP)	//GLSL ES 3.00 has no samplerBuffer
	#define FILLW
	varying vec3 fillw_w, fillw_n;
	#ifdef FRAGMENT_SHADER
		uniform samplerBuffer s_lamptable;	//four texels a light from e_lampfill.x (GLBE_PrepareLamps, Patch 2189)
		uniform vec4 e_lampfill;	//first texel, count, how many of those reach the world (all, for the world)
	#endif
#endif

#ifdef LIGHTSTYLED
varying vec2 lm1, lm2, lm3;
#endif

#ifdef FAKESHADOWS
	varying vec3 shsunt;	//FTESurf Patch 1781: toward the sun in the surface's (s, t, n)
	uniform vec3 cvar_r_shadows_sundir;	//the sun VRAD baked with (the plugin's; shadow_control may aim the shadows elsewhere)
	varying vec4 vtexprojcoord;
	#ifdef FAKESHADOWS_CASCADE
	varying vec3 shwpos;	//FTESurf Patch 1762: world position for the sun cascades (sys/pcf.h CascadeShadowFilter)
	#endif
#endif

/* CUBEMAPS ONLY */
#ifdef REFLECTCUBEMASK
	varying vec3 eyevector;
	varying mat3 invsurface;
#endif

#ifdef VERTEX_SHADER
	void lightmapped_init(void)
	{
		lm0 = v_lmcoord;
	#ifdef LIGHTSTYLED
		lm1 = v_lmcoord2;
		lm2 = v_lmcoord3;
		lm3 = v_lmcoord4;
	#endif
	}

	void main ()
	{
		lightmapped_init();
		tex_c = v_texcoord + e_time * vec2(SCROLL);
		gl_Position = ftetransform();
	#ifdef FTE_MATERIAL_RAYS
		rayOrigin = (m_model * vec4(v_position.xyz, 1.0)).xyz;
	#endif
	#ifdef SNOWCOVER
		{	//FTESurf Patch 2287: world position and normal's z (a decal's scene tris have no normal: 0, no snow)
			vec3 sn = (m_model * vec4(v_normal, 0.0)).xyz;
			float sl = dot(sn, sn);
			snoww = vec4((m_model * vec4(v_position.xyz, 1.0)).xyz, sl > 0.0 ? sn.z * inversesqrt(sl) : 0.0);
		}
	#endif
	#ifdef FILLW
		fillw_w = (m_model * vec4(v_position.xyz, 1.0)).xyz;
		fillw_n = (m_model * vec4(v_normal, 0.0)).xyz;
	#endif
	#if defined(VERTEXCOL) || defined(VERTEXALPHA)
		vex_color = v_colour;
	#endif

	#ifdef SEAMLESS
		seam_c = (m_model * vec4(v_position.xyz, 1.0)).xyz * float(SEAMLESS);
		seam_n = (m_model * vec4(v_normal, 0.0)).xyz;
	#endif

	/* CUBEMAPS ONLY */
	#ifdef REFLECTCUBEMASK
		invsurface = mat3(v_svector, v_tvector, v_normal);

		vec3 eyeminusvertex = e_eyepos - v_position.xyz;
		eyevector.x = dot(eyeminusvertex, v_svector.xyz);
		eyevector.y = dot(eyeminusvertex, v_tvector.xyz);
		eyevector.z = dot(eyeminusvertex, v_normal.xyz);
	#endif

	#ifdef FAKESHADOWS
		vtexprojcoord = (l_cubematrix*vec4(v_position.xyz, 1.0));
		#ifdef FAKESHADOWS_CASCADE
		shwpos = (m_model*vec4(v_position.xyz, 1.0)).xyz;
		#endif
		{
			vec3 tosun = -cvar_r_shadows_sundir;
			shsunt = vec3(dot(tosun, (m_model*vec4(v_svector, 0.0)).xyz), dot(tosun, (m_model*vec4(v_tvector, 0.0)).xyz),
				dot(tosun, (m_model*vec4(v_normal, 0.0)).xyz));
		}
	#endif
	}
#endif

#ifdef FRAGMENT_SHADER
uniform float cvar_r_renderscale;
	#include "sys/fog.h"
	
#ifdef FAKESHADOWS
	//FTESurf Patch 1918: a world face takes r_shadows_worldbias, not the models' r_shadows_bias (sys/pcf.h)
	uniform float cvar_r_shadows_bias;
	uniform float cvar_r_shadows_worldbias;
	#define CASCADE_ZUNBIAS (cvar_r_shadows_bias - cvar_r_shadows_worldbias)
	#include "sys/pcf.h"
#endif

	//FTESurf Patch 1275: a cubic B-spline over the lightmap in four bilinear taps, as HL2's 20th-anniversary
	//update filters it. Each face's block has a one-texel copy of its edge around it (r_surf.c SURF_LMPAD).
	#if r_lightmap_bicubic_world
	vec3 lm_bicubic(sampler2D s, vec2 c)
	{
		vec2 p = c * e_lmsize.xy - 0.5;
		vec2 f = fract(p);
		vec2 f2 = f * f, f3 = f2 * f;
		vec2 w0 = (1.0 - 3.0*f + 3.0*f2 - f3) / 6.0;
		vec2 w1 = (4.0 - 6.0*f2 + 3.0*f3) / 6.0;
		vec2 w3 = f3 / 6.0;
		vec2 g0 = w0 + w1, g1 = 1.0 - g0;
		vec2 b = p - f + 0.5;
		vec2 h0 = (b - 1.0 + w1 / g0) * e_lmsize.zw, h1 = (b + 1.0 + w3 / g1) * e_lmsize.zw;
		return g0.y * (g0.x * texture2D(s, h0).rgb + g1.x * texture2D(s, vec2(h1.x, h0.y)).rgb) +
		       g1.y * (g0.x * texture2D(s, vec2(h0.x, h1.y)).rgb + g1.x * texture2D(s, h1).rgb);
	}
	#define LMSAMPLE(s,c) lm_bicubic(s, c)
	#else
	#define LMSAMPLE(s,c) texture2D(s, c).rgb
	#endif
	#ifdef LIGHTSTYLED
		#define LIGHTMAP0 LMSAMPLE(s_lightmap0, lm0)
		#define LIGHTMAP1 LMSAMPLE(s_lightmap1, lm1)
		#define LIGHTMAP2 LMSAMPLE(s_lightmap2, lm2)
		#define LIGHTMAP3 LMSAMPLE(s_lightmap3, lm3)
	#else
		#define LIGHTMAP LMSAMPLE(s_lightmap, lm0)
	#endif

#ifdef FAKESHADOWS
	uniform vec3 cvar_r_shadows_color;		//FTESurf Patch 1732
	uniform vec3 cvar_r_shadows_sunfloor;
#endif
	uniform vec3 cvar_r_shadows_sunlm;		//FTESurf Patch 1781
	uniform float cvar_hl2_sungate;	//FTESurf Patch 1813
#if defined(FAKESHADOWS) && defined(FAKESHADOWS_CASCADE) && FAKESHADOWS_COUNT > 1
	//FTESurf Patch 1813: the least lit of 8 taps r texels out in the tightest cascade holding the pixel (1: no cascade shadow
	//near). A cascade's leak at a contact edge is a thin strip beside its own shadow; VRAD's unlit luxels are not
	float CascadeShadowNear(sampler2DShadow smap, vec3 wpos, float r)
	{
		for (int i = 0; i < FAKESHADOWS_SUNCELLS; i++)
		{
			vec4 cp = l_fakeshadowworld[i] * vec4(wpos, 1.0);
			vec3 c = (cp.xyz/cp.w + vec3(1.0)) * 0.5;
			float e = max(max(abs(c.x-0.5), abs(c.y-0.5)), abs(c.z-0.5));
			if (e < 0.47 || (i == FAKESHADOWS_SUNCELLS-1 && e < 0.5))
			{
				vec3 sc = vec3(l_fakeshadowcell[i].xy + c.xy*l_fakeshadowcell[i].zw, c.z);
				return min(min(min(cascsamp(-r,-r), cascsamp(r,-r)), min(cascsamp(-r,r), cascsamp(r,r))),
					min(min(cascsamp(0.0,-r), cascsamp(0.0,r)), min(cascsamp(-r,0.0), cascsamp(r,0.0))));
			}
		}
		return 1.0;
	}
#endif
	uniform float cvar_gl_overbright;
	uniform float cvar_r_autoexposure_sky;	//FTESurf Patch 1811: Source exposes the envmap with the rest of the pixel
	//FTESurf Patch 2329 (Lex, 14 Dec: "a cvar for lightmap ... the world in a solid white texture with the lightmap
	//drawn on it, and also in point filtering mode ... r_lightmap 0/1/2 did nothing"): r_lightmap 1 = white surfaces
	//under their lightmap (the engine's own r_lightmap shader never reaches a Source material), 2 = the same with each
	//lightmap texel drawn as a block (snapped to texel centres with e_lmsize, as the bicubic filter reads it).
	uniform float cvar_r_lightmap;
	vec2 lmview_c(vec2 c)
	{
		return (cvar_r_lightmap > 1.5) ? (floor(c * e_lmsize.xy) + 0.5) * e_lmsize.zw : c;
	}
	vec3 lightmap_view()
	{
#ifdef LIGHTSTYLED
		return texture2D(s_lightmap0, lmview_c(lm0)).rgb * e_lmscale[0].rgb + texture2D(s_lightmap1, lmview_c(lm1)).rgb * e_lmscale[1].rgb +
		       texture2D(s_lightmap2, lmview_c(lm2)).rgb * e_lmscale[2].rgb + texture2D(s_lightmap3, lmview_c(lm3)).rgb * e_lmscale[3].rgb;
#else
		return texture2D(s_lightmap, lmview_c(lm0)).rgb * e_lmscale.rgb;
#endif
	}
	uniform float cvar_hl2_envmap_unbuilt, cvar_hl2_cubemaps_unbuilt;	//FTESurf Patch 2320
#ifdef ENVDEFAULT	//FTESurf Patch 2320: a build-dependent cube (env_cubemap / vbsp's c*_*_* / cubemapdefault) on a map that never built one
#define ENVBUILT mix(1.0, cvar_hl2_envmap_unbuilt, cvar_hl2_cubemaps_unbuilt)
#else
#define ENVBUILT 1.0
#endif
	vec3 lightmap_fragment()
	{
		vec3 lightmaps;

#ifdef LIGHTSTYLED
		lightmaps  = LIGHTMAP0 * e_lmscale[0].rgb;
		lightmaps += LIGHTMAP1 * e_lmscale[1].rgb;
		lightmaps += LIGHTMAP2 * e_lmscale[2].rgb;
		lightmaps += LIGHTMAP3 * e_lmscale[3].rgb;
#else
		lightmaps  = LIGHTMAP * e_lmscale.rgb;
#endif
		return lightmaps;
	}
#ifdef LDRLIGHT
	//FTESurf Patch 2883 (Lex: surf_anubis "a bit dark compared to momentum mod"): a map with no HDR light, lit as Source
	//lights it. The light is kept as half its 1/2.2 power in a byte, read back through the sRGB curve, scaled by 2^2.2
	//and multiplied in linear light: about a tenth more light in the dark, none in the bright. k: the light's display scale.
	vec3 ldr_lit(vec3 tex, vec3 lmv, vec3 k, float bump)
	{
		vec3 l = max(lmv, vec3(0.0)) / k, t = max(tex, vec3(0.0));
		l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l));
		l = min(0.5 * pow(l, vec3(1.0/2.2)), vec3(1.0));
		l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l)) * (4.5947934 * bump);
		l *= mix(t / 12.92, pow((t + 0.055) / 1.055, vec3(2.4)), step(0.04045, t));
		return k * mix(l * 12.92, 1.055 * pow(l, vec3(1.0/2.4)) - 0.055, step(0.0031308, l));
	}
#endif

	//surf text begin: surf_cube_colour surf_three_sides surf_three_parts surf_three_normal surf_three_light
#if __VERSION__ < 130
#define texture texture2D
#endif
#ifndef GOT_SURF_LUMA
#define GOT_SURF_LUMA
// Luminance shares of red, green and blue (BT.709).
const vec3 SURF_LUMA = vec3(0.2126, 0.7152, 0.0722);
#endif
#ifndef GOT_SURF_MOST
#define GOT_SURF_MOST
// Limits that keep odd input from overflowing.
const float SURF_MOST = 65504.0; // brightest colour, largest half float
#endif
#ifndef GOT_SURF_TINY
#define GOT_SURF_TINY
const float SURF_TINY = 1.0e-6;  // smallest divisor
#endif
#ifndef GOT_surf_cube_colour
#define GOT_surf_cube_colour
vec3 surf_cube_colour(vec3 cube, vec3 tint, float contrast, float saturation)
{
    // The order matters: tint, contrast, saturation.
    vec3 c = clamp(cube * tint, 0.0, SURF_MOST);
    c = mix(c, c * c, clamp(contrast, 0.0, 1.0));

    // Saturation may lie outside 0 to 1; the limit only stops overflow.
    float s = clamp(saturation, -SURF_MOST, SURF_MOST);
    return mix(vec3(dot(c, SURF_LUMA)), c, s);
}
#endif
#ifndef GOT_surf_three_sides
#define GOT_surf_three_sides
vec4 surf_three_sides(sampler2D image, vec3 p, vec3 n)
{
    // Squares have no kink at 0, unlike abs, so no crease can be seen.
    // The tiny extra keeps the sum above 0 even for an empty normal.
    vec3 share = min(n * n, 1.0) + SURF_TINY;
    share /= share.x + share.y + share.z;

    return texture(image, p.zy) * share.x
         + texture(image, p.xz) * share.y
         + texture(image, p.xy) * share.z;
}
#endif
#ifndef GOT_surfl_BIG
#define GOT_surfl_BIG
// Upper limit for inputs, so that products of them stay finite.
const float surfl_BIG = 1e15;
#endif
#ifndef GOT_surfl_TINY
#define GOT_surfl_TINY
// Sums of squares or products below this count as zero.
const float surfl_TINY = 1e-30;
#endif
#ifndef GOT_surfl_DIRS
#define GOT_surfl_DIRS
// The three light directions in wall space, one per column.
// They are unit length and at right angles, each with z = 1/sqrt(3).
const mat3 surfl_DIRS = mat3(
    vec3( 0.81649658,  0.0,        0.57735027),
    vec3(-0.40824829,  0.70710678, 0.57735027),
    vec3(-0.40824829, -0.70710678, 0.57735027));
#endif
#ifndef GOT_surfl_sum
#define GOT_surfl_sum
float surfl_sum(vec3 v)
{
    return v.x + v.y + v.z;
}
#endif
#ifndef GOT_surf_three_parts
#define GOT_surf_three_parts
// How much a point with normal n takes from each of the three lights.
vec3 surf_three_parts(vec3 n)
{
    // Vector times matrix: one dot product per light direction.
    vec3 c = clamp(n * surfl_DIRS, 0.0, 1.0);
    return c * c;
}
#endif
#ifndef GOT_surf_three_normal
#define GOT_surf_three_normal
// Direction in which a point with these parts looks.
vec3 surf_three_normal(vec3 parts)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    // The directions are at right angles, so the sum is as long as p.
    float len2 = dot(p, p);
    return len2 > surfl_TINY ? (surfl_DIRS * p) * inversesqrt(len2)
                             : vec3(0.0, 0.0, 1.0);
}
#endif
#ifndef GOT_surf_three_light
#define GOT_surf_three_light
// Factor from the average of the three stored lights to the light here.
float surf_three_light(vec3 parts, vec3 stored, bool even)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    vec3 s = clamp(stored, 0.0, surfl_BIG);
    float psum = surfl_sum(p);

    // Light here = dot(p, s), divided by the sum of the parts if even.
    // Average    = sum(s) / 3.
    float below = surfl_sum(s) * (even ? psum : 1.0);
    if (below > surfl_TINY)
        return 3.0 * dot(p, s) / below;

    // Nothing to compare: act as if the three lights (or parts) were equal.
    return even ? 1.0 : psum;
}
#endif
	//surf text end
	//$seamless_scale sampling, as one macro so the base map and the bump map cannot drift apart
#ifdef SEAMLESS
	#define SEAMSAMP(s) surf_three_sides(s, seam_c, seam_n)
#else
	#define SEAMSAMP(s) texture2D(s, tex_c)
#endif

#if defined(DELUXE) && defined(BUMP)
	//FTESurf Patch 1264, P3044: a bumped wall's light is stored three times, from three directions.  The lightmap is
	//the mean of the three and the deluxemap their brightness as one direction (mod_vbsp.c VBSP_BuildRNM), so its
	//part along each of the three gives the shares back.  surf_three_light turns the mean into the light at this
	//pixel (sys/surf_layers.h).  The factor is linear light and the lightmap is sRGB-encoded (VBSP_ConvertLuxel),
	//hence the 1/2.2.  A zero direction is a luxel without the three (or without static light): left alone.
	float rnm_linear()
	{
		vec3 stored = max((texture2D(s_deluxemap, lm0).rgb * 2.0 - 1.0) * surfl_DIRS, vec3(0.0));
		vec3 parts = SEAMSAMP(s_normalmap).rgb;
		if (dot(stored, vec3(1.0)) < 0.01)
			return 1.0;
	#ifdef SSBUMP
		return surf_three_light(parts, stored, false);	//an ssbump holds the parts themselves
	#else
		return surf_three_light(surf_three_parts(parts * 2.0 - 1.0), stored, true);	//DX space, as the deluxemap: no green flip
	#endif
	}
	float rnm_fragment()
	{
		return pow(rnm_linear(), 1.0 / 2.2);
	}
#endif
#ifdef FAKESHADOWS
	//FTESurf Patch 1781: the pixel's normal in (s, t, n) for the live sun -- a DX normal map's green flipped as
	//transition.glsl's cubemap path does; an ssbump's three parts put back together
	vec3 sun_normal()
	{
	#if defined(BUMP) && defined(SSBUMP)
		vec3 n = surf_three_normal(SEAMSAMP(s_normalmap).rgb);
		return vec3(n.x, -n.y, n.z);
	#elif defined(BUMP)
		vec3 n = SEAMSAMP(s_normalmap).rgb;
		return normalize(vec3(n.r, 1.0 - n.g, n.b) - 0.5);
	#else
		return vec3(0.0, 0.0, 1.0);
	#endif
	}
#endif

	vec3 env_saturation(vec3 rgb, float adjustment) {
	    vec3 intensity = vec3(dot(rgb, vec3(0.2126,0.7152,0.0722)));
	    return mix(intensity, rgb, adjustment);
	}

#ifdef SNOWCOVER
	//FTESurf Patch 2287: procedural floor snow (ENGINE_PATCHES.md). The same block is in transition.glsl and
	//engine/shaders/glsl/defaultwall.glsl; change all three together.
	uniform float cvar_r_snowcover;
	uniform vec3 cvar_r_snowcover_slope;
	float snow_hash(vec2 p)
	{
		vec3 q = fract(vec3(p.xyx) * 0.1031);
		q += dot(q, q.yzx + 33.33);
		return fract((q.x + q.y) * q.z);
	}
	float snow_noise(vec2 p)
	{
		vec2 i = floor(p);
		vec2 f = fract(p);
		f = f * f * (3.0 - 2.0 * f);
		return mix(mix(snow_hash(i), snow_hash(i + vec2(1.0, 0.0)), f.x),
			mix(snow_hash(i + vec2(0.0, 1.0)), snow_hash(i + vec2(1.0, 1.0)), f.x), f.y);
	}
	//FTESurf Patch 2531: snow_noise and its slope (x, then d/dx d/dy) from one set of corners
	vec3 snow_noise_d(vec2 p)
	{
		vec2 i = floor(p);
		vec2 f = fract(p);
		vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
		float a = snow_hash(i), b = snow_hash(i + vec2(1.0, 0.0)), c = snow_hash(i + vec2(0.0, 1.0)), k = a - b - c + snow_hash(i + vec2(1.0, 1.0));
		return vec3(a + (b - a) * u.x + (c - a) * u.y + k * u.x * u.y, du * vec2(b - a + k * u.y, c - a + k * u.x));
	}
	// P2678: powder value and analytic slope. Mix the four lattice corners together
	// in one vector. Binary fractions keep shared corner coordinates identical;
	// no extra texture, per-frame seed or view-dependent phase.
	vec3 snow_powder(vec2 p)
	{
		vec2 i = floor(p), f = fract(p);
		vec4 v = fract(vec4(i, i + 1.0) * (vec4(191.0, 281.0, 191.0, 281.0) / 1024.0));
		vec4 x = v.xzxz, y = v.yyww;
		vec4 h = fract((x * x + y) * (y * y + x) * 251.0);
		vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
		vec2 b = h.yz - h.x;
		float k = (h.w - h.z) - b.x;
		return vec3((h.x - 0.5) + dot(b, u) + k * u.x * u.y, du * (b + k * u.yx));
	}
	// P2678: procedural mip rolloff. Foot is the RMS projected pixel width on
	// the snow, not distance to the camera. Slope needs a wider filter than
	// value noise. Each band reaches zero smoothly before we skip its work.
	vec3 snow_detail(vec2 xy, vec2 p, float big, float mid, float fine, float foot)
	{
		float grain = snow_powder(p * 0.2).x * (1.0 - smoothstep(0.0, 5.0 * 0.65, foot));
		vec3 c = vec3(0.91, 0.93, 0.97) * (0.95 + 0.14 * (big - 0.5) + 0.06 * (fine - 0.5) + 0.08 * grain);
		float r9 = 1.0 - smoothstep(0.0, 9.0 * 0.42, foot);
		if (r9 > 0.0)
		{
			// P2531/P2633: keep the original broad drifts, relief and wind.
			vec2 q = xy * (1.0/9.0);
			vec3 hd = snow_noise_d(q);
			float r2 = 1.0 - smoothstep(0.0, 2.25 * 0.42, foot);
			if (r2 > 0.0)
			{
				mat2 turn = mat2(0.8, 0.6, -0.6, 0.8);
				vec3 h4 = snow_powder(turn * q * 4.0 + 7.31);
				hd += vec3(h4.x, 4.0 * (h4.yz * turn)) * (0.14 * r2);
			}
			// One more quarter-cell octave. Rotate its slope back into world space.
			vec2 scatter = vec2(0.0);
			float r16 = 1.0 - smoothstep(0.0, 0.5625 * 0.42, foot);
			if (r16 > 0.0)
			{
				mat2 turn = mat2(12.0, -5.0, 5.0, 12.0) * (1.0/13.0);
				vec3 h16 = snow_powder(turn * xy * (16.0/9.0) + 17.3);
				hd.yz += (h16.yz * turn) * (0.52 * r16);
				scatter = h16.yz * 0.26;	// unfiltered: the crystal positions must not move with the eye
			}
			float relief = dot(hd.yz, vec2(0.14, 0.1));
			float wind = sin(fract(dot(xy, vec2(0.6, 0.8)) * (1.0/14.0)) * 6.2831853 + mid * 9.0 + big * 4.0);
			float g = snow_powder(xy * (1.0/3.0)).x * 0.07 * (1.0 - smoothstep(0.0, 3.0 * 0.65, foot));
			float r1 = 1.0 - smoothstep(0.0, 0.75 * 0.65, foot);
			if (r1 > 0.0)
				// P2680: stronger where the crystals below have faded: no soft band between near and far.
				g += snow_powder(mat2(0.6, -0.8, 0.8, 0.6) * xy * (4.0/3.0) + 3.17).x * ((0.065 + 0.05 * smoothstep(0.05, 0.2, foot)) * r1);
			float dust = 1.0 - smoothstep(0.0, 0.1875 * 0.70, foot);
			if (dust > 0.0)
			{
				float ice = snow_powder(mat2(0.28, 0.96, -0.96, 0.28) * xy * (16.0/3.0) + 5.76 + scatter).x;
				// Bright tips, softer troughs; compensate the mean of the squared noise.
				g += (ice * (0.24 + 0.22 * ice) - 0.010) * dust;
			}
			c *= 1.0 + (relief * 0.6 + wind * 0.025 + (hd.x - 0.5) * 0.05) * r9 + g;
			c *= vec3(1.0) - vec3(0.03, 0.015, 0.0) * clamp(-relief * 6.0, 0.0, 1.0) * r9;
		}
		return c;
	}
	//the light's own tint taken half off the snow, so it reads as snow under coloured light; dark stays dark
	vec3 snow_light(vec3 light)
	{
		float l = dot(light, vec3(0.299, 0.587, 0.114));
		return mix(vec3(1.0), vec3(l) / max(light, vec3(0.25 * l + 1e-4)), 0.5);
	}
	//rgb: the snow's albedo (a glint goes above 1), a: how much of the pixel it covers. Call in uniform control flow
	//(the glints' derivatives).
	vec4 snow_cover(vec3 wp, float nz)
	{
#ifndef GL_ES
		vec2 jx = dFdx(wp.xy), jy = dFdy(wp.xy);	//before any early return
#endif
		//walkable floors (z >= 0.7) covered, surf ramps clear: the band's edge broken by the noise (+-0.03)
		vec2 band = cvar_r_snowcover_slope.y > cvar_r_snowcover_slope.x ? cvar_r_snowcover_slope.xy : vec2(0.73, 0.78);
		if (nz < band.x - 0.03)
			return vec4(0.0);	//walls, ramps and ceilings pay for nothing more
		vec2 p = wp.xy + wp.z * vec2(0.37, 0.23);	//floors at other heights get other drifts
		float big = snow_noise(p * (1.0/384.0));
		float mid = snow_noise(p * (1.0/96.0));
		float fine = snow_noise(p * (1.0/20.0));
		vec3 e = v_eyepos - wp;
		float d = length(e);
		float k = smoothstep(band.x, band.y, nz + (mid - 0.5) * 0.04 + (fine - 0.5) * 0.02);
		//below 1 the drifts thin out where the noise is low
		float a = min(cvar_r_snowcover, 1.0);
		k *= clamp((big * 0.55 + mid * 0.3 + fine * 0.15 + a - 1.0) * 5.0 + a, 0.0, 1.0);
#ifndef GL_ES
		float foot = sqrt(0.5 * (dot(jx, jx) + dot(jy, jy)));
#else
		float foot = d * 0.002;
#endif
		vec3 c = snow_detail(wp.xy, p, big, mid, fine, foot);
#ifndef GL_ES
		//glints: one 3-unit cell in twelve holds a crystal, drawn as a dot about two pixels wide (the floor's
		//world units per pixel from the derivatives), lit when the eye lines up with its facet (light from above)
		float det = jx.x * jy.y - jx.y * jy.x;
		float gfade = (1.0 - smoothstep(384.0, 896.0, d)) * (1.0 - smoothstep(0.12, 0.6, foot));
		if (k > 0.0 && gfade > 0.0 && abs(det) > 1e-6)
		{
			vec2 cell = floor(wp.xy * (1.0/3.0)) + floor(wp.z * (1.0/48.0)) * 17.0;
			if (snow_hash(cell) > 0.92)
			{
				vec2 at = (floor(wp.xy * (1.0/3.0)) + 0.2 + 0.6 * vec2(snow_hash(cell + 7.1), snow_hash(cell + 3.7))) * 3.0 - wp.xy;
				vec2 px = vec2(jy.y * at.x - jy.x * at.y, jx.x * at.y - jx.y * at.x) / det;
				vec3 fn = normalize(vec3(snow_hash(cell + 19.3) - 0.5, snow_hash(cell + 47.9) - 0.5, 0.6));
				float g = pow(max(dot(fn, normalize(e / max(d, 1.0) + vec3(0.0, 0.0, 1.0))), 0.0), 48.0);
				c += vec3(2.0 * g * gfade * (1.0 - smoothstep(0.6, 1.4, length(px))));
			}
		}
#endif
		return vec4(c, k);
	}
#endif

#if defined(FULLBRIGHT) && defined(SELFMIX)	//P3073: the base texture in $selfillumtint takes the light's place as far as the mask says, in linear light
	#ifndef SELFTINT
	#define SELFTINT 1.0,1.0,1.0
	#endif
	vec3 self_glow(vec3 lit, vec2 tc, float keep)
	{
		vec4 g = texture2D(s_fullbright, tc);
	#if SELFMIX == 2
		vec3 mask = g.rgb * keep;
		g.rgb = texture2D(s_diffuse, tc).rgb;
	#else
		vec3 mask = vec3(g.a * keep);
	#endif
		g.rgb = pow(g.rgb * cvar_r_autoexposure_sky, vec3(2.2)) * vec3(SELFTINT);
		return pow(mix(pow(max(lit, vec3(0.0)), vec3(2.2)), g.rgb, mask), vec3(1.0/2.2));
	}
#endif
	void main (void)
	{
		vec4 diffuse_f;
		// Evaluate the snow footprint before any alpha-test discard.
		float snowk = 0.0;
#ifdef SNOWCOVER
		vec3 snowc = vec3(0.0);
		if (cvar_r_snowcover > 0.0 && e_colourident.a >= 1.0)
		{
			vec4 snow = snow_cover(snoww.xyz, snoww.w);
			snowc = snow.rgb * e_colourident.rgb;
			snowk = snow.a;
		}
#endif

#ifdef MIPFADE
		//FTESurf Patch 1218 (mat_vmt.c VMT_MipFade): the level the screen would pick at r_renderscale 1;
		//a supersampled buffer picks finer ones and moves the fade out by that factor.
		diffuse_f = texture2D(s_diffuse, tex_c, log2(max(abs(cvar_r_renderscale), 1.0)));
#else
		diffuse_f = SEAMSAMP(s_diffuse);
#endif
		//FTESurf Patch 1288: LightmappedGeneric multiplies by $color raw between an sRGB read and an sRGB write
		//(VertexLitGeneric does not), so in linear light; on
		//the gamma values here that is ^(1/2.2). surf_eternity's $color .103 walls drew 3.5x too dark.
		diffuse_f.rgb *= e_colourident.rgb * pow(vec3(COLOR), vec3(1.0/2.2));

#ifdef MASKLT
	#ifdef FTE_ALPHACOVERAGE	// FTESurf Patch 1262: under MSAA the test's edge is a pixel of coverage, not a cut
		float a2c = (diffuse_f.a - float(MASK)) / max(fwidth(diffuse_f.a), 0.0001) + 0.5;
		if (e_alphacoverage > 0.0 ? a2c <= 0.0 : diffuse_f.a < float(MASK))
			discard;
	#else
		if (diffuse_f.a < float(MASK))
			discard;
	#endif
#endif

		//ftesurf (P232): the per-vertex tint and opacity the material asked for.
		//After the $alphatest discard for the same reason transition.glsl does it
		//there -- Source's alpha test reads the texture's alpha, and folding a
		//painted fade in first turns the faded end of the ramp into a hole.
#ifdef VERTEXCOL
		diffuse_f.rgb *= vex_color.rgb;
#endif
#ifdef VERTEXALPHA
		diffuse_f.a *= vex_color.a;
#endif

		vec3 lmv = lightmap_fragment();
#ifdef SNOWCOVER
		vec3 snowbase = diffuse_f.rgb;
		if (snowk > 0.0)
			diffuse_f.rgb = mix(snowbase, snowc * snow_light(lmv), snowk);
#endif
		float rnmlin = -1.0;	//FTESurf Patch 1781: set once the radiosity weights are in lmv
		//the world's e_lmscale also carries 2^gl_overbright (its texels are stored that much smaller, Surf_LightmapShift --
		//MDLF_NEEDOVERBRIGHT), which a prop's light does not
		float shob = exp2(clamp(floor(cvar_gl_overbright), 0.0, 2.0));
#ifdef FAKESHADOWS
		//FTESurf Patch 1732: shlit 0 shadowed .. 1 lit (the filter's 0.5..1)
		#ifdef FAKESHADOWS_CASCADE
		float shlit = 2.0*CascadeShadowFilter(s_shadowmap, vtexprojcoord, shwpos) - 1.0;	//FTESurf Patch 1762
		#else
		float shlit = 2.0*ShadowmapFilter(s_shadowmap, vtexprojcoord) - 1.0;
		#endif
#endif
		if (cvar_r_shadows_sunlm.r + cvar_r_shadows_sunlm.g + cvar_r_shadows_sunlm.b > 0.0)
		{	//FTESurf Patch 1781: Strata's world sun.  Style 0 is the indirect light and s_sunvis (1 - page) the sun VRAD baked
			//over it (VBSP_SunPageToIndirect): the bake goes back on, or under the cascades with the world in them the sun at
			//this pixel's N.L -- VRAD's 0.984 * N.L^1.4 at full sun -- shadowed by them, the bake again by 0.35 of the outer
			//cascade (its own fade starts there).  In linear light: lmv is the texel's sRGB times e_lmscale.
		#ifdef LIGHTSTYLED
			vec3 shk = max(e_lmscale[0].rgb / shob, vec3(1e-4));
		#else
			vec3 shk = max(e_lmscale.rgb / shob, vec3(1e-4));
		#endif
			vec3 lml = max(lmv, vec3(0.0)) / shk;
			lml = mix(lml / 12.92, pow((lml + 0.055) / 1.055, vec3(2.4)), step(0.04045, lml));
			float sunbake = 1.0 - LMSAMPLE(s_sunvis, lm0).r;	//filtered as the lightmap is (P1275 bicubic)
			vec3 sun = cvar_r_shadows_sunlm * sunbake;
		#if defined(DELUXE) && defined(BUMP)
			rnmlin = mix(rnm_linear(), 1.0, snowk);	//snow hides the bumps
			lml *= rnmlin;
			sun *= rnmlin;
		#endif
		#ifdef FAKESHADOWS
			sun *= clamp(shlit, 0.0, 1.0);	//a shadow takes the baked sun out where the live sun is not drawn (worldcast 0, one map)
		#endif
		#ifdef FAKESHADOWS_CASCADE
			if (abs(l_fakeshadowinfo[0].x - 1.0) < 0.5 && l_fakeshadowinfo[0].z > 0.5)	//FTESurf Patch 2230: 1 = world cast, live sun
			{
				vec4 swc = l_fakeshadowworld[FAKESHADOWS_SUNCELLS-1] * vec4(shwpos, 1.0);
				vec3 swe = abs((swc.xyz/swc.w + vec3(1.0)) * 0.5 - vec3(0.5));
				float sunw = 1.0 - clamp((max(max(swe.x, swe.y), swe.z) - 0.30) / 0.05, 0.0, 1.0);
				vec3 sunn = sun_normal();
				if (snowk > 0.0)
					sunn = normalize(mix(sunn, vec3(0.0, 0.0, 1.0), snowk));
			#ifdef BUMP
				float ndl = max(dot(sunn, shsunt) * inversesqrt(max(dot(shsunt, shsunt), 1e-8)), 0.0);
			#else
				float ndl = max(shsunt.z, 0.0);	//the unit sun on the unit normal: no tangent (degenerate on a cliff) involved
			#endif
				float sunfull = 0.984 * pow(ndl, 1.4);
				//FTESurf Patch 1813: no more than the bake allows -- where VRAD baked no sun (a wall's foot, a beam's edge) the
				//cascades' bias let a lit strip through; a penumbra of 1/hl2_sungate of full sun keeps the cascade's edge. Only
				//beside a cascade shadow: VRAD leaves some open ground unlit (save 22, behind the half-pipe), the cascades do not
				float sungate = cvar_hl2_sungate > 0.0 ? clamp(sunbake * cvar_hl2_sungate / max(sunfull, 0.05), 0.0, 1.0) : 1.0;
			#if FAKESHADOWS_COUNT > 1
				if (sungate < 1.0 && shlit > 0.0)	//where the cascade lights it: elsewhere the gate changes nothing
					sungate = mix(sungate, 1.0, min(CascadeShadowNear(s_shadowmap, shwpos, 3.0), CascadeShadowNear(s_shadowmap, shwpos, 8.0)));
			#endif
				sun = mix(sun, cvar_r_shadows_sunlm * (sunfull * clamp(shlit, 0.0, 1.0) * sungate), sunw);
			}
		#endif
			lml += sun;
			lmv = shk * mix(lml * 12.92, 1.055 * pow(lml, vec3(1.0/2.4)) - 0.055, step(0.0031308, lml));
	#ifdef SNOWCOVER
			//FTESurf Patch 2634: the tint is taken off the sun too. Against the indirect alone (P2287) a blue sky's
			//correction warmed the snow under a warm sun as well: salmon on surf_colin_blaster_69000 and bhop_canals
			if (snowk > 0.0)
				diffuse_f.rgb = mix(snowbase, snowc * snow_light(lmv), snowk);
	#endif
		}
#ifdef FAKESHADOWS
		else
		{	//over a lightmap that holds the sun's shadows (r_shadows_sunfloor, a Strata map without the page) a shadow only
			//takes the sun out, down to the sky's share; elsewhere it is shadow_control's colour (r_shadows_color)
		#ifdef LIGHTSTYLED
			vec3 shfloor = cvar_r_shadows_sunfloor * e_lmscale[0].rgb / shob;
		#else
			vec3 shfloor = cvar_r_shadows_sunfloor * e_lmscale.rgb / shob;
		#endif
			if (shfloor.r + shfloor.g + shfloor.b > 0.0)
			{	//FTESurf Patch 1774: down to the floor's LEVEL, the lightmap's own hue kept part-way
				float shll = dot(lmv, vec3(0.2126, 0.7152, 0.0722)), shlf = dot(shfloor, vec3(0.2126, 0.7152, 0.0722));
				vec3 shdark = lmv;
				if (shll > shlf)
				{
					float shr = shlf / shll;
					shdark = mix(lmv * shr, shfloor, (1.0 - shr) * 0.5);
				}
				lmv = mix(shdark, lmv, shlit);
			}
			else
				diffuse_f.rgb *= mix(cvar_r_shadows_color, vec3(1.0), shlit);
		}
#endif
#ifdef LDRLIGHT
	#ifdef LIGHTSTYLED
		vec3 ldrk = max(e_lmscale[0].rgb / shob, vec3(1e-4));
	#else
		vec3 ldrk = max(e_lmscale.rgb / shob, vec3(1e-4));
	#endif
	#if defined(DELUXE) && defined(BUMP)
		diffuse_f.rgb = ldr_lit(diffuse_f.rgb, lmv, ldrk, rnmlin < 0.0 ? mix(rnm_linear(), 1.0, snowk) : 1.0);
	#else
		diffuse_f.rgb = ldr_lit(diffuse_f.rgb, lmv, ldrk, 1.0);
	#endif
#else
		diffuse_f.rgb *= lmv;
#endif
#if defined(DELUXE) && defined(BUMP) && !defined(LDRLIGHT)
		if (rnmlin < 0.0)
			diffuse_f.rgb *= mix(rnm_fragment(), 1.0, snowk);	//FTESurf Patch 1264 (2287: not under snow)
#endif

/* CUBEMAPS ONLY */
#ifdef REFLECTCUBEMASK
	/* We currently only use the normal/bumpmap for cubemap warping. move this block out once we do proper radiosity normalmapping */
	#ifdef BUMP
		vec4 normal_f = SEAMSAMP(s_normalmap);
		#ifdef SSBUMP
		{	//FTESurf Patch 1264: the three parts of an ssbump, and it mirrors where they look together
			vec3 n = surf_three_normal(normal_f.rgb);
			normal_f.rgb = vec3(n.x, -n.y, n.z);	//into the green-flipped space below
		}
		#else
		/* Source's normalmaps are in the DX format where the green channel is flipped */
		normal_f.g = 1.0 - normal_f.g;
		normal_f.rgb = normalize(normal_f.rgb - 0.5);
		#endif
	#else
		vec4 normal_f = vec4(0.0,0.0,1.0,0.0);
	#endif


	//FTESurf Patch 268 B: which picture masks the reflection, under #ENVSRCMASK.
	//  no mask key at all        -> no mask, full strength
	//  $basealphaenvmapmask      -> one minus the base alpha; this is the only inverted one
	//  $normalmapalphaenvmapmask -> the normal map's alpha as it is, and only when there is a normal map
	#ifdef ENVSRCMASK
		#if defined(ENVFROMMASK)
			//We have a dedicated reflectmask
			#define refl texture2D(s_reflectmask, tex_c).r
		#else
			#if defined(ENVFROMBASE)
				#define refl 1.0 - diffuse_f.a
			#else
				#if defined(ENVFROMNORM) && defined(BUMP)
					//ftesurf (P251): normal_f.a rather than a second fetch -- see
					//the note in the verbatim arm below.
					#define refl normal_f.a
				#else
					#define refl 1.0
				#endif
			#endif
		#endif
	//FTESurf Patch 268 B: without #ENVSRCMASK the arms below are today's, verbatim.
	#else

	#if defined(ENVFROMMASK)
		/* We have a dedicated reflectmask */
		#define refl texture2D(s_reflectmask, tex_c).r
	#else
		/* when ENVFROMBASE is set or a normal isn't present, we're getting the reflectivity info from the diffusemap's alpha channel */
		#if defined(ENVFROMBASE) || !defined(BUMP)
			#define refl 1.0 - diffuse_f.a
		#else
			/* when ENVFROMNORM is set, we don't invert the refl */
			//ftesurf (P251): normal_f.a, not a second texture2D of the same
			//sampler.  Identical without $seamless_scale, and with it the
			//re-fetch would have used the material's UVs while the normal
			//itself came from the triplanar projection -- two different
			//texels from one map.  One fetch fewer, too.
			#if defined(ENVFROMNORM)
				#define refl normal_f.a
			#else
				#define refl 1.0 - normal_f.a
			#endif
		#endif
	#endif

	//FTESurf Patch 268 B: end of the ENVSRCMASK wrapper.
	#endif


		vec3 cube_c = reflect(-eyevector, normal_f.rgb);
		float probeScale = ENVBUILT;	//FTESurf Patch 2320
		vec3 cube_sat = vec3(ENVSAT);
		cube_c = cube_c.x * invsurface[0] + cube_c.y * invsurface[1] + cube_c.z * invsurface[2];
		cube_c = (m_model * vec4(cube_c.xyz, 0.0)).xyz;
		vec3 envLight = textureCube(s_reflectcube, cube_c).rgb;
	#ifdef FTE_MATERIAL_RAYS
		// Keep implicit texture derivatives outside the branch. Skip the BVH
		// only where the final specular term is exactly zero.
		if ((refl) != 0.0 && snowk != 1.0 && any(notEqual(vec3(ENVTINT), vec3(0.0))))
			envLight = materialEnvironment(rayOrigin, cube_c, envLight, probeScale);
	#endif
		vec3 cube_tint = vec3(ENVTINT) * probeScale;
	//FTESurf Patch 268 B, P3044: under #ENVSRCSPEC the reflection takes the material's settings in the order the
	//materials were made for: mask and tint, contrast, saturation (surf_cube_colour, sys/surf_surfaces.h).
	//Without it: saturation first, then the tint, and no contrast.
	//`refl` is a macro that may expand to `1.0 - diffuse_f.a`, so it is always
	//spelled vec3(refl,refl,refl) here and never used as a bare factor.
	//FTESurf Patch 1811: in LINEAR light, as Source: cube * mask * tint, contrast, saturation, then the tonemap scale (the
	//exposure, r_autoexposure_sky^2.2) and the add onto the linear diffuse, encoded after (this cube is sRGB-encoded).
	#ifdef ENVSRCSPEC
		vec3 spec = pow(envLight, vec3(2.2)) * (1.0 - snowk) * vec3(refl,refl,refl);	//snow is matte
		spec = surf_cube_colour(spec, cube_tint, float(ENVCONTRAST), cube_sat.r);
		diffuse_f.rgb = pow(pow(max(diffuse_f.rgb, vec3(0.0)), vec3(2.2)) + spec * pow(cvar_r_autoexposure_sky, 2.2), vec3(1.0/2.2));
	//FTESurf Patch 268 B: without #ENVSRCSPEC, today's term, verbatim.
	#else
		vec3 cube_t = env_saturation(pow(envLight, vec3(2.2)), cube_sat.r);
		cube_t *= cube_tint;
		cube_t *= 1.0 - snowk;
		diffuse_f.rgb = pow(pow(max(diffuse_f.rgb, vec3(0.0)), vec3(2.2)) + (cube_t * vec3(refl,refl,refl)) * pow(cvar_r_autoexposure_sky, 2.2), vec3(1.0/2.2));
	//FTESurf Patch 268 B: end of the ENVSRCSPEC wrapper.
	#endif
#endif

	#if defined(FULLBRIGHT) && defined(SELFMIX)
		diffuse_f.rgb = self_glow(diffuse_f.rgb, tex_c, 1.0 - snowk);
	#elif defined(FULLBRIGHT)
		diffuse_f.rgb += texture2D(s_fullbright, tex_c).rgb * (1.0 - snowk) * texture2D(s_fullbright, tex_c).a;
	#endif

		//FTESurf Patch 844: and the entity's renderamt.  1 on the world and an opaque entity.
		//Under $basealphaenvmapmask the base alpha is the mask, so a faded entity
		//takes its renderamt alone.
	#ifdef ENVFROMBASE
		if (e_colourident.a < 1.0)
			diffuse_f.a = 1.0;
	#endif
		diffuse_f.a *= float(ALPHA) * e_colourident.a;

	vec4 outcol = diffuse_f;
#ifndef NOFOG
	// Preserve the opt-in legacy alpha-multiplied fog path (Patch 299).
	#if #include "cvar/hl2_fog_alphamul"
		#define VMT_LEGACY_FOG_ALPHA
		outcol = fog4(outcol);
	#endif
#endif
#if defined(MASKLT) && defined(FTE_ALPHACOVERAGE)
	if (e_alphacoverage > 0.0)
		outcol.a = min(a2c, 1.0);
#endif
	//FTESurf Patch 1814: an alpha-blended pass blended as in linear light (GLBE_LinearBlend): the colour and alpha that make
	//the blender's mix of display values linear light's exactly over black and over white (within ~0.05 between)
	if (e_linearout > 0.5)
	{
		vec3 s = max(outcol.rgb, vec3(0.0));
		float a = clamp(outcol.a, 0.0, 1.0);
		vec3 l = a * mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s));
		vec3 l1 = l + (1.0 - a);
		vec3 g0 = mix(l * 12.92, 1.055 * pow(l, vec3(1.0/2.4)) - 0.055, step(0.0031308, l));
		vec3 g1 = mix(l1 * 12.92, 1.055 * pow(l1, vec3(1.0/2.4)) - 0.055, step(0.0031308, l1));
		float ap = clamp(1.0 - dot(g1 - g0, vec3(0.2126, 0.7152, 0.0722)), 1e-3, 1.0);
		outcol = vec4(g0 / ap, ap);
	}
#if !defined(NOFOG) && !defined(VMT_LEGACY_FOG_ALPHA)
	// Fog the blend result, not its inputs: at full fog the pass must blend
	// the fog colour over itself, never brighten the receiving surface.
	outcol.rgb = fog3(outcol.rgb);
#endif
#ifdef FILLW
	if (e_lampfill.y > 0.5)
	{	//added after the fog, as the additive light pass is (fog3additive)
		float fn2 = dot(fillw_n, fillw_n);
		vec3 fn = fn2 > 0.0 ? fillw_n * inversesqrt(fn2) : vec3(0.0);	//never a NaN: it would turn the whole pixel black
		vec3 fe = (m_model * vec4(e_eyepos, 1.0)).xyz - fillw_w;
		float fe2 = dot(fe, fe);
		fe = fe2 > 0.0 ? fe * inversesqrt(fe2) : fn;
		float fnv = max(dot(fn, fe), 1e-4);
		vec3 fsum = vec3(0.0);
		for (int i = 0; i < 256; ++i)
		{
			if (float(i) >= e_lampfill.y)
				break;
			int fi = int(e_lampfill.x) + i * 4;
			vec4 fp = texelFetch(s_lamptable, fi);
			vec3 fd = fp.xyz - fillw_w;
			float fd2 = dot(fd, fd);
			float famt = max(1.0 - fd2 / fp.w, 0.0);
			if (famt > 0.0 && fd2 > 0.0)
			{
				vec4 fc = texelFetch(s_lamptable, fi + 1);
				vec4 fa = texelFetch(s_lamptable, fi + 3);
				if (fa.x > 0.0)
				{	//FTESurf Patch 2189: Source's falloff (gl_backend.c GLBE_LampFalloff)
					float fdd = sqrt(fd2);
					famt = clamp(4.0 - fdd * fa.w, 0.0, 1.0) / max(fa.x + fdd * (fa.y + fdd * fa.z), 1e-6);
				}
				vec3 fl = fd * inversesqrt(fd2);
				float fnl = dot(fn, fl);
				if (fc.w > 0.0)
				{
					float c = -dot(fl, texelFetch(s_lamptable, fi + 2).xyz);
					famt = c > 0.0 ? famt * max(1.0 - (1.0 - c * c) / (c * c) * fc.w, 0.0) : 0.0;
				}
				if (fnl > 0.0 && famt > 0.0)
				{
					vec3 fh = fl + fe;
					float fh2 = dot(fh, fh);
					float fq = 1.0 - (fh2 > 0.0 ? max(dot(fe, fh), 0.0) * inversesqrt(fh2) : 0.0);
					fsum += fc.rgb * (famt * (0.04 + 0.96 * fq * fq * fq * fq * fq) * fnl * 0.5 / (fnl + fnv));
				}
			}
		}
		outcol.rgb += fog3additive(fsum);
	}
#endif
	if (cvar_r_lightmap > 0.5) outcol.rgb = lightmap_view();	//FTESurf Patch 2329
	gl_FragColor = outcol;
	}
#endif
