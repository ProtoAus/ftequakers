// FTESurf Patch 2815: a pipeline first met in play is built beside the game (included by vk_backend.c).
// The loading card prepares what the map's materials predict; what it cannot know (a sprite the script spawns, a
// flipbook, a fade) used to stop the frame that first drew it for 4 to 60 ms. Here a helper thread builds it, and
// only the thing that needs it is left out of the frames until it is there. A draw is left out only where the next
// frame draws it again: never the 2D, a full-screen pass, a shadow map or a frame that is being recorded.
cvar_t vk_late_pipelines = CVARFD("vk_late_pipelines", "1", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Vulkan: a shader first needed in the middle of play is built on another thread, and what it draws appears when it is ready, instead of the game stopping for it. 0 stops, as before; 1 see-through things and models; 2 everything in the scene.");

#ifdef MULTITHREAD
#define VK_LATE_JOBS 64
#define VK_LATE_THREADS 3
static struct
{
	struct vk_warmjob job[VK_LATE_JOBS];	// p NULL: free. Only the main thread fills or frees one
	unsigned int frames[VK_LATE_JOBS];		// ...left out of this many draws
	double since[VK_LATE_JOBS];
	unsigned int count;						// jobs not free
	void *lock;
	void *threads[VK_LATE_THREADS];
	volatile qboolean ended[VK_LATE_THREADS];	// under lock: that thread takes no more jobs
	double from;							// Sys_DoubleTime. Nothing is left out before it: a map's first frames are drawn whole
} vklate;
#define VK_LATE_WHOLE 0.5
static void VKBE_LateMapActive(void)
{
	vklate.from = Sys_DoubleTime() + VK_LATE_WHOLE;
}

// Whether this draw is one of a view the next frame draws again, so that a helper may build what it needs.
static qboolean VKBE_LateCan(void)
{
	const batch_t *b = shaderstate.curbatch;
	return vk_late_pipelines.ival > 0 && shaderstate.mode == BEM_STANDARD && !shaderstate.shadowpass && b && b != &shaderstate.dummybatch &&
		!(shaderstate.forcebeflags & BEF_FORCENODEPTH) && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		cls.state == ca_active && vklate.from && Sys_DoubleTime() >= vklate.from && !vkwarm.loading && Sys_IsMainThread() && !Media_Capturing();
}
// Blended scene draws and models (1), or any scene draw (2), of a view the next frame draws again. The world's own
// faces are not in 1: the void behind one would show, and the loading card prepares them all. In a water view they are
// (P2999): a mirror without one wall for some frames, where the game used to wait for it. So are decals (P3015): a wall is behind one.
static qboolean VKBE_LateWanted(unsigned int bits)
{
	const batch_t *b = shaderstate.curbatch;
	if (!VKBE_LateCan())
		return false;
	return vk_late_pipelines.ival > 1 || shaderstate.watercapture || ((bits & SBITS_BLEND_BITS) && !(bits & SBITS_MISC_DEPTHWRITE)) ||
		(shaderstate.curshader && (shaderstate.curshader->flags & SHADER_POLYGONOFFSET)) || (shaderstate.flags & BEF_DECALDEPTH) ||
		(b->ent && b->ent != &r_worldentity && b->ent->model && b->ent->model->type == mod_alias);
}

// Takes jobs in order until none is left, then ends: idle threads are not kept.
static int VKBE_LateWorker(void *ctx)
{
	int me = (void **)ctx - vklate.threads, i;
	VKBE_WarmLowerPriority();	// with few cores the game goes first
	for (;;)
	{
		struct vk_warmjob *j = NULL;
		double t;
		Sys_LockMutex(vklate.lock);
		for (i = 0; i < VK_LATE_JOBS && !j; i++)
			if (vklate.job[i].p && vklate.job[i].state == VKWARM_PENDING)
				j = &vklate.job[i];
		if (j)
			j->state = VKWARM_RUNNING;
		else
			vklate.ended[me] = true;
		Sys_UnlockMutex(vklate.lock);
		if (!j)
			return 0;
		t = Sys_DoubleTime();
		j->err = BE_CreatePipeline(j->p, j->flags, j->bits, j->perm, &j->handle, true, VK_NULL_HANDLE, j->cv);
		j->ms = (Sys_DoubleTime() - t) * 1000;
		Sys_LockMutex(vklate.lock);
		j->state = VKWARM_BUILT;
		Sys_UnlockMutex(vklate.lock);
	}
}

// Main thread, a job that is BUILT: its slot is free again, and its pipeline joins the program's list.
static struct pipeline_s *VKBE_LateLink(int i)
{
	extern cvar_t r_spikes;
	struct vk_warmjob j = vklate.job[i];
	const unsigned int frames = vklate.frames[i];
	Sys_LockMutex(vklate.lock);
	vklate.job[i].p = NULL;
	Sys_UnlockMutex(vklate.lock);
	vklate.count--;
	if (j.err == VK_ERROR_DEVICE_LOST)
		vk.devicelost = true;
	if (r_spikes.ival)
		Con_Printf("Vulkan built beside the game: %.2f ms, there after %.1f ms and %u draws without it: %s (%x %x %x)\n", j.ms,
			(Sys_DoubleTime() - vklate.since[i]) * 1000, frames, j.p->name ? j.p->name : "<unnamed>", j.flags, j.bits, j.perm);
	j.late = true;
	if ((j.err || !j.handle) && !vk.devicelost)
	{	//FTESurf Patch 2841: remembered as one that cannot be made, or the next draw asks for it again, for ever
		struct pipeline_s *pipe = Z_Malloc(sizeof(*pipe)), **tail;
		pipe->flags = j.flags;
		pipe->blendbits = j.bits;
		pipe->permu = j.perm;
		for (tail = &j.p->pipelines; *tail; tail = &(*tail)->next)
			;
		*tail = pipe;
		Con_Printf(CON_ERROR "%s creating pipeline %s: not drawn\n", VK_VKErrorToString(j.err), j.p->name);
		return pipe;
	}
	return VKBE_WarmLink(&j);
}

static int VKBE_LateState(int i)
{
	int state;
	Sys_LockMutex(vklate.lock);
	state = vklate.job[i].state;
	Sys_UnlockMutex(vklate.lock);
	return state;
}

// Once a frame, before it records.
static void VKBE_LatePoll(void)
{
	int i;
	if (!vklate.lock)
		return;
	for (i = 0; vklate.count && i < VK_LATE_JOBS; i++)
		if (vklate.job[i].p && VKBE_LateState(i) == VKWARM_BUILT)
			VKBE_LateLink(i);
	for (i = 0; i < VK_LATE_THREADS; i++)
		if (vklate.threads[i] && vklate.ended[i])
		{
			Sys_WaitOnThread(vklate.threads[i]);
			vklate.threads[i] = NULL;
		}
}

// Drops the jobs (of prog, or all of them) that have not started and waits for those that have.
// prog NULL: a map change, or the render passes are about to go.
static void VKBE_LateStop(program_t *prog)
{
	int i;
	if (!vklate.lock)
		return;
	if (!prog && vklate.from)
		VKBE_LateMapActive();
	for (i = 0; vklate.count && i < VK_LATE_JOBS; i++)
	{
		int state;
		if (!vklate.job[i].p || (prog && vklate.job[i].p != prog))
			continue;
		Sys_LockMutex(vklate.lock);
		state = vklate.job[i].state;
		if (state == VKWARM_PENDING)
			vklate.job[i].p = NULL, vklate.count--;
		Sys_UnlockMutex(vklate.lock);
		if (state == VKWARM_PENDING)
			continue;
		while (VKBE_LateState(i) != VKWARM_BUILT)
			Sys_Sleep(0.0002);
		VKBE_LateLink(i);
	}
	VKBE_LatePoll();
}

// Main thread. The pipeline if it is there by now; or NULL, with leaveout set when a helper has it (else the caller builds it).
static struct pipeline_s *VKBE_LateFind(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, qboolean *leaveout)
{
	struct vk_warmjob *j;
	VkRenderPass pass;
	int i, slot = -1, idle = -1, threads = 0;
	unsigned int n;
	for (i = 0; i < VK_LATE_JOBS && (vklate.count || slot < 0); i++)
	{
		j = &vklate.job[i];
		if (!j->p)
		{
			if (slot < 0)
				slot = i;
			continue;
		}
		if (j->p != p || j->flags != flags || j->bits != bits || j->perm != perm)
			continue;
		if (VKBE_LateState(i) == VKWARM_BUILT)
			return VKBE_LateLink(i);	// NULL if it failed: the caller's build reports it
		vklate.frames[i]++;
		*leaveout = true;
		return NULL;
	}
	// The queue the loading card left behind may have it: being built, it only has to be waited for; not started, it is ours now.
	if (vkwarm.background)
		for (n = 0; n < vkwarm.count; n++)
		{
			int state;
			j = &vkwarm.job[n];
			if (j->p != p || j->flags != flags || j->bits != bits || j->perm != perm)
				continue;
			VKBE_WarmLock();
			state = j->state;
			if (state == VKWARM_PENDING && slot >= 0)
				j->state = VKWARM_DONE;
			VKBE_WarmUnlock();
			if (state == VKWARM_RUNNING)
				*leaveout = true;
			if (state == VKWARM_PENDING)
				break;
			return NULL;	// built: VKBE_WarmTake links it
		}
	if (slot < 0 || VK_TryGetRenderPass(BE_PipelineRenderPass(perm), &pass) != VK_SUCCESS)
		return NULL;
	if (!vklate.lock && !(vklate.lock = Sys_CreateMutex()))
		return NULL;
	j = &vklate.job[slot];
	memset(j, 0, sizeof(*j));
	if (!VKBE_WarmResolveCvars(p, j->cv))
		return NULL;
	j->flags = flags;
	j->bits = bits;
	j->perm = perm;
	j->state = VKWARM_PENDING;
	vklate.frames[slot] = 1;
	vklate.since[slot] = Sys_DoubleTime();
	Sys_LockMutex(vklate.lock);
	j->p = p;	// a helper may take it from here on
	for (i = 0; i < VK_LATE_THREADS; i++)
	{
		if (vklate.threads[i] && !vklate.ended[i])
			threads++;
		else if (!vklate.threads[i] && idle < 0)
			idle = i;
	}
	Sys_UnlockMutex(vklate.lock);
	vklate.count++;
	if (idle >= 0 && threads < VK_LATE_THREADS)
	{
		vklate.ended[idle] = false;
		// LLVM-based drivers compile on this thread: more than the default 1 MiB of stack.
		vklate.threads[idle] = Sys_CreateThread("vklate", VKBE_LateWorker, &vklate.threads[idle], THREADP_NORMAL, 4*1024*1024);
		if (vklate.threads[idle])
			threads++;
	}
	if (!threads)
	{	// nobody to build it
		vklate.job[slot].p = NULL;
		vklate.count--;
		return NULL;
	}
	*leaveout = true;
	return NULL;
}
#else
static void VKBE_LateMapActive(void) {}
static qboolean VKBE_LateCan(void) {return false;}
static qboolean VKBE_LateWanted(unsigned int bits) {return false;}
static struct pipeline_s *VKBE_LateFind(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, qboolean *leaveout) {return NULL;}
static void VKBE_LateStop(program_t *prog) {}
static void VKBE_LatePoll(void) {}
#endif
