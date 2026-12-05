!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
#include "sys/defs.h"
#include "sys/fog.h"

//standard shader used for wireframe stuff (r_showtris).
//No TESS (the packer has no tessellation stages) and no FRAMEBLEND/SKELETAL (CPU-skinned on VK).
//Line rasterisation comes from PERMUTATION_BEM_WIREFRAME in the pipeline, not from here.

#ifdef VERTEX_SHADER
void main ()
{
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main ()
{
	gl_FragColor = fog4(vec4(1.0) * e_colourident);
}
#endif
