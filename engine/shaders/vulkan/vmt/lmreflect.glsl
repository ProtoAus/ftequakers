!!permu FOG
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
// LightmappedReflective (GL lmreflect.glsl, Patch 1217): refraction*(1-F) + reflection*F,
// F = R + (1-R)(1-N.V)^5. Pass maps: $refraction/$currentrender/$null, $reflection/$null, $normalmap.
!!samps refraction=0 reflection=1 bump=2 reflectcube
!!arg3f refrtint=1.0 1.0 1.0
!!arg3f refltint=1.0 1.0 1.0
!!argf reflectance=0.25
!!argf reframount=0.0
!!argf reflamount=0.8
!!arg2f scroll=0.0 0.0
// CUBEREFL: the nearest baked cubemap replaces the reflection capture. BLENDED: no refraction either,
// the reflection blends over the framebuffer by F.
!!argb cuberefl=false
!!argb blended=false
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 clip;
layout(location=2) varying vec3 incident;
layout(location=3) varying mat3 invsurface;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = clip = ftetransform();
	tc = v_texcoord + e_time * arg_scroll;
	incident = v_position - e_eyepos;
	invsurface = mat3(v_svector, v_tvector, v_normal);
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 nrm = texture2D(s_bump, tc);
	// Source normal maps are DX: green is flipped.
	vec3 tn = normalize(vec3(nrm.r, 1.0 - nrm.g, nrm.b) * 2.0 - 1.0);
	vec3 wn = normalize(invsurface * tn);
	vec2 sc = clip.xy / clip.w * 0.5 + 0.5;
	// ftetransform flips clip Y for Vulkan's top-origin captures; flip the screen offset to match GL (as vmt/refract).
	vec2 warp = vec2(tn.x, -tn.y) * nrm.a;
	float ndv = clamp(dot(normalize(-incident), wn), 0.0, 1.0);
	float f = arg_reflectance + (1.0 - arg_reflectance) * pow(1.0 - ndv, 5.0);
	vec3 refl;
	if (!arg_cuberefl)
		refl = texture2D(s_reflection, clamp(sc + warp * arg_reflamount, vec2(0.0), vec2(1.0))).rgb;
	else if (REFLECTCUBEMASK)
		refl = textureCube(s_reflectcube, (m_model * vec4(reflect(incident, wn), 0.0)).xyz).rgb;
	else
	{
		// No cubemap bound: nothing to reflect, so the refraction alone (or nothing when blended), not a black mirror.
		f = 0.0;
		refl = vec3(0.0);
	}
#ifdef RAY_QUERY
	if (f > 0.0)
		refl = RayEnvironment((m_model * vec4(incident+e_eyepos,1)).xyz, (m_model * vec4(reflect(incident,wn),0)).xyz, refl);
#endif
	refl *= arg_refltint;
	if (arg_blended)
		gl_FragColor = vec4(fog3(refl), f);
	else
	{
		vec3 refr = texture2D(s_refraction, clamp(sc + warp * arg_reframount, vec2(0.0), vec2(1.0))).rgb * arg_refrtint;
		gl_FragColor = vec4(fog3(mix(refr, refl, f)), 1.0);
	}
}
#endif
