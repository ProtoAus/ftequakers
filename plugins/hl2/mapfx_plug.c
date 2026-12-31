//World of Surf: mapfx.c in the game. The .pcf files come from the loaded map's own pak and from nowhere else; its
//materials from wherever the renderer finds them, so a block and its picture always agree.
#include "../plugin.h"
#include "../../engine/common/fs.h"
#include "mapfx.h"

static plugfsfuncs_t *fsfuncs;
static mapfxresult_t result;
static mapeffects_t effects;

typedef struct
{
	vfsfile_t *f;
	qbyte *data;
	size_t have, max;
} openfile_t;

static int Host_Open(void *ctx, const char *path, int pak, mapfxfile_t *f)
{
	searchpathfuncs_t *archive = ctx;
	flocation_t loc;
	openfile_t *o;
	vfsfile_t *v = NULL;
	qofs_t size;

	if (!pak)
		v = fsfuncs->OpenVFS(path, "rb", FS_GAME);	//the pak is among the game's files, and those have an index
	if (!v)
	{
		memset(&loc, 0, sizeof(loc));
		if (archive->FindFile(archive, &loc, path, NULL))
			v = archive->OpenVFS(archive, &loc, "rb");
	}
	if (!v)
		return 0;
	size = VFS_GETLEN(v);
	o = size < 0x7fffffff ? malloc(sizeof(*o)) : NULL;
	if (!o)
	{
		VFS_CLOSE(v);
		return 0;
	}
	memset(o, 0, sizeof(*o));
	o->f = v;
	f->file = o;
	f->size = size;
	return 1;
}
static int Host_Fill(void *ctx, mapfxfile_t *f, size_t bytes)
{
	openfile_t *o = f->file;
	if (bytes > f->size)
		bytes = f->size;
	if (bytes > o->max)
	{
		qbyte *n = realloc(o->data, bytes);
		if (!n)
			return 0;
		f->data = o->data = n;
		o->max = bytes;
	}
	while (o->have < bytes)
	{
		int got = VFS_READ(o->f, o->data + o->have, bytes - o->have);
		if (got <= 0)
			return 0;
		o->have += got;
	}
	return 1;
}
static void Host_Close(void *ctx, mapfxfile_t *f)
{
	openfile_t *o = f->file;
	VFS_CLOSE(o->f);
	free(o->data);
	free(o);
}
static void Host_Note(void *ctx, const char *text)
{
	Con_DPrintf("map effects: %s\n", text);
}

#define MAXNAMES 2048
typedef struct
{
	char *name[MAXNAMES];
	size_t num;
} names_t;
static int QDECL MapFX_Name(const char *name, qofs_t size, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	names_t *n = parm;
	size_t len = strlen(name);
	if (n->num < MAXNAMES && len < MAX_QPATH && ((len > 4 && !Q_strcasecmp(name+len-4, ".pcf")) || (len > 14 && !Q_strcasecmp(name+len-14, "_particles.txt"))))
	{
		if ((n->name[n->num] = malloc(len+1)))
			strcpy(n->name[n->num++], name);
	}
	return true;
}

static const mapeffects_t *QDECL MapFX_Load(model_t *world)
{
	mapfxhost_t host = {NULL, Host_Open, Host_Fill, Host_Close, Host_Note};
	names_t *names;
	char map[MAX_QPATH];
	const char *s;
	quintptr_t start = plugfuncs->GetMilliseconds();
	size_t i;
	int ok;

	MapFX_Free(&result);
	memset(&effects, 0, sizeof(effects));
	if (!world->archive || !(names = malloc(sizeof(*names))))
		return NULL;
	names->num = 0;
	world->archive->EnumerateFiles(world->archive, NULL, MapFX_Name, names);
	s = strrchr(world->name, '/');
	Q_strlcpy(map, s ? s+1 : world->name, sizeof(map));
	map[strcspn(map, ".")] = 0;
	host.ctx = world->archive;
	ok = MapFX_Convert(&host, map, (const char *const*)names->name, names->num, 0, &result);
	for (i = 0; i < names->num; i++)
		free(names->name[i]);
	free(names);
	if (result.files)
		Con_DPrintf("map effects: %s: %u systems, %u not drawn, %u of %u files, %u rows, %u bytes, %u ms\n", map, result.systems, result.skipped,
			result.files - result.badfiles, result.files, result.numrows, (unsigned)result.lookslen, (unsigned)(plugfuncs->GetMilliseconds() - start));
	if (!ok)
		return NULL;
	effects.looks = result.looks;
	effects.lookslen = result.lookslen;
	effects.row = result.row;
	effects.numrows = result.numrows;
	return &effects;
}

//There is no file to look into any more, so a wrong effect is looked up here.
static void QDECL MapFX_Dump_f(void)
{
	vfsfile_t *f;
	size_t i;
	if (!result.rowslen)
	{
		Con_Printf("map effects: this map has none of its own\n");
		return;
	}
	f = fsfuncs->OpenVFS("data/mapfx.txt", "wb", FS_GAMEONLY);
	if (!f)
	{
		Con_Printf("map effects: data/mapfx.txt could not be written\n");
		return;
	}
	for (i = 0; i < result.numrows; i++)
	{
		VFS_WRITE(f, result.row[i], strlen(result.row[i]));
		VFS_WRITE(f, "\n", 1);
	}
	if (result.lookslen)
		VFS_WRITE(f, result.looks, result.lookslen);
	VFS_CLOSE(f);
	Con_Printf("map effects: %u rows and %u bytes of blocks written to data/mapfx.txt\n", result.numrows, (unsigned)result.lookslen);
}

qboolean MapFX_Init(void)
{
	static plugmapeffectsfuncs_t funcs = {MapFX_Load};
	fsfuncs = plugfuncs->GetEngineInterface(plugfsfuncs_name, sizeof(*fsfuncs));
	if (!fsfuncs || !plugfuncs->ExportInterface(plugmapeffectsfuncs_name, &funcs, sizeof(funcs)))
		return false;
	if (cmdfuncs)
		cmdfuncs->AddCommand("mapfx_dump", MapFX_Dump_f, "Writes the particle effects made from this map's own files to data/mapfx.txt");
	return true;
}
