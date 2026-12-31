/* P2671: drive the companion and NVIDIA's inline helper up to the NGX call.
 * No GPU or vendor runtime. See README.md for the Linux build command. */
#define FTE_DLSS_NR
#include "ngx_sr.c"
#include <assert.h>
#include <string.h>

static float jitter_x, jitter_y, intensity;
static unsigned int color_w, out_w, depth_h, motion_w;
static unsigned int style = 99;
static int reset, evaluations, jitter_fields, network = 99;
static char fake_map;

void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter *p, const char *key, float value)
{
	assert(p == nr_params);
	if (!strcmp(key, NVSDK_NGX_Parameter_Jitter_Offset_X)) jitter_x = value, jitter_fields |= 1;
	if (!strcmp(key, NVSDK_NGX_Parameter_Jitter_Offset_Y)) jitter_y = value, jitter_fields |= 2;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Intensity)) intensity = value;
}

void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter *p, const char *key, unsigned int value)
{
	assert(p == nr_params);
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_ColorSubrectWidth)) color_w = value;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_OutputSubrectWidth)) out_w = value;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_DepthSubrectHeight)) depth_h = value;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_MVecSubrectWidth)) motion_w = value;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Style)) style = value;
}

void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter *p, const char *key, int value)
{
	assert(p == nr_params);
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Reset)) reset = value;
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Hint_Render_Preset)) network = value;
}

void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter *p, const char *key, void *value)
{
	assert(p == nr_params);
	if (!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Color) || !strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Output) ||
		!strcmp(key, NVSDK_NGX_Parameter_DLSSNR_Depth) || !strcmp(key, NVSDK_NGX_Parameter_DLSSNR_MVec))
		assert(value);
}

NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer cmd, const NVSDK_NGX_Handle *handle,
	const NVSDK_NGX_Parameter *p, PFN_NVSDK_NGX_ProgressCallback_C callback)
{
	(void)cmd; (void)handle; (void)callback;
	assert(p == nr_params && jitter_fields == 3);
	assert(color_w == 1920 && out_w == 1920 && motion_w == 960 && depth_h == 540);
	assert(intensity == 0.5f && reset == !evaluations);
	assert(jitter_x == (evaluations ? 0 : -0.25f) && jitter_y == (evaluations ? 0 : 0.375f));
	evaluations++;
	jitter_fields = 0;
	return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(VkDevice dev, VkCommandBuffer cmd, NVSDK_NGX_Feature feature,
	NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **handle)
{
	(void)dev; (void)cmd;
	assert(p == nr_params && feature == NVSDK_NGX_Feature_DLSSNR);
	*handle = (NVSDK_NGX_Handle *)&fake_map;
	return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature(VkCommandBuffer cmd, NVSDK_NGX_Feature feature,
	NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **handle)
{
	(void)cmd; (void)feature; (void)p; (void)handle;
	assert(!"the helper has a device");
	return NVSDK_NGX_Result_Fail;
}

int main(void)
{
	const struct fte_ngx_nr_choice_api *api = (const void *)FTE_NGX_GetAPI(FTE_NGX_NR_CHOICE_ABI);
	void *feature = NULL;
	struct fte_ngx_image frame = {.width = 1920, .height = 1080};
	struct fte_ngx_image guide = {.width = 960, .height = 540};
	nr_params = (NVSDK_NGX_Parameter *)&fake_map;
	device = (VkDevice)&fake_map;
	// Older engines get the same table by its older numbers, and NVIDIA's defaults.
	assert(api && FTE_NGX_GetAPI(FTE_NGX_NR_ABI) == &api->nr.sr && FTE_NGX_GetAPI(FTE_NGX_ABI) == &api->nr.sr && !FTE_NGX_GetAPI(3));
	assert(api->nr.create(NULL, 1920, 1080, &feature) && feature && network == 0);
	assert(nr_draw(NULL, NULL, &frame, &guide, &guide, &frame, 0.5f, 1, -0.25f, 0.375f));
	assert(nr_draw(NULL, NULL, &frame, &guide, &guide, &frame, 0.5f, 0, 0, 0));
	assert(evaluations == 2 && style == 0);
	api->choose(2, NVSDK_NGX_DLSSNR_Hint_Render_Preset_B);
	assert(nr_draw(NULL, NULL, &frame, &guide, &guide, &frame, 0.5f, 0, 0, 0) && style == 2 && network == 0);
	assert(api->nr.create(NULL, 1920, 1080, &feature) && network == 2);
	puts("NR parameter contract passed");
	return 0;
}
