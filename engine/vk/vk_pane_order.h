// P2587: GLBE_SubmitNearest and GLBE_DeferPaneLayers, without unlinking a
// batch. A nested view, a wireframe pass and later walks still need the lists.
// Only reorder pointers: R_GAlias_DrawBatch fills one shared mesh at draw time.
typedef struct vk_panelayer_s
{
	batch_t *batch;
	struct vk_panelayer_s *next;
} vk_panelayer_t;

typedef struct
{
	batch_t *batch;
	vk_panelayer_t *layers;
	double depth;
	size_t sequence;
} vk_pane_t;

static qboolean VKBE_PaneLate(const batch_t *b)
{
	return (b->flags & BEF_FORCENODEPTH) || (b->ent && (b->ent->flags & (RF_WEAPONMODEL | RF_DEPTHHACK)));
}

static qboolean VKBE_ModelPane(const batch_t *b)
{
	const shader_t *s = b->shader;
	return b->meshes > b->firstmesh && b->ent && b->ent != &r_worldentity && b->ent->model &&
		b->ent->model->type != mod_brush && !VKBE_PaneLate(b) && s && s->remapto && s->numpasses &&
		s->passes[0].texgen == T_GEN_CURRENTRENDER && !((s->flags | s->remapto->flags) &
		(SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASPORTAL | SHADER_SKY));
}

static double VKBE_PaneDepth(const entity_t *e)
{
	const model_t *model = e->model;
	float m[16], mvp[16];
	double center[3], depth = 0;
	int j;
	VKBE_EntityMatrices(e, model, m, mvp);
	for (j = 0; j < 3; j++)
	{
		if (IS_NAN(model->mins[j]) || IS_NAN(model->maxs[j]) || IS_NAN(m[j]) || IS_NAN(m[4+j]) ||
			IS_NAN(m[8+j]) || IS_NAN(m[12+j]) || IS_NAN(r_origin[j]) || IS_NAN(vpn[j]))
			return 0;
		center[j] = ((double)model->mins[j] + model->maxs[j]) * 0.5;
	}
	for (j = 0; j < 3; j++)
		depth += (m[j]*center[0] + m[4+j]*center[1] + m[8+j]*center[2] + m[12+j] - r_origin[j])*vpn[j];
	return depth;
}

static int VKBE_PaneCompare(const void *va, const void *vb)
{
	const vk_pane_t *a = va, *b = vb;
	if (a->depth > b->depth) return -1;
	if (a->depth < b->depth) return 1;
	return (a->sequence > b->sequence) - (a->sequence < b->sequence);
}

// A later surface belongs to the last preceding pane on the very same entity,
// even if the entity list was prepended in reverse mesh order.
static vk_pane_t *VKBE_PaneOwner(vk_pane_t *panes, size_t count, const batch_t *layer)
{
	vk_pane_t *owner = NULL;
	size_t i;
	if (layer->buildmeshes != R_GAlias_DrawBatch || !layer->ent)
		return NULL;
	for (i = 0; i < count; i++)
	{
		batch_t *b = panes[i].batch;
		if (b->ent == layer->ent && b->buildmeshes == R_GAlias_DrawBatch &&
			b->user.alias.surfrefs[0] < layer->user.alias.surfrefs[0] &&
			(!owner || b->user.alias.surfrefs[0] > owner->batch->user.alias.surfrefs[0]))
			owner = &panes[i];
	}
	return owner;
}

// The caller owns the one returned vector. Each ordered list within it has a
// NULL terminator even when all of that sort's draws have moved elsewhere.
static batch_t **VKBE_PaneOrder(batch_t **lists, int first, int stop, batch_t ***ordered)
{
	extern cvar_t r_nearestsort;
	const int nearest = SHADER_SORT_NEAREST;
	const qboolean capture = r_refdef.recurse && r_refdef.capturekind >= 1;
	qboolean late = false, partition = false;
	batch_t **storage, **out, *b;
	vk_pane_t *panes, *owner;
	vk_panelayer_t *layers, *layer, **link;
	size_t i, count = 0, slots = 1, held = 0;
	int s;
	if (stop <= nearest || first > nearest || shaderstate.mode != BEM_STANDARD || !r_nearestsort.ival)
		return NULL;
	for (b = lists[nearest]; b; b = b->next)
	{
		if (VKBE_PaneLate(b))
			late = true;
		else if (late)
			partition = true;
		if (VKBE_ModelPane(b))
			count++;
		slots++;
	}
	// A foreground batch must also stay after plain brush glass when the
	// last model pane leaves the PVS. Already ordered lists need no work.
	if (!count && !partition)
		return NULL;
	if (first <= SHADER_SORT_SEETHROUGH)
		first = SHADER_SORT_SEETHROUGH + 1;
	// GL keeps overlays in their ordinary lists and skips just the model
	// panes in recursive reflection/refraction views (not ordinary portals).
	if (capture || !count)
		first = nearest;
	for (s = first; s < nearest; s++)
	{
		slots++;
		for (b = lists[s]; b; b = b->next)
			slots++;
	}
	out = storage = BZ_Malloc(slots * sizeof(*storage));
	panes = capture || !count ? NULL : BZ_Malloc(count * sizeof(*panes));
	layers = NULL;
	count = 0;
	if (panes)
		for (b = lists[nearest]; b; b = b->next)
			if (VKBE_ModelPane(b))
			{
				panes[count].batch = b;
				panes[count].layers = NULL;
				panes[count].depth = VKBE_PaneDepth(b->ent);
				panes[count].sequence = count;
				count++;
			}
	for (s = first; s < nearest; s++)
	{
		ordered[s] = out;
		for (b = lists[s]; b; b = b->next)
		{
			owner = held < 256 ? VKBE_PaneOwner(panes, count, b) : NULL;
			if (!owner)
			{
				*out++ = b;
				continue;
			}
			if (!layers)
				layers = BZ_Malloc(256 * sizeof(*layers)); // GL's limit; overflow keeps its original sort
			for (link = &owner->layers; *link && (*link)->batch->user.alias.surfrefs[0] <= b->user.alias.surfrefs[0]; link = &(*link)->next)
				;
			layer = &layers[held++];
			layer->batch = b;
			layer->next = *link;
			*link = layer;
		}
		*out++ = NULL;
	}
	ordered[nearest] = out;
	for (b = lists[nearest]; b; b = b->next)
		if (!VKBE_PaneLate(b) && !VKBE_ModelPane(b))
			*out++ = b;
	if (count > 1)
		qsort(panes, count, sizeof(*panes), VKBE_PaneCompare);
	for (i = 0; i < count; i++)
	{
		*out++ = panes[i].batch;
		for (layer = panes[i].layers; layer; layer = layer->next)
			*out++ = layer->batch;
	}
	for (b = lists[nearest]; b; b = b->next)
		if (VKBE_PaneLate(b))
			*out++ = b;
	*out = NULL;
	if (layers) BZ_Free(layers);
	if (panes) BZ_Free(panes);
	return storage;
}
