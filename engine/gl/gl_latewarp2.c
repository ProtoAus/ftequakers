/*FTESurf Patch 1928: r_latewarp 2 on GL/EGL/Wayland -- display-rate reprojection. client/r_latewarp.h has the core;
  ENGINE_PATCHES.md the reasoning and measurements.

  While engaged a presenter thread owns the window through a second EGL context in the main
  context's share group, and swaps at the display rate. The main thread renders every refresh into FBOs only: P1914's HUD
  layer and scene target, one of three sets. At its swap (WL_SwapBuffers) it publishes the set instead of swapping. The
  presenter shows the newest published set, re-turned by the mouse counts that arrived after that frame's input was read.
  It reads them itself: the relative pointer is dispatched on its thread (gl_vidwayland.c) and each report is forwarded
  here, in order, to the main thread's IN_MouseMove, so the game consumes exactly the counts the presenter turned by.
  Nothing the presenter computes is written back: .view, usercmds, receipts and the journal keep the simulated angles.

  Sets: a triple buffer through one "middle" slot, swapped under lw2.lock, so each set belongs to one side at a time.
  framefence: the main thread's drawing into a set is done (made at publish; the presenter tests it before taking the
  set and deletes it after; the main thread deletes one whose set came back untaken). readfence: the presenter's last
  draw from a set is done (made as it hands the set back; the main thread waits and deletes it before drawing again).*/
#include "quakedef.h"
#if defined(GLQUAKE) && defined(USE_EGL) && defined(WAYLANDQUAKE)
#include "glquake.h"
#include "shader.h"
#include "gl_videgl.h"
#include "r_latewarp.h"

#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#define GL_CONDITION_SATISFIED 0x911C
#endif

qboolean WL_PresenterUsable(void);		//gl_vidwayland.c
qboolean WL_PresenterInputBegin(void);
void WL_PresenterInputEnd(void);
void WL_PresenterPumpInput(void);
qboolean WL_PresenterWaitInput(double seconds);
void WL_PresenterFrameRequest(void);
void WL_PresenterFrameWait(double timeoutsecs, volatile int *quit);

#define LW2_SETS	3
#define LW2_FRESH	4		//in lw2.middle: the set there was published and not yet taken
#define LW2_FQ		4096	//forward queue reports; ample for an 8 kHz mouse at 2 refreshes a second

typedef struct
{
	fbostate_t hudfbo, scenefbo, depthfbo;	//kept across engages; GL_LateWarp2_Shutdown destroys them
	char hudname[24], scenename[24], depthname[24];
	texid_t hud, scene, depth;
	qboolean hasdepth;
	vec2_t crop;		//visible fraction of the scene (both color and depth), centered
	latewarp_snap_t snap;
	double counts[2];		//forwarded mouse counts this frame's IN_Commands consumed (cumulative, LW2_MarkFrameStart)
	double framewall;		//Sys_DoubleTime when this frame read its input
	GLsync framefence;
	GLsync readfence;
} lw2set_t;

typedef struct
{
	unsigned int presents, taken, late, turned, moved;
	unsigned int capped, smoothed, edgeclamped;
	double sumint, maxint, minint, sumdeg, maxdeg, summove, maxmove;
} lw2stats_t;

static struct
{
	//main thread
	qboolean engaged;
	int back;				//the set the main thread draws into
	double retryat;			//a failed engage waits before trying again
	double drained[2];		//forwarded counts moved into the input ring
	double framestart[2];	//drained, as of this frame's input read
	double framestartwall;	//Patch 1937: and when
	unsigned int engages, failures, published;
	latewarp_why_t lastwhy;
	int vsync;				//live callback preference (atomic)
	qboolean srgb;
	fbostate_t srcdepthfbo, cropsrcfbo, cropdstfbo;
	unsigned int scenew, sceneh;	//set only while post-processing this set's scene target

	//shared
	void *lock;				//middle, and each set's ownership changes with it
	void *inlock;			//Patch 1938: a forwarded report's stamp and push, vs the main pump's drain-then-dispatch
	int middle;				//set index | LW2_FRESH
	int caphz;				//negative = VRR pacing, magnitude = effective presenter rate (atomic)
	volatile int quit, state;	//presenter: 0 starting, 1 running, -1 failed, 2 stopped
	void *thread;
	lw2set_t set[LW2_SETS];
	float fq[LW2_FQ][2];
	double fqt[LW2_FQ];		//Patch 1938: each report's arrival (Sys_DoubleTime), the journal's stamp for it
	qboolean fqs[LW2_FQ];	//Patch 1938: r_latewarp_debugspin's counts (dropped, never journalled, once the journal is open)
	unsigned int fqhead, fqtail;	//atomics
	volatile int shotreq;	//main asks; the presenter reads its next picture back
	unsigned char *shotbuf;	//atomic
	int shotw, shoth;
	char shotname[MAX_QPATH];

	//presenter thread
	int front;
	double total[2];		//every count received (and every debugspin count made)
	double carry[2];		//counts a full forward queue could not take yet
	vec2_t handoff, lookerror;	//display-only pitch/yaw correction and most recently unshown turn
	double lastlook;

	// Stats is presenter-private. Publish a coherent snapshot under the existing handoff lock.
	lw2stats_t stats, snapshot;
	qboolean resetstats;
} lw2;

/*---- forwarding: presenter thread -> main thread ----*/
static __thread qboolean lw2_onpresenter;	//one producer: reports the main thread dispatches (queued before the move) go straight in
static void LW2_Push(float dx, float dy, double when, qboolean synth)
{
	unsigned int head = __atomic_load_n(&lw2.fqhead, __ATOMIC_RELAXED);
	unsigned int tail = __atomic_load_n(&lw2.fqtail, __ATOMIC_ACQUIRE);
	if (!synth)
	{	//device counts the full queue held back go out with the next device report
		dx += lw2.carry[0];
		dy += lw2.carry[1];
	}
	if (head - tail >= LW2_FQ)
	{
		if (synth)
		{	//Patch 1938: a test's counts are never merged into a device report; these are simply not made
			lw2.total[0] -= dx;
			lw2.total[1] -= dy;
			return;
		}
		lw2.carry[0] = dx;	//full: held for the next report; nothing is lost, only merged
		lw2.carry[1] = dy;
		return;
	}
	if (!synth)
		lw2.carry[0] = lw2.carry[1] = 0;
	lw2.fq[head % LW2_FQ][0] = dx;
	lw2.fq[head % LW2_FQ][1] = dy;
	lw2.fqt[head % LW2_FQ] = when;
	lw2.fqs[head % LW2_FQ] = synth;
	__atomic_store_n(&lw2.fqhead, head + 1, __ATOMIC_RELEASE);
}
void LW2_ForwardMouse(float dx, float dy)	//presenter thread: gl_vidwayland.c's relative pointer handler
{
	if (!lw2_onpresenter)
	{
		IN_MouseMove(0, false, dx, dy, 0, 0);
		return;
	}
	/*Patch 1938: stamped and pushed under the input lock, which the main thread holds across draining this queue and then
	  dispatching its own events: a report stamped after those events comes after them in the ring, so the journal's
	  stamps never run backwards (hidcheck faults that).*/
	Sys_LockMutex(lw2.inlock);
	lw2.total[0] += dx;
	lw2.total[1] += dy;
	LW2_Push(dx, dy, Sys_DoubleTime(), false);
	Sys_UnlockMutex(lw2.inlock);
}
static void LW2_ForwardSynth(float dx, float dy)	//presenter thread: r_latewarp_debugspin
{
	Sys_LockMutex(lw2.inlock);
	lw2.total[0] += dx;
	lw2.total[1] += dy;
	LW2_Push(dx, dy, Sys_DoubleTime(), true);
	Sys_UnlockMutex(lw2.inlock);
}
void LW2_InputLock(void)	//main thread: WL_PumpEvents, around drain-then-dispatch
{
	if (lw2.inlock)
		Sys_LockMutex(lw2.inlock);
}
void LW2_InputUnlock(void)
{
	if (lw2.inlock)
		Sys_UnlockMutex(lw2.inlock);
}
void LW2_DrainForwarded(void)	//main thread: WL_PumpEvents, WL_PresenterInputEnd
{
	unsigned int tail = __atomic_load_n(&lw2.fqtail, __ATOMIC_RELAXED);
	unsigned int head = __atomic_load_n(&lw2.fqhead, __ATOMIC_ACQUIRE);
	for (; tail != head; tail++)
	{
		float dx = lw2.fq[tail % LW2_FQ][0], dy = lw2.fq[tail % LW2_FQ][1];
		if (!lw2.fqs[tail % LW2_FQ] || LateWarp_TestsAllowed())	//Patch 1938: a test's counts never reach a run or a journal
			IN_MouseMoveAt(lw2.fqt[tail % LW2_FQ], 0, dx, dy);	//Patch 1938: the time it arrived, not now
		//(dropped or not, counted as consumed: the presenter turns by what the game has not yet applied)
		lw2.drained[0] += dx;
		lw2.drained[1] += dy;
	}
	__atomic_store_n(&lw2.fqtail, tail, __ATOMIC_RELEASE);
}
void LW2_MarkFrameStart(void)	//main thread: WL_SendKeyEvents, just before IN_Commands drains the ring
{
	lw2.framestart[0] = lw2.drained[0];
	lw2.framestart[1] = lw2.drained[1];
	lw2.framestartwall = Sys_DoubleTime();
}

/*---- the presenter thread ----*/
static const char *lw2_vs =
	"#version 120\n"
	"attribute vec2 v_pos;\n"
	"varying vec2 uv;\n"
	"void main() { uv = v_pos * 0.5 + 0.5; gl_Position = vec4(v_pos, 0.0, 1.0); }\n";
/*Map the display's NDC into the wider projection before warping. The viewmodel holds in the unwarped crop;
  the premultiplied HUD is sampled in display coordinates. u_has: x scene, y hold the viewmodel, z HUD, w the viewmodel's
  depth limit (Patch 2278: R_ViewmodelDepthLimit, ~0.667; the fixed 1/3 before held almost none of it). Where the turn
  uncovers what the viewmodel hid, the scenery one step further along the turn shows, or (Patch 2278) where that is the
  viewmodel too -- a weapon wider than the turn -- the scenery as drawn at this pixel: never copies of the weapon.*/
static const char *lw2_fs =
	"#version 120\n"
	"uniform sampler2D s_scene, s_depth, s_hud;\n"
	"uniform mat3 m_warp;\n"
	"uniform vec2 u_crop;\n"
	"uniform vec4 u_has;\n"
	"varying vec2 uv;\n"
	"void main()\n"
	"{\n"
	"	vec3 col = vec3(0.0);\n"
	"	if (u_has.x > 0.5)\n"
	"	{\n"
	"		vec2 center = (uv - 0.5) * u_crop + 0.5;\n"
	"		vec3 h = m_warp * vec3(center * 2.0 - 1.0, 1.0);\n"
	"		vec2 suv = clamp(h.xy / max(h.z, 0.001), -3.0, 3.0) * 0.5 + 0.5;\n"
	"		if (u_has.y > 0.5)\n"
	"		{\n"
	"			if (texture2D(s_depth, center).r < u_has.w) suv = center;\n"
	"			else if (texture2D(s_depth, suv).r < u_has.w)\n"
	"			{\n"
	"				vec2 f = suv + (suv - center);\n"
	"				suv = (texture2D(s_depth, f).r < u_has.w) ? center : f;\n"
	"			}\n"
	"		}\n"
	"		col = texture2D(s_scene, suv).rgb;\n"
	"	}\n"
	"	vec4 hud = (u_has.z > 0.5) ? texture2D(s_hud, uv) : vec4(0.0);\n"
	"	gl_FragColor = vec4(hud.rgb + col * (1.0 - hud.a), 1.0);\n"
	"}\n";

/*FTESurf Patch 1937, positional reprojection: the picture as a grid mesh lifted into 3D by its depth (clip space of the drawn camera:
  uv*2-1, depth*2-1) and taken by m_reproj = P V1 (P V0)^-1 to the moved, turned eye; depth-tested where it folds. The
  scenery behind the viewmodel (depth < u_vm.x) was never drawn; the overlay pass draws the held viewmodel over it
  (u_vm.y: the same limit while it is held, 0 with r_latewarp_viewmodel 0, when the weapon turns as distant scenery).
  Patch 2278: the test was a fixed 1/3 before, so the weapon was lifted as world ~5 units away and the eye's movement threw
  it across the screen. Its mesh points now take the depth of the nearest scenery found around it (out to a quarter of the
  view each way; none: distant, as before), so the cells along its outline move with what lies behind them instead of
  stretching from there to infinity; its pixels show the scenery one step further along, or where that is the weapon too,
  the scenery as drawn at this pixel (never copies of the weapon).*/
static const char *lw2_posvs =
	"#version 120\n"
	"attribute vec2 v_pos;\n"
	"uniform sampler2D s_depth;\n"
	"uniform mat4 m_reproj;\n"
	"uniform vec2 u_vm;\n"
	"varying vec2 uv;\n"
	"void main()\n"
	"{\n"
	"	float d = texture2DLod(s_depth, v_pos, 0.0).r;\n"
	"	if (d < u_vm.x && u_vm.y <= 0.0)\n"
	"		d = 1.0;\n"
	"	else if (d < u_vm.x)\n"
	"	{\n"
	"		float b = 2.0;\n"
	"		for (int i = 0; i < 4; i++)\n"
	"		{\n"
	"			vec2 dir = (i == 0) ? vec2(-1.0, 0.0) : (i == 1) ? vec2(1.0, 0.0) : (i == 2) ? vec2(0.0, -1.0) : vec2(0.0, 1.0);\n"
	"			for (int k = 1; k <= 4; k++)\n"
	"			{\n"
	"				vec2 t = v_pos + dir * (0.0625 * float(k));\n"
	"				if (t.x < 0.0 || t.x > 1.0 || t.y < 0.0 || t.y > 1.0) break;\n"
	"				float e = texture2DLod(s_depth, t, 0.0).r;\n"
	"				if (e >= u_vm.x) { b = min(b, e); break; }\n"
	"			}\n"
	"		}\n"
	"		d = (b <= 1.0) ? b : 1.0;\n"
	"	}\n"
	"	vec4 c = m_reproj * vec4(v_pos * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);\n"
	"	if (c.w < 0.0001) c.w = 0.0001;\n"
	"	c.z = min(c.z, c.w * 0.99999);\n"
	"	uv = v_pos;\n"
	"	gl_Position = c;\n"
	"}\n";
static const char *lw2_posfs =
	"#version 120\n"
	"uniform sampler2D s_scene, s_depth;\n"
	"uniform vec4 u_pixel;\n"
	"uniform vec2 u_vm;\n"
	"varying vec2 uv;\n"
	"void main()\n"
	"{\n"
	"	vec2 c = uv;\n"
	"	vec2 center = (gl_FragCoord.xy * u_pixel.xy - 0.5) * u_pixel.zw + 0.5;\n"
	"	if (texture2D(s_depth, uv).r < u_vm.y)\n"
	"	{\n"
	"		vec2 f = uv + (uv - center);\n"
	"		c = (texture2D(s_depth, f).r < u_vm.y) ? center : f;\n"
	"	}\n"
	"	gl_FragColor = vec4(texture2D(s_scene, c).rgb, 1.0);\n"
	"}\n";
//over it, blended premultiplied: the held viewmodel opaque, the HUD layer as coverage
static const char *lw2_overfs =
	"#version 120\n"
	"uniform sampler2D s_scene, s_depth, s_hud;\n"
	"uniform vec2 u_crop;\n"
	"uniform vec4 u_has;\n"
	"varying vec2 uv;\n"
	"void main()\n"
	"{\n"
	"	vec2 center = (uv - 0.5) * u_crop + 0.5;\n"
	"	vec4 hud = texture2D(s_hud, uv);\n"
	"	if (u_has.y > 0.5 && texture2D(s_depth, center).r < u_has.w)\n"
	"		gl_FragColor = vec4(hud.rgb + texture2D(s_scene, center).rgb * (1.0 - hud.a), 1.0);\n"
	"	else\n"
	"		gl_FragColor = hud;\n"
	"}\n";

static GLuint LW2_Shader(GLenum type, const char *src)
{
	GLint ok = 0;
	GLuint sh = qglCreateShaderObjectARB(type);
	qglShaderSourceARB(sh, 1, &src, NULL);
	qglCompileShaderARB(sh);
	qglGetShaderParameteriv_(sh, GL_OBJECT_COMPILE_STATUS_ARB, &ok);
	if (!ok)
	{
		qglDeleteShaderObject_(sh);
		return 0;
	}
	return sh;
}

//presenter thread only: its programs, and the positional grid (rebuilt when the window or the spacing changes)
static struct
{
	GLuint main, pos, over;
	GLint mWarp, mHas, mCrop, pReproj, pPixel, pVm, oHas, oCrop;
	float *gridv;
	unsigned int *gridi;
	int gridw, gridh, gridcell, gridn;
} lw2gl;

static qboolean LW2_Grid(int w, int h, int cell)
{
	int gw = (w + cell - 1) / cell, gh = (h + cell - 1) / cell, x, y;
	float *v;
	unsigned int *i;
	if (w == lw2gl.gridw && h == lw2gl.gridh && cell == lw2gl.gridcell && lw2gl.gridv)
		return true;
	BZ_Free(lw2gl.gridv);
	BZ_Free(lw2gl.gridi);
	lw2gl.gridv = BZ_Malloc(sizeof(float) * 2 * (gw+1) * (gh+1));
	lw2gl.gridi = BZ_Malloc(sizeof(unsigned int) * 6 * gw * gh);
	if (!lw2gl.gridv || !lw2gl.gridi)
	{
		lw2gl.gridw = lw2gl.gridh = 0;
		return false;
	}
	for (y = 0, v = lw2gl.gridv; y <= gh; y++)
		for (x = 0; x <= gw; x++)
		{	//vertices on pixel edges every cell, the last one on the window's edge
			*v++ = (x == gw) ? 1 : (float)(x * cell) / w;
			*v++ = (y == gh) ? 1 : (float)(y * cell) / h;
		}
	for (y = 0, i = lw2gl.gridi; y < gh; y++)
		for (x = 0; x < gw; x++)
		{
			unsigned int a = y * (gw+1) + x, b = a + 1, c = a + (gw+1), d = c + 1;
			*i++ = a; *i++ = b; *i++ = d;
			*i++ = a; *i++ = d; *i++ = c;
		}
	lw2gl.gridw = w;
	lw2gl.gridh = h;
	lw2gl.gridcell = cell;
	lw2gl.gridn = 6 * gw * gh;
	return true;
}

/*Do not filter ordinary mouse movement. Only carry the unshown part of a turn across a frame
  handoff, then pay it back over multiple presents instead of snapping on arrival of the new frame.*/
static float LW2_Look(const latewarp_snap_t *sn, qboolean fresh, double now, float pitch, float yaw, float *dpitch, float *dyaw)
{
	float dt = bound(0, now - lw2.lastlook, 0.05);
	float scale = 1 - expf(-dt / 0.040f);
	float lag, mag;

	if (fresh)
	{
		lw2.handoff[0] = lw2.lookerror[0];
		lw2.handoff[1] = lw2.lookerror[1];
	}
	lw2.lastlook = now;
	lag = hypotf(lw2.handoff[0], lw2.handoff[1]);
	if (lag > 0.01f)
	{
		scale = min(scale, 400 * dt / lag);
		lw2.handoff[0] *= 1 - scale;
		lw2.handoff[1] *= 1 - scale;
		lw2.stats.smoothed++;
	}
	else
		lw2.handoff[0] = lw2.handoff[1] = 0;

	*dpitch = bound(sn->minpitch, sn->viewpitch + pitch + lw2.handoff[0], sn->maxpitch) - sn->viewpitch;
	*dyaw = yaw + lw2.handoff[1];
	mag = hypotf(*dpitch, *dyaw);
	if (mag > sn->maxdeg)
	{
		scale = sn->maxdeg / mag;
		*dpitch *= scale;
		*dyaw *= scale;
		mag = sn->maxdeg;
		lw2.stats.capped++;
	}
	lw2.lookerror[0] = *dpitch - pitch;
	lw2.lookerror[1] = *dyaw - yaw;
	return mag;
}

// Follow velocity since the scene's input sample, never extrapolate a long pause. Test the same range in both paths.
static float LW2_Move(const latewarp_snap_t *sn, double age, vec3_t move)
{
	float len, dt = bound(0, age, 0.25);
	if (sn->debugmove[0] || sn->debugmove[1] || sn->debugmove[2])
		VectorCopy(sn->debugmove, move);
	else
		VectorScale(sn->velocity, dt, move);
	len = VectorLength(move);
	if (len > sn->posmax)
	{
		VectorScale(move, sn->posmax / len, move);
		len = sn->posmax;
	}
	return len;
}

static void LW2_Draw(const lw2set_t *s, double now, qboolean fresh)
{
	static const float tri[6] = {-1,-1, 3,-1, -1,3};
	float H[9] = {1,0,0, 0,1,0, 0,0,1}, M[16];
	float dpitch = 0, dyaw = 0, mag = 0;
	int w = vid.pixelwidth, h = vid.pixelheight;
	const latewarp_snap_t *sn = &s->snap;
	qboolean scene = sn->scene && TEXVALID(s->scene);
	qboolean depth = scene && sn->viewmodel && s->hasdepth && TEXVALID(s->depth);
	qboolean pos = scene && sn->pos && s->hasdepth && TEXVALID(s->depth) && lw2gl.pos;

	if (scene && sn->warp)
	{	//the counts that arrived after this frame read its input, turned as IN_MoveMouse will turn them
		float yaw = sn->yawpercount * (lw2.total[0] - s->counts[0]);
		float pitch = sn->pitchpercount * (lw2.total[1] - s->counts[1]);
		pitch = bound(sn->minpitch, sn->viewpitch + pitch, sn->maxpitch) - sn->viewpitch;
		if (sn->maxdeg > 0)
			mag = LW2_Look(sn, fresh, now, pitch, yaw, &dpitch, &dyaw);
		if (mag > 0 && !LateWarp_Homography(sn->proj, sn->view, sn->angles, dpitch, dyaw, H))
		{
			dpitch = dyaw = mag = 0;
			lw2.handoff[0] = lw2.handoff[1] = lw2.lookerror[0] = lw2.lookerror[1] = 0;
		}
		if (mag > 0)
		{
			int i;
			lw2.stats.turned++;
			lw2.stats.sumdeg += mag;
			if (mag > lw2.stats.maxdeg)
				lw2.stats.maxdeg = mag;
			for (i = 0; i < 4; i++)
			{
				float x = (i & 1) ? s->crop[0] : -s->crop[0];
				float y = (i & 2) ? s->crop[1] : -s->crop[1];
				float z = H[6]*x + H[7]*y + H[8];
				if (z <= 0 || fabsf(H[0]*x + H[1]*y + H[2]) > z || fabsf(H[3]*x + H[4]*y + H[5]) > z)
				{
					lw2.stats.edgeclamped++;
					break;
				}
			}
		}
	}
	if (!scene || !sn->warp || sn->maxdeg <= 0)
	{
		lw2.handoff[0] = lw2.handoff[1] = lw2.lookerror[0] = lw2.lookerror[1] = 0;
		lw2.lastlook = now;
	}

	EGL_PresenterSize(&w, &h);
	qglViewport(0, 0, w, h);
	qglActiveTextureARB(GL_TEXTURE0);
	qglBindTexture(GL_TEXTURE_2D, scene ? s->scene->num : 0);
	qglActiveTextureARB(GL_TEXTURE1);
	qglBindTexture(GL_TEXTURE_2D, (depth || pos) ? s->depth->num : 0);
	qglActiveTextureARB(GL_TEXTURE2);
	qglBindTexture(GL_TEXTURE_2D, TEXVALID(s->hud) ? s->hud->num : 0);
	qglActiveTextureARB(GL_TEXTURE0);
	qglEnableVertexAttribArray(0);

	if (pos)
	{	//Patch 1937: the eye carried on by the velocity it had, since the frame read its input
		vec3_t move, eye;
		float len = LW2_Move(sn, now - s->framewall, move);
		VectorAdd(sn->origin, move, eye);
		// At rest, exact per-pixel rotation alone is cheaper than the depth mesh and has no grid artefacts.
		if (len > 0 && LateWarp_Reprojection(sn->proj, sn->angles, sn->origin, dpitch, dyaw, eye, M) &&
			LW2_Grid(s->scene->width, s->scene->height, sn->posgrid))
		{	//Crop destination clip space; the source grid and depth still cover the entire captured view.
			int i;
			for (i = 0; i < 16; i += 4)
			{
				M[i] /= s->crop[0];
				M[i+1] /= s->crop[1];
			}
			//Behind the mesh, the picture only turned: uncovered edges are never black.
			qglUseProgramObjectARB(lw2gl.main);
			qglUniformMatrix3fvARB(lw2gl.mWarp, 1, GL_TRUE, H);
			qglUniform2fvARB(lw2gl.mCrop, 1, s->crop);
			qglUniform4fARB(lw2gl.mHas, 1, 0, 0, 0);
			qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
			qglDrawArrays(GL_TRIANGLES, 0, 3);
			qglClear(GL_DEPTH_BUFFER_BIT);
			qglEnable(GL_DEPTH_TEST);
			qglDepthFunc(GL_LESS);
			qglDepthMask(GL_TRUE);
			qglUseProgramObjectARB(lw2gl.pos);
			qglUniformMatrix4fvARB(lw2gl.pReproj, 1, GL_FALSE, M);
			qglUniform4fARB(lw2gl.pPixel, 1.0f / w, 1.0f / h, s->crop[0], s->crop[1]);
			{	//Patch 2278: x where the weapon ends, y the same while it is held (0: it turns as distant scenery)
				float vm[2] = {sn->vmdepth, depth ? sn->vmdepth : 0};
				qglUniform2fvARB(lw2gl.pVm, 1, vm);
			}
			qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, lw2gl.gridv);
			qglDrawElements(GL_TRIANGLES, lw2gl.gridn, GL_UNSIGNED_INT, lw2gl.gridi);
			qglDisable(GL_DEPTH_TEST);

			qglEnable(GL_BLEND);	//the held viewmodel and the HUD layer over it
			qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
			qglUseProgramObjectARB(lw2gl.over);
			qglUniform2fvARB(lw2gl.oCrop, 1, s->crop);
			qglUniform4fARB(lw2gl.oHas, 1, depth ? 1 : 0, 0, sn->vmdepth);
			qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
			qglDrawArrays(GL_TRIANGLES, 0, 3);
			qglDisable(GL_BLEND);
			lw2.stats.moved++;
			lw2.stats.summove += len;
			if (len > lw2.stats.maxmove)
				lw2.stats.maxmove = len;
			goto shot;
		}
	}

	qglUseProgramObjectARB(lw2gl.main);
	qglUniformMatrix3fvARB(lw2gl.mWarp, 1, GL_TRUE, H);
	qglUniform2fvARB(lw2gl.mCrop, 1, s->crop);
	qglUniform4fARB(lw2gl.mHas, scene ? 1 : 0, depth ? 1 : 0, 1, sn->vmdepth);
	qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
	qglDrawArrays(GL_TRIANGLES, 0, 3);

shot:
	if (lw2.shotreq && !__atomic_load_n(&lw2.shotbuf, __ATOMIC_ACQUIRE))
	{	//r_latewarp_shot: the picture this swap shows, for the main thread to write
		unsigned char *buf = BZ_Malloc(w * h * 4);
		qglReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
		lw2.shotw = w;
		lw2.shoth = h;
		lw2.shotreq = 0;
		__atomic_store_n(&lw2.shotbuf, buf, __ATOMIC_RELEASE);
	}
}

//the newest published set, if the main thread's drawing into it is done; ours goes back with a fence on our reads
static qboolean LW2_Take(void)
{
	lw2set_t *s;
	GLenum ready = GL_ALREADY_SIGNALED;
	qboolean fresh = false;
	int m;
	Sys_LockMutex(lw2.lock);
	if (lw2.resetstats)
	{
		memset(&lw2.stats, 0, sizeof(lw2.stats));
		lw2.resetstats = false;
	}
	lw2.snapshot = lw2.stats;
	m = lw2.middle;
	if ((m & LW2_FRESH) && lw2.set[m&3].framefence)
		ready = qglClientWaitSync(lw2.set[m&3].framefence, 0, 0);
	if ((m & LW2_FRESH) && (ready == GL_ALREADY_SIGNALED || ready == GL_CONDITION_SATISFIED))
	{
		lw2.set[lw2.front].readfence = qglFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		if (lw2.set[lw2.front].readfence) qglFlush();
		else qglFinish();
		lw2.middle = lw2.front;
		lw2.front = m & 3;
		s = &lw2.set[lw2.front];
		if (s->framefence)
			qglDeleteSync(s->framefence);
		s->framefence = NULL;
		lw2.stats.taken++;
		fresh = true;
	}
	Sys_UnlockMutex(lw2.lock);
	return fresh;
}

static GLuint LW2_Program(const char *vsrc, const char *fsrc)
{
	GLuint prog = 0, vs = LW2_Shader(GL_VERTEX_SHADER_ARB, vsrc), fs = LW2_Shader(GL_FRAGMENT_SHADER_ARB, fsrc);
	GLint ok = 0;
	if (vs && fs)
	{
		prog = qglCreateProgramObjectARB();
		qglAttachObjectARB(prog, vs);
		qglAttachObjectARB(prog, fs);
		qglBindAttribLocationARB(prog, 0, "v_pos");
		qglLinkProgramARB(prog);
		qglGetProgramParameteriv_(prog, GL_OBJECT_LINK_STATUS_ARB, &ok);
	}
	if (vs) qglDeleteShaderObject_(vs);
	if (fs) qglDeleteShaderObject_(fs);
	if (!ok && prog)
	{
		qglDeleteProgramObject_(prog);
		prog = 0;
	}
	if (prog)
	{
		qglUseProgramObjectARB(prog);
		qglUniform1iARB(qglGetUniformLocationARB(prog, "s_scene"), 0);
		qglUniform1iARB(qglGetUniformLocationARB(prog, "s_depth"), 1);
		qglUniform1iARB(qglGetUniformLocationARB(prog, "s_hud"), 2);
	}
	return prog;
}

static int LW2_Cap(void)
{
	return __atomic_load_n(&lw2.caphz, __ATOMIC_RELAXED);
}
static qboolean LW2_Callback(void)
{
	return __atomic_load_n(&lw2.vsync, __ATOMIC_RELAXED) && LW2_Cap() >= 0;
}
static void LW2_WaitForCap(double since, double lead)
{
	while (!__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
	{
		int hz = abs(LW2_Cap());
		double left;
		if (!hz)
			break;
		//Anchor to actual work, not an accumulated deadline: no catch-up after a missed interval.
		left = since + 1.0 / hz - lead - Sys_DoubleTime();
		if (left <= 0)
			break;
		// Leave the final 80 us out of the scheduler's timer slack. Pump just before reading input.
		if (left > 0.00008)
		{
			if (!WL_PresenterWaitInput(min(left - 0.00008, 0.010)))
				break;
		}
#if defined(__i386__) || defined(__x86_64__)
		else __builtin_ia32_pause();
#endif
	}
}

static int LW2_Thread(void *arg)
{
	double lastdraw = -1, lastswap = -1, drawcost = 0.00004;
	qboolean haveframe = false;
	(void)arg;
	lw2_onpresenter = true;

	if (!EGL_PresenterMakeCurrent(true, 0))	//never waits in the swap: gl_vidwayland.c's WL_PresenterFrameWait paces
	{
		__atomic_store_n(&lw2.state, -1, __ATOMIC_RELEASE);
		return 0;
	}
	memset(&lw2gl, 0, sizeof(lw2gl));
	lw2gl.main = LW2_Program(lw2_vs, lw2_fs);
	if (!lw2gl.main)
	{
		EGL_PresenterMakeCurrent(false, 0);
		__atomic_store_n(&lw2.state, -1, __ATOMIC_RELEASE);
		return 0;
	}
	lw2gl.mWarp = qglGetUniformLocationARB(lw2gl.main, "m_warp");
	lw2gl.mHas = qglGetUniformLocationARB(lw2gl.main, "u_has");
	lw2gl.mCrop = qglGetUniformLocationARB(lw2gl.main, "u_crop");
	lw2gl.pos = LW2_Program(lw2_posvs, lw2_posfs);	//Patch 1937; without it the presenter only turns
	lw2gl.over = lw2gl.pos ? LW2_Program(lw2_vs, lw2_overfs) : 0;
	if (!lw2gl.over && lw2gl.pos)
	{
		qglDeleteProgramObject_(lw2gl.pos);
		lw2gl.pos = 0;
	}
	if (lw2gl.pos)
	{
		lw2gl.pReproj = qglGetUniformLocationARB(lw2gl.pos, "m_reproj");
		lw2gl.pPixel = qglGetUniformLocationARB(lw2gl.pos, "u_pixel");
		lw2gl.pVm = qglGetUniformLocationARB(lw2gl.pos, "u_vm");	//Patch 2278
		lw2gl.oHas = qglGetUniformLocationARB(lw2gl.over, "u_has");
		lw2gl.oCrop = qglGetUniformLocationARB(lw2gl.over, "u_crop");
	}
	qglDisable(GL_DEPTH_TEST);
	qglDisable(GL_BLEND);
	qglDisable(GL_SCISSOR_TEST);
	qglDisable(GL_CULL_FACE);
	if (lw2.srgb)
		qglEnable(GL_FRAMEBUFFER_SRGB);
	__atomic_store_n(&lw2.state, 1, __ATOMIC_RELEASE);

	while (!__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
	{
		double now, start;
		qboolean callback, fresh;
		lw2set_t *s;

		if (lastswap >= 0)
			LW2_WaitForCap(lastswap, drawcost + 0.000005);
		start = Sys_DoubleTime();
		if (__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
			break;
		WL_PresenterPumpInput();
		if (lw2.carry[0] || lw2.carry[1])
		{
			Sys_LockMutex(lw2.inlock);
			LW2_Push(0, 0, Sys_DoubleTime(), false);
			Sys_UnlockMutex(lw2.inlock);
		}
		fresh = LW2_Take();
		if (!fresh && !haveframe)
		{	//Don't flash black or wait out an entire display interval before the first set is ready.
			WL_PresenterWaitInput(0.0002);
			continue;
		}
		haveframe = true;
		s = &lw2.set[lw2.front];

		now = Sys_DoubleTime();
		if (s->snap.spin && s->snap.warp && s->snap.yawpercount && lastdraw >= 0)
			LW2_ForwardSynth(s->snap.spin * (now - lastdraw) / s->snap.yawpercount, 0);	//r_latewarp_debugspin
		lastdraw = now;
		LW2_Draw(s, now, fresh);
		now = Sys_DoubleTime();
		drawcost += 0.125 * (bound(0.0, now - start, 0.00025) - drawcost);
		//A fast draw after a slow one must not submit too close to the previous swap.
		if (lastswap >= 0)
			LW2_WaitForCap(lastswap, 0);
		if (__atomic_load_n(&lw2.quit, __ATOMIC_ACQUIRE))
			break;
		callback = LW2_Callback(); //don't stack fixed-refresh waits on the VRR deadline
		if (callback)
			WL_PresenterFrameRequest();
		now = Sys_DoubleTime();	//measure submissions, not when the compositor finishes its callback wait
		EGL_PresenterSwap();
		if (lw2.stats.presents)
		{
			double iv = now - lastswap;
			lw2.stats.sumint += iv;
			if (iv > lw2.stats.maxint) lw2.stats.maxint = iv;
			if (!lw2.stats.minint || iv < lw2.stats.minint) lw2.stats.minint = iv;
			if (lw2.stats.presents > 10 && iv > 1.5 * (lw2.stats.sumint / lw2.stats.presents))
				lw2.stats.late++;
		}
		lastswap = now;
		lw2.stats.presents++;
		if (callback)	//forwarding mouse reports as they arrive; a hidden surface gets ~10 presents a second
			WL_PresenterFrameWait(0.1, &lw2.quit);
	}

	qglFinish();	//every read of every set done before the main thread takes the window back
	qglDeleteProgramObject_(lw2gl.main);
	if (lw2gl.pos) qglDeleteProgramObject_(lw2gl.pos);
	if (lw2gl.over) qglDeleteProgramObject_(lw2gl.over);
	BZ_Free(lw2gl.gridv);
	BZ_Free(lw2gl.gridi);
	lw2gl.gridv = NULL;
	lw2gl.gridi = NULL;
	EGL_PresenterMakeCurrent(false, 0);
	__atomic_store_n(&lw2.state, 2, __ATOMIC_RELEASE);
	return 0;
}

/*---- main thread ----*/
static uploadfmt_t LW2_Format(void)
{	//as gl_rmain.c's GL_LateWarp_Format
	if ((vid.flags & VID_FP16) && sh_config.texfmt[PTI_RGBA16F])
		return PTI_RGBA16F;
	if ((vid.flags & VID_SRGB_FB_LINEAR) && sh_config.texfmt[PTI_RGBA8_SRGB])
		return PTI_RGBA8_SRGB;
	return PTI_RGBA8;
}
static qboolean LW2_Supported(void)
{
	return qrenderer == QR_OPENGL && !gl_config_gles && EGL_PresenterAvailable() && WL_PresenterUsable() &&
		GLBE_CoverageSupported() && gl_config.ext_framebuffer_objects && gl_config.arb_shader_objects &&
		sh_config.texture_non_power_of_two_pic && qglFenceSync && qglClientWaitSync && qglDeleteSync && qglBlitFramebufferEXT;
}
static void LW2_DeleteFences(void)
{
	int i;
	for (i = 0; i < LW2_SETS; i++)
	{
		if (lw2.set[i].framefence) qglDeleteSync(lw2.set[i].framefence);
		if (lw2.set[i].readfence) qglDeleteSync(lw2.set[i].readfence);
		lw2.set[i].framefence = lw2.set[i].readfence = NULL;
	}
}
static void LW2_StopThread(void)
{
	__atomic_store_n(&lw2.quit, 1, __ATOMIC_RELEASE);
	if (lw2.thread)
		Sys_WaitOnThread(lw2.thread);
	lw2.thread = NULL;
}
static void LW2_Disengage(void)
{
	if (!lw2.engaged)
		return;
	LW2_StopThread();
	WL_PresenterInputEnd();	//forwarded reports first, then any still queued, all into the ring
	EGL_PresenterEnd();		//the window back to the main context
	LW2_DeleteFences();
	lw2.engaged = latewarp2_active = false;
	GLBE_FBO_SetWindow(NULL, false);
	GLBE_FBO_Push(NULL);
}
static void LW2_Stats(qboolean reset)
{
	lw2stats_t stats;
	double n;
	if (lw2.engaged)
	{
		Sys_LockMutex(lw2.lock);
		if (reset) lw2.resetstats = true;
		stats = lw2.snapshot;
		Sys_UnlockMutex(lw2.lock);
	}
	else
	{
		if (reset) memset(&lw2.stats, 0, sizeof(lw2.stats));
		stats = lw2.stats;
	}
	if (reset)
	{
		lw2.published = 0;
		return;
	}
	n = stats.presents > 1 ? stats.presents - 1 : 1;
	if (lw2.lastwhy == LW_OFF && !lw2.published)
		return;	//mode 1 or off, and 2 never ran: nothing to say
	Con_Printf("r_latewarp 2: %s (this refresh: %s); engaged %u time(s), %u failed to start\n", lw2.engaged ? "ENGAGED" : "not engaged",
		lw2.lastwhy == LW_WARPED ? "may run" : LateWarp_WhyName(lw2.lastwhy), lw2.engages, lw2.failures);
	if (lw2.engaged)
		Con_Printf("  Adaptive Sync %s, output %.2f Hz; r_latewarp_cap %d -> presenter %d fps (0 = off), callback wait %s\n",
			pipelineinfo.vrr == PIPELINE_VRR_ACTIVE ? "active" : pipelineinfo.vrr == PIPELINE_VRR_ENABLED ? "enabled" :
			pipelineinfo.vrr == PIPELINE_VRR_UNKNOWN ? "unknown" : "off/fixed", pipelineinfo.outputhz, LateWarp2_Cap(),
			abs(LW2_Cap()), LW2_Callback() ? "on" : "off");
	Con_Printf("  presents %u: mean %.2f ms (%.0f Hz), min %.2f, max %.2f; late (>1.5x mean) %u\n",
		stats.presents, 1000 * stats.sumint / n, stats.sumint > 0 ? n / stats.sumint : 0, 1000 * stats.minint, 1000 * stats.maxint, stats.late);
	Con_Printf("  frames published %u, taken %u (%.2f presents a frame)\n",
		lw2.published, stats.taken, stats.taken ? (double)stats.presents / stats.taken : 0);
	Con_Printf("  turned %u presents: mean %.3f deg, max %.3f deg; forwarded counts %.0f, %.0f\n", stats.turned,
		stats.turned ? stats.sumdeg / stats.turned : 0, stats.maxdeg, lw2.drained[0], lw2.drained[1]);
	Con_Printf("  turn capped %u, smoothing handoff %u, rotation hit scene edges %u presents\n",
		stats.capped, stats.smoothed, stats.edgeclamped);
	Con_Printf("  positional reprojection: moved %u presents, mean %.2f units, max %.2f\n", stats.moved,
		stats.moved ? stats.summove / stats.moved : 0, stats.maxmove);
}
static void LW2_Shot(const char *name)
{
	if (!lw2.engaged)
	{
		Con_Printf("r_latewarp_shot: only while r_latewarp 2 runs (see r_latewarp_stats)\n");
		return;
	}
	Q_strncpyz(lw2.shotname, name, sizeof(lw2.shotname));
	lw2.shotreq = 1;
}
static void LW2_Engage(void)
{
	int i;
	if (realtime < lw2.retryat)
		return;
	if (!lw2.lock)
		lw2.lock = Sys_CreateMutex();
	if (!lw2.inlock)
		lw2.inlock = Sys_CreateMutex();
	for (i = 0; i < LW2_SETS; i++)
	{	//(the FBO states stay: reused across engages)
		lw2set_t *s = &lw2.set[i];
		Q_snprintfz(s->hudname, sizeof(s->hudname), "rt/$lw2hud%i", i);
		Q_snprintfz(s->scenename, sizeof(s->scenename), "rt/$lw2scene%i", i);
		Q_snprintfz(s->depthname, sizeof(s->depthname), "rt/$lw2depth%i", i);
		s->hud = s->scene = s->depth = r_nulltex;
		s->hasdepth = false;
		memset(&s->snap, 0, sizeof(s->snap));
		s->counts[0] = s->counts[1] = 0;
	}
	lw2.back = 0;
	lw2.middle = 1;
	lw2.front = 2;
	lw2.quit = 0;
	lw2.state = 0;
	lw2.fqhead = lw2.fqtail = 0;
	lw2.shotreq = 0;
	lw2.total[0] = lw2.total[1] = lw2.carry[0] = lw2.carry[1] = 0;
	lw2.drained[0] = lw2.drained[1] = lw2.framestart[0] = lw2.framestart[1] = 0;
	lw2.framestartwall = 0;	//no forwarded input yet; never reuse the previous engagement's timestamp
	lw2.published = 0;
	lw2.resetstats = false;
	memset(&lw2.stats, 0, sizeof(lw2.stats));
	lw2.snapshot = lw2.stats;
	lw2.handoff[0] = lw2.handoff[1] = lw2.lookerror[0] = lw2.lookerror[1] = 0;
	lw2.lastlook = 0;
	lw2.srgb = !!(vid.flags & VID_SRGB_FB_LINEAR);

	GLBE_FBO_SetWindow(NULL, false);
	GLBE_FBO_Push(NULL);
	qglFinish();
	if (lw2.lock && lw2.inlock && EGL_PresenterBegin())
	{
		if (WL_PresenterInputBegin())
		{
			lw2.thread = Sys_CreateThread("latewarp2", LW2_Thread, NULL, THREADP_HIGHEST, 0);
			if (lw2.thread)
			{
				double until = Sys_DoubleTime() + 2;
				while (!__atomic_load_n(&lw2.state, __ATOMIC_ACQUIRE) && Sys_DoubleTime() < until)
					Sys_Sleep(0.001);
				if (__atomic_load_n(&lw2.state, __ATOMIC_ACQUIRE) == 1)
				{
					lw2.engaged = latewarp2_active = true;
					lw2.engages++;
					Con_DPrintf("r_latewarp 2: presenter running (cap %d Hz, compositor pacing %s)\n",
						abs(LW2_Cap()), LW2_Callback() ? "on" : "off");
					return;
				}
				LW2_StopThread();
			}
			WL_PresenterInputEnd();
		}
		EGL_PresenterEnd();
	}
	lw2.failures++;
	lw2.retryat = realtime + 10;
	Con_Printf(CON_WARNING "r_latewarp 2: the presenter could not start; r_latewarp 1 meanwhile (retrying in 10 s)\n");
}

/*The main thread's set becomes the window: the presenter's last reads from it waited for, its HUD layer sized, bound as
  the window and cleared. Everything drawn until the next publish lands in it.*/
static void LW2_BindBack(void)
{
	lw2set_t *s = &lw2.set[lw2.back];
	unsigned int stencil = Sh_StencilShadowsActive();
	texid_t hud;
	if (s->readfence)
	{
		qglClientWaitSync(s->readfence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000ull);
		qglDeleteSync(s->readfence);
		s->readfence = NULL;
	}
	if (s->framefence)
	{	//published and replaced before the presenter took it
		qglDeleteSync(s->framefence);
		s->framefence = NULL;
	}
	memset(&s->snap, 0, sizeof(s->snap));
	s->hasdepth = false;
	s->crop[0] = s->crop[1] = 1;
	lw2.scenew = lw2.sceneh = 0;
	hud = R2D_RT_Configure(s->hudname, vid.pixelwidth, vid.pixelheight, LW2_Format(), RT_IMAGEFLAGS);
	s->hud = hud;
	GLBE_FBO_Update(&s->hudfbo, FBO_RB_DEPTH|(stencil?FBO_RB_STENCIL:0), &hud, 1, r_nulltex, vid.pixelwidth, vid.pixelheight, 0);
	GLBE_FBO_SetWindow(&s->hudfbo, true);
	GLBE_FBO_Push(NULL);
	GL_ForceDepthWritable();
	qglClearColor(0, 0, 0, 0);
	qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (stencil?GL_STENCIL_BUFFER_BIT:0));
}

qboolean GL_LateWarp2_OwnsSwap(void)
{
	return lw2.engaged;
}
qboolean GL_LateWarp2_Engaged(void)
{
	return lw2.engaged;
}

/*The top of every non-pump refresh (gl_rmain.c GL_LateWarp_FrameReset): engages or disengages; engaged, this refresh's
  set is the window from here.*/
qboolean GL_LateWarp2_Refresh(void)
{
	unsigned char *shot = __atomic_load_n(&lw2.shotbuf, __ATOMIC_ACQUIRE);
	if (shot)
	{	//the presenter's picture, written here (rows bottom-up: a negative stride, as GLVID_GetRGBInfo hands it over)
		void *buf = shot;
		if (SCR_ScreenShot(lw2.shotname, FS_GAMEONLY, &buf, 1, -lw2.shotw * 4, lw2.shotw, lw2.shoth, PTI_RGBA8, false))
			Con_Printf("r_latewarp_shot: wrote %s (%ix%i)\n", lw2.shotname, lw2.shotw, lw2.shoth);
		__atomic_store_n(&lw2.shotbuf, NULL, __ATOMIC_RELEASE);
		BZ_Free(shot);
	}

	lw2.scenew = lw2.sceneh = 0;	//an aborted scene must not leave GL_Set2D using its dimensions
	latewarp2_stats = LW2_Stats;	//r_latewarp_stats says why 2 stands aside too
	latewarp2_shot = LW2_Shot;
	lw2.lastwhy = LateWarp2_Gate(LW2_Supported());
	if (lw2.lastwhy == LW_WARPED)
	{
		int cap = LateWarp2_Cap();
		__atomic_store_n(&lw2.vsync, LateWarp2_SwapInterval() != 0, __ATOMIC_RELAXED);
		__atomic_store_n(&lw2.caphz, cap < 0 ? -LateWarp2_AutoCap() : cap, __ATOMIC_RELAXED);
		if (!lw2.engaged)
			LW2_Engage();
	}
	else if (lw2.engaged)
		LW2_Disengage();
	if (!lw2.engaged)
		return false;
	LW2_BindBack();
	return true;
}
//after SCR_SetUpToDrawConsole's r_clear (an opaque clear of "the window"): the HUD layer transparent again
void GL_LateWarp2_FrameBegin(void)
{
	GL_ForceDepthWritable();
	qglClearColor(0, 0, 0, 0);
	qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (Sh_StencilShadowsActive()?GL_STENCIL_BUFFER_BIT:0));
}

/*The main view's finished passes go to this set's scene target; its depth (the viewmodel hold reads it) is copied into
  the set, since rt/$lastgameviewdepth is drawn over by the next frame while the presenter may still show this one.*/
void GL_LateWarp2_SceneSize(unsigned int *w, unsigned int *h)
{
	if (lw2.scenew && lw2.sceneh)
	{
		*w = lw2.scenew;
		*h = lw2.sceneh;
	}
}

void GL_LateWarp2_CropView(texid_t colour, texid_t depth, unsigned int w, unsigned int h, unsigned int flags)
{
	int mx = (colour->width - w) / 2, my = (colour->height - h) / 2;
	texid_t center = R2D_RT_Configure("rt/$lastgameview", w, h, colour->format, flags);
	texid_t centerdepth = TEXVALID(depth) ? R2D_RT_Configure("rt/$lastgameviewdepth", w, h, depth->format, flags) : r_nulltex;
	int old = GLBE_FBO_Update(&lw2.cropsrcfbo, 0, &colour, 1, depth, colour->width, colour->height, 0);
	GLBE_FBO_Update(&lw2.cropdstfbo, 0, &center, 1, centerdepth, w, h, 0);
	qglBindFramebufferEXT(GL_READ_FRAMEBUFFER, lw2.cropsrcfbo.fbo);
	qglBlitFramebufferEXT(mx, my, mx + w, my + h, 0, 0, w, h,
		GL_COLOR_BUFFER_BIT | (TEXVALID(centerdepth) ? GL_DEPTH_BUFFER_BIT : 0), GL_NEAREST);
	GLBE_FBO_Pop(old);
}

void GL_LateWarp2_SceneBegin(texid_t depth, unsigned int w, unsigned int h, const vec2_t crop)
{
	lw2set_t *s = &lw2.set[lw2.back];
	lw2.scenew = w;
	lw2.sceneh = h;
	s->crop[0] = crop ? crop[0] : 1;
	s->crop[1] = crop ? crop[1] : 1;
	s->scene = R2D_RT_Configure(s->scenename, w, h, LW2_Format(), RT_IMAGEFLAGS);
	s->depth = r_nulltex;
	s->hasdepth = false;
	if (TEXVALID(depth))
	{	//same format both ends; NEAREST scales it when r_renderscale drew the view at another size
		int old;
		s->depth = R2D_RT_Configure(s->depthname, w, h, depth->format, IF_NOMIPMAP|IF_CLAMP|IF_NEAREST|IF_RENDERTARGET);
		old = GLBE_FBO_Update(&lw2.srcdepthfbo, 0, NULL, 0, depth, depth->width, depth->height, 0);
		GLBE_FBO_Update(&s->depthfbo, 0, NULL, 0, s->depth, w, h, 0);
		qglBindFramebufferEXT(GL_READ_FRAMEBUFFER, lw2.srcdepthfbo.fbo);
		qglBlitFramebufferEXT(0, 0, depth->width, depth->height, 0, 0, w, h, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
		GLBE_FBO_Pop(old);	//both binding points back to what was bound
		s->hasdepth = true;
	}
	GLBE_FBO_Update(&s->scenefbo, 0, &s->scene, 1, r_nulltex, w, h, 0);
	GLBE_FBO_SetWindow(&s->scenefbo, false);
	GLBE_FBO_Push(NULL);
}
void GL_LateWarp2_SceneEnd(void)
{
	lw2set_t *s = &lw2.set[lw2.back];
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_SetWindow(&s->hudfbo, true);
	GLBE_FBO_Push(NULL);	//bound whatever the post-process chain left bound
	lw2.scenew = lw2.sceneh = 0;
	if (s->crop[0] < 1 || s->crop[1] < 1)
		GL_Set2D(false);	//the HUD has no guard band
}
//before the swap (gl_rmain.c GL_LateWarp_Composite): what the presenter needs of this frame
void GL_LateWarp2_FrameSnapshot(void)
{
	LateWarp_Snapshot(&lw2.set[lw2.back].snap);
	LateWarp_FrameAbort();
}
//WL_SwapBuffers: this frame becomes the presenter's; the set that waited in the middle becomes the main thread's
void GL_LateWarp2_Publish(void)
{
	lw2set_t *s = &lw2.set[lw2.back];
	int old;
	if (R2D_Flush)
		R2D_Flush();
	s->counts[0] = lw2.framestart[0];
	s->counts[1] = lw2.framestart[1];
	s->framewall = lw2.framestartwall ? lw2.framestartwall : Sys_DoubleTime();
	s->framefence = qglFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (s->framefence) qglFlush();
	else qglFinish();
	Sys_LockMutex(lw2.lock);
	old = lw2.middle;
	lw2.middle = lw2.back | LW2_FRESH;
	Sys_UnlockMutex(lw2.lock);
	lw2.back = old & 3;
	lw2.published++;
	LW2_BindBack();	//a loading pump draws and swaps with no refresh top in between
}
//GL_ShutdownPostProcessing (GL still up); WL_DeInit calls it again as a safety net, when only a running presenter matters
void GL_LateWarp2_Shutdown(void)
{
	int i;
	LW2_Disengage();
	for (i = 0; i < LW2_SETS; i++)
	{
		if (lw2.set[i].hudfbo.fbo) GLBE_FBO_Destroy(&lw2.set[i].hudfbo);
		if (lw2.set[i].scenefbo.fbo) GLBE_FBO_Destroy(&lw2.set[i].scenefbo);
		if (lw2.set[i].depthfbo.fbo) GLBE_FBO_Destroy(&lw2.set[i].depthfbo);
	}
	if (lw2.srcdepthfbo.fbo)
		GLBE_FBO_Destroy(&lw2.srcdepthfbo);
	if (lw2.cropsrcfbo.fbo)
		GLBE_FBO_Destroy(&lw2.cropsrcfbo);
	if (lw2.cropdstfbo.fbo)
		GLBE_FBO_Destroy(&lw2.cropdstfbo);
}
#else
//builds without the GL/EGL/Wayland trio: r_latewarp 2 acts as 1
qboolean GL_LateWarp2_Refresh(void) { return false; }
qboolean GL_LateWarp2_Engaged(void) { return false; }
qboolean GL_LateWarp2_OwnsSwap(void) { return false; }
void GL_LateWarp2_FrameBegin(void) {}
void GL_LateWarp2_SceneSize(unsigned int *w, unsigned int *h) {}
void GL_LateWarp2_CropView(texid_t colour, texid_t depth, unsigned int w, unsigned int h, unsigned int flags) {}
void GL_LateWarp2_SceneBegin(texid_t depth, unsigned int w, unsigned int h, const vec2_t crop) {}
void GL_LateWarp2_SceneEnd(void) {}
void GL_LateWarp2_FrameSnapshot(void) {}
void GL_LateWarp2_Publish(void) {}
void GL_LateWarp2_Shutdown(void) {}
void LW2_ForwardMouse(float dx, float dy) { IN_MouseMove(0, false, dx, dy, 0, 0); }	//(never enabled without the trio)
void LW2_InputLock(void) {}
void LW2_InputUnlock(void) {}
void LW2_DrainForwarded(void) {}
void LW2_MarkFrameStart(void) {}
#endif
