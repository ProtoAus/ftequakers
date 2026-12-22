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
	int best = -1, node = 191;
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
		for (int i = first; i < min(node,first+28); i += 7)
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
	return node < end ? -2 : best; // exhausted walks are not proof of visibility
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

// P2595: Source tangent-space basis from vmt/lightmapped. UV derivatives
// here are triangle edges, not neighbouring pixels (which can hit another room).
const mat3 basis = mat3(vec3(0.816497,0.0,0.577350),vec3(-0.408248,0.707107,0.577350),vec3(-0.408248,-0.707107,0.577350));
vec4 hitUV(int i, vec2 b)
{
	return readTree(i+3)*(1.0-b.x-b.y) + readTree(i+4)*b.x + readTree(i+5)*b.y;
}

vec4 bumpTile(vec4 mat, vec2 uv, float side)
{
	return mat.x < 0.0 ? vec4(0.5,0.5,1.0,1.0) : tile(s_albedo,mat.x,side,fract(uv));
}

vec3 bend(int i, vec3 n, vec3 bump, bool ssbump, float strength)
{
	vec2 a = readTree(i+4).xy - readTree(i+3).xy;
	vec2 b = readTree(i+5).xy - readTree(i+3).xy;
	float det = a.x*b.y-b.x*a.y;
	if (abs(det) < 1e-10)
		return n;
	vec3 e = readTree(i+1).xyz, f = readTree(i+2).xyz;
	vec3 s = normalize((e*b.y-f*a.y)*sign(det));
	vec3 t = normalize((f*a.x-e*b.x)*sign(det));
	// t follows increasing texture V (down), so DX green already points along t.
	vec3 m = ssbump ? basis*bump : bump*2.0-1.0;
	return normalize(n + strength*(s*m.x+t*m.y));
}

float finish(int i, vec4 mat, vec2 uv, float normalAlpha, float side)
{
	float mask = 1.0, base = readTree(i).w;
	if (mat.z >= 0.0)
		mask = tile(s_albedo,mat.z,side,fract(uv)).r;
	else if (mat.z == -2.0 && base >= 0.0)
		mask = 1.0-tile(s_albedo,base,side,fract(uv)).a;
	else if (mat.z == -3.0)
		mask = normalAlpha;
	return clamp(readTree(i+2).w*mask,0.0,1.0);
}

// Baked direct and indirect lighting, plus the directional response of the
// first light style when the map has both a bump texture and a deluxe page.
vec3 shade(int hit, vec2 b, vec2 sides, float scale, bool bumps)
{
	vec4 uv = hitUV(hit,b), mat = readTree(hit+6);
	float base = readTree(hit).w, page = readTree(hit+1).w;
	vec3 colour = base < 0.0 ? vec3(0.45) : tile(s_albedo,base,sides.x,fract(uv.xy)).rgb;
	if (page < 0.0)
		return colour;
	colour *= tile(s_baked,page,sides.y,uv.zw).rgb*scale;
	if (bumps && mat.y >= 0.0)
	{
		vec3 share = max((tile(s_baked,mat.y,sides.y,uv.zw).rgb*2.0-1.0)*basis,vec3(0.0));
		vec3 w = bumpTile(mat,uv.xy,sides.x).rgb;
		if (mat.w == 0.0)
		{
			w = max((w*2.0-1.0)*basis,vec3(0.0));
			w *= w;
			w /= max(dot(w,vec3(1.0)),0.0001);
		}
		float total = dot(share,vec3(1.0));
		if (total >= 0.01)
			colour *= pow(3.0*dot(share,w)/total,1.0/2.2);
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

// Source has already baked the diffuse light. Only add the broad specular
// response and a single scattering sample near the closest point on the
// visible camera segment. Light colour, cone and attenuation are from the BSP.
vec3 irradiance(int i, vec3 toLight)
{
	vec4 light = readTree(i), falloff = readTree(i+3);
	float d = max(length(toLight),0.01);
	float att = 1.0/max(dot(falloff.xyz,vec3(1.0,d,d*d)),1e-6);
	if (light.w > 0.5)
	{
		vec4 cone = readTree(i+2);
		float x = clamp((dot(cone.xyz,-toLight/d)-cone.w)*falloff.w,0.0,1.0);
		att *= pow(x,max(0.001,readTree(i+1).w));
	}
	vec3 energy = max(light.rgb*att,vec3(0.0));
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
		float base = readTree(hit).w;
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
		if (hit < 0 || readTree(hit).w == -1.0)
			continue;
		vec3 light = readTree(hit).w == -2.0 ? sky(ray,layoutInfo.x,vec3(0)) : shade(hit,bary,layoutInfo.xy,scale,false);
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
			vec3 energy = distant ? sun/(1.0+sun) : irradiance(i,toLight);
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
			int hit = traceRay(eye+dir*t,ld,reach,end,other,bary);
			if ((!distant && hit == -1) || (distant && hit >= 0 && readTree(hit).w == -2.0))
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
	if (surface < 0 || readTree(surface).w < 0.0)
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
	vec3 sum = vec3(0.0), other;
	vec2 bary;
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
		if (reach > 0.0 && spec > 0.001 && traceRay(p,ray,reach,end,other,bary) == -1)
			sum += irradiance(i,l)*spec*mix(0.055,0.15,polish);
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
				if (radius < 0.1 || traceRay(from,l/radius,reach,end,other,bary) == -1)
					sum += irradiance(i,l)*mist*0.6;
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
		if (hit >= 0 && readTree(hit).w != -2.0)
			amount += 1.0-smoothstep(0.0,44.0,reach);
	}
	return 0.25*amount;
}

// A rough finish gathers a small footprint on the reflected surface, not
// a blur of the entire frame. Reject taps on other depth layers.
vec3 gatherLight(vec2 uv, float depth, float radius, float scale, float bias)
{
	vec3 lit = textureLod(s_scene,uv,0.0).rgb*2.0;
	float weight = 2.0;
	vec2 stepUV = vec2(radius)/vec2(textureSize(s_scene,0));
	for (int k = 0; k < 4; k++)
	{
		vec2 offset = k < 2 ? vec2(0.91,0.38) : vec2(-0.38,0.91);
		vec2 p = uv + stepUV*offset*(k%2 == 0 ? 1.0 : -1.0);
		float z = textureLod(s_depth,p,0.0).r;
		float dz = abs(scale/(2.0*z-1.0+bias)-depth);
		float w = 1.0-smoothstep(0.0,max(1.0,0.02*depth),dz);
		lit += w*textureLod(s_scene,p,0.0).rgb;
		weight += w;
	}
	return lit/weight;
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
	if (surface < 0 || readTree(surface).w == -2.0)
		return;
	vec4 mist = readTree(9), fog = readTree(10), options = readTree(11);
	float path = distanceToPlane * (fog.w > 0.0 ? length(v) : 1.0);
	float primaryFog = haze(path,fog,mist.w);
	if (primaryFog >= 1.0)
		return;
	float mirrors = smoothstep(0.80,1.0,settings.y);
	float course = smoothstep(0.12,0.55,n.z);
	vec3 point = pos + dir*d + n*0.04;
	vec3 result = src.rgb * src.rgb;
#ifdef COMPOSITEGI
	if (lighting.x > 0.0 && readTree(surface).w >= 0.0)
	{
		vec3 albedo = tile(s_albedo,readTree(surface).w,layoutInfo.x,fract(hitUV(surface,bary).xy)).rgb;
		vec3 bounce = resolveLight(false,distanceToPlane,n,v,right,up,forward);
		result += lighting.x*albedo*albedo*bounce*(1.0-primaryFog)*(1.0-mirrors);
	}
#endif
	if (options.y > 0.0 && settings.y > 0.0)
	{
		float visibility = (1.0-primaryFog)*(1.0-mirrors);
		result *= 1.0 - options.y*visibility*contact(point,n,end);
	}
	vec3 throughput = vec3(1.0);
	vec3 layer = result;
	for (int bounce = 0; settings.y > 0.0 && bounce < int(settings.z); bounce++)
	{
		vec4 mat = readTree(surface+6);
		vec2 uv = hitUV(surface,bary).xy;
		vec4 bump = bumpTile(mat,uv,layoutInfo.x);
		float polish = finish(surface,mat,uv,bump.a,layoutInfo.x);
		float grazing = clamp(1.0+dot(n,dir),0.0,1.0);
		vec3 normal = n;
		if (options.x > 0.0 && mat.x >= 0.0)
		{
			float fade = 1.0-smoothstep(400.0,2200.0,path);
			normal = bend(surface,n,bump.rgb,mat.w > 0.0,0.32*fade*(1.0-mirrors));
		}
		if (bounce == 0 && options.w > 0.0)
		{
			vec3 spec = lamps(point,normal,dir,eye.xyz,polish,int(options.w),end,fog,mist.a);
			result += spec*options.z*(1.0-primaryFog)*(1.0-mirrors);
			layer = result;
		}
		float mask = bounce == 0 ? course : mix(0.22,1.0,smoothstep(0.12,0.55,n.z));
		float fresnel = mix(0.055,1.0,pow(grazing,3.0));
		float f = settings.y*mix(mask*mix(0.35,1.0,polish)*fresnel,1.0,mirrors);
		if (f < 0.0001)
			break;
		pos = point;
		vec3 reflected = reflect(dir,normal);
		dir = dot(reflected,n) > 0.001 ? reflected : reflect(dir,n);
		d = 65536.0;
		surface = traceRay(pos, dir, d, end, n, bary);
		if (surface < 0)
			break;
		bool isSky = readTree(surface).w == -2.0;
		point = pos + dir*d + n*0.04;
		path += d;
		float fogged = haze(path,fog,mist.w);
		vec3 next = isSky ? sky(dir,layoutInfo.x,src.rgb) : shade(surface,bary,layoutInfo.xy,settings.w,options.x > 0.0);
		// A depth-confirmed on-camera hit can reuse the actual lit pixel,
		// including dynamic lights. Never sample a foreground occluder or HUD.
		vec3 delta = point-eye.xyz;
		float viewZ = dot(delta,forward.xyz);
		if (!isSky && viewZ > 0.0)
		{
			vec2 xy = vec2(dot(delta,right.xyz)/dot(right.xyz,right.xyz),dot(delta,up.xyz)/dot(up.xyz,up.xyz));
			vec2 uvHit = (xy/viewZ-vec2(right.w,up.w))*0.5+0.5;
			float edge = max(abs(uvHit.x-0.5),abs(uvHit.y-0.5));
			if (edge < 0.5)
			{
				float observed = textureLod(s_depth,uvHit,0.0).r;
				float observedZ = settings.x/(2.0*observed-1.0+forward.w);
				float err = abs(observedZ-viewZ)/max(0.5,viewZ*0.003);
				if (observed > eye.w && observed < 1.0 && err < 1.0)
				{
					float w = (1.0-smoothstep(0.42,0.5,edge))*(1.0-smoothstep(0.3,1.0,err));
					float already = haze(fog.w > 0.0 ? length(delta) : viewZ,fog,mist.w);
					float radius = 0.004*float(textureSize(s_scene,0).y)*d/max(1.0,path);
					vec3 lit = gatherLight(uvHit,viewZ,radius*(1.0-polish)*(1.0-mirrors),settings.x,forward.w);
					// Undo the shorter view's fog before applying the whole path's once.
					// Deep haze has lost its detail; fall back to the baked sample.
					if (already < 0.75)
					{
						float gamma = fog.z == 4.0 ? 2.2 : 1.0;
						vec3 clear = pow(max(lit,vec3(0)),vec3(gamma))-already*pow(max(mist.rgb,vec3(0)),vec3(gamma));
						lit = pow(max(clear/(1.0-already),vec3(0.0)),vec3(1.0/gamma));
						next = mix(next,lit,w*(1.0-smoothstep(0.25,0.75,already)));
					}
				}
			}
		}
		vec3 colour = mix(next,mist.rgb,fogged);
		if (fog.z == 4.0)
			colour = pow(mix(pow(max(next,vec3(0)),vec3(2.2)),pow(max(mist.rgb,vec3(0)),vec3(2.2)),fogged),vec3(1.0/2.2));
		vec3 radiance = colour*colour;
		// Energy-conserving layers. A miss leaves the last surface alone.
		throughput *= f;
		result += throughput * (radiance-layer);
		layer = radiance;
		if (isSky || fogged >= 1.0)
			break;
	}
#ifdef COMPOSITEGI
	result = result*attenuation+scatter;
#endif
	gl_FragColor = vec4(grade(sqrt(max(result,vec3(0.0))),layoutInfo.w),src.a);
}
#endif // TRACEGI
#endif // FRAGMENT_SHADER
