#ifdef FRAGMENT_SHADER
// FTESurf Patch 2184: GL's P2171 StrataSpec (rtlight.glsl): a Strata specular-only light's rough dielectric response,
// GGX at roughness 1 (pi*D = 1, V = 0.5/(N.L+N.V)) with F0 0.04, times N.L. Unit vectors in.
float StrataSpec(vec3 n, vec3 l, vec3 v)
{
	float nl = dot(n, l);
	if (nl <= 0.0)
		return 0.0;
	vec3 h = l + v;
	float h2 = dot(h, h);
	float q = 1.0 - (h2 > 0.0 ? max(dot(v, h), 0.0) * inversesqrt(h2) : 0.0);
	return (0.04 + 0.96 * q * q * q * q * q) * nl * 0.5 / (nl + max(dot(n, v), 1e-4));
}
#endif
