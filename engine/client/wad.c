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
// wad.c

#include "quakedef.h"
#include "shader.h"

void *wadmutex;

//nettest Patch 120d: wadmutex is created by Image_InitCore and destroyed by nothing, but it is still
//possible to reach the wad code before it exists (or, historically, after Image_Shutdown NULLed it).
//Two of the ten lock sites in this file already open-coded `if (wadmutex)`; the other eight did not,
//and Sys_LockMutex(NULL) is an EnterCriticalSection(NULL) -- an instant access violation, which is
//what a client build run with -dedicated hit in W_GetTexture on every map load.  One idiom now, so a
//new call site cannot get it wrong.  No mutex simply means no contention worth serialising.
#define W_LockWads()   do { if (wadmutex) Sys_LockMutex(wadmutex);   } while(0)
#define W_UnlockWads() do { if (wadmutex) Sys_UnlockMutex(wadmutex); } while(0)

#ifndef PACKAGE_TEXWAD
void Wads_Flush (void){}
qboolean Wad_NextDownload (void){return true;}
void *W_GetLumpName (const char *name, size_t *size, qbyte *type) {return NULL;}
qbyte *W_GetTexture(const char *name, int *width, int *height, uploadfmt_t *format){return NULL;}
void W_LoadWadFile (char *filename){}
void W_Shutdown (void){}
void CL_Skygroup_f(void){}
#else

int			wad_numlumps;
lumpinfo_t	*wad_lumps;
qbyte		*wad_base;

static char wads[4096];

void SwapPic (qpic_t *pic);

/*
==================
W_CleanupName

Lowercases name and pads with spaces and a terminating 0 to the length of
lumpinfo_t->name.
Used so lumpname lookups can proceed rapidly by comparing 4 chars at a time
Space padding is so names can be printed nicely in tables.
Can safely be performed in place.
==================
*/
void W_CleanupName (const char *in, char *out)
{
	int		i;
	int		c;

	if (!strncmp(in, "textures/", 9))
		in += 9;
	
	for (i=0 ; i<16 ; i++ )
	{
		c = in[i];
		if (!c)
			break;
			
		if (c >= 'A' && c <= 'Z')
			c += ('a' - 'A');
		if (c == '*')	//not a valid filesystem char
			c = '#';
		out[i] = c;
	}
	
	for ( ; i< 16 ; i++ )
		out[i] = 0;
}


void W_Shutdown (void)
{
	if (wad_base)
		Z_Free(wad_base);
	wad_base = NULL;
}

/*
====================
W_LoadWadFile
====================
*/
void W_LoadWadFile (char *filename)
{
	lumpinfo_t		*lump_p;
	wadinfo_t		*header;
	unsigned		i;
	int				infotableofs;

	if (wad_base)
		Z_Free(wad_base);
	
	wad_base = COM_LoadFile (filename, 0, 0, NULL);
	if (!wad_base)
	{
		wad_numlumps = 0;
		Con_DPrintf ("W_LoadWadFile: couldn't load %s\n", filename);
		return;
	}

	header = (wadinfo_t *)wad_base;
	
	if (header->identification[0] != 'W'
	|| header->identification[1] != 'A'
	|| header->identification[2] != 'D'
	|| (header->identification[3] != '2' && header->identification[3] != '3'))
	{
		Con_Printf ("W_LoadWadFile: Wad file %s doesn't have WAD2 id\n",filename);
		wad_numlumps = 0;
		Z_Free(wad_base);
		wad_base = NULL;
		return;
	}
		
	wad_numlumps = LittleLong(header->numlumps);
	infotableofs = LittleLong(header->infotableofs);
	wad_lumps = (lumpinfo_t *)(wad_base + infotableofs);
	
	for (i=0, lump_p = wad_lumps ; i<wad_numlumps ; i++,lump_p++)
	{
		lump_p->filepos = LittleLong(lump_p->filepos);
		lump_p->size = LittleLong(lump_p->size);
		W_CleanupName (lump_p->name, lump_p->name);
		if (lump_p->type == TYP_QPIC)
			SwapPic ( (qpic_t *)(wad_base + lump_p->filepos));
	}
}

/*
=============
W_GetLumpName
=============
*/
void *W_GetLumpName (const char *name, size_t *size, qbyte *type)
{
	int		i;
	lumpinfo_t	*lump_p;
	char	clean[16];

	*type = 0;
	*size = 0;

	W_CleanupName (name, clean);

	for (lump_p=wad_lumps, i=0 ; i<wad_numlumps ; i++,lump_p++)
	{
		if (!strcmp(clean, lump_p->name))
		{
			*type = lump_p->type;
			*size = lump_p->disksize;
			return (void *)(wad_base+lump_p->filepos);
		}
	}
	return NULL;
}

/*
=============================================================================

automatic qbyte swapping

=============================================================================
*/

void SwapPic (qpic_t *pic)
{
	pic->width = LittleLong(pic->width);
	pic->height = LittleLong(pic->height);	
}















































// based on original code by LordHavoc

//FIXME: convert to linked list. is hunk possible?
//hash tables?
#define TEXWAD_MAXIMAGES 16384

typedef struct wadfile_s
{
	vfsfile_t *file;
	struct wadfile_s *next;
	char name[1];
} wadfile_t;

typedef struct
{
	char name[16];
	vfsfile_t *file;
	int position;
	int size;
} texwadlump_t;
static int numwadtextures;
static texwadlump_t texwadlump[TEXWAD_MAXIMAGES];

static wadfile_t *openwadfiles;

void Wads_Flush (void)
{
	wadfile_t *wf;
	W_LockWads();
	while(openwadfiles)
	{
		VFS_CLOSE(openwadfiles->file);

		wf = openwadfiles->next;
		Z_Free(openwadfiles);
		openwadfiles = wf;
	}

	numwadtextures=0;
	W_UnlockWads();
}
/*
====================
W_LoadTextureWadFile
====================
*/
void W_LoadTextureWadFile (char *filename, int complain)
{
	lumpinfo_t		*lumps, *lump_p;
	wadinfo_t		header;
	int				i, j;
	int				infotableofs;
	vfsfile_t		*file;
	int				numlumps;

	wadfile_t *wf = openwadfiles;
	while(wf)
	{
		if (!strcmp(wf->name, filename))	//already loaded
			return;

		wf = wf->next;
	}

	file = FS_OpenVFS(filename, "rb", FS_GAME);
	if (!file)
		file = FS_OpenVFS(va("textures/halflife/%s", filename), "rb", FS_GAME);
	if (!file)
	{
		if (complain)
			Con_Printf ("W_LoadTextureWadFile: couldn't find %s", filename);
		return;
	}

	if (VFS_READ(file, &header, sizeof(wadinfo_t)) != sizeof(wadinfo_t))
	{Con_Printf ("W_LoadTextureWadFile: unable to read wad header");return;}

	if (memcmp(header.identification, "WAD3", 4) && memcmp(header.identification, "WAD2", 4))
	{Con_Printf ("W_LoadTextureWadFile: Wad file %s doesn't have WAD3 id\n",filename);return;}

	numlumps = LittleLong(header.numlumps);
	if (numlumps < 1 || numlumps > TEXWAD_MAXIMAGES)
	{Con_Printf ("W_LoadTextureWadFile: invalid number of lumps (%i)\n", numlumps);return;}
	infotableofs = LittleLong(header.infotableofs);
	if (!VFS_SEEK(file, infotableofs))
	{Con_Printf ("W_LoadTextureWadFile: unable to seek to lump table");return;}
	if (!((lumps = Hunk_TempAlloc(sizeof(lumpinfo_t)*numlumps))))
	{Con_Printf ("W_LoadTextureWadFile: unable to allocate temporary memory for lump table");return;}

	if (VFS_READ(file, lumps, sizeof(lumpinfo_t)*numlumps) != (int)sizeof(lumpinfo_t) * numlumps)
	{Con_Printf ("W_LoadTextureWadFile: unable to read lump table");return;}

	for (i=0, lump_p = lumps ; i<numlumps ; i++,lump_p++)
	{
		W_CleanupName (lump_p->name, lump_p->name);
		for (j = 0;j < numwadtextures;j++)
		{
			if (!strcmp(lump_p->name, texwadlump[j].name)) // name match, replace old one
				break;
		}
		if (j >= TEXWAD_MAXIMAGES)
			break; // abort loading
		if (j == numwadtextures)
		{
			W_CleanupName (lump_p->name, texwadlump[j].name);
			texwadlump[j].file = file;
			texwadlump[j].position = LittleLong(lump_p->filepos);
			texwadlump[j].size = LittleLong(lump_p->disksize);
			numwadtextures++;
		}
	}	
	// leaves the file open

	wf = BZ_Malloc(sizeof(*wf) + strlen(filename));
	strcpy(wf->name, filename);
	wf->file = file;
	wf->next = openwadfiles;
	openwadfiles = wf;
}

/*
void W_ApplyGamma (qbyte *data, int len, int skipalpha)
{
	int		i, inf;
	qbyte gammatable[256];
	
	if (v_gamma.value == 1.0)
	{
		for (i=0 ; i<256 ; i++)
			gammatable[i] = i;		
	}
	else
	{
		for (i=0 ; i<256 ; i++)
		{
			inf = 255 * pow ( (i+0.5)/255.5 , v_gamma.value ) + 0.5;
			if (inf < 0)
				inf = 0;
			if (inf > 255)
				inf = 255;
			gammatable[i] = inf;
		}
	}
}
*/
qbyte *W_ConvertWAD3Texture(miptex_t *tex, size_t lumpsize, int *width, int *height, uploadfmt_t *format, qboolean asdecal)	//returns rgba
{
	qbyte *in, *data, *out, *pal;
	int d, p;

	int alpha = 0;

	if (tex->name[0] == '{')
		alpha = 1;

	if (tex->width > 0x10000 || tex->height > 0x10000)
		return NULL;

	//use malloc here if you want, but you'll have to free it again... NUR!
	data = out = BZ_Malloc(tex->width * tex->height * 4);

	if (!data)
		return NULL;

	in = (qbyte *)tex + tex->offsets[0];

	*width = tex->width;
	*height = tex->height;

	//halflife wads have palettes embedded in them. but make sure everything else is packed because some quake wads are weird.
	if (tex->offsets[0] == sizeof(*tex) &&
		tex->offsets[1] == tex->offsets[0] + (tex->width)*(tex->height) &&
		tex->offsets[2] == tex->offsets[1] + (tex->width>>1)*(tex->height>>1) && 
		tex->offsets[3] == tex->offsets[2] + (tex->width>>2)*(tex->height>>2) && 
		((lumpsize+3)&~3) >= ((tex->offsets[3] + (tex->width>>3)*(tex->height>>3) + 2 + 768+3)&~3))
	{
		short fl = *(short*)((qbyte *)tex + tex->offsets[3] + (tex->width>>3)*(tex->height>>3));
		if (fl == 256)
			pal = (qbyte *)tex + tex->offsets[3] + (tex->width>>3)*(tex->height>>3) + 2;
		else
			pal = host_basepal;
	}
	else
		pal = host_basepal;

	/* handle decals type textures -eukara

	   ONLY when the caller actually asked for a decal.  These two lines used to run for every '{'
	   texture, which is wrong: in GoldSrc a '{' texture is MASKED (palette index 255 transparent,
	   palette RGB kept) unless it is being loaded AS A DECAL -- xash3d-fwgs gates the identical
	   gradient reading on IL_LOAD_DECAL in Image_LoadMIP.  Ungated, any '{' texture whose palette
	   entry 255 was not exactly (0,0,255) got its RGB replaced by that palette entry and its alpha
	   replaced by 255-pal[index], and the '{' shader is an ALPHA TEST (gl_shader.c, MASK=0.666), so
	   the whole surface was then discarded.

	   Real case: pizza_ya_san1 paints zebra crossings with "{stripeh" out of decals.wad -- near-white
	   road paint, 0 of 4096 texels using index 255, pal[255] = (141,15,2).  It decoded to dark red at
	   alpha 24..58, every texel below the 170 threshold, so all 418 worldspawn faces using it turned
	   fully invisible and the sky showed through.  This is not map-specific: across 98 HL/CS/Sven wads
	   727 of 1190 '{' textures took this path, including fences, vines and glass whose keyed background
	   is (0,0,252) or (0,255,0) rather than exactly blue. */
	if (asdecal)
	{
		if (alpha == 1 && (pal[765] == 255 && pal[766] == 255 && pal[767] == 255))
			alpha = 3;
		if (alpha == 1 && !(pal[765] == 0 && pal[766] == 0 && pal[767] == 255))
			alpha = 2;
	}

	if (tex->offsets[0] + tex->width * tex->height > lumpsize)
	{	//fucked texture.
		for (d = 0;d < tex->width * tex->height;d++)	
		{
			out[0] = 0;
			out[1] = 255;
			out[2] = 0;
			out[3] = 255;
			out += 4;
		}
	}
	else for (d = 0;d < tex->width * tex->height;d++)
	{
		p = *in++;
		if (alpha == 1 && p == 255) {
			//nettest: keep the KEY COLOUR and zero only the alpha.
			//
			//r_goldsrc_worldmask (gl_model.c:1625) draws a '{' texture that no brush entity
			//uses as an OPAQUE world texture, matching GoldSrc, where masking needs an entity
			//with Render Mode Solid.  Its shader therefore has no discard at all, so whatever
			//sits in RGB here is what gets drawn.  That half of the patch only ever worked for
			//textures EMBEDDED in the bsp, where gl_model.c:1758 rewrites TF_MIP4_8PAL24_T255
			//to TF_MIP4_8PAL24 and index 255 comes back as its palette entry.  A wad-resident
			//texture never has srcdata, so it takes this decoder instead - and this line used
			//to zero the RGB too, painting every keyed-out texel OPAQUE BLACK.  That is not a
			//corner: pizza_ya_san1 has 191 miptex and 0 of them carry embedded pixels, which
			//is normal for GoldSrc maps.  gl_model.c:1749 predicts this failure in as many
			//words; it just could not reach this decoder to prevent it.
			//
			//Alpha-tested callers are unaffected - alpha is still 0, so the texel is still
			//discarded.  The RGB they now carry is the key colour rather than black, which is
			//also what GoldSrc bleeds when it filters these, so masked fences keep their own
			//keyed colour at distance instead of darkening toward black.
			p *= 3;
			out[0] = pal[p];
			out[1] = pal[p+1];
			out[2] = pal[p+2];
			out[3] = 0;
		} else if (alpha == 2) {
			p *= 3;
			/* this will be a blended decal -eukara */
			out[0] = pal[765];
			out[1] = pal[766];
			out[2] = pal[767];
			out[3] = 255 - pal[p];
		} else if (alpha == 3) {
			p *= 3;
			/* this is used for glass and so on -eukara */
			out[0] = 255;
			out[1] = 255;
			out[2] = 255;
			out[3] = pal[p];
		} else {
			p *= 3;
			/* non transparent -eukara */
			out[0] = pal[p];
			out[1] = pal[p+1];
			out[2] = pal[p+2];
			out[3] = 255;
		}
		out += 4;
	}
	*format = alpha?PTI_RGBA8:PTI_RGBX8;
	//Deliberately NOT running Image_BleedTransparentRGB over this: the keyed-out texels now
	//hold the key colour, which the r_goldsrc_worldmask path needs to draw literally.  The
	//studio-model decoder has no such consumer and does bleed - see image.c.

	//r_texdiag: report what this lump actually DECODED to, which is the one thing that
	//separates "the wad decode is wrong" from "the decode is fine and something downstream
	//is darkening it".  Reported as the mean of the texels that survive the '{' shader's
	//alpha test (MASK 0.666 -> alpha >= 170), because those are the only ones ever drawn.
	if (r_texdiag.ival)
	{
		int px, keyed = 0, lit = 0;
		double sr = 0, sg = 0, sb = 0;
		for (px = 0; px < tex->width * tex->height; px++)
		{
			qbyte *t = data + px*4;
			if (t[3] < 170)
				{ keyed++; continue; }
			lit++;
			sr += t[0]; sg += t[1]; sb += t[2];
		}
		Con_Printf("[texdiag]   %-16s decode=%s keyed=%.1f%% visible=%d mean RGB(%.0f,%.0f,%.0f) luma %.1f\n",
			tex->name,
			(alpha==0)?"opaque":(alpha==1)?"masked":(alpha==2)?"decal":"glass",
			100.0*keyed/(double)max(1, tex->width*tex->height), lit,
			lit?sr/lit:0, lit?sg/lit:0, lit?sb/lit:0,
			lit?(0.299*sr + 0.587*sg + 0.114*sb)/lit:0);
	}

	if (!vid_hardwaregamma.value)
		BoostGamma(data, tex->width, tex->height, *format);
	return data;
}

//FTESurf Patch 1660: a GoldSrc map's texture whose WAD is not on this PC (Half-Life or Counter-Strike not
//installed) draws in the average colour tools/wadcolours.py measured for that name, as scripts/matcolours.txt
//does for Source materials. Only while the world is a BSP 30.
typedef struct {char name[16]; qbyte rgb[3];} wadcolour_t;
static qboolean wad_hlmap;
static wadcolour_t *wadcolours;
static int numwadcolours;
static qboolean wadcolours_loaded;
static int QDECL W_ColourCmp(const void *a, const void *b)
{
	return strncmp(((const wadcolour_t*)a)->name, ((const wadcolour_t*)b)->name, 16);
}
static void W_LoadColours(void)
{
	char *file = NULL, *line, *nl, *sp;
	size_t size = 0;
	int i, max;
	unsigned int rgb;
	vfsfile_t *f;

	wadcolours_loaded = true;
	for (i = 0; i < 2 && !file; i++)
	{	//the menu's copy (gamedir loose files only, as the map tables), then the shipped one
		if (!i)
		{
			f = FS_OpenTableVFS("data/wadcolours.net.txt", false);
			if (f)
			{
				size = VFS_GETLEN(f);
				file = (size > 0 && size < 4*1024*1024) ? BZ_Malloc(size + 1) : NULL;
				if (file && VFS_READ(f, file, size) != (int)size)
				{
					BZ_Free(file);
					file = NULL;
				}
				if (file)
					file[size] = 0;
				VFS_CLOSE(f);
			}
		}
		else
			file = FS_LoadMallocFile("scripts/wadcolours.txt", &size);
		if (file && (size < 21 || strncmp(file, "FTESURF-WADCOLOURS 1", 20)))
		{
			BZ_Free(file);
			file = NULL;
		}
	}
	if (!file)
		return;
	for (max = 0, line = file; (line = strchr(line, '\n')); line++)
		max++;
	wadcolours = Z_Malloc(sizeof(*wadcolours) * (max + 1));
	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		sp = strchr(line, ' ');
		if (*line == '#' || !sp || sp == line || sp - line > 15 || strlen(sp + 1) < 6 || numwadcolours >= max)
			continue;	//the header, a comment, or not a row
		if (sscanf(sp + 1, "%6x", &rgb) != 1)
			continue;
		memcpy(wadcolours[numwadcolours].name, line, sp - line);	//Z_Malloc zeroed the rest
		wadcolours[numwadcolours].rgb[0] = (rgb >> 16) & 0xff;
		wadcolours[numwadcolours].rgb[1] = (rgb >> 8) & 0xff;
		wadcolours[numwadcolours].rgb[2] = rgb & 0xff;
		numwadcolours++;
	}
	BZ_Free(file);
	qsort(wadcolours, numwadcolours, sizeof(*wadcolours), W_ColourCmp);
}
static qbyte *W_ColourTexture(const char *texname, int *width, int *height, uploadfmt_t *format)
{
	wadcolour_t key, *c;
	qbyte *data;
	int i;

	W_LockWads();
	if (!wadcolours_loaded)
		W_LoadColours();
	W_UnlockWads();
	if (!numwadcolours)
		return NULL;
	memset(&key, 0, sizeof(key));
	Q_strncpyz(key.name, texname, sizeof(key.name));
	c = bsearch(&key, wadcolours, numwadcolours, sizeof(*wadcolours), W_ColourCmp);
	if (!c)
		return NULL;
	Con_DPrintf("wad: %s is not in any WAD here, flat colour %02x%02x%02x\n", texname, c->rgb[0], c->rgb[1], c->rgb[2]);
	*width = *height = 16;
	*format = PTI_RGBA8;
	data = BZ_Malloc(16 * 16 * 4);
	for (i = 0; i < 16 * 16; i++)
	{
		data[i*4+0] = c->rgb[0];
		data[i*4+1] = c->rgb[1];
		data[i*4+2] = c->rgb[2];
		data[i*4+3] = 255;
	}
	return data;
}
qbyte *W_GetTexture(const char *name, int *width, int *height, uploadfmt_t *format)//returns rgba
{
	char texname[17];
	int i, j;
	vfsfile_t *file;
	miptex_t *tex;
	qbyte *data;
	qboolean asdecal = false;

	//A '{' wad lump means two different things depending on why it is wanted, and the name alone cannot
	//say which: a BSP face texture must decode MASKED, a decal must decode with the GoldSrc colour+ramp
	//convention.  The engine has no decal loader of its own (this is CSQC's job), so the request opts in
	//by prefix: ask for "waddecal/{TARGET" to get decal semantics, "{TARGET" to get masked.  Masked is
	//the default because that is what every BSP face wants and BSP faces are the overwhelming majority.
	//Checked before the "wad/" test below and distinct from it ("wadd" != "wad/").
	if (!strncmp(name, "waddecal/", 9))
	{
		asdecal = true;
		name += 9;
	}

	if (!strncmp(name, "gfx/", 4) || !strncmp(name, "wad/", 4))
	{
		qpic_t *p;
		size_t lumpsize;
		qbyte lumptype;
		p = W_GetLumpName(name+4, &lumpsize, &lumptype);
		if (p)
		{
			if (/*lumptype == TYP_MIPTEX && */!strcmp(name+4, "conchars") && (lumpsize==128*128
#ifdef HAVE_LEGACY
							|| (lumptype == TYP_QPIC&&lumpsize==8+128*128)
#endif
							))
			{	//conchars has no header.
				qbyte *lump = (qbyte*)p;
				extern cvar_t con_ocranaleds;

				if (lumpsize==8+128*128)
					Con_Printf(CON_WARNING"WARNING: gfx.wad conchars lump has incorrect lump size.\n");

				if (con_ocranaleds.ival)
				{
					if (con_ocranaleds.ival != 2 || CalcHashInt(&hash_crc16, lump, 128*128) == 798)
						AddOcranaLEDsIndexed (lump, 128, 128);
				}

				*width = 128;
				*height = 128;
				*format = PTI_RGBA8;

				data = BZ_Malloc(128 * 128 * 4);
				for (i = 0; i < 128 * 128; i++)
				{
					qbyte b = lump[i];
					if (b == 0)
						((unsigned int*)data)[i] = 0;
					else
						((unsigned int*)data)[i] = d_8to24rgbtable[lump[i]] | 0xff000000;
				}

				return data;
			}
			else if (lumptype == TYP_QPIC && lumpsize == 8+p->width*p->height)
			{
				qboolean alpha = false;
				qbyte pal;
				*width = p->width;
				*height = p->height;

				data = BZ_Malloc(p->width * p->height * 4);
				for (i = 0; i < p->width * p->height; i++)
				{
					pal = p->data[i];
					((unsigned int*)data)[i] = d_8to24rgbtable[pal];
					if (pal == 0xff)
						alpha = true;
				}
				*format = alpha?PTI_RGBA8:PTI_RGBX8;
				return data;
			}
			else if (lumptype == TYP_QPIC && lumpsize == 8+p->width*p->height+4+768)
			{	//halflife, 24bit palette at end
				qbyte *pal = p->data+p->width*p->height+4;
				*width = p->width;
				*height = p->height;
				*format = PTI_RGBA8;

				data = BZ_Malloc(p->width * p->height * 4);
				for (i = 0; i < p->width * p->height; i++)
				{
					qbyte *rgb = pal + p->data[i]*3;
					data[i*4+0] = rgb[0];
					data[i*4+1] = rgb[1];
					data[i*4+2] = rgb[2];
					data[i*4+3] = ((p->data[i]==255)?0:255);
				}
				return data;
			}
			else if (lumptype == TYP_HLFONT)
				; //FIXME... gah
#ifdef IMAGEFMT_PVR
			else if (lumptype == TYP_PVRTEX)
			{	//hldc, pvr texture
				return ReadPVRFile((qbyte*)p, lumpsize, width, height, format, true);
			}
#endif
			else
				Con_Printf("W_GetTexture: unknown lump type\n");
		}
	}

	texname[16] = 0;
	W_CleanupName (name, texname);
	W_LockWads();
	for (i = 0;i < numwadtextures;i++)
	{
		if (!strcmp(texname, texwadlump[i].name)) // found it
		{
			file = texwadlump[i].file;

			if (VFS_SEEK(file, texwadlump[i].position))
			{
				tex = BZ_Malloc(texwadlump[i].size);	//temp buffer for disk info (was hunk_tempalloc, but that wiped loading maps and the like
				if (tex && VFS_READ(file, tex, texwadlump[i].size) == texwadlump[i].size)
				{
					W_UnlockWads();

#ifdef IMAGEFMT_PVR
					//hldc, pvr texture
					if (!memcmp((qbyte*)tex, "GBIX", 4) || !memcmp((qbyte*)tex, "PVRT", 4))
					{
						data = ReadPVRFile((qbyte*)tex, texwadlump[i].size, width, height, format, true);
						BZ_Free(tex);
						return data;
					}
#endif

					tex->width = LittleLong(tex->width);
					tex->height = LittleLong(tex->height);
					for (j = 0;j < MIPLEVELS;j++)
						tex->offsets[j] = LittleLong(tex->offsets[j]);

					data = W_ConvertWAD3Texture(tex, texwadlump[i].size, width, height, format, asdecal);
					BZ_Free(tex);
					return data;
				}
			}
			Con_Printf("W_GetTexture: corrupt WAD3 file\n");
			break;
		}
	}	
	W_UnlockWads();
	if (wad_hlmap && !asdecal)
		return W_ColourTexture(texname, width, height, format);	//P1660
	return NULL;
}

miptex_t *W_GetMipTex(const char *name)
{
	char texname[17];
	int i, j;
	vfsfile_t *file;
	miptex_t *tex;

	texname[16] = 0;
	W_CleanupName (name, texname);
	W_LockWads();
	for (i = 0;i < numwadtextures;i++)
	{
		if (!strcmp(texname, texwadlump[i].name)) // found it
		{
			file = texwadlump[i].file;
			if (VFS_SEEK(file, texwadlump[i].position))
			{
				tex = BZ_Malloc(texwadlump[i].size);	//temp buffer for disk info (was hunk_tempalloc, but that wiped loading maps and the like
				if (tex && VFS_READ(file, tex, texwadlump[i].size) == texwadlump[i].size)
				{
					W_UnlockWads();
					tex->width = LittleLong(tex->width);
					tex->height = LittleLong(tex->height);
					for (j = 0;j < MIPLEVELS;j++)
						tex->offsets[j] = LittleLong(tex->offsets[j]);
					return tex;
				}
			}
			Con_Printf("W_GetTexture: corrupt WAD3 file\n");
			break;
		}
	}	
	W_UnlockWads();
	return NULL;
}

void WAD_ImageList_f(void)
{
	wadfile_t *wad;
	int i;
	char *match = Cmd_Argv(1);
	W_LockWads();
	for (i = 0;i < numwadtextures;i++)
	{
		if (*match && !wildcmp(match, texwadlump[i].name))
			continue;
		for (wad = openwadfiles; wad; wad = wad->next)
			if (wad->file == texwadlump[i].file)
				break;
		Con_Printf("^[\\img\\%s\\s\\%i\\tip\\From inside %s^] %s\n", texwadlump[i].name, 64, wad?wad->name:"<unknown>", texwadlump[i].name);
	}
	W_UnlockWads();
}

typedef struct mapgroup_s {
	char *mapname;
	char *skyname;
	struct mapgroup_s *next;
} mapskys_t;
static mapskys_t *mapskies;
void CL_Skygroup_f(void)
{
	mapskys_t **link;
	mapskys_t *ms;
	char *skyname;
	char *mapname;
	int i;
	int remove;

	skyname = Cmd_Argv(1);

	if (!*skyname)
	{
		skyname = NULL;
		for (ms = mapskies; ms; ms = ms->next)
		{
			if (!skyname || strcmp(skyname, ms->skyname))
			{
				Con_Printf("%s%s:", skyname?"\n":"", ms->skyname);
				skyname=ms->skyname;
			}
			Con_Printf(" %s", ms->mapname);
		}
		if (skyname)
			Con_Printf("\n");
		else
			Con_Printf("No skygroups defined\n");
		return;
	}

	if (!strcmp(skyname, "clear") && Cmd_Argc() == 2)
	{
		while (mapskies)
		{
			ms = mapskies->next;
			Z_Free(mapskies);
			mapskies = ms;
		}
		return;
	}

	if (*skyname == '-')
	{
		skyname++;
		for (link = &mapskies; *link; )
		{
			if (!strcmp((*link)->mapname, skyname) || !strcmp((*link)->skyname, skyname))
			{
				ms = *link;
				*link = ms->next;
				Z_Free(ms);
			}
			else
				link = &(*link)->next;
		}
		return;
	}

	for (i = 2; i < Cmd_Argc(); i++)
	{
		mapname = Cmd_Argv(i);

		remove = *mapname == '-';
		mapname += remove;

		for (link = &mapskies; *link; link = &(*link)->next)
		{
			if (!strcmp((*link)->mapname, mapname))
			{
				ms = *link;
				*link = ms->next;
				Z_Free(ms);
				break;
			}
		}
		if (remove)
			continue;

		ms = Z_Malloc(sizeof(*ms) + strlen(mapname) + strlen(skyname) + 2);

		ms->mapname = (char*)(ms+1);
		ms->skyname = ms->mapname + strlen(mapname)+1;
		ms->next = mapskies;

		strcpy(ms->mapname, mapname);
		strcpy(ms->skyname, skyname);

		mapskies = ms;
	}
}

//textures/fred.wad is the DP standard - I wanna go for that one.
//textures/halfline/fred.wad is what fuhquake can use (yuck). 
//fred.wad is what half-life supports.

//we only try one download, for textures/fred.wad
//but we will load wads from the other two paths if we have them locally.
qboolean Wad_NextDownload (void)
{
	char wadname[4096+9]="textures/";
	int i, j, k;
	model_t *wmodel = cl.worldmodel;
	if (wmodel && (wmodel->fromgame == fg_halflife || wmodel->type == mod_heightmap) && *wads)	//now go about checking the wads
	{
		j = 0;
		wads[4095] = '\0';
		for (i = 0;i < 4095;i++)
			if (wads[i] != ';' && wads[i] != '\\' && wads[i] != '/' && wads[i] != ':')
				break;
		if (wads[i])
		{
			j=i;
			for (;i < 4095;i++)
			{
				// ignore path...
				if (wads[i] == '\\' || wads[i] == '/' || wads[i] == ':')
					j = i+1;
				else if (wads[i] == ';' || wads[i] == 0)
				{
					k = wads[i];
					wads[i] = 0;
					strcpy(wadname+9, &wads[j]);
					if (wadname[9])
					{
						if (!COM_FCheckExists(wadname+9))	//wad is in root dir, so we don't need to try textures.
							CL_CheckOrEnqueDownloadFile(wadname, wadname, DLLF_REQUIRED);	//don't skip this one, or the world is white.
					}
					wads[i] = k;
					
					j = i+1;
					if (!k)
						break;
				}
			}
		}
	}
	//nettest: bias wad LOADING to the game the map actually came from.
	//
	//Wads are located by BARE FILENAME through the normal searchpath, so a Sven Co-op map asking
	//for "halflife.wad" was getting Half-Life's copy: svencoop sits below valve/cstrike in the
	//searchpath (fs_addons.txt order, and fs_load addons mount in file order at the tail).  Sven
	//ships its own halflife.wad / xeno.wad / liquids.wad / decals.wad with the SAME texture names
	//at the SAME dimensions but re-encoded pixel data -- measured: 3116/3116 shared lumps differ
	//in halflife.wad alone -- so every wad texture drew as Half-Life's rendition.  Right slot,
	//wrong pixels, which reads in-game as "some textures are subtly wrong".  cs_bdog.wad was the
	//blatant case: CS 1.6's copy holds 132 textures, Sven's holds 25 unrelated ones.
	//
	//This reuses the hint the worldmodel load already relies on (the "*mappref" serverinfo key,
	//set by SV_SpawnServer from a `map "@<spec>/<name>"` qualifier).  That window is opened and
	//closed around Mod_ForName in the MODELLIST stage; wads load here, in the later "wads"
	//precache stage, so they were never covered by it.
	//
	//Safe by construction: FS_FLocateFile treats the hint as a PREFERENCE, not a filter -- the
	//preferred-searchpath pass runs first and, on a miss, leaves found==FF_NOTFOUND so the normal
	//priority search still runs.  A wad the hinted game does not ship (fonts.wad, which only
	//Half-Life has) therefore still resolves exactly as before.  Cleared before returning so the
	//hint can never leak into the model/sound/texture loads that follow.
	{
		const char *mappref = InfoBuf_ValueForKey(&cl.serverinfo, "*mappref");
		if (mappref && *mappref)
			FS_SetPreferHint(mappref);
	}
	Wads_Flush();
	if (*wads)	//now go about loading the wads, we are now safe from tempallocs
	{
		j = 0;
		wads[4095] = '\0';
		for (i = 0;i < 4095;i++)
			if (wads[i] != ';' && wads[i] != '\\' && wads[i] != '/' && wads[i] != ':')
				break;
		if (wads[i])
		{
			j=i;
			for (;i < 4095;i++)
			{
				// ignore path...
				if (wads[i] == '\\' || wads[i] == '/' || wads[i] == ':')
					j = i+1;
				else if (wads[i] == ';' || wads[i] == 0)
				{
					k = wads[i];
					wads[i] = 0;
					Q_strncpyz(wadname+9, &wads[j], sizeof(wadname)-9);
					if (wadname[9])
					{
						if (COM_FCheckExists(wadname+9))
							W_LoadTextureWadFile (wadname+9, false);
						else
							W_LoadTextureWadFile (wadname, false);
					}
					j = i+1;
					if (!k)
						break;
				}
			}
		}
	}
	FS_ClearPreferHint();	//nettest: stop biasing -- everything after this is generic content
	return true;
}
#endif

/*FTESurf P1973: a map's fog key is a list of numbers. Each one is read here and only
  numbers go to the fog command, queued as before; the key's own text never does.
  The fog command reads six at most, so later numbers are dropped. A key with
  anything else in it (or a number past +-1e6, inf or nan) is ignored.*/
static void Mod_QueueMapFog(const char *command, const char *text)
{
	char out[256], num[64], *end;
	int count = 0;
	size_t len;
	double v;

	Q_strncpyz(out, command, sizeof(out));
	for (;;)
	{
		while (*text == ' ' || *text == '\t')
			text++;
		if (!*text)
			break;
		len = strcspn(text, " \t");
		if (len >= sizeof(num))
			break;
		memcpy(num, text, len);
		num[len] = 0;
		text += len;
		v = strtod(num, &end);
		if (end == num || *end || !(v >= -1e6 && v <= 1e6))
			break;
		if (count++ < 6)
			Q_strncatz(out, va(" %.17g", v), sizeof(out));
	}
	if (*text)
		Con_Printf(CON_WARNING "ignoring the map's %s key: it is not a list of numbers\n", command);
	else if (count)
	{
		Cbuf_AddText(out, RESTRICT_INSECURE);
		Cbuf_AddText("\n", RESTRICT_INSECURE);
	}
}

/*FTESurf P1976: the only settings a map may change: how sky fog and the liquids draw (what its
  skyfog/wateralpha/.. keys set), each from one number, kept in range. Cvar_LockFromServer keeps
  the player's own value, which a saved config writes and CL_ClearState puts back, so none of
  these may carry CVAR_NOSET, a latch or a cheat flag (Cvar_Set could not restore them).*/
static const struct
{
	const char *name;
	float min, max;
	qboolean integer;
} mod_mapcvars[] =
{
	{"r_skyfog", 0, 1},
	{"r_wateralpha", 0, 1}, {"r_slimealpha", 0, 1}, {"r_lavaalpha", 0, 1}, {"r_telealpha", 0, 1},
	{"r_waterstyle", 0, 3, true}, {"r_slimestyle", 0, 3, true}, {"r_lavastyle", 0, 3, true}, {"r_telestyle", 0, 3, true},
};
#define MAPCVAR_REFUSE (CVAR_NOSET|CVAR_NOTFROMSERVER|CVAR_CHEAT|CVAR_SEMICHEAT|CVAR_MAPLATCH|CVAR_VIDEOLATCH|CVAR_RENDERERLATCH|CVAR_RULESETLATCH|CVAR_USERINFO|CVAR_SERVERINFO)
static void Mod_SetMapCvar(const char *name, const char *text)
{
	cvar_t *var;
	char *end;
	double v;
	size_t i;

	for (i = 0; i < countof(mod_mapcvars); i++)
		if (!Q_strcasecmp(name, mod_mapcvars[i].name))
			break;
	var = (i < countof(mod_mapcvars))?Cvar_FindVar(mod_mapcvars[i].name):NULL;
	if (!var || (var->flags & MAPCVAR_REFUSE))
	{
		Con_DPrintf("ignoring the map's setting for %s: maps may not change it\n", name);
		return;
	}
	v = strtod(text, &end);
	while (*end == ' ' || *end == '\t')
		end++;
	if (end == text || *end || !(v >= -1e6 && v <= 1e6))
	{
		Con_DPrintf("ignoring the map's setting for %s: it is not a number\n", name);
		return;
	}
	v = bound(mod_mapcvars[i].min, v, mod_mapcvars[i].max);
	if (mod_mapcvars[i].integer)
		v = (int)v;
	Cvar_LockFromServer(var, va("%g", v));
}

void Mod_ParseInfoFromEntityLump(model_t *wmodel)	//actually, this should be in the model code.
{
	char token[4096];
	char key[128];
	char skyname[128];
	const char *data = Mod_GetEntitiesString(wmodel);
#ifdef PACKAGE_TEXWAD
	mapskys_t *msky;

	if (wmodel && wmodel->fromgame == fg_halflife)
		strcpy(wads, "decals.wad");
	else
		wads[0] = '\0';
	wad_hlmap = (wmodel && wmodel->fromgame == fg_halflife);	//P1660
#endif

	cl.skyrotate = 0;
	VectorClear(cl.skyaxis);

#ifndef CLIENTONLY
	if (isDedicated)	//don't bother
		return;
#endif

	// this hack is necessary to ensure Quake 2 maps get their default skybox, without breaking q1 etc
	if (wmodel && wmodel->fromgame == fg_quake2)
		strcpy(skyname, "unit1_");
	else if (wmodel && wmodel->fromgame == fg_halflife)
		strcpy(skyname, "desert");	//FTESurf Patch 1695: sv_skyname's default in Half-Life
	else
		skyname[0] = '\0';

	if (data)
	if ((data=COM_ParseOut(data, token, sizeof(token))))	//read the map info.
	if (token[0] == '{')
	while (1)
	{
		if (!(data=COM_ParseOut(data, token, sizeof(token))))
			break; // error
		if (token[0] == '}')
			break; // end of worldspawn
		if (token[0] == '_')
			Q_strncpyz(key, token + 1, sizeof(key));	//_ vars are for comments/utility stuff that arn't visible to progs. Ignore them.
		else
			Q_strncpyz(key, token, sizeof(key));
		if (!((data=COM_ParseOut(data, token, sizeof(token)))))
			break; // error
		if (!strcmp("wad", key)) // for HalfLife maps
		{
#ifdef PACKAGE_TEXWAD
			Q_strncatz(wads, ";", sizeof(wads));	//cache it for later (so that we don't play with any temp memory yet)
			Q_strncatz(wads, token, sizeof(wads));	//cache it for later (so that we don't play with any temp memory yet)
#endif
		}
		else if (!strcmp("skyfog", key)) //override cvars so mappers don't end up hacking cvars and fucking over configs (at least in other engines).
			Mod_SetMapCvar(r_skyfog.name, token);
		else if (!strcmp("fog", key) || !strcmp("airfog", key))	//q1 extension. FIXME: should be made temporary.
			Mod_QueueMapFog("fog", token);
		else if (!strcmp("waterfog", key))	//q1 extension. FIXME: should be made temporary.
			Mod_QueueMapFog("waterfog", token);
		else if (!strcmp("skyroomfog", key))	//q1 extension. FIXME: should be made temporary.
			Mod_QueueMapFog("skyroomfog", token);
		else if (!strncmp("cvar_", key, 5)) //override cvars so mappers don't end up hacking cvars and fucking over configs (at least in other engines).
			Mod_SetMapCvar(key+5, token);	//FTESurf P1976: only those in mod_mapcvars
		else if (!strcmp("wateralpha", key)) //override cvars so mappers don't end up hacking cvars and fucking over configs (at least in other engines).
		{
			Mod_SetMapCvar(r_wateralpha.name, token);
			Cvar_LockFromServer(&r_waterstyle, "1");	//force vanilla-style water too.
		}
		else if (!strcmp("slimealpha", key))
		{
			Mod_SetMapCvar(r_slimealpha.name, token);
			Cvar_LockFromServer(&r_slimestyle, "1");
		}
		else if (!strcmp("lavaalpha", key))
		{
			Mod_SetMapCvar(r_lavaalpha.name, token);
			Cvar_LockFromServer(&r_lavastyle, "1");
		}
		else if (!strcmp("telealpha", key))
		{
			Mod_SetMapCvar(r_telealpha.name, token);
			Cvar_LockFromServer(&r_telestyle, "1");
		}
		else if (!strcmp("skyroom", key)) // for Quake mappers that lack the proper tools
		{
			extern cvar_t v_skyroom;
			Cvar_LockFromServer(&v_skyroom, token);
		}
		else if (!strcmp("skyname", key)) // for HalfLife maps
		{
			Q_strncpyz(skyname, token, sizeof(skyname));
		}
		else if (!strcmp("sky", key)) // for Quake2 maps
		{
			Q_strncpyz(skyname, token, sizeof(skyname));
		}
		else if (!strcmp("skyrotate", key))	//q2 feature
		{
			cl.skyrotate = atof(token);
		}
		else if (!strcmp("skyautorotate", key))	//q2ex feature
		{
			cl.skyautorotate = atof(token);
		}
		else if (!strcmp("skyaxis", key))	//q2 feature
		{
			char *s;
			s = COM_ParseOut(token, key, sizeof(key));
			if (s)
			{
				cl.skyaxis[0] = atof(key);
				s = COM_ParseOut(s, key, sizeof(key));
				if (s)
				{
					cl.skyaxis[1] = atof(key);
					COM_ParseOut(s, key, sizeof(key));
					if (s)
						cl.skyaxis[2] = atof(key);
				}
			}
		}
	}

	if (cl.skyrotate)
	{
		if (cl.skyaxis[0]||cl.skyaxis[1]||cl.skyaxis[2])
			Cvar_Set(&r_skybox_orientation, va("%g %g %g %g", cl.skyaxis[0], cl.skyaxis[1], cl.skyaxis[2], cl.skyrotate));
		else
			Cvar_Set(&r_skybox_orientation, va("0 0 1 %g", cl.skyrotate));
	}
	else
		Cvar_Set(&r_skybox_orientation, "");
	Cvar_SetValue(&r_skybox_autorotate, cl.skyautorotate);

	if (wmodel)
	{
		COM_FileBase (wmodel->name, token, sizeof(token));

#ifdef PACKAGE_TEXWAD
		//map-specific sky override feature
		for (msky = mapskies; msky; msky = msky->next)
		{
			if (!strcmp(msky->mapname, token))
			{
				Q_strncpyz(skyname, msky->skyname, sizeof(skyname));
				break;
			}
		}
#endif
	}

	R_SetSky(skyname);
}
