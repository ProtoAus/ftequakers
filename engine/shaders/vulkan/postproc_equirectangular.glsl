!!samps reflectcube
#include "sys/defs.h"

//equirectangular view rendering, commonly used for sphere->2d map projections.
//Also console cube-image tooltips, which set the shader's reflectcube (console.c).
//GL declares cvar_ffov but never reads it.

layout(location=0) varying vec2 texcoord;
#ifdef VERTEX_SHADER
void main()
{
	texcoord = v_texcoord.xy;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
#define PI 3.1415926535897932384626433832795
void main()
{
	vec3 tc;
	float lng = (texcoord.x - 0.5) * PI * 2.0;
	float lat = (texcoord.y) * PI * 1.0;

	tc.z = cos(lng) * sin(lat);
	tc.x = sin(lng) * sin(lat);
	tc.y = cos(lat);
	gl_FragColor = textureCube(s_reflectcube, tc);
}
#endif
