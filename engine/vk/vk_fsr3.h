/* FTESurf: AMD FSR 3.1 and 4 for the Vulkan main view. vk_fsr.inc is the engine side, vk_fsr3.cpp AMD's. */
#ifndef FTE_VK_FSR3_H
#define FTE_VK_FSR3_H

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fte_fsr_image
{
	VkImage image;
	VkFormat format;
	uint32_t width, height;
	int storage;	// written by the pass
};

struct fte_fsr_device
{
	VkInstance instance;
	VkPhysicalDevice gpu;
	VkDevice device;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkGetDeviceProcAddr gdpa;
	VkPipelineCache cache;
	int half;		// shaderFloat16 and shaderInt16 are enabled on the device
	const char *dir;	// FSR 4: absolute folder with AMD's DLLs
};

struct fte_fsr_size
{
	uint32_t iw, ih, ow, oh;
	int hdr;		// the scene is a float image that may pass 1
	int srgb;		// its colours are display (gamma) values, not linear light
	int infinite;		// no far plane
};

struct fte_fsr_frame
{
	struct fte_fsr_image colour, depth, motion, output;	// the first three in SHADER_READ_ONLY layouts, output in GENERAL
	float jx, jy;		// how far this frame's image is moved right and down, in render pixels
	float dt_ms;
	float znear, zfar;
	float fovy;		// radians
	float sharpen;		// 0 none, 1 most
	int reset;
};

struct fte_fsr_api
{
	int (*init)(const struct fte_fsr_device *dev);
	void *(*create)(const struct fte_fsr_size *size);
	int (*draw)(VkCommandBuffer cmd, void *ctx, const struct fte_fsr_frame *frame);
	void (*release)(void *ctx);	// once no frame that used it is still running
	void (*shutdown)(void);
	const char *(*version)(void *ctx);	// what is really running: AMD's DLL picks FSR 3.1 where 4 cannot run
	const char *(*error)(void);
};

const struct fte_fsr_api *FSR3_GetAPI(void);
const struct fte_fsr_api *FSR4_GetAPI(void);	// NULL except on 64-bit Windows

#ifdef __cplusplus
}
#endif
#endif
