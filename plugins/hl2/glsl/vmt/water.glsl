!!cvardf r_glsl_turbscale_reflect=1	//simpler scaler
!!cvardf r_glsl_turbscale_refract=1	//simpler scaler
//FTESurf Patch 1019: refraction offset falls off past this many units; 0 = constant (own line: a trailing comment lands in the default)
!!cvarf hl2_waterrefractfalloff=512
//FTESurf Patch 1729: the map's water_lod_control pair (#CHEAPLODMAP; the engine's cvars, 0/0 without one)
!!cvarf r_cheapwaterstart=0
!!cvarf r_cheapwaterend=0
!!cvarf hl2_waterdebug=0	//P867: 1 capture untinted 2 after fog and tint 3 reflection 4 fresnel 5 fog factor 6/7 normal 8/9 the bound maps
!!permu REFLECTCUBEMASK
!!samps diffuse normalmap
!!samps	refract=0	//always present
!!samps reflect=1
!!samps =DEPTH refractdepth=2
!!samps =REFLECTCUBEMASK reflectcube
!!samps =ANIMBUMP bumpanim:2DArray=3
!!samps =PARALLAX reflectdepth=4
!!samps =FLOW upper lower
!!permu FOG

#include "sys/defs.h"

//modifier: REFLECT		(s_t2 is a reflection instead of diffusemap)
//modifier: STRENGTH_REFL	(distortion strength - 0.1 = fairly gentle, 0.2 = big waves)
//modifier: STRENGTH_REFL	(distortion strength - 0.1 = fairly gentle, 0.2 = big waves)
//modifier: FRESNEL_EXP	(5=water)
//modifier: TXSCALE1		(normal UV tiling, not animation speed)
//modifier: MULTITEXTURE	(two more ripple layers, long and middle waves)
//modifier: SCROLL1/SCROLL2	(signed UV units per second)
//modifier: RIPPLEMAP		(s_t3 contains a ripplemap
//modifier: TINT_REFR		(some colour value)
//modifier: TINT_REFL		(some colour value)
//modifier: ALPHA		(mix in the normal water texture over the top)
//modifier: USEMODS		(use single-texture scrolling via tcmods - note, also forces the engine to actually use tcmod etc)

//a few notes on DP compat:
//'dpwater' makes numerous assumptions about DP internals
//by default there is a single pass that uses the pass's normal tcmods
//the fresnel has a user-supplied min+max rather than an exponent
//both parts are tinted individually
//if alpha is enabled, the regular water texture is blended over the top, again using the same crappy tcmods...

//legacy crap
#ifndef FRESNEL
#define FRESNEL 5.0
#endif
#ifndef TINT
#define TINT 0.7,0.8,0.7
#endif
#ifndef STRENGTH
#define STRENGTH 0.25
#endif
#ifndef TXSCALE
#define TXSCALE 1
#endif

//current values (referring to legacy defaults where needed)
#ifndef FRESNEL_EXP
#define FRESNEL_EXP 5.0
#endif
#ifndef FRESNEL_MIN
#define FRESNEL_MIN 0.0
#endif
#ifndef FRESNEL_RANGE
#define FRESNEL_RANGE 1.0
#endif
#ifndef STRENGTH_REFL
#define STRENGTH_REFL STRENGTH
#endif
#ifndef STRENGTH_REFR
#define STRENGTH_REFR STRENGTH
#endif
#ifndef TXSCALE1
#define TXSCALE1 TXSCALE
#endif
#ifndef SCROLL1
#define SCROLL1 0.0,0.0
#endif
#ifndef SCROLL2
#define SCROLL2 0.0,0.0
#endif
#ifndef TINT_REFR
#define TINT_REFR TINT
#endif
#ifndef TINT_REFL
#define TINT_REFL 1.0,1.0,1.0
#endif
#ifndef FOGTINT
#define FOGTINT 0.2,0.3,0.2
#endif
#ifndef FOGSTART
#define FOGSTART 0.0
#endif
#ifndef FOGRANGE
#define FOGRANGE 1024.0
#endif
#ifndef BUMPSCROLL
#define BUMPSCROLL 0.0,0.0
#endif
// Patch 990: $flowmap water (s_upper flow, s_lower noise): two ripple layers half a life apart that take turns, each
// carried along the flow (surf_stream_places, P3044, sys/surf_water.h; the method is Alex Vlachos's, SIGGRAPH 2010).
// FLOWPARMS = worlduvscale, normaluvscale, uvscrolldistance, bumpstrength; FLOWTIME = timescale,
// interval seconds, noise scale. Normal and noise follow world XY; the flowmap the face's UVs.

// FTESurf Patch 867: Source's AnimatedTexture on $normalmap ($bumpframe at #ANIMBUMP
// frames a second, whole frames) samples every layer from one frame.
// Only in vmt/wateranim (this file under !!ver 130, built by the Makefile), so every
// other permutation keeps its version. A frame array that did not load (0 layers)
// falls back to the shader's own normal map.
#ifdef ANIMBUMP
#define BUMPSAMPLE(uv) (bumplayers > 0 ? texture2D(s_bumpanim, vec3(uv, bumplayer)) : texture2D(s_normalmap, uv))
#else
#define BUMPSAMPLE(uv) texture2D(s_normalmap, uv)
#endif

varying vec2 tc;
varying vec4 tf;
varying vec3 norm;
varying vec3 eye;
varying mat3 tangenttoworld;
#ifdef FLOW
varying vec2 wxy;
#endif
#ifdef SCREEN
varying vec3 wpos;	//FTESurf Patch 1020: the reflection march starts here
#endif

#ifdef VERTEX_SHADER
void main (void)
{
	tc = v_texcoord.st;
	tf = ftetransform();
#ifdef FLOW
	wxy = (m_model * vec4(v_position.xyz, 1.0)).xy;
#endif
#ifdef SCREEN
	wpos = (m_model * vec4(v_position.xyz, 1.0)).xyz;
#endif
	norm = normalize((m_model * vec4(v_normal, 0.0)).xyz);
	eye = (m_model * vec4(e_eyepos - v_position.xyz, 0.0)).xyz;
	// VBSP negates the texture V axis when building its T attribute.
	// Undo that convention for Source tangent-space RGB normals.
	tangenttoworld = mat3(
		normalize((m_model * vec4(v_svector, 0.0)).xyz),
		normalize((m_model * vec4(-v_tvector, 0.0)).xyz),
		norm);
	gl_Position = tf;
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
//surf text begin: surf_water_murk surf_water_shore surf_water_mirror surf_ripple_places surf_stream_places surf_water_bend
#ifndef GOT_SURF_SHORE_PART
#define GOT_SURF_SHORE_PART
// Water: the view bends fully once the ray is this part of murky long.
const float SURF_SHORE_PART = 0.1;
#endif
#ifndef GOT_SURF_WATER_F0
#define GOT_SURF_WATER_F0
// Water: share of light mirrored when looking straight down,
// ((1.33 - 1) / (1.33 + 1)) squared.
const float SURF_WATER_F0 = 0.02006;
#endif
#ifndef GOT_SURF_HUGE
#define GOT_SURF_HUGE
const float SURF_HUGE = 1.0e9;   // longest distance
#endif
#ifndef GOT_SURF_TINY
#define GOT_SURF_TINY
const float SURF_TINY = 1.0e-6;  // smallest divisor
#endif
#ifndef GOT_surf_ramp
#define GOT_surf_ramp
// 0 up to from, 1 beyond to, a straight line in between. Needs from < to.
float surf_ramp(float x, float from, float to)
{
    vec3 v = clamp(vec3(x, from, to), -SURF_HUGE, SURF_HUGE);
    return clamp((v.x - v.y) / max(v.z - v.y, SURF_TINY), 0.0, 1.0);
}
#endif
#ifndef GOT_surf_water_murk
#define GOT_surf_water_murk
float surf_water_murk(float way, float murky)
{
    if (murky <= 0.0)
        return 0.0;

    // Part of the view that is still clear, squared: 3/4 covered half way,
    // and level where it reaches 1.
    float clear = 1.0 - surf_ramp(way, 0.0, murky);
    return 1.0 - clear * clear;
}
#endif
#ifndef GOT_surf_water_shore
#define GOT_surf_water_shore
float surf_water_shore(float way, float murky)
{
    if (murky <= 0.0)
        return 1.0;

    // Soft start and soft end.
    float t = surf_ramp(way, 0.0, murky * SURF_SHORE_PART);
    return t * t * (3.0 - 2.0 * t);
}
#endif
#ifndef GOT_surf_water_mirror
#define GOT_surf_water_mirror
float surf_water_mirror(vec3 to_surface, vec3 n)
{
    // abs: the normal may point to either side.
    float x = 1.0 - min(abs(dot(to_surface, n)), 1.0);
    float x2 = x * x;
    return SURF_WATER_F0 + (1.0 - SURF_WATER_F0) * x2 * x2 * x;
}
#endif
#ifndef GOT_surfw_broad_turn
#define GOT_surfw_broad_turn
// Extra ripple layers: turn and size in one pair (size * cos, size * sin).
// Broad waves are 3.2 times as long as those at uv, turned by -28 degrees.
const vec2 surfw_broad_turn = vec2(0.2739, -0.1433);
#endif
#ifndef GOT_surfw_middle_turn
#define GOT_surfw_middle_turn
// Middle waves are 1.7 times as long, turned by 36 degrees.
const vec2 surfw_middle_turn = vec2(0.4706, 0.3397);
#endif
#ifndef GOT_surfw_lives
#define GOT_surfw_lives
// Stream: the parts of the picture shown repeat after this many lives.
// Keep it a power of two, so that the wrap is exact.
const float surfw_lives = 64.0;
#endif
#ifndef GOT_surfw_part_step
#define GOT_surfw_part_step
// Stream: way from the part shown by one copy to that of the next copy.
const vec2 surfw_part_step = vec2(0.7549, 0.5698);
#endif
#ifndef GOT_surfw_least_way
#define GOT_surfw_least_way
// Water: smallest way that is used as a divisor, in map units.
const float surfw_least_way = 0.001;
#endif
#ifndef GOT_surfw_turn
#define GOT_surfw_turn
// Turns and sizes p in one go.
vec2 surfw_turn(vec2 p, vec2 t)
{
    return vec2(t.x * p.x - t.y * p.y, t.y * p.x + t.x * p.y);
}
#endif
#ifndef GOT_surf_ripple_places
#define GOT_surf_ripple_places
void surf_ripple_places(vec2 uv, vec2 move1, vec2 move2, out vec2 broad, out vec2 middle)
{
    // The grids of the three layers lie about 30 degrees apart, and the
    // sizes are chosen so that they do not meet again nearby.
    // The movement comes after the turn: a move by 1 is a whole picture.
    // A layer that has moved forward is read further back, hence the minus.
    broad = surfw_turn(uv, surfw_broad_turn) - move1;
    middle = surfw_turn(uv, surfw_middle_turn) - move2;
}
#endif
#ifndef GOT_surfw_new_part
#define GOT_surfw_new_part
// Start place in the picture for the copy with this number.
vec2 surfw_new_part(float number)
{
    return fract(mod(number, 2.0 * surfw_lives) * surfw_part_step);
}
#endif
#ifndef GOT_surf_stream_places
#define GOT_surf_stream_places
void surf_stream_places(vec2 uv, vec2 push, float beat, out vec2 a, out vec2 b, out float share)
{
    float life = floor(beat);
    float age_a = beat - life;

    // Copy b starts again when copy a is in the middle of its life.
    float later = step(0.5, age_a);
    float age_b = age_a + 0.5 - later;

    // Copies are numbered in the order of their start: a even, b odd.
    float number = 2.0 * mod(life, surfw_lives);
    a = uv + push * age_a + surfw_new_part(number);
    b = uv + push * age_b + surfw_new_part(number + 2.0 * later - 1.0);

    // 1 when a starts again, 0 when b starts again, straight in between.
    share = abs(2.0 * age_a - 1.0);
}
#endif
#ifndef GOT_surf_water_bend
#define GOT_surf_water_bend
float surf_water_bend(float way, float murky)
{
    // Not set: full strength everywhere.
    if (murky <= 0.0)
        return 1.0;
    return clamp(way / max(murky, surfw_least_way), 0.0, 1.0);
}
#endif
//surf text end
uniform float cvar_hl2_waterdebug;
uniform float cvar_hl2_waterrefractfalloff;
#ifdef CHEAPLODMAP
uniform float cvar_r_cheapwaterstart;	//FTESurf Patch 1729
uniform float cvar_r_cheapwaterend;
#endif

#ifdef DEPTH
// The depth capture uses the same non-oblique projection as the surface.
// Use the matrix, not assumed near/far cvars (including infinite far planes).
float eyeDepth(float z)
{
	float ndc = z * 2.0 - 1.0;
	return abs(m_projection[3][2] / max(ndc * m_projection[2][3] - m_projection[2][2], 0.000001));
}

float waterDepth(vec2 uv, float surfaceDepthAtUV)
{
	return max(0.0, eyeDepth(texture2D(s_refractdepth, uv).r) - surfaceDepthAtUV);
}

#ifdef FTE_MATERIAL_RAYS
// Depth is nearest-filtered. Testing one texel against a subpixel hit
// alternates between the capture and atlas in stripes on a sloping floor.
// Interpolate window depth (affine on a plane), rejecting silhouettes.
float hitConfidence(vec2 uv, float distanceZ)
{
	ivec2 size = textureSize(s_refractdepth, 0);
	vec2 px = uv * vec2(size) - 0.5;
	ivec2 p = ivec2(floor(px));
	if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p+1, size)))
		return 0.0;
	vec4 z = vec4(texelFetch(s_refractdepth, p, 0).r,
	              texelFetch(s_refractdepth, p+ivec2(1,0), 0).r,
	              texelFetch(s_refractdepth, p+ivec2(0,1), 0).r,
	              texelFetch(s_refractdepth, p+1, 0).r);
	float farZ = max(max(z.x,z.y),max(z.z,z.w));
	float nearZ = min(min(z.x,z.y),min(z.z,z.w));
	if (farZ >= 1.0 || eyeDepth(farZ) - eyeDepth(nearZ) > max(2.0, 0.06 * distanceZ))
		return 0.0;
	vec2 row = mix(z.xz, z.yw, fract(px.x));
	float err = abs(eyeDepth(mix(row.x, row.y, fract(px.y))) - distanceZ);
	return 1.0 - smoothstep(0.25, 1.0, err / max(0.5, 0.003 * distanceZ));
}
#endif
#endif

void main (void)
{
	vec2 stc;	//screen tex coords
	vec2 ntc;	//normalmap/diffuse tex coords
	vec3 n, refr, refl;
	float fres;
	float depth = 0.0;
	stc = (1.0 + (tf.xy / tf.w)) * 0.5;
#if defined(FTE_CAPTUREFIX) && !defined(SCREEN)
	// FTESurf Patch 1245: a reused capture (r_capturehalfrate) saw this point at m_capturefix * tf
	// (identity when fresh; a point behind that camera keeps this frame's). The ripple map is this frame's.
	vec2 rstc = stc;
	vec4 ctf = m_capturefix * tf;
	bool cseen = ctf.w > 0.5;	// P1475: that camera saw this point (else ctf falls back to this frame's)
	if (ctf.w > 0.5)
		stc = (1.0 + (ctf.xy / ctf.w)) * 0.5;
	else
		ctf = tf;
#else
	#define rstc stc
#endif
#if defined(FTE_CAPTUREFIX2) && !defined(SCREEN)
	// FTESurf Patch 1474: the reflection may be from another frame than the refraction (r_capturestagger)
	vec4 ltf = m_capturefixrefl * tf;
	vec2 lstc = ltf.w > 0.5 ? (1.0 + ltf.xy / ltf.w) * 0.5 : rstc;
#else
	#define lstc stc
#endif
#if defined(FTE_CAPTUREPARALLAX) && !defined(SCREEN)
	// FTESurf Patch 1475: a reused capture also moves by the eye's travel since it rendered (m_captureshift, in its
	// clip space), scaled by surface depth over its content's depth there: c = t + s * t.w / (d - s.w). One step;
	// content nearer than the surface (above-water geometry in the refraction's depth) is taken as at the surface.
	vec2 pstc = stc;	// before the shift: P877's depth gradient wants a smooth coordinate
#ifdef DEPTH
	if (cseen && any(notEqual(m_captureshift, vec4(0.0))))
	{
		float pden = max(eyeDepth(texture2D(s_refractdepth, stc).r) - m_captureshift.w, ctf.w);
		if (pden > 1.0)
		{
			vec4 pc = ctf + m_captureshift * (ctf.w / pden);
			stc = (1.0 + pc.xy / pc.w) * 0.5;
		}
	}
#endif
#ifdef PARALLAX
	if (ltf.w > 0.5 && any(notEqual(m_captureshiftrefl, vec4(0.0))))
	{
		float lz = texture2D(s_reflectdepth, lstc).r;	// 1: nothing drawn there, or sky -- far, no shift
		vec4 lc = m_capturedepthrefl * vec4(lstc * 2.0 - 1.0, lz * 2.0 - 1.0, 1.0);
		if (lz < 0.99999 && lc.w > 1e-6)	// w <= 0: decoded behind that camera (a turned sample off its edge)
		{
			float pden = max(-lc.z / lc.w - m_captureshiftrefl.w, ltf.w);
			if (pden > 1.0)
			{
				vec4 pc = ltf + m_captureshiftrefl * (ltf.w / pden);
				lstc = (1.0 + pc.xy / pc.w) * 0.5;
			}
		}
	}
#endif
#else
	#define pstc stc
#endif
#ifdef ANIMBUMP
	int bumplayers = textureSize(s_bumpanim, 0).z;
	float bumplayer = bumplayers > 0 ? floor(mod(e_time * float(ANIMBUMP), float(bumplayers))) : 0.0;
#endif

	vec2 btc = tc * float(TXSCALE1);
	// $bumptransform's TextureScroll moves the primary layer only.
	ntc = btc + e_time * vec2(BUMPSCROLL);
	// Decode RGB normally, without the old +4/256 Z/XY bias. A neutral normal must remain surface-normal.
#ifdef FLOW
	vec4 fl = vec4(FLOWPARMS);	// bare #FLOW gates the samplers: a 0 first value would not
	vec3 ft = vec3(FLOWTIME);
	vec2 flow = texture2D(s_upper, tc * fl.x).rg * 2.0 - 1.0;
	vec2 nuv = vec2(wxy.x, -wxy.y) / fl.y;
	float ti = (e_time * ft.x + texture2D(s_lower, vec2(wxy.x, -wxy.y) * ft.z).g) / (ft.y * 2.0);
	vec2 streama, streamb;
	float streamshare;
	surf_stream_places(nuv, fl.z * flow, ti, streama, streamb, streamshare);
	vec4 nsample = mix(BUMPSAMPLE(streama), BUMPSAMPLE(streamb), streamshare);
#else
	vec4 nsample = BUMPSAMPLE(ntc);
#endif
#ifdef MULTITEXTURE
	// Two more layers of the same ripples; the alpha averages with them.  The material's scroll moves the place that is read.
	vec2 broad, middle;
	surf_ripple_places(btc, -e_time * vec2(SCROLL1), -e_time * vec2(SCROLL2), broad, middle);
	nsample = (nsample + BUMPSAMPLE(broad) + BUMPSAMPLE(middle)) / 3.0;
#endif
	n = nsample.xyz * 2.0 - 1.0;
#ifdef FLOW
	n.xy *= fl.w;
#endif

#ifdef RIPPLEMAP
	n += texture2D(s_ripplemap, rstc).rgb*3.0;
#endif
	n = normalize(n);

	// Fresnel and cube lookup must use the SAME world-space normal/view.
	vec3 worldnormal = normalize(tangenttoworld * n);
	vec3 viewdir = normalize(eye);
	fres = pow(1.0-clamp(dot(worldnormal, viewdir), 0.0, 1.0), float(FRESNEL_EXP)) * float(FRESNEL_RANGE) + float(FRESNEL_MIN);

#ifdef DEPTH
	float surfaceDepth = eyeDepth(gl_FragCoord.z);
#if defined(FTE_CAPTUREFIX) && !defined(SCREEN)
	surfaceDepth *= ctf.w / tf.w;	// along the capture's forward, as s_refractdepth is (exactly 1 when fresh)
#ifdef FTE_CAPTUREPARALLAX
	if (cseen)
		surfaceDepth = max(surfaceDepth + m_captureshift.w, 1.0);	// P1475: and from where it rendered (0 fresh)
#endif
#endif
	// P877: 1/depth is affine across the plane in screen space, so this gives the surface's depth
	// on the refracted sample's own ray, where its fog belongs.
	float invs = 1.0 / surfaceDepth;
	vec2 dstc = vec2(dFdx(pstc.x), dFdy(pstc.y));
	vec2 invgrad = vec2(dFdx(invs), dFdy(invs)) * dstc / max(dstc * dstc, vec2(1e-12));
	depth = waterDepth(stc, surfaceDepth);
	// An underside drawn with this shader (Patch 233's stand-in for a missing $bottommaterial, or water
	// with none) sits on a downward plane, as 96,033 bottom faces and 7,346 such undersides do (census).
	bool topside = norm.z > -0.5;	// not a sign test: overhanging or pitched faces round both ways
#endif
	// The normal map's alpha weakens the bending, and so does shallow water seen from above, unless the
	// material has a $basetexture (surf_water_bend, P3044, sys/surf_water.h).
#if defined(DEPTH) && !defined(UNDERWATER) && !defined(BASETEX) && !defined(BLURREFRACT)
	float distortion = (topside ? surf_water_bend(depth, float(FOGRANGE)) : 1.0) * nsample.a;
#else
	float distortion = nsample.a;
#endif
#ifdef CHEAPLOD
	//FTESurf Patch 1729: far water is cheap, from the fog colour to the cubemap by the angle, laid over the
	//refraction from the start to the end distance; past the end it is all there is, and the capture may not exist
	//(GLBE_WaterLodCheap uses the same test). Here: after the depth block's derivatives, before the refraction colour is read
	//(the depth reads above are discarded past the end).
#ifdef CHEAPLODMAP
	float lods = cvar_r_cheapwaterstart, lode = max(cvar_r_cheapwaterend, cvar_r_cheapwaterstart);
#else
	float lods = float(LODSTART), lode = max(float(LODEND), float(LODSTART));
#endif
	float lodd = length(eye);
	float lodf = lode > 0.0 ? clamp((lodd - lods) / max(lode - lods, 0.001), 0.0, 1.0) : 0.0;
	vec3 cheap = vec3(FOGTINT);
#ifdef REFLECTCUBEMASK
#ifdef NOFRESNEL
	float cheapf = float(REFLECTBLEND);
#else
	float cheapf = surf_water_mirror(-viewdir, worldnormal);
#endif
	vec3 cheapRay = reflect(-viewdir, worldnormal);
	vec3 cheapEnv = textureCube(s_reflectcube, cheapRay).rgb;
#ifdef FTE_MATERIAL_RAYS
	if (lodf > 0.0)
		cheapEnv = materialReflection(v_eyepos - eye, cheapRay, cheapEnv);
#endif
	cheap = mix(cheap, cheapEnv * vec3(TINT_REFL), cheapf);
#endif
	if (lode > 0.0 && lodd >= lode)
	{
		gl_FragColor = vec4(fog3(cheap), 1.0);
		return;
	}
#endif


	//refraction image (and water fog, if possible)
	// FTESurf Patch 1019: the offset is constant on screen; past hl2_waterrefractfalloff units it is held to
	// a fixed size on the plane instead. At bhop_ceaseless save 25 (1900 units, $refractamount 1) the constant one
	// drew 16+ pixels of noise where Lex's Momentum shot is calm (fine-line energy 19.5 -> 14.1, Momentum 12.9).
	float rfall = cvar_hl2_waterrefractfalloff > 0.0 ? min(1.0, cvar_hl2_waterrefractfalloff / max(tf.w, 1.0)) : 1.0;
	vec2 refractUV = stc + n.st * float(STRENGTH_REFR) * float(r_glsl_turbscale_refract) * distortion * rfall;
#ifdef DEPTH
	// Reject foreground/above-water distortion instead of pulling pillars
	// across the shoreline: keep a sample only if it lies beyond the plane on its
	// own ray. invr <= 0 is a ray that never meets the plane (above the horizon).
	vec2 rc = clamp(refractUV, 0.0, 1.0);
	float invr = invs + dot(rc - stc, invgrad);
	if (any(lessThan(refractUV, vec2(0.0))) || any(greaterThan(refractUV, vec2(1.0))) ||
		invr <= 0.0 || eyeDepth(texture2D(s_refractdepth, rc).r) * invr <= 1.0)
	{
		refractUV = stc;
		rc = stc;
		invr = invs;
	}
	depth = waterDepth(rc, 1.0 / invr);
#endif
	refr = texture2D(s_refract, clamp(refractUV, 0.0, 1.0)).rgb;
#if defined(FTE_MATERIAL_RAYS) && defined(DEPTH)
	// From the actual interface (not last frame's projected capture UV).
	// Orient the smooth plane toward the eye and reject ripple normals that
	// would send a transmitted ray back out of the water or vice versa.
	vec3 surface = v_eyepos - eye;
	vec3 plane = faceforward(normalize(norm), -viewdir, norm);
	vec3 wave = faceforward(worldnormal, -viewdir, worldnormal);
	if (dot(plane, wave) <= 0.0)
		wave = plane;
#ifdef UNDERWATER
	bool entering = false;
#else
	bool entering = topside;
#endif
	float amount = clamp(float(STRENGTH_REFR) * float(r_glsl_turbscale_refract), 0.0, 1.0);
	vec3 refrNormal = normalize(mix(plane, wave, amount * distortion * rfall));
	vec3 transmitted = refract(-viewdir, refrNormal, mix(1.0, entering ? 0.75 : 1.333333, amount));
	bool totalReflection = dot(transmitted, transmitted) < 1e-8;
	if (!totalReflection && dot(transmitted, plane) < 0.0)
	{
		vec4 through = traceTransmission(surface, transmitted, entering);
		if (through.a > 0.0)
		{
			refr = through.rgb;
			depth = through.a;
			// The atlas cannot reproduce e.g. WorldVertexTransition, decals or
			// moving lights. Reuse the capture's shading only at the *traced*
			// point, and only if the capture actually sees that depth.
			vec4 hit = m_projection * (m_view * vec4(surface + transmitted * depth, 1.0));
#if defined(FTE_CAPTUREFIX) && !defined(SCREEN)
			hit = m_capturefix * hit;
#ifdef FTE_CAPTUREPARALLAX
			hit += m_captureshift;
#endif
#endif
			if (hit.w > 1.0 && all(lessThan(abs(hit.xy), vec2(hit.w))))
			{
				vec2 uv = hit.xy / hit.w * 0.5 + 0.5;
				float confidence = hitConfidence(uv, hit.w);
				refr = mix(refr, textureLod(s_refract, uv, 0.0).rgb, confidence);
			}
		}
	}
#endif
	vec3 dbg_refr = refr;
#if defined(DEPTH) && !defined(UNDERWATER)
	float fogw = topside ? surf_water_murk(depth, float(FOGRANGE)) : 1.0;	// P3044, sys/surf_surfaces.h
#else
	float fogw = 1.0;	// no depth below water, so the farthest value
#endif
	// Only the blurred refraction is tinted ($blurrefract defaults 0).
#ifdef BLURREFRACT
	refr *= vec3(TINT_REFR);
#endif
#if defined(DEPTH) && !defined(NO_WATERFOG) && !defined(UNDERWATER)
	// The water's own colour covers what lies below, more with every bit of depth.  In display values: on boreas
	// save 8 linear light was 39/255 off Momentum's shot, this 12 (P877).  With the eye under water the capture is
	// water-fogged already, so nothing is added there.
	if (topside)
		refr = mix(refr, vec3(FOGTINT), fogw);
#endif
#if !defined(BASETEX) && defined(DEPTH) && !defined(UNDERWATER)
	// Very shallow water shows no reflection, or the waterline would stand out.
	if (topside)
		fres *= surf_water_shore(depth, float(FOGRANGE));
#endif
	vec3 dbg_fogged = refr;
#if defined(FTE_MATERIAL_RAYS) && defined(DEPTH)
	float ripple = clamp(float(STRENGTH_REFL) * float(r_glsl_turbscale_reflect) * distortion, 0.0, 1.0);
	vec3 reflected = reflect(-viewdir, normalize(mix(plane, wave, ripple)));
	if (dot(reflected, plane) <= 0.0)
		reflected = reflect(-viewdir, plane);
	if (totalReflection)
		fres = 1.0;
	vec4 live = vec4(0.0);
	if (fres > 0.0 || cvar_hl2_waterdebug == 3.0)
		live = traceReflection(surface, reflected);
#endif

#ifdef LQWATER
#ifdef REFLECTCUBEMASK
	refl = textureCube(s_reflectcube, reflect(-viewdir, worldnormal)).rgb * vec3(TINT_REFL);
#else
	refl = vec3(FOGTINT);
#endif
	//Baked reflection is only an approximation. Preserve water body colour
	//at the horizon; full Fresnel replacement is reserved for live reflection.
	fres *= 0.65;
#elif defined(SCREEN) && defined(DEPTH)
	// FTESurf Patch 1020: no reflection render -- find the reflection in the view's own copy.
	// FTESurf Patch 2654: the ray is the one mode 2's mirror view has at this pixel's rippled coordinate (lstc - n*...),
	// not a bounce off the bumped normal, so both modes ripple alike. The view ray and 1/distance are affine on screen
	// across the plane. (uv, 1/distance) along the ray is a straight segment on screen, out to infinity: walk it in even
	// pixels to the screen's edge, bisect the first step behind something, and go on when that was only a foreground
	// object. Sky needs no hit. Off screen, use the baked cubemap or fog colour.
	// A step is at least 4 pixels, and water under 2% reflective (looked down into) is not walked at all.
	{
		vec3 up = normalize(norm);
		vec2 off = clamp(stc - n.st * float(STRENGTH_REFL) * float(r_glsl_turbscale_reflect) * distortion, 0.0, 1.0) - stc;
		vec3 vray = -eye * invs;	// eye to surface, forward distance 1
		vec2 rk = off * dstc / max(dstc * dstc, vec2(1e-12));
		vec3 rturn = dFdx(vray) * rk.x + dFdy(vray) * rk.y;
		float drop = -dot(off, invgrad);
		float keep = drop > 0.75 * invs ? 0.75 * invs / drop : 1.0;	// never over the plane's horizon
		vray += rturn * keep;
		vec3 rd = reflect(vray, up);
		vec4 c0 = m_projection * (m_view * vec4(wpos + eye + vray / (invs - drop * keep), 1.0));
		vec4 c1 = m_projection * (m_view * vec4(rd, 0.0));
		bool away = c1.w > 1e-4;
		if (!away)	// towards the eye: stop a unit before its plane
			c1 = c0 + c1 * ((c0.w - 1.0) / max(-c1.w, 1e-4));
		vec3 ra = vec3(c0.xy / c0.w * 0.5 + 0.5, 1.0 / c0.w);
		vec3 rb = vec3(c1.xy / c1.w * 0.5 + 0.5, away ? 0.0 : 1.0 / c1.w) - ra;
		vec2 rlim = (step(vec2(0.0), rb.xy) - ra.xy) / (abs(rb.xy) + 1e-9) * sign(rb.xy);
		float smax = 1.0;
		if (rb.x != 0.0) smax = min(smax, rlim.x);
		if (rb.y != 0.0) smax = min(smax, rlim.y);
		float slast = 0.0, conf = 0.0;
		vec2 huv = stc;
		bool behind = false;
		vec2 rpix = rb.xy * smax / max(abs(dstc), vec2(1e-6));
		float rsteps = clamp(ceil(length(rpix) / 4.0), 4.0, 32.0);
#ifdef FTE_MATERIAL_RAYS
		if (live.a == 0.0)
#endif
		if (smax > 0.0 && fres > 0.02)
		for (int ri = 1; ri <= 32; ri++)
		{
			if (float(ri) > rsteps)
				break;
			float sn = smax * float(ri) / rsteps;
			vec3 rp = ra + rb * sn;
			bool bh = rp.z * eyeDepth(texture2D(s_refractdepth, rp.xy).r) < 0.999;
			if (bh && !behind)
			{
				float lo = slast, hi = sn;
				for (int rj = 0; rj < 5; rj++)
				{
					float mid = (lo + hi) * 0.5;
					vec3 mp = ra + rb * mid;
					if (mp.z * eyeDepth(texture2D(s_refractdepth, mp.xy).r) < 0.999)
						hi = mid;
					else
						lo = mid;
				}
				rp = ra + rb * hi;
				float hz = texture2D(s_refractdepth, rp.xy).r;
				float rw = 1.0 / max(rp.z, 1e-6);
				if (hz >= 0.99999 || rw - eyeDepth(hz) < 16.0 + 0.05 * rw)
				{
					huv = rp.xy;
					conf = 1.0;
					break;
				}
			}
			behind = bh;
			slast = sn;
		}
		vec2 hedge = min(huv, 1.0 - huv);
		conf *= clamp(min(hedge.x, hedge.y) * 16.0, 0.0, 1.0) * clamp((fres - 0.02) * 50.0, 0.0, 1.0);
		vec3 miss = vec3(FOGTINT);
#ifdef REFLECTCUBEMASK
		// A map without baked cubemaps binds a black one: all of its smallest mip is 0.
		if (conf < 1.0 && dot(textureCube(s_reflectcube, vec3(0.0, 0.0, 1.0), 16.0).rgb + textureCube(s_reflectcube, vec3(1.0, 0.0, 0.0), 16.0).rgb +
				textureCube(s_reflectcube, vec3(0.0, -1.0, 0.0), 16.0).rgb, vec3(1.0)) > 0.0)
			miss = textureCube(s_reflectcube, rd).rgb;
#endif
		refl = mix(miss, texture2D(s_refract, huv).rgb, conf) * vec3(TINT_REFL);
	}
#else
	refl = texture2D(s_reflect, clamp(lstc - n.st * float(STRENGTH_REFL) * float(r_glsl_turbscale_reflect) * distortion, 0.0, 1.0)).rgb * vec3(TINT_REFL);
#endif

#if defined(FTE_MATERIAL_RAYS) && defined(DEPTH)
	// Choose one source. The existing SSR / planar / cheap path owns misses.
	if (live.a > 0.0)
		refl = live.rgb * vec3(TINT_REFL);
#endif
	if (cvar_hl2_waterdebug > 0.5)
	{
		int dm = int(cvar_hl2_waterdebug + 0.5);
		vec3 o = dbg_refr;
		if (dm == 2) o = dbg_fogged;
		else if (dm == 3) o = refl;
		else if (dm == 4) o = vec3(fres);
		else if (dm == 5) o = vec3(fogw);
		else if (dm == 6) o = n * 0.5 + 0.5;
		else if (dm == 7) o = worldnormal * 0.5 + 0.5;
		else if (dm == 8) o = texture2D(s_normalmap, gl_FragCoord.xy / 256.0).rgb;
#ifdef ANIMBUMP
		else if (dm == 9) o = texture2D(s_bumpanim, vec3(gl_FragCoord.xy / 256.0, bumplayer)).rgb;
#endif
		gl_FragColor = vec4(o, 1.0);
		return;
	}

	//interplate by fresnel
	refr = mix(refr, refl, fres);

#ifdef ALPHA
	vec4 ts = texture2D(s_diffuse, ntc);
	vec4 surf = fog4blend(vec4(ts.rgb, float(ALPHA)*ts.a));
	refr = mix(refr, surf.rgb, surf.a);
#else
	refr = fog3(refr);	
#endif

#ifdef CHEAPLOD
	refr = mix(refr, fog3(cheap), lodf);	//over the finished pass, base layer included
#endif
	//done
	gl_FragColor = vec4(refr, 1.0);
}
#endif
