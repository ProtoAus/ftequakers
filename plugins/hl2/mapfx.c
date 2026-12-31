/*
World of Surf: the particle systems of a Source map, read from the .pcf files in the map's own pak.

Two results. LOOKS are "r_part" blocks: what one particle is. ROWS say where and how often particles appear; the
game code (src/client/cl_emit.qc) reads them and emits. A row is
  psys   <block> <system> <rate> <local velocity x3> <max> <life> <draw distance> <centre x3> <world velocity x3>
         <jitter> <parent or -> <shape> <a x3> <b x3> <radial> [1 = the direction is the plane's normal]
  burst  the same 26 words, then <count> <duration> <delay> [1]
  rope   <block> <system> <image> <additive> <rate> <life> <offset x3> <gravity x3> <width> <colour x3> <alpha>
         <start alpha> <end alpha> <fade in x2> <fade out x2> <parent or ->
  orbit  <block> <system> <image> <additive> <rate> <max> <life x2> <radius x2> <spawn x2> <clamp x2> <gravity x3>
         <axis x3> <twist> <local> <drag> <colour 1 x3> <colour 2 x3> <alpha x2> <start alpha> <end alpha>
         <fade in x2> <fade out x2> <draw distance> <parent or ->
  trail  <block> <system> <material> <rate> <box x3> <spread x3> <gravity> <count> <first life> <ratio> <half length>
tools/pcf.py is the same conversion in Python, with the measurements behind it; tools/test_mapfx.py compares the two.

A map is a stranger's file: every count and offset is checked before use, a system with a number or a name that makes
no sense is left out, and no text of the map gets into a block unless each of its characters is allowed there.
*/
#ifndef __USE_MINGW_ANSI_STDIO
#define __USE_MINGW_ANSI_STDIO 1	//%g as everywhere else
#endif
#include "mapfx.h"
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

//Largest seen in 696 .pcf files of maps and games: 1.4 MB, 9609 elements, 611 systems, 51 attributes, 55 children.
#define MAXPCFS			256
#define MAXPCFSIZE		(8u<<20)
#define MAXPCFTOTAL		(48u<<20)
#define MAXATTRS		256			//of one element
#define MAXFILEATTRS	(1u<<19)
#define MAXLIST			256			//operators or children of one system
#define MAXSYSTEMS		4096		//of one map
#define MAXROWS			4096
#define MAXTEXT			(1u<<20)	//of the looks, and of the rows
#define MAXVMT			(256u<<10)
#define MAXKEYS			512			//in one block of a .vmt
#define MAXSHEET		(1u<<20)
#define MAXSHEETS		(16u<<20)	//of one map
#define MAXOPENS		4096
#define MAXREAD			(256u<<20)	//of all files, unpacked
#define MAXREADONE		(64u<<20)
#define MAXNAME			96			//a system's or an image's; an effect's name has 128
#define MAXNUMBER		1e10		//in the file; "for ever" is written as a life of 1e9 or 1e10
#define MAXRESULT		1e10
#define ROOT2			1.4142135623730951

typedef struct
{
	uint32_t name;		//offset into the file
	uint32_t type;		//0: an element list with a link out of the file
	uint32_t data;
	uint32_t count;		//of a list
} attr_t;
typedef struct
{
	const char *name;
	const char *function;	//"" without one
	uint32_t first, num;	//attributes
} elem_t;
typedef struct
{
	const unsigned char *d;
	size_t size, p;
	int version, bad;
	uint32_t *strings, numstrings;
	elem_t *elems;
	uint32_t numelems;
	attr_t *attrs;
	uint32_t numattrs, maxattrs;
} pcf_t;

typedef struct
{
	uint32_t flags, count, stride;
	const unsigned char *frames;
	double total;
} seq_t;
typedef struct
{
	unsigned char *data;
	seq_t seq[64];
	int first;			//-1: no sheet
} sheet_t;
typedef struct
{
	char *name;			//as the .pcf spells it
	int found, additive, sheetread;
	char image[MAXNAME+1];
	sheet_t sheet;
} material_t;

enum {EMITTERS, INITIALIZERS, OPERATORS, RENDERERS, FORCES, CONSTRAINTS, CHILDREN, LISTS};
static const char *const listname[LISTS] = {"emitters", "initializers", "operators", "renderers", "forces", "constraints", "children"};
typedef struct
{
	const unsigned char *d;
	uint32_t num;
} list_t;

typedef enum {SKIPPED, SPRITES, HOLDER, ROPE, ORBIT} kind_t;
typedef struct
{
	const pcf_t *pcf;
	const elem_t *e;
	list_t list[LISTS];
	int file;
	kind_t kind;
	uint32_t hash, lowerhash;	//of the name
	size_t look, looklen;
	char block[128];

	int maxp, orient, isburst, istrail;
	double rate, vel[3], wvel[3], ofs[3], jit, die, dist, shape[8], burst[3];
	double nominal, box[3], spread[3], grav, half;			//trail
	char image[MAXNAME+1];
	int additive, local;									//rope, orbit
	double life[2], rad[2], spawn[2], clamp[2], accel[3], axis[3], twist, drag;
	double rgb1[3], rgb2[3], alpha[2], alpha0, alpha1, fade[4], width;
} system_t;

typedef struct
{
	char *text;
	size_t len, max;
} text_t;

typedef struct
{
	const mapfxhost_t *host;
	const char *map;
	int flags;
	const char *fail;		//why the system at hand is left out
	int nomemory;
	pcf_t *pcfs;
	int numpcfs;
	system_t *sys;
	uint32_t numsys, maxsys;
	material_t *mats;
	uint32_t nummats, maxmats, opens;
	size_t sheetbytes, readbytes;
	text_t looks, rows;
	uint64_t *keys;			//.vmt keys seen, MAXKEYS for each depth
} fx_t;

static void Note(fx_t *c, const char *fmt, ...)
{
	char text[512];
	va_list a;
	if (!c->host->Note)
		return;
	va_start(a, fmt);
	vsnprintf(text, sizeof(text), fmt, a);
	va_end(a);
	c->host->Note(c->host->ctx, text);
}
static void Fail(fx_t *c, const char *why)
{
	if (!c->fail)
		c->fail = why;
}
static int Fill(fx_t *c, mapfxfile_t *f, size_t bytes)
{
	if (bytes > f->size)
		bytes = f->size;
	if (bytes > MAXREADONE || c->readbytes + bytes > MAXREAD)
		return 0;
	c->readbytes += bytes;
	return c->host->Fill(c->host->ctx, f, bytes);
}
static void *Grow(fx_t *c, void *old, uint32_t num, uint32_t *max, size_t size)
{	//room for one more; NULL: no memory, old is still there
	uint32_t want;
	void *n;
	if (num < *max)
		return old;
	want = *max ? *max*2 : 64;
	n = realloc(old, want*size);
	if (!n)
	{
		c->nomemory = 1;
		return NULL;
	}
	*max = want;
	return n;
}
#if defined(__GNUC__)
static void Put(fx_t *c, text_t *t, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#endif
static void Put(fx_t *c, text_t *t, const char *fmt, ...)
{
	char line[1024];
	va_list a;
	int len;
	va_start(a, fmt);
	len = vsnprintf(line, sizeof(line), fmt, a);
	va_end(a);
	if (len < 0 || len >= (int)sizeof(line) || t->len + len + 1 > MAXTEXT)
	{
		Fail(c, "too much text");
		return;
	}
	if (t->len + len + 1 > t->max)
	{
		size_t want = t->max ? t->max*2 : 16384;
		char *n = realloc(t->text, want);
		if (!n)
		{
			c->nomemory = 1;
			Fail(c, "no memory");
			return;
		}
		t->text = n;
		t->max = want;
	}
	memcpy(t->text + t->len, line, len+1);
	t->len += len;
}
//a number on its way into a block or a row
static double N(fx_t *c, double v)
{
	if (!(fabs(v) <= MAXRESULT))
	{
		Fail(c, "a number out of range");
		return 0;
	}
	return v;
}
static double Min(double a, double b) {return a < b ? a : b;}
static double Max(double a, double b) {return a > b ? a : b;}
static double Length(const double *v) {return sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);}

static int Lower(int ch) {return (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch;}
static int SameNoCase(const char *a, const char *b)
{
	for (; Lower((unsigned char)*a) == Lower((unsigned char)*b); a++, b++)
		if (!*a)
			return 1;
	return 0;
}
static int HasNoCase(const char *text, const char *word)
{
	size_t i;
	for (; *text; text++)
	{
		for (i = 0; word[i] && Lower((unsigned char)text[i]) == word[i]; i++)
			;
		if (!word[i])
			return 1;
	}
	return 0;
}
static uint32_t HashName(const char *s, int lower)
{
	uint32_t h = 2166136261u;
	for (; *s; s++)
		h = (h ^ (uint32_t)(lower ? Lower((unsigned char)*s) : (unsigned char)*s)) * 16777619u;
	return h;
}
static int EndsWith(const char *s, const char *end)
{
	size_t a = strlen(s), b = strlen(end);
	return a >= b && SameNoCase(s + a - b, end);
}

//---------------------------------------------------------------- the .pcf: a DMX file, binary encodings 2 to 5

enum {T_ELEMENT = 1, T_INT, T_FLOAT, T_BOOL, T_STRING, T_VOID, T_TIME, T_COLOR, T_VECTOR2, T_VECTOR3, T_VECTOR4, T_QANGLE, T_QUATERNION, T_MATRIX, T_LIST = 14};

static uint32_t U32(const unsigned char *p) {return p[0] | p[1]<<8 | p[2]<<16 | (uint32_t)p[3]<<24;}
static int32_t I32(const unsigned char *p) {return (int32_t)U32(p);}
static double F32(const unsigned char *p)
{
	uint32_t i = U32(p);
	float f;
	memcpy(&f, &i, 4);
	return f;
}
static int Finite32(const unsigned char *p) {return (U32(p) & 0x7f800000u) != 0x7f800000u;}

static const unsigned char *Take(pcf_t *f, size_t bytes)
{
	const unsigned char *p = f->d + f->p;
	if (f->bad || bytes > f->size - f->p)
	{
		f->bad = 1;
		return NULL;
	}
	f->p += bytes;
	return p;
}
static int32_t TakeInt(pcf_t *f)
{
	const unsigned char *p = Take(f, 4);
	return p ? I32(p) : 0;
}
static uint32_t TakeText(pcf_t *f)
{
	const unsigned char *start = f->d + f->p, *end;
	uint32_t ofs = (uint32_t)f->p;
	end = f->bad ? NULL : memchr(start, 0, f->size - f->p);
	if (!end)
	{
		f->bad = 1;
		return 0;
	}
	f->p += end+1 - start;
	return ofs;
}
static uint32_t TakeString(pcf_t *f)
{	//by its number in the table
	uint32_t i = 0;
	const unsigned char *p = Take(f, f->version >= 5 ? 4 : 2);
	if (p)
		i = f->version >= 5 ? U32(p) : (uint32_t)(p[0] | p[1]<<8);
	if (!p || i >= f->numstrings)
	{
		f->bad = 1;
		return 0;
	}
	return f->strings[i];
}

static const char *Word(const char *s, const char *end, char *out, size_t outsize)
{	//out: the next word of the header; NULL: none
	size_t n = 0;
	while (s < end && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n'))
		s++;
	while (s < end && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' && *s)
	{
		if (n+1 >= outsize)
			return NULL;
		out[n++] = *s++;
	}
	out[n] = 0;
	return n ? s : NULL;
}

static void FreePcf(pcf_t *f)
{
	free(f->strings);
	free(f->elems);
	free(f->attrs);
	free((void*)f->d);
	memset(f, 0, sizeof(*f));
}

//f->d is set. Only what every element says about itself is stored; values stay in the file. The last byte has to be
//the last value's: a type taken for another gives believable numbers, and this is what notices it.
static const char *ParsePcf(fx_t *c, pcf_t *f)
{
	static const char *const want[] = {"<!--", "dmx", "encoding", "binary", NULL, "format", "pcf", NULL, "-->"};
	static const unsigned char bytes[] = {0, 4, 4, 4, 1, 0, 0, 4, 4, 8, 12, 16, 12, 16, 64};
	const char *s = (const char*)f->d, *end;
	const unsigned char *p;
	char word[32];
	uint32_t i, j, k, num;
	int32_t v;

	end = memchr(s, 0, f->size < 256 ? f->size : 256);
	if (!end)
		return "not a DMX file";
	for (i = 0; i < sizeof(want)/sizeof(want[0]); i++)
	{
		s = Word(s, end, word, sizeof(word));
		if (!s || (want[i] && strcmp(word, want[i])))
			return "not a binary particle file";
		if (i == 4)
			f->version = strlen(word) == 1 ? word[0]-'0' : 0;
	}
	if (f->version < 2 || f->version > 5)
		return "an unknown encoding version";
	f->p = (const unsigned char*)end+1 - f->d;

	if (f->version >= 4)
		num = (uint32_t)TakeInt(f);
	else
		num = (p = Take(f, 2)) ? (uint32_t)(p[0] | p[1]<<8) : 0;
	if (f->bad || num > f->size - f->p)
		return "damaged";
	f->strings = malloc((num+1)*sizeof(*f->strings));
	if (!f->strings)
		return "no memory";
	for (i = 0; i < num; i++)
		f->strings[i] = TakeText(f);
	f->numstrings = f->bad ? 0 : num;

	num = (uint32_t)TakeInt(f);
	if (f->bad || num > (f->size - f->p)/19)
		return "damaged";
	f->elems = calloc(num+1, sizeof(*f->elems));
	if (!f->elems)
		return "no memory";
	f->numelems = num;
	for (i = 0; i < num; i++)
	{
		TakeString(f);	//its class
		f->elems[i].name = (const char*)f->d + (f->version >= 4 ? TakeString(f) : TakeText(f));
		f->elems[i].function = "";
		Take(f, 16);
	}
	for (i = 0; i < num && !f->bad; i++)
	{
		elem_t *e = &f->elems[i];
		int32_t n = TakeInt(f);
		if (n < 0 || n > MAXATTRS)
			return "damaged";
		e->first = f->numattrs;
		for (j = 0; j < (uint32_t)n && !f->bad; j++)
		{
			attr_t *a = Grow(c, f->attrs, f->numattrs, &f->maxattrs, sizeof(*f->attrs));
			uint32_t t;
			if (f->numattrs >= MAXFILEATTRS)
				return "too big";
			if (!a)
				return "no memory";
			f->attrs = a;
			a += f->numattrs;
			a->name = TakeString(f);
			a->type = t = (p = Take(f, 1)) ? *p : 0;
			a->count = 1;
			if (t > T_LIST)
			{
				t -= T_LIST;
				v = TakeInt(f);
				if (v < 0 || (size_t)v > f->size - f->p)
					return "damaged";
				a->count = v;
			}
			if (f->bad || t < T_ELEMENT || t > T_MATRIX)
				return "damaged";
			a->data = (uint32_t)f->p;
			if (bytes[t] && t != T_ELEMENT)
			{
				if (a->count > (f->size - f->p)/bytes[t])
					return "damaged";
				Take(f, (size_t)a->count*bytes[t]);
			}
			else for (k = 0; k < a->count && !f->bad; k++)
			{
				if (t == T_ELEMENT)
				{
					if (TakeInt(f) == -2)
					{	//a link to another file, as text
						TakeText(f);
						a->type = 0;
					}
				}
				else if (t == T_VOID)
				{
					v = TakeInt(f);
					if (v < 0)
						return "damaged";
					Take(f, v);
				}
				else if (f->version >= 4 && a->type == T_STRING)
					a->data = TakeString(f);
				else
					TakeText(f);	//a->data is where it starts
			}
			f->numattrs++;
			e->num++;
			if (a->type == T_STRING && !f->bad && !strcmp((const char*)f->d + a->name, "functionName"))
				e->function = (const char*)f->d + a->data;
		}
	}
	if (f->bad || f->p != f->size)
		return "damaged";
	return NULL;
}

static const attr_t *Attr(const pcf_t *f, const elem_t *e, const char *key)
{	//the last of a name counts
	uint32_t i;
	for (i = e->num; i-- > 0; )
	{
		const attr_t *a = &f->attrs[e->first+i];
		if (!strcmp((const char*)f->d + a->name, key))
			return a;
	}
	return NULL;
}
static double Limited(fx_t *c, double v)
{
	if (!(fabs(v) <= MAXNUMBER))
	{
		Fail(c, "a number out of range");
		return 0;
	}
	return v;
}
static double Number(fx_t *c, const pcf_t *f, const elem_t *e, const char *key, double def)
{
	const attr_t *a = Attr(f, e, key);
	if (!a)
		return def;
	switch (a->type)
	{
	case T_INT:		return Limited(c, I32(f->d + a->data));
	case T_FLOAT:	return Limited(c, F32(f->d + a->data));
	case T_BOOL:	return f->d[a->data] != 0;
	case T_TIME:	return Limited(c, I32(f->d + a->data)/10000.0);
	}
	Fail(c, "a value of the wrong type");
	return def;
}
static int Int(fx_t *c, double v)
{
	if (fabs(v) <= 1e9)
		return (int)v;
	Fail(c, "a number out of range");
	return 0;
}
static int Whole(fx_t *c, const pcf_t *f, const elem_t *e, const char *key, int def) {return Int(c, Number(c, f, e, key, def));}
//out: three values, or four for a colour. Returns how many, 0 without the attribute (out is then def, def, def, def).
static int Vector(fx_t *c, const pcf_t *f, const elem_t *e, const char *key, double def, double *out)
{
	const attr_t *a = Attr(f, e, key);
	int i, n = 0;
	for (i = 0; i < 4; i++)
		out[i] = def;
	if (!a)
		return 0;
	if (a->type == T_COLOR)
	{
		for (i = 0; i < 4; i++)
			out[i] = f->d[a->data+i];
		return 4;
	}
	if (a->type == T_VECTOR3 || a->type == T_QANGLE)
		n = 3;
	else if (a->type == T_VECTOR4 || a->type == T_QUATERNION)
		n = 4;
	else
		Fail(c, "a value of the wrong type");
	for (i = 0; i < n; i++)
		out[i] = Limited(c, F32(f->d + a->data + i*4));
	return n;
}
static const char *String(fx_t *c, const pcf_t *f, const elem_t *e, const char *key)
{
	const attr_t *a = Attr(f, e, key);
	if (!a)
		return "";
	if (a->type == T_STRING)
		return (const char*)f->d + a->data;
	Fail(c, "a value of the wrong type");
	return "";
}

static const elem_t *Entry(const system_t *s, int list, uint32_t i)
{	//NULL for a place that names nothing
	int32_t n = I32(s->list[list].d + i*4);
	return (n >= 0 && (uint32_t)n < s->pcf->numelems) ? &s->pcf->elems[n] : NULL;
}
static const elem_t *First(const system_t *s, int list)
{
	const elem_t *o;
	uint32_t i;
	for (i = 0; i < s->list[list].num; i++)
		if ((o = Entry(s, list, i)))
			return o;
	return NULL;
}
static const elem_t *Find(const system_t *s, int list, const char *function)
{
	const elem_t *o;
	uint32_t i;
	for (i = 0; i < s->list[list].num; i++)
		if ((o = Entry(s, list, i)) && !strcmp(o->function, function))
			return o;
	return NULL;
}
static const char *Child(const system_t *s, uint32_t i)
{	//the name of the i-th child, or NULL
	const elem_t *o = Entry(s, CHILDREN, i);
	const attr_t *a = o ? Attr(s->pcf, o, "child") : NULL;
	int32_t n;
	if (!a || a->type != T_ELEMENT)
		return NULL;
	n = I32(s->pcf->d + a->data);
	return (n >= 0 && (uint32_t)n < s->pcf->numelems) ? s->pcf->elems[n].name : NULL;
}

//---------------------------------------------------------------- materials: the .vmt, and the sheet in the .vtf

static int CleanPath(const char *in, const char *suffix, char *out, size_t outsize)
{	//materials/<in><suffix> in lower case; 0: not a path to ask for
	size_t n = 0, part, len = strlen(in);
	const char *s;
	if (len > MAXNAME+16)
		return 0;
	if (len >= 4 && (EndsWith(in, ".vmt") || EndsWith(in, ".vtf")))
		len -= 4;
	for (s = "materials/", part = 10; *s && Lower((unsigned char)in[10-part]) == *s; s++)
		part--;
	if (part)
	{
		if (outsize < 11)
			return 0;
		memcpy(out, "materials/", 11);
		n = 10;
	}
	for (part = n, s = in; ; s++)
	{
		int ch = s < in+len ? (unsigned char)*s : 0;
		if (ch == '\\')
			ch = '/';
		if (!ch || ch == '/')
		{
			if (n == part || (n-part == 1 && out[part] == '.') || (n-part == 2 && out[part] == '.' && out[part+1] == '.'))
				return 0;
			part = n+1;
		}
		if (n+1 >= outsize)
			return 0;
		if (!ch)
			break;
		if (ch < 32 || ch == ':' || ch == 127)
			return 0;
		out[n++] = Lower(ch);
	}
	if (n + strlen(suffix) >= outsize)
		return 0;
	strcpy(out+n, suffix);
	return !strstr(out, "..");
}

//The three keys that decide how a material is drawn.
enum {BASETEXTURE, ADDITIVE, RENDERMODE, VMTKEYS};
static const char *const vmtkey[VMTKEYS] = {"$basetexture", "$additive", "$spriterendermode"};
typedef struct
{
	char value[VMTKEYS][MAXNAME+33];
	unsigned char has[VMTKEYS];
} vmtkeys_t;
typedef struct
{
	vmtkeys_t own, insert, replace;
	char shader[32], include[MAXNAME+33];
	int hasinclude, other;		//other: a key a "patch" may not have
} vmt_t;
typedef struct
{
	const unsigned char *s, *end;
	char *out;					//the token, zero-terminated
	size_t outsize;
	int kind;					//0 end, 1 text, -1 an error
} vmttoken_t;

static int Space(int ch) {return ch == ' ' || (ch >= 9 && ch <= 13) || (ch >= 28 && ch <= 31) || ch == 0x85 || ch == 0xa0;}
static void NextToken(vmttoken_t *t)
{
	size_t n = 0;
	const unsigned char *s = t->s, *start;
	int quoted;
	t->kind = 0;
	for (;;)
	{
		while (s < t->end && Space(*s))
			s++;
		if (t->end - s < 2 || s[0] != '/' || s[1] != '/')
			break;
		while (s < t->end && *s != '\r' && *s != '\n')
			s++;
	}
	if (s >= t->end)
		return;
	quoted = *s == '"';
	start = s += quoted;
	if (quoted)
	{
		while (s < t->end && *s != '"' && *s != '\r' && *s != '\n')
			s++;
		if (s >= t->end || *s != '"')
		{
			t->kind = -1;
			return;
		}
	}
	else if (*s == '{' || *s == '}')
		s++;
	else while (s < t->end && !Space(*s) && *s != '{' && *s != '}' && *s != '"')
	{
		if (*s == '[' || *s == ']')
		{	//a condition
			t->kind = -1;
			return;
		}
		s++;
	}
	if (s - start >= 2 && start[0] == '[' && (start[1] == '$' || (s - start >= 3 && start[1] == '!' && start[2] == '$')))
	{
		t->kind = -1;
		return;
	}
	for (; start < s && n+1 < t->outsize; start++)
		t->out[n++] = *start ? *start : '?';
	t->out[n] = 0;
	if (start < s)
		t->out[0] = 1;	//too long for anything asked of it: like no other text, but a value
	t->s = s + quoted;
	t->kind = 1;
}
//One { } of a .vmt. where: 0 the shader's own, 1 a patch's insert, 2 its replace, 3 any other.
static int ParseVmtBlock(fx_t *c, vmttoken_t *t, vmt_t *m, int where, int depth)
{
	char key[MAXNAME+33];
	uint64_t *seen = c->keys + (size_t)depth*MAXKEYS, h;
	vmtkeys_t *to = where == 0 ? &m->own : where == 1 ? &m->insert : where == 2 ? &m->replace : NULL;
	const unsigned char *raw;
	uint32_t num = 0, i;
	int which, nested;

	for (;;)
	{
		raw = t->s;
		NextToken(t);
		if (t->kind != 1)
			return 0;
		if (!strcmp(t->out, "}"))
			return 1;
		if (!strcmp(t->out, "{") || num >= MAXKEYS)
			return 0;
		for (h = 14695981039346656037ull, i = 0; t->out[i]; i++)
			h = (h ^ (uint64_t)Lower((unsigned char)t->out[i])) * 1099511628211ull;
		if (t->out[0] == 1)
			for (; raw < t->s; raw++)
				h = (h ^ (uint64_t)Lower(*raw)) * 1099511628211ull;
		for (i = 0; i < num; i++)
			if (seen[i] == h)
				return 0;	//twice the same key: which one counts is not known
		seen[num++] = h;
		for (i = 0; t->out[i]; i++)
			key[i] = Lower((unsigned char)t->out[i]);
		key[i] = 0;

		NextToken(t);
		if (t->kind != 1 || !strcmp(t->out, "}"))
			return 0;
		nested = !strcmp(t->out, "{");
		if (nested && (where == 1 || where == 2))
			m->other = 1;
		if (nested)
		{
			int sub = where ? 3 : !strcmp(key, "insert") ? 1 : !strcmp(key, "replace") ? 2 : 3;
			if (depth+1 > 16 || !ParseVmtBlock(c, t, m, sub, depth+1))
				return 0;
			t->out[0] = 0;
			if (!where && sub == 3)
				m->other = 1;
		}
		else if (!where && strcmp(key, "include"))
			m->other = 1;
		if (!where && !strcmp(key, "include"))
		{
			m->hasinclude = 1;
			strcpy(m->include, t->out);
		}
		for (which = 0; to && which < VMTKEYS; which++)
			if (!strcmp(key, vmtkey[which]))
			{
				to->has[which] = 1;
				strcpy(to->value[which], t->out);
			}
	}
}
static int ReadVmt(fx_t *c, const char *path, vmt_t *m)
{
	mapfxfile_t f = {0};
	char token[MAXNAME+33];
	vmttoken_t t;
	int ok = 0;
	memset(m, 0, sizeof(*m));
	if (++c->opens > MAXOPENS || !c->host->Open(c->host->ctx, path, 0, &f))
		return 0;
	if (f.size <= MAXVMT && Fill(c, &f, f.size))
	{
		t.s = f.data;
		t.end = f.data + f.size;
		t.out = token;
		t.outsize = sizeof(token);
		if (f.size >= 3 && !memcmp(t.s, "\xef\xbb\xbf", 3))
			t.s += 3;
		NextToken(&t);
		if (t.kind == 1 && strlen(token) < sizeof(m->shader))
		{
			for (ok = 0; token[ok]; ok++)
				m->shader[ok] = Lower((unsigned char)token[ok]);
			NextToken(&t);
			ok = t.kind == 1 && !strcmp(token, "{") && ParseVmtBlock(c, &t, m, 0, 0);
			if (ok)
			{
				NextToken(&t);
				ok = !t.kind;
			}
		}
	}
	c->host->Close(c->host->ctx, &f);
	return ok;
}

static int IsNumberNotZero(const char *s)
{	//a plain decimal number, spaces around it allowed
	char *end;
	double v;
	const char *p;
	while (Space((unsigned char)*s))
		s++;
	for (p = s; *p; p++)
		if (*p == 'x' || *p == 'X' || *p == '(')
			return 0;
	v = strtod(s, &end);
	if (end == s)
		return 0;
	while (Space((unsigned char)*end))
		end++;
	return !*end && v != 0;
}
//An image's or a system's name as it may stand between quotes in a block, a row and a shader.
static int SafeImage(const char *s)
{
	size_t n;
	for (n = 0; s[n]; n++)
	{
		char ch = s[n];
		if (n >= MAXNAME || !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || strchr("_-./ ()'`!@~", ch)))
			return 0;
		if (ch == '.' && s[n+1] == '.')
			return 0;
	}
	return n > 0 && s[0] != '/' && s[0] != ' ';
}

static material_t *Material(fx_t *c, const char *name)
{
	material_t *m;
	vmt_t *v;
	vmtkeys_t *k;
	char path[MAXNAME+64], image[MAXNAME+33];
	char paths[16][MAXNAME+64];
	uint32_t i;
	int depth, j;
	size_t n;

	for (i = 0; i < c->nummats; i++)
		if (!strcmp(c->mats[i].name, name))
			return &c->mats[i];
	m = Grow(c, c->mats, c->nummats, &c->maxmats, sizeof(*c->mats));
	if (!m)
		return NULL;
	c->mats = m;
	m += c->nummats;
	memset(m, 0, sizeof(*m));
	m->name = malloc(strlen(name)+1);
	v = malloc(sizeof(*v)*16);
	if (!m->name || !v)
	{
		free(m->name);
		free(v);
		c->nomemory = 1;
		return NULL;
	}
	strcpy(m->name, name);
	strcpy(m->image, name);	//SafeImage has seen it
	c->nummats++;

	if (!CleanPath(name, ".vmt", path, sizeof(path)))
		goto done;
	for (depth = 0; ; depth++)
	{
		if (depth >= 16)
			goto done;
		for (j = 0; j < depth; j++)
			if (!strcmp(paths[j], path))
				goto done;
		strcpy(paths[depth], path);
		if (!ReadVmt(c, path, &v[depth]))
			goto done;
		if (strcmp(v[depth].shader, "patch"))
		{
			if (v[depth].hasinclude)
				goto done;
			break;
		}
		if (!v[depth].hasinclude || v[depth].other || !CleanPath(v[depth].include, ".vmt", path, sizeof(path)))
			goto done;
	}
	k = &v[depth].own;
	for (j = depth; j-- > 0; )
	{	//what each patch changes, the innermost first: insert always, replace only what is there
		for (i = 0; i < VMTKEYS; i++)
		{
			if (v[j].insert.has[i])
			{
				k->has[i] = 1;
				strcpy(k->value[i], v[j].insert.value[i]);
			}
			if (v[j].replace.has[i] && k->has[i])
				strcpy(k->value[i], v[j].replace.value[i]);
		}
	}
	for (i = 0; Space((unsigned char)k->value[BASETEXTURE][i]); i++)
		;
	strcpy(image, k->value[BASETEXTURE]+i);
	for (n = strlen(image); n && Space((unsigned char)image[n-1]); )
		image[--n] = 0;
	if (EndsWith(image, ".vtf"))
		image[n -= 4] = 0;
	for (i = 0; image[i]; i++)
		if (image[i] == '\\')
			image[i] = '/';
	if (*image && !SameNoCase(image, name))
	{
		if (!SafeImage(image))
			goto done;
		strcpy(m->image, image);
	}
	for (i = 0; Space((unsigned char)k->value[RENDERMODE][i]); i++)
		;
	n = strlen(k->value[RENDERMODE]);
	while (n > i && Space((unsigned char)k->value[RENDERMODE][n-1]))
		n--;
	m->additive = IsNumberNotZero(k->value[ADDITIVE]) ||
		(!strcmp(v[depth].shader, "sprite") && n == i+1 && strchr("3579", k->value[RENDERMODE][i]));
	m->found = 1;
done:
	free(v);
	return m;
}

static const char *ParseSheet(const unsigned char *d, size_t size, sheet_t *sh)
{	//d is only the sheet
	uint32_t version, num, i, j, k;
	size_t p = 8;
	if (size < 8)
		return "too short";
	version = U32(d);
	num = U32(d+4);
	if (version > 1 || num < 1 || num > 64)
		return "unknown or empty";
	for (i = 0; i < num; i++)
	{
		uint32_t index;
		seq_t *q;
		double sum = 0;
		if (size - p < 16)
			return "damaged";
		index = U32(d+p);
		if (index >= 64 || sh->seq[index].count)
			return "damaged";
		q = &sh->seq[index];
		q->flags = U32(d+p+4);
		q->count = U32(d+p+8);
		q->total = F32(d+p+12);
		q->stride = 4 + (version ? 4 : 1)*16;
		p += 16;
		if (q->count < 1 || q->count > 4096 || !(q->total > 0 && q->total <= 1e6) || q->count > (size - p)/q->stride)
			return "damaged";
		q->frames = d+p;
		for (j = 0; j < q->count; j++, p += q->stride)
		{
			if (!Finite32(d+p) || F32(d+p) <= 0)
				return "damaged";
			sum += F32(d+p);
			for (k = 4; k < q->stride; k += 16)
			{
				double l = F32(d+p+k), t = F32(d+p+k+4), r = F32(d+p+k+8), b = F32(d+p+k+12);
				if (!(0 <= l && l < r && r <= 1 && 0 <= t && t < b && b <= 1))
					return "damaged";
			}
		}
		if (!(fabs(sum - q->total) <= Max(1e-5*Max(sum, q->total), 1e-5)))
			return "damaged";
		if (sh->first < 0 || (int)index < sh->first)
			sh->first = index;
	}
	return p == size ? NULL : "damaged";
}
static void ReadSheet(fx_t *c, material_t *m)
{	//m->sheet.first stays -1 when the image has none, or none to trust
	mapfxfile_t f = {0};
	const mapfxhost_t *h = c->host;
	char path[MAXNAME+64];
	const unsigned char *d;
	const char *why = NULL;
	uint32_t head, minor, num, i, j, ofs = 0, next, size;
	int found = 0;

	m->sheetread = 1;
	m->sheet.first = -1;
	if (!CleanPath(m->image, ".vtf", path, sizeof(path)) || ++c->opens > MAXOPENS || !h->Open(h->ctx, path, 0, &f))
		return;
	if (f.size < 80 || f.size > 0x7fffffff || !Fill(c, &f, 80+32*8))
		goto done;
	d = f.data;
	minor = U32(d+8);
	head = U32(d+12);
	if (memcmp(d, "VTF\0", 4) || U32(d+4) != 7 || minor < 3 || minor > 6)
		goto done;		//older ones have no list of parts
	why = "damaged";
	num = U32(d+68);
	if (num > 32 || head < 80 || head > f.size || 80+num*8 > head)
		goto done;
	next = (uint32_t)f.size;
	for (i = 0; i < num; i++)
	{
		const unsigned char *e = d+80+i*8;
		for (j = 0; j < i; j++)
			if (!memcmp(e, d+80+j*8, 3))
				goto done;
		if (e[3] & ~2)
			goto done;
		if (!(e[3] & 2) && (U32(e+4) < head || U32(e+4) >= f.size))
			goto done;
		if (e[0] == 0x10 && !e[1] && !e[2])
		{
			if (e[3])
				goto done;
			found = 1;
			ofs = U32(e+4);
		}
	}
	why = NULL;
	if (!found)
		goto done;
	why = "damaged";
	for (i = 0; i < num; i++)
	{
		const unsigned char *e = d+80+i*8;
		if (!(e[3] & 2) && U32(e+4) > ofs && U32(e+4) < next)
			next = U32(e+4);
	}
	if (next - ofs < 12 || !Fill(c, &f, (size_t)ofs+4))
		goto done;
	size = U32(f.data + ofs);
	if (size > next - ofs - 4)
		goto done;
	why = "too big";
	if (size > MAXSHEET || c->sheetbytes + size > MAXSHEETS)
		goto done;
	why = "damaged";
	if (!Fill(c, &f, (size_t)ofs+4+size))
		goto done;
	m->sheet.data = malloc(size+1);
	if (!m->sheet.data)
		goto done;
	c->sheetbytes += size;
	memcpy(m->sheet.data, f.data+ofs+4, size);
	why = ParseSheet(m->sheet.data, size, &m->sheet);
	if (why)
		m->sheet.first = -1;
done:
	if (why)
		Note(c, "%s: its picture sheet is %s, drawn whole", path, why);
	h->Close(h->ctx, &f);
}

//---------------------------------------------------------------- one system

#define EMIT_DEFAULT	100.0		//a value equal to the format's default is not in the file
#define DIST_DEFAULT	100000.0
#define PERSIST_DIE		3600.0		//particles that live until their system stops
#define ROPE_WIDTH		0.5			//of the radius, measured on surf_boreas's end beam
#define TRAIL_QUAD		4.0
#define TRAIL_COUNT		20
#define TRAIL_LIFE		0.04
#define TRAIL_RATIO		1.25
#define NUM(e,key,def)	Number(c, f, e, key, def)
#define VEC(e,key,def,out) Vector(c, f, e, key, def, out)

static int Listed(const system_t *s, const char *const *known)
{	//no operator outside the list
	const elem_t *o;
	uint32_t i;
	int l, k;
	for (l = EMITTERS; l < CHILDREN; l++)
		for (i = 0; i < s->list[l].num; i++)
		{
			if (!(o = Entry(s, l, i)))
				continue;
			for (k = 0; known[k] && strcmp(known[k], o->function); k++)
				;
			if (!known[k])
				return 0;
		}
	return 1;
}
//The material's name without .vmt and with '/'. Returns 0 (and says why) when it is empty or not to be trusted.
static int MaterialName(fx_t *c, const system_t *s, char *out)
{
	const char *m = String(c, s->pcf, s->e, "material");
	size_t n = strlen(m), i;
	if (n >= 4 && EndsWith(m, ".vmt"))
		n -= 4;
	if (!n)
		Fail(c, "no material");
	else if (n > MAXNAME)
		Fail(c, "a material name that is too long");
	if (c->fail)
		return 0;
	for (i = 0; i < n; i++)
		out[i] = m[i] == '\\' ? '/' : m[i];
	out[n] = 0;
	if (!SafeImage(out))
		Fail(c, "a material name with characters that are not allowed");
	return !c->fail;
}
static void Fade(fx_t *c, system_t *s, const elem_t *fd)
{
	const pcf_t *f = s->pcf;
	s->alpha0 = NUM(fd, "start_alpha", 1);
	s->alpha1 = NUM(fd, "end_alpha", 0);
	s->fade[0] = NUM(fd, "start_fade_in_time", 0);
	s->fade[1] = NUM(fd, "end_fade_in_time", 0.5);
	s->fade[2] = NUM(fd, "start_fade_out_time", 0.5);
	s->fade[3] = NUM(fd, "end_fade_out_time", 1);
}

//One ribbon through the particles in the order of their birth. The game draws the path one particle takes over its
//life, which is one curve only when all start at the same point.
static void Rope(fx_t *c, system_t *s)
{
	static const char *const known[] = {"emit_continuously", "Position Within Box Random", "Lifetime Random", "Movement Basic",
		"Alpha Fade and Decay", "Alpha Random", "render_rope", NULL};
	const pcf_t *f = s->pcf;
	const elem_t *e = s->e, *em, *o;
	double lo[4], hi[4], maxp;
	char name[MAXNAME+1];
	material_t *m;
	int i;

	if (!Listed(s, known))
	{
		Fail(c, "a rope with an operator that is not drawn");
		return;
	}
	em = Find(s, EMITTERS, "emit_continuously");
	s->nominal = em ? NUM(em, "emission_rate", EMIT_DEFAULT) : 0;
	if (em && NUM(em, "emission_duration", 0) > 0)
		Fail(c, "a rope for a limited time");
	s->life[0] = 1;
	if ((o = Find(s, INITIALIZERS, "Lifetime Random")))
	{
		s->life[0] = NUM(o, "lifetime_min", 1);
		s->life[0] = (s->life[0] + NUM(o, "lifetime_max", s->life[0]))*0.5;
	}
	if (!(s->nominal > 0) || !(s->life[0] > 0))
		Fail(c, "a rope without emission");
	if (c->fail)
		return;
	maxp = NUM(e, "max_particles", 0);
	s->rate = maxp > 0 ? Min(s->nominal, maxp/s->life[0]) : s->nominal;
	s->maxp = Int(c, maxp);
	if ((o = Find(s, INITIALIZERS, "Position Within Box Random")))
	{
		VEC(o, "min", 0, lo);
		VEC(o, "max", 0, hi);
		for (i = 0; i < 3; i++)
		{
			if (lo[i] != hi[i])
				Fail(c, "a rope from many points");
			s->ofs[i] = lo[i];
		}
	}
	if ((o = Find(s, OPERATORS, "Movement Basic")))
	{
		if (NUM(o, "drag", 0) != 0)
			Fail(c, "a rope with drag");
		VEC(o, "gravity", 0, lo);
		memcpy(s->accel, lo, sizeof(s->accel));
	}
	VEC(e, "color", 255, lo);
	memcpy(s->rgb1, lo, sizeof(s->rgb1));
	s->alpha[0] = lo[3]/255.0;
	if ((o = Find(s, INITIALIZERS, "Alpha Random")))
		s->alpha[0] = (NUM(o, "alpha_min", 255) + NUM(o, "alpha_max", 255))/510.0;
	s->alpha0 = s->alpha1 = s->alpha[0];
	s->fade[2] = s->fade[3] = 1;
	if ((o = Find(s, OPERATORS, "Alpha Fade and Decay")))
		Fade(c, s, o);
	s->width = ROPE_WIDTH*NUM(e, "radius", 5);
	s->dist = NUM(e, "maximum draw distance", DIST_DEFAULT);
	s->die = s->life[0];
	if (!MaterialName(c, s, name) || !(m = Material(c, name)))
		return;
	if (!m->found)
		Fail(c, "a rope whose material is missing or not readable");
	strcpy(s->image, m->image);
	s->additive = m->additive;
	s->kind = ROPE;
}

//Particles held on a shell round the control point and turned about an axis. Returns 0 when it is something else,
//which is then drawn as sprites.
static int Orbit(fx_t *c, system_t *s)
{
	static const char *const known[] = {"emit_continuously", "Position Within Sphere Random", "Lifetime Random", "Movement Basic",
		"Alpha Fade and Decay", "Lifespan Decay", "Alpha Random", "Color Random", "Radius Random",
		"render_animated_sprites", "twist around axis", "Constrain distance to control point", NULL};
	const pcf_t *f = s->pcf;
	const elem_t *e = s->e, *em, *o, *decay;
	double v[4], maxp, t;
	char name[MAXNAME+1];
	material_t *m;
	int n;

	if (!Listed(s, known))
		return 0;
	em = Find(s, EMITTERS, "emit_continuously");
	if (!em || NUM(em, "emission_duration", 0) > 0 || NUM(em, "emission_start_time", 0) > 0)
		return 0;
	s->nominal = s->rate = NUM(em, "emission_rate", EMIT_DEFAULT);
	decay = Find(s, OPERATORS, "Alpha Fade and Decay");
	if (!Find(s, OPERATORS, "Movement Basic") || (!decay && !Find(s, OPERATORS, "Lifespan Decay")))
		return 0;
	if (!(o = Find(s, INITIALIZERS, "Lifetime Random")))
		return 0;
	s->life[0] = NUM(o, "lifetime_min", 0);
	s->life[1] = NUM(o, "lifetime_max", 0);
	if (s->life[1] < s->life[0])
	{
		t = s->life[0];
		s->life[0] = s->life[1];
		s->life[1] = t;
	}
	maxp = NUM(e, "max_particles", 1000);
	if (!(s->nominal > 0) || !(s->life[1] > 0) || !(maxp > 0))
		return 0;
	s->maxp = Int(c, maxp);
	if (!(o = Find(s, INITIALIZERS, "Position Within Sphere Random")))
		return 0;
	if (NUM(o, "control_point_number", 0) != 0 || NUM(o, "speed_min", 0) != 0 || NUM(o, "speed_max", 0) != 0)
		return 0;
	VEC(o, "speed_in_local_coordinate_system_min", 0, v);
	if (v[0] != 0 || v[1] != 0 || v[2] != 0)
		return 0;
	VEC(o, "speed_in_local_coordinate_system_max", 0, v);
	if (v[0] != 0 || v[1] != 0 || v[2] != 0)
		return 0;
	VEC(o, "distance_bias", 1, v);
	if (v[0] != 1 || v[1] != 1 || v[2] != 1)
		return 0;
	s->spawn[0] = NUM(o, "distance_min", 0);
	s->spawn[1] = NUM(o, "distance_max", 0);
	if (s->spawn[1] < s->spawn[0])
	{
		t = s->spawn[0];
		s->spawn[0] = s->spawn[1];
		s->spawn[1] = t;
	}
	o = Find(s, CONSTRAINTS, "Constrain distance to control point");
	VEC(o, "offset of center", 0, v);
	if (NUM(o, "control point number", 0) != 0 || v[0] != 0 || v[1] != 0 || v[2] != 0)
		return 0;
	s->clamp[0] = NUM(o, "minimum distance", 0);
	s->clamp[1] = NUM(o, "maximum distance", 100);
	if (s->clamp[0] <= 0)
		return 0;		//a ball hardly holds them (surf_fantasy's torches), and stepping them cost 0.3 to 0.5 ms a frame
	o = Find(s, OPERATORS, "Movement Basic");
	VEC(o, "gravity", 0, v);
	memcpy(s->accel, v, sizeof(s->accel));
	s->drag = NUM(o, "drag", 0);
	s->axis[2] = 1;
	if ((o = Find(s, FORCES, "twist around axis")))
	{
		if (VEC(o, "twist axis", 0, v))
			memcpy(s->axis, v, sizeof(s->axis));
		s->twist = NUM(o, "amount of force", 0);
		s->local = NUM(o, "object local space axis", 0) != 0;
	}
	n = VEC(e, "color", 255, v);
	memcpy(s->rgb1, v, sizeof(s->rgb1));
	memcpy(s->rgb2, v, sizeof(s->rgb2));
	s->alpha[0] = s->alpha[1] = n == 3 ? 255 : v[3];
	if ((o = Find(s, INITIALIZERS, "Color Random")))
	{
		if (VEC(o, "color1", 0, v))
			memcpy(s->rgb1, v, sizeof(s->rgb1));
		if (VEC(o, "color2", 0, v))
			memcpy(s->rgb2, v, sizeof(s->rgb2));
	}
	if ((o = Find(s, INITIALIZERS, "Alpha Random")))
	{
		s->alpha[0] = NUM(o, "alpha_min", 255);
		s->alpha[1] = NUM(o, "alpha_max", 255);
	}
	s->rad[0] = s->rad[1] = NUM(e, "radius", 5);
	if ((o = Find(s, INITIALIZERS, "Radius Random")))
	{
		s->rad[0] = NUM(o, "radius_min", 1);
		s->rad[1] = NUM(o, "radius_max", 1);
	}
	s->alpha0 = s->alpha1 = -1;
	s->fade[2] = s->fade[3] = 1;
	if (decay)
		Fade(c, s, decay);
	s->dist = NUM(e, "maximum draw distance", DIST_DEFAULT);
	s->die = s->life[1];
	if (c->fail)
		return 1;
	if (!*String(c, f, e, "material"))
		return 0;
	if (!MaterialName(c, s, name) || !(m = Material(c, name)))
		return 1;
	if (!m->found)
		return 0;
	strcpy(s->image, m->image);
	s->additive = m->additive;
	s->kind = ORBIT;
	return 1;
}

//Several "Radius Scale" operators follow each other: the one whose time covers t wins.
static double RadiusScale(fx_t *c, const system_t *s, double t)
{
	const pcf_t *f = s->pcf;
	const elem_t *o;
	double v = 1;
	int covered = 0;
	uint32_t i;
	for (i = 0; i < s->list[OPERATORS].num; i++)
	{
		double t0, t1, s0, s1;
		if (!(o = Entry(s, OPERATORS, i)) || strcmp(o->function, "Radius Scale"))
			continue;
		t0 = NUM(o, "start_time", 0);
		t1 = NUM(o, "end_time", 1);
		s0 = NUM(o, "radius_start_scale", 1);
		s1 = NUM(o, "radius_end_scale", 1);
		if (t1 <= t0)
			continue;
		if (t0 <= t && t <= t1)
		{
			v = s0 + (s1-s0)*(t-t0)/(t1-t0);
			covered = 1;
		}
		else if (!covered)
			v = t < t0 ? s0 : s1;
	}
	return v;
}

//The lines that play the image's sheet: particles of a flame are one frame of a strip, not the strip.
static void SheetLines(fx_t *c, const system_t *s, material_t *m, int plain)
{
	const pcf_t *f = s->pcf;
	const elem_t *r = First(s, RENDERERS), *o;
	const unsigned char *p;
	const seq_t *q;
	double l, t, rr, b, rate;
	uint32_t i, num;
	int lo, whole;

	if (!m->sheetread)
		ReadSheet(c, m);
	if (m->sheet.first < 0 || !r)
		return;
	if ((o = Find(s, INITIALIZERS, "Sequence Random")))
		lo = Whole(c, f, o, "sequence_min", 0);
	else
		lo = Whole(c, f, s->e, "sequence_number", 0);
	q = (lo >= 0 && lo < 64 && m->sheet.seq[lo].count) ? &m->sheet.seq[lo] : &m->sheet.seq[m->sheet.first];
	p = q->frames;
	l = F32(p+4), t = F32(p+8), rr = F32(p+12), b = F32(p+16);
	whole = l == 0 && t == 0 && rr == 1 && b == 1;
	if (!plain || q->count > 256)
	{	//only plain sprites are animated by the engine
		if (!whole)
			Put(c, &c->looks, "\ttcoords %.6g %.6g %.6g %.6g\n", l, t, rr, b);
		return;
	}
	if (q->count == 1 && whole)
		return;
	rate = NUM(r, "animation rate", 0.1);
	num = (q->count == 1 || rate <= 0) ? 1 : q->count;
	for (i = 0; i < num; i++, p += q->stride)
		Put(c, &c->looks, "\ttexframe %.6g %.6g %.6g %.6g %.6g\n", N(c, F32(p)), F32(p+4), F32(p+8), F32(p+12), F32(p+16));
	if (num == 1)
		Put(c, &c->looks, "\ttexanim static\n");
	else if (NUM(r, "animation_fit_lifetime", 0) != 0)
		Put(c, &c->looks, "\ttexanim lifetime %.4g\n", N(c, rate));
	else
	{
		if (NUM(r, "use animation rate as FPS", 0) == 0)
			rate *= q->total;
		Put(c, &c->looks, "\ttexanim %s %.4g\n", (q->flags & 1) ? "clamp" : "loop", N(c, rate));
	}
}

//The mean of two numbers as one, or as a range when they differ.
static void Range(fx_t *c, const char *key, double a, double b)
{
	if (fabs(b-a) > 0.01)
		Put(c, &c->looks, "\t%s %.3g %.3g\n", key, N(c, a), N(c, b));
	else
		Put(c, &c->looks, "\t%s %.3g\n", key, N(c, a));
}

static void Sprites(fx_t *c, system_t *s)
{
	const pcf_t *f = s->pcf;
	const elem_t *e = s->e, *o, *em, *ie, *mv, *rend = First(s, RENDERERS), *box, *ball;
	text_t *out = &c->looks;
	const char *rtype = NULL;
	char name[MAXNAME+1], lower[MAXNAME+1];
	material_t *m;
	double v[4], w[4], life[2], r[2], birth, death, quad = 4*ROOT2, scale[2], mid, growth, col[4];
	double rgbdelta[3], rgbtime = 0, alo, ahi, alpha, alpharand, alphadelta = 0, grav = 0, drag = 0;
	double sphz = 0, radial = 0, bias[4], oc[3], oh[3], unturnedjit = 0, unturned[8], orbitrate = 0, orbitaxis[4];
	double fall, teff, cap, maxp, spin, sh[3], orgbias[3], shell[5], cull = 0, spawnvel[3], len;
	int rgb[3], rgbrand[3], hasrand = 0, hasdelta = 0, spurt, oneshot, persist = 0, flat = 0, cpaxes = 0, i, n, ax;
	int isball = 0, moved = 0, trail, qcshape, hasbias = 0, hasshell = 0, terminal = 0, kill;
	uint32_t k;

	//life
	life[0] = life[1] = 1;
	if ((o = Find(s, INITIALIZERS, "Lifetime Random")))
	{
		life[0] = NUM(o, "lifetime_min", 1);
		life[1] = NUM(o, "lifetime_max", life[0]);
		if (life[1] < life[0])
		{
			mid = life[0];
			life[0] = life[1];
			life[1] = mid;
		}
	}
	//One start, one lot of particles: an instantaneous emitter, or a continuous one for a limited time. Without an
	//operator that ends them they stay until the system stops.
	em = Find(s, EMITTERS, "emit_continuously");
	ie = Find(s, EMITTERS, "emit_instantaneously");
	spurt = em && NUM(em, "emission_duration", 0) > 0;
	oneshot = spurt || (ie && !em && !Find(s, EMITTERS, "emit noise"));
	if (oneshot)
	{
		persist = 1;
		for (k = 0; k < s->list[OPERATORS].num; k++)
			if ((o = Entry(s, OPERATORS, k)) && (HasNoCase(o->function, "decay") || HasNoCase(o->function, "fade out")))
				persist = 0;
	}
	if (persist)
		life[0] = life[1] = PERSIST_DIE;
	if (!(life[1] > 0))
	{
		Fail(c, "a lifetime of zero");
		return;
	}

	//size. The engine's quad has its corners at the size, the source's its edges at the radius: 4 * sqrt 2
	r[0] = r[1] = 0;
	if ((o = Find(s, INITIALIZERS, "Radius Random")))
	{
		r[0] = NUM(o, "radius_min", 1);
		r[1] = NUM(o, "radius_max", r[0]);
	}
	else
		r[0] = r[1] = NUM(e, "radius", 5);
	if (r[1] < r[0])
	{
		mid = r[0];
		r[0] = r[1];
		r[1] = mid;
	}
	birth = RadiusScale(c, s, 0);
	death = RadiusScale(c, s, 1);
	if (rend && !strcmp(rend->function, "render_animated_sprites") && Whole(c, f, rend, "orientation_type", 0) == 2)
	{	//flat in the world; on control point 0's axes when the system says so and nothing moves
		flat = 1;
		cpaxes = Attr(f, rend, "orientation control point") && Whole(c, f, rend, "orientation control point", 0) == 0;
		quad = ROOT2;
	}
	scale[0] = r[0]*birth*quad;
	scale[1] = r[1]*birth*quad;
	growth = ((r[0]+r[1])*0.5*death - (r[0]+r[1])*0.5*birth)*quad/Max(life[1], 0.01);
	if (scale[1] <= 0.001 && growth <= 0.001)
		Fail(c, "a radius of zero");

	//colour
	n = VEC(e, "color", 255, col);
	if (n == 3)
		col[3] = 255;
	if ((o = Find(s, INITIALIZERS, "Color Random")))
	{
		if (!VEC(o, "color1", 0, v))
			memcpy(v, col, sizeof(v));
		if (!VEC(o, "color2", 0, w))
			memcpy(w, col, sizeof(w));
		for (i = 0; i < 3; i++)
		{
			int from = Int(c, v[i]);
			col[i] = from;
			rgbrand[i] = Int(c, w[i]) - from;
			if (rgbrand[i])
				hasrand = 1;
		}
	}
	for (i = 0; i < 3; i++)
	{
		rgb[i] = (int)Max(0, Min(255, col[i]));
		if (!hasrand)
			rgbrand[i] = 0;
	}
	if ((o = Find(s, OPERATORS, "Color Fade")))
	{
		i = Whole(c, f, o, "output field", 6);
		if (!i || i == 6)
		{
			double t1 = NUM(o, "fade_end_time", 1), span = Max(t1, 0.01)*life[1];
			VEC(o, "color_fade", 255, v);
			for (i = 0; i < 3; i++)
			{
				rgbdelta[i] = (v[i] - (rgb[i] + rgbrand[i]*0.5))/span;
				if (fabs(rgbdelta[i])*span >= 1)
					hasdelta = 1;
			}
			rgbtime = span;
		}
	}
	alo = ahi = col[3]/255.0;
	if ((o = Find(s, INITIALIZERS, "Alpha Random")))
	{
		alo = NUM(o, "alpha_min", 255)/255.0;
		ahi = NUM(o, "alpha_max", 255)/255.0;
	}
	alpha = Min(alo, ahi);
	alpharand = fabs(ahi - alo);
	if (Find(s, OPERATORS, "Alpha Fade Out Random") || Find(s, OPERATORS, "Alpha Fade and Decay"))
		alphadelta = -(alo + ahi)*0.5/Max(life[1], 0.05);

	//movement: s->vel turns with the entity, s->wvel does not
	mv = Find(s, OPERATORS, "Movement Basic");
	v[0] = v[1] = v[2] = 0;
	if (mv)
	{
		VEC(mv, "gravity", 0, v);
		grav = -v[2];
		drag = NUM(mv, "drag", 0);
	}
	memcpy(sh, v, sizeof(sh));		//the whole acceleration, for below
	if ((o = Find(s, INITIALIZERS, "Velocity Random")))
	{
		VEC(o, "speed_in_local_coordinate_system_min", 0, v);
		VEC(o, "speed_in_local_coordinate_system_max", 0, w);
		for (i = 0; i < 3; i++)
		{
			s->vel[i] = (v[i] + w[i])*0.5;
			s->spread[i] = fabs(w[i] - v[i])*0.5;
		}
		s->jit = (fabs(NUM(o, "random_speed_min", 0)) + fabs(NUM(o, "random_speed_max", 0)))*0.5;
	}
	ball = Find(s, INITIALIZERS, "Position Within Sphere Random");
	if (ball)
	{
		VEC(ball, "speed_in_local_coordinate_system_min", 0, v);
		VEC(ball, "speed_in_local_coordinate_system_max", 0, w);
		sphz = (v[2] + w[2])*0.5;
		for (i = 0; i < 3; i++)
		{
			s->vel[i] += (v[i] + w[i])*0.5;
			s->spread[i] += fabs(w[i] - v[i])*0.5;
		}
	}
	if ((o = Find(s, INITIALIZERS, "Velocity Noise")))
	{	//its mean
		int local = NUM(o, "Apply Velocity in Local Space (0/1)", 1) != 0;
		VEC(o, "output minimum", 0, v);
		VEC(o, "output maximum", 0, w);
		for (i = 0; i < 3; i++)
		{
			(local ? s->vel : s->wvel)[i] += (v[i] + w[i])*0.5;
			if (local)
				s->spread[i] += fabs(w[i] - v[i])*0.5;
		}
	}

	//where they appear. The game places them, by s->shape: 1 a box, 2 a shell, 3 the engine's own, 4 a box turned with the entity
	if ((box = Find(s, INITIALIZERS, "Position Within Box Random")))
	{
		VEC(box, "min", 0, v);
		VEC(box, "max", 0, w);
		for (i = 0; i < 3; i++)
		{
			s->box[i] = fabs(w[i] - v[i])*0.5;
			s->ofs[i] = (v[i] + w[i])*0.5;
		}
		if (s->box[0] > 0.5 || s->box[1] > 0.5 || s->box[2] > 0.5)
		{
			s->shape[0] = 1;
			memcpy(s->shape+1, s->box, sizeof(s->box));
		}
	}
	else if (ball)
	{
		s->box[0] = s->box[1] = s->box[2] = NUM(ball, "distance_max", 0);
		isball = 1;
		radial = (NUM(ball, "speed_min", 0) + NUM(ball, "speed_max", 0))*0.5;
		if (s->box[0] > 0.5)
		{	//a bias that counts for both halves is marked by 1000
			VEC(ball, "distance_bias", 1, bias);
			VEC(ball, "distance_bias_absolute_value", 0, v);
			for (i = 0; i < 3; i++)
				if (v[i] != 0)
					bias[i] += 1000;
			s->shape[0] = 2;
			s->shape[1] = NUM(ball, "distance_min", 0);
			s->shape[2] = s->box[0];
			memcpy(s->shape+4, bias, 3*sizeof(double));
			s->shape[7] = radial;
		}
	}
	memcpy(unturned, s->shape, sizeof(unturned));
	unturnedjit = s->jit;
	if ((o = Find(s, INITIALIZERS, "Position Modify Offset Random")))
	{
		VEC(o, "offset min", 0, v);
		VEC(o, "offset max", 0, w);
		for (i = 0; i < 3; i++)
		{
			oc[i] = (v[i] + w[i])*0.5;
			oh[i] = fabs(w[i] - v[i])*0.5;
			if (oc[i] > 0.01 || oc[i] < -0.01 || oh[i] > 0.01)
				moved = 1;
		}
		if (!moved)
			;
		else if (NUM(o, "offset in local space 0/1", 0) != 0)
		{
			if (!box)
			{
				if (radial > 0.01)
					s->jit += radial;
				s->shape[0] = 4;
				memcpy(s->shape+1, oh, sizeof(oh));
				memcpy(s->shape+4, oc, sizeof(oc));
				s->shape[7] = isball ? s->box[0] : 0;
			}
		}
		else
		{
			for (i = 0; i < 3; i++)
				s->ofs[i] += oc[i];
			if ((oh[0] > 0.5 || oh[1] > 0.5 || oh[2] > 0.5) &&
				!(isball && s->box[0] > 0.5 && Max(oh[0], Max(oh[1], oh[2])) <= s->box[0]))
			{
				if (radial > 0.01)
					s->jit += radial;
				for (i = 0; i < 3; i++)
					s->box[i] += oh[i];
				isball = 0;
				radial = 0;
				memset(s->shape, 0, sizeof(s->shape));
				s->shape[0] = 1;
				memcpy(s->shape+1, s->box, sizeof(s->box));
			}
		}
	}
	if ((o = Find(s, OPERATORS, "Movement Rotate Particle Around Axis")))
	{
		orbitrate = NUM(o, "Rotation Rate", 180);
		if (!VEC(o, "Rotation Axis", 0, orbitaxis))
			orbitaxis[2] = 1;
		if (fabs(orbitrate) <= 0.01)
			orbitrate = 0;
	}

	//wind and other steady forces, over the time a particle takes to fall through its box
	teff = life[1];
	fall = s->vel[2] - sphz;
	if (fabs(fall) > 1 && s->box[2] > 1)
		teff = Min(teff, s->box[2]*2/fabs(fall));
	teff = Min(teff, 2);
	if ((o = Find(s, FORCES, "random force")))
	{
		double rms = 0, walk;
		VEC(o, "min force", 0, v);
		VEC(o, "max force", 0, w);
		for (i = 0; i < 3; i++)
		{
			s->wvel[i] += (v[i] + w[i])*0.5*teff*0.5;
			rms += fabs(w[i] - v[i])/(2.0*sqrt(3.0));
		}
		walk = rms/3*sqrt(teff/66);
		if (walk > 0.01)
			s->jit += walk;
	}
	cap = 0;
	if ((o = Find(s, OPERATORS, "Movement Max Velocity")))
		cap = NUM(o, "Maximum Velocity", 0);
	if (mv && cap > 0)
	{	//past the cap within its life: a constant speed instead of an acceleration
		len = Length(sh);
		if (len > 0 && len*life[1] > cap)
		{
			for (i = 0; i < 3; i++)
				s->wvel[i] += sh[i]/len*cap;
			grav = 0;
			terminal = 1;
		}
	}
	if (cap > 0)
	{
		len = Length(s->vel);
		if (len > cap)
			for (i = 0; i < 3; i++)
				s->vel[i] = s->vel[i]*cap/len;
	}
	if (mv && !terminal)
		for (i = 0; i < 2; i++)
			s->wvel[i] += sh[i]*teff*0.5;

	//how many
	s->nominal = em ? NUM(em, "emission_rate", EMIT_DEFAULT) : 0;
	if (!em && (o = Find(s, EMITTERS, "emit noise")) && NUM(o, "emission_duration", 0) <= 0)
		s->nominal = Max(0, (Max(NUM(o, "emission minimum", 0), 0) + NUM(o, "emission maximum", 100))*0.5);
	maxp = NUM(e, "max_particles", 0);
	s->maxp = Int(c, maxp);
	s->rate = s->nominal > 0 ? Min(s->nominal, maxp > 0 ? maxp/life[1] : s->nominal) : 0;
	if (s->nominal > 0 && spurt)
	{
		double dur = NUM(em, "emission_duration", 0), count = s->nominal*dur;
		if (maxp > 0)
			count = Min(count, maxp + (persist ? 0 : s->rate*Max(0, dur - life[0])));
		s->isburst = 1;
		s->burst[0] = count;
		s->burst[1] = dur;
		s->burst[2] = NUM(em, "emission_start_time", 0);
		s->rate = 0;
	}
	else if (s->rate <= 0 && ie && !em)
	{
		double hi = NUM(ie, "num_to_emit", 100), lo = NUM(ie, "num_to_emit_minimum", -1);
		double count = (0 <= lo && lo <= hi) ? (lo + hi)*0.5 : hi;
		if (maxp > 0)
			count = Min(count, maxp);
		s->isburst = 1;
		s->burst[0] = count;
		s->burst[2] = NUM(ie, "emission_start_time", 0);
	}
	if (s->rate <= 0 && !(s->isburst && s->burst[0] >= 1))
		Fail(c, "nothing is emitted");
	s->die = life[1];
	s->dist = NUM(e, "maximum draw distance", DIST_DEFAULT);
	if (c->fail || !MaterialName(c, s, name) || !(m = Material(c, name)))
		return;

	//the block
	for (i = 0; name[i]; i++)
		lower[i] = Lower((unsigned char)name[i]);
	lower[i] = 0;
	trail = rend && !strcmp(rend->function, "render_sprite_trail");
	if (trail)
		rtype = "texturedspark";
	if (flat)
		rtype = "udecal";
	trail = trail && !strcmp(lower, "particle/rain");	//unlit, blended: the game places these drop by drop
	o = Find(s, CONSTRAINTS, "Collision via traces");
	kill = o && NUM(o, "kill particle on collision", 0) != 0;

	Put(c, out, "r_part %s\n{\n", s->block);
	if (!strcmp(m->image, name))
		Put(c, out, "\ttexture \"%s\"\n", name);
	else	//an image without a material of its name is found only by its whole path
		Put(c, out, "\ttexture \"materials/%s\"\n", m->image);
	if (rtype)
		Put(c, out, "\ttype %s\n", rtype);
	if (m->found)
		SheetLines(c, s, m, !rtype);
	Put(c, out, "\tblend %s\n", m->additive ? "adda" : "blendalpha");
	Range(c, "scale", scale[0], scale[1]);
	Put(c, out, "\tscalefactor 1\n");		//a size in the world, not on the screen
	if (growth > 0.001 || growth < -0.001)
		Put(c, out, "\tscaledelta %.4g\n", N(c, growth));
	Put(c, out, "\trgb %d %d %d\n", rgb[0], rgb[1], rgb[2]);
	if (hasrand)
		Put(c, out, "\trgbrand %d %d %d\n\trgbrandsync 1\n", rgbrand[0], rgbrand[1], rgbrand[2]);
	if (hasdelta)
		Put(c, out, "\trgbdelta %.4g %.4g %.4g\n\trgbdeltatime %.4g\n", N(c, rgbdelta[0]), N(c, rgbdelta[1]), N(c, rgbdelta[2]), N(c, rgbtime));
	if ((o = Find(s, INITIALIZERS, "Rotation Random")))
	{	//the engine's angle 0 stands on a corner
		double r0 = 45 + NUM(o, "rotation_initial", 0);
		Put(c, out, "\trotationstart %.4g %.4g\n", N(c, r0 + NUM(o, "rotation_offset_min", 0)), N(c, r0 + NUM(o, "rotation_offset_max", 360)));
	}
	else
		Put(c, out, "\trotationstart %.4g\n", N(c, 45 + NUM(e, "rotation", 0)));
	o = Find(s, OPERATORS, "Rotation Spin Roll");
	spin = o ? NUM(o, "spin_rate_degrees", 0) : NUM(e, "rotation_speed", 0);
	if (fabs(spin) > 0.01)
		Put(c, out, "\trotationspeed %.4g\n", N(c, spin));
	if (orbitrate)
		Put(c, out, "\torbit %.4g %.4g %.4g %.4g\n", N(c, orbitrate), N(c, orbitaxis[0]), N(c, orbitaxis[1]), N(c, orbitaxis[2]));
	Put(c, out, "\talpha %.3g\n", N(c, alpha));
	if (alpharand > 0.005)
		Put(c, out, "\talpharand %.3g\n", N(c, alpharand));
	if (alphadelta < -0.001)
		Put(c, out, "\talphadelta %.3g\n", N(c, alphadelta));
	if (fabs(life[1] - life[0]) > 0.01)
		Put(c, out, "\tdie %.3g %.3g\n", N(c, life[0]), N(c, life[1]));
	else
		Put(c, out, "\tdie %.3g\n", N(c, life[1]));
	Put(c, out, "\tcount 1\n");

	if (s->shape[0] == 4 && (orbitrate || trail))
	{
		memcpy(s->shape, unturned, sizeof(unturned));
		s->jit = unturnedjit;
	}
	qcshape = s->shape[0] && !trail;
	if (orbitrate && !trail && s->shape[0] == 2)
	{	//what orbits is placed by the engine, which knows the centre
		shell[0] = s->shape[1];
		shell[1] = s->shape[2];
		for (i = 0; i < 3; i++)
			shell[2+i] = s->shape[4+i] > 500 ? s->shape[4+i]-1000 : s->shape[4+i];
		hasshell = 1;
		cull = s->shape[2];
		qcshape = 0;
	}
	else if (orbitrate && !trail && s->shape[0] == 1)
	{
		cull = Length(s->box);
		qcshape = 0;
	}
	if (orbitrate && !qcshape && (fabs(s->ofs[0]) > 0.01 || fabs(s->ofs[1]) > 0.01 || fabs(s->ofs[2]) > 0.01))
	{
		memcpy(orgbias, s->ofs, sizeof(orgbias));
		hasbias = 1;
		cull += Length(s->ofs);
		memset(s->ofs, 0, sizeof(s->ofs));
	}
	if (!qcshape)
		memset(s->shape, 0, sizeof(s->shape));
	if (cull > 0.5)
	{
		memset(s->shape, 0, sizeof(s->shape));
		s->shape[0] = 3;
		s->shape[2] = cull;
	}
	if (hasbias)
		Put(c, out, "\torgbias %.6g %.6g %.6g\n", N(c, orgbias[0]), N(c, orgbias[1]), N(c, orgbias[2]));
	if (hasshell)
		Put(c, out, "\tspawnmode shell %.6g %.6g %.4g %.4g %.4g\n", N(c, shell[0]), N(c, shell[1]), N(c, shell[2]), N(c, shell[3]), N(c, shell[4]));
	else if (!qcshape && (s->box[0] > 0.5 || s->box[1] > 0.5 || s->box[2] > 0.5))
	{	//square in the engine: the same area
		double across = s->box[0] > 0 && s->box[1] > 0 ? sqrt(s->box[0]*s->box[1]) : Max(s->box[0], s->box[1]);
		Put(c, out, "\tspawnmode %s\n\tspawnorg %.6g %.6g\n", isball ? "ball" : "box", N(c, across), N(c, s->box[2]));
	}
	else
		Put(c, out, "\tspawnorg 0\n");

	//the engine's spread is along the direction of flight and across it
	memcpy(spawnvel, s->spread, sizeof(spawnvel));
	len = Length(s->vel);
	if (len > 1)
	{
		for (ax = 0, i = 1; i < 3; i++)
			if (fabs(s->vel[i])/len > fabs(s->vel[ax])/len)
				ax = i;
		if (fabs(s->vel[ax])/len > 0.99)
		{
			spawnvel[0] = s->spread[ax == 0 ? 1 : 0];
			spawnvel[1] = s->spread[ax == 2 ? 1 : 2];
			spawnvel[2] = s->spread[ax];
		}
	}
	if (isball && radial > 0.01 && !qcshape && !hasshell)
		Put(c, out, "\tspawnvel %.6g %.6g\n", N(c, radial), N(c, radial));
	else if (spawnvel[0] > 0.5 || spawnvel[1] > 0.5 || spawnvel[2] > 0.5)
	{
		double across = spawnvel[0] > 0 && spawnvel[1] > 0 ? sqrt(spawnvel[0]*spawnvel[1]) : Max(spawnvel[0], spawnvel[1]);
		Put(c, out, "\tspawnvel %.6g %.6g\n", N(c, across), N(c, spawnvel[2]));
	}
	Put(c, out, "\tveladd 1\n");
	if (cpaxes)
	{
		s->orient = !(s->jit > 0.01);
		for (i = 0; i < 3; i++)
			if (fabs(s->vel[i]) > 0.01 || fabs(s->wvel[i]) > 0.01 || spawnvel[i] > 0.5)
				s->orient = 0;
		if (s->orient)
			Put(c, out, "\torientdir 1\n");
	}
	if (fabs(grav) > 0.01)
		Put(c, out, "\tgravity %.6g\n", N(c, grav));
	if (drag > 0.001)
		Put(c, out, "\tfriction %.3g\n", N(c, drag));
	if (kill)
		Put(c, out, "\tclipbounce -1\n");
	Put(c, out, "}\n");

	if (trail && !s->isburst)
	{	//blocks for drops that end where they land, one for each length of life
		double lmax = NUM(rend, "max length", 2000), slow = Max(0, Length(s->vel) - Length(s->spread));
		double t0 = r[0]*birth*TRAIL_QUAD, t1 = r[1]*birth*TRAIL_QUAD;
		s->istrail = 1;
		s->grav = grav;
		s->half = slow*0.1 >= lmax ? lmax*0.5 : 0;
		strcpy(s->image, name);
		for (i = 0; i < TRAIL_COUNT; i++)
		{
			Put(c, out, "\nr_part %s_t%d\n{\n\ttexture \"ftesurf_trail/%s\"\n\ttype texturedspark\n", s->block, i, name);
			if (s->half)
				Put(c, out, "\tstretchfactor -%.4g\n", N(c, s->half));
			Range(c, "scale", t0, t1);
			Put(c, out, "\tscalefactor 1\n\trgb %d %d %d\n\talpha %.3g\n", rgb[0], rgb[1], rgb[2], N(c, alpha));
			if (alpharand > 0.005)
				Put(c, out, "\talpharand %.3g\n", N(c, alpharand));
			Put(c, out, "\talphadelta 0\n\tcount 1\n\tveladd 1\n");
			if (fabs(grav) > 0.01)
				Put(c, out, "\tgravity %.6g\n", N(c, grav));
			Put(c, out, "\tdie %.4g\n}\n", TRAIL_LIFE*pow(TRAIL_RATIO, i));
		}
	}
	s->kind = SPRITES;
}

//The effect's name in the engine. A name of the map's goes in only if all of its characters are harmless there (a '.'
//would name another file, a space would end it); others get their number behind a '~', which no harmless name has.
static void BlockName(fx_t *c, system_t *s, uint32_t number)
{
	char *out = s->block;
	size_t n = 0, max = sizeof(s->block)-8;		//room for "_t19"
	const char *part[2], *p;
	int clean = *s->e->name != 0, i;
	if (c->flags & MAPFX_REFERENCE)
	{
		snprintf(s->block, max, "%s_%s", c->map, s->e->name);
		return;
	}
	part[0] = c->map;
	part[1] = s->e->name;
	for (i = 0; i < 2; i++)
	{
		for (p = part[i]; *p; p++)
		{
			char ch = *p;
			if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
			{
				ch = '-';
				if (i)
					clean = 0;
			}
			if (n < max-12)
				out[n++] = ch;
			else
				clean = 0;
		}
		if (!i)
			out[n++] = '_';
	}
	out[n] = 0;
	if (!clean)
		snprintf(out+n, sizeof(s->block)-n, "~%u", number);
}

static void Translate(fx_t *c, system_t *s, uint32_t number)
{
	const char *p;
	int l;
	size_t start = c->looks.len;

	s->kind = SKIPPED;
	c->fail = NULL;
	s->hash = HashName(s->e->name, 0);
	s->lowerhash = HashName(s->e->name, 1);
	for (p = s->e->name; *p; p++)
		if ((unsigned char)*p < 32 || *p == '"' || *p == '\\' || *p == 127)
			Fail(c, "a name with characters that are not allowed");
	if (p - s->e->name > MAXNAME)
		Fail(c, "a name that is too long");
	for (l = 0; l < LISTS; l++)
	{
		const attr_t *a = Attr(s->pcf, s->e, listname[l]);
		if (!a)
			continue;
		if (a->type != T_LIST+T_ELEMENT || a->count > MAXLIST)
		{
			Fail(c, "a list that is damaged");
			continue;
		}
		s->list[l].d = s->pcf->d + a->data;
		s->list[l].num = a->count;
	}
	if (!c->fail)
	{
		BlockName(c, s, number);
		if (!First(s, EMITTERS) && First(s, CHILDREN))
		{	//only starts its children
			s->isburst = 1;
			s->dist = Number(c, s->pcf, s->e, "maximum draw distance", DIST_DEFAULT);
			s->kind = HOLDER;
		}
		else if (First(s, RENDERERS) && !strcmp(First(s, RENDERERS)->function, "render_rope"))
			Rope(c, s);
		else
		{
			if (Find(s, CONSTRAINTS, "Constrain distance to control point") && !Orbit(c, s))
			{	//what it left in s
				system_t keep = *s;
				memset(s, 0, sizeof(*s));
				s->pcf = keep.pcf;
				s->e = keep.e;
				s->file = keep.file;
				s->hash = keep.hash;
				s->lowerhash = keep.lowerhash;
				memcpy(s->list, keep.list, sizeof(s->list));
				memcpy(s->block, keep.block, sizeof(s->block));
			}
			if (s->kind != ORBIT && !c->fail)
				Sprites(c, s);
		}
	}
	if (c->fail || s->kind == SKIPPED)
	{
		s->kind = SKIPPED;
		c->looks.len = start;
		if (c->looks.text)
			c->looks.text[start] = 0;
	}
	s->look = start;
	s->looklen = c->looks.len - start;
}

//---------------------------------------------------------------- the rows

static void PutName(fx_t *c, const char *name)
{	//Translate and SafeImage let no quote through
	Put(c, &c->rows, (c->flags & MAPFX_REFERENCE) ? " %s" : " \"%s\"", name);
}
static void PutAll(fx_t *c, const double *v, int num)
{
	int i;
	for (i = 0; i < num; i++)
		Put(c, &c->rows, " %.6g", N(c, v[i]));
}
static void PutRow(fx_t *c, const system_t *s, const char *parent)
{
	text_t *t = &c->rows;
	size_t start = t->len;
	const double *h = s->shape;
	c->fail = NULL;
	Put(c, t, "%s", s->kind == ROPE ? "rope" : s->kind == ORBIT ? "orbit" : s->isburst ? "burst" : "psys");
	PutName(c, (c->flags & MAPFX_REFERENCE) ? c->map : s->block);
	PutName(c, s->e->name);
	if (s->kind == ROPE)
	{
		PutName(c, s->image);
		Put(c, t, " %d %.4g %.4g", s->additive, N(c, s->rate), N(c, s->life[0]));
		PutAll(c, s->ofs, 3);
		PutAll(c, s->accel, 3);
		PutAll(c, &s->width, 1);
		PutAll(c, s->rgb1, 3);
		Put(c, t, " %.4g %.4g %.4g %.4g %.4g %.4g %.4g", N(c, s->alpha[0]), N(c, s->alpha0), N(c, s->alpha1),
			N(c, s->fade[0]), N(c, s->fade[1]), N(c, s->fade[2]), N(c, s->fade[3]));
	}
	else if (s->kind == ORBIT)
	{
		PutName(c, s->image);
		Put(c, t, " %d %.4g %d", s->additive, N(c, s->rate), s->maxp);
		PutAll(c, s->life, 2);
		PutAll(c, s->rad, 2);
		PutAll(c, s->spawn, 2);
		PutAll(c, s->clamp, 2);
		PutAll(c, s->accel, 3);
		PutAll(c, s->axis, 3);
		PutAll(c, &s->twist, 1);
		Put(c, t, " %d", s->local);
		PutAll(c, &s->drag, 1);
		PutAll(c, s->rgb1, 3);
		PutAll(c, s->rgb2, 3);
		PutAll(c, s->alpha, 2);
		PutAll(c, &s->alpha0, 1);
		PutAll(c, &s->alpha1, 1);
		PutAll(c, s->fade, 4);
		PutAll(c, &s->dist, 1);
	}
	else
	{
		Put(c, t, " %.4g", N(c, s->rate));
		PutAll(c, s->vel, 3);
		Put(c, t, " %d %.4g", s->maxp, N(c, s->die));
		PutAll(c, &s->dist, 1);
		PutAll(c, s->ofs, 3);
		PutAll(c, s->wvel, 3);
		PutAll(c, &s->jit, 1);
	}
	if (parent)
		PutName(c, parent);
	else
		Put(c, t, " -");
	if (s->kind == SPRITES || s->kind == HOLDER)
	{
		Put(c, t, " %d", (int)h[0]);
		PutAll(c, h+1, 3);
		Put(c, t, " %.4g %.4g %.4g %.6g", N(c, h[4]), N(c, h[5]), N(c, h[6]), N(c, h[7]));
		if (s->isburst)
			Put(c, t, " %.4g %.4g %.4g", N(c, s->burst[0]), N(c, s->burst[1]), N(c, s->burst[2]));
		if (s->orient)
			Put(c, t, " 1");
	}
	Put(c, t, "\n");
	if (c->fail)
		t->len = start;
}
static void PutTrail(fx_t *c, const system_t *s)
{
	size_t start = c->rows.len;
	c->fail = NULL;
	Put(c, &c->rows, "trail");
	PutName(c, (c->flags & MAPFX_REFERENCE) ? c->map : s->block);
	PutName(c, s->e->name);
	PutName(c, s->image);
	Put(c, &c->rows, " %.4g", N(c, s->nominal));
	PutAll(c, s->box, 3);
	PutAll(c, s->spread, 3);
	PutAll(c, &s->grav, 1);
	Put(c, &c->rows, " %d %.4g %.4g %.4g\n", TRAIL_COUNT, TRAIL_LIFE, TRAIL_RATIO, N(c, s->half));
	if (c->fail)
		c->rows.len = start;
}

static int Finish(fx_t *c, mapfxresult_t *r)
{
	text_t looks = {0};
	uint32_t i, j, k, numrows = 0, lookups = 0, plain = 0, edges;
	char *p, *end;
	int pass;

	//A system defined in two files: the later file's counts, whether or not it could be used.
	for (i = 0; i < c->numsys; i++)
	{
		system_t *s = &c->sys[i];
		for (j = c->numsys; j-- > i+1 && c->sys[j].file != s->file; )
			if (c->sys[j].lowerhash == s->lowerhash && SameNoCase(c->sys[j].e->name, s->e->name))
			{
				s->kind = SKIPPED;
				break;
			}
		if (s->kind == SKIPPED)
		{
			r->skipped++;
			continue;
		}
		r->systems++;
		if (!s->looklen)
			continue;
		if (!looks.text && !(looks.text = malloc(c->looks.len + c->numsys + 1)))
			return 0;
		if (looks.len)
			looks.text[looks.len++] = '\n';
		memcpy(looks.text + looks.len, c->looks.text + s->look, s->looklen);
		looks.len += s->looklen;
	}
	free(c->looks.text);
	c->looks = looks;
	if (looks.text)
		looks.text[looks.len] = 0;

	//First each system for itself, then as a child of others; the game takes the first row of a name. pass 0 counts.
	for (pass = 0; pass < 2; pass++)
	{
		if (pass)
			Put(c, &c->rows, "particles %s %u\n", (c->flags & MAPFX_REFERENCE) ? c->map : "-", plain);
		for (i = 0, edges = 0, lookups = 0; i < c->numsys*2; i++)
		{
			const system_t *s = &c->sys[i % c->numsys], *to;
			if (s->kind == SKIPPED)
				continue;
			if (i < c->numsys)
			{
				if (!pass)
					plain += s->kind == SPRITES || s->kind == HOLDER;
				else
					PutRow(c, s, NULL);
				continue;
			}
			for (k = 0; k < s->list[CHILDREN].num && edges < MAXROWS && lookups < 65536; k++)
			{
				const char *child = Child(s, k);
				uint32_t h;
				if (!child)
					continue;
				h = HashName(child, 0);
				lookups++;
				for (to = NULL, j = c->numsys; j-- > 0; )
					if (c->sys[j].hash == h && c->sys[j].kind != SKIPPED && !strcmp(c->sys[j].e->name, child))
					{
						to = &c->sys[j];
						break;
					}
				if (!to)
					continue;
				edges++;
				if (!pass)
					plain += to->kind == SPRITES || to->kind == HOLDER;
				else
					PutRow(c, to, s->e->name);
			}
		}
	}
	for (i = 0; i < c->numsys; i++)
		if (c->sys[i].kind == SPRITES && c->sys[i].istrail)
			PutTrail(c, &c->sys[i]);
	if (c->nomemory || !c->rows.text)
		return 0;

	end = c->rows.text + c->rows.len;
	for (p = c->rows.text; p < end; p++)
		numrows += *p == '\n';
	r->row = malloc((numrows+1)*sizeof(*r->row));
	if (!r->row)
		return 0;
	for (p = c->rows.text; p < end; p++)
	{
		r->row[r->numrows++] = p;
		p = memchr(p, '\n', end-p);
		*p = 0;
	}
	r->looks = c->looks.text;
	r->lookslen = c->looks.len;
	r->rows = c->rows.text;
	r->rowslen = c->rows.len;
	memset(&c->looks, 0, sizeof(c->looks));
	memset(&c->rows, 0, sizeof(c->rows));
	return 1;
}

//---------------------------------------------------------------- which files

typedef struct
{
	const char *s, *end;
	char out[256];
} manifest_t;
static int ManifestToken(manifest_t *t)
{
	const char *s = t->s, *start, *e;
	size_t n;
	for (;;)
	{
		if (s >= t->end)
			return 0;
		if (Space((unsigned char)*s) || !*s)
			s++;
		else if (*s == '/' && t->end - s >= 2 && s[1] == '/')
		{
			while (s < t->end && *s != '\n')
				s++;
		}
		else if (*s == '"')
		{
			e = memchr(s+1, '"', t->end - (s+1));
			if (!e)
			{	//no second one: not a quote
				s++;
				continue;
			}
			start = s+1;
			s = e+1;
			break;
		}
		else if (*s == '{' || *s == '}')
		{
			start = s++;
			e = s;
			break;
		}
		else
		{
			for (start = s; s < t->end && !Space((unsigned char)*s) && *s != '{' && *s != '}' && *s != '"'; s++)
				;
			e = s;
			break;
		}
	}
	n = e - start;
	if (n >= sizeof(t->out))
		n = 0;
	memcpy(t->out, start, n);
	t->out[n] = 0;
	t->s = s;
	return 1;
}
//The files the map's own list names, in its order; every .pcf in the pak when it has no list, or one that names none of them.
static int Files(fx_t *c, const char *const *names, size_t numnames, const char **out)
{
	char want[160];
	mapfxfile_t f = {0};
	manifest_t t;
	const char *hit = NULL;
	size_t i;
	int num = 0, all = 0, depth = 0, key = 0, j;

	snprintf(want, sizeof(want), "maps/%s_particles.txt", c->map);
	for (i = 0; i < numnames; i++)
	{
		if (EndsWith(names[i], ".pcf"))
			all++;
		else if (!hit && SameNoCase(names[i], want))
			hit = names[i];
	}
	if (!all)
		return 0;
	if (hit && c->host->Open(c->host->ctx, hit, 1, &f))
	{
		if (f.size && f.size <= (1u<<20) && Fill(c, &f, f.size))
		{
			t.s = (const char*)f.data;
			t.end = t.s + f.size;
			while (num < MAXPCFS && ManifestToken(&t))
			{
				int brace = !strcmp(t.out, "{") ? 1 : !strcmp(t.out, "}") ? -1 : 0;
				if (brace)
				{
					depth += brace;
					key = 0;
				}
				else if (depth == 1 && !key)
					key = SameNoCase(t.out, "file") ? 2 : 1;
				else if (depth == 1)
				{
					char *n = t.out, *s;
					if (key == 2)
					{
						while (*n == '!')
							n++;
						for (s = n; *s; s++)
							if (*s == '\\')
								*s = '/';
						s = strrchr(n, '/');
						if (s == n+9 && HasNoCase(n, "particles/") && Lower((unsigned char)*n) == 'p' && EndsWith(n, ".pcf"))
						{	//directly in that folder, as the source wants it
							for (hit = NULL, i = numnames; i-- > 0; )
								if (SameNoCase(names[i], n))
								{
									hit = names[i];
									break;
								}
							for (j = 0; hit && j < num; j++)
								if (out[j] == hit)
									hit = NULL;
							if (hit)
								out[num++] = hit;
						}
					}
					key = 0;
				}
			}
		}
		c->host->Close(c->host->ctx, &f);
	}
	if (!num)
		for (i = 0; i < numnames && num < MAXPCFS; i++)
			if (EndsWith(names[i], ".pcf"))
				out[num++] = names[i];
	return num;
}

static const char *ReadPcf(fx_t *c, const char *name, size_t *total, pcf_t *pcf)
{
	mapfxfile_t f = {0};
	const char *why = "not readable";
	unsigned char *copy;
	if (!c->host->Open(c->host->ctx, name, 1, &f))
		return why;
	if (f.size > MAXPCFSIZE || *total + f.size > MAXPCFTOTAL)
		why = "too big";
	else if (f.size && Fill(c, &f, f.size) && (copy = malloc(f.size+1)))
	{
		memcpy(copy, f.data, f.size);
		copy[f.size] = 0;
		pcf->d = copy;
		pcf->size = f.size;
		*total += f.size;
		why = ParsePcf(c, pcf);
	}
	c->host->Close(c->host->ctx, &f);
	return why;
}

int MapFX_Convert(const mapfxhost_t *host, const char *map, const char *const *names, size_t numnames, int flags, mapfxresult_t *r)
{
	fx_t *c = calloc(1, sizeof(*c));
	const char **files = malloc(MAXPCFS*sizeof(*files)), *why;
	size_t total = 0;
	uint32_t i, j;
	int num = 0, ok = 0;

	memset(r, 0, sizeof(*r));
	if (!c || !files || strlen(map) > 64)
		goto done;
	c->host = host;
	c->map = map;
	c->flags = flags;
	c->keys = malloc(17*MAXKEYS*sizeof(*c->keys));
	num = Files(c, names, numnames, files);
	c->pcfs = calloc(num+1, sizeof(*c->pcfs));
	if (!num || !c->pcfs || !c->keys)
		goto done;
	for (c->numpcfs = 0; c->numpcfs < num && !c->nomemory; c->numpcfs++)
	{
		pcf_t *f = &c->pcfs[c->numpcfs];
		const attr_t *a;
		r->files++;
		why = ReadPcf(c, files[c->numpcfs], &total, f);
		a = (!why && f->numelems) ? Attr(f, &f->elems[0], "particleSystemDefinitions") : NULL;
		if (!why && a && a->type != T_LIST+T_ELEMENT)
			why = "damaged";
		if (why)
		{
			r->badfiles++;
			Note(c, "%s: %s, not used", files[c->numpcfs], why);
			continue;
		}
		for (i = 0; a && i < a->count && !c->nomemory; i++)
		{
			system_t *s;
			int32_t n = I32(f->d + a->data + i*4);
			if (n < 0 || (uint32_t)n >= f->numelems)
				continue;
			if (c->numsys >= MAXSYSTEMS)
			{
				Note(c, "more than %u particle systems, the rest is not used", MAXSYSTEMS);
				break;
			}
			s = Grow(c, c->sys, c->numsys, &c->maxsys, sizeof(*c->sys));
			if (!s)
				break;
			c->sys = s;
			s += c->numsys;
			memset(s, 0, sizeof(*s));
			s->pcf = f;
			s->e = &f->elems[n];
			s->file = c->numpcfs;
			Translate(c, s, c->numsys);
			if (s->kind == SKIPPED)
				Note(c, "%.96s: %s, not drawn", s->e->name, c->fail ? c->fail : "not usable");
			c->numsys++;
		}
	}
	ok = c->numsys && !c->nomemory && Finish(c, r);
done:
	if (!ok)
		MapFX_Free(r);
	if (c)
	{
		for (j = 0; j < c->nummats; j++)
		{
			free(c->mats[j].name);
			free(c->mats[j].sheet.data);
		}
		for (i = 0; c->pcfs && i < (uint32_t)num; i++)
			FreePcf(&c->pcfs[i]);
		free(c->pcfs);
		free(c->mats);
		free(c->sys);
		free(c->keys);
		free(c->looks.text);
		free(c->rows.text);
	}
	free(files);
	free(c);
	return ok;
}

void MapFX_Free(mapfxresult_t *r)
{
	unsigned int files = r->files, bad = r->badfiles;
	free(r->looks);
	free(r->rows);
	free(r->row);
	memset(r, 0, sizeof(*r));
	r->files = files;
	r->badfiles = bad;
}
