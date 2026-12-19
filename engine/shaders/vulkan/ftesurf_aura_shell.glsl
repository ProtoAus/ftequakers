#include "sys/defs.h"

// FTESurf Patch 2472: cl_inventory.qc Inv_Shells' inline glslprogram (OpenGL only) on Vulkan. One of the aura's sixteen
// shells: the wearer pushed out along its normals by colormod's red (e_colourident.r, under RF_FORCECOLOURMOD), in the
// ice blue at the entity's alpha. Vulkan skins on the CPU, so position and normal arrive posed.

#ifdef VERTEX_SHADER
void main(void)
{
	vec4 p = m_modelviewproj * vec4(v_position + normalize(v_normal) * e_colourident.r, 1.0);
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
