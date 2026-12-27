!!permu UPPERLOWER
!!permu FULLBRIGHT
!!permu FOG
!!permu SKELETAL
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse upper lower fullbright
!!argf NEAR=32
!!argf FAR=128
#include "sys/defs.h"

// cl_playerfade.qc Body_FadeShader (other players near the eye) on Vulkan. Same maths.
// cl_playerfade_near/_far arrive as #NEAR=/#FAR=, for the reason in ftesurf_raceghost.glsl.
layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 light;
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
	float farDist = max(nearDist + 1.0, arg_FAR);
	float coverage = smoothstep(nearDist, farDist, length(e_eyepos - vec3(0.0, 0.0, 31.0)));
	if (coverage <= coverageNoise(floor(gl_FragCoord.xy)))
		discard;
	vec4 col = texture2D(s_diffuse, tc);
	if (UPPERLOWER)
	{
		vec4 shirt = texture2D(s_upper, tc);
		vec4 pants = texture2D(s_lower, tc);
		col.rgb += shirt.rgb * e_uppercolour * shirt.a + pants.rgb * e_lowercolour * pants.a;
	}
	col *= vec4(light, 1.0) * e_colourident;
	if (FULLBRIGHT)
	{
		vec4 fb = texture2D(s_fullbright, tc);
		col.rgb += fb.rgb * fb.a * e_glowmod.rgb;
	}
	gl_FragColor = fog4(col);
}
#endif
