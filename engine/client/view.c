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
// view.c -- player eye positioning

#include "quakedef.h"

#include "winquake.h"
#include "glquake.h"
#include "shader.h"
#include "com_mesh.h"	//FTESurf Patch 291: galiasinfo_t and Mod_ShaderForSkin, so shader_here can name a model's material

#include <ctype.h> // for isdigit();

cvar_t r_projection = CVARD("r_projection", "0", "0: regular perspective.\n1: stereographic.\n2: fisheye.\n3: panoramic.\n4: lambert azimuthal equal-area.\n5: equirectangular.\n6: panini.");
cvar_t ffov = CVARFD("ffov", "", 0, "Allows you to set a specific field of view for when a custom projection is specified. If empty, will use regular fov cvar, which might get messy.");
#if defined(_WIN32) && !defined(MINIMAL)
//amusing gimmick / easteregg.
#include "winquake.h"
static cvar_t itburnsitburnsmakeitstop = CVARFD("itburnsitburnsmakeitstop", "0", CVAR_NOTFROMSERVER, "Ouch");
#endif

/*

The view is allowed to move slightly from it's true position for bobbing,
but if it exceeds 8 pixels linear distance (spherical, not box), the list of
entities sent from the server may not include everything in the pvs, especially
when crossing a water boudnary.

*/

#ifdef SIDEVIEWS
static struct
{
	cvar_t enabled;
	cvar_t x;
	cvar_t y;
	cvar_t scalex;
	cvar_t scaley;
	cvar_t yaw;
} sideview[SIDEVIEWS] = {
	{CVAR("v2_enabled", "2"),	CVAR("v2_x", "0"),		CVAR("v2_y", "0"),	CVAR("v2_scalex", "0.25"),	CVAR("v2_scaley", "0.25"), CVAR("v2_yaw", "180")},
#if SIDEVIEWS > 1
	{CVAR("v3_enabled", "2"),	CVAR("v3_x", "0.25"),	CVAR("v3_y", "0"),	CVAR("v3_scalex", "0.25"),	CVAR("v3_scaley", "0.25"), CVAR("v3_yaw", "90")},
#endif
#if SIDEVIEWS > 2
	{CVAR("v4_enabled", "2"),	CVAR("v4_x", "0.5"),	CVAR("v4_y", "0"),	CVAR("v4_scalex", "0.25"),	CVAR("v4_scaley", "0.25"), CVAR("v4_yaw", "270")},
#endif
#if SIDEVIEWS > 3
	{CVAR("v5_enabled", "2"),	CVAR("v5_x", "0.75"),	CVAR("v5_y", "0"),	CVAR("v5_scalex", "0.25"),	CVAR("v5_scaley", "0.25"), CVAR("v5_yaw", "0")},
#endif
};
#endif

cvar_t	cl_rollspeed			= CVARD("cl_rollspeed", "200", "Controls the speed required to reach cl_rollangle's tilt.");
static cvar_t	cl_rollangle			= CVARD("cl_rollangle", "2.0", "Controls the maximum view should tilt while strafing.");
static cvar_t	cl_rollalpha			= CVARD("cl_rollalpha", "20", "Controls the speed at which the view rolls according to sideways movement.");
static cvar_t	v_deathtilt				= CVARD("v_deathtilt", "1", "Specifies whether to tilt the view when dead.");

static cvar_t	cl_bob					= CVARD("cl_bob","0.02", "Controls how much the camera position should bob up down as the player runs around.");
static cvar_t	cl_bobcycle				= CVAR("cl_bobcycle","0.6");
static cvar_t	cl_bobup				= CVAR("cl_bobup","0.5");

static cvar_t	cl_bobmodel				= CVARD("cl_bobmodel", "0", "Controls whether the viewmodel should bob up and down as the player runs around.");
static cvar_t	cl_bobmodel_side		= CVAR("cl_bobmodel_side", "0.15");
static cvar_t	cl_bobmodel_up			= CVAR("cl_bobmodel_up", "0.06");
static cvar_t	cl_bobmodel_speed		= CVAR("cl_bobmodel_speed", "7");

static cvar_t	v_kicktime				= CVARD("v_kicktime", "0.5", "This controls how long viewangle changes from taking damage will last.");
static cvar_t	v_kickroll				= CVARD("v_kickroll", "0.6", "This controls part of the strength of viewangle changes from taking damage.");
static cvar_t	v_kickpitch				= CVARD("v_kickpitch", "0.6", "This controls part of the strength of viewangle changes from taking damage.");

static cvar_t	v_iyaw_cycle			= CVAR("v_iyaw_cycle", "2");
static cvar_t	v_iroll_cycle			= CVAR("v_iroll_cycle", "0.5");
static cvar_t	v_ipitch_cycle			= CVAR("v_ipitch_cycle", "1");
static cvar_t	v_iyaw_level			= CVAR("v_iyaw_level", "0.3");
static cvar_t	v_iroll_level			= CVAR("v_iroll_level", "0.1");
static cvar_t	v_ipitch_level			= CVAR("v_ipitch_level", "0.3");
static cvar_t	v_idlescale				= CVARD("v_idlescale", "0", "Enable swishing of the view (whether idle or otherwise). Often used for concussion effects.");

cvar_t	crosshair				= CVARF("crosshair", "1", CVAR_ARCHIVE);
cvar_t	crosshaircolor			= CVARF("crosshaircolor", "255 255 255", CVAR_ARCHIVE); //QSSM misnamed it...
cvar_t	crosshairsize			= CVARF("crosshairsize", "8", CVAR_ARCHIVE);	//QS has scr_crosshairscale, but its a multiplier rather than (vritual) size.

cvar_t	cl_crossx				= CVARF("cl_crossx", "0", CVAR_ARCHIVE);
cvar_t	cl_crossy				= CVARF("cl_crossy", "0", CVAR_ARCHIVE);
cvar_t	crosshaircorrect		= CVARFD("crosshaircorrect", "0", CVAR_SEMICHEAT, "Moves the crosshair around to represent the impact point of a weapon positioned below the actual view position.");
cvar_t	crosshairimage			= CVARD("crosshairimage", "", "Enables the use of an external/custom crosshair image");
cvar_t	crosshairalpha			= CVAR("crosshairalpha", "1");

static qboolean v_skyroom_set;
static vec4_t v_skyroom_origin;
static vec4_t v_skyroom_orientation;
static void QDECL V_Skyroom_Changed(struct cvar_s *var, char *oldvalue)
{
	char tok[64];
	char *line = var->string;
	if (*line)
		v_skyroom_set = true;
	else
		v_skyroom_set = false;
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_origin[0] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_origin[1] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_origin[2] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_origin[3] = atof(tok);

	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_orientation[3] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_orientation[0] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_orientation[1] = atof(tok);
	line = COM_ParseTokenOut(line, NULL, tok, sizeof(tok), NULL);
	v_skyroom_orientation[2] = atof(tok);
}
cvar_t	v_skyroom		= CVARFCD("skyroom", "", CVAR_SEMICHEAT, V_Skyroom_Changed, "Specifies the center position of the skyroom's view. Skyrooms are drawn instead of skyboxes (typically with their own skybox around them). Entities in skyrooms will be drawn only when r_ignoreentpvs is 0. Can also be set with the _skyroom worldspawn key. This is overriden by csqc's VF_SKYROOM_CAMERA.");

static cvar_t	gl_cshiftpercent		= CVAR("gl_cshiftpercent", "100");
cvar_t	gl_cshiftenabled		= CVARFD("gl_polyblend", "1", CVAR_ARCHIVE, "Controls whether temporary whole-screen colour changes should be honoured or not. Change gl_cshiftpercent if you want to adjust the intensity.\nThis does not affect v_cshift commands sent from the server.");
cvar_t	gl_cshiftborder			= CVARD("gl_polyblend_edgesize", "128", "This constrains colour shifts to the edge of the screen, with the value specifying the size of those borders.");

static cvar_t	v_bonusflash			= CVARD("v_bonusflash", "1", "Controls the strength of temporary screen flashes when picking up items (gl_polyblend must be enabled).");

cvar_t  v_contentblend			= CVARFD("v_contentblend", "1", CVAR_ARCHIVE, "Controls the strength of underwater colour tints (gl_polyblend must be enabled).");
static cvar_t	v_damagecshift			= CVARD("v_damagecshift", "1", "Controls the strength of damage-taken colour tints (gl_polyblend must be enabled).");
static cvar_t	v_quadcshift			= CVARD("v_quadcshift", "1", "Controls the strength of quad-damage colour tints (gl_polyblend must be enabled).");
static cvar_t	v_suitcshift			= CVARD("v_suitcshift", "1", "Controls the strength of envirosuit colour tints (gl_polyblend must be enabled).");
static cvar_t	v_ringcshift			= CVARD("v_ringcshift", "1", "Controls the strength of ring-of-invisibility colour tints (gl_polyblend must be enabled).");
static cvar_t	v_pentcshift			= CVARD("v_pentcshift", "1", "Controls the strength of pentagram-of-protection colour tints (gl_polyblend must be enabled).");
static cvar_t	v_gunkick				= CVARD("v_gunkick", "0", "Controls the strength of view angle changes when firing weapons.");
cvar_t	v_gunkick_q2			= CVARD("v_gunkick_q2", "1", "Controls the strength of view angle changes when firing weapons (in Quake2).");
static cvar_t	v_viewmodel_quake		= CVARD("r_viewmodel_quake", "0", "Controls whether to use weird viewmodel movements from vanilla quake.");	//name comes from MarkV.

cvar_t	v_viewheight			= CVARF("v_viewheight", "0", CVAR_ARCHIVE);
//static cvar_t	v_projectionmode		= CVARF("v_projectionmode", "0", CVAR_ARCHIVE);

static cvar_t	v_depthsortentities		= CVARAD("v_depthsortentities", "0", "v_reorderentitiesrandomly", "Reorder entities for transparency such that the furthest entities are drawn first, allowing nearer transparent entities to draw over the top of them.");

#ifdef QUAKESTATS
static cvar_t	scr_autoid				= CVARD("scr_autoid", "1", "Display nametags above all players while spectating.");
static cvar_t	scr_autoid_team			= CVARD("scr_autoid_team", "0", "Display nametags above team members. 0: off. 1: display with half-alpha if occluded. 2: hide when occluded.");
static cvar_t	scr_autoid_health		= CVARD("scr_autoid_health", "1", "Display health as part of nametags (when known).");
static cvar_t	scr_autoid_armour		= CVARD("scr_autoid_armor", "1", "Display armour as part of nametags (when known).");
static cvar_t	scr_autoid_weapon		= CVARD("scr_autoid_weapon", "1", "Display the player's best weapon as part of their nametag (when known).");
static cvar_t	scr_autoid_weapon_mask	= CVARD("scr_autoid_weapon_mask", "126", "Mask of bits for weapon icons to actually show.\n+1: Shotgun.\n+2: Super Shotgun.\n+4: Nail Gun.\n+8: Super Nail Gun.\n+16: Grenade Launcher.\n+32: Rocket Launcher.\n+64: Lightning\nShowing only RL and GL is 96\n");
static cvar_t	scr_autoid_teamcolour	= CVARD("scr_autoid_teamcolour", STRINGIFY(COLOR_BLUE), "The colour for the text on the nametags of team members.");
static cvar_t	scr_autoid_enemycolour	= CVARD("scr_autoid_enemycolour", STRINGIFY(COLOR_WHITE), "The colour for the text on the nametags of non-team members.");
#endif

cvar_t	chase_active			= CVAR("chase_active", "0");
static cvar_t cl_surf_camera = CVARFD("cl_surf_camera", "0", CVAR_ARCHIVE|CVAR_NOTFROMSERVER,
	"Surf camera: 0 = first person with automatic crash views, 1 = third person, 2 = first person without crash views.");

static void V_SurfThirdPerson_f(void)
{
	if (Cmd_IsInsecure())
		return;
	Cvar_SetValue(&chase_active, 0);
	Cvar_SetValue(&cl_surf_camera, 1);
}

static void V_SurfFirstPerson_f(void)
{
	if (Cmd_IsInsecure())
		return;
	Cvar_SetValue(&chase_active, 0);
	Cvar_SetValue(&cl_surf_camera, 0);
#ifdef CSQC_DAT
	// Leave the current crash without saving a veto on the next one.
	CSQC_ConsoleCommand(-1, "firstperson");
#endif
}

qboolean V_SurfCameraAllowed(playerview_t *pv)
{
	return cl_surf_camera.ival != 2 && cls.state == ca_active && !cls.demoplayback &&
		cl.intermissionmode == IM_NONE && pv && !pv->spectator && pv->viewentity > 0 &&
		pv->viewentity == pv->playernum + 1 && !r_refdef.fixedview && !r_refdef.recurse;
}
cvar_t	chase_back				= CVAR("chase_back", "48");
cvar_t	chase_up				= CVAR("chase_up", "24");
cvar_t	chase_right				= CVAR("chase_right", "0");


extern cvar_t cl_chasecam;

static player_state_t		*view_message;

/*
===============
V_CalcRoll

===============
*/
float V_CalcRoll (vec3_t angles, vec3_t velocity)
{
	vec3_t	forward, right, up;
	float	sign;
	float	side;
	float	value;

	AngleVectors (angles, forward, right, up);
	side = DotProduct (velocity, right);
	sign = side < 0 ? -1 : 1;
	side = fabs(side);

	value = cl_rollangle.value;

	if (side < cl_rollspeed.value)
		side = side * value / cl_rollspeed.value;
	else
		side = value;

	return side*sign;

}


/*
===============
V_CalcBob

===============
*/
float V_CalcBob (playerview_t *pv, qboolean queryold)
{
	float	cycle;
	float	hspeed, bob;
	vec3_t	hvel;

	if (pv->spectator)
		return 0;

	if (cl_bobcycle.value <= 0 || cl.intermissionmode != IM_NONE)
		return 0;

	if (!pv->onground || cl.paused)
	{
		pv->bobcltime = cl.time;
		return pv->bob;		// just use old value. FIXME: diminish over time.
	}

	pv->bobtime += cl.time - pv->bobcltime;
	pv->bobcltime = cl.time;
	cycle = pv->bobtime - (int)(pv->bobtime/cl_bobcycle.value)*cl_bobcycle.value;
	cycle /= cl_bobcycle.value;
	if (cycle < cl_bobup.value)
		cycle = M_PI * cycle / cl_bobup.value;
	else
		cycle = M_PI + M_PI*(cycle-cl_bobup.value)/(1.0 - cl_bobup.value);

// bob is proportional to simulated velocity in the xy plane
// (don't count Z, or jumping messes it up)
	hspeed = DotProduct(pv->simvel, pv->gravitydir);
	VectorMA(pv->simvel, hspeed, pv->gravitydir, hvel);
	hspeed = VectorLength(hvel);
	hspeed = bound(0, hspeed, 400);
	bob = hspeed * bound(0, cl_bob.value, 0.05);
	pv->bob = bob*0.3 + bob*0.7*sin(cycle);
	return pv->bob;

}


//=============================================================================


static cvar_t	v_centermove = CVAR("v_centermove", "0.15");
static cvar_t	v_centerspeed = CVAR("v_centerspeed","500");


void V_StartPitchDrift (playerview_t *pv)
{
#if 1
	if (pv->laststop == cl.time)
	{
		return;		// something else is keeping it from drifting
	}
#endif
	if (pv->nodrift || !pv->pitchvel)
	{
		pv->pitchvel = v_centerspeed.value;
		pv->nodrift = false;
		pv->driftmove = 0;
	}
}

void V_StopPitchDrift (playerview_t *pv)
{
	pv->laststop = cl.time;
	pv->nodrift = true;
	pv->pitchvel = 0;
}

void V_CenterView_f(void)
{
	int pnum = CL_TargettedSplit(false);
	V_StartPitchDrift(&cl.playerview[pnum]);
}

/*
===============
V_DriftPitch

Moves the client pitch angle towards cl.idealpitch sent by the server.

If the user is adjusting pitch manually, either with lookup/lookdown,
mlook and mouse, or klook and keyboard, pitch drifting is constantly stopped.

Drifting is enabled when the center view key is hit, mlook is released and
lookspring is non 0, or when
===============
*/
void V_DriftPitch (playerview_t *pv)
{
	float		delta, move;

	if (!pv->onground || cls.demoplayback )
	{
		pv->driftmove = 0;
		pv->pitchvel = 0;
		return;
	}

// don't count small mouse motion
	if (pv->nodrift)
	{
		if (Length(pv->simvel) < 200)
			pv->driftmove = 0;
		else
			pv->driftmove += host_frametime;

		if ( pv->driftmove > v_centermove.value)
		{
			V_StartPitchDrift (pv);
		}
		return;
	}

#ifdef QUAKESTATS
	delta = pv->statsf[STAT_IDEALPITCH] - pv->viewangles[PITCH];
#else
	delta = 0 - pv->viewangles[PITCH];
#endif

	if (!delta)
	{
		pv->pitchvel = 0;
		return;
	}

	move = host_frametime * pv->pitchvel;
	pv->pitchvel += host_frametime * v_centerspeed.value;

//Con_Printf ("move: %f (%f)\n", move, host_frametime);

	if (delta > 0)
	{
		if (move > delta)
		{
			pv->pitchvel = 0;
			move = delta;
		}
		pv->viewangles[PITCH] += move;
	}
	else if (delta < 0)
	{
		if (move > -delta)
		{
			pv->pitchvel = 0;
			move = -delta;
		}
		pv->viewangles[PITCH] -= move;
	}
}





/*
==============================================================================

						PALETTE FLASHES

==============================================================================
*/

static void QDECL V_Gamma_Callback(struct cvar_s *var, char *oldvalue);

static cvar_t		v_cshift_empty = CVARFD("v_cshift_empty", "130 80 50 0",	CVAR_ARCHIVE, "The colour tint to use when in the open air (additionally scaled by v_contentblend.");
static cvar_t		v_cshift_water = CVARFD("v_cshift_water", "130 80 50 128",	CVAR_ARCHIVE, "The colour tint to use when underwater (additionally scaled by v_contentblend.");
static cvar_t		v_cshift_slime = CVARFD("v_cshift_slime",   "0 25 5 150",	CVAR_ARCHIVE, "The colour tint to use when submerged in slime (additionally scaled by v_contentblend.");
static cvar_t		v_cshift_lava  = CVARFD("v_cshift_lava",  "255 80 0 150",	CVAR_ARCHIVE, "The colour tint to use when burried in lava (ouchie!) (additionally scaled by v_contentblend.");

cvar_t		v_gamma = CVARAFCD("gamma", "1.0", "v_gamma", CVAR_ARCHIVE|CVAR_RENDERERCALLBACK, V_Gamma_Callback, "Controls how bright the screen is. Setting this to anything but 1 without hardware gamma requires glsl support and can noticably harm your framerate.");
cvar_t		v_gammainverted = CVARFCD("v_gammainverted", "0", CVAR_ARCHIVE, V_Gamma_Callback, "Boolean that controls whether the gamma should be inverted (like quake) or not.");
cvar_t		v_contrast = CVARAFCD("contrast", "1.0", "v_contrast", CVAR_ARCHIVE, V_Gamma_Callback, "Scales colour values linearly to make your screen easier to see. Setting this to anything but 1 without hardware gamma will reduce your framerates a little.");
cvar_t		v_contrastboost = CVARFCD("v_contrastboost", "1.0", CVAR_ARCHIVE, V_Gamma_Callback, "Amplifies contrast in dark areas");
cvar_t		v_brightness = CVARAFCD("brightness", "0.0", "v_brightness", CVAR_ARCHIVE, V_Gamma_Callback, "Brightness is how much 'white' to add to each and every pixel on the screen.");
cvar_t		v_shadows = CVARAFCD("shadows", "0", "v_shadows", CVAR_ARCHIVE, V_Gamma_Callback, "Lift OpenGL scene shadows, 0..1. Preserves the deepest blacks and highlights; 0 disables. Uses spatial dither, not a raised black floor.");

//FTESurf Patch 883: R_ShutdownRenderer's Mod_Shutdown frees mod_known and cl.worldmodel points into it until
//R_ApplyRenderer_Load reloads; VID_DeInit, window messages and the new renderer's loads ask in between, so
//they get the answers taken before the free.
static qboolean v_worldfreed, v_world_source, v_world_deluxe;
void V_WorldFreed(qboolean freed)
{
	if (freed && !v_worldfreed)	//a second shutdown before the reload must not read the freed model
	{
		v_world_source = cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP);
		v_world_deluxe = cl.worldmodel && cl.worldmodel->lightmaps.deluxemapping;
	}
	v_worldfreed = freed;
}
qboolean V_WorldIsSource(void)
{
	return v_worldfreed ? v_world_source : (cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP));
}
qboolean V_WorldHasDeluxe(void)
{
	return v_worldfreed ? v_world_deluxe : (cl.worldmodel && cl.worldmodel->lightmaps.deluxemapping);
}

qboolean V_UseSceneGamma(void)
{
	// Source scenes must not depend on OS gamma ramps (or brighten the HUD).
	return vid_hardwaregamma.ival == 4 ||
		((qrenderer == QR_OPENGL || qrenderer == QR_VULKAN) && (v_shadows.value > 0 || V_WorldIsSource()));
}

qbyte		gammatable[256];	// palette is sent through this


qboolean		gammaworks;
float		hw_blend[4];		// rgba 0.0 - 1.0
/*
void BuildGammaTable (float g)
{
	int		i, inf;

	if (g == 1.0)
	{
		for (i=0 ; i<256 ; i++)
			gammatable[i] = i;
		return;
	}

	for (i=0 ; i<256 ; i++)
	{
		inf = 255 * pow ( (i+0.5)/255.5 , g ) + 0.5;
		if (inf < 0)
			inf = 0;
		if (inf > 255)
			inf = 255;
		gammatable[i] = inf;
	}
}*/
void BuildGammaTable (float gamma, float cscale, float cboost, float brightness)
{
	int i, inf;
	float t;

//	gamma = bound (0.1, gamma, 3);
//	cscale = bound (1, cscale, 3);

	if (gamma == 1 && cscale == 1 && cboost == 1 && brightness == 0)
	{
		for (i = 0; i < 256; i++)
			gammatable[i] = i;
		return;
	}

	for (i = 0; i < 256; i++)
	{
		//the 0.5s are for rounding.
		t = (i + 0.5) / 255.5; //scale the lighting
		t = cboost * t/((cboost-1)*t + 1);
		inf = 255 * (pow (t, gamma)*cscale + brightness) + 0.5;
		gammatable[i] = bound(0, inf, 255);
	}	
}

/*
=================
V_CheckGamma
=================
*/
static void QDECL V_Gamma_Callback(struct cvar_s *var, char *oldvalue)
{
	BuildGammaTable (v_gammainverted.ival?v_gamma.value:(1/v_gamma.value), v_contrast.value, v_contrastboost.value, v_brightness.value);
	V_UpdatePalette (true);
}

#if defined(_WIN32) && !defined(_XBOX)
void W32_BlowChunk(vec3_t pos, float radius)
{
	vec3_t center;
	if (Matrix4x4_CM_Project(pos, center, r_refdef.viewangles, r_refdef.vieworg, r_refdef.fov_x, r_refdef.fov_y))
	{
		int mid_x = center[0]*r_refdef.vrect.width+r_refdef.vrect.x;
		int mid_y = (1-center[1])*r_refdef.vrect.height+r_refdef.vrect.y;

		HRGN tmp = CreateRectRgn(0,0,0,0);
		HRGN newrgn = CreateRectRgn(0,0,0,0);
		HRGN oldrgn = CreateRectRgn(0,0,0,0);
		HRGN hole = CreateEllipticRgn(mid_x-radius, mid_y-radius, mid_x+radius, mid_y+radius);
		if (GetWindowRgn(mainwindow, oldrgn) <= NULLREGION)
		{
			RECT rect;
			DeleteObject(oldrgn);
			GetWindowRect(mainwindow, &rect);
			oldrgn = CreateRectRgn(0,0,rect.right-rect.left,rect.bottom-rect.top);
		}
		CombineRgn(tmp, oldrgn, hole, RGN_XOR);
		CombineRgn(newrgn, oldrgn, tmp, RGN_AND);
		DeleteObject(oldrgn);
		DeleteObject(hole);
		DeleteObject(tmp);
		SetWindowRgn(mainwindow, newrgn, TRUE);
	}
}
#endif


/*
===============
V_ParseDamage
===============
*/
void V_ParseDamage (playerview_t *pv)
{
	int		armor, blood;
	vec3_t	from;
	int		i;
	vec3_t	forward, right, up;
	float	side;
	float	count;

	armor = MSG_ReadByte ();
	blood = MSG_ReadByte ();
	for (i=0 ; i<3 ; i++)
		from[i] = MSG_ReadCoord ();

	pv->faceanimtime = cl.time + 0.2;		// but sbar face into pain frame

#if defined(_WIN32) && !defined(MINIMAL) && !defined(_XBOX)
	if (itburnsitburnsmakeitstop.value > 0)
		W32_BlowChunk(from, (armor+blood) * itburnsitburnsmakeitstop.value);
#endif

#ifdef CSQC_DAT
	if (CSQC_Parse_Damage(pv-cl.playerview, armor, blood, from))
		return;
#endif

	count = blood*0.5 + armor*0.5;
	if (count < 10)
		count = 10;

#if defined(ANDROID) && !defined(FTE_SDL)
	//later versions of android might support strength values, but the simple standard interface is duration only.
	Sys_Vibrate(count);
#endif

	if (v_damagecshift.value >= 0)
		pv->cshifts[CSHIFT_DAMAGE].percent += 3*count*v_damagecshift.value;
	else
		pv->cshifts[CSHIFT_DAMAGE].percent += 3*count;
	if (pv->cshifts[CSHIFT_DAMAGE].percent < 0)
		pv->cshifts[CSHIFT_DAMAGE].percent = 0;
	if (pv->cshifts[CSHIFT_DAMAGE].percent > 150)
		pv->cshifts[CSHIFT_DAMAGE].percent = 150;

	if (armor > blood)
	{
		pv->cshifts[CSHIFT_DAMAGE].destcolor[0] = 200;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[1] = 100;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[2] = 100;
	}
	else if (armor)
	{
		pv->cshifts[CSHIFT_DAMAGE].destcolor[0] = 220;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[1] = 50;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[2] = 50;
	}
	else
	{
		pv->cshifts[CSHIFT_DAMAGE].destcolor[0] = 255;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[1] = 0;
		pv->cshifts[CSHIFT_DAMAGE].destcolor[2] = 0;
	}

//
// calculate view angle kicks
//
	VectorSubtract (from, pv->simorg, from);
	VectorNormalize (from);

	AngleVectors (pv->simangles, forward, right, up);

	side = DotProduct (from, right);
	pv->v_dmg_roll = count*side*v_kickroll.value;

	side = DotProduct (from, forward);
	pv->v_dmg_pitch = count*side*v_kickpitch.value;

	pv->v_dmg_time = v_kicktime.value;
}


/*
==================
V_cshift_f
==================
*/
void V_cshift_f (void)
{
	int r, g, b, p;
	playerview_t *pv = &cl.playerview[CL_TargettedSplit(true)];

	r = g = b = p = 0;

	if (Cmd_Argc() >= 5)
	{
		r = atoi(Cmd_Argv(1));
		g = atoi(Cmd_Argv(2));
		b = atoi(Cmd_Argv(3));
		p = atoi(Cmd_Argv(4));
	}

	if (Cmd_FromGamecode())
	{
		if (Cmd_Argc() >= 5)
		{
			qboolean term = false;
			int i;
			char *c = Cmd_Argv(4);

			// malice jumbles commands into a v_cshift so this attempts to fix
			while (isdigit(*c) || *c == '.')
				c++;

			if (*c)
			{
				Cbuf_AddText(c, RESTRICT_SERVER);
				term = true;
			}
			for (i = 5; i < Cmd_Argc(); i++)
			{
				Cbuf_AddText(" ", RESTRICT_SERVER);
				Cbuf_AddText(Cmd_Argv(i), RESTRICT_SERVER);
				term = true;
			}
			if (term)
				Cbuf_AddText("\n", RESTRICT_SERVER);
		}
		else if (Cmd_Argc() > 1)
			Con_DPrintf("broken v_cshift from gamecode\n");

		// ensure we always clear out or set for nehahra
		pv->cshifts[CSHIFT_SERVER].destcolor[0] = r;
		pv->cshifts[CSHIFT_SERVER].destcolor[1] = g;
		pv->cshifts[CSHIFT_SERVER].destcolor[2] = b;
		pv->cshifts[CSHIFT_SERVER].percent = p;
		return;
	}

	if (Cmd_Argc() != 5 && Cmd_Argc() != 1)
	{
		Con_Printf("v_cshift: v_cshift <r> <g> <b> <alpha>\n");
		return;
	}

	//always empty, to match vanilla.
	Cvar_Set(&v_cshift_empty, va("%d %d %d %d", r, g, b, p));
}


/*
==================
V_BonusFlash_f

When you run over an item, the server sends this command
==================
*/
void V_BonusFlash_f (void)
{
	playerview_t *pv = &cl.playerview[CL_TargettedSplit(true)];
	float frac;
	if (!gl_cshiftenabled.ival)
		frac = 0;
	else if (Cmd_FromGamecode())
		frac = v_bonusflash.value;
	else
		frac = 1;

	{
		//still adheres to gl_cshiftpercent even when forced.
		float minfrac = atof(Cmd_Argv(5));
		if (frac < minfrac)
			frac = minfrac;
	}

	frac *= gl_cshiftpercent.value / 100.0;

	if (frac)
	{
		if (Cmd_Argc() > 1)
		{	//this is how I understand DP expects them.
			pv->cshifts[CSHIFT_BONUS].destcolor[0] = atof(Cmd_Argv(1))*255;
			pv->cshifts[CSHIFT_BONUS].destcolor[1] = atof(Cmd_Argv(2))*255;
			pv->cshifts[CSHIFT_BONUS].destcolor[2] = atof(Cmd_Argv(3))*255;
			pv->cshifts[CSHIFT_BONUS].percent = atof(Cmd_Argv(4))*255*frac;
		}
		else
		{
			pv->cshifts[CSHIFT_BONUS].destcolor[0] = 215;
			pv->cshifts[CSHIFT_BONUS].destcolor[1] = 186;
			pv->cshifts[CSHIFT_BONUS].destcolor[2] = 69;
			pv->cshifts[CSHIFT_BONUS].percent = 50*frac;
		}
	}
}
void V_DarkFlash_f (void)
{
	playerview_t *pv = &cl.playerview[CL_TargettedSplit(true)];
	float frac;
	if (!gl_cshiftenabled.ival)
		frac = 0;
	else
		frac = 1;
	frac *= gl_cshiftpercent.value / 100.0;

	pv->cshifts[CSHIFT_BONUS].destcolor[0] = 0;
	pv->cshifts[CSHIFT_BONUS].destcolor[1] = 0;
	pv->cshifts[CSHIFT_BONUS].destcolor[2] = 0;
	pv->cshifts[CSHIFT_BONUS].percent = 255*frac;
}
void V_WhiteFlash_f (void)
{
	playerview_t *pv = &cl.playerview[CL_TargettedSplit(true)];
	float frac;
	if (!gl_cshiftenabled.ival)
		frac = 0;
	else
		frac = 1;
	frac *= gl_cshiftpercent.value / 100.0;

	pv->cshifts[CSHIFT_BONUS].destcolor[0] = 255;
	pv->cshifts[CSHIFT_BONUS].destcolor[1] = 255;
	pv->cshifts[CSHIFT_BONUS].destcolor[2] = 255;
	pv->cshifts[CSHIFT_BONUS].percent = 255*frac;
}

/*
=============
V_SetContentsColor

Underwater, lava, etc each has a color shift

FIXME: Uses Q1 contents
=============
*/
void V_SetContentsColor (int contents)
{
	int i;
	playerview_t *pv = r_refdef.playerview;
	cvar_t *v;
	extern cvar_t r_sourcewater;

	//Patch 538: Source supplies distance fog, not Quake's orange water tint.
	//Only plain water: damage/powerups and lava/slime retain their own blends.
	if (r_sourcewater.ival && cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) &&
		(contents & FTECONTENTS_WATER) && !(contents & (FTECONTENTS_LAVA|FTECONTENTS_SLIME)))
	{
		pv->cshifts[CSHIFT_CONTENTS].percent = 0;
		return;
	}

	if (contents & FTECONTENTS_LAVA)
		v = &v_cshift_lava;
	else if (contents & FTECONTENTS_SLIME)
		v = &v_cshift_slime;
	else if (contents & FTECONTENTS_WATER)
		v = &v_cshift_water;
	else	//note: pure FTECONTENTS_SOLID (eg the eye is in the void/outside the bsp while noclipping) falls through to empty rather than being tinted green like slime.
		v = &v_cshift_empty;

	pv->cshifts[CSHIFT_CONTENTS].destcolor[0]	= v->vec4[0];
	pv->cshifts[CSHIFT_CONTENTS].destcolor[1]	= v->vec4[1];
	pv->cshifts[CSHIFT_CONTENTS].destcolor[2]	= v->vec4[2];
	pv->cshifts[CSHIFT_CONTENTS].percent		= v->vec4[3] * v_contentblend.value;

	if (pv->cshifts[CSHIFT_CONTENTS].percent)
	{	//bound contents so it can't go negative
		if (pv->cshifts[CSHIFT_CONTENTS].percent < 0)
			pv->cshifts[CSHIFT_CONTENTS].percent = 0;

		for (i = 0; i < 3; i++)
			if (pv->cshifts[CSHIFT_CONTENTS].destcolor[0] < 0)
				pv->cshifts[CSHIFT_CONTENTS].destcolor[0] = 0;
	}
}

/*
=============
V_CalcPowerupCshift
=============
*/
void V_CalcPowerupCshift (playerview_t *pv)
{
#ifdef QUAKESTATS
	int im = pv->stats[STAT_ITEMS];

	if (im & IT_QUAD)
	{
		pv->cshifts[CSHIFT_POWERUP].destcolor[0] = 0;
		pv->cshifts[CSHIFT_POWERUP].destcolor[1] = 0;
		pv->cshifts[CSHIFT_POWERUP].destcolor[2] = 255;
		pv->cshifts[CSHIFT_POWERUP].percent = 30*v_quadcshift.value;
	}
	else if (im & IT_SUIT)
	{
		pv->cshifts[CSHIFT_POWERUP].destcolor[0] = 0;
		pv->cshifts[CSHIFT_POWERUP].destcolor[1] = 255;
		pv->cshifts[CSHIFT_POWERUP].destcolor[2] = 0;
		pv->cshifts[CSHIFT_POWERUP].percent = 20*v_suitcshift.value;
	}
	else if (im & IT_INVISIBILITY)
	{
		pv->cshifts[CSHIFT_POWERUP].destcolor[0] = 100;
		pv->cshifts[CSHIFT_POWERUP].destcolor[1] = 100;
		pv->cshifts[CSHIFT_POWERUP].destcolor[2] = 100;
		pv->cshifts[CSHIFT_POWERUP].percent = 100*v_ringcshift.value;
	}
	else if (im & IT_INVULNERABILITY)
	{
		pv->cshifts[CSHIFT_POWERUP].destcolor[0] = 255;
		pv->cshifts[CSHIFT_POWERUP].destcolor[1] = 255;
		pv->cshifts[CSHIFT_POWERUP].destcolor[2] = 0;
		pv->cshifts[CSHIFT_POWERUP].percent = 30*v_pentcshift.value;
	}
	else
		pv->cshifts[CSHIFT_POWERUP].percent = 0;

	if (pv->cshifts[CSHIFT_POWERUP].percent<0)
		pv->cshifts[CSHIFT_POWERUP].percent=0;
#endif
}


/*
=============
V_CalcBlend
=============
*/
void V_CalcBlend (float *hw_blend)
{
	extern qboolean r2d_canhwgamma;
	float	a2;
	int		j, seat;
	float *blend;
	playerview_t *pv;

	memset(hw_blend, 0, sizeof(float)*4);
	for (seat = 0; seat < cl.splitclients; seat++)
	{
		pv = &cl.playerview[seat];
		memset(pv->screentint, 0, sizeof(pv->screentint));
		memset(pv->bordertint, 0, sizeof(pv->bordertint));

		//don't apply it to the server, we'll blend the two later if the user has no hardware gamma (if they do have it, we use just the server specified value) This way we avoid winnt users having a cheat with flashbangs and stuff.
		for (j=0 ; j<NUM_CSHIFTS ; j++)
		{
			if ((j == CSHIFT_SERVER&&!cls.demoplayback&&!pv->spectator) || j == CSHIFT_BONUS)
			{
				a2 = pv->cshifts[j].percent / 255.0;	//don't allow modification of this one.
			}
			else
			{
				if (!gl_cshiftpercent.value || !gl_cshiftenabled.ival)
					continue;

				a2 = ((pv->cshifts[j].percent * gl_cshiftpercent.value) / 100.0) / 255.0;
			}

			if (a2 <= 0)
				continue;

			if (j == CSHIFT_SERVER)
			{
				/*server blend always goes into sw, ALWAYS. hardware is too unreliable.*/
				blend = pv->screentint;
			}
			else
			{
				/*flashing things should not change hardware gamma ramps - windows is too slow*/
				/*splitscreen should only use hw gamma ramps if they're all equal, and they're probably not*/
				/*hw blends may also not be supported or may be disabled*/
				if (gl_cshiftenabled.ival == 2)
					blend = pv->bordertint;	//show the colours only on the borders so we don't blind ourselves
				else if (j == CSHIFT_BONUS || j == CSHIFT_DAMAGE || gl_nohwblend.ival || !r2d_canhwgamma || cl.splitclients > 1)
					blend = pv->screentint;
				else	//powerup or contents?
					blend = hw_blend;
			}

			blend[3] = blend[3] + a2*(1-blend[3]);
			a2 = a2/blend[3];
			blend[0] = blend[0]*(1-a2) + pv->cshifts[j].destcolor[0]*a2/255.0;
			blend[1] = blend[1]*(1-a2) + pv->cshifts[j].destcolor[1]*a2/255.0;
			blend[2] = blend[2]*(1-a2) + pv->cshifts[j].destcolor[2]*a2/255.0;
		}

		if (pv->screentint[3] > 1)
			pv->screentint[3] = 1;
		if (pv->screentint[3] < 0)
			pv->screentint[3] = 0;
	}
	for (; seat < MAX_SPLITS; seat++)
	{
		pv = &cl.playerview[seat];
		memset(pv->screentint, 0, sizeof(pv->screentint));
		memset(pv->bordertint, 0, sizeof(pv->bordertint));
	}
	if (hw_blend[3] > 1)
		hw_blend[3] = 1;
	if (hw_blend[3] < 0)
		hw_blend[3] = 0;
}

/*
=============
V_UpdatePalette
=============
*/
void V_UpdatePalette (qboolean force)
{
	extern	qboolean r2d_canhwgamma;
	int		i;
	float	newhw_blend[4];
	int		ir, ig, ib;
	float	ftime;
	qboolean applied;
	static double oldtime;
	static qboolean oldscenegamma;
	qboolean scenegamma = V_UseSceneGamma();
	if (scenegamma != oldscenegamma)
	{
		force = true;
		oldscenegamma = scenegamma;
	}
	RSpeedMark();

	ftime = cl.time - oldtime;
	oldtime = cl.time;
	if (ftime < 0)
		ftime = 0;

	for (i = 0; i < MAX_SPLITS; i++)
	{
		playerview_t *pv = &cl.playerview[i];
		V_CalcPowerupCshift(pv);
	// drop the damage value
		pv->cshifts[CSHIFT_DAMAGE].percent -= ftime*150;
		if (pv->cshifts[CSHIFT_DAMAGE].percent <= 0)
			pv->cshifts[CSHIFT_DAMAGE].percent = 0;

	// drop the bonus value
		pv->cshifts[CSHIFT_BONUS].percent -= ftime*100;
		if (pv->cshifts[CSHIFT_BONUS].percent <= 0)
			pv->cshifts[CSHIFT_BONUS].percent = 0;
	}

	V_CalcBlend(newhw_blend);

	if (hw_blend[0] != newhw_blend[0] || hw_blend[1] != newhw_blend[1] || hw_blend[2] != newhw_blend[2] || hw_blend[3] != newhw_blend[3] || force)
	{
		float r,g,b,a;
		static unsigned short		allramps[3*2048];
		unsigned int rampsize = min(vid.gammarampsize, countof(allramps)/3);
		unsigned short *ramps[3] = {&allramps[0],&allramps[rampsize],&allramps[rampsize*2]};
		Vector4Copy(newhw_blend, hw_blend);

		a = hw_blend[3];
		r = 255*hw_blend[0]*a;
		g = 255*hw_blend[1]*a;
		b = 255*hw_blend[2]*a;

		a = 1-a;
		a *= 256.0/rampsize;
		for (i=0 ; i < rampsize; i++)
		{
			ir = i*a + r;
			ig = i*a + g;
			ib = i*a + b;
			if (ir > 255)
				ir = 255;
			if (ig > 255)
				ig = 255;
			if (ib > 255)
				ib = 255;

			//FIXME: shit precision
			ramps[0][i] = gammatable[ir]<<8;
			ramps[1][i] = gammatable[ig]<<8;
			ramps[2][i] = gammatable[ib]<<8;

#ifdef _WIN32
			//'In fact, any entry in the ramp must be within 32768 of the identity value'
			//so lets try to bound it so that it doesn't randomly fail.
			ir = (i<<8)|i;
			ramps[0][i] = bound(ir-32767, ramps[0][i], ir+32767);
			ramps[1][i] = bound(ir-32767, ramps[1][i], ir+32767);
			ramps[2][i] = bound(ir-32767, ramps[2][i], ir+32767);
#endif
		}

		if (qrenderer)
		{
			applied = V_UseSceneGamma() ? false : rf->VID_ApplyGammaRamps (rampsize, allramps);
			if (!applied && r2d_canhwgamma)
				rf->VID_ApplyGammaRamps (0, NULL);
			r2d_canhwgamma = applied;
		}
	}

	RSpeedEnd(RSPEED_PALETTEFLASHES);
}

/*
=============
V_UpdatePalette
=============
*/

void V_ClearCShifts (void)
{
	int i, seat;

	for (seat = 0; seat < MAX_SPLITS; seat++)
		for (i = 0; i < NUM_CSHIFTS; i++)
			cl.playerview[seat].cshifts[i].percent = 0;
}

/*
==============================================================================

						VIEW RENDERING

==============================================================================
*/

float angledelta (float a)
{
	a = anglemod(a);
	if (a > 180)
		a -= 360;
	return a;
}

/*
==================
CalcGunAngle
==================
*/
void V_CalcGunPositionAngle (playerview_t *pv, float bob)
{
	float	yaw, pitch, move;
	static float oldyaw = 0;
	static float oldpitch = 0;
	vec3_t vw_angles;
	int i;
	float xyspeed;
	vec3_t xyvel;

	yaw = r_refdef.viewangles[YAW];
	pitch = -r_refdef.viewangles[PITCH];

	yaw = angledelta(yaw - r_refdef.viewangles[YAW]) * 0.4;
	if (yaw > 10)
		yaw = 10;
	if (yaw < -10)
		yaw = -10;
	pitch = angledelta(-pitch - r_refdef.viewangles[PITCH]) * 0.4;
	if (pitch > 10)
		pitch = 10;
	if (pitch < -10)
		pitch = -10;
	move = host_frametime*20;
	if (yaw > oldyaw)
	{
		if (oldyaw + move < yaw)
			yaw = oldyaw + move;
	}
	else
	{
		if (oldyaw - move > yaw)
			yaw = oldyaw - move;
	}

	if (pitch > oldpitch)
	{
		if (oldpitch + move < pitch)
			pitch = oldpitch + move;
	}
	else
	{
		if (oldpitch - move > pitch)
			pitch = oldpitch - move;
	}

	oldyaw = yaw;
	oldpitch = pitch;

	vw_angles[YAW] = r_refdef.viewangles[YAW] + yaw;
	vw_angles[PITCH] = r_refdef.viewangles[PITCH] + pitch;

	vw_angles[YAW] = r_refdef.viewangles[YAW];
	vw_angles[PITCH] = r_refdef.viewangles[PITCH];
	vw_angles[ROLL] = r_refdef.viewangles[ROLL];


	AngleVectors(vw_angles, r_refdef.weaponmatrix[0], r_refdef.weaponmatrix[1], r_refdef.weaponmatrix[2]);
	VectorInverse(r_refdef.weaponmatrix[1]);


	VectorCopy (r_refdef.vieworg, r_refdef.weaponmatrix[3]);
	for (i=0 ; i<3 ; i++)
	{
		r_refdef.weaponmatrix[3][i] += r_refdef.weaponmatrix[0][i]*bob*0.4;
//		r_refdef.weaponmatrix[3][i] += r_refdef.weaponmatrix[1][i]*sin(cl.time*5.5342452354235)*0.1;
//		r_refdef.weaponmatrix[3][i] += r_refdef.weaponmatrix[2][i]*bob*0.8;
	}

	VectorMA(pv->simvel, -DotProduct(pv->simvel, pv->gravitydir), pv->gravitydir, xyvel);
	xyspeed = VectorLength(xyvel);
	//FIXME: clamp

	//FIXME: cl_followmodel should lag the viewmodel's position relative to the view
	//FIXME: cl_leanmodel should lag the viewmodel's angles relative to the view

// fudge position around to keep amount of weapon visible
// roughly equal with different FOV
//FIXME: should use y fov, not viewsize.
	if (r_refdef.drawsbar && v_viewmodel_quake.ival)	//no sbar = no viewsize cvar.
	{
		if (scr_viewsize.value == 110)
			r_refdef.weaponmatrix[3][2] += 1;
		else if (scr_viewsize.value == 100)
			r_refdef.weaponmatrix[3][2] += 2;
		else if (scr_viewsize.value == 90)
			r_refdef.weaponmatrix[3][2] += 1;
		else if (scr_viewsize.value == 80)
			r_refdef.weaponmatrix[3][2] += 0.5;
	}



	memcpy(r_refdef.weaponmatrix_bob, r_refdef.weaponmatrix, sizeof(r_refdef.weaponmatrix_bob));
	if (cl_bobmodel.value)
	{	//bobmodel causes the viewmodel to bob relative to the view.
		float s = pv->bobtime * cl_bobmodel_speed.value, v;
		v = xyspeed * 0.01 * cl_bobmodel_side.value * /*cl_viewmodel_scale.value * */sin(s);
		VectorMA(r_refdef.weaponmatrix_bob[3], v, r_refdef.weaponmatrix[1], r_refdef.weaponmatrix_bob[3]);
		v = xyspeed * 0.01 * cl_bobmodel_up.value * /*cl_viewmodel_scale.value * */cos(2*s);
		VectorMA(r_refdef.weaponmatrix_bob[3], v, r_refdef.weaponmatrix[2], r_refdef.weaponmatrix_bob[3]);
	}
}

/*
==============
V_BoundOffsets
==============
*/
void V_BoundOffsets (int pnum)
{
// absolutely bound refresh reletive to entity clipping hull
// so the view can never be inside a solid wall

	if (r_refdef.vieworg[0] < cl.playerview[pnum].simorg[0] - 14)
		r_refdef.vieworg[0] = cl.playerview[pnum].simorg[0] - 14;
	else if (r_refdef.vieworg[0] > cl.playerview[pnum].simorg[0] + 14)
		r_refdef.vieworg[0] = cl.playerview[pnum].simorg[0] + 14;
	if (r_refdef.vieworg[1] < cl.playerview[pnum].simorg[1] - 14)
		r_refdef.vieworg[1] = cl.playerview[pnum].simorg[1] - 14;
	else if (r_refdef.vieworg[1] > cl.playerview[pnum].simorg[1] + 14)
		r_refdef.vieworg[1] = cl.playerview[pnum].simorg[1] + 14;
	if (r_refdef.vieworg[2] < cl.playerview[pnum].simorg[2] - 22)
		r_refdef.vieworg[2] = cl.playerview[pnum].simorg[2] - 22;
	else if (r_refdef.vieworg[2] > cl.playerview[pnum].simorg[2] + 30)
		r_refdef.vieworg[2] = cl.playerview[pnum].simorg[2] + 30;
}

/*
==============
V_AddIdle

Idle swaying
==============
*/
void V_AddIdle (playerview_t *pv)
{
	//defaults: for use if idlescale is locked and the var isn't.
	float yaw_cycle		= 2;
	float roll_cycle	= 0.5;
	float pitch_cycle	= 1;
	float yaw_level		= 0.3;
	float roll_level	= 0.1;
	float pitch_level	= 0.3;

	if (v_iyaw_cycle.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		yaw_cycle = v_iyaw_cycle.value;
	if (v_iroll_cycle.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		roll_cycle = v_iroll_cycle.value;
	if (v_ipitch_cycle.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		pitch_cycle = v_ipitch_cycle.value;

	if (v_iyaw_level.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		yaw_level = v_iyaw_level.value;
	if (v_iroll_level.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		roll_level = v_iroll_level.value;
	if (v_ipitch_level.flags & CVAR_SERVEROVERRIDE || !(v_idlescale.flags & CVAR_SERVEROVERRIDE))
		pitch_level = v_ipitch_level.value;

	r_refdef.viewangles[ROLL] += v_idlescale.value * sin(cl.time*roll_cycle) * roll_level;
	r_refdef.viewangles[PITCH] += v_idlescale.value * sin(cl.time*pitch_cycle) * pitch_level;
	r_refdef.viewangles[YAW] += v_idlescale.value * sin(cl.time*yaw_cycle) * yaw_level;

//	pv->viewent.angles[ROLL] -= v_idlescale.value * sin(cl.time*roll_cycle) * roll_level;
//	pv->viewent.angles[PITCH] -= v_idlescale.value * sin(cl.time*pitch_cycle) * pitch_level;
//	pv->viewent.angles[YAW] -= v_idlescale.value * sin(cl.time*yaw_cycle) * yaw_level;
}


/*
==============
V_CalcViewRoll

Roll is induced by movement and damage
==============
*/
void V_CalcViewRoll (playerview_t *pv)
{
	float		side;
	float	adjspeed;

	side = V_CalcRoll (pv->simangles, pv->simvel);

	adjspeed = cl_rollalpha.value * bound(1, fabs(cl_rollangle.value), 45);
	if (side > pv->rollangle)
	{
		pv->rollangle += host_frametime * adjspeed;
		if (pv->rollangle > side)
			pv->rollangle = side;
	}
	else if (side < pv->rollangle)
	{
		pv->rollangle -= host_frametime * adjspeed;
		if (pv->rollangle < side)
			pv->rollangle = side;
	}
	r_refdef.viewangles[ROLL] += pv->rollangle;

	if (pv->v_dmg_time > 0)
	{
		r_refdef.viewangles[ROLL] += pv->v_dmg_time/v_kicktime.value*pv->v_dmg_roll;
		r_refdef.viewangles[PITCH] += pv->v_dmg_time/v_kicktime.value*pv->v_dmg_pitch;
		pv->v_dmg_time -= host_frametime;
	}

}


/*
==================
V_CalcIntermissionRefdef

==================
*/
void V_CalcIntermissionRefdef (playerview_t *pv)
{
	float		old;

	VectorCopy (pv->simorg, r_refdef.vieworg);
	VectorCopy (pv->simangles, r_refdef.viewangles);

	if (cl.intermissionmode == IM_H2FINALE)
		VectorMA(r_refdef.vieworg, -pv->viewheight, pv->gravitydir, r_refdef.vieworg);

// always idle in intermission
	old = v_idlescale.value;
	v_idlescale.value = 1;
	V_AddIdle (pv);
	v_idlescale.value = old;
}

float CalcFov (float fov_x, float width, float height)
{
	float	a;
	float	x;

	if (fov_x <= 0 || fov_x > 179)
		Sys_Error ("Bad fov: %f", fov_x);

	x = fov_x/360*M_PI;
	x = tan(x);
	x = width/x;

	a = atan (height/x);

	a = a*360/M_PI;

	return a;
}
static void V_CalcAFov(float afov, float *x, float *y, float w, float h)
{
	extern cvar_t scr_fov_mode;
	extern cvar_t r_stereo_separation;
	int mode = scr_fov_mode.ival;
	if (r_refdef.stereomethod == STEREO_CROSSEYED && r_stereo_separation.value)
		w *= 0.5;

	afov = bound(0.001, afov, 170);

restart:
	switch(mode)
	{
	default:
	case 0:	//maj-
		if (h > w)
		{	//fov specified is interpreted as the horizontal fov at quake's original res: 640*432 (ie: with the sbar removed)...
		//	afov = CalcFov(afov, 640, 432);
			mode = 3;	//vertical 
		}
		else
			mode = 2;	//horizontal
		goto restart;
	case 1:	//min+
		if (h < w)
			mode = 3;	//vertical 
		else
			mode = 2;	//horizontal
		goto restart;
	case 2:	//horizontal
		*x = afov;
		*y = CalcFov(afov, w, h);

		if (*y > 170)
		{
			*y = 170;
			*x = CalcFov(170, h, w);
		}
		break;
	case 3:	//vertical
		*y = afov;
		*x = CalcFov(afov, h, w);

		if (*x > 170)
		{	//don't allow screwed fovs.
			*x = 170;
			*y = CalcFov(afov, w, h);
		}
		break;

	case 4:	//wide 4:3, to match vanilla more closely.
		if (w/4 < h/3)
		{	//don't bug out if they're running on a tall screen
			mode = 3;
			goto restart;
		}
		*y = tan(afov * M_PI / 360.0) * (3.0 / 4.0);
		*x = *y * w / h;
		*x = atan(*x) * (360.0 / M_PI);
		*y = atan(*y) * (360.0 / M_PI);
		break;
	}
}
static cvar_t v_csgo_viewmodel_fov = CVARFD("r_viewmodel_fov_csgo", "70", CVAR_ARCHIVE,
	"Viewmodel-only FOV for mounted Legacy knives/arms/pistols; 0 inherits r_viewmodel_fov. Does not change aim/world FOV.");
static qboolean V_HasLegacyViewmodel(void)
{
	int i;
	const char *name;
	for (i = 0; i < cl_numvisedicts; i++)
	{
		if (!(cl_visedicts[i].flags & RF_WEAPONMODEL) || !cl_visedicts[i].model)
			continue;
		name = cl_visedicts[i].model->name;
		if (!Q_strncasecmp(name, "models/ftesurf/legacy/", sizeof("models/ftesurf/legacy/")-1) ||
			(!Q_strncasecmp(name, "models/weapons/v_knife_", 23) &&
			 Q_strcasecmp(name, "models/weapons/v_knife_t.mdl")) ||
			!Q_strcasecmp(name, "models/weapons/v_knife.mdl") ||
			!Q_strncasecmp(name, "models/weapons/v_models/arms/", 28) ||
			!Q_strcasecmp(name, "models/weapons/ct_arms.mdl") ||
			!Q_strcasecmp(name, "models/weapons/t_arms.mdl"))
			return true;
	}
	return false;
}
void V_ApplyAFov(playerview_t *pv)
{
	qboolean legacy = V_HasLegacyViewmodel() && isfinite(v_csgo_viewmodel_fov.value) && v_csgo_viewmodel_fov.value > 0;
	//explicit fov overrides aproximate fov.
	//aproximate fov is our regular fov value. explicit is settable by gamecode for weird aspect ratios
	if (!r_refdef.fov_x || !r_refdef.fov_y)
	{
		float afov = r_refdef.afov;
#ifdef Q2CLIENT
		if (pv->forcefov>0)
			afov = pv->forcefov;
#endif
		if (!afov)	//make sure its sensible.
		{
			afov = scr_fov.value;
#ifdef QUAKESTATS
			if (pv && pv->statsf[STAT_VIEWZOOM])	//match dp - viewzoom only happens when defaulted.
				afov *= pv->statsf[STAT_VIEWZOOM]/STAT_VIEWZOOM_SCALE;
#endif
		}

		V_CalcAFov(afov, &r_refdef.fov_x, &r_refdef.fov_y, (r_refdef.vrect.width*r_refdef.pxrect.width)/vid.fbvwidth, (r_refdef.vrect.height*r_refdef.pxrect.height)/vid.fbvheight);
	}

	if (r_refdef.viewmodel_afov < 0)
	{
		r_refdef.fovv_x = r_refdef.fov_x;
		r_refdef.fovv_y = r_refdef.fov_y;
	}
	else if (r_refdef.viewmodel_afov > 0)
		V_CalcAFov(r_refdef.viewmodel_afov, &r_refdef.fovv_x, &r_refdef.fovv_y, (r_refdef.vrect.width*r_refdef.pxrect.width)/vid.fbvwidth, (r_refdef.vrect.height*r_refdef.pxrect.height)/vid.fbvheight);
	else if (legacy || !r_refdef.fovv_x || !r_refdef.fovv_y)
	{
		float afov = legacy ? v_csgo_viewmodel_fov.value : scr_fov_viewmodel.value;
		if (afov)
			V_CalcAFov(afov, &r_refdef.fovv_x, &r_refdef.fovv_y, (r_refdef.vrect.width*r_refdef.pxrect.width)/vid.fbvwidth, (r_refdef.vrect.height*r_refdef.pxrect.height)/vid.fbvheight);
		else
		{
			r_refdef.fovv_x = r_refdef.fov_x;
			r_refdef.fovv_y = r_refdef.fov_y;
		}
	}

	if (r_refdef.useperspective)
	{
		// An explicit CSQC scene (e.g. a close portal) may need a subunit
		// near plane. Keep the normal camera's historical 1-unit floor.
		if (r_refdef.mindist < 1)
			r_refdef.mindist = (r_refdef.flags & RDF_EXPLICITMINDIST) && r_refdef.mindist > 0 ? max(1.0f/64, r_refdef.mindist) : 1;
		if (r_refdef.maxdist && r_refdef.maxdist < 100)
			r_refdef.maxdist = 0;	//small values should just use infinite.
	}
}
/*
=================
v_ApplyRefdef

called to apply any dirty refdef bits and recalculates pending data.
=================
*/
void V_ApplyRefdef (void)
{
#ifdef QUAKEHUD
	float           size;
	int             h;
	qboolean		full = false;
#endif
#ifdef HEXEN2
	extern qboolean sbar_hexen2;
#endif

// force the status bar to redraw
	Sbar_Changed ();

//========================================

	if (r_refdef.playerview->gamerectknown != cls.framecount)
	{
		r_refdef.playerview->gamerectknown = cls.framecount;
		r_refdef.playerview->gamerect = r_refdef.grect;
	}

#ifndef QUAKEHUD
	r_refdef.vrect = r_refdef.grect;
#else


// intermission is always full screen
	if (cl.intermissionmode != IM_NONE || !r_refdef.drawsbar)
		size = 120;
	else
		size = scr_viewsize.value;

#ifdef Q2CLIENT
	if (cls.protocol == CP_QUAKE2)	//q2 never has a hud.
		sb_lines = 0;
	else
#endif
	     if (size >= 120)
		sb_lines = 0;           // no status bar at all
	else if (size >= 110)
		sb_lines = 24;          // no inventory
	else
#ifdef HEXEN2
		if (sbar_hexen2)
			sb_lines = 46;	//hexen2's sbar is a smidge more crampt.
		else
#endif
		sb_lines = 24+16+8;

	if (scr_viewsize.value >= 100.0)
	{
		full = true;
		size = 100.0;
	}
	else
		size = scr_viewsize.value;

	if (cl.intermissionmode != IM_NONE || !r_refdef.drawsbar)
	{
		full = true;
		size = 100.0;
		sb_lines = 0;
	}
	size /= 100.0;

	if (cl_sbar.value!=1 && full)
		h = r_refdef.grect.height;
	else
		h = r_refdef.grect.height - sb_lines;
	if (h < 0)
		h = 0;

	r_refdef.vrect.width = r_refdef.grect.width * size;
	if (r_refdef.vrect.width < 96)
		r_refdef.vrect.width = 96;      // min for icons

	r_refdef.vrect.height = r_refdef.grect.height * size;
	if (cl_sbar.value==1 || !full)
	{
  		if (r_refdef.vrect.height > r_refdef.grect.height - sb_lines)
  			r_refdef.vrect.height = r_refdef.grect.height - sb_lines;
	}
	else if (r_refdef.vrect.height > r_refdef.grect.height)
		r_refdef.vrect.height = r_refdef.grect.height;
	if (r_refdef.vrect.height < 0)
		r_refdef.vrect.height = 0;

	r_refdef.vrect.x = (r_refdef.grect.width - r_refdef.vrect.width)/2;
	if (full)
		r_refdef.vrect.y = 0;
	else
		r_refdef.vrect.y = (h - r_refdef.vrect.height)/2;

	r_refdef.vrect.x += r_refdef.grect.x;
	r_refdef.vrect.y += r_refdef.grect.y;
#endif

	if (r_refdef.dirty & RDFD_FOV)
		V_ApplyAFov(r_refdef.playerview);

	r_refdef.dirty = 0;

	if (chase_active.ival && cls.allow_cheats)
		V_EditExternalModels(0, NULL, 0);
	if (v_depthsortentities.ival)
		V_DepthSortEntities(r_refdef.vieworg);
}

//if the view entities differ, removes all externalmodel flags except for adding it to the new entity, and removes weaponmodels.
//returns the number of view entities that were stripped out
int V_EditExternalModels(int newviewentity, entity_t *viewentities, int maxviewenties)
{
	int i;
	int viewents = 0;
	for (i = 0; i < cl_numvisedicts; )
	{
		if (cl_visedicts[i].keynum == newviewentity && newviewentity)
			cl_visedicts[i].flags |= RF_EXTERNALMODEL;
		else
			cl_visedicts[i].flags &= ~RF_EXTERNALMODEL;

		if (cl_visedicts[i].flags & RF_WEAPONMODEL)
		{
			if (viewents < maxviewenties)
				viewentities[viewents++] = cl_visedicts[i];
			memmove(&cl_visedicts[i], &cl_visedicts[i+1], sizeof(*cl_visedicts) * (cl_numvisedicts-(i+1)));
			cl_numvisedicts--;
		}
		else
			i++;
	}
	return viewents;
}

//this is for transparency effects, so we actually want the furthest first
//this is contrary for overdraw performance, but transparency doesn't work like that
//we use angles[0] to hold distance. the renderer shouldn't be using it anyway.
static int QDECL V_DepthSortTwoEntities(const void *p1,const void *p2)
{
	const entity_t *a = p1;
	const entity_t *b = p2;

	if (a->angles[0] < b->angles[0])
		return 1;
	if (a->angles[0] > b->angles[0])
		return -1;
	return 0;
}
void V_DepthSortEntities(float *vieworg)
{
	int i, j;
	vec3_t disp;
	for (i = 0; i < cl_numvisedicts; i++)
	{
		if (cl_visedicts[i].flags & RF_WEAPONMODEL)
		{	//weapon models have their own extra matrix thing going on. don't mess up because of it.
			//however, qsort is not stable so hide ordering in here so they still come out with the same ordering, at least with respect to each other.
			cl_visedicts[i].angles[0] = -1-i;
			continue;
		}
		if (cl_visedicts[i].rtype == RT_MODEL && cl_visedicts[i].model && cl_visedicts[i].model->type == mod_brush)
		{
			if (1)
			{	//by nearest point.
				for (j=0 ; j<3 ; j++)
				{
					disp[j] = vieworg[j] - cl_visedicts[i].origin[j];
					disp[j] -= bound(cl_visedicts[i].model->mins[j], disp[j], cl_visedicts[i].model->maxs[j]);
				}
			}
			else
			{	//by midpoint...
				VectorAdd(cl_visedicts[i].model->maxs, cl_visedicts[i].model->mins, disp);
				VectorMA(cl_visedicts[i].origin, 0.5, disp, disp);
				VectorSubtract(disp, vieworg, disp);
			}
		}
		else
		{
			VectorSubtract(cl_visedicts[i].origin, vieworg, disp);
		}
		cl_visedicts[i].angles[0] = DotProduct(disp,disp);	//don't bother with sqrts
	}
	qsort(cl_visedicts, cl_numvisedicts, sizeof(cl_visedicts[0]), V_DepthSortTwoEntities);
}

/*
clears the refdef to defaults.
*/
void V_ClearRefdef(playerview_t *pv)
{
	r_refdef.playerview = pv;
	r_refdef.dirty = ~0;

	r_refdef.grect.x = 0;
	r_refdef.grect.y = 0;
	r_refdef.grect.width = vid.fbvwidth;//vid.width;
	r_refdef.grect.height = vid.fbvheight;//vid.height;

	r_refdef.afov = scr_fov.value;	//will have a better value applied if fov is bad. this allows setting.
	r_refdef.fov_x = 0;
	r_refdef.fov_y = 0;
	r_refdef.fovv_x = 0;
	r_refdef.fovv_y = 0;
	r_refdef.viewmodel_afov = 0;
	r_refdef.motionvel_known = false;	//FTESurf Patch 2276
	VectorClear(r_refdef.motionvel);
	r_refdef.projectionoffset[0] = r_refdef.projectionoffset[1] = 0;

	r_refdef.drawsbar = (cl.intermissionmode == IM_NONE);
	r_refdef.flags = 0;
	r_refdef.externalview = false;

	r_refdef.skyroom_enabled = false;
	r_refdef.skyroom_scale = 0;	//FTESurf Patch 758: only CSQC's call this frame sets it
	r_refdef.firstvisedict = 0;	//just in case.

	r_refdef.areabitsknown = false;

//	memset(r_refdef.postprocshader, 0, sizeof(r_refdef.postprocshader));
//	memset(r_refdef.postprocsize, 0, sizeof(r_refdef.postprocsize));
//	r_refdef.postproccube = 0;
}

/*
==================
V_CalcFixedRefDef

==================
*/
static void V_CalcFixedRefDef (playerview_t *pv)
{
	r_refdef.playerview = pv;

	memset(&r_refdef.globalfog, 0, sizeof(r_refdef.globalfog));

	r_refdef.time = cl.servertime;

// refresh position from fixed origin
	VectorCopy(r_refdef.fixedvieworg, r_refdef.vieworg);

	r_refdef.flags &= ~RDF_EXPLICITMINDIST;
	r_refdef.useperspective = true;
	r_refdef.mindist = bound(0.1, gl_mindist.value, 4);
	r_refdef.maxdist = gl_maxdist.value;

	VectorCopy(r_refdef.fixedviewangles, r_refdef.viewangles);

	if (v_skyroom_set)
	{
		r_refdef.skyroom_enabled = true;
		VectorMA(v_skyroom_origin, v_skyroom_origin[3], r_refdef.vieworg, r_refdef.skyroom_pos);
		Vector4Copy(v_skyroom_orientation, r_refdef.skyroom_spin);
		r_refdef.skyroom_spin[3] *= cl.time;
	}
}

/*
==================
V_CalcRefdef

==================
*/
static float V_SourcePracticeEye(const vec3_t feet, const vec3_t gravity, float height)
{
	vec3_t start, end, hit;
	float limit;
	if (height <= 0)
		return height;
	/* Query the existing collision world at the PRESENTED position, not the
	   ahead-of-camera body's roof. Start inside the body, below the eye. */
	VectorMA(feet, -height * 0.5f, gravity, start);
	VectorMA(feet, -(height + 12), gravity, end);
	if (CL_TraceLineProps(start, end, hit, NULL, NULL) < 1)
	{
		/* Same Source head clearance and existing scalar bound as P916/917.
		   No movement state, command globals or captured fields are written. */
		limit = -DotProduct(hit, gravity) - 12;
		return PMPlayer_DrawnEye(height, limit, -DotProduct(feet, gravity));
	}
	return height;
}

void V_CalcRefdef (playerview_t *pv)
{
	float		bob;
	float		viewheight, practiceheight;
	vec3_t		practiceoffset;
	qboolean	practiceview;

	if (r_refdef.fixedview)
	{
		V_CalcFixedRefDef (pv);
		return;
	}

	r_refdef.playerview = pv;

	memset(&r_refdef.globalfog, 0, sizeof(r_refdef.globalfog));

	r_refdef.time = cl.servertime;
#ifdef Q2CLIENT
	if (cls.protocol == CP_QUAKE2)
	{
		VectorCopy (pv->simorg, r_refdef.vieworg);
		VectorCopy (pv->simangles, r_refdef.viewangles);
		return;
	}
#endif

	if (v_viewheight.value < -7)
		bob=-7;
	else if (v_viewheight.value > 4)
		bob=4;
	else if (v_viewheight.value)
		bob=v_viewheight.value;
	else
		bob = V_CalcBob (pv, false);

// refresh position from simulated origin
	VectorCopy (pv->simorg, r_refdef.vieworg);
	/* P1138: interpolate the camera, not the shared body/input/HUD state.
	   Apply before the gun, portal, chase-camera and skyroom calculations. */
	practiceview = CL_GetSourcePracticeViewOffset(pv, practiceoffset, &practiceheight);
	if (practiceview)
		VectorAdd(r_refdef.vieworg, practiceoffset, r_refdef.vieworg);

	r_refdef.flags &= ~RDF_EXPLICITMINDIST;
	r_refdef.useperspective = true;
	r_refdef.mindist = bound(0.1, gl_mindist.value, 4);
	r_refdef.maxdist = gl_maxdist.value;

// never let it sit exactly on a node line, because a water plane can
// dissapear when viewed with the eye exactly on it.
// the server protocol only specifies to 1/8 pixel, so add 1/16 in each axis
	r_refdef.vieworg[0] += 1.0/16;
	r_refdef.vieworg[1] += 1.0/16;
	r_refdef.vieworg[2] += 1.0/16;

	VectorCopy (pv->simangles, r_refdef.viewangles);

	V_CalcViewRoll (pv);
	V_AddIdle (pv);

	/* Historical feet and eye height are one presentation sample. Mixing in
	   the newest duck/roof eye height repeatedly kicks a delayed camera. */
	viewheight = practiceview ? practiceheight : pv->viewheight;
	if (viewheight == DEFAULT_VIEWHEIGHT && cls.protocol == CP_QUAKEWORLD && !(cls.z_ext & Z_EXT_VIEWHEIGHT))
	{
		if (view_message && view_message->flags & PF_GIB)
			viewheight = 8;	// gib view height
		else if (view_message && view_message->flags & PF_DEAD)
			viewheight = 16;	// corpse view height
	}

#ifdef QUAKESTATS
	if (pv->stats[STAT_HEALTH] < 0 && (!pv->spectator || pv->cam_state == CAM_EYECAM) && v_deathtilt.value)		// PF_GIB will also set PF_DEAD
	{
		if (!pv->spectator || cl_chasecam.ival)
			r_refdef.viewangles[ROLL] = 80*v_deathtilt.value;	// dead view angle
	}
	else
#endif
	{
		// v_viewheight only affects the view if the player is alive
		viewheight += bob;
	}
	/* The historical feet already blend a stair rise. Applying the current
	   body's correction to them produces a downward kick before the step. */
	viewheight += practiceview ? 0 : pv->crouch;
	if (practiceview)
		viewheight = V_SourcePracticeEye(r_refdef.vieworg, pv->gravitydir, viewheight);

	VectorMA(r_refdef.vieworg, -viewheight, pv->gravitydir, r_refdef.vieworg);
	if (!pv->spectator && (pv->portalpmtype == PM_NORMAL || pv->portalpmtype == PM_DEAD))
		VectorAdd(r_refdef.vieworg, pv->portaloffset, r_refdef.vieworg);
	if (!practiceview && !(chase_active.ival && cls.allow_cheats))
		CL_ApplyRotatingBrushView(pv, r_refdef.vieworg);

// set up gun position
	V_CalcGunPositionAngle (pv, bob);

// set up the refresh position
	if (v_gunkick.value)
	{
		r_refdef.viewangles[PITCH] += pv->punchangle_cl*v_gunkick.value;
		VectorMA(r_refdef.viewangles, v_gunkick.value, pv->punchangle_sv, r_refdef.viewangles);
		VectorMA(r_refdef.vieworg, v_gunkick.value, pv->punchorigin, r_refdef.vieworg);
	}

	CSQC_PortalView(pv);

	if (v_skyroom_set)
	{
		r_refdef.skyroom_enabled = true;
		VectorMA(v_skyroom_origin, v_skyroom_origin[3], r_refdef.vieworg, r_refdef.skyroom_pos);
		Vector4Copy(v_skyroom_orientation, r_refdef.skyroom_spin);
		r_refdef.skyroom_spin[3] *= cl.time;
	}

	if (chase_active.ival && cls.allow_cheats)	//cheat restriction might be lifted some time when any wallhacks are solved.
	{
		vec3_t axis[3];
		vec3_t camorg, camdir;
		trace_t tr;
		float len;
		//r_refdef.viewangles[0] += chase_pitch.value;
		//r_refdef.viewangles[1] += chase_yaw.value;
		//r_refdef.viewangles[2] += chase_roll.value;
		if (chase_active.ival >= 2)
			r_refdef.viewangles[0] = 90;
		if (chase_active.ival >= 3)
			r_refdef.viewangles[1] = 0;
		AngleVectors(r_refdef.viewangles, axis[0], axis[1], axis[2]);
		VectorScale(axis[0], -chase_back.value, camdir);
		VectorMA(camdir, chase_right.value, axis[1], camdir);
		if (pv->pmovetype == PM_6DOF)
			VectorMA(camdir, chase_up.value, axis[2], camdir);
		else
			VectorMA(camdir, -chase_up.value, pv->gravitydir, camdir);
		len = VectorLength(camdir);
		VectorMA(r_refdef.vieworg, (len+128)/len, camdir, camorg);	//push it 128qu further
		if (cl.worldmodel && cl.worldmodel->funcs.NativeTrace)
		{
			cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, 0, NULL, r_refdef.vieworg, camorg, vec3_origin, vec3_origin, true, MASK_WORLDSOLID, &tr);
			if (!tr.startsolid)
			{
				if (tr.fraction < 1)
				{
					//we found a plane, bisect it weirdly to push 4qu infront
					float d1,d2, frac;
					VectorMA(r_refdef.vieworg, 1, camdir, camorg);
					d1 = DotProduct(r_refdef.vieworg, tr.plane.normal) - (tr.plane.dist+4);
					d2 = DotProduct(camorg, tr.plane.normal) - (tr.plane.dist+4);
					frac = d1 / (d1-d2);
					frac = bound(0, frac, 1);
					VectorMA(r_refdef.vieworg, frac, camdir, r_refdef.vieworg);
				}
				else
					VectorMA(r_refdef.vieworg, 1, camdir, r_refdef.vieworg);
			}
		}
	}
}

/*
=============
DropPunchAngle
=============
*/
void DropPunchAngle (playerview_t *pv)
{
	if (pv->punchangle_cl < 0)
	{
		pv->punchangle_cl += 10*host_frametime;
		if (pv->punchangle_cl > 0)
			pv->punchangle_cl = 0;
	}
	else
	{
		pv->punchangle_cl -= 10*host_frametime;
		if (pv->punchangle_cl < 0)
			pv->punchangle_cl = 0;
	}
}

/*
==================
V_RenderView

The player's clipping box goes from (-16 -16 -24) to (16 16 32) from
the entity origin, so any view position inside that will be valid
==================
*/
qboolean r_secondaryview;
#ifdef SIDEVIEWS

#ifdef PEXT_VIEW2
entity_t *CL_EntityNum(int num)
{
	int i;
	for (i=0 ; i<cl_numvisedicts ; i++)
	{
		if (cl_visedicts[i].keynum == num)
			return &cl_visedicts[i];
	}
	return NULL;
}
#endif
#endif

static qboolean SCR_VRectForPlayer(vrect_t *vrect, int pnum, unsigned maxseats)
{
	int w = 1, h = 1;
	while (w*h < maxseats)
	{
		//spread them out so they're all fair.
		//panorama always stacks vertically, using the full width, because we can.
		if (vid.fbvwidth/(w*16.0) > vid.fbvheight/(h*10.0) && r_projection.ival != PROJ_PANORAMA)
			w++;
		else
			h++;
	}
	vrect->width = vid.fbvwidth/(float)w;
	vrect->height = vid.fbvheight/(float)h;
	vrect->x = (pnum%w) * vrect->width;
	vrect->y = (pnum/w) * vrect->height;

	return pnum < w*h;
}

void Draw_ExpandedString(struct font_s *font, float x, float y, conchar_t *str);

#ifdef QUAKESTATS
static void SCR_DrawAutoID(vec3_t org, player_info_t *pl, qboolean isteam)
{
	conchar_t buffer[256];
	int len;
	vec3_t center;
	vec3_t tagcenter;
	float alpha;
	qboolean obscured;
	int x, y;
	int r;
	float barwidth;
	qboolean haveinfo;
	unsigned int textflags;
	int h;
	char *pname;

	int health;
	int armour;
	unsigned int items;
	static vec4_t healthcolours[] =
	{
		{0.7, 0.45, 0.45, 1},
		{0.3, 0, 0, 1},
		{1, 0, 0, 1},
		{1, 0.4, 0, 1},
		{1, 1, 1, 1}
	};
	static vec4_t armourcolours[] =
	{
		{25, 170, 0, 0.2},
		{25, 170, 0, 1},
		{225, 220, 0, 0.2},
		{225, 220, 0, 1},
		{255, 0, 0, 0.2},
		{255, 0, 0, 1}
	};

	extern cvar_t tp_name_sg,tp_name_ssg,tp_name_ng,tp_name_sng,tp_name_gl,tp_name_rl,tp_name_lg;
	static cvar_t *wbitnames[] =
	{
		&tp_name_sg,
		&tp_name_ssg,
		&tp_name_ng,
		&tp_name_sng,
		&tp_name_gl,
		&tp_name_rl,
		&tp_name_lg
	};
	struct font_s *font = font_default;

	VectorCopy(org, tagcenter);
	tagcenter[2] += 32;
	if (!Matrix4x4_CM_Project(tagcenter, center, r_refdef.viewangles, r_refdef.vieworg, r_refdef.fov_x, r_refdef.fov_y))
		return;	//behind the camera
	if (center[0] < 0 || center[0] > 1 || center[1] < 0 || center[1] > 1)
		return;	//off the side of the screen

	obscured = !TP_IsPlayerVisible(org);
	
	if (obscured && !isteam)
		return;	//only teammembers are drawn when obscured
	if (isteam)
		textflags = scr_autoid_teamcolour.ival << CON_FGSHIFT;
	else
		textflags = scr_autoid_enemycolour.ival << CON_FGSHIFT;
	if (obscured)
	{
		if (scr_autoid_team.ival == 2)
			return;
		textflags |= CON_HALFALPHA;
		alpha = 0.25;
	}
	else
		alpha = 1;

	x = center[0]*r_refdef.vrect.width+r_refdef.vrect.x;
	y = (1-center[1])*r_refdef.vrect.height+r_refdef.vrect.y;

	if (cls.demoplayback == DPB_MVD)
	{
		health = pl->statsf[STAT_HEALTH];
		armour = pl->statsf[STAT_ARMOR];
		items = pl->stats[STAT_ITEMS];
		pname = pl->name;
		haveinfo = true;
	}
	else
	{
		health = pl->tinfo.health;
		armour = pl->tinfo.armour;
		items = pl->tinfo.items;
		pname = ((*pl->tinfo.nick)?pl->tinfo.nick:(cl.teamfortress?"-":pl->name));
		haveinfo = pl->tinfo.time > cl.time;
	}

	if (strcmp(pname, "-"))	//a tinfo nick of - hides names. this can be used for TF to hide names for spies.
	{
		y -= 8;
		len = COM_ParseFunString(textflags, pname, buffer, sizeof(buffer), false) - buffer;
		Draw_ExpandedString(font, x - len*4, y, buffer);
	}

	if (!haveinfo)
		return;	//we don't trust the info that we have, so no ids.

	h = 0;

	barwidth = 32;

	//display health bar
	if (scr_autoid_health.ival)
	{
		float frac = health / 100.0;
		if (frac < 0)
			frac = 0;
		r = frac;
		frac -= r;
		if (r > countof(healthcolours)-2)
		{
			r = countof(healthcolours)-2;
			frac = 1;
		}
		h += 8;
		y -= 8;
		R2D_ImageColours(healthcolours[r][0], healthcolours[r][1], healthcolours[r][2], healthcolours[r][3]*alpha);
		R2D_FillBlock(x - barwidth*0.5 + barwidth * frac, y, barwidth * (1-frac), 4);
		r++;
		R2D_ImageColours(healthcolours[r][0], healthcolours[r][1], healthcolours[r][2], healthcolours[r][3]*alpha);
		R2D_FillBlock(x - barwidth*0.5, y, barwidth * frac, 4);
	}

	if (health <= 0)	//armour+weapons are not relevant when dead
	{
		R2D_ImageColours(1, 1, 1, 1);
		return;
	}

	if (scr_autoid_armour.ival)
	{
		//display armour bar above that
		if (items & IT_ARMOR3)
			r = 4, health = 200;
		else if (items & IT_ARMOR2)
			r = 2, health = 150;
		else if (items & IT_ARMOR1)
			r = 0, health = 100;
		else r = -1;
		if (r >= 0)
		{
			h += 5;
			y -= 5;
			armour = bound(0, armour, health);
			barwidth = 32;
			R2D_ImageColours(armourcolours[r][0], armourcolours[r][1], armourcolours[r][2], armourcolours[r][3]*alpha);
			R2D_FillBlock(x - barwidth*0.5 + barwidth * armour/(float)health, y, barwidth * (health-armour)/(float)health, 4);
			r++;
			R2D_ImageColours(armourcolours[r][0], armourcolours[r][1], armourcolours[r][2], armourcolours[r][3]*alpha);
			R2D_FillBlock(x - barwidth*0.5, y, barwidth * armour/(float)health, 4);
		}
	}

	R2D_ImageColours(1, 1, 1, 1);
	if (scr_autoid_weapon.ival)
	{
		for (r = countof(wbitnames)-1; r>=0; r--)
			if (items & (1<<r))
				break;
		if (r >= 0 && (scr_autoid_weapon_mask.ival&(1<<1)))
		{
#ifdef QUAKEHUD
			if (scr_autoid_weapon.ival==1)
			{
				extern apic_t *sb_weapons[7][8];
				float w = 0;
				if (r < 8 && sb_weapons[0][r])
				{

					if (h < 16)
					{
						y-= 16-h;
						h = 16;
					}
					y += (h-16)/2;

					if (sb_weapons[0][r]->width)
						w = sb_weapons[0][r]->width;
					else
						w = sb_weapons[0][r]->atlas->width;
					R2D_ImageAtlas(x-barwidth*.5-24-4, y, 24, 16, 0, 0, 24/w, 1, sb_weapons[0][r]);
					return;
				}
			}
#endif

			if (h < 8)
			{
				y-= 8-h;
				h = 8;
			}
			y += (h-8)/2;

			len = COM_ParseFunString(textflags, wbitnames[r]->string, buffer, sizeof(buffer), false) - buffer;
			if (textflags & CON_HALFALPHA)
			{
				for (r = 0; r < len; r++)
					if (!(buffer[r] & CON_RICHFORECOLOUR))
						buffer[r] |= CON_HALFALPHA;
			}
			if (len && (buffer[0] & CON_CHARMASK) == '{' && (buffer[len-1] & CON_CHARMASK) == '}')
			{	//these are often surrounded by {} to make them white in chat messages, and recoloured.
				buffer[len-1] = 0;
				len = 1;
			}
			else
				len = 0;
			Draw_ExpandedString(font, x + barwidth*0.5 + 4, y, buffer+len);
		}
	}
}
#endif

#include "pr_common.h"
msurface_t *Mod_GetSurfaceNearPoint(model_t *model, vec3_t point);
char *Shader_GetShaderBody(shader_t *s, char *fname, size_t fnamesize);
extern vec3_t nametagorg[MAX_CLIENTS];
extern qboolean nametagseen[MAX_CLIENTS];
extern cvar_t r_showshaders, r_showfields, r_projection;

/*
FTESurf Patch 264: shader_here names ONE surface, and on a Source map the one
that matters is often the one behind it.

This started as a fix for a bug that turned out not to exist.  Patch 263 recorded
that shader_here had named a coplanar neighbour of the face the trace hit -- that
it said `sky/tools/toolsskybox` where the crosshair was really on
`fakeskies/mpa45` -- and reserved a patch to correct it.  Reproducing that on the
map first (cfg/testrun/shaderhere01.cfg, six probes across three columns of
surf_monolith bonus 4) says otherwise: every probe stopped at z=16296 on
`surf_minigolf/grid`, shader_here named exactly that, and solid_here agreed on
both the endpoint and the contents.  The endpoint and the 0x410 surface flags
match Patch 263's own probe table for the grid face to the unit.  The arithmetic
says the same thing: Mod_GetSurfaceNearPoint ranks by squared distance from the
endpoint, BIH_Trace puts that endpoint DIST_EPSILON = 0.03125 in front of the
plane it stopped on, and 0.03 vs 4.03 is a factor of 128 -- it cannot prefer the
far face, in either scan order.  The record was wrong; it has been corrected.

What is actually wrong is smaller and more useful.  Bonus 4's ceiling is FOUR
surfaces inside eight units --

    z 16296  surf_minigolf/grid    the additive lattice you look through
    z 16300  fakeskies/mpa45       the imposter slab, bottom
    z 16302  fakeskies/mpa45       the imposter slab, top
    z 16304  tools/toolsskybox     the real sky brush

-- and a command that prints one name can only ever describe one of them.  The
report that started all this ("missing sky texture") named the sky because the
ray reached the sky, which was a true answer to the question asked and a useless
one, because the thing doing the damage was two units below it.  No instrument in
the tree could say "there is something else here".

So: print every face at the hit point, not the best one.  The pick is NOT
changed, Mod_GetSurfaceNearPoint is NOT changed -- it is a published contract, QC
builtin #438 getsurfacenearpoint returns the index it chooses (pr_bgcmd.c:1239)
-- and texture= reports exactly what it reported before.  This is additive: a few
more lines of console output and nothing else.

The walk covers 0..numsurfaces rather than the model's own range, because a
brush entity's faces live in the world's surfaces allocation and only the
firstmodelsurface/nummodelsurfaces window is narrowed (mod_vbsp.c).  So a
func_brush face is at least LISTED and labelled with its submodel, even where the
ray could not stop on it -- which is the blind spot CL_LightHere_f's comment
below already records from the other side.  Submodel faces are in model space and
this applies no entity transform: Source brush entities are normally authored at
origin 0 0 0, but a mover will be listed in the wrong place.  Known, and named in
the output rather than silent.
*/
#define SH_MAXCAND	8
/*
The two tolerances are separate on purpose, and the first run is why.

With a single 8-unit figure the monolith stack printed grid / mpa45 / mpa45 and
stopped: tools/toolsskybox sits at off=-8.031, a thirty-second of a unit outside.
Cutting the last layer off a four-layer shell is precisely the failure this
command exists to prevent, so the DEPTH slab is 16 -- deep enough for a Source
fake-sky shell twice over.

The IN-PLANE tolerance stays tight.  Widening that one does not find more layers,
it finds the neighbouring floor tiles of the face you are already on, and a
listing that pads itself with the rest of the room is worse than no listing.  2
units is enough to survive a seam without dragging in the next brush.
*/
#define SH_SLAB		16.0f	//how far off the hit plane a face may be and still be listed
#define SH_EDGE		2.0f	//how far outside the face outline the crosshair may be

typedef struct
{
	msurface_t	*surf;
	int			index;		//into mod->surfaces
	float		planeoff;	//signed distance of the hit point in front of the face
	float		edgedist;	//0 == the hit point is inside the face outline
	qboolean	planematch;	//parallel to the plane the trace actually stopped on
	qboolean	faces;		//its front side points back along the ray
} shcand_t;

//The outward-facing plane of a bsp face.  surf->plane is the raw planes-lump
//entry shared by both sides; SURF_PLANEBACK (gl_model.h:401) means this face is
//the far side of it.
static void CL_SH_FacePlane(const msurface_t *surf, vec3_t normal, float *dist)
{
	if (surf->flags & SURF_PLANEBACK)
	{
		VectorNegate(surf->plane->normal, normal);
		*dist = -surf->plane->dist;
	}
	else
	{
		VectorCopy(surf->plane->normal, normal);
		*dist = surf->plane->dist;
	}
}

/*
How far OUTSIDE the face outline the point is, measured in the face's own plane.
0 means the crosshair is on this face rather than merely near its plane.

This is the containment half of getsurface_clippointtri (pr_bgcmd.c:1132) done
separately, for two reasons: that function is static, and it folds the
out-of-plane distance into its answer -- which is exactly what makes a stack of
coplanar faces indistinguishable.  Keeping the two distances apart is the whole
point of the listing.
*/
static float CL_SH_EdgeDist(const msurface_t *surf, const vec3_t p)
{
	mesh_t *mesh = surf->mesh;
	int j, e;
	float best = 1e30f;

	//numindexes is set at load but the arrays are filled later, on a main-thread
	//work item.  Do not trust one without the others.
	if (!mesh || !mesh->indexes || !mesh->xyz_array || mesh->numindexes < 3)
		return 1e30f;

	for (j = 0; j+2 < mesh->numindexes; j += 3)
	{
		const float *v[3];
		vec3_t n, e1, e2, edge, side, cr;
		float d, out = 0;

		v[0] = mesh->xyz_array[mesh->indexes[j+0]];
		v[1] = mesh->xyz_array[mesh->indexes[j+1]];
		v[2] = mesh->xyz_array[mesh->indexes[j+2]];

		VectorSubtract(v[1], v[0], e1);
		VectorSubtract(v[2], v[0], e2);
		CrossProduct(e1, e2, n);
		if (!VectorNormalize(n))
			continue;	//degenerate triangle

		for (e = 0; e < 3; e++)
		{
			VectorSubtract(v[(e+1)%3], v[e], edge);
			VectorSubtract(p, v[e], side);
			CrossProduct(edge, side, cr);
			d = DotProduct(cr, n);		//>= 0 == inside this edge
			if (d < 0)
			{
				float len = VectorLength(edge);
				d = len ? -d/len : -d;	//perpendicular distance outside the edge
				if (d > out)
					out = d;
			}
		}
		if (out < best)
			best = out;
		if (best <= 0)
			break;		//inside a triangle; nothing can beat that
	}
	return best;
}

//Which brush entity owns a surface index, or the world.  Submodels share the
//world's surfaces array and differ only in their window into it.
static model_t *CL_SH_OwnerModel(model_t *world, int surfindex)
{
	int i;
	if (surfindex >= world->firstmodelsurface && surfindex < world->firstmodelsurface + world->nummodelsurfaces)
		return world;
	for (i = 1; i < MAX_PRECACHE_MODELS; i++)
	{
		model_t *m = cl.model_precache[i];
		if (!m || m == world || m->submodelof != world || m->surfaces != world->surfaces)
			continue;
		if (surfindex >= m->firstmodelsurface && surfindex < m->firstmodelsurface + m->nummodelsurfaces)
			return m;
	}
	return NULL;
}

//Ordering for the LISTING, which is not the same as picking a winner: faces the
//crosshair is actually on first, then by depth along the ray, so a layered shell
//prints in the order you would meet it.
static qboolean CL_SH_Better(const shcand_t *a, const shcand_t *b)
{
	if ((a->edgedist<=0) != (b->edgedist<=0))	return (a->edgedist<=0)?true:false;
	if (fabs(a->planeoff) != fabs(b->planeoff))	return fabs(a->planeoff) < fabs(b->planeoff);
	return a->edgedist < b->edgedist;
}

static void CL_SH_PrintCandidates(model_t *mod, trace_t *tr, const vec3_t raydir, const char *prefix)
{
	shcand_t cand[SH_MAXCAND];
	msurface_t *surf, *np;
	int i, j, k, count = 0;
	qboolean haveplane;

	if (!mod || !mod->surfaces)
		return;

	haveplane = (tr->plane.normal[0] || tr->plane.normal[1] || tr->plane.normal[2]);
	np = Mod_GetSurfaceNearPoint(mod, tr->endpos);

	//The trace's OWN identity, which does not come from a point lookup at all:
	//the plane it stopped on, and (Patch 264, mod_vbsp.c VBSP_LoadTexInfo) the
	//name of the brush side that owns that plane -- previously the literal
	//"FIXME" on every Source map.  When this name and the picked surface
	//disagree, that disagreement is the finding.
	Con_Printf("%s   hitplane=%.3f %.3f %.3f d=%.2f side=%s nearpoint=%s\n", prefix,
		tr->plane.normal[0], tr->plane.normal[1], tr->plane.normal[2], tr->plane.dist,
		(tr->surface && *tr->surface->name) ? tr->surface->name : "-",
		(np && np->texinfo && np->texinfo->texture) ? np->texinfo->texture->name : "-");

	for (i = 0, surf = mod->surfaces; i < mod->numsurfaces; i++, surf++)
	{
		shcand_t c;
		vec3_t n;
		float d, off;

		if (!surf->plane || !surf->texinfo || !surf->texinfo->texture)
			continue;

		CL_SH_FacePlane(surf, n, &d);
		off = DotProduct(tr->endpos, n) - d;
		if (off < -SH_SLAB || off > SH_SLAB)
			continue;			//wrong depth -- one dot product rejects nearly everything

		c.edgedist = CL_SH_EdgeDist(surf, tr->endpos);
		if (c.edgedist > SH_EDGE)
			continue;			//not under the crosshair

		c.surf = surf;
		c.index = i;
		c.planeoff = off;
		c.faces = (DotProduct(n, raydir) < 0);
		c.planematch = haveplane && (fabs(DotProduct(n, tr->plane.normal)) > 0.999);

		for (j = 0; j < count; j++)
			if (CL_SH_Better(&c, &cand[j]))
				break;
		if (j >= SH_MAXCAND)
			continue;
		if (count < SH_MAXCAND)
			count++;
		for (k = count-1; k > j; k--)
			cand[k] = cand[k-1];
		cand[j] = c;
	}

	if (!count)
	{
		Con_Printf("%s   cand none within %g units of the hit plane and %g of the outline"
			" -- a displacement (whose msurface_t plane is the flat base face, not the"
			" displaced triangle the ray hit), terrain, or a face whose mesh is not built yet\n",
			prefix, SH_SLAB, SH_EDGE);
		return;
	}
	for (i = 0; i < count; i++)
	{
		model_t *own = CL_SH_OwnerModel(mod, cand[i].index);
		Con_Printf("%s   cand%i surf=%i tex=%s sub=%s off=%+.3f edge=%.2f %s match=%s%s\n",
			prefix, i, cand[i].index,
			cand[i].surf->texinfo->texture->name,
			!own ? "?" : (own == mod) ? "world" : (*own->publicname ? own->publicname : own->name),
			cand[i].planeoff, cand[i].edgedist,
			cand[i].faces ? "front" : "back",
			cand[i].planematch ? "yes" : "no",
			(np == cand[i].surf) ? "  <-- REPORTED" : "");
	}
}

/*
ftesurf (P173): "what am I looking at", asked once rather than drawn forever.

This is the trace r_showshaders has always done, lifted out of the drawing code
so that a console command can ask the same question.  r_showshaders answers it on
the screen, which is the right answer while you are hunting; it is the wrong one
when you have found twenty of them and want a list, because reading a name off a
screenshot does not survive being sorted, counted, or pasted into a bug report.

The trace goes through csqc_world when the CSQC module is up, so it hits brush
entities and models as well as the world -- which matters, because "is this
surface part of the world or a func_brush" is usually the first question.
*/
static qboolean CL_TraceShaderUnderCrosshair(trace_t *trace, const char **shadername, shader_t **outshader)
{
#ifdef CSQC_DAT
	extern world_t csqc_world;
#endif
	vec3_t targ;
	msurface_t *surf;

	*shadername = NULL;
	*outshader = NULL;

	if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		return false;

	VectorMA(r_refdef.vieworg, 8192, vpn, targ);
#ifdef CSQC_DAT
	if (csqc_world.progs)
	{
		int oldhit = csqc_world.edicts->xv->hitcontentsmaski;
		csqc_world.edicts->xv->hitcontentsmaski = ~0;
		*trace = World_Move(&csqc_world, r_refdef.vieworg, vec3_origin, vec3_origin, targ, MOVE_EVERYTHING, csqc_world.edicts);
		csqc_world.edicts->xv->hitcontentsmaski = oldhit;
	}
	else
#endif
		cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, PE_FRAMESTATE, NULL, r_refdef.vieworg, targ, vec3_origin, vec3_origin, false, ~0, trace);

	if (trace->fraction >= 1)
		return false;

#ifdef TERRAIN
	if (cl.worldmodel->terrain && trace->brush_id && (*outshader = Terr_GetShader(cl.worldmodel, trace)))
	{
		*shadername = (*outshader)->name;
		return true;
	}
#endif
	if ((surf = Mod_GetSurfaceNearPoint(cl.worldmodel, trace->endpos)))
	{
		*shadername = surf->texinfo->texture->name;
		*outshader = surf->texinfo->texture->shader;
	}
	else if (trace->surface && *trace->surface->name)
		*shadername = trace->surface->name;
	else
		*shadername = "the unknown";
	return true;
}

/*
shader_here [tag] -- print what the crosshair is on, in one greppable line.

Written for "I will look at all of the broken textures and tag them for you".
Bind it with a label and every press appends a line that `-condebug` records:

    bind f "shader_here noise"
    bind g "shader_here black"

so the log can be reduced with

    grep shaderhere qconsole.log | sort | uniq -c

The tag is free text and is echoed verbatim, so it can be anything that tells
the two of us apart later.  Every field is key=value on one line for exactly that
reason: a diagnostic you cannot sort is a diagnostic you read once.

The shader BODY follows on continuation lines, also prefixed, because the name
alone rarely settles it -- the program permutation and the diffusemap path are
what say whether the material resolved to what the map asked for.
*/
/*
FTESurf Patch: how a texid reads in the census below.

The permutation gate tests TEXLOADED, so "present but still loading" and "not
there" are different states that would otherwise print identically -- and one of
them is a race and the other is the thing being diagnosed.
*/
//Declared here rather than in render.h so the whole patch stays a -Engine build
//of a tree that is shared with another game; see gl_backend.c.
extern cvar_t r_reflectcube;
extern int r_reflectcube_used, r_reflectcube_gated;
extern int r_envcubemap_used, r_envcubemap_gated;	//FTESurf Patch 268 B
extern int r_cubelight_used, r_cubelight_gated;		//FTESurf Patch 268 C

static const char *CL_ShaderHereTex(texid_t t)
{
	if (!t)
		return "-";
	if (!t->ident || !*t->ident)
		return TEXLOADED(t) ? "?" : "~?";
	if (!TEXLOADED(t))
		return va("~%s", t->ident);
	return t->ident;
}

/*
FTESurf Patch 291: shader_here on a MODEL.

"It's an entity, so I can't tell you the texture and the ent_here is broken" -- Lex,
aiming at surf_fantasy's island rocks.  They are static props, and nothing could name
one:

  - the trace goes through csqc_world, which holds brush entities and CSQC entities
    but not the hl2 plugin's static props -- those are scene entities it submits every
    frame, not edicts -- so a non-solid prop is invisible to it, and a solid one is hit
    only as its .phy HULL, which has no material;
  - the name then came from Mod_GetSurfaceNearPoint, which searches the WORLD, so the
    line named whichever brush face lay nearest the impact (on fantasy, the grass
    displacement under the rock) or "the unknown";
  - and ent_here reads the entity lump, where a static prop does not appear at all.

So the frame's model entities are traced too, along the same ray, against their actual
TRIANGLES (Mod_Trace, the mesh trace hitmodel uses) -- never by origin or bounding box,
because a ramp prop's origin can sit 2000 units off the crosshair while its geometry
fills the screen.  cl_visedicts still holds the last frame's scene when a console
command runs: FTESurf's CSQC clears and renders the scene once per frame, and the
plugin adds its props into that same list.
*/
typedef struct
{
	entity_t *ent;
	int mesh;			//index into the model's galiasinfo_t chain
	float frac;			//along the same ray as the world trace
	vec3_t endpos;
	shader_t *shader;
	int considered;		//model entities actually traced -- 0 says the list was empty, not that nothing was hit
} shmodelhit_t;

static qboolean CL_SH_TraceModels(const vec3_t start, const vec3_t end, shmodelhit_t *out)
{
	int i, k, m;

	memset(out, 0, sizeof(*out));
	out->frac = 1;
	for (i = 0; i < cl_numvisedicts; i++)
	{
		entity_t *e = &cl_visedicts[i];
		model_t *mod = e->model;
		galiasinfo_t *inf;
		vec3_t d0, d1, ls, le;
		trace_t tr;
		float sc = 1, s2;

		if (!mod || mod->loadstate != MLS_LOADED || mod->type != mod_alias || !mod->meshinfo)
			continue;
		out->considered++;
		if (e->flags & (RF_WEAPONMODEL|RF_EXTERNALMODEL|RF_DEPTHHACK))
			continue;	//the view's own models, which nobody is pointing at

		//Into the model's own space, dividing out both kinds of scale the renderer
		//applies -- a scaled axis and e->scale -- so the triangles are where they draw.
#ifdef PEXT_SCALE
		if (e->scale > 0)
			sc = e->scale;
#endif
		VectorSubtract(start, e->origin, d0);
		VectorSubtract(end, e->origin, d1);
		for (k = 0; k < 3; k++)
		{
			s2 = DotProduct(e->axis[k], e->axis[k]);
			if (s2 <= 0)
				break;
			ls[k] = DotProduct(d0, e->axis[k]) / (s2*sc);
			le[k] = DotProduct(d1, e->axis[k]) / (s2*sc);
		}
		if (k < 3)
			continue;

		memset(&tr, 0, sizeof(tr));
		//The RENDER triangles, not funcs.NativeTrace: an hl2 prop's NativeTrace is a BIH over its
		//.phy hull (mod_hl2.c), or over nothing for a non-solid one, and the first build of this
		//asked that and went straight through surf_fantasy's island rocks.
		Mod_TraceRenderMesh(mod, &e->framestate, ls, le, &tr);
		if (tr.fraction >= out->frac)
			continue;

		//The local segment is an affine image of the world one, so the fraction carries over.
		for (m = 0, inf = Mod_Extradata(mod); inf; inf = inf->nextsurf, m++)
			if (tr.surface == &inf->csurface)
				break;
		out->ent = e;
		out->mesh = inf ? m : 0;
		out->frac = tr.fraction;
		for (k = 0; k < 3; k++)
			out->endpos[k] = start[k] + tr.fraction*(end[k] - start[k]);
		out->shader = Mod_ShaderForSkin(mod, out->mesh, e->skinnum, r_refdef.time, NULL);
	}
	return out->ent != NULL;
}

static void CL_ShaderHere_f(void)
{
	trace_t trace;
	const char *shadername;
	shader_t *shader;
	msurface_t *surf;
	texnums_t *tn;
	char fname[MAX_QPATH];
	char *body, *line, *nl;
	const char *tag = (Cmd_Argc() > 1) ? Cmd_Args() : "-";
	int width = 0, height = 0;
	qboolean worldhit, modelhit;	//FTESurf Patch 291
	shmodelhit_t mh;
	vec3_t targ;

	worldhit = CL_TraceShaderUnderCrosshair(&trace, &shadername, &shader);

	//FTESurf Patch 291: the same ray against the frame's models.  A model wins when its
	//triangle is in front of the world hit, or up to 32 units behind it: a solid prop's
	//.phy hull encloses its mesh, so the world trace stops on the hull a few units short
	//of the triangles it stands in for.  Both hits are printed, so the slack can never
	//hide which one it was.
	VectorMA(r_refdef.vieworg, 8192, vpn, targ);
	modelhit = CL_SH_TraceModels(r_refdef.vieworg, targ, &mh) &&
	           (!worldhit || mh.frac <= trace.fraction + 32.0f/8192);

	if (!worldhit && !modelhit)
	{
		Con_Printf("[shaderhere] tag=%s hit=nothing\n", tag);
		return;
	}

	if (modelhit)
	{
		const entity_t *e = mh.ent;
		const char *base = COM_SkipPath(e->model->name);
		const char *worldname = worldhit ? shadername : "nothing";	//kept before the model's name replaces it

		shader = mh.shader;
		shadername = shader ? shader->name : "the unknown";
		if (shader)
			R_GetShaderSizes(shader, &width, &height, false);

		Con_Printf("[shaderhere] tag=%s texture=%s size=%ix%i usage=%s model=%s mesh=%i skin=%i dist=%.0f at=%.0f %.0f %.0f\n",
			tag, shadername, width, height,
			!shader ? "noshader" :
				(shader->usageflags & SUF_LIGHTMAP) ? "lightmapped" :
				(shader->usageflags & SUF_2D) ? "2d" : "auto",
			e->model->name, mh.mesh, e->skinnum, mh.frac*8192,
			mh.endpos[0], mh.endpos[1], mh.endpos[2]);
		//The program lives on the PASS for most VMT materials (vertexlit emits `{ program ... }`),
		//so shader->prog -- all the refl line below and the load-time [shader] census look at --
		//reads empty for exactly the materials this is asked about.  Name every pass's.
		{
			int p;
			for (p = 0; shader && p < shader->numpasses; p++)
				if (shader->passes[p].prog)
					Con_Printf("[shaderhere]   pass%i program=%s\n", p,
						shader->passes[p].prog->name ? shader->passes[p].prog->name : "?");
			Con_Printf("[shaderhere]   models traced: %i\n", mh.considered);
		}
		Con_Printf("[shaderhere]   entity origin=%.0f %.0f %.0f  behind it: %s at dist=%.0f  (a static prop? try: prop_census %s)\n",
			e->origin[0], e->origin[1], e->origin[2],
			worldname, worldhit ? trace.fraction*8192 : 0.0f,
			base);
		//What the entity's lighting holds -- the numbers Patch 268 C's ratio reads.
		Con_Printf("[shaderhere]   light avg=%.3f %.3f %.3f mul=%.3f %.3f %.3f dir=%.2f %.2f %.2f cube +x=%.4f %.4f %.4f -x=%.4f %.4f %.4f +y=%.4f %.4f %.4f -y=%.4f %.4f %.4f +z=%.4f %.4f %.4f -z=%.4f %.4f %.4f\n",
			e->light_avg[0], e->light_avg[1], e->light_avg[2],
			e->light_range[0], e->light_range[1], e->light_range[2],
			e->light_dir[0], e->light_dir[1], e->light_dir[2],
			e->light_cube[0][0], e->light_cube[0][1], e->light_cube[0][2],
			e->light_cube[1][0], e->light_cube[1][1], e->light_cube[1][2],
			e->light_cube[2][0], e->light_cube[2][1], e->light_cube[2][2],
			e->light_cube[3][0], e->light_cube[3][1], e->light_cube[3][2],
			e->light_cube[4][0], e->light_cube[4][1], e->light_cube[4][2],
			e->light_cube[5][0], e->light_cube[5][1], e->light_cube[5][2]);
	}
	else
	{
		if (shader)
			R_GetShaderSizes(shader, &width, &height, false);

		Con_Printf("[shaderhere] tag=%s texture=%s size=%ix%i usage=%s world=%s at=%.0f %.0f %.0f\n",
			tag, shadername, width, height,
			!shader ? "noshader" :
				(shader->usageflags & SUF_LIGHTMAP) ? "lightmapped" :
				(shader->usageflags & SUF_2D) ? "2d" : "auto",
			cl.worldmodel->name,
			trace.endpos[0], trace.endpos[1], trace.endpos[2]);

		//FTESurf Patch 264: and everything ELSE at that point.  The line above names
		//one surface; on a Source fake-sky shell there are four inside eight units
		//and the interesting one is usually not the one the ray stopped on.
		CL_SH_PrintCandidates(cl.worldmodel, &trace, vpn, "[shaderhere]");
		//FTESurf Patch 291: say whether any model was even in the running, so "the world won"
		//and "the entity list was empty when this ran" stop reading the same.
		Con_Printf("[shaderhere]   models traced: %i, none in front of this surface\n", mh.considered);
	}

	body = shader ? Shader_GetShaderBody(shader, fname, countof(fname)) : NULL;

	/*
	FTESurf Patch: the reflection census, and it is printed HERE on purpose.

	Shader_GetShaderBody calls Shader_Regenerate, so by this line the material
	has just been rebuilt at the CURRENT cvars.  That ordering is the whole
	diagnostic: if the body printed below carries no `reflectcube` line and
	`cube=` still names a texture, the texnums block has outlived the script that
	put it there -- which is Shader_Reset preserving shader->defaulttextures
	across a regenerate, and is why r_reflectcube had to be a runtime gate rather
	than another generation-time cvar.

	Each field kills exactly one candidate route, so one line settles it:

	  gen       0 = a literal .shader/.mtr on disk won over the plugin's
	                generator, in which case no hl2_* cvar was ever consulted
	  cube/mask THE DECISIVE PAIR -- what BE_RenderMeshProgram actually tests
	  haspass   a literal `map $reflectcube` pass, which the permutation does
	            not gate and which reaches the backend by a different door
	  prog      which #ENVFROM* permutation the plugin chose, if any
	  surfenv   surf->envmap, the per-surface baked cubemap: the ONLY way to see
	            whether hl2_cubemaps really emptied mod->envmaps for this map,
	            which it cannot do for a BSP that was already resident
	  defenv    R_GetDefaultEnvmap(), i.e. whether the fallback is the skybox

	FTESurf Patch 268 B: cube=$envcubemap is the sentinel -- the material named no
	cubemap of its own and takes the batch's baked one; those batches are counted
	separately as "envcube used/gated" on the next line and gated by r_envcubemap.
	*/
	tn = shader ? shader->defaulttextures : NULL;
	//FTESurf Patch 291: a model has no msurface_t.  Its batch takes the baked cubemap nearest the
	//ENTITY's origin (gl_alias.c, R_GAlias_GenerateBatches), so that is what surfenv shows for one.
	surf = modelhit ? NULL : Mod_GetSurfaceNearPoint(cl.worldmodel, trace.endpos);

	/*
	FTESurf Patch 268 C: the ambient-cube census, the same shape as the reflection one
	below -- uploads of a non-empty cube since the last ask, and how many of those
	r_cubelight 0 replaced with zeros.  used=0 gated=0 means nothing drawn in that span
	carried a cube (no bumped prop compiled with #BUMPCUBE, or none the plugin lit), which
	is a finding rather than a failed measurement.
	*/
	{
		extern cvar_t r_cubelight;
		Con_Printf("[shaderhere]   cube uploads since last: used=%i gated=%i cvar=%i\n",
			r_cubelight_used, r_cubelight_gated, r_cubelight.ival);
		r_cubelight_used = r_cubelight_gated = 0;
	}

	Con_Printf("[shaderhere]   refl gen=%i cube=%s mask=%s haspass=%i prog=%s surfenv=%s defenv=%s cvar=%i\n",
		shader && shader->generator ? 1 : 0,
		tn ? CL_ShaderHereTex(tn->reflectcube) : "-",
		tn ? CL_ShaderHereTex(tn->reflectmask) : "-",
		shader && (shader->flags & SHADER_HASREFLECTCUBE) ? 1 : 0,
		(shader && shader->prog && shader->prog->name) ? shader->prog->name : "-",
		modelhit ? CL_ShaderHereTex(Mod_CubemapForOrigin(cl.worldmodel, mh.ent->origin)) :
			surf ? CL_ShaderHereTex(surf->envmap) : "-",
		CL_ShaderHereTex(R_GetDefaultEnvmap()),
		r_reflectcube.ival);

	/*
	The whole-frame answer, which the per-surface fields above cannot give: how
	many batches ANYWHERE took a cubemap reflection since the last time this was
	asked.  used=0 gated=0 means the cvar has nothing to act on here, whatever
	the crosshair happens to be on -- and that is a finding, not a failure to
	measure.  Zeroed on read so two presses a second apart bracket a known span.
	*/
	/*
	FTESurf Patch 268 B: `envcube used` is a SUBSET of `used` -- a sentinel batch
	increments both.  `envcube gated` is DISJOINT from `gated`: r_reflectcube 0 is
	tested first and takes the whole population, so a batch stopped by r_envcubemap
	counts only in the envcube column.  The four therefore do not sum, on purpose.

	Read it as a 0-versus-not-0 falsifier rather than an exact tally: both used
	counters are incremented before `perm &= p->supportedpermutations`, so a batch
	whose program has no REFLECTCUBEMASK block still counts.  That makes them an
	upper bound on what is actually drawn (pre-existing for the r_reflectcube pair;
	Part B is just the first thing to lean on the number).
	*/
	Con_Printf("[shaderhere]   refl batches since last: used=%i gated=%i envcube used=%i gated=%i\n",
		r_reflectcube_used, r_reflectcube_gated, r_envcubemap_used, r_envcubemap_gated);
	r_reflectcube_used = r_reflectcube_gated = 0;
	r_envcubemap_used = r_envcubemap_gated = 0;	//FTESurf Patch 268 B

	if (!body)
		return;

	//fname is empty for a GENERATED shader, which is every VMT-derived one --
	//there is no .shader file it came from.  Fall back to the shader's own name
	//so the line never reads "shader=" with nothing after it.
	Con_Printf("[shaderhere]   shader=%s\n", *fname ? fname : shader->name);
	for (line = body; line && *line; line = nl ? nl + 1 : NULL)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		while (*line == '\r' || *line == '\t' || *line == ' ')
			line++;
		if (*line)
			Con_Printf("[shaderhere]   %s\n", line);
	}
	Z_Free(body);
}

/*
FTESurf Patch 250: solid_here [tag] -- WHY is the thing under the crosshair solid.

shader_here answers "what material is this".  The commonest follow-up on an
imported Source map is "why does that stop me", and until now the only way to
answer it was to guess a cvar and reload.  The two questions have different
answers because they read different data: rendering reads the surface, collision
reads CONTENTS, and nothing in the VMT participates in the second one at all.

Two traces along the same ray:
  - one with ~0, which stops at the first geometry of ANY kind;
  - one with MASK_PLAYERSOLID, which stops where a player would.
Print both.  When they disagree, the gap IS the diagnosis: geometry is there,
and it is deliberately not blocking you.  That is what a displacement carrying
the mark for moving boxes (TERRAIN_NOBOX) looks like from the inside, and it is how Patch 250 was checked
rather than assumed -- the smoke on surf_demise reports geom at ~0 and
playersolid=no, and hl2_dispflags 0 flips it back to yes.

Contents are printed raw AND decoded, because the raw word is what you grep for
and the names are what you read.
*/
static const char *CL_SolidHereContents(unsigned int c)
{
	static char buf[256];
	*buf = 0;
	if (!c)
		return "empty";
	#define CBIT(bit,name) if (c & (bit)) { if (*buf) Q_strncatz(buf, "|", sizeof(buf)); Q_strncatz(buf, name, sizeof(buf)); }
	CBIT(FTECONTENTS_SOLID,			"solid")
	CBIT(FTECONTENTS_WINDOW,		"window")
	CBIT(FTECONTENTS_LAVA,			"lava")
	CBIT(FTECONTENTS_SLIME,			"slime")
	CBIT(FTECONTENTS_WATER,			"water")
	CBIT(FTECONTENTS_LADDER,		"ladder")
	CBIT(FTECONTENTS_PLAYERCLIP,	"playerclip")
	CBIT(FTECONTENTS_MONSTERCLIP,	"monsterclip")
	CBIT(FTECONTENTS_BODY,			"body")
	CBIT(FTECONTENTS_CORPSE,		"corpse")
	CBIT(FTECONTENTS_SKY,			"sky")
	CBIT(Q2CONTENTS_TRANSLUCENT,	"translucent")
	CBIT(Q2CONTENTS_AREAPORTAL,		"areaportal")
	#undef CBIT
	if (!*buf)
		Q_strncpyz(buf, "other", sizeof(buf));
	return buf;
}

static void CL_SolidHere_f(void)
{
	trace_t any, solid;
	vec3_t targ;
	msurface_t *surf;
	const char *tag = (Cmd_Argc() > 1) ? Cmd_Args() : "-";
	const char *name = "-";

	if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
	{
		Con_Printf("[solidhere] tag=%s hit=noworld\n", tag);
		return;
	}

	VectorMA(r_refdef.vieworg, 8192, vpn, targ);
	//World model only, and deliberately: this is the BIH that carries the world
	//brushes, the displacement triangles and the static props, which is every
	//candidate for "an invisible wall".  Entities are a different question and a
	//different fix (sv_entities.qc's classname list), so they are not conflated here.
	cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, PE_FRAMESTATE, NULL, r_refdef.vieworg, targ, vec3_origin, vec3_origin, false, ~0u, &any);
	cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, PE_FRAMESTATE, NULL, r_refdef.vieworg, targ, vec3_origin, vec3_origin, false, MASK_PLAYERSOLID, &solid);

	if (any.fraction >= 1)
	{
		Con_Printf("[solidhere] tag=%s hit=nothing (nothing within 8192)\n", tag);
		return;
	}

	if ((surf = Mod_GetSurfaceNearPoint(cl.worldmodel, any.endpos)))
		name = surf->texinfo->texture->name;
	else if (any.surface && *any.surface->name)
		name = any.surface->name;

	Con_Printf("[solidhere] tag=%s texture=%s at=%.0f %.0f %.0f dist=%.0f\n",
		tag, name, any.endpos[0], any.endpos[1], any.endpos[2],
		any.fraction * 8192);
	Con_Printf("[solidhere]   geom contents=%#x [%s] surfaceflags=%#x\n",
		any.contents, CL_SolidHereContents(any.contents),
		any.surface ? any.surface->flags : 0);

	if (solid.fraction >= 1)
		Con_Printf("[solidhere]   playersolid=NO -- nothing blocks a player along this ray\n");
	else if (solid.fraction > any.fraction + 0.0001)
		Con_Printf("[solidhere]   playersolid=no here -- the first blocker is %.0f units further, at %.0f %.0f %.0f contents=%#x [%s]\n",
			(solid.fraction - any.fraction) * 8192,
			solid.endpos[0], solid.endpos[1], solid.endpos[2],
			solid.contents, CL_SolidHereContents(solid.contents));
	else
		Con_Printf("[solidhere]   playersolid=YES contents=%#x [%s]\n",
			solid.contents, CL_SolidHereContents(solid.contents));

	//FTESurf Patch 264: the same listing shader_here gets.  It belongs here too --
	//"why does that stop me" and "what else is stacked there" are the same
	//question when a slab you cannot see is the thing doing the stopping.
	CL_SH_PrintCandidates(cl.worldmodel, &any, vpn, "[solidhere]");
}

/*
FTESurf Patch 251: light_here [tag] -- WHY is the thing under the crosshair the
brightness it is.

The report was "these textures appear fullbright" on surf_666, and every
instrument already in the tree gave an answer that turned out to be about
something else:

  shader_here    prints shader->usageflags & SUF_LIGHTMAP -- what the material was
                 REGISTERED as, which is set at the R_RegisterBasicShader call site
                 and is true of every world material whether or not the compiled
                 shader kept a lightmap.
  r_texdiag      names surfaces DENIED a lightmap, which these were not.
  r_lightmap 1   substitutes a lightmap-only builtin, but only inside the engine's
                 own Shader_DefaultBSP* generators -- a plugin-generated VMT shader
                 never reaches that code, so the cvar silently does nothing on a
                 Source map and the screenshot looks like a null result.
  r_fullbright   works, but only tells you the RATIO, and a surface can be bright
                 because its lightmap is bright or because nothing multiplied it.

So this prints the surface's actual lighting state, and the lightmap block's own
decoded value, which is the one number none of the above could give.  The BSP is
readable offline; what is not is which of those bytes this surface ended up
pointing at, and whether it got a lightmap ATLAS PAGE to sample them from.

lightmaptexturenums[0] is the decisive field: -1 means the surface samples the
default white image and draws at full texture brightness times the overbright,
which is exactly what "fullbright" looks like from the outside.

The block mean is decoded with the same E5BGR9 packing mod_vbsp.c:2907-2911
writes (R at bit 0, G at 9, B at 18, exponent+15 at 27, scale 2^(e-9)), and is
gated on the model actually being in that format so a Q1 map prints nothing
rather than nonsense.
*/
//FTESurf Patch 2881: one light sample as the level a white wall would have on screen, 0 to 1 and over.
static float CL_LuxelLevel(const model_t *mod, const qbyte *samples, int i)
{
	float r, g, b;
	if (mod->lightmaps.fmt == LM_E5BGR9)
	{
		unsigned int w = ((const unsigned int*)samples)[i];
		float scale = pow(2, (float)((int)((w>>27)&0x1f) - 15) - 9);
		r = ((w>>0)&0x1ff)*scale, g = ((w>>9)&0x1ff)*scale, b = ((w>>18)&0x1ff)*scale;
	}
	else if (mod->lightmaps.fmt == LM_RGB8)
		r = samples[i*3+0]/255.0f, g = samples[i*3+1]/255.0f, b = samples[i*3+2]/255.0f;
	else
		r = g = b = samples[i]/255.0f;
	return 0.2126f*r + 0.7152f*g + 0.0722f*b;
}
static int CL_SurfLuxels(const msurface_t *surf, int *smax, int *tmax)
{
	*smax = (surf->extents[0]>>surf->lmshift)+1;
	*tmax = (surf->extents[1]>>surf->lmshift)+1;
	return (surf->samples && !(surf->flags & (SURF_DRAWSKY|SURF_NODRAW))) ? *smax * *tmax : 0;
}
static float CL_SurfLevel(const model_t *mod, const msurface_t *surf, float *peak)
{
	int i, smax, tmax, n = CL_SurfLuxels(surf, &smax, &tmax);
	double tot = 0;
	*peak = 0;
	for (i = 0; i < n; i++)
	{
		float l = CL_LuxelLevel(mod, surf->samples, i);
		tot += l;
		*peak = max(*peak, l);
	}
	return (n > 0) ? tot/n : 0;
}
//The sample at a point: the drawn mesh says where on the lightmap it is, for walls and terrain alike.
static float CL_PointLevel(const model_t *mod, const msurface_t *surf, const vec3_t point)
{
	const mesh_t *m = surf->mesh;
	int i, j, smax, tmax, s = 0, t = 0;
	float best = FLT_MAX;
	if (CL_SurfLuxels(surf, &smax, &tmax) <= 0)
		return 0;
	for (i = 0; m && m->xyz_array && m->lmst_array[0] && surf->lightmaptexturenums[0] >= 0 && i+2 < m->numindexes; i += 3)
	{
		const index_t *x = m->indexes + i;
		vec3_t e1, e2, n, d, c;
		float w[3], len, out;
		VectorSubtract(m->xyz_array[x[1]], m->xyz_array[x[0]], e1);
		VectorSubtract(m->xyz_array[x[2]], m->xyz_array[x[0]], e2);
		VectorSubtract(point, m->xyz_array[x[0]], d);
		CrossProduct(e1, e2, n);
		len = DotProduct(n, n);
		if (len <= 0)
			continue;
		CrossProduct(d, e2, c);
		w[1] = DotProduct(c, n) / len;
		CrossProduct(e1, d, c);
		w[2] = DotProduct(c, n) / len;
		w[0] = 1 - w[1] - w[2];
		out = max(0, -min(w[0], min(w[1], w[2]))) * sqrt(sqrt(len)) + fabs(DotProduct(d, n)) / sqrt(len);
		if (out < best)
		{
			vec2_t lm = {0, 0};
			best = out;
			for (j = 0; j < 3; j++)
			{
				w[j] = bound(0, w[j], 1);
				lm[0] += w[j] * m->lmst_array[0][x[j]][0];
				lm[1] += w[j] * m->lmst_array[0][x[j]][1];
			}
			s = (int)floor(lm[0] * mod->lightmaps.width) - surf->light_s[0];
			t = (int)floor(lm[1] * mod->lightmaps.height) - surf->light_t[0];
		}
	}
	s = bound(0, s, smax-1);
	t = bound(0, t, tmax-1);
	return CL_LuxelLevel(mod, surf->samples, t*smax + s);
}
typedef struct {float level, area;} facelevel_t;
static int QDECL CL_FaceLevelCmp(const void *a, const void *b)
{
	const facelevel_t *x = a, *y = b;
	return (x->level > y->level) - (x->level < y->level);
}
//The map's lit faces by area: the level half of it is under, and where its brightest tenth starts. As tools/maplight.py.
static qboolean CL_MapLevel(const model_t *mod, float *typical, float *top)
{
	facelevel_t *f = Z_Malloc(sizeof(*f) * max(1, mod->nummodelsurfaces));
	const msurface_t *surf = mod->surfaces + mod->firstmodelsurface;
	double area = 0, sum = 0;
	int i, j, n = 0;
	float peak;
	*typical = *top = 0;
	for (i = 0; i < mod->nummodelsurfaces; i++, surf++)
	{
		const mesh_t *m = surf->mesh;
		if (!m || !m->xyz_array || surf->styles[0] != 0)
			continue;
		f[n].level = CL_SurfLevel(mod, surf, &peak);
		if (f[n].level <= 2/255.0f)	//all but black: mostly what nobody can see
			continue;
		f[n].area = 0;
		for (j = 0; j+2 < m->numindexes; j += 3)
		{
			vec3_t e1, e2, c;
			VectorSubtract(m->xyz_array[m->indexes[j+1]], m->xyz_array[m->indexes[j]], e1);
			VectorSubtract(m->xyz_array[m->indexes[j+2]], m->xyz_array[m->indexes[j]], e2);
			CrossProduct(e1, e2, c);
			f[n].area += Length(c);
		}
		area += f[n++].area;
	}
	qsort(f, n, sizeof(*f), CL_FaceLevelCmp);
	for (i = 0; i < n; i++)
	{
		sum += f[i].area;
		if (!*typical && sum >= area*0.5)
			*typical = f[i].level;
		if (sum >= area*0.9)
		{
			*top = f[i].level;
			break;
		}
	}
	Z_Free(f);
	return n > 0;
}
static void CL_LightHere_Plain(const msurface_t *surf, const vec3_t point, const char *texture)
{
	extern float r_autoexposure_value;
	const model_t *mod = cl.worldmodel;
	float here, mean, peak, typical, top, scale = R_FixedExposure() * r_autoexposure_value;
	int smax, tmax;
	if (!CL_MapLevel(mod, &typical, &top))
		Con_Printf("This map has no baked light.\n");
	else if (!surf || CL_SurfLuxels(surf, &smax, &tmax) <= 0)
		Con_Printf("No baked light on this surface (%s): it draws at full brightness.\n", texture);
	else
	{
		here = CL_PointLevel(mod, surf, point);
		mean = CL_SurfLevel(mod, surf, &peak);
		Con_Printf("Light here: %.0f of 255. This surface: %.0f on average, %.0f at its brightest (%s).\n",
			min(1, here)*255, min(1, mean)*255, min(1, peak)*255, texture);
		if (scale != 1)
			Con_Printf("On your screen: %.0f, with brightness %g and automatic exposure %.2f.\n",
				min(1, here*pow(scale, 1/2.2))*255, R_MapBrightness(), r_autoexposure_value);
	}
	if (typical > 0)
		Con_Printf("This map: %.0f is typical, its brightest tenth starts at %.0f.\n", min(1, typical)*255, min(1, top)*255);
}

static void CL_LightHere_f(void)
{
	trace_t trace;
	const char *shadername;
	shader_t *shader;
	msurface_t *surf;
	model_t *mod;
	const char *tag = (Cmd_Argc() > 1) ? Cmd_Args() : "-";
	cvar_t *overbright;
	int i, smax, tmax, n;

	if (!CL_TraceShaderUnderCrosshair(&trace, &shadername, &shader))
	{
		Con_Printf((Cmd_Argc() < 2) ? "No surface under the crosshair.\n" : "[lighthere] tag=%s hit=nothing\n", tag);
		return;
	}

	mod = cl.worldmodel;
	//Mod_GetSurfaceNearPoint searches the WORLD only, and CL_TraceShaderUnderCrosshair
	//traces cl.worldmodel only, so the two agree -- but a brush entity (func_brush,
	//func_illusionary, every rotating thing) is neither, and is reported as no surface
	//rather than as the world surface behind it.  Say so, instead of printing a
	//confident line about the wrong face.
	surf = Mod_GetSurfaceNearPoint(mod, trace.endpos);

	CL_LightHere_Plain(surf, trace.endpos, shadername);	//FTESurf Patch 2881: in plain words; the rest is for a tag
	if (Cmd_Argc() < 2)
		return;

	Con_Printf("[lighthere] tag=%s texture=%s at=%.0f %.0f %.0f world=%s\n",
		tag, shadername, trace.endpos[0], trace.endpos[1], trace.endpos[2], mod->name);
	Con_Printf("[lighthere]   shader=%s haslightmap=%i usage=%s prog=%s\n",
		shader ? shader->name : "-",
		(shader && (shader->flags & SHADER_HASLIGHTMAP)) ? 1 : 0,
		!shader ? "noshader" :
			(shader->usageflags & SUF_LIGHTMAP) ? "lightmapped" :
			(shader->usageflags & SUF_2D) ? "2d" : "auto",
		(shader && shader->prog && shader->prog->name) ? shader->prog->name : "-");

	overbright = Cvar_FindVar("gl_overbright");
	Con_Printf("[lighthere]   r_fullbright=%g gl_overbright=%s r_lightmap=%i lmfmt=%s\n",
		r_fullbright.value, overbright?overbright->string:"?", r_lightmap.ival,
		mod->lightmaps.fmt == LM_E5BGR9 ? "e5bgr9" :
		mod->lightmaps.fmt == LM_RGB8 ? "rgb8" : "l8");

	if (!surf)
	{
		Con_Printf("[lighthere]   no world surface here -- this is a brush ENTITY or a"
			" displacement the point lookup cannot name. Nothing more to say.\n");
		return;
	}

	Con_Printf("[lighthere]   lmpage=%i,%i,%i,%i styles=%i,%i,%i,%i samples=%s\n",
		surf->lightmaptexturenums[0],
#if MAXRLIGHTMAPS > 1
		surf->lightmaptexturenums[1], surf->lightmaptexturenums[2], surf->lightmaptexturenums[3],
#else
		-1, -1, -1,
#endif
		(surf->styles[0]==INVALID_LIGHTSTYLE)?-1:surf->styles[0],
		(MAXCPULIGHTMAPS>1 && surf->styles[1]!=INVALID_LIGHTSTYLE)?surf->styles[1]:-1,
		(MAXCPULIGHTMAPS>2 && surf->styles[2]!=INVALID_LIGHTSTYLE)?surf->styles[2]:-1,
		(MAXCPULIGHTMAPS>3 && surf->styles[3]!=INVALID_LIGHTSTYLE)?surf->styles[3]:-1,
		surf->samples?"yes":"NULL");

	smax = (surf->extents[0]>>surf->lmshift)+1;
	tmax = (surf->extents[1]>>surf->lmshift)+1;
	Con_Printf("[lighthere]   lmshift=%i extents=%ix%i luxels=%ix%i mins=%i,%i atlas=%ix%i\n",
		surf->lmshift, surf->extents[0], surf->extents[1], smax, tmax,
		surf->texturemins[0], surf->texturemins[1],
		mod->lightmaps.width, mod->lightmaps.height);

	for (i = 0; i < MAXCPULIGHTMAPS && i < 4; i++)
		if (surf->styles[i] != INVALID_LIGHTSTYLE && surf->styles[i] < MAX_NET_LIGHTSTYLES)
			Con_Printf("[lighthere]   style %i -> d_lightstylevalue %i (1.0 == 256)\n",
				surf->styles[i], d_lightstylevalue[surf->styles[i]]);

	n = smax*tmax;
	if (surf->samples && n > 0 && mod->lightmaps.fmt == LM_E5BGR9)
	{
		const unsigned int *l = (const unsigned int*)surf->samples;
		double tot = 0; float peak = 0;
		for (i = 0; i < n; i++)
		{
			unsigned int w = l[i];
			float scale = pow(2, (float)((int)((w>>27)&0x1f) - 15) - 9);
			float r = ((w>>0)&0x1ff)*scale, g = ((w>>9)&0x1ff)*scale, b = ((w>>18)&0x1ff)*scale;
			float lum = 0.2126f*r + 0.7152f*g + 0.0722f*b;
			tot += lum;
			if (lum > peak) peak = lum;
		}
		Con_Printf("[lighthere]   lightmap block: mean %.4f peak %.4f over %i luxels\n",
			tot/n, peak, n);
		Con_Printf("[lighthere]   ^-- this is what the shader samples. 1.0 is white;"
			" a mean near 1 IS a fullbright surface and the map is at fault, a mean near 0"
			" with a bright picture means the lightmap is not reaching the shader.\n");
	}
	else if (surf->samples)
		Con_Printf("[lighthere]   lightmap block not decoded (format is not e5bgr9)\n");
}

void R_DrawNameTags(void)
{
	int i;
#ifdef QUAKESTATS
	lerpents_t *le;
	qboolean isteam;
	char *ourteam;
	int ourcolour;
#endif

	if (r_projection.ival)	//we don't actually know how to transform the points unless the projection is coded in advance. and it isn't.
		return;

#if defined(CSQC_DAT) || !defined(CLIENTONLY)
	if (r_showshaders.ival && cl.worldmodel && cl.worldmodel->loadstate == MLS_LOADED)
	{
		trace_t trace;
		char *str;
		shader_t *shader;
		const char *shadername;
		char *body;
		vec2_t scale = {12,12};
		char fname[MAX_QPATH];

		if (!CL_TraceShaderUnderCrosshair(&trace, &shadername, &shader))
			str = "hit nothing";
		else
		{

			body = shader?Shader_GetShaderBody(shader, fname, countof(fname)):NULL;
			if (body)
			{
				int width, height;
				char *cr;
				const char *fl = "";
				if (shader->usageflags & SUF_LIGHTMAP)
					fl = S_COLOR_GRAY" (lightmapped)"S_COLOR_WHITE;
				else if (shader->usageflags & SUF_2D)
					fl = S_COLOR_GRAY" (2d)"S_COLOR_WHITE;
				else //if (shader->usageflags & SUF_2D)
					fl = S_COLOR_GRAY" (auto)"S_COLOR_WHITE;
				if (R_GetShaderSizes(shader, &width, &height, false)>0)
					fl = va("%s (%ix%i)", fl, width, height);

				while((cr = strchr(body, '\r')))
					*cr = ' ';

				str = va(S_COLOR_GREEN"%s"S_COLOR_WHITE"\n%s%s%s\n{%s\n", fname, ruleset_allow_shaders.ival?"":CON_ERROR"WARNING: ruleset_allow_shaders disables external shaders"CON_DEFAULT"\n", shadername, fl, body);
				Z_Free(body);
			}
			else
				str = va("hit '%s'", shadername);
		}
		R_DrawTextField(r_refdef.vrect.x + r_refdef.vrect.width/4, r_refdef.vrect.y, r_refdef.vrect.width/2, r_refdef.vrect.height, str, CON_WHITEMASK, CPRINT_LALIGN, font_console, scale);
	}
	else
#endif

	if (r_showfields.ival)
	{
		world_t *w = NULL;
		wedict_t *e;
		vec3_t org;
		vec3_t screenspace;
		vec3_t diff;
		int scale=1;
		if ((r_showfields.ival & 3) == 1)	//FTESurf Patch 2297: no sv_cheats gate (visual debugging)
		{
#ifndef CLIENTONLY
			w = &sv.world;
#endif
		}
		else if ((r_showfields.ival & 3) == 2)
		{
#ifdef CSQC_DAT
			extern world_t csqc_world;
			w = &csqc_world;
			scale = -1;
#endif
		}
		else if ((r_showfields.ival & 3) == 3)
		{
			inframe_t *frame;
			packet_entities_t *pak;
			entity_state_t *state;
			model_t *mod;

			frame = &cl.inframes[cl.parsecount & UPDATE_MASK];
			pak = &frame->packet_entities;

			for (i=0 ; i<pak->num_entities ; i++)
			{
				state = &pak->entities[i];

				mod = cl.model_precache[state->modelindex];
				if (mod && mod->loadstate == MLS_LOADED)
					VectorInterpolate(mod->mins, 0.5, mod->maxs, org);
				else
					VectorClear(org);
				VectorAdd(org, state->origin, org);
				if (Matrix4x4_CM_Project(org, screenspace, r_refdef.viewangles, r_refdef.vieworg, r_refdef.fov_x, r_refdef.fov_y))
				{
					char *entstr;
					int x, y;

					entstr = va("%i", state->number);
					if (entstr)
					{
						vec2_t scale = {8,8};
						x = screenspace[0]*r_refdef.vrect.width+r_refdef.vrect.x;
						y = (1-screenspace[1])*r_refdef.vrect.height+r_refdef.vrect.y;
						R_DrawTextField(x, y, vid.width - x, vid.height - y, entstr, CON_WHITEMASK, CPRINT_TALIGN|CPRINT_LALIGN, font_default, scale);
					}
				}
			}
		}
#ifdef Q2SERVER //not enough fields for it to really be worth it.
		if (w == &sv.world && svs.gametype == GT_QUAKE2 && ge)
		{
			struct q2edict_s	*e;

			int best = 0;
			float bestscore = 0, score = 0;
			for (i = 1; i < ge->num_edicts; i++)
			{
				e = &ge->edicts[i];
				if (!e->inuse)
					continue;
				VectorInterpolate(e->mins, 0.5, e->maxs, org);
				VectorAdd(org, e->s.origin, org);
				VectorSubtract(org, r_refdef.vieworg, diff);
				if (DotProduct(diff, diff) < 16*16)
					continue;	//ignore stuff too close(like the player themselves)
				VectorNormalize(diff);
				score = DotProduct(diff, vpn);// r_refdef.viewaxis[0]);
				if (score > bestscore)
				{
					int hitent;
					vec3_t imp;
					if (CL_TraceLine(r_refdef.vieworg, org, imp, NULL, &hitent)>=1 || hitent == i)
					{
						best = i;
						bestscore = score;
					}
				}
			}
			if (best)
			{
				e = &ge->edicts[best];
				VectorInterpolate(e->mins, 0.5, e->maxs, org);
				VectorAdd(org, e->s.origin, org);
				if (Matrix4x4_CM_Project(org, screenspace, r_refdef.viewangles, r_refdef.vieworg, r_refdef.fov_x, r_refdef.fov_y))
				{
					char *entstr = va("entity %i {\n\tmodelindex %i\n\torigin \"%f %f %f\"\n}\n", e->s.number, e->s.modelindex, e->s.origin[0], e->s.origin[1], e->s.origin[2]);
					if (entstr)
					{
						vec2_t scale = {8,8};
						int x = screenspace[0]*r_refdef.vrect.width+r_refdef.vrect.x;
						int y = (1-screenspace[1])*r_refdef.vrect.height+r_refdef.vrect.y;
						R_DrawTextField(x, y, vid.width - x, vid.height - y, entstr, CON_WHITEMASK, CPRINT_TALIGN|CPRINT_LALIGN, font_console, scale);
					}
				}
			}
		}
		else
#endif
		if (w && w->progs && w->progs->saveent)
		{
			int best = 0;
			float bestscore = 0, score = 0;
			for (i = 1; i < w->num_edicts; i++)
			{
				e = WEDICT_NUM_PB(w->progs, i);
				if (ED_ISFREE(e))
					continue;
				VectorInterpolate(e->v->mins, 0.5, e->v->maxs, org);
				VectorAdd(org, e->v->origin, org);
				VectorSubtract(org, r_refdef.vieworg, diff);
				if (DotProduct(diff, diff) < 16*16)
					continue;	//ignore stuff too close(like the player themselves)
				VectorNormalize(diff);
				score = DotProduct(diff, vpn);// r_refdef.viewaxis[0]);
				if (score > bestscore)
				{
					int hitent;
					vec3_t imp;
					if (CL_TraceLine(r_refdef.vieworg, org, imp, NULL, &hitent)>=1 || hitent*scale == i)
					{
						best = i;
						bestscore = score;
					}
				}
			}
			if (best)
			{
				e = WEDICT_NUM_PB(w->progs, best);
				VectorInterpolate(e->v->mins, 0.5, e->v->maxs, org);
				VectorAdd(org, e->v->origin, org);
				if (Matrix4x4_CM_Project(org, screenspace, r_refdef.viewangles, r_refdef.vieworg, r_refdef.fov_x, r_refdef.fov_y))
				{
					char asciibuffer[8192];
					const char *entstr;
					size_t buflen;
					int x, y;

					sprintf(asciibuffer, "entity %i ", e->entnum);
					buflen = strlen(asciibuffer);
					entstr = w->progs->saveent(w->progs, asciibuffer, &buflen, sizeof(asciibuffer), (edict_t*)e);	//will save just one entities vars
					if (entstr)
					{
						vec2_t scale = {8,8};
						x = screenspace[0]*r_refdef.vrect.width+r_refdef.vrect.x;
						y = (1-screenspace[1])*r_refdef.vrect.height+r_refdef.vrect.y;
						y += scale[1]*R_DrawTextField(x, y, vid.width - x, vid.height - y, entstr, CON_WHITEMASK, CPRINT_TALIGN|CPRINT_LALIGN, font_console, scale);

#ifdef CSQC_DAT
						{
							extern world_t csqc_world;
							if (w == &csqc_world)
							{
								entstr = CSQC_GetExtraFieldInfo(e, asciibuffer, sizeof(asciibuffer));
								if (entstr)
									y += scale[1]*R_DrawTextField(x, y, vid.width - x, vid.height - y, entstr, CON_WHITEMASK, CPRINT_TALIGN|CPRINT_LALIGN, font_console, scale);
							}
						}
#endif
					}
				}
			}
		}
	}

#ifdef QUAKESTATS
	if (cls.protocol == CP_QUAKE2)
		return;	//FIXME: q2 has its own ent logic, which messes stuff up here.

	if (((!r_refdef.playerview->spectator && !cls.demoplayback) || !scr_autoid.ival) && (!cl.teamplay || !scr_autoid_team.ival))
		return;
	if (cls.state != ca_active || !cl.validsequence || cl.intermissionmode != IM_NONE)
		return;

	if (r_refdef.playerview->cam_state != CAM_FREECAM && r_refdef.playerview->cam_spec_track >= 0)
	{
		ourteam = cl.players[r_refdef.playerview->cam_spec_track].team;
		ourcolour = cl.players[r_refdef.playerview->cam_spec_track].rbottomcolor;
	}
	else
	{
		ourteam = cl.players[r_refdef.playerview->playernum].team;
		ourcolour = cl.players[r_refdef.playerview->playernum].rbottomcolor;
	}

	pmove.skipent = r_refdef.playerview->playernum+1;
	for (i = 0; i < cl.allocated_client_slots; i++)
	{
		if (!*cl.players[i].name)
			continue;	//slot is empty.

		if (!nametagseen[i])
		{
			if (i+1 < cl.maxlerpents && cl.lerpentssequence && cl.lerpents[i+1].sequence == cl.lerpentssequence)
			{
				le = &cl.lerpents[i+1];
				VectorCopy(le->origin, nametagorg[i]);
			}
			else if (cl.lerpplayers[i].sequence == cl.lerpentssequence)
			{
				le = &cl.lerpplayers[i];
				VectorCopy(le->origin, nametagorg[i]);
			}
			else if (cl.players[i].tinfo.time > cl.time)
				VectorCopy(cl.players[i].tinfo.org, nametagorg[i]);
			else
				continue;
		}

		//while cl.lerpplayers exists, it tends to not be configured properly.
		if (i == r_refdef.playerview->playernum)
			continue;	// Don't draw tag for the local player
		if (cl.players[i].spectator)
			continue;
		if (i == Cam_TrackNum(r_refdef.playerview))	//no tag for the player that you're tracking, either.
			continue;

		if (!cl.teamplay || !scr_autoid_team.ival)
			isteam = false;
		else if ((cl.teamfortress && !r_refdef.playerview->spectator) || cls.protocol == CP_NETQUAKE)	//teamfortress should go by their colours instead, because spies. primarily this is to allow enemy spies to appear through walls as well as your own team (note that the qc will also need tinfo stuff for tf, to avoid issues with just checking player names).
			isteam = cl.players[i].rbottomcolor == ourcolour;
		else
			isteam = !strcmp(cl.players[i].team, ourteam);

		if (!isteam)
			if ((!r_refdef.playerview->spectator && !cls.demoplayback) || !scr_autoid.ival)
				continue;	//only show our team when playing, too cheaty otherwise.

		SCR_DrawAutoID(nametagorg[i], &cl.players[i], isteam);
	}
#endif
}

void R2D_PolyBlend (void);
void V_RenderPlayerViews(playerview_t *pv)
{
	int oldnuments;
	int oldstris;
#ifdef SIDEVIEWS
	int viewnum;
#endif
//	cl.simangles[plnum][ROLL] = 0;	// FIXME @@@

	DropPunchAngle (pv);

	Cam_SelfTrack(pv);

	oldnuments = cl_numvisedicts;
	oldstris = cl_numstris;
	CL_LinkViewModel ();

	if (cl.intermissionmode != IM_NONE)
	{	// intermission / finale rendering
		V_CalcIntermissionRefdef (pv);
	}
	else
	{
		V_DriftPitch (pv);
		V_CalcRefdef (pv);
	}
	V_ApplyRefdef();

	R_RenderView ();
	R2D_PolyBlend ();
	R_DrawNameTags();
#ifdef RTLIGHTS
	R_EditLights_DrawInfo();
#endif

	if(cl.intermissionmode == IM_NONE)
		R2D_DrawCrosshair();

	cl_numvisedicts = oldnuments;
	cl_numstris = oldstris;

	r_secondaryview = true;

#ifdef SIDEVIEWS
/*	//adjust main view height to strip off the rearviews at the top
	if (vsecwidth >= 1)
	{
		r_refdef.vrect.y -= vsecheight;
		r_refdef.vrect.height += vsecheight;
	}
*/
	for (viewnum = 0; viewnum < SIDEVIEWS; viewnum++)
	if (sideview[viewnum].scalex.value>0&&sideview[viewnum].scaley.value>0
		&& ((sideview[viewnum].enabled.value && sideview[viewnum].enabled.value != 2) 	//rearview if v2_enabled = 1 and not 2
		|| (sideview[viewnum].enabled.value && pv->stats[STAT_VIEW2]&&viewnum==0)))			//v2 enabled if v2_enabled is non-zero
	{
		vrect_t oldrect;
		vec3_t oldangles;
		vec3_t oldposition;
//		int oldviewent;
		struct entity_s *e;
		float ofx;
		float ofy;

		if (sideview[viewnum].x.value < 0)
			sideview[viewnum].x.value = 0;
		if (sideview[viewnum].y.value < 0)
			sideview[viewnum].y.value = 0;

		if (sideview[viewnum].scalex.value+sideview[viewnum].x.value > 1)
			continue;
		if (sideview[viewnum].scaley.value+sideview[viewnum].y.value > 1)
			continue;

		oldrect = r_refdef.vrect;
		memcpy(oldangles, r_refdef.viewangles, sizeof(vec3_t));
		memcpy(oldposition, r_refdef.vieworg, sizeof(vec3_t));
		ofx = r_refdef.fov_x;
		ofy = r_refdef.fov_y;

		r_refdef.vrect.x += r_refdef.vrect.width*sideview[viewnum].x.value;
		r_refdef.vrect.y += r_refdef.vrect.height*sideview[viewnum].y.value;
		r_refdef.vrect.width *= sideview[viewnum].scalex.value;
		r_refdef.vrect.height *= sideview[viewnum].scaley.value;

		r_refdef.fov_x = 0;
		r_refdef.fov_y = 0;
		V_ApplyAFov(NULL);
#ifdef PEXT_VIEW2
			//secondary view entity.
		e=NULL;
		if (viewnum==0&&pv->stats[STAT_VIEW2])
		{
			e = CL_EntityNum (pv->stats[STAT_VIEW2]);
		}
		if (e)
		{
			memcpy(r_refdef.viewangles, e->angles, sizeof(vec3_t));
			memcpy(r_refdef.vieworg, e->origin, sizeof(vec3_t));
//			cl.viewentity = cl.viewentity2;

			r_refdef.vieworg[0]=r_refdef.vieworg[0];//*s+(1-s)*e->lerporigin[0];
			r_refdef.vieworg[1]=r_refdef.vieworg[1];//*s+(1-s)*e->lerporigin[1];
			r_refdef.vieworg[2]=r_refdef.vieworg[2];//*s+(1-s)*e->lerporigin[2];

			r_refdef.viewangles[0]=e->angles[0];//*s+(1-s)*e->msg_angles[1][0];
			r_refdef.viewangles[1]=e->angles[1];//*s+(1-s)*e->msg_angles[1][1];
			r_refdef.viewangles[2]=e->angles[2];//*s+(1-s)*e->msg_angles[1][2];

			if (e->keynum >= 1 && e->keynum <= cl.allocated_client_slots)
			{
				r_refdef.viewangles[PITCH] *= 3;
				r_refdef.vieworg[2] += pv->statsf[STAT_VIEWHEIGHT];
			}


			V_EditExternalModels(e->keynum, NULL, 0);

			R_RenderView ();
//				r_framecount = old_framecount;
		}
		else
#endif
		{
			//rotate the view, keeping pitch and roll.
			r_refdef.viewangles[YAW] += sideview[viewnum].yaw.value;
			r_refdef.viewangles[ROLL] += sin(sideview[viewnum].yaw.value / 180 * 3.14) * r_refdef.viewangles[PITCH];
			r_refdef.viewangles[PITCH] *= -cos((sideview[viewnum].yaw.value / 180 * 3.14)+3.14);
			if (sideview[viewnum].enabled.value!=2)
			{
				V_EditExternalModels(pv->viewentity, NULL, 0);
				R_RenderView ();
			}
		}

		r_refdef.vrect = oldrect;
		memcpy(r_refdef.viewangles, oldangles, sizeof(vec3_t));
		memcpy(r_refdef.vieworg, oldposition, sizeof(vec3_t));
		r_refdef.fov_x = ofx;
		r_refdef.fov_y = ofy;
	}
#endif
	r_refdef.externalview = false;
}

void V_RenderView (qboolean no2d)
{
	int seatnum;
	int maxseats = cl.splitclients;
	int pl;

	Surf_LessenStains();

//	if (cls.state != ca_active)
//		return;

	if (cl.intermissionmode != IM_NONE)
		maxseats = 1;
	else if (cl_forceseat.ival && cl_splitscreen.ival >= 4)
		maxseats = 1;
	else
		maxseats = max(1, cl.splitclients);

	R_PushDlights ();

	r_secondaryview = 0;
	for (seatnum = 0; seatnum < maxseats; seatnum++)
	{
		pl = (maxseats==1&&cl_forceseat.ival>=1)?(cl_forceseat.ival-1)%cl.splitclients:seatnum;
		V_ClearRefdef(&cl.playerview[pl]);
		if (no2d)
			r_refdef.drawcrosshair = r_refdef.drawsbar = 0;
		if (seatnum)
		{
			//should be enough to just hack a few things.
			V_EditExternalModels(r_refdef.playerview->viewentity, NULL, 0);
		}
		else
		{
			if (r_worldentity.model && r_worldentity.model->loadstate == MLS_LOADED)
			{
				RSpeedMark();

				CL_AllowIndependantSendCmd(false);

				CL_SetSolidEntities ();
				CL_TransitionEntities();
				CL_PredictMove ();

				// build a refresh entity list
				CL_EmitEntities ();

				CL_AllowIndependantSendCmd(true);

				RSpeedEnd(RSPEED_LINKENTITIES);
			}
		}
		if (R2D_Flush)
			R2D_Flush();

		SCR_VRectForPlayer(&r_refdef.grect, seatnum, maxseats);
		V_RenderPlayerViews(r_refdef.playerview);

		if (!vrui.enabled)
		{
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
		}
	}
	if (seatnum > 1)
	{
		int extra = 0;
		for (; ; seatnum++, extra++)
		{
			if (!SCR_VRectForPlayer(&r_refdef.grect, seatnum, maxseats))
				break;

			switch(extra)
			{
#if 0//def QUAKEHUD
			case 0:	//show a mini-console.
				{
					console_t *con = Con_GetMain();
					extern cvar_t gl_conback;
					shader_t *conback;
					if (*gl_conback.string && (conback = R_RegisterPic(gl_conback.string, NULL)) && R_GetShaderSizes(conback, NULL, NULL, true) > 0)
						R2D_Image(r_refdef.grect.x, r_refdef.grect.y, r_refdef.grect.width, r_refdef.grect.height, 0, 0, 1, 1, conback);
					else if ((conback = R_RegisterPic("gfx/conback.lmp", NULL)) && R_GetShaderSizes(conback, NULL, NULL, true) > 0)
						R2D_Image(r_refdef.grect.x, r_refdef.grect.y, r_refdef.grect.width, r_refdef.grect.height, 0, 0, 1, 1, conback);
					else
						R2D_TileClear (r_refdef.grect.x, r_refdef.grect.y, r_refdef.grect.width, r_refdef.grect.height);
					if (!scr_con_target && con)
					{
						int gah;
						Font_BeginString(font_console, 0, 0, &gah, &gah);
						Con_DrawOneConsole(con, con->flags & CONF_KEYFOCUSED, font_console, r_refdef.grect.x+8, r_refdef.grect.y, r_refdef.grect.width-16, r_refdef.grect.height-Font_CharHeight(), 0);
					}
				}
				break;
			case 1:	//show some scores, because we can.
				{	//FIXME: show ALL tracked players.
					int tmp;
					R2D_TileClear (r_refdef.grect.x, r_refdef.grect.y, r_refdef.grect.width, r_refdef.grect.height);
					r_refdef.playerview = &cl.playerview[0];
					tmp = r_refdef.playerview->sb_showscores;
					r_refdef.playerview->sb_showscores = true;
					Sbar_DrawScoreboard (r_refdef.playerview);
					r_refdef.playerview->sb_showscores = tmp;
				}
				break;
			case 2:
				{
					static playerview_t cam_view;
					vec3_t dir;
					int track = cl.playerview[0].cam_spec_track;
					if (track < 0)
						track = cl.playerview[0].playernum;

					if (cam_view.cam_state == CAM_FREECAM || cam_view.cam_spec_track != track)
						cam_view.cam_state = CAM_PENDING;
					cam_view.playernum = -1;//cl.playerview[0].playernum;
					cam_view.cam_spec_track = track;
					cam_view.viewentity = 0;
					cam_view.nolocalplayer = true;
					cam_view.spectator = true;

					Cam_Track(&cam_view, NULL);

					VectorSubtract(cl.playerview[0].simorg, cam_view.cam_desired_position, dir);
					VectorAngles(dir, NULL, cam_view.simangles, false);

					VectorCopy(cam_view.cam_desired_position, cam_view.simorg);

					V_ClearRefdef(&cam_view);
					SCR_VRectForPlayer(&r_refdef.grect, seatnum, maxseats);
					V_EditExternalModels(0, NULL, 0);
					V_RenderPlayerViews(r_refdef.playerview);
				}
				break;
#endif
			default:	//wow, loads. nothing to show though.
				R2D_TileClear (r_refdef.grect.x, r_refdef.grect.y, r_refdef.grect.width, r_refdef.grect.height);
				break;
			}
		}
	}
	r_refdef.playerview = NULL;
}

//============================================================================

/*
=============
V_Init
=============
*/
void V_Init (void)
{
#define VIEWVARS "View variables"
#ifdef SIDEVIEWS
	int i;
#endif
	Cmd_AddCommand ("v_cshift", V_cshift_f);
	Cmd_AddCommand ("bf", V_BonusFlash_f);
	Cmd_AddCommand ("df", V_DarkFlash_f);
	Cmd_AddCommand ("wf", V_WhiteFlash_f);
	Cmd_AddCommand ("centerview", V_CenterView_f);
	Cmd_AddCommandD ("thirdperson", V_SurfThirdPerson_f, "Use Surf's wall-clipped third-person camera.");
	Cmd_AddCommandD ("firstperson", V_SurfFirstPerson_f, "Return to first person with automatic crash views. Set cl_surf_camera 2 to skip crash views.");
	Cvar_Register (&cl_surf_camera, VIEWVARS);
#if defined(CSQC_DAT) || !defined(CLIENTONLY)
	//ftesurf P173: r_showshaders, but printed once per press so it can be logged.
	Cmd_AddCommandD ("shader_here", CL_ShaderHere_f, "shader_here [tag]\nPrints the material under the crosshair as one greppable line, plus its shader body. Bind it with a label -- bind f \"shader_here noise\" -- run with -condebug, and every press lands in qconsole.log.");
	Cmd_AddCommandD ("solid_here", CL_SolidHere_f, "solid_here [tag]\nPrints whether the world geometry under the crosshair blocks a player, and its collision contents. Traces twice -- once hitting anything, once with the player's mask -- so \"there is geometry here but it does not stop you\" is distinguishable from \"there is nothing here\". Answers \"why is this solid\" the way shader_here answers \"what material is this\".");
	Cmd_AddCommandD ("light_here", CL_LightHere_f, "light_here [tag]\nPrints how much baked light the map puts where you look, 0 to 255, and how bright the whole map is. With a tag it also prints the details: lightmap page, lightstyles and the decoded block.");
#endif

	Cvar_Register (&v_centermove, VIEWVARS);
	Cvar_Register (&v_centerspeed, VIEWVARS);

	Cvar_Register (&v_idlescale, VIEWVARS);
	Cvar_Register (&v_iyaw_cycle, VIEWVARS);
	Cvar_Register (&v_iroll_cycle, VIEWVARS);
	Cvar_Register (&v_ipitch_cycle, VIEWVARS);
	Cvar_Register (&v_iyaw_level, VIEWVARS);
	Cvar_Register (&v_iroll_level, VIEWVARS);
	Cvar_Register (&v_ipitch_level, VIEWVARS);

	Cvar_Register (&v_cshift_empty, VIEWVARS);
	Cvar_Register (&v_cshift_water, VIEWVARS);
	Cvar_Register (&v_cshift_slime, VIEWVARS);
	Cvar_Register (&v_cshift_lava, VIEWVARS);

	Cvar_Register (&v_contentblend, VIEWVARS);
	Cvar_Register (&v_damagecshift, VIEWVARS);
	Cvar_Register (&v_quadcshift, VIEWVARS);
	Cvar_Register (&v_suitcshift, VIEWVARS);
	Cvar_Register (&v_ringcshift, VIEWVARS);
	Cvar_Register (&v_pentcshift, VIEWVARS);
	Cvar_Register (&v_gunkick, VIEWVARS);
	Cvar_Register (&v_gunkick_q2, VIEWVARS);

	Cvar_Register (&v_bonusflash, VIEWVARS);

	Cvar_Register (&v_viewheight, VIEWVARS);
	Cvar_Register (&v_depthsortentities, VIEWVARS);

	Cvar_Register (&crosshaircolor, VIEWVARS);
	Cvar_Register (&crosshair, VIEWVARS);
	Cvar_Register (&crosshairsize, VIEWVARS);
	Cvar_Register (&crosshaircorrect, VIEWVARS);
	Cvar_Register (&crosshairimage, VIEWVARS);
	Cvar_Register (&crosshairalpha, VIEWVARS);
	Cvar_Register (&cl_crossx, VIEWVARS);
	Cvar_Register (&cl_crossy, VIEWVARS);
	Cvar_Register (&gl_cshiftpercent, VIEWVARS);
	Cvar_Register (&gl_cshiftenabled, VIEWVARS);
	Cvar_Register (&gl_cshiftborder, VIEWVARS);

	Cvar_Register (&cl_rollspeed, VIEWVARS);
	Cvar_Register (&cl_rollangle, VIEWVARS);
	Cvar_Register (&cl_rollalpha, VIEWVARS);
	Cvar_Register (&cl_bob, VIEWVARS);
	Cvar_Register (&cl_bobcycle, VIEWVARS);
	Cvar_Register (&cl_bobup, VIEWVARS);

	Cvar_Register (&cl_bobmodel, VIEWVARS);
	Cvar_Register (&cl_bobmodel_side, VIEWVARS);
	Cvar_Register (&cl_bobmodel_up, VIEWVARS);
	Cvar_Register (&cl_bobmodel_speed, VIEWVARS);
	Cvar_Register (&v_viewmodel_quake, VIEWVARS);
	Cvar_Register (&v_csgo_viewmodel_fov, VIEWVARS);

	Cvar_Register (&v_kicktime, VIEWVARS);
	Cvar_Register (&v_kickroll, VIEWVARS);
	Cvar_Register (&v_kickpitch, VIEWVARS);

	Cvar_Register (&v_deathtilt, VIEWVARS);
	Cvar_Register (&v_skyroom, VIEWVARS);

#ifdef QUAKESTATS
	Cvar_Register (&scr_autoid, VIEWVARS);
	Cvar_Register (&scr_autoid_team, VIEWVARS);
	Cvar_Register (&scr_autoid_health, VIEWVARS);
	Cvar_Register (&scr_autoid_armour, VIEWVARS);
	Cvar_Register (&scr_autoid_weapon, VIEWVARS);
	Cvar_Register (&scr_autoid_weapon_mask, VIEWVARS);
	Cvar_Register (&scr_autoid_teamcolour, VIEWVARS);
	Cvar_Register (&scr_autoid_enemycolour, VIEWVARS);
#endif

#ifdef SIDEVIEWS
#define SECONDARYVIEWVARS "Secondary view vars"
	for (i = 0; i < SIDEVIEWS; i++)
	{
		Cvar_Register (&sideview[i].enabled, SECONDARYVIEWVARS);
		Cvar_Register (&sideview[i].x, SECONDARYVIEWVARS);
		Cvar_Register (&sideview[i].y, SECONDARYVIEWVARS);
		Cvar_Register (&sideview[i].scalex, SECONDARYVIEWVARS);
		Cvar_Register (&sideview[i].scaley, SECONDARYVIEWVARS);
		Cvar_Register (&sideview[i].yaw, SECONDARYVIEWVARS);
	}
#endif

	Cvar_Register (&ffov, VIEWVARS);
	Cvar_Register (&r_projection, VIEWVARS);

	BuildGammaTable (1.0, 1.0, 1.0, 0.0);	// no gamma yet
	Cvar_Register (&v_gammainverted, VIEWVARS);
	Cvar_Register (&v_gamma, VIEWVARS);
	Cvar_Register (&v_contrast, VIEWVARS);
	Cvar_Register (&v_contrastboost, VIEWVARS);
	Cvar_Register (&v_brightness, VIEWVARS);
	Cvar_Register (&v_shadows, VIEWVARS);

	Cvar_Register (&chase_active, VIEWVARS);
	Cvar_Register (&chase_back, VIEWVARS);
	Cvar_Register (&chase_up, VIEWVARS);
	Cvar_Register (&chase_right, VIEWVARS);

#if defined(_WIN32) && !defined(MINIMAL)
	Cvar_Register (&itburnsitburnsmakeitstop, VIEWVARS);
#endif
}
