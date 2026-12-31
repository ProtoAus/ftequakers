!!permu FOG
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps refr=0 bump=1 tint=2 reflectcube
!!arg3f refrtint=1.0 1.0 1.0
!!argf reframount=0.0
!!arg3f refrsine=0.0 0.0 0.0
!!arg2f scroll=0.0 0.0
!!argf animbump=20.0
!!arg3f envtint=1.0 1.0 1.0
!!arg3f envsat=1.0 1.0 1.0
!!argf envcontrast=0.0
!!argb tinttex=false
!!argb blur=false
!!argb localrefract=false
!!argb nowarp=false
!!argb additive=false
!!argb alphatest=false
!!argb nofog=false
!!argb opaque=false
#include "sys/defs.h"
#include "sys/fog.h"
#include "sys/surf_surfaces.h"
#include "sys/surf_water.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 clip;
layout(location=2) varying vec3 incident;
layout(location=3) varying mat3 tbn;
layout(location=6) varying vec2 localUV;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = clip = ftetransform();
	localUV = v_texcoord;
	tc = v_texcoord + e_time * arg_scroll;
	incident = v_position - e_eyepos;
	tbn = mat3(v_svector, v_tvector, v_normal);
}
#endif
#ifdef FRAGMENT_SHADER
layout(push_constant) uniform refractblock
{
	vec4 captureRect; // xy: top-origin pixel offset, zw: viewport size (zero for legacy UVs)
};
vec2 refractUV(vec2 uv, vec2 origin, vec2 extent, vec2 captureSize)
{
	// Bound each tap to this view's texel centers, not a neighboring split view.
	return (origin + clamp(uv * extent, vec2(0.5), extent - vec2(0.5))) / captureSize;
}
vec3 scene(vec2 uv)
{
	if (arg_localrefract)
		return texture2D(s_refr, uv).rgb;
	if (captureRect.z > 0.0)
		uv = refractUV(uv, captureRect.xy, captureRect.zw, vec2(textureSize(s_refr, 0)));
	else
		uv = clamp(uv, vec2(0.0), vec2(1.0));
	return texture2D(s_refr, uv).rgb;
}
void main()
{
#ifdef VMT_REFRACT_ANIMATED
	int frames = textureSize(s_bump, 0).z;
	vec4 nrm = frames > 0 ? texture(s_bump, vec3(tc, floor(mod(e_time * arg_animbump, float(frames))))) : vec4(0.5, 0.5, 1.0, 1.0);
#else
	vec4 nrm = texture2D(s_bump, tc);
#endif
	if (arg_alphatest && nrm.a < 0.5)
		discard;
	vec3 tn = vec3(nrm.r, 1.0 - nrm.g, nrm.b) * 2.0 - 1.0;
	// Local images use the mesh UVs, not the scene or its capture rect.
	vec2 uv = arg_localrefract ? localUV : clip.xy / clip.w * 0.5 + 0.5;
	if (!arg_nowarp)
	{
		float amount = arg_reframount;
		if (arg_refrsine.z > 0.0)
			amount = mix(arg_refrsine.x, arg_refrsine.y, sin(6.2831853 * e_time / arg_refrsine.z) * 0.5 + 0.5);
		// ftetransform flips clip Y for Vulkan's top-origin scene copy.
		// Keep the normal in material space for the cubemap; only flip
		// the screen-space offset that GL applies to its bottom-origin copy.
		uv += vec2(tn.x, -tn.y) * (nrm.a * amount);
	}
	vec3 colour;
	if (arg_blur)
	{
		// P3044: sys/surf_surfaces.h, surf_water.h. Local images repeat; the scene copy ends at this view's edge.
		if (arg_localrefract)
			colour = surf_screen_soft(s_refr, uv);
		else if (captureRect.z > 0.0)
		{
			vec2 size = vec2(textureSize(s_refr, 0));
			colour = surf_screen_soft_in(s_refr, (captureRect.xy + uv * captureRect.zw) / size,
				vec4(captureRect.xy, captureRect.xy + captureRect.zw) / size.xyxy);
		}
		else
			colour = surf_screen_soft_in(s_refr, uv, vec4(0.0, 0.0, 1.0, 1.0));
	}
	else
		colour = scene(uv);
	colour *= arg_refrtint;
	if (arg_tinttex)
		colour *= 1.3703 * texture2D(s_tint, tc).rgb;
	if (REFLECTCUBEMASK)
	{
		vec3 ray = (m_model * vec4(reflect(incident, normalize(tbn * tn)), 0.0)).xyz;
		vec3 env = textureCube(s_reflectcube, ray).rgb * nrm.a;
		// $envmapsaturation may differ from channel to channel here.
		colour += mix(surf_cube_colour(env, arg_envtint, arg_envcontrast, 0.0), surf_cube_colour(env, arg_envtint, arg_envcontrast, 1.0), arg_envsat);
	}
	if (!arg_nofog)
		colour = arg_additive ? fog3additive(colour) : fog3(colour);
	gl_FragColor = vec4(colour, arg_opaque ? 1.0 : nrm.a);
}
#endif
