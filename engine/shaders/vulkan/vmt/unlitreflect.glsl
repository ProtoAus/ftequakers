!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
// UnlitGeneric with an $envmap (GL unlitreflect.glsl): base x $color plus the reflection. #BASE brings
// diffusemap, #DETAILMASK uppermap, #ENVFROMMASK reflectmask; unused ones bind their fallbacks.
!!samps diffuse upper reflectcube reflectmask
!!arg3f envtint=1.0 1.0 1.0
!!arg3f envsat=1.0 1.0 1.0
!!argf envcontrast=0.0
!!arg3f color=1.0 1.0 1.0
!!argf alpha=1.0
!!argf addalpha=1.0
!!arg2f scroll=0.0 0.0
!!argf detailscale=4.0
!!arg2f detailscroll=0.0 0.0
!!argf detailblend=1.0
!!argf mask=0.5
!!argb masklt=false
!!argb cutoutcoverage=1
!!argb base=false
!!argb detailmask=false
!!argb envfrombase=false
!!argb envfrommask=false
!!argb vertexcol=false
!!argb vertexalpha=false
!!argb additive=false
!!argb nofog=false
#include "sys/defs.h"
#include "sys/source_cutout.h"
#include "sys/fog.h"
#include "sys/surf_surfaces.h"
layout(location=0) varying vec3 incident;
layout(location=1) varying vec3 normal;
layout(location=2) varying vec2 tc;
layout(location=3) varying vec4 vertex;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	incident = v_position - e_eyepos;
	normal = v_normal;
	tc = v_texcoord;
	vertex = v_colour;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec3 ray = (m_model * vec4(reflect(incident, normalize(normal)), 0.0)).xyz;
	vec3 rgb = textureCube(s_reflectcube, ray).rgb;
#ifdef RAY_QUERY
	rgb = RayEnvironment((m_model * vec4(incident+e_eyepos,1)).xyz, ray, rgb);
#endif
	float alpha = arg_alpha;
	float coverage = -1.0;
	// Without #BASE the base is black.
	vec4 base = vec4(0.0);
	if (arg_base)
	{
		vec2 btc = tc + e_time * arg_scroll;
#ifdef VMT_UNLITREFLECT_ANIMATED
		base = texture(s_anim, vec3(btc, mod(e_time * arg_animrate, float(max(textureSize(s_anim, 0).z, 1)))));	// as vmt/animated
#else
		base = texture2D(s_diffuse, btc);
#endif
		// $detailblendmode 9: mask the base alpha by the detail's, lerped by $detailblendfactor; the scroll scales too.
		if (arg_detailmask)
			base.a = mix(base.a, base.a * texture2D(s_upper, (tc + e_time * arg_detailscroll) * arg_detailscale).a, arg_detailblend);
		// Base alpha as the envmap mask turns the alpha test off.
		if (arg_masklt && !arg_envfrombase)
			coverage = SourceCutoutCoverage(base.a, arg_mask);
		if (arg_envfrommask)
			rgb *= texture2D(s_reflectmask, btc).rgb;
		if (arg_envfrombase)
			rgb *= 1.0 - base.a;
	}
	// Saturation, contrast, tint here, unlike the walls; saturation by channel (P3044).
	rgb = mix(surf_cube_colour(rgb, vec3(1.0), 0.0, 0.0), rgb, arg_envsat);
	rgb = surf_cube_colour(rgb, vec3(1.0), arg_envcontrast, 1.0);
	// $color never scales the reflection; an additive $alpha is folded in here instead (mat_vmt.c #ADDALPHA).
	rgb *= arg_envtint * e_colourident.rgb * arg_addalpha;
	if (arg_base)
	{
		base.rgb *= arg_color;
		if (arg_vertexcol)
			base.rgb *= vertex.rgb;
		rgb += base.rgb;
		if (!arg_envfrombase)
			alpha *= base.a;
	}
	else if (arg_vertexcol)
		rgb *= vertex.rgb;
	vec4 result = vec4(rgb, alpha * e_colourident.a);
	if (arg_vertexalpha)
		result.a *= vertex.a;
	if (arg_nofog)
		gl_FragColor = result;
	else if (arg_additive)
		gl_FragColor = fog4additive(result);
	else
		gl_FragColor = vec4(fog3(result.rgb), result.a);
	if (coverage >= 0.0)
		gl_FragColor.a = coverage;
}
#endif
