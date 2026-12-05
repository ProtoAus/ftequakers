!!cvarf ffov=90
!!samps reflectcube
#include "sys/defs.h"

//panini view rendering, for high fovs that are still playable.
//VK_R_RenderCube binds the scene cube as the shader's reflectcube (vk_init.c), as the other VK projections.

layout(location=0) varying vec2 texcoord;
#ifdef VERTEX_SHADER
void main()
{
	texcoord = v_texcoord.xy;

	//make sure the ffov cvar actually does something meaningful
	texcoord *= cvar_ffov / 90.0;

	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec3 tc;
	vec2 d = texcoord;

	//compute the 2d->3d projection
	float div = 1.0 + d.x*d.x + d.y*d.y;
	tc.x = 2.0*d.x/div;
	tc.y = -d.y;
	tc.z = -(-1.0 + d.x*d.x + d.y*d.y)/div;

	gl_FragColor = textureCube(s_reflectcube, tc);
}
#endif
