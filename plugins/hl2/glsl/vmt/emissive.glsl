!!ver 110
!!permu FOG
!!samps diffuse lower fullbright
!!samps =OPAQUEBASE upper

// ftesurf (P250): the $emissiveblend pass: a glowing sign with light that moves inside it, which is what makes a
// rune circle appear to churn rather than merely slide.  The light is surf_sign_glow (P3044, sys/surf_surfaces.h).
//
// The flow picture is a table of places in the light picture; it does not shift the surface's own coordinates.
// mat_vmt.c forces st->additive for this arm, so the pass is added and its alpha is 0.

// s_diffuse  = $emissiveblendbasetexture -- the shape, e.g. the circle artwork
// s_lower    = $emissiveblendflowtexture -- the dudv/flow lookup
// s_fullbright = $emissiveblendtexture   -- the thing that scrolls through it

#include "sys/defs.h"
#include "sys/fog.h"

#ifndef SCROLL
#define SCROLL 0.11,0.124	// what a material without $emissiveblendscrollvector gets
#endif

#ifndef TINT
#define TINT 1.0,1.0,1.0	// not clamped: [10 0 0] is authored
#endif

#ifndef STRENGTH
#define STRENGTH 1.0		// the default in Source
#endif

#ifndef EMISUVSCALE
#define EMISUVSCALE 1.0,1.0
#endif

varying vec2 tex_c;
// Patch 1559: OPAQUEBASE -- a material with an opaque $basetexture (beyond2's ramp_effect: cs_italy/black).
// Source draws the lit base, then this pass added; here one opaque draw does both, the base under a
// plain lambert (s_upper), not vertexlit.glsl's full model.  Without it the black added nothing and
// the ramp was see-through.
#ifdef OPAQUEBASE
varying vec2 base_c;
varying vec3 lit_c;
#endif

#ifdef VERTEX_SHADER
void main ()
{
	tex_c = v_texcoord * vec2(EMISUVSCALE);
#ifdef OPAQUEBASE
	base_c = v_texcoord;
	lit_c = e_light_ambient + max(0.0, dot(v_normal, e_light_dir)) * e_light_mul;
#endif
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
//surf text begin: surf_sign_glow
#if __VERSION__ < 130
#define texture texture2D
#endif
#ifndef GOT_SURF_MOST
#define GOT_SURF_MOST
// Limits that keep odd input from overflowing.
const float SURF_MOST = 65504.0; // brightest colour, largest half float
#endif
#ifndef GOT_SURF_HUGE
#define GOT_SURF_HUGE
const float SURF_HUGE = 1.0e9;   // longest distance
#endif
#ifndef GOT_surf_sign_glow
#define GOT_surf_sign_glow
vec3 surf_sign_glow(sampler2D shape, sampler2D guide, sampler2D pattern,
                    vec2 uv, vec2 drift, float time, vec3 tint)
{
    // Only the part after the point counts, as the pattern repeats.
    // This keeps the position exact after a long time.
    vec2 moved = fract(clamp(drift * time, -SURF_HUGE, SURF_HUGE));

    // Minus: the light itself then moves towards +drift.
    vec2 place = texture(guide, uv).rg - moved;

    // A plain product, so black in any of the three stays black.
    return texture(shape, uv).rgb * texture(pattern, place).rgb
         * clamp(tint, 0.0, SURF_MOST);
}
#endif
//surf text end
void main ()
{
	vec4 result;
	//the material's scroll moves the place that is read, so the light itself drifts the other way
	result.rgb = surf_sign_glow(s_diffuse, s_lower, s_fullbright, tex_c, -vec2(SCROLL), e_time, vec3(TINT) * float(STRENGTH));

#ifdef OPAQUEBASE
	result.rgb += texture2D(s_upper, base_c).rgb * lit_c;
	result.a = 1.0;
	gl_FragColor = fog4(result);
#else
	result.a = 0.0;

	gl_FragColor = fog4additive(result);
#endif
}
#endif
