#ifdef FRAGMENT_SHADER
	#define w_fogcolour w_fogcolours.rgb
	#define w_fogalpha w_fogcolours.a

	float fogdepth()
	{
		float z = gl_FragCoord.z / gl_FragCoord.w;
#ifdef SOURCE_RADIAL_FOG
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

	vec3 fog3(in vec3 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return mix(w_fogcolour, regularcolour, fogfactor());
	}
	vec3 fog3additive(in vec3 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return regularcolour * fogfactor();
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
		return regularcolour * vec4(vec3(fogfactor()), 1.0);
	}
	vec4 fog4blend(in vec4 regularcolour)
	{
		if (!FOG)
			return regularcolour;
		return regularcolour * vec4(1.0, 1.0, 1.0, fogfactor());
	}
#endif
