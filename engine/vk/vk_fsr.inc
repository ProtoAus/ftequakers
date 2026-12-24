/* FTESurf Patch 2697: r_upscale 3 (AMD FSR 3.1, built in) and 4 (FSR 4, with AMD's own DLLs), included by vk_init.c.
 * Both take what DLSS SR takes: a jittered scene, its depth and the camera motion texture. r_renderscale picks the size,
 * and 1 means anti-aliasing at full size. Whatever cannot run steps down: 4 to 3, 3 to FSR 1 (VK_FSR_Pass). */
#include "vk_fsr3.h"

extern cvar_t r_upscale, r_upscale_sharpen, r_capturelog;
extern void QDECL Image_TextureMode_Callback(struct cvar_s *var, char *oldvalue);

#define VK_FSR_AMD 0x1002
// VK_EXT_shader_float8 is newer than the Vulkan headers this builds with
struct vk_float8_features
{
	VkStructureType sType;
	void *pNext;
	VkBool32 shaderFloat8, shaderFloat8CooperativeMatrix;
};
#define VK_FLOAT8_STYPE ((VkStructureType)1000567000)

static struct
{
	qboolean available;		// the device can run FSR 3.1
	qboolean dll;			// AMD's FSR 4 files are there
	qboolean half;			// 16-bit shader maths is enabled
	const char *no4;		// why r_upscale 4 is running FSR 3.1
	char error4[160];
	char dir[MAX_OSPATH];
	qboolean ready3, ready4;	// the bridge has this device
	const struct fte_fsr_api *api;	// what made ctx
	void *ctx, *retire;
	int mode;
	struct fte_fsr_size size;
	vk_image_t output;
	struct vk_rendertarg result;
	struct fte_fsr_frame frame;	// the camera of the view being drawn
	unsigned int iw, ih, ow, oh;
	qboolean restart;		// the history is from before a gap
	struct
	{	// kept while the device is made
		struct vk_float8_features float8;
		VkPhysicalDeviceCooperativeMatrixFeaturesKHR matrix;
		VkPhysicalDeviceShaderIntegerDotProductFeatures dot;
		VkPhysicalDeviceSubgroupSizeControlFeatures subgroup;
		VkPhysicalDeviceSynchronization2Features sync2;
		VkPhysicalDeviceMaintenance4Features maint4;
		VkPhysicalDeviceVulkan11Features vk11;
	} f;
} vkup;

static void VK_FSR3_Status(const char *status)
{
	if (!vk_fsr_status.string || strcmp(vk_fsr_status.string, status))
		Cvar_ForceSet(&vk_fsr_status, status);
}
static void VK_FSR4_Status(const char *status)
{
	if (!vk_fsr4_status.string || strcmp(vk_fsr4_status.string, status))
		Cvar_ForceSet(&vk_fsr4_status, status);
}

#if defined(_WIN32) && defined(_WIN64)
static qboolean VK_FSR3_HaveExtension(const VkExtensionProperties *ext, unsigned int count, const char *name)
{
	while (count-- > 0)
		if (!strcmp(ext[count].extensionName, name))
			return true;
	return false;
}
#endif

// Before the device is made: check what FSR 3.1's shaders need, and with AMD's DLLs there on an AMD card, enable what
// FSR 4 looks for (AMD's sample framework, device_vk.cpp). The DLL only reads what the card supports, not what is on.
static void VK_FSR3_Features(const VkPhysicalDeviceFeatures *avail, VkPhysicalDeviceFeatures *features,
	VkPhysicalDeviceVulkan12Features *f12, void **next, const char **enabled, unsigned int *num, unsigned int capacity)
{
	PFN_vkGetPhysicalDeviceFeatures2 getfeatures = (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceFeatures2");
	PFN_vkGetPhysicalDeviceProperties2 getprops = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceProperties2");
	VkPhysicalDeviceSubgroupProperties subgroup = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
	VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
	VkPhysicalDeviceVulkan12Features have12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceFeatures2 have = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have12};

	vkup.available = false;
	if (vk.apiversion < VK_API_VERSION_1_2 || !getfeatures || !getprops)
	{
		VK_FSR3_Status("Needs a Vulkan 1.2 driver");
		return;
	}
	getprops(vk.gpu, &props);
	getfeatures(vk.gpu, &have);
	if (!avail->shaderStorageImageExtendedFormats || !avail->shaderStorageImageWriteWithoutFormat ||
		!(subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) || !(subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT))
	{
		VK_FSR3_Status("This graphics card cannot run it");
		return;
	}
	vkup.available = true;
	VK_FSR3_Status("Ready");
	features->shaderStorageImageExtendedFormats = true;
	features->shaderStorageImageWriteWithoutFormat = true;
	// Three of the passes have 16-bit shaders: same picture, 3-8% less time on an RTX 2080 SUPER.
	vkup.half = avail->shaderInt16 && have12.shaderFloat16 && have12.shaderSubgroupExtendedTypes && !COM_CheckParm("-nofsr16");
	if (vkup.half)
		features->shaderInt16 = f12->shaderFloat16 = f12->shaderSubgroupExtendedTypes = true;

#if defined(_WIN32) && defined(_WIN64)
	{
		static const char *const need[] = {"amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"};
		vfsfile_t *file;
		unsigned int i;
		vkup.no4 = "AMD's FSR 4 files are not in the fsr folder";
		if (props.properties.vendorID == VK_FSR_AMD)
			VK_FSR4_Status("Missing AMD's files in the fsr folder");
		if (!FS_SystemPath("fsr", FS_BINARYPATH, vkup.dir, sizeof(vkup.dir)) || !VK_DLSS_Absolute(vkup.dir))
			return;
		for (i = 0; i < countof(need); i++)
		{
			if (!(file = FS_OpenVFS(va("fsr/%s", need[i]), "rb", FS_BINARYPATH)))
				return;
			VFS_CLOSE(file);
		}
		vkup.dll = true;
		vkup.no4 = NULL;
		if (props.properties.vendorID == VK_FSR_AMD)
			VK_FSR4_Status("Ready");
	}
	if (props.properties.vendorID == VK_FSR_AMD)
	{
		uint32_t count = 0;
		VkExtensionProperties *ext = NULL;
		VkBool32 *bit;
		if (vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &count, NULL) == VK_SUCCESS && count)
			ext = malloc(sizeof(*ext) * count);
		if (ext && vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &count, ext) == VK_SUCCESS)
		{
			void *chain = NULL;
#define VK_FSR_WANT(m, type, name) \
			if (*num < capacity && VK_FSR3_HaveExtension(ext, count, name)) \
			{ \
				vkup.f.m.sType = type; \
				vkup.f.m.pNext = chain; \
				chain = &vkup.f.m; \
				enabled[(*num)++] = name; \
			}
			memset(&vkup.f, 0, sizeof(vkup.f));
			VK_FSR_WANT(float8, VK_FLOAT8_STYPE, "VK_EXT_shader_float8")
			VK_FSR_WANT(matrix, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)
			VK_FSR_WANT(dot, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME)
			VK_FSR_WANT(subgroup, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)
			VK_FSR_WANT(sync2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)
			VK_FSR_WANT(maint4, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, VK_KHR_MAINTENANCE_4_EXTENSION_NAME)
#undef VK_FSR_WANT
			vkup.f.vk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
			vkup.f.vk11.pNext = chain;
			chain = &vkup.f.vk11;
			// Ask with the same structures, so each comes back holding what the card has.
			have.pNext = chain;
			getfeatures(vk.gpu, &have);
			vkup.f.matrix.cooperativeMatrixRobustBufferAccess = false;
			vkup.f.vk11.protectedMemory = false;	// it needs a queue of its own
			vkup.f.vk11.multiview = vkup.f.vk11.multiviewGeometryShader = vkup.f.vk11.multiviewTessellationShader = false;
			while (chain)
			{	// put them in front of the engine's
				VkBaseOutStructure *s = chain;
				chain = s->pNext;
				s->pNext = *next;
				*next = s;
			}
			// The rest of 1.2 except debugging and multi-GPU parts, keeping what the engine already chose.
			have12.pNext = NULL;
			have12.bufferDeviceAddressCaptureReplay = have12.bufferDeviceAddressMultiDevice = false;
			for (bit = &f12->samplerMirrorClampToEdge; bit <= &f12->subgroupBroadcastDynamicId; bit++)
				*bit |= (&have12.samplerMirrorClampToEdge)[bit - &f12->samplerMirrorClampToEdge];
			features->shaderInt16 = avail->shaderInt16;
			features->shaderInt64 = avail->shaderInt64;
			features->shaderStorageImageReadWithoutFormat = avail->shaderStorageImageReadWithoutFormat;
			features->shaderUniformBufferArrayDynamicIndexing = avail->shaderUniformBufferArrayDynamicIndexing;
			features->shaderSampledImageArrayDynamicIndexing = avail->shaderSampledImageArrayDynamicIndexing;
			features->shaderStorageBufferArrayDynamicIndexing = avail->shaderStorageBufferArrayDynamicIndexing;
			features->shaderStorageImageArrayDynamicIndexing = avail->shaderStorageImageArrayDynamicIndexing;
		}
		free(ext);
	}
#else
	vkup.no4 = "FSR 4 needs 64-bit Windows";
#endif
}

static qboolean VK_FSR3_Prepare(const struct fte_fsr_api *api, qboolean *ready)
{
	struct fte_fsr_device dev = {0};
	if (*ready)
		return true;
	dev.instance = vk.instance;
	dev.gpu = vk.gpu;
	dev.device = vk.device;
	dev.gipa = vkGetInstanceProcAddr;
	dev.gdpa = vkGetDeviceProcAddr;
	dev.cache = vk.pipelinecache;	// saved in vulkan.pcache with the engine's own
	dev.half = vkup.half;
	dev.dir = vkup.dir;
	return *ready = api->init(&dev);
}

struct vk_fsr3_release
{
	const struct fte_fsr_api *api;
	void *ctx;
};
static void VK_FSR3_Release(void *job)
{
	struct vk_fsr3_release *r = job;
	r->api->release(r->ctx);
}

static void VK_FSR3_Free(qboolean drained)
{
	struct vk_fsr3_release r = {vkup.api, vkup.ctx};
	vkup.retire = NULL;
	if (r.ctx)
	{
		if (drained)
			VK_FSR3_Release(&r);
		else
			VK_AtFrameEnd(VK_FSR3_Release, &r, sizeof(r));
	}
	vkup.ctx = NULL;
	if (vkup.output.image)
	{
		if (drained)
			VK_DestroyVkTexture(&vkup.output);
		else
			VK_AtFrameEnd(VK_DestroyVkTexture_Delayed, &vkup.output, sizeof(vkup.output));
		memset(&vkup.output, 0, sizeof(vkup.output));
	}
}

static void VK_FSR3_Retire(void *job)
{
	if (vkup.retire == job)
		VK_FSR3_Free(true);
}

static void VK_FSR3_Shutdown(void)
{
	VK_FSR3_Free(true);
	if (vkup.ready4)
		FSR4_GetAPI()->shutdown();
	if (vkup.ready3)
		FSR3_GetAPI()->shutdown();
	memset(&vkup, 0, sizeof(vkup));
	vk_fsr_lodbias = 0;
	VK_FSR3_Status("");
	VK_FSR4_Status("");
}

static void VK_FSR3_Failed(const char *reason)
{
	Con_Printf(CON_WARNING"[FSR] %s; using FSR 1\n", reason);
	vkup.available = false;
	VK_FSR3_Status(reason);
}

// Would r_upscale 3 or 4 draw a view of this size?
static qboolean VK_FSR3_Size(float scale, const pxrect_t *rect)
{
	if (r_upscale.ival < 3 || !vkup.available || !(scale > 0) || scale > 1)
		return false;
	vkup.ow = rect->width;
	vkup.oh = rect->height;
	vkup.iw = rect->width * scale;
	vkup.ih = rect->height * scale;
	return rect->width > 0 && rect->height > 0 && vkup.iw >= 64 && vkup.ih >= 32;
}

// This frame's offset in pixels: a longer pattern the more there is to fill in (AMD's 8 * scale squared).
static void VK_FSR3_Jitter(float *jx, float *jy)
{
	const float ratio = (float)vkup.ow / vkup.iw;
	const unsigned int phases = bound(8, (int)ceil(8 * ratio * ratio), 128);
	const unsigned int phase = vkmotion.frame % phases + 1;
	*jx = VK_TAA_Halton(phase, 2) - 0.5f;
	*jy = VK_TAA_Halton(phase, 3) - 0.5f;
}

// Once for each screen's main view, whether it runs or not.
static void VK_FSR3_View(qboolean running)
{
	const float lodbias = running ? log((float)vkup.iw / vkup.ow) / log(2) - 1 : 0;
	if (fabs(lodbias - vk_fsr_lodbias) > 0.01)
	{	// texture detail for the size it ends up at, not the size it is drawn at
		vk_fsr_lodbias = lodbias;
		Image_TextureMode_Callback(NULL, NULL);
	}
	if (running)
		return;
	if (vkup.ctx && !vkup.retire)
	{	// kept until the last frame that uses it has finished
		void *self = &vkup;
		vkup.retire = VK_AtFrameEnd(VK_FSR3_Retire, &self, sizeof(self));
		vkup.restart = true;
	}
	if (vkup.available)
		VK_FSR3_Status(r_upscale.ival < 3 ? "Ready" : vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT ? "Turn off MSAA" :
			vk_dlss.ival && vkdlss.sr.available ? "DLSS is on" : vk_motion_preview.ival ? "Turn off motion preview" : "Unsupported view or size");
}

static void VK_FSR3_Camera(void)
{
	vkup.frame.znear = r_refdef.mindist;
	vkup.frame.zfar = r_refdef.maxdist;
	vkup.frame.fovy = 2 * atan(1 / r_refdef.m_projection_std[5]);
}

static qboolean VK_FSR3_Create(int mode, const struct fte_fsr_size *size)
{
	VkImageFormatProperties props;
	VK_FSR3_Free(false);
	if (vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
			VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &props) != VK_SUCCESS ||
		size->ow > props.maxExtent.width || size->oh > props.maxExtent.height || !VK_DLSS_Output(&vkup.output, size->ow, size->oh, "FSR output"))
	{
		VK_FSR3_Failed("Cannot make the output image");
		return false;
	}
	vkup.size = *size;
	vkup.mode = mode;
	if (mode >= 4 && vkup.dll)
	{
		vkup.api = FSR4_GetAPI();
		if (VK_FSR3_Prepare(vkup.api, &vkup.ready4))
			vkup.ctx = vkup.api->create(size);
		if (vkup.ctx)
			return true;
		Q_strncpyz(vkup.error4, vkup.api->error(), sizeof(vkup.error4));
		vkup.no4 = vkup.error4;
		vkup.dll = false;	// once: not a new attempt at every size
		if (*vk_fsr4_status.string)
			VK_FSR4_Status(vkup.no4);
		Con_Printf(CON_WARNING"[FSR] %s; using FSR 3.1\n", vkup.no4);
	}
	vkup.api = FSR3_GetAPI();
	if (VK_FSR3_Prepare(vkup.api, &vkup.ready3))
		vkup.ctx = vkup.api->create(size);
	if (!vkup.ctx)
	{
		VK_FSR3_Failed(vkup.api->error());
		VK_FSR3_Free(false);
		return false;
	}
	return true;
}

// The scene as drawn in, the upscaled view out; the scene itself if it failed.
static struct vk_rendertarg *VK_FSR3_Pass(struct vk_rendertarg *scene, texid_t mv, qboolean reset, float jx, float jy, float dt)
{
	const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	const VkPipelineStageFlags readers = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute;
	const VkPipelineStageFlags ds = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkImageAspectFlags ca = VK_IMAGE_ASPECT_COLOR_BIT, da = VKBE_DepthAspect();
	const VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	struct fte_fsr_frame *f = &vkup.frame;
	struct fte_fsr_size size = {0};
	vk_image_t *source = scene->q_colour.vkimage;
	VkCommandBuffer cmd;
	qboolean success;
	const char *status;

	if (!source || !source->image || !scene->depth.image || !mv->vkimage || !mv->vkimage->image)
	{
		VK_FSR3_Failed("Missing Vulkan inputs");
		return scene;
	}
	size.iw = scene->width;
	size.ih = scene->height;
	size.ow = vkup.ow;
	size.oh = vkup.oh;
	size.hdr = !!(scene->rpassflags & RP_FP16);
	size.srgb = !(vid.flags & VID_SRGBAWARE);
	size.infinite = f->zfar <= f->znear;
	vkup.retire = NULL;
	if (!vkup.ctx || vkup.mode != r_upscale.ival || memcmp(&size, &vkup.size, sizeof(size)))
	{
		const double start = Sys_DoubleTime();
		if (!VK_FSR3_Create(r_upscale.ival, &size))
			return scene;
		Con_DLPrintf(r_capturelog.ival ? 0 : 1, "[FSR] %s, %ux%u -> %ux%u, set up in %.0f ms\n", vkup.api->version(vkup.ctx),
			size.iw, size.ih, size.ow, size.oh, (Sys_DoubleTime() - start) * 1000);
		reset = true;
	}
	f->colour.image = source->image;
	f->colour.format = source->vkformat;
	f->depth.image = scene->depth.image;
	f->depth.format = vk.depthformat;
	f->motion.image = mv->vkimage->image;
	f->motion.format = mv->vkimage->vkformat;
	f->output.image = vkup.output.image;
	f->output.format = vkup.output.vkformat;
	f->output.storage = true;
	f->colour.width = f->depth.width = f->motion.width = size.iw;
	f->colour.height = f->depth.height = f->motion.height = size.ih;
	f->output.width = size.ow;
	f->output.height = size.oh;
	f->jx = jx;
	f->jy = jy;
	f->dt_ms = dt;
	f->sharpen = bound(0, r_upscale_sharpen.value, 1);
	f->reset = reset || vkup.restart;
	vkup.restart = false;
	if (r_capturelog.ival && !r_refdef.recurse)
		Con_Printf("[capture] VK fsr3 %ux%u -> %ux%u frame %u jitter %g %g dt %g%s\n", size.iw, size.ih, size.ow, size.oh,
			vkmotion.frame, jx, jy, dt, f->reset ? " reset" : "");

	cmd = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &begin);
	set_image_layout(cmd, source->image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
	set_image_layout(cmd, mv->vkimage->image, ca, read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, read, VK_ACCESS_SHADER_READ_BIT, compute);
	set_image_layout(cmd, scene->depth.image, da, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds, read, VK_ACCESS_SHADER_READ_BIT, compute);
	set_image_layout(cmd, vkup.output.image, ca, vkup.output.layout,
		vkup.output.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT, readers,
		VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute);
	success = vkup.api->draw(cmd, vkup.ctx, f);
	// As VK_DLSS_Pass: finish the compute reads before these targets are drawn to again.
	set_image_layout(cmd, source->image, ca, read, VK_ACCESS_SHADER_READ_BIT, compute,
		read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	set_image_layout(cmd, mv->vkimage->image, ca, read, VK_ACCESS_SHADER_READ_BIT, compute,
		read, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	set_image_layout(cmd, scene->depth.image, da, read, VK_ACCESS_SHADER_READ_BIT, compute, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, ds);
	set_image_layout(cmd, vkup.output.image, ca, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, compute,
		read, VK_ACCESS_SHADER_READ_BIT, readers);
	vkup.output.layout = read;
	vkEndCommandBuffer(cmd);
	VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	if (!success)
	{
		VK_FSR3_Failed(vkup.api->error());
		return scene;
	}

	vkup.result.width = size.ow;
	vkup.result.height = size.oh;
	vkup.result.rpassflags = RP_FP16;	// VK_BloomPass must measure exposure via its float preview
	vkup.result.q_colour.vkimage = &vkup.output;
	vkup.result.q_colour.width = size.ow;
	vkup.result.q_colour.height = size.oh;
	vkup.result.q_colour.status = TEX_LOADED;
	vkup.result.q_colour.flags = RT_IMAGEFLAGS;
	status = va("%s, %ux%u to %ux%u%s%s", vkup.api->version(vkup.ctx), size.iw, size.ih, size.ow, size.oh,
		r_upscale.ival >= 4 && vkup.no4 ? ". " : "", r_upscale.ival >= 4 && vkup.no4 ? vkup.no4 : "");
	VK_FSR3_Status(status);
	return &vkup.result;
}
