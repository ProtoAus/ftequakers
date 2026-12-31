#ifdef FRAGMENT_SHADER
#include "sys/surf_layers.h"

// The light of a bumped wall at this pixel over the lightmap's mean, linear, as GL lightmapped.glsl rnm_linear
// (P1264, P3044); 1 leaves the lightmap alone.
float SourceRNMLinear(vec3 deluxe, vec3 bump, bool ssbump)
{
	// GL gates its DELUXE define on V_WorldHasDeluxe. VK binds r_whiteimage for
	// a page without deluxe data instead, and a stored unit direction (or the
	// 127 "no basis data" vector) is never white in all three channels.
	if (min(deluxe.r, min(deluxe.g, deluxe.b)) > 0.99)
		return 1.0;
	vec3 stored = max((deluxe * 2.0 - 1.0) * surfl_DIRS, vec3(0.0));
	if (dot(stored, vec3(1.0)) < 0.01)
		return 1.0;
	return surf_three_light(ssbump ? bump : surf_three_parts(bump * 2.0 - 1.0), stored, !ssbump);
}

// The reflection normal in (s, t, n), the DX green flipped. An ssbump mirrors
// where its three parts look together.
vec3 SourceBumpNormal(vec4 texel, bool bumped, bool ssbump)
{
	if (!bumped)
		return vec3(0.0, 0.0, 1.0);
	if (ssbump)
	{
		vec3 n = surf_three_normal(texel.rgb);
		return vec3(n.x, -n.y, n.z);
	}
	return normalize(vec3(texel.r, 1.0 - texel.g, texel.b) - 0.5);
}
#endif
