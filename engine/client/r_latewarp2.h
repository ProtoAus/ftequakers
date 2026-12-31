/*FTESurf Patch 2700: what the two presenters of r_latewarp 2 share. gl/gl_latewarp2.c (OpenGL) defines it, vk/vk_latewarp2.inc
  (Vulkan) uses it too; only the renderer that runs has a presenter. Here is all that does not touch a graphics card: the
  mouse reports the presenter reads and hands to the game, how far they turn the picture, its pace, and its figures.*/
#ifndef R_LATEWARP2_H
#define R_LATEWARP2_H
#include "r_latewarp.h"
#if defined(GLQUAKE) && defined(USE_EGL) && defined(WAYLANDQUAKE)
#define LATEWARP2_PRESENTER

qboolean WL_PresenterWindow(void);		//gl_vidwayland.c: the window is a Wayland one
qboolean WL_PresenterUsable(void);
qboolean WL_PresenterInputBegin(void);
void WL_PresenterInputEnd(void);
void WL_PresenterPumpInput(void);
qboolean WL_PresenterWaitInput(double seconds);
void WL_PresenterFrameRequest(void);
void WL_PresenterFrameWait(double timeoutsecs, volatile int *quit);

#define LW2_OPENGL	1
#define LW2_VULKAN	2
#define LW2_FQ		4096	//forward queue reports; ample for an 8 kHz mouse at 2 refreshes a second

typedef struct
{
	unsigned int presents, taken, late, turned, moved;
	unsigned int edgeclamped;
	double sumint, maxint, minint, sumdeg, maxdeg, summove, maxmove;
	unsigned int drawn, gpus;	//Vulkan: presents followed until the card was done, and timed on it
	double sumdrawn, maxdrawn, sumgpu;
	unsigned int views, pieces;	//Vulkan: the main views timed, and the jobs they were drawn in
	double sumview, maxpiece;
} lw2stats_t;

typedef struct
{
	//main thread
	qboolean engaged;
	int backend;			//whose presenter that is: LW2_OPENGL, LW2_VULKAN
	double retryat;			//a failed engage waits before trying again
	double switched, switchtook;	//Vulkan: when the last one was asked for, and how long until it had a frame
	double drained[2];		//forwarded counts moved into the input ring
	double framestart[2];	//drained, as of this frame's input read
	double framestartwall;	//Patch 1937: and when
	unsigned int engages, failures, published;
	latewarp_why_t lastwhy;
	int vsync;				//live callback preference (atomic)

	//shared
	void *lock;				//the sets: each one's ownership changes with it
	void *inlock;			//Patch 1938: a forwarded report's stamp and push, vs the main pump's drain-then-dispatch
	int caphz;				//negative = VRR pacing, magnitude = effective presenter rate (atomic)
	volatile int quit, state;	//presenter: 0 starting, 1 running, -1 failed, 2 stopped
	void *thread;
	float fq[LW2_FQ][2];
	double fqt[LW2_FQ];		//Patch 1938: each report's arrival (Sys_DoubleTime), the journal's stamp for it
	qboolean fqs[LW2_FQ];	//Patch 1938: r_latewarp_debugspin's counts (dropped, never journalled, once the journal is open)
	unsigned int fqhead, fqtail;	//atomics
	volatile int shotreq;	//main asks; the presenter reads its next picture back
	unsigned char *shotbuf;	//atomic; RGBA
	int shotw, shoth, shotstride;	//negative: rows bottom-up
	char shotname[MAX_QPATH];

	//presenter thread
	double total[2];		//every count received (and every debugspin count made)
	double carry[2];		//counts a full forward queue could not take yet

	// Stats is presenter-private. Publish a coherent snapshot under the existing handoff lock.
	lw2stats_t stats, snapshot;
	qboolean resetstats;
} lw2shared_t;
extern lw2shared_t lw2;

//main thread
void LW2_Reset(void);			//before a presenter starts: locks made, counters cleared
void LW2_LiveSettings(void);	//the pace, each refresh
void LW2_StopThread(void);
void LW2_WriteShot(void);		//a picture the presenter has read back
void LW2_Stats(qboolean reset);
void LW2_Shot(const char *name);
//presenter thread
void LW2_ThreadBegin(void);		//its mouse reports are forwarded from here on
void LW2_FlushCarry(void);
void LW2_ForwardSynth(float dx, float dy);
void LW2_TakeStats(void);		//under lw2.lock
void LW2_CountTurn(const float *H, const vec2_t crop, float degrees);
void LW2_CountPresent(double now, double *lastswap);
float LW2_Look(const latewarp_snap_t *sn, const double *total, const double *counts, float *dpitch, float *dyaw);
float LW2_Move(const latewarp_snap_t *sn, double age, vec3_t move);
qboolean LW2_Callback(void);
void LW2_WaitForCap(double since, double lead);
#endif
#endif
