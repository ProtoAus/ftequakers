!!ver 130-450
!!samps scene=0 depth=1 tree=2 albedo=3 baked=4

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
#ifdef FRAGMENT_SHADER
vec4 readTree(int i)
{
	return texelFetch(s_tree, ivec2(i & 2047, i >> 11), 0);
}

// Threaded preorder: an internal hit falls into the left child. The right
// child follows the whole left subtree, a miss skips to the stored end.
int traceRay(vec3 pos, vec3 dir, inout float farT, int end, out vec3 normal, out vec2 bary)
{
	vec3 inv = mix(vec3(1e20), 1.0 / dir, greaterThan(abs(dir), vec3(1e-20)));
	int best = -1, node = 9;
	for (int walk = 0; node < end && walk < 4096; walk++)
	{
		vec4 lo = readTree(node), hi = readTree(node+1);
		vec3 a = (lo.xyz - pos)*inv, b = (hi.xyz - pos)*inv;
		vec3 near3 = min(a,b), far3 = max(a,b);
		float entry = max(max(near3.x, near3.y), max(0.0, near3.z));
		float exitT = min(min(far3.x, far3.y), min(farT, far3.z));
		int first = node+2;
		node = int(lo.w);
		if (entry > exitT)
			continue;
		if (hi.w == 0.0)
		{
			node = first;
			continue;
		}
		for (int i = first; i < min(node,first+24); i += 6)
		{
			vec3 e1 = readTree(i+1).xyz, e2 = readTree(i+2).xyz;
			vec3 p = cross(dir, e2);
			float det = dot(e1,p);
			if (abs(det) < 1e-7)
				continue;
			vec3 t = pos - readTree(i).xyz;
			vec3 q = cross(t,e1);
			vec2 uv = vec2(dot(t,p),dot(dir,q)) / det;
			float d = dot(e2,q) / det;
			if (min(uv.x,uv.y) >= -0.00001 && uv.x + uv.y <= 1.00001 && d > 0.003 && d < farT)
			{
				best = i;
				farT = d;
				bary = uv;
				normal = cross(e1,e2) * sign(det);
			}
		}
	}
	if (best >= 0)
		normal = normalize(normal);
	return node < end ? -1 : best;
}

vec3 tile(sampler2D atlas, float index, float side, vec2 uv)
{
	vec2 border = 0.5 * side / vec2(textureSize(atlas,0));
	vec2 origin = vec2(mod(index, side), floor(index/side));
	return textureLod(atlas, (origin + clamp(uv,border,1.0-border))/side, 0.0).rgb;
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
	return id.x < 0.0 ? fallback : tile(s_albedo, id.x, side, uv);
}

vec3 shade(int hit, vec2 b, vec2 sides, float scale)
{
	vec4 uv = readTree(hit+3)*(1.0-b.x-b.y) + readTree(hit+4)*b.x + readTree(hit+5)*b.y;
	float base = readTree(hit).w, page = readTree(hit+1).w;
	vec3 colour = base < 0.0 ? vec3(0.45) : tile(s_albedo, base, sides.x, fract(uv.xy));
	if (page >= 0.0)
		colour *= tile(s_baked, page, sides.y, uv.zw)*scale;
	return colour;
}

void main()
{
	vec4 src = texture2D(s_scene,tc);
	gl_FragColor = src;
	float z = texture2D(s_depth,tc).r;
	float dz = fwidth(z);
	vec4 eye = readTree(0);
	if (z <= eye.w || z >= 1.0)
		return;
	vec4 right = readTree(1), up = readTree(2), forward = readTree(3);
	vec4 settings = readTree(4), layoutInfo = readTree(5);
	vec2 ndc = tc*2.0 - 1.0 + vec2(right.w,up.w);
	vec3 v = forward.xyz + right.xyz*ndc.x + up.xyz*ndc.y;
	float distanceToPlane = settings.x / (2.0*z - 1.0 + forward.w);
	vec3 dir = normalize(v);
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
	if (surface < 0 || readTree(surface).w == -2.0)
		return;
	// Opaque clear coat, not a cross-fade over the entire room. A face-on
	// view keeps the material, with the strongest highlights down a ramp.
	// Only the very top of the strength range opts into a mirror room.
	float mirrors = smoothstep(0.80, 1.0, settings.y);
	float course = smoothstep(0.12,0.55,n.z);
	if (course + mirrors == 0.0)
		return;
	vec3 result = src.rgb * src.rgb;
	vec3 throughput = vec3(1.0);
	for (int bounce = 0; bounce < int(settings.z); bounce++)
	{
		float grazing = clamp(1.0 + dot(n,dir), 0.0, 1.0);
		float polish = mix(0.74,1.0,readTree(surface+2).w);
		float facing = mix(0.12,1.0,grazing*grazing);
		float mask = bounce == 0 ? course : max(0.18, smoothstep(0.12,0.55,n.z));
		float f = settings.y * mix(mask * polish * facing, 1.0, mirrors);
		vec3 tint = mix(vec3(1.0), src.rgb/max(max(src.r,src.g),max(src.b,0.02)), 0.35*(1.0-mirrors));
		pos += dir*d + n*0.04;
		dir = reflect(dir,n);
		d = 65536.0;
		surface = traceRay(pos, dir, d, end, n, bary);
		if (surface < 0)
			break;
		bool isSky = readTree(surface).w == -2.0;
		vec3 next = isSky ? sky(dir, layoutInfo.x, src.rgb) : shade(surface, bary, layoutInfo.xy, settings.w);
		// Tint the specular lobe; keep the underlying diffuse texture, even
		// when reflecting a dark ceiling. A miss leaves that surface alone.
		result -= throughput * f * mix(0.38,1.0,mirrors) * src.rgb*src.rgb;
		throughput *= f * tint;
		result += throughput * next*next;
		if (isSky)
			break;
		src.rgb = next;
	}
	gl_FragColor = vec4(sqrt(max(result,vec3(0.0))),src.a);
}
#endif
