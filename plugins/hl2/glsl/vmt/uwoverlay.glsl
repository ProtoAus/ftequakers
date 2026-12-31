!!ver 110 150
!!samps screen=0 bump=1

// FTESurf Patch 1013: Source's $underwateroverlay, a Refract material over the whole screen while
// the eye is in that water, drawn as the post-process in place of underwaterwarp. refract.glsl's
// warp, blur and tint (Patch 866), sampling the scene ($sourcecolour) instead of a screen copy.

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

varying vec2 stc;
varying vec2 btc;

uniform float e_time;

#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main()
{
	stc = vec2(v_texcoord.x, 1.0 - v_texcoord.y);	// $sourcecolour is an FBO: other way up (ccorrect.glsl)
	btc = v_texcoord + e_time * vec2(SCROLL);
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
#ifdef BLUR
//surf text begin: surf_screen_soft_in
#ifndef GOT_surfw_soft_step
#define GOT_surfw_soft_step
// Soft pane: one blur step as a part of the area height.
// The farthest read is about 0.2 percent of the height away.
const float surfw_soft_step = 0.0009;
#endif
#ifndef GOT_surfw_soft_edge
#define GOT_surfw_soft_edge
// Soft pane: distance kept from the area edge, in pixels.
// Half a pixel stops the filter, the rest is for rounding.
const float surfw_soft_edge = 0.51;
#endif
#ifndef GOT_surfw_screen_at
#define GOT_surfw_screen_at
// One read that stays inside the given limits.
vec3 surfw_screen_at(sampler2D screen, vec2 p, vec2 lowest, vec2 highest)
{
    return textureLod(screen, clamp(p, lowest, highest), 0.0).rgb;
}
#endif
#ifndef GOT_surf_screen_soft_in
#define GOT_surf_screen_soft_in
vec3 surf_screen_soft_in(sampler2D screen, vec2 st, vec4 area)
{
    vec2 size = max(vec2(textureSize(screen, 0)), vec2(1.0));
    vec2 inset = surfw_soft_edge / size;

    // In an area thinner than a pixel both limits meet in the centre.
    vec2 centre = 0.5 * (area.xy + area.zw);
    vec2 lowest = min(area.xy + inset, centre);
    vec2 highest = max(area.zw - inset, centre);

    // The same number of pixels sideways and up-down.
    vec2 s = surfw_soft_step * (area.w - area.y) * size.y / size;
    vec2 p = clamp(st, area.xy, area.zw);

    // A tilted square and its centre. Seen from the side or from above
    // the five reads are evenly spaced, so a thin line turns into one
    // soft band and not into separate copies.
    vec3 sum = surfw_screen_at(screen, p, lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(1.0, 2.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(2.0, -1.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(-1.0, -2.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(-2.0, 1.0), lowest, highest);
    return sum * 0.2;
}
#endif
//surf text end
#endif
// The post-process uniform is uploaded as a vec4, as in underwaterwarp.glsl.
uniform vec4 e_rendertexturescale;
void main()
{
	vec4 nrm = texture2D(s_bump, btc);
	vec3 tn = vec3(nrm.r, 1.0 - nrm.g, nrm.b) * 2.0 - 1.0;	// DX normal map: green flipped
#ifdef REFRSINE
	vec3 rs = vec3(REFRSINE);
	float amount = mix(rs.x, rs.y, sin(6.2831853 * e_time / rs.z) * 0.5 + 0.5);
#else
	float amount = float(REFRAMOUNT);
#endif
	vec2 rc = (stc + tn.xy * (nrm.a * amount)) * e_rendertexturescale.st;
#ifdef BLUR
	vec3 rgb = surf_screen_soft_in(s_screen, rc, vec4(vec2(0.0), e_rendertexturescale.st));	//P3044, sys/surf_water.h
#else
	vec3 rgb = texture2D(s_screen, rc).rgb;
#endif
	gl_FragColor = vec4(rgb * vec3(REFRTINT), 1.0);
}
#endif
