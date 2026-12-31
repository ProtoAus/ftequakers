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
// input.h -- external (non-keyboard) input devices

void IN_ReInit (void);

void IN_Init (void);
float IN_DetermineMouseRate(void);

void IN_Shutdown (void);

void IN_Commands (void);
void IN_Commands_Editor(void);
// oportunity for devices to stick commands on the script buffer

void IN_Touch_BlockGestures(unsigned int devid);	//prevents any gestures from being generated from the same touch event.
int IN_Touch_Fallback(unsigned int devid);		//decides whether a tap should be attack/jump according to m_touchstrafe
qboolean IN_Touch_MouseIsAbs(unsigned int devid);

void IN_Move (float *nudgemovements, float *absmovements, int pnum, float frametime);
// add additional movement on top of the keyboard move cmd

extern cvar_t in_xflip;

extern float mousecursor_x, mousecursor_y;
extern float mousemove_x, mousemove_y;

void IN_ActivateMouse(void);
void IN_DeactivateMouse(void);

int CL_TargettedSplit(qboolean nowrap);

//specific events for the system-specific input code to call. may be called outside the main thread (so long as you don't call these simultaneously - ie: use a mutex or only one input thread).
void IN_KeyEvent(unsigned int devid, int down, int keycode, int unicode);		//don't use IN_KeyEvent for mice if you ever use abs mice...
void IN_MouseMove(unsigned int devid, int abs, float x, float y, float z, float size);
void IN_JoystickAxisEvent(unsigned int devid, int axis, float value);
void IN_Accelerometer(unsigned int devid, float x, float y, float z);
void IN_Gyroscope(unsigned int devid, float pitch, float yaw, float roll);
qboolean IN_SetHandPosition(const char *devname, vec3_t org, vec3_t ang, vec3_t vel, vec3_t avel);

//FTESurf Patch 202: the raw input journal.  Drop is called from CL_ClearState, so a
//map change or a disconnect throws the buffer away WITHOUT writing it -- the server
//discards its half of the recording at the same moment, so a salvaged journal would
//be an orphan.  Note is the gamecode's hook for marking save/load points.
void IN_Journal_Drop(void);
void IN_Journal_AbortClose(void);	/*main-only nonlocal unwind, before host_abort*/
void IN_Journal_Note(const char *text);
/*FTESurf Patch 311: called by every input entry point that is NOT a platform
  backend -- the plugin input API and the in_journal_synth test command -- so the
  journal is poisoned by the INJECTION rather than by one known caller.  See the
  essay above the definition for what it does and does not cover.*/
void IN_Journal_MarkSynth(const char *source);

//FTESurf Patch 293: the per-frame view record.  ViewDelta is fed by IN_MoveMouse
//once per pointer; View is called ONCE per seat-0 accumulate frame, from
//CL_AccumlateInput immediately after CL_ClampPitch, because that is the first
//moment the angle those counts produced actually exists.
void IN_Journal_ViewDelta(float dx, float dy, int flags);
void IN_Journal_ViewRaw(float dx, float dy);	/*Patch 312: the counts as the RING delivered them, before in_xflip and every other transform -- the other end of the window a delta-mutating hook occupies*/
void IN_Journal_ViewKeyboard(float dpitch, float dyaw, double ft, unsigned keys, float rot, double end, qboolean endsys);	/*Patch 305: the non-mouse angle change, so the P293 identity closes on a keyboard turn*/
/*Patch 2390: the 'kt' keys field -- per slot the button's state bits as CL_KeyState read them (1 held, 2 pressed,
  4 released this frame; 0 where CL_AdjustAngles did not read it), slot*3 up, then flags -- and the 'kb' held mask
  (bit = slot, then KTURN_HELD_KLOOK/SPEED/STRAFE).*/
#define KTURN_SLOT_LEFT		0
#define KTURN_SLOT_RIGHT	1
#define KTURN_SLOT_LEFT2	2
#define KTURN_SLOT_RIGHT2	3
#define KTURN_SLOT_LOOKUP	4
#define KTURN_SLOT_LOOKDOWN	5
#define KTURN_SLOT_FORWARD	6	/*read only under +klook*/
#define KTURN_SLOT_BACK		7
#define KTURN_SPEED			(1u<<24)	/*+speed held: cl_anglespeedkey applied*/
#define KTURN_STRAFE		(1u<<25)	/*+strafe held: no keyboard yaw*/
#define KTURN_KLOOK			(1u<<26)	/*+klook held: +forward/+back turn the pitch*/
#define KTURN_GROUND		(1u<<27)	/*Patch 2803: +left/+right turned at cl_yawspeed_ground*/
#define KTURN_HELD_KLOOK	(1u<<8)
#define KTURN_HELD_SPEED	(1u<<9)
#define KTURN_HELD_STRAFE	(1u<<10)
void IN_Journal_TurnButtons(unsigned held, int key);
unsigned CL_TurnButtonsHeld(void);
void IN_Journal_View(const float *viewangles);
void IN_Journal_AngleBegin(const float *angles);
void IN_Journal_AngleEnd(const float *angles);
void IN_Journal_AngleOperation(const char *nonce, const char *op, const char *basis,
	const char *fmt, const char *hex, const char *disposition, const float *before, const float *after,
	const char *packet);	// P1865: a delta's incoming packet sequence (NULL for ABS: the v1 line is unchanged)
void IN_Journal_TickSlots(unsigned int frame, int seq, int n, float slotms, double framems, double fmsum, float lag,
	int aimed, const float *from, const float *to);	// Patch 2280: the 'tk' record (cl_input.c CL_TickJournal)
void IN_Journal_TickState(qboolean active, int seq, unsigned int frame);	// Patch 2280: the 'tkon' record
qboolean IN_Journal_TickShut(void);	// Patch 2280: no per-tick commands while true
qboolean IN_Journal_TickStatePending(qboolean active);


//system-specific functions
void INS_Move (void);
void INS_Accumulate (void);
void INS_ClearStates (void);
void INS_ReInit (void);
void INS_Init (void);
void INS_Shutdown (void);
void INS_Commands (void);	//final chance to call IN_MouseMove/IN_KeyEvent each frame
void INS_EnumerateDevices(void *ctx, void(*callback)(void *ctx, const char *type, const char *devicename, unsigned int *qdevid));
void INS_SetupControllerAudioDevices(qboolean enabled);	//creates audio devices for each controller (where controllers have their own audio devices)

enum controllertype_e
{
	CONTROLLER_NONE,
	CONTROLLER_UNKNOWN,		//its all just numbers. could be anything
	CONTROLLER_XBOX,		//ABXY
	CONTROLLER_PLAYSTATION,	//XOSqareTriangle
	CONTROLLER_NINTENDO,	//BAYX...
	CONTROLLER_VIRTUAL		//its fucked. no idea what mappings they're using at all. could be keyboard.
};
enum controllertype_e INS_GetControllerType(int id);
void INS_Rumble(int joy, quint16_t amp_low, quint16_t amp_high, quint32_t duration);
void INS_RumbleTriggers(int joy, quint16_t left, quint16_t right, quint32_t duration);
void INS_SetLEDColor(int id, vec3_t color);
void INS_SetTriggerFX(int id, const void *data, size_t size);
qboolean INS_KeyToLocalName(int qkey, char *buf, size_t bufsize);	//returns a name for the key, according to their keyboard layout AND system language(hopefully), or false on unsupported/error. result may change at any time (eg: tap alt+shift on windows)

#define DEVID_UNSET ~0u

extern cvar_t	cl_splitscreen;
extern cvar_t	cl_nodelta;
extern cvar_t	cl_c2spps;
extern cvar_t	cl_c2sImpulseBackup;
extern cvar_t	cl_netfps;
extern cvar_t	cl_queueimpulses;
extern cvar_t	cl_smartjump;
extern cvar_t	cl_run;
extern cvar_t	cl_fastaccel;
extern cvar_t	cl_rollspeed;
extern cvar_t	cl_prydoncursor;
extern cvar_t	cl_instantrotate;
extern cvar_t	in_xflip;
extern cvar_t	in_windowed_mouse;	//if 0, uses absolute mouse coords allowing the mouse to be used for other programs too. ignored when fullscreen (and reliable).
extern cvar_t	prox_inmenu;
extern cvar_t	cl_forceseat;
