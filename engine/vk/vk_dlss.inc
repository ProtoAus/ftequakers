/* Vulkan Super Resolution and optional Neural Rendering, included by vk_init.c.
 * The companion is built separately; no vendor SDK is needed for FTE. */
#include "vk_dlss_api.h"

// Each feature can be absent, unsupported, or fail at run time without disabling the other.
struct vk_dlss_pass
{
	VkExtensionProperties iext[FTE_NGX_EXT_LIMIT], dext[FTE_NGX_EXT_LIMIT];
	qboolean available;
	int mode, hdr, resolve;
	unsigned int iw, ih, style, network;
	VkFormat input_format;
	void *feature, *retire;
	vk_image_t output;
	struct vk_rendertarg result;
};

static struct
{
	dllhandle_t *module;
	const struct fte_ngx_api *api;
	const struct fte_ngx_nr_api *nr_api;
	void (*nr_choose)(unsigned int style, unsigned int network);	//NULL: an older companion
	struct vk_dlss_pass sr, nr;
	shader_t *signal, *restore, *change;
	int querymode, ow, oh;
	qboolean modeok;
	unsigned int iw, ih;
} vkdlss;

static void VK_DLSS_Status(struct vk_dlss_pass *pass, const char *status)
{
	cvar_t *cv = pass == &vkdlss.nr ? &vk_dlss_nr_status : &vk_dlss_status;
	if (!cv->string || strcmp(cv->string, status))
		Cvar_ForceSet(cv, status);
}

//FTESurf Patch 3004: the codes seen on a real setup, in words for the settings row. The console has the code too.
static const char *VK_DLSS_Plain(struct vk_dlss_pass *pass, const char *reason)
{
	const qboolean nr = pass == &vkdlss.nr;
	if (strstr(reason, "NGX 0xbad00001"))
		return nr ? "Needs an RTX 50 card or a newer driver" : "This card or driver can't run DLSS";
	if (strstr(reason, "NGX 0xbad00002"))
		return "NVIDIA driver problem (Proton: is NVAPI off?)";
	if (strstr(reason, "NGX 0xbad00004"))
		return nr ? "nvngx_dlssnr.dll is damaged or not NVIDIA's" : "NVIDIA's DLSS file is damaged or missing";
	if (strstr(reason, "NGX 0xbad0000b"))
		return nr ? "nvngx_dlssnr.dll could not be loaded" : "NVIDIA's DLSS file could not be loaded";
	return reason;
}

static void VK_DLSS_Failed(struct vk_dlss_pass *pass, const char *reason)
{
	const char *plain = VK_DLSS_Plain(pass, reason);
	if (plain != reason)
		Con_Printf("[DLSS %s] %s (%s); skipping this effect\n", pass == &vkdlss.nr ? "NR" : "SR", plain, reason);
	else
		Con_Printf("[DLSS %s] %s; skipping this effect\n", pass == &vkdlss.nr ? "NR" : "SR", reason);
	pass->available = false;
	VK_DLSS_Status(pass, plain);
}

/*FTESurf Patch 2710: DLSS takes one sample a pixel, so vid_multisample waits while it is on and can run. The setting
  keeps its value for OpenGL and for when DLSS is off.*/
static qboolean VK_DLSS_OneSample(void)
{
	return (vkdlss.sr.available && vk_dlss.ival && r_renderscale.value > 0 && r_renderscale.value <= 1) ||
		(vkdlss.nr.available && vk_dlss_nr.ival >= 1 && vk_dlss_nr.ival <= 3);
}

static qboolean VK_DLSS_Any(void)
{
	return vkdlss.sr.available || vkdlss.nr.available;
}

static void VK_DLSS_Fallback(const char *reason)
{
	if (vkdlss.sr.available)
		VK_DLSS_Failed(&vkdlss.sr, reason);
	if (vkdlss.nr.available)
		VK_DLSS_Failed(&vkdlss.nr, reason);
}

static qboolean VK_DLSS_Absolute(const char *path)
{
#ifdef _WIN32
	return ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
		path[1] == ':' && (path[2] == '/' || path[2] == '\\');
#else
	return path[0] == '/';
#endif
}

// Only the executable's dlss directory, never a server download, game folder or package.
static void VK_DLSS_Load(void)
{
#ifdef _WIN32
	static const char companion[] = "fte-ngx-sr.dll";
#else
	static const char companion[] = "fte-ngx-sr.so";
#endif
	int m = COM_CheckParm("-vkdlss-module"), r = COM_CheckParm("-vkdlss-runtime");
	char dir[MAX_OSPATH], module[MAX_OSPATH];
	fte_ngx_get_api_t entry = NULL;
	dllfunction_t syms[] = {{(void **)&entry, "FTE_NGX_GetAPI"}, {NULL, NULL}};
	vfsfile_t *f;
	VK_DLSS_Status(&vkdlss.sr, va("Missing dlss/%s", companion));
#ifdef _WIN32
	VK_DLSS_Status(&vkdlss.nr, vk_dlss_status.string);
#else
	VK_DLSS_Status(&vkdlss.nr, "Needs Windows Vulkan");
#endif
	if (!m && !r)
	{
		if (!FS_SystemPath("dlss", FS_BINARYPATH, dir, sizeof(dir)) || !VK_DLSS_Absolute(dir) ||
			Q_snprintfz(module, sizeof(module), "%s/%s", dir, companion) || !(f = FS_OpenVFS(va("dlss/%s", companion), "rb", FS_BINARYPATH)))
			return;
		VFS_CLOSE(f);
	}
	vkdlss.sr.available = true;
#ifdef _WIN32
	vkdlss.nr.available = true;
#endif
	if ((m || r) && (!m || !r || m + 1 >= com_argc || r + 1 >= com_argc ||
		!VK_DLSS_Absolute(com_argv[m + 1]) || !VK_DLSS_Absolute(com_argv[r + 1]) ||
		Q_snprintfz(module, sizeof(module), "%s", com_argv[m + 1]) || Q_snprintfz(dir, sizeof(dir), "%s", com_argv[r + 1])))
	{
		VK_DLSS_Fallback("pass absolute -vkdlss-module and -vkdlss-runtime paths");
		return;
	}
	vkdlss.module = Sys_LoadLibrary(module, syms);
	if (vkdlss.module && entry)
	{
		vkdlss.api = entry(FTE_NGX_NR_CHOICE_ABI);
		if (vkdlss.api)
			vkdlss.nr_choose = ((const struct fte_ngx_nr_choice_api *)vkdlss.api)->choose;
		else
			vkdlss.api = entry(FTE_NGX_NR_ABI);
		if (vkdlss.api)
		{
			vkdlss.nr_api = (const struct fte_ngx_nr_api *)vkdlss.api;
			vkdlss.nr.available = true;
		}
		else
			vkdlss.api = entry(FTE_NGX_ABI);
	}
	if (!vkdlss.api)
	{
		VK_DLSS_Fallback("Cannot load companion; check version");
		return;
	}
	if (vkdlss.nr.available && !vkdlss.nr_api)
		VK_DLSS_Failed(&vkdlss.nr, "Update fte-ngx-sr.dll for NR");
	if (!vkdlss.api->paths(dir))
		VK_DLSS_Fallback(vkdlss.api->error());
}

static void VK_DLSS_Requirements(struct vk_dlss_pass *pass, qboolean device, const VkExtensionProperties *available,
	unsigned int count, const char **enabled, unsigned int *num, unsigned int capacity)
{
	VkExtensionProperties *required = NULL;
	VkExtensionProperties *storage = device ? pass->dext : pass->iext;
	unsigned int i, j, n = 0, total = *num;
	int (*query)(VkInstance, VkPhysicalDevice, uint32_t *, VkExtensionProperties **);
	if (!pass->available)
		return;
	query = pass == &vkdlss.nr ? vkdlss.nr_api->extensions : vkdlss.api->extensions;
	// NGX returns its own array, not caller-allocated Vulkan enumeration storage.
	// Both output pointers are required by the discovery API.
	if (!query(device ? vk.instance : VK_NULL_HANDLE, device ? vk.gpu : VK_NULL_HANDLE, &n, &required))
	{
		VK_DLSS_Failed(pass, vkdlss.api->error());
		return;
	}
	if (!n)
		return;
	if (!required || n > FTE_NGX_EXT_LIMIT)
	{
		VK_DLSS_Failed(pass, "Could not enumerate NGX extension requirements");
		return;
	}
	memcpy(storage, required, n * sizeof(*storage));
	for (i = 0; i < n; ++i)
	{
		const char *name = storage[i].extensionName;
		for (j = 0; j < count; ++j)
			if (!strcmp(name, available[j].extensionName))
				break;
		if (j == count)
		{
			VK_DLSS_Failed(pass, va("Missing Vulkan extension %s", name));
			return;
		}
		for (j = 0; j < total; ++j)
			if (!strcmp(name, enabled[j]))
				break;
		if (j == total)
		{
			if (total >= capacity)
			{
				VK_DLSS_Failed(pass, "Too many Vulkan extensions");
				return;
			}
			enabled[total++] = name;
		}
	}
	*num = total;
}

static void VK_DLSS_Extensions(qboolean device, const VkExtensionProperties *available, unsigned int count,
	const char **enabled, unsigned int *num, unsigned int capacity)
{
	VK_DLSS_Requirements(&vkdlss.sr, device, available, count, enabled, num, capacity);
	VK_DLSS_Requirements(&vkdlss.nr, device, available, count, enabled, num, capacity);
}

static void VK_DLSS_Init(void)
{
	qboolean sr;
	if (!VK_DLSS_Any())
		return;
	sr = vkdlss.api->init(vk.instance, vk.gpu, vk.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
	if (vkdlss.sr.available && !sr)
		VK_DLSS_Failed(&vkdlss.sr, vkdlss.api->error());
	if (vkdlss.nr.available && !vkdlss.nr_api->available())
		VK_DLSS_Failed(&vkdlss.nr, vkdlss.api->error());
	if (vkdlss.sr.available)
	{
		VK_DLSS_Status(&vkdlss.sr, "Ready");
		Con_Printf("[DLSS SR] ready (vk_dlss 1 = on, from r_renderscale)\n");
	}
	if (vkdlss.nr.available)
	{
		VK_DLSS_Status(&vkdlss.nr, "Ready");
		Con_Printf("[DLSS NR] ready (vk_dlss_nr 1 = Subtle, 2 = Medium, 3 = Full)\n");
		Cvar_ForceSet(&vk_dlss_nr_models, vkdlss.nr_choose ? "3" : "1");
		if (!vkdlss.nr_choose && (vk_dlss_nr_model.ival || vk_dlss_nr_network.ival))
			Con_Printf(CON_WARNING "[DLSS NR] this dlss/fte-ngx-sr.dll only has Model A. Run the DLSS setup again for the others\n");
	}
}

static void VK_DLSS_ReleaseFeature(void *job)
{
	vkdlss.api->release(*(void **)job);
}

static void VK_DLSS_Free(struct vk_dlss_pass *pass, qboolean drained)
{
	pass->retire = NULL;
	if (pass->feature)
	{
		if (drained)
			vkdlss.api->release(pass->feature);
		else
			VK_AtFrameEnd(VK_DLSS_ReleaseFeature, &pass->feature, sizeof(pass->feature));
		pass->feature = NULL;
	}
	if (pass->output.image)
	{
		if (drained)
			VK_DestroyVkTexture(&pass->output);
		else
			VK_AtFrameEnd(VK_DestroyVkTexture_Delayed, &pass->output, sizeof(pass->output));
		memset(&pass->output, 0, sizeof(pass->output));
	}
}

/*FTESurf Patch 3004: "Active" says that NGX took the call, not that anybody can see it. So what reaches the scene is measured:
  VK_DLSS_CHANGE_W x H spots of 64 pixels, before and after, as they would be shown. Their averages, and right of those their
  largest. Read after the frame's fence, no wait. R32F: the only colour target that VK_LoadTextureMips lets a copy read.*/
#define VK_DLSS_CHANGE_W 32
#define VK_DLSS_CHANGE_H 18
#define VK_DLSS_CHANGE_NONE 0.4	// percent; NR at intensity 0 moves a picture by less than 0.2
static const char *const vk_dlss_nrname[] = {"Off", "Subtle", "Medium", "Full"};
static struct
{
	VkBuffer buffer;
	VkDeviceMemory memory;
	const float *mapped;
	unsigned int generation;
	qboolean pending, told;
	double next;
} nrchange;

static void VK_DLSS_ChangeRestart(double wait)
{
	++nrchange.generation;
	nrchange.told = false;
	nrchange.next = realtime + wait;
	if (*vk_dlss_nr_change.string)
		Cvar_ForceSet(&vk_dlss_nr_change, "");
}

static void VK_DLSS_ChangeFree(void)
{
	VK_DLSS_ChangeRestart(0);
	if (nrchange.mapped)
		vkUnmapMemory(vk.device, nrchange.memory);
	if (nrchange.buffer)
		vkDestroyBuffer(vk.device, nrchange.buffer, vkallocationcb);
	if (nrchange.memory)
		vkFreeMemory(vk.device, nrchange.memory, vkallocationcb);
	nrchange.buffer = VK_NULL_HANDLE;
	nrchange.memory = VK_NULL_HANDLE;
	nrchange.mapped = NULL;
}

static qboolean VK_DLSS_ChangeBuffer(void)
{
	const VkFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateInfo mem = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	void *map;
	if (nrchange.mapped)
		return true;
	info.size = VK_DLSS_CHANGE_W * 2 * VK_DLSS_CHANGE_H * sizeof(float);
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	if (vkCreateBuffer(vk.device, &info, vkallocationcb, &nrchange.buffer) != VK_SUCCESS)
	{
		nrchange.buffer = VK_NULL_HANDLE;
		return false;
	}
	vkGetBufferMemoryRequirements(vk.device, nrchange.buffer, &req);
	mem.allocationSize = req.size;
	mem.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, host);
	if (mem.memoryTypeIndex != ~0u && vkAllocateMemory(vk.device, &mem, vkallocationcb, &nrchange.memory) != VK_SUCCESS)
		nrchange.memory = VK_NULL_HANDLE;
	if (!nrchange.memory || vkBindBufferMemory(vk.device, nrchange.buffer, nrchange.memory, 0) != VK_SUCCESS ||
		vkMapMemory(vk.device, nrchange.memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS)
	{
		VK_DLSS_ChangeFree();
		return false;
	}
	nrchange.mapped = map;
	return true;
}

static void VK_DLSS_ChangeRead(void *job)
{
	double sum = 0, top = 0;
	int x, y;
	nrchange.pending = false;
	if (*(unsigned int *)job != nrchange.generation || !nrchange.mapped)
		return;
	for (y = 0; y < VK_DLSS_CHANGE_H; ++y)
		for (x = 0; x < VK_DLSS_CHANGE_W; ++x)
		{
			const float *spot = nrchange.mapped + y * VK_DLSS_CHANGE_W * 2 + x;
			sum += spot[0];
			top = max(top, spot[VK_DLSS_CHANGE_W]);
		}
	sum *= 100.0 / (VK_DLSS_CHANGE_W * VK_DLSS_CHANGE_H);
	top *= 100;
	Cvar_ForceSet(&vk_dlss_nr_change, va("%.1f", sum));
	if (nrchange.told)
		return;
	nrchange.told = true;
	if (sum < VK_DLSS_CHANGE_NONE)
		Con_Printf(CON_WARNING "[DLSS NR] %s, Model %c, network %u: runs, but the picture stays the same (%.2f%% on average, %.1f%% at most)\n",
			vk_dlss_nrname[bound(0, vkdlss.nr.mode, 3)], 'A' + vkdlss.nr.style, vkdlss.nr.network, sum, top);
	else
		Con_Printf("[DLSS NR] %s, Model %c, network %u: changes the picture by %.1f%% on average, %.1f%% at most (vk_dlss_nr_split 0.5 shows both)\n",
			vk_dlss_nrname[bound(0, vkdlss.nr.mode, 3)], 'A' + vkdlss.nr.style, vkdlss.nr.network, sum, top);
}

static void VK_DLSS_Shutdown(void)
{
	VK_DLSS_ChangeFree();
	VK_DLSS_Free(&vkdlss.nr, true);
	VK_DLSS_Free(&vkdlss.sr, true);
	if (vkdlss.api)
		vkdlss.api->shutdown();
	if (vkdlss.module)
		Sys_CloseLibrary(vkdlss.module);
	memset(&vkdlss, 0, sizeof(vkdlss));
	memset(vk_dlss_comparekeys, 0, sizeof(vk_dlss_comparekeys));
	VK_DLSS_Status(&vkdlss.sr, "");
	VK_DLSS_Status(&vkdlss.nr, "");
	Cvar_ForceSet(&vk_dlss_nr_models, "");
}

//FTESurf Patch 2710: the scene's size is r_renderscale's, as FSR's. NVIDIA's modes are fixed scales with a model tuned
//for each (1, 0.667, 0.58, 0.5, 0.333): the nearest one's goes with ours. Smaller than a third is a third.
static qboolean VK_DLSS_Size(float scale, pxrect_t rect)
{
	const int mode = scale > 0.99 ? FTE_NGX_DLAA : scale > 0.62 ? FTE_NGX_QUALITY : scale > 0.54 ? FTE_NGX_BALANCED :
		scale > 0.41 ? FTE_NGX_PERFORMANCE : FTE_NGX_ULTRA;
	if (!vkdlss.sr.available || !(scale > 0) || scale > 1 || rect.width < 64 || rect.height < 32)
		return false;
	if (mode != vkdlss.querymode || rect.width != vkdlss.ow || rect.height != vkdlss.oh)
	{
		vkdlss.querymode = mode;
		vkdlss.ow = rect.width;
		vkdlss.oh = rect.height;
		vkdlss.modeok = vkdlss.api->size(mode, rect.width, rect.height, &vkdlss.iw, &vkdlss.ih);
		if (!vkdlss.modeok)
			Con_Printf("[DLSS SR] %s for %dx%d\n", vkdlss.api->error(), rect.width, rect.height);
	}
	scale = max(scale, 1 / 3.0f);
	vkdlss.iw = rect.width * scale;
	vkdlss.ih = rect.height * scale;
	return vkdlss.modeok && vkdlss.iw >= 32 && vkdlss.ih >= 32 && vkdlss.iw <= rect.width && vkdlss.ih <= rect.height;
}

static void VK_DLSS_Retire(void *job)
{
	struct vk_dlss_pass *pass = *(struct vk_dlss_pass **)job;
	if (pass->retire == job)
		VK_DLSS_Free(pass, true);
}

static void VK_DLSS_View(struct vk_dlss_pass *pass, int mode, qboolean running)
{
	// Keep the handle until the last frame using it has finished. A quick toggle back
	// on cancels retirement rather than requesting a second identical NGX feature.
	if (!running && pass->output.image && !pass->retire)
	{
		pass->retire = VK_AtFrameEnd(VK_DLSS_Retire, &pass, sizeof(pass));
		pass->resolve = -2;	// reset history even if disabled for only one frame
		if (pass == &vkdlss.nr)
			VK_DLSS_ChangeRestart(0);
	}
	if (pass->available && !running)
		VK_DLSS_Status(pass, !mode ? "Ready" : pass == &vkdlss.sr && r_renderscale.value > 1 ? "Needs a render scale of 1 or less" :
			vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT ? "Turn off MSAA" : vk_motion_preview.ival ? "Turn off motion preview" : "Unsupported view or size");
}

static struct fte_ngx_image VK_DLSS_Image(const vk_image_t *image, VkImageAspectFlags aspect)
{
	struct fte_ngx_image res = {image->image, image->view, image->vkformat, aspect, image->width, image->height};
	return res;
}

// P2671: allocate the optional output without the generic texture loader's fatal
// VkAssert path. Never record work against a partially created image.
static qboolean VK_DLSS_Output(vk_image_t *out, unsigned int w, unsigned int h, const char *name)
{
	VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vk_image_t image = {0};
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = image.vkformat = VK_FORMAT_R16G16B16A16_SFLOAT;
	info.extent.width = image.width = w;
	info.extent.height = image.height = h;
	info.extent.depth = info.mipLevels = info.arrayLayers = image.layers = image.mipcount = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	image.type = PTI_2D;
	image.encoding = PTI_RGBA16F;
	if (vkCreateImage(vk.device, &info, vkallocationcb, &image.image) != VK_SUCCESS)
		return false;
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)image.image, name);
	if (!VK_AllocateImageMemory(image.image, true, &image.mem) || !image.mem.memory ||
		vkBindImageMemory(vk.device, image.image, image.mem.memory, image.mem.offset) != VK_SUCCESS)
		goto failed;
	view.image = image.image;
	view.format = info.format;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	view.subresourceRange.levelCount = view.subresourceRange.layerCount = 1;
	if (vkCreateImageView(vk.device, &view, vkallocationcb, &image.view) != VK_SUCCESS)
	{
		image.view = VK_NULL_HANDLE;
		goto failed;
	}
	VK_CreateSampler(RT_IMAGEFLAGS, &image);
	if (!image.sampler)
		goto failed;
	*out = image;
	return true;
failed:
	VK_DestroyVkTexture(&image);
	return false;
}

// NR consumes a bounded display image. Keep the unclipped original for the existing
// scene-linear post chain, applying just the change NR made to the SDR proxy.
// change: neither, but how far enhanced (then the restored scene) is from input.
static texid_t VK_DLSS_Signal(struct vk_rendertarg *input, texid_t enhanced, qboolean change)
{
	texid_t oldcolour = vk.sourcecolour, olddepth = vk.sourcedepth;
	texid_t out;
	shader_t *shader;
	const unsigned int w = change ? VK_DLSS_CHANGE_W * 2 : input->width, h = change ? VK_DLSS_CHANGE_H : input->height;
	if (!vkdlss.signal)
		vkdlss.signal = R_RegisterShader("fte_nr_signal", SUF_NONE,
			"{\nprogram ftesurf_nr_signal\naffine\n{\nmap $sourcecolour\nnodepthtest\n}\n}\n");
	if (!vkdlss.restore)
		vkdlss.restore = R_RegisterShader("fte_nr_restore", SUF_NONE,
			"{\nprogram ftesurf_nr_restore\naffine\n{\nmap $sourcecolour\nnodepthtest\n}\n{\nmap $sourcedepth\n}\n}\n");
	if (!vkdlss.change)
		vkdlss.change = R_RegisterShader("fte_nr_change", SUF_NONE,
			"{\nprogram ftesurf_nr_change\naffine\n{\nmap $sourcecolour\nnodepthtest\n}\n{\nmap $sourcedepth\n}\n}\n");
	if (!vkdlss.signal || !vkdlss.signal->prog || !vkdlss.restore || !vkdlss.restore->prog)
		return NULL;
	shader = change ? vkdlss.change : enhanced ? vkdlss.restore : vkdlss.signal;
	if (!shader || !shader->prog)
		return NULL;
	out = R2D_RT_Configure(change ? "rt/$nr_change" : enhanced ? "rt/$nr_restored" : "rt/$nr_signal", w, h, change ? PTI_R32F : PTI_RGBA16F, RT_IMAGEFLAGS);
	if (!TEXVALID(out) || !out->vkimage || !out->vkimage->image || !out->vkimage->mem.memory ||
		!out->vkimage->view || !out->vkimage->sampler || out->vkimage->vkformat != (change ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT) ||
		out->vkimage->width != w || out->vkimage->height != h || !VKBE_RT2D_BindTexture(out))
		return NULL;
	vk.sourcecolour = &input->q_colour;
	vk.sourcedepth = enhanced;	// second dynamic sampler, not used as a depth attachment
	R2D_ImageColours(!!(vid.flags & VID_SRGBAWARE), change ? 0 : bound(0, vk_dlss_nr_split.value, 1), 1, 1);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, shader);
	if (R2D_Flush)
		R2D_Flush();
	R2D_ImageColours(1, 1, 1, 1);
	vk.sourcecolour = oldcolour;
	vk.sourcedepth = olddepth;
	VKBE_RT2D_Release();
	return out;
}

static void VK_DLSS_Measure(struct vk_rendertarg *input, texid_t restored)
{
	const VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkMemoryBarrier tohost = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	VkBufferImageCopy copy = {0};
	VkCommandBuffer cmd;
	texid_t spots;
	if (nrchange.pending || realtime < nrchange.next || vk_dlss_nr_split.value > 0)	//a split picture holds half of the change
		return;
	nrchange.next = realtime + 2;
	if (!VK_DLSS_ChangeBuffer() || !(spots = VK_DLSS_Signal(input, restored, true)))
		return;
	copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	copy.imageSubresource.layerCount = 1;
	copy.imageExtent = (VkExtent3D){VK_DLSS_CHANGE_W * 2, VK_DLSS_CHANGE_H, 1};
	tohost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	tohost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	cmd = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &begin);
	set_image_layout(cmd, spots->vkimage->image, VK_IMAGE_ASPECT_COLOR_BIT, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	vkCmdCopyImageToBuffer(cmd, spots->vkimage->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, nrchange.buffer, 1, &copy);
	set_image_layout(cmd, spots->vkimage->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &tohost, 0, NULL, 0, NULL);
	vkEndCommandBuffer(cmd);
	VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	nrchange.pending = true;
	VK_AtFrameEnd(VK_DLSS_ChangeRead, &nrchange.generation, sizeof(nrchange.generation));
}

// Both features read the original scene depth and motion. NR reads resolved colour (SR, TAA or
// the native scene), never the HUD. On failure leave that input intact for the rest of the chain.
static struct vk_rendertarg *VK_DLSS_Pass(struct vk_dlss_pass *pass, struct vk_rendertarg *scene,
	struct vk_rendertarg *input, texid_t mv, qboolean reset, float jx, float jy, float dt)
{
	const qboolean nr = pass == &vkdlss.nr;
	const int mode = nr ? vk_dlss_nr.ival : vkdlss.querymode;
	//FTESurf Patch 3005: NVIDIA's style and network, two separate choices. Remix's "Model" is the style; it pins network 2.
	const unsigned int style = nr && vkdlss.nr_choose ? bound(0, vk_dlss_nr_model.ival, 2) : 0;
	const unsigned int network = nr && vkdlss.nr_choose ? bound(0, vk_dlss_nr_network.ival, 2) : 0;
	const unsigned int ow = nr ? input->width : vkdlss.ow, oh = nr ? input->height : vkdlss.oh;
	const int hdr = !!(input->rpassflags & RP_FP16);
	const int resolve = input == scene ? 0 : (input == &vkdlss.sr.result ? vkdlss.sr.mode : -1);
	const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	const VkPipelineStageFlags readers = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute;
	const VkPipelineStageFlags ds = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkImageAspectFlags ca = VK_IMAGE_ASPECT_COLOR_BIT, da = VKBE_DepthAspect();
	const VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	struct fte_ngx_image colour, depth, motion, output;
	vk_image_t *source = input->q_colour.vkimage;
	VkCommandBuffer cmd;
	qboolean success, guides_changed;

	if (!source || !source->image || !source->view || !scene->depth.image || !scene->depth.view ||
		!mv->vkimage || !mv->vkimage->image || !mv->vkimage->view ||
		mv->vkimage->width != scene->width || mv->vkimage->height != scene->height)
	{
		VK_DLSS_Failed(pass, "Missing Vulkan inputs");
		return input;
	}
	pass->retire = NULL;
	guides_changed = scene->width != pass->iw || scene->height != pass->ih || pass->hdr != hdr ||
		pass->input_format != source->vkformat;
	// Only the output's size and the network participate in NR creation. Guide changes invalidate
	// history but must not create a duplicate live NR handle at the same display size.
	if (!pass->feature || pass->output.width != ow || pass->output.height != oh ||
		pass->network != network || (!nr && (pass->mode != mode || guides_changed)))
	{
		VkImageFormatProperties props;
		if (vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_TYPE_2D,
				VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &props) != VK_SUCCESS ||
			ow > props.maxExtent.width || oh > props.maxExtent.height)
		{
			VK_DLSS_Failed(pass, "FP16 storage output unsupported");
			return input;
		}
		VK_DLSS_Free(pass, false);
		if (!VK_DLSS_Output(&pass->output, ow, oh, nr ? "DLSS NR output" : "DLSS SR output"))
		{
			VK_DLSS_Failed(pass, "Cannot allocate Vulkan output");
			return input;
		}
		reset = true;
	}
	pass->iw = scene->width;
	pass->ih = scene->height;
	pass->hdr = hdr;
	pass->input_format = source->vkformat;
	if (nr)
	{
		texid_t signal = VK_DLSS_Signal(input, NULL, false);
		if (!signal)
		{
			VK_DLSS_Failed(pass, "Cannot prepare SDR input");
			return input;
		}
		source = signal->vkimage;
	}
	// Even DLAA and native/TAA can be the same size yet have different temporal inputs.
	if (guides_changed || mode != pass->mode || resolve != pass->resolve || style != pass->style)
		reset = true;
	pass->mode = mode;
	pass->style = style;
	pass->network = network;
	if (nr && vkdlss.nr_choose)
		vkdlss.nr_choose(style, network);
	pass->resolve = resolve;
	cmd = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &begin);
	success = pass->feature || (nr ? vkdlss.nr_api->create(cmd, ow, oh, &pass->feature) :
		vkdlss.api->create(cmd, mode, scene->width, scene->height, ow, oh, hdr, &pass->feature));
	if (success)
	{
		// SR reads the scene and NR reads a separately rendered SDR input, even after SR.
		set_image_layout(cmd, source->image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, mv->vkimage->image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, scene->depth.image, da, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, pass->output.image, ca, pass->output.layout,
			pass->output.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT, readers,
			VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute);
		colour = VK_DLSS_Image(source, ca);
		depth = VK_DLSS_Image(&scene->depth, VK_IMAGE_ASPECT_DEPTH_BIT);
		colour.width = input->width;
		colour.height = input->height;
		depth.width = scene->width;
		depth.height = scene->height;
		depth.format = vk.depthformat;
		motion = VK_DLSS_Image(mv->vkimage, ca);
		output = VK_DLSS_Image(&pass->output, ca);
		if (nr)
			success = vkdlss.nr_api->draw(cmd, pass->feature, &colour, &depth, &motion, &output, mode / 3.0f, reset, jx, jy);
		else
			success = vkdlss.api->draw(cmd, pass->feature, &colour, &depth, &motion, &output, jx, jy, reset, dt);
		// The ordinary render-target acquire waits on graphics readers only. Finish
		// these extra compute reads before the next write to either reusable target.
		set_image_layout(cmd, source->image, ca, read, VK_ACCESS_SHADER_READ_BIT, compute,
			read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
		set_image_layout(cmd, mv->vkimage->image, ca, read, VK_ACCESS_SHADER_READ_BIT, compute,
			read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
		set_image_layout(cmd, scene->depth.image, da, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
			VK_ACCESS_SHADER_READ_BIT, compute, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds);
		set_image_layout(cmd, pass->output.image, ca, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute,
			read, VK_ACCESS_SHADER_READ_BIT, readers);
		pass->output.layout = read;
	}
	vkEndCommandBuffer(cmd);
	VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	if (!success)
	{
		VK_DLSS_Failed(pass, vkdlss.api->error());
		return input;
	}

	pass->result.width = ow;
	pass->result.height = oh;
	pass->result.rpassflags = RP_FP16;	// VK_BloomPass must measure exposure via its float preview
	pass->result.q_colour.vkimage = &pass->output;
	pass->result.q_colour.width = ow;
	pass->result.q_colour.height = oh;
	pass->result.q_colour.status = TEX_LOADED;
	pass->result.q_colour.flags = RT_IMAGEFLAGS;
	if (nr)
	{
		texid_t restored = VK_DLSS_Signal(input, &pass->result.q_colour, false);
		if (!restored)
		{
			VK_DLSS_Failed(pass, "Cannot restore scene highlights");
			return input;
		}
		pass->result.q_colour.vkimage = restored->vkimage;
		if (reset)
			VK_DLSS_ChangeRestart(1.5);	//its history first
		else
			VK_DLSS_Measure(input, restored);
	}
	if (!nr || (!vk_dlss_comparekeys[0] && !vk_dlss_comparekeys[1]))
		VK_DLSS_Status(pass, "Active");
	if (reset)
	{
		static const char *modename[] = {"off", "Quality", "DLAA", "Balanced", "Performance", "Ultra Performance"};
		if (nr)
			Con_Printf("[DLSS NR] %s (intensity %.2f of 1), Model %c, network %u, on %ux%u (history reset)\n",
				vk_dlss_nrname[bound(0, mode, 3)], mode / 3.0, 'A' + style, network, ow, oh);
		else
			Con_Printf("[DLSS SR] %s %ux%u -> %ux%u (history reset)\n", modename[mode], colour.width, colour.height, ow, oh);
	}
	return &pass->result;
}
