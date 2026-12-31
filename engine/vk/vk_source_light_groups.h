/* Included by vk_backend.c after the ordinary mesh-program setup. */
cvar_t vk_source_light_groups = CVARFD("vk_source_light_groups", "0", CVAR_NOTFROMSERVER,
	"Experimental Vulkan Source prop point lights: 0 ordinary; 1–32 max actual light contributions per grouped draw.");
cvar_t vk_source_light_group_stats = CVARD("vk_source_light_group_stats", "0",
	"Print the Vulkan Source light census every N qualifying views (0 disables).");

cvar_t vk_source_light_receiver_reuse = CVARFD("vk_source_light_receiver_reuse", "0", CVAR_NOTFROMSERVER,
	"Experimental: reuse a fully checked rigid Source light receiver within the same grouped light pass.");

cvar_t vk_source_light_batch_cache = CVARFD("vk_source_light_batch_cache", "0", CVAR_NOTFROMSERVER,
	"Experimental: reuse view-local Source alias batch templates without changing per-light selection.");

#define VK_SOURCE_LIGHT_WIDTH 32
// Route353 sees 267 candidates; a byte/128-light cap made most pairs
// fall back to one draw each before they could share receiver geometry.
#define VK_SOURCE_LIGHT_LIMIT 512
#define VK_SOURCE_RECEIVER_LIMIT 8192
#define VK_SOURCE_RECEIVER_SLOTS (2 * VK_SOURCE_RECEIVER_LIMIT)
cvar_t vk_source_light_receiver_limit = CVARFD("vk_source_light_receiver_limit", "4096", CVAR_NOTFROMSERVER,
	"Experimental grouped light receiver budget per ordered run (up to 8192). Additional receivers use the ordinary light pass.");

_Static_assert(VK_SOURCE_LIGHT_LIMIT <= 65536 && VK_SOURCE_RECEIVER_LIMIT <= 65535,
	"group light and receiver indices must fit their 16-bit storage");

struct vk_source_light_lane
{
	vec4_t position_radius2;
	vec4_t colour_diffuse;
	vec4_t specular;
};
struct vk_source_light_block
{
	int32_t header[4];
	struct vk_source_light_lane lanes[VK_SOURCE_LIGHT_WIDTH];
};
_Static_assert(offsetof(struct vk_source_light_block, lanes) == 16 &&
	sizeof(struct vk_source_light_lane) == 48 &&
	sizeof(struct vk_source_light_block) == 16 + 48 * VK_SOURCE_LIGHT_WIDTH,
	"rtlight_group binding 1 std140 layout");

struct vk_source_light_record
{
	struct vk_source_light_lane lane;
	VkDescriptorBufferInfo ubo;
	const dlight_t *light;
};
struct vk_source_light_receiver
{
	const entity_t *entity; // Identity only; the deferred draw owns all renderer inputs.
	const model_t *model;
	unsigned int surface, batchflags, idxfirst, idxcount, vertexpermu, count;
	qboolean reusable;
	uint16_t lights[VK_SOURCE_LIGHT_LIMIT];
	VkBuffer vertex[VK_BUFF_MAX], index;
	VkDeviceSize offsets[VK_BUFF_MAX], indexoffset;
	VkDescriptorBufferInfo entityubo;
	shader_t *material, *ordinary;
	texnums_t tex;
	texid_t envmap;
};
static struct
{
	struct vk_rendertarg *target;
	VkCommandBuffer cmd;
	program_t *program;
	qboolean entitylight, eligible, worldbasis;
	unsigned int width, lights, receivers, receiverlimit;
	int lightindex;
	unsigned short slots[VK_SOURCE_RECEIVER_SLOTS]; // compact receiver index + 1
	struct vk_source_light_record light[VK_SOURCE_LIGHT_LIMIT];
	struct vk_source_light_receiver receiver[VK_SOURCE_RECEIVER_LIMIT];
	struct
	{
		unsigned int callbacks, eligible, queued, overflow, receivers, rejected, fallback, singleton;
		unsigned int receiverfull, receivervariant;
		unsigned int world, ordinary, candidate, groups, lanes, reused, batchhits;
		double modelgen, collect, emit;
		uint64_t worldindices, ordinaryindices, candidateindices, groupindices, laneindices, pairs;
	} stats;
} vk_source_groups;

static qboolean VKBE_SourceLightView(void)
{
	return vk_source_groups.target && vk_source_groups.target == vk.rendertarg &&
		vk_source_groups.cmd == vk.rendertarg->cbuf && !r_refdef.recurse && !r_secondaryview;
}

#include "vk_source_alias_templates.h"

cvar_t vk_source_light_batch_walk = CVARFD("vk_source_light_batch_walk", "0", CVAR_NOTFROMSERVER,
	"Experimental: reuse one sorted opaque Source alias batch walk for eligible shadowless lights.");

static qboolean VKBE_SourceLightReceiver(const shader_t *ordinary)
{
	const batch_t *b = shaderstate.curbatch;
	const shader_t *s = shaderstate.curshader;
	const mesh_t *m = shaderstate.meshlist[0];
	const vbo_t *v = shaderstate.batchvbo;
	const texnums_t *tex = shaderstate.curtexnums;
	const entity_t *e = b ? b->ent : NULL;
	return e && b->buildmeshes == R_GAlias_DrawBatch && e == shaderstate.curentity &&
		e != &r_worldentity && e->rtype == RT_MODEL &&
		e->model && (e->model->engineflags & MDLF_SOURCEPITCH) && e->playerindex < 0 &&
		!(e->flags & ~RF_NOSHADOW) && !e->forcedshader && e->shaderRGBAf[3] == 1 &&
		!(shaderstate.flags & ~BEF_NOSHADOWS) && !shaderstate.forcebeflags &&
		s == b->shader && s->sort == SHADER_SORT_OPAQUE && !s->numdeforms &&
		!(s->flags & (SHADER_BLEND | SHADER_NODRAW | SHADER_NODLIGHT | SHADER_SKY |
			SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH |
			SHADER_HASPORTAL | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)) &&
		s->numpasses && !(s->passes[0].shaderbits & SBITS_ATEST_BITS) &&
		!s->bemoverrides[LSHADER_STANDARD] && !(ordinary->flags & SHADER_HASCURRENTRENDER) && !ordinary->prog->numsamplers && !ordinary->prog->rayquery &&
		(!r_reflectcube.ival || (!TEXLOADED(tex->reflectcube) && !TEXLOADED(tex->reflectmask))) &&
		shaderstate.nummeshes == 1 && !m->numbones && !m->xyz2_array && v && !v->numbones &&
		v->coord.vk.buff && v->indicies.vk.buff && v->texcoord.vk.buff &&
		v->normals.vk.buff && v->svector.vk.buff && v->tvector.vk.buff &&
		(VKBE_ApplyShaderBits(ordinary->passes[0].shaderbits) &
		 (SBITS_BLEND_BITS | SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS | SBITS_MASK_BITS)) ==
		 (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE);
}

static uint64_t VKBE_SourceLightPair(const entity_t *e, unsigned int surface)
{
	uint64_t pair = (uint64_t)(shaderstate.curdlight - cl_dlights) * 0x9e3779b97f4a7c15ull;
	pair ^= ((uint64_t)(e - cl_visedicts) << 16) | surface;
	pair ^= pair >> 30;
	pair *= 0xbf58476d1ce4e5b9ull;
	return pair ^ (pair >> 27);
}

static void VKBE_CountOrdinarySourceLight(unsigned int indices, qboolean candidate)
{
	if (!vk_source_light_group_stats.ival || shaderstate.mode != BEM_LIGHT || !VKBE_SourceLightView())
		return;
	if (shaderstate.curentity == &r_worldentity)
	{
		++vk_source_groups.stats.world;
		vk_source_groups.stats.worldindices += indices;
	}
	else
	{
		++vk_source_groups.stats.ordinary;
		vk_source_groups.stats.ordinaryindices += indices;
		if (candidate)
		{
			++vk_source_groups.stats.candidate;
			vk_source_groups.stats.candidateindices += indices;
			vk_source_groups.stats.pairs += VKBE_SourceLightPair(shaderstate.curbatch->ent, shaderstate.curbatch->user.alias.surfrefs[0]);
		}
	}
}

static unsigned int VKBE_SourceReceiverSlot(const batch_t *b)
{
	unsigned int slot = (((uintptr_t)b->ent >> 4) * 2654435761u + b->user.alias.surfrefs[0]) & (VK_SOURCE_RECEIVER_SLOTS - 1);
	while (vk_source_groups.slots[slot])
	{
		const struct vk_source_light_receiver *r = &vk_source_groups.receiver[vk_source_groups.slots[slot] - 1];
		if (r->entity == b->ent && r->surface == b->user.alias.surfrefs[0])
			break;
		slot = (slot + 1) & (VK_SOURCE_RECEIVER_SLOTS - 1);
	}
	return slot;
}

static qboolean VKBE_SourceReceiverSameTextures(const texnums_t *a, const texnums_t *b)
{
	return a->base == b->base && a->bump == b->bump && a->specular == b->specular &&
		a->upperoverlay == b->upperoverlay && a->loweroverlay == b->loweroverlay &&
		a->reflectcube == b->reflectcube && a->reflectmask == b->reflectmask;
}

static void VKBE_AppendSourceReceiver(struct vk_source_light_receiver *r)
{
	r->lights[r->count++] = vk_source_groups.lightindex;
	if (vk_source_light_group_stats.ival)
		vk_source_groups.stats.pairs += VKBE_SourceLightPair(r->entity, r->surface);
}

// The ordinary model pass still selected this exact entity/surface for this
// light. Reuse only a receiver already admitted by this same ordered run. Any
// barrier clears the lookup; no alias scratch, batch or view state is retained.
static qboolean VKBE_TryReuseSourceReceiver(const batch_t *b)
{
	const texnums_t *tex;
	const shader_t *ordinary;
	struct vk_source_light_receiver *r;
	unsigned int i;
	if (!vk_source_light_receiver_reuse.ival || vk_source_groups.lightindex < 0 || !vk_source_groups.receivers ||
		shaderstate.mode != BEM_LIGHT || shaderstate.forcebeflags || b->buildmeshes != R_GAlias_DrawBatch ||
		!b->ent || (b->ent->flags & ~RF_NOSHADOW) || b->ent->forcedshader || b->ent->shaderRGBAf[3] != 1 ||
		b->shader->remapto != b->shader || !VKBE_SourceLightView())
		return false;
	i = vk_source_groups.slots[VKBE_SourceReceiverSlot(b)];
	if (!i)
		return false;
	r = &vk_source_groups.receiver[i - 1];
	ordinary = shaderstate.active_rtlight ? shaderstate.active_rtlight : shaderstate.shader_rtlight[shaderstate.curlmode];
	if (!r->reusable || !ordinary || (ordinary->flags & SHADER_HASCURRENTRENDER) ||
		r->model != b->ent->model || r->material != b->shader || r->ordinary != ordinary ||
		r->batchflags != b->flags || r->envmap != b->envmap || r->count >= countof(r->lights))
		return false;
	tex = b->skin ? b->skin : b->shader->defaulttextures;
	if (!b->skin && b->shader->numdefaulttextures)
	{
		float time = r_refdef.time - b->ent->shaderTime;
		tex += (int)(b->shader->defaulttextures_fps * time) % b->shader->numdefaulttextures;
	}
	if (!VKBE_SourceReceiverSameTextures(tex, &r->tex))
		return false;
	VKBE_AppendSourceReceiver(r);
	++vk_source_groups.stats.reused;
	return true;
}

static qboolean VKBE_DeferSourceLight(shader_t *ordinary, unsigned int indices, unsigned int first,
	unsigned int vertcount, unsigned int perm, const VkBuffer *buffers, const VkDeviceSize *offsets)
{
	const batch_t *b = shaderstate.curbatch;
	const texnums_t *tex = shaderstate.curtexnums;
	struct vk_source_light_receiver *r;
	unsigned int slot;
	if (vk_source_groups.lightindex < 0 || !VKBE_SourceLightView())
		return false;

	// Per-light generation has already applied the exact alias radius/PVS/LOD tests.
	// Retain buffer bindings (frame lifetime), never the recycled alias mesh/VBO/batch.
	slot = VKBE_SourceReceiverSlot(b);
	if (vk_source_groups.slots[slot])
	{
		r = &vk_source_groups.receiver[vk_source_groups.slots[slot] - 1];
		// A different geometry or skin on the same entity/surface stays ordinary.
		if (r->material != b->shader || r->ordinary != ordinary || r->idxcount != indices || r->idxfirst != first ||
			r->vertexpermu != perm || r->index != shaderstate.batchvbo->indicies.vk.buff ||
			r->indexoffset != shaderstate.batchvbo->indicies.vk.offs ||
			memcmp(r->vertex, buffers, sizeof(r->vertex)) || memcmp(r->offsets, offsets, sizeof(r->offsets)) ||
			!VKBE_SourceReceiverSameTextures(tex, &r->tex) || r->envmap != b->envmap || r->count == countof(r->lights))
		{
			++vk_source_groups.stats.receivervariant;
			return false;
		}
		goto append;
	}
	if (vk_source_groups.receivers == vk_source_groups.receiverlimit)
	{
		++vk_source_groups.stats.receiverfull;
		return false;
	}
	r = &vk_source_groups.receiver[vk_source_groups.receivers++];
	vk_source_groups.slots[slot] = vk_source_groups.receivers;
	r->count = 0;
	r->entity = b->ent;
	r->model = b->ent->model;
	r->batchflags = b->flags;
	// Oversized colour-less VBOs stream a different fallback slice per light.
	r->reusable = shaderstate.batchvbo->colours[0].vk.buff || vertcount <= VK_FALLBACK_VERTICES;
	r->surface = b->user.alias.surfrefs[0];
	r->idxcount = indices;
	r->idxfirst = first;
	r->vertexpermu = perm;
	r->index = shaderstate.batchvbo->indicies.vk.buff;
	r->indexoffset = shaderstate.batchvbo->indicies.vk.offs;
	memcpy(r->vertex, buffers, sizeof(r->vertex));
	memcpy(r->offsets, offsets, sizeof(r->offsets));
	r->entityubo = shaderstate.ubo_entity;
	r->material = b->shader;
	r->ordinary = ordinary;
	r->tex = *tex;
	r->envmap = b->envmap;
	++vk_source_groups.stats.receivers;
append:
	VKBE_AppendSourceReceiver(r);
	return true;
}

void VKBE_SourceLightBarrier(void)
{
	VkDescriptorBufferInfo oldentity, oldlight;
	shader_t *oldshader;
	batch_t descriptorbatch = {0}, *oldbatch;
	texnums_t *oldtex;
	const dlight_t *olddlight;
	unsigned int i, first, j, oldflags;
	double start;
	if (!vk_source_groups.receivers || !VKBE_SourceLightView())
		return;
	start = vk_source_light_group_stats.ival ? Sys_DoubleTime() : 0;

	oldentity = shaderstate.ubo_entity;
	oldlight = shaderstate.ubo_light;
	oldtex = shaderstate.curtexnums;
	oldshader = shaderstate.curshader;
	oldbatch = shaderstate.curbatch;
	for (i = 0; i < MAXRLIGHTMAPS; ++i)
		descriptorbatch.lightmap[i] = -1;
	shaderstate.curbatch = &descriptorbatch;
	olddlight = shaderstate.curdlight;
	oldflags = shaderstate.flags;
	shaderstate.flags = 0; // The only permitted batch flag (NOSHADOWS) does not affect these passes.
	for (i = 0; i < vk_source_groups.receivers; ++i)
	{
		struct vk_source_light_receiver *r = &vk_source_groups.receiver[i];
		shaderpass_t *pass = r->ordinary->passes;
		shaderstate.ubo_entity = r->entityubo;
		shaderstate.curtexnums = &r->tex;
		shaderstate.curshader = r->material;
		descriptorbatch.envmap = r->envmap;
		vk_bound.vertexknown = vk_bound.indexknown = false;
		vkCmdBindIndexBuffer(vk.rendertarg->cbuf, r->index, r->indexoffset, VK_INDEX_TYPE);
		vkCmdBindVertexBuffers(vk.rendertarg->cbuf, 0, VK_BUFF_MAX, r->vertex, r->offsets);
		for (first = 0; first < r->count; first += vk_source_groups.width)
		{
			const unsigned int n = min(vk_source_groups.width, r->count - first);
			const qboolean grouped = n > 1 || vk_source_groups.width == 1;
			if (grouped)
			{
				struct vk_source_light_block *block = VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(*block)),
					&shaderstate.ubo_light.buffer, &shaderstate.ubo_light.offset);
				shaderstate.ubo_light.range = sizeof(*block);
				block->header[0] = n;
				for (j = 0; j < n; ++j)
					block->lanes[j] = vk_source_groups.light[r->lights[first + j]].lane;
				if (BE_TrySetupMeshProgram(vk_source_groups.program, r->ordinary, pass, VKBE_PassShaderFlags(r->ordinary, r->material), r->idxcount, r->vertexpermu, true))
				{
					vkCmdDrawIndexed(vk.rendertarg->cbuf, r->idxcount, 1, r->idxfirst, 0, 0);
					++vk_source_groups.stats.groups;
					vk_source_groups.stats.groupindices += r->idxcount;
					vk_source_groups.stats.lanes += n;
					vk_source_groups.stats.laneindices += (uint64_t)n * r->idxcount;
					continue;
				}
				++vk_source_groups.stats.rejected;
			}

			// Singletons or failed chunks have not been emitted; draw them with the original pipeline.
			for (j = 0; j < n; ++j)
			{
				const struct vk_source_light_record *l = &vk_source_groups.light[r->lights[first + j]];
				shaderstate.ubo_light = l->ubo;
				shaderstate.curdlight = l->light;
				if (BE_SetupMeshProgram(r->ordinary->prog, r->ordinary, pass, VKBE_PassShaderFlags(r->ordinary, r->material), r->idxcount, r->vertexpermu))
				{
					vkCmdDrawIndexed(vk.rendertarg->cbuf, r->idxcount, 1, r->idxfirst, 0, 0);
					if (grouped)
						++vk_source_groups.stats.fallback;
					else
						++vk_source_groups.stats.singleton;
					++vk_source_groups.stats.ordinary;
					vk_source_groups.stats.ordinaryindices += r->idxcount;
					++vk_source_groups.stats.candidate;
					vk_source_groups.stats.candidateindices += r->idxcount;
				}
			}
		}
	}
	shaderstate.flags = oldflags;
	shaderstate.curdlight = olddlight;
	shaderstate.curshader = oldshader;
	shaderstate.curbatch = oldbatch;
	shaderstate.curtexnums = oldtex;
	shaderstate.ubo_entity = oldentity;
	shaderstate.ubo_light = oldlight;
	vk_source_groups.receivers = 0;
	memset(vk_source_groups.slots, 0, sizeof(vk_source_groups.slots));
	if (start)
		vk_source_groups.stats.emit += Sys_DoubleTime() - start;
}

static void VKBE_BeginSourceLightGroups(void)
{
	extern cvar_t r_glsl_pbr;
	if (vk_source_groups.target || (!vk_source_light_groups.ival && !vk_source_light_group_stats.ival) ||
		r_refdef.recurse || r_secondaryview || !r_refdef.playerview || cl.splitclients > 1 || vid.vr ||
		r_refdef.stereomethod != STEREO_OFF || r_refdef.colourmask || R_WireframeAny() ||
		r_lightprepass || shaderstate.shadowpass ||
		(r_refdef.flags & (RDF_NOWORLDMODEL | RDF_NOENTS | RDF_WORLDONLY | RDF_FISHEYE)) ||
		(*r_refdef.rt_destcolour[0].texname && strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")) ||
		*r_refdef.rt_depth.texname ||
		!cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP))
		return;
	vk_source_groups.target = vk.rendertarg;
	vk_source_groups.cmd = vk.rendertarg->cbuf;
	vk_source_groups.lights = 0;
	vk_source_groups.lightindex = -1;
	vk_source_groups.width = bound(1, vk_source_light_groups.ival, VK_SOURCE_LIGHT_WIDTH);
	vk_source_groups.receiverlimit = bound(1, vk_source_light_receiver_limit.ival, VK_SOURCE_RECEIVER_LIMIT);
	vk_source_groups.program = NULL;
	vk_source_groups.worldbasis = !!vk_source_rt_basis.ival;
	vk_source_batchwalk.tried = vk_source_batchwalk.ready = false;
	vk_source_batchwalk.count = 0;
	vk_source_batchcache.num = 0;
	if (vk_source_light_batch_cache.ival)
		memset(vk_source_batchcache.entity, 0, sizeof(vk_source_batchcache.entity));
	memset(&vk_source_groups.stats, 0, sizeof(vk_source_groups.stats));
	if (vk_source_light_groups.ival >= 1 && vk_source_light_groups.ival <= VK_SOURCE_LIGHT_WIDTH && !r_glsl_pbr.ival)
	{
		const qboolean basis = vk_source_groups.worldbasis;
		const char *name = basis ? "rtlight_group_source" : "rtlight_group";
		shader_t *s = shaderstate.shader_rtlight_group[basis];
		if (!s)
			s = shaderstate.shader_rtlight_group[basis] = R_RegisterShader(name, SUF_NONE, basis ?
				"{\nprogram rtlight_group_source\n{\nnodepth\nblendfunc add\n}\n}" :
				"{\nprogram rtlight_group\n{\nnodepth\nblendfunc add\n}\n}");
		if (s && !(s->flags & SHADER_NODRAW) && s->prog && s->prog->vert && s->prog->frag &&
			!s->prog->rayquery && !s->prog->numsamplers)
			vk_source_groups.program = s->prog;
	}
}

static void VKBE_EndSourceLightGroups(void)
{
	static unsigned int views;
	if (!VKBE_SourceLightView())
		return;
	VKBE_SourceLightBarrier();
	if (vk_source_light_group_stats.ival > 0 && ++views % (unsigned int)vk_source_light_group_stats.ival == 0)
	{
		Con_Printf("vk_source_light_groups: mode=%d program=%d format=%d samples=%u rpass=%#x target=%ux%u; callbacks=%u eligible=%u queued=%u overflow=%u receiver-runs=%u late-reject=%u replay=%u singleton=%u\n",
			vk_source_light_groups.ival, !!vk_source_groups.program, vk.rendertarg->colour.vkformat,
			(vk.rendertarg->rpassflags & RP_MULTISAMPLE) ? (unsigned int)vk.multisamplebits : 1u,
			vk.rendertarg->rpassflags, vk.rendertarg->width, vk.rendertarg->height, vk_source_groups.stats.callbacks,
			vk_source_groups.stats.eligible, vk_source_groups.stats.queued, vk_source_groups.stats.overflow,
			vk_source_groups.stats.receivers, vk_source_groups.stats.rejected, vk_source_groups.stats.fallback,
			vk_source_groups.stats.singleton);
		Con_Printf("  emitted draws/indices world=%u/%llu ordinary-entities=%u/%llu ordinary-eligible=%u/%llu grouped=%u/%llu lanes=%u/%llu eligible-pair-checksum=%016llx\n",
			vk_source_groups.stats.world, (unsigned long long)vk_source_groups.stats.worldindices,
			vk_source_groups.stats.ordinary, (unsigned long long)vk_source_groups.stats.ordinaryindices,
			vk_source_groups.stats.candidate, (unsigned long long)vk_source_groups.stats.candidateindices,
			vk_source_groups.stats.groups, (unsigned long long)vk_source_groups.stats.groupindices,
			vk_source_groups.stats.lanes, (unsigned long long)vk_source_groups.stats.laneindices,
			(unsigned long long)vk_source_groups.stats.pairs);
		Con_Printf("  receiver budget=%u; ordinary for capacity=%u or differing bindings=%u\n",
			vk_source_groups.receiverlimit, vk_source_groups.stats.receiverfull, vk_source_groups.stats.receivervariant);
		if (vk_source_light_receiver_reuse.ival)
			Con_Printf("vk_source_light_receiver_reuse: %u checked receiver hits\n", vk_source_groups.stats.reused);
		if (vk_source_light_batch_cache.ival)
			Con_Printf("vk_source_light_batch_cache: %u reused entity batch sets, %u templates\n",
				vk_source_groups.stats.batchhits, vk_source_batchcache.num);
		if (vk_source_light_batch_walk.ival)
			Con_Printf("vk_source_light_batch_walk: tried=%d ready=%d templates=%u\n",
				vk_source_batchwalk.tried, vk_source_batchwalk.ready, vk_source_batchwalk.count);
		Con_Printf("vk_source_light_cpu: %.2f ms model selection; %.2f ms traversal/ordinary submits; %.2f ms grouped emission (emission during traversal is included in both)\n",
			1000 * vk_source_groups.stats.modelgen, 1000 * vk_source_groups.stats.collect, 1000 * vk_source_groups.stats.emit);
	}
	vk_source_groups.target = NULL;
	vk_source_groups.program = NULL;
}

void VKBE_SourceLightEntities(dlight_t *light, const vec3_t colour, const qbyte *pvs)
{
	extern cvar_t gl_specular;
	float radius2, spec;
	unsigned int i;
#ifdef GLQUAKE
	if (VKBE_LampEntities(light, pvs))
		return;	//FTESurf Patch 2762
#endif
	if (!VKBE_SourceLightView())
	{
		VKBE_BaseEntTextures(pvs, NULL);
		return;
	}
	++vk_source_groups.stats.callbacks;
	radius2 = light->radius * light->radius;
	spec = light->lightcolourscales[2] * VKBE_SpecScale(light);	//FTESurf Patch 2184
	vk_source_groups.eligible = shaderstate.mode == BEM_LIGHT && shaderstate.curdlight == light &&
		shaderstate.curlmode == LSHADER_STANDARD && !!shaderstate.active_rtlight == vk_source_groups.worldbasis &&
		shaderstate.shader_rtlight[LSHADER_STANDARD] &&
		shaderstate.shader_rtlight[LSHADER_STANDARD]->prog &&
		!(shaderstate.shader_rtlight[LSHADER_STANDARD]->flags & SHADER_NODRAW) &&
		(light->flags & (LFLAG_SOURCE_RT | LFLAG_NOSHADOWS)) == (LFLAG_SOURCE_RT | LFLAG_NOSHADOWS) &&
		!light->fov && !TEXLOADED(light->cubetexture) && light->radius > 0 && radius2 > 0 && isfinite(radius2) &&
		!light->lightcolourscales[0] && isfinite(light->lightcolourscales[1]) && light->lightcolourscales[1] >= 0 &&
		isfinite(spec) && spec >= 0 && (light->lightcolourscales[1] || spec);
	{	//FTESurf Patch 2201: a light with Source's falloff (GL's P2189) takes the single-light pass, which applies it
		vec4_t attn;
		if (vk_source_groups.eligible && VKBE_LampFalloff(light, attn))
			vk_source_groups.eligible = false;
	}
	for (i = 0; i < 3 && vk_source_groups.eligible; ++i)
		vk_source_groups.eligible = isfinite(light->origin[i]) && isfinite(colour[i]) && colour[i] >= 0;
	if (vk_source_groups.eligible)
	{
		++vk_source_groups.stats.eligible;
		if (vk_source_groups.program && vk_source_groups.lights < VK_SOURCE_LIGHT_LIMIT)
		{
			struct vk_source_light_record *record = &vk_source_groups.light[vk_source_groups.lights];
			memset(&record->lane, 0, sizeof(record->lane));
			VectorCopy(light->origin, record->lane.position_radius2);
			record->lane.position_radius2[3] = radius2;
			VectorCopy(colour, record->lane.colour_diffuse);
			record->lane.colour_diffuse[3] = light->lightcolourscales[1];
			record->lane.specular[0] = spec;
			record->ubo = shaderstate.ubo_light;
			record->light = light;
			vk_source_groups.lightindex = vk_source_groups.lights++;
			++vk_source_groups.stats.queued;
		}
		else if (vk_source_groups.program)
			++vk_source_groups.stats.overflow;
	}
	vk_source_groups.entitylight = true;
	VKBE_BaseEntTextures(pvs, NULL);
	vk_source_groups.entitylight = vk_source_groups.eligible = false;
	vk_source_groups.lightindex = -1;
}
