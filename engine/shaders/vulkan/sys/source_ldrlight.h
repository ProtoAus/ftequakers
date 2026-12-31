#ifdef FRAGMENT_SHADER
// P2883: a Source map with no HDR light, lit as Source lights it (GL's ldr_lit,
// vmt/lightmapped.glsl): the light is kept as half its 1/2.2 power in a byte,
// read back through the sRGB curve, scaled by 2^2.2 and multiplied in linear light.
// bump: the radiosity normal mapping weight in linear light (1 = flat).
vec3 SourceLDRLit(vec3 tex, vec3 light, float bump)
{
	vec3 k = max(e_lmscale.rgb / w_source_sunlm.w, vec3(1e-4));
	vec3 l = max(light, vec3(0.0)) / k, t = max(tex, vec3(0.0));
	l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l));
	l = min(0.5 * pow(l, vec3(1.0 / 2.2)), vec3(1.0));
	l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l)) * (4.5947934 * bump);
	l *= mix(t / 12.92, pow((t + 0.055) / 1.055, vec3(2.4)), step(0.04045, t));
	return k * mix(l * 12.92, 1.055 * pow(l, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, l));
}
#endif
