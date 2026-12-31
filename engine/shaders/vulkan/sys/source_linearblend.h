#ifdef FRAGMENT_SHADER
// The floating-point Source scene target holds display values. Match the GL
// straight-alpha approximation to linear-light blending over black and white.
vec4 SourceLinearBlend(vec4 col)
{
	if (!arg_linearblend)
		return col;
	vec3 s = max(col.rgb, vec3(0.0));
	float a = clamp(col.a, 0.0, 1.0);
	vec3 l = a * mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s));
	vec3 l1 = l + (1.0 - a);
	vec3 g0 = mix(l * 12.92, 1.055 * pow(l, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, l));
	vec3 g1 = mix(l1 * 12.92, 1.055 * pow(l1, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, l1));
	float ap = clamp(1.0 - dot(g1 - g0, vec3(0.2126, 0.7152, 0.0722)), 1e-3, 1.0);
	return vec4(g0 / ap, ap);
}
#endif
