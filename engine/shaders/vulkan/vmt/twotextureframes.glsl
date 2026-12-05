!!arg4f proxframe=0 0 0 0
!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
!!cvarf hl2_twoframes=1
// vmt/twotexture#FRAMES (GL twotexture.glsl): the pass's `map "$2darray:..."`, read twice at one layer.
!!samps shield:2DArray=0
!!arg2f scroll=0 0
!!arg2f scroll2=0 0
!!arg3f color=1 1 1
!!argf alpha=1
!!argf proxbase=1
!!argf proxfade=0
!!arg2f flicker=0 1
!!argb additive=false
!!argb nofog=false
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
	// The frame is chosen by distance: clamp(scale*dist - bias, min, max), then by the array's own size.
	vec4 pf = arg_proxframe;
	ivec3 sz = textureSize(s_shield, 0);
	float layer = clamp(pf.x * eyedist - pf.y, pf.z, pf.w);
	layer = clamp(layer, 0.0, float(sz.z - 1));
	layer *= clamp(cvar_hl2_twoframes, 0.0, 1.0);
	vec4 c = texture(s_shield, vec3(tc + e_time * arg_scroll, layer)) * texture(s_shield, vec3(tc + e_time * arg_scroll2, layer));
	c.rgb *= e_colourident.rgb * arg_color;
	if (arg_additive)
		c.rgb = pow(max(c.rgb * e_unlit_exposure, vec3(0.0)), vec3(2.2));
	else
		c.rgb *= e_unlit_exposure;
	float a = arg_alpha * clamp(arg_proxbase - arg_proxfade * eyedist, 0.0, 1.0);
	if (arg_flicker.x > 0.0)
		a *= 1.0 + arg_flicker.x * sin(e_time * 6.2831853 / max(arg_flicker.y, 0.001));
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
