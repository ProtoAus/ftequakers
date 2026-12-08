// Cached shadow atlas for eligible primary-view Source world receivers.
// Legacy shadow_control modulates display RGB; Strata recomposes its split
// direct sun in linear light and must not use that multiplier.
layout(std140, binding=1) uniform source_sun_view
{
	mat4 sun_clip[4];
	vec4 sun_rect[4];
	vec4 sun_colour; // w: ordinary=0, live split sun=1, floor-only=2 (rgb is the raw floor), baked sun only=3
	vec4 sun_reach; // r_shadows_throwfade scaled to each cascade's depth range
	vec4 sun_direct; // xyz: light direction toward sun; w: authored-sun gate
};
layout(location=3) varying vec3 prop_sun_worldpos;
layout(location=6) varying float prop_sun_ndl;

#ifdef VERTEX_SHADER
void SourceSunVertex()
{
	prop_sun_worldpos = (m_model * vec4(v_position, 1.0)).xyz;
	prop_sun_ndl = dot(normalize((m_model * vec4(v_normal, 0.0)).xyz), sun_direct.xyz);
}
#endif

#ifdef FRAGMENT_SHADER
float PropSunCompare(ivec2 p, float z)
{
	return step(z, texelFetch(s_t0, p, 0).r);
}

float PropSunBilinearCompare(vec2 pixel, float z)
{
	ivec2 base = ivec2(floor(pixel));
	vec2 f = fract(pixel);
	float a = mix(PropSunCompare(base, z), PropSunCompare(base + ivec2(1, 0), z), f.x);
	float b = mix(PropSunCompare(base + ivec2(0, 1), z), PropSunCompare(base + ivec2(1, 1), z), f.x);
	return mix(a, b, f.y);
}

float PropSunCell(int i, vec3 p, float edge)
{
	vec2 tc = sun_rect[i].xy + p.xy * sun_rect[i].z;
	vec2 pixel = tc * vec2(textureSize(s_t0, 0)) - vec2(0.5);
	ivec2 base = ivec2(floor(pixel));
	vec2 f = fract(pixel);
	float z = p.z - sun_rect[i].w;

	// GL CascadeShadowFilter uses a 3x3 grid of bilinear depth comparisons.
	// Collapse the overlapping comparisons into a separable 4x4 kernel;
	// compare each texel *before* filtering (not a filter on raw depth).
	// The atlas reserves a 16-texel inset, so these taps stay in this cell.
	vec4 wx = vec4(1.0 - f.x, 1.0, 1.0, f.x);
	vec4 wy = vec4(1.0 - f.y, 1.0, 1.0, f.y);
	float lit = 0.0;
	for (int y = 0; y < 4; ++y)
		for (int x = 0; x < 4; ++x)
			lit += wx[x] * wy[y] * PropSunCompare(base + ivec2(x - 1, y - 1), z);
	lit /= 9.0;
	if (i == 3 && edge > 0.35)
		lit = mix(lit, 1.0, min(1.0, (edge - 0.35) / 0.15));
	if (sun_reach[i] > 0.0)
	{
		// Suppress shadows cast far above/behind a receiver, like GL's
		// center compare with a shorter throw. Filter the compare result.
		lit = mix(1.0, lit, PropSunBilinearCompare(pixel, z - sun_reach[i]));
	}
	return lit;
}

float PropSunVisibility()
{
	float lit = 1.0;
	float prev = -1.0, blend = 0.0;
	for (int i = 0; i < 4; ++i)
	{
		if (sun_rect[i].z <= 0.0)
			continue;
		vec4 clip = sun_clip[i] * vec4(prop_sun_worldpos, 1.0);
		vec3 p = 0.5 + 0.5 * vec3(clip.x, -clip.y, clip.z) / clip.w;
		vec3 edge = abs(p - 0.5);
		float distance = max(edge.x, max(edge.y, edge.z));
		if (distance >= (i == 3 ? 0.5 : 0.47))
			continue;
		lit = PropSunCell(i, p, distance);
		if (prev >= 0.0)
		{
			lit = mix(prev, lit, blend);
			prev = -1.0;
			break;
		}
		if (i < 3 && distance > 0.40)
		{
			prev = lit;
			blend = (distance - 0.40) / 0.07;
			continue;
		}
		break;
	}
	if (prev >= 0.0)
		lit = prev;
	return lit;
}

vec3 PropSunMultiplier()
{
	return sun_colour.w > 0.5 ? vec3(1.0) : mix(sun_colour.rgb, vec3(1.0), PropSunVisibility());
}

float SourceSunNear()
{
	for (int i = 0; i < 4; ++i)
	{
		if (sun_rect[i].z <= 0.0)
			continue;
		vec4 clip = sun_clip[i] * vec4(prop_sun_worldpos, 1.0);
		vec3 p = 0.5 + 0.5 * vec3(clip.x, -clip.y, clip.z) / clip.w;
		vec3 edge = abs(p - 0.5);
		if (max(edge.x, max(edge.y, edge.z)) >= 0.47)
			continue;
		vec2 pixel = (sun_rect[i].xy + p.xy * sun_rect[i].z) * vec2(textureSize(s_t0, 0)) - 0.5;
		// The largest ring is at eight texels, still within the atlas inset.
		float near_lit = 1.0;
		for (int r = 3; r <= 8; r += 5)
			for (int y = -1; y <= 1; ++y)
				for (int x = -1; x <= 1; ++x)
					if (x != 0 || y != 0)
						near_lit = min(near_lit, PropSunBilinearCompare(pixel + vec2(x * r, y * r), p.z));
		return near_lit;
	}
	return 1.0;
}

// rnm weighs the baked share only: GL multiplies its baked sun by the radiosity
// weight before mixing in the live one, and gates by the unweighted bake.
float SourceSunBakedWeight(float baked, float rnm)
{
	if (sun_colour.w == 3.0)
		return baked * rnm * PropSunVisibility(); // Occlude direct light, never replace it.
	if (sun_colour.w != 1.0)
		return baked * rnm;
	vec4 clip = sun_clip[3] * vec4(prop_sun_worldpos, 1.0);
	vec3 edge = abs(clip.xyz / (2.0 * clip.w));
	float live = 1.0 - clamp((max(edge.x, max(edge.y, edge.z)) - 0.30) / 0.05, 0.0, 1.0);
	float lit = PropSunVisibility();
	if (live <= 0.0 || lit <= 0.0)
		return baked * rnm * lit;
	float fullsun = 0.984 * pow(max(prop_sun_ndl, 0.0), 1.4);
	float gate = sun_direct.w > 0.0 ? clamp(baked * sun_direct.w / max(fullsun, 0.05), 0.0, 1.0) : 1.0;
	if (gate < 1.0)
		gate = mix(gate, 1.0, SourceSunNear());
	return mix(baked * rnm * lit, fullsun * lit * gate, live);
}

float SourceSunBakedWeight(float baked)
{
	return SourceSunBakedWeight(baked, 1.0);
}
#endif
