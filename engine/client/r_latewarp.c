/*FTESurf Patch 1914: r_latewarp's renderer-neutral core. r_latewarp.h has the frame contract a backend keeps;
  ENGINE_PATCHES.md has the reasoning and the measurements.*/
#include "quakedef.h"
#ifndef SERVERONLY
#include "shader.h"
#include "r_latewarp.h"

static cvar_t r_latewarp = CVARFD("r_latewarp", "0", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1914: late camera warp (OpenGL). Just before each buffer swap the mouse is read again and the finished 3D "
	"picture is turned to that newer angle, with the HUD and the viewmodel left where they are, so what you see is up to a "
	"frame's render time fresher. Display only: input, movement and recordings are unchanged. Stands aside while a run "
	"records, in menus and wherever the mouse does not turn the view. r_latewarp_stats reports what it did.\n"
	"2 (Patch 1928, Wayland, servers with cheats on only): a presenter thread shows the newest frame re-turned to the mouse at "
	"the display's refresh rate, however fast the game draws; elsewhere 2 acts as 1.");
static cvar_t r_latewarp_max = CVARFD("r_latewarp_max", "6", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1914: the largest turn in degrees one warp applies; a bigger pending turn is applied this far and the next frame draws the rest.");
static cvar_t r_latewarp_viewmodel = CVARFD("r_latewarp_viewmodel", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1914: 1 keeps the viewmodel where it was drawn while the world turns under it (it turns with the camera in the game too). 0 turns everything.");
static cvar_t r_latewarp_debugspin = CVARFD("r_latewarp_debugspin", "0", CVAR_NOTFROMSERVER,
	"FTESurf Patch 1928, for tests: r_latewarp 2 feeds this many degrees of yaw a second through its own mouse path, as a "
	"mouse turning steadily would, so a rig with no mouse sees the display-rate warp and the game turn together.");
static cvar_t r_latewarp_vsync = CVARFD("r_latewarp_vsync", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1928: r_latewarp 2's presenter shows one picture each time the compositor asks for one (1: the display's "
	"refresh, or with adaptive sync as fast as it can up to the maximum; 0: unpaced). Read when it starts.");
void (*latewarp2_stats)(void);	//gl_latewarp2.c's presenter figures, once it has run
void (*latewarp2_shot)(const char *name);
qboolean latewarp2_active;
static void LW_Shot_f(void)
{	//Patch 1928: what the presenter shows, warp included (screenshot reads the main thread's frame, before any warp)
	char name[MAX_QPATH];
	if (!latewarp2_shot)
	{
		Con_Printf("r_latewarp_shot: only while r_latewarp 2 runs (see r_latewarp_stats)\n");
		return;
	}
	if (Cmd_Argc() > 1)
		Q_snprintfz(name, sizeof(name), "%s", Cmd_Argv(1));
	else
		Q_snprintfz(name, sizeof(name), "screenshots/latewarp2_%u.png", (unsigned int)(Sys_DoubleTime()*1000));
	latewarp2_shot(name);
}
static cvar_t r_latewarp_pos = CVARFD("r_latewarp_pos", "0", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1937, experimental: r_latewarp 2 also moves the picture with you between frames -- each frame is lifted into "
	"3D by its depth and drawn again from where your velocity has carried the eye since the frame began. Edges the frame never "
	"saw stretch. The viewmodel and HUD stay put.");
static cvar_t r_latewarp_posmax = CVARFD("r_latewarp_posmax", "64", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1937: the farthest r_latewarp_pos carries the eye past the frame it shows, in units (a hitch stops there).");
static cvar_t r_latewarp_posgrid = CVARFD("r_latewarp_posgrid", "8", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"FTESurf Patch 1937: r_latewarp_pos's mesh, one vertex every this many pixels (2-32; smaller follows edges closer and costs more).");
static cvar_t r_latewarp_debugmove = CVARFD("r_latewarp_debugmove", "", CVAR_NOTFROMSERVER,
	"FTESurf Patch 1937, for tests: \"x y z\" world units; r_latewarp_pos shows every frame from that far past where it was "
	"drawn instead of extrapolating, so a shot can be compared with a frame drawn from there (setpos).");
static cvar_t r_latewarp_debugturn = CVARFD("r_latewarp_debugturn", "", CVAR_NOTFROMSERVER,
	"FTESurf Patch 1914, for tests: \"yaw pitch\" in degrees added to every frame that may warp, so a rig with no mouse can see the warp act. Empty: none.");

void (*latewarp_pumpinput)(void);
extern unsigned int r2d_be_flags;
#define LW_CVARGROUP "Graphical Nicaties"	//renderer.c's GRAPHICALNICETIES

#define LW_GX 32	//the warp mesh: a homography is smooth, so 32x18 affine cells stay well under a pixel from exact
#define LW_GY 18
#define LW_NV ((LW_GX+1)*(LW_GY+1))
static vecV_t	lw_xyz[LW_NV];
static vec2_t	lw_st[LW_NV];
static vec2_t	lw_lmst[LW_NV];
static avec4_t	lw_rgba[LW_NV];
static index_t	lw_idx[LW_GX*LW_GY*6];
static mesh_t	lw_mesh;

static struct
{
	qboolean capturing;		//this frame draws "the window" into the backend's HUD layer
	qboolean scenedrawn;	//and its qualifying view went to the scene target
	latewarp_why_t why;		//this frame's outcome
	float proj[16];			//the captured view, as it was drawn
	float view[16];
	vec3_t angles;
	vec3_t origin;			//Patch 1937: the eye it was drawn from
	vrect_t vrect;
	double tbegin;			//when this frame's capture began (after its input was drained)
	double tpeek;			//when the composite read the mouse
	double tlastswap;		//the previous capturing frame's swap (Wayland reads input only there)
} lw;

static struct
{
	double since;
	unsigned int frames, why[LW_NUMWHY];
	unsigned int turned, clamped, events, pumpedframes;
	double sumdeg, maxdeg;
	double sumus, maxus;	//the composite's mouse read to the swap call
	unsigned int timed;
	double sumbegin, sumswap;	//how much newer the warp's mouse read is than the frame's own (lower bounds)
	unsigned int ages, swapages;
} lwstats;

static const char *lw_whynames[LW_NUMWHY] =
{
	"warped", "off", "unsupported", "not playing", "run recording", "journal open", "capture/vr/stereo/split/brighten",
	"no qualifying view", "projection", "angles not the player's", "mouse not turning the view", "server cheats off (r_latewarp 2)"
};

/*WorldofSurf's STAT_FS_TIMERFLAGS (57) and its TF_RECORDING bit (2), from sh_defs.qc. The server sets it for every
  recorded run -- lobby, local, a Multi-Session resume, a retry or rewind -- and Rec_ViewFrame opens and closes the .view
  on exactly this edge, in the same frame this reads it; the input journal follows a frame later (and IN_JournalRecording
  covers that tail). The .view states the angle each frame was drawn at, so no warped frame may fall inside it.
  The journal opens and closes by localcmd, so it changes in Cbuf_Execute a frame after the stat, before that frame's
  IN_Commands drain and drawing: every frame whose drain the journal records was already refused here (by the stat, or
  by IN_JournalRecording), so the late read -- which only a capturing frame makes -- never feeds a journalled drain.*/
static qboolean LW_RunRecording(void)
{
	return ((int)cl.playerview[0].statsf[57] & 2) != 0;
}

static latewarp_why_t LW_FrameGate(qboolean supported)
{
	extern cvar_t gl_screenangle;
	qboolean R2D_BrightenScreenActive(void);
	if (!r_latewarp.ival)
		return LW_OFF;
	if (!supported)
		return LW_UNSUPPORTED;
	if (cls.state != ca_active || cls.demoplayback || !cl.worldmodel || cl.intermissionmode != IM_NONE ||
		!r_worldentity.model || r_worldentity.model->loadstate != MLS_LOADED)
		return LW_NOTPLAYING;
	if (LW_RunRecording())
		return LW_RECORDING;
	if (IN_JournalRecording())
		return LW_JOURNAL;
	if (Media_Capturing() || vid.framebuffer || vrui.enabled || cl.splitclients > 1 || gl_screenangle.value ||
		R2D_BrightenScreenActive())
		return LW_CAPTURE;
	return LW_WARPED;
}

qboolean LateWarp_FrameBegin(qboolean supported)
{
	lw.capturing = false;
	lw.scenedrawn = false;
	lw.why = LW_FrameGate(supported);
	if (lw.why != LW_WARPED)
	{
		if (lw.why != LW_OFF)
		{
			lwstats.frames++;
			lwstats.why[lw.why]++;
		}
		return false;
	}
	lw.capturing = true;
	lw.tbegin = Sys_DoubleTime();
	return true;
}

qboolean LateWarp_Capturing(void)
{
	return lw.capturing;
}

static latewarp_why_t LW_PlayersAngles(const vec3_t drawn);
const char *LateWarp_WhyName(latewarp_why_t why)
{
	return (why >= 0 && why < LW_NUMWHY) ? lw_whynames[why] : "?";
}
/*FTESurf Patch 1928: may r_latewarp 2's presenter run this refresh? P1914's gates plus the SERVER's cheat flag (the one
  every cheat-only cvar reads, set from serverinfo *cheats or a single-player game), never in a demo or spectating.*/
latewarp_why_t LateWarp2_Gate(qboolean supported)
{
	latewarp_why_t why;
	if (r_latewarp.ival != 2)
		return LW_OFF;
	why = LW_FrameGate(supported);
	if (why != LW_WARPED)
		return why;
	if (!cls.allow_cheats || cls.demoplayback || cl.playerview[0].spectator)
		return LW_NOCHEATS;
	return LW_WARPED;
}
int LateWarp2_SwapInterval(void)
{
	return r_latewarp_vsync.ival;
}
int LateWarp2_PosGrid(void)
{
	return bound(2, r_latewarp_posgrid.ival, 32);
}
/*What the presenter needs of this frame, taken on the main thread before the swap. The angles here are the SIMULATED ones
  the frame was drawn at; the presenter's display angles are never written back anywhere.*/
void LateWarp_Snapshot(latewarp_snap_t *snap)
{
	playerview_t *pv = &cl.playerview[0];
	memset(snap, 0, sizeof(*snap));
	snap->scene = lw.capturing && lw.scenedrawn;
	snap->maxdeg = bound(0, r_latewarp_max.value, 30);
	snap->spin = r_latewarp_debugspin.value;
	snap->viewmodel = !!r_latewarp_viewmodel.ival;
	snap->pos = !!r_latewarp_pos.ival;	//Patch 1937
	snap->posmax = bound(0, r_latewarp_posmax.value, 1024);
	snap->posgrid = bound(2, r_latewarp_posgrid.ival, 32);
	VectorClear(snap->debugmove);
	if (*r_latewarp_debugmove.string)
		sscanf(r_latewarp_debugmove.string, "%f %f %f", &snap->debugmove[0], &snap->debugmove[1], &snap->debugmove[2]);
	if (!snap->scene)
		return;
	memcpy(snap->proj, lw.proj, sizeof(snap->proj));
	memcpy(snap->view, lw.view, sizeof(snap->view));
	VectorCopy(lw.angles, snap->angles);
	snap->vrect = lw.vrect;
	VectorCopy(lw.origin, snap->origin);	//Patch 1937: where it was drawn from, and how fast the player was moving
	VectorCopy(pv->simvel, snap->velocity);
	snap->viewpitch = pv->viewangles[PITCH];
	snap->minpitch = cl.minpitch;
	snap->maxpitch = cl.maxpitch;
	snap->warp = !LW_RunRecording() && !IN_JournalRecording() && LW_PlayersAngles(lw.angles) == LW_WARPED &&
		LateWarp_ViewCheck(lw.view, lw.angles) && IN_LateWarp_LookScale(0, &snap->yawpercount, &snap->pitchpercount);
}
//(P1914 review) a frame that never reached its composite (an error out of it): forget it
void LateWarp_FrameAbort(void)
{
	lw.capturing = false;
	lw.scenedrawn = false;
}
qboolean LateWarp_SceneDrawn(void)
{
	return lw.capturing && lw.scenedrawn;
}

//the top of a 3D view: is this the frame's main view, which goes to the scene target?
qboolean LateWarp_ViewQualifies(void)
{
	extern cvar_t r_projection;
	if (!lw.capturing || lw.scenedrawn)
		return false;
	if (*r_refdef.rt_destcolour[0].texname || *r_refdef.rt_depth.texname || (r_refdef.flags & RDF_NOWORLDMODEL))
		return false;	//a render-target view (CSQC's previews) or no world
	if (r_refdef.stereomethod != STEREO_OFF || !r_refdef.useperspective || r_projection.ival)
		return false;
	if (r_refdef.playerview != &cl.playerview[0])
		return false;
	if (fabs(r_refdef.vrect.x) > 0.5 || fabs(r_refdef.vrect.y) > 0.5 ||
		fabs(r_refdef.vrect.width - vid.width) > 0.5 || fabs(r_refdef.vrect.height - vid.height) > 0.5)
		return false;	//a smaller view (viewsize) would need its own edge clamp
	return true;
}

//the main view's scene is drawn: keep the camera it was drawn with
void LateWarp_ViewDrawn(void)
{
	if (!lw.capturing)
		return;
	lw.scenedrawn = true;
	memcpy(lw.proj, r_refdef.m_projection_std, sizeof(lw.proj));
	memcpy(lw.view, r_refdef.m_view, sizeof(lw.view));
	VectorCopy(r_refdef.viewangles, lw.angles);
	VectorCopy(r_refdef.vieworg, lw.origin);	//Patch 1937
	lw.vrect = r_refdef.vrect;
}

static float LW_AngleDiff(float a, float b)
{
	float d = fmod(a - b, 360.f);
	if (d > 180)
		d -= 360;
	else if (d < -180)
		d += 360;
	return d;
}
//rows x, y, w of clip = M * (d, 0): where a DIRECTION lands, which no translation moves
static void LW_DirRows(const float *m, float *a)
{
	a[0] = m[0];	a[1] = m[4];	a[2] = m[8];
	a[3] = m[1];	a[4] = m[5];	a[5] = m[9];
	a[6] = m[3];	a[7] = m[7];	a[8] = m[11];
}
static qboolean LW_Invert3(const float *m, float *o)
{
	double det =	m[0]*(m[4]*m[8] - m[5]*m[7]) -
					m[1]*(m[3]*m[8] - m[5]*m[6]) +
					m[2]*(m[3]*m[7] - m[4]*m[6]);
	if (fabs(det) < 1e-12)
		return false;
	det = 1.0 / det;
	o[0] = (m[4]*m[8] - m[5]*m[7]) * det;
	o[1] = (m[2]*m[7] - m[1]*m[8]) * det;
	o[2] = (m[1]*m[5] - m[2]*m[4]) * det;
	o[3] = (m[5]*m[6] - m[3]*m[8]) * det;
	o[4] = (m[0]*m[8] - m[2]*m[6]) * det;
	o[5] = (m[2]*m[3] - m[0]*m[5]) * det;
	o[6] = (m[3]*m[7] - m[4]*m[6]) * det;
	o[7] = (m[1]*m[6] - m[0]*m[7]) * det;
	o[8] = (m[0]*m[4] - m[1]*m[3]) * det;
	return true;
}
static void LW_Mul3(const float *a, const float *b, float *o)
{
	int r, c;
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			o[r*3+c] = a[r*3+0]*b[0*3+c] + a[r*3+1]*b[1*3+c] + a[r*3+2]*b[2*3+c];
}

/*The angles drawn are the player's own, turned the plain way CL_ClampPitch turns them; main thread.*/
static latewarp_why_t LW_PlayersAngles(const vec3_t drawn)
{
	playerview_t *pv = &cl.playerview[0];
	if (pv->spectator || pv->viewentity != pv->playernum+1 || pv->pmovetype == PM_6DOF || pv->viewangles[ROLL] ||
		((pv->gravitydir[0] || pv->gravitydir[1] || pv->gravitydir[2]) && pv->gravitydir[2] != -1))
		return LW_ANGLES;
	if (fabs(LW_AngleDiff(drawn[PITCH], pv->viewangles[PITCH])) > 0.05f ||
		fabs(LW_AngleDiff(drawn[YAW], pv->viewangles[YAW])) > 0.05f)
		return LW_ANGLES;	//QC drew other angles (a saveloc lock, a scripted view)
	return LW_WARPED;
}
//the view matrix is the plain camera of those angles (pure)
qboolean LateWarp_ViewCheck(const float *view, const vec3_t angles)
{
	static const int rot[9] = {0,1,2, 4,5,6, 8,9,10};
	vec3_t f, r, u;
	float v0[16];
	int i;
	AngleVectors(angles, f, r, u);
	Matrix4x4_CM_ModelViewMatrixFromAxis(v0, f, r, u, vec3_origin);
	for (i = 0; i < 9; i++)
		if (fabs(v0[rot[i]] - view[rot[i]]) > 1e-3f)
			return false;
	return true;
}
/*H for the drawn camera (proj, view, angles) turned by dpitch/dyaw; pure, so r_latewarp 2's presenter thread calls it too.
  False (H identity) if the matrices cannot be inverted.*/
qboolean LateWarp_Homography(const float *proj, const float *view, const vec3_t angles, float dpitch, float dyaw, float *H)
{
	vec3_t a1, f, r, u;
	float v0[16], v1[16], m0[16], m1[16], A0[9], A1[9], A1i[9];
	H[0] = 1; H[1] = 0; H[2] = 0;
	H[3] = 0; H[4] = 1; H[5] = 0;
	H[6] = 0; H[7] = 0; H[8] = 1;
	VectorSet(a1, angles[PITCH] + dpitch, angles[YAW] + dyaw, angles[ROLL]);
	AngleVectors(a1, f, r, u);
	Matrix4x4_CM_ModelViewMatrixFromAxis(v1, f, r, u, vec3_origin);
	memcpy(v0, view, sizeof(v0));
	v0[12] = v0[13] = v0[14] = 0;
	Matrix4_Multiply(proj, v0, m0);
	Matrix4_Multiply(proj, v1, m1);
	LW_DirRows(m0, A0);
	LW_DirRows(m1, A1);
	if (!LW_Invert3(A1, A1i))
		return false;
	LW_Mul3(A0, A1i, H);
	return true;
}

/*FTESurf Patch 1937: the full reprojection M = P V1 (P V0)^-1 for clip-space points of the drawn picture (x, y, depth*2-1, 1):
  V0 the camera at (angles, origin), V1 turned by dpitch/dyaw and moved to neworigin. Both views come from the same
  construction, so M is exactly the identity when nothing moved. Pure (the presenter thread calls it).*/
qboolean LateWarp_Reprojection(const float *proj, const vec3_t angles, const vec3_t origin, float dpitch, float dyaw,
	const vec3_t neworigin, float *M)
{
	vec3_t a1, f, r, u;
	float v0[16], v1[16], m0[16], m0i[16], m1[16];
	AngleVectors(angles, f, r, u);
	Matrix4x4_CM_ModelViewMatrixFromAxis(v0, f, r, u, origin);
	VectorSet(a1, angles[PITCH] + dpitch, angles[YAW] + dyaw, angles[ROLL]);
	AngleVectors(a1, f, r, u);
	Matrix4x4_CM_ModelViewMatrixFromAxis(v1, f, r, u, neworigin);
	Matrix4_Multiply(proj, v0, m0);
	Matrix4_Multiply(proj, v1, m1);
	if (!Matrix4_Invert(m0, m0i))
		return false;
	Matrix4_Multiply(m1, m0i, M);
	return true;
}

/*The homography H: for an output pixel at view NDC (x, y), the drawn picture holds what it shows at H*(x, y, 1) after the
  divide. A pure rotation of the camera moves every depth alike, so this is exact: M0 = P*V0 and M1 = P*V1 restricted to
  directions (w = 0, no translation), H = M0 * inverse(M1).*/
static latewarp_why_t LW_ComputeWarp(float *H)
{
	playerview_t *pv = &cl.playerview[0];
	float dpitch = 0, dyaw = 0, mag, maxdeg, np;
	int events = 0;
	latewarp_why_t why;

	H[0] = 1; H[1] = 0; H[2] = 0;
	H[3] = 0; H[4] = 1; H[5] = 0;
	H[6] = 0; H[7] = 0; H[8] = 1;

	//the edge again: a stat or a journal that came on during this frame wins
	if (LW_RunRecording())
		return LW_RECORDING;
	if (IN_JournalRecording())
		return LW_JOURNAL;
	why = LW_PlayersAngles(lw.angles);
	if (why != LW_WARPED)
		return why;
	if (!LateWarp_ViewCheck(lw.view, lw.angles))
		return LW_PROJECTION;

	if (Key_Dest_Has(~kdm_game) || Key_MouseShouldBeFree())
		return LW_INPUTFREE;	//(P1914 review) the cheap answers first: no window-system read with a menu or console up
	if (latewarp_pumpinput)
		latewarp_pumpinput();
	why = IN_LateWarp_PendingLook(0, &dpitch, &dyaw, &events);
	if (why != LW_WARPED)
		return why;
	if (*r_latewarp_debugturn.string)
	{
		float t[2] = {0, 0};
		sscanf(r_latewarp_debugturn.string, "%f %f", &t[0], &t[1]);
		dyaw += t[0];
		dpitch += t[1];
	}
	if (events)
	{
		lwstats.pumpedframes++;
		lwstats.events += events;
	}

	np = bound(cl.minpitch, pv->viewangles[PITCH] + dpitch, cl.maxpitch);	//CL_ClampPitch's clamp
	dpitch = np - pv->viewangles[PITCH];
	mag = sqrt(dpitch*dpitch + dyaw*dyaw);
	if (!mag)
		return LW_WARPED;	//nothing pending: identity
	maxdeg = bound(0, r_latewarp_max.value, 30);
	if (mag > maxdeg)
	{
		if (!maxdeg)
			return LW_WARPED;
		dpitch *= maxdeg / mag;
		dyaw *= maxdeg / mag;
		lwstats.clamped++;
		mag = maxdeg;
	}
	if (!LateWarp_Homography(lw.proj, lw.view, lw.angles, dpitch, dyaw, H))
		return LW_PROJECTION;

	lwstats.turned++;
	lwstats.sumdeg += mag;
	if (mag > lwstats.maxdeg)
		lwstats.maxdeg = mag;
	return LW_WARPED;
}

static void LW_BuildMesh(const float *H, qboolean flipt)
{
	int i, j, v;
	const vrect_t *vr = &lw.vrect;
	float W = vid.width, Hh = vid.height;
	index_t *idx = lw_idx;

	for (j = 0, v = 0; j <= LW_GY; j++)
	{
		for (i = 0; i <= LW_GX; i++, v++)
		{
			float nx = 2.f*i/LW_GX - 1, ny = 1 - 2.f*j/LW_GY;
			float x = vr->x + vr->width*i/LW_GX, y = vr->y + vr->height*j/LW_GY;
			float sx = nx, sy = ny, px, py;
			if (H)
			{
				float hx = H[0]*nx + H[1]*ny + H[2];
				float hy = H[3]*nx + H[4]*ny + H[5];
				float hz = H[6]*nx + H[7]*ny + H[8];
				if (hz < 1e-3f)
					hz = 1e-3f;	//behind the drawn camera: only past r_latewarp_max's 30 at extreme fovs; the clamp below holds it
				sx = bound(-3, hx / hz, 3);
				sy = bound(-3, hy / hz, 3);
			}
			px = vr->x + (sx + 1) * 0.5f * vr->width;
			py = vr->y + (1 - sy) * 0.5f * vr->height;
			Vector4Set(lw_xyz[v], x, y, 0, 1);
			lw_st[v][0] = px / W;
			lw_st[v][1] = flipt ? 1 - py / Hh : py / Hh;
			lw_lmst[v][0] = x / W;
			lw_lmst[v][1] = flipt ? 1 - y / Hh : y / Hh;
			Vector4Set(lw_rgba[v], 1, 1, 1, 1);
		}
	}
	for (j = 0; j < LW_GY; j++)
	{
		for (i = 0; i < LW_GX; i++)
		{
			index_t a = j*(LW_GX+1) + i, b = a + 1, c = a + (LW_GX+1), d = c + 1;
			*idx++ = a; *idx++ = b; *idx++ = d;
			*idx++ = a; *idx++ = d; *idx++ = c;
		}
	}
	memset(&lw_mesh, 0, sizeof(lw_mesh));
	lw_mesh.numvertexes = LW_NV;
	lw_mesh.numindexes = idx - lw_idx;
	lw_mesh.xyz_array = lw_xyz;
	lw_mesh.st_array = lw_st;
	lw_mesh.lmst_array[0] = lw_lmst;
	lw_mesh.colors4f_array[0] = lw_rgba;
	lw_mesh.indexes = lw_idx;
}

/*The composite, on the real window in 2D with its colour cleared: the scene, warped (or not), then the HUD layer over it
  as premultiplied coverage. A frame whose main view did not qualify drew everything into the HUD layer, which then lands
  on the cleared window unchanged.*/
void LateWarp_DrawComposite(texid_t scene, texid_t scenedepth, texid_t hud, qboolean flipt)
{
	shader_t *s;
	float H[9];
	if (!lw.capturing)
		return;

	lw.tpeek = Sys_DoubleTime();
	if (lw.scenedrawn && TEXVALID(scene))
	{
		extern texid_t r_whiteimage;	//gl_shader.c: depth 1 everywhere, so nothing reads as the viewmodel
		qboolean depth = TEXVALID(scenedepth) && r_latewarp_viewmodel.ival;
		lw.why = LW_ComputeWarp(H);
		LW_BuildMesh((lw.why == LW_WARPED) ? H : NULL, flipt);
		s = R_RegisterShader("latewarp_scene", SUF_NONE,
				"{\n"
					"program latewarp\n"
					"{\n"
						"map $diffuse\n"
						"nodepthtest\n"
					"}\n"
				"}\n");
		if (s && s->defaulttextures)
		{
			s->defaulttextures->base = scene;
			s->defaulttextures->fullbright = depth ? scenedepth : r_whiteimage;
			if (R2D_Flush)
				R2D_Flush();
			BE_DrawMesh_Single(s, &lw_mesh, NULL, r2d_be_flags);
		}
	}
	else if (lw.why == LW_WARPED)
		lw.why = LW_NOVIEW;

	if (TEXVALID(hud))
	{
		s = R_RegisterShader("latewarp_hud", SUF_NONE,
				"{\n"
					"program default2d\n"
					"{\n"
						"map $diffuse\n"
						"blendfunc gl_one gl_one_minus_src_alpha\n"
						"nodepthtest\n"
					"}\n"
				"}\n");
		if (s && s->defaulttextures)
		{
			s->defaulttextures->base = hud;
			R2D_ImageColours(1, 1, 1, 1);
			R2D_Image(0, 0, vid.width, vid.height, 0, flipt ? 1 : 0, 1, flipt ? 0 : 1, s);
		}
	}
	if (R2D_Flush)
		R2D_Flush();
}

//just before the swap
void LateWarp_FrameEnd(void)
{
	if (!lw.capturing)
		return;
	lw.capturing = false;
	lwstats.frames++;
	lwstats.why[lw.why]++;
	if (lw.why == LW_WARPED)
	{
		double now = Sys_DoubleTime(), us = (now - lw.tpeek) * 1e6;
		lwstats.timed++;
		lwstats.sumus += us;
		if (us > lwstats.maxus)
			lwstats.maxus = us;
		lwstats.ages++;
		lwstats.sumbegin += lw.tpeek - lw.tbegin;
		if (lw.tlastswap > 0 && lw.tpeek - lw.tlastswap < 0.25)
		{
			lwstats.swapages++;
			lwstats.sumswap += lw.tpeek - lw.tlastswap;
		}
		lw.tlastswap = now;
	}
	else
		lw.tlastswap = 0;
}

static void LW_Stats_f(void)
{
	int i;
	double secs = Sys_DoubleTime() - lwstats.since;
	if (!strcmp(Cmd_Argv(1), "reset"))
	{
		memset(&lwstats, 0, sizeof(lwstats));
		lwstats.since = Sys_DoubleTime();
		Con_Printf("r_latewarp_stats: reset\n");
		return;
	}
	Con_Printf("r_latewarp %s: %u frames in %.1f s\n", r_latewarp.ival ? "on" : "off", lwstats.frames, secs);
	for (i = 0; i < LW_NUMWHY; i++)
		if (lwstats.why[i])
			Con_Printf("  %-34s %u\n", lw_whynames[i], lwstats.why[i]);
	Con_Printf("  turned %u (clamped %u): mean %.3f deg, max %.3f deg\n", lwstats.turned, lwstats.clamped,
		lwstats.turned ? lwstats.sumdeg / lwstats.turned : 0, lwstats.maxdeg);
	Con_Printf("  late input found on %u frames, %u events\n", lwstats.pumpedframes, lwstats.events);
	Con_Printf("  mouse read to swap: mean %.0f us, max %.0f us\n", lwstats.timed ? lwstats.sumus / lwstats.timed : 0, lwstats.maxus);
	Con_Printf("  mouse read newer than the frame's own by at least: %.2f ms since the frame began, %.2f ms since the previous swap\n",
		lwstats.ages ? 1000 * lwstats.sumbegin / lwstats.ages : 0, lwstats.swapages ? 1000 * lwstats.sumswap / lwstats.swapages : 0);
	Con_Printf("  pump: %s\n", latewarp_pumpinput ? "yes" : "none (this video driver: only input already queued)");
	if (latewarp2_stats)
		latewarp2_stats();	//Patch 1928
}

void LateWarp_Init(void)
{
	Cvar_Register(&r_latewarp, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_max, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_viewmodel, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_debugturn, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_debugspin, LW_CVARGROUP);	//Patch 1928
	Cvar_Register(&r_latewarp_vsync, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_pos, LW_CVARGROUP);	//Patch 1937
	Cvar_Register(&r_latewarp_posmax, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_posgrid, LW_CVARGROUP);
	Cvar_Register(&r_latewarp_debugmove, LW_CVARGROUP);
	Cmd_AddCommandD("r_latewarp_shot", LW_Shot_f, "FTESurf Patch 1928: save the next picture r_latewarp 2's presenter shows, warp included, to the named file (default screenshots/latewarp2_<ms>.png).");
	Cmd_AddCommandD("r_latewarp_stats", LW_Stats_f, "FTESurf Patch 1914: what r_latewarp did since the last reset: frames warped, why it stood aside, how far it turned, how long from the mouse read to the swap. \"reset\" starts again.");
	lwstats.since = Sys_DoubleTime();
}
#endif
