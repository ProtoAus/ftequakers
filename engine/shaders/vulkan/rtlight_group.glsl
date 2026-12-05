!!samps diffuse normalmap specular upper lower
!!cvarf r_glsl_offsetmapping=0
!!cvarf gl_specular=0
!!cvarf r_glsl_offsetmapping_scale=0.04
!!permu BUMP
!!permu UPPERLOWER
!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false

#define SOURCE_LIGHT_GROUP
#include "sys/defs.h"

#define SOURCE_LIGHT_WIDTH 32 // keep in sync with VK_SOURCE_LIGHT_WIDTH
struct sourceLight
{
	vec4 positionRadius2;
	vec4 colourDiffuse;
	vec4 specular;
};
layout(std140, binding=1) uniform sourceLightGroup
{
	ivec4 header; // x: active light count
	sourceLight lights[SOURCE_LIGHT_WIDTH];
};

layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 eyevector;
// A light's position is constant across the primitive. Perspective
// interpolation commutes with its dot product, so carry three projected
// axes and the position-dependent term instead of one varying per light.
layout(location=2) varying vec3 tangentS;
layout(location=3) varying vec3 tangentT;
layout(location=4) varying vec3 tangentN;
layout(location=5) varying vec3 lightBias;

#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w,n,s,t);
	tc = v_texcoord;
	vec3 eye = e_eyepos - w;
#ifdef SOURCE_RT_WORLD_BASIS
	mat3 basis = mat3(m_model);
	vec3 lensq = vec3(dot(basis[0], basis[0]), dot(basis[1], basis[1]), dot(basis[2], basis[2]));
	n = normalize(basis * (n / max(lensq, vec3(1e-8))));
	s = normalize(basis * s);
	t = normalize(basis * t);
	w = basis * w;
	eye = basis * eye;
	tangentS = s;
	tangentT = t;
	tangentN = n;
#else
	mat3 inverseTranspose = transpose(mat3(m_modelinv));
	tangentS = inverseTranspose * s;
	tangentT = inverseTranspose * t;
	tangentN = inverseTranspose * n;
#endif
	lightBias = -vec3(dot(w,s), dot(w,t), dot(w,n));
	// P2184: always, for GL's P2171 term on Strata specular-only lights (SOURCEGROUP)
	eyevector = vec3(dot(eye,s), dot(eye,t), dot(eye,n));
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/fog.h"
#include "sys/offsetmapping.h"
#include "sys/strataspec.h"
void main()
{
	vec2 tcbase = OFFSETMAPPING ? offsetmap(s_normalmap, tc, eyevector) : tc;
	vec3 bases = vec3(texture2D(s_diffuse, tcbase));
	if (UPPERLOWER)
	{
		vec4 uc = texture2D(s_upper, tcbase);
		bases += uc.rgb*e_uppercolour*uc.a;
		vec4 lc = texture2D(s_lower, tcbase);
		bases += lc.rgb*e_lowercolour*lc.a;
	}
	vec3 bumps = BUMP ? normalize(vec3(texture2D(s_normalmap, tcbase)) - 0.5) : vec3(0.0,0.0,1.0);
	vec4 specs;
	vec3 eye = normalize(eyevector);
	if (SPECULAR)
		specs = texture2D(s_specular, tcbase);

	vec3 sum = vec3(0.0);
	for (int i = 0; i < header.x; ++i)
	{
		vec3 fromOrigin = lights[i].positionRadius2.xyz - m_model[3].xyz;
		vec3 light = vec3(dot(fromOrigin, tangentS), dot(fromOrigin, tangentT), dot(fromOrigin, tangentN)) + lightBias;
		float colorscale = max(1.0 - (dot(light, light)/lights[i].positionRadius2.w), 0.0);
		vec3 nl = normalize(light);
		vec3 diff = bases * (0.0 + lights[i].colourDiffuse.w * max(dot(bumps, nl), 0.0));
		if (lights[i].colourDiffuse.w == 0.0)	// P2184: a Strata specular-only light, as GL's P2171
			diff = vec3(lights[i].specular.x * StrataSpec(bumps, nl, eye));
		else if (SPECULAR)
		{
			vec3 halfdir = normalize(eye + nl);
			float spec = pow(max(dot(halfdir, bumps), 0.0), 32.0 * specs.a);
			diff += lights[i].specular.x * spec * specs.rgb;
		}
		sum += fog3additive(diff*colorscale*lights[i].colourDiffuse.rgb);
	}
	// The original ONE/ONE blend adds one alpha for every rasterized light.
	gl_FragColor = vec4(sum, float(header.x));
}
#endif
