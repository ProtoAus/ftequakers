/* Build as an optional module with the official NVIDIA DLSS Super Resolution SDK. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <locale.h>
#include "../../engine/vk/vk_dlss_api.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_vk.h"
#ifdef FTE_DLSS_NR
#include "nvsdk_ngx_helpers_dlssnr_vk.h"
#endif

#ifdef _WIN32
#include <windows.h>
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

static const char project[] = "f9c98092-3ad5-4eee-811e-e94e79ae5e41";
static wchar_t runtime[4096], appdata[4096];
static const wchar_t *search[] = {runtime};
static NVSDK_NGX_FeatureCommonInfo common;
static NVSDK_NGX_Parameter *params;
static VkDevice device;
static char status[160];
static int verbose;

static int result(const char *operation, NVSDK_NGX_Result code)
{
	if (NVSDK_NGX_SUCCEED(code))
		return 1;
	snprintf(status, sizeof(status), "%s failed (NGX 0x%08x)", operation, (unsigned)code);
	return 0;
}

static void NVSDK_CONV log_ngx(const char *message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature component)
{
	(void)level;
	(void)component;
	if (verbose)
		fprintf(stderr, "[NGX] %s\n", message);
}

static int paths(const char *path)
{
#ifdef _WIN32
	DWORD count = GetTempPathW(sizeof(appdata)/sizeof(*appdata), appdata);
	if (!count || count >= sizeof(appdata)/sizeof(*appdata) ||
		!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, runtime, sizeof(runtime)/sizeof(*runtime)))
#else
	const char *home = getenv("HOME");
	locale_t locale = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0), previous;
	size_t len, datalen;
	if (!locale)
	{
		snprintf(status, sizeof(status), "unable to create UTF-8 locale");
		return 0;
	}
	previous = uselocale(locale);
	len = mbstowcs(runtime, path, sizeof(runtime)/sizeof(*runtime));
	datalen = home && *home == '/' ? mbstowcs(appdata, home, sizeof(appdata)/sizeof(*appdata)) : (size_t)-1;
	uselocale(previous);
	freelocale(locale);
	if (len >= sizeof(runtime)/sizeof(*runtime) || datalen >= sizeof(appdata)/sizeof(*appdata))
#endif
	{
		snprintf(status, sizeof(status), "invalid runtime or application-data path");
		return 0;
	}
	common.PathListInfo.Path = search;
	common.PathListInfo.Length = 1;
	verbose = getenv("FTE_NGX_LOG") != NULL;
	common.LoggingInfo.MinimumLoggingLevel = verbose ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_ON;
	common.LoggingInfo.DisableOtherLoggingSinks = true;
	common.LoggingInfo.LoggingCallback = log_ngx;
	return 1;
}

static int feature_extensions(NVSDK_NGX_Feature feature, VkInstance instance, VkPhysicalDevice gpu,
	uint32_t *count, VkExtensionProperties **out)
{
	NVSDK_NGX_FeatureDiscoveryInfo info = {
		NVSDK_NGX_Version_API, feature,
		{NVSDK_NGX_Application_Identifier_Type_Project_Id, {.ProjectDesc = {project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "FTE Vulkan"}}},
		appdata, &common
	};
#ifdef _WIN32
	wchar_t file[4096];
	const wchar_t *name = feature == NVSDK_NGX_Feature_SuperSampling ? L"nvngx_dlss.dll" : L"nvngx_dlssnr.dll";
	if (swprintf(file, sizeof(file)/sizeof(*file), L"%ls\\%ls", runtime, name) < 0 || GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES)
	{
		snprintf(status, sizeof(status), "Missing %ls", name);
		return 0;
	}
#endif
	if (gpu)
		return result("device extensions", NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, gpu, &info, count, out));
	return result("instance extensions", NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&info, count, out));
}

static int extensions(VkInstance instance, VkPhysicalDevice gpu, uint32_t *count, VkExtensionProperties **out)
{
	return feature_extensions(NVSDK_NGX_Feature_SuperSampling, instance, gpu, count, out);
}

static int init(VkInstance instance, VkPhysicalDevice gpu, VkDevice dev, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa)
{
	int available = 0;
	if (!result("init", NVSDK_NGX_VULKAN_Init_with_ProjectID(project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "FTE Vulkan", appdata,
		instance, gpu, dev, gipa, gdpa, &common, NVSDK_NGX_Version_API)))
		return 0;
	device = dev;
	if (!result("capabilities", NVSDK_NGX_VULKAN_GetCapabilityParameters(&params)) ||
		!result("Super Resolution capability", NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_Available, &available)))
		return 0;
	if (!available)
	{
		int reason = 0;
		NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &reason);
		snprintf(status, sizeof(status), "Super Resolution unavailable (NGX 0x%08x)", (unsigned)reason);
	}
	return available != 0;
}

static NVSDK_NGX_PerfQuality_Value quality(int mode)
{
	switch (mode)
	{
	case FTE_NGX_DLAA:			return NVSDK_NGX_PerfQuality_Value_DLAA;
	case FTE_NGX_BALANCED:		return NVSDK_NGX_PerfQuality_Value_Balanced;
	case FTE_NGX_PERFORMANCE:	return NVSDK_NGX_PerfQuality_Value_MaxPerf;
	case FTE_NGX_ULTRA:			return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
	default:					return NVSDK_NGX_PerfQuality_Value_MaxQuality;
	}
}

static int size(int mode, uint32_t ow, uint32_t oh, uint32_t *iw, uint32_t *ih)
{
	uint32_t minw, minh, maxw, maxh;
	float sharpness;
	return result("optimal settings", NGX_DLSS_GET_OPTIMAL_SETTINGS(params, ow, oh, quality(mode), iw, ih,
		&maxw, &maxh, &minw, &minh, &sharpness));
}

static int create(VkCommandBuffer cmd, int mode, uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh, int hdr, void **feature)
{
	NVSDK_NGX_DLSS_Create_Params in = {{iw, ih, ow, oh, quality(mode)}, 0, 0};
	NVSDK_NGX_Handle *handle = NULL;
	int ok;
	in.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
	if (hdr)
		in.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
	ok = result("create", NGX_VULKAN_CREATE_DLSS_EXT1(device, cmd, 1, 1, &handle, params, &in));
	if (ok && !handle)
		snprintf(status, sizeof(status), "create returned no feature handle");
	*feature = ok ? handle : NULL;
	return ok && handle != NULL;
}

static NVSDK_NGX_Resource_VK resource(const struct fte_ngx_image *image, bool rw)
{
	VkImageSubresourceRange range = {image->aspect, 0, 1, 0, 1};
	return NVSDK_NGX_Create_ImageView_Resource_VK(image->view, image->image, range, image->format,
		image->width, image->height, rw);
}

static int draw(VkCommandBuffer cmd, void *feature, const struct fte_ngx_image *colour, const struct fte_ngx_image *depth,
	const struct fte_ngx_image *motion, const struct fte_ngx_image *output, float jx, float jy, int reset, float dt_ms)
{
	NVSDK_NGX_Resource_VK c = resource(colour, false), d = resource(depth, false);
	NVSDK_NGX_Resource_VK m = resource(motion, false), o = resource(output, true);
	NVSDK_NGX_VK_DLSS_Eval_Params in = {0};
	in.Feature.pInColor = &c;
	in.Feature.pInOutput = &o;
	in.pInDepth = &d;
	in.pInMotionVectors = &m;
	in.InJitterOffsetX = jx;
	in.InJitterOffsetY = jy;
	in.InRenderSubrectDimensions.Width = colour->width;
	in.InRenderSubrectDimensions.Height = colour->height;
	in.InReset = reset;
	in.InPreExposure = in.InExposureScale = 1.0f;
	in.InFrameTimeDeltaInMsec = dt_ms;
	return result("evaluate", NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, feature, params, &in));
}

#ifdef FTE_DLSS_NR
// The helpers write caller-owned resource pointers into the parameter block. Never feed
// SR state (or last frame's NR resources) back into another feature's create/evaluate.
static NVSDK_NGX_Parameter *nr_params;
static unsigned int nr_style, nr_network;

static void nr_choose(unsigned int style, unsigned int network)
{
	nr_style = style;
	nr_network = network;
}

static int nr_extensions(VkInstance instance, VkPhysicalDevice gpu, uint32_t *count, VkExtensionProperties **out)
{
	return feature_extensions(NVSDK_NGX_Feature_DLSSNR, instance, gpu, count, out);
}

static int nr_available(void)
{
	int available = 0, update = 0, reason = 0;
	if (!params)
		return 0;
	if (NVSDK_NGX_SUCCEED(NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_DLSSNR_Available, &available)) && available)
		return result("NR parameters", NVSDK_NGX_VULKAN_AllocateParameters(&nr_params)) && nr_params != NULL;
	NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_DLSSNR_NeedsUpdatedDriver, &update);
	NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_DLSSNR_FeatureInitResult, &reason);
	if (update)
		snprintf(status, sizeof(status), "Update NVIDIA driver");
	else
		snprintf(status, sizeof(status), "NR unavailable on this GPU/driver (NGX 0x%08x)", (unsigned)reason);
	return 0;
}

static int nr_create(VkCommandBuffer cmd, uint32_t width, uint32_t height, void **feature)
{
	NVSDK_NGX_DLSSNR_Create_Params in = {width, height};
	NVSDK_NGX_Handle *handle = NULL;
	NVSDK_NGX_Parameter_SetI(nr_params, NVSDK_NGX_Parameter_DLSSNR_Hint_Render_Preset, (int)nr_network);
	int ok = result("NR create", NGX_VULKAN_CREATE_DLSSNR_EXT1(device, cmd, 1, 1, &handle, nr_params, &in));
	if (ok && !handle)
		snprintf(status, sizeof(status), "NR create returned no handle");
	*feature = ok ? handle : NULL;
	return ok && handle != NULL;
}

static int nr_draw(VkCommandBuffer cmd, void *feature, const struct fte_ngx_image *colour, const struct fte_ngx_image *depth,
	const struct fte_ngx_image *motion, const struct fte_ngx_image *output, float intensity, int reset,
	float jitter_x, float jitter_y)
{
	NVSDK_NGX_Resource_VK c = resource(colour, false), d = resource(depth, false);
	NVSDK_NGX_Resource_VK m = resource(motion, false), o = resource(output, true);
	NVSDK_NGX_VK_DLSSNR_Eval_Params in = {0};
	in.pInColor = &c;
	in.pInOutput = &o;
	in.pInDepth = &d;
	in.pInMVec = &m;
	in.InColorSubrectSize.Width = in.InOutputSubrectSize.Width = colour->width;
	in.InColorSubrectSize.Height = in.InOutputSubrectSize.Height = colour->height;
	// With Super Resolution the guides are still in render pixels, not display pixels.
	in.InDepthSubrectSize.Width = in.InMVecSubrectSize.Width = depth->width;
	in.InDepthSubrectSize.Height = in.InMVecSubrectSize.Height = depth->height;
	in.InMVecScaleX = in.InMVecScaleY = 1.0f;
	// NR's helper doesn't have jitter fields. The guides come from the jittered
	// render grid even if the colour has already gone through SR or TAA.
	NVSDK_NGX_Parameter_SetF(nr_params, NVSDK_NGX_Parameter_Jitter_Offset_X, jitter_x);
	NVSDK_NGX_Parameter_SetF(nr_params, NVSDK_NGX_Parameter_Jitter_Offset_Y, jitter_y);
	in.InEnabled = 1;
	in.InReset = reset;
	in.InIntensity = intensity;
	in.InLocalToneStrength = in.InLocalStructureStrength = 1.0f;
	in.InStyle = nr_style;
	in.InUseAutoMask = 1;
	in.InSkinStructureStrength = 0.5f;
	return result("NR evaluate", NGX_VULKAN_EVALUATE_DLSSNR_EXT(cmd, feature, nr_params, &in));
}
#endif

static void release(void *feature)
{
	NVSDK_NGX_VULKAN_ReleaseFeature(feature);
}

static void shutdown_ngx(void)
{
#ifdef FTE_DLSS_NR
	if (nr_params)
		NVSDK_NGX_VULKAN_DestroyParameters(nr_params);
	nr_params = NULL;
#endif
	if (params)
		NVSDK_NGX_VULKAN_DestroyParameters(params);
	if (device)
		NVSDK_NGX_VULKAN_Shutdown1(device);
	params = NULL;
	device = VK_NULL_HANDLE;
}

static const char *error(void)
{
	return status;
}

EXPORT const struct fte_ngx_api *FTE_NGX_GetAPI(unsigned int abi)
{
	static const struct fte_ngx_nr_choice_api api = {{
		{paths, extensions, init, size, create, draw, release, shutdown_ngx, error},
#ifdef FTE_DLSS_NR
		nr_extensions, nr_available, nr_create, nr_draw}, nr_choose
#else
	}
#endif
	};
#ifdef FTE_DLSS_NR
	if (abi == FTE_NGX_NR_ABI || abi == FTE_NGX_NR_CHOICE_ABI)
		return &api.nr.sr;
#endif
	return abi == FTE_NGX_ABI ? &api.nr.sr : NULL;
}
