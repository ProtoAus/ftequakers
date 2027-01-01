/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/

// cl_screen.c -- master for refresh, status bar, console, chat, notify, etc

#include "quakedef.h"
#ifdef GLQUAKE
#include "glquake.h"//would prefer not to have this
#endif
#include "shader.h"
#include "gl_draw.h"
#include "fs.h"
#include "r_latewarp.h"	//FTESurf Patch 1928

//name of the current backdrop for the loading screen
char levelshotname[MAX_QPATH];
extern cvar_t con_textsize;


//nettest: r_speeds_dump -- print the r_speeds table to the console instead of only drawing it.
//Reading a 40-row table of microsecond figures off a downscaled screenshot is lossy and slow;
//with -condebug this lands in qconsole.log as exact text, which is what the reconciliation
//arithmetic actually needs.  One-shot: set the flag, next RSpeedShow prints and clears it.
static int rspeed_dumpreq;

/*
FTESurf Patch 273 -- "Framerate (refresh only)" MEANT IT, AND NOBODY READ IT.

RSPEED_TOTALREFRESH is closed around SCR_UpdateScreen alone (cl_main.c:7761).
The listen server gets its OWN bracket around SV_Frame, three of them
(cl_main.c:7457, :7592, :7663), and SV_Frame is called once per Host_Frame
BESIDE the refresh, not inside it.  So the headline framerate this table has
always printed is 1/refresh, and on a listen server -- which is every single
-player session this game has -- it omits the server entirely.

MEASURED on surf_tensor2 at the spawn, post-Patch-271, uncapped.  The refresh
sub-buckets reconcile against their parent, which is how we know Server is the
one sitting outside:

    CSQC Drawing 2590.94 + 2d 256.78 + Present 178.27 + Protocol 3.76
      + overhead 58.92 + setup 0.55 + composite 0.11 + GL reset 3.40
      + Audio 0.58                                    = 3093.31
    Total refresh (reported)                            3094.03   <- closed
    Server                                              1790.68   <- OUTSIDE

    "Framerate (refresh only)"   323 fps
    what the frame actually is   1/(3094+1791) = 205 fps

The user reported "200-300" on this map and the counter said 323.  The counter
was not wrong, it was answering a different question, and the 1790us of server
-- 37% of the frame, the single largest item -- was invisible to every A/B this
project has ever run.  That is why this prints BOTH: the old number stays so
old measurements remain comparable, and the honest one sits under it in caps.

Deliberately just refresh+server rather than a sum over every bucket: those two
are the only top-level brackets in the host frame, and summing the array would
double-count every nested child.  If a third top-level bracket is ever added,
add it here or this line quietly starts lying the same way.
*/
#define RSPEED_REALFRAME(a) ((a)[RSPEED_TOTALREFRESH] + (a)[RSPEED_SERVER] + (a)[RSPEED_SERVERIDLE])	//Patch 782 split the between-frames server out

static void RSpeed_Dump_f(void)
{
	if (r_speeds.ival <= 1)
	{
		Con_Printf("r_speeds_dump: needs r_speeds 2 or higher (the sampler only runs then)\n");
		return;
	}
	rspeed_dumpreq = 1;
}

/*
==================================================
r_budget					FTESurf Patch 782

Where a frame goes, as bars: the CPU's work in groups, what is left of the frame interval as
idle, and the GPU's time per pass from timestamp queries (GLBudget_*, gl_backend.c).  It reads
the rspeeds[] buckets r_speeds 2 reads, as SELF times -- a bucket less the buckets nested in it,
budget_parent below -- so every microsecond lands in exactly one group.  ENGINE_PATCHES.md,
Patch 782, has the tree and what it cannot see.
==================================================
*/
int r_speeds_timing;
double rspeeds_self[RSPEED_MAX];	//us: each bucket's own time: its brackets less the brackets that closed inside them
int rspeed_depth;			//how many brackets are open; reset at the top of each host frame
#define RSPEED_DEPTH 32
static double rspeed_child[RSPEED_DEPTH];	//time of the brackets that closed inside the open one at each depth

static int rspeed_unclosed, rspeed_offthread;	//r_budget_dump's check on the nesting
double RSpeed_Begin(int *depth)
{
	int d;
	if (!r_speeds_timing)
	{
		*depth = -1;
		return 0;
	}
	if (!Sys_IsMainThread())
	{	//a worker's bracket: its time still counts for r_speeds, but it is no part of this thread's nesting
		*depth = -2;
		rspeed_offthread++;
		return Sys_DoubleTime() * 1000000;
	}
	d = rspeed_depth++;
	if (d < RSPEED_DEPTH)
		rspeed_child[d] = 0;
	*depth = d;
	return Sys_DoubleTime() * 1000000;
}
void RSpeed_Finish(int spt, double start, int d)
{
	double elapsed;
	if (d == -2)
	{
		rspeeds[spt] += Sys_DoubleTime() * 1000000 - start;
		return;
	}
	if (d < 0)
		return;	//opened while timing was off
	if (rspeed_depth != d + 1)
		rspeed_unclosed++;
#ifdef GLQUAKE
	if (r_speeds.ival > 2 && qrenderer == QR_OPENGL && qglFinish)
		qglFinish();	//r_speeds 3: each bucket waits for its GPU work too
#endif
	elapsed = Sys_DoubleTime() * 1000000 - start;
	rspeeds[spt] += elapsed;
	if (d < RSPEED_DEPTH)
		rspeeds_self[spt] += max(0, elapsed - rspeed_child[d]);
	rspeed_depth = d;	//also closes whatever opened inside and never closed (an early return)
	if (d > 0 && d-1 < RSPEED_DEPTH)
		rspeed_child[d-1] += elapsed;
}

cvar_t r_budget = CVARFD("r_budget", "0", 0, "Show where each frame's time goes (CPU and graphics card). 0 off, 1 short, 2 by group, 3 full detail.");
cvar_t r_budget_window = CVARFD("r_budget_window", "0.5", 0, "Seconds r_budget averages over.");
static void R_FrameTime_AfterDump(void);	//FTESurf Patch 801
cvar_t r_budget_csqc = CVARFD("r_budget_csqc", "0", 0, "With r_budget on, also break down client game code time by file. Slows the game while on. 0 off, 1 on.");

typedef struct
{
	int b;
	const char *name;
} budgetmember_t;
typedef struct
{
	const char *name;
	float col[3];
	budgetmember_t m[10];
} budgetgroup_t;
//every bucket in exactly one group, as its self time; the CPU's groups sum to its work
#define BUDGET_PREP 3	//the PrepareFrame group, named by map format below
static const budgetgroup_t budget_groups[] =
{
	{"Server: game logic, physics",	{0.35,0.55,1.00},	{{RSPEED_SERVER, "server frames"}, {RSPEED_SERVERIDLE, "between frames"}, {-1}}},
	{"Game client code (CSQC)",		{0.85,0.45,0.85},	{{RSPEED_CSQC_QCVIEW, "QC UpdateView, HUD"}, {RSPEED_CSQC_PREDICT, "prediction"}, {RSPEED_CSQCPHYSICS, "QC physics"}, {RSPEED_CSQCREDRAW, "other"}, {-1}}},
	{"World: walk, entities, lightmaps",{0.35,0.85,0.35},	{{RSPEED_WORLDNODE, "world walking"}, {RSPEED_LINKENTITIES, "entity setup"}, {RSPEED_DYNAMIC, "lightmap updates"}, {-1}}},
	{"Map vis + props (HL2 plugin)",	{1.00,0.60,0.20},	{{RSPEED_WORLDPREPARE, "PrepareFrame"}, {-1}}},
	{"Draw calls (CPU side)",		{0.95,0.85,0.30},	{{RSPEED_OPAQUE, "opaque"}, {RSPEED_TRANSPARENTS, "transparent"}, {RSPEED_RTLIGHTS, "rt lights"}, {RSPEED_SUBMIT, "gl_finish"}, {-1}}},
	{"Shadows",						{0.55,0.40,0.85},	{{RSPEED_FAKESHADOWS, "generate"}, {RSPEED_SHADOW_CLASSIFY, "classify"}, {RSPEED_SHADOW_ENTDRAW, "entity draw"}, {-1}}},
	{"Particles",					{1.00,0.40,0.40},	{{RSPEED_PARTICLES, "script particles"}, {RSPEED_PARTICLESDRAW, "classic"}, {-1}}},
	{"Post-processing",				{0.30,0.85,0.85},	{{RSPEED_POSTPROC, "resolve, effects, bloom"}, {-1}}},
	{"HUD, 2D, this overlay",		{0.85,0.85,0.85},	{{RSPEED_2D, "2d elements"}, {RSPEED_PALETTEFLASHES, "palette flashes"}, {RSPEED_RSPEEDSHOW, "r_budget / r_speeds"}, {-1}}},
	{"Display: swap/vsync, pacing",	{0.55,0.55,0.60},	{{RSPEED_PRESENT, "swap/present"}, {RSPEED_SCR_PACING, "frame pacing"}, {RSPEED_SCR_SETUP, "screen setup"}, {RSPEED_SCR_COMPOSITE, "composite"}, {RSPEED_SCR_BRIGHTEN, "brighten/capture"}, {RSPEED_SCR_RESET, "reset check"}, {RSPEED_TOTALREFRESH, "other refresh"}, {RSPEED_SETUP, "acquire wait"}, {RSPEED_ACQUIRE, "acquire"}, {-1}}},
	{"Input, network, audio",		{0.30,0.70,0.60},	{{RSPEED_INPUT, "input, console"}, {RSPEED_PROTOCOL, "network"}, {RSPEED_AUDIO, "audio"}, {-1}}},
	{"Loading (main thread)",		{0.90,0.30,0.30},	{{RSPEED_MAINTHREAD, "COM_MainThreadWork"}, {-1}}},
	{"Other host work",				{0.40,0.40,0.40},	{{RSPEED_HOSTWORK, "untimed"}, {-1}}},
};
#define BUDGET_GROUPS (sizeof(budget_groups)/sizeof(budget_groups[0]))
//r_budget 1's legend, in budget_groups' order
static const char *budget_groupshort[] = {"server", "csqc", "world", "hl2 props", "draws", "shadows", "particles", "post", "hud", "display", "input/net", "loading", "other"};
static const char *budget_gpushort[GPUB_MAX] = {"other", "cpu wait", "world", "props", "sky", "3d sky", "portals", "shadows", "lights", "transparent", "post", "hud"};
static const char *budget_gpunames[GPUB_MAX] =
{
	"Other: clears, setup",	"Waiting on the CPU",	"World",	"Models & props",	"Sky",	"3D sky (skyroom)",	"Portals & reflections",
	"Shadows",	"RT lights",	"Transparent & effects",	"Post-processing",	"HUD & 2D, with waits on its QC"
};
static const float budget_gpucols[GPUB_MAX][3] =
{
	{0.40,0.40,0.40},	{0.25,0.25,0.30},	{0.35,0.85,0.35},	{1.00,0.60,0.20},	{0.50,0.75,1.00},	{0.40,0.60,0.90},	{0.75,0.60,0.95},
	{0.55,0.40,0.85},	{1.00,1.00,0.70},	{0.95,0.85,0.30},	{0.30,0.85,0.85},	{0.85,0.85,0.85}
};
//the PrepareFrame group is the hl2 plugin only on a Source map; elsewhere it is the engine's own vis and world walk
static const char *R_Budget_GroupName(int i, qboolean shortname)
{
	if (i == BUDGET_PREP && !(cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP)))
		return shortname ? "map vis" : "Map vis + walk (PrepareFrame)";
	return shortname ? budget_groupshort[i] : budget_groups[i].name;
}

#define BUDGET_QCFILES 16	//published, and in the dump
#define BUDGET_QCROWS 10	//on the panel, functions under the first BUDGET_QCFUNCROWS: r_budget 3 fits 1200 px
#define BUDGET_QCFUNCROWS 4
#define BUDGET_QCACC 64
typedef struct
{
	char file[32];
	float ms;
	struct {char name[40]; float ms;} top[3];
} budgetqc_t;
//one window's QC profile, summed per source file (us); the overflow goes to the last slot
static struct {budgetqc_t f[BUDGET_QCACC]; int n;} budget_qcacc;
static qboolean budget_qcprof;	//the CSQC VM is profiling for us; outside `budget`, which is wiped when r_budget comes on

static struct
{
	qboolean on;
	double winstart, lastframe;
	int frames, intervals;
	double interval;			//window sums: seconds between frames
	double cpu[RSPEED_MAX];		//...self microseconds
	double quant[RQUANT_MAX];
	unsigned int prevq[RQUANT_MAX];
	//published averages, per frame
	qboolean valid;
	float frame;				//ms
	float self[RSPEED_MAX];		//us, self time
	float gpu[GPUB_MAX], gputotal, gpubusy;	//ms; busy is the total less "Waiting on the CPU"
	int gpuframes;				//finished frames the GPU figures came from; 0 = none
	float quantavg[RQUANT_MAX];
	qboolean qcfull;			//the window now open started with the profiler on
	int nqc;					//published r_budget_csqc files, busiest first; 0 = none
	float qctotal;				//ms
	budgetqc_t qc[BUDGET_QCFILES];
} budget;

static void R_Budget_QCFunc(void *ctx, const char *func, const char *file, double selfus, double totalus)
{
	char b[sizeof(budget_qcacc.f[0].file)];
	budgetqc_t *f;
	int i, k;
	Q_strncpyz(b, COM_SkipPath(file), sizeof(b));
	COM_StripExtension(b, b, sizeof(b));
	for (i = 0; i < budget_qcacc.n; i++)
		if (!strcmp(budget_qcacc.f[i].file, b))
			break;
	if (i == budget_qcacc.n)
	{
		if (i == BUDGET_QCACC-1)
			Q_strncpyz(b, "(other files)", sizeof(b));
		if (i < BUDGET_QCACC)
		{
			memset(&budget_qcacc.f[i], 0, sizeof(budget_qcacc.f[i]));
			Q_strncpyz(budget_qcacc.f[i].file, b, sizeof(budget_qcacc.f[i].file));
			budget_qcacc.n++;
		}
		else
			i = BUDGET_QCACC-1;
	}
	f = &budget_qcacc.f[i];
	f->ms += selfus;
	for (k = 0; k < 3; k++)
		if (selfus > f->top[k].ms)
		{
			memmove(&f->top[k+1], &f->top[k], sizeof(f->top[0])*(2-k));
			Q_strncpyz(f->top[k].name, func, sizeof(f->top[k].name));
			f->top[k].ms = selfus;
			break;
		}
}
static int QDECL R_Budget_QCSort(const void *a, const void *b)
{
	float d = ((const budgetqc_t*)b)->ms - ((const budgetqc_t*)a)->ms;
	return (d > 0) - (d < 0);
}
//the window's QC profile as per-frame ms; the first window after switching on is partial, so not shown
static void R_Budget_QCPublish(void)
{
	int i, k;
	budget.nqc = 0;
	budget.qctotal = 0;
	if (!budget_qcprof)
	{
		budget.qcfull = false;
		return;
	}
	budget_qcacc.n = 0;
#ifdef CSQC_DAT
	CSQC_EnumProfile(R_Budget_QCFunc, NULL);
#endif
	if (budget.qcfull)
	{
		qsort(budget_qcacc.f, budget_qcacc.n, sizeof(budget_qcacc.f[0]), R_Budget_QCSort);
		for (i = 0; i < budget_qcacc.n; i++)
		{
			for (k = 0; k < 3; k++)
				budget_qcacc.f[i].top[k].ms /= budget.frames * 1000.0;
			budget_qcacc.f[i].ms /= budget.frames * 1000.0;
			budget.qctotal += budget_qcacc.f[i].ms;
			if (i < BUDGET_QCFILES)
				budget.qc[budget.nqc++] = budget_qcacc.f[i];
		}
	}
	budget.qcfull = true;
}
//between QC calls each frame: the profiler runs only while r_budget_csqc shows it
static void R_Budget_QCProfiler(qboolean want)
{
	if (want == budget_qcprof && !want)
		return;
#ifdef CSQC_DAT
	if (CSQC_SetProfiling(want))
	{
		if (want && !budget_qcprof)
			budget.qcfull = false;	//the window now open began unprofiled
		budget_qcprof = want;
	}
	else if (!CSQC_Inited())
		budget_qcprof = false;	//no VM to profile (a map change reloads it with the profiler off)
#else
	budget_qcprof = false;
#endif
}

static qboolean R_Budget_GPUTimers(void)
{
#ifdef GLQUAKE
	return qrenderer == QR_OPENGL && qglQueryCounter;
#else
	return false;
#endif
}

static void R_Budget_Publish(double now)
{
	int i;
	double gsum[GPUB_MAX], gtotal = 0;
	int gn = 0;

	if (budget.frames <= 0)
		return;
	for (i = 0; i < RSPEED_MAX; i++)
		budget.self[i] = budget.cpu[i] / budget.frames;
	for (i = 0; i < RQUANT_MAX; i++)
		budget.quantavg[i] = budget.quant[i] / budget.frames;
	budget.frame = budget.intervals ? budget.interval * 1000 / budget.intervals : 0;

#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL)
		gn = R_BudgetGPUCollect(gsum, &gtotal);
#endif
	budget.gpuframes = gn;
	for (i = 0; i < GPUB_MAX; i++)
		budget.gpu[i] = gn ? gsum[i] / gn : 0;
	budget.gputotal = gn ? gtotal / gn : 0;
	budget.gpubusy = max(0, budget.gputotal - budget.gpu[GPUB_WAIT]);
	R_Budget_QCPublish();
	budget.valid = true;

	budget.winstart = now;
	budget.frames = budget.intervals = 0;
	budget.interval = 0;
	memset(budget.cpu, 0, sizeof(budget.cpu));
	memset(budget.quant, 0, sizeof(budget.quant));
}

//FTESurf Patch 1444: r_budget's window averages hide a single slow frame; this keeps the slowest frames since
//r_frametime_reset, each with its own self time per budget group and what else it did
cvar_t r_spikes = CVARFD("r_spikes", "0", 0, "Debug: keep the slowest frames and what caused them. Use r_frametime_dump to list them. 0 off, 1 on.");
cvar_t r_spikes_over = CVARFD("r_spikes_over", "0", 0, "Debug: with r_spikes, print every frame that took longer than this many milliseconds, when it ended and what it was made of. 0 prints none.");
#define SPIKE_KEEP 8
typedef struct
{
	float ms, at;					//frame interval; realtime
	float grp[BUDGET_GROUPS];		//ms of self time
	float topms;					//the largest single bucket
	unsigned char topg, topm;		//...as budget_groups[topg].m[topm]
	unsigned short compiles, images, packets, views;
	float predms[3], entms;			//FTESurf Patch 1446: SetSolidEntities/TransitionEntities/PredictMove; CSQC_Ent_Update
	float pmms, hookms;				//...inside PredictMove: PM_PlayerMove; CSQC_PredictPlayerMove (the trigger hook)
	float gcms;						//...the QC tempstring collector's main-thread phases (qclib initlib.c)
	unsigned char gcstarts, gcdones;
	unsigned int gcbytes;
	unsigned short entnew, entupd, physents, pmoves, qcpmoves;
	char qcf[3][40];				//r_spikes 2: the frame's three busiest CSQC functions by self time
	float qcms[3];
	float inms[5];					//the input bucket: stdin pipe, message pump, INS_Move+IN_Commands, Cbuf, its slowest line
	float msgms;					//...the slowest window message
	unsigned short msgs, msgid;
	char cmdline[40];				//...the slowest console line
} spike_t;
qboolean r_spikes_on;				//sys_win.c and cl_main.c time the input bucket's steps
double r_spikes_inus[3];			//cl_main.c: SendKeyEvents, INS_Move+IN_Commands, Cbuf_Execute
extern double cmd_spikeus;	//cmd.c
extern char cmd_spikeline[40];
#if defined(_WIN32) && !defined(FTE_SDL) && !defined(FTE_SDL3) && !defined(WINRT)
extern double r_spikes_pipeus, r_spikes_pumpus, r_spikes_msgus;	//sys_win.c
extern unsigned int r_spikes_msgs, r_spikes_msgid;
#endif
static void R_Spikes_InputClear(void)
{
	memset(r_spikes_inus, 0, sizeof(r_spikes_inus));
	cmd_spikeus = 0, *cmd_spikeline = 0;
#if defined(_WIN32) && !defined(FTE_SDL) && !defined(FTE_SDL3) && !defined(WINRT)
	r_spikes_pipeus = r_spikes_pumpus = r_spikes_msgus = 0, r_spikes_msgs = r_spikes_msgid = 0;
#endif
}
static qboolean spk_qcprof;			//r_spikes 2 turned the CSQC profiler on
#ifdef CSQC_DAT
extern unsigned int r_spikes_entnew, r_spikes_entupd, r_spikes_pmoves, r_spikes_qcpmoves;	//pr_csqc.c, FTESurf Patch 1446
extern double r_spikes_entus, r_spikes_predus[3], r_spikes_pmus, r_spikes_hookus;
extern int r_spikes_physents;
extern double pr_gc_mainus;	//qclib initlib.c
extern unsigned int pr_gc_starts, pr_gc_dones;
extern size_t pr_gc_bytes;
#endif
static struct
{
	qboolean on;
	double last, summs, sum[BUDGET_GROUPS];
	unsigned int frames, compiles, images, views;	//the counters' previous readings
	int packets;
	unsigned int gcphases;			//FTESurf Patch 1446: the collector's main-thread phases since reset
	float gcmax, gcframemax;		//...the slowest one, and the slowest frame holding one
	float gcph[12];					//...each one's ms, start positive, finish negative, in order
	spike_t s[SPIKE_KEEP];			//slowest first
} spk;
#ifdef GLQUAKE
void R_MapReadyLate(unsigned int *compiles, unsigned int *images);	//gl_shader.c
#endif
static unsigned short R_Spikes_Delta(unsigned int now, unsigned int *prev)
{	//r_viewstats zeroes its counters and each activation the late ones
	unsigned int d = now >= *prev ? now - *prev : now;
	*prev = now;
	return min(d, 65535);
}
#ifdef CSQC_DAT
static void R_Spikes_QCFunc(void *ctx, const char *func, const char *file, double selfus, double totalus)
{	//keeps the three largest, largest first
	spike_t *f = ctx;
	float ms = selfus / 1000;
	int k;
	for (k = 0; k < 3 && ms <= f->qcms[k]; k++)
		;
	if (k == 3)
		return;
	memmove(&f->qcms[k+1], &f->qcms[k], sizeof(f->qcms[0]) * (2 - k));
	memmove(f->qcf[k+1], f->qcf[k], sizeof(f->qcf[0]) * (2 - k));
	f->qcms[k] = ms;
	Q_strncpyz(f->qcf[k], func ? func : "?", sizeof(f->qcf[k]));
}
#endif
//r_spikes 2 profiles CSQC unless r_budget_csqc owns the profiler (each read resets it)
static qboolean R_Spikes_QCProfile(void)
{
#ifdef CSQC_DAT
	qboolean want = r_spikes.ival >= 2 && !(r_budget.ival && r_budget_csqc.ival);
	if (!CSQC_Inited())
		spk_qcprof = false;	//a map change reloads the VM with the profiler off
	else if (want != spk_qcprof && CSQC_SetProfiling(want))
		spk_qcprof = want;
	return spk_qcprof;
#else
	return false;
#endif
}
static void R_Spikes_Groups(char *out, size_t outsize, const float *grp);
//once a frame, from RSpeedShow before R_Budget_Sample (which clears rspeeds_self when it is on)
static void R_Spikes_Sample(void)
{
	double now = Sys_DoubleTime();
	unsigned int compiles = 0, images = 0, views = 0, i, j, c;
	qboolean qcprof = R_Spikes_QCProfile();
	spike_t f;
	r_spikes_on = !!r_spikes.ival;
	if (!r_spikes.ival)
	{
		spk.on = false;
		return;
	}
#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL)
		R_MapReadyLate(&compiles, &images);
#endif
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN)
	{	//FTESurf Patch 2479: Vulkan's draw-time pipeline compiles (images stay uncounted there)
		unsigned int VKBE_LateCompiles(void);
		compiles = VKBE_LateCompiles();
	}
#endif
	for (i = 1; i < R_MAX_RECURSE; i++)
		views += r_vs_views[i];
	if (!spk.on)
	{
		memset(&spk, 0, sizeof(spk));
		spk.on = true;
		spk.last = now;
		spk.compiles = compiles, spk.images = images, spk.views = views;
		spk.packets = cls.netchan.incoming_sequence;
#ifdef CSQC_DAT
		memset(r_spikes_predus, 0, sizeof(r_spikes_predus));
		r_spikes_entus = 0, r_spikes_entnew = r_spikes_entupd = 0, r_spikes_physents = 0;
		r_spikes_pmoves = r_spikes_qcpmoves = 0, r_spikes_pmus = r_spikes_hookus = 0;
		pr_gc_mainus = 0, pr_gc_starts = pr_gc_dones = 0;
#endif
		R_Spikes_InputClear();
		if (!r_budget.ival)
			memset(rspeeds_self, 0, sizeof(rspeeds_self));
		return;
	}
	memset(&f, 0, sizeof(f));
	f.ms = (now - spk.last) * 1000;
	f.at = now;
	spk.last = now;
	for (i = 0; i < BUDGET_GROUPS; i++)
	{
		for (j = 0; j < countof(budget_groups[i].m) && budget_groups[i].m[j].b >= 0; j++)
		{
			float ms = rspeeds_self[budget_groups[i].m[j].b] / 1000;
			f.grp[i] += ms;
			if (ms > f.topms)
				f.topms = ms, f.topg = i, f.topm = j;
		}
		spk.sum[i] += f.grp[i];
	}
	spk.summs += f.ms;
	spk.frames++;
	f.compiles = R_Spikes_Delta(compiles, &spk.compiles);
	f.images = R_Spikes_Delta(images, &spk.images);
	f.views = R_Spikes_Delta(views, &spk.views);
	f.packets = bound(0, cls.netchan.incoming_sequence - spk.packets, 65535);
	spk.packets = cls.netchan.incoming_sequence;
#ifdef CSQC_DAT
	for (i = 0; i < 3; i++)
		f.predms[i] = r_spikes_predus[i] / 1000, r_spikes_predus[i] = 0;
	f.entms = r_spikes_entus / 1000;
	f.entnew = min(r_spikes_entnew, 65535);
	f.entupd = min(r_spikes_entupd, 65535);
	f.physents = bound(0, r_spikes_physents, 65535);
	f.pmoves = min(r_spikes_pmoves, 65535);
	f.qcpmoves = min(r_spikes_qcpmoves, 65535);
	f.pmms = r_spikes_pmus / 1000, f.hookms = r_spikes_hookus / 1000;
	f.gcms = pr_gc_mainus / 1000, f.gcstarts = min(pr_gc_starts, 255), f.gcdones = min(pr_gc_dones, 255);
	f.gcbytes = min(pr_gc_bytes, 0xffffffffu);
	pr_gc_mainus = 0, pr_gc_starts = pr_gc_dones = 0;
	if (f.gcstarts || f.gcdones)
	{
		if (spk.gcphases < countof(spk.gcph))
			spk.gcph[spk.gcphases] = f.gcstarts ? f.gcms : -f.gcms;
		spk.gcphases += f.gcstarts + f.gcdones;
		spk.gcmax = max(spk.gcmax, f.gcms);
		spk.gcframemax = max(spk.gcframemax, f.ms);
	}
	r_spikes_entus = 0, r_spikes_entnew = r_spikes_entupd = 0, r_spikes_physents = 0;
	r_spikes_pmoves = r_spikes_qcpmoves = 0, r_spikes_pmus = r_spikes_hookus = 0;
	if (qcprof)
		CSQC_EnumProfile(R_Spikes_QCFunc, &f);
#endif
#if defined(_WIN32) && !defined(FTE_SDL) && !defined(FTE_SDL3) && !defined(WINRT)
	f.inms[0] = r_spikes_pipeus / 1000, f.inms[1] = r_spikes_pumpus / 1000;
	f.msgs = min(r_spikes_msgs, 65535), f.msgid = min(r_spikes_msgid, 65535), f.msgms = r_spikes_msgus / 1000;
#else
	f.inms[1] = r_spikes_inus[0] / 1000;
#endif
	f.inms[2] = r_spikes_inus[1] / 1000, f.inms[3] = r_spikes_inus[2] / 1000, f.inms[4] = cmd_spikeus / 1000;
	Q_strncpyz(f.cmdline, cmd_spikeline, sizeof(f.cmdline));
	R_Spikes_InputClear();
	if (!r_budget.ival)
		memset(rspeeds_self, 0, sizeof(rspeeds_self));
	if (r_spikes_over.value > 0 && f.ms > r_spikes_over.value)
	{	//FTESurf Patch 2815: a profiler's samples are matched to the frame by its end (perf record -k CLOCK_MONOTONIC)
		char groups[256];
		double ended = now;
#ifdef __linux__
		struct timespec ts;
		if (!clock_gettime(CLOCK_MONOTONIC, &ts))
			ended = ts.tv_sec + ts.tv_nsec / 1e9;
#endif
		*groups = 0;
		R_Spikes_Groups(groups, sizeof(groups), f.grp);
		Con_Printf("slow frame: %.2f ms, ended %.6f:%s; largest %s %.2f; compiles %u%s%s\n", f.ms, ended, groups,
			budget_groups[f.topg].m[f.topm].name, f.topms, f.compiles, *f.qcf[0] ? "; qc " : "",
			*f.qcf[0] ? va("%s %.2f, %s %.2f, %s %.2f", f.qcf[0], f.qcms[0], f.qcf[1], f.qcms[1], f.qcf[2], f.qcms[2]) : "");
	}
	if (f.ms <= spk.s[SPIKE_KEEP-1].ms)
		return;
	for (c = 0; f.ms <= spk.s[c].ms; c++)
		;
	memmove(&spk.s[c+1], &spk.s[c], sizeof(spk.s[0]) * (SPIKE_KEEP-1 - c));
	spk.s[c] = f;
}
//the largest four of grp[], as "name ms" pairs
static void R_Spikes_Groups(char *out, size_t outsize, const float *grp)
{
	qboolean used[BUDGET_GROUPS] = {0};
	int k, i, best;
	for (k = 0; k < 4; k++)
	{
		for (best = -1, i = 0; i < BUDGET_GROUPS; i++)
			if (!used[i] && (best < 0 || grp[i] > grp[best]))
				best = i;
		if (best < 0 || grp[best] < 0.005)
			break;
		used[best] = true;
		Q_strncatz(out, va("%s %s %.2f", k ? "," : "", R_Budget_GroupName(best, true), grp[best]), outsize);
	}
}
static void R_Spikes_Append(char *out, size_t outsize)
{
	float avg[BUDGET_GROUPS], timed;
	double now = Sys_DoubleTime();
	int i, g;
	if (!spk.on || !spk.frames)
		return;
	for (g = 0; g < BUDGET_GROUPS; g++)
		avg[g] = spk.sum[g] / spk.frames;
	Q_strncatz(out, va("  slowest frames by CPU group (r_spikes, %u frames since reset; ms, largest four):\n    average %6.2f:", spk.frames, spk.summs / spk.frames), outsize);
	R_Spikes_Groups(out, outsize, avg);
	Q_strncatz(out, "\n", outsize);
	Q_strncatz(out, va("    qc tempstring collector: %u main-thread phases, slowest %.2f ms, slowest frame holding one %.2f ms;",
		spk.gcphases, spk.gcmax, spk.gcframemax), outsize);
	for (i = 0; i < (int)min(spk.gcphases, countof(spk.gcph)); i++)
		Q_strncatz(out, va(" %s %.2f", spk.gcph[i] >= 0 ? "start" : "finish", fabs(spk.gcph[i])), outsize);
	Q_strncatz(out, "\n", outsize);
	for (i = 0; i < SPIKE_KEEP && spk.s[i].ms; i++)
	{
		for (timed = 0, g = 0; g < BUDGET_GROUPS; g++)
			timed += spk.s[i].grp[g];
		Q_strncatz(out, va("    %7.2f %5.1f s ago:", spk.s[i].ms, now - spk.s[i].at), outsize);
		R_Spikes_Groups(out, outsize, spk.s[i].grp);
		Q_strncatz(out, va("; largest bucket %s %.2f; untimed %.2f; compiles %u images %u packets %u views %u\n",
			budget_groups[spk.s[i].topg].m[spk.s[i].topm].name, spk.s[i].topms, max(0, spk.s[i].ms - timed),
			spk.s[i].compiles, spk.s[i].images, spk.s[i].packets, spk.s[i].views), outsize);
		Q_strncatz(out, va("          prediction: solids %.2f transition %.2f move %.2f (pmove %.2f, qc hook %.2f; %u physents, %u moves; qc %u moves); csqc ents new %u updated %u in %.2f ms\n",
			spk.s[i].predms[0], spk.s[i].predms[1], spk.s[i].predms[2], spk.s[i].pmms, spk.s[i].hookms, spk.s[i].physents, spk.s[i].pmoves, spk.s[i].qcpmoves,
			spk.s[i].entnew, spk.s[i].entupd, spk.s[i].entms), outsize);
		if (spk.s[i].gcstarts || spk.s[i].gcdones)
			Q_strncatz(out, va("          qc tempstring collector: %.2f ms on this thread (%u start, %u finish; snapshot %u KiB)\n",
				spk.s[i].gcms, spk.s[i].gcstarts, spk.s[i].gcdones, spk.s[i].gcbytes / 1024), outsize);
		if (spk.s[i].inms[0] + spk.s[i].inms[1] + spk.s[i].inms[2] + spk.s[i].inms[3] >= 1)
			Q_strncatz(out, va("          input: stdin %.2f, messages %.2f (%u, slowest 0x%04x %.2f), INS_Move+IN_Commands %.2f, console %.2f (slowest command %.2f: %s)\n",
				spk.s[i].inms[0], spk.s[i].inms[1], spk.s[i].msgs, spk.s[i].msgid, spk.s[i].msgms, spk.s[i].inms[2], spk.s[i].inms[3], spk.s[i].inms[4], spk.s[i].cmdline), outsize);
		if (*spk.s[i].qcf[0])
			Q_strncatz(out, va("          qc self: %s %.2f, %s %.2f, %s %.2f\n", spk.s[i].qcf[0], spk.s[i].qcms[0],
				spk.s[i].qcf[1], spk.s[i].qcms[1], spk.s[i].qcf[2], spk.s[i].qcms[2]), outsize);
	}
}

//once a frame, from RSpeedShow: this frame's buckets into the window
static void R_Budget_Sample(void)
{
	int i;
	double now = Sys_DoubleTime();

	R_Budget_QCProfiler(r_budget.ival && r_budget_csqc.ival);
	if (!r_budget.ival)
	{
		budget.on = budget.valid = false;
		return;
	}
	if (!budget.on)
	{	//switched on: start clean, the counters' history is not this window's
		double discard[GPUB_MAX], dt;
		memset(&budget, 0, sizeof(budget));
		budget.on = true;
		budget.winstart = budget.lastframe = now;
		memset(rspeeds_self, 0, sizeof(rspeeds_self));
		for (i = 0; i < RQUANT_MAX; i++)
			budget.prevq[i] = rquant[i];
#ifdef GLQUAKE
		if (qrenderer == QR_OPENGL)
			R_BudgetGPUCollect(discard, &dt);
#endif
		return;
	}
	for (i = 0; i < RSPEED_MAX; i++)
		budget.cpu[i] += rspeeds_self[i];
	memset(rspeeds_self, 0, sizeof(rspeeds_self));	//ours alone: r_speeds reads the inclusive rspeeds[]
	//unsigned deltas: r_speeds' own sampler may have zeroed rquant since, and it wraps
	for (i = 0; i < RQUANT_MAX; i++)
		budget.quant[i] += (unsigned int)rquant[i] >= budget.prevq[i] ? (unsigned int)rquant[i] - budget.prevq[i] : (unsigned int)rquant[i];
	budget.interval += now - budget.lastframe;
	budget.intervals++;
	budget.lastframe = now;
	budget.frames++;
	if (now - budget.winstart >= bound(0.1, r_budget_window.value, 10))
		R_Budget_Publish(now);
}

//after RSpeedShow is done with them: remember where rquant stands, and keep the counters from wrapping when nothing else resets them
static void R_Budget_Rebase(void)
{
	int i;
	if (!budget.on)
		return;
	if (!r_speeds.ival)
	{
		memset(rspeeds, 0, sizeof(rspeeds));
		memset(rquant, 0, sizeof(rquant));
	}
	for (i = 0; i < RQUANT_MAX; i++)
		budget.prevq[i] = rquant[i];
}

static float R_Budget_Group(const budgetgroup_t *g)
{
	int j;
	float us = 0;
	for (j = 0; j < countof(g->m) && g->m[j].b >= 0; j++)
		us += budget.self[g->m[j].b];
	return us / 1000;
}
static float R_Budget_Work(void)
{
	size_t i;
	float ms = 0;
	for (i = 0; i < BUDGET_GROUPS; i++)
		ms += R_Budget_Group(&budget_groups[i]);
	return ms;
}
//the swap and frame pacing are inside the work brackets but are waits: vsync, or the GPU catching up
static float R_Budget_Busy(float work)
{
	float busy = work - (budget.self[RSPEED_PRESENT] + budget.self[RSPEED_SCR_PACING]) / 1000;
	return (busy > 0) ? busy : 0;
}
static const char *R_Budget_Verdict(float work)
{
	float busy = R_Budget_Busy(work);
	if (budget.frame <= 0)
		return "";
	if (budget.gpuframes && budget.gpubusy > busy && budget.gpubusy > budget.frame * 0.85)
		return "GPU-bound: the GPU is busy nearly the whole frame";
	if (busy > budget.frame * 0.85)
		return "CPU-bound: the CPU is busy nearly the whole frame";
	return "headroom: the frame waits (fps cap, vsync or pacing)";
}

//one row: a label, its milliseconds and share of the frame, and a bar on one scale for all rows
#define BUDGET_SHOWN(ms) ((ms) >= 0.005f)	//rows under this are not drawn: they cost glyphs and say nothing

//text untinted: the 2D colour is also the text's tint, and the last bar's would colour it
static void R_Budget_Text(float x, float y, const char *s, float w, qboolean right)
{
	R2D_ImageColours(1, 1, 1, 1);
	Draw_FunStringWidthFont(font_console, x, y, s, w, right, false);
}

//one row: a label, its milliseconds and share of the frame, and a bar on one scale for all rows
#define BUDGET_LABEL 32		//characters: the longest group name
#define BUDGET_COLS (BUDGET_LABEL + 12)	//label, "%6.2f %3.0f%%", a space
static float budget_adv, budget_w;	//per draw: the console font's advance (its glyphs are narrower than con_textsize, the line height), the panel width
static float budget_bottom;	//FTESurf Patch 2197: where the panel drawn this frame ends
static void R_Budget_Row(float x, float y, float cw, float ms, float scale, const float *col, const char *label, qboolean indent)
{
	float barx = x + BUDGET_COLS*budget_adv, barw = budget_w - BUDGET_COLS*budget_adv, w;
	//one string per row, columns by padding: the console font is fixed-width, and glyph runs are this overlay's whole cost
	R_Budget_Text(x, y, va("^7%s%-*.*s%6.2f %3.0f%%", indent ? "  " : "", indent ? BUDGET_LABEL-2 : BUDGET_LABEL, indent ? BUDGET_LABEL-2 : BUDGET_LABEL,
		label, ms, scale > 0 ? ms*100/scale : 0), BUDGET_COLS*budget_adv, false);
	w = scale > 0 ? barw * ms / scale : 0;
	if (w > barw)
		w = barw;
	if (w > 0)
	{
		R2D_ImageColours(col[0], col[1], col[2], indent ? 0.6 : 0.95);
		R2D_FillBlock(barx, y + 1, max(w, 1), cw - 2);
	}
}

//r_budget 1: the three biggest of a bar's items, each a colour chip, its name and milliseconds
static void R_Budget_Legend(float x, float y, float cw, const char *what, const float *val, const char **name, const float **col, int n)
{
	qboolean used[32];
	float bx = x + 4*cw;
	int k, i, best;

	memset(used, 0, sizeof(used));
	R_Budget_Text(x, y, va("^7%s", what), 4*cw, false);
	for (k = 0; k < 3; k++)
	{
		best = -1;
		for (i = 0; i < n && i < countof(used); i++)
			if (!used[i] && BUDGET_SHOWN(val[i]) && (best < 0 || val[i] > val[best]))
				best = i;
		if (best < 0)
			break;
		used[best] = true;
		R2D_ImageColours(col[best][0], col[best][1], col[best][2], 0.95);
		R2D_FillBlock(bx, y + 2, cw - 4, cw - 4);
		R_Budget_Text(bx + cw, y, va("^7%s %.2f", name[best], val[best]), 18*cw, false);
		bx += (strlen(name[best]) + 8) * cw;
	}
}

static const float budget_qccols[][3] =
{
	{0.85,0.45,0.85},	{0.55,0.75,1.00},	{0.95,0.85,0.30},	{0.35,0.85,0.35},
	{1.00,0.60,0.20},	{0.30,0.85,0.85},	{1.00,0.40,0.40},	{0.70,0.70,0.75}
};
static void R_Budget_Draw(void)
{
	float cw, x = 8, y = 8, w, scale, work, idle, bx, seg, ms, lines;
	int i, j;
	const budgetgroup_t *g;
	static const float idlecol[3] = {0.15,0.15,0.18};

	if (!budget.valid)
		return;
	if (con_textsize.value < 0)
		cw = (-con_textsize.value * vid.height) / vid.pixelheight;
	else
		cw = con_textsize.value;
	if (!cw)
		cw = 8;

	work = R_Budget_Work();
	idle = budget.frame - work;
	if (idle < 0)
		idle = 0;
	scale = max(budget.frame, max(work, budget.gputotal));
	{
		int px, py;
		Font_BeginString(font_console, 0, 0, &px, &py);
		budget_adv = Font_CharWidth(CON_WHITEMASK, '0') * (float)vid.width / vid.rotpixelwidth;
		Font_EndString(font_console);
		if (budget_adv <= 0)
			budget_adv = cw;
	}
	w = budget_w = max(59*cw, BUDGET_COLS*budget_adv + 16*cw);

	//count what will be drawn, so the backdrop fits it
	if (r_budget.ival == 1)
		lines = 2.5 + 2 + 2 + (budget.nqc ? 1 : 0);	//compact: header, the two bars, a legend line for each, and qc's
	else
	{
		lines = 0;
		if (budget.nqc)
		{	//heading, files, then the total and its gap
			lines += 1 + 1.5;
			for (i = 0; i < budget.nqc && i < BUDGET_QCROWS; i++)
				if (BUDGET_SHOWN(budget.qc[i].ms))
				{
					lines++;
					if (r_budget.ival >= 3 && i < BUDGET_QCFUNCROWS)
						for (j = 0; j < 3; j++)
							if (BUDGET_SHOWN(budget.qc[i].top[j].ms))
								lines++;
				}
		}
		lines += 2.5 + 2.5 + 1 + 1 + 1.5 + 1 + 0.5 + 1;	//header, bars, cpu heading, idle, gpu heading, footer
		for (i = 0; i < BUDGET_GROUPS; i++)
		{
			g = &budget_groups[i];
			if (!BUDGET_SHOWN(R_Budget_Group(g)))
				continue;
			lines++;
			if (r_budget.ival >= 3)
				for (j = 0; j < countof(g->m) && g->m[j].b >= 0; j++)
					if (BUDGET_SHOWN(budget.self[g->m[j].b]/1000))
						lines++;
		}
		for (i = 0; i < GPUB_MAX; i++)
			if (budget.gpuframes && BUDGET_SHOWN(budget.gpu[i]))
				lines++;
	}
	R2D_ImageColours(0, 0, 0, 0.6);
	R2D_FillBlock(x - 4, y - 4, w + 8, lines*cw + 8);
	budget_bottom = y + lines*cw + 8;	//FTESurf Patch 2197: r_pipelinehud goes under it

	R_Budget_Text(x, y, va("^3frame %.2f ms  %.0f fps^7   cpu busy %.2f   gpu %s   idle %.2f   ^5panel %.2f",
		budget.frame, budget.frame > 0 ? 1000/budget.frame : 0, R_Budget_Busy(work),
		budget.gpuframes ? va("%.2f", budget.gpubusy) : R_Budget_GPUTimers() ? "..." : "n/a", idle,
		budget.self[RSPEED_RSPEEDSHOW]/1000), w, false);
	y += cw;
	R_Budget_Text(x, y, va("^7%s", R_Budget_Verdict(work)), w, false);
	y += cw*1.5;

	//the frame as two stacked bars on one scale: the CPU's groups then idle, and the GPU's passes
	R_Budget_Text(x, y, "^7cpu", 4*cw, false);
	bx = x + 4*cw;
	for (i = 0; i < BUDGET_GROUPS; i++)
	{
		seg = (w - 4*cw) * R_Budget_Group(&budget_groups[i]) / scale;
		if (seg <= 0)
			continue;
		R2D_ImageColours(budget_groups[i].col[0], budget_groups[i].col[1], budget_groups[i].col[2], 0.95);
		R2D_FillBlock(bx, y + 1, seg, cw - 2);
		bx += seg;
	}
	seg = (w - 4*cw) * idle / scale;
	if (seg > 0)
	{
		R2D_ImageColours(idlecol[0]*2, idlecol[1]*2, idlecol[2]*2, 0.95);
		R2D_FillBlock(bx, y + 1, seg, cw - 2);
	}
	y += cw;
	R_Budget_Text(x, y, "^7gpu", 4*cw, false);
	bx = x + 4*cw;
	for (i = 0; i < GPUB_MAX && budget.gpuframes; i++)
	{
		seg = (w - 4*cw) * budget.gpu[i] / scale;
		if (seg <= 0)
			continue;
		R2D_ImageColours(budget_gpucols[i][0], budget_gpucols[i][1], budget_gpucols[i][2], 0.95);
		R2D_FillBlock(bx, y + 1, seg, cw - 2);
		bx += seg;
	}
	if (r_budget.ival == 1)
	{	//compact: what the colours are, the three biggest items under each bar
		float vals[BUDGET_GROUPS];
		const float *cols[GPUB_MAX > BUDGET_GROUPS ? GPUB_MAX : BUDGET_GROUPS];
		const char *names[BUDGET_GROUPS];
		y += cw;
		for (i = 0; i < BUDGET_GROUPS; i++)
		{
			vals[i] = R_Budget_Group(&budget_groups[i]);
			cols[i] = budget_groups[i].col;
			names[i] = R_Budget_GroupName(i, true);
		}
		R_Budget_Legend(x, y, cw, "cpu", vals, names, cols, BUDGET_GROUPS);
		y += cw;
		if (budget.gpuframes)
		{
			for (i = 0; i < GPUB_MAX; i++)
				cols[i] = budget_gpucols[i];
			R_Budget_Legend(x, y, cw, "gpu", budget.gpu, budget_gpushort, cols, GPUB_MAX);
		}
		if (budget.nqc)
		{
			float qv[BUDGET_QCFILES];
			const char *qn[BUDGET_QCFILES];
			const float *qcol[BUDGET_QCFILES];
			y += cw;
			for (i = 0; i < budget.nqc; i++)
			{
				qv[i] = budget.qc[i].ms;
				qn[i] = budget.qc[i].file;
				qcol[i] = budget_qccols[i % countof(budget_qccols)];
			}
			R_Budget_Legend(x, y, cw, "qc", qv, qn, qcol, budget.nqc);
		}
		R2D_ImageColours(1, 1, 1, 1);
		return;
	}
	y += cw*1.5;

	R_Budget_Text(x, y, va("^3%-*s    ms frame", BUDGET_LABEL, "CPU work by group"), BUDGET_COLS*budget_adv, false);
	y += cw;
	for (i = 0; i < BUDGET_GROUPS; i++)
	{
		g = &budget_groups[i];
		ms = R_Budget_Group(g);
		if (!BUDGET_SHOWN(ms))
			continue;
		R_Budget_Row(x, y, cw, ms, scale, g->col, R_Budget_GroupName(i, false), false);
		y += cw;
		if (r_budget.ival >= 3)
			for (j = 0; j < countof(g->m) && g->m[j].b >= 0; j++)
			{
				ms = budget.self[g->m[j].b]/1000;
				if (!BUDGET_SHOWN(ms))
					continue;
				R_Budget_Row(x, y, cw, ms, scale, g->col, g->m[j].name, true);
				y += cw;
			}
	}
	R_Budget_Row(x, y, cw, idle, scale, idlecol, "Idle (waiting for next frame)", false);
	y += cw*1.5;

	if (budget.nqc)
	{	//on the QC total's scale, so the split shows. Not CSQC's row: QC run from entity setup is under World there
		R_Budget_Text(x, y, va("^3%-*s    ms   qc", BUDGET_LABEL, "CSQC by QC file (profiler on)"), BUDGET_COLS*budget_adv, false);
		y += cw;
		for (i = 0; i < budget.nqc && i < BUDGET_QCROWS; i++)
		{
			const float *col = budget_qccols[i % countof(budget_qccols)];
			if (!BUDGET_SHOWN(budget.qc[i].ms))
				continue;
			R_Budget_Row(x, y, cw, budget.qc[i].ms, budget.qctotal, col, budget.qc[i].file, false);
			y += cw;
			if (r_budget.ival >= 3 && i < BUDGET_QCFUNCROWS)
				for (j = 0; j < 3; j++)
					if (BUDGET_SHOWN(budget.qc[i].top[j].ms))
					{
						R_Budget_Row(x, y, cw, budget.qc[i].top[j].ms, budget.qctotal, col, budget.qc[i].top[j].name, true);
						y += cw;
					}
		}
		R_Budget_Text(x, y, va("^7%-*s%6.2f  (profiled: QC runs slower)", BUDGET_LABEL, "all QC", budget.qctotal), w, false);
		y += cw*1.5;
	}

	if (budget.gpuframes)
	{
		R_Budget_Text(x, y, va("^3%-*s    ms frame", BUDGET_LABEL, "GPU time by pass"), BUDGET_COLS*budget_adv, false);
		y += cw;
		for (i = 0; i < GPUB_MAX; i++)
		{
			if (!BUDGET_SHOWN(budget.gpu[i]))
				continue;
			R_Budget_Row(x, y, cw, budget.gpu[i], scale, budget_gpucols[i], budget_gpunames[i], false);
			y += cw;
		}
	}
	else
	{
		R_Budget_Text(x, y, R_Budget_GPUTimers() ? "^7GPU: waiting for timer results" : "^7GPU: no timer queries on this renderer (GL 3.3 needed)", w, false);
		y += cw;
	}
	y += cw*0.5;
	R_Budget_Text(x, y, va("^7draws %.0f   triangles %.2fM   batches: world %.0f, entity %.0f",
		budget.quantavg[RQUANT_DRAWS], budget.quantavg[RQUANT_PRIMITIVEINDICIES]/3000000, budget.quantavg[RQUANT_WORLDBATCHES], budget.quantavg[RQUANT_ENTBATCHES]), w, false);
	R2D_ImageColours(1, 1, 1, 1);
}

//the same table as text: printed, and put on the clipboard to paste into a report
static void R_Budget_Dump_f(void)
{
	char out[16384], bar[33];
	float work, idle, ms, scale;
	int i, j, n;
	const budgetgroup_t *g;

	if (!budget.valid)
	{
		Con_Printf("r_budget_dump: turn r_budget on and give it %g seconds first\n", r_budget_window.value);
		return;
	}
	work = R_Budget_Work();
	idle = max(0, budget.frame - work);
	scale = max(budget.frame, max(work, budget.gputotal));
#define BUDGET_BAR(v) (n = scale > 0 ? (int)(32*(v)/scale + 0.5) : 0, n = bound(0, n, 32), memset(bar, '#', n), bar[n] = 0, bar)
	*out = 0;
	Q_strncatz(out, va("frame %.2f ms (%.0f fps)  cpu busy %.2f  gpu %s  idle %.2f  panel %.2f  -- %s\n", budget.frame, budget.frame > 0 ? 1000/budget.frame : 0,
		R_Budget_Busy(work), budget.gpuframes ? va("%.2f", budget.gpubusy) : "n/a", idle, budget.self[RSPEED_RSPEEDSHOW]/1000, R_Budget_Verdict(work)), sizeof(out));
	Q_strncatz(out, "CPU work by group                    ms  frame\n", sizeof(out));
	for (i = 0; i < BUDGET_GROUPS; i++)
	{
		g = &budget_groups[i];
		ms = R_Budget_Group(g);
		Q_strncatz(out, va("  %-32s %6.2f %4.0f%% %s\n", R_Budget_GroupName(i, false), ms, scale > 0 ? ms*100/scale : 0, BUDGET_BAR(ms)), sizeof(out));
		for (j = 0; j < countof(g->m) && g->m[j].b >= 0; j++)
			if (budget.self[g->m[j].b] > 0)
				Q_strncatz(out, va("      %-28s %6.2f\n", g->m[j].name, budget.self[g->m[j].b]/1000), sizeof(out));
	}
	Q_strncatz(out, va("  %-32s %6.2f %4.0f%% %s\n", "Idle (waiting for next frame)", idle, scale > 0 ? idle*100/scale : 0, BUDGET_BAR(idle)), sizeof(out));
	if (budget.gpuframes)
	{
		Q_strncatz(out, "GPU time by pass\n", sizeof(out));
		for (i = 0; i < GPUB_MAX; i++)
			Q_strncatz(out, va("  %-32s %6.2f %4.0f%% %s\n", budget_gpunames[i], budget.gpu[i], scale > 0 ? budget.gpu[i]*100/scale : 0, BUDGET_BAR(budget.gpu[i])), sizeof(out));
	}
	else
		Q_strncatz(out, "GPU: no timer results\n", sizeof(out));
	if (budget.nqc)
	{
		Q_strncatz(out, va("CSQC by QC file (profiled, QC runs slower)   ms   qc  -- all QC %.2f ms\n", budget.qctotal), sizeof(out));
		for (i = 0; i < budget.nqc; i++)
		{
			ms = budget.qc[i].ms;
			Q_strncatz(out, va("  %-32s %6.2f %4.0f%%\n", budget.qc[i].file, ms, budget.qctotal > 0 ? ms*100/budget.qctotal : 0), sizeof(out));
			for (j = 0; j < 3; j++)
				if (budget.qc[i].top[j].ms > 0)
					Q_strncatz(out, va("      %-28s %6.3f\n", budget.qc[i].top[j].name, budget.qc[i].top[j].ms), sizeof(out));
		}
	}
	Q_strncatz(out, va("draws %.0f  triangles %.2fM  batches world %.0f entity %.0f  (%s, %s)\n", budget.quantavg[RQUANT_DRAWS],
		budget.quantavg[RQUANT_PRIMITIVEINDICIES]/3000000, budget.quantavg[RQUANT_WORLDBATCHES], budget.quantavg[RQUANT_ENTBATCHES],
		cl.worldmodel ? cl.worldmodel->name : "no map", version_string()), sizeof(out));
	Q_strncatz(out, va("timers since the last dump: %i closed with others still open inside, %i off the main thread\n", rspeed_unclosed, rspeed_offthread), sizeof(out));
	rspeed_unclosed = rspeed_offthread = 0;
#undef BUDGET_BAR
	{	//a line at a time: one Con_Printf of the whole table is cut at its print buffer
		char *line = out, *nl;
		while ((nl = strchr(line, '\n')))
		{
			Con_Printf("%.*s\n", (int)(nl - line), line);
			line = nl + 1;
		}
	}
	Sys_SaveClipboard(CBT_CLIPBOARD, out);
	Con_Printf("r_budget_dump: copied to the clipboard\n");
	budget.lastframe = Sys_DoubleTime();
	R_FrameTime_AfterDump();
}

//FTESurf Patch 801: r_frametime. One sample per rendered frame, from RSpeedShow. The graph keeps the
//slowest frame of each column's slice, so a spike is never averaged away; the lows come from a
//histogram updated as frames arrive and expire, so computing them never costs a frame of its own.
cvar_t r_frametime = CVARFD("r_frametime", "0", 0, "Show a frame time graph with fps and stutter lows. Green is normal, yellow slow, red a stutter. 0 off, 1 on.");
cvar_t r_frametime_seconds = CVARFD("r_frametime_seconds", "10", 0, "How many seconds the r_frametime graph covers.");
cvar_t r_frametime_window = CVARFD("r_frametime_window", "30", 0, "Seconds the r_frametime averages and lows cover, from 1 to 120.");

#define FT_RING 65536		//frames the window can hold: 120 s at 546 fps; past that the oldest go early
#define FT_BINMS 0.05f
#define FT_BINS 4000		//0.05 ms bins to 200 ms; the last also takes every slower frame, its exact times summed
#define FT_COLS 300
#define FT_WORST 8			//listed by the dump
#define FT_KEEP 64			//the window's slowest, kept exactly (with where the view was, when known)
#define FT_STUTTER 2.5f		//times the median
#define FT_EYE 64			//PM_VIEW_OFS standing: setpos takes the origin, the view is above it
typedef struct {float ms, at; vec3_t org, ang; qboolean known; int slot;} ftbad_t;
static struct
{
	qboolean on;
	double base, last;			//realtime when switched on, and of the previous frame
	float ms[FT_RING], at[FT_RING];	//each frame in the window, and when (s since base)
	int head, count;
	int bins[FT_BINS];
	double excludedms;			//focus-idle intervals since reset (not a rolling-window total)
	unsigned int excluded;
	double sum, oversum;		//ms: the window's, and the last bin's
	float colmax[FT_COLS];
	int colcount[FT_COLS];
	int col;
	double colstart;
	double nextstats;
	float avg, median, low1, low01, worst;	//ms
	float fps1;					//FTESurf Patch 872: frames in the last second, show_fps' clock
	int stutters;
	ftbad_t bad[FT_KEEP];		//slowest first
} ft;

static int R_FrameTime_Bin(float ms)
{
	int b;
	if (ms >= (FT_BINS-1) * FT_BINMS)
		return FT_BINS-1;
	b = ms / FT_BINMS;
	return b < FT_BINS-1 ? b : FT_BINS-1;
}
static qboolean R_FrameTime_Drop(void)
{
	int t = (ft.head - ft.count) & (FT_RING-1), b = R_FrameTime_Bin(ft.ms[t]), i;
	qboolean rebuild = false;
	for (i = 0; i < FT_KEEP && ft.bad[i].ms; i++)
		if (ft.bad[i].slot == t)
			rebuild = true;
	ft.bins[b]--;
	ft.sum -= ft.ms[t];
	if (b == FT_BINS-1)
		ft.oversum -= ft.ms[t];
	ft.count--;
	return rebuild;
}
//when one of the kept slowest leaves the window, the next may be in the ring but not the list: take
//them from the ring again. Rebuild before writing a new slot so retained camera identities stay exact.
//Equal times keep the newest frames, so steady pacing does not rebuild on every oldest-frame eviction.
static void R_FrameTime_Rebuild(void)
{
	static ftbad_t old[FT_KEEP];
	int i, j, k;
	float ms;
	memcpy(old, ft.bad, sizeof(old));
	memset(ft.bad, 0, sizeof(ft.bad));
	for (i = 0; i < ft.count; i++)
	{
		k = (ft.head - ft.count + i) & (FT_RING-1);
		ms = ft.ms[k];
		if (ms < ft.bad[FT_KEEP-1].ms)
			continue;
		for (j = 0; ms < ft.bad[j].ms; j++)
			;
		memmove(&ft.bad[j+1], &ft.bad[j], sizeof(ft.bad[0]) * (FT_KEEP-1 - j));
		memset(&ft.bad[j], 0, sizeof(ft.bad[j]));
		ft.bad[j].ms = ms;
		ft.bad[j].at = ft.at[k];
		ft.bad[j].slot = k;
	}
	for (j = 0; j < FT_KEEP && ft.bad[j].ms; j++)
		for (i = 0; i < FT_KEEP && old[i].ms; i++)
			if (old[i].known && old[i].slot == ft.bad[j].slot)
			{
				ft.bad[j] = old[i];
				break;
			}
}
//the last bin's frames, slowest first: exact from bad[] (they are the window's slowest), then its mean
static float R_FrameTime_Over(int fromtop)
{
	int nb, n = ft.bins[FT_BINS-1];
	double sb = 0;
	for (nb = 0; nb < FT_KEEP && ft.bad[nb].ms >= (FT_BINS-1) * FT_BINMS; nb++)
		sb += ft.bad[nb].ms;
	nb = min(nb, n);
	if (fromtop < nb)
		return ft.bad[fromtop].ms;
	return n > nb ? (ft.oversum - sb) / (n - nb) : 0;
}
//the mean of the slowest n frames, walking the histogram down (a bin's frames count at its middle)
static float R_FrameTime_Slowest(int n)
{
	int b, c, k, left = n;
	double s = 0;
	for (b = FT_BINS-1; b >= 0 && left > 0; b--)
	{
		if (!ft.bins[b])
			continue;
		c = min(ft.bins[b], left);
		if (b == FT_BINS-1)
			for (k = 0; k < c; k++)
				s += R_FrameTime_Over(k);
		else
			s += c * (b + 0.5) * FT_BINMS;
		left -= c;
	}
	return n > left ? s / (n - left) : 0;
}
static void R_FrameTime_Stats(void)
{
	int b, c = 0, half = ft.count / 2, over, i, k;
	float stut, since;
	double s1 = 0;
	ft.avg = ft.count ? ft.sum / ft.count : 0;
	//FTESurf Patch 872: the last second's rate, newest first (the window's average is the
	//headline Lex found 163 against show_fps' 45 at the same moment)
	since = ft.at[(ft.head - 1) & (FT_RING-1)] - 1;
	for (i = 0; i < ft.count; i++)
	{
		k = (ft.head - 1 - i) & (FT_RING-1);
		if (ft.at[k] < since)
			break;
		s1 += ft.ms[k];
	}
	ft.fps1 = s1 > 0 ? i * 1000 / s1 : 0;
	for (b = 0; b < FT_BINS; b++)
		if ((c += ft.bins[b]) > half)
			break;
	ft.median = (min(b, FT_BINS-1) + 0.5) * FT_BINMS;
	ft.low1 = R_FrameTime_Slowest(max(1, ft.count / 100));
	ft.low01 = R_FrameTime_Slowest(max(1, ft.count / 1000));
	ft.worst = ft.bad[0].ms;
	stut = ft.median * FT_STUTTER;
	for (over = 0, b = R_FrameTime_Bin(stut) + 1; b < FT_BINS; b++)
		over += ft.bins[b];
	ft.stutters = over;
}
//unfocused with cl_idlefps on, the engine paces frames to it on purpose (CL_Frame's idle); unfocused
//with it at 0 (the rig, a stream with OBS focused) they are real frames and count
static qboolean R_FrameTime_Throttled(void)
{
	static cvar_t *idlefps;
	if (vid.activeapp)
		return false;
	if (!idlefps)
		idlefps = Cvar_FindVar("cl_idlefps");
	return idlefps && idlefps->value > 0;
}
static void R_FrameTime_SampleAt(double now)
{
	double window, span;
	float ms, at;
	int b, i;
	qboolean rebuild = false;

	if (CL_NetCapture_Active())
		CL_NetCapture_Frame(now, R_FrameTime_Throttled());

	//FTESurf Patch 1901: net_graph's lows come from here too, from frames in a game only, so a map load
	//(loading-screen frames) starts its window clean; r_frametime keeps every frame as before
	if (!r_frametime.ival && ((!net_graph.ival && !r_pipelinehud.ival) || cls.state != ca_active))	//P2197: r_pipelinehud's too
	{
		ft.on = false;
		return;
	}
	if (!ft.on)
	{
		memset(&ft, 0, sizeof(ft));
		ft.on = true;
		ft.base = ft.last = ft.colstart = now;
		return;
	}
	if (R_FrameTime_Throttled())
	{
		if (now > ft.last)
		{
			ft.excluded++;
			ft.excludedms += (now - ft.last) * 1000;
		}
		ft.last = now;
		return;
	}
	ms = (now - ft.last) * 1000;
	if (ms <= 0)
		return;	//a present from before the last reset or dump
	ft.last = now;
	at = now - ft.base;

	window = bound(1, r_frametime_window.value, 120);
	while (ft.count && at - ft.at[(ft.head - ft.count) & (FT_RING-1)] > window)
		if (R_FrameTime_Drop())
			rebuild = true;
	if (ft.count == FT_RING)
		if (R_FrameTime_Drop())
			rebuild = true;
	if (rebuild)
		R_FrameTime_Rebuild();
	ft.ms[ft.head] = ms;
	ft.at[ft.head] = at;
	ft.head = (ft.head + 1) & (FT_RING-1);
	ft.count++;
	b = R_FrameTime_Bin(ms);
	ft.bins[b]++;
	ft.sum += ms;
	if (b == FT_BINS-1)
		ft.oversum += ms;

	//the window's slowest, and where the view was for each
	if (ms >= ft.bad[FT_KEEP-1].ms)
	{
		for (i = 0; ms < ft.bad[i].ms; i++)
			;
		memmove(&ft.bad[i+1], &ft.bad[i], sizeof(ft.bad[0]) * (FT_KEEP-1 - i));
		ft.bad[i].ms = ms;
		ft.bad[i].at = at;
		ft.bad[i].slot = (ft.head - 1) & (FT_RING-1);
		VectorCopy(r_refdef.vieworg, ft.bad[i].org);
		ft.bad[i].org[2] -= FT_EYE;
		VectorCopy(r_refdef.viewangles, ft.bad[i].ang);
		ft.bad[i].known = true;
	}

	//the graph's columns: a new one each slice; a gap leaves the ones it spans empty
	span = bound(1, r_frametime_seconds.value, 120) / FT_COLS;
	for (i = 0; now - ft.colstart >= span && i < FT_COLS; i++)
	{
		ft.col = (ft.col + 1) % FT_COLS;
		ft.colmax[ft.col] = 0;
		ft.colcount[ft.col] = 0;
		ft.colstart += span;
	}
	if (now - ft.colstart >= span)
		ft.colstart = now;
	ft.colmax[ft.col] = max(ft.colmax[ft.col], ms);
	ft.colcount[ft.col]++;

	if (now >= ft.nextstats)
	{
		R_FrameTime_Stats();
		ft.nextstats = now + 0.25;
	}
}
static void R_FrameTime_Draw(void)
{
	float cw, gw, colw, gh = 120, x, y, scale, v, h;
	static const float nice[] = {2, 5, 10, 15, 20, 30, 50, 100, 200, 500, 1000};
	int i, c;

	if (!ft.on || !ft.count)
		return;
	cw = (con_textsize.value < 0) ? (-con_textsize.value * vid.height) / vid.pixelheight : con_textsize.value;
	if (!cw)
		cw = 8;
	gw = bound(FT_COLS, vid.width - 24, 2*FT_COLS);
	colw = gw / FT_COLS;
	x = vid.width - gw - 12;
	y = 130;
	if (r_budget.ival && 8 + budget_w + 12 > x)
		y = vid.height - gh - 3*cw - 72;	//r_budget's panel is under the top right: go to the bottom
	for (i = 0, scale = 0; i < countof(nice) && !scale; i++)
		if (nice[i] >= ft.median * 3)
			scale = nice[i];
	if (!scale)
		scale = nice[countof(nice)-1];

	R2D_ImageColours(0, 0, 0, 0.6);
	R2D_FillBlock(x - 4, y - 4, gw + 8, gh + 4*cw + 8);
	R2D_ImageColours(1, 1, 1, 1);
	Draw_FunStringWidthFont(font_console, x, y, va("^3frametime est.^7 %.0f fps  %gs avg %.0f", ft.fps1, bound(1, r_frametime_window.value, 120), ft.avg > 0 ? 1000/ft.avg : 0), gw, false, false);
	Draw_FunStringWidthFont(font_console, x, y + cw, va("^31%% tail %.0f  0.1%% tail %.0f", ft.low1 > 0 ? 1000/ft.low1 : 0, ft.low01 > 0 ? 1000/ft.low01 : 0), gw, false, false);
	R2D_ImageColours(1, 1, 1, 1);
	Draw_FunStringWidthFont(font_console, x, y + 2*cw, va("^7median %.2f ms  worst %.1f  ^1stutters %i^7/%gs  top %g", ft.median, ft.worst, ft.stutters, bound(1, r_frametime_window.value, 120), scale), gw, false, false);
	y += 3*cw + 4;

	//oldest on the left; each column the slowest frame of its slice
	for (i = 0; i < FT_COLS; i++)
	{
		c = (ft.col + 1 + i) % FT_COLS;
		if (!ft.colcount[c])
			continue;
		v = ft.colmax[c];
		h = min(v / scale, 1) * gh;
		if (v > ft.median * FT_STUTTER)
			R2D_ImageColours(1.0, 0.25, 0.25, 0.95);
		else if (v > ft.median * 1.5)
			R2D_ImageColours(0.95, 0.85, 0.3, 0.95);
		else
			R2D_ImageColours(0.35, 0.85, 0.35, 0.9);
		R2D_FillBlock(x + i*colw, y + gh - h, colw, max(h, 1));
	}
	//the median and the stutter line
	R2D_ImageColours(1, 1, 1, 0.5);
	R2D_FillBlock(x, y + gh - min(ft.median / scale, 1) * gh, gw, 1);
	R2D_ImageColours(1, 0.25, 0.25, 0.5);
	R2D_FillBlock(x, y + gh - min(ft.median * FT_STUTTER / scale, 1) * gh, gw, 1);
	R2D_ImageColours(1, 1, 1, 1);
}
//FTESurf Patch 1901: net_graph's first line, from the same window and the same estimates as r_frametime
qboolean R_FrameTime_Lows(float *fps1, float *low1, float *low01, float *median)
{
	if (!ft.on || !ft.count)
		return false;
	*fps1 = ft.fps1;
	*low1 = ft.low1 > 0 ? 1000 / ft.low1 : 0;
	*low01 = ft.low01 > 0 ? 1000 / ft.low01 : 0;
	*median = ft.median;
	return true;
}
/*
FTESurf Patch 2197: r_pipelinehud. Each frame is followed from its input read to the moment the compositor showed it:
cl_main.c stamps the input read, gl_screen.c the swap and (from GL timestamp queries, read back late) when the GPU
finished the frame, and the Wayland backend the presentation feedback (shown, discarded, refresh, flags). A frame is
folded into the averages once it is PH_SETTLE frames old, so late feedback still lands; the averages are published
twice a second.
*/
#define PH_RING		64
#define PH_SETTLE	24
pipelineinfo_t pipelineinfo = {.syncobj = -1, .tearing = -1};
static struct
{
	struct
	{
		unsigned int frame;
		double input, swapstart, swapend, gpudone, gpuspan, shown, refresh;
		double look;	//FTESurf Patch 2696: r_latewarp's later mouse read, 0 if this frame had none
		float behind;
		unsigned int flags;
		int state;	//0 waiting, 1 shown, 2 discarded
	} f[PH_RING];
	unsigned int frame;		//the frame being built
	qboolean on;
	double nextpub, lastshown;
	//this window's sums
	int n, ngpu, nshown, ndiscard, nzerocopy, nvsync, nhwclock, nlat, nrefresh, nvarrefresh, ninterval;
	double cpu, swap, gpuspan, gpulag, display, lat, latmax, refresh, interval, intervalmax, behind, behindmax, span;
	double lcpu, lgpu;	//the shown frames' own parts, so the split adds up to their latency
	int nlook, nlookgpu;	//Patch 2696
	double look, looklatmax, lookgpu;
	//the published averages
	struct
	{
		qboolean have, havegpu, havepresent;
		float cpu, swap, gpuspan, gpulag, display, lat, latmax, refreshms, interval, intervalmax, behind, behindmax;
		float lcpu, lgpu;
		float look, lookmax, lookgpu;
		float shownps, discardps, zerocopy, vsync, hwclock;
		qboolean varrefresh;
	} pub;
} ph;

qboolean R_PipelineHud_Active(void)
{
	return ph.on;
}
unsigned int R_PipelineHud_Frame(void)
{
	return ph.frame;
}
static void R_PipelineHud_Fold(unsigned int frame)
{
	int s = frame % PH_RING;
	double end;
	if (ph.f[s].frame != frame || ph.f[s].swapstart <= 0 || ph.f[s].input <= 0)
		return;
	ph.n++;
	ph.cpu += max(0, ph.f[s].swapstart - ph.f[s].input);
	ph.swap += max(0, ph.f[s].swapend - ph.f[s].swapstart);
	ph.behind += ph.f[s].behind;
	ph.behindmax = max(ph.behindmax, ph.f[s].behind);
	end = ph.f[s].swapend;
	if (ph.f[s].gpudone > 0)
	{
		ph.ngpu++;
		ph.gpuspan += ph.f[s].gpuspan;
		ph.gpulag += max(0, ph.f[s].gpudone - ph.f[s].swapstart);
		end = max(end, ph.f[s].gpudone);
		if (ph.f[s].look > 0)
		{
			ph.nlookgpu++;
			ph.lookgpu += max(0, ph.f[s].gpudone - ph.f[s].look);
		}
	}
	if (ph.f[s].state == 1)
	{
		ph.nshown++;
		ph.nzerocopy += !!(ph.f[s].flags & 8);	//wp_presentation_feedback kind: zero_copy (scanned out from our buffer)
		ph.nvsync += !!(ph.f[s].flags & 1);		//vsync: shown at a refresh, not torn
		ph.nhwclock += !!(ph.f[s].flags & 2);
		if (ph.f[s].refresh > 0)
			ph.nrefresh++, ph.refresh += ph.f[s].refresh;
		else
			ph.nvarrefresh++;	//no useful refresh prediction; not proof of VRR
		if (ph.f[s].shown >= ph.f[s].swapstart)
		{	//input -> swap (cpu) -> the frame finished, swap or GPU, whichever came last (gpu) -> shown (display);
			//the finish is held between the swap and the showing, which GPU-clock calibration error could cross
			double fin = bound(ph.f[s].swapstart, end, ph.f[s].shown);
			ph.nlat++;
			ph.lat += ph.f[s].shown - ph.f[s].input;
			if (ph.f[s].look > 0)
			{
				ph.nlook++;
				ph.look += ph.f[s].shown - ph.f[s].look;
				ph.looklatmax = max(ph.looklatmax, ph.f[s].shown - ph.f[s].look);
			}
			ph.latmax = max(ph.latmax, ph.f[s].shown - ph.f[s].input);
			ph.lcpu += ph.f[s].swapstart - ph.f[s].input;
			ph.lgpu += fin - ph.f[s].swapstart;
			ph.display += ph.f[s].shown - fin;
		}
		if (ph.lastshown > 0 && ph.f[s].shown > ph.lastshown && ph.f[s].shown - ph.lastshown < 0.5)
		{
			ph.ninterval++;
			ph.interval += ph.f[s].shown - ph.lastshown;
			ph.intervalmax = max(ph.intervalmax, ph.f[s].shown - ph.lastshown);
		}
		if (ph.f[s].shown > ph.lastshown)
			ph.lastshown = ph.f[s].shown;
	}
	else if (ph.f[s].state == 2)
		ph.ndiscard++;
}
static void R_PipelineHud_Publish(double now)
{
	double span = now - (ph.nextpub - 0.5);
	memset(&ph.pub, 0, sizeof(ph.pub));
	if (ph.n)
	{
		ph.pub.have = true;
		ph.pub.cpu = ph.cpu * 1000 / ph.n;
		ph.pub.swap = ph.swap * 1000 / ph.n;
		ph.pub.behind = ph.behind / ph.n;
		ph.pub.behindmax = ph.behindmax;
	}
	if (ph.ngpu)
	{
		ph.pub.havegpu = true;
		ph.pub.gpuspan = ph.gpuspan * 1000 / ph.ngpu;
		ph.pub.gpulag = ph.gpulag * 1000 / ph.ngpu;
	}
	ph.pub.lookgpu = ph.nlookgpu ? ph.lookgpu * 1000 / ph.nlookgpu : 0;	//Patch 2696
	if (ph.nshown + ph.ndiscard && span > 0)
	{
		ph.pub.havepresent = true;
		if (ph.nlook)
		{
			ph.pub.look = ph.look * 1000 / ph.nlook;
			ph.pub.lookmax = ph.looklatmax * 1000;
		}
		ph.pub.shownps = ph.nshown / span;
		ph.pub.discardps = ph.ndiscard / span;
		if (ph.nshown)
		{
			ph.pub.zerocopy = ph.nzerocopy * 100.0 / ph.nshown;
			ph.pub.vsync = ph.nvsync * 100.0 / ph.nshown;
			ph.pub.hwclock = ph.nhwclock * 100.0 / ph.nshown;
		}
		ph.pub.refreshms = ph.nrefresh ? ph.refresh * 1000 / ph.nrefresh : 0;
		ph.pub.varrefresh = ph.nvarrefresh > ph.nrefresh;
		if (ph.nlat)
		{
			ph.pub.lat = ph.lat * 1000 / ph.nlat;
			ph.pub.latmax = ph.latmax * 1000;
			ph.pub.display = ph.display * 1000 / ph.nlat;
			ph.pub.lcpu = ph.lcpu * 1000 / ph.nlat;
			ph.pub.lgpu = ph.lgpu * 1000 / ph.nlat;
		}
		if (ph.ninterval)
		{
			ph.pub.interval = ph.interval * 1000 / ph.ninterval;
			ph.pub.intervalmax = ph.intervalmax * 1000;
		}
	}
	ph.n = ph.ngpu = ph.nshown = ph.ndiscard = ph.nzerocopy = ph.nvsync = ph.nhwclock = ph.nlat = ph.nrefresh = ph.nvarrefresh = ph.ninterval = 0;
	ph.cpu = ph.swap = ph.gpuspan = ph.gpulag = ph.display = ph.lat = ph.latmax = ph.refresh = ph.interval = ph.intervalmax = ph.behind = ph.behindmax = 0;
	ph.lcpu = ph.lgpu = 0;
	ph.nlook = ph.nlookgpu = 0;
	ph.look = ph.looklatmax = ph.lookgpu = 0;
}
void R_PipelineHud_FrameInput(void)
{
	double now;
	int s;
	ph.on = !!r_pipelinehud.ival;
	if (!ph.on)
		return;
	now = Sys_DoubleTime();
	if (ph.frame >= PH_SETTLE)
		R_PipelineHud_Fold(ph.frame - PH_SETTLE);
	if (now >= ph.nextpub)
	{
		if (ph.nextpub > 0)
			R_PipelineHud_Publish(now);
		ph.nextpub = now + 0.5;
	}
	ph.frame++;
	s = ph.frame % PH_RING;
	memset(&ph.f[s], 0, sizeof(ph.f[s]));
	ph.f[s].frame = ph.frame;
	ph.f[s].input = now;
}
//FTESurf Patch 2696: r_latewarp read the mouse again for the frame being built. Input to shown counts from the frame's
//first read, which is what clicks and movement get; turning the view gets this one.
void R_PipelineHud_LateLook(double when)
{
	int s = ph.frame % PH_RING;
	if (ph.on && ph.f[s].frame == ph.frame)
		ph.f[s].look = when;
}
void R_PipelineHud_Swap(double swapstart, double swapend, float gpubehind)
{
	int s = ph.frame % PH_RING;
	if (!ph.on || ph.f[s].frame != ph.frame)
		return;
	ph.f[s].swapstart = swapstart;
	ph.f[s].swapend = swapend;
	ph.f[s].behind = gpubehind;
}
void R_PipelineHud_GPUDone(unsigned int frame, double cpudone, double gpuspan)
{
	int s = frame % PH_RING;
	if (ph.f[s].frame != frame)
		return;
	ph.f[s].gpudone = cpudone;
	ph.f[s].gpuspan = gpuspan;
}
void R_PipelineHud_Presented(unsigned int frame, double shown, double refresh, unsigned int flags)
{
	int s = frame % PH_RING;
	if (ph.f[s].frame != frame)
		return;
	ph.f[s].state = 1;
	ph.f[s].shown = shown;
	ph.f[s].refresh = refresh;
	ph.f[s].flags = flags;
}
void R_PipelineHud_Discarded(unsigned int frame)
{
	int s = frame % PH_RING;
	if (ph.f[s].frame == frame)
		ph.f[s].state = 2;
}

#if (defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))) && !defined(FTE_SDL)
const char *Sys_FramePacing_Describe(void);	//sys_linux.c / sys_win.c
#endif
//the HUD's lines; also r_pipelinehud_dump's text
static int R_PipelineHud_Lines(char lines[][256], int maxlines, qboolean full)
{
	extern cvar_t vid_vsync, cl_maxfps, vid_multisample, r_renderscale;
	static cvar_t *latewarp;
	float fps1, low1, low01, median;
	int n = 0;
	const char *desk = getenv("XDG_CURRENT_DESKTOP");
	const char *pacing = "";
	qboolean nvidia = false;
#ifdef GLQUAKE
	extern const char *gl_vendor, *gl_renderer, *gl_version;
	if (qrenderer == QR_OPENGL && gl_vendor)
		nvidia = !!strstr(gl_vendor, "NVIDIA");
#endif
#if (defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))) && !defined(FTE_SDL)
	pacing = Sys_FramePacing_Describe();
#endif
	if (!latewarp)
		latewarp = Cvar_FindVar("r_latewarp");

	//what draws, and where it goes
#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL)
		Q_snprintfz(lines[n++], 256, "^3OpenGL^7 %s  ^3via^7 %s%s%s", gl_renderer?gl_renderer:"?",
			currentrendererstate.renderer?currentrendererstate.renderer->description:"?",
			(pipelineinfo.winsys && desk && *desk)?"  ^3desktop^7 ":"", (pipelineinfo.winsys && desk)?desk:"");
	else
#endif
	if (qrenderer == QR_VULKAN && pipelineinfo.vkdevice)	//FTESurf Patch 2204: the GPU, as GL's line
		Q_snprintfz(lines[n++], 256, "^3Vulkan^7 %s  ^3via^7 %s%s%s%s%s", pipelineinfo.vkdevice,
			currentrendererstate.renderer?currentrendererstate.renderer->description:"?",
			(pipelineinfo.winsys && desk && *desk)?"  ^3desktop^7 ":"", (pipelineinfo.winsys && desk)?desk:"",
			pipelineinfo.vkpresent?"  ^3present mode^7 ":"", pipelineinfo.vkpresent?pipelineinfo.vkpresent:"");
	else
		Q_snprintfz(lines[n++], 256, "^3%s^7%s%s", currentrendererstate.renderer?currentrendererstate.renderer->description:"?",
			pipelineinfo.vkpresent?"  ^3present mode^7 ":"", pipelineinfo.vkpresent?pipelineinfo.vkpresent:"");
	if (n < maxlines)
		Q_snprintfz(lines[n++], 256, "^3%ix%i^7 %s%s  ^3msaa^7 %s  ^3vsync^7 %s  ^3cap^7 %s  ^3pacing^7 %s",
			vid.pixelwidth, vid.pixelheight, pipelineinfo.fullscreen?"fullscreen":"windowed",
			pipelineinfo.outputhz > 0?va(" %.0f Hz", pipelineinfo.outputhz):"",
			vid_multisample.string, (vid_vsync.ival > 0)?"on":"off", cl_maxfps.string, *pacing?pacing:"n/a");
	if (pipelineinfo.winsys && n < maxlines)
	{	//the present path: explicit sync decides whether NVIDIA's driver waits for the GPU at every swap
		const char *sync;
		if (pipelineinfo.syncobj > 0)
			sync = "^2explicit sync on^7";
		else if (pipelineinfo.syncobj == 0 && nvidia)
			sync = "^1explicit sync off^7 (the driver waits for the GPU at every swap)";
		else if (pipelineinfo.syncobj == 0)
			sync = "explicit sync off (implicit sync)";
		else
			sync = "explicit sync n/a";
		Q_snprintfz(lines[n++], 256, "^3%s^7 %s  ^3tearing^7 %s  ^3feedback^7 %s%s", pipelineinfo.winsys, sync,
			pipelineinfo.tearing==2?"asked":pipelineinfo.tearing==1?"vsync asked":pipelineinfo.tearing==0?"no protocol":"n/a",
			pipelineinfo.presentation?"yes":"no", (latewarp && latewarp->ival)?va("  ^3latewarp^7 %s", latewarp->string):"");
	}

	if (n < maxlines)
	{
		const char *vrr = "unknown";
		switch (ph.on ? pipelineinfo.vrr : PIPELINE_VRR_UNKNOWN)
		{
		case PIPELINE_VRR_ACTIVE: vrr = "active (Wayland presentation)"; break;
		case PIPELINE_VRR_FIXED: vrr = "fixed refresh (Wayland presentation)"; break;
		case PIPELINE_VRR_ENABLED: vrr = va("enabled (%s, driver)", pipelineinfo.vrroutput); break;
		case PIPELINE_VRR_DISABLED: vrr = va("disabled (%s, driver)", pipelineinfo.vrroutput); break;
		default: break;
		}
		Q_snprintfz(lines[n++], 256, "^3Adaptive Sync^7: %s", vrr);
	}

	//how fast, and where the frame's time goes
	if (n < maxlines)
	{
		if (R_FrameTime_Lows(&fps1, &low1, &low01, &median))
			Q_snprintfz(lines[n], 256, "^3fps^7 %.0f  ^31%%^7 %.0f  ^30.1%%^7 %.0f  ^3median^7 %.2f ms", fps1, low1, low01, median);
		else
			Q_snprintfz(lines[n], 256, "^3fps^7 (collecting)");
		if (ph.pub.have)
			Q_strncatz(lines[n], va("  ^3|  cpu^7 %.2f  ^3gpu^7 %s  ^3swap waits^7 %.2f ms  ^3gpu behind^7 %.1f frames", ph.pub.cpu,
				ph.pub.havegpu?va("%.2f", ph.pub.gpuspan):"?", ph.pub.swap, ph.pub.behind), 256);
		n++;
	}
	if (n < maxlines)
	{
		if (ph.pub.havepresent && ph.pub.lat > 0)
			Q_snprintfz(lines[n++], 256, "^3input to shown^7 %.1f ms (max %.1f) ^3= cpu^7 %.1f ^3+ gpu^7 %.1f ^3+ display^7 %.1f  ^3|  shown^7 %.0f/s  ^3dropped^7 %.0f/s",
				ph.pub.lat, ph.pub.latmax, ph.pub.lcpu, ph.pub.lgpu, ph.pub.display, ph.pub.shownps, ph.pub.discardps);
		else if (ph.pub.have)
			Q_snprintfz(lines[n++], 256, "^3input to swap^7 %.1f ms%s  ^3(no presentation feedback here: the display's part is not measured)",
				ph.pub.cpu, ph.pub.havegpu?va("  ^3gpu done^7 %.1f ms after the swap", ph.pub.gpulag):"");
	}
	if ((ph.pub.look > 0 || ph.pub.lookgpu > 0) && n < maxlines)	//FTESurf Patch 2696
		Q_snprintfz(lines[n++], 256, "^3LateWarp, turning only: mouse to %s^7 %s  ^3mouse to drawn^7 %s ms", ph.pub.look > 0?"shown":"screen",
			ph.pub.look > 0?va("%.1f ms (max %.1f)", ph.pub.look, ph.pub.lookmax):"not measured here", ph.pub.lookgpu > 0?va("%.2f", ph.pub.lookgpu):"?");
	if (ph.pub.havepresent && n < maxlines)
		Q_snprintfz(lines[n++], 256, "^3refresh^7 %s  ^3shown every^7 %.2f ms (max %.1f)  ^3vsynced^7 %.0f%%  ^3direct scanout^7 %.0f%%",
			ph.pub.varrefresh?"not reported or variable":ph.pub.refreshms>0?va("%.2f ms (%.0f Hz)", ph.pub.refreshms, 1000/ph.pub.refreshms):"?",
			ph.pub.interval, ph.pub.intervalmax, ph.pub.vsync, ph.pub.zerocopy);
	if (full)
	{
#ifdef GLQUAKE
		if (qrenderer == QR_OPENGL && n < maxlines)
			Q_snprintfz(lines[n++], 256, "^3GL^7 %s  ^3vendor^7 %s", gl_version?gl_version:"?", gl_vendor?gl_vendor:"?");
#endif
		if (qrenderer == QR_VULKAN && pipelineinfo.vkdriver && n < maxlines)	//FTESurf Patch 2204
			Q_snprintfz(lines[n++], 256, "^3Vulkan driver^7 %s", pipelineinfo.vkdriver);
		if (n < maxlines)
			Q_snprintfz(lines[n++], 256, "^3renderscale^7 %s  ^3gpu behind max^7 %.0f  ^3gpu done after swap^7 %s ms  ^3presentation clock^7 %s%%",
				r_renderscale.string, ph.pub.behindmax, ph.pub.havegpu?va("%.2f", ph.pub.gpulag):"?", ph.pub.havepresent?va("%.0f", ph.pub.hwclock):"-");
	}
	return n;
}
static void R_PipelineHud_Draw(void)
{
	char lines[11][256];
	const char *c;
	int n, i, k, px, py;
	float cw, adv, w = 0, x = 8, y = 8;
	n = R_PipelineHud_Lines(lines, countof(lines), r_pipelinehud.ival >= 2);
	if (r_budget.ival && budget_bottom > 0)
		y = budget_bottom + 8;	//r_budget's panel holds the top left
	cw = (con_textsize.value < 0) ? (-con_textsize.value * vid.height) / vid.pixelheight : con_textsize.value;
	if (!cw)
		cw = 8;
	Font_BeginString(font_console, 0, 0, &px, &py);	//r_budget's way: the console font's advance, its glyphs narrower than the line
	adv = Font_CharWidth(CON_WHITEMASK, '0') * (float)vid.width / vid.rotpixelwidth;
	Font_EndString(font_console);
	if (adv <= 0)
		adv = cw;
	for (i = 0; i < n; i++)
	{	//visible characters: colour codes take no room
		for (k = 0, c = lines[i]; *c; c++)
			if (*c == '^' && c[1] >= '0' && c[1] <= '9')
				c++;
			else
				k++;
		w = max(w, k * adv);
	}
	w = min(w, vid.width - 16);
	R2D_ImageColours(0, 0, 0, 0.8);
	R2D_FillBlock(x - 4, y - 4, w + 8, n * cw + 8);
	R2D_ImageColours(1, 1, 1, 1);
	for (i = 0; i < n; i++)
		Draw_FunStringWidthFont(font_console, x, y + i*cw, lines[i], w, false, false);
}
static void R_PipelineHud_Dump_f(void)
{
	char lines[11][256];
	int n, i;
	n = R_PipelineHud_Lines(lines, countof(lines), true);
	if (!ph.on)
		Con_Printf("r_pipelinehud is off: the timings below are empty (set r_pipelinehud 1 for a second first)\n");
	for (i = 0; i < n; i++)
		Con_Printf("%s\n", lines[i]);
}

//a dump stalled its own frame by 0.3 s in the P801 arm: asking must not add a stutter
static void R_FrameTime_AfterDump(void)
{
	ft.last = Sys_DoubleTime();
}
static void R_FrameTime_Sample(void)
{
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN)
	{	//FTESurf Patch 3028: the presents, as OpenGL's below: they are what the player sees, and with sys_framepacing 5
		//the frames start, and draw their HUD, at times that move on purpose
		extern int VK_PresentTimes(double *when, int most);
		double when[8];
		int i, n = VK_PresentTimes(when, countof(when));
		if (n >= 0)
		{
			for (i = 0; i < n; i++)
				R_FrameTime_SampleAt(when[i]);
			return;
		}
	}
#endif
	R_FrameTime_SampleAt(Sys_DoubleTime());
}
#if (defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))) && !defined(FTE_SDL) && defined(GLQUAKE)
void R_FrameTime_Swapped(void)
{	//FTESurf Patch 1413: gl_screen.c, right after the buffer swap -- the display follows the swaps, and with the
	//swap held (sys_framepacing 4/5) the HUD draws at times that move on purpose
	R_FrameTime_Sample();
}
#endif
static void R_FrameTime_Reset_f(void)
{
	ft.on = false;	//the next frame starts clean
	spk.on = false;	//FTESurf Patch 1444
}
static int R_FrameTime_RawCompare(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}
static void R_FrameTime_Dump_f(void)
{
	char out[8192];
	float *raw;
	int i, n, p, n1, n01, stutters = 0;
	static const int pct[] = {500, 900, 990, 999};
	int over8 = 0, over16 = 0, over33 = 0, over50 = 0, over100 = 0;
	double now, sum = 0, tail1 = 0, tail01 = 0, median, threshold;
	if (!ft.on || !ft.count)
	{
		Con_Printf("r_frametime_dump: turn r_frametime on first\n");
		return;
	}
	//Explicit dumps alone allocate/sort: at most FT_RING floats (256 KiB).
	raw = malloc(ft.count * sizeof(*raw));
	if (!raw)
	{
		Con_Printf("r_frametime_dump: out of memory; no new report\n");
		R_FrameTime_AfterDump();
		return;
	}
	for (i = 0; i < ft.count; i++)
		raw[i] = ft.ms[(ft.head - ft.count + i) & (FT_RING-1)];
	qsort(raw, ft.count, sizeof(*raw), R_FrameTime_RawCompare);
	n1 = max(1, ft.count / 100);
	n01 = max(1, ft.count / 1000);
	median = raw[(ft.count - 1) / 2]; //nearest-rank p50, including even sample counts
	threshold = median * FT_STUTTER;
	for (i = 0; i < ft.count; i++)
	{
		sum += raw[i];
		if (i >= ft.count - n1)
			tail1 += raw[i];
		if (i >= ft.count - n01)
			tail01 += raw[i];
		if (raw[i] > threshold)
			stutters++;
		// Patch 2357: count the full retained window, not just the eight camera samples.
		over8 += raw[i] > 8;
		over16 += raw[i] > 16;
		over33 += raw[i] > 33;
		over50 += raw[i] > 50;
		over100 += raw[i] > 100;
	}
	tail1 /= n1;
	tail01 /= n01;
	now = Sys_DoubleTime() - ft.base;
	*out = 0;
	Q_strncatz(out, va("frametime over %.1f s, %i frames (%s, %s)\n", ft.at[(ft.head-1) & (FT_RING-1)] - ft.at[(ft.head - ft.count) & (FT_RING-1)], ft.count,
		cl.worldmodel ? cl.worldmodel->name : "no map", version_string()), sizeof(out));
	Q_strncatz(out, "  exact raw samples; percentiles/median use nearest rank; tail counts floor(N*fraction), min 1\n", sizeof(out));
	Q_strncatz(out, va("  sampled %.3f s; focus-idle excluded since reset: %u intervals, %.3f s\n", sum / 1000, ft.excluded, ft.excludedms / 1000), sizeof(out));
	Q_strncatz(out, va("  avg %.2f ms (%.0f fps)  1%% tail mean %.2f ms (%.0f fps)  0.1%% tail mean %.2f ms (%.0f fps)\n", sum / ft.count, 1000 * ft.count / sum,
		tail1, 1000/tail1, tail01, 1000/tail01), sizeof(out));
	for (p = 0; p < countof(pct); p++)
	{
		n = (ft.count * pct[p] + 999) / 1000 - 1;
		Q_strncatz(out, va("  p%-4g %7.2f ms\n", pct[p] / 10.0, raw[n]), sizeof(out));
	}
	Q_strncatz(out, va("  stutters (over %.1fx the median, %.2f ms): %i\n", FT_STUTTER, threshold, stutters), sizeof(out));
	Q_strncatz(out, va("  frames over 8/16/33/50/100 ms: %i/%i/%i/%i/%i; max %.2f ms\n",
		over8, over16, over33, over50, over100, raw[ft.count-1]), sizeof(out));
	Q_strncatz(out, "  slowest frames: ms, seconds ago, where you stood (standing height) and looked\n", sizeof(out));
	for (i = 0; i < FT_WORST && ft.bad[i].ms; i++)
		Q_strncatz(out, ft.bad[i].known
			? va("    %7.2f  %6.1f s ago  setpos %.0f %.0f %.0f %.0f %.0f 0\n", ft.bad[i].ms, now - ft.bad[i].at,
				ft.bad[i].org[0], ft.bad[i].org[1], ft.bad[i].org[2], ft.bad[i].ang[0], ft.bad[i].ang[1])
			: va("    %7.2f  %6.1f s ago  (where was not kept)\n", ft.bad[i].ms, now - ft.bad[i].at), sizeof(out));
	R_Spikes_Append(out, sizeof(out));	//FTESurf Patch 1444
	free(raw);
	{
		char *line = out, *nl;
		while ((nl = strchr(line, '\n')))
		{
			Con_Printf("%.*s\n", (int)(nl - line), line);
			line = nl + 1;
		}
	}
	Sys_SaveClipboard(CBT_CLIPBOARD, out);
	R_FrameTime_AfterDump();
}

void RSpeedShow(void)
{
	int i;
	static int samplerspeeds[RSPEED_MAX];
	static int samplerquant[RQUANT_MAX];
	int savedsamplerquant[RQUANT_MAX];	//so we don't count the r_speeds debug spam in draw counts.
	char *RSpNames[RSPEED_MAX];
	char *RQntNames[RQUANT_MAX];
	char *s;
	static int framecount;
	int frameinterval = 100;
	int tsize;

	R_Spikes_Sample();	//FTESurf Patch 1444: reads rspeeds_self first
	R_Budget_Sample();	//FTESurf Patch 782
	if (r_budget.ival)
		R_Budget_Draw();
#if (defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))) && !defined(FTE_SDL) && defined(GLQUAKE)
	if (qrenderer != QR_OPENGL)	//FTESurf Patch 1413: there R_FrameTime_Swapped samples
#endif
		R_FrameTime_Sample();	//FTESurf Patch 801
	if (r_frametime.ival)
		R_FrameTime_Draw();
	if (r_pipelinehud.ival)
		R_PipelineHud_Draw();	//FTESurf Patch 2197
	if (!r_speeds.ival)
	{
		R_Budget_Rebase();
		return;
	}

	if (con_textsize.value < 0)
		tsize = (-con_textsize.value * vid.height) / vid.pixelheight;	//size defined in physical pixels
	else
		tsize = con_textsize.value;	//size defined in virtual pixels.
	if (!tsize)
		tsize = 8;

	memset(RSpNames, 0, sizeof(RSpNames));

	RSpNames[RSPEED_TOTALREFRESH]	= "Total refresh";
	RSpNames[RSPEED_CSQCPHYSICS]	= " CSQC Physics";
	RSpNames[RSPEED_CSQCREDRAW]		= " CSQC Drawing";
	RSpNames[RSPEED_LINKENTITIES]	= "  Entity setup";
	RSpNames[RSPEED_WORLDNODE]		= "  World walking";
	RSpNames[RSPEED_DYNAMIC]		= "  Lightmap updates";
	RSpNames[RSPEED_FAKESHADOWS]	= "  Shadow generation";
	RSpNames[RSPEED_SHADOW_CLASSIFY]= "   Shadow classify";
	RSpNames[RSPEED_SHADOW_ENTDRAW]	= "   Shadow entdraw";
	RSpNames[RSPEED_CSQC_PREDICT]	= "  Prediction";
	RSpNames[RSPEED_CSQC_QCVIEW]	= "  QC UpdateView";
	RSpNames[RSPEED_POSTPROC]		= "  Postproc/resolve";
	RSpNames[RSPEED_RSPEEDSHOW]		= " r_speeds overhead";
	RSpNames[RSPEED_SCR_SETUP]		= " Screen setup";
	RSpNames[RSPEED_SCR_COMPOSITE]	= " Screen composite";
	RSpNames[RSPEED_SCR_BRIGHTEN]	= " Brighten/capture";
	RSpNames[RSPEED_SCR_PACING]		= " Frame pacing";
	RSpNames[RSPEED_SCR_RESET]		= " GL reset check";
	RSpNames[RSPEED_OPAQUE]			= "  Opaque Batches";
	RSpNames[RSPEED_RTLIGHTS]		= "  RT Lights";
	RSpNames[RSPEED_TRANSPARENTS]	= "  Transparent Batches";
	RSpNames[RSPEED_PARTICLES]		= "  Particle phys/sort";
	RSpNames[RSPEED_PARTICLESDRAW]	= "  Particle drawing";
	RSpNames[RSPEED_2D]				= " 2d Elements";
	RSpNames[RSPEED_PALETTEFLASHES]	= " Palette flashes";

	RSpNames[RSPEED_SETUP]			= "Acquire Wait";
	RSpNames[RSPEED_SUBMIT]			= "submit/finish";
	RSpNames[RSPEED_PRESENT]		= "Present";
	RSpNames[RSPEED_ACQUIRE]		= "Acquire Request";

	RSpNames[RSPEED_PROTOCOL]		= "Client Protocol";
	RSpNames[RSPEED_SERVER]			= "Server";
	RSpNames[RSPEED_AUDIO]			= "Audio";
	//FTESurf Patch 782; the table draws every bucket's name, so a new one without one prints garbage
	RSpNames[RSPEED_HOSTWORK]		= "Host frame work";
	RSpNames[RSPEED_MAINTHREAD]		= " Main-thread work";
	RSpNames[RSPEED_INPUT]			= " Input/console";
	RSpNames[RSPEED_SERVERIDLE]		= "Server (between frames)";
	RSpNames[RSPEED_WORLDPREPARE]	= "   Map PrepareFrame";

	memset(RQntNames, 0, sizeof(RQntNames));
	RQntNames[RQUANT_MSECS]					= "Microseconds";
	RQntNames[RQUANT_PRIMITIVEINDICIES]		= "Draw Indicies";
	RQntNames[RQUANT_DRAWS]					= "Draw Calls";
	RQntNames[RQUANT_2DBATCHES]				= "2d Batches";
	RQntNames[RQUANT_WORLDBATCHES]			= "World Batches";
	RQntNames[RQUANT_ENTBATCHES]			= "Ent Batches";
	RQntNames[RQUANT_SHADOWINDICIES]		= "Shadow Indicies";
	RQntNames[RQUANT_SHADOWEDGES]			= "Shadow Edges";
	RQntNames[RQUANT_SHADOWSIDES]			= "Shadowmap Sides";
	RQntNames[RQUANT_LITFACES]				= "Lit faces";

	RQntNames[RQUANT_RTLIGHT_DRAWN]			= "Lights Drawn";
	RQntNames[RQUANT_RTLIGHT_CULL_FRUSTUM]	= "Lights offscreen";
	RQntNames[RQUANT_RTLIGHT_CULL_PVS]		= "Lights PVS Culled";
	RQntNames[RQUANT_RTLIGHT_CULL_SCISSOR]	= "Lights Scissored";
	RQntNames[RQUANT_MODELLIGHTSAMPLE]		= "ModelLight Samples";

	memcpy(savedsamplerquant, rquant, sizeof(savedsamplerquant));
	if (r_speeds.ival > 1)
	{
		for (i = 0; i < RSPEED_MAX; i++)
		{
			s = va("%g %-24s", samplerspeeds[i]/(float)frameinterval, RSpNames[i]);
			Draw_FunStringWidthFont(font_console, 0, i*tsize, s, vid.width, true, false);
		}
	}
	for (i = 0; i < RQUANT_MAX; i++)
	{
		s = va("%u.%.3u %-24s", samplerquant[i]/frameinterval, (samplerquant[i]%100), RQntNames[i]);
		Draw_FunStringWidthFont(font_console, 0, (i+RSPEED_MAX)*tsize, s, vid.width, true, false);
	}
	if (r_speeds.ival > 1)
	{
		s = va("%f %-24s", (frameinterval*1000*1000.0f)/samplerspeeds[RSPEED_TOTALREFRESH], "Framerate (refresh only)");
		Draw_FunStringWidthFont(font_console, 0, (i+RSPEED_MAX)*tsize, s, vid.width, true, false);
		s = va("%f %-24s", (frameinterval*1000*1000.0f)/RSPEED_REALFRAME(samplerspeeds), "Framerate (INCL. SERVER)");
		Draw_FunStringWidthFont(font_console, 0, (i+RSPEED_MAX+1)*tsize, s, vid.width, true, false);
	}
	memcpy(rquant, savedsamplerquant, sizeof(rquant));

	if (rspeed_dumpreq)
	{	//nettest: same snapshot the table above is drawn from, as parseable text.
		rspeed_dumpreq = 0;
		Con_Printf("---- r_speeds_dump (us/frame, %i-frame average) ----\n", frameinterval);
		for (i = 0; i < RSPEED_MAX; i++)
			if (RSpNames[i])
				Con_Printf("%12.2f %s\n", samplerspeeds[i]/(float)frameinterval, RSpNames[i]);
		for (i = 0; i < RQUANT_MAX; i++)
			if (RQntNames[i])
				Con_Printf("%12u %s\n", samplerquant[i]/frameinterval, RQntNames[i]);
		if (samplerspeeds[RSPEED_TOTALREFRESH])
			Con_Printf("%12.2f %s\n", (frameinterval*1000*1000.0f)/samplerspeeds[RSPEED_TOTALREFRESH], "Framerate (refresh only)");
		if (RSPEED_REALFRAME(samplerspeeds))
		{
			Con_Printf("%12.2f %s\n", RSPEED_REALFRAME(samplerspeeds)/(float)frameinterval, "REAL frame (refresh+server)");
			Con_Printf("%12.2f %s\n", (frameinterval*1000*1000.0f)/RSPEED_REALFRAME(samplerspeeds), "Framerate (INCL. SERVER)");
		}
		Con_Printf("---- end r_speeds_dump ----\n");
	}

	if (++framecount>=frameinterval)
	{
		for (i = 0; i < RSPEED_MAX; i++)
		{
			samplerspeeds[i] = rspeeds[i];
			rspeeds[i] = 0;
		}
		for (i = 0; i < RQUANT_MAX; i++)
		{
			samplerquant[i] = rquant[i];
			rquant[i] = 0;
		}
		framecount=0;
	}
	R_Budget_Rebase();	//FTESurf Patch 782: after the sampler above may have zeroed them
}


/*

background clear
rendering
turtle/net/ram icons
sbar
centerprint / slow centerprint
notify lines
intermission / finale overlay
loading plaque
console
menu

required background clears
required update regions


syncronous draw mode or async
One off screen buffer, with updates either copied or xblited
Need to double buffer?


async draw will require the refresh area to be cleared, because it will be
xblited, but sync draw can just ignore it.

sync
draw

CenterPrint ()
SlowPrint ()
Screen_Update ();
Con_Printf ();

net
turn off messages option

the refresh is always rendered, unless the console is full screen


console is:
	notify lines
	half
	full


*/





float mousecursor_x, mousecursor_y;
float mousemove_x, mousemove_y;

float multicursor_x[8], multicursor_y[8];
qboolean multicursor_active[8];

float           scr_con_current;	//current console lines shown
float           scr_con_target;		//the target number of lines (not a local, because it helps to know if we're at the target yet, etc)

qboolean		scr_con_forcedraw;

extern cvar_t			scr_viewsize;
extern cvar_t			scr_fov;
extern cvar_t			scr_conspeed;
extern cvar_t			scr_centertime;
extern cvar_t			scr_logcenterprint;
extern cvar_t			scr_showturtle;
extern cvar_t			scr_turtlefps;
extern cvar_t			scr_showpause;
extern cvar_t			scr_printspeed;
extern cvar_t			scr_allowsnap;
extern cvar_t			scr_sshot_type;
extern cvar_t			scr_sshot_prefix;
extern cvar_t			scr_sshot_mapname;	//FTESurf Patch 211
extern cvar_t			crosshair;
extern cvar_t			scr_consize;
cvar_t			scr_neticontimeout = CVAR("scr_neticontimeout", "0.3");
cvar_t			scr_diskicontimeout = CVAR("scr_diskicontimeout", "0.3");

qboolean        scr_initialized;                // ready to draw
// Advances when GL/Vulkan begin drawing a screen update, even a loading-only one.
// Host ticks skipped by VID_MayRefresh (e.g. Wayland vsync) do not count.
quint64_t scr_frame_serial;

mpic_t          *scr_net;
mpic_t          *scr_turtle;

int                     clearconsole;
int                     clearnotify;

viddef_t        vid;                            // global video state

vrect_t         scr_vrect;

qboolean        scr_disabled_for_loading;
qboolean        scr_drawloading;
float           scr_disabled_time;

cvar_t	con_stayhidden = CVARFD("con_stayhidden", "1", CVAR_NOTFROMSERVER, "0: allow console to pounce on the user\n1: console stays hidden unless explicitly invoked\n2:toggleconsole command no longer works\n3: shift+escape key no longer works");
cvar_t	show_fps	= CVARAFD("show_fps"/*qw*/, "0", "scr_showfps"/*qs*/, CVAR_ARCHIVE, "Displays the current framerate on-screen.\n0: Off.\n1: framerate average over a second.\n2: Show a frametimes graph (with additional timing info).\n-1: Normalized graph that focuses on the variation ignoring base times.");
cvar_t	show_fps_x	= CVAR("show_fps_x", "-1");
cvar_t	show_fps_y	= CVAR("show_fps_y", "-1");
cvar_t	show_clock	= CVAR("cl_clock", "0");
cvar_t	show_clock_x	= CVAR("cl_clock_x", "0");
cvar_t	show_clock_y	= CVAR("cl_clock_y", "-1");
cvar_t	show_gameclock	= CVAR("cl_gameclock", "0");
cvar_t	show_gameclock_x	= CVAR("cl_gameclock_x", "0");
cvar_t	show_gameclock_y	= CVAR("cl_gameclock_y", "-1");
cvar_t	show_speed	= CVAR("show_speed", "0");
cvar_t	show_speed_x	= CVAR("show_speed_x", "-1");
cvar_t	show_speed_y	= CVAR("show_speed_y", "-9");
cvar_t	scr_showdisk	= CVAR("scr_showdisk", "0");
cvar_t	scr_showdisk_x	= CVAR("scr_showdisk_x", "-24");
cvar_t	scr_showdisk_y	= CVAR("scr_showdisk_y", "0");
cvar_t	scr_showobituaries = CVAR("scr_showobituaries", "0");

cvar_t	scr_loadingrefresh = CVARD("scr_loadingrefresh", "0", "Force redrawing of the loading screen, in order to display EVERY resource that is loaded");
//FTESurf Patch 1244: what the load is doing, for a gamecode loading screen (menu QC's m_drawloading).
static cvar_t	scr_loadingstep = CVARFD("scr_loadingstep", "", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. The current loading screen step.");
static cvar_t	scr_loadingseq = CVARFD("scr_loadingseq", "0", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. Counts loading steps.");
static cvar_t	scr_loadingmap = CVARFD("scr_loadingmap", "", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. The map currently loading.");
static cvar_t scr_shaderprep = CVARFD("scr_shaderprep", "", CVAR_NOSAVE|CVAR_NOSET|CVAR_NOTFROMSERVER, "Current shader warm-up phase, successful builds and elapsed seconds.");
static cvar_t scr_lastshaderprep = CVARFD("scr_lastshaderprep", "", CVAR_NOSAVE|CVAR_NOSET|CVAR_NOTFROMSERVER, "Seconds spent on the last optional map shader warm-up this session.");
cvar_t	scr_loadtimes = CVARD("scr_loadtimes", "0", "Print each map loading stage taking at least this many milliseconds, plus the total. 0 off.");
cvar_t	scr_showloading	= CVAR("scr_showloading", "1");
//things to configure the legacy loading screen
cvar_t	scr_loadingscreen_picture = CVAR("scr_loadingscreen_picture", "gfx/loading");
cvar_t	scr_loadingscreen_aspect = CVARD("scr_loadingscreen_aspect", "0", "Controls the aspect of levelshot images.\n0: Use source image's aspect.\n1: Force 4:3 aspect (ignore image's aspect), for best q3 compat.\n2: Ignore aspect considerations and just smear it over the entire screen.\n-1: Disable levelshot use.");
cvar_t	scr_loadingscreen_scale = CVAR("scr_loadingscreen_scale", "1");
cvar_t	scr_loadingscreen_scale_limit = CVAR("scr_loadingscreen_scale_limit", "2");

void *scr_curcursor;


static void SCR_CPrint_f(void)
{
	int seat = CL_TargettedSplit(false);
	if (Cmd_Argc() == 2)
		SCR_CenterPrint(seat, Cmd_Argv(1), true);
	else
		SCR_CenterPrint(seat, Cmd_Args(), true);
}

extern char cl_screengroup[];
void CLSCR_Init(void)
{
	int i;
	Cmd_AddCommand("cprint", SCR_CPrint_f);

	Cvar_Register(&con_stayhidden, cl_screengroup);
	Cvar_Register(&scr_loadingrefresh, cl_screengroup);
	Cvar_Register(&scr_loadingstep, cl_screengroup);	//FTESurf Patch 1244
	Cvar_Register(&scr_loadingseq, cl_screengroup);
	Cvar_Register(&scr_loadingmap, cl_screengroup);	//FTESurf Patch 1265
	Cvar_Register(&scr_shaderprep, cl_screengroup);
	Cvar_Register(&scr_lastshaderprep, cl_screengroup);
	Cvar_Register(&scr_loadtimes, cl_screengroup);
	Cvar_Register(&scr_showloading, cl_screengroup);
	Cvar_Register(&scr_loadingscreen_picture, cl_screengroup);
	Cvar_Register(&scr_loadingscreen_scale, cl_screengroup);
	Cvar_Register(&scr_loadingscreen_scale_limit, cl_screengroup);
	Cvar_Register(&scr_loadingscreen_aspect, cl_screengroup);
	Cvar_Register(&show_fps, cl_screengroup);
	Cvar_Register(&show_fps_x, cl_screengroup);
	Cvar_Register(&show_fps_y, cl_screengroup);
	Cvar_Register(&show_clock, cl_screengroup);
	Cvar_Register(&show_clock_x, cl_screengroup);
	Cvar_Register(&show_clock_y, cl_screengroup);
	Cvar_Register(&show_gameclock, cl_screengroup);
	Cvar_Register(&show_gameclock_x, cl_screengroup);
	Cvar_Register(&show_gameclock_y, cl_screengroup);
	Cvar_Register(&show_speed, cl_screengroup);
	Cvar_Register(&show_speed_x, cl_screengroup);
	Cvar_Register(&show_speed_y, cl_screengroup);
	Cvar_Register(&scr_neticontimeout, cl_screengroup);
	Cvar_Register(&scr_showdisk, cl_screengroup);
	Cvar_Register(&scr_showdisk_x, cl_screengroup);
	Cvar_Register(&scr_showdisk_y, cl_screengroup);
	Cvar_Register(&scr_diskicontimeout, cl_screengroup);
	Cvar_Register(&scr_showobituaries, cl_screengroup);
	//FTESurf Patch 849: here, once. SCR_Init runs on every vid_reload/vid_restart, where these
	//printed "Can't register variable ..., already defined" (the commands there are removed in SCR_DeInit)
	Cvar_Register(&r_budget, cl_screengroup);	//FTESurf Patch 782
	Cvar_Register(&r_budget_window, cl_screengroup);
	Cvar_Register(&r_budget_csqc, cl_screengroup);	//FTESurf Patch 800
	Cvar_Register(&r_spikes, cl_screengroup);	//FTESurf Patch 1444
	Cvar_Register(&r_spikes_over, cl_screengroup);
	Cvar_Register(&r_frametime, cl_screengroup);	//FTESurf Patch 801
	Cvar_Register(&r_frametime_seconds, cl_screengroup);
	Cvar_Register(&r_frametime_window, cl_screengroup);


	memset(&key_customcursor, 0, sizeof(key_customcursor));
	for (i = 0; i < kc_max; i++)
		key_customcursor[i].dirty = true;
	scr_curcursor = NULL;
	if (rf && rf->VID_SetCursor)
		rf->VID_SetCursor(scr_curcursor);
}

/*
===============================================================================

CENTER PRINTING

===============================================================================
*/

typedef struct cprint_s {
	unsigned int	flags;

	conchar_t		*string;
	conchar_t		*cursorchar;	//pointer into string
	size_t			stringbytes;
	size_t			charcount;
	char			titleimage[MAX_QPATH];
	float			time_start;   // for slow victory printing
	float			time_off;
	int				erase_lines;
	int				erase_center;

	int				oldmousex, oldmousey;	//so the cursorchar can be changed by keyboard without constantly getting stomped on.

	struct cprint_s *queue;	//switch to the next on timeout.
} cprint_t;

static cprint_t *scr_centerprint[MAX_SPLITS];

// SCR_StringToRGB: takes in "<index>" or "<r> <g> <b>" and converts to an RGB vector
void SCR_StringToRGB (char *rgbstring, float *rgb, float rgbinputscale)
{
	char *t;

	//hex values
	if (!strncmp(rgbstring, "0x", 2))
	{
		char *end;
		unsigned int val = strtoul(rgbstring+2, &end, 16);
		if (end == rgbstring + 5)
		{
			rgb[0] = ((val&0xf00)>>8)/15.0;
			rgb[1] = ((val&0x0f0)>>4)/15.0;
			rgb[2] = ((val&0x00f)>>0)/15.0;
		}
		else if (end == rgbstring + 8)
		{
			rgb[0] = ((val&0xff0000)>>12)/255.0;
			rgb[1] = ((val&0x00ff00)>> 8)/255.0;
			rgb[2] = ((val&0x0000ff)>> 0)/255.0;
		}
		else
			rgb[0] = rgb[1] = rgb[2] = 1;

		return ;
	}

	t = strstr(rgbstring, " ");

	if (!t) // palette index
	{
		qbyte *pal;
		int i = atoi(rgbstring);
		i = bound(0, i, 255);

		pal = host_basepal;

		pal += (i * 3);
		// convert r8g8b8 to rgb floats
		rgb[0] = (float)(pal[0]);
		rgb[1] = (float)(pal[1]);
		rgb[2] = (float)(pal[2]);

		VectorScale(rgb, 1/255.0, rgb);
	}
	else // use RGB coloring (input is scaled from 0-rgbinputscale)
	{
		t++;
		rgb[0] = atof(rgbstring);
		rgb[1] = atof(t);
		t = strstr(t, " "); // find last value
		if (t)
			rgb[2] = atof(t+1);
		else
			rgb[2] = 0.0;

		rgbinputscale = 1/rgbinputscale;
		VectorScale(rgb, rgbinputscale, rgb);
	} // i contains the crosshair color
}

static qboolean SCR_CenterPrintPop(int pnum)
{
	cprint_t *p = scr_centerprint[pnum];
	if (!p)
		return false;
	scr_centerprint[pnum] = p->queue;
	Z_Free(p->string);
	Z_Free(p);

	//timers start NOW (not when its first queued, obviously)
	p = scr_centerprint[pnum];
	if (p)
		p->time_start = cl.time;
	return true;
}

/*
==============
SCR_CenterPrint

Called for important messages that should stay in the center of the screen
for a few moments
==============
*/
void SCR_CenterPrint (int pnum, const char *str, qboolean skipgamecode)
{
	unsigned int pfl = 0;
	size_t i;
	cprint_t *p, **l;
	qboolean doqueue = false;
	qboolean donotify = ((scr_logcenterprint.ival && !cl.deathmatch) || scr_logcenterprint.ival == 2);
#ifdef HAVE_LEGACY
	if (scr_usekfont.ival)
		pfl |= PFS_FORCEUTF8;
#endif
	if (!str)
	{
		if (cl.intermissionmode == IM_NONE)
			while(SCR_CenterPrintPop(pnum))
				;
		return;
	}
	if (!skipgamecode)
	{
#ifdef CSQC_DAT
		if (CSQC_CenterPrint(pnum, str))	//csqc nabbed it.
			return;
#endif
	}

	if (Cmd_AliasExist("f_centerprint", RESTRICT_LOCAL))
	{
		cvar_t *var;
		var = Cvar_FindVar ("scr_centerprinttext");
		if (!var)
			var = Cvar_Get("scr_centerprinttext", "", 0, "Script Notifications");
		if (var)
		{
			Cvar_Set(var, str);
			Cbuf_AddText("f_centerprint\n", RESTRICT_LOCAL);
		}
	}

	p = Z_Malloc(sizeof(*p));
	p->flags = 0;
	p->titleimage[0] = 0;
	p->cursorchar = NULL;
	p->time_off = scr_centertime.value;

	if (*str != '/')
	{
		if (cl.intermissionmode != IM_NONE)
		{
			p->flags |= CPRINT_TYPEWRITER | CPRINT_PERSIST | CPRINT_TALIGN;
			if (cl.intermissionmode != IM_NQCUTSCENE)
				Q_strncpyz(p->titleimage, "gfx/finale.lmp", sizeof(p->titleimage));
		}
	}

	while (*str == '/')
	{
		if (str[1] == '.')
		{
/* /. means text actually starts after, no more flags */
			str+=2;
			break;
		}
		else if (str[1] == 'P')
		{
			p->flags |= CPRINT_PERSIST | CPRINT_BACKGROUND;
			p->flags &= ~CPRINT_TALIGN;
		}
		else if (str[1] == 'C')
			p->flags |= CPRINT_CURSOR;	//this can be a little jarring if there's no links, so this forces consistent behaviour.
		else if (str[1] == 'W')	//wait between each char
			p->flags ^= CPRINT_TYPEWRITER;
		else if (str[1] == 'Q')	//queue
			doqueue = true;
		else if (str[1] == 'D')	//explicit delay
		{
			p->time_off = strtod(str+2, (char**)&str);
			continue;
		}
		else if (str[1] == 'S')	//Stay
			p->flags ^= CPRINT_PERSIST;
		else if (str[1] == 'M')	//'Mask' the background so that its readable.
			p->flags ^= CPRINT_BACKGROUND;
		else if (str[1] == 'N')	//'Notify' spam it to the console even in deathmatch.
		{
			donotify = strtol(str+2, (char**)&str, 10);
			continue;
		}
		else if (str[1] == 'O')	//Obituaries are shown at the bottom, ish.
			p->flags ^= CPRINT_OBITUARTY;
		else if (str[1] == 'B')
			p->flags ^= CPRINT_BALIGN;	//Note: you probably want to add some blank lines...
		else if (str[1] == 'T')
			p->flags ^= CPRINT_TALIGN;
		else if (str[1] == 'L')
			p->flags ^= CPRINT_LALIGN;
		else if (str[1] == 'R')
			p->flags ^= CPRINT_RALIGN;
		else if (str[1] == 'F')
		{	//'F' is reserved for special handling via svc_finale
			if (cl.intermissionmode == IM_NONE)
			{
				TP_ExecTrigger ("f_mapend", false);
				if (cl.playerview[pnum].spectator || cls.demoplayback)
					TP_ExecTrigger ("f_specmapend", true);
				else
					TP_ExecTrigger ("f_playmapend", true);
				cl.completed_time = cl.time;
			}
			str+=2;
			switch(*str++)
			{
			case 'R':	//remove intermission
				cl.intermissionmode = IM_NONE;
				break;
			case 'I':	//standard intermission
			case 'S':	//score board / map stats
				cl.intermissionmode = IM_NQSCORES;
				break;
			case 'F':	//finale
				cl.intermissionmode = IM_NQFINALE;
				break;
			case 'f':	//finale, but with the view offset properly
				cl.intermissionmode = IM_H2FINALE;
				break;
			case 0:
				str--;
				break;
			default:
				break;	//no idea. suck it up for compat.
			}
			continue;
		}
		else if (str[1] == 'I')
		{
			const char *e;
			int l;
			str+=2;
			e = strchr(str, ':');
			if (!e)
				e = strchr(str, ' ');	//probably an error
			if (!e)
				e = str + strlen(str)-1;	//error
			l = e - str;
			if (l >= sizeof(p->titleimage))
				l = sizeof(p->titleimage)-1;
			strncpy(p->titleimage, str, l);
			p->titleimage[l] = 0;
			str = e+1;
			continue;
		}
		else
			break;
		str += 2;
	}

	if (!doqueue)	//kill all prior ones if we're not queueing
		while (SCR_CenterPrintPop(pnum))
			;
	//add it to the end
	for (l = &scr_centerprint[pnum]; *l; l = &(*l)->queue)
		;
	*l = p;


	if (donotify && !(p->flags & CPRINT_PERSIST))
	{
		//don't spam too much.
		if (*str && strncmp(cl.lastcenterprint, str, sizeof(cl.lastcenterprint)-1))
		{
			Q_strncpyz(cl.lastcenterprint, str, sizeof(cl.lastcenterprint));
			Con_CenterPrint(str);
		}
	}

	for (;;)
	{
		p->charcount = COM_ParseFunString(CON_WHITEMASK, str, p->string, p->stringbytes, pfl) - p->string;

		if ((p->charcount+1)*sizeof(*p->string) < p->stringbytes)
			break;
		else
		{
			p->stringbytes=p->stringbytes*2+sizeof(*p->string);
			Z_Free(p->string);
			p->string = Z_Malloc(p->stringbytes);
		}
	}

	if (!(p->flags & CPRINT_CURSOR))
	{	//autodetect links
		for (i = 0; i < p->charcount; i++)
		{
			if (p->string[i] == CON_LINKSTART)
			{
				p->flags |= CPRINT_CURSOR;
				break;
			}
		}
	}

	p->time_start = cl.time;
	VRUI_SnapAngle();
}

void VARGS Stats_Message(char *msg, ...)
{
	va_list		argptr;
	char str[2048];
	cprint_t *p = scr_centerprint[0];
	if (!scr_showobituaries.ival)
		return;
	if (p)	//don't show if one is shown... FIXME: queue these too (some depth cutoff?)
		return;

	va_start (argptr, msg);
	vsnprintf (str,sizeof(str)-1, msg, argptr);
	va_end (argptr);

	p = scr_centerprint[0] = Z_Malloc(sizeof(*p));
	p->flags = CPRINT_OBITUARTY;
	p->titleimage[0] = 0;

	for (;;)
	{
		p->charcount = COM_ParseFunString(CON_WHITEMASK, str, p->string, p->stringbytes, false) - p->string;

		if ((p->charcount+1)*sizeof(*p->string) < p->stringbytes)
			break;
		else
		{
			p->stringbytes=p->stringbytes*2+sizeof(*p->string);
			Z_Free(p->string);
			p->string = Z_Malloc(p->stringbytes);
		}
	}

	p->time_off = scr_centertime.value;
	p->time_start = cl.time;
}

static char *SCR_CopyCenterPrint(cprint_t *p)	//reads the link under the mouse cursor. non-links are ignored.
{
	size_t maxlen, outlen;
	char *result;

	conchar_t *start = p->cursorchar, *end;

	if (!start)	//cursor isn't over anything.
		return NULL;

	//scan backwards to find any link enclosure
	for(end = start-1; end >= p->string; end--)
	{
		if (*end == CON_LINKSTART)
		{
			//found one
			start = end;
			break;
		}
		if (*end == CON_LINKEND)
		{
			//some other link ended here. don't use its start.
			break;
		}
	}
	//scan forwards to find the end of the selected link
	if (start < p->string+p->charcount && *start == CON_LINKSTART)
	{
		for(end = start; end < p->string + p->charcount; end++)
		{
			if (*end == CON_LINKEND)
			{
				end++;
				break;
			}
		}
	}
	else// if (onlyiflink)
		return NULL;

	maxlen = 1024*1024;
	result = Z_Malloc(maxlen+1);

	outlen = COM_DeFunString(start, end, result, maxlen, false, false) - result;

	result[outlen++] = 0;
	return result;
}

#define MAX_CPRINT_LINES 512
int SCR_DrawCenterString (vrect_t *playerrect, cprint_t *p, struct font_s *font)
{
	int				l;
	int				y, x;
	int				left;
	int				right;
	int				top;
	int				bottom;
	int				remaining;
	shader_t		*pic;
	int				ch;
	int mousex,mousey, mousemoved;

	conchar_t *line_start[MAX_CPRINT_LINES];
	conchar_t *line_end[MAX_CPRINT_LINES];
	int linecount;

	vrect_t rect = *playerrect;

// the finale prints the characters one at a time
	if (p->flags & CPRINT_TYPEWRITER)
		remaining = scr_printspeed.value * (cl.time - p->time_start);
	else
		remaining = 9999;

	p->erase_center = 0;

	if (*p->titleimage)
		pic = R2D_SafeCachePic (p->titleimage);
	else
		pic = NULL;

	if (p->flags & CPRINT_BACKGROUND)
	{	//hexen2 style plaque.
		int w = 320;
		if (rect.width > w)
		{
			rect.x = (rect.x + rect.width/2) - (w / 2);
			rect.width = w;
		}

		if (rect.width < 32)
			return 0;
		rect.x += 16;
		rect.width -= 32;
	}

	y = rect.y;

	if (pic)
	{
		//the pic is just a header
		if (!(p->flags & CPRINT_BACKGROUND))
		{
			int w, h;
			R_GetShaderSizes(pic, &w, &h, false);
			w *= 24.0/h;
			h = 24;
			y+= 16;
			R2D_ScalePic (rect.x + (rect.width-w)/2, y, w, h, pic);
			y+= h;
			y+= 8;
		}
	}

	Font_BeginString(font, mousecursor_x, mousecursor_y, &mousex, &mousey);
	Font_BeginString(font, rect.x, y, &left, &top);
	Font_BeginString(font, rect.x+rect.width, rect.y+rect.height, &right, &bottom);
	linecount = Font_LineBreaks(p->string, p->string + p->charcount, (p->flags & CPRINT_NOWRAP)?0x7fffffff:(right - left), MAX_CPRINT_LINES, line_start, line_end);

	mousemoved = mousex != p->oldmousex || mousey != p->oldmousey;
	p->oldmousex = mousex;
	p->oldmousey = mousey;

	ch = Font_CharHeight();

	if (p->flags & CPRINT_TALIGN)
		y = top;
	else if (p->flags & CPRINT_BALIGN)
		y = bottom - ch*linecount;
	else if (p->flags & CPRINT_OBITUARTY)
		//'obituary' messages appear at the bottom of the screen
		y = (bottom-top - ch*linecount) * 0.65 + top;
	else
	{
		if (linecount <= 5)
		{
			//small messages appear above and away from the crosshair
			y = (bottom-top - ch*linecount) * 0.35 + top;
		}
		else
		{
			//longer messages are fully centered
			y = (bottom-top - ch*linecount) * 0.5 + top;
		}
	}

	if (p->flags & CPRINT_BACKGROUND)
	{	//hexen2 style plaque.
		Font_EndString(font);

		if (*p->titleimage && pic)
		{
			int w, h;
			R_GetShaderSizes(pic, &w, &h, false);
			R2D_Letterbox(playerrect->x, playerrect->y, playerrect->width, playerrect->height, pic, w, h);
		}
		else
			Draw_ApproxTextBox(rect.x, (y * (float)vid.height) / (float)vid.pixelheight, rect.width, linecount*Font_CharVHeight(font));

		Font_BeginString(font, rect.x, y, &left, &top);
	}

	x = (left+right)/2;
	for (l = 0; l < linecount; l++, y += ch)
	{
		if (y >= bottom)
			break;
		if (p->flags & CPRINT_RALIGN)
			x = right - Font_LineWidth(line_start[l], line_end[l]);
		else if (p->flags & CPRINT_LALIGN)
			x = left;
		else
			x = left + (right - left - Font_LineWidth(line_start[l], line_end[l]))/2;

		if (mousemoved && mousey >= y && mousey < y+ch)
		{
			conchar_t *linkstart;
			linkstart = Font_CharAt(mousex - x, line_start[l], line_end[l]);

			//scan backwards to find any link enclosure
			if (linkstart)
				for(linkstart = linkstart-1; linkstart >= line_start[l]; linkstart--)
				{
					if (*linkstart == CON_LINKSTART)
					{
						//found one
						p->cursorchar = linkstart;
						break;
					}
					if (*linkstart == CON_LINKEND)
					{
						//some other link ended here. don't use its start.
						break;
					}
				}
		}

		remaining -= line_end[l]-line_start[l];
		if (remaining <= 0)
		{
			if (p->time_off && (p->flags&(CPRINT_TYPEWRITER|CPRINT_PERSIST))==CPRINT_TYPEWRITER)
				p->time_off = scr_centertime.value;	//reset the timeout while we're still truncating it.
			line_end[l] += remaining;
			if (line_end[l] <= line_start[l])
				line_end[l] = line_start[l];
		}

		if (p->cursorchar && p->cursorchar >= line_start[l] && p->cursorchar < line_end[l] && *p->cursorchar == CON_LINKSTART)
		{
			conchar_t *linkend;
			int s, e;
			for (linkend = p->cursorchar; linkend < line_end[l]; linkend++)
				if (*linkend == CON_LINKEND)
					break;

			s = x+Font_LineWidth(line_start[l], p->cursorchar);
			e = x+Font_LineWidth(line_start[l], linkend);

			//draw a 2-pixel underscore (behind the text).
			R2D_ImageColours(SRGBA(0.3,0.3,0.3, 1));	//mouseover.
			R2D_FillBlock((s*vid.width)/(float)vid.rotpixelwidth, ((y+Font_CharHeight()-2)*vid.height)/(float)vid.rotpixelheight, ((e - s)*vid.width)/(float)vid.rotpixelwidth, (2*vid.height)/(float)vid.rotpixelheight);
			R2D_Flush();
			R2D_ImageColours(SRGBA(1, 1, 1, 1));
		}

		Font_LineDraw(x, y, line_start[l], line_end[l]);

		if (remaining <= 0 || l == linecount-1)
		{
			if ((p->flags&(CPRINT_TYPEWRITER|CPRINT_PERSIST))==CPRINT_TYPEWRITER && l < linecount && ((int)(realtime*4)&1))
			{
				x = x+Font_LineWidth(line_start[l], line_end[l]);
				Font_DrawChar(x, y, CON_WHITEMASK, 0xe00b);
			}
			break;
		}
	}

	Font_EndString(font);

	return linecount;
}

static void Key_CenterPrintActivate(int pnum)
{
	char *link;
	cprint_t *p = scr_centerprint[pnum];
	link = SCR_CopyCenterPrint(p);
	if (link)
	{

		if (link[0] == '^' && link[1] == '[')
		{
			//looks like it might be a link!
			char *end = NULL;
			char *info;
			for (info = link + 2; *info; )
			{
				if (info[0] == '^' && info[1] == ']')
					break; //end of tag, with no actual info, apparently
				if (*info == '\\')
					break;
				else if (info[0] == '^' && info[1] == '^')
					info+=2;
				else
					info++;
			}
			for(end = info; *end; )
			{
				if (end[0] == '^' && end[1] == ']')
				{
					//okay, its a valid link that they clicked
					*end = 0;

#ifdef PLUGINS
					if (!Plug_ConsoleLink(link+2, info, ""))
#endif
#ifdef CSQC_DAT
					if (!CSQC_ConsoleLink(link+2, info))
#endif
						Key_DefaultLinkClicked(NULL, link+2, info);

					break;
				}
				if (end[0] == '^' && end[1] == '^')
					end+=2;
				else
					end++;
			}
		}
	}
}
qboolean Key_Centerprint(int key, int unicode, unsigned int devid)
{
	int pnum;
	cprint_t *p;

	if (key == K_MOUSE1)
	{
		//figure out which player has the cursor
		for (pnum = 0; pnum < cl.splitclients; pnum++)
		{
			if (cl.playerview[pnum].gamerectknown == cls.framecount)
				Key_CenterPrintActivate(pnum);
		}
		return true;	//handled
	}
	else if (key == K_MOUSE2)
	{
		for (pnum = 0; pnum < cl.splitclients; pnum++)
		{
			p = scr_centerprint[pnum];
			if (p)
				p->flags &= ~CPRINT_CURSOR;
		}
		return true;
	}
	else if ((key == K_ENTER ||
			  key == K_KP_ENTER ||
			  key == K_GP_DIAMOND_RIGHT) && devid < countof(scr_centerprint))
	{
		p = scr_centerprint[devid];
		if (p && p->cursorchar)
			Key_CenterPrintActivate(devid);
		return true;
	}
	else if ((key == K_UPARROW ||
			  key == K_LEFTARROW ||
			  key == K_KP_UPARROW ||
			  key == K_KP_LEFTARROW ||
			  key == K_GP_DPAD_UP ||
			  key == K_GP_DPAD_LEFT) && devid < countof(scr_centerprint))
	{
		p = scr_centerprint[devid];
		if (p)
		{
			if (!p->cursorchar)
				p->cursorchar = p->string + p->charcount;
			while (--p->cursorchar >= p->string)
			{
				if (*p->cursorchar == CON_LINKSTART)
					return true;	//found one
			}
			p->cursorchar = NULL;
		}
		return true;
	}
	else if ((key == K_DOWNARROW ||
			  key == K_RIGHTARROW ||
			  key == K_KP_DOWNARROW ||
			  key == K_KP_RIGHTARROW ||
			  key == K_GP_DPAD_DOWN ||
			  key == K_GP_DPAD_RIGHT) && devid < countof(scr_centerprint))
	{
		p = scr_centerprint[devid];
		if (p)
		{
			if (!p->cursorchar)
				p->cursorchar = p->string-1;
			while (++p->cursorchar < p->string + p->charcount)
			{
				if (*p->cursorchar == CON_LINKSTART)
					return true;	//found one
			}
			p->cursorchar = NULL;	//hit the end
		}
		return true;
	}

	return false;
}

void SCR_CheckDrawCenterString (void)
{
	int pnum;
	cprint_t *p;

	Key_Dest_Remove(kdm_centerprint);

	for (pnum = 0; pnum < cl.splitclients; pnum++)
	{
#ifdef QUAKESTATS
		if (IN_DrawWeaponWheel(pnum))
		{	//we won't draw the cprint, but it also won't fade while the wwheel is shown.
			continue;
		}
#endif

		p = scr_centerprint[pnum];
		if (!p)
			continue;
		if (p->time_off <= 0 && !(p->flags & CPRINT_PERSIST))	//'/P' prefix doesn't time out
		{	//this one is done. move to the next.
			if (SCR_CenterPrintPop(pnum))
				pnum++;
			continue;
		}

		p->time_off -= host_frametime;

		if (Key_Dest_Has(~(kdm_game|kdm_centerprint)))	//don't let progs guis/centerprints interfere with the game menu
			continue;					//should probably allow the console with a scissor region or something.

#ifdef QUAKEHUD
		if (cl.playerview[pnum].sb_showscores || cl.playerview[pnum].sb_showteamscores)	//this was annoying
			continue;
#endif

		if (cl.playerview[pnum].gamerectknown == cls.framecount)
		{
			SCR_DrawCenterString(&cl.playerview[pnum].gamerect, p, font_default);
			if (p->flags & CPRINT_CURSOR)
				Key_Dest_Add(kdm_centerprint);
		}
	}
}

int R_DrawTextField(int x, int y, int w, int h, const char *text, unsigned int defaultmask, unsigned int fieldflags, struct font_s *font, vec2_t fontscale)
{
	cprint_t p;
	vrect_t r;
	conchar_t buffer[16384];	//FIXME: make dynamic.
	int lines;

	p.cursorchar = NULL;
	p.string = buffer;
	p.stringbytes = sizeof(buffer);
	r.x = x;
	r.y = y;
	r.width = w;
	r.height = h;

	p.flags = fieldflags;
	p.charcount = COM_ParseFunString(defaultmask, text, p.string, p.stringbytes, false) - p.string;
	p.time_off = scr_centertime.value;
	p.time_start = cl.time;
	*p.titleimage = 0;


	lines = SCR_DrawCenterString(&r, &p, font);

//	SCR_CopyCenterPrint(&p);
	return lines;
}

qboolean SCR_HardwareCursorIsActive(void)
{
	if (Key_MouseShouldBeFree())
		return !!scr_curcursor;
	return false;
}
/*FTESurf Patch 3070: the mouse pointer when no image is set. It was a near-black arrow of 8x15 pixels at every resolution.
  Now it is drawn for the size it is shown at, so it is sharp at any: 26 pixels high at 1080p, 35 at 1440p, 52 at 4K, and
  never smaller than that on a desktop that enlarges things.*/
static int SCR_PointerHeight(void)
{
	extern cvar_t cl_cursorscale;
	float scale = max(1, max(vid.pixelheight/1080.0f, vid.desktopscale));
	return bound(16, 26*scale*bound(0.5, cl_cursorscale.value, 4) + 0.5, 160);
}
//signed distance to the edge of an arrow one unit high with its tip at 0,0; negative inside
static float SCR_PointerDistance(float x, float y)
{
	static const vec2_t corner[] = {{0,0}, {0,0.86}, {0.195,0.685}, {0.325,0.985}, {0.465,0.925}, {0.337,0.63}, {0.60,0.61}};
	float best = 9;
	qboolean inside = false;
	int i, j;
	for (i = 0, j = countof(corner)-1; i < countof(corner); j = i++)
	{
		float ex = corner[j][0]-corner[i][0], ey = corner[j][1]-corner[i][1];
		float px = x-corner[i][0], py = y-corner[i][1];
		float along = bound(0, (px*ex + py*ey) / (ex*ex + ey*ey), 1);
		float dx = px - ex*along, dy = py - ey*along;
		best = min(best, dx*dx + dy*dy);
		if ((corner[i][1] > y) != (corner[j][1] > y) && px < ex*py/ey)
			inside = !inside;
	}
	return inside?-sqrt(best):sqrt(best);
}
//white to sky blue (the menu's accent) with a dark edge and a soft shadow, as RGBA. *hot is the tip, on both axes
static qbyte *SCR_DrawPointer(int size, int *width, int *height, int *hot)
{
	static const vec3_t top = {255,255,255}, bottom = {140,196,248}, rim = {10,13,20};
	float edge = max(1.25, size*0.07), blur = size*0.07;
	int x, y, i, pad = ceil(edge+1);
	qbyte *data, *out;

	*hot = pad;
	*width = ceil(size*0.62 + 2*pad + 2*blur);
	*height = ceil(size + 2*pad + 2.5*blur);
	out = data = BZ_Malloc(*width * *height * 4);
	for (y = 0; y < *height; y++)
	{
		for (x = 0; x < *width; x++, out += 4)
		{
			float px = x+0.5-pad, py = y+0.5-pad, down = bound(0, py/size, 1);
			float d = SCR_PointerDistance(px/size, py/size)*size;
			float fill = bound(0, 0.5-d, 1), solid = bound(0, 0.5-(d-edge), 1);
			float behind = SCR_PointerDistance((px-blur*0.45)/size, (py-blur*0.8)/size)*size;
			float shadow = bound(0, 0.5-(behind-edge)/(2*blur), 1);
			float alpha = solid + (1-solid)*0.45*shadow*shadow*(3-2*shadow);
			for (i = 0; i < 3; i++)
				out[i] = alpha?(rim[i] + (top[i]+(bottom[i]-top[i])*down - rim[i])*fill)*solid/alpha + 0.5:0;
			out[3] = alpha*255 + 0.5;
		}
	}
	return data;
}
void SCR_DrawCursor(void)
{
	extern cvar_t cl_cursor, cl_cursorbiasx, cl_cursorbiasy, cl_cursorscale, cl_prydoncursor;
	mpic_t *p;
	char *newc;
	int prydoncursornum = 0;
	extern qboolean cursor_active;
	struct key_cursor_s *kcurs;
	void *oldcurs = NULL;

	if (cursor_active && cl_prydoncursor.ival > 0)
		prydoncursornum = cl_prydoncursor.ival;
	else if (!Key_MouseShouldBeFree())
		return;

	if ((key_dest_mask & key_dest_absolutemouse & kdm_prompt))
	{
		if (promptmenu&&promptmenu->cursor)
			kcurs = promptmenu->cursor;
		else
			kcurs = &key_customcursor[kc_console];
	}
	//choose the cursor based upon the module that has primary focus
	else if (key_dest_mask & key_dest_absolutemouse & (kdm_console|kdm_cwindows))
		kcurs = &key_customcursor[kc_console];
	else if ((key_dest_mask & key_dest_absolutemouse & kdm_menu))
	{
		if (topmenu&&topmenu->cursor)
			kcurs = topmenu->cursor;
		else
			kcurs = &key_customcursor[kc_console];
	}
	else// if (key_dest_mask & key_dest_absolutemouse)
		kcurs = &key_customcursor[prydoncursornum?kc_console:kc_game];

	if (kcurs == &key_customcursor[kc_console])
	{
		if (!*cl_cursor.string || prydoncursornum>1)
			newc = va("gfx/prydoncursor%03i.lmp", prydoncursornum);
		else
			newc = cl_cursor.string;
		if (strcmp(kcurs->name, newc) || kcurs->hotspot[0] != cl_cursorbiasx.value || kcurs->hotspot[1] != cl_cursorbiasy.value || kcurs->scale != cl_cursorscale.value)
		{
			kcurs->dirty = true;
			Q_strncpyz(kcurs->name, newc, sizeof(kcurs->name));
			kcurs->hotspot[0] = cl_cursorbiasx.value;
			kcurs->hotspot[1] = cl_cursorbiasy.value;
			kcurs->scale = cl_cursorscale.value;
		}
	}

	if (vrui.enabled && kcurs->handle)
		kcurs->dirty = true;
	if (kcurs->drawnheight && (kcurs->drawnheight != SCR_PointerHeight() || kcurs->drawnscale != vid.desktopscale))
		kcurs->dirty = true;

	if (kcurs->dirty)
	{
		if (kcurs->scale <= 0 || !*kcurs->name)
		{
			kcurs->hotspot[0] = cl_cursorbiasx.value;
			kcurs->hotspot[1] = cl_cursorbiasy.value;
			kcurs->scale = cl_cursorscale.value;
		}

		kcurs->dirty = false;
		kcurs->drawnheight = 0;
		oldcurs = kcurs->handle;
		if (rf->VID_CreateCursor && !vrui.enabled && strcmp(kcurs->name, "none"))
		{
			image_t dummytex;
			flocation_t loc;
			char bestname[MAX_QPATH];
			unsigned int bestflags;
			qbyte *rgbadata;
			uploadfmt_t format;
			void *filedata = NULL;
			int filelen = 0, width, height;

			kcurs->handle = NULL;

			memset(&dummytex, 0, sizeof(dummytex));
			dummytex.flags = IF_NOREPLACE;	//no dds files
			*bestname = 0;

			//first try the named image, if possible
			if (!filedata && *kcurs->name)
			{
				dummytex.ident = kcurs->name;
				if (Image_LocateHighResTexture(&dummytex, &loc, bestname, sizeof(bestname), &bestflags))
					filelen = FS_LoadFile(bestname, &filedata);
			}
			if (!filedata)
			{
				dummytex.ident = "gfx/cursor.lmp";
				if (Image_LocateHighResTexture(&dummytex, &loc, bestname, sizeof(bestname), &bestflags))
					filelen = FS_LoadFile(bestname, &filedata);
			}
			if (!filedata)
			{
				int hot;
				kcurs->drawnheight = SCR_PointerHeight();
				kcurs->drawnscale = vid.desktopscale;
				rgbadata = SCR_DrawPointer(kcurs->drawnheight, &width, &height, &hot);
				kcurs->handle = rf->VID_CreateCursor(rgbadata, width, height, PTI_RGBA8, hot, hot, 1);
				BZ_Free(rgbadata);
			}
			else if (!filedata)
				FS_FreeFile(filedata);	//format not okay, just free it.
			else
			{	//raw file loaded.
				rgbadata = ReadRawImageFile(filedata, filelen, &width, &height, &format, true, bestname);
				FS_FreeFile(filedata);
				if (rgbadata)
				{	//image loaded properly, yay
					if ((format==PTI_BGRX8 || format==PTI_RGBX8 || format==PTI_LLLX8) && !strchr(bestname, ':'))
						Image_ReadExternalAlpha(rgbadata, width, height, bestname, &format);

					kcurs->handle = rf->VID_CreateCursor(rgbadata, width, height, format, kcurs->hotspot[0], kcurs->hotspot[1], kcurs->scale);	//try the fallback
					BZ_Free(rgbadata);
				}
			}
		}
		else
			kcurs->handle = NULL;
	}

	if (scr_curcursor != kcurs->handle)
	{
		scr_curcursor = kcurs->handle;
		rf->VID_SetCursor(scr_curcursor);
	}
	if (oldcurs)
		rf->VID_DestroyCursor(oldcurs);

	if (scr_curcursor)
		return;
	//system doesn't support a hardware cursor, so try to draw a software one.

	if (!strcmp(kcurs->name, "none"))
		return;

	p = R2D_SafeCachePic(kcurs->name);
	if (!p || !R_GetShaderSizes(p, NULL, NULL, false))
		p = R2D_SafeCachePic("gfx/cursor.lmp");
	if (p && R_GetShaderSizes(p, NULL, NULL, false))
	{
		R2D_ImageColours(1, 1, 1, 1);
		R2D_Image(mousecursor_x-kcurs->hotspot[0], mousecursor_y-kcurs->hotspot[1], p->width*cl_cursorscale.value, p->height*cl_cursorscale.value, 0, 0, 1, 1, p);
	}
	else
	{
		float x, y, size = max(8, SCR_PointerHeight() * (float)vid.height / max(1, vid.pixelheight));
		Font_BeginScaledString(font_default, mousecursor_x, mousecursor_y, size, size, &x, &y);
		x -= Font_CharScaleWidth(CON_WHITEMASK, '+' | 0xe000)/2;
		y -= Font_CharHeight()/2;
		Font_DrawScaleChar(x, y, CON_WHITEMASK, '+' | 0xe000);
		Font_EndString(font_default);
	}
}
static void SCR_DrawSimMTouchCursor(void)
{
	int i;
	float x, y;
	for (i = 0; i < 8; i++)
	{
		if (multicursor_active[i])
		{
			Font_BeginScaledString(font_default, multicursor_x[i], multicursor_y[i], 8, 8, &x, &y);
			x -= Font_CharScaleWidth(CON_WHITEMASK, '+' | 0xe000)/2;
			y -= Font_CharHeight()/2;
			Font_DrawScaleChar(x, y, CON_WHITEMASK, '+' | 0xe000);
			Font_EndString(font_default);
		}
	}
}

////////////////////////////////////////////////////////////////
//TEI_SHOWLMP2 (not 3)
//
typedef struct showpic_s {
	struct showpic_s *next;
	qbyte zone;
	qboolean persist;
	float fadedelay;
	short x, y, w, h;
	char *name;
	char *picname;
	char *tcommand;
} showpic_t;
showpic_t *showpics;
double showpics_touchtime;

static void SP_RecalcXY ( float *xx, float *yy, int origin )
{
	int midx, midy;
	float x,y;

	x = xx[0];
	y = yy[0];

	midy = vid.height * 0.5;// >>1
	midx = vid.width * 0.5;// >>1

	switch (origin)
	{
		//tei's original encoding
		case SL_ORG_NW:
			break;
		case SL_ORG_NE:
			x = vid.width - x;//Inv
			break;
		case SL_ORG_SW:
			y = vid.height - y;//Inv
			break;
		case SL_ORG_SE:
			y = vid.height - y;//inv
			x = vid.width - x;//Inv
			break;
		case SL_ORG_CC:
			y = midy + (y - 8000);//NegCoded
			x = midx + (x - 8000);//NegCoded
			break;
		case SL_ORG_CN:
			x = midx + (x - 8000);//NegCoded
			break;
		case SL_ORG_CS:
			x = midx + (x - 8000);//NegCoded
			y = vid.height - y;//Inverse
			break;
		case SL_ORG_CW:
			y = midy + (y - 8000);//NegCoded
			break;
		case SL_ORG_CE:
			y = midy + (y - 8000);//NegCoded
			x = vid.height - x; //Inverse
			break;

		//spike's attempt to provide sane origins that are a little more predictable.
		case SL_ORG_TL:
			break;
		case SL_ORG_TR:
			x += vid.width;
			break;
		case SL_ORG_BL:
			y += vid.height;
			break;
		case SL_ORG_BR:
			x += vid.width;
			y += vid.height;
			break;
		case SL_ORG_MM:
			x += midx;
			y += midy;
			break;
		case SL_ORG_TM:
			x += midx;
			break;
		case SL_ORG_BM:
			x += midx;
			y += vid.height;
			break;
		case SL_ORG_ML:
			y += midy;
			break;
		case SL_ORG_MR:
			x += vid.height;
			y += midy;
			break;

		default:
			break;
	}

	xx[0] = x;
	yy[0] = y;
}
void SCR_ShowPics_Draw(void)
{
	downloadlist_t *failed;
	float x, y, a = 1;
	showpic_t *sp;
	mpic_t *p;
	for (sp = showpics; sp; sp = sp->next)
	{
		x = sp->x;
		y = sp->y;
		SP_RecalcXY(&x, &y, sp->zone);
		if (!*sp->picname)
			continue;

		for (failed = cl.faileddownloads; failed; failed = failed->next)
		{	//don't try displaying ones that we know to have failed.
			if (!strcmp(failed->rname, sp->picname))
				break;
		}
		if (failed)
			continue;

		if (sp->fadedelay && showpics_touchtime+sp->fadedelay < realtime)
		{
			a = 1+(showpics_touchtime+sp->fadedelay-realtime);
			if (a > 1)
				a = 1;	//shouldn't really happen, w/e.
			else if (a <= 0)
				continue;
			R2D_ImageColours(1,1,1,a);
		}
		else if (a != 1)
			R2D_ImageColours(1,1,1,a=1);

		p = R2D_SafeCachePic(sp->picname);
		if (!p || !R_GetShaderSizes(p, NULL, NULL, false))
		{
			if (sp->h > 8)
				Draw_FunStringWidth(x-2, y + (sp->h-8)/2, sp->name, sp->w+4, 2, false);	//slightly wider, to try to somewhat deal with 16:10 resolutions...
		}
		else
			R2D_ScalePic(x, y, sp->w?sp->w:p->width, sp->h?sp->h:p->height, p);
	}

	if (a != 1)
		R2D_ImageColours(1,1,1,1);
}
const char *SCR_ShowPics_ClickCommand(float cx, float cy, qboolean istouch)
{
	downloadlist_t *failed;
	float x, y, w, h;
	showpic_t *sp;
	mpic_t *p;
	qboolean tryload = istouch && !showpics_touchtime;
	float bestdist = istouch?16:1;
	const char *best = NULL;
	showpics_touchtime = realtime;
	for (sp = showpics; sp; sp = sp->next)
	{
		if (!sp->tcommand || !*sp->tcommand)
			continue;

		tryload = false;

		x = sp->x;
		y = sp->y;
		w = sp->w;
		h = sp->h;
		SP_RecalcXY(&x, &y, sp->zone);

		if (!w || !h)
		{
			if (!*sp->picname)
				continue;
			for (failed = cl.faileddownloads; failed; failed = failed->next)
			{	//don't try displaying ones that we know to have failed.
				if (!strcmp(failed->rname, sp->picname))
					break;
			}
			if (failed)
				continue;
			p = R2D_SafeCachePic(sp->picname);
			if (!p)
				continue;
			w = w?w:sp->w;
			h = h?h:sp->h;
		}

		x = bound(x, cx, x+w)-cx;
		y = bound(y, cy, y+h)-cy;
		x = max(fabs(x),fabs(y));
		if (bestdist > x)
		{	//looks like this one is closer to the cursor
			bestdist = x;
			best = sp->tcommand;
			if (bestdist <= 0)	//use the first that's inside.
				break;
		}
	}

	if (tryload)
		Cbuf_AddText("exec touch.cfg\n", RESTRICT_LOCAL);
	return best;
}

//all=false clears only server pics, not ones from configs.
void SCR_ShowPic_ClearAll(qboolean persistflag)
{
	showpic_t **link, *sp;
	int pnum;

	for (pnum = 0; pnum < MAX_SPLITS; pnum++)
	{
		while (SCR_CenterPrintPop(pnum))
			;
	}

	if (!persistflag)
		showpics_touchtime = 0;	//map change. gamedir may have changed too.
	for (link = &showpics; (sp=*link); )
	{
		if (sp->persist != persistflag)
		{
			link = &sp->next;
			continue;
		}
		
		*link = sp->next;

		Z_Free(sp->name);
		Z_Free(sp->picname);
		Z_Free(sp->tcommand);
		Z_Free(sp);
	}
}

showpic_t *SCR_ShowPic_Find(char *name)
{
	showpic_t *sp, *last;
	for (sp = showpics; sp; sp = sp->next)
	{
		if (!strcmp(sp->name, name))
			return sp;
	}

	if (showpics)
	{
		for (last = showpics; last->next; last = last->next)
			;
	}
	else
		last = NULL;
	sp = Z_Malloc(sizeof(showpic_t));
	if (last)
	{
		last->next = sp;
		sp->next = NULL;
	}
	else
	{
		sp->next = showpics;
		showpics = sp;
	}
	sp->name = Z_Malloc(strlen(name)+1);
	strcpy(sp->name, name);
	sp->picname = Z_Malloc(1);
	sp->x = 0;
	sp->y = 0;
	sp->zone = 0;

	return sp;
}

void SCR_ShowPic_Create(void)
{
	int zone = MSG_ReadByte();
	showpic_t *sp;
	char *s;

	sp = SCR_ShowPic_Find(MSG_ReadString());

	s = MSG_ReadString();

	Z_Free(sp->picname);
	sp->picname = Z_Malloc(strlen(s)+1);
	strcpy(sp->picname, s);
	sp->zone = zone;
	sp->x = MSG_ReadShort();
	sp->y = MSG_ReadShort();

	CL_CheckOrEnqueDownloadFile(sp->picname, sp->picname, 0);
}

void SCR_ShowPic_Hide(void)
{
	showpic_t *sp, *prev;

	sp = SCR_ShowPic_Find(MSG_ReadString());

	if (sp == showpics)
		showpics = sp->next;
	else
	{
		for (prev = showpics; prev->next != sp; prev = prev->next)
			;
		prev->next = sp->next;
	}

	Z_Free(sp->name);
	Z_Free(sp->picname);
	Z_Free(sp);
}

void SCR_ShowPic_Move(void)
{
	int zone = MSG_ReadByte();
	showpic_t *sp;

	sp = SCR_ShowPic_Find(MSG_ReadString());

	sp->zone = zone;
	sp->x = MSG_ReadShort();
	sp->y = MSG_ReadShort();
}

void SCR_ShowPic_Update(void)
{
	showpic_t *sp;
	char *s;

	sp = SCR_ShowPic_Find(MSG_ReadString());

	s = MSG_ReadString();

	Z_Free(sp->picname);
	sp->picname = Z_Malloc(strlen(s)+1);
	strcpy(sp->picname, s);

	CL_CheckOrEnqueDownloadFile(sp->picname, sp->picname, 0);
}

static int SCR_ShowPic_MapZone(char *zone)
{
	//sane coding scheme
	if (!Q_strcasecmp(zone, "tr"))
		return SL_ORG_TR;
	if (!Q_strcasecmp(zone, "tl"))
		return SL_ORG_TL;
	if (!Q_strcasecmp(zone, "br"))
		return SL_ORG_BR;
	if (!Q_strcasecmp(zone, "bl"))
		return SL_ORG_BL;
	if (!Q_strcasecmp(zone, "mm"))
		return SL_ORG_MM;
	if (!Q_strcasecmp(zone, "tm"))
		return SL_ORG_TM;
	if (!Q_strcasecmp(zone, "bm"))
		return SL_ORG_BM;
	if (!Q_strcasecmp(zone, "mr"))
		return SL_ORG_MR;
	if (!Q_strcasecmp(zone, "ml"))
		return SL_ORG_MR;

	//compasy directions (but uses tei's coding scheme...)
	if (!Q_strcasecmp(zone, "nw"))
		return SL_ORG_NW;
	if (!Q_strcasecmp(zone, "ne"))
		return SL_ORG_NE;
	if (!Q_strcasecmp(zone, "sw"))
		return SL_ORG_SW;
	if (!Q_strcasecmp(zone, "sw"))
		return SL_ORG_SE;
	if (!Q_strcasecmp(zone, "cc"))
		return SL_ORG_CC;
	if (!Q_strcasecmp(zone, "cn"))
		return SL_ORG_CN;
	if (!Q_strcasecmp(zone, "cs"))
		return SL_ORG_CS;
	if (!Q_strcasecmp(zone, "cw"))
		return SL_ORG_CW;
	if (!Q_strcasecmp(zone, "ce"))
		return SL_ORG_CE;

	return atoi(zone);
}
void SCR_ShowPic_Script_f(void)
{
	char *imgname;
	char *name;
	char *tcommand;
	int x, y, w, h;
	int zone;
	showpic_t *sp;
	float fadedelay;

	imgname = Cmd_Argv(1);
	name = Cmd_Argv(2);
	x = atoi(Cmd_Argv(3));
	y = atoi(Cmd_Argv(4));
	zone = SCR_ShowPic_MapZone(Cmd_Argv(5));

	w = atoi(Cmd_Argv(6));
	h = atoi(Cmd_Argv(7));
	tcommand = Cmd_Argv(8);
	fadedelay = atof(Cmd_Argv(9));


	sp = SCR_ShowPic_Find(name);

	Z_Free(sp->picname);
	Z_Free(sp->tcommand);
	sp->picname = Z_StrDup(imgname);
	sp->tcommand = Z_StrDup(tcommand);

	sp->zone = zone;
	sp->x = x;
	sp->y = y;
	sp->w = w;
	sp->h = h;
	sp->fadedelay = fadedelay;

	if (!sp->persist)
		sp->persist = !Cmd_FromGamecode();

}

void SCR_ShowPic_Remove_f(void)
{
	SCR_ShowPic_ClearAll(!Cmd_FromGamecode());
}

//=============================================================================

void QDECL SCR_Fov_Callback (struct cvar_s *var, char *oldvalue)
{
	if (var->value < 10)
		Cvar_ForceSet(var, "10");
	//highs are capped elsewhere. this allows fisheye to use this cvar automatically.
}

void QDECL SCR_Viewsize_Callback (struct cvar_s *var, char *oldvalue)
{
	if (var->value < 30)
	{
		Cvar_ForceSet (var, "30");
		return;
	}
	if (var->value > 120)
	{
		Cvar_ForceSet (var, "120");
		return;
	}
}

void QDECL CL_Sbar_Callback(struct cvar_s *var, char *oldvalue)
{
}

void SCR_CrosshairPosition(playerview_t *pview, float *x, float *y)
{
	extern cvar_t cl_crossx, cl_crossy, crosshaircorrect, v_viewheight;

	vrect_t rect;
	rect = r_refdef.vrect;

	if (cl.worldmodel && crosshaircorrect.ival)
	{
		float adj;
		trace_t tr;
		vec3_t end;
		vec3_t start;
		vec3_t right, up, fwds;

		AngleVectors(pview->simangles, fwds, right, up);

		VectorCopy(pview->simorg, start);
		start[2]+=16;
		VectorMA(start, 100000, fwds, end);

		memset(&tr, 0, sizeof(tr));
		tr.fraction = 1;
		cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, NULLFRAMESTATE, NULL, start, end, vec3_origin, vec3_origin, false, MASK_WORLDSOLID, &tr);
		start[2]-=16;
		if (tr.fraction != 1)
		{
			adj=pview->viewheight;
			if (v_viewheight.value < -7)
				adj+=-7;
			else if (v_viewheight.value > 4)
				adj+=4;
			else
				adj+=v_viewheight.value;

			start[2]+=adj;
			Matrix4x4_CM_Project(tr.endpos, end, pview->simangles, start, r_refdef.fov_x, r_refdef.fov_y);
			*x = rect.x+rect.width*end[0] + cl_crossx.value;
			*y = rect.y+rect.height*(1-end[1]) + cl_crossy.value;
			return;
		}
	}

	*x = rect.x + rect.width/2 + cl_crossx.value;
	*y = rect.y + rect.height/2 + cl_crossy.value;
}

/*
=================
SCR_SizeUp_f

Keybinding command
=================
*/
void SCR_SizeUp_f (void)
{
	if (Cmd_FromGamecode())
		Cvar_ForceSet(&scr_viewsize,va("%i", scr_viewsize.ival+10));
	else
		Cvar_SetValue (&scr_viewsize,scr_viewsize.value+10);
}


/*
=================
SCR_SizeDown_f

Keybinding command
=================
*/
void SCR_SizeDown_f (void)
{
	if (Cmd_FromGamecode())
		Cvar_ForceSet(&scr_viewsize,va("%i", scr_viewsize.ival-10));
	else
		Cvar_SetValue (&scr_viewsize,scr_viewsize.value-10);
}

//============================================================================

void SCR_StringXY(const char *str, float x, float y)
{
	const char *s2;
	int px, py;
	unsigned int codepoint;
	int error;
	//pick the largest of the two. this is to avoid awkwardness with fonts that lack a version <12 pixels high.
	struct font_s *font = (Font_CharVHeight(font_console)>Font_CharVHeight(font_default))?font_console:font_default;

	Font_BeginString(font, ((x<0)?vid.width:x), ((y<0)?vid.height - sb_lines:y), &px, &py);

	if (x < 0)
	{
		for (s2 = str; *s2; )
		{
			codepoint = unicode_decode(&error, s2, &s2, true);
			px -= Font_CharWidth(CON_WHITEMASK, codepoint);
		}
	}

	if (y < 0)
		py += y*Font_CharHeight();

	while (*str)
	{
		codepoint = unicode_decode(&error, str, &str, true);
		px = Font_DrawChar(px, py, CON_WHITEMASK, codepoint);
	}
	Font_EndString(font);
}

/*
==============
SCR_DrawTurtle
==============
*/
void SCR_DrawTurtle (void)
{
	static int      count;

	if (!scr_showturtle.ival || !scr_turtle)
		return;

	if (host_frametime <= 1.0/scr_turtlefps.value)
	{
		count = 0;
		return;
	}

	count++;
	if (count < 3)
		return;

	R2D_ScalePic (scr_vrect.x, scr_vrect.y, 64, 64, scr_turtle);
}

void SCR_DrawDisk (void)
{
	extern float fs_accessed_time;
	if ((float)realtime - fs_accessed_time > scr_diskicontimeout.value)
		return;
	if (!draw_disc || !scr_showdisk.ival)
		return;

	if (!R_GetShaderSizes(draw_disc, NULL, NULL, true))
		SCR_StringXY("FS", scr_showdisk_x.value, scr_showdisk_y.value);
	else
		R2D_ScalePic (scr_showdisk_x.value + (scr_showdisk_x.value<0?vid.width:0), scr_showdisk_y.value + (scr_showdisk_y.value<0?vid.height:0), 24, 24, draw_disc);
}

/*
==============
SCR_DrawNet
==============
*/
void SCR_DrawNet (void)
{
	if (realtime - cls.netchan.last_received < scr_neticontimeout.value)
		return;
	if (cls.demoplayback || !scr_net)
		return;

	R2D_ScalePic (scr_vrect.x+64, scr_vrect.y, 64, 64, scr_net);
}

void R_GetGPUUtilisation(float *gpu, float *mem)
{
#ifdef __linux__
	static qboolean tried;
	typedef void *nvmlDevice_t;
	struct nvmlUtilization_s
	{
		unsigned int gpu;
		unsigned int mem;
	} util = {~0u,~0u};
	static int (*nvmlDeviceGetUtilizationRates) (nvmlDevice_t device, struct nvmlUtilization_s *utilization);
	static nvmlDevice_t dev;
	if (!tried)
	{
		int (*nvmlInit_v2) (void);
		int (*nvmlDeviceGetHandleByIndex_v2) (unsigned int index, nvmlDevice_t *device);
		dllhandle_t *nvml;
		dllfunction_t funcs[] =
		{
			{(void**)&nvmlInit_v2, "nvmlInit_v2"},
			{(void**)&nvmlDeviceGetHandleByIndex_v2, "nvmlDeviceGetHandleByIndex_v2"},
			{(void**)&nvmlDeviceGetUtilizationRates, "nvmlDeviceGetUtilizationRates"},
			{NULL}
		};
		tried = true;

		nvml = Sys_LoadLibrary("libnvidia-ml.so.1", funcs);
		if (nvml)
		{
			if (!nvmlInit_v2())
				if (nvmlDeviceGetHandleByIndex_v2(0, &dev))
					dev = NULL;
		}
	}

	if (dev)
		nvmlDeviceGetUtilizationRates(dev, &util);
	*gpu = (util.gpu == ~0u)?-1:(util.gpu/100.0);
	*mem = (util.mem == ~0u)?-1:(util.mem/100.0);
#else
	*gpu = *mem = -1;
#endif
}

void SCR_DrawFPS (void)
{
	extern cvar_t show_fps;
	static double lastupdatetime;
	static double lastsystemtime;
	double t;
	extern int fps_count;
	static float lastfps;
	char str[80];
	extern cvar_t cl_fakeframes;

	float frametime;

	static float gpu=-1, gpumem=-1;

	if (!show_fps.ival)
		return;

	t = Sys_DoubleTime();
	if ((t - lastupdatetime) >= 1.0)
	{
		lastfps = fps_count/(t - lastupdatetime);
		fps_count = 0;
		lastupdatetime = t;

		if (developer.ival)
			R_GetGPUUtilisation(&gpu, &gpumem);	//not all that accurate, but oh well.
		else
			gpu=gpumem=-1;
	}
	frametime = t - lastsystemtime;
	lastsystemtime = t;

	if (show_fps.value < 0)
		R_FrameTimeGraph(frametime, 0);
	else if (show_fps.value > 1)
		R_FrameTimeGraph(frametime, show_fps.value-1);
	if (cl_fakeframes.ival!=0)
		sprintf(str, "%3.1f FPS(x%i)", lastfps, max(0,cl_fakeframes.ival)+1);
	else
		sprintf(str, "%3.1f FPS", lastfps);
	SCR_StringXY(str, show_fps_x.value, show_fps_y.value);

	if (gpu>=0)
	{
		sprintf(str, "%.0f%% GPU", gpu*100);
		SCR_StringXY(str, show_fps_x.value, (show_fps_y.value>=0)?(show_fps_y.value+8):(show_fps_y.value-1));
	}
/*	if (gpumem>=0)
	{
		sprintf(str, "%.0f%% VRAM Bus", gpumem*100);
		SCR_StringXY(str, show_fps_x.value, (show_fps_y.value>=0)?(show_fps_y.value+16):(show_fps_y.value-2));
	}*/
}

void SCR_DrawClock(void)
{
	struct tm *newtime;
	time_t long_time;
	char str[16];

	if (!show_clock.ival)
		return;

	time( &long_time );
	newtime = localtime( &long_time );
	if (show_clock.ival == 2)
		strftime( str, sizeof(str)-1, "%I:%M %p   ", newtime);
	else
		strftime( str, sizeof(str)-1, "%H:%M    ", newtime);

	SCR_StringXY(str, show_clock_x.value, show_clock_y.value);
}

void SCR_DrawGameClock(void)
{
#ifdef QUAKESTATS
	float showtime;
	int minutes;
	int seconds;
	char str[16];
	int flags;
	float timelimit;

	if (!show_gameclock.ival)
		return;

	flags = (show_gameclock.value-1);
	if (flags & 1)
		timelimit = 60 * atof(InfoBuf_ValueForKey(&cl.serverinfo, "timelimit"));
	else
		timelimit = 0;

	if (cl.matchstate == MATCH_STANDBY)
		showtime = cl.servertime;
	else if (cl.playerview[0].statsf[STAT_MATCHSTARTTIME])
		showtime = timelimit - (cl.servertime - cl.playerview[0].statsf[STAT_MATCHSTARTTIME]/1000);
	else 
		showtime = timelimit - (cl.servertime - cl.matchgametimestart);

	if (showtime < 0)
		showtime *= -1;

	minutes = showtime/60;
	seconds = (int)showtime - (minutes*60);
	sprintf(str, "%02i:%02i", minutes, seconds);

	SCR_StringXY(str, show_gameclock_x.value, show_gameclock_y.value);
#endif
}

/*
==============
DrawPause
==============
*/
void SCR_DrawPause (void)
{
	mpic_t  *pic;

	if (!scr_showpause.ival)               // turn off for screenshots
		return;

	if (!cl.paused)
		return;

#ifndef CLIENTONLY
	if (sv.active && sv.paused == PAUSE_AUTO)
		return;
#endif

	if (Key_Dest_Has(kdm_menu))
		return;

	pic = R2D_SafeCachePic ("gfx/pause.lmp");
	if (pic)
	{
		R2D_ScalePic ( (vid.width - pic->width)/2,
			(vid.height - 48 - pic->height)/2, pic->width, pic->height, pic);
	}
	else
		Draw_FunString((vid.width-strlen("Paused")*8)/2, (vid.height-8)/2, "Paused");
}



/*
==============
SCR_DrawLoading
==============
*/

int			total_loading_size, current_loading_size, loading_stage;
char		*loadingfile;
static qboolean scr_loadingreleased;	//FTESurf Patch 1258: SCR_ReleaseLoadingPlaque dropped the plaque for a download
int CL_DownloadRate(void);

int SCR_GetLoadingStage(void)
{
	return loading_stage;
}
//FTESurf Patch 1453: see SCR_NoteTextureSource.  seen: any thread; sent/order/hold: main thread.
static volatile qbyte scr_texseen[10];
static qbyte scr_texsent[10], scr_texorder[10], scr_texcount;
static qboolean scr_texhold;
static void SCR_TexSourcesReset(void)
{
	memset((void*)scr_texseen, 0, sizeof(scr_texseen));
	memset(scr_texsent, 0, sizeof(scr_texsent));
	scr_texcount = 0;
}
void SCR_SetLoadingStage(int stage)
{
	switch(stage)
	{
	case LS_NONE:
		if (loadingfile)
			Z_Free(loadingfile);
		loadingfile = NULL;
		Cvar_ForceSet(&scr_loadingstep, "");	//FTESurf Patch 1244: no load in progress
		Cvar_ForceSet(&scr_loadingmap, "");	//Patch 1265
		Cvar_ForceSet(&scr_shaderprep, "");
		scr_disabled_for_loading = scr_drawloading = false;
		scr_loadingreleased = false;	//Patch 1258
		break;
	case LS_CONNECTION:
		SCR_TexSourcesReset();	//Patch 1453: each load lists its own
		SCR_SetLoadingFile("waiting for connection...");
		break;
	case LS_SERVER:
		SCR_TexSourcesReset();
		SCR_SetLoadingFile("starting server...");
		break;
	case LS_CLIENT:
		SCR_SetLoadingFile("receiving map info");
		break;
	}
	loading_stage = stage;
}
//FTESurf Patch 1022: scr_loadtimes.  A stage runs from its label to the next; a repeated label is
//one stage, so a model loop split across frames sums.
static double lt_begin, lt_mark, lt_small;
static int lt_smalln, lt_stages;
static char lt_label[128];
void SCR_LoadTimesStage(const char *next)
{
	double now = Sys_DoubleTime(), ms;

	if (!lt_begin)
		return;
	ms = (now - lt_mark) * 1000;
	if (*lt_label)
	{
		lt_stages++;
		if (ms >= scr_loadtimes.value)
			Con_Printf("loadtime: %8.1f ms  %s\n", ms, lt_label);
		else
		{
			lt_small += ms;
			lt_smalln++;
		}
	}
	Q_strncpyz(lt_label, next, sizeof(lt_label));
	lt_mark = now;
}
//At the server's map change and again at its serverdata: the second marks the first's stage.
void SCR_LoadTimesBegin(const char *label)
{
	if (scr_loadtimes.value <= 0)
		lt_begin = 0;
	else if (lt_begin && Sys_DoubleTime() - lt_mark < 120)
		SCR_LoadTimesStage(label);
	else
	{
		lt_begin = lt_mark = Sys_DoubleTime();
		lt_small = 0;
		lt_smalln = lt_stages = 0;
		Q_strncpyz(lt_label, label, sizeof(lt_label));
	}
}
void SCR_LoadTimesEnd(void)
{
	if (!lt_begin)
		return;
	SCR_LoadTimesStage("");
	Con_Printf("loadtime: %8.1f ms  TOTAL, %i stages (%i under %g ms: %.1f ms)\n",
		(lt_mark - lt_begin) * 1000, lt_stages, lt_smalln, scr_loadtimes.value, lt_small);
	lt_begin = 0;
}

//FTESurf Patch 1244: a gamecode loading screen redrawn while the main thread waits on loader work
//(COM_WorkerPartialSync) or steps through a load, at most 60 times a second.  Only where
//GLSCR_UpdateScreen draws the loading screen alone (scr_disabled_for_loading), never inside a
//screen update already drawing it, never while the menu's VM runs.
qboolean scr_loadingdraw;
qboolean scr_loadingpumping;	//GLSCR_UpdateScreen skips the font and sRGB work for a pump's update
double scr_loadingswap;		//the loading branch's last swap, the pump's or a frame's
qboolean SCR_LoadingPumpWanted(void)
{
#ifdef MENU_DAT
	return scr_disabled_for_loading && qrenderer != QR_NONE && MP_UsingGamecodeLoadingScreen();
#else
	return false;
#endif
}
static void SCR_LoadingStepSet(const char *str);
//FTESurf Patch 1453: the games this load's textures came from.  Any thread (the loader workers) marks
//a game the first time; the main thread's pump turns a new one into the step "textures <list so far>".
//Once per game per load: the source flips constantly (map, HL2, CS:S), and each step breaks a model run.
static const char *const scr_texsrcname[] = {"", "CS:S", "HL2", "CS:GO", "TF2", "Portal 2", "Portal", "Momentum",
	"the map", "World of Surf"};
void SCR_NoteTextureSource(const char *pack)
{
	char low[MAX_OSPATH];
	int id;
	if (!pack || !*pack)
		return;
	Q_strncpyz(low, pack, sizeof(low));
	Q_strlwr(low);
	if (strstr(low, ".bsp"))
		id = 8;
	else if (strstr(low, "global offensive") || strstr(low, "csgo"))
		id = 3;
	else if (strstr(low, "team fortress") || !strncmp(low, "tf/", 3) || strstr(low, "/tf/"))
		id = 4;
	else if (strstr(low, "portal 2") || strstr(low, "portal2"))
		id = 5;
	else if (strstr(low, "portal"))
		id = 6;
	else if (strstr(low, "counter-strike source") || strstr(low, "cstrike"))
		id = 1;
	else if (strstr(low, "momentum"))
		id = 7;
	else if (strstr(low, "half-life 2") || strstr(low, "hl2"))
		id = 2;
	else
		id = 9;
	if (!scr_texseen[id])
	{
		if (developer.ival)
			Con_DPrintf("loadscreen: textures from %s (%s)\n", scr_texsrcname[id], pack);
		scr_texseen[id] = 1;
	}
}

void SCR_LoadingPump(void)
{
	double now;
	qboolean oldwarndraw;

	if (!scr_texhold && loading_stage != LS_NONE && Sys_IsMainThread())
	{	//Patch 1453: before the early-outs, so a stage with no redraw still records it
		int id, n = scr_texcount;
		for (id = 1; id < countof(scr_texseen); id++)
			if (scr_texseen[id] && !scr_texsent[id])
			{
				scr_texsent[id] = 1;
				scr_texorder[scr_texcount++] = id;
			}
		if (scr_texcount != n)
		{
			char step[128] = "textures ";
			for (id = 0; id < scr_texcount; id++)
			{
				if (id)
					Q_strncatz(step, ", ", sizeof(step));
				Q_strncatz(step, scr_texsrcname[scr_texorder[id]], sizeof(step));
			}
			SCR_LoadingStepSet(step);
		}
	}
	if (scr_loadingdraw || scr_loadingpumping || (qrenderer != QR_OPENGL && qrenderer != QR_VULKAN) ||
		!Sys_IsMainThread() || !SCR_LoadingPumpWanted())
		return;
#ifdef MENU_DAT
	if (MP_Executing())
		return;
#endif
	now = Sys_DoubleTime();
	//where GLSCR_UpdateScreen would leave the loading branch for a full frame: not mid-function
	if (now - scr_disabled_time > 59 || Key_Dest_Has(~kdm_game))	//59: GLSCR_UpdateScreen re-reads the clock for its 60 (Patch 1259 review)
		return;
	if (now - scr_loadingswap < 1.0/60 && now >= scr_loadingswap)
		return;
	oldwarndraw = r_refdef.warndraw;
	r_refdef.warndraw = false;
	scr_loadingpumping = true;
	SCR_UpdateScreen();
	scr_loadingpumping = false;
	r_refdef.warndraw = oldwarndraw;
}

// P2381: don't change the timed loading step or take scr_loadingrefresh's full
// frame path while the renderer holds its program list. Only pump the card.
void SCR_ShaderPrep(const char *phase, int compiled, double elapsed)
{
	char status[80];
	if (loading_stage == LS_NONE || !SCR_LoadingPumpWanted())
		return;
	Q_snprintfz(status, sizeof(status), "%s %i %.1f", phase, compiled, elapsed);
	Cvar_ForceSet(&scr_shaderprep, status);
	if (!elapsed)
		scr_loadingswap = 0;
	scr_texhold = true;
	SCR_LoadingPump();
	scr_texhold = false;
}

void SCR_ShaderPrepDone(double elapsed)
{
	char seconds[32];
	Q_snprintfz(seconds, sizeof(seconds), "%.3f", elapsed);
	Cvar_ForceSet(&scr_lastshaderprep, seconds);
	if (*scr_shaderprep.string)
	{
		Cvar_ForceSet(&scr_shaderprep, "");
		if (elapsed >= 0.25)
			SCR_LoadingPump();
	}
}

//Patch 1453: a step before one long call (a game's mount), drawn past the 60 Hz limit -- bhop_landmark's
//CS:GO mount came 3 ms after "starting server..." drew and stalled 5.6 s on it unseen -- and not replaced
//by a texture source noted meanwhile (the card picture's, on a lobby join; P1453 review).
void SCR_SetLoadingFileNow(char *str)
{
	scr_loadingswap = 0;
	scr_texhold = true;
	SCR_SetLoadingFile(str);
	scr_texhold = false;
}

//The step's bookkeeping, without a redraw.  No va(): callers hold va() strings across this
//(Sound_CheckDownload's name, through CL_CheckOrEnqueDownloadFile; FTESurf Patch 1258 review).
static void SCR_LoadingStepSet(const char *str)
{
	static int seq;
	char num[16];
	SCR_LoadTimesStage(str);

	if (loadingfile)
		Z_Free(loadingfile);
	loadingfile = Z_Malloc(strlen(str)+1);
	strcpy(loadingfile, str);
	Cvar_ForceSet(&scr_loadingstep, str);	//FTESurf Patch 1244
	Q_snprintfz(num, sizeof(num), "%i", ++seq);
	Cvar_ForceSet(&scr_loadingseq, num);
}
void SCR_SetLoadingFile(char *str)
{
	if (loadingfile && !strcmp(loadingfile, str))
		return;
	SCR_LoadingStepSet(str);

	if (scr_loadingrefresh.ival)
	{
		qboolean oldwarndraw = r_refdef.warndraw;
		r_refdef.warndraw = false;
		SCR_UpdateScreen();
		r_refdef.warndraw = oldwarndraw;
	}
	else
		SCR_LoadingPump();
}

void SCR_DrawLoading (qboolean opaque)
{
	int sizex, x, y, w, h;
	mpic_t  *pic;
	char *s;

	if (CSQC_UseGamecodeLoadingScreen())
		return;	//will be drawn as part of the regular screen updates
#ifdef MENU_DAT
	if (MP_UsingGamecodeLoadingScreen())
	{
		if (opaque)
			MP_Draw();
		return;	//menuqc should have just drawn whatever overlays it wanted.
	}
#endif
#ifdef MENU_NATIVECODE
	if (mn_entry && mn_entry->DrawLoading)
	{
		mn_entry->DrawLoading(host_frametime);
		return;
	}
#endif

	//int mtype = M_GameType(); //unused variable
	y = vid.height/2;

	if (R2D_DrawLevelshot())
		;
	else if (opaque)
	{
		R2D_ImageColours(0, 0, 0, 1);
		R2D_FillBlock(0, 0, vid.width, vid.height);
		R2D_ImageColours(1, 1, 1, 1);
		R2D_ConsoleBackground (0, vid.height, true);
	}

	if (scr_showloading.ival)
	{
		char *qname = scr_loadingscreen_picture.string;

#ifdef HEXEN2
		int qdepth = COM_FDepthFile(qname, true);
		int h2depth = COM_FDepthFile("gfx/menu/loading.lmp", true);

		if (qdepth < h2depth && h2depth != FDEPTH_MISSING)
		{	//hexen2 files.
			//hexen2 has some fancy sliders built into its graphics in specific places. so this is messy.
			pic = R2D_SafeCachePic ("gfx/menu/loading.lmp");
			if (R_GetShaderSizes(pic, &w, &h, true))
			{
				int		size, count, offset;

				if (!scr_drawloading && loading_stage == 0)
					return;

				offset = (vid.width - w)/2;
				R2D_ScalePic (offset, 0, w, h, pic);

				if (loading_stage == LS_NONE)
					return;

				if (total_loading_size)
					size = current_loading_size * 106 / total_loading_size;
				else
					size = 0;

				if (loading_stage == LS_CLIENT)
					count = size;
				else
					count = 106;

				R2D_ImagePaletteColour (136, 1.0);
				R2D_FillBlock (offset+42, 87, count, 1);
				R2D_FillBlock (offset+42, 87+5, count, 1);
				R2D_ImagePaletteColour (138, 1.0);
				R2D_FillBlock (offset+42, 87+1, count, 4);

				if (loading_stage == LS_SERVER)
					count = size;
				else
					count = 0;

				R2D_ImagePaletteColour(168, 1.0);
				R2D_FillBlock (offset+42, 97, count, 1);
				R2D_FillBlock (offset+42, 97+5, count, 1);
				R2D_ImagePaletteColour(170, 1.0);
				R2D_FillBlock (offset+42, 97+1, count, 4);

				y = 104;
			}
		}
		else
#endif
		{	//quake files
			pic = R2D_SafeCachePic (qname);
			if (R_GetShaderSizes(pic, &w, &h, true))
			{
				float f = 1;
				w *= scr_loadingscreen_scale.value;
				h *= scr_loadingscreen_scale.value;
				switch(scr_loadingscreen_scale_limit.ival)
				{
				default:
					break;
				case 1:
					f = max(w/vid.width,h/vid.height);
					break;
				case 2:
					f = min(w/vid.width,h/vid.height);
					break;
				case 3:
					f = w/vid.width;
					break;
				case 4:
					f = h/vid.height;
					break;
				}
				if (f > 1)
				{
					w /= f;
					h /= f;
				}
				x = ((int)vid.width - w)/2;
				y = ((int)vid.height - 48 - h)/2;
				R2D_ScalePic (x, y, w, h, pic);
				x = (vid.width/2) - 96;
				y += h + 8;

				//make sure our loading crap will be displayed.
				if (y > vid.height-32)
					y = vid.height-32;
			}
			else
			{
				x = (vid.width/2) - 96;
				y = (vid.height/2) - 8;

				Draw_FunString((vid.width-7*8)/2, y-16, "Loading");
			}

			if (!total_loading_size)
				total_loading_size = 1;
			if (loading_stage > LS_CONNECTION)
			{
				sizex = current_loading_size * 192 / total_loading_size;
				if (loading_stage == LS_SERVER)
				{
					R2D_ImageColours(1.0, 0.0, 0.0, 1.0);
					R2D_FillBlock(x, y, sizex, 16);
					R2D_ImageColours(0.0, 0.0, 0.0, 1.0);
					R2D_FillBlock(x+sizex, y, 192-sizex, 16);
				}
				else
				{
					R2D_ImageColours(1.0, 1.0, 0.0, 1.0);
					R2D_FillBlock(x, y, sizex, 16);
					R2D_ImageColours(1.0, 0.0, 0.0, 1.0);
					R2D_FillBlock(x+sizex, y, 192-sizex, 16);
				}

				R2D_ImageColours(1, 1, 1, 1);
				Draw_FunString(x+8, y+4, va("Loading %s... %i%%",
					(loading_stage == LS_SERVER) ? "server" : "client",
					current_loading_size * 100 / total_loading_size));
			}
			y += 16;

			if (loadingfile)
			{
				Draw_FunString(x+8, y+4, loadingfile);
				y+=16;
			}
		}
	}
	R2D_ImageColours(1, 1, 1, 1);

	if (cl.downloadlist || cls.download)
	{
		unsigned int fcount;
		qofs_t tsize;
		qboolean sizeextra;

		x = vid.width/2 - 160;

		CL_GetDownloadSizes(&fcount, &tsize, &sizeextra);
		//downloading files?
		if (cls.download)
			Draw_FunString(x+8, y+4, va("Downloading %s... %i%%",
				cls.download->localname,
				(int)cls.download->percent));

		if (tsize > 1024*1024*16)
		{
			Draw_FunString(x+8, y+8+4, va("%5ukbps %8umb%s remaining (%i files)",
				(unsigned int)(CL_DownloadRate()/1000.0f),
				(unsigned int)(tsize/(1024*1024)),
				sizeextra?"+":"",
				fcount));
		}
		else
		{
			Draw_FunString(x+8, y+8+4, va("%5ukbps %8ukb%s remaining (%i files)",
				(unsigned int)(CL_DownloadRate()/1000.0f),
				(unsigned int)(tsize/1024),
				sizeextra?"+":"",
				fcount));
		}

		y+= 16+8;
	}
	else if ((s=CL_TryingToConnect()))
	{
		char *nl;
		if (!strchr(s, '\n'))
			s = va("^bConnecting to: %s...", s);

		for (;s; s = nl)
		{
			nl = strchr(s, '\n');
			if (nl)
				*nl++ = 0;
			Draw_FunStringWidth(0, y+4, s, vid.width, 2, false);
			y += 8;
		}
	}
}

void SCR_BeginLoadingPlaque (void)
{
	if (cls.state != ca_active && cls.protocol != CP_QUAKE3)
		return;

	if (!scr_initialized)
		return;

//	if (key_dest == key_console) //not really appropriate if client is to show it on a remote server.
//		return;

// redraw with no console and the loading plaque
	if (!scr_disabled_for_loading)
	{
		qboolean oldwarndraw = r_refdef.warndraw;
		Sbar_Changed ();
		r_refdef.warndraw = false;
		scr_drawloading = true;
		SCR_UpdateScreen ();
		scr_drawloading = false;
		scr_disabled_for_loading = true;
		r_refdef.warndraw = oldwarndraw;
	}

	scr_disabled_time = Sys_DoubleTime();	//realtime tends to change... Hmmm....
}

//FTESurf Patch 1258: a menu QC loading screen keeps its stage through a load's downloads; ending it
//at the enqueue ("release console") let con_stayhidden show a black screen over the load.  Its plaque
//drops only while a download runs (frames and the menu's m_draw keep going) and is back for the loads
//between them, where the loading pumps need it.
qboolean SCR_GamecodeLoadingActive(void)
{
#ifdef MENU_DAT
	return loading_stage != LS_NONE && MP_UsingGamecodeLoadingScreen();
#else
	return false;
#endif
}
//A download starts.  No va() (callers' names may be va() strings) and no redraw (menu builtins start
//downloads, and MP_Draw does not nest).
void SCR_ReleaseLoadingPlaque(const char *dlname)
{
	char step[MAX_OSPATH+16];
	if (!SCR_GamecodeLoadingActive())
		return;
	scr_disabled_for_loading = false;
	scr_drawloading = false;
	scr_loadingreleased = true;
	Q_snprintfz(step, sizeof(step), "download %s", dlname);
	if (!loadingfile || strcmp(loadingfile, step))
		SCR_LoadingStepSet(step);
}
//A download finished, or none is left: the plaque is back, with a fresh 60 s, for the loads after it
//(CL_DownloadFinished loads a downloaded world on the spot: 22 s for surf_eternity).
void SCR_ResumeLoadingPlaque(void)
{
	if (!scr_loadingreleased || scr_disabled_for_loading || !SCR_GamecodeLoadingActive() || !qrenderer || Key_Dest_Has(~kdm_game))
		return;
	scr_disabled_for_loading = true;
	scr_disabled_time = Sys_DoubleTime();
	scr_loadingreleased = false;	//once per download (review 4): CL_RequestNextDownload calls this every frame, and GLSCR's 60 s must stand
}

void SCR_EndLoadingPlaque (void)
{
//	if (!scr_initialized)
//		return;

	scr_disabled_for_loading = false;
	*levelshotname = '\0';
	SCR_SetLoadingStage(0);
	scr_drawloading = false;
}

void SCR_ImageName (const char *mapname)
{
	//assume levelshots/foo
	strcpy(levelshotname, "levelshots/");
	COM_FileBase(mapname, levelshotname + strlen(levelshotname), sizeof(levelshotname)-strlen(levelshotname));
	if (strcmp(scr_loadingmap.string, levelshotname + 11))	//FTESurf Patch 1265: the base name, for a gamecode loading screen
		Cvar_ForceSet(&scr_loadingmap, levelshotname + 11);

	if (qrenderer && scr_loadingscreen_aspect.ival >= 0 && *mapname)
	{
		R_LoadHiResTexture(levelshotname, NULL, IF_NOWORKER|IF_UIPIC|IF_NOPICMIP|IF_NOMIPMAP|IF_CLAMP);

		if (!R_GetShaderSizes(R2D_SafeCachePic (levelshotname), NULL, NULL, true))
		{
			//try maps/foo
			strcpy(levelshotname, "maps/");
			COM_FileBase(mapname, levelshotname + strlen(levelshotname), sizeof(levelshotname)-strlen(levelshotname));
			if (!R_GetShaderSizes(R2D_SafeCachePic (levelshotname), NULL, NULL, true))
			{
				*levelshotname = '\0';
				if (scr_disabled_for_loading)
					return;
			}
		}
	}
	else
	{
		*levelshotname = '\0';
		if (scr_disabled_for_loading)
			return;
	}

	scr_drawloading = true;
	if (qrenderer != QR_NONE)
	{
		qboolean oldwarndraw = r_refdef.warndraw;
		r_refdef.warndraw = false;
		Sbar_Changed ();
		SCR_UpdateScreen ();
		r_refdef.warndraw = oldwarndraw;
	}

	scr_disabled_time = Sys_DoubleTime();	//realtime tends to change... Hmmm....
	scr_disabled_for_loading = true;
}


//=============================================================================


/*
==================
SCR_SetUpToDrawConsole
==================
*/
void SCR_SetUpToDrawConsole (void)
{
	extern int startuppending;	//true if we're downloading media or something and have not yet triggered the startup action (read: main menu or cinematic)
	float fullscreenpercent = 1;
#ifdef ANDROID
	//android has an onscreen imm that we don't want to obscure
	fullscreenpercent = scr_consize.value;
#endif
	if (!con_stayhidden.ival && (!Key_Dest_Has(~(kdm_console|kdm_game))) && (!cl.sendprespawn && cl.worldmodel && cl.worldmodel->loadstate != MLS_LOADED))
	{
		//force console to fullscreen if we're loading stuff (but don't necessarily force focus)
//		Key_Dest_Add(kdm_console);
		scr_con_target = scr_con_current = vid.height * fullscreenpercent;
	}
	else if (!startuppending && !Key_Dest_Has(kdm_menu) && (!Key_Dest_Has(~((!con_stayhidden.ival?kdm_console:0)|kdm_prompt|kdm_game))) && SCR_GetLoadingStage() == LS_NONE && cls.state < ca_active && !CSQC_UnconnectedOkay(false))
	{
		//go fullscreen if we're not doing anything
		if (con_curwindow && !cls.state && !scr_drawloading && !Key_Dest_Has(kdm_console))
		{
			Key_Dest_Add(kdm_cwindows);
			scr_con_target = 0; // not looking at an normal console
		}
#ifdef VM_UI
		else if (q3 && q3->ui.OpenMenu())
			scr_con_current = scr_con_target = 0;	//force instantly hidden.
#endif
		else
		{
			qboolean legacyfullscreen = false;
			if (cls.state < ca_demostart)
			{
				if (con_stayhidden.ival)
				{	//go to the menu instead of the console.
					extern int startuppending;
					if (!scr_drawloading && SCR_GetLoadingStage() == LS_NONE)
					{
						if (CL_TryingToConnect())	//if we're trying to connect, make sure there's a loading/connecting screen showing instead of forcing the menu visible
							SCR_SetLoadingStage(LS_CONNECTION);
						else if (!Key_Dest_Has(kdm_menu) && !Key_Dest_Has(kdm_prompt) && !PM_IsApplying() && !startuppending)	//don't force anything until the startup stuff has been done
							M_ToggleMenu_f();
					}
				}
				else
				{	//nothing happening, make sure the console is visible or something.
					if (!scr_drawloading)
					{
						if (SCR_GetLoadingStage() == LS_NONE && CL_TryingToConnect())	//if we're trying to connect, make sure there's a loading/connecting screen showing instead of forcing the menu visible
							SCR_SetLoadingStage(LS_CONNECTION);
						else
							Key_Dest_Add(kdm_console);
					}
					legacyfullscreen = true;
				}
			}

			if (startuppending)
				scr_con_target = 0;	//not made any decisions yet
			else if (Key_Dest_Has(kdm_console) || legacyfullscreen)
				scr_con_current = scr_con_target = vid.height * fullscreenpercent; // force instantly to fullscreen
			else
				scr_con_target = 0;
		}
	}
	else if (Key_Dest_Has(kdm_console))
	{
		//go half-screen if we're meant to have the console visible
		scr_con_target = vid.height*scr_consize.value;    // half screen
		if (scr_con_target < 32)
			scr_con_target = 32;	//prevent total loss of console.
		else if (scr_con_target>vid.height)
			scr_con_target = vid.height;
	}
	else
		scr_con_target = 0;                               // scroll to nothing

	if (scr_con_target < scr_con_current)
	{
		scr_con_current -= scr_conspeed.value*host_frametime * (vid.height/320.0f);
		if (scr_con_target > scr_con_current)
			scr_con_current = scr_con_target;

	}
	else if (scr_con_target > scr_con_current)
	{
		scr_con_current += scr_conspeed.value*host_frametime * (vid.height/320.0f);
		if (scr_con_target < scr_con_current)
			scr_con_current = scr_con_target;
	}

	if (scr_con_current>vid.height)
		scr_con_current = vid.height;

	if (clearconsole++ < vid.numpages)
	{
		Sbar_Changed ();
	}
	else if (clearnotify++ < vid.numpages)
	{
	}
}

/*
==================
SCR_DrawConsole
==================
*/
void SCR_DrawConsole (qboolean noback)
{
	if (!scr_con_current)
	{
		if (!Key_Dest_Has(kdm_console|kdm_menu))
			Con_DrawNotify ();      // only draw notify in game
	}
	if (vrui.enabled)	//make the console all-or-nothing when its a vr ui.
		Con_DrawConsole (scr_con_target?vid.height:0, noback);
	else
		Con_DrawConsole (scr_con_current, noback);
	if (scr_con_current || Key_Dest_Has(kdm_cwindows))
		clearconsole = 0;
}


/*
==============================================================================

						SCREEN SHOTS

==============================================================================
*/

/*
==================
SCR_ScreenShot_f
==================
*/
//FTESurf Patch 2516: the naming half of SCR_ScreenShot_f, so a Vulkan shot is named when its copy lands.
//arg is the command's name argument, or NULL for the next free <map>_NNN.
#ifdef VKQUAKE
static qboolean SCR_ScreenShotReserved (const char *name);
#endif
static qboolean SCR_ScreenShotName (const char *arg, char *pcxname, size_t pcxsize)
{
	int                     i;
	vfsfile_t *vfs;

	if (arg)
	{
		/*
		  FTESurf: a NAMED screenshot honours scr_sshot_prefix's directory, the
		  same way every sibling command already does.

		  This branch used to copy the argument straight into pcxname and add an
		  extension, ignoring the prefix entirely -- so `screenshot` with no
		  argument wrote screenshots/fte-<date>-0.png while `screenshot foo`
		  wrote foo.png into the gamedir ROOT.  Two commands, one name, two
		  destinations, and the odd one out is the one every script uses.

		  screenshot_mega, _stereo, _360 and _vr all resolve this by keeping the
		  prefix's path and replacing only its basename (COM_SkipPath), which is
		  what makes "screenshots/fte-" mean a folder AND a filename stem.  This
		  is that idiom, copied verbatim rather than reinvented.

		  The name check moved onto the ARGUMENT because pcxname now holds the
		  prefix by the time the name goes in -- checking the joined string would
		  test our own prefix rather than the user's input.
		*/
		char *mangle;
		if (strstr (arg, "..") || strchr(arg, ':') || *arg == '.' || *arg == '/')
		{
			Con_Printf("Screenshot name refused\n");
			return false;
		}
		Q_strncpyz(pcxname, scr_sshot_prefix.string, pcxsize);
		mangle = COM_SkipPath(pcxname);
		Q_snprintfz(mangle, pcxsize - (mangle - pcxname), "%s", arg);
		COM_DefaultExtension (pcxname, scr_sshot_type.string, pcxsize);
	}
	else
	{
		int stop = 1000;
		char stem[MAX_QPATH];
		/*
		FTESurf Patch 211: name an unnamed screenshot after the map, <map>_000.png,
		counting up per map.

		The COUNTER IS THE PROBE, not stored state.  The loop below already walks
		i upward until a name is free, so numbering per map falls out of changing
		the stem: nothing to persist, nothing to reset on a map change, it survives
		a restart, and deleting _001 refills 001 rather than leaving a hole.  That
		is why this is three lines and not a table of per-map counters.

		The prefix contributes its DIRECTORY only.  scr_sshot_prefix is a directory
		AND a filename stem ("screenshots/fte-"), and <map> is already the stem we
		want, so keeping "fte-" would produce screenshots/fte-surf_666_000.png.
		COM_SkipPath is the same call the named branch above uses to split the two
		halves, so both branches agree about what the cvar means.

		scr_sshot_mapname 0 restores the <date>-<n> form byte for byte.
		*/
		if (scr_sshot_mapname.ival && cl.worldmodel && *cl.worldmodel->name)
			COM_FileBase(cl.worldmodel->name, stem, sizeof(stem));	//maps/surf_666.bsp -> surf_666
		else if (scr_sshot_mapname.ival)
			Q_strncpyz(stem, "menu", sizeof(stem));	//no map loaded: cl.worldmodel is NULL at the menu
		else
		{
			time_t tm = time(NULL);
			strftime(stem, sizeof(stem), "%Y%m%d%H%M%S", localtime(&tm));
		}
	//
	// find a file name to save it to
	//
		for (i=0 ; i<stop ; i++)
		{
			if (scr_sshot_mapname.ival)
			{
				char dir[MAX_QPATH];
				Q_strncpyz(dir, scr_sshot_prefix.string, sizeof(dir));
				*COM_SkipPath(dir) = 0;	//"screenshots/fte-" -> "screenshots/"
				Q_snprintfz(pcxname, pcxsize, "%s%s_%03i.%s", dir, stem, i, scr_sshot_type.string);
			}
			else
				Q_snprintfz(pcxname, pcxsize, "%s%s-%i.%s", scr_sshot_prefix.string, stem, i, scr_sshot_type.string);

			if (!(vfs = FS_OpenVFS(pcxname, "rb", FS_GAMEONLY)))
			{
#ifdef VKQUAKE
				if (SCR_ScreenShotReserved(pcxname))
					continue;	//FTESurf Patch 2516: a Vulkan shot still being written
#endif
				break;  // file doesn't exist
			}
			VFS_CLOSE(vfs);
		}
		if (i==stop)
		{
			Con_Printf ("SCR_ScreenShot_f: Couldn't create sequentially named file\n");
			return false;
		}
	}
	return true;
}

#ifdef VKQUAKE
//FTESurf Patch 2516. Named when the command runs (the name's map is this one, and a renderer restart frees the world
//before the copy lands); reserved here rather than by an empty file, so the next probe skips it until it is written.
//`now`: the renderer is tearing down, so write on this thread; NULL pixels: no frame was copied.
typedef void (*vkshotgot_t) (void *ctx, void *rgbdata, qintptr_t bytestride, size_t width, size_t height, enum uploadfmt fmt, qboolean now);
qboolean VKVID_RequestScreenShot(vkshotgot_t got, void *ctx);
typedef struct
{
	char pcxname[MAX_QPATH], displayname[1024];
	qintptr_t bytestride;
	size_t width, height;
	enum uploadfmt fmt;
	qboolean ok;
} scr_vkshot_t;	//the pixels follow once copied
#define SCR_VKSHOTS 8
static scr_vkshot_t *scr_vkshot[SCR_VKSHOTS];	//named and not yet written
static qboolean SCR_ScreenShotReserved (const char *name)
{
	int i;
	for (i = 0; i < SCR_VKSHOTS; i++)
		if (scr_vkshot[i] && !strcmp(scr_vkshot[i]->pcxname, name))
			return true;
	return false;
}
static void SCR_ScreenShot_VKDone (scr_vkshot_t *shot)
{
	int i;
	for (i = 0; i < SCR_VKSHOTS; i++)
		if (scr_vkshot[i] == shot)
			scr_vkshot[i] = NULL;
	BZ_Free(shot);
}
static void SCR_ScreenShot_VKWrote (void *ctx, void *data, size_t a, size_t b)
{
	scr_vkshot_t *shot = data;
	if (shot->ok)
		Con_Printf ("Wrote %s\n", shot->displayname);
	else
		Con_Printf (CON_ERROR "Couldn't write %s\n", shot->displayname);
	SCR_ScreenShot_VKDone(shot);
}
static void SCR_ScreenShot_VKWrite (void *ctx, void *data, size_t a, size_t b)
{	//a loader thread: the encode took ~200 ms of a frame at 1920x1080
	scr_vkshot_t *shot = data;
	void *pixels = shot+1;
	shot->ok = SCR_ScreenShot(shot->pcxname, FS_GAMEONLY, &pixels, 1, shot->bytestride, shot->width, shot->height, shot->fmt, false);
	COM_AddWork(WG_MAIN, SCR_ScreenShot_VKWrote, NULL, shot, 0, 0);
}
static void SCR_ScreenShot_VKGot (void *ctx, void *rgbdata, qintptr_t bytestride, size_t width, size_t height, enum uploadfmt fmt, qboolean now)
{
	scr_vkshot_t *shot = ctx, *grown;
	int i;
	if (!rgbdata || !(grown = BZ_Realloc(shot, sizeof(*shot) + bytestride*height)))
	{
		Con_Printf (CON_ERROR "Couldn't write %s: no frame was copied\n", shot->displayname);
		SCR_ScreenShot_VKDone(shot);
		return;
	}
	for (i = 0; i < SCR_VKSHOTS; i++)
		if (scr_vkshot[i] == shot)
			scr_vkshot[i] = grown;
	shot = grown;
	shot->bytestride = bytestride;
	shot->width = width;
	shot->height = height;
	shot->fmt = fmt;
	memcpy(shot+1, rgbdata, bytestride*height);
	if (now)
	{	//R_ShutdownRenderer already synced the loaders; nothing may be queued past it
		void *pixels = shot+1;
		shot->ok = SCR_ScreenShot(shot->pcxname, FS_GAMEONLY, &pixels, 1, shot->bytestride, shot->width, shot->height, shot->fmt, false);
		SCR_ScreenShot_VKWrote(NULL, shot, 0, 0);
	}
	else
		COM_AddWork(WG_LOADER, SCR_ScreenShot_VKWrite, NULL, shot, 0, 0);
}
#endif

static void SCR_ScreenShot_f (void)
{
	char			displayname[1024];
	char            pcxname[MAX_QPATH];
	void *rgbbuffer;
	int stride, width, height;
	enum uploadfmt fmt;

	if (!VID_GetRGBInfo)
	{
		Con_Printf("Screenshots are not supported with the current renderer\n");
		return;
	}
#ifdef VKQUAKE
	//FTESurf Patch 2516: copied out of the next frame, after its render pass. Reading between frames
	//acquired an image VK_SCR_UpdateScreen then refused to draw past (P2109): the game froze for good.
	if (qrenderer == QR_VULKAN && !(latewarp2_active && latewarp2_shot))
	{
		scr_vkshot_t *shot;
		int i;
		for (i = 0; i < SCR_VKSHOTS && scr_vkshot[i]; i++)
			;
		if (i == SCR_VKSHOTS)
		{
			Con_Printf("Screenshot skipped: %i are still waiting for a frame or being written\n", SCR_VKSHOTS);
			return;
		}
		shot = BZ_Malloc(sizeof(*shot));
		if (!SCR_ScreenShotName(Cmd_Argc() == 2 ? Cmd_Argv(1) : NULL, shot->pcxname, sizeof(shot->pcxname)))
		{
			BZ_Free(shot);
			return;
		}
		if (SCR_ScreenShotReserved(shot->pcxname))
		{	//a named shot still being written: two writers would interleave one file
			Con_Printf("Screenshot skipped: %s is still being written\n", shot->pcxname);
			BZ_Free(shot);
			return;
		}
		FS_DisplayPath(shot->pcxname, FS_GAMEONLY, shot->displayname, sizeof(shot->displayname));
		scr_vkshot[i] = shot;
		if (!VKVID_RequestScreenShot(SCR_ScreenShot_VKGot, shot))
		{
			Con_Printf("Screenshot skipped\n");
			SCR_ScreenShot_VKDone(shot);
			return;
		}
		//Draw it now, as GL reads it now (`screenshot x; quit`, a cvar change after it); not in a recorded run, where
		//the extra frame would add a .view row (Rec_ViewFrame): there the next frame is the shot.
		if (!((int)cl.playerview[0].statsf[57] & 2))
		{	//FTESurf Patch 2857: a whole frame from the console, not menuqc or csqc drawing where it may not (pr_menu.c)
			qboolean oldwarndraw = r_refdef.warndraw;
			r_refdef.warndraw = false;
			SCR_UpdateScreen();
			r_refdef.warndraw = oldwarndraw;
		}
		return;
	}
#endif
	if (!SCR_ScreenShotName(Cmd_Argc() == 2 ? Cmd_Argv(1) : NULL, pcxname, sizeof(pcxname)))
		return;

	FS_DisplayPath(pcxname, FS_GAMEONLY, displayname, sizeof(displayname));

	if (latewarp2_active && latewarp2_shot)
	{	//FTESurf Patch 1928: r_latewarp 2's presenter owns the window, so it saves what it shows (the main thread has none to read)
		latewarp2_shot(pcxname);
		return;
	}
	rgbbuffer = VID_GetRGBInfo(&stride, &width, &height, &fmt);
	if (rgbbuffer)
	{
		//regarding metadata - we don't really know what's on the screen, so don't write something that may be wrong (eg: if there's only a console, don't claim that its a 360 image)
		if (SCR_ScreenShot(pcxname, FS_GAMEONLY, &rgbbuffer, 1, stride, width, height, fmt, false))
		{
			Con_Printf ("Wrote %s\n", displayname);
			BZ_Free(rgbbuffer);
			return;
		}
		BZ_Free(rgbbuffer);
		Con_Printf (CON_ERROR "Couldn't write %s\n", displayname);
	}
	else
		Con_Printf (CON_ERROR "Couldn't get colour buffer for screenshot\n");
}

void *SCR_ScreenShot_Capture(int fbwidth, int fbheight, int *stride, enum uploadfmt *fmt, qboolean no2d, qboolean hdr)
{
	int width, height;
	void *buf;
	qboolean okay = false;
	qboolean usefbo;
	qboolean oldwarndraw = r_refdef.warndraw;

	if (fbwidth == vid.fbpwidth && fbheight == vid.fbpheight && qrenderer != QR_VULKAN)
		usefbo = false;
#ifdef GLQUAKE
	else if (qrenderer == QR_OPENGL && gl_config.ext_framebuffer_objects)
		usefbo = true;
#endif
	else
		return NULL;

	if (usefbo)
	{
		r_refdef.warndraw = true;
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "megascreeny", sizeof(r_refdef.rt_destcolour[0].texname));
		/*vid.framebuffer =*/R2D_RT_Configure(r_refdef.rt_destcolour[0].texname, fbwidth, fbheight, (hdr&&sh_config.texfmt[PTI_RGBA16F])?PTI_RGBA16F:PTI_RGBA8, RT_IMAGEFLAGS);
		BE_RenderToTextureUpdate2d(true);
	}
	else
		r_refdef.warndraw = false;

	R2D_FillBlock(0, 0, vid.fbvwidth, vid.fbvheight);

#ifdef VM_CG
	if (!okay && q3 && q3->cg.Redraw(cl.time))
		okay = true;
#endif
#ifdef CSQC_DAT
	if (!okay && CSQC_DrawView())
		okay = true;
	if (usefbo)// && !*r_refdef.rt_destcolour[0].texname)
	{	//csqc protects its own. lazily.
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "megascreeny", sizeof(r_refdef.rt_destcolour[0].texname));
		BE_RenderToTextureUpdate2d(true);
	}
#endif
	if (!okay && r_worldentity.model)
	{
		V_RenderView (no2d);
		okay = true;
	}
	if (R2D_Flush)
		R2D_Flush();

	//fixme: add a way to get+save the depth values too
	if (!okay)
	{
		buf = NULL;
		*stride = width = height = 0;
		*fmt = TF_INVALID;
	}
	else
		buf = VID_GetRGBInfo(stride, &width, &height, fmt);

	if (usefbo)
	{
		R2D_RT_Configure(r_refdef.rt_destcolour[0].texname, 0, 0, 0, RT_IMAGEFLAGS);
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
		BE_RenderToTextureUpdate2d(true);
	}

	r_refdef.warndraw = oldwarndraw;

	if (!buf || width != fbwidth || height != fbheight)
	{
		*fmt = TF_INVALID;
		BZ_Free(buf);
		return NULL;
	}
	return buf;
}

static void SCR_ScreenShot_Mega_f(void)
{
	extern cvar_t r_projection;
	int stride[2];
	int width[2];
	int height[2];
	void *buffers[2];
	enum uploadfmt fmt[2];
	int numbuffers = 0;
	int buf;
	char filename[MAX_QPATH];
	stereomethod_t osm = r_refdef.stereomethod;
	int projection = r_projection.ival;

	//massage the rendering code to redraw the screen with an fbo forced.
	//this allows us to generate screenshots which are not otherwise possible to actually draw.
	//this includes larger resolutions (although the lack of stiching leaves us subject to gpu limits of about 16k)

	char *screenyname = Cmd_Argv(1);
	unsigned int fbwidth = strtoul(Cmd_Argv(2), NULL, 0);
	unsigned int fbheight = strtoul(Cmd_Argv(3), NULL, 0);
	char ext[8];

	if (Cmd_IsInsecure())
		return;

	if (qrenderer <= QR_HEADLESS)
	{
		Con_Printf("No renderer active\n");
		return;
	}

	if (strcmp(Cmd_Argv(0), "screenshot_mega"))
	{	//screenshot_360, screenshot_stereo etc probably don't want to capture mega screenshots
		//so default to something more realistic instead.
		if (!fbwidth)
			fbwidth = vid.pixelwidth;
		if (!fbheight)
			fbheight = vid.pixelheight;
	}

	if (!fbwidth)
		fbwidth = sh_config.texture2d_maxsize;
	fbwidth = bound(1, fbwidth, sh_config.texture2d_maxsize);
	if (!fbheight)
		fbheight = (fbwidth * 3)/4;
	fbheight = bound(1, fbheight, sh_config.texture2d_maxsize);

	if (strstr (screenyname, "..") || strchr(screenyname, ':') || *screenyname == '.' || *screenyname == '/')
		screenyname = "";
	if (!*screenyname)
	{
		screenyname = "megascreeny";
		Q_snprintfz(filename, sizeof(filename), "%s%s", scr_sshot_prefix.string, screenyname);
	}
	else
	{
		char *mangle;
		Q_snprintfz(filename, sizeof(filename), "%s", scr_sshot_prefix.string);
		mangle = COM_SkipPath(filename);
		Q_snprintfz(mangle, sizeof(filename) - (mangle-filename), "%s", screenyname);
	}

	if (!strcmp(Cmd_Argv(0), "screenshot_360"))
		r_projection.ival = PROJ_EQUIRECTANGULAR;

	if (!strcmp(Cmd_Argv(0), "screenshot_stereo"))
		COM_DefaultExtension (filename, "png", sizeof(filename));	//png/pns is the only format that can really cope with this right now.
	else
		COM_DefaultExtension (filename, scr_sshot_type.string, sizeof(filename));

	COM_FileExtension(filename, ext, sizeof(ext));
	if (!strcmp(Cmd_Argv(0), "screenshot_stereo") || !strcmp(ext, "pns") || osm == STEREO_QUAD)
		numbuffers = 2;	//stereo png
	else
		numbuffers = 1;

	if (numbuffers == 2 && Q_strcasecmp(ext, "png") && Q_strcasecmp(ext, "pns"))
	{
		Con_Printf("Only png format is supported for stereo screenshots\n");
		return;
	}

	for(buf = 0; buf < numbuffers; buf++)
	{
		if (numbuffers == 2)
		{
			if (buf)
				r_refdef.stereomethod = STEREO_RIGHTONLY;
			else
				r_refdef.stereomethod = STEREO_LEFTONLY;
		}

		buffers[buf] = SCR_ScreenShot_Capture(fbwidth, fbheight, &stride[buf], &fmt[buf], false, false);
		width[buf] = fbwidth;
		height[buf] = fbheight;

		if (width[buf] != width[0] || height[buf] != height[0] || fmt[buf] != fmt[0])
		{	//invalid is better than unmatched.
			BZ_Free(buffers[buf]);
			buffers[buf] = NULL;
		}
	}

	if (numbuffers == 2 && !buffers[1])
		numbuffers = 1;

	//okay, we drew something, we're good to save a screeny.
	if (buffers[0])
	{
		if (SCR_ScreenShot(filename, FS_GAMEONLY, buffers, numbuffers, stride[0], width[0], height[0], fmt[0], true))
		{
			char			displayname[1024];
			FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
			Con_Printf ("Wrote %s\n", displayname);
		}
	}
	else
		Con_Printf("Unable to capture screenshot\n");

	for(buf = 0; buf < numbuffers; buf++)
		BZ_Free(buffers[buf]);

	r_refdef.stereomethod = osm;
	r_projection.ival = projection;
}

static void SCR_ScreenShot_VR_f(void)
{
	char *screenyname = Cmd_Argv(1);
	const char *ext;
	int width = atoi(Cmd_Argv(2));
	int stride=0;
	//we spin the camera around, taking slices from equirectangular screenshots
	char filename[MAX_QPATH];
	int height;	//equirectangular 360 * 180 gives a nice clean ratio
	int px = 4;
	int step = atof(Cmd_Argv(3));
	void *buffer[2], *buf;
	enum uploadfmt fmt;
	int lx, rx, x, y;
	vec3_t baseang;
	float ang;
	qboolean fail = false;
	extern cvar_t r_projection, r_stereo_separation, r_stereo_convergence;
	qboolean stereo;
	if (Cmd_IsInsecure())
		return;	//as the other screenshot commands
	VectorCopy(r_refdef.viewangles, baseang);

	if (width <= 2)
		width = 2048;
	if (width > sh_config.texture2d_maxsize)
		width = sh_config.texture2d_maxsize;
	height = width/2;
	if (step <= 0)
		step = 5;

	buffer[0] = BZF_Malloc ((size_t)width*height*2*px);
	buffer[1] = (qbyte*)buffer[0] + (size_t)width*height*px;

	if (strstr (screenyname, "..") || strchr(screenyname, ':') || *screenyname == '.' || *screenyname == '/')
		screenyname = "";
	if (!*screenyname)
	{
		screenyname = "vr";
		Q_snprintfz(filename, sizeof(filename), "%s%s", scr_sshot_prefix.string, screenyname);
	}
	else
	{
		char *mangle;
		Q_snprintfz(filename, sizeof(filename), "%s", scr_sshot_prefix.string);
		mangle = COM_SkipPath(filename);
		Q_snprintfz(mangle, sizeof(filename) - (mangle-filename), "%s", screenyname);
	}
	COM_DefaultExtension (filename, scr_sshot_type.string, sizeof(filename));

	ext = COM_GetFileExtension(filename, NULL);
	stereo = !Q_strcasecmp(ext, ".pns") || !Q_strcasecmp(ext, ".jns");



	if (!buffer[0])
	{
		Con_Printf("out of memory\n");
		return;
	}

	r_projection.ival = PROJ_EQUIRECTANGULAR;
	for (lx = 0; lx < width; lx = rx)
	{
		rx = lx + step;
		if (rx > width)
			rx = width;

		r_refdef.stereomethod = STEREO_OFF;

		cl.playerview->simangles[0] = 0;	//pitch is BAD
		cl.playerview->simangles[1] = baseang[1] + r_stereo_convergence.value*0.5;
		cl.playerview->simangles[2] = 0; //roll is BAD
		VectorCopy(cl.playerview->simangles, cl.playerview->viewangles);

		//FIXME: it should be possible to do this more inteligently, and get both strips with a single render.
		//FIXME: we should render to a PBO instead, so that the gpu+cpu don't need to sync until the very end.
		//FIXME: we should be using scissoring to avoid redrawing the entire screen (also tweak cull planes)

		ang = M_PI*2*(baseang[1]/360.0 + (lx+0.5*(rx-lx))/width);
		r_refdef.eyeoffset[0] = sin(ang) * r_stereo_separation.value * 0.5;
		r_refdef.eyeoffset[1] = cos(ang) * r_stereo_separation.value * 0.5;
		r_refdef.eyeoffset[2] = 0;
		buf = SCR_ScreenShot_Capture(width, height, &stride, &fmt, true, false);
		switch(fmt)
		{
		case TF_BGRA32:
			for (y = 0; y < height; y++)
			for (x = lx; x < rx; x++)
				((unsigned int*)buffer[0])[y*width + x] = ((unsigned int*)buf)[y*width + x];
			break;
		case TF_RGB24:
			for (y = 0; y < height; y++)
			for (x = lx; x < rx; x++)
			{
				((qbyte*)buffer[0])[(y*width + x)*4+0] = ((qbyte*)buf)[(y*width + x)*3+2];
				((qbyte*)buffer[0])[(y*width + x)*4+1] = ((qbyte*)buf)[(y*width + x)*3+1];
				((qbyte*)buffer[0])[(y*width + x)*4+2] = ((qbyte*)buf)[(y*width + x)*3+0];
				((qbyte*)buffer[0])[(y*width + x)*4+3] = 255;
			}
			break;
		default:
			fail = true;
			break;
		}
		BZ_Free(buf);


		cl.playerview->simangles[0] = 0;	//pitch is BAD
		cl.playerview->simangles[1] = baseang[1] - r_stereo_convergence.value*0.5;
		cl.playerview->simangles[2] = 0; //roll is BAD
		VectorCopy(cl.playerview->simangles, cl.playerview->viewangles);


		r_refdef.eyeoffset[0] *= -1;
		r_refdef.eyeoffset[1] *= -1;
		r_refdef.eyeoffset[2] = 0;
		buf = SCR_ScreenShot_Capture(width, height, &stride, &fmt, true, false);
		switch(fmt)
		{
		case TF_BGRA32:
			for (y = 0; y < height; y++)
			for (x = lx; x < rx; x++)
				((unsigned int*)buffer[1])[y*width + x] = ((unsigned int*)buf)[y*width + x];
			break;
		case TF_RGB24:
			for (y = 0; y < height; y++)
			for (x = lx; x < rx; x++)
			{
				((qbyte*)buffer[1])[(y*width + x)*4+0] = ((qbyte*)buf)[(y*width + x)*3+2];
				((qbyte*)buffer[1])[(y*width + x)*4+1] = ((qbyte*)buf)[(y*width + x)*3+1];
				((qbyte*)buffer[1])[(y*width + x)*4+2] = ((qbyte*)buf)[(y*width + x)*3+0];
				((qbyte*)buffer[1])[(y*width + x)*4+3] = 255;
			}
			break;
		default:
			fail = true;
			break;
		}
		BZ_Free(buf);
	}

	if (fail)
		Con_Printf ("Unable to capture suitable screen image\n");
	else if (SCR_ScreenShot(filename, FS_GAMEONLY, buffer, (stereo?2:1), stride, width, height*(stereo?1:2), TF_BGRX32, true))
	{
		char			displayname[1024];
		FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
		Con_Printf ("Wrote %s\n", displayname);
	}

	BZ_Free(buffer[0]);

	r_projection.ival = r_projection.value;
	VectorCopy(baseang, r_refdef.viewangles);
	VectorClear(r_refdef.eyeoffset);
}

static void SCR_ScreenShot_Cubemap_Internal(vec3_t origin, int size, const char *fname, const char *fnamefmt, qboolean envmap)
{
	void *buffer;
	int stride, fbwidth, fbheight;
	uploadfmt_t fmt;
	char filename[MAX_QPATH];
	char displayname[1024];
	int i, firstside;
	char olddrawviewmodel[64];	//hack, so we can set r_drawviewmodel to 0 so that it doesn't appear in screenshots even if the csqc is generating new data.
	vec3_t oldangles;
	void *facedata;
	struct pendingtextureinfo mips;
	static const struct
	{
		vec3_t angle;
		const char *postfix;
		qboolean verticalflip;
		qboolean horizontalflip;
	} sides[] =
	{
		//standard cubemap (flipping is done on save)
		{{0, 0, 90}, "_px", true},
		{{0, 180, -90}, "_nx", true},
		{{0, 90, 0}, "_py", true},	//upside down
		{{0, 270, 0}, "_ny", false, true},
		{{-90, 0, 90}, "_pz", true},
		{{90, 0, 90}, "_nz", true},

		//annoying envmap (requires processing to flip/etc the images before they can be loaded into a texture)
		{{0, 270, 0}, "_ft"},
		{{0, 90, 0}, "_bk"},
		{{0, 0, 0}, "_rt"},
		{{0, 180, 0}, "_lf"},
		{{90, 0, 0}, "_dn"},
		{{-90, 0, 0}, "_up"}
	};
	const char *ext;
	unsigned int bb, bw, bh, bd;
	refdef_t oldrefdef;

	memset(&mips, 0, sizeof(mips));	//no first picture (Vulkan): needfree is read below
	if (!cls.state || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
	{
		Con_Printf("Please start a map first\n");
		return;
	}

	firstside = envmap?6:0;

	oldrefdef = r_refdef;

	r_refdef.stereomethod = STEREO_OFF;
	Q_strncpyz(olddrawviewmodel, r_drawviewmodel.string, sizeof(olddrawviewmodel));
	Cvar_Set(&r_drawviewmodel, "0");

	if (origin)
	{
		r_refdef.externalview = true;
		r_refdef.forcevis = false;
		r_refdef.flags |= RDF_DISABLEPARTICLES;
		r_refdef.forcedvis = NULL;
		r_refdef.areabitsknown = false;
		r_refdef.sceneareas = NULL;
		r_refdef.fixedview = true;
		VectorCopy(origin, r_refdef.fixedvieworg);
		// r_refdef.fixedviewangles is set below for each screenshot
	}
	else
		origin = r_refdef.vieworg;

	VectorCopy(cl.playerview->viewangles, oldangles);

	fbheight = size&~1;
	if (fbheight < 1)
		fbheight = 512;
	fbwidth = fbheight;

	ext = COM_GetFileExtension(fname, NULL);
	if (!*fname || ext == fname)
	{	//generate a default filename if none exists yet.
		char base[MAX_QPATH];
		COM_FileBase(cl.worldmodel->name, base, sizeof(base));
		fname = va(fnamefmt, base, (int)origin[0], (int)origin[1], (int)origin[2]);
	}
	if (!strcmp(ext, ".ktx") || !strcmp(ext, ".dds"))
	{
		qboolean fail = false;
		mips.type = PTI_CUBE;
		mips.encoding = PTI_INVALID;
		mips.extrafree = NULL;
		mips.mipcount = 1;

		bb=0;
		for (i = 0; i < 6; i++)
		{
			if (r_refdef.fixedview)
				VectorCopy(sides[i].angle, r_refdef.fixedviewangles);
			else
			{
				VectorCopy(sides[i].angle, cl.playerview->aimangles);
				VectorCopy(cl.playerview->aimangles, cl.playerview->viewangles);
			}

			//don't use hdr when saving dds files. it generally means dx10 dds files and most tools suck too much and then I get blamed for writing 'corrupt' dds files.
			facedata = SCR_ScreenShot_Capture(fbwidth, fbheight, &stride, &fmt, true, !!strcmp(ext, ".dds"));
			if (!facedata)
				break;
			if (!bb)
			{
				Image_BlockSizeForEncoding(fmt, &bb, &bw, &bh, &bd);
				if (!bb || bw != 1 || bh != 1 || bd != 1 || fbwidth != fbheight)
				{	//erk, no block compression here...
					BZ_Free(facedata);
					break;	//zomgwtfbbq
				}
				mips.mip[0].datasize = bb*((fbwidth+bw-1)/bw)*((fbheight+bh-1)/bh);
				mips.mip[0].width = fbwidth;
				mips.mip[0].height = fbheight;
				mips.mip[0].depth = 6;
				mips.mip[0].datasize *= mips.mip[0].depth;
				mips.mip[0].data = BZ_Malloc(mips.mip[0].datasize);
				mips.mip[0].needfree = true;

				mips.encoding = fmt;
			}
			else if (fmt != mips.encoding || fbwidth != mips.mip[0].width || fbheight != mips.mip[0].height)
			{
				BZ_Free(facedata);
				break;	//zomgwtfbbq
			}

			Image_FlipImage(facedata, (qbyte*)mips.mip[0].data + i*(mips.mip[0].datasize/6), &fbwidth, &fbheight, bb, sides[i].horizontalflip, sides[i].verticalflip^(stride<0), false);
			BZ_Free(facedata);
		}
		if (i == 6)
		{
			if (mips.encoding == PTI_RGB32F || mips.encoding == PTI_RGBA16F || mips.encoding == PTI_RGBA32F)
			{	//convert to a more memory-efficient hdr format.
				qboolean pixelformats[PTI_MAX] = {0};
				pixelformats[PTI_E5BGR9] = true;
				Image_ChangeFormat(&mips, pixelformats, mips.encoding, fname);
			}
			else if ((mips.encoding == PTI_RGBX8 || mips.encoding == PTI_BGRX8) && !strcmp(ext, ".dds"))
			{	//gimp-dds plugin is buggy. convert to a less problematic format, so that I don't get invalid complaints.
				qboolean pixelformats[PTI_MAX] = {0};
				pixelformats[PTI_BGR8] = true;
				Image_ChangeFormat(&mips, pixelformats, mips.encoding, fname);
			}

			Q_snprintfz(filename, sizeof(filename), "textures/%s", fname);
			COM_DefaultExtension (filename, ext, sizeof(filename));

			ext = COM_GetFileExtension(filename, NULL);
			if (fail)
				Con_Printf("Unable to generate cubemap data\n");
#ifdef IMAGEFMT_DDS
			else if (!strcmp(ext, ".dds"))
			{
				if (Image_WriteDDSFile(filename, FS_GAMEONLY, &mips))
				{
					FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
					Con_Printf ("Wrote %s\n", displayname);
				}
			}
#endif
#ifdef IMAGEFMT_KTX
			else if (!strcmp(ext, ".ktx"))
			{
				if (Image_WriteKTXFile(filename, FS_GAMEONLY, &mips))
				{
					FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
					Con_Printf ("Wrote %s\n", displayname);
				}
			}
#endif
			else
				Con_Printf ("Unknown format %s\n", filename);
		}
		if (mips.mip[0].needfree)
			BZ_Free(mips.mip[0].data);
	}
	else
	{
		for (i = firstside; i < firstside+6; i++)
		{
			if (r_refdef.fixedview)
				VectorCopy(sides[i].angle, r_refdef.fixedviewangles);
			else
			{
				VectorCopy(sides[i].angle, cl.playerview->aimangles);
				VectorCopy(cl.playerview->aimangles, cl.playerview->viewangles);
			}

			buffer = SCR_ScreenShot_Capture(fbwidth, fbheight, &stride, &fmt, true, false);
			if (buffer)
			{
				Image_BlockSizeForEncoding(fmt, &bb, &bw, &bh, &bd);
				if (sides[i].horizontalflip)
				{
					int y, x, p;
					char *bad = buffer;
					char *in = buffer, *out;
					buffer = out = BZ_Malloc(fbwidth*fbheight*bb);
					for (y = 0; y < fbheight; y++, in += abs(stride), out += fbwidth*bb)
					{
						for (x = 0; x < fbwidth*bb; x+=bb)
						{
							for (p = 0; p < bb; p++)
								out[x+p] = in[(fbwidth-1)*bb-x+p];
						}
					}
					BZ_Free(bad);
					if (stride < 0)
						stride = -fbwidth*bb;
					else
						stride = fbwidth*bb;
				}
				if (sides[i].verticalflip)
					stride = -stride;

				Q_snprintfz(filename, sizeof(filename), "textures/%s%s", fname, sides[i].postfix);
				COM_DefaultExtension (filename, scr_sshot_type.string, sizeof(filename));

				if (SCR_ScreenShot(filename, FS_GAMEONLY, &buffer, 1, stride, fbwidth, fbheight, fmt, false))
				{
					FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
					Con_Printf ("Wrote %s\n", displayname);
				}
				else
				{
					FS_DisplayPath(filename, FS_GAMEONLY, displayname, sizeof(displayname));
					Con_Printf ("Failed to write %s\n", displayname);
				}
				BZ_Free(buffer);
			}
		}
	}

	r_refdef = oldrefdef;

	Cvar_Set(&r_drawviewmodel, olddrawviewmodel);

	VectorCopy(oldangles, cl.playerview->viewangles);
}

void SCR_ScreenShot_Cubemap(vec3_t origin, int size)
{
	SCR_ScreenShot_Cubemap_Internal(origin, size, "", "env/%s_%i_%i_%i", false);
}

static void SCR_ScreenShot_Cubemap_f(void)
{
	if (Cmd_IsInsecure())
		return;
	SCR_ScreenShot_Cubemap_Internal(NULL, atoi(Cmd_Argv(2)), Cmd_Argv(1), "%s/%i_%i_%i", false);
}

static void SCR_ScreenShot_Envmap_f(void)
{
	if (Cmd_IsInsecure())
		return;
	SCR_ScreenShot_Cubemap_Internal(NULL, atoi(Cmd_Argv(2)), Cmd_Argv(1), "%s/%i_%i_%i", true);
}

#ifdef IMAGEFMT_PCX
// from gl_draw.c
qbyte		*draw_chars;				// 8*8 graphic characters

static void SCR_DrawCharToSnap (int num, qbyte *dest, int width)
{
	int		row, col;
	qbyte	*source;
	int		drawline;
	int		x;

	if (!draw_chars)
	{
		size_t lumpsize;
		qbyte lumptype;
		draw_chars = W_GetLumpName("conchars", &lumpsize, &lumptype);
//		if (lumptype != )
//			draw_chars = NULL;
		if (!draw_chars || lumpsize != 128*128)
			return;
	}

	row = num>>4;
	col = num&15;
	source = draw_chars + (row<<10) + (col<<3);

	drawline = 8;

	while (drawline--)
	{
		for (x=0 ; x<8 ; x++)
			if (source[x] && source[x]!=255)
				dest[x] = source[x];
		source += 128;
		dest -= width;
	}

}

static void SCR_DrawStringToSnap (const char *s, qbyte *buf, int x, int y, int width)
{
	qbyte *dest;
	const unsigned char *p;

	dest = buf + ((y * width) + x);

	p = (const unsigned char *)s;
	while (*p) {
		SCR_DrawCharToSnap(*p++, dest, width);
		dest += 8;
	}
}


/*
==================
SCR_RSShot
==================
*/
int MipColor(int r, int g, int b);
qboolean SCR_RSShot (void)
{
	int stride;
	int truewidth;
	int trueheight;

	int     x, y;
	unsigned char		*src, *dest;
	unsigned char		*newbuf;
	int w, h;
	int dx, dy, dex, dey, nx;
	int r, b, g;
	int count;
	float fracw, frach;
	char st[80];
	time_t now;
	enum uploadfmt fmt;
	int src_size;
	int src_red;
	int src_green;
	int src_blue;

	if (!scr_allowsnap.ival)
		return false;

	if (CL_IsUploading())
		return false; // already one pending

	if (cls.state < ca_onserver)
		return false; // gotta be connected

	if (!VID_GetRGBInfo || !scr_initialized)
	{
		return false;
	}

	Con_Printf("Remote screen shot requested.\n");

//
// save the pcx file
//
	newbuf = VID_GetRGBInfo(&truewidth, &trueheight, &stride, &fmt);

	if (fmt == TF_INVALID)
		return false;
	switch(fmt)
	{
	case TF_RGB24:
	case TF_RGBA32:
		src_size = (fmt==TF_RGB24)?3:4;
		src_red = 0;
		src_green = 1;
		src_blue = 2;
		break;
	case TF_BGR24:
	case TF_BGRA32:
		src_size =  (fmt==TF_BGR24)?3:4;
		src_red = 2;
		src_green = 1;
		src_blue = 0;
		break;
	default:
		BZ_Free(newbuf);
		return false;
	}
	//FIXME: bgra

	w = RSSHOT_WIDTH;
	h = RSSHOT_HEIGHT;

	fracw = (float)truewidth / (float)w;
	frach = (float)trueheight / (float)h;

	//scale down first.
	for (y = 0; y < h; y++) {
		dest = newbuf + (w*src_size * y);

		for (x = 0; x < w; x++) {
			r = g = b = 0;

			dx = x * fracw;
			dex = (x + 1) * fracw;
			if (dex == dx) dex++; // at least one
			dy = y * frach;
			dey = (y + 1) * frach;
			if (dey == dy) dey++; // at least one

			count = 0;
			for (/* */; dy < dey; dy++) {
				src = newbuf + (truewidth * src_size * dy) + dx * src_size;
				for (nx = dx; nx < dex; nx++) {
					r += src[src_red];
					g += src[src_green];
					b += src[src_blue];
					src += src_size;
					count++;
				}
			}
			r /= count;
			g /= count;
			b /= count;
			*dest++ = r;
			*dest++ = g;
			*dest++ = b;
		}
	}

	// convert to eight bit
	for (y = 0; y < h; y++) {
		src = newbuf + (w * src_size * y);
		dest = newbuf + (w * y);

		for (x = 0; x < w; x++) {
			*dest++ = MipColor(src[0], src[1], src[2]);
			src += src_size;
		}
	}

	time(&now);
	strcpy(st, ctime(&now));
	st[strlen(st) - 1] = 0;
	SCR_DrawStringToSnap (st, newbuf, w - strlen(st)*8, h - 1, w);

	Q_strncpyz(st, cls.servername, sizeof(st));
	SCR_DrawStringToSnap (st, newbuf, w - strlen(st)*8, h - 11, w);

	Q_strncpyz(st, name.string, sizeof(st));
	SCR_DrawStringToSnap (st, newbuf, w - strlen(st)*8, h - 21, w);

	WritePCXfile ("snap.pcx", FS_GAMEONLY, newbuf, w, h, w, host_basepal, true);

	BZ_Free(newbuf);

	return true;
}
#endif

//=============================================================================


//=============================================================================

/*
===============
SCR_BringDownConsole

Brings the console down and fades the palettes back to normal
================
*/
void SCR_BringDownConsole (void)
{
	int pnum;

	for (pnum = 0; pnum < cl.splitclients; pnum++)
	{
		while (SCR_CenterPrintPop(pnum))
			;
		cl.playerview[pnum].cshifts[CSHIFT_CONTENTS].percent = 0;              // no area contents palette on next frame
	}
}

void SCR_TileClear (int skipbottom)
{
	if (r_refdef.vrect.width < r_refdef.grect.width)
	{
		float w;
		// left
		R2D_TileClear (r_refdef.grect.x, r_refdef.grect.y, r_refdef.vrect.x-r_refdef.grect.x, r_refdef.grect.height - skipbottom);
		// right
		w = (r_refdef.grect.x+r_refdef.grect.width) - (r_refdef.vrect.x+r_refdef.vrect.width);
		R2D_TileClear ((r_refdef.grect.x+r_refdef.grect.width) - (w), r_refdef.grect.y, w, r_refdef.grect.height - skipbottom);
	}
	if (r_refdef.vrect.height < r_refdef.grect.height)
	{
		// top
		R2D_TileClear (r_refdef.vrect.x, r_refdef.grect.y,
			r_refdef.vrect.width,
			r_refdef.vrect.y - r_refdef.grect.y);
		// bottom
		R2D_TileClear (r_refdef.vrect.x,
			r_refdef.vrect.y + r_refdef.vrect.height,
			r_refdef.vrect.width,
			(r_refdef.grect.y+r_refdef.grect.height) - skipbottom - (r_refdef.vrect.y + r_refdef.vrect.height));
	}
}



// The 2d refresh stuff.
void SCR_DrawTwoDimensional(qboolean nohud)
{
	qboolean consolefocused = !!Key_Dest_Has(kdm_console|kdm_cwindows);
	RSpeedMark();

	R2D_ImageColours(1, 1, 1, 1);

	if (Media_CaptureHideHud())
	{
		// The closed menu still drives the recording. The game-code HUD has already drawn.
		Menu_Draw();
		if (R2D_Flush)
			R2D_Flush();
		RSpeedEnd(RSPEED_2D);
		return;
	}

	//
	// draw any areas not covered by the refresh
	//
	if (r_netgraph.value)
		R_NetGraph ();

	if (scr_drawloading || loading_stage)
	{
		SCR_DrawLoading(false);

		SCR_ShowPics_Draw();

		if (!scr_disabled_for_loading)
#ifdef MENU_DAT
		if (!MP_UsingGamecodeLoadingScreen())	//FTESurf Patch 1244: that screen is opaque; an open console stays in front
#endif
			consolefocused = false;
	}
	else if (nohud)
	{
		SCR_DrawDisk();
		SCR_DrawFPS ();
		R_NetGraphOverlay ();	//FTESurf Patch 1901
		SCR_CheckDrawCenterString ();
	}
	else if (cl.intermissionmode == IM_NQFINALE || cl.intermissionmode == IM_NQCUTSCENE || cl.intermissionmode == IM_H2FINALE)
	{
		SCR_CheckDrawCenterString ();
	}
	else if (cl.intermissionmode != IM_NONE)
	{
		Sbar_IntermissionOverlay (r_refdef.playerview);
	}
	else
	{
		SCR_DrawNet ();
		SCR_DrawDisk();
		SCR_DrawFPS ();
		R_NetGraphOverlay ();	//FTESurf Patch 1901
		SCR_DrawClock();
		SCR_DrawGameClock();
		SCR_DrawTurtle ();
		SCR_DrawPause ();
		SCR_ShowPics_Draw();
		SCR_CheckDrawCenterString ();
	}

//#ifdef TEXTEDITOR
//	if (editoractive)
//		Editor_Draw();
//#endif

	//if the console is not focused, show it scrolling back up behind the menu
	if (!consolefocused)
		SCR_DrawConsole (false);

	Menu_Draw();

	//but if the console IS focused, then always show it infront.
	if (consolefocused)
		SCR_DrawConsole (false);

	Prompts_Draw();

#ifdef RTLIGHTS
	//nettest: r_shadows_propshadows_showatlas debug view (no-op unless set).  Drawn LAST so it stays on
	//top of menus/console -- it's a debug instrument, occluding it defeats the point.
	Sh_DrawFakeShadowAtlasOverlay();
#endif

	SCR_DrawCursor();
	SCR_DrawSimMTouchCursor();
	{	/*FTESurf Patch 667: over the cursor and the overlay above, which draw over prompts (pr_clcmd.c)*/
		void CL_Paste_DrawLast(void);
		CL_Paste_DrawLast();
	}

	if (R2D_Flush)
		R2D_Flush();

	RSpeedEnd(RSPEED_2D);
}






/*
==================
SCR_Init
==================
*/
void SCR_Init (void)
{
//
// register our commands
//
	Cmd_AddCommandD ("screenshot_mega",SCR_ScreenShot_Mega_f, "screenshot_mega <name> [width] [height]\nTakes a screenshot with explicit sizes that are not tied to the size of your monitor, allowing for true monstrosities.");
	Cmd_AddCommandD ("screenshot_stereo",SCR_ScreenShot_Mega_f, "screenshot_stereo <name> [width] [height]\nTakes a simple stereo screenshot.");
	Cmd_AddCommandD ("screenshot_360",SCR_ScreenShot_Mega_f, "screenshot_360 <name> [width] [height]\nTakes an equirectangular screenshot.");
	Cmd_AddCommandD ("screenshot_vr",SCR_ScreenShot_VR_f, "screenshot_vr <name> [width]\nTakes a spherical stereoscopic panorama image, for viewing with VR displays.");
	Cmd_AddCommandD ("screenshot_cubemap",SCR_ScreenShot_Cubemap_f, "screenshot_cubemap <name> [size]\nTakes 6 screenshots forming a single cubemap.");
	Cmd_AddCommandD ("envmap",SCR_ScreenShot_Envmap_f, "Legacy name for the screenshot_cubemap command.");	//legacy 
	Cmd_AddCommand ("screenshot",SCR_ScreenShot_f);
	Cmd_AddCommandD ("r_frametime_dump", R_FrameTime_Dump_f, "Print a detailed frame time report with the slowest frames, and copy it to the clipboard.");
	Cmd_AddCommandD ("r_frametime_reset", R_FrameTime_Reset_f, "Restart the r_frametime measuring window.");
	Cmd_AddCommandD ("r_pipelinehud_dump", R_PipelineHud_Dump_f, "Print the r_pipelinehud text to the console, useful for bug reports.");
	Cmd_AddCommandD ("r_budget_dump", R_Budget_Dump_f, "Print the r_budget breakdown as text and copy it to the clipboard.");
	Cmd_AddCommandD ("r_speeds_dump", RSpeed_Dump_f, "Prints the current r_speeds 2 sample table to the console as text, so it can be logged with -condebug and reconciled arithmetically instead of read off a screenshot.");

	scr_net = R2D_SafePicFromWad ("net");
	scr_turtle = R2D_SafePicFromWad ("turtle");

	scr_initialized = true;
}

void SCR_DeInit (void)
{
	int i;
	if (scr_curcursor)
	{
		rf->VID_SetCursor(scr_curcursor);
		scr_curcursor = NULL;
	}
	for (i = 0; i < countof(key_customcursor); i++)
	{
		if (key_customcursor[i].handle)
		{
			rf->VID_DestroyCursor(key_customcursor[i].handle);
			key_customcursor[i].handle = NULL;
		}
		key_customcursor[i].dirty = true;
	}
	for (i = 0; i < countof(scr_centerprint); i++)
	{
		while (SCR_CenterPrintPop(i))
			;
	}
	if (scr_initialized)
	{
		scr_initialized = false;

		Cmd_RemoveCommand ("screenshot");
		Cmd_RemoveCommand ("screenshot_mega");
		Cmd_RemoveCommand ("screenshot_stereo");
		Cmd_RemoveCommand ("screenshot_vr");
		Cmd_RemoveCommand ("screenshot_360");
		Cmd_RemoveCommand ("screenshot_cubemap");
		Cmd_RemoveCommand ("envmap");
	}
}
