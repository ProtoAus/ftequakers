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
// r_main.c

#include "quakedef.h"

#ifdef GLQUAKE
#include "glquake.h"
#include "gl_draw.h"
#include "r_latewarp.h"	//FTESurf Patch 1914
#include "renderque.h"
#include "shader.h"
#include "vr.h"

void R_RenderBrushPoly (msurface_t *fa);

#define PROJECTION_DISTANCE			200
#define MAX_STENCIL_ENTS			128

extern int		gl_stencilbits;

//mplane_t	frustum[4];

//
// view origin
//
//vec3_t	vup;
//vec3_t	vpn;
//vec3_t	vright;
//vec3_t	r_origin;

extern cvar_t	gl_part_flame;
extern cvar_t	r_wireframe, r_wireframe_smooth;
extern cvar_t	r_portalmaxviews, r_portaldebug;	//FTESurf Patch 206
extern cvar_t	r_portalscissor;					//FTESurf Patch 208
extern cvar_t	r_outline;

cvar_t	gl_affinemodels = CVARFD("gl_affinemodels","0", CVAR_ARCHIVE, "Use affine texture sampling for models. This replicates software rendering's distortions.");
cvar_t	gl_finish = CVAR("gl_finish","0");
cvar_t	gl_dither = CVAR("gl_dither", "1");
extern cvar_t	r_stereo_separation;
extern cvar_t	r_stereo_convergence;
extern cvar_t	r_stereo_method;
extern cvar_t	r_postprocshader, r_fxaa, r_graphics;
extern cvar_t	r_scenedepth, r_scenedepth_drawn;	//FTESurf Patch 1230
static void R_SceneDepthDrawn(int v)
{	//only on change: this runs every screen view
	if (r_scenedepth_drawn.ival != v)
		Cvar_ForceSetValue(&r_scenedepth_drawn, v);
}
extern cvar_t	r_colourcorrection;	//FTESurf Patch 288
extern cvar_t	r_postprocess;		//FTESurf Patch 1459
extern cvar_t	r_underwateroverlay;	//FTESurf Patch 1013
static qboolean r_uwnowarp;	// Suppress the legacy underwater projection warp.
static shader_t *cc_warned;			//Patch 290: last grade shader we complained about
extern cvar_t	r_hdr_framebuffer;
extern cvar_t	r_exposure, r_autoexposure_sky, r_autoexposure_current, r_autoexposure, r_autoexposure_min, r_autoexposure_max, r_autoexposure_rate, r_autoexposure_target, r_autoexposure_bright, r_autoexposure_minavg, r_autoexposure_hdrsat;	//FTESurf Patch 1764/1775
extern cvar_t	r_dither;	//FTESurf Patch 1785

extern cvar_t	gl_screenangle;

extern cvar_t	gl_mindist;
extern cvar_t	vid_srgb;

extern cvar_t	ffov;

extern cvar_t	gl_motionblur;
extern cvar_t	gl_motionblurscale;

extern cvar_t r_tessellation;
extern cvar_t gl_ati_truform_type;
extern cvar_t r_tessellation_level;

extern cvar_t r_portaldrawplanes;
extern cvar_t r_portalonly;
extern cvar_t r_portalareas;	//FTESurf Patch 287

extern	cvar_t	scr_fov;

static shader_t *scenepp_rescaled;
static shader_t *scenepp_antialias;
static shader_t *scenepp_waterwarp;
static shader_t *scenepp_gamma;

// post processing stuff
static texid_t sceneblur_texture;
static texid_t scenepp_texture_warp;
static texid_t scenepp_texture_edge;

texid_t scenepp_postproc_cube;
static int scenepp_postproc_cube_size;

static fbostate_t fbo_vr;
static fbostate_t fbo_gameview;
static fbostate_t fbo_lwhud, fbo_lwscene;	//FTESurf Patch 1914: r_latewarp's HUD layer and scene target
void GL_LateWarp2_Shutdown(void);	//FTESurf Patch 1928: gl_latewarp2.c
static fbostate_t fbo_postproc;
static fbostate_t fbo_postproc_cube;

// KrimZon - init post processing - called in GL_CheckExtensions, when they're called
// I put it here so that only this file need be changed when messing with the post
// processing shaders
/*FTESurf Patch 2183: temporal anti-aliasing, r_taa (OpenGL).

  Each frame the main view's projection is offset by a sub-pixel amount (an 8-step Halton pattern), and a pass right after
  the scene resolve blends the new frame into the previous output (two RGBA16F targets, alternated). The previous output is
  found per pixel by reprojecting its depth with last frame's camera (one matrix: this frame's UNJITTERED clip space to
  last frame's, built in double from the two cameras), and it is clipped to this frame's colours around the pixel
  (variance clipping in YCoCg) so moving and uncovered things do not ghost. The viewmodel (window depth under
  R_ViewmodelDepthLimit, Patch 2278) reprojects with no motion: it moves with the camera. A teleport (r_taa_reset), a map, a
  size change or a frame without the pass starts the blend again. Only the first world view of a frame; render-target views,
  stereo and r_renderscale views draw as before, and so does any view but r_latewarp's main one in a frame it captures
  (Patch 2278: mode 1 too; Patch 2237 had mode 2). Replaces FXAA while on. r_taa_stats says what it did.*/
extern cvar_t r_taa, r_taa_blend, r_taa_jitter, r_taa_reset, r_taa_motion;
float r_taa_reproj[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};	//SP_M_TAAREPROJ
float r_taa_params[4];											//SP_E_TAAPARAMS
float r_taa_reprojfar[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};	//SP_M_TAAREPROJFAR
static struct
{
	qboolean jitter;			//the view being set up takes the offset (R_SetupGL)
	float jx, jy;				//this frame's offset, in clip units
	double curpv[16];			//this view's unjittered projection * view
	double curpvfar[16];		//and with the view's translation removed: a point infinitely far away
	float fardepth;				//window depth 1024 units ahead (the far answer is tried beyond it)
	float vmdepth;				//Patch 2278: R_ViewmodelDepthLimit of this view
	double prevpvfar[16];
	qboolean curpvset;
	double prevpv[16];			//last frame's
	vec3_t prevorg;
	quint64_t view_frame;		// first eligible view claimed this screen update
	quint64_t history_frame;	// last screen update that wrote history
	quint64_t map_serial;
	int w, h;
	const model_t *world;
	qboolean lw2view;
	qboolean valid;
	unsigned int seq, parity;
	fbostate_t fbo;
	shader_t *shader[2];		//writes target N, reads the other as its history
} taa;
/*FTESurf Patch 2278: r_taa_stats -- whether the pass runs and keeps its history, since the last call*/
enum {TAAR_FIRST, TAAR_SIZE, TAAR_MAP, TAAR_GAP, TAAR_LW2, TAAR_JUMP, TAAR_MATRIX, TAAR_NUM};
static const char *taa_resetnames[TAAR_NUM] = {"first frame", "size change", "map (re)load", "a frame without the pass",
	"r_latewarp 2 switched", "camera jump (r_taa_reset)", "camera matrix"};
static struct
{
	double since;
	quint64_t frame;			//the screen update last counted
	unsigned int frames;		//screen updates with a world view while r_taa was on
	quint64_t passframe;		//the screen update that last had a pass
	unsigned int passframes;	//screen updates with a pass (frames - passframes had none)
	unsigned int passes, blended, resets[TAAR_NUM];
	const char *skipwhy;		//the last reason a world view had no pass
	unsigned int lw1, lw2;		//passes in frames r_latewarp captured, by mode
} taastats;
static void R_TAA_Stats_f(void)
{
	double secs = realtime - taastats.since;
	int i;
	Con_Printf("r_taa %s over %.1f s: %u frames with a world view, %u passes (%u kept history, %u started again)\n",
		r_taa.ival ? "on" : "off", secs, taastats.frames, taastats.passes, taastats.blended,
		taastats.passes - taastats.blended);
	for (i = 0; i < TAAR_NUM; i++)
		if (taastats.resets[i])
			Con_Printf("  started again: %u %s\n", taastats.resets[i], taa_resetnames[i]);
	if (taastats.frames > taastats.passframes)
		Con_Printf("  no pass in %u frames, last because: %s\n", taastats.frames - taastats.passframes,
			taastats.skipwhy ? taastats.skipwhy : "?");
	if (taastats.lw1 || taastats.lw2)
		Con_Printf("  in r_latewarp frames: %u mode 1, %u mode 2\n", taastats.lw1, taastats.lw2);
	memset(&taastats, 0, sizeof(taastats));
	taastats.since = realtime;
}
void R_TAA_Init(void)	//renderer.c
{
	Cmd_AddCommandD("r_taa_stats", R_TAA_Stats_f, "Debug: print anti-aliasing statistics since the last call.");
	taastats.since = realtime;
}
static void R_TAA_MatMul(const double *a, const double *b, double *out)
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
static qboolean R_TAA_MatInvert(const double *m, double *out)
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
static float R_TAA_Halton(unsigned int i, unsigned int base)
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
//R_SetupGL, the main view: keep the unjittered camera for the reprojection, then offset the projection
static void R_TAA_SetupView(void)
{
	double p[16], v[16];
	int i;
	for (i = 0; i < 16; i++)
	{
		p[i] = r_refdef.m_projection_std[i];
		v[i] = r_refdef.m_view[i];
	}
	R_TAA_MatMul(p, v, taa.curpv);
	{	//the window depth of a point 1024 units ahead, by this projection
		double cz = p[10] * -1024.0 + p[14], cw = p[11] * -1024.0 + p[15];
		taa.fardepth = (cw > 0) ? 0.5 * (cz / cw) + 0.5 : 2;
	}
	v[12] = v[13] = v[14] = 0;
	R_TAA_MatMul(p, v, taa.curpvfar);
	taa.vmdepth = R_ViewmodelDepthLimit(r_refdef.m_projection_view);	//Patch 2278: the jitter below leaves its depth
	taa.curpvset = true;
	//column 2 rows 0/1: a constant clip-space shift (sign does not matter for a symmetric pattern)
	r_refdef.m_projection_std[8] += taa.jx;
	r_refdef.m_projection_std[9] += taa.jy;
	r_refdef.m_projection_view[8] += taa.jx;
	r_refdef.m_projection_view[9] += taa.jy;
}
static shader_t *R_TAA_Shader(unsigned int parity)
{
	if (!taa.shader[parity])
		taa.shader[parity] = R_RegisterShader(parity ? "fte_taa1" : "fte_taa0", SUF_NONE, va(
			"{\n"
				"program ftesurf_taa\n"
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
			"}\n", !parity));
	return taa.shader[parity];
}
//the pass: right after the scene resolve, before any other post-processing. Returns the blended frame (an RGBA16F target).
static texid_t R_TAA_Pass(texid_t sourcetex, texid_t sourcedepth, qboolean lw2view)
{
	unsigned int w = sourcetex->width, h = sourcetex->height, parity = taa.parity & 1;
	shader_t *sh;
	texid_t out;
	vec3_t moved;
	qboolean reset;
	double inv[16], r[16];
	int i, oldfbo, why;
	if (!taa.curpvset)
	{
		taastats.skipwhy = "no camera for the offset (the view was not set up as a plain camera)";
		return sourcetex;
	}
	//both targets first: the shader maps the other one by name
	R2D_RT_Configure(parity ? "rt/$taa0" : "rt/$taa1", w, h, PTI_RGBA16F, RT_IMAGEFLAGS);
	out = R2D_RT_Configure(parity ? "rt/$taa1" : "rt/$taa0", w, h, PTI_RGBA16F, RT_IMAGEFLAGS);
	sh = R_TAA_Shader(parity);
	if (!TEXVALID(out) || !sh || !sh->prog)
	{
		taastats.skipwhy = "its shader or target could not be made";
		return sourcetex;
	}
	VectorSubtract(r_refdef.vieworg, taa.prevorg, moved);
	if (!taa.valid)
		why = TAAR_FIRST;
	else if (taa.w != (int)w || taa.h != (int)h)
		why = TAAR_SIZE;
	else if (taa.world != cl.worldmodel || taa.map_serial != r_map_serial)
		why = TAAR_MAP;
	else if (taa.history_frame != scr_frame_serial - 1)
		why = TAAR_GAP;
	else if (taa.lw2view != lw2view)
		why = TAAR_LW2;
	else if (DotProduct(moved, moved) > r_taa_reset.value * r_taa_reset.value)
		why = TAAR_JUMP;
	else
		why = TAAR_NUM;
	reset = why != TAAR_NUM;
	if (!reset && R_TAA_MatInvert(taa.curpv, inv))
	{
		R_TAA_MatMul(taa.prevpv, inv, r);
		for (i = 0; i < 16; i++)
			r_taa_reproj[i] = r[i];
		//the 3D sky and the skybox are drawn over sky surfaces much nearer than what they show: the shader also
		//tries the far answer and keeps the history that matches
		if (R_TAA_MatInvert(taa.curpvfar, inv))
		{
			R_TAA_MatMul(taa.prevpvfar, inv, r);
			for (i = 0; i < 16; i++)
				r_taa_reprojfar[i] = r[i];
		}
		else
			memcpy(r_taa_reprojfar, r_taa_reproj, sizeof(r_taa_reprojfar));
	}
	else if (!reset)
	{
		reset = true;
		why = TAAR_MATRIX;
	}
	r_taa_params[0] = reset ? 1 : bound(0.02, r_taa_blend.value, 1);
	r_taa_params[1] = taa.vmdepth;	//Patch 2278: was 1/3, which left most of the weapon reprojected as near world
	r_taa_params[2] = taa.fardepth;
	r_taa_params[3] = max(0, r_taa_motion.value);
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_Sources(sourcetex, sourcedepth);
	oldfbo = GLBE_FBO_Update(&taa.fbo, 0, &out, 1, r_nulltex, w, h, 0);
	qglViewport(0, 0, w, h);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, sh);
	if (R2D_Flush)
		R2D_Flush();
	// Back to the same post-process destination (the wide scene target in LateWarp 2),
	// without changing its 2D projection or applying display rotation here.
	GLBE_FBO_Pop(oldfbo);
	GL_ViewportUpdate();

	memcpy(taa.prevpv, taa.curpv, sizeof(taa.prevpv));
	memcpy(taa.prevpvfar, taa.curpvfar, sizeof(taa.prevpvfar));
	VectorCopy(r_refdef.vieworg, taa.prevorg);
	taa.history_frame = scr_frame_serial;
	taa.map_serial = r_map_serial;
	taa.w = w;
	taa.h = h;
	taa.world = cl.worldmodel;
	taa.lw2view = lw2view;
	taa.valid = true;
	taa.parity ^= 1;
	taastats.passes++;	//Patch 2278
	if (taastats.passframe != scr_frame_serial)
	{
		taastats.passframe = scr_frame_serial;
		taastats.passframes++;
	}
	if (reset)
		taastats.resets[why]++;
	else
		taastats.blended++;
	if (LateWarp_Capturing() && lw2view)
		taastats.lw2++;
	else if (LateWarp_Capturing())
		taastats.lw1++;
	return out;
}

//FTESurf Patch 2276: r_speedblur. Motion blur from the camera's movement alone: each pixel's point (from its depth)
//is projected again from the camera moved back by half the streak, and the pass averages along that line both ways.
extern cvar_t r_speedblur, r_speedblur_shutter, r_speedblur_minspeed, r_speedblur_fullspeed, r_speedblur_max, r_speedblur_samples, r_speedblur_debug;
float r_speedblur_matrix[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};	//SP_M_SPEEDBLUR
float r_speedblur_params[4];											//SP_E_SPEEDBLUR
static struct
{
	double p[16], v[16];	//the main view's unjittered projection and view, from R_SetupGL
	float vmdepth;			//window depth the viewmodel's projection never reaches (its point at infinity)
	qboolean capture, captured;
	vec3_t vel;				//this frame's camera velocity: CSQC's VF_MOTIONVEL, else the estimate
	float strength;
	vec3_t estvel, estorg;	//the estimate from the camera's own movement
	double esttime, nextprint;
	unsigned int seq;		//passes drawn, for the sample pattern's offset
	const model_t *estworld;
	qboolean estvalid;
	quint64_t view_frame;
	fbostate_t fbo;
	shader_t *shader;
} speedblur;
//once a frame, for the main world view: this frame's velocity and strength (0 = no pass)
static float R_SpeedBlur_Begin(void)
{
	double dt = realtime - speedblur.esttime, lim = 16 + 8000 * dt;	//sv_maxvelocity 3500 a axis: no camera passes ~6100 u/s
	float speed, lo = r_speedblur_minspeed.value, hi = r_speedblur_fullspeed.value;
	vec3_t moved;
	int i;
	VectorSubtract(r_refdef.vieworg, speedblur.estorg, moved);
	if (!speedblur.estvalid || speedblur.estworld != cl.worldmodel || dt < 0 || dt > 0.25 || DotProduct(moved, moved) > lim * lim)
		VectorClear(speedblur.estvel);	//a new map, a stall, a teleport or a clock stepped back
	else if (dt > 0)
	{	//about 50 ms of smoothing: a frame's movement is uneven between physics ticks
		double k = 1 - exp(-dt / 0.05);
		for (i = 0; i < 3; i++)
			speedblur.estvel[i] += (moved[i] / dt - speedblur.estvel[i]) * k;
	}
	if (dt != 0 || !speedblur.estvalid)
	{	//a frame on the same clock tick keeps the estimate and its reference
		VectorCopy(r_refdef.vieworg, speedblur.estorg);
		speedblur.esttime = realtime;
	}
	speedblur.estworld = cl.worldmodel;
	speedblur.estvalid = true;

	if (r_refdef.motionvel_known)
		VectorCopy(r_refdef.motionvel, speedblur.vel);
	else
		VectorCopy(speedblur.estvel, speedblur.vel);
	speed = VectorLength(speedblur.vel);
	if (r_speedblur_shutter.value <= 0)
		speedblur.strength = 0;
	else if (hi <= lo)
		speedblur.strength = (speed >= lo) ? 1 : 0;
	else
		speedblur.strength = bound(0, (speed - lo) / (hi - lo), 1);
	if (r_speedblur_debug.ival == 2 && realtime >= speedblur.nextprint)
	{
		speedblur.nextprint = realtime + 1;
		Con_Printf("speedblur: %s velocity %.0f %.0f %.0f (%.0f u/s), strength %.2f\n", r_refdef.motionvel_known ? "game" : "estimated",
			speedblur.vel[0], speedblur.vel[1], speedblur.vel[2], speed, speedblur.strength);
	}
	return speedblur.strength;
}
//R_SetupGL, the first camera after R_SpeedBlur_Begin (the main view; portals and the 3D sky come later)
static void R_SpeedBlur_Capture(void)
{
	int i;
	for (i = 0; i < 16; i++)
	{
		speedblur.p[i] = r_refdef.m_projection_std[i];
		speedblur.v[i] = r_refdef.m_view[i];
	}
	//where the viewmodel ends (render.h, Patch 2278); world nearer than ~3x the near clip falls under it too and is left sharp
	speedblur.vmdepth = R_ViewmodelDepthLimit(r_refdef.m_projection_view);
	speedblur.capture = false;
	speedblur.captured = true;
}
//after r_taa, before any other post-processing
static texid_t R_SpeedBlur_Pass(texid_t sourcetex, texid_t sourcedepth, unsigned int rtflags)
{
	unsigned int w = sourcetex->width, h = sourcetex->height;
	double vb[16], pv[16], pvb[16], inv[16], m[16];
	vec3_t d;
	texid_t out;
	int i, oldfbo;
	uploadfmt_t fmt;

	if (!speedblur.captured)
		return sourcetex;
	speedblur.captured = false;
	if (!speedblur.shader)
		speedblur.shader = R_RegisterShader("fte_speedblur", SUF_NONE,
			"{\n"
				"program ftesurf_speedblur\n"
				"affine\n"
				"{\n"
					"map $sourcecolour\n"
					"nodepthtest\n"
				"}\n"
				"{\n"
					"map $sourcedepth\n"
				"}\n"
			"}\n");
	if (!speedblur.shader || !speedblur.shader->prog)
		return sourcetex;

	//the camera moved back by half the streak: V(X + d), so the view's translation gains R d
	VectorScale(speedblur.vel, 0.5 * r_speedblur_shutter.value, d);
	memcpy(vb, speedblur.v, sizeof(vb));
	for (i = 0; i < 3; i++)
		vb[12+i] += speedblur.v[i] * d[0] + speedblur.v[4+i] * d[1] + speedblur.v[8+i] * d[2];
	R_TAA_MatMul(speedblur.p, speedblur.v, pv);
	R_TAA_MatMul(speedblur.p, vb, pvb);
	if (!R_TAA_MatInvert(pv, inv))
		return sourcetex;
	R_TAA_MatMul(pvb, inv, m);
	for (i = 0; i < 16; i++)
		r_speedblur_matrix[i] = m[i];
	r_speedblur_params[0] = speedblur.strength;
	r_speedblur_params[1] = bound(0, r_speedblur_max.value, 0.5) * 0.5 * h;	//half the longest streak, in pixels
	r_speedblur_params[2] = speedblur.vmdepth;
	speedblur.seq++;
	r_speedblur_params[3] = bound(4, r_speedblur_samples.ival, 32) + fmod(speedblur.seq * 0.6180339887, 0.999);	//+ the pattern's offset

	fmt = sourcetex->format;	//the scene's own (B10G11R11F, RGBA16F, ...): an 8-bit target clipped its highlights white
	out = R2D_RT_Configure("rt/$speedblur", w, h, fmt, rtflags);	//and flags (nearest for r_renderscale < 0, no sRGB)
	if (!TEXVALID(out))
		return sourcetex;
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_Sources(sourcetex, sourcedepth);
	oldfbo = GLBE_FBO_Update(&speedblur.fbo, 0, &out, 1, r_nulltex, w, h, 0);
	qglViewport(0, 0, w, h);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, speedblur.shader);
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_Pop(oldfbo);	//as R_TAA_Pass: back to the same post-process destination
	GL_ViewportUpdate();
	return out;
}

//FTESurf Patch 2365: r_upscale 1, AMD FSR 1 (shaders/glsl/ftesurf_fsr.glsl) in place of the bilinear stretch of a view
//drawn below its output size. After r_taa and r_speedblur, before the other post passes (which ran at the output size
//already): EASU to the output size, then RCAS unless r_upscale_sharpen is 0.
extern cvar_t r_upscale, r_upscale_sharpen;
static struct
{
	fbostate_t fbo;
	shader_t *easu, *rcas;
} fsr;
static shader_t *R_FSR_Shader(const char *name, const char *program)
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
//The upscaled frame, or sourcetex if FSR cannot run. With rcaslast, RCAS is left for the caller to draw as the final
//pass (*rcaslast says whether it is due): it needs a target its source's size, and the screen is one.
static texid_t R_FSR_Pass(texid_t sourcetex, qboolean *rcaslast)
{
	//the destination's pixels as GL_Set2D(2) found them: the window, a capturedemowidth texture or r_latewarp 2's scene
	unsigned int w = (r_refdef.vrect.width * vid.fbpwidth) / vid.fbvwidth;
	unsigned int h = (r_refdef.vrect.height * vid.fbpheight) / vid.fbvheight;
	qboolean sharpen = r_upscale_sharpen.value > 0;
	texid_t out;
	int oldfbo;

	if (rcaslast)
		*rcaslast = false;
	if (!TEXVALID(sourcetex) || (w <= sourcetex->width && h <= sourcetex->height) ||
		w > sh_config.texture2d_maxsize || h > sh_config.texture2d_maxsize)
		return sourcetex;
	if (!fsr.easu)
		fsr.easu = R_FSR_Shader("fte_fsr_easu", "ftesurf_fsr#EASU");
	if (!fsr.easu || !fsr.easu->prog)
		return sourcetex;
	if (sharpen && !fsr.rcas)
		fsr.rcas = R_FSR_Shader("fte_fsr_rcas", "ftesurf_fsr#RCAS");
	sharpen = sharpen && fsr.rcas && fsr.rcas->prog;

	out = R2D_RT_Configure("rt/$fsr", w, h, sourcetex->format, RT_IMAGEFLAGS);	//the scene's own format, as r_speedblur
	if (!TEXVALID(out))
		return sourcetex;
	{
		extern cvar_t r_capturelog;
		if (r_capturelog.ival && !r_refdef.recurse)
			Con_Printf("[capture] GL fsr %ix%i -> %ix%i%s\n", sourcetex->width, sourcetex->height, w, h,
				sharpen ? (rcaslast ? " rcas-final" : " rcas") : "");
	}
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_Sources(sourcetex, r_nulltex);
	oldfbo = GLBE_FBO_Update(&fsr.fbo, 0, &out, 1, r_nulltex, w, h, 0);
	qglViewport(0, 0, w, h);
	R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, fsr.easu);
	if (R2D_Flush)
		R2D_Flush();
	if (sharpen && rcaslast)
		*rcaslast = true;
	else if (sharpen)
	{
		texid_t sharp = R2D_RT_Configure("rt/$fsrsharp", w, h, sourcetex->format, RT_IMAGEFLAGS);
		if (TEXVALID(sharp))
		{
			GLBE_FBO_Sources(out, r_nulltex);
			GLBE_FBO_Update(&fsr.fbo, 0, &sharp, 1, r_nulltex, w, h, 0);
			qglViewport(0, 0, w, h);
			R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, fsr.rcas);
			if (R2D_Flush)
				R2D_Flush();
			out = sharp;
		}
	}
	GLBE_FBO_Pop(oldfbo);
	GL_ViewportUpdate();
	return out;
}

static void GL_InitSceneProcessingShaders_WaterWarp (void)
{
	scenepp_waterwarp = NULL;
	if (gl_config.arb_shader_objects)
	{
		scenepp_waterwarp = R_RegisterShader("waterwarp", SUF_NONE,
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
		scenepp_waterwarp->defaulttextures->upperoverlay = scenepp_texture_warp;
		scenepp_waterwarp->defaulttextures->loweroverlay = scenepp_texture_edge;
	}
}

static void GLR_AutoExposureShutdown(void);
void GL_ShutdownPostProcessing(void)
{
	GLR_AutoExposureShutdown();	//FTESurf Patch 1764
	GLBE_FBO_Destroy(&fbo_vr);
	GLBE_FBO_Destroy(&fbo_gameview);
	GLBE_FBO_Destroy(&fbo_postproc);
	GLBE_FBO_Destroy(&fbo_postproc_cube);
	GLBE_FBO_Destroy(&taa.fbo);	//FTESurf Patch 2183
	taa.valid = false;
	GLBE_FBO_Destroy(&speedblur.fbo);	//FTESurf Patch 2276
	GLBE_FBO_Destroy(&fsr.fbo);	//FTESurf Patch 2365
	GL_LateWarp2_Shutdown();	//FTESurf Patch 1928: the presenter stops and hands the window back first
	GLBE_FBO_Destroy(&fbo_lwhud);	//FTESurf Patch 1914 (Destroy hands the window back first)
	GLBE_FBO_Destroy(&fbo_lwscene);
	R_BloomShutdown();
}

void GL_InitSceneProcessingShaders (void)
{
	if (gl_config.arb_shader_objects)
	{
		GL_InitSceneProcessingShaders_WaterWarp();
	}

	taa.shader[0] = taa.shader[1] = NULL;	//FTESurf Patch 2183
	taa.valid = false;
	speedblur.shader = NULL;	//FTESurf Patch 2276
	fsr.easu = fsr.rcas = NULL;	//FTESurf Patch 2365
	scenepp_gamma = R_RegisterShader("fte_scenegamma", 0, 
		"{\n"
			"program defaultgammacb\n"
			"affine\n"
			"{\n"
				"map $sourcecolour\n"
				"nodepthtest\n"
			"}\n"
		"}\n"
		);

	scenepp_rescaled = R_RegisterShader("fte_rescaler", 0, 
		"{\n"
			"program default2d\n"
			"affine\n"
			"{\n"
				"map $sourcecolour\n"
				"nodepthtest\n"
			"}\n"
		"}\n"
		);
	scenepp_antialias = R_RegisterShader("fte_ppantialias", 0, 
		"{\n"
			"program fxaa\n"
			"affine\n"
			"{\n"
				"map $sourcecolour\n"
				"nodepthtest\n"
			"}\n"
		"}\n"
		);

	r_wireframe_smooth.modified = true;
	gl_dither.modified = true;	//fixme: bad place for this, but hey
	vid_srgb.modified = true;
}

#define PP_WARP_TEX_SIZE 64
#define PP_AMP_TEX_SIZE 64
#define PP_AMP_TEX_BORDER 4
void GL_SetupSceneProcessingTextures (void)
{
	int i, x, y;
	unsigned char pp_warp_tex[PP_WARP_TEX_SIZE*PP_WARP_TEX_SIZE*4];
	unsigned char pp_edge_tex[PP_AMP_TEX_SIZE*PP_AMP_TEX_SIZE*4];

	scenepp_postproc_cube = r_nulltex;

	TEXASSIGN(sceneblur_texture, Image_CreateTexture("***postprocess_blur***", NULL, 0));

	if (!gl_config.arb_shader_objects)
		return;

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

void R_RotateForEntity (float *m, float *modelview, const entity_t *e, const model_t *mod)
{
	if (e->flags & RF_WEAPONMODEL)
	{
		float em[16];
		float vm[16];

		if (e->flags & RF_WEAPONMODELNOBOB)
		{
			vm[0] = r_refdef.weaponmatrix[0][0];
			vm[1] = r_refdef.weaponmatrix[0][1];
			vm[2] = r_refdef.weaponmatrix[0][2];
			vm[3] = 0;

			vm[4] = r_refdef.weaponmatrix[1][0];
			vm[5] = r_refdef.weaponmatrix[1][1];
			vm[6] = r_refdef.weaponmatrix[1][2];
			vm[7] = 0;

			vm[8] = r_refdef.weaponmatrix[2][0];
			vm[9] = r_refdef.weaponmatrix[2][1];
			vm[10] = r_refdef.weaponmatrix[2][2];
			vm[11] = 0;

			vm[12] = r_refdef.weaponmatrix[3][0];
			vm[13] = r_refdef.weaponmatrix[3][1];
			vm[14] = r_refdef.weaponmatrix[3][2];
			vm[15] = 1;
		}
		else
		{
			vm[0] = r_refdef.weaponmatrix_bob[0][0];
			vm[1] = r_refdef.weaponmatrix_bob[0][1];
			vm[2] = r_refdef.weaponmatrix_bob[0][2];
			vm[3] = 0;

			vm[4] = r_refdef.weaponmatrix_bob[1][0];
			vm[5] = r_refdef.weaponmatrix_bob[1][1];
			vm[6] = r_refdef.weaponmatrix_bob[1][2];
			vm[7] = 0;

			vm[8] = r_refdef.weaponmatrix_bob[2][0];
			vm[9] = r_refdef.weaponmatrix_bob[2][1];
			vm[10] = r_refdef.weaponmatrix_bob[2][2];
			vm[11] = 0;

			vm[12] = r_refdef.weaponmatrix_bob[3][0];
			vm[13] = r_refdef.weaponmatrix_bob[3][1];
			vm[14] = r_refdef.weaponmatrix_bob[3][2];
			vm[15] = 1;
		}

		em[0] = e->axis[0][0];
		em[1] = e->axis[0][1];
		em[2] = e->axis[0][2];
		em[3] = 0;

		em[4] = e->axis[1][0];
		em[5] = e->axis[1][1];
		em[6] = e->axis[1][2];
		em[7] = 0;

		em[8] = e->axis[2][0];
		em[9] = e->axis[2][1];
		em[10] = e->axis[2][2];
		em[11] = 0;

		em[12] = e->origin[0];
		em[13] = e->origin[1];
		em[14] = e->origin[2];
		em[15] = 1;

		Matrix4_Multiply(vm, em, m);
	}
	else
	{
		m[0] = e->axis[0][0];
		m[1] = e->axis[0][1];
		m[2] = e->axis[0][2];
		m[3] = 0;

		m[4] = e->axis[1][0];
		m[5] = e->axis[1][1];
		m[6] = e->axis[1][2];
		m[7] = 0;

		m[8] = e->axis[2][0];
		m[9] = e->axis[2][1];
		m[10] = e->axis[2][2];
		m[11] = 0;

		m[12] = e->origin[0];
		m[13] = e->origin[1];
		m[14] = e->origin[2];
		m[15] = 1;
	}

	if (e->scale != 1 && e->scale != 0)	//hexen 2 stuff
	{
#ifdef HEXEN2
		float z;
		float escale;
		escale = e->scale;
		switch(e->drawflags&SCALE_TYPE_MASK)
		{
		default:
		case SCALE_TYPE_UNIFORM:
			VectorScale((m+0), escale, (m+0));
			VectorScale((m+4), escale, (m+4));
			VectorScale((m+8), escale, (m+8));
			break;
		case SCALE_TYPE_XYONLY:
			VectorScale((m+0), escale, (m+0));
			VectorScale((m+4), escale, (m+4));
			break;
		case SCALE_TYPE_ZONLY:
			VectorScale((m+8), escale, (m+8));
			break;
		}
		if (mod && (e->drawflags&SCALE_TYPE_MASK) != SCALE_TYPE_XYONLY)
		{
			switch(e->drawflags&SCALE_ORIGIN_MASK)
			{
			case SCALE_ORIGIN_CENTER:
				z = ((mod->maxs[2] + mod->mins[2]) * (1-escale))/2;
				VectorMA((m+12), z, e->axis[2], (m+12));
				break;
			case SCALE_ORIGIN_BOTTOM:
				VectorMA((m+12), mod->mins[2]*(1-escale), e->axis[2], (m+12));
				break;
			case SCALE_ORIGIN_TOP:
				VectorMA((m+12), -mod->maxs[2], e->axis[2], (m+12));
				break;
			}
		}
#else
		VectorScale((m+0), e->scale, (m+0));
		VectorScale((m+4), e->scale, (m+4));
		VectorScale((m+8), e->scale, (m+8));
#endif
	}
	else if (mod && !strcmp(mod->name, "progs/eyes.mdl"))
	{
		/*resize eyes, to make them easier to see*/
		m[14] -= (22 + 8);
		VectorScale((m+0), 2, (m+0));
		VectorScale((m+4), 2, (m+4));
		VectorScale((m+8), 2, (m+8));
	}
	if (mod && !ruleset_allow_larger_models.ival && mod->clampscale != 1 && mod->type == mod_alias)
	{	//possibly this should be on a per-frame basis, but that's a real pain to do
		Con_DPrintf("Rescaling %s by %f\n", mod->name, mod->clampscale);
		VectorScale((m+0), mod->clampscale, (m+0));
		VectorScale((m+4), mod->clampscale, (m+4));
		VectorScale((m+8), mod->clampscale, (m+8));
	}

	Matrix4_Multiply(r_refdef.m_view, m, modelview);
}

//==================================================================================

/*
=============
R_SetupGL
=============
*/
static void R_SetupGL (const float eyematrix[12]/*can be null*/, const vec4_t fovoverrides/*can be null*/, const float projmatrix[16]/*can be null*/, const pxrect_t *viewport/*can be null*/, texid_t fbo/*can be null*/, const vec2_t crop)
{
	int		x, x2, y2, y, w, h;
	vec3_t newa;

	float fov_x, fov_y, fov_l, fov_r, fov_d, fov_u;
	float fovv_x, fovv_y;

	TRACE(("dbg: calling R_SetupGL\n"));

	if (!r_refdef.recurse)
	{
		newa[0] = r_refdef.viewangles[0];
		newa[1] = r_refdef.viewangles[1];
		newa[2] = r_refdef.viewangles[2] + gl_screenangle.value;
		if (eyematrix)
		{
			extern cvar_t in_vraim;
			matrix3x4 basematrix;
			matrix3x4 viewmatrix;

			if (r_refdef.base_known)
			{	//mod is specifying its own base ang+org.
				Matrix3x4_RM_FromAngles(r_refdef.base_angles, r_refdef.base_origin, basematrix[0]);
				Matrix3x4_Multiply(eyematrix, basematrix[0], viewmatrix[0]);
				Matrix3x4_RM_ToVectors(viewmatrix[0], vpn, vright, vup, r_origin);
				VectorNegate(vright, vright);
			}
			else
			{	//mod provides no info.
				//client will fiddle with input_angles
				newa[0] = newa[2] = 0;	//ignore player pitch+roll. sorry. apply the eye's transform on top.
				if (in_vraim.ival)
					newa[1] -= SHORT2ANGLE(r_refdef.playerview->vrdev[VRDEV_HEAD].angles[YAW]);
				Matrix3x4_RM_FromAngles(newa, r_refdef.vieworg, basematrix[0]);
				Matrix3x4_Multiply(eyematrix, basematrix[0], viewmatrix[0]);
				Matrix3x4_RM_ToVectors(viewmatrix[0], vpn, vright, vup, r_origin);
				VectorNegate(vright, vright);
			}
		}
		else
		{
			AngleVectors (newa, vpn, vright, vup);
			VectorCopy(r_refdef.vieworg, r_origin);
		}

		VectorAdd(r_origin, r_refdef.eyeoffset, r_origin);	//used for vr screenshots

		//
		// set up viewpoint
		//
		if (viewport)
		{
			r_refdef.pxrect = *viewport;
		}
		else if (fbo)
		{
			//with VR fbo postprocessing, we disable all viewport.
			r_refdef.pxrect.x = 0;
			r_refdef.pxrect.y = 0;
			r_refdef.pxrect.width = fbo->width;
			r_refdef.pxrect.height = fbo->height;
			r_refdef.pxrect.maxheight = fbo->height;
		}
		else if (r_refdef.flags & (RDF_ALLPOSTPROC|RDF_RENDERSCALE))
		{
			//with fbo postprocessing, we disable all viewport.
			r_refdef.pxrect.x = 0;
			r_refdef.pxrect.y = 0;
			r_refdef.pxrect.width = vid.fbpwidth;
			r_refdef.pxrect.height = vid.fbpheight;
			r_refdef.pxrect.maxheight = vid.fbpheight;
		}
		else if (*r_refdef.rt_destcolour[0].texname)
		{
			//with fbo rendering, we disable all virtual scaling.
			x = r_refdef.vrect.x;
			x2 = r_refdef.vrect.x + r_refdef.vrect.width;
			y = r_refdef.vrect.y;
			y2 = r_refdef.vrect.y + r_refdef.vrect.height;

			w = x2 - x;
			h = y2 - y;

			r_refdef.pxrect.x = x;
			r_refdef.pxrect.y = y;
			r_refdef.pxrect.width = w;
			r_refdef.pxrect.height = h;
			r_refdef.pxrect.maxheight = vid.fbpheight;
		}
		else
		{
			x = floor(r_refdef.vrect.x * (float)vid.fbpwidth/(float)vid.width);
			x2 = ceil((r_refdef.vrect.x + r_refdef.vrect.width) * (float)vid.fbpwidth/(float)vid.width);
			y = floor(r_refdef.vrect.y * (float)vid.fbpheight/(float)vid.height);
			y2 = ceil((r_refdef.vrect.y + r_refdef.vrect.height) * (float)vid.fbpheight/(float)vid.height);


			// fudge around because of frac screen scale
/*			if (x > 0)
				x--;
			if (x2 < vid.fbpwidth)
				x2++;
			if (y2 < vid.fbpheight)
				y2++;
			if (y > 0)
				y--;
*/
			w = x2 - x;
			h = y2 - y;

/*			if (r_refdef.stereomethod == STEREO_CROSSEYED)
			{
				w /= 2;
				if (i)
					x += vid.fbpwidth/2;
			}
*/
			r_refdef.pxrect.x = x;
			r_refdef.pxrect.y = y;
			r_refdef.pxrect.width = w;
			r_refdef.pxrect.height = h;
			r_refdef.pxrect.maxheight = vid.fbpheight;
		}

		if (projmatrix)
		{
			memcpy(r_refdef.m_projection_std, projmatrix, sizeof(r_refdef.m_projection_std));
			memcpy(r_refdef.m_projection_view, projmatrix, sizeof(r_refdef.m_projection_view));
			r_refdef.flipcull = 0;
		}
		else
		{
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
				fov_x = r_refdef.fov_x;
				fov_y = r_refdef.fov_y;
				fovv_x = r_refdef.fovv_x;
				fovv_y = r_refdef.fovv_y;

				if ((*r_refdef.rt_destcolour[0].texname || *r_refdef.rt_depth.texname) && strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny"))
				{
					r_refdef.pxrect.y = r_refdef.pxrect.maxheight - (r_refdef.pxrect.height+r_refdef.pxrect.y);
					fov_y *= -1;
					fovv_y *= -1;
					r_refdef.flipcull ^= SHADER_CULL_FLIP;
				}
				else if ((r_refdef.flags & RDF_UNDERWATER) && !(r_refdef.flags & RDF_WATERWARP) && !r_uwnowarp)
				{
					fov_x *= 1 + (((sin(cl.time * 4.7) + 1) * 0.015) * r_waterwarp.value);
					fov_y *= 1 + (((sin(cl.time * 3.0) + 1) * 0.015) * r_waterwarp.value);

					fovv_x *= 1 + (((sin(cl.time * 4.7) + 1) * 0.015) * r_waterwarp.value);
					fovv_y *= 1 + (((sin(cl.time * 3.0) + 1) * 0.015) * r_waterwarp.value);
				}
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

			if (r_refdef.useperspective)
			{
				float maxdist = r_refdef.maxdist;
				if (sh_config.stencilbits && Sh_StencilShadowsActive())
					maxdist = 0;	//if we're using stencil shadows then force the maxdist to infinite to ensure the shadow volume is sealed.
				Matrix4x4_CM_Projection_Offset(r_refdef.m_projection_std, fov_l, fov_r, fov_d, fov_u, r_refdef.mindist, maxdist, false);
				//FTESurf Patch 1257: viewmodels keep a near plane of 1 under a farther gl_mindist (Source's zNearViewmodel, view.cpp:560)
				Matrix4x4_CM_Projection_Offset(r_refdef.m_projection_view, -fovv_x/2, fovv_x/2, -fovv_y/2, fovv_y/2, min(r_refdef.mindist, 1), maxdist, false);

				r_refdef.m_projection_std[8] += r_refdef.projectionoffset[0];
				r_refdef.m_projection_std[9] += r_refdef.projectionoffset[1];
				r_refdef.m_projection_view[8] += r_refdef.projectionoffset[0];
				r_refdef.m_projection_view[9] += r_refdef.projectionoffset[1];
			}
			else
			{
				Matrix4x4_CM_Orthographic(r_refdef.m_projection_std, -fov_x/2, fov_x/2, -fov_y/2, fov_y/2, r_refdef.mindist, r_refdef.maxdist?r_refdef.maxdist:9999);
				memcpy(r_refdef.m_projection_view, r_refdef.m_projection_std, sizeof(r_refdef.m_projection_view));
			}
		}
		if (crop)
		{
			int i;
			//Expand the frustum, including the viewmodel. In the centered crop the normal FOV is unchanged.
			for (i = 0; i < 16; i += 4)
			{
				r_refdef.m_projection_std[i] *= crop[0];
				r_refdef.m_projection_std[i+1] *= crop[1];
				r_refdef.m_projection_view[i] *= crop[0];
				r_refdef.m_projection_view[i+1] *= crop[1];
			}
		}
		Matrix4x4_CM_ModelViewMatrixFromAxis(r_refdef.m_view, vpn, vright, vup, r_origin);

		//bias the viewmodel depth range to a third: -1 through -0.333 (instead of -1 to 1)
		r_refdef.m_projection_view[2+4*0] *= 0.333;
		r_refdef.m_projection_view[2+4*1] *= 0.333;
		r_refdef.m_projection_view[2+4*2] *= 0.333;
		r_refdef.m_projection_view[2+4*3] *= 0.333;
		r_refdef.m_projection_view[14] -= 0.666;

		if (speedblur.capture && !projmatrix && r_refdef.useperspective)
			R_SpeedBlur_Capture();	//FTESurf Patch 2276: unjittered, so before r_taa's offset
		if (taa.jitter && !projmatrix && r_refdef.useperspective)
			R_TAA_SetupView();	//FTESurf Patch 2183: before the copy, so portal and water views share the offset
		memcpy(r_refdef.m_projection_noclip, r_refdef.m_projection_std, sizeof(r_refdef.m_projection_noclip));	//FTESurf Patch 771: portal views inherit it unclipped

		GL_ViewportUpdate();
	}

	if (qglLoadMatrixf)
	{
		qglMatrixMode(GL_PROJECTION);
		qglLoadMatrixf(r_refdef.m_projection_std);

		qglMatrixMode(GL_MODELVIEW);
		qglLoadMatrixf(r_refdef.m_view);
	}

#ifdef GL_LINE_SMOOTH
	if (!gl_config.gles && r_wireframe_smooth.modified)
	{
		r_wireframe_smooth.modified = false;
		if (r_wireframe_smooth.ival || (r_outline.ival && !r_wireframe.ival))
		{
			qglEnable(GL_LINE_SMOOTH);
			if (qglHint)
				qglHint(GL_LINE_SMOOTH_HINT, GL_NICEST);
		}
		else
		{
			qglDisable(GL_LINE_SMOOTH);
			if (qglHint)
				qglHint(GL_LINE_SMOOTH_HINT, GL_FASTEST);
		}
	}
#endif
	if (!gl_config.gles && gl_dither.modified)
	{
		gl_dither.modified = false;
		if (gl_dither.ival)
		{
			qglEnable(GL_DITHER);
		}
		else
		{
			qglDisable(GL_DITHER);
		}
	}
}

void Surf_SetupFrame(void);

/*
================
R_RenderScene

r_refdef must be set before the first call
================
*/
int r_topviews;	//FTESurf Patch 879: top-level views begun (r_capturelog counts them)
static void R_RenderScene_Internal(void)
{
	extern qboolean depthcleared;
	int tmpvisents = cl_numvisedicts;
	extern cvar_t r_nestedents;
	int vsdepth = r_refdef.recurse, vsd0;
	double vst0;
	R_ViewStatsEnter(vsdepth, &vst0, &vsd0);	//FTESurf Patch 868
	if (!r_refdef.recurse)
	{
		r_visdynamic = cl_numvisedicts;	//FTESurf Patch 850: what a nested view sees besides its own walk
		r_refdef.visskipfrom = r_refdef.visskipto = 0;
		r_refdef.capturekind = 0;
		r_refdef.insideportal = false;
		if (r_vs_frames)
			r_vs_caphist[min(r_vs_capviews, 3)]++;	//the last top-level view's, now it is over
		r_vs_capviews = 0;
		r_vs_frames++;
		r_topviews++;
	}
	else if (r_nestedents.ival && r_visdynamic < cl_numvisedicts)
	{
		r_refdef.visskipfrom = r_visdynamic;
		r_refdef.visskipto = cl_numvisedicts;
	}
	//FTESurf Patch 868: Source's water reflection without $reflectentities draws only the world
	//(viewrender.cpp CReflectionView::Setup, :5697-5700): none of the frame's entities, and the
	//plugin skips its props walk under RDF_NOENTS.
	if (r_refdef.recurse && r_refdef.capturekind == 1)
	{
		extern int r_capturenoents, r_noentsfirstvisedict;
		if (r_capturenoents)
		{
			r_noentsfirstvisedict = r_refdef.firstvisedict;	//R_DrawSkyroom gives it back to the 3D sky
			r_refdef.flags |= RDF_NOENTS;	//not RDF_DISABLEPARTICLES: it also drops world decals and paint, which DrawWorld keeps
			r_refdef.firstvisedict = cl_numvisedicts;
		}
	}
	if (r_refdef.recurse < R_MAX_RECURSE)
		r_vs_views[r_refdef.recurse]++;
	if (r_refdef.recurse == 1 && r_refdef.capturekind >= 1 && r_refdef.capturekind <= 3)
		r_vs_capviews++;	//a reflection or refraction capture of the top-level view
	TRACE(("dbg: calling R_SetFrustrum\n"));
	if (!r_refdef.recurse)
		R_SetFrustum (r_refdef.m_projection_std, r_refdef.m_view);

	RQ_BeginFrame();

	TRACE(("dbg: calling Surf_DrawWorld\n"));
	Surf_DrawWorld ();		// adds static entities to the list

	S_ExtraUpdate ();	// don't let sound get messed up if going slow

//	R_DrawDecals();

	TRACE(("dbg: calling R_RenderDlights\n"));
	if (!(r_refdef.flags & RDF_WORLDONLY))
		R_RenderDlights ();

	if (r_refdef.recurse)
		RQ_RenderBatch();
	else
		RQ_RenderBatchClear();

	cl_numvisedicts = tmpvisents;

	depthcleared = false;	//whatever is in the depth buffer is no longer useful.
	R_ViewStatsLeave(vsdepth, vst0, vsd0, R_ViewStatsKind());

	if (vrui.enabled)
	{
		vec3_t uifwd, uiright, uiup;
		vec3_t diff;
		float d;
		vec3_t ctrlang, ctrlorg, aimdir;
		extern cvar_t cl_vrui_lock;

		if (cl_vrui_lock.ival)
			VRUI_SnapAngle();

//		extern usercmd_t cl_pendingcmd[MAX_SPLITS];
		AngleVectors(vrui.angles, uifwd, uiright, uiup);

		VectorAngles(uiright, uifwd, r_worldentity.angles, false);
		AngleVectors(r_worldentity.angles, r_worldentity.axis[0], r_worldentity.axis[1], r_worldentity.axis[2]);
		VectorNegate(r_worldentity.axis[1], r_worldentity.axis[1]);
		r_worldentity.scale = 1;//0.2;
		VectorMA(r_refdef.vieworg, Cvar_Get("2dz", "256", 0, "")->value*r_worldentity.scale, r_worldentity.axis[2], r_worldentity.origin);
		VectorMA(r_worldentity.origin, -(int)(vid.width/2)*r_worldentity.scale, r_worldentity.axis[0], r_worldentity.origin);
		VectorMA(r_worldentity.origin, -(int)(vid.height/2)*r_worldentity.scale, r_worldentity.axis[1], r_worldentity.origin);
		GL_SetShaderState2D(true);

		VectorCopy(r_refdef.viewangles, ctrlang);
		if (r_refdef.playerview->vrdev[VRDEV_RIGHT].status&VRSTATUS_ANG)
		{
			ctrlang[0] = SHORT2ANGLE(r_refdef.playerview->vrdev[VRDEV_RIGHT].angles[0]);
			ctrlang[1] = SHORT2ANGLE(r_refdef.playerview->vrdev[VRDEV_RIGHT].angles[1]);
			ctrlang[2] = SHORT2ANGLE(r_refdef.playerview->vrdev[VRDEV_RIGHT].angles[2]);
		}
		else
			VectorCopy(r_refdef.viewangles, ctrlang);
		if (r_refdef.playerview->vrdev[VRDEV_RIGHT].status&VRSTATUS_ORG)
			VectorCopy(r_refdef.playerview->vrdev[VRDEV_RIGHT].origin, ctrlorg);
		else
			VectorCopy(r_refdef.vieworg, ctrlorg);

		AngleVectors(ctrlang, aimdir, NULL, NULL);
		VectorSubtract(r_worldentity.origin, ctrlorg, diff);
		//d = DotProduct(diff, vpn); //figure out how far we need to move it to get an impact.
		d = DotProduct(diff, r_worldentity.axis[2]);
		d /= DotProduct(aimdir, r_worldentity.axis[2]);	//compensate for the length.
		VectorMA(ctrlorg, d, aimdir, diff);	//calc the impact point...
		VectorSubtract(diff, r_worldentity.origin, diff);
		mousecursor_x = DotProduct(diff, r_worldentity.axis[0]);
		mousecursor_y = DotProduct(diff, r_worldentity.axis[1]);
		mousecursor_x = bound(0, mousecursor_x, vid.width-1);
		mousecursor_y = bound(0, mousecursor_y, vid.height-1);

#ifdef PLUGINS
		Plug_SBar (r_refdef.playerview);
#else
		if (Sbar_ShouldDraw(r_refdef.playerview))
		{
			SCR_TileClear (sb_lines);
			Sbar_Draw (r_refdef.playerview);
			Sbar_DrawScoreboard (r_refdef.playerview);
		}
		else
			SCR_TileClear (0);
#endif

		SCR_DrawTwoDimensional(true);

		VectorClear(r_worldentity.origin);
		VectorClear(r_worldentity.angles);
		VectorSet(r_worldentity.axis[0], 1,0,0);
		VectorSet(r_worldentity.axis[1], 0,1,0);
		VectorSet(r_worldentity.axis[2], 0,0,1);
		r_worldentity.scale = 1;
		GL_SetShaderState2D(false);
	}
}
static void R_RenderEyeScene (texid_t rendertarget, const pxrect_t *viewport, const vec4_t fovoverride, const float projmatrix[16], const float eyematrix[12])
{
	extern qboolean depthcleared;
	refdef_t refdef = r_refdef;
	int pw = vid.fbpwidth;
	int ph = vid.fbpheight;
	int r = 0;

	extern void CL_ClampPitch (int pnum, float frametime);
/*the vr code tends to be somewhat laggy with its head angles, leaving it to the last minute, so redo this to reduce latency*/
	if ((size_t)(refdef.playerview-cl.playerview) < MAX_SPLITS)
		CL_ClampPitch (refdef.playerview-cl.playerview, 0);

	vrui.enabled = true;
	if (rendertarget)
	{
		r = GLBE_FBO_Update(&fbo_vr, FBO_RB_DEPTH, &rendertarget, 1, r_nulltex,  rendertarget->width, rendertarget->height, 0);
		GL_ForceDepthWritable();
		qglClear (GL_DEPTH_BUFFER_BIT|GL_COLOR_BUFFER_BIT);
		depthcleared = true;
		vid.fbpwidth = rendertarget->width;
		vid.fbpheight = rendertarget->height;
	}

	R_SetupGL (eyematrix, fovoverride, projmatrix, viewport, rendertarget, NULL);
	R_RenderScene_Internal();

	if (rendertarget)
	{
		GLBE_FBO_Pop(r);
		if (gl_finish.ival)
			qglFinish();
	}

	r_refdef = refdef;
	vid.fbpwidth = pw;
	vid.fbpheight = ph;
}
static void R_RenderScene (const vec2_t crop)
{
	float stereooffset[2];
	int stereoframes = 1;
	int stereomode;
	int i;
	int cull = r_refdef.flipcull;
	unsigned int colourmask = r_refdef.colourmask;
	vec3_t eyeangorg[2];
	float eyematrix[12];
	extern qboolean		depthcleared;

	r_refdef.colourmask = 0u;
	stereomode = r_refdef.stereomethod;
	if (stereomode == STEREO_QUAD)
	{
#ifdef GL_STEREO
		GLint glb;
		qglGetIntegerv(GL_STEREO, &glb);
		if (!glb || !qglDrawBuffer)
#endif
			stereomode = STEREO_OFF;	//we are not a stereo context, so no stereoscopic rendering (this encourages it to otherwise be left enabled, which means the user is more likely to spot that they asked it to give a slower context.
	}


	if (r_refdef.recurse || !stereomode)// || !(r_stereo_separation.value||r_stereo_convergence.value))
	{
		stereooffset[0] = 0;
		stereoframes = 1;
		stereomode = STEREO_OFF;
	}
	else	
	{
		stereooffset[0] = -0.5*r_stereo_separation.value;
		stereooffset[1] = +0.5*r_stereo_separation.value;
		stereoframes = 2;
	}

	if (vid.vr && !r_refdef.recurse && vid.vr->Render(R_RenderEyeScene))
		;	//we drew something VR-ey
	else if (stereomode == STEREO_OFF)
	{
		GL_ForceDepthWritable();
		qglClear (GL_DEPTH_BUFFER_BIT);

		R_SetupGL (NULL, NULL, NULL, NULL, NULL, crop);
		R_RenderScene_Internal();
	}
	else for (i = 0; i < stereoframes; i++)
	{
		r_refdef.colourmask = 0u;
		switch (stereomode)
		{
		default:
		case STEREO_OFF:	//off
			if (i)
				return;
			break;
#ifdef GL_STEREO
		case STEREO_QUAD:	//proper gl stereo rendering
			if (stereooffset[i] < 0)
				qglDrawBuffer(GL_BACK_LEFT);
			else
				qglDrawBuffer(GL_BACK_RIGHT);
			break;
#endif
		case STEREO_RED_CYAN:	//red/cyan(green+blue)
			if (stereooffset[i] < 0)
				r_refdef.colourmask = (SBITS_MASK_GREEN|SBITS_MASK_BLUE);
			else
				r_refdef.colourmask = SBITS_MASK_RED;
			break;
		case STEREO_RED_BLUE: //red/blue
			if (stereooffset[i] < 0)
				r_refdef.colourmask = (SBITS_MASK_GREEN|SBITS_MASK_BLUE);
			else
				r_refdef.colourmask = (SBITS_MASK_RED|SBITS_MASK_GREEN);
			break;
		case STEREO_RED_GREEN:	//red/green
			if (stereooffset[i] < 0)
				r_refdef.colourmask = (SBITS_MASK_GREEN|SBITS_MASK_BLUE);
			else
				r_refdef.colourmask = (SBITS_MASK_RED|SBITS_MASK_BLUE);
			break;
		case STEREO_CROSSEYED:	//eyestrain
			break;
		case STEREO_LEFTONLY:
			if (i != 0)
				continue;
			break;
		case STEREO_RIGHTONLY:
			if (i != 1)
				continue;
			//fixme: depth buffer doesn't need clearing
			break;
		}

		if (!depthcleared)
		{
			GL_ForceDepthWritable();
			qglClear (GL_DEPTH_BUFFER_BIT);
			depthcleared = true;
		}

		eyeangorg[0][0] = 0;
		eyeangorg[0][1] = r_stereo_convergence.value * (i?0.5:-0.5);
		eyeangorg[0][2] = 0;
		VectorSet(eyeangorg[1], 0, stereooffset[i], 0);
		Matrix3x4_RM_FromAngles(eyeangorg[0], eyeangorg[1], eyematrix);
		R_SetupGL (eyematrix, NULL, NULL, NULL, NULL, NULL);
		R_RenderScene_Internal ();
	}

	switch (stereomode)
	{
	default:
	case STEREO_OFF:
	case STEREO_LEFTONLY:
	case STEREO_RIGHTONLY:
		break;
	case STEREO_QUAD:
		qglDrawBuffer(GL_BACK);
		break;
	case STEREO_RED_BLUE:	//green should have already been cleared.
	case STEREO_RED_GREEN:	//blue should have already been cleared.
	case STEREO_RED_CYAN:
		break;
	case 5:
		break;
	}

	r_refdef.flipcull = cull;
	r_refdef.colourmask = colourmask;
}
/*generates a new modelview matrix, as well as vpn vectors*/
static void R_MirrorMatrix(plane_t *plane)
{
	float mirror[16];
	float view[16];
	float result[16];

	vec3_t pnorm;
	VectorNegate(plane->normal, pnorm);

	mirror[0] = 1-2*pnorm[0]*pnorm[0];
	mirror[1] = -2*pnorm[0]*pnorm[1];
	mirror[2] = -2*pnorm[0]*pnorm[2];
	mirror[3] = 0;

	mirror[4] = -2*pnorm[1]*pnorm[0];
	mirror[5] = 1-2*pnorm[1]*pnorm[1];
	mirror[6] = -2*pnorm[1]*pnorm[2] ;
	mirror[7] = 0;

	mirror[8]  = -2*pnorm[2]*pnorm[0];
	mirror[9]  = -2*pnorm[2]*pnorm[1];
	mirror[10] = 1-2*pnorm[2]*pnorm[2];
	mirror[11] = 0;

	mirror[12] = -2*pnorm[0]*plane->dist;
	mirror[13] = -2*pnorm[1]*plane->dist;
	mirror[14] = -2*pnorm[2]*plane->dist;
	mirror[15] = 1;

	view[0] = vpn[0];
	view[1] = vpn[1];
	view[2] = vpn[2];
	view[3] = 0;

	view[4] = -vright[0];
	view[5] = -vright[1];
	view[6] = -vright[2];
	view[7] = 0;

	view[8]  = vup[0];
	view[9]  = vup[1];
	view[10] = vup[2];
	view[11] = 0;

	view[12] = r_refdef.vieworg[0];
	view[13] = r_refdef.vieworg[1];
	view[14] = r_refdef.vieworg[2];
	view[15] = 1;

	VectorMA(r_refdef.vieworg, 0.25, plane->normal, r_refdef.pvsorigin);

	Matrix4_Multiply(mirror, view, result);

	vpn[0] = result[0];
	vpn[1] = result[1];
	vpn[2] = result[2];

	vright[0] = -result[4];
	vright[1] = -result[5];
	vright[2] = -result[6];

	vup[0] = result[8];
	vup[1] = result[9];
	vup[2] = result[10];

	r_refdef.vieworg[0] = result[12];
	r_refdef.vieworg[1] = result[13];
	r_refdef.vieworg[2] = result[14];
}
static entity_t *R_FindPortalCamera(entity_t *rent)
{
	int i;
	for (i = 0; i < cl_numvisedicts; i++)
	{
		if (cl_visedicts[i].rtype == RT_PORTALCAMERA)
		{
			if (cl_visedicts[i].keynum == rent->keynum )
				return &cl_visedicts[i];
		}
	}
	return NULL;
}
static entity_t *R_NearestPortal(plane_t *plane)
{
	int i;
	entity_t *best = NULL;
	float dist, bestd = 0;

	//for q3-compat, portals on world scan for a visedict to use for their view.
	for (i = 0; i < cl_numvisedicts; i++)
	{
		if (cl_visedicts[i].rtype == RT_PORTALSURFACE)
		{
			dist = DotProduct(cl_visedicts[i].origin, plane->normal)-plane->dist;
			dist = fabs(dist);
			if (dist < 64 && (!best || dist < bestd))
				best = &cl_visedicts[i];
		}
	}
	return best;
}

static void TransformCoord(vec3_t in, vec3_t planea[3], vec3_t planeo, vec3_t viewa[3], vec3_t viewo, vec3_t result)
{
	int		i;
	vec3_t	local;
	vec3_t	transformed;
	float	d;

	local[0] = in[0] - planeo[0];
	local[1] = in[1] - planeo[1];
	local[2] = in[2] - planeo[2];

	VectorClear(transformed);
	for ( i = 0 ; i < 3 ; i++ )
	{
		d = DotProduct(local, planea[i]);
		VectorMA(transformed, d, viewa[i], transformed);
	}

	result[0] = transformed[0] + viewo[0];
	result[1] = transformed[1] + viewo[1];
	result[2] = transformed[2] + viewo[2];
}
static void TransformDir(vec3_t in, vec3_t planea[3], vec3_t viewa[3], vec3_t result)
{
	int		i;
	float	d;
	vec3_t tmp;

	VectorCopy(in, tmp);

	VectorClear(result);
	for ( i = 0 ; i < 3 ; i++ )
	{
		d = DotProduct(tmp, planea[i]);
		VectorMA(result, d, viewa[i], result);
	}
}

void R_ObliqueNearClip(float *viewmat, mplane_t *wplane);
void CL_DrawDebugPlane(float *normal, float dist, float r, float g, float b, qboolean enqueue);

/*
  FTESurf Patch 206: the portal's plane, factored out of GLR_DrawPortal.

  Three separate loops need to agree about whether a given portal batch is going
  to be rendered this view, and until now only one of them could tell -- the
  test lived inline in the middle of the function that does the rendering.  The
  answer is a pure function of the batch and the current view, so it is one here
  and everybody asks the same question.

  Returns false when the batch has no usable geometry at all.
*/
static qboolean GLR_PortalPlane(batch_t *batch, plane_t *out, mesh_t **outmesh)
{
	plane_t plane, oplane;
	mesh_t *mesh;

	/* FTESurf Patch 203: a portal batch can legitimately have no mesh.

	   Every portal in the engine up to now has been a world surface, whose
	   mesh is always there.  Patch 205's apertures are ALIAS models, and an
	   alias batch carries mesh==NULL until its buildmeshes callback runs
	   (gl_alias.c:2166) -- and that callback sets it back to NULL when the
	   surface produced no indices (:1970-1971).  The caller builds it before
	   calling us, so this is the second of those two cases; either way,
	   dereferencing batch->mesh[] on faith is a null read. */
	if (!batch->mesh || batch->meshes == batch->firstmesh)
		return false;
	mesh = batch->mesh[batch->firstmesh];
	if (!mesh || !mesh->xyz_array)
		return false;

	if (!mesh->normals_array)
	{
		VectorSet(plane.normal, 0, 0, 1);
	}
	else
	{
		VectorCopy(mesh->normals_array[0], plane.normal);
	}

	if (batch->ent == &r_worldentity)
	{
		plane.dist = DotProduct(mesh->xyz_array[0], plane.normal);
	}
	else
	{
		vec3_t point;
		VectorCopy(plane.normal, oplane.normal);
		//rotate the surface normal around its entity's matrix
		plane.normal[0] = oplane.normal[0]*batch->ent->axis[0][0] + oplane.normal[1]*batch->ent->axis[1][0] + oplane.normal[2]*batch->ent->axis[2][0];
		plane.normal[1] = oplane.normal[0]*batch->ent->axis[0][1] + oplane.normal[1]*batch->ent->axis[1][1] + oplane.normal[2]*batch->ent->axis[2][1];
		plane.normal[2] = oplane.normal[0]*batch->ent->axis[0][2] + oplane.normal[1]*batch->ent->axis[1][2] + oplane.normal[2]*batch->ent->axis[2][2];

		//rotate some point on the mesh around its entity's matrix
		point[0] = mesh->xyz_array[0][0]*batch->ent->axis[0][0] + mesh->xyz_array[0][1]*batch->ent->axis[1][0] + mesh->xyz_array[0][2]*batch->ent->axis[2][0] + batch->ent->origin[0];
		point[1] = mesh->xyz_array[0][0]*batch->ent->axis[0][1] + mesh->xyz_array[0][1]*batch->ent->axis[1][1] + mesh->xyz_array[0][2]*batch->ent->axis[2][1] + batch->ent->origin[1];
		point[2] = mesh->xyz_array[0][0]*batch->ent->axis[0][2] + mesh->xyz_array[0][1]*batch->ent->axis[1][2] + mesh->xyz_array[0][2]*batch->ent->axis[2][2] + batch->ent->origin[2];

		//now we can figure out the plane dist
		plane.dist = DotProduct(point, plane.normal);
	}

	*out = plane;
	if (outmesh)
		*outmesh = mesh;
	return true;
}
qboolean r_capturemergevis;	//FTESurf Patch 879: GLR_DrawPortal's batch is a shared capture's (many meshes, maybe heights)
qboolean r_capturenoclip;	//FTESurf Patch 2505: this refraction serves water on several planes: no cut at its own (gl_backend.c)
qboolean GLR_BatchPlane(batch_t *batch, plane_t *out)	//FTESurf Patch 879: the plane a capture of this batch uses
{
	return GLR_PortalPlane(batch, out, NULL);
}

/*
  FTESurf Patch 206: the geometric half of the verdict -- would GLR_DrawPortal
  render a view through this batch, from the given view?

  Must stay in lockstep with the refusals at the top of GLR_DrawPortal; that is
  the whole point of it existing.  A caller that masks an aperture this says no
  to is writing a hole into the wall.

  `level` is passed rather than read from r_refdef because GLR_DrawPortal's own
  depth-mask loop runs with recurse ALREADY incremented while still using the
  outer view's matrices and origin -- so it has to ask about the outer level,
  and a function that quietly read the global would be off by one exactly where
  it matters.
*/
static qboolean GLR_PortalDrawableAt(batch_t *batch, int level)
{
	plane_t plane;
	float d;

	if (level >= R_MAX_RECURSE-1)
		return false;
	if (!GLR_PortalPlane(batch, &plane, NULL))
		return false;

	d = DotProduct(r_refdef.vieworg, plane.normal) - plane.dist;
	if ((batch->shader->flags & SHADER_AGEN_PORTAL) && d > batch->shader->portaldist)
		return false;
	if (d < -r_refdef.mindist)
		return false;
	/* FTESurf Patch 752: only a door in THIS view's PVS. Every level shares the
	   CSQC scene, which now holds doors offered for deeper eyes, and with
	   r_ignoreentpvs 1 nothing else culls them by PVS: a hidden door could take
	   a budget slot from one in sight. NULL areas: PVS only, as checkpvs. */
	if (r_refdef.scenevis && batch->ent && batch->ent != &r_worldentity && cl.worldmodel &&
		cl.worldmodel->funcs.EdictInFatPVS &&
		!cl.worldmodel->funcs.EdictInFatPVS(cl.worldmodel, &batch->ent->pvscache, r_refdef.scenevis, NULL))
		return false;
	return true;
}

/*
  FTESurf Patch 206: the per-view portal budget.

  Angular size is the metric because it is the one the eye uses.  A doorway
  filling a third of the screen is worth a scene render; the same doorway across
  the map, four pixels wide, is not -- and crucially, a portal seen THROUGH
  another portal is scored from the recursed eye, where it is large, which is
  what makes the next room's door render open while everything past it renders
  closed.  That is the behaviour asked for, and it falls out of the metric
  rather than being special-cased.

  One set per recursion level, because GLBE_SubmitMeshesPortals re-enters at
  every level and each level's budget is its own question.

  THE VERDICT IS CACHED, and that is a correctness requirement rather than an
  optimisation.  R_GAlias_DrawBatch points every alias batch at ONE file-static
  mesh_t (gl_alias.c:1934-1935) which describes that batch only between its own
  build and its own submit.  A portal's plane therefore cannot be recomputed
  later from batch->mesh -- it would read whichever aperture was built last, and
  eighteen doors would all answer with the geometry of one.  So each batch is
  built and judged in the same step, once, and every loop afterwards does a
  pointer lookup and touches no mesh at all.  That also deletes the quadratic
  buildmeshes traffic GLR_DrawPortal's mask loop used to generate.
*/
static int portalscenes;	//FTESurf Patch 206: scene renders this frame, every level
#define PORTALBUDGETMAX 16
#define PORTALTABLEMAX 256	//surf_tripportals has 116 doors; past this they render closed
static struct
{
	struct
	{
		batch_t	*batch;
		float	score;
		qboolean drawable;
		/* FTESurf Patch 208: the aperture's bounds on screen, in THIS view.
		   Measured in the same build-and-judge pass and for the same reason as
		   `score` -- see the header above -- and additionally because this pass
		   is the last moment before R_ObliqueNearClip rewrites
		   m_projection_std in place (gl_rmain.c, GLR_DrawPortal), so every
		   rectangle at a level comes from one consistent projection.
		   haverect false means "do not clip", never "cull". */
		qboolean haverect;
		srect_t	rect;
	} ent[PORTALTABLEMAX];
	int		numents;
	batch_t	*chosen[PORTALBUDGETMAX];
	int		count;
	qboolean limited;
} portalbudget[R_MAX_RECURSE];

/*
  FTESurf Patch 208: one aperture vertex, in world space.

  This was spelled out twice inside GLR_PortalAngularSize and Patch 208 needs it
  a third time, so it is a function.  The axis rows are not optional decoration:
  cl_portal.qc builds all 443 of the library's doors from ONE unit quad and puts
  each door's half-width and half-height into the axis rows as a per-axis scale
  (RF_USEAXIS), so the model-space vertex says nothing whatever about where the
  door is or how big it is.
*/
static void GLR_PortalVertex(batch_t *batch, mesh_t *mesh, int v, vec3_t out)
{
	if (batch->ent == &r_worldentity)
	{
		VectorCopy(mesh->xyz_array[v], out);
		return;
	}
	out[0] = mesh->xyz_array[v][0]*batch->ent->axis[0][0] + mesh->xyz_array[v][1]*batch->ent->axis[1][0] + mesh->xyz_array[v][2]*batch->ent->axis[2][0] + batch->ent->origin[0];
	out[1] = mesh->xyz_array[v][0]*batch->ent->axis[0][1] + mesh->xyz_array[v][1]*batch->ent->axis[1][1] + mesh->xyz_array[v][2]*batch->ent->axis[2][1] + batch->ent->origin[1];
	out[2] = mesh->xyz_array[v][0]*batch->ent->axis[0][2] + mesh->xyz_array[v][1]*batch->ent->axis[1][2] + mesh->xyz_array[v][2]*batch->ent->axis[2][2] + batch->ent->origin[2];
}

/*
  FTESurf Patch 208: the aperture's bounding rectangle on screen, in the current
  view, as srect_t fractions of r_refdef.pxrect (x from the left, y from the
  BOTTOM -- GLBE_Scissor's convention, not the 2d one).

  Modelled on Sh_ScissorForBox (gl_shadow.c), which is the engine's working
  example of this projection, with three deliberate differences.

  It walks the aperture's own VERTICES over the whole firstmesh..meshes range
  rather than a bounding box.  A world-space AABB of a yawed 88x88 door is far
  looser than its four corners, and the range must match what the depth mask
  actually submits (GLBE_SubmitBatch takes the whole range) -- a rectangle that
  excluded part of the masked quad would punch a fresh hole in the wall.

  It NEVER CULLS.  Sh_ScissorForBox returns "fully offscreen" and its callers
  skip the light; here the analogous answers all mean "do not clip", which is
  bit-for-bit the pre-Patch-208 behaviour.  In particular a vertex at or behind
  the near plane makes it decline outright instead of interpolating the crossing
  the way Sh_ScissorForBox does: after a w that has passed through zero, the
  0..1 clamp can produce a rectangle SMALLER than the true footprint, and a
  rectangle short at the aperture rim is Patch 206's transparent square back
  again as a one-pixel fringe -- appearing exactly while you walk through the
  door, which is the worst possible moment for it. Declining to clip while the
  eye is in the doorway is also just correct: from in there the aperture really
  does fill the view, and containment is the near clip's job.

  For the same reason the rectangle is padded by two pixels: it must be a strict
  SUPERSET of the aperture's rasterised footprint.

  dmin/dmax are pinned to 0 and 1 rather than derived. R_ObliqueNearClip
  (r_surf.c) rewrites only the z row of m_projection_std, so screen x and y stay
  trustworthy while any depth computed from it does not -- and GLBE_Scissor
  feeds dmin/dmax straight into qglDepthBoundsEXT.
*/
static qboolean GLR_PortalScreenRect(batch_t *batch, srect_t *out)
{
	mesh_t *mesh;
	vec3_t p;
	vec4_t v, tv;
	float ncpdist, x, y, x1, y1, x2, y2, padx, pady;
	int m, i;
	qboolean any = false;

	if (!r_portalscissor.ival)
		return false;
	if (!batch->mesh)
		return false;

	ncpdist = DotProduct(r_refdef.vieworg, vpn) + r_refdef.mindist;
	x1 = y1 = 1;
	x2 = y2 = -1;

	for (m = batch->firstmesh; m < batch->meshes; m++)
	{
		mesh = batch->mesh[m];
		if (!mesh || !mesh->xyz_array)
			continue;
		for (i = 0; i < mesh->numvertexes; i++)
		{
			GLR_PortalVertex(batch, mesh, i, p);

			if (ncpdist - DotProduct(p, vpn) > 0)
				return false;	//straddles the near plane: do not clip at all

			VectorCopy(p, v);
			v[3] = 1;
			Matrix4x4_CM_Transform4(r_refdef.m_view, v, tv);
			Matrix4x4_CM_Transform4(r_refdef.m_projection_std, tv, v);
			if (v[3] <= 0)
				return false;	//cannot happen after the test above; cheap insurance

			x = v[0] / v[3];
			y = v[1] / v[3];
			if (x < x1) x1 = x;
			if (x > x2) x2 = x;
			if (y < y1) y1 = y;
			if (y > y2) y2 = y;
			any = true;
		}
	}
	if (!any)
		return false;

	x1 = (1+x1)*0.5;
	x2 = (1+x2)*0.5;
	y1 = (1+y1)*0.5;
	y2 = (1+y2)*0.5;

	padx = (r_refdef.pxrect.width  > 0) ? 2.0f/r_refdef.pxrect.width  : 0;
	pady = (r_refdef.pxrect.height > 0) ? 2.0f/r_refdef.pxrect.height : 0;
	x1 -= padx;	x2 += padx;
	y1 -= pady;	y2 += pady;

	if (x1 < 0) x1 = 0;
	if (y1 < 0) y1 = 0;
	if (x2 > 1) x2 = 1;
	if (y2 > 1) y2 = 1;
	if (x2 <= x1 || y2 <= y1)
		return false;	//degenerate: do not clip

	out->x		= x1;
	out->y		= y1;
	out->width	= x2 - x1;
	out->height	= y2 - y1;
	out->dmin	= 0;
	out->dmax	= 1;
	return true;
}

//angular radius of the aperture as seen from the eye: size over distance.
static float GLR_PortalAngularSize(batch_t *batch)
{
	mesh_t *mesh;
	vec3_t centre, point, d;
	float radius = 0, dist, l;
	int i;

	if (!batch->mesh || batch->meshes == batch->firstmesh)
		return 0;
	mesh = batch->mesh[batch->firstmesh];
	if (!mesh || !mesh->xyz_array || !mesh->numvertexes)
		return 0;

	VectorClear(centre);
	for (i = 0; i < mesh->numvertexes; i++)
	{
		GLR_PortalVertex(batch, mesh, i, point);
		VectorAdd(centre, point, centre);
	}
	VectorScale(centre, 1.0/mesh->numvertexes, centre);

	for (i = 0; i < mesh->numvertexes; i++)
	{
		GLR_PortalVertex(batch, mesh, i, point);
		VectorSubtract(point, centre, d);
		l = DotProduct(d, d);
		if (l > radius)
			radius = l;
	}
	radius = sqrt(radius);

	VectorSubtract(centre, r_refdef.vieworg, d);
	dist = sqrt(DotProduct(d, d));
	if (dist < 1)
		dist = 1;	//standing in the doorway: as big as it gets
	return radius / dist;
}

//called once per GLBE_SubmitMeshesPortals, before either loop touches anything
void GLR_PortalBudgetBegin(batch_t **worldlist, batch_t *dynamiclist)
{
	int level = r_refdef.recurse;
	int limit = r_portalmaxviews.ival;
	batch_t *batch;
	int i, j, k;

	if (level < 0 || level >= R_MAX_RECURSE)
		return;
	portalbudget[level].numents = 0;
	portalbudget[level].count = 0;
	portalbudget[level].limited = false;

	/* FTESurf Patch 206: nothing at all while the view is outside the world.

	   A portal recursed from the void is meaningless twice over -- its PVS
	   sample comes from a cluster that does not exist, so the far side renders
	   as garbage or as nothing -- and it is not cheap meaninglessness: each one
	   is still a full scene.  Noclipping out through the ceiling of
	   surf_kitsune therefore paid for eighteen scene renders per frame to look
	   at eighteen rectangles of nothing.

	   r_viewcluster == -1 is the engine's own "outside the world" (r_surf.c:2446,
	   and the same test r_voidvis is built on).  Gating on the cluster rather
	   than on pmovetype covers every way of getting there, and deliberately does
	   NOT consult r_voidvis, which is a separate feature about what the WORLD
	   draws and which ftesurf.cfg has switched off. */
	if (r_viewcluster == -1)
	{
		portalbudget[level].limited = true;	//nothing recorded: nothing qualifies
		return;
	}

	portalbudget[level].limited = true;
	if (limit <= 0 || limit > PORTALBUDGETMAX)
		limit = PORTALBUDGETMAX;	//"unlimited" still cannot exceed the table

	/* Pass one: build and judge in the same step, and remember the answer.  This
	   is the only place batch->mesh may be read for a portal, for the reason in
	   the header above. */
	for (i = 0; i < 2; i++)
		for (batch = i?dynamiclist:worldlist[SHADER_SORT_PORTAL]; batch; batch = batch->next)
		{
			if (portalbudget[level].numents >= PORTALTABLEMAX)
				break;
			if (batch->buildmeshes)
				batch->buildmeshes(batch);
			j = portalbudget[level].numents++;
			portalbudget[level].ent[j].batch = batch;
			portalbudget[level].ent[j].drawable = GLR_PortalDrawableAt(batch, level);
			portalbudget[level].ent[j].score =
				portalbudget[level].ent[j].drawable ? GLR_PortalAngularSize(batch) : 0;
			//FTESurf Patch 208: measured here and nowhere else, for the two
			//reasons in the struct comment -- the shared alias mesh_t, and the
			//projection that R_ObliqueNearClip is about to rewrite.
			portalbudget[level].ent[j].haverect =
				portalbudget[level].ent[j].drawable &&
				GLR_PortalScreenRect(batch, &portalbudget[level].ent[j].rect);
		}

	/* Pass two: keep the largest `limit` of them.  Selection sort over at most
	   sixteen kept entries -- the table can be hundreds long but the kept set
	   never is, so this is linear in the table and trivial in the limit. */
	for (k = 0; k < limit; k++)
	{
		int best = -1;
		for (j = 0; j < portalbudget[level].numents; j++)
		{
			if (!portalbudget[level].ent[j].drawable)
				continue;
			if (best < 0 || portalbudget[level].ent[j].score > portalbudget[level].ent[best].score)
			{
				//skip ones already taken
				for (i = 0; i < portalbudget[level].count; i++)
					if (portalbudget[level].chosen[i] == portalbudget[level].ent[j].batch)
						break;
				if (i == portalbudget[level].count)
					best = j;
			}
		}
		if (best < 0)
			break;
		portalbudget[level].chosen[portalbudget[level].count++] =
			portalbudget[level].ent[best].batch;
	}

	/* Instrument the CONSUMER, not the producer.  "18 doors on this map" is what
	   the loader believes; what decides the frame is how many portal batches
	   survived culling into THIS view and how many of those got a scene, and
	   until this line said so both numbers were guesses.  Change-triggered, per
	   recursion level, developer only. */
	{
		static int lastcand[R_MAX_RECURSE], lastdrawn[R_MAX_RECURSE];
		static int lastreported = -1;
		int cand = 0;
		for (j = 0; j < portalbudget[level].numents; j++)
			if (portalbudget[level].ent[j].drawable)
				cand++;

		/* The per-FRAME total is the number that answers "is this the lag", and
		   it is not any one level's count -- it is the whole tree.  Level 0
		   starting again means the previous frame is finished and countable. */
		if (!level)
		{
			if (portalscenes != lastreported)
			{
				lastreported = portalscenes;
				Con_DPrintf("portals: %i scene renders last frame\n", portalscenes);
			}
			portalscenes = 0;
		}

		if (cand != lastcand[level] || portalbudget[level].count != lastdrawn[level])
		{
			lastcand[level] = cand;
			lastdrawn[level] = portalbudget[level].count;
			Con_DPrintf("portals: depth %i, %i in view, %i rendered, %i closed\n",
				level, cand, portalbudget[level].count, cand - portalbudget[level].count);
		}
	}
}

/*
  The full verdict: geometry, then the budget.  Every loop that renders a portal
  or masks one asks this, so all of them agree -- which is the invariant Patch
  206 exists to restore.  A pure table lookup: it must not touch batch->mesh,
  because by the time most callers ask, the shared alias mesh_t describes
  somebody else.
*/
qboolean GLR_PortalWouldDrawAt(batch_t *batch, int level)
{
	int i;
	if (level < 0 || level >= R_MAX_RECURSE || !portalbudget[level].limited)
		return GLR_PortalDrawableAt(batch, level);
	for (i = 0; i < portalbudget[level].count; i++)
		if (portalbudget[level].chosen[i] == batch)
			return true;
	return false;
}

qboolean GLR_PortalWouldDraw(batch_t *batch)
{
	return GLR_PortalWouldDrawAt(batch, r_refdef.recurse);
}

/*
  FTESurf Patch 208: the aperture's screen rectangle, by lookup.

  Same contract as GLR_PortalWouldDrawAt and for the same reason: a pure table
  read that touches no mesh, because by the time this is asked the shared alias
  mesh_t describes whichever batch was built last.  Returning false means "do
  not clip" -- the pre-Patch-208 full-screen render -- and never "cull".
*/
static qboolean GLR_PortalScreenRectAt(batch_t *batch, int level, srect_t *out)
{
	int i;
	if (level < 0 || level >= R_MAX_RECURSE || !portalbudget[level].limited)
		return false;
	for (i = 0; i < portalbudget[level].numents; i++)
	{
		if (portalbudget[level].ent[i].batch != batch)
			continue;
		if (!portalbudget[level].ent[i].haverect)
			return false;
		*out = portalbudget[level].ent[i].rect;
		return true;
	}
	return false;
}

// A Source Water refraction looking out of the pool must render the far-side scene
// in air fog. The water pass still fogs at the interface; keep fog over the full
// distance for geometry drawn directly underwater. Do not apply this to glass,
// mirrors or arbitrary portals just because the eye happens to be in water.
qboolean R_SourceRefractIntoAir(const refdef_t *outer, const batch_t *batch, int portaltype, const plane_t *clip)
{
	// As in GLBE_WaterOtherShares, refraction depth distinguishes Source Water
	// from reflective glass. This also works on a combined capture batch.
	unsigned int flags = batch->shader->flags;
	return outer->sourcewaterfog && !outer->recurse && outer->globalfog.density &&
		portaltype == 3 && batch->ent == &r_worldentity && clip->normal[2] > 0.99f &&
		(flags & SHADER_HASREFRACTDEPTH) && !(flags & (SHADER_HASPORTAL|SHADER_HASRIPPLEMAP));
}

/*FTESurf Patch 2151: a portal door's far view culls to the door's rectangle on screen.
  The far view drew everything in the far eye's whole frustum (upstream's "we can probably scissor a smaller frusum"),
  but its image is only ever seen through the aperture: it is drawn into a screen-sized target the door samples at its
  own screen position (or straight into the framebuffer behind the door's depth mask), with the outer view's projection.
  So its four side planes are rebuilt through the aperture's screen rectangle (every mesh vertex, grown by
  r_portal_aperturecull pixels), which the world walk, the HL2 plugin's leaf/prop culls and the entity culls all read.
  Left alone when a vertex is at or behind the outer eye, the far view has a projection of its own, or the rectangle is
  the whole screen.*/
extern cvar_t r_portal_aperturecull;
extern int SignbitsForPlane (mplane_t *out);
static struct
{
	unsigned int views, culled, off, mesh, proj, behind, whole;
	double area;	//sum of the culled rectangles' share of the screen
} r_apstats;
void R_PortalApertureStats_f(void)
{
	Con_Printf("r_portal_aperturecull %g: %u door views, %u culled (mean rectangle %.1f%% of the screen); kept whole: %u off, %u no mesh, %u other projection, %u vertex behind the eye, %u rectangle is the screen\n",
		r_portal_aperturecull.value, r_apstats.views, r_apstats.culled, r_apstats.culled ? 100 * r_apstats.area / r_apstats.culled : 0,
		r_apstats.off, r_apstats.mesh, r_apstats.proj, r_apstats.behind, r_apstats.whole);
	memset(&r_apstats, 0, sizeof(r_apstats));
}
static void R_PortalApertureFrustum(batch_t *batch, const refdef_t *outer, float *vmat)
{
	float mvp[16], v[4], c[4], k[4], scale, mx, my;
	float x0 = 1, x1 = -1, y0 = 1, y1 = -1;
	int m, i, j;
	mesh_t *mesh;
	entity_t *e = batch->ent;
	mplane_t *p;

	r_apstats.views++;
	if (r_portal_aperturecull.value <= 0 || (r_novis.ival & 4) || r_refdef.frustum_numplanes < 4)
		{ r_apstats.off++; return; }
	if (!batch->mesh || batch->meshes <= batch->firstmesh || outer->pxrect.width < 2 || outer->pxrect.height < 2)
		{ r_apstats.mesh++; return; }
	if (memcmp(outer->m_projection_std, r_refdef.m_projection_std, sizeof(outer->m_projection_std)))
		{ r_apstats.proj++; return; }
	scale = (e && e != &r_worldentity && e->scale > 0) ? e->scale : 1;
	Matrix4_Multiply(outer->m_projection_std, outer->m_view, mvp);
	for (m = batch->firstmesh; m < batch->meshes; m++)
	{
		mesh = batch->mesh[m];
		if (!mesh || !mesh->xyz_array || !mesh->numvertexes)
			{ r_apstats.mesh++; return; }
		for (i = 0; i < mesh->numvertexes; i++)
		{
			if (!e || e == &r_worldentity)
				VectorCopy(mesh->xyz_array[i], v);
			else
				for (j = 0; j < 3; j++)
					v[j] = e->origin[j] + scale * (mesh->xyz_array[i][0]*e->axis[0][j] + mesh->xyz_array[i][1]*e->axis[1][j] + mesh->xyz_array[i][2]*e->axis[2][j]);
			v[3] = 1;
			Matrix4x4_CM_Transform4(mvp, v, c);
			if (c[3] < 1)
				{ r_apstats.behind++; return; }	//at or behind the outer eye: the aperture may fill the screen
			x0 = min(x0, c[0] / c[3]);
			x1 = max(x1, c[0] / c[3]);
			y0 = min(y0, c[1] / c[3]);
			y1 = max(y1, c[1] / c[3]);
		}
	}
	mx = 2 * r_portal_aperturecull.value / outer->pxrect.width;
	my = 2 * r_portal_aperturecull.value / outer->pxrect.height;
	x0 = max(-1, x0 - mx);
	x1 = min(1, x1 + mx);
	y0 = max(-1, y0 - my);
	y1 = min(1, y1 + my);
	if (x0 >= x1 || y0 >= y1 || (x0 <= -1 && x1 >= 1 && y0 <= -1 && y1 >= 1))
		{ r_apstats.whole++; return; }
	r_apstats.culled++;
	r_apstats.area += (x1 - x0) * (y1 - y0) / 4;

	//R_SetFrustum's planes 0-3 (x <= w, x >= -w, y <= w, y >= -w) through the rectangle, for the far view's matrices
	Matrix4_Multiply(r_refdef.m_projection_std, vmat, mvp);
	for (i = 0; i < 4; i++)
	{
		float b = (i == 0) ? x1 : (i == 1) ? x0 : (i == 2) ? y1 : y0;
		float sgn = (i & 1) ? -1 : 1;	//right/top: b*w - x;  left/bottom: x - b*w
		int r = i / 2;
		for (j = 0; j < 4; j++)
			k[j] = sgn * (b * mvp[j*4+3] - mvp[j*4+r]);
		p = &r_refdef.frustum[i];
		scale = DotProduct(k, k);
		if (scale <= 0)
			continue;
		scale = 1 / sqrt(scale);
		VectorScale(k, scale, p->normal);
		p->dist = -k[3] * scale;
		p->type = PLANE_ANYZ;
		p->signbits = SignbitsForPlane(p);
	}
}

//FTESurf Patch 2306: a brush entity's mesh is in the entity's own frame (Source's func_reflective_glass: an
//origin plus faces about it), so its centroid is no PVS point until moved through the entity.
static void R_PortalMeshPointToWorld(const entity_t *e, const vec3_t in, vec3_t out)
{
	vec3_t world;
	float scale;
	int j;
	if (!e || e == &r_worldentity)
	{
		VectorCopy(in, out);
		return;
	}
	scale = (e->scale > 0) ? e->scale : 1;
	for (j = 0; j < 3; j++)
		world[j] = e->origin[j] + scale * (in[0]*e->axis[0][j] + in[1]*e->axis[1][j] + in[2]*e->axis[2][j]);
	VectorCopy(world, out);	//Patch 2353: in and out can be the same PVS point; rotate before overwriting it.
}

float r_portalproj[16];	//FTESurf Patch 1475: the projection the last portal view rendered with (a mirror's is oblique)
qboolean GLR_DrawPortal(batch_t *batch, batch_t **blist, batch_t *depthmasklist[2], int portaltype)
{
	entity_t *view, *surfent;
//	GLdouble glplane[4];
	plane_t plane, oplane;
	float vmat[16];
	refdef_t oldrefdef;
	vec3_t r;
	int i;
	mesh_t *mesh;
	pvsbuffer_t newvis;
	float ivmat[16], trmat[16];
	qboolean seamless = false;	//FTESurf Patch 2151: a door's far view, seen only through the door
	qboolean noclip = r_capturenoclip && (portaltype == 2 || portaltype == 3);	//FTESurf Patch 2505: read once, so a view
	r_capturenoclip = false;	//nested in this one keeps its own cut

	if (!GLR_PortalPlane(batch, &plane, &mesh))
		return false;

	//if we're too far away from the surface, don't draw anything
	if (batch->shader->flags & SHADER_AGEN_PORTAL)
	{
		/*there's a portal alpha blend on that surface, that fades out after this distance*/
		if (DotProduct(r_refdef.vieworg, plane.normal)-plane.dist > batch->shader->portaldist)
			return false;
	}
	/* ---- FTESurf Patch 206: THIS is the transparent square -------------------

	   Every refusal in this function -- no mesh, no xyz_array, the
	   alphagen-portal distance above, and the behind-the-plane test below -- was
	   invisible to the caller, which went on to write the aperture into the
	   depth buffer regardless.  A depth mask with no scene rendered behind it
	   does not hide the portal, it deletes the WALL: the world is rejected
	   there, and since r_clear defaults to 0 and nothing clears colour inside a
	   recursion, what shows through is the PREVIOUS FRAME.  Smeary, not black,
	   which is why it reads as "a square transparency".

	   It bit here and not upstream because a world portal surface is split by
	   SURF_PLANEBACK at load (gl_model.c:3653-3656) and its back side is a
	   different batch that gets culled.  An alias-model aperture with `cull
	   none` is in the list from BOTH sides, so on a map of paired doors roughly
	   half of them are behind you at any instant, and each punched an 88x88 hole
	   in the wall it was set into.

	   Report the refusal.  The caller then masks only what it actually drew. */
	//if we're behind it, then also don't draw anything. for our purposes, behind is when the entire near clipplane is behind.
	if (DotProduct(r_refdef.vieworg, plane.normal)-plane.dist < -r_refdef.mindist)
		return false;

	if (r_refdef.recurse >= R_MAX_RECURSE-1)
	{	/* Out of recursion.  BEM_DEPTHDARK paints the surface black for a shader
		   that has passes and draws nothing at all for a zero-pass portal
		   shader; either way no view was rendered, so it must not be masked. */
		/* FTESurf Patch 210: ...and nothing at all for a SHADER_NODRAW one.  That
		   is the r_portalfbo 0 fallback, whose material keeps its $refraction pass
		   so the FBO route can use it when the cvar is on; painting that pass here
		   would show a stale portal image from some other aperture.  Every other
		   submit path already honours NODRAW; this one, being ours, did not. */
		if (!(batch->shader->flags & SHADER_NODRAW))
		{
			GLBE_SelectMode(BEM_DEPTHDARK);
			GLBE_SubmitBatch(batch);
			GLBE_SelectMode(BEM_STANDARD);
		}
		return false;
	}


	TRACE(("GLR_DrawPortal: portal type %i\n", portaltype));

	oldrefdef = r_refdef;
	r_refdef.recurse+=1;
	//FTESurf Patch 868: each view decides its own sky. The outer view's RDF_SKIPSKY (it drew the 3D
	//sky) made a capture that skips the 3D sky draw no sky chains at all: black.
	r_refdef.flags &= ~RDF_SKIPSKY;
	r_refdef.capturekind = portaltype;	//FTESurf Patch 850: r_skyroomneed tells a water capture from a portal
	if (!portaltype)
		r_refdef.insideportal = true;	//...and from a capture inside one, which inherits its areas

	r_refdef.externalview = true;

	switch(portaltype)
	{
	case 1: /*fbo explicit mirror (fucked depth, working clip plane)*/
		//fixme: pvs is surely wrong?
//		r_refdef.flipcull ^= SHADER_CULL_FLIP;
		R_MirrorMatrix(&plane);
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

		VectorCopy(mesh->xyz_array[0], r_refdef.pvsorigin);
		for (i = 1; i < mesh->numvertexes; i++)
			VectorAdd(r_refdef.pvsorigin, mesh->xyz_array[i], r_refdef.pvsorigin);
		VectorScale(r_refdef.pvsorigin, 1.0/mesh->numvertexes, r_refdef.pvsorigin);
		if (batch->ent && batch->ent != &r_worldentity)
		{	//FTESurf Patch 2306: surf_beyond's hub glass gave (0 0 32), outside the map: the whole map in its reflection
			R_PortalMeshPointToWorld(batch->ent, r_refdef.pvsorigin, r_refdef.pvsorigin);
			VectorMA(r_refdef.pvsorigin, 0.1, plane.normal, r_refdef.pvsorigin);
		}
		//FTESurf Patch 879: a shared capture's meshes span clusters (and heights): the union of the PVS
		//just above each, as the refraction below unions the PVS just under each.
		if (r_capturemergevis && batch->ent == &r_worldentity && cl.worldmodel && cl.worldmodel->funcs.ClusterPVS && !r_novis.ival)
		{
			int clust, j, first = true;
			vec3_t point;
			qbyte *merged = alloca((cl.worldmodel->numclusters>>3)+1);	//each cluster's PVS once
			memset(merged, 0, (cl.worldmodel->numclusters>>3)+1);
			r_refdef.forcevis = false;
			r_refdef.forcedvis = NULL;
			newvis.buffer = alloca(newvis.buffersize=cl.worldmodel->pvsbytes);
			for (i = batch->firstmesh; i < batch->meshes; i++)
			{
				mesh_t *m = batch->mesh[i];
				if (!m->xyz_array || !m->numvertexes || !m->normals_array)
					continue;
				VectorClear(point);
				for (j = 0; j < m->numvertexes; j++)
					VectorAdd(point, m->xyz_array[j], point);
				VectorScale(point, 1.0f/m->numvertexes, point);
				VectorMA(point, 0.1, m->normals_array[0], point);
				clust = cl.worldmodel->funcs.ClusterForPoint(cl.worldmodel, point, NULL);
				if (clust >= 0 && clust < cl.worldmodel->numclusters)
				{
					if (merged[clust>>3] & (1<<(clust&7)))
						continue;
					merged[clust>>3] |= 1<<(clust&7);
				}
				r_refdef.forcedvis = cl.worldmodel->funcs.ClusterPVS(cl.worldmodel, clust, &newvis, first?PVM_REPLACE:PVM_MERGE);
				r_refdef.forcevis = true;
				first = false;
			}
		}
		break;

	case 2:	/*fbo refraction (fucked depth, working clip plane)*/
	case 3:	/*screen copy refraction (screen depth, fucked clip planes)*/
		/*refraction image (same view, just with things culled*/
		r_refdef.externalview = oldrefdef.externalview;
		VectorNegate(plane.normal, plane.normal);
		plane.dist = -plane.dist;

		//use the player's origin for r_viewleaf, because there's not much we can do anyway*/
		VectorCopy(r_origin, r_refdef.pvsorigin);

		if (cl.worldmodel && cl.worldmodel->funcs.ClusterPVS && !r_novis.ival)
		{
			int clust, i, j, first = true;
			float d;
			vec3_t point;
			qbyte *merged = alloca((cl.worldmodel->numclusters>>3)+1);	//FTESurf Patch 879: each cluster's PVS once
			memset(merged, 0, (cl.worldmodel->numclusters>>3)+1);
			r_refdef.forcevis = false;
			r_refdef.forcedvis = NULL;
			newvis.buffer = alloca(newvis.buffersize=cl.worldmodel->pvsbytes);
			for (i = batch->firstmesh; i < batch->meshes; i++)
			{
				mesh = batch->mesh[i];
				if (!mesh->xyz_array || !mesh->numvertexes)	//nettest: skip degenerate meshes — numvertexes==0 would div-by-zero the centroid (VectorScale 1/numvertexes) below and leave forcedvis NULL with forcevis set
					continue;
				r_refdef.forcevis = true;
				VectorClear(point);
				for (j = 0; j < mesh->numvertexes; j++)
					VectorAdd(point, mesh->xyz_array[j], point);
				VectorScale(point, 1.0f/mesh->numvertexes, point);
				if (batch->ent == &r_worldentity && mesh->normals_array)
					VectorMA(point, -0.1, mesh->normals_array[0], point);	//FTESurf Patch 879: past its OWN surface (a shared capture's meshes span heights)
				else
				{
					R_PortalMeshPointToWorld(batch->ent, point, point);	//FTESurf Patch 2306: the plane is the world's
					d = DotProduct(point, plane.normal) - plane.dist;
					d += 0.1;	//an epsilon on the far side
					VectorMA(point, d, plane.normal, point);
				}

				clust = cl.worldmodel->funcs.ClusterForPoint(cl.worldmodel, point, NULL);
				if (clust >= 0 && clust < cl.worldmodel->numclusters)
				{
					if (merged[clust>>3] & (1<<(clust&7)))
						continue;
					merged[clust>>3] |= 1<<(clust&7);
				}
				r_refdef.forcedvis = cl.worldmodel->funcs.ClusterPVS(cl.worldmodel, clust, &newvis, first?PVM_REPLACE:PVM_MERGE);
				first = false;
			}
//			memset(newvis, 0xff, pvsbytes);
		}
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
		if (R_SourceRefractIntoAir(&oldrefdef, batch, portaltype, &plane))
		{
			CL_BlendFog(&r_refdef.globalfog, &cl.oldfog[FOGTYPE_AIR], realtime, &cl.fog[FOGTYPE_AIR]);
			r_refdef.sourcewaterfog = false;
		}
		break;

	case 0:		/*q3 portal*/
	default:
#ifdef CSQC_DAT
		{
			plane_t exitclip;
			if (CSQC_SetupToRenderPortal(batch->ent->keynum, &exitclip))
			{
				Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
				if (DotProduct(exitclip.normal, exitclip.normal) > 0.99f)
					plane = exitclip;
				else
				{
					oplane = plane;
					// Transform the old surface plane into the new view matrix.
					Matrix4_Invert(r_refdef.m_view, ivmat);
					Matrix4_Multiply(ivmat, vmat, trmat);
					plane.normal[0] = -(oplane.normal[0] * trmat[0] + oplane.normal[1] * trmat[1] + oplane.normal[2] * trmat[2]);
					plane.normal[1] = -(oplane.normal[0] * trmat[4] + oplane.normal[1] * trmat[5] + oplane.normal[2] * trmat[6]);
					plane.normal[2] = -(oplane.normal[0] * trmat[8] + oplane.normal[1] * trmat[9] + oplane.normal[2] * trmat[10]);
					plane.dist = -oplane.dist + trmat[12]*oplane.normal[0] + trmat[13]*oplane.normal[1] + trmat[14]*oplane.normal[2];
				}

				if (Cvar_Get("temp_useplaneclip", "1", 0, "temp")->ival)
					portaltype = 1;	//make sure the near clipplane is used.
				seamless = true;
				break;
			}
		}
#endif
		surfent = batch->ent;
		if (batch->ent->keynum)
			view = R_FindPortalCamera(batch->ent);
		else
		{
			view = R_NearestPortal(&plane);
			if (view)
			{	//for q3bsps where the portal surface is embedded in the bsp itself, we need an extra leyer of indirection.
				entity_t *oc = R_FindPortalCamera(view);
				if(oc)
				{
					surfent = view;
					view = oc;
				}
			}
		}

		if (view && view->rtype == RT_PORTALCAMERA)
		{	//q1-style portal, where the portal is defined via attachments
			//the portal plane itself is assumed to be facing directly forwards from the entity that we're drawing, and with the same origin.
			oplane = plane;

			TransformCoord(r_refdef.vieworg, surfent->axis, surfent->origin, view->axis, view->origin, r_refdef.vieworg);
			TransformDir(vpn, surfent->axis, view->axis, vpn);
			TransformDir(vright, surfent->axis, view->axis, vright);
			TransformDir(vup, surfent->axis, view->axis, vup);

			//transform the old surface plane into the new view matrix
			Matrix4_Invert(r_refdef.m_view, ivmat);
			Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
			Matrix4_Multiply(ivmat, vmat, trmat);
			plane.normal[0] = -(oplane.normal[0] * trmat[0] + oplane.normal[1] * trmat[1] + oplane.normal[2] * trmat[2]);
			plane.normal[1] = -(oplane.normal[0] * trmat[4] + oplane.normal[1] * trmat[5] + oplane.normal[2] * trmat[6]);
			plane.normal[2] = -(oplane.normal[0] * trmat[8] + oplane.normal[1] * trmat[9] + oplane.normal[2] * trmat[10]);
			plane.dist = -oplane.dist + trmat[12]*oplane.normal[0] + trmat[13]*oplane.normal[1] + trmat[14]*oplane.normal[2];

			portaltype = 1;	//make sure the near clipplane is used.
			seamless = true;
			break;
		}

		//portal surfaces with the same origin+oldorigin are explicit mirrors, and skipped in this case.
		if (view && view->rtype == RT_PORTALSURFACE && !VectorCompare(view->origin, view->oldorigin))
		{	//q3-style portal, where a single entity provides orientation+two origins
			float d;
			vec3_t paxis[3], porigin, vaxis[3], vorg;

			oplane = plane;

			/*calculate where the surface is meant to be*/
			VectorCopy(mesh->normals_array[0], paxis[0]);
			PerpendicularVector(paxis[1], paxis[0]);
			CrossProduct(paxis[0], paxis[1], paxis[2]);
			d = DotProduct(view->origin, plane.normal) - plane.dist;
			VectorMA(view->origin, -d, paxis[0], porigin);

			/*grab the camera origin*/
			VectorNegate(view->axis[0], vaxis[0]);
			VectorNegate(view->axis[1], vaxis[1]);
			VectorCopy(view->axis[2], vaxis[2]);
			VectorCopy(view->oldorigin, vorg);

			VectorCopy(vorg, r_refdef.pvsorigin);

			/*rotate it a bit*/
			if (view->framestate.g[FS_REG].frame[1])	//oldframe
			{
				if (view->framestate.g[FS_REG].frame[0])	//newframe
					d = realtime * view->framestate.g[FS_REG].frame[0];	//newframe
				else
					d = view->skinnum + sin(realtime)*4;
			}
			else
				d = view->skinnum;

			if (d)
			{
				vec3_t rdir;
				VectorCopy(vaxis[1], rdir);
				RotatePointAroundVector(vaxis[1], vaxis[0], rdir, d);
				CrossProduct(vaxis[0], vaxis[1], vaxis[2]);
			}

			TransformCoord(oldrefdef.vieworg, paxis, porigin, vaxis, vorg, r_refdef.vieworg);
			TransformDir(vpn, paxis, vaxis, vpn);
			TransformDir(vright, paxis, vaxis, vright);
			TransformDir(vup, paxis, vaxis, vup);
			Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

			//transform the old surface plane into the new view matrix
			if (Matrix4_Invert(r_refdef.m_view, ivmat))
			{
				Matrix4_Multiply(ivmat, vmat, trmat);
				plane.normal[0] = -(oplane.normal[0] * trmat[0] + oplane.normal[1] * trmat[1] + oplane.normal[2] * trmat[2]);
				plane.normal[1] = -(oplane.normal[0] * trmat[4] + oplane.normal[1] * trmat[5] + oplane.normal[2] * trmat[6]);
				plane.normal[2] = -(oplane.normal[0] * trmat[8] + oplane.normal[1] * trmat[9] + oplane.normal[2] * trmat[10]);
				plane.dist = -oplane.dist + trmat[12]*oplane.normal[0] + trmat[13]*oplane.normal[1] + trmat[14]*oplane.normal[2];
				portaltype = 1;
			}
			seamless = true;
			break;
		}
		//fixme: q3 gamecode has explicit mirrors. we 'should' just ignore the surface if we've not seen it yet.

		//a portal with no portal entity, or a portal rentity with an origin equal to its oldorigin, is a mirror.
		R_MirrorMatrix(&plane);
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

		VectorCopy(mesh->xyz_array[0], r_refdef.pvsorigin);
		for (i = 1; i < mesh->numvertexes; i++)
			VectorAdd(r_refdef.pvsorigin, mesh->xyz_array[i], r_refdef.pvsorigin);
		VectorScale(r_refdef.pvsorigin, 1.0/mesh->numvertexes, r_refdef.pvsorigin);
		R_PortalMeshPointToWorld(batch->ent, r_refdef.pvsorigin, r_refdef.pvsorigin);	//FTESurf Patch 2306

		portaltype = 1;
		break;
	}

	/*FIXME: can we get away with stenciling the screen?*/
	/*Add to frustum culling instead of clip planes?*/
/*	if (qglClipPlane && portaltype)
	{
		GLdouble glplane[4];
		glplane[0] = plane.normal[0];
		glplane[1] = plane.normal[1];
		glplane[2] = plane.normal[2];
		glplane[3] = plane.dist;
		qglClipPlane(GL_CLIP_PLANE0, glplane);
		qglEnable(GL_CLIP_PLANE0);
	}
*/	//fixme: we can probably scissor a smaller frusum
	R_SetFrustum (r_refdef.m_projection_std, vmat);
	if (seamless)
		R_PortalApertureFrustum(batch, &oldrefdef, vmat);	//FTESurf Patch 2151
	if (r_refdef.frustum_numplanes < MAXFRUSTUMPLANES && !noclip)
	{
		extern int SignbitsForPlane (mplane_t *out);
		mplane_t fp;
		VectorCopy(plane.normal, fp.normal);
		fp.dist = plane.dist;

//		if (DotProduct(fp.normal, vpn) < 0)
//		{
//			VectorNegate(fp.normal, fp.normal);
//			fp.dist *= -1;
//		}

		fp.type = PLANE_ANYZ;
		fp.signbits = SignbitsForPlane (&fp);

		if (portaltype == 1 || portaltype == 2)
			R_ObliqueNearClip(vmat, &fp);

		//our own culling should be an epsilon forwards so we don't still draw things behind the line due to precision issues.
		fp.dist += 0.01;
		r_refdef.frustum[r_refdef.frustum_numplanes++] = fp;
	}
#if 1
	if (depthmasklist && r_portaldebug.ival != 3)
	{
		/*draw already-drawn portals as depth-only, to ensure that their contents are not harmed*/
		/*we can only do this AFTER the oblique perspective matrix is calculated, to avoid depth inconsistancies, while we still have the old view matrix*/
		int i;
		batch_t *dmask = NULL;
		if (qglLoadMatrixf)
		{
			qglMatrixMode(GL_PROJECTION);
			qglLoadMatrixf(r_refdef.m_projection_std);
			qglMatrixMode(GL_MODELVIEW);
		}
		//portals to mask are relative to the old view still.
		currententity = NULL;
		if (gl_config.arb_depth_clamp)
			qglEnable(GL_DEPTH_CLAMP_ARB);	//ignore the near clip plane(ish), this means nearer portals can still mask further ones.
		GL_ForceDepthWritable();
		GLBE_SelectMode(BEM_DEPTHONLY);
		for (i = 0; i < 2; i++)
		{
			for (dmask = depthmasklist[i]; dmask; dmask = dmask->next)
			{
				if (dmask == batch)
					continue;
//				if (dmask->meshes == dmask->firstmesh)
//					continue;
				/* FTESurf Patch 206: mask only the portals that are themselves
				   being rendered in the OUTER view (this loop still runs under
				   the old matrices, which is why it is here and not later).

				   The comment above calls this list "already-drawn portals"; it
				   is not, it is every portal.  Masking one that will never be
				   drawn stencils its aperture out of this scene AND out of every
				   other portal's scene, so a failed aperture cannot be painted
				   by anything at all -- it is locked open as a hole through all
				   eighteen passes.  That is the second half of the transparent
				   square, and it is why the symptom survived being looked at
				   from several angles.

				   oldrefdef.recurse, not r_refdef.recurse: this loop runs after
				   the increment but still under the outer view. */
				if (!GLR_PortalWouldDrawAt(dmask, oldrefdef.recurse))
					continue;
				/* FTESurf Patch 203: build it first.  This loop submits the OTHER
				   portal batches, which nothing has built -- an alias batch's mesh
				   is NULL until buildmeshes runs, and GLBE_SubmitBatch's no-vbo
				   path dereferences mesh[0] immediately (gl_backend.c:5728).  That
				   is the crash: an alias-model portal took the renderer out on the
				   first frame one was visible.

				   Rebuilding rather than merely skipping also fixes what would
				   otherwise be a silent wrong answer.  R_GAlias_DrawBatch hands
				   every alias batch a pointer to ONE file-static mesh_t
				   (gl_alias.c:1934-1935, 1967) which is only valid between its own
				   build and its own submit -- so eighteen already-built portal
				   batches would all describe whichever was built last, and the
				   depth mask would cover one doorway eighteen times.
				   Build-then-submit in step is the discipline
				   GLBE_SubmitMeshesSortList already keeps for the same reason. */
				if (dmask->buildmeshes)
					dmask->buildmeshes(dmask);
				if (!dmask->mesh || dmask->meshes == dmask->firstmesh)
					continue;
				GLBE_SubmitBatch(dmask);
			}
		}
		GLBE_SelectMode(BEM_STANDARD);
		if (gl_config.arb_depth_clamp)
			qglDisable(GL_DEPTH_CLAMP_ARB);

		currententity = NULL;
	}
#endif
//	r_refdef = oldrefdef;
//	return;

	//now determine the stuff the backend will use.
	memcpy(r_refdef.m_view, vmat, sizeof(float)*16);
	VectorAngles(vpn, vup, r_refdef.viewangles, false);
	VectorCopy(r_refdef.vieworg, r_origin);

	//determine r_refdef.flipcull & SHADER_CULL_FLIP based upon whether right is right or not.
	CrossProduct(vpn, vup, r);
	if (DotProduct(r, vright) < 0)
		r_refdef.flipcull |= SHADER_CULL_FLIP;
	else
		r_refdef.flipcull &= ~SHADER_CULL_FLIP;
	if (r_refdef.m_projection_std[5]<0)
		r_refdef.flipcull ^= SHADER_CULL_FLIP;

	/* ---- FTESurf Patch 208: CONTAINMENT ---------------------------------------

	   Below this line the recursed frame may only touch the aperture's own
	   pixels.  This is the answer to "the portal covers the whole wall, and not
	   the doorway".

	   Measured rather than reasoned: r_portaldebug 1 skips exactly the
	   R_RenderScene below and nothing else, and on surf_kitsune's exit doorway
	   that alone brings the entire missing wall back.  So the far scene's colour
	   IS the thing covering the wall.  FTE paints it over the whole screen --
	   there is no scissor and no stencil anywhere in this path, only the FIXME
	   further up this function -- and trusts SHADER_SORT_OPAQUE, which comes
	   later, to repaint everywhere except the hole.  Where that repaint does not
	   happen, the far room keeps the wall.  Clipping the far scene to the
	   doorway makes the question moot instead of answering it, which is the
	   honest description of this patch: it CONTAINS the repaint bug rather than
	   curing it, and r_portalscissor 0 is how you get the raw symptom back.

	   A rectangle is a bounding box, so a yawed door leaves the corners of its
	   projected trapezoid reachable.  Accepted deliberately: a stencil would be
	   exact but this backend tracks neither scissor nor stencil state
	   (gl_shadow.c says so), and stencil shadows contend for the buffer inside
	   this very recursion.

	   depthmasklist is the gate, and it is exact rather than approximate: of
	   GLR_DrawPortal's five call sites only GLBE_SubmitMeshesPortals passes a
	   list; the four GLBE_GenerateBatchTextures FBO paths pass NULL.  So the
	   clip arms only on the main framebuffer -- the path with the leak, and the
	   only one whose portalbudget table was built for this view, so a stale
	   table can never be consulted. */
	if (depthmasklist)
	{
		srect_t ap;
		if (GLR_PortalScreenRectAt(batch, oldrefdef.recurse, &ap))
		{
			if (oldrefdef.portalclip)
			{	/*a portal seen THROUGH a portal: narrow, never widen.  Both
				  rectangles are in the same screen space because R_SetupGL's
				  viewport block is gated on !r_refdef.recurse, so pxrect is
				  still the outermost view's.*/
				float x2 = ap.x + ap.width, y2 = ap.y + ap.height;
				if (x2 > oldrefdef.portalcliprect[0] + oldrefdef.portalcliprect[2])
					x2 = oldrefdef.portalcliprect[0] + oldrefdef.portalcliprect[2];
				if (y2 > oldrefdef.portalcliprect[1] + oldrefdef.portalcliprect[3])
					y2 = oldrefdef.portalcliprect[1] + oldrefdef.portalcliprect[3];
				if (ap.x < oldrefdef.portalcliprect[0]) ap.x = oldrefdef.portalcliprect[0];
				if (ap.y < oldrefdef.portalcliprect[1]) ap.y = oldrefdef.portalcliprect[1];
				ap.width  = (x2 > ap.x) ? x2 - ap.x : 0;
				ap.height = (y2 > ap.y) ? y2 - ap.y : 0;
			}
			r_refdef.portalclip = true;
			r_refdef.portalcliprect[0] = ap.x;
			r_refdef.portalcliprect[1] = ap.y;
			r_refdef.portalcliprect[2] = ap.width;
			r_refdef.portalcliprect[3] = ap.height;
			r_refdef.portalclippx[0] = r_refdef.pxrect.x;
			r_refdef.portalclippx[1] = r_refdef.pxrect.y;
			r_refdef.portalclippx[2] = r_refdef.pxrect.width;
			r_refdef.portalclippx[3] = r_refdef.pxrect.maxheight;
		}
		//else: no measurable rectangle for this door, so this view inherits
		//whatever the parent had -- which for the outermost level is nothing,
		//i.e. exactly the old behaviour.
		BE_Scissor(NULL);	//resolves against r_refdef; see GLBE_ApplyScissor
	}

	/*
	  FTESurf Patch 287 -- THE FAR SIDE IS IN A DIFFERENT AREA THAN THE NEAR SIDE.

	  r_refdef.vieworg has been moved to the far end of the link above
	  (TransformCoord, :1838), but areabits has not been recomputed for it.  It is
	  derived from vieworg and then LATCHED by areabitsknown -- r_surf.c:3676 for
	  the engine's own loaders, mod_vbsp.c:7409 for Source -- so leaving the latch
	  set makes the recursed view reuse the areabits of the room the player is
	  standing in.  VBSP_RecursiveWorldNode then refuses every leaf whose area is
	  not reachable from THERE (mod_vbsp.c:6994), and a doorway whose far side
	  lives in another area draws nothing at all.

	  Measured on surf_kitsune's exit doorway, developer 1:

	      [world] recurse 0: area  4 cluster  68 vis yes ->  99 meshes  (the room)
	      [world] recurse 1: area  6 cluster  99 vis yes -> 270 meshes  (skyroom)
	      [world] recurse 1: area 11 cluster 131 vis yes ->   0 meshes  (the door)

	  `vis yes` and a real cluster, and still nothing queued -- because the near
	  view reported "area 6 of 13: 1 area(s) reachable" and area 11 was not it.
	  The FBO read back as (0,0,0,255) throughout, which is the same fact from the
	  other end.

	  R_DrawSkyroom has cleared this latch since it was written (gl_warp.c:365,
	  "recalculate areas clientside") and that is exactly why the 3D skybox in the
	  middle row draws and the portal in the bottom row does not.  This is that
	  line, for portals.

	  Safe against leaking into the parent: r_refdef is restored wholesale from
	  oldrefdef at :2085 below, and areabits/areabitsknown are members of it, so
	  the near view's areas are put back with everything else.  A map with no
	  areas has one area reachable from anywhere and is unaffected either way.
	*/
	if (r_portalareas.ival)
		r_refdef.areabitsknown = false;

	Surf_SetupFrame();
	//FIXME: just call Surf_DrawWorld instead?
	if (r_portaldebug.ival != 1)	//P206 bisect: aperture drawn, nothing rendered through it
		R_RenderScene(NULL);
//	if (qglClipPlane)
//		qglDisable(GL_CLIP_PLANE0);

	if (r_portaldrawplanes.ival)
	{
		//the front of the plane should generally point away from the camera, and will be drawn in bright green. woo
		CL_DrawDebugPlane(plane.normal, plane.dist+0.01, 0.0, 0.5, 0.0, false);
		CL_DrawDebugPlane(plane.normal, plane.dist-0.01, 0.0, 0.5, 0.0, false);
		//the back of the plane points towards the camera, and will be drawn in blue, for the luls
		VectorNegate(plane.normal, plane.normal);
		plane.dist *= -1;
		CL_DrawDebugPlane(plane.normal, plane.dist+0.01, 0.0, 0.0, 0.2, false);
		CL_DrawDebugPlane(plane.normal, plane.dist-0.01, 0.0, 0.0, 0.2, false);
	}


	memcpy(r_portalproj, r_refdef.m_projection_std, sizeof(r_portalproj));
	r_refdef = oldrefdef;
	/* FTESurf Patch 208: restore THEN resolve, in that order -- the restore is
	   what puts the parent's clip (or none) back in r_refdef, and this call is
	   what makes the GL state agree with it again.  There is no early return
	   between the arming block above and here. */
	if (depthmasklist)
		BE_Scissor(NULL);

	/*broken stuff*/
	AngleVectors (r_refdef.viewangles, vpn, vright, vup);
	VectorCopy (r_refdef.vieworg, r_origin);
#ifdef RTLIGHTS
	{
		extern qboolean r_fakeshadows;
		if (r_fakeshadows)
			Sh_NestedViewDone();	//FTESurf Patch 2145: the main view's sun cascades again, not the portal's (needs r_origin/vpn back)
	}
#endif

	GLBE_SelectEntity(&r_worldentity);

	GL_CullFace(0);//make sure flipcull reversion takes effect

	TRACE(("GLR_DrawPortal: portal drawn\n"));

#ifdef warningmsg
#pragma warningmsg("warning: there's a bug with rtlights in portals, culling is broken or something. May also be loading the wrong matrix")
#endif
	currententity = NULL;
	portalscenes++;	//P206: counted where it happened, not where it was intended
	return true;
}


/*
=============
R_Clear
=============
*/
int gldepthfunc = GL_LEQUAL;
qboolean depthcleared;
qboolean r_voidcleared;	//FTESurf Patch 1627: this frame's primary view cleared for the void overview (gl_backend.c skips the sky)
void R_Clear (qboolean fbo)
{
	// P1345: forced void visibility leaves uncovered pixels, even with decoration on.
	// Clear both modes consistently; never erase another seat, eye, inset or target.
	qboolean clearoverview = false;
	model_t *w = cl.worldmodel;
	int cluster, area;
	unsigned int contents;
	if (!r_secondaryview && cl.splitclients <= 1 && r_refdef.stereomethod == STEREO_OFF &&
		cls.state == ca_active && !r_refdef.recurse &&
		(!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")) &&	//P1627: r_renderscale's main target, as Surf_WorldOnlyView
		!(r_refdef.flags & RDF_NOWORLDMODEL) && r_voidvis.ival && r_refdef.playerview &&
		(r_refdef.playerview->pmovetype == PM_SPECTATOR || r_refdef.playerview->pmovetype == PM_OLD_SPECTATOR) &&
		w && w->loadstate == MLS_LOADED && w->funcs.InfoForPoint)
	{
		extern qboolean Surf_VoidNear(const vec3_t org);
		w->funcs.InfoForPoint(w, r_refdef.vieworg, &area, &cluster, &contents);
		clearoverview = (cluster == -1) && !Surf_VoidNear(r_refdef.vieworg);	//FTESurf Patch 1627: as Surf_SetupFrame decides
	}
	if (!r_refdef.recurse)
		r_voidcleared = clearoverview && r_voidview;
	/*tbh, this entire function should be in the backend*/
	{
		if (!depthcleared || fbo || clearoverview)
		{
			GL_ForceDepthWritable();
			//we no longer clear colour here. we only ever (need to) do that at the start of the frame, and this point can be called multiple times per frame.
			//for performance, we clear the depth at the same time we clear colour, so we can skip clearing depth here the first time around each frame.
			//but for multiple scenes, we do need to clear depth still.
			//fbos always get cleared depth, just in case (colour fbos may contain junk, but hey).
			if (clearoverview || (fbo && r_clear.ival) || r_refdef.stereomethod==STEREO_RED_BLUE||r_refdef.stereomethod==STEREO_RED_GREEN)
			{
				qglClearColor(0, 0, 0, 1);
				qglClear (GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
			}
			else
				qglClear (GL_DEPTH_BUFFER_BIT);
		}
		if (!fbo)
			depthcleared = false;
		gldepthmin = 0;
		gldepthmax = 1;
		gldepthfunc=GL_LEQUAL;
	}
}

#if 0
void GLR_SetupFog (void)
{
	if (r_viewleaf)// && r_viewcontents != FTECONTENTS_EMPTY)
	{
		//	static fogcolour;
		float fogcol[4]={0};
		float fogperc;
		float fogdist;

		fogperc=0;
		fogdist=512;
		switch(r_viewcontents)
		{
		case FTECONTENTS_WATER:
			fogcol[0] = 64/255.0;
			fogcol[1] = 128/255.0;
			fogcol[2] = 192/255.0;
			fogperc=0.2;
			fogdist=512;
			break;
		case FTECONTENTS_SLIME:
			fogcol[0] = 32/255.0;
			fogcol[1] = 192/255.0;
			fogcol[2] = 92/255.0;
			fogperc=1;
			fogdist=256;
			break;
		case FTECONTENTS_LAVA:
			fogcol[0] = 192/255.0;
			fogcol[1] = 32/255.0;
			fogcol[2] = 64/255.0;
			fogperc=1;
			fogdist=128;
			break;
		default:
			fogcol[0] = 192/255.0;
			fogcol[1] = 192/255.0;
			fogcol[2] = 192/255.0;
			fogperc=1;
			fogdist=1024;
			break;
		}
		if (fogperc)
		{
			qglFogi(GL_FOG_MODE, GL_LINEAR);
			qglFogfv(GL_FOG_COLOR, fogcol);
			qglFogf(GL_FOG_DENSITY, fogperc);
			qglFogf(GL_FOG_START, 1);
			qglFogf(GL_FOG_END, fogdist);
			qglEnable(GL_FOG);
		}
	}
}
#endif

static void R_RenderMotionBlur(void)
{
#if !defined(ANDROID)
	int vwidth = 1, vheight = 1;
	float vs, vt, cs, ct;
	shader_t *shader;

	//figure out the size of our texture.
	if (sh_config.texture_non_power_of_two_pic)
	{	//we can use any size, supposedly
		vwidth = vid.pixelwidth;
		vheight = vid.pixelheight;
	}
	else
	{	//limit the texture size to square and use padding.
		while (vwidth < vid.pixelwidth)
			vwidth *= 2;
		while (vheight < vid.pixelheight)
			vheight *= 2;
	}

	//blend the last frame onto the scene
	//the maths is because our texture is over-sized (must be power of two)
	cs = vs = (float)vid.pixelwidth / vwidth * 0.5;
	ct = vt = (float)vid.pixelheight / vheight * 0.5;
	vs *= gl_motionblurscale.value;
	vt *= gl_motionblurscale.value;

	//render using our texture
	shader = R_RegisterShader("postproc_motionblur", SUF_NONE,
		"{\n"
			"program default2d\n"
			"{\n"
				"map $sourcecolour\n"
				"blendfunc blend\n"
			"}\n"
		"}\n"
		);
	GLBE_FBO_Sources(sceneblur_texture, r_nulltex);
	R2D_ImageColours(1, 1, 1, gl_motionblur.value);
	R2D_Image(0, 0, vid.width, vid.height, cs-vs, ct+vt, cs+vs, ct-vt, shader);
	GLBE_RenderToTextureUpdate2d(false);

	//grab the current image so we can feed that back into the next frame.
	GL_MTBind(0, GL_TEXTURE_2D, sceneblur_texture);
	//copy the image into the texture so that we can play with it next frame too!
	qglCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, vwidth, vheight, 0);
	qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
#endif
}

#if 1
#include "shader.h"
/*FIXME: we could use geometry shaders to draw to all 6 faces at once*/
qboolean R_RenderScene_Cubemap(void)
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

	shader_t *shader;
	int facemask;
	extern cvar_t r_projection;
	int oldfbo = -1;
	qboolean usefbo = true;		//this appears to be a 20% speedup in my tests.
	qboolean fboreset = false;
	int osm = r_refdef.stereomethod;
	int ofbpwidth = vid.fbpwidth, ofbpheight = vid.fbpheight;	//FTESurf Patch 1470: the view's target
	float dx, dy, dw, dh;

	/*needs glsl*/
	if (!gl_config.arb_shader_objects)
		return false;

	if (!*ffov.string || !strcmp(ffov.string, "0"))
		ffov.value = scr_fov.value;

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

	//FIXME: we should be able to rotate the view

	vrect = r_refdef.vrect;
	prect = r_refdef.pxrect;
//	prect.x = (vrect.x * vid.pixelwidth)/vid.width;
//	prect.width = (vrect.width * vid.pixelwidth)/vid.width;
//	prect.y = (vrect.y * vid.pixelheight)/vid.height;
//	prect.height = (vrect.height * vid.pixelheight)/vid.height;

	if (sh_config.texture_non_power_of_two_pic)
	{
		if (usefbo)
		{
			cmapsize = prect.width > prect.height?prect.width:prect.height;
			if (cmapsize > 4096)//sh_config.texture_maxsize)
				cmapsize = 4096;//sh_config.texture_maxsize;
		}
		else
			cmapsize = prect.width < prect.height?prect.width:prect.height;
	}
	else if (!usefbo)
	{
		while (cmapsize > prect.width || cmapsize > prect.height)
		{
			cmapsize /= 2;
		}
	}

	r_refdef.flags |= RDF_FISHEYE;
	if (usefbo)
		vid.fbpwidth = vid.fbpheight = cmapsize;

	//FIXME: gl_max_size

	VectorCopy(r_refdef.vieworg, saveorg);
	VectorCopy(r_refdef.viewangles, saveang);
	saveang[2] = 0;

	r_refdef.stereomethod = STEREO_OFF;

	if (!TEXVALID(scenepp_postproc_cube) || cmapsize != scenepp_postproc_cube_size)
	{
		if (!TEXVALID(scenepp_postproc_cube))
		{
			scenepp_postproc_cube = Image_CreateTexture("***fish***", NULL, IF_TEXTYPE_CUBE|IF_RENDERTARGET|IF_CLAMP|IF_LINEAR);
			qglGenTextures(1, &scenepp_postproc_cube->num);
		}
		else
		{
			qglDeleteTextures(1, &scenepp_postproc_cube->num);
			scenepp_postproc_cube->num = 0;
			GL_MTBind(0, GL_TEXTURE_CUBE_MAP_ARB, scenepp_postproc_cube);
			qglGenTextures(1, &scenepp_postproc_cube->num);
		}

		GL_MTBind(0, GL_TEXTURE_CUBE_MAP_ARB, scenepp_postproc_cube);
		//FTESurf Patch 1470: storage only. A copy reads the bound framebuffer, which is Patch 1260's multisampled
		//scene target under vid_multisample: INVALID_OPERATION, no faces, every face's FBO incomplete.
		for (i = 0; i < 6; i++)
			if (usefbo)
				qglTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB + i, 0, GL_RGBA, cmapsize, cmapsize, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);	//unsized: GLES2 too
			else
				qglCopyTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB + i, 0, GL_RGB, 0, 0, cmapsize, cmapsize, 0);
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_ARB, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_ARB, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_ARB, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_ARB, GL_TEXTURE_MIN_FILTER, GL_LINEAR);

		scenepp_postproc_cube_size = cmapsize;

		fboreset = true;
	}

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
		if (!(facemask & (1<<i)))
			continue;

		if (usefbo)
		{
			int r = GLBE_FBO_Update(&fbo_postproc_cube, FBO_RB_DEPTH|(fboreset?FBO_RESET:0), &scenepp_postproc_cube, 1, r_nulltex,  cmapsize, cmapsize, i);
			fboreset = false;
			if (oldfbo < 0)
				oldfbo = r;
		}

		r_refdef.fov_x = 90;
		r_refdef.fov_y = 90;
		r_refdef.viewangles[0] = saveang[0]+ang[i][0];
		r_refdef.viewangles[1] = saveang[1]+ang[i][1];
		r_refdef.viewangles[2] = saveang[2]+ang[i][2];

		R_Clear (usefbo);

		GL_SetShaderState2D(false);

		// render normal view
		R_RenderScene (NULL);

		if (!usefbo)
		{
			GL_MTBind(0, GL_TEXTURE_CUBE_MAP_ARB, scenepp_postproc_cube);
			qglCopyTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB + i, 0, 0, 0, 0, vid.fbpheight - (prect.y + cmapsize), cmapsize, cmapsize);
		}
	}

	if (usefbo)
		GLBE_FBO_Pop(oldfbo);

	//FTESurf Patch 1470: RDF_FISHEYE is in RDF_ALLPOSTPROC but no R_RenderPostProcess pass clears it, so left set it
	//reads as a pass still to come to every pass after it.
	r_refdef.flags &= ~RDF_FISHEYE;
	r_refdef.vrect = vrect;
	r_refdef.pxrect = prect;
	VectorCopy(saveorg, r_refdef.vieworg);
	r_refdef.stereomethod = osm;

	//GL_ViewportUpdate();
	GL_Set2D(false);
	//FTESurf Patch 1470: on the post-process path the target is the view's own (render scale included) with the view
	//at its origin, where GL_Set2D set the window's viewport: fill the target, as R_RenderPostProcess does.
	dx = vrect.x;
	dy = vrect.y;
	dw = vrect.width;
	dh = vrect.height;
	if (r_refdef.flags & RDF_RENDERSCALE)
	{
		qglViewport(0, 0, ofbpwidth, ofbpheight);
		dx = dy = 0;
		dw = vid.fbvwidth;
		dh = vid.fbvheight;
	}
	// go 2d
/*	qglMatrixMode(GL_PROJECTION);
	qglPushMatrix();
	qglLoadIdentity ();
	qglOrtho  (0, vid.width, vid.height, 0, -99999, 99999);
	qglMatrixMode(GL_MODELVIEW);
	qglPushMatrix();
	qglLoadIdentity ();
*/
	R2D_ProjectionImage(dx, dy, dw, dh, vrect.width, vrect.height, shader);

	if (R2D_Flush)
		R2D_Flush();

	//revert the matricies
/*	qglMatrixMode(GL_PROJECTION);
	qglPopMatrix();
	qglMatrixMode(GL_MODELVIEW);
	qglPopMatrix();
*/
	return true;
}
#endif

void GL_LateWarp2_SceneSize(unsigned int *w, unsigned int *h);
texid_t R_RenderPostProcess (texid_t sourcetex, texid_t sourcedepth, int type, shader_t *shader, char *restexname)
{
	if (r_refdef.flags & type)
	{
		extern cvar_t r_capturelog;
		if (r_capturelog.ival && !r_refdef.recurse && TEXVALID(sourcetex))
		{
			const char *pass = type == RDF_BLOOM ? "bloom" : type == RDF_COLOURCORRECT ? "colour-grade" : type == RDF_ANTIALIAS ? "fxaa" :
				type == RDF_SCENEGAMMA ? "scene-gamma" : type == RDF_WATERWARP ? "water-warp" : "custom";
			Con_Printf("[capture] GL post %s %ix%i -> %ix%i\n", pass, sourcetex->width, sourcetex->height,
				(int)((r_refdef.vrect.width * vid.pixelwidth) / vid.width), (int)((r_refdef.vrect.height * vid.pixelheight) / vid.height));
			if (type == RDF_WATERWARP && shader && !strncmp(shader->name, "ftesurf/uw/", 11) && R2D_ImageReady(shader))
				Con_Printf("[capture] GL source-overlay %s\n", shader->name);
		}
		r_refdef.flags &= ~type;

		if (r_refdef.flags & RDF_ALLPOSTPROC)
		{	//there's other post-processing passes that still need to be applied.
			//thus we need to write this output to a texture.
			unsigned int w = (r_refdef.vrect.width * vid.pixelwidth) / vid.width;
			unsigned int h = (r_refdef.vrect.height * vid.pixelheight) / vid.height;
			GL_LateWarp2_SceneSize(&w, &h);
			if (R2D_Flush)
				R2D_Flush();
			GLBE_FBO_Sources(sourcetex, sourcedepth);
			// Keep the graded scene precise through exposure; never expand an 8-bit grade.
			sourcetex = R2D_RT_Configure(restexname, w, h,
				(sh_config.texfmt[PTI_RGBA16F] && ((r_refdef.flags & RDF_SCENEGAMMA) || shader == scenepp_gamma || sourcetex->format == PTI_RGBA16F || sourcetex->format == PTI_RGBA32F)) ? PTI_RGBA16F : TF_RGBA32,
				RT_IMAGEFLAGS);
			GLBE_FBO_Update(&fbo_postproc, 0, &sourcetex, 1, r_nulltex, w, h, 0);
			qglViewport(0,0,w,h);
			R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, shader);
			if (R2D_Flush)
				R2D_Flush();
			GLBE_RenderToTextureUpdate2d(true);
		}
		else
		{	//yay, dump it to the screen
			//update stuff now that we're not rendering the 3d scene
			if (R2D_Flush)
				R2D_Flush();
			GLBE_FBO_Sources(sourcetex, sourcedepth);
			R2D_ScalePic(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, shader);
			if (R2D_Flush)
				R2D_Flush();
		}
	}

	return sourcetex;
}

/*
================
R_RenderView

r_refdef must be set before the first call
================
*/
/*FTESurf Patch 1764: Source's auto-exposure from the drawn frame.  A few times a second, 32 rows of the finished 3D view
  are read into a pixel buffer behind a fence (asynchronous: no stall); when the fence has passed, 64 samples a row
  give the scene's linear luminance with the exposure that drew it divided out.  Source's tonemap (mat_tonemap_algorithm
  1) brings the brightest r_autoexposure_bright of the pixels to r_autoexposure_target, raises a dark frame until its
  average reaches r_autoexposure_minavg, and clamps to the band; the value eases there at r_autoexposure_rate and
  multiplies r_exposure on lightmaps and model light (R_UpdateHDR, BE_ModelExposure).*/
#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#endif
#ifndef GL_CONDITION_SATISFIED
#define GL_CONDITION_SATISFIED 0x911C
#endif
#ifndef GL_WAIT_FAILED
#define GL_WAIT_FAILED 0x911D	//FTESurf Patch 2218
#endif
static GLuint ae_pbo;
static size_t ae_pbosize;
static GLsync ae_fence;
static int ae_pending, ae_width;
static float ae_readexp = 1, ae_target = 1, ae_skyvalue = 1;
static double ae_lastread, ae_lastframe;
static int ae_framecount = -1;
static const model_t *ae_world;
static void GLR_AutoExposureDrop(void)
{	//forget a read in flight (a new map, off, or the context going away)
	if (ae_fence && qglDeleteSync)
		qglDeleteSync(ae_fence);
	ae_fence = NULL;
	ae_pending = false;
}
static void GLR_AutoExposureReset(void)
{
	extern float r_autoexposure_value;
	GLR_AutoExposureDrop();
	r_autoexposure_value = ae_target = 1;
	r_autoexposure_sky.value = ae_skyvalue = 1;
}
static void GLR_AutoExposureShutdown(void)
{
	GLR_AutoExposureReset();	//another renderer shares R_UpdateHDR: leave it at 1
	if (ae_pbo && qglDeleteBuffersARB)
		qglDeleteBuffersARB(1, &ae_pbo);
	ae_pbo = 0;
	ae_pbosize = 0;
}
static void GLR_AutoExposureRead(void)
{
	const qbyte *px;
	qglBindBufferARB(GL_PIXEL_PACK_BUFFER_ARB, ae_pbo);
	px = qglMapBufferRange ? qglMapBufferRange(GL_PIXEL_PACK_BUFFER_ARB, 0, ae_pbosize, GL_MAP_READ_BIT) : qglMapBufferARB(GL_PIXEL_PACK_BUFFER_ARB, GL_READ_ONLY_ARB);
	if (px)
	{
		ae_target = R_SourceExposureMeasure(px, ae_width, false, ae_readexp);
		qglUnmapBufferARB(GL_PIXEL_PACK_BUFFER_ARB);
	}
	qglBindBufferARB(GL_PIXEL_PACK_BUFFER_ARB, 0);
}
/*FTESurf Patch 1915: will this frame's GLR_AutoExposureFrame issue a read?  With bloom on, the view is then blitted
  once before R_PrepareBloom so the exposure measures the scene, as Source's histogram does, not the scene plus its bloom
  (which drove the exposure down: bhop_canals save 50 below Momentum's with r_bloom 1).  r_autoexposure_prebloom 0 = read
  the finished, bloomed view as before.*/
static qboolean GLR_AutoExposureReadDue(qboolean rtview)
{
	if (!r_autoexposure_prebloom.ival || !r_autoexposure.ival || !cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEHDR) ||
		cl.worldmodel != ae_world || ae_pending)
		return false;
	if (host_framecount == ae_framecount || (r_refdef.flags & RDF_NOWORLDMODEL) || rtview ||
		r_refdef.vrect.width < vid.width/2 || r_refdef.vrect.height < vid.height/2)
		return false;
	return R_SourceExposureClock() - ae_lastread >= 0.1;	//FTESurf Patch 2318: the frame clock
}
static void GLR_AutoExposureFrame(qboolean rtview, const float *crop, qboolean mayread)
{
	extern float r_autoexposure_value;
	double now = R_SourceExposureClock(), dt;	//FTESurf Patch 2318: the frame clock (a capture's forced step), not the wall
	int x, y, w, h, r;
	//only a Source map drawn with its HDR lighting (the plugin's MDLF_SOURCEHDR): the cvar outlives the csprogs that set it
	if (!r_autoexposure.ival || !cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEHDR) ||
		!qglFenceSync || !qglClientWaitSync || !qglGenBuffersARB || !(qglMapBufferRange || qglMapBufferARB))
	{
		if (ae_pending || r_autoexposure_value != 1 || ae_skyvalue != 1)
		{
			GLR_AutoExposureReset();
			Cvar_ForceSet(&r_autoexposure_current, "1 (off)");	//FTESurf Patch 1767: not the last measurement
		}
		ae_world = NULL;
		return;
	}
	if (cl.worldmodel != ae_world)
	{	//a new map starts at 1, as Source's does, and a read of the old one is dropped
		ae_world = cl.worldmodel;
		GLR_AutoExposureReset();
	}
	//the main view only: once a frame, a world in it, most of the screen, not a render target
	if (host_framecount == ae_framecount || (r_refdef.flags & RDF_NOWORLDMODEL) || rtview ||
		r_refdef.vrect.width < vid.width/2 || r_refdef.vrect.height < vid.height/2)
		return;
	ae_framecount = host_framecount;
	dt = bound(0, now - ae_lastframe, 0.25);
	ae_lastframe = now;
	if (ae_pending)
	{
		/*FTESurf Patch 2218: map the PBO only once the GPU has passed the fence. P1764 also mapped it after 8 frames
		  whatever the fence said, and that map waits for every frame queued ahead of the read: with explicit sync on and
		  no fps cap nothing bounds that queue (dozens of frames at 500 fps), so the 0.1 s read became a 30-87 ms frame,
		  booked to CSQC's renderscene (surf_fairy 0.1% low 36 fps against 126 with explicit sync off; any HDR Source
		  map). The exposure eases over hundreds of ms, so a read that lands frames later changes nothing visible. A
		  fence still unsignalled a second after the read (a lost or hung context) is read anyway, so it can't stick.*/
		GLenum st = qglClientWaitSync(ae_fence, 0, 0);
		if (st == GL_ALREADY_SIGNALED || st == GL_CONDITION_SATISFIED || st == GL_WAIT_FAILED || now - ae_lastread > 1.0)
		{
			GLR_AutoExposureRead();
			if (qglDeleteSync)
				qglDeleteSync(ae_fence);
			ae_fence = NULL;
			ae_pending = false;
		}
	}
	if (mayread && !ae_pending && now - ae_lastread >= 0.1)
	{
		x = r_refdef.vrect.x * vid.fbpwidth / vid.width;
		w = r_refdef.vrect.width * vid.fbpwidth / vid.width;
		h = r_refdef.vrect.height * vid.fbpheight / vid.height;
		y = vid.fbpheight - (r_refdef.vrect.y * vid.fbpheight / vid.height + h);
		if (crop)
		{
			//Meter only the displayed rectangle, not the rendered guard band.
			int mx = (int)(w * (1 - crop[0]) * 0.5f + 0.5f);
			int my = (int)(h * (1 - crop[1]) * 0.5f + 0.5f);
			x += mx;
			y += my;
			w -= 2 * mx;
			h -= 2 * my;
		}
		if (w >= SOURCE_AE_COLS && h >= SOURCE_AE_ROWS)
		{
			ae_width = w;
			if (!ae_pbo)
				qglGenBuffersARB(1, &ae_pbo);
			qglBindBufferARB(GL_PIXEL_PACK_BUFFER_ARB, ae_pbo);
			if (ae_pbosize != (size_t)w * 4 * SOURCE_AE_ROWS)
			{
				ae_pbosize = (size_t)w * 4 * SOURCE_AE_ROWS;
				qglBufferDataARB(GL_PIXEL_PACK_BUFFER_ARB, ae_pbosize, NULL, GL_STREAM_READ_ARB);
			}
			for (r = 0; r < SOURCE_AE_ROWS; r++)
				qglReadPixels(x, y + (r*2+1) * h / (SOURCE_AE_ROWS*2), w, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void*)((size_t)r * w * 4));
			qglBindBufferARB(GL_PIXEL_PACK_BUFFER_ARB, 0);
			ae_fence = qglFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
			ae_pending = !!ae_fence;
			ae_readexp = max(r_autoexposure_value * ((r_exposure.value > 0) ? r_exposure.value : 1), 0.01f);
			if (vid.flags & VID_SRGBAWARE)	//linear shading: the 1/2.2 power R_UpdateHDR applies is a linear scale here
				ae_readexp = pow(ae_readexp, 1/2.2);
			ae_lastread = now;
		}
	}
	r_autoexposure_value += (ae_target - r_autoexposure_value) * (1 - exp(-max(0, r_autoexposure_rate.value) * dt));
	//the sky too, as Source's: the value only (the program reads it at draw time); its string stays "1"
	r_autoexposure_sky.value = ae_skyvalue = pow(r_autoexposure_value * ((r_exposure.value > 0) ? r_exposure.value : 1), 1/2.2);
}

/*FTESurf Patch 1914: r_latewarp's GL redirects; client/r_latewarp.h has the contract. From the first view of a frame to
  the composite the HUD layer stands in for the window (GLBE_FBO_SetWindow), taking every 2D draw as coverage; the main
  view's finished passes go to the scene target instead; just before the swap the real window gets both, warped.*/
static texid_t lw_scenedepth;
static uploadfmt_t GL_LateWarp_Format(void)
{
	if ((vid.flags & VID_FP16) && sh_config.texfmt[PTI_RGBA16F])
		return PTI_RGBA16F;		//a float window keeps its range
	if ((vid.flags & VID_SRGB_FB_LINEAR) && sh_config.texfmt[PTI_RGBA8_SRGB])
		return PTI_RGBA8_SRGB;	//GL_FRAMEBUFFER_SRGB encodes into it as into the window; sampling decodes
	return PTI_RGBA8;
}
//(P1914 review) the top of every refresh: a capturing frame an error left half done hands the window back, so a
//loading screen or the editor drawn next is drawn to the window, not to the HUD layer
qboolean GL_LateWarp2_Refresh(void);	//FTESurf Patch 1928: gl_latewarp2.c
qboolean GL_LateWarp2_Engaged(void);
void GL_LateWarp2_FrameBegin(void);
void GL_LateWarp2_CropView(texid_t colour, texid_t depth, unsigned int w, unsigned int h, unsigned int flags);
void GL_LateWarp2_SceneBegin(texid_t depth, unsigned int w, unsigned int h, const vec2_t crop);
void GL_LateWarp2_SceneEnd(void);
void GL_LateWarp2_FrameSnapshot(void);
void GL_LateWarp2_Shutdown(void);
void GL_LateWarp_FrameReset(void)
{
	LateWarp_RunLatch();	//FTESurf Patch 1938: a run's r_latewarp is latched at its edge, before CSQC writes its .view header
	LateWarp_FrameAbort();
	if (GL_LateWarp2_Refresh())
		return;	//Patch 1928: r_latewarp 2 engaged: this refresh's set is the window (the real one is the presenter's)
	GLBE_FBO_SetWindow(NULL, false);	//rebinds only if the stand-in was bound (a video capture's FBO stays)
}
void GL_LateWarp_FrameBegin(void)
{
	texid_t hud;
	qboolean supported = GLBE_CoverageSupported() && gl_config.ext_framebuffer_objects &&
		gl_config.arb_shader_objects && sh_config.texture_non_power_of_two_pic;
	unsigned int stencil = Sh_StencilShadowsActive();
	lw_scenedepth = r_nulltex;
	if (GL_LateWarp2_Engaged())
	{	//Patch 1928: the set's HUD layer stays the window; r_clear just cleared it opaque
		LateWarp_FrameBegin(supported);
		GL_LateWarp2_FrameBegin();
		return;
	}
	GLBE_FBO_SetWindow(NULL, false);	//a frame that ended early (an error) must not leave the window redirected
	if (!LateWarp_FrameBegin(supported))
		return;
	hud = R2D_RT_Configure("rt/$latewarphud", vid.pixelwidth, vid.pixelheight, GL_LateWarp_Format(), RT_IMAGEFLAGS);
	GLBE_FBO_Update(&fbo_lwhud, FBO_RB_DEPTH|(stencil?FBO_RB_STENCIL:0), &hud, 1, r_nulltex, vid.pixelwidth, vid.pixelheight, 0);
	GLBE_FBO_SetWindow(&fbo_lwhud, true);
	GL_ForceDepthWritable();	//(and the colour mask: alpha must clear too)
	qglClearColor(0, 0, 0, 0);
	qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (stencil?GL_STENCIL_BUFFER_BIT:0));
}
static void GL_LateWarp_SceneBegin(texid_t depth, unsigned int w, unsigned int h, const vec2_t crop)
{	//no clear: the qualifying view covers the whole target, and its first pass is opaque
	texid_t scene;
	if (GL_LateWarp2_Engaged())
	{
		GL_LateWarp2_SceneBegin(depth, w, h, crop);	//this set's scene target, and a copy of the depth
		return;
	}
	scene = R2D_RT_Configure("rt/$latewarpscene", vid.pixelwidth, vid.pixelheight, GL_LateWarp_Format(), RT_IMAGEFLAGS);
	GLBE_FBO_Update(&fbo_lwscene, 0, &scene, 1, r_nulltex, vid.pixelwidth, vid.pixelheight, 0);
	GLBE_FBO_SetWindow(&fbo_lwscene, false);
	lw_scenedepth = depth;
}
static void GL_LateWarp_SceneEnd(void)
{
	if (GL_LateWarp2_Engaged())
	{
		GL_LateWarp2_SceneEnd();	//Patch 1928
		return;
	}
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_SetWindow(&fbo_lwhud, true);
	GLBE_FBO_Push(NULL);	//bound whatever the post-process chain left bound
}
void GL_LateWarp_Composite(void)
{
	unsigned int w, h;
	texid_t scene, hud;
	if (GL_LateWarp2_Engaged())
	{	//Patch 1928: no composite here; the swap publishes this set and the presenter warps it
		GL_LateWarp2_FrameSnapshot();
		return;
	}
	if (!LateWarp_Capturing())
		return;
	if (R2D_Flush)
		R2D_Flush();
	GLBE_FBO_SetWindow(NULL, false);
	GLBE_FBO_Push(NULL);	//the real window, whatever was bound
	GL_Set2D(false);
	qglDisable(GL_SCISSOR_TEST);
	scene = LateWarp_SceneDrawn() ? R2D_RT_GetTexture("rt/$latewarpscene", &w, &h) : r_nulltex;
	if (!TEXVALID(scene))
	{	//no scene covers the window: the HUD layer composites over black (a covered window needs no clear)
		GL_ForceDepthWritable();
		qglClearColor(0, 0, 0, 1);
		qglClear(GL_COLOR_BUFFER_BIT);
	}
	hud = R2D_RT_GetTexture("rt/$latewarphud", &w, &h);
	LateWarp_DrawComposite(scene, lw_scenedepth, hud, true);
}

// P2403: feed exposure the unbloomed image whether the composite is the last
// draw (legacy) or another input to the post chain (Source).
static texid_t GLR_BloomPass(texid_t colour, texid_t depth, qboolean rtview, const float *crop, qboolean *aebloomed)
{
	shader_t *composite;
	if (!r_refdef.vrect.width || !r_refdef.vrect.height || !TEXVALID(colour))
	{
		r_refdef.flags &= ~RDF_BLOOM;
		return colour;
	}
	if (scenepp_rescaled && GLR_AutoExposureReadDue(rtview))
	{
		GLBE_FBO_Sources(colour, depth);
		R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 1, 1, 0, scenepp_rescaled);
		if (R2D_Flush)
			R2D_Flush();
		GLR_AutoExposureFrame(rtview, crop, true);
	}
	*aebloomed = r_autoexposure_prebloom.ival && scenepp_rescaled;
	composite = R_PrepareBloom(colour);
	if (R_SourceBloom())
		return R_RenderPostProcess(colour, depth, RDF_BLOOM, composite, "rt/$bloomed");
	R2D_ScalePic(r_refdef.vrect.x, r_refdef.vrect.y + r_refdef.vrect.height, r_refdef.vrect.width, -r_refdef.vrect.height, composite);
	return colour;
}

void GLR_RenderView (void)
{
	int dofbo = *r_refdef.rt_destcolour[0].texname || *r_refdef.rt_depth.texname;
	double	time1 = 0, time2;
	texid_t sourcetex = r_nulltex;
	texid_t sourcedepth = r_nulltex;
	shader_t *custompostproc = NULL;
	shader_t *ccpostproc = NULL;	//FTESurf Patch 288
	shader_t *uwpostproc = scenepp_waterwarp;	//FTESurf Patch 1013
	float renderscale;	//extreme, but whatever
	qboolean taaview = false;	//FTESurf Patch 2183: r_taa jitters and blends this view
	qboolean sbview = false;	//FTESurf Patch 2276: r_speedblur blurs this view
	qboolean fsrview = false;	//FTESurf Patch 2365: r_upscale's FSR upscales this view
	int oldfbo = 0;
	qboolean forcedfb = false;
	qboolean fbdepth = false;
	qboolean lwcapture = false;	//FTESurf Patch 1914: r_latewarp takes this view's finished picture
	qboolean lw2view, lwguard = false, scene_depth_drawn = false;
	qboolean aebloomed = false;	//FTESurf Patch 2196: bloom drew over this view where the exposure could read before it
	unsigned int lwoutw = vid.pixelwidth, lwouth = vid.pixelheight, vieww = 0, viewh = 0;
	unsigned int rtflags = IF_NOMIPMAP|IF_CLAMP|IF_RENDERTARGET|IF_NOSRGB;
	vec2_t lwcrop;

	qboolean rtview = dofbo;	//FTESurf Patch 1230: dofbo is set again below for the post-process target

	checkglerror();

	//FTESurf Patch 1230: every screen view (and the screenshot_mega one) starts as "depth not written".
	if (!rtview || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny"))
		R_SceneDepthDrawn(0);

	if (r_norefresh.value || !vid.fbpwidth || !vid.fbpwidth)
		return;

	//when loading/bugged, its possible that the world is still loading.
	//in this case, don't act as a wallhack (unless the world is meant to be hidden anyway)
	if (!(r_refdef.flags & RDF_NOWORLDMODEL))
	{
		//FIXME: fbo stuff
		if (!r_worldentity.model || !cl.worldmodel)
			r_refdef.flags |= RDF_NOWORLDMODEL;
		else if (r_worldentity.model->loadstate != MLS_LOADED || !cl.worldmodel)
		{
			GL_Set2D (false);
			R2D_ImageColours(0, 0, 0, 1);
			R2D_FillBlock(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height);
			R2D_ImageColours(1, 1, 1, 1);
			return;
		}
//		Sys_Error ("R_RenderView: NULL worldmodel");
	}

	//FTESurf Patch 1764: the sky and UnlitGeneric follow the auto-exposure in a world view only, as model light does
	r_autoexposure_sky.value = (r_refdef.flags & RDF_NOWORLDMODEL) ? 1 : ae_skyvalue;

	//check if we're underwater (this also limits damage from stereo wallhacks).
	Surf_SetupFrame();
	r_refdef.flags &= ~(RDF_ALLPOSTPROC|RDF_RENDERSCALE);

	if (dofbo || (r_refdef.flags & RDF_NOWORLDMODEL))
		renderscale = 1;
	else
	{
		renderscale = r_renderscale.value;
		if (r_postprocess.ival && R_CanBloom())	//FTESurf Patch 1459
			r_refdef.flags |= RDF_BLOOM;
	}

	//check if we can do underwater warp
	r_uwnowarp = !r_postprocess.ival;	//FTESurf Patch 1459: no underwater warp of either kind; RDF_UNDERWATER (fog) kept
	if (cls.protocol != CP_QUAKE2)	//quake2 tells us directly
	{
		if (r_viewcontents & FTECONTENTS_FLUID)
			r_refdef.flags |= RDF_UNDERWATER;
		else
			r_refdef.flags &= ~RDF_UNDERWATER;
	}
	{	//FTESurf Patch 1781: the hl2 plugin sets the Strata sun at a Source map's load; nothing else clears it
		extern cvar_t r_shadows_sunlm;
		if (cl.worldmodel && !(cl.worldmodel->engineflags & MDLF_SOURCEBSP) &&
			r_shadows_sunlm.vec4[0] + r_shadows_sunlm.vec4[1] + r_shadows_sunlm.vec4[2] != 0)
			Cvar_ForceSet(&r_shadows_sunlm, "0 0 0");
	}
	if (r_refdef.flags & RDF_UNDERWATER)
	{
		extern cvar_t r_projection;
		if (cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP))
		{
			// Only an authored overlay may warp a Source view. Leave immersion set for fog.
			uwpostproc = NULL;
			if (!r_uwnowarp && r_waterwarp.value > 0 && !r_projection.ival &&
				*r_underwateroverlay.string && strcmp(r_underwateroverlay.string, "none"))
			{
				shader_t *s = R_RegisterCustom(NULL, r_underwateroverlay.string, SUF_NONE, NULL, NULL);
				if (s && s->prog && s->numpasses)
					uwpostproc = s;
			}
			// Do not fall back to FOV warp if the view cannot run post-processing.
			r_uwnowarp = true;
			if (uwpostproc)
				r_refdef.flags |= RDF_WATERWARP;
		}
		else if (!r_waterwarp.value || r_projection.ival)
			r_refdef.flags &= ~RDF_UNDERWATER;	//no warp at all
		else if (r_waterwarp.value > 0 && uwpostproc && !r_uwnowarp)
			r_refdef.flags |= RDF_WATERWARP;	//try fullscreen warp instead if we can
	}

	r_refdef.sourcewaterfog = false;
	if (!r_refdef.globalfog.density)
	{
		extern cvar_t r_fog_linear;
		extern cvar_t r_voidfog;	//FTESurf Patch 329 -- deliberately no render.h change, see the essay in renderer.c

		extern cvar_t r_sourcewater;
		qboolean sourcewater = r_sourcewater.ival && cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) &&
			(r_viewcontents & FTECONTENTS_WATER) && !(r_viewcontents & (FTECONTENTS_LAVA|FTECONTENTS_SLIME));
		int fogtype = ((sourcewater || (r_refdef.flags & RDF_UNDERWATER)) && cl.fog[FOGTYPE_WATER].density)?FOGTYPE_WATER:FOGTYPE_AIR;
		CL_BlendFog(&r_refdef.globalfog, &cl.oldfog[fogtype], realtime, &cl.fog[fogtype]);
		r_refdef.sourcewaterfog = sourcewater && fogtype == FOGTYPE_WATER && r_fog_linear.ival;

		// A cheap fallback for Source water without authored material fog.
		if (sourcewater && !cl.fog[FOGTYPE_WATER].density && Cvar_VariableValue("vbsp_fog"))
		{
			VectorSet(r_refdef.globalfog.colour, 0.055f, 0.18f, 0.20f);
			r_refdef.globalfog.alpha = 1;
			r_refdef.globalfog.depthbias = 0;
			r_refdef.globalfog.density = r_fog_linear.ival ? 1536 : 0.12f;
		}

		if (!r_fog_linear.ival)
			r_refdef.globalfog.density /= 64;	//FIXME

		/*
		  FTESurf Patch 329: the void view gets no fog.  r_voidview is the
		  per-primary-view answer Surf_SetupFrame already computed -- in the
		  void, noclipping, r_voidvis on -- and density 0 is the renderer's
		  own "no fog" state: it is what gates PERMUTATION_FOG, so this frame
		  compiles no fog at all rather than blending a transparent one.
		  cl.fog itself is never touched; the frame back inside the map
		  blends the map's own fog again with nothing to re-emit.
		*/
		if (r_voidview && r_voidfog.ival)
			r_refdef.globalfog.density = 0;
	}

	{
		extern cvar_t r_capturelog;
		if (r_capturelog.ival && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
			cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP))
			Con_Printf("[capture] GL source-water immersed=%i authored-fog=%i density=%g\n",
				!!(r_refdef.flags & RDF_UNDERWATER), r_refdef.sourcewaterfog, r_refdef.globalfog.density);
	}

	if (!(r_refdef.flags & RDF_NOWORLDMODEL))
	{
		//FTESurf Patch 1459: r_postprocess 0 (the gfx menu's Post-process row) draws the scene as rendered:
		//no FXAA, custom post shader, colour grade or bloom (above), no underwater warp (r_uwnowarp). Gamma and fog stay.
		qboolean postproc = r_postprocess.ival != 0;
		if (postproc && r_fxaa.ival)
			r_refdef.flags |= RDF_ANTIALIAS;
		if (!postproc)
			;
		else if (*r_postprocshader.string)
			custompostproc = R_RegisterCustom(NULL, r_postprocshader.string, SUF_NONE, NULL, NULL);
		else if (!r_graphics.ival)
			custompostproc = R_RegisterShader("postproc_ascii", 0, 
				"{\n"
					"program postproc_ascii\n"
					"affine\n"
					"{\n"
						"map $sourcecolour\n"
						"nodepthtest\n"
					"}\n"
				"}\n"
				);
		if (custompostproc)
			r_refdef.flags |= RDF_CUSTOMPOSTPROC;

		/*
		FTESurf Patch 288: the map's colour grade, as its own stage.

		Source maps carry color_correction entities naming a 32x32x32 LUT and a
		weight, and FTE has never applied any of them -- the only mention of the
		feature anywhere in the engine was $toolcolorcorrection sitting in the hl2
		plugin's ignore list.  surf_tensor2 runs two, which is why its portal
		particles read as "wayy to blue": the PCF really is blue, and in Source
		the WHOLE SCENE is graded toward it so they do not stand out.

		Registered exactly like custompostproc above, and deliberately NOT through
		it: r_postprocshader belongs to the user and this string is generated per
		map by the hl2 plugin, so sharing the cvar would mean a graded map silently
		eating someone's setting and never giving it back.

		Inside the RDF_NOWORLDMODEL guard with everything else here, which is what
		keeps the grade off the HUD -- correct, and the thing that would look most
		obviously wrong if it were not.
		*/
		if (postproc && *r_colourcorrection.string)
		{
			qboolean active = true;
			if (!strncmp(r_colourcorrection.string, "ftesurf/cc/", 11))
			{
				float hue = Cvar_VariableValue("hl2_colour_hue");
				if (hue < -360)
					hue = Cvar_VariableValue("hl2_colour_maphue");
				active = (Cvar_VariableValue("hl2_colour_luts") > 0 && Cvar_VariableValue("hl2_colourcorrection") > 0) ||
					(hue != 0 && Cvar_VariableValue("hl2_colour_hue_strength") > 0);
			}
			if (active)
				ccpostproc = R_RegisterCustom(NULL, r_colourcorrection.string, SUF_NONE, NULL, NULL);
		}
		/*
		FTESurf Patch 290: THE STAGE IS ONLY SWITCHED ON IF THE SHADER CAN ACTUALLY
		DRAW, and that test is not defensive programming -- it is a bug this patch
		already shipped once.

		A post-process stage that draws nothing does NOT leave the scene alone.
		R_RenderPostProcess allocates a fresh render target (:2639), draws into it,
		and returns it unconditionally (:2659); R2D_RT_Configure only re-uploads
		when the size or format changed, so nothing ever clears it.  A shader that
		failed to parse therefore hands the rest of the chain a texture that was
		never written this frame -- black on the first frame and a frozen one after
		that.  Patch 288 generated its script with an outer brace, which made the
		whole body one pass, and the map loaded to a black screen with nothing in
		the console but a warning about indentation.

		BOTH halves are tested because they fail separately and neither implies the
		other: the outer-brace bug left `prog` NULL with three passes intact, while
		a program name that does not resolve leaves `prog` NULL too but a shader
		with no passes at all still reaches here with prog set (Shader_Finish
		back-fills a pass at gl_shader.c:6221 only when prog is non-NULL).

		Failing to ungraded is always better than failing to blank: the grade is a
		nicety, the picture is the game.
		*/
		if (ccpostproc && ccpostproc->prog && ccpostproc->numpasses)
			r_refdef.flags |= RDF_COLOURCORRECT;
		else if (ccpostproc && ccpostproc != cc_warned)
		{	//once per shader, not once per frame -- this is inside the render loop
			cc_warned = ccpostproc;
			Con_Printf(CON_WARNING"colour correction disabled: shader \"%s\" has %s "
					"(prog %i, passes %i).  The scene is drawn ungraded.\n",
					r_colourcorrection.string,
					!ccpostproc->prog?"no program":"no passes",
					ccpostproc->prog?1:0, ccpostproc->numpasses);
		}

		if (r_hdr_framebuffer.ival && !(vid.flags & VID_FP16))	//primary use of this cvar is to fix q3shader overbrights (so bright lightmaps can oversaturate then drop below 1 by modulation with the lightmap
			forcedfb = true;
		if (custompostproc)
		{
			int i;
			for (i = 0; i < custompostproc->numpasses; i++)
				if (custompostproc->passes[i].texgen == T_GEN_SOURCEDEPTH)
				{
					fbdepth = true;
					break;
				}
		}
		//FTESurf Patch 1230: CSQC samples $rt:rt/$lastgameviewdepth after this view (cl_inventory.qc's glow).
		if (r_scenedepth.ival)
			fbdepth = forcedfb = true;
		if (V_UseSceneGamma() && (v_gamma.value != 1 || v_contrast.value != 1 || v_contrastboost.value != 1 || v_brightness.value != 0 || v_shadows.value > 0))
			r_refdef.flags |= RDF_SCENEGAMMA;
		if (r_dither.ival)	//FTESurf Patch 1785: the pass that dithers, and with it a float scene
			r_refdef.flags |= RDF_SCENEGAMMA;
	}

	//FTESurf Patch 1914: the frame's main view goes through the FBO, with its depth as a texture (the viewmodel hold)
	lwcapture = !rtview && LateWarp_ViewQualifies();
	lw2view = lwcapture && GL_LateWarp2_Engaged();
	if (lwcapture)
		fbdepth = forcedfb = true;
	// Resolve TAA on the producer's 3D scene, not on the presenter's warped image or the HUD.
	// FTESurf Patch 2278: in a frame r_latewarp captures, its main view only -- mode 1 (and mode 2's fallback to it) as
	// mode 2 (Patch 2237). Both send the finished view, TAA included, to the scene target before the warp; mode 1 had
	// been left out with no reason, so r_latewarp 1 quietly turned r_taa (and r_speedblur) off.
	if (r_taa.ival && !rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) && taa.view_frame != scr_frame_serial)
	{
		const char *why = NULL;
		if (scr_disabled_for_loading)
			why = "loading";
		else if (r_refdef.stereomethod != STEREO_OFF || vid.vr)
			why = "stereo or VR";
		else if (LateWarp_Capturing() && !lwcapture)
			why = "r_latewarp captures this frame but not this view";
		else if (renderscale != 1)
			why = "r_renderscale is not 1";
		else if (!r_refdef.useperspective)
			why = "not a perspective view";
		else if (!gl_config.arb_shader_objects || !gl_config.ext_framebuffer_objects ||
			!sh_config.texture_non_power_of_two_pic || gl_config.maxglslversion < 130)
			why = "the GPU lacks GLSL 1.30 or framebuffer objects";
		taaview = !why;
		if (taastats.frame != scr_frame_serial)	//Patch 2278: r_taa_stats
		{
			taastats.frame = scr_frame_serial;
			taastats.frames++;
		}
		if (why)
			taastats.skipwhy = why;
	}
	if (taaview)
	{
		taa.view_frame = scr_frame_serial;
		fbdepth = forcedfb = true;
	}
	//FTESurf Patch 2276: the first world view of a frame, as r_taa; the pass only while fast enough. In a frame r_latewarp
	//captures, its main view only (Patch 2278).
	if (r_speedblur.ival && !scr_disabled_for_loading && !rtview && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		r_refdef.stereomethod == STEREO_OFF && (!LateWarp_Capturing() || lwcapture) && r_refdef.useperspective && !vid.vr &&
		gl_config.arb_shader_objects && gl_config.ext_framebuffer_objects && sh_config.texture_non_power_of_two_pic &&
		gl_config.maxglslversion >= 130 && speedblur.view_frame != scr_frame_serial)
	{	//the depth target stays while it is on: switching it with the speed rebuilt the MSAA buffers at each crossing
		speedblur.view_frame = scr_frame_serial;
		fbdepth = forcedfb = true;
		sbview = R_SpeedBlur_Begin() > 0;
	}

	fsrview = r_upscale.ival == 1 && renderscale > 0 && renderscale < 1 && !dofbo && !vid.vr &&
		r_refdef.stereomethod == STEREO_OFF && r_refdef.useperspective && gl_config.arb_shader_objects &&
		gl_config.ext_framebuffer_objects && sh_config.texture_non_power_of_two_pic && gl_config.maxglslversion >= 130;

	//disable stuff if its simply not supported.
	if (dofbo || !gl_config.arb_shader_objects || !gl_config.ext_framebuffer_objects || !sh_config.texture_non_power_of_two_pic)
	{
		forcedfb &= !dofbo && gl_config.ext_framebuffer_objects && sh_config.texture_non_power_of_two_pic;
		r_refdef.flags &= ~(RDF_ALLPOSTPROC);	//block all of this stuff
	}
	if (dofbo)
		forcedfb = false;
	else if (renderscale != 1)
		forcedfb = gl_config.ext_framebuffer_objects && sh_config.texture_non_power_of_two_pic;
	else if (!(r_refdef.flags & RDF_NOWORLDMODEL) && r_refdef.stereomethod != STEREO_QUAD && GLBE_SceneMSAA_Samples())	//FTESurf Patch 1260: the samples live in an FBO (quad stereo draws to the window's buffers)
		forcedfb = sh_config.texture_non_power_of_two_pic;

	/* FTESurf Patch 208: belt and braces.  A portal clip only ever lives inside
	   GLR_DrawPortal, which restores it on the way out, but this is the top of
	   every 3d view and r_refdef is assembled upstream by several different
	   paths -- so start each one with the clip provably down, and let the
	   BE_Scissor below actually disable it rather than resolve to a stale box. */
	r_refdef.portalclip = false;
	BE_Scissor(NULL);
	if (dofbo)
	{
		unsigned int flags = 0;
		texid_t col[R_MAX_RENDERTARGETS], depth = r_nulltex;
		unsigned int cw=0, ch=0, dw=0, dh=0;
		int mrt;

		if (!gl_config.ext_framebuffer_objects && sh_config.texture_non_power_of_two_pic)
		{
			Con_DPrintf(CON_WARNING"Render targets are not supported on this gpu.\n");
			return;	//not supported on this gpu. you'll just get black textures or something.
		}

		//3d views generally ignore source colour+depth.
		//FIXME: support depth with no colour
		for (mrt = 0; mrt < R_MAX_RENDERTARGETS; mrt++)
		{
			if (*r_refdef.rt_destcolour[mrt].texname)
			{
				col[mrt] = R2D_RT_GetTexture(r_refdef.rt_destcolour[mrt].texname, &cw, &ch);
				if (!TEXVALID(col[mrt]))
					break;
			}
			else
			{
				col[mrt] = r_nulltex;
				break;
			}
		}
		if (*r_refdef.rt_depth.texname)
			depth = R2D_RT_GetTexture(r_refdef.rt_depth.texname, &dw, &dh);

		if (mrt)
		{ 	//colour (with or without depth)
			if (*r_refdef.rt_depth.texname && (dw != cw || dh != ch))
			{
				Con_Printf("RT: destcolour and depth render targets are of different sizes\n");	//should check rgb/depth modes too I guess.
				depth = r_nulltex;
			}
			vid.fbvwidth = vid.fbpwidth = cw;
			vid.fbvheight = vid.fbpheight = ch;
		}
		else
		{	//depth, with no colour
			vid.fbvwidth = vid.fbpwidth = dw;
			vid.fbvheight = vid.fbpheight = dh;
		}
		if (TEXVALID(depth))
			flags |= FBO_TEX_DEPTH;
		else
			flags |= FBO_RB_DEPTH;
		oldfbo = GLBE_FBO_Update(&fbo_gameview, flags, col, mrt, depth, vid.fbpwidth, vid.fbpheight, 0);
	}
	else if ((r_refdef.flags & (RDF_ALLPOSTPROC)) || forcedfb)
	{
		enum uploadfmt fmt;
		unsigned int fboflags = 0;
		int msaakey;	//FTESurf Patch 1260: the two formats, so a change rebuilds the multisampled target

		r_refdef.flags |= RDF_RENDERSCALE;

		//the game needs to be drawn to a texture for post processing
		if (1)//vid.framebuffer)
		{
			vid.fbpwidth = (r_refdef.vrect.width * r_refdef.pxrect.width) / vid.width;
			vid.fbpheight = (r_refdef.vrect.height * r_refdef.pxrect.height) / vid.height;
		}
		else
		{
			vid.fbpwidth = (r_refdef.vrect.width * vid.pixelwidth) / vid.width;
			vid.fbpheight = (r_refdef.vrect.height * vid.pixelheight) / vid.height;
		}

		if (renderscale < 0)
		{
			renderscale = -renderscale;
			rtflags |= IF_NEAREST;
			vid.fbpwidth *= renderscale;
			vid.fbpheight *= renderscale;
		}
		else
		{
			rtflags |= IF_LINEAR;
			vid.fbpwidth *= renderscale;
			vid.fbpheight *= renderscale;
		}

		//well... err... meh.
		vid.fbpwidth = bound(1, vid.fbpwidth, sh_config.texture2d_maxsize);
		vid.fbpheight = bound(1, vid.fbpheight, sh_config.texture2d_maxsize);

		if (lw2view && vid.pixelwidth && vid.pixelheight &&
			!(gl_motionblur.value > 0 && gl_motionblur.value < 1))
		{
			unsigned int pct = LateWarp2_Overscan();
			unsigned int mx = vid.pixelwidth * pct / 100, my = vid.pixelheight * pct / 100;
			unsigned int w = vid.pixelwidth + 2 * mx, h = vid.pixelheight + 2 * my;
			unsigned int rw = vid.fbpwidth + 2 * (unsigned int)(vid.fbpwidth * (double)mx / vid.pixelwidth + 0.5);
			unsigned int rh = vid.fbpheight + 2 * (unsigned int)(vid.fbpheight * (double)my / vid.pixelheight + 0.5);
			if ((mx || my) && w <= sh_config.texture2d_maxsize && h <= sh_config.texture2d_maxsize &&
				rw <= sh_config.texture2d_maxsize && rh <= sh_config.texture2d_maxsize)
			{
				lwguard = true;
				lwoutw = w;
				lwouth = h;
				lwcrop[0] = (float)vid.pixelwidth / w;
				lwcrop[1] = (float)vid.pixelheight / h;
				vieww = vid.fbpwidth;
				viewh = vid.fbpheight;
				vid.fbpwidth = rw;
				vid.fbpheight = rh;
			}
		}

		vid.fbvwidth = vid.fbpwidth;
		vid.fbvheight = vid.fbpheight;

		fmt = PTI_RGBA8;
		if (r_hdr_framebuffer.ival < 0)
		{	//cvar change handler will set ival negative if it matches a known format name, doesn't mean its supported.
			fmt = -r_hdr_framebuffer.ival;
			if (fmt >= PTI_FIRSTCOMPRESSED || !sh_config.texfmt[fmt])
				fmt = PTI_RGB565;
		}
		else if ((r_refdef.flags&RDF_SCENEGAMMA)||(vid.flags&(VID_SRGBAWARE|VID_FP16))||r_hdr_framebuffer.ival)
		{	//gamma ramps really need higher colour precision, otherwise the entire thing looks terrible.
			if ((r_refdef.flags & RDF_SCENEGAMMA) && sh_config.texfmt[PTI_RGBA16F])
				fmt = PTI_RGBA16F;
			else if (sh_config.texfmt[PTI_B10G11R11F])
				fmt = PTI_B10G11R11F;
			else if (sh_config.texfmt[PTI_RGBA16F])
				fmt = PTI_RGBA16F;
			else if (sh_config.texfmt[PTI_A2BGR10])
				fmt = PTI_A2BGR10;
		}

		sourcetex = R2D_RT_Configure(lwguard ? "rt/$lw2world" : "rt/$lastgameview", vid.fbpwidth, vid.fbpheight, fmt, rtflags);
		msaakey = fmt;
		if (fbdepth)
		{
			if (sh_config.texfmt[PTI_DEPTH24_8] && !r_shadow_shadowmapping.ival)
				fmt = PTI_DEPTH24_8;
			else if (sh_config.texfmt[PTI_DEPTH32])
				fmt = PTI_DEPTH32;
			else
				fmt = PTI_DEPTH16;
		}
		else
			fmt = PTI_INVALID;
		sourcedepth = (fmt != PTI_INVALID)?R2D_RT_Configure(lwguard ? "rt/$lw2worlddepth" : "rt/$lastgameviewdepth", vid.fbpwidth, vid.fbpheight, fmt, rtflags):r_nulltex;
		if (sourcedepth)
			fboflags = FBO_TEX_DEPTH;
		else
			fboflags = FBO_RB_DEPTH;

		oldfbo = GLBE_FBO_Update(&fbo_gameview, fboflags, &sourcetex, 1, sourcedepth, vid.fbpwidth, vid.fbpheight, 0);
		GLBE_SceneMSAA_Begin(sourcetex, sourcedepth, msaakey * 1024 + fmt);
		{
			extern cvar_t r_capturelog;
			if (r_capturelog.ival && !r_refdef.recurse && !(r_refdef.flags & RDF_NOWORLDMODEL) && TEXVALID(sourcetex))
				Con_Printf("[capture] GL scene-target %ux%u precision=%s\n", sourcetex->width, sourcetex->height,
					sourcetex->format == PTI_RGBA16F ? "fp16" : "non-fp16");
		}
		dofbo = true;
	}
	else if (vid.framebuffer)
	{
		vid.fbvwidth = vid.width;
		vid.fbvheight = vid.height;
		vid.fbpwidth = vid.framebuffer->width;
		vid.fbpheight = vid.framebuffer->height;
	}
	else
	{
		vid.fbvwidth = vid.width;
		vid.fbvheight = vid.height;
		vid.fbpwidth = vid.pixelwidth;
		vid.fbpheight = vid.pixelheight;
	}
	fsrview = fsrview && dofbo && TEXVALID(sourcetex) && !lwguard;
	r_refdef.flipcull = 0;
	if (lwcapture && !dofbo)
		lwcapture = false;	//FTESurf Patch 1914: no FBO after all: it draws into the HUD layer like any other

	if (qglPNTrianglesiATI)
	{
		if (gl_ati_truform_type.ival)
		{	//linear
			qglPNTrianglesiATI(GL_PN_TRIANGLES_NORMAL_MODE_ATI, GL_PN_TRIANGLES_NORMAL_MODE_LINEAR_ATI);
			qglPNTrianglesiATI(GL_PN_TRIANGLES_POINT_MODE_ATI, GL_PN_TRIANGLES_POINT_MODE_CUBIC_ATI);
		}
		else
		{	//quadric
			qglPNTrianglesiATI(GL_PN_TRIANGLES_NORMAL_MODE_ATI, GL_PN_TRIANGLES_NORMAL_MODE_QUADRATIC_ATI);
			qglPNTrianglesiATI(GL_PN_TRIANGLES_POINT_MODE_ATI, GL_PN_TRIANGLES_POINT_MODE_CUBIC_ATI);
		}
		qglPNTrianglesfATI(GL_PN_TRIANGLES_TESSELATION_LEVEL_ATI, r_tessellation_level.value);
	}

	if (gl_finish.ival)
	{
		RSpeedMark();
		qglFinish ();
		RSpeedEnd(RSPEED_SUBMIT);
	}

	if (r_speeds.ival)
	{
		time1 = Sys_DoubleTime ();
	}

	GLBudget_Set(GPUB_OTHER);	//FTESurf Patch 782: this view's clears and setup
	if (!(r_refdef.flags & RDF_NOWORLDMODEL) && R_RenderScene_Cubemap())
	{
		if (taaview)
			taastats.skipwhy = "a cubemap view";	//Patch 2278: r_taa_stats
		lwcapture = taaview = sbview = fsrview = false;	//not one perspective camera
	}
	else
	{
		if (taaview && !(TEXVALID(sourcetex) && TEXVALID(sourcedepth)))
			taastats.skipwhy = "no scene colour or depth target";	//Patch 2278: r_taa_stats
		taaview = taaview && TEXVALID(sourcetex) && TEXVALID(sourcedepth);
		sbview = sbview && TEXVALID(sourcetex) && TEXVALID(sourcedepth);
		speedblur.capture = sbview;	//FTESurf Patch 2276
		speedblur.captured = false;
		if (taaview)
		{
			unsigned int k = (taa.seq++ % 8) + 1;
			// A subpixel offset in the actual scene texture, including any LateWarp 2 guard band.
			taa.jx = (R_TAA_Halton(k, 2) - 0.5f) * 2.0f / sourcetex->width * r_taa_jitter.value;
			taa.jy = (R_TAA_Halton(k, 3) - 0.5f) * 2.0f / sourcetex->height * r_taa_jitter.value;
			taa.jitter = true;
			taa.curpvset = false;
		}
		GL_SetShaderState2D(false);

		R_Clear (dofbo);

	//	GLR_SetupFog ();

		// render normal view
		GLBudget_Set(GPUB_WAIT);	//FTESurf Patch 782: the world walk is CPU; the first batch ends the wait
		R_RenderScene (lwguard ? lwcrop : NULL);
		taa.jitter = false;	//FTESurf Patch 2183
		speedblur.capture = false;	//FTESurf Patch 2276
		if (lwcapture)
			LateWarp_ViewDrawn();	//FTESurf Patch 1914: the camera it was drawn with
		//FTESurf Patch 1230: this view's depth is in rt/$lastgameviewdepth -- unless its camera is one a
		//target view cannot match (the underwater fov wobble above, which target views skip; stereo).
		if (!rtview && r_scenedepth.ival && TEXVALID(sourcedepth) && r_refdef.stereomethod == STEREO_OFF &&
			!((r_refdef.flags & RDF_UNDERWATER) && !(r_refdef.flags & RDF_WATERWARP) && !r_uwnowarp))
			scene_depth_drawn = true;
	}

//	qglDisable(GL_FOG);

	if (r_speeds.ival)
	{
//		glFinish ();
		time2 = Sys_DoubleTime ();

		RQuantAdd(RQUANT_MSECS, (int)((time2-time1)*1000000));

	//	Con_Printf ("%3i ms  %4i wpoly %4i epoly\n", (int)((time2-time1)*1000), c_brush_polys, c_alias_polys);
	}

	checkglerror();

	//nettest: POST-PROCESS / RESOLVE bucket.  Everything from here to the end of this function --
	//the FBO pop, the scenepp_rescaled resolve blit that r_renderscale exists to feed, the whole
	//R_RenderPostProcess chain (gamma / waterwarp / custom / fxaa), R_BloomBlend, the R2D_Flush that
	//actually SUBMITS all of it, and motion blur -- sat in no RSPEED_* bucket at all.  Before this,
	//gl_rmain.c contained exactly one RSpeed pair in the whole file (the gl_finish block above), so
	//this entire stage was counted in Total refresh and CSQC Drawing yet attributed to nothing.
	//It is also the only stage that scales with r_renderscale on BOTH sides: the source read scales
	//with renderscale^2, the write with the output resolution.
	{
	RSpeedMark();

	GLBudget_Set(GPUB_POSTPROC);	//FTESurf Patch 782
	//update stuff now that we're not rendering the 3d scene
	if (dofbo)
	{
		GLBE_SceneMSAA_End();	//FTESurf Patch 1260: into rt/$lastgameview, under this bucket
		GLBE_FBO_Pop(oldfbo);
	}
	//Preserve the named textures (including already cached shader handles)
	//at the regular render scale; only the presenter sees the wider targets.
	if (lwguard)
		GL_LateWarp2_CropView(sourcetex, scene_depth_drawn ? sourcedepth : r_nulltex, vieww, viewh, rtflags);
	if (scene_depth_drawn)
		R_SceneDepthDrawn(1);
	if (lwcapture)	//the finished picture (including post-process) goes to the scene target
		GL_LateWarp_SceneBegin(sourcedepth, lwoutw, lwouth, lwguard ? lwcrop : NULL);

	GLBE_RenderToTextureUpdate2d(false);
	GL_Set2D (2);

	if (taaview)
	{
		texid_t resolved = R_TAA_Pass(sourcetex, sourcedepth, lw2view);	//first, on the full scene as drawn
		if (resolved != sourcetex)
			r_refdef.flags &= ~RDF_ANTIALIAS;	//TAA replaces FXAA only if it ran
		sourcetex = resolved;
	}
	if (sbview)
		sourcetex = R_SpeedBlur_Pass(sourcetex, sourcedepth, rtflags);	//FTESurf Patch 2276: after r_taa (its history stays sharp)

	// SCENE POST PROCESSING

	if (forcedfb && !(r_refdef.flags & RDF_ALLPOSTPROC))
	{
		qboolean rcas = false;
		if (fsrview)
			sourcetex = R_FSR_Pass(sourcetex, &rcas);	//FTESurf Patch 2365: RCAS, if due, draws to the screen
		GLBE_FBO_Sources(sourcetex, sourcedepth);
		if (rcas)
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 0, 1, 1, fsr.rcas);	//(its shader flips)
		else
			R2D_Image(r_refdef.vrect.x, r_refdef.vrect.y, r_refdef.vrect.width, r_refdef.vrect.height, 0, 1, 1, 0, scenepp_rescaled);
	}
	else
	{
		if (fsrview)
			sourcetex = R_FSR_Pass(sourcetex, NULL);	//FTESurf Patch 2365: the passes below get the output size
		sourcetex = R_RenderPostProcess (sourcetex, sourcedepth, RDF_WATERWARP, uwpostproc, "rt/$waterwarped");
		sourcetex = R_RenderPostProcess (sourcetex, sourcedepth, RDF_CUSTOMPOSTPROC, custompostproc, "rt/$postproced");
		if ((r_refdef.flags & RDF_BLOOM) && R_SourceBloom())
			sourcetex = GLR_BloomPass(sourcetex, sourcedepth, rtview, lwguard ? lwcrop : NULL, &aebloomed);
		// Author grade sees Source bloom; display controls still follow the grade.
		sourcetex = R_RenderPostProcess (sourcetex, sourcedepth, RDF_COLOURCORRECT, ccpostproc, "rt/$colourcorrected");
		if (r_refdef.flags & RDF_SCENEGAMMA)
		{
			if (V_UseSceneGamma())
				R2D_ImageColours (v_gammainverted.ival?v_gamma.value:(1/v_gamma.value), v_contrast.value, v_brightness.value, v_contrastboost.value);
			else	//FTESurf Patch 1785: here only to dither; the hardware ramp does the gamma
				R2D_ImageColours (1, 1, 0, 1);
			sourcetex = R_RenderPostProcess (sourcetex, sourcedepth, RDF_SCENEGAMMA, scenepp_gamma, "rt/$gammaed");
			R2D_ImageColours (1, 1, 1, 1);
		}
		sourcetex = R_RenderPostProcess (sourcetex, sourcedepth, RDF_ANTIALIAS, scenepp_antialias, "rt/$antialiased");
		if (r_refdef.flags & RDF_BLOOM)
			GLR_BloomPass(sourcetex, sourcedepth, rtview, lwguard ? lwcrop : NULL, &aebloomed);
	}

	if (R2D_Flush)
		R2D_Flush();

	GLBE_FBO_Sources(r_nulltex, r_nulltex);

	if (gl_motionblur.value>0 && gl_motionblur.value < 1 && qglCopyTexImage2D)
		R_RenderMotionBlur();

	if (gl_screenangle.value)
		GL_Set2D (false);	//make sure any hud stuff is rotated properly.
	GLBudget_Set(GPUB_2D);	//FTESurf Patch 782: after the 3D view come the HUD, menus and console

	RSpeedEnd(RSPEED_POSTPROC);
	}
	//FTESurf Patch 1764: the finished view, before CSQC draws its HUD over it.  FTESurf Patch 2196: after a bloom that
	//Patch 1915 could meter before, this call only collects a read and eases: one in flight at the bloom, or the 0.1 s
	//coming due during it, issued a read here on the bloomed view (bhop_eazy, r_bloom 1: 4 reads in 75 saw "bright 1.0"
	//and pulled the exposure to 0.75)
	GLR_AutoExposureFrame(rtview, lwguard ? lwcrop : NULL, !aebloomed);
	if (lwcapture)
		GL_LateWarp_SceneEnd();	//FTESurf Patch 1914: back to the HUD layer for CSQC's HUD

	checkglerror();
}

#endif
