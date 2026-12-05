!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
!!samps diffuse upper
!!arg2f scroll=0 0
!!arg2f scroll2=0 0
!!arg3f color=1 1 1
!!argf alpha=1
!!argf proxbase=1
!!argf proxfade=0
!!arg2f flicker=0 1
!!argb additive=false
!!argb nofog=false
// #FRAMES (and its #PROXFRAME) is vmt/twotextureframes: its pass binds one 2D array and no diffuse/upper
// maps, and one Vulkan program cannot take both shapes (a 2D view on an array sampler is invalid).
!!argb frames=false
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying float eyedist;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	eyedist = length(v_position - e_eyepos);
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	// Reached only if the engine did not select vmt/twotextureframes: both maps would be black.
	if (arg_frames)
		discard;
	vec4 c = texture2D(s_diffuse, tc + e_time * arg_scroll) * texture2D(s_upper, tc + e_time * arg_scroll2);
	c.rgb *= e_colourident.rgb * arg_color;
	// Patch 1784: Source scales the output by the exposure; additive adds in linear light.
	if (arg_additive)
		c.rgb = pow(max(c.rgb * e_unlit_exposure, vec3(0.0)), vec3(2.2));
	else
		c.rgb *= e_unlit_exposure;
	float a = arg_alpha * clamp(arg_proxbase - arg_proxfade * eyedist, 0.0, 1.0);
	if (arg_flicker.x > 0.0)
		a *= 1.0 + arg_flicker.x * sin(e_time * 6.2831853 / max(arg_flicker.y, 0.001));
	// Additive fades by darkening: blendFunc add never reads source alpha.
	if (arg_additive)
		c.rgb *= a;
	else
		c.a *= a;
	if (arg_nofog)
		gl_FragColor = c;
	else if (arg_additive)
		gl_FragColor = fog4additive(c);
	else if (cvar_hl2_fog_alphamul)
		gl_FragColor = fog4(c);
	else
		gl_FragColor = vec4(fog3(c.rgb), c.a);
}
#endif
