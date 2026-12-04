/* Private to vk_backend.c, in the ordinary Source realtime light pass. */
#define VK_SOURCE_BATCH_TEMPLATES 16384
#define VK_SOURCE_BATCH_ENTITIES 32768
static struct
{
	qboolean building;
	unsigned int num, capacity;
	struct { unsigned int first, count; qboolean ready; } entity[VK_SOURCE_BATCH_ENTITIES];
	struct vk_source_batch_template { batch_t batch; unsigned int sort; } *data;
} vk_source_batchcache;

// View-local cache, backed by a separate probe pool. An overflowing or
// unsupported probe must not consume slots from the ordinary batch pool.
static struct
{
	qboolean tried, ready, uncull;
	unsigned int count;
	const qbyte *pvs;
	const int *areas;
	batch_t *pool;
	const batch_t *sorted[VK_SOURCE_BATCH_TEMPLATES];
	const batch_t *visible[VK_SOURCE_BATCH_TEMPLATES];
} vk_source_batchwalk;

static void VKBE_ClearSourceBatchCache(void)
{
	BZ_Free(vk_source_batchwalk.pool);
	memset(&vk_source_batchwalk, 0, sizeof(vk_source_batchwalk));
	BZ_Free(vk_source_batchcache.data);
	vk_source_batchcache.data = NULL;
	vk_source_batchcache.capacity = vk_source_batchcache.num = 0;
	vk_source_batchcache.building = false;
}

static batch_t VKBE_CopySourceAliasTemplate(const batch_t *b)
{
	// The temporary batch's unbuilt mesh/unused union tail aren't inputs.
	batch_t copy = {
		.meshes = b->meshes, .firstmesh = b->firstmesh,
		.shader = b->shader, .ent = b->ent, .envmap = b->envmap,
#if defined(Q3BSPS) || defined(RFBSPS)
		.fog = b->fog,
#endif
		.flags = b->flags, .skin = b->skin, .buildmeshes = b->buildmeshes,
	};
	copy.user.alias.surfrefs[0] = b->user.alias.surfrefs[0];
	memcpy(copy.lightmap, b->lightmap, sizeof(copy.lightmap));
	memcpy(copy.lmlightstyle, b->lmlightstyle, sizeof(copy.lmlightstyle));
	return copy;
}

qboolean VKBE_SourceAliasBatches(unsigned int entindex, entity_t *ent, batch_t **batches)
{
	batch_t *heads[SHADER_SORT_COUNT], *b;
	unsigned int i, s, first;
	if (!vk_source_batchcache.building || entindex >= VK_SOURCE_BATCH_ENTITIES ||
		ent->rtype != RT_MODEL || !ent->model || !(ent->model->engineflags & MDLF_SOURCEPITCH) ||
		(ent->flags & ~RF_NOSHADOW) || ent->playerindex >= 0 || ent->forcedshader
#ifdef HEXEN2
		|| (ent->drawflags & DRF_TRANSLUCENT)
#endif
#ifdef SKELETALMODELS
		|| ent->framestate.bonestate
#endif
		)
		return false;
	/* This is the stock alias light cull for the guarded subset. Do not
	 * cache an empty result due to this light not touching the entity. */
	if (VKBE_LightCullModel(ent->origin, ent->model))
		return true;
	if (vk_source_batchcache.entity[entindex].ready)
	{
		first = vk_source_batchcache.entity[entindex].first;
		i = first + vk_source_batchcache.entity[entindex].count;
		if (i != first)
		{
			/* Use the conventional path on overflow: it decides truncation
			 * and carries the high-water mark forward for normal pool growth. */
			if (shaderstate.wbatch > shaderstate.maxwbatches || i - first > shaderstate.maxwbatches - shaderstate.wbatch)
				return false;
			while (i > first)
			{
				--i;
				b = VKBE_GetTempBatch();
				s = vk_source_batchcache.data[i].sort;
				*b = vk_source_batchcache.data[i].batch;
				b->next = batches[s];
				batches[s] = b;
			}
		}
		++vk_source_groups.stats.batchhits;
		return true;
	}
	if (vk_source_batchcache.num == VK_SOURCE_BATCH_TEMPLATES)
		return false;
	memcpy(heads, batches, sizeof(heads));
	R_GAlias_GenerateBatches(ent, batches);
	if (shaderstate.wbatch > shaderstate.maxwbatches)
		return true;
	first = i = vk_source_batchcache.num;
	for (s = 0; s < SHADER_SORT_COUNT; ++s)
	for (b = batches[s]; b && b != heads[s]; b = b->next)
	{
		if (i == VK_SOURCE_BATCH_TEMPLATES || b->buildmeshes != R_GAlias_DrawBatch ||
			!b->shader || b->shader->remapto != b->shader)
			return true;
		if (i == vk_source_batchcache.capacity)
		{
			const unsigned int capacity = min(VK_SOURCE_BATCH_TEMPLATES, max(1024, i * 2));
			vk_source_batchcache.data = BZ_Realloc(vk_source_batchcache.data,
				capacity * sizeof(*vk_source_batchcache.data));
			vk_source_batchcache.capacity = capacity;
		}
		vk_source_batchcache.data[i].batch = VKBE_CopySourceAliasTemplate(b);
		vk_source_batchcache.data[i++].sort = s;
	}
	vk_source_batchcache.num = i;
	vk_source_batchcache.entity[entindex].first = first;
	vk_source_batchcache.entity[entindex].count = i - first;
	vk_source_batchcache.entity[entindex].ready = true;
	return true;
}
