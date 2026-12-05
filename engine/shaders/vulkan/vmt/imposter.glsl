!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
// WindowImposter (GL imposter.glsl): the $envmap cube sampled by the view direction alone, ignoring the
// face's orientation, which is what lets a flat face read as a second skybox.
!!samps reflectcube
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
layout(location=0) varying vec3 cubedir;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	cubedir = (m_model * vec4(v_position - e_eyepos, 0.0)).xyz;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 c = vec4(textureCube(s_reflectcube, cubedir).rgb * arg_color, arg_alpha * e_colourident.a);
	if (cvar_hl2_fog_alphamul)
		gl_FragColor = fog4(c);
	else
		gl_FragColor = vec4(fog3(c.rgb), c.a);
}
#endif
