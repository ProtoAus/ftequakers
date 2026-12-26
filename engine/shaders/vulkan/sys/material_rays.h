// P2674: only in *_mrq programs. Pipeline set 0 is the material, set 1
// belongs to the static world. Explicit LOD: hits diverge even in one quad.
#ifdef FRAGMENT_SHADER
struct RayTriangle
{
	vec4 uv[3];       // base.xy, lightmap.zw
	vec4 plane;       // unit normal, fraction reflected at a second bounce
	vec4 material;    // base, lightmap, terrain layer, packed vertex blend
};
layout(std430,set=1,binding=0) readonly buffer RayScene { RayTriangle triangles[]; };
layout(set=1,binding=1) uniform sampler2D rayImages[96];
#ifdef SOURCE_TINTS
#define SOURCE_MATERIAL_RAYS
layout(push_constant) uniform RaySettings { vec4 raySettings; vec4 m_tints[3]; };	// P2760: sys/source_tints.h
#else
layout(push_constant) uniform RaySettings { vec4 raySettings; };
#endif

vec4 RayIncident(vec3 origin, vec3 direction, bool through)
{
	if (!(dot(direction,direction) > 1e-12)) return vec4(0);
	vec3 dir = normalize(direction), sum = vec3(0);
	float firstDepth = 0.0, blend = 1.0;
	for (int i=0; i<2; ++i)
	{
		rayQueryEXT q;
		rayQueryInitializeEXT(q,toplevelaccel,gl_RayFlagsOpaqueEXT,0xff,origin,0.075,dir,65536.0);
		while (rayQueryProceedEXT(q)) {}
		if (rayQueryGetIntersectionTypeEXT(q,true) != gl_RayQueryCommittedIntersectionTriangleEXT)
			break;
		uint index = rayQueryGetIntersectionPrimitiveIndexEXT(q,true);
		vec4 m = triangles[index].material;
		// Sky and missing textures still stop rays: don't see through them.
		if (m.x < 0.0) break;
		float depth = rayQueryGetIntersectionTEXT(q,true);
		if (i == 0) firstDepth = depth;
		vec2 b = rayQueryGetIntersectionBarycentricsEXT(q,true);
		vec3 weights = vec3(1.0-b.x-b.y,b);
		vec4 uv = triangles[index].uv[0]*weights.x + triangles[index].uv[1]*weights.y + triangles[index].uv[2]*weights.z;
		vec3 base = textureLod(rayImages[nonuniformEXT(int(m.x))], uv.xy, 0.0).rgb;
		if (m.z >= 0.0)
		{
			vec3 alpha = unpackUnorm4x8(uint(m.w)).xyz;
			vec3 layer = textureLod(rayImages[nonuniformEXT(int(m.z))], uv.xy, 0.0).rgb;
			base = mix(base,layer,dot(weights,alpha));
		}
		vec3 light = vec3(1);
		if (m.y >= 0.0)
			light = textureLod(rayImages[nonuniformEXT(int(m.y))],uv.zw,0.0).rgb * raySettings.z;
		sum = mix(sum,base*light,blend);
		vec4 plane = triangles[index].plane;
		if (i != 0 || through || raySettings.y < 2.0 || plane.w <= 0.0) break;
		blend = plane.w;
		origin += dir*depth;
		dir = reflect(dir,plane.xyz);
	}
	if (firstDepth <= 0.0) return vec4(0);
	if (raySettings.w > 0.0)
		return vec4(through ? vec3(0,2,0) : vec3(2,0,0), firstDepth);
	return vec4(sum*(through ? 1.0 : raySettings.x), firstDepth);
}

vec3 RayEnvironment(vec3 surface, vec3 direction, vec3 fallback)
{
	vec4 hit = RayIncident(surface,direction,false);
	return hit.a > 0.0 ? hit.rgb : fallback;
}
#endif
