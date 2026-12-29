/*FTESurf Patch 2656: input lag on Vulkan. Included by vk_init.c.
  A frame's mouse is read when the frame starts, but on Vulkan the wait for the graphics card came later (the next
  swapchain image, VK_SCR_GrabBackBuffer), so finished frames queued up and each one showed input that old. The wait now
  comes at the end of a frame, before the next one samples time and input:
  - The queue limit, any card: sys_framepacing_uncapped / _drain (Patch 2234, OpenGL only until now). Each frame's last
    submit raises a timeline semaphore to the frame's number; the next frame waits for the one before the last.
  - vk_reflex 1/2, NVIDIA Reflex (VK_NV_low_latency2): the driver picks the moment. The present's thread calls
    vkLatencySleepNV once after each present, so nothing else has the swapchain then; the driver raises the second
    semaphore when the next frame should start, and the main thread waits for that instead of the limit above. The marks
    tell the driver where a frame's input, drawing and present are.
  - vk_reflex on an AMD card, Anti-Lag (VK_AMD_anti_lag, FTESurf Patch 3016): the driver waits inside its own call, made
    here for the frame to come, and is told again just before that frame's present.
  None of them reads, changes or delays input itself; they only move the frame's start. No Vulkan 1.2: all stay off.*/
#ifndef VK_AMD_anti_lag
#define VK_AMD_anti_lag 1
#define VK_AMD_ANTI_LAG_EXTENSION_NAME "VK_AMD_anti_lag"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD ((VkStructureType)1000476000)
#define VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD ((VkStructureType)1000476001)
#define VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD ((VkStructureType)1000476002)
typedef enum {VK_ANTI_LAG_MODE_DRIVER_CONTROL_AMD, VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_MODE_OFF_AMD, VK_ANTI_LAG_MODE_MAX_ENUM_AMD = 0x7FFFFFFF} VkAntiLagModeAMD;
typedef enum {VK_ANTI_LAG_STAGE_INPUT_AMD, VK_ANTI_LAG_STAGE_PRESENT_AMD, VK_ANTI_LAG_STAGE_MAX_ENUM_AMD = 0x7FFFFFFF} VkAntiLagStageAMD;
typedef struct {VkStructureType sType; void *pNext; VkBool32 antiLag;} VkPhysicalDeviceAntiLagFeaturesAMD;
typedef struct {VkStructureType sType; void *pNext; VkAntiLagStageAMD stage; uint64_t frameIndex;} VkAntiLagPresentationInfoAMD;
typedef struct {VkStructureType sType; const void *pNext; VkAntiLagModeAMD mode; uint32_t maxFPS; const VkAntiLagPresentationInfoAMD *pPresentationInfo;} VkAntiLagDataAMD;
typedef void (VKAPI_PTR *PFN_vkAntiLagUpdateAMD)(VkDevice device, const VkAntiLagDataAMD *pData);
#endif
static cvar_t vk_amd_anti_lag = CVARFD("vk_amd_anti_lag", "", CVAR_VIDEOLATCH, "Allows the driver extension that vk_reflex needs on an AMD card.");
static cvar_t vk_reflex = CVARFD("vk_reflex", "0", CVAR_ARCHIVE, "NVIDIA Reflex, or AMD Anti-Lag on an AMD card (Vulkan renderer): starts each frame as late as it can, so it shows your newest mouse movement. 0 off, 1 on, 2 on and asks an NVIDIA card to keep its clocks up. Can cost a little fps.");
static cvar_t vk_reflex_pace = CVARFD("vk_reflex_pace", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER, "With vk_reflex on an NVIDIA card and an FPS cap your PC can hold: 1 shows the frames at even times (sys_framepacing 5), for 0.5 to 1 ms more input lag. 0 leaves every frame's start to the driver.");
//FTESurf Patch 2696: vk_init.c VK_LateWarp_WaitScene
static cvar_t vk_latewarp_wait = CVARFD("vk_latewarp_wait", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER, "With r_latewarp on Vulkan: wait until the graphics card has drawn the frame before reading the mouse for the turn, for less lag. 0 off, 1 only in the time your FPS cap or vsync leaves over, 2 always (least lag, can cost a lot of fps).");
static cvar_t vk_latewarp_split = CVARFD("vk_latewarp_split", "1", CVAR_NOTFROMSERVER, "With r_latewarp 2 on Vulkan: a view that takes the graphics card long is sent to it in several jobs, so the presenter gets its turn between them. 0 is for testing.");	//Patch 2700
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id) && defined(VK_API_VERSION_1_2)
#define VKLAT_REFLEX
static cvar_t vk_nv_low_latency2 = CVARFD("vk_nv_low_latency2", "", CVAR_VIDEOLATCH, "Allows the driver extension that vk_reflex needs.");
#endif
#ifdef VK_API_VERSION_1_2
#define VKLAT_TIMEOUT 50000000ull	//ns: a frame that was never submitted or presented (a new swapchain) costs one of these
static struct
{
	VkSemaphore gpu, sleep;	//timelines, in frame numbers
	uint64_t frame;			//the frame being built, or the last one built (main thread)
	uint64_t marked;		//the frame whose input marks were sent
	double waited, worst;	//seconds, for vk_reflex_stats
	unsigned int waits, timeouts;
	PFN_vkWaitSemaphores WaitSemaphores;
	PFN_vkSignalSemaphore SignalSemaphore;
	PFN_vkAntiLagUpdateAMD AntiLag;	//FTESurf Patch 3016
	volatile int antilag, antilagtold;	//wanted (main thread), and the driver was told so
#ifdef VKLAT_REFLEX
	qboolean device;		//the device has the extension
	qboolean wanted;		//vk_reflex, as VK_SCR_UpdateScreen last saw it
	qboolean swapchain;		//and this swapchain was made for it
	int mode;				//vk_reflex as the driver was last told
	PFN_vkSetLatencySleepModeNV SetLatencySleepMode;
	PFN_vkLatencySleepNV LatencySleep;
	PFN_vkSetLatencyMarkerNV SetLatencyMarker;
	PFN_vkGetLatencyTimingsNV GetLatencyTimings;
	int wantstats;			//1 asked for, 2 ready
	unsigned int numstats;
	VkLatencyTimingsFrameReportNV stats[64];
#endif
} vklat;
#ifdef VKLAT_REFLEX
/*FTESurf Patch 3027: Reflex and an fps cap. The driver starts a frame as soon as the queue is empty, which says nothing about
  when it is shown: at a cap of 340 the presents came up to 1.5 ms off their rhythm, and sys_framepacing 5, which makes them
  even, stood aside. So while the cap is being met the engine picks the start, and below it, where the queue is what matters,
  the driver does. The driver stays on and is told everything meanwhile; only its semaphore is not waited for. (Told to be off,
  it held up one present in 200 for 1 ms.) Late frames alone do not hand it back: a frame that is late is shown at once and the
  next one is on time again, and the driver has more of them when the frames get longer. Main thread only.*/
#define CAP_WINDOW 128	//frames
#define CAP_MET 1.015	//their average against the cap: the engine takes over
#define CAP_MISSED 1.03	//and gives it back
static struct
{
	qboolean paced;			//sys_framepacing starts the frames
	unsigned int frames, turns;	//turns: for vk_reflex_stats
	double interval, last;	//the cap, and when the last frame was handed over
	double sum;				//seconds, over frames
	double since, again;	//paced since, and not again before
	double hold;			//how long it stays with the driver after that; doubles while it keeps failing
} vkcap;
static void VK_LowLatency_Cap(double target, double now)
{	//a frame was handed over. target: when it is to be shown; 0 if nobody planned it
	extern double cl_framecap;
	extern qboolean Sys_FramePacePredictActive(void);
	const double took = now - vkcap.last;
	qboolean paced = vkcap.paced;
	vkcap.last = now;
	if (!vklat.mode || !vk_reflex_pace.ival || cl_framecap <= 0 || cl_framecap != vkcap.interval)
	{	//nothing to hold, or a new cap: look again
		vkcap.paced = false;
		vkcap.interval = cl_framecap;
		vkcap.frames = 0;
		vkcap.sum = vkcap.again = vkcap.hold = 0;
		return;
	}
	vkcap.sum += bound(0, took, vkcap.interval * 2);	//one stop is not a missed cap
	if (++vkcap.frames < CAP_WINDOW && (target || !paced))
		return;
	if (paced)
		paced = target && vkcap.sum < vkcap.interval * vkcap.frames * CAP_MISSED;
	else
		paced = now >= vkcap.again && vkcap.sum < vkcap.interval * vkcap.frames * CAP_MET;
	vkcap.frames = 0;
	vkcap.sum = 0;
	if (paced && !vkcap.paced)
	{
		vkcap.paced = true;
		vkcap.paced = Sys_FramePacePredictActive();	//not if it is off, or something else times the frames
		vkcap.since = now;
		vkcap.turns += vkcap.paced;
	}
	else if (!paced && vkcap.paced)
	{
		vkcap.paced = false;
		vkcap.hold = (now - vkcap.since > 20) ? 2 : bound(2, vkcap.hold * 2, 60);
		vkcap.again = now + vkcap.hold;
	}
}
#endif

#ifdef VKLAT_REFLEX
static void VK_LowLatency_Mark(uint64_t frame, VkLatencyMarkerNV marker)
{
	VkSetLatencyMarkerInfoNV mark = {VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV};
	if (!vklat.swapchain || !vklat.mode || !vk.swapchain)
		return;
	mark.presentID = frame;
	mark.marker = marker;
	vklat.SetLatencyMarker(vk.device, vk.swapchain, &mark);
}
static qboolean VK_LowLatency_WantReflex(void)
{
	return vklat.device && vk_reflex.ival > 0 && !VKLW2_Wanted();	//FTESurf Patch 2700: the presenter's swapchain is not the frames'
}
//main thread, a swapchain exists: vk_reflex 1 <-> 2. (0 <-> on needs a new swapchain: VK_SCR_UpdateScreen.)
static void VK_LowLatency_Mode(void)
{
	VkLatencySleepModeInfoNV info = {VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV};
	int mode = vklat.swapchain ? bound(0, vk_reflex.ival, 2) : 0;
	if (mode == vklat.mode)
		return;
	info.lowLatencyMode = mode > 0;
	info.lowLatencyBoost = mode > 1;
	info.minimumIntervalUs = 0;	//cl_maxfps keeps its own time
	if (vklat.SetLatencySleepMode(vk.device, vk.swapchain, &info) != VK_SUCCESS)
	{
		Con_Printf(CON_WARNING"NVIDIA Reflex: the driver refused it for this window\n");
		vklat.swapchain = false;
		mode = 0;
	}
	vklat.mode = mode;
}
#endif

//FTESurf Patch 3016. stage INPUT: returns when the frame should start. Both stages of a frame name the same number.
static void VK_AntiLag(VkAntiLagModeAMD mode, VkAntiLagStageAMD stage, uint64_t frame)
{
	VkAntiLagPresentationInfoAMD info = {VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD};
	VkAntiLagDataAMD data = {VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD};
	info.stage = stage;
	info.frameIndex = frame;
	data.mode = mode;
	data.maxFPS = 0;	//cl_maxfps keeps its own time
	data.pPresentationInfo = mode == VK_ANTI_LAG_MODE_ON_AMD ? &info : NULL;
	vklat.AntiLag(vk.device, &data);
}
//main thread, between two frames
static qboolean VK_AntiLag_Active(void)
{
	vklat.antilag = vklat.AntiLag && vk_reflex.ival > 0 && vk.khr_swapchain && !VKLW2_Wanted();	//its presenter's presents are not the frames'
	return vklat.antilag;
}
//the thread that presents
static void VK_AntiLag_Present(struct vkframe *frame)
{
	if (vklat.antilag && frame->latid)
		VK_AntiLag(VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_PRESENT_AMD, frame->latid);
	else if (!vklat.antilag && vklat.antilagtold)
	{	//back to the driver's own setting, as if the game had never asked. Here, so that no present still says On after it
		vklat.antilagtold = false;
		VK_AntiLag(VK_ANTI_LAG_MODE_DRIVER_CONTROL_AMD, 0, 0);
	}
}

//the frame's input is about to be read (cl_main.c)
void VK_LowLatency_Input(void)
{
#ifdef VKLAT_REFLEX
	if (vklat.marked != vklat.frame + 1)
	{
		vklat.marked = vklat.frame + 1;
		VK_LowLatency_Mark(vklat.marked, VK_LATENCY_MARKER_SIMULATION_START_NV);
		VK_LowLatency_Mark(vklat.marked, VK_LATENCY_MARKER_INPUT_SAMPLE_NV);
	}
#endif
}
//the frame has its image and starts recording
static void VK_LowLatency_FrameBegin(void)
{
	vk.frame->latid = ++vklat.frame;
#ifdef VKLAT_REFLEX
	VK_LowLatency_Mode();
	VK_LowLatency_Mark(vklat.frame, VK_LATENCY_MARKER_SIMULATION_END_NV);
	VK_LowLatency_Mark(vklat.frame, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
#endif
}
//the frame is handed over: wait here, not after the next one has read its input
static void VK_LowLatency_Wait(void)
{
	extern qboolean Sys_FramePaceDrainActive(void);
	extern int Sys_FramePaceDrainDepth(void);
	VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
	uint64_t value = 0;
	double start;
	qboolean antilag;
	if (!vklat.gpu || vk.neednewswapchain || vk.devicelost)
		return;
	antilag = VK_AntiLag_Active();
	wait.semaphoreCount = 1;
	wait.pValues = &value;
#ifdef VKLAT_REFLEX
	if (vklat.mode && !vkcap.paced)
	{
		wait.pSemaphores = &vklat.sleep;
		value = vklat.frame;
	}
	else
#endif
	if (!antilag)
	{
		int depth = Sys_FramePaceDrainActive() ? Sys_FramePaceDrainDepth() : 0;
		if (VKLW2_Wanted() && (depth <= 0 || depth > 2))
			depth = 2;	//FTESurf Patch 2700: nothing else limits it with no swapchain image to wait for, and four sets are only enough then
		if (depth <= 0 || vklat.frame < depth)
			return;
		wait.pSemaphores = &vklat.gpu;
		value = vklat.frame - (depth - 1);	//as the OpenGL drain: 1 waits for this frame, 2 for the one before it
	}
	start = Sys_DoubleTime();
	if (antilag)
	{
		vklat.antilagtold = true;
		VK_AntiLag(VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, vklat.frame + 1);
	}
	else if (vklat.WaitSemaphores(vk.device, &wait, VKLAT_TIMEOUT) == VK_TIMEOUT)
		vklat.timeouts++;
	start = Sys_DoubleTime() - start;
	vklat.waits++;
	vklat.waited += start;
	vklat.worst = max(vklat.worst, start);
}

//the thread that submits: a frame's last submit
static void VK_LowLatency_Submit(VkSubmitInfo *sub, VkSemaphore sems[2], VkTimelineSemaphoreSubmitInfo *timeline, uint64_t values[2], struct vkframe *frame)
{
	if (!vklat.gpu || !frame->latid)
		return;
	values[0] = values[1] = frame->latid;	//a binary semaphore's value is not read
	sems[sub->signalSemaphoreCount++] = vklat.gpu;
	timeline->sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
	timeline->pNext = sub->pNext;
	timeline->waitSemaphoreValueCount = 0;
	timeline->pWaitSemaphoreValues = NULL;
	timeline->signalSemaphoreValueCount = sub->signalSemaphoreCount;
	timeline->pSignalSemaphoreValues = values;
	sub->pNext = timeline;
}
#ifdef VKLAT_REFLEX
static void VK_LowLatency_PresentStart(struct vkframe *frame, VkPresentInfoKHR *pres, VkPresentIdKHR *id)
{
	if (!vklat.swapchain || !vklat.mode || !frame->latid)
		return;
	id->sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
	id->pNext = pres->pNext;
	id->swapchainCount = 1;
	id->pPresentIds = &frame->latid;
	pres->pNext = id;
	VK_LowLatency_Mark(frame->latid, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
	VK_LowLatency_Mark(frame->latid, VK_LATENCY_MARKER_PRESENT_START_NV);
}
//still ahead of this thread's next acquire: ask the driver when the next frame should start
static void VK_LowLatency_PresentEnd(struct vkframe *frame)
{
	VkLatencySleepInfoNV info = {VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV};
	if (!vklat.swapchain || !vklat.mode || !frame->latid)
		return;
	VK_LowLatency_Mark(frame->latid, VK_LATENCY_MARKER_PRESENT_END_NV);
	if (vklat.wantstats == 1)
	{
		VkGetLatencyMarkerInfoNV get = {VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV};
		unsigned int i;
		vklat.GetLatencyTimings(vk.device, vk.swapchain, &get);
		get.timingCount = min(get.timingCount, countof(vklat.stats));
		memset(vklat.stats, 0, sizeof(vklat.stats));
		for (i = 0; i < countof(vklat.stats); i++)
			vklat.stats[i].sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
		get.pTimings = vklat.stats;
		if (get.timingCount)
			vklat.GetLatencyTimings(vk.device, vk.swapchain, &get);
		vklat.numstats = get.timingCount;
		vklat.wantstats = 2;
	}
	info.signalSemaphore = vklat.sleep;
	info.value = frame->latid;
	if (vklat.LatencySleep(vk.device, vk.swapchain, &info) == VK_SUCCESS)
		frame->latid = 0;	//the driver will raise it
}
//a frame whose sleep was never asked for (its submit or present failed): nobody else would raise it
static void VK_LowLatency_Skipped(struct vkframe *frame)
{
	if (vklat.sleep && vklat.mode && frame->latid)
	{
		VkSemaphoreSignalInfo sig = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
		sig.semaphore = vklat.sleep;
		sig.value = frame->latid;
		vklat.SignalSemaphore(vk.device, &sig);
		frame->latid = 0;
	}
}
#endif

static void VK_LowLatency_Stats_f(void)
{
	const double n = max(1, vklat.waits);
	Con_Printf("frame start waits: %u, average %.3f ms, worst %.3f ms, %u timed out (%s)\n", vklat.waits, vklat.waited * 1000 / n,
		vklat.worst * 1000, vklat.timeouts,
#ifdef VKLAT_REFLEX
		vkcap.paced ? "NVIDIA Reflex, sys_framepacing starts the frames" : vklat.antilag ? "AMD Anti-Lag" : vklat.mode > 1 ? "NVIDIA Reflex + Boost" : vklat.mode ? "NVIDIA Reflex" : !vklat.device ? "queue limit; no Reflex or Anti-Lag on this card or driver" :
#endif
		"queue limit");
#ifdef VKLAT_REFLEX
	if (vkcap.turns)
		Con_Printf("sys_framepacing took over from Reflex %u times: the fps cap was met\n", vkcap.turns);
	vkcap.turns = 0;
#endif
	vklat.waited = vklat.worst = vklat.waits = vklat.timeouts = 0;
#ifdef VKLAT_REFLEX
	if (vklat.mode)
		vklat.wantstats = 1;	//printed a frame later: VK_LowLatency_Report
#endif
}
static void VK_LowLatency_Report(void)
{
#ifdef VKLAT_REFLEX
	double render = 0, queue = 0, gpu = 0;
	unsigned int i, n = 0;
	if (vklat.wantstats != 2)
		return;
	vklat.wantstats = 0;
	for (i = 0; i < vklat.numstats; i++)
	{
		const VkLatencyTimingsFrameReportNV *t = &vklat.stats[i];
		if (!t->inputSampleTimeUs || !t->gpuRenderEndTimeUs || t->gpuRenderEndTimeUs < t->inputSampleTimeUs)
			continue;
		n++;
		render += t->gpuRenderEndTimeUs - t->inputSampleTimeUs;
		gpu += t->gpuRenderEndTimeUs - t->gpuRenderStartTimeUs;
		if (t->osRenderQueueEndTimeUs > t->osRenderQueueStartTimeUs)
			queue += t->osRenderQueueEndTimeUs - t->osRenderQueueStartTimeUs;
	}
	if (n)
		Con_Printf("driver's last %u frames: input read to drawn %.3f ms, GPU %.3f ms, render queue %.3f ms\n", n, render / n / 1000, gpu / n / 1000, queue / n / 1000);
	else
		Con_Printf("driver's frame reports: none complete (%u frames)\n", vklat.numstats);
#endif
}

static void VK_LowLatency_Init(void)
{
	VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
	VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	vklat.WaitSemaphores = (PFN_vkWaitSemaphores)vkGetDeviceProcAddr(vk.device, "vkWaitSemaphores");
	vklat.SignalSemaphore = (PFN_vkSignalSemaphore)vkGetDeviceProcAddr(vk.device, "vkSignalSemaphore");
	if (!vklat.WaitSemaphores || !vklat.SignalSemaphore ||
		vkCreateSemaphore(vk.device, &info, vkallocationcb, &vklat.gpu) != VK_SUCCESS)
	{
		vklat.gpu = VK_NULL_HANDLE;
#ifdef VKLAT_REFLEX
		vklat.device = false;
#endif
		return;
	}
	if (vk.amd_anti_lag)
		vklat.AntiLag = (PFN_vkAntiLagUpdateAMD)vkGetDeviceProcAddr(vk.device, "vkAntiLagUpdateAMD");
#ifdef VKLAT_REFLEX
	if (!vklat.device)
		return;
	vklat.SetLatencySleepMode = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr(vk.device, "vkSetLatencySleepModeNV");
	vklat.LatencySleep = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr(vk.device, "vkLatencySleepNV");
	vklat.SetLatencyMarker = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr(vk.device, "vkSetLatencyMarkerNV");
	vklat.GetLatencyTimings = (PFN_vkGetLatencyTimingsNV)vkGetDeviceProcAddr(vk.device, "vkGetLatencyTimingsNV");
	if (!vklat.SetLatencySleepMode || !vklat.LatencySleep || !vklat.SetLatencyMarker || !vklat.GetLatencyTimings ||
		vkCreateSemaphore(vk.device, &info, vkallocationcb, &vklat.sleep) != VK_SUCCESS)
	{
		vklat.sleep = VK_NULL_HANDLE;
		vklat.device = false;
	}
#endif
}
//the device is idle
static void VK_LowLatency_Shutdown(void)
{
	if (vklat.gpu)
		vkDestroySemaphore(vk.device, vklat.gpu, vkallocationcb);
	if (vklat.sleep)
		vkDestroySemaphore(vk.device, vklat.sleep, vkallocationcb);
	memset(&vklat, 0, sizeof(vklat));
}
#else
void VK_LowLatency_Input(void)
{
}
#endif
