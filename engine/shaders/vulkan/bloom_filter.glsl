!!samps 1
!!cvar3f r_bloom_filter=.7,.7,.7
!!cvarb r_bloom_luma=1
#include "sys/defs.h"
//the bloom filter
//filter out any texels which are not to bloom

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main ()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	vec3 colour = texture2D(s_t0, tc).rgb;
	if (cvar_r_bloom_luma)
	{
		// Match GL's luminance cut: filter brightness without changing hue.
		float threshold = dot(cvar_r_bloom_filter, vec3(1.0/3.0));
		float lum = dot(colour, vec3(0.2126, 0.7152, 0.0722));
		colour *= max(lum - threshold, 0.0) / ((1.0 - threshold) * max(lum, 0.0001));
	}
	else
		colour = (colour - cvar_r_bloom_filter) / (1.0 - cvar_r_bloom_filter);
	gl_FragColor = vec4(colour, 1.0);
}
#endif
