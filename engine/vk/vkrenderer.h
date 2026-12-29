//#include "glquake.h"

#if defined(_WIN32)
	#define WIN32_LEAN_AND_MEAN
	#define VK_USE_PLATFORM_WIN32_KHR
	#define VKInstWin32Funcs VKFunc(CreateWin32SurfaceKHR)
#elif defined(ANDROID)
	#define VK_USE_PLATFORM_ANDROID_KHR
	#define VKInstXLibFuncs VKFunc(CreateAndroidSurfaceKHR)
#elif defined(__linux__)
	#ifndef NO_X11
		#define VK_USE_PLATFORM_XLIB_KHR
		#define VKInstXLibFuncs VKFunc(CreateXlibSurfaceKHR)

		#define VK_USE_PLATFORM_XCB_KHR
		#define VKInstXCBFuncs VKFunc(CreateXcbSurfaceKHR)
	#endif
	#ifdef WAYLANDQUAKE
		#define VK_USE_PLATFORM_WAYLAND_KHR
		#define VKInstWaylandFuncs VKFunc(CreateWaylandSurfaceKHR)
	#endif
#elif defined(__FreeBSD__) || defined(__OpenBSD__)
	#define VK_USE_PLATFORM_XLIB_KHR
	#define VKInstXLibFuncs VKFunc(CreateXlibSurfaceKHR)

	#define VK_USE_PLATFORM_XCB_KHR
	#define VKInstXCBFuncs VKFunc(CreateXcbSurfaceKHR)
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#if defined(_MSC_VER) && !defined(UINT64_MAX)
#define UINT64_MAX _UI64_MAX
#ifndef _UI64_MAX
#define _UI64_MAX 0xffffffffffffffffui64
#endif
#endif

#ifndef VKInstWin32Funcs
#define VKInstWin32Funcs
#endif
#ifndef VKInstXLibFuncs
#define VKInstXLibFuncs
#endif
#ifndef VKInstXCBFuncs
#define VKInstXCBFuncs
#endif
#ifndef VKInstWaylandFuncs
#define VKInstWaylandFuncs
#endif
#define VKInstArchFuncs VKInstWin32Funcs VKInstXLibFuncs VKInstXCBFuncs VKInstWaylandFuncs

#ifdef VK_EXT_debug_utils
#define VKDebugFuncs	\
	VKFunc(SetDebugUtilsObjectNameEXT)
#else
#define VKDebugFuncs
#endif

//funcs needed for creating an instance
#define VKInstFuncs \
	VKFunc(EnumerateInstanceLayerProperties)		\
	VKFunc(EnumerateInstanceExtensionProperties)	\
	VKFunc(EnumerateInstanceVersion)				\
	VKFunc(CreateInstance)

//funcs specific to an instance
#define VKInst2Funcs \
	VKFunc(EnumeratePhysicalDevices)				\
	VKFunc(EnumerateDeviceExtensionProperties)		\
	VKFunc(GetPhysicalDeviceProperties)				\
	VKFunc(GetPhysicalDeviceQueueFamilyProperties)	\
	VKFunc(GetPhysicalDeviceSurfaceSupportKHR)		\
	VKFunc(GetPhysicalDeviceSurfaceFormatsKHR)		\
	VKFunc(GetPhysicalDeviceSurfacePresentModesKHR)	\
	VKFunc(GetPhysicalDeviceSurfaceCapabilitiesKHR)	\
	VKFunc(GetPhysicalDeviceMemoryProperties)		\
	VKFunc(GetPhysicalDeviceImageFormatProperties)	\
	VKFunc(GetPhysicalDeviceFormatProperties)		\
	VKFunc(GetPhysicalDeviceFeatures)				\
	VKFunc(DestroySurfaceKHR)						\
	VKFunc(CreateDevice)							\
	VKFunc(DestroyInstance)							\
	VKDebugFuncs									\
	VKInstArchFuncs

//funcs specific to a device
#define VKDevFuncs \
	VKFunc(AcquireNextImageKHR)			\
	VKFunc(QueuePresentKHR)				\
	VKFunc(CreateSwapchainKHR)			\
	VKFunc(GetSwapchainImagesKHR)		\
	VKFunc(DestroySwapchainKHR)			\
	VKFunc(CmdBeginRenderPass)			\
	VKFunc(CmdEndRenderPass)			\
	VKFunc(CmdBindPipeline)				\
	VKFunc(CmdDrawIndexedIndirect)		\
	VKFunc(CmdDraw)						\
	VKFunc(CmdDrawIndexed)				\
	VKFunc(CmdSetViewport)				\
	VKFunc(CmdSetScissor)				\
	VKFunc(CmdSetDepthBias)				\
	VKFunc(CmdSetLineWidth)				\
	VKFunc(CmdBindDescriptorSets)		\
	VKFunc(CmdBindIndexBuffer)			\
	VKFunc(CmdBindVertexBuffers)		\
	VKFunc(CmdPushConstants)			\
	VKFunc(CmdPushDescriptorSetKHR)		\
	VKFunc(CmdClearAttachments)			\
	VKFunc(CmdClearColorImage)			\
	VKFunc(CmdClearDepthStencilImage)	\
	VKFunc(CmdCopyImage)				\
	VKFunc(CmdCopyBuffer)				\
	VKFunc(CmdCopyImageToBuffer)		\
	VKFunc(CmdCopyBufferToImage)		\
	VKFunc(CmdBlitImage)				\
	VKFunc(CmdPipelineBarrier)			\
	VKFunc(CreateQueryPool)				\
	VKFunc(DestroyQueryPool)			\
	VKFunc(GetQueryPoolResults)			\
	VKFunc(CmdResetQueryPool)			\
	VKFunc(CmdWriteTimestamp)			\
	VKFunc(CmdSetEvent)					\
	VKFunc(CmdResetEvent)				\
	VKFunc(CmdWaitEvents)				\
	VKFunc(CreateDescriptorSetLayout)	\
	VKFunc(DestroyDescriptorSetLayout)	\
	VKFunc(CreatePipelineLayout)		\
	VKFunc(DestroyPipelineLayout)		\
	VKFunc(CreateShaderModule)			\
	VKFunc(DestroyShaderModule)			\
	VKFunc(CreateGraphicsPipelines)		\
	VKFunc(DestroyPipeline)				\
	VKFunc(CreatePipelineCache)			\
	VKFunc(GetPipelineCacheData)		\
	VKFunc(MergePipelineCaches)			\
	VKFunc(DestroyPipelineCache)		\
	VKFunc(QueueSubmit)					\
	VKFunc(QueueWaitIdle)				\
	VKFunc(DeviceWaitIdle)				\
	VKFunc(BeginCommandBuffer)			\
	VKFunc(ResetCommandBuffer)			\
	VKFunc(EndCommandBuffer)			\
	VKFunc(DestroyDevice)				\
	VKFunc(GetDeviceQueue)				\
	VKFunc(GetBufferMemoryRequirements)	\
	VKFunc(GetImageMemoryRequirements)	\
	VKFunc(GetImageMemoryRequirements2KHR)	\
	VKFunc(GetImageSubresourceLayout)	\
	VKFunc(CreateFramebuffer)			\
	VKFunc(DestroyFramebuffer)			\
	VKFunc(CreateCommandPool)			\
	VKFunc(ResetCommandPool)			\
	VKFunc(DestroyCommandPool)			\
	VKFunc(CreateDescriptorPool)		\
	VKFunc(ResetDescriptorPool)			\
	VKFunc(DestroyDescriptorPool)		\
	VKFunc(AllocateDescriptorSets)		\
	VKFunc(CreateSampler)				\
	VKFunc(DestroySampler)				\
	VKFunc(CreateImage)					\
	VKFunc(DestroyImage)				\
	VKFunc(CreateBuffer)				\
	VKFunc(DestroyBuffer)				\
	VKFunc(AllocateMemory)				\
	VKFunc(FreeMemory)					\
	VKFunc(BindBufferMemory)			\
	VKFunc(BindImageMemory)				\
	VKFunc(MapMemory)					\
	VKFunc(FlushMappedMemoryRanges)		\
	VKFunc(InvalidateMappedMemoryRanges)	\
	VKFunc(UnmapMemory)					\
	VKFunc(UpdateDescriptorSets)		\
	VKFunc(AllocateCommandBuffers)		\
	VKFunc(FreeCommandBuffers)			\
	VKFunc(CreateRenderPass)			\
	VKFunc(DestroyRenderPass)			\
	VKFunc(CreateSemaphore)				\
	VKFunc(DestroySemaphore)			\
	VKFunc(CreateFence)					\
	VKFunc(GetFenceStatus)				\
	VKFunc(WaitForFences)				\
	VKFunc(ResetFences)					\
	VKFunc(DestroyFence)				\
	VKFunc(CreateImageView)				\
	VKFunc(DestroyImageView)

//funcs for ray query's acceleration structures
#ifdef VK_KHR_acceleration_structure
#define VKAccelStructFuncs \
	VKFunc(GetBufferDeviceAddress)/*1.2*/				\
	VKFunc(GetAccelerationStructureBuildSizesKHR)		\
	VKFunc(CreateAccelerationStructureKHR)				\
	VKFunc(GetAccelerationStructureDeviceAddressKHR)	\
	VKFunc(DestroyAccelerationStructureKHR)				\
	VKFunc(CmdBuildAccelerationStructuresKHR)
#else
#define VKAccelStructFuncs
#endif

//all vulkan funcs
#define VKFuncs \
	VKInstFuncs		\
	VKInst2Funcs	\
	VKDevFuncs		\
	VKAccelStructFuncs \
	VKFunc(GetInstanceProcAddr)\
	VKFunc(GetDeviceProcAddr)


#ifdef VK_NO_PROTOTYPES
	#define VKFunc(n) extern PFN_vk##n vk##n;
	VKFuncs
	#undef VKFunc
#else
//	#define VKFunc(n) static const PFN_vk##n vk##n = vk##n;
//	VKFuncs
//	#undef VKFunc
#endif

#define vkallocationcb NULL
#ifdef _DEBUG
#define VkAssert(f) do {VkResult err = f; if (err) Sys_Error("%s == %s", #f, VK_VKErrorToString(err)); } while(0)
#define VkWarnAssert(f) do {VkResult err = f; if (err) Con_Printf("%s == %s\n", #f, VK_VKErrorToString(err)); } while(0)
#else	//FTESurf Patch 2994: these threw the result away
void VK_CallFailed(const char *call, VkResult err);
#define VkAssert(f) do {VkResult vkcallerr = f; if (vkcallerr < 0) VK_CallFailed(#f, vkcallerr);} while(0)
#define VkWarnAssert(f) do {VkResult vkcallerr = f; if (vkcallerr) VK_CallFailed(#f, vkcallerr);} while(0)
#endif

typedef struct
{
	struct vk_mempool_s *pool;
	VkDeviceMemory memory;
	size_t size;
	size_t offset;
	qboolean target;	//FTESurf Patch 2927: a picture the frame is drawn into (VK_MemoryRoom)
} vk_poolmem_t;

typedef struct vk_image_s
{
	VkImage image;
	vk_poolmem_t mem;
	VkImageView view;
	VkSampler sampler;
	VkImageLayout layout;

	VkFormat vkformat;
	VkImageUsageFlags usage;	//set by VK_CreateTexture2DArray; CSQC 2D targets need COLOR_ATTACHMENT
	uint32_t width;
	uint32_t height;
	uint32_t layers;
	uint32_t mipcount;
	uint32_t encoding;
	uint32_t type;	//PTI_2D/3D/CUBE
} vk_image_t;
enum dynbuf_e
{
	DB_VBO,
	DB_EBO,
	DB_UBO,
	DB_STAGING,
#ifdef VK_KHR_acceleration_structure
	DB_ACCELERATIONSTRUCT,
	DB_ACCELERATIONSCRATCH,
	DB_ACCELERATIONMESHDATA,
	DB_ACCELERATIONINSTANCE,
#endif
	DB_MAX
};
struct vk_rendertarg
{
	VkCommandBuffer cbuf;	//cbuf allocated for this render target.
	VkFramebuffer framebuffer;
	vk_image_t colour, depth, mscolour;
	//FTESurf Patch 2460: the main view's MSAA scene also resolves into the $currentrender image, through this
	//framebuffer (made with that image's view, of that image's generation); T_Gen_CurrentRender trades the two
	VkFramebuffer altframebuffer;
	VkImageView altview;
	unsigned int altgen;

	image_t q_colour, q_depth, q_mscolour;	//extra sillyness...

	uint32_t width;
	uint32_t height;

	VkSampleCountFlagBits mscolour_samples;	// VKBE_RT_Gen's allocated MSAA count, or 0 without an MSAA image.
	uint32_t rpassflags;
	uint32_t cubeface;	//layer + 1 for a projection cube face, or 0 for an ordinary target
	qboolean depthcleared;	//starting a new gameview needs cleared depth relative to other views, but the first probably won't.

	VkRenderPassBeginInfo restartinfo;
	VkSemaphore presentsemaphore;
	qboolean firstuse;
	qboolean externalimage;
	const char *name;	//FTESurf Patch 3017: a constant, for VK_CardMark
	qboolean flat;	//FTESurf Patch 3018: its owner only draws full-screen passes into it: VKBE_RT_Gen gives it the shared depth
	unsigned int flatgen;	//...of this vk_rt2d.depthgen; 0: a depth of its own
	qboolean sampleddepth;	//depth is a CSQC texture's: DEPTH_STENCIL_READ_ONLY_OPTIMAL outside the pass (VKBE_RT_Begin/End)

	qboolean shared;	//FTESurf Patch 2700: the presenter's compute queue reads the colour too
	qboolean coverage;	//FTESurf Patch 2657: r_latewarp's HUD layer: 2D writes premultiplied coverage (Patch 871) into it

	struct vk_rendertarg *prevtarg;
};
struct vk_rendertarg_cube
{
	uint32_t size;
	image_t q_colour, q_depth;	//extra sillyness...
	vk_image_t colour, depth;
	struct vk_rendertarg face[6];
};

#define VQ_RENDER 0
#define VQ_PRESENT 1
#define VQ_ALTRENDER 2
#define VQ_ALTRENDER_COUNT 16
#define VQ_COUNT 3
extern struct vulkaninfo_s
{
	unsigned short	triplebuffer;
	qboolean		vsync;
	qboolean		allowsubmissionthread;

	qboolean		khr_swapchain;					//aka: not headless. we're actually rendering stuff!
	qboolean		khr_get_memory_requirements2;	//slightly richer info
	qboolean		ext_memory_budget;				//FTESurf Patch 2927
	qboolean		khr_dedicated_allocation;		//standardised version of the above where the driver decides whether a resource is worth a dedicated allocation.
	qboolean		khr_push_descriptor;			//more efficient descriptor streaming
	qboolean		amd_rasterization_order;		//allows primitives to draw in any order
	qboolean		amd_buffer_marker, ext_device_fault;	//FTESurf Patch 3017
	qboolean		ext_hdr_metadata;	//FTESurf Patch 3012
	qboolean		amd_anti_lag;					//FTESurf Patch 3016
	qboolean		khr_present_id, nv_low_latency2;	//FTESurf Patch 2656: NVIDIA Reflex (vk_reflex)
	qboolean		ext_calibrated_timestamps;		//FTESurf Patch 2204: GPU timestamps on the CPU's clock (r_pipelinehud)
#ifdef VK_EXT_astc_decode_mode
	qboolean		ext_astc_decode_mode;			//small perf boost
#endif
#ifdef VK_KHR_fragment_shading_rate
	qboolean		khr_fragment_shading_rate;		//small perf boost. probably more useful for battery.
#endif
#ifdef VK_KHR_ray_query
	qboolean		khr_ray_query;
	// P2674: optional material ray queries need more than shadow rays.
	qboolean		materialqueries;
	uint32_t		rayscratchalign;
	uint32_t		raymaxtriangles;
	VkDescriptorSetLayout raysetlayout;
#endif
	qboolean		fillmodenonsolid;	// VK_POLYGON_MODE_LINE allowed (r_wireframe, `fte_wireframe` materials)
	qboolean		widelines;	//FTESurf Patch 2842: lines wider than a pixel (gl_line_width, gl_2dline_width, r_wireframe_width)
	qboolean		depthclamp;	// optional core feature for orthographic sun casters
#ifdef VK_KHR_acceleration_structure
	qboolean		khr_acceleration_structure;
	qboolean		khr_deferred_host_operations;	//need to enable it, we don't make use of it though.
#endif

	VkInstance instance;
	VkDevice device;
	VkPhysicalDevice gpu;
	uint32_t apiversion;	//the device api, capped by instance version, capped by our own version... sigh
	VkSurfaceKHR surface;
	uint32_t queuefam[VQ_COUNT];
	uint32_t queuenum[VQ_COUNT];
	VkQueue queue_render;
	VkQueue queue_present;
	VkQueue queue_alt[1];
	VkPhysicalDeviceMemoryProperties memory_properties;
	VkCommandPool cmdpool;
	VkPhysicalDeviceLimits limits;
	unsigned int timestampbits;
	double profilems, profilescenems;
	unsigned int profileframes, profilesceneframes;
	struct { double gpu, cpu; unsigned int samples; } profilewater[2];
#define VK_PROFILE_SCENE_FIRST 8
#define VK_PROFILE_SCENE_STAGES 5
#define VK_PROFILE_UPSCALE (VK_PROFILE_SCENE_FIRST + 2 * VK_PROFILE_SCENE_STAGES)	//FTESurf Patch 2697
#define VK_PROFILE_QUERY_COUNT (VK_PROFILE_UPSCALE + 2)
	struct { double ms; unsigned int samples; } profileupscale;
	struct { double ms; unsigned int samples; } profilestages[VK_PROFILE_SCENE_STAGES];
	// P2585: one real frame's breakdown, not independent maxima from different frames.
	struct vk_acquire_profile {
		double prep, ring, fence;
		unsigned int timeouts;
		// The producer is the earlier present that returned this slot, not this frame.
		struct vk_acquire_source {
			double queued, submit, submitted, present, presented, request, returned;
			unsigned int serial, credits, misses, refilled;
			qboolean blocking;
		} source;
		double prepared, ready;
	} profileworst;

	//we have a ringbuffer for acquires
#define ACQUIRELIMIT 8
	VkSemaphore acquiresemaphores[ACQUIRELIMIT];
	VkFence acquirefences[ACQUIRELIMIT];
	uint32_t acquirebufferidx[ACQUIRELIMIT];
	struct vk_acquire_source acquiresource[ACQUIRELIMIT];
	unsigned int acquirecredits, acquiremisses, acquirelimit, acquirerefilled;
	unsigned int acquireburst;
	unsigned int acquirenext;			//first usable buffer, but we still need to wait on its fence (accessed on main thread).
	volatile unsigned int acquirelast;	//last buffer that we have successfully asked to aquire (set inside the submission thread).
	volatile qboolean acquireowed;		//FTESurf Patch 2926: the submission thread gave up on the image a present is owed. Only a new swapchain brings it back.
	//acquirenext <= acquirelast, acquirelast-acquirenext<=ACQUIRELIMIT

	VkPipelineCache pipelinecache;

	struct vk_fencework 
	{
		VkFence fence;
		struct vk_fencework *next;
		void (*Passed) (void*);
		VkCommandBuffer cbuf;
	} *fencework, *fencework_last;	//callback for each fence as its passed. mostly for loading code or freeing memory.

	int filtermip[3];
	int filterpic[3];
	int mipcap[2];
	float lodbias;
	float max_anistophy;	//limits.maxSamplerAnistrophy

	struct vk_mempool_s
	{
		struct vk_mempool_s *next;

		uint32_t memtype;
		VkDeviceMemory memory;

		//FIXME: replace with an ordered list of free blocks.
		VkDeviceSize gaps;
		VkDeviceSize memoryoffset;
		VkDeviceSize memorysize;

		//FTESurf Patch 2742: a shared block (VK_BlockAlloc), whose memory is given back to its free list
		int block;		//VKBLOCK_*, 0 for the pools above
		void *mapped;	//VKBLOCK_STAGING
		struct vk_memrange_s
		{
			VkDeviceSize ofs, size;
		} *freeranges;	//in order, never touching
		size_t numfreeranges, maxfreeranges;
	} *mempools, *memblocks;

	struct descpool
	{
		VkDescriptorPool pool;
		int availsets;
		int totalsets;
		struct descpool *next;
	} *descpool;
	struct dynbuffer
	{
		size_t flushed;	//size already copied to the gpu
		size_t offset;	//size written by the cpu (that might not yet be flushed)
		size_t size;	//maximum buffer size
		size_t align;
		qboolean stagingcoherent;
		VkBuffer stagingbuf;
		VkDeviceMemory stagingmemory;
		VkBuffer devicebuf;
		VkDeviceMemory devicememory;
		VkBuffer renderbuf;	//either staging or device. this is the buffer that we tell vulkan about
		void *ptr;

		struct dynbuffer *next;
	} *dynbuf[DB_MAX];
	struct vk_rendertarg *backbufs;
	struct vk_rendertarg *rendertarg;
	struct vk_rendertarg *window;	//FTESurf Patch 2657: what stands for the window: frame->backbuf, or an r_latewarp layer
	struct vkframe {
		struct vkframe *next;
		struct dynbuffer *dynbufs[DB_MAX];
		struct descpool *descpools;
		VkDescriptorPool raypool;
		VkDescriptorSet rayset; // updated only after this frame's fence
		VkSemaphore acquiresemaphore;
		VkCommandBuffer *cbufs;
		size_t			numcbufs;
		size_t			maxcbufs;
		VkFence finishedfence;
		VkQueryPool profilepool;
		qboolean profileactive, profilescenerecorded, profileupscaled;
		unsigned int profilewatermask, profilestagemask;
		double profilewatercpu[2];
		struct vk_acquire_profile profileacquire;
		struct vk_acquire_source profilesubmit;
		int refill;	// 0 legacy; 1 guard missed polls; 2 guard and try a spare
		struct vk_rendertarg *profiletarget;
		uint64_t latid;	//FTESurf Patch 2656: this frame's number, for vk_lowlatency.inc
		double presentat;	//FTESurf Patch 2853: not presented before this (Sys_DoubleTime), 0 at once
		unsigned int phframe;	//FTESurf Patch 2204: r_pipelinehud's tag for this frame (R_PipelineHud_Frame at submit), 0 none
		VkQueryPool phpool;		//its GPU timestamps: at the frame's first submit, at the end of the main buffer
		qboolean phtimed;
#ifdef RTLIGHTS
		struct vk_source_sun_atlas *source_sun_atlas[4];	//FTESurf Patch 2846: the main view's, the others (P2934) for doorways and second views
		unsigned int source_sun_recorded;	//a bit each
#endif
		struct vk_frameend {
			struct vk_frameend *next;
			void (*FrameEnded) (void*);
		} *frameendjobs;

		struct vk_rendertarg *backbuf;
	} *frame, *unusedframes;
	struct vk_frameend *frameendjobs;
	uint32_t backbuf_count;

#define RP_RESUME		0
#define RP_DEPTHCLEAR	1	//
#define RP_FULLCLEAR	2
#define RP_DEPTHONLY	3	//shadowmaps (clears depth)
#define RP_MULTISAMPLE	(1u<<2)
#define RP_PRESENTABLE	(1u<<3)
#define RP_FP16			(1u<<4)
#define RP_VR			(1u<<5)	//potentially a different colour format.
#define RP_ATTACHMENTS_READY (1u<<6)	// clear after explicit image barriers; depth-only also keeps attachment layout
#define RP_RGBA8		(1u<<7)	// R8G8B8A8_UNORM colour, whatever the backbuffer is
#define RP_R32F			(1u<<8)	// FTESurf Patch 2489: R32_SFLOAT colour (r_scenedepth's multisampled depth, VK_SceneDepthResolve)
#define RP_LOADDEPTH	(1u<<9)	// FTESurf Patch 2502: RP_DEPTHONLY that loads its depth (the sun atlas over copied kept world cells)
#define RP_RGB10		(1u<<10)	// FTESurf Patch 2946: A2B10G10R10_UNORM colour, a scene that keeps no light above full white
#define RP_COLOURMASK	(RP_FP16|RP_RGB10)	// the scene's precision, which its post-processing targets take over
	VkRenderPass renderpass[1u<<11];
	VkSwapchainKHR swapchain;
	uint32_t bufferidx;

	VkSampleCountFlagBits multisamplebits;
	VkFormat depthformat;
	VkFormat backbufformat;
	qboolean srgbcapable;

	qboolean neednewswapchain;	//something changed that invalidates the old one.
	qboolean devicelost;		//we seriously fucked up somewhere. or the gpu is shite.

	struct vksamplers_s
	{
		VkSampler samp;
		unsigned int usages;	//refcounted.
		unsigned int flags;
		VkSamplerCreateInfo props;
		struct vksamplers_s *next;
		struct vksamplers_s **link;
	} *samplers;

	struct vkwork_s
	{
		struct vkwork_s *next;
		VkQueue queue;
		VkCommandBuffer cmdbuf;
		VkSemaphore semwait;
		VkPipelineStageFlags semwaitstagemask;
		VkSemaphore semsignal;
		VkFence fencesignal;

		struct vk_fencework *fencedwork;
		struct vkframe *present;
		uint64_t latid;	//FTESurf Patch 2656: the frame it belongs to, 0 none
	} *work;
	void *submitthread;
	void *submitcondition;
	void (*dopresent)(struct vkframe *theframe);

	texid_t sourcecolour;
	texid_t sourcedepth;

	shader_t *scenepp_waterwarp;
	shader_t *scenepp_antialias;
	shader_t *scenepp_rescale;
} vk;

struct pipeline_s
{
	struct pipeline_s *next;
	unsigned int permu;	// shader permutation plus backend vertex/attachment state
	unsigned int flags;	// shader flags (cull etc)
	unsigned int blendbits; //matches blend state.
	qboolean reportwarm; // r_spikes 2: first bind after prediction
	VkPipeline pipeline;
};

uint32_t vk_find_memory_try(uint32_t typeBits, VkFlags requirements_mask);
uint32_t vk_find_memory_require(uint32_t typeBits, VkFlags requirements_mask);

void VK_DoPresent(struct vkframe *theframe);
void VK_CardMark(VkCommandBuffer cmd, const char *what);	//FTESurf Patch 3017: what the card does from here on
void VK_DeviceLost(const char *what, VkResult err);	//FTESurf Patch 2841: the next frame restarts the video
void VK_WaitIdle(void);								//FTESurf Patch 2700: vkDeviceWaitIdle beside r_latewarp 2's presenter
void VK_LateWarp2_Share(VkImageCreateInfo *info);	//an image the presenter's queue reads too
qboolean VK_LateWarp2_ViewBegin(void);	//the main view in pieces, for the presenter's sake
qboolean VK_LateWarp2_Cut(void);
void VK_LateWarp2_ViewEnd(void);

qboolean VK_EnumerateDevices (void *usercontext, void(*callback)(void *context, const char *devicename, const char *outputname, const char *desc), const char *descprefix, PFN_vkGetInstanceProcAddr vk_GetInstanceProcAddr);
qboolean VK_Init(rendererstate_t *info, const char *const*sysextname, unsigned int numsysext, qboolean (*createSurface)(void), void (*dopresent)(struct vkframe *theframe));
void VK_Shutdown(void);

qboolean R_SourceBloom(void);
shader_t *VK_PrepareBloom(texid_t source);
void VK_R_BloomShutdown(void);
qboolean R_CanBloom(void);

struct programshared_s;
struct programpermu_s;
qboolean VK_LoadGLSL(struct programshared_s *prog, struct programpermu_s *permu, int ver, const char **precompilerconstants, const char *vert, const char *tcs, const char *tes, const char *geom, const char *frag, qboolean noerrors, vfsfile_t *blobfile);

VkCommandBuffer VK_AllocFrameCBuf(void);
void VK_Submit_Work(VkCommandBuffer cmdbuf, VkSemaphore semwait, VkPipelineStageFlags semwaitstagemask, VkSemaphore semsignal, VkFence fencesignal, struct vkframe *presentframe, struct vk_fencework *fencedwork);

void VKBE_Init(void);
unsigned int VK_SourceSceneFormat(qboolean scene_gamma);	//RP_FP16, RP_RGB10 or 0
void VKBE_InitFramePools(struct vkframe *frame);
void VKBE_RestartFrame(void);
void VKBE_FlushDynamicBuffers(void);
void VKBE_Set2D(qboolean twodee);
void VKBE_ShutdownFramePools(struct vkframe *frame);
void VKBE_Shutdown(void);
void VK_PipelineCacheSave(void);	//FTESurf Patch 2930: vulkan.pcache, now and then
void VK_PipelineCacheLock(qboolean lock);	//around vkMergePipelineCaches into the shared cache
void VKBE_WarmFinish(qboolean merge);	//FTESurf Patch 2479: the world warm-up's helpers after the loading card
void VKBE_ScreenWaterNewView(void);	//FTESurf Patch 2490
void VKBE_WarmPoll(void);
void VKBE_WarmForget(struct programshared_s *prog);
extern cvar_t vk_prop_cache, vk_world_index_cache, vk_partial_push;
void VKBE_ResetPushState(void);
void VKBE_PushStats_f(void);
extern cvar_t vk_draw_census, vk_compact_ubo;
#ifdef RTLIGHTS
extern cvar_t vk_source_sun_debug;
#endif
void VKBE_DrawCensus_f(void);
void VKBE_WorldIndexStats_f(void);
void VKBE_PropCacheStats_f(void);
void VKBE_ClearPropColours(void);
void VKBE_SelectMode(backendmode_t mode);
void VKBE_DrawMesh_List(shader_t *shader, int nummeshes, mesh_t **mesh, vbo_t *vbo, texnums_t *texnums, unsigned int beflags);
void VKBE_DrawMesh_Single(shader_t *shader, mesh_t *meshchain, vbo_t *vbo, unsigned int beflags);
void VKBE_SubmitBatch(batch_t *batch);
batch_t *VKBE_GetTempBatch(void);
void VKBE_GenBrushModelVBO(model_t *mod);
void VKBE_ClearVBO(vbo_t *vbo, qboolean dataonly);
void VKBE_UploadAllLightmaps(void);
void VKBE_DrawWorld (batch_t **worldbatches);
qboolean VKBE_LightCullModel(vec3_t org, model_t *model);
void VKBE_SelectEntity(entity_t *ent);
qboolean VKBE_SelectDLight(dlight_t *dl, vec3_t colour, vec3_t axis[3], unsigned int lmode);
void VKBE_VBO_Begin(vbobctx_t *ctx, size_t maxsize);
void VKBE_VBO_Data(vbobctx_t *ctx, void *data, size_t size, vboarray_t *varray);
void VKBE_VBO_Finish(vbobctx_t *ctx, void *edata, size_t esize, vboarray_t *earray, void **vbomem, void **ebomem);
void VKBE_VBO_Destroy(vboarray_t *vearray, void *mem);
void VKBE_Scissor(srect_t *rect);
void VKBE_BaseEntTextures(const qbyte *scenepvs, const int *sceneareas);
void VKBE_SourceLightEntities(dlight_t *light, const vec3_t colour, const qbyte *pvs);
void VKBE_SourceLightBarrier(void);
void VKBE_DrawCrepuscularLight(dlight_t *dl, float *colour);
extern cvar_t vk_source_light_groups, vk_source_light_group_stats;
void VKBE_LampPass(const qbyte *vis, unsigned int ignoreflags);	//FTESurf Patch 2762: vk_rt_lamps.h
qboolean VKBE_LampWhole(const dlight_t *dl);
void VKBE_LampEnd(void);
extern cvar_t vk_rt_lamps;

struct vk_shadowbuffer;
struct vk_shadowbuffer *VKBE_GenerateShadowBuffer(vecV_t *verts, int numverts, index_t *indicies, int numindicies, qboolean istemp);
void VKBE_DestroyShadowBuffer(struct vk_shadowbuffer *buf);
void VKBE_RenderShadowBuffer(struct vk_shadowbuffer *buf);
void VKBE_SetupForShadowMap(dlight_t *dl, int texwidth, int texheight, float shadowscale);
qboolean VKBE_BeginShadowmap(qboolean isspot, uint32_t width, uint32_t height);
void VKBE_BeginShadowmapFace(void);
void VKBE_DoneShadows(void);

void VKBE_RT_Gen_Cube(struct vk_rendertarg_cube *targ, uint32_t size);
VkExtent2D VKBE_RT_RGBA8Extent(void);
void VKBE_RT_Gen(struct vk_rendertarg *targ, vk_image_t *colour, uint32_t width, uint32_t height, qboolean clear, unsigned int flags);
void VKBE_RT_Begin(struct vk_rendertarg *targ);
void VKBE_RT_End(struct vk_rendertarg *targ);
void VKBE_RT_Destroy(struct vk_rendertarg *targ);

char *VK_VKErrorToString(VkResult err);	//helper for converting vulkan error codes to strings, if we get something unexpected.

qboolean VK_AllocatePoolMemory(uint32_t pooltype, VkDeviceSize memsize, VkDeviceSize poolalignment, vk_poolmem_t *mem);
void VK_ReleasePoolMemory(vk_poolmem_t *mem);
enum {VKBLOCK_BUFFER=1, VKBLOCK_IMAGE, VKBLOCK_STAGING};
qboolean VK_BlockAlloc(int block, uint32_t memtype, const VkMemoryRequirements *req, vk_poolmem_t *mem);	//FTESurf Patch 2742
qboolean VK_AllocateImageMemory(VkImage image, qboolean dedicated, vk_poolmem_t *mem);	//dedicated should normally be TRUE for render targets
qboolean VK_AllocateBindImageMemory(vk_image_t *image, qboolean dedicated);	//dedicated should normally be TRUE for render targets
//FTESurf Patch 2927: when the card is full
VkResult VK_AllocateGpuMemory(uint32_t typebits, VkMemoryAllocateInfo *ai, VkDeviceMemory *memory);	//video memory, else whatever else the GPU can use
uint32_t VK_NextGpuMemory(uint32_t *typebits);	//the types to try for it, best first; ~0u when there are no more
void VK_AllocateTargetMemory(vk_image_t *image);	//a picture no frame can do without
void VK_MemoryNewMap(void);
qboolean VK_MemoryPlenty(void);
VkDeviceSize VKBE_SunMemoryWanted(void);
struct stagingbuf
{
	VkBuffer buf;
	VkBuffer retbuf;
	vk_poolmem_t mem;
	size_t size;
	VkBufferUsageFlags usage;
};
vk_image_t VK_CreateTexture2DArray(uint32_t width, uint32_t height, uint32_t layers, uint32_t mips, uploadfmt_t encoding, unsigned int type, VkImageUsageFlags extrausage, const char *debugname);
void set_image_layout(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspectMask, VkImageLayout old_image_layout, VkAccessFlags srcaccess, VkPipelineStageFlagBits srcstagemask, VkImageLayout new_image_layout, VkAccessFlags dstaccess, VkPipelineStageFlagBits dststagemask);
void VK_CreateSampler(unsigned int flags, vk_image_t *img);
void VK_CreateSamplerInfo(VkSamplerCreateInfo *info, vk_image_t *img);
void *VKBE_CreateStagingBuffer(struct stagingbuf *n, size_t size, VkBufferUsageFlags usage);
VkBuffer VKBE_FinishStaging(struct stagingbuf *n, vk_poolmem_t *memptr);
void *VK_FencedBegin(void (*passed)(void *work), size_t worksize);
void VK_FencedSubmit(void *work);
void VK_FencedCheck(void);
void VK_UploadSize(size_t bytes);	//FTESurf Patch 3013: between Begin and Submit
void VK_UploadFlush(void);			//what was handed over so far goes to the card now
void *VK_AtFrameEnd(void (*passed)(void *work), void *data, size_t worksize);



void	VK_Draw_Init(void);
void	VK_Draw_Shutdown(void);

void	VK_UpdateFiltering			(image_t *imagelist, int filtermip[3], int filterpic[3], int mipcap[2], float lodbias, float anis);
qboolean VK_LoadTextureMips			(texid_t tex, const struct pendingtextureinfo *mips);
qboolean VK_UpdateTextureRows		(texid_t tex, uploadfmt_t encoding, int width, int height, const qbyte *pixels, int top, int rows);
void    VK_DestroyTexture			(texid_t tex);
void	VK_DestroyVkTexture			(vk_image_t *img);

void	VK_R_Init					(void);
void	VK_R_DeInit					(void);
void	VK_R_RenderView				(void);

char	*VKVID_GetRGBInfo			(int *bytestride, int *truevidwidth, int *truevidheight, enum uploadfmt *fmt);

qboolean	VK_SCR_UpdateScreen			(void);

void	VKBE_RenderToTextureUpdate2d(qboolean destchanged);
struct vk_rendertarg *VKBE_RT2D_Bound(void);	//the CSQC 2D target being drawn into, or NULL
void	VKBE_WantObjectMotion(qboolean want);	//FTESurf Patch 3014: the view drawn next collects what moves in it
void	VKBE_DrawObjectMotion(const double *prevpv, const double *pv, const float *size);
void	VKBE_ForgetObjectMotion(void);
void	VKBE_WantSkyDepth(qboolean want);	//FTESurf Patch 2697: keep the 3D sky's depth of the view drawn next
texid_t	VKBE_SkyDepth(void);			//and that copy, or NULL: no 3D sky was drawn
void	VKBE_RT2D_Release(void);			//end a CSQC 2D target QC left bound (frame end)
qboolean VKBE_RT2D_BindTexture(texid_t tex);	//FTESurf Patch 2203: draw the 2D into an R2D_RT_Configure texture
void	VKBE_TAAUniforms(const float *reproj, const float *reprojfar, const float *params, const float *size);	//FTESurf Patch 2203
void	VKBE_RT2D_Forget(texid_t tex);		//tex's image is being replaced or destroyed
qboolean VKBE_RT3D_Bind(void);			//bind rt_destcolour[0] (+rt_depth) for a 3D view; false: draw none
VkImageAspectFlags VKBE_DepthAspect(void);	//vk.depthformat's aspects, for layout barriers
void	VK_Set2D(void);
void	VK_Set2D_Rebind(void);
VkRenderPass VK_GetRenderPass(int pass);
VkResult VK_TryGetRenderPass(int pass, VkRenderPass *handle);

//FTESurf Patch 2516/2840: the pixels of a finished frame, given when the card has drawn it. NULL: it could not be copied.
typedef void (*vkshotgot_t) (void *ctx, void *rgbdata, qintptr_t bytestride, size_t width, size_t height, enum uploadfmt fmt, qboolean now);
texid_t VKVID_FilmStart(unsigned int width, unsigned int height);	//a recording draws into a target of its own (vk_init.c)
void VKVID_FilmGrab(vkshotgot_t got);
qboolean VKVID_FilmShow(float green);
void VKVID_FilmStop(void);
