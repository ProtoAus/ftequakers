/* Included by vk_backend.c after the grouped light pass.

  FTESurf Patch 2762: GL's lamps (gl_backend.c, Patches 2166 and 2171) for Vulkan. NaissanceE's 722 unshadowed light_rt
  lamps never move, and its 187 specular-only lights reach nearly every surface; as light passes they were a draw for
  each light and each prop or wall it touches. Here they go into one table a view (rtlight_lamps' uniform block), and
  each lit prop and world batch gets one more additive draw, which sums the ones that reach it (its list is in the push
  constants). Sh_DrawLights then draws the lamps on the world only, and the specular-only lights not at all.
  GL sums them in the materials' own passes; a pass of their own leaves every other map's shaders alone and takes
  every material the light passes do, in every view.*/
cvar_t vk_rt_lamps = CVARFD("vk_rt_lamps", "1", CVAR_NOTFROMSERVER,
	"Vulkan's r_gl_rt_lamps: a Source map's unshadowed light_rt lamps, and Strata's specular-only lights, are summed in one extra draw for each prop and wall. 0: a draw for each light on each of them. 2 also prints counts.");

#define VK_LAMP_PROGRAM "rtlight_lamps"	// VKBE_IsLampProgram
#define VK_LAMP_TEXELS 4096	// rtlight_lamps.glsl LAMP_TEXELS: 64 KB, the uniform range desktop GPUs have
#define VK_LAMP_HEAD 2
#define VK_LAMP_MAX ((VK_LAMP_TEXELS - VK_LAMP_HEAD) / 3)
#define VK_LAMP_FILLS 256
#define VK_LAMP_LISTED 0x80000000u
#define VK_LAMP_DRAW 56		// lamps a draw; a prop in reach of more is drawn again for the rest

struct vk_lamp_push
{
	uint32_t head[4];	// lamps; the others' first texel (VK_LAMP_LISTED: they follow the lamps in idx), how many, how many of those reach the world
	uint16_t idx[VK_LAMP_DRAW];
};
_Static_assert(sizeof(struct vk_lamp_push) == 128 && VK_LAMP_MAX <= 65536, "rtlight_lamps' push constants");

#if defined(__SSE2__)
#include <emmintrin.h>
#define VK_LAMP_SIMD
#endif
#define VK_LAMP_ALIGN __attribute__((aligned(16)))

struct vk_lamp_soa
{	// origins and squared radii, four at a time
	float VK_LAMP_ALIGN x[(VK_LAMP_MAX+3)&~3], y[(VK_LAMP_MAX+3)&~3], z[(VK_LAMP_MAX+3)&~3], r2[(VK_LAMP_MAX+3)&~3];
};
static struct
{
	program_t *prog;	// while the pass draws
	struct vk_lamp_push push;
	qboolean uncull;	// VKBE_LightCullModel: the pass's walk takes every light's props
	qboolean active;	// this view's Sh_DrawLights has a table
	qboolean leftover;	// something lit draws with a light program of its own: the lamps still walk the entities for those
	qboolean walk;		// such a walk: BE_SubmitMeshesSortList passes over what the table's pass drew
	unsigned int view;
	int lamps, fills, fillworld;
	struct vk_lamp_soa lamp, fill;
	float texel[VK_LAMP_TEXELS][4];
	struct vk_lamp_fill { float key; int dl; float d[4][4]; } stage[VK_LAMP_FILLS];
	int lampdl[VK_LAMP_MAX];
	unsigned int *isin;	// for each cl_dlights index, the view it was in the table (twice it, plus 1 for a fill light)
	size_t numisin;
	unsigned short list[(VK_LAMP_MAX+3)&~3];
	unsigned int st[6];	// vk_rt_lamps 2, since the last print: views, prop draws, world draws, lamps summed, views with leftovers, others listed
} vk_lamps;

static void VKBE_LampPad(struct vk_lamp_soa *s, int n)
{
	for (; n & 3; n++)
	{
		s->x[n] = s->y[n] = s->z[n] = 0;
		s->r2[n] = -1e30f;
	}
}

// Those of n whose distance^2 to org is within r2 plus their own: VKBE_LightCullModel's test of a model's sphere.
static int VKBE_LampsNearSphere(const struct vk_lamp_soa *s, int n, const float *org, float r2, unsigned short *out)
{
	int i, count = 0;
#ifdef VK_LAMP_SIMD
	const __m128 ox = _mm_set1_ps(org[0]), oy = _mm_set1_ps(org[1]), oz = _mm_set1_ps(org[2]), m = _mm_set1_ps(r2);
	for (i = 0; i < n; i += 4)
	{
		__m128 dx = _mm_sub_ps(ox, _mm_load_ps(s->x+i)), dy = _mm_sub_ps(oy, _mm_load_ps(s->y+i)), dz = _mm_sub_ps(oz, _mm_load_ps(s->z+i));
		__m128 d = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
		int hit = _mm_movemask_ps(_mm_cmple_ps(d, _mm_add_ps(m, _mm_load_ps(s->r2+i))));
		for (; hit; hit &= hit-1)
			out[count++] = i + __builtin_ctz(hit);
	}
#else
	for (i = 0; i < n; i++)
	{
		float dx = org[0] - s->x[i], dy = org[1] - s->y[i], dz = org[2] - s->z[i];
		if (dx*dx + dy*dy + dz*dz <= r2 + s->r2[i])
			out[count++] = i;
	}
#endif
	return count;
}
// Those that reach into a box (mins, maxs).
static int VKBE_LampsNearBox(const struct vk_lamp_soa *s, int n, const float *b, unsigned short *out)
{
	int i, count = 0;
#ifdef VK_LAMP_SIMD
	__m128 lo[3], hi[3];
	for (i = 0; i < 3; i++)
		lo[i] = _mm_set1_ps(b[i]), hi[i] = _mm_set1_ps(b[3+i]);
	for (i = 0; i < n; i += 4)
	{
		__m128 x = _mm_load_ps(s->x+i), y = _mm_load_ps(s->y+i), z = _mm_load_ps(s->z+i);
		__m128 dx = _mm_sub_ps(_mm_min_ps(_mm_max_ps(x, lo[0]), hi[0]), x);
		__m128 dy = _mm_sub_ps(_mm_min_ps(_mm_max_ps(y, lo[1]), hi[1]), y);
		__m128 dz = _mm_sub_ps(_mm_min_ps(_mm_max_ps(z, lo[2]), hi[2]), z);
		__m128 d = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
		int hit = _mm_movemask_ps(_mm_cmplt_ps(d, _mm_load_ps(s->r2+i)));
		for (; hit; hit &= hit-1)
			out[count++] = i + __builtin_ctz(hit);
	}
#else
	for (i = 0; i < n; i++)
	{
		vec3_t p;
		VectorSet(p, s->x[i], s->y[i], s->z[i]);
		if (GLBE_BoxDist2(b, p) < s->r2[i])
			out[count++] = i;
	}
#endif
	return count;
}

// GLBE_LampEligible and GLBE_FillEligible (gl_backend.c): 1 a lamp, 2 a specular-only light, 0 neither.
static int VKBE_LampKind(const dlight_t *dl, unsigned int ignoreflags)
{
	if (!(dl->radius > 0) || !(dl->flags & ignoreflags) ||
		(dl->flags & (LFLAG_SOURCE_RT | LFLAG_NOSHADOWS | LFLAG_ORTHO | LFLAG_CREPUSCULAR)) != (LFLAG_SOURCE_RT | LFLAG_NOSHADOWS) ||
		dl->lightcolourscales[0] || dl->rotation[0] || dl->rotation[1] || dl->rotation[2] || TEXLOADED(dl->cubetexture))
		return 0;
	if (dl->lightcolourscales[1])
		return dl->fov ? 0 : 1;
	return dl->lightcolourscales[2] ? 2 : 0;
}

static int VKBE_LampStageOrder(const void *a, const void *b)
{
	const struct vk_lamp_fill *fa = a, *fb = b;
	if (fa->key != fb->key)
		return (fa->key > fb->key) - (fa->key < fb->key);
	return fa->dl - fb->dl;
}

static void VKBE_LampSetIn(int dl, unsigned int kind)
{
	if ((size_t)dl >= vk_lamps.numisin)
	{
		size_t grow = max((size_t)dl+1, max((size_t)1024, vk_lamps.numisin*2));
		vk_lamps.isin = BZ_Realloc(vk_lamps.isin, sizeof(*vk_lamps.isin) * grow);
		memset(vk_lamps.isin + vk_lamps.numisin, 0, sizeof(*vk_lamps.isin) * (grow - vk_lamps.numisin));
		vk_lamps.numisin = grow;
	}
	vk_lamps.isin[dl] = kind ? vk_lamps.view*2 + (kind-1) : 0;
}

// The view's table: the lights in front of the eye, as GLBE_PrepareLamps fills it. False when there are none.
static qboolean VKBE_LampTable(unsigned int ignoreflags)
{
	qboolean Sh_LightFrameColour(dlight_t *dl, int i, vec3_t colour);
	extern cvar_t gl_specular;
	const float *world = GLBE_FillWorldBox();
	int i, k, n = 0, m = 0, room;
	dlight_t *dl;
	float (*t)[4] = vk_lamps.texel;
	vk_lamps.view++;
	for (i = rtlights_first, dl = cl_dlights+i; i < rtlights_max; i++, dl++)
	{
		int kind = VKBE_LampKind(dl, ignoreflags);
		vec3_t colour;
		if (!kind || (kind == 1 ? n == VK_LAMP_MAX : m == VK_LAMP_FILLS))
			continue;	// (one too many keeps its light passes)
		if (R_CullSphere(dl->origin, dl->radius) || !Sh_LightFrameColour(dl, i, colour))
			continue;	// Sh_DrawLights leaves it out too
		if (kind == 1)
		{
			vk_lamps.lampdl[n++] = i;
			continue;
		}
		else
		{
			struct vk_lamp_fill *f = &vk_lamps.stage[m++];
			memset(f->d, 0, sizeof(f->d));
			f->dl = i;
			f->key = sqrt(GLBE_BoxDist2(world, dl->origin)) - dl->radius;
			VectorCopy(dl->origin, f->d[0]);
			f->d[0][3] = dl->radius * dl->radius;
			VectorScale(colour, dl->lightcolourscales[2] * VKBE_SpecScale(dl), f->d[1]);
			if (dl->fov > 0)
			{	// rtlight.glsl's spot: its projection's cone
				float a = tan(dl->fov * (M_PI / 360));
				f->d[1][3] = 1 / max(a*a, 1e-6f);
				VectorCopy(dl->axis[0], f->d[2]);
			}
			VKBE_LampFalloff(dl, f->d[3]);
			VKBE_LampSetIn(i, 2);
		}
	}
	room = (VK_LAMP_TEXELS - VK_LAMP_HEAD - 4*m) / 3;
	n = min(n, room);
	for (i = 0; i < n; i++)
	{
		vec3_t colour;
		float (*d)[4] = t + VK_LAMP_HEAD + 3*i;
		dl = cl_dlights + vk_lamps.lampdl[i];
		Sh_LightFrameColour(dl, vk_lamps.lampdl[i], colour);
		VectorCopy(dl->origin, d[0]);
		d[0][3] = dl->radius * dl->radius;
		VectorScale(colour, dl->lightcolourscales[1], d[1]);
		d[1][3] = dl->lightcolourscales[2] * gl_specular.value / dl->lightcolourscales[1];
		VKBE_LampFalloff(dl, d[2]);
		vk_lamps.lamp.x[i] = d[0][0], vk_lamps.lamp.y[i] = d[0][1], vk_lamps.lamp.z[i] = d[0][2], vk_lamps.lamp.r2[i] = d[0][3];
		VKBE_LampSetIn(vk_lamps.lampdl[i], 1);
	}
	VKBE_LampPad(&vk_lamps.lamp, n);
	// those that reach the world's lit surfaces first (GLBE_PrepareLamps' order): a wall's draw sums only them
	qsort(vk_lamps.stage, m, sizeof(*vk_lamps.stage), VKBE_LampStageOrder);
	for (k = 0; k < 3; k++)
		t[0][k] = 1e30f, t[1][k] = -1e30f;
	t[0][3] = t[1][3] = 0;
	vk_lamps.fillworld = 0;
	for (i = 0; i < m; i++)
	{
		const struct vk_lamp_fill *f = &vk_lamps.stage[i];
		memcpy(t + VK_LAMP_HEAD + 3*n + 4*i, f->d, sizeof(f->d));
		vk_lamps.fill.x[i] = f->d[0][0], vk_lamps.fill.y[i] = f->d[0][1], vk_lamps.fill.z[i] = f->d[0][2], vk_lamps.fill.r2[i] = f->d[0][3];
		if (f->key < 0)
			vk_lamps.fillworld = i+1;
		else for (k = 0; k < 3; k++)
		{
			float r = sqrt(f->d[0][3]);
			t[0][k] = min(t[0][k], f->d[0][k] - r);
			t[1][k] = max(t[1][k], f->d[0][k] + r);
		}
	}
	VKBE_LampPad(&vk_lamps.fill, m);
	vk_lamps.lamps = n;
	vk_lamps.fills = m;
	return n || m;
}

// A light program of the surface's own that the table's stands in for: rtlight with an alpha mask (the equal depth test
// keeps to the texels the surface drew). Lit sprites' and smoke's (NOBUMP, VERTEXCOLOURS) are not.
static qboolean VKBE_LampReplaces(const shader_t *override)
{
	const char *name = (override && override->prog) ? override->prog->name : NULL;
	return !name || (!strncmp(name, "rtlight", 7) && !strstr(name, "NOBUMP") && !strstr(name, "VERTEXCOLOURS"));
}
// BE_SubmitMeshesSortList, for a lamp's own walk of the entities: drawn by the table's pass already.
static qboolean VKBE_LampDrew(const batch_t *b)
{
	return VKBE_LampReplaces(b->shader->remapto->bemoverrides[LSHADER_STANDARD]);
}

// walls: the world's own batches, which take only the specular-only lights here.
static void VKBE_LampSubmit(batch_t *b, qboolean walls)
{
	const entity_t *e = b->ent;
	const qboolean world = e == &r_worldentity;	// a wall; or particles and scene polygons, which have no bounds
	const shader_t *s;
	unsigned short reach[(VK_LAMP_FILLS+3)&~3];
	int count, fills, listed = 0, i, n;
	if (b->meshes == b->firstmesh || !b->shader || !e || (b->shader->flags & (SHADER_NODLIGHT | SHADER_NODRAW | SHADER_SKY)))
		return;
	s = b->shader->remapto;
	if (!VKBE_LampReplaces(s->bemoverrides[LSHADER_STANDARD]))
	{
		vk_lamps.leftover = true;
		return;
	}
	if (world)
	{
		for (count = 0; !walls && count < vk_lamps.lamps; count++)
			vk_lamps.list[count] = count;
		fills = vk_lamps.fillworld;
	}
	else
	{
		float box[6];
		if (!e->model || (b->shader->flags & (SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP)))
			return;	// the light passes leave these out too (BE_GenerateRefraction)
		GLBE_FillEntBox(e, box);
		if (e->model->type == mod_alias)
		{	// R_GAlias_GenerateBatches' test, light by light
			const float *org = (e->flags & RF_WEAPONMODEL) ? r_origin : e->origin;
#ifdef SKELETALMODELS
			if (e->framestate.bonestate)
				org = r_origin;
#endif
			count = VKBE_LampsNearSphere(&vk_lamps.lamp, vk_lamps.lamps, org, e->model->radius*e->model->radius, vk_lamps.list);
		}
		else
			count = VKBE_LampsNearBox(&vk_lamps.lamp, vk_lamps.lamps, box, vk_lamps.list);
		fills = VKBE_LampsNearBox(&vk_lamps.fill, vk_lamps.fills, box, reach);
		if (count + fills <= VK_LAMP_DRAW)
			listed = fills;	// just those that reach it
		else
			fills = fills ? reach[fills-1] + 1 : 0;	// up to the last of them
	}
	if (fills && !s->prog)
	{	// VKBE_FillUnlit: they never light a material without a program
		for (i = 0; i < s->numpasses && !s->passes[i].prog; i++)
			;
		if (i == s->numpasses)
			fills = listed = 0;
	}
	if (!count && !fills)
		return;
	if (b->buildmeshes)
	{
		b->buildmeshes(b);
		if (b->meshes == b->firstmesh)
			return;
	}
	vk_lamps.push.head[1] = VK_LAMP_HEAD + 3*vk_lamps.lamps;
	if (listed)
	{
		vk_lamps.push.head[1] |= VK_LAMP_LISTED;
		memcpy(vk_lamps.push.idx + count, reach, listed * sizeof(*reach));
	}
	vk_lamps.push.head[3] = min(fills, vk_lamps.fillworld);
	for (i = 0; i < count || fills; i += n, fills = 0)
	{
		n = min(count - i, VK_LAMP_DRAW);
		vk_lamps.push.head[0] = n;
		vk_lamps.push.head[2] = fills;
		memcpy(vk_lamps.push.idx, vk_lamps.list + i, n * sizeof(*vk_lamps.list));
		VKBE_SubmitBatch(b);
		vk_lamps.st[world ? 2 : 1]++;
	}
	vk_lamps.st[3] += count;
	vk_lamps.st[5] += listed;
}

/*Sh_DrawLights, before its lights: draws the table's on everything they light but the lamps on the world.
  Each view has its own table: a nested view's lights are drawn before the outer view's begin.*/
void VKBE_LampPass(const qbyte *vis, unsigned int ignoreflags)
{
	extern cvar_t r_glsl_pbr, r_drawflat;
	batch_t *batches[SHADER_SORT_COUNT], *b;
	VkDescriptorBufferInfo oldlight = shaderstate.ubo_light;
	shader_t *s = shaderstate.shader_rtlight_lamps;
	size_t bytes;
	int i;
	vk_lamps.active = vk_lamps.leftover = false;
	if (vk_rt_lamps.ival <= 0 || !vk_source_rt_basis.ival || r_glsl_pbr.ival || r_lightmap.ival || r_drawflat.ival ||
		!cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP) || (r_refdef.flags & (RDF_WORLDONLY | RDF_NOWORLDMODEL)) ||
		vid.vr || R_WireframeAny() || shaderstate.shadowpass || vk.limits.maxUniformBufferRange < sizeof(vk_lamps.texel) ||
		!VKBE_LampTable(ignoreflags))
		return;
	if (!s)
		s = shaderstate.shader_rtlight_lamps = R_RegisterShader(VK_LAMP_PROGRAM, SUF_NONE,
			"{\nprogram " VK_LAMP_PROGRAM "\n{\nnodepth\nblendfunc add\n}\n}");
	if (!s || (s->flags & SHADER_NODRAW) || !s->prog || !s->prog->vert || !s->prog->frag)
		return;

	bytes = sizeof(vk_lamps.texel[0]) * (VK_LAMP_HEAD + 3*vk_lamps.lamps + 4*vk_lamps.fills);
	memcpy(VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(bytes), &shaderstate.ubo_light.buffer, &shaderstate.ubo_light.offset),
		vk_lamps.texel, bytes);
	shaderstate.ubo_light.range = bytes;
	shaderstate.curdlight = NULL;
	shaderstate.curlmode = LSHADER_STANDARD;
	shaderstate.active_rtlight = s;
	vk_lamps.prog = s->prog;
	VKBE_SelectMode(BEM_LIGHT);

	if (vk_lamps.fillworld && vk_crep_world)
	{	// the lamps keep their passes on the walls: a few faces each
		for (i = SHADER_SORT_PORTAL; i <= SHADER_SORT_SEETHROUGH; i++)
			for (b = vk_crep_world[i]; b; b = b->next)
				if (b->ent == &r_worldentity)
					VKBE_LampSubmit(b, true);
	}
	vk_lamps.uncull = true;
	BE_GenModelBatches(batches, NULL, BEM_LIGHT, vis, NULL);
	vk_lamps.uncull = false;
	for (i = SHADER_SORT_PORTAL; i <= SHADER_SORT_SEETHROUGH; i++)
		for (b = batches[i]; b; b = b->next)
			VKBE_LampSubmit(b, false);

	vk_lamps.prog = NULL;
	vk_lamps.active = true;
	shaderstate.active_rtlight = NULL;
	shaderstate.ubo_light = oldlight;
	VKBE_SelectEntity(&r_worldentity);
	vk_lamps.st[0]++;
	vk_lamps.st[4] += vk_lamps.leftover;
	if (vk_rt_lamps.ival == 2)
	{
		static double next;
		if (realtime > next)
		{
			next = realtime + 2;
			Con_Printf("vk_rt_lamps: %i lamps and %i specular-only lights in view (%i of them reach the world); per 2 s: %u views (%u with a light program of a surface's own), %u prop and %u world draws, %u lamps and %u listed others summed\n",
				vk_lamps.lamps, vk_lamps.fills, vk_lamps.fillworld, vk_lamps.st[0], vk_lamps.st[4], vk_lamps.st[1], vk_lamps.st[2], vk_lamps.st[3], vk_lamps.st[5]);
			memset(vk_lamps.st, 0, sizeof(vk_lamps.st));
		}
	}
}

static unsigned int VKBE_LampIn(const dlight_t *dl)
{	// 0, or its kind plus 1
	size_t i = dl - cl_dlights;
	if (!vk_lamps.active || dl < cl_dlights || i >= vk_lamps.numisin || vk_lamps.isin[i]/2 != vk_lamps.view)
		return 0;
	return 1 + (vk_lamps.isin[i] & 1);
}
// VKBE_SourceLightEntities: a lamp of the table has only what drew with a light program of its own left to light
static qboolean VKBE_LampEntities(const dlight_t *light, const qbyte *pvs)
{
	if (!VKBE_LampIn(light))
		return false;
	if (vk_lamps.leftover)
	{
		vk_lamps.walk = true;
		VKBE_BaseEntTextures(pvs, NULL);
		vk_lamps.walk = false;
	}
	return true;
}
// Sh_DrawLights: the table's pass was all of this light
qboolean VKBE_LampWhole(const dlight_t *dl)
{
	return VKBE_LampIn(dl) == 2;
}
// Sh_DrawLights is done with this view
void VKBE_LampEnd(void)
{
	vk_lamps.active = false;
}
