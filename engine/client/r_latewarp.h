/*
FTESurf Patch 1914: r_latewarp, a late camera warp just before the buffer swap.

The frame is drawn as usual from the angles the mouse had when the frame began. Just before the
swap the mouse is read once more, and the finished 3D picture is turned to that newer angle (a pure
camera rotation, so the remap is exact for every depth); the HUD is drawn on top unmoved. What the
player sees is up to one frame's render time fresher. Nothing the game simulates, sends or records
changes: the warp only reads input, and the next frame consumes it exactly as it would have.

This file is the renderer-neutral half. A backend (gl/ now, vk/ later) provides four redirects;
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
  4. After the swap, LateWarp_FrameEnd().

Shader: "latewarp" is a builtin program, shaders/glsl/latewarp.glsl for GL and shaders/vulkan/latewarp.glsl
for Vulkan (its SPIR-V blob is already in gl/r_bishaders.h). Its vertex texcoord is the warped source position,
its lightmap texcoord the pixel's own; s_diffuse is the scene, s_fullbright the scene's depth (white: none), and
it holds the viewmodel (depth < 1/3, the range gl_rmain.c's m_projection_view squeezes it into) where it was drawn.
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
	LW_NUMWHY
} latewarp_why_t;

void LateWarp_Init(void);					//cvars and commands (Renderer_Init)

//the backend contract (see above)
qboolean LateWarp_FrameBegin(qboolean supported);	//supported: the backend can redirect (FBOs, split blends, GLSL)
qboolean LateWarp_ViewQualifies(void);
void LateWarp_ViewDrawn(void);
void LateWarp_DrawComposite(texid_t scene, texid_t scenedepth, texid_t hud, qboolean flipt);
void LateWarp_FrameEnd(void);
qboolean LateWarp_Capturing(void);		//between FrameBegin and FrameEnd of a capturing frame
void LateWarp_FrameAbort(void);			//a frame that never reached its composite (the backend's per-frame reset)
qboolean LateWarp_SceneDrawn(void);		//this frame's qualifying view has been captured

//set by the video driver while it lives: dispatch whatever input the window system has queued into
//in_generic.c's event ring. It must never drain the ring (IN_Commands does that next frame) and must
//not resize or restart anything. NULL: the warp sees only input already in the ring.
extern void (*latewarp_pumpinput)(void);

//in_generic.c, read-only (Patch 1914): the yaw/pitch change IN_MoveMouse will make from the mouse
//counts received but not yet applied, with the current settings and nothing more arriving.
latewarp_why_t IN_LateWarp_PendingLook(int pnum, float *dpitch, float *dyaw, int *events);
qboolean IN_JournalRecording(void);

#endif
