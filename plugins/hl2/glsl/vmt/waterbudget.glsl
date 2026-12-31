!!ver 110
!!permu FOG
!!permu BUMP
!!permu REFLECTCUBEMASK
!!samps =BUMP normalmap
!!samps =REFLECTCUBEMASK reflectcube
!!samps =CHEAPANIM bumpanim:2DArray=0

#include "sys/defs.h"

// Capture-free approximation: no scene/depth samplers, no screen-space warp.
// FTESurf Patch 879: CHEAPOPAQUE ($forcecheap) moves as Source's cheap water does: P867's AnimatedTexture
// frames in vmt/waterbudgetanim (this file under GLSL 130, built by the Makefile; a frame array that did not
// load falls back to the normal map) and $scroll1/$scroll2, but no $bumptransform scroll: only the
// expensive water moves by that.
#ifdef CHEAPANIM
#define CHEAPBUMP(uv) (bumplayers > 0 ? texture2D(s_bumpanim, vec3(uv, bumplayer)) : texture2D(s_normalmap, uv))
#else
#define CHEAPBUMP(uv) texture2D(s_normalmap, uv)
#endif
#ifndef FOGTINT
#define FOGTINT 0.1,0.2,0.3
#endif
#ifndef TINT_REFL
#define TINT_REFL 1.0,1.0,1.0
#endif
#ifndef TXSCALE1
#define TXSCALE1 1.0
#endif
#ifndef SCROLL1
#define SCROLL1 0.0,0.0
#endif
#ifndef SCROLL2
#define SCROLL2 0.0,0.0
#endif
#ifndef ALPHA
#define ALPHA 0.65
#endif

varying vec2 tc;
varying vec3 eye;
varying vec3 geometricnormal;
#ifdef BUMP
varying mat3 tangenttoworld;
#endif

#ifdef VERTEX_SHADER
void main ()
{
	gl_Position = ftetransform();
	tc = v_texcoord.st;
	eye = (m_model * vec4(e_eyepos - v_position.xyz, 0.0)).xyz;
	geometricnormal = normalize((m_model * vec4(v_normal, 0.0)).xyz);
#ifdef BUMP
	// FTE stores the opposite Source T direction; preserve normal-map handedness.
	tangenttoworld = mat3(
		normalize((m_model * vec4(v_svector, 0.0)).xyz),
		-normalize((m_model * vec4(v_tvector, 0.0)).xyz),
		geometricnormal);
#endif
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
//surf text begin: surf_water_mirror surf_ripple_places
#ifndef GOT_SURF_WATER_F0
#define GOT_SURF_WATER_F0
// Water: share of light mirrored when looking straight down,
// ((1.33 - 1) / (1.33 + 1)) squared.
const float SURF_WATER_F0 = 0.02006;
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
//surf text end
void main ()
{
	vec3 normal = normalize(geometricnormal);
#ifdef BUMP
	vec2 ntc = tc * float(TXSCALE1);
#ifdef CHEAPANIM
	int bumplayers = textureSize(s_bumpanim, 0).z;
	float bumplayer = bumplayers > 0 ? floor(mod(e_time * float(CHEAPANIM), float(bumplayers))) : 0.0;
#endif
	vec3 n = CHEAPBUMP(ntc).xyz * 2.0 - 1.0;
#ifdef MULTITEXTURE
	vec2 broad, middle;	//P3044, sys/surf_water.h; the material's scroll moves the place that is read
	surf_ripple_places(ntc, -e_time * vec2(SCROLL1), -e_time * vec2(SCROLL2), broad, middle);
	vec3 n1 = CHEAPBUMP(broad).xyz * 2.0 - 1.0;
	vec3 n2 = CHEAPBUMP(middle).xyz * 2.0 - 1.0;
	n = (n + n1 + n2) / 3.0;
#endif
	normal = normalize(tangenttoworld * normalize(n));
#endif
	vec3 viewdir = normalize(eye);
#ifdef REFLECTCUBEMASK
	vec3 envLight = textureCube(s_reflectcube, reflect(-viewdir, normal)).rgb;
#ifdef FTE_MATERIAL_RAYS
	envLight = materialReflection(v_eyepos - eye, reflect(-viewdir, normal), envLight);
#endif
#endif
	if (dot(normal, viewdir) < 0.0)
		normal = -normal;
#ifdef CHEAPOPAQUE
	//$forcecheap: opaque, from the fog colour to the cubemap by the angle, no refraction.
	vec3 cheap = vec3(FOGTINT);
#ifdef REFLECTCUBEMASK
#ifdef NOFRESNEL
	float f = float(REFLECTBLEND);	//$nofresnel: by $reflectblendfactor instead
#else
	float f = surf_water_mirror(-viewdir, normal);	//P3044, sys/surf_surfaces.h
#endif
	cheap = mix(cheap, envLight * vec3(TINT_REFL), f);
#endif
	gl_FragColor = vec4(fog3(cheap), 1.0);
	return;
#endif
	float fresnel = 0.05 + 0.95 * pow(1.0 - clamp(dot(normal, viewdir), 0.0, 1.0), 5.0);
	// Mild surface shading keeps normals visible even without a loaded cubemap.
	float shade = 0.9 + 0.1 * max(dot(normal, normalize(vec3(0.3,-0.4,0.85))), 0.0);
	vec3 colour = vec3(FOGTINT) * shade;
	float alpha = float(ALPHA);
#ifdef REFLECTCUBEMASK
	vec3 reflected = envLight * vec3(TINT_REFL);
	//A baked cube can have dark faces unrelated to the live sky. Retain
	//water body colour at grazing angles instead of becoming a black rim.
	colour = mix(colour, reflected, 0.65 * fresnel);
	alpha = mix(alpha, 0.90, fresnel);
#endif
	// Scene fog affects colour, not the authored/translucent coverage.
	gl_FragColor = vec4(fog3(colour), alpha);
}
#endif
