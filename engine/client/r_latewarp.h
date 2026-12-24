/*
FTESurf Patch 1914: r_latewarp, a late camera warp just before the buffer swap.

The frame is drawn as usual from the angles the mouse had when the frame began. Just before the
swap the mouse is read once more, and the finished 3D picture is turned to that newer angle (a pure
camera rotation, so the remap is exact for every depth); the HUD is drawn on top unmoved. What the
player sees is up to one frame's render time fresher. Nothing the game simulates, sends or records
changes: the warp only reads input, and the next frame consumes it exactly as it would have.

This file is the renderer-neutral half. A backend (gl/, and vk/ since Patch 2657) provides four redirects;
everything else -- deciding, the input look-ahead, the matrix and the composite draw -- is here.

THE BACKEND CONTRACT, in frame order. A Vulkan port implements the same four points:

  1. LateWarp_FrameBegin() returns true: from here until the composite, everything drawn "to the
     window" goes to a HUD layer instead -- a window-sized colour target (with depth/stencil, for
     3D views CSQC draws straight to the screen), cleared to transparent black, into which 2D
     blends write premultiplied coverage alpha (GL: Patch 871's coverage blend).
  2. The first 3D view of the frame for which LateWarp_ViewQualifies() is true renders its scene as
     always, then the backend calls LateWarp_ViewDrawn() and sends that view's final post-process
     pass (and anything else that reads the finished view: auto-exposure, motion blur) to a
     separate window-sized SCENE target, keeping the scene's depth texture. Then back to the HUD layer.
  3. Just before the swap the backend binds the real window in 2D mode, clears its colour, and
     calls LateWarp_DrawComposite(scene, scenedepth, hudlayer, flipt). flipt: the targets'
     texture rows run bottom-up (GL) rather than top-down.
  4. After the swap, LateWarp_FrameEnd(swapstart, target).

Shader: "latewarp" is a builtin program, shaders/glsl/latewarp.glsl for GL and shaders/vulkan/latewarp.glsl
for Vulkan (Patch 2657; it takes e_latewarp's four numbers as the mesh's vertex colour). The vertex texcoord is
the warped source numerator, its lightmap texcoord the pixel's own. e_latewarp.yzw is the denominator in the latter's
coordinates. s_diffuse is the scene, s_fullbright the scene's depth (white: none), and
it holds the viewmodel where it was drawn: depth under e_latewarp.x (Patch 2278: R_ViewmodelDepthLimit of the captured
view, ~0.667 on GL; a fixed 1/3 before, which held almost none of it; on Vulkan the band is [0.33, 0.667)).
*/
#ifndef R_LATEWARP_H
#define R_LATEWARP_H

typedef enum
{
	LW_WARPED,		//the frame was turned to the newer angle (or the mouse had not moved: identity)
	LW_OFF,			//r_latewarp 0
	LW_UNSUPPORTED,	//the renderer lacks what the backend needs
	LW_NOTPLAYING,	//not in a game: loading, demo playback, intermission, disconnected
	LW_RECORDING,	//a run is recording (TF_RECORDING, the edge the .view opens on): drawn as today
	LW_JOURNAL,		//the raw input journal is open: drawn as today
	LW_CAPTURE,		//video capture, VR, stereo, splitscreen, gl_screenangle, a software brighten pass
	LW_NOVIEW,		//no 3D view this frame qualified
	LW_PROJECTION,	//the view's matrices were not the plain perspective camera of its angles
	LW_ANGLES,		//the angles drawn were not the player's own (spectating, a QC angle lock, 6DOF)
	LW_INPUTFREE,	//the mouse does not turn the view right now (menus, cursor, TAS lock, +strafe)
	LW_NOCHEATS,	//Patch 1928: r_latewarp 2 needed the server's cheats on (unused since Patch 1938)
	LW_UNDECLARED,	//Patch 1938: a recorded run whose csprogs did not declare the warp in its .view header
	LW_NUMWHY
} latewarp_why_t;

void LateWarp_Init(void);					//cvars and commands (Renderer_Init)

//the backend contract (see above)
qboolean LateWarp_FrameBegin(qboolean supported);	//supported: the backend can redirect (FBOs, split blends, GLSL)
qboolean LateWarp_ViewQualifies(void);
void LateWarp_ViewDrawn(void);
void LateWarp_DrawComposite(texid_t scene, texid_t scenedepth, texid_t hud, qboolean flipt);
void LateWarp_DrawStill(texid_t scene, texid_t hud, qboolean flipt);	//FTESurf Patch 2700: unturned, for a screenshot
void LateWarp_FrameEnd(double swapstart, double target);
qboolean LateWarp_Capturing(void);		//between FrameBegin and FrameEnd of a capturing frame
void LateWarp_FrameAbort(void);			//a frame that never reached its composite (the backend's per-frame reset)
qboolean LateWarp_SceneDrawn(void);		//this frame's qualifying view has been captured

//set by the video driver while it lives: dispatch whatever input the window system has queued into
//in_generic.c's event ring. It must never drain the ring (IN_Commands does that next frame) and must
//not resize or restart anything. NULL: the warp sees only input already in the ring.
extern void (*latewarp_pumpinput)(void);
/*FTESurf Patch 2696: set by a backend that can hold the composite until the graphics card has drawn what it submitted
  for this frame (Vulkan). The mouse read that follows is then only the composite's own draw older than the picture.
  Called just before the pump, and only when the mouse is turning the view. NULL: read the mouse at once.*/
extern void (*latewarp_waitscene)(void);

/*FTESurf Patch 1928: r_latewarp 2. The renderer backend runs a presenter thread that shows the newest published frame
  re-turned to the mouse at the display rate; gl/gl_latewarp2.c is the GL/EGL/Wayland one. These are its core pieces.*/
typedef struct
{
	qboolean scene;				//a qualifying view was captured into this frame's scene target
	qboolean warp;				//presenter may turn it (player's own angles, mouse turning the view, declared if recording)
	float proj[16], view[16];	//the camera it was drawn with (simulated angles)
	vec3_t angles;
	vrect_t vrect;
	float yawpercount, pitchpercount;	//degrees per mouse count, signed; 0: that axis does not turn the view
	float viewpitch, minpitch, maxpitch;	//CL_ClampPitch's clamp, about the pitch this frame simulated
	qboolean viewmodel;			//r_latewarp_viewmodel: hold the viewmodel (depth < vmdepth) still
	float vmdepth;				//Patch 2278: R_ViewmodelDepthLimit of the view drawn
	qboolean pos;				//move with the player too
	int posgrid;				//r_latewarp_posgrid, pixels a mesh cell
	vec3_t origin;				//the eye it was drawn from
	vec3_t velocity;			//the player's predicted velocity then
	vec3_t debugmove;			//r_latewarp_debugmove: a fixed eye offset instead (tests)
	float spin;					//r_latewarp_debugspin, degrees of yaw a second
	float debugturn[2];			//r_latewarp_debugturn: a fixed extra yaw and pitch (tests)
} latewarp_snap_t;
latewarp_why_t LateWarp2_Gate(qboolean supported);	//main thread, each refresh
void LateWarp_Snapshot(latewarp_snap_t *snap);		//main thread, before the swap
int LateWarp2_SwapInterval(void);
int LateWarp2_Cap(void);
int LateWarp2_AutoCap(void);
float LateWarp_RenderFPS(float fps);
qboolean LateWarp_MenuSet(int option, float value);
float LateWarp_Look(float viewpitch, float minpitch, float maxpitch, float *pitch, float *yaw);
int LateWarp2_Overscan(void);	//mode 2 guard band per edge, percent of window size
qboolean LateWarp_Reprojection(const float *proj, const vec3_t angles, const vec3_t origin, float dpitch, float dyaw,
	const vec3_t neworigin, float *M);	//pure
const char *LateWarp_WhyName(latewarp_why_t why);
qboolean LateWarp_Homography(const float *proj, const float *view, const vec3_t angles, float dpitch, float dyaw, float *H);	//pure
qboolean LateWarp_ViewCheck(const float *view, const vec3_t angles);	//pure
extern void (*latewarp2_stats)(qboolean reset);			//set by the backend's presenter for r_latewarp_stats
extern void (*latewarp2_shot)(const char *name);	//and for r_latewarp_shot
extern qboolean latewarp2_active;					//the presenter runs (the main thread draws to no window)

//in_generic.c, read-only (Patch 1914): the yaw/pitch change IN_MoveMouse will make from the mouse
//counts received but not yet applied, with the current settings and nothing more arriving.
latewarp_why_t IN_LateWarp_PendingLook(int pnum, float *dpitch, float *dyaw, int *events);
qboolean IN_JournalRecording(void);
qboolean IN_LateWarp_LookScale(int pnum, float *yawpercount, float *pitchpercount);	//Patch 1928, read-only
void IN_MouseMoveAt(double when, unsigned int devid, float x, float y);	//Patch 1938: a report stamped when it arrived
void IN_Journal_LateWarp(int mode, float maxdeg, int positional);		//Patch 1938: the 'lw' record
unsigned int IN_JournalNegativeDt(void);								//Patch 1938: lines clamped to dt 0 (must stay 0)
void IN_LateWarp_Restamped(unsigned int *count, double *maxsecs);		//Patch 1938: forwarded stamps raised to keep order
//r_latewarp.c, Patch 1938: the mode in force, latched while a run records (see LateWarp_RunLatch)
void LateWarp_JournalTuple(int *mode, float *maxdeg, int *positional);
void LateWarp_RunLatch(void);
qboolean LateWarp_TestsAllowed(void);	//r_latewarp_debugspin may act (server sv_cheats, not recording, no journal)
float *CSQC_LateWarpAck(void);	//pr_csqc.c: the csprogs' latewarp_runack global, NULL if it has none
qboolean CSQC_LookHeld(void);	//pr_csqc.c: FTESurf Patch 2518, the csprogs pins the view (input_lookheld)

#endif
