!!samps 1
!!cvarf shadows=0
!!cvarf r_dither=1

// Scene-only counterpart of the GL defaultgammacb pass. Keep the stock
// Vulkan defaultgammacb program for whole-screen gamma fallbacks.
#include "sys/defs.h"

layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc; // inverse gamma, contrast, brightness, contrastboost

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec3 t = texture2D(s_t0, tc).rgb;
	float y = max(dot(t, vec3(0.2126, 0.7152, 0.0722)), 0.0);
	float toe = smoothstep(2.0/255.0, 0.04, y);
	float lift = 0.14 * clamp(cvar_shadows, 0.0, 1.0) * toe * (1.0 - smoothstep(0.04, 0.65, y));
	float peak = max(max(t.r, t.g), t.b);
	lift = min(lift, y * max(0.0, 1.0 / max(peak, 0.00001) - 1.0));
	t *= 1.0 + lift / max(y, 0.00001);
	t = vc.a * t / ((vc.a - 1.0) * t + 1.0);
	t = pow(max(t, vec3(0.0)), vec3(vc.r)) * vc.g + vc.b;
	// Stable spatial dither, bounded to half an 8-bit step. Pixels at
	// or below the black toe get no noise. The viewport origin is Vulkan's.
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
	float changed = (lift > 0.0 || vc.r != 1.0 || vc.g != 1.0 || vc.b != 0.0 || vc.a != 1.0 || cvar_r_dither > 0.0) ? 1.0 : 0.0;
	gl_FragColor = vec4(t + vec3(noise * changed * toe / 255.0), 1.0);
}
#endif
