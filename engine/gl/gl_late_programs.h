// FTESurf Patch 2821: a program permutation first met in play is built beside the game (included by gl_shader.c).
// OpenGL's side of Patch 2815 (vk/vk_late_pipelines.h). The loading card links what the map's materials predict; what it
// cannot know used to stop the frame that first drew it for 10 to 100 ms. The driver's own threads link it instead
// (ARB/KHR_parallel_shader_compile), and until they are done the thing is drawn with the nearest permutation that is
// there: a wall lacks its bumps or its shine for a moment. Only a model or see-through thing without one (skinned, lit per
// vertex, a run of copies, the other fog) is left out. A driver without the extension stops, as before.
// NVIDIA's threads do some two thirds of the work. The rest (3 to 5 ms to start it, 10 to 45 to finish it) stops every GL
// call of the process whichever thread or context asks for it, and another process's result still needs it at its first
// draw, so a helper thread of our own is no better (measured): what is worth more is to need none, see GLSLWarm_MapActive.
cvar_t gl_late_programs = CVARFD("gl_late_programs", "1", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"OpenGL: a shader first needed in the middle of play is built by the driver's own threads, and a simpler one is used until it is ready, instead of the game stopping for it. 0 stops, as before.");

#ifdef GLQUAKE
extern qboolean glsl_nowait;	// gl_vidcommon.c: a program is linked without asking for its shaders' result
void GLSlang_FreePermutation(struct programpermu_s *pp);
#ifndef GL_COMPLETION_STATUS_ARB
#define GL_COMPLETION_STATUS_ARB 0x91B1
#endif
#define GL_LATE_JOBS 32
#define GL_LATE_WHOLE 0.5		// seconds. A map's first frames are drawn whole
#define GL_LATE_SPEND 0.002		// seconds a frame for starting and finishing them: the rest waits for the next frame
#define GL_LATE_KEEP (PERMUTATION_SKELETAL|PERMUTATION_FRAMEBLEND|PERMUTATION_INSTANCED|PERMUTATION_VC|PERMUTATION_FOG)	// what a stand-in must do too
static struct
{
	struct
	{
		program_t *prog;			// NULL: free
		struct programpermu_s *variant;
		unsigned int perm, draws;	// ...drawn with something else, or not at all, this often
		double since, spent;
	} job[GL_LATE_JOBS];
	unsigned int count;				// jobs not free
	int frame;						// host_framecount of the last look at them
	double spent;					// this frame
	double from;					// Sys_DoubleTime, 0 before the first map
} gllate;

static void Shader_LateMapActive(void)
{
	gllate.from = Sys_DoubleTime() + GL_LATE_WHOLE;
}

// Forgets the jobs of prog, or all of them. GL keeps a program that is being linked until that is done.
static void Shader_LateDrop(const program_t *prog)
{
	unsigned int i;
	for (i = 0; gllate.count && i < GL_LATE_JOBS; i++)
		if (gllate.job[i].prog && (!prog || gllate.job[i].prog == prog))
		{
			if (gllate.job[i].variant && qglDeleteProgramObject_)
				GLSlang_FreePermutation(gllate.job[i].variant);
			memset(&gllate.job[i], 0, sizeof(gllate.job[i]));
			gllate.count--;
		}
}

// Once a frame, from the first draw that needs it: links that are done join their program.
static void Shader_LatePoll(void)
{
	extern cvar_t r_spikes;
	unsigned int i;
	gllate.frame = host_framecount;
	gllate.spent = 0;
	for (i = 0; gllate.count && i < GL_LATE_JOBS && gllate.spent < GL_LATE_SPEND; i++)
	{
		program_t *prog = gllate.job[i].prog;
		const unsigned int perm = gllate.job[i].perm;
		struct programpermu_s *permu;
		qboolean warned;
		GLint done = false;
		double t;
		if (!prog)
			continue;
		qglGetProgramParameteriv_(gllate.job[i].variant->h.glsl.handle, GL_COMPLETION_STATUS_ARB, &done);
		if (!done)
			continue;
		if (prog->permu[perm])
		{	// the loading card, or gl_late_programs 0 for a while, built it too
			GLSlang_FreePermutation(gllate.job[i].variant);
			gllate.job[i].prog = NULL;
			gllate.count--;
			continue;
		}
		t = Sys_DoubleTime();
		warned = prog->warned;
		prog->warned = true;	// a failure is reported by the ordinary build below
		permu = Shader_FinishPermutation(prog, gllate.job[i].variant);
		prog->warned = warned;
		gllate.job[i].prog = NULL;
		gllate.count--;
		if (permu)
		{
			MapReady_Compiled(prog, perm, t, false);
			GLSLWarm_Note(prog->name, perm);
			prog->permu[perm] = permu;
		}
		else if (!(prog->permu[perm] = Shader_LoadPermutation(prog, perm)))
			prog->permu[perm] = prog->permu[0];
		t = Sys_DoubleTime() - t;
		gllate.spent += t;
		if (r_spikes.ival)
			Con_Printf("OpenGL built beside the game: %.2f ms of the game's, there after %.1f ms and %u draws without: %s (%x)\n",
				(gllate.job[i].spent + t) * 1000, (Sys_DoubleTime() - gllate.job[i].since) * 1000, gllate.job[i].draws, prog->name, perm);
	}
}

// The permutation to draw with while perm is not there: the one that shares the most with it. Or NULL.
static struct programpermu_s *Shader_LateStandIn(const program_t *prog, unsigned int perm, unsigned int keep)
{
	const unsigned int extra = perm & ~keep;
	struct programpermu_s *best = NULL;
	unsigned int sub = extra, p, bits, bestbits = 0;
	for (;; sub = (sub - 1) & extra)
	{
		p = sub | (perm & keep);
		if (prog->permu[p] && (!p || prog->permu[p] != prog->permu[0]))
		{
			for (bits = 1; p; p &= p - 1)
				bits++;
			if (bits > bestbits)
			{
				bestbits = bits;
				best = prog->permu[sub | (perm & keep)];
			}
		}
		if (!sub)
			return best;
	}
}

// gl_backend.c, a scene draw the next frame repeats, of a permutation that is not there. True: draw with *use, or leave the
// draw out if that is NULL. False: build it now.
qboolean Shader_LatePermutation(program_t *prog, unsigned int perm, qboolean mayleaveout, struct programpermu_s **use)
{
	unsigned int i, slot = GL_LATE_JOBS;
	double t;
	if (!gl_late_programs.ival || !gl_config.arb_parallel_shader_compile || !gllate.from || cls.state != ca_active ||
		(~prog->supportedpermutations & perm) || !prog->name || !prog->permu[0] || Media_Capturing())
		return false;
	t = Sys_DoubleTime();
	if (t < gllate.from)
		return false;
	if (gllate.frame != host_framecount)
	{
		Shader_LatePoll();
		if (prog->permu[perm])
		{
			*use = prog->permu[perm];
			return true;
		}
	}
	*use = Shader_LateStandIn(prog, perm, GL_LATE_KEEP);
	if (!*use && !mayleaveout)
		*use = Shader_LateStandIn(prog, perm, GL_LATE_KEEP & ~PERMUTATION_FOG);	// no hole in the world for the sake of its fog
	if (!*use && !mayleaveout)
		return false;
	for (i = 0; i < GL_LATE_JOBS; i++)
	{
		if (!gllate.job[i].prog)
			slot = min(slot, i);
		else if (gllate.job[i].prog == prog && gllate.job[i].perm == perm)
		{
			gllate.job[i].draws++;
			return true;
		}
	}
	if (slot == GL_LATE_JOBS || gllate.spent >= GL_LATE_SPEND)
		return true;	// started in a later frame
	t = Sys_DoubleTime();
	glsl_nowait = true;
	gllate.job[slot].variant = Shader_BeginPermutation(prog, perm, NULL, false);
	glsl_nowait = false;
	if (!gllate.job[slot].variant)
		return false;
	gllate.job[slot].prog = prog;
	gllate.job[slot].perm = perm;
	gllate.job[slot].draws = 1;
	gllate.job[slot].since = t;
	gllate.job[slot].spent = Sys_DoubleTime() - t;
	gllate.spent += gllate.job[slot].spent;
	gllate.count++;
	return true;
}
#else
static void Shader_LateMapActive(void) {}
static void Shader_LateDrop(const program_t *prog) {}
#endif
