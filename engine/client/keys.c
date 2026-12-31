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
#include "quakedef.h"
#ifdef _WIN32
#include "winquake.h"
#endif
#include "shader.h"
/*

key up events are sent even if in console mode

*/
qboolean Editor_Key(int key, int unicode);
void Key_ConsoleInsert(const char *instext);
void Key_EntryInsert(unsigned char **line, int *linepos, const char *instext);
void Key_ClearTyping (void);

unsigned char	*key_lines[CON_EDIT_LINES_MASK+1];
int		key_linepos;
int		shift_down=false;

int		edit_line=0;
int		history_line=0;

unsigned int key_dest_mask;
qboolean key_dest_console;
unsigned int key_dest_absolutemouse;

struct key_cursor_s key_customcursor[kc_max];

int		key_bindmaps[2];
char	*keybindings[K_MAX][KEY_MODIFIERSTATES];
qbyte	bindcmdlevel[K_MAX][KEY_MODIFIERSTATES];	//should be a struct, but not due to 7 bytes wasted per on 64bit machines
qboolean key_fromqc;	/*FTESurf Patch 667: Key_Console is being handed a key by QC (con_input): it pastes nothing*/
qboolean	consolekeys[K_MAX];	// if true, can't be rebound while in console
int		keyshift[K_MAX];		// key to map to if shift held down in console
unsigned int	keydown[K_MAX];	//	bitmask, for each device (to block autorepeat binds per-seat).

#define MAX_INDEVS 8

char *releasecommand[K_MAX][MAX_INDEVS];	//this is the console command to be invoked when the key is released. should free it.
qbyte releasecommandlevel[K_MAX][MAX_INDEVS];	//and this is the cbuf level it is to be run at.
#ifdef CSQC_DAT
static const int weaponkeys[4] = {K_MOUSE1, K_MOUSE2, K_GP_RIGHT_TRIGGER, K_GP_LEFT_TRIGGER};	//attack, attack2: FTESurf Patch 2688 added the triggers
static qboolean weaponmouseheld[4][MAX_INDEVS];
static int Key_WeaponKey(int key)
{
	int i;
	for (i = countof(weaponkeys)-1; i >= 0 && weaponkeys[i] != key; i--)
		;
	return i;
}
qboolean CSQC_WeaponMouse(void);
qboolean CSQC_ConsoleKeyText(void);
#endif

extern cvar_t con_displaypossibilities;
cvar_t con_echochat = CVAR("con_echochat", "0");
extern cvar_t cl_chatmode;
extern cvar_t con_showcompletion;	//nettest: right-arrow-accept must mirror the green hint Con_DrawInput paints, so it reads the same cvar. REQUIRES the de-static in console.c.
cvar_t con_acceptcompletion	= CVARD("con_acceptcompletion", "1", "When the console is showing the green inline completion hint at the end of your input line, RIGHTARROW accepts it (shell autosuggestion style), exactly as if you had pressed Tab. 0 leaves RIGHTARROW as a plain cursor move. Has no effect while con_showcompletion is 0, since there is then nothing on screen to accept.");
//FTESurf Patch 226
cvar_t con_completionenter	= CVARD("con_completionenter", "0", "What ENTER does once you have arrowed onto a row of the completion list.\n0: types the row into the input line, and a second ENTER runs it (default).\n1: runs it outright. TAB then takes over the type-it-in-without-running half, and SHIFT+ENTER still accepts without running at either setting.");
//nettest: PgUp/PgDn page a whole console window. The mouse wheel is deliberately NOT affected.
cvar_t con_pagelines		= CVARD("con_pagelines", "0", "How many lines PgUp/PgDn scroll the console by. 0 = one full console window minus con_pageoverlap. Set to 2 for the old fixed step. Does not affect the mouse wheel.");
cvar_t con_pageoverlap		= CVARD("con_pageoverlap", "2", "Rows of context kept on screen when PgUp/PgDn scroll a full window. One of them is eaten by the ^^^^ backscroll marker row.");
cvar_t in_altenter			= CVARFD("in_altenter", "1", CVAR_ARCHIVE, "ALT+ENTER switches between windowed and borderless fullscreen. 0 off, 1 on.");

static int KeyModifier (unsigned int shift, unsigned int alt, unsigned int ctrl, unsigned int devbit)
{
	int stateset = 0;
	if (shift&devbit)
		stateset |= KEY_MODIFIER_SHIFT;
	if (alt&devbit)
		stateset |= KEY_MODIFIER_ALT;
	if (ctrl&devbit)
		stateset |= KEY_MODIFIER_CTRL;

	return stateset;
}

void Key_GetBindMap(int *bindmaps)
{
	int i;
	for (i = 0; i < countof(key_bindmaps); i++)
	{
		if (key_bindmaps[i])
			bindmaps[i] = (key_bindmaps[i]&~KEY_MODIFIER_ALTBINDMAP) + 1;
		else
			bindmaps[i] = 0;
	}
}

void Key_SetBindMap(int *bindmaps)
{
	int i;
	for (i = 0; i < countof(key_bindmaps); i++)
	{
		if (bindmaps[i] > 0 && bindmaps[i] <= KEY_MODIFIER_ALTBINDMAP)
			key_bindmaps[i] = (bindmaps[i]-1)|KEY_MODIFIER_ALTBINDMAP;
		else
			key_bindmaps[i] = 0;
	}
}

typedef struct
{
	char	*name;
	int		keynum;
} keyname_t;

keyname_t keynames[] =
{
	{"TAB",			K_TAB},
	{"ENTER",		K_ENTER},
	{"RETURN",		K_ENTER},
	{"ESCAPE",		K_ESCAPE},
	{"SPACE",		K_SPACE},
	{"BACKSPACE",	K_BACKSPACE},
	{"UPARROW",		K_UPARROW},
	{"DOWNARROW",	K_DOWNARROW},
	{"LEFTARROW",	K_LEFTARROW},
	{"RIGHTARROW",	K_RIGHTARROW},

	{"LALT",	K_LALT},
	{"RALT",	K_RALT},
	{"LCTRL",	K_LCTRL},
	{"RCTRL",	K_RCTRL},
	{"LSHIFT",	K_LSHIFT},
	{"RSHIFT",	K_RSHIFT},
	{"ALT",		K_ALT},		//depricated name
	{"CTRL",	K_CTRL},	//depricated name
	{"SHIFT",	K_SHIFT},	//depricated name
	
	{"F1",		K_F1},
	{"F2",		K_F2},
	{"F3",		K_F3},
	{"F4",		K_F4},
	{"F5",		K_F5},
	{"F6",		K_F6},
	{"F7",		K_F7},
	{"F8",		K_F8},
	{"F9",		K_F9},
	{"F10",		K_F10},
	{"F11",		K_F11},
	{"F12",		K_F12},

	{"INS",		K_INS},
	{"DEL",		K_DEL},
	{"PGDN",	K_PGDN},
	{"PGUP",	K_PGUP},
	{"HOME",	K_HOME},
	{"END",		K_END},

	
	{"KP_HOME",		K_KP_HOME},
	{"KP_UPARROW",	K_KP_UPARROW},
	{"KP_PGUP",		K_KP_PGUP},
	{"KP_LEFTARROW", K_KP_LEFTARROW},
	{"KP_5",		K_KP_5},
	{"KP_RIGHTARROW", K_KP_RIGHTARROW},
	{"KP_END",		K_KP_END},
	{"KP_DOWNARROW",	K_KP_DOWNARROW},
	{"KP_PGDN",		K_KP_PGDN},
	{"KP_ENTER",	K_KP_ENTER},
	{"KP_INS",		K_KP_INS},
	{"KP_DEL",		K_KP_DEL},
	{"KP_SLASH",	K_KP_SLASH},
	{"KP_MINUS",	K_KP_MINUS},
	{"KP_PLUS",		K_KP_PLUS},
	{"KP_NUMLOCK",	K_KP_NUMLOCK},
	{"KP_STAR",		K_KP_STAR},
	{"KP_MULTIPLY",	K_KP_STAR},
	{"KP_EQUALS",	K_KP_EQUALS},

	//fuhquake compatible.
	{"KP_0",		K_KP_INS},
	{"KP_1",		K_KP_END},
	{"KP_2",		K_KP_DOWNARROW},
	{"KP_3",		K_KP_PGDN},
	{"KP_4",		K_KP_LEFTARROW},
	{"KP_6",		K_KP_RIGHTARROW},
	{"KP_7",		K_KP_HOME},
	{"KP_8",		K_KP_UPARROW},
	{"KP_9",		K_KP_PGUP},
	//dp compat
	{"KP_PERIOD",	K_KP_DEL},
	{"KP_DIVIDE",	K_KP_SLASH},
	{"NUMLOCK",		K_KP_NUMLOCK},



	{"MOUSE1",		K_MOUSE1},
	{"MOUSE2",		K_MOUSE2},
	{"MOUSE3",		K_MOUSE3},
	{"MOUSE4",		K_MOUSE4},
	{"MOUSE5",		K_MOUSE5},
	{"MOUSE6",		K_MOUSE6},
	{"MOUSE7",		K_MOUSE7},
	{"MOUSE8",		K_MOUSE8},
	{"MOUSE9",		K_MOUSE9},
	{"MOUSE10",		K_MOUSE10},
	{"MWHEELUP",	K_MWHEELUP},
	{"MWHEELDOWN",	K_MWHEELDOWN},
	{"MWHEELLEFT",	K_MWHEELLEFT},
	{"MWHEELRIGHT",	K_MWHEELRIGHT},
	{"TOUCH",		K_TOUCH},
	{"TOUCHSLIDE",	K_TOUCHSLIDE},
	{"TOUCHTAP",	K_TOUCHTAP},
	{"TOUCHLONG",	K_TOUCHLONG},

	{"LWIN",	K_LWIN},	//windows name
	{"RWIN",	K_RWIN},	//windows name
	{"WIN",		K_WIN},		//depricated
	{"RCOMMAND",K_RWIN},	//mac name
	{"LCOMMAND",K_LWIN},	//mac name
	{"COMMAND",	K_WIN},		//quakespasm(mac) compat
	{"LMETA",	K_LWIN},	//linux name
	{"RMETA",	K_RWIN},	//linux name
	{"APP",		K_APP},
	{"MENU",	K_APP},
	{"SEARCH",	K_SEARCH},
	{"POWER",	K_POWER},
	{"VOLUP",	K_VOLUP},
	{"VOLDOWN",	K_VOLDOWN},

	{"JOY1",	K_JOY1},
	{"JOY2",	K_JOY2},
	{"JOY3",	K_JOY3},
	{"JOY4",	K_JOY4},
	{"JOY5",	K_JOY5},
	{"JOY6",	K_JOY6},
	{"JOY7",	K_JOY7},
	{"JOY8",	K_JOY8},
	{"JOY9",	K_JOY9},
	{"JOY10",	K_JOY10},
	{"JOY11",	K_JOY11},
	{"JOY12",	K_JOY12},
	{"JOY13",	K_JOY13},
	{"JOY14",	K_JOY14},
	{"JOY15",	K_JOY15},
	{"JOY16",	K_JOY16},
	{"JOY17",	K_JOY17},
	{"JOY18",	K_JOY18},
	{"JOY19",	K_JOY19},
	{"JOY20",	K_JOY20},
	{"JOY21",	K_JOY21},
	{"JOY22",	K_JOY22},
	{"JOY23",	K_JOY23},
	{"JOY24",	K_JOY24},
	{"JOY25",	K_JOY25},
	{"JOY26",	K_JOY26},
	{"JOY27",	K_JOY27},
	{"JOY28",	K_JOY28},
	{"JOY29",	K_JOY29},
	{"JOY30",	K_JOY30},
	{"JOY31",	K_JOY31},
	{"JOY32",	K_JOY32},

	{"AUX1",	K_AUX1},
	{"AUX2",	K_AUX2},
	{"AUX3",	K_AUX3},
	{"AUX4",	K_AUX4},
	{"AUX5",	K_AUX5},
	{"AUX6",	K_AUX6},
	{"AUX7",	K_AUX7},
	{"AUX8",	K_AUX8},
	{"AUX9",	K_AUX9},
	{"AUX10",	K_AUX10},
	{"AUX11",	K_AUX11},
	{"AUX12",	K_AUX12},
	{"AUX13",	K_AUX13},
	{"AUX14",	K_AUX14},
	{"AUX15",	K_AUX15},
	{"AUX16",	K_AUX16},

	{"PAUSE",		K_PAUSE},

	{"PRINTSCREEN",	K_PRINTSCREEN},
	{"CAPSLOCK",	K_CAPSLOCK},
	{"SCROLLLOCK",	K_SCRLCK},

	{"SEMICOLON",	';'},	// because a raw semicolon seperates commands
	{"PLUS",		'+'},	// because "shift++" is inferior to shift+plus
	{"MINUS",		'-'},	// because "shift+-" is inferior to shift+minus

	{"APOSTROPHE",	'\''},	//can mess up string parsing, unfortunately
	{"QUOTES",		'\"'},	//can mess up string parsing, unfortunately
	{"TILDE",		'~'},
	{"BACKQUOTE",	'`'},
	{"BACKSLASH",	'\\'},

	{"GP_A",			K_GP_A},	//note: xbox arrangement, not nintendo arrangement.
	{"GP_B",			K_GP_B},
	{"GP_X",			K_GP_X},
	{"GP_Y",			K_GP_Y},
	{"GP_LSHOULDER",	K_GP_LEFT_SHOULDER},
	{"GP_RSHOULDER",	K_GP_RIGHT_SHOULDER},
	{"GP_LTRIGGER",		K_GP_LEFT_TRIGGER},
	{"GP_RTRIGGER",		K_GP_RIGHT_TRIGGER},
	{"GP_VIEW",			K_GP_VIEW},
	{"GP_MENU",			K_GP_MENU},
	{"GP_LTHUMB",		K_GP_LEFT_STICK},
	{"GP_RTHUMB",		K_GP_RIGHT_STICK},
	{"GP_DPAD_UP",		K_GP_DPAD_UP},
	{"GP_DPAD_DOWN",	K_GP_DPAD_DOWN},
	{"GP_DPAD_LEFT",	K_GP_DPAD_LEFT},
	{"GP_DPAD_RIGHT",	K_GP_DPAD_RIGHT},
	{"GP_GUIDE",		K_GP_GUIDE},
	{"GP_SHARE",		K_GP_MISC1},
	{"GP_PADDLE1",		K_GP_PADDLE1},
	{"GP_PADDLE2",		K_GP_PADDLE2},
	{"GP_PADDLE3",		K_GP_PADDLE3},
	{"GP_PADDLE4",		K_GP_PADDLE4},
	{"GP_TOUCHPAD",		K_GP_TOUCHPAD},
	{"GP_UNKNOWN",		K_GP_UNKNOWN},

	//older xbox names
	{"GP_BACK",			K_GP_BACK},
	{"GP_START",		K_GP_START},
	//names for playstation controllers
	{"GP_CROSS",		K_GP_PS_CROSS},
	{"GP_CIRCLE",		K_GP_PS_CIRCLE},
	{"GP_SQUARE",		K_GP_PS_SQUARE},
	{"GP_TRIANGLE",		K_GP_PS_TRIANGLE},
	{"GP_MIC",			K_GP_MISC1},
	{"GP_SELECT",		K_GP_VIEW},
	{"GP_SHARE",		K_GP_VIEW},
	{"GP_OPTIONS",		K_GP_START},

	//axis->button emulation
	{"GP_LTHUMB_UP",	K_GP_LEFT_THUMB_UP},
	{"GP_LTHUMB_DOWN",	K_GP_LEFT_THUMB_DOWN},
	{"GP_LTHUMB_LEFT",	K_GP_LEFT_THUMB_LEFT},
	{"GP_LTHUMB_RIGHT",	K_GP_LEFT_THUMB_RIGHT},
	{"GP_RTHUMB_UP",	K_GP_RIGHT_THUMB_UP},
	{"GP_RTHUMB_DOWN",	K_GP_RIGHT_THUMB_DOWN},
	{"GP_RTHUMB_LEFT",	K_GP_RIGHT_THUMB_LEFT},
	{"GP_RTHUMB_RIGHT",	K_GP_RIGHT_THUMB_RIGHT},

#ifdef Q2BSPS
	//kingpin compat
	{"ESC",				K_ESCAPE},
	{"B_SPACE",			K_BACKSPACE},
	{"U_ARROW",			K_UPARROW},
	{"D_ARROW",			K_DOWNARROW},
	{"L_ARROW",			K_LEFTARROW},
	{"R_ARROW",			K_RIGHTARROW},
#endif

#ifndef QUAKETC
	//dp compat
	{"X360_DPAD_UP",			K_GP_DPAD_UP},
	{"X360_DPAD_DOWN",			K_GP_DPAD_DOWN},
	{"X360_DPAD_LEFT",			K_GP_DPAD_LEFT},
	{"X360_DPAD_RIGHT",			K_GP_DPAD_RIGHT},
	{"X360_START",				K_GP_START},
	{"X360_BACK",				K_GP_BACK},
	{"X360_LEFT_THUMB",			K_GP_LEFT_STICK},
	{"X360_RIGHT_THUMB",		K_GP_RIGHT_STICK},
	{"X360_LEFT_SHOULDER",		K_GP_LEFT_SHOULDER},
	{"X360_RIGHT_SHOULDER",		K_GP_RIGHT_SHOULDER},
	{"X360_A",					K_GP_A},
	{"X360_B",					K_GP_B},
	{"X360_X",					K_GP_X},
	{"X360_Y",					K_GP_Y},
	{"X360_LEFT_TRIGGER",		K_GP_LEFT_TRIGGER},
	{"X360_RIGHT_TRIGGER",		K_GP_RIGHT_TRIGGER},
	{"X360_LEFT_THUMB_UP",		K_GP_LEFT_THUMB_UP},
	{"X360_LEFT_THUMB_DOWN",	K_GP_LEFT_THUMB_DOWN},
	{"X360_LEFT_THUMB_LEFT",	K_GP_LEFT_THUMB_LEFT},
	{"X360_LEFT_THUMB_RIGHT",	K_GP_LEFT_THUMB_RIGHT},
	{"X360_RIGHT_THUMB_UP",		K_GP_RIGHT_THUMB_UP},
	{"X360_RIGHT_THUMB_DOWN",	K_GP_RIGHT_THUMB_DOWN},
	{"X360_RIGHT_THUMB_LEFT",	K_GP_RIGHT_THUMB_LEFT},
	{"X360_RIGHT_THUMB_RIGHT",	K_GP_RIGHT_THUMB_RIGHT},

	//quakespasm compat
	{"LTHUMB",					K_GP_LEFT_STICK},
	{"RTHUMB",					K_GP_RIGHT_STICK},
	{"LSHOULDER",				K_GP_LEFT_SHOULDER},
	{"RSHOULDER",				K_GP_RIGHT_SHOULDER},
	{"ABUTTON",					K_GP_A},
	{"BBUTTON",					K_GP_B},
	{"XBUTTON",					K_GP_X},
	{"YBUTTON",					K_GP_Y},
	{"LTRIGGER",				K_GP_LEFT_TRIGGER},
	{"RTRIGGER",				K_GP_RIGHT_TRIGGER},
#endif

	/* Steam Controller */
	{"SC_LPADDLE",				K_JOY16},
	{"SC_RPADDLE",				K_JOY17},

	{NULL,			0}
};

#if defined(CSQC_DAT) || defined(MENU_DAT)
int MP_TranslateFTEtoQCCodes(keynum_t code);
void Key_PrintQCDefines(vfsfile_t *f, qboolean defines)
{
	int i, j;
	for (i = 0; keynames[i].name; i++)
	{
		for (j = 0; j < i; j++)
			if (keynames[j].keynum == keynames[i].keynum)
				break;
		if (j == i)
		{
			if (defines)
				VFS_PRINTF(f, "#define K_%s\t%i\n", keynames[i].name, MP_TranslateFTEtoQCCodes(keynames[j].keynum));
			else
				VFS_PRINTF(f, "const float K_%s = %i;\n", keynames[i].name, MP_TranslateFTEtoQCCodes(keynames[j].keynum));
		}
	}
}
#endif

/*
==============================================================================

			LINE TYPING INTO THE CONSOLE

==============================================================================
*/

qboolean Cmd_IsCommand (const char *line)
{
	char	command[128];
	const char	*s;
	int		i;

	s = line;

	for (i=0 ; i<127 ; i++)
		if (s[i] <= ' ' || s[i] == ';')
			break;
		else
			command[i] = s[i];
	command[i] = 0;

	//nettest: an empty token matched EVERY name but could never exact-match, so the old code
	//walked the entire cvar table just to return false.  Short-circuit it.
	if (!*command)
		return false;

	//nettest: was Cmd_CompleteCommand(command, true, false, -1, NULL), which searches the
	//tab-completion list -- and that list hard-drops everything past its 50th match.  With 53
	//"r_shadows*" cvars registered, plain "r_shadows" fell off the end and looked unregistered,
	//so cl_chatmode 2 broadcast "r_shadows 0" to the server as a chat message.  Ask the same
	//question the executor asks instead.  See Cmd_IsKnownName (common/cmd.c).
	return Cmd_IsKnownName(command);
}

#define COLUMNWIDTH 20
#define MINCOLUMNWIDTH 18

int PaddedPrint (char *s, int x)
{
	Con_Printf ("^4%s\t", s);
	x+=strlen(s);

	return x;
}

int con_commandmatch;
extern int con_completionscroll;	//FTESurf Patch 211: first row shown in the dropdown (console.c)
static qboolean con_findmode;		//nettest: Ctrl+F search-in-scrollback is open
static char con_findtext[64];		//nettest: the current find term
void Key_UpdateCompletionDesc(void)
{
	const char *desc;
	cmd_completion_t *c;
	const char *s = key_lines[edit_line];
	if (*s == ' ' || *s == '\t')
		s++;
	if (*s == '\\' || *s == '/')
		s++;
	if (*s == ' ' || *s == '\t')
		s++;

	c = Cmd_Complete(s, true);
	if (!con_commandmatch || con_commandmatch > c->num)
		con_commandmatch = 1;

	if (con_commandmatch <= c->num)
	{
		const char *cmd;
		cvar_t *var;
		if (c->completions[con_commandmatch-1].repl)
			cmd = c->completions[con_commandmatch-1].repl;
		else
			cmd = c->completions[con_commandmatch-1].text;
		desc = c->completions[con_commandmatch-1].desc;
		var = Cvar_FindVar(cmd);
		if (var)
		{	//FTESurf: mirror the dropdown row's current/default value colours.
			const char *def = var->defaultstr ? var->defaultstr : (var->enginevalue ? var->enginevalue : var->string);
			const char *cur = var->latched_string ? var->latched_string : var->string;
			qboolean changed = strcmp(def, cur) != 0;
			char safedef[2048], safecur[2048];

			/*Selecting a password-like cvar must not become a value-disclosure
			  path. This is the same guard used by cvarlist.*/
			if (var->flags & CVAR_NOUNSAFEEXPAND)
			{
				if (desc)
					Con_Footerf(NULL, false, "%s ^9<value hidden>^7\n%s", cmd, localtext(desc));
				else
					Con_Footerf(NULL, false, "%s ^9<value hidden>^7", cmd);
			}
			else if (Cvar_ServerValue(var))
			{	//FTESurf Patch 1641: the value the remote server runs, as the dropdown row shows it.
				Con_EscapeConsoleMarkup(Cvar_ServerValue(var), safecur, sizeof(safecur));
				if (desc)
					Con_Footerf(NULL, false, "%s ^3\"%s\"^7  ^9(on the server)^7\n%s", cmd, safecur, localtext(desc));
				else
					Con_Footerf(NULL, false, "%s ^3\"%s\"^7  ^9(on the server)^7", cmd, safecur);
			}
			else
			{
				Con_EscapeConsoleMarkup(def, safedef, sizeof(safedef));
				Con_EscapeConsoleMarkup(cur, safecur, sizeof(safecur));
				if (changed && desc)
					Con_Footerf(NULL, false, "%s ^3\"%s\"^7  ^9(default \"%s\")^7\n%s", cmd, safecur, safedef, localtext(desc));
				else if (changed)
					Con_Footerf(NULL, false, "%s ^3\"%s\"^7  ^9(default \"%s\")^7", cmd, safecur, safedef);
				else if (desc)
					Con_Footerf(NULL, false, "%s ^9\"%s\" (default)^7\n%s", cmd, safedef, localtext(desc));
				else
					Con_Footerf(NULL, false, "%s ^9\"%s\" (default)^7", cmd, safedef);
			}
		}
		else
		{
			if (desc)
				Con_Footerf(NULL, false, "%s: %s", cmd, localtext(desc));
			else
				Con_Footerf(NULL, false, "");
		}
	}
	else
	{
		Con_Footerf(NULL, false, "");
		if (con_commandmatch)
			con_commandmatch = 1;
	}
}

void CompleteCommand (qboolean force, int direction)
{
	const char	*cmd, *s;
	const char *desc;
	cmd_completion_t *c;
	qboolean had_slash;	//nettest: was a leading / actually typed?

	s = key_lines[edit_line];
	if (!*s)
		return;
	if (*s == ' ' || *s == '\t')
		s++;
	had_slash = (*s == '\\' || *s == '/');	//nettest: don't let tab-complete add a / the user didn't type
	if (had_slash)
		s++;
	if (*s == ' ' || *s == '\t')
		s++;

	//check for singular matches and complete if found
	c = Cmd_Complete(s, true);
	if (c->num == 1 || force)
	{
		desc = NULL;
		if (!force && c->num != 1)
			cmd = c->guessed;
		else if (c->num)
		{
			int idx = max(0, con_commandmatch-1);
			if (c->completions[idx].repl)
				cmd = c->completions[idx].repl;
			else
				cmd = c->completions[idx].text;
		}
		else
			cmd = NULL;
		if (cmd)
		{
			if (strlen(cmd) < strlen(s))
				return;

			//complete to that (maybe partial) cmd.
			Key_ClearTyping();
			if (cl_chatmode.ival && had_slash)	//nettest: only re-insert the / if it was typed
				Key_ConsoleInsert("/");
			Key_ConsoleInsert(cmd);
			s = key_lines[edit_line];
			if (*s == '/')
				s++;

			c = Cmd_Complete(s, true);
			cmd = ((c->num >= 1)?(c->completions[0].repl?c->completions[0].repl:c->completions[0].text):NULL);
			desc = ((c->num >= 1)?c->completions[0].desc:NULL);
			//nettest: don't auto-add a trailing space after a sole-match completion - the "invisible spacer" blocked Left-arrow re-completion (type the space yourself for an argument value).

			if (!con_commandmatch)
				con_commandmatch = 1;

			if (desc)
				Con_Footerf(con_current, false, "%s: %s", cmd, desc);
			else
				Con_Footerf(con_current, false, "");
			return;
		}
	}
	//complete to a partial match.
	cmd = c->guessed;
	/*
	FTESurf Patch 215: a partial completion may never SHORTEN the line.

	The sole-match arm above has carried exactly this test since forever
	("if (strlen(cmd) < strlen(s)) return;") and this arm has not, because with
	PREFIX completion it could not fire: c->guessed is the common prefix of a set
	of strings that all begin with what you typed, so it is never shorter than
	what you typed.

	sv_mapcompletion 1 breaks that invariant, which is the whole point of it --
	`map a` now matches every map with an 'a' anywhere in its name, and the common
	prefix of THAT set collapses to "map ".  Inserting it would delete what you
	typed on a keystroke whose entire job is to add to it.  So the guard moves
	here too, where it is now load-bearing rather than redundant.
	*/
	if (cmd && strlen(cmd) < strlen(s))
		cmd = NULL;
	if (cmd)
	{
		int i = key_lines[edit_line][0] == '/'?1:0;
		if (i != 1 || strcmp(key_lines[edit_line]+i, cmd))
		{	//if successful, use that instead.
			Key_ClearTyping();
			if (cl_chatmode.ival && had_slash)	//nettest: only re-insert the / if it was typed
				Key_ConsoleInsert("/");
			Key_ConsoleInsert(cmd);

			s = key_lines[edit_line];	//readjust to cope with the insertion of a /
			if (*s == '\\' || *s == '/')
				s++;
		}
	}

	con_commandmatch += direction;
	if (con_commandmatch <= 0)
		con_commandmatch += c->num;
	Key_UpdateCompletionDesc();
}

/*
FTESurf: Up/Down and the wheel deliberately move only the dropdown highlight;
they do not rewrite the input line.  The stock ENTER path accepts a highlighted
command name before executing it, but excludes every line containing a space.
That makes argument completions unusable: `map kits`, Down, Enter submits the
literal `map kits` instead of taking the highlighted `map surf_kitsune` row.

Keep ENTER's existing two-step contract -- accept first, execute next -- and
extend it to highlighted argument completions.  Resetting con_commandmatch after
the rewrite is important: the completed line may itself still have matches, and
otherwise each Enter can keep accepting a row instead of ever executing it.

FTESurf Patch 226: also TAB's job now, so `argsonly` chooses which caller this is.

  true   ENTER's first arm.  Declines a line with no whitespace, because that is
         the bare-command-name case and the arm below it in Key_Console has
         handled it since forever -- taking it here would be a second spelling of
         a rule that already exists.
  false  TAB, which has no such second arm and wants the highlighted row whatever
         shape it is.
*/
static qboolean Key_TakeHighlightedRow(qboolean argsonly)
{
	const char *selected, *s;
	cmd_completion_t *c;
	size_t idx;

	if (con_commandmatch <= 0)
		return false;

	s = key_lines[edit_line];
	if (!*s)
		return false;
	if (*s == ' ' || *s == '\t')
		s++;
	if (*s == '\\' || *s == '/')
		s++;
	if (*s == ' ' || *s == '\t')
		s++;

	/*Command names cannot contain whitespace, so none means this is the legacy
	  command-name case handled by the original ENTER path below.*/
	if (argsonly && !strchr(s, ' ') && !strchr(s, '\t'))
		return false;

	c = Cmd_Complete(s, true);
	idx = (size_t)(con_commandmatch - 1);
	if (!c || idx >= c->num)
		return false;

	selected = c->completions[idx].repl ? c->completions[idx].repl : c->completions[idx].text;
	if (!selected || !strcmp(selected, s) || strlen(selected) < strlen(s))
		return false;

	CompleteCommand(true, 0);
	con_commandmatch = 0;
	return true;
}

/*FTESurf Patch 846: the input line becomes completion row `row` (1-based) plus `suffix`.
  No length guard, unlike Key_TakeHighlightedRow: that is for keys that complete what you
  typed, and a click or a cvar's ENTER has picked a row outright. Leaves nothing
  highlighted, so the next ENTER runs the line.*/
static qboolean Key_TypeCompletionRow(int row, const char *suffix)
{
	const char *s = key_lines[edit_line], *pick;
	cmd_completion_t *c;
	qboolean had_slash;
	char line[MAXCMDLINE];

	if (*s == ' ' || *s == '\t')
		s++;
	had_slash = (*s == '\\' || *s == '/');
	if (had_slash)
		s++;
	if (*s == ' ' || *s == '\t')
		s++;
	c = Cmd_Complete(s, true);
	if (!c || row < 1 || (size_t)row > c->num)
		return false;
	pick = c->completions[row-1].repl ? c->completions[row-1].repl : c->completions[row-1].text;
	Q_snprintfz(line, sizeof(line), "%s%s%s", (cl_chatmode.ival && had_slash)?"/":"", pick, suffix);
	Key_ClearTyping();
	Key_ConsoleInsert(line);
	Key_UpdateCompletionDesc();	//the footer, which for a cvar is its value and default
	con_commandmatch = 0;
	return true;
}

//FTESurf Patch 846: is the highlighted row a bare cvar name? Running one only prints it.
static qboolean Key_HighlightIsCvar(void)
{
	const char *s = key_lines[edit_line], *pick;
	cmd_completion_t *c;

	if (con_commandmatch <= 0)
		return false;
	if (*s == ' ' || *s == '\t')
		s++;
	if (*s == '\\' || *s == '/')
		s++;
	if (*s == ' ' || *s == '\t')
		s++;
	if (strchr(s, ' ') || strchr(s, '\t'))
		return false;	//an argument row; `set x` and friends are not ours to second-guess
	c = Cmd_Complete(s, true);
	if (!c || (size_t)con_commandmatch > c->num)
		return false;
	pick = c->completions[con_commandmatch-1].repl ? c->completions[con_commandmatch-1].repl : c->completions[con_commandmatch-1].text;
	return Cvar_FindVar(pick) != NULL;
}

//FTESurf Patch 2885: a command you typed in full does not run in place of another row you highlighted.
static qboolean Key_HighlightIsOther(const char *typed)
{
	cmd_completion_t *c;
	if (!con_completionenter.ival || con_displaypossibilities.ival < 2 || con_commandmatch <= 0)
		return false;
	c = Cmd_Complete(typed, true);
	return (size_t)con_commandmatch <= c->num && Q_strcasecmp(typed, c->completions[con_commandmatch-1].text);
}

/*
FTESurf Patch 213: move the dropdown's highlight, and ONLY the highlight.

Two reports, one function.

  "the arrow keys should cycle through the command display, currently it cycles
   through the console history even if you start typing in a command"

The arrows were gated on `con_commandmatch`, and Patch 211 deliberately leaves
that 0 until you navigate -- which is what keeps ENTER meaning "run my line"
while the list is merely open. So the gate could only ever become true after Tab
or the wheel had already set it, and typing `cl_` and pressing Up gave you
history. The gate is now "is the dropdown actually showing rows", which is what
you can see, and it MIRRORS Con_DrawInput's own condition rather than
approximating it -- same string, same cmdstart, same Cmd_Complete call -- so the
list you navigate cannot be a different list from the one on screen.

Pressing Up first highlights the LAST row and Down the first, which falls out of
the wrap for free and is what a dropdown opening upward should do.

WHY NOT CompleteCommand: its partial-match arm INSERTS c->guessed into the line,
so navigating `cl_sh` past a run of `cl_show*` would silently rewrite what you
typed. That is right for Tab -- it is what Tab IS -- and wrong for a highlight.
Tab's path is untouched.

HISTORY IS NOT LOST, and the rule is one already in the file: history_line ==
edit_line exactly while you are editing the live line rather than browsing a
recalled one. So the first Up/Down can still enter and walk history. Any real
content edit detaches that recalled copy from its history cursor; from then on,
if the edited text has visible matches, Up/Down own the dropdown. Cursor-only
movement does not detach it because it has not changed the recalled command.
*/
static qboolean Key_CompletionNav(console_t *con, int direction)
{
	const char *ctxt;
	cmd_completion_t *c;

	if (!con->commandcompletion || con_findmode)
		return false;
	if (con_displaypossibilities.ival < 2 || !con_displaypossibilities.value)
		return false;	//mode 1 keeps build 26's arrows exactly
	if (history_line != edit_line)
		return false;	//browsing history -- these arrows are history's

	//Con_DrawInput's gate, verbatim
	ctxt = key_lines[edit_line];
	if (!ctxt[0] || (ctxt[0] == '/' && !ctxt[1]))
		return false;
	c = Cmd_Complete(ctxt + (ctxt[0] == '/'), true);
	if (!c || !c->num)
		return false;	//nothing is drawn, so nothing to navigate

	con_commandmatch += direction;
	if (con_commandmatch <= 0)
		con_commandmatch = c->num;
	else if (con_commandmatch > (int)c->num)
		con_commandmatch = 1;
	Key_UpdateCompletionDesc();	//NOTE: reads con_commandmatch, so it is set first
	return true;
}

/*A recalled command is copied into the live edit slot, but history_line keeps
  pointing at its source so subsequent arrows continue browsing history. The
  first content mutation makes that copy a new input line. Keep this transition
  at the mutation primitives so typing, deletion, paste and completion edits all
  agree; chat input uses another pointer and is intentionally ignored.*/
static void Key_ConsoleLineEdited(unsigned char **line)
{
	if (line == &key_lines[edit_line])
		history_line = edit_line;
}

/*
==============================================================================

FTESurf Patch 213: con_selftest.

A config cannot press a key, so the arrow-key change above is exactly the kind of
thing this project would otherwise have to ship saying "nobody has looked at it".
It does not have to: the gate is a pure function of the input line, the mode and
history_line, and every one of those can be set from here. So this drives
Key_CompletionNav directly and pins what it does -- the same instrument pm_selftest
and zone_selftest already are, for the same reason.

What it CANNOT prove, and the report must keep saying so: that pressing the
physical Up key reaches Key_Console at all. What it does prove is that when it
does, the answer is right.

The single most valuable check here is `line unchanged`. The obvious
implementation of this feature calls CompleteCommand, whose partial-match arm
inserts c->guessed -- so navigating a dropdown would silently rewrite what you
typed. That is a real bug that was avoided rather than a hypothetical, and it is
invisible to every other check in the list.
*/
static int con_test_fails;

static void Key_ConCheck (const char *what, int got, int expect)
{
	if (got == expect)
		Con_Printf ("  ^2ok^7   %-38s %6i\n", what, got);
	else
	{
		Con_Printf ("  ^1FAIL^7 %-38s %6i  (expected %i)\n", what, got, expect);
		con_test_fails++;
	}
}

static void Key_ConSetLine (const char *s)
{
	size_t l = strlen(s);
	key_lines[edit_line] = BZ_Realloc(key_lines[edit_line], l+1);
	memcpy(key_lines[edit_line], s, l+1);
	key_linepos = l;
	key_selanchor = -1;	//FTESurf Patch 1642: a new line has no selection
}

/*
FTESurf Patch 215: put text on the console's input line from a config.

The dropdown's two remaining questions -- which side of the input line it is on,
and whether the rows read top-to-bottom -- are things you LOOK at, and up to now
they could only be shipped saying "nobody has looked at it": a config can take a
screenshot but cannot type, and with an empty input line there is no list to
photograph.

This closes that. It is the same argument in_journal_synth already makes -- the
only way to reach a keyboard-driven path from a cfg -- with none of the same risk,
because it forges no evidence: it writes the line you would have typed and the
completion machinery then does exactly what it always does. It sets nothing else,
in particular not con_commandmatch, so ENTER still means "run my line".
*/
static void Key_ConSetLine (const char *s);
static void Key_ConSetText_f (void)
{
	if (Cmd_IsInsecure())
		return;	//FTESurf: the input line is the player's, Enter runs it as typed
	Key_ConSetLine(Cmd_Argc() > 1 ? Cmd_Args() : "");
	Key_UpdateCompletionDesc();
	con_commandmatch = 0;	//Patch 846: after, since that sets row 1 (seen highlighted in p846popup)
}

static void Key_ConSelfTest_f (void)
{
	console_t *con = con_current;
	cvar_t *gs = Cvar_FindVar("con_gripsize");
	cvar_t *mc = Cvar_FindVar("sv_mapcompletion");	//FTESurf Patch 215
	cmd_completion_t *c;
	char saveline[MAXCMDLINE];
	int savematch = con_commandmatch, savehist = history_line, savepos = key_linepos;
	int savemode = con_displaypossibilities.ival, savegrip = gs?gs->ival:8;
	int n;

	con_test_fails = 0;
	if (key_lines[edit_line])
		Q_strncpyz(saveline, key_lines[edit_line], sizeof(saveline));
	else
		*saveline = 0;

	Con_Printf ("^5con_selftest^7  the completion-dropdown arrow gate (Patch 213)\n");

	if (!con || !con->commandcompletion)
	{
		/*FTESurf Patch 215: a SKIP, not a FAIL. The completion machinery is not
		  up before a map is loaded, so a run that reaches here has told us
		  nothing about the code -- and a diagnostic that cries failure when it
		  simply did not run teaches everyone to ignore it. The quakers
		  regression hits this every time by design.*/
		Con_Printf ("  ^3skip^7 no console with commandcompletion yet -- load a map first\n");
		goto done;
	}

	Cvar_SetValue(&con_displaypossibilities, 2);
	history_line = edit_line;	//a line you typed, not one you recalled

	/*"cl_" has many matches in every build of this engine. Take the count from
	  Cmd_Complete itself rather than hardcoding it: the number changes as cvars
	  are added, and a test that pins it would fail for the wrong reason.*/
	Key_ConSetLine("cl_");
	c = Cmd_Complete("cl_", true);
	n = c ? (int)c->num : 0;
	Con_Printf ("  (\"cl_\" has %i matches)\n", n);
	if (n < 2)
	{
		Con_Printf ("  ^1FAIL^7 need >1 match to test wrap -- is cmd.c registered?\n");
		con_test_fails++;
		goto restore;
	}

	con_commandmatch = 0;
	Key_ConCheck("Down from nothing -> first row",
				 Key_CompletionNav(con, 1) ? con_commandmatch : -1, 1);

	con_commandmatch = 0;
	Key_ConCheck("Up from nothing -> LAST row",
				 Key_CompletionNav(con, -1) ? con_commandmatch : -1, n);

	con_commandmatch = n;
	Key_ConCheck("Down off the end wraps to first",
				 Key_CompletionNav(con, 1) ? con_commandmatch : -1, 1);

	con_commandmatch = 1;
	Key_ConCheck("Up off the top wraps to last",
				 Key_CompletionNav(con, -1) ? con_commandmatch : -1, n);

	/*the whole point of not calling CompleteCommand*/
	Key_ConCheck("line unchanged by navigating",
				 strcmp(key_lines[edit_line], "cl_") ? 0 : 1, 1);

	/*every way the gate must DECLINE, so the arrows fall through to history*/
	con_commandmatch = 0;
	Key_ConSetLine("");
	Key_ConCheck("declines on an empty line",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);

	Key_ConSetLine("zzqqnotacommandatall");
	Key_ConCheck("declines when nothing matches",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);

	Key_ConSetLine("/");
	Key_ConCheck("declines on a bare slash",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);

	Key_ConSetLine("cl_");
	history_line = (edit_line + 1) & CON_EDIT_LINES_MASK;
	Key_ConCheck("declines while browsing history",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);

	/*Drive the same insertion primitive used by a printable key. Once recalled
	  text is changed, the next arrow belongs to its newly filtered dropdown.*/
	Key_EntryInsert(&key_lines[edit_line], &key_linepos, "c");
	Key_ConCheck("typing detaches recalled history line",
				 history_line == edit_line ? 1 : 0, 1);
	Key_ConCheck("edited history Down -> first row",
				 Key_CompletionNav(con, 1) ? con_commandmatch : -1, 1);
	con_commandmatch = 0;

	Cvar_SetValue(&con_displaypossibilities, 1);
	Key_ConCheck("declines at con_displaypossibilities 1",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);
	Cvar_SetValue(&con_displaypossibilities, 0);
	Key_ConCheck("declines at con_displaypossibilities 0",
				 Key_CompletionNav(con, 1) ? 1 : 0, 0);
	Cvar_SetValue(&con_displaypossibilities, 2);

	/*and the geometry accessors, which are cheap to pin and are the other half
	  of this patch. The clamp matters: a 0 grip is a window that cannot be
	  resized at all, with nothing on screen to say why.*/
	if (gs)
	{
		Cvar_SetValue(gs, 0);   Key_ConCheck("grip 0 clamps up to 4",     Con_WindowGripSize(), 4);
		Cvar_SetValue(gs, 8);   Key_ConCheck("grip 8 is the stock size",  Con_WindowGripSize(), 8);
		Cvar_SetValue(gs, 16);  Key_ConCheck("grip 16 is twice stock",    Con_WindowGripSize(), 16);
		Cvar_SetValue(gs, 999); Key_ConCheck("grip 999 clamps to 64",     Con_WindowGripSize(), 64);
	}

	/*
	FTESurf Patch 215: lenient map completion.

	This one does not need a keypress at all -- it is a pure function of the
	filesystem and one cvar -- so unlike the arrows it can be MEASURED rather
	than shipped saying nobody has looked at it.

	The test is written against whatever maps are installed rather than against
	a name: it asks for a substring that cannot be a prefix of anything (every
	map here is <gamemode>_<name>), and requires that 0 becomes a nonzero count
	at 1. If a tree has no maps at all it says so instead of failing, because
	an empty maps/ is not this patch being broken.
	*/
	if (mc)
	{
		int savemc = mc->ival, all, pre, sub;
		cmd_completion_t *r;

		/*Cmd_Complete memoises on the partial STRING, so asking the same question
		  either side of the cvar would return the first answer twice and the test
		  would pass for the wrong reason. Cmd_Complete(NULL) drops the cache.*/
		Cvar_SetValue(mc, 0);
		Cmd_Complete(NULL, false);
		r = Cmd_Complete("map ", true);  all = r?(int)r->num + (int)r->extra:0;
		Cmd_Complete(NULL, false);
		r = Cmd_Complete("map _", true); pre = r?(int)r->num:0;
		Cvar_SetValue(mc, 1);
		Cmd_Complete(NULL, false);
		r = Cmd_Complete("map _", true); sub = r?(int)r->num:0;

		Con_Printf ("  (%i map(s) installed; \"_\" matches %i as a prefix, %i as a substring)\n", all, pre, sub);
		if (!all)
			Con_Printf ("  ^3skip^7 no maps installed -- nothing to complete against\n");
		else
		{
			Key_ConCheck("lenient off: \"_\" is a prefix of no map", pre, 0);
			Key_ConCheck("lenient on:  \"_\" matches by substring",  sub > 0 ? 1 : 0, 1);

			/*The guard leniency made necessary, tested through the real Tab path
			  rather than by inspecting c->guessed: against the whole library the
			  common prefix collapses to "map ", which is SHORTER than the line,
			  and without the guard CompleteCommand would insert it and delete
			  what was typed.*/
			Key_ConSetLine("map _");
			CompleteCommand(false, 0);
			Key_ConCheck("Tab does not shorten the typed line",
						 strcmp(key_lines[edit_line], "map _") ? 0 : 1, 1);

			/*Navigation leaves the query untouched; Enter must take the selected
			  full command without executing it until the next Enter.*/
			{
				const char *query = "map kits";

				Cmd_Complete(NULL, false);
				r = Cmd_Complete(query, true);
				if (!r || !r->num)
				{	//portable fallback for installs without the reported kitsune maps
					query = "map _";
					Cmd_Complete(NULL, false);
					r = Cmd_Complete(query, true);
				}
				if (r && r->num)
				{
					char selected[MAXCMDLINE];
					const char *choice = r->completions[0].repl ? r->completions[0].repl : r->completions[0].text;

					Q_strncpyz(selected, choice, sizeof(selected));
					Con_Printf ("  (argument acceptance: \"%s\" -> \"%s\")\n", query, selected);
					Key_ConSetLine(query);
					con_commandmatch = 1;
					Key_ConCheck("Enter accepts highlighted argument row",
								 Key_TakeHighlightedRow(true) && !strcmp(key_lines[edit_line], selected), 1);
					Key_ConCheck("accepted row clears its highlight", con_commandmatch, 0);

					/*
					FTESurf Patch 226. The take is shared by ENTER and TAB and is
					unchanged by con_completionenter -- the cvar decides what the
					CALLER does next, not what the take does -- so the check above
					holds at either setting and this one covers the half TAB adds.

					argsonly FALSE is the whole difference: a bare command name has
					no whitespace, so the ENTER path declines it (its second arm owns
					that case) while TAB, which has no second arm, must take it.
					*/
					Key_ConSetLine(query);
					con_commandmatch = 1;
					Key_ConCheck("Tab takes the same row Enter would",
								 Key_TakeHighlightedRow(false) && !strcmp(key_lines[edit_line], selected), 1);

					Cmd_Complete(NULL, false);
					r = Cmd_Complete("con_completione", true);
					if (r && r->num)
					{
						Key_ConSetLine("con_completione");
						con_commandmatch = 1;
						Key_ConCheck("argsonly declines a bare command name",
									 Key_TakeHighlightedRow(true), 0);
						Key_ConCheck("Tab does not",
									 Key_TakeHighlightedRow(false), 1);
					}
				}
			}
		}
		/*FTESurf Patch 846: the cached map list against the live globs it replaces, as whole
		  sets with no 256 cap ("" is the library), and what a keystroke costs each way. The
		  typing is the prefixes of one name, each a fresh partial for Cmd_Complete's memo.*/
#ifndef CLIENTONLY
		if (all && Cvar_FindVar("sv_mapcompletioncache"))
		{
			int SV_MapCompletionCompare(const char *partial, int *nlive, int *ncached);
			static const char *queries[] = {"", "kits", "surf_n", "_", "b", "2", "zzqq", "surf_a", "surf_s",
				"kz", "bhop_", "ski", "mom", "1", "surf_null", "SURF_N", "*_mom", "surf_?a"};
			static const char *typed = "map surf_null";
			cvar_t *mcc = Cvar_FindVar("sv_mapcompletioncache");
			int savemcc = mcc->ival, q, mode, differ = 0, names = 0, nl, nc, d, lenient;
			double t, ms[3] = {0,0,0}, first = 0;
			char pre[64];
			size_t k, keys = strlen(typed) - 4;

			for (lenient = 0; lenient < 2; lenient++)
			{	//prefix matching (the stock default) and Lex's substring matching
				Cvar_SetValue(mc, lenient);
				for (q = 0; q < countof(queries); q++)
				{
					d = SV_MapCompletionCompare(queries[q], &nl, &nc);
					Con_Printf ("  (map \"%s\", sv_mapcompletion %i: %i live, %i cached, %i differ)\n", queries[q], lenient, nl, nc, d);
					differ += d;
					names += nl;
				}
			}
			Key_ConCheck("map names compared, live (>0 = ran)", names > 0, 1);
			Key_ConCheck("cached names differing from live", differ, 0);

			//live, cached, live again: the second live run shows the first was not a cold disk
			for (mode = 0; mode < 3; mode++)
			{
				Cvar_SetValue(mcc, mode == 1);
				for (k = 0; k < keys; k++)
				{
					Q_strncpyz(pre, typed, min(sizeof(pre), k+6));
					Cmd_Complete(NULL, false);
					t = Sys_DoubleTime();
					Cmd_Complete(pre, true);
					t = Sys_DoubleTime() - t;
					if (mode == 1 && !k)
						first = t;	//the build is in here
					else
						ms[mode] += t;
				}
			}
			Con_Printf ("  map completion per keystroke over \"%s\": live %.2f ms, cached %.3f ms (first key, building the list: %.2f ms), live again %.2f ms\n",
						typed, ms[0]*1000/keys, ms[1]*1000/(keys-1), first*1000, ms[2]*1000/keys);
			Cvar_SetValue(mcc, savemcc);
		}
#endif

		Cvar_SetValue(mc, savemc);
		Cmd_Complete(NULL, false);
	}

	/*FTESurf Patch 2885: letters anywhere in the name. "maxf" starts no name (cl_maxfps, menu_maxfps...).*/
	if ((mc = Cvar_FindVar("con_completionsearch")))
	{
		int savesearch = mc->ival, i, r, last = 0, lost = 0, sorted = 1, starts;
		cmd_completion_t *f;

		Cvar_SetValue(mc, 0);
		Cmd_Complete(NULL, false);
		f = Cmd_Complete("maxf", true);
		Key_ConCheck("search 0: \"maxf\" starts no name", f->num, 0);
		Cmd_Complete(NULL, false);
		f = Cmd_Complete("max", true);
		n = f->num;
		starts = Cmd_Complete("cl_", true)->num;
		Cvar_SetValue(mc, 1);
		Cmd_Complete(NULL, false);
		f = Cmd_Complete("max", true);
		Con_Printf ("  (\"max\": %i names start with it, %i have it anywhere; first \"%s\", last \"%s\")\n", n, (int)f->num, f->completions[0].text, f->completions[f->num-1].text);
		for (i = 0; i < (int)f->num; i++)
		{
			const char *t = f->completions[i].text, *m = Q_strcasestr(t, "max");
			if (!m)
			{
				lost++;
				continue;
			}
			for (r = 3; m; m = Q_strcasestr(m+1, "max"))
				if (m == t)
					r = 0;
				else if (r > 1 && (m[-1] == '_' || m[-1] == '.'))
					r = min(r, (!m[3] || m[3] == '_' || m[3] == '.') ? 1 : 2);
			if (r < last)
				sorted = 0;
			last = r;
		}
		Key_ConCheck("search 1: more names than before", (int)f->num > n, 1);
		Key_ConCheck("... none without the letters", lost, 0);
		Key_ConCheck("... starts with it, whole words, the rest", sorted, 1);
		for (i = r = 0; i < (int)f->num; i++)
			r += !strcmp(f->completions[i].text, "cl_maxfps");
		Key_ConCheck("... cl_maxfps is there once", r, 1);
		f = Cmd_Complete("maxf", true);
		Key_ConCheck("no common prefix to add to the line", f->num > 0 && !f->guessed, 1);
		Key_ConSetLine("maxf");
		con_commandmatch = 0;
		Key_Console(con, K_RIGHTARROW, 0);
		Key_ConCheck("Right adds nothing: no green text", !strcmp(key_lines[edit_line], "maxf"), 1);
		f = Cmd_Complete("cl_", true);
		for (i = 0; i < (int)f->num && !Q_strncasecmp(f->completions[i].text, "cl_", 3); i++)
			;
		Key_ConCheck("a full list keeps all that start with it", i, starts);
		//a command typed in full, another row picked: the pick is what is typed in
		f = Cmd_Complete("map", true);
		Key_ConSetLine("map");
		con_commandmatch = 1;
		Key_ConCheck("Enter on \"map\", its own row: runs it", !strcmp(f->completions[0].text, "map") && !Key_HighlightIsOther("map"), 1);
		con_commandmatch = 2;
		Key_ConCheck("... another row: takes that row", Key_HighlightIsOther("map") ? 1 : 0, 1);
		con_commandmatch = 0;
		Cvar_SetValue(mc, savesearch);
		Cmd_Complete(NULL, false);
	}

	/*FTESurf Patch 846: through Key_Console itself, which is what a key press reaches.*/
	if (con->linebuffered)
	{
		int saveenter = con_completionenter.ival;
		char want[MAXCMDLINE];

		Cvar_SetValue(&con_completionenter, 1);
		history_line = edit_line;

		Cmd_Complete(NULL, false);
		c = Cmd_Complete("cl_", true);
		Q_strncpyz(want, c->completions[0].repl ? c->completions[0].repl : c->completions[0].text, sizeof(want));
		Key_ConSetLine("cl_");
		con_commandmatch = 0;
		Key_Console(con, K_TAB, 0);
		Con_Printf ("  (Tab on \"cl_\" -> \"%s\")\n", key_lines[edit_line]);
		Key_ConCheck("Tab, nothing highlighted: types row 1", !strcmp(key_lines[edit_line], want), 1);

		Key_ConSetLine("con_completione");
		con_commandmatch = 1;
		Key_Console(con, K_ENTER, 0);
		Key_ConCheck("Enter on a cvar row types it + space", !strcmp(key_lines[edit_line], "con_completionenter "), 1);
		Key_ConCheck("... and leaves nothing highlighted", con_commandmatch, 0);

		Key_ConSetLine("cl_");
		Key_ConCheck("` with text typed goes to its bind", Key_Console(con, '`', '`') ? 1 : 0, 0);
		Key_ConCheck("... and types nothing", !strcmp(key_lines[edit_line], "cl_"), 1);
		Key_ConCheck("the same key's ~ still types", Key_Console(con, '`', '~') && !strcmp(key_lines[edit_line], "cl_~"), 1);

		/*The popup's click map, when this console painted one last frame (con_settext and a
		  few frames first). Printed, not checked: it is computed from the same record the
		  click reads, so only a screenshot of that frame can say the rows are where it says.*/
		{
			float px, py, rh;
			int rows = Con_CompletionPopupRows(con, &px, &py, &rh);
			for (n = 0; n < rows; n++)
				Con_Printf ("  (popup row %i, virtual y %.1f: a click takes completion %i)\n", n, py + (n+0.5f)*rh,
							Con_CompletionRowAt(con, px, py + (n+0.5f)*rh));
			if (!rows)
				Con_Printf ("  (no popup painted -- con_settext, a few frames, then con_selftest)\n");
		}
		Cvar_SetValue(&con_completionenter, saveenter);
	}

restore:
	Cvar_SetValue(&con_displaypossibilities, savemode);
	if (gs)
		Cvar_SetValue(gs, savegrip);
	Key_ConSetLine(saveline);
	key_linepos = savepos;
	con_commandmatch = savematch;
	history_line = savehist;
	Con_Footerf(NULL, false, "");

done:
	if (con_test_fails)
		Con_Printf ("^1%i check(s) FAILED^7\n", con_test_fails);
	else
		Con_Printf ("^2all checks passed^7\n");
}

int Con_Navigate(console_t *con, const char *line)
{
	if (con->backshader)
	{
#ifdef HAVE_MEDIA_DECODER
		cin_t *cin = R_ShaderGetCinematic(con->backshader);
		if (cin)
		{
			Media_Send_Command(cin, line);
		}
#endif
	}
	con->linebuffered = NULL;
	return 2;
}

/*FTESurf Patch 2398 (review round 2): where a game review token (wosr1_ + 43 url-safe characters) sits in a typed
  line. 0: none. 1: the line is exactly `ui_review_token <token>` (after an optional / or \, the token optionally
  quoted). 2: anywhere else (a typo, a bare paste, `cmd ...`, chat): such a line is refused, never echoed or kept.*/
static qboolean Con_TokenChar(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_';
}
int Con_ReviewTokenLine(const char *line)
{
	const char *s, *t, *tok = NULL;
	int n, found = 0;
	for (s = line; (s = strstr(s, "wosr1_")); s++)
	{
		for (t = s + 6, n = 0; n < 43 && Con_TokenChar(*t); t++, n++)
			;
		if (n == 43)
		{
			found++;
			tok = s;
		}
	}
	if (!found)
		return 0;
	if (found > 1)
		return 2;
	t = line;
	while (*t == ' ' || *t == '\t')
		t++;
	if (*t == '/' || *t == '\\')
		t++;
	if (Q_strncasecmp(t, "ui_review_token", 15) || (t[15] != ' ' && t[15] != '\t'))
		return 2;
	t += 15;
	while (*t == ' ' || *t == '\t')
		t++;
	n = (*t == '"');
	t += n;
	if (t != tok)
		return 2;
	t += 49;
	if (Con_TokenChar(*t) || (n && *t++ != '"'))
		return 2;
	while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n')
		t++;
	return *t ? 2 : 1;
}

/*FTESurf Patch 2398: a typed line that sets a secret (the ui_review_token command, or a CVAR_NOUNSAFEEXPAND cvar:
  rcon_password, password) runs as a command whatever cl_chatmode says (never as chat), echoes without its value,
  and is not kept in conhistory.txt (a root .txt any VM can read). A second command on the line is refused.*/
static qboolean Con_PrivateCvarLine(const char *line)
{
	char name[128];
	const char *rest;
	cvar_t *v;
	if (*line == '/' || *line == '\\')
		line++;
	rest = COM_ParseOut(line, name, sizeof(name));
	if (rest && (!Q_strcasecmp(name, "set") || !Q_strcasecmp(name, "seta")))
		rest = COM_ParseOut(rest, name, sizeof(name));
	if (rest && !Q_strcasecmp(name, "ui_review_token"))
		v = NULL;
	else
	{
		v = rest ? Cvar_FindVar(name) : NULL;
		if (!v || !(v->flags & CVAR_NOUNSAFEEXPAND))
			return false;
	}
	while (*rest == ' ' || *rest == '\t')
		rest++;
	if (!*rest)
		return false;		//no value: the ordinary line, which shows it hidden
	if (strchr(line, ';') || strchr(line, '\n') || strchr(line, '$'))
		Con_Printf(CON_WARNING "%s: set it on a line of its own (not run, not kept)\n", v ? v->name : name);
	else
	{	//a command (ui_review_token) beats any alias of the same name in Cmd_ExecuteString
		Cbuf_AddText(line, RESTRICT_LOCAL);
		Cbuf_AddText("\n", RESTRICT_LOCAL);
		Con_Printf("^4%s ^9<value hidden>^7\n", v ? v->name : name);
	}
	return true;
}

//lines typed at the main console enter here
int Con_ExecuteLine(console_t *con, const char *line)
{
	qboolean waschat = false;
	char *deutf8 = NULL;
	const char *typed;
	if (com_parseutf8.ival <= 0)
	{
		unsigned int unicode;
		int err;
		int len = 0;
		int maxlen = strlen(line)*6+1;
		deutf8 = malloc(maxlen);
		while(*line)
		{
			unicode = utf8_decode(&err, line, &line);
			len += unicode_encode(deutf8+len, unicode, maxlen-1 - len, true);
		}
		deutf8[len] = 0;
		line = deutf8;
	}

	if (con_commandmatch)
		con_commandmatch=1;
	Con_Footerf(con, false, "");

	for (typed = line; *typed == ' '; typed++)
		;	//line itself keeps its spaces: a leading one means chat, below
	if (Con_ReviewTokenLine(typed) == 2)
	{	//P2398 round 2: never chat, CSQC_ConsoleCommand or the history
		Con_Printf(CON_WARNING "That line holds a game review token: not run, not kept. Type ui_review_token <token> on its own.\n");
		free(deutf8);
		return 2;
	}
	if (Con_PrivateCvarLine(typed))
	{
		free(deutf8);
		return 2;	//P2398: not kept in the history
	}

	if (cls.state >= ca_connected && cl_chatmode.value == 2)
	{
		waschat = true;
		if (keydown[K_CTRL])
			Cbuf_AddText ("say_team ", RESTRICT_LOCAL);
		else if (keydown[K_SHIFT] || *line == ' ')
			Cbuf_AddText ("say ", RESTRICT_LOCAL);
		else
			waschat = false;
	}
	while (*line == ' ')
		line++;
	if (waschat)
		Cbuf_AddText (line, RESTRICT_LOCAL);
	else
	{
		const char *exec = NULL;
		if (line[0] == '\\' || line[0] == '/')
			exec = line+1;	// skip the slash
		else if (cl_chatmode.value == 2 && Cmd_IsCommand(line))
			exec = line;	// valid command
	#ifdef Q2CLIENT
		else if (cls.protocol == CP_QUAKE2)
			exec = line;	// send the command to the server via console, and let the server convert to chat
	#endif
		else if (*line)
		{	// convert to a chat message
			if ((cl_chatmode.value == 1 || ((cls.state >= ca_connected && cl_chatmode.value == 2) && (strncmp(line, "say ", 4)))))
			{
				if (keydown[K_CTRL])
					Cbuf_AddText ("say_team ", RESTRICT_LOCAL);
				else
					Cbuf_AddText ("say ", RESTRICT_LOCAL);
				waschat = true;
				Cbuf_AddText (line, RESTRICT_LOCAL);
			}
			else
				exec = line;	//exec it anyway. let the cbuf give the error message in case its 'INVALID;VALID'
		}

		if (exec)
		{
#ifdef TEXTEDITOR
			if (editormodal)
			{
				char cvarname[128];
				COM_ParseOut(exec, cvarname, sizeof(cvarname));
				if (Cvar_FindVar(cvarname) && !strchr(line, ';') && !strchr(line, '\n'))
				{
					Con_Printf ("]%s\n",line);
					Cmd_ExecuteString(exec, RESTRICT_SERVER);
					free(deutf8);
					return true;
				}

				Con_Footerf(con, false, "Commands cannot be execed while debugging QC");
			}
#endif
			{	/*FTESurf Patch 2290: a single +command typed here is the player's own press, as a key's bind is
				  (key -1: KeyDown reads no key from it). Not for a line QC typed (con_input) or a plugin's Enter.*/
				qboolean IN_SynthKeyDispatch(void);
				if (!key_fromqc && !IN_SynthKeyDispatch())
					CL_DirectPress(exec, -1, RESTRICT_LOCAL);
			}
			Cbuf_AddText (exec, RESTRICT_LOCAL);
		}
	}

	Cbuf_AddText ("\n", RESTRICT_LOCAL);
	if (!waschat || con_echochat.value)
	{
		if (*con->prompt)
			Con_Printf ("%s", con->prompt);
		else
			Con_Printf ("^4");	//FTESurf Patch 1644: no "]" -- the command you typed shows in blue instead
		Con_Printf ("%s\n",line);
	}

//	if (cls.state == ca_disconnected)
//		SCR_UpdateScreen ();	// force an update, because the command
//									// may take some time

	free(deutf8);
	return true;
}

qboolean Key_GetConsoleSelectionBox(console_t *con, int *sx, int *sy, int *ex, int *ey)
{
	*sx = *sy = *ex = *ey = 0;

	if (con->buttonsdown == CB_SCROLL || con->buttonsdown == CB_SCROLL_R)
	{
		float lineheight = Font_CharVHeight(font_console);
		//left-mouse.
		//scroll the console with the mouse. trigger links on release.
		con->displayscroll += (con->mousecursor[1] - con->mousedown[1])/lineheight;
		con->mousedown[1] = con->mousecursor[1];
		while (con->displayscroll > con->display->numlines)
		{
			if (con->display->older)
			{
				con->displayscroll -= con->display->numlines;
				con->display = con->display->older;
			}
			else
			{
				con->displayscroll = con->display->numlines;
				break;
			}
		}
		while (con->displayscroll <= 0)
		{
			if (con->display->newer)
			{
				con->display = con->display->newer;
				con->displayscroll += con->display->numlines;
			}
			else
			{
				con->displayscroll = 0;
				break;
			}
		}
		/*
		while (con->mousecursor[1] - con->mousedown[1] > 8 && con->display->older)
		{
			con->mousedown[1] += 8;
			con->display = con->display->older;
		}
		while (con->mousecursor[1] - con->mousedown[1] < -8 && con->display->newer)
		{
			con->mousedown[1] -= 8;
			con->display = con->display->newer;
		}
*/
		*sx = con->mousecursor[0];
		*sy = con->mousecursor[1];
		*ex = con->mousecursor[0];
		*ey = con->mousecursor[1];
		return true;
	}
	else if (con->buttonsdown == CB_SCROLLBAR)
	{	//nettest: window scrollbar drag - ABSOLUTE: map mouse Y in the track to a scroll position (top=oldest, bottom=newest), so dragging the thumb DOWN scrolls DOWN
		//FTESurf Patch 211: the track is drawn from the title bar's bottom to the
		//window's, so the drag has to map through the SAME two numbers or the thumb
		//lands somewhere other than where you dropped it.
		int top = Con_WindowTitleHeight();
		float trkh = Con_WindowTrackHeight(con);	//Patch 213: the track stops above the bottom grip
		float frac = (trkh > 0) ? (con->mousecursor[1] - top) / trkh : 0;
		int target, n;
		if (frac < 0) frac = 0;
		if (frac > 1) frac = 1;
		target = (int)(frac * con->linecount);
		con->displayscroll = 0;
		con->display = con->oldest;
		for (n = 0; con->display && n < target && con->display->newer; n++)
			con->display = con->display->newer;
		if (!con->display || target >= con->linecount-1)
			con->display = con->current;
		*sx = *sy = *ex = *ey = 0;
		return true;
	}
	else if (con->buttonsdown == CB_INPUTSEL || con->buttonsdown == CB_INPUTUP || con->buttonsdown == CB_INPUTWORD)
	{	//FTESurf Patch 1642: the input line's own drag (console.c finishes it); no log selection
		*sx = *ex = con->mousecursor[0];
		*sy = *ey = con->mousecursor[1];
		return false;
	}
	else if (con->buttonsdown == CB_SELECT || con->buttonsdown == CB_SELECTED || con->buttonsdown == CB_TAPPED)
	{
		//right-mouse
		//select. copy-to-clipboard on release.
		*sx = con->mousedown[0];
		*sy = con->mousedown[1];
		*ex = con->mousecursor[0];
		*ey = con->mousecursor[1];
		return true;
	}
	else
	{
		if (con_curwindow == con && con->buttonsdown)
		{
			float mw, mh, d;
			Con_WindowMinSize(&mw, &mh);
			if (con->buttonsdown == CB_MOVE)
			{	//move window to track the cursor
				if (Con_WindowPlain() && con->wnd_w >= vid.width && con->wnd_h >= vid.height && con->wnd_restore[2] &&
					fabs(con->mousecursor[0]-con->mousedown[0]) + fabs(con->mousecursor[1]-con->mousedown[1]) > 6)
				{	//FTESurf Patch 3001: a full-screen one gets its size back under the mouse
					con->mousedown[0] *= con->wnd_restore[2] / con->wnd_w;
					con->wnd_w = con->wnd_restore[2];
					con->wnd_h = con->wnd_restore[3];
				}
				con->wnd_x += con->mousecursor[0] - con->mousedown[0];
		//		con->mousedown[0] = con->mousecursor[0];
				con->wnd_y += con->mousecursor[1] - con->mousedown[1];
		//		con->mousedown[1] = con->mousecursor[1];
			}
			if (con->buttonsdown & CB_SIZELEFT)
			{
				d = min(con->mousecursor[0] - con->mousedown[0], con->wnd_w - mw);	//FTESurf Patch 3001: stops at its smallest, the other edge stays
				con->wnd_w -= d;
				con->wnd_x += d;
			}
			if (con->buttonsdown & CB_SIZETOP)
			{
				d = min(con->mousecursor[1] - con->mousedown[1], con->wnd_h - mh);
				d = max(d, -con->wnd_y);
				con->wnd_h -= d;
				con->wnd_y += d;
			}
			if (con->buttonsdown & CB_SIZERIGHT)
			{
				d = max(con->mousecursor[0] - con->mousedown[0], mw - con->wnd_w);
				con->wnd_w += d;
				con->mousedown[0] += d;
			}
			if (con->buttonsdown & CB_SIZEBOTTOM)
			{
				d = max(con->mousecursor[1] - con->mousedown[1], mh - con->wnd_h);
				con->wnd_h += d;
				con->mousedown[1] += d;
			}
		}
		else
			con->buttonsdown = CB_NONE;

		*sx = con->mousecursor[0];
		*sy = con->mousecursor[1];
		*ex = con->mousecursor[0];
		*ey = con->mousecursor[1];
		return false;
	}
}

/*insert the given text at the console input line at the current cursor pos*/
void Key_ConsoleInsert(const char *instext)
{
	int i;
	int len, olen;
	char *old;
	key_selanchor = -1;	//FTESurf Patch 1642: text put in from outside the editor ends any selection
	if (!*instext)
		return;
	Key_ConsoleLineEdited(&key_lines[edit_line]);

	old = key_lines[edit_line];
	len = strlen(instext);
	olen = strlen(old);
	key_lines[edit_line] = BZ_Malloc(olen + len + 1);
	memcpy(key_lines[edit_line], old, key_linepos);
	memcpy(key_lines[edit_line]+key_linepos, instext, len);
	memcpy(key_lines[edit_line]+key_linepos+len, old+key_linepos, olen - key_linepos+1);
	Z_Free(old);
	for (i = key_linepos; i < key_linepos+len; i++)
	{
		if (key_lines[edit_line][i] == '\r')
			key_lines[edit_line][i] = ' ';
		else if (key_lines[edit_line][i] == '\n')
			key_lines[edit_line][i] = ';';
	}
	key_linepos += len;
}
void Key_ConsoleReplace(const char *instext)
{
	if (!*instext)
		return;

	key_linepos = 0;
	key_lines[edit_line][key_linepos] = 0;
	key_selanchor = -1;	//FTESurf Patch 1642
	Key_ConsoleInsert(instext);
}

/*
FTESurf P1971: Kick and Ban name the player by number, never by name: a name can
hold anything. A server's own console takes digits as a userid
(SV_GetClientForString); clientkick takes the slot.
*/
static void Key_KickOrBan(unsigned int player, qboolean ban)
{
#ifndef CLIENTONLY
	if (sv.active)
	{
		client_t *svcl = (player < sv.allocated_client_slots) ? &svs.clients[player] : NULL;
		if (!svcl || svcl->state < cs_connected)
			return;
		if (!ban)
			Cbuf_AddText(va("\nclientkick %u\n", player), RESTRICT_LOCAL);
		else if (svcl->userid > 0)	//saved games restore 0
			Cbuf_AddText(va("\nban %i QuickBan\n", svcl->userid), RESTRICT_LOCAL);
		return;
	}
#endif
	if (cls.protocol == CP_NETQUAKE)
	{	//NetQuake's kick reads a bare number as a name: "kick # <n>" is its player number, from 1. It has no ban by number.
		if (!ban)
			Cbuf_AddText(va("\nrcon kick # %u\n", player+1), RESTRICT_LOCAL);
		return;
	}
	if (cl.players[player].userid > 0)
		Cbuf_AddText(va("\nrcon %s %i%s\n", ban?"ban":"kick", cl.players[player].userid, ban?" QuickBan":""), RESTRICT_LOCAL);
}

/*
FTESurf P1970: a link's text can come from a server or from another player (chat,
names, prints), so a link only ever runs its own command, with its text as data.
The footer's actions carry a code that only the footer knows: a link from anywhere
else can't ask for them. A code lasts until the next footer; Kick and Ban use it up.
*/
static struct
{
	char code[33];
	int player;
	int userid;
} key_footer = {"", -1};
static void Key_FooterNewCode(unsigned int player)
{
	qbyte rnd[16];
	int i;
	memset(&key_footer, 0, sizeof(key_footer));
	key_footer.player = -1;
	if (!Sys_RandomBytes(rnd, sizeof(rnd)))
		return;	//no code: the footer's actions do nothing
	for (i = 0; i < sizeof(rnd); i++)
		Q_snprintfz(key_footer.code+i*2, sizeof(key_footer.code)-i*2, "%02x", rnd[i]);
	key_footer.player = player;
	key_footer.userid = cl.players[player].userid;
}
//FTESurf: no footer action outlives the connection it was made on (CL_Disconnect)
void Key_FooterReset(void)
{
	memset(&key_footer, 0, sizeof(key_footer));
	key_footer.player = -1;
}
static qboolean Key_FooterCodeOK(unsigned int player, const char *info)
{
	return *key_footer.code && key_footer.player == player && key_footer.userid == cl.players[player].userid &&
		!strcmp(Info_ValueForKey(info, "code"), key_footer.code);
}
//FTESurf: a link that types into the console's input line (Enter runs it as typed) must be one the engine made (Cmd_LinkTag)
static qboolean Key_LinkTypes(const char *info)
{
	if (*Cmd_LinkCode() && !strcmp(Info_ValueForKey(info, "code"), Cmd_LinkCode()))
		return true;
	Con_Printf("That link asks to type a command, so it does nothing.\n");
	return false;
}
//FTESurf P1970: may a link's text name a file to play, view or list? No system paths (#), and nothing with a scheme or a package (:).
static qboolean Key_LinkGamePath(const char *c)
{
	return Cmd_OutsideTextSafe(c, false) && *c != '#' && !strchr(c, ':');
}

void Key_DefaultLinkClicked(console_t *con, char *text, char *info)
{
	char *c;
	char safename[256];	//FTESurf: a name inside the engine's own link (Con_LinkSafeName)
	/*the engine supports specific default links*/
	/*we don't support everything. a: there's no point. b: unbindall links are evil.*/
	c = Info_ValueForKey(info, "player");
	if (*c)
	{
		unsigned int player = atoi(c);
		int i;
		if (player >= cl.allocated_client_slots || !*cl.players[player].name)
			return;

		c = Info_ValueForKey(info, "action");
		if (*c)
		{
			if (!Key_FooterCodeOK(player, info))
				Con_Printf("That link didn't come from this game's player list, so it does nothing.\n");
			else if (!strcmp(c, "mute"))
			{
				if (!cl.players[player].vignored)
				{
					cl.players[player].vignored = true;
					Con_Printf("^[%s\\player\\%i^] muted\n", Con_LinkSafeName(cl.players[player].name, safename, sizeof(safename)), player);
				}
				else
				{
					cl.players[player].vignored = false;
					Con_Printf("^[%s\\player\\%i^] unmuted\n", Con_LinkSafeName(cl.players[player].name, safename, sizeof(safename)), player);
				}
			}
			else if (!strcmp(c, "ignore"))
			{
				if (!cl.players[player].ignored)
				{
					cl.players[player].ignored = true;
					cl.players[player].vignored = true;
					Con_Printf("^[%s\\player\\%i^] ignored\n", Con_LinkSafeName(cl.players[player].name, safename, sizeof(safename)), player);
				}
				else
				{
					cl.players[player].ignored = false;
					cl.players[player].vignored = false;
					Con_Printf("^[%s\\player\\%i^] unignored\n", Con_LinkSafeName(cl.players[player].name, safename, sizeof(safename)), player);
				}
			}
			else if (!strcmp(c, "spec"))
			{
				Cam_TrackPlayer(0, "spectate", cl.players[player].name);
			}
			else if (!strcmp(c, "kick") || !strcmp(c, "ban"))
			{
				memset(&key_footer, 0, sizeof(key_footer));	//once
				key_footer.player = -1;
				Key_KickOrBan(player, !strcmp(c, "ban"));
			}
			else if (!strcmp(c, "jointeam"))
			{	//the team is the server's text
				if (Cmd_OutsideTextSafe(cl.players[player].team, false))
					Cbuf_AddOutsideArg("cmd setinfo team", cl.players[player].team, false, RESTRICT_LOCAL);
			}
			else if (!strcmp(c, "kill") || !strcmp(c, "disconnect") || !strcmp(c, "noclip") || !strcmp(c, "fly") || !strcmp(c, "god"))
				Cbuf_AddText(va("\ncmd %s\n", c), RESTRICT_LOCAL);	//only these fixed words
			else if (!strcmp(c, "give"))
				Cbuf_AddText("\nimpulse 9\n", RESTRICT_LOCAL);
			return;
		}
		if (!con)
			return;	//can't do footers

		Key_FooterNewCode(player);
		Con_Footerf(con, false, "^m#^m ^[%s\\player\\%i^]: %if %ims", Con_LinkSafeName(cl.players[player].name, safename, sizeof(safename)), player, cl.players[player].frags, cl.players[player].ping);

		for (i = 0; i < cl.splitclients; i++)
		{
			if (cl.playerview[i].playernum == player)
				break;
		}
		if (i == cl.splitclients)
		{
			extern cvar_t rcon_password;
			if (*cl.players[player].ip)
				Con_Footerf(con, true, "\n%s", cl.players[player].ip);

			if (cl.playerview[0].spectator || cls.demoplayback==DPB_MVD)
			{
				//we're spectating, or an mvd
				Con_Footerf(con, true, " ^[Spectate\\player\\%i\\action\\spec\\code\\%s^]", player, key_footer.code);
			}
			else
			{
				//we're playing.
				if (cls.protocol == CP_QUAKEWORLD && strcmp(cl.players[cl.playerview[0].playernum].team, cl.players[player].team) &&
					Cmd_OutsideTextSafe(cl.players[player].team, false) && !strchr(cl.players[player].team, '^'))	//FTESurf P1970: shown in the link
					Con_Footerf(con, true, " ^[[Join Team %s]\\player\\%i\\action\\jointeam\\code\\%s^]", cl.players[player].team, player, key_footer.code);
			}
			Con_Footerf(con, true, " ^[%sgnore\\player\\%i\\action\\ignore\\code\\%s^]", cl.players[player].ignored?"Uni":"I", player, key_footer.code);
	//		if (cl_voip_play.ival)
				Con_Footerf(con, true, " ^[%sute\\player\\%i\\action\\mute\\code\\%s^]", cl.players[player].vignored?"Unm":"M",  player, key_footer.code);

			if (!cls.demoplayback && (*rcon_password.string
#ifndef CLIENTONLY
				|| (sv.state && svs.clients[player].netchan.remote_address.type != NA_LOOPBACK)
#endif
				))
			{
				Con_Footerf(con, true, " ^[Kick\\player\\%i\\action\\kick\\code\\%s^]", player, key_footer.code);
#ifndef CLIENTONLY
				if (sv.active || cls.protocol != CP_NETQUAKE)	//NetQuake has no remote ban by number (Key_KickOrBan)
#else
				if (cls.protocol != CP_NETQUAKE)
#endif
					Con_Footerf(con, true, " ^[Ban\\player\\%i\\action\\ban\\code\\%s^]", player, key_footer.code);
			}
		}
		else
		{
			//hey look! its you!

			if (i || cl.playerview[i].spectator || cls.demoplayback)
			{
				//need join option here or something
			}
			else
			{
				//FTESurf P1970: footer actions with its code, as cmd links from outside don't run
				Con_Footerf(con, true, " ^[Suicide\\player\\%i\\action\\kill\\code\\%s^]", player, key_footer.code);
	#ifndef CLIENTONLY
				if (!sv.state)
					Con_Footerf(con, true, " ^[Disconnect\\player\\%i\\action\\disconnect\\code\\%s^]", player, key_footer.code);
				if (cls.allow_cheats || (sv.state && sv.allocated_client_slots == 1))
	#else
				Con_Footerf(con, true, " ^[Disconnect\\player\\%i\\action\\disconnect\\code\\%s^]", player, key_footer.code);
				if (cls.allow_cheats)
	#endif
				{
					Con_Footerf(con, true, " ^[Noclip\\player\\%i\\action\\noclip\\code\\%s^]", player, key_footer.code);
					Con_Footerf(con, true, " ^[Fly\\player\\%i\\action\\fly\\code\\%s^]", player, key_footer.code);
					Con_Footerf(con, true, " ^[God\\player\\%i\\action\\god\\code\\%s^]", player, key_footer.code);
					Con_Footerf(con, true, " ^[Give\\player\\%i\\action\\give\\code\\%s^]", player, key_footer.code);
				}
			}
		}
		return;
	}
	//FTESurf P1970: from here on the text may be anyone's. Each key runs its one command with the text as its
	//argument (Cbuf_AddOutsideArg refuses quotes, $, ; and control characters), or does nothing.
	c = Info_ValueForKey(info, "menu");
	if (*c)
	{
		Cbuf_AddOutsideArg("menu_cmd conlink", c, false, RESTRICT_LOCAL);
		return;
	}
	c = Info_ValueForKey(info, "connect");
	if (*c)
	{
		Cbuf_AddOutsideArg("connect", c, false, RESTRICT_LOCAL);
		return;
	}
	c = Info_ValueForKey(info, "join");
	if (*c)
	{
		Cbuf_AddOutsideArg("join", c, false, RESTRICT_LOCAL);
		return;
	}
	/*c = Info_ValueForKey(info, "url");
	if (*c && !strchr(c, ';') && !strchr(c, '\n'))
	{
		Cbuf_AddText(va("\nplayfilm %s\n", c), RESTRICT_LOCAL);
		return;
	}*/
	c = Info_ValueForKey(info, "observe");
	if (*c)
	{
		Cbuf_AddOutsideArg("observe", c, false, RESTRICT_LOCAL);
		return;
	}
	c = Info_ValueForKey(info, "qtv");
	if (*c)
	{
		Cbuf_AddOutsideArg("qtvplay", c, false, RESTRICT_LOCAL);
		return;
	}
	c = Info_ValueForKey(info, "demo");
	if (*c)
	{	//game paths only: playdemo also takes web addresses and system paths
		if (Key_LinkGamePath(c))
			Cbuf_AddOutsideArg("playdemo", c, false, RESTRICT_LOCAL);
		return;
	}
#ifndef CLIENTONLY
	c = Info_ValueForKey(info, "map");
	if (*c)
	{	//map package:name downloads a package
		if (Key_LinkGamePath(c))
			Cbuf_AddOutsideArg("map", c, false, RESTRICT_LOCAL);
		return;
	}
#endif
#ifndef NOBUILTINMENUS
	c = Info_ValueForKey(info, "modelviewer");
	if (*c)
	{
		if (Key_LinkGamePath(c))
			Cbuf_AddOutsideArg("modelviewer", c, false, RESTRICT_LOCAL);
		return;
	}
#endif
	c = Info_ValueForKey(info, "type");
	if (*c)
	{
		if (Key_LinkTypes(info))
			Key_ConsoleReplace(c);
		return;
	}
	c = Info_ValueForKey(info, "cmd");
	if (*c)
	{	//any command for the server, as the player: not from text that may be anyone's
		Con_Printf("That link asks to send a command, so it does nothing.\n");
		return;
	}
	c = Info_ValueForKey(info, "say");
	if (*c)
	{
		Cbuf_AddOutsideText("say", c, RESTRICT_LOCAL);
		return;
	}
	c = Info_ValueForKey(info, "echo");
	if (*c)
	{
		Con_Printf("%s\n", c);
		return;
	}
	c = Info_ValueForKey(info, "dir");
	if (*c)
	{
		if (Key_LinkGamePath(c))
		{
			Con_Printf("Contents of %s:\n", c);
			Cbuf_AddOutsideArg("dir", c, false, RESTRICT_LOCAL);
		}
		return;
	}
#ifdef TEXTEDITOR
	c = Info_ValueForKey(info, "edit");
	if (*c)
	{	//file:line
		if (Cmd_OutsideTextSafe(c, false) && *c != '#')
			Cbuf_AddOutsideArg("edit", c, false, RESTRICT_LOCAL);
		return;
	}
#endif
#ifdef SUBSERVERS
	c = Info_ValueForKey(info, "ssv");
	if (*c)
	{	//a node number
		if (strspn(c, "0123456789") == strlen(c) && strlen(c) < 10)
			Cbuf_AddText(va("\nssv %s\n", c), RESTRICT_LOCAL);
		return;
	}
#endif
#ifdef SUPPORT_ICE
	c = Info_ValueForKey(info, "ice");
	if (*c)
	{
		Cbuf_AddOutsideArg("net_ice_show", c, false, RESTRICT_LOCAL);
		return;
	}
#endif
	c = Info_ValueForKey(info, "impulse");
	if (*c)
	{	//a number
		if (strspn(c, "0123456789") == strlen(c) && strlen(c) <= 3)
			Cbuf_AddText(va("\nimpulse %s\n", c), RESTRICT_LOCAL);
		return;
	}
#ifdef HAVE_MEDIA_DECODER
	c = Info_ValueForKey(info, "film");
	if (*c)
	{
		if (Key_LinkGamePath(c))
			Cbuf_AddOutsideArg("playfilm", c, false, RESTRICT_LOCAL);
		return;
	}
#endif
	c = Info_ValueForKey(info, "playaudio");
	if (*c)
	{
		if (Key_LinkGamePath(c))
			S_StartSound(0, 0x7ffffffe, S_PrecacheSound(c), NULL, NULL, 1, ATTN_NONE, 0, 0, CF_NOSPACIALISE);
		return;
	}
	c = Info_ValueForKey(info, "desc");
	if (*c)
	{
		if (con)
			Con_Footerf(con, false, "%s", c);
		return;
	}

	//if there's no info and the text starts with a leading / then insert it as a suggested/completed console command
	//skip any leading colour code.
	if (text[0] == '^' && text[1] >= '0' && text[1] <= '9')
		text+=2;
	if (*text == '/')
	{
		int tlen;
		if (!Key_LinkTypes(info))
			return;
		if (!cl_chatmode.ival)
			text++;	//NQ should generally not bother with the / in commands.
		tlen = info - text;
		Z_Free(key_lines[edit_line]);
		key_lines[edit_line] = BZ_Malloc(tlen + 1);
		memcpy(key_lines[edit_line], text, tlen);
		key_lines[edit_line][tlen] = 0;
		key_linepos = strlen(key_lines[edit_line]);

		Key_UpdateCompletionDesc();
		con_commandmatch = 0;	//FTESurf Patch 846: typed in, nothing highlighted, ENTER runs it
		return;
	}
}

void Key_HandleConsoleLink(console_t *con, char *buffer)
{
	if (!buffer)
		return;
	if (buffer[0] == '^' && buffer[1] == '[')
	{
		//looks like it might be a link!
		char *end = NULL;
		char *info;
		for (info = buffer + 2; *info; )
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
#ifdef CSQC_DAT
				if (con && (con->flags & CONF_FROMCSQC))
				{	//FTESurf: csprogs drove this console, so its links are csprogs' own (pr_menu.c)
					CSQC_ConsoleLink(buffer+2, info);
					break;
				}
#endif
#ifdef PLUGINS	//plugins can use these window things like popup menus.
				if (con && !Plug_ConsoleLink(buffer+2, info, con->name))
#endif
#ifdef CSQC_DAT
				if (!CSQC_ConsoleLink(buffer+2, info))
#endif
				{
					Key_DefaultLinkClicked(con, buffer+2, info);
				}

				break;
			}
			if (end[0] == '^' && end[1] == '^')
				end+=2;
			else
				end++;
		}
	}
}

void Key_ConsoleRelease(console_t *con, int key, unsigned int unicode)
{
	char *buffer;	
	if (key < 0)
		key = 0;

	if (key == K_MOUSE1 && con->buttonsdown == CB_INPUTSEL)
	{	//FTESurf Patch 1642: finished by the next draw, so a click shorter than a frame still lands
		con->buttonsdown = CB_INPUTUP;
		return;
	}
	if ((key == K_TOUCHTAP || key == K_MOUSE1) && con->buttonsdown == CB_SELECT)
	{
		if (fabs(con->mousedown[0] - con->mousecursor[0]) < 5 && fabs(con->mousedown[1] - con->mousecursor[1]) < 5 && realtime < con->mousedowntime + 0.4)
			con->buttonsdown = CB_TAPPED;	//don't leave it selected.
		else
			con->buttonsdown = CB_SELECTED;
		return;
	}
	if ((key == K_TOUCHSLIDE || key == K_MOUSE1) && con->buttonsdown == CB_SCROLL)// || (key == K_MOUSE2 && con->buttonsdown == CB_SCROLL_R))
	{
		con->buttonsdown = CB_NONE;
		if (fabs(con->mousedown[0] - con->mousecursor[0]) < 5 && fabs(con->mousedown[1] - con->mousecursor[1]) < 5)
		{
			buffer = Con_CopyConsole(con, false, false, false);
			Con_Footerf(con, false, "");
			if (!buffer)
				return;
			if (keydown[K_SHIFT] && !(con->flags & CONF_FROMCSQC))	//FTESurf: not a csprogs console's text into the input line
			{
				int len;
				len = strlen(buffer);
				//strip any trailing dots/elipsis
				while (len > 1 && !strcmp(buffer+len-1, "."))
				{
					len-=1;
					buffer[len] = 0;
				}
				//strip any enclosing quotes
				while (*buffer == '\"' && len > 2 && !strcmp(buffer+len-1, "\""))
				{
					len-=2;
					memmove(buffer, buffer+1, len);
					buffer[len] = 0;
				}
				Key_ConsoleInsert(buffer);
			}
			else
				Key_HandleConsoleLink(con, buffer);
			Z_Free(buffer);
		}
		else
			Con_Footerf(con, false, "");
	}
	/*if ((key == K_TOUCHLONG || key == K_MOUSE2) && con->buttonsdown == CB_COPY)
	{
		con->buttonsdown = CB_NONE;
		buffer = Con_CopyConsole(con, true, false, true);	//don't keep markup if we're copying to the clipboard
		if (!buffer)
			return;
		Sys_SaveClipboard(CBT_CLIPBOARD,  buffer);
		Z_Free(buffer);
	}*/
	if (con->buttonsdown == CB_CLOSE)
	{	/*window X (close)

		FTESurf Patch 213: this was the THIRD speller of the X's box and the only
		one Patch 211 missed -- raw wnd_w-16 and 8, from when the title bar was
		8px. The press arms CB_CLOSE over a titleh-wide, titleh-tall box and the
		draw highlights that same box, so at con_textsize 16 the button lit up
		over 22x22 and actually closed over 8x8: about an eighth of itself, with
		the rest looking like a click the window ignored. Exactly the failure the
		accessors exist to prevent, shipped in build 27 because this line is a
		hundred lines away from the two that agreed with each other.

		Spelled here the way the PRESS spells it, not the way the draw does, so
		the arm and the release can never disagree about the same click.*/
		if (key == con->closekey)
		{
			int wtop = Con_WindowTitleHeight();
			// Consume the click before the main console's close callback hides it.
			con->buttonsdown = CB_NONE;
			if (con->mousecursor[0] > con->wnd_w-CON_WNDBORDER-wtop && con->mousecursor[1] < wtop)
			{
				if (con->close && !con->close(con, false))
					return;
				Con_Destroy (con);
				return;
			}
		}
	}
	else if (con->buttonsdown == CB_SELECTED || con->buttonsdown == CB_TAPPED ||
		con->buttonsdown == CB_INPUTSEL || con->buttonsdown == CB_INPUTUP || con->buttonsdown == CB_INPUTWORD)	//FTESurf Patch 1642: a Shift or key release does not end a drag
		;	//will time out in the drawing code.
	else
//	if (con->buttonsdown == CB_MOVE)	//window title(move)
	{
		if ((con->flags & CONF_ISWINDOW) && (con->buttonsdown == CB_MOVE || (con->buttonsdown & CB_SIZEANY)))
			Con_WindowSettled(con);
		con->buttonsdown = CB_NONE;
	}

#ifdef HAVE_MEDIA_DECODER
	if (con->backshader)
	{
		cin_t *cin = R_ShaderGetCinematic(con->backshader);
		if (cin)
			Media_Send_KeyEvent(cin, key, unicode, 1);
	}
#endif
}

static qbyte *emojidata = NULL;
static const qbyte *builtinemojidata =
//		"\x02\x03" ":)"				"\xE2\x98\xBA"

#ifdef QUAKEHUD
	"\x04\x03" ":sg:"			"\xEE\x84\x82"
	"\x05\x03" ":ssg:"			"\xEE\x84\x83"
	"\x04\x03" ":ng:"			"\xEE\x84\x84"
	"\x05\x03" ":sng:"			"\xEE\x84\x85"
	"\x04\x03" ":gl:"			"\xEE\x84\x86"
	"\x04\x03" ":rl:"			"\xEE\x84\x87"
	"\x04\x03" ":lg:"			"\xEE\x84\x88"

	"\x05\x03" ":sg2:"			"\xEE\x84\x92"
	"\x06\x03" ":ssg2:"			"\xEE\x84\x93"
	"\x05\x03" ":ng2:"			"\xEE\x84\x94"
	"\x06\x03" ":sng2:"			"\xEE\x84\x95"
	"\x05\x03" ":gl2:"			"\xEE\x84\x96"
	"\x05\x03" ":rl2:"			"\xEE\x84\x97"
	"\x05\x03" ":lg2:"			"\xEE\x84\x98"

	"\x08\x03" ":shells:"		"\xEE\x84\xA0"
	"\x07\x03" ":nails:"		"\xEE\x84\xA1"
	"\x08\x03" ":rocket:"		"\xEE\x84\xA2"
	"\x07\x03" ":cells:"		"\xEE\x84\xA3"
	"\x04\x03" ":ga:"			"\xEE\x84\xA4"
	"\x04\x03" ":ya:"			"\xEE\x84\xA5"
	"\x04\x03" ":ra:"			"\xEE\x84\xA6"

	"\x06\x03" ":key1:"			"\xEE\x84\xB0"
	"\x06\x03" ":key2:"			"\xEE\x84\xB1"
	"\x06\x03" ":ring:"			"\xEE\x84\xB2"
	"\x06\x03" ":pent:"			"\xEE\x84\xB3"
	"\x06\x03" ":suit:"			"\xEE\x84\xB4"
	"\x06\x03" ":quad:"			"\xEE\x84\xB5"
	"\x08\x03" ":sigil1:"		"\xEE\x84\xB6"
	"\x08\x03" ":sigil2:"		"\xEE\x84\xB7"
	"\x08\x03" ":sigil3:"		"\xEE\x84\xB8"
	"\x08\x03" ":sigil4:"		"\xEE\x84\xB9"

	"\x07\x03" ":face1:"		"\xEE\x85\x80"
	"\x09\x03" ":face_p1:"		"\xEE\x85\x81"
	"\x07\x03" ":face2:"		"\xEE\x85\x82"
	"\x09\x03" ":face_p2:"		"\xEE\x85\x83"
	"\x07\x03" ":face3:"		"\xEE\x85\x84"
	"\x09\x03" ":face_p3:"		"\xEE\x85\x85"
	"\x07\x03" ":face4:"		"\xEE\x85\x86"
	"\x09\x03" ":face_p4:"		"\xEE\x85\x87"
	"\x07\x03" ":face5:"		"\xEE\x85\x88"
	"\x09\x03" ":face_p5:"		"\xEE\x85\x89"
	"\x0c\x03" ":face_invis:"	"\xEE\x85\x8A"
	"\x0d\x03" ":face_invul2:"	"\xEE\x85\x8B"
	"\x0b\x03" ":face_inv2:"	"\xEE\x85\x8C"
	"\x0b\x03" ":face_quad:"	"\xEE\x85\x8D"
#endif
	"";
static void Key_LoadEmojiList(void)
{
	qbyte line[1024];
	vfsfile_t *f;
	char *json = FS_MallocFile("data-by-emoji.json", FS_GAME, NULL);	//https://unpkg.com/unicode-emoji-json/data-by-emoji.json

	emojidata = Z_StrDup(builtinemojidata);
	if (json)
	{
		//eg: {	"utf8":{"slug":"text_for_emoji"}, ... } (there's a few other keys*/
		json_t *root = JSON_Parse(json);
		json_t *def;
		char nam[64];
		for (def = (root?root->child:NULL); def; def = def->sibling)
		{
			int e;
			const char *o;
			utf8_decode(&e, def->name, &o);
			if (*o)
				continue;	//we can only cope with single codepoints.
			if (JSON_GetString(def, "slug", nam+1, sizeof(nam)-2, NULL))
			{
				nam[0] = ':';
				Q_strncatz(nam, ":", sizeof(nam));
				line[0] = strlen(nam);
				line[1] = strlen(def->name);
				strcpy(line+2, nam);
				strcpy(line+2+line[0], def->name);
				Z_StrCat((char**)&emojidata, line);
			}
		}
		JSON_Destroy(root);
		FS_FreeFile(json);
	}

	f = FS_OpenVFS("emoji.lst", "rb", FS_GAME);
	if (f)
	{
		qbyte line[1024];
		char nam[64];
		char rep[64];
		while (VFS_GETS(f, line, sizeof(line)))
		{
			COM_ParseTokenOut(COM_ParseTokenOut(line, NULL, nam, sizeof(nam), NULL), NULL, rep, sizeof(rep), NULL);
			if (!*nam || !*rep)
				continue;	//next line then, I guess.
			line[0] = strlen(nam);
			line[1] = strlen(rep);
			strcpy(line+2, nam);
			strcpy(line+2+line[0], rep);
			Z_StrCat((char**)&emojidata, line);
		}
		VFS_CLOSE(f);
	}
}
void Key_EmojiCompletion_c(int argn, const char *partial, struct xcommandargcompletioncb_s *ctx)
{
	char guess[256];
	char repl[256];
	size_t ofs, len;
	if (*partial != ':')
		return;	//don't show annoying completion crap.
	if (!emojidata)
		Key_LoadEmojiList();
	len = strlen(partial);
	for (ofs = 0; emojidata[ofs]; )
	{
		if (len <= emojidata[ofs+0])
			if (!strncmp(partial, &emojidata[ofs+2], len))
			{
				memcpy(guess, &emojidata[ofs+2], emojidata[ofs+0]);
				guess[emojidata[ofs+0]] = 0;

				memcpy(repl, &emojidata[ofs+2]+emojidata[ofs+0], emojidata[ofs+1]);
				repl[emojidata[ofs+1]] = 0;
				ctx->cb(guess, NULL, NULL, ctx);
			}
		ofs += 2+emojidata[ofs+0]+emojidata[ofs+1];
	}
}

const char *Key_Demoji(char *buffer, size_t buffersize, const char *in)
{
	char *estart = strchr(in, ':');
	size_t ofs;
	char *out = buffer, *outend = buffer+buffersize-1;
	if (!estart)
		return in;

	if (!emojidata)
		Key_LoadEmojiList();

	for(; estart; )
	{
		if (out + (estart-in) >= outend)
			break; //not enough space
		memcpy(out, in, estart-in);
		out += estart-in;
		in = estart;

		for (ofs = 0; emojidata[ofs]; )
		{
			if (!strncmp(in, &emojidata[ofs+2], emojidata[ofs+0]))
				break;	//its this one!
			ofs += 2+emojidata[ofs+0]+emojidata[ofs+1];
		}
		if (emojidata[ofs])
		{
			if (out + emojidata[ofs+1] >= outend)
			{
				in = "";	//no half-emoji
				break;
			}
			in += emojidata[ofs+0];
			memcpy(out, &emojidata[ofs+2]+emojidata[ofs+0], emojidata[ofs+1]);
			out += emojidata[ofs+1];
			estart = strchr(in, ':');
		}
		else
		{
			estart = strchr(in+1, ':');
		}
	}
	while (*in && out < outend)
		*out++ = *in++;
	*out = 0;
	return buffer;
}

//if the referenced (trailing) chevron is doubled up, then it doesn't act as part of any markup and should be ignored for such things.
static qboolean utf_specialchevron(unsigned char *start, unsigned char *chev)
{
	int count = 0;
	while (chev >= start)
	{
		if (*chev-- == '^')
			count++;
		else
			break;
	}
	return count&1;
}
//move the cursor one char to the left. cursor must be within the 'start' string.
static unsigned char *utf_left(unsigned char *start, unsigned char *cursor, qboolean skiplink)
{
	if (cursor == start)
		return cursor;
	if (1)//com_parseutf8.ival>0)
	{
		cursor--;
		while ((*cursor & 0xc0) == 0x80 && cursor > start)
			cursor--;
	}
	else
		cursor--;

	//FIXME: should verify that the ^ isn't doubled.
	if (*cursor == ']' && cursor > start && skiplink && utf_specialchevron(start, cursor-1))
	{
		//just stepped onto a link
		unsigned char *linkstart;
		linkstart = cursor-1;
		while(linkstart >= start)
		{
			//FIXME: should verify that the ^ isn't doubled.
			if (utf_specialchevron(start, linkstart) && linkstart[1] == '[')
				return linkstart;
			linkstart--;
		}
	}

	return cursor;
}

//move the cursor one char to the right.
static unsigned char *utf_right(unsigned char *start, unsigned char *cursor, qboolean skiplink)
{
	//FIXME: should make sure this is not doubled.
	if (utf_specialchevron(start, cursor) && cursor[1] == '[' && skiplink)
	{
		//just stepped over a link
		char *linkend;
		linkend = cursor+2;
		while(*linkend)
		{
			if (utf_specialchevron(start, linkend) && linkend[1] == ']')
				return linkend+2;
			else
				linkend++;
		}
		return linkend;
	}

	if (1)//com_parseutf8.ival>0)
	{
		int skip = 1;
		//figure out the length of the char
		if ((*cursor & 0xc0) == 0x80)
			skip = 1;	//error
		else if ((*cursor & 0xe0) == 0xc0)
			skip = 2;
		else if ((*cursor & 0xf0) == 0xe0)
			skip = 3;
		else if ((*cursor & 0xf1) == 0xf0)
			skip = 4;
		else if ((*cursor & 0xf3) == 0xf1)
			skip = 5;
		else if ((*cursor & 0xf7) == 0xf3)
			skip = 6;
		else if ((*cursor & 0xff) == 0xf7)
			skip = 7;
		else skip = 1;

		while (*cursor && skip)
		{
			cursor++;
			skip--;
		}
	}
	else if (*cursor)
		cursor++;

	return cursor;
}

void Key_EntryInsert(unsigned char **line, int *linepos, const char *instext)
{
	int i;
	int len, olen;
	char *old;

	if (!*instext)
		return;
	Key_ConsoleLineEdited(line);

	old = (*line);
	len = strlen(instext);
	olen = strlen(old);
	*line = BZ_Malloc(olen + len + 1);
	memcpy(*line, old, *linepos);
	memcpy(*line+*linepos, instext, len);
	memcpy(*line+*linepos+len, old+*linepos, olen - *linepos+1);
	Z_Free(old);
	for (i = *linepos; i < *linepos+len; i++)
	{
		if ((*line)[i] == '\r')
			(*line)[i] = ' ';
		else if ((*line)[i] == '\n')
			(*line)[i] = ';';
	}
	*linepos += len;
}

/*
FTESurf Patch 1642: the console's input line edits like a text box.

	"it behaves like a terminal type, however I prefer regular text typing and
	 selection ... I think i'm even missing the | that you know where your typing,
	 and it does the copy on select and weird stuff I don't like."

The line now has a selection: key_selanchor to key_linepos, in bytes. Shift with
the arrows/Home/End extends it (Ctrl for words), Ctrl+A selects the line, the mouse
drags it (console.c). Typing, Backspace, Delete and paste replace it; Ctrl+C and
Ctrl+X copy and cut it. Nothing is copied unless you ask: no copy on select, and
Ctrl+C or Ctrl+X with nothing selected does nothing. Ctrl+<letter> is a shortcut or
nothing, never one of the Quake glyphs it used to type, and Alt no longer types red
text. Only the console line keeps a selection; the engine's chat line (no
highlight is drawn for it) keeps the old whole-line copy and cut.
*/
int		key_selanchor = -1;
double	key_caretmoved;

static int *Key_LineAnchor(int *linepos)
{
	return (linepos == &key_linepos) ? &key_selanchor : NULL;
}

//the selected byte range, or false when there is none (a stale anchor is dropped)
static qboolean Key_LineGetSelection(unsigned char *line, int lineoffset, int *linepos, int *s, int *e)
{
	int *anchor = Key_LineAnchor(linepos);
	int len = strlen((char*)line);
	if (!anchor || *anchor < 0)
		return false;
	if (*anchor < lineoffset || *anchor > len || *linepos > len || (line[*anchor] & 0xc0) == 0x80)
	{	//past the end, or inside a UTF-8 sequence: not a selection this line can have
		*anchor = -1;
		return false;
	}
	if (*anchor == *linepos)
		return false;
	*s = min(*anchor, *linepos);
	*e = max(*anchor, *linepos);
	return true;
}

static qboolean Key_LineDeleteSelection(unsigned char **line, int lineoffset, int *linepos)
{
	int *anchor = Key_LineAnchor(linepos);
	int s, e;
	if (!Key_LineGetSelection(*line, lineoffset, linepos, &s, &e))
	{
		if (anchor)
			*anchor = -1;
		return false;
	}
	memmove((*line)+s, (*line)+e, strlen((char*)(*line)+e)+1);
	*linepos = s;
	*anchor = -1;
	Key_ConsoleLineEdited(line);
	return true;
}

static void Key_LineCopySelection(unsigned char *line, int s, int e)
{
	char *t = Z_Malloc(e-s+1);
	memcpy(t, line+s, e-s);
	t[e-s] = 0;
	Sys_SaveClipboard(CBT_CLIPBOARD, t);
	Z_Free(t);
}

//a click or Ctrl+A on the input line ends any scrollback selection: one selection at a time
static void Key_LineDropConsoleSelection(console_t *con)
{
	if (!con)
		return;
	con->flags &= ~CONF_KEEPSELECTION;
	con->selstartline = con->selendline = NULL;
}

//Ctrl+Backspace / Ctrl+W: the word left of the caret, and the spaces between it and the caret
static void Key_LineDeleteWordLeft(unsigned char **line, int lineoffset, int *linepos, qboolean alt)
{
	int end = *linepos;
	while (*linepos > lineoffset && (*line)[*linepos-1] == ' ')
		*linepos = utf_left((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
	while (*linepos > lineoffset && (*line)[*linepos-1] != ' ')
		*linepos = utf_left((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
	if (end > *linepos)
	{
		memmove((*line)+*linepos, (*line)+end, strlen((char*)(*line)+end)+1);
		Key_ConsoleLineEdited(line);
	}
}

/*
FTESurf Patch 1644: Ctrl+Z / Ctrl+Y on the console's input line.

	"add ctrl+z undo and remove the ] prompt please!"

Key_Console is wrapped (below): it copies the line before every key and, when the
key changed it, pushes the old line, caret and selection onto con_undo -- so every
kind of edit is undoable without each one knowing about it: typing, Backspace,
Delete, cut, Ctrl+U/W, Tab completion, history recall. Typing joins one step until
a space starts a new word or the caret goes somewhere else, as in a text editor. Any
new edit clears the redo stack; a line sent with Enter starts a fresh history. A paste
that lands later (Wayland's clipboard answers asynchronously) records itself.
*/
#define CON_UNDO_MAX 100
typedef struct
{
	char *text;
	int pos, anchor;
} conundo_t;
static conundo_t con_undo[CON_UNDO_MAX], con_redo[CON_UNDO_MAX];
static int con_undo_n, con_redo_n;
static int con_undo_typed = -1;		//caret after the last typed character that joined the newest step; -1: the next edit starts one
static qboolean con_undo_inkey;		//Key_Console is running and records its own edits (a synchronous paste included)

static void Con_UndoPushTo(conundo_t *stack, int *n, const char *text, int pos, int anchor)
{
	if (*n == CON_UNDO_MAX)
	{	//the oldest step goes
		Z_Free(stack[0].text);
		memmove(stack, stack+1, sizeof(*stack)*(CON_UNDO_MAX-1));
		(*n)--;
	}
	stack[*n].text = Z_StrDup(text);
	stack[*n].pos = pos;
	stack[*n].anchor = anchor;
	(*n)++;
}
static void Con_RedoClear(void)
{
	while (con_redo_n)
		Z_Free(con_redo[--con_redo_n].text);
}
static void Con_UndoClear(void)
{
	while (con_undo_n)
		Z_Free(con_undo[--con_undo_n].text);
	Con_RedoClear();
	con_undo_typed = -1;
}
//a new edit replaced `before`
static void Con_UndoRecord(const char *before, int pos, int anchor)
{
	Con_UndoPushTo(con_undo, &con_undo_n, before, pos, anchor);
	Con_RedoClear();
}
//undo (or redo): the top of `from` becomes the line, and the line goes onto `to`
static qboolean Con_UndoStep(conundo_t *from, int *fromn, conundo_t *to, int *ton)
{
	conundo_t u;
	int len;
	if (!*fromn)
		return false;
	u = from[--*fromn];
	Con_UndoPushTo(to, ton, (char*)key_lines[edit_line], key_linepos, key_selanchor);
	len = strlen(u.text);
	key_lines[edit_line] = BZ_Realloc(key_lines[edit_line], len+1);
	memcpy(key_lines[edit_line], u.text, len+1);
	key_linepos = bound(0, u.pos, len);
	key_selanchor = (u.anchor >= 0 && u.anchor <= len && u.anchor != key_linepos) ? u.anchor : -1;
	Z_Free(u.text);
	con_undo_typed = -1;
	con_commandmatch = 0;
	con_completionscroll = 0;
	key_caretmoved = realtime;
	Key_ConsoleLineEdited(&key_lines[edit_line]);
	return true;
}

char *cl_csqcclipboard[2];	//FTESurf: the last text csprogs put on each clipboard (CBT_*, pr_clcmd.c), or NULL
//FTESurf: the same text, line ends and non-ASCII bytes aside (the system clipboard may re-encode both)
static qboolean Key_SameClipText(const char *a, const char *b)
{
	for (;;)
	{
		while (*a == '\r' || (*a & 0x80)) a++;
		while (*b == '\r' || (*b & 0x80)) b++;
		if (*a != *b)
			return false;
		if (!*a)
			return true;
		a++, b++;
	}
}
static void Key_ConsolePaste(void *ctx, const char *utf8)
{
	unsigned char **line = ctx;
	int *linepos = ((line == &chat_buffer)?&chat_bufferpos:&key_linepos);
	if (utf8 && *utf8)
	{	//FTESurf Patch 1642: a paste replaces the selection
		int start;
		qboolean multi = false;
		if (line == &key_lines[edit_line])
		{	/*FTESurf: the console's line runs as typed. Text csprogs put on the clipboard (pr_clcmd.c) isn't
			  pasted there if it holds more than one command, and any paste that does leaves the caret at its
			  start, so its first command is the part in view.*/
			multi = strpbrk(utf8, ";\n\r") != NULL;
			if (multi && ((cl_csqcclipboard[CBT_CLIPBOARD] && Key_SameClipText(utf8, cl_csqcclipboard[CBT_CLIPBOARD])) ||
						  (cl_csqcclipboard[CBT_SELECTION] && Key_SameClipText(utf8, cl_csqcclipboard[CBT_SELECTION]))))
			{
				Con_Printf("The game's scripts put that text on the clipboard and it holds more than one command, so it isn't pasted here.\n");
				return;
			}
		}
		if (line == &key_lines[edit_line] && !con_undo_inkey)
		{	//FTESurf Patch 1644: an asynchronous paste, after its key's own record
			Con_UndoRecord((char*)*line, *linepos, key_selanchor);
			con_undo_typed = -1;
		}
		Key_LineDeleteSelection(line, 0, linepos);
		start = *linepos;
		Key_EntryInsert(line, linepos, utf8);
		if (multi)
			*linepos = start;
		key_caretmoved = realtime;
	}
}
qboolean Key_EntryLine(console_t *con, unsigned char **line, int lineoffset, int *linepos, int key, unsigned int unicode)
{
	qboolean alt = keydown[K_LALT] || keydown[K_RALT];
	qboolean ctrl = keydown[K_LCTRL] || keydown[K_RCTRL];
	qboolean shift = keydown[K_LSHIFT] || keydown[K_RSHIFT];
	char utf8[8];
	int *anchor = Key_LineAnchor(linepos);	//FTESurf Patch 1642: NULL for a line without a selection
	int ss = 0, se = 0;
	qboolean hassel = Key_LineGetSelection(*line, lineoffset, linepos, &ss, &se);

	key_caretmoved = realtime;	//the caret shows solid while you type, and blinks once you stop

	if (key == K_LEFTARROW || key == K_KP_LEFTARROW || key == K_GP_DPAD_LEFT ||
		key == K_RIGHTARROW || key == K_KP_RIGHTARROW || key == K_GP_DPAD_RIGHT ||
		key == K_HOME || key == K_KP_HOME || key == K_END || key == K_KP_END)
	{
		qboolean left = (key == K_LEFTARROW || key == K_KP_LEFTARROW || key == K_GP_DPAD_LEFT);
		qboolean right = (key == K_RIGHTARROW || key == K_KP_RIGHTARROW || key == K_GP_DPAD_RIGHT);
		if (anchor)
		{
			if (shift)
			{	//extend from where the caret is now, or keep extending the selection there is
				if (!hassel)
					*anchor = *linepos;
				Key_LineDropConsoleSelection(con);
			}
			else
			{
				*anchor = -1;
				if (hassel && !ctrl && (left || right))
				{	//an arrow collapses a selection to that end, as every text box does
					*linepos = left ? ss : se;
					return true;
				}
			}
		}

		if (left)
		{
			if (ctrl)
			{
				//ignore whitespace if we're at the end of the word
				while (*linepos > 0 && (*line)[*linepos-1] == ' ')
					*linepos = utf_left((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
				//keep skipping until we find the start of that word
				while (ctrl && *linepos > lineoffset && (*line)[*linepos-1] != ' ')
					*linepos = utf_left((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
			}
			else
				*linepos = utf_left((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
		}
		else if (right)
		{
			if ((*line)[*linepos])
			{
				*linepos = utf_right((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
				if (ctrl)
				{
					//skip over the word
					while ((*line)[*linepos] && (*line)[*linepos] != ' ')
						*linepos = utf_right((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
					//as well as any trailing whitespace
					while ((*line)[*linepos] == ' ')
						*linepos = utf_right((*line)+lineoffset, (*line) + *linepos, !alt) - (*line);
				}
			}
			//nettest: Right arrow at end-of-line is a no-op (was inserting a space)
		}
		else if (key == K_HOME || key == K_KP_HOME)
			*linepos = lineoffset;
		else
			*linepos = strlen(*line);
		return true;
	}

	if (key == K_DEL || key == K_KP_DEL)
	{
		if (Key_LineDeleteSelection(line, lineoffset, linepos))
			return true;
		if (ctrl)
		{	//FTESurf Patch 1642: Ctrl+Delete, the word right of the caret
			int end = *linepos;
			while ((*line)[end] && (*line)[end] != ' ')
				end = utf_right((*line)+lineoffset, (*line) + end, !alt) - (*line);
			while ((*line)[end] == ' ')
				end = utf_right((*line)+lineoffset, (*line) + end, !alt) - (*line);
			if (end > *linepos)
			{
				memmove((*line)+*linepos, (*line)+end, strlen((*line)+end)+1);
				Key_ConsoleLineEdited(line);
			}
		}
		else if ((*line)[*linepos])
		{
			int charlen = utf_right((*line)+lineoffset, (*line) + *linepos, !alt) - ((*line) + *linepos);
			memmove((*line)+*linepos, (*line)+*linepos+charlen, strlen((*line)+*linepos+charlen)+1);
			Key_ConsoleLineEdited(line);
		}
		//FTESurf Patch 1642: Delete at the end of the line does nothing; it used to backspace
		return true;
	}

	if (key == K_BACKSPACE)
	{
		if (Key_LineDeleteSelection(line, lineoffset, linepos))
			;
		else if (ctrl)	//FTESurf Patch 1642: Ctrl+Backspace, the word left of the caret
			Key_LineDeleteWordLeft(line, lineoffset, linepos, alt);
		else if (*linepos > lineoffset)
		{
			int charlen = ((*line)+*linepos) - utf_left((*line)+lineoffset, (*line) + *linepos, !alt);
			memmove((*line)+*linepos-charlen, (*line)+*linepos, strlen((*line)+*linepos)+1);
			*linepos -= charlen;
			Key_ConsoleLineEdited(line);
		}

		if (con_commandmatch)
		{
			Con_Footerf(NULL, false, "");
			con_commandmatch = (**line?1:0);
		}
		return true;
	}

	//FTESurf Patch 1642: Ctrl+A selects the line (it typed a Quake glyph)
	if (anchor && ctrl && !keydown[K_RALT] && (unicode=='a' || unicode=='A' || unicode==1))
	{
		*anchor = lineoffset;
		*linepos = strlen(*line);
		Key_LineDropConsoleSelection(con);
		return true;
	}

	//beware that windows translates ctrl+c and ctrl+v to a control char
	if (((unicode=='C' || unicode=='c' || unicode==3) && ctrl) || (ctrl && key == K_INS))
	{
		if (hassel)
		{	//FTESurf Patch 1642: the input line's selection
			Key_LineCopySelection(*line, ss, se);
			return true;
		}
		if (con && (con->flags & CONF_KEEPSELECTION))
		{	//copy selected text to the system clipboard
			char *buffer = Con_CopyConsole(con, true, false, true);
			if (buffer)
			{
				Sys_SaveClipboard(CBT_CLIPBOARD,  buffer);
				Z_Free(buffer);
			}
			return true;
		}
		//FTESurf Patch 1642: nothing selected copies nothing -- except on a line with no
		//selection to make (the engine chat line), which keeps the whole-line copy.
		if (!anchor)
			Sys_SaveClipboard(CBT_CLIPBOARD, *line);
		return true;
	}

	if (key == K_MOUSE3)	//FTESurf Patch 1642: no middle-click paste; selecting no longer fills that buffer
		return true;
	if (((unicode=='V' || unicode=='v' || unicode==22/*sync*/) && ctrl) || (shift && key == K_INS))
	{	//ctrl+v to paste from the windows-style clipboard.
		if (!key_fromqc)
			Sys_Clipboard_PasteText(CBT_CLIPBOARD, Key_ConsolePaste, line);
		return true;
	}

	if ((unicode=='X' || unicode=='x' || unicode==24/*cancel*/) && ctrl)
	{	//cut - copy-to-clipboard-and-delete
		if (hassel)
		{	//FTESurf Patch 1642: the selection, not the whole line
			Key_LineCopySelection(*line, ss, se);
			Key_LineDeleteSelection(line, lineoffset, linepos);
			return true;
		}
		if (anchor)
			return true;	//nothing selected: nothing to cut
		Sys_SaveClipboard(CBT_CLIPBOARD, *line);
		if ((*line)[lineoffset])
			Key_ConsoleLineEdited(line);
		(*line)[lineoffset] = 0;
		*linepos = strlen(*line);
		return true;
	}
	if ((unicode=='U' || unicode=='u' || unicode==21/*nak*/) && ctrl)
	{	//clear line
		if ((*line)[lineoffset])
			Key_ConsoleLineEdited(line);
		(*line)[lineoffset] = 0;
		*linepos = strlen(*line);
		if (anchor)
			*anchor = -1;
		return true;
	}
	if ((unicode=='W' || unicode=='w' || unicode==23/*etb*/) && ctrl)
	{	//nettest: Ctrl+W - delete the word before the caret (readline-style)
		if (!Key_LineDeleteSelection(line, lineoffset, linepos))
			Key_LineDeleteWordLeft(line, lineoffset, linepos, alt);
		return true;
	}

	/*
	FTESurf Patch 1642: no glyph substitutes. A control code (what Ctrl+<letter>
	arrives as on some platforms) used to type one of the Quake charset's coloured
	brackets, numbers and dots; Ctrl+<letter> as a letter did the same through a
	second table and typed the plain letter for any letter not in it; Alt+<letter>
	typed it in red. None of that is text, and with this game's fonts those glyphs
	draw as boxes or nothing. Ctrl+<key> is now a shortcut or nothing. AltGr (which
	Windows reports as Ctrl+right Alt) still types its characters.
	*/
	if (unicode < ' ')
	{
		//even if we don't print these, we still need to cancel them in the caller.
		if (key == K_LALT || key == K_RALT ||
			key == K_LCTRL || key == K_RCTRL ||
			key == K_LSHIFT || key == K_RSHIFT)
			return true;
		return false;
	}
	if (ctrl && !keydown[K_RALT])
		return true;

	unicode = utf8_encode(utf8, unicode, sizeof(utf8)-1);
	if (unicode)
	{
		utf8[unicode] = 0;
		Key_LineDeleteSelection(line, lineoffset, linepos);	//FTESurf Patch 1642: typing replaces the selection
		Key_EntryInsert(line, linepos, utf8);
		return true;
	}

	return false;
}

//nettest: how far a console scroll key should move, in display rows.
//page==true  -> PgUp/PgDn: one full console window minus a little overlap for context.
//page==false -> mouse wheel / gamepad stick: the classic 2 (8 with ctrl) line step, unchanged.
//The row count is derived from the console's own pixel height rather than cached by the renderer,
//so it needs no draw-path hook.  Font_CharVHeight takes an explicit font, so unlike Font_CharHeight
//it does not depend on whatever font happened to be bound last.  Both wnd_h and vislines are in
//virtual pixels, which is what Font_CharVHeight returns.  The -2 covers the input line and the
//^^^^ backscroll marker; it lands within a row of exact without knowing about the console-tab
//strip, the footer or the tab-completion list.
static int Key_ConsoleScrollStep(console_t *con, qboolean page, qboolean ctrl)
{
	int rows;

	if (!page)
		return ctrl?8:2;	//wheel/stick keep the old feel

	if (con_pagelines.ival > 0)
		rows = con_pagelines.ival;	//con_pagelines 2 == exactly the old behaviour
	else
	{
		float chv = Font_CharVHeight(font_console);
		//FTESurf Patch 213: the fourth speller of the window's text height. The
		//literal 16 was "8px title + 8px bottom border" and has been wrong since
		//Patch 211 made the bar as tall as its font -- PgUp then paged by more
		//lines than were on screen and skipped some. Same box the scissor uses.
		float px = (con->flags & CONF_ISWINDOW)?Con_WindowTrackHeight(con):con->vislines;
		int overlap = con_pageoverlap.ival;
		rows = (chv >= 1 && px > 0)?(int)(px/chv) - 2:24;	//24 = a sane guess if we've never been drawn
		if (overlap < 0)
			overlap = 0;
		rows -= overlap;
	}

	if (ctrl)
		rows *= 2;	//keep the existing sense: ctrl scrolls FASTER. Safe now that both walk loops clamp at the ends of the buffer.
	if (rows < 1)
		rows = 1;
	return rows;
}

/*
====================
Key_Console

Interactive line editing and console scrollback
====================
*/
static qboolean Key_ConsoleKey (console_t *con, int key, unsigned int unicode)
{
	qboolean ctrl = keydown[K_LCTRL] || keydown[K_RCTRL];
	qboolean shift = keydown[K_LSHIFT] || keydown[K_RSHIFT];
	int rkey = key;
	/*FTESurf Patch 1642: only the line editor keeps the input line's selection. Every
	  other key that is handled here (Enter, Tab, history, a click in the log, the find
	  bar) drops it, so a selection can never outlive the text it was made on. The
	  editor gets it back just before Key_EntryLine. Modifiers and scrolling keep it.*/
	int selanchor = key_selanchor;
	if (!(key == K_LSHIFT || key == K_RSHIFT || key == K_LCTRL || key == K_RCTRL || key == K_LALT || key == K_RALT ||
		  key == K_PGUP || key == K_KP_PGUP || key == K_PGDN || key == K_KP_PGDN ||
		  key == K_MWHEELUP || key == K_MWHEELDOWN || key == K_MOUSE2))
	{
		key_selanchor = -1;
		//a key pressed during an input-line drag ends it: the line it was measuring may be about to change
		if (key != K_MOUSE1 && (con->buttonsdown == CB_INPUTSEL || con->buttonsdown == CB_INPUTUP || con->buttonsdown == CB_INPUTWORD))
			con->buttonsdown = CB_NONE;
	}

	//weirdness for the keypad.
	if ((unicode >= '0' && unicode <= '9') || unicode == '.' || key < 0)
		key = 0;

	//nettest: Ctrl+F find-in-scrollback. Ctrl+F opens a "find:" prompt (shown in the footer) and, if
	//already open, jumps to the next older match. While open: typing edits the term + jumps to the
	//newest match, Enter/F3 = next older, Shift+Enter = newer, Backspace edits, Esc closes.
	if ((unicode=='f' || unicode=='F' || unicode==6/*ack*/) && ctrl)
	{	//nettest: Ctrl+F toggles the find bar on/off (once open: Enter/F3 = next older, Shift+Enter = newer, Esc also closes)
		con_findmode = !con_findmode;
		con->flags &= ~CONF_KEEPSELECTION;
		con->selstartline = con->selendline = NULL;
		if (con_findmode)
		{
			con_findtext[0] = 0;
			Con_Footerf(con, false, "find: ");
		}
		else
			Con_Footerf(con, false, "");
		return true;
	}
	if (con_findmode)
	{
		if (rkey == K_ESCAPE)
		{
			con_findmode = false;
			con->flags &= ~CONF_KEEPSELECTION;
			con->selstartline = con->selendline = NULL;
			Con_Footerf(con, false, "");
			return true;
		}
		if (rkey == K_ENTER || rkey == K_KP_ENTER || rkey == K_F3)
		{
			Con_SearchText(con, con_findtext, shift?1:-1);
			Con_Footerf(con, false, "find: %s", con_findtext);
			return true;
		}
		if (rkey == K_BACKSPACE)
		{
			int fl = strlen(con_findtext);
			if (fl) con_findtext[fl-1] = 0;
			con->display = con->current;	//re-search from the bottom
			Con_SearchText(con, con_findtext, -1);
			Con_Footerf(con, false, "find: %s", con_findtext);
			return true;
		}
		if (!ctrl && unicode >= 32 && unicode < 127)
		{
			int fl = strlen(con_findtext);
			if (fl < (int)sizeof(con_findtext)-1) { con_findtext[fl] = unicode; con_findtext[fl+1] = 0; }
			con->display = con->current;	//incremental: jump to the newest match of the new term
			Con_SearchText(con, con_findtext, -1);
			Con_Footerf(con, false, "find: %s", con_findtext);
			return true;
		}
		//other keys (PgUp/wheel/Home etc.) fall through to normal handling
	}
	if ((unicode=='l' || unicode=='L' || unicode==12/*ff*/) && ctrl)
	{	//nettest: Ctrl+L - clear the console scrollback
		Con_ClearCon(con);
		return true;
	}

	if (key == K_TAB && !(con->flags & CONF_ISWINDOW) && ctrl&&shift)
	{	// cycle consoles with ctrl+shift+tab.
		// (ctrl+tab forces tab completion,
		//	shift+tab controls completion cycle,
		//  so it has to be both.)
		Con_CycleConsole();
		return true;
	}
	if (con->redirect)
	{
		if (key == K_TOUCHTAP || key == K_TOUCHSLIDE || key == K_TOUCHLONG || key == K_MOUSE1 || key == K_MOUSE2)
			;
		else if (con->redirect(con, unicode, key))
			return true;
	}

	if (key == K_GP_VIEW || key == K_GP_MENU)
	{
		Key_Dest_Remove(kdm_console);
		Key_Dest_Remove(kdm_cwindows);
		if (!cls.state && !Key_Dest_Has(~kdm_game))
			M_ToggleMenu_f ();
		return true;
	}

	if (key == K_TOUCHTAP || key == K_TOUCHSLIDE || key == K_TOUCHLONG || key == K_MOUSE1 || key == K_MOUSE2)
	{
		int olddown[2] = {con->mousedown[0],con->mousedown[1]};
		/*
		FTESurf Patch 211: the title bar and the scrollbar are no longer 8 pixels,
		so every hit test below reads the same two accessors console.c DRAWS with.
		A mismatch here is the silent kind: the bar paints in one place and answers
		the mouse in another, with nothing in any log to say so.

		wtop falls back to the stock 8 for a NON-window console, because this
		function also handles the main console's tab strip, which is not a window
		and whose 8px row has nothing to do with con_window_titlepad.
		*/
		int wtop = (con->flags & CONF_ISWINDOW) ? Con_WindowTitleHeight() : 8;
		int wsw = Con_WindowScrollWidth();
		int wgr = Con_WindowInset();		//FTESurf Patch 213
		unsigned int edge = (con->flags & CONF_ISWINDOW) ? Con_WindowEdge(con, con->mousecursor[0]+CON_WNDBORDER, con->mousecursor[1]) : 0;	//Patch 3001
		/*FTESurf Patch 846: a click on the completion popup types its row in. The popup
		  hangs below the window, so the bounds test next ate the press: the hover
		  underline was all it ever did.*/
		if ((key == K_MOUSE1 || key == K_TOUCHTAP) && !con_findmode)
		{
			int row = Con_CompletionRowAt(con, mousecursor_x, mousecursor_y);
			if (row > 0)
				Key_TypeCompletionRow(row, "");
			if (row >= 0)
				return true;
		}
		if ((con->flags & CONF_ISWINDOW) && !edge)
			if (con->mousecursor[0] < -CON_WNDBORDER || con->mousecursor[1] < 0 || con->mousecursor[0] > con->wnd_w || con->mousecursor[1] > con->wnd_h)
				return true;
		if (con == con_mouseover)
		{
			con->buttonsdown = CB_NONE;

			if ((con->flags & CONF_ISWINDOW) && !keydown[K_SHIFT])
				Con_SetActive(con);
		}
		con->mousedown[0] = con->mousecursor[0];
		con->mousedown[1] = con->mousecursor[1];
		if (con_mouseover && edge)
			con->buttonsdown = edge;
		else if (con_mouseover && con->mousedown[1] < wtop)//(8.0*vid.height)/vid.pixelheight)
		{
			if ((key == K_MOUSE2||key==K_TOUCHLONG) && !(con->flags & CONF_ISWINDOW))
			{
				if (con->close && !con->close(con, false))
					return true;
				Con_Destroy (con);
			}
			else
			{
				Con_SetActive(con);
				//FTESurf Patch 211: the X is drawn wtop wide at the bar's right end
				if (con->flags & CONF_ISWINDOW)
				{
					con->buttonsdown = (con->mousedown[0] > con->wnd_w-CON_WNDBORDER-wtop)?CB_CLOSE:CB_MOVE;
					if (con->buttonsdown == CB_CLOSE)
						con->closekey = key;
					else if (Con_WindowPlain())
					{	//FTESurf Patch 3001: a double-click fills the screen, as on a desktop
						if (realtime < con->mousedowntime + 0.4 && fabs(con->mousecursor[0]-olddown[0]) <= 3 && fabs(con->mousecursor[1]-olddown[1]) <= 3)
						{
							con->buttonsdown = CB_NONE;
							con->mousedowntime = 0;
							Con_WindowFull(con);
						}
						else
							con->mousedowntime = realtime;
					}
				}
			}
		}
		/*FTESurf Patch 213: the action bar must not claim a click that is inside a
		  side grip. The grips are drawn from the title bar's bottom edge downward,
		  but this arm runs first and took their top 8 rows -- so the top of each
		  side grip highlighted and then did nothing (on a plain console) or ran a
		  media button (on one that has an action bar). The grip wins its own
		  columns; the bar keeps everything between them.*/
		else if (con_mouseover && con->mousedown[1] < wtop+8 &&
				 !((con->flags & CONF_ISWINDOW) &&
				   (con->mousedown[0] < 0 || con->mousedown[0] >= con->wnd_w-CON_WNDBORDER-wgr)))
			con->buttonsdown = CB_ACTIONBAR;
		else if (key == K_MOUSE2)
		{
			if (con->redirect && con->redirect(con, unicode, key))
				return true;

			con->flags &= ~CONF_KEEPSELECTION;
			con->buttonsdown = CB_SCROLL_R;
		}
		else
		{
			con->buttonsdown = CB_NONE;
			if ((con->flags & CONF_ISWINDOW) && con->mousedown[0] < 0)
				con->buttonsdown |= CB_SIZELEFT;
			/*
			FTESurf Patch 211/213: the resize grips sit at the window's own edges
			and do NOT move with con_scrollwidth. mousecursor[] is offset by
			CON_WNDBORDER, so the window's last column is wnd_w-CON_WNDBORDER and
			the right grip is the wgr columns below THAT -- not below wnd_w.

			These two OR rather than else, which is the whole of the request: the
			bottom-right corner is both, so it drags diagonally, and at wgr 16 it
			is a 16x16 target where it used to be 8x8.
			*/
			//>= , not >: the draw highlights from exactly this column/row, and with
			//`>` the first one lit up but fell through to the scrollbar (right) or
			//to a text selection (bottom) -- a grip that answers with the wrong verb
			//rather than not at all, which is harder to notice than a dead pixel.
			if ((con->flags & CONF_ISWINDOW) && con->mousedown[0] >= con->wnd_w-CON_WNDBORDER-wgr)
				con->buttonsdown |= CB_SIZERIGHT;
			if ((con->flags & CONF_ISWINDOW) && con->mousedown[1] >= con->wnd_h-wgr)
				con->buttonsdown |= CB_SIZEBOTTOM;
			if (con->buttonsdown == CB_NONE)
			{
				if (con->redirect && con->redirect(con, unicode, key))
					return true;
#ifdef HAVE_MEDIA_DECODER
				if (con->backshader && R_ShaderGetCinematic(con->backshader))
				{
					Media_Send_KeyEvent(R_ShaderGetCinematic(con->backshader), rkey, unicode, 0);
					return true;
				}
#endif
				//FTESurf Patch 211/213: the scrollbar strip sits inside the right
				//grip, so it starts wsw further left than the grip does -- and it
				//moves inward with the grip rather than being eaten by it. (This
				//arm is only reached when no grip claimed the click above.)
				if (key == K_TOUCHSLIDE || (con->mousecursor[0] > ((con->flags & CONF_ISWINDOW)?con->wnd_w-CON_WNDBORDER-wgr-wsw:vid.width-8) &&
					(!(con->flags & CONF_ISWINDOW) || !Con_WindowPlain() || con->mousecursor[1] < wtop+Con_WindowTrackHeight(con))))	//Patch 3001: not beside the typing box

				{	//just scroll the console up/down
					if ((con->flags & CONF_ISWINDOW) && key != K_TOUCHSLIDE)
						con->buttonsdown = CB_SCROLLBAR;	//nettest: window scrollbar = absolute thumb drag (drag down -> scroll down)
					else
						con->buttonsdown = CB_SCROLL;		//touch / non-window = relative content drag
				}
				else if (key == K_MOUSE1 && con->mouseoninput && con->linebuffered)
				{	/*FTESurf Patch 1642: a click on the input line puts the caret there; a drag
					  selects, Shift+click extends, a double-click takes the word. The draw maps
					  the mouse to a character (console.c, Con_DrawInput), because it is the
					  draw that knows where each character is.*/
					qboolean dbl = realtime < con->mousedowntime + 0.4
						&& con->mousecursor[0] >= olddown[0]-3 && con->mousecursor[0] <= olddown[0]+3
						&& con->mousecursor[1] >= olddown[1]-3 && con->mousecursor[1] <= olddown[1]+3;
					Key_LineDropConsoleSelection(con);
					con->inputanchor = shift ? ((selanchor >= 0) ? selanchor : key_linepos) : -1;
					if (dbl)
					{
						con->buttonsdown = CB_INPUTWORD;
						con->mousedowntime = 0;
					}
					else
					{
						con->buttonsdown = CB_INPUTSEL;
						con->mousedowntime = realtime;
					}
					return true;
				}
				else
				{	//selecting text. woo.
					if (realtime < con->mousedowntime + 0.4
						&& con->mousecursor[0] >= olddown[0]-3 && con->mousecursor[0] <= olddown[0]+3
						&& con->mousecursor[1] >= olddown[1]-3 && con->mousecursor[1] <= olddown[1]+3
						)
					{	//this was a double-click... expand the selection to the entire word
						//FIXME: detect tripple-clicks to select the entire line
						Con_ExpandConsoleSelection(con);
						con->flags |= CONF_KEEPSELECTION;
						//FTESurf Patch 1642: kept selected for Ctrl+C; nothing is copied until then
						return true;
					}
					con->mousedowntime = realtime;

					con->buttonsdown = CB_SELECT;
					con->flags &= ~CONF_KEEPSELECTION;

					if (shift)
					{
						con->mousedown[0] = olddown[0];
						con->mousedown[1] = olddown[1];
					}
				}
			}
		}

		if (con->buttonsdown == CB_SCROLL && !con->linecount && (!con->linebuffered || con->linebuffered == Con_Navigate))
			con->buttonsdown = CB_NONE;
		else
			return true;
	}
	if (key == K_TOUCH)
		return true;	//eat it, so we don't get any kind of mouse emu junk

	/*
	FTESurf Patch 211: with the dropdown open the wheel walks IT, not the
	scrollback -- "up and down arrow or mouse and scroll to highlight through
	them", which is what was asked for.

	The trade, stated rather than hidden: while you have text on the input line
	and matches for it, the wheel no longer scrolls the console. That is most of
	the time you are typing. The scrollback is still reachable by the (now twice
	as wide) scrollbar, by PGUP/PGDN, and by clearing the line -- and the wheel
	goes back to scrolling the moment there is nothing to complete.

	Gated on mode 2 so con_displaypossibilities 1 keeps the wheel unconditionally.
	*/
	//FTESurf Patch 213: through the same helper the arrows use. Two navigation
	//verbs for one list must not disagree about what "highlight" means, and the
	//old copy here differed in two ways that would have shown: it required more
	//than one match, and CompleteCommand could rewrite the typed line under you.
	if ((key == K_MWHEELUP || key == K_MWHEELDOWN) && Key_CompletionNav(con, (key == K_MWHEELUP)?-1:1))
		return true;

	if (key == K_PGUP || key == K_KP_PGUP || key==K_MWHEELUP || key == K_GP_LEFT_THUMB_UP)
	{
		conline_t *l;
		//nettest: page keys scroll a full console window; wheel/stick keep the old 2/8-line step.
		int i = Key_ConsoleScrollStep(con, (key == K_PGUP || key == K_KP_PGUP), ctrl);
		if (!con->display)
			return true;
//		if (con->display == con->current)
//			i+=2;	//skip over the blank input line, and extra so we actually move despite the addition of the ^^^^^ line
		if (con->display->older != NULL)
		{
			con->displayscroll += i;
			for (;;)
			{	//nettest: a line the renderer never walked can still have numlines==0 (con->current
				//while it is the empty live line is skipped by the draw, and an evicted line gets
				//recycled into it without its count being reset). Floor it at 1 -- and test the
				//SAME floored value the loop subtracts, or displayscroll can be driven negative.
				int nl = con->display->numlines;
				if (nl < 1)
					nl = 1;
				if (con->displayscroll < nl)
					break;
				if (con->display->older == NULL)
				{	//nettest: hit the oldest line. MUST zero the remainder -- a leftover displayscroll
					//becomes the renderer's `chop`, which shoves the whole view off the bottom and
					//leaves nothing on screen but the ^^^^ marker. Invisible at the old 2-line step,
					//very visible at a full page. Same clamp Home and the mouse-drag path use.
					con->displayscroll = 0;
					break;
				}
				con->displayscroll -= nl;
				con->display = con->display->older;
				con->display->time = realtime;
			}
			for (l = con->display; l; l = l->older)
				l->time = realtime;
			return true;
		}
	}
	if (key == K_PGDN || key == K_KP_PGDN || key==K_MWHEELDOWN || key == K_GP_LEFT_THUMB_DOWN)
	{
		//nettest: page keys scroll a full console window; wheel/stick keep the old 2/8-line step.
		int i = Key_ConsoleScrollStep(con, (key == K_PGDN || key == K_KP_PGDN), ctrl);
		if (!con->display)
			return true;
		if (con->display->newer != NULL)
		{
			con->displayscroll -= i;
			while (con->displayscroll < 0)
			{
				int nl;
				if (con->display->newer == NULL)
				{	//nettest: ran out of newer lines. MUST clamp -- a negative displayscroll survives
					//into the renderer's `chop` and draws the console that many rows too high, with a
					//blank gap at the bottom. It also permanently defeats Con_PrintCon's auto-follow
					//gate (which requires displayscroll==0), so the console silently stops following
					//new output. The snap-to-bottom below cannot catch this: newer is NULL here, so it
					//is never equal to con->current.
					con->displayscroll = 0;
					break;
				}
				con->display = con->display->newer;
				con->display->time = realtime;
				nl = con->display->numlines;
				if (nl < 1)
					nl = 1;	//nettest: see the PgUp branch
				con->displayscroll += nl;
			}
			if (con->display->newer && con->display->newer == con->current)
			{
				con->display = con->current;
				con->displayscroll = 0;
			}
			return true;
		}
	}

	/*FTESurf Patch 1642: Home/End move the caret on a line with text in it (Shift selects),
	  as in any text box. Ctrl+Home/End -- and plain Home/End on an empty line, where
	  there is no caret to move -- still jump to the top/bottom of the log.*/
	if ((key == K_HOME || key == K_KP_HOME || key == K_END || key == K_KP_END) &&
		con->linebuffered && !ctrl && (shift || key_lines[edit_line][0]))
		;
	else if (key == K_HOME || key == K_KP_HOME)	//nettest: plain Home (not only Ctrl+Home) jumps to the TOP of the console scrollback
	{
		con->displayscroll = 0;
		con->display = con->oldest;
		return true;
	}

	else if (key == K_END || key == K_KP_END)	//nettest: plain End jumps to the BOTTOM (live)
	{
		con->displayscroll = 0;
		con->display = con->current;
		return true;
	}

#ifdef TEXTEDITOR
	if (editormodal)
	{
		if (Editor_Key(key, unicode))
			return true;
	}
#endif

	if (key == K_MOUSE3)	//mousewheel click/middle button
	{
	}

	//console does not have any way to accept input, so don't try giving it any.
	if (!con->linebuffered)
	{
#ifdef HAVE_MEDIA_DECODER
		if (con->backshader)
		{
			cin_t *cin = R_ShaderGetCinematic(con->backshader);
			if (cin)
			{
				Media_Send_KeyEvent(cin, rkey, unicode, 0);
				return true;
			}
		}
#endif
		return false;
	}
	
	if (key == K_ENTER || key == K_KP_ENTER || key == K_GP_DIAMOND_CONFIRM)
	{	// backslash text are commands, else chat
		char demoji[8192];
		const char *txt;

#ifndef FTE_TARGET_WEB
		if (keydown[K_LALT] || keydown[K_RALT])
			Cbuf_AddText("\nvid_toggle\n", RESTRICT_LOCAL);
#endif

		/*FTESurf Patch 846: at con_completionenter 1 a highlighted cvar is typed in with a
		  space for its value instead of run. Commands, aliases and argument rows (`map x`)
		  still run.*/
		if (con->commandcompletion && con_completionenter.ival && con_displaypossibilities.ival >= 2 &&
			!ctrl && !shift && Key_HighlightIsCvar() && Key_TypeCompletionRow(con_commandmatch, " "))
			return true;

		/*The original path below only accepts incomplete command names.  Argument
		  completions need the same accept-without-executing step before map/cvar
		  dispatch sees the literal query text.*/
		if (con->commandcompletion && !ctrl && !shift && Key_TakeHighlightedRow(true))
		{
			/*
			FTESurf Patch 226: at con_completionenter 1, DON'T stop here.

				"when you type 'map kits' and then arrow down to 'map surf_kitsune'
				 I want the first enter to submit the map"

			The line has just been rewritten to the highlighted row and
			con_commandmatch zeroed, so falling through runs THAT rather than the
			query text -- and the arm below cannot re-accept, because it tests
			con_commandmatch. txt is read after this block, so nothing stale
			survives; the command-name arm is not so lucky and re-reads it.
			*/
			if (!con_completionenter.ival)
				return true;
		}

		txt = Key_Demoji(demoji, sizeof(demoji), key_lines[edit_line]);

		if ((con_commandmatch && !strchr(txt, ' ')) || shift)
		{	//if that isn't actually a command, and we can actually complete it to something, then lets try to complete it.
			if (*txt == '/')
				txt++;

			if ((shift||!Cmd_IsCommand(txt)||Key_HighlightIsOther(txt)) && Cmd_CompleteCommand(txt, true, true, con_commandmatch, NULL))
			{
				CompleteCommand (true, 1);
				/*
				FTESurf Patch 226: run it, unless the caller asked not to.

				SHIFT+ENTER is excluded and that costs nothing to keep: `|| shift`
				above is what forces this arm for a line that is already a complete
				command, so shift has ALWAYS meant "complete, don't run" here. It is
				now the escape hatch for both settings rather than an accident.

				txt has to be re-read. It was taken from key_lines[edit_line] before
				CompleteCommand rewrote the line, so falling through with the old
				pointer would execute what you typed instead of the row you picked --
				and it points into demoji[], so it would not even be obviously wrong.

				Re-read WHOLE, with any leading '/' left on, unlike the `txt++` above.
				That strip exists to let Cmd_IsCommand see a command name; Con_ExecuteLine
				does its own (line[0]=='/') test and, at cl_chatmode 1, a line handed to
				it WITHOUT the slash the user typed is a chat message rather than a
				command. Stripping here would be copying a local convenience into the
				one place where it changes the meaning of the line.
				*/
				if (!con_completionenter.ival || shift)
					return true;
				txt = Key_Demoji(demoji, sizeof(demoji), key_lines[edit_line]);
			}
			Con_Footerf(con, false, "");
			con_commandmatch = 0;
		}


		if (con->linebuffered)
		{
			if (con->linebuffered(con, txt) != 2)
			{
				edit_line = (edit_line + 1) & (CON_EDIT_LINES_MASK);
				history_line = edit_line;
			}
		}

		Z_Free(key_lines[edit_line]);
		key_lines[edit_line] = BZ_Malloc(1);
		key_lines[edit_line][0] = '\0';
		key_linepos = 0;
		con_commandmatch = 0;
		return true;
	}

	if (key == K_SPACE && ctrl && con->commandcompletion)
	{
		char *txt = key_lines[edit_line];
		if (*txt == '/')
			txt++;
		if (Cmd_CompleteCommand(txt, true, true, con->commandcompletion, NULL))
		{
			CompleteCommand (true, 1);
			return true;
		}
	}

	if (key == K_TAB)
	{	// command completion
		if (con->commandcompletion)
		{
			/*
			FTESurf Patch 226: with a row highlighted, TAB takes THAT row and leaves
			the cursor in the line.

			It is the other half of the pair whose first half is con_completionenter's
			ENTER -- one key runs the row, one types it in -- so it is gated on the
			same cvar. Changing TAB for a console whose ENTER still does the typing
			would take the typing key away and give nothing back.

			Everything else is untouched: with nothing highlighted (con_commandmatch 0),
			or under ctrl/shift, TAB still completes to the longest common prefix and
			steps the highlight, which is the job it has always had.
			*/
			if (con_completionenter.ival && con_commandmatch > 0 && !ctrl && !shift &&
				Key_TakeHighlightedRow(false))
				return true;
			/*FTESurf Patch 846: and with nothing highlighted, the first row -- the one the
			  green hint is showing -- rather than a common prefix and a highlight that
			  took a second TAB to type in. Declined (the row is what is typed), it falls
			  through to the old step.*/
			if (con_completionenter.ival && con_displaypossibilities.ival >= 2 &&
				con_commandmatch <= 0 && !ctrl && !shift)
			{
				con_commandmatch = 1;
				if (Key_TakeHighlightedRow(false))
					return true;
				con_commandmatch = 0;
			}
			CompleteCommand (ctrl, shift?-1:1);
		}
		return true;
	}
	
	if (key == K_UPARROW || key == K_KP_UPARROW || key == K_GP_DPAD_UP)
	{
		if (Key_CompletionNav(con, -1))	//FTESurf Patch 213: the dropdown, if it is showing
			return true;
		if (con_commandmatch)	//nettest: a completion list is open -> Up navigates it instead of history
		{
			char *ctxt = key_lines[edit_line];
			cmd_completion_t *cc = Cmd_Complete((*ctxt=='/'||*ctxt=='\\')?ctxt+1:ctxt, true);
			if (cc && cc->num > 1)
			{
				CompleteCommand(false, -1);
				return true;
			}
		}
		do
		{
			history_line = (history_line - 1) & CON_EDIT_LINES_MASK;
		} while (history_line != edit_line
				&& !key_lines[history_line][0]);
		if (history_line == edit_line)
			history_line = (edit_line+1)&CON_EDIT_LINES_MASK;
		key_lines[edit_line] = BZ_Realloc(key_lines[edit_line], strlen(key_lines[history_line])+1);
		Q_strcpy(key_lines[edit_line], key_lines[history_line]);
		key_linepos = Q_strlen(key_lines[edit_line]);

		con_commandmatch = 0;
		return true;
	}

	if (key == K_DOWNARROW || key == K_KP_DOWNARROW || key == K_GP_DPAD_DOWN)
	{
		if (Key_CompletionNav(con, 1))	//FTESurf Patch 213: the dropdown, if it is showing
			return true;
		if (con_commandmatch)	//nettest: a completion list is open -> Down navigates it instead of history
		{
			char *ctxt = key_lines[edit_line];
			cmd_completion_t *cc = Cmd_Complete((*ctxt=='/'||*ctxt=='\\')?ctxt+1:ctxt, true);
			if (cc && cc->num > 1)
			{
				CompleteCommand(false, 1);
				return true;
			}
		}
		if (history_line == edit_line)
		{
			key_lines[edit_line][0] = '\0';
			key_linepos=0;
			con_commandmatch = 0;
			return true;
		}
		do
		{
			history_line = (history_line + 1) & CON_EDIT_LINES_MASK;
		}
		while (history_line != edit_line
			&& !key_lines[history_line][1]);
		if (history_line == edit_line)
		{
			key_lines[edit_line][0] = '\0';
			key_linepos = 0;
		}
		else
		{
			key_lines[edit_line] = BZ_Realloc(key_lines[edit_line], strlen(key_lines[history_line])+1);
			Q_strcpy(key_lines[edit_line], key_lines[history_line]);
			key_linepos = Q_strlen(key_lines[edit_line]);
		}
		return true;
	}

	//nettest: RIGHTARROW at end-of-line accepts the inline completion hint (shell autosuggestion
	//style).  Every clause below mirrors Con_DrawInput's green-text condition, so the key is only
	//stolen while green text is genuinely on screen and it is never a silent no-op:
	//	con->commandcompletion  -> excludes plugin/cluster subconsoles, the Con_Navigate URL bar
	//	                           and the text editor, none of which set it.
	//	con_showcompletion.ival -> the same cvar the paint reads.
	//	text[0] && !(text[0]=='/' && !text[1])  -> same as the paint's emptiness test.
	//	key_linepos == strlen  -> stands in for the paint's `cursor == endmtext`; the hint is only
	//	                           drawn with the caret at the end.
	//	cmdstart               -> a single leading '/' ONLY, matching the paint. CompleteCommand is
	//	                           looser (it also eats whitespace and '\\'), but we must match what
	//	                           was PAINTED, not what Tab would accept.
	//	max(1, con_commandmatch)-> the paint uses this too, and paints even on a virgin line where
	//	                           con_commandmatch is still 0. Do NOT require it to be non-zero.
	//	strlen(fname) > typedlen-> the paint starts at min(strlen(fname), cursorpos-cmdstart), so an
	//	                           equal-or-shorter suggestion paints ZERO green chars.
	//	strlen(acc)   > typedlen-> CompleteCommand inserts completions[idx].repl when set (argument
	//	                           completions only) and returns without changing anything if that is
	//	                           shorter than what is typed. Without this test RIGHTARROW would eat
	//	                           the keypress and do nothing visible.
	//	!vid.ime_preview        -> approximates the paint's hidecomplete. Not exact (the paint also
	//	                           requires the preview to fit the buffer), but it only fails safe.
	//!con_findmode: the Ctrl+F find bar lets arrows fall through and owns the footer, which
	//CompleteCommand would clobber via Con_Footerf.
	//`key` (not `rkey`) on purpose: numlocked keypad-6 arrives as unicode '6' with key zeroed, and
	//must keep typing a digit. K_GP_DPAD_RIGHT is excluded: it is the only way to move the caret
	//with a pad, and there is no Tab to fall back on.
	if ((key == K_RIGHTARROW || key == K_KP_RIGHTARROW) &&
		(selanchor < 0 || selanchor == key_linepos) &&	//FTESurf Patch 1642: with a selection, Right just collapses it
		!ctrl && !shift && !keydown[K_LALT] && !keydown[K_RALT] &&
		!con_findmode && con->commandcompletion &&
		con_showcompletion.ival && con_acceptcompletion.ival &&
		!(vid.ime_preview && *vid.ime_preview))
	{
		char *ctext = (char*)key_lines[edit_line];
		if (ctext[0] && !(ctext[0] == '/' && !ctext[1]) && key_linepos == (int)strlen(ctext))
		{
			int cmdstart = (ctext[0] == '/')?1:0;
			size_t typedlen = strlen(ctext+cmdstart);
			const char *fname = Cmd_CompleteCommand(ctext+cmdstart, true, true, max(1, con_commandmatch), NULL);
			if (fname && strlen(fname) < 256 && strlen(fname) > typedlen && !Q_strncasecmp(fname, ctext+cmdstart, typedlen))	//P2885: as painted, only a name that starts with the text
			{	//green really is on screen. now confirm CompleteCommand will actually act on it.
				//(this Cmd_Complete hits the cached result the call above just built)
				cmd_completion_t *cc = Cmd_Complete(ctext+cmdstart, true);
				size_t idx = (con_commandmatch > 1)?(size_t)(con_commandmatch-1):0;	//matches CompleteCommand
				const char *acc = (cc && idx < cc->num)?(cc->completions[idx].repl?cc->completions[idx].repl:cc->completions[idx].text):NULL;
				if (acc && strlen(acc) > typedlen)
				{
					CompleteCommand (true, 1);	//the same accept Ctrl+Space performs
					return true;
				}
			}
		}
	}

	//FTESurf Patch 846: the ` character goes to its bind (toggleconsole) with a line half typed
	//too. The character, not the key: keys are scancodes, so this key is also shift's ~, and
	//German ^, Nordic section sign and AZERTY superscript 2, which still type past column 0.
	if (rkey && !consolekeys[rkey])
	{
		if (rkey != '`' || key_linepos==0 || unicode == '`')
			return false;
	}

	key_selanchor = selanchor;	//FTESurf Patch 1642: the editor's own key; it decides

	if (con_commandmatch)
	{	//if they're typing, try to retain the current completion guess.
		cmd_completion_t *c;
		char *txt = key_lines[edit_line];
		char *guess = Cmd_CompleteCommand(*txt=='/'?txt+1:txt, true, true, con_commandmatch, NULL);
		Key_EntryLine(con, &key_lines[edit_line], 0, &key_linepos, key, unicode);
		if (!key_linepos)
			con_commandmatch = 0;
		else if (guess)
		{
			guess = Z_StrDup(guess);
			txt = key_lines[edit_line];
			c = Cmd_Complete(*txt=='/'?txt+1:txt, true);
			for (con_commandmatch = c->num; con_commandmatch > 1; con_commandmatch--) 
			{
				if (!strcmp(guess, c->completions[con_commandmatch-1].text))
					break;
			}
			Z_Free(guess);
		}
	}
	else
	{
		Key_EntryLine(con, &key_lines[edit_line], 0, &key_linepos, key, unicode);
		//FTESurf Patch 211: a keystroke re-filters the list, so the dropdown's
		//viewport goes back to the top. (The branch above is the one where a
		//highlight is being CARRIED across the edit; there the draw's own clamp
		//keeps the highlighted row on screen, which is what should win.)
		con_completionscroll = 0;
	}

	return true;
}

/*
FTESurf Patch 1644: Key_Console is the line editor plus undo. Ctrl+Z / Ctrl+Y (and
Ctrl+Shift+Z) are answered here; every other key goes to Key_ConsoleKey, and if the
line it leaves differs from the one it was handed, the old one is recorded.
*/
qboolean Key_Console (console_t *con, int key, unsigned int unicode)
{
	qboolean ctrl = keydown[K_LCTRL] || keydown[K_RCTRL];
	qboolean shift = keydown[K_LSHIFT] || keydown[K_RSHIFT];
	char *before;
	int bpos, banchor, bedit, len;
	qboolean typed, r;

	if (!con || !con->linebuffered || con_findmode || con->redirect)
		return Key_ConsoleKey(con, key, unicode);

	if (ctrl && !keydown[K_RALT])
	{
		qboolean z = (unicode == 'z' || unicode == 'Z' || unicode == 26/*sub*/);
		qboolean y = (unicode == 'y' || unicode == 'Y' || unicode == 25/*em*/);
		if (z && !shift)
		{
			Con_UndoStep(con_undo, &con_undo_n, con_redo, &con_redo_n);
			return true;
		}
		if (y || z)
		{
			Con_UndoStep(con_redo, &con_redo_n, con_undo, &con_undo_n);
			return true;
		}
	}

	bedit = edit_line;
	before = Z_StrDup((char*)key_lines[edit_line]);
	bpos = key_linepos;
	banchor = (key_selanchor >= 0 && key_selanchor != key_linepos) ? key_selanchor : -1;
	//a printable character typed with nothing selected: it may join the typing step
	typed = unicode >= ' ' && unicode != 127 && !ctrl && banchor < 0;

	con_undo_inkey = true;
	r = Key_ConsoleKey(con, key, unicode);
	con_undo_inkey = false;

	if (edit_line != bedit)
		Con_UndoClear();	//Enter sent the line: a new line starts a new history
	else if (strcmp(before, (char*)key_lines[edit_line]))
	{
		len = strlen(before);
		if (typed && con_undo_typed == bpos && con_undo_n &&
			!(unicode == ' ' && bpos > 0 && bpos <= len && before[bpos-1] != ' '))
			Con_RedoClear();	//one more letter of the same word: the step already holds the line before it
		else
			Con_UndoRecord(before, bpos, banchor);
		con_undo_typed = typed ? key_linepos : -1;
	}
	else if (key_linepos != bpos)
		con_undo_typed = -1;	//the caret moved: the next letter starts a new step
	Z_Free(before);
	return r;
}

/*
FTESurf Patch 1642: con_edittest -- the text-box keys, pressed through Key_Console.

Same instrument as con_selftest: a config cannot press Shift+Left, but the editor is
a function of the line, the caret, the anchor and the modifier state, and all of
those can be set here. Each step presses the key through Key_Console -- the path a
real key takes -- and checks the line, the caret and the selection. What it cannot
show is the mouse (the draw maps it) or how the caret looks; those are screenshots.
`con_edittest clip` adds Ctrl+C/Ctrl+X, which write the system clipboard.
*/
static void Key_ConEditPress(console_t *con, int key, unsigned int unicode, int mods)
{
	qboolean os = keydown[K_LSHIFT], oc = keydown[K_LCTRL], ors = keydown[K_RSHIFT], orc = keydown[K_RCTRL];
	keydown[K_LSHIFT] = (mods & 1) != 0;
	keydown[K_LCTRL] = (mods & 2) != 0;
	keydown[K_RSHIFT] = keydown[K_RCTRL] = false;
	Key_Console(con, key, unicode);
	keydown[K_LSHIFT] = os;
	keydown[K_LCTRL] = oc;
	keydown[K_RSHIFT] = ors;
	keydown[K_RCTRL] = orc;
}
static void Key_ConEditLine(const char *what, const char *expect, int pos)
{
	const char *got = (const char*)key_lines[edit_line];
	if (!strcmp(got, expect) && key_linepos == pos)
		Con_Printf ("  ^2ok^7   %-40s \"%s\" @%i\n", what, got, key_linepos);
	else
	{
		Con_Printf ("  ^1FAIL^7 %-40s \"%s\" @%i  (expected \"%s\" @%i)\n", what, got, key_linepos, expect, pos);
		con_test_fails++;
	}
}
static void Key_ConEditSel(const char *what, const char *expect)
{
	char got[256] = "";
	int s, e;
	if (Key_LineGetSelection(key_lines[edit_line], 0, &key_linepos, &s, &e) && e-s < (int)sizeof(got))
	{
		memcpy(got, key_lines[edit_line]+s, e-s);
		got[e-s] = 0;
	}
	if (!strcmp(got, expect))
		Con_Printf ("  ^2ok^7   %-40s [%s]\n", what, got);
	else
	{
		Con_Printf ("  ^1FAIL^7 %-40s [%s]  (expected [%s])\n", what, got, expect);
		con_test_fails++;
	}
}
static void Key_ConEditTest_f (void)
{
	console_t *con = con_current;
	char saveline[MAXCMDLINE];
	int savepos = key_linepos, savehist = history_line, savematch = con_commandmatch;
	qboolean clip = !strcmp(Cmd_Argv(1), "clip");

	con_test_fails = 0;
	Q_strncpyz(saveline, key_lines[edit_line] ? (char*)key_lines[edit_line] : "", sizeof(saveline));
	Con_Printf ("^5con_edittest^7  the console line as a text box (Patch 1642)\n");
	if (!con || !con->linebuffered)
	{
		Con_Printf ("  ^3skip^7 no console with an input line\n");
		return;
	}
	history_line = edit_line;
	con_commandmatch = 0;
	Con_UndoClear();

	Key_ConSetLine("echo hello world"); key_selanchor = -1;
	Key_ConEditPress(con, K_LEFTARROW, 0, 1); Key_ConEditPress(con, K_LEFTARROW, 0, 1);
	Key_ConEditPress(con, K_LEFTARROW, 0, 1); Key_ConEditPress(con, K_LEFTARROW, 0, 1);
	Key_ConEditPress(con, K_LEFTARROW, 0, 1);
	Key_ConEditSel("Shift+Left x5 selects", "world");
	Key_ConEditPress(con, 'x', 'X', 0);
	Key_ConEditLine("typing replaces the selection", "echo hello X", 12);
	Key_ConEditSel("...and leaves none", "");

	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConEditSel("Ctrl+A selects the line", "echo hello X");
	Key_ConEditPress(con, K_BACKSPACE, 0, 0);
	Key_ConEditLine("Backspace deletes the selection", "", 0);

	Key_ConSetLine("abc def"); key_selanchor = -1;
	Key_ConEditPress(con, K_HOME, 0, 0);
	Key_ConEditLine("Home moves the caret", "abc def", 0);
	Key_ConEditPress(con, K_END, 0, 0);
	Key_ConEditLine("End moves the caret", "abc def", 7);
	Key_ConEditPress(con, K_LEFTARROW, 0, 3);
	Key_ConEditSel("Ctrl+Shift+Left selects a word", "def");
	Key_ConEditPress(con, K_RIGHTARROW, 0, 0);
	Key_ConEditLine("Right collapses to the selection's end", "abc def", 7);
	Key_ConEditPress(con, K_HOME, 0, 1);
	Key_ConEditSel("Shift+Home selects to the start", "abc def");
	Key_ConEditPress(con, K_LEFTARROW, 0, 0);
	Key_ConEditLine("Left collapses to the selection's start", "abc def", 0);

	Key_ConSetLine("abc def"); key_selanchor = -1;
	Key_ConEditPress(con, K_LEFTARROW, 0, 2);
	Key_ConEditPress(con, K_BACKSPACE, 0, 2);
	Key_ConEditLine("Ctrl+Backspace deletes the word left", "def", 0);
	Key_ConSetLine("abc def"); key_selanchor = -1;
	Key_ConEditPress(con, K_HOME, 0, 0);
	Key_ConEditPress(con, K_DEL, 0, 2);
	Key_ConEditLine("Ctrl+Delete deletes the word right", "def", 0);
	Key_ConSetLine("abc"); key_selanchor = -1;
	Key_ConEditPress(con, K_DEL, 0, 0);
	Key_ConEditLine("Delete at the end does nothing", "abc", 3);

	Key_ConEditPress(con, 'b', 2, 2);
	Key_ConEditPress(con, 'b', 'b', 2);
	Key_ConEditPress(con, 0, '1', 2);
	Key_ConEditPress(con, 'q', 'q', 2);
	Key_ConEditLine("Ctrl+<key> types nothing", "abc", 3);
	Key_ConEditPress(con, 'x', 'x', 2);
	Key_ConEditLine("Ctrl+X with nothing selected keeps it", "abc", 3);

	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConEditPress(con, K_TAB, 0, 0);
	Key_ConEditSel("a key outside the editor drops it", "");
	Key_ConSetLine("abc"); key_selanchor = -1;
	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConEditPress(con, K_LSHIFT, 0, 1);
	Key_ConEditPress(con, K_PGUP, 0, 0);
	Key_ConEditSel("Shift and PgUp keep it", "abc");

	Key_ConSetLine("sv_air"); key_selanchor = -1;
	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConEditPress(con, K_RIGHTARROW, 0, 0);
	Key_ConEditLine("Right with a selection does not complete", "sv_air", 6);
	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConSetLine("say gg");	//what con_settext (and a server stuffing it) does
	Key_ConEditSel("con_settext drops the selection", "");

	//FTESurf Patch 1644: undo/redo
	Key_ConSetLine(""); Con_UndoClear();
	Key_ConEditPress(con, 'a', 'a', 0); Key_ConEditPress(con, 'b', 'b', 0); Key_ConEditPress(con, 'c', 'c', 0);
	Key_ConEditPress(con, K_SPACE, ' ', 0); Key_ConEditPress(con, 'd', 'd', 0); Key_ConEditPress(con, 'e', 'e', 0);
	Key_ConEditPress(con, 'z', 26, 2);
	Key_ConEditLine("Ctrl+Z undoes the last word", "abc", 3);
	Key_ConEditPress(con, 'z', 26, 2);
	Key_ConEditLine("...and the one before", "", 0);
	Key_ConEditPress(con, 'z', 26, 2);
	Key_ConEditLine("...and stops at the start", "", 0);
	Key_ConEditPress(con, 'y', 25, 2);
	Key_ConEditLine("Ctrl+Y redoes", "abc", 3);
	Key_ConEditPress(con, 'z', 26, 3);
	Key_ConEditLine("Ctrl+Shift+Z redoes", "abc de", 6);
	Key_ConEditPress(con, 'a', 'a', 2);
	Key_ConEditPress(con, 'x', 'x', 0);
	Key_ConEditPress(con, 'z', 26, 2);
	Key_ConEditSel("undo brings back the replaced selection", "abc de");
	Key_ConEditPress(con, K_END, 0, 0);
	Key_ConEditPress(con, K_BACKSPACE, 0, 0);
	Key_ConEditPress(con, K_BACKSPACE, 0, 0);
	Key_ConEditPress(con, 'z', 26, 2);
	Key_ConEditLine("Backspace is undone one step at a time", "abc d", 5);
	Key_ConEditPress(con, 'q', 'q', 0);
	Key_ConEditPress(con, 'y', 25, 2);
	Key_ConEditLine("a new edit clears redo", "abc dq", 6);
	Con_UndoClear();

	if (clip)
	{
		Key_ConSetLine("copy me"); key_selanchor = -1;
		Key_ConEditPress(con, K_LEFTARROW, 0, 3);
		Key_ConEditPress(con, 'c', 'c', 2);
		Key_ConEditLine("Ctrl+C leaves the line", "copy me", 5);
		Key_ConEditPress(con, 'x', 'x', 2);
		Key_ConEditLine("Ctrl+X cuts the selection", "copy ", 5);
		Con_Printf ("  (the clipboard now holds \"me\")\n");
	}

	Key_ConSetLine(saveline);
	key_linepos = min(savepos, (int)strlen(saveline));
	key_selanchor = -1;
	Con_UndoClear();	//FTESurf Patch 1644: the test's steps are not the user's
	history_line = savehist;
	con_commandmatch = savematch;
	/*PgUp above scrolled the log: back to the bottom, where the report is. NOT a saved
	  con->display -- printing reallocates the line being written, so a pointer kept
	  across the test can dangle (it crashed Con_DrawConsoleLines on the next frame).*/
	con->display = con->current;
	con->displayscroll = 0;
	if (con_test_fails)
		Con_Printf ("^1con_edittest: %i FAILED^7\n", con_test_fails);
	else
		Con_Printf ("^2con_edittest: all passed^7\n");
}

//============================================================================

qboolean	chat_team;
unsigned char		*chat_buffer;
int			chat_bufferpos;

void Key_Message (int key, int unicode)
{
	if (!chat_buffer)
	{
		chat_buffer = BZ_Malloc(1);
		chat_buffer[0] = 0;
		chat_bufferpos = 0;
	}

	if (key == K_ENTER || key == K_KP_ENTER || key == K_GP_DIAMOND_CONFIRM)
	{
		if (chat_buffer && chat_buffer[0] && Con_ReviewTokenLine(chat_buffer))
		{	//P2398 round 2: a game review token is never said
			Con_Printf(CON_WARNING "That holds a game review token: not sent.\n");
			chat_buffer[0] = 0;
			chat_bufferpos = 0;
		}
		if (chat_buffer && chat_buffer[0])
		{	//send it straight into the command.
			const char *line = chat_buffer;
			char deutf8[8192];
			char demoji[8192];
			line = Key_Demoji(demoji, sizeof(demoji), line);

			if (com_parseutf8.ival <= 0)
			{
				unsigned int unicode;
				int err;
				int len = 0;
				while(*line)
				{
					unicode = utf8_decode(&err, line, &line);
					len += unicode_encode(deutf8+len, unicode, sizeof(deutf8)-1 - len, true);
				}
				deutf8[len] = 0;
				line = deutf8;
			}

			Cmd_TokenizeString(va("%s %s", chat_team?"say_team":"say", line), true, false);
			CL_Say(chat_team, "");
		}

		Key_Dest_Remove(kdm_message);
		chat_bufferpos = 0;
		chat_buffer[0] = 0;
		return;
	}

	if (key == K_ESCAPE || key == K_TOUCHLONG || key == K_GP_DIAMOND_CANCEL)
	{
		Key_Dest_Remove(kdm_message);
		chat_bufferpos = 0;
		chat_buffer[0] = 0;
		return;
	}

	Key_EntryLine(NULL, &chat_buffer, 0, &chat_bufferpos, key, unicode);
}

//============================================================================

//for qc
const char *Key_GetBinding(int keynum, int bindmap, int modifier)
{
	char *key = NULL;
	if (keynum < 0 || keynum >= K_MAX)
		;
	else if (bindmap < 0)
	{
		key = NULL;
		if (!key)
			key = keybindings[keynum][key_bindmaps[0]];
		if (!key)
			key = keybindings[keynum][key_bindmaps[1]];
	}
	else
	{
		if (bindmap)
			modifier = (bindmap-1) + KEY_MODIFIER_ALTBINDMAP;
		if (modifier >= 0 && modifier < KEY_MODIFIERSTATES)
			key = keybindings[keynum][modifier];
	}
	return key;
}

/*
===================
Key_StringToKeynum

Returns a key number to be used to index keybindings[] by looking at
the given string.  Single ascii characters return themselves, while
the K_* names are matched up.
===================
*/
int Key_StringToKeynum (const char *str, int *modifier)
{
	int k;
	keyname_t	*kn;

	if (!strnicmp(str, "std_", 4) || !strnicmp(str, "std+", 4))
		*modifier = 0;
	else
	{
		struct
		{
			char *prefix;
			int len;
			int mod;
		} mods[] =
		{
			{"shift",	5, KEY_MODIFIER_SHIFT},
			{"ctrl",	4, KEY_MODIFIER_CTRL},
			{"alt",		3, KEY_MODIFIER_ALT},
		};
		int i;
		*modifier = 0;
		for (i = 0; i < countof(mods); )
		{
			if (!Q_strncasecmp(mods[i].prefix, str, mods[i].len))
				if (/*str[mods[i].len] == '_' ||*/ str[mods[i].len] == '+' || str[mods[i].len] == ' ')
				if (str[mods[i].len+1])
				{
					*modifier |= mods[i].mod;
					str += mods[i].len+1;
					i = 0;
					continue;
				}
			i++;
		}
		if (!*modifier)
			*modifier = ~0;
	}
	
	if (!str || !str[0])
		return -1;
	if (!str[1])	//single char.
	{
#if 0//def _WIN32
		return VkKeyScan(str[0]);
#else
		k = str[0];
//		return str[0];
#endif
	}
	else
	{
		if (!strncmp(str, "K_", 2))
			str+=2;

		for (kn=keynames ; kn->name ; kn++)
		{
			if (!Q_strcasecmp(str,kn->name))
				return kn->keynum;
		}
		k = atoi(str);
	}
	if (k)	//assume ascii code. (prepend with a 0 if needed)
	{
		if (k >= 'A' && k <= 'Z')
			k += 'a'-'A';
		if (k > 0 && k < K_MAX)
			return k;
	}
	return -1;
}

/*
===================
Key_KeynumToString

Returns a string (either a single ascii char, or a K_* name) for the
given keynum.
FIXME: handle quote special (general escape sequence?)
===================
*/
static char *Key_KeynumToStringRaw (int keynum)
{
	keyname_t	*kn;	
	static	char	tinystr[2];
	
	if (keynum < 0)
		return "<KEY NOT FOUND>";
	if (keynum > 32 && keynum < 127 && keynum != '\'' && keynum != '\"' && keynum != '\\')
	{	// printable ascii
		tinystr[0] = keynum;
		tinystr[1] = 0;
		return tinystr;
	}
	
	for (kn=keynames ; kn->name ; kn++)
		if (keynum == kn->keynum)
			return kn->name;

	{
		if (keynum < 10)	//don't let it be a single character
			return va("0%i", keynum);
		return va("%i", keynum);
	}

	return "<UNKNOWN KEYNUM>";
}

const char *Key_KeynumToString (int keynum, int modifier)
{
	const char *r = Key_KeynumToStringRaw(keynum);
	if (r[0] == '<' && r[1])
		modifier = 0;	//would be too weird.
	switch(modifier)
	{
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT:
		return va("Ctrl+Alt+Shift+%s", r);
	case KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT:
		return va("Alt+Shift+%s", r);
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_SHIFT:
		return va("Ctrl+Shift+%s", r);
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT:
		return va("Ctrl+Alt+%s", r);
	case KEY_MODIFIER_CTRL:
		return va("Ctrl+%s", r);
	case KEY_MODIFIER_ALT:
		return va("Alt+%s", r);
	case KEY_MODIFIER_SHIFT:
		return va("Shift+%s", r);
	default:
		return r;	//no modifier or a bindmap
	}
}

const char *Key_KeynumToLocalString (int keynum, int modifier)
{
	const char *r;
#if defined(_WIN32)	|| (defined(__linux__)&&!defined(NO_X11)) //not defined in all targets yet...
	static char tmp[64];
	if (INS_KeyToLocalName(keynum, tmp, sizeof(tmp)))
		r = tmp;
	else
#endif
		r = Key_KeynumToStringRaw(keynum);
	if (r[0] == '<' && r[1])
		modifier = 0;	//would be too weird.
	switch(modifier)
	{
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT:
		return va("Ctrl+Alt+Shift+%s", r);
	case KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT:
		return va("Alt+Shift+%s", r);
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_SHIFT:
		return va("Ctrl+Shift+%s", r);
	case KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT:
		return va("Ctrl+Alt+%s", r);
	case KEY_MODIFIER_CTRL:
		return va("Ctrl+%s", r);
	case KEY_MODIFIER_ALT:
		return va("Alt+%s", r);
	case KEY_MODIFIER_SHIFT:
		return va("Shift+%s", r);
	default:
		return r;	//no modifier or a bindmap
	}
}

/*
===================
Key_SetBinding
===================
*/
void Key_SetBinding (int keynum, int modifier, const char *binding, int level)
{
	char	*newc;
	int		l;

	if (modifier == ~0)	//all of the possibilities.
	{
		if (binding)
		{	//bindmaps are meant to be independant of each other.
			for (l = 0; l < KEY_MODIFIER_ALTBINDMAP; l++)
				Key_SetBinding(keynum, l, binding, level);
		}
		else
		{	//when unbinding, unbind all bindmaps.
			for (l = 0; l < KEY_MODIFIERSTATES; l++)
				Key_SetBinding(keynum, l, binding, level);
		}
		return;
	}

	if (keynum < 0 || keynum >= K_MAX)
		return;

	//just so the quit menu realises it needs to show something.
	Cvar_ConfigChanged();

// free old bindings
	if (keybindings[keynum][modifier])
	{
		Z_Free (keybindings[keynum][modifier]);
		keybindings[keynum][modifier] = NULL;
	}


	if (!binding)
	{
		keybindings[keynum][modifier] = NULL;
		return;
	}
// allocate memory for new binding
	l = Q_strlen (binding);	
	newc = Z_Malloc (l+1);
	Q_strcpy (newc, binding);
	newc[l] = 0;
	keybindings[keynum][modifier] = newc;
	bindcmdlevel[keynum][modifier] = level;
}

/*
===================
Key_Unbind_f
===================
*/
void Key_Unbind_f (void)
{
	int		b, modifier;

	if (Cmd_Argc() != 2)
	{
		Con_Printf ("unbind <key> : remove commands from a key\n");
		return;
	}
	
	b = Key_StringToKeynum (Cmd_Argv(1), &modifier);
	if (b==-1)
	{
		if (cl_warncmd.ival)
			Con_Printf ("\"%s\" isn't a valid key\n", Cmd_Argv(1));
		return;
	}

	Key_SetBinding (b, modifier, NULL, Cmd_ExecLevel);
}

void Key_Unbindall_f (void)
{
	int		i;
	
	for (i=0 ; i<K_MAX ; i++)
		Key_SetBinding (i, ~0, NULL, Cmd_ExecLevel);
}

void Key_Bind_c(int argn, const char *partial, struct xcommandargcompletioncb_s *ctx)
{
	int key, mf;
	keyname_t *kn;
	const char *n, *m;
	size_t len = strlen(partial), l;
	struct
	{
		const char *prefix;
		int mods;
	} mtab[] = 
	{
		{"",0},

		{"CTRL+ALT+SHIFT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"ALT+CTRL+SHIFT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"SHIFT+CTRL+ALT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"SHIFT+ALT+CTRL+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"CTRL+SHIFT+ALT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"ALT+SHIFT+CTRL+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},

		{"CTRL+ALT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"ALT+CTRL+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"SHIFT+ALT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"ALT+SHIFT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"CTRL+SHIFT+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},
		{"SHIFT+CTRL+",KEY_MODIFIER_CTRL|KEY_MODIFIER_ALT|KEY_MODIFIER_SHIFT},

		{"CTRL+",KEY_MODIFIER_CTRL},
		{"ALT+",KEY_MODIFIER_ALT},
		{"SHIFT+",KEY_MODIFIER_SHIFT},
	};
	for (l = 0; l < countof(mtab); l++)
	{
		m = mtab[l].prefix;
		mf = strlen(m);
		mf = min(mf, len);
		if (Q_strncasecmp(partial, m, mf))
			continue;
		mf = mtab[l].mods;

		for (kn=keynames ; kn->name ; kn++)
		{
			//don't suggest shift+shift, because that would be weird.
			if ((mf & KEY_MODIFIER_CTRL) && (kn->keynum == K_LCTRL || kn->keynum == K_RCTRL))
				continue;
			if ((mf & KEY_MODIFIER_ALT) && (kn->keynum == K_LALT || kn->keynum == K_RALT))
				continue;
			if ((mf & KEY_MODIFIER_SHIFT) && (kn->keynum == K_LSHIFT || kn->keynum == K_RSHIFT))
				continue;

			n = va("%s%s", m, kn->name);
			if (!Q_strncasecmp(partial,n, len))
				ctx->cb(n, NULL, NULL, ctx);
		}
		for (key = 32+1; key < 127; key++)
		{
			if (key >= 'a' && key <= 'z')
				continue;
			n = va("%s%c", m, key);
			if (!Q_strncasecmp(partial,n, len))
				ctx->cb(n, NULL, NULL, ctx);
		}
	}
}
typedef struct
{
	int keynum, modifier, bindmap;
	const char *binding;
	char name[64];
} keybindlistrow_t;

//Patch 979: digit runs compare as numbers, so F2 lists before F10 and KP_9 before KP_10.
static int Key_NaturalCompare (const char *a, const char *b)
{
	while (*a && *b)
	{
		if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b))
		{
			const char *ea, *eb;
			while (*a == '0' && isdigit((unsigned char)a[1])) a++;
			while (*b == '0' && isdigit((unsigned char)b[1])) b++;
			for (ea = a; isdigit((unsigned char)*ea); ea++) ;
			for (eb = b; isdigit((unsigned char)*eb); eb++) ;
			if (ea - a != eb - b)
				return (int)(ea - a) - (int)(eb - b);
			for (; a < ea; a++, b++)
				if (*a != *b)
					return *a - *b;
			continue;
		}
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return tolower((unsigned char)*a) - tolower((unsigned char)*b);
		a++, b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

static int Key_BindListCompare (const void *left, const void *right)
{
	const keybindlistrow_t *a = left, *b = right;
	int order = a->bindmap - b->bindmap;
	if (!order)
		order = Key_NaturalCompare(a->name, b->name);
	if (!order)
		order = a->keynum - b->keynum;
	if (!order)
		order = a->modifier - b->modifier;
	return order;
}

static void Key_BindList_f (void)
{
	keybindlistrow_t *rows, *row;
	char *quoted;
	const char *base, *binding, *filter;
	size_t quotesize = 3, needed;
	int key, modifier, count = 0, shown = 0, i, map = -1;

	if (Cmd_IsInsecure())
	{
		Con_Printf("bindlist is available only from the local console.\n");
		return;
	}
	if (Cmd_Argc() > 2)
	{
		Con_Printf("Usage: bindlist [text]  -- text limits it to keys or commands containing it\n");
		return;
	}
	filter = Cmd_Argv(1);
	rows = Z_Malloc(sizeof(*rows) * K_MAX * KEY_MODIFIERSTATES);
	for (key = 0; key < K_MAX; key++)
	{
		base = keybindings[key][0];
		for (modifier = 0; modifier < KEY_MODIFIERSTATES; modifier++)
		{
			binding = keybindings[key][modifier];
			if (!binding || !*binding)
				continue;
			// Match config saving: inherited modifier copies are not extra binds.
			if (modifier && modifier < KEY_MODIFIER_ALTBINDMAP && base &&
				!strcmp(base, binding) && bindcmdlevel[key][modifier] == bindcmdlevel[key][0])
				continue;
			row = &rows[count++];
			row->keynum = key;
			row->modifier = modifier;
			row->bindmap = (modifier & KEY_MODIFIER_ALTBINDMAP) ? (modifier & ~KEY_MODIFIER_ALTBINDMAP) + 1 : 0;
			row->binding = binding;
			Q_strncpyz(row->name, Key_KeynumToString(key, row->bindmap ? 0 : modifier), sizeof(row->name));
			needed = strlen(binding) * 2 + 3;
			if (needed > quotesize)
				quotesize = needed;
		}
	}
	qsort(rows, count, sizeof(*rows), Key_BindListCompare);
	quoted = Z_Malloc(quotesize);
	for (i = 0; i < count; i++)
	{
		row = &rows[i];
		if (*filter && !Q_strcasestr(row->name, filter) && !Q_strcasestr(row->binding, filter))
			continue;
		shown++;
		if (map != row->bindmap)
		{
			map = row->bindmap;
			if (map)
				Con_Printf("\nBindmap %i\n", map);
			else
				Con_Printf("\nBase bindings (inherited modifiers collapsed)\n");
			Con_Printf("%-24s %s\n", "Key", "Command");
		}
		COM_QuotedString(row->binding, quoted, quotesize, false);
		Con_Printf("%-24s %s", row->name, quoted);
		if (bindcmdlevel[row->keynum][row->modifier] != RESTRICT_LOCAL)
			Con_Printf("  (level %i)", bindcmdlevel[row->keynum][row->modifier]);
		Con_Printf("\n");
	}
	if (*filter)
		Con_Printf("%i of %i bound key entries contain \"%s\".\n", shown, count, filter);
	else
		Con_Printf("%i bound key entries.\n", count);
	Z_Free(quoted);
	Z_Free(rows);
}

/*
===================
Key_Bind_f
===================
*/
void Key_Bind_f (void)
{
	int			i, c, b, modifier;
	char		cmd[1024];
	int bindmap = 0;
	int level = Cmd_ExecLevel;
	qboolean isbindlevel = !strcmp("bindlevel", Cmd_Argv(0));
	if (!strcmp("in_bind", Cmd_Argv(0)))
	{
		bindmap = atoi(Cmd_Argv(1));
		Cmd_ShiftArgs(1, level==RESTRICT_LOCAL);
	}
	
	c = Cmd_Argc();

	if (c < 2+isbindlevel)
	{
		Con_Printf ("%s <key> %s[command] : attach a command to a key\n", Cmd_Argv(0), isbindlevel?"<level> ":"");
		return;
	}
	b = Key_StringToKeynum (Cmd_Argv(1), &modifier);
	if (b==-1)
	{
		if (cl_warncmd.ival)
			Con_Printf ("\"%s\" isn't a valid key\n", Cmd_Argv(1));
		return;
	}
	if (isbindlevel)
	{
		level = atoi(Cmd_Argv(2));
		if (Cmd_IsInsecure())
			level = Cmd_ExecLevel;
		else
		{
			if (level > RESTRICT_MAX)
				level = RESTRICT_INSECURE;
			else
			{
				if (level < RESTRICT_MIN)
					level = RESTRICT_MIN;
				if (level > Cmd_ExecLevel)
					level = Cmd_ExecLevel;	//clamp exec levels, so we don't get more rights than we should.
			}
		}
	}

	if (bindmap)
	{
		if (bindmap <= 0 || bindmap > KEY_MODIFIER_ALTBINDMAP)
		{
			if (cl_warncmd.ival)
				Con_Printf ("unsupported bindmap %i\n", bindmap);
			return;
		}
		if (modifier != ~0)
		{
			if (cl_warncmd.ival)
				Con_Printf ("modifiers cannot be combined with bindmaps\n");
			return;
		}
		modifier = (bindmap-1) | KEY_MODIFIER_ALTBINDMAP;
	}

	if (c == 2+isbindlevel)
	{
		const char *keyname=Key_KeynumToString(b, modifier);	//pretty it up.
		if (modifier == ~0)	//modifier unspecified. default to no modifier
			modifier = 0;
		if (keybindings[b][modifier])
		{
			char *alias = Cmd_AliasExist(keybindings[b][modifier], RESTRICT_LOCAL);
			char quotedbind[2048];
			char quotedalias[2048];
			char leveldesc[1024];
			if (bindcmdlevel[b][modifier] != level)
			{
				if (Cmd_ExecLevel > RESTRICT_SERVER)
					Q_snprintfz(leveldesc, sizeof(leveldesc), ", for seat %i", Cmd_ExecLevel - RESTRICT_SERVER);
				else if (Cmd_ExecLevel == RESTRICT_SERVER)
					Q_snprintfz(leveldesc, sizeof(leveldesc), ", bound by server");
				else if (bindcmdlevel[b][modifier]>=RESTRICT_INSECURE)
					Q_snprintfz(leveldesc, sizeof(leveldesc), ", bound by insecure source");
				else
					Q_snprintfz(leveldesc, sizeof(leveldesc), ", at level %i", bindcmdlevel[b][modifier]);
			}
			else
				*leveldesc = 0;
			COM_QuotedString(keybindings[b][modifier], quotedbind, sizeof(quotedbind), false);
			if (alias)
			{
				COM_QuotedString(alias, quotedalias, sizeof(quotedalias), false);
				Con_Printf ("^[\"%s\"\\type\\bind %s %s%s^]", keyname, Cmd_Argv(1), quotedbind, Cmd_LinkTag(Cmd_Argv(1), keybindings[b][modifier]));
				Con_Printf (" = ^[\"%s\"\\type\\alias %s %s%s^]%s\n", keybindings[b][modifier], keybindings[b][modifier], quotedalias, Cmd_LinkTag(keybindings[b][modifier], alias), leveldesc);
			}
			else
				Con_Printf ("^[\"%s\"\\type\\bind %s %s%s^] = \"%s\"%s\n", keyname, Cmd_Argv(1), quotedbind, Cmd_LinkTag(Cmd_Argv(1), keybindings[b][modifier]), keybindings[b][modifier], leveldesc);
		}
		else
			Con_Printf ("\"%s\" is not bound\n", keyname);
		return;
	}

	if (c > 3+isbindlevel)
	{
		Cmd_ShiftArgs(1+isbindlevel, level==RESTRICT_LOCAL);
		Key_SetBinding (b, modifier, Cmd_Args(), level);
		return;
	}
	
// copy the rest of the command line
	cmd[0] = 0;		// start out with a null string
	for (i=2+isbindlevel ; i< c ; i++)
	{
		Q_strncatz (cmd, Cmd_Argv(i), sizeof(cmd));
		if (i != (c-1))
			Q_strncatz (cmd, " ", sizeof(cmd));
	}

	Key_SetBinding (b, modifier, cmd, level);
}

/*
============
Key_WriteBindings

Writes lines containing "bind key value"
============
*/
void Key_WriteBindings (vfsfile_t *f)
{
	const char *s;
	int		i, m;
	char *binding, *base;

	char keybuf[256];
	char commandbuf[2048];

	for (i=0 ; i<K_MAX ; i++)	//we rebind the key with all modifiers to get the standard bind, then change the specific ones.
	{						//this does two things, it normally allows us to skip 7 of the 8 possibilities
		base = keybindings[i][0];	//plus we can use the config with other clients.
		if (!base)
			base = "";
		for (m = 0; m < KEY_MODIFIER_ALTBINDMAP; m++)
		{
			binding = keybindings[i][m];
			if (!binding)
				binding = "";
			if (strcmp(binding, base) || (m==0 && keybindings[i][0]) || bindcmdlevel[i][m] != bindcmdlevel[i][0])
			{
				s = Key_KeynumToString(i, m);
				//quote it as required
				if (i == ';' || i <= ' ' || strchr(s, ' ') || strchr(s, '+') || strchr(s, '\"'))
					s = COM_QuotedString(s, keybuf, sizeof(keybuf), false);

				if (bindcmdlevel[i][m] != RESTRICT_LOCAL)
					s = va("bindlevel %s %i %s\n", s, bindcmdlevel[i][m], COM_QuotedString(binding, commandbuf, sizeof(commandbuf), false));
				else
					s = va("bind %s %s\n", s, COM_QuotedString(binding, commandbuf, sizeof(commandbuf), false));
				VFS_WRITE(f, s, strlen(s));
			}
		}
		//now generate some special in_binds for bindmaps.
		for (m = 0; m < KEY_MODIFIER_ALTBINDMAP; m++)
		{
			binding = keybindings[i][m|KEY_MODIFIER_ALTBINDMAP];
			/*Patch 1086: in_bind carries no level, so a game-code bind (setkeybind into a
			  bindmap is RESTRICT_INSECURE) would come back from the config as a local one.*/
			if (binding && *binding && bindcmdlevel[i][m|KEY_MODIFIER_ALTBINDMAP] == RESTRICT_LOCAL)
			{
				s = va("%s", Key_KeynumToString(i, 0));
				//quote it as required
				if (i == ';' || i <= ' ' || i == '\"')
					s = COM_QuotedString(s, keybuf, sizeof(keybuf), false);

				s = va("in_bind %i %s %s\n", m+1, s, COM_QuotedString(binding, commandbuf, sizeof(commandbuf), false));
				VFS_WRITE(f, s, strlen(s));
			}
		}
	}
}

/*
===================
Key_Init
===================
*/
void Key_Init (void)
{
	int		i;

	for (i=0 ; i<=CON_EDIT_LINES_MASK ; i++)
	{
		key_lines[i] = Z_Malloc(1);
		key_lines[i][0] = '\0';
	}
	key_linepos = 0;

	Key_Dest_Add(kdm_game);
	key_dest_absolutemouse = kdm_centerprint | kdm_console | kdm_cwindows | kdm_menu;

//
// init ascii characters in console mode
//
	for (i=32 ; i<128 ; i++)
		consolekeys[i] = true;
	consolekeys[K_ENTER] = true;
	consolekeys[K_KP_ENTER] = true;
	consolekeys[K_TAB] = true;
	consolekeys[K_LEFTARROW] = true;
	consolekeys[K_RIGHTARROW] = true;
	consolekeys[K_UPARROW] = true;
	consolekeys[K_DOWNARROW] = true;
	consolekeys[K_KP_LEFTARROW] = true;
	consolekeys[K_KP_RIGHTARROW] = true;
	consolekeys[K_KP_UPARROW] = true;
	consolekeys[K_KP_DOWNARROW] = true;
	consolekeys[K_BACKSPACE] = true;
	consolekeys[K_INS] = true;
	consolekeys[K_DEL] = true;
	consolekeys[K_KP_DEL] = true;
	consolekeys[K_HOME] = true;
	consolekeys[K_KP_HOME] = true;
	consolekeys[K_END] = true;
	consolekeys[K_KP_END] = true;
	consolekeys[K_PGUP] = true;
	consolekeys[K_KP_PGUP] = true;
	consolekeys[K_PGDN] = true;
	consolekeys[K_KP_PGDN] = true;
	consolekeys[K_LSHIFT] = true;
	consolekeys[K_RSHIFT] = true;
	consolekeys[K_MWHEELUP] = true;
	consolekeys[K_MWHEELDOWN] = true;
	consolekeys[K_LCTRL] = true;
	consolekeys[K_RCTRL] = true;
	consolekeys[K_LALT] = true;
	consolekeys[K_RALT] = true;
	consolekeys['`'] = false;
	consolekeys['~'] = false;

	//most gamepad keys are not console keys, just because.
	consolekeys[K_GP_DPAD_UP] = true;
	consolekeys[K_GP_DPAD_DOWN] = true;
	consolekeys[K_GP_DPAD_LEFT] = true;
	consolekeys[K_GP_DPAD_RIGHT] = true;
	consolekeys[K_GP_START] = true;
	consolekeys[K_GP_BACK] = true;

	for (i=K_MOUSE1 ; i<K_MOUSE10 ; i++)
	{
		consolekeys[i] = true;
	}
	consolekeys[K_MWHEELUP] = true;
	consolekeys[K_MWHEELDOWN] = true;
	consolekeys[K_TOUCH] = true;

//
// register our functions
//
	Cmd_AddCommandAD ("bind",Key_Bind_f, Key_Bind_c, "Changes the action associated with each keyboard button. Use eg \"bind ctrl+shift+alt+k kill\" for special modifiers (should be used only after more basic modifiers).");
	Cmd_AddCommandD ("bindlist", Key_BindList_f, "Lists currently bound keys alphabetically, including modifier overrides and alternate bindmaps. Does not change any bindings.");
	Cmd_AddCommand ("in_bind",Key_Bind_f);
	Cmd_AddCommand ("bindlevel",Key_Bind_f);
	Cmd_AddCommandAD ("unbind",Key_Unbind_f, Key_Bind_c, NULL);
	Cmd_AddCommandD ("unbindall",Key_Unbindall_f, "A dangerous command that forgets ALL your key settings. For use only in default.cfg.");
	//FTESurf Patch 213: the arrow-key completion gate, measured rather than asserted.
	Cmd_AddCommandD ("con_edittest", Key_ConEditTest_f, "Testing: check the console text editing keys. Add clip to test copy and cut too.");
	Cmd_AddCommandD ("con_selftest", Key_ConSelfTest_f, "Verifies the console completion dropdown's Up/Down gate, highlighted argument acceptance, the window grip clamps and lenient map completion. Restores every value it touches.");
	//FTESurf Patch 215: the only way a config can make the dropdown appear, so that the one thing left to check -- how it LOOKS -- can be screenshotted.
	Cmd_AddCommandD ("con_settext", Key_ConSetText_f, "Replaces the console's input line with the given text, as if you had typed it. Nothing is highlighted and ENTER still runs the line; this exists so a config can put the completion dropdown on screen.");

	Cvar_Register (&con_echochat, "Console variables");
	Cvar_Register (&con_acceptcompletion, "Console controls");	//nettest: same group as con_showcompletion
	Cvar_Register (&con_completionenter, "Console controls");	//FTESurf Patch 226
	Cvar_Register (&con_pagelines, "Console controls");
	Cvar_Register (&con_pageoverlap, "Console controls");
	Cvar_Register (&in_altenter, "Console controls");
}

qboolean Key_MouseShouldBeFree(void)
{
	//returns if the mouse should be a cursor or if it should go to the menu

	//if true, the input code is expected to return mouse cursor positions rather than deltas
	extern cvar_t cl_prydoncursor;
	if (key_dest_absolutemouse & key_dest_mask)
		return true;

	if (cl_prydoncursor.ival)
		return true;

	return false;
}

/*
===================
Key_Event

Called by the system between frames for both key up and key down events
Should NOT be called during an interrupt!

On some systems, keys and (uni)char codes will be entirely separate events.
===================
*/
/*FTESurf Patch 667: THE KEY THAT ANSWERED THE PASTE PROMPT is nobody's until it
  comes up.  The prompt took its press and went, and the OS's repeats of a key
  still held came to game code as presses: a held Enter sent the chat draft it
  had just pasted into (the review).  A press of it by a device ends this too.*/
int key_pasteanswer;
/*FTESurf Patch 1694: does a controller button's bind play?  Every command is judged, and the bind plays unless all
  of them are empty or UI -- the menu, console, chat, voice, scores, the weapon wheel and a screenshot -- so a keyboard
  player who bumps Back or talks on a pad is not tagged.  Review 4: commands are split exactly as Cbuf_ExecuteLevel
  splits them (cmd.c: a newline always ends one; `"`, `\"`-escaped strings and `//` comments hide `;`).*/
static size_t Key_CmdLineEnd(const char *text)
{
	size_t i;
	int quotes = 0;
	qboolean comment = false;
	for (i = 0; text[i]; i++)
	{
		if (text[i] == '\n')
			break;
		if (quotes)
		{
			if (text[i] == '"')
				quotes = 0;
			if (text[i] == '\\' && quotes == 2 && (text[i+1] == '"' || text[i+1] == '\\'))
				i++;
			continue;
		}
		else if (text[i] == '"')
		{
			quotes = 1;
			continue;
		}
		else if (text[i] == '\\' && text[i+1] == '"')
		{
			quotes = 2;
			i++;
			continue;
		}
		if (comment)
			continue;
		if (text[i] == '/' && text[i+1] == '/')
			comment = true;
		else if (text[i] == ';')
			break;
	}
	return i;
}
static qboolean Key_PadBindPlays(const char *dc)
{
	static const char *ui[] = {"togglemenu", "toggleconsole", "+showscores", "messagemode", "messagemode2",
		"screenshot", "+weaponwheel", "+voip", "say", "say_team", NULL};
	char first[32];
	size_t end, n, m;
	int i;
	while (*dc)
	{
		end = Key_CmdLineEnd(dc);
		for (n = 0; n < end && (dc[n] == ' ' || dc[n] == '\t' || dc[n] == '\r'); n++)
			;
		m = 0;
		if (n < end && dc[n] == '"')	//review 3: `bind JOY1 "impulse" "10"` keeps its quotes
			for (n++; n < end && dc[n] != '"'; n++)
				first[m < sizeof(first)-1 ? m++ : m] = dc[n];
		else if (!(n+1 < end && dc[n] == '/' && dc[n+1] == '/'))
			for (; n < end && dc[n] != ' ' && dc[n] != '\t' && dc[n] != '\r'; n++)
				first[m < sizeof(first)-1 ? m++ : m] = dc[n];
		first[m] = 0;
		if (*first)
		{
			for (i = 0; ui[i]; i++)
				if (!Q_strcasecmp(first, ui[i]))
					break;
			if (!ui[i])
				return true;
		}
		dc += end;
		if (*dc)
			dc++;
	}
	return false;
}

/*FTESurf Patch 1694 review 2: a controller key whose press counted keeps counting every input frame
  (CL_AccumlateInput) while its release command is pending on any device -- review 3: not a separate held flag, as
  the focus-loss release-all reaches device 0 only and the action stays held in game.*/
static qbyte padheld[K_MAX][MAX_INDEVS];	//review 4: per device, cleared by that device's key-up at the top of
qboolean Key_PadHeld(void)				//Key_Event, so a key-up csqc swallows cannot leave a stale count
{
	static const int ranges[3][2] = {{K_JOY1, K_JOY32}, {K_AUX1, K_AUX16}, {K_GP_DIAMOND_DOWN, K_GP_UNKNOWN}};
	int r, k, d;
	for (r = 0; r < 3; r++)
		for (k = ranges[r][0]; k <= ranges[r][1]; k++)
			for (d = 0; d < MAX_INDEVS; d++)
				if (padheld[k][d] && releasecommand[k][d])
					return true;
	return false;
}

void Key_Event (unsigned int devid, int key, unsigned int unicode, qboolean down)
{
	unsigned int devbit = 1u<<devid;
	int bl, bkey;
	const char	*dc;
	char	*uc;
	char	p[16];
	int modifierstate;
	qboolean reservedgrave;
	int conkey = consolekeys[key] || ((unicode || key == '`') && (key != '`' || key_linepos>0));	//if the input line is empty, allow ` to toggle the console, otherwise enter it as actual text.
	qboolean wasdown = !!(keydown[key]&devbit);

	if (!down && key > 0 && key < K_MAX)
		padheld[key][devid%MAX_INDEVS] = 0;	/*FTESurf Patch 1694 review 4: before anything can swallow the key-up*/
	key_fromqc = false;	/*a QC error can leave Key_Console by longjmp (pr_menu.c PF_SubConInput)*/
	if (key_pasteanswer && key == key_pasteanswer)
	{
		qboolean IN_RealKeyDown(void);
		if (down && !IN_RealKeyDown())
			return;
		key_pasteanswer = 0;
	}

//	Con_Printf ("%i : %i : %i\n", key, unicode, down); //@@@

	//bug: two of my keyboard doesn't fire release events if the other shift is already pressed (so I assume this is a common thing).
	//hack around that by just force-releasing eg left if right is pressed, but only on inital press to avoid potential infinite loops if the state got bad.
	//ctrl+alt don't seem to have the problem.
	if (key == K_LSHIFT && !keydown[K_LSHIFT] && keydown[K_RSHIFT])
		Key_Event(devid, K_RSHIFT, 0, false);
	if (key == K_RSHIFT && !keydown[K_RSHIFT] && keydown[K_LSHIFT])
		Key_Event(devid, K_LSHIFT, 0, false);

	modifierstate = KeyModifier(keydown[K_LSHIFT]|keydown[K_RSHIFT], keydown[K_LALT]|keydown[K_RALT], keydown[K_LCTRL]|keydown[K_RCTRL], devbit);

	if (down)
		keydown[key] |= devbit;
	else
		keydown[key] &= ~devbit;

	if (down)
	{
//		if (key >= 200 && !keybindings[key])	//is this too annoying?
//			Con_Printf ("%s is unbound, hit F4 to set.\n", Key_KeynumToString (key) );
	}

	if (key == K_LSHIFT || key == K_RSHIFT)
	{
		shift_down = keydown[K_LSHIFT]|keydown[K_RSHIFT];
	}

	if ((key == K_ESCAPE  && (shift_down        &devbit)) ||
		(key == K_GP_MENU && (keydown[K_GP_VIEW]&devbit)))
	{
		extern cvar_t con_stayhidden;
		if (down && con_stayhidden.ival < 2)
		{
			if (!Key_Dest_Has(kdm_console))	//don't toggle it when the console is already down. this allows typing blind to not care if its already active.
				Con_ToggleConsole_Force();
			return;
		}
	}

	//FTESurf Patch 898: ALT+ENTER toggles fullscreen before CSQC, the menus or the console see it.
	//`bind enter say` fills every modifier slot, so only an ALT+ENTER bind that differs from ENTER's
	//counts as the user's own. The toggle's window rebuild (and any focus change) clears keydown[] with
	//ALT still held, so on Windows the thread's key state is asked too -- nothing synthetic, nothing to stick.
	if (key == K_ENTER && in_altenter.ival)
	{
		qboolean alt = !!(modifierstate & KEY_MODIFIER_ALT);
#ifdef _WIN32
		if (!alt)
		{
			qboolean INS_AltHeld (void);
			alt = INS_AltHeld();
			if (alt)
				modifierstate |= KEY_MODIFIER_ALT;	//so a player's own ALT+ENTER bind is the one that runs
		}
#endif
		if (alt)
		{
			const char *ab = keybindings[K_ENTER][KEY_MODIFIER_ALT], *pb = keybindings[K_ENTER][0];
			if (!ab || !*ab || (pb && !strcmp(ab, pb)))
			{
				if (down && !wasdown)
				{
					Con_DPrintf("ALT+ENTER: fullscreen_toggle\n");
					Cbuf_AddText("fullscreen_toggle\n", RESTRICT_LOCAL);
				}
				return;
			}
		}
	}

	// Keep unshifted grave reserved unless CSQC has an active text field that claims it.
	// The physical grave key can carry a letter, e.g. Russian yo. Shift+Escape still forces the console.
	reservedgrave = (key == '`' && !shift_down);
	if (!Key_Dest_Has(~kdm_game) && (!down || key != K_ESCAPE || !shift_down) &&
		(!reservedgrave
#ifdef CSQC_DAT
		 || (down && CSQC_ConsoleKeyText())
#endif
		))
	{
#ifdef CSQC_DAT
		if (CSQC_KeyPress(key, unicode, down, devid))
		{
			// A panel may take the event, but a gameplay press still needs its release.
			if (down || Key_WeaponKey(key) < 0 || !weaponmouseheld[Key_WeaponKey(key)][devid%MAX_INDEVS])
				return;
		}
#endif
#ifdef VM_CG
		if (!reservedgrave && q3 && q3->cg.KeyPressed(key, unicode, down))
			return;
#endif
	}
	else if (!down && key)
	{
#ifdef CSQC_DAT
		//csqc should still be told of up events. note that there's some filering to prevent notifying about events that it shouldn't receive (like all the up events when typing at the console).
		CSQC_KeyPress(key, unicode, down, devid);
#endif
	}

//
// handle escape specialy, so the user can never unbind it
//
	if (key == K_ESCAPE)
	{
		if (!Key_Dest_Has(~kdm_game))
		{
#ifdef VM_UI
//			if (UI_KeyPress(key, unicode, down))	//Allow the UI to see the escape key. It is possible that a developer may get stuck at a menu.
//				return;
#endif
		}

		if (!down)
		{
			if (Key_Dest_Has(kdm_prompt) || (Key_Dest_Has(kdm_menu) && !Key_Dest_Has(kdm_console|kdm_cwindows)))
				Menu_KeyEvent (false, devid, key, unicode);
			return;
		}

		//nettest: when the Ctrl+F find bar is open, Esc closes IT (not the console). Must live here -
		//Esc is consumed in Key_Event, before the per-console Key_Console dispatch ever runs.
		if (con_findmode && Key_Dest_Has(kdm_console|kdm_cwindows))
		{
			con_findmode = false;
			if (con_current)
			{
				con_current->flags &= ~CONF_KEEPSELECTION;
				con_current->selstartline = con_current->selendline = NULL;
				Con_Footerf(con_current, false, "");
			}
			return;
		}

		if (Key_Dest_Has(kdm_prompt))
			Menu_KeyEvent (true, devid, key, unicode);
		else if (Key_Dest_Has(kdm_console))
		{
			Key_Dest_Remove(kdm_console);
			Key_Dest_Remove(kdm_cwindows);
			if (!cls.state && !Key_Dest_Has(~kdm_game))
				M_ToggleMenu_f ();
		}
		else if (Key_Dest_Has(kdm_cwindows))
		{
			if (con_curwindow && con_curwindow->buttonsdown == CB_CLOSE)
				con_curwindow->buttonsdown = CB_NONE;
			Key_Dest_Remove(kdm_cwindows);
			if (!cls.state && !Key_Dest_Has(~kdm_game))
				M_ToggleMenu_f ();
		}
		else if (Key_Dest_Has(kdm_menu))
			Menu_KeyEvent (true, devid, key, unicode);
		else if (Key_Dest_Has(kdm_message))
		{
			Key_Dest_Remove(kdm_message);
			if (chat_buffer)
				chat_buffer[0] = 0;
			chat_bufferpos = 0;
		}
		else
			M_ToggleMenu_f ();
		return;
	}

//
// key up events only generate commands if the game key binding is
// a button command (leading + sign).  These will occur even in console mode,
// to keep the character from continuing an action started before a console
// switch.  Button commands include the keynum as a parameter, so multiple
// downs can be matched with ups
//
	if (!down)
	{
		if (Key_Dest_Has(kdm_console|kdm_cwindows))
		{
			console_t *con;
			if (Key_Dest_Has(kdm_console))
				con = con_current;
			else if (Key_Dest_Has(kdm_cwindows))
				con = con_curwindow;
			else
				con = NULL;
			if (con_mouseover && ((key >= K_MOUSE1 && key <= K_MWHEELDOWN) || key == K_TOUCH))
				con = con_mouseover;
			if (con_curwindow && con_curwindow != con)
				con_curwindow->buttonsdown = CB_NONE;
			if (con)
			{
				con->mousecursor[0] = mousecursor_x - ((con->flags & CONF_ISWINDOW)?con->wnd_x+8:0);
				con->mousecursor[1] = mousecursor_y - ((con->flags & CONF_ISWINDOW)?con->wnd_y:0);
				Key_ConsoleRelease(con, key, unicode);
			}
		}
		if (Key_Dest_Has(kdm_menu|kdm_prompt))
			Menu_KeyEvent (false, devid, key, unicode);

#ifdef CSQC_DAT
		if (Key_WeaponKey(key) >= 0)
			weaponmouseheld[Key_WeaponKey(key)][devid%MAX_INDEVS] = false;
#endif
		uc = releasecommand[key][devid%MAX_INDEVS];
		if (uc)	//this wasn't down, so don't crash on bad commands.
		{
			releasecommand[key][devid%MAX_INDEVS] = NULL;
			Cbuf_AddText (uc, releasecommandlevel[key][devid%MAX_INDEVS]);
			Z_Free(uc);
		}
		return;
	}

//
// during demo playback, most keys bring up the main menu
//
	if (cls.demoplayback && cls.demoplayback != DPB_MVD && conkey && !Key_Dest_Has(~kdm_game))
	{
		dc = keybindings[key][modifierstate];
		if (!dc || (strcmp(dc, "toggleconsole") && strncmp(dc, "+show", 5) && strncmp(dc, "demo_", 5)))
		{
			extern cvar_t cl_demospeed;
			switch (key)
			{	//these keys don't force the menu to appear while playing the demo reel
			case K_LSHIFT:
			case K_RSHIFT:
			case K_LALT:
			case K_RALT:
			case K_LCTRL:
	//		case K_RCTRL:
				break;
			//demo modifiers...
			case K_DOWNARROW:
			case K_GP_DPAD_DOWN:
				Cvar_SetValue(&cl_demospeed, max(cl_demospeed.value - 0.1, 0));
				Con_Printf("playback speed: %g%%\n", cl_demospeed.value*100);
				return;
			case K_UPARROW:
			case K_GP_DPAD_UP:
				Cvar_SetValue(&cl_demospeed, min(cl_demospeed.value + 0.1, 10));
				Con_Printf("playback speed: %g%%\n", cl_demospeed.value*100);
				return;
			case K_LEFTARROW:
			case K_GP_DPAD_LEFT:
				Cbuf_AddText("demo_jump -10", RESTRICT_LOCAL);	//expensive.
				return;
			case K_RIGHTARROW:
			case K_GP_DPAD_RIGHT:
				Cbuf_AddText("demo_jump +10", RESTRICT_LOCAL);
				return;
			//any other key
			default:
				M_ToggleMenu_f ();
				return;
			}
		}
	}

	//prompts get the first chance
	if (Key_Dest_Has(kdm_prompt))
	{
		if (key < K_F1 || key > K_F15)
		{	//function keys don't get intercepted by the menu...
			Menu_KeyEvent (true, devid, key, unicode);
			return;
		}
	}

//
// if not a consolekey, send to the interpreter no matter what mode is
//
	if (/*conkey &&*/Key_Dest_Has(kdm_console|kdm_cwindows))
	{
		console_t *con = Key_Dest_Has(kdm_console)?con_current:con_curwindow;
		if ((con_mouseover||!Key_Dest_Has(kdm_console)) && ((key >= K_MOUSE1 && key <= K_MWHEELDOWN)||key==K_TOUCH))
			con = con_mouseover;
		if (con)
		{
			con->mousecursor[0] = mousecursor_x - ((con->flags & CONF_ISWINDOW)?con->wnd_x+8:0);
			con->mousecursor[1] = mousecursor_y - ((con->flags & CONF_ISWINDOW)?con->wnd_y:0);
			if (Key_Console (con, key, unicode))
				return;
		}
		else
			Key_Dest_Remove(kdm_cwindows);

	}

	// Keep function-key shortcuts live except while choosing a new binding.
	if (Key_Dest_Has(kdm_menu))
	{
		if (key < K_F1 || key > K_F15 || MP_CapturingBind(key))
		{
			Menu_KeyEvent (true, devid, key, unicode);
			return;
		}
	}
	if (Key_Dest_Has(kdm_message))
	{
		Key_Message (key, unicode);
		return;
	}

	if (Key_Dest_Has(kdm_centerprint))
		if (Key_Centerprint(key, unicode, devid))
			return;

	//anything else is a key binding.

	/*don't auto-repeat binds as it breaks too many scripts*/
	if (down && wasdown)
		return;

	//first player is normally assumed anyway.
	if (cl_forceseat.ival>0)
		Q_snprintfz (p, sizeof(p), "p %i ", cl_forceseat.ival);
	else if (devid)
		Q_snprintfz (p, sizeof(p), "p %i ", devid+1);
	else
		*p = 0;

	// A gameplay override, never a write to the user's bind table.
	dc = NULL;
	bl = 0;
#ifdef CSQC_DAT
	if (Key_WeaponKey(key) >= 0 && Key_Dest_Has(kdm_game) && !Key_Dest_Has_Higher(kdm_game) &&
	    ((key != K_MOUSE1 && key != K_MOUSE2) || !IN_Touch_MouseIsAbs(devid)) && CSQC_WeaponMouse())
	{
		dc = (key == K_MOUSE1 || key == K_GP_RIGHT_TRIGGER) ? "+attack" : "+attack2";
		bl = RESTRICT_LOCAL;
		weaponmouseheld[Key_WeaponKey(key)][devid%MAX_INDEVS] = true;
	}
#endif
	//try bindmaps if they're set
	if (key_bindmaps[0] && (!dc || !*dc))
	{
		dc = keybindings[key][key_bindmaps[0]];
		bl = bindcmdlevel[key][key_bindmaps[0]];
	}
	if (key_bindmaps[1] && (!dc || !*dc))
	{
		dc = keybindings[key][key_bindmaps[1]];
		bl = bindcmdlevel[key][key_bindmaps[1]];
	}

	//regular ctrl_alt_shift_foo binds
	if (!dc || !*dc)
	{
		dc = keybindings[key][modifierstate];
		bl = bindcmdlevel[key][modifierstate];
	}

	bkey = key;
	if (!dc || !*dc)
	{
		bl = RESTRICT_LOCAL;
		//I've split some keys in the past. Some keys won't be known to csqc/menuqc/configs or whatever so we instead remap them to something else to prevent them from being dead-by-default.
		//csqc key codes may even have no standard keycode so cannot easily be bound from qc.
		switch(key)
		{
		//left+right alts/etc got split
		//the generic name maps to the left key, so the right key needs to try the left
		case K_RALT:
			bkey = K_LALT;
			break;
		case K_RCTRL:
			bkey = K_LCTRL;
			break;
		case K_RSHIFT:
			bkey = K_LSHIFT;
			break;
		case K_RWIN:
			bkey = K_LWIN;
			break;

		//FTESurf Patch 2689: the menu writes the controller's default binds, so one that was cleared there does nothing.
		//Only the way to the menu stays.
		case K_GP_START:
		case K_GP_GUIDE:			dc = "togglemenu";		goto defaultedbind;
		default:
			break;
		}

		dc = keybindings[bkey][modifierstate];
		bl = bindcmdlevel[bkey][modifierstate];
	}

defaultedbind:
	if (key == K_TOUCH || (key == K_MOUSE1 && IN_Touch_MouseIsAbs(devid)))
	{
		const char *button = SCR_ShowPics_ClickCommand(mousecursor_x, mousecursor_y, key == K_TOUCH);
		if (!button && cl.mouseplayerview && cl.mousenewtrackplayer>=0)
			Cam_Lock(cl.mouseplayerview, cl.mousenewtrackplayer);
		if (button)
		{
			dc = button;
			bl = RESTRICT_INSECURE;
		}
		else
		{
			int bkey = Sbar_TranslateHudClick();
			if (bkey)
			{
				dc = keybindings[bkey][modifierstate];
				bl = bindcmdlevel[bkey][modifierstate];
			}
			else if (!Key_MouseShouldBeFree())
				return;
		}
		IN_Touch_BlockGestures(devid);
	}
	if (key == K_TOUCHTAP && !dc)
	{	//convert to mouse1 or mouse2 when touchstrafe is on and touchtap is unbound
		bkey = IN_Touch_Fallback(devid);
		if (bkey)
		{
			dc = keybindings[bkey][modifierstate];
			bl = bindcmdlevel[bkey][modifierstate];
		}
	}

	if (dc)
	{
		/*FTESurf Patch 1694: a controller button that ran a bind in game*/
		if ((key >= K_JOY1 && key <= K_JOY32) || (key >= K_AUX1 && key <= K_AUX16) ||
		    (key >= K_GP_DIAMOND_DOWN && key <= K_GP_UNKNOWN))
		{	//review 5: a + bind runs with " <key>" appended (below), so an empty last command runs the key number --
			//judged so only where an alias of that name exists (review 6: else `+showscores;` is no play)
			const char *num = va("%i", bkey);
			int tl = strlen(dc);	//Patch 2290: judged on the text that runs ("+cmd;" runs as "+cmd <key>", below)
			while (tl > 1 && (dc[tl-1] == ';' || dc[tl-1] == ' ' || dc[tl-1] == '\t'))
				tl--;
			if (memchr(dc, ';', tl))
				tl = strlen(dc);
			padheld[key][devid%MAX_INDEVS] = Key_PadBindPlays((dc[0] == '+' && Cmd_AliasExist(num, bl)) ? va("%.*s %s", tl, dc, num) : dc);
			if (padheld[key][devid%MAX_INDEVS])
				CL_PadInput();
		}
		if (dc[0] == '+')
		{
			/*FTESurf Patch 1646: this key's own fresh press (not its repeat, not a plugin's event);
			  cl_input.c's KeyDown takes the note.  The wheel, gamepad buttons and touch call Key_Event
			  directly, so the test is "not synthetic", not IN_RealKeyDown.*/
			qboolean IN_SynthKeyDispatch(void);
			int dl = strlen(dc);
			if (!wasdown && !IN_SynthKeyDispatch())
				CL_DirectPress(dc, bkey, bl);
			/*FTESurf Patch 2290: a single command with trailing ';' or blanks ("+jump;") gets the key number itself,
			  not a stray "<key>" command after it, so its press and release track the key*/
			while (dl > 1 && (dc[dl-1] == ';' || dc[dl-1] == ' ' || dc[dl-1] == '\t'))
				dl--;
			if (memchr(dc, ';', dl))
				dl = strlen(dc);
			uc = va("-%s%.*s %i\n", p, dl-1, dc+1, bkey);
			dc = va("+%s%.*s %i\n", p, dl-1, dc+1, bkey);
		}
		else
		{
			uc = NULL;
			dc = va("%s%s\n", p, dc);
		}
	}
	else
		uc = NULL;

	//don't mess up if we ran out of devices, just silently release the one that it conflicted with (and only if its in conflict).
	if (releasecommand[key][devid%MAX_INDEVS] && (!uc || strcmp(uc, releasecommand[key][devid%MAX_INDEVS])))
	{
		Cbuf_AddText (releasecommand[key][devid%MAX_INDEVS], releasecommandlevel[key][devid%MAX_INDEVS]);
		Z_Free(releasecommand[key][devid%MAX_INDEVS]);
		releasecommand[key][devid%MAX_INDEVS] = NULL;
	}
	if (dc)
		Cbuf_AddText (dc, bl);
	if (uc)
		releasecommand[key][devid%MAX_INDEVS] = Z_StrDup(uc);
	releasecommandlevel[key][devid%MAX_INDEVS] = bl;
}

/*
===================
Key_ClearStates
===================
*/
void Key_ClearStates (void)
{
	int		i;
	void IN_RealKeysLost(void);	/*FTESurf Patch 625 (in_generic.c)*/

#ifdef CSQC_DAT
	int m, key;
	for (m = 0; m < countof(weaponkeys); ++m)
	{
		key = weaponkeys[m];
		for (i = 0; i < MAX_INDEVS; ++i)
		{
			if (!weaponmouseheld[m][i])
				continue;
			weaponmouseheld[m][i] = false;
			if (releasecommand[key][i])
			{
				Cbuf_AddText(releasecommand[key][i], releasecommandlevel[key][i]);
				Z_Free(releasecommand[key][i]);
				releasecommand[key][i] = NULL;
			}
		}
	}
#endif
	for (i=0 ; i<K_MAX ; i++)
		keydown[i] = 0;
	IN_RealKeysLost();
}
