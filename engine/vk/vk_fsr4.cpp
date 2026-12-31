/* FTESurf: AMD FSR 4 through AMD's own signed DLLs (FSR SDK 2.4, Vulkan), which exist for 64-bit Windows only. Nothing
 * of AMD's is linked or shipped: a player who wants it puts the DLLs in the "fsr" folder beside the game. AMD's loader
 * picks the best version the card can run, so a card without FSR 4 gets AMD's FSR 3.1 from the same DLL. */
#include "vk_fsr3.h"
#ifdef VKQUAKE
#if defined(_WIN32) && defined(_WIN64)
#include <windows.h>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "fsr3/ffx-api/upscalers/include/ffx_upscale.h"
#include "fsr3/ffx-api/api/include/vk/ffx_api_vk.h"

static struct
{
	HMODULE loader;
	PfnFfxCreateContext create;
	PfnFfxDestroyContext destroy;
	PfnFfxQuery query;
	PfnFfxDispatch dispatch;
	VkDeviceContext device;
} fsr4;
static char fsr4_error[160];

struct fsr4_context
{
	ffxContext ctx;
	int infinite, srgb;
	char version[48];
};

static int FSR4_Fail(const char *what, unsigned int code)
{
	snprintf(fsr4_error, sizeof(fsr4_error), "FSR 4 %s failed (%u)", what, code);
	return 0;
}

static int FSR4_Init(const struct fte_fsr_device *dev)
{
	wchar_t path[1024];
	char name[1024];
	memset(&fsr4, 0, sizeof(fsr4));
	snprintf(name, sizeof(name), "%s\\amd_fidelityfx_loader_vk.dll", dev->dir);
	for (char *c = name; *c; c++)
		if (*c == '/')
			*c = '\\';
	if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, path, sizeof(path) / sizeof(*path)))
		return FSR4_Fail("path", GetLastError());
	// The loader finds the upscaler DLL beside itself. Never the current folder or PATH.
	fsr4.loader = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!fsr4.loader)
		return FSR4_Fail("DLL load", GetLastError());
	fsr4.create = (PfnFfxCreateContext)(void *)GetProcAddress(fsr4.loader, "ffxCreateContext");
	fsr4.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(fsr4.loader, "ffxDestroyContext");
	fsr4.query = (PfnFfxQuery)(void *)GetProcAddress(fsr4.loader, "ffxQuery");
	fsr4.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(fsr4.loader, "ffxDispatch");
	if (!fsr4.create || !fsr4.destroy || !fsr4.query || !fsr4.dispatch)
		return FSR4_Fail("DLL functions", 0);
	fsr4.device.vkDevice = dev->device;
	fsr4.device.vkPhysicalDevice = dev->gpu;
	fsr4.device.vkDeviceProcAddr = dev->gdpa;
	return 1;
}

static void FSR4_Release(void *ctx)
{
	fsr4_context *c = (fsr4_context *)ctx;
	if (!c)
		return;
	if (c->ctx)
		fsr4.destroy(&c->ctx, NULL);
	free(c);
}

static void *FSR4_Create(const struct fte_fsr_size *size)
{
	fsr4_context *c = (fsr4_context *)calloc(1, sizeof(*c));
	ffxCreateBackendVKDesc backend = {};
	ffxCreateContextDescUpscaleVersion api = {};
	ffxCreateContextDescUpscale desc = {};
	ffxQueryGetProviderVersion version = {};
	ffxReturnCode_t err;
	if (!c)
	{
		FSR4_Fail("memory allocation", 0);
		return NULL;
	}
	backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	backend.deviceContext = fsr4.device;
	api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
	api.header.pNext = &backend.header;
	api.version = FFX_UPSCALER_VERSION;
	desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	desc.header.pNext = &api.header;
	desc.maxRenderSize.width = size->iw;
	desc.maxRenderSize.height = size->ih;
	desc.maxUpscaleSize.width = size->ow;
	desc.maxUpscaleSize.height = size->oh;
	if (size->hdr)
		desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
	if (size->infinite)
		desc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
	if (size->srgb)
		desc.flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
	c->infinite = size->infinite;
	c->srgb = size->srgb;
	err = fsr4.create(&c->ctx, &desc.header, NULL);
	if (err != FFX_API_RETURN_OK)
	{
		FSR4_Fail("setup", err);
		c->ctx = NULL;
		FSR4_Release(c);
		return NULL;
	}
	version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
	if (fsr4.query(&c->ctx, &version.header) == FFX_API_RETURN_OK && version.versionName)
		snprintf(c->version, sizeof(c->version), "FSR %s (AMD DLL)", version.versionName);
	else
		snprintf(c->version, sizeof(c->version), "FSR (AMD DLL)");
	return c;
}

static struct FfxApiResource FSR4_Image(const struct fte_fsr_image *image, bool depth)
{
	struct FfxApiResource r = {};
	r.resource = (void *)image->image;
	r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
	r.description.format = ffxApiGetSurfaceFormatVK(image->format);
	r.description.width = image->width;
	r.description.height = image->height;
	r.description.depth = r.description.mipCount = 1;
	r.description.usage = depth ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : FFX_API_RESOURCE_USAGE_READ_ONLY;
	if (image->format == VK_FORMAT_D24_UNORM_S8_UINT || image->format == VK_FORMAT_D32_SFLOAT_S8_UINT || image->format == VK_FORMAT_D16_UNORM_S8_UINT)
		r.description.usage |= FFX_API_RESOURCE_USAGE_STENCILTARGET;
	if (image->storage)
		r.description.usage |= FFX_API_RESOURCE_USAGE_UAV;
	r.state = image->storage ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
	return r;
}

static int FSR4_Draw(VkCommandBuffer cmd, void *ctx, const struct fte_fsr_frame *f)
{
	fsr4_context *c = (fsr4_context *)ctx;
	ffxDispatchDescUpscale d = {};
	d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	d.commandList = (void *)cmd;
	d.color = FSR4_Image(&f->colour, false);
	d.depth = FSR4_Image(&f->depth, true);
	d.motionVectors = FSR4_Image(&f->motion, false);
	d.output = FSR4_Image(&f->output, false);
	d.jitterOffset.x = f->jx;
	d.jitterOffset.y = f->jy;
	d.motionVectorScale.x = d.motionVectorScale.y = 1;	// already pixels
	d.renderSize.width = f->colour.width;
	d.renderSize.height = f->colour.height;
	d.upscaleSize.width = f->output.width;
	d.upscaleSize.height = f->output.height;
	d.enableSharpening = f->sharpen > 0;
	d.sharpness = f->sharpen;
	d.frameTimeDelta = f->dt_ms;
	d.preExposure = 1;
	d.reset = !!f->reset;
	d.cameraNear = f->znear;
	d.cameraFar = c->infinite ? FLT_MAX : f->zfar;
	d.cameraFovAngleVertical = f->fovy;
	d.viewSpaceToMetersFactor = 0.01905f;	// a Source unit
	if (c->srgb)
		d.flags |= FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
	ffxReturnCode_t err = fsr4.dispatch(&c->ctx, &d.header);
	return err == FFX_API_RETURN_OK || FSR4_Fail("pass", err);
}

static void FSR4_Shutdown(void)
{
	if (fsr4.loader)
		FreeLibrary(fsr4.loader);
	memset(&fsr4, 0, sizeof(fsr4));
}
static const char *FSR4_Version(void *ctx) { return ((fsr4_context *)ctx)->version; }
static const char *FSR4_Error(void) { return fsr4_error; }

extern "C" const struct fte_fsr_api *FSR4_GetAPI(void)
{
	static const struct fte_fsr_api api = {FSR4_Init, FSR4_Create, FSR4_Draw, FSR4_Release, FSR4_Shutdown, FSR4_Version, FSR4_Error};
	return &api;
}
#else
extern "C" const struct fte_fsr_api *FSR4_GetAPI(void)
{
	return 0;
}
#endif
#endif
