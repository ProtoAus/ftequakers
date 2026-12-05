#ifdef FRAGMENT_SHADER
// Source's bump basis (common_fxc.h:36): the tangent space of its normal maps,
// ssbumps and the deluxemap mod_vbsp.c VBSP_BuildRNM writes.
const vec3 source_rnm_b0 = vec3(0.81649661, 0.0, 0.57735026);
const vec3 source_rnm_b1 = vec3(-0.40824833, 0.70710677, 0.57735026);
const vec3 source_rnm_b2 = vec3(-0.40824822, -0.70710683, 0.57735026);

// Radiosity normal mapping weight in linear light, as GL lightmapped.glsl
// rnm_linear (P1264); 1 leaves the lightmap alone.
float SourceRNMLinear(vec3 deluxe, vec3 bump, bool ssbump)
{
	// GL gates its DELUXE define on V_WorldHasDeluxe. VK binds r_whiteimage for
	// a page without deluxe data instead, and a stored unit direction (or the
	// 127 "no basis data" vector) is never white in all three channels.
	if (min(deluxe.r, min(deluxe.g, deluxe.b)) > 0.99)
		return 1.0;
	vec3 d = deluxe * 2.0 - 1.0;
	vec3 share = max(vec3(dot(d, source_rnm_b0), dot(d, source_rnm_b1), dot(d, source_rnm_b2)), 0.0);
	vec3 w = bump;
	if (!ssbump)
	{
		w = w * 2.0 - 1.0;	// DX space, as the deluxemap: no green flip
		w = clamp(vec3(dot(w, source_rnm_b0), dot(w, source_rnm_b1), dot(w, source_rnm_b2)), 0.0, 1.0);
		w *= w;
		w /= max(dot(w, vec3(1.0)), 0.0001);
	}
	float total = dot(share, vec3(1.0));
	if (total < 0.01)
		return 1.0;
	return 3.0 * dot(w, share) / total;
}

// The reflection normal in (s, t, n) with Source's DX green flipped. An ssbump
// reflects off its three weights' sum (lightmappedgeneric_ps2_3_x.h:447).
vec3 SourceBumpNormal(vec4 texel, bool bumped, bool ssbump)
{
	if (!bumped)
		return vec3(0.0, 0.0, 1.0);
	if (ssbump)
	{
		vec3 n = normalize(source_rnm_b0 * texel.r + source_rnm_b1 * texel.g + source_rnm_b2 * texel.b);
		return vec3(n.x, -n.y, n.z);
	}
	return normalize(vec3(texel.r, 1.0 - texel.g, texel.b) - 0.5);
}
#endif
