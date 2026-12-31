!!samps mask=0
#include "sys/defs.h"

// God-ray smudge of the crepuscular mask, drawn as a screen quad (glsl/crepuscular_rays.glsl).
// VK has no l_lightscreen: it is projected here from l_lightposition, as GL's SP_LIGHTSCREEN
// does (gl_backend.c:5257), so the composite must be drawn with the dlight selected and the
// world view's m_modelviewproj. The quad keeps GL's clip-space positions (gl_shadow.c:6854),
// z included; it is remapped to Vulkan's 0..1 depth here.
// GL declares crep_decay/density/weight cvars but uses these constants; so does this.

layout(location=0) varying vec2 tc;
layout(location=1) varying vec2 lightscreen;
#ifdef VERTEX_SHADER
void main ()
{
	vec4 c = m_modelviewproj * vec4(l_lightposition, 1.0);
	c.y = -c.y;	// the mask target is rendered through ftetransform's flip
	lightscreen = c.xy / (c.w * 2.0) + 0.5;
	tc = v_texcoord;
	gl_Position = vec4(v_position.xy, v_position.z * 0.5 + 0.5, 1.0);
}
#endif
#ifdef FRAGMENT_SHADER
const float crep_decay = 0.94;
const float crep_density = 0.5;
const float crep_weight = 0.2;
const int NUM_SAMPLES = 100;
void main()
{
	vec2 deltaTextCoord = tc - lightscreen;
	vec2 textCoo = tc;
	deltaTextCoord *= 1.0 / float(NUM_SAMPLES) * crep_density;
	float illuminationDecay = 1.0;
	vec4 sum = vec4(0.0);
	for (int i = 0; i < NUM_SAMPLES; i++)
	{
		textCoo -= deltaTextCoord;
		sum += texture(s_mask, textCoo) * (illuminationDecay * crep_weight);
		illuminationDecay *= crep_decay;
	}
	gl_FragColor = sum * vec4(l_lightcolour, 1.0);
}
#endif
