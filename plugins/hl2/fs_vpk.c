#include "../plugin.h"
#include "../../engine/common/fs.h"

plugfsfuncs_t *filefuncs;

static plugthreadfuncs_t *threading;
#define Sys_CreateMutex() (threading?threading->CreateMutex():NULL)
#define Sys_LockMutex(m) (threading?threading->LockMutex(m):true)
#define Sys_UnlockMutex if(threading)threading->UnlockMutex
#define Sys_DestroyMutex if(threading)threading->DestroyMutex



//
// in memory
//

typedef struct
{
	fsbucket_t bucket;

	char	name[MAX_QPATH];
	const struct dvpkfile_s *file;
} mvpkfile_t;

typedef struct vpk_s
{
	searchpathfuncs_t pub;
	char	descname[MAX_OSPATH];

	qbyte *treedata;	//raw file list
	size_t treesize;
	/*
	FTESurf Patch 181: where this _dir.vpk's OWN file data starts.

	An entry whose archiveindex is 0x7fff is not in a numbered sibling at all --
	its payload sits in the _dir.vpk, after the tree (or, when archivesize is 0,
	entirely in its preload bytes inside the tree).  FSVPK_OpenVFS used to treat
	0x7fff as an out-of-range fragment index and return NULL, so every such file
	was findable and unreadable: FindFile reports FF_FOUND and the right length,
	the open then fails, and the caller can only conclude the file is missing.

	That is 18,657 of CS:GO's 133,676 pak01 entries -- 14% -- including small
	materials like concrete/tunnel_concretewall_01b.vmt, which is how this was
	found: surf_tensor2 reported it unresolved even with CS:GO mounted, while
	`flocate` cheerfully printed "File is 433 bytes ... inside pak01_dir.vpk".
	*/
	size_t databaseofs;

	struct vpk_s	**fragments;
	size_t numfragments;

	void		*mutex;
	vfsfile_t	*handle;
	qofs_t rawsize;
	unsigned int filepos;	//the pos the subfiles left it at (to optimize calls to vfs_seek)
	int references;	//seeing as all vfiles from a pak file use the parent's vfsfile, we need to keep the parent open until all subfiles are closed.

	size_t		numfiles;
	mvpkfile_t	files[1];	//processed file list
} vpk_t;

//
// on disk
//
typedef struct dvpkfile_s
{	//chars because these are misaligned.
	unsigned char crc[4];
	unsigned char preloadsize[2];
	unsigned char archiveindex[2];
	unsigned char archiveoffset[4];
	unsigned char archivesize[4];
	unsigned char sentinel[2];//=0xffff;
} dvpkfile_t;

typedef struct
{
	//v1
	unsigned int magic;
	unsigned int version;
	unsigned int tablesize;

	//v2
	unsigned int filedatasize;
	unsigned int archivemd5size;
	unsigned int globalmd5size;
	unsigned int signaturesize;
} dvpkheader_t;

//FTESurf Patch 1625: a file whose numbered archive did not open is not installed: FLocate and BuildHash skip it,
//so the lookup falls through to another copy or to the missing-material colours instead of "found, unreadable".
static qboolean FSVPK_InLostArchive(const vpk_t *pak, const mvpkfile_t *pf)
{
	unsigned int frag = (pf->file->archiveindex[0]<<0)|(pf->file->archiveindex[1]<<8);
	return frag != 0x7fff && (frag >= pak->numfragments || !pak->fragments || !pak->fragments[frag]);
}
static void QDECL FSVPK_GetPathDetails(searchpathfuncs_t *handle, char *out, size_t outlen)
{
	vpk_t *pak = (void*)handle;

	*out = 0;
	if (pak->references != 1)
		Q_snprintfz(out, outlen, "(%i)", pak->references-1);
}
static void QDECL FSVPK_ClosePath(searchpathfuncs_t *handle)
{
	qboolean stillopen;
	size_t i;
	vpk_t *pak = (void*)handle;

	if (!Sys_LockMutex(pak->mutex))
		return;	//ohnoes
	stillopen = --pak->references > 0;
	Sys_UnlockMutex(pak->mutex);
	if (stillopen)
		return;	//not free yet


	if (pak->handle)
		VFS_CLOSE(pak->handle);

	Sys_DestroyMutex(pak->mutex);
	for (i = 0; i < pak->numfragments; i++)
	{
		if (pak->fragments[i])
			pak->fragments[i]->pub.ClosePath(&pak->fragments[i]->pub);
		pak->fragments[i] = NULL;
	}
	plugfuncs->Free(pak->fragments);
	plugfuncs->Free(pak->treedata);
	plugfuncs->Free(pak);
}
static void QDECL FSVPK_BuildHash(searchpathfuncs_t *handle, int depth, void (QDECL *AddFileHash)(int depth, const char *fname, fsbucket_t *filehandle, void *pathhandle))
{
	vpk_t *pak = (void*)handle;
	int i;

	for (i = 0; i < pak->numfiles; i++)
	{
		if (FSVPK_InLostArchive(pak, &pak->files[i]))
			continue;	//FTESurf Patch 1625
		AddFileHash(depth, pak->files[i].name, &pak->files[i].bucket, &pak->files[i]);
	}
}
static unsigned int QDECL FSVPK_FLocate(searchpathfuncs_t *handle, flocation_t *loc, const char *filename, void *hashedresult)
{
	mvpkfile_t *pf = hashedresult;
	int i;
	vpk_t		*pak = (void*)handle;

// look through all the pak file elements

	if (pf)
	{	//is this a pointer to a file in this pak?
		if (pf < pak->files || pf > pak->files + pak->numfiles)
			return FF_NOTFOUND;	//was found in a different path
	}
	else
	{
		char fname[MAX_QPATH];
		for (i = 0; i < MAX_QPATH-1 && filename[i]; i++)
		{
			if (filename[i] >= 'A' && filename[i] <= 'Z')
				fname[i] = filename[i] - 'A' + 'a';
			else
				fname[i] = filename[i];
		}
		fname[i] = 0;
		for (i=0 ; i<pak->numfiles ; i++)	//look for the file
		{
			if (!strcmp (pak->files[i].name, fname))
			{
				pf = &pak->files[i];
				break;
			}
		}
	}

	if (pf && FSVPK_InLostArchive(pak, pf))
		return FF_NOTFOUND;	//FTESurf Patch 1625
	if (pf)
	{
		if (loc)
		{
			loc->fhandle = pf;
			*loc->rawname = 0;
			loc->offset = (qofs_t)-1;
			//FTESurf Patch 1417: unsigned -- byte 3 at 0x80 or more made an int negative, sign-extended into qofs_t
			loc->len =	 ((pf->file->preloadsize[0]<<0)|(pf->file->preloadsize[1]<<8))
						+(qofs_t)(((unsigned int)pf->file->archivesize[0]<<0)|((unsigned int)pf->file->archivesize[1]<<8)|((unsigned int)pf->file->archivesize[2]<<16)|((unsigned int)pf->file->archivesize[3]<<24));
		}
		return FF_FOUND;
	}
	return FF_NOTFOUND;
}
static int QDECL FSVPK_EnumerateFiles (searchpathfuncs_t *handle, const char *match, int (QDECL *func)(const char *, qofs_t, time_t mtime, void *, searchpathfuncs_t *spath), void *parm)
{
	vpk_t	*pak = (void*)handle;
	int		num;
	mvpkfile_t *file;
	qofs_t	size;

	for (num = 0; num<(int)pak->numfiles; num++)
	{
		// NULL is the operator's complete raw inventory request.
		if (!match || filefuncs->WildCmp(match, pak->files[num].name))
		{
			file = &pak->files[num];
			//FIXME: time 0? maybe use the pak's mtime?
			size = ((file->file->preloadsize[0]<<0)|(file->file->preloadsize[1]<<8))
				  +(qofs_t)(((unsigned int)file->file->archivesize[0]<<0)|((unsigned int)file->file->archivesize[1]<<8)|((unsigned int)file->file->archivesize[2]<<16)|((unsigned int)file->file->archivesize[3]<<24));
			if (!func(file->name, size, 0, parm, handle))
				return false;
		}
	}

	return true;
}

static int QDECL FSVPK_GeneratePureCRC(searchpathfuncs_t *handle, const int *seed)
{
	vpk_t *pak = (void*)handle;

	return filefuncs->BlockChecksum(pak->treedata, pak->treesize);
}

typedef struct {
	vfsfile_t funcs;
	vpk_t *parentpak;
	const qbyte *preloaddata;
	size_t preloadsize;
	qofs_t startpos;
	qofs_t length;
	qofs_t currentpos;
} vfsvpk_t;
static int QDECL VFSVPK_ReadBytes (struct vfsfile_s *vfs, void *buffer, int bytestoread)
{
	vfsvpk_t *vfsp = (void*)vfs;
	int read, preread;

	if (bytestoread <= 0)
		return 0;

	if (vfsp->currentpos < vfsp->preloadsize)
	{
		preread = bytestoread;
		if (preread > vfsp->preloadsize-vfsp->currentpos)
			preread = vfsp->preloadsize-vfsp->currentpos;
		if (preread < 0)
			return -1;	//erk...
		memcpy(buffer, vfsp->preloaddata+vfsp->currentpos, preread);
		vfsp->currentpos += preread;
		if (preread == bytestoread)
			return preread;	//we're done, no need to seek etc
		bytestoread -= preread;
		buffer = (char*)buffer+preread;
	}
	else
		preread = 0;

	if (vfsp->currentpos + bytestoread > vfsp->length)
		bytestoread = vfsp->length - vfsp->currentpos;
	if (bytestoread <= 0)
	{
		if (preread)
			return preread;
		return 0; // normal bounded EOF, not a failed stream read
	}

	if (Sys_LockMutex(vfsp->parentpak->mutex))
	{
		if (vfsp->parentpak->filepos != vfsp->startpos+vfsp->currentpos-vfsp->preloadsize)
			VFS_SEEK(vfsp->parentpak->handle, vfsp->startpos+vfsp->currentpos-vfsp->preloadsize);
		read = VFS_READ(vfsp->parentpak->handle, buffer, bytestoread);
		if (read > 0)
		{
			vfsp->currentpos += read;
			read += preread;
		}
		else if (preread)
			read = preread;
		vfsp->parentpak->filepos = vfsp->startpos+vfsp->currentpos-vfsp->preloadsize;
		Sys_UnlockMutex(vfsp->parentpak->mutex);
	}
	else
		read = preread;

	return read;
}
static int QDECL VFSVPK_WriteBytes (struct vfsfile_s *vfs, const void *buffer, int bytestoread)
{	//not supported.
	plugfuncs->Error("Cannot write to vpk files\n");
	return 0;
}
static qboolean QDECL VFSVPK_Seek (struct vfsfile_s *vfs, qofs_t pos)
{
	vfsvpk_t *vfsp = (void*)vfs;
	if (pos > vfsp->length)
		return false;
	vfsp->currentpos = pos;// + vfsp->startpos;

	return true;
}
static qofs_t QDECL VFSVPK_Tell (struct vfsfile_s *vfs)
{
	vfsvpk_t *vfsp = (void*)vfs;
	return vfsp->currentpos;// - vfsp->startpos;
}
static qofs_t QDECL VFSVPK_GetLen (struct vfsfile_s *vfs)
{
	vfsvpk_t *vfsp = (void*)vfs;
	return vfsp->length;
}
static qboolean QDECL VFSVPK_Close(vfsfile_t *vfs)
{
	vfsvpk_t *vfsp = (void*)vfs;
	FSVPK_ClosePath(&vfsp->parentpak->pub);	//tell the parent that we don't need it open any more (reference counts)
	plugfuncs->Free(vfsp);	//free ourselves.
	return true;
}
static vfsfile_t *QDECL FSVPK_OpenVFS(searchpathfuncs_t *handle, flocation_t *loc, const char *mode)
{
	vpk_t *pack = (void*)handle;
	vfsvpk_t *vfs;
	mvpkfile_t *f = loc->fhandle;
	unsigned int frag;

	if (strcmp(mode, "rb"))
		return NULL; //urm, unable to write/append

	frag = (f->file->archiveindex[0]<<0)|(f->file->archiveindex[1]<<8);
	/*
	FTESurf Patch 181: 0x7fff means "in this _dir.vpk", not "fragment 32767".

	Valve uses that sentinel for entries whose payload was kept in the directory
	file -- typically small ones stored wholly in their preload bytes, where
	archivesize is 0 and there is nothing to seek to at all.  Treating it as a
	fragment index made every one of them unreadable (14% of CS:GO's pak01), and
	unreadable in the most confusing possible way, since FSVPK_FLocate above
	still answers FF_FOUND with the correct length.  See vpk_t::databaseofs.
	*/
	if (frag == 0x7fff)
		;	//pack stays as the dir file; startpos is offset from its data section below
	else if (frag >= pack->numfragments || !pack->fragments[frag])
		return NULL;
	else
		pack = pack->fragments[frag];

	vfs = plugfuncs->Malloc(sizeof(vfsvpk_t));

	vfs->parentpak = pack;
	if (!Sys_LockMutex(pack->mutex))
	{
		plugfuncs->Free(vfs);
		return NULL;
	}
	vfs->parentpak->references++;
	Sys_UnlockMutex(pack->mutex);

	vfs->preloaddata = (const qbyte*)f->file + sizeof(*f->file);
	vfs->preloadsize = (f->file->preloadsize[0]<<0) | (f->file->preloadsize[1]<<8);

	vfs->startpos = (qofs_t)(((unsigned int)f->file->archiveoffset[0]<<0)|((unsigned int)f->file->archiveoffset[1]<<8)|((unsigned int)f->file->archiveoffset[2]<<16)|((unsigned int)f->file->archiveoffset[3]<<24));
	if (frag == 0x7fff)
		vfs->startpos += pack->databaseofs;	//FTESurf Patch 181: relative to the dir's data section, which begins after the tree
	vfs->length = loc->len;
	vfs->currentpos = 0;

#ifdef _DEBUG
	{
		mvpkfile_t *pf = loc->fhandle;
		Q_strlcpy(vfs->funcs.dbgname, pf->name, sizeof(vfs->funcs.dbgname));
	}
#endif
	vfs->funcs.Close = VFSVPK_Close;
	vfs->funcs.GetLen = VFSVPK_GetLen;
	vfs->funcs.ReadBytes = VFSVPK_ReadBytes;
	vfs->funcs.Seek = VFSVPK_Seek;
	vfs->funcs.Tell = VFSVPK_Tell;
	vfs->funcs.WriteBytes = VFSVPK_WriteBytes;	//not supported

	return (vfsfile_t *)vfs;
}

static void QDECL FSVPK_ReadFile(searchpathfuncs_t *handle, flocation_t *loc, char *buffer)
{
	vfsfile_t *f;
	f = FSVPK_OpenVFS(handle, loc, "rb");
	if (!f)	//err...
		return;
	VFS_READ(f, buffer, loc->len);
	VFS_CLOSE(f);
}

/*FTESurf Patch 2923: besides materials, the three models of Half-Life 2's rocket launcher (first person, held, its
  missile), exact names: the stand-in for a player without Quake.  Collision, scripts and every other model stay out.*/
static qboolean FSVPK_SharedVisual(const char *path, const char *name, const char *ext)
{
	static const char *const launcher[] = {"v_rpg", "w_rocket_launcher", "w_missile_launch"};
	size_t i, l;
	if (strstr(path, "..") || strchr(path, '\\') || strpbrk(name, "/\\"))
		return false;
	if (!Q_strcasecmp(path, "materials") || !Q_strncasecmp(path, "materials/", 10))
		return !Q_strcasecmp(ext, "vmt") || !Q_strcasecmp(ext, "vtf");
	if (Q_strcasecmp(path, "models/weapons"))
		return false;
	for (i = 0; i < countof(launcher); i++)
	{
		l = strlen(launcher[i]);
		if (!Q_strncasecmp(name, launcher[i], l))
			return (!name[l] && (!Q_strcasecmp(ext, "mdl") || !Q_strcasecmp(ext, "vvd"))) ||
				(!Q_strcasecmp(name + l, ".dx90") && !Q_strcasecmp(ext, "vtx"));
	}
	return false;
}

static unsigned int FSVPK_WalkTree(vpk_t *vpk, const char *start, const char *end, qboolean visualonly)
{	//the weird arrangement of these files is presumably an indicator of how source handles its file types.
	const char *ext, *path, *name;
	const dvpkfile_t *file;
	size_t preloadsize;
	unsigned int files = 0;
	while(start < end)
	{	//extensions
		ext = start;
		if (!*ext)
		{
			return !visualonly || start + 1 == end ? files : 0;
		}
		start = memchr(start, 0, end - start);
		if (!start)
			return 0;
		if (start - ext == 1 && *ext == ' ')
			ext = "";
		start++;
		while(start < end)
		{	//paths
			path = start;
			if (!*path)
			{
				start++;
				break;
			}
			start = memchr(start, 0, end - start);
			if (!start)
				return 0;
			if (start - path == 1 && *path == ' ')
				path = "";
			start++;
			while(start < end)
			{	//names
				name = start;
				if (!*name)
				{
					start++;
					break;
				}
				start = memchr(start, 0, end - start);
				if (!start)
					return 0;
				if (start - name == 1 && *name == ' ')
					name = "";
				if ((size_t)(end - ++start) < sizeof(*file))
					return 0;

				file = (const dvpkfile_t*)start;
				preloadsize = (file->preloadsize[0]<<0) | (file->preloadsize[1]<<8);
				if ((size_t)(end - start) < sizeof(*file) + preloadsize)
					return 0;
				start += sizeof(*file) + preloadsize;
				if (file->sentinel[0] != 0xff || file->sentinel[1] != 0xff)
					return 0;	//sentinel failure
				// Sibling-game packs are visual fallbacks, not a source of maps, models,
				// scripts or collision. Only expose VMT/VTF files below materials/ (and the launcher's models).
				if (visualonly && !FSVPK_SharedVisual(path, name, ext))
					continue;
				if (!vpk)
					files++;
				else if (files < vpk->numfiles)
				{
					unsigned int frag = (file->archiveindex[0]<<0)|(file->archiveindex[1]<<8);
					Q_snprintfz(vpk->files[files].name, sizeof(vpk->files[files].name), "%s%s%s%s%s", path, *path?"/":"", name, *ext?".":"", ext);
					filefuncs->CleanUpPath(vpk->files[files].name);	//just in case...
					vpk->files[files].file = file;

					//FTESurf Patch 1625: 0x7fff is "inside the _dir.vpk" (P181), not an archive -- counting it made
					//every pack with inline entries probe 32768 sibling names at mount.
					if (frag != 0x7fff && vpk->numfragments < frag+1)
						vpk->numfragments = frag+1;
					files++;
				}
			}
		}
	}
	return visualonly ? 0 : files;
}

static qboolean FSVPK_HasVisualPayload(const vpk_t *pak, const dvpkfile_t *file)
{
	unsigned int frag = file->archiveindex[0] | (file->archiveindex[1] << 8);
	qofs_t offset = (unsigned int)file->archiveoffset[0] | ((unsigned int)file->archiveoffset[1] << 8) |
		((unsigned int)file->archiveoffset[2] << 16) | ((unsigned int)file->archiveoffset[3] << 24);
	qofs_t bytes = (unsigned int)file->archivesize[0] | ((unsigned int)file->archivesize[1] << 8) |
		((unsigned int)file->archivesize[2] << 16) | ((unsigned int)file->archivesize[3] << 24);
	qofs_t size;

	if (frag == 0x7fff)
		size = pak->rawsize;
	else if (frag < pak->numfragments && pak->fragments[frag])
		size = pak->fragments[frag]->rawsize;
	else
		return false;
	return bytes ? offset <= size && bytes <= size - offset : file->preloadsize[0] || file->preloadsize[1];
}

searchpathfuncs_t *QDECL FSVVPK_LoadArchive(vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);

/*
=================
COM_LoadPackFile

Takes an explicit (not game tree related) path to a pak file.

Loads the header and directory, adding the files at the beginning
of the list so they override previous pack files.
=================
*/
static searchpathfuncs_t *QDECL FSVPK_LoadArchive (vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix)
{
	dvpkheader_t	header;
	int				i;
	int				numpackfiles;
	vpk_t			*vpk, *f;
	vfsfile_t		*packhandle;
	int				read;
	qbyte			*tree;
	unsigned int	frag;
	unsigned int tablesize;
	size_t			treestart = 0;	//FTESurf Patch 181: where the tree begins, so the data section after it can be located
	// Private mode used by the native HL2 sibling fallback; an older plugin refuses it.
	qboolean visualonly = prefix && !strcmp(prefix, ":ftesurf-hl2-visual:");

	packhandle = file;
	if (packhandle == NULL)
		return NULL;

	if ((prefix && *prefix && !visualonly) || (visualonly && !parent))
		return NULL;

	memset(&header, 0, sizeof(header));
	read = VFS_READ(packhandle, &header, sizeof(header));
	header.magic = LittleLong(header.magic);
	header.version = LittleLong(header.version);
	header.tablesize = LittleLong(header.tablesize);
	header.filedatasize = LittleLong(header.filedatasize);

	header.filedatasize = LittleLong(header.filedatasize);
	header.archivemd5size = LittleLong(header.archivemd5size);
	header.globalmd5size = LittleLong(header.globalmd5size);
	header.signaturesize = LittleLong(header.signaturesize);

	if (read < 12 || header.magic != 0x55aa1234 || header.tablesize <= 0)
	{	//this will include the non-dir files too.
//		Con_Printf("%s is not a vpk\n", desc);

		if (visualonly)
			return NULL;

		/* HACK: pre 2009 Left4Dead */
		if (header.magic == 7630198) {
			VFS_SEEK(packhandle, 0);
			tablesize = 1313113;
			treestart = 0;
		} else {
			// try to load as vtmb vpk
			return FSVVPK_LoadArchive(file, parent, filename, desc, prefix);
		}
	} else {
		i = header.version;
		if (i == 2)
			treestart = 7*sizeof(int);	//already there -- the header read above consumed exactly this much
		else if (i == 1)
			VFS_SEEK(packhandle, 3*sizeof(int)), treestart = 3*sizeof(int);
		else
		{
			Con_Printf("vpk %s is version %x (unspported)\n", desc, i);
			return NULL;
		}
		tablesize = header.tablesize;
	}
	
	if (visualonly && (tablesize > 64*1024*1024 || (qofs_t)treestart + tablesize > VFS_GETLEN(file) ||
		(header.version == 2 && read != sizeof(header))))
		return NULL;
	tree = plugfuncs->Malloc(tablesize);
	read = VFS_READ(packhandle, tree, tablesize);
	if (read <= 0 || (visualonly && (unsigned int)read != tablesize) ||
		!(numpackfiles = FSVPK_WalkTree(NULL, tree, tree + read, visualonly)))
	{
		plugfuncs->Free(tree);
		return NULL;
	}

	vpk = (vpk_t*)plugfuncs->Malloc (sizeof (*vpk) + sizeof(*vpk->files)*(numpackfiles-1));
	vpk->treedata = tree;
	vpk->treesize = read;
	vpk->databaseofs = treestart + tablesize;	//FTESurf Patch 181
	vpk->numfiles = numpackfiles;
	vpk->numfragments = 0;
	vpk->numfiles = FSVPK_WalkTree(vpk, tree, tree + read, visualonly);
	vpk->rawsize = VFS_GETLEN(file) - vpk->databaseofs;
	if (visualonly && header.version == 2 && header.filedatasize < vpk->rawsize)
		vpk->rawsize = header.filedatasize;

	strcpy (vpk->descname, desc);
	vpk->handle = packhandle;
	vpk->filepos = 0;
	VFS_SEEK(packhandle, vpk->filepos);

	vpk->references++;

	vpk->mutex = Sys_CreateMutex();

	vpk->pub.fsver			= FSVER;
	vpk->pub.GetPathDetails = FSVPK_GetPathDetails;
	vpk->pub.ClosePath = FSVPK_ClosePath;
	vpk->pub.BuildHash = FSVPK_BuildHash;
	vpk->pub.FindFile = FSVPK_FLocate;
	vpk->pub.ReadFile = FSVPK_ReadFile;
	vpk->pub.EnumerateFiles = FSVPK_EnumerateFiles;
	vpk->pub.GeneratePureCRC = FSVPK_GeneratePureCRC;
	vpk->pub.OpenVFS = FSVPK_OpenVFS;

	vpk->fragments = plugfuncs->Malloc(vpk->numfragments*sizeof(*vpk->fragments));
	for(frag = 0; frag < vpk->numfragments; frag++)
	{
		flocation_t loc;
		char fragname[MAX_OSPATH], *ext;
		Q_strlcpy(fragname, filename, sizeof(fragname));
		ext = strrchr(fragname, '.');
		if (!ext)
			ext = fragname + strlen(fragname);
		if (ext-fragname>4 && !strncmp(ext-4, "_dir", 4))
			ext-=4;
		Q_snprintfz(ext, sizeof(fragname)-(ext-fragname), "_%03u.vpk", frag);
		if (parent->FindFile(parent, &loc, fragname, NULL) != FF_FOUND)
			continue;
		packhandle = parent->OpenVFS(parent, &loc, "rb");
		if (!packhandle)
			continue;

		vpk->fragments[frag] = f = (vpk_t*)plugfuncs->Malloc(sizeof(*f));
//		Q_strncpyz(f->descname, splitname, sizeof(f->descname));
		f->handle = packhandle;
		f->rawsize = VFS_GETLEN(packhandle);
		f->references = 1;
		f->mutex = Sys_CreateMutex();
		f->pub.ClosePath			= FSVPK_ClosePath;
	}
	if (visualonly)
	{
		for (i = 0; i < vpk->numfiles; i++)
			if (!FSVPK_HasVisualPayload(vpk, vpk->files[i].file))
			{
				// The caller owns the directory file on failure; free everything else.
				vpk->handle = NULL;
				FSVPK_ClosePath(&vpk->pub);
				return NULL;
			}
		return &vpk->pub;
	}
	Con_Printf("Added vpkfile %s (%i files)\n", desc, numpackfiles);
	//FTESurf Patch 1625: say so when archives are gone -- a half-moved or half-deleted Steam install on another drive
	//(Lex, 20 Nov: CS:S read from a dirty Windows volume) used to mount "found" and then fail every open.
	{
		unsigned int lostfiles = 0, lostparts = 0, firstlost = ~0u;
		for (i = 0; i < vpk->numfiles; i++)
			if (FSVPK_InLostArchive(vpk, &vpk->files[i]))
				lostfiles++;
		for (frag = 0; frag < vpk->numfragments; frag++)
			if (!vpk->fragments[frag])
			{
				for (i = 0; i < vpk->numfiles; i++)
					if (((vpk->files[i].file->archiveindex[0]<<0)|(vpk->files[i].file->archiveindex[1]<<8)) == frag)
						break;
				if (i < vpk->numfiles)
				{
					lostparts++;
					if (firstlost == ~0u)
						firstlost = frag;
				}
			}
		if (lostfiles)
			Con_Printf(CON_WARNING "%s: %u archive part(s) missing or unreadable (first: _%03u.vpk), so %u of its %i files\n"
				"  are treated as not installed.  Verify the game's files in Steam (Properties > Installed Files).\n",
				desc, lostparts, firstlost, lostfiles, (int)vpk->numfiles);
	}
	return &vpk->pub;
}

qboolean VVPK_Init(void);

qboolean VPK_Init(void)
{
	threading = plugfuncs->GetEngineInterface(plugthreadfuncs_name, sizeof(*threading));
	if (!threading)
		return false;
	filefuncs = plugfuncs->GetEngineInterface(plugfsfuncs_name, sizeof(*filefuncs));
	if (!filefuncs)
		return false;

	// vtmb
	if (!VVPK_Init())
		return false;

	//we can't cope with being closed randomly. files cannot be orphaned safely.
	//so ask the engine to ensure we don't get closed before everything else is.
	plugfuncs->ExportFunction("MayShutdown", NULL);

	if (!plugfuncs->ExportFunction("FS_RegisterArchiveType_vpk", FSVPK_LoadArchive))
	{
		Con_Printf("hl2: Engine doesn't support filesystem plugins\n");
		return false;
	}

	return true;
}

