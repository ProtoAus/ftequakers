!!ver 110 150
!!permu FOG
!!permu FRAMEBLEND
!!permu SKELETAL
!!permu REFLECTCUBEMASK
!!samps refraction=0 tint=2
!!samps !ANIMBUMP bump=1
!!samps =ANIMBUMP bumpanim:2DArray=1
!!samps =REFLECTCUBEMASK reflectcube

#include "sys/defs.h"

// FTESurf Patch 866: hl2_refract 1, glass and shields that bend the view, on the screen copy:
//   the view moves by normal.xy * normal.a * $refractamount (the old shader offset by the whole
//   normalized normal, so surf_garden's fountain, $refractamount .02, smeared the screen);
//   it is multiplied by $refracttint and the tint picture, the reflection is added, alpha is normal.a.
// Gamma-space like refractflat.glsl: a tint picture doubles linear light, which is 2^(1/2.2) here.
// BLUR (P3044): surf_screen_soft, sys/surf_surfaces.h.  It needs GLSL 130; older drivers get the sharp view.
#if defined(BLUR) && __VERSION__ < 130
#undef BLUR
#endif

#ifndef REFRTINT
#define REFRTINT 1.0,1.0,1.0
#endif
#ifndef REFRAMOUNT
#define REFRAMOUNT 2.0
#endif
#ifndef SCROLL
#define SCROLL 0.0,0.0
#endif
//Patch 990: REFRSINE, the Sine proxy on $refractamount (min, max, period)
#ifndef ENVTINT
#define ENVTINT 1.0,1.0,1.0
#endif
#ifndef ENVSAT
#define ENVSAT 1.0,1.0,1.0
#endif
#ifndef ENVCONTRAST
#define ENVCONTRAST 0.0
#endif

varying vec2 tex_c;
varying vec4 tf_c;
#ifdef LOCALREFRACT
varying vec2 vmt_localuv;
#endif
#ifdef REFLECTCUBEMASK
varying vec3 incident;
varying mat3 invsurface;
#endif

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = tf_c = skeletaltransform_wnst(w, n, s, t);
	tex_c = v_texcoord + e_time * vec2(SCROLL);
#ifdef LOCALREFRACT
	vmt_localuv = v_texcoord;
#endif
#ifdef REFLECTCUBEMASK
	incident = w - e_eyepos;
	invsurface = mat3(s, t, n);
#endif
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
#ifdef BLUR
//surf text begin: surf_screen_soft
#ifndef GOT_SURF_SOFT_STEP
#define GOT_SURF_SOFT_STEP
// Frosted glass: one blur step as a part of the screen height.
// The blur reaches two steps to each side, about 0.4 percent in all.
const float SURF_SOFT_STEP = 0.001;
#endif
#ifndef GOT_surf_screen_soft
#define GOT_surf_screen_soft
vec3 surf_screen_soft(sampler2D screen, vec2 st)
{
    vec2 size = vec2(textureSize(screen, 0));
    vec2 u = SURF_SOFT_STEP * vec2(size.y / size.x, 1.0);

    // A slightly turned square around the middle. The five places lie in five
    // different, evenly spaced columns and rows, so upright and level lines
    // are spread evenly and do not show up twice.
    vec3 around = textureLod(screen, st + u * vec2( 1.0,  2.0), 0.0).rgb
                + textureLod(screen, st + u * vec2(-2.0,  1.0), 0.0).rgb
                + textureLod(screen, st + u * vec2(-1.0, -2.0), 0.0).rgb
                + textureLod(screen, st + u * vec2( 2.0, -1.0), 0.0).rgb;

    // The weights add up to 1.
    return textureLod(screen, st, 0.0).rgb * 0.25 + around * 0.1875;
}
#endif
//surf text end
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
void main()
{
#ifdef ANIMBUMP
	// Patch 990: AnimatedTexture frames, whole frames at ANIMBUMP a second (vmt/refractanim, GLSL 130).
	int bumplayers = textureSize(s_bumpanim, 0).z;
	vec4 nrm = vec4(0.5, 0.5, 1.0, 1.0);	// flat while the array is absent: an incomplete texture reads 0 = full warp
	if (bumplayers > 0)
		nrm = texture2D(s_bumpanim, vec3(tex_c, floor(mod(e_time * float(ANIMBUMP), float(bumplayers)))));
#else
	vec4 nrm = texture2D(s_bump, tex_c);
#endif
#ifdef ALPHATEST
	if (nrm.a < 0.5)
		discard;
#endif
	// Source's normal maps are DX: green is flipped (lightmapped.glsl).
	vec3 tn = vec3(nrm.r, 1.0 - nrm.g, nrm.b) * 2.0 - 1.0;
#ifdef LOCALREFRACT
	// The image is mounted behind the pane. Keep both it and the warp
	// in material coordinates (T down), not the camera's frame.
	vec2 sc = vmt_localuv;
#else
	vec2 sc = (1.0 + tf_c.xy / tf_c.w) * 0.5;
#endif
#ifdef NOWARP
	vec2 rc = sc;	// no $normalmap: Source's DX9 Refract has nothing to warp by
#else
#ifdef REFRSINE
	vec3 rs = vec3(REFRSINE);
	float amount = mix(rs.x, rs.y, sin(6.2831853 * e_time / rs.z) * 0.5 + 0.5);
#else
	float amount = float(REFRAMOUNT);
#endif
#ifdef LOCALREFRACT
	vec2 rc = sc + vec2(tn.x, -tn.y) * (nrm.a * amount);
#else
	vec2 rc = sc + tn.xy * (nrm.a * amount);
#endif
#endif
#ifdef BLUR
	vec3 rgb = surf_screen_soft(s_refraction, rc);
#else
	vec3 rgb = texture2D(s_refraction, rc).rgb;
#endif
	vec3 tint = vec3(REFRTINT);
#ifdef TINTTEX
	tint *= 1.3703 * texture2D(s_tint, tex_c).rgb;
#endif
	rgb *= tint;
#ifdef REFLECTCUBEMASK
	vec3 ray = reflect(incident, normalize(invsurface * normalize(tn)));
	ray = (m_model * vec4(ray, 0.0)).xyz;
	vec3 spec = textureCube(s_reflectcube, ray).rgb;
#ifdef FTE_MATERIAL_RAYS
	if (nrm.a != 0.0 && any(notEqual(vec3(ENVTINT), vec3(0.0))))
		spec = materialReflection(v_eyepos + (m_model * vec4(incident, 0.0)).xyz, ray, spec);
#endif
	//$envmapsaturation may differ from channel to channel here
	spec *= nrm.a;
	spec = mix(surf_cube_colour(spec, vec3(ENVTINT), float(ENVCONTRAST), 0.0), surf_cube_colour(spec, vec3(ENVTINT), float(ENVCONTRAST), 1.0), vec3(ENVSAT));
	rgb += spec;
#endif
#if defined(NOFOG)
	gl_FragColor = vec4(rgb, nrm.a);
#elif defined(ADDITIVE)
	gl_FragColor = vec4(fog3additive(rgb), nrm.a);	// additive fogs to black
#else
	gl_FragColor = vec4(fog3(rgb), nrm.a);
#endif
#ifdef OPAQUE
	gl_FragColor.a = 1.0;
#endif
}
#endif
