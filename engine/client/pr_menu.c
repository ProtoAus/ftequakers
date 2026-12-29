#include "quakedef.h"

#include "pr_common.h"
#include "shader.h"
#include "snd_vis.h"
#include "r_latewarp.h"
#include "qkupdate.h"

#ifdef GLQUAKE
#include "glquake.h"
#endif

#if defined(MENU_DAT) || defined(CSQC_DAT)
#include "cl_master.h"

//MP_MouseMove(mx, my, mouse->qdeviceid)

static qbyte mpkeysdown[K_MAX/8];
extern qboolean csqc_dp_lastwas3d;

void M_Init_Internal (void);
void M_DeInit_Internal (void);

extern unsigned int r2d_be_flags;
static unsigned int PF_SelectDPDrawFlag(pubprogfuncs_t *prinst, int flag)
{
	if (r_refdef.warndraw)
	{
		if (!*r_refdef.rt_destcolour[0].texname)
		{
			r_refdef.warndraw = false; //don't spam too much
			PR_RunWarning(prinst, "Detected attempt to draw to framebuffer where framebuffer is not valid\n");
		}
	}
#ifdef CSQC_DAT
	csqc_dp_lastwas3d = false;	//for compat with dp's stupid beginpolygon
#endif

	//flags:
	//0 = blend
	//1 = add
	//2 = modulate
	//3 = modulate*2
	flag &= 3;
	if (flag == DRAWFLAG_ADD)
		return BEF_FORCEADDITIVE;
	else
		return 0;
}

//float	drawfill(vector position, vector size, vector rgb, float alpha, float flag) = #457;
void QCBUILTIN PF_CL_drawfill (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *size = G_VECTOR(OFS_PARM1);
	float *rgb = G_VECTOR(OFS_PARM2);
	float alpha = G_FLOAT(OFS_PARM3);
	int flag = prinst->callargc >= 5?G_FLOAT(OFS_PARM4):0;

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	R2D_FillBlock(pos[0], pos[1], size[0], size[1]);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}
//void	drawsetcliparea(float x, float y, float width, float height) = #458;
void QCBUILTIN PF_CL_drawsetcliparea (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	srect_t srect;
	if (R2D_Flush)
		R2D_Flush();

#ifdef CSQC_DAT
	csqc_dp_lastwas3d = false;
#endif

	srect.x = G_FLOAT(OFS_PARM0) / (float)vid.fbvwidth;
	srect.y = G_FLOAT(OFS_PARM1) / (float)vid.fbvheight;
	srect.width = G_FLOAT(OFS_PARM2) / (float)vid.fbvwidth;
	srect.height = G_FLOAT(OFS_PARM3) / (float)vid.fbvheight;
	srect.dmin = -99999;
	srect.dmax = 99999;
	//FTESurf Patch 871: GL_Set2D flips a render target's projection, so there the rows already run
	//top down. Only in coverage mode: Patch 837's graph cache flips its own clip.
	if (!(r2d_coverage && *r_refdef.rt_destcolour[0].texname && strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")))
		srect.y = (1-srect.y) - srect.height;
	Plug_NativeUI_SetClip(prinst, &srect);
	BE_Scissor(&srect);

	G_FLOAT(OFS_RETURN) = 1;
}
//void	drawresetcliparea(void) = #459;
void QCBUILTIN PF_CL_drawresetcliparea (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (R2D_Flush)
		R2D_Flush();

#ifdef CSQC_DAT
	csqc_dp_lastwas3d = false;
#endif

	Plug_NativeUI_SetClip(prinst, NULL);
	BE_Scissor(NULL);
	G_FLOAT(OFS_RETURN) = 1;
}

#define FONT_SLOTS 32
#define FONT_SIZES 16
struct {
	unsigned int owner;	//kdm_foo. whoever has an interest in this font. font is purged when this becomes 0.
	char slotname[16];
	char facename[MAX_OSPATH];
	float scale; //poop
	int outline; //argh
	unsigned int fontflags; //erk
	qboolean physicalsizes;
	int sizes;
	int size[FONT_SIZES];
	struct font_s *font[FONT_SIZES];
	struct {float height, scale; int pixels, outline; unsigned int flags;} made[FONT_SIZES];	//what font[] was loaded with
} fontslot[FONT_SLOTS];

/*FTESurf Patch 2752: every loadfont loaded all the slot's sizes over the ones already there: 28 fonts and their letters lost
  at every map change, and all of them drawn again. One that would come out the same stays (its face is the slot's: a new
  face empties the slot first).*/
static void PR_CL_LoadSlotFont(int slot, int index)
{
	float height = fontslot[slot].size[index];
	int pixels;
	if (fontslot[slot].physicalsizes && vid.rotpixelheight > 0)
		height *= (float)vid.height / vid.rotpixelheight;
	pixels = vid.height > 0 ? ((height * vid.rotpixelheight)/vid.height) + 0.5 : 0;	//as Font_LoadFont
	if (fontslot[slot].font[index])
	{
		if (fontslot[slot].made[index].height == height && fontslot[slot].made[index].pixels == pixels &&
			fontslot[slot].made[index].scale == fontslot[slot].scale && fontslot[slot].made[index].outline == fontslot[slot].outline &&
			fontslot[slot].made[index].flags == fontslot[slot].fontflags)
			return;
		Font_Free(fontslot[slot].font[index]);
	}
	fontslot[slot].made[index].height = height;
	fontslot[slot].made[index].pixels = pixels;
	fontslot[slot].made[index].scale = fontslot[slot].scale;
	fontslot[slot].made[index].outline = fontslot[slot].outline;
	fontslot[slot].made[index].flags = fontslot[slot].fontflags;
	fontslot[slot].font[index] = Font_LoadFont(fontslot[slot].facename, height, fontslot[slot].scale,
		fontslot[slot].outline, fontslot[slot].fontflags);
}

static struct font_s *PR_CL_ChooseFont(float *fontsel, float szx, float szy)
{
	int fontidx = 0;	//default by default...
	struct font_s *font = font_default;
	float pixelheight = vid.height > 0 ? (szy * vid.rotpixelheight) / vid.height : szy;

	if (fontsel)
	{
		fontidx = *fontsel;
	}

	if (fontidx >= 0 && fontidx < FONT_SLOTS)
	{
		int i;
		float j, fontdiff = 10000;
		// Match the actual physical bake, including rounding of virtual ladders.
		for (i = 0; i < fontslot[fontidx].sizes; i++)
		{
			if (!fontslot[fontidx].font[i])
				continue;
			j = fabsf(pixelheight - Font_CharPHeight(fontslot[fontidx].font[i]));
			if (j < fontdiff)
			{
				fontdiff = j;
				font = fontslot[fontidx].font[i];
			}
		}
	}
	return font;
}
void PR_CL_BeginString(pubprogfuncs_t *prinst, float vx, float vy, float szx, float szy, float *px, float *py)
{
	world_t *world = prinst->parms->user;
	struct font_s *font;
	if (world->g.drawfontscale && (world->g.drawfontscale[0] || world->g.drawfontscale[1]))
	{
		szx *= world->g.drawfontscale[0];
		szy *= world->g.drawfontscale[1];
	}
	font = PR_CL_ChooseFont(world->g.drawfont, szx, szy);
	Font_BeginScaledString(font, vx, vy, szx, szy, px, py);
}
int PR_findnamedfont(const char *name, qboolean isslotname)
{
	int i;
	if (isslotname)
	{
		for (i = 0; i < FONT_SLOTS; i++)
		{
			if (!stricmp(fontslot[i].slotname, name))
				return i;
		}
	}
	else
	{
		for (i = 0; i < FONT_SLOTS; i++)
		{
			if (!stricmp(fontslot[i].facename, name))
				return i;
		}
	}
	return -1;
}
int PR_findunusedfont(void)
{
	int i;
	//don't find slot 0.
	for (i = FONT_SLOTS; i-- > 1; )
	{
		if (!*fontslot[i].slotname && !*fontslot[i].facename)
			return i;
	}
	return -1;
}
//purgeowner is the bitmask of owners that are getting freed.
//if purgeowner is 0, fonts will get purged
void PR_ReleaseFonts(unsigned int purgeowner)
{
	int i, j;

	for (i = 0; i < FONT_SLOTS; i++)
	{
		if (!fontslot[i].owner)	//FTESurf Patch 2752: this was the wrong way round, so nothing was ever given back
			continue;	//already free
		fontslot[i].owner &= ~purgeowner;
		if (fontslot[i].owner)
			continue;	//still owned by someone

		for (j = 0; j < fontslot[i].sizes; j++)
		{
			if (fontslot[i].font[j])
				Font_Free(fontslot[i].font[j]);
			fontslot[i].font[j] = NULL;
		}

		fontslot[i].sizes = 0;
		fontslot[i].slotname[0] = '\0';
		fontslot[i].facename[0] = '\0';
		fontslot[i].scale = 1;
		fontslot[i].outline = 0;
	}
}
void PR_ReloadFonts(qboolean reload)
{
	int i, j;

	if (qrenderer == QR_NONE)
		reload = false;

	for (i = 0; i < FONT_SLOTS; i++)
	{
		//already not loaded
		if (!fontslot[i].owner)
			continue;

		//flush it (if loaded)
		for (j = 0; j < fontslot[i].sizes; j++)
		{
			if (fontslot[i].font[j])
				Font_Free(fontslot[i].font[j]);
			fontslot[i].font[j] = NULL;
		}
		//and reload if needed
		if (reload)
		{	//otherwise load it.
			for (j = 0; j < fontslot[i].sizes; j++)
			{
				PR_CL_LoadSlotFont(i, j);
			}
		}
	}
}
void QCBUILTIN PF_CL_findfont (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *slotname = PR_GetStringOfs(prinst, OFS_PARM0);
	G_FLOAT(OFS_RETURN) = PR_findnamedfont(slotname, true) + 1;	//return default on failure.
}
void QCBUILTIN PF_CL_loadfont (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	extern cvar_t r_font_postprocess_outline;
	const char *slotname = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *facename = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *sizestr = PR_GetStringOfs(prinst, OFS_PARM2);
	int slotnum = (prinst->callargc>3)?G_FLOAT(OFS_PARM3):-1;
	//float fix_scale = (prinst->callargc>4)?G_FLOAT(OFS_PARM4):0;
	//float fix_voffset = (prinst->callargc>5)G_FLOAT(OFS_PARM5):0;
	int i, sz;
	world_t *world = prinst->parms->user;

	G_FLOAT(OFS_RETURN) = 0;	//return default on failure.

	if (slotnum < 0 && *slotname)
		slotnum = PR_findnamedfont(slotname, true);
	else if (slotnum < 0)
		slotnum = PR_findnamedfont(facename, false);
	if (slotnum < 0)
		slotnum = PR_findunusedfont();
	if (slotnum < 0)
		return;	//eep.

	if ((unsigned)slotnum >= FONT_SLOTS)
		return;

	//if its changed, purge it.
	if (stricmp(fontslot[slotnum].slotname, slotname) || stricmp(fontslot[slotnum].facename, facename) || !fontslot[slotnum].sizes)
	{
		Q_strncpyz(fontslot[slotnum].slotname, slotname, sizeof(fontslot[slotnum].slotname));
		Q_strncpyz(fontslot[slotnum].facename, facename, sizeof(fontslot[slotnum].facename));
		for (i = 0; i < fontslot[slotnum].sizes; i++)
		{
			if (fontslot[slotnum].font[i])
				Font_Free(fontslot[slotnum].font[i]);
			fontslot[slotnum].font[i] = NULL;
		}
		fontslot[slotnum].sizes = 0;
		//its owners stay (Patch 2752): the menu may hold this slot too, and it must outlive the map's script then
		fontslot[slotnum].scale = 1;
		fontslot[slotnum].physicalsizes = false;
		fontslot[slotnum].outline = r_font_postprocess_outline.ival;
		fontslot[slotnum].fontflags = 0;
	}
	fontslot[slotnum].owner |= world->keydestmask;

	while(*sizestr)
	{
		sizestr = COM_Parse(sizestr);
		if (!strncmp(com_token, "pixels=", 7))
		{
			fontslot[slotnum].physicalsizes = atoi(com_token+7) != 0;
			continue;
		}
		if (!strncmp(com_token, "scale=", 6))
		{
			fontslot[slotnum].scale = atof(com_token+6);
			continue;
		}
		if (!strncmp(com_token, "linear=", 7))
		{
			if (atoi(com_token+7)) fontslot[slotnum].fontflags |= FONT_LINEAR;
			else fontslot[slotnum].fontflags &= ~FONT_LINEAR;
			continue;
		}
		if (!strncmp(com_token, "outline=", 8))
		{
			fontslot[slotnum].outline = atoi(com_token+8);
			continue;
		}
		if (!strncmp(com_token, "blur=", 5))
		{
			//fontslot[slotnum].blur = atoi(com_token+5);
			continue;
		}
		if (!strncmp(com_token, "voffset=", 8))
		{
			//com_token+8 unused.
			continue;
		}

		sz = atoi(com_token);
		if (!sz)
			continue;	//o.O

		for (i = 0; i < fontslot[slotnum].sizes; i++)
		{
			if (fontslot[slotnum].size[i] == sz)
				break;
		}
		if (i == fontslot[slotnum].sizes)
		{
			if (i >= FONT_SIZES)
				break;
			fontslot[slotnum].size[i] = sz;
			fontslot[slotnum].font[i] = NULL;
			fontslot[slotnum].sizes++;
		}
	}

	if (qrenderer > QR_NONE)
	{
		for (i = 0; i < fontslot[slotnum].sizes; i++)
			PR_CL_LoadSlotFont(slotnum, i);
	}

	G_FLOAT(OFS_RETURN) = slotnum;
}

#ifdef HAVE_LEGACY
void CL_LoadFont_f(void)
{
	extern cvar_t r_font_postprocess_outline, r_font_postprocess_mono;
	//console command for compat with dp/debug.
	if (Cmd_Argc() == 1)
	{
		int i, j;
		int th;
		for (i = 0; i < FONT_SLOTS; i++)
		{
			if (fontslot[i].sizes)
			{
				Con_Printf("%s[%i]: %s (", fontslot[i].slotname, i, fontslot[i].facename);
				for (j = 0; j < fontslot[i].sizes; j++)
				{
					if (j)
						Con_Printf(", ");
					Con_Printf("%i", fontslot[i].size[j]);
					if (fontslot[i].font[j])
					{
						th = Font_GetTrueHeight(fontslot[i].font[j]);
						if (th != Font_CharPHeight(fontslot[i].font[j]))
							Con_Printf("[%g]", ((float)th*vid.height)/vid.pixelheight);
					}
				}
				Con_Printf(")\n");
			}
		}
	}
	else
	{
		int i;
		int slotnum = 0;
		char *slotname = Cmd_Argv(1);
		char *facename = Cmd_Argv(2);
		int sizenum = 3;
		extern cvar_t dpcompat_console, gl_font, con_textfont;

		//loadfont slot face size1 size2...

		slotnum = PR_findnamedfont(slotname, true);
		if (slotnum < 0)
		{
			char *dpnames[] = {"default", "console", "sbar", "notify", "chat", "centerprint", "infobar", "menu", "user0", "user1", "user2", "user3", "user4", "user5", "user6", "user7", NULL};
			for (i = 0; dpnames[i]; i++)
			{
				if (!strcmp(dpnames[i], slotname))
				{
					//assign it to this slot only if this slot does not already have a face. avoids corrupting already-loaded fonts.
					if (!*fontslot[i].facename)
						slotnum = i;
					break;
				}
			}
			if (slotnum < 0)
				slotnum = PR_findnamedfont("", true);	//whatever is still free
		}
		if (slotnum < 0)
		{
			Con_Printf("out of font slots\n");
			return;
		}

		//if there's a new font in this slot, purge the old and change the name+face strings
		if (stricmp(fontslot[slotnum].slotname, slotname) || stricmp(fontslot[slotnum].facename, facename))
		{
			Q_strncpyz(fontslot[slotnum].slotname, slotname, sizeof(fontslot[slotnum].slotname));
			Q_strncpyz(fontslot[slotnum].facename, facename, sizeof(fontslot[slotnum].facename));
			for (i = 0; i < fontslot[slotnum].sizes; i++)
			{
				if (fontslot[slotnum].font[i])
					Font_Free(fontslot[slotnum].font[i]);
				fontslot[slotnum].font[i] = NULL;
			}
			fontslot[slotnum].owner = 0;
			fontslot[slotnum].scale = 1;
			fontslot[slotnum].physicalsizes = false;
			fontslot[slotnum].sizes = 0;
			fontslot[slotnum].outline = r_font_postprocess_outline.ival;	//locked in at definition, so different fonts can have different settings even with vid_reload going on.
			fontslot[slotnum].fontflags = 0 |
										(r_font_postprocess_mono.ival?FONT_MONO:0);
		}
		if (!*facename)
			return;
		fontslot[slotnum].owner |= kdm_console;	//fonts owned by the console are never forgotten.
		
		while(sizenum < Cmd_Argc())
		{
			const char *a = Cmd_Argv(sizenum++);
			int sz;
			if (!strcmp(a, "scale"))
			{
				fontslot[slotnum].scale = atof(Cmd_Argv(sizenum++));
				continue;
			}
			if (!strcmp(a, "outline"))
			{
				fontslot[slotnum].outline = atoi(Cmd_Argv(sizenum++));
				continue;
			}
			if (!strcmp(a, "mono"))
			{
				if (atoi(Cmd_Argv(sizenum++)))
					fontslot[slotnum].fontflags |= FONT_MONO;
				else
					fontslot[slotnum].fontflags &= ~FONT_MONO;
				continue;
			}
			if (!strcmp(a, "blur"))
			{
				//fontslot[slotnum].blur = atoi(Cmd_Argv(sizenum++));
				sizenum++;
				continue;
			}
			if (!strcmp(a, "voffset"))
			{
//				fontslot[slotnum].voffset = atof(Cmd_Argv(sizenum++));
				sizenum++;
				continue;
			}
			sz = atoi(a);
			if (sz <= 0)
				sz = 8;

			for (i = 0; i < fontslot[slotnum].sizes; i++)
			{
				if (fontslot[slotnum].size[i] == sz)
					break;
			}
			if (i == fontslot[slotnum].sizes)
			{
				if (i >= FONT_SIZES)
					break;
				fontslot[slotnum].size[i] = sz;
				fontslot[slotnum].font[i] = NULL;
				fontslot[slotnum].sizes++;
			}
		}

		if (qrenderer > QR_NONE)
		{
			for (i = 0; i < fontslot[slotnum].sizes; i++)
				PR_CL_LoadSlotFont(slotnum, i);
		}

		//FIXME: slotnum0==default is problematic.
		if (dpcompat_console.ival && slotnum == 1)
			Cvar_Set(&con_textfont, facename);
		if (dpcompat_console.ival && slotnum == 0)
			Cvar_Set(&gl_font, facename);
	}
}
#endif

//scrolling could be done with scissoring.
//selection could be done with some substrings
void QCBUILTIN PF_CL_DrawTextField (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *size = G_VECTOR(OFS_PARM1);
	unsigned int flags = G_FLOAT(OFS_PARM2);
	const char *text = PR_GetStringOfs(prinst, OFS_PARM3);

	world_t *world = prinst->parms->user;
	vec2_t scale = {8, 8};
	struct font_s *font;
	if (world->g.drawfontscale && (world->g.drawfontscale[0] || world->g.drawfontscale[1]))
	{
		scale[0] *= world->g.drawfontscale[0];
		scale[1] *= world->g.drawfontscale[1];
	}
	font = PR_CL_ChooseFont(world->g.drawfont, scale[0], scale[1]);

	// Oversight ~eukara
	R2D_ImageColours(1.0f, 1.0f, 1.0f, 1.0f);

	G_FLOAT(OFS_RETURN) = R_DrawTextField(pos[0], pos[1], size[0], size[1], text, CON_WHITEMASK, flags, font, scale);
}

//float	drawstring(vector position, string text, vector scale, float alpha, float flag) = #455;
void QCBUILTIN PF_CL_drawcolouredstring (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	const char *text = PR_GetStringOfs(prinst, OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float alpha = 0;
	float flag = 0;
	float r, g, b;
	float px, py, ipx;
	unsigned int codeflags, codepoint;

	conchar_t buffer[2048], *str;

	if (prinst->callargc >= 6)
	{
		r = G_FLOAT(OFS_PARM3 + 0);
		g = G_FLOAT(OFS_PARM3 + 1);
		b = G_FLOAT(OFS_PARM3 + 2);
		alpha = G_FLOAT(OFS_PARM4);
		flag = G_FLOAT(OFS_PARM5);	//flag is mandatory to distinguish it.
	}
	else
	{
		r = 1;
		g = 1;
		b = 1;
		alpha = G_FLOAT(OFS_PARM3);
		flag = prinst->callargc >= 5?G_FLOAT(OFS_PARM4):0;
	}

	if (!text)
	{
		G_FLOAT(OFS_RETURN) = -1;	//was null..
		return;
	}

	COM_ParseFunString(CON_WHITEMASK, text, buffer, sizeof(buffer), false);
	str = buffer;

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	PR_CL_BeginString(prinst, pos[0], pos[1], size[0], size[1], &px, &py);
	ipx = px;
	R2D_ImageColours(r, g, b, alpha);
	while(*str)
	{
		str = Font_Decode(str, &codeflags, &codepoint);
		if (codeflags & CON_HIDDEN)
			continue;
		if (codepoint == '\n')
			py += Font_CharHeight();
		else if (codepoint == '\r')
			px = ipx;
		else
			px = Font_DrawScaleChar(px, py, codeflags, codepoint);
	}
	R2D_ImageColours(1,1,1,1);
	Font_EndString(NULL);
	r2d_be_flags = 0;
}

void QCBUILTIN PF_CL_stringwidth(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	conchar_t buffer[2048], *end;
	float px, py;
	const char *text = PR_GetStringOfs(prinst, OFS_PARM0);
	int usecolours = G_FLOAT(OFS_PARM1);
	float *size = (prinst->callargc > 2)?G_VECTOR(OFS_PARM2):NULL;

	if (!qrenderer)
	{
		G_FLOAT(OFS_RETURN) = 0;
		return;
	}

	{	//kept for a quarter of a second: markup settings and late glyphs can change an answer, and nobody sees that wait
		static struct widthmemo_s
		{
			double until;
			float in[8], width;
			struct font_s *font;
			char text[72];
		} memo[512];
		world_t *world = prinst->parms->user;
		float szx = size?size[0]:8, szy = size?size[1]:8;
		const qboolean scaled = world->g.drawfontscale && (world->g.drawfontscale[0] || world->g.drawfontscale[1]);
		const float in[8] = {szx, szy, scaled?world->g.drawfontscale[0]:1, scaled?world->g.drawfontscale[1]:1, vid.width, vid.height, vid.rotpixelwidth, (usecolours?1:0) + (size?2:0)};
		struct font_s *font = PR_CL_ChooseFont(world->g.drawfont, szx * in[2], szy * in[3]);
		struct widthmemo_s *m = NULL;
		unsigned int h = 2166136261u ^ (unsigned int)(szy * 64);
		size_t len;
		for (len = 0; text[len] && len < sizeof(m->text); len++)
			h = (h ^ (qbyte)text[len]) * 16777619u;
		if (len < sizeof(m->text))
		{
			m = &memo[(h ^ (h >> 15)) & (countof(memo)-1)];
			if (m->until > realtime && m->until <= realtime + 0.25 && m->font == font && !memcmp(m->in, in, sizeof(in)) && !memcmp(m->text, text, len+1))
			{
				G_FLOAT(OFS_RETURN) = m->width;
				return;
			}
		}

		end = COM_ParseFunString(CON_WHITEMASK, text, buffer, sizeof(buffer), !usecolours);

		PR_CL_BeginString(prinst, 0, 0, szx, szy, &px, &py);
		px = Font_LineScaleWidth(buffer, end);
		Font_EndString(NULL);

		if (!size)	//for compat with dp, divide by 8 after... because weird.
			px /= 8;

		G_FLOAT(OFS_RETURN) = (px * vid.width) / vid.rotpixelwidth;
		if (m)
		{
			memcpy(m->text, text, len+1);
			memcpy(m->in, in, sizeof(in));
			m->font = font;
			m->width = G_FLOAT(OFS_RETURN);
			m->until = realtime + 0.25;
		}
	}
}

//float	drawpic(vector position, string pic, vector size, vector rgb, float alpha, float flag) = #456;
void QCBUILTIN PF_CL_drawpic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float *rgb = G_VECTOR(OFS_PARM3);
	float alpha = G_FLOAT(OFS_PARM4);
	int flag = prinst->callargc >= 6?(int)G_FLOAT(OFS_PARM5):0;

	mpic_t *p;

	p = R2D_SafeCachePic(picname);
	if (!p || !R_GetShaderSizes(p, NULL, NULL, false))
		p = R2D_SafePicFromWad(picname);

	if (!p)
	{
		if (!CL_IsDownloading(picname))
			p = R2D_SafeCachePic("no_texture");
		G_FLOAT(OFS_RETURN) = 0;
	}
	else
		G_FLOAT(OFS_RETURN) = 1;

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	if ((size[0] < 0) ^ (size[1] < 0))
		R2D_Image(pos[0]+size[0], pos[1]+size[1], -size[0], -size[1], 1, 1, 0, 0, p);
	else
		R2D_Image(pos[0], pos[1], size[0], size[1], 0, 0, 1, 1, p);
	r2d_be_flags = 0;
}

void QCBUILTIN PF_CL_drawrotpic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pivot = G_VECTOR(OFS_PARM0);
	float *mins = G_VECTOR(OFS_PARM1);
	float *maxs = G_VECTOR(OFS_PARM2);
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM3);
	float *rgb = G_VECTOR(OFS_PARM4);
	float alpha = G_FLOAT(OFS_PARM5);
	float angle = (G_FLOAT(OFS_PARM6) * M_PI)/180;
	int flag = prinst->callargc >= 8?(int) G_FLOAT(OFS_PARM7):0;

	vec2_t points[4];
	vec2_t tcoords[4];
	vec2_t saxis;
	vec2_t taxis;

	mpic_t *p;

	p = R2D_SafeCachePic(picname);
	if (!p)
		p = R2D_SafePicFromWad(picname);

	saxis[0] = cos(angle);
	saxis[1] = sin(angle);
	taxis[0] = -sin(angle);
	taxis[1] = cos(angle);

	Vector2MA(pivot, mins[0], saxis, points[0]); Vector2MA(points[0], mins[1], taxis, points[0]);
	Vector2MA(pivot, maxs[0], saxis, points[1]); Vector2MA(points[1], mins[1], taxis, points[1]);
	Vector2MA(pivot, maxs[0], saxis, points[2]); Vector2MA(points[2], maxs[1], taxis, points[2]);
	Vector2MA(pivot, mins[0], saxis, points[3]); Vector2MA(points[3], maxs[1], taxis, points[3]);

	Vector2Set(tcoords[0], 0, 0);
	Vector2Set(tcoords[1], 1, 0);
	Vector2Set(tcoords[2], 1, 1);
	Vector2Set(tcoords[3], 0, 1);

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	R2D_Image2dQuad((const vec2_t*)points, (const vec2_t*)tcoords, NULL, p);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}

void QCBUILTIN PF_CL_drawsubpic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *size = G_VECTOR(OFS_PARM1);
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM2);
	float *srcPos = G_VECTOR(OFS_PARM3);
	float *srcSize = G_VECTOR(OFS_PARM4);
	float *rgb = G_VECTOR(OFS_PARM5);
	float alpha = G_FLOAT(OFS_PARM6);
	int flag = prinst->callargc >= 8?(int) G_FLOAT(OFS_PARM7):0;

	mpic_t *p;

	p = R2D_SafeCachePic(picname);
	if (!p || !R_GetShaderSizes(p, NULL, NULL, false))
		p = R2D_SafePicFromWad(picname);

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	if ((size[0] < 0) ^ (size[1] < 0))
		R2D_Image(pos[0]+size[0], pos[1]+size[1], -size[0], -size[1], srcPos[0]+srcSize[0], srcPos[1]+srcSize[1], srcPos[0], srcPos[1], p);
	else
		R2D_Image(pos[0], pos[1], size[0], size[1], srcPos[0], srcPos[1], srcPos[0]+srcSize[0], srcPos[1]+srcSize[1], p);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}
/*FTESurf Patch 2734: float(vector pos, vector size, float radius, vector colour, float alpha, vector pixelratio, float *made, string *names) drawroundbox
  sh_ui.qc's _sui_round_draw: a box with rounded corners as the quarters of a disc and its opaque middle, the same quads
  in the same order. made/names: by the disc's radius in pixels, 0 to 256 (sui_rnd_made, sui_rnd_name).
  Returns the quads drawn; 0, nothing drawn: no radius, or the disc is not made yet, and the QC does it.*/
void *PR_PointerToNative_MoInvalidate(pubprogfuncs_t *inst, pint_t ptr, size_t offset, size_t datasize);
static float R_RoundBoxSnap (float v, float ratio)
{	//an edge on a pixel boundary, a tie as the rasteriser takes it (_sui_rnd_snap)
	return (float)ceil(v*ratio - 0.5f) / ratio;
}
void QCBUILTIN PF_CL_drawroundbox (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *size = G_VECTOR(OFS_PARM1);
	float radius = G_FLOAT(OFS_PARM2);
	float *rgb = G_VECTOR(OFS_PARM3);
	float alpha = G_FLOAT(OFS_PARM4);
	float *ratio = G_VECTOR(OFS_PARM5);
	float *made;
	string_t *names;
	float x, y, w, h, r, px, dw, dh, rx, by;
	int quads = 4;
	mpic_t *p;

	G_FLOAT(OFS_RETURN) = 0;
	if (!G_INT(OFS_PARM6) || !G_INT(OFS_PARM7))
		return;
	r = min(size[0], size[1]) * 0.5f;
	r = min(radius, r);
	if (!(r > 0) || !(ratio[0] > 0) || !(ratio[1] > 0))
		return;
	x = R_RoundBoxSnap(pos[0], ratio[0]);
	y = R_RoundBoxSnap(pos[1], ratio[1]);
	w = R_RoundBoxSnap(pos[0] + size[0], ratio[0]) - x;
	h = R_RoundBoxSnap(pos[1] + size[1], ratio[1]) - y;
	if (!(w > 0) || !(h > 0))
		return;
	dw = min(w, h) * 0.5f;
	r = min(r, dw);

	px = r * ratio[1] - 0.01f;	//_sui_rnd_step
	if (px <= 32)
		px = max(2, (float)ceil(px));
	else if (px <= 64)
		px = (float)ceil(px / 2) * 2;
	else if (px <= 128)
		px = (float)ceil(px / 8) * 8;
	else
		px = min(256, (float)ceil(px / 16) * 16);

	made = PR_PointerToNative_MoInvalidate(prinst, G_INT(OFS_PARM6), 0, 257 * sizeof(float));
	names = PR_PointerToNative_MoInvalidate(prinst, G_INT(OFS_PARM7), 0, 257 * sizeof(string_t));
	if (!made || !names || !made[(int)px])
		return;
	p = R2D_SafeCachePic(PR_GetString(prinst, names[(int)px]));
	if (!p || !R_GetShaderSizes(p, NULL, NULL, false))
		return;

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, 0);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	dw = w - 2*r;
	dh = h - 2*r;
	rx = w - r;
	by = h - r;
	R2D_Image(x,		y,		r, r, 0,	0,		0.5,	0.5,	p);
	R2D_Image(x + rx,	y,		r, r, 0.5,	0,		1,		0.5,	p);
	R2D_Image(x,		y + by,	r, r, 0,	0.5,	0.5,	1,		p);
	R2D_Image(x + rx,	y + by,	r, r, 0.5,	0.5,	1,		1,		p);
	if (dw > 0)
	{
		R2D_Image(x + r,	y,		dw, h, 0.5, 0.5, 0.5, 0.5, p);
		quads += 1;
	}
	if (dh > 0)
	{
		R2D_Image(x,		y + r,	r, dh, 0.5, 0.5, 0.5, 0.5, p);
		R2D_Image(x + rx,	y + r,	r, dh, 0.5, 0.5, 0.5, 0.5, p);
		quads += 2;
	}
	r2d_be_flags = 0;
	G_FLOAT(OFS_RETURN) = quads;
}
void QCBUILTIN PF_CL_drawrotsubpic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pivot = G_VECTOR(OFS_PARM0);
	float *mins = G_VECTOR(OFS_PARM1);
	float *maxs = G_VECTOR(OFS_PARM2);
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM3);
	float *srcPos = G_VECTOR(OFS_PARM4);
	float *srcSize = G_VECTOR(OFS_PARM5);
	float *rgb = G_VECTOR(OFS_PARM6);
	float alpha = G_FLOAT(OFS_PARM7+0);
	float angle = (G_FLOAT(OFS_PARM7+1) * M_PI) / 180;
	int flag = prinst->callargc >= 8?(int) G_FLOAT(OFS_PARM7+2):0;
	vec2_t points[4], tcoords[4];
	vec2_t saxis;
	vec2_t taxis;

	mpic_t *p;

	saxis[0] = cos(angle);
	saxis[1] = sin(angle);
	taxis[0] = -sin(angle);
	taxis[1] = cos(angle);

	p = R2D_SafeCachePic(picname);
	if (!p)
		p = R2D_SafePicFromWad(picname);

	Vector2MA(pivot, mins[0], saxis, points[0]); Vector2MA(points[0], mins[1], taxis, points[0]);
	Vector2MA(pivot, maxs[0], saxis, points[1]); Vector2MA(points[1], mins[1], taxis, points[1]);
	Vector2MA(pivot, maxs[0], saxis, points[2]); Vector2MA(points[2], maxs[1], taxis, points[2]);
	Vector2MA(pivot, mins[0], saxis, points[3]); Vector2MA(points[3], maxs[1], taxis, points[3]);

	Vector2Set(tcoords[0], srcPos[0]			, srcPos[1]				);
	Vector2Set(tcoords[1], srcPos[0]+srcSize[0]	, srcPos[1]				);
	Vector2Set(tcoords[2], srcPos[0]+srcSize[0]	, srcPos[1]+srcSize[1]	);
	Vector2Set(tcoords[3], srcPos[0]			, srcPos[1]+srcSize[1]	);

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	R2D_Image2dQuad((const vec2_t*)points, (const vec2_t*)tcoords, NULL, p);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}

#ifdef HAVE_LEGACY
/*fuck sake, why does no one give a shit about existing extension?!? seriously this stuff is pissing me off*/
void QCBUILTIN PF_CL_drawrotpic_dp (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pivot = G_VECTOR(OFS_PARM0);
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float *mins = G_VECTOR(OFS_PARM3);
	float angle = (G_FLOAT(OFS_PARM4) * M_PI)/180;
	float *rgb = G_VECTOR(OFS_PARM5);
	float alpha = G_FLOAT(OFS_PARM6);
	int flag = prinst->callargc >= 8?(int) G_FLOAT(OFS_PARM7):0;

	vec3_t maxs;

	vec2_t points[4];
	vec2_t tcoords[4];
	vec2_t saxis;
	vec2_t taxis;

	mpic_t *p;

	VectorSubtract(size, mins, maxs);

	p = R2D_SafeCachePic(picname);
	if (!p)
		p = R2D_SafePicFromWad(picname);

	saxis[0] = cos(angle);
	saxis[1] = sin(angle);
	taxis[0] = -sin(angle);
	taxis[1] = cos(angle);

	Vector2MA(pivot, mins[0], saxis, points[0]); Vector2MA(points[0], mins[1], taxis, points[0]);
	Vector2MA(pivot, maxs[0], saxis, points[1]); Vector2MA(points[1], mins[1], taxis, points[1]);
	Vector2MA(pivot, maxs[0], saxis, points[2]); Vector2MA(points[2], maxs[1], taxis, points[2]);
	Vector2MA(pivot, mins[0], saxis, points[3]); Vector2MA(points[3], maxs[1], taxis, points[3]);

	Vector2Set(tcoords[0], 0, 0);
	Vector2Set(tcoords[1], 1, 0);
	Vector2Set(tcoords[2], 1, 1);
	Vector2Set(tcoords[3], 0, 1);

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	R2D_Image2dQuad((const vec2_t*)points, (const vec2_t*)tcoords, NULL, p);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}
#endif


void QCBUILTIN PF_CL_is_cached_pic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*str;
	str = PR_GetStringOfs(prinst, OFS_PARM0);
	G_FLOAT(OFS_RETURN) = !!R_RegisterCustom(NULL, str, SUF_2D, NULL, NULL);
}

void QCBUILTIN PF_CL_precache_pic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	extern cvar_t pr_precachepic_slow;
	const char	*str;
	mpic_t	*pic;
	unsigned int flags;
#define PIC_FROMWAD 1				/*obsolete, probably better to just use gfx/foo.lmp instead*/
//#define PIC_TEMPORARY 2			/*DP, not meaningful here*/
//#define PIC_NOCLAMP 4				/*DP, not useful here - use a shader instead*/
//#define PIC_MIPMAP 8				/*DP, not useful here - use a shader instead*/
#define PRECACHE_PIC_DOWNLOAD 256	/*block until loaded, downloading if missing*/
#define PRECACHE_PIC_TEST 512		/*block until loaded*/

	G_INT(OFS_RETURN) = G_INT(OFS_PARM0);
	str = PR_GetStringOfs(prinst, OFS_PARM0);
	if (prinst->callargc > 1)
		flags = G_FLOAT(OFS_PARM1);
	else
		flags = 0;

	if (pr_precachepic_slow.ival)
		flags |= PRECACHE_PIC_DOWNLOAD|PRECACHE_PIC_TEST;

	if (flags & PIC_FROMWAD)
		pic = R2D_SafePicFromWad(str);
	else
	{
		pic = R2D_SafeCachePic(str);

		if ((flags & PRECACHE_PIC_DOWNLOAD) && cls.state	//if we're allowed to download it...
			 && strchr(str, '.')	//only try to download it if it looks as though it contains a path.
#ifndef CLIENTONLY
			&& !sv.active			//not if we're already the server...
#endif
			&& (!pic || !R_GetShaderSizes(pic, NULL, NULL, true)))	//and it wasn't loaded...
			CL_CheckOrEnqueDownloadFile(str, str, 0);
	}

	if (flags & PRECACHE_PIC_TEST)
		if (!pic || !R_GetShaderSizes(pic, NULL, NULL, true))
			G_INT(OFS_RETURN) = 0;
}

#ifdef CSQC_DAT
//warning: not threaded.
void QCBUILTIN PF_CL_uploadimage (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *imagename = PR_GetStringOfs(prinst, OFS_PARM0);
	int width = G_INT(OFS_PARM1);
	int height = G_INT(OFS_PARM2);
	int src = G_INT(OFS_PARM3);	//ptr
	int size = (prinst->callargc > 4)?G_INT(OFS_PARM4):(width * height * 4);
	uploadfmt_t format = (prinst->callargc > 5)?PR_TranslateTextureFormat(G_INT(OFS_PARM5)):TF_RGBA32;
	void *imgptr;
	texid_t tid;

	G_INT(OFS_RETURN) = 0;	//assume the worst

	if (width < 0 || height < 0 || width > 16384 || height > 16384)
	{	//this is actually kinda likely when everyone assumes everything is a float.
		PR_BIError(prinst, "PF_CL_uploadimage: dimensions are out of range\n");
		return;
	}
	//FIXME: this should use a proper qclib function to validate more reliably / reusably
	if (src <= 0 || src+size >= prinst->stringtablesize)
	{
		PR_BIError(prinst, "PF_CL_uploadimage: invalid source\n");
		return;
	}
	imgptr = prinst->stringtable + src;


	tid = Image_FindTexture(imagename, NULL, RT_IMAGEFLAGS);
	if (!TEXVALID(tid))
		tid = Image_CreateTexture(imagename, NULL, RT_IMAGEFLAGS);

	if (!format)
	{
		void *data = BZ_Malloc(size);
		memcpy(data, imgptr, size);
		G_INT(OFS_RETURN) = Image_LoadTextureFromMemory(tid, tid->flags, tid->ident, imagename, data, size);
	}
	else
	{
		void *palette = NULL;
		unsigned int blockbytes, blockwidth, blockheight, blockdepth;
		//get format info
		Image_BlockSizeForEncoding(format, &blockbytes, &blockwidth, &blockheight, &blockdepth);
		//round up as appropriate
		blockwidth = ((width+blockwidth-1)/blockwidth)*blockwidth;
		blockheight = ((height+blockheight-1)/blockheight)*blockheight;

		//we do allow palettes on the end.
		if (format == TF_8PAL24)
			size -= 768, palette = (qbyte*)imgptr+size, blockbytes=1;
		else if (format == TF_8PAL32)
			size -= 1024, palette = (qbyte*)imgptr+size, blockbytes=1;

		if (size != blockwidth*blockheight*blockbytes)
			G_INT(OFS_RETURN) = 0;	//size isn't right. which means the pointer might be invalid too.
		else
		{
			// The winter grids encode integer heights and coverage, not colour.
			// Keep the render target's lookup flags, but skip sRGB conversion.
			unsigned int flags = RT_IMAGEFLAGS;
			if (qrenderer == QR_VULKAN && format == TF_RGBA32 && width == 128 &&
				((height == 64 && !strcmp(imagename, "ftesurf_snowmask2_rt")) ||
				 (height == 128 && (!strncmp(imagename, "ftesurf_snowpatch2_img", sizeof("ftesurf_snowpatch2_img")-1) ||
				                    !strncmp(imagename, "ftesurf_snowlight_img", sizeof("ftesurf_snowlight_img")-1)))))
				flags |= IF_NOSRGB;
			Image_Upload(tid, format, imgptr, palette, width, height, 1, flags);
			tid->width = width;
			tid->height = height;
			G_INT(OFS_RETURN) = 1;
		}
	}
}
#endif

//warning: not threadable. hopefully noone abuses it.
void QCBUILTIN PF_CL_readimage (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	size_t filesize;
	const char *filename = PR_GetStringOfs(prinst, OFS_PARM0);

	int imagewidth, imageheight;
	uploadfmt_t format;
	void *filedata;

	G_INT(OFS_RETURN) = 0;	//assume the worst
	G_INT(OFS_PARM1) = 0;	//out width
	G_INT(OFS_PARM2) = 0;	//out height
	G_INT(OFS_PARM3) = 0;	//out format

	filedata = FS_LoadMallocFile(filename, &filesize);

	if (filedata)
	{
		qbyte *imagedata = ReadRawImageFile(filedata, filesize, &imagewidth, &imageheight, &format, true, filename);
		Z_Free(filedata);

		if (imagedata)
		{
			void *ptr = prinst->AddressableAlloc(prinst, imagewidth*imageheight*4);
			if (ptr)
			{
				memcpy(ptr, imagedata, imagewidth*imageheight*4);
				G_INT(OFS_RETURN) = (char*)ptr - prinst->stringtable;
				G_INT(OFS_PARM1) = imagewidth;	//out width
				G_INT(OFS_PARM2) = imageheight;	//out height
				G_INT(OFS_PARM3) = PR_UnTranslateTextureFormat(format);	//out format...
			}
			BZ_Free(imagedata);
		}
	}
}

void QCBUILTIN PF_CL_free_pic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//we don't support this, as the shader could be used elsewhere also, and we have pointers to things.
/*
	char	*str;
	str = PR_GetStringOfs(prinst, OFS_PARM0);
	R_UnloadShader(R_RegisterCustom(str, NULL, NULL));
*/
}

//float	drawcharacter(vector position, float character, vector scale, vector rgb, float alpha, float flag) = #454;
void QCBUILTIN PF_CL_drawcharacter (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	int chara = G_FLOAT(OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float *rgb = G_VECTOR(OFS_PARM3);
	float alpha = G_FLOAT(OFS_PARM4);
	int flag = prinst->callargc >= 6?G_FLOAT(OFS_PARM5):0;

	float x, y;

	if (!chara)
	{
		G_FLOAT(OFS_RETURN) = -1;	//was null..
		return;
	}

	//no control chars. use quake ones if so
	if (!(flag & 4) && !com_parseutf8.ival)
	{
		//ugly quake chars...
		if (chara >= 32 && chara < 128)
			;	//ascii-comptaible range
		else
			chara |= 0xe000;	//use quake glyphs (including for red text, unfortunately)
	}

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	PR_CL_BeginString(prinst, pos[0], pos[1], size[0], size[1], &x, &y);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	Font_DrawScaleChar(x, y, CON_WHITEMASK, chara);
	R2D_ImageColours(1,1,1,1);
	Font_EndString(NULL);
	r2d_be_flags = 0;

	G_FLOAT(OFS_RETURN) = 1;
}

//float	drawrawstring(vector position, string text, vector scale, vector rgb, float alpha, float flag) = #455;
void QCBUILTIN PF_CL_drawrawstring (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	
	float *pos = G_VECTOR(OFS_PARM0);
	const char *text = PR_GetStringOfs(prinst, OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float *rgb = G_VECTOR(OFS_PARM3);
	float alpha = G_FLOAT(OFS_PARM4);
	int flag = prinst->callargc >= 6?G_FLOAT(OFS_PARM5):0;
	float x, y;
	unsigned int c;
	int error;

	if (!text)
	{
		G_FLOAT(OFS_RETURN) = -1;	//was null..
		return;
	}

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flag);
	PR_CL_BeginString(prinst, pos[0], pos[1], size[0], size[1], &x, &y);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);

	while(*text)
	{
		if (1)//VMUTF8)
			c = unicode_decode(&error, text, &text, false);
		else
		{
			//FIXME: which charset is this meant to be using?
			//quakes? 8859-1? utf8? some weird hacky mixture?
			c = *text++&0xff;
			if ((c&0x7f) < 32)
				c |= 0xe000;	//if its a control char, just use the quake range instead.
			else if (c & 0x80)
				c |= 0xe000;	//if its a high char, just use the quake range instead. we could colour it, but why bother
		}
		x = Font_DrawScaleChar(x, y, CON_WHITEMASK, c);
	}
	R2D_ImageColours(1,1,1,1);
	Font_EndString(NULL);
	r2d_be_flags = 0;
}

//void (float width, vector pos1, vector pos2, vector rgb, float alpha, optional float flags) drawline;
void QCBUILTIN PF_CL_drawline (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//float width = G_FLOAT(OFS_PARM0);
	float *point1	= G_VECTOR(OFS_PARM1);
	float *point2	= G_VECTOR(OFS_PARM2);
	float *rgb	= G_VECTOR(OFS_PARM3);
	float alpha = G_FLOAT(OFS_PARM4);
	int flags	= prinst->callargc >= 6?G_FLOAT(OFS_PARM5):0;
	shader_t *shader_draw_line;

	//this shader lookup might get pricy.
	shader_draw_line = R_RegisterShader("shader_draw_line", SUF_NONE,
		"{\n"
			"program defaultfill\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen exactvertex\n"
				"alphagen vertex\n"
				"blendfunc blend\n"
			"}\n"
		"}\n");

	r2d_be_flags = PF_SelectDPDrawFlag(prinst, flags);
	R2D_ImageColours(rgb[0], rgb[1], rgb[2], alpha);
	R2D_Line(point1[0], point1[1], point2[0], point2[1], shader_draw_line);
	R2D_ImageColours(1,1,1,1);
	r2d_be_flags = 0;
}

// The legacy builtin blocks for local decode. Remote menu pictures must be
// polled without waiting for network I/O on the rendering thread.
static void PF_CL_ImageSize (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals, qboolean block)
{
	const char *picname = PR_GetStringOfs(prinst, OFS_PARM0);
	mpic_t *p = R2D_SafeCachePic(picname);

	float *ret = G_VECTOR(OFS_RETURN);
	int iw, ih;
	
	if (R_GetShaderSizes(p, &iw, &ih, block) > 0)
	{
		ret[0] = iw;
		ret[1] = ih;
		ret[2] = 0;
	}
	else
	{
		ret[0] = 0;
		ret[1] = 0;
		ret[2] = 0;
	}
}

void QCBUILTIN PF_CL_drawgetimagesize (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_CL_ImageSize(prinst, pr_globals, true);
}

void QCBUILTIN PF_CL_drawgetimagesize_async (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_CL_ImageSize(prinst, pr_globals, false);
}

//vector	getmousepos(void)  	= #66;
void QCBUILTIN PF_cl_getmousepos (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *ret = G_VECTOR(OFS_RETURN);
	world_t *world = prinst->parms->user;
	unsigned int target = world->keydestmask;

	if (key_dest_absolutemouse & target)
	{
		ret[0] = mousecursor_x;
		ret[1] = mousecursor_y;
	}
	else
	{
		ret[0] = mousemove_x;
		ret[1] = mousemove_y;
	}

	mousemove_x=0;
	mousemove_y=0;

//	extern int mousecursor_x, mousecursor_y;
//	ret[0] = mousecursor_x;
//	ret[1] = mousecursor_y;
	ret[2] = 0;
}


void QCBUILTIN PF_SubConGetSet (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *conname = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *field = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *value = (prinst->callargc>2)?PR_GetStringOfs(prinst, OFS_PARM2):NULL;
	console_t *con = Con_FindConsole(conname);
	G_INT(OFS_RETURN) = 0;
	if (!con)
	{
		//null if it doesn't exist
		return;
	}
#ifdef CSQC_DAT
	{
		extern world_t csqc_world;
		extern console_t *con_main;
		if (con == con_main && prinst == csqc_world.progs)
			value = NULL;	//FTESurf: the player's own console, csprogs may only read its state
	}
#endif
	if (!strcmp(field, "title"))
	{
		RETURN_TSTRING(con->title);
		if (value)
			Q_strncpyz(con->title, value, sizeof(con->title));
	}
	else if (!strcmp(field, "name"))
	{
		RETURN_TSTRING(con->name);
		if (value && *value && *con->name)
			Q_strncpyz(con->name, value, sizeof(con->name));
	}
	else if (!strcmp(field, "next"))
	{
		con = con->next;
		if (con)
			RETURN_TSTRING(con->name);
	}
	else if (!strcmp(field, "unseen"))
	{
		RETURN_TSTRING(va("%i", con->unseentext));
		if (value)
			con->unseentext = atoi(value);
	}
	else if (!strcmp(field, "markup"))
	{
		int cur;
		if (con->parseflags & PFS_NOMARKUP)
			cur = 0;
		else if (con->parseflags & PFS_KEEPMARKUP)
			cur = 2;
		else
			cur = 1;
		RETURN_TSTRING(va("%i", cur));
		if (value)
		{
			cur = atoi(value);
			con->parseflags &= ~(PFS_NOMARKUP|PFS_KEEPMARKUP);
			if (cur == 0)
				con->parseflags |= PFS_NOMARKUP;
			else if (cur == 2)
				con->parseflags |= PFS_KEEPMARKUP;
		}
	}
	else if (!strcmp(field, "forceutf8"))
	{
		RETURN_TSTRING((con->parseflags&PFS_FORCEUTF8)?"1":"0");
		if (value)
		{
			con->parseflags &= ~PFS_FORCEUTF8;
			if (atoi(value))
				con->parseflags |= PFS_FORCEUTF8;
		}
	}
	else if (!strcmp(field, "close"))
	{
		RETURN_TSTRING("0");	//meant to return the old state...
		if (value && atoi(value))
		{
			if (con->close && atoi(value) != 2 && !con->close(con, true))
				return;
			Con_Destroy(con);
		}
	}
	else if (!strcmp(field, "clear"))
	{
		RETURN_TSTRING(con->linecount?"0":"1");
		if (value && atoi(value))
			Con_ClearCon(con);
	}
	else if (!strcmp(field, "hidden"))
	{
		RETURN_TSTRING((con->flags & CONF_HIDDEN)?"1":"0");
		if (value)
			con->flags = (con->flags & ~CONF_HIDDEN) | (atoi(value)?CONF_HIDDEN:0);
	}
	else if (!strcmp(field, "linecount"))
	{
		RETURN_TSTRING(va("%i", con->linecount));
		if (value)
			con->unseentext = atoi(value);
	}
	else if (!strcmp(field, "backimage"))
	{
		RETURN_TSTRING(con->backshader?con->backshader->name:con->backimage);
		if (value)
		{
			Q_strncpyz(con->backimage, value, sizeof(con->backimage));
			if (con->backshader)
				R_UnloadShader(con->backshader);
		}
	}
	else if (!strcmp(field, "backvideomap"))
	{
		RETURN_TSTRING(con->backshader?con->backshader->name:con->backimage);
		if (value)
		{
			Q_strncpyz(con->backimage, "", sizeof(con->backimage));
			if (con->backshader)
				R_UnloadShader(con->backshader);
			con->backshader = R_RegisterCustom(NULL, va("consolevid_%s", con->name), SUF_NONE, Shader_DefaultCinematic, value);
		}
	}
}
/*FTESurf: a console csprogs prints to, draws or feeds input to (other than the player's own) is csprogs': only
  CSQC_ConsoleLink handles links clicked there, never the engine's handler, which acts as the player.*/
static void PF_SubConMarkCSQC(pubprogfuncs_t *prinst, console_t *con)
{
#ifdef CSQC_DAT
	extern world_t csqc_world;
	extern console_t *con_main;	/*console.c*/
	if (con && con != con_main && prinst == csqc_world.progs)
		con->flags |= CONF_FROMCSQC;
#endif
}
void QCBUILTIN PF_SubConPrintf (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char outbuf[4096];
	const char *conname = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *fmt = PR_GetStringOfs(prinst, OFS_PARM1);
	console_t *con = Con_FindConsole(conname);
	if (!con)
	{
		con = Con_Create(conname, 0);
		if (!con)
			return;
	}
	PF_SubConMarkCSQC(prinst, con);
	PF_sprintf_internal(prinst, pr_globals, fmt, 2, outbuf, sizeof(outbuf));
	Con_PrintCon(con, outbuf, con->parseflags);
}
void QCBUILTIN PF_SubConDraw (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *conname = PR_GetStringOfs(prinst, OFS_PARM0);
	float *pos = G_VECTOR(OFS_PARM1);
	float *size = G_VECTOR(OFS_PARM2);
	float fontsize = G_FLOAT(OFS_PARM3);
	console_t *con = Con_FindConsole(conname);
	world_t *world = prinst->parms->user;
	if (!con)
		return;
	PF_SubConMarkCSQC(prinst, con);

	if (world->g.drawfontscale)
	{
//		szx *= world->g.drawfontscale[0];
		fontsize *= world->g.drawfontscale[1];
	}

	Con_DrawOneConsole(con, con->flags & CONF_KEYFOCUSED, PR_CL_ChooseFont(world->g.drawfont, fontsize, fontsize), pos[0], pos[1], size[0], size[1], 0);
}
void QCBUILTIN PF_SubConInput (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *conname = PR_GetStringOfs(prinst, OFS_PARM0);
	int ie = G_FLOAT(OFS_PARM1);
	float pa = G_FLOAT(OFS_PARM2);
	float pb = G_FLOAT(OFS_PARM3);
//	float pc = G_FLOAT(OFS_PARM4);
	console_t *con = Con_FindConsole(conname);
	G_FLOAT(OFS_RETURN) = 0;
	if (!con)
		return;
	PF_SubConMarkCSQC(prinst, con);
	/*FTESurf Patch 667: QC HAS NO KEYS FOR THE PLAYER'S OWN CONSOLE.  Only the
	  mouse was kept off it; a key QC was handling could be handed to its
	  input line (Enter runs that line as the player) and a release to its
	  links.  Our QC never calls this.*/
	{
		extern console_t *con_main;	/*console.c*/
		if (con == con_main && (ie == CSIE_KEYDOWN || ie == CSIE_KEYUP))
			return;
	}
	switch(ie)
	{
	case CSIE_KEYDOWN:
		//scan, char
		if ((pa && qcinput_scan != pa) || (pb && pb != qcinput_unicode))
			G_FLOAT(OFS_RETURN) = 0;
		else
		{	/*FTESurf Patch 667: a key QC hands a console is not a paste there
			  (keys.c, key_fromqc): the line it would paste into is one QC can
			  have run or read back.*/
			extern qboolean key_fromqc;
			key_fromqc = true;
			G_FLOAT(OFS_RETURN) = Key_Console(con, MP_TranslateQCtoFTECodes(pa), pb);
			key_fromqc = false;
		}
		break;
	case CSIE_KEYUP:
		//scan, char
		Key_ConsoleRelease(con, MP_TranslateQCtoFTECodes(pa), pb);
		G_FLOAT(OFS_RETURN) = 0;	//does not inhibit
		break;
	case CSIE_MOUSEABS:
		//x, y
		if (con == con_current && (key_dest_mask & kdm_console))
			break;	//no interfering with the main console!
		con->mousecursor[0] = pa;
		con->mousecursor[1] = pb;
		G_FLOAT(OFS_RETURN) = true;
		break;
	case CSIE_FOCUS:
		//mouse, key
		if (pb >= 0)
		{
			con->flags = (con->flags & ~CONF_KEYFOCUSED) | (pb?CONF_KEYFOCUSED:0);
			G_FLOAT(OFS_RETURN) = true;
		}
		break;
	}
}
#endif







#ifdef MENU_DAT

typedef struct menuedict_s
{
	enum ereftype_e	ereftype;
	float			freetime; // sv.time when the object was freed
	int				entnum;
	unsigned int	fieldsize;
	pbool			readonly;	//world

	void			*fields;
} menuedict_t;



static struct
{
	evalc_t chain;
	evalc_t model;
	evalc_t modelindex;
	evalc_t mins;
	evalc_t maxs;
	evalc_t origin;
	evalc_t angles;
	evalc_t skin;
	evalc_t colormap;
	evalc_t frame1;
	evalc_t frame2;
	evalc_t lerpfrac;
	evalc_t frame1time;
	evalc_t frame2time;
	evalc_t renderflags;
	evalc_t skinobject;
	evalc_t skelobject;
	evalc_t colourmod;
	evalc_t alpha;
} menuc_eval;
static playerview_t menuview;


static menu_t menuqc;	//this is how the client forwards events etc.
static int inmenuprogs;
static progparms_t menuprogparms;
static menuedict_t *menu_edicts;
static int num_menu_edicts;
world_t menu_world;

// Queried only for F-key presses. Do not retain VM global pointers across menu_restart.
qboolean MP_CapturingBind(int key)
{
	float *pending, *held;
	if (topmenu != &menuqc || promptmenu || !menu_world.progs)
		return false;
	pending = (float *)PR_FindGlobal(menu_world.progs, "mset_key_capture", 0, NULL);
	held = (float *)PR_FindGlobal(menu_world.progs, "mset_key_eat", 0, NULL);
	return (pending && *pending) || (held && *held == MP_TranslateFTEtoQCCodes(key));
}

// Survives MP_Shutdown's world reset: an old URI callback is not the next VM's.
static unsigned int mp_vmsequence;
static int menuentsize;
double  menutime;
static struct
{
	func_t init;
	func_t shutdown;
	func_t draw;	qboolean fuckeddrawsizes;
	func_t drawloading;
	func_t keydown;
	func_t keyup;
	func_t inputevent;
	func_t toggle;
	func_t consolecommand;
	func_t gethostcachecategory;
	func_t rendererrestarted;
} mpfuncs;
jmp_buf mp_abort;


// cvars
#define MENUPROGSGROUP "Menu progs control"
cvar_t forceqmenu = CVAR("forceqmenu", "0");
cvar_t pr_menu_coreonerror = CVAR("pr_menu_coreonerror", "1");
cvar_t pr_menu_memsize = CVAR("pr_menu_memsize", "64m");


//new generic functions.

const char *RemapCvarNameFromDPToFTE(const char *name)
{
	if (!stricmp(name, "vid_bitsperpixel"))
		return "vid_bpp";
	if (!stricmp(name, "_cl_playermodel"))
		return "model";
	if (!stricmp(name, "_cl_playerskin"))
		return "skin";
	if (!stricmp(name, "_cl_color"))
		return "topcolor";
	if (!stricmp(name, "_cl_name"))
		return "name";

	if (!stricmp(name, "v_contrast"))
		return "v_contrast";
	if (!stricmp(name, "v_hwgamma"))
		return "vid_hardwaregamma";
	if (!stricmp(name, "showfps"))
		return "show_fps";
	if (!stricmp(name, "sv_progs"))
		return "progs";

	return name;
}

static void QCBUILTIN PF_menu_cvar (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	cvar_t	*var;
	const char	*str;

	str = PR_GetStringOfs(prinst, OFS_PARM0);

	if (!strcmp(str, "vid_conwidth"))
		G_FLOAT(OFS_RETURN) = vid.width;
	else if (!strcmp(str, "vid_conheight"))
		G_FLOAT(OFS_RETURN) = vid.height;
	else if (!strcmp(str, "vid_pixwidth"))
		G_FLOAT(OFS_RETURN) = vid.pixelwidth;
	else if (!strcmp(str, "vid_pixheight"))
		G_FLOAT(OFS_RETURN) = vid.pixelheight;
	else
	{
		str = RemapCvarNameFromDPToFTE(str);
		var = PF_Cvar_FindOrGet(str);
		if (var && !(var->flags & CVAR_NOUNSAFEEXPAND))
		{
			//menuqc sees desired settings, not latched settings.
			if (var->latched_string)
				G_FLOAT(OFS_RETURN) = atof(var->latched_string);
			else
				G_FLOAT(OFS_RETURN) = var->value;
		}
		else
			G_FLOAT(OFS_RETURN) = 0;
	}
}
static void QCBUILTIN PF_menu_cvar_set (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*var_name, *val;
	cvar_t *var;

	var_name = PR_GetStringOfs(prinst, OFS_PARM0);
	var_name = RemapCvarNameFromDPToFTE(var_name);
	val = PR_GetStringOfs(prinst, OFS_PARM1);

	var = PF_Cvar_FindOrGet(var_name);
	if (var && var->flags & CVAR_NOTFROMSERVER)
	{
		//fixme: menuqc needs some way to display a prompt to allow it anyway.
		return;
	}
	Cvar_Set (var, val);
}
static void QCBUILTIN PF_menu_cvar_string (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*str = PR_GetStringOfs(prinst, OFS_PARM0);
	cvar_t *cv = PF_Cvar_FindOrGet(RemapCvarNameFromDPToFTE(str));
	if (!cv)
		G_INT(OFS_RETURN) = 0;
	else if (cv->flags & CVAR_NOUNSAFEEXPAND)
		G_INT(OFS_RETURN) = 0;
	else if (cv->latched_string)
		G_INT(OFS_RETURN) = (int)PR_TempString(prinst, cv->latched_string);
	else
		G_INT(OFS_RETURN) = (int)PR_TempString(prinst, cv->string);
}




void QCBUILTIN PF_nonfatalobjerror (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*s;
	struct edict_s	*ed;
	eval_t *selfp;

	s = PF_VarString(prinst, 0, pr_globals);

	PR_StackTrace(prinst, true);

	selfp = PR_FindGlobal(prinst, "self", PR_CURRENT, NULL);
	if (selfp && selfp->_int)
	{
		ed = PROG_TO_EDICT(prinst, selfp->_int);

		PR_PrintEdict(prinst, ed);


		if (developer.value)
		{	//enable tracing.
			PR_RunWarning(prinst, "======OBJECT ERROR======\n%s\n", s);
			return;
		}
		else
		{
			ED_Free (prinst, ed);
		}
	}

	Con_Printf ("======OBJECT ERROR======\n%s\n", s);
}






//float	isserver(void)  = #60;
void QCBUILTIN PF_isserver (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#ifdef CLIENTONLY
	G_FLOAT(OFS_RETURN) = false;
#else
	if (sv.state == ss_dead)
		G_FLOAT(OFS_RETURN) = false;
	else if (sv.allocated_client_slots == 1)
		G_FLOAT(OFS_RETURN) = 0.5;
	else
		G_FLOAT(OFS_RETURN) = true;
#endif
}
void QCBUILTIN PF_isdemo (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = !!cls.demoplayback;
}

//float	clientstate(void)  = #62;
void QCBUILTIN PF_clientstate (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//menuqc was originally implemented in DP, so these return values follow NQ norms.
	if (isDedicated)	//unreachable
		G_FLOAT(OFS_RETURN) = 0/*nq ca_dedicated*/;
	else if (	cls.state >= ca_connected	//we're on a server
			||	CL_TryingToConnect()		//or we're trying to connect (avoids bugs with certain menuqc mods)
#ifndef CLIENTONLY
			||	sv.state>=ss_loading
#endif
				)	//or we're going to connect to ourselves once we get our act together
		G_FLOAT(OFS_RETURN) = 2/*nq ca_connected*/;
	else
		G_FLOAT(OFS_RETURN) = 1/*nq ca_disconnected*/;
}

static void QCBUILTIN PF_Ignore (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_INT(OFS_RETURN) = 0;
}
//too specific to the prinst's builtins.
static void QCBUILTIN PF_Fixme (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int binum;
	char fname[MAX_QPATH];
	if (!prinst->GetBuiltinCallInfo(prinst, &binum, fname, sizeof(fname)))
	{
		binum = 0;
		strcpy(fname, "?unknown?");
	}

	Con_Printf("\n");
	prinst->RunError(prinst, "\nBuiltin %i:%s not implemented.\nMenu is not compatible.", binum, fname);
	PR_BIError (prinst, "bulitin not implemented");
}
static void QCBUILTIN PF_checkbuiltin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	func_t funcref = G_INT(OFS_PARM0);
	char *funcname = NULL;
	int args;
	int builtinno;
	if (prinst->GetFunctionInfo(prinst, funcref, &args, NULL, &builtinno, funcname, sizeof(funcname)))
	{	//qc defines the function at least. nothing weird there...
		if (builtinno > 0 && builtinno < prinst->parms->numglobalbuiltins)
		{
			if (!prinst->parms->globalbuiltins[builtinno] || prinst->parms->globalbuiltins[builtinno] == PF_Fixme || prinst->parms->globalbuiltins[builtinno] == PF_Ignore)
				G_FLOAT(OFS_RETURN) = false;	//the builtin with that number isn't defined.
			else
			{
				G_FLOAT(OFS_RETURN) = true;		//its defined, within the sane range, mapped, everything. all looks good.
				//we should probably go through the available builtins and validate that the qc's name matches what would be expected
				//this is really intended more for builtins defined as #0 though, in such cases, mismatched assumptions are impossible.
			}
		}
		else
			G_FLOAT(OFS_RETURN) = false;	//not a valid builtin (#0 builtins get remapped according to the function name)
	}
	else
	{	//not valid somehow.
		G_FLOAT(OFS_RETURN) = false;
	}
}



void QCBUILTIN PF_CL_precache_sound (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*str;

	str = PR_GetStringOfs(prinst, OFS_PARM0);

	if (S_PrecacheSound(str))
		G_INT(OFS_RETURN) = G_INT(OFS_PARM0);
	else
		G_INT(OFS_RETURN) = 0;
}

//void	setkeydest(float dest) 	= #601;
void QCBUILTIN PF_cl_setkeydest (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//these arguments are stupid
	switch((int)G_FLOAT(OFS_PARM0))
	{
	case 0:
		// key_game
		if (Key_Dest_Has(kdm_menu))
		{
			Menu_Unlink(&menuqc, false);
			Key_Dest_Remove(kdm_menu);
//			Key_Dest_Remove(kdm_message);
//			if (cls.state == ca_disconnected)
//				Key_Dest_Add(kdm_console);
		}
		break;
	case 2:
		// key_menu
		Key_Dest_Remove(kdm_message);
		if (!Key_Dest_Has(kdm_menu))
			Key_Dest_Remove(kdm_console);
		Menu_Push(&menuqc, false);
		break;
	case 1:
		// key_message
		//Key_Dest_Remove(kdm_menu);
		//Key_Dest_Add(kdm_message);
		// break;
	default:
		PR_BIError (prinst, "PF_setkeydest: wrong destination %i !\n",(int)G_FLOAT(OFS_PARM0));
	}
}
//float	getkeydest(void)	= #602;
void QCBUILTIN PF_cl_getkeydest (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (Key_Dest_Has(kdm_menu))
		G_FLOAT(OFS_RETURN) = 2;
//	else if (Key_Dest_Has(kdm_message))
//		G_FLOAT(OFS_RETURN) = 1;
	else
		G_FLOAT(OFS_RETURN) = 0;
}

static void QCBUILTIN PF_Remove_ (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *ed;

	ed = (void*)G_EDICT(prinst, OFS_PARM0);

	if (ed->ereftype == ER_FREE)
	{
		Con_DPrintf("Tried removing free entity\n");
		PR_StackTrace(prinst, false);
		return;
	}

	ED_Free (prinst, (void*)ed);
}
static void QCBUILTIN PF_RemoveInstant (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *ed;

	ed = (void*)G_EDICT(prinst, OFS_PARM0);

	if (ed->ereftype == ER_FREE)
	{
		Con_DPrintf("Tried removing free entity\n");
		PR_StackTrace(prinst, false);
		return;
	}

	prinst->EntFree(prinst, (void*)ed, true);
}

static void QCBUILTIN PF_CopyEntity (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *in, *out;

	in = (menuedict_t*)G_EDICT(prinst, OFS_PARM0);
	out = (menuedict_t*)G_EDICT(prinst, OFS_PARM1);

	memcpy(out->fields, in->fields, menuentsize);
}

void QCBUILTIN PF_menu_checkextension (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *extname = PR_GetStringOfs(prinst, OFS_PARM0);
	int i;
	// The two Source water modes need both a live renderer and its material loader.
	if (!stricmp(extname, "FTE_CSQC_HL2_WATER_BUDGET"))
	{
		G_FLOAT(OFS_RETURN) = R_HL2WaterBudgetSupported();
		return;
	}
	if (!stricmp(extname, "FTE_CSQC_HL2_WATER_SCREEN"))
	{
		G_FLOAT(OFS_RETURN) = R_HL2WaterScreenSupported();
		return;
	}
	G_FLOAT(OFS_RETURN) = 0;

	for (i = 0; i < QSG_Extensions_count; i++)
	{
		if (!QSG_Extensions[i].name)
			continue;
		if (!stricmp(extname, QSG_Extensions[i].name))
		{
			G_FLOAT(OFS_RETURN) = 1;
			break;
		}
	}
}

void QCBUILTIN PF_CL_precache_file (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_INT(OFS_RETURN) = G_INT(OFS_PARM0);
}

//entity	findchainstring(.string _field, string match) = #26;
void QCBUILTIN PF_menu_findchain (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i, f;
	const char *s;
	string_t t;
	menuedict_t *ent, *chain;	//note, all edicts share the common header, but don't use it's fields!
	eval_t *val;

	chain = (menuedict_t *) *prinst->parms->edicts;

	f = G_INT(OFS_PARM0)+prinst->fieldadjust;
	s = PR_GetStringOfs(prinst, OFS_PARM1);

	for (i = 1; i < *prinst->parms->num_edicts; i++)
	{
		ent = (menuedict_t *)EDICT_NUM_PB(prinst, i);
		if (ent->ereftype == ER_FREE)
			continue;
		t = *(string_t *)&((float*)ent->fields)[f];
		if (!t)
			continue;
		if (strcmp(PR_GetString(prinst, t), s))
			continue;

		val = prinst->GetEdictFieldValue(prinst, (void*)ent, "chain", ev_entity, &menuc_eval.chain);
		if (val)
			val->edict = EDICT_TO_PROG(prinst, (void*)chain);
		chain = ent;
	}

	RETURN_EDICT(prinst, (void*)chain);
}
//entity	findchainfloat(.float _field, float match) = #27;
void QCBUILTIN PF_menu_findchainfloat (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i, f;
	float s;
	menuedict_t	*ent, *chain;	//note, all edicts share the common header, but don't use it's fields!
	eval_t *val;

	chain = (menuedict_t *) *prinst->parms->edicts;

	f = G_INT(OFS_PARM0)+prinst->fieldadjust;
	s = G_FLOAT(OFS_PARM1);

	for (i = 1; i < *prinst->parms->num_edicts; i++)
	{
		ent = (menuedict_t*)EDICT_NUM_PB(prinst, i);
		if (ent->ereftype == ER_FREE)
			continue;
		if (((float *)ent->fields)[f] != s)
			continue;

		val = prinst->GetEdictFieldValue(prinst, (void*)ent, "chain", ev_entity, &menuc_eval.chain);
		if (val)
			val->edict = EDICT_TO_PROG(prinst, (void*)chain);
		chain = ent;
	}

	RETURN_EDICT(prinst, (void*)chain);
}
//entity	findchainflags(.float _field, float match);
void QCBUILTIN PF_menu_findchainflags (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i, f;
	int s;
	menuedict_t	*ent, *chain;	//note, all edicts share the common header, but don't use it's fields!
	eval_t *val;

	chain = (menuedict_t *) *prinst->parms->edicts;

	f = G_INT(OFS_PARM0)+prinst->fieldadjust;
	s = G_FLOAT(OFS_PARM1);

	for (i = 1; i < *prinst->parms->num_edicts; i++)
	{
		ent = (menuedict_t*)EDICT_NUM_PB(prinst, i);
		if (ent->ereftype == ER_FREE)
			continue;
		if ((int)((float *)ent->fields)[f] & s)
			continue;

		val = prinst->GetEdictFieldValue(prinst, (void*)ent, "chain", ev_entity, &menuc_eval.chain);
		if (val)
			val->edict = EDICT_TO_PROG(prinst, (void*)chain);
		chain = ent;
	}

	RETURN_EDICT(prinst, (void*)chain);
}

void QCBUILTIN PF_etof(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = G_EDICTNUM(prinst, OFS_PARM0);
}
void QCBUILTIN PF_ftoe(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int entnum = G_FLOAT(OFS_PARM0);

	RETURN_EDICT(prinst, EDICT_NUM_UB(prinst, entnum));
}

void QCBUILTIN PF_IsNotNull(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int str = G_INT(OFS_PARM0);
	G_FLOAT(OFS_RETURN) = !!str;
}

//float 	altstr_count(string str) = #82;
//returns number of single quoted strings in the string.
void QCBUILTIN PF_altstr_count(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *s;
	int count = 0;
	s = PR_GetStringOfs(prinst, OFS_PARM0);
	for (;*s;s++)
	{
		if (*s == '\\')
		{
			if (!*++s)
				break;
		}
		else if (*s == '\'')
			count++;
	}
	G_FLOAT(OFS_RETURN) = count/2;
}
//string  altstr_prepare(string str) = #83;
void QCBUILTIN PF_altstr_prepare(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char outstr[8192], *out;
	const char *instr, *in;
	int size;

//	VM_SAFEPARMCOUNT( 1, VM_altstr_prepare );

	instr = PR_GetStringOfs(prinst, OFS_PARM0 );
	//VM_CheckEmptyString( instr );

	for( out = outstr, in = instr, size = sizeof(outstr) - 1 ; size && *in ; size--, in++, out++ )
	{
		if( *in == '\'' )
		{
			*out++ = '\\';
			*out = '\'';
			size--;
		}
		else
			*out = *in;
	}
	*out = 0;

	G_INT( OFS_RETURN ) = (int)PR_TempString( prinst, outstr );
}
//string  altstr_get(string str, float num) = #84;
void QCBUILTIN PF_altstr_get(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *altstr, *pos;
	char outstr[8192], *out;
	int count, size;

//	VM_SAFEPARMCOUNT( 2, VM_altstr_get );

	altstr = PR_GetStringOfs(prinst, OFS_PARM0 );
	//VM_CheckEmptyString( altstr );

	count = G_FLOAT( OFS_PARM1 );
	count = count * 2 + 1;

	for( pos = altstr ; *pos && count ; pos++ )
	{
		if( *pos == '\\' && !*++pos )
			break;
		else if( *pos == '\'' )
			count--;
	}

	if( !*pos )
	{
		G_INT( OFS_RETURN ) = (int)PR_SetString( prinst, "" );
		return;
	}

	for( out = outstr, size = sizeof(outstr) - 1 ; size && *pos ; size--, pos++, out++ )
	{
		if( *pos == '\\' )
		{
			if( !*++pos )
				break;
			*out = *pos;
			size--;
		}
		else if( *pos == '\'' )
			break;
		else
			*out = *pos;
	}

	*out = 0;
	G_INT( OFS_RETURN ) = (int)PR_TempString( prinst, outstr );
}
//string  altstr_set(string str, float num, string set) = #85
void QCBUILTIN PF_altstr_set(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int num;
	const char *altstr, *str;
	const char *in;
	char outstr[8192], *out;

//	VM_SAFEPARMCOUNT( 3, VM_altstr_set );

	altstr = PR_GetStringOfs(prinst, OFS_PARM0 );
	//VM_CheckEmptyString( altstr );

	num = G_FLOAT( OFS_PARM1 );

	str = PR_GetStringOfs(prinst, OFS_PARM2 );
	//VM_CheckEmptyString( str );

	out = outstr;
	for( num = num * 2 + 1, in = altstr; *in && num; *out++ = *in++ )
	{
		if( *in == '\\' && !*++in )
			break;
		else if( *in == '\'' )
			num--;
	}

	if( !in )
	{
		G_INT( OFS_RETURN ) = (int)PR_SetString( prinst, "" );
		return;
	}
	// copy set in
	for( ; *str; *out++ = *str++ )
		;
	// now jump over the old contents
	for( ; *in ; in++ )
	{
		if( *in == '\'' || (*in == '\\' && !*++in) )
			break;
	}

	if( !in ) {
		G_INT( OFS_RETURN ) = (int)PR_SetString( prinst, "" );
		return;
	}

	strcpy( out, in );
	G_INT( OFS_RETURN ) = (int)PR_TempString( prinst, outstr );

}

//string(string serveraddress) crypto_getkeyfp
void QCBUILTIN PF_crypto_getkeyfp(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//string(string serveraddress) crypto_getidfp
void QCBUILTIN PF_crypto_getidfp(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//float(string serveraddress) crypto_getidstatus
void QCBUILTIN PF_crypto_getidstatus(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//string(string serveraddress) crypto_getencryptlevel
void QCBUILTIN PF_crypto_getencryptlevel(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//string(float i) crypto_getmykeyfp
void QCBUILTIN PF_crypto_getmykeyfp(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//string(float i) crypto_getmyidfp
void QCBUILTIN PF_crypto_getmyidfp(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}
//float(float i) PF_crypto_getmyidstatus
void QCBUILTIN PF_crypto_getmyidstatus(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//not supported.
	G_INT(OFS_RETURN) = 0;
}

static void QCBUILTIN PF_m_precache_model(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *modelname = PR_GetStringOfs(prinst, OFS_PARM0);
	Mod_ForName(modelname, MLV_WARN);
}
static model_t *QDECL MP_GetCModel(struct world_s *w, int modelindex)
{
	extern int		mod_numknown;
	modelindex--;
	if (modelindex < 0 || modelindex >= mod_numknown)
		return NULL;
	return &mod_known[modelindex];
}
static void QCBUILTIN PF_m_getmodelindex(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *modelname = PR_GetStringOfs(prinst, OFS_PARM0);
	model_t *m = Mod_ForName(modelname, MLV_WARN);
	if (m)
		G_FLOAT(OFS_RETURN) = (m-mod_known)+1;
	else
		G_FLOAT(OFS_RETURN) = 0;
}
static void QCBUILTIN PF_m_setmodel(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	const char *modelname = PR_GetStringOfs(prinst, OFS_PARM1);
	eval_t *modelval = prinst->GetEdictFieldValue(prinst, (void*)ent, "model", ev_string, &menuc_eval.model);
	eval_t *minsval = prinst->GetEdictFieldValue(prinst, (void*)ent, "mins", ev_vector, &menuc_eval.mins);
	eval_t *maxsval = prinst->GetEdictFieldValue(prinst, (void*)ent, "maxs", ev_vector, &menuc_eval.maxs);
	eval_t *modelidxval = prinst->GetEdictFieldValue(prinst, (void*)ent, "modelindex", ev_float, &menuc_eval.modelindex);
	model_t *mod = Mod_ForName(modelname, MLV_WARN);
	if (modelval)
		modelval->string = G_INT(OFS_PARM1);	//lets hope garbage collection is enough.
	else
		Con_Printf("PF_m_setmodel: no model field!\n");

	if (mod)
		while(mod->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(mod, &mod->loadstate, MLS_LOADING);
	if (modelidxval)
		modelidxval->_float = mod?(mod-mod_known)+1:0;

	if (mod && minsval)
		VectorCopy(mod->mins, minsval->_vector);
	if (mod && maxsval)
		VectorCopy(mod->maxs, maxsval->_vector);
}
static void QCBUILTIN PF_m_setcustomskin(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	const char *fname = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *skindata = PF_VarString(prinst, 2, pr_globals);
	eval_t *val = prinst->GetEdictFieldValue(prinst, (void*)ent, "skinobject", ev_string, &menuc_eval.skinobject);
	if (!val)
	{
		Con_Printf("PF_m_setcustomskin: no skinobject field!\n");
		return;
	}

	if (val->_float > 0)
	{
		Mod_WipeSkin(val->_float, false);
		val->_float = 0;
	}

	if (*fname || *skindata)
	{
		if (*skindata)
			val->_float = Mod_ReadSkinFile(fname, skindata);
		else
			val->_float = -(int)Mod_RegisterSkinFile(fname);
	}
}
//trivially basic
static void QCBUILTIN PF_m_setorigin(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	float *org = G_VECTOR(OFS_PARM1);
	eval_t *val = prinst->GetEdictFieldValue(prinst, (void*)ent, "origin", ev_vector, &menuc_eval.origin);
	if (val)
		VectorCopy(org, val->_vector);
	else
		Con_Printf("PF_m_setorigin: no origin field!\n");
}
static void QCBUILTIN PF_m_clearscene(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
//	CL_DecayLights ();

#if defined(SKELETALOBJECTS) || defined(RAGDOLLS)
	world_t *world = prinst->parms->user;
	if (world)
		skel_dodelete(world);
#endif
	CL_ClearEntityLists();

	V_ClearRefdef(&menuview);
	r_refdef.drawsbar = false;
	r_refdef.drawcrosshair = false;
	V_CalcRefdef(&menuview);	//set up the defaults
	r_refdef.flags |= RDF_NOWORLDMODEL;
}
static void QDECL MP_Read_FrameState(pubprogfuncs_t *prinst, wedict_t *ent, framestate_t *fstate)
{
	eval_t *frame1val = prinst->GetEdictFieldValue(prinst, (void*)ent, "frame", ev_float, &menuc_eval.frame1);
	eval_t *frame2val = prinst->GetEdictFieldValue(prinst, (void*)ent, "frame2", ev_float, &menuc_eval.frame2);
	eval_t *lerpfracval = prinst->GetEdictFieldValue(prinst, (void*)ent, "lerpfrac", ev_float, &menuc_eval.lerpfrac);
	eval_t *frame1timeval = prinst->GetEdictFieldValue(prinst, (void*)ent, "frame1time", ev_float, &menuc_eval.frame1time);
	eval_t *frame2timeval = prinst->GetEdictFieldValue(prinst, (void*)ent, "frame2time", ev_float, &menuc_eval.frame2time);
	eval_t *skelobjectval = prinst->GetEdictFieldValue(prinst, (void*)ent, "skeletonindex", ev_float, &menuc_eval.skelobject);

	fstate->g[FST_BASE].endbone = 0;
	fstate->g[FS_REG].endbone = 0x7fffffff;
	fstate->g[FS_REG].frame[0] = frame1val?frame1val->_float:0;
	fstate->g[FS_REG].frame[1] = frame2val?frame2val->_float:0;
	fstate->g[FS_REG].lerpweight[1] = lerpfracval?lerpfracval->_float:0;
	fstate->g[FS_REG].frametime[0] = frame1timeval?frame1timeval->_float:0;
	fstate->g[FS_REG].frametime[1] = frame2timeval?frame2timeval->_float:0;
	//nettest Patch 155: this builder does not zero the struct and its callers
	//keep a framestate_t on the stack, so the new member has to be written here
	//or the HL cross-fade reads garbage.  MenuQC drives its own animation clock,
	//so it gets the value the fade read before the member existed.
	fstate->g[FS_REG].seqtime   = fstate->g[FS_REG].frametime[0];
	fstate->g[FST_BASE].seqtime = fstate->g[FST_BASE].frametime[0];

#if FRAME_BLENDS >= 4
	fstate->g[FS_REG].frame[2] = fstate->g[FS_REG].frame[0];
	fstate->g[FS_REG].lerpweight[2] = 0;
	fstate->g[FS_REG].frame[3] = fstate->g[FS_REG].frame[0];
	fstate->g[FS_REG].lerpweight[3] = 0;
	fstate->g[FS_REG].lerpweight[0] = 1-(fstate->g[FS_REG].lerpweight[1]+fstate->g[FS_REG].lerpweight[2]+fstate->g[FS_REG].lerpweight[3]);
#else
	fstate->g[FS_REG].lerpweight[0] = 1-fstate->g[FS_REG].lerpweight[1];
#endif

#if defined(SKELETALOBJECTS) || defined(RAGDOLL)
	fstate->bonecount = 0;
	fstate->bonestate = NULL;
	if (skelobjectval && skelobjectval->_float)
		skel_lookup(&menu_world, skelobjectval->_float, fstate);
#endif
}
static void QDECL MP_Get_FrameState(struct world_s *w, wedict_t *ent, framestate_t *fstate)
{
	MP_Read_FrameState(w->progs, ent, fstate);
}
static qboolean CopyMenuEdictToEntity(pubprogfuncs_t *prinst, menuedict_t *in, entity_t *out)
{
	eval_t *modelval = prinst->GetEdictFieldValue(prinst, (void*)in, "model", ev_string, &menuc_eval.model);
	eval_t *originval = prinst->GetEdictFieldValue(prinst, (void*)in, "origin", ev_vector, &menuc_eval.origin);
	eval_t *anglesval = prinst->GetEdictFieldValue(prinst, (void*)in, "angles", ev_vector, &menuc_eval.angles);
	eval_t *skinval = prinst->GetEdictFieldValue(prinst, (void*)in, "skin", ev_float, &menuc_eval.skin);
	eval_t *frame1val = prinst->GetEdictFieldValue(prinst, (void*)in, "frame", ev_float, &menuc_eval.frame1);
	eval_t *frame2val = prinst->GetEdictFieldValue(prinst, (void*)in, "frame2", ev_float, &menuc_eval.frame2);
	eval_t *lerpfracval = prinst->GetEdictFieldValue(prinst, (void*)in, "lerpfrac", ev_float, &menuc_eval.lerpfrac);
	eval_t *frame1timeval = prinst->GetEdictFieldValue(prinst, (void*)in, "frame1time", ev_float, &menuc_eval.frame1time);
	eval_t *frame2timeval = prinst->GetEdictFieldValue(prinst, (void*)in, "frame2time", ev_float, &menuc_eval.frame2time);
	eval_t *skelobjectval = prinst->GetEdictFieldValue(prinst, (void*)in, "skeletonindex", ev_float, &menuc_eval.skelobject);
	eval_t *colormapval = prinst->GetEdictFieldValue(prinst, (void*)in, "colormap", ev_float, &menuc_eval.colormap);
	eval_t *renderflagsval = prinst->GetEdictFieldValue(prinst, (void*)in, "renderflags", ev_float, &menuc_eval.renderflags);
	eval_t *skinobjectval = prinst->GetEdictFieldValue(prinst, (void*)in, "skinobject", ev_float, &menuc_eval.skinobject);
	eval_t *colourmodval = prinst->GetEdictFieldValue(prinst, (void*)in, "colormod", ev_vector, &menuc_eval.colourmod);
	eval_t *alphaval = prinst->GetEdictFieldValue(prinst, (void*)in, "alpha", ev_float, &menuc_eval.alpha);
	int ival;
	int rflags;

	rflags = renderflagsval?renderflagsval->_float:0;

	memset(out, 0, sizeof(*out));
	if (modelval)
		out->model = Mod_ForName(prinst->StringToNative(prinst, modelval->_int), MLV_WARN);
	if (originval)
		VectorCopy(originval->_vector, out->origin);
	if (!anglesval)anglesval = (eval_t*)vec3_origin;
	AngleVectors(anglesval->_vector, out->axis[0], out->axis[1], out->axis[2]);
	VectorInverse(out->axis[1]);

	out->scale = 1;
	out->skinnum = skinval?skinval->_float:0;
	out->framestate.g[FS_REG].frame[0] = frame1val?frame1val->_float:0;
	out->framestate.g[FS_REG].frame[1] = frame2val?frame2val->_float:0;
	out->framestate.g[FS_REG].lerpweight[1] = lerpfracval?lerpfracval->_float:0;
	out->framestate.g[FS_REG].lerpweight[0] = 1-out->framestate.g[FS_REG].lerpweight[1];
	out->framestate.g[FS_REG].frametime[0] = frame1timeval?frame1timeval->_float:0;
	out->framestate.g[FS_REG].frametime[1] = frame2timeval?frame2timeval->_float:0;
	out->framestate.g[FS_REG].seqtime      = out->framestate.g[FS_REG].frametime[0];	//nettest Patch 155

#if defined(SKELETALOBJECTS) || defined(RAGDOLL)
	out->framestate.bonecount = 0;
	out->framestate.bonestate = NULL;
	if (skelobjectval && skelobjectval->_float)
		skel_lookup(&menu_world, skelobjectval->_float, &out->framestate);
#endif

	out->customskin = skinobjectval?skinobjectval->_float:0;

	//FIXME: colourmap
	ival = colormapval?colormapval->_float:0;
	out->playerindex = -1;
	if (ival >= 1024)
	{
		//DP COLORMAP extension
		out->topcolour = (ival>>4) & 0x0f;
		out->bottomcolour = ival & 0xf;
	}
/*	else if (ival > 0 && ival <= MAX_CLIENTS)
	{	//FIXME: tie to the current skin/topcolor/bottomcolor cvars somehow?
		out->playerindex = ival - 1;
		out->topcolour = cl.players[ival-1].ttopcolor;
		out->bottomcolour = cl.players[ival-1].tbottomcolor;
	}*/
	else
	{
		out->topcolour = TOP_DEFAULT;
		out->bottomcolour = BOTTOM_DEFAULT;
	}

	VectorSet(out->glowmod, 1,1,1);
	if (!colourmodval || (!colourmodval->_vector[0] && !colourmodval->_vector[1] && !colourmodval->_vector[2]))
		VectorSet(out->shaderRGBAf, 1, 1, 1);
	else
	{
		out->flags |= RF_FORCECOLOURMOD;
		VectorCopy(colourmodval->_vector, out->shaderRGBAf);
	}
	if (!alphaval || !alphaval->_float || alphaval->_float == 1)
		out->shaderRGBAf[3] = 1.0f;
	else
	{
		out->flags |= RF_TRANSLUCENT;
		out->shaderRGBAf[3] = alphaval->_float;
	}

	if (rflags & CSQCRF_ADDITIVE)
		out->flags |= RF_ADDITIVE;
	if (rflags & CSQCRF_DEPTHHACK)
		out->flags |= RF_DEPTHHACK;

	if (out->model)
		return true;
	return false;
}
static void QCBUILTIN PF_m_addentity(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	if (in->ereftype == ER_FREE || in->entnum == 0)
	{
		Con_Printf("Tried drawing a free/removed/world entity\n");
		return;
	}

	if (CopyMenuEdictToEntity(prinst, in, &ent))
		V_AddAxisEntity(&ent);
}
static void QCBUILTIN PF_m_addentity_lighting(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	menuedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	if (in->ereftype == ER_FREE || in->entnum == 0)
	{
		Con_Printf("Tried drawing a free/removed/world entity\n");
		return;
	}

	if (CopyMenuEdictToEntity(prinst, in, &ent))
	{
		ent.light_known = true;
		VectorCopy(G_VECTOR(OFS_PARM1), ent.light_dir);
		VectorCopy(G_VECTOR(OFS_PARM2), ent.light_avg);
		VectorCopy(G_VECTOR(OFS_PARM3), ent.light_range);

		V_AddAxisEntity(&ent);
	}
}
static void QCBUILTIN PF_m_renderscene(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	V_ApplyRefdef();
	R_RenderView();
}
void QCBUILTIN PF_R_SetViewFlag(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
void QCBUILTIN PF_R_GetViewFlag(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);


static void QCBUILTIN PF_menu_cprint (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *str = PF_VarString(prinst, 0, pr_globals);
	SCR_CenterPrint(0, str, true);
}

//Sends text over to the client's execution buffer at trusted (LOCAL)
//level instead of INSECURE.  Use for menu/UI-driven changes the user
//explicitly triggered — bypasses the CVAR_NOTFROMSERVER gate so things
//like sys_highpriority / sys_clocktype / sys_framepacing can be set
//from in-menu sliders.  Menu-only by design; do NOT add to CSQC/SSQC
//where remote-code paths can reach it (the security model assumes any
//cvar_set/localcmd from those VMs is server-controlled and untrusted).
static void QCBUILTIN PF_M_localcmd_local (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *str = PF_VarString(prinst, 0, pr_globals);
	Cbuf_AddText(str, RESTRICT_LOCAL);
}

// ui_journal, like all MENU commands, refuses game-code binds. The local
// settings picker may bind this one fixed command; don't promote arbitrary text.
static void QCBUILTIN PF_M_setkeybind(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (prinst->callargc == 2 && !strcmp(PR_GetStringOfs(prinst, OFS_PARM1), "ui_journal"))
		Key_SetBinding(MP_TranslateQCtoFTECodes(G_FLOAT(OFS_PARM0)), ~0, "ui_journal", RESTRICT_LOCAL);
	else
		PF_cl_setkeybind(prinst, pr_globals);
}

static void QCBUILTIN PF_M_video_renderer(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = R_MenuRenderer(G_FLOAT(OFS_PARM0), true);
}

// Local menu only. Share the six selectors and value limits with the in-game picker.
static void QCBUILTIN PF_M_latewarp_option(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float option = G_FLOAT(OFS_PARM0);
	G_FLOAT(OFS_RETURN) = option >= 0 && option <= 5 && option == (int)option &&
		LateWarp_MenuSet((int)option, G_FLOAT(OFS_PARM1));
}

//FTESurf Patch 2687: void(vector pos, vector size) textfield_active: a field with the keyboard is being drawn (each frame).
//Patch 2695: without a size, a key press is wanted rather than text.
void QCBUILTIN PF_cl_textfield_active(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!G_FLOAT(OFS_PARM1+0) && !G_FLOAT(OFS_PARM1+1))
	{
		vid.textkey = true;
		return;
	}
	vid.textfield_rect[0] = G_FLOAT(OFS_PARM0+0);
	vid.textfield_rect[1] = G_FLOAT(OFS_PARM0+1);
	vid.textfield_rect[2] = G_FLOAT(OFS_PARM1+0);
	vid.textfield_rect[3] = G_FLOAT(OFS_PARM1+1);
	vid.textfield = true;
}

static void QCBUILTIN PF_M_latewarp_target(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = latewarp2_active ? LateWarp2_AutoCap() : -1;
}

static void QCBUILTIN PF_cl_changelevel (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#ifndef CLIENTONLY
	const char *nextmap = PR_GetStringOfs(prinst, OFS_PARM0);
	if (sv.active || !cls.state)
	{
		char buf[1024];
		Cbuf_AddText(va("changelevel %s\n", COM_QuotedString(nextmap, buf, sizeof(buf), false)), sv.active?RESTRICT_INSECURE:RESTRICT_LOCAL);	//only the menu's own code may start a game
	}
#endif
}
static void QCBUILTIN PF_crash (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int binum;
	char fname[MAX_QPATH];
	//allow people to rename it or whatever
	if (!prinst->GetBuiltinCallInfo(prinst, &binum, fname, sizeof(fname)))
	{
		binum = 0;
		strcpy(fname, "?unknown?");
	}

	prinst->RunError(prinst, "\n%s called", fname);
}
static void QCBUILTIN PF_stackdump (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	prinst->StackTrace(prinst, true);
}
#define PF_cl_clientcommand PF_Fixme
#define PF_altstr_ins PF_Fixme	//insert after, apparently

static void MP_ConsoleCommand_f(void)
{
	char cmd[2048];
	Q_snprintfz(cmd, sizeof(cmd), "%s %s", Cmd_Argv(0), Cmd_Args());
	MP_ConsoleCommand(cmd);
}
static void QCBUILTIN PF_menu_registercommand (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *str = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *desc = (prinst->callargc>1)?PR_GetStringOfs(prinst, OFS_PARM1):NULL;
	if (desc && !*desc)
		desc = NULL;
	if (!Cmd_Exists(str))
		Cmd_AddCommandD(str, MP_ConsoleCommand_f, desc);
}

static void PF_m_clipboard_got(void *ctx, const char *utf8)
{
	void *pr_globals;
	unsigned int unicode;
	int error;

	while (*utf8)
	{
		unicode = utf8_decode(&error, utf8, &utf8);
		if (error)
			unicode = 0xfffdu;

		if (!menu_world.progs || !mpfuncs.inputevent)
			return;
	#ifdef TEXTEDITOR
		if (editormodal)
			return;
	#endif

		pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = CSIE_PASTE;
		G_FLOAT(OFS_PARM1) = 0;
		G_FLOAT(OFS_PARM2) = unicode;
		G_FLOAT(OFS_PARM3) = 0;

		qcinput_scan = G_FLOAT(OFS_PARM1);
		qcinput_unicode = G_FLOAT(OFS_PARM2);
		PR_ExecuteProgram (menu_world.progs, mpfuncs.inputevent);
		qcinput_scan = 0;	//and stop replay attacks
		qcinput_unicode = 0;
	}
}
static void QCBUILTIN PF_m_clipboard_get(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	clipboardtype_t cliptype = G_FLOAT(OFS_PARM0);
	Sys_Clipboard_PasteText(cliptype, PF_m_clipboard_got, prinst);
}

/*
  FTESurf Patch 667: float() clipboard_paste -- OUR MENU'S PASTE.  clipboard_get
  above answers whoever calls it; this one is asked while this VM is being
  handed a paste chord (Ctrl+V, Shift+Ins) that a device pressed (-> it was
  such a chord, so the key is not text), and gives one line (CL_PasteLine) as
  CSIE_PASTE events.
  AT ONCE ONLY WITH NOBODY ABOUT: no server, no demo, so no game code and no
  stuffed text, and what a server left behind (a bind, an alias) keeps its
  level and is turned away by MP_ConsoleCommand.  With a server about the
  player is asked first, as for game code (pr_clcmd.c): this VM's test
  commands feed it keys, clicks and focus, and a chord can come from play.
  That the builtin exists is how our menu knows it may ask at all.
*/
#define MP_PASTE_MAX 256
static int mp_key_code;	/*the key-down MP_KeyEvent is handing over*/
static unsigned int mp_pastevm;	/*moves whenever this VM is shut*/
static unsigned int mp_paste_text[MP_PASTE_MAX];
static int mp_paste_chars;	/*a line taken and not yet given*/
qboolean IN_RealKeyDown(void);	/*in_generic.c, Patch 625*/
// P2670: MENU buttons consume their release on the following draw, not in MP_KeyEvent.
static int mp_dlss_press;
static qboolean mp_dlss_release;
int CL_PasteLine(const char *utf8, unsigned int *out, int max);	/*pr_clcmd.c*/
void CL_PasteAsk(void (*give)(const unsigned int *text, int chars, unsigned int vm), unsigned int vm);
void CL_PasteDrop(void (*give)(const unsigned int *text, int chars, unsigned int vm));
/* The OS callback only stages text. The connected manager calls its receiver
   outside VM execution; apply under the menu's own error boundary before later
   input can use the old field value. An active VM still stages for MP_Draw. */
static void MP_Paste_Flush(void);
static void MP_Paste_Got(void *ctx, const char *utf8)
{	/*still nobody about: X11 answers frames later, and a connection can have been made*/
	if ((unsigned int)(size_t)ctx == mp_pastevm && cls.state == ca_disconnected && !cls.demoplayback)
		mp_paste_chars = CL_PasteLine(utf8, mp_paste_text, MP_PASTE_MAX);
}
static void MP_PasteGive(const unsigned int *text, int chars, unsigned int vm)
{
	if (vm != mp_pastevm || chars > MP_PASTE_MAX)
		return;
	memcpy(mp_paste_text, text, sizeof(text[0])*chars);
	mp_paste_chars = chars;
	if (inmenuprogs || !menu_world.progs || !mpfuncs.inputevent)
		return;
	if (setjmp(mp_abort))
		return;
	inmenuprogs++;
	MP_Paste_Flush();
	inmenuprogs--;
	if (R2D_Flush)
		R2D_Flush();
}
static void MP_Paste_Flush(void)
{
	unsigned int text[MP_PASTE_MAX];
	int i, chars = mp_paste_chars;
	void *pr_globals;

	mp_paste_chars = 0;
	memcpy(text, mp_paste_text, sizeof(text[0])*chars);
	memset(mp_paste_text, 0, sizeof(mp_paste_text));
	for (i = 0; i < chars; i++)
	{
		if (!menu_world.progs || !mpfuncs.inputevent)
			return;
		pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = CSIE_PASTE;
		G_FLOAT(OFS_PARM1) = 0;
		G_FLOAT(OFS_PARM2) = text[i];
		G_FLOAT(OFS_PARM3) = 0;
		PR_ExecuteProgram (menu_world.progs, mpfuncs.inputevent);
	}
}
static void QCBUILTIN PF_m_clipboard_paste(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	qboolean chord = false;
	if (mp_key_code == 'v' || mp_key_code == 'V')	/*not AltGr's Ctrl+Alt*/
		chord = (keydown[K_LCTRL] || keydown[K_RCTRL]) && !(keydown[K_LALT] || keydown[K_RALT]);
	else if (mp_key_code == K_INS)
		chord = (keydown[K_LSHIFT] || keydown[K_RSHIFT]);
	G_FLOAT(OFS_RETURN) = 0;
	if (!chord || !IN_RealKeyDown())
		return;
	mp_key_code = 0;	/*one a press*/
	if (cls.state == ca_disconnected && !cls.demoplayback)
	{
		mp_paste_chars = 0;
		Sys_Clipboard_PasteText(CBT_CLIPBOARD, MP_Paste_Got, (void*)(size_t)mp_pastevm);
		MP_Paste_Flush();
	}
	else
		CL_PasteAsk(MP_PasteGive, mp_pastevm);
	G_FLOAT(OFS_RETURN) = 1;	/*last: the events above were calls of their own*/
}

//FTESurf Patch 465: the map browser's download button.
//menuqc's localcmd runs at RESTRICT_INSECURE (pr_bgcmd.c PF_localcmd), so a
//`download maps/foo.bsp` from the menu takes CL_Download_f's SERVER-INITIATED
//branch, and that branch is wrong for us twice over: cl_download_redirection
//defaults to 2, which permits only demos/*.mvd and package/*.pak and refuses a
//bare map outright; and its flags carry no DLLF_ALLOWWEB, so even when allowed it
//ignores sv_dlURL and crawls over the netchan at sv_maxdrate (500KB/s default).
//A builtin is reachable only from our own menu.dat and never from a server, so it
//can take the user's intent at face value. We compose the path from a validated
//BARE NAME rather than accepting one, so no caller can steer it.
//Returns 0 refused, 1 started, 2 already present.
//
//Patch 466 adds the optional second argument: downloadmap(name, force). Having
//a FILE of that name and having the RIGHT BUILD are different facts, and only
//the first one was ever checked -- so the one case the button could not help
//with was a wrong build, which is exactly the case a server kicks you for
//(mapcrc mismatch, "being modfied", cl_parse.c:7669). force skips the presence
//test and passes DLLF_OVERWRITE.
//
//The result does NOT overwrite the user's Steam content: localname resolves to
//the gamedir write path, so the file lands in ftesurf/maps/ and SHADOWS the
//copy in a lower mount. Combined with Patch 465's .tmp-then-rename, a re-get
//that fails leaves the old build in place rather than no map at all.
// Menu-only entry point. Do not expose this in the remotely supplied CSQC VM:
// menu localcmd deliberately has the same command restriction as untrusted input.
static void QCBUILTIN PF_m_gameupdate(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float action = G_FLOAT(OFS_PARM0);
	G_FLOAT(OFS_RETURN) = false;
	if (!(action >= 0 && action <= 6) || action != (int)action) return;
	G_FLOAT(OFS_RETURN) = QKU_MenuAction((int)action);
}

static void QCBUILTIN PF_m_downloadmap(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *name = PR_GetStringOfs(prinst, OFS_PARM0);
	qboolean force = (prinst->callargc > 1) && G_FLOAT(OFS_PARM1);
	unsigned int flags = DLLF_USEREXPLICIT|DLLF_REQUIRED|DLLF_VERBOSE|DLLF_ALLOWWEB;
	char rel[MAX_QPATH];
	const char *c;

	G_FLOAT(OFS_RETURN) = 0;

	if (!name || !*name || strlen(name) > MAX_QPATH-16)
		return;
	for (c = name; *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
		      (*c >= '0' && *c <= '9') || *c == '_' || *c == '-'))
			return;	//a map name, not a path: no dot, slash, colon or backslash reaches here

	Q_snprintfz(rel, sizeof(rel), "maps/%s.bsp", name);

	if (force)
		flags |= DLLF_OVERWRITE;	//cl_parse.c:1012 -- the presence test is what this skips
	else if (COM_FCheckExists(rel))
	{
		G_FLOAT(OFS_RETURN) = 2;
		return;
	}
	else
	{	//FTESurf Patch 1656: an installed GoldSrc package is not mounted until its map loads
		if (FS_GoldSrc_Ready(name))	//present and the catalogue's bytes; a stale one is fetched again
		{
			G_FLOAT(OFS_RETURN) = 2;
			return;
		}
	}

#ifdef HAVE_SERVER
	if (sv.state)
	{	//FTESurf Patch 1670: during a local game, from the web mirror (cl_parse.c) -- except the map that game runs,
		//whose world the server holds in the model cache it shares with us: 3, "after this game" (menu P1094).
		if (!Q_strcasecmp(name, svs.name))
		{
			G_FLOAT(OFS_RETURN) = 3;
			return;
		}
		flags |= DLLF_WEBONLY;
	}
#endif

	//CL_CheckOrEnqueDownloadFile returns TRUE for "do not wait" -- already held, a
	//local server, or the enqueue failed -- and FALSE once it is really queued.
	if (!CL_CheckOrEnqueDownloadFile(rel, rel, flags))
	{
		//FTESurf Patch 1550: not during a signon. There it runs CL_LoadModels, whose failures Host_EndGame from
		//inside this builtin (see MP_HostAbort); Host_Frame pumps the queue every frame anyway.
		if (!cl.sendprespawn)
			CL_RequestNextDownload();	//nothing pumps the queue from the menu; see the Patch 465 block there
		G_FLOAT(OFS_RETURN) = 1;
	}
}

//FTESurf Patch 466: the size, in KB, of the maps/<name>.bsp the engine would
//actually LOAD -- resolved through FS_FLocateFile, ie the mount order, not a
//directory listing. search_getfilesize answers for whichever duplicate the
//search happened to list first, and NAMESORT is an explicitly unstable qsort
//(pr_bgcmd.c:3592-3598), so with the same map in two mounts it can describe the
//copy the engine will NOT load -- which is precisely the case this exists for.
//
//KILOBYTES, NOT BYTES, and that is not cosmetic: a QC float is 32-bit, exact
//only to 2^24, and maps here run past 200 MB. surf_666 alone is 21,644,745
//bytes, already past the point where a byte count survives the trip. KB also
//matches data/mapdl.txt's own column, so the two are compared as authored.
//Rounded up the same way tools/mapscan.py rounds: (n + 1023) / 1024.
//Returns 0 when the map is not present at all.
static void QCBUILTIN PF_m_goldsrcimport(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float action = G_FLOAT(OFS_PARM0);
	if (action == 2 || action == 3)
	{
		const char *id = PR_GetStringOfs(prinst, OFS_PARM1);
		qboolean ready = FS_GoldSrc_LocalReady(id); // also validates the bare map id
		if (ready && action == 3)
			Cbuf_AddText(va("sv_public 0\ndeathmatch 1\nmaxclients 2\ncoop 0\nset sv_zones_curated 1\nmap \"%s\"\n", id), RESTRICT_LOCAL);
		G_FLOAT(OFS_RETURN) = ready;
	}
	else
		G_FLOAT(OFS_RETURN) = FS_GoldSrc_Import(action == 1);
}

static void QCBUILTIN PF_m_mapfilekb(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *name = PR_GetStringOfs(prinst, OFS_PARM0);
	char rel[MAX_QPATH];
	flocation_t loc;
	const char *c;

	G_FLOAT(OFS_RETURN) = 0;

	if (!name || !*name || strlen(name) > MAX_QPATH-16)
		return;
	for (c = name; *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
		      (*c >= '0' && *c <= '9') || *c == '_' || *c == '-'))
			return;

	Q_snprintfz(rel, sizeof(rel), "maps/%s.bsp", name);

	if (FS_FLocateFile(rel, FSLF_IFFOUND, &loc))
		G_FLOAT(OFS_RETURN) = (float)((loc.len + 1023) / 1024);	//integer divide FIRST: this is a ceiling, not a ratio
	else
	{	//FTESurf Patch 1656: a GoldSrc map's package, which holds the map (downloads/ is a mounted path)
		char id[MAX_QPATH];
		Q_strncpyz(id, name, sizeof(id));
		Q_strlwr(id);
		if (FS_FLocateFile(va("goldsrc/%s.pk3", id), FSLF_IFFOUND, &loc))
			G_FLOAT(OFS_RETURN) = (float)((loc.len + 1023) / 1024);
	}
}

//FTESurf Patch 480: which of a map's extra packs this player has, for the map
//browser's badges -- FS_AddonState on one data/mapdeps.txt spec
//("steam:Team Fortress 2/tf"): 0 not installed, 1 installed, 2 mounted, -1
//cannot tell (a spec that is not steam:, or one longer than a path).
static void QCBUILTIN PF_m_fs_addonstate(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *spec = PR_GetStringOfs(prinst, OFS_PARM0);
	G_FLOAT(OFS_RETURN) = (spec && strlen(spec) < MAX_OSPATH) ? FS_AddonState(spec) : -1;
}

/*
  FTESurf Patch 1739: a game's own art from the player's Steam client cache, for the map browser's mount-game icons.
  steam_libraryimage(imagename, appid, kind) loads <steam>/appcache/librarycache/<appid>/ "icon" (the one 40-hex
  .jpg there, Steam's 32x32 app icon; the older layout's <appid>_icon.jpg) or "logo" (logo.png) into a texture
  named imagename, for drawpic.  1 loaded, 0 not.  Read off the disk, never through the VFS; nothing is shipped.
*/
vfsfile_t *QDECL VFSOS_Open(const char *osname, const char *mode);	//fs.h
static qboolean PF_m_ishex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int QDECL PF_m_steamicon_pick(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	char *best = parm;
	const char *base = COM_SkipPath(fname);
	size_t i;
	if (strlen(base) != 44 || Q_strcasecmp(base + 40, ".jpg"))
		return true;
	for (i = 0; i < 40; i++)
		if (!PF_m_ishex(base[i]))
			return true;
	if (fsize > 0 && fsize < 256*1024 && (!*best || Q_strcasecmp(base, best) < 0))	//one a game; the lowest name if more
		Q_strncpyz(best, base, MAX_OSPATH);
	return true;
}
static void QCBUILTIN PF_m_steam_libraryimage(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *imagename = PR_GetStringOfs(prinst, OFS_PARM0);
	int appid = G_FLOAT(OFS_PARM1);
	const char *kind = PR_GetStringOfs(prinst, OFS_PARM2);
	char root[MAX_OSPATH], dir[MAX_OSPATH], path[MAX_OSPATH], pick[MAX_OSPATH];
	vfsfile_t *f;
	qofs_t len;
	qbyte *data;
	texid_t tid;
	unsigned int flags;
	G_FLOAT(OFS_RETURN) = 0;
	if (!imagename || !*imagename || strlen(imagename) >= MAX_QPATH || appid <= 0 || appid > 99999999 || !kind)
		return;
	if (!FS_SteamClientRoot(root, sizeof(root)))
		return;
	Q_snprintfz(dir, sizeof(dir), "%s/appcache/librarycache/%i", root, appid);
	if (!strcmp(kind, "logo"))
		Q_snprintfz(path, sizeof(path), "%s/logo.png", dir);
	else if (!strcmp(kind, "icon"))
	{
		*pick = 0;
		Sys_EnumerateFiles(dir, "*.jpg", PF_m_steamicon_pick, pick, NULL);
		if (*pick)
			Q_snprintfz(path, sizeof(path), "%s/%s", dir, pick);
		else
			Q_snprintfz(path, sizeof(path), "%s/appcache/librarycache/%i_icon.jpg", root, appid);
	}
	else
		return;
	f = VFSOS_Open(path, "rb");     //the size is checked before anything is read
	if (!f)
		return;
	len = VFS_GETLEN(f);
	if (len <= 0 || len > 8*1024*1024)
	{
		VFS_CLOSE(f);
		return;
	}
	data = BZ_Malloc(len);
	if (VFS_READ(f, data, len) != len)
	{
		VFS_CLOSE(f);
		BZ_Free(data);
		return;
	}
	VFS_CLOSE(f);
	//the flags Shader_Default2D asks for, so drawpic's lookup (Image_FindTexture matches CLAMP and PREMULTIPLYALPHA)
	//finds this texture whether the pic was drawn before or after; NOPURGE, or a map load's Image_Purge would unload
	//an icon no row has drawn yet, and drawpic would then look for it in the VFS
	flags = IF_UIPIC|IF_NOPICMIP|IF_NOMIPMAP|IF_CLAMP|IF_HIGHPRIORITY|IF_NOPURGE | (Shader_2DPicPremul()?IF_PREMULTIPLYALPHA:0);
	tid = Image_FindTexture(imagename, NULL, flags);
	if (!TEXVALID(tid))
		tid = Image_CreateTexture(imagename, NULL, flags);
	if (!TEXVALID(tid))
	{
		BZ_Free(data);
		return;
	}
	tid->flags |= IF_NOPURGE;
	//Image_LoadMipsFromMemory frees data whether or not it decodes
	G_FLOAT(OFS_RETURN) = Image_LoadTextureFromMemory(tid, tid->flags, tid->ident, imagename, data, len) ? 1 : 0;
}

qboolean CL_FriendsSign(const char *nonce, const char *op, const char *who, char *out, size_t outlen);
static void QCBUILTIN PF_m_friends_sign(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char out[256];
	G_INT(OFS_RETURN) = 0;
	if (CL_FriendsSign(PR_GetStringOfs(prinst, OFS_PARM0), PR_GetStringOfs(prinst, OFS_PARM1),
					   PR_GetStringOfs(prinst, OFS_PARM2), out, sizeof(out)))
		RETURN_TSTRING(out);
}

static void QCBUILTIN PF_m_sys_openfiledialog(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);	//FTESurf Patch 1746
static void QCBUILTIN PF_m_sys_dlss_link(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_m_sys_fsr4_install(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static struct {
	char *name;
	builtin_t bifunc;
	int ebfsnum;
}  BuiltinList[] = {
	{"checkextension",			PF_menu_checkextension,		1},
	{"checkbuiltin",			PF_checkbuiltin,			0},
	{"error",					PF_error,					2},
	{"objerror",				PF_nonfatalobjerror,		3},
	{"print",					PF_print,					4},
	{"bprint",					PF_cl_bprint,				5},
	{"msprint",					PF_cl_sprint,				6},
	{"cprint",					PF_menu_cprint,				7},
	{"normalize",				PF_normalize,				8},
	{"vlen",					PF_vlen,					9},
	{"vectoyaw",				PF_vectoyaw,				10},
	{"vectoangles",				PF_vectoangles,				11},
	{"crossproduct",			PF_crossproduct,			0},
	{"random",					PF_random,					12},
	{"localcmd",				PF_localcmd,				13},
	{"friends_sign",			PF_m_friends_sign,			0},
	{"localcmd_local",			PF_M_localcmd_local,		0},
	{"video_renderer",			PF_M_video_renderer,		0},
	{"latewarp_option",			PF_M_latewarp_option,		0},
	{"latewarp_target",			PF_M_latewarp_target,		0},
	{"textfield_active",		PF_cl_textfield_active,		0},
	{"cvar",					PF_menu_cvar,				14},
	{"cvar_set",				PF_menu_cvar_set,			15},
	{"dprint",					PF_dprint,					16},
	{"ftos",					PF_ftos,					17},
	{"fabs",					PF_fabs,					18},
	{"vtos",					PF_vtos,					19},
	{"etos",					PF_etos,					20},
	{"stof",					PF_stof,					21},

	{"json_parse",				PF_json_parse,				0},
	{"json_free",				PF_memfree,					0},
	{"json_get_value_type",		PF_json_get_value_type,		0},
	{"json_get_integer",		PF_json_get_integer,		0},
	{"json_get_float",			PF_json_get_float,			0},
	{"json_get_string",			PF_json_get_string,			0},
	{"json_find_object_child",	PF_json_find_object_child,	0},
	{"json_get_length",			PF_json_get_length,			0},
	{"json_get_child_at_index",	PF_json_get_child_at_index,	0},
	{"json_get_name",			PF_json_get_name,			0},

	{"js_run_script",			PF_js_run_script,			0},
	
	{"stoi",					PF_stoi,					0},
	{"itos",					PF_itos,					0},
	{"stoh",					PF_stoh,					0},
	{"htos",					PF_htos,					0},
	{"ftoi",					PF_ftoi,					0},
	{"itof",					PF_itof,					0},
	{"ftou",					PF_ftou,					0},
	{"utof",					PF_utof,					0},

	{"spawn",					PF_Spawn,					22},
	{"remove",					PF_Remove_,					23},
	{"removeinstant",			PF_RemoveInstant,			0},
	{"find",					PF_FindString,				24},
	{"findfloat",				PF_FindFloat,				25},
	{"findentity",				PF_FindFloat,				25},
	{"findchain",				PF_menu_findchain,			26},
	{"findchainfloat",			PF_menu_findchainfloat,		27},
#ifdef QCGC
	{"find_list",				PF_FindList,				0},
#endif
	{"precache_file",			PF_CL_precache_file,		28},
	{"precache_sound",			PF_CL_precache_sound,		29},
	{"coredump",				PF_coredump,				30},
	{"traceon",					PF_traceon,					31},
	{"traceoff",				PF_traceoff,				32},
	{"eprint",					PF_eprint,					33},
	{"rint",					PF_rint,					34},
	{"floor",					PF_floor,					35},
	{"ceil",					PF_ceil,					36},
	{"nextent",					PF_nextent,					37},
	{"sin",						PF_Sin,						38},
	{"cos",						PF_Cos,						39},
	{"sqrt",					PF_Sqrt,					40},
	{"randomvec",				PF_randomvector,			41},
	{"registercvar",			PF_registercvar,			42},
	{"min",						PF_min,						43},
	{"max",						PF_max,						44},
	{"bound",					PF_bound,					45},
	{"pow",						PF_pow,						46},
	{"logarithm",				PF_Logarithm,				0},
	{"entityprotection",		PF_entityprotection,		0},
	{"copyentity",				PF_CopyEntity,				47},
	{"fopen",					PF_fopen,					48},
	{"fclose",					PF_fclose,					49},
	{"fgets",					PF_fgets,					50},
	{"fputs",					PF_fputs,					51},
	{"file_sha256_step",		PF_file_sha256_step,			0},
	{"fread",					PF_fread,					0},
	{"fwrite",					PF_fwrite,					0},
	{"fseek",					PF_fseek32,					0},
	{"fsize",					PF_fsize32,					0},
	{"fseek64",					PF_fseek64,					0},
	{"fsize64",					PF_fsize64,					0},
	{"strlen",					PF_strlen,					52},
	{"strcat",					PF_strcat,					53},
	{"substring",				PF_substring,				54},
	{"stov",					PF_stov,					55},
	{"strzone",					PF_strzone,					56},
	{"strunzone",				PF_strunzone,				57},
#ifdef QCGC
	{"createbuffer",			PF_createbuffer,			0},
#endif
	{"tokenize",				PF_Tokenize,				58},
	{"argv",					PF_ArgV,					59},
	{"isserver",				PF_isserver,				60},
	{"clientcount",				PF_cl_clientcount,			61},						//float	clientcount(void)  = #61;
	{"clientstate",				PF_clientstate,				62},
	{"clientcommand",			PF_cl_clientcommand,		63},						//void	clientcommand(float client, string s)  = #63;
	{"changelevel",				PF_cl_changelevel,			64},						//void	changelevel(string map)  = #64;
	{"localsound",				PF_cl_localsound,			65},
	{"getmousepos",				PF_cl_getmousepos,			66},
	{"gettime",					PF_gettimef,				67},
	{"gettimed",				PF_gettimed,				0},
	{"loadfromdata",			PF_loadfromdata,			68},
	{"loadfromfile",			PF_loadfromfile,			69},
	{"mod",						PF_mod,						70},
	{"cvar_string",				PF_menu_cvar_string,		71},
	{"crash",					PF_crash,					72},				//void	crash(void)	= #72;
	{"stackdump",				PF_stackdump,				73},			//void	stackdump(void) = #73;
	{"search_begin",			PF_search_begin,			74},
	{"search_end",				PF_search_end,				75},
	{"search_getsize",			PF_search_getsize,			76},
	{"search_getfilename",		PF_search_getfilename,		77},
	{"search_getfilesize",		PF_search_getfilesize,		0},
	{"search_getfilemtime",		PF_search_getfilemtime,		0},
	{"search_getpackagename",	PF_search_getpackagename,	0},
	{"search_fopen",			PF_search_fopen,			0},
	{"chr2str",					PF_chr2str,					78},
	{"etof",					PF_etof,					79},
	{"ftoe",					PF_ftoe,					80},
	{"validstring",				PF_IsNotNull,				81},
	{"altstr_count",			PF_altstr_count, 			82},
	{"altstr_prepare",			PF_altstr_prepare, 			83},
	{"altstr_get",				PF_altstr_get,				84},
	{"altstr_set",				PF_altstr_set, 				85},
	{"altstr_ins",				PF_altstr_ins,				86},
	{"findflags",				PF_FindFlags,				87},
	{"findchainflags",			PF_menu_findchainflags,		88},
	{"cvar_defstring",			PF_cvar_defstring,			89},
	{"setmodel",				PF_m_setmodel,				90},
	{"precache_model",			PF_m_precache_model,		91},
	{"setorigin",				PF_m_setorigin,				92},
															//gap
	{"getmodelindex",			PF_m_getmodelindex,			200},
	{"externcall",				PF_externcall,				201},
	{"addprogs",				PF_cl_addprogs,				202},
	{"externvalue",				PF_externvalue,				203},
	{"externset",				PF_externset,				204},
															//gap
	{"fork",					PF_Fork,					210},
	{"abort",					PF_Abort,					211},
	{"sleep",					PF_Sleep,					212},
															//gap
	{"strstrofs",				PF_strstrofs,				221},
	{"str2chr",					PF_str2chr,					222},
	{"chr2str",					PF_chr2str,					223},
	{"strconv",					PF_strconv,					224},
	{"strpad",					PF_strpad,					225},
	{"infoadd",					PF_infoadd,					226},
	{"infoget",					PF_infoget,					227},
	{"strcmp",					PF_strncmp,					228},
	{"strncmp",					PF_strncmp,					228},
	{"strcasecmp",				PF_strncasecmp,				229},
	{"strncasecmp",				PF_strncasecmp,				230},
	{"strtrim",					PF_strtrim,					0},
															//gap
	{"shaderforname",			PF_shaderforname,			238},
	{"sendpacket",				PF_cl_SendPacket,			242},
															//gap
	{"skel_create",				PF_skel_create,				263},//float(float modlindex) skel_create = #263; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_build",				PF_skel_build,				264},//float(float skel, entity ent, float modelindex, float retainfrac, float firstbone, float lastbone, optional float addition) skel_build = #264; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_build_ptr",			PF_skel_build_ptr,			0},//float(float skel, int numblends, __variant *blends, int blendsize) skel_build_ptr = #0;
	{"skel_get_numbones",		PF_skel_get_numbones,		265},//float(float skel) skel_get_numbones = #265; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_get_bonename",		PF_skel_get_bonename,		266},//string(float skel, float bonenum) skel_get_bonename = #266; // (FTE_CSQC_SKELETONOBJECTS) (returns tempstring)
	{"skel_get_boneparent",		PF_skel_get_boneparent,		267},//float(float skel, float bonenum) skel_get_boneparent = #267; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_find_bone",			PF_skel_find_bone,			268},//float(float skel, string tagname) skel_get_boneidx = #268; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_get_bonerel",		PF_skel_get_bonerel,		269},//vector(float skel, float bonenum) skel_get_bonerel = #269; // (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
	{"skel_get_boneabs",		PF_skel_get_boneabs,		270},//vector(float skel, float bonenum) skel_get_boneabs = #270; // (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
	{"skel_set_bone",			PF_skel_set_bone,			271},//void(float skel, float bonenum, vector org) skel_set_bone = #271; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_premul_bone",		PF_skel_premul_bone,		272},//void(float skel, float bonenum, vector org) skel_mul_bone = #272; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_premul_bones",		PF_skel_premul_bones,		273},//void(float skel, float startbone, float endbone, vector org) skel_mul_bone = #273; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_postmul_bone",		PF_skel_postmul_bone,		0},//void(float skel, float bonenum, vector org) skel_mul_bone = #272; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
//	{"skel_postmul_bones",		PF_skel_postmul_bones,		0},//void(float skel, float startbone, float endbone, vector org) skel_mul_bone = #273; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_copybones",			PF_skel_copybones,			274},//void(float skeldst, float skelsrc, float startbone, float entbone) skel_copybones = #274; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_delete",				PF_skel_delete,				275},//void(float skel) skel_delete = #275; // (FTE_CSQC_SKELETONOBJECTS)
	{"frameforname",			PF_frameforname,			276},//float(float modidx, string framename) frameforname = #276 (FTE_CSQC_SKELETONOBJECTS)
	{"frameduration",			PF_frameduration,			277},//float(float modidx, float framenum) frameduration = #277 (FTE_CSQC_SKELETONOBJECTS)
	{"frameforaction",			PF_frameforaction,			0},//float(float modidx, int actionid) frameforaction = #0
	{"processmodelevents",		PF_processmodelevents,		0},
	{"getnextmodelevent",		PF_getnextmodelevent,		0},
	{"getmodeleventidx",		PF_getmodeleventidx,		0},
	{"frametoname",				PF_frametoname,				0},//string(float modidx, float framenum) frametoname
	{"modelframecount",			PF_modelframecount,			0},
															//gap
	{"hash_createtab",			PF_hash_createtab,			287},
	{"hash_destroytab",			PF_hash_destroytab,			288},
	{"hash_add",				PF_hash_add,				289},
	{"hash_get",				PF_hash_get,				290},
	{"hash_delete",				PF_hash_delete,				291},
	{"hash_getkey",				PF_hash_getkey,				292},
	{"hash_getcb",				PF_hash_getcb,				293},
	{"checkcommand",			PF_checkcommand,			294},
	{"argescape",				PF_argescape,				295},
															//gap
	{"clearscene",				PF_m_clearscene,			300},
//	{"addentities",				PF_Fixme,					301},
	{"addentity",				PF_m_addentity,				302},//FIXME: needs setmodel, origin, angles, colormap(eep), frame etc, skin, 
	{"addentity_lighting",		PF_m_addentity_lighting,	0},
#ifdef CSQC_DAT
	{"setproperty",				PF_R_SetViewFlag,			303},//should be okay to share
#endif
	{"renderscene",				PF_m_renderscene,			304},//too module-specific
//	{"dynamiclight_add",		PF_R_DynamicLight_Add,		305},//should be okay to share
	{"R_BeginPolygon",			PF_R_PolygonBegin,			306},//useful for 2d stuff
	{"R_PolygonVertex",			PF_R_PolygonVertex,			307},
	{"R_EndPolygon",			PF_R_PolygonEnd,			308},
#ifdef CSQC_DAT
	{"getproperty",				PF_R_GetViewFlag,			309},//should be okay to share
#endif
//unproject													310
//project													311

#ifdef CSQC_DAT
	{"r_uploadimage",			PF_CL_uploadimage,			0},
#endif
	{"r_readimage",				PF_CL_readimage,			0},


	{"print_csqc",				PF_print,					339},
	{"setwatchpoint",			PF_setwatchpoint,			0},
	{"keynumtostring_csqc",		PF_cl_keynumtostring,		340},
	{"stringtokeynum_csqc",		PF_cl_stringtokeynum,		341},
	{"getkeybind",				PF_cl_getkeybind,			342},
	{"setcursormode",			PF_cl_setcursormode,		343},
	{"getcursormode",			PF_cl_getcursormode,		0},	
	{"setmousepos",				PF_cl_setmousepos,			0},


	{"clipboard_get",			PF_m_clipboard_get,			0},
	{"clipboard_paste",			PF_m_clipboard_paste,		0},	//FTESurf Patch 667
	{"clipboard_set",			PF_cl_clipboard_set,		0},

//	{NULL,						PF_Fixme,					344},
//	{NULL,						PF_Fixme,					345},
//	{NULL,						PF_Fixme,					346},
//	{NULL,						PF_Fixme,					347},
//	{NULL,						PF_Fixme,					348},
	{"setlocaluserinfo",		PF_cl_setlocaluserinfo,			0},
	{"getlocaluserinfo",		PF_cl_getlocaluserinfostring,	0},
	{"setlocaluserinfoblob",	PF_cl_setlocaluserinfo,			0},
	{"getlocaluserinfoblob",	PF_cl_getlocaluserinfoblob,		0},
	{"isdemo",					PF_isdemo,					349},
//	{NULL,						PF_Fixme,					350},
//	{NULL,						PF_Fixme,					351},
	{"queueaudio",				PF_cl_queueaudio,			0},
	{"getqueuedaudiotime",		PF_cl_getqueuedaudiotime,	0},
	{"registercommand",			PF_menu_registercommand,	352},
	{"wasfreed",				PF_WasFreed,				353},
	{"serverkey",				PF_cl_serverkey,			354},	// #354 string(string key) serverkey;
	{"serverkeyfloat",			PF_cl_serverkeyfloat,		0},		// #0 float(string key) serverkeyfloat;
	{"serverkeyblob",			PF_cl_serverkeyblob,		0},
#ifdef HAVE_MEDIA_DECODER
	{"videoplaying",			PF_cs_media_getstate,		355},
#endif
	{"findfont",				PF_CL_findfont,				356},
	{"loadfont",				PF_CL_loadfont,				357},
															//gap
//	{"dynamiclight_get",		PF_R_DynamicLight_Get,		372},
//	{"dynamiclight_set",		PF_R_DynamicLight_Set,		373},
//	{NULL,						PF_Fixme,					374},
//	{NULL,						PF_Fixme,					375},
	{"setcustomskin",			PF_m_setcustomskin,			376},
															//gap
	{"memalloc",				PF_memalloc,				384},
	{"memrealloc",				PF_memrealloc,				0},
	{"memfree",					PF_memfree,					385},
	{"memcmp",					PF_memcmp,					0},
	{"memcpy",					PF_memcpy,					386},
	{"memfill8",				PF_memfill8,				387},
	{"memgetval",				PF_memgetval,				388},
	{"memsetval",				PF_memsetval,				389},
	{"memptradd",				PF_memptradd,				390},
	{"memstrsize",				PF_memstrsize,				0},
	{"con_getset",				PF_SubConGetSet,			391},
	{"con_printf",				PF_SubConPrintf,			392},
	{"con_draw",				PF_SubConDraw,				393},
	{"con_input",				PF_SubConInput,				394},
	{"setwindowcaption",		PF_cl_setwindowcaption,		0},
	{"cvars_haveunsaved",		PF_cvars_haveunsaved,		0},
															//gap
//	{"writebyte,				PF_Fixme,					401},
//	{"writechar,				PF_Fixme,					402},
//	{"writeshort,				PF_Fixme,					403},
//	{"writelong,				PF_Fixme,					404},
//	{"writeangle,				PF_Fixme,					405},
//	{"writecoord,				PF_Fixme,					406},
//	{"writestring,				PF_Fixme,					407},
//	{"writeentity,				PF_Fixme,					408},
															//gap
	{"buf_create",				PF_buf_create,				440},
	{"buf_del",					PF_buf_del,					441},
	{"buf_getsize",				PF_buf_getsize,				442},
	{"buf_copy",				PF_buf_copy,				443},
	{"buf_sort",				PF_buf_sort,				444},
	{"buf_implode",				PF_buf_implode,				445},
	{"bufstr_get",				PF_bufstr_get,				446},
	{"bufstr_set",				PF_bufstr_set,				447},
	{"bufstr_add",				PF_bufstr_add,				448},
	{"bufstr_free",				PF_bufstr_free,				449},
//	{NULL,						PF_Fixme,					450},
	{"iscachedpic",				PF_CL_is_cached_pic,		451},
	{"precache_pic",			PF_CL_precache_pic,			452},
	{"free_pic",				PF_CL_free_pic,				453},
	{"drawcharacter",			PF_CL_drawcharacter,		454},
	{"drawrawstring",			PF_CL_drawrawstring,		455},
	{"drawpic",					PF_CL_drawpic,				456},
	{"drawrotpic",				PF_CL_drawrotpic,			0},
	{"drawfill",				PF_CL_drawfill,				457},
	{"drawsetcliparea",			PF_CL_drawsetcliparea,		458},
	{"drawresetcliparea",		PF_CL_drawresetcliparea,	459},
	{"ui_native_status",		PF_ui_native_status,		0},
	{"ui_native_open",		PF_ui_native_open,		0},
	{"ui_native_draw",		PF_ui_native_draw,		0},
	{"ui_native_close",		PF_ui_native_close,		0},
	{"ui_native_input_status",	PF_ui_native_input_status,	0},
	{"ui_native_input",		PF_ui_native_input,		0},
	{"ui_native_poll",		PF_ui_native_poll,		0},
	{"ui_native_model_status",	PF_ui_native_model_status,	0},
	{"ui_native_model_limit",	PF_ui_native_model_limit,	0},
	{"ui_native_model_begin",	PF_ui_native_model_begin,	0},
	{"ui_native_model_widget",	PF_ui_native_model_widget,	0},
	{"ui_native_model_commit",	PF_ui_native_model_commit,	0},
	{"ui_native_model_poll",	PF_ui_native_model_poll,		0},
	{"ui_native_plot_status",	PF_ui_native_plot_status,	0},
	{"ui_native_plot_begin",	PF_ui_native_plot_begin,	0},
	{"ui_native_plot_series",	PF_ui_native_plot_series,	0},
	{"ui_native_plot_rows",	PF_ui_native_plot_rows,		0},
	{"ui_native_plot_commit",	PF_ui_native_plot_commit,	0},
	{"ui_native_plot_view",	PF_ui_native_plot_view,		0},
	{"drawgetimagesize",		PF_CL_drawgetimagesize,		460},
	{"drawgetimagesize_async", PF_CL_drawgetimagesize_async, 0},
#ifdef HAVE_MEDIA_DECODER
	{"cin_open",				PF_cs_media_create,			461},
	{"cin_close",				PF_cs_media_destroy,		462},
	{"cin_setstate",			PF_cs_media_setstate,		463},
	{"cin_getstate",			PF_cs_media_getstate,		464},
	{"cin_restart",				PF_cs_media_restart, 		465},
#endif
	{"drawline",				PF_CL_drawline,				466},
	{"drawstring",				PF_CL_drawcolouredstring,	467},
	{"stringwidth",				PF_CL_stringwidth,			468},
	{"drawsubpic",				PF_CL_drawsubpic,			469},
	{"drawroundbox",			PF_CL_drawroundbox,			0},	//FTESurf Patch 2734
	{"drawrotsubpic",			PF_CL_drawrotsubpic,		0},
	{"drawtextfield",			PF_CL_DrawTextField,		0},

#ifdef HAVE_LEGACY
	{"drawrotpic_dp",			PF_CL_drawrotpic_dp,		470},
#endif
//MERGES WITH CLIENT+SERVER BUILTIN MAPPINGS BELOW
	{"asin",					PF_asin,					471},
	{"acos",					PF_acos,					472},
	{"atan",					PF_atan,					473},
	{"atan2",					PF_atan2,					474},
	{"tan",						PF_tan,						475},
	{"strlennocol",				PF_strlennocol,				476},
	{"strdecolorize",			PF_strdecolorize,			477},
	{"strftime",				PF_strftime,				478},
	{"tokenizebyseparator",		PF_tokenizebyseparator,		479},
	{"strtolower",				PF_strtolower,				480},
	{"strtoupper",				PF_strtoupper,				481},
	{"csqc_cvar_defstring",		PF_cvar_defstring,			482},
//	{NULL,						PF_Fixme,					483},
	{"strreplace",				PF_strreplace,				484},
	{"strireplace",				PF_strireplace,				485},
//	{NULL,						PF_Fixme,					486},
#ifdef HAVE_MEDIA_DECODER
	{"gecko_create",			PF_cs_media_create,			487},
	{"gecko_destroy",			PF_cs_media_destroy,		488},
	{"gecko_navigate",			PF_cs_media_command,		489},
	{"gecko_keyevent",			PF_cs_media_keyevent,		490},
	{"gecko_mousemove",			PF_cs_media_mousemove,		491},
	{"gecko_resize",			PF_cs_media_resize,			492},
	{"gecko_get_texture_extent",PF_cs_media_get_texture_extent,493},
	{"gecko_getproperty",		PF_cs_media_getproperty,	0},
#endif
	{"crc16",					PF_crc16,					494},
	{"cvar_type",				PF_cvar_type,				495},
	{"numentityfields",			PF_numentityfields,			496},
	{"findentityfield",			PF_findentityfield,			0},
	{"entityfieldref",			PF_entityfieldref,			0},
	{"entityfieldname",			PF_entityfieldname,			497},
	{"entityfieldtype",			PF_entityfieldtype,			498},
	{"getentityfieldstring",	PF_getentityfieldstring,	499},
	{"putentityfieldstring",	PF_putentityfieldstring,	500},
//	{NULL,						PF_Fixme,					501},
//	{NULL,						PF_Fixme,					502},
	{"whichpack",				PF_whichpack,				503},
	{"gameupdate", PF_m_gameupdate, 0},
	{"downloadmap",				PF_m_downloadmap,			0},	//FTESurf Patch 465
	{"mapfilekb",				PF_m_mapfilekb,				0},	//FTESurf Patch 466
	{"goldsrcimport",			PF_m_goldsrcimport,			0},
	{"fs_addonstate",			PF_m_fs_addonstate,			0},	//FTESurf Patch 480
	{"steam_libraryimage",		PF_m_steam_libraryimage,	0},	//FTESurf Patch 1739
															//gap
	{"uri_escape",				PF_uri_escape,				510},
	{"uri_unescape",			PF_uri_unescape,			511},
	{"base64encode",			PF_base64encode,			0},
	{"base64decode",			PF_base64decode,			0},
	{"num_for_edict",			PF_etof,					512},
	{"uri_get",					PF_uri_get,					513},
	{"uri_post",				PF_uri_get,					513},
	{"uri_postfile",			PF_uri_postfile,			0},	//FTESurf Patch 1746: menu only (a file body)
	{"uri_progress",			PF_uri_progress,			0},
	{"uri_review",				PF_uri_review,				0},	//FTESurf Patch 2398: menu only (the game review token)
	{"sys_openfiledialog",		PF_m_sys_openfiledialog,	0},	//FTESurf Patch 1746
	{"sys_dlss_link",			PF_m_sys_dlss_link,			0},	//FTESurf Patch 2670: MENU only, no URL argument
	{"sys_fsr4_install",		PF_m_sys_fsr4_install,		0},	//FTESurf Patch 2703: MENU only, no URL argument
	{"tokenize_console",		PF_tokenize_console,		514},
	{"argv_start_index",		PF_argv_start_index,		515},
	{"argv_end_index",			PF_argv_end_index,			516},
	{"buf_cvarlist",			PF_buf_cvarlist,			517},
	{"cvar_description",		PF_cvar_description,		518},
	{"cvar_setdescription",		PF_cvar_setdescription,		0},	//FTESurf Patch 2302
															//gap
	{"log",						PF_Logarithm,				532},
//	{"getsoundtime",			PF_Fixme,					533},
	{"snd_getvis",				PF_snd_getvis,				0},	//FTESurf: snd_vis.c
	{"snd_visimage",			PF_snd_visimage,			0},
	{"soundlength",				PF_soundlength,				534},
	{"buf_loadfile",			PF_buf_loadfile,			535},
	{"buf_writefile",			PF_buf_writefile,			536},
	{"bufstr_find",				PF_bufstr_find,				537},
//	{"matchpattern",			PF_Fixme,					538},
															//gap
	{"setkeydest",				PF_cl_setkeydest,			601},
	{"getkeydest",				PF_cl_getkeydest,			602},
	{"setmousetarget",			PF_cl_setmousetarget,		603},
	{"getmousetarget",			PF_cl_getmousetarget,		604},
	{"callfunction",			PF_callfunction,			605},
	{"writetofile",				PF_writetofile,				606},
	{"isfunction",				PF_isfunction,				607},
	{"getresolution",			PF_cl_getresolution,		608},
	{"keynumtostring",			PF_cl_keynumtostring,		609},
	{"findkeysforcommand",		PF_cl_findkeysforcommand,	610},
	{"findkeysforcommandex",	PF_cl_findkeysforcommandex,	0},
	{"gethostcachevalue",		PF_cl_gethostcachevalue,	611},
	{"gethostcachestring",		PF_cl_gethostcachestring,	612},
	{"parseentitydata",			PF_parseentitydata,			613},
	{"generateentitydata",		PF_generateentitydata,		0},

	{"stringtokeynum",			PF_cl_stringtokeynum,		614},

	{"resethostcachemasks",		PF_cl_resethostcachemasks,	615},
	{"sethostcachemaskstring",	PF_cl_sethostcachemaskstring,616},
	{"sethostcachemasknumber",	PF_cl_sethostcachemasknumber,617},
	{"resorthostcache",			PF_cl_resorthostcache,		618},
	{"sethostcachesort",		PF_cl_sethostcachesort,		619},
	{"refreshhostcache",		PF_cl_refreshhostcache,		620},
	{"gethostcachenumber",		PF_cl_gethostcachenumber,	621},
	{"gethostcacheindexforkey",	PF_cl_gethostcacheindexforkey,622},
	{"addwantedhostcachekey",	PF_cl_addwantedhostcachekey,623},
#ifdef CL_MASTER
	{"getextresponse",			PF_cl_getextresponse,		624},
#endif
	{"netaddress_resolve",		PF_netaddress_resolve,		625},
	{"getgamedirinfo",			PF_cl_getgamedirinfo,		626},
#ifdef PACKAGEMANAGER
	{"getpackagemanagerinfo",	PF_cl_getpackagemanagerinfo,0},
#endif
	{"sprintf",					PF_sprintf,					627},
//	{NULL,						PF_Fixme,					628},
//	{NULL,						PF_Fixme,					629},
	{"setkeybind",				PF_M_setkeybind,			630},
	{"getbindmaps",				PF_cl_GetBindMap,			631},
	{"setbindmaps",				PF_cl_SetBindMap,			632},
	{"crypto_getkeyfp",			PF_crypto_getkeyfp,			633},
	{"crypto_getidfp",			PF_crypto_getidfp,			634},
	{"crypto_getencryptlevel",	PF_crypto_getencryptlevel,	635},
	{"crypto_getmykeyfp",		PF_crypto_getmykeyfp,		636},
	{"crypto_getmyidfp",		PF_crypto_getmyidfp,		637},
//	{NULL,						PF_Fixme,					638},
	{"digest_hex",				PF_digest_hex,				639},
	{"digest_ptr",				PF_digest_ptr,				0},
//	{NULL,						PF_Fixme,					640},
	{"crypto_getmyidstatus",	PF_crypto_getmyidstatus,	641},
//	{"coverage",				PF_Fixme,					642},
	{"crypto_getidstatus",		PF_crypto_getidstatus,		643},
//	{NULL,						PF_Fixme,					644},
//	{NULL,						PF_Fixme,					645},
//	{NULL,						PF_Fixme,					646},
//	{NULL,						PF_Fixme,					647},
//	{NULL,						PF_Fixme,					648},
//	{NULL,						PF_Fixme,					649},
	{"fcopy",					PF_fcopy,					650},
	{"frename",					PF_frename,					651},
	{"fremove",					PF_fremove,					652},
	{"fexists",					PF_fexists,					653},
	{"rmtree",					PF_rmtree,					654},

	{"stachievement_unlock",	PF_Fixme,					730},	// EXT_STEAM_REKI
	{"stachievement_query",		PF_Fixme,					731},	// EXT_STEAM_REKI
	{"ststat_setvalue",			PF_Fixme,					732},	// EXT_STEAM_REKI
	{"ststat_increment",		PF_Fixme,					733},	// EXT_STEAM_REKI
	{"ststat_query",			PF_Fixme,					734},	// EXT_STEAM_REKI
	{"stachievement_register",	PF_Fixme,					735},	// EXT_STEAM_REKI
	{"ststat_register",			PF_Fixme,					736},	// EXT_STEAM_REKI
	{"controller_query",		PF_cl_gp_querywithcb,		740},	// EXT_CONTROLLER_REKI
	{"controller_rumble",		PF_cl_gp_rumble,			741},	// EXT_CONTROLLER_REKI
	{"controller_rumbletriggers",PF_cl_gp_rumbletriggers,	742},	// EXT_CONTROLLER_REKI

	{"gp_getlayout",			PF_cl_gp_getbuttontype,		0}, // #0 float(float devid) gp_getbuttontype
	{"gp_rumble",				PF_cl_gp_rumble,			0}, // #0 void(float devid, float amp_low, float amp_high, float duration) gp_rumble
	{"gp_rumbletriggers",		PF_cl_gp_rumbletriggers,	0}, // #0 void(float devid, float left, float right, float duration) gp_rumbletriggers
	{"gp_setledcolor",			PF_cl_gp_setledcolor,		0}, // #0 void(float devid, float red, float green, float blue) gp_setledcolor
	{"gp_settriggerfx",			PF_cl_gp_settriggerfx,		0}, // #0 void(float devid, const void *data, int size) gp_settriggerfx

	{NULL}
};
static builtin_t menu_builtins[1024];


int MP_BuiltinValid(const char *name, int num)
{
	int i;
	for (i = 0; BuiltinList[i].name; i++)
	{
		if (BuiltinList[i].ebfsnum == num)
		{
			if (!strcmp(BuiltinList[i].name, name))
			{
				if (/*BuiltinList[i].bifunc == PF_NoMenu ||*/ BuiltinList[i].bifunc == PF_Fixme)
					return false;
				else
					return true;
			}
		}
	}
	return false;
}

static void MP_SetupBuiltins(void)
{
	int i;
	for (i = 0; i < sizeof(menu_builtins)/sizeof(menu_builtins[0]); i++)
		menu_builtins[i] = PF_Fixme;
	for (i = 0; BuiltinList[i].bifunc; i++)
	{
		if (BuiltinList[i].ebfsnum)
			menu_builtins[BuiltinList[i].ebfsnum] = BuiltinList[i].bifunc;
	}
}

static int PDECL PR_Menu_MapNamedBuiltin(pubprogfuncs_t *progfuncs, int headercrc, const char *builtinname)
{
	int i, binum;
	for (i = 0;BuiltinList[i].name;i++)
	{
		if (!strcmp(BuiltinList[i].name, builtinname) && BuiltinList[i].bifunc != PF_Fixme)
		{
			for (binum = sizeof(menu_builtins)/sizeof(menu_builtins[0]); --binum; )
			{
				if (menu_builtins[binum] && menu_builtins[binum] != PF_Fixme && BuiltinList[i].bifunc)
					continue;
				menu_builtins[binum] = BuiltinList[i].bifunc;
				return binum;
			}
			Con_Printf("No more builtin slots to allocate for %s\n", builtinname);
			break;
		}
	}
	Con_DPrintf("Unknown menu builtin: %s\n", builtinname);
	return 0;
}

static qboolean MP_MouseMove(menu_t *menu, qboolean isabs, unsigned int devid, float xdelta, float ydelta)
{
	void *pr_globals;

	if (!menu_world.progs || !mpfuncs.inputevent)
		return false;

	if (setjmp(mp_abort))
		return false;
	inmenuprogs++;
	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = isabs?CSIE_MOUSEABS:CSIE_MOUSEDELTA;
	G_FLOAT(OFS_PARM1) = (xdelta * vid.width) / vid.pixelwidth;
	G_FLOAT(OFS_PARM2) = (ydelta * vid.height) / vid.pixelheight;
	G_FLOAT(OFS_PARM3) = devid;
	PR_ExecuteProgram (menu_world.progs, mpfuncs.inputevent);
	if (R2D_Flush)
		R2D_Flush();
	inmenuprogs--;
	return G_FLOAT(OFS_RETURN);
}

static qboolean MP_JoystickAxis(menu_t *menu, unsigned int devid, int axis, float value)
{
	void *pr_globals;
	if (!menu_world.progs || !mpfuncs.inputevent)
		return false;
	if (setjmp(mp_abort))
		return false;
	inmenuprogs++;
	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = CSIE_JOYAXIS;
	G_FLOAT(OFS_PARM1) = axis;
	G_FLOAT(OFS_PARM2) = value;
	G_FLOAT(OFS_PARM3) = devid;
	PR_ExecuteProgram (menu_world.progs, mpfuncs.inputevent);
	if (R2D_Flush)
		R2D_Flush();
	inmenuprogs--;
	return G_FLOAT(OFS_RETURN);
}
static qboolean MP_KeyEvent(menu_t *menu, qboolean isdown, unsigned int devid, int key, int unicode)
{
	qboolean result;

#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	mp_key_code = 0;	/*Patch 667: PF_m_clipboard_paste*/
	if (setjmp(mp_abort))
	{
		mp_key_code = 0;
		return true;
	}

	if (isdown)
	{
		mp_key_code = key;
		if (IN_RealKeyDown() && (key == K_MOUSE1 || key == K_ENTER || key == K_GP_A || key == K_TOUCH))
			mp_dlss_press = key;
#ifndef NOBUILTINMENUS
#ifdef _DEBUG
		if (key == 'c')
		{
			if ((keydown[K_LCTRL] || keydown[K_RCTRL]) && (keydown[K_LSHIFT] || keydown[K_RSHIFT]))
			{
				MP_Shutdown();
				M_Init_Internal();
				return true;
			}
		}
#endif
#endif

		mpkeysdown[key>>3] |= (1<<(key&7));
	}
	else
	{	//don't fire up events if it was not actually pressed.
		if (key && !(mpkeysdown[key>>3] & (1<<(key&7))))
			return false;
		mpkeysdown[key>>3] &= ~(1<<(key&7));
		if (key && key == mp_dlss_press)
		{
			mp_dlss_press = 0;
			mp_dlss_release = true;
		}
	}

	menutime = Sys_DoubleTime();
	if (menu_world.g.time)
		*menu_world.g.time = menutime;

	inmenuprogs++;
	if (mpfuncs.inputevent)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = isdown?CSIE_KEYDOWN:CSIE_KEYUP;
		G_FLOAT(OFS_PARM1) = MP_TranslateFTEtoQCCodes(key);
		G_FLOAT(OFS_PARM2) = unicode;
		G_FLOAT(OFS_PARM3) = devid;
		if (isdown)
		{
			qcinput_scan = G_FLOAT(OFS_PARM1);
			qcinput_unicode = G_FLOAT(OFS_PARM2);
		}
		PR_ExecuteProgram(menu_world.progs, mpfuncs.inputevent);
		result = G_FLOAT(OFS_RETURN);
		if (!result && key == K_TOUCH)
		{	//convert touches to mouse, for compat. gestures are untranslated but expected to be ignored.
			G_FLOAT(OFS_PARM0) = isdown?CSIE_KEYDOWN:CSIE_KEYUP;
			G_FLOAT(OFS_PARM1) = MP_TranslateFTEtoQCCodes(K_MOUSE1);
			G_FLOAT(OFS_PARM2) = unicode;
			G_FLOAT(OFS_PARM3) = devid;
			PR_ExecuteProgram(menu_world.progs, mpfuncs.inputevent);
			result = G_FLOAT(OFS_RETURN);
		}
		qcinput_scan = 0;
		qcinput_unicode = 0;
	}
	else if (isdown && mpfuncs.keydown)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		if (key == K_TOUCH)
			key = K_MOUSE1;	//old api doesn't expect touches nor provides feedback for emulation. make sure stuff works.
		G_FLOAT(OFS_PARM0) = MP_TranslateFTEtoQCCodes(key);
		G_FLOAT(OFS_PARM1) = unicode;
		PR_ExecuteProgram(menu_world.progs, mpfuncs.keydown);
		result = true;	//doesn't have a return value, so if the menu is set up for key events, all events are considered eaten.
	}
	else if (!isdown && mpfuncs.keyup)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		if (key == K_TOUCH)
			key = K_MOUSE1;	//old api doesn't expect touches.
		G_FLOAT(OFS_PARM0) = MP_TranslateFTEtoQCCodes(key);
		G_FLOAT(OFS_PARM1) = unicode;
		PR_ExecuteProgram(menu_world.progs, mpfuncs.keyup);
		result = false; // doesn't have a return value, so don't block it
	}
	else
		result = false;
	inmenuprogs--;
	mp_key_code = 0;

	if (R2D_Flush)	//shouldn't be needed, but in case the mod is buggy.
		R2D_Flush();
	return result;
}

void MP_Shutdown (void)
{
	func_t temp;
	if (!menu_world.progs)
		return;

	menuqc.release = NULL; //don't notify
	Menu_Unlink(&menuqc, false);
/*
	{
		char *buffer;
		int size = 1024*1024*8;
		buffer = Z_Malloc(size);
		menuprogs->save_ents(menuprogs, buffer, &size, 1);
		COM_WriteFile("menucore.txt", buffer, size);
		Z_Free(buffer);
	}
*/
	temp = mpfuncs.shutdown;
	mpfuncs.shutdown = 0;
	if (temp && !inmenuprogs)
		PR_ExecuteProgram(menu_world.progs, temp);

	Plug_NativeUI_Release(menu_world.progs);
	PR_Common_Shutdown(menu_world.progs, false);
	menu_world.progs->Shutdown(menu_world.progs);
	memset(&menu_world, 0, sizeof(menu_world));
	PR_ReleaseFonts(kdm_menu);

#ifdef CL_MASTER
	Master_ClearMasks();
#endif

	Cmd_RemoveCommands(MP_ConsoleCommand_f);
	mp_dlss_press = 0;
	mp_dlss_release = false;
	mp_pastevm++;	/*Patch 667: a line read or asked for is not the next VM's*/
	mp_paste_chars = 0;
	memset(mp_paste_text, 0, sizeof(mp_paste_text));
	CL_PasteDrop(MP_PasteGive);

	Key_Dest_Remove(kdm_menu);
	key_dest_absolutemouse &= ~kdm_menu;
}

static void MP_TryRelease(menu_t *m, qboolean force)
{
	if (inmenuprogs)
		return;	//if the qc asked for it, the qc probably already knows about it. don't recurse.
	MP_Toggle(0);

	if (force && Menu_IsLinked(m))
	{
		Con_Printf(CON_ERROR"Menuqc retook key grabs when ordered to yield. Killing.\n");
		MP_Shutdown();
		M_Init_Internal();
	}
}

void *VARGS PR_CB_Malloc(int size);	//these functions should be tracked by the library reliably, so there should be no need to track them ourselves.
void VARGS PR_CB_Free(void *mem);

//Any menu builtin error or anything like that will come here.
void VARGS Menu_Abort (const char *format, ...)
{
	va_list		argptr;
	char		string[1024];

	va_start (argptr, format);
	vsnprintf (string,sizeof(string)-1, format,argptr);
	va_end (argptr);

	Con_Printf("Menu_Abort: %s\nShutting down menu.dat\n", string);

	if (pr_menu_coreonerror.value)
	{
		char *buffer;
		size_t size = 1024*1024*8;
		buffer = Z_Malloc(size);
		menu_world.progs->save_ents(menu_world.progs, buffer, &size, size, 3);
		COM_WriteFile("menucore.txt", FS_GAMEONLY, buffer, size);
		Z_Free(buffer);
	}

	MP_Shutdown();
	M_Init_Internal();

	if (inmenuprogs)	//something in the menu caused the problem, so...
	{
		inmenuprogs = 0;
		longjmp(mp_abort, 1);
	}
}

/*
FTESurf Patch 1550: Host_Frame's host_abort landing, where no VM call can still be live (Host_Frame is not
re-entered). A Host_EndGame inside a menu builtin jumped past inmenuprogs-- and left the menu VM's call depth
up; PR_ExecuteProgram collects only at depth 0, so menu.dat never collected again and its temp-string table
grew until the game died (initlib.c PR_AllocTempStringLen). CSQC needs none of this: CL_Disconnect shut it down.
*/
void MP_HostAbort(void)
{
	int PDECL PR_ResetExecution(pubprogfuncs_t *ppf);	//qclib pr_exec.c
	int depth, was = inmenuprogs;
	inmenuprogs = 0;	//review: also when the VM is gone, or the next one inherits the count (MP_Executing, the P1259 pump)
	if (!menu_world.progs)
		return;
	depth = PR_ResetExecution(menu_world.progs);
	if (depth || was)
		Con_Printf("menu.dat: the game ended inside one of its calls (depth %i); its call stack is reset\n", depth);
}

void MP_CvarChanged(cvar_t *var)
{
	if (menu_world.progs)
	{
		PR_AutoCvar(menu_world.progs, var);
	}
}

pbool PDECL Menu_CheckHeaderCrc(pubprogfuncs_t *inst, progsnum_t idx, int crc, const char *filename)
{
	if (crc == 10020)
		return true;	//its okay
	Con_Printf("progs crc is invalid for %s\n", filename);
	if (crc == 12776)
	{	//whoever wrote wrath fucked up.
		Con_Printf("(please correct .src include orders)\n");
		return true;
	}
	return false;
}

static void *PDECL MP_PRReadFile (const char *path, qbyte *(PDECL *buf_get)(void *buf_ctx, size_t size), void *buf_ctx, size_t *size, pbool issource)
{
	flocation_t loc;
	if (FS_FLocateFile(path, FSLF_IFFOUND|FSLF_SECUREONLY, &loc))
	{
		qbyte *buffer = NULL;
		vfsfile_t *file = FS_OpenReadLocation(path, &loc);
		if (file)
		{
			*size = loc.len;
			buffer = buf_get(buf_ctx, *size);
			if (buffer)
				VFS_READ(file, buffer, *size);
			VFS_CLOSE(file);
		}
		return buffer;
	}
	else
	{
		if (FS_FLocateFile(path, FSLF_IFFOUND, &loc))
			Con_Printf("Not loading %s because it comes from an untrusted source\n", path);
		return NULL;
	}
}
static int PDECL MP_PRFileSize (const char *path)
{
	flocation_t loc;
	if (FS_FLocateFile(path, FSLF_IFFOUND|FSLF_SECUREONLY, &loc))
		return loc.len;
	else
		return -1;
}

qboolean MP_Init (void)
{
	struct key_cursor_s *m = &key_customcursor[kc_menuqc];

	if (qrenderer == QR_NONE)
	{
		return false;
	}

	if (forceqmenu.value)
	{
		Con_DPrintf("menu.dat disabled\n");
		return false;
	}

	MP_SetupBuiltins();

	memset(&menuc_eval, 0, sizeof(menuc_eval));


	menuprogparms.progsversion = PROGSTRUCT_VERSION;
	menuprogparms.ReadFile = MP_PRReadFile;//char *(*ReadFile) (char *fname, void *buffer, int *len);
	menuprogparms.FileSize = MP_PRFileSize;//int (*FileSize) (char *fname);	//-1 if file does not exist
	menuprogparms.WriteFile = QC_WriteFile;//bool (*WriteFile) (char *name, void *data, int len);
	menuprogparms.Printf = PR_Printf;//Con_Printf;//void (*printf) (char *, ...);
	menuprogparms.DPrintf = PR_DPrintf;//Con_DPrintf;//void (*dprintf) (char *, ...);
	menuprogparms.Sys_Error = Sys_Error;
	menuprogparms.Abort = Menu_Abort;
	menuprogparms.CheckHeaderCrc = Menu_CheckHeaderCrc;
	menuprogparms.edictsize = sizeof(menuedict_t);

	menuprogparms.entspawn = NULL;//void (*entspawn) (struct edict_s *ent);	//ent has been spawned, but may not have all the extra variables (that may need to be set) set
	menuprogparms.entcanfree = NULL;//bool (*entcanfree) (struct edict_s *ent);	//return true to stop ent from being freed
	menuprogparms.stateop = NULL;//StateOp;//void (*stateop) (float var, func_t func);
	menuprogparms.cstateop = NULL;//CStateOp;
	menuprogparms.cwstateop = NULL;//CWStateOp;
	menuprogparms.thinktimeop = NULL;//ThinkTimeOp;
	menuprogparms.MapNamedBuiltin = PR_Menu_MapNamedBuiltin;
	menuprogparms.loadcompleate = NULL;//void (*loadcompleate) (int edictsize);	//notification to reset any pointers.

	menuprogparms.memalloc = PR_CB_Malloc;//void *(*memalloc) (int size);	//small string allocation	malloced and freed randomly
	menuprogparms.memfree = PR_CB_Free;//void (*memfree) (void * mem);


	menuprogparms.globalbuiltins = menu_builtins;//builtin_t *globalbuiltins;	//these are available to all progs
	menuprogparms.numglobalbuiltins = sizeof(menu_builtins) / sizeof(menu_builtins[0]);

	menuprogparms.autocompile = PR_COMPILEIGNORE;//PR_COMPILEEXISTANDCHANGED;//enum {PR_NOCOMPILE, PR_COMPILENEXIST, PR_COMPILECHANGED, PR_COMPILEALWAYS} autocompile;

	menuprogparms.gametime = &menutime;
#ifdef MULTITHREAD
	menuprogparms.usethreadedgc = pr_gc_threaded.ival;
	menuprogparms.gcwritewatch = pr_gc_writewatch.ival;
#endif

	menuprogparms.edicts = (struct edict_s **)&menu_edicts;
	menuprogparms.num_edicts = &num_menu_edicts;

	menuprogparms.useeditor = QCEditor;//void (*useeditor) (char *filename, int line, int nump, char **parms);
	menuprogparms.user = &menu_world;
	menu_world.keydestmask = kdm_menu;

	//default to free mouse+hidden cursor, to match dp's default setting, and because its generally the right thing for a menu.
	Q_strncpyz(m->name, "none", sizeof(m->name));
	m->hotspot[0] = 0;
	m->hotspot[1] = 0;
	m->scale = 1;
	m->dirty = true;

	menuqc.cursor = m;
	menuqc.drawmenu = NULL;		//menuqc sucks!
	menuqc.mousemove = MP_MouseMove;
	menuqc.keyevent = MP_KeyEvent;
	menuqc.joyaxis = MP_JoystickAxis;
	menuqc.release = MP_TryRelease;

	menutime = Sys_DoubleTime();
	if (!menu_world.progs)
	{
		vec3_t fwd,rht,up;
		int mprogs;
		Con_DPrintf("Initializing menu.dat\n");
		menu_world.Get_CModel = MP_GetCModel;
		menu_world.Get_FrameState = MP_Get_FrameState;

		if (!++mp_vmsequence) ++mp_vmsequence;
		menu_world.spawncount = mp_vmsequence;
		menu_world.progs = InitProgs(&menuprogparms);
		PR_Configure(menu_world.progs, PR_ReadBytesString(pr_menu_memsize.string), 16, pr_enable_profiling.ival);
		mprogs = PR_LoadProgs(menu_world.progs, "menu.dat");
		if (mprogs < 0) //no per-progs builtins.
		{
			//failed to load or something
//			CloseProgs(menu_world.progs);
//			menuprogs = NULL;
			return false;
		}
		if (setjmp(mp_abort))
		{
			Con_DPrintf("Failed to initialize menu.dat\n");
			inmenuprogs = false;
			return false;
		}
		inmenuprogs++;

		M_DeInit_Internal();

		PF_InitTempStrings(menu_world.progs);

		menu_world.g.self = (int*)PR_FindGlobal(menu_world.progs, "self", 0, NULL);
		menu_world.g.time = (float*)PR_FindGlobal(menu_world.progs, "time", 0, NULL);
		if (menu_world.g.time)
			*menu_world.g.time = Sys_DoubleTime();
		menu_world.g.frametime = (float*)PR_FindGlobal(menu_world.progs, "frametime", 0, NULL);

		menu_world.g.v_forward	= (float*)PR_FindGlobal(menu_world.progs, "v_forward",	0, NULL); if (!menu_world.g.v_forward)	menu_world.g.v_forward = fwd;
		menu_world.g.v_right	= (float*)PR_FindGlobal(menu_world.progs, "v_right",	0, NULL); if (!menu_world.g.v_right)	menu_world.g.v_right = rht;
		menu_world.g.v_up		= (float*)PR_FindGlobal(menu_world.progs, "v_up",		0, NULL); if (!menu_world.g.v_up)		menu_world.g.v_up = up;

		menu_world.g.drawfont = (float*)PR_FindGlobal(menu_world.progs, "drawfont", 0, NULL);
		menu_world.g.drawfontscale = (float*)PR_FindGlobal(menu_world.progs, "drawfontscale", 0, NULL);

		PR_ProgsAdded(menu_world.progs, mprogs, "menu.dat");

		//ensure that there's space for these fields in.
		//other fields will always be referenced/defined by the qc, or 0.
		PR_RegisterFieldVar(menu_world.progs, ev_string, "model", -1, -1);
		PR_RegisterFieldVar(menu_world.progs, ev_vector, "origin", -1, -1);
		PR_RegisterFieldVar(menu_world.progs, ev_float, "skinobject", -1, -1);

		menuentsize = PR_InitEnts(menu_world.progs, 8192);


		//'world' edict
//		EDICT_NUM_PB(menu_world.progs, 0)->readonly = true;
		EDICT_NUM_PB(menu_world.progs, 0)->ereftype = ER_ENTITY;


		mpfuncs.init = PR_FindFunction(menu_world.progs, "m_init", PR_ANY);
		mpfuncs.shutdown = PR_FindFunction(menu_world.progs, "m_shutdown", PR_ANY);
		{
			int args = 0;
			qbyte *argsizes = NULL;
			mpfuncs.draw = PR_FindFunction(menu_world.progs, "m_draw", PR_ANY);
			menu_world.progs->GetFunctionInfo(menu_world.progs, mpfuncs.draw, &args, &argsizes, NULL, NULL, 0);
			mpfuncs.fuckeddrawsizes = (args == 2 && argsizes[0] == 1 && argsizes[1] == 1);
		}
		mpfuncs.drawloading = PR_FindFunction(menu_world.progs, "m_drawloading", PR_ANY);
		mpfuncs.inputevent = PR_FindFunction(menu_world.progs, "Menu_InputEvent", PR_ANY);
		mpfuncs.keydown = PR_FindFunction(menu_world.progs, "m_keydown", PR_ANY);
		mpfuncs.keyup = PR_FindFunction(menu_world.progs, "m_keyup", PR_ANY);
		mpfuncs.toggle = PR_FindFunction(menu_world.progs, "m_toggle", PR_ANY);
		mpfuncs.consolecommand = PR_FindFunction(menu_world.progs, "m_consolecommand", PR_ANY);
		mpfuncs.gethostcachecategory = PR_FindFunction(menu_world.progs, "m_gethostcachecategory", PR_ANY);
		mpfuncs.rendererrestarted = PR_FindFunction(menu_world.progs, "Menu_RendererRestarted", PR_ANY);
		if (mpfuncs.init)
			PR_ExecuteProgram(menu_world.progs, mpfuncs.init);
		inmenuprogs--;

		EDICT_NUM_PB(menu_world.progs, 0)->readonly = true;

		Con_DPrintf("Initialized menu.dat\n");
		return true;
	}
	return false;
}

static void MP_GameCommand_f(void)
{
	void *pr_globals;
	func_t gamecommand;
	if (!menu_world.progs)
		return;
	gamecommand = PR_FindFunction(menu_world.progs, "GameCommand", PR_ANY);
	if (!gamecommand)
		return;

	if (setjmp(mp_abort))
		return;
	inmenuprogs++;
	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(menu_world.progs, Cmd_Args()));
	PR_ExecuteProgram (menu_world.progs, gamecommand);
	inmenuprogs--;
}

qboolean MP_ConsoleCommand(const char *cmdtext)
{
	void *pr_globals;
	if (!menu_world.progs)
		return false;
	if (!mpfuncs.consolecommand)
		return false;
	/*FTESurf Patch 667: A CONSOLE LINE FOR THIS VM IS THE PLAYER'S TO TYPE.  It
	  ran for anyone: stuffed text (RESTRICT_SERVER) and game code's localcmd
	  (RESTRICT_INSECURE) pass a registered command's restriction compare, and
	  cmd.c offers EVERY UNKNOWN WORD here whatever its level.  Our menu's test
	  commands feed it keys, clicks and focus.  HARDENING, NOT A WALL: a level is
	  kept by a bind (keys.c bindcmdlevel) and, since this patch, by an alias an
	  insecure level made or calls (cmd.c), and nobody has shown those are the
	  only roads.  What must not leak has its own gate (the paste prompt).  Both
	  callers have Cmd_ExecLevel set: a command's handler, and cmd.c's tail.*/
	if (Cmd_IsInsecure())
	{
		Con_DPrintf("menu: \"%s\" is not a server's or game code's to run\n", cmdtext);
		return false;
	}

	if (setjmp(mp_abort))
		return true;
	inmenuprogs++;
	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(menu_world.progs, cmdtext));
	PR_ExecuteProgram (menu_world.progs, mpfuncs.consolecommand);
	inmenuprogs--;
	return G_FLOAT(OFS_RETURN);
}


/*FTESurf Patch 1746: while the menu has the keys and asks for files (ui_dropfiles nonzero and a Menu_FileDropped
  function), a map, picture or zone file dropped on the window or picked with sys_openfiledialog is copied to
  dropped/<name> -- beside data/, where a server's CSQC cannot write -- and the menu is told on the next frame,
  instead of the engine running it. True when taken.*/
#define MP_DROP_MAX ((qofs_t)1<<30)
typedef struct {char path[MAX_QPATH]; char name[MAX_QPATH];} mp_dropped_t;
static void MP_FileDropped_Call(int iarg, void *data)
{
	mp_dropped_t *d = data;
	void *pr_globals;
	func_t f;
	if (!menu_world.progs || !(f = PR_FindFunction(menu_world.progs, "Menu_FileDropped", PR_ANY)))
		return;
	if (setjmp(mp_abort))
		return;
	inmenuprogs++;
	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(menu_world.progs, d->path));
	(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(menu_world.progs, d->name));
	PR_ExecuteProgram(menu_world.progs, f);
	inmenuprogs--;
}
qboolean MP_FileDropped(const char *fname, int nlen, vfsfile_t **file)
{
	cvar_t *want = Cvar_FindVar("ui_dropfiles");
	char path[MAX_OSPATH], base[64], ext[16];
	const char *b, *e;
	mp_dropped_t d;
	vfsfile_t *in, *out;
	qofs_t len, done = 0;
	char buf[65536];
	int got, i, n;

	if (!menu_world.progs || !want || !want->ival || !Key_Dest_Has(kdm_menu)	//a server can set the cvar, not open the menu
		|| !PR_FindFunction(menu_world.progs, "Menu_FileDropped", PR_ANY))
		return false;
	if (nlen <= 0 || nlen >= (int)sizeof(path))
		return false;
	memcpy(path, fname, nlen);
	path[nlen] = 0;
	for (b = e = path; *e; e++)
		if (*e == '/' || *e == '\\')
			b = e+1;
	COM_FileExtension(b, ext, sizeof(ext));
	Q_strlwr(ext);
	if (strcmp(ext, "bsp") && strcmp(ext, "png") && strcmp(ext, "jpg") && strcmp(ext, "jpeg") && strcmp(ext, "tga") && strcmp(ext, "json"))
		return false;	//not a kind the upload takes: the engine runs it as before
	//its name kept to what a map or picture name may be: letters, digits, _ - . (lowercase)
	for (i = n = 0; b[i] && n < (int)sizeof(base)-1; i++)
	{
		char c = b[i];
		if (c >= 'A' && c <= 'Z')
			c += 'a'-'A';
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
			base[n++] = c;
	}
	base[n] = 0;
	if (n < 5 || *base == '.')
		return false;
	in = *file;
	*file = NULL;
	if (!in)
		in = FS_OpenVFS(path, "rb", FS_SYSTEM);
	if (!in)
	{
		Con_Printf("dropped file: cannot read %s\n", path);
		return true;
	}
	len = VFS_GETLEN(in);
	if (len == qofs_ErrorValue() || len <= 0 || len > MP_DROP_MAX)
	{
		Con_Printf("dropped file: %s is empty or over 1 GiB\n", base);
		VFS_CLOSE(in);
		return true;
	}
	Q_snprintfz(d.path, sizeof(d.path), "dropped/%s", base);
	Q_strncpyz(d.name, base, sizeof(d.name));
	FS_CreatePath(d.path, FS_GAMEONLY);
	out = FS_OpenVFS(d.path, "wb", FS_GAMEONLY);
	if (!out)
	{
		Con_Printf("dropped file: cannot write %s\n", d.path);
		VFS_CLOSE(in);
		return true;
	}
	while (done < len && (got = VFS_READ(in, buf, sizeof(buf))) > 0)
	{
		if (VFS_WRITE(out, buf, got) != got)
			break;
		done += got;
	}
	VFS_CLOSE(out);
	VFS_CLOSE(in);
	if (done != len)
	{
		Con_Printf("dropped file: copying %s failed\n", base);
		FS_Remove(d.path, FS_GAMEONLY);
		return true;
	}
	Con_Printf("dropped file: %s -> %s (%u KiB)\n", base, d.path, (unsigned int)(len/1024));
	Cmd_AddTimer(0, MP_FileDropped_Call, 0, &d, sizeof(d));
	return true;
}

/*FTESurf Patch 1746: float(float kind) sys_openfiledialog -- the desktop's own file picker on its own thread; the
  file chosen arrives as a drop does (Menu_FileDropped). 0 when no picker exists here or one is already open.*/
static qboolean mp_dialog_open;
static void MP_FileDialogDone(void *ctx, void *data, size_t a, size_t b)
{	//to the menu or nowhere: the menu's own button must never run a file (Host_RunFile would)
	char *path = data;
	vfsfile_t *none = NULL;
	mp_dialog_open = false;
	if (path && *path && !MP_FileDropped(path, strlen(path), &none))
		Con_Printf("That file is not a map (.bsp), a picture (.png .jpg .tga) or a zone file (.json), or the window closed.\n");
	free(path);
}
#if defined(_WIN32) && !defined(FTE_SDL) && !defined(WINRT)
#include <commdlg.h>
extern HWND mainwindow;
static int MP_FileDialogThread(void *arg)
{
	static wchar_t file[1024];
	char utf8[MAX_OSPATH*3];
	OPENFILENAMEW ofn;
	HMODULE lib = LoadLibraryA("comdlg32.dll");
	BOOL (WINAPI *pGetOpenFileNameW)(LPOPENFILENAMEW) = lib?(void*)GetProcAddress(lib, "GetOpenFileNameW"):NULL;
	HMODULE ole = LoadLibraryA("ole32.dll");
	HRESULT (WINAPI *pCoInitializeEx)(LPVOID, DWORD) = ole?(void*)GetProcAddress(ole, "CoInitializeEx"):NULL;
	char *result = NULL;

	if (pCoInitializeEx)
		pCoInitializeEx(NULL, 0x2/*COINIT_APARTMENTTHREADED*/);
	file[0] = 0;
	memset(&ofn, 0, sizeof(ofn));
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = mainwindow;
	ofn.lpstrFilter = L"Maps, pictures and zones\0*.bsp;*.png;*.jpg;*.jpeg;*.tga;*.json\0All files\0*.*\0";
	ofn.lpstrFile = file;
	ofn.nMaxFile = countof(file);
	ofn.lpstrTitle = L"World of Surf: choose a file";
	ofn.Flags = OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST|OFN_NOCHANGEDIR|OFN_EXPLORER;
	if (pGetOpenFileNameW && pGetOpenFileNameW(&ofn)
		&& WideCharToMultiByte(CP_UTF8, 0, file, -1, utf8, sizeof(utf8), NULL, NULL) > 0)
		result = strdup(utf8);
	COM_AddWork(WG_MAIN, MP_FileDialogDone, NULL, result, 0, 0);
	return 0;
}
static qboolean MP_FileDialogAvailable(void) {return true;}
#elif defined(__linux__) && !defined(ANDROID) && !defined(FTE_TARGET_WEB)
#include <unistd.h>
static qboolean MP_InPath(const char *exe)
{
	const char *p = getenv("PATH"), *colon;
	char full[MAX_OSPATH];
	for (; p && *p; p = colon?colon+1:NULL)
	{
		colon = strchr(p, ':');
		Q_snprintfz(full, sizeof(full), "%.*s/%s", colon?(int)(colon-p):(int)strlen(p), p, exe);
		if (access(full, X_OK) == 0)
			return true;
		if (!colon)
			break;
	}
	return false;
}
static int MP_FileDialogThread(void *arg)
{	//fixed command lines only: nothing from QC or a cvar reaches the shell
	static const char *zenity = "zenity --file-selection --title='World of Surf: choose a file' "
		"--file-filter='Maps, pictures and zones | *.bsp *.BSP *.png *.PNG *.jpg *.JPG *.jpeg *.tga *.json' "
		"--file-filter='All files | *' 2>/dev/null";
	static const char *kdialog = "kdialog --title 'World of Surf: choose a file' --getopenfilename . "
		"'*.bsp *.BSP *.png *.PNG *.jpg *.JPG *.jpeg *.tga *.json' 2>/dev/null";
	char line[MAX_OSPATH*2];
	char *result = NULL;
	FILE *f = popen(MP_InPath("zenity")?zenity:kdialog, "r");
	if (f)
	{
		if (fgets(line, sizeof(line), f))
		{
			line[strcspn(line, "\r\n")] = 0;
			if (*line == '/')
				result = strdup(line);
		}
		pclose(f);
	}
	COM_AddWork(WG_MAIN, MP_FileDialogDone, NULL, result, 0, 0);
	return 0;
}
static qboolean MP_FileDialogAvailable(void) {return MP_InPath("zenity") || MP_InPath("kdialog");}
#else
static int MP_FileDialogThread(void *arg) {return 0;}
static qboolean MP_FileDialogAvailable(void) {return false;}
#endif
static void QCBUILTIN PF_m_sys_openfiledialog(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	void *thread;
	G_FLOAT(OFS_RETURN) = 0;
	if (mp_dialog_open || !MP_FileDialogAvailable())
		return;
	thread = Sys_CreateThread("filedialog", MP_FileDialogThread, NULL, THREADP_NORMAL, 0);
	if (!thread)
		return;
	Sys_DetachThread(thread);
	mp_dialog_open = true;
	G_FLOAT(OFS_RETURN) = 1;
}

#if defined(_WIN32) && !defined(WINRT)
#include <shellapi.h>
#endif
// P2670: only these public HTTPS destinations. Neither QC, console text nor a server
// supplies an address. The browser handles downloads; FTE never installs or executes them.
static void QCBUILTIN PF_m_sys_dlss_link(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *url;
	float which = G_FLOAT(OFS_PARM0);
	G_FLOAT(OFS_RETURN) = 0;
	if (which == 1)
		url = "https://github.com/ProtoAus/ftequakers/tree/main/tools/dlss";
	else if (which == 2)
#ifdef _WIN32
		url = "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll";
#else
		url = "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16";
#endif
	else if (which == 3)
		url = "https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z";
	else
		return;
	if (COM_CheckParm("-nobrowse"))
	{
		Con_Printf("sys_dlss_link: %s (-nobrowse: not opened)\n", url);
		G_FLOAT(OFS_RETURN) = 1;
		return;
	}
	if (!mp_dlss_release || !Key_Dest_Has(kdm_menu) || cls.demoplayback)
		return;
	mp_dlss_release = false;
#if defined(_WIN32) && !defined(WINRT)
	G_FLOAT(OFS_RETURN) = (INT_PTR)ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL) > 32;
#elif defined(__linux__) && !defined(ANDROID) && !defined(FTE_TARGET_WEB)
	if (MP_InPath("xdg-open"))
	{
		pid_t pid = fork();
		if (pid == 0)
		{
			execlp("xdg-open", "xdg-open", url, (char *)NULL);
			_exit(127);
		}
		G_FLOAT(OFS_RETURN) = pid > 0;
	}
#endif
	Con_Printf("sys_dlss_link: %s\n", url);
}

// P2703: float(float start) sys_fsr4_install: VK_FSR4_Install (vk_fsr.inc). It starts from a real click in the menu only.
static void QCBUILTIN PF_m_sys_fsr4_install(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#ifdef VKQUAKE
	qboolean start = G_FLOAT(OFS_PARM0) == 1 && mp_dlss_release && Key_Dest_Has(kdm_menu) && !cls.demoplayback;
	if (start)
		mp_dlss_release = false;
	G_FLOAT(OFS_RETURN) = qrenderer == QR_VULKAN ? VK_FSR4_Install(start) : 0;
#else
	G_FLOAT(OFS_RETURN) = 0;
#endif
}

void MP_CoreDump_f(void)
{
	if (Cmd_IsInsecure())
	{
		Con_TPrintf("Refusing to execute insecure %s\n", Cmd_Argv(0));
		return;
	}
	if (!menu_world.progs)
	{
		Con_Printf("Can't core dump, you need to be running the MenuQC progs first.");
		return;
	}

	{
		size_t size = 1024*1024*8;
		char *buffer = BZ_Malloc(size);
		menu_world.progs->save_ents(menu_world.progs, buffer, &size, size, 3);
		COM_WriteFile("menucore.txt", FS_GAMEONLY, buffer, size);
		BZ_Free(buffer);
	}
}

static void MP_Poke_f(void)
{
	if (Cmd_IsInsecure())
		Con_TPrintf("Refusing to execute insecure %s\n", Cmd_Argv(0));
	/*else if (!SV_MayCheat())
		Con_TPrintf ("Please set sv_cheats 1 and restart the map first.\n");*/
	else if (menu_world.progs && menu_world.progs->EvaluateDebugString)
		Con_TPrintf("Result: %s\n", menu_world.progs->EvaluateDebugString(menu_world.progs, Cmd_Args()));
	else
		Con_TPrintf ("not supported.\n");
}

static void MP_Breakpoint_f(void)
{
	int wasset;
	int isset;
	char *filename = Cmd_Argv(1);
	int line = atoi(Cmd_Argv(2));

	if (Cmd_IsInsecure())
	{
		Con_TPrintf("Refusing to execute insecure %s\n", Cmd_Argv(0));
		return;
	}
	if (!menu_world.progs)
	{
		Con_Printf("Menu not running\n");
		return;
	}
	wasset = menu_world.progs->ToggleBreak(menu_world.progs, filename, line, 3);
	isset = menu_world.progs->ToggleBreak(menu_world.progs, filename, line, 2);

	if (wasset == isset)
		Con_Printf("Breakpoint was not valid\n");
	else if (isset)
		Con_Printf("Breakpoint has been set\n");
	else
		Con_Printf("Breakpoint has been cleared\n");

	Cvar_Set(Cvar_FindVar("pr_debugger"), "1");
}
static void MP_Watchpoint_f(void)
{
	char *variable = Cmd_Argv(1);
	if (!*variable)
		variable = NULL;

	if (Cmd_IsInsecure())
	{
		Con_TPrintf("Refusing to execute insecure %s\n", Cmd_Argv(0));
		return;
	}
	if (!menu_world.progs)
	{
		Con_Printf("menuqc not running\n");
		return;
	}
	if (menu_world.progs->SetWatchPoint(menu_world.progs, variable, variable))
		Con_Printf("Watchpoint set\n");
	else
		Con_Printf("Watchpoint cleared\n");
}
static void MP_Profile_f(void)
{
	if (Cmd_IsInsecure())
	{
		Con_TPrintf("Refusing to execute insecure %s\n", Cmd_Argv(0));
		return;
	}
	if (menu_world.progs && menu_world.progs->DumpProfile)
		if (!menu_world.progs->DumpProfile(menu_world.progs, !atof(Cmd_Argv(1))))
			Con_Printf("Enabled menuqc Profiling.\n");
}

#ifdef WEBCLIENT	//FTESurf Patch 1670: read-only; tells the menu a Download may start during a local game (cl_parse.c)
static cvar_t cl_download_localgame = CVARFD("cl_download_localgame", "1", CVAR_NOSET|CVAR_NOSAVE, "Read-only: the menu's map downloads start during a local game too (from the web mirror).");
#endif
void MP_RegisterCvarsAndCmds(void)
{
	Cmd_AddCommand("coredump_menuqc", MP_CoreDump_f);
	Cmd_AddCommand("menu_cmd", MP_GameCommand_f);
	Cmd_AddCommand("breakpoint_menuqc", MP_Breakpoint_f);
	Cmd_AddCommand("watchpoint_menuqc", MP_Watchpoint_f);
#ifdef HAVE_LEGACY
	Cmd_AddCommand("loadfont", CL_LoadFont_f);
#endif

	Cmd_AddCommand("poke_menuqc", MP_Poke_f);
	Cmd_AddCommand("profile_menuqc", MP_Profile_f);


	Cvar_Register(&forceqmenu, MENUPROGSGROUP);
	Cvar_Register(&pr_menu_coreonerror, MENUPROGSGROUP);
	Cvar_Register(&pr_menu_memsize, MENUPROGSGROUP);
#ifdef WEBCLIENT
	Cvar_Register(&cl_download_localgame, MENUPROGSGROUP);
#endif
}

qboolean MP_UsingGamecodeLoadingScreen(void)
{
	return menu_world.progs && mpfuncs.drawloading;
}
qboolean MP_Executing(void)
{
	return inmenuprogs > 0;
}

int MP_GetServerCategory(int index)
{
	int category = 0;
	if (menu_world.progs && mpfuncs.gethostcachecategory)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		if (!setjmp(mp_abort))
		{
			inmenuprogs++;
			G_FLOAT(OFS_PARM0) = index;
			PR_ExecuteProgram(menu_world.progs, mpfuncs.gethostcachecategory);
			category = G_FLOAT(OFS_RETURN);
			inmenuprogs--;
		}
	}
	return category;
}

void MP_RendererRestarted(void)
{
	int i;
	if (!menu_world.progs)
		return;

	menu_world.worldmodel = cl.worldmodel;

	for (i = 0; i < MAX_CSMODELS; i++)
	{
		cl.model_csqcprecache[i] = NULL;
	}

	//FIXME: registered shaders

	//let the csqc know that its rendertargets got purged
	if (mpfuncs.rendererrestarted)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(menu_world.progs, rf->description));
		PR_ExecuteProgram(menu_world.progs, mpfuncs.rendererrestarted);
	}
	//in case it drew to any render targets.
	if (R2D_Flush)
		R2D_Flush();
	if (*r_refdef.rt_destcolour[0].texname)
	{
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
		BE_RenderToTextureUpdate2d(true);
	}
}

void MP_Draw(void)
{
	extern qboolean scr_drawloading;
	globalvars_t *pr_globals;
	if (!menu_world.progs)
		return;
	if (setjmp(mp_abort))
		return;

	menutime = Sys_DoubleTime();
	if (menu_world.g.time)
		*menu_world.g.time = menutime;
	if (menu_world.g.frametime)
		*menu_world.g.frametime = host_frametime;

	inmenuprogs++;
	PR_RunThreads(&menu_world);
	if (mp_paste_chars)
		MP_Paste_Flush();	/*Patch 667: a line that came late, or by the prompt's yes*/

	pr_globals = PR_globals(menu_world.progs, PR_CURRENT);

	if (scr_drawloading||scr_disabled_for_loading)
	{	//don't draw the menu if we're meant to be drawing a loading screen
		//the menu should provide a special function if it wants to draw custom loading screens. this is for compat with old/dp/lazy/crappy menus.
		if (mpfuncs.drawloading)
		{
			((float *)pr_globals)[OFS_PARM0+0] = vid.width;
			((float *)pr_globals)[OFS_PARM0+1] = vid.height;
			((float *)pr_globals)[OFS_PARM0+2] = 0;

			((float *)pr_globals)[OFS_PARM1] = scr_disabled_for_loading;
			Plug_NativeUI_Begin(menu_world.progs, 1);
			PR_ExecuteProgram(menu_world.progs, mpfuncs.drawloading);
			Plug_NativeUI_End(menu_world.progs);
		}
	}
	else if (mpfuncs.draw)
	{
		if (mpfuncs.fuckeddrawsizes)
		{	//pass useless sizes in two args if its a dp menu
			((float *)pr_globals)[OFS_PARM0] = vid.pixelwidth;
			((float *)pr_globals)[OFS_PARM0+1] = 0;	//make sure its set, just in case...
			((float *)pr_globals)[OFS_PARM0+2] = 0;
			((float *)pr_globals)[OFS_PARM1] = vid.pixelheight;
			((float *)pr_globals)[OFS_PARM1+1] = 0;
			((float *)pr_globals)[OFS_PARM1+2] = 0;
		}
		else
		{	//pass useful sizes in a 1-arg vector if its an fte menu.
			((float *)pr_globals)[OFS_PARM0+0] = vid.width;
			((float *)pr_globals)[OFS_PARM0+1] = vid.height;
			((float *)pr_globals)[OFS_PARM0+2] = 0;

			//make physical pixel counts available too, because we can.
			((float *)pr_globals)[OFS_PARM1+0] = vid.pixelwidth;
			((float *)pr_globals)[OFS_PARM1+1] = vid.pixelheight;
			((float *)pr_globals)[OFS_PARM1+2] = 0;
		}

		Plug_NativeUI_Begin(menu_world.progs, 1);
		PR_ExecuteProgram(menu_world.progs, mpfuncs.draw);
		Plug_NativeUI_End(menu_world.progs);
	}
	mp_dlss_release = false;
	inmenuprogs--;
}

qboolean MP_Toggle(int mode)
{
	if (!menu_world.progs)
		return false;
#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	if (!mode && !Key_Dest_Has(kdm_menu))
		return false;

	if (setjmp(mp_abort))
		return false;

	menutime = Sys_DoubleTime();
	if (menu_world.g.time)
		*menu_world.g.time = menutime;

	inmenuprogs++;
	if (mpfuncs.toggle)
	{
		void *pr_globals = PR_globals(menu_world.progs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = mode;
		PR_ExecuteProgram(menu_world.progs, mpfuncs.toggle);
	}
	if (R2D_Flush)
		R2D_Flush();
	inmenuprogs--;

	return true;
}
#endif
