/* Optional Vulkan Super Resolution module interface. No NVIDIA headers in the engine. */
#ifndef FTE_VK_DLSS_API_H
#define FTE_VK_DLSS_API_H

#include <stdint.h>
#include <vulkan/vulkan.h>

#define FTE_NGX_ABI 2u
#define FTE_NGX_NR_ABI 4u
#define FTE_NGX_NR_CHOICE_ABI 5u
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

// ABI 4 passes guide jitter in render pixels. Do not call the old ABI 3 draw with
// a different signature. Keep ABI 2 intact for existing SR-only companions and engines.
// sr.init initializes NGX once; its return value only reports SR availability.
struct fte_ngx_nr_api {
	struct fte_ngx_api sr;
	int (*extensions)(VkInstance instance, VkPhysicalDevice gpu, uint32_t *count, VkExtensionProperties **out);
	int (*available)(void);
	int (*create)(VkCommandBuffer cmd, uint32_t width, uint32_t height, void **feature);
	int (*draw)(VkCommandBuffer cmd, void *feature, const struct fte_ngx_image *colour, const struct fte_ngx_image *depth,
		const struct fte_ngx_image *motion, const struct fte_ngx_image *output, float intensity, int reset,
		float jitter_x, float jitter_y);
};

// ABI 5 is ABI 4 with this behind it. The style (0 to 2, what RTX Remix calls Model A to C) counts from
// the next draw, the network (NVIDIA's render preset: 0 theirs, 1 A, 2 B) from the next create.
struct fte_ngx_nr_choice_api {
	struct fte_ngx_nr_api nr;
	void (*choose)(unsigned int style, unsigned int network);
};

typedef const struct fte_ngx_api *(*fte_ngx_get_api_t)(unsigned int abi);
#endif
