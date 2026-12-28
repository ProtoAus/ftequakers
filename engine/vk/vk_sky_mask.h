// FTESurf Patch 3022: a 3D sky is shaded only where it shows (included by vk_backend.c).
// The 3D sky is drawn first, whole, and the map over it: surf_garden shaded six screens of leaves that its walls then
// covered. Here the map's plain walls go into the depth buffer first, at the nearest depth there is, so the sky fails the
// depth test behind them. The depth is cleared before the map itself is drawn, as it always was: no pixel of it changes.
// Safe because a Source sky face is a hole (P1698): a wall in this list is drawn by the main view wherever nothing is nearer.
cvar_t vk_sky_mask = CVARFD("vk_sky_mask", "1", CVAR_NOTFROMSERVER,
	"Vulkan: draws the 3D sky of a map only where walls leave it visible. Looks the same and saves graphics card time. 0 draws all of it, as before.");

#define SKYMASK_GROUPS 32
#define SKYMASK_BATCHES 8192
#define SKYMASK_INDICES 200000	// of one draw: they fit into one block of the streaming space
#define SKYMASK_FINE 96		// indices: finely divided ground costs more vertices than the sky behind it costs pixels
static struct
{
	mesh_t **mesh;
	unsigned int max;
	struct {const batch_t *b; unsigned int group;} take[SKYMASK_BATCHES];
} vk_skymask;

static qboolean VKBE_SkyMaskTakes(const batch_t *b)
{
	const shader_t *s = b->shader->remapto ? b->shader->remapto : b->shader;
	const unsigned int bits = s->numpasses ? s->passes[0].shaderbits : 0;
	const program_t *p = s->prog ? s->prog : s->numpasses ? s->passes[0].prog : NULL;
	return b->meshes > b->firstmesh && b->vbo && b->ent == &r_worldentity && !b->buildmeshes && s->numpasses && !s->numdeforms && !s->wireframe &&
		!(b->flags & (BEF_FORCETRANSPARENT | BEF_FORCEADDITIVE | BEF_FORCENODEPTH | BEF_LINES)) &&
		!(s->flags & (SHADER_POLYGONOFFSET | SHADER_NODRAW | SHADER_SKY | SHADER_HASPORTAL | SHADER_HASREFRACT | SHADER_HASREFLECT |
			SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER | SHADER_NEEDSARRAYS)) &&
		(bits & SBITS_MISC_DEPTHWRITE) && !(bits & (SBITS_BLEND_BITS | SBITS_MISC_NODEPTHTEST | SBITS_ATEST_BITS | SBITS_DEPTHFUNC_BITS | SBITS_MASK_BITS | SBITS_LINES)) &&
		!s->bemoverrides[bemoverride_depthonly] && p && p->name && !p->sourcecutoutcoverage && !VKBE_DrawFact(p, DRAWNAME_MASK);
}

static void VKBE_SkyMaskViewport(float maxdepth)
{
	VkViewport viewport;
	viewport.x = r_refdef.pxrect.x;
	viewport.y = r_refdef.pxrect.y;
	viewport.width = r_refdef.pxrect.width;
	viewport.height = r_refdef.pxrect.height;
	viewport.minDepth = 0;
	viewport.maxDepth = maxdepth;
	vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
}

// True if it left depth behind: clear it before the map is drawn, whether the sky was or not.
static qboolean VKBE_SkyMask(batch_t **worldbatches)
{
	struct {const batch_t *first; unsigned int cull, meshes, start, end;} group[SKYMASK_GROUPS];
	const model_t *world = cl.worldmodel;
	unsigned int groups = 0, batches = 0, total = 0, count, i, g, m;
	batch_t **ordered;
	const batch_t *b;

	if (!vk_sky_mask.ival || r_refdef.recurse || shaderstate.mode != BEM_STANDARD || !world || !(world->engineflags & MDLF_SOURCEBSP) ||
		vk_skymask_glass == world || !worldbatches[SHADER_SORT_OPAQUE] || (vk.rendertarg->rpassflags & RP_VR))
		return false;
	ordered = VKBE_OpaqueList(worldbatches, &count);
	// The depth program reads positions only: walls that share a vertex buffer and a facing are one draw.
	for (b = ordered ? *ordered++ : worldbatches[SHADER_SORT_OPAQUE]; b && batches < SKYMASK_BATCHES; b = ordered ? *ordered++ : b->next)
	{
		unsigned int cull;
		if (!VKBE_SkyMaskTakes(b))
			continue;
		cull = (b->shader->remapto ? b->shader->remapto : b->shader)->flags & (SHADER_CULL_FRONT | SHADER_CULL_BACK);
		for (g = 0; g < groups && (group[g].first->vbo != b->vbo || group[g].cull != cull); g++)
			;
		if (g == groups)
		{
			if (groups == SKYMASK_GROUPS)
				continue;
			group[groups].first = b;
			group[groups].cull = cull;
			group[groups++].meshes = 0;
		}
		vk_skymask.take[batches].b = b;
		vk_skymask.take[batches++].group = g;
		group[g].meshes += b->meshes - b->firstmesh;
		total += b->meshes - b->firstmesh;
	}
	if (!total)
		return false;
	if (total > vk_skymask.max)
	{
		vk_skymask.max = total + total / 2;
		vk_skymask.mesh = BZ_Realloc(vk_skymask.mesh, vk_skymask.max * sizeof(*vk_skymask.mesh));
	}
	for (g = 0, i = 0; g < groups; i += group[g++].meshes)
		group[g].start = group[g].end = i;
	for (i = 0; i < batches; i++)
		for (b = vk_skymask.take[i].b, m = b->firstmesh; m < b->meshes; m++)
			if (b->mesh[m]->numindexes <= SKYMASK_FINE)
				vk_skymask.mesh[group[vk_skymask.take[i].group].end++] = b->mesh[m];

	VKBE_SkyMaskViewport(0);
	VKBE_SelectMode(BEM_DEPTHONLY);
	for (g = 0; g < groups; g++)
		for (i = group[g].start; i < group[g].end; i = m)
		{
			batch_t draw = *group[g].first;
			unsigned int indices = vk_skymask.mesh[i]->numindexes;
			for (m = i + 1; m < group[g].end && indices + vk_skymask.mesh[m]->numindexes <= SKYMASK_INDICES; m++)
				indices += vk_skymask.mesh[m]->numindexes;
			draw.mesh = vk_skymask.mesh + i;
			draw.firstmesh = 0;
			draw.meshes = m - i;
			VKBE_SubmitBatch(&draw);
		}
	VKBE_SelectMode(BEM_STANDARD);
	VKBE_SkyMaskViewport(1);
	shaderstate.curbatch = NULL;	// it was on this stack
	shaderstate.curentity = NULL;
	return true;
}
