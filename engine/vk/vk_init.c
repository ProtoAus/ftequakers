#include "quakedef.h"
#ifdef VKQUAKE
#include "vkrenderer.h"
#include "gl_draw.h"
#include "shader.h"
#include "renderque.h"	//is anything still using this?

#include "vr.h"
#include "r_latewarp.h"	//FTESurf Patch 2657

extern qboolean vid_isfullscreen;

cvar_t vk_stagingbuffers						= CVARFD ("vk_stagingbuffers",			"", CVAR_RENDERERLATCH, "Configures which dynamic buffers are copied into gpu memory for rendering, instead of reading from shared memory. Empty for default settings.\nAccepted chars are u(niform), e(lements), v(ertex), 0(none).");
static cvar_t vk_submissionthread				= CVARD	("vk_submissionthread",			"", "Execute submits+presents on a thread dedicated to executing them. This may be a significant speedup on certain drivers.");
static cvar_t vk_debug							= CVARFD("vk_debug",					"0", CVAR_VIDEOLATCH, "Register a debug handler to display driver/layer messages. 2 enables the standard validation layers.");
static cvar_t vk_dualqueue						= CVARFD("vk_dualqueue",				"", CVAR_VIDEOLATCH, "Attempt to use a separate queue for presentation. Blank for default.");
static cvar_t vk_gpu_profile = CVARD("vk_gpu_profile", "0", "Log completed Vulkan GPU spans including the sorted render queue, and the slowest CPU acquire with its submission, presentation and image request timings (every N frames; 0 disables). GPU spans exclude acquire/present.");
static cvar_t vk_dlss = CVARFD("vk_dlss", "0", CVAR_ARCHIVE, "NVIDIA DLSS on Vulkan: 0 off, 1 on. The scene is drawn at r_renderscale (0.33 to 1) and DLSS makes it full size; at 1 it only smooths edges. vid_multisample is not used meanwhile. NVIDIA RTX only, with your own DLSS files in the dlss folder.");
static cvar_t vk_dlss_nr = CVARFD("vk_dlss_nr", "0", CVAR_ARCHIVE, "Experimental NVIDIA DLSS 5 Neural Rendering: 0 off, 1 Subtle, 2 Medium, 3 Full. Windows Vulkan, compatible RTX, NR companion and runtime. vid_multisample is not used meanwhile. Independent of vk_dlss.");
static cvar_t vk_dlss_nr_model = CVARFD("vk_dlss_nr_model", "0", CVAR_ARCHIVE, "Look of DLSS 5 Neural Rendering: 0 Model A, 1 Model B, 2 Model C, as in NVIDIA's RTX Remix. Which one suits depends on the map. Changes at once.");	//FTESurf Patch 3005
static cvar_t vk_dlss_nr_network = CVARFD("vk_dlss_nr_network", "0", CVAR_ARCHIVE, "NVIDIA's network for DLSS 5 Neural Rendering: 0 their default, 1 their first one, 2 the light one that RTX Remix uses. Changes at once, with a short stop.");
static cvar_t vk_dlss_nr_models = CVARFD("vk_dlss_nr_models", "", CVAR_NOSET|CVAR_NOSAVE, "How many Neural Rendering models can be chosen here: 3, or 1 with an older fte-ngx-sr.dll. Empty: it doesn't run.");
static cvar_t vk_dlss_nr_split = CVARFD("vk_dlss_nr_split", "0", CVAR_NOSAVE, "Compare in one picture: left of this point (0.5 is the middle) the scene without Neural Rendering, right of it with. 0: off.");	//FTESurf Patch 3004
static cvar_t vk_dlss_nr_change = CVARFD("vk_dlss_nr_change", "", CVAR_NOSET|CVAR_NOSAVE, "How much Neural Rendering changes the picture on average, in percent, measured every two seconds. Empty: not measured yet.");
static cvar_t vk_dlss_status = CVARFD("vk_dlss_status", "", CVAR_NOSET|CVAR_NOSAVE, "Vulkan DLSS SR availability or last world view status.");
static cvar_t vk_dlss_nr_status = CVARFD("vk_dlss_nr_status", "", CVAR_NOSET|CVAR_NOSAVE, "Vulkan DLSS NR availability or last world view status.");
static cvar_t vk_fsr_status = CVARFD("vk_fsr_status", "", CVAR_NOSET|CVAR_NOSAVE, "Vulkan FSR 3.1 and FSR 4 (r_upscale 3 and 4): what runs, or why it does not.");
static cvar_t vk_fsr4_status = CVARFD("vk_fsr4_status", "", CVAR_NOSET|CVAR_NOSAVE, "AMD FSR 4 (r_upscale 4): empty where it can never run (it needs 64-bit Windows and a Radeon), else Ready or what is missing.");
#include "r_latewarp2.h"	//FTESurf Patch 2700
static int vk_shotreqs;
static void VK_AcquireAdvance(volatile unsigned int *index);
#if (defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))) && !defined(FTE_SDL)
#define VKPACE	//FTESurf Patch 2853: the systems with sys_framepacing
static void VK_PaceFrame(struct vkframe *frame);
#endif
#if defined(LATEWARP2_PRESENTER) && defined(VK_API_VERSION_1_2)
#define VKLW2
//vk_latewarp2.inc
static qboolean VKLW2_Wanted(void);
static void VKLW2_Stop(void);
static qboolean VKLW2_Open(const VkSurfaceCapabilitiesKHR *surf, const VkPresentModeKHR *modes, uint32_t nummodes,
	const VkSurfaceFormatKHR *formats, uint32_t numformats, uint32_t w, uint32_t h);
static qboolean VKLW2_Start(void);
#else
#define VKLW2_Wanted() false
#endif
#include "vk_lowlatency.inc"
#include "vk_smoothmotion.inc"
static cvar_t vk_motion_preview = CVARD("vk_motion_preview", "0", "Preview camera-only motion vectors in the Vulkan main view. Native scale and no MSAA. 2 also logs history resets. Does not enable DLSS.");
static cvar_t vk_scene_10bit = CVARFD("vk_scene_10bit", "1", CVAR_ARCHIVE, "Vulkan only: 1 draws the 3D view in 10-bit colour, which is faster. 0 draws it in 16-bit: on maps with HDR light, bright edges glow a little more. The brightness settings, TAA, DLSS, FSR 3 and FSR 4 can need 16-bit and then get it.");	//FTESurf Patch 2946
/*FTESurf Patch 2169: the three Source paths GL always draws, on.  Off, a Source map with HDR lighting stayed at exposure 1
  where GL meters it (surf_dragonfall's floor 38 against GL's 51; 51 with this on; MSAA, bloom and r_dither each off still
  meter), and the eye in Source water saw clear water where GL draws the volume's fog and $underwateroverlay (surf_tensor2:
  a frame difference of 12.15 against GL, 0.40 with both on, no validation message).*/
static cvar_t vk_sourceoverlay = CVARD("vk_sourceoverlay", "1", "Vulkan only: draw the underwater overlay in Source water. 0 off, 1 on.");
static cvar_t vk_sourcewaterfog = CVARD("vk_sourcewaterfog", "1", "Vulkan only: Source water fog underwater. 0 uses normal air fog.");
static cvar_t vk_source_autoexposure = CVARD("vk_source_autoexposure", "1", "Vulkan only: Source HDR auto-exposure when auto-exposure is on. 0 keeps fixed exposure.");
static cvar_t vk_acquire_refill = CVARD("vk_acquire_refill", "0", "NVIDIA Wayland immediate: experimental extra image poll after a missed prefetch. 0 off, 1 after a slow wait, 2 always try. The restart fix stays on.");
static cvar_t vk_busywait						= CVARD ("vk_busywait",					"", "Force busy waiting until the GPU finishes doing its thing.");
static cvar_t vk_waitfence						= CVARD ("vk_waitfence",				"", "Waits on fences, instead of semaphores. This is more likely to result in gpu stalls while the cpu waits.");
static cvar_t vk_memblocks						= CVARD ("vk_memblocks",				"1", "Lets models and textures share blocks of graphics memory, so that loading one does not stall the game. 1 on, 0 off.");	//FTESurf Patch 2742
static cvar_t vk_gpu							= CVARFD("vk_gpu", "", CVAR_ARCHIVE|CVAR_NOTFROMSERVER, "Which graphics card Vulkan draws with, by its name in vk_gpu_list. Empty: the fastest kind. Needs a vid_restart.");	//FTESurf Patch 2932
static cvar_t vk_gpu_list						= CVARFD("vk_gpu_list", "", CVAR_NOSET|CVAR_NOSAVE, "The graphics cards Vulkan can draw with here, with | between them.");
static cvar_t vk_gpu_active						= CVARFD("vk_gpu_active", "", CVAR_NOSET|CVAR_NOSAVE, "The graphics card Vulkan draws with now.");
static cvar_t vk_memory_saver					= CVARD ("vk_memory_saver",			"1", "When the graphics card is nearly full, a map's big textures load at a half or a quarter of their size. 0: at full size, from the computer's memory once the card has none left.");	//FTESurf Patch 2927
static cvar_t vk_memory_status					= CVARFD("vk_memory_status", "", CVAR_NOSET|CVAR_NOSAVE, "What this map did without because the graphics card is full: \"small\" some textures are smaller, \"slow\" something is in the computer's memory. Empty: nothing.");
static cvar_t vk_usememorypools					= CVARFD("vk_usememorypools",			"",	CVAR_VIDEOLATCH, "Allocates memory pools for sub allocations. Vulkan has a limit to the number of memory allocations allowed so this should always be enabled, however at this time FTE is unable to reclaim pool memory, and would require periodic vid_restarts to flush them.");
static cvar_t vk_khr_get_memory_requirements2	= CVARFD("vk_khr_get_memory_requirements2", "", CVAR_VIDEOLATCH, "Enable extended memory info querires");
static cvar_t vk_upload_groups = CVARFD("vk_upload_groups", "1", CVAR_NOTFROMSERVER, "Hand new textures and models to the graphics card in groups. 0: one at a time, for testing.");	//FTESurf Patch 3013
//FTESurf Patch 3012: vk_hdr.inc
static cvar_t vk_hdr = CVARFD("vk_hdr", "0", CVAR_ARCHIVE, "Vulkan only: HDR for a monitor that has it switched on. Lamps, the sky and the sun may be brighter than white. 0 off, 1 on.");
static cvar_t vk_hdr_white = CVARFD("vk_hdr_white", "203", CVAR_ARCHIVE, "With vk_hdr: how bright white is, in nits.");
static cvar_t vk_hdr_peak = CVARFD("vk_hdr_peak", "1000", CVAR_ARCHIVE, "With vk_hdr: the brightest your monitor can show, in nits.");
static cvar_t vk_hdr_status = CVARFD("vk_hdr_status", "", CVAR_NOSET|CVAR_NOSAVE, "Read-only: whether HDR is on, or why it is not.");
static cvar_t vk_amd_buffer_marker				= CVARFD("vk_amd_buffer_marker",		"", CVAR_VIDEOLATCH, "The card notes which pass it is on, so that a report of a card that stopped can say so.");	//FTESurf Patch 3017
static cvar_t vk_ext_device_fault				= CVARFD("vk_ext_device_fault",			"", CVAR_VIDEOLATCH, "Ask the driver for details when the card stops.");
static cvar_t vk_ext_memory_budget				= CVARFD("vk_ext_memory_budget",		"", CVAR_VIDEOLATCH, "Ask the driver how much graphics memory is left, other programs counted (vk_memory_saver).");	//FTESurf Patch 2927
static cvar_t vk_khr_dedicated_allocation		= CVARFD("vk_khr_dedicated_allocation",	"", CVAR_VIDEOLATCH, "Flag vulkan memory allocations as dedicated, where applicable.");
static cvar_t vk_khr_push_descriptor			= CVARFD("vk_khr_push_descriptor",		"", CVAR_VIDEOLATCH, "Enables better descriptor streaming.");
static cvar_t vk_amd_rasterization_order		= CVARFD("vk_amd_rasterization_order",	"",	CVAR_VIDEOLATCH, "Enables the use of relaxed rasterization ordering, for a small speedup at the minor risk of a little zfighting.");
static cvar_t vk_ext_calibrated_timestamps	= CVARFD("vk_ext_calibrated_timestamps",	"",	CVAR_VIDEOLATCH, "Vulkan only: lets the pipeline HUD show when each frame's GPU work finished.");
#ifdef VK_KHR_fragment_shading_rate
static cvar_t vK_khr_fragment_shading_rate		= CVARFD("vK_khr_fragment_shading_rate","",	CVAR_VIDEOLATCH, "Enables the use of variable shading rates.");
#endif
#ifdef VK_EXT_astc_decode_mode
static cvar_t vk_ext_astc_decode_mode			= CVARFD("vk_ext_astc_decode_mode",		"",	CVAR_VIDEOLATCH, "Enables reducing texture cache sizes for LDR ASTC-compressed textures.");
#endif
#ifdef VK_KHR_ray_query
static cvar_t vk_khr_ray_query					= CVARFD("vk_khr_ray_query",			"",	CVAR_VIDEOLATCH, "Required for Vulkan hardware material rays and raytraced shadows. Empty uses the device capability; 0 disables both on restart.");
#endif
extern cvar_t vid_srgb, vid_vsync, vid_triplebuffer, r_stereo_method, vid_multisample, vid_bpp;

texid_t r_blackcubeimage, r_whitecubeimage;


// P2672: a momentary visual A/B, not a settings change. A second binding
// can hold the comparison after the first releases. A plain '-' clears both.
static int vk_dlss_comparekeys[2];
static void VK_DLSS_Compare_f(void)
{
	int key;
	// Menu bindings run at RESTRICT_INSECURE. This command only selects a
	// pre-rendered image, never modifies a setting or loads code. Reject the server.
	if (Cmd_FromGamecode())
		return;
	key = Cmd_Argc() > 1 ? atoi(Cmd_Argv(1)) : -1;
	if (Cmd_Argv(0)[0] == '-')
	{
		if (key == -1 || vk_dlss_comparekeys[0] == key) vk_dlss_comparekeys[0] = 0;
		if (key == -1 || vk_dlss_comparekeys[1] == key) vk_dlss_comparekeys[1] = 0;
	}
	else if (key && key != vk_dlss_comparekeys[0] && key != vk_dlss_comparekeys[1])
	{
		if (!vk_dlss_comparekeys[0]) vk_dlss_comparekeys[0] = key;
		else if (!vk_dlss_comparekeys[1]) vk_dlss_comparekeys[1] = key;
	}
}

void VK_RegisterVulkanCvars(void)
{
#define VKRENDEREROPTIONS	"Vulkan-Specific Renderer Options"
	Cvar_Register (&vk_stagingbuffers,			VKRENDEREROPTIONS);
	Cvar_Register (&vk_submissionthread,		VKRENDEREROPTIONS);
	Cvar_Register (&vk_debug,					VKRENDEREROPTIONS);
	Cvar_Register (&vk_dualqueue,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_gpu_profile, VKRENDEREROPTIONS);
	Cvar_Register (&vk_upload_groups, VKRENDEREROPTIONS);	//FTESurf Patch 3013
	{
		extern cvar_t vk_source_world_warm, vk_source_world_warm_threads, vk_source_world_warm_late, vk_late_pipelines, vk_object_motion, vk_opaquelist, vk_opaque_sort, vk_draw_reuse, vk_sky_mask, vk_refract_swap, vk_refract_rects;
		Cvar_Register(&vk_opaquelist, VKRENDEREROPTIONS);
		Cvar_Register(&vk_opaque_sort, VKRENDEREROPTIONS);	//FTESurf Patch 2951
		Cvar_Register(&vk_draw_reuse, VKRENDEREROPTIONS);
		Cvar_Register(&vk_sky_mask, VKRENDEREROPTIONS);	//FTESurf Patch 3022
		Cvar_Register(&vk_refract_swap, VKRENDEREROPTIONS);	//FTESurf Patch 2460
		Cvar_Register(&vk_refract_rects, VKRENDEREROPTIONS);	//FTESurf Patch 2765
		Cvar_Register(&vk_scene_10bit, VKRENDEREROPTIONS);	//FTESurf Patch 2946
		Cvar_Register(&vk_source_world_warm, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_world_warm_threads, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_world_warm_late, VKRENDEREROPTIONS);	//FTESurf Patch 2479
		{
			extern cvar_t vk_source_world_warm_wait, vk_source_world_warm_latethreads;	//FTESurf Patch 2945
			Cvar_Register(&vk_source_world_warm_wait, VKRENDEREROPTIONS);
			Cvar_Register(&vk_source_world_warm_latethreads, VKRENDEREROPTIONS);
		}
		Cvar_Register(&vk_late_pipelines, VKRENDEREROPTIONS);	//FTESurf Patch 2815
		Cvar_Register(&vk_object_motion, VKRENDEREROPTIONS);	//FTESurf Patch 3014
		{
			extern cvar_t vk_gpu_skinning, vk_source_sun_kept, vk_source_sun_reuse;
			Cvar_Register(&vk_source_sun_kept, VKRENDEREROPTIONS);	//FTESurf Patch 2502
			Cvar_Register(&vk_source_sun_reuse, VKRENDEREROPTIONS);	//FTESurf Patch 2940
			extern void VKBE_SkinStats_f(void);
			Cvar_Register(&vk_gpu_skinning, VKRENDEREROPTIONS);	//FTESurf Patch 2487
			Cmd_AddCommandD("vk_skinstats", VKBE_SkinStats_f, "Vulkan skeletal draws posed on the GPU and on the CPU since the last call.");
		}
	}
	Cvar_Register (&vk_motion_preview, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_nr, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_status, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_nr_status, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_nr_model, VKRENDEREROPTIONS);	//FTESurf Patch 3005
	Cvar_Register (&vk_dlss_nr_network, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_nr_models, VKRENDEREROPTIONS);
	Cvar_Register (&vk_dlss_nr_split, VKRENDEREROPTIONS);	//FTESurf Patch 3004
	Cvar_Register (&vk_dlss_nr_change, VKRENDEREROPTIONS);
	Cvar_Register (&vk_fsr_status, VKRENDEREROPTIONS);	//FTESurf Patch 2697
	Cvar_Register (&vk_fsr4_status, VKRENDEREROPTIONS);	//FTESurf Patch 2697
	Cmd_AddCommandD("+dlss_compare", VK_DLSS_Compare_f, "Hold to view the scene without Neural Rendering. SR stays on; NR keeps running for instant comparison, not benchmarking.");
	Cmd_AddCommandD("-dlss_compare", VK_DLSS_Compare_f, "Release to see Neural Rendering again.");
	Cvar_Register (&vk_reflex, VKRENDEREROPTIONS);	//FTESurf Patch 2656
	Cvar_Register (&vk_reflex_pace, VKRENDEREROPTIONS);	//FTESurf Patch 3027
	Cvar_Register (&vk_latewarp_wait, VKRENDEREROPTIONS);	//FTESurf Patch 2696
	Cvar_Register (&vk_latewarp_split, VKRENDEREROPTIONS);	//FTESurf Patch 2700
#ifdef VK_SMOOTHMOTION
	Cvar_Register (&vk_smooth_motion, VKRENDEREROPTIONS);	//FTESurf Patch 2693
	Cvar_Register (&vk_smooth_motion_status, VKRENDEREROPTIONS);
#endif
	Cvar_Register (&vk_amd_anti_lag, VKRENDEREROPTIONS);	//FTESurf Patch 3016
#ifdef VKLAT_REFLEX
	Cvar_Register (&vk_nv_low_latency2, VKRENDEREROPTIONS);
#endif
#ifdef VK_API_VERSION_1_2
	Cmd_AddCommandD("vk_reflex_stats", VK_LowLatency_Stats_f, "How long Vulkan frames waited to start since the last call, and with vk_reflex the driver's own input lag figures.");
#endif
	Cvar_Register (&vk_draw_census, VKRENDEREROPTIONS);
#ifdef RTLIGHTS
#ifdef GLQUAKE
	Cvar_Register (&vk_rt_lamps, VKRENDEREROPTIONS);
#endif
	Cvar_Register (&vk_source_light_groups, VKRENDEREROPTIONS);
	Cvar_Register (&vk_source_light_group_stats, VKRENDEREROPTIONS);
	{
		extern cvar_t vk_source_light_receiver_reuse, vk_source_light_batch_cache, vk_source_light_receiver_limit;
		Cvar_Register(&vk_source_light_receiver_reuse, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_light_receiver_limit, VKRENDEREROPTIONS);
		extern cvar_t vk_source_light_batch_walk;
		Cvar_Register(&vk_source_light_batch_cache, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_light_batch_walk, VKRENDEREROPTIONS);
	}
#endif
#ifdef RTLIGHTS
	Cvar_Register (&vk_source_sun_debug, VKRENDEREROPTIONS);
	{
		extern cvar_t vk_source_prop_shadows, vk_source_sun_flipcull, vk_source_sun_skipempty, vk_source_live_sun, vk_source_sun_world_chunks, vk_source_sun_batch;
		extern cvar_t vk_source_sun_volume, vk_source_sun_animated, vk_source_sun_doorways;
		Cvar_Register(&vk_source_sun_volume, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_sun_batch, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_prop_shadows, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_live_sun, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_sun_doorways, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_sun_world_chunks, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_sun_flipcull, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_sun_skipempty, VKRENDEREROPTIONS);	//FTESurf Patch 2949
		Cvar_Register(&vk_source_sun_animated, VKRENDEREROPTIONS);
	}
#endif
	Cmd_AddCommand("vk_draw_census_dump", VKBE_DrawCensus_f);
	Cvar_Register (&vk_compact_ubo, VKRENDEREROPTIONS);
	Cvar_Register (&vk_prop_cache, VKRENDEREROPTIONS);
	{
		extern cvar_t vk_rigid_props, vk_source_rt_basis;
		Cvar_Register(&vk_rigid_props, VKRENDEREROPTIONS);
		Cvar_Register(&vk_source_rt_basis, VKRENDEREROPTIONS);
	}
	Cvar_Register (&vk_world_index_cache, VKRENDEREROPTIONS);
	Cvar_Register (&vk_partial_push, VKRENDEREROPTIONS);
	Cmd_AddCommand("vk_partial_push_stats", VKBE_PushStats_f);
	Cmd_AddCommand("vk_world_index_stats", VKBE_WorldIndexStats_f);
	Cmd_AddCommand("vk_prop_cache_stats", VKBE_PropCacheStats_f);
	Cvar_Register (&vk_sourceoverlay, VKRENDEREROPTIONS);
	Cvar_Register (&vk_sourcewaterfog, VKRENDEREROPTIONS);
	Cvar_Register (&vk_source_autoexposure, VKRENDEREROPTIONS);
	Cvar_Register (&vk_acquire_refill, VKRENDEREROPTIONS);
	Cvar_Register (&vk_busywait,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_waitfence,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_usememorypools,			VKRENDEREROPTIONS);
	Cvar_Register (&vk_memblocks,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_gpu,						VKRENDEREROPTIONS);	//FTESurf Patch 2932
	Cvar_Register (&vk_gpu_list,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_gpu_active,				VKRENDEREROPTIONS);
	Cvar_Register (&vk_memory_saver,			VKRENDEREROPTIONS);	//FTESurf Patch 2927
	Cvar_Register (&vk_memory_status,			VKRENDEREROPTIONS);

	Cvar_Register (&vk_khr_get_memory_requirements2,VKRENDEREROPTIONS);
	Cvar_Register (&vk_hdr,							VKRENDEREROPTIONS);	//FTESurf Patch 3012
	Cvar_Register (&vk_hdr_white,					VKRENDEREROPTIONS);
	Cvar_Register (&vk_hdr_peak,					VKRENDEREROPTIONS);
	Cvar_Register (&vk_hdr_status,					VKRENDEREROPTIONS);
	Cvar_Register (&vk_amd_buffer_marker,			VKRENDEREROPTIONS);	//FTESurf Patch 3017
	Cvar_Register (&vk_ext_device_fault,			VKRENDEREROPTIONS);
	Cvar_Register (&vk_ext_memory_budget,			VKRENDEREROPTIONS);
	Cvar_Register (&vk_khr_dedicated_allocation,	VKRENDEREROPTIONS);
	Cvar_Register (&vk_khr_push_descriptor,			VKRENDEREROPTIONS);
	Cvar_Register (&vk_amd_rasterization_order,		VKRENDEREROPTIONS);
	Cvar_Register (&vk_ext_calibrated_timestamps,	VKRENDEREROPTIONS);	//FTESurf Patch 2204
#ifdef VK_KHR_fragment_shading_rate
	Cvar_Register (&vK_khr_fragment_shading_rate,	VKRENDEREROPTIONS);
#endif
#ifdef VK_EXT_astc_decode_mode
	Cvar_Register (&vk_ext_astc_decode_mode,	VKRENDEREROPTIONS);
#endif
#ifdef VK_KHR_ray_query
	Cvar_Register (&vk_khr_ray_query,			VKRENDEREROPTIONS);
#endif
}
void R2D_Console_Resize(void);
static void VK_DestroySampler(VkSampler s);

extern qboolean		scr_con_forcedraw;

#ifndef MULTITHREAD
#define Sys_LockConditional(c)
#define Sys_UnlockConditional(c)
#endif

static const char *vklayerlist[] =
{
#if 1
	"VK_LAYER_KHRONOS_validation"
#elif 1
	"VK_LAYER_LUNARG_standard_validation"
#else
		//older versions of the sdk were crashing out on me,
//	"VK_LAYER_LUNARG_api_dump",
"VK_LAYER_LUNARG_device_limits",
//"VK_LAYER_LUNARG_draw_state",
"VK_LAYER_LUNARG_image",
//"VK_LAYER_LUNARG_mem_tracker",
"VK_LAYER_LUNARG_object_tracker",
"VK_LAYER_LUNARG_param_checker",
"VK_LAYER_LUNARG_screenshot",
"VK_LAYER_LUNARG_swapchain",
"VK_LAYER_GOOGLE_threading",
"VK_LAYER_GOOGLE_unique_objects",
//"VK_LAYER_LUNARG_vktrace",
#endif
};
#define vklayercount (vk_debug.ival>1?countof(vklayerlist):0)


//code to initialise+destroy vulkan contexts.
//this entire file is meant to be platform-agnostic.
//the vid code still needs to set up vkGetInstanceProcAddr, and do all the window+input stuff.

#ifdef VK_NO_PROTOTYPES
	#define VKFunc(n) PFN_vk##n vk##n;
	#ifdef VK_EXT_debug_utils
		static VKFunc(CreateDebugUtilsMessengerEXT)
		static VKFunc(DestroyDebugUtilsMessengerEXT)
	#endif
	#ifdef VK_EXT_debug_report
		static VKFunc(CreateDebugReportCallbackEXT)
		static VKFunc(DestroyDebugReportCallbackEXT)
	#endif
	VKFuncs
	#undef VKFunc
#endif

void VK_Submit_Work(VkCommandBuffer cmdbuf, VkSemaphore semwait, VkPipelineStageFlags semwaitstagemask, VkSemaphore semsignal, VkFence fencesignal, struct vkframe *presentframe, struct vk_fencework *fencedwork);
#ifdef MULTITHREAD
static int VK_Submit_Thread(void *arg);
#endif
static void VK_Submit_DoWork(void);
static void VK_PipelineHud_Forget(void);	//FTESurf Patch 2204

static void VK_DestroyRenderPasses(void);
VkRenderPass VK_GetRenderPass(int pass);
static void VK_Shutdown_PostProc(void);
static void VKAE_ReleaseBuffer(void);
static void VKAE_Reset(void);
static VkSampleCountFlags vk_float_scene_samples, vk_rgb10_scene_samples;
#include "vk_hdr.inc"	//FTESurf Patch 3012

/*FTESurf Patch 2946: the scene in 10 bits a colour instead of 16-bit floats, half the memory to read, write and resolve at
  four samples a pixel. It holds nothing brighter than full white, so a map without HDR light, bloom or a brightness control
  that darkens looks the same. HDR light does not quite: a sample is cut at white before the four are averaged, so the edges
  of a bright sky are darker, and the auto-exposure, which counts bright pixels, settles elsewhere (bhop_canals: the picture
  up to a tenth brighter). Patch 2959: Lex takes that for the speed, and Settings has a switch.
  Chosen once a map or when it is switched: another format builds the world's pipelines again.*/
static qboolean VK_SceneTenBit(void)
{
	extern cvar_t r_hdr_framebuffer, r_postprocess, r_taa, r_upscale;
	static quint64_t serial;
	static int tested = -1;
	static qboolean tenbit;
	const float gamma = max(v_gamma.value, 0.01f), power = v_gammainverted.ival ? gamma : 1/gamma;
	const float boost = max(v_contrastboost.value, 0.01f);
	if (vkhdr.on || !(vk_rgb10_scene_samples & vk.multisamplebits) || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED ||
		r_hdr_framebuffer.ival || (vid.flags & (VID_SRGBAWARE|VID_FP16)) ||	//asked for, or linear light, which needs finer steps in the dark
		r_taa.ival || vk_dlss.ival || vk_dlss_nr.ival || r_upscale.ival >= 3)	//what keeps a history has floats
		return false;
	if (serial == r_map_serial && tested == vk_scene_10bit.ival)
		return tenbit;
	serial = r_map_serial;
	tested = vk_scene_10bit.ival;
	tenbit = tested > 0 && (!r_postprocess.ival || !R_CanBloom() || R_SourceBloom());	//the old bloom wants what is above white
	if (tenbit && V_UseSceneGamma())	//darker again: the light above white would show. Much brighter: the steps would
		tenbit = v_contrast.value >= 1 && v_brightness.value >= 0 &&
			v_contrast.value * power * pow(boost / 255, power - 1) * boost <= 6;
	return tenbit;
}
unsigned int VK_SourceSceneFormat(qboolean scene_gamma)
{
	if (!scene_gamma && !vkhdr.on)
		return 0;
	if (VK_SceneTenBit())
		return RP_RGB10;
	return (sh_config.texfmt[PTI_RGBA16F] && (vk_float_scene_samples & vk.multisamplebits)) ? RP_FP16 : 0;
}
static qboolean vk_nvidia_wayland, vk_short_acquire_wait;
		
struct vulkaninfo_s vk;
static struct vk_rendertarg postproc[4];
static unsigned int postproc_buf;
static struct vk_rendertarg vkfsr_rt[2];	//FTESurf Patch 2371: VK_FSR_Pass's EASU and RCAS targets
static shader_t *vkfsr_easu, *vkfsr_rcas;
static qboolean vk_dlss_onesample;	//FTESurf Patch 2710: the images were made without vid_multisample, for DLSS
static qboolean VK_DLSS_OneSample(void);
static float vk_fsr_lodbias;	//FTESurf Patch 2697: on top of d_lodbias while FSR 3.1 or 4 draws the view
static char vk_sourceoverlay_name[MAX_QPATH];
static shader_t *vk_sourceoverlay_shader;
static struct vk_rendertarg_cube vk_rt_cubemap;

qboolean VK_SCR_GrabBackBuffer(void);

#if defined(__linux__) && defined(__GLIBC__)
#include <execinfo.h>
#define DOBACKTRACE()					\
do {							\
	void *bt[16];					\
	int i, fr = backtrace(bt, countof(bt));		\
	char **strings = backtrace_symbols(bt, fr);	\
	for (i = 0; i < fr; i++)			\
		if (strings)				\
			Con_Printf("\t%s\n", strings[i]);	\
		else					\
			Con_Printf("\t%p\n", bt[i]);	\
	free(strings);					\
} while(0)
#else
#define DOBACKTRACE()
#endif

char *VK_VKErrorToString(VkResult err)
{
	switch(err)
	{
	//positive codes
	case VK_SUCCESS:						return "VK_SUCCESS";
	case VK_NOT_READY:						return "VK_NOT_READY";
	case VK_TIMEOUT:						return "VK_TIMEOUT";
	case VK_EVENT_SET:						return "VK_EVENT_SET";
	case VK_EVENT_RESET:					return "VK_EVENT_RESET";
	case VK_INCOMPLETE:						return "VK_INCOMPLETE";

	//core errors
	case VK_ERROR_OUT_OF_HOST_MEMORY:		return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:		return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED:	return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST:				return "VK_ERROR_DEVICE_LOST";	//by far the most common.
	case VK_ERROR_MEMORY_MAP_FAILED:		return "VK_ERROR_MEMORY_MAP_FAILED";
	case VK_ERROR_LAYER_NOT_PRESENT:		return "VK_ERROR_LAYER_NOT_PRESENT";
	case VK_ERROR_EXTENSION_NOT_PRESENT:	return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT:		return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER:		return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_TOO_MANY_OBJECTS:			return "VK_ERROR_TOO_MANY_OBJECTS";
	case VK_ERROR_FORMAT_NOT_SUPPORTED:		return "VK_ERROR_FORMAT_NOT_SUPPORTED";
	case VK_ERROR_FRAGMENTED_POOL:			return "VK_ERROR_FRAGMENTED_POOL";

	case VK_ERROR_SURFACE_LOST_KHR:			return "VK_ERROR_SURFACE_LOST_KHR";
	case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
	case VK_SUBOPTIMAL_KHR:					return "VK_SUBOPTIMAL_KHR";
	case VK_ERROR_OUT_OF_DATE_KHR:			return "VK_ERROR_OUT_OF_DATE_KHR";
	case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR:	return "VK_ERROR_INCOMPATIBLE_DISPLAY_KHR";

	case VK_ERROR_VALIDATION_FAILED_EXT:	return "VK_ERROR_VALIDATION_FAILED_EXT";
	case VK_ERROR_INVALID_SHADER_NV:		return "VK_ERROR_INVALID_SHADER_NV";
	case VK_ERROR_OUT_OF_POOL_MEMORY_KHR:	return "VK_ERROR_OUT_OF_POOL_MEMORY_KHR";
	case VK_ERROR_INVALID_EXTERNAL_HANDLE_KHR:	return "VK_ERROR_INVALID_EXTERNAL_HANDLE_KHR";

#ifdef VK_EXT_image_drm_format_modifier
    case VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT:		return "VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT";
#endif
#ifdef VK_EXT_descriptor_indexing
    case VK_ERROR_FRAGMENTATION_EXT:			return "VK_ERROR_FRAGMENTATION_EXT";
#endif
#ifdef VK_EXT_global_priority
    case VK_ERROR_NOT_PERMITTED_EXT:			return "VK_ERROR_NOT_PERMITTED_EXT";
#endif
#ifdef VK_EXT_buffer_device_address
    case VK_ERROR_INVALID_DEVICE_ADDRESS_EXT:	return "VK_ERROR_INVALID_DEVICE_ADDRESS_EXT";
#endif

	//irrelevant parts of the enum
//	case VK_RESULT_RANGE_SIZE:
	case VK_RESULT_MAX_ENUM:
	default:
		break;
	}
	return va("%d", (int)err);
}
#ifdef VK_EXT_debug_utils
static void DebugSetName(VkObjectType objtype, uint64_t handle, const char *name)
{
	if (vkSetDebugUtilsObjectNameEXT)
	{
		VkDebugUtilsObjectNameInfoEXT info =
		{
			VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
			NULL,
			objtype,
			handle,
			name
		};
		vkSetDebugUtilsObjectNameEXT(vk.device, &info);
	}
}
static VkDebugUtilsMessengerEXT vk_debugucallback;
char *DebugAnnotObjectToString(VkObjectType t)
{
	switch(t)
	{
	case VK_OBJECT_TYPE_UNKNOWN:						return "VK_OBJECT_TYPE_UNKNOWN";
    case VK_OBJECT_TYPE_INSTANCE:						return "VK_OBJECT_TYPE_INSTANCE";
	case VK_OBJECT_TYPE_PHYSICAL_DEVICE:				return "VK_OBJECT_TYPE_PHYSICAL_DEVICE";
	case VK_OBJECT_TYPE_DEVICE:							return "VK_OBJECT_TYPE_DEVICE";
	case VK_OBJECT_TYPE_QUEUE:							return "VK_OBJECT_TYPE_QUEUE";
	case VK_OBJECT_TYPE_SEMAPHORE:						return "VK_OBJECT_TYPE_SEMAPHORE";
	case VK_OBJECT_TYPE_COMMAND_BUFFER:					return "VK_OBJECT_TYPE_COMMAND_BUFFER";
	case VK_OBJECT_TYPE_FENCE:							return "VK_OBJECT_TYPE_FENCE";
	case VK_OBJECT_TYPE_DEVICE_MEMORY:					return "VK_OBJECT_TYPE_DEVICE_MEMORY";
	case VK_OBJECT_TYPE_BUFFER:							return "VK_OBJECT_TYPE_BUFFER";
	case VK_OBJECT_TYPE_IMAGE:							return "VK_OBJECT_TYPE_IMAGE";
	case VK_OBJECT_TYPE_EVENT:							return "VK_OBJECT_TYPE_EVENT";
	case VK_OBJECT_TYPE_QUERY_POOL:						return "VK_OBJECT_TYPE_QUERY_POOL";
	case VK_OBJECT_TYPE_BUFFER_VIEW:					return "VK_OBJECT_TYPE_BUFFER_VIEW";
	case VK_OBJECT_TYPE_IMAGE_VIEW:						return "VK_OBJECT_TYPE_IMAGE_VIEW";
	case VK_OBJECT_TYPE_SHADER_MODULE:					return "VK_OBJECT_TYPE_SHADER_MODULE";
	case VK_OBJECT_TYPE_PIPELINE_CACHE:					return "VK_OBJECT_TYPE_PIPELINE_CACHE";
	case VK_OBJECT_TYPE_PIPELINE_LAYOUT:				return "VK_OBJECT_TYPE_PIPELINE_LAYOUT";
	case VK_OBJECT_TYPE_RENDER_PASS:					return "VK_OBJECT_TYPE_RENDER_PASS";
	case VK_OBJECT_TYPE_PIPELINE:						return "VK_OBJECT_TYPE_PIPELINE";
	case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT:			return "VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT";
	case VK_OBJECT_TYPE_SAMPLER:						return "VK_OBJECT_TYPE_SAMPLER";
	case VK_OBJECT_TYPE_DESCRIPTOR_POOL:				return "VK_OBJECT_TYPE_DESCRIPTOR_POOL";
	case VK_OBJECT_TYPE_DESCRIPTOR_SET:					return "VK_OBJECT_TYPE_DESCRIPTOR_SET";
	case VK_OBJECT_TYPE_FRAMEBUFFER:					return "VK_OBJECT_TYPE_FRAMEBUFFER";
	case VK_OBJECT_TYPE_COMMAND_POOL:					return "VK_OBJECT_TYPE_COMMAND_POOL";
	case VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION:		return "VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION";
	case VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE:		return "VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE";
	case VK_OBJECT_TYPE_SURFACE_KHR:					return "VK_OBJECT_TYPE_SURFACE_KHR";
	case VK_OBJECT_TYPE_SWAPCHAIN_KHR:					return "VK_OBJECT_TYPE_SWAPCHAIN_KHR";
	case VK_OBJECT_TYPE_DISPLAY_KHR:					return "VK_OBJECT_TYPE_DISPLAY_KHR";
	case VK_OBJECT_TYPE_DISPLAY_MODE_KHR:				return "VK_OBJECT_TYPE_DISPLAY_MODE_KHR";
	case VK_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT:		return "VK_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT";
#ifdef VK_NVX_device_generated_commands
	case VK_OBJECT_TYPE_OBJECT_TABLE_NVX:				return "VK_OBJECT_TYPE_OBJECT_TABLE_NVX";
	case VK_OBJECT_TYPE_INDIRECT_COMMANDS_LAYOUT_NVX:	return "VK_OBJECT_TYPE_INDIRECT_COMMANDS_LAYOUT_NVX";
#endif
	case VK_OBJECT_TYPE_DEBUG_UTILS_MESSENGER_EXT:		return "VK_OBJECT_TYPE_DEBUG_UTILS_MESSENGER_EXT";
	case VK_OBJECT_TYPE_VALIDATION_CACHE_EXT:			return "VK_OBJECT_TYPE_VALIDATION_CACHE_EXT";
#ifdef VK_NV_ray_tracing
	case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_NV:		return "VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_NV";
#endif
#ifdef VK_KHR_acceleration_structure
	case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR:		return "VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR";
#endif
//	case VK_OBJECT_TYPE_RANGE_SIZE:
    case VK_OBJECT_TYPE_MAX_ENUM:
		break;
	default:
		break;
	}
	return "UNKNOWNTYPE";
}
static VKAPI_ATTR VkBool32 VKAPI_CALL mydebugutilsmessagecallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity, VkDebugUtilsMessageTypeFlagsEXT messageType, const VkDebugUtilsMessengerCallbackDataEXT*pCallbackData, void* pUserData)
{
	char prefix[64];
	int l = 0;	//developer level
	if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT)
	{	//spam?
		strcpy(prefix, "VERBOSE:");
		l = 2;
	}
	else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT)
	{	//generally stuff like 'object created'
		strcpy(prefix, "INFO:");
		l = 1;
	}
	else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
		strcpy(prefix, CON_WARNING"WARNING:");
	else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
		strcpy(prefix, CON_ERROR "ERROR:");

	if (messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT)
		strcat(prefix, "GENERAL");
	else
	{
		if (messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT)
			strcat(prefix, "SPEC");
		if (messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT)
		{
			if (messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT)
			{
				strcat(prefix, "|");
			}
			strcat(prefix,"PERF");
		}
	}
	Con_DLPrintf(l, "%s[%d] %s - %s\n", prefix, pCallbackData->messageIdNumber, pCallbackData->pMessageIdName?pCallbackData->pMessageIdName:"", pCallbackData->pMessage);

	if (pCallbackData->objectCount > 0)
	{
		uint32_t object;
		for(object = 0; object < pCallbackData->objectCount; ++object)
			Con_DLPrintf(l, "       Object[%d] - Type %s, Value %"PRIx64", Name \"%s\"\n", object,
						DebugAnnotObjectToString(pCallbackData->pObjects[object].objectType),
						pCallbackData->pObjects[object].objectHandle,
						pCallbackData->pObjects[object].pObjectName);
	}

	if (pCallbackData->cmdBufLabelCount > 0)
	{
		uint32_t label;
		for (label = 0; label < pCallbackData->cmdBufLabelCount; ++label)
			Con_DLPrintf(l, "       Label[%d] - %s { %f, %f, %f, %f}\n", label,
						pCallbackData->pCmdBufLabels[label].pLabelName,
						pCallbackData->pCmdBufLabels[label].color[0],
						pCallbackData->pCmdBufLabels[label].color[1],
						pCallbackData->pCmdBufLabels[label].color[2],
						pCallbackData->pCmdBufLabels[label].color[3]);
	}
	return false;
}
#else
#define DebugSetName(objtype,handle,name)
#endif
#ifdef VK_EXT_debug_report
static VkDebugReportCallbackEXT vk_debugcallback;
static VkBool32 VKAPI_PTR mydebugreportcallback(
				VkDebugReportFlagsEXT                       flags,
				VkDebugReportObjectTypeEXT                  objectType,
				uint64_t                                    object,
				size_t                                      location,
				int32_t                                     messageCode,
				const char*                                 pLayerPrefix,
				const char*                                 pMessage,
				void*                                       pUserData)
{
	if (flags & VK_DEBUG_REPORT_ERROR_BIT_EXT)
	{
		Con_Printf("ERR: %s: %s\n", pLayerPrefix, pMessage);
//		DOBACKTRACE();
	}
	else if (flags & VK_DEBUG_REPORT_WARNING_BIT_EXT)
	{
		if (!strncmp(pMessage, "Additional bits in Source accessMask", 36) && strstr(pMessage, "VK_IMAGE_LAYOUT_UNDEFINED"))
			return false;	//I don't give a fuck. undefined can be used to change layouts on a texture that already exists too.
		Con_Printf("WARN: %s: %s\n", pLayerPrefix, pMessage);
		DOBACKTRACE();
	}
	else if (flags & VK_DEBUG_REPORT_DEBUG_BIT_EXT)
	{
		Con_DPrintf("DBG: %s: %s\n", pLayerPrefix, pMessage);
//		DOBACKTRACE();
	}
	else if (flags & VK_DEBUG_REPORT_INFORMATION_BIT_EXT)
	{
#ifdef _WIN32
//		OutputDebugString(va("INF: %s\n", pMessage));
#else
		Con_Printf("INF: %s: %s\n", pLayerPrefix, pMessage);
//		DOBACKTRACE();
#endif
	}
	else if (flags & VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT)
	{
		Con_Printf("PERF: %s: %s\n", pLayerPrefix, pMessage);    
		DOBACKTRACE();
	}
	else
	{
		Con_Printf("OTHER: %s: %s\n", pLayerPrefix, pMessage);
		DOBACKTRACE();
	}
	return false;
}
#endif

//typeBits is some vulkan requirement thing (like textures must be device-local).
//requirements_mask are things that the engine may require (like host-visible).
//note that there is absolutely no guarentee that hardware requirements will match what the host needs.
//thus you may need to use staging.
uint32_t vk_find_memory_try(uint32_t typeBits, VkFlags requirements_mask)
{
	uint32_t i;
	for (i = 0; i < 32; i++)
	{
		if ((typeBits & 1) == 1)
		{
			if ((vk.memory_properties.memoryTypes[i].propertyFlags & requirements_mask) == requirements_mask)
				return i;
		}
		typeBits >>= 1;
	}
	return ~0u;
}
uint32_t vk_find_memory_require(uint32_t typeBits, VkFlags requirements_mask)
{
	uint32_t ret = vk_find_memory_try(typeBits, requirements_mask);
	if (ret == ~0)
		Sys_Error("Unable to find suitable vulkan memory pool\n");
	return ret;
}

void VK_DestroyVkTexture(vk_image_t *img)
{
	if (!img)
		return;
	if (img->sampler)
		VK_DestroySampler(img->sampler);
	if (img->view)
		vkDestroyImageView(vk.device, img->view, vkallocationcb);
	if (img->image)
		vkDestroyImage(vk.device, img->image, vkallocationcb);
	VK_ReleasePoolMemory(&img->mem);
}
static void VK_DestroyVkTexture_Delayed(void *w)
{
	VK_DestroyVkTexture(w);
}

/*FTESurf Patch 2841: the card, or our window on it, stopped working. This used to close the game in most places. The next
  VK_SCR_UpdateScreen restarts the video instead, and a card that keeps failing hands over to OpenGL; at start-up
  VK_Init fails and renderer.c tries the next renderer. Any thread.*/
#include "vk_cardlost.inc"
void VK_DeviceLost(const char *what, VkResult err)
{
	if (!vk.devicelost)
		Con_Printf(CON_ERROR "Vulkan stopped working (%s: %s)\n", what, VK_VKErrorToString(err));
	if (err == VK_ERROR_DEVICE_LOST && !__atomic_exchange_n(&vkcm.told, 1, __ATOMIC_ACQ_REL))
		VK_CardLost_Tell();	//FTESurf Patch 3017
	vk.devicelost = true;
	vk.neednewswapchain = true;
}

#ifndef _DEBUG
/*FTESurf Patch 2994: a driver call failed that nothing handles. The released game did not say so anywhere: a picture stayed
  black, or it crashed later somewhere else. Once for each place in the code, as some of them run every frame. Any thread.*/
void VK_CallFailed(const char *call, VkResult err)
{
	static const char *volatile said[64];
	size_t i;
	if (err == VK_ERROR_DEVICE_LOST)
	{
		VK_DeviceLost(call, err);
		return;
	}
	for (i = 0; i < countof(said); i++)
	{
		if (said[i] == call)
			return;
		if (!said[i])
		{
			said[i] = call;
			Con_Printf(CON_WARNING "Vulkan: %s: %s\n", VK_VKErrorToString(err), call);
			return;
		}
	}
}
#endif

static qboolean vk_fencesidle;	//FTESurf Patch 2841: the card is idle: a fence that has not passed was never submitted
static qboolean vk_shotdraining;	//FTESurf Patch 2516: the renderer is going (VK_R_DeInit, VK_Shutdown): a screenshot is written inline, not on a loader
//The device is idle: what was to be destroyed after this frame can go now.
static void VK_DrainFrameEnd(void)
{
	while (vk.frameendjobs)
	{
		struct vk_frameend *job = vk.frameendjobs;
		vk.frameendjobs = job->next;
		job->FrameEnded(job+1);
		Z_Free(job);
	}
}
#ifdef MULTITHREAD
static void VK_PipelineCacheWrite(void);
static volatile qboolean vk_submitended;
/*FTESurf Patch 2926: the submission thread waits in the driver for a frozen desktop, with vsync without an end. The game
  could not quit then. Its settings are saved by now.*/
static void VK_JoinSubmitThread(void)
{
	const double until = Sys_DoubleTime() + 3;
	while (!host_initialized && !vk_submitended)
	{
		if (Sys_DoubleTime() > until)
		{
			Con_Printf("Vulkan: the window system does not answer. Closing without it.\n");
			VK_PipelineCacheWrite();
			Con_History_Save();
			Log_ShutDown();
			_Exit(0);
		}
		Sys_Sleep(0.005);
	}
	Sys_WaitOnThread(vk.submitthread);
	vk.submitthread = NULL;
	vk_submitended = false;
}
#endif
static void VK_DestroySwapChain(void)
{
	uint32_t i;

	VK_UploadFlush();	//FTESurf Patch 3013: before the queue is drained: below, a fence that has not passed counts as never submitted
#ifdef MULTITHREAD
	if (vk.submitcondition)
	{
		Sys_LockConditional(vk.submitcondition);
		vk.neednewswapchain = true;
		Sys_ConditionSignal(vk.submitcondition);
		Sys_UnlockConditional(vk.submitcondition);
	}
	if (vk.submitthread)
	{
		VK_JoinSubmitThread();
	}
#endif
	while (vk.work)
	{
		Sys_LockConditional(vk.submitcondition);
		VK_Submit_DoWork();
		Sys_UnlockConditional(vk.submitcondition);
	}
#ifdef VKLW2
	VKLW2_Stop();	//FTESurf Patch 2700: the presenter lives as long as its swapchain
#endif
	if (vk.dopresent)
		vk.dopresent(NULL);
	if (vk.device)
		VK_WaitIdle();
	// Frame callbacks may also be drained for an unsubmitted frame here.
	VKAE_ReleaseBuffer();
	/*while (vk.aquirenext < vk.aquirelast)
	{
		VkWarnAssert(vkWaitForFences(vk.device, 1, &vk.acquirefences[vk.aquirenext%ACQUIRELIMIT], VK_FALSE, UINT64_MAX));
		vk.aquirenext++;
	}*/
	vk_fencesidle = true;
	VK_FencedCheck();
	vk_fencesidle = false;
	VK_DrainFrameEnd();

	if (vk.frame)
	{
		vk.frame->next = vk.unusedframes;
		vk.unusedframes = vk.frame;
		vk.frame = NULL;
	}

	if (vk.dopresent)
		vk.dopresent(NULL);

	//wait for it to all finish first...
	if (vk.device)
		VK_WaitIdle();
#if 0	//don't bother waiting as they're going to be destroyed anyway, and we're having a lot of fun with drivers that don't bother signalling them on teardown
	vk.acquirenext = vk.acquirelast;
#else
	//clean up our acquires so we know the driver isn't going to update anything.
	while (vk.acquirenext < vk.acquirelast)
	{
		if (vk.acquirefences[vk.acquirenext%ACQUIRELIMIT])
			VkWarnAssert(vkWaitForFences(vk.device, 1, &vk.acquirefences[vk.acquirenext%ACQUIRELIMIT], VK_FALSE, 1000000000u));	//drivers suck, especially in times of error, and especially if its nvidia's vulkan driver.
		vk.acquirenext++;
	}
#endif
	for (i = 0; i < ACQUIRELIMIT; i++)
	{
		if (vk.acquirefences[i])
			vkDestroyFence(vk.device, vk.acquirefences[i], vkallocationcb);
		vk.acquirefences[i] = VK_NULL_HANDLE;
	}

	for (i = 0; i < vk.backbuf_count; i++)
	{
		//swapchain stuff
		if (vk.backbufs[i].framebuffer)
			vkDestroyFramebuffer(vk.device, vk.backbufs[i].framebuffer, vkallocationcb);
		vk.backbufs[i].framebuffer = VK_NULL_HANDLE;
		if (vk.backbufs[i].colour.view)
			vkDestroyImageView(vk.device, vk.backbufs[i].colour.view, vkallocationcb);
		vk.backbufs[i].colour.view = VK_NULL_HANDLE;
		if (vk.backbufs[i].colour.mem.memory)	//FTESurf Patch 2700: an off-screen one is ours, not a swapchain's
			VK_DestroyVkTexture(&vk.backbufs[i].colour);
		if (!i)	//FTESurf Patch 3018: one for all of them
			VK_DestroyVkTexture(&vk.backbufs[i].depth);
		VK_DestroyVkTexture(&vk.backbufs[i].mscolour);
		vkDestroySemaphore(vk.device, vk.backbufs[i].presentsemaphore, vkallocationcb);
	}

	VK_PipelineHud_Forget();	//FTESurf Patch 2204: before the frames it points at are freed
	while(vk.unusedframes)
	{
		struct vkframe *frame = vk.unusedframes;
		vk.unusedframes = frame->next;

		VKBE_ShutdownFramePools(frame);
		if (frame->profilepool)
			vkDestroyQueryPool(vk.device, frame->profilepool, vkallocationcb);
		if (frame->phpool)	//FTESurf Patch 2204
			vkDestroyQueryPool(vk.device, frame->phpool, vkallocationcb);

		vkFreeCommandBuffers(vk.device, vk.cmdpool, frame->maxcbufs, frame->cbufs);
		BZ_Free(frame->cbufs);
		vkDestroyFence(vk.device, frame->finishedfence, vkallocationcb);
		Z_Free(frame);
	}

	if (vk.swapchain)
	{
		vkDestroySwapchainKHR(vk.device, vk.swapchain, vkallocationcb);
		vk.swapchain = VK_NULL_HANDLE;
	}

	if (vk.backbufs)
		free(vk.backbufs);
	vk.backbufs = NULL;
	vk.backbuf_count = 0;
}

//off-screen backbuffers: headless, or r_latewarp 2's presenter has the window (FTESurf Patch 2700, split out of VK_CreateSwapChain)
static void VK_CreateOffscreenImages(VkImage *images, VkDeviceMemory *memories, uint32_t count, uint32_t width, uint32_t height)
{
	uint32_t i;
	for (i = 0; i < count; i++)
	{
		VkMemoryRequirements mem_reqs;
		VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		VkMemoryDedicatedAllocateInfoKHR khr_mdai = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR};
		VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};

		ici.flags = 0;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = vk.backbufformat;
		ici.extent.width = width;
		ici.extent.height = height;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.queueFamilyIndexCount = 0;
		ici.pQueueFamilyIndices = NULL;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;	//FTESurf Patch 2843: nothing else is allowed; the first frame clears it

		VkAssert(vkCreateImage(vk.device, &ici, vkallocationcb, &images[i]));
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)images[i], "backbuffer");

		vkGetImageMemoryRequirements(vk.device, images[i], &mem_reqs);

		memAllocInfo.allocationSize = mem_reqs.size;
		memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0)
			memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0)
			memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0)
			memAllocInfo.memoryTypeIndex = vk_find_memory_require(mem_reqs.memoryTypeBits, 0);

		if (vk.khr_dedicated_allocation)
		{
			khr_mdai.pNext = memAllocInfo.pNext;
			khr_mdai.image = images[i];
			memAllocInfo.pNext = &khr_mdai;
		}

		VkAssert(vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &memories[i]));
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)memories[i], "VK_CreateSwapChain");
		VkAssert(vkBindImageMemory(vk.device, images[i], memories[i], 0));
	}
}

static qboolean VK_CreateSwapChain(void)
{
	qboolean reloadshaders = false;
	qboolean offscreen = false;	//FTESurf Patch 2700
	uint32_t fmtcount;
	VkSurfaceFormatKHR *surffmts;
	uint32_t presentmodes;
	VkPresentModeKHR *presentmode;
	VkSurfaceCapabilitiesKHR surfcaps;
	VkSwapchainCreateInfoKHR swapinfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
#ifdef VKLAT_REFLEX
	VkSwapchainLatencyCreateInfoNV latencyinfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV};	//FTESurf Patch 2656
#endif
	uint32_t i, curpri, preaquirecount;
	VkSwapchainKHR newvkswapchain;
	VkImage *images;
	VkDeviceMemory *memories;
	VkImageView attachments[3];
	VkFramebufferCreateInfo fb_info = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	VkSampleCountFlagBits oldms;
	uint32_t rpassflags = 0;
	VkResult err;

	VkFormat oldformat = vk.backbufformat;
	VkFormat olddepthformat = vk.depthformat;
	VkFormat windowformat;	//vk.backbufformat, or HDR10's
	qboolean hdr;

	vk.dopresent(NULL);	//make sure they're all pushed through.
#ifdef VKLW2
	if (vk.khr_swapchain && vk.backbuf_count && !vk.swapchain)
		VK_DestroySwapChain();	//FTESurf Patch 2700: r_latewarp 2's presenter had the window
#endif

	vid_vsync.modified = false;
	vid_triplebuffer.modified = false;
	vid_srgb.modified = false;
	vk_submissionthread.modified = false;
	vk_waitfence.modified = false;
	vid_multisample.modified = false;
	windowformat = VK_FORMAT_UNDEFINED;
	hdr = false;

	vk.acquireburst = 0;
	memset(vk.acquiresource, 0, sizeof(vk.acquiresource));
	vk.acquirecredits = vk.acquiremisses = vk.acquirelimit = vk.acquirerefilled = 0;
	vk.triplebuffer = vid_triplebuffer.ival;
	vk.vsync = vid_vsync.ival;

	if (!vk.khr_swapchain)
	{	//headless
		if (vk.swapchain || vk.backbuf_count)
			VK_DestroySwapChain();

		vk.backbufformat = ((vid.flags&VID_SRGBAWARE)||vid_srgb.ival)?VK_FORMAT_B8G8R8A8_SRGB:VK_FORMAT_B8G8R8A8_UNORM;
		vk.backbuf_count = 4;

		swapinfo.imageExtent.width = vid.pixelwidth;
		swapinfo.imageExtent.height = vid.pixelheight;

		images = malloc(sizeof(VkImage)*vk.backbuf_count);
		memset(images, 0, sizeof(VkImage)*vk.backbuf_count);
		memories = malloc(sizeof(VkDeviceMemory)*vk.backbuf_count);
		memset(memories, 0, sizeof(VkDeviceMemory)*vk.backbuf_count);

		vk.acquirelast = vk.acquirenext = 0;
		for (i = 0; i < ACQUIRELIMIT; i++)
		{
			if (1)
			{
				VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
				fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
				VkAssert(vkCreateFence(vk.device,&fci,vkallocationcb,&vk.acquirefences[i]));
				vk.acquiresemaphores[i] = VK_NULL_HANDLE;
			}
			else
			{
				VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
				VkAssert(vkCreateSemaphore(vk.device, &sci, vkallocationcb, &vk.acquiresemaphores[i]));
				DebugSetName(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)vk.acquiresemaphores[i], "vk.acquiresemaphores");
				vk.acquirefences[i] = VK_NULL_HANDLE;
			}

			vk.acquirebufferidx[vk.acquirelast%ACQUIRELIMIT] = vk.acquirelast%vk.backbuf_count;
			vk.acquirelast++;
		}

		VK_CreateOffscreenImages(images, memories, vk.backbuf_count, vid.pixelwidth, vid.pixelheight);
	}
	else
	{	//using vulkan's presentation engine.
		int BOOST_UNORM, BOOST_SNORM, BOOST_SRGB, BOOST_UFLOAT, BOOST_SFLOAT;

		if (vid_srgb.ival > 1)
		{	//favour float formats, then srgb, then unorms
			BOOST_UNORM		= 0;
			BOOST_SNORM		= 0;
			BOOST_SRGB		= 128;
			BOOST_UFLOAT	= 256;
			BOOST_SFLOAT	= 256;
		}
		else if (vid_srgb.ival)
		{
			BOOST_UNORM		= 0;
			BOOST_SNORM		= 0;
			BOOST_SRGB		= 256;
			BOOST_UFLOAT	= 128;
			BOOST_SFLOAT	= 128;
		}
		else
		{
			BOOST_UNORM		= 256;
			BOOST_SNORM		= 256;
			BOOST_SRGB		= 0;
			BOOST_UFLOAT	= 128;
			BOOST_SFLOAT	= 128;
		}

		// P2555: a window can disappear between any two queries. Never
		// consume an unwritten count or keep querying a lost surface.
		const char *query = "vkGetPhysicalDeviceSurfaceFormatsKHR";
		surffmts = NULL;
		presentmode = NULL;
		err = vkGetPhysicalDeviceSurfaceFormatsKHR(vk.gpu, vk.surface, &fmtcount, NULL);
		if (err == VK_SUCCESS)
		{
			surffmts = malloc(sizeof(VkSurfaceFormatKHR)*fmtcount);
			err = vkGetPhysicalDeviceSurfaceFormatsKHR(vk.gpu, vk.surface, &fmtcount, surffmts);
		}
		if (err == VK_SUCCESS)
		{
			query = "vkGetPhysicalDeviceSurfacePresentModesKHR";
			err = vkGetPhysicalDeviceSurfacePresentModesKHR(vk.gpu, vk.surface, &presentmodes, NULL);
		}
		if (err == VK_SUCCESS)
		{
			presentmode = malloc(sizeof(VkPresentModeKHR)*presentmodes);
			err = vkGetPhysicalDeviceSurfacePresentModesKHR(vk.gpu, vk.surface, &presentmodes, presentmode);
		}
		if (err == VK_SUCCESS)
		{
			query = "vkGetPhysicalDeviceSurfaceCapabilitiesKHR";
			err = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.gpu, vk.surface, &surfcaps);
		}
		if (err != VK_SUCCESS || !surfcaps.currentExtent.width || !surfcaps.currentExtent.height)
		{
			free(presentmode);
			free(surffmts);
			if (err != VK_SUCCESS && err != VK_INCOMPLETE)
				VK_DeviceLost(query, err);
			return false; // retry a minimized window or a changing format/mode list
		}

		swapinfo.surface = vk.surface;
		swapinfo.minImageCount = surfcaps.minImageCount+vk.triplebuffer;
		if (surfcaps.maxImageCount && swapinfo.minImageCount > surfcaps.maxImageCount)
			swapinfo.minImageCount = surfcaps.maxImageCount;
		if (swapinfo.minImageCount < surfcaps.minImageCount)
			swapinfo.minImageCount = surfcaps.minImageCount;

		// With offscreen rendering, the size is not known at first
		if (surfcaps.currentExtent.width == UINT32_MAX && surfcaps.currentExtent.height == UINT32_MAX)
		{
			swapinfo.imageExtent.width = bound(surfcaps.minImageExtent.width, vid.pixelwidth, surfcaps.maxImageExtent.width);
			swapinfo.imageExtent.height = bound(surfcaps.minImageExtent.height, vid.pixelheight, surfcaps.maxImageExtent.height);
		}
		else
		{
			swapinfo.imageExtent.width = surfcaps.currentExtent.width;
			swapinfo.imageExtent.height = surfcaps.currentExtent.height;
		}

		swapinfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		swapinfo.preTransform = surfcaps.currentTransform;//VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
		if (surfcaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
			swapinfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
		else if (surfcaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
		{
			swapinfo.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
			Con_Printf(CON_WARNING"Vulkan swapchain using composite alpha premultiplied\n");
		}
		else if (surfcaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR)
		{
			swapinfo.compositeAlpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
			Con_Printf(CON_WARNING"Vulkan swapchain using composite alpha postmultiplied\n");
		}
		else
		{
			swapinfo.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;	//erk?
			Con_Printf(CON_WARNING"composite alpha inherit\n");
		}
		swapinfo.imageArrayLayers = /*(r_stereo_method.ival==1)?2:*/1;
		swapinfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
		swapinfo.queueFamilyIndexCount = 0;
		swapinfo.pQueueFamilyIndices = NULL;
		swapinfo.clipped = vid_isfullscreen?VK_FALSE:VK_TRUE;	//allow fragment shaders to be skipped on parts that are obscured by another window. screenshots might get weird, so use proper captures if required/automagic.

		swapinfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;	//support is guarenteed by spec, in theory.
		for (i = 0, curpri = 0; i < presentmodes; i++)
		{
			uint32_t priority = 0;
			switch(presentmode[i])
			{
			default://ignore it if we don't know it.
				break;
				//this is awkward. normally we use vsync<0 to allow tearing-with-vsync, but that leaves us with a problem as far as what 0 should signify - tearing or not.
				//if we're using mailbox then we could instead discard the command buffers and skip rendering of the actual scenes.
				//we could have our submission thread wait some time period after the last vswap (ie: before the next) before submitting the command.
				//this could reduce gpu load at higher resolutions without lying too much about cpu usage...
			case VK_PRESENT_MODE_IMMEDIATE_KHR:
				priority = (vk.vsync?0:2) + 2;	//for most quake players, latency trumps tearing.
				break;
			case VK_PRESENT_MODE_MAILBOX_KHR:
				priority = (vk.vsync?0:2) + 1;
				break;
			case VK_PRESENT_MODE_FIFO_KHR:
				priority = (vk.vsync?2:0) + 1;
				break;
			case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
				//FTESurf Patch 2993: this one tears whenever a frame is late, and was taken for any vsync. Now as OpenGL: only for vid_vsync -1.
				priority = (vid_vsync.ival < 0) ? 4 : 2;	//strict vsync results in weird juddering if rtlights etc caues framerates to drop below the refreshrate. and nvidia just suck with vsync, so I'm not taking any chances.
				break;
			}
			if (priority > curpri)
			{
				curpri = priority;
				swapinfo.presentMode = presentmode[i];
			}
		}

		vk_short_acquire_wait = vk_nvidia_wayland && swapinfo.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR;
		pipelineinfo.vkpresent =	//FTESurf Patch 2197: for r_pipelinehud
			swapinfo.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate (tears)" :
			swapinfo.presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox (newest frame at each refresh)" :
			swapinfo.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "fifo relaxed (vsync, tears when late)" : "fifo (vsync)";
		if (!vk.vsync && swapinfo.presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR)
			if (!vk.swapchain)	//only warn on vid_restart, otherwise its annoying when resizing.
				Con_Printf("Warning: vulkan graphics driver does not support VK_PRESENT_MODE_IMMEDIATE_KHR.\n");

		hdr = VK_HDR_Choose(surffmts, &fmtcount);	//FTESurf Patch 3012
		vk.srgbcapable = false;
		swapinfo.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
		swapinfo.imageFormat = VK_FORMAT_UNDEFINED;
		for (i = 0, curpri = 0; i < fmtcount; i++)
		{
			uint32_t priority = 0;

			switch(surffmts[i].format)
			{
			case VK_FORMAT_B8G8R8A8_UNORM:
			case VK_FORMAT_R8G8B8A8_UNORM:
			case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
				priority = ((vid_bpp.ival>=24||!vid_bpp.ival)?24:11)+BOOST_UNORM;	//FTESurf Patch 2713: unset is 24 bit; at 11 a 16 bit format (16 below) won on Mesa under gamescope
				break;
			case VK_FORMAT_B8G8R8A8_SNORM:
			case VK_FORMAT_R8G8B8A8_SNORM:
			case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
				priority = ((vid_bpp.ival>=21)?21:2)+BOOST_SNORM;
				break;
			case VK_FORMAT_B8G8R8A8_SRGB:
			case VK_FORMAT_R8G8B8A8_SRGB:
			case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
				priority = ((vid_bpp.ival>=24||!vid_bpp.ival)?24:11)+BOOST_SRGB;
				vk.srgbcapable = true;
				break;
			case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
			case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
				priority = ((vid_bpp.ival==30)?30:10)+BOOST_UNORM;
				break;

			case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
				priority = ((vid_srgb.ival>=3||vid_bpp.ival==32)?32:11)+BOOST_UFLOAT;
				break;
			case VK_FORMAT_R16G16B16A16_SFLOAT:	//16bit per-channel formats
				priority = ((vid_srgb.ival>=3||vid_bpp.ival>=48)?48:9)+BOOST_SFLOAT;
				break;
			case VK_FORMAT_R16G16B16A16_UNORM:
				priority = ((vid_srgb.ival>=3||vid_bpp.ival>=48)?48:9)+BOOST_UNORM;
				break;
			case VK_FORMAT_R16G16B16A16_SNORM:
				priority = ((vid_srgb.ival>=3||vid_bpp.ival>=48)?48:9)+BOOST_SFLOAT;
				break;
			case VK_FORMAT_R32G32B32A32_SFLOAT:	//32bit per-channel formats
				priority = ((vid_bpp.ival>=47)?96:8)+BOOST_SFLOAT;
				break;

			case VK_FORMAT_B5G6R5_UNORM_PACK16:
			case VK_FORMAT_R5G6B5_UNORM_PACK16:
				priority = 16+BOOST_UNORM;
				break;
			case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
			case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
				priority = 12+BOOST_UNORM;
				break;
			case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
			case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
			case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
				priority = 15+BOOST_UNORM;
				break;

			default:	//no idea, use as lowest priority.
				priority = 1;
				break;
			}

			if (surffmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ||				//sRGB	(FTESurf Patch 2851: was &&, never true)
				surffmts[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT ||	//scRGB
				surffmts[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)			//linear vaugely like sRGB
				priority += 512;	//always favour supported colour spaces.

			if (priority > curpri)
			{
				curpri = priority;
				swapinfo.imageColorSpace = surffmts[i].colorSpace;
				swapinfo.imageFormat = surffmts[i].format;
			}
		}

		if (swapinfo.imageFormat == VK_FORMAT_UNDEFINED)
		{	//if we found this format then it means the drivers don't really give a damn. pick a real format.
			if (vid_srgb.ival > 1 && swapinfo.imageColorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
				swapinfo.imageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
			else if (vid_srgb.ival)
				swapinfo.imageFormat = VK_FORMAT_R8G8B8A8_SRGB;
			else
				swapinfo.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
		}

		if (vk.backbufformat != swapinfo.imageFormat)
		{
			VK_DestroyRenderPasses();
			reloadshaders = true;
		}
		vk.backbufformat = swapinfo.imageFormat;

		//VK_COLORSPACE_SRGB_NONLINEAR means the presentation engine will interpret the image as SRGB whether its a UNORM or SRGB format or not.
		//an SRGB format JUST means rendering converts linear->srgb and does not apply to the presentation engine.
		vid.flags &= ~VID_SRGB_FB;
		if (swapinfo.imageColorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
			vid.flags |= VID_SRGB_FB_LINEAR;
		else
		{
			switch(vk.backbufformat)
			{
			case VK_FORMAT_R8G8B8_SRGB:
			case VK_FORMAT_B8G8R8_SRGB:
			case VK_FORMAT_B8G8R8A8_SRGB:
			case VK_FORMAT_R8G8B8A8_SRGB:
			case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
				vid.flags |= VID_SRGB_FB_LINEAR;
				break;
			default:
				break;	//non-srgb (or compressed)
			}
		}

		if (hdr != vkhdr.on)
		{	//FTESurf Patch 3012: a Wayland window has one colour space at a time, so the old swapchain goes first
			if (vk.swapchain)
				VK_DestroySwapChain();
			swapinfo.oldSwapchain = VK_NULL_HANDLE;
			vkhdr.on = hdr;
		}
		if (hdr)
		{
			swapinfo.imageFormat = windowformat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
			swapinfo.imageColorSpace = VK_COLOR_SPACE_HDR10_ST2084_EXT;
		}
#ifdef VKLW2
		if (VKLW2_Wanted() && !hdr)
		{	//FTESurf Patch 2700: the presenter's swapchain instead, off-screen backbuffers for us
			VK_DestroySwapChain();	//a window has one swapchain at a time
			offscreen = VKLW2_Open(&surfcaps, presentmode, presentmodes, surffmts, fmtcount, swapinfo.imageExtent.width, swapinfo.imageExtent.height);
		}
#endif
		free(presentmode);
		free(surffmts);
		if (offscreen)
		{
			vk_short_acquire_wait = false;
#ifdef VKLAT_REFLEX
			vklat.swapchain = false;
			vklat.mode = 0;
#endif
			vk.backbuf_count = 3;
			images = calloc(vk.backbuf_count, sizeof(VkImage));
			memories = calloc(vk.backbuf_count, sizeof(VkDeviceMemory));
			VK_CreateOffscreenImages(images, memories, vk.backbuf_count, swapinfo.imageExtent.width, swapinfo.imageExtent.height);
			vk.acquirenext = 0;
			for (i = 0; i < ACQUIRELIMIT; i++)
			{	//nothing to wait for: VKLW2_DoPresent hands each one back
				vk.acquirefences[i] = VK_NULL_HANDLE;
				vk.acquiresemaphores[i] = VK_NULL_HANDLE;
				vk.acquirebufferidx[i] = i % vk.backbuf_count;
			}
			vk.acquirelast = vk.acquirelimit = vk.acquirecredits = vk.backbuf_count;
			goto havebackbuffers;
		}

		if (vid_isfullscreen)	//nvidia really doesn't like this. its fine when windowed though.
			VK_DestroySwapChain();
		swapinfo.oldSwapchain = vk.swapchain;

#ifdef VKLAT_REFLEX
		vklat.swapchain = VK_LowLatency_WantReflex();	//FTESurf Patch 2656
		vklat.mode = 0;
		if (vklat.swapchain)
		{
			latencyinfo.pNext = swapinfo.pNext;
			latencyinfo.latencyModeEnable = VK_TRUE;
			swapinfo.pNext = &latencyinfo;
		}
#endif
		newvkswapchain = VK_NULL_HANDLE;
		err = vkCreateSwapchainKHR(vk.device, &swapinfo, vkallocationcb, &newvkswapchain);
		if (err != VK_SUCCESS)
		{	//with an old one (a window) the next frame tries again without it
			if (hdr && err != VK_ERROR_DEVICE_LOST && err != VK_ERROR_SURFACE_LOST_KHR)
			{	//FTESurf Patch 3012: a normal window then
				vkhdr.refused = true;
				VK_DestroySwapChain();
				return false;
			}
			if (swapinfo.oldSwapchain && err != VK_ERROR_DEVICE_LOST && err != VK_ERROR_SURFACE_LOST_KHR)
				Con_Printf(CON_WARNING"vkCreateSwapchainKHR(%u * %u) failed with error %s\n", swapinfo.imageExtent.width, swapinfo.imageExtent.height, VK_VKErrorToString(err));
			else
				VK_DeviceLost("vkCreateSwapchainKHR", err);
			VK_DestroySwapChain();
			return false;
		}
		if (!newvkswapchain)
			return false;
		if (vk.swapchain)
		{
			VK_DestroySwapChain();
		}
		vk.swapchain = newvkswapchain;
		VK_HDR_Tell();

		VkAssert(vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &vk.backbuf_count, NULL));
		images = malloc(sizeof(VkImage)*vk.backbuf_count);
		memories = NULL;
		VkAssert(vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &vk.backbuf_count, images));

		vk.acquirelast = vk.acquirenext = 0;
		for (i = 0; i < ACQUIRELIMIT; i++)
		{
			if (vk_waitfence.ival || !*vk_waitfence.string)
			{
				VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
				VkAssert(vkCreateFence(vk.device,&fci,vkallocationcb,&vk.acquirefences[i]));
				vk.acquiresemaphores[i] = VK_NULL_HANDLE;
			}
			else
			{
				VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
				VkAssert(vkCreateSemaphore(vk.device, &sci, vkallocationcb, &vk.acquiresemaphores[i]));
				DebugSetName(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)vk.acquiresemaphores[i], "vk.acquiresemaphores");
				vk.acquirefences[i] = VK_NULL_HANDLE;
			}
		}
		if (!vk_submissionthread.value && *vk_submissionthread.string)
			preaquirecount = 1;	//no real point asking for more.
		else
			preaquirecount = vk.backbuf_count;
		vk.acquireowed = false;
		/*-1 to hide any weird thread issues*/
		while (vk.acquirelast < ACQUIRELIMIT-1 && vk.acquirelast < preaquirecount && vk.acquirelast <= vk.backbuf_count-surfcaps.minImageCount)
		{
			err = vkAcquireNextImageKHR(vk.device, vk.swapchain, 1000000000u, vk.acquiresemaphores[vk.acquirelast%ACQUIRELIMIT], vk.acquirefences[vk.acquirelast%ACQUIRELIMIT], &vk.acquirebufferidx[vk.acquirelast%ACQUIRELIMIT]);
			if (err == VK_TIMEOUT || err == VK_NOT_READY)
			{	//FTESurf Patch 2926: a frozen desktop. One image is enough to draw with; without any, the next frame tries again.
				if (vk.acquirelast)
					break;
				err = VK_ERROR_OUT_OF_DATE_KHR;
			}
			if (err < 0)
			{	//resized since the query: the next frame makes another. No image, so no fence to wait for.
				free(images);
				if (err != VK_ERROR_OUT_OF_DATE_KHR)
					VK_DeviceLost("vkAcquireNextImageKHR", err);
				vk.backbuf_count = 0;	//vk.backbufs is not made yet
				VK_DestroySwapChain();
				return false;
			}
			vk.acquirelast++;
		}
		vk.acquirelimit = vk.acquirecredits = vk.acquirelast;
		if (vk_gpu_profile.ival > 0)
			Con_Printf("Vulkan WSI: %u images, minimum %u, prefetch %u, %s, %s\n", vk.backbuf_count, surfcaps.minImageCount, vk.acquirecredits,
				pipelineinfo.vkpresent, vk.acquirefences[0] ? "fence" : "semaphore");
havebackbuffers:;
	}

	oldms = vk.multisamplebits;

	{	//FTESurf Patch 2479: the world warm-up's helpers read the sample count; assign it once, and stop them first if it changes
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		vk_dlss_onesample = VK_DLSS_OneSample();
		if (vid_multisample.ival>1 && !vk_dlss_onesample)
		{
			VkSampleCountFlags fl = vk.limits.framebufferColorSampleCounts & vk.limits.framebufferDepthSampleCounts;
//			Con_Printf("Warning: vulkan multisample does not work with rtlights or render targets etc etc\n");
			for (i = 1; i < 30; i++)
				if ((fl & (1<<i)) && (1<<i) <= vid_multisample.ival)
					samples = (1<<i);
		}
		if (samples != vk.multisamplebits)
			VKBE_WarmFinish(false);
		vk.multisamplebits = samples;
	}

	{
		VkImageFormatProperties fp16;
		VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		vk_float_scene_samples = vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_R16G16B16A16_SFLOAT,
			VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &fp16) == VK_SUCCESS ? fp16.sampleCounts : 0;
		vk_rgb10_scene_samples = vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
			VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &fp16) == VK_SUCCESS ? fp16.sampleCounts : 0;	//Patch 2946
	}

	rpassflags = RP_PRESENTABLE;

	//destroy+recreate the renderpass if something changed that prevents them being compatible (this also requires rebuilding all the pipelines too, which sucks).
	if (oldms != vk.multisamplebits || oldformat != vk.backbufformat || olddepthformat != vk.depthformat)
	{
		VK_DestroyRenderPasses();
		reloadshaders = true;
	}

	if (reloadshaders)
	{
		Shader_NeedReload(true);
		Shader_NeedReload(false);	//FTESurf Patch 1267: every shader, the render passes changed
		Shader_DoReload();
	}

	attachments[0] = VK_NULL_HANDLE;	//colour
	attachments[1] = VK_NULL_HANDLE;	//depth
	attachments[2] = VK_NULL_HANDLE;	//mscolour

	if (rpassflags & RP_MULTISAMPLE)
		fb_info.attachmentCount = 3;
	else
	{
		rpassflags &= ~RP_PRESENTABLE;
		fb_info.attachmentCount = 2;
	}
	if (windowformat == VK_FORMAT_UNDEFINED)
		windowformat = vk.backbufformat;
	else
		rpassflags |= RP_RGB10;	//FTESurf Patch 3012
	fb_info.renderPass = VK_GetRenderPass(RP_FULLCLEAR|rpassflags);
	fb_info.pAttachments = attachments;
	fb_info.width = swapinfo.imageExtent.width;
	fb_info.height = swapinfo.imageExtent.height;
	fb_info.layers = 1;


	vk.backbufs = malloc(sizeof(*vk.backbufs)*vk.backbuf_count);
	memset(vk.backbufs, 0, sizeof(*vk.backbufs)*vk.backbuf_count);
	for (i = 0; i < vk.backbuf_count; i++)
	{
		VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};

		vk.backbufs[i].rpassflags = rpassflags;
		vk.backbufs[i].colour.image = images[i];
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)vk.backbufs[i].colour.image, "backbuffer");

		ivci.format = windowformat;
//		ivci.components.r = VK_COMPONENT_SWIZZLE_R;
//		ivci.components.g = VK_COMPONENT_SWIZZLE_G;
//		ivci.components.b = VK_COMPONENT_SWIZZLE_B;
//		ivci.components.a = VK_COMPONENT_SWIZZLE_A;
		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.subresourceRange.baseMipLevel = 0;
		ivci.subresourceRange.levelCount = 1;
		ivci.subresourceRange.baseArrayLayer = 0;
		ivci.subresourceRange.layerCount = 1;
		ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		ivci.flags = 0;
		ivci.image = images[i];
		if (memories)
			vk.backbufs[i].colour.mem.memory = memories[i];
		vk.backbufs[i].colour.width = swapinfo.imageExtent.width;
		vk.backbufs[i].colour.height = swapinfo.imageExtent.height;
		VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &vk.backbufs[i].colour.view));

		vk.backbufs[i].firstuse = true;

		//create the depth buffer texture. possibly multisampled.
		//FTESurf Patch 3018: one for all images. Each frame clears it, and the render passes' dependency on earlier
		//depth writes keeps the frames apart.
		if (i)
		{
			vk.backbufs[i].depth = vk.backbufs[0].depth;
			attachments[1] = vk.backbufs[0].depth.view;
		}
		else
		{
			//depth image
			{
				VkImageCreateInfo depthinfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
				depthinfo.flags = 0;
				depthinfo.imageType = VK_IMAGE_TYPE_2D;
				depthinfo.format = vk.depthformat;
				depthinfo.extent.width = swapinfo.imageExtent.width;
				depthinfo.extent.height = swapinfo.imageExtent.height;
				depthinfo.extent.depth = 1;
				depthinfo.mipLevels = 1;
				depthinfo.arrayLayers = 1;
				depthinfo.samples = (rpassflags & RP_MULTISAMPLE)?vk.multisamplebits:VK_SAMPLE_COUNT_1_BIT;
				depthinfo.tiling = VK_IMAGE_TILING_OPTIMAL;
				depthinfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
				depthinfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				depthinfo.queueFamilyIndexCount = 0;
				depthinfo.pQueueFamilyIndices = NULL;
				depthinfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				VkAssert(vkCreateImage(vk.device, &depthinfo, vkallocationcb, &vk.backbufs[i].depth.image));
				DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)vk.backbufs[i].depth.image, "backbuffer depth");
			}

			//depth memory
			VK_AllocateTargetMemory(&vk.backbufs[i].depth);

			//depth view
			{
				VkImageViewCreateInfo depthviewinfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
				depthviewinfo.format = vk.depthformat;
				depthviewinfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
				depthviewinfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
				depthviewinfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
				depthviewinfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
				depthviewinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;//|VK_IMAGE_ASPECT_STENCIL_BIT;
				depthviewinfo.subresourceRange.baseMipLevel = 0;
				depthviewinfo.subresourceRange.levelCount = 1;
				depthviewinfo.subresourceRange.baseArrayLayer = 0;
				depthviewinfo.subresourceRange.layerCount = 1;
				depthviewinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
				depthviewinfo.flags = 0;
				depthviewinfo.image = vk.backbufs[i].depth.image;
				VkAssert(vkCreateImageView(vk.device, &depthviewinfo, vkallocationcb, &vk.backbufs[i].depth.view));
				attachments[1] = vk.backbufs[i].depth.view;
			}
		}

		//if we're using multisampling, create the intermediate multisample texture that we're actually going to render to.
		if (rpassflags & RP_MULTISAMPLE)
		{
			//mscolour image
			{
				VkImageCreateInfo mscolourinfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
				mscolourinfo.flags = 0;
				mscolourinfo.imageType = VK_IMAGE_TYPE_2D;
				mscolourinfo.format = windowformat;
				mscolourinfo.extent.width = swapinfo.imageExtent.width;
				mscolourinfo.extent.height = swapinfo.imageExtent.height;
				mscolourinfo.extent.depth = 1;
				mscolourinfo.mipLevels = 1;
				mscolourinfo.arrayLayers = 1;
				mscolourinfo.samples = vk.multisamplebits;
				mscolourinfo.tiling = VK_IMAGE_TILING_OPTIMAL;
				mscolourinfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
				mscolourinfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				mscolourinfo.queueFamilyIndexCount = 0;
				mscolourinfo.pQueueFamilyIndices = NULL;
				mscolourinfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				VkAssert(vkCreateImage(vk.device, &mscolourinfo, vkallocationcb, &vk.backbufs[i].mscolour.image));
				DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)vk.backbufs[i].mscolour.image, "multisample");
			}

			//mscolour memory
			VK_AllocateTargetMemory(&vk.backbufs[i].mscolour);

			//mscolour view
			{
				VkImageViewCreateInfo mscolourviewinfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
				mscolourviewinfo.format = windowformat;
				mscolourviewinfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
				mscolourviewinfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
				mscolourviewinfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
				mscolourviewinfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
				mscolourviewinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				mscolourviewinfo.subresourceRange.baseMipLevel = 0;
				mscolourviewinfo.subresourceRange.levelCount = 1;
				mscolourviewinfo.subresourceRange.baseArrayLayer = 0;
				mscolourviewinfo.subresourceRange.layerCount = 1;
				mscolourviewinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
				mscolourviewinfo.flags = 0;
				mscolourviewinfo.image = vk.backbufs[i].mscolour.image;
				VkAssert(vkCreateImageView(vk.device, &mscolourviewinfo, vkallocationcb, &vk.backbufs[i].mscolour.view));
				attachments[2] = vk.backbufs[i].mscolour.view;
			}
		}


		attachments[0] = vk.backbufs[i].colour.view;
		VkAssert(vkCreateFramebuffer(vk.device, &fb_info, vkallocationcb, &vk.backbufs[i].framebuffer));

		{
			VkSemaphoreCreateInfo seminfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
			VkAssert(vkCreateSemaphore(vk.device, &seminfo, vkallocationcb, &vk.backbufs[i].presentsemaphore));
			DebugSetName(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)vk.backbufs[i].presentsemaphore, "vk.backbufs.presentsemaphore");
		}
	}
	free(images);
	free(memories);

	{	//FTESurf Patch 2700: R2D_Console_Resize has every font loaded again, 1.2 s in the next frame, for vsync or the
		//presenter going on or off too: not when the fonts there are were loaded for this very size
		extern cvar_t con_textsize;
		static unsigned int fontwidth, fontheight;
		const int width = vid.width, height = vid.height;
		const qboolean same = font_default && !con_textsize.modified &&
			fontwidth == swapinfo.imageExtent.width && fontheight == swapinfo.imageExtent.height &&
			vid.pixelwidth == fontwidth && vid.pixelheight == fontheight;
		vid.pixelwidth = fontwidth = swapinfo.imageExtent.width;
		vid.pixelheight = fontheight = swapinfo.imageExtent.height;
		Con_DPrintf("Vulkan: drawable %ux%u\n", swapinfo.imageExtent.width, swapinfo.imageExtent.height);
		R2D_Console_Resize();
		if (same && vid.width == width && vid.height == height)
			con_textsize.modified = false;
	}

#ifdef VKLW2
	if (offscreen)
		return VKLW2_Start();	//FTESurf Patch 2700
#endif
	return true;
}

	
void	VK_Draw_Init(void)
{
	R2D_Init();
}
void	VK_Draw_Shutdown(void)
{
	R2D_Shutdown();
	Shader_Shutdown();
	Image_Shutdown();
}

static void VK_DestroySampler(VkSampler s)
{
	struct vksamplers_s *ref;
	for (ref = vk.samplers; ref; ref = ref->next)
	{
		if (ref->samp == s)
		{
			if (--ref->usages == 0)
			{
				vkDestroySampler(vk.device, ref->samp, vkallocationcb);
				*ref->link = ref->next;
				if (ref->next)
					ref->next->link = ref->link;
				Z_Free(ref);
			}
			return;	//one entry per sampler; ref may just have been freed
		}
	}
}
static void VK_DestroySampler_FrameEnd(void *w)
{
	VK_DestroySampler(*(VkSampler*)w);
}

void VK_CreateSamplerInfo(VkSamplerCreateInfo *info, vk_image_t *img)
{
	unsigned int flags = IF_RENDERTARGET;
	struct vksamplers_s *ref;

	if (img->sampler)
		VK_DestroySampler(img->sampler);


	for (ref = vk.samplers; ref; ref = ref->next)
		if (ref->flags == flags)
			if (!memcmp(&ref->props, info, sizeof(*info)))
				break;

	if (!ref)
	{
		ref = Z_Malloc(sizeof(*ref));
		ref->flags = flags;
		ref->props = *info;
		ref->next = vk.samplers;
		ref->link = &vk.samplers;
		if (vk.samplers)
			vk.samplers->link = &ref->next;
		vk.samplers = ref;
		VkAssert(vkCreateSampler(vk.device, &ref->props, NULL, &ref->samp));
	}
	ref->usages++;
	img->sampler = ref->samp;
}
void VK_CreateSampler(unsigned int flags, vk_image_t *img)
{
	struct vksamplers_s *ref;
	qboolean clamptoedge = flags & IF_CLAMP;
	qboolean mipped = !(flags & (IF_NOMIPMAP|IF_UIPIC)) && img->mipcount > 1 && vk.filtermip[1] > 0;
	VkSamplerCreateInfo lmsampinfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};


	if (img->sampler)
		VK_DestroySampler(img->sampler);

	if (flags & IF_LINEAR)
	{
		lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_LINEAR;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	}
	else if (flags & IF_NEAREST)
	{
		// FTESurf Patch 2851: as GL_Texturemode_Apply. One texel up close, but blended between mipmaps
		// and with the anisotropic footprint; IF_POINTMIP filters within a mipmap too.
		lmsampinfo.magFilter = VK_FILTER_NEAREST;
		lmsampinfo.minFilter = ((flags & IF_POINTMIP) && vk.filtermip[0]) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
		lmsampinfo.mipmapMode = mipped ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	}
	else
	{
		int *filter = (flags & IF_UIPIC)?vk.filterpic:vk.filtermip;
		if (filter[0])
			lmsampinfo.minFilter = VK_FILTER_LINEAR;
		else
			lmsampinfo.minFilter = VK_FILTER_NEAREST;
		if (filter[1])
			lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		else
			lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		if (filter[2])
			lmsampinfo.magFilter = VK_FILTER_LINEAR;
		else
			lmsampinfo.magFilter = VK_FILTER_NEAREST;
	}

	lmsampinfo.addressModeU = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.addressModeV = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.addressModeW = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.mipLodBias = vk.lodbias + vk_fsr_lodbias;	//FTESurf Patch 2697
	// FTESurf Patch 2852: mipmapped textures only, as gl_draw.c. A lightmap page has no mips, and a wide footprint on it took in its neighbours
	lmsampinfo.anisotropyEnable = (!(flags & IF_NEAREST) || mipped) && img->mipcount > 1 && vk.max_anistophy > 1;
	lmsampinfo.maxAnisotropy = vk.max_anistophy;
	lmsampinfo.compareEnable = VK_FALSE;
	lmsampinfo.compareOp = VK_COMPARE_OP_NEVER;
	lmsampinfo.minLod = vk.mipcap[0];	//this isn't quite right
	lmsampinfo.maxLod = vk.mipcap[1];
	lmsampinfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
	lmsampinfo.unnormalizedCoordinates = VK_FALSE;

	for (ref = vk.samplers; ref; ref = ref->next)
		if (ref->flags == flags)
			if (!memcmp(&ref->props, &lmsampinfo, sizeof(lmsampinfo)))
				break;

	if (!ref)
	{
		ref = Z_Malloc(sizeof(*ref));
		ref->flags = flags;
		ref->props = lmsampinfo;
		if (vkCreateSampler(vk.device, &ref->props, NULL, &ref->samp) != VK_SUCCESS)
		{
			Z_Free(ref);
			img->sampler = VK_NULL_HANDLE;
			return;
		}
		ref->next = vk.samplers;
		ref->link = &vk.samplers;
		if (vk.samplers)
			vk.samplers->link = &ref->next;
		vk.samplers = ref;
	}
	ref->usages++;
	img->sampler = ref->samp;
}

void VK_UpdateFiltering(image_t *imagelist, int filtermip[3], int filterpic[3], int mipcap[2], float lodbias, float anis)
{
	uint32_t i;
	for (i = 0; i < countof(vk.filtermip); i++)
		vk.filtermip[i] = filtermip[i];
	for (i = 0; i < countof(vk.filterpic); i++)
		vk.filterpic[i] = filterpic[i];
	for (i = 0; i < countof(vk.mipcap); i++)
		vk.mipcap[i] = mipcap[i];
	vk.lodbias = lodbias;
	vk.max_anistophy = bound(1.0, anis, vk.limits.maxSamplerAnisotropy);

	while(imagelist)
	{
		if (imagelist->vkimage)
		{
			if (imagelist->vkimage->sampler)
			{	//the sampler might still be in use, so clean it up at the end of the frame.
				//all this to avoid syncing all the queues...
				VK_AtFrameEnd(VK_DestroySampler_FrameEnd, &imagelist->vkimage->sampler, sizeof(imagelist->vkimage->sampler));
				imagelist->vkimage->sampler = VK_NULL_HANDLE;
			}
			VK_CreateSampler(imagelist->flags, imagelist->vkimage);
		}
		imagelist = imagelist->next;
	}
}

/*FTESurf Patch 2927: the card's memory runs out: a small card, 4K, or a browser and a video beside the game. A picture that
  could not get video memory was drawn from without any, so a map turned white, and a frame's own picture without any faulted
  the card. What the GPU uses now goes to the computer's memory when there is no other: slower to read, but right. Before it
  comes to that the driver's budget is watched, which counts other programs too. While what is left would not hold the
  pictures a frame is drawn into, a map's big textures load at a half or a quarter of their size, and the last of it is kept
  for the frame. Graphics built into the processor have one memory whatever the driver calls it: no smaller textures there.*/
static struct
{
#ifdef VK_EXT_memory_budget
	PFN_vkGetPhysicalDeviceMemoryProperties2 query;
#endif
	uint32_t heap;			//the video memory
	qboolean onememory;
	VkDeviceSize room;		//what the driver would still give when last asked, less what was taken since
	VkDeviceSize taken;		//since then
	VkDeviceSize targets;	//held by pictures frames are drawn into
	double asked, refused;	//Sys_DoubleTime
	unsigned int smaller, elsewhere;	//textures, things outside video memory: this map
	VkDeviceSize elsewherebytes;
	volatile int status, told;	//vk_memory_status: 1 "small", 2 "slow". Models get their memory on other threads too
} vk_mem;
static void VK_MemoryInit(void)
{
	VkPhysicalDeviceProperties props;
	uint32_t t = vk_find_memory_try(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	memset(&vk_mem, 0, sizeof(vk_mem));
	vkGetPhysicalDeviceProperties(vk.gpu, &props);
	vk_mem.onememory = t == ~0u || props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
	vk_mem.heap = t == ~0u ? 0 : vk.memory_properties.memoryTypes[t].heapIndex;
#ifdef VK_EXT_memory_budget
	if (vk.ext_memory_budget && vk.apiversion >= VK_API_VERSION_1_1)
		vk_mem.query = (PFN_vkGetPhysicalDeviceMemoryProperties2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceMemoryProperties2");
#endif
	Cvar_ForceSet(&vk_memory_status, "");
}
void VK_MemoryNewMap(void)
{
	vk_mem.smaller = vk_mem.elsewhere = 0;
	vk_mem.elsewherebytes = 0;
	vk_mem.asked = 0;
	vk_mem.status = vk_mem.told = 0;
	Cvar_ForceSet(&vk_memory_status, "");
}
//Bytes of video memory a texture could still take.
static VkDeviceSize VK_MemoryRoom(void)
{
	const double now = Sys_DoubleTime();
	if (vk_mem.refused && now - vk_mem.refused < 5)
		return 0;
#ifdef VK_EXT_memory_budget
	if (vk_mem.query && (!vk_mem.asked || vk_mem.taken > 16u<<20 || now - vk_mem.asked > 1))
	{
		VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
		VkPhysicalDeviceMemoryProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
		vk_mem.query(vk.gpu, &props);
		vk_mem.room = budget.heapBudget[vk_mem.heap] > budget.heapUsage[vk_mem.heap] ? budget.heapBudget[vk_mem.heap] - budget.heapUsage[vk_mem.heap] : 0;
		vk_mem.taken = 0;
		vk_mem.asked = now;
	}
	if (vk_mem.query)
		return vk_mem.room > vk_mem.taken ? vk_mem.room - vk_mem.taken : 0;
#endif
	return ~(VkDeviceSize)0;	//the driver does not say: until it refuses something
}
//0: plenty. 1: big textures at half size, 2: at a quarter, 3: and in the computer's memory.
static int VK_MemoryLevel(void)
{
	VkDeviceSize room, need, pixels = (VkDeviceSize)vid.pixelwidth*vid.pixelheight;
	if (vk_mem.onememory)
		return 0;
	room = VK_MemoryRoom();
	//the scene, its depth, water and bloom: about 300 MB at 1080p, 1 GB at 4K. And the sun's shadow maps
	need = pixels*(128 + 24*(max(1, vk.multisamplebits)-1));
	need = ((VkDeviceSize)64<<20) + (need > vk_mem.targets ? need - vk_mem.targets : 0);
#ifdef RTLIGHTS
	need += VKBE_SunMemoryWanted();
#endif
	return room > need ? 0 : room > need/2 ? 1 : room > need/4 ? 2 : 3;
}
qboolean VK_MemoryPlenty(void)
{
	return !VK_MemoryLevel();
}
//Main thread, each frame.
static void VK_MemoryTell(void)
{
	const int status = vk_mem.status;
	static double next;
	if (developer.ival && Sys_DoubleTime() > next)
	{
		next = Sys_DoubleTime() + 5;
		Con_DLPrintf(2, "Vulkan memory: %u MB left%s, level %i, %u textures smaller, %u things (%u MB) in the computer's memory\n",
			vk_mem.query ? (unsigned int)(VK_MemoryRoom()>>20) : 0, vk_mem.query ? "" : " (the driver does not say)", VK_MemoryLevel(),
			vk_mem.smaller, vk_mem.elsewhere, (unsigned int)(vk_mem.elsewherebytes>>20));
	}
	if (vk_mem.told == status)
		return;
	if (!vk_mem.told)
		Con_Printf(CON_WARNING "Your graphics card's memory is full. Some of this map's textures are smaller, or slower to draw. Closing other programs, a lower resolution or less anti-aliasing leaves more.\n");
	vk_mem.told = status;
	Cvar_ForceSet(&vk_memory_status, status == 2 ? "slow" : status ? "small" : "");
}
uint32_t VK_NextGpuMemory(uint32_t *typebits)
{
	uint32_t i, t;
	for (i = 0; i < vk.memory_properties.memoryTypeCount; i++)
		if (vk.memory_properties.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT|VK_MEMORY_PROPERTY_PROTECTED_BIT|
				0x40/*DEVICE_COHERENT_AMD*/|0x80/*DEVICE_UNCACHED_AMD*/))
			*typebits &= ~(1u<<i);
	t = vk_find_memory_try(*typebits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (t == ~0u)
		t = vk_find_memory_try(*typebits, 0);
	if (t != ~0u)
		*typebits &= ~(1u<<t);
	return t;
}
static void VK_MemoryTook(uint32_t type, VkDeviceSize size, VkResult err)
{
	if (vk.memory_properties.memoryTypes[type].heapIndex == vk_mem.heap)
	{
		if (err == VK_SUCCESS)
			vk_mem.taken += size;
		else if (err == VK_ERROR_OUT_OF_DEVICE_MEMORY && size <= vk.memory_properties.memoryHeaps[vk_mem.heap].size)
			vk_mem.refused = Sys_DoubleTime();
	}
	else if (err == VK_SUCCESS && !vk_mem.onememory)
	{
		vk_mem.elsewhere++;
		vk_mem.elsewherebytes += size;
		vk_mem.status = 2;
	}
}
VkResult VK_AllocateGpuMemory(uint32_t typebits, VkMemoryAllocateInfo *ai, VkDeviceMemory *memory)
{
	VkResult err = VK_ERROR_OUT_OF_DEVICE_MEMORY;
	uint32_t t;
	*memory = VK_NULL_HANDLE;
	while ((t = VK_NextGpuMemory(&typebits)) != ~0u)
	{
		ai->memoryTypeIndex = t;
		err = vkAllocateMemory(vk.device, ai, vkallocationcb, memory);
		VK_MemoryTook(t, ai->allocationSize, err);
		if (err != VK_ERROR_OUT_OF_DEVICE_MEMORY && err != VK_ERROR_OUT_OF_HOST_MEMORY)
			break;
		*memory = VK_NULL_HANDLE;
	}
	return err;
}

qboolean VK_AllocatePoolMemory(uint32_t pooltype, VkDeviceSize memsize, VkDeviceSize poolalignment, vk_poolmem_t *mem)
{
	struct vk_mempool_s *p;
	VkDeviceSize pad;

	if (!vk_usememorypools.ival)
		return false;

//	if (memsize > 1024*1024*4)
//		return false;
	for (p = vk.mempools; p; p = p->next)
	{
		if (p->memtype == pooltype)
		{
			if (p->memoryoffset + poolalignment + memsize < p->memorysize)
				break;
		}
	}
	if (!p)
	{
		VkMemoryAllocateInfo poolai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		p = Z_Malloc(sizeof(*p));
		p->memorysize = poolai.allocationSize = 512*1024*1024;	//lets just allocate big...
		p->memtype = poolai.memoryTypeIndex = pooltype;

		if (VK_SUCCESS != vkAllocateMemory(vk.device, &poolai, vkallocationcb, &p->memory))
		{	//out of memory? oh well, a smaller dedicated allocation might still work.
			Z_Free(p);
			return false;
		}
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)p->memory, "VK_AllocatePoolMemory");
		p->next = vk.mempools;
		vk.mempools = p;
	}
	pad = ((p->memoryoffset+poolalignment-1)&~(poolalignment-1)) - p->memoryoffset;
	p->memoryoffset = (p->memoryoffset+poolalignment-1)&~(poolalignment-1);
	p->gaps += pad;
	mem->offset = p->memoryoffset;
	mem->size = memsize;	//FIXME: we have no way to deal with gaps due to alignment
	mem->memory = p->memory;
	mem->pool = p;

	p->memoryoffset += memsize;
	return true;
}
/*FTESurf Patch 2742: every model made four driver allocations (its vertices, its indices and a staging copy of each) and every
  texture two, and each is a trip into the kernel of 0.2 ms or more, one after another on the main thread: 1.1 s of
  surf_affliction's load.  The visible world's index buffer and decals pay it in play.  These now share 32 MB blocks, with a
  first-fit list of the free ranges, so what a map or a finished upload gives back is used again.  Buffers, images and
  staging never share a block (bufferImageGranularity); a big request, or one a block can't be had for, still gets its own
  allocation.  One empty block of a kind is kept.  Main thread only, as VK_FencedBegin.*/
#define VKBLOCK_SIZE	((VkDeviceSize)32*1024*1024)
static void VK_BlockFree(struct vk_mempool_s *p)
{
	struct vk_mempool_s **link;
	for (link = &vk.memblocks; *link; link = &(*link)->next)
		if (*link == p)
		{
			*link = p->next;
			break;
		}
	if (p->mapped)
		vkUnmapMemory(vk.device, p->memory);
	vkFreeMemory(vk.device, p->memory, vkallocationcb);
	Z_Free(p->freeranges);
	Z_Free(p);
}
static qboolean VK_BlockTake(struct vk_mempool_s *p, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *ofs)
{
	size_t i;
	for (i = 0; i < p->numfreeranges; i++)
	{
		struct vk_memrange_s *r = &p->freeranges[i];
		VkDeviceSize start = (r->ofs+align-1)&~(align-1), end = r->ofs+r->size, pre = start - r->ofs, post;
		if (start + size > end)
			continue;
		post = end - (start+size);
		*ofs = start;
		if (pre && post)
		{
			if (p->numfreeranges == p->maxfreeranges)
			{
				Z_ReallocElements((void**)&p->freeranges, &p->maxfreeranges, p->maxfreeranges*2, sizeof(*p->freeranges));
				r = &p->freeranges[i];
			}
			memmove(r+2, r+1, sizeof(*r)*(p->numfreeranges-(i+1)));
			p->numfreeranges++;
			r->size = pre;
			r++;
		}
		if (post)
		{
			r->ofs = start+size;
			r->size = post;
		}
		else if (pre)
			r->size = pre;
		else
		{
			p->numfreeranges--;
			memmove(r, r+1, sizeof(*r)*(p->numfreeranges-i));
		}
		return true;
	}
	return false;
}
qboolean VK_BlockAlloc(int block, uint32_t memtype, const VkMemoryRequirements *req, vk_poolmem_t *mem)
{
	struct vk_mempool_s *p;
	VkDeviceSize align = max(req->alignment, 256), size = (req->size+255)&~(VkDeviceSize)255, ofs;
	if (!vk_memblocks.ival || memtype == ~0u || !req->size || size > VKBLOCK_SIZE/((block == VKBLOCK_STAGING)?2:4))
		return false;
	for (p = vk.memblocks; p; p = p->next)
		if (p->block == block && p->memtype == memtype && VK_BlockTake(p, size, align, &ofs))
			break;
	if (!p)
	{
		VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		VkDeviceMemory memory;
		void *mapped = NULL;
		ai.allocationSize = VKBLOCK_SIZE;
		ai.memoryTypeIndex = memtype;
		if (vkAllocateMemory(vk.device, &ai, vkallocationcb, &memory) != VK_SUCCESS)
			return false;
		if (block != VKBLOCK_STAGING)
			VK_MemoryTook(memtype, VKBLOCK_SIZE, VK_SUCCESS);
		if (block == VKBLOCK_STAGING && vkMapMemory(vk.device, memory, 0, VKBLOCK_SIZE, 0, &mapped) != VK_SUCCESS)
		{
			vkFreeMemory(vk.device, memory, vkallocationcb);
			return false;
		}
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)memory, "VK_BlockAlloc");
		p = Z_Malloc(sizeof(*p));
		p->block = block;
		p->memtype = memtype;
		p->memory = memory;
		p->memorysize = VKBLOCK_SIZE;
		p->mapped = mapped;
		Z_ReallocElements((void**)&p->freeranges, &p->maxfreeranges, 32, sizeof(*p->freeranges));
		p->numfreeranges = 1;
		p->freeranges[0].ofs = 0;
		p->freeranges[0].size = VKBLOCK_SIZE;
		p->next = vk.memblocks;
		vk.memblocks = p;
		VK_BlockTake(p, size, align, &ofs);
	}
	mem->pool = p;
	mem->memory = p->memory;
	mem->offset = ofs;
	mem->size = size;
	return true;
}
static void VK_BlockRelease(vk_poolmem_t *mem)
{
	struct vk_mempool_s *p = mem->pool, *o;
	struct vk_memrange_s *r;
	size_t i;
	for (i = 0; i < p->numfreeranges && p->freeranges[i].ofs < mem->offset; i++)
		;
	if (i && p->freeranges[i-1].ofs+p->freeranges[i-1].size == mem->offset)
	{
		r = &p->freeranges[--i];
		r->size += mem->size;
	}
	else
	{
		if (p->numfreeranges == p->maxfreeranges)
			Z_ReallocElements((void**)&p->freeranges, &p->maxfreeranges, p->maxfreeranges*2, sizeof(*p->freeranges));
		r = &p->freeranges[i];
		memmove(r+1, r, sizeof(*r)*(p->numfreeranges-i));
		p->numfreeranges++;
		r->ofs = mem->offset;
		r->size = mem->size;
	}
	if (i+1 < p->numfreeranges && r->ofs+r->size == r[1].ofs)
	{
		r->size += r[1].size;
		p->numfreeranges--;
		memmove(r+1, r+2, sizeof(*r)*(p->numfreeranges-(i+1)));
	}
	if (p->freeranges[0].size == p->memorysize)
		for (o = vk.memblocks; o; o = o->next)
			if (o != p && o->block == p->block && o->memtype == p->memtype && o->numfreeranges && o->freeranges[0].size == o->memorysize)
			{
				VK_BlockFree(p);
				break;
			}
}
void VK_ReleasePoolMemory(vk_poolmem_t *mem)
{
	if (mem->pool && mem->pool->block)
	{
		VK_BlockRelease(mem);
		mem->pool = NULL;
		mem->memory = VK_NULL_HANDLE;
	}
	else if (mem->pool)
	{
		//FIXME: track power-of-two holes?
		mem->pool->gaps += mem->size;
		mem->pool = NULL;
		mem->memory = VK_NULL_HANDLE;
	}
	else if (mem->memory)
	{
		if (mem->target)
			vk_mem.targets -= min(vk_mem.targets, mem->size);
		vkFreeMemory(vk.device, mem->memory, vkallocationcb);
		mem->memory = VK_NULL_HANDLE;
	}
}


//does NOT bind.
//image memory is NOT expected to be host-visible. you'll get what vulkan gives you.
qboolean VK_AllocateImageMemory(VkImage image, qboolean dedicated, vk_poolmem_t *mem)
{
	uint32_t pooltype, types, tried = 0;
	const qboolean target = dedicated;	//as asked for: the driver may want a texture of its own too
	qboolean limited = false;
	VkMemoryRequirements2KHR mem_reqs2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2_KHR};

	if (!dedicated && vk.khr_get_memory_requirements2)
	{
		VkImageMemoryRequirementsInfo2KHR imri = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2_KHR};
		VkMemoryDedicatedRequirementsKHR mdr = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS_KHR};
		imri.image = image;
		if (vk.khr_dedicated_allocation)
			mem_reqs2.pNext = &mdr;	//chain the result struct
		vkGetImageMemoryRequirements2KHR(vk.device, &imri, &mem_reqs2);

		//and now we know if it should be dedicated or not.
		dedicated |= mdr.prefersDedicatedAllocation || mdr.requiresDedicatedAllocation;
	}
	else
		vkGetImageMemoryRequirements(vk.device, image, &mem_reqs2.memoryRequirements);

	mem->target = target;
	mem_reqs2.memoryRequirements.size = max(1,mem_reqs2.memoryRequirements.size);	//shouldn't really happen, but just in case...
	types = mem_reqs2.memoryRequirements.memoryTypeBits;
	if (!target && VK_MemoryLevel() >= 3)
	{	//FTESurf Patch 2927: the last of the video memory is for the frame
		uint32_t other = 0, i;
		for (i = 0; i < vk.memory_properties.memoryTypeCount; i++)
			if (vk.memory_properties.memoryTypes[i].heapIndex != vk_mem.heap)
				other |= 1u<<i;
		if (types & other)
		{
			types &= other;
			limited = true;
		}
	}
again:
	while ((pooltype = VK_NextGpuMemory(&types)) != ~0u)
	{
		VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		VkMemoryDedicatedAllocateInfoKHR khr_mdai = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR};
		VkResult err;

		tried |= 1u<<pooltype;
		if (!dedicated && (VK_BlockAlloc(VKBLOCK_IMAGE, pooltype, &mem_reqs2.memoryRequirements, mem) ||
			VK_AllocatePoolMemory(pooltype, mem_reqs2.memoryRequirements.size, mem_reqs2.memoryRequirements.alignment, mem)))
			return true;	//got a shared allocation.

		//make it dedicated one way or another.
		memAllocInfo.allocationSize = mem_reqs2.memoryRequirements.size;
		memAllocInfo.memoryTypeIndex = pooltype;
		if (vk.khr_dedicated_allocation)
		{
			khr_mdai.image = image;
			khr_mdai.pNext = memAllocInfo.pNext;
			memAllocInfo.pNext = &khr_mdai;
		}

		mem->pool = NULL;
		mem->offset = 0;
		mem->size = mem_reqs2.memoryRequirements.size;
		mem->memory = VK_NULL_HANDLE;

		err = vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &mem->memory);
		VK_MemoryTook(pooltype, mem->size, err);
		if (err == VK_SUCCESS)
		{
			if (target)
				vk_mem.targets += mem->size;
			DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)mem->memory, "VK_AllocateImageMemory");
			return true;
		}
		mem->memory = VK_NULL_HANDLE;
		if (err != VK_ERROR_OUT_OF_DEVICE_MEMORY && err != VK_ERROR_OUT_OF_HOST_MEMORY)
			return false;
	}
	if (limited)
	{	//the computer's memory was full: the card's last, then. Once: both may be (Patch 2960)
		limited = false;
		types = mem_reqs2.memoryRequirements.memoryTypeBits & ~tried;
		goto again;
	}
	return false;
}
qboolean VK_AllocateBindImageMemory(vk_image_t *image, qboolean dedicated)
{
	if (VK_AllocateImageMemory(image->image, dedicated, &image->mem))
	{
		VkAssert(vkBindImageMemory(vk.device, image->image, image->mem.memory, image->mem.offset));
		return true;
	}
	return false;	//out of memory?
}
void VK_AllocateTargetMemory(vk_image_t *image)
{	//FTESurf Patch 2927: drawing into an image without memory faults the card
	if (!VK_AllocateBindImageMemory(image, true))
		Sys_Error("Out of memory: neither the graphics card nor the computer has room for the picture. Close other programs, or start with a lower resolution or less anti-aliasing.");
}


vk_image_t VK_CreateTexture2DArray(uint32_t width, uint32_t height, uint32_t layers, uint32_t mips, uploadfmt_t encoding, unsigned int type, VkImageUsageFlags extrausage, const char *debugname)
{
	vk_image_t ret;
	VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkFormat format = VK_FORMAT_UNDEFINED;
#ifdef VK_EXT_astc_decode_mode
	VkImageViewASTCDecodeModeEXT astcmode;
#endif

	ret.width = width;
	ret.height = height;
	ret.layers = layers;
	ret.mipcount = mips;
	ret.encoding = encoding;
	ret.type = type;
	ret.layout = VK_IMAGE_LAYOUT_UNDEFINED;

	//vulkan expresses packed formats in terms of native endian (if big-endian, then everything makes sense), non-packed formats are expressed in byte order (consistent with big-endian).
	//PTI formats are less well-defined...
	if ((int)encoding < 0) 
		format = -(int)encoding;
	else switch(encoding)
	{
	//16bit formats.
	case PTI_RGB565:			format = VK_FORMAT_R5G6B5_UNORM_PACK16;			break;
	case PTI_RGBA4444:			format = VK_FORMAT_R4G4B4A4_UNORM_PACK16;		break;
	case PTI_ARGB4444:			/*format = VK_FORMAT_A4R4G4B4_UNORM_PACK16;*/	break;
	case PTI_RGBA5551:			format = VK_FORMAT_R5G5B5A1_UNORM_PACK16;		break;
	case PTI_ARGB1555:			format = VK_FORMAT_A1R5G5B5_UNORM_PACK16;		break;
	case PTI_R16:				format = VK_FORMAT_R16_UNORM;					break;
	case PTI_RGBA16:			format = VK_FORMAT_R16G16B16A16_UNORM;			break;
	//float formats
	case PTI_R16F:				format = VK_FORMAT_R16_SFLOAT;					break;
	case PTI_R32F:				format = VK_FORMAT_R32_SFLOAT;					break;
	case PTI_RGBA16F:			format = VK_FORMAT_R16G16B16A16_SFLOAT;			break;
	case PTI_RGBA32F:			format = VK_FORMAT_R32G32B32A32_SFLOAT;			break;
	//weird formats
	case PTI_P8:
	case PTI_R8:				format = VK_FORMAT_R8_UNORM;					break;
	case PTI_RG8:				format = VK_FORMAT_R8G8_UNORM;					break;
	case PTI_R8_SNORM:			format = VK_FORMAT_R8_SNORM;					break;
	case PTI_RG8_SNORM:			format = VK_FORMAT_R8G8_SNORM;					break;
	case PTI_A2BGR10:			format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;	break;
	case PTI_E5BGR9:			format = VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;		break;
	case PTI_B10G11R11F:		format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;		break;
	//swizzled/legacy formats
	case PTI_L8:				format = VK_FORMAT_R8_UNORM;					break;
	case PTI_L8A8:				format = VK_FORMAT_R8G8_UNORM;					break;
	case PTI_L8_SRGB:			format = VK_FORMAT_R8_SRGB;						break;
	case PTI_L8A8_SRGB:			/*unsupportable*/								break;
	//compressed formats
	case PTI_BC1_RGB:			format = VK_FORMAT_BC1_RGB_UNORM_BLOCK;			break;
	case PTI_BC1_RGB_SRGB:		format = VK_FORMAT_BC1_RGB_SRGB_BLOCK;			break;
	case PTI_BC1_RGBA:			format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;		break;
	case PTI_BC1_RGBA_SRGB:		format = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;			break;
	case PTI_BC2_RGBA:			format = VK_FORMAT_BC2_UNORM_BLOCK;				break;
	case PTI_BC2_RGBA_SRGB:		format = VK_FORMAT_BC2_SRGB_BLOCK;				break;
	case PTI_BC3_RGBA:			format = VK_FORMAT_BC3_UNORM_BLOCK;				break;
	case PTI_BC3_RGBA_SRGB:		format = VK_FORMAT_BC3_SRGB_BLOCK;				break;
	case PTI_BC4_R:				format = VK_FORMAT_BC4_UNORM_BLOCK;				break;
	case PTI_BC4_R_SNORM:		format = VK_FORMAT_BC4_SNORM_BLOCK;				break;
	case PTI_BC5_RG:			format = VK_FORMAT_BC5_UNORM_BLOCK;				break;
	case PTI_BC5_RG_SNORM:		format = VK_FORMAT_BC5_SNORM_BLOCK;				break;
	case PTI_BC6_RGB_UFLOAT:	format = VK_FORMAT_BC6H_UFLOAT_BLOCK;			break;
	case PTI_BC6_RGB_SFLOAT:	format = VK_FORMAT_BC6H_SFLOAT_BLOCK;			break;
	case PTI_BC7_RGBA:			format = VK_FORMAT_BC7_UNORM_BLOCK;				break;
	case PTI_BC7_RGBA_SRGB:		format = VK_FORMAT_BC7_SRGB_BLOCK;				break;
	case PTI_ETC1_RGB8:			format = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;		break;	//vulkan doesn't support etc1, but etc2 is a superset so its all okay.
	case PTI_ETC2_RGB8:			format = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;		break;
	case PTI_ETC2_RGB8_SRGB:	format = VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK;		break;
	case PTI_ETC2_RGB8A1:		format = VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK;	break;
	case PTI_ETC2_RGB8A1_SRGB:	format = VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK;	break;
	case PTI_ETC2_RGB8A8:		format = VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;	break;
	case PTI_ETC2_RGB8A8_SRGB:	format = VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK;	break;
	case PTI_EAC_R11:			format = VK_FORMAT_EAC_R11_UNORM_BLOCK;			break;
	case PTI_EAC_R11_SNORM:		format = VK_FORMAT_EAC_R11_SNORM_BLOCK;			break;
	case PTI_EAC_RG11:			format = VK_FORMAT_EAC_R11G11_UNORM_BLOCK;		break;
	case PTI_EAC_RG11_SNORM:	format = VK_FORMAT_EAC_R11G11_SNORM_BLOCK;		break;

	case PTI_ASTC_4X4_LDR:		format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;		break;
	case PTI_ASTC_4X4_SRGB:		format = VK_FORMAT_ASTC_4x4_SRGB_BLOCK;			break;
	case PTI_ASTC_5X4_LDR:		format = VK_FORMAT_ASTC_5x4_UNORM_BLOCK;		break;
	case PTI_ASTC_5X4_SRGB:		format = VK_FORMAT_ASTC_5x4_SRGB_BLOCK;			break;
	case PTI_ASTC_5X5_LDR:		format = VK_FORMAT_ASTC_5x5_UNORM_BLOCK;		break;
	case PTI_ASTC_5X5_SRGB:		format = VK_FORMAT_ASTC_5x5_SRGB_BLOCK;			break;
	case PTI_ASTC_6X5_LDR:		format = VK_FORMAT_ASTC_6x5_UNORM_BLOCK;		break;
	case PTI_ASTC_6X5_SRGB:		format = VK_FORMAT_ASTC_6x5_SRGB_BLOCK;			break;
	case PTI_ASTC_6X6_LDR:		format = VK_FORMAT_ASTC_6x6_UNORM_BLOCK;		break;
	case PTI_ASTC_6X6_SRGB:		format = VK_FORMAT_ASTC_6x6_SRGB_BLOCK;			break;
	case PTI_ASTC_8X5_LDR:		format = VK_FORMAT_ASTC_8x5_UNORM_BLOCK;		break;
	case PTI_ASTC_8X5_SRGB:		format = VK_FORMAT_ASTC_8x5_SRGB_BLOCK;			break;
	case PTI_ASTC_8X6_LDR:		format = VK_FORMAT_ASTC_8x6_UNORM_BLOCK;		break;
	case PTI_ASTC_8X6_SRGB:		format = VK_FORMAT_ASTC_8x6_SRGB_BLOCK;			break;
	case PTI_ASTC_8X8_LDR:		format = VK_FORMAT_ASTC_8x8_UNORM_BLOCK;		break;
	case PTI_ASTC_8X8_SRGB:		format = VK_FORMAT_ASTC_8x8_SRGB_BLOCK;			break;
	case PTI_ASTC_10X5_LDR:		format = VK_FORMAT_ASTC_10x5_UNORM_BLOCK;		break;
	case PTI_ASTC_10X5_SRGB:	format = VK_FORMAT_ASTC_10x5_SRGB_BLOCK;		break;
	case PTI_ASTC_10X6_LDR:		format = VK_FORMAT_ASTC_10x6_UNORM_BLOCK;		break;
	case PTI_ASTC_10X6_SRGB:	format = VK_FORMAT_ASTC_10x6_SRGB_BLOCK;		break;
	case PTI_ASTC_10X8_LDR:		format = VK_FORMAT_ASTC_10x8_UNORM_BLOCK;		break;
	case PTI_ASTC_10X8_SRGB:	format = VK_FORMAT_ASTC_10x8_SRGB_BLOCK;		break;
	case PTI_ASTC_10X10_LDR:	format = VK_FORMAT_ASTC_10x10_UNORM_BLOCK;		break;
	case PTI_ASTC_10X10_SRGB:	format = VK_FORMAT_ASTC_10x10_SRGB_BLOCK;		break;
	case PTI_ASTC_12X10_LDR:	format = VK_FORMAT_ASTC_12x10_UNORM_BLOCK;		break;
	case PTI_ASTC_12X10_SRGB:	format = VK_FORMAT_ASTC_12x10_SRGB_BLOCK;		break;
	case PTI_ASTC_12X12_LDR:	format = VK_FORMAT_ASTC_12x12_UNORM_BLOCK;		break;
	case PTI_ASTC_12X12_SRGB:	format = VK_FORMAT_ASTC_12x12_SRGB_BLOCK;		break;
#ifdef VK_EXT_texture_compression_astc_hdr
	case PTI_ASTC_4X4_HDR:		format = VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_5X4_HDR:		format = VK_FORMAT_ASTC_5x4_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_5X5_HDR:		format = VK_FORMAT_ASTC_5x5_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_6X5_HDR:		format = VK_FORMAT_ASTC_6x5_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_6X6_HDR:		format = VK_FORMAT_ASTC_6x6_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_8X5_HDR:		format = VK_FORMAT_ASTC_8x5_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_8X6_HDR:		format = VK_FORMAT_ASTC_8x6_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_8X8_HDR:		format = VK_FORMAT_ASTC_8x8_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_10X5_HDR:		format = VK_FORMAT_ASTC_10x5_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_10X6_HDR:		format = VK_FORMAT_ASTC_10x6_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_10X8_HDR:		format = VK_FORMAT_ASTC_10x8_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_10X10_HDR:	format = VK_FORMAT_ASTC_10x10_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_12X10_HDR:	format = VK_FORMAT_ASTC_12x10_SFLOAT_BLOCK_EXT;	break;
	case PTI_ASTC_12X12_HDR:	format = VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK_EXT;	break;
#else	//better than crashing.
	case PTI_ASTC_4X4_HDR:		format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;	break;
	case PTI_ASTC_5X4_HDR:		format = VK_FORMAT_ASTC_5x4_UNORM_BLOCK;	break;
	case PTI_ASTC_5X5_HDR:		format = VK_FORMAT_ASTC_5x5_UNORM_BLOCK;	break;
	case PTI_ASTC_6X5_HDR:		format = VK_FORMAT_ASTC_6x5_UNORM_BLOCK;	break;
	case PTI_ASTC_6X6_HDR:		format = VK_FORMAT_ASTC_6x6_UNORM_BLOCK;	break;
	case PTI_ASTC_8X5_HDR:		format = VK_FORMAT_ASTC_8x5_UNORM_BLOCK;	break;
	case PTI_ASTC_8X6_HDR:		format = VK_FORMAT_ASTC_8x6_UNORM_BLOCK;	break;
	case PTI_ASTC_8X8_HDR:		format = VK_FORMAT_ASTC_8x8_UNORM_BLOCK;	break;
	case PTI_ASTC_10X5_HDR:		format = VK_FORMAT_ASTC_10x5_UNORM_BLOCK;	break;
	case PTI_ASTC_10X6_HDR:		format = VK_FORMAT_ASTC_10x6_UNORM_BLOCK;	break;
	case PTI_ASTC_10X8_HDR:		format = VK_FORMAT_ASTC_10x8_UNORM_BLOCK;	break;
	case PTI_ASTC_10X10_HDR:	format = VK_FORMAT_ASTC_10x10_UNORM_BLOCK;	break;
	case PTI_ASTC_12X10_HDR:	format = VK_FORMAT_ASTC_12x10_UNORM_BLOCK;	break;
	case PTI_ASTC_12X12_HDR:	format = VK_FORMAT_ASTC_12x12_UNORM_BLOCK;	break;
#endif

#ifdef ASTC3D
	case PTI_ASTC_3X3X3_HDR:	//vulkan doesn't support these for some reason
	case PTI_ASTC_4X3X3_HDR:
	case PTI_ASTC_4X4X3_HDR:
	case PTI_ASTC_4X4X4_HDR:
	case PTI_ASTC_5X4X4_HDR:
	case PTI_ASTC_5X5X4_HDR:
	case PTI_ASTC_5X5X5_HDR:
	case PTI_ASTC_6X5X5_HDR:
	case PTI_ASTC_6X6X5_HDR:
	case PTI_ASTC_6X6X6_HDR:
	case PTI_ASTC_3X3X3_LDR:
	case PTI_ASTC_4X3X3_LDR:
	case PTI_ASTC_4X4X3_LDR:
	case PTI_ASTC_4X4X4_LDR:
	case PTI_ASTC_5X4X4_LDR:
	case PTI_ASTC_5X5X4_LDR:
	case PTI_ASTC_5X5X5_LDR:
	case PTI_ASTC_6X5X5_LDR:
	case PTI_ASTC_6X6X5_LDR:
	case PTI_ASTC_6X6X6_LDR:
	case PTI_ASTC_3X3X3_SRGB:
	case PTI_ASTC_4X3X3_SRGB:
	case PTI_ASTC_4X4X3_SRGB:
	case PTI_ASTC_4X4X4_SRGB:
	case PTI_ASTC_5X4X4_SRGB:
	case PTI_ASTC_5X5X4_SRGB:
	case PTI_ASTC_5X5X5_SRGB:
	case PTI_ASTC_6X5X5_SRGB:
	case PTI_ASTC_6X6X5_SRGB:
	case PTI_ASTC_6X6X6_SRGB:	break;
#endif

	//depth formats
	case PTI_DEPTH16:			format = VK_FORMAT_D16_UNORM;					break;
	case PTI_DEPTH24:			format = VK_FORMAT_X8_D24_UNORM_PACK32;			break;
	case PTI_DEPTH32:			format = VK_FORMAT_D32_SFLOAT;					break;
	case PTI_DEPTH24_8:			format = VK_FORMAT_D24_UNORM_S8_UINT;			break;
	//srgb formats
	case PTI_BGRA8_SRGB:
	case PTI_BGRX8_SRGB:		format = VK_FORMAT_B8G8R8A8_SRGB;				break;
	case PTI_RGBA8_SRGB:
	case PTI_RGBX8_SRGB:		format = VK_FORMAT_R8G8B8A8_SRGB;				break;
	//standard formats
	case PTI_BGRA8:
	case PTI_BGRX8:				format = VK_FORMAT_B8G8R8A8_UNORM;				break;
	case PTI_RGBA8:
	case PTI_RGBX8:				format = VK_FORMAT_R8G8B8A8_UNORM;				break;
	//misaligned formats
	case PTI_RGB8:				format = VK_FORMAT_R8G8B8_UNORM;				break;
	case PTI_BGR8:				format = VK_FORMAT_B8G8R8_UNORM;				break;
	case PTI_RGB32F:			format = VK_FORMAT_R32G32B32_SFLOAT;			break;

	case PTI_RGB8_SRGB:			format = VK_FORMAT_R8G8B8_SRGB;					break;
	case PTI_BGR8_SRGB:			format = VK_FORMAT_B8G8R8_SRGB;					break;

	//unsupported 'formats'
	case PTI_MAX:
#ifdef FTE_TARGET_WEB
	case PTI_WHOLEFILE:
#endif
	case PTI_EMULATED:
		break;
	}
	if (format == VK_FORMAT_UNDEFINED)	//no default case means warnings for unsupported formats above.
		Sys_Error("VK_CreateTexture2DArray: Unsupported image encoding: %u(%s)\n", encoding, Image_FormatName(encoding));

	ici.flags = (ret.type==PTI_CUBE)?VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT:0;
	ici.imageType = type == PTI_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent.width = width;
	ici.extent.height = height;
	ici.extent.depth = type == PTI_3D ? layers : 1;
	ici.mipLevels = mips;
	ici.arrayLayers = type == PTI_3D ? 1 : layers;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	// Both the texture upload and scene-copy callers transfer data into this image.
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | extrausage;
	ret.vkformat = format;
	ret.usage = ici.usage;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.queueFamilyIndexCount = 0;
	ici.pQueueFamilyIndices = NULL;
	ici.initialLayout = ret.layout;

	VkAssert(vkCreateImage(vk.device, &ici, vkallocationcb, &ret.image));
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)ret.image, debugname);

	ret.view = VK_NULL_HANDLE;
	ret.sampler = VK_NULL_HANDLE;

	if (!VK_AllocateBindImageMemory(&ret, false))
		return ret;	//oom?


	viewInfo.flags = 0;
	viewInfo.image = ret.image;
	switch(ret.type)
	{
	default:
		return ret;
	case PTI_CUBE:
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
		break;
	case PTI_2D:
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		break;
	case PTI_2D_ARRAY:
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		break;
	case PTI_3D:
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
		break;
	}
	viewInfo.format = format;
	switch(encoding)
	{
	//formats that explicitly drop the alpha
	case PTI_BC1_RGB:
	case PTI_BC1_RGB_SRGB:
	case PTI_RGBX8:
	case PTI_RGBX8_SRGB:
	case PTI_BGRX8:
	case PTI_BGRX8_SRGB:
		viewInfo.components.r = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.g = VK_COMPONENT_SWIZZLE_G;
		viewInfo.components.b = VK_COMPONENT_SWIZZLE_B;
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_ONE;
		break;
	case PTI_L8:		//must be an R8 texture
	case PTI_L8_SRGB:	//must be an R8 texture
		viewInfo.components.r = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.g = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.b = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_ONE;
		break;
	case PTI_L8A8:	//must be an RG8 texture
		viewInfo.components.r = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.g = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.b = VK_COMPONENT_SWIZZLE_R;
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_G;
		break;
	default:
		viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
		break;

#ifdef VK_EXT_astc_decode_mode
	case PTI_ASTC_4X4_LDR:	//set these to use rgba8 decoding, because we know they're not hdr and the format is basically 8bit anyway.
	case PTI_ASTC_5X4_LDR:	//we do NOT do this for the hdr, as that would cause data loss.
	case PTI_ASTC_5X5_LDR:	//we do NOT do this for sRGB because its pointless.
	case PTI_ASTC_6X5_LDR:
	case PTI_ASTC_6X6_LDR:
	case PTI_ASTC_8X5_LDR:
	case PTI_ASTC_8X6_LDR:
	case PTI_ASTC_8X8_LDR:
	case PTI_ASTC_10X5_LDR:
	case PTI_ASTC_10X6_LDR:
	case PTI_ASTC_10X8_LDR:
	case PTI_ASTC_10X10_LDR:
	case PTI_ASTC_12X10_LDR:
	case PTI_ASTC_12X12_LDR:
		viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
		viewInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
		if (vk.ext_astc_decode_mode)
		{
			astcmode.pNext = viewInfo.pNext;
			astcmode.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT;
			astcmode.decodeMode = VK_FORMAT_R8G8B8A8_UNORM;
			viewInfo.pNext = &astcmode;
		}
		break;
#endif
	}
	viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewInfo.subresourceRange.baseMipLevel = 0;
	viewInfo.subresourceRange.levelCount = mips;
	viewInfo.subresourceRange.baseArrayLayer = 0;
	viewInfo.subresourceRange.layerCount = ici.arrayLayers;
	if (vkCreateImageView(vk.device, &viewInfo, NULL, &ret.view) != VK_SUCCESS)
		ret.view = VK_NULL_HANDLE;

	return ret;
}
void set_image_layout(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspectMask, 
		VkImageLayout old_image_layout, VkAccessFlags srcaccess, VkPipelineStageFlagBits srcstagemask,
	       	VkImageLayout new_image_layout, VkAccessFlags dstaccess, VkPipelineStageFlagBits dststagemask)
{
	//images have weird layout representations.
	//we need to use a side-effect of memory barriers in order to convert from one layout to another, so that we can actually use the image.
	VkImageMemoryBarrier imgbarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	imgbarrier.pNext = NULL;
	imgbarrier.srcAccessMask = srcaccess;
	imgbarrier.dstAccessMask = dstaccess;
	imgbarrier.oldLayout = old_image_layout;
	imgbarrier.newLayout = new_image_layout;
	imgbarrier.image = image;
	imgbarrier.subresourceRange.aspectMask = aspectMask;
	imgbarrier.subresourceRange.baseMipLevel = 0;
	imgbarrier.subresourceRange.levelCount = 1;
	imgbarrier.subresourceRange.baseArrayLayer = 0;
	imgbarrier.subresourceRange.layerCount = 1;
	imgbarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	imgbarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
/*
	if (new_image_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)	// Make sure anything that was copying from this image has completed
		imgbarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	else if (new_image_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)	// Make sure anything that was copying from this image has completed
		imgbarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	else if (new_image_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
		imgbarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	else if (new_image_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
		imgbarrier.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	else if (new_image_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) // Make sure any Copy or CPU writes to image are flushed 
		imgbarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;

	if (old_image_layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
		imgbarrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
	else if (old_image_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
		imgbarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	else if (old_image_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
		imgbarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
*/
	vkCmdPipelineBarrier(cmd, srcstagemask, dststagemask, 0, 0, NULL, 0, NULL, 1, &imgbarrier);
}

// Uploads (including the rolling snow mask) can submit hundreds of times
// per second. Avoid creating and destroying a driver fence on every copy.
// Only the render thread touches this stack. A fence is returned signalled,
// after its work has left the completion queue; never wait for a free slot.
static VkFence vk_idleuploadfences[16];
static unsigned int vk_numidleuploadfences;

static VkFence VK_TakeUploadFence(void)
{
	VkFence fence;
	VkResult result;
	if (vk_numidleuploadfences)
	{
		fence = vk_idleuploadfences[--vk_numidleuploadfences];
		result = vkResetFences(vk.device, 1, &fence);
		if (result != VK_SUCCESS)
			Sys_Error("Vulkan upload fence reset: %s", VK_VKErrorToString(result));
	}
	else
	{
		VkFenceCreateInfo info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		result = vkCreateFence(vk.device, &info, vkallocationcb, &fence);
		if (result != VK_SUCCESS)
			Sys_Error("Vulkan upload fence creation: %s", VK_VKErrorToString(result));
	}
	return fence;
}

static void VK_FreeUploadFences(void)
{
	while (vk_numidleuploadfences)
		vkDestroyFence(vk.device, vk_idleuploadfences[--vk_numidleuploadfences], vkallocationcb);
}

/*FTESurf Patch 3013: uploads go to the card in groups. Each texture, mesh and block of streamed data had a command buffer, a
  fence and a vkQueueSubmit of its own: thousands in a map load, dozens in a frame with new things in sight. Now VK_FencedBegin
  hands out one open command buffer to all of them, and it goes off
  - ahead of anything else that is submitted (VK_Submit_Work), so the card sees the same order as before,
  - once it holds VK_UPLOADS_COUNT uploads or VK_UPLOADS_BYTES of them, so the card starts early and memory comes back,
  - before anybody asks whether an upload is done (VK_FencedCheck).
  Each upload brings its own barriers, which work inside one command buffer as they did between two. Main thread only.*/
#define VK_UPLOADS_COUNT 64
#define VK_UPLOADS_BYTES (16u*1024*1024)
struct vk_uploadgroup
{
	struct vk_fencework w;	//its command buffer is the uploads'
	struct vk_fencework *items, **link;
};
static struct
{
	struct vk_uploadgroup *open;
	unsigned int recording;	//begun and not yet handed over
	unsigned int count;
	size_t bytes;
	unsigned int uploads, groups;	//VK_UploadCensus
} vk_uploads;
static void VK_UploadGroupDone(void *work)
{
	struct vk_uploadgroup *g = work;
	struct vk_fencework *w;
	while ((w = g->items))
	{
		g->items = w->next;
		if (w->Passed)
			w->Passed(w);
		Z_Free(w);
	}
}
void VK_UploadFlush(void)
{
	struct vk_uploadgroup *g = vk_uploads.open;
	if (!g || vk_uploads.recording)
		return;
	vk_uploads.open = NULL;	//first: VK_Submit_Work comes here again
	vk_uploads.count = vk_uploads.bytes = 0;
	vk_uploads.groups++;
	VkAssert(vkEndCommandBuffer(g->w.cbuf));
	g->w.fence = VK_TakeUploadFence();
	VK_Submit_Work(g->w.cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, g->w.fence, NULL, &g->w);
}

void VK_FencedCheck(void)
{
	VK_UploadFlush();
	while(vk.fencework)
	{
		VkResult err;
		Sys_LockConditional(vk.submitcondition);
		err = vkGetFenceStatus(vk.device, vk.fencework->fence);
		if (err == VK_SUCCESS || err == VK_ERROR_DEVICE_LOST || vk_fencesidle)	//a lost card has nothing in flight
		{
			struct vk_fencework *w;
			w = vk.fencework;
			vk.fencework = w->next;
			if (!vk.fencework)
				vk.fencework_last = NULL;
			Sys_UnlockConditional(vk.submitcondition);
			if (err == VK_ERROR_DEVICE_LOST)
				VK_DeviceLost("fence", err);	//before the callback: what it would read was never written

			if (w->Passed)
				w->Passed(w);
			// VK_FencedBegin owns a one-shot command buffer. Presented
			// frames have no such buffer and keep their own finished fence.
			if (w->cbuf)
			{
				vkFreeCommandBuffers(vk.device, vk.cmdpool, 1, &w->cbuf);
				if (w->fence && vk_numidleuploadfences < countof(vk_idleuploadfences))
				{
					vk_idleuploadfences[vk_numidleuploadfences++] = w->fence;
					w->fence = VK_NULL_HANDLE;
				}
			}
			if (w->fence)
				vkDestroyFence(vk.device, w->fence, vkallocationcb);
			Z_Free(w);
			continue;
		}
		Sys_UnlockConditional(vk.submitcondition);
		break;
	}
}
//allocate and begin a commandbuffer so we can do the copies
void *VK_FencedBegin(void (*passed)(void *work), size_t worksize)
{
	struct vk_fencework *w = BZ_Malloc(worksize?worksize:sizeof(*w));
	struct vk_uploadgroup *g = vk_uploads.open;

	VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	VkCommandBufferInheritanceInfo cmdinh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
	VkCommandBufferBeginInfo cmdinf = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	if (!g)
	{	//FTESurf Patch 3013
		g = vk_uploads.open = Z_Malloc(sizeof(*g));
		g->link = &g->items;
		g->w.Passed = VK_UploadGroupDone;
		cbai.commandPool = vk.cmdpool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		VkAssert(vkAllocateCommandBuffers(vk.device, &cbai, &g->w.cbuf));
		DebugSetName(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)g->w.cbuf, "VK_FencedBegin");
		cmdinf.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		cmdinf.pInheritanceInfo = &cmdinh;
		VkAssert(vkBeginCommandBuffer(g->w.cbuf, &cmdinf));
		VK_CardMark(g->w.cbuf, "uploads");
	}
	vk_uploads.recording++;

	w->cbuf = g->w.cbuf;
	w->fence = VK_NULL_HANDLE;
	w->Passed = passed;
	w->next = NULL;

	return w;
}
//hand an upload over: its group goes to the card, with a fence so we know when its complete. this is not within the context of any frame, so make sure any textures are safe to rewrite early...
//completion can be signalled before the current frame finishes, so watch out for that too.
static struct vk_uploadgroup *VK_UploadAdd(struct vk_fencework *w)
{
	struct vk_uploadgroup *g = vk_uploads.open;
	*g->link = w;
	g->link = &w->next;
	vk_uploads.recording--;
	vk_uploads.uploads++;
	return g;
}
void VK_UploadSize(size_t bytes)
{	//what the upload being recorded keeps in memory until it is done
	vk_uploads.bytes += bytes;
}
void VK_FencedSubmit(void *work)
{
	VK_UploadAdd(work);
	if (++vk_uploads.count >= VK_UPLOADS_COUNT || vk_uploads.bytes >= VK_UPLOADS_BYTES || !vk_upload_groups.ival)
		VK_FencedCheck();	//and see if we can release anything yet
}

void VK_FencedSync(void *work)
{
	struct vk_uploadgroup *g = VK_UploadAdd(work);
	VK_UploadFlush();	//the group is freed in VK_FencedCheck, not before

#ifdef MULTITHREAD
	//okay, this is crazy, but it ensures that the work was submitted BEFORE the WaitForFence call.
	//we should probably come up with a better sync method.
	if (vk.submitthread)
	{
		qboolean nnsc = vk.neednewswapchain;
		vk.neednewswapchain = true;
		Sys_LockConditional(vk.submitcondition);	//annoying, but required for it to be reliable with respect to other things.
		Sys_ConditionSignal(vk.submitcondition);
		Sys_UnlockConditional(vk.submitcondition);
		VK_JoinSubmitThread();

		while (vk.work)
		{
			Sys_LockConditional(vk.submitcondition);
			VK_Submit_DoWork();
			Sys_UnlockConditional(vk.submitcondition);
		}

		//we know all work is synced now...

		vk.neednewswapchain = nnsc || vk.acquireowed;
		vk.submitthread = Sys_CreateThread("vksubmission", VK_Submit_Thread, NULL, THREADP_HIGHEST, 0);
	}
#endif

	//fixme: waiting for the fence while it may still be getting created by the worker is unsafe.
	VkAssert(vkWaitForFences(vk.device, 1, &g->w.fence, VK_FALSE, UINT64_MAX));
}

//called to schedule the release of a resource that may be referenced by an active command buffer.
//the command buffer in question may even have not yet been submitted yet.
void *VK_AtFrameEnd(void (*frameended)(void *work), void *workdata, size_t worksize)
{
	struct vk_frameend *w = Z_Malloc(sizeof(*w) + worksize);

	w->FrameEnded = frameended;
	w->next = vk.frameendjobs;
	vk.frameendjobs = w;

	if (workdata)
		memcpy(w+1, workdata, worksize);

	return w+1;
}

// A rolling snow mask can change every frame. Keep up to four small coherent
// mappings, including those still in flight. Only VK_FencedCheck's completion
// callback can return a slot, never the submission thread or the frame end.
#define VK_SMALL_TEXTURE_UPLOAD (64u * 1024u)
// Live atlas updates (e.g. a 1024x1024 RGBA font plane) otherwise pay
// create/allocate/map/free on every glyph miss. Never evict a mask for one.
#define VK_ATLAS_TEXTURE_UPLOAD (4u * 1024u * 1024u)
struct texturestage
{
	VkBuffer buffer;
	VkDeviceMemory memory;
	VkDeviceSize capacity;
	void *mapped;
	vk_poolmem_t block;	//FTESurf Patch 2742: or in here (memory is then its)
};
struct stagepool
{
	struct texturestage idle[4];
	unsigned int available, allocated;
};
static struct stagepool mask_stages, atlas_stages;
static unsigned int atlas_requests, atlas_hits;

void VK_UploadCensus(void)
{
	Con_Printf("  uploads: %u in %u groups\n", vk_uploads.uploads, vk_uploads.groups);
	vk_uploads.uploads = vk_uploads.groups = 0;
	Con_Printf("  4 MiB atlas updates: %u requests, %u reused, %u slots allocated\n",
		atlas_requests, atlas_hits, atlas_stages.allocated);
	atlas_requests = atlas_hits = 0;
}

struct texturefence
{
	struct vk_fencework w;
	struct texturestage stage;
};

static void VK_FreeTextureStage(struct texturestage *s)
{
	if (s->mapped)
		vkUnmapMemory(vk.device, s->memory);
	vkDestroyBuffer(vk.device, s->buffer, vkallocationcb);
	if (s->block.pool)
		VK_ReleasePoolMemory(&s->block);
	else
		vkFreeMemory(vk.device, s->memory, vkallocationcb);
}

static void VK_TextureLoaded(void *ctx)
{
	struct texturefence *w = ctx;
	if (w->stage.mapped)
	{
		struct stagepool *pool = w->stage.capacity == VK_ATLAS_TEXTURE_UPLOAD ? &atlas_stages : &mask_stages;
		pool->idle[pool->available++] = w->stage;
	}
	else
		VK_FreeTextureStage(&w->stage);
}

static void VK_FreeStagePool(struct stagepool *pool)
{
	while (pool->available)
		VK_FreeTextureStage(&pool->idle[--pool->available]);
	pool->allocated = 0;
}

static void VK_FreeTextureStages(void)
{
	VK_FreeStagePool(&mask_stages);
	VK_FreeStagePool(&atlas_stages);
	atlas_requests = atlas_hits = 0;
}

static qboolean VK_TextureStage(struct texturestage *s, const VkBufferCreateInfo *bci, qboolean reuse, void **data)
{
	VkMemoryRequirements req;
	VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	const qboolean atlas = bci->size == VK_ATLAS_TEXTURE_UPLOAD;
	struct stagepool *pool = atlas ? &atlas_stages : &mask_stages;
	const unsigned int limit = atlas ? 2 : countof(pool->idle);
	unsigned int i;
	reuse = reuse && (atlas || bci->size <= VK_SMALL_TEXTURE_UPLOAD);
	if (reuse)
	{
		if (atlas)
			atlas_requests++;
		for (i = 0; i < pool->available; i++)
			if (pool->idle[i].capacity >= bci->size)
			{
				if (atlas)
					atlas_hits++;
				*s = pool->idle[i];
				pool->idle[i] = pool->idle[--pool->available];
				*data = s->mapped;
				return true;
			}
	}

	// Don't wait for a busy slot. As with mesh staging, require coherent
	// memory: unmapping a non-coherent allocation wouldn't flush the copy.
	if (vkCreateBuffer(vk.device, bci, vkallocationcb, &s->buffer) != VK_SUCCESS)
		return false;
	vkGetBufferMemoryRequirements(vk.device, s->buffer, &req);
	alloc.allocationSize = req.size;
	alloc.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	s->block.pool = NULL;
	if (!reuse && VK_BlockAlloc(VKBLOCK_STAGING, alloc.memoryTypeIndex, &req, &s->block))
	{
		s->memory = s->block.memory;
		s->mapped = NULL;
		s->capacity = bci->size;
		if (vkBindBufferMemory(vk.device, s->buffer, s->memory, s->block.offset) != VK_SUCCESS)
		{
			VK_FreeTextureStage(s);
			return false;
		}
		*data = (char*)s->block.pool->mapped + s->block.offset;
		return true;
	}
	if (alloc.memoryTypeIndex == ~0u || vkAllocateMemory(vk.device, &alloc, vkallocationcb, &s->memory) != VK_SUCCESS)
	{
		vkDestroyBuffer(vk.device, s->buffer, vkallocationcb);
		return false;
	}
	DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)s->memory, "VK_LoadTextureMips");
	s->mapped = NULL;
	if (vkBindBufferMemory(vk.device, s->buffer, s->memory, 0) != VK_SUCCESS ||
		vkMapMemory(vk.device, s->memory, 0, bci->size, 0, data) != VK_SUCCESS)
	{
		VK_FreeTextureStage(s);
		return false;
	}
	s->capacity = bci->size;
	if (reuse && req.size <= (atlas ? VK_ATLAS_TEXTURE_UPLOAD : VK_SMALL_TEXTURE_UPLOAD))
	{
		// A prior smaller image must not permanently starve a larger one.
		if (pool->allocated == limit && pool->available)
		{
			VK_FreeTextureStage(&pool->idle[--pool->available]);
			pool->allocated--;
		}
		if (pool->allocated < limit)
		{
			s->mapped = *data;
			pool->allocated++;
		}
	}
	return true;
}

//FTESURF_RENDERTARGETS_3D (pr_bgcmd.c): r_scenedepth's copy needs shader-readable scene depth; under vid_multisample
//(P2489) also a float target to draw its sample 0 into (VK_SceneDepthResolve)
qboolean VK_RenderTargets3DSupported(void)
{
	const VkFormatFeatureFlags resolve = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
	VkFormatProperties props;
	if (!vk.device)
		return false;
	if (vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT)
	{
		vkGetPhysicalDeviceFormatProperties(vk.gpu, VK_FORMAT_R32_SFLOAT, &props);
		if ((props.optimalTilingFeatures & resolve) != resolve)
			return false;
	}
	vkGetPhysicalDeviceFormatProperties(vk.gpu, vk.depthformat, &props);
	return !!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
}

/*CSQC VF_RT_DEPTH targets and rt/$lastgameviewdepth (VK_SceneDepthKeep). Always vk.depthformat, the render passes'
  depth, whatever depth encoding was asked for. Sampled through a depth view with an unfiltered sampler (depth formats
  need not filter linearly); DEPTH_STENCIL_READ_ONLY_OPTIMAL whenever no pass holds it. Starts at the far plane.*/
static qboolean VK_LoadDepthTarget(texid_t tex, uint32_t width, uint32_t height, uploadfmt_t encoding)
{
	const vk_image_t *old = tex->vkimage;
	vk_image_t img = {0};
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	const VkClearDepthStencilValue farplane = {1, 0};
	VkImageSubresourceRange range = {0};
	VkFormatProperties props;
	struct vk_fencework *fw;

	if (old && old->vkformat == vk.depthformat && old->width == width && old->height == height &&
		old->encoding == encoding && (old->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
		return true;	//a same-size re-configure (a filter change) keeps the image; its sampler is unfiltered anyway
	VK_DestroyTexture(tex);	//forgets its render target framebuffers; the image goes at frame end
	vkGetPhysicalDeviceFormatProperties(vk.gpu, vk.depthformat, &props);
	if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
		return false;

	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = vk.depthformat;
	ici.extent.width = width;
	ici.extent.height = height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(vk.device, &ici, vkallocationcb, &img.image) != VK_SUCCESS)
		return false;
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)img.image, tex->ident);
	if (!VK_AllocateBindImageMemory(&img, true))
	{
		VK_DestroyVkTexture(&img);
		return false;
	}
	ivci.image = img.image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = vk.depthformat;
	ivci.components.r = VK_COMPONENT_SWIZZLE_R;
	ivci.components.g = VK_COMPONENT_SWIZZLE_G;
	ivci.components.b = VK_COMPONENT_SWIZZLE_B;
	ivci.components.a = VK_COMPONENT_SWIZZLE_A;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;	//a sampled view names one aspect
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &img.view) != VK_SUCCESS)
	{
		img.view = VK_NULL_HANDLE;
		VK_DestroyVkTexture(&img);
		return false;
	}
	img.vkformat = vk.depthformat;
	img.usage = ici.usage;
	img.width = width;
	img.height = height;
	img.layers = img.mipcount = 1;
	img.encoding = encoding;
	img.type = PTI_2D;
	VK_CreateSampler((tex->flags & ~IF_LINEAR) | IF_NEAREST, &img);

	range.aspectMask = VKBE_DepthAspect();
	range.levelCount = 1;
	range.layerCount = 1;
	fw = VK_FencedBegin(NULL, 0);
	set_image_layout(fw->cbuf, img.image, range.aspectMask, VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	vkCmdClearDepthStencilImage(fw->cbuf, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &farplane, 1, &range);
	set_image_layout(fw->cbuf, img.image, range.aspectMask, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	VK_FencedSubmit(fw);
	img.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

	tex->vkimage = Z_Malloc(sizeof(*tex->vkimage));
	*tex->vkimage = img;
	tex->vkdescriptor = VK_NULL_HANDLE;
	return true;
}

//FTESurf Patch 2927: how many of its biggest mips a texture goes without. Its size as the game knows it stays.
static int VK_TextureShrink(texid_t tex, const struct pendingtextureinfo *mips)
{
	int size, level, drop;
	if ((mips->type != PTI_2D && mips->type != PTI_CUBE) || mips->mipcount < 4 || !mips->mip[0].data ||
		(tex->flags & (IF_NOPICMIP|IF_NOMIPMAP|IF_UIPIC|IF_RENDERTARGET)) || !vk_memory_saver.ival)
		return 0;
	size = max(mips->mip[0].width, mips->mip[0].height);
	if (size < 512 || !(level = VK_MemoryLevel()))
		return 0;
	drop = (level == 1) ? size >= 1024 : (size >= 1024) ? 2 : 1;	//nothing below 256
	if (drop)
	{
		vk_mem.smaller++;
		if (!vk_mem.status)
			vk_mem.status = 1;
	}
	return drop;
}
qboolean VK_LoadTextureMips (texid_t tex, const struct pendingtextureinfo *mips)
{
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	qboolean updating;
	void *mapdata;

	struct texturestage stage;
	struct texturefence *fence;
	VkCommandBuffer vkloadcmd;
	vk_image_t target;
	uint32_t i;
	uint32_t blockwidth, blockheight, blockdepth;
	uint32_t blockbytes;
	uint32_t layers, arraylayers;
	VkDeviceSize copyalign;
	const qboolean volume = mips->type == PTI_3D;
	struct pendingtextureinfo lower;
	const int drop = VK_TextureShrink(tex, mips);
	uint32_t mipcount;
	// Use four-channel images for 24-bit source data (notably Source sky VTFs).
	// A nominally loaded native BGR8 image sampled black on the tested driver.
	qboolean expand24 = mips->encoding == PTI_RGB8 || mips->encoding == PTI_BGR8 ||
		mips->encoding == PTI_RGB8_SRGB || mips->encoding == PTI_BGR8_SRGB;
	uploadfmt_t encoding = mips->encoding;
	VkImageUsageFlags rtusage = 0;
	if (expand24)
	{
		if (encoding == PTI_RGB8_SRGB)
			encoding = PTI_RGBA8_SRGB;
		else if (encoding == PTI_BGR8_SRGB)
			encoding = PTI_BGRA8_SRGB;
		else
			encoding = encoding == PTI_BGR8 ? PTI_BGRA8 : PTI_RGBA8;
	}
	if (drop)
	{	//FTESurf Patch 2927
		lower = *mips;
		lower.mipcount -= drop;
		memmove(lower.mip, lower.mip+drop, sizeof(lower.mip[0])*lower.mipcount);
		mips = &lower;
	}
	mipcount = mips->mipcount;
	switch(mips->type)
	{
	case PTI_2D:
		if (!mipcount || mips->mip[0].width == 0 || mips->mip[0].height == 0 || mips->mip[0].depth != 1)
			return false;
		break;
	case PTI_2D_ARRAY:
		if (!mipcount || mips->mip[0].width == 0 || mips->mip[0].height == 0 || mips->mip[0].depth == 0)
			return false;
		break;
	case PTI_3D:
		if (!mipcount || mips->mip[0].width == 0 || mips->mip[0].height == 0 || mips->mip[0].depth == 0 ||
			mips->mip[0].width > vk.limits.maxImageDimension3D || mips->mip[0].height > vk.limits.maxImageDimension3D ||
			mips->mip[0].depth > vk.limits.maxImageDimension3D)
			return false;
		break;
	case PTI_CUBE:
		if (!mipcount || mips->mip[0].width == 0 || mips->mip[0].height == 0 || mips->mip[0].depth != 6)
			return false;
		break;
	default:
		return false;
	}
	switch(encoding)
	{
	case PTI_DEPTH16:
	case PTI_DEPTH24:
	case PTI_DEPTH32:
	case PTI_DEPTH24_8:
		// This path would make a colour-aspect view of, and copy into, a depth image: only data-less targets.
		if ((tex->flags & IF_RENDERTARGET) && mips->type == PTI_2D && mipcount == 1 && !mips->mip[0].data)
			return VK_LoadDepthTarget(tex, mips->mip[0].width, mips->mip[0].height, encoding);
		VK_DestroyTexture(tex);
		return false;
	default:
		break;
	}

	layers = mips->mip[0].depth;
	arraylayers = volume ? 1 : layers;

	if (mipcount > 1 && (volume || layers == 1))
	{	//npot mipmapped textures are awkward.
		//vulkan floors.
		for (i = 1; i < mipcount; i++)
		{
			if (mips->mip[i].width != max(1,(mips->mip[i-1].width>>1)) ||
				mips->mip[i].height != max(1,(mips->mip[i-1].height>>1)) ||
				(volume && mips->mip[i].depth != max(1,(mips->mip[i-1].depth>>1))))
			{	//okay, this mip looks like it was sized wrongly.
				mipcount = i;
				break;
			}
		}
	}

	Image_BlockSizeForEncoding(encoding, &blockbytes, &blockwidth, &blockheight, &blockdepth);
	// Buffer offsets must align both to a texel block and to four bytes.
	copyalign = (VkDeviceSize)blockbytes * 4;

	// CSQC render targets (R2D_RT_Configure) can be drawn into in the formats VK_GetRenderPass has passes for
	// (R32F: P2489's RP_R32F, VK_SceneDepthResolve).
	if ((tex->flags & IF_RENDERTARGET) && mips->type == PTI_2D && layers == 1 && mipcount == 1 &&
		(encoding == PTI_RGBA8 || encoding == PTI_RGBA16F || encoding == PTI_R32F))
		rtusage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if (rtusage && !mips->mip[0].data && tex->vkimage &&
		tex->vkimage->width == mips->mip[0].width && tex->vkimage->height == mips->mip[0].height &&
		tex->vkimage->layers == layers && tex->vkimage->mipcount == mipcount && tex->vkimage->encoding == encoding &&
		tex->vkimage->type == mips->type && (tex->vkimage->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
	{	// A same-size re-configure keeps the target's image and contents (image.c's Image_Upload already
		// returns early unless R2D_RT_Configure changed the filter), so only the sampler changes.
		if (tex->vkimage->sampler)
		{
			VK_AtFrameEnd(VK_DestroySampler_FrameEnd, &tex->vkimage->sampler, sizeof(tex->vkimage->sampler));
			tex->vkimage->sampler = VK_NULL_HANDLE;
		}
		VK_CreateSampler(tex->flags, tex->vkimage);
		tex->vkdescriptor = VK_NULL_HANDLE;
		return true;
	}

	// Keep the published image intact until both the destination and staging
	// storage exist. A failed allocation must not submit a layout transition.
	updating = tex->vkimage && tex->vkimage->width == mips->mip[0].width &&
		tex->vkimage->height == mips->mip[0].height && tex->vkimage->layers == layers &&
		tex->vkimage->mipcount == mipcount && tex->vkimage->encoding == encoding &&
		tex->vkimage->type == mips->type && (tex->vkimage->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == rtusage;
	if (updating)
		target = *tex->vkimage;
	else
	{
		// This upload path uses a buffer-to-image copy even for textures
		// carrying IF_RENDERTARGET (for example a renderable UI image).
		target = VK_CreateTexture2DArray(mips->mip[0].width, mips->mip[0].height, layers, mipcount, encoding, mips->type,
			rtusage | ((rtusage && encoding == PTI_R32F) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), tex->ident);	//Patch 2700: VKLW2_KeepDepth copies the scene's

		if (target.mem.memory == VK_NULL_HANDLE || target.view == VK_NULL_HANDLE)
		{
			VK_DestroyVkTexture(&target);
			return false;	// Don't publish a texture without allocated storage or a view.
		}
	}

	//figure out how big our staging buffer needs to be
	bci.size = 0;
	for (i = 0; i < mipcount; i++)
	{
		uint32_t blockswidth = (mips->mip[i].width+blockwidth-1) / blockwidth;
		uint32_t blocksheight = (mips->mip[i].height+blockheight-1) / blockheight;
		uint32_t blocksdepth = (mips->mip[i].depth+blockdepth-1) / blockdepth;
		bci.size = ((bci.size + copyalign - 1) / copyalign) * copyalign;
		bci.size += (VkDeviceSize)blockswidth * blocksheight * blocksdepth * blockbytes;
	}
	bci.flags = 0;
	bci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	bci.queueFamilyIndexCount = 0;
	bci.pQueueFamilyIndices = NULL;

	if (!VK_TextureStage(&stage, &bci, updating && mips->type == PTI_2D && mipcount == 1, &mapdata))
	{
		if (!updating)
			VK_DestroyVkTexture(&target);
		return false;
	}
	if (updating)
		VKBE_RT2D_Forget(tex);
	else
		VK_DestroyTexture(tex);	// defer the replaced image until its frame completes
	fence = VK_FencedBegin(VK_TextureLoaded, sizeof(*fence));
	fence->stage = stage;
	VK_UploadSize(bci.size);
	vkloadcmd = fence->w.cbuf;
	{
		VkImageMemoryBarrier imgbarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		VkPipelineStageFlags src = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		imgbarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imgbarrier.newLayout = target.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		imgbarrier.image = target.image;
		imgbarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imgbarrier.subresourceRange.levelCount = mipcount;
		imgbarrier.subresourceRange.layerCount = arraylayers;
		imgbarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imgbarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		if (updating)
		{
			// A live mask may have been sampled in either shader, or uploaded
			// twice before its first draw. Discarding contents doesn't order reuse.
			imgbarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			src = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
		}
		imgbarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(vkloadcmd, src, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imgbarrier);
	}

	bci.size = 0;
	for (i = 0; i < mipcount; i++)
	{
		VkBufferImageCopy region = {0};
		uint32_t blockswidth = (mips->mip[i].width+blockwidth-1) / blockwidth;
		uint32_t blocksheight = (mips->mip[i].height+blockheight-1) / blockheight;
		uint32_t blocksdepth = (mips->mip[i].depth+blockdepth-1) / blockdepth;
		const size_t blocks = (size_t)blockswidth * blocksheight * blocksdepth;
		const size_t bytes = blocks * blockbytes;
		qbyte *dst;

		bci.size = ((bci.size + copyalign - 1) / copyalign) * copyalign;
		dst = (qbyte *)mapdata + bci.size;
		if (mips->mip[i].data && expand24)
		{
			const qbyte *src = mips->mip[i].data;
			size_t n;
			for (n = blocks; n; --n, src += 3, dst += 4)
			{
				dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255;
			}
		}
		else if (mips->mip[i].data)
			memcpy(dst, mips->mip[i].data, bytes);
		else
			memset(dst, 0, bytes);

		// A volume has depth slices, not array layers. Both are tightly packed.
		region.bufferOffset = bci.size;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = i;
		region.imageSubresource.layerCount = arraylayers;
		region.imageExtent.width = mips->mip[i].width;
		region.imageExtent.height = mips->mip[i].height;
		region.imageExtent.depth = volume ? mips->mip[i].depth : 1;
		vkCmdCopyBufferToImage(vkloadcmd, fence->stage.buffer, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		bci.size += bytes;
	}
	if (!fence->stage.mapped && !fence->stage.block.pool)
		vkUnmapMemory(vk.device, fence->stage.memory);

	//layouts are annoying. and weird.
	{
		//images have weird layout representations.
		//we need to use a side-effect of memory barriers in order to convert from one layout to another, so that we can actually use the image.
		VkImageMemoryBarrier imgbarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		imgbarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		imgbarrier.newLayout = target.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		imgbarrier.image = target.image;
		imgbarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imgbarrier.subresourceRange.baseMipLevel = 0;
		imgbarrier.subresourceRange.levelCount = mipcount;
		imgbarrier.subresourceRange.baseArrayLayer = 0;
		imgbarrier.subresourceRange.layerCount = arraylayers;
		imgbarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imgbarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

		imgbarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		imgbarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
		vkCmdPipelineBarrier(vkloadcmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &imgbarrier);
	}

	VK_FencedSubmit(fence);

	//FIXME: should probably reuse these samplers.
	if (!target.sampler)
		VK_CreateSampler(tex->flags, &target);

	tex->vkdescriptor = VK_NULL_HANDLE;

	if (!updating)
		tex->vkimage = Z_Malloc(sizeof(*tex->vkimage));
	*tex->vkimage = target;

	return true;
}

/*FTESurf Patch 2852: whole rows of a texture that is already up, from the image of all of it in pixels. False: not such a
  texture (or no staging memory), and the caller sends all of it.*/
qboolean VK_UpdateTextureRows(texid_t tex, uploadfmt_t encoding, int width, int height, const qbyte *pixels, int top, int rows)
{
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	VkBufferImageCopy region = {0};
	const VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	unsigned int blockbytes, blockwidth, blockheight, blockdepth;
	struct texturefence *fence;
	struct texturestage stage;
	vk_image_t *img = tex->vkimage;
	void *data;

	if (!img || img->width != width || img->height != height || img->layers != 1 || img->mipcount != 1 || img->encoding != encoding ||
		img->type != PTI_2D || img->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || (tex->flags & IF_RENDERTARGET) ||
		top < 0 || rows <= 0 || top + rows > height)
		return false;
	Image_BlockSizeForEncoding(encoding, &blockbytes, &blockwidth, &blockheight, &blockdepth);
	if (blockwidth != 1 || blockheight != 1 || blockdepth != 1)
		return false;
	bci.size = (VkDeviceSize)width * rows * blockbytes;
	bci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (!VK_TextureStage(&stage, &bci, true, &data))
		return false;
	memcpy(data, pixels + (size_t)top * width * blockbytes, bci.size);
	if (!stage.mapped && !stage.block.pool)
		vkUnmapMemory(vk.device, stage.memory);

	fence = VK_FencedBegin(VK_TextureLoaded, sizeof(*fence));
	fence->stage = stage;
	VK_UploadSize(bci.size);
	barrier.image = img->image;
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.levelCount = barrier.subresourceRange.layerCount = 1;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	// the other rows stay
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(fence->w.cbuf, shaders | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageOffset.y = top;
	region.imageExtent.width = width;
	region.imageExtent.height = rows;
	region.imageExtent.depth = 1;
	vkCmdCopyBufferToImage(fence->w.cbuf, fence->stage.buffer, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(fence->w.cbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, shaders, 0, 0, NULL, 0, NULL, 1, &barrier);
	VK_FencedSubmit(fence);
	return true;
}
void    VK_DestroyTexture			(texid_t tex)
{
	VKBE_RT2D_Forget(tex);
	if (tex->vkimage)
	{
		//An owned UI atlas can close during action polling, after this frame's
		//draw was recorded but before it was submitted. Match upload replacement.
		VK_AtFrameEnd(VK_DestroyVkTexture_Delayed, tex->vkimage, sizeof(*tex->vkimage));
		Z_Free(tex->vkimage);
		tex->vkimage = NULL;
	}
	tex->vkdescriptor = VK_NULL_HANDLE;
}




void	VK_R_Init					(void)
{
	uint32_t white[6] = {~0u,~0u,~0u,~0u,~0u,~0u};
	r_blackcubeimage = Image_CreateTexture("***blackcube***", NULL, IF_NEAREST|IF_TEXTYPE_CUBE|IF_NOPURGE);
	Image_Upload(r_blackcubeimage, TF_RGBX32, NULL, NULL, 1, 1, 6, IF_NEAREST|IF_NOMIPMAP|IF_NOGAMMA|IF_TEXTYPE_CUBE);

	r_whitecubeimage = Image_CreateTexture("***whitecube***", NULL, IF_NEAREST|IF_TEXTYPE_CUBE|IF_NOPURGE);
	Image_Upload(r_whitecubeimage, TF_RGBX32, white, NULL, 1, 1, 6, IF_NEAREST|IF_NOMIPMAP|IF_NOGAMMA|IF_TEXTYPE_CUBE);
}
void	VK_R_DeInit					(void)
{
	R_GAliasFlushSkinCache(true);
	Surf_DeInit();
	VK_Shutdown_PostProc();
	vk_shotdraining = true;	//FTESurf Patch 2516: not for a swapchain rebuild (resize, vsync), only a renderer that goes
	VK_DestroySwapChain();
	vk_shotdraining = false;
	VKAE_Reset();
	VKBE_Shutdown();

	R2D_Shutdown();
	Shader_Shutdown();
	Image_Shutdown();
	// Image_Shutdown queued a job per texture after the drain above. Nothing
	// is in flight; drain again even on vid_reload, which keeps the device.
	while (vk.frameendjobs)
	{
		struct vk_frameend *job = vk.frameendjobs;
		vk.frameendjobs = job->next;
		job->FrameEnded(job+1);
		Z_Free(job);
	}
}

/*FTESurf Patch 2203: r_taa on Vulkan, GL's Patch 2183 (gl_rmain.c R_TAA_*: read its comment). The same Halton jitter,
  the same matrices from the unjittered camera, the same resets and the same shader (shaders/vulkan/ftesurf_taa.glsl), with:
  - the pass drawn into rt/$taa0/1 through VKBE_RT2D_BindTexture (GL: an FBO around them);
  - the scene target's own depth read in place (DEPTH_STENCIL_READ_ONLY_OPTIMAL around the pass) rather than a resolved
    copy; with vid_multisample ftesurf_taa_ms reads the multisampled depth's sample 0 (GL resolves depth by a blit);
  - its uniforms in the entity block (VKBE_TAAUniforms).
  Only the frame's first world view, never a CSQC target view, VR, stereo, r_renderscale or an r_projection view.*/
extern cvar_t r_taa, r_taa_blend, r_taa_jitter, r_taa_reset, r_taa_motion;
static struct
{
	qboolean jitter;			//the view being set up takes the offset (VK_SetupViewPortProjection)
	float jx, jy;				//this frame's offset, in clip units
	double curpv[16];			//this view's unjittered projection * view
	double curpvfar[16];		//and with the view's translation removed: a point infinitely far away
	float vmdepth;				//viewmodel depth limit of the captured view
	float fardepth;				//window depth 1024 units ahead (the far answer is tried beyond it)
	double prevpvfar[16];
	qboolean curpvset;
	double prevpv[16];			//last frame's
	vec3_t prevorg;
	quint64_t view_frame;		// first eligible view claimed this screen update
	quint64_t history_frame;	// last screen update that wrote history
	quint64_t map_serial;
	int w, h;
	const model_t *world;
	qboolean valid;
	unsigned int seq, parity;
	shader_t *shader[2][2];		//single/MS depth, then which history target to write
	struct vk_rendertarg out;	//the output texture, as the source of the post-processing after it
} vktaa;
static void VK_TAA_MatMul(const double *a, const double *b, double *out)
{	//column major, as Matrix4_Multiply
	int i, j, k;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++)
		{
			double v = 0;
			for (k = 0; k < 4; k++)
				v += a[k*4+j] * b[i*4+k];
			out[i*4+j] = v;
		}
}
static qboolean VK_TAA_MatInvert(const double *m, double *out)
{
	double inv[16], det;
	int i;
	inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
	inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
	inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
	inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
	inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
	inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
	inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
	inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
	inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
	inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
	inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
	inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
	inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
	inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
	inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
	inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
	det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
	if (!det || !isfinite(det))
		return false;
	det = 1.0 / det;
	for (i = 0; i < 16; i++)
		out[i] = inv[i] * det;
	return true;
}
static float VK_TAA_Halton(unsigned int i, unsigned int base)
{
	float f = 1, r = 0;
	while (i)
	{
		f /= base;
		r += f * (i % base);
		i /= base;
	}
	return r;
}
//the main view: keep the unjittered camera for the reprojection, then offset the projection (GL's R_TAA_SetupView)
static void VK_TAA_SetupView(void)
{
	double p[16], v[16];
	int i;
	for (i = 0; i < 16; i++)
	{
		p[i] = r_refdef.m_projection_std[i];
		v[i] = r_refdef.m_view[i];
	}
	VK_TAA_MatMul(p, v, vktaa.curpv);
	vktaa.vmdepth = R_ViewmodelDepthLimit(r_refdef.m_projection_view);	//FTESurf Patch 2591: after the depth squeeze, as on GL
	{	//the window depth of a point 1024 units ahead, by this projection (ftetransform keeps GL's window depth)
		double cz = p[10] * -1024.0 + p[14], cw = p[11] * -1024.0 + p[15];
		vktaa.fardepth = (cw > 0) ? 0.5 * (cz / cw) + 0.5 : 2;
	}
	v[12] = v[13] = v[14] = 0;
	VK_TAA_MatMul(p, v, vktaa.curpvfar);
	vktaa.curpvset = true;
	//column 2 rows 0/1: a constant clip-space shift (sign does not matter for a symmetric pattern)
	r_refdef.m_projection_std[8] += vktaa.jx;
	r_refdef.m_projection_std[9] += vktaa.jy;
	r_refdef.m_projection_view[8] += vktaa.jx;
	r_refdef.m_projection_view[9] += vktaa.jy;
}
// Keep the scene target's attachment layout outside the depth-sampling passes.
static void VK_TAA_DepthLayout(struct vk_rendertarg *rt, qboolean read)
{
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkCommandBuffer cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	if (read)
		set_image_layout(cbuf, rt->depth.image, VKBE_DepthAspect(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess,
			depthstages, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	else
		set_image_layout(cbuf, rt->depth.image, VKBE_DepthAspect(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
	rt->depth.layout = read ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	vkEndCommandBuffer(cbuf);
	VK_Submit_Work(cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
}
// R_RegisterShader takes a reference even on a hit. As on GL, keep one per
// variant until the shader registry goes away, not one per frame.
static shader_t *VK_TAA_Shader(qboolean ms, unsigned int parity)
{
	shader_t **slot = &vktaa.shader[ms][parity];
	if (!*slot)
		*slot = R_RegisterShader(va(ms ? "fte_taams%u" : "fte_taa%u", parity), SUF_NONE, va(
			"{\n"
				"program %s\n"
				"affine\n"
				"{\n"
					"map $sourcecolour\n"
					"nodepthtest\n"
				"}\n"
				"{\n"
					"map $sourcedepth\n"
				"}\n"
				"{\n"
					"map $rt:rt/$taa%u\n"
				"}\n"
			"}\n", ms ? "ftesurf_taa_ms" : "ftesurf_taa", !parity));
	return *slot;
}

//the pass: right after the scene target ends, before any other post-processing. Returns the blended frame's target.
static struct vk_rendertarg *VK_TAA_Pass(struct vk_rendertarg *scene)
{
	unsigned int w = scene->width, h = scene->height, parity = vktaa.parity & 1;
	const qboolean ms = !!(scene->rpassflags & RP_MULTISAMPLE);
	float reproj[16], reprojfar[16], params[4], size[4];
	shader_t *sh;
	texid_t out, olddepth;
	vec3_t moved;
	qboolean reset;
	double inv[16], r[16];
	int i;
	VkFormatProperties props;
	vkGetPhysicalDeviceFormatProperties(vk.gpu, vk.depthformat, &props);	//shader-readable depth (VK_RenderTargets3DSupported's test)
	if (!vktaa.curpvset || !(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || !scene->depth.image || !scene->depth.view || !sh_config.texfmt[PTI_RGBA16F])
		return scene;
	//both targets first: the shader maps the other one by name
	R2D_RT_Configure(parity ? "rt/$taa0" : "rt/$taa1", w, h, PTI_RGBA16F, RT_IMAGEFLAGS);
	out = R2D_RT_Configure(parity ? "rt/$taa1" : "rt/$taa0", w, h, PTI_RGBA16F, RT_IMAGEFLAGS);
	sh = VK_TAA_Shader(ms, parity);
	if (!TEXVALID(out) || !out->vkimage || !sh || !sh->prog)
		return scene;
	VectorSubtract(r_refdef.vieworg, vktaa.prevorg, moved);
	reset = !vktaa.valid || vktaa.w != (int)w || vktaa.h != (int)h || vktaa.world != cl.worldmodel ||
		vktaa.map_serial != r_map_serial || vktaa.history_frame != scr_frame_serial - 1 ||
		DotProduct(moved, moved) > r_taa_reset.value * r_taa_reset.value;
	for (i = 0; i < 16; i++)
		reproj[i] = reprojfar[i] = (i % 5) ? 0 : 1;
	if (!reset && VK_TAA_MatInvert(vktaa.curpv, inv))
	{
		VK_TAA_MatMul(vktaa.prevpv, inv, r);
		for (i = 0; i < 16; i++)
			reproj[i] = r[i];
		//the 3D sky and the skybox: the shader also tries the far answer and keeps the history that matches
		if (VK_TAA_MatInvert(vktaa.curpvfar, inv))
		{
			VK_TAA_MatMul(vktaa.prevpvfar, inv, r);
			for (i = 0; i < 16; i++)
				reprojfar[i] = r[i];
		}
		else
			memcpy(reprojfar, reproj, sizeof(reprojfar));
	}
	else
		reset = true;
	params[0] = reset ? 1 : bound(0.02, r_taa_blend.value, 1);
	params[1] = vktaa.vmdepth;
	params[2] = vktaa.fardepth;
	params[3] = max(0, r_taa_motion.value);
	Vector4Set(size, w, h, 0, 0);

	if (!VKBE_RT2D_BindTexture(out))
		return scene;
	VK_TAA_DepthLayout(scene, true);
	VKBE_TAAUniforms(reproj, reprojfar, params, size);
	olddepth = vk.sourcedepth;
	vk.sourcecolour = &scene->q_colour;
	vk.sourcedepth = &scene->q_depth;
	R2D_ImageColours(1, 1, 1, 1);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, sh);
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RT2D_Release();
	VKBE_TAAUniforms(NULL, NULL, NULL, NULL);
	vk.sourcedepth = olddepth;
	VK_TAA_DepthLayout(scene, false);

	memcpy(vktaa.prevpv, vktaa.curpv, sizeof(vktaa.prevpv));
	memcpy(vktaa.prevpvfar, vktaa.curpvfar, sizeof(vktaa.prevpvfar));
	VectorCopy(r_refdef.vieworg, vktaa.prevorg);
	vktaa.history_frame = scr_frame_serial;
	vktaa.map_serial = r_map_serial;
	vktaa.w = w;
	vktaa.h = h;
	vktaa.world = cl.worldmodel;
	vktaa.valid = true;
	vktaa.parity ^= 1;

	//the rest of the chain reads it as a target's colour
	vktaa.out.width = w;
	vktaa.out.height = h;
	vktaa.out.rpassflags = RP_FP16;
	vktaa.out.q_colour.vkimage = out->vkimage;
	vktaa.out.q_colour.width = w;
	vktaa.out.q_colour.height = h;
	vktaa.out.q_colour.status = TEX_LOADED;
	vktaa.out.q_colour.flags = out->flags;
	return &vktaa.out;
}

#include "vk_speedblur.h"
#include "vk_dlss.inc"

static struct
{
	double prevpv[16];
	vec3_t org, forward;
	vec3_t sky;	// P2697: how far the view is from the 3D sky's camera, in the room's own units
	qboolean room;	// there was one
	pxrect_t rect;
	int width, height;
	const model_t *world;
	shader_t *write, *preview;
	int servercount;
	unsigned int frame, lastframe;
	double lasttime;
	qboolean valid, dlss;
} vkmotion;

// Generate a signed, pre-HUD motion texture. This reconstructs static geometry; VKBE_DrawObjectMotion adds what moves by
// itself (P3014). Limbs, refraction and portal contents would need independent motion inputs.
//FTESurf Patch 2697: pixels no world covers show the sky. A 3D sky's own depth and camera place them (VKBE_CopySkyDepth);
//a skybox is infinitely far away, so only turning moves it.
static texid_t VK_MotionVectors(struct vk_rendertarg *scene, const pxrect_t *rect, const double *pv,
	const vec3_t org, const vec3_t forward, qboolean dlss, float jx, float jy, float vmdepth, qboolean *reset)
{
	const int w = scene->width, h = scene->height;
	texid_t motion, olddepth = vk.sourcedepth;
	double inv[16], matrix[16], skymatrix[16];
	float reproj[16] = {0}, reprojsky[16] = {0}, params[4], size[4];
	texid_t skydepth = VKBE_SkyDepth(), oldcolour = vk.sourcecolour;
	vec3_t moved, sky = {0, 0, 0};
	qboolean history;
	int i;
	VkFormatProperties props;

	VKBE_WantSkyDepth(false);
	vkGetPhysicalDeviceFormatProperties(vk.gpu, vk.depthformat, &props);
	if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || !scene->depth.image ||
		!scene->depth.view || !sh_config.texfmt[PTI_RGBA16F])
		return NULL;
	if (!vkmotion.write)
		vkmotion.write = R_RegisterShader("fte_camera_motion", SUF_NONE,
			"{ program ftesurf_camera_motion affine { map $sourcedepth nodepthtest } { map $sourcecolour } }");
	if (!vkmotion.write || !vkmotion.write->prog)
		return NULL;
	motion = R2D_RT_Configure("rt/$camera_motion", w, h, PTI_RGBA16F, (RT_IMAGEFLAGS & ~IF_LINEAR) | IF_NEAREST);
	if (!TEXVALID(motion) || !motion->vkimage || !VKBE_RT2D_BindTexture(motion))
		return NULL;

	VectorSubtract(org, vkmotion.org, moved);
	history = vkmotion.valid && vkmotion.dlss == dlss && vkmotion.lastframe + 1 == vkmotion.frame && realtime - vkmotion.lasttime < 0.25 &&
		vkmotion.world == cl.worldmodel &&
		vkmotion.servercount == cl.servercount && vkmotion.rect.x == rect->x && vkmotion.rect.y == rect->y &&
		vkmotion.rect.width == rect->width && vkmotion.rect.height == rect->height && vkmotion.width == w && vkmotion.height == h &&
		DotProduct(forward, vkmotion.forward) >= 0.5f &&
		DotProduct(moved, moved) <= r_taa_reset.value * r_taa_reset.value && VK_TAA_MatInvert(pv, inv);
	if (r_refdef.skyroom_spin[3])
		skydepth = NULL;	// a turning sky: as a skybox
	if (skydepth)
	{	// where R_DrawSkyroom put its camera
		VectorSubtract(org, r_refdef.skyroom_pos, sky);
		if (r_refdef.skyroom_scale > 0 && !IS_NAN(r_refdef.skyroom_scale))
			for (i = 0; i < 3; i++)
				sky[i] -= (org[i] - r_refdef.skyroom_eye[i]) / r_refdef.skyroom_scale;
	}
	if (history)
	{
		VK_TAA_MatMul(vkmotion.prevpv, inv, matrix);
		for (i = 0; i < 16; i++)
			reproj[i] = matrix[i];
		// The sky's camera is the view's moved by that distance, so the previous view shifted by its change sees the sky.
		if (!vkmotion.room)
			skydepth = NULL;
		memcpy(matrix, vkmotion.prevpv, sizeof(matrix));
		for (i = 0; i < 3; i++)
		{
			const double shift = skydepth ? (double)vkmotion.sky[i] - sky[i] : (double)vkmotion.org[i] - org[i];
			matrix[12] += vkmotion.prevpv[i*4+0] * shift;
			matrix[13] += vkmotion.prevpv[i*4+1] * shift;
			matrix[14] += vkmotion.prevpv[i*4+2] * shift;
			matrix[15] += vkmotion.prevpv[i*4+3] * shift;
		}
		VK_TAA_MatMul(matrix, inv, skymatrix);
		for (i = 0; i < 16; i++)
			reprojsky[i] = skymatrix[i];
	}
	vkmotion.room = VectorLength(sky) > 0;
	VectorCopy(sky, vkmotion.sky);
	if (!history && !dlss && vk_motion_preview.ival == 2)
		Con_Printf("[vk_motion_preview] history reset at rendered frame %u\n", vkmotion.frame);
	*reset = !history;
	Vector4Set(params, !history, vmdepth, !!skydepth, 0); // the weapon moves with the camera: no motion
	Vector4Set(size, w, h, jx, jy);
	VK_TAA_DepthLayout(scene, true);
	VKBE_TAAUniforms(reproj, reprojsky, params, size);
	vk.sourcedepth = &scene->q_depth;
	vk.sourcecolour = skydepth ? skydepth : &scene->q_depth;
	R2D_ImageColours(1, 1, 1, 1);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, vkmotion.write);
	if (R2D_Flush)
		R2D_Flush();
	if (history)
		VKBE_DrawObjectMotion(vkmotion.prevpv, pv, size);	//FTESurf Patch 3014
	VKBE_RT2D_Release();
	VKBE_TAAUniforms(NULL, NULL, NULL, NULL);
	vk.sourcedepth = olddepth;
	vk.sourcecolour = oldcolour;
	VK_TAA_DepthLayout(scene, false);

	memcpy(vkmotion.prevpv, pv, sizeof(vkmotion.prevpv));
	VectorCopy(org, vkmotion.org);
	VectorCopy(forward, vkmotion.forward);
	vkmotion.rect = *rect;
	vkmotion.width = w;
	vkmotion.height = h;
	vkmotion.world = cl.worldmodel;
	vkmotion.servercount = cl.servercount;
	vkmotion.lastframe = vkmotion.frame;
	vkmotion.lasttime = realtime;
	vkmotion.valid = true;
	vkmotion.dlss = dlss;
	return motion;
}

static qboolean VK_MotionPreview(texid_t motion)
{
	texid_t oldcolour = vk.sourcecolour;
	if (!vkmotion.preview)
		vkmotion.preview = R_RegisterShader("fte_camera_motion_view", SUF_NONE,
			"{ program ftesurf_camera_motion_view affine { map $sourcecolour nodepthtest } }");
	if (!vkmotion.preview || !vkmotion.preview->prog)
		return false;
	vk.sourcecolour = motion;
	R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, vkmotion.preview);
	if (R2D_Flush)
		R2D_Flush();
	vk.sourcecolour = oldcolour;
	return true;
}

#include "vk_fsr.inc"	//FTESurf Patch 2697

void VK_SetupViewPortProjection(qboolean flipy, const float eyematrix[12], const float fovoverrides[4], const float projmatrix[16])
{
	float fov_x, fov_y;
	float fovv_x, fovv_y;

	float fov_l, fov_r, fov_d, fov_u;

	if (eyematrix)
	{
		extern cvar_t in_vraim;
		matrix3x4 basematrix;
		matrix3x4 viewmatrix;
		vec3_t newa;

		if (r_refdef.base_known)
		{	//mod is specifying its own base ang+org.
			Matrix3x4_RM_FromAngles(r_refdef.base_angles, r_refdef.base_origin, basematrix[0]);
		}
		else
		{	//mod provides no info.
			//client will fiddle with input_angles
			newa[0] = newa[2] = 0;	//ignore player pitch+roll. sorry. apply the eye's transform on top.
			newa[1] = r_refdef.viewangles[1];
			if (in_vraim.ival)
				newa[1] -= SHORT2ANGLE(r_refdef.playerview->vrdev[VRDEV_HEAD].angles[YAW]);
			Matrix3x4_RM_FromAngles(newa, r_refdef.vieworg, basematrix[0]);
		}
		Matrix3x4_Multiply(eyematrix, basematrix[0], viewmatrix[0]);
		Matrix3x4_RM_ToVectors(viewmatrix[0], vpn, vright, vup, r_origin);
		VectorNegate(vright, vright);

	}
	else
	{
		AngleVectors (r_refdef.viewangles, vpn, vright, vup);
		VectorCopy (r_refdef.vieworg, r_origin);
	}

//	screenaspect = (float)r_refdef.vrect.width/r_refdef.vrect.height;

	/*view matrix*/
	if (flipy)	//mimic gl and give bottom-up
	{
		vec3_t down;
		VectorNegate(vup, down);
		VectorCopy(down, vup);
		Matrix4x4_CM_ModelViewMatrixFromAxis(r_refdef.m_view, vpn, vright, down, r_refdef.vieworg);
		r_refdef.flipcull = SHADER_CULL_FRONT | SHADER_CULL_BACK;
	}
	else
	{
		Matrix4x4_CM_ModelViewMatrixFromAxis(r_refdef.m_view, vpn, vright, vup, r_refdef.vieworg);
		r_refdef.flipcull = 0;
	}

	if (projmatrix)
	{
		memcpy(r_refdef.m_projection_std, projmatrix, sizeof(r_refdef.m_projection_std));
		memcpy(r_refdef.m_projection_view, projmatrix, sizeof(r_refdef.m_projection_std));
	}
	else
	{
		fov_x = r_refdef.fov_x;//+sin(cl.time)*5;
		fov_y = r_refdef.fov_y;//-sin(cl.time+1)*5;
		fovv_x = r_refdef.fovv_x;
		fovv_y = r_refdef.fovv_y;
		//not in a CSQC target's 3D view, as GL (which flips those instead)
		if ((r_refdef.flags & RDF_UNDERWATER) && !(r_refdef.flags & RDF_WATERWARP) &&
			!(cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP)) && !VKBE_RT2D_Bound())
		{
			fov_x *= 1 + (((sin(cl.time * 4.7) + 1) * 0.015) * r_waterwarp.value);
			fov_y *= 1 + (((sin(cl.time * 3.0) + 1) * 0.015) * r_waterwarp.value);
			fovv_x *= 1 + (((sin(cl.time * 4.7) + 1) * 0.015) * r_waterwarp.value);
			fovv_y *= 1 + (((sin(cl.time * 3.0) + 1) * 0.015) * r_waterwarp.value);
		}
		if (fovoverrides)
		{
			fov_l = fovoverrides[0];
			fov_r = fovoverrides[1];
			fov_d = fovoverrides[2];
			fov_u = fovoverrides[3];

			fov_x = fov_r-fov_l;
			fov_y = fov_u-fov_d;

			fovv_x = fov_x;
			fovv_y = fov_y;
			r_refdef.flipcull = ((fov_u < fov_d)^(fov_r < fov_l))?SHADER_CULL_FLIP:0;
		}
		else
		{
			fov_l = -fov_x / 2;
			fov_r = fov_x / 2;
			fov_d = -fov_y / 2;
			fov_u = fov_y / 2;
		}

		if (r_xflip.ival && !(r_refdef.flags & RDF_FISHEYE))
		{
			float t = fov_l;
			fov_l = fov_r;
			fov_r = t;
			r_refdef.flipcull ^= SHADER_CULL_FLIP;
			fovv_x *= -1;
		}

		Matrix4x4_CM_Projection_Offset(r_refdef.m_projection_std, fov_l, fov_r, fov_d, fov_u, r_refdef.mindist, r_refdef.maxdist, false);
		Matrix4x4_CM_Projection_Offset(r_refdef.m_projection_view, -fovv_x/2, fovv_x/2, -fovv_y/2, fovv_y/2, r_refdef.mindist, r_refdef.maxdist, false);
	}
	// The viewmodel limit is defined by the squeezed depth, not the world far plane.
	r_refdef.m_projection_view[2+4*0] *= 0.333;
	r_refdef.m_projection_view[2+4*1] *= 0.333;
	r_refdef.m_projection_view[2+4*2] *= 0.333;
	r_refdef.m_projection_view[2+4*3] *= 0.333;
	if (speedblur.capture && !flipy && !eyematrix && !projmatrix && r_refdef.useperspective)
		R_SpeedBlur_Capture();
	if (vktaa.jitter && !flipy && !eyematrix && !projmatrix && r_refdef.useperspective)
		VK_TAA_SetupView();	//FTESurf Patch 2203: before the copy, so portal and water views share the offset (as GL)
	memcpy(r_refdef.m_projection_noclip, r_refdef.m_projection_std, sizeof(r_refdef.m_projection_noclip));	//GL Patch 771: a portal view's 3D sky ignores the door's oblique near plane
}

//FTESurf Patch 2840: the window's pixels, or a recording's while the frame goes into its film
static unsigned int VK_OutWidth(void)
{
	return vid.framebuffer ? vid.framebuffer->width : vid.pixelwidth;
}
static unsigned int VK_OutHeight(void)
{
	return vid.framebuffer ? vid.framebuffer->height : vid.pixelheight;
}
static void VK_Set2D_Target(const struct vk_rendertarg *t2d, qboolean keepclip)
{
	if (t2d)
	{	// GL_Set2D's fbo case (gl_draw.c), without its flip: Vulkan's framebuffer and texture rows both start at the top
		vid.fbvwidth = vid.fbpwidth = t2d->width;
		vid.fbvheight = vid.fbpheight = t2d->height;
	}
	else
	{
		vid.fbvwidth = vid.width;
		vid.fbvheight = vid.height;
		vid.fbpwidth = VK_OutWidth();
		vid.fbpheight = VK_OutHeight();
	}

	r_refdef.pxrect.x = 0;
	r_refdef.pxrect.y = 0;
	r_refdef.pxrect.width = vid.fbpwidth;
	r_refdef.pxrect.height = vid.fbpheight;
	r_refdef.pxrect.maxheight = vid.fbpheight;

/*
	{
		VkClearDepthStencilValue val;
		VkImageSubresourceRange range;
		val.depth = 1;
		val.stencil = 0;
		range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		range.baseArrayLayer = 0;
		range.baseMipLevel = 0;
		range.layerCount = 1;
		range.levelCount = 1;
		vkCmdClearDepthStencilImage(vk.frame->cbuf, vk.depthbuf.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, &val, 1, &range);
	}
*/
	
/*
	vkCmdEndRenderPass(vk.frame->cbuf);
	{
		VkRenderPassBeginInfo rpiinfo = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
		VkClearValue	clearvalues[1];
		clearvalues[0].depthStencil.depth = 1.0;
		clearvalues[0].depthStencil.stencil = 0;
		rpiinfo.renderPass = VK_GetRenderPass(RP_CLEARDEPTH);
		rpiinfo.renderArea.offset.x = r_refdef.pxrect.x;
		rpiinfo.renderArea.offset.y = r_refdef.pxrect.y;
		rpiinfo.renderArea.extent.width = r_refdef.pxrect.width;
		rpiinfo.renderArea.extent.height = r_refdef.pxrect.height;
		rpiinfo.framebuffer = vk.frame->backbuf->framebuffer;
		rpiinfo.clearValueCount = 1;
		rpiinfo.pClearValues = clearvalues;
		vkCmdBeginRenderPass(vk.frame->cbuf, &rpiinfo, VK_SUBPASS_CONTENTS_INLINE);
	}
*/
	{
		VkViewport vp[1];
		VkRect2D scissor[1];
		vp[0].x = r_refdef.pxrect.x;
		vp[0].y = r_refdef.pxrect.y;
		vp[0].width = r_refdef.pxrect.width;
		vp[0].height = r_refdef.pxrect.height;
		vp[0].minDepth = 0.0;
		vp[0].maxDepth = 1.0;
		scissor[0].offset.x = r_refdef.pxrect.x;
		scissor[0].offset.y = r_refdef.pxrect.y;
		scissor[0].extent.width = r_refdef.pxrect.width;
		scissor[0].extent.height = r_refdef.pxrect.height;
		vkCmdSetViewport(vk.rendertarg->cbuf, 0, countof(vp), vp);
		if (!keepclip)
			vkCmdSetScissor(vk.rendertarg->cbuf, 0, countof(scissor), scissor);
	}

	VKBE_Set2D(true);

	r_refdef.flipcull = 0;
	if (0)
		Matrix4x4_CM_Orthographic(r_refdef.m_projection_std, 0, vid.fbvwidth, 0, vid.fbvheight, -99999, 99999);
	else
		Matrix4x4_CM_Orthographic(r_refdef.m_projection_std, 0, vid.fbvwidth, vid.fbvheight, 0, -99999, 99999);
	Matrix4x4_Identity(r_refdef.m_view);

	BE_SelectEntity(&r_worldentity);
}

void VK_Set2D(void)
{
	VK_Set2D_Target(VKBE_RT2D_Bound(), false);
}

void VK_Set2D_Rebind(void)
{
	const struct vk_rendertarg *t2d = VKBE_RT2D_Bound();
	// Same 2D target/recording: refresh the viewport and uniforms, but leave its clip alone.
	const qboolean keepclip = t2d && !r_refdef.pxrect.x && !r_refdef.pxrect.y &&
		r_refdef.pxrect.width == t2d->width && r_refdef.pxrect.height == t2d->height &&
		r_refdef.pxrect.maxheight == t2d->height && vid.fbpwidth == t2d->width &&
		vid.fbpheight == t2d->height && vid.fbvwidth == t2d->width && vid.fbvheight == t2d->height;
	VK_Set2D_Target(t2d, keepclip);
}

static void VK_Shutdown_PostProc(void)
{
	unsigned int i;
	if (vk.device)
	{
		for (i = 0; i < countof(postproc); i++)
			VKBE_RT_Gen(&postproc[i], NULL, 0, 0, true, RT_IMAGEFLAGS);
		for (i = 0; i < countof(vkfsr_rt); i++)	//FTESurf Patch 2371
			VKBE_RT_Gen(&vkfsr_rt[i], NULL, 0, 0, true, RT_IMAGEFLAGS);
		VKBE_RT_Gen(&vkspeedblur_rt, NULL, 0, 0, true, RT_IMAGEFLAGS);
		VK_R_BloomShutdown();
	}

	// The shader registry is freed even when Wayland retains the Vulkan state.
	vk.scenepp_rescale = NULL;
	vkfsr_easu = vkfsr_rcas = NULL;	//FTESurf Patch 2371
	vkdlss.signal = vkdlss.restore = NULL;	//P2671: registry-owned shaders
	vk.scenepp_waterwarp = NULL;
	vk.scenepp_antialias = NULL;
	memset(&vktaa, 0, sizeof(vktaa));	//rt/$taa0/1 and the resolve shaders go with the registry
	memset(&speedblur, 0, sizeof(speedblur));
	vkspeedblur_shader[0] = vkspeedblur_shader[1] = NULL;
	R_UnloadShader(vkmotion.write);
	R_UnloadShader(vkmotion.preview);
	memset(&vkmotion, 0, sizeof(vkmotion));
	VKBE_ForgetObjectMotion();	//FTESurf Patch 3014
	if (vk_sourceoverlay_shader)
		R_UnloadShader(vk_sourceoverlay_shader);
	vk_sourceoverlay_shader = NULL;
	vk_sourceoverlay_name[0] = '\0';
}
static void VK_Init_PostProc(void)
{
	texid_t scenepp_texture_warp, scenepp_texture_edge;
	//this block liberated from the opengl code
	{
#define PP_WARP_TEX_SIZE 64
#define PP_AMP_TEX_SIZE 64
#define PP_AMP_TEX_BORDER 4
		int i, x, y;
		unsigned char pp_warp_tex[PP_WARP_TEX_SIZE*PP_WARP_TEX_SIZE*4];
		unsigned char pp_edge_tex[PP_AMP_TEX_SIZE*PP_AMP_TEX_SIZE*4];

//		scenepp_postproc_cube = r_nulltex;

//		TEXASSIGN(sceneblur_texture, Image_CreateTexture("***postprocess_blur***", NULL, 0));

		TEXASSIGN(scenepp_texture_warp, Image_CreateTexture("***postprocess_warp***", NULL, IF_NOMIPMAP|IF_NOGAMMA|IF_LINEAR));
		TEXASSIGN(scenepp_texture_edge, Image_CreateTexture("***postprocess_edge***", NULL, IF_NOMIPMAP|IF_NOGAMMA|IF_LINEAR));

		// init warp texture - this specifies offset in
		for (y=0; y<PP_WARP_TEX_SIZE; y++)
		{
			for (x=0; x<PP_WARP_TEX_SIZE; x++)
			{
				float fx, fy;

				i = (x + y*PP_WARP_TEX_SIZE) * 4;

				fx = sin(((double)y / PP_WARP_TEX_SIZE) * M_PI * 2);
				fy = cos(((double)x / PP_WARP_TEX_SIZE) * M_PI * 2);

				pp_warp_tex[i  ] = (fx+1.0f)*127.0f;
				pp_warp_tex[i+1] = (fy+1.0f)*127.0f;
				pp_warp_tex[i+2] = 0;
				pp_warp_tex[i+3] = 0xff;
			}
		}

		Image_Upload(scenepp_texture_warp, TF_RGBX32, pp_warp_tex, NULL, PP_WARP_TEX_SIZE, PP_WARP_TEX_SIZE, 1, IF_LINEAR|IF_NOMIPMAP|IF_NOGAMMA);

		// TODO: init edge texture - this is ampscale * 2, with ampscale calculated
		// init warp texture - this specifies offset in
		for (y=0; y<PP_AMP_TEX_SIZE; y++)
		{
			for (x=0; x<PP_AMP_TEX_SIZE; x++)
			{
				float fx = 1, fy = 1;

				i = (x + y*PP_AMP_TEX_SIZE) * 4;

				if (x < PP_AMP_TEX_BORDER)
				{
					fx = (float)x / PP_AMP_TEX_BORDER;
				}
				if (x > PP_AMP_TEX_SIZE - PP_AMP_TEX_BORDER)
				{
					fx = (PP_AMP_TEX_SIZE - (float)x) / PP_AMP_TEX_BORDER;
				}
				
				if (y < PP_AMP_TEX_BORDER)
				{
					fy = (float)y / PP_AMP_TEX_BORDER;
				}
				if (y > PP_AMP_TEX_SIZE - PP_AMP_TEX_BORDER)
				{
					fy = (PP_AMP_TEX_SIZE - (float)y) / PP_AMP_TEX_BORDER;
				}

				//avoid any sudden changes.
				fx=sin(fx*M_PI*0.5);
				fy=sin(fy*M_PI*0.5);

				//lame
				fx = fy = min(fx, fy);

				pp_edge_tex[i  ] = fx * 255;
				pp_edge_tex[i+1] = fy * 255;
				pp_edge_tex[i+2] = 0;
				pp_edge_tex[i+3] = 0xff;
			}
		}

		Image_Upload(scenepp_texture_edge, TF_RGBX32, pp_edge_tex, NULL, PP_AMP_TEX_SIZE, PP_AMP_TEX_SIZE, 1, IF_LINEAR|IF_NOMIPMAP|IF_NOGAMMA);
	}


	vk.scenepp_waterwarp = R_RegisterShader("waterwarp", SUF_NONE,
		"{\n"
			"program underwaterwarp\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
			"{\n"
				"map $upperoverlay\n"
			"}\n"
			"{\n"
				"map $loweroverlay\n"
			"}\n"
		"}\n"
		);
	vk.scenepp_waterwarp->defaulttextures->upperoverlay = scenepp_texture_warp;
	vk.scenepp_waterwarp->defaulttextures->loweroverlay = scenepp_texture_edge;

	vk.scenepp_antialias = R_RegisterShader("fte_ppantialias", 0, 
		"{\n"
			"program fxaa\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
		"}\n"
		);
}



// Match GLR_RenderScene's entity lifetime for every independent walk,
// including successive cubemap faces, VR eyes and CSQC render targets.
// R_DrawSkyroom also uses r_visdynamic to keep the original dynamic prefix.
qboolean vk_scene_census;
static void VK_R_DrawScene(qboolean census)
{
	const qboolean parentcensus = vk_scene_census;
	const int count = cl_numvisedicts;
	const int dynamic = r_visdynamic;
	const int from = r_refdef.visskipfrom, to = r_refdef.visskipto;
	double start;
	int draws;

	vk_scene_census = census;
	r_visdynamic = count;
	r_refdef.visskipfrom = r_refdef.visskipto = 0;
	if (census)
	{
		r_vs_frames++;
		r_vs_views[0]++;
		r_vs_capviews = 0;
		R_ViewStatsEnter(0, &start, &draws);
	}
	Surf_DrawWorld();
	if (census)
	{
		R_ViewStatsLeave(0, start, draws, 0);
		r_vs_caphist[min(r_vs_capviews, 3u)]++;
	}
	RQ_RenderBatchClear();
	cl_numvisedicts = count;
	r_refdef.visskipfrom = from;
	r_refdef.visskipto = to;
	r_visdynamic = dynamic;
	vk_scene_census = parentcensus;
}

static qboolean VK_R_RenderScene_Cubemap(struct vk_rendertarg *fb)
{
	int cmapsize = 512;
	int i;
	static vec3_t ang[6] =
				{	{0, -90, 0}, {0, 90, 0},
					{90, 0, 0}, {-90, 0, 0},
					{0, 0, 0}, {0, -180, 0}	};
	vec3_t saveang;
	vec3_t saveorg;

	vrect_t vrect;
	pxrect_t prect;
	extern cvar_t ffov;

	shader_t *shader;
	int facemask;
	extern cvar_t r_projection;
	int osm;
	struct vk_rendertarg_cube *rtc = &vk_rt_cubemap;
	qboolean initfaces;
	const qboolean offscreen = fb != vk.rendertarg;

	// Ordinary perspective does not use the cubemap projection shaders.
	// Updating their ffov here would invalidate every pipeline on the first
	// view (and again on FOV changes), just after map preparation.
	if (r_projection.ival == PROJ_STANDARD)
		return false;

	if (!*ffov.string || !strcmp(ffov.string, "0"))
	{
		if (ffov.vec4[0] != scr_fov.value)
		{
			ffov.value = ffov.vec4[0] = scr_fov.value;
			Shader_NeedReload(false);	//gah!
		}
	}

	facemask = 0;
	switch(r_projection.ival)
	{
	default:	//invalid.
		return false;
	case PROJ_STEREOGRAPHIC:
		shader = R_RegisterShader("postproc_stereographic", SUF_NONE,
				"{\n"
					"program postproc_stereographic\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		facemask |= 1<<4; /*front view*/
		if (ffov.value > 70)
		{
			facemask |= (1<<0) | (1<<1); /*side/top*/
			if (ffov.value > 85)
				facemask |= (1<<2) | (1<<3); /*bottom views*/
			if (ffov.value > 300)
				facemask |= 1<<5; /*back view*/
		}
		break;
	case PROJ_FISHEYE:
		shader = R_RegisterShader("postproc_fisheye", SUF_NONE,
				"{\n"
					"program postproc_fisheye\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		//fisheye view sees up to a full sphere
		facemask |= 1<<4; /*front view*/
		if (ffov.value > 77)
			facemask |= (1<<0) | (1<<1) | (1<<2) | (1<<3); /*side/top/bottom views*/
		if (ffov.value > 270)
			facemask |= 1<<5; /*back view*/
		break;
	case PROJ_PANORAMA:
		shader = R_RegisterShader("postproc_panorama", SUF_NONE,
				"{\n"
					"program postproc_panorama\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		//panoramic view needs at most the four sides
		facemask |= 1<<4; /*front view*/
		if (ffov.value > 90)
		{
			facemask |= (1<<0) | (1<<1); /*side views*/
			if (ffov.value > 270)
				facemask |= 1<<5; /*back view*/
		}
		facemask = 0x3f;
		break;
	case PROJ_LAEA:
		shader = R_RegisterShader("postproc_laea", SUF_NONE,
				"{\n"
					"program postproc_laea\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		facemask |= 1<<4; /*front view*/
		if (ffov.value > 90)
		{
			facemask |= (1<<0) | (1<<1) | (1<<2) | (1<<3); /*side/top/bottom views*/
			if (ffov.value > 270)
				facemask |= 1<<5; /*back view*/
		}
		break;

	case PROJ_EQUIRECTANGULAR:
		shader = R_RegisterShader("postproc_equirectangular", SUF_NONE,
				"{\n"
					"program postproc_equirectangular\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		facemask = 0x3f;
#if 0
		facemask |= 1<<4; /*front view*/
		if (ffov.value > 90)
		{
			facemask |= (1<<0) | (1<<1) | (1<<2) | (1<<3); /*side/top/bottom views*/
			if (ffov.value > 270)
				facemask |= 1<<5; /*back view*/
		}
#endif
		break;
	case PROJ_PANINI:
		shader = R_RegisterShader("postproc_panini", SUF_NONE,
				"{\n"
					"program postproc_panini\n"
					"{\n"
						"map $sourcecube\n"
					"}\n"
				"}\n"
				);

		facemask |= 1<<4; /*front view*/
		if (ffov.value > 70)
		{
			facemask |= (1<<0) | (1<<1); /*side/top*/
			if (ffov.value > 85)
				facemask |= (1<<2) | (1<<3); /*bottom views*/
			if (ffov.value > 300)
				facemask |= 1<<5; /*back view*/
		}
		break;
	}

	if (!shader || !shader->prog)
		return false;	//erk. shader failed.

	//FIXME: we should be able to rotate the view

	vrect = r_refdef.vrect;
	prect = r_refdef.pxrect;
//	prect.x = (vrect.x * vid.pixelwidth)/vid.width;
//	prect.width = (vrect.width * vid.pixelwidth)/vid.width;
//	prect.y = (vrect.y * vid.pixelheight)/vid.height;
//	prect.height = (vrect.height * vid.pixelheight)/vid.height;

	if (sh_config.texture_non_power_of_two_pic)
	{
		cmapsize = prect.width > prect.height?prect.width:prect.height;
		if (cmapsize > 4096)//sh_config.texture_maxsize)
			cmapsize = 4096;//sh_config.texture_maxsize;
	}


	r_refdef.flags |= RDF_FISHEYE;
	vid.fbpwidth = vid.fbpheight = cmapsize;

	//FIXME: gl_max_size

	VectorCopy(r_refdef.vieworg, saveorg);
	VectorCopy(r_refdef.viewangles, saveang);
	saveang[2] = 0;

	osm = r_refdef.stereomethod;
	r_refdef.stereomethod = STEREO_OFF;

	initfaces = rtc->size != cmapsize;
	VKBE_RT_Gen_Cube(rtc, cmapsize);

	vrect = r_refdef.vrect;	//save off the old vrect

	r_refdef.vrect.width = (cmapsize * vid.fbvwidth) / vid.fbpwidth;
	r_refdef.vrect.height = (cmapsize * vid.fbvheight) / vid.fbpheight;
	r_refdef.vrect.x = 0;
	r_refdef.vrect.y = prect.y;

	ang[0][0] = -saveang[0];
	ang[0][1] = -90;
	ang[0][2] = -saveang[0];

	ang[1][0] = -saveang[0];
	ang[1][1] = 90;
	ang[1][2] = saveang[0];
	ang[5][0] = -saveang[0]*2;

	//in theory, we could use a geometry shader to duplicate the polygons to each face.
	//that would of course require that every bit of glsl had such a geometry shader.
	//it would at least reduce cpu load quite a bit.
	for (i = 0; i < 6; i++)
	{
		if (!(facemask & (1<<i)) && !initfaces)
			continue;

		VKBE_RT_Begin(&rtc->face[i]);
		// The sampler's view covers every layer, including faces this mode omits.
		if (!(facemask & (1<<i)))
		{
			VKBE_RT_End(&rtc->face[i]);
			continue;
		}

		r_refdef.fov_x = 90;
		r_refdef.fov_y = 90;
		r_refdef.viewangles[0] = saveang[0]+ang[i][0];
		r_refdef.viewangles[1] = saveang[1]+ang[i][1];
		r_refdef.viewangles[2] = saveang[2]+ang[i][2];


		VK_SetupViewPortProjection(true, NULL, NULL, NULL);

		/*if (!vk.rendertarg->depthcleared)
		{
			VkClearAttachment clr;
			VkClearRect rect;
			clr.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			clr.clearValue.depthStencil.depth = 1;
			clr.clearValue.depthStencil.stencil = 0;
			clr.colorAttachment = 1;
			rect.rect.offset.x = r_refdef.pxrect.x;
			rect.rect.offset.y = r_refdef.pxrect.y;
			rect.rect.extent.width = r_refdef.pxrect.width;
			rect.rect.extent.height = r_refdef.pxrect.height;
			rect.layerCount = 1;
			rect.baseArrayLayer = 0;
			vkCmdClearAttachments(vk.frame->cbuf, 1, &clr, 1, &rect);
			vk.rendertarg->depthcleared = true;
		}*/

		VKBE_SelectEntity(&r_worldentity);

		R_SetFrustum (r_refdef.m_projection_std, r_refdef.m_view);
		RQ_BeginFrame();
//		if (!(r_refdef.flags & RDF_NOWORLDMODEL))
//		{
//			if (cl.worldmodel)
//				P_DrawParticles ();
//		}
		VK_R_DrawScene(false);

		vk.rendertarg->depthcleared = false;

		if (R2D_Flush)
			Con_Printf("no flush\n");

		VKBE_RT_End(&rtc->face[i]);
	}

	r_refdef.vrect = vrect;
	r_refdef.pxrect = prect;
	VectorCopy(saveorg, r_refdef.vieworg);
	r_refdef.stereomethod = osm;

	if (offscreen)
		VKBE_RT_Begin(fb);
	VK_Set2D_Target(offscreen ? fb : NULL, false);

	shader->defaulttextures->reflectcube = &rtc->q_colour;

	if (offscreen)
		R2D_ProjectionImage(0, 0, vid.fbvwidth, vid.fbvheight, vrect.width, vrect.height, shader);
	else
		R2D_ProjectionImage(vrect.x, vrect.y, vrect.width, vrect.height, vrect.width, vrect.height, shader);

	if (R2D_Flush)
		R2D_Flush();
	if (offscreen)
	{
		VKBE_RT_End(fb);
		VK_Set2D();
	}

	return true;
}

void VK_R_RenderEye(texid_t image, const pxrect_t *viewport, const vec4_t fovoverride, const float projmatrix[16], const float eyematrix[12])
{
	struct vk_rendertarg *rt;

	VK_SetupViewPortProjection(false, eyematrix, fovoverride, projmatrix);

	rt = &postproc[postproc_buf++%countof(postproc)];
	rt->flat = false;
	rt->rpassflags |= RP_VR;
	VKBE_RT_Gen(rt, image?image->vkimage:NULL, 320, 200, false, RT_IMAGEFLAGS);
	VKBE_RT_Begin(rt);


	if (!vk.rendertarg->depthcleared)
	{
		VkClearAttachment clr;
		VkClearRect rect;
		clr.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		clr.clearValue.depthStencil.depth = 1;
		clr.clearValue.depthStencil.stencil = 0;
		clr.colorAttachment = 1;
		rect.rect.offset.x = r_refdef.pxrect.x;
		rect.rect.offset.y = r_refdef.pxrect.y;
		rect.rect.extent.width = r_refdef.pxrect.width;
		rect.rect.extent.height = r_refdef.pxrect.height;
		rect.layerCount = 1;
		rect.baseArrayLayer = 0;
		vkCmdClearAttachments(vk.rendertarg->cbuf, 1, &clr, 1, &rect);
		vk.rendertarg->depthcleared = true;
	}

	VKBE_SelectEntity(&r_worldentity);

	R_SetFrustum (r_refdef.m_projection_std, r_refdef.m_view);
	RQ_BeginFrame();
//	if (!(r_refdef.flags & RDF_NOWORLDMODEL))
//	{
//		if (cl.worldmodel)
//			P_DrawParticles ();
//	}
	VK_R_DrawScene(false);

	vk.rendertarg->depthcleared = false;

	VKBE_RT_End(rt);
	rt->rpassflags &= ~RP_VR;
}

// Source HDR auto-exposure. One sparse transfer at most every 100 ms, with
// reuse only after the enclosing frame's fence. No wait or full-frame readback.
static struct
{
	VkBuffer buffer;
	VkDeviceMemory memory;
	const qbyte *mapped;
	VkDeviceSize capacity;
	const model_t *world;
	int servercount, framecount;
	double lastread, lastframe;
	vec3_t sampledorg;
	unsigned int generation;
	float target;
	qboolean pending;
} vkae;

static void VKAE_ReleaseBuffer(void)
{
	++vkae.generation;
	if (vkae.mapped)
		vkUnmapMemory(vk.device, vkae.memory);
	if (vkae.buffer)
		vkDestroyBuffer(vk.device, vkae.buffer, vkallocationcb);
	if (vkae.memory)
		vkFreeMemory(vk.device, vkae.memory, vkallocationcb);
	vkae.buffer = VK_NULL_HANDLE;
	vkae.memory = VK_NULL_HANDLE;
	vkae.mapped = NULL;
	vkae.capacity = 0;
}

static void VKAE_Reset(void)
{
	++vkae.generation;
	vkae.world = NULL;
	vkae.framecount = -1;
	vkae.lastframe = vkae.lastread = 0;
	r_autoexposure_value = r_autoexposure_sky.value = vkae.target = 1;
	Cvar_ForceSet(&r_autoexposure_current, "1 (off)");
}

static qboolean VKAE_Begin(void)
{
	double now, dt;
	float fixed = R_FixedExposure();
	if (!vk_source_autoexposure.ival || !r_autoexposure.ival || !cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEHDR) || vid.vr)
	{
		if (vkae.world)
			VKAE_Reset();
		return false;
	}
	if (r_refdef.recurse || (r_refdef.flags & RDF_NOWORLDMODEL) || !vk.frame || vk.rendertarg != vk.window ||
		r_refdef.vrect.width < vid.width/2 || r_refdef.vrect.height < vid.height/2)
		return false;
	if (cl.worldmodel != vkae.world || cl.servercount != vkae.servercount)
	{
		VKAE_Reset();
		vkae.world = cl.worldmodel;
		vkae.servercount = cl.servercount;
	}
	if (vkae.framecount == host_framecount)
		return false;
	vkae.framecount = host_framecount;
	now = R_SourceExposureClock();	//FTESurf Patch 2318: the frame clock (a capture's forced step), not the wall
	dt = bound(0, now - vkae.lastframe, 0.25);
	vkae.lastframe = now;
	r_autoexposure_value += (vkae.target - r_autoexposure_value) * (1 - exp(-max(0, r_autoexposure_rate.value) * dt));
	r_autoexposure_sky.value = pow(r_autoexposure_value * fixed, 1/2.2);
	return !vkae.pending && R_SourceExposureSampleDue(now, vkae.lastread, vkae.sampledorg);
}

static qboolean VKAE_EnsureBuffer(VkDeviceSize size)
{
	const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	VkBuffer buffer;
	VkDeviceMemory memory;
	void *map;
	if (size <= vkae.capacity)
		return true;
	VKAE_ReleaseBuffer();
	bci.size = size;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	if (vkCreateBuffer(vk.device, &bci, vkallocationcb, &buffer) != VK_SUCCESS)
		return false;
	vkae.buffer = buffer;
	vkGetBufferMemoryRequirements(vk.device, buffer, &req);
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
	if (ai.memoryTypeIndex == ~0u)
		ai.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, host);
	if (ai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.device, &ai, vkallocationcb, &memory) != VK_SUCCESS)
		goto fail;
	vkae.memory = memory;
	if (vkBindBufferMemory(vk.device, buffer, memory, 0) != VK_SUCCESS ||
		vkMapMemory(vk.device, memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS)
		goto fail;
	vkae.mapped = map;
	vkae.capacity = size;
	return true;
fail:
	VKAE_ReleaseBuffer();
	return false;
}

struct vkae_read
{
	unsigned int generation;
	int width;
	qboolean bgra;
	qboolean half;	//FTESurf Patch 3012: half floats, from HDR's stand-in for the window
	float exposure;
};

static void VKAE_Complete(void *data)
{
	const struct vkae_read *read = data;
	vkae.pending = false;
	if (read->generation == vkae.generation && vk_source_autoexposure.ival && r_autoexposure.ival &&
		vkae.world == cl.worldmodel && vkae.servercount == cl.servercount)
	{
		static qbyte px[SOURCE_AE_ROWS][SOURCE_AE_COLS][4];
		float measured;
		if (read->half)
		{	//only the pixels the meter looks at, which are then the whole width
			int r, c, i;
			for (r = 0; r < SOURCE_AE_ROWS; r++)
				for (c = 0; c < SOURCE_AE_COLS; c++)
					for (i = 0; i < 3; i++)
						px[r][c][i] = VK_HDR_Byte(((const unsigned short*)vkae.mapped)[(r * read->width + (c*2+1) * read->width / (SOURCE_AE_COLS*2)) * 4 + i]);
			measured = R_SourceExposureMeasure(px[0][0], SOURCE_AE_COLS, false, read->exposure);
		}
		else
			measured = R_SourceExposureMeasure(vkae.mapped, read->width, read->bgra, read->exposure);
		R_SourceExposureApply(&vkae.target, measured, vkae.lastread, vkae.lastframe);
		R_SourceExposureTrace("VK", "consume", vkae.lastread, read->exposure, vkae.target);
	}
}

static qboolean VKAE_Copy(struct vk_rendertarg *screen, struct vk_rendertarg *source, int x, int y, int width, int height)
{
	const qboolean onscreen = screen == source;
	const VkAccessFlags srcaccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	const VkPipelineStageFlags attachment = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
	const VkPipelineStageFlags depth = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkImageLayout layout = onscreen ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : source->colour.layout;
	VkCommandBuffer cmd = screen->cbuf;
	VkBufferImageCopy rows[SOURCE_AE_ROWS] = {0};
	VkMemoryBarrier tohost = {VK_STRUCTURE_TYPE_MEMORY_BARRIER}, resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	struct vkae_read read;
	int r;

	read.half = onscreen && vkhdr.on && (source->rpassflags & RP_FP16);
	if ((!read.half && (source->rpassflags & RP_COLOURMASK)) || (source->rpassflags & RP_VR) || (screen->rpassflags & RP_PRESENTABLE) ||
		(!onscreen && layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
		x < 0 || y < 0 || width < SOURCE_AE_COLS || height < SOURCE_AE_ROWS ||
		x + width > source->width || y + height > source->height)
		return false;
	switch (vk.backbufformat)
	{
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
		read.bgra = true;
		break;
	case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
		read.bgra = false;
		break;
	default:
		return false;
	}
	if (!VKAE_EnsureBuffer((VkDeviceSize)width * (read.half ? 8 : 4) * SOURCE_AE_ROWS))
		return false;
	read.generation = vkae.generation;
	read.width = width;
	read.exposure = max(r_autoexposure_value * R_FixedExposure(), 0.01f);
	if (vid.flags & VID_SRGBAWARE)
		read.exposure = pow(read.exposure, 1/2.2);

	if (R2D_Flush)
		R2D_Flush();
	vkCmdEndRenderPass(cmd);
	set_image_layout(cmd, source->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, layout, srcaccess,
		attachment, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	for (r = 0; r < SOURCE_AE_ROWS; ++r)
	{
		rows[r].bufferOffset = (VkDeviceSize)r * width * (read.half ? 8 : 4);
		rows[r].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		rows[r].imageSubresource.layerCount = 1;
		rows[r].imageOffset.x = x;
		rows[r].imageOffset.y = y + height - 1 - (r*2+1) * height / (SOURCE_AE_ROWS*2);
		rows[r].imageExtent = (VkExtent3D){width, 1, 1};
	}
	vkCmdCopyImageToBuffer(cmd, source->colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkae.buffer, countof(rows), rows);
	set_image_layout(cmd, source->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, layout,
		onscreen ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | srcaccess : VK_ACCESS_SHADER_READ_BIT, onscreen ? attachment : shaders);
	tohost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	tohost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &tohost, 0, NULL, 0, NULL);
	// Preserve colour/depth for HUD or the remaining postprocessing passes.
	resume.srcAccessMask = srcaccess | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	vkCmdPipelineBarrier(cmd, attachment | depth, attachment | depth, 0, 1, &resume, 0, NULL, 0, NULL);
	vkCmdBeginRenderPass(cmd, &screen->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
	vkae.pending = true;
	vkae.lastread = vkae.lastframe;
	VectorCopy(r_refdef.vieworg, vkae.sampledorg);
	R_SourceExposureTrace("VK", "issue", vkae.lastread, read.exposure, vkae.target);
	VK_AtFrameEnd(VKAE_Complete, &read, sizeof(read));
	return true;
}

static struct vk_rendertarg *VK_PostProcessTarget(struct vk_rendertarg *source,
	struct vk_rendertarg *screen, const pxrect_t *rect, const char *pass)
{
	extern cvar_t r_capturelog;
	struct vk_rendertarg *target = screen;
	if (r_refdef.flags & RDF_ALLPOSTPROC)
	{
		// Chain at output resolution, never sample the target being written.
		do
			target = &postproc[postproc_buf++ % countof(postproc)];
		while (target == source);
		// Like GL, keep HDR values through all intermediate post passes.
		// In particular the following bloom filter must see highlights above 1.
		target->rpassflags = source->rpassflags & RP_COLOURMASK;
		target->flat = true;	//FTESurf Patch 3018
		target->name = pass;
		VKBE_RT_Gen(target, NULL, rect->width, rect->height, false, RT_IMAGEFLAGS);
	}
	if (r_capturelog.ival && !r_refdef.recurse)
		Con_Printf("[capture] VK post %s %ux%u -> %ix%i\n", pass, source->width, source->height, rect->width, rect->height);
	return target;
}

// P2403: finish all scratch passes before opening the composite's destination.
static struct vk_rendertarg *VK_BloomPass(struct vk_rendertarg *rt, struct vk_rendertarg *screen,
	const pxrect_t *rect, qboolean *sampleexposure)
{
	shader_t *composite;
	r_refdef.flags &= ~RDF_BLOOM;
	if (!r_refdef.vrect.width || !r_refdef.vrect.height)
		return rt;
	if (*sampleexposure && r_autoexposure_prebloom.ival && rt != screen)
	{
		if (rt->rpassflags & RP_COLOURMASK)
		{
			// Use a display-format preview only for the 8-bit exposure sampler.
			shader_t *preview = R_RegisterShader("fte_ae_preview", 0,
				"{ program default2d { map $sourcecolour nodepthtest } }");
			vk.sourcecolour = &rt->q_colour;
			R2D_ImageColours(1, 1, 1, 1);
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height,
				0, 0, 1, 1, preview);
			*sampleexposure = !VKAE_Copy(screen, screen, rect->x, rect->y, rect->width, rect->height);
		}
		else
			*sampleexposure = !VKAE_Copy(screen, rt, 0, 0, rt->width, rt->height);
	}
	composite = VK_PrepareBloom(&rt->q_colour);
	rt = VK_PostProcessTarget(rt, screen, rect, "bloom");
	if (rt != screen)
		VKBE_RT_Begin(rt);
	R2D_ScalePic(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, composite);
	R2D_Flush();
	if (rt != screen)
		VKBE_RT_End(rt);
	return rt;
}

//FTESurf Patch 2371: r_upscale's FSR 1 (GL's Patch 2365) with shaders/vulkan/ftesurf_fsr.glsl. As GL: after r_taa (which
//does not run at a render scale), before the other post passes, which already run at the output rect
//(VK_PostProcessTarget): EASU to that rect, then RCAS unless r_upscale_sharpen is 0, straight to the screen if no post pass
//follows (it reads one texel per pixel, and the screen's rect is EASU's size).
extern cvar_t r_upscale, r_upscale_sharpen;
static shader_t *VK_FSR_Shader(const char *name, const char *program)
{
	return R_RegisterShader(name, SUF_NONE, va(
		"{\n"
			"program %s\n"
			"affine\n"
			"{\n"
				"map $sourcecolour\n"
				"nodepthtest\n"
			"}\n"
		"}\n", program));
}
//FTESurf Patch 2697: time DLSS SR and FSR for vk_gpu_profile, in command buffers of its own (a render pass is open in
//theirs). FSR 1's last pass can be in the screen's, which counts as backbuffer time.
static void VK_ProfileUpscale(qboolean end)
{
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkCommandBuffer cmd;
	if (!vk.frame || !vk.frame->profileactive || r_refdef.recurse || vk.frame->profileupscaled)
		return;
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	cmd = VK_AllocFrameCBuf();
	vkBeginCommandBuffer(cmd, &begin);
	if (!end)
		vkCmdResetQueryPool(cmd, vk.frame->profilepool, VK_PROFILE_UPSCALE, 2);
	vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->profilepool, VK_PROFILE_UPSCALE + !!end);
	vkEndCommandBuffer(cmd);
	VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	vk.frame->profileupscaled = end;
}
static struct vk_rendertarg *VK_FSR_Pass(struct vk_rendertarg *source, struct vk_rendertarg *screen, const pxrect_t *rect)
{
	extern cvar_t r_capturelog;
	const qboolean final = !(r_refdef.flags & RDF_ALLPOSTPROC);
	qboolean sharpen = r_upscale_sharpen.value > 0;
	struct vk_rendertarg *up = &vkfsr_rt[0], *sharp = &vkfsr_rt[1];

	if (rect->width <= 0 || rect->height <= 0 ||
		((unsigned int)rect->width <= source->width && (unsigned int)rect->height <= source->height))
		return source;
	if (!vkfsr_easu)
		vkfsr_easu = VK_FSR_Shader("fte_fsr_easu", "ftesurf_fsr");
	if (!vkfsr_easu || !vkfsr_easu->prog)
		return source;
	if (sharpen && !vkfsr_rcas)
		vkfsr_rcas = VK_FSR_Shader("fte_fsr_rcas", "ftesurf_fsr#RCAS");
	sharpen = sharpen && vkfsr_rcas && vkfsr_rcas->prog;
	if (r_capturelog.ival && !r_refdef.recurse)
		Con_Printf("[capture] VK fsr %ux%u -> %ix%i%s\n", source->width, source->height, rect->width, rect->height,
			sharpen ? (final ? " rcas-final" : " rcas") : "");

	up->rpassflags = source->rpassflags & RP_COLOURMASK;	//the scene's precision, without its multisampling
	up->flat = sharp->flat = true;
	up->name = sharp->name = "FSR 1";
	VKBE_RT_Gen(up, NULL, rect->width, rect->height, false, RT_IMAGEFLAGS);
	vk.sourcecolour = &source->q_colour;
	VKBE_RT_Begin(up);
	R2D_ImageColours(1, 1, 1, 1);
	R2D_ScalePic(0, 0, vid.width, vid.height, vkfsr_easu);	//the whole target (the view's size), as bloom's targets
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RT_End(up);
	if (!sharpen)
		return up;

	vk.sourcecolour = &up->q_colour;
	if (final)
	{
		R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, vkfsr_rcas);
		if (R2D_Flush)
			R2D_Flush();
		return screen;
	}
	sharp->rpassflags = up->rpassflags;
	VKBE_RT_Gen(sharp, NULL, rect->width, rect->height, false, RT_IMAGEFLAGS);
	VKBE_RT_Begin(sharp);
	R2D_ScalePic(0, 0, vid.width, vid.height, vkfsr_rcas);
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RT_End(sharp);
	return sharp;
}

extern cvar_t r_scenedepth, r_scenedepth_drawn;	//FTESurf Patch 1230
extern cvar_t r_hdr_framebuffer;	//FTESurf Patch 2491
static void VK_SceneDepthDrawn(int v)
{	//only on change: this runs every screen view
	if (r_scenedepth_drawn.ival != v)
		Cvar_ForceSetValue(&r_scenedepth_drawn, v);
}

/*FTESurf Patch 2489: under vid_multisample, sample 0 of the scene's depth (GL's depth blit keeps it) drawn into
  rt/$lastgameviewdepth as one 32-bit float channel, by ftesurf_depthms over a full-target quad, as VK_TAA_Pass reads it.
  A pass that texelFetches the scene depth reads the same window depth as from the single-sampled depth copy.*/
static qboolean VK_SceneDepthResolveFails(int why)
{	//developer: each reason once (r_scenedepth_drawn stays 0 and the game's pass fails closed)
	static unsigned int said;
	static const char *const reason[] = {"no shader-readable multisampled depth", "no R32F render target support",
		"rt/$lastgameviewdepth was not created", "ftesurf_depthms is missing", "the float target could not be bound"};
	if (!(said & (1u<<why)))
	{
		said |= 1u<<why;
		Con_DPrintf(CON_WARNING "r_scenedepth under vid_multisample: %s\n", reason[why]);
	}
	return false;
}
static qboolean VK_SceneDepthResolve(struct vk_rendertarg *rt)
{
	VkFormatProperties props;
	shader_t *sh;
	texid_t tex, olddepth;
	vkGetPhysicalDeviceFormatProperties(vk.gpu, VK_FORMAT_R32_SFLOAT, &props);
	//a multisampled target's depth is left by its render pass as an attachment, untracked (VKBE_RT_Begin tracks only
	//single-sampled sampled targets; UNDEFINED here): VK_TAA_DepthLayout takes it from there, as for r_taa
	if (!rt->depth.image || !rt->depth.view || rt->depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)
		return VK_SceneDepthResolveFails(0);
	if ((props.optimalTilingFeatures & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) !=
			(VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
		return VK_SceneDepthResolveFails(1);
	tex = R2D_RT_Configure("rt/$lastgameviewdepth", rt->width, rt->height, PTI_R32F, IF_NOMIPMAP|IF_CLAMP|IF_RENDERTARGET|IF_NOSRGB|IF_NEAREST);
	sh = R_RegisterShader("fte_scenedepthms", SUF_NONE,
		"{\n"
			"program ftesurf_depthms\n"
			"affine\n"
			"{\n"
				"map $sourcedepth\n"
				"nodepthtest\n"
			"}\n"
		"}\n");
	if (!TEXVALID(tex) || !tex->vkimage || tex->vkimage->width != rt->width || tex->vkimage->height != rt->height)
		return VK_SceneDepthResolveFails(2);
	if (!sh || !sh->prog)
		return VK_SceneDepthResolveFails(3);
	if (!VKBE_RT2D_BindTexture(tex))
		return VK_SceneDepthResolveFails(4);
	VK_TAA_DepthLayout(rt, true);
	olddepth = vk.sourcedepth;
	vk.sourcedepth = &rt->q_depth;
	R2D_ImageColours(1, 1, 1, 1);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, sh);
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RT2D_Release();
	vk.sourcedepth = olddepth;
	VK_TAA_DepthLayout(rt, false);
	{
		static qboolean said;
		if (!said)
			Con_DPrintf("r_scenedepth under vid_multisample: sample 0 kept (%ux%u)\n", rt->width, rt->height);
		said = true;
	}
	return true;
}

/*FTESurf Patch 1230 (gl_rmain.c): rt/$lastgameviewdepth for CSQC passes after this view (cl_inventory.qc's aura).
  GL renders the scene into it; here the scene target's own depth is copied into it, by a command buffer submitted
  right after the scene's and so ahead of any CSQC target that samples it. False: nothing copied.*/
static qboolean VK_SceneDepthKeep(struct vk_rendertarg *rt)
{
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	const VkImageAspectFlags aspect = VKBE_DepthAspect();
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkImageCopy region = {{0}};
	VkCommandBuffer cbuf;
	uploadfmt_t fmt;
	texid_t tex;
	vk_image_t *dst;

	//multisampled depth cannot be copied into a single-sampled texture: draw its sample 0 instead (P2489)
	if (rt->rpassflags & RP_MULTISAMPLE)
		return VK_SceneDepthResolve(rt);
	switch (vk.depthformat)
	{
	case VK_FORMAT_D16_UNORM:			fmt = PTI_DEPTH16;		break;
	case VK_FORMAT_X8_D24_UNORM_PACK32:	fmt = PTI_DEPTH24;		break;
	case VK_FORMAT_D24_UNORM_S8_UINT:	fmt = PTI_DEPTH24_8;	break;
	case VK_FORMAT_D32_SFLOAT:			fmt = PTI_DEPTH32;		break;
	default:							return false;
	}
	if (!rt->depth.image || rt->depth.layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
		return false;
	tex = R2D_RT_Configure("rt/$lastgameviewdepth", rt->width, rt->height, fmt, IF_NOMIPMAP|IF_CLAMP|IF_RENDERTARGET|IF_NOSRGB|IF_LINEAR);
	dst = tex ? tex->vkimage : NULL;
	if (!dst || dst->vkformat != vk.depthformat || dst->width != rt->width || dst->height != rt->height)
		return false;

	cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	set_image_layout(cbuf, rt->depth.image, aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthstages,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	set_image_layout(cbuf, dst->image, aspect, dst->layout, dst->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
		shaders, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
	region.extent.width = rt->width;
	region.extent.height = rt->height;
	region.extent.depth = 1;
	vkCmdCopyImage(cbuf, rt->depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	set_image_layout(cbuf, rt->depth.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthstages);
	set_image_layout(cbuf, dst->image, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, shaders);
	dst->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	vkEndCommandBuffer(cbuf);
	VK_Submit_Work(cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	return true;
}

/*FTESurf Patch 2657: r_latewarp 1 on Vulkan; client/r_latewarp.h has the contract, gl_rmain.c the GL half. From the
  frame's first 2D to the composite, vklw_hud stands in for the window (vk.window) and takes every 2D draw as coverage;
  the main view's finished passes go to vklw_scene instead. Both record into command buffers of their own, submitted as
  they end, so the backbuffer's (submitted last) can sample them: just before it is, both land there, warped.
  With r_latewarp 2's presenter (FTESurf Patch 2700, vk_latewarp2.inc) both are its next set's instead, and nothing is
  composited here. Where it cannot run, 2 acts as 1, as on GL.*/
static struct vk_rendertarg vklw_ownhud, vklw_ownscene;
static struct vk_rendertarg *vklw_hud = &vklw_ownhud, *vklw_scene = &vklw_ownscene;
#include "vk_latewarp2.inc"
/*FTESurf Patch 2696: the composite's mouse read used to come as soon as the frame was recorded, with the graphics card
  still to draw it, so on a busy card the turn was 2 to 4 ms old when it reached the screen. The composite can first wait
  for a fence behind the scene and the HUD (both already submitted): then only its own full-screen draw comes after the
  read. vk_latewarp_wait 1 does so within the time a capped (or vsynced) frame has to spare, so the cap is still met;
  if the card needs longer than that, the mouse is read when the time is up. 2 always waits: the CPU and the card then
  take turns, which cost a quarter of the fps on an uncapped, card-limited view.*/
#define VKLW_MARGIN 0.0005	//seconds left for the composite, the present and the next frame's early work
static VkFence vklw_fence;
static qboolean vklw_fencebusy;		//submitted and not yet seen to pass
static void VK_LateWarp_WaitScene(void)
{
	extern double cl_framestart, cl_frameinterval;
	double now = Sys_DoubleTime(), due = now + 0.05;
	if (vk_latewarp_wait.ival <= 0 || vk.neednewswapchain || vk.devicelost)
		return;
	if (vk_latewarp_wait.ival == 1)
	{
		double interval = cl_frameinterval;
		if (vid_vsync.ival > 0 && pipelineinfo.outputhz > 0)
			interval = max(interval, 1.0 / pipelineinfo.outputhz);
		if (interval <= 0)
			return;
		due = min(due, cl_framestart + interval - VKLW_MARGIN);
	}
	if (now >= due)
		return;
	if (!vklw_fence)
	{
		VkFenceCreateInfo info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (vkCreateFence(vk.device, &info, vkallocationcb, &vklw_fence) != VK_SUCCESS)
		{
			vklw_fence = VK_NULL_HANDLE;
			return;
		}
		vklw_fencebusy = false;
	}
	if (vklw_fencebusy)
	{	//an earlier frame ran out of time on it: usable again once it has passed
		if (vkGetFenceStatus(vk.device, vklw_fence) != VK_SUCCESS)
			return;
		vkResetFences(vk.device, 1, &vklw_fence);
	}
	VK_Submit_Work(VK_NULL_HANDLE, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, vklw_fence, NULL, NULL);
	vklw_fencebusy = true;
	for (; now < due; now = Sys_DoubleTime())
	{	//short waits, as VK_SCR_GrabBackBuffer: NVIDIA on Wayland can sleep far past the signal in a long one
		VkResult err = vkWaitForFences(vk.device, 1, &vklw_fence, VK_TRUE, (uint64_t)(min(due - now, 0.0005) * 1e9));
		if (err == VK_SUCCESS)
		{
			vkResetFences(vk.device, 1, &vklw_fence);
			vklw_fencebusy = false;
			return;
		}
		if (err != VK_TIMEOUT)
			return;
	}
}
static qboolean vklw_view;	//the view being drawn is the one that goes to vklw_scene
static texid_t vklw_depth;	//its depth, for the viewmodel
static void VK_R_RenderView_Window(void);
static void VK_LateWarp_TargetEnd(struct vk_rendertarg *targ)
{
	if (R2D_Flush)
		R2D_Flush();
	VKBE_FlushDynamicBuffers();	//VKBE_RT_End submits now, ahead of the frame-end flush of these vertices
	VKBE_RT_End(targ);
}
static void VK_LateWarp_FrameBegin(void)
{
	vklw_depth = NULL;
	vklw_hud = &vklw_ownhud;
	vklw_scene = &vklw_ownscene;
	if (vid.vr || vk.rendertarg != vk.window)
		return;
#ifdef VKLW2
	if (lw2.engaged)
	{	//everything the frame draws goes to the set, also when nothing is to be turned
		struct vklw2set_s *s = VKLW2_Back();
		LateWarp_FrameBegin(true);
		vklw_hud = &s->hud;
		vklw_scene = &s->scene;
	}
	else
#endif
	if (!LateWarp_FrameBegin(true))
		return;
	//its alpha is the HUD's coverage: a 10-bit window's format keeps two bits of that
	vklw_hud->rpassflags = (vk.backbufformat == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
		vk.backbufformat == VK_FORMAT_A2R10G10B10_UNORM_PACK32) ? RP_RGBA8 : 0;
	VKBE_RT_Gen(vklw_hud, NULL, vk.window->width, vk.window->height, true, RT_IMAGEFLAGS);	//cleared to nothing
	vklw_hud->coverage = true;
	VKBE_RT_Begin(vklw_hud);
	vk.window = vklw_hud;
	VK_Set2D();
}
static void VK_LateWarp_Composite(void)
{
	if (vk.window != vklw_hud)
		return;
	VK_LateWarp_TargetEnd(vklw_hud);
	vk.window = VK_HDR_Window();
	VK_Set2D();
#ifdef VKLW2
	if (lw2.engaged)
	{
		LateWarp_Snapshot(&vklw2.back->snap);
		if (vk_shotreqs)	//a screenshot reads the backbuffer: the frame as drawn
			LateWarp_DrawStill(LateWarp_SceneDrawn() ? &vklw_scene->q_colour : r_nulltex, &vklw_hud->q_colour, false);
		LateWarp_FrameAbort();
		return;
	}
#endif
	if (!LateWarp_SceneDrawn())
	{	//no scene covers the window: the HUD layer lands on black
		VkClearAttachment clr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {.float32 = {0, 0, 0, 1}}}};
		VkClearRect rect = {{{0, 0}, {vk.window->width, vk.window->height}}, 0, 1};
		vkCmdClearAttachments(vk.rendertarg->cbuf, 1, &clr, 1, &rect);
	}
	LateWarp_DrawComposite(LateWarp_SceneDrawn() ? &vklw_scene->q_colour : r_nulltex, vklw_depth, &vklw_hud->q_colour, false);
}
static void VK_LateWarp_Shutdown(void)
{	//the device is idle
	latewarp_waitscene = NULL;
	if (vklw_fence)
		vkDestroyFence(vk.device, vklw_fence, vkallocationcb);
	vklw_fence = VK_NULL_HANDLE;
	vklw_fencebusy = false;
	VKBE_RT_Gen(&vklw_ownhud, NULL, 0, 0, false, RT_IMAGEFLAGS);
	VKBE_RT_Gen(&vklw_ownscene, NULL, 0, 0, false, RT_IMAGEFLAGS);
	vklw_hud = &vklw_ownhud;
	vklw_scene = &vklw_ownscene;
#ifdef VKLW2
	VKLW2_Shutdown();
#endif
	vklw_depth = NULL;
}
void	VK_R_RenderView				(void)
{
	if (vk.frame && vk.window == vklw_hud && vk.rendertarg == vk.window && vid.fbpwidth && vid.fbpheight && LateWarp_ViewQualifies())
	{
		vklw_scene->rpassflags = vkhdr.on ? RP_FP16 : 0;	//FTESurf Patch 3012
		VKBE_RT_Gen(vklw_scene, NULL, vklw_hud->width, vklw_hud->height, false, RT_IMAGEFLAGS);
		VKBE_RT_Begin(vklw_scene);
		vk.window = vklw_scene;
		vklw_view = true;
		VK_R_RenderView_Window();
		vklw_view = false;
		VKBE_RT2D_Release();
		VK_LateWarp_TargetEnd(vklw_scene);
		vk.window = vklw_hud;
		VK_Set2D();	//back to the HUD layer for CSQC's HUD
	}
	else
		VK_R_RenderView_Window();
}

static void VK_R_RenderView_Window(void)
{
	extern unsigned int r_viewcontents;
	struct vk_rendertarg *rt, *rtscreen;
	pxrect_t screenrect;
	qboolean sampleexposure;
	extern cvar_t r_fxaa, r_postprocess, r_projection, r_underwateroverlay;
	extern	cvar_t r_renderscale, r_postprocshader;
	float renderscale = r_renderscale.value;
	shader_t *custompostproc, *colourpostproc = NULL, *sourceoverlay = NULL;
	extern cvar_t r_dither, v_shadows;
	qboolean use_scene_gamma;
	qboolean sourcebsp;
	//GLR_RenderView's dofbo, a 3D view into a CSQC target; screenshot_mega's "megascreeny" is never one here
	const char *dest = r_refdef.rt_destcolour[0].texname;
	const qboolean rtview = *dest ? strcmp(dest, "megascreeny") != 0 : *r_refdef.rt_depth.texname != 0;
	qboolean scenedepth, forcedtarget, hdrview;
	qboolean motionview, temporalview, nrview, dlssview = false;
	float dlssjx = 0, dlssjy = 0, motionvm = 0;
	double motionpv[16] = {0};
	vec3_t motionorg = {0}, motionforward = {0};
	qboolean taaview = false;	//FTESurf Patch 2203: r_taa jitters and blends this view
	qboolean blurview, blurpass = false;
	struct vk_rendertarg *blurscene = NULL;
	qboolean fsrview;	//FTESurf Patch 2371: r_upscale's FSR upscales this view
	qboolean fsr3view = false;	//FTESurf Patch 2697: FSR 3.1 or 4 does (vk_fsr.inc)

	VKBE_ScreenWaterNewView();	//FTESurf Patch 2490: screen water copies once per view
	if (!rtview)
		VK_SceneDepthDrawn(0);	//FTESurf Patch 1230: every screen view starts as "depth not written"
	if (r_norefresh.value || !vid.fbpwidth || !vid.fbpheight)
	{
		VK_Set2D ();
		return;
	}
	if (!rtview)
		VKBE_RT2D_Release();	//one whose name was cleared without the backend call
	else if (!VKBE_RT3D_Bind())
	{
		VK_Set2D ();
		return;
	}
	rtscreen = vk.rendertarg;

	VKBE_Set2D(false);
	sampleexposure = !rtview && VKAE_Begin();

	Surf_SetupFrame();

	if (!rtview && vid.vr && vid.vr->Render(VK_R_RenderEye))
	{
		VK_Set2D ();
		return;
	}

	//check if we can do underwater warp
	if (cls.protocol != CP_QUAKE2)	//quake2 tells us directly
	{
		if (r_viewcontents & FTECONTENTS_FLUID)
			r_refdef.flags |= RDF_UNDERWATER;
		else
			r_refdef.flags &= ~RDF_UNDERWATER;
	}
	// Source views keep immersion for fog, but only an authored overlay may warp them.
	sourcebsp = cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP);
	if (sourcebsp)
	{
		r_refdef.flags &= ~RDF_WATERWARP;
		if (vk_sourceoverlay.ival && (r_refdef.flags & (RDF_UNDERWATER | RDF_NOWORLDMODEL)) == RDF_UNDERWATER &&
				r_postprocess.ival && r_waterwarp.value > 0 && !r_projection.ival &&
				*r_underwateroverlay.string && strcmp(r_underwateroverlay.string, "none"))
		{
			if (strcmp(vk_sourceoverlay_name, r_underwateroverlay.string))
			{
				if (vk_sourceoverlay_shader)
					R_UnloadShader(vk_sourceoverlay_shader);
				Q_strncpyz(vk_sourceoverlay_name, r_underwateroverlay.string, sizeof(vk_sourceoverlay_name));
				vk_sourceoverlay_shader = R_RegisterCustom(NULL, vk_sourceoverlay_name, SUF_NONE, NULL, NULL);
			}
			if (vk_sourceoverlay_shader && vk_sourceoverlay_shader->prog && vk_sourceoverlay_shader->numpasses &&
					R2D_ImageReady(vk_sourceoverlay_shader))
			{
				sourceoverlay = vk_sourceoverlay_shader;
				r_refdef.flags |= RDF_WATERWARP;
			}
		}
	}
	else if (r_refdef.flags & RDF_UNDERWATER)
	{
		if (!r_waterwarp.value || r_projection.ival)
			r_refdef.flags &= ~RDF_UNDERWATER;	//no warp at all
		else if (r_waterwarp.value > 0)
			r_refdef.flags |= RDF_WATERWARP;	//try fullscreen warp instead if we can
	}

	r_refdef.sourcewaterfog = false;
	if (!r_refdef.globalfog.density)
	{
		extern cvar_t r_fog_linear, r_sourcewater;
		extern cvar_t r_voidfog;	//FTESurf Patch 329
		qboolean sourcewater = vk_sourcewaterfog.ival && r_sourcewater.ival && sourcebsp && (r_viewcontents & FTECONTENTS_WATER) &&
			!(r_viewcontents & (FTECONTENTS_LAVA | FTECONTENTS_SLIME));
		// Keep immersion independent of this opt-in (it still drives overlays
		// and other underwater behavior), but don't pick water fog via that
		// flag when the Source water fog opt-in is disabled.
		qboolean waterfog = (sourcewater || (r_refdef.flags & RDF_UNDERWATER)) && (!sourcebsp || vk_sourcewaterfog.ival);
		int fogtype = (waterfog && cl.fog[FOGTYPE_WATER].density) ? FOGTYPE_WATER : FOGTYPE_AIR;
		CL_BlendFog(&r_refdef.globalfog, &cl.oldfog[fogtype], realtime, &cl.fog[fogtype]);
		r_refdef.sourcewaterfog = sourcewater && fogtype == FOGTYPE_WATER && r_fog_linear.ival;
		if (sourcewater && !cl.fog[FOGTYPE_WATER].density && Cvar_VariableValue("vbsp_fog"))
		{
			VectorSet(r_refdef.globalfog.colour, 0.055f, 0.18f, 0.20f);
			r_refdef.globalfog.alpha = 1;
			r_refdef.globalfog.depthbias = 0;
			r_refdef.globalfog.density = r_fog_linear.ival ? 1536 : 0.12f;
		}
		if (!r_fog_linear.ival)
			r_refdef.globalfog.density /= 64;	//FIXME

		//FTESurf Patch 329: no fog while noclipping in the void -- see gl_rmain.c.
		if (r_voidview && r_voidfog.ival)
			r_refdef.globalfog.density = 0;
	}

	{
		extern cvar_t r_capturelog;
		if (r_capturelog.ival && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL) && sourcebsp)
			Con_Printf("[capture] VK source-water immersed=%i authored-fog=%i density=%g\n",
				!!(r_refdef.flags & RDF_UNDERWATER), r_refdef.sourcewaterfog, r_refdef.globalfog.density);
	}

	use_scene_gamma = V_UseSceneGamma();
	custompostproc = NULL;
	if (rtview)
	{	//GL draws these without post-processing, straight into the target
		renderscale = 1;
		r_refdef.flags &= ~(RDF_ALLPOSTPROC|RDF_RENDERSCALE);
	}
	else if (r_refdef.flags & RDF_NOWORLDMODEL)
		renderscale = 1;	//with no worldmodel, this is probably meant to be transparent so make sure that there's no post-proc stuff messing up transparencies.
	else
	{
		if (r_postprocess.ival && *r_postprocshader.string)	//FTESurf Patch 2851: r_postprocess 0 takes it and FXAA away here too
		{
			custompostproc = R_RegisterCustom(NULL, r_postprocshader.string, SUF_NONE, NULL, NULL);
			if (custompostproc)
				r_refdef.flags |= RDF_CUSTOMPOSTPROC;
		}

		if (r_postprocess.ival)
		{
			extern cvar_t r_colourcorrection;
			if (*r_colourcorrection.string)
			{
				qboolean active = true;
				int luts = 0;
				if (!strncmp(r_colourcorrection.string, "ftesurf/cc/", 11))
				{
					float hue = Cvar_VariableValue("hl2_colour_hue");
					luts = bound(0, (int)Cvar_VariableValue("hl2_colour_luts"), 4);
					if (hue < -360)
						hue = Cvar_VariableValue("hl2_colour_maphue");
					active = (luts > 0 && Cvar_VariableValue("hl2_colourcorrection") > 0) ||
						(hue != 0 && Cvar_VariableValue("hl2_colour_hue_strength") > 0);
				}
				if (active)
					colourpostproc = R_RegisterCustom(NULL, r_colourcorrection.string, SUF_NONE, NULL, NULL);
				if (colourpostproc && colourpostproc->prog && colourpostproc->numpasses > luts)
				{
					int i;
					// Pass zero is the source scene; never bind the backend's 2D
					// fallback while an authored sampler3D is still loading or missing.
					for (i = 1; i <= luts; ++i)
					{
						texid_t lut = colourpostproc->passes[i].anim_frames[0];
						if (!TEXLOADED(lut) || !lut->vkimage || !lut->vkimage->view || lut->vkimage->type != PTI_3D)
							break;
					}
					if (i > luts)
						r_refdef.flags |= RDF_COLOURCORRECT;
				}
			}
		}
		if (r_postprocess.ival && r_fxaa.ival) //overlays will have problems.
			r_refdef.flags |= RDF_ANTIALIAS;

		if (r_postprocess.ival && R_CanBloom())
			r_refdef.flags |= RDF_BLOOM;

		if (r_dither.ival || (use_scene_gamma && (v_gamma.value != 1 || v_contrast.value != 1 ||
				v_contrastboost.value != 1 || v_brightness.value != 0 || v_shadows.value > 0)))
			r_refdef.flags |= RDF_SCENEGAMMA;
	}

//	if (vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT)	//these are unsupported right now.
//		r_refdef.flags &= ~(RDF_CUSTOMPOSTPROC|RDF_ANTIALIAS|RDF_BLOOM);

	temporalview = !rtview && !*dest && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		cl.worldmodel && cl.splitclients <= 1 && !vid.vr && !r_projection.ival && r_refdef.useperspective &&
		r_refdef.stereomethod == STEREO_OFF && vk.multisamplebits == VK_SAMPLE_COUNT_1_BIT &&
		(!vkmotion.valid || vkmotion.lastframe != vkmotion.frame);
	motionview = temporalview && vk_motion_preview.ival && renderscale == 1;
	//FTESurf Patch 2203: r_taa (GL's taaview) needs the scene and its depth in a target; the first world view only
	taaview = !motionview && r_taa.ival && !scr_disabled_for_loading && !rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		r_refdef.stereomethod == STEREO_OFF &&
		renderscale == 1 && r_refdef.useperspective && !vid.vr && vktaa.view_frame != scr_frame_serial;
	if (taaview)
	{
		unsigned int k = (vktaa.seq++ % 8) + 1;
		float pw = max(1, (r_refdef.vrect.width * VK_OutWidth()) / vid.width);
		float ph = max(1, (r_refdef.vrect.height * VK_OutHeight()) / vid.height);
		r_refdef.flags &= ~RDF_ANTIALIAS;	//it replaces FXAA
		vktaa.view_frame = scr_frame_serial;
		vktaa.jx = (VK_TAA_Halton(k, 2) - 0.5f) * 2.0f / pw * r_taa_jitter.value;
		vktaa.jy = (VK_TAA_Halton(k, 3) - 0.5f) * 2.0f / ph * r_taa_jitter.value;
		vktaa.jitter = true;
		vktaa.curpvset = false;
	}
	fsrview = r_upscale.ival >= 1 && renderscale > 0 && renderscale < 1 && !rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		r_refdef.stereomethod == STEREO_OFF && r_refdef.useperspective && !vid.vr;

	//
	// figure out the viewport
	//
	{
		const int outw = VK_OutWidth(), outh = VK_OutHeight();
		int x = r_refdef.vrect.x * outw/(int)vid.width;
		int x2 = (r_refdef.vrect.x + r_refdef.vrect.width) * outw/(int)vid.width;
		int y = (r_refdef.vrect.y) * outh/(int)vid.height;
		int y2 = ((int)(r_refdef.vrect.y + r_refdef.vrect.height)) * outh/(int)vid.height;

		// fudge around because of frac screen scale
		if (x > 0)
			x--;
		if (x2 < outw)
			x2++;
		if (y < 0)
			y--;
		if (y2 < outh)
			y2++;

		r_refdef.pxrect.x = x;
		r_refdef.pxrect.y = y;
		r_refdef.pxrect.width = x2 - x;
		r_refdef.pxrect.height = y2 - y;
		r_refdef.pxrect.maxheight = outh;
	}
	screenrect = r_refdef.pxrect;
	dlssview = temporalview && !motionview && vk_dlss.ival && VK_DLSS_Size(renderscale, screenrect);
	fsr3view = temporalview && !motionview && !dlssview && VK_FSR3_Size(renderscale, &screenrect);
	nrview = temporalview && !motionview && vkdlss.nr.available && vk_dlss_nr.ival >= 1 && vk_dlss_nr.ival <= 3;
	if (!rtview && !*dest && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL) && !scr_disabled_for_loading &&
		(!vkmotion.valid || vkmotion.lastframe != vkmotion.frame))
	{
		VK_DLSS_View(&vkdlss.sr, vk_dlss.ival, dlssview);
		VK_DLSS_View(&vkdlss.nr, vk_dlss_nr.ival, nrview);
		VK_FSR3_View(fsr3view);
	}
	if (taaview && (dlssview || fsr3view))
		vktaa.valid = false;
	if (dlssview)
	{
		// NGX gets jitter in pixel coordinates; motion excludes that jitter.
		VK_Upscale_Jitter((float)vkdlss.ow / vkdlss.iw, &dlssjx, &dlssjy);
		vktaa.jx = -2 * dlssjx / vkdlss.iw;
		vktaa.jy = 2 * dlssjy / vkdlss.ih;
		vktaa.jitter = true;
		vktaa.curpvset = false;
		taaview = fsrview = false;
		r_refdef.flags |= RDF_RENDERSCALE;
		r_refdef.pxrect.width = vkdlss.iw;
		r_refdef.pxrect.height = r_refdef.pxrect.maxheight = vkdlss.ih;
	}

	else if (fsr3view)
	{	//FTESurf Patch 2697: the same, at r_renderscale
		VK_Upscale_Jitter((float)vkup.ow / vkup.iw, &dlssjx, &dlssjy);
		vktaa.jx = -2 * dlssjx / vkup.iw;
		vktaa.jy = 2 * dlssjy / vkup.ih;
		vktaa.jitter = true;
		vktaa.curpvset = false;
		taaview = false;
		r_refdef.flags |= RDF_RENDERSCALE;
		r_refdef.pxrect.width = vkup.iw;
		r_refdef.pxrect.height = r_refdef.pxrect.maxheight = vkup.ih;
	}

	if (rtview)
	{	//vrect is in the target's pixels (VK_Set2D gave CSQC its size)
		const int w = rtscreen->width, h = rtscreen->height;
		const int x = bound(0, (int)r_refdef.vrect.x, w), y = bound(0, (int)r_refdef.vrect.y, h);
		r_refdef.pxrect.x = x;
		r_refdef.pxrect.y = y;
		r_refdef.pxrect.width = bound(0, (int)(r_refdef.vrect.x + r_refdef.vrect.width), w) - x;
		r_refdef.pxrect.height = bound(0, (int)(r_refdef.vrect.y + r_refdef.vrect.height), h) - y;
		r_refdef.pxrect.maxheight = h;
		screenrect = r_refdef.pxrect;
	}
	else if (!dlssview && !fsr3view && (renderscale != 1.0 || vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT))
	{
		r_refdef.flags |= RDF_RENDERSCALE;
		if (renderscale < 0)
			renderscale *= -1;
		r_refdef.pxrect.width *= renderscale;
		r_refdef.pxrect.height *= renderscale;
		r_refdef.pxrect.maxheight = r_refdef.pxrect.height;
	}

	if (r_refdef.pxrect.width <= 0 || r_refdef.pxrect.height <= 0)
		return;	//you're not allowed to do that, dude.

	//FIXME: if we're meant to be using msaa, render the scene to an msaa target and then resolve.

	//FTESurf Patch 1230 (gl_rmain.c's fbdepth): r_scenedepth keeps this view's depth, so it goes through a target
	//even when nothing else needs one. With MSAA too since P2489 (VK_SceneDepthResolve draws its sample 0).
	scenedepth = !rtview && (r_scenedepth.ival || vklw_view) && !(r_refdef.flags & RDF_NOWORLDMODEL);
	//FTESurf Patch 2491: GL's r_hdr_framebuffer (gl_rmain.c forcedfb): the view goes through a float target, so passes
	//that add past 1 (overbright lightmaps, additive glows) do not clip until the end. Vulkan's float scene format is
	//RGBA16F alone: any nonzero value (a named format included) means it. Not into a CSQC target (its own format).
	hdrview = !rtview && r_hdr_framebuffer.ival != 0;
	// FTESurf Patch 2575: keep the target even while slow. Never rebuild it on a speed crossing.
	blurview = r_speedblur.ival && !scr_disabled_for_loading && !rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		r_refdef.stereomethod == STEREO_OFF && r_refdef.useperspective && !vid.vr && !r_refdef.recurse &&
		speedblur.view_frame != scr_frame_serial;
	if (blurview)
	{
		speedblur.view_frame = scr_frame_serial;
		blurpass = R_SpeedBlur_Begin() > 0;
	}
	forcedtarget = (scenedepth || taaview || hdrview || blurview || motionview || nrview) && !(r_refdef.flags & RDF_RENDERSCALE);
	if (forcedtarget)
		r_refdef.flags |= RDF_RENDERSCALE;

	postproc_buf = 0;
	if (r_refdef.flags & (RDF_ALLPOSTPROC|RDF_RENDERSCALE|RDF_SCENEGAMMA))
	{
		r_refdef.pxrect.x = 0;
		r_refdef.pxrect.y = 0;
		rt = &postproc[postproc_buf++%countof(postproc)];
		rt->flat = false;	//the scene needs its depth
		rt->name = "the view";
		rt->rpassflags = 0;
		if (vk.multisamplebits!=VK_SAMPLE_COUNT_1_BIT)
			rt->rpassflags |= RP_MULTISAMPLE;
		rt->rpassflags |= VK_SourceSceneFormat(!!(r_refdef.flags & RDF_SCENEGAMMA) || hdrview);
		VKBE_RT_Gen(rt, NULL, r_refdef.pxrect.width, r_refdef.pxrect.height, false, (r_renderscale.value < 0)?RT_IMAGEFLAGS-IF_LINEAR+IF_NEAREST:RT_IMAGEFLAGS);
	}
	else
		rt = rtscreen;
	{
		extern cvar_t r_capturelog;
		if (r_capturelog.ival && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL))
			Con_Printf("[capture] VK scene-target %ix%i precision=%s\n", r_refdef.pxrect.width, r_refdef.pxrect.height,
				(rt->rpassflags & RP_FP16) ? "fp16" : (rt->rpassflags & RP_RGB10) ? "rgb10" : "non-fp16");
	}

	if (!rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) && VK_R_RenderScene_Cubemap(rt))
	{
		r_refdef.flags &= ~RDF_FISHEYE;
		taaview = fsrview = fsr3view = motionview = dlssview = nrview = false;	//not one perspective camera
		if (vklw_view)
			LateWarp_ViewDrawn();	//FTESurf Patch 2657: composited as drawn
	}
	else
	{
		speedblur.capture = blurpass;
		speedblur.captured = false;
		VK_SetupViewPortProjection(false, NULL, NULL, NULL);
		speedblur.capture = false;
		if (blurpass && rt != rtscreen)
			blurscene = rt;
		VKBE_WantSkyDepth(motionview || dlssview || fsr3view || nrview);	//FTESurf Patch 2697
		VKBE_WantObjectMotion(motionview || dlssview || fsr3view || nrview);	//FTESurf Patch 3014
		if (motionview || dlssview || fsr3view || nrview)
		{
			double view[16], proj[16];
			int i;
			for (i = 0; i < 16; i++)
			{
				view[i] = r_refdef.m_view[i];
				proj[i] = r_refdef.m_projection_std[i];
			}
			if (fsr3view)
				VK_FSR3_Camera();
			if ((dlssview || fsr3view || taaview) && vktaa.curpvset)
			{
				memcpy(motionpv, vktaa.curpv, sizeof(motionpv));
				if (taaview)
				{
					dlssjx = -0.5f * vktaa.jx * rt->width;
					dlssjy = 0.5f * vktaa.jy * rt->height;
				}
			}
			else
				VK_TAA_MatMul(proj, view, motionpv);
			motionvm = R_ViewmodelDepthLimit(r_refdef.m_projection_view);
			VectorCopy(r_refdef.vieworg, motionorg);
			VectorCopy(vpn, motionforward);
		}

		if (rt != rtscreen)
		{
			if (vk.frame->profileactive && !vk.frame->profilescenerecorded && !r_refdef.recurse &&
				!(r_refdef.flags & RDF_NOWORLDMODEL))
				vk.frame->profiletarget = rt;
			VKBE_RT_Begin(rt);
		}
		else
		{
			VkViewport vp[1];
			VkRect2D scissor[1];
			vp[0].x = r_refdef.pxrect.x;
			vp[0].y = r_refdef.pxrect.y;
			vp[0].width = r_refdef.pxrect.width;
			vp[0].height = r_refdef.pxrect.height;
			vp[0].minDepth = 0.0;
			vp[0].maxDepth = 1.0;
			scissor[0].offset.x = r_refdef.pxrect.x;
			scissor[0].offset.y = r_refdef.pxrect.y;
			scissor[0].extent.width = r_refdef.pxrect.width;
			scissor[0].extent.height = r_refdef.pxrect.height;
			vkCmdSetViewport(vk.rendertarg->cbuf, 0, countof(vp), vp);
			vkCmdSetScissor(vk.rendertarg->cbuf, 0, countof(scissor), scissor);
		}

		if (rtview)
		{	//GL's R_Clear(fbo): all of the target's depth, and its colour too under r_clear
			VkClearAttachment clr[2] = {{VK_IMAGE_ASPECT_DEPTH_BIT, 0, {.depthStencil = {1, 0}}},
										{VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {.float32 = {0, 0, 0, 1}}}}};
			VkClearRect rect = {{{0, 0}, {rtscreen->width, rtscreen->height}}, 0, 1};
			vkCmdClearAttachments(vk.rendertarg->cbuf, r_clear.ival ? 2 : 1, clr, 1, &rect);
		}
		else if (!vk.rendertarg->depthcleared)
		{
			VkClearAttachment clr;
			VkClearRect rect;
			clr.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			clr.clearValue.depthStencil.depth = 1;
			clr.clearValue.depthStencil.stencil = 0;
			clr.colorAttachment = 1;
			rect.rect.offset.x = r_refdef.pxrect.x;
			rect.rect.offset.y = r_refdef.pxrect.y;
			rect.rect.extent.width = r_refdef.pxrect.width;
			rect.rect.extent.height = r_refdef.pxrect.height;
			rect.layerCount = 1;
			rect.baseArrayLayer = 0;
			vkCmdClearAttachments(vk.rendertarg->cbuf, 1, &clr, 1, &rect);
			vk.rendertarg->depthcleared = true;
		}

		VKBE_SelectEntity(&r_worldentity);

		R_SetFrustum (r_refdef.m_projection_std, r_refdef.m_view);
		RQ_BeginFrame();
//		if (!(r_refdef.flags & RDF_NOWORLDMODEL))
//		{
//			if (cl.worldmodel)
//				P_DrawParticles ();
//		}
		if (vklw_view)
			LateWarp_ViewDrawn();	//FTESurf Patch 2657: the camera it is drawn with
		VK_R_DrawScene(vk_draw_census.ival && !rtview && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL));

		vk.rendertarg->depthcleared = false;

		VK_Set2D ();

		if (rt != rtscreen)
			VKBE_RT_End(rt);
		//as GL, not when target views could not match this camera (the underwater wobble)
		if (scenedepth && rt != rtscreen)
		{
			const qboolean samecamera = !((r_refdef.flags & RDF_UNDERWATER) && !(r_refdef.flags & RDF_WATERWARP) && !sourcebsp);
#ifdef VKLW2
			if (vklw_view && lw2.engaged && !(rt->rpassflags & RP_MULTISAMPLE))
			{	//FTESurf Patch 2700: the presenter's set keeps its own; the shared copy only for who else reads it
				VKLW2_KeepDepth(rt->depth.image, rt->depth.layout, vk.depthformat, rt->width, rt->height);
				if (samecamera && r_scenedepth.ival && VK_SceneDepthKeep(rt))
					VK_SceneDepthDrawn(1);
			}
			else
#endif
			if ((samecamera || vklw_view) && VK_SceneDepthKeep(rt))
			{
				if (samecamera && r_scenedepth.ival)
					VK_SceneDepthDrawn(1);
				if (vklw_view)
				{	//FTESurf Patch 2657: the composite holds the viewmodel by it
					unsigned int w, h;
					vklw_depth = R2D_RT_GetTexture("rt/$lastgameviewdepth", &w, &h);
#ifdef VKLW2
					if (lw2.engaged && TEXVALID(vklw_depth) && vklw_depth->vkimage && (vklw_depth->vkimage->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
						VKLW2_KeepDepth(vklw_depth->vkimage->image, vklw_depth->vkimage->layout, vklw_depth->vkimage->vkformat, rt->width, rt->height);
#endif
				}
			}
		}
	}
	vktaa.jitter = false;	//FTESurf Patch 2203
	if ((motionview || nrview || dlssview || fsr3view) && rt != rtscreen)
	{
		qboolean reset;
		float dt = bound(0.0, (realtime - vkmotion.lasttime) * 1000.0, 250.0);
		struct vk_rendertarg *scene = rt;
		texid_t motion = VK_MotionVectors(scene, &screenrect, motionpv, motionorg, motionforward, dlssview || fsr3view || nrview, dlssjx, dlssjy, motionvm, &reset);
		if (!motion || ((dlssview || fsr3view) && !vktaa.curpvset))
		{
			if (fsr3view) VK_FSR3_Failed("Motion inputs unavailable");
			if (dlssview) VK_DLSS_Failed(&vkdlss.sr, "Motion inputs unavailable");
			if (nrview) VK_DLSS_Failed(&vkdlss.nr, "Motion inputs unavailable");
		}
		else if (dlssview || fsr3view || nrview)
		{
			if (dlssview)
			{
				VK_ProfileUpscale(false);
				rt = VK_DLSS_Pass(&vkdlss.sr, scene, rt, motion, reset, dlssjx, dlssjy, dt);
				VK_ProfileUpscale(true);
				if (rt != scene)
					r_refdef.flags &= ~RDF_ANTIALIAS;
			}
			else if (fsr3view)
			{
				VK_ProfileUpscale(false);
				rt = VK_FSR3_Pass(scene, motion, reset, dlssjx, dlssjy, dt);
				VK_ProfileUpscale(true);
				if (rt != scene)
				{
					fsrview = false;	//else FSR 1 has it below
					r_refdef.flags &= ~RDF_ANTIALIAS;
				}
			}
			else if (taaview)
			{
				rt = VK_TAA_Pass(scene);
				taaview = false;
			}
			if (nrview)
			{
				if ((dlssview || fsr3view) && rt == scene)	// failed SR left a jittered, low-resolution scene
					VK_DLSS_View(&vkdlss.nr, 0, false);
				else
				{
					struct vk_rendertarg *enhanced = VK_DLSS_Pass(&vkdlss.nr, scene, rt, motion, reset, dlssjx, dlssjy, dt);
					// Keep NR history warm and all other settings unchanged while showing the original.
					if (enhanced != rt && (vk_dlss_comparekeys[0] || vk_dlss_comparekeys[1]))
						VK_DLSS_Status(&vkdlss.nr, "Comparing: NR off");
					else
						rt = enhanced;
				}
			}
		}
		else if (VK_MotionPreview(motion))
		{
			if (forcedtarget)
				r_refdef.flags &= ~RDF_RENDERSCALE;
			VKBE_RenderToTextureUpdate2d(false);
			return;
		}
	}
	if (taaview && rt != rtscreen)
		rt = VK_TAA_Pass(rt);	//first, on the scene as drawn (as GL)
	if (blurscene && rt->width == blurscene->width && rt->height == blurscene->height)	// not over a DLSS upscale
		rt = VK_SpeedBlur_Pass(rt, blurscene);	// post-TAA colour, original scene depth
	if (fsrview && rt != rtscreen)
	{
		VK_ProfileUpscale(false);
		rt = VK_FSR_Pass(rt, rtscreen, &screenrect);	//FTESurf Patch 2371: then FSR (rtscreen if it drew the screen)
		VK_ProfileUpscale(true);
	}

	if (r_refdef.flags & RDF_ALLPOSTPROC)
	{
		if (!vk.scenepp_waterwarp)
			VK_Init_PostProc();

		if (r_refdef.flags & RDF_WATERWARP)
		{
			r_refdef.flags &= ~RDF_WATERWARP;
			vk.sourcecolour = &rt->q_colour;
			rt = VK_PostProcessTarget(rt, rtscreen, &screenrect, "water-warp");
			if (rt != rtscreen)
				VKBE_RT_Begin(rt);
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1,
				sourceoverlay ? sourceoverlay : vk.scenepp_waterwarp);
			if (sourceoverlay && R2D_Flush && !r_refdef.recurse)
			{
				extern cvar_t r_capturelog;
				if (r_capturelog.ival)
					Con_Printf("[capture] VK source-overlay %s\n", sourceoverlay->name);
			}
			if (R2D_Flush)
				R2D_Flush();
			if (rt != rtscreen)
				VKBE_RT_End(rt);
		}
		if (r_refdef.flags & RDF_CUSTOMPOSTPROC)
		{
			r_refdef.flags &= ~RDF_CUSTOMPOSTPROC;
			vk.sourcecolour = &rt->q_colour;
			rt = VK_PostProcessTarget(rt, rtscreen, &screenrect, "custom");
			if (rt != rtscreen)
				VKBE_RT_Begin(rt);
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 1, 1, 0, custompostproc);
			if (R2D_Flush)
				R2D_Flush();
			if (rt != rtscreen)
				VKBE_RT_End(rt);
		}
		if ((r_refdef.flags & RDF_BLOOM) && R_SourceBloom())
			rt = VK_BloomPass(rt, rtscreen, &screenrect, &sampleexposure);
		if (r_refdef.flags & RDF_COLOURCORRECT)
		{
			r_refdef.flags &= ~RDF_COLOURCORRECT;
			vk.sourcecolour = &rt->q_colour;
			rt = VK_PostProcessTarget(rt, rtscreen, &screenrect, "colour-grade");
			if (rt != rtscreen)
				VKBE_RT_Begin(rt);
			R2D_ImageColours(1, 1, 1, vkhdr.on ? 2 : 1);	//FTESurf Patch 3012: 2 keeps the light above white
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, colourpostproc);
			R2D_ImageColours(1, 1, 1, 1);
			if (R2D_Flush)
				R2D_Flush();
			if (rt != rtscreen)
				VKBE_RT_End(rt);
		}
		// Like GL, apply user display gamma after the authored colour grade.
		if (r_refdef.flags & RDF_SCENEGAMMA)
		{
			// A cvar specialisation marks r_dither CVAR_SHADERSYSTEM and a
			// toggle then reloads every world program. Only this pass needs
			// the value. Cache both static programs under distinct materials.
#define VK_SCENE_GAMMA(arg) "{\nprogram ftesurf_scenegamma" arg "\naffine\n{\nmap $sourcecolour\nnodepthtest\n}\n}\n"
			shader_t *s = r_dither.value > 0 ?
				R_RegisterShader("fte_scenegamma_dither", 0, VK_SCENE_GAMMA("#DITHER")) :
				R_RegisterShader("fte_scenegamma", 0, VK_SCENE_GAMMA(""));
#undef VK_SCENE_GAMMA

			r_refdef.flags &= ~RDF_SCENEGAMMA;
			vk.sourcecolour = &rt->q_colour;
			rt = VK_PostProcessTarget(rt, rtscreen, &screenrect, "scene-gamma");
			if (rt != rtscreen)
				VKBE_RT_Begin(rt);
			if (use_scene_gamma)
				R2D_ImageColours(v_gammainverted.ival?v_gamma.value:(1/v_gamma.value), v_contrast.value, v_brightness.value, v_contrastboost.value);
			else
				R2D_ImageColours(1, 1, 0, 1); // Dither only; leave gamma to the fallback.
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, s);
			R2D_ImageColours (1, 1, 1, 1);
			if (R2D_Flush)
				R2D_Flush();
			if (rt != rtscreen)
				VKBE_RT_End(rt);
		}
		if (r_refdef.flags & RDF_ANTIALIAS)
		{
			const unsigned int sourcewidth = rt->width, sourceheight = rt->height;
			r_refdef.flags &= ~RDF_ANTIALIAS;
			vk.sourcecolour = &rt->q_colour;
			rt = VK_PostProcessTarget(rt, rtscreen, &screenrect, "fxaa");
			if (rt != rtscreen)
				VKBE_RT_Begin(rt);
			R2D_ImageColours(sourcewidth, sourceheight, 1, 1);
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 1, 1, 0, vk.scenepp_antialias);
			R2D_ImageColours(1, 1, 1, 1);
			if (R2D_Flush)
				R2D_Flush();
			if (rt != rtscreen)
				VKBE_RT_End(rt);
		}
		if (r_refdef.flags & RDF_BLOOM)
			rt = VK_BloomPass(rt, rtscreen, &screenrect, &sampleexposure);
	}
	else if ((r_refdef.flags & RDF_RENDERSCALE) && rt != rtscreen)
	{
		if (!vk.scenepp_rescale)
			vk.scenepp_rescale = R_RegisterShader("fte_rescaler", 0, 
				"{\n"
					"program default2d\n"
					"{\n"
						"map $sourcecolour\n"
					"}\n"
				"}\n"
				);
		vk.sourcecolour = &rt->q_colour;
		rt = rtscreen;
		R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, vk.scenepp_rescale);
		if (R2D_Flush)
			R2D_Flush();
	}
	if (forcedtarget)
		r_refdef.flags &= ~RDF_RENDERSCALE;	//a second renderscene without clearscene decides afresh
	VKBE_RenderToTextureUpdate2d(false);	// $sourcecolour back to CSQC's VF_RT_SOURCECOLOUR, or none
	if (sampleexposure)
		VKAE_Copy(rtscreen, rtscreen, screenrect.x, screenrect.y, screenrect.width, screenrect.height);
}


//FTESurf Patch 2516: screenshots. SCR_ScreenShot_f queues a request; VK_SCR_UpdateScreen copies the frame
//it just drew (one request a frame) after the render pass, and the file is written when that frame's fence
//passes. VKVID_GetRGBInfo between frames acquired an image of its own and kept vk.frame, which
//VK_SCR_UpdateScreen refuses to draw past since P2109: the first screenshot froze the game for good.
static struct
{
	vkshotgot_t got;
	void *ctx;
} vk_shotreq[8];
static int vk_shotreqs;	//(and near the top: VK_LateWarp_Composite asks)
typedef struct
{
	vkshotgot_t got;
	void *ctx;
	VkImage image;
	VkDeviceMemory imagememory;
	VkBuffer buffer;
	VkDeviceMemory buffermemory;
	uint32_t width, height;
	VkFormat format;
	qboolean film;		//a recording's frame, not a screenshot
} vkshot_t;
/*FTESurf Patch 2840: the film. While a video is recorded each frame is drawn into this target instead of the window (at
  the recording's own size, or the window's), a copy of it goes to the encoder when the card has drawn it, and the window
  shows a picture of it with the recorder's text on top. The copies' buffers are used again: at 4K each is 66 MB.*/
static struct
{
	qboolean active;	//a recording runs
	qboolean open;		//this frame still goes into it
	uint32_t width, height;	//0: the window's
	struct vk_rendertarg rt;
	struct vk_rendertarg *window;	//what it stands in for
	vkshotgot_t got;	//this frame is wanted
	unsigned int pending;	//copies the card has not finished
	vkshot_t spare[8];
	unsigned int spares;
} vk_film;
qboolean VKVID_RequestScreenShot(vkshotgot_t got, void *ctx)
{
	if (vk_shotreqs == countof(vk_shotreq))
		return false;
	vk_shotreq[vk_shotreqs].got = got;
	vk_shotreq[vk_shotreqs].ctx = ctx;
	vk_shotreqs++;
	return true;
}
static void VK_ShotFree(vkshot_t *shot)
{
	vkDestroyImage(vk.device, shot->image, vkallocationcb);
	vkFreeMemory(vk.device, shot->imagememory, vkallocationcb);
	vkDestroyBuffer(vk.device, shot->buffer, vkallocationcb);
	vkFreeMemory(vk.device, shot->buffermemory, vkallocationcb);
}
static qboolean VK_ShotAlloc(vkshot_t *shot)
{
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements mem_reqs;
	VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};

	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = shot->format;
	ici.extent.width = shot->width;
	ici.extent.height = shot->height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(vk.device, &ici, vkallocationcb, &shot->image) != VK_SUCCESS)
		return false;
	vkGetImageMemoryRequirements(vk.device, shot->image, &mem_reqs);
	memAllocInfo.allocationSize = mem_reqs.size;
	memAllocInfo.memoryTypeIndex = vk_find_memory_require(mem_reqs.memoryTypeBits, 0);
	if (vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &shot->imagememory) != VK_SUCCESS ||
		vkBindImageMemory(vk.device, shot->image, shot->imagememory, 0) != VK_SUCCESS)
		return false;

	bci.size = (VkDeviceSize)shot->width*shot->height*4;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(vk.device, &bci, vkallocationcb, &shot->buffer) != VK_SUCCESS)
		return false;
	vkGetBufferMemoryRequirements(vk.device, shot->buffer, &mem_reqs);
	memAllocInfo.allocationSize = mem_reqs.size;
	memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
	if (memAllocInfo.memoryTypeIndex == ~0u)
		memAllocInfo.memoryTypeIndex = vk_find_memory_require(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
	return vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &shot->buffermemory) == VK_SUCCESS &&
		vkBindBufferMemory(vk.device, shot->buffer, shot->buffermemory, 0) == VK_SUCCESS;
}
static void VK_ScreenShotDone(void *work)
{	//the frame's fence passed: the buffer holds what it showed
	vkshot_t *shot = work;
	void *data;
	VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
	if (!vk.devicelost && vkMapMemory(vk.device, shot->buffermemory, 0, VK_WHOLE_SIZE, 0, &data) == VK_SUCCESS)
	{
		range.memory = shot->buffermemory;
		range.size = VK_WHOLE_SIZE;
		vkInvalidateMappedMemoryRanges(vk.device, 1, &range);	//it may be HOST_CACHED without HOST_COHERENT
		shot->got(shot->ctx, data, shot->width*4, shot->width, shot->height, PTI_BGRA8, vk_shotdraining);
		vkUnmapMemory(vk.device, shot->buffermemory);
	}
	else
		shot->got(shot->ctx, NULL, 0, 0, 0, 0, vk_shotdraining);
	if (shot->film)
	{
		vk_film.pending--;
		if (vk_film.active && vk_film.spares < countof(vk_film.spare))
		{
			vk_film.spare[vk_film.spares++] = *shot;
			return;
		}
	}
	VK_ShotFree(shot);
}
//Outside a render pass: blit the image to 8-bit BGRA (the backbuffer may be 10-bit or half-float), copy that to a host
//buffer, and leave the image in the layout it was found in.
static void VK_RecordShot(VkCommandBuffer cbuf, const struct vk_rendertarg *targ, VkImageLayout layout, VkAccessFlags access, VkPipelineStageFlags stages, vkshotgot_t got, void *ctx, qboolean film)
{
	const VkImage image = targ->colour.image;
	vkshot_t shot = {got, ctx};
	VkImageBlit iblt = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0,0,0},{0,0,1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0,0,0},{0,0,1}}};
	VkBufferImageCopy icpy = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0,0,0}, {0,0,1}};
	qboolean ready = false;

	shot.width = targ->width;
	shot.height = targ->height;
	shot.format = (vid.flags & VID_SRGB_FB) ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
	shot.film = film;
	while (film && vk_film.spares && !ready)
	{
		vkshot_t *spare = &vk_film.spare[--vk_film.spares];
		ready = spare->width == shot.width && spare->height == shot.height && spare->format == shot.format;
		if (ready)
		{
			shot = *spare;
			shot.got = got;
			shot.ctx = ctx;
		}
		else
			VK_ShotFree(spare);	//the window's size changed
	}
	if (!ready && !VK_ShotAlloc(&shot))
	{
		VK_ShotFree(&shot);
		got(ctx, NULL, 0, 0, 0, 0, false);
		return;
	}

	set_image_layout(cbuf, image, VK_IMAGE_ASPECT_COLOR_BIT,
			layout, access, stages,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	set_image_layout(cbuf, shot.image, VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	iblt.srcOffsets[1].x = iblt.dstOffsets[1].x = shot.width;
	iblt.srcOffsets[1].y = iblt.dstOffsets[1].y = shot.height;
	vkCmdBlitImage(cbuf, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &iblt, VK_FILTER_NEAREST);
	set_image_layout(cbuf, shot.image, VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	icpy.imageExtent.width = shot.width;
	icpy.imageExtent.height = shot.height;
	vkCmdCopyImageToBuffer(cbuf, shot.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buffer, 1, &icpy);
	set_image_layout(cbuf, image, VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			layout, access, stages);
	{	//the host reads the buffer after the frame's fence
		VkBufferMemoryBarrier bmb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
		bmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		bmb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		bmb.srcQueueFamilyIndex = bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bmb.buffer = shot.buffer;
		bmb.size = VK_WHOLE_SIZE;
		vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bmb, 0, NULL);
	}
	if (film)
		vk_film.pending++;
	VK_AtFrameEnd(VK_ScreenShotDone, &shot, sizeof(shot));
}

//A recording starts (0,0: at the window's size). The film's texture when its size is its own.
texid_t VKVID_FilmStart(unsigned int width, unsigned int height)
{
	if (width > sh_config.texture2d_maxsize || height > sh_config.texture2d_maxsize)
	{
		Con_Printf("capture: %ux%u is too large for this graphics card: recording at the window's size\n", width, height);
		width = height = 0;
	}
	vk_film.active = true;
	vk_film.width = width;
	vk_film.height = height;
	if (!width || !height)
		return NULL;
	VKBE_RT_Gen(&vk_film.rt, NULL, width, height, true, RT_IMAGEFLAGS);
	return &vk_film.rt.q_colour;
}
//This frame goes to the encoder.
void VKVID_FilmGrab(vkshotgot_t got)
{
	if (vk_film.open)
		vk_film.got = got;
}
//The film has all it gets this frame: what follows is drawn on the window, over a picture of it.
qboolean VKVID_FilmShow(float green)
{
	shader_t *shader;
	if (!vk_film.open)
		return false;
	VK_LateWarp_TargetEnd(&vk_film.rt);
	vk_film.open = false;
	vk.window = vk_film.window;
	vid.framebuffer = NULL;
	VK_Set2D();
	shader = R_RegisterShader("vk_film", SUF_NONE,
		"{\n"
			"program default2d\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
		"}\n");
	vk.sourcecolour = &vk_film.rt.q_colour;
	R2D_ImageColours(1, green, 1, 1);
	R2D_Image(0, 0, vid.width, vid.height, 0, 0, 1, 1, shader);
	R2D_ImageColours(1, 1, 1, 1);
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RenderToTextureUpdate2d(false);	//$sourcecolour back
	return true;
}
static void VK_FilmBegin(void)
{
	if (!vk_film.active || vid.vr || vk.rendertarg != vk.window)
		return;
	VKBE_RT_Gen(&vk_film.rt, NULL, vk_film.width ? vk_film.width : vk.window->width, vk_film.height ? vk_film.height : vk.window->height, true, RT_IMAGEFLAGS);
	VKBE_RT_Begin(&vk_film.rt);
	vk_film.window = vk.window;
	vk.window = &vk_film.rt;
	vk_film.open = true;
	vk_film.got = NULL;
	if (vk_film.width)
		vid.framebuffer = &vk_film.rt.q_colour;
	VK_Set2D();
}
//The recording ends, or the renderer does: hand over the frames the card still has, in order, and let go.
void VKVID_FilmStop(void)
{
	double giveup = Sys_DoubleTime() + 5;
	if (!vk_film.active)
		return;
	VKVID_FilmShow(1);
	vk_film.got = NULL;
	while (vk_film.pending && !vk.devicelost && Sys_DoubleTime() < giveup)
	{
#ifdef MULTITHREAD
		if (vk.neednewswapchain && vk.submitthread)
		{	//it ends by itself then: join it, and its work is ours (as VK_Submit_Work)
			Sys_LockConditional(vk.submitcondition);
			Sys_ConditionSignal(vk.submitcondition);
			Sys_UnlockConditional(vk.submitcondition);
			VK_JoinSubmitThread();
		}
#endif
		if (!vk.submitthread)
		{	//it leaves work behind when the swapchain is to be replaced
			Sys_LockConditional(vk.submitcondition);
			while (vk.work)
				VK_Submit_DoWork();
			Sys_UnlockConditional(vk.submitcondition);
		}
		VK_FencedCheck();
		if (vk_film.pending)
			Sys_Sleep(0.001);
	}
	if (vk_film.pending)
		Con_Printf("capture: the last %u frames were lost\n", vk_film.pending);
	vk_film.active = false;	//a late copy frees its own buffers
	while (vk_film.spares)
		VK_ShotFree(&vk_film.spare[--vk_film.spares]);
	VKBE_RT_Gen(&vk_film.rt, NULL, 0, 0, false, RT_IMAGEFLAGS);
	vid.framebuffer = NULL;
}

char	*VKVID_GetRGBInfo			(int *bytestride, int *truevidwidth, int *truevidheight, enum uploadfmt *fmt)
{
	//in order to deal with various backbuffer formats (like half-float) etc, we play safe and blit the framebuffer to a safe format.
	//we then transfer that into a buffer that we can then directly read.
	//and then we allocate a C buffer that we then copy it into...
	//so yeah, 3 copies. life sucks.
	//blit requires support for VK_IMAGE_USAGE_TRANSFER_DST_BIT on our image, which means we need optimal, which means we can't directly map it, which means we need the buffer copy too.
	//this might be relaxed on mobile, but who really takes screenshots on mobiles anyway?!? anyway, video capture shouldn't be using this either way so top performance isn't a concern
	if (!vkhdr.on && VK_SCR_GrabBackBuffer())	//FTESurf Patch 3012: an HDR window holds no picture to show elsewhere (screenshots and films do not come here)
	{
		VkImageLayout framebufferlayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;//vk.frame->backbuf->colour.layout;

		void *imgdata, *outdata;
		struct vk_fencework *fence = VK_FencedBegin(NULL, 0);
		VkImage tempimage;
		VkDeviceMemory tempmemory;
		VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		VkBuffer tempbuffer;
		VkDeviceMemory tempbufmemory;
		VkMemoryRequirements mem_reqs;
		VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		//VkFormatProperties vkfmt;

		ici.flags = 0;
		ici.imageType = VK_IMAGE_TYPE_2D;
		/*vkGetPhysicalDeviceFormatProperties(vk.gpu, VK_FORMAT_B8G8R8_UNORM, &vkfmt);
		if ((vkfmt.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) && (vkfmt.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT_KHR))
		{	//if we can do BGR, then use it, because that's what most PC file formats use, like tga.
			//we don't really want alpha data anyway.
			if (vid.flags & VID_SRGB_FB)
				ici.format = VK_FORMAT_B8G8R8_SRGB;
			else
				ici.format = VK_FORMAT_B8G8R8_UNORM;
		}
		else*/
		{	//otherwise lets just get bgra data.
			if (vid.flags & VID_SRGB_FB)
				ici.format = VK_FORMAT_B8G8R8A8_SRGB;
			else
				ici.format = VK_FORMAT_B8G8R8A8_UNORM;
		}
		ici.extent.width = vid.pixelwidth;
		ici.extent.height = vid.pixelheight;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.queueFamilyIndexCount = 0;
		ici.pQueueFamilyIndices = NULL;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkAssert(vkCreateImage(vk.device, &ici, vkallocationcb, &tempimage));
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)tempimage, "VKVID_GetRGBInfo staging");
		vkGetImageMemoryRequirements(vk.device, tempimage, &mem_reqs);
		memAllocInfo.allocationSize = mem_reqs.size;
		memAllocInfo.memoryTypeIndex = vk_find_memory_require(mem_reqs.memoryTypeBits, 0);
		VkAssert(vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &tempmemory));
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)tempmemory, "VKVID_GetRGBInfo staging");
		VkAssert(vkBindImageMemory(vk.device, tempimage, tempmemory, 0));

		bci.flags = 0;
		bci.size = vid.pixelwidth*vid.pixelheight*4;
		bci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		bci.queueFamilyIndexCount = 0;
		bci.pQueueFamilyIndices = NULL;

		VkAssert(vkCreateBuffer(vk.device, &bci, vkallocationcb, &tempbuffer));
		DebugSetName(VK_OBJECT_TYPE_BUFFER, (uint64_t)tempbuffer, "VKVID_GetRGBInfo buffer");
		vkGetBufferMemoryRequirements(vk.device, tempbuffer, &mem_reqs);
		memAllocInfo.allocationSize = mem_reqs.size;
		memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0u)
			memAllocInfo.memoryTypeIndex = vk_find_memory_require(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		VkAssert(vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &tempbufmemory));
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)tempbufmemory, "VKVID_GetRGBInfo buffer");
		VkAssert(vkBindBufferMemory(vk.device, tempbuffer, tempbufmemory, 0));


		set_image_layout(fence->cbuf, vk.frame->backbuf->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				framebufferlayout, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
		set_image_layout(fence->cbuf, tempimage, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
		{
			VkImageBlit iblt;
			iblt.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			iblt.srcSubresource.mipLevel = 0;
			iblt.srcSubresource.baseArrayLayer = 0;
			iblt.srcSubresource.layerCount = 1;
			iblt.srcOffsets[0].x = 0;
			iblt.srcOffsets[0].y = 0;
			iblt.srcOffsets[0].z = 0;
			iblt.srcOffsets[1].x = vid.pixelwidth;
			iblt.srcOffsets[1].y = vid.pixelheight;
			iblt.srcOffsets[1].z = 1;
			iblt.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			iblt.dstSubresource.mipLevel = 0;
			iblt.dstSubresource.baseArrayLayer = 0;
			iblt.dstSubresource.layerCount = 1;
			iblt.dstOffsets[0].x = 0;
			iblt.dstOffsets[0].y = 0;
			iblt.dstOffsets[0].z = 0;
			iblt.dstOffsets[1].x = vid.pixelwidth;
			iblt.dstOffsets[1].y = vid.pixelheight;
			iblt.dstOffsets[1].z = 1;

			vkCmdBlitImage(fence->cbuf, vk.frame->backbuf->colour.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, tempimage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &iblt, VK_FILTER_LINEAR);
		}
		set_image_layout(fence->cbuf, vk.frame->backbuf->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				framebufferlayout, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
		set_image_layout(fence->cbuf, tempimage, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);

		{
			VkBufferImageCopy icpy;
			icpy.bufferOffset = 0;
			icpy.bufferRowLength = 0;	//packed
			icpy.bufferImageHeight = 0;	//packed
			icpy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			icpy.imageSubresource.mipLevel = 0;
			icpy.imageSubresource.baseArrayLayer = 0;
			icpy.imageSubresource.layerCount = 1;
			icpy.imageOffset.x = 0;
			icpy.imageOffset.y = 0;
			icpy.imageOffset.z = 0;
			icpy.imageExtent.width = ici.extent.width;
			icpy.imageExtent.height = ici.extent.height;
			icpy.imageExtent.depth = 1;

			vkCmdCopyImageToBuffer(fence->cbuf, tempimage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tempbuffer, 1, &icpy);
		}

		VK_FencedSync(fence);

		outdata = BZ_Malloc(4*ici.extent.width*ici.extent.height);
		if (ici.format == VK_FORMAT_B8G8R8_SRGB || ici.format == VK_FORMAT_B8G8R8_UNORM)
			*fmt = PTI_BGR8;
		else if (ici.format == VK_FORMAT_R8G8B8_SRGB || ici.format == VK_FORMAT_R8G8B8_UNORM)
			*fmt = PTI_RGB8;
		else if (ici.format == VK_FORMAT_R8G8B8A8_SRGB || ici.format == VK_FORMAT_R8G8B8A8_UNORM)
			*fmt = PTI_RGBA8;
		else
			*fmt = PTI_BGRA8;
		*bytestride = ici.extent.width*4;
		*truevidwidth = ici.extent.width;
		*truevidheight = ici.extent.height;

		VkAssert(vkMapMemory(vk.device, tempbufmemory, 0, 4*ici.extent.width*ici.extent.height, 0, &imgdata));
		memcpy(outdata, imgdata, 4*ici.extent.width*ici.extent.height);
		vkUnmapMemory(vk.device, tempbufmemory);

		vkDestroyImage(vk.device, tempimage, vkallocationcb);
		vkFreeMemory(vk.device, tempmemory, vkallocationcb);

		vkDestroyBuffer(vk.device, tempbuffer, vkallocationcb);
		vkFreeMemory(vk.device, tempbufmemory, vkallocationcb);

		return outdata;
	}
	return NULL;
}

static void VK_PaintScreen(void)
{
	qboolean nohud;
	qboolean noworld;

	
	vid.fbvwidth = vid.width;
	vid.fbvheight = vid.height;
	vid.fbpwidth = VK_OutWidth();
	vid.fbpheight = VK_OutHeight();

	r_refdef.pxrect.x = 0;
	r_refdef.pxrect.y = 0;
	r_refdef.pxrect.width = vid.fbpwidth;
	r_refdef.pxrect.height = vid.fbpheight;
	r_refdef.pxrect.maxheight = vid.fbpheight;

	vid.numpages = vk.backbuf_count + 1;

	extern qboolean scr_loadingpumping, scr_loadingdraw;
	extern double scr_loadingswap;
	if (!scr_loadingpumping)
		R2D_Font_Changed();

	VK_Set2D ();

	if (!scr_loadingpumping)
		Shader_DoReload();

	if (scr_disabled_for_loading)
	{
		extern float scr_disabled_time;
		// P2381: as on GL, keep the plaque during sign-on with only the game active.
		if (!scr_loadingpumping && (Sys_DoubleTime() - scr_disabled_time > 60 || Key_Dest_Has(~kdm_game)))
		{
			//FIXME: instead of reenabling the screen, we should just draw the relevent things skipping only the game.
			scr_disabled_for_loading = false;
		}
		else
		{
			scr_loadingdraw = true;
			SCR_DrawLoading (true);
			scr_loadingdraw = false;
			scr_loadingswap = Sys_DoubleTime();
			return;
		}
	}

/*	if (!scr_initialized || !con_initialized)
	{
		RSpeedEnd(RSPEED_TOTALREFRESH);
		return;                         // not initialized yet
	}
*/

#ifdef TEXTEDITOR
	if (editormodal)
	{
		Editor_Draw();
		V_UpdatePalette (false);
		R2D_BrightenScreen();
		Media_RecordFrame();

		if (key_dest_mask & kdm_console)
			Con_DrawConsole(vid.height/2, false);
		else
			Con_DrawConsole(0, false);
//		SCR_DrawCursor();
		return;
	}
#endif

//
// do 3D refresh drawing, and then update the screen
//
	SCR_SetUpToDrawConsole ();

	noworld = false;
	nohud = false;

	if (topmenu && topmenu->isopaque)
		nohud = true;
#ifdef VM_CG
	else if (q3 && q3->cg.Redraw(cl.time))
		nohud = true;
#endif
#ifdef CSQC_DAT
	else if (CSQC_DrawView())
		nohud = true;
#endif
	else
	{
		if (r_worldentity.model && cls.state == ca_active)
			V_RenderView (nohud);
		else
		{
			noworld = true;
		}
	}

	scr_con_forcedraw = false;
	if (noworld)
	{
		//draw the levelshot or the conback fullscreen
		if (R2D_DrawLevelshot())
			;
		else if (scr_con_current != vid.height)
		{
#ifdef HAVE_LEGACY
			extern cvar_t dpcompat_console;
			if (dpcompat_console.ival)
			{
				R2D_ImageColours(0,0,0,1);
				R2D_FillBlock(0, 0, vid.width, vid.height);
				R2D_ImageColours(1,1,1,1);
			}
			else
#endif
				R2D_ConsoleBackground(0, vid.height, true);
		}
		else
			scr_con_forcedraw = true;

		nohud = true;
	}

	r_refdef.playerview = &cl.playerview[0];
	if (!vrui.enabled)
		SCR_DrawTwoDimensional(nohud);

	V_UpdatePalette (false);
	R2D_BrightenScreen();

	Media_RecordFrame();	//FTESurf Patch 2840: was Windows builds only, and there it copied inside the render pass

	RSpeedShow();
}

VkCommandBuffer VK_AllocFrameCBuf(void)
{
	struct vkframe *frame = vk.frame;
	if (frame->numcbufs == frame->maxcbufs)
	{
		VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};

		frame->maxcbufs++;
		frame->cbufs = BZ_Realloc(frame->cbufs, sizeof(*frame->cbufs)*frame->maxcbufs);

		cbai.commandPool = vk.cmdpool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = frame->maxcbufs - frame->numcbufs;
		VkAssert(vkAllocateCommandBuffers(vk.device, &cbai, frame->cbufs+frame->numcbufs));
		DebugSetName(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)frame->cbufs[frame->numcbufs], "VK_AllocFrameCBuf");
	}
	return frame->cbufs[frame->numcbufs++];
}

/*FTESurf Patch 2204: r_pipelinehud's Vulkan half (P2197 has the GL half in gl_screen.c and gl_vidwayland.c).
  - GPU span: a timestamp in a command buffer submitted as the frame starts (so it runs ahead of the frame's own target
    passes) and one at the end of the main buffer, read when the frame's fence has passed; put on the CPU's clock by
    VK_EXT_calibrated_timestamps once a second (without it, no GPU figures, as GL without GL_TIMESTAMP).
  - Swap waits: Vulkan blocks where it takes the next swapchain image (VK_SCR_GrabBackBuffer), not at the present.
    That wait is reported as the swap's, so cpu stays the work done and the latency's parts still add up.
  - GPU behind: frames submitted earlier whose fence has not signalled.
  - Input to shown: VK_DoPresent asks Wayland for presentation feedback just before vkQueuePresentKHR (the driver's
    commit is the next on our surface), tagged with the frame's phframe.*/
#ifdef VK_EXT_calibrated_timestamps
static PFN_vkGetCalibratedTimestampsEXT vkph_calibrate;
#endif
static struct
{
	double waitstart, wait;		//this frame's wait for a swapchain image
	double offset, nextcal;		//CPU seconds = GPU seconds + offset; nextcal 0: not calibrated
	struct
	{
		struct vkframe *f;
		unsigned int tag;
	} inflight[8];				//frames submitted while the HUD is on
} vkph;
//VK_DestroySwapChain frees the frames (and their fences) that inflight[] points at
static void VK_PipelineHud_Forget(void)
{
	memset(vkph.inflight, 0, sizeof(vkph.inflight));
}
static double VK_PipelineHud_GPUSeconds(uint64_t ticks)
{
	if (vk.timestampbits < 64)
		ticks &= (1ULL << vk.timestampbits) - 1;
	return (double)ticks * vk.limits.timestampPeriod / 1e9;
}
#ifdef VKLW2
static double VK_PipelineHud_GPUToCPU(uint64_t ticks)	//seconds as Sys_DoubleTime; 0: not calibrated (the HUD is off)
{
	return vkph.nextcal > 0 ? VK_PipelineHud_GPUSeconds(ticks) + vkph.offset : 0;
}
#endif
//end of VK_SCR_GrabBackBuffer: the frame's first GPU timestamp, ahead of everything the frame submits
static void VK_PipelineHud_FrameStart(void)
{
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkCommandBuffer cbuf;
	double now;
	vk.frame->phframe = 0;
	vk.frame->phtimed = false;
	if (!R_PipelineHud_Active() || !vk.timestampbits)
		return;
#ifdef VK_EXT_calibrated_timestamps
	now = Sys_DoubleTime();
	if (vkph_calibrate && now >= vkph.nextcal)
	{
		VkCalibratedTimestampInfoEXT info = {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_DEVICE_EXT};
		uint64_t ts = 0, deviation = 0;
		if (vkph_calibrate(vk.device, 1, &info, &ts, &deviation) == VK_SUCCESS && ts)
		{
			vkph.offset = Sys_DoubleTime() - VK_PipelineHud_GPUSeconds(ts);
			vkph.nextcal = now + 1;
		}
	}
#else
	(void)now;
#endif
	if (!vk.frame->phpool)
	{
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
		qi.queryCount = 2;
		if (vkCreateQueryPool(vk.device, &qi, vkallocationcb, &vk.frame->phpool) != VK_SUCCESS)
		{
			vk.frame->phpool = VK_NULL_HANDLE;
			return;
		}
	}
	cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	vkCmdResetQueryPool(cbuf, vk.frame->phpool, 0, 2);
	vkCmdWriteTimestamp(cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk.frame->phpool, 0);
	vkEndCommandBuffer(cbuf);
	VK_Submit_Work(cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	vk.frame->phtimed = true;
}
//just before the main buffer ends: its last timestamp, the frame's tag, and how many earlier frames the GPU has not finished
static float VK_PipelineHud_FrameEnd(void)
{
	int i, behind = 0, slot = -1;
	if (!R_PipelineHud_Active())
		return 0;
	if (vk.frame->phtimed)
		vkCmdWriteTimestamp(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->phpool, 1);
	for (i = 0; i < countof(vkph.inflight); i++)
	{
		struct vkframe *f = vkph.inflight[i].f;
		//a frame struct reused since (this one, or one VK_Presented has handed back) finished long ago
		if (f && f != vk.frame && f->phframe == vkph.inflight[i].tag && vkGetFenceStatus(vk.device, f->finishedfence) == VK_NOT_READY)
			behind++;
		else
			vkph.inflight[i].f = NULL;
		if (!vkph.inflight[i].f && slot < 0)
			slot = i;
	}
	vk.frame->phframe = R_PipelineHud_Frame();
	if (slot >= 0 && vk.frame->phframe)
	{
		vkph.inflight[slot].f = vk.frame;
		vkph.inflight[slot].tag = vk.frame->phframe;
	}
	return behind;
}
//VK_Presented: the frame's fence passed, so its timestamps are written
static void VK_PipelineHud_FrameDone(struct vkframe *frame)
{
	uint64_t t[2];
	if (!frame->phtimed || !frame->phframe)
		return;
	frame->phtimed = false;
	if (vkph.nextcal <= 0)
		return;	//no clock to put the GPU's finish on
	if (vkGetQueryPoolResults(vk.device, frame->phpool, 0, 2, sizeof(t), t, sizeof(t[0]), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
		return;
	{
		double t0 = VK_PipelineHud_GPUSeconds(t[0]), t1 = VK_PipelineHud_GPUSeconds(t[1]);
		if (t1 >= t0)
			R_PipelineHud_GPUDone(frame->phframe, t1 + vkph.offset, t1 - t0);
	}
}

// P2611: publish the index and its producer timings together. The other
// direction protects the slot until its fence and metadata have been consumed.
static unsigned int VK_AcquireRead(const volatile unsigned int *seq)
{
#if defined(__GNUC__)
	return __atomic_load_n(seq, __ATOMIC_ACQUIRE);
#elif defined(_MSC_VER)
	return _InterlockedCompareExchange((volatile long *)seq, 0, 0);
#else
	return *seq;
#endif
}
static void VK_AcquireAdvance(volatile unsigned int *seq)
{
#if defined(__GNUC__)
	__atomic_store_n(seq, __atomic_load_n(seq, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
#elif defined(_MSC_VER)
	_InterlockedIncrement((volatile long *)seq);
#else
	(*seq)++;
#endif
}

// A spare poll on every frame costs driver work even on CPU-bound maps.
// Allow a short burst after the wait exceeds one 500 us fence interval.
// This budget belongs to the rendering thread, not the submission worker.
static int VK_AcquirePolicy(qboolean eligible, int mode, double waited)
{
	if (!eligible || mode != 1)
	{
		vk.acquireburst = 0;
		if (!eligible)
			return 0;
		return mode == 2 ? 2 : 1;
	}
	if (waited >= 0.0005)
		vk.acquireburst = 16;
	if (!vk.acquireburst)
		return 1;	// avoid spurious restart, no extra driver call
	--vk.acquireburst;
	return 2;
}

#define VK_NOIMAGE_SECONDS 2.0
#define VK_NOIMAGE_TEXT "Vulkan: no image from the window system for 2 seconds. Waiting for one.\n"
qboolean VK_SCR_GrabBackBuffer(void)
{
	VkSemaphore sem;
	RSpeedLocals();
	const qboolean profile = vk.timestampbits && vk_gpu_profile.ival > 0;
	double prepared = 0, ready = 0;
	struct vk_acquire_source source;
	unsigned int retries = 0;
	static qboolean stuck;	//no image came for VK_NOIMAGE_SECONDS: look again each frame, let the game run on
	double giveup = 0;

	if (vk.frame)	//erk, we already have one...
		return true;

	VKBE_WarmPoll();	//FTESurf Patch 2479: link pipelines the world warm-up's helpers built since the last frame

	vkph.waitstart = Sys_DoubleTime();	//FTESurf Patch 2204: this frame's wait for an image, for r_pipelinehud
	RSpeedRemark();

	VK_FencedCheck();

	if (!vk.unusedframes)
	{
		struct vkframe *newframe = Z_Malloc(sizeof(*vk.frame));
		VKBE_InitFramePools(newframe);
		newframe->next = vk.unusedframes;
		vk.unusedframes = newframe;
	}

	if (profile)
		prepared = Sys_DoubleTime();
	while (vk.acquirenext == VK_AcquireRead(&vk.acquirelast))
	{	//we're still waiting for the render thread to increment acquirelast.
		//shouldn't really happen, but can if the gpu is slow.
		if (vk.neednewswapchain)
		{	//the render thread is is likely to have died... don't loop until infinity.
#ifdef MULTITHREAD
			if (vk.submitthread)
			{
				//signal its condition, in case its sleeping, so we don't wait for infinity
				Sys_LockConditional(vk.submitcondition);
				Sys_ConditionSignal(vk.submitcondition);
				Sys_UnlockConditional(vk.submitcondition);

				//now wait+clean up the thread
				VK_JoinSubmitThread();
			}
#endif
			return false;
		}
		{	//FTESurf Patch 2926: no image yet to wait for below, so P2841's limit was never reached
			const double now = Sys_DoubleTime();
			if (!giveup)
				giveup = now + (stuck ? 0.05 : VK_NOIMAGE_SECONDS);
			else if (now >= giveup)
			{
				if (!stuck)
					Con_Printf(CON_WARNING VK_NOIMAGE_TEXT);
				stuck = true;
				return false;
			}
			Sys_Sleep(now >= giveup - VK_NOIMAGE_SECONDS + 0.02 ? 0.001 : 0);	//o.O
		}
#ifdef _WIN32
		Sys_SendKeyEvents();
#endif
	}

	if (profile)
		ready = Sys_DoubleTime();
	if (vk.acquirefences[vk.acquirenext%ACQUIRELIMIT] != VK_NULL_HANDLE)
	{
		//wait for the queued acquire to actually finish
		const double deadline = Sys_DoubleTime() + (stuck ? 0.05 : VK_NOIMAGE_SECONDS);
		if (vk_busywait.ival)
		{	//busy wait, to try to get the highest fps possible
			for (;;)
			{
				switch(vkGetFenceStatus(vk.device, vk.acquirefences[vk.acquirenext%ACQUIRELIMIT]))
				{
				case VK_SUCCESS:
					break;	//hurrah
				case VK_NOT_READY:	//keep going until its actually signaled. submission thread is probably just slow.
				case VK_TIMEOUT:	//erk? this isn't a documented result here.
					if (Sys_DoubleTime() < deadline)
						continue;
					if (!stuck)
						Con_Printf(CON_WARNING VK_NOIMAGE_TEXT);
					stuck = true;
					return false;
				case VK_ERROR_DEVICE_LOST:
					VK_DeviceLost("vkGetFenceStatus", VK_ERROR_DEVICE_LOST);
					return false;
				default:
					return false;
				}
				break;
			}
		}
		else
		{
			// NVIDIA Wayland immediate: a long blocking wait can return ~10 ms
			// after a sub-ms frame. Retry short blocking waits on the SAME fence;
			// a timeout never gives us an image. Back off for genuinely long waits.
			const unsigned int shortwaits = vk_short_acquire_wait ? 32 : 0;
			unsigned int timeouts = 0;
			for (;;)
			{
				uint64_t ns = stuck ? 50000000u : timeouts < shortwaits ? 500000u : 250000000u;
				VkResult err = vkWaitForFences(vk.device, 1, &vk.acquirefences[vk.acquirenext%ACQUIRELIMIT], VK_FALSE, ns);

				if (err == VK_SUCCESS)
				{
					retries = timeouts;
					break;
				}
				else if (err == VK_TIMEOUT)
				{
					if (stuck)
						return false;
					++timeouts;
					if (Sys_DoubleTime() >= deadline)
					{	//FTESurf Patch 2841: closed the game. A hidden window may get no image for as long as it is hidden:
						//let the game run on, and look again each frame.
						Con_Printf(CON_WARNING VK_NOIMAGE_TEXT);
						stuck = true;
						return false;
					}
					continue;
				}
				else if (err != VK_ERROR_OUT_OF_HOST_MEMORY && err != VK_ERROR_OUT_OF_DEVICE_MEMORY)
					VK_DeviceLost("vkWaitForFences", err);
				return false;
			}
		}
		VkAssert(vkResetFences(vk.device, 1, &vk.acquirefences[vk.acquirenext%ACQUIRELIMIT]));
	}
	stuck = false;
	vk.bufferidx = vk.acquirebufferidx[vk.acquirenext%ACQUIRELIMIT];
	vkph.wait = Sys_DoubleTime() - vkph.waitstart;	//FTESurf Patch 2204

	sem = vk.acquiresemaphores[vk.acquirenext%ACQUIRELIMIT];
	if (profile)
		source = vk.acquiresource[vk.acquirenext%ACQUIRELIMIT];
	VK_AcquireAdvance(&vk.acquirenext);

	//grab the first unused
	Sys_LockConditional(vk.submitcondition);
	// Use rendered-frame continuity, not host ticks (which can advance without acquiring a backbuffer).
	if (vk_motion_preview.ival || (vk_dlss.ival && vkdlss.sr.available) || (vk_dlss_nr.ival && vkdlss.nr.available) || (r_upscale.ival >= 3 && vkup.available))
		++vkmotion.frame;
	else
		vkmotion.valid = false;
	vk.frame = vk.unusedframes;
	vk.unusedframes = vk.frame->next;
	vk.frame->next = NULL;
	Sys_UnlockConditional(vk.submitcondition);

	VkAssert(vkResetFences(vk.device, 1, &vk.frame->finishedfence));

	vk.frame->backbuf = &vk.backbufs[vk.bufferidx];
	vk.rendertarg = vk.window = vk.frame->backbuf;

	vk.frame->numcbufs = 0;
	vk.rendertarg->cbuf = VK_AllocFrameCBuf();
	vk.frame->acquiresemaphore = sem;

	RSpeedEnd(RSPEED_SETUP);





	
	{
		VkCommandBufferBeginInfo begininf = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		VkCommandBufferInheritanceInfo inh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
		begininf.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		begininf.pInheritanceInfo = &inh;
		inh.renderPass = VK_NULL_HANDLE;	//unused
		inh.subpass = 0;					//unused
		inh.framebuffer = VK_NULL_HANDLE;	//unused
		inh.occlusionQueryEnable = VK_FALSE;
		inh.queryFlags = 0;
		inh.pipelineStatistics = 0;
		VkAssert(vkBeginCommandBuffer(vk.rendertarg->cbuf, &begininf));
		VKBE_ResetPushState();
		VK_CardMark(vk.rendertarg->cbuf, "the window");	//FTESurf Patch 3017
	}

	vk.frame->profileactive = vk.frame->profilescenerecorded = vk.frame->profileupscaled = false;
	vk.frame->profilewatermask = vk.frame->profilestagemask = 0;
	vk.frame->profiletarget = NULL;
	if (profile)
	{
		// P2585: measure the consumer's existing vkph.wait interval. Ring time
		// precedes the fence wait; fence time includes reset and reading the index.
		vk.frame->profileacquire.prep = prepared - vkph.waitstart;
		vk.frame->profileacquire.ring = ready - prepared;
		vk.frame->profileacquire.fence = vkph.wait - (ready - vkph.waitstart);
		vk.frame->profileacquire.timeouts = retries;
		vk.frame->profileacquire.source = source;
		vk.frame->profileacquire.prepared = prepared;
		vk.frame->profileacquire.ready = ready;
		if (!vk.frame->profilepool)
		{
			VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
			qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
			qi.queryCount = VK_PROFILE_QUERY_COUNT;
			if (vkCreateQueryPool(vk.device, &qi, vkallocationcb, &vk.frame->profilepool) != VK_SUCCESS)
				vk.frame->profilepool = VK_NULL_HANDLE;
		}
		if (vk.frame->profilepool)
		{
			vk.frame->profileactive = true;
			vkCmdResetQueryPool(vk.rendertarg->cbuf, vk.frame->profilepool, 0, 2);
			vkCmdWriteTimestamp(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk.frame->profilepool, 0);
		}
	}
	else
	{
		vk.profilems = vk.profilescenems = 0;
		vk.profileframes = vk.profilesceneframes = 0;
		memset(vk.profilewater, 0, sizeof(vk.profilewater));
		memset(vk.profilestages, 0, sizeof(vk.profilestages));
		memset(&vk.profileupscale, 0, sizeof(vk.profileupscale));
		memset(&vk.profileworst, 0, sizeof(vk.profileworst));
	}
	VK_PipelineHud_FrameStart();	//FTESurf Patch 2204
#ifdef VK_API_VERSION_1_2
	VK_LowLatency_FrameBegin();	//FTESurf Patch 2656
#endif

	if (!(vk.rendertarg->rpassflags & RP_PRESENTABLE))
	{
		VkImageMemoryBarrier imgbarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		imgbarrier.pNext = NULL;
		imgbarrier.srcAccessMask = 0;//VK_ACCESS_MEMORY_READ_BIT;
		imgbarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		imgbarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;//vk.rendertarg->colour.layout;	//'Alternately, oldLayout can be VK_IMAGE_LAYOUT_UNDEFINED, if the image's contents need not be preserved.'
		imgbarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		imgbarrier.image = vk.frame->backbuf->colour.image;
		imgbarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imgbarrier.subresourceRange.baseMipLevel = 0;
		imgbarrier.subresourceRange.levelCount = 1;
		imgbarrier.subresourceRange.baseArrayLayer = 0;
		imgbarrier.subresourceRange.layerCount = 1;
		imgbarrier.srcQueueFamilyIndex = vk.queuefam[1];
		imgbarrier.dstQueueFamilyIndex = vk.queuefam[0];
		if (vk.frame->backbuf->firstuse)
		{
			imgbarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			imgbarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imgbarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		}
		vk.rendertarg->colour.layout = imgbarrier.newLayout;
		vkCmdPipelineBarrier(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &imgbarrier);
	}
	// Both frame-start clear passes transition the depth/stencil attachment from UNDEFINED.
	VKBE_RestartFrame();
	VK_MemoryTell();	//FTESurf Patch 2927

	{
		int rp = vk.frame->backbuf->rpassflags;
		VkClearValue	clearvalues[3];
		extern cvar_t r_clear;
		VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};

		//attachments are: screen[1], depth[msbits], (screen[msbits])

		clearvalues[0].color.float32[0] = !!(r_clear.ival & 1);
		clearvalues[0].color.float32[1] = !!(r_clear.ival & 2);
		clearvalues[0].color.float32[2] = !!(r_clear.ival & 4);
		clearvalues[0].color.float32[3] = 1;
		clearvalues[1].depthStencil.depth = 1.0;
		clearvalues[1].depthStencil.stencil = 0;

		if (rp & RP_MULTISAMPLE)
		{
			clearvalues[2].color.float32[0] = !!(r_clear.ival & 1);
			clearvalues[2].color.float32[1] = !!(r_clear.ival & 2);
			clearvalues[2].color.float32[2] = !!(r_clear.ival & 4);
			clearvalues[2].color.float32[3] = 1;
			rpbi.clearValueCount = 3;
		}
		else
			rpbi.clearValueCount = 2;

		if (r_clear.ival || vk.frame->backbuf->firstuse)
			rpbi.renderPass = VK_GetRenderPass(RP_FULLCLEAR|rp);
		else
			rpbi.renderPass = VK_GetRenderPass(RP_DEPTHCLEAR|rp);
		rpbi.framebuffer = vk.frame->backbuf->framebuffer;
		rpbi.renderArea.offset.x = 0;
		rpbi.renderArea.offset.y = 0;
		rpbi.renderArea.extent.width = vk.frame->backbuf->colour.width;
		rpbi.renderArea.extent.height = vk.frame->backbuf->colour.height;
		rpbi.pClearValues = clearvalues;
		vkCmdBeginRenderPass(vk.rendertarg->cbuf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

		vk.frame->backbuf->width = rpbi.renderArea.extent.width;
		vk.frame->backbuf->height = rpbi.renderArea.extent.height;

		rpbi.clearValueCount = 0;
		rpbi.pClearValues = NULL;
		rpbi.renderPass = VK_GetRenderPass(RP_RESUME|rp);
		vk.rendertarg->restartinfo = rpbi;
		vk.rendertarg->depthcleared = true;
	}
	vk.frame->backbuf->firstuse = false;
	return true;
}

struct vk_presented
{
	struct vk_fencework fw;
	struct vkframe *frame;
};
static qboolean VK_ProfileSpan(VkQueryPool pool, unsigned int start, double *ms)
{
	uint64_t t[2], delta;
	// The submission fence already signalled; never add a GPU wait here.
	if (vkGetQueryPoolResults(vk.device, pool, start, 2, sizeof(t), t,
		sizeof(t[0]), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
		return false;
	delta = t[1] - t[0];
	if (vk.timestampbits < 64)
		delta &= (1ULL << vk.timestampbits) - 1;
	*ms += (double)delta * vk.limits.timestampPeriod / 1e6;
	return true;
}

static double VK_AcquireSeconds(const struct vk_acquire_profile *a)
{
	return a->prep + a->ring + a->fence;
}

void VK_Presented(void *fw)
{
	struct vk_presented *pres = fw;
	struct vkframe *frame = pres->frame;
	pres->fw.fence = VK_NULL_HANDLE;	//don't allow that to be freed.

	if (frame->profileactive && vk_gpu_profile.ival > 0)
	{
		unsigned int i;
		for (i = 0; i < countof(vk.profilewater); ++i)
		{
			if ((frame->profilewatermask & (1u << i)) && VK_ProfileSpan(frame->profilepool, 4 + i*2, &vk.profilewater[i].gpu))
			{
				vk.profilewater[i].cpu += frame->profilewatercpu[i];
				++vk.profilewater[i].samples;
			}
		}
		for (i = 0; i < VK_PROFILE_SCENE_STAGES; ++i)
		{
			if ((frame->profilestagemask & (1u << i)) &&
				VK_ProfileSpan(frame->profilepool, VK_PROFILE_SCENE_FIRST + i * 2, &vk.profilestages[i].ms))
				++vk.profilestages[i].samples;
		}
		if (frame->profileupscaled && VK_ProfileSpan(frame->profilepool, VK_PROFILE_UPSCALE, &vk.profileupscale.ms))
			++vk.profileupscale.samples;
		if (frame->profilescenerecorded && VK_ProfileSpan(frame->profilepool, 2, &vk.profilescenems))
			++vk.profilesceneframes;
		if (VK_ProfileSpan(frame->profilepool, 0, &vk.profilems))
		{
			if (VK_AcquireSeconds(&frame->profileacquire) > VK_AcquireSeconds(&vk.profileworst))
				vk.profileworst = frame->profileacquire;
			++vk.profileframes;
		}
		if (vk.profileframes >= (unsigned int)vk_gpu_profile.ival)
		{
			const struct vk_acquire_profile *a = &vk.profileworst;
			Con_Printf("vk_gpu_profile: worst CPU acquire %.3f ms (prep %.3f, ring %.3f, fence %.3f, %u timeouts)\n",
				1000 * VK_AcquireSeconds(a), 1000 * a->prep, 1000 * a->ring, 1000 * a->fence, a->timeouts);
			if (a->source.returned)
			{
				const struct vk_acquire_source *s = &a->source;
				Con_Printf("vk_gpu_profile: producer %u (credits %u, misses %u, %s) queue %.3f submit %.3f gap %.3f present %.3f next %.3f ms; returned vs ring start %+.3f ms, observed %.3f ms later; refills %u\n",
					s->serial, s->credits, s->misses, s->blocking ? "blocking" : "poll",
					1000*(s->submit-s->queued), 1000*(s->submitted-s->submit), 1000*(s->present-s->submitted),
					1000*(s->presented-s->present), 1000*(s->returned-s->request),
					1000*(s->returned-a->prepared), 1000*(a->ready-s->returned), s->refilled);
			}
			memset(&vk.profileworst, 0, sizeof(vk.profileworst));
			if (vk.profilesceneframes)
				Con_Printf("vk_gpu_profile: %.3f ms scene RTT (%u), %.3f ms backbuffer (%u) GPU span\n",
					vk.profilescenems / vk.profilesceneframes, vk.profilesceneframes,
					vk.profilems / vk.profileframes, vk.profileframes);
			else
				Con_Printf("vk_gpu_profile: %.3f ms backbuffer (%u) GPU span\n",
					vk.profilems / vk.profileframes, vk.profileframes);
			for (i = 0; i < countof(vk.profilewater); ++i)
			{
				unsigned int n = vk.profilewater[i].samples;
				if (n)
					Con_Printf("vk_gpu_profile: first %s %.3f ms GPU span, %.3f ms CPU recording (%u samples)\n",
						i ? "refraction" : "reflection", vk.profilewater[i].gpu / n, vk.profilewater[i].cpu / n, n);
			}
			if (vk.profileupscale.samples)
				Con_Printf("vk_gpu_profile: upscaler %.3f ms GPU span (%u samples)\n",
					vk.profileupscale.ms / vk.profileupscale.samples, vk.profileupscale.samples);
			if (frame->profilescenerecorded && frame->profilestagemask)
			{
				static const char *const names[VK_PROFILE_SCENE_STAGES] = {"sky", "opaque", "transparent", "realtime lights", "render queue"};
				for (i = 0; i < VK_PROFILE_SCENE_STAGES; ++i)
				{
					unsigned int n = vk.profilestages[i].samples;
					if (n)
						Con_Printf("vk_gpu_profile: stages %s=%.3fms/%u\n", names[i], vk.profilestages[i].ms / n, n);
				}
			}
			memset(vk.profilewater, 0, sizeof(vk.profilewater));
			memset(vk.profilestages, 0, sizeof(vk.profilestages));
			memset(&vk.profileupscale, 0, sizeof(vk.profileupscale));
			vk.profilems = vk.profilescenems = 0;
			vk.profileframes = vk.profilesceneframes = 0;
		}
	}
	frame->profileactive = false;
	VK_PipelineHud_FrameDone(frame);	//FTESurf Patch 2204

	while(frame->frameendjobs)
	{
		struct vk_frameend *job = frame->frameendjobs;
		frame->frameendjobs = job->next;
		job->FrameEnded(job+1);
		Z_Free(job);
	}

	frame->next = vk.unusedframes;
	vk.unusedframes = frame;
}

#if 0
void VK_DebugFramerate(void)
{
	static double lastupdatetime;
	static double lastsystemtime;
	double t;
	extern int fps_count;
	float lastfps;

	float frametime;

	t = Sys_DoubleTime();
	if ((t - lastupdatetime) >= 1.0)
	{
		lastfps = fps_count/(t - lastupdatetime);
		fps_count = 0;
		lastupdatetime = t;

		OutputDebugStringA(va("%g fps\n", lastfps));
	}
	frametime = t - lastsystemtime;
	lastsystemtime = t;
}
#endif

qboolean	VK_SCR_UpdateScreen			(void)
{
	VkImageLayout fblayout;
	float phbehind = 0;	//FTESurf Patch 2204: r_pipelinehud
	double phsubmit = 0;

	VK_FencedCheck();

	//a few cvars need some extra work if they're changed
	if ((vk.allowsubmissionthread && vk_submissionthread.modified) || vid_vsync.modified || vk_waitfence.modified || vid_triplebuffer.modified || vid_srgb.modified || vid_multisample.modified || vk_hdr.modified ||
		(vid_multisample.ival > 1 && vk_dlss_onesample != VK_DLSS_OneSample()))
		vk.neednewswapchain = true;

	if (vk.devicelost)
	{	//reset everything. The driver may be being replaced, so a second loss waits for the rest of its files.
		//FTESurf Patch 2841: a card that keeps failing used to restart forever.
		extern qboolean R_FallBackRenderer(void);
		extern qboolean scr_loadingpumping;
		static double lasttime;
		static unsigned int losses;
		if (scr_loadingpumping)
			return false;	//drawn from inside a loader, which still uses what a restart frees
		losses = (losses && Sys_DoubleTime() - lasttime < 60) ? losses + 1 : 1;
		if (vkcm.told)	//FTESurf Patch 3017: the game goes on, but the next start offers to send this
			Log_CardLost(vkcm.what);
		if (losses < 3 || !R_FallBackRenderer())
		{
			Sys_Sleep(losses > 1 ? 5 : 0.5);
			Con_Printf("Restarting video\n");
			Cmd_ExecuteString("vid_restart", RESTRICT_LOCAL);
		}
		else
			losses = 0;
		lasttime = Sys_DoubleTime();
		return false;
	}

	{
		extern qboolean scr_loadingpumping;
		if (!scr_loadingpumping && !vk.frame)
		{	//FTESurf Patch 2657, as GL_LateWarp_FrameReset: before CSQC writes a run's .view header
			LateWarp_RunLatch();
			LateWarp_FrameAbort();
#ifdef VKLW2
			VKLW2_Refresh();	//FTESurf Patch 2700: may ask for another swapchain
#endif
		}
	}

#ifdef VKLAT_REFLEX
	if (vk.khr_swapchain && vklat.wanted != VK_LowLatency_WantReflex())	//FTESurf Patch 2656: a swapchain is made with or without it (after VKLW2_Refresh: one new swapchain for both)
	{
		vklat.wanted = VK_LowLatency_WantReflex();
		vk.neednewswapchain = true;
	}
#endif

	if (vk.neednewswapchain && !vk.frame)
	{
#ifdef MULTITHREAD
		//kill the thread
		if (vk.submitthread)
		{
			Sys_LockConditional(vk.submitcondition);	//annoying, but required for it to be reliable with respect to other things.
			Sys_ConditionSignal(vk.submitcondition);
			Sys_UnlockConditional(vk.submitcondition);
			VK_JoinSubmitThread();
		}
#endif
		//make sure any work is actually done BEFORE the swapchain gets destroyed
		while (vk.work)
		{
			Sys_LockConditional(vk.submitcondition);
			VK_Submit_DoWork();
			Sys_UnlockConditional(vk.submitcondition);
		}
		if (vk.dopresent)
			vk.dopresent(NULL);
		VK_WaitIdle();
		if (!VK_CreateSwapChain())
			return false;
		vk.neednewswapchain = false;

#ifdef MULTITHREAD
		if (vk.allowsubmissionthread && (vk_submissionthread.ival || !*vk_submissionthread.string))
		{
			vk.submitthread = Sys_CreateThread("vksubmission", VK_Submit_Thread, NULL, THREADP_HIGHEST, 0);
		}
#endif
	}

	// A loading callback can be reached from texture work inside a normal draw.
	// Never acquire/submit a second frame while the current one is being built.
	if (vk.frame)
		return false;
	if (!VK_SCR_GrabBackBuffer())
		return false;

	++scr_frame_serial;
	VKBE_Set2D(true);
	VKBE_SelectDLight(NULL, vec3_origin, NULL, 0);

	VK_HDR_FrameBegin();	//FTESurf Patch 3012
	VK_LateWarp_FrameBegin();	//FTESurf Patch 2657
	VK_FilmBegin();	//FTESurf Patch 2840
	VK_PaintScreen();
	VKBE_RT2D_Release();

	if (R2D_Flush)
		R2D_Flush();
	VKVID_FilmShow(1);	//a loading screen ends the frame before Media_RecordFrame
	VK_LateWarp_Composite();	//FTESurf Patch 2657: reads the mouse once more
	VK_HDR_FrameEnd();	//FTESurf Patch 3012

	vkCmdEndRenderPass(vk.rendertarg->cbuf);

	fblayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	if (vk_film.got)	//FTESurf Patch 2840: the film's own pass was submitted before this command buffer
	{
		VK_RecordShot(vk.rendertarg->cbuf, &vk_film.rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, vk_film.got, NULL, true);
		vk_film.got = NULL;
	}
	if (vk_shotreqs)	//FTESurf Patch 2516
	{
		vkshotgot_t got = vk_shotreq[0].got;
		void *ctx = vk_shotreq[0].ctx;
		memmove(vk_shotreq, vk_shotreq+1, sizeof(*vk_shotreq)*(--vk_shotreqs));
		if (vkhdr.on)	//FTESurf Patch 3012: the frame before it became the monitor's own code
			VK_RecordShot(vk.rendertarg->cbuf, &vkhdr.rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, got, ctx, false);
		else
		VK_RecordShot(vk.rendertarg->cbuf, vk.frame->backbuf,
				(vk.frame->backbuf->rpassflags & RP_PRESENTABLE) ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : fblayout,
				VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, got, ctx, false);
	}

	if (!(vk.frame->backbuf->rpassflags & RP_PRESENTABLE))
	{
		VkImageMemoryBarrier imgbarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		imgbarrier.pNext = NULL;
		imgbarrier.srcAccessMask = /*VK_ACCESS_TRANSFER_READ_BIT|*/VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		imgbarrier.dstAccessMask = 0;
		imgbarrier.oldLayout = fblayout;
		imgbarrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		imgbarrier.image = vk.frame->backbuf->colour.image;
		imgbarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imgbarrier.subresourceRange.baseMipLevel = 0;
		imgbarrier.subresourceRange.levelCount = 1;
		imgbarrier.subresourceRange.baseArrayLayer = 0;
		imgbarrier.subresourceRange.layerCount = 1;
		imgbarrier.srcQueueFamilyIndex = vk.queuefam[0];
		imgbarrier.dstQueueFamilyIndex = vk.queuefam[1];
		vkCmdPipelineBarrier(vk.rendertarg->cbuf,  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &imgbarrier);
		vk.rendertarg->colour.layout = imgbarrier.newLayout;
	}

	if (vk.frame->profileactive)
		vkCmdWriteTimestamp(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->profilepool, 1);
	phbehind = VK_PipelineHud_FrameEnd();	//FTESurf Patch 2204
	VK_CardMark(vk.rendertarg->cbuf, "the end of a frame");	//FTESurf Patch 3017
	VkAssert(vkEndCommandBuffer(vk.rendertarg->cbuf));

	VKBE_FlushDynamicBuffers();

	{
		struct vk_presented *fw = Z_Malloc(sizeof(*fw));
		fw->fw.Passed = VK_Presented;
		fw->fw.fence = vk.frame->finishedfence;
		fw->frame = vk.frame;
		//hand over any post-frame jobs to the frame in question.
		vk.frame->frameendjobs = vk.frameendjobs;
		vk.frameendjobs = NULL;

		phsubmit = Sys_DoubleTime();	//FTESurf Patch 2204: the frame's CPU work ends here (GL: the swap starts)
		vk.frame->presentat = 0;
#ifdef VKPACE
		VK_PaceFrame(vk.frame);
#endif
		if (vk.frame->profileactive)
			vk.frame->profilesubmit.queued = phsubmit;
		vk.frame->refill = VK_AcquirePolicy(vk_short_acquire_wait && vk.submitthread && vk.dopresent == VK_DoPresent &&
			vk.acquirefences[0], vk_acquire_refill.ival, vkph.wait);
#ifdef VKLW2
		if (lw2.engaged)
		{	//FTESurf Patch 2700: nothing of ours is presented; the presenter shows the set from when the card has drawn it
			const uint64_t drawn = vk.frame->latid;
			VK_Submit_Work(vk.rendertarg->cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, vk.frame->finishedfence, vk.frame, &fw->fw);
			VKLW2_Publish(drawn);
		}
		else
#endif
		VK_Submit_Work(vk.rendertarg->cbuf, vk.frame->acquiresemaphore, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, vk.frame->backbuf->presentsemaphore, vk.frame->finishedfence, vk.frame, &fw->fw);
	}

	//now would be a good time to do any compute work or lightmap updates...

	vk.frame = NULL;
	{
		extern void R_VulkanTrialOver(qboolean frame);
		R_VulkanTrialOver(true);
	}

	VK_FencedCheck();

	VID_SwapBuffers();
	LateWarp_FrameEnd(phsubmit, 0);	//FTESurf Patch 2657
	if (R_PipelineHud_Active())
	{	//FTESurf Patch 2204: the image wait at the frame's start is its swap wait (VK_PipelineHud_FrameStart's comment)
		double now = Sys_DoubleTime();
		R_PipelineHud_Swap(phsubmit - vkph.wait, now, phbehind);
	}
#ifdef VK_API_VERSION_1_2
	VK_LowLatency_Report();	//FTESurf Patch 2656
	VK_LowLatency_Wait();	//last: the next frame's time and input are read after it
#endif

#ifdef TEXTEDITOR
	if (editormodal)
	{	//FIXME
		VK_SCR_GrabBackBuffer();
	}
#endif
	return true;
}

static void VK_DestroyRenderPasses(void)
{
	int i;
	VKBE_WarmFinish(true);	//FTESurf Patch 2479: helpers compile against these passes; merge before vulkan.pcache is written
	for (i = 0; i < countof(vk.renderpass); i++)
	{
		if (vk.renderpass[i] != VK_NULL_HANDLE)
		{
			vkDestroyRenderPass(vk.device, vk.renderpass[i], vkallocationcb);
			vk.renderpass[i] = VK_NULL_HANDLE;
		}
	}
}
VkRenderPass VK_GetRenderPass(int pass)
{
	VkRenderPass handle = VK_NULL_HANDLE;
	VkResult err = VK_TryGetRenderPass(pass, &handle);
	if (err)
		Sys_Error("%s creating render pass %i\n", VK_VKErrorToString(err), pass);
	return handle;
}

// An optional pipeline may need a compatible pass before the first scene.
// Do not publish an undefined driver output or make a failed prediction fatal.
VkResult VK_TryGetRenderPass(int pass, VkRenderPass *handle)
{
	VkResult err;
	VkRenderPass created = VK_NULL_HANDLE;
	int numattachments;
	static	VkAttachmentReference color_reference;
	static	VkAttachmentReference depth_reference;
	static	VkAttachmentReference resolve_reference;
	static	VkAttachmentDescription attachments[3] = {{0}};
	static	VkSubpassDescription subpass = {0};
	static 	VkRenderPassCreateInfo rp_info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	// A clear that discards contents still needs to order its implicit layout
	// transition after an earlier attachment store on the same queue. Use the
	// same dependency for every compatible clear/resume variant.
	static const VkSubpassDependency attachmentacquire = {
		.srcSubpass = VK_SUBPASS_EXTERNAL,
		.dstSubpass = 0,
		.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
	};
	VkSubpassDependency dependencies[2] = {attachmentacquire};

//two render passes are compatible for piplines when they match exactly except for:
//initial and final layouts in attachment descriptions.
//load and store operations in attachment descriptions.
//image layouts in attachment references.

	if (vk.multisamplebits == VK_SAMPLE_COUNT_1_BIT)
		pass &= ~RP_MULTISAMPLE;	//no difference

	if (vk.renderpass[pass] != VK_NULL_HANDLE)
	{
		*handle = vk.renderpass[pass];
		return VK_SUCCESS;
	}

	numattachments = 0;
	if ((pass&3)==RP_DEPTHONLY)
		color_reference.attachment = ~(uint32_t)0;	//no colour buffer...
	else
		color_reference.attachment = numattachments++;
	depth_reference.attachment = numattachments++;
	resolve_reference.attachment = ~(uint32_t)0;
	if ((pass & RP_MULTISAMPLE) && color_reference.attachment != ~(uint32_t)0)
	{	//if we're using multisample, then render to a third texture, with a resolve to the original colour texture.
		resolve_reference.attachment = color_reference.attachment;
		color_reference.attachment = numattachments++;
	}

	color_reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	depth_reference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	resolve_reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	if (color_reference.attachment != ~(uint32_t)0)
	{
		if (pass&RP_FP16)
			attachments[color_reference.attachment].format = VK_FORMAT_R16G16B16A16_SFLOAT;
		else if (pass&RP_RGB10)
			attachments[color_reference.attachment].format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
		else if (pass&RP_RGBA8)
			attachments[color_reference.attachment].format = VK_FORMAT_R8G8B8A8_UNORM;
		else if (pass&RP_R32F)
			attachments[color_reference.attachment].format = VK_FORMAT_R32_SFLOAT;
		else if (pass&RP_VR)
			attachments[color_reference.attachment].format = vk.backbufformat;	//FIXME
		else
			attachments[color_reference.attachment].format = vk.backbufformat;
		attachments[color_reference.attachment].samples = (pass & RP_MULTISAMPLE)?vk.multisamplebits:VK_SAMPLE_COUNT_1_BIT;
//		attachments[color_reference.attachment].loadOp = pass?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[color_reference.attachment].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		attachments[color_reference.attachment].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[color_reference.attachment].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[color_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachments[color_reference.attachment].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}

	if (depth_reference.attachment != ~(uint32_t)0)
	{
		attachments[depth_reference.attachment].format = vk.depthformat;
		attachments[depth_reference.attachment].samples = (pass & RP_MULTISAMPLE)?vk.multisamplebits:VK_SAMPLE_COUNT_1_BIT;
//		attachments[depth_reference.attachment].loadOp = pass?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;
		attachments[depth_reference.attachment].storeOp = VK_ATTACHMENT_STORE_OP_STORE;//VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[depth_reference.attachment].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[depth_reference.attachment].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[depth_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		attachments[depth_reference.attachment].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	}

	if (resolve_reference.attachment != ~(uint32_t)0)
	{
		// An MSAA resolve keeps the source format, including offscreen FP16.
		attachments[resolve_reference.attachment].format = attachments[color_reference.attachment].format;
		attachments[resolve_reference.attachment].samples = VK_SAMPLE_COUNT_1_BIT;
		attachments[resolve_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[resolve_reference.attachment].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		attachments[resolve_reference.attachment].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[resolve_reference.attachment].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachments[resolve_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		attachments[resolve_reference.attachment].finalLayout = (pass&RP_PRESENTABLE)?VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.flags = 0;
	subpass.inputAttachmentCount = 0;
	subpass.pInputAttachments = NULL;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &color_reference;
	subpass.pResolveAttachments = (resolve_reference.attachment != ~(uint32_t)0)?&resolve_reference:NULL;
	subpass.pDepthStencilAttachment = &depth_reference;
	subpass.preserveAttachmentCount = 0;
	subpass.pPreserveAttachments = NULL;

	rp_info.attachmentCount = numattachments;
	rp_info.pAttachments = attachments;
	rp_info.subpassCount = 1;
	rp_info.pSubpasses = &subpass;
	rp_info.dependencyCount = 1;
	rp_info.pDependencies = dependencies;
	if (resolve_reference.attachment != ~(uint32_t)0)
	{
		// The offscreen resolve is sampled by a later pass, possibly at a
		// different pixel. Order both implicit resolve-image transitions.
		const VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dependencies[0].srcStageMask |= shaders;
		dependencies[0].srcAccessMask |= VK_ACCESS_SHADER_READ_BIT;
		dependencies[0].dependencyFlags = 0;
		dependencies[1] = (VkSubpassDependency){
			.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
			.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			.dstStageMask = shaders, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		};
		rp_info.dependencyCount = 2;
	}

	switch(pass&3)
	{
	case RP_RESUME:
		//nothing cleared, both are just re-loaded.
		attachments[color_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachments[depth_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		break;
	case RP_DEPTHCLEAR:
		//depth cleared, colour is whatever.
		attachments[depth_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		attachments[color_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[depth_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		break;
	case RP_FULLCLEAR:
		// Both cleared, optionally after caller-supplied layout transitions.
		if (!(pass & RP_ATTACHMENTS_READY))
		{
			attachments[color_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			attachments[depth_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		}
		attachments[color_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		attachments[depth_reference.attachment].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		break;
	case RP_DEPTHONLY:
		attachments[depth_reference.attachment].loadOp = (pass & RP_LOADDEPTH) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
		// Keep the pass compatible with the stock depth pipeline. The Source
		// diagnostic takes explicit ownership of both layout transitions.
		if (!(pass & RP_ATTACHMENTS_READY))
		{
			attachments[depth_reference.attachment].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			attachments[depth_reference.attachment].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
	}

	err = vkCreateRenderPass(vk.device, &rp_info, vkallocationcb, &created);
	if (err)
		return err;
	*handle = vk.renderpass[pass] = created;
	DebugSetName(VK_OBJECT_TYPE_RENDER_PASS, (uint64_t)created, va("RP%i", pass));
	return VK_SUCCESS;
}

#ifdef VKPACE
/*FTESurf Patch 2853: sys_framepacing 5 (Patch 1413, OpenGL only until now): a frame starts its predicted render time before
  its slot, and its present is held to the slot. OpenGL's main thread holds the swap. Here the frame is submitted at once and
  the thread that presents waits, so the card draws meanwhile. r_latewarp times its frames itself, and so does Reflex while
  the cap is not met (VK_LowLatency_Cap).*/
static struct
{
	volatile unsigned int presents;	//start and end belong to this one. Only the presenting thread writes
	volatile double start, end;
	unsigned int seen;				//main thread
	volatile double when[16];		//the latest presents' ends, for the frame time display
	unsigned int counted;			//main thread: shown so far
} vkpace;
static void VK_PaceHold(double until)
{
#ifdef _WIN32
	const double spin = 0.002;	//Sleep's own precision
#else
	const double spin = 0.0003;
#endif
	double left = until - Sys_DoubleTime();
	if (left > 1)
		return;	//a clock that was stepped back
	if (left > spin)
		Sys_Sleep(left - spin);
	while (Sys_DoubleTime() < until)
	{
#if defined(_WIN32)
		YieldProcessor();
#elif defined(__i386__) || defined(__x86_64__)
		__builtin_ia32_pause();
#endif
	}
}
//main thread, just before the frame is handed over
static void VK_PaceFrame(struct vkframe *frame)
{
	extern double Sys_FramePacePresentTarget(void);
	extern void Sys_FramePace_Planned(double when);
	extern void Sys_FramePace_RecordPresent(double swapstart, double swapend);
	extern qboolean Sys_FramePacePredictActive(void);
	const unsigned int n = VK_AcquireRead(&vkpace.presents);
	double now, target;
	if (n != vkpace.seen)
	{
		vkpace.seen = n;
		Sys_FramePace_RecordPresent(vkpace.start, vkpace.end);
	}
	target = Sys_FramePacePredictActive() ? Sys_FramePacePresentTarget() : 0;
	now = Sys_DoubleTime();
	frame->presentat = target > now ? target : 0;
	Sys_FramePace_Planned(max(target, now));
#ifdef VKLAT_REFLEX
	VK_LowLatency_Cap(target, now);
#endif
}
#endif
//FTESurf Patch 3028: the presents since the last call, oldest first; -1: they are not timed here, and the caller takes its own clock
int VK_PresentTimes(double *when, int most)
{
#ifdef VKPACE
	unsigned int n = VK_AcquireRead(&vkpace.presents), i = vkpace.counted;
	int c = 0;
	if (vk.dopresent != VK_DoPresent)
		return -1;
	if (n - i > countof(vkpace.when)/2)
		i = n - countof(vkpace.when)/2;	//long ago: the older ones may be written over while they are read
	for (; i != n && c < most; i++)
		when[c++] = vkpace.when[i % countof(vkpace.when)];
	vkpace.counted = i;
	return c;
#else
	return -1;
#endif
}
//whether nothing else times the presents (client/sys_linux.c, sys_win.c)
qboolean VK_FramePaceable(void)
{
#ifdef VKPACE
	static const cvar_t *latewarp;
	if (!latewarp)
		latewarp = Cvar_FindVar("r_latewarp");
#ifdef VKLAT_REFLEX
	if (vklat.mode && !vkcap.paced)
		return false;
#endif
#ifdef VK_API_VERSION_1_2
	if (vklat.antilag)
		return false;
#endif
	return vk.dopresent == VK_DoPresent && !(latewarp && latewarp->ival) && !vid.vr;
#else
	return false;
#endif
}

/*FTESurf Patch 2926: the image after a present. This waited without an end, so a desktop that froze or crashed held this
  thread in the driver and the main thread with it: the game took a whole core, could not be told to quit and saved nothing.
  The wait now goes in slices. It goes on for as long as the desktop takes (a hidden window may get no image until it is
  shown), but once somebody waits for this thread to end it has half a second left. Without the image, acquireowed.*/
#define VK_ACQUIRE_SLICE 50000000u
static VkResult VK_AcquireImage(uint64_t timeout, int r)
{
	double giveup = 0;
	for (;;)
	{
		VkResult err = vkAcquireNextImageKHR(vk.device, vk.swapchain, timeout, vk.acquiresemaphores[r], vk.acquirefences[r], &vk.acquirebufferidx[r]);
		if (!timeout || (err != VK_TIMEOUT && err != VK_NOT_READY))
			return err;
		if (vk.neednewswapchain)
		{
			const double now = Sys_DoubleTime();
			if (!giveup)
				giveup = now + 0.5;
			else if (now >= giveup)
				return err;
		}
	}
}

void VK_DoPresent(struct vkframe *theframe)
{
	VkResult err;
	uint32_t framenum;
	struct vk_acquire_source *source;
	VkPresentInfoKHR presinfo = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
#ifdef VKLAT_REFLEX
	VkPresentIdKHR presentid;
#endif
	if (!theframe)
		return;	//used to ensure that the queue is flushed at shutdown
	source = (vk.dopresent == VK_DoPresent && theframe->profileactive) ? &theframe->profilesubmit : NULL;
#ifdef VKLAT_REFLEX
	VK_LowLatency_PresentStart(theframe, &presinfo, &presentid);	//FTESurf Patch 2656
#endif
	framenum = theframe->backbuf - vk.backbufs;
	presinfo.waitSemaphoreCount = 1;
	presinfo.pWaitSemaphores = &theframe->backbuf->presentsemaphore;
	presinfo.swapchainCount = 1;
	presinfo.pSwapchains = &vk.swapchain;
	presinfo.pImageIndices = &framenum;

#ifdef WAYLANDQUAKE
	{	//FTESurf Patch 2204: r_pipelinehud's presentation feedback rides on the driver's commit, the next on our surface
		extern void WL_PipelineHud_VKFeedback(unsigned int frame);
		extern void WL_VKFrameCallback(void);
		WL_PipelineHud_VKFeedback(theframe->phframe);
		WL_VKFrameCallback();	//FTESurf Patch 2206: with vsync, the next frame waits for the compositor's call (as GL)
	}
#endif
#ifdef VKPACE
	if (theframe->presentat)
		VK_PaceHold(theframe->presentat);
#endif
	{
		RSpeedMark();
#ifdef VKPACE
		vkpace.start = Sys_DoubleTime();
#endif
		if (source)
			source->present = Sys_DoubleTime();
		err = vkQueuePresentKHR(vk.queue_present, &presinfo);
#ifdef VKPACE
		vkpace.end = Sys_DoubleTime();
		vkpace.when[vkpace.presents % countof(vkpace.when)] = vkpace.end;
		VK_AcquireAdvance(&vkpace.presents);
#endif
		if (source)
			source->presented = Sys_DoubleTime();
#ifdef VKLAT_REFLEX
		VK_LowLatency_PresentEnd(theframe);	//FTESurf Patch 2656
#endif
		RSpeedEnd(RSPEED_PRESENT);
	}
	{
		RSpeedMark();
		if (err)
		{
			if (err == VK_SUBOPTIMAL_KHR)
				Con_DPrintf("vkQueuePresentKHR: VK_SUBOPTIMAL_KHR\n");
			else if (err == VK_ERROR_OUT_OF_DATE_KHR)
				Con_DPrintf("vkQueuePresentKHR: VK_ERROR_OUT_OF_DATE_KHR\n");
#ifdef VK_EXT_full_screen_exclusive
			else if (err == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT)
				Con_DPrintf("vkQueuePresentKHR: exclusive mode lost\n");
#endif
			else
				VK_DeviceLost("vkQueuePresentKHR", err);
			vk.neednewswapchain = true;
		}
		else
		{
			// P2611: only the producer accounts for images not yet presented.
			// A ring entry consumed during a poll may be drawing or queued.
			qboolean refill = false;
			int r;
			uint64_t timeout;
			--vk.acquirecredits;
		request:
			r = vk.acquirelast%ACQUIRELIMIT;
			timeout = !refill && vk.acquirelast == VK_AcquireRead(&vk.acquirenext) ? VK_ACQUIRE_SLICE : 0;
			if (source)
				source->request = Sys_DoubleTime();
			err = VK_AcquireImage(timeout, r);
			switch(err)
			{
			case VK_SUBOPTIMAL_KHR:
			case VK_SUCCESS:
				++vk.acquirecredits;
				if (refill)
					++vk.acquirerefilled;
				if (source)
				{
					source->returned = Sys_DoubleTime();
					source->serial = vk.acquirelast;
					source->credits = vk.acquirecredits;
					source->misses = vk.acquiremisses;
					source->refilled = vk.acquirerefilled;
					source->blocking = timeout != 0;
					vk.acquiresource[r] = *source;
				}
				else
					vk.acquiresource[r].returned = 0;
				VK_AcquireAdvance(&vk.acquirelast);
				if (err == VK_SUBOPTIMAL_KHR)
					vk.neednewswapchain = true;
				else if (!refill && theframe->refill == 2 && vk.acquirecredits < vk.acquirelimit)
				{
					// Do not sample the main thread's restart flag here. Teardown
					// joins this worker before draining its published images.
					refill = true;	// publish first, then one nonblocking attempt
					goto request;
				}
				break;

			case VK_TIMEOUT:	//'success', yet still no result
			case VK_NOT_READY:
				++vk.acquiremisses;
				if (timeout)
					vk.acquireowed = true;
				// A real last-image miss needs recovery. A poll losing a race
				// with the consumer does not: that frame still owes us a present.
				// FTESurf Patch 2995: P2611 did this for NVIDIA on Wayland only. Elsewhere the ring was read again here, so an image the
				// main thread took during the poll counted as the last one, and the whole swapchain was made anew. A poll (no timeout) is
				// made only with an image left in the ring, so there it is never needed.
				if (theframe->refill ? !vk.acquirecredits : timeout != 0)
					vk.neednewswapchain = true;
				break;

			case VK_ERROR_OUT_OF_DATE_KHR:
				//unable to present, but we at least don't need to throw everything away.
				vk.neednewswapchain = true;
				break;
			default:
				VK_DeviceLost("vkAcquireNextImageKHR", err);
				break;
			}
		}
		RSpeedEnd(RSPEED_ACQUIRE);
	}
}

static void VK_Submit_DoWork(void)
{
	VkCommandBuffer cbuf[64];
	VkSemaphore wsem[64];
	VkPipelineStageFlags wsemstageflags[64];
	VkSemaphore ssem[64][2];
#ifdef VK_API_VERSION_1_2
	VkTimelineSemaphoreSubmitInfo timeline;	//FTESurf Patch 2656: the frame's last submit, one a call
	uint64_t timelinevalues[2];
#endif
#ifdef VKLAT_REFLEX
	VkLatencySubmissionPresentIdNV latid[64];
#endif

	VkQueue	subqueue = NULL;
	VkSubmitInfo subinfo[64];
	unsigned int subcount = 0;
	struct vkwork_s *work;
	struct vkframe *present = NULL;
	VkFence waitfence = VK_NULL_HANDLE;
	VkResult err;
	struct vk_fencework *fencedwork = NULL;
	qboolean errored = false;

	while(vk.work && !present && !waitfence && !fencedwork && subcount < countof(subinfo))
	{
		work = vk.work;
		if (subcount && subqueue != work->queue)
			break;
#ifdef VKLW2
		if (subcount && lw2.engaged)
			break;	//FTESurf Patch 2700: job by job, so the presenter's gets in between
#endif
		subinfo[subcount].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		subinfo[subcount].pNext = NULL;
		subinfo[subcount].waitSemaphoreCount = work->semwait?1:0;
		subinfo[subcount].pWaitSemaphores = &wsem[subcount];
		wsem[subcount] = work->semwait;
		subinfo[subcount].pWaitDstStageMask = &wsemstageflags[subcount];
		wsemstageflags[subcount] = work->semwaitstagemask;
		subinfo[subcount].commandBufferCount = work->cmdbuf?1:0;
		subinfo[subcount].pCommandBuffers = &cbuf[subcount];
		cbuf[subcount] = work->cmdbuf;
		subinfo[subcount].signalSemaphoreCount = work->semsignal?1:0;
		subinfo[subcount].pSignalSemaphores = ssem[subcount];
		ssem[subcount][0] = work->semsignal;
#ifdef VKLAT_REFLEX
		if (work->latid && vklat.mode)
		{
			latid[subcount].sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV;
			latid[subcount].pNext = NULL;
			latid[subcount].presentID = work->latid;
			subinfo[subcount].pNext = &latid[subcount];
		}
#endif
#ifdef VK_API_VERSION_1_2
		if (work->present)
			VK_LowLatency_Submit(&subinfo[subcount], ssem[subcount], &timeline, timelinevalues, work->present);
#endif
		waitfence = work->fencesignal;
		fencedwork = work->fencedwork;
		subqueue = work->queue;

		subcount++;

		present = work->present;

		vk.work = work->next;
		Z_Free(work);
	}

	Sys_UnlockConditional(vk.submitcondition);	//don't block people giving us work while we're occupied
	if (subcount || waitfence)
	{
		RSpeedMark();
		if (present && present->profileactive)
			present->profilesubmit.submit = Sys_DoubleTime();
		err = vkQueueSubmit(subqueue, subcount, subinfo, waitfence);
		if (present && present->profileactive)
			present->profilesubmit.submitted = Sys_DoubleTime();
		if (err)
		{
			//out of memory too: this work's fence will never pass, and all later work waits behind it
			VK_DeviceLost("vkQueueSubmit", err);
			errored = true;
		}
		RSpeedEnd(RSPEED_SUBMIT);
	}

	if (present && !errored)
	{
#ifdef VK_API_VERSION_1_2
		VK_AntiLag_Present(present);	//FTESurf Patch 3016
#endif
		vk.dopresent(present);
	}
#ifdef VKLAT_REFLEX
	if (present)
		VK_LowLatency_Skipped(present);	//FTESurf Patch 2656
#endif
	
	Sys_LockConditional(vk.submitcondition);

	if (fencedwork)
	{	//this is used for loading and cleaning up things after the gpu has consumed it.
		if (vk.fencework_last)
		{
			vk.fencework_last->next = fencedwork;
			vk.fencework_last = fencedwork;
		}
		else
			vk.fencework_last = vk.fencework = fencedwork;
	}
}

#ifdef MULTITHREAD
//oh look. a thread.
//nvidia's drivers seem to like doing a lot of blocking in queuesubmit and queuepresent(despite the whole QUEUE thing).
//so thread this work so the main thread doesn't have to block so much.
int VK_Submit_Thread(void *arg)
{
	Sys_LockConditional(vk.submitcondition);
	while(!vk.neednewswapchain)
	{
		if (!vk.work)
			Sys_ConditionWait(vk.submitcondition);

		VK_Submit_DoWork();
	}
	Sys_UnlockConditional(vk.submitcondition);
	vk_submitended = true;
	return true;
}
#endif

void VK_Submit_Work(VkCommandBuffer cmdbuf, VkSemaphore semwait, VkPipelineStageFlags semwaitstagemask, VkSemaphore semsignal, VkFence fencesignal, struct vkframe *presentframe, struct vk_fencework *fencedwork)
{
	struct vkwork_s *work;
	struct vkwork_s **link;

	VK_UploadFlush();	//FTESurf Patch 3013: the uploads handed over before this go first
	work = Z_Malloc(sizeof(*work));

	work->queue = vk.queue_render;
	work->cmdbuf = cmdbuf;
	work->semwait = semwait;
	work->semwaitstagemask = semwaitstagemask;
	work->semsignal = semsignal;
	work->fencesignal = fencesignal;
	work->present = presentframe;
	work->fencedwork = fencedwork;

	Sys_LockConditional(vk.submitcondition);

#ifdef MULTITHREAD
	if (vk.neednewswapchain && vk.submitthread)
	{	//if we're trying to kill the submission thread, don't post work to it - instead wait for it to die cleanly then do it ourselves.
		Sys_ConditionSignal(vk.submitcondition);
		Sys_UnlockConditional(vk.submitcondition);
		VK_JoinSubmitThread();
		Sys_LockConditional(vk.submitcondition);	//annoying, but required for it to be reliable with respect to other things.
	}
#endif

	work->latid = vk.frame ? vk.frame->latid : 0;	//FTESurf Patch 2656: under the lock, so they never run backwards in the queue

	//add it on the end in a lazy way.
	for (link = &vk.work; *link; link = &(*link)->next)
		;
	*link = work;

#ifdef MULTITHREAD
	if (vk.submitthread)
		Sys_ConditionSignal(vk.submitcondition);
	else
#endif
		VK_Submit_DoWork();
	Sys_UnlockConditional(vk.submitcondition);
}

void VK_Submit_Sync(void)
{
	Sys_LockConditional(vk.submitcondition);
	//FIXME: 
	VK_WaitIdle(); //just in case
	Sys_UnlockConditional(vk.submitcondition);
}

void VK_CheckTextureFormats(void)
{
	struct {
		unsigned int pti;
		VkFormat vulkan;
		unsigned int needextra;
	} texfmt[] =
	{
		{PTI_RGBA8,				VK_FORMAT_R8G8B8A8_UNORM,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_RGBX8,				VK_FORMAT_R8G8B8A8_UNORM,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BGRA8,				VK_FORMAT_B8G8R8A8_UNORM,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BGRX8,				VK_FORMAT_B8G8R8A8_UNORM,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},

		{PTI_RGB8,				VK_FORMAT_R8G8B8_UNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BGR8,				VK_FORMAT_B8G8R8_UNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},

		{PTI_RGBA8_SRGB,		VK_FORMAT_R8G8B8A8_SRGB,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_RGBX8_SRGB,		VK_FORMAT_R8G8B8A8_SRGB,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_BGRA8_SRGB,		VK_FORMAT_B8G8R8A8_SRGB,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_BGRX8_SRGB,		VK_FORMAT_B8G8R8A8_SRGB,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},

		{PTI_E5BGR9,			VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_B10G11R11F,		VK_FORMAT_B10G11R11_UFLOAT_PACK32,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_A2BGR10,			VK_FORMAT_A2B10G10R10_UNORM_PACK32,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_RGB565,			VK_FORMAT_R5G6B5_UNORM_PACK16,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_RGBA4444,			VK_FORMAT_R4G4B4A4_UNORM_PACK16,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
#ifdef VK_EXT_4444_formats
		{PTI_ARGB4444,			VK_FORMAT_A4R4G4B4_UNORM_PACK16_EXT,VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
#endif
		{PTI_RGBA5551,			VK_FORMAT_R5G5B5A1_UNORM_PACK16,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ARGB1555,			VK_FORMAT_A1R5G5B5_UNORM_PACK16,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_RGBA16F,			VK_FORMAT_R16G16B16A16_SFLOAT,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT},
		{PTI_RGBA32F,			VK_FORMAT_R32G32B32A32_SFLOAT,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT},
		{PTI_RGB32F,			VK_FORMAT_R32G32B32_SFLOAT,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_L8,				VK_FORMAT_R8_UNORM,					VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_L8A8,				VK_FORMAT_R8G8_UNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_L8_SRGB,			VK_FORMAT_R8_SRGB,					VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_R8,				VK_FORMAT_R8_UNORM,					VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_RG8,				VK_FORMAT_R8G8_UNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_R8_SNORM,			VK_FORMAT_R8_SNORM,					VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_RG8_SNORM,			VK_FORMAT_R8G8_SNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_R16,				VK_FORMAT_R16_UNORM,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_RGBA16,			VK_FORMAT_R16G16B16A16_UNORM,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_R16F,				VK_FORMAT_R16_SFLOAT,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
		{PTI_R32F,				VK_FORMAT_R32_SFLOAT,				VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},

		{PTI_DEPTH16,			VK_FORMAT_D16_UNORM,				VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT},
		{PTI_DEPTH24,			VK_FORMAT_X8_D24_UNORM_PACK32,		VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT},
		{PTI_DEPTH32,			VK_FORMAT_D32_SFLOAT,				VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT},
		{PTI_DEPTH24_8,			VK_FORMAT_D24_UNORM_S8_UINT,		VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT},

		{PTI_BC1_RGB,			VK_FORMAT_BC1_RGB_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC1_RGBA,			VK_FORMAT_BC1_RGBA_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC2_RGBA,			VK_FORMAT_BC2_UNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC3_RGBA,			VK_FORMAT_BC3_UNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC1_RGB_SRGB,		VK_FORMAT_BC1_RGB_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC1_RGBA_SRGB,		VK_FORMAT_BC1_RGBA_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC2_RGBA_SRGB,		VK_FORMAT_BC2_SRGB_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC3_RGBA_SRGB,		VK_FORMAT_BC3_SRGB_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC4_R,				VK_FORMAT_BC4_UNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC4_R_SNORM,		VK_FORMAT_BC4_SNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC5_RG,			VK_FORMAT_BC5_UNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC5_RG_SNORM,		VK_FORMAT_BC5_SNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC6_RGB_UFLOAT,	VK_FORMAT_BC6H_UFLOAT_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC6_RGB_SFLOAT,	VK_FORMAT_BC6H_SFLOAT_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC7_RGBA,			VK_FORMAT_BC7_UNORM_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_BC7_RGBA_SRGB,		VK_FORMAT_BC7_SRGB_BLOCK,			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC1_RGB8,			VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},	//vulkan doesn't support etc1 (but that's okay, because etc2 is a superset).
		{PTI_ETC2_RGB8,			VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC2_RGB8A1,		VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK,VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC2_RGB8A8,		VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC2_RGB8_SRGB,	VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC2_RGB8A1_SRGB,	VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ETC2_RGB8A8_SRGB,	VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_EAC_R11,			VK_FORMAT_EAC_R11_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_EAC_R11_SNORM,		VK_FORMAT_EAC_R11_SNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_EAC_RG11,			VK_FORMAT_EAC_R11G11_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_EAC_RG11_SNORM,	VK_FORMAT_EAC_R11G11_SNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_4X4_LDR,		VK_FORMAT_ASTC_4x4_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X4_LDR,		VK_FORMAT_ASTC_5x4_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X5_LDR,		VK_FORMAT_ASTC_5x5_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X5_LDR,		VK_FORMAT_ASTC_6x5_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X6_LDR,		VK_FORMAT_ASTC_6x6_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X5_LDR,		VK_FORMAT_ASTC_8x5_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X6_LDR,		VK_FORMAT_ASTC_8x6_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X8_LDR,		VK_FORMAT_ASTC_8x8_UNORM_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X5_LDR,		VK_FORMAT_ASTC_10x5_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X6_LDR,		VK_FORMAT_ASTC_10x6_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X8_LDR,		VK_FORMAT_ASTC_10x8_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X10_LDR,	VK_FORMAT_ASTC_10x10_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X10_LDR,	VK_FORMAT_ASTC_12x10_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X12_LDR,	VK_FORMAT_ASTC_12x12_UNORM_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_4X4_SRGB,		VK_FORMAT_ASTC_4x4_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X4_SRGB,		VK_FORMAT_ASTC_5x4_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X5_SRGB,		VK_FORMAT_ASTC_5x5_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X5_SRGB,		VK_FORMAT_ASTC_6x5_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X6_SRGB,		VK_FORMAT_ASTC_6x6_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X5_SRGB,		VK_FORMAT_ASTC_8x5_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X6_SRGB,		VK_FORMAT_ASTC_8x6_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X8_SRGB,		VK_FORMAT_ASTC_8x8_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X5_SRGB,	VK_FORMAT_ASTC_10x5_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X6_SRGB,	VK_FORMAT_ASTC_10x6_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X8_SRGB,	VK_FORMAT_ASTC_10x8_SRGB_BLOCK,		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X10_SRGB,	VK_FORMAT_ASTC_10x10_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X10_SRGB,	VK_FORMAT_ASTC_12x10_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X12_SRGB,	VK_FORMAT_ASTC_12x12_SRGB_BLOCK,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},

#ifdef VK_EXT_texture_compression_astc_hdr
		{PTI_ASTC_4X4_HDR,		VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X4_HDR,		VK_FORMAT_ASTC_5x4_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_5X5_HDR,		VK_FORMAT_ASTC_5x5_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X5_HDR,		VK_FORMAT_ASTC_6x5_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_6X6_HDR,		VK_FORMAT_ASTC_6x6_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X5_HDR,		VK_FORMAT_ASTC_8x5_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X6_HDR,		VK_FORMAT_ASTC_8x6_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_8X8_HDR,		VK_FORMAT_ASTC_8x8_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X5_HDR,		VK_FORMAT_ASTC_10x5_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X6_HDR,		VK_FORMAT_ASTC_10x6_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X8_HDR,		VK_FORMAT_ASTC_10x8_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_10X10_HDR,	VK_FORMAT_ASTC_10x10_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X10_HDR,	VK_FORMAT_ASTC_12x10_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
		{PTI_ASTC_12X12_HDR,	VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK_EXT,	VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
#endif
	};
	unsigned int i;
	VkPhysicalDeviceProperties props;

	vkGetPhysicalDeviceProperties(vk.gpu, &props);
	vk.limits = props.limits;

	sh_config.texture2d_maxsize = props.limits.maxImageDimension2D;
	sh_config.texturecube_maxsize = props.limits.maxImageDimensionCube;
	sh_config.texture2darray_maxlayers = props.limits.maxImageArrayLayers;

	for (i = 0; i < countof(texfmt); i++)
	{
		unsigned int need = /*VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |*/ texfmt[i].needextra;
		VkFormatProperties fmt;
		vkGetPhysicalDeviceFormatProperties(vk.gpu, texfmt[i].vulkan, &fmt);

		if ((fmt.optimalTilingFeatures & need) == need)
			sh_config.texfmt[texfmt[i].pti] = true;
	}

	if (sh_config.texfmt[PTI_BC1_RGBA] && sh_config.texfmt[PTI_BC2_RGBA] && sh_config.texfmt[PTI_BC3_RGBA] && sh_config.texfmt[PTI_BC5_RG] && sh_config.texfmt[PTI_BC7_RGBA])
		sh_config.hw_bc = 3;
	if (sh_config.texfmt[PTI_ETC2_RGB8] && sh_config.texfmt[PTI_ETC2_RGB8A1] && sh_config.texfmt[PTI_ETC2_RGB8A8] && sh_config.texfmt[PTI_EAC_RG11])
		sh_config.hw_etc = 2;
	if (sh_config.texfmt[PTI_ASTC_4X4_LDR])
		sh_config.hw_astc = 1;	//the core vulkan formats refer to the ldr profile. hdr is a separate extension, which is still not properly specified..
	if (sh_config.texfmt[PTI_ASTC_4X4_HDR])
		sh_config.hw_astc = 2;	//the core vulkan formats refer to the ldr profile. hdr is a separate extension, which is still not properly specified..
}

//creates a vulkan instance with the additional extensions, and hands a copy of the instance to the caller.
qboolean VK_CreateInstance(vrsetup_t *info, char *vrexts, void *result)
{
	VkInstanceCreateInfo inst_info = *(VkInstanceCreateInfo*)info->userctx;
	VkResult err;
	const char *ext[64];
	unsigned int numext = inst_info.enabledExtensionCount;
	memcpy(ext, inst_info.ppEnabledExtensionNames, numext*sizeof(*ext));
	while (vrexts && numext < countof(ext))
	{
		ext[numext++] = vrexts;
		vrexts = strchr(vrexts, ' ');
		if (!vrexts)
			break;
		*vrexts++ = 0;
	}

#ifdef VK_SMOOTHMOTION
	VK_SmoothMotion_Request();
#endif
	err = vkCreateInstance(&inst_info, vkallocationcb, &vk.instance);
	if (err == VK_ERROR_LAYER_NOT_PRESENT && inst_info.enabledLayerCount>0 && !strcmp(inst_info.ppEnabledLayerNames[inst_info.enabledLayerCount-1], "VK_LAYER_KHRONOS_validation"))
	{	//if we can't do debugging then just try to create a context without it.
		Con_Printf(CON_WARNING"VK_ERROR_LAYER_NOT_PRESENT... trying again without debug layers\n");
		inst_info.enabledLayerCount--;
		err = vkCreateInstance(&inst_info, vkallocationcb, &vk.instance);
	}
	switch(err)
	{
	case VK_ERROR_INCOMPATIBLE_DRIVER:
		Con_Printf(CON_ERROR"VK_ERROR_INCOMPATIBLE_DRIVER: please install an appropriate vulkan driver\n");
		return false;
	case VK_ERROR_EXTENSION_NOT_PRESENT:
		Con_Printf(CON_ERROR"VK_ERROR_EXTENSION_NOT_PRESENT: something on a system level is probably misconfigured\n");
		return false;
	case VK_ERROR_LAYER_NOT_PRESENT:
		Con_Printf(CON_ERROR"VK_ERROR_LAYER_NOT_PRESENT: requested layer is not known/usable\n");
		return false;
	default:
		Con_Printf(CON_ERROR"Unknown vulkan instance creation error: %x\n", err);
		return false;
	case VK_SUCCESS:
		break;
	}

	if (result)
	{
		*(VkInstance*)result = vk.instance;
		((VkInstanceCreateInfo*)info->userctx)->enabledLayerCount = inst_info.enabledLayerCount;
	}
	return true;
}

qboolean VK_EnumerateDevices (void *usercontext, void(*callback)(void *context, const char *devicename, const char *outputname, const char *desc), const char *descprefix, PFN_vkGetInstanceProcAddr vk_GetInstanceProcAddr)
{
	VkInstance vk_instance;

	VkApplicationInfo app;
	VkInstanceCreateInfo inst_info;

	#if 0	//for quicky debugging...
		#define VKFunc(n) int vk##n;
			VKFuncs
		#undef VKFunc
	#endif

	#define VKFunc(n) PFN_vk##n vk_##n;
		VKFunc(CreateInstance)

		VKFunc(DestroyInstance)
		VKFunc(EnumeratePhysicalDevices)
		VKFunc(GetPhysicalDeviceProperties)
	#undef VKFunc

	//get second set of pointers... (instance-level)
#ifdef VK_NO_PROTOTYPES
	if (!vk_GetInstanceProcAddr)
		return false;
	#define VKFunc(n) vk_##n = (PFN_vk##n)vk_GetInstanceProcAddr(VK_NULL_HANDLE, "vk"#n);
		//VKFunc(EnumerateInstanceLayerProperties)
		//VKFunc(EnumerateInstanceExtensionProperties)
		VKFunc(CreateInstance)
	#undef VKFunc
#endif

	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pNext = NULL;
	app.pApplicationName = FULLENGINENAME;
	app.applicationVersion = revision_number(false);
	app.pEngineName = "FTE Quake";
	app.engineVersion = VK_MAKE_VERSION(FTE_VER_MAJOR, FTE_VER_MINOR, 0);
	app.apiVersion = VK_API_VERSION_1_0;	//make sure it works...

	memset(&inst_info, 0, sizeof(inst_info));
	inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	inst_info.pApplicationInfo = &app;
	inst_info.enabledLayerCount = vklayercount;
	inst_info.ppEnabledLayerNames = vklayerlist;
	inst_info.enabledExtensionCount = 0;
	inst_info.ppEnabledExtensionNames = NULL;

	if (vk_CreateInstance(&inst_info, vkallocationcb, &vk_instance) != VK_SUCCESS)
		return false;

	//third set of functions...
#ifdef VK_NO_PROTOTYPES
	//vk_GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)vk_GetInstanceProcAddr(vk_instance, "vkGetInstanceProcAddr");
	#define VKFunc(n) vk_##n = (PFN_vk##n)vk_GetInstanceProcAddr(vk_instance, "vk"#n);
		VKFunc(DestroyInstance)
		VKFunc(EnumeratePhysicalDevices)
		VKFunc(GetPhysicalDeviceProperties)
	#undef VKFunc
#endif

	//enumerate the gpus
	{
		uint32_t gpucount = 0, i;
		VkPhysicalDevice *devs;
		char gpuname[64];

		vk_EnumeratePhysicalDevices(vk_instance, &gpucount, NULL);
		if (!gpucount)
			return false;
		devs = malloc(sizeof(VkPhysicalDevice)*gpucount);
		vk_EnumeratePhysicalDevices(vk_instance, &gpucount, devs);
		for (i = 0; i < gpucount; i++)
		{
			VkPhysicalDeviceProperties props;
			vk_GetPhysicalDeviceProperties(devs[i], &props);

			Q_snprintfz(gpuname, sizeof(gpuname), "GPU%u", i);
			//FIXME: make sure its not a number or GPU#...
			callback(usercontext, gpuname, "", va("%s%s", descprefix, props.deviceName));
		}
		free(devs);
	}

	vk_DestroyInstance(vk_instance, vkallocationcb);
	return true;
}

/*FTESurf Patch 2930: the built shaders were only kept by a clean exit, and written over the old file. After a crash or a power
  cut everything built since the start was lost, or the file was cut short: the next start stuttered through it all again.
  They are saved behind the loading card too, when the last maps built any, on a thread of their own, and the finished file
  takes the old one's place.*/
#define VK_PCACHE_FILE "vulkan.pcache"
static struct
{
	void *thread, *lock;	//lock: vkMergePipelineCaches must not meet the thread's read
	volatile qboolean busy;
	size_t saved;			//as the file has it
} vk_pcache;
/*In front of the file. NVIDIA's driver crashes on a file that was cut short, so the game died at every start until the file
  was deleted: the driver only gets one that is whole. An older game sees another card's file and leaves it.*/
struct vk_pcache_mark
{
	unsigned int length, version, vendor, device;	//as VkPipelineCacheHeaderVersionOne, of no card
	unsigned int magic, size;
	unsigned int hash[2];
};
#define VK_PCACHE_MAGIC 0x31534f57	//"WOS1"
static struct vk_pcache_mark VK_PipelineCacheMark(const qbyte *data, size_t size)
{
	struct vk_pcache_mark mark = {sizeof(mark), VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0, 0, VK_PCACHE_MAGIC, (unsigned int)size};
	unsigned long long h = 0xcbf29ce484222325ull, w;
	size_t i;
	for (i = 0; i < size; i += sizeof(w))
	{
		w = 0;
		memcpy(&w, data + i, min(sizeof(w), size - i));
		h = (h ^ w) * 0x100000001b3ull;
		h ^= h >> 32;
	}
	mark.hash[0] = (unsigned int)h;
	mark.hash[1] = (unsigned int)(h >> 32);
	return mark;
}
void VK_PipelineCacheLock(qboolean lock)
{
	if (!vk_pcache.lock)
		return;
	if (lock)
		Sys_LockMutex(vk_pcache.lock);
	else
		Sys_UnlockMutex(vk_pcache.lock);
}
/*FTESurf Patch 2933: Mesa's Vulkan for Intel's Ivy Bridge, Haswell and Bay Trail (2012 to 2014) says itself that it is
  incomplete, by a conformance version of 0 (hasvk's is_alpha). Vulkan is the default on Linux, so those computers got it.
  OpenGL draws there.*/
static qboolean VK_IncompleteDriver(VkPhysicalDevice gpu, const VkPhysicalDeviceProperties *legacy, uint32_t instanceversion)
{
#ifdef VK_API_VERSION_1_2
	VkPhysicalDeviceVulkan12Properties props12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
	VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props12};
	PFN_vkGetPhysicalDeviceProperties2 query;
	if (legacy->vendorID != 0x8086 || min(legacy->apiVersion, instanceversion) < VK_API_VERSION_1_2 ||
		!(query = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceProperties2")))
		return false;
	query(gpu, &props);
	return !props12.conformanceVersion.major && !props12.conformanceVersion.minor;
#else
	return false;
#endif
}
//initialise the vulkan instance, context, device, etc.
qboolean VK_Init(rendererstate_t *info, const char *const*sysextnames, unsigned int numsysext, qboolean (*createSurface)(void), void (*dopresent)(struct vkframe *theframe))
{
	VkQueueFamilyProperties *queueprops;
	uint32_t numqueueprops = 0;
	VkResult err;
	VkApplicationInfo app;
	VkInstanceCreateInfo inst_info;
	int gpuidx = 0;
	const char *extensions[8 + FTE_NGX_EXT_LIMIT];
	uint32_t extensions_count = 0;

	qboolean	ignorequeuebugs = false;
	qboolean okay;
	vrsetup_t vrsetup = {sizeof(vrsetup)};

	//device extensions that want to enable
	//initialised in reverse order, so superseeded should name later extensions.
	struct
	{
		qboolean *flag;
		const char *name;
		cvar_t *var;
		qboolean def;				//default value when the cvar is empty.
		qboolean *superseeded;		//if this is set then the extension will not be enabled after all
		const char *warningtext;	//printed if the extension is requested but not supported by the device
		qboolean supported;
	} knowndevexts[] =
	{
		{&vk.khr_swapchain,					VK_KHR_SWAPCHAIN_EXTENSION_NAME,				NULL,							true, NULL, " Nothing will be drawn!"},
		{&vk.khr_get_memory_requirements2,	VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,&vk_khr_get_memory_requirements2,true, NULL, NULL},
		{&vk.khr_dedicated_allocation,		VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,		&vk_khr_dedicated_allocation,	true, NULL, NULL},
#ifdef VK_EXT_memory_budget
		{&vk.ext_memory_budget,				VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,			&vk_ext_memory_budget,			true, NULL, NULL},	//FTESurf Patch 2927
#endif
		{&vk.khr_push_descriptor,			VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,			&vk_khr_push_descriptor,		true, NULL, NULL},
		{&vk.amd_rasterization_order,		VK_AMD_RASTERIZATION_ORDER_EXTENSION_NAME,		&vk_amd_rasterization_order,	false, NULL, NULL},
		{&vk.amd_buffer_marker,				VK_AMD_BUFFER_MARKER_EXTENSION_NAME,			&vk_amd_buffer_marker,			true, NULL, NULL},	//FTESurf Patch 3017
#ifdef VK_EXT_device_fault
		{&vk.ext_device_fault,				VK_EXT_DEVICE_FAULT_EXTENSION_NAME,				&vk_ext_device_fault,			true, NULL, NULL},
#endif
		{&vk.ext_hdr_metadata,				VK_EXT_HDR_METADATA_EXTENSION_NAME,				NULL,							true, NULL, NULL},	//FTESurf Patch 3012
		{&vk.amd_anti_lag,					VK_AMD_ANTI_LAG_EXTENSION_NAME,					&vk_amd_anti_lag,				true, NULL, NULL},	//FTESurf Patch 3016
#ifdef VKLAT_REFLEX
		{&vk.khr_present_id,				VK_KHR_PRESENT_ID_EXTENSION_NAME,				&vk_nv_low_latency2,			true, NULL, NULL},	//FTESurf Patch 2656
		{&vk.nv_low_latency2,				VK_NV_LOW_LATENCY_2_EXTENSION_NAME,				&vk_nv_low_latency2,			true, NULL, NULL},
#endif
#ifdef VK_EXT_calibrated_timestamps
		{&vk.ext_calibrated_timestamps,		VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,	&vk_ext_calibrated_timestamps,	true, NULL, NULL},	//FTESurf Patch 2204
#endif
#ifdef VK_KHR_fragment_shading_rate
		{&vk.khr_fragment_shading_rate,		VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME,	&vK_khr_fragment_shading_rate,	true, NULL, NULL},
#endif
#ifdef VK_EXT_astc_decode_mode
		{&vk.ext_astc_decode_mode,			VK_EXT_ASTC_DECODE_MODE_EXTENSION_NAME,			&vk_ext_astc_decode_mode,		true,  NULL, NULL},
#endif
#ifdef VK_KHR_acceleration_structure
		{&vk.khr_deferred_host_operations,  VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,	&vk_khr_ray_query,				true,  NULL, NULL},	//dependancy of khr_acceleration_structure
		{&vk.khr_acceleration_structure,	VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,	&vk_khr_ray_query,				true,  NULL, NULL},
#endif
#ifdef VK_KHR_ray_query
		{&vk.khr_ray_query,					VK_KHR_RAY_QUERY_EXTENSION_NAME,				&vk_khr_ray_query,				true,  NULL, NULL},
#endif
	};
	size_t e;

	for (e = 0; e < countof(knowndevexts); e++)
		*knowndevexts[e].flag = false;
	vk.neednewswapchain = true;
	vk.triplebuffer = info->triplebuffer;
	vk.vsync = info->wait;
	vk.dopresent = dopresent?dopresent:VK_DoPresent;
	memset(&sh_config, 0, sizeof(sh_config));


	//get second set of pointers... (instance-level)
#ifdef VK_NO_PROTOTYPES
	if (!vkGetInstanceProcAddr)
	{
		Con_Printf(CON_ERROR"vkGetInstanceProcAddr is null\n");
		return false;
	}
#define VKFunc(n) vk##n = (PFN_vk##n)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vk"#n);
	VKInstFuncs
#undef VKFunc
#endif

	VK_DLSS_Load();
	//try and enable some instance extensions...
	{
		qboolean surfext = false;
		uint32_t count, i, j;
		VkExtensionProperties *ext;
#ifdef VK_EXT_debug_utils
		qboolean havedebugutils = false;
#endif
#ifdef VK_EXT_debug_report
		qboolean havedebugreport = false;
#endif
		if (VK_SUCCESS!=vkEnumerateInstanceExtensionProperties(NULL, &count, NULL))
			count = 0;
		ext = malloc(sizeof(*ext)*count);
		if (!ext || VK_SUCCESS!=vkEnumerateInstanceExtensionProperties(NULL, &count, ext))
			count = 0;
		for (i = 0; i < count && extensions_count < countof(extensions); i++)
		{
			Con_DLPrintf(2, " vki: %s\n", ext[i].extensionName);
#ifdef VK_EXT_debug_utils
			if (!strcmp(ext[i].extensionName, VK_EXT_DEBUG_REPORT_EXTENSION_NAME))
				havedebugutils = true;
#endif
#ifdef VK_EXT_debug_report
			if (!strcmp(ext[i].extensionName, VK_EXT_DEBUG_REPORT_EXTENSION_NAME))
				havedebugreport = true;
#endif
			if (!strcmp(ext[i].extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
				extensions[extensions_count++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
			else if (sysextnames && !strcmp(ext[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))
				extensions[extensions_count++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;	//FTESurf Patch 3012: without it the surface lists no HDR format
			else if (sysextnames && !strcmp(ext[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME))
			{
				extensions[extensions_count++] = VK_KHR_SURFACE_EXTENSION_NAME;
				surfext = true;
			}
			else if (sysextnames)
			{
				for (j = 0; j < numsysext; j++)
				{
					if (!sysextnames[j])
					{
						if (numsysext == UINT_MAX)
							break;
						continue;
					}
					if (!strcmp(ext[i].extensionName, sysextnames[j]))
					{
						extensions[extensions_count++] = sysextnames[j];
						vk.khr_swapchain = true;
					}
				}
			}
		}
		VK_DLSS_Extensions(false, ext, count, extensions, &extensions_count, countof(extensions) - 1);
		free(ext);

		if (!vk_debug.ival)
			;
#ifdef VK_EXT_debug_utils
		else if (havedebugutils)
			extensions[extensions_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
#endif
#ifdef VK_EXT_debug_report
		else if (havedebugreport)
			extensions[extensions_count++] = VK_EXT_DEBUG_REPORT_EXTENSION_NAME;
#endif

		if (sysextnames && (!vk.khr_swapchain || !surfext))
		{
			Con_TPrintf(CON_ERROR"Vulkan instance lacks driver support for %s\n", sysextnames[0]);
			return false;
		}
	}

#define ENGINEVERSION 1
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pNext = NULL;
	app.pApplicationName = FULLENGINENAME;
	app.applicationVersion = revision_number(false);
	app.pEngineName = "FTE Quake";
	app.engineVersion = VK_MAKE_VERSION(FTE_VER_MAJOR, FTE_VER_MINOR, 0);
	app.apiVersion = VK_API_VERSION_1_0;
	if (vkEnumerateInstanceVersion)
	{
		vkEnumerateInstanceVersion(&app.apiVersion);
#ifdef VK_API_VERSION_1_2
		if (app.apiVersion > VK_API_VERSION_1_2)
			app.apiVersion = VK_API_VERSION_1_2;
#else
		if (app.apiVersion > VK_API_VERSION_1_0)
			app.apiVersion = VK_API_VERSION_1_0;
#endif
	}

	memset(&inst_info, 0, sizeof(inst_info));
	inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	inst_info.pApplicationInfo = &app;
	inst_info.enabledLayerCount = vklayercount;
	inst_info.ppEnabledLayerNames = vklayerlist;
	inst_info.enabledExtensionCount = extensions_count;
	inst_info.ppEnabledExtensionNames = extensions;

	vrsetup.vrplatform = VR_VULKAN;
	vrsetup.userctx = &inst_info;
	vrsetup.createinstance = VK_CreateInstance;
	if (info->vr)
	{
		okay = info->vr->Prepare(&vrsetup);
		if (!okay)
		{
			info->vr->Shutdown();
			info->vr = NULL;
		}
	}
	else
		okay = false;
	if (!okay)
		okay = vrsetup.createinstance(&vrsetup, NULL, NULL);
	if (!okay)
	{
		Con_TPrintf(CON_ERROR"Unable to create vulkan instance\n");
		if (info->vr)
			info->vr->Shutdown();
		return false;
	}
	vid.vr = info->vr;

#ifdef MULTITHREAD
	vk.allowsubmissionthread = !vid.vr;
#endif

	//third set of functions...
#ifdef VK_NO_PROTOTYPES
	//vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)vkGetInstanceProcAddr(vk.instance, "vkGetInstanceProcAddr");
#define VKFunc(n) vk##n = (PFN_vk##n)vkGetInstanceProcAddr(vk.instance, "vk"#n);
	VKInst2Funcs
#undef VKFunc
#endif

	//set up debug callbacks
	if (vk_debug.ival)
	{
#ifdef VK_EXT_debug_utils
		vkCreateDebugUtilsMessengerEXT = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk.instance, "vkCreateDebugUtilsMessengerEXT");
		vkDestroyDebugUtilsMessengerEXT = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk.instance, "vkDestroyDebugUtilsMessengerEXT");
		if (vkCreateDebugUtilsMessengerEXT)
		{
			VkDebugUtilsMessengerCreateInfoEXT dbgCreateInfo;
			memset(&dbgCreateInfo, 0, sizeof(dbgCreateInfo));
			dbgCreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
			dbgCreateInfo.pfnUserCallback = mydebugutilsmessagecallback;
			dbgCreateInfo.pUserData = NULL;
			dbgCreateInfo.messageSeverity =	VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT	|
											VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT	|
											VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT	|
											VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT;
			dbgCreateInfo.messageType =	    VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
											VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
											VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			vkCreateDebugUtilsMessengerEXT(vk.instance, &dbgCreateInfo, vkallocationcb, &vk_debugucallback);
		}
#endif
#ifdef VK_EXT_debug_report
		vkCreateDebugReportCallbackEXT = (PFN_vkCreateDebugReportCallbackEXT)vkGetInstanceProcAddr(vk.instance, "vkCreateDebugReportCallbackEXT");
		vkDestroyDebugReportCallbackEXT = (PFN_vkDestroyDebugReportCallbackEXT)vkGetInstanceProcAddr(vk.instance, "vkDestroyDebugReportCallbackEXT");
		if (vkCreateDebugReportCallbackEXT && vkDestroyDebugReportCallbackEXT)
		{
			VkDebugReportCallbackCreateInfoEXT dbgCreateInfo;
			memset(&dbgCreateInfo, 0, sizeof(dbgCreateInfo));
			dbgCreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CREATE_INFO_EXT;
			dbgCreateInfo.pfnCallback = mydebugreportcallback;
			dbgCreateInfo.pUserData = NULL;
			dbgCreateInfo.flags =	VK_DEBUG_REPORT_ERROR_BIT_EXT |
									VK_DEBUG_REPORT_WARNING_BIT_EXT	|
/*									VK_DEBUG_REPORT_INFORMATION_BIT_EXT	| */
									VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT |
									VK_DEBUG_REPORT_DEBUG_BIT_EXT;
			vkCreateDebugReportCallbackEXT(vk.instance, &dbgCreateInfo, vkallocationcb, &vk_debugcallback);
		}
#endif
	}

	//create the platform-specific surface
	createSurface();

	//figure out which gpu we're going to use
	{
		uint32_t gpucount = 0, i;
		uint32_t bestpri = ~0u, pri;
		VkPhysicalDevice *devs;
		char *s = info->subrenderer;
		int wantdev = -1;
		char gpulist[1024] = "";	//FTESurf Patch 2932
		if (*s)
		{
			if (!Q_strncasecmp(s, "GPU", 3))
				s += 3;
			wantdev = strtoul(s, &s, 0);
			if (*s)	//its a named device.
				wantdev = -1;
		}

		vkEnumeratePhysicalDevices(vk.instance, &gpucount, NULL);
		if (!gpucount)
		{
			Con_Printf(CON_ERROR"vulkan: no devices known!\n");
			return false;
		}
		devs = malloc(sizeof(VkPhysicalDevice)*gpucount);
		vkEnumeratePhysicalDevices(vk.instance, &gpucount, devs);
		for (i = 0; i < gpucount; i++)
		{
			VkPhysicalDeviceProperties props;
			uint32_t j, queue_count = 0;
			vkGetPhysicalDeviceProperties(devs[i], &props);
			vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &queue_count, NULL);

			if (vk.khr_swapchain)
			{
				for (j = 0; j < queue_count; j++)
				{
					VkBool32 supportsPresent = false;
					VkAssert(vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], j, vk.surface, &supportsPresent));
					if (supportsPresent)
						break;	//okay, this one should be usable
				}
				if (j == queue_count)
				{
					if ((wantdev >= 0 && i==wantdev) || (wantdev==-1 && *info->subrenderer && !Q_strcasecmp(props.deviceName, info->subrenderer)))
					{
						Con_Printf(CON_WARNING"vulkan: attempting to use device \"%s\" despite no device queues being able to present to window surface\n", props.deviceName);
						ignorequeuebugs = true;
					}
					else
					{
						//no queues can present to that surface, so I guess we can't use that device
						Con_DLPrintf((wantdev != i)?1:0, "vulkan: ignoring device \"%s\" as it can't present to window\n", props.deviceName);
						continue;
					}
				}
			}
			Con_DPrintf("Found Vulkan Device \"%s\"\n", props.deviceName);
			if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && wantdev != i && Q_strcasecmp(props.deviceName, info->subrenderer) && !COM_CheckParm("-vksoftware"))
			{	//FTESurf Patch 2850: a few frames a second. OpenGL has the card where Vulkan has no driver for it
				Con_Printf("vulkan: \"%s\" draws in software, not used (-vksoftware allows it)\n", props.deviceName);
				continue;
			}

			if (wantdev != i && Q_strcasecmp(props.deviceName, info->subrenderer) && VK_IncompleteDriver(devs[i], &props, app.apiVersion))
			{	//FTESurf Patch 2933
				Con_Printf(CON_WARNING "vulkan: the driver for \"%s\" is incomplete, not used (vid_renderer \"vulkan GPU%u\" uses it all the same)\n", props.deviceName, i);
				continue;
			}
			//FTESurf Patch 2932: two of the same are one choice
			if (!strstr(va("|%s|", gpulist), va("|%s|", props.deviceName)))
				Q_strncatz(gpulist, va("%s%s", *gpulist?"|":"", props.deviceName), sizeof(gpulist));

			if (!vk.gpu)
			{
				gpuidx = i;
				vk.gpu = devs[i];
			}
			switch(props.deviceType)
			{
			default:
			case VK_PHYSICAL_DEVICE_TYPE_OTHER:
				pri = 5;
				break;
			case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
				pri = 2;
				break;
			case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
				pri = 1;
				break;
			case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
				pri = 3;
				break;
			case VK_PHYSICAL_DEVICE_TYPE_CPU:
				pri = 4;
				break;
			}
			if (vrsetup.vk.physicaldevice != VK_NULL_HANDLE)
			{	//if we're using vr, use the gpu our vr context requires.
				if (devs[i] == vrsetup.vk.physicaldevice)
					pri = 0;
			}
			else if (wantdev >= 0)
			{
				if (wantdev == i)
					pri = 0;
			}
			else
			{
				if (!Q_strcasecmp(props.deviceName, *info->subrenderer?info->subrenderer:vk_gpu.string))	//FTESurf Patch 2932
					pri = 0;
			}

			if (pri < bestpri)
			{
				gpuidx = i;
				vk.gpu = devs[gpuidx];
				bestpri = pri;
			}
		}
		free(devs);
		Cvar_ForceSet(&vk_gpu_list, gpulist);

		if (!vk.gpu)
		{
			Con_Printf(CON_ERROR"vulkan: unable to pick a usable device\n");
			return false;
		}
	}

	{
		char *vendor, *type;
#ifdef VK_API_VERSION_1_2
		VkPhysicalDeviceVulkan12Properties props12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
		VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props12};
#else
		struct {VkPhysicalDeviceProperties properties;} props;
#endif
		vkGetPhysicalDeviceProperties(vk.gpu, &props.properties);	//legacy
		vk_nvidia_wayland = vk_short_acquire_wait = false;
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
		if (props.properties.vendorID == 0x10DE && !vid.vr)
			for (e = 0; e < extensions_count; ++e)
				if (!strcmp(extensions[e], VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME))
					vk_nvidia_wayland = true;
#endif

#ifdef VK_SMOOTHMOTION
		VK_SmoothMotion_Device(props.properties.vendorID, props.properties.deviceID);
#endif
		vk.apiversion = props.properties.apiVersion;
		if (vk.apiversion > app.apiVersion)
			vk.apiversion = app.apiVersion;	//cap it to the instance version...

#ifdef VK_API_VERSION_1_2
		if (vk.apiversion >= VK_API_VERSION_1_2)
		{
			PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceProperties2");
			if (vkGetPhysicalDeviceProperties2)
				vkGetPhysicalDeviceProperties2(vk.gpu, &props);
		}
	
		if (*props12.driverName)
			vendor = props12.driverName;
		else
#endif
		switch(props.properties.vendorID)
		{
		//explicit registered vendors
		case 0x10001: vendor = "Vivante";		break;
		case 0x10002: vendor = "VeriSilicon";	break;
		case 0x10003: vendor = "Kazan";		break;
		case 0x10004: vendor = "Codeplay";		break;
		case /*VK_VENDOR_ID_MESA*/0x10005: vendor = "MESA";	break;

		//pci vendor ids
		//there's a lot of pci vendors, some even still exist, but not all of them actually have 3d hardware.
		//many of these probably won't even be used... Oh well.
		//anyway, here's some of the ones that are listed
		case 0x1002: vendor = "AMD";		break;
		case 0x10DE: vendor = "NVIDIA";		break;
		case 0x8086: vendor = "Intel";		break; //cute
		case 0x13B5: vendor = "ARM";		break;
		case 0x5143: vendor = "Qualcomm";	break;
		case 0x1AEE: vendor = "Imagination";break;
		case 0x1957: vendor = "Freescale";	break;

		//I really have no idea who makes mobile gpus nowadays, but lets make some guesses.
		case 0x1AE0: vendor = "Google";		break;
		case 0x5333: vendor = "S3";			break;
		case 0xA200: vendor = "NEC";		break;
		case 0x0A5C: vendor = "Broadcom";	break;
		case 0x1131: vendor = "NXP";		break;
		case 0x1099: vendor = "Samsung";	break;
		case 0x10C3: vendor = "Samsung";	break;
		case 0x11E2: vendor = "Samsung";	break;
		case 0x1249: vendor = "Samsung";	break;
		
		default:	vendor = va("VEND_%x", props.properties.vendorID); break;
		}

		{	//FTESurf Patch 2204: r_pipelinehud's renderer line
			static char device[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE], driver[64 + VK_MAX_DRIVER_INFO_SIZE];
			Q_strncpyz(device, props.properties.deviceName, sizeof(device));
#ifdef VK_API_VERSION_1_2
			if (*props12.driverInfo)
				Q_snprintfz(driver, sizeof(driver), "%s %s", vendor, props12.driverInfo);
			else
#endif
				Q_snprintfz(driver, sizeof(driver), "%s 0x%x", vendor, props.properties.driverVersion);
			pipelineinfo.vkdevice = device;
			pipelineinfo.vkdriver = driver;
		}
		switch(props.properties.deviceType)
		{
		default:
		case VK_PHYSICAL_DEVICE_TYPE_OTHER:				type = "(other)"; break;
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:	type = "integrated"; break;
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:		type = "discrete"; break;
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:		type = "virtual"; break;
		case VK_PHYSICAL_DEVICE_TYPE_CPU:				type = "software"; break;
		}
		Cvar_ForceSet(&vid_gpu_kind, (*type == '(')?"":type);	//FTESurf Patch 2726
		Cvar_ForceSet(&vk_gpu_active, props.properties.deviceName);	//FTESurf Patch 2932

#ifdef VK_API_VERSION_1_2
		if (*props12.driverInfo)
		{
			Con_TPrintf("Vulkan Driver Name: %s\n"
						"Vulkan Device (GPU%i): %s\n"
						"Vulkan Driver Info: %s\n",
						vendor,
						gpuidx, props.properties.deviceName,
						props12.driverInfo );
		}
		else
#endif
		{
			Con_TPrintf("Vulkan %u.%u.%u: GPU%i %s %s %s (%u.%u.%u)\n", VK_VERSION_MAJOR(props.properties.apiVersion), VK_VERSION_MINOR(props.properties.apiVersion), VK_VERSION_PATCH(props.properties.apiVersion),
				gpuidx, type, vendor, props.properties.deviceName,
				VK_VERSION_MAJOR(props.properties.driverVersion), VK_VERSION_MINOR(props.properties.driverVersion), VK_VERSION_PATCH(props.properties.driverVersion)
				);
		}
	}

	//figure out which of the device's queue's we're going to use
	{
		uint32_t queue_count, i;
		vkGetPhysicalDeviceQueueFamilyProperties(vk.gpu, &queue_count, NULL);
		queueprops = malloc(sizeof(VkQueueFamilyProperties)*queue_count);	//Oh how I wish I was able to use C99.
		vkGetPhysicalDeviceQueueFamilyProperties(vk.gpu, &queue_count, queueprops);
		numqueueprops = queue_count;

		vk.queuefam[0] = ~0u;
		vk.queuefam[1] = ~0u;
		vk.queuenum[0] = 0;
		vk.queuenum[1] = 0;

		/*
		//try to find a 'dedicated' present queue
		for (i = 0; i < queue_count; i++)
		{
			VkBool32 supportsPresent = FALSE;
			VkAssert(vkGetPhysicalDeviceSurfaceSupportKHR(vk.gpu, i, vk.surface, &supportsPresent));

			if (supportsPresent && !(queueprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
			{
				vk.queuefam[1] = i;
				break;
			}
		}

		if (vk.queuefam[1] != ~0u)
		{	//try to find a good graphics queue
			for (i = 0; i < queue_count; i++)
			{
				if (queueprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
				{
					vk.queuefam[0] = i;
					break;
				}
			}
		}
		else*/
		{
			for (i = 0; i < queue_count; i++)
			{
				VkBool32 supportsPresent = false;
				if (!vk.khr_swapchain)
					supportsPresent = true;	//won't be used anyway.
				else
					VkAssert(vkGetPhysicalDeviceSurfaceSupportKHR(vk.gpu, i, vk.surface, &supportsPresent));

				if ((queueprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && supportsPresent)
				{
					vk.queuefam[0] = i;
					vk.queuefam[1] = i;
					break;
				}
				else if (vk.queuefam[0] == ~0u && (queueprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
					vk.queuefam[0] = i;
				else if (vk.queuefam[1] == ~0u && supportsPresent)
					vk.queuefam[1] = i;
			}
		}


		if (vk.queuefam[0] == ~0u || vk.queuefam[1] == ~0u)
		{
			if (ignorequeuebugs && queue_count>0)
			{
				vk.queuefam[0] = vk.queuefam[1] = 0;
			}
			else
			{
				free(queueprops);
				Con_Printf(CON_ERROR"vulkan: unable to find suitable queues\n");
				return false;
			}
		}
		vk.timestampbits = queueprops[vk.queuefam[0]].timestampValidBits;
		if (VK_DLSS_Any() && !(queueprops[vk.queuefam[0]].queueFlags & VK_QUEUE_COMPUTE_BIT))
			VK_DLSS_Fallback("graphics queue does not support compute");
	}

	{
		uint32_t extcount = 0, i;
		VkExtensionProperties *ext;
		vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &extcount, NULL);
		ext = malloc(sizeof(*ext)*extcount);
		vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &extcount, ext);
		for (i = 0; i < extcount; i++)
			Con_DLPrintf(2, " vkd: %s\n", ext[i].extensionName);
		while (extcount --> 0)
		{
			for (e = 0; e < countof(knowndevexts); e++)
			{
				if (!strcmp(ext[extcount].extensionName, knowndevexts[e].name))
				{
					if (knowndevexts[e].var)
						*knowndevexts[e].flag = !!knowndevexts[e].var->ival || (!*knowndevexts[e].var->string && knowndevexts[e].def);
					knowndevexts[e].supported = true;
				}
			}
		}
		free(ext);
	}

	//FTESurf Patch 3016, 3017: a driver may list an extension and still not have its feature: asking for that fails the device
	if (vk.amd_anti_lag || vk.ext_device_fault)
	{
		PFN_vkGetPhysicalDeviceFeatures2 getfeatures = vk.apiversion >= VK_API_VERSION_1_2 ? (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceFeatures2") : NULL;
		VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
		VkPhysicalDeviceAntiLagFeaturesAMD antilag = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD};
#ifdef VK_EXT_device_fault
		VkPhysicalDeviceFaultFeaturesEXT fault = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
		if (vk.ext_device_fault)
		{
			fault.pNext = f.pNext;
			f.pNext = &fault;
		}
#endif
		if (vk.amd_anti_lag)
		{
			antilag.pNext = f.pNext;
			f.pNext = &antilag;
		}
		if (getfeatures)
			getfeatures(vk.gpu, &f);
		vk.amd_anti_lag = vk.amd_anti_lag && antilag.antiLag;
#ifdef VK_EXT_device_fault
		vk.ext_device_fault = vk.ext_device_fault && fault.deviceFault;
#endif
	}

#ifdef VK_KHR_ray_query
	// An advertised extension doesn't guarantee the corresponding feature
	// bits. Never make device creation depend on an optional graphics effect.
	vk.materialqueries = false;
	if (vk.khr_ray_query && vk.khr_acceleration_structure && vk.khr_deferred_host_operations &&
		vk.apiversion >= VK_API_VERSION_1_2 && (queueprops[vk.queuefam[0]].queueFlags & VK_QUEUE_COMPUTE_BIT))
	{
		PFN_vkGetPhysicalDeviceFeatures2 getfeatures = (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceFeatures2");
		PFN_vkGetPhysicalDeviceProperties2 getprops = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceProperties2");
		VkPhysicalDeviceRayQueryFeaturesKHR rq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
		VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rq};
		VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &as};
		VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
		VkPhysicalDeviceAccelerationStructurePropertiesKHR limits = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
		VkPhysicalDeviceProperties2 prop = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits};
		if (getfeatures && getprops)
		{
			getfeatures(vk.gpu, &f);
			getprops(vk.gpu, &prop);
		}
		vk.khr_ray_query = rq.rayQuery && as.accelerationStructure && f12.bufferDeviceAddress;
		vk.rayscratchalign = limits.minAccelerationStructureScratchOffsetAlignment;
		vk.raymaxtriangles = min(limits.maxPrimitiveCount, 524288u);
		vk.materialqueries = vk.khr_ray_query && f12.shaderSampledImageArrayNonUniformIndexing &&
			vk.rayscratchalign && vk.raymaxtriangles && limits.maxGeometryCount && limits.maxInstanceCount &&
			limits.maxDescriptorSetAccelerationStructures && limits.maxPerStageDescriptorAccelerationStructures;
	}
	else
		vk.khr_ray_query = false;
#endif
#ifdef VK_KHR_acceleration_structure
	if ((vk.khr_acceleration_structure && !vk.khr_ray_query) || vk.apiversion < VK_API_VERSION_1_2)
		vk.khr_acceleration_structure = false;	//not useful.
#endif
#ifdef VKLAT_REFLEX
	if (!vk.khr_present_id || !vk.nv_low_latency2 || !vk.khr_swapchain || vk.apiversion < VK_API_VERSION_1_2)	//FTESurf Patch 2656
		vk.khr_present_id = vk.nv_low_latency2 = false;
#endif
#ifdef VK_KHR_fragment_shading_rate
	if (vk.apiversion < VK_API_VERSION_1_2)	//too lazy to check its requesite extensions. vk12 is enough.
		vk.khr_fragment_shading_rate = false;
#endif

	{
		const char *devextensions[1+countof(knowndevexts)+FTE_NGX_EXT_LIMIT+8];
		unsigned int numdevextensions = 0;
		float queue_priorities[2] = {0.8, 1.0};
		VkDeviceQueueCreateInfo queueinf[3] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO},{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO},{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}};
		VkDeviceCreateInfo devinf = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		VkPhysicalDeviceFeatures features;
		VkPhysicalDeviceFeatures avail;
		void *next = NULL;
#ifdef VK_KHR_fragment_shading_rate
		VkPhysicalDeviceFragmentShadingRateFeaturesKHR shadingrate = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
#endif
#ifdef VK_KHR_ray_query
		VkPhysicalDeviceRayQueryFeaturesKHR rayquery = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
#endif
#ifdef VK_KHR_acceleration_structure
		VkPhysicalDeviceAccelerationStructureFeaturesKHR accelstruct = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
#endif
#ifdef VK_API_VERSION_1_2
		VkPhysicalDeviceVulkan12Features vk12features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
#endif
#ifdef VK_EXT_device_fault
		VkPhysicalDeviceFaultFeaturesEXT faultfeature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
#endif
		VkPhysicalDeviceAntiLagFeaturesAMD antilagfeature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD};
#ifdef VKLAT_REFLEX
		VkPhysicalDevicePresentIdFeaturesKHR presentidfeature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
#endif
		memset(&features, 0, sizeof(features));

		vkGetPhysicalDeviceFeatures(vk.gpu, &avail);

		//try to enable whatever we can use, if we can.
		features.robustBufferAccess			= avail.robustBufferAccess;
		features.textureCompressionBC		= avail.textureCompressionBC;
		features.textureCompressionETC2		= avail.textureCompressionETC2;
		features.textureCompressionASTC_LDR	= avail.textureCompressionASTC_LDR;
		features.samplerAnisotropy			= avail.samplerAnisotropy;
		features.geometryShader				= avail.geometryShader;
		features.tessellationShader			= avail.tessellationShader;
		features.fillModeNonSolid			= avail.fillModeNonSolid;
		vk.fillmodenonsolid = !!avail.fillModeNonSolid;
		features.wideLines					= avail.wideLines;
		vk.widelines = !!avail.wideLines;
		features.depthClamp = avail.depthClamp;
		vk.depthclamp = !!features.depthClamp;

		//Add in the extensions we support
		for (e = 0; e < countof(knowndevexts); e++)
		{	//prints are to let the user know what's going on. only warn if its explicitly enabled
			if (knowndevexts[e].superseeded && *knowndevexts[e].superseeded)
			{
				Con_DPrintf("Superseeded %s.\n", knowndevexts[e].name);
				*knowndevexts[e].flag = false;
			}
			else if (*knowndevexts[e].flag)
			{
				Con_DPrintf("Using %s.\n", knowndevexts[e].name);
				devextensions[numdevextensions++] = knowndevexts[e].name;
			}
			else if (knowndevexts[e].var && knowndevexts[e].var->ival)
				Con_Printf(CON_WARNING"unable to enable %s extension.%s\n", knowndevexts[e].name, knowndevexts[e].warningtext?knowndevexts[e].warningtext:"");
			else if (knowndevexts[e].supported)
				Con_DPrintf("Ignoring %s.\n", knowndevexts[e].name);
			else
				Con_DPrintf("Unavailable %s.\n", knowndevexts[e].name);
		}

		if (VK_DLSS_Any())
		{
			VkPhysicalDeviceProperties props;
			vkGetPhysicalDeviceProperties(vk.gpu, &props);
			if (props.vendorID != 0x10de)
				VK_DLSS_Fallback("selected adapter is not NVIDIA");
			else
			{
				uint32_t count = 0;
				VkExtensionProperties *ext = NULL;
				if (vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &count, NULL) == VK_SUCCESS && count)
					ext = malloc(sizeof(*ext)*count);
				if (ext && vkEnumerateDeviceExtensionProperties(vk.gpu, NULL, &count, ext) == VK_SUCCESS)
					VK_DLSS_Extensions(true, ext, count, devextensions, &numdevextensions, countof(devextensions));
				else
					VK_DLSS_Fallback("cannot enumerate device extensions");
				free(ext);
				if (VK_DLSS_Any())
				{
					features.shaderStorageImageExtendedFormats = avail.shaderStorageImageExtendedFormats;
					features.shaderStorageImageReadWithoutFormat = avail.shaderStorageImageReadWithoutFormat;
					features.shaderStorageImageWriteWithoutFormat = avail.shaderStorageImageWriteWithoutFormat;
				}
			}
		}

		queueinf[0].pNext = NULL;
		queueinf[0].queueFamilyIndex = vk.queuefam[0];
		queueinf[0].queueCount = 1;
		queueinf[0].pQueuePriorities = &queue_priorities[0];
		queueinf[1].pNext = NULL;
		queueinf[1].queueFamilyIndex = vk.queuefam[1];
		queueinf[1].queueCount = 1;
		queueinf[1].pQueuePriorities = &queue_priorities[1];
#ifdef VKLW2
		VKLW2_ChooseQueues(queueprops, numqueueprops, avail.shaderStorageImageWriteWithoutFormat && avail.shaderStorageImageExtendedFormats);	//FTESurf Patch 2700
#endif

		if (vk.queuefam[0] == vk.queuefam[1])
		{
			devinf.queueCreateInfoCount = 1;

			if (queueprops[queueinf[0].queueFamilyIndex].queueCount >= 2 && vk_dualqueue.ival)
			{
				queueinf[0].queueCount = 2;
				vk.queuenum[1] = 1; 
				Con_DPrintf("Using duel queue\n");
			}
			else
			{
				queueinf[0].queueCount = 1;
				if (vk.khr_swapchain)
					vk.dopresent = VK_DoPresent;	//can't split submit+present onto different queues, so do these on a single thread.
				Con_DPrintf("Using single queue\n");
			}
		}
		else
		{
			devinf.queueCreateInfoCount = 2;
			Con_DPrintf("Using separate queue families\n");
		}
#ifdef VKLW2
		if (vklw2.family >= 0)
		{	//FTESurf Patch 2700: a compute queue for r_latewarp 2's presenter, and one it may present on
			features.shaderStorageImageWriteWithoutFormat = true;
			features.shaderStorageImageExtendedFormats = true;	//r32f
			if (vklw2.presentfamily == vk.queuefam[0])
				queueinf[0].queueCount = 2;
			queueinf[devinf.queueCreateInfoCount].queueFamilyIndex = vklw2.family;
			queueinf[devinf.queueCreateInfoCount].queueCount = 1;
			queueinf[devinf.queueCreateInfoCount].pQueuePriorities = &queue_priorities[1];
			devinf.queueCreateInfoCount++;
		}
#endif

		if (queueprops[vk.queuefam[0]].queueFlags & VK_QUEUE_COMPUTE_BIT)
			VK_FSR3_Features(&avail, &features, &vk12features, &next, devextensions, &numdevextensions, countof(devextensions));	//FTESurf Patch 2697
		free(queueprops);

		devinf.pQueueCreateInfos = queueinf;
		// Validation is enabled at instance creation; device layers are unused.
		devinf.enabledLayerCount = 0;
		devinf.ppEnabledLayerNames = NULL;
		devinf.enabledExtensionCount = numdevextensions;
		devinf.ppEnabledExtensionNames = devextensions;
		devinf.pEnabledFeatures = &features;

#ifdef VK_KHR_fragment_shading_rate
		if (vk.khr_fragment_shading_rate)
		{
			shadingrate.pNext = next;
			next = &shadingrate;	//now linked
			shadingrate.pipelineFragmentShadingRate = true;
			shadingrate.primitiveFragmentShadingRate = false;
			shadingrate.attachmentFragmentShadingRate = false;
		}
#endif
#ifdef VK_KHR_ray_query
		if (vk.khr_ray_query)
		{
			rayquery.pNext = next;
			next = &rayquery;	//now linked
			rayquery.rayQuery = true;
			vk12features.shaderSampledImageArrayNonUniformIndexing = vk.materialqueries;
		}
#endif
#ifdef VK_KHR_acceleration_structure
		if (vk.khr_acceleration_structure)
		{
			accelstruct.pNext = next;
			next = &accelstruct;	//now linked
			accelstruct.accelerationStructure = true;
			accelstruct.accelerationStructureCaptureReplay = false;
			accelstruct.accelerationStructureIndirectBuild = false;
			accelstruct.accelerationStructureHostCommands = false;
			accelstruct.descriptorBindingAccelerationStructureUpdateAfterBind = false;

			vk12features.bufferDeviceAddress = true;	//we also need this feature.
		}
#endif
#ifdef VK_EXT_device_fault
		if (vk.ext_device_fault)	//FTESurf Patch 3017
		{
			faultfeature.pNext = next;
			next = &faultfeature;
			faultfeature.deviceFault = true;
		}
#endif
		if (vk.amd_anti_lag)	//FTESurf Patch 3016
		{
			antilagfeature.pNext = next;
			next = &antilagfeature;
			antilagfeature.antiLag = true;
		}
#ifdef VKLAT_REFLEX
		if (vk.nv_low_latency2)
		{
			presentidfeature.pNext = next;
			next = &presentidfeature;
			presentidfeature.presentId = true;
		}
#endif
#ifdef VK_API_VERSION_1_2
		if (vk.apiversion >= VK_API_VERSION_1_2)
		{
			vk12features.timelineSemaphore = true;	//FTESurf Patch 2656: every 1.2 device has it
			vk12features.pNext = next;
			next = &vk12features;
		}
#endif
		devinf.pNext = next;

#if 0
		if (vkEnumeratePhysicalDeviceGroupsKHR && vk_afr.ival)
		{	
			//'Every physical device must be in exactly one device group'. So we can just use the first group that lists it and automatically get AFR.
			uint32_t gpugroups = 0;
			VkDeviceGroupDeviceCreateInfoKHX dgdci = {VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO_KHR};

			VkPhysicalDeviceGroupPropertiesKHR *groups;
			vkEnumeratePhysicalDeviceGroupsKHR(vk.instance, &gpugroups, NULL);
			groups = malloc(sizeof(*groups)*gpugroups);
			vkEnumeratePhysicalDeviceGroupsKHR(vk.instance, &gpugroups, groups);
			for (i = 0; i < gpugroups; i++)
			{
				for (j = 0; j < groups[i].physicalDeviceCount; j++)
					if (groups[i].physicalDevices[j] == vk.gpu)
					{
						dgdci.physicalDeviceCount = groups[i].physicalDeviceCount;
						dgdci.pPhysicalDevices = groups[i].physicalDevices;
						break;
					}
			}
			
			if (dgdci.physicalDeviceCount > 1)
			{
				vk.subdevices = dgdci.physicalDeviceCount;
				dgdci.pNext = devinf.pNext;
				devinf.pNext = &dgdci;
			}
		
			err = vkCreateDevice(vk.gpu, &devinf, NULL, &vk.device);

			free(groups);
		}
		else
#endif
			err = vkCreateDevice(vk.gpu, &devinf, NULL, &vk.device);

		switch(err)
		{
		case VK_ERROR_INCOMPATIBLE_DRIVER:
			Con_TPrintf(CON_ERROR"VK_ERROR_INCOMPATIBLE_DRIVER: please install an appropriate vulkan driver\n");
			return false;
		case VK_ERROR_EXTENSION_NOT_PRESENT:
		case VK_ERROR_FEATURE_NOT_PRESENT:
		case VK_ERROR_INITIALIZATION_FAILED:
		case VK_ERROR_DEVICE_LOST:
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
			Con_Printf(CON_ERROR"%s: something on a system level is probably misconfigured\n", VK_VKErrorToString(err));
			return false;
		default:
			Con_Printf(CON_ERROR"Unknown vulkan device creation error: %x\n", err);
			return false;
		case VK_SUCCESS:
			break;
		}
	}

#ifdef VK_NO_PROTOTYPES
	vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(vk.instance, "vkGetDeviceProcAddr");
#define VKFunc(n) vk##n = (PFN_vk##n)vkGetDeviceProcAddr(vk.device, "vk"#n);
	VKDevFuncs
#ifdef VK_KHR_acceleration_structure
	if (vk.khr_acceleration_structure) { VKAccelStructFuncs }
#endif
#undef VKFunc
#endif
#ifdef VK_EXT_calibrated_timestamps
	vkph_calibrate = vk.ext_calibrated_timestamps ? (PFN_vkGetCalibratedTimestampsEXT)vkGetDeviceProcAddr(vk.device, "vkGetCalibratedTimestampsEXT") : NULL;	//FTESurf Patch 2204
#endif

	vkGetDeviceQueue(vk.device, vk.queuefam[0], vk.queuenum[0], &vk.queue_render);
	vkGetDeviceQueue(vk.device, vk.queuefam[1], vk.queuenum[1], &vk.queue_present);
	VK_DLSS_Init();
#ifdef VKLAT_REFLEX
	vklat.device = vk.nv_low_latency2;	//FTESurf Patch 2656
#endif
#ifdef VK_API_VERSION_1_2
	if (vk.apiversion >= VK_API_VERSION_1_2)
		VK_LowLatency_Init();
#endif
	latewarp_waitscene = VK_LateWarp_WaitScene;	//FTESurf Patch 2696
#ifdef VKLW2
	VKLW2_InitDevice();	//FTESurf Patch 2700
#endif

	vrsetup.vk.instance = vk.instance;
	vrsetup.vk.device = vk.device;
	vrsetup.vk.physicaldevice = vk.gpu;
	vrsetup.vk.queuefamily = vk.queuefam[1];
	vrsetup.vk.queueindex = vk.queuenum[1];
	if (vid.vr)
	{
		if (!vid.vr->Init(&vrsetup, info))
		{
			vid.vr->Shutdown();
			vid.vr = NULL;
		}
	}

	vkGetPhysicalDeviceMemoryProperties(vk.gpu, &vk.memory_properties);
	VK_CardMark_Init(vk.amd_buffer_marker, vk.ext_device_fault);	//FTESurf Patch 3017
	if (vk.ext_hdr_metadata)
		vkhdr.SetHdrMetadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(vk.device, "vkSetHdrMetadataEXT");
	VK_MemoryInit();	//FTESurf Patch 2927

	{
		VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cpci.queueFamilyIndex = vk.queuefam[0];
		cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT|VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		VkAssert(vkCreateCommandPool(vk.device, &cpci, vkallocationcb, &vk.cmdpool));
	}

	
	sh_config.progpath = "vulkan/%s.fvb";
	sh_config.blobpath = NULL;	//just use general pipeline cache instead.
	sh_config.shadernamefmt = NULL;//"_vulkan";

	sh_config.progs_supported = true;
	sh_config.progs_required = true;
	//FTESurf Patch 2487: makevulkanblob's MAX_GPU_BONES (a 12 KiB bone block); GL on desktop drivers reaches MAX_BONES too.
	sh_config.max_gpu_bones = min(MAX_BONES, 256);
	sh_config.minver = -1;
	sh_config.maxver = -1;

	sh_config.texture_allow_block_padding = true;
	sh_config.texture_non_power_of_two = true;	//is this always true?
	sh_config.texture_non_power_of_two_pic = true;	//probably true...
	sh_config.npot_rounddown = false;
	sh_config.tex_env_combine = false;		//fixme: figure out what this means...
	sh_config.nv_tex_env_combine4 = false;	//fixme: figure out what this means...
	sh_config.env_add = false;				//fixme: figure out what this means...

	sh_config.can_mipcap = true;
	sh_config.havecubemaps = true;

	VK_CheckTextureFormats();


	sh_config.pDeleteProg = NULL;
	sh_config.pLoadBlob = NULL;
	sh_config.pCreateProgram = NULL;
	sh_config.pValidateProgram = NULL;
	sh_config.pProgAutoFields = NULL;

	if (info->depthbits == 16 && sh_config.texfmt[PTI_DEPTH16])
		vk.depthformat = VK_FORMAT_D16_UNORM;
	else if (info->depthbits == 32 && sh_config.texfmt[PTI_DEPTH32])
		vk.depthformat = VK_FORMAT_D32_SFLOAT;
//	else if (info->depthbits == 32 && sh_config.texfmt[PTI_DEPTH32_8])
//		vk.depthformat = VK_FORMAT_D32_SFLOAT_S8_UINT;
	else if (info->depthbits == 24 && sh_config.texfmt[PTI_DEPTH24_8])
		vk.depthformat = VK_FORMAT_D24_UNORM_S8_UINT;
	else if (info->depthbits == 24 && sh_config.texfmt[PTI_DEPTH24])
		vk.depthformat = VK_FORMAT_X8_D24_UNORM_PACK32;

	else if (sh_config.texfmt[PTI_DEPTH24])
		vk.depthformat = VK_FORMAT_X8_D24_UNORM_PACK32;
	else if (sh_config.texfmt[PTI_DEPTH24_8])
		vk.depthformat = VK_FORMAT_D24_UNORM_S8_UINT;
	else if (sh_config.texfmt[PTI_DEPTH32])	//nvidia: "Don’t use 32-bit floating point depth formats, due to the performance cost, unless improved precision is actually required"
		vk.depthformat = VK_FORMAT_D32_SFLOAT;
	else	//16bit depth is guarenteed in vulkan
		vk.depthformat = VK_FORMAT_D16_UNORM;

#ifdef MULTITHREAD
	vk.submitcondition = Sys_CreateConditional();
#endif

	{
		VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		qofs_t size = 0;
		qbyte *file = FS_MallocFile(VK_PCACHE_FILE, FS_ROOT, &size);
		struct vk_pcache_mark mark;
		if (file && size > sizeof(mark))
		{
			size -= sizeof(mark);
			mark = VK_PipelineCacheMark(file + sizeof(mark), size);
			if (!memcmp(&mark, file, sizeof(mark)))
			{
				pci.pInitialData = file + sizeof(mark);
				pci.initialDataSize = size;
			}
		}
		if (!pci.pInitialData)
		{
			if (file)
				Con_DPrintf("Vulkan: %s is cut short, damaged or from an older version. The shaders are built again\n", VK_PCACHE_FILE);
			size = 0;
		}
		VkAssert(vkCreatePipelineCache(vk.device, &pci, vkallocationcb, &vk.pipelinecache));
		vk_pcache.saved = size;	//FTESurf Patch 2930
		if (developer.ival)
		{	//a file of another card or driver is refused without an error
			size_t kept = 0;
			vkGetPipelineCacheData(vk.device, vk.pipelinecache, &kept, NULL);
			Con_DPrintf("Vulkan: %s has %u KB, the driver took %u KB\n", VK_PCACHE_FILE, (unsigned int)(size>>10), (unsigned int)(kept>>10));
		}
		FS_FreeFile(file);
	}

	if (VK_CreateSwapChain())
	{
		vk.neednewswapchain = false;

#ifdef MULTITHREAD
		if (vk.allowsubmissionthread && (vk_submissionthread.ival || !*vk_submissionthread.string))
		{
			vk.submitthread = Sys_CreateThread("vksubmission", VK_Submit_Thread, NULL, THREADP_HIGHEST, 0);
		}
#endif
	}
	else if (vk.devicelost)
		return false; // try another mode/backend; only in-game loss needs a vid_restart
	if (info->srgb > 0 && (vid.flags & VID_SRGB_FB))
		vid.flags |= VID_SRGBAWARE;

	Q_snprintfz(info->subrenderer, sizeof(info->subrenderer), "GPU%i", gpuidx);

	if (!vk.khr_fragment_shading_rate)
		Cvar_LockUnsupportedRendererCvar(&r_halfrate, "0");
	if (!vk.khr_ray_query)
		Cvar_LockUnsupportedRendererCvar(&r_shadow_raytrace, "0");
	return true;
}
static void VK_PipelineCacheWrite(void)
{
	size_t size = 0;
	void *data = NULL;
	vfsfile_t *f;
	qboolean ok = false;
	VK_PipelineCacheLock(true);
	if (vkGetPipelineCacheData(vk.device, vk.pipelinecache, &size, NULL) == VK_SUCCESS && size && size <= 0x7fffffff && (data = calloc(1, size)))	//valgrind says nvidia isn't initialising this.
		ok = vkGetPipelineCacheData(vk.device, vk.pipelinecache, &size, data) == VK_SUCCESS;
	VK_PipelineCacheLock(false);
	if (ok && (f = FS_OpenVFS(VK_PCACHE_FILE".new", "wbp", FS_ROOT)))
	{
		const struct vk_pcache_mark mark = VK_PipelineCacheMark(data, size);
		ok = VFS_WRITE(f, &mark, sizeof(mark)) == (int)sizeof(mark) && VFS_WRITE(f, data, size) == (int)size;
		VFS_CLOSE(f);
		if (ok && !FS_Rename(VK_PCACHE_FILE".new", VK_PCACHE_FILE, FS_ROOT))
		{	//Windows does not rename over a file
			FS_Remove(VK_PCACHE_FILE, FS_ROOT);
			ok = FS_Rename(VK_PCACHE_FILE".new", VK_PCACHE_FILE, FS_ROOT);
		}
		if (ok)
			vk_pcache.saved = size;
		else
			FS_Remove(VK_PCACHE_FILE".new", FS_ROOT);	//a full disk: the old file stays
	}
	free(data);
}
#ifdef MULTITHREAD
static int VK_PipelineCacheThread(void *arg)
{
	VK_PipelineCacheWrite();
	vk_pcache.busy = false;
	return 0;
}
#endif
static void VK_PipelineCacheJoin(void)
{
#ifdef MULTITHREAD
	if (vk_pcache.thread)
		Sys_WaitOnThread(vk_pcache.thread);
	vk_pcache.thread = NULL;
#endif
}
//Main thread, behind the loading card.
void VK_PipelineCacheSave(void)
{
#ifdef MULTITHREAD
	size_t size = 0;
	if (!vk.pipelinecache || vk.devicelost || vk_pcache.busy ||
		vkGetPipelineCacheData(vk.device, vk.pipelinecache, &size, NULL) != VK_SUCCESS || size < vk_pcache.saved + 65536)
		return;
	VK_PipelineCacheJoin();
	if (!vk_pcache.lock && !(vk_pcache.lock = Sys_CreateMutex()))
		return;
	vk_pcache.busy = true;
	vk_pcache.thread = Sys_CreateThread("vkpcache", VK_PipelineCacheThread, NULL, THREADP_IDLE, 0);
	if (!vk_pcache.thread)
		vk_pcache.busy = false;
#endif
}
void VK_Shutdown(void)
{
	uint32_t i;

	while (vk_shotreqs)	//FTESurf Patch 2516: requested, but no frame was drawn to copy (recorded ones finish below)
	{
		vk_shotreqs--;
		vk_shotreq[vk_shotreqs].got(vk_shotreq[vk_shotreqs].ctx, NULL, 0, 0, 0, 0, true);
	}
	// Queue cube destruction before the swapchain drains frame-end jobs.
	VKBE_RT_Gen_Cube(&vk_rt_cubemap, 0);
	vk_shotdraining = true;
	VK_DestroySwapChain();
	vk_shotdraining = false;
	VK_FreeUploadFences();
	VK_FreeTextureStages();
	VK_FSR3_Shutdown();	//FTESurf Patch 2697
	VK_DLSS_Shutdown();
#ifdef VK_API_VERSION_1_2
	VK_LowLatency_Shutdown();	//FTESurf Patch 2656
#endif

	for (i = 0; i < countof(postproc); i++)
		VKBE_RT_Gen(&postproc[i], NULL, 0, 0, false, RT_IMAGEFLAGS);
	for (i = 0; i < countof(vkfsr_rt); i++)	//FTESurf Patch 2371
		VKBE_RT_Gen(&vkfsr_rt[i], NULL, 0, 0, false, RT_IMAGEFLAGS);
	VK_LateWarp_Shutdown();	//FTESurf Patch 2657
	VK_HDR_Shutdown();	//FTESurf Patch 3012
	VK_R_BloomShutdown();
	VK_DrainFrameEnd();	//FTESurf Patch 2843: the targets above are only queued; they were leaked with the device

	if (vk.cmdpool)
		vkDestroyCommandPool(vk.device, vk.cmdpool, vkallocationcb);
	VK_DestroyRenderPasses();

	VK_PipelineCacheJoin();
	if (vk.pipelinecache)
	{
		VK_PipelineCacheWrite();
		vkDestroyPipelineCache(vk.device, vk.pipelinecache, vkallocationcb);
		vk.pipelinecache = VK_NULL_HANDLE;
	}

	while(vk.mempools)
	{
		void *l;
		vkFreeMemory(vk.device, vk.mempools->memory, vkallocationcb);
		l = vk.mempools;
		vk.mempools = vk.mempools->next;
		Z_Free(l);
	}
	while (vk.memblocks)
		VK_BlockFree(vk.memblocks);

	if (vk.device)
	{
		VK_CardMark_Shutdown();	//FTESurf Patch 3017
		vkDestroyDevice(vk.device, vkallocationcb);
	}
#ifdef VK_EXT_debug_utils
	if (vk_debugucallback)
	{
		vkDestroyDebugUtilsMessengerEXT(vk.instance, vk_debugucallback, vkallocationcb);
		vk_debugucallback = VK_NULL_HANDLE;
	}
#endif
#ifdef VK_EXT_debug_report
	if (vk_debugcallback)
	{
		vkDestroyDebugReportCallbackEXT(vk.instance, vk_debugcallback, vkallocationcb);
		vk_debugcallback = VK_NULL_HANDLE;
	}
#endif

	if (vk.surface)
		vkDestroySurfaceKHR(vk.instance, vk.surface, vkallocationcb);
	if (vk.instance)
		vkDestroyInstance(vk.instance, vkallocationcb);
#ifdef MULTITHREAD
	if (vk.submitcondition)
		Sys_DestroyConditional(vk.submitcondition);
#endif

	memset(&vk, 0, sizeof(vk));

#ifdef VK_NO_PROTOTYPES
	#define VKFunc(n) vk##n = NULL;
	VKFuncs
	#undef VKFunc
#endif

}
#endif
