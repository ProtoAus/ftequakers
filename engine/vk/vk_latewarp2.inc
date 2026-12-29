/*FTESurf Patch 2700: r_latewarp 2 on Vulkan and Wayland. Included by vk_init.c; gl/gl_latewarp2.c is the OpenGL one and holds
  what both share (client/r_latewarp2.h: the mouse reports, the pace, the figures).

  A thread of its own shows the newest finished frame again and again at the display's rate, each time turned to the newest
  mouse and moved on with the player. While it runs it owns the window's swapchain; the renderer draws into sets of
  {HUD layer, scene, depth, camera} and never waits for the display.

  On the graphics card the two run side by side: the presenter's picture is a compute shader on a compute-only queue.
  NVIDIA's scheduler gives a second graphics queue its turn only when the frame being drawn lets go (6.5 ms into a 9 ms
  frame, measured on an RTX 2080 SUPER), but runs a compute queue at once (0.05 ms). Without such a queue r_latewarp 2 stays
  what it was here, mode 1.

  Showing the picture still takes a graphics queue, the desktop's own drawing too, and both get their turn only between two
  jobs of the renderer's. So a view that takes long to draw goes to the card in pieces of about a millisecond and a half
  (VK_LateWarp2_Cut): with a 10 ms frame in one job 143 presents a second were done, 40 ms late on screen; in 8 jobs 357, 3 ms.

  Handing over: each frame's last submit raises vklat.gpu to the frame's number, so a set may be shown once that value has
  passed; each present raises vklw2.sem, so a set may be drawn into again once its last present's value has.

  The presenter lives exactly as long as its swapchain: r_latewarp, loading a map, a replay or a resize make a new one
  (VK_SCR_UpdateScreen), and VK_CreateSwapChain / VK_DestroySwapChain stop it first.*/
#ifdef VKLW2
#include "vk_latewarp2_spv.h"
#define VKLW2_SETS		4	//one drawn into, one shown, two published: one may still be drawing on the card
#define VKLW2_SLOTS		3	//presents on their way through the card
#define VKLW2_IMAGES	16
#define VKLW2_CUTS		15	//the most cuts in a view
#define VKLW2_PIECE		0.0015	//seconds of the card's time a piece should take
enum vklw2state_e {LW2SET_FREE, LW2SET_BACK, LW2SET_PUBLISHED, LW2SET_FRONT};
struct vklw2set_s
{
	//main thread, while it is the back set; the presenter's while it is the front one
	struct vk_rendertarg hud, scene;
	vk_image_t depth;
	qboolean hasdepth;
	vec2_t crop;
	latewarp_snap_t snap;
	double counts[2];		//forwarded mouse counts this frame's IN_Commands consumed (LW2_MarkFrameStart)
	double framewall;		//when this frame read its input
	//under lw2.lock
	enum vklw2state_e state;
	unsigned int seq;		//publishing order
	uint64_t drawn;			//vklat.gpu passes this when the card has drawn it
	uint64_t read;			//vklw2.sem passes this when the last present of it is done
	//main thread: where its view was cut, for vklw2.cutqueries' times (begin, each cut, end)
	unsigned int cuts, cutat[VKLW2_CUTS], batches;
	qboolean cuttimed;
};
struct vklw2params_s	//vk_latewarp2.comp's params_s
{
	float warp[16], back[16];
	float crop[4];
	int size[4], flags[4];
};
static struct
{
	//device
	qboolean supported;
	int family;				//of the compute queue, -1: none
	VkQueue queue, present;	//present is the same queue where that family may present to the window
	uint32_t presentfamily;
	void *qlock;			//both queues belong to the presenter; vkDeviceWaitIdle needs them still
	PFN_vkGetSemaphoreCounterValue CounterValue;
	PFN_vkCreateComputePipelines CreateComputePipelines;
	PFN_vkCmdDispatch CmdDispatch;
	PFN_vkCmdFillBuffer CmdFillBuffer;
	//kept from one engagement to the next
	VkDescriptorSetLayout setlayout;
	VkPipelineLayout layout;
	VkPipeline tiles, picture;
	//the driver takes seconds over them, once per driver version: a thread does, r_latewarp 1 runs meanwhile
	enum {VKLW2_NOTMADE, VKLW2_MAKING, VKLW2_MADE, VKLW2_UNMAKEABLE} made;
	void *maker;
	volatile int makerdone;	//1 has both, 2 failed
	VkPipelineCache makercache;
	VkSampler linear, nearest;

	//main thread
	qboolean want;			//the next swapchain is the presenter's
	struct vklw2set_s set[VKLW2_SETS];
	struct vklw2set_s *back;
	unsigned int seq;
	VkQueryPool cutqueries;
	unsigned int numplan, plan[VKLW2_CUTS];	//the next view's cuts, in batches from its start
	qboolean inview, viewdone;	//of this frame
	unsigned int batch;

	//the swapchain and what presents it
	VkSwapchainKHR swapchain;
	uint32_t numimages, width, height;
	VkFormat format;
	qboolean srgb;			//the pictures are linear and must be written as sRGB
	VkImage image[VKLW2_IMAGES];
	VkImageView view[VKLW2_IMAGES];
	VkSemaphore presentsem[VKLW2_IMAGES];
	VkSemaphore sem;		//timeline: presents finished on the card
	uint64_t value;
	VkCommandPool cmdpool;
	VkDescriptorPool descpool;
	VkQueryPool queries;
	VkBuffer params, nearestbuf, shot;
	vk_poolmem_t paramsmem, nearestmem, shotmem;
	qbyte *paramsptr, *shotptr;
	size_t paramsstep;
	vk_image_t tileimage;
	uint32_t tilesw, tilesh;
	struct
	{
		VkCommandBuffer cbuf;
		VkDescriptorSet desc;
		VkSemaphore acquired;
		uint64_t value;		//vklw2.sem's when it is done
		double look;		//when its mouse was read
		qboolean timed;
	} slot[VKLW2_SLOTS];

	//presenter thread
	struct vklw2set_s *front;
	qboolean tilesvalid;	//of the front set
	volatile int dead;		//the swapchain is out of date: the main thread makes the next one
} vklw2 = {.family = -1};

static void VKLW2_QueueLock(void)
{
	if (vklw2.qlock)
		Sys_LockMutex(vklw2.qlock);
}
static void VKLW2_QueueUnlock(void)
{
	if (vklw2.qlock)
		Sys_UnlockMutex(vklw2.qlock);
}
//vkDeviceWaitIdle for everybody: it may not run beside the presenter's submits
void VK_WaitIdle(void)
{
	VKLW2_QueueLock();
	vkDeviceWaitIdle(vk.device);
	VKLW2_QueueUnlock();
}

static double VK_PipelineHud_GPUToCPU(uint64_t ticks);
//vk_backend.c: a set's colour images are drawn on one queue family and read on the other
void VK_LateWarp2_Share(VkImageCreateInfo *info)
{
	static uint32_t families[2];
	if (vklw2.family < 0)
		return;
	families[0] = vk.queuefam[0];
	families[1] = vklw2.family;
	info->sharingMode = VK_SHARING_MODE_CONCURRENT;
	info->queueFamilyIndexCount = 2;
	info->pQueueFamilyIndices = families;
}

/*---- the presenter thread ----*/
static void VKLW2_Barrier(VkCommandBuffer cbuf, VkImage image, VkPipelineStageFlags from, VkAccessFlags fromaccess, VkImageLayout old,
	VkPipelineStageFlags to, VkAccessFlags toaccess, VkImageLayout layout)
{
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = fromaccess;
	b.dstAccessMask = toaccess;
	b.oldLayout = old;
	b.newLayout = layout;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	vkCmdPipelineBarrier(cbuf, from, to, 0, 0, NULL, 0, NULL, 1, &b);
}
static qboolean VKLW2_Passed(VkSemaphore sem, uint64_t value)
{
	uint64_t now = 0;
	return vklw2.CounterValue(vk.device, sem, &now) == VK_SUCCESS && now >= value;
}
static qboolean VKLW2_WaitFor(uint64_t value, double seconds)
{
	VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
	if (!value || VKLW2_Passed(vklw2.sem, value))
		return true;
	wait.semaphoreCount = 1;
	wait.pSemaphores = &vklw2.sem;
	wait.pValues = &value;
	return vklat.WaitSemaphores(vk.device, &wait, (uint64_t)(seconds * 1e9)) == VK_SUCCESS;
}

//the newest set the card has finished drawing becomes the one shown; older ones go back to the main thread
static qboolean VKLW2_Take(void)
{
	struct vklw2set_s *best = NULL;
	uint64_t drawn = 0;
	int i;
	vklw2.CounterValue(vk.device, vklat.gpu, &drawn);
	Sys_LockMutex(lw2.lock);
	LW2_TakeStats();
	for (i = 0; i < VKLW2_SETS; i++)
	{
		struct vklw2set_s *s = &vklw2.set[i];
		if (s->state == LW2SET_PUBLISHED && s->drawn <= drawn && (!best || (int)(s->seq - best->seq) > 0))
			best = s;
	}
	if (best)
	{
		for (i = 0; i < VKLW2_SETS; i++)
			if (vklw2.set[i].state == LW2SET_PUBLISHED && (int)(best->seq - vklw2.set[i].seq) > 0)
				vklw2.set[i].state = LW2SET_FREE;
		if (vklw2.front)
			vklw2.front->state = LW2SET_FREE;
		best->state = LW2SET_FRONT;
		vklw2.front = best;
		vklw2.tilesvalid = false;
		lw2.stats.taken++;
	}
	Sys_UnlockMutex(lw2.lock);
	return best != NULL;
}

//where the picture is seen from now: the counts and the time since this frame read its input
static void VKLW2_Params(const struct vklw2set_s *s, struct vklw2params_s *p, double now, qboolean follow)
{
	const latewarp_snap_t *sn = &s->snap;
	const qboolean scene = sn->scene && s->scene.colour.view, depth = scene && s->hasdepth;
	float H[9] = {1,0,0, 0,1,0, 0,0,1}, dpitch = 0, dyaw = 0, mag, len;
	int r, c;
	memset(p, 0, sizeof(*p));
	if (scene && sn->warp)
	{	//turned as IN_MoveMouse will turn them
		mag = LW2_Look(sn, lw2.total, s->counts, &dpitch, &dyaw);
		if (mag > 0 && !LateWarp_Homography(sn->proj, sn->view, sn->angles, dpitch, dyaw, H))
			dpitch = dyaw = mag = 0;
		if (mag > 0)
			LW2_CountTurn(H, s->crop, mag);
	}
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			p->warp[c*4 + r] = H[r*3 + c];
	p->warp[15] = 1;
	if (depth && sn->pos && follow)
	{	//Patch 1937: the eye carried on by the velocity it had. Relative to the drawn eye, so far from the origin floats still do.
		vec3_t move, angles;
		len = LW2_Move(sn, now - s->framewall, move);
		VectorSet(angles, sn->angles[PITCH] + dpitch, sn->angles[YAW] + fmodf(dyaw, 360), sn->angles[ROLL]);
		if (len > 0 && LateWarp_Reprojection(sn->proj, angles, move, -dpitch, -dyaw, vec3_origin, p->back))
		{
			p->flags[2] = 1;
			lw2.stats.moved++;
			lw2.stats.summove += len;
			if (len > lw2.stats.maxmove)
				lw2.stats.maxmove = len;
		}
	}
	p->crop[0] = s->crop[0];
	p->crop[1] = s->crop[1];
	p->crop[2] = depth ? sn->vmdepth : 0;
	p->size[0] = vklw2.width;
	p->size[1] = vklw2.height;
	p->size[2] = vklw2.tilesw;
	p->size[3] = vklw2.tilesh;
	p->flags[0] = scene;
	p->flags[1] = depth && sn->viewmodel;
	p->flags[3] = vklw2.srgb;
}

static void VKLW2_Record(int slotnum, uint32_t image, const struct vklw2set_s *s, qboolean tiles, qboolean shot)
{
	const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkCommandBuffer cbuf = vklw2.slot[slotnum].cbuf;
	VkDescriptorSet desc = vklw2.slot[slotnum].desc;
	VkWriteDescriptorSet w[7];
	VkDescriptorImageInfo img[5];
	VkDescriptorBufferInfo buf[2];
	const qboolean scene = s->snap.scene && s->scene.colour.view;
	int i;

	//what a set lacks reads as its HUD layer; the flags keep the shader from looking
	img[0] = (VkDescriptorImageInfo){vklw2.linear, scene ? s->scene.colour.view : s->hud.colour.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	img[1] = (scene && s->hasdepth) ? (VkDescriptorImageInfo){vklw2.nearest, s->depth.view, s->depth.layout} :
		(VkDescriptorImageInfo){vklw2.nearest, s->hud.colour.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	img[2] = (VkDescriptorImageInfo){vklw2.linear, s->hud.colour.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	img[3] = (VkDescriptorImageInfo){VK_NULL_HANDLE, vklw2.view[image], VK_IMAGE_LAYOUT_GENERAL};
	img[4] = (VkDescriptorImageInfo){VK_NULL_HANDLE, vklw2.tileimage.view, VK_IMAGE_LAYOUT_GENERAL};
	buf[0] = (VkDescriptorBufferInfo){vklw2.nearestbuf, 0, VK_WHOLE_SIZE};
	buf[1] = (VkDescriptorBufferInfo){vklw2.params, slotnum * vklw2.paramsstep, sizeof(struct vklw2params_s)};
	for (i = 0; i < 7; i++)
	{
		w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		w[i].dstSet = desc;
		w[i].dstBinding = i;
		w[i].descriptorCount = 1;
		w[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i < 5 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE :
			i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		if (i < 5)
			w[i].pImageInfo = &img[i];
		else
			w[i].pBufferInfo = &buf[i-5];
	}
	vkUpdateDescriptorSets(vk.device, 7, w, 0, NULL);

	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	if (vklw2.queries)
	{
		vkCmdResetQueryPool(cbuf, vklw2.queries, slotnum*2, 2);
		vkCmdWriteTimestamp(cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vklw2.queries, slotnum*2);
	}
	vkCmdBindDescriptorSets(cbuf, VK_PIPELINE_BIND_POINT_COMPUTE, vklw2.layout, 0, 1, &desc, 0, NULL);
	//FTESurf Patch 2843: both dispatches are bound to both images, so both have their layout before the first
	VKLW2_Barrier(cbuf, vklw2.image[image], compute, 0, VK_IMAGE_LAYOUT_UNDEFINED, compute, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL);
	VKLW2_Barrier(cbuf, vklw2.tileimage.image, compute, 0, VK_IMAGE_LAYOUT_UNDEFINED, compute, VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL);
	if (tiles)
	{
		VkMemoryBarrier mem = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		const float one = 1;
		uint32_t bits;
		memcpy(&bits, &one, sizeof(bits));
		mem.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;	//an earlier present may still read them
		mem.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier(cbuf, compute, VK_PIPELINE_STAGE_TRANSFER_BIT | compute, 0, 1, &mem, 0, NULL, 0, NULL);
		vklw2.CmdFillBuffer(cbuf, vklw2.nearestbuf, 0, VK_WHOLE_SIZE, bits);
		mem.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		mem.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, compute, 0, 1, &mem, 0, NULL, 0, NULL);
		vkCmdBindPipeline(cbuf, VK_PIPELINE_BIND_POINT_COMPUTE, vklw2.tiles);
		vklw2.CmdDispatch(cbuf, (vklw2.tilesw + 7) / 8, (vklw2.tilesh + 7) / 8, 1);
		mem.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		mem.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cbuf, compute, compute, 0, 1, &mem, 0, NULL, 0, NULL);
	}
	vkCmdBindPipeline(cbuf, VK_PIPELINE_BIND_POINT_COMPUTE, vklw2.picture);
	vklw2.CmdDispatch(cbuf, (vklw2.width + 7) / 8, (vklw2.height + 7) / 8, 1);
	if (shot)
	{
		VkBufferImageCopy region = {0};
		region.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.imageExtent = (VkExtent3D){vklw2.width, vklw2.height, 1};
		VKLW2_Barrier(cbuf, vklw2.image[image], compute, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vkCmdCopyImageToBuffer(cbuf, vklw2.image[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vklw2.shot, 1, &region);
		VKLW2_Barrier(cbuf, vklw2.image[image], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}
	else
		VKLW2_Barrier(cbuf, vklw2.image[image], compute, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	if (vklw2.queries)
		vkCmdWriteTimestamp(cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vklw2.queries, slotnum*2 + 1);
	vkEndCommandBuffer(cbuf);
}

//a slot's last present is done on the card: how long the turn took, and how old the mouse was then
static void VKLW2_Timed(int slotnum)
{
	uint64_t t[2];
	if (!vklw2.slot[slotnum].timed)
		return;
	vklw2.slot[slotnum].timed = false;
	if (vkGetQueryPoolResults(vk.device, vklw2.queries, slotnum*2, 2, sizeof(t), t, sizeof(t[0]), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || t[1] < t[0])
		return;
	lw2.stats.gpus++;
	lw2.stats.sumgpu += (t[1] - t[0]) * (double)vk.limits.timestampPeriod / 1e9;
	{	//with r_pipelinehud on, the card's clock is known
		double drawn = VK_PipelineHud_GPUToCPU(t[1]) - vklw2.slot[slotnum].look;
		if (drawn > 0 && drawn < 1)
		{
			lw2.stats.drawn++;
			lw2.stats.sumdrawn += drawn;
			lw2.stats.maxdrawn = max(lw2.stats.maxdrawn, drawn);
		}
	}
}
static void VKLW2_TakeShot(uint64_t value)
{
	unsigned char *buf;
	const qbyte *in = vklw2.shotptr;
	size_t i, n = (size_t)vklw2.width * vklw2.height;
	const qboolean bgr = vklw2.format == VK_FORMAT_B8G8R8A8_UNORM;
	if (!VKLW2_WaitFor(value, 1))
		return;
	buf = BZ_Malloc(n * 4);
	for (i = 0; i < n; i++, in += 4)
	{
		if (vklw2.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || vklw2.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)
		{
			const uint32_t v = *(const uint32_t*)in;
			const qboolean rlow = vklw2.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
			buf[i*4+0] = ((v >> (rlow?0:20)) & 1023) >> 2;
			buf[i*4+1] = ((v >> 10) & 1023) >> 2;
			buf[i*4+2] = ((v >> (rlow?20:0)) & 1023) >> 2;
		}
		else
		{
			buf[i*4+0] = in[bgr?2:0];
			buf[i*4+1] = in[1];
			buf[i*4+2] = in[bgr?0:2];
		}
		buf[i*4+3] = 255;
	}
	lw2.shotw = vklw2.width;
	lw2.shoth = vklw2.height;
	lw2.shotstride = vklw2.width * 4;
	lw2.shotreq = 0;
	__atomic_store_n(&lw2.shotbuf, buf, __ATOMIC_RELEASE);
}
static void VKLW2_Dead(VkResult err, const char *where)
{
	if (err != VK_ERROR_OUT_OF_DATE_KHR && err != VK_SUBOPTIMAL_KHR)
		Sys_Printf("r_latewarp 2: %s: %s\n", where, VK_VKErrorToString(err));
	if (err == VK_ERROR_DEVICE_LOST || err == VK_ERROR_SURFACE_LOST_KHR)
		VK_DeviceLost(where, err);
	__atomic_store_n(&vklw2.dead, 1, __ATOMIC_RELEASE);
	vk.neednewswapchain = true;	//the main thread's next refresh stops this thread and makes another
}

static int VKLW2_Thread(void *arg)
{
	double lastdraw = -1, lastswap = -1, prepcost = 0.0001;
	(void)arg;
	LW2_ThreadBegin();
	__atomic_store_n(&lw2.state, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
	{
		struct vklw2params_s params;
		VkTimelineSemaphoreSubmitInfo timeline = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
		VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
		VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
		const VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT};
		VkSemaphore waits[2], signals[2];
		uint64_t waitvalues[2], values[2];
		const int slot = vklw2.value % VKLW2_SLOTS;
		struct vklw2set_s *s;
		qboolean callback, tiles, shot;
		uint32_t image;
		VkResult err;
		double start, now;

		if (lastswap >= 0)
			LW2_WaitForCap(lastswap, prepcost + 0.000005);
		start = Sys_DoubleTime();
		if (__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
			break;
		WL_PresenterPumpInput();
		LW2_FlushCarry();
		if (vklw2.dead || vk.devicelost)
		{	//the main thread is about to replace the swapchain; the mouse goes on meanwhile
			WL_PresenterWaitInput(0.002);
			continue;
		}
		if (!vklw2.front && !VKLW2_Take())
		{	//no picture yet: the window keeps showing what it last did
			WL_PresenterWaitInput(0.0002);
			continue;
		}
		if (!VKLW2_WaitFor(vklw2.slot[slot].value, 0.01))
			continue;
		VKLW2_Timed(slot);
		err = vkAcquireNextImageKHR(vk.device, vklw2.swapchain, 10000000, vklw2.slot[slot].acquired, VK_NULL_HANDLE, &image);
		if (err == VK_TIMEOUT || err == VK_NOT_READY)
			continue;
		if (err != VK_SUCCESS && err != VK_SUBOPTIMAL_KHR)
		{
			VKLW2_Dead(err, "vkAcquireNextImageKHR");
			continue;
		}
		VKLW2_Take();
		s = vklw2.front;
		tiles = !vklw2.tilesvalid && s->snap.scene && s->snap.pos && s->hasdepth;
		shot = lw2.shotreq && vklw2.shot && !__atomic_load_n(&lw2.shotbuf, __ATOMIC_ACQUIRE);
		VKLW2_Record(slot, image, s, tiles, shot);
		vklw2.tilesvalid |= tiles;
		now = Sys_DoubleTime();
		prepcost += 0.125 * (bound(0.0, now - start, 0.0005) - prepcost);

		//everything is ready: the mouse is read as the last thing before the card is told to draw
		if (lastswap >= 0)
			LW2_WaitForCap(lastswap, 0.000015);
		WL_PresenterPumpInput();
		now = Sys_DoubleTime();
		if (s->snap.spin && s->snap.warp && s->snap.yawpercount && lastdraw >= 0)
			LW2_ForwardSynth(s->snap.spin * (now - lastdraw) / s->snap.yawpercount, 0);	//r_latewarp_debugspin
		lastdraw = now;
		VKLW2_Params(s, &params, now, vklw2.tilesvalid);
		memcpy(vklw2.paramsptr + slot * vklw2.paramsstep, &params, sizeof(params));

		vklw2.slot[slot].value = s->read = ++vklw2.value;
		vklw2.slot[slot].look = now;
		vklw2.slot[slot].timed = vklw2.queries != VK_NULL_HANDLE;
		signals[0] = vklw2.sem;
		signals[1] = vklw2.presentsem[image];
		values[0] = vklw2.value;
		values[1] = 0;	//a binary semaphore's is not read
		waits[0] = vklw2.slot[slot].acquired;
		waits[1] = vklat.gpu;	//has passed (VKLW2_Take); waiting for it is what makes the pictures visible to this queue
		waitvalues[0] = 0;
		waitvalues[1] = s->drawn;
		timeline.waitSemaphoreValueCount = 2;
		timeline.pWaitSemaphoreValues = waitvalues;
		timeline.signalSemaphoreValueCount = 2;
		timeline.pSignalSemaphoreValues = values;
		submit.pNext = &timeline;
		submit.waitSemaphoreCount = 2;
		submit.pWaitSemaphores = waits;
		submit.pWaitDstStageMask = stages;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &vklw2.slot[slot].cbuf;
		submit.signalSemaphoreCount = 2;
		submit.pSignalSemaphores = signals;
		present.waitSemaphoreCount = 1;
		present.pWaitSemaphores = &vklw2.presentsem[image];
		present.swapchainCount = 1;
		present.pSwapchains = &vklw2.swapchain;
		present.pImageIndices = &image;
		callback = LW2_Callback();	//not with adaptive sync: its deadline alone paces
		if (callback)
			WL_PresenterFrameRequest();
		VKLW2_QueueLock();
		err = vkQueueSubmit(vklw2.queue, 1, &submit, VK_NULL_HANDLE);
		if (err == VK_SUCCESS)
			err = vkQueuePresentKHR(vklw2.present, &present);
		VKLW2_QueueUnlock();
		LW2_CountPresent(now, &lastswap);
		if (err != VK_SUCCESS)
		{
			VKLW2_Dead(err, "vkQueuePresentKHR");
			continue;
		}
		if (shot)
			VKLW2_TakeShot(vklw2.value);
		if (callback)	//forwarding mouse reports as they arrive; a hidden surface gets ~10 presents a second
			WL_PresenterFrameWait(0.1, &lw2.quit);
	}
	__atomic_store_n(&lw2.state, 2, __ATOMIC_RELEASE);
	return 0;
}

/*---- main thread ----*/
static qboolean VKLW2_Buffer(size_t size, VkBufferUsageFlags usage, VkBuffer *buf, vk_poolmem_t *mem, qbyte **ptr)
{
	VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	info.size = size;
	info.usage = usage;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(vk.device, &info, vkallocationcb, buf) != VK_SUCCESS)
		return false;
	vkGetBufferMemoryRequirements(vk.device, *buf, &req);
	alloc.allocationSize = req.size;
	alloc.memoryTypeIndex = ~0u;
	if (ptr && (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT))	//read back: cached
		alloc.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
	if (alloc.memoryTypeIndex == ~0u)
		alloc.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, ptr ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (alloc.memoryTypeIndex == ~0u || vkAllocateMemory(vk.device, &alloc, vkallocationcb, &mem->memory) != VK_SUCCESS)
		return false;
	return vkBindBufferMemory(vk.device, *buf, mem->memory, 0) == VK_SUCCESS &&
		(!ptr || vkMapMemory(vk.device, mem->memory, 0, VK_WHOLE_SIZE, 0, (void**)ptr) == VK_SUCCESS);
}
static void VKLW2_FreeBuffer(VkBuffer *buf, vk_poolmem_t *mem)
{
	if (*buf)
		vkDestroyBuffer(vk.device, *buf, vkallocationcb);
	*buf = VK_NULL_HANDLE;
	VK_ReleasePoolMemory(mem);
}
static qboolean VKLW2_Image(vk_image_t *img, uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, qboolean shared)
{
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	const uint32_t families[2] = {vk.queuefam[0], vklw2.family};
	memset(img, 0, sizeof(*img));
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent = (VkExtent3D){w, h, 1};
	ici.mipLevels = ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = usage;
	ici.sharingMode = shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
	ici.queueFamilyIndexCount = shared ? 2 : 0;
	ici.pQueueFamilyIndices = families;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(vk.device, &ici, vkallocationcb, &img->image) != VK_SUCCESS)
	{
		img->image = VK_NULL_HANDLE;
		return false;
	}
	ivci.image = img->image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = format;
	ivci.subresourceRange = (VkImageSubresourceRange){aspect, 0, 1, 0, 1};
	if (!VK_AllocateBindImageMemory(img, true) || vkCreateImageView(vk.device, &ivci, vkallocationcb, &img->view) != VK_SUCCESS)
	{
		img->view = VK_NULL_HANDLE;
		VK_DestroyVkTexture(img);
		memset(img, 0, sizeof(*img));
		return false;
	}
	img->vkformat = format;
	img->usage = usage;
	img->width = w;
	img->height = h;
	img->layers = img->mipcount = 1;
	img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
	return true;
}

/*Before the device is made: a compute queue beside the renderer's, and a queue that may present to this window. NVIDIA's
  compute queues cannot present on Wayland, so there the hand-over goes through a second graphics queue.*/
static void VKLW2_ChooseQueues(const VkQueueFamilyProperties *props, uint32_t count, qboolean storage)
{
	uint32_t i;
	vklw2.family = -1;
	if (!storage || !vk.khr_swapchain || vk.apiversion < VK_API_VERSION_1_2 || vk.queuefam[0] != vk.queuefam[1] || vk.dopresent != VK_DoPresent || !WL_PresenterUsable())
		return;
	for (i = 0; i < count; i++)
	{
		VkBool32 present = false;
		if (!(props[i].queueFlags & VK_QUEUE_COMPUTE_BIT) || (props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !props[i].queueCount)
			continue;
		if (vkGetPhysicalDeviceSurfaceSupportKHR(vk.gpu, i, vk.surface, &present) != VK_SUCCESS)
			present = false;
		if (!present && props[vk.queuefam[0]].queueCount < 2)
			continue;
		vklw2.family = i;
		vklw2.presentfamily = present ? i : vk.queuefam[0];
		if (present)
			break;
	}
}
//once a device: may r_latewarp 2 run its presenter here? The queues were made for it (VK_Init)
static void VKLW2_InitDevice(void)
{
	if (vklw2.family < 0)
		return;
	vklw2.CounterValue = (PFN_vkGetSemaphoreCounterValue)vkGetDeviceProcAddr(vk.device, "vkGetSemaphoreCounterValue");
	vklw2.CreateComputePipelines = (PFN_vkCreateComputePipelines)vkGetDeviceProcAddr(vk.device, "vkCreateComputePipelines");
	vklw2.CmdDispatch = (PFN_vkCmdDispatch)vkGetDeviceProcAddr(vk.device, "vkCmdDispatch");
	vklw2.CmdFillBuffer = (PFN_vkCmdFillBuffer)vkGetDeviceProcAddr(vk.device, "vkCmdFillBuffer");
	vkGetDeviceQueue(vk.device, vklw2.family, 0, &vklw2.queue);
	if (vklw2.presentfamily == (uint32_t)vklw2.family)
		vklw2.present = vklw2.queue;
	else
		vkGetDeviceQueue(vk.device, vklw2.presentfamily, 1, &vklw2.present);
	vklw2.qlock = Sys_CreateMutex();
	vklw2.supported = vklat.gpu && vklw2.CounterValue && vklw2.CreateComputePipelines && vklw2.CmdDispatch && vklw2.CmdFillBuffer &&
		vklw2.queue && vklw2.present && vklw2.qlock;
}
static const char *VKLW2_WhyNot(void)	//NULL: it can run
{
	if (!WL_PresenterWindow())
		return "it needs Wayland";
	if (vklw2.family < 0)
		return "this graphics card or driver has no compute queue of its own";
	if (!vklw2.supported)
		return "this graphics driver lacks what it needs";
	if (vksmooth.loaded)
		return "NVIDIA Smooth Motion shows the frames itself";
	if (vkhdr.on)
		return "the window is in HDR";	//FTESurf Patch 3012: the presenter's compute shaders write a normal picture
	if (vid.vr || !vk.khr_swapchain || (vk.dopresent != VK_DoPresent && !lw2.engaged))
		return "something else presents the frames";
	if (!WL_PresenterUsable())
		return "the window draws its own title bar (full screen has none)";
	return NULL;
}

//the pipelines, samplers and layouts: made at the first engagement, kept until the device goes
static qboolean VKLW2_Pipelines(void)
{
	VkDescriptorSetLayoutBinding bind[7];
	VkDescriptorSetLayoutCreateInfo dsl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	int i;
	for (i = 0; i < countof(bind); i++)
		bind[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i < 5 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE :
			i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
	dsl.bindingCount = countof(bind);
	dsl.pBindings = bind;
	if (!vklw2.setlayout && vkCreateDescriptorSetLayout(vk.device, &dsl, vkallocationcb, &vklw2.setlayout) != VK_SUCCESS)
		return false;
	pl.setLayoutCount = 1;
	pl.pSetLayouts = &vklw2.setlayout;
	if (!vklw2.layout && vkCreatePipelineLayout(vk.device, &pl, vkallocationcb, &vklw2.layout) != VK_SUCCESS)
		return false;
	si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	si.maxAnisotropy = 1;
	if (!vklw2.nearest && vkCreateSampler(vk.device, &si, vkallocationcb, &vklw2.nearest) != VK_SUCCESS)
		return false;
	si.minFilter = si.magFilter = VK_FILTER_LINEAR;
	if (!vklw2.linear && vkCreateSampler(vk.device, &si, vkallocationcb, &vklw2.linear) != VK_SUCCESS)
		return false;
	return true;
}
static int VKLW2_MakePipelines(void *cache)
{
	const VkSpecializationMapEntry entry = {0, 0, sizeof(int)};
	VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	VkShaderModule module;
	qboolean ok = true;
	int i;
	smi.codeSize = sizeof(vklw2_spv);
	smi.pCode = vklw2_spv;
	if (vkCreateShaderModule(vk.device, &smi, vkallocationcb, &module) != VK_SUCCESS)
		module = VK_NULL_HANDLE, ok = false;
	for (i = 0; i < 2 && ok; i++)
	{
		const VkSpecializationInfo spec = {1, &entry, sizeof(i), &i};
		VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
		VkPipeline *out = i ? &vklw2.picture : &vklw2.tiles;
		cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpi.stage.module = module;
		cpi.stage.pName = "main";
		cpi.stage.pSpecializationInfo = &spec;
		cpi.layout = vklw2.layout;
		if (!*out && vklw2.CreateComputePipelines(vk.device, *(VkPipelineCache*)cache, 1, &cpi, vkallocationcb, out) != VK_SUCCESS)
		{
			*out = VK_NULL_HANDLE;
			ok = false;
		}
	}
	if (module)
		vkDestroyShaderModule(vk.device, module, vkallocationcb);
	__atomic_store_n(&vklw2.makerdone, ok ? 1 : 2, __ATOMIC_RELEASE);
	return 0;
}
static void VKLW2_JoinMaker(void)
{
	if (!vklw2.maker)
		return;
	Sys_WaitOnThread(vklw2.maker);
	vklw2.maker = NULL;
	if (vklw2.makercache)
	{
		VK_PipelineCacheLock(true);	//FTESurf Patch 2930
		if (vk.pipelinecache)
			vkMergePipelineCaches(vk.device, vk.pipelinecache, 1, &vklw2.makercache);	//into vulkan.pcache, for the next start
		VK_PipelineCacheLock(false);
		vkDestroyPipelineCache(vk.device, vklw2.makercache, vkallocationcb);
		vklw2.makercache = VK_NULL_HANDLE;
	}
	vklw2.made = vklw2.makerdone == 1 ? VKLW2_MADE : VKLW2_UNMAKEABLE;
}
//main thread, each refresh r_latewarp 2 is asked for: whether the presenter's shaders are there
static qboolean VKLW2_ShadersReady(void)
{
	if (vklw2.made == VKLW2_NOTMADE)
	{	//with a cache of its own, as VKBE_WarmStart's threads: the shared one would hold up the renderer's
		VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		size_t size = 0;
		void *seed = NULL;
		vklw2.made = VKLW2_UNMAKEABLE;
		if (!VKLW2_Pipelines())
			return false;
		if (vk.pipelinecache && vkGetPipelineCacheData(vk.device, vk.pipelinecache, &size, NULL) == VK_SUCCESS && size &&
			(seed = BZF_Malloc(size)) && vkGetPipelineCacheData(vk.device, vk.pipelinecache, &size, seed) == VK_SUCCESS)
		{
			pci.initialDataSize = size;
			pci.pInitialData = seed;
		}
		if (vkCreatePipelineCache(vk.device, &pci, vkallocationcb, &vklw2.makercache) != VK_SUCCESS)
			vklw2.makercache = VK_NULL_HANDLE;
		BZ_Free(seed);
		vklw2.makerdone = 0;
		vklw2.maker = Sys_CreateThread("vklw2shaders", VKLW2_MakePipelines, &vklw2.makercache, THREADP_NORMAL, 4*1024*1024);
		if (vklw2.maker)
			vklw2.made = VKLW2_MAKING;
	}
	if (vklw2.made == VKLW2_MAKING && __atomic_load_n(&vklw2.makerdone, __ATOMIC_ACQUIRE))
	{
		VKLW2_JoinMaker();
		if (vklw2.made == VKLW2_UNMAKEABLE)
			Con_Printf(CON_WARNING "r_latewarp 2: the driver could not compile the presenter's shaders; r_latewarp 1 instead\n");
	}
	return vklw2.made == VKLW2_MADE;
}

/*---- the view in pieces ----
  Where to cut follows from the times of the newest view the card has finished: pieces of equal time, however unevenly the
  batches cost.*/
static void VKLW2_PlanCuts(struct vklw2set_s *s)
{
	uint64_t t[VKLW2_CUTS + 2];
	double at[VKLW2_CUTS + 2], total;
	const unsigned int marks = s->cuts + 2, base = (s - vklw2.set) * (VKLW2_CUTS + 2);
	unsigned int i, k, pieces, last = 0;
	if (!s->cuttimed || !vklw2.cutqueries || vkGetQueryPoolResults(vk.device, vklw2.cutqueries, base, marks, sizeof(t), t, sizeof(*t),
			VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
		return;
	s->cuttimed = false;
	for (i = 0; i < marks; i++)
	{
		uint64_t delta = t[i] - t[0];
		if (vk.timestampbits < 64)
			delta &= (1ULL << vk.timestampbits) - 1;
		at[i] = delta * (double)vk.limits.timestampPeriod * 1e-9;
	}
	total = at[marks - 1];
	vklw2.numplan = 0;
	if (total <= 0 || total > 1)
		return;
	lw2.stats.views++;
	lw2.stats.sumview += total;
	lw2.stats.pieces += s->cuts + 1;
	for (i = 1; i < marks; i++)
		lw2.stats.maxpiece = max(lw2.stats.maxpiece, at[i] - at[i - 1]);
	pieces = vk_latewarp_split.ival > 0 ? bound(1, (int)ceil(total / VKLW2_PIECE), VKLW2_CUTS + 1) : 1;
	for (k = 1, i = 1; k < pieces; k++)
	{
		const double want = total * k / pieces;
		double from, to;
		while (i < marks - 1 && at[i] < want)
			i++;
		from = i > 1 ? s->cutat[i - 2] : 0;
		to = i <= s->cuts ? s->cutat[i - 1] : s->batches;
		if (at[i] > at[i - 1])
			from += (to - from) * (want - at[i - 1]) / (at[i] - at[i - 1]);
		if ((unsigned int)(from + 0.5) > last && (unsigned int)(from + 0.5) < s->batches)
			vklw2.plan[vklw2.numplan++] = last = from + 0.5;
	}
}
//this frame's times are taken afresh. In a command buffer of its own: the window's goes to the card last
static void VKLW2_BeginCuts(struct vklw2set_s *s)
{
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkCommandBuffer cbuf;
	s->cuts = s->batches = 0;
	s->cuttimed = false;
	vklw2.inview = vklw2.viewdone = false;
	if (!vklw2.cutqueries)
		return;
	cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	vkCmdResetQueryPool(cbuf, vklw2.cutqueries, (s - vklw2.set) * (VKLW2_CUTS + 2), VKLW2_CUTS + 2);
	vkEndCommandBuffer(cbuf);
	VK_Submit_Work(cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
}
static void VKLW2_CutTime(unsigned int mark)
{
	vkCmdWriteTimestamp(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vklw2.cutqueries,
		(vklw2.back - vklw2.set) * (VKLW2_CUTS + 2) + mark);
}
//vk_backend.c: the main view's batches start. False: this view is not to be cut (no presenter, or a second view)
qboolean VK_LateWarp2_ViewBegin(void)
{
	if (!lw2.engaged || !vklw2.back || !vklw2.cutqueries || vklw2.viewdone || vk.rendertarg == vk.window)
		return false;
	vklw2.viewdone = vklw2.inview = true;
	vklw2.batch = 0;
	VKLW2_CutTime(0);
	return true;
}
//one more batch is recorded: whether to send the card what there is
qboolean VK_LateWarp2_Cut(void)
{
	struct vklw2set_s *s = vklw2.back;
	if (!vklw2.inview || !s)
		return false;
	vklw2.batch++;
	if (s->cuts >= vklw2.numplan || vklw2.batch < vklw2.plan[s->cuts])
		return false;
	s->cutat[s->cuts++] = vklw2.batch;
	VKLW2_CutTime(s->cuts);
	return true;
}
void VK_LateWarp2_ViewEnd(void)
{
	struct vklw2set_s *s = vklw2.back;
	if (!vklw2.inview || !s)
		return;
	vklw2.inview = false;
	s->batches = vklw2.batch;
	VKLW2_CutTime(s->cuts + 1);
	s->cuttimed = s->batches > s->cuts;
}

/*The main thread's next set becomes the window: called as a frame starts drawing. NULL: no presenter. A free set, or else the
  oldest one published (never shown: a newer one is as good as done, see VK_LowLatency_Wait's limit).*/
static struct vklw2set_s *VKLW2_Back(void)
{
	struct vklw2set_s *best = vklw2.back;
	int i;
	if (!lw2.engaged)
		return NULL;
	if (!best)
	{
		Sys_LockMutex(lw2.lock);
		for (i = 0; i < VKLW2_SETS; i++)
			if (vklw2.set[i].state == LW2SET_FREE && (!best || vklw2.set[i].read < best->read))
				best = &vklw2.set[i];
		if (!best)
			for (i = 0; i < VKLW2_SETS; i++)
				if (vklw2.set[i].state == LW2SET_PUBLISHED && (!best || (int)(best->seq - vklw2.set[i].seq) > 0))
					best = &vklw2.set[i];
		best->state = LW2SET_BACK;
		Sys_UnlockMutex(lw2.lock);
		VKLW2_WaitFor(best->read, 0.1);
		vklw2.back = best;
		VKLW2_PlanCuts(best);
	}
	VKLW2_BeginCuts(best);
	memset(&best->snap, 0, sizeof(best->snap));
	best->hasdepth = false;
	best->crop[0] = best->crop[1] = 1;
	best->hud.shared = best->scene.shared = true;
	return best;
}
/*The main view's depth, copied for the presenter: the next frame draws over the original while this one is still shown.
  No larger than the window: under r_renderscale 4 four full copies would fill 500 MB, and take the card long to read.*/
static void VKLW2_KeepDepth(VkImage src, VkImageLayout old, VkFormat format, uint32_t width, uint32_t height)
{
	struct vklw2set_s *s = vklw2.back;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	const qboolean depth = format != VK_FORMAT_R32_SFLOAT;	//under vid_multisample: its first sample, drawn into a colour image
	const VkImageAspectFlags aspect = depth ? VKBE_DepthAspect() : VK_IMAGE_ASPECT_COLOR_BIT;
	const VkPipelineStageFlags from = depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT :
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	const VkAccessFlags fromaccess = depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT :
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
	uint32_t w = min(width, vklw2.width), h = min(height, vklw2.height);
	VkCommandBuffer cbuf;
	if (!s || !src || old == VK_IMAGE_LAYOUT_UNDEFINED)
		return;
	if (w != width || h != height)
	{
		VkFormatProperties props;
		vkGetPhysicalDeviceFormatProperties(vk.gpu, format, &props);
		if (~props.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT))
			w = width, h = height;
	}
	if (!s->depth.image || s->depth.vkformat != format || s->depth.width != w || s->depth.height != h)
	{	//nobody reads it: this set's presents are done, and an unfinished frame of ours can only have written it
		if (s->depth.image)
			VK_AtFrameEnd(VK_DestroyVkTexture_Delayed, &s->depth, sizeof(s->depth));
		if (!VKLW2_Image(&s->depth, w, h, format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
				depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, true))
			return;
	}
	cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cbuf, &begin);
	set_image_layout(cbuf, src, aspect, old, fromaccess, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	set_image_layout(cbuf, s->depth.image, aspect, VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	if (w != width || h != height)
	{
		VkImageBlit region = {{0}};
		region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
		region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
		region.srcOffsets[1] = (VkOffset3D){width, height, 1};
		region.dstOffsets[1] = (VkOffset3D){w, h, 1};
		vkCmdBlitImage(cbuf, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
	}
	else
	{
		VkImageCopy region = {{0}};
		region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
		region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
		region.extent = (VkExtent3D){w, h, 1};
		vkCmdCopyImage(cbuf, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}
	set_image_layout(cbuf, src, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, old, fromaccess, from);
	s->depth.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	//a copy, never an attachment, so not one of the depth layouts (VUID 01210)
	set_image_layout(cbuf, s->depth.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		s->depth.layout, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vkEndCommandBuffer(cbuf);
	VK_Submit_Work(cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	s->hasdepth = true;
}
//the frame's last submit is queued: from the moment the card has done it, the presenter may show this set
static void VKLW2_Publish(uint64_t frame)
{
	struct vklw2set_s *s = vklw2.back;
	if (!s)
		return;
	s->counts[0] = lw2.framestart[0];
	s->counts[1] = lw2.framestart[1];
	s->framewall = lw2.framestartwall ? lw2.framestartwall : Sys_DoubleTime();
	Sys_LockMutex(lw2.lock);
	s->drawn = frame;
	s->seq = ++vklw2.seq;
	s->state = LW2SET_PUBLISHED;
	Sys_UnlockMutex(lw2.lock);
	vklw2.back = NULL;
	lw2.published++;
	if (lw2.switched)
	{
		lw2.switchtook = Sys_DoubleTime() - lw2.switched;
		lw2.switched = 0;
	}
}
//VK_Submit_DoWork's present while the presenter has the window: the off-screen backbuffer is free for the next frame
static void VKLW2_DoPresent(struct vkframe *theframe)
{
	unsigned int r;
	if (!theframe)
		return;
	r = vk.acquirelast % ACQUIRELIMIT;
	vk.acquirebufferidx[r] = vk.acquirelast % vk.backbuf_count;
	vk.acquiresource[r].returned = 0;
	VK_AcquireAdvance(&vk.acquirelast);
}

static void VKLW2_FreeSwapchain(void)
{
	uint32_t i;
	for (i = 0; i < VKLW2_IMAGES; i++)
	{
		if (vklw2.view[i])
			vkDestroyImageView(vk.device, vklw2.view[i], vkallocationcb);
		if (vklw2.presentsem[i])
			vkDestroySemaphore(vk.device, vklw2.presentsem[i], vkallocationcb);
		vklw2.view[i] = VK_NULL_HANDLE;
		vklw2.presentsem[i] = VK_NULL_HANDLE;
		vklw2.image[i] = VK_NULL_HANDLE;
	}
	for (i = 0; i < VKLW2_SLOTS; i++)
		if (vklw2.slot[i].acquired)
			vkDestroySemaphore(vk.device, vklw2.slot[i].acquired, vkallocationcb);
	memset(vklw2.slot, 0, sizeof(vklw2.slot));
	if (vklw2.sem)
		vkDestroySemaphore(vk.device, vklw2.sem, vkallocationcb);
	if (vklw2.cmdpool)
		vkDestroyCommandPool(vk.device, vklw2.cmdpool, vkallocationcb);
	if (vklw2.descpool)
		vkDestroyDescriptorPool(vk.device, vklw2.descpool, vkallocationcb);
	if (vklw2.queries)
		vkDestroyQueryPool(vk.device, vklw2.queries, vkallocationcb);
	if (vklw2.cutqueries)
		vkDestroyQueryPool(vk.device, vklw2.cutqueries, vkallocationcb);
	vklw2.sem = VK_NULL_HANDLE;
	vklw2.cmdpool = VK_NULL_HANDLE;
	vklw2.descpool = VK_NULL_HANDLE;
	vklw2.queries = vklw2.cutqueries = VK_NULL_HANDLE;
	VKLW2_FreeBuffer(&vklw2.params, &vklw2.paramsmem);
	VKLW2_FreeBuffer(&vklw2.nearestbuf, &vklw2.nearestmem);
	VKLW2_FreeBuffer(&vklw2.shot, &vklw2.shotmem);
	VK_DestroyVkTexture(&vklw2.tileimage);
	memset(&vklw2.tileimage, 0, sizeof(vklw2.tileimage));
	if (vklw2.swapchain)
		vkDestroySwapchainKHR(vk.device, vklw2.swapchain, vkallocationcb);
	vklw2.swapchain = VK_NULL_HANDLE;
	vklw2.numimages = 0;
}
//the window goes back to the renderer. Before anything touches the swapchain, the sets' targets or the device
static void VKLW2_Stop(void)
{
	int i;
	if (lw2.engaged && lw2.backend == LW2_VULKAN)
	{
		LW2_StopThread();
		WL_PresenterInputEnd();	//forwarded reports first, then any still queued, all into the ring
		lw2.engaged = latewarp2_active = false;
		lw2.backend = 0;
		vk.dopresent = VK_DoPresent;
	}
	if (!vk.device || !vklw2.swapchain)
		return;
	vkDeviceWaitIdle(vk.device);
	VKLW2_FreeSwapchain();
	vklw2.back = vklw2.front = NULL;
	for (i = 0; i < VKLW2_SETS; i++)
	{
		vklw2.set[i].state = LW2SET_FREE;
		vklw2.set[i].read = vklw2.set[i].drawn = 0;
		vklw2.set[i].cuttimed = false;
	}
}

static qboolean VKLW2_Wanted(void)
{
	return vklw2.want;
}
/*VK_CreateSwapChain, with the old swapchain gone: the presenter's own. surf is what the surface can do, w and h the window's
  size, colour vk.backbufformat (what the sets are drawn in) and space its colour space.*/
static qboolean VKLW2_CreateSwapchain(const VkSurfaceCapabilitiesKHR *surf, const VkPresentModeKHR *modes, uint32_t nummodes,
	const VkSurfaceFormatKHR *formats, uint32_t numformats, uint32_t w, uint32_t h)
{
	VkSwapchainCreateInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	VkFormat want = vk.backbufformat;
	VkFormatProperties props;
	const uint32_t families[2] = {vklw2.family, vklw2.presentfamily};
	qboolean mailbox = false, immediate = false, found = false;
	VkResult err;
	uint32_t i;

	vklw2.srgb = true;
	switch (want)
	{	//a compute shader cannot write sRGB formats: it converts, and writes the same bits
	case VK_FORMAT_B8G8R8A8_SRGB:			want = VK_FORMAT_B8G8R8A8_UNORM;			break;
	case VK_FORMAT_R8G8B8A8_SRGB:			want = VK_FORMAT_R8G8B8A8_UNORM;			break;
	case VK_FORMAT_A8B8G8R8_SRGB_PACK32:	want = VK_FORMAT_A8B8G8R8_UNORM_PACK32;		break;
	default:								vklw2.srgb = false;							break;
	}
	for (i = 0; i < numformats && !found; i++)
		if (formats[i].format == want)
		{
			info.imageColorSpace = formats[i].colorSpace;
			found = true;
		}
	vkGetPhysicalDeviceFormatProperties(vk.gpu, want, &props);
	for (i = 0; i < nummodes; i++)
	{
		mailbox |= modes[i] == VK_PRESENT_MODE_MAILBOX_KHR;
		immediate |= modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
	}
	if (!found || !(props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || !(surf->supportedUsageFlags & VK_IMAGE_USAGE_STORAGE_BIT) ||
		(!mailbox && !immediate))
	{
		Con_DPrintf("r_latewarp 2: this window takes no pictures from a compute queue (format %i%s, mailbox %i, immediate %i)\n", want, found ? "" : " missing", mailbox, immediate);
		return false;
	}
	info.surface = vk.surface;
	info.minImageCount = max(surf->minImageCount + 1, 4);	//one on screen, one waiting for it, one being made: never blocks
	if (surf->maxImageCount && info.minImageCount > surf->maxImageCount)
		info.minImageCount = surf->maxImageCount;
	info.imageFormat = want;
	info.imageExtent.width = w;
	info.imageExtent.height = h;
	info.imageArrayLayers = 1;
	info.imageUsage = VK_IMAGE_USAGE_STORAGE_BIT | (surf->supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	info.imageSharingMode = families[0] != families[1] ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
	info.queueFamilyIndexCount = families[0] != families[1] ? 2 : 0;
	info.pQueueFamilyIndices = families;
	info.preTransform = surf->currentTransform;
	info.compositeAlpha = (surf->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
		(surf->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) ? VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	info.presentMode = (immediate && (!vk.vsync || !mailbox)) ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR;	//vid_vsync, as the renderer's own
	info.clipped = VK_TRUE;
	err = vkCreateSwapchainKHR(vk.device, &info, vkallocationcb, &vklw2.swapchain);
	if (err != VK_SUCCESS)
	{
		vklw2.swapchain = VK_NULL_HANDLE;
		Con_DPrintf("r_latewarp 2: vkCreateSwapchainKHR: %s\n", VK_VKErrorToString(err));
		return false;
	}
	vklw2.format = want;
	vklw2.width = w;
	vklw2.height = h;
	pipelineinfo.vkpresent = info.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "presenter, immediate (tears)" : "presenter, mailbox (newest picture at each refresh)";
	vkGetSwapchainImagesKHR(vk.device, vklw2.swapchain, &vklw2.numimages, NULL);
	if (vklw2.numimages > VKLW2_IMAGES)
		return false;
	return vkGetSwapchainImagesKHR(vk.device, vklw2.swapchain, &vklw2.numimages, vklw2.image) == VK_SUCCESS;
}
static qboolean VKLW2_CreateResources(void)
{
	VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
	VkSemaphoreCreateInfo tsem = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type}, sem = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
	const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * VKLW2_SLOTS}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * VKLW2_SLOTS},
		{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VKLW2_SLOTS}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VKLW2_SLOTS}};
	const size_t align = max(vk.limits.minUniformBufferOffsetAlignment, 64);
	uint32_t i;

	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	vklw2.value = 0;
	if (vkCreateSemaphore(vk.device, &tsem, vkallocationcb, &vklw2.sem) != VK_SUCCESS)
		return false;
	for (i = 0; i < vklw2.numimages; i++)
	{
		VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		ivci.image = vklw2.image[i];
		ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		ivci.format = vklw2.format;
		ivci.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &vklw2.view[i]) != VK_SUCCESS ||
			vkCreateSemaphore(vk.device, &sem, vkallocationcb, &vklw2.presentsem[i]) != VK_SUCCESS)
			return false;
	}
	cpi.queueFamilyIndex = vklw2.family;
	cpi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	if (vkCreateCommandPool(vk.device, &cpi, vkallocationcb, &vklw2.cmdpool) != VK_SUCCESS)
		return false;
	dpi.maxSets = VKLW2_SLOTS;
	dpi.poolSizeCount = countof(sizes);
	dpi.pPoolSizes = sizes;
	if (vkCreateDescriptorPool(vk.device, &dpi, vkallocationcb, &vklw2.descpool) != VK_SUCCESS)
		return false;
	cai.commandPool = vklw2.cmdpool;
	cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cai.commandBufferCount = 1;
	dai.descriptorPool = vklw2.descpool;
	dai.descriptorSetCount = 1;
	dai.pSetLayouts = &vklw2.setlayout;
	for (i = 0; i < VKLW2_SLOTS; i++)
		if (vkAllocateCommandBuffers(vk.device, &cai, &vklw2.slot[i].cbuf) != VK_SUCCESS ||
			vkAllocateDescriptorSets(vk.device, &dai, &vklw2.slot[i].desc) != VK_SUCCESS ||
			vkCreateSemaphore(vk.device, &sem, vkallocationcb, &vklw2.slot[i].acquired) != VK_SUCCESS)
			return false;
	qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
	qpi.queryCount = 2 * VKLW2_SLOTS;
	if (!vk.timestampbits || vkCreateQueryPool(vk.device, &qpi, vkallocationcb, &vklw2.queries) != VK_SUCCESS)
		vklw2.queries = VK_NULL_HANDLE;	//only figures
	qpi.queryCount = VKLW2_SETS * (VKLW2_CUTS + 2);
	if (!vk.timestampbits || vkCreateQueryPool(vk.device, &qpi, vkallocationcb, &vklw2.cutqueries) != VK_SUCCESS)
		vklw2.cutqueries = VK_NULL_HANDLE;	//no pieces
	vklw2.numplan = 0;

	vklw2.tilesw = (vklw2.width + 15) / 16;
	vklw2.tilesh = (vklw2.height + 15) / 16;
	vklw2.paramsstep = (sizeof(struct vklw2params_s) + align - 1) / align * align;
	if (!VKLW2_Image(&vklw2.tileimage, vklw2.tilesw, vklw2.tilesh, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false) ||
		!VKLW2_Buffer(vklw2.paramsstep * VKLW2_SLOTS, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &vklw2.params, &vklw2.paramsmem, &vklw2.paramsptr) ||
		!VKLW2_Buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &vklw2.nearestbuf, &vklw2.nearestmem, NULL))
		return false;
	if (!VKLW2_Buffer((size_t)vklw2.width * vklw2.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &vklw2.shot, &vklw2.shotmem, &vklw2.shotptr))
		VKLW2_FreeBuffer(&vklw2.shot, &vklw2.shotmem);	//no r_latewarp_shot then
	return true;
}
//the off-screen backbuffers exist too: hand the window over. False: the next refresh makes an ordinary swapchain
static void VKLW2_Failed(void);
static qboolean VKLW2_Start(void)
{
	LW2_Reset();
	vklw2.back = vklw2.front = NULL;
	vklw2.tilesvalid = false;
	vklw2.dead = 0;
	if (!lw2.lock || !lw2.inlock || !WL_PresenterInputBegin())
	{
		VKLW2_Failed();
		return false;
	}
	lw2.thread = Sys_CreateThread("latewarp2", VKLW2_Thread, NULL, THREADP_HIGHEST, 0);
	if (!lw2.thread)
	{
		WL_PresenterInputEnd();
		VKLW2_Failed();
		return false;
	}
	vk.dopresent = VKLW2_DoPresent;
	lw2.engaged = latewarp2_active = true;
	lw2.backend = LW2_VULKAN;
	lw2.engages++;
	return true;
}
static void VKLW2_Failed(void)
{
	VKLW2_FreeSwapchain();
	vklw2.want = false;
	lw2.failures++;
	lw2.retryat = realtime + 10;
	Con_Printf(CON_WARNING "r_latewarp 2: the presenter could not start; r_latewarp 1 meanwhile (retrying in 10 s)\n");
}
static qboolean VKLW2_Open(const VkSurfaceCapabilitiesKHR *surf, const VkPresentModeKHR *modes, uint32_t nummodes,
	const VkSurfaceFormatKHR *formats, uint32_t numformats, uint32_t w, uint32_t h)
{
	if (vklw2.made == VKLW2_MADE && VKLW2_CreateSwapchain(surf, modes, nummodes, formats, numformats, w, h) && VKLW2_CreateResources())
		return true;
	VKLW2_Failed();
	return false;
}
/*The top of every non-pump refresh with no frame open (VK_SCR_UpdateScreen), after LateWarp_RunLatch: whether the presenter
  should have the window. A change makes a new swapchain, right after this.*/
static void VKLW2_Refresh(void)
{
	const char *whynot = VKLW2_WhyNot();
	static qboolean said;
	qboolean want;
	LW2_WriteShot();
	latewarp2_stats = LW2_Stats;	//r_latewarp_stats says why 2 stands aside too
	latewarp2_shot = LW2_Shot;
	lw2.lastwhy = LateWarp2_Gate(!whynot);
	if (lw2.lastwhy != LW_UNSUPPORTED)
		said = lw2.lastwhy != LW_OFF && said;
	else if (whynot && !said)
	{
		said = true;
		Con_Printf("r_latewarp 2: %s; each frame is warped once instead, as r_latewarp 1\n", whynot);
	}
	want = lw2.lastwhy != LW_OFF && lw2.lastwhy != LW_UNSUPPORTED && VKLW2_ShadersReady() && lw2.lastwhy == LW_WARPED &&
		(lw2.engaged || realtime >= lw2.retryat);
	if (want)
		LW2_LiveSettings();
	if (want != vklw2.want)
	{
		vklw2.want = want;
		vk.neednewswapchain = true;
		lw2.switched = want ? Sys_DoubleTime() : 0;
	}
}
static void VKLW2_Shutdown(void)
{	//the device is idle, no presenter
	int i;
	VKLW2_JoinMaker();
	for (i = 0; i < VKLW2_SETS; i++)
	{
		VKBE_RT_Gen(&vklw2.set[i].hud, NULL, 0, 0, false, RT_IMAGEFLAGS);
		VKBE_RT_Gen(&vklw2.set[i].scene, NULL, 0, 0, false, RT_IMAGEFLAGS);
		VK_DestroyVkTexture(&vklw2.set[i].depth);
	}
	if (vklw2.tiles)
		vkDestroyPipeline(vk.device, vklw2.tiles, vkallocationcb);
	if (vklw2.picture)
		vkDestroyPipeline(vk.device, vklw2.picture, vkallocationcb);
	if (vklw2.layout)
		vkDestroyPipelineLayout(vk.device, vklw2.layout, vkallocationcb);
	if (vklw2.setlayout)
		vkDestroyDescriptorSetLayout(vk.device, vklw2.setlayout, vkallocationcb);
	if (vklw2.nearest)
		vkDestroySampler(vk.device, vklw2.nearest, vkallocationcb);
	if (vklw2.linear)
		vkDestroySampler(vk.device, vklw2.linear, vkallocationcb);
	if (vklw2.qlock)
		Sys_DestroyMutex(vklw2.qlock);
	memset(&vklw2, 0, sizeof(vklw2));
	vklw2.family = -1;
}
#else
qboolean VK_LateWarp2_ViewBegin(void) {return false;}
qboolean VK_LateWarp2_Cut(void) {return false;}
void VK_LateWarp2_ViewEnd(void) {}
void VK_LateWarp2_Share(VkImageCreateInfo *info) {(void)info;}
void VK_WaitIdle(void)
{
	vkDeviceWaitIdle(vk.device);
}
#endif
