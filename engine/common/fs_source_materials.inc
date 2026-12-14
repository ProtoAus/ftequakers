// P2344: client-only material sources. gameinfo.txt comes from the local Steam
// installation, never a map, a server or the game's virtual search paths.
// Only known Source apps can contribute, and only VMT/VTF files are visible.

// Loose directories get the same narrow view as filtered VPKs. Both the hash
// builder and uncached lookups must apply the filter, including during reloads.
typedef struct
{
	searchpathfuncs_t pub, *directory;
	filelist_t files;
} fs_visual_dir_t;

static int QDECL FS_VisualFile(const char *name, qofs_t size, time_t mtime, void *ctx, searchpathfuncs_t *dir)
{
	filelist_t *files = ctx;
	char sub[MAX_QPATH];
	const char *ext = COM_GetFileExtension(name, NULL);
	if (!*name || strlen(name) >= sizeof(sub) || strpbrk(name, "*?\\:") || strstr(name, "/."))
		return true;
	if (name[strlen(name)-1] == '/')
	{
		if (!Q_snprintfz(sub, sizeof(sub), "%s*", name))
			dir->EnumerateFiles(dir, sub, FS_VisualFile, files);
	}
	else if (!Q_strcasecmp(ext, ".vmt") || !Q_strcasecmp(ext, ".vtf"))
		FS_FindWildDataFiles(name, size, mtime, files, dir);
	return true;
}

static void QDECL FS_VisualClose(searchpathfuncs_t *handle)
{
	fs_visual_dir_t *view = (fs_visual_dir_t *)handle;
	view->directory->ClosePath(view->directory);
	Z_Free(view->files.files);
	Z_Free(view->files.names);
	Z_Free(view);
}

static void QDECL FS_VisualHash(searchpathfuncs_t *handle, int depth,
	void (QDECL *add)(int, const char *, fsbucket_t *, void *))
{
	filelist_t *list = &((fs_visual_dir_t *)handle)->files;
	size_t i;
	for (i = 0; i < list->numfiles; i++)
		add(depth, list->names + list->files[i].nameofs, NULL, handle);
}

static int QDECL FS_VisualEnumerate(searchpathfuncs_t *handle, const char *pattern,
	int (QDECL *visit)(const char *, qofs_t, time_t, void *, searchpathfuncs_t *), void *ctx)
{
	filelist_t *list = &((fs_visual_dir_t *)handle)->files;
	size_t i;
	for (i = 0; i < list->numfiles; i++)
	{
		const char *name = list->names + list->files[i].nameofs;
		if ((!pattern || wildcmp(pattern, name)) && !visit(name, list->files[i].size, list->files[i].mtime, ctx, handle))
			return false;
	}
	return true;
}

static unsigned int QDECL FS_VisualFind(searchpathfuncs_t *handle, flocation_t *loc, const char *name, void *hashed)
{
	searchpathfuncs_t *dir = ((fs_visual_dir_t *)handle)->directory;
	const char *ext = COM_GetFileExtension(name, NULL);
	if ((hashed && hashed != handle) || Q_strncasecmp(name, "materials/", 10) ||
		(Q_strcasecmp(ext, ".vmt") && Q_strcasecmp(ext, ".vtf")))
		return FF_NOTFOUND;
	return dir->FindFile(dir, loc, name, NULL);
}

static vfsfile_t *QDECL FS_VisualOpen(searchpathfuncs_t *handle, flocation_t *loc, const char *mode)
{
	searchpathfuncs_t *dir = ((fs_visual_dir_t *)handle)->directory;
	return !strcmp(mode, "rb") ? dir->OpenVFS(dir, loc, mode) : NULL;
}

static void QDECL FS_VisualRead(searchpathfuncs_t *handle, flocation_t *loc, char *buffer)
{
	searchpathfuncs_t *dir = ((fs_visual_dir_t *)handle)->directory;
	dir->ReadFile(dir, loc, buffer);
}

static searchpathfuncs_t *FS_OpenVisualDirectory(const char *path)
{
	fs_visual_dir_t *view;
	searchpathfuncs_t *dir = VFSOS_OpenPath(NULL, NULL, path, path, "");
	if (!dir)
		return NULL;
	view = Z_Malloc(sizeof(*view));
	view->directory = dir;
	dir->EnumerateFiles(dir, "materials/*", FS_VisualFile, &view->files);
	if (!view->files.numfiles)
	{
		FS_VisualClose(&view->pub);
		return NULL;
	}
	view->pub.fsver = FSVER;
	view->pub.ClosePath = FS_VisualClose;
	view->pub.BuildHash = FS_VisualHash;
	view->pub.FindFile = FS_VisualFind;
	view->pub.EnumerateFiles = FS_VisualEnumerate;
	view->pub.OpenVFS = FS_VisualOpen;
	view->pub.ReadFile = FS_VisualRead;
	return &view->pub;
}

// A game can have multiple layers (Portal 2 update, DLCs, base), or split
// manifests and images (TF2). Keep the group together for cross-pack images.
typedef struct
{
	char folder[MAX_QPATH], pack[MAX_QPATH];
} fs_visual_layer_t;

typedef struct
{
	fs_visual_layer_t layer[32];
	int count;
} fs_visual_group_t;

enum { MAT_TF, MAT_CSS, MAT_GO, MAT_P2, MAT_PORTAL, MAT_GAMES };
static const struct { const char *appid, *game, *pack; } fs_visual_games[MAT_GAMES] = {
	{"440", "Team Fortress 2/tf", "tf2_misc_dir.vpk"},
	{"240", "Counter-Strike Source/cstrike", "cstrike_pak_dir.vpk"},
	{"4465480", "Counter-Strike Global Offensive/csgo", "pak01_dir.vpk"},
	{"620", "Portal 2/portal2", "pak01_dir.vpk"},
	{"400", "Portal/portal", "portal_pak_dir.vpk"}
};

typedef struct
{
	fs_visual_group_t app[MAT_GAMES];
	qboolean custom, hammer;
} fs_momentum_paths_t;

static void FS_AddVisualLayer(fs_visual_group_t *group, const char *folder, const char *pack)
{
	fs_visual_layer_t *layer;
	int i;
	for (i = 0; i < group->count; i++)
		if (!Q_strcasecmp(group->layer[i].folder, folder) && !Q_strcasecmp(group->layer[i].pack, pack))
			return;
	if (group->count == countof(group->layer))
		return;
	layer = &group->layer[group->count++];
	Q_strncpyz(layer->folder, folder, sizeof(layer->folder));
	Q_strncpyz(layer->pack, pack, sizeof(layer->pack));
}

static qboolean FS_VisualComponent(const char *s)
{
	return *s && strlen(s) < MAX_QPATH && !strpbrk(s, ":/\\*?\"") && s[0] != '.' && s[0] != ' ' && !strstr(s, "..");
}

static void FS_MomentumMount(fs_momentum_paths_t *paths, const char *appid, const char *folder,
	const char *key, const char *value)
{
	char name[MAX_QPATH];
	int i;
	if (!FS_VisualComponent(folder) || !FS_VisualComponent(value))
		return;
	for (i = 0; i < MAT_GAMES; i++)
		if (!strcmp(appid, fs_visual_games[i].appid) || (i == MAT_GO && !strcmp(appid, "730")))
			break;
	if (i == MAT_GAMES)
		return;
	if (!Q_strcasecmp(key, "vpk"))
	{
		size_t n = strlen(value);
		const char *suffix = "_dir.vpk";
		if (i == MAT_TF && !Q_strncasecmp(value, "tf2_sound_", 10))
			return;	// don't walk the audio-only archives to look for VMTs
		if (!Q_strcasecmp(COM_GetFileExtension(value, NULL), ".vpk"))
			suffix = "";
		else if (n >= 4 && !Q_strcasecmp(value+n-4, "_dir"))
			suffix = ".vpk";
		if (!Q_snprintfz(name, sizeof(name), "%s%s", value, suffix))
			FS_AddVisualLayer(&paths->app[i], folder, name);
	}
	else if (!Q_strcasecmp(key, "dir") && !Q_snprintfz(name, sizeof(name), "%s/%s", folder, value))
		FS_AddVisualLayer(&paths->app[i], name, "");
}

// Read the two relevant KeyValues sections without flattening repeated vpk/dir
// keys. Unknown blocks are skipped, not executed or followed as includes.
static qboolean FS_ParseMomentumPaths(fs_momentum_paths_t *paths, const char *text)
{
	char stack[12][MAX_QPATH], key[256], value[256];
	int depth = 0;
	if (!strncmp(text, "\xef\xbb\xbf", 3))
		text += 3;
	while ((text = COM_ParseTokenOut(text, "{}", key, sizeof(key), NULL)))
	{
		if (!strcmp(key, "}"))
		{
			if (!depth)
				return false;
			if (!--depth)
				return true;
			continue;
		}
		text = COM_ParseTokenOut(text, "{}", value, sizeof(value), NULL);
		if (!text || !strcmp(value, "}") || strlen(key) == sizeof(key)-1 || strlen(value) == sizeof(value)-1 ||
			(!depth && (Q_strcasecmp(key, "GameInfo") || strcmp(value, "{"))))
			return false;
		if (!strcmp(value, "{"))
		{
			if (depth == countof(stack) || strlen(key) >= sizeof(stack[0]))
				return false;
			Q_strncpyz(stack[depth], key, sizeof(stack[0]));
			depth++;
		}
		else if (depth == 4 && !Q_strcasecmp(stack[1], "mount"))
			FS_MomentumMount(paths, stack[2], stack[3], key, value);
		else if (depth == 3 && !Q_strcasecmp(stack[1], "FileSystem") && !Q_strcasecmp(stack[2], "SearchPaths") &&
			(!Q_strcasecmp(key, "game") || !Q_strncasecmp(key, "game+", 5)))
		{
			if (!Q_strcasecmp(value, "momentum/custom/*") || !Q_strcasecmp(value, "|gameinfo_path|custom/*"))
				paths->custom = true;
			if (!Q_strcasecmp(value, "hammer"))
				paths->hammer = true;
		}
	}
	return false;
}

// Steam installs without Momentum still have the same stock Source layout.
static void FS_DefaultVisualLayers(fs_visual_group_t *group, int index)
{
	const char *folder = COM_SkipPath(fs_visual_games[index].game);
	if (index == MAT_P2 && !group->count)
	{
		FS_AddVisualLayer(group, "update", "pak01_dir.vpk");
		FS_AddVisualLayer(group, "portal2_dlc2", "pak01_dir.vpk");
		FS_AddVisualLayer(group, "portal2_dlc1", "pak01_dir.vpk");
	}
	FS_AddVisualLayer(group, folder, fs_visual_games[index].pack);
	if (index == MAT_TF)
		FS_AddVisualLayer(group, folder, "tf2_textures_dir.vpk");
	if (index == MAT_TF || index == MAT_CSS)
		FS_AddVisualLayer(group, index == MAT_TF ? "tf/download" : "cstrike/download", "");
}

static int QDECL FS_CustomLayer(const char *name, qofs_t size, time_t mtime, void *ctx, searchpathfuncs_t *dir)
{
	fs_visual_group_t *group = ctx;
	char path[MAX_QPATH];
	size_t n = strlen(name);
	if (!n || n >= sizeof(path))
		return true;
	if (name[n-1] == '/')
	{
		Q_strncpyz(path, name, n);
		if (FS_VisualComponent(path) && !Q_snprintfz(path, sizeof(path), "momentum/custom/%.*s", (int)n-1, name))
			FS_AddVisualLayer(group, path, "");
	}
	else if (FS_VisualComponent(name) && !Q_strcasecmp(COM_GetFileExtension(name, NULL), ".vpk") &&
		!(n >= 8 && name[n-8] == '_' && strspn(name+n-7, "0123456789") == 3))
		FS_AddVisualLayer(group, "momentum/custom", name);
	return group->count < countof(group->layer);
}

static int QDECL FS_CustomOrder(const void *lhs, const void *rhs)
{
	const fs_visual_layer_t *a = lhs, *b = rhs;
	return strcmp(*a->pack ? a->pack : COM_SkipPath(a->folder), *b->pack ? b->pack : COM_SkipPath(b->folder));
}

static void FS_VisualCustom(fs_visual_group_t *group, const char *momentum)
{
	char dir[MAX_OSPATH];
	if (!Q_snprintfz(dir, sizeof(dir), "%s/custom", momentum))
	{
		Sys_EnumerateFiles(dir, "*", FS_CustomLayer, group, NULL);
		qsort(group->layer, group->count, sizeof(group->layer[0]), FS_CustomOrder);
	}
}

static qboolean FS_VisualInstallRoot(char *dir)
{
	char *end = strrchr(dir, '/');
	if (!end || end == dir)
		return false;
	*end = 0;
	return true;
}

static void FS_ReadMomentumPaths(fs_momentum_paths_t *paths, char *dir, size_t size)
{
	char path[MAX_OSPATH];
	vfsfile_t *f;
	qofs_t len;
	if (!Sys_SteamHasFile(dir, size, "Momentum Mod Playtest/momentum", "") ||
		Q_snprintfz(path, sizeof(path), "%s/gameinfo.txt", dir) || !(f = VFSOS_Open(path, "rb")))
		return;
	len = VFS_GETLEN(f);
	if (len > 0 && len <= 128*1024)
	{
		char *text = Z_Malloc(len+1);
		text[len] = 0;
		if (VFS_READ(f, text, len) != len || memchr(text, 0, len) || !FS_ParseMomentumPaths(paths, text))
			memset(paths, 0, sizeof(*paths));
		Z_Free(text);
	}
	VFS_CLOSE(f);
}
