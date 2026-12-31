!!ver 110
!!permu FOG
!!permu FRAMEBLEND
!!permu SKELETAL
!!permu REFLECTCUBEMASK
!!samps bump=0 tint=1
!!samps =ENVPASS reflectcube

#include "sys/defs.h"

// FTESurf Patch 859: hl2_refract 0, the glass of refract.glsl without the screen copy, so without the warp.  Two passes:
//   default: screen *= mix(1, REFRTINT * tint, normal.a), drawn with GL_DST_COLOR
//            GL_SRC_COLOR (2*src*dst), so the output is half the factor.
//   ENVPASS: the reflection, added.  Gamma-space, as lightmapped.glsl's.  Only
//            under REFLECTCUBEMASK, the engine's gate (r_reflectcube, r_envcubemap).
// #TINTTEX: the picture doubles linear light; 2^(1/2.2) is the same factor here.
// #ADDITIVE: $additive without $envmap adds the result to the screen: 1 + f*a, in linear light.
// #NOCOVER: Source does not blend this pane by the alpha (opaque, or additive ONE ONE; VMT_RefractBlend).

#ifndef REFRTINT
#define REFRTINT 1.0,1.0,1.0
#endif
#ifndef SCROLL
#define SCROLL 0.0,0.0
#endif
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
#ifdef ENVPASS
varying vec3 incident;
varying mat3 invsurface;
#endif

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w, n, s, t);
	tex_c = v_texcoord + e_time * vec2(SCROLL);
#ifdef ENVPASS
	incident = w - e_eyepos;
	invsurface = mat3(s, t, n);
#endif
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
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
	vec4 nrm = texture2D(s_bump, tex_c);
#ifdef ALPHATEST
	if (nrm.a < 0.5)
		discard;
#endif
#ifdef ENVPASS
#ifndef REFLECTCUBEMASK
	discard;
#endif
	// Source's normal maps are DX: green is flipped (lightmapped.glsl).
	vec3 tn = normalize(vec3(nrm.r, 1.0 - nrm.g, nrm.b) - 0.5);
	vec3 ray = reflect(incident, normalize(invsurface * tn));
	ray = (m_model * vec4(ray, 0.0)).xyz;
	vec3 spec = textureCube(s_reflectcube, ray).rgb;
#ifdef FTE_MATERIAL_RAYS
	if (nrm.a != 0.0 && any(notEqual(vec3(ENVTINT), vec3(0.0))))
		spec = materialReflection(v_eyepos + (m_model * vec4(incident, 0.0)).xyz, ray, spec);
#endif
	//$envmapsaturation may differ from channel to channel here
	spec *= nrm.a;
	spec = mix(surf_cube_colour(spec, vec3(ENVTINT), float(ENVCONTRAST), 0.0), surf_cube_colour(spec, vec3(ENVTINT), float(ENVCONTRAST), 1.0), vec3(ENVSAT));
#ifndef NOFOG
	spec = fog3additive(spec);
#endif
	gl_FragColor = vec4(spec, 1.0);
#else
	vec3 f = vec3(REFRTINT);
#ifdef TINTTEX
	f *= 1.3703 * texture2D(s_tint, tex_c).rgb;
#endif
	float cov = nrm.a;	// no $envmap: the alpha is coverage
#if defined(ENVMAPPED) || defined(NOCOVER)
	cov = 1.0;
#endif
#ifdef ADDITIVE
	f = pow(vec3(1.0) + pow(f, vec3(2.2)) * cov, vec3(1.0 / 2.2));	// Source adds in linear light
#else
	f = mix(vec3(1.0), f, cov);
#endif
#ifndef NOFOG
	f = mix(vec3(1.0), f, fog3additive(vec3(1.0)).r);
#endif
	gl_FragColor = vec4(f * 0.5, 1.0);
#endif
}
#endif
