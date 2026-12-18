!!permu FOG
!!samps 1
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
#define SNOW_MOTION
#include "sys/defs.h"
#include "sys/fog.h"

layout(location=0) varying vec2 snow_uv;
layout(location=1) varying float snow_opacity;
layout(location=2) varying vec3 snow_colour;
layout(location=3) varying float glint;

#ifdef VERTEX_SHADER
// The packer automatically declares !!samps only in the fragment stage.
layout(set=0, binding=2) uniform sampler2D s_t0;
float snow_hash(vec3 p)
{
	return fract(sin(dot(p, vec3(127.1, 311.7, 74.7))) * 43758.5453);
}

float height16(vec4 texel)
{
	return dot(texel.rg, vec2(65280.0, 255.0));
}

// P2293: two texels per world column. Window coordinates are only a bounds
// test. The ring itself is indexed by the absolute cell, including negatives.
float rolling(vec3 world, float chance, bool debug, inout vec3 colour)
{
	vec2 cell = floor(world.xy / max(snow_settings[4].z, 1.0));
	vec2 rel = cell - snow_settings[4].xy;
	if (textureSize(s_t0, 0) != ivec2(128, 64) || any(lessThan(rel, vec2(0.0))) || any(greaterThanEqual(rel, vec2(64.0))))
	{
		colour = vec3(1, 0, 0);
		return debug ? 1.0 : 0.0;
	}
	ivec2 at = ivec2(mod(cell, 64.0)) * ivec2(2, 1);
	vec4 lo = texelFetch(s_t0, at, 0);
	vec4 hi = texelFetch(s_t0, at + ivec2(1, 0), 0);
	float bottom = snow_settings[5].x + height16(lo);
	float top = snow_settings[5].x + height16(hi);
	bool open = world.z >= bottom && world.z < top && chance < lo.b + 0.002;
	if (debug) colour = open ? vec3(0, 1, 0) : vec3(1);
	return (open || debug) ? 1.0 - smoothstep(top - 64.0, top, world.z) : 0.0;
}

void main()
{
	vec3 seed = fract(v_position.xyz / 2048.0 + 0.5 + e_glowmod);
	vec3 rnd = vec3(snow_hash(seed), snow_hash(seed.yzx + 3.1), snow_hash(seed.zxy + 7.7));
	float rnd4 = snow_hash(seed.zyx + 11.3);
	vec3 box = vec3(2.0, 2.0, 1.0) * max(snow_settings[0].x, 64.0);
	float t = e_time, ph = rnd.y * 6.2832;
	float fall = snow_settings[0].y * (0.7 + 0.6 * rnd.x);
	float wx = 0.6 + rnd.z, wy = 0.5 + rnd.x;
	vec3 s = seed * box + snow_settings[2].xyz * t;
	s.z -= t * fall;
	s.x += sin(t * wx + ph) * snow_settings[1].y;
	s.y += cos(t * wy + ph) * snow_settings[1].y;
	vec3 local = mod(s - m_model[3].xyz, box) - box * 0.5;
	vec3 world = m_model[3].xyz + local;
	float a = 1.0 - smoothstep(0.6, 1.0, length(local.xy) / (box.x * 0.5));
	a *= 1.0 - smoothstep(0.7, 1.0, abs(local.z) / (box.z * 0.5));
	// Half-open 16k intervals; legacy full fields use glowmod.x below 2.
	float group = floor(e_glowmod.x) - 2.0;
	a *= step(rnd.z, group >= 0.0 ? snow_settings[0].w * 4.0 - group : snow_settings[0].w);
	bool debug = snow_settings[1].z != 0.0;
	vec3 colour = debug ? vec3(0.0) : snow_settings[3].xyz;
	if (snow_settings[5].z > 1.5)
		a *= rolling(world, rnd4, debug, colour);
	else if (snow_settings[5].z > 0.0)
	{
		ivec2 cell = ivec2(floor((world.xy - snow_settings[4].xy) / max(snow_settings[4].z, 1.0)));
		if (all(greaterThanEqual(cell, ivec2(0))) && all(lessThan(cell, textureSize(s_t0, 0))))
		{
			float height = height16(texelFetch(s_t0, cell, 0)) / 65535.0;
			if (debug) colour = vec3(height);
			else a *= step(snow_settings[5].x + height * snow_settings[5].y, world.z);
		}
	}
	vec3 eye = local - e_eyepos;
	a *= smoothstep(4.0, 16.0, length(eye));
	vec4 p = m_modelviewproj * vec4(local, 1.0);
	// All vertices of a rejected flake coincide. Avoid computing a trail for it.
	snow_uv = v_texcoord;
	snow_opacity = glint = 0.0;
	snow_colour = colour;
	if (a > 0.0)
	{
		float sp = clamp(snow_style.x, 0.0, 1.0);
		float tw = 0.5 + 0.5 * sin(t * (1.5 + 4.0 * rnd4) + ph * 3.0);
		glint = sp * clamp(snow_style.y, 0.0, 1.0) * pow(max(sin(t * (0.35 + 0.9 * rnd.x) + rnd4 * 61.0), 0.0), 48.0);
		if (!debug) snow_colour *= 1.0 + 0.3 * glint;
		// Project a velocity as a direction. Subtract the change in clip W
		// before converting back to view units, just as for GL's billboards.
		vec2 axis = vec2(length(vec3(m_modelviewproj[0].x, m_modelviewproj[1].x, m_modelviewproj[2].x)),
			length(vec3(m_modelviewproj[0].y, m_modelviewproj[1].y, m_modelviewproj[2].y)));
		axis = max(axis, vec2(0.00001));
		float depth = max(p.w, 1.0);
		float px = snow_spin.w > 0.0 ? 2.0 * depth / (axis.y * snow_spin.w) : 0.0;
		vec3 vel = snow_settings[2].xyz + vec3(cos(t * wx + ph) * wx * snow_settings[1].y, -sin(t * wy + ph) * wy * snow_settings[1].y, -fall);
		vec4 dv = m_modelviewproj * vec4(vel * 0.25 - snow_motion.xyz - cross(snow_spin.xyz, local), 0.0);
		vec2 trail = (dv.xy - p.xy * (dv.w / depth)) * snow_style.z / axis;
		float len = min(length(trail), depth * 0.35);
		if (px > 0.0 && snow_style.w > 0.0) len = min(len, snow_style.w * px);
		float size = max(snow_settings[0].z * (0.6 + 0.8 * rnd.y) * (1.0 + 0.7 * glint), 0.00001);
		if (px > 0.0 && snow_motion.w > 0.0) size = snow_motion.w * (0.7 + 0.6 * rnd.y) * (1.0 + glint) * px;
		vec2 along = len > 0.01 ? normalize(trail) : vec2(0, 1);
		vec2 o = v_texcoord - 0.5;
		p.xy += axis * (vec2(-along.y, along.x) * (o.x * size) + along * (o.y * (size + len) - len * 0.5));
		snow_opacity = a * snow_settings[1].x * min(mix(1.0, 0.6 + 0.4 * tw, sp) + glint, 1.6) * mix(1.0, sqrt(size / (size + len)), 0.75);
	}
	p.y = -p.y;
	p.z = (p.z + p.w) * 0.5;
	gl_Position = p;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec2 q = (snow_uv - 0.5) * 2.0;
	float r = length(q);
	float a = snow_opacity * (1.0 - smoothstep(0.3, 1.0, r));
	a += snow_opacity * glint * max(0.0, 1.0 - 6.0 * min(abs(q.x), abs(q.y)) - r) * 0.5;
	if (a <= 0.004) discard;
	gl_FragColor = fog4blend(vec4(snow_colour, min(a, 1.0)));
}
#endif
