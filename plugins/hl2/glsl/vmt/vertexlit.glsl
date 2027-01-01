!!ver 100 150
!!permu FRAMEBLEND
!!permu BUMP
!!permu FOG
!!permu NOFOG
!!permu SKELETAL
!!permu FULLBRIGHT
!!permu AMBIENTCUBE
!!permu VC			// FTESurf Patch 259: VRAD's own per-vertex bake for THIS prop instance (sp_N.vhv), as a multiplier over `light`
!!permu REFLECTCUBEMASK
!!permu INSTANCED	// FTESurf Patch 831: one draw for a run of identical props, each prop's values from s_instdata
!!samps diffuse
!!samps =BUMP normalmap
!!samps =FULLBRIGHT fullbright
!!samps rtenvsphere:2D=0
!!permu FAKESHADOWS
!!cvardf r_glsl_pcf
!!cvardf r_glsl_rtenvsphere
//FTESurf Patch 304: the ramp between the two lighting slots, and the OTHER HALF
//of mod_vbsp.c's hl2_lt_fold -- one cvar drives both so they cannot disagree.
//The "=1" is only the fallback for a build where the hl2 plugin never registered
//it; in FTESurf VBSP_Init has already done so by the time this compiles.
!!cvardf hl2_lt_fold=1
!!samps =FAKESHADOWS shadowmap
!!cvar3f r_shadows_color=0.5 0.5 0.5
!!cvar3f r_shadows_sunfloor=0 0 0
!!cvar3f r_shadows_vhvsun=0 0 0
!!cvar3f r_shadows_sunlm=0 0 0
!!cvar3f r_shadows_sundir=0 0 -1
!!cvarf r_autoexposure_sky=1
!!cvarf hl2_envmap_unbuilt=0.25
!!cvarf hl2_cubemaps_unbuilt=0

// envmaps only
!!samps =REFLECTCUBEMASK reflectmask reflectcube
// FTESurf Patch 2166: the lamps' specular (gloss in alpha), the texture rtlight.glsl's light pass reads
!!samps =SPECULAR specular
!!cvardf r_skipDiffuse

#include "sys/defs.h"
#ifdef FTE_MATERIAL_RAYS
varying vec3 rayOrigin;
#endif

//FTESurf Patch 831: a run of identical props in one draw. gl_backend.c packs each prop's
//per-entity values, 18 RGBA32F texels a prop from e_instbase (layout at GLBE_SubmitInstancedRun),
//and these names stand in for the uniforms the single-prop draw sets. The baked vertex
//colours come from one pooled RGBA8 buffer, a texel per vertex.
#ifdef INSTANCED
	uniform samplerBuffer s_instdata;
	uniform samplerBuffer s_instvc;
	uniform int e_instbase;
	flat varying int inst_id;
	#ifdef VERTEX_SHADER
		#define INST_ID gl_InstanceID
	#else
		#define INST_ID inst_id
	#endif
	vec4 instfetch(int k)
	{
		return texelFetch(s_instdata, e_instbase + INST_ID*18 + k);
	}
	#define e_eyepos (instfetch(7).xyz)
	#define e_light_ambient (instfetch(8).rgb)
	#define e_light_dir (instfetch(9).xyz)
	#define e_light_mul (instfetch(10).rgb)
	#define e_colourident (instfetch(11))
	#define e_noshadowrecv (instfetch(8).w)	//FTESurf Patch 1732: per prop (gl_backend.c BE_NoShadowRecv)
	#define inst_origin vec3(instfetch(4).w, instfetch(5).w, instfetch(6).w)
	#define m_model mat4(vec4(instfetch(4).xyz,0.0), vec4(instfetch(5).xyz,0.0), vec4(instfetch(6).xyz,0.0), vec4(0.0,0.0,0.0,1.0))
	vec3 inst_cube[6];
	#define e_light_ambientcube inst_cube
	void instcube()
	{
		for (int i = 0; i < 6; i++)
			inst_cube[i] = instfetch(12+i).rgb;
	}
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


//ftesurf (P188): $color / $color2, the per-material tint.  Source multiplies the
//albedo by it; e_colourident cannot carry it because that is the entity's
//colormod, one value for a whole entity, and this is per-material.  Not clamped
//-- values above 1 are authored deliberately.
#ifndef COLOR
#define COLOR 1.0,1.0,1.0
#endif


varying vec2 tex_c;
varying vec3 norm;
varying vec4 light;	//.a: FTESurf Patch 1780, Strata's baked direct sun share (the .vhv alpha), 0 without
#ifdef MISSPAT
	//FTESurf Patch 1824: a missing image's relief detail (mat_vmt.c VMT_MissPatternSet), projected down the model's own
	//axes at MISSPAT tiles per unit -- its UVs were laid out for the absent texture, at any scale. Weighted by the
	//triangle's own normal: a Propper box's smoothed corner normals blend in the projections edge-on to its faces (streaks).
	varying vec3 mp_pos;
#endif
#ifdef VC
	uniform vec3 cvar_r_shadows_vhvsun;	//FTESurf Patch 1780: linear sun per unit of it, set by the game on a cascade map
#endif

//FTESurf Patch 1763: a bumped prop takes its directional light per PIXEL through the normal map, as Source's
//VertexLitGeneric does (its local lights, the sun among them); the vertex stage hands over the light's direction in
//tangent space, its colour and its own per-vertex term, which the pixel replaces.  Not on a VRAD-baked prop (VC: the
//directional half is zero there) nor under #AMBIENTCUBE (no directional term).
#if defined(BUMP) && !defined(VC) && !defined(AMBIENTCUBE)
	#define BUMPSUN
	varying vec3 sun_t;
	varying vec3 sun_rgb;
	varying vec3 sun_v;
#endif
//FTESurf Patch 1783: on a Strata map with the cascades live (r_shadows_sunlm, as the world: lightmapped.glsl), a prop
//with no VRAD bake takes the true sun per pixel -- lambert, as VertexLitGeneric lights it, shadowed by the cascades --
//in place of the light fold's directional term (a cube from one trace at its origin, on a half-lambert ramp: the
//corrugated ramp drew flat where Momentum's grooves go dark).
uniform float cvar_r_autoexposure_sky;	//FTESurf Patch 1811: Source exposes the envmap with the rest of the pixel
uniform float cvar_hl2_envmap_unbuilt, cvar_hl2_cubemaps_unbuilt;	//FTESurf Patch 2320
#ifdef ENVDEFAULT	//FTESurf Patch 2320: a build-dependent cube (env_cubemap / vbsp's c*_*_* / cubemapdefault) on a map that never built one
#define ENVBUILT mix(1.0, cvar_hl2_envmap_unbuilt, cvar_hl2_cubemaps_unbuilt)
#else
#define ENVBUILT 1.0
#endif
#if defined(FAKESHADOWS) && !defined(VC) && !defined(AMBIENTCUBE)
	#define LIVESUN
	varying vec3 lsun_t;	//toward the sun in (s, t, n)
	varying vec3 lsun_v;	//the vertex stage's directional term, which the live sun replaces
	uniform vec3 cvar_r_shadows_sundir;
	uniform vec3 cvar_r_shadows_sunlm;
#endif

//FTESurf Patch 1919: Source's lighting of a model, when e_srclight[0].w is set (gl_alias.c R_ModelSrcLight; layout at
//entity_t::srclight, colours exposed): ambient light from six sides plus up to four lamps, all in linear light.
//Without a normal map all of it per vertex; with one, what arrives of each lamp per vertex and the rest per pixel from
//the bumped world normal.  It replaces the fold's ramp, BUMPSUN and BUMPCUBE; the live cascade sun still adds on.
#if !defined(INSTANCED) && !defined(VC) && !defined(AMBIENTCUBE)
	#define SRCLIGHT
	uniform vec4 e_srclight[22];	//SRCLIGHT_VEC4S
	#ifdef BUMP
		varying vec4 lampreach;	//how much of each lamp arrives
		varying vec3 lampplace;	//where, world space
	#else
		varying vec3 lamplight;
	#endif
	#ifdef HALFLAMBERT
		#define LAMPSOFT true
	#else
		#define LAMPSOFT false
	#endif
	#define LAMP_REACH(i, p) ModelLight_Reach(e_srclight[6+4*i], e_srclight[7+4*i], e_srclight[8+4*i], e_srclight[9+4*i], p)
	#define LAMP_FACING(i, p, n) ModelLight_Facing(e_srclight[6+4*i], e_srclight[7+4*i], e_srclight[8+4*i], p, n, LAMPSOFT)
	#define LAMP_LIGHT(i, p, n) ModelLight_Lamp(e_srclight[6+4*i], e_srclight[7+4*i], e_srclight[8+4*i], e_srclight[9+4*i], p, n, LAMPSOFT)
	#define LAMP_COLOUR(i) max(e_srclight[6+4*i].rgb, vec3(0.0))
	#define LAMP_AMBIENT(n) ModelLight_Ambient(e_srclight[0].rgb, e_srclight[1].rgb, e_srclight[2].rgb, e_srclight[3].rgb, e_srclight[4].rgb, e_srclight[5].rgb, n)
#endif
//surf text begin: surf_cube_colour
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
//surf text end
#if defined(SRCLIGHT) || (defined(BUMPCUBE) && defined(BUMP))
//model_lamps.h begin (P3040: a copy of engine/shaders/vulkan/sys/model_lamps.h, tools/test_model_lamps.py compares them)
// model_lamps.h: the light of a few lamps and of six-sided ambient light on a model.
// GLSL text with functions only; the OpenGL and the Vulkan renderer both include it.
//
// Written from a description (clean room, 29 Dec 2026).
//
// This program is free software; you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version. It comes WITHOUT ANY WARRANTY; see the license.
//
// Units: map units, world space, linear light with 1.0 = full white and no upper limit.
//
// A lamp is four vec4, made by the caller:
//   a: rgb colour; w kind: 0 = all directions, 1 = cone, 2 = sun
//   b: xyz place; w cone power
//   c: xyz the way the lamp shines, unit length; w cosine of the outer cone edge
//   d: xyz the distance numbers k0 k1 k2; w 1 / (cosine of inner edge - cosine of outer edge)
// All 16 numbers 0 means no lamp.
//
// Many tests below are written as !(x > 0.0) and not as x <= 0.0: a broken number (NaN) fails
// every comparison, so this form sends it to the safe answer too.

#ifndef MODEL_LAMPS_H
#define MODEL_LAMPS_H

// Unit vector along v, or 0 0 0 if v has no length.
// The largest part is divided out first, because the square of a long distance does not fit into
// the small floats that some phones use in pixel shaders.
vec3 ModelLight_Direction (vec3 v)
{
	float big = max(max(abs(v.x), abs(v.y)), abs(v.z));

	if (!(big > 1.0e-30))
		return vec3(0.0);
	v /= big;
	return v / length(v);
}

// One colour from linear light to its display value.
float ModelLight_DisplayOne (float l)
{
	if (!(l > 0.0))
		return 0.0;
	if (l <= 0.0031308)
		return 12.92 * l;
	return 1.055 * pow(l, 1.0 / 2.4) - 0.055;
}

// Ambient light from six sides. The squares of a unit normal add up to 1, so the result is a true
// blend of the three sides the normal looks at and never brighter than the brightest of them.
vec3 ModelLight_Ambient (vec3 px, vec3 nx, vec3 py, vec3 ny, vec3 pz, vec3 nz, vec3 n)
{
	vec3 part = n * n;
	vec3 light = part.x * ((n.x >= 0.0) ? px : nx);

	light += part.y * ((n.y >= 0.0) ? py : ny);
	light += part.z * ((n.z >= 0.0) ? pz : nz);
	return max(light, vec3(0.0));
}

// How much of the lamp arrives at p, without the facing of the surface.
// Meant for the corners of the triangles, also when the model has a normal map.
float ModelLight_Reach (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p)
{
	vec3 way = p - b.xyz;
	float dist;
	float sum;
	float base;
	float x;

	// The sun comes first: it has no place, so its distance numbers must not be able to switch it off.
	if (a.w > 1.5)
		return 1.0;

	// Nested form of k0 + k1 * D + k2 * D * D. It never squares D alone, so a far lamp with k2 = 0
	// does not run out of the number range.
	dist = length(way);
	sum = d.x + dist * (d.y + dist * d.z);

	// This is also where an empty lamp (all numbers 0) ends.
	if (!(sum > 0.0))
		return 0.0;

	// Very close to a lamp with k0 = 0 the sum can be so small that 1 / sum is no longer a number.
	base = 1.0 / max(sum, 1.0e-20);

	if (a.w < 0.5)
		return base;

	x = (dot(c.xyz, ModelLight_Direction(way)) - c.w) * d.w;
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);

	// x is above 0 here, so the power is always defined.
	return base * min(pow(x, max(b.w, 0.0)), 1.0);
}

// How the surface looks at the lamp.
// Meant for the corners without a normal map and for every pixel with one.
float ModelLight_Facing (vec4 a, vec4 b, vec4 c, vec3 p, vec3 n, bool soft)
{
	vec3 t;
	float x;

	if (a.w > 1.5)
		t = -c.xyz;
	else
		t = ModelLight_Direction(b.xyz - p);

	// t is either a unit vector or nothing. Without a direction the soft curve would still give a
	// quarter of the light, so this case has to leave early.
	if (dot(t, t) < 0.5)
		return 0.0;

	x = dot(n, t);
	if (soft)
		x = x * 0.5 + 0.5;

	// Cut before squaring: a value below 0 would come back as light on the far side.
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);
	return soft ? x * x : x;
}

// The whole light of one lamp, for models without a normal map. The caller adds up all lamps and
// the ambient light and blends the sum over the triangle.
vec3 ModelLight_Lamp (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p, vec3 n, bool soft)
{
	// The upper end is far above any real lamp. It only makes sure that the colour times the largest
	// possible reach, added up over four lamps, still fits into a float.
	vec3 colour = clamp(a.rgb, 0.0, 1.0e15);

	return colour * (ModelLight_Reach(a, b, c, d, p) * ModelLight_Facing(a, b, c, p, n, soft));
}

// Linear light to display values, sRGB standard curve. Light above 1 stays on the curve, so the
// caller decides what to do with it.
vec3 ModelLight_Display (vec3 l)
{
	return vec3(ModelLight_DisplayOne(l.r), ModelLight_DisplayOne(l.g), ModelLight_DisplayOne(l.b));
}

#endif // MODEL_LAMPS_H
//model_lamps.h end
#endif

/* CUBEMAPS ONLY */
//FTESurf Patch 2166: up to LAMP_PER of the map's unshadowed Strata point lights, summed here instead of in light passes.
//gl_backend.c GLBE_BindLamps fills them; the terms are rtlight.glsl's #SOURCEGROUP loop, in world space.
#if __VERSION__ >= 140 && !defined(GL_ES) && !defined(BUMP)	//GLSL ES 3.00 has no samplerBuffer
	#define LAMPS
	#define LAMP_PER 16	//gl_backend.c GL_LAMP_PERENT
	#define FILL_PER 16	//FTESurf Patch 2763: GL_FILL_PERENT, the specular-only lights a prop lists
	uniform samplerBuffer s_lamptable;	//three texels a light: origin and r^2, colour and channel, Source falloff (Patch 2189)
	#ifdef INSTANCED	//each prop's counts and indices: LAMP_TEXELS texels from e_instlampbase, -1 without a table (GLBE_SubmitInstancedRun)
		uniform int e_instlampbase;
		#define LAMP_TEXELS (1 + LAMP_PER/4 + FILL_PER/4)
		#define LAMP_HEAD (e_instlampbase < 0 ? vec2(0.0) : texelFetch(s_instdata, e_instlampbase + INST_ID*LAMP_TEXELS).xy)
		#define LAMP_IDX(k) (texelFetch(s_instdata, e_instlampbase + INST_ID*LAMP_TEXELS + 1 + (k)))
		#define FILL_IDX(k) (texelFetch(s_instdata, e_instlampbase + INST_ID*LAMP_TEXELS + 1 + LAMP_PER/4 + (k)))
		#define LAMP_ORIGIN inst_origin
	#else
		uniform float e_lampcount;
		uniform vec4 e_lampidx[LAMP_PER/4];
		#define LAMP_HEAD vec2(e_lampcount, e_lampfill.w)
		#define LAMP_IDX(k) (e_lampidx[k])
		uniform vec4 e_fillidx[FILL_PER/4];
		#define FILL_IDX(k) (e_fillidx[k])
		#define LAMP_ORIGIN (m_model[3].xyz)
	#endif
	varying vec3 lamp_w, lamp_n;
	uniform vec4 e_lampfill;	//FTESurf Patch 2171: Strata's specular-only lights, from texel x, y of them; z of those reach the world
	uniform vec4 e_lampfillbox[2];	//FTESurf Patch 2180: where the rest can reach (gl_backend.c GLBE_FillUniforms)
#endif
#ifdef REFLECTCUBEMASK
	varying vec3 eyevector;
#endif
//FTESurf Patch 268 C: #BUMPCUBE needs invsurface too, to carry the normal map's
//tangent-space normal back to model space -- and it has to work on a bumped prop with
//no $envmap at all, which is exactly the prop that has no REFLECTCUBEMASK.
#if defined(REFLECTCUBEMASK) || defined(BUMPCUBE) || (defined(SRCLIGHT) && defined(BUMP))
	varying mat3 invsurface;
#endif

#ifndef ENVTINT
#define ENVTINT 1.0,1.0,1.0
#endif

#ifndef ENVSAT
#define ENVSAT 1.0
#endif

//FTESurf Patch 268 B: $envmapcontrast; 0.0, no contrast, is what a material without the key gets.
#ifndef ENVCONTRAST
#define ENVCONTRAST 0.0
#endif


#ifdef FAKESHADOWS
	varying vec4 vtexprojcoord;
	#ifdef FAKESHADOWS_CASCADE
	varying vec3 shwpos;	//FTESurf Patch 1762: world position for the sun cascades (sys/pcf.h CascadeShadowFilter)
	#endif
	uniform vec3 cvar_r_shadows_color;	//FTESurf Patch 1732
	uniform vec3 cvar_r_shadows_sunfloor;
	#ifdef INSTANCED
	uniform mat4 l_cubeworld;			//FTESurf Patch 1732: the projection alone; each prop's matrix is per instance
	#else
	uniform float e_noshadowrecv;		//FTESurf Patch 1732: 1 = a Source model that casts (no self-shadow)
	#endif
#endif

#ifdef VERTEX_SHADER
	#include "sys/skeletal.h"

#if !defined(BUMP) || defined(SRCLIGHT)
	//Unbumped imports may omit a usable UV tangent. Live sun and reflections
	//still need an orthogonal frame; never normalize its zero binormal.
	//n is the unit geometric normal. Keep every usable authored frame intact.
	void VMT_UnbumpedFrame(vec3 n, inout vec3 s, inout vec3 t)
	{
		float s2 = dot(s, s);
		float t2 = dot(t, t);
		vec3 ns = cross(n, s);
		if (!(s2 > 1e-20 && s2 < 1e20 && t2 < 1e20 &&
			  t2 > 1e-12 * s2 && dot(ns, ns) > 1e-8 * s2))
		{
			vec3 axis = abs(n.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
			s = normalize(cross(axis, n));
			t = cross(n, s);
		}
	}
#endif

	float lambert(vec3 normal, vec3 dir)
	{
		return dot(normal, dir);
	}

	float halflambert(vec3 normal, vec3 dir)
	{
		return (dot(normal, dir) * 0.5) + 0.5;
	}

	void main (void)
	{
		vec3 n, s, t, w;
		tex_c = v_texcoord + e_time * vec2(SCROLL);
		gl_Position = skeletaltransform_wnst(w,n,s,t);
	#ifdef INSTANCED
		//the same product ftetransform() makes, with this prop's model-view-projection
		inst_id = gl_InstanceID;
		gl_Position = mat4(instfetch(0), instfetch(1), instfetch(2), instfetch(3)) * vec4(w, 1.0);
		#ifdef AMBIENTCUBE
			instcube();
		#endif
	#endif
	#ifdef FTE_MATERIAL_RAYS
		#ifdef INSTANCED
		rayOrigin = (m_model * vec4(w, 0.0)).xyz + inst_origin;
		#else
		rayOrigin = (m_model * vec4(w, 1.0)).xyz;
		#endif
	#endif
		norm = n = normalize(n);
	#ifdef LAMPS
		{	//world position, and the normal through the inverse of the prop's scale (rtlight.glsl #SOURCERT)
			vec3 c0 = m_model[0].xyz, c1 = m_model[1].xyz, c2 = m_model[2].xyz;
			lamp_w = (m_model * vec4(w, 0.0)).xyz + LAMP_ORIGIN;
			lamp_n = c0 * (n.x / dot(c0, c0)) + c1 * (n.y / dot(c1, c1)) + c2 * (n.z / dot(c2, c2));
		}
	#endif
	#ifdef MISSPAT
		mp_pos = w * float(MISSPAT);
	#endif
	#ifndef BUMP
		VMT_UnbumpedFrame(n, s, t);
	#elif defined(SRCLIGHT)
		//FTESurf Patch 3040: the lamps light a bumped model by its normal map, so a corner without a tangent needs a
		//frame too. Repaired here because a driver may drop a test for an invalid normal in the pixel shader.
		if (e_srclight[0].w > 0.5)
			VMT_UnbumpedFrame(n, s, t);
	#endif
		s = normalize(s);
		t = normalize(t);
		light.rgba = vec4(e_light_ambient, 1.0);

	#ifdef AMBIENTCUBE
		//no specular effect here. use rtlights for that.
		vec3 nn = norm*norm; //FIXME: should be worldspace normal.
		light.rgb = nn.x * e_light_ambientcube[(norm.x<0.0)?1:0] +
				nn.y * e_light_ambientcube[(norm.y<0.0)?3:2] +
				nn.z * e_light_ambientcube[(norm.z<0.0)?5:4];
	#else
		//FTESurf Patch 304: half-lambert, because e_light_ambient is now the level
		//on the UNLIT side rather than the lit one (mod_vbsp.c, the split fold).
		//A plain lambert clamps flat at that base across the whole shadow
		//hemisphere while the true irradiance there keeps falling, so the two
		//choices are not interchangeable -- the fold and the ramp are one change
		//and are driven by one cvar.  Source uses half-lambert on models for the
		//same reason.  An undefined hl2_lt_fold evaluates to 0 here, which is the
		//legacy pair, so a missing define degrades to today rather than to a mix.
		#if defined(HALFLAMBERT) || hl2_lt_fold
			vec3 dirv = max(0.0,halflambert(n,e_light_dir)) * e_light_mul;
			#if defined(LIVESUN) && !defined(HALFLAMBERT)
			//FTESurf Patch 1917: folded without the sun (e_noshadowrecv -1), the directional term is the map's lamps, which
			//Source lights a model with by lambert -- a half-lambert lit the sides of bhop_canals' barrels at half strength
			if (e_noshadowrecv < -0.5)
				dirv = max(0.0, dot(n, e_light_dir)) * e_light_mul;
			#endif
		#else
			vec3 dirv = max(0.0,dot(n,e_light_dir)) * e_light_mul;
		#endif
		light.rgb += dirv;
		#ifdef LIVESUN
		{
			vec3 tosun = -cvar_r_shadows_sundir;
			vec3 tm = vec3(dot(m_model[0].xyz, tosun), dot(m_model[1].xyz, tosun), dot(m_model[2].xyz, tosun));	//into model space
			lsun_t = vec3(dot(tm, s), dot(tm, t), dot(tm, n));
			lsun_v = dirv;
		}
		#endif
		#ifdef BUMPSUN
			sun_v = dirv;
			sun_t = vec3(dot(e_light_dir, s), dot(e_light_dir, t), dot(e_light_dir, n));
			sun_rgb = e_light_mul;
		#endif
	#endif

	//FTESurf Patch 259.  v_colour carries VRAD's OWN per-vertex answer for this
	//exact prop instance, read out of the map's sp_N.vhv and normalised so its
	//brightest vertex is exactly 1.0 -- the gain that normalisation removed was
	//folded back into e_light_ambient, so this multiply restores the absolute
	//value rather than darkening the model.
	//
	//Greyscale on purpose (see VBSP_LoadPropBakedLight): light.rgb already
	//carries the prop's colour from the same bake's mean, so a per-channel
	//multiplier here would tint it twice.  This carries only where the light
	//falls -- which is the whole difference between a hedge and a green blob.
	//
	//Multiplied over the WHOLE of light, ambient and directional alike, the same
	//way defaultskin.glsl:115 does it.  In Patch 259's mode the directional half
	//is zero anyway: VRAD already integrated N.L into these numbers, so applying
	//ours on top would shade the prop twice.
	//
	//And the comment is // rather than /* */ deliberately: generatebuiltinsl
	//emits a line beginning /* raw and then QUOTES the lines after it, so a
	//multi-line block comment produces an unterminated C comment in
	//mat_vmt_progs.h and the plugin will not compile.  Every other comment in
	//these files is either // or a /* */ that opens and closes on one line.
	#ifdef SRCLIGHT
		if (e_srclight[0].w > 0.5)
		{	//FTESurf Patch 1919
			vec3 sw = (m_model * vec4(w, 1.0)).xyz;
		#ifdef BUMP
			lampplace = sw;
			lampreach = vec4(LAMP_REACH(0, sw), LAMP_REACH(1, sw), LAMP_REACH(2, sw), LAMP_REACH(3, sw));
		#else
			vec3 sn = normalize((m_model * vec4(n, 0.0)).xyz);
			lamplight = LAMP_AMBIENT(sn) + LAMP_LIGHT(0, sw, sn) + LAMP_LIGHT(1, sw, sn) + LAMP_LIGHT(2, sw, sn) + LAMP_LIGHT(3, sw, sn);
		#endif
		}
	#endif

	#ifdef VC
		#ifdef INSTANCED
		{	//the attribute's own fetch: index value plus where this prop's surface starts
			vec4 vhv = texelFetch(s_instvc, int(instfetch(7).w) + gl_VertexID);
			light.rgb *= vhv.rgb;
			light.a = vhv.a;	//FTESurf Patch 1780
		}
		#else
			light.rgb *= v_colour.rgb;
			light.a = v_colour.a;	//FTESurf Patch 1780
		#endif
	#else
		light.a = 0.0;
	#endif

/* CUBEMAPS ONLY */
//FTESurf Patch 268 C: invsurface for #BUMPCUBE as well; see its varying.
#if defined(REFLECTCUBEMASK) || defined(BUMPCUBE) || (defined(SRCLIGHT) && defined(BUMP))
		invsurface = mat3(s, t, n);
#endif
#ifdef REFLECTCUBEMASK

		vec3 eyeminusvertex = e_eyepos - w.xyz;
		eyevector.x = dot(eyeminusvertex, s.xyz);
		eyevector.y = dot(eyeminusvertex, t.xyz);
		eyevector.z = dot(eyeminusvertex, n.xyz);
#endif
		
		#ifdef FAKESHADOWS
		#ifdef INSTANCED
		vtexprojcoord = l_cubeworld * vec4((m_model * vec4(w.xyz, 0.0)).xyz + inst_origin, 1.0);	//FTESurf Patch 1732
		#ifdef FAKESHADOWS_CASCADE
		shwpos = (m_model * vec4(w.xyz, 0.0)).xyz + inst_origin;
		#endif
		#else
		vtexprojcoord = (l_cubematrix*vec4(w.xyz, 1.0));
		#ifdef FAKESHADOWS_CASCADE
		shwpos = (m_model*vec4(w.xyz, 1.0)).xyz;
		#endif
		#endif
		#endif
	}
#endif


#ifdef FRAGMENT_SHADER
	#include "sys/fog.h"
	#include "sys/pcf.h"

	vec3 env_saturation(vec3 rgb, float adjustment) {
	    vec3 intensity = vec3(dot(rgb, vec3(0.2126,0.7152,0.0722)));
	    return mix(intensity, rgb, adjustment);
	}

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
	#if defined(INSTANCED) && defined(BUMPCUBE) && defined(BUMP)
		instcube();
	#endif
	#ifdef MISSPAT
		vec3 mp_w = cross(dFdx(mp_pos), dFdy(mp_pos));
		mp_w = pow(abs(normalize(dot(mp_w, mp_w) > 1e-20 ? mp_w : norm)), vec3(4.0));
		mp_w /= dot(mp_w, vec3(1.0));
		vec4 diffuse_f = mp_w.x*texture2D(s_diffuse, mp_pos.zy) + mp_w.y*texture2D(s_diffuse, mp_pos.xz) + mp_w.z*texture2D(s_diffuse, mp_pos.xy);
	#else
		vec4 diffuse_f = texture2D(s_diffuse, tex_c);
	#endif
		diffuse_f.rgb *= vec3(COLOR);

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

/* Normal/Bumpmap Shenanigans */
#ifdef BUMP
		/* Source's normalmaps are in the DX format where the green channel is flipped */
		vec3 normal_f = texture2D(s_normalmap, tex_c).rgb;
	//FTESurf Patch 268 C: #BUMPGREENFIX drops this flip.  Source never flips G -- its bump
	//shaders take normalTexel*2-1 as it is and carry handedness on the binormal sign,
	//cross(N,T)*T.w -- and mod_hl2.c builds FTE's tangent basis from the same VVD tangent in
	//the same way, so on a model this flip mirrors the relief along V relative to Source.
	#ifndef BUMPGREENFIX
		normal_f.g = 1.0 - normal_f.g;
	#endif
		normal_f = normalize(normal_f.rgb - 0.5);
#else
		vec3 normal_f = vec3(0.0,0.0,1.0);
#endif

		//FTESurf Patch 268 B: the reflection contribution now lives in `spec`.
		//Declared OUT HERE, not inside the block below, so that the ENVSRCPOST add
		//site under the lighting multiply still compiles when REFLECTCUBEMASK is
		//off -- there it stays vec3(0.0) and the add is a no-op.
		vec3 spec = vec3(0.0);

/* CUBEMAPS ONLY */
#ifdef REFLECTCUBEMASK

	//FTESurf Patch 268 B: which picture masks the reflection, under #ENVSRCMASK.
	//  no mask key at all        -> no mask, full strength
	//  $basealphaenvmapmask      -> one minus the base alpha; this is the only inverted one
	//  $normalmapalphaenvmapmask -> the normal map's alpha as it is, and only when there is a normal map
	#ifdef ENVSRCMASK
		#if defined(ENVFROMMASK) && !defined(BUMP)
			//A dedicated reflectmask counts only on a material WITHOUT a normal map; with one, $envmapmask is
			//ignored and it falls through below.
			#define refl texture2D(s_reflectmask, tex_c).r
		#else
			#if defined(ENVFROMBASE) && !defined(BUMP)
				//Likewise $basealphaenvmapmask: ignored on a material with a normal map.
				#define refl 1.0 - diffuse_f.a
			#else
				#if defined(ENVFROMNORM) && defined(BUMP)
					#define refl texture2D(s_normalmap, tex_c).a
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
			#if defined(ENVFROMNORM)
				#define refl texture2D(s_normalmap, tex_c).a
			#else
				#define refl 1.0 - texture2D(s_normalmap, tex_c).a
			#endif
		#endif
	#endif

	//FTESurf Patch 268 B: end of the ENVSRCMASK wrapper.
	#endif

		float probeScale = ENVBUILT;	//FTESurf Patch 2320
		vec3 cube_sat = vec3(ENVSAT);
	#if r_glsl_rtenvsphere == 1
		vec3 r = reflect(normalize(-eyevector), normal_f.rgb);
		vec2 sphereCoord = 0.5 + r.xy * 0.5;
		vec3 cube_t = texture2D(s_rtenvsphere, sphereCoord).rgb * 0.5;
	#else
		vec3 cube_c = reflect(-eyevector, normal_f.rgb);
		cube_c = cube_c.x * invsurface[0] + cube_c.y * invsurface[1] + cube_c.z * invsurface[2];
		cube_c = (m_model * vec4(cube_c.xyz, 0.0)).xyz;
		vec3 cube_t = textureCube(s_reflectcube, cube_c).rgb;
		#ifdef FTE_MATERIAL_RAYS
		if ((refl) != 0.0 && any(notEqual(vec3(ENVTINT), vec3(0.0))))
			cube_t = materialEnvironment(rayOrigin, cube_c, cube_t, probeScale);
		#endif
	#endif
		vec3 cube_tint = vec3(ENVTINT) * probeScale;

	//FTESurf Patch 268 B, P3044: under #ENVSRCSPEC the reflection takes the material's settings in the order the
	//materials were made for: mask and tint, contrast, saturation (surf_cube_colour, sys/surf_surfaces.h).
	//Without it: saturation first, then the tint, and no contrast.  The rtenvsphere sample goes the same way.
	//`refl` is a macro that may expand to `1.0 - diffuse_f.a`, so it is always
	//spelled vec3(refl,refl,refl) here and never used as a bare factor.
	//FTESurf Patch 1811: in LINEAR light, as Source: cube * mask * tint, contrast, saturation, then the tonemap scale (the
	//exposure, r_autoexposure_sky^2.2) and the add onto the linear diffuse (after the lighting multiply under ENVSRCPOST; before it, the lighting carries the exposure), encoded after (this cube is sRGB-encoded).
	#ifdef ENVSRCSPEC
		spec = surf_cube_colour(pow(cube_t, vec3(2.2)) * vec3(refl,refl,refl), cube_tint, float(ENVCONTRAST), cube_sat.r);
	//FTESurf Patch 268 B: without #ENVSRCSPEC, today's term, verbatim.
	#else

		cube_t = env_saturation(pow(cube_t, vec3(2.2)), cube_sat.r) * cube_tint;
		spec = cube_t * vec3(refl,refl,refl);

	//FTESurf Patch 268 B: end of the ENVSRCSPEC wrapper.
	#endif

	//FTESurf Patch 268 B: without #ENVSRCPOST the reflection lands exactly where it
	//always has -- before the lighting multiply, so the prop's own light dims it.
	#ifndef ENVSRCPOST
		diffuse_f.rgb = pow(pow(max(diffuse_f.rgb, vec3(0.0)), vec3(2.2)) + spec, vec3(1.0/2.2));
	#endif
#endif

	//FTESurf Patch 268 C: per-pixel relief, as a ratio over the lighting the prop already has.
	//Source lights a bumped VertexLitGeneric per pixel, from the leaf's six-face ambient cube
	//and the BUMPED world-space normal.  FTE lights it per
	//vertex, and where the prop has VRAD's .vhv bake that vertex light carries the level and
	//the shadowing a cube cannot -- so keep it, and multiply in only what the bump changes,
	//    cube(n_bumped) / cube(n_vertex)
	//in LINEAR light (e_light_ambientcube is linear), taken to display space with the ~2.2
	//gamma the vertex light already went through.  A flat normal gives exactly 1.0, and so
	//does an empty cube (eps/eps) -- which r_cubelight 0 uploads and every entity without a
	//cube carries -- so off changes nothing to the bit.  Clamped, so a face the cube calls
	//black cannot divide the ratio into a blow-out.
		vec3 lightrgb = light.rgb;
		float lsunlive = 0.0, lshlit = 1.0;
	#ifdef SRCLIGHT
		bool srcon = e_srclight[0].w > 0.5;
		if (srcon)
		{	//FTESurf Patch 1919
		#ifdef BUMP
			#ifdef BUMPGREENFIX
			vec3 stn = normal_f;
			#else
			vec3 stn = vec3(normal_f.x, -normal_f.y, normal_f.z);	//as Source reads it (Patch 1763's sunn)
			#endif
			vec3 snw = normalize((m_model * vec4(stn.x * invsurface[0] + stn.y * invsurface[1] + stn.z * invsurface[2], 0.0)).xyz);
			lightrgb = ModelLight_Display(LAMP_AMBIENT(snw) +
				LAMP_COLOUR(0) * (lampreach.x * LAMP_FACING(0, lampplace, snw)) +
				LAMP_COLOUR(1) * (lampreach.y * LAMP_FACING(1, lampplace, snw)) +
				LAMP_COLOUR(2) * (lampreach.z * LAMP_FACING(2, lampplace, snw)) +
				LAMP_COLOUR(3) * (lampreach.w * LAMP_FACING(3, lampplace, snw)));
		#else
			lightrgb = ModelLight_Display(lamplight);
		#endif
		}
		bool srcsun = !srcon || e_srclight[1].w > 0.5;	//the live cascade sun adds on: the state left it out
	#else
		const bool srcon = false, srcsun = true;
	#endif
	#if defined(LIVESUN) && defined(FAKESHADOWS_CASCADE)
		if (cvar_r_shadows_sunlm.r + cvar_r_shadows_sunlm.g + cvar_r_shadows_sunlm.b > 0.0 && abs(l_fakeshadowinfo[0].x - 1.0) < 0.5 &&	//P2230
			l_fakeshadowinfo[0].z > 0.5 && e_noshadowrecv < 0.5 && srcsun)	//FTESurf Patch 1919
		{	//FTESurf Patch 1783
			lsunlive = 1.0;
			lshlit = clamp(2.0*CascadeShadowFilter(s_shadowmap, vtexprojcoord, shwpos) - 1.0, 0.0, 1.0);
			//the ambient part -- unless the light was folded without the sun (e_noshadowrecv -1, FTESurf Patch 1917): then the
			//directional term is the map's own lamps, and only the sun below is added
			if (e_noshadowrecv > -0.5 && !srcon)
				lightrgb = max(lightrgb - lsun_v, vec3(0.0));
		}
		else
	#endif
		{
	#ifdef BUMPSUN
			if (!srcon)
				lightrgb = max(lightrgb - sun_v, vec3(0.0));	//FTESurf Patch 1763: the ambient part; the directional comes per pixel below
	#endif
		}
	#if defined(BUMPCUBE) && defined(BUMP)
		if (!srcon)
		{
		#ifndef CUBEEPS
		#define CUBEEPS 0.0005
		#endif
		vec3 nb = normalize(normal_f.x * invsurface[0] + normal_f.y * invsurface[1] + normal_f.z * invsurface[2]);
		nb = normalize((m_model * vec4(nb, 0.0)).xyz);
		vec3 ng = normalize((m_model * vec4(normalize(norm), 0.0)).xyz);
		#define CUBE_AMBIENT(n) ModelLight_Ambient(e_light_ambientcube[0], e_light_ambientcube[1], e_light_ambientcube[2], e_light_ambientcube[3], e_light_ambientcube[4], e_light_ambientcube[5], n)
		vec3 cb = CUBE_AMBIENT(nb), cg = CUBE_AMBIENT(ng);
		lightrgb *= clamp(pow((cb + vec3(CUBEEPS)) / (cg + vec3(CUBEEPS)), vec3(1.0/2.2)), 0.0, 4.0);
		}
	#endif
	#ifdef LIVESUN
		if (lsunlive > 0.5)
		{	//FTESurf Patch 1783: the sun in linear light over the ambient part (lightrgb holds the exposure: e_lmscale)
		#ifdef BUMP
			#ifdef BUMPGREENFIX
			vec3 lsn = normal_f;
			#else
			vec3 lsn = vec3(normal_f.x, -normal_f.y, normal_f.z);
			#endif
		#else
			vec3 lsn = vec3(0.0, 0.0, 1.0);
		#endif
			float lndl = max(dot(lsn, lsun_t) * inversesqrt(max(dot(lsun_t, lsun_t), 1e-8)), 0.0);
			lightrgb = pow(pow(lightrgb, vec3(2.2)) + cvar_r_shadows_sunlm * pow(e_lmscale.rgb, vec3(2.2)) * (lndl * lshlit), vec3(1.0/2.2));
		}
		else
	#endif
		{
	#ifdef BUMPSUN
		if (!srcon)
		{	//FTESurf Patch 1763: the same ramp as the vertex stage, from the bumped normal (tangent space).  Its green as
			//Source reads it (Patch 268 C: the default flip above mirrors the relief along V); a zero light direction
			//gives the vertex stage's flat 0.5 back.
		#ifdef BUMPGREENFIX
			vec3 sunn = normal_f;
		#else
			vec3 sunn = vec3(normal_f.x, -normal_f.y, normal_f.z);
		#endif
			float ndl = dot(sunn, sun_t) * inversesqrt(max(dot(sun_t, sun_t), 1e-8));
		#if defined(HALFLAMBERT) || hl2_lt_fold
			lightrgb += max(0.0, ndl*0.5 + 0.5) * sun_rgb;
		#else
			lightrgb += max(0.0, ndl) * sun_rgb;
		#endif
		}
	#endif
		}
		float shsun = 1.0;	//FTESurf Patch 1780: how much of the baked sun share lands (the cascade's lit fraction)
	#ifdef FAKESHADOWS
		if (e_noshadowrecv < 0.5 && lsunlive < 0.5)
		{	//FTESurf Patch 1732: as lightmapped.glsl -- a baked prop on a cascade map loses only the sun
			#ifdef FAKESHADOWS_CASCADE
			float shlit = 2.0*CascadeShadowFilter(s_shadowmap, vtexprojcoord, shwpos) - 1.0;	//FTESurf Patch 1762
			#else
			float shlit = 2.0*ShadowmapFilter(s_shadowmap, vtexprojcoord) - 1.0;
			#endif
			shsun = clamp(shlit, 0.0, 1.0);
			vec3 shfloor = cvar_r_shadows_sunfloor * e_lmscale.rgb;
		#ifdef VC
			//FTESurf Patch 1780: Strata's bake holds no sun (it is in light.a, gated by shsun below): no floor for it
			if (cvar_r_shadows_vhvsun.r + cvar_r_shadows_vhvsun.g + cvar_r_shadows_vhvsun.b > 0.0)
			{
			}
			else
		#endif
			if (shfloor.r + shfloor.g + shfloor.b > 0.0)
			{	//FTESurf Patch 1774: as lightmapped.glsl -- down to the floor's level, hue kept part-way
				float shll = dot(lightrgb, vec3(0.2126, 0.7152, 0.0722)), shlf = dot(shfloor, vec3(0.2126, 0.7152, 0.0722));
				vec3 shdark = lightrgb;
				if (shll > shlf)
				{
					float shr = shlf / shll;
					shdark = mix(lightrgb * shr, shfloor, (1.0 - shr) * 0.5);
				}
				lightrgb = mix(shdark, lightrgb, shlit);
			}
			else
				lightrgb *= mix(cvar_r_shadows_color, vec3(1.0), shlit);
		}
	#endif
	#ifdef VC
		if (light.a > 0.0)
		{	//FTESurf Patch 1780: Strata's baked direct sun, added in linear light where the cascades let it land
			vec3 vsun = cvar_r_shadows_vhvsun * (light.a * shsun);
			if (vsun.r + vsun.g + vsun.b > 0.0)
				lightrgb = pow(pow(max(lightrgb, vec3(0.0)), vec3(2.2)) + vsun * pow(e_lmscale.rgb, vec3(2.2)), vec3(1.0/2.2));
		}
	#endif
		diffuse_f.rgb *= lightrgb * e_colourident.rgb;

	//FTESurf Patch 268 B: the reflection comes AFTER the lighting and the shadows, so neither dims it.  No
	//e_colourident on it: the entity's colormod modulates the albedo, not the
	//reflection.  With REFLECTCUBEMASK off `spec` is vec3(0.0) and this is a no-op.
	#if defined(ENVSRCPOST) && defined(REFLECTCUBEMASK)	//(the linear round trip only where there is a reflection)
		diffuse_f.rgb = pow(pow(max(diffuse_f.rgb, vec3(0.0)), vec3(2.2)) + spec * pow(cvar_r_autoexposure_sky, 2.2), vec3(1.0/2.2));
	#endif

	#if defined(FULLBRIGHT) && defined(SELFMIX)
		diffuse_f.rgb = self_glow(diffuse_f.rgb, tex_c, 1.0);
	#elif defined(FULLBRIGHT)
		diffuse_f.rgb += texture2D(s_fullbright, tex_c).rgb * texture2D(s_fullbright, tex_c).a;
	#endif


		//FTESurf Patch 1218: and the entity's, as unlit.glsl: a static prop's distance fade (VBSP_DrawStaticProps
		//sets shaderRGBAf[3]) drew solid until culled -- surf_remeanian's end box popped to black.
		diffuse_f.a *= float(ALPHA) * e_colourident.a;

	//FTESurf Patch 255: was #if 1, so the fog branch was dead and EVERY Source
	//prop drew unfogged. NOFOG was declared above and never used; animated,
	//lightmapped and transition all spell this test the same way. See P255.
	vec4 outcol = diffuse_f;
	#ifndef NOFOG
		//FTESurf Patch 299: fog the COLOUR, and leave the alpha to the blender.
		//
		//fog4() is `vec4(fog3(rgb), 1.0) * regularcolour.a` (gl_vidcommon.c:1887)
		//-- it multiplies the fogged colour by the surface's own alpha.  That is
		//the correct arithmetic for a PREMULTIPLIED blend and the wrong one for
		//every material this plugin emits.
		//
		//Source does not treat base-texture alpha as opacity unless the material
		//says so.  On an opaque VertexLitGeneric it is a MASK -- $basealphaenvmapmask,
		//$selfillummask, $basemapalphaphongmask -- and the surface is fully solid.
		//With no fog nothing shows, because an opaque blend discards the alpha
		//entirely; the moment fog is on, that mask multiplies every pixel.
		//
		//Measured on surf_tensor2's 3D skybox at Lex's own save011 window vantage,
		//mean base-texture alpha of the eight building materials in frame:
		//   hill_cluster 0.030   gov_upscale 0.028   antenna 0.094
		//   long_building001a 0.920 (min 0.035)   buildingsheet_03a 0.963 (min 0.000)
		//   project_building02 0.984   project_building03 0.969   industrial 0.960
		//A clean bimodal split, and it matches the screen object for object: the
		//0.03 props drew at 3% of the fog colour -- a black cutout against a sky
		//that was itself correctly fogged, which is the reported "bright black"
		//buildings -- and the low-alpha WINDOW PANES inside the 0.92-0.96 textures
		//are the "black windows" half of the same report.  Under a white fog forced
		//to end at 1 unit, where saturation is 255, those props measured
		//137.7 147.4 163.3 with std 38.5; that std IS the alpha mask showing through.
		//
		//There is no premultiplied path here to protect.  mat_vmt.c:3719 and :3885
		//emit `src_alpha one_minus_src_alpha`, so GL already applies the alpha and
		//fog4() was applying it a SECOND time -- translucent Source surfaces have
		//been doubly darkened by their own alpha on every fogged map as well.
		//$alphatest is a discard, so its kept fragments were darkened by whatever
		//alpha survived the mask rather than drawn at full strength.  Additive keeps
		//fog4additive and water keeps fog4blend; neither ever multiplied, and
		//neither is touched.
		//
		//hl2_fog_alphamul 1 restores fog4() exactly, bit-for-bit.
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
	// Keep fully fogged translucent props neutral against a fogged backdrop.
	outcol.rgb = fog3(outcol.rgb);
#endif
#ifdef LAMPS
	vec2 lhead = LAMP_HEAD;
	float lcount = lhead.x, flisted = lhead.y;	//FTESurf Patch 2763: the specular-only ones this prop lists; -1: the table's first e_lampfill.y
	if (lcount > 0.5 || (flisted < 0.0 ? e_lampfill.y : flisted) > 0.5)
	{	//added after the fog, as the additive light pass is (fog3additive)
		vec3 lbase = texture2D(s_diffuse, tex_c).rgb;	//rtlight's bases: no $color2, no colour mod
		float ln2 = dot(lamp_n, lamp_n);
		vec3 ln = ln2 > 0.0 ? lamp_n * inversesqrt(ln2) : vec3(0.0);	//never a NaN: it would turn the whole pixel black
		vec3 leye = normalize((m_model * vec4(e_eyepos, 0.0)).xyz + LAMP_ORIGIN - lamp_w);
		vec3 lsum = vec3(0.0);
	#ifdef SPECULAR
		vec4 lspecs = texture2D(s_specular, tex_c);	//specrgb and gloss as rtlight.glsl's blinn-phong has them
	#endif
		for (int i = 0; i < LAMP_PER; ++i)
		{
			if (float(i) >= lcount)
				break;
			int li = int(LAMP_IDX(i / 4)[i - (i / 4) * 4]);
			vec4 lp = texelFetch(s_lamptable, li * 3);
			vec3 delta = lp.xyz - lamp_w;
			float ld2 = dot(delta, delta);
			float amt = lp.w > 0.0 ? max(1.0 - ld2 / lp.w, 0.0) : 0.0;
			if (amt > 0.0)
			{
				vec4 lc = texelFetch(s_lamptable, li * 3 + 1);
				vec4 la = texelFetch(s_lamptable, li * 3 + 2);
				if (la.x > 0.0)
				{	//FTESurf Patch 2189: Source's falloff, as rtlight.glsl's l_sourceattn (gl_backend.c GLBE_LampFalloff)
					float ld = sqrt(ld2);
					amt = clamp(4.0 - ld * la.w, 0.0, 1.0) / max(la.x + ld * (la.y + ld * la.z), 1e-6);
				}
				vec3 nl = normalize(delta);
				vec3 lit = vec3(0.0);
				if (lc.w >= 1.0)
					lit = lbase * max(dot(ln, nl), 0.0);
				if (lc.w < 1.0)
				{	//FTESurf Patch 2171: a specular-only light (w = -strength, -0 at 0), as rtlight.glsl draws it
					float lnl = dot(ln, nl);
					if (lnl > 0.0)
					{
						vec3 lh = leye + nl;
						float lh2 = dot(lh, lh);
						float lq = 1.0 - (lh2 > 0.0 ? max(dot(leye, lh), 0.0) * inversesqrt(lh2) : 0.0);
						float lnv = max(dot(ln, leye), 1e-4);
						lit = vec3(max(-lc.w, 0.0) * (0.04 + 0.96 * lq * lq * lq * lq * lq) * lnl * 0.5 / (lnl + lnv));
					}
				}
			#ifdef SPECULAR
				else
				{
					float scale = lc.w - 1.0;
					vec3 lh = leye + nl;
					float lhd = dot(lh, ln);
					float spec = (lhd > 0.0 && lspecs.a > 0.0) ? pow(lhd * inversesqrt(dot(lh, lh)), FTE_SPECULAR_EXPONENT * lspecs.a) * float(SPECMUL) : 0.0;
					lit += scale * spec * lspecs.rgb;
				}
			#endif
				lsum += amt * lc.rgb * lit;
			}
		}
		//FTESurf Patch 2171: Strata's specular-only lights, every one (gl_backend.c GLBE_PrepareLamps): four texels each,
		//origin and r^2, colour and the spot's 1/tan^2(half cone) (0 a point light), the spot's axis, Source falloff (2189).  Strata gives a material
		//with no specular map a rough dielectric response: GGX at roughness 1 (pi*D = 1, V = 0.5/(N.L+N.V)) with F0 0.04.
		float lnv = max(dot(ln, leye), 1e-4);
		float fcount = flisted < 0.0 ? e_lampfill.y : flisted;
		if (flisted < 0.0 && fcount > e_lampfill.z && (any(lessThan(lamp_w, e_lampfillbox[0].xyz)) || any(greaterThan(lamp_w, e_lampfillbox[1].xyz))))
			fcount = e_lampfill.z;	//FTESurf Patch 2180: out of reach of the lights past the world's
		for (int i = 0; i < 256; ++i)
		{
			if (float(i) >= fcount)
				break;
			int fi = int(e_lampfill.x) + (flisted < 0.0 ? i : int(FILL_IDX(i / 4)[i - (i / 4) * 4])) * 4;
			vec4 fp = texelFetch(s_lamptable, fi);
			vec3 fd = fp.xyz - lamp_w;
			float fd2 = dot(fd, fd);
			float famt = max(1.0 - fd2 / fp.w, 0.0);
			if (famt > 0.0 && fd2 > 0.0)
			{
				vec4 fc = texelFetch(s_lamptable, fi + 1);
				vec4 fa = texelFetch(s_lamptable, fi + 3);
				if (fa.x > 0.0)
				{	//FTESurf Patch 2189
					float fdd = sqrt(fd2);
					famt = clamp(4.0 - fdd * fa.w, 0.0, 1.0) / max(fa.x + fdd * (fa.y + fdd * fa.z), 1e-6);
				}
				vec3 fl = fd * inversesqrt(fd2);
				float fnl = dot(ln, fl);
				if (fc.w > 0.0)
				{	//rtlight's #SPOT: 1 - tan^2 of the angle off the axis, over tan^2 of the half cone
					float c = -dot(fl, texelFetch(s_lamptable, fi + 2).xyz);
					famt = c > 0.0 ? famt * max(1.0 - (1.0 - c * c) / (c * c) * fc.w, 0.0) : 0.0;
				}
				if (fnl > 0.0 && famt > 0.0)
				{
					vec3 fh = fl + leye;
					float fh2 = dot(fh, fh);
					float fq = 1.0 - (fh2 > 0.0 ? max(dot(leye, fh), 0.0) * inversesqrt(fh2) : 0.0);
					lsum += fc.rgb * (famt * (0.04 + 0.96 * fq * fq * fq * fq * fq) * fnl * 0.5 / (fnl + lnv));
				}
			}
		}
		outcol.rgb += fog3additive(lsum);
	}
#endif
	gl_FragColor = outcol;
	}
#endif
