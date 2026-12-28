// FTESurf Patch 2575: same unjittered camera and speed ramp as GL. Borrow TAA's
// uniform slots for this draw only; its colour history is an input, never an output.
#define R_TAA_MatMul VK_TAA_MatMul
#define R_TAA_MatInvert VK_TAA_MatInvert
#include "../client/r_speedblur.h"
#undef R_TAA_MatMul
#undef R_TAA_MatInvert

static shader_t *vkspeedblur_shader[2];
static struct vk_rendertarg vkspeedblur_rt;

static struct vk_rendertarg *VK_SpeedBlur_Pass(struct vk_rendertarg *source, struct vk_rendertarg *scene)
{
	struct vk_rendertarg *out = &vkspeedblur_rt;
	const unsigned int w = source->width, h = source->height;
	const qboolean ms = !!(scene->rpassflags & RP_MULTISAMPLE);
	float matrix[16], params[4], size[4] = {w, h, r_speedblur_debug.ival, 0};
	VkFormatProperties props;
	texid_t olddepth = vk.sourcedepth, oldcolour = vk.sourcecolour;
	shader_t *sh;
	if (!speedblur.captured || !scene->depth.image || !scene->depth.view ||
		w != scene->width || h != scene->height || source == out)
		return source;
	speedblur.captured = false;
	vkGetPhysicalDeviceFormatProperties(vk.gpu, vk.depthformat, &props);
	if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || !R_SpeedBlur_Params(h, matrix, params))
		return source;
	if (!vkspeedblur_shader[ms])
		vkspeedblur_shader[ms] = R_RegisterShader(ms ? "fte_speedblur_ms" : "fte_speedblur", SUF_NONE, va(
			"{\nprogram %s\naffine\n{\nmap $sourcecolour\nnodepthtest\n}\n{\nmap $sourcedepth\n}\n}\n",
			ms ? "ftesurf_speedblur_ms" : "ftesurf_speedblur"));
	sh = vkspeedblur_shader[ms];
	if (!sh || !sh->prog)
		return source;
	// As in FSR, use the scene's precision (or TAA's FP16). Changing precision
	// across the speed threshold would reallocate the downstream targets.
	out->rpassflags = source->rpassflags & RP_COLOURMASK;
	out->flat = true;
	out->name = "speed blur";
	VKBE_RT_Gen(out, NULL, w, h, false, (source->q_colour.flags & IF_NEAREST) ? RT_IMAGEFLAGS-IF_LINEAR+IF_NEAREST : RT_IMAGEFLAGS);
	if (!out->framebuffer || !out->colour.image || out->width != w || out->height != h)
		return source;
	VK_TAA_DepthLayout(scene, true);
	VKBE_RT_Begin(out);
	VKBE_TAAUniforms(matrix, matrix, params, size);
	vk.sourcecolour = &source->q_colour;
	vk.sourcedepth = &scene->q_depth;
	R2D_ImageColours(1, 1, 1, 1);
	R2D_ScalePic(0, 0, vid.width, vid.height, sh);
	VKBE_RT_End(out);	// flush before restoring the uniform and texture bindings
	VKBE_TAAUniforms(NULL, NULL, NULL, NULL);
	vk.sourcedepth = olddepth;
	vk.sourcecolour = oldcolour;
	VK_TAA_DepthLayout(scene, false);
	return out;
}
