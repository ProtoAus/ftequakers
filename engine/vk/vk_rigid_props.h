/* Internal to vk_backend.c. A run may not outlive the current sort list.
 * Alias_GAliasBuildMesh returns shared scratch meshes/VBOs. Capture stable
 * buffer handles and lighting values now; never hold those scratch pointers. */

typedef struct
{
	float mvp[16];
	vec4_t ambient, direction, direct, colour;
	uint32_t bake[4];
} vk_rigid_instance_t;

typedef struct
{
	shader_t *shader;
	shaderpass_t *pass;
	texnums_t *textures;
	model_t *model;
	VkBuffer position, tc, normal, index, bake;
	VkDeviceSize positionoffset, tcoffset, normaloffset, indexoffset;
	unsigned int first, indices, flags;
} vk_rigid_key_t;

typedef struct
{
	vk_rigid_key_t key;
	batch_t *representative;
	unsigned int count;
	vk_rigid_instance_t instance[VK_RIGID_BATCH];
	VkDescriptorBufferInfo entities[VK_RIGID_BATCH];
} vk_rigid_run_t;

static void VKBE_DrawRigidRun(vk_rigid_run_t *run)
{
	const vk_rigid_key_t *k = &run->key;
	VkBuffer buffers[VK_BUFF_MAX];
	VkDeviceSize offsets[VK_BUFF_MAX];
	VkDescriptorBufferInfo savedentity, savedlight;
	texnums_t *savedtextures;
	batch_t *savedbatch;
	unsigned int savedflags, i;
	VkCommandBuffer cmd;
	program_t *p = NULL;
	char name[MAX_QPATH];
	const size_t prefix = sizeof("vmt/vertexlit") - 1;
	qboolean drawn = false;

	if (!run->count)
		return;
	cmd = vk.rendertarg->cbuf;
	savedentity = shaderstate.ubo_entity;
	savedlight = shaderstate.ubo_light;
	savedtextures = shaderstate.curtexnums;
	savedbatch = shaderstate.curbatch;
	savedflags = shaderstate.flags;
	shaderstate.curtexnums = k->textures;
	shaderstate.curbatch = run->representative;
	shaderstate.flags = k->flags;
	vk_rigid_replaying = true;

	buffers[VK_BUFF_POS] = k->position;
	offsets[VK_BUFF_POS] = k->positionoffset;
	buffers[VK_BUFF_TC] = buffers[VK_BUFF_LMTC] = k->tc;
	offsets[VK_BUFF_TC] = offsets[VK_BUFF_LMTC] = k->tcoffset;
	buffers[VK_BUFF_NORM] = k->normal;
	offsets[VK_BUFF_NORM] = k->normaloffset;
	buffers[VK_BUFF_SDIR] = buffers[VK_BUFF_TDIR] = shaderstate.staticbuf;
	offsets[VK_BUFF_SDIR] = (sizeof(vec4_t) + sizeof(vec3_t)) * VK_FALLBACK_VERTICES;
	offsets[VK_BUFF_TDIR] = offsets[VK_BUFF_SDIR] + sizeof(vec3_t) * VK_FALLBACK_VERTICES;
	buffers[VK_BUFF_COL] = k->bake;
	vkCmdBindIndexBuffer(cmd, k->index, k->indexoffset, VK_INDEX_TYPE);

	// The source program name includes the exact material specialization args.
	// Do not truncate the suffix or attempt to batch a different recipe.
	if (run->count > 1 && strlen(k->pass->prog->name + prefix) < sizeof(name) - sizeof(VK_RIGID_PROGRAM) + 1)
	{
		Q_snprintfz(name, sizeof(name), "%s%s", VK_RIGID_PROGRAM, k->pass->prog->name + prefix);
		p = Shader_FindGeneric(name, QR_VULKAN);
	}
	if (p)
	{
		void *instances;
		shaderstate.ubo_entity = run->entities[0]; // view fog only in this variant
		shaderstate.ubo_light.range = sizeof(run->instance);
		instances = VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(run->instance)),
			&shaderstate.ubo_light.buffer, &shaderstate.ubo_light.offset);
		memcpy(instances, run->instance, run->count * sizeof(*run->instance));
		vk_rigid_bake.buffer = k->bake;
		vk_rigid_bake.offset = 0;
		vk_rigid_bake.range = VK_WHOLE_SIZE;
		offsets[VK_BUFF_COL] = 0; // unused by the variant; needed by shared pipeline binding
		vkCmdBindVertexBuffers(cmd, 0, VK_BUFF_MAX, buffers, offsets);
		if (BE_SetupMeshProgram(p, k->pass, k->shader->flags, k->indices * run->count, PERMUTATION_VERTEX_COLOUR_UNORM8 | PERMUTATION_VC))
		{
			vkCmdDrawIndexed(cmd, k->indices, run->count, k->first, 0, 0);
			if (vk_draw_census.ival)
			{
				++vk_rigid_draws;
				vk_rigid_instances += run->count;
			}
			drawn = true;
		}
		--p->refs; // generic programs cache their own base reference until shutdown
	}
	shaderstate.ubo_light = savedlight;
	if (!drawn)
	{
		// Singles and a missing variant use their exact original per-draw streams.
		for (i = 0; i < run->count; ++i)
		{
			shaderstate.ubo_entity = run->entities[i];
			offsets[VK_BUFF_COL] = (VkDeviceSize)run->instance[i].bake[0] * sizeof(uint32_t);
			vkCmdBindVertexBuffers(cmd, 0, VK_BUFF_MAX, buffers, offsets);
			if (BE_SetupMeshProgram(k->pass->prog, k->pass, k->shader->flags, k->indices, PERMUTATION_VERTEX_COLOUR_UNORM8 | PERMUTATION_VC))
				vkCmdDrawIndexed(cmd, k->indices, 1, k->first, 0, 0);
		}
	}
	shaderstate.ubo_entity = savedentity;
	shaderstate.curtexnums = savedtextures;
	shaderstate.curbatch = savedbatch;
	shaderstate.flags = savedflags;
	vk_rigid_replaying = false;
	run->count = 0;
}

static qboolean VKBE_QueueRigidProp(vk_rigid_run_t *run, batch_t *batch)
{
	shader_t *s = shaderstate.curshader;
	const vbo_t *vbo = shaderstate.batchvbo;
	const mesh_t *m = shaderstate.meshlist[0];
	const entity_t *e = batch->ent;
	shaderpass_t *pass = s->passes;
	vk_rigid_key_t key;
	vk_rigid_instance_t *out;
	VkDeviceSize bakeoffset;
	const char *name;
	unsigned int bits;
	float exposure;
	const size_t prefix = sizeof("vmt/vertexlit") - 1;

#ifdef RTLIGHTS
	// The receiver needs the ordinary per-entity transform and atlas UBO.
	if (pass->prog && VKBE_SourcePropSunReceiver(vk_source_sun_view, pass->prog, pass))
		return false;
#endif
	if (!vbo || vbo->numbones || m->numbones || m->xyz2_array || m->vbofirstvert ||
		!m->colors4b_array || m->colors4f_array[0] || !m->numvertexes || !m->numindexes ||
		m->numvertexes > VK_FALLBACK_VERTICES ||
		!vbo->coord.vk.buff || !vbo->indicies.vk.buff || !vbo->texcoord.vk.buff || !vbo->normals.vk.buff ||
		!shaderstate.ubo_entity.buffer || s->prog || s->numpasses != 1 || s->numdeforms ||
		pass->numMergedPasses != 1 || pass->numtcmods ||
		(s->flags & (SHADER_NEEDSARRAYS | SHADER_HASCURRENTRENDER | SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_SKY)) ||
		!pass->prog || pass->prog->rayquery || pass->prog->numsamplers || pass->prog->defaulttextures != (1u << S_DIFFUSE))
		return false;
	name = pass->prog->name;
	if (!name || strncmp(name, "vmt/vertexlit", prefix) || (name[prefix] && name[prefix] != '#'))
		return false;
	bits = VKBE_ApplyShaderBits(pass->shaderbits);
	// The shader still applies the exact per-material discard; never
	// group draws doing any colour/depth blend or non-solid primitive.
	if (!(bits & SBITS_MISC_DEPTHWRITE) || (bits & (SBITS_MISC_NODEPTHTEST | SBITS_MASK_BITS | SBITS_LINES)) ||
		((bits & SBITS_BLEND_BITS) && (bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO)))
		return false;

	memset(&key, 0, sizeof(key));
	if (!VKBE_BindPropColours(e, m, &key.bake, &bakeoffset))
		return false;
	key.shader = s;
	key.pass = pass;
	key.textures = shaderstate.curtexnums;
	key.model = e->model;
	key.position = vbo->coord.vk.buff;
	key.positionoffset = vbo->coord.vk.offs;
	key.tc = vbo->texcoord.vk.buff;
	key.tcoffset = vbo->texcoord.vk.offs;
	key.normal = vbo->normals.vk.buff;
	key.normaloffset = vbo->normals.vk.offs;
	key.index = vbo->indicies.vk.buff;
	key.indexoffset = vbo->indicies.vk.offs;
	key.first = m->vbofirstelement;
	key.indices = m->numindexes;
	key.flags = shaderstate.flags;
	if (run->count && (run->count == VK_RIGID_BATCH || memcmp(&key, &run->key, sizeof(key))))
		VKBE_DrawRigidRun(run);
	if (!run->count)
	{
		memcpy(&run->key, &key, sizeof(key));
		run->representative = batch;
	}
	out = &run->instance[run->count];
	memcpy(out->mvp, vk_rigid_mvp, sizeof(out->mvp));
	exposure = VKBE_ModelExposure();	// as the entity block's e_light_ambient/e_light_mul
	Vector4Set(out->ambient, e->light_avg[0]*exposure, e->light_avg[1]*exposure, e->light_avg[2]*exposure, 0);
	Vector4Set(out->direction, e->light_dir[0], e->light_dir[1], e->light_dir[2], 0);
	Vector4Set(out->direct, e->light_range[0]*exposure, e->light_range[1]*exposure, e->light_range[2]*exposure, 0);
	if (key.flags & BEF_FORCECOLOURMOD)
		Vector4Copy(e->shaderRGBAf, out->colour);
	else
		Vector4Set(out->colour, 1, 1, 1, e->shaderRGBAf[3]);
	out->bake[0] = bakeoffset / sizeof(uint32_t);
	out->bake[1] = out->bake[2] = out->bake[3] = 0;
	run->entities[run->count++] = shaderstate.ubo_entity;
	RQuantAdd(RQUANT_ENTBATCHES, 1);
	return true;
}
