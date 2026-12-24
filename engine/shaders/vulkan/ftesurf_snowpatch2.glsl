!!permu FOG
!!samps press=0 light=1
!!cvarf r_xmas_patchlight=1
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false

// P2293: deep snow on a start floor (cl_xmas.qc), after P2287's ftesurf_snowpatch.glsl (kept for older csprogs).
// models/gibs/winterweather/snowpatch2.iqm is a 128x128 vertex grid, texcoords 0..1, one vertex a texel. press: r = how
// far it is pressed (feet drag trenches, ragdolls; it settles back), g/b = the floor's height (1/16 unit, + 2048) above
// the entity's origin, a = there is floor (a wall's cells take the next floor's height, so the sheet runs into it).
// light: the map's light over the floor at that cell (getlight, rgb / 2). e_glowmod = width, depth, thickness.
// It is coloured like the engine's floor snow (defaultwall.glsl snow_cover, same noise on the floor's height) and
// thins to nothing at a ragged edge, so it reads as a drift on the snowy floor, not a slab.

#include "sys/defs.h"
#include "sys/fog.h"

layout(location=0) varying vec3 lpos;
layout(location=1) varying vec3 nrm;
layout(location=2) varying vec3 lit;
layout(location=3) varying float present;
layout(location=4) varying float pressed;
layout(location=5) varying float floorh;
#define e_origin m_model[3].xyz

// P2633: `precise` as source_floor_snow.h's SnowHash (P2531): unfused per call site, a corner hashed differently in
// neighbouring cells and the noise seamed along its grid (bands, and diagonal lines on the turned octaves)
float snow_hash(vec2 p)
{
	precise vec3 q = fract(vec3(p.xyx) * 0.1031);
	q += dot(q, q.yzx + 33.33);
	precise float h = fract((q.x + q.y) * q.z);
	return h;
}
float snow_noise(vec2 p)
{
	vec2 i = floor(p);
	vec2 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(snow_hash(i), snow_hash(i + vec2(1.0, 0.0)), f.x),
		mix(snow_hash(i + vec2(0.0, 1.0)), snow_hash(i + vec2(1.0, 1.0)), f.x), f.y);
}
//Patch 2633: snow_noise and its slope, as defaultwall.glsl's snow_noise_d
vec3 snow_noise_d(vec2 p)
{
	vec2 i = floor(p);
	vec2 f = fract(p);
	vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
	float a = snow_hash(i), b = snow_hash(i + vec2(1.0, 0.0)), c = snow_hash(i + vec2(0.0, 1.0)), k = a - b - c + snow_hash(i + vec2(1.0, 1.0));
	return vec3(a + (b - a) * u.x + (c - a) * u.y + k * u.x * u.y, du * vec2(b - a + k * u.y, c - a + k * u.x));
}

#ifdef VERTEX_SHADER
// The packer's automatic sampler declarations are fragment-only.
layout(set=0, binding=2) uniform sampler2D s_press;
layout(set=0, binding=3) uniform sampler2D s_light;
float floorz(vec4 t)
{
	return (t.g * 65280.0 + t.b * 255.0) / 16.0 - 2048.0;
}

float heightAt(ivec2 c, ivec2 n)
{
	c = clamp(c, ivec2(0), n - 1);
	vec4 t = texelFetch(s_press, c, 0);
	vec2 uv = vec2(c) / vec2(n - 1);
	vec2 sz = floor(e_glowmod.xy);
	vec2 w = uv * sz;
	// P2321: a side shared with the next patch of the same zone (glowmod's fractions: .25 low side, .5 high side) keeps
	// its full depth, so a big start zone's patches meet without a groove.
	vec2 sh = floor(fract(e_glowmod.xy) * 4.0 + 0.5);
	vec2 lo = mix(w, vec2(1e4), step(0.5, mod(sh, 2.0)));
	vec2 hi = mix(sz - w, vec2(1e4), step(1.5, sh));
	float d = min(min(lo.x, hi.x), min(lo.y, hi.y));	// units to the patch's (unshared) edge
	vec2 wp = e_origin.xy + w;
	float edge = smoothstep(6.0, 72.0, d - 44.0 * snow_noise(wp * (1.0 / 96.0)));
	float lump = 0.8 + 0.2 * snow_noise(wp * (1.0 / 40.0));
	float press = t.r;
	// The snow a trench pushes aside banks up beside it.
	float side = 0.25 * (texelFetch(s_press, clamp(c + ivec2(2, 0), ivec2(0), n - 1), 0).r + texelFetch(s_press, clamp(c - ivec2(2, 0), ivec2(0), n - 1), 0).r
	                   + texelFetch(s_press, clamp(c + ivec2(0, 2), ivec2(0), n - 1), 0).r + texelFetch(s_press, clamp(c - ivec2(0, 2), ivec2(0), n - 1), 0).r);
	float bank = max(side - press, 0.0) * 0.6;
	return floorz(t) + 0.4 + e_glowmod.z * edge * t.a * (lump * (1.0 - 0.9 * press) + bank);
}

void main()
{
	ivec2 n = textureSize(s_press, 0);
	// Discard the entire sheet on a missing/placeholder grid. In particular
	// a 1x1 fallback can't be used as the divisor in heightAt.
	if (n != ivec2(128) || textureSize(s_light, 0) != n || any(lessThan(e_glowmod.xy, vec2(1.0))))
	{
		gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
		return;
	}
	ivec2 c = clamp(ivec2(floor(v_texcoord * vec2(n - 1) + 0.5)), ivec2(0), n - 1);
	vec4 t = texelFetch(s_press, c, 0);
	vec2 cell = floor(e_glowmod.xy) / vec2(n - 1);
	float hx = heightAt(c + ivec2(1, 0), n) - heightAt(c - ivec2(1, 0), n);
	float hy = heightAt(c + ivec2(0, 1), n) - heightAt(c - ivec2(0, 1), n);
	nrm = normalize(vec3(-hx / (2.0 * cell.x), -hy / (2.0 * cell.y), 1.0));
	lpos = vec3(v_texcoord * floor(e_glowmod.xy), heightAt(c, n));
	present = t.a;
	pressed = t.r;
	floorh = floorz(t) + e_origin.z;
	lit = textureLod(s_light, v_texcoord, 0.0).rgb * 2.0;
	gl_Position = m_modelviewproj * vec4(lpos, 1.0);
	gl_Position.y = -gl_Position.y;
	gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
}
#endif

#ifdef FRAGMENT_SHADER
// P2678: powder value and analytic slope. Mix the four lattice corners together
// in one vector. Binary fractions keep shared corner coordinates identical;
// no extra texture, per-frame seed or view-dependent phase.
vec3 snow_powder(vec2 p)
{
	vec2 i = floor(p), f = fract(p);
	vec4 v = fract(vec4(i, i + 1.0) * (vec4(191.0, 281.0, 191.0, 281.0) / 1024.0));
	vec4 x = v.xzxz, y = v.yyww;
	vec4 h = fract((x * x + y) * (y * y + x) * 251.0);
	vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
	vec2 b = h.yz - h.x;
	float k = (h.w - h.z) - b.x;
	return vec3((h.x - 0.5) + dot(b, u) + k * u.x * u.y, du * (b + k * u.yx));
}
// P2678: procedural mip rolloff. Foot is the RMS projected pixel width on
// the snow, not distance to the camera. Slope needs a wider filter than
// value noise. Each band reaches zero smoothly before we skip its work.
vec3 snow_detail(vec2 xy, vec2 p, float big, float mid, float fine, float foot)
{
	float grain = snow_powder(p * 0.2).x * (1.0 - smoothstep(0.0, 5.0 * 0.65, foot));
	vec3 c = vec3(0.91, 0.93, 0.97) * (0.95 + 0.14 * (big - 0.5) + 0.06 * (fine - 0.5) + 0.08 * grain);
	float r9 = 1.0 - smoothstep(0.0, 9.0 * 0.42, foot);
	if (r9 > 0.0)
	{
		// P2531/P2633: keep the original broad drifts, relief and wind.
		vec2 q = xy * (1.0/9.0);
		vec3 hd = snow_noise_d(q);
		float r2 = 1.0 - smoothstep(0.0, 2.25 * 0.42, foot);
		if (r2 > 0.0)
		{
			mat2 turn = mat2(0.8, 0.6, -0.6, 0.8);
			vec3 h4 = snow_powder(turn * q * 4.0 + 7.31);
			hd += vec3(h4.x, 4.0 * (h4.yz * turn)) * (0.14 * r2);
		}
		// One more quarter-cell octave. Rotate its slope back into world space.
		vec2 scatter = vec2(0.0);
		float r16 = 1.0 - smoothstep(0.0, 0.5625 * 0.42, foot);
		if (r16 > 0.0)
		{
			mat2 turn = mat2(12.0, -5.0, 5.0, 12.0) * (1.0/13.0);
			vec3 h16 = snow_powder(turn * xy * (16.0/9.0) + 17.3);
			hd.yz += (h16.yz * turn) * (0.52 * r16);
			scatter = h16.yz * 0.26;	// unfiltered: the crystal positions must not move with the eye
		}
		float relief = dot(hd.yz, vec2(0.14, 0.1));
		float wind = sin(fract(dot(xy, vec2(0.6, 0.8)) * (1.0/14.0)) * 6.2831853 + mid * 9.0 + big * 4.0);
		float g = snow_powder(xy * (1.0/3.0)).x * 0.07 * (1.0 - smoothstep(0.0, 3.0 * 0.65, foot));
		float r1 = 1.0 - smoothstep(0.0, 0.75 * 0.65, foot);
		if (r1 > 0.0)
			// P2680: stronger where the crystals below have faded: no soft band between near and far.
			g += snow_powder(mat2(0.6, -0.8, 0.8, 0.6) * xy * (4.0/3.0) + 3.17).x * ((0.065 + 0.05 * smoothstep(0.05, 0.2, foot)) * r1);
		float dust = 1.0 - smoothstep(0.0, 0.1875 * 0.70, foot);
		if (dust > 0.0)
		{
			float ice = snow_powder(mat2(0.28, 0.96, -0.96, 0.28) * xy * (16.0/3.0) + 5.76 + scatter).x;
			// Bright tips, softer troughs; compensate the mean of the squared noise.
			g += (ice * (0.24 + 0.22 * ice) - 0.010) * dust;
		}
		c *= 1.0 + (relief * 0.6 + wind * 0.025 + (hd.x - 0.5) * 0.05) * r9 + g;
		c *= vec3(1.0) - vec3(0.03, 0.015, 0.0) * clamp(-relief * 6.0, 0.0, 1.0) * r9;
	}
	return c;
}
//the light's own tint taken half off the snow, as defaultwall's snow_light
vec3 snow_light(vec3 light)
{
	float l = dot(light, vec3(0.299, 0.587, 0.114));
	return mix(vec3(1.0), vec3(l) / max(light, vec3(0.25 * l + 1e-4)), 0.5);
}

void main()
{
	vec3 wp = e_origin + lpos;
	vec2 jx = dFdx(wp.xy), jy = dFdy(wp.xy);	//Patch 2633: before the discard (derivatives)
	if (present < 0.5)
		discard;
	// defaultwall's snow_cover albedo, on the FLOOR's height, so the colour meets the floor snow at the edge
	vec2 p = wp.xy + floorh * vec2(0.37, 0.23);
	float big = snow_noise(p * (1.0/384.0));
	float mid = snow_noise(p * (1.0/96.0));
	float fine = snow_noise(p * (1.0/20.0));
	float foot = sqrt(0.5 * (dot(jx, jx) + dot(jy, jy)));
	vec3 c = snow_detail(wp.xy, p, big, mid, fine, foot);
	// packed snow in a trench is a little denser and bluer
	c *= mix(vec3(1.0), vec3(0.82, 0.87, 0.95), clamp(pressed * 1.3, 0.0, 1.0));
	// relief: light from high up, flat = 1, so the trenches and banks read without changing the overall level
	vec3 n = normalize(nrm + vec3((mid - 0.5) * 0.12, (fine - 0.5) * 0.12, 0.0));
	vec3 sun = normalize(vec3(0.35, 0.25, 1.0));
	float relief = clamp(0.7 + 0.3 * dot(n, sun) / sun.z, 0.45, 1.15);
	vec3 col = c * snow_light(lit) * lit * relief * max(cvar_r_xmas_patchlight, 0.0);
	gl_FragColor = fog4(vec4(col, 1.0));
}
#endif
