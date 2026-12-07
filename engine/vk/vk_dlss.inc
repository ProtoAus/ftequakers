/* Vulkan Super Resolution integration, included by vk_init.c. The optional
 * runtime module is built separately; no vendor SDK is needed for FTE. */
#include "vk_dlss_api.h"

static struct
{
	dllhandle_t *module;
	const struct fte_ngx_api *api;
	VkExtensionProperties iext[FTE_NGX_EXT_LIMIT], dext[FTE_NGX_EXT_LIMIT];
	qboolean eligible, active, shown;
	int querymode, ow, oh;
	unsigned int iw, ih;
	int mode, hdr;
	void *feature;
	vk_image_t output;
	struct vk_rendertarg result;
} vkdlss;

static void VK_DLSS_Fallback(const char *reason)
{
	Con_Printf("[DLSS SR] %s; using normal Vulkan rendering\n", reason);
	vkdlss.eligible = vkdlss.active = vkdlss.shown = false;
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

static void VK_DLSS_Load(void)
{
	int m = COM_CheckParm("-vkdlss-module"), r = COM_CheckParm("-vkdlss-runtime");
	fte_ngx_get_api_t entry = NULL;
	dllfunction_t syms[] = {{(void **)&entry, "FTE_NGX_GetAPI"}, {NULL, NULL}};
	if (!m && !r)
		return;
	if (!m || !r || m + 1 >= com_argc || r + 1 >= com_argc ||
		!VK_DLSS_Absolute(com_argv[m + 1]) || !VK_DLSS_Absolute(com_argv[r + 1]))
	{
		VK_DLSS_Fallback("pass absolute -vkdlss-module and -vkdlss-runtime paths");
		return;
	}
	vkdlss.module = Sys_LoadLibrary(com_argv[m + 1], syms);
	if (vkdlss.module && entry)
		vkdlss.api = entry(FTE_NGX_ABI);
	if (!vkdlss.api)
	{
		VK_DLSS_Fallback("module missing or wrong ABI");
		return;
	}
	vkdlss.eligible = vkdlss.api->paths(com_argv[r + 1]);
	if (!vkdlss.eligible)
		VK_DLSS_Fallback(vkdlss.api->error());
}

static void VK_DLSS_Extensions(qboolean device, const VkExtensionProperties *available, unsigned int count,
	const char **enabled, unsigned int *num, unsigned int capacity)
{
	VkExtensionProperties *required = NULL;
	VkExtensionProperties *storage = device ? vkdlss.dext : vkdlss.iext;
	unsigned int i, j, n = 0, total = *num;
	if (!vkdlss.eligible)
		return;
	if (!vkdlss.api->extensions(device ? vk.instance : VK_NULL_HANDLE, device ? vk.gpu : VK_NULL_HANDLE, &n, NULL))
	{
		VK_DLSS_Fallback(vkdlss.api->error());
		return;
	}
	if (!n)
		return;
	if (n > FTE_NGX_EXT_LIMIT || !vkdlss.api->extensions(device ? vk.instance : VK_NULL_HANDLE,
			device ? vk.gpu : VK_NULL_HANDLE, &n, &required) || !required || n > FTE_NGX_EXT_LIMIT)
	{
		VK_DLSS_Fallback("could not enumerate NGX extension requirements");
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
			VK_DLSS_Fallback(va("required Vulkan extension %s is absent", name));
			return;
		}
		for (j = 0; j < total; ++j)
			if (!strcmp(name, enabled[j]))
				break;
		if (j == total)
		{
			if (total == capacity)
			{
				VK_DLSS_Fallback("too many Vulkan extensions");
				return;
			}
			enabled[total++] = name;
		}
	}
	*num = total;
}

static void VK_DLSS_Init(void)
{
	if (!vkdlss.eligible)
		return;
	vkdlss.active = vkdlss.api->init(vk.instance, vk.gpu, vk.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
	if (vkdlss.active)
		Con_Printf("[DLSS SR] Vulkan NGX available (vk_dlss 1 = Quality, 2 = DLAA)\n");
	else
		VK_DLSS_Fallback(vkdlss.api->error());
}

static void VK_DLSS_ReleaseFeature(void *job)
{
	vkdlss.api->release(*(void **)job);
}

static void VK_DLSS_Shutdown(void)
{
	if (vkdlss.feature)
		vkdlss.api->release(vkdlss.feature);
	if (vkdlss.output.image)
		VK_DestroyVkTexture(&vkdlss.output);
	if (vkdlss.api)
		vkdlss.api->shutdown();
	if (vkdlss.module)
		Sys_CloseLibrary(vkdlss.module);
	memset(&vkdlss, 0, sizeof(vkdlss));
}

static qboolean VK_DLSS_Size(int mode, pxrect_t rect)
{
	if (!vkdlss.active || (mode != FTE_NGX_QUALITY && mode != FTE_NGX_DLAA) || rect.width < 64 || rect.height < 32)
		return false;
	if (mode != vkdlss.querymode || rect.width != vkdlss.ow || rect.height != vkdlss.oh)
	{
		vkdlss.querymode = mode;
		vkdlss.ow = rect.width;
		vkdlss.oh = rect.height;
		if (!vkdlss.api->size(mode, rect.width, rect.height, &vkdlss.iw, &vkdlss.ih))
		{
			Con_Printf("[DLSS SR] %s for %dx%d\n", vkdlss.api->error(), rect.width, rect.height);
			vkdlss.iw = vkdlss.ih = 0;
		}
	}
	return vkdlss.iw >= 32 && vkdlss.ih >= 32 && vkdlss.iw <= rect.width && vkdlss.ih <= rect.height;
}

static struct fte_ngx_image VK_DLSS_Image(const vk_image_t *image, VkImageAspectFlags aspect)
{
	struct fte_ngx_image res = {image->image, image->view, image->vkformat, aspect, image->width, image->height};
	return res;
}

static struct vk_rendertarg *VK_DLSS_Pass(struct vk_rendertarg *scene, texid_t mv, qboolean reset, float jx, float jy, float dt)
{
	const unsigned int ow = vkdlss.ow, oh = vkdlss.oh;
	const int hdr = !!(scene->rpassflags & RP_FP16);
	const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	const VkPipelineStageFlags fragment = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	const VkPipelineStageFlags ds = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkImageAspectFlags ca = VK_IMAGE_ASPECT_COLOR_BIT, da = VKBE_DepthAspect();
	const VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	struct fte_ngx_image colour, depth, motion, output;
	VkCommandBuffer cmd;
	qboolean success;

	if (!vkdlss.feature || vkdlss.mode != vkdlss.querymode || vkdlss.hdr != hdr ||
		vkdlss.output.width != ow || vkdlss.output.height != oh || scene->width != vkdlss.iw || scene->height != vkdlss.ih)
	{
		VkImageFormatProperties props;
		if (vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_TYPE_2D,
				VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &props) != VK_SUCCESS ||
			ow > props.maxExtent.width || oh > props.maxExtent.height)
		{
			VK_DLSS_Fallback("FP16 storage output unsupported");
			return scene;
		}
		if (vkdlss.feature)
			VK_AtFrameEnd(VK_DLSS_ReleaseFeature, &vkdlss.feature, sizeof(vkdlss.feature));
		vkdlss.feature = NULL;
		if (vkdlss.output.image)
			VK_AtFrameEnd(VK_DestroyVkTexture_Delayed, &vkdlss.output, sizeof(vkdlss.output));
		vkdlss.output = VK_CreateTexture2DArray(ow, oh, 1, 1, PTI_RGBA16F, IF_TEXTYPE_2D, VK_IMAGE_USAGE_STORAGE_BIT, "DLSS SR output");
		VK_CreateSampler(RT_IMAGEFLAGS, &vkdlss.output);
		vkdlss.mode = vkdlss.querymode;
		vkdlss.hdr = hdr;
		reset = true;
	}

	cmd = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &begin);
	success = vkdlss.feature || vkdlss.api->create(cmd, vkdlss.mode, scene->width, scene->height, ow, oh, hdr, &vkdlss.feature);
	if (success)
	{
		set_image_layout(cmd, scene->colour.image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, mv->vkimage->image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, scene->depth.image, da, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, compute);
		set_image_layout(cmd, vkdlss.output.image, ca, vkdlss.output.layout,
			vkdlss.output.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT, fragment,
			VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute);
		colour = VK_DLSS_Image(&scene->colour, ca);
		depth = VK_DLSS_Image(&scene->depth, VK_IMAGE_ASPECT_DEPTH_BIT);
		// VKBE_RT_Gen's scene attachments do not fill in vk_image_t's size/depth format.
		colour.width = depth.width = scene->width;
		colour.height = depth.height = scene->height;
		depth.format = vk.depthformat;
		motion = VK_DLSS_Image(mv->vkimage, ca);
		output = VK_DLSS_Image(&vkdlss.output, ca);
		success = vkdlss.api->draw(cmd, vkdlss.feature, &colour, &depth, &motion, &output, jx, jy, reset, dt);
		set_image_layout(cmd, scene->depth.image, da, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
			VK_ACCESS_SHADER_READ_BIT, compute, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds);
		set_image_layout(cmd, vkdlss.output.image, ca, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute,
			read, VK_ACCESS_SHADER_READ_BIT, fragment);
		vkdlss.output.layout = read;
	}
	vkEndCommandBuffer(cmd);
	VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	if (!success)
	{
		VK_DLSS_Fallback(vkdlss.api->error());
		return scene;
	}

	vkdlss.result.width = ow;
	vkdlss.result.height = oh;
	vkdlss.result.rpassflags = scene->rpassflags;
	vkdlss.result.q_colour.vkimage = &vkdlss.output;
	vkdlss.result.q_colour.width = ow;
	vkdlss.result.q_colour.height = oh;
	vkdlss.result.q_colour.status = TEX_LOADED;
	vkdlss.result.q_colour.flags = RT_IMAGEFLAGS;
	if (!vkdlss.shown || reset)
		Con_Printf("[DLSS SR] %s %ux%u -> %ux%u%s\n", vkdlss.mode == FTE_NGX_DLAA ? "DLAA" : "Quality",
			scene->width, scene->height, ow, oh, reset ? " (history reset)" : "");
	vkdlss.shown = true;
	return &vkdlss.result;
}
