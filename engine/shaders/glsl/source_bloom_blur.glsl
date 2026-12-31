!!samps 1
// P2403: separable quarter-size glow. Both axes use inverse WIDTH, so the glow is
// round on the screen; apply the map's scale only in the vertical pass.
varying vec2 uv;
#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main()
{
	uv = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
uniform vec3 e_glowmod;
// How the numbers were chosen
//
// First we set the share of light for each whole step from the middle
// (each share from step 1 on is used once on both sides):
//
//   step 0: 0.24
//   step 1: 0.13       step 2: 0.07
//   step 3: 0.046      step 4: 0.034
//   step 5: 0.028      step 6: 0.022
//   step 7: 0.01682    step 8: 0.01218
//   step 9: 0.009      step 10: 0.006
//   step 11: 0.0039    step 12: 0.0021
//
// They fall quickly near the middle and slowly further out, and each one
// is smaller than the one before. Added up, both sides counted:
//
//   within 1 step:   0.24 + 2 * 0.13                   = 0.50
//   within 4 steps:  0.50 + 2 * (0.07 + 0.046 + 0.034) = 0.80
//   within 6 steps:  0.80 + 2 * (0.028 + 0.022)        = 0.90
//   within 12 steps: 0.90 + 2 * 0.05                   = 1.00
//
// Then two neighbours, near and near + 1, are taken with one smoothed read:
//
//   share of the read = share(near) + share(near + 1)
//   place of the read = near + share(near + 1) / share of the read
//
// For example steps 1 and 2: share 0.13 + 0.07 = 0.20, and the place is
// 1 + 0.07 / 0.20 = 1.35. The smoothing then splits the read into just
// these two shares again when a step is one pixel. When a step is shorter
// than a pixel the split is only close to this, but the sum is still 1.
//
// Sum of the reads:
//   0.24 + 2 * (0.20 + 0.08 + 0.05 + 0.029 + 0.015 + 0.006) = 1.000000

// Reads the picture at the same distance on both sides of the middle.
// dist is counted in steps, part is the share of each of the two reads.
vec3 glowBothSides(float dist, float part)
{
	vec2 offset = e_glowmod.xy * dist;

	return (texture2D(s_t0, uv + offset).rgb
		+ texture2D(s_t0, uv - offset).rgb) * part;
}

void main()
{
	// 1 read in the middle and 6 on each side: 13 in all.
	vec3 glow = texture2D(s_t0, uv).rgb * 0.24;

	glow += glowBothSides(1.35, 0.20);	// steps 1 and 2
	glow += glowBothSides(3.425, 0.08);	// steps 3 and 4
	glow += glowBothSides(5.44, 0.05);	// steps 5 and 6
	glow += glowBothSides(7.42, 0.029);	// steps 7 and 8
	glow += glowBothSides(9.4, 0.015);	// steps 9 and 10
	glow += glowBothSides(11.35, 0.006);	// steps 11 and 12

	// The shares add up to 1, so only e_glowmod.z changes the brightness.
	gl_FragColor = vec4(glow * e_glowmod.z, 1.0);
}
#endif
