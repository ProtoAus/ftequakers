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
	unsigned int first, count, indices;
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
	qboolean sky, prepared;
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

static qboolean VKBE_SourceSunWorldMaterial(const batch_t *b)
{
	const shader_t *sh = b->shader;
	texid_t base;
	// Recheck live materials on each selected span so shader reloads and
	// asynchronous texture completion never depend on cached material state.
	if (!sh || sh->remapto != sh || !sh->numpasses || b->flags || b->skin ||
		sh->fog_dist || sh->decalsize[0] || sh->decalsize[1] || sh->wireframe ||
		sh->bemoverrides[bemoverride_fog] || (sh->flags & (SHADER_NOSHADOWS | SHADER_NEEDSARRAYS |
			SHADER_HASDISPLACEMENT | SHADER_HASREFRACTDEPTH | SHADER_HASPORTAL)) ||
		!VKBE_SourceSunOpaque(b, sh, sh->prog, sh->passes[0].shaderbits) ||
		sh->prog->geom || sh->prog->tess || sh->prog->rayquery || Q_strcasestr(sh->prog->name, "#mask") ||
		Q_strcasestr(sh->prog->name, "#alpha") || !sh->defaulttextures || sh->numdefaulttextures > 1 ||
		!VKBE_SourceSunWorldBuffers(b->vbo))
		return false;
	base = sh->defaulttextures->base;
	return TEXLOADED(base) && !(base->flags & IF_RENDERTARGET) && base->vkimage &&
		base->vkimage->type == PTI_2D && base->vkimage->view && base->vkimage->sampler &&
		base->vkimage->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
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

static qboolean VKBE_SourceSunWorldOverlap(const struct vk_sun_world_chunk *ch, const vec3_t origin,
	const vec3_t axes[3], float radius, float halfdepth)
{
	int i, j;
	// Unlike GL's depth-clamped chunks, Vulkan clips at BOTH depth planes.
	// Compare AABB support points in double precision with an inclusive one-unit pad.
	for (i = 0; i < 3; ++i)
	{
		double lo = 0, hi = 0, limit = (i ? radius : halfdepth) + 1.0;
		for (j = 0; j < 3; ++j)
		{
			double axis = axes[i][j];
			lo += axis * ((double)(axis >= 0 ? ch->mins[j] : ch->maxs[j]) - origin[j]);
			hi += axis * ((double)(axis >= 0 ? ch->maxs[j] : ch->mins[j]) - origin[j]);
		}
		if (lo > limit || hi < -limit)
			return false;
	}
	return true;
}

static qboolean VKBE_SourceSunWorldTrial(qboolean debug, qboolean live)
{
	if (vk_source_sun_world_chunks.ival == -1)
		return live && vk_source_effects_active.ival;
	return vk_source_sun_world_chunks.ival && (debug || live);
}

static int VKBE_SourceSunWorldSelect(const vec3_t origin, const vec3_t axes[3], float radius, float halfdepth,
	const struct vk_sun_world_chunk **selected, unsigned int *indices)
{
	unsigned int i, n = 0;
	*indices = 0;
	for (i = 0; i < vk_sun_world.nchunks; ++i)
	{
		const struct vk_sun_world_chunk *ch = &vk_sun_world.chunks[i];
		if (!VKBE_SourceSunWorldOverlap(ch, origin, axes, radius, halfdepth) || !VKBE_SourceSunWorldMaterial(ch->batch))
			continue;
		// Do not submit a truncated list, which could arbitrarily drop camera casters.
		if (n == VK_SUN_WORLD_MAX_DRAWS || ch->indices > VK_SUN_WORLD_MAX_INDICES - *indices)
			return -1;
		selected[n++] = ch;
		*indices += ch->indices;
	}
	return n;
}

static int VKBE_DrawSourceSunWorld(const struct vk_sun_world_chunk **selected, int count)
{
	int i, firstdraw = rquant[RQUANT_DRAWS];
	for (i = 0; i < count; ++i)
	{
		const struct vk_sun_world_chunk *ch = selected[i];
		batch_t draw = *ch->batch;
		// Every span is contiguous in one resident VBO; no index packing/cache.
		draw.next = NULL;
		draw.mesh = vk_sun_world.meshes + ch->first;
		draw.firstmesh = 0;
		draw.meshes = ch->count;
		draw.user.bmodel.sortsequence = 0; // Never use a temporary as a scene index-cache key.
		VKBE_SubmitBatch(&draw);
		shaderstate.curbatch = NULL;
	}
	return rquant[RQUANT_DRAWS] - firstdraw;
}
