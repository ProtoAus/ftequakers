#ifdef FRAGMENT_SHADER
// A program that declares !!cvarb r_lightmap_bicubic_world defines
// SOURCE_LM_BICUBIC before including this.
vec3 SourceLightmapTexel(sampler2D s, vec2 c)
{
#ifdef SOURCE_LM_BICUBIC
	if (cvar_r_lightmap_bicubic_world)
	{	// GL lm_bicubic (P1275): a cubic B-spline in four bilinear taps over the
		// padded blocks. textureSize stands in for GL's e_lmsize.
		vec2 size = vec2(textureSize(s, 0));
		vec2 p = c * size - 0.5;
		vec2 f = fract(p);
		vec2 f2 = f * f, f3 = f2 * f;
		vec2 w0 = (1.0 - 3.0*f + 3.0*f2 - f3) / 6.0;
		vec2 w1 = (4.0 - 6.0*f2 + 3.0*f3) / 6.0;
		vec2 w3 = f3 / 6.0;
		vec2 g0 = w0 + w1, g1 = 1.0 - g0;
		vec2 b = p - f + 0.5;
		vec2 h0 = (b - 1.0 + w1 / g0) / size, h1 = (b + 1.0 + w3 / g1) / size;
		return g0.y * (g0.x * texture2D(s, h0).rgb + g1.x * texture2D(s, vec2(h1.x, h0.y)).rgb) +
			g1.y * (g0.x * texture2D(s, vec2(h0.x, h1.y)).rgb + g1.x * texture2D(s, h1).rgb);
	}
#endif
	return texture2D(s, c).rgb;
}

#ifdef SOURCE_PROP_SUN
vec3 SourceSunFloorLight(vec3 baked, vec3 floorRGB, vec3 scale, float overbright, float visibility)
{
	// The caller selected authored floor mode, where black is a valid floor.
	// GL's no-page blend operates in lightmap storage (display) space.
	vec3 floorLight = max(floorRGB * scale / overbright, vec3(0.0));
	const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
	float lightLuma = dot(baked, luma), floorLuma = dot(floorLight, luma);
	if (lightLuma <= floorLuma)
		return baked;
	float ratio = floorLuma / lightLuma;
	vec3 dark = mix(baked * ratio, floorLight, (1.0 - ratio) * 0.5);
	return mix(dark, baked, visibility);
}
#endif

// Match GL's r_lightmap: show the atlas page, not the derived live-sun,
// directional bump or snow contribution. Pin point mode to level zero.
vec3 SourceLightmapView(vec2 uv)
{
	vec3 page;
	if (source_lightmap > 1.5)
	{
		ivec2 size = textureSize(s_lightmap, 0);
		ivec2 at = clamp(ivec2(floor(uv * vec2(size))), ivec2(0), size - 1);
		page = texelFetch(s_lightmap, at, 0).rgb;
	}
	else
		page = texture2D(s_lightmap, uv).rgb;
	return page * e_lmscale.rgb;
}

// rnm: the radiosity normal mapping weight in linear light (1 = flat). As GL, it
// scales the linear lightmap and baked sun with a split page, else the display
// value by rnm^(1/2.2).
vec3 SourceBakedLight(vec2 lightmap_uv, float rnm, float snow, out vec3 indirect)
{
	vec3 baked = SourceLightmapTexel(s_lightmap, lightmap_uv) * e_lmscale.rgb;
	indirect = baked;
	if (dot(w_source_sunlm.rgb, vec3(1.0)) <= 0.0)
	{
#ifdef SOURCE_PROP_SUN
		if (sun_colour.w == 2.0)
			baked = SourceSunFloorLight(baked, sun_colour.rgb, e_lmscale.rgb, w_source_sunlm.w, PropSunVisibility());
#endif
		// Flatten the bump in the space where it modulates this page.
		return baked * mix(pow(rnm, 1.0 / 2.2), 1.0, snow);
	}

	// The Strata lightmap holds indirect light; the companion page stores
	// occlusion of the baked sun (white/no page adds nothing). As in GL,
	// add the direct term in linear light, then restore lightmap scaling.
	vec3 k = max(e_lmscale.rgb / w_source_sunlm.w, vec3(1e-4));
	vec3 s = max(baked, vec3(0.0)) / k;
	vec3 linearLM = mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s));
	rnm = mix(rnm, 1.0, snow);
	linearLM *= rnm;
	float sunlight = 1.0 - SourceLightmapTexel(s_sunvis, lightmap_uv).r;
#ifdef SOURCE_PROP_SUN
	sunlight = SourceSunBakedWeight(sunlight, rnm);
#else
	sunlight *= rnm;
#endif
	linearLM += w_source_sunlm.rgb * sunlight;
	// Patch 2634: the snow takes the tint off this total, the sun's included (GL lightmapped.glsl).
	indirect = k * mix(12.92 * linearLM, 1.055 * pow(linearLM, vec3(1.0 / 2.4)) - 0.055,
			step(0.0031308, linearLM));
	return indirect;
}

#endif
