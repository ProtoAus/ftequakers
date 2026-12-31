!!permu FOG
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps bump=0 tint=1 reflectcube
!!arg3f refrtint=1.0 1.0 1.0
!!arg2f scroll=0.0 0.0
!!arg3f envtint=1.0 1.0 1.0
!!arg3f envsat=1.0 1.0 1.0
!!argf envcontrast=0.0
!!argb alphatest=false
!!argb tinttex=false
!!argb nofog=false
!!argb envpass=false
!!argb envmapped=false
!!argb nocover=false
!!argb additive=false
#include "sys/defs.h"
#include "sys/fog.h"
#include "sys/surf_surfaces.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 incident;
layout(location=2) varying mat3 tbn;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	tc = v_texcoord + e_time * arg_scroll;
	incident = v_position - e_eyepos;
	tbn = mat3(v_svector, v_tvector, v_normal);
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 n = texture2D(s_bump, tc);
	if (arg_alphatest && n.a < 0.5)
		discard;
	if (arg_envpass)
	{
		// GL refractflat.glsl: only under REFLECTCUBEMASK, the engine's gate (r_reflectcube, and the
		// material's own cube or mask loaded); the named sampler binds the batch's cube regardless.
		if (!REFLECTCUBEMASK)
			discard;
		vec3 tn = normalize(vec3(n.r, 1.0 - n.g, n.b) - 0.5);
		vec3 ray = (m_model * vec4(reflect(incident, normalize(tbn * tn)), 0.0)).xyz;
		vec3 spec = textureCube(s_reflectcube, ray).rgb * n.a;
		spec = mix(surf_cube_colour(spec, arg_envtint, arg_envcontrast, 0.0), surf_cube_colour(spec, arg_envtint, arg_envcontrast, 1.0), arg_envsat);
		gl_FragColor = vec4(arg_nofog ? spec : fog3additive(spec), 1.0);
		return;
	}
	vec3 f = arg_refrtint;
	if (arg_tinttex)
		f *= 1.3703 * texture2D(s_tint, tc).rgb;
	float coverage = (arg_envmapped || arg_nocover) ? 1.0 : n.a;
	if (arg_additive)
		f = pow(vec3(1.0) + pow(f, vec3(2.2)) * coverage, vec3(1.0 / 2.2));
	else
		f = mix(vec3(1.0), f, coverage);
	if (!arg_nofog)
		f = mix(vec3(1.0), f, fog3additive(vec3(1.0)).r);
	// The material multiplies the destination by twice this factor.
	gl_FragColor = vec4(f * 0.5, 1.0);
}
#endif
