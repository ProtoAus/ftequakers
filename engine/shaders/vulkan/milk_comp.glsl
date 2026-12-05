!!argb SKY=false
!!samps scene=0 fb=1 b1=2 b2=3 sh=4
#include "sys/defs.h"
#include "sys/milk_common.h"

// Patch 467 -- composite (WOS ftesurf/glsl/milk_comp.glsl): scene + trails + bloom -> display range.
//
// The trails can be lit as a liquid (M_EVENT.y): the gradient of the blurred
// trails becomes a surface normal, then diffuse + a tight specular.  That is
// MilkDrop's chrome/slime trick (GetBlur1 differences as a normal) -- the
// "reflective" look is a 2D fake, and it costs four taps.

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main(void)
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main(void)
{
	float T = M_TIME.x;
	vec4 sa = texture2D(s_scene, tc);
	vec3 s  = sa.rgb;
	vec3 f  = texture2D(s_fb, tc).rgb;
	// A menu panel's face (the scene's alpha, milk_panel.h): the trails are a
	// screen-space layer, and without this they would paint over the slab
	// as if it were glass.
	float pm = arg_SKY ? 0.0 : clamp(abs(milk_panelmask(sa.a)), 0.0, 1.0);
	vec3 b1 = texture2D(s_b1, tc).rgb;
	vec3 b2 = texture2D(s_b2, tc).rgb;

	float liquid = M_EVENT.y;
	if (liquid > 0.01)
	{
		vec2 p1 = 1.5 / vec2(textureSize(s_b1, 0));
		float gx = lum(texture2D(s_b1, tc + vec2(p1.x, 0.0)).rgb) - lum(texture2D(s_b1, tc - vec2(p1.x, 0.0)).rgb);
		float gy = lum(texture2D(s_b1, tc + vec2(0.0, p1.y)).rgb) - lum(texture2D(s_b1, tc - vec2(0.0, p1.y)).rgb);
		vec3 n = normalize(vec3(-gx * 5.0, gy * 5.0, 1.0));
		vec3 L = normalize(vec3(-0.45, 0.55, 0.7));
		float dif = 0.45 + 0.55 * clamp(dot(n, L), 0.0, 1.0);
		float spc = pow(clamp(dot(reflect(-L, n), vec3(0.0, 0.0, 1.0)), 0.0, 1.0), 28.0);
		float cover = clamp(lum(f) * 1.6, 0.0, 1.0);
		vec3 env = milk_pal(M_LOOK.x + n.x * 0.35 + n.y * 0.2 + 0.1);
		vec3 lit = f * dif + (spc * vec3(1.0, 0.97, 0.92) * 1.4 + env * 0.25 * (1.0 - n.z)) * cover;
		f = mix(f, lit, liquid);
	}

	vec3 c = s + f * M_LOOK.y * (1.0 - 0.85 * pm) + (b1 * 0.55 + b2 * 0.85) * M_LOOK.z * (1.0 - 0.4 * pm);
	// Light shafts (milk_shafts.glsl): M_FOCUS.z is their strength, 0 when the
	// pass did not run.
	if (!arg_SKY && M_FOCUS.z > 0.0)
		c += texture2D(s_sh, tc).rgb * M_FOCUS.z * (1.0 - 0.6 * pm);

	// Beat flash: a tint of the station colour, not white, so it reads as
	// light in the space rather than a camera flash.
	c += milk_pal(M_LOOK.x + 0.15) * M_EVENT.x * 0.12;

	c = milk_grade(aces(c * M_LOOK.w), M_TIME.y);

	// Chromatic fringe toward the edges, vignette, grain.
	vec2 v = tc - 0.5;
	float r2 = dot(v, v);
	if (!arg_SKY)
	{
		// The offset reads move only the scene's share of red and blue: replacing
		// the channels outright stripped the trails, bloom and streaks out of them
		// and left those green toward the edges.
		float ca = clamp(r2 * 3.0, 0.0, 1.0) * (1.0 - pm);
		vec3 s0 = aces(s * M_LOOK.w);
		c.r += (aces(texture2D(s_scene, tc - v * 0.006).rgb * M_LOOK.w).r - s0.r) * ca;
		c.b += (aces(texture2D(s_scene, tc + v * 0.006).rgb * M_LOOK.w).b - s0.b) * ca;
		c *= 1.0 - r2 * 0.95;
	}
	c += (hash12(tc * 911.0 + fract(T) * 117.0) - 0.5) * 0.018;
	gl_FragColor = vec4(max(c, 0.0), 1.0);
}
#endif
