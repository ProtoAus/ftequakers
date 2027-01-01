!!ver 110
!!permu FOG
!!permu FRAMEBLEND
!!permu SKELETAL
!!samps reflectcube
!!samps =BASE diffuse
!!samps =ANIMRATE anim:2DArray=0
!!samps =DETAILMASK upper
!!samps =ENVFROMMASK reflectmask

#include "sys/defs.h"

#ifdef ANIMRATE	//P3073: vmt/unlitreflectanim, the same with a flipbook for its base (the Makefile builds it from here)
#define BASE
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
#ifndef COLOR
#define COLOR 1.0,1.0,1.0
#endif
#ifndef ALPHA
#define ALPHA 1.0
#endif
#ifndef SCROLL
#define SCROLL 0.0,0.0
#endif
#ifndef DETAILSCALE
#define DETAILSCALE 4.0
#endif
#ifndef DETAILSCROLL
#define DETAILSCROLL 0.0,0.0
#endif
#ifndef DETAILBLEND
#define DETAILBLEND 1.0
#endif

// UnlitGeneric with an $envmap: base x $color plus the reflection. Without #BASE the base is black.
// $color never scales the reflection (Patch 990: bhop_ceaseless's $color2 {0 0 0} props drew black).
varying vec3 incident;
varying vec3 normal;
#ifdef BASE
varying vec2 tex_c;
#endif
#if defined(VERTEXCOL) || defined(VERTEXALPHA)
varying vec4 vertex_colour;
#endif

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w, n, s, t);
	incident = w - e_eyepos;
	normal = n;
#ifdef BASE
	tex_c = v_texcoord;
#endif
#if defined(VERTEXCOL) || defined(VERTEXALPHA)
	vertex_colour = v_colour;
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
	vec3 ray = reflect(incident, normalize(normal));
	ray = (m_model * vec4(ray, 0.0)).xyz;
	vec3 rgb = textureCube(s_reflectcube, ray).rgb;
#ifdef FTE_MATERIAL_RAYS
	rgb = materialReflection(v_eyepos + (m_model * vec4(incident, 0.0)).xyz, ray, rgb);
#endif
	float alpha = float(ALPHA);
#ifdef BASE
	vec2 btc = tex_c + e_time * vec2(SCROLL);
#ifdef ANIMRATE
	vec4 base = texture(s_anim, vec3(btc, mod(e_time * float(ANIMRATE), float(textureSize(s_anim, 0).z))));	//the frame as vmt/animated picks it
#else
	vec4 base = texture2D(s_diffuse, btc);
#endif
#ifdef DETAILMASK
	//$detailblendmode 9: the detail picture's alpha cuts into the base's, as much as $detailblendfactor says
	base.a = mix(base.a, base.a * texture2D(s_upper, (tex_c + e_time * vec2(DETAILSCROLL)) * float(DETAILSCALE)).a, float(DETAILBLEND));	//the scroll is scaled too
#endif
#if defined(MASKLT) && !defined(ENVFROMBASE)	//base alpha as the mask turns the alpha test off
	#ifdef FTE_ALPHACOVERAGE	// FTESurf Patch 1262, as vmt/lightmapped
	float a2c = (base.a - float(MASK)) / max(fwidth(base.a), 0.0001) + 0.5;
	if (e_alphacoverage > 0.0 ? a2c <= 0.0 : base.a < float(MASK))
		discard;
	#else
	if (base.a < float(MASK))
		discard;
	#endif
#endif
#ifdef ENVFROMMASK
	rgb *= texture2D(s_reflectmask, btc).rgb;	//at the base's coordinates
#endif
#ifdef ENVFROMBASE
	rgb *= 1.0 - base.a;	//the base alpha masks inverted
#endif
#endif
	//this material type wants saturation, contrast, tint, unlike the walls; saturation by channel (P3044: sys/surf_surfaces.h)
	rgb = mix(surf_cube_colour(rgb, vec3(1.0), 0.0, 0.0), rgb, vec3(ENVSAT));
	rgb = surf_cube_colour(rgb, vec3(1.0), float(ENVCONTRAST), 1.0) * vec3(ENVTINT) * e_colourident.rgb;
#ifdef ADDALPHA
	rgb *= float(ADDALPHA);	//an additive $alpha, folded into COLOR for the base (mat_vmt.c)
#endif
#ifdef BASE
	base.rgb *= vec3(COLOR);
#ifdef VERTEXCOL
	base.rgb *= vertex_colour.rgb;
#endif
	rgb += base.rgb;
#ifndef ENVFROMBASE
	alpha *= base.a;
#endif
#elif defined(VERTEXCOL)
	rgb *= vertex_colour.rgb;
#endif
	vec4 result = vec4(rgb, alpha * e_colourident.a);
#ifdef VERTEXALPHA
	result.a *= vertex_colour.a;
#endif
#ifdef NOFOG
	gl_FragColor = result;
#elif defined(ADDITIVE)
	gl_FragColor = fog4additive(result);
#else
	gl_FragColor = vec4(fog3(result.rgb), result.a);
#endif
#if defined(BASE) && defined(MASKLT) && !defined(ENVFROMBASE) && defined(FTE_ALPHACOVERAGE)	//as the test above
	if (e_alphacoverage > 0.0)
		gl_FragColor.a = min(a2c, 1.0);
#endif
}
#endif
