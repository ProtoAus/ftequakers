/* P2674: static Source material queries. Included by vk_backend.c.
 * Keep these structures separate from the streamed shadow TLAS: AS primitive
 * numbers are the keys of the matching hit records, including sky blockers.
 * No GPU-address-bearing allocation outlives its device. */
extern cvar_t r_raytrace, r_raytrace_strength, r_raytrace_vk, r_raytrace_vk_debug;
extern unsigned int r_shadergeneration, r_batchgeneration;
#define VMR_IMAGES 96

typedef struct
{
	VkBuffer buffer;
	VkDeviceMemory memory;
	VkDeviceAddress address;
} vmrbuffer_t;

typedef struct
{
	vec4_t uv[3], plane, material; // std430 RayTriangle in material_rays.h
} vmrhit_t;

typedef struct
{
	VkAccelerationStructureKHR blas, tlas;
	vmrbuffer_t bottom, top, hits;
	VkDeviceSize bytes;
} vmrscene_t;

static struct
{
	vmrscene_t scene;
	quint64_t serial;
	model_t *world;
	qboolean ready, failed, overflow;
	unsigned int logged, shadergen, batchgen;
	int images;
	struct { int surface, layer; } image[VMR_IMAGES];
} vmr;

static void VMR_FreeBuffer(void *data)
{
	vmrbuffer_t *b = data;
	if (b->buffer) vkDestroyBuffer(vk.device,b->buffer,vkallocationcb);
	if (b->memory) vkFreeMemory(vk.device,b->memory,vkallocationcb);
}

static void VMR_Destroy(void *data)
{
	vmrscene_t *s = data;
	if (s->tlas) vkDestroyAccelerationStructureKHR(vk.device,s->tlas,vkallocationcb);
	if (s->blas) vkDestroyAccelerationStructureKHR(vk.device,s->blas,vkallocationcb);
	VMR_FreeBuffer(&s->top);
	VMR_FreeBuffer(&s->bottom);
	VMR_FreeBuffer(&s->hits);
}

static void VMR_Shutdown(void)
{
	VMR_Destroy(&vmr.scene); // shutdown follows the device drain
	memset(&vmr,0,sizeof(vmr));
	if (vk.raysetlayout) vkDestroyDescriptorSetLayout(vk.device,vk.raysetlayout,NULL);
	vk.raysetlayout = VK_NULL_HANDLE;
	Cvar_ForceSet(&r_raytrace_vk,"0");
}

static void VMR_Init(void)
{
	VkDescriptorSetLayoutBinding bindings[] = {
		{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
		{1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VMR_IMAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}
	};
	VkDescriptorSetLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	const unsigned int textures = VMR_IMAGES + MAX_TMUS;
	layout.bindingCount = countof(bindings);
	layout.pBindings = bindings;
	if (vk.materialqueries && vk.khr_ray_query && vkCreateAccelerationStructureKHR &&
		vkDestroyAccelerationStructureKHR && vkGetAccelerationStructureBuildSizesKHR &&
		vkCmdBuildAccelerationStructuresKHR && vkGetAccelerationStructureDeviceAddressKHR && vkGetBufferDeviceAddress &&
		vk.limits.maxBoundDescriptorSets >= 2 && vk.limits.maxPerStageDescriptorStorageBuffers &&
		vk.limits.maxPerStageDescriptorSampledImages >= textures && vk.limits.maxPerStageDescriptorSamplers >= textures &&
		vk.limits.maxDescriptorSetSampledImages >= textures && vk.limits.maxDescriptorSetSamplers >= textures &&
		vk.limits.maxPerStageResources >= textures+4 &&
		vkCreateDescriptorSetLayout(vk.device,&layout,NULL,&vk.raysetlayout) == VK_SUCCESS)
	{
		Cvar_ForceSet(&r_raytrace_vk,"1");
		Con_Printf("Vulkan material rays: VK_KHR_ray_query available\n");
	}
	else
	{
		vk.raysetlayout = VK_NULL_HANDLE;
		Cvar_ForceSet(&r_raytrace_vk,"0");
		Con_Printf("Vulkan material rays: unavailable, keeping normal materials\n");
	}
}

static qboolean VMR_Buffer(vmrbuffer_t *b, VkDeviceSize bytes, VkBufferUsageFlags usage, qboolean upload)
{
	VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	VkBuffer buffer;
	VkDeviceMemory memory;
	ci.size = bytes;
	ci.usage = usage;
	if (!bytes || bytes > 256u*1024*1024 || vkCreateBuffer(vk.device,&ci,vkallocationcb,&buffer) != VK_SUCCESS)
		return false;
	b->buffer = buffer;
	vkGetBufferMemoryRequirements(vk.device,buffer,&req);
	if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
	{
		flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
		ai.pNext = &flags;
	}
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits,upload ?
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (ai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.device,&ai,vkallocationcb,&memory) != VK_SUCCESS)
		return false;
	b->memory = memory;
	if (vkBindBufferMemory(vk.device,buffer,memory,0) != VK_SUCCESS) return false;
	if (ai.pNext)
	{
		b->address = VKBE_GetBufferDeviceAddress(buffer);
		if (!b->address) return false;
	}
	return true;
}

// Resolve handles anew for each fenced descriptor set. A shader reload or a
// sampler change must not leave a dangling VkImageView in another frame.
static texid_t VMR_Image(int surface, int layer)
{
	const msurface_t *s = vmr.world->surfaces + vmr.world->firstmodelsurface + surface;
	const texnums_t *maps;
	int page;
	if (!s->sbatch || !s->sbatch->shader) return NULL;
	if (layer == 1)
	{
		page = s->sbatch->lightmap[0];
		return page >= 0 && page < numlightmaps && lightmap[page] ? lightmap[page]->lightmap_texture : NULL;
	}
	maps = s->sbatch->shader->defaulttextures;
	return maps ? (layer ? maps->upperoverlay : maps->base) : NULL;
}

static int VMR_Slot(texid_t *table, int surface, int layer)
{
	int i;
	texid_t tex = VMR_Image(surface,layer);
	if (!TEXVALID(tex)) return -1;
	for (i=0; i<vmr.images; ++i)
		if (table[i] == tex) return i;
	if (i == VMR_IMAGES)
	{
		vmr.overflow = true;
		return -1;
	}
	table[i] = tex;
	vmr.image[i].surface = surface;
	vmr.image[i].layer = layer;
	return vmr.images++;
}

static qboolean VMR_Opaque(const msurface_t *s)
{
	return !(s->flags & (SURF_DRAWTURB|SURF_NODRAW)) && s->mesh && s->mesh->xyz_array &&
		s->mesh->indexes && s->mesh->numindexes >= 3 && s->sbatch && s->sbatch->shader &&
		((s->flags & SURF_DRAWSKY) || !(s->sbatch->shader->flags & (SHADER_BLEND|SHADER_NODRAW|SHADER_HASREFRACT|SHADER_HASREFLECT)));
}

// One non-indexed triangle geometry. No global VBO offsets or index reversal:
// gl_RayQueryCommittedIntersectionTriangleEXT returns this exact ordinal.
static unsigned int VMR_Pack(const msurface_t *surfs, int count, vec3_t *vertices, vmrhit_t *hits)
{
	texid_t table[VMR_IMAGES];
	int i, j, k;
	unsigned int n = 0;
	for (i=0; i<count; ++i)
	{
		const msurface_t *s = surfs+i;
		const mesh_t *m = s->mesh;
		const shader_t *shader;
		const char *args, *tint;
		int base = -1, lm = -1, layer = -1;
		float gloss = 0, r, g, b;
		if (!VMR_Opaque(s)) continue;
		shader = s->sbatch->shader;
		args = shader->prog && shader->prog->name ? shader->prog->name : "";
		if (!(s->flags & SURF_DRAWSKY) && !(shader->flags & SHADER_SKY) && m->st_array)
		{
			base = VMR_Slot(table,i,0);
			if (m->lmst_array[0]) lm = VMR_Slot(table,i,1);
			if (!strncmp(args,"vmt/transition",14) && !strstr(args,"#NOBLEND")) layer = VMR_Slot(table,i,2);
			if (shader->flags & SHADER_HASREFLECTCUBE)
			{
				tint = strstr(args,"#ENVTINT=");
				gloss = tint && sscanf(tint,"#ENVTINT=%f,%f,%f",&r,&g,&b)==3 ? bound(0,max(r,max(g,b)),1) : 1;
			}
		}
		for (j=0; j<=m->numindexes-3; j+=3)
		{
			vec3_t *v = vertices + n*3, a, bvec;
			vmrhit_t *t = hits+n;
			unsigned int blend = 0;
			memset(t,0,sizeof(*t));
			for (k=0; k<3; ++k)
			{
				unsigned int idx = m->indexes[j+k];
				if (idx >= m->numvertexes) break;
				VectorCopy(m->xyz_array[idx],v[k]);
				if (!isfinite(DotProduct(v[k],v[k]))) break;
				if (base >= 0) memcpy(t->uv[k],m->st_array[idx],sizeof(vec2_t));
				if (lm >= 0) memcpy(t->uv[k]+2,m->lmst_array[0][idx],sizeof(vec2_t));
				if (layer >= 0)
				{
					float alpha = m->colors4f_array[0] ? m->colors4f_array[0][idx][3] : 1;
					blend |= (unsigned int)(bound(0,alpha,1)*255+0.5f) << (8*k);
				}
			}
			if (k != 3) continue;
			VectorSubtract(v[1],v[0],a);
			VectorSubtract(v[2],v[0],bvec);
			CrossProduct(a,bvec,t->plane);
			if (!isfinite(DotProduct(t->plane,t->plane)) || !VectorNormalize(t->plane)) continue;
			t->plane[3] = 0.35f*gloss;
			Vector4Set(t->material,base,lm,layer,blend);
			n++;
		}
	}
	return n;
}

typedef struct
{
	VkAccelerationStructureGeometryKHR geom;
	VkAccelerationStructureBuildGeometryInfoKHR info;
	VkAccelerationStructureBuildRangeInfoKHR range;
	VkAccelerationStructureBuildSizesInfoKHR sizes;
} vmrbuild_t;

static qboolean VMR_Prepare(vmrbuild_t *b, VkAccelerationStructureTypeKHR type, uint32_t count,
	vmrbuffer_t *backing, VkAccelerationStructureKHR *out)
{
	VkAccelerationStructureCreateInfoKHR ci = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
	b->geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	b->geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
	b->range.primitiveCount = count;
	b->info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	b->info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	b->info.type = type;
	b->info.geometryCount = 1;
	b->info.pGeometries = &b->geom;
	b->sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	vkGetAccelerationStructureBuildSizesKHR(vk.device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&b->info,&count,&b->sizes);
	ci.size = b->sizes.accelerationStructureSize;
	ci.type = type;
	if (!VMR_Buffer(backing,ci.size,VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,false)) return false;
	ci.buffer = backing->buffer;
	if (vkCreateAccelerationStructureKHR(vk.device,&ci,vkallocationcb,&b->info.dstAccelerationStructure) != VK_SUCCESS) return false;
	*out = b->info.dstAccelerationStructure;
	return true;
}

static void VMR_Record(VkCommandBuffer cmd, vmrbuild_t *b, VkDeviceAddress scratch, qboolean last)
{
	const VkAccelerationStructureBuildRangeInfoKHR *range = &b->range;
	VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	b->info.scratchData.deviceAddress = scratch;
	vkCmdBuildAccelerationStructuresKHR(cmd,1,&b->info,&range);
	barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
	if (!last) // the TLAS reads the BLAS and reuses its scratch
	{
		barrier.srcAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		barrier.dstAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	}
	vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		last ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		0,1,&barrier,0,NULL,0,NULL);
}

static qboolean VMR_Build(model_t *world)
{
	const msurface_t *surfs = world->surfaces + world->firstmodelsurface;
	VkCommandBuffer cmd = vk.rendertarg->cbuf;
	vmrscene_t *s = &vmr.scene;
	vmrbuild_t bottom = {0}, top = {0};
	VkAccelerationStructureDeviceAddressInfoKHR address = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
	VkAccelerationStructureInstanceKHR instance = {0};
	VkAccelerationStructureGeometryTrianglesDataKHR *tri = &bottom.geom.geometry.triangles;
	VkAccelerationStructureGeometryInstancesDataKHR *instances = &top.geom.geometry.instances;
	VkBufferCopy copy = {0};
	VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	vmrbuffer_t upload = {0}, scratch = {0};
	VkDeviceSize mask = vk.rayscratchalign-1, bytes, offset, capacity;
	VkDeviceAddress aligned;
	unsigned int n = 0;
	int i;
	void *mapped;
	for (i=0; i<world->nummodelsurfaces; ++i)
	{
		unsigned int add;
		if (!VMR_Opaque(surfs+i)) continue;
		add = surfs[i].mesh->numindexes/3;
		if (add > vk.raymaxtriangles-n) return false;
		n += add;
	}
	if (!n || n*sizeof(vmrhit_t)>vk.limits.maxStorageBufferRange) return false;
	offset = sizeof(instance) + n*3*sizeof(vec3_t);
	capacity = offset + n*sizeof(vmrhit_t);
	if (!VMR_Buffer(&upload,capacity,VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
		VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,true)) goto fail;
	if (upload.address%16 || vkMapMemory(vk.device,upload.memory,0,capacity,0,&mapped) != VK_SUCCESS) goto fail;
	n = VMR_Pack(surfs,world->nummodelsurfaces,(vec3_t *)((qbyte *)mapped+sizeof(instance)),(vmrhit_t *)((qbyte *)mapped+offset));
	vkUnmapMemory(vk.device,upload.memory);
	if (!n || !vmr.images) goto fail;
	s->bytes = n*sizeof(vmrhit_t);
	if (!VMR_Buffer(&s->hits,s->bytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,false)) goto fail;
	bottom.geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	tri->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	tri->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	tri->vertexData.deviceAddress = upload.address+sizeof(instance);
	tri->vertexStride = sizeof(vec3_t);
	tri->maxVertex = n*3-1;
	tri->indexType = VK_INDEX_TYPE_NONE_KHR;
	if (!VMR_Prepare(&bottom,VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,n,&s->bottom,&s->blas)) goto fail;
	address.accelerationStructure = s->blas;
	instance.accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(vk.device,&address);
	if (!instance.accelerationStructureReference) goto fail;
	instance.mask = 0xff;
	for (i=0; i<3; ++i) instance.transform.matrix[i][i] = 1;
	if (vkMapMemory(vk.device,upload.memory,0,sizeof(instance),0,&mapped) != VK_SUCCESS) goto fail;
	memcpy(mapped,&instance,sizeof(instance));
	vkUnmapMemory(vk.device,upload.memory);
	top.geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	instances->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	instances->data.deviceAddress = upload.address;
	if (!VMR_Prepare(&top,VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,1,&s->top,&s->tlas)) goto fail;
	bytes = max(bottom.sizes.buildScratchSize,top.sizes.buildScratchSize);
	if (!VMR_Buffer(&scratch,bytes+mask,VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,false)) goto fail;
	aligned = (scratch.address+mask)&~mask;
	// All fallible work precedes recording. No partial build on a fallback.
	copy.srcOffset = offset;
	copy.size = s->bytes;
	vkCmdCopyBuffer(cmd,upload.buffer,s->hits.buffer,1,&copy);
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,1,&barrier,0,NULL,0,NULL);
	VMR_Record(cmd,&bottom,aligned,false);
	VMR_Record(cmd,&top,aligned,true);
	VK_AtFrameEnd(VMR_FreeBuffer,&scratch,sizeof(scratch));
	VK_AtFrameEnd(VMR_FreeBuffer,&upload,sizeof(upload));
	Con_Printf("Vulkan material rays: built %u static triangles, %i images%s, %.1f MiB resident\n",n,vmr.images,
		vmr.overflow ? " (table full)" : "",(s->bytes+top.sizes.accelerationStructureSize+bottom.sizes.accelerationStructureSize)/1048576.0);
	return true;
fail:
	VMR_FreeBuffer(&scratch);
	VMR_FreeBuffer(&upload);
	VMR_Destroy(s);
	memset(s,0,sizeof(*s));
	return false;
}

static qboolean VMR_Sampled(texid_t t)
{
	return TEXLOADED(t) && t->vkimage && t->vkimage->type == PTI_2D && t->vkimage->view && t->vkimage->sampler &&
		t->vkimage->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

static qboolean VMR_Descriptors(struct vkframe *frame)
{
	VkDescriptorImageInfo images[VMR_IMAGES];
	VkDescriptorBufferInfo hits = {vmr.scene.hits.buffer,0,vmr.scene.bytes};
	VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
	int i;
	if (!VMR_Sampled(r_whiteimage)) return false;
	if (!frame->rayset)
	{
		VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1},{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VMR_IMAGES}};
		VkDescriptorPoolCreateInfo pool = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		pool.poolSizeCount = countof(sizes);
		pool.pPoolSizes = sizes;
		pool.maxSets = 1;
		if (vkCreateDescriptorPool(vk.device,&pool,NULL,&frame->raypool) != VK_SUCCESS)
		{
			frame->raypool = VK_NULL_HANDLE;
			return false;
		}
		alloc.descriptorPool = frame->raypool;
		alloc.pSetLayouts = &vk.raysetlayout;
		alloc.descriptorSetCount = 1;
		if (vkAllocateDescriptorSets(vk.device,&alloc,&frame->rayset) != VK_SUCCESS)
		{
			vkDestroyDescriptorPool(vk.device,frame->raypool,NULL);
			frame->raypool = VK_NULL_HANDLE;
			frame->rayset = VK_NULL_HANDLE;
			return false;
		}
	}
	for (i=0; i<VMR_IMAGES; ++i)
	{
		texid_t t = i < vmr.images ? VMR_Image(vmr.image[i].surface,vmr.image[i].layer) : r_whiteimage;
		if (!VMR_Sampled(t)) t = r_whiteimage;
		images[i].imageView = t->vkimage->view;
		images[i].imageLayout = t->vkimage->layout;
		images[i].sampler = t->vkimage->sampler;
	}
	writes[0].dstSet = writes[1].dstSet = frame->rayset;
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[0].descriptorCount = 1;
	writes[0].pBufferInfo = &hits;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[1].dstBinding = 1;
	writes[1].descriptorCount = VMR_IMAGES;
	writes[1].pImageInfo = images;
	vkUpdateDescriptorSets(vk.device,2,writes,0,NULL);
	return true;
}

// Called after the acquired frame's fence and before the first render pass.
static qboolean VMR_Current(void)
{
	return vmr.world == cl.worldmodel && vmr.serial == r_map_serial &&
		vmr.shadergen == r_shadergeneration && vmr.batchgen == r_batchgeneration;
}

static void VMR_Frame(void)
{
	model_t *world = r_worldentity.model;
	vmr.ready = false;
	if (!vk.raysetlayout) return;
	if (world != cl.worldmodel || !V_WorldIsSource() || r_raytrace.ival <= 0 || !(r_raytrace_strength.value > 0)) world = NULL;
	if (vmr.world && (vmr.world != world || !VMR_Current()))
	{
		if (vmr.scene.tlas) VK_AtFrameEnd(VMR_Destroy,&vmr.scene,sizeof(vmr.scene));
		memset(&vmr,0,sizeof(vmr));
	}
	// World publication precedes lightmap allocation. Loading screen draws
	// must not cache that incomplete material table for a whole level.
	if (!world || vmr.failed || scr_loadingdraw || scr_loadingpumping || cls.state != ca_active || world->loadstate != MLS_LOADED ||
		!world->surfaces || !world->nummodelsurfaces) return;
	if (!vmr.world)
	{
		vmr.world = world;
		vmr.serial = r_map_serial;
		vmr.shadergen = r_shadergeneration;
		vmr.batchgen = r_batchgeneration;
		if (!VMR_Build(world))
		{
			vmr.failed = true;
			Con_Printf(CON_WARNING "Vulkan material rays: no usable world, keeping normal materials\n");
		}
		// Separate scene command buffers submit before the backbuffer that
		// records these builds. Only query from the next frame onwards.
		return;
	}
	vmr.ready = VMR_Descriptors(vk.frame);
}
