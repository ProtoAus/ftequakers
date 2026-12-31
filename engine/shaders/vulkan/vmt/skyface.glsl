!!samps diffuse
#include "sys/defs.h"

layout(location=0) varying vec2 tc;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
	gl_Position.z = 0.9999 * gl_Position.w;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	// GL's six-face mesh supplies the same per-view exposure as vertex
	// colour. Do not add fog here: that GL path draws its faces unfogged.
	gl_FragColor = vec4(texture2D(s_diffuse, tc).rgb * e_unlit_exposure, 1.0);
}
#endif
