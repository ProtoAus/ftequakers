/* Included by vk_backend.c. CPU-only records over the world's immutable native
 * index spans: never read or write a view's batch mesh list or PVS chains. */
#define VK_SUN_WORLD_MAX_FACES 65536u
#define VK_SUN_WORLD_MAX_VERTS (2u * 1024 * 1024)
#define VK_SUN_WORLD_CHUNK_FACES 32u
#define VK_SUN_WORLD_CHUNK_INDICES 3072u
#define VK_SUN_WORLD_MAX_DRAWS 1024u
#define VK_SUN_WORLD_MAX_INDICES (3u * 65536)

struct vk_sun_world_face
{
	const batch_t *batch;
	mesh_t *mesh;
};

struct vk_sun_world_chunk
{
	vec3_t mins, maxs;
	const batch_t *batch;
	unsigned int first, count, indices, batchfaces;
	unsigned int batchfirst;	//FTESurf Patch 2940: the first chunk of its batch
};

// The moving-camera list is deliberately larger than a draw list: it also
// includes ineligible chunks and everything that could enter a nearby volume.
// Store indices, not mesh pointers. Its lifetime is that of the world VBO.
#define VK_SUN_NEAR_CHUNKS (4u * VK_SUN_WORLD_MAX_DRAWS)
struct vk_sun_neighborhood
{
	vec3_t mins, maxs, axes[3];
	float radius, halfdepth;
	qboolean clampdepth, valid;
	unsigned int count, indices[VK_SUN_NEAR_CHUNKS];
};

// Only cache geometric overlap. Off-camera chunks can change material,
// acquire a texture or lose eligibility even when the camera hasn't moved.
struct vk_sun_volume
{
	vec3_t origin, axes[3];
	float radius, halfdepth;
	qboolean clampdepth, valid;
	unsigned int count, indices[VK_SUN_WORLD_MAX_DRAWS];
};

static struct
{
	const model_t *owner;
	const msurface_t *surfaces;
	const vbo_t *vbos;
	int first, count, total;
	mesh_t **meshes;
	struct vk_sun_world_chunk *chunks;
	unsigned int generation, nchunks;
	struct vk_sun_volume volume[R_SUN_MAX_CASCADES];
	struct vk_sun_neighborhood nearby[R_SUN_MAX_CASCADES];
	qboolean sky, prepared;
	struct
	{	//FTESurf Patch 2940: VKBE_SourceSunWorldFirst's answers
		const batch_t *batch;
		int first;
	} firsts[2048];
} vk_sun_world;

static void VKBE_ClearSourceSunWorld(void)
{
	unsigned int generation = vk_sun_world.generation;
	BZ_Free(vk_sun_world.meshes);
	BZ_Free(vk_sun_world.chunks);
	memset(&vk_sun_world, 0, sizeof(vk_sun_world));
	vk_sun_world.generation = generation;
}

static void VKBE_InvalidateSourceSunWorldVBO(const vbo_t *vbo)
{
	// Surf_Clear retires a brush model's entire chain, head first, before
	// its CPU face and batch data can be freed or reused.
	if (vbo == vk_sun_world.vbos)
		VKBE_ClearSourceSunWorld();
}

static qboolean VKBE_SourceSunWorldDepthShader(const shader_t *sh)
{
	const program_t *p = sh->prog;
	return p->name && !strcmp(p->name, "depthonly") && !p->numsamplers &&
		p->defaulttextures == (1u << S_DIFFUSE) && !p->rayquery && !p->geom && !p->tess &&
		!(sh->flags & (SHADER_NEEDSARRAYS | SHADER_HASCURRENTRENDER));
}

static qboolean VKBE_SourceSunWorldBuffers(const vbo_t *vbo)
{
	// All bindings in the stock depth draw must be resident, including arrays
	// it binds but doesn't read. Don't trigger any of the streaming fallbacks.
	return vbo && !vbo->numbones && vbo->coord.vk.buff && vbo->indicies.vk.buff &&
		vbo->texcoord.vk.buff && vbo->lmcoord[0].vk.buff && vbo->colours[0].vk.buff &&
		vbo->normals.vk.buff && vbo->svector.vk.buff && vbo->tvector.vk.buff;
}

static qboolean VKBE_SourceSunWorldFace(const msurface_t *surf)
{
	const batch_t *b = surf->sbatch;
	const mesh_t *m = surf->mesh;
	const vbo_t *vbo;

	// This caller scans only model 0 of a Source BSP. In that format the
	// loader uses SURF_DRAWBACKGROUND as SURF_OFFNODE (leaf-owned geometry),
	// not as a material exclusion. The usual sky/tool and batch gates still apply.
	if (surf->flags & (SURF_DRAWSKY | SURF_DRAWSKYBOX | SURF_DRAWTURB | SURF_DRAWALPHA |
			SURF_NODRAW | SURF_DRAWSPRITE | SURF_DETACHED) || surf->fog ||
		!surf->texinfo || (surf->texinfo->flags & TI_NODRAW) || !b ||
		!b->user.bmodel.sortsequence || b->buildmeshes || b->ent != &r_worldentity || b->fog ||
		!m || !m->xyz_array || m->xyz2_array || m->numbones || m->numindexes < 3 ||
		m->numindexes % 3 || m->numvertexes <= 0)
		return false;
	vbo = b->vbo;
	return VKBE_SourceSunWorldBuffers(vbo) &&
		m->vbofirstelement <= vbo->indexcount && (unsigned int)m->numindexes <= vbo->indexcount - m->vbofirstelement &&
		m->vbofirstvert <= vbo->vertcount && (unsigned int)m->numvertexes <= vbo->vertcount - m->vbofirstvert;
}

// 1: draw it. 0: never a resident caster. -1: a caster whose texture is not
// resident yet; the depth pass binds it, so its cell must not light live.
static int VKBE_SourceSunWorldMaterial(const batch_t *b)
{
	const shader_t *sh = b->shader;
	unsigned int frame;
	// Recheck live materials on each selected span so shader reloads and
	// asynchronous texture completion never depend on cached material state.
	// BEF_DISPLACEMENT labels static Source terrain for wireframe filtering;
	// unlike a deforming shader it doesn't change the resident depth mesh.
	if (!sh || sh->remapto != sh || !sh->numpasses || (b->flags & ~BEF_DISPLACEMENT) || b->skin ||
		sh->fog_dist || sh->decalsize[0] || sh->decalsize[1] || sh->wireframe ||
		sh->bemoverrides[bemoverride_fog] || (sh->flags & (SHADER_NOSHADOWS | SHADER_NEEDSARRAYS |
			SHADER_HASDISPLACEMENT | SHADER_HASREFRACTDEPTH | SHADER_HASPORTAL)) ||
		!VKBE_SourceSunOpaque(b, sh, sh->prog, sh->passes[0].shaderbits) ||
		sh->prog->geom || sh->prog->tess || sh->prog->rayquery || (VKBE_SunNameFacts(sh->prog) & SUNNAME_CUTANYCASE) || !sh->defaulttextures ||
		!VKBE_SourceSunWorldBuffers(b->vbo))
		return 0;
	// The draw binds the animation frame current at draw time (VKBE_SelectEntity):
	// all of them must be usable. Zero frames means defaulttextures itself.
	for (frame = 0; frame < (unsigned int)max(1, sh->numdefaulttextures); frame++)
	{
		texid_t base = sh->defaulttextures[frame].base;
		if (!base || (base->flags & IF_RENDERTARGET))
			return 0;
		if (!TEXLOADED(base) || !base->vkimage || base->vkimage->type != PTI_2D || !base->vkimage->view ||
				!base->vkimage->sampler || base->vkimage->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
			return base->status == TEX_FAILED ? 0 : -1;
	}
	return 1;
}

static int VKBE_SourceSunWorldFaceOrder(const void *a, const void *b)
{
	const struct vk_sun_world_face *x = a, *y = b;
	uintptr_t bx = (uintptr_t)x->batch, by = (uintptr_t)y->batch;
	if (bx != by)
		return (bx > by) - (bx < by);
	return (x->mesh->vbofirstelement > y->mesh->vbofirstelement) -
		(x->mesh->vbofirstelement < y->mesh->vbofirstelement);
}

static qboolean VKBE_SourceSunWorldHasSky(const model_t *w)
{
	const msurface_t *surf;
	int i;

	if (!w || w->loadstate != MLS_LOADED || w->type != mod_brush ||
		!(w->engineflags & MDLF_SOURCEBSP) || w->submodelof || !w->surfaces || !w->vbos)
		return false;
	if (vk_sun_world.owner == w && vk_sun_world.surfaces == w->surfaces && vk_sun_world.vbos == w->vbos &&
		vk_sun_world.first == w->firstmodelsurface && vk_sun_world.count == w->nummodelsurfaces &&
		vk_sun_world.total == w->numsurfaces)
		return vk_sun_world.sky;

	VKBE_ClearSourceSunWorld();
	vk_sun_world.owner = w;
	vk_sun_world.surfaces = w->surfaces;
	vk_sun_world.vbos = w->vbos;
	vk_sun_world.first = w->firstmodelsurface;
	vk_sun_world.count = w->nummodelsurfaces;
	vk_sun_world.total = w->numsurfaces;
	if (w->firstmodelsurface < 0 || w->firstmodelsurface > w->numsurfaces || w->nummodelsurfaces <= 0 ||
		w->nummodelsurfaces > w->numsurfaces - w->firstmodelsurface)
		return false;

	// A skyname or an authored sun entity isn't enough: require actual sky
	// in the static BSP before either the visible fallback or chunks can cast.
	surf = w->surfaces + w->firstmodelsurface;
	for (i = 0; i < w->nummodelsurfaces; ++i)
		if (surf[i].flags & (SURF_DRAWSKY | SURF_DRAWSKYBOX))
		{
			vk_sun_world.sky = true;
			break;
		}
	return vk_sun_world.sky;
}

static qboolean VKBE_PrepareSourceSunWorld(const model_t *w)
{
	struct vk_sun_world_face *faces;
	const msurface_t *surf;
	struct vk_sun_world_chunk *ch = NULL;
	unsigned int i, n = 0, verts = 0, end = 0;

	if (!VKBE_SourceSunWorldHasSky(w) || w->nummodelsurfaces > (int)VK_SUN_WORLD_MAX_FACES)
		return false;
	if (vk_sun_world.prepared)
		return vk_sun_world.nchunks != 0;
	vk_sun_world.prepared = true;
	memset(vk_sun_world.firsts, 0, sizeof(vk_sun_world.firsts));
	vk_sun_world.generation++;
	surf = w->surfaces + w->firstmodelsurface;
	faces = BZF_Malloc(w->nummodelsurfaces * sizeof(*faces));
	if (!faces)
		return false;
	for (i = 0; i < w->nummodelsurfaces; ++i)
	{
		mesh_t *m = surf[i].mesh;
		unsigned int j;
		if (!VKBE_SourceSunWorldFace(surf + i))
			continue;
		if ((unsigned int)m->numvertexes > VK_SUN_WORLD_MAX_VERTS - verts)
			goto fail;
		verts += m->numvertexes;
		for (j = 0; j < m->numvertexes; ++j)
			if (!isfinite(m->xyz_array[j][0]) || !isfinite(m->xyz_array[j][1]) || !isfinite(m->xyz_array[j][2]))
				break;
		if (j != m->numvertexes)
			continue;
		faces[n++] = (struct vk_sun_world_face){surf[i].sbatch, m};
	}
	if (!n)
		goto fail;

	qsort(faces, n, sizeof(*faces), VKBE_SourceSunWorldFaceOrder);
	vk_sun_world.meshes = BZF_Malloc(n * sizeof(*vk_sun_world.meshes));
	vk_sun_world.chunks = BZF_Malloc(n * sizeof(*vk_sun_world.chunks));
	if (!vk_sun_world.meshes || !vk_sun_world.chunks)
		goto fail;
	for (i = 0; i < n; ++i)
	{
		mesh_t *m = faces[i].mesh;
		unsigned int j;
		if (i && faces[i].batch == faces[i-1].batch && m->vbofirstelement < end)
		{
			// A duplicated face or overlapping range has no independent ownership.
			vk_sun_world.nchunks = 0;
			goto fail;
		}
		if (!ch || faces[i].batch != ch->batch || m->vbofirstelement != end ||
			ch->count == VK_SUN_WORLD_CHUNK_FACES || ch->indices + m->numindexes > VK_SUN_WORLD_CHUNK_INDICES)
		{
			ch = vk_sun_world.chunks + vk_sun_world.nchunks++;
			ch->batch = faces[i].batch;
			ch->first = i;
			ch->count = ch->indices = 0;
			VectorCopy(m->xyz_array[0], ch->mins);
			VectorCopy(m->xyz_array[0], ch->maxs);
		}
		for (j = 0; j < m->numvertexes; ++j)
			AddPointToBounds(m->xyz_array[j], ch->mins, ch->maxs);
		ch->count++;
		ch->indices += m->numindexes;
		vk_sun_world.meshes[i] = m;
		end = m->vbofirstelement + m->numindexes;
	}
	// A partial cache must not suppress a camera batch containing excluded
	// meshes. The loader packs exactly maxmeshes into each resident batch.
	for (i = 0; i < vk_sun_world.nchunks; )
	{
		unsigned int first = i, count = 0;
		do
			count += vk_sun_world.chunks[i++].count;
		while (i < vk_sun_world.nchunks && vk_sun_world.chunks[i].batch == vk_sun_world.chunks[first].batch);
		for (n = first; first < i; ++first)
		{
			vk_sun_world.chunks[first].batchfaces = count;
			vk_sun_world.chunks[first].batchfirst = n;
		}
	}
	BZ_Free(faces);
	return true;

fail:
	BZ_Free(faces);
	BZ_Free(vk_sun_world.meshes);
	BZ_Free(vk_sun_world.chunks);
	vk_sun_world.meshes = NULL;
	vk_sun_world.chunks = NULL;
	return false;
}

static inline qboolean VKBE_SourceSunOverlapBox(const struct vk_sun_world_chunk *ch, const vec3_t mins,
	const vec3_t maxs, const vec3_t axes[3], float radius, float halfdepth, qboolean clampdepth)
{
	int i, j;
	// Axis 0 points away from the sun. Only a depth-clamped pipeline can
	// retain casters beyond the sunward plane (GL Sh_DrawSunWorldChunks).
	// Compare AABB support points in double precision with an inclusive one-unit pad.
	for (i = 0; i < 3; ++i)
	{
		double lo = 0, hi = 0, limit = (i ? radius : halfdepth) + 1.0;
		for (j = 0; j < 3; ++j)
		{
			double axis = axes[i][j];
			// Bound (chunk - origin) over the entire origin box, per sign.
			// Equal min/max recovers the exact test without changing its math.
			lo += axis * (axis >= 0 ? (double)ch->mins[j] - maxs[j] : (double)ch->maxs[j] - mins[j]);
			hi += axis * (axis >= 0 ? (double)ch->maxs[j] - mins[j] : (double)ch->mins[j] - maxs[j]);
		}
		if (lo > limit || ((i || !clampdepth) && hi < -limit))
			return false;
	}
	return true;
}

static qboolean VKBE_SourceSunWorldOverlap(const struct vk_sun_world_chunk *ch, const vec3_t origin,
	const vec3_t axes[3], float radius, float halfdepth, qboolean clampdepth)
{
	return VKBE_SourceSunOverlapBox(ch, origin, origin, axes, radius, halfdepth, clampdepth);
}

// 0: camera only; 1: legacy near cell; 2: all cells; 3: all plus
// depth clamp. Keep auto scoped to the same live full-effects views.
static int VKBE_SourceSunWorldMode(int requested, qboolean fullfx, qboolean debug, qboolean bsp, qboolean depthclamp)
{
	if (requested == -1)
		requested = bsp && fullfx ? 3 : 0;
	if ((!bsp && !debug) || requested < 1 || requested > 3)
		return 0;
	return requested == 3 && !depthclamp ? 2 : requested;
}

static qboolean VKBE_SourceSunVolumeMatches(const struct vk_sun_volume *v, const vec3_t origin,
	const vec3_t axes[3], float radius, float halfdepth, qboolean clampdepth)
{
	return v && v->valid && v->radius == radius && v->halfdepth == halfdepth && v->clampdepth == clampdepth &&
		!memcmp(v->origin, origin, sizeof(v->origin)) && !memcmp(v->axes, axes, sizeof(v->axes));
}

// The snapped centre changes with movement. Keep a conservative, ordered
// list for a box of nearby centres and re-test it at each actual centre.
// Too many overlaps? Remember that fact for the box but use the full scan.
static qboolean VKBE_SourceSunNearby(struct vk_sun_neighborhood *box, const vec3_t origin,
	const vec3_t axes[3], float radius, float halfdepth, qboolean clampdepth)
{
	unsigned int i;
	if (box->valid && box->radius == radius && box->halfdepth == halfdepth &&
		box->clampdepth == clampdepth && !memcmp(box->axes, axes, sizeof(box->axes)))
	{
		for (i = 0; i < 3; i++)
			if (!(origin[i] >= box->mins[i] && origin[i] <= box->maxs[i]))
				break;
		if (i == 3)
			return true;
	}
	for (i = 0; i < 3; i++)
	{
		box->mins[i] = origin[i] - 64;
		box->maxs[i] = origin[i] + 64;
	}
	memcpy(box->axes, axes, sizeof(box->axes));
	box->radius = radius;
	box->halfdepth = halfdepth;
	box->clampdepth = clampdepth;
	box->count = 0;
	for (i = 0; i < vk_sun_world.nchunks; i++)
	{
		if (!VKBE_SourceSunOverlapBox(&vk_sun_world.chunks[i], box->mins, box->maxs, axes, radius, halfdepth, clampdepth))
			continue;
		if (box->count == countof(box->indices))
		{
			box->count++;
			break;
		}
		box->indices[box->count++] = i;
	}
	box->valid = true;
	return false;
}

struct vk_sun_query
{
	qboolean exact, nearby;
	unsigned int tested;
	unsigned int pending;	// overlapping chunks whose material could not be drawn yet
};

static int VKBE_SourceSunWorldSelect(const vec3_t origin, const vec3_t axes[3], float radius, float halfdepth,
	qboolean clampdepth, const struct vk_sun_world_chunk **selected, unsigned int *indices,
	struct vk_sun_volume *v, struct vk_sun_neighborhood *box, struct vk_sun_query *query)
{
	const batch_t *previous = NULL;
	const unsigned int *list = NULL;
	int eligible = 0;
	unsigned int i, n = 0, candidates = 0, count = vk_sun_world.nchunks;
	query->nearby = false;
	query->pending = 0;
	query->exact = VKBE_SourceSunVolumeMatches(v, origin, axes, radius, halfdepth, clampdepth);
	if (query->exact)
	{
		list = v->indices;
		count = v->count;
	}
	else
	{
		if (v)
			v->valid = false;
		if (box)
		{
			qboolean reused = VKBE_SourceSunNearby(box, origin, axes, radius, halfdepth, clampdepth);
			if (box->count <= countof(box->indices))
			{
				list = box->indices;
				count = box->count;
				query->nearby = reused;
			}
		}
	}
	query->tested = query->exact ? 0 : count;
	*indices = 0;
	for (i = 0; i < count; ++i)
	{
		const struct vk_sun_world_chunk *ch = &vk_sun_world.chunks[list ? list[i] : i];
		if (!query->exact)
		{
			if (!VKBE_SourceSunWorldOverlap(ch, origin, axes, radius, halfdepth, clampdepth))
				continue;
			if (v && candidates < countof(v->indices))
				v->indices[candidates] = list ? list[i] : i;
			candidates++;
		}
		// Chunks of a batch are adjacent, and selection never issues a draw.
		if (ch->batch != previous)
		{
			previous = ch->batch;
			eligible = VKBE_SourceSunWorldMaterial(previous);
		}
		if (eligible <= 0)
		{
			query->pending += eligible < 0;
			continue;
		}
		if (n == VK_SUN_WORLD_MAX_DRAWS || ch->indices > VK_SUN_WORLD_MAX_INDICES - *indices)
			return -1;
		selected[n++] = ch;
		*indices += ch->indices;
	}
	// An overflowing geometric list can still yield a valid draw list above.
	// Never publish a prefix; an empty, fully scanned volume is cacheable.
	if (v && !query->exact && candidates <= countof(v->indices))
	{
		memcpy(v->origin, origin, sizeof(v->origin));
		memcpy(v->axes, axes, sizeof(v->axes));
		v->radius = radius;
		v->halfdepth = halfdepth;
		v->clampdepth = clampdepth;
		v->count = candidates;
		v->valid = true;
	}
	return n;
}

// Zero is an empty, successfully evaluated light volume. Negative results
// mean an unavailable cache or a rejected selection, not empty space.
static qboolean VKBE_SourceSunCellIncomplete(int count, qboolean complete)
{
	return count < 0 || (count > 0 && !complete);
}

// FTESurf Patch 2940: a batch's first chunk, -1 for none, and a cell's selection as one bit for each batch, by its first chunk: a
// search through both for every batch in view and every cell took longer than drawing them.
static int VKBE_SourceSunWorldFirst(const batch_t *batch)
{	// Chunks have the same (batch, first index) order as the sorted faces.
	const unsigned int h = (unsigned int)(((uint64_t)(uintptr_t)batch * UINT64_C(11400714819323198485)) >> 53);
	unsigned int lo = 0, hi = vk_sun_world.nchunks;
	if (vk_sun_world.firsts[h].batch == batch && (vk_source_sun_reuse.ival & 4))
		return vk_sun_world.firsts[h].first;
	while (lo < hi)
	{
		unsigned int mid = lo + (hi - lo) / 2;
		if ((uintptr_t)vk_sun_world.chunks[mid].batch < (uintptr_t)batch)
			lo = mid + 1;
		else
			hi = mid;
	}
	vk_sun_world.firsts[h].batch = batch;
	return vk_sun_world.firsts[h].first = lo < vk_sun_world.nchunks && vk_sun_world.chunks[lo].batch == batch ? (int)lo : -1;
}
static void VKBE_SourceSunWorldMark(unsigned int *marks, const struct vk_sun_world_chunk **selected, int count)
{
	int i;
	memset(marks, 0, (vk_sun_world.nchunks + 31) / 32 * sizeof(*marks));
	for (i = 0; i < count; ++i)
		marks[selected[i]->batchfirst >> 5] |= 1u << (selected[i]->batchfirst & 31);
}

// The selection preserves the cache's ordering by batch address. Only
// replace a visible batch when the full set of its meshes was eligible.
static qboolean VKBE_SourceSunWorldCovers(const struct vk_sun_world_chunk **selected, int count, const unsigned int *marks, const batch_t *batch)
{
	int first = 0;
	if (marks)
	{
		first = VKBE_SourceSunWorldFirst(batch);
		return first >= 0 && (marks[first >> 5] >> (first & 31) & 1) && vk_sun_world.chunks[first].batchfaces == batch->maxmeshes;
	}
	while (first < count)
	{
		int mid = first + (count - first) / 2;
		const struct vk_sun_world_chunk *ch = selected[mid];
		if (ch->batch == batch)
			return ch->batchfaces == batch->maxmeshes;
		if ((uintptr_t)ch->batch < (uintptr_t)batch)
			first = mid + 1;
		else
			count = mid;
	}
	return false;
}

// Even with a complete cell, a visible batch absent from the selection
// normally goes through the fallback. Skip it only if we know every face
// and none can reach this cell in light-space XY. Ignore depth entirely:
// depth-clamped casters beyond the clip planes can still write the atlas.
static qboolean VKBE_SourceSunWorldOutside(const batch_t *batch, const vec3_t origin,
	const vec3_t axes[3], float radius)
{
	const struct vk_sun_world_chunk *chunks = vk_sun_world.chunks;
	int lo = VKBE_SourceSunWorldFirst(batch);
	if (lo < 0 || !batch->maxmeshes || chunks[lo].batchfaces != batch->maxmeshes)
		return false;
	for (; lo < (int)vk_sun_world.nchunks && chunks[lo].batch == batch; ++lo)
		if (VKBE_SourceSunWorldOverlap(&chunks[lo], origin, axes, radius, INFINITY, false))
			return false;
	return true;
}

// An offscreen scene can submit before staged copies at frame end. Never
// introduce an upload dependency or a buffer rollover for shadow batching.
static qboolean VKBE_SourceSunStreamFits(const struct dynbuffer *b, unsigned int indices)
{
	return b && b->ptr && b->stagingcoherent && b->renderbuf == b->stagingbuf && !b->devicebuf &&
		b->offset <= b->size && indices <= (b->size - b->offset) / sizeof(index_t);
}

static qboolean VKBE_SourceSunCanStream(unsigned int indices)
{
	VkBuffer buffer;
	VkDeviceSize offset;
	if ((vk_usedynamicstaging & (1u << DB_EBO)) || dynbuf_info[DB_EBO].align)
		return false;
	// Materialize the pool without reserving bytes. The complete selected
	// list bounds all packed runs; no other pass allocates between them.
	if (!vk.dynbuf[DB_EBO])
		VKBE_AllocateStreamingSpace(DB_EBO, 0, &buffer, &offset);
	return VKBE_SourceSunStreamFits(vk.dynbuf[DB_EBO], indices);
}

// Only the stock opaque depth shader ignores material texture inputs. World
// selection already rejects overrides, alpha, offsets, deforms and nonresident
// arrays. VKBE_PassShaderFlags still takes culling from the original material.
static qboolean VKBE_SourceSunJoin(const batch_t *head, const struct vk_sun_world_chunk *ch, unsigned int space)
{
	unsigned int j;
	if (ch->count > space || ch->batch->vbo != head->vbo ||
		((ch->batch->shader->flags ^ head->shader->flags) & (SHADER_CULL_FRONT | SHADER_CULL_BACK)))
		return false;
	// Nonconsecutive GPU spans go through BE_PackWorldIndices.
	for (j = 0; j < ch->count; j++)
		if (!vk_sun_world.meshes[ch->first + j]->indexes)
			return false;
	return true;
}

static int VKBE_DrawSourceSunWorld(const struct vk_sun_world_chunk **selected, int count, qboolean join, qboolean *complete)
{
	// Scratch lives only until synchronous SubmitBatch packs the selected
	// indices. Never touch the camera's mesh list or key a cache on a copy.
	static mesh_t *run[4096];
	int i, firstdraw = rquant[RQUANT_DRAWS];
	*complete = count > 0;
	for (i = 0; i < count; ++i)
	{
		const struct vk_sun_world_chunk *ch = selected[i];
		batch_t draw = *ch->batch;
		int before = rquant[RQUANT_DRAWS];
		draw.next = NULL;
		draw.mesh = vk_sun_world.meshes + ch->first;
		draw.firstmesh = 0;
		draw.meshes = ch->count;
		if (join && VKBE_SourceSunJoin(ch->batch, ch, countof(run)))
		{
			while (i+1 < count && VKBE_SourceSunJoin(ch->batch, selected[i+1], countof(run)-draw.meshes))
			{
				const struct vk_sun_world_chunk *next = selected[++i];
				if (draw.mesh != run)
				{
					memcpy(run, draw.mesh, draw.meshes * sizeof(*run));
					draw.mesh = run;
				}
				memcpy(run + draw.meshes, vk_sun_world.meshes + next->first, next->count * sizeof(*run));
				draw.meshes += next->count;
			}
		}
		draw.user.bmodel.sortsequence = 0;
		VKBE_SubmitBatch(&draw);
		shaderstate.curbatch = NULL;
		// A rejected run (e.g. descriptor allocation failed) cannot cover
		// visible geometry. Keep counting successful draws for the atlas,
		// but fall back to the full visible list for this cell.
		if (rquant[RQUANT_DRAWS] == before)
			*complete = false;
	}
	return rquant[RQUANT_DRAWS] - firstdraw;
}
