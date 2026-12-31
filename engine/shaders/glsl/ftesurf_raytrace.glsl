!!ver 130-450
!!samps scene=0 depth=1 tree=2 albedo=3 baked=4
!!samps =COMPOSITEGI transport=5

// FTESurf Patch 2589: mirror rays through the static world, not a screen-space march.
#include "sys/defs.h"
varying vec2 tc;
#ifdef VERTEX_SHADER
void main()
{
	tc = vec2(v_texcoord.x, 1.0 - v_texcoord.y);
	gl_Position = ftetransform();
}
#endif
// The GL material variant includes the library from this guard on.
#ifdef FTE_MATERIAL_RAYS
uniform sampler2D s_tree, s_albedo, s_baked;
#endif
#ifdef FRAGMENT_SHADER
vec4 readTree(int i)
{
	return texelFetch(s_tree, ivec2(i & 2047, i >> 11), 0);
}

// Ray_Pack: boxes first, three geometry texels per triangle, then five
// shading texels per triangle. The hit is a triangle ordinal, not a texel.
vec4 readHit(int hit, int field)
{
	if (field < 3)
		return readTree(int(readTree(5).z) + 3*hit + field);
	return readTree(int(readTree(30).w) + 5*hit + field-3);
}

// Threaded preorder. The first hit is sufficient for a finite visibility
// query; keep strict nearest-hit and original tie order for everything else.
int walkRay(vec3 pos, vec3 dir, inout float farT, int end, out vec3 normal, out vec2 bary, bool anyHit)
{
	vec3 inv = mix(vec3(1e20), 1.0 / dir, greaterThan(abs(dir), vec3(1e-20)));
	int best = -1, node = 198;
	for (int walk = 0; node < end && walk < 4096; walk++)
	{
		vec4 lo = readTree(node), hi = readTree(node+1);
		vec3 a = (lo.xyz - pos)*inv, b = (hi.xyz - pos)*inv;
		vec3 near3 = min(a,b), far3 = max(a,b);
		float entry = max(max(near3.x, near3.y), max(0.0, near3.z));
		float exitT = min(min(far3.x, far3.y), min(farT, far3.z));
		bool miss = entry > exitT;
		node = miss ? int(lo.w) : node+2;
		if (miss || hi.w == 0.0)
			continue;
		int key = int(hi.w)-1;
		int first = key >> 2;
		for (int i = first; i <= first + (key & 3); i++)
		{
			int at = end + 3*i;
			vec3 e1 = readTree(at+1).xyz, e2 = readTree(at+2).xyz;
			vec3 p = cross(dir, e2);
			float det = dot(e1,p);
			if (abs(det) < 1e-7)
				continue;
			vec3 t = pos - readTree(at).xyz;
			vec3 q = cross(t,e1);
			vec2 uv = vec2(dot(t,p),dot(dir,q)) / det;
			float d = dot(e2,q) / det;
			if (min(uv.x,uv.y) >= -0.00001 && uv.x + uv.y <= 1.00001 && d > 0.003 && d < farT)
			{
				if (anyHit)
					return i;
				best = i;
				farT = d;
				bary = uv;
				normal = cross(e1,e2) * sign(det);
			}
		}
	}
	if (best >= 0)
		normal = normalize(normal);
	return node < end ? -2 : best; // exhausted walks are not proof of visibility
}

int traceRay(vec3 pos, vec3 dir, inout float farT, int end, out vec3 normal, out vec2 bary)
{
	return walkRay(pos,dir,farT,end,normal,bary,false);
}

bool unblocked(vec3 pos, vec3 dir, float reach, int end)
{
	vec3 unused;
	vec2 uv;
	return walkRay(pos,dir,reach,end,unused,uv,true) == -1;
}

vec4 tile(sampler2D atlas, float index, float side, vec2 uv)
{
	vec2 border = 0.5 * side / vec2(textureSize(atlas,0));
	vec2 origin = vec2(mod(index, side), floor(index/side));
	return textureLod(atlas, (origin + clamp(uv,border,1.0-border))/side, 0.0);
}

// gl_warp's vec_to_st / skytexorder, including half-height Source faces.
vec3 sky(vec3 d, float side, vec3 fallback)
{
	vec3 a = abs(d);
	int face;
	vec2 uv;
	if (a.x >= max(a.y,a.z))
	{
		face = d.x > 0.0 ? 0 : 2;
		uv = vec2(-d.y*sign(d.x), -d.z)/a.x;
	}
	else if (a.y >= a.z)
	{
		face = d.y > 0.0 ? 1 : 3;
		uv = vec2(d.x*sign(d.y), -d.z)/a.y;
	}
	else
	{
		face = d.z > 0.0 ? 4 : 5;
		uv = vec2(-d.y, d.x*sign(d.z))/a.z;
	}
	vec4 info = readTree(6+face/2);
	vec2 id = (face%2 == 0) ? info.xy : info.zw;
	uv = (0.5 + 0.5*uv)*vec2(1.0,id.y);
	return id.x < 0.0 ? fallback : tile(s_albedo, id.x, side, uv).rgb;
}

// P2595: bumped walls as vmt/lightmapped lights them, blended ground as vmt/transition shapes it (P3044: sys/surf_layers.h).
// UV derivatives here are triangle edges, not neighbouring pixels (which can hit another room).
//surf text begin: surf_layer_edge surf_three_parts surf_three_normal surf_three_light
#ifndef GOT_surfl_BIG
#define GOT_surfl_BIG
// Upper limit for inputs, so that products of them stay finite.
const float surfl_BIG = 1e15;
#endif
#ifndef GOT_surfl_TINY
#define GOT_surfl_TINY
// Sums of squares or products below this count as zero.
const float surfl_TINY = 1e-30;
#endif
#ifndef GOT_surfl_STEP
#define GOT_surfl_STEP
// Narrowest border between two layers. A power of two, so 1 - step is exact.
const float surfl_STEP = 1.0 / 4096.0;
#endif
#ifndef GOT_surfl_DIRS
#define GOT_surfl_DIRS
// The three light directions in wall space, one per column.
// They are unit length and at right angles, each with z = 1/sqrt(3).
const mat3 surfl_DIRS = mat3(
    vec3( 0.81649658,  0.0,        0.57735027),
    vec3(-0.40824829,  0.70710678, 0.57735027),
    vec3(-0.40824829, -0.70710678, 0.57735027));
#endif
#ifndef GOT_surfl_sum
#define GOT_surfl_sum
float surfl_sum(vec3 v)
{
    return v.x + v.y + v.z;
}
#endif
#ifndef GOT_surf_layer_edge
#define GOT_surf_layer_edge
// Share of the second ground layer.
float surf_layer_edge(float amount, vec2 guide)
{
    // The soft zone is cut off at 0 and 1, so the end values of amount
    // always give one pure layer. It never gets narrower than one step.
    float lo = clamp(guide.y - guide.x, 0.0, 1.0 - surfl_STEP);
    float hi = min(max(guide.y + guide.x, lo + surfl_STEP), 1.0);

    float t = clamp((amount - lo) / (hi - lo), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t); // flat at both ends, so no crease
}
#endif
#ifndef GOT_surf_three_parts
#define GOT_surf_three_parts
// How much a point with normal n takes from each of the three lights.
vec3 surf_three_parts(vec3 n)
{
    // Vector times matrix: one dot product per light direction.
    vec3 c = clamp(n * surfl_DIRS, 0.0, 1.0);
    return c * c;
}
#endif
#ifndef GOT_surf_three_normal
#define GOT_surf_three_normal
// Direction in which a point with these parts looks.
vec3 surf_three_normal(vec3 parts)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    // The directions are at right angles, so the sum is as long as p.
    float len2 = dot(p, p);
    return len2 > surfl_TINY ? (surfl_DIRS * p) * inversesqrt(len2)
                             : vec3(0.0, 0.0, 1.0);
}
#endif
#ifndef GOT_surf_three_light
#define GOT_surf_three_light
// Factor from the average of the three stored lights to the light here.
float surf_three_light(vec3 parts, vec3 stored, bool even)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    vec3 s = clamp(stored, 0.0, surfl_BIG);
    float psum = surfl_sum(p);

    // Light here = dot(p, s), divided by the sum of the parts if even.
    // Average    = sum(s) / 3.
    float below = surfl_sum(s) * (even ? psum : 1.0);
    if (below > surfl_TINY)
        return 3.0 * dot(p, s) / below;

    // Nothing to compare: act as if the three lights (or parts) were equal.
    return even ? 1.0 : psum;
}
#endif
//surf text end
vec4 hitUV(int i, vec2 b)
{
	return readHit(i,3)*(1.0-b.x-b.y) + readHit(i,4)*b.x + readHit(i,5)*b.y;
}

vec4 bumpTile(vec4 mat, vec2 uv, float side)
{
	return mat.x < 0.0 ? vec4(0.5,0.5,1.0,1.0) : tile(s_albedo,mat.x,side,fract(uv));
}

vec3 bend(int i, vec3 n, vec3 bump, bool ssbump, float strength)
{
	vec2 a = readHit(i,4).xy - readHit(i,3).xy;
	vec2 b = readHit(i,5).xy - readHit(i,3).xy;
	float det = a.x*b.y-b.x*a.y;
	if (abs(det) < 1e-10)
		return n;
	vec3 e = readHit(i,1).xyz, f = readHit(i,2).xyz;
	vec3 s = normalize((e*b.y-f*a.y)*sign(det));
	vec3 t = normalize((f*a.x-e*b.x)*sign(det));
	// t follows increasing texture V (down), so DX green already points along t.
	vec3 m = ssbump ? surfl_DIRS*bump : bump*2.0-1.0;
	return normalize(n + strength*(s*m.x+t*m.y));
}

float finish(int i, vec4 mat, vec2 uv, float normalAlpha, float side)
{
	float mask = 1.0, base = readHit(i,0).w;
	if (mat.z >= 0.0)
		mask = tile(s_albedo,mat.z,side,fract(uv)).r;
	else if (mat.z == -2.0 && base >= 0.0)
		mask = 1.0-tile(s_albedo,base,side,fract(uv)).a;
	else if (mat.z == -3.0)
		mask = normalAlpha;
	return clamp(readHit(i,2).w*mask,0.0,1.0);
}

// Mirror the VMT's two base maps and $seamless_scale projection. At a
// secondary hit the triangle supplies the plane, not screen derivatives.
vec3 rayBase(float index, float side, vec2 uv, vec3 coord, vec3 weights)
{
	if (weights.x < 0.0)
		return tile(s_albedo,index,side,fract(uv)).rgb;
	return weights.x*tile(s_albedo,index,side,fract(coord.zy)).rgb
	     + weights.y*tile(s_albedo,index,side,fract(coord.xz)).rgb
	     + weights.z*tile(s_albedo,index,side,fract(coord.xy)).rgb;
}

vec3 hitAlbedo(int hit, vec2 b, vec2 uv, float side)
{
	vec4 terrain = readHit(hit,7);
	vec3 coord = vec3(0.0), weights = vec3(-1.0);
	if (terrain.x != 0.0)
	{
		vec3 e = readHit(hit,1).xyz, f = readHit(hit,2).xyz;
		coord = (readHit(hit,0).xyz + b.x*e + b.y*f)*terrain.x;
		vec3 normal = normalize(cross(e,f));
		weights = normal*normal;
	}
	vec3 base = rayBase(readHit(hit,0).w,side,uv,coord,weights);
	if (terrain.y < 0.0)
		return base;
	ivec3 alpha = (ivec3(int(terrain.w)) >> ivec3(0,8,16)) & 255;
	float blend = dot(vec3(1.0-b.x-b.y,b),vec3(alpha))/255.0;
	if (terrain.z >= 0.0)
	{
		blend = surf_layer_edge(blend,tile(s_albedo,terrain.z,side,fract(uv)).rg);
	}
	return mix(base,rayBase(terrain.y,side,uv,coord,weights),blend);
}

// Baked direct and indirect lighting, plus the directional response of the
// first light style when the map has both a bump texture and a deluxe page.
vec3 shade(int hit, vec2 b, vec2 sides, float scale, bool bumps)
{
	vec4 uv = hitUV(hit,b), mat = readHit(hit,6);
	float base = readHit(hit,0).w, page = readHit(hit,1).w;
	vec3 colour = base < 0.0 ? vec3(0.45) : hitAlbedo(hit,b,uv.xy,sides.x);
	if (page < 0.0)
		return colour;
	colour *= tile(s_baked,page,sides.y,uv.zw).rgb*scale;
	if (bumps && mat.y >= 0.0)
	{
		vec3 stored = max((tile(s_baked,mat.y,sides.y,uv.zw).rgb*2.0-1.0)*surfl_DIRS,vec3(0.0));
		vec3 bump = bumpTile(mat,uv.xy,sides.x).rgb;
		bool even = mat.w == 0.0;	// a normal map, not an ssbump
		if (dot(stored,vec3(1.0)) >= 0.01)
			colour *= pow(surf_three_light(even ? surf_three_parts(bump*2.0-1.0) : bump,stored,even),1.0/2.2);
	}
	return colour;
}

// Match sys/fog.h. Evaluate the entire broken path, not just the distance
// from the camera to the mirror. The raster colour already includes its fog.
float haze(float distanceFog, vec4 fog, float alpha)
{
	if (fog.z == 0.0)
		return 0.0;
	float f;
	if (fog.z >= 3.0)
		f = clamp((distanceFog-fog.x)/max(0.001,fog.y-fog.x),0.0,1.0);
	else
	{
		float z = max(distanceFog*fog.y-fog.x,0.0);
		f = 1.0-exp(fog.z == 2.0 ? -z*z : -z);
	}
	f *= clamp(alpha,0.0,1.0);
	return fog.z == 4.0 ? f*f : f;
}

#ifdef FTE_MATERIAL_RAYS
// Replace incident radiance, not the finished pixel. The caller still owns
// the normal, masks, tint, Fresnel, exposure and eye-to-surface fog. An
// unshaded hit or an exhausted tree walk is not a black reflection.
vec4 freshReflection(vec3 origin, vec3 direction)
{
	vec4 settings = readTree(4), atlas = readTree(5), options = readTree(11);
	vec4 mist = readTree(9), fog = readTree(10);
	if (dot(direction,direction) < 1e-10)
		return vec4(0.0);
	vec3 dir = normalize(direction);
	vec3 pos = origin + dir*0.06;
	vec4 result = vec4(0.0);
	float weight = 1.0, path = 0.0;
	for (int bounce = 0; bounce < int(settings.z); bounce++)
	{
		float d = 65536.0;
		vec3 n;
		vec2 bary;
		int surface = traceRay(pos,dir,d,int(atlas.z),n,bary);
		if (surface < 0 || readHit(surface,0).w == -1.0)
			break;
		bool isSky = readHit(surface,0).w == -2.0;
		vec3 next = isSky ? sky(dir,atlas.x,vec3(-1.0))*readTree(29).w : shade(surface,bary,atlas.xy,settings.w,options.x > 0.0);
		if (next.r < 0.0)
			break;
		path += d;
		float f = haze(path,fog,mist.w);
		vec3 colour = mix(next,mist.rgb,f);
		if (fog.z == 4.0)
			colour = pow(mix(pow(max(next,vec3(0)),vec3(2.2)),pow(max(mist.rgb,vec3(0)),vec3(2.2)),f),vec3(1.0/2.2));
		result = vec4(mix(result.rgb,colour*settings.y,weight),1.0);
		if (isSky || f >= 1.0 || bounce+1 >= int(settings.z))
			break;
		// Only another polished material can send the ray on again.
		vec4 mat = readHit(surface,6);
		vec2 uv = hitUV(surface,bary).xy;
		vec4 bump = bumpTile(mat,uv,atlas.x);
		weight = finish(surface,mat,uv,bump.a,atlas.x);
		if (weight <= 0.0)
			break;
		vec3 normal = options.x > 0.0 && mat.x >= 0.0 ? bend(surface,n,bump.rgb,mat.w > 0.0,0.32) : n;
		pos += dir*d + n*0.04;
		vec3 reflected = reflect(dir,normal);
		dir = dot(reflected,n) > 0.001 ? reflected : reflect(dir,n);
	}
	return result;
}

vec4 freshTransmission(vec3 origin, vec3 dir, bool entering);

#ifdef FTE_TEMPORAL_RAYS
// Only enabled for world shaders without discard or gl_FragDepth. Early
// tests keep hidden fragments from tracing and occupying a history slot.
layout(early_fragment_tests) in;
struct RayRecord
{
	uint stamp;
	uint depthTag; // positive forward depth; low four mantissa bits hold kind and age
	uint direction;
	uint rg;
	uint ba; // reflection validity or transmitted distance, not framebuffer alpha
};
layout(std430,binding=0) readonly buffer PrevRays { RayRecord previousRay[]; };
layout(std430,binding=1) buffer NextRays { RayRecord nextRay[]; };

// Preserve the original traced direction through skips, not the last
// frame's direction: many small turns must not bypass the cone check.
vec2 foldRay(vec2 p)
{
	return (1.0-abs(p.yx))*mix(vec2(-1),vec2(1),greaterThanEqual(p,vec2(0)));
}
uint packRay(vec3 d)
{
	vec2 p = d.xy/dot(abs(d),vec3(1));
	return packSnorm2x16(d.z < 0.0 ? foldRay(p) : p);
}
vec3 unpackRay(uint bits)
{
	vec2 p = unpackSnorm2x16(bits);
	vec3 d = vec3(p,1.0-abs(p.x)-abs(p.y));
	if (d.z < 0.0) d.xy = foldRay(p);
	return normalize(d);
}

// Reproject the actual world surface, not the reflection hit or a moving
// screen capture. Missing, uncovered and mismatched samples always retrace.
bool rayHistory(vec3 origin, vec3 dir, uint kind, ivec2 size, uint stamp, float cone,
	out vec4 colour, out uint age, out uint packedDir)
{
	vec3 dp = origin-readTree(192).xyz;
	vec4 right = readTree(193), up = readTree(194);
	float depth = dot(dp,readTree(195).xyz);
	if (!(depth > 0.0)) return false;
	vec2 ndc = vec2(dot(dp,right.xyz),dot(dp,up.xyz))/depth - vec2(right.w,up.w);
	vec2 pixel = (ndc*0.5+0.5)*vec2(size);
	if (!all(greaterThanEqual(pixel,vec2(0))) || !all(lessThan(pixel,vec2(size)))) return false;
	ivec2 p = ivec2(pixel);
	int slot = (p.x+p.y*size.x)*2 + int(kind>>1u);
	RayRecord r = previousRay[slot];
	float oldDepth = uintBitsToFloat(r.depthTag & ~15u);
	if (r.stamp != stamp-1u || (r.depthTag & 3u) != kind ||
		abs(oldDepth-depth) > max(0.08,0.002*depth) || dot(dir,unpackRay(r.direction)) < cone)
		return false;
	colour = vec4(unpackHalf2x16(r.rg),unpackHalf2x16(r.ba));
	age = (r.depthTag >> 2u) & 3u;
	packedDir = r.direction;
	return true;
}

vec4 temporalRay(vec3 origin, vec3 direction, uint kind)
{
	if (!(dot(direction,direction) > 1e-10)) return vec4(0);
	vec3 dir = normalize(direction);
	vec4 schedule = readTree(191), tuning = readTree(196);
	ivec2 size = ivec2(schedule.xy), p = ivec2(gl_FragCoord.xy);
	uint stamp = uint(schedule.z), period = uint(schedule.w);
	bool inside = all(greaterThanEqual(p,ivec2(0))) && all(lessThan(p,size));
	vec4 old = vec4(0), result;
	uint age = 0u, packedDir = 0u;
	bool valid = inside && period > 0u && rayHistory(origin,dir,kind,size,stamp,tuning.y,old,age,packedDir);
	// Keep adjacent lanes together during the long tree walk. Alternate
	// diagonal tiles at half rate, all four phases at quarter rate. Age
	// also caps reuse when camera motion carries a sample between tiles.
	uvec2 tile = uvec2(p) >> 3u;
	uint phase = ((tile.x^tile.y)&1u) + 2u*(tile.y&1u);
	bool reuse = valid && age+1u < period && ((phase^stamp)&(period-1u)) != 0u;
	if (reuse)
	{
		result = old;
		age++;
	}
	else
	{
		result = kind < 2u ? freshReflection(origin,direction) : freshTransmission(origin,direction,kind==2u);
		// Never mix in a miss or stale refraction distance. Bound the old
		// contribution at contrast edges even when directions still agree.
		if (valid && result.a > 0.0 && old.a > 0.0 && abs(result.a-old.a) <= result.a*0.02)
		{
			vec3 extent = 0.02+0.15*abs(result.rgb);
			result.rgb += tuning.x*clamp(old.rgb-result.rgb,-extent,extent);
		}
		packedDir = packRay(dir);
		age = 0u;
	}
	float depth = dot(origin-readTree(0).xyz,readTree(3).xyz);
	if (inside && depth > 0.0 && all(lessThanEqual(abs(result),vec4(65504))))
	{
		int slot = (p.x+p.y*size.x)*2 + int(kind>>1u);
		// Multiple surfaces or MSAA invocations may share one pixel. Only
		// one may write the payload. No reader until next frame's barrier.
		if (atomicExchange(nextRay[slot].stamp,stamp) != stamp)
		{
			nextRay[slot].depthTag = (floatBitsToUint(depth)&~15u) | (age<<2u) | kind;
			nextRay[slot].direction = packedDir;
			nextRay[slot].rg = packHalf2x16(result.rg);
			nextRay[slot].ba = packHalf2x16(result.ba);
		}
	}
	if (tuning.z > 0.0)
		return vec4(reuse ? vec3(0,2,0) : vec3(2,0,0),max(1.0,result.a));
	return result;
}
#endif

vec4 traceReflection(vec3 origin, vec3 direction)
{
#ifdef FTE_TEMPORAL_RAYS
#ifdef FTE_WATER_RAYS
	return temporalRay(origin,direction,1u);
#else
	return temporalRay(origin,direction,0u);
#endif
#else
	return freshReflection(origin,direction);
#endif
}

vec4 traceTransmission(vec3 origin, vec3 direction, bool entering)
{
#ifdef FTE_TEMPORAL_RAYS
	return temporalRay(origin,direction,entering ? 2u : 3u);
#else
	return freshTransmission(origin,direction,entering);
#endif
}

vec3 materialReflection(vec3 origin, vec3 direction, vec3 fallback)
{
#ifdef FTE_WATER_RAYS
	// Water calls this for the cheap LOD leg, then traceReflection with
	// a different normal for the live leg. Reserve the slot for live water.
	vec4 hit = freshReflection(origin,direction);
#else
	vec4 hit = traceReflection(origin,direction);
#endif
	return hit.a > 0.0 ? hit.rgb : fallback;
}

// ENVBUILT compensates for an unbuilt probe, never for a live hit.
vec3 materialEnvironment(vec3 origin, vec3 direction, vec3 fallback, inout float probeScale)
{
	vec4 hit = traceReflection(origin,direction);
	if (hit.a <= 0.0)
		return fallback;
	probeScale = 1.0;
	// Atlas lighting and fog are exposed. The Source envmap calculation
	// expects unexposed RGB and applies the view's scale after the tint.
	return hit.rgb / readTree(29).w;
}

// The water shader applies its own absorption using this path length.
// Do not scale transmission by the specular strength or fog it twice.
vec4 freshTransmission(vec3 origin, vec3 dir, bool entering)
{
	vec4 atlas = readTree(5);
	float d = 65536.0;
	vec3 n;
	vec2 bary;
	int surface = traceRay(origin+dir*0.06,dir,d,int(atlas.z),n,bary);
	if (surface < 0 || readHit(surface,0).w == -1.0)
		return vec4(0.0);
	if (readHit(surface,0).w == -2.0)
	{
		if (entering)
			return vec4(0.0);
		vec3 c = sky(dir,atlas.x,vec3(-1.0));
		return c.r < 0.0 ? vec4(0.0) : vec4(c*readTree(29).w,d);
	}
	return vec4(shade(surface,bary,atlas.xy,readTree(4).w,readTree(11).x > 0.0),d+0.06);
}
#else
// P2603: transport is evaluated at one third resolution on each axis.
// Use the same camera reconstruction and atlas shading as the mirror pass.
#if defined(TRACEGI) || defined(COMPOSITEGI)
const float mediumDensity = 0.000105;
const float mediumRange = 2400.0;
vec3 viewVector(vec2 uv, vec4 right, vec4 up, vec4 forward)
{
	vec2 ndc = uv*2.0-1.0+vec2(right.w,up.w);
	return forward.xyz+right.xyz*ndc.x+up.xyz*ndc.y;
}
#endif

//model_lamps.h begin (P3040: a copy of engine/shaders/vulkan/sys/model_lamps.h, tools/test_model_lamps.py compares them)
// model_lamps.h: the light of a few lamps and of six-sided ambient light on a model.
// GLSL text with functions only; the OpenGL and the Vulkan renderer both include it.
//
// Written from a description (clean room, 29 Dec 2026).
//
// This program is free software; you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version. It comes WITHOUT ANY WARRANTY; see the license.
//
// Units: map units, world space, linear light with 1.0 = full white and no upper limit.
//
// A lamp is four vec4, made by the caller:
//   a: rgb colour; w kind: 0 = all directions, 1 = cone, 2 = sun
//   b: xyz place; w cone power
//   c: xyz the way the lamp shines, unit length; w cosine of the outer cone edge
//   d: xyz the distance numbers k0 k1 k2; w 1 / (cosine of inner edge - cosine of outer edge)
// All 16 numbers 0 means no lamp.
//
// Many tests below are written as !(x > 0.0) and not as x <= 0.0: a broken number (NaN) fails
// every comparison, so this form sends it to the safe answer too.

#ifndef MODEL_LAMPS_H
#define MODEL_LAMPS_H

// Unit vector along v, or 0 0 0 if v has no length.
// The largest part is divided out first, because the square of a long distance does not fit into
// the small floats that some phones use in pixel shaders.
vec3 ModelLight_Direction (vec3 v)
{
	float big = max(max(abs(v.x), abs(v.y)), abs(v.z));

	if (!(big > 1.0e-30))
		return vec3(0.0);
	v /= big;
	return v / length(v);
}

// One colour from linear light to its display value.
float ModelLight_DisplayOne (float l)
{
	if (!(l > 0.0))
		return 0.0;
	if (l <= 0.0031308)
		return 12.92 * l;
	return 1.055 * pow(l, 1.0 / 2.4) - 0.055;
}

// Ambient light from six sides. The squares of a unit normal add up to 1, so the result is a true
// blend of the three sides the normal looks at and never brighter than the brightest of them.
vec3 ModelLight_Ambient (vec3 px, vec3 nx, vec3 py, vec3 ny, vec3 pz, vec3 nz, vec3 n)
{
	vec3 part = n * n;
	vec3 light = part.x * ((n.x >= 0.0) ? px : nx);

	light += part.y * ((n.y >= 0.0) ? py : ny);
	light += part.z * ((n.z >= 0.0) ? pz : nz);
	return max(light, vec3(0.0));
}

// How much of the lamp arrives at p, without the facing of the surface.
// Meant for the corners of the triangles, also when the model has a normal map.
float ModelLight_Reach (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p)
{
	vec3 way = p - b.xyz;
	float dist;
	float sum;
	float base;
	float x;

	// The sun comes first: it has no place, so its distance numbers must not be able to switch it off.
	if (a.w > 1.5)
		return 1.0;

	// Nested form of k0 + k1 * D + k2 * D * D. It never squares D alone, so a far lamp with k2 = 0
	// does not run out of the number range.
	dist = length(way);
	sum = d.x + dist * (d.y + dist * d.z);

	// This is also where an empty lamp (all numbers 0) ends.
	if (!(sum > 0.0))
		return 0.0;

	// Very close to a lamp with k0 = 0 the sum can be so small that 1 / sum is no longer a number.
	base = 1.0 / max(sum, 1.0e-20);

	if (a.w < 0.5)
		return base;

	x = (dot(c.xyz, ModelLight_Direction(way)) - c.w) * d.w;
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);

	// x is above 0 here, so the power is always defined.
	return base * min(pow(x, max(b.w, 0.0)), 1.0);
}

// How the surface looks at the lamp.
// Meant for the corners without a normal map and for every pixel with one.
float ModelLight_Facing (vec4 a, vec4 b, vec4 c, vec3 p, vec3 n, bool soft)
{
	vec3 t;
	float x;

	if (a.w > 1.5)
		t = -c.xyz;
	else
		t = ModelLight_Direction(b.xyz - p);

	// t is either a unit vector or nothing. Without a direction the soft curve would still give a
	// quarter of the light, so this case has to leave early.
	if (dot(t, t) < 0.5)
		return 0.0;

	x = dot(n, t);
	if (soft)
		x = x * 0.5 + 0.5;

	// Cut before squaring: a value below 0 would come back as light on the far side.
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);
	return soft ? x * x : x;
}

// The whole light of one lamp, for models without a normal map. The caller adds up all lamps and
// the ambient light and blends the sum over the triangle.
vec3 ModelLight_Lamp (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p, vec3 n, bool soft)
{
	// The upper end is far above any real lamp. It only makes sure that the colour times the largest
	// possible reach, added up over four lamps, still fits into a float.
	vec3 colour = clamp(a.rgb, 0.0, 1.0e15);

	return colour * (ModelLight_Reach(a, b, c, d, p) * ModelLight_Facing(a, b, c, p, n, soft));
}

// Linear light to display values, sRGB standard curve. Light above 1 stays on the curve, so the
// caller decides what to do with it.
vec3 ModelLight_Display (vec3 l)
{
	return vec3(ModelLight_DisplayOne(l.r), ModelLight_DisplayOne(l.g), ModelLight_DisplayOne(l.b));
}

#endif // MODEL_LAMPS_H
//model_lamps.h end

// Source has already baked the diffuse light. Only add the broad specular
// response and a single scattering sample near the closest point on the
// visible camera segment. The lamps are entity_t::srclight's, copied from it.
// This is the light of the one at texel i that arrives at p, rolled off so
// that a near lamp does not blow out.
vec3 lampEnergy(int i, vec3 p)
{
	vec4 light = readTree(i);
	vec3 energy = max(light.rgb*ModelLight_Reach(light,readTree(i+1),readTree(i+2),readTree(i+3),p),vec3(0.0));
	return energy/(1.0+energy);
}

#ifdef TRACEGI
// Fixed low-discrepancy hemispheres: no previous camera, random frame seed
// or progressive history to smear a cut. Cosine sampling cancels N.L / pi.
float rotation(vec2 pixel)
{
	return fract(52.982 * fract(dot(pixel,vec2(0.06711056,0.00583715))));
}

vec3 diffuseBounce(vec3 p, vec3 n, vec4 layoutInfo, float scale, int samples, bool bumps)
{
	vec3 tangent = normalize(cross(n,abs(n.z) > 0.9 ? vec3(0,1,0) : vec3(0,0,1)));
	vec3 bitangent = cross(n,tangent);
	vec3 sum = vec3(0.0);
	float angle = 6.2831853*rotation(gl_FragCoord.xy);
	for (int s=0; s<samples; s++)
	{
		float r2 = (float(s)+0.5)/float(samples);
		float phi = angle + 2.3999632*float(s);
		vec3 ray = n*sqrt(1.0-r2)+(tangent*cos(phi)+bitangent*sin(phi))*sqrt(r2);
		vec3 other;
		vec2 bary;
		float reach = 1400.0;
		int hit = traceRay(p,ray,reach,int(layoutInfo.z),other,bary);
		if (hit < 0)
			continue;
		float base = readHit(hit,0).w;
		if (base == -1.0)
			continue;
		vec3 radiance = base == -2.0 ? sky(ray,layoutInfo.x,vec3(0)) : shade(hit,bary,layoutInfo.xy,scale,bumps);
		// Limit the extra bounce to nearby surfaces. Source lightmaps already
		// contain the long-range ambient; don't count it again at every hit.
		float local = 1.0-smoothstep(96.0,1400.0,reach);
		sum += min(radiance*radiance,vec3(1.5))*local;
	}
	return sum/float(samples);
}

// Single scattering in a finite homogeneous medium. Stratify in angle around
// each lamp to concentrate shadow rays where the inverse-square term peaks.
// Integrate the actual interval in world units, including both transmittances.
vec3 volumeLight(vec3 eye, vec3 dir, float limit, vec4 options, vec4 layoutInfo, float scale)
{
	int end = int(layoutInfo.z);
	float density = mediumDensity*options.y;
	int steps = int(options.z*0.5)+2;
	float jitter = 0.15+0.70*rotation(gl_FragCoord.xy);
	vec3 sum = vec3(0.0);
	// Ambient in-scattering: sample the actual radiance arriving from the
	// walls at stratified distances. A point light baked into them is not
	// an emitter floating in the room. Uniform directions for isotropic fog.
	float integral = 1.0-exp(-density*limit);
	float phi = 6.2831853*rotation(gl_FragCoord.yx);
	for (int s=0; s<steps; s++)
	{
		float u = (float(s)+jitter)/float(steps);
		float t = -log(1.0-integral*u)/max(density,1e-8);
		float z = 2.0*fract(0.75487767*float(s)+jitter)-1.0;
		float r = sqrt(max(0.0,1.0-z*z));
		vec3 ray = vec3(r*cos(phi),r*sin(phi),z);
		phi += 2.3999632;
		float reach = 4096.0;
		vec3 other;
		vec2 bary;
		int hit = traceRay(eye+dir*t,ray,reach,end,other,bary);
		if (hit < 0 || readHit(hit,0).w == -1.0)
			continue;
		vec3 light = readHit(hit,0).w == -2.0 ? sky(ray,layoutInfo.x,vec3(0)) : shade(hit,bary,layoutInfo.xy,scale,false);
		sum += min(light*light,vec3(0.65))*(integral*exp(-density*reach)/float(steps));
	}
	vec3 sun = max(readTree(29).xyz,vec3(0.0));
	for (int k=-1; k<int(options.w); k++)
	{
		bool distant = k < 0;
		vec3 sunDir = readTree(30).xyz;
		if (distant && (dot(sun,sun) <= 0.0 || dot(sunDir,sunDir) < 0.01))
			continue;
		int i = 31+5*k;
		float visibility = distant ? 1.0 : smoothstep(0.0,0.8,readTree(i+4).x);
		vec3 source = distant ? normalize(sunDir) : readTree(i+1).xyz-eye;
		float centre = dot(source,dir);
		float radius = max(96.0,length(source-centre*dir));
		float a = atan(-centre/radius), b = atan((limit-centre)/radius);
		float start = 0.0;
		for (int s=0; s<steps; s++)
		{
			float q = float(s+1)/float(steps);
			float stop = distant ? q*limit : clamp(centre+radius*tan(mix(a,b,q)),start,limit);
			float t = mix(start,stop,jitter);
			float optical = exp(-density*start)-exp(-density*stop);
			start = stop;
			vec3 toLight = distant ? source : source-t*dir;
			float dist = distant ? 0.0 : length(toLight);
			vec3 ld = distant ? source : toLight/max(dist,0.001);
			vec3 energy = distant ? sun/(1.0+sun) : lampEnergy(i,eye+t*dir);
			// Forward-scattering Henyey-Greenstein lobe, g = 0.45.
			float phase = 0.7975*pow(max(0.3025,1.2025-0.9*dot(ld,dir)),-1.5);
			// Do not flash the screen on a flight directly through a BSP point
			// emitter. Soften its near-field core and fade the first few metres.
			float core = distant ? 1.0 : mix(0.28,1.0,smoothstep(0.0,104.0,dist));
			float nearFade = smoothstep(12.0,168.0,t);
			vec3 contribution = energy*(visibility*optical*phase*exp(-density*dist)*nearFade*core);
			if (max(max(contribution.r,contribution.g),contribution.b) < 0.000002)
				continue;
			vec3 other;
			vec2 bary;
			float reach = distant ? 65536.0 : dist-0.1;
			int hit = walkRay(eye+dir*t,ld,reach,end,other,bary,!distant);
			if ((!distant && hit == -1) || (distant && hit >= 0 && readHit(hit,0).w == -2.0))
				sum += contribution;
		}
	}
	return sum;
}

void main()
{
	gl_FragColor = vec4(0.0);
	vec4 options = readTree(28);
	bool volume = tc.x >= 0.5;
	vec2 uv = vec2(fract(2.0*tc.x),tc.y);
	vec4 eye = readTree(0), forward = readTree(3), settings = readTree(4), layoutInfo = readTree(5);
	vec3 v = viewVector(uv,readTree(1),readTree(2),forward);
	float z = texture2D(s_depth,uv).r;
	float dz = fwidth(z);
	if (z <= eye.w || (volume ? options.y : options.x) <= 0.0)
		return;
	float depth = z >= 1.0 ? 60000.0 : clamp(settings.x/(2.0*z-1.0+forward.w),0.0,60000.0);
	vec3 dir = normalize(v);
	if (volume)
	{
		vec3 light = volumeLight(eye.xyz,dir,min(depth*length(v),mediumRange),options,layoutInfo,settings.w);
		gl_FragColor = vec4(light,depth);
		return;
	}
	if (z >= 1.0)
		return;
	float slope = dz*depth*depth*length(v)/abs(settings.x);
	float tolerance = 0.15+depth*0.0004+min(slope,depth*0.04);
	vec3 pos = eye.xyz+v*depth-tolerance*dir;
	float d = 2.0*tolerance;
	vec3 n;
	vec2 bary;
	int surface = traceRay(pos,dir,d,int(layoutInfo.z),n,bary);
	if (surface < 0 || readHit(surface,0).w < 0.0)
		return;
	vec3 p = pos+dir*d+n*0.06;
	vec3 bounce = diffuseBounce(p,n,layoutInfo,settings.w,int(options.z),readTree(11).x > 0.0);
	gl_FragColor = vec4(bounce,depth);
}
#else
#ifdef COMPOSITEGI
// Separate half-float fields, alpha = linear eye depth. Reject points across
// depth discontinuities and, for indirect light, across the receiving plane.
vec3 resolveLight(bool volume, float depth, vec3 n, vec3 v, vec4 right, vec4 up, vec4 forward)
{
	ivec2 size = textureSize(s_transport,0);
	size.x /= 2;
	vec2 centre = tc*vec2(size)-0.5;
	ivec2 pixel = ivec2(floor(centre+0.5));
	vec3 sum = vec3(0.0);
	float total = 0.0;
	for (int y=-2; y<=2; y++)
		for (int x=-2; x<=2; x++)
		{
			ivec2 p = clamp(pixel+ivec2(x,y),ivec2(0),size-1);
			vec4 tap = texelFetch(s_transport,p+ivec2(volume ? size.x : 0,0),0);
			if (tap.w <= 0.0)
				continue;
			vec2 offset = vec2(p)-centre;
			float weight = exp(-0.32*dot(offset,offset));
			float error = abs(tap.w-depth)/max(2.0,depth*0.09);
			if (!volume)
			{
				vec3 w = viewVector((vec2(p)+0.5)/vec2(size),right,up,forward);
				error = max(error,abs(dot(w*tap.w-v*depth,n))/max(0.75,depth*0.003));
			}
			weight *= 1.0-smoothstep(0.25,1.0,error);
			sum += weight*tap.rgb;
			total += weight;
		}
	return sum/max(total,0.25);
}
#endif

vec3 lamps(vec3 p, vec3 n, vec3 view, vec3 eye, float polish, int count, int end, vec4 fog, float alpha)
{
	vec3 sum = vec3(0.0);
	for (int k=0; k<count; k++)
	{
		int i = 12+4*k;
		vec3 light = readTree(i+1).xyz;
		vec3 l = light-p;
		float reach = length(l)-0.1;
		vec3 ray = l/max(length(l),0.001);
		vec3 bisector = ray-view;
		float halfDot = clamp(dot(n,bisector)/max(length(bisector),0.0001),0.0,1.0);
		float spec = max(dot(n,ray),0.0)*pow(halfDot,mix(12.0,56.0,polish));
		if (reach > 0.0 && spec > 0.001 && unblocked(p,ray,reach,end))
			sum += lampEnergy(i,p)*spec*mix(0.055,0.15,polish);
		float t = dot(light-eye,view);
#ifdef COMPOSITEGI
		if (readTree(28).y > 0.0 || readTree(i).w < 0.5) // no bare point-light halos in movie lighting
			continue;
#endif
		if (fog.z > 0.0 && t > 0.0 && t < length(p-eye))
		{
			vec3 from = eye+view*t;
			l = light-from;
			float radius = length(l);
			float mist = haze(t,fog,alpha)*(1.0-smoothstep(0.0,128.0,radius));
			mist *= smoothstep(0.0,24.0,length(p-eye)-t);
			if (mist > 0.0001)
			{
				reach = radius-0.1;
				if (radius < 0.1 || unblocked(from,l/radius,reach,end))
					sum += lampEnergy(i,from)*mist*0.6;
			}
		}
	}
	return sum;
}

// Four short, world-anchored visibility rays. Smooth distance falloff rather
// than screen-space edge darkening or temporal noise in a moving recording.
float contact(vec3 p, vec3 n, int end)
{
	vec3 t = normalize(cross(n,abs(n.z) > 0.9 ? vec3(0,1,0) : vec3(0,0,1)));
	vec3 b = cross(n,t);
	float amount = 0.0;
	for (int i = 0; i < 4; i++)
	{
		vec3 lateral = i < 2 ? t : b;
		vec3 ray = normalize(n*0.55 + (i%2 == 0 ? lateral : -lateral));
		float reach = 44.0;
		vec3 other;
		vec2 uv;
		int hit = traceRay(p,ray,reach,end,other,uv);
		if (hit >= 0 && readHit(hit,0).w != -2.0)
			amount += 1.0-smoothstep(0.0,44.0,reach);
	}
	return 0.25*amount;
}

// Optional movie look, applied once before the game's bloom and UI. Keep
// black, white and over-range highlights, lift midtones, gently cool shadows.
vec3 grade(vec3 c, float amount)
{
	float y = clamp(dot(c,vec3(0.2126,0.7152,0.0722)),0.0,1.0);
	float contrast = 1.0 + 1.35*(y-0.13)*(1.0-y);
	vec3 film = mix(vec3(y),c,1.16)*contrast;
	film += vec3(-0.022,0.009,0.047)*y*(1.0-y);
	return mix(c,max(film,vec3(0.0)),amount);
}

void main()
{
	vec4 src = texture2D(s_scene,tc);
	vec4 layoutInfo = readTree(5);
	gl_FragColor = vec4(grade(src.rgb,layoutInfo.w),src.a);
	float z = texture2D(s_depth,tc).r;
	float dz = fwidth(z);
	vec4 eye = readTree(0);
	if (z <= eye.w)
		return;
	vec4 right = readTree(1), up = readTree(2), forward = readTree(3);
	vec4 settings = readTree(4);
	vec2 ndc = tc*2.0 - 1.0 + vec2(right.w,up.w);
	vec3 v = forward.xyz + right.xyz*ndc.x + up.xyz*ndc.y;
	float distanceToPlane = z >= 1.0 ? 60000.0 : settings.x / (2.0*z - 1.0 + forward.w);
	vec3 dir = normalize(v);
#ifdef COMPOSITEGI
	vec4 lighting = readTree(28);
	float attenuation = 1.0;
	vec3 scatter = vec3(0.0);
	if (lighting.y > 0.0)
	{
		attenuation = exp(-mediumDensity*lighting.y*min(mediumRange,distanceToPlane*length(v)));
		scatter = resolveLight(true,distanceToPlane,vec3(0),v,right,up,forward);
		vec3 lit = src.rgb*src.rgb*attenuation+scatter;
		gl_FragColor = vec4(grade(sqrt(max(lit,vec3(0))),layoutInfo.w),src.a);
	}
#endif
	if (z >= 1.0)
		return;
	// Constrain a short primary segment to raster depth. Require a real world
	// surface there so a foreground player does not turn into a mirror.
	// MSAA resolves a subpixel depth sample, not necessarily the centre.
	// Permit half a pixel of slope in world units, capped at discontinuities.
	float slope = dz * distanceToPlane * distanceToPlane * length(v) / abs(settings.x);
	float tolerance = 0.15 + distanceToPlane*0.0004 + min(1.15*slope, distanceToPlane*0.04);
	vec3 pos = eye.xyz + v*distanceToPlane - tolerance*dir;
	float d = 2.0*tolerance;
	vec3 n;
	vec2 bary;
	int end = int(layoutInfo.z);
	int surface = traceRay(pos, dir, d, end, n, bary);
	if (surface < 0 || readHit(surface,0).w == -2.0)
		return;
	vec4 mist = readTree(9), fog = readTree(10), options = readTree(11);
	float path = distanceToPlane * (fog.w > 0.0 ? length(v) : 1.0);
	float primaryFog = haze(path,fog,mist.w);
	if (primaryFog >= 1.0)
		return;
	vec3 point = pos + dir*d + n*0.04;
	vec3 result = src.rgb * src.rgb;
#ifdef COMPOSITEGI
	if (lighting.x > 0.0 && readHit(surface,0).w >= 0.0)
	{
		vec3 albedo = hitAlbedo(surface,bary,hitUV(surface,bary).xy,layoutInfo.x);
		vec3 bounce = resolveLight(false,distanceToPlane,n,v,right,up,forward);
		result += lighting.x*albedo*albedo*bounce*(1.0-primaryFog);
	}
#endif
	if (options.y > 0.0 && settings.y > 0.0)
	{
		result *= 1.0 - options.y*(1.0-primaryFog)*contact(point,n,end);
	}
	if (settings.y > 0.0 && options.w > 0.0)
	{
		vec4 mat = readHit(surface,6);
		vec2 uv = hitUV(surface,bary).xy;
		vec4 bump = bumpTile(mat,uv,layoutInfo.x);
		float polish = finish(surface,mat,uv,bump.a,layoutInfo.x);
		vec3 normal = n;
		if (options.x > 0.0 && mat.x >= 0.0)
		{
			float fade = 1.0-smoothstep(400.0,2200.0,path);
			normal = bend(surface,n,bump.rgb,mat.w > 0.0,0.32*fade);
		}
		vec3 spec = lamps(point,normal,dir,eye.xyz,polish,int(options.w),end,fog,mist.a);
		result += spec*options.z*(1.0-primaryFog);
	}
#ifdef COMPOSITEGI
	result = result*attenuation+scatter;
#endif
	gl_FragColor = vec4(grade(sqrt(max(result,vec3(0.0))),layoutInfo.w),src.a);
}
#endif // TRACEGI
#endif // FTE_MATERIAL_RAYS
#endif // FRAGMENT_SHADER
