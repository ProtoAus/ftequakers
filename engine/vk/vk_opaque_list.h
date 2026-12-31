// Large sparse Source worlds: the plugin notes each touched batch once per
// chain generation. Use the same ordinal and density contract as GLBE_SubmitOpaque.
// Scratch belongs to this call's view depth, never a persistent PVS or a rewired
// batch chain. Recollect after portal/sky passes, even for the same camera.
#define VK_OPAQUE_SLOTS 8192u
static batch_t *vk_opaque_slots[R_MAX_RECURSE][VK_OPAQUE_SLOTS+1];

/*FTESurf Patch 2951: the list's places, so that surfaces drawn with one pipeline follow each other. The plugin lists a
  map's materials in file order, and nearly every second draw changed the pipeline (ahop_coast 331 times a frame between
  34 of them). Worked out once per map from what picks a pipeline, never from the view: two faces in one plane resolve
  the same way in every frame. Groups stand in the order the map first uses them. What blends, does not write depth or
  shows the scene (water) goes after all of them in the order it came, as gl_alias.c's Patch 831 does for models.*/
typedef struct
{
	const program_t *prog;
	unsigned int flags, bits, look;
} vk_opaque_group_t;
#define VK_OPAQUE_GROUPS 512u
static struct
{
	const model_t *model;
	unsigned int serial, batchgen, shadergen, first, slots, groups;
	qboolean usable;
	unsigned short place[VK_OPAQUE_SLOTS];
} vk_opaque_order;
static qboolean VKBE_OpaqueGroup(const batch_t *b, vk_opaque_group_t *g)
{	//false: after all groups
	const shader_t *s = b->shader->remapto ? b->shader->remapto : b->shader;
	const texnums_t *t = b->skin ? b->skin : s->defaulttextures;
	const unsigned int bits = s->numpasses ? s->passes[0].shaderbits : 0;
	if ((b->flags & (BEF_FORCETRANSPARENT|BEF_FORCEADDITIVE|BEF_FORCENODEPTH)) || !s->numpasses ||
		((b->shader->flags | s->flags) & (SHADER_HASREFRACT|SHADER_HASREFLECT|SHADER_HASRIPPLEMAP|SHADER_HASCURRENTRENDER)) ||
		(bits & (SBITS_BLEND_BITS|SBITS_MISC_NODEPTHTEST)) || !(bits & SBITS_MISC_DEPTHWRITE) ||
		(bits & SBITS_DEPTHFUNC_BITS) == SBITS_DEPTHFUNC_EQUAL)
		return false;
	g->prog = s->prog ? s->prog : s->passes[0].prog;
	g->flags = s->flags & (SHADER_CULL_FRONT|SHADER_CULL_BACK|SHADER_POLYGONOFFSET);
	g->bits = bits;
	g->look = (s->materialnofog ? 1 : 0) | (s->wireframe ? 2 : 0) | ((b->flags & BEF_FORCETWOSIDED) ? 4 : 0);
	if (t)
		g->look |= (t->bump ? 8 : 0) | (t->fullbright ? 16 : 0) | ((t->upperoverlay || t->loweroverlay) ? 32 : 0) |
			((t->reflectcube || t->reflectmask) ? 64 : 0);
	return true;
}
static const unsigned short *VKBE_OpaqueOrder(const model_t *m, const batch_t *list, unsigned int first, unsigned int slots)
{
	extern unsigned int r_shadergeneration, r_batchgeneration;
	static vk_opaque_group_t group[VK_OPAQUE_GROUPS];
	static unsigned short of[VK_OPAQUE_SLOTS];
	unsigned int start[VK_OPAQUE_GROUPS+1];
	vk_opaque_group_t want;
	const batch_t *b;
	unsigned int i, k, groups = 0, n;
	if (vk_opaque_order.model == m && vk_opaque_order.serial == r_map_serial && vk_opaque_order.batchgen == r_batchgeneration &&
		vk_opaque_order.shadergen == r_shadergeneration && vk_opaque_order.first == first && vk_opaque_order.slots == slots)
		return vk_opaque_order.usable ? vk_opaque_order.place : NULL;
	vk_opaque_order.model = m;
	vk_opaque_order.serial = r_map_serial;
	vk_opaque_order.batchgen = r_batchgeneration;
	vk_opaque_order.shadergen = r_shadergeneration;
	vk_opaque_order.first = first;
	vk_opaque_order.slots = slots;
	vk_opaque_order.usable = false;
	for (i = 0, b = list; b; b = b->next, ++i)
	{	// the ordinals are the list's own order; anything else is left as it is
		if (i >= slots || b->user.bmodel.ebobatch != first + i || !b->shader)
			return NULL;
		if (!VKBE_OpaqueGroup(b, &want))
		{
			of[i] = VK_OPAQUE_GROUPS;
			continue;
		}
		for (k = groups; k > 0; --k)
			if (group[k-1].prog == want.prog && group[k-1].flags == want.flags && group[k-1].bits == want.bits && group[k-1].look == want.look)
				break;
		if (!k)
		{
			if (groups == VK_OPAQUE_GROUPS)
				return NULL;
			group[groups] = want;
			k = ++groups;
		}
		of[i] = k-1;
	}
	if (i != slots)
		return NULL;
	memset(start, 0, sizeof(start));
	for (i = 0; i < slots; ++i)
		start[of[i]]++;
	for (n = 0, k = 0; k <= VK_OPAQUE_GROUPS; ++k)
	{
		i = start[k];
		start[k] = n;
		n += i;
	}
	for (i = 0; i < slots; ++i)
		vk_opaque_order.place[i] = start[of[i]]++;
	vk_opaque_order.groups = groups;
	vk_opaque_order.usable = true;
	Con_DPrintf("vk_opaque_sort: %u batches in %u groups\n", slots, groups);
	return vk_opaque_order.place;
}
static batch_t **VKBE_OpaqueList(batch_t **worldbatches, unsigned int *count)
{
	extern cvar_t r_chainlist;
	model_t *m = cl.worldmodel;
	unsigned int depth = r_refdef.recurse, first, limit, slots, i, n = 0;
	batch_t **v, *b;
	const unsigned short *place;
	if (!vk_opaquelist.ival || !r_chainlist.ival || depth >= countof(vk_opaque_slots) ||
		!m || worldbatches != m->batches || !(m->engineflags & MDLF_SOURCEBSP) ||
		!m->chainnoted || m->chainoverflow || !m->chainbatches || !m->numbatches ||
		m->numbatches != m->maxchainbatches || !worldbatches[SHADER_SORT_OPAQUE])
		return NULL;
	first = worldbatches[SHADER_SORT_OPAQUE]->user.bmodel.ebobatch;
	for (i = SHADER_SORT_OPAQUE+1; i < SHADER_SORT_COUNT && !worldbatches[i]; ++i) {}
	limit = i < SHADER_SORT_COUNT ? worldbatches[i]->user.bmodel.ebobatch : m->numbatches;
	if (limit <= first || limit > m->numbatches)
		return NULL;
	slots = limit - first;
	if (slots > VK_OPAQUE_SLOTS)
		return NULL;
	place = (vk_opaque_sort.ival && vk_opaquelist.ival != 2) ? VKBE_OpaqueOrder(m, worldbatches[SHADER_SORT_OPAQUE], first, slots) : NULL;
	if (!place && (slots < 2048 || m->numchainbatches > slots / 2))
		return NULL;
	v = vk_opaque_slots[depth];
	memset(v, 0, slots * sizeof(*v));
	for (i = 0; i < m->numchainbatches; ++i)
	{
		unsigned int k;
		b = m->chainbatches[i];
		if (!b || b->user.bmodel.ebobatch >= m->numbatches)
			return NULL;
		k = b->user.bmodel.ebobatch - first;
		// A parent's entries remain listed in a child, and vice versa.
		if (k >= slots || b->meshes == b->firstmesh)
			continue;
		if (place)
			k = place[k];
		if (b->buildmeshes || b->ent != &r_worldentity || v[k] || !b->shader ||
			((b->shader->flags | (b->shader->remapto ? b->shader->remapto->flags : 0)) &
			 (place ? SHADER_SKY|SHADER_HASPORTAL : SHADER_SKY|SHADER_HASPORTAL|SHADER_HASREFRACT|SHADER_HASREFLECT|SHADER_HASRIPPLEMAP)))
			return NULL;
		v[k] = b;
	}
	for (i = 0; i < slots; ++i)
		if (v[i])
			v[n++] = v[i];
	v[n] = NULL;
	if (vk_opaquelist.ival == 2)
	{
		static unsigned int checks[R_MAX_RECURSE];
		i = 0;
		for (b = worldbatches[SHADER_SORT_OPAQUE]; b; b = b->next)
			if (b->meshes != b->firstmesh && b != v[i++])
				break;
		if (b || i != n)
		{
			Con_Printf("vk_opaquelist: order mismatch, using linked list\n");
			return NULL;
		}
		if (!(checks[depth]++ & 1023u))
			Con_Printf("vk_opaquelist: checked view %u at depth %u (%u/%u live)\n", checks[depth], depth, n, slots);
	}
	*count = n;
	return v;
}
