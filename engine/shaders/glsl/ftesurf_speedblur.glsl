!!ver 130-450
!!samps scene=0 depth=1
!!cvarf r_speedblur_debug=0
// FTESurf Patch 2276: speed blur (r_speedblur). Each pixel's point, found from its depth, is projected
// again from the camera moved back by half a streak (the player's velocity times r_speedblur_shutter,
// no turning), and the colours along that line are averaged both ways from the pixel.
// Lines starting with // are copied as C comments by generatebuiltinsl: keep comments that way.

varying vec2 tc;

#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main ()
{
	tc = vec2(v_texcoord.x, 1.0 - v_texcoord.y);
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
uniform mat4 m_speedblur;	// clip space to the camera moved back by half the streak
uniform vec4 e_speedblur;	// x strength, y longest half-streak in pixels, z viewmodel depth limit, w most samples + this
						// frame's offset of the sample pattern (0-1)
uniform vec2 e_sourcesize;
uniform float cvar_r_speedblur_debug;

void main ()
{
	vec3 cur = texture2D(s_scene, tc).rgb;
	float d = texture2D(s_depth, tc).r;
	gl_FragColor = vec4(cur, 1.0);
	if (d < e_speedblur.z)
		return;	// the viewmodel moves with the camera

	vec4 c = vec4(tc * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
	vec4 back = m_speedblur * c;
	// the move is linear in clip space, so the camera moved forward by as much is 2c - back. Use the end the
	// point recedes from (the two w add up to 2): a near point can be passed by a camera moving toward it.
	vec4 e = 2.0 * c - back;
	if (back.w >= e.w)
		e = back;
	vec2 hs = ((e.xy / e.w) * 0.5 + 0.5 - tc) * e_sourcesize * e_speedblur.x;	// half the streak, pixels
	float len = length(hs);
	float capped = 0.0;
	if (len > e_speedblur.y)
	{
		hs *= e_speedblur.y / len;
		len = e_speedblur.y;
		capped = 1.0;
	}
	if (cvar_r_speedblur_debug > 0.5 && cvar_r_speedblur_debug < 1.5)
	{
		gl_FragColor.rgb = vec3(abs(hs) / max(e_speedblur.y, 1.0), capped);
		return;
	}
	if (len < 0.5)
		return;

	// about one sample per 3 pixels of streak, offset per pixel (interleaved gradient noise) so few samples do not
	// show as steps, and per frame, so the grain that leaves on high-contrast edges averages out instead of standing
	float n = clamp(ceil(len * (2.0 / 3.0)), 2.0, floor(e_speedblur.w));
	float j = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))) + fract(e_speedblur.w));
	vec2 du = hs / e_sourcesize;
	vec3 acc = vec3(0.0);
	float wsum = 0.0;
	for (float i = 0.0; i < n; i += 1.0)
	{
		vec2 uv = tc + du * (((i + j) / n) * 2.0 - 1.0);
		if (texture2D(s_depth, uv).r < e_speedblur.z)
			continue;	// not the viewmodel's colours smeared over the world
		// averaged compressed (c / (1 + max c), undone below): a bright HDR sample (the sky behind a frame)
		// cannot dominate, so a few samples do not stipple high-contrast edges. Equal colours come back exactly.
		vec3 c = clamp(texture2D(s_scene, uv).rgb, 0.0, 65504.0);	// no negative or infinite float colours
		acc += c / (1.0 + max(c.r, max(c.g, c.b)));
		wsum += 1.0;
	}
	if (wsum > 0.0)
	{
		acc /= wsum;
		gl_FragColor.rgb = acc / max(1.0 - max(acc.r, max(acc.g, acc.b)), 1.0 / 64.0);
	}
}
#endif
