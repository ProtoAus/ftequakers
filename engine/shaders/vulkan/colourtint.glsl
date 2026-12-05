!!samps screen=0 lut:3D=1
#include "sys/defs.h"

// 3D-LUT colour grade of a screen copy (glsl/colourtint.glsl). v_position is already clip space.
// GL's z of -1 is its near plane; Vulkan clips z < 0, so near is 0 here.

layout(location=0) varying vec4 tf;
#ifdef VERTEX_SHADER
void main ()
{
	gl_Position = tf = vec4(v_position.xy, 0.0, 1.0);
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec2 fc;
	fc = tf.xy / tf.w;
	vec3 raw = texture2D(s_screen, (1.0 + fc) / 2.0).rgb;
#define LUTSIZE 16.0
	vec3 scale = vec3((LUTSIZE-1.0)/LUTSIZE);
	vec3 bias = vec3(1.0/(2.0*LUTSIZE));
	gl_FragColor = texture(s_lut, raw * scale + bias);
}
#endif
