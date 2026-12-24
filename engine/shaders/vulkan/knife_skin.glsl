!!permu FOG
!!permu SKELETAL
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps t0=0
#include "sys/defs.h"
#include "sys/fog.h"

// Bare arms under fingerless gloves (P2702): WOS ftesurf/glsl/knife_skin.glsl; change both.

layout(location=0) varying vec2 skin_uv;
layout(location=1) varying vec3 skin_light;
#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w, n, s, t);
	skin_uv = v_texcoord;
	float d = dot(normalize(n), e_light_dir);
	if (d < 0.0)
		d *= 13.0 / 44.0;
	// Keep the stock skin texture readable in deep shade, without lighting the glove or map.
	skin_light = max(vec3(0.35), e_light_ambient + d * e_light_mul);
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	gl_FragColor = fog4(vec4(texture2D(s_t0, skin_uv).rgb * skin_light * e_colourident.rgb, e_colourident.a));
}
#endif
