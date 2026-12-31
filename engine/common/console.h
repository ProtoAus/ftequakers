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
//
// console
//

#define MAXCONCOLOURS 16
typedef struct {
	float fr, fg, fb;
} consolecolours_t;

extern consolecolours_t consolecolours[MAXCONCOLOURS];

#define MAXQ3COLOURS 10
extern conchar_t q3codemasks[MAXQ3COLOURS];

#define CON_LONGCHAR_MASK	(CON_LONGCHAR|CON_RICHFORECOLOUR)

#define CON_NONCLEARBG		0x00800000	//disabled if CON_RICHFORECOLOUR
#define CON_HALFALPHA		0x00400000	//disabled if CON_RICHFORECOLOUR
#define CON_LINKSPECIAL		0x00200000	//disabled if CON_RICHFORECOLOUR
#define CON_LONGCHAR		0x00100000	//flags (other than hidden) are found in the following conchar. disabled if CON_RICHFORECOLOUR
#define CON_HIDDEN			0x00080000
#define CON_BLINKTEXT		0x00040000
#define CON_2NDCHARSETTEXT	0x00020000
#define CON_RICHFORECOLOUR	0x00010000	//if set, the upper 3 nibbles are r4g4b4. background is clear, halfalpha is ignored.
//#define CON_HIGHCHARSMASK	0x00000080 // Quake's alternative mask

#define CON_FLAGSMASK		0xFFFF0000
#define CON_CHARMASK		0x0000FFFF

#define CON_FGMASK			0x0F000000
#define CON_BGMASK			0xF0000000
#define CON_FGSHIFT 24		//second highest nibble
#define CON_BGSHIFT 28		//high nibble
#define CON_RICHFOREMASK	0xFFF00000
#define CON_RICHBSHIFT 20	//
#define CON_RICHGSHIFT 24
#define CON_RICHRSHIFT 28	//high nibble

#define CON_WHITEMASK		0x0F000000 // must be constant. things assume this

#define CON_DEFAULTCHAR		(CON_WHITEMASK | 32)

#define CON_LINKSTART		(CON_LINKSPECIAL | CON_HIDDEN | '[')
#define CON_LINKEND			(CON_LINKSPECIAL | CON_HIDDEN | ']')

// RGBI standard colors
#define COLOR_BLACK			0
#define COLOR_DARKBLUE		1
#define COLOR_DARKGREEN		2
#define COLOR_DARKCYAN		3
#define COLOR_DARKRED		4
#define COLOR_DARKMAGENTA	5
#define COLOR_BROWN			6
#define COLOR_GREY			7
#define COLOR_DARKGREY		8
#define COLOR_BLUE			9
#define COLOR_GREEN			10
#define COLOR_CYAN			11
#define COLOR_RED			12
#define COLOR_MAGENTA		13
#define COLOR_YELLOW		14
#define COLOR_WHITE			15

#define S_COLOR_BLACK	"^0"
#define S_COLOR_RED		"^1"
#define S_COLOR_GREEN	"^2"
#define S_COLOR_YELLOW	"^3"
#define S_COLOR_BLUE	"^4"
#define S_COLOR_CYAN	"^5"
#define S_COLOR_MAGENTA	"^6"
#define S_COLOR_WHITE	"^7"
#define S_COLOR_TRANS	"^8"
#define S_COLOR_GRAY	"^9"

#define CON_DEFAULT "^&--"
#define CON_WARNING "^&E0"
#define CON_ERROR   "^&C0"
#define CON_NOTICE  "^&-1"
#if defined(_DEBUG) || defined(FTE_TARGET_WEB)/*urgh...*/
#define CON_DEBUG	CON_WARNING __FILE__":"STRINGIFY(__LINE__)" "
#endif

#define isextendedcode(x) ((x >= '0' && x <= '9') || (x >= 'A' && x <= 'F') || x == '-')
#define ishexcode(x) ((x >= '0' && x <= '9') || (x >= 'A' && x <= 'F') || (x >= 'a' && x <= 'f'))

#define CONL_CENTERED	(1u<<0)
#define CONL_NONOTIFY	(1u<<1)
#define CONL_BREAKPOINT	(1u<<2)	//red
#define CONL_EXECUTION	(1u<<3)	//yellow
/*FTESurf Patch 242: this line was printed as an error or a warning, so the
  notify overlay ages it with con_notifytime_error instead of con_notifytime.
  Set in Con_PrintCon from the CON_ERROR / CON_WARNING marker the text already
  begins with -- see the essay there for why that is the signal rather than a
  new print level.  flags is an unsigned char and bits 0-3 were in use.*/
#define CONL_ERROR		(1u<<4)
typedef struct conline_s {
	struct conline_s *older;
	struct conline_s *newer;
	unsigned short length;
	unsigned short maxlength;
	unsigned char numlines;	//updated so we scroll properly
	unsigned char flags;	
	unsigned short id;
	float time;
} conline_t;

//majority of these are mututally exclusive. the bits allow multiple.
enum
{
	CB_NONE			= 0,
	CB_SCROLL		= 1,
	CB_SCROLL_R		= 2,
	CB_CLOSE		= 3,
	CB_MOVE			= 4,
	CB_ACTIONBAR	= 5,
	CB_SELECT		= 6,
	CB_SELECTED		= 7,	//selection ended (deferred until drawing to ensure selections happen properly)
	CB_TAPPED		= 8,	//quick-tap ended (deferred until drawing to ensure selections happen properly)
	CB_SCROLLBAR	= 9,	//nettest: dragging the window scrollbar thumb (absolute positioning)
	CB_INPUTSEL		= 10,	//FTESurf Patch 1642: mouse1 held on the input line: the caret follows the mouse, selecting from inputanchor
	CB_INPUTUP		= 11,	//FTESurf Patch 1642: ...released (finished at the next draw, so a quick click still lands)
	CB_INPUTWORD	= 12,	//FTESurf Patch 1642: double-click on the input line: select the word (finished at the next draw)

	//the flags part
	CB_SIZETOP		= (1u<<27),	//FTESurf Patch 3001
	CB_STALE		= (1u<<28),	//WAS held last frame - to make sure we still do stuff when released on the same frame.
	CB_SIZELEFT		= (1u<<29),
	CB_SIZERIGHT	= (1u<<30),
	CB_SIZEBOTTOM	= (1u<<31),
#define CB_SIZEANY (CB_SIZETOP|CB_SIZELEFT|CB_SIZERIGHT|CB_SIZEBOTTOM)
};
enum
{
	CONF_HIDDEN			= 1u<<0,	/*do not show in the console list (unless active)*/
	CONF_NOTIFY			= 1u<<1,	/*text printed to console also appears as notify lines*/
	CONF_NOTIFY_BOTTOM	= 1u<<2,	/*align the bottom*/
	CONF_NOTIFY_RIGHT	= 1u<<3,
	//CONF_NOTIMES		= 1u<<4,
	CONF_KEYFOCUSED		= 1u<<5,
	CONF_ISWINDOW		= 1u<<6,
	CONF_NOWRAP			= 1u<<7,
	CONF_KEEPSELECTION	= 1u<<8,	//there's text selected, keep it selected.
	CONF_BACKSELECTION	= 1u<<9,	//a hint that the text was selected from the end
	CONF_FROMCSQC		= 1u<<10,	//FTESurf: csprogs printed to, drew or fed input to it: its links are csprogs' own (keys.c)
};
typedef struct console_s
{
	int id;
	int nextlineid;	//the current line being written to. so we can rewrite links etc.
	char name[128];
	char title[128];
	char prompt[128];
	char icon[MAX_QPATH];	//should really dynamically allocate this stuff.
	char backimage[MAX_QPATH];
	struct shader_s *backshader;
	float wnd_x;
	float wnd_y;
	float wnd_w;
	float wnd_h;
	int linecount;
	unsigned int flags;
	float notif_x;
	float notif_y;
	float notif_w;
	int notif_l;
	float notif_fade;		// will be transparent for this long when fading
	float notif_t;
	float notif_t_err;		//FTESurf Patch 242: ...and this long for a CONL_ERROR line.
	int notif_style;		//FTESurf Patch 242: 0 oldest-first, 1 newest-first, 2 newest-first from the bottom.
	qboolean pendingerror;	//FTESurf Patch 242: the text being printed began with an error/warning
							//marker, and the line it lands on is not finished yet.  Lives on the
							//console rather than in a local because Con_Printf need not end in '\n'.
	int maxlines;
	conline_t *oldest;
	conline_t *current;		// line where next message will be printed
	int		x;				// offset in current line for next print
	int		cr;				// last char printed was a carrage return so the next char printed will wipe the line.
	conline_t *display;		// bottom of console displays this line
	float	displayscroll;	// to try to handle smoother scrolling.
	int		displayoffset;	// horizontal offset
	int		vislines;		// pixel lines
	int		linesprinted;	// for notify times
	qboolean unseentext;
	unsigned parseflags;
	conchar_t defaultcharbits;
	int		commandcompletion;	//allows tab completion of quake console commands

	//WARNING: note that links do NOT represent any sort of security. text can be inserted from anywhere. Its fine to use such things for context, but don't treat them as sescure.
	int				(*linebuffered) (struct console_s *con, const char *line);	//if present, called on enter, causes the standard console input to appear. return 2 to not save the line in history.
	qboolean		(*redirect) (struct console_s *con, unsigned int unicode, int key);	//if present, called every character.
	qboolean		(*mouseover)(struct console_s *con, char **out_tiptext, struct shader_s **out_shader);
	qboolean		(*close) (struct console_s *con, qboolean force);
	void			*userdata;		//user context
	conline_t		*userline;	//editor cursor line
	unsigned int	useroffset;	//editor cursor offset

	conline_t		*highlightline;	//used for highlights (this line gets flagged)
	conline_t	*completionline;	//temp text at the bottom of the console
	conline_t	*footerline;	//temp text at the bottom of the console
	conline_t	*selstartline, *selendline;
	unsigned int	selstartoffset, selendoffset;
	float mousedown[2];	//x,y position that the current buttons were clicked.
	unsigned int buttonsdown;
	int closekey;		//pointer key that armed CB_CLOSE
	float mousecursor[2];	//x,y
	float mousedowntime;	//time mouse1 last went down, to detect double-clicks
	qboolean mouseoninput;	//FTESurf Patch 1642: the last draw put the input line under the mouse
	int inputorigin;		//FTESurf Patch 1642: ...and drew its first character at this pixel x
	int inputanchor;		//FTESurf Patch 1642: where a CB_INPUTSEL drag selects from; -1 = the press point
	float wnd_restore[4];	//FTESurf Patch 3001: x y w h before the title bar was double-clicked; [2] 0 = none

	struct console_s *next;
} console_t;

extern	console_t	*con_head;
extern	console_t	*con_curwindow;		// refers to a windowed console
extern	console_t	*con_current;		// point to either con_main or con_chat
extern	console_t	*con_mouseover;

extern	console_t	*con_chat;

//shared between console and keys.
//really the console input should be in console.c instead of keys.c I suppose.
#define		MAXCMDLINE	8192
#define		CON_EDIT_LINES_MASK ((1<<8)-1)
extern	unsigned char	*key_lines[CON_EDIT_LINES_MASK+1];
extern	int		edit_line;
extern	int		key_linepos;
extern	int		key_selanchor;	//FTESurf Patch 1642: the input line's selection runs from here to key_linepos; -1 = none
extern	double	key_caretmoved;	//FTESurf Patch 1642: realtime of the last edit or caret move
extern	int		history_line;

//extern int con_totallines;
extern qboolean con_initialized;
extern qbyte *con_chars;

void Con_DrawCharacter (int cx, int line, int num);

void Con_CheckResize (void);
void Con_ForceActiveNow(void);
void Con_Init (void);
void Con_Shutdown (void);
void Con_History_Save(void);
void Con_History_Load(void);
struct font_s;
void Con_DrawOneConsole(console_t *con, qboolean focused, struct font_s *font, float fx, float fy, float fsx, float fsy, float lineagelimit);
void Con_DrawConsole (int lines, qboolean noback);
/*
FTESurf Patch 211: the windowed console's two variable sizes, with ONE speller each.

Both were bare 8/16/24 literals typed into console.c (which draws the bar and the
scrollbar) and independently into keys.c (which decides where you clicked). They
have to agree, and when they do not the failure is silent -- a title bar that
draws at one height and is grabbable at another, with nothing in any log to say
so. CON_WNDBORDER is the third size and is deliberately still a constant: it is
the left inset, and it is the origin mousecursor[] is measured from, so it is
layout rather than a hit target.

FTESurf Patch 213 adds the third accessor. The resize grips used to be
CON_WNDBORDER too, which is why they could not be widened without moving the
text inset with them.
*/
int Con_WindowTitleHeight(void);	//title bar height, in virtual pixels
int Con_WindowScrollWidth(void);	//scrollbar strip width, in virtual pixels
int Con_WindowGripSize(void);		//right/bottom resize grips, in virtual pixels
//FTESurf Patch 3001 (con_window_clean 2): any edge resizes, the typing line is a box of its own
qboolean Con_WindowPlain(void);
int Con_WindowInset(void);		//what the right and bottom edges take from the inside
unsigned int Con_WindowEdge(struct console_s *w, float x, float y);	//CB_SIZE* under a point measured from the window's corner
float Con_WindowTrackHeight(struct console_s *w);	//the scrollbar's, and the log's
void Con_WindowMinSize(float *w, float *h);
void Con_WindowSettled(struct console_s *w);	//a drag ended
void Con_WindowFull(struct console_s *w);	//fill the screen, or go back
int Con_CompletionRowAt(console_t *con, float x, float y);	//FTESurf Patch 846: popup row under a point
int Con_CompletionPopupRows(console_t *con, float *x, float *y, float *rowh);
#define CON_WNDBORDER 8
void Con_ExpandConsoleSelection(console_t *con);
char *Con_CopyConsole(console_t *con, qboolean nomarkup, qboolean onlyiflink, qboolean forceutf8);
void Con_Print (const char *txt);
void Con_CenterPrint(const char *txt);
void Con_PrintFlags(const char *text, unsigned int setflags, unsigned int clearflags);
#ifdef HAVE_CLIENT
void Con_HexDump(qbyte *packet, size_t len, size_t badoffset, size_t stride);
#endif
void VARGS Con_Printf (const char *fmt, ...) LIKEPRINTF(1);
void VARGS Con_TPrintf (translation_t text, ...);
void VARGS Con_DPrintf (const char *fmt, ...) LIKEPRINTF(1);	//developer>=1, for stuff that's probably actually slightly useful
void VARGS Con_DLPrintf (int level, const char *fmt, ...) LIKEPRINTF(2);	//developer>=2, for spammy stuff
void VARGS Con_ThrottlePrintf (float *timer, int developerlevel, const char *fmt, ...) LIKEPRINTF(3); //for spammed warnings, so they don't spam prints with every single frame/call. the timer arg should be a static local.
void VARGS Con_SafePrintf (const char *fmt, ...) LIKEPRINTF(1);
void Con_Footerf(console_t *con, qboolean append, const char *fmt, ...) LIKEPRINTF(3); 
void Con_InputShowAll(conchar_t *c, conchar_t *end);	//FTESurf: the input line, drawn and measured whole
const char *Con_EscapeConsoleMarkup(const char *text, char *out, size_t outsize);
const char *Con_LinkSafeName(const char *name, char *out, size_t outsize);	//FTESurf: a name inside a link the engine makes
void Con_Clear_f (void);
void Con_DrawNotify (void);
void Con_ClearNotify (void);
void Con_ToggleConsole_f (void);//note: allows csqc to intercept the toggleconsole
void Con_ToggleConsole_Force(void);

int Con_ExecuteLine(console_t *con, const char *line);	//takes normal console commands
int Con_Navigate(console_t *con, const char *line);		//special webbrowser hacks

vfsfile_t *Con_POpen(const char *conname);
void Con_CycleConsole (void);
int Con_IsActive (console_t *con);
void Con_Destroy (console_t *con);
void Con_ClearCon(console_t *con);
qboolean Con_SearchText(console_t *con, const char *text, int dir);	//nettest: Ctrl+F find-in-scrollback
void Con_SetActive (console_t *con);
qboolean Con_NameForNum(int num, char *buffer, int buffersize);
console_t *Con_FindConsole(const char *name);
console_t *Con_Create(const char *name, unsigned int flags);
console_t *Con_GetMain(void); //retrieves the main console (creating it if needed)
void Con_PrintCon (console_t *con, const char *txt, unsigned int parseflags);
qboolean Con_InsertConChars (console_t *con, conline_t *line, int offset, conchar_t *c, int len);
conline_t *Con_ResizeLineBuffer(console_t *con, conline_t *old, unsigned int length);
void Con_FlushBackgrounds(void);

void Con_NotifyBox (char *text);	// during startup for sound / cd warnings

#ifdef CRAZYDEBUGGING
#define TRACE(x) Sys_Printf x
#else
#define TRACE(x)
#endif
