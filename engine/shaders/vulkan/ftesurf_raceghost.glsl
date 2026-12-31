!!permu FOG
!!permu SKELETAL
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse
!!argf ALPHA=0.25
!!argf NEAR=256
!!argb BLEND=false
#include "sys/defs.h"

// cl_raceghost.qc RG_ShaderDither/RG_ShaderBlend (the PB/board ghost body) on Vulkan. Same maths.
// hud_ghost_alpha/_near arrive as #ALPHA=/#NEAR= (the QC names one material per value), not as
// cvar constants: those would reload every Vulkan shader when the HUD row changes.
layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 light;
layout(location=2) varying float rim;
#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 normal, tangent, bitangent, position;
	gl_Position = skeletaltransform_wnst(position, normal, tangent, bitangent);
	tc = v_texcoord;
	float diffuse = dot(normalize(normal), e_light_dir);
	if (diffuse < 0.0)
		diffuse *= 13.0/44.0;
	light = e_light_ambient + e_light_mul * diffuse;
	rim = 1.0 - abs(dot(normalize(normal), normalize(e_eyepos - position)));
}
#endif
#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
float coverageNoise(vec2 p)
{
	return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}
void main()
{
	float nearDist = max(0.0, arg_NEAR);
	float cover = clamp(arg_ALPHA, 0.0, 1.0);
	if (nearDist > 0.0)
		cover *= smoothstep(nearDist * 0.5, nearDist, length(e_eyepos - vec3(0.0, 0.0, 31.0)));
	if (!arg_BLEND && cover <= coverageNoise(floor(gl_FragCoord.xy)))
		discard;
	vec4 col = texture2D(s_diffuse, tc);
	float lum = dot(col.rgb, vec3(0.30, 0.59, 0.11));
	float shade = mix(0.6, 1.0, clamp(dot(light, vec3(0.333)), 0.0, 1.0));
	col.rgb = e_colourident.rgb * (shade * (0.8 + 0.2 * lum) + 0.6 * rim * rim);
	gl_FragColor = fog4(vec4(col.rgb, arg_BLEND ? cover : 1.0));
}
#endif
