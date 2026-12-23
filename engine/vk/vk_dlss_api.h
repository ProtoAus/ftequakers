/* Optional Vulkan Super Resolution module interface. No NVIDIA headers in the engine. */
#ifndef FTE_VK_DLSS_API_H
#define FTE_VK_DLSS_API_H

#include <stdint.h>
#include <vulkan/vulkan.h>

#define FTE_NGX_ABI 2u
#define FTE_NGX_EXT_LIMIT 32u
#define FTE_NGX_QUALITY 1
#define FTE_NGX_DLAA 2
#define FTE_NGX_BALANCED 3
#define FTE_NGX_PERFORMANCE 4
#define FTE_NGX_ULTRA 5

struct fte_ngx_image {
	VkImage image;
	VkImageView view;
	VkFormat format;
	VkImageAspectFlags aspect;
	uint32_t width, height;
};

struct fte_ngx_api {
	int (*paths)(const char *runtime_dir);
	int (*extensions)(VkInstance instance, VkPhysicalDevice gpu, uint32_t *count, VkExtensionProperties **out);
	int (*init)(VkInstance instance, VkPhysicalDevice gpu, VkDevice device, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);
	int (*size)(int mode, uint32_t ow, uint32_t oh, uint32_t *iw, uint32_t *ih);
	int (*create)(VkCommandBuffer cmd, int mode, uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh, int hdr, void **feature);
	int (*draw)(VkCommandBuffer cmd, void *feature, const struct fte_ngx_image *colour, const struct fte_ngx_image *depth,
		const struct fte_ngx_image *motion, const struct fte_ngx_image *output, float jx, float jy, int reset, float dt_ms);
	void (*release)(void *feature);
	void (*shutdown)(void);
	const char *(*error)(void);
};

typedef const struct fte_ngx_api *(*fte_ngx_get_api_t)(unsigned int abi);
#endif
