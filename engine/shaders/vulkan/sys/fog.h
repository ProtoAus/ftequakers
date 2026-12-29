#ifdef FRAGMENT_SHADER
	#define w_fogcolour w_fogcolours.rgb
	#define w_fogalpha w_fogcolours.a

	float fogdepth()
	{
		float z = gl_FragCoord.z / gl_FragCoord.w;
#ifndef FOG_PROGLESS	// P2844: every program, as GL's; w_fogradial is zero where fog goes by depth (r_fog_radial)
		vec2 t = gl_FragCoord.xy * w_fogradial.xy + w_fogradial.zw;
		z *= sqrt(1.0 + dot(t, t));
#endif
		return z;
	}

	float fogfactor()
	{
		float z = fogdepth();
		float fac;
		if (cvar_r_fog_linear)
			fac = (w_fogdensity - z) / (w_fogdensity - w_fogdepthbias);
		else
		{
			z = max(0.0, w_fogdensity * z - w_fogdepthbias);
			if (cvar_r_fog_exp2)
				z *= z;
			fac = exp2(-(z * 1.442695));
		}
		return (1.0-w_fogalpha) + (clamp(fac, 0.0, 1.0)*w_fogalpha);
	}

	// P2181: on a Source map (w_fogsource.x, r_fog_source) Source's blend, by the factor squared in linear light
	// (common_ps_fxc.h BlendPixelFog), as GL's sys/fog.h (P2173); additive and blended passes take that blend over black.
	float fogfactorover()
	{
		float fac = fogfactor();
#ifndef FOG_PROGLESS
		if (w_fogsource.x > 0.5)
			fac = pow(1.0 - (1.0 - fac) * (1.0 - fac), 1.0/2.2);
#endif
		return fac;
	}
	vec3 fog3(in vec3 regularcolour)
	{
		if (!FOG)
			return regularcolour;
#ifndef FOG_PROGLESS	// fixedemu stands in for GL's fixed-function GL_FOG, which P2173 left as it was
		if (w_fogsource.x > 0.5)
		{
			float f = 1.0 - fogfactor();
			return pow(mix(pow(max(regularcolour, vec3(0.0)), vec3(2.2)), pow(w_fogcolour, vec3(2.2)), f * f), vec3(1.0/2.2));
		}
#endif
		return mix(w_fogcolour, regularcolour, fogfactor());
	}
	vec3 fog3additive(in vec3 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return regularcolour * fogfactorover();
	}
	vec4 fog4(in vec4 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return vec4(fog3(regularcolour.rgb), 1.0) * regularcolour.a;
	}
	vec4 fog4additive(in vec4 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return regularcolour * vec4(vec3(fogfactorover()), 1.0);
	}
	vec4 fog4blend(in vec4 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return regularcolour * vec4(1.0, 1.0, 1.0, fogfactorover());
	}
#endif
