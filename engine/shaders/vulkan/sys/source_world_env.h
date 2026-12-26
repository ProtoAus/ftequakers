// $envmap for the Source world programs, after GL lightmapped.glsl and
// transition.glsl (P268 B, P1811). Needs !!permu REFLECTCUBEMASK and BUMP,
// samplers reflectmask and reflectcube, and the env* args. Locations 3-6 are
// prop sun and seamless; the mat3 takes 8-10.
layout(location=7) varying vec3 env_eye;	// eye - vertex in (s, t, n)
layout(location=8) varying mat3 env_surface;
#ifdef RAY_QUERY
layout(location=13) varying vec3 env_world;
#endif

#ifdef VERTEX_SHADER
void SourceEnvVertex()
{
	if (REFLECTCUBEMASK)
	{
#ifdef RAY_QUERY
		env_world = (m_model * vec4(v_position,1.0)).xyz;
#endif
		env_surface = mat3(v_svector, v_tvector, v_normal);
		vec3 eye = e_eyepos - v_position;
		env_eye = vec3(dot(eye, v_svector), dot(eye, v_tvector), dot(eye, v_normal));
	}
}
#endif

#ifdef FRAGMENT_SHADER
// Source's mask defaults under #ENVSRCMASK, else FTE's older ones (GL's refl macro).
float SourceEnvMask(float basealpha, float bumpalpha, vec2 tc)
{
	if (arg_envfrommask)
		return texture2D(s_reflectmask, tc).r;
	if (arg_envsrcmask)
	{
		if (arg_envfrombase)
			return 1.0 - basealpha;
		return (arg_envfromnorm && BUMP) ? bumpalpha : 1.0;
	}
	if (arg_envfrombase || !BUMP)
		return 1.0 - basealpha;
	return arg_envfromnorm ? bumpalpha : 1.0 - bumpalpha;
}

// Adds the cube to the display colour in linear light.
vec3 SourceEnvAdd(vec3 rgb, vec3 normal, float mask)
{
	vec3 dir = env_surface * reflect(-env_eye, normal);
	dir = (m_model * vec4(dir, 0.0)).xyz;
	vec3 environment = textureCube(s_reflectcube, dir).rgb;
#ifdef RAY_QUERY
	if (mask > 0.0 && any(greaterThan(TINT_ENVTINT,vec3(0))))
		environment = RayEnvironment(env_world, dir, environment);
#endif
	vec3 cube = pow(environment, vec3(2.2));
	// The scale belongs before the nonlinear contrast operation.
	vec3 tint = TINT_ENVTINT * (arg_envdefault ? source_envscale : 1.0);
	vec3 spec;
	if (arg_envsrcspec)
	{	// lightmappedgeneric_ps2_3_x.h:553-561
		spec = cube * mask * tint;
		spec = mix(spec, spec * spec, TINT_ENVCONTRAST);
		spec = mix(vec3(dot(spec, vec3(0.299, 0.587, 0.114))), spec, TINT_ENVSAT);
	}
	else	// identity at the defaults, so transition's untinted GL arm matches too
		spec = mix(vec3(dot(cube, vec3(0.2126, 0.7152, 0.0722))), cube, TINT_ENVSAT) * tint * mask;
	// GL scales by cvar_r_autoexposure_sky^2.2. A VK !!cvar is a specialization
	// constant and flags the cvar CVAR_SHADERSYSTEM, so a per-frame exposure
	// change would reload every shader; e_unlit_exposure carries the same value.
	return pow(pow(max(rgb, vec3(0.0)), vec3(2.2)) + spec * pow(e_unlit_exposure, 2.2), vec3(1.0 / 2.2));
}
#endif
