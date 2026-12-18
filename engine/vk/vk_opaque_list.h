// Large sparse Source worlds: the plugin notes each touched batch once per
// chain generation. Use the same ordinal and density contract as GLBE_SubmitOpaque.
// Scratch belongs to this call's view depth, never a persistent PVS or a rewired
// batch chain. Recollect after portal/sky passes, even for the same camera.
#define VK_OPAQUE_SLOTS 8192u
static batch_t *vk_opaque_slots[R_MAX_RECURSE][VK_OPAQUE_SLOTS+1];
static batch_t **VKBE_OpaqueList(batch_t **worldbatches, unsigned int *count)
{
	extern cvar_t r_chainlist;
	model_t *m = cl.worldmodel;
	unsigned int depth = r_refdef.recurse, first, limit, slots, i, n = 0;
	batch_t **v, *b;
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
	if (slots < 2048 || slots > VK_OPAQUE_SLOTS || m->numchainbatches > slots / 2)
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
		if (b->buildmeshes || b->ent != &r_worldentity || v[k] || !b->shader ||
			((b->shader->flags | (b->shader->remapto ? b->shader->remapto->flags : 0)) &
			 (SHADER_SKY|SHADER_HASPORTAL|SHADER_HASREFRACT|SHADER_HASREFLECT|SHADER_HASRIPPLEMAP)))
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
