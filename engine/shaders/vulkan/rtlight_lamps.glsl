!!samps diffuse normalmap specular upper lower reflectmask reflectcube
!!cvarf r_glsl_offsetmapping=0
!!cvarf gl_specular=0
!!cvarf r_glsl_offsetmapping_scale=0.04
!!permu BUMP
!!permu UPPERLOWER
!!permu REFLECTCUBEMASK
!!permu FOG
!!permu SKELETAL
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false

// FTESurf Patch 2762: one additive draw for every unshadowed light_rt lamp that reaches a surface, and Strata's
// specular-only lights with them: what GL's vmt/vertexlit and vmt/lightmapped sum in their own pass (P2166, P2171,
// P2189), with rtlight_source's materials. vk_rt_lamps.h fills the table and each draw's list.
#define SOURCE_LIGHT_GROUP	// binding 1 is the table, not one light
#include "sys/defs.h"

#define LAMP_TEXELS 4096	// VK_LAMP_TEXELS
layout(std140, binding=1) uniform lamptable
{
	vec4 lamps[LAMP_TEXELS];	// 0, 1: the box the lights past the world's can reach; then the lamps, three each; then the others, four each
};
layout(push_constant) uniform lampdraw
{
	uvec4 lamp_head;	// lamps in this draw; the others' first texel, how many of them, how many of those reach the world
	uvec4 lamp_idx[7];	// 16 bits each: the lamps, then the others where the first texel has its top bit (else they are its first ones)
};
uint LampIdx(uint i)
{
	return (lamp_idx[i >> 3u][(i >> 1u) & 3u] >> ((i & 1u) * 16u)) & 0xffffu;
}

layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 wpos;
layout(location=2) varying vec3 wnorm;
layout(location=3) varying vec3 wtan_s;
layout(location=4) varying vec3 wtan_t;

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w,n,s,t);
	tc = v_texcoord;
	mat3 basis = mat3(m_model);
	vec3 lensq = vec3(dot(basis[0], basis[0]), dot(basis[1], basis[1]), dot(basis[2], basis[2]));
	wpos = (m_model * vec4(w, 1.0)).xyz;
	wnorm = normalize(basis * (n / max(lensq, vec3(1e-8))));
	wtan_s = normalize(basis * s);
	wtan_t = normalize(basis * t);
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
#include "sys/offsetmapping.h"
#include "sys/strataspec.h"

// P2189: Source's 1/(c + l*d + q*d^2), faded out over the last quarter of the radius (w: 4/r), where the light has it
float LampFalloff(float lin, float d2, vec4 a)
{
	if (a.x <= 0.0)
		return lin;
	float d = sqrt(d2);
	return clamp(4.0 - d * a.w, 0.0, 1.0) / max(a.x + d * (a.y + d * a.z), 1e-6);
}

void main()
{
	vec3 eye = normalize((m_model * vec4(e_eyepos, 1.0)).xyz - wpos);
	vec2 tcbase = OFFSETMAPPING ? offsetmap(s_normalmap, tc, vec3(dot(eye, wtan_s), dot(eye, wtan_t), dot(eye, wnorm))) : tc;
	vec3 bases = texture2D(s_diffuse, tcbase).rgb;
	if (UPPERLOWER)
	{
		vec4 uc = texture2D(s_upper, tcbase);
		bases += uc.rgb*e_uppercolour*uc.a;
		vec4 lc = texture2D(s_lower, tcbase);
		bases += lc.rgb*e_lowercolour*lc.a;
	}
	vec3 n = wnorm;
	if (BUMP)
	{
		vec3 b = normalize(texture2D(s_normalmap, tcbase).rgb - 0.5);
		n = b.x * wtan_s + b.y * wtan_t + b.z * wnorm;
	}
	float n2 = dot(n, n);
	n = n2 > 0.0 ? n * inversesqrt(n2) : vec3(0.0);
	vec4 specs = SPECULAR ? texture2D(s_specular, tcbase) : vec4(0.0);

	vec3 sum = vec3(0.0), all = vec3(0.0);
	for (uint i = 0u; i < lamp_head.x; ++i)
	{
		uint li = 2u + 3u * LampIdx(i);
		vec4 lp = lamps[li];
		vec3 delta = lp.xyz - wpos;
		float d2 = dot(delta, delta);
		if (d2 >= lp.w)
			continue;
		vec4 lc = lamps[li + 1u];	// w: the specular's share of the light
		vec3 light = lc.rgb * LampFalloff(1.0 - d2 / lp.w, d2, lamps[li + 2u]);
		vec3 nl = d2 > 0.0 ? delta * inversesqrt(d2) : vec3(0.0);
		vec3 lit = bases * max(dot(n, nl), 0.0);
		if (SPECULAR)
			lit += lc.w * pow(max(dot(normalize(eye + nl), n), 0.0), 32.0 * specs.a) * specs.rgb;
		sum += light * lit;
		all += light;
	}

	// Strata's specular-only lights: past the world's, only inside the box they can reach (GL's P2180)
	uint fills = lamp_head.z, first = lamp_head.y & 0x7fffffffu;
	bool listed = first != lamp_head.y;
	if (!listed && fills > lamp_head.w && (any(lessThan(wpos, lamps[0].xyz)) || any(greaterThan(wpos, lamps[1].xyz))))
		fills = lamp_head.w;
	for (uint i = 0u; i < fills; ++i)
	{
		uint fi = first + 4u * (listed ? LampIdx(lamp_head.x + i) : i);
		vec4 fp = lamps[fi];
		vec3 delta = fp.xyz - wpos;
		float d2 = dot(delta, delta);
		if (d2 >= fp.w || d2 <= 0.0)
			continue;
		vec4 fc = lamps[fi + 1u];	// w: a spot's 1/tan^2 of the half cone, 0 a point light
		vec3 nl = delta * inversesqrt(d2);
		float amt = LampFalloff(1.0 - d2 / fp.w, d2, lamps[fi + 3u]);
		if (fc.w > 0.0)
		{
			float c = -dot(nl, lamps[fi + 2u].xyz);
			amt = c > 0.0 ? amt * max(1.0 - (1.0 - c * c) / (c * c) * fc.w, 0.0) : 0.0;
		}
		if (amt > 0.0)
		{
			sum += fc.rgb * (amt * StrataSpec(n, nl, eye));	// (the light's strength is in its colour)
			all += fc.rgb * amt;
		}
	}
	if (REFLECTCUBEMASK)	// rtlight's: the reflection, once for each light
		sum += all * texture2D(s_reflectmask, tcbase).rgb * textureCube(s_reflectcube, reflect(-eye, n)).rgb;
	gl_FragColor = vec4(fog3additive(sum), 0.0);
}
#endif
