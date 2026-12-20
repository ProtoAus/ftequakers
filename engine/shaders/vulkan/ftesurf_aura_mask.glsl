!!permu SKELETAL
!!argb DEPTH=false
!!samps depth=0
// The entity block's last two padding floats, as vmt/water.template.
#define epad7 w_depthprojection
#include "sys/defs.h"
#undef epad7

// As in cl_inventory.qc Inv_MaskCode: red = solid cutout, green = light emitted (preview never fades).
// #DEPTH also discards what this frame's scene hides (pass 0 maps $rt:rt/$lastgameviewdepth), so no glow through walls.
// Unlike GL, Vulkan's scene targets and this mask both store the view's top row first, so the lookup has no row flip.

layout(location=0) varying vec4 cp;

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main(void)
{
	gl_Position = skeletaltransform();	// P2489: the wearers' bodies, posed on the GPU as GL's inline program does
	cp = gl_Position;
}
#endif

#ifdef FRAGMENT_SHADER
float eyeDepth(float z)
{
	return -w_depthprojection.y / (w_depthprojection.x - z);
}

void main(void)
{
	if (arg_DEPTH)
	{
		// GL's reasoning holds: one unfiltered texel, slack from the body's own depth slope, capped.
		ivec2 dsz = textureSize(s_depth, 0);
		vec2 uv = cp.xy / cp.w * 0.5 + 0.5;
		float zs = texelFetch(s_depth, clamp(ivec2(uv * vec2(dsz)), ivec2(0), dsz - 1), 0).r;
		float ds = eyeDepth(zs);
		float df = eyeDepth(gl_FragCoord.z);
		float slack = 1.0 + min(0.25 * fwidth(df), 6.0);
		if (zs < 0.99999 && ds < df - slack)
			discard;
		gl_FragColor = vec4(1.0, 1.0 - smoothstep(448.0, 1152.0, df), 1.0, 1.0);
		return;
	}
	gl_FragColor = vec4(1.0);
}
#endif
