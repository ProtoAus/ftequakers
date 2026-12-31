// milk_common.h -- shared by the Vulkan milk_*.glsl (WOS ftesurf/glsl/milk_common.h, Patch 467).
//
// w_user[] is written by src/milk_sys.qc (Milk_Pack) through VF_USERDATA.
// The slot table here and the MU_* defines there are one contract.
//
// Vulkan has no VF_USERDATA yet: defs.h's entity block has no w_user and nothing copies r_refdef.userdata.
// Until the backend provides it (and defines W_USER), this compile-only stand-in holds every input at
// zero, so the passes build and bind but draw nothing meaningful.
#ifndef W_USER
vec4 w_user[16] = vec4[16](vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0),
                           vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0));
#endif

#define M_TIME      w_user[0]   // x sim time  y colour grade (0..1)  z aspect (w/h)  w tick count
#define M_AUDIO     w_user[1]   // x bass  y mid  z treb  w vol  (1 = typical for this audio, 0 = silent)
#define M_AUDIOATT  w_user[2]   // x bass_att  y mid_att  z treb_att  w big-hit pulse (kick or snare)
#define M_CAMPOS    w_user[3]   // xyz camera  w tan(fov/2)
#define M_CAMFWD    w_user[4]   // xyz forward  w travel (0 settled .. 1 mid-flight)
#define M_CAMRIGHT  w_user[5]   // xyz right  w warp seeding threshold (0 = 0.35)
#define M_CAMUP     w_user[6]   // xyz up  w bloom knee (0 = 0.35)
#define M_WARP      w_user[7]   // x zoom/tick  y rot/tick  z decay/tick  w wobble
#define M_LOOK      w_user[8]   // x hue  y trails  z bloom  w exposure
#define M_EVENT     w_user[9]   // x flash  y liquid  z speed 0..1  w big-kick pulse
#define M_FOCUS     w_user[10]  // xy zoom centre (uv)  z sky: landing ring radius, menu: light-shaft strength  w reactivity
#define M_EXTRA     w_user[11]  // xy present offset (uv)  z quality  w kaleidoscope segments
// Slots 12..15 are VM-local: menu panels (milk_panel.h), or these sky inputs.
#define M_SKYBOUNDS w_user[12] // xyz map center, w map diagonal (minimum 4096)
#define M_SKYEYE    w_user[13] // xyz rendered eye, w parallax strength
#define M_SKYPALETTE w_user[14] // x thumbnail palette strength; remaining slots reserved

// Station anchors -- mirrored by MS_* in src/menu/m_milk.qc.
#define ST_CUBE     vec3(0.0, 3.4, 0.0)
#define ST_TOWERS   vec3(64.0, 0.0, 0.0)
#define ST_TUNNEL   vec3(0.0, 3.0, 64.0)
#define ST_POOL     vec3(-64.0, 0.0, 0.0)

#define PI  3.14159265
#define TAU 6.28318531

// Dave Hoskins' sine-free hashes: stable across drivers, unlike fract(sin()).
float hash11(float p) { p = fract(p * 0.1031); p *= p + 33.33; p *= p + p; return fract(p); }
float hash12(vec2 p)  { vec3 p3 = fract(vec3(p.xyx) * 0.1031); p3 += dot(p3, p3.yzx + 33.33); return fract((p3.x + p3.y) * p3.z); }
float hash13(vec3 p3) { p3 = fract(p3 * 0.1031); p3 += dot(p3, p3.zyx + 31.32); return fract((p3.x + p3.y) * p3.z); }
vec3  hash33(vec3 p3) { p3 = fract(p3 * vec3(0.1031, 0.1030, 0.0973)); p3 += dot(p3, p3.yxz + 33.33); return fract((p3.xxy + p3.yxx) * p3.zyx); }

float vnoise(vec3 p)
{
	vec3 i = floor(p);
	vec3 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(mix(hash13(i),                   hash13(i + vec3(1.0, 0.0, 0.0)), f.x),
	               mix(hash13(i + vec3(0.0, 1.0, 0.0)), hash13(i + vec3(1.0, 1.0, 0.0)), f.x), f.y),
	           mix(mix(hash13(i + vec3(0.0, 0.0, 1.0)), hash13(i + vec3(1.0, 0.0, 1.0)), f.x),
	               mix(hash13(i + vec3(0.0, 1.0, 1.0)), hash13(i + vec3(1.0, 1.0, 1.0)), f.x), f.y), f.z);
}

mat2 rot2(float a) { float c = cos(a), s = sin(a); return mat2(c, s, -s, c); }
float lum(vec3 c)  { return dot(c, vec3(0.299, 0.587, 0.114)); }

float sdBox(vec3 p, vec3 b)
{
	vec3 q = abs(p) - b;
	return length(max(q, 0.0)) + min(max(q.x, max(q.y, q.z)), 0.0);
}
float sdBox2(vec2 p, vec2 b)
{
	vec2 q = abs(p) - b;
	return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
}
float smin(float a, float b, float k)
{
	float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
	return mix(b, a, h) - k * h * (1.0 - h);
}

// The house palette: indigo -> cyan -> violet, with a warm accent at the top.
// t is a phase; M_LOOK.x rotates it per station.
vec3 milk_pal(float t)
{
	return vec3(0.50, 0.46, 0.62) + vec3(0.45, 0.42, 0.40) * cos(TAU * (vec3(1.0, 1.0, 1.0) * t + vec3(0.62, 0.40, 0.18)));
}

// The cool grade (M_TIME.y): shadows toward blue, the rest cooled and a little
// desaturated, while colours near a pure red, green or blue keep their
// saturation and gain some -- secondaries (yellow, cyan, magenta) are muted.
// Display-referred: after aces().
vec3 milk_grade(vec3 c, float k)
{
	if (k <= 0.0)
		return c;
	float l = lum(c);
	float mx = max(c.r, max(c.g, c.b));
	float mn = min(c.r, min(c.g, c.b));
	float md = c.r + c.g + c.b - mx - mn;
	float sat = (mx - mn) / max(mx, 1e-4);
	float prim = smoothstep(0.3, 0.75, sat) * (1.0 - smoothstep(0.15, 0.55, (md - mn) / max(mx - mn, 1e-4)));
	vec3 cool = l * vec3(0.80, 0.94, 1.12) + (c - l) * 0.55
	          + vec3(-0.004, 0.006, 0.022) * (1.0 - smoothstep(0.0, 0.5, l));
	vec3 pop = l + (c - l) * 1.2;
	return mix(c, max(mix(cool, pop, prim), 0.0), k);
}

// The scene target's alpha: a panel's face is its mask, -1..1 (milk_panel.h,
// the present and the comp read it); a model's hit is 2 + its distance, which
// the kick streaks hide behind (milk_wave.glsl); anything else, 0.  A world
// decides which of its hits are models -- the lattice's cubes are, its floor
// and tunnel are not -- and a hit mostly lost in fog is not.
float milk_alpha(float mask, float fog, bool model, float t)
{
	if (mask != 0.0)
		return mask * (1.0 - fog);
	return (model && fog < 0.6) ? 2.0 + t : 0.0;
}
float milk_panelmask(float a) { return (a < 1.5) ? a : 0.0; }

// ACES fitted (Narkowicz).  The feedback targets are half-float, so the
// composite is where HDR comes back down to display range.
vec3 aces(vec3 x)
{
	return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
}

// --- the menu's speed options, as variants of a world's scene pass (milk_sys.qc) ---
// A world defines MILK_WORLD and declares !!argb CHECKER/CONED and the s_cone sampler.
#if defined(FRAGMENT_SHADER) && defined(MILK_WORLD)
// Checkerboard: this target is half the scene's width, and texel x of row y is
// the scene's pixel 2x + ((y + parity) & 1), the parity (M_EVENT.z) flipping
// every raymarch; milk_resolve.glsl fills in the other half.  A world's
// main takes its tc from here.
vec2 milk_tc(vec2 t)
{
	if (!arg_CHECKER)
		return t;
	float hw = 1.0 / abs(dFdx(t.x));
	float y = floor(gl_FragCoord.y);
	float x = floor(t.x * hw) * 2.0 + mod(y + M_EVENT.z, 2.0);
	return vec2((x + 0.5) / (2.0 * hw), t.y);
}

// The coarse pass's answer for this pixel's 4x4 block (milk_cone.h): how
// far along its ray nothing can be.  s_cone is the scene material's last map.
float milk_conestart(vec2 t)
{
	if (!arg_CONED)
		return 0.0;
	vec2 cs = vec2(textureSize(s_cone, 0));
	return texelFetch(s_cone, ivec2(clamp(floor(t * cs), vec2(0.0), cs - 1.0)), 0).r;
}
#endif
