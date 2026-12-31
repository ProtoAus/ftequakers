!!permu SKELETAL
#include "sys/defs.h"

// FTESurf Patch 2472: cl_inventory.qc Inv_Shells' inline glslprogram (OpenGL only) on Vulkan. One of the aura's sixteen
// shells: the wearer pushed out along its normals by colormod's red (e_colourident.r, under RF_FORCECOLOURMOD), in the
// ice blue at the entity's alpha. P2487: posed by the GPU (SKELETAL) or, from a CPU-skinned mesh, already posed.

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main(void)
{
	vec3 w, n, s, t;
	skeletaltransform_wnst(w, n, s, t);
	vec4 p = m_modelviewproj * vec4(w + normalize(n) * e_colourident.r, 1.0);
	p.y *= -1.0;
	p.z = (p.z + p.w) / 2.0;	// as ftetransform
	gl_Position = p;
}
#endif

#ifdef FRAGMENT_SHADER
void main(void)
{
	gl_FragColor = vec4(0.3, 0.75, 1.0, e_colourident.a);
}
#endif
