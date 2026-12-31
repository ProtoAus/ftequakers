/* FTESurf: AMD FSR 3.1.4 (vk/fsr3, MIT) built into the engine, and AMD's own FSR 4 DLL through its public interface.
 * One file on purpose: AMD's sources are included here, so their names stay out of the engine and the build has one
 * more object. Nothing in it needs the C++ runtime library. */
#ifdef VKQUAKE
#define VK_NO_PROTOTYPES	// the engine has no link-time Vulkan loader; the few direct calls are looked up below
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cfloat>
#include "vk_fsr3.h"

#ifdef __GNUC__
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#pragma GCC diagnostic ignored "-Wreorder"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wswitch"
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#endif

#define FTE_VKDIRECT(n) static PFN_##n n;
#define FTE_VKDIRECTS \
	FTE_VKDIRECT(vkEnumerateDeviceExtensionProperties) \
	FTE_VKDIRECT(vkGetPhysicalDeviceFeatures) \
	FTE_VKDIRECT(vkGetPhysicalDeviceFeatures2) \
	FTE_VKDIRECT(vkGetPhysicalDeviceProperties) \
	FTE_VKDIRECT(vkGetPhysicalDeviceProperties2) \
	FTE_VKDIRECT(vkGetPhysicalDeviceMemoryProperties)

namespace fsr3
{
FTE_VKDIRECTS
static PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;
static PFN_vkCreateBuffer vkCreateBuffer;
#undef FTE_VKDIRECT
}
using namespace fsr3;

#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof(*(a)))
#endif
#ifndef _WIN32
#define sprintf_s snprintf
template<size_t N> static void wcscpy_s(wchar_t (&out)[N], const wchar_t *in)
{
	size_t i = 0;
	for (; i + 1 < N && in[i]; i++)
		out[i] = in[i];
	out[i] = 0;
}
#endif

// Unused by the parts built here, and <shared_mutex> would need the C++ runtime.
#define FFX_MUTEX int
#define FFX_MUTEX_LOCK(x) ((void)0)
#define FFX_MUTEX_LOCK_SHARED(x) ((void)0)
#define FFX_MUTEX_UNLOCK(x) ((void)0)
#define FFX_MUTEX_UNLOCK_SHARED(x) ((void)0)
#if __cplusplus >= 202002L
#include <bit>
#endif
#include "fsr3/include/FidelityFX/host/ffx_types.h"
#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif
#include "fsr3/src/shared/ffx_assert.cpp"
#include "fsr3/src/shared/ffx_message.cpp"
#include "fsr3/src/shared/ffx_object_management.cpp"
#include "fsr3/src/shared/ffx_breadcrumbs_list.cpp"
#include "fsr3/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
#include "fsr3/src/backends/vk/ffx_vk.cpp"
#include "fsr3/fsr3_shaders.h"

FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effect, FfxPass pass, FfxBindStage, uint32_t options, FfxShaderBlob *out)
{
	const uint32_t need = FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS;
	const uint32_t missing = FSR3UPSCALER_SHADER_PERMUTATION_JITTER_MOTION_VECTORS | FSR3UPSCALER_SHADER_PERMUTATION_DEPTH_INVERTED |
		FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE | FSR3UPSCALER_SHADER_PERMUTATION_FORCE_WAVE64;
	if (effect != FFX_EFFECT_FSR3UPSCALER || pass >= _countof(fsr3_table) || (options & (need | missing)) != need)
		return FFX_ERROR_INVALID_ENUM;
	memcpy((void *)out, &fsr3_blobs[fsr3_table[pass][
		!!(options & FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT) * 2 +
		!!(options & FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16)]], sizeof(*out));
	return FFX_OK;
}
FfxErrorCode ffxIsWave64(FfxEffect, uint32_t, bool &wave64)
{
	wave64 = false;
	return FFX_OK;
}

struct fsr3_context
{
	FfxInterface backend;
	FfxResourceInternal shared[3];
	int numshared, hdr, infinite;
	bool created;
	FfxFsr3UpscalerContext context;
};
static VkDeviceContext fsr3_device;
static char fsr3_error[128];

static bool FSR3_Fail(const char *what, FfxErrorCode code)
{
	snprintf(fsr3_error, sizeof(fsr3_error), "FSR 3.1 %s failed (%x)", what, (unsigned int)code);
	return false;
}

static int FSR3_Init(const struct fte_fsr_device *dev)
{
	memset(&fsr3_device, 0, sizeof(fsr3_device));
	vkGetDeviceProcAddr = dev->gdpa;
#define FTE_VKDIRECT(n) if (!(n = (PFN_##n)dev->gipa(dev->instance, #n))) { snprintf(fsr3_error, sizeof(fsr3_error), "no " #n); return 0; }
	FTE_VKDIRECTS
#undef FTE_VKDIRECT
	vkCreateBuffer = (PFN_vkCreateBuffer)dev->gdpa(dev->device, "vkCreateBuffer");
	fteHalf = !!dev->half;
	fteCache = dev->cache;
	fsr3_device.vkDevice = dev->device;
	fsr3_device.vkPhysicalDevice = dev->gpu;
	fsr3_device.vkDeviceProcAddr = dev->gdpa;
	return 1;
}

static void FSR3_Release(void *ctx)
{
	fsr3_context *c = (fsr3_context *)ctx;
	if (!c)
		return;
	while (c->numshared > 0)
		c->backend.fpDestroyResource(&c->backend, c->shared[--c->numshared], 0);
	if (c->created)
		ffxFsr3UpscalerContextDestroy(&c->context);
	free(c->backend.scratchBuffer);
	free(c);
}

static void *FSR3_Create(const struct fte_fsr_size *size)
{
	fsr3_context *c = (fsr3_context *)calloc(1, sizeof(*c));
	FfxFsr3UpscalerContextDescription desc = {};
	FfxFsr3UpscalerSharedResourceDescriptions shared = {};
	const size_t scratch = ffxGetScratchMemorySizeVK(fsr3_device.vkPhysicalDevice, 1);
	void *mem = calloc(1, scratch);
	FfxErrorCode err;
	if (!c || !mem)
	{
		free(c);
		free(mem);
		FSR3_Fail("memory allocation", FFX_ERROR_OUT_OF_MEMORY);
		return NULL;
	}
	c->backend.scratchBuffer = mem;
	err = ffxGetInterfaceVK(&c->backend, ffxGetDeviceVK(&fsr3_device), mem, scratch, 1);
	c->backend.scratchBuffer = mem;
	if (err == FFX_OK)
	{
		desc.backendInterface = c->backend;
		desc.maxRenderSize.width = size->iw;
		desc.maxRenderSize.height = size->ih;
		desc.maxUpscaleSize.width = size->ow;
		desc.maxUpscaleSize.height = size->oh;
		if (size->hdr)
			desc.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
		if (size->infinite)
			desc.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE;
		c->infinite = size->infinite;
		err = ffxFsr3UpscalerContextCreate(&c->context, &desc);
		c->created = err == FFX_OK;
	}
	if (err == FFX_OK)
		err = ffxFsr3UpscalerGetSharedResourceDescriptions(&c->context, &shared);
	if (err == FFX_OK)
	{
		const FfxCreateResourceDescription *res[3] = {&shared.dilatedDepth, &shared.dilatedMotionVectors, &shared.reconstructedPrevNearestDepth};
		for (int i = 0; i < 3 && err == FFX_OK; i++)
		{
			err = c->backend.fpCreateResource(&c->backend, res[i], 0, &c->shared[i]);
			if (err == FFX_OK)
				c->numshared++;
		}
	}
	if (err != FFX_OK)
	{
		FSR3_Fail("setup", err);
		FSR3_Release(c);
		return NULL;
	}
	return c;
}

static FfxResource FSR3_Image(const struct fte_fsr_image *image, const wchar_t *name)
{
	VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = image->format;
	info.extent.width = image->width;
	info.extent.height = image->height;
	info.extent.depth = info.mipLevels = info.arrayLayers = 1;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (image->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
	return ffxGetResourceVK((void *)image->image, ffxGetImageResourceDescriptionVK(image->image, info), name,
		image->storage ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ);
}

static int FSR3_Draw(VkCommandBuffer cmd, void *ctx, const struct fte_fsr_frame *f)
{
	fsr3_context *c = (fsr3_context *)ctx;
	FfxFsr3UpscalerDispatchDescription d = {};
	d.commandList = ffxGetCommandListVK(cmd);
	d.color = FSR3_Image(&f->colour, L"colour");
	d.depth = FSR3_Image(&f->depth, L"depth");
	d.motionVectors = FSR3_Image(&f->motion, L"motion");
	d.output = FSR3_Image(&f->output, L"output");
	d.dilatedDepth = c->backend.fpGetResource(&c->backend, c->shared[0]);
	d.dilatedMotionVectors = c->backend.fpGetResource(&c->backend, c->shared[1]);
	d.reconstructedPrevNearestDepth = c->backend.fpGetResource(&c->backend, c->shared[2]);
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
	FfxErrorCode err = ffxFsr3UpscalerContextDispatch(&c->context, &d);
	return err == FFX_OK || FSR3_Fail("pass", err);
}

static void FSR3_Shutdown(void) {}
static const char *FSR3_Version(void *) { return "FSR 3.1.4"; }
static const char *FSR3_Error(void) { return fsr3_error; }

extern "C" const struct fte_fsr_api *FSR3_GetAPI(void)
{
	static const struct fte_fsr_api api = {FSR3_Init, FSR3_Create, FSR3_Draw, FSR3_Release, FSR3_Shutdown, FSR3_Version, FSR3_Error};
	return &api;
}
#endif
