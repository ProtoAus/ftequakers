#ifdef FRAGMENT_SHADER
vec3 SourceBakedLight(vec2 lightmap_uv)
{
	vec3 baked = texture2D(s_lightmap, lightmap_uv).rgb * e_lmscale.rgb;
	if (dot(w_source_sunlm.rgb, vec3(1.0)) <= 0.0)
		return baked;

	// The Strata lightmap holds indirect light; the companion page stores
	// occlusion of the baked sun (white/no page adds nothing). As in GL,
	// add the direct term in linear light, then restore lightmap scaling.
	vec3 k = max(e_lmscale.rgb / w_source_sunlm.w, vec3(1e-4));
	vec3 s = max(baked, vec3(0.0)) / k;
	vec3 linearLM = mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s));
	float sunlight = 1.0 - texture2D(s_sunvis, lightmap_uv).r;
#ifdef SOURCE_PROP_SUN
	sunlight = SourceSunBakedWeight(sunlight);
#endif
	linearLM += w_source_sunlm.rgb * sunlight;
	return k * mix(12.92 * linearLM, 1.055 * pow(linearLM, vec3(1.0 / 2.4)) - 0.055,
			step(0.0031308, linearLM));
}
#endif
