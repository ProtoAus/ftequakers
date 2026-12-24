!!samps depth=0 skydepth=1
#include "sys/defs.h"

layout(location=0) varying vec2 tc;

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
#ifdef MOTION_PREVIEW
	vec3 motion = texture2D(s_motion, tc).rgb;
	// Gray (R=G=0.5) is stationary; +/- 8 pixels spans each axis. Blue is invalid.
	gl_FragColor = vec4(motion.b > 0.5 ? vec3(clamp(0.5 + motion.rg / 16.0, 0.0, 1.0), 0.5) : vec3(0, 0, 0.25), 1);
#else
	// The sample comes from the jittered image; reproject in unjittered coordinates.
	vec2 uv = (gl_FragCoord.xy - e_taasize.zw) / e_taasize.xy;
	float d = texelFetch(s_depth, ivec2(gl_FragCoord.xy), 0).r;
	gl_FragColor = vec4(0);
	if (e_taaparams.x == 0.0 && d > e_taaparams.y)
	{
		// Projection is GL-style; image rows run downwards. Use raw depth at this pixel.
		vec4 clip = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d * 2.0 - 1.0, 1.0);
		vec4 prev;
		if (d >= 1.0)
		{	// P2697: no world here, only the sky: the 3D sky's own depth, or a skybox at the far end
			if (e_taaparams.z > 0.0)
				clip.z = texelFetch(s_skydepth, ivec2(gl_FragCoord.xy), 0).r * 2.0 - 1.0;
			prev = m_taareprojfar * clip;
			prev.z = 0.0;
		}
		else
			prev = m_taareproj * clip;
		if (prev.w > 1e-5)
		{
			vec2 lastUV = vec2(prev.x, -prev.y) * (0.5 / prev.w) + 0.5;
			// R/G: current-to-previous displacement in render pixels, also from outside the picture (P2697: an upscaler
			// must know there is no history, not reuse this pixel's). B: valid projection, not visibility.
			gl_FragColor = vec4((lastUV - uv) * e_taasize.xy, float(all(lessThanEqual(abs(prev.xyz), vec3(prev.w)))), 0);
		}
	}
#endif
}
#endif
